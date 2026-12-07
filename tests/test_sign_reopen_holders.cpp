// -*- coding: utf-8 -*-
//
// DCA 0132 — the signing crash: after an in-session sign, the autosave engine
// (and four other holders) still pointed at the Document the sign had freed.
//
// MainWindow::signTargetFieldWithOptions saves under the chosen name and then
// REPLACES document_ (twice on success, once more on the failure recovery).
// Earlier fixes rebuilt the tile renderer (GitHub #360), the canvas binding
// (GitHub #372) and the panels (GitHub #379), each at its own call site. Left
// behind, bound once in openFile() to the pre-sign Document object:
//
//   * AutosaveManager::doc_ and its source path  -> SIGSEGV on the next timer
//     tick (autosaveNow -> Document::contentVersion) or the next File > Save
//     (onSaveFile -> clearRecovery -> Document::contentVersion);
//   * the lazily built text pipeline (OcrPipeline / CoordMapper hold a raw
//     Document*);
//   * the image tool's Document* and Page*;
//   * MainWindow::toolPage_, a Page of the old document;
//   * the document-event callback and the JavaScript enable, which live ON the
//     Document object and so were simply lost with it.
//
// What these tests do that no earlier sign test did: something AFTER the sign.
// Every one of them signs through the real MainWindow flow (the GitHub #360
// seam), then lets the autosave timer tick (PDFE_AUTOSAVE_INTERVAL_MS) and/or
// triggers the real saveAction, and then reads the holders back.
//
// Why the oracles are not "it did not crash": a use-after-free only faults
// when the freed block has been reused or unmapped, and the replacement
// Document is often allocated at the very address the freed one had, in which
// case the stale pointer is accidentally valid. So each holder is read back
// through an accessor that cannot be fooled by address reuse (the engine's
// lifetime sentinel and source path, the fz_document a Page belongs to, a
// callback counter). On the unfixed code the tests fail either by SIGSEGV or
// on those assertions, never pass.
//
// The two failure branches are forced, not skipped:
//   * recovery reopen succeeds: a nonexistent appearance image makes signField
//     throw after the save and reopen (the GitHub #372 seam);
//   * recovery reopen FAILS: the pre-sign Document's own event callback (a
//     public Document API) overwrites the just-saved file with bytes that are
//     not a PDF when that Document is destroyed, which is after the first
//     reopen and before signField. signField then fails and so does the
//     recovery reopen.
//
// Only the committed dummy test_signer.pfx ("test123") is used.

#include <gtest/gtest.h>

#include "core/AutosaveManager.h"
#include "core/Document.h"
#include "core/MuPdfContext.h"
#include "core/Command.h"
#include "core/Page.h"
#include "core/UndoManager.h"
#include "forms/FormManager.h"
#include "forms/FormTool.h"
#include "image/ImageTool.h"
#include "signatures/SignatureData.h"
#include "signatures/SignatureManager.h"
#include "ui/MainWindow.h"
#include "ui/PdfCanvas.h"

#include "render_band_reference.h"   // PageRenderTestAccess

#include <mupdf/fitz.h>

#include <QAction>
#include <QApplication>
#include <QElapsedTimer>
#include <QFile>
#include <QJsonDocument>
#include <QJsonObject>
#include <QStandardPaths>
#include <QTemporaryDir>
#include <QTimer>

#include <cctype>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <memory>
#include <new>
#include <optional>
#include <string>
#include <vector>

namespace {

std::filesystem::path fixturesDir()
{
    return std::filesystem::path(TEST_FIXTURES_DIR);
}

// The shortest interval openFile() accepts (its floor is 250 ms).
constexpr int kAutosaveIntervalMs = 250;

void spin(int ms)
{
    QElapsedTimer t;
    t.start();
    while (t.elapsed() < ms) {
        QApplication::processEvents(QEventLoop::AllEvents, 20);
    }
}

void settle()
{
    for (int i = 0; i < 5; ++i) QApplication::processEvents();
}

int signatureFieldsInFile(const std::filesystem::path& path)
{
    auto ctx = std::make_shared<pdfe::core::MuPdfContext>();
    auto doc = pdfe::core::Document::open(ctx, path);
    if (!doc) return -1;
    pdfe::signatures::SignatureManager mgr(ctx);
    return static_cast<int>(mgr.listSignatures(doc.get()).size());
}

} // namespace

class SignReopenHolders : public ::testing::Test {
protected:
    // True: the autosave timer ticks every kAutosaveIntervalMs. False: the
    // production 30 s interval, so no tick happens inside a test and the only
    // thing that reaches the engine is what the test does.
    virtual bool shortAutosaveInterval() const { return true; }

    void SetUp() override
    {
        const auto src = fixturesDir() / "test_single.pdf";
        pfx_ = fixturesDir() / "test_signer.pfx";
        ASSERT_TRUE(std::filesystem::exists(src)) << "test_single.pdf fixture missing";
        ASSERT_TRUE(std::filesystem::exists(pfx_)) << "test_signer.pfx fixture missing";

        // Recovery sidecars go to the per-user data directory. Test mode moves
        // that to Qt's test location, so a run that dies mid-test cannot leave
        // a sidecar where the user's installed PDFE would offer to recover it.
        savedTestMode_ = QStandardPaths::isTestModeEnabled();
        QStandardPaths::setTestModeEnabled(true);

        hadInterval_ = qEnvironmentVariableIsSet("PDFE_AUTOSAVE_INTERVAL_MS");
        savedInterval_ = qgetenv("PDFE_AUTOSAVE_INTERVAL_MS");
        if (shortAutosaveInterval()) {
            qputenv("PDFE_AUTOSAVE_INTERVAL_MS", QByteArray::number(kAutosaveIntervalMs));
        } else {
            qunsetenv("PDFE_AUTOSAVE_INTERVAL_MS");
        }

        tempDir_ = std::make_unique<QTemporaryDir>();
        ASSERT_TRUE(tempDir_->isValid());
        dir_ = std::filesystem::path(tempDir_->path().toStdString());
        workPdf_ = dir_ / "holders_work.pdf";
        std::filesystem::copy_file(src, workPdf_);
        signedPdf_ = dir_ / "holders_signed.pdf";

        // A modal would wedge the suite. Nothing here should raise one; if
        // something does, close it and fail the test with what it said.
        modalWatcher_ = std::make_unique<QTimer>();
        QObject::connect(modalWatcher_.get(), &QTimer::timeout, [this]() {
            if (QWidget* w = QApplication::activeModalWidget()) {
                modalsSeen_ += w->windowTitle() + QStringLiteral(" | ");
                w->close();
            }
        });
        modalWatcher_->start(20);

        mw_ = std::make_unique<pdfe::ui::MainWindow>();
        QApplication::processEvents();
        mw_->openFile(QString::fromStdString(workPdf_.string()));
        settle();
        ASSERT_NE(mw_->documentForTesting(), nullptr);

        // PREMISE for every test: openFile() bound the engine to this document
        // and this path, and the interval override was taken.
        auto* engine = mw_->autosaveManagerForTesting();
        ASSERT_NE(engine, nullptr);
        ASSERT_EQ(engine->document(), mw_->documentForTesting());
        ASSERT_TRUE(engine->isBoundToLiveDocument());
        ASSERT_EQ(engine->sourcePath(), workPdf_);
    }

    void TearDown() override
    {
        if (mw_) {
            mw_->setSignFlowTestInputsForTesting(std::nullopt);
            mw_->clearRecoveryForTesting();
        }
        mw_.reset();
        QApplication::processEvents();
        if (modalWatcher_) modalWatcher_->stop();
        modalWatcher_.reset();
        tempDir_.reset();
        if (hadInterval_) {
            qputenv("PDFE_AUTOSAVE_INTERVAL_MS", savedInterval_);
        } else {
            qunsetenv("PDFE_AUTOSAVE_INTERVAL_MS");
        }
        QStandardPaths::setTestModeEnabled(savedTestMode_);
        EXPECT_TRUE(modalsSeen_.isEmpty())
            << "a modal dialog was raised: " << modalsSeen_.toStdString();
    }

    pdfe::ui::MainWindow::SignFlowTestInputs signInputs() const
    {
        pdfe::ui::MainWindow::SignFlowTestInputs in;
        in.dialogAccepted = true;
        in.pfxPath = QString::fromStdString(pfx_.string());
        in.pfxPassword = QStringLiteral("test123");
        in.savePath = QString::fromStdString(signedPdf_.string());
        in.suppressErrorDialogs = true;
        return in;
    }

    // A committed sign to signedPdf_ through the real flow.
    void signSuccessfully()
    {
        mw_->setSignFlowTestInputsForTesting(signInputs());
        mw_->triggerSignDocumentForTesting();
        settle();
        ASSERT_TRUE(mw_->lastSigningErrorForTesting().isEmpty())
            << "premise: the sign must succeed; got: "
            << mw_->lastSigningErrorForTesting().toStdString();
        ASSERT_TRUE(std::filesystem::exists(signedPdf_));
        ASSERT_NE(mw_->documentForTesting(), nullptr);
        ASSERT_EQ(1, mw_->signatureFieldCountForTesting());
    }

    // signField throws AFTER the save and the first reopen (GitHub #372 seam).
    void signWithMissingAppearanceImage()
    {
        const auto missing = dir_ / "no_such_signature_image.png";
        ASSERT_FALSE(std::filesystem::exists(missing));
        auto in = signInputs();
        in.imagePath = QString::fromStdString(missing.string());
        mw_->setSignFlowTestInputsForTesting(in);
        mw_->triggerSignDocumentForTesting();
        settle();
        const QString err = mw_->lastSigningErrorForTesting();
        ASSERT_FALSE(err.isEmpty()) << "premise: the sign must fail";
        ASSERT_FALSE(err.contains(QStringLiteral("PFX")))
            << "premise: the failure must come after the probe";
        ASSERT_TRUE(std::filesystem::exists(signedPdf_))
            << "premise: the failure must come after the save";
    }

    void triggerFileSave()
    {
        auto* save = mw_->findChild<QAction*>(QStringLiteral("saveAction"));
        ASSERT_NE(save, nullptr);
        ASSERT_TRUE(save->isEnabled());
        save->trigger();
        settle();
    }

    // Place a form field with the real Form Tool: an undoable edit, so the
    // document is dirty and the next autosave tick has something to write.
    void placeFieldWithFormTool(pdfe::forms::FormFieldType type,
                                double x0, double y0, double x1, double y1)
    {
        ASSERT_TRUE(mw_->activateToolByObjectName(QStringLiteral("formToolAction")));
        settle();
        auto* canvas = mw_->canvasForTesting();
        ASSERT_NE(canvas, nullptr);
        auto* formTool = dynamic_cast<pdfe::forms::FormTool*>(canvas->currentTool());
        ASSERT_NE(formTool, nullptr);
        formTool->setCreationFieldType(type);
        ASSERT_TRUE(canvas->dragByPdfCoord(0, x0, y0, x1, y1));
        settle();
    }

    // Wait for a timer-driven recovery snapshot. Never calls autosaveNow():
    // the point is that the TIMER's tick works.
    bool waitForTimerSnapshot(int timeoutMs = 4000)
    {
        QElapsedTimer t;
        t.start();
        while (t.elapsed() < timeoutMs) {
            QApplication::processEvents(QEventLoop::AllEvents, 20);
            if (mw_->hasRecoverySnapshotForTesting()) return true;
        }
        return false;
    }

    static QString sidecarOriginalPath(const pdfe::core::AutosaveManager& engine)
    {
        QFile f(QString::fromStdString(engine.sidecarPath().string()));
        if (!f.open(QIODevice::ReadOnly)) return QStringLiteral("<no sidecar>");
        return QJsonDocument::fromJson(f.readAll())
            .object().value(QStringLiteral("originalPath")).toString();
    }

    // The engine is on the live document and records `path` as its source.
    void expectAutosaveBoundToLiveDocument(const std::filesystem::path& path,
                                           const char* where)
    {
        auto* engine = mw_->autosaveManagerForTesting();
        ASSERT_NE(engine, nullptr) << where;
        EXPECT_TRUE(engine->isBoundToLiveDocument())
            << "the autosave engine's Document was freed (" << where << ")";
        EXPECT_EQ(engine->document(), mw_->documentForTesting())
            << "the autosave engine is not on MainWindow's document (" << where << ")";
        EXPECT_EQ(engine->sourcePath(), path)
            << "the autosave source path did not follow the file (" << where << ")";
    }

    // True when `page` belongs to the fz_document MainWindow's current
    // Document wraps. A Page keeps its fz_document alive (fz_keep_document),
    // so a Page of the replaced document names a different, still-allocated
    // fz_document: this cannot be fooled by the new Document object landing
    // at the freed one's address.
    bool pageIsInLiveDocument(const pdfe::core::Page* page)
    {
        if (!page || !mw_->documentForTesting()) return false;
        auto livePage = mw_->documentForTesting()->page(page->index());
        if (!livePage) return false;
        return pdfe::core::PageRenderTestAccess::fzPage(*page)->doc ==
               pdfe::core::PageRenderTestAccess::fzPage(*livePage)->doc;
    }

    std::unique_ptr<QTemporaryDir> tempDir_;
    std::filesystem::path dir_;
    std::filesystem::path workPdf_;
    std::filesystem::path signedPdf_;
    std::filesystem::path pfx_;
    std::unique_ptr<QTimer> modalWatcher_;
    QString modalsSeen_;
    std::unique_ptr<pdfe::ui::MainWindow> mw_;
    bool savedTestMode_ = false;
    bool hadInterval_ = false;
    QByteArray savedInterval_;
};

// (a) An autosave TICK after the sign. Unfixed: the tick calls
// Document::contentVersion on the freed pre-sign document (SIGSEGV), or, when
// the freed block happens to be readable, the engine is found bound to a dead
// document with the old source path.
TEST_F(SignReopenHolders, AutosaveTickAfterSignSnapshotsTheSignedDocument)
{
    signSuccessfully();

    // Several ticks on the clean, just-signed document.
    spin(3 * kAutosaveIntervalMs);
    expectAutosaveBoundToLiveDocument(signedPdf_, "after the sign and three ticks");
    EXPECT_FALSE(mw_->hasRecoverySnapshotForTesting())
        << "a clean, just-signed document has nothing to recover";

    // Now make it dirty and let the TIMER write the snapshot.
    placeFieldWithFormTool(pdfe::forms::FormFieldType::Text, 100, 400, 300, 430);
    ASSERT_TRUE(waitForTimerSnapshot())
        << "no timer-driven snapshot after an edit to the signed document: "
           "the autosave engine is not watching the live document";

    auto* engine = mw_->autosaveManagerForTesting();
    ASSERT_NE(engine, nullptr);
    // The sidecar names the SIGNED file, so a recovery after a crash restores
    // over the file the user is actually working on.
    EXPECT_EQ(sidecarOriginalPath(*engine),
              QString::fromStdString(signedPdf_.string()));
    // And the snapshot is of the live document: it carries the signature.
    EXPECT_EQ(1, signatureFieldsInFile(engine->recoveryFilePath()));
}

// For (b): no timer tick, so File > Save is the first thing to reach the
// autosave engine after the sign.
class SignReopenHoldersSaveOnly : public SignReopenHolders {
protected:
    bool shortAutosaveInterval() const override { return false; }
};

// (b) File > Save through the real QAction after the sign. Unfixed:
// onSaveFile -> AutosaveManager::clearRecovery -> Document::contentVersion on
// the freed document.
TEST_F(SignReopenHoldersSaveOnly, FileSaveAfterSignUsesTheLiveDocument)
{
    signSuccessfully();

    triggerFileSave();

    expectAutosaveBoundToLiveDocument(signedPdf_, "after File > Save");
    EXPECT_FALSE(mw_->hasRecoverySnapshotForTesting());
    ASSERT_NE(mw_->documentForTesting(), nullptr);
    EXPECT_EQ(1, mw_->signatureFieldCountForTesting());
    EXPECT_EQ(1, signatureFieldsInFile(signedPdf_))
        << "the save after the sign must leave a readable signed file";

    // An edit, and a second save.
    placeFieldWithFormTool(pdfe::forms::FormFieldType::Text, 100, 400, 300, 430);
    triggerFileSave();
    EXPECT_FALSE(mw_->hasRecoverySnapshotForTesting());
    expectAutosaveBoundToLiveDocument(signedPdf_, "after a second File > Save");
}

// The reported sequence: Form Tool armed for Signature, drag a field, click it
// (which signs to a new file), then place another signature field with the
// same tool (armed again for it: DCA 0136, the tool no longer stays armed after
// a Signature placement); wait past an autosave tick; File > Save.
TEST_F(SignReopenHolders, UserSequenceSignThenPlaceAnotherSignatureField)
{
    mw_->setSignFlowTestInputsForTesting(signInputs());

    placeFieldWithFormTool(pdfe::forms::FormFieldType::Signature, 100, 300, 300, 340);
    ASSERT_EQ(1, mw_->signatureFieldCountForTesting());

    auto* canvas = mw_->canvasForTesting();
    ASSERT_TRUE(canvas->clickByPdfCoord(0, 200, 320));
    spin(200);
    ASSERT_TRUE(mw_->lastSigningErrorForTesting().isEmpty())
        << mw_->lastSigningErrorForTesting().toStdString();
    ASSERT_TRUE(std::filesystem::exists(signedPdf_))
        << "premise: clicking the signature field signed to the new file";
    expectAutosaveBoundToLiveDocument(signedPdf_, "after the click-to-sign");

    // The second field. It must land in the LIVE document: a tool left on a
    // Page of the pre-sign document would put it nowhere.
    //
    // DCA 0136: placing a Signature field now leaves creation mode, so the
    // drag the user made by accident creates nothing (asserted first), and
    // this test, which is about WHERE a field placed after the sign lands,
    // arms Signature again on the same tool before its drag. The tool is not
    // replaced: it is still the one the sign rebound.
    auto* toolAfterSign = dynamic_cast<pdfe::forms::FormTool*>(canvas->currentTool());
    ASSERT_TRUE(toolAfterSign != nullptr)
        << "premise: the Form Tool is still the current tool after the sign";
    EXPECT_FALSE(toolAfterSign->isCreationMode())
        << "DCA 0136: the Form Tool is still armed after the Signature placement";
    ASSERT_TRUE(canvas->dragByPdfCoord(0, 100, 500, 280, 540));
    settle();
    EXPECT_EQ(1, mw_->signatureFieldCountForTesting())
        << "DCA 0136: an unarmed drag after the sign added a signature field";
    toolAfterSign->setCreationFieldType(pdfe::forms::FormFieldType::Signature);
    ASSERT_TRUE(canvas->dragByPdfCoord(0, 100, 400, 280, 440));
    settle();
    ASSERT_EQ(toolAfterSign, dynamic_cast<pdfe::forms::FormTool*>(canvas->currentTool()))
        << "premise: the field was placed by the tool that went through the sign";
    EXPECT_EQ(2, mw_->signatureFieldCountForTesting())
        << "the field placed after the sign is not in the live document";

    // Past an autosave tick: the timer snapshots the edited, signed document.
    ASSERT_TRUE(waitForTimerSnapshot())
        << "no timer-driven snapshot after the second field";
    auto* engine = mw_->autosaveManagerForTesting();
    ASSERT_NE(engine, nullptr);
    EXPECT_EQ(sidecarOriginalPath(*engine),
              QString::fromStdString(signedPdf_.string()));
    EXPECT_EQ(2, signatureFieldsInFile(engine->recoveryFilePath()));

    triggerFileSave();
    expectAutosaveBoundToLiveDocument(signedPdf_, "after File > Save");
    EXPECT_FALSE(mw_->hasRecoverySnapshotForTesting())
        << "a successful save clears the recovery snapshot";
    EXPECT_EQ(2, signatureFieldsInFile(signedPdf_));
}

// Failure branch 1: signField fails after the reopen, and the recovery reopen
// succeeds. The engine must be on the RECOVERED document and the saved path.
TEST_F(SignReopenHolders, PostReopenFailureLeavesEveryHolderOnTheRecoveredDocument)
{
    mw_->initTreComponentsForTesting();
    ASSERT_NE(mw_->coordMapperForTesting(), nullptr);
    const int eventsBefore = mw_->documentEventCountForTesting();

    signWithMissingAppearanceImage();
    ASSERT_NE(mw_->documentForTesting(), nullptr)
        << "premise: the recovery reopen succeeded";
    ASSERT_EQ(0, mw_->signatureFieldCountForTesting());

    spin(3 * kAutosaveIntervalMs);
    expectAutosaveBoundToLiveDocument(signedPdf_, "after the recovery reopen and three ticks");

    // The text pipeline held the freed Document*; it is rebuilt on demand.
    EXPECT_EQ(mw_->coordMapperForTesting(), nullptr);
    EXPECT_EQ(mw_->ocrPipelineForTesting(), nullptr);

    // Dirty the recovered document; the timer must snapshot THAT document.
    placeFieldWithFormTool(pdfe::forms::FormFieldType::Text, 100, 400, 300, 430);
    ASSERT_TRUE(waitForTimerSnapshot())
        << "no timer-driven snapshot on the recovered document";
    auto* engine = mw_->autosaveManagerForTesting();
    ASSERT_NE(engine, nullptr);
    EXPECT_EQ(sidecarOriginalPath(*engine),
              QString::fromStdString(signedPdf_.string()));

    const int eventsBeforeSave = mw_->documentEventCountForTesting();
    EXPECT_GE(eventsBeforeSave, eventsBefore);
    triggerFileSave();
    expectAutosaveBoundToLiveDocument(signedPdf_, "after File > Save on the recovered document");
    EXPECT_FALSE(mw_->hasRecoverySnapshotForTesting());
    EXPECT_GT(mw_->documentEventCountForTesting(), eventsBeforeSave)
        << "the recovered document has no document-event callback";
}

// Failure branch 2: even the recovery reopen fails. No document is left, and
// nothing may keep a pointer to one.
TEST_F(SignReopenHolders, FailedRecoveryReopenDropsEveryHolder)
{
    mw_->initTreComponentsForTesting();
    ASSERT_NE(mw_->coordMapperForTesting(), nullptr);
    ASSERT_TRUE(mw_->activateToolByObjectName(QStringLiteral("imageToolAction")));
    settle();
    auto* canvas = mw_->canvasForTesting();
    ASSERT_NE(canvas, nullptr);
    pdfe::image::ImageTool* imageTool = canvas->imageTool();
    ASSERT_NE(imageTool, nullptr);
    ASSERT_NE(imageTool->pageForTesting(), nullptr)
        << "premise: the image tool is bound to a page before the sign";

    // Force the recovery reopen to fail. The pre-sign Document is destroyed
    // when the sign's first reopen replaces it: after that reopen succeeded,
    // before signField. Its event callback fires "willClose" from there, and
    // this one overwrites the just-saved file with bytes that are not a PDF.
    const std::filesystem::path target = signedPdf_;
    bool overwritten = false;
    mw_->documentForTesting()->setDocumentEventCallback(
        [target, &overwritten](const std::string& name) {
            if (name != "willClose") return;
            std::ofstream out(target, std::ios::binary | std::ios::trunc);
            out << "this is not a PDF";
            overwritten = out.good();
        });

    signWithMissingAppearanceImage();
    ASSERT_TRUE(overwritten)
        << "premise: the saved file was overwritten between the reopens";
    ASSERT_EQ(mw_->documentForTesting(), nullptr)
        << "premise: the recovery reopen failed, so no document is left";

    // Nothing holds the freed document.
    EXPECT_EQ(mw_->autosaveManagerForTesting(), nullptr)
        << "the autosave engine survived with no document to watch";
    EXPECT_EQ(canvas->document(), nullptr);
    EXPECT_EQ(mw_->coordMapperForTesting(), nullptr);
    EXPECT_EQ(mw_->ocrPipelineForTesting(), nullptr);
    EXPECT_EQ(imageTool->pageForTesting(), nullptr);
    EXPECT_EQ(imageTool->documentForTesting(), nullptr);

    // Ticks and a File > Save with no document: neither may touch anything.
    spin(3 * kAutosaveIntervalMs);
    auto* save = mw_->findChild<QAction*>(QStringLiteral("saveAction"));
    ASSERT_NE(save, nullptr);
    save->trigger();
    settle();
    EXPECT_FALSE(mw_->hasRecoverySnapshotForTesting());
    canvas->refreshAllPages();
    settle();
}

// The lazily built text pipeline (OcrPipeline, CoordMapper) holds a raw
// Document*. After the sign it must not survive on the old one.
TEST_F(SignReopenHolders, SignDropsTheTextPipelineBuiltForTheOldDocument)
{
    mw_->initTreComponentsForTesting();
    ASSERT_NE(mw_->coordMapperForTesting(), nullptr)
        << "premise: the pipeline exists before the sign";
    ASSERT_NE(mw_->ocrPipelineForTesting(), nullptr);

    signSuccessfully();

    EXPECT_EQ(mw_->coordMapperForTesting(), nullptr)
        << "CoordMapper still holds the pre-sign Document*";
    EXPECT_EQ(mw_->ocrPipelineForTesting(), nullptr)
        << "OcrPipeline still holds the pre-sign Document*";

    // It comes back, for the signed document, the next time it is needed.
    mw_->initTreComponentsForTesting();
    EXPECT_NE(mw_->coordMapperForTesting(), nullptr);
    EXPECT_NE(mw_->ocrPipelineForTesting(), nullptr);
}

// The image tool holds a raw Document* and a raw Page* (MainWindow::toolPage_).
// A Page keeps its fz_document alive, so the old fz_document cannot be at the
// new one's address: comparing them is an oracle address reuse cannot fool.
TEST_F(SignReopenHolders, ImageToolFollowsTheSignedDocument)
{
    ASSERT_TRUE(mw_->activateToolByObjectName(QStringLiteral("imageToolAction")));
    settle();
    auto* canvas = mw_->canvasForTesting();
    ASSERT_NE(canvas, nullptr);
    pdfe::image::ImageTool* imageTool = canvas->imageTool();
    ASSERT_NE(imageTool, nullptr);
    ASSERT_NE(imageTool->pageForTesting(), nullptr);
    ASSERT_TRUE(pageIsInLiveDocument(imageTool->pageForTesting()))
        << "premise: the image tool reads the open document before the sign";

    signSuccessfully();

    ASSERT_EQ(canvas->imageTool(), imageTool)
        << "premise: the image tool is still installed after the sign";
    ASSERT_NE(imageTool->pageForTesting(), nullptr)
        << "the image tool lost its page across the sign";
    EXPECT_TRUE(pageIsInLiveDocument(imageTool->pageForTesting()))
        << "the image tool still reads a Page of the pre-sign document";
    EXPECT_EQ(imageTool->documentForTesting(), mw_->documentForTesting());
    EXPECT_EQ(imageTool->pageIndex(), 0);
}

// The document-event callback (willSave / didSave / willClose -> JavaScript)
// is installed ON the Document object, so the reopened document had none.
TEST_F(SignReopenHolders, DocumentEventsStillFireAfterSign)
{
    // PREMISE: the callback openFile() installed is live: a save moves the
    // counter.
    const int atOpen = mw_->documentEventCountForTesting();
    triggerFileSave();
    const int afterFirstSave = mw_->documentEventCountForTesting();
    ASSERT_GT(afterFirstSave, atOpen)
        << "premise: a save fires document events before the sign";

    signSuccessfully();

    const int afterSign = mw_->documentEventCountForTesting();
    triggerFileSave();
    EXPECT_GT(mw_->documentEventCountForTesting(), afterSign)
        << "a save after the sign fired no document event: the signed "
           "document has no document-event callback";
}

// ---------------------------------------------------------------------------
// The two engine-level guards, without a MainWindow.
//
// Both tests keep the Document in a buffer the test owns, destroy it in place
// and zero the buffer. That is what makes them deterministic: a real freed
// Document usually still reads back plausible bytes, so a use-after-free may
// or may not fault; a zeroed one has a null pImpl, and ANY call through the
// stale pointer faults at once. The address stays the same on purpose, since
// "the new document is at the old one's address" is the case a pointer
// comparison gets wrong.
// ---------------------------------------------------------------------------
namespace {

class NoopCommand : public pdfe::commands::Command {
public:
    void execute() override {}
    void undo() override {}
    [[nodiscard]] std::string description() const override { return "noop"; }
};

// A Document living in caller-owned storage, so it can be destroyed without
// its bytes being handed back to the allocator.
class DocumentSlot {
public:
    DocumentSlot() = default;
    DocumentSlot(const DocumentSlot&) = delete;
    DocumentSlot& operator=(const DocumentSlot&) = delete;
    ~DocumentSlot() { destroy(); }

    pdfe::core::Document* emplace(std::unique_ptr<pdfe::core::Document> doc)
    {
        destroy();
        live_ = new (storage_) pdfe::core::Document(std::move(*doc));
        return live_;
    }
    void destroy()
    {
        if (!live_) return;
        live_->~Document();
        live_ = nullptr;
        std::memset(storage_, 0, sizeof(storage_));
    }
    // The address a holder would still have after destroy().
    pdfe::core::Document* address()
    {
        return std::launder(reinterpret_cast<pdfe::core::Document*>(storage_));
    }

private:
    alignas(pdfe::core::Document) unsigned char storage_[sizeof(pdfe::core::Document)] = {};
    pdfe::core::Document* live_ = nullptr;
};

} // namespace

// The autosave engine on a document that was destroyed without a rebind: it
// must skip, not dereference. Then rebindDocument() puts it back to work.
TEST(SignReopenHoldersEngine, ADestroyedDocumentIsSkippedAndARebindRestoresAutosave)
{
    QTemporaryDir tmp;
    ASSERT_TRUE(tmp.isValid());
    const auto dir = std::filesystem::path(tmp.path().toStdString());
    const auto first = dir / "first.pdf";
    const auto second = dir / "second.pdf";
    std::filesystem::copy_file(fixturesDir() / "test_single.pdf", first);
    std::filesystem::copy_file(fixturesDir() / "test_single.pdf", second);

    auto ctx = std::make_shared<pdfe::core::MuPdfContext>();
    pdfe::commands::UndoManager undo;
    undo.execute(std::make_unique<NoopCommand>());
    ASSERT_FALSE(undo.isClean()) << "premise: the undo stack reports unsaved edits";

    DocumentSlot slot;
    pdfe::core::Document* doc = slot.emplace(pdfe::core::Document::open(ctx, first));
    ASSERT_NE(doc, nullptr);

    pdfe::core::AutosaveManager engine(doc, &undo, first, dir / "recovery");
    bool flushed = false;
    engine.setPreSnapshotFlush([&flushed]() { flushed = true; });
    ASSERT_TRUE(engine.isBoundToLiveDocument());

    // The owner frees the document and does not tell the engine.
    slot.destroy();
    EXPECT_FALSE(engine.isBoundToLiveDocument());
    EXPECT_EQ(engine.document(), slot.address())
        << "premise: the engine still holds the old pointer";

    EXPECT_FALSE(engine.autosaveNow()) << "a tick on a dead document writes nothing";
    EXPECT_FALSE(flushed)
        << "autosaveNow() went past its liveness check on a dead document";
    EXPECT_FALSE(engine.hasRecovery());
    engine.clearRecovery();   // File > Save and close call this; must not touch the document

    // A new document at the SAME address, and a rebind.
    doc = slot.emplace(pdfe::core::Document::open(ctx, second));
    ASSERT_EQ(doc, slot.address());
    EXPECT_FALSE(engine.isBoundToLiveDocument())
        << "a new Document at the old address is not the document the engine "
           "was bound to; only a rebind makes it so";
    engine.rebindDocument(doc, second);
    EXPECT_TRUE(engine.isBoundToLiveDocument());
    EXPECT_EQ(engine.document(), doc);
    EXPECT_EQ(engine.sourcePath(), second);

    EXPECT_TRUE(engine.autosaveNow()) << "the rebound engine snapshots the dirty document";
    EXPECT_TRUE(flushed);
    EXPECT_TRUE(engine.hasRecovery());
    {
        QFile f(QString::fromStdString(engine.sidecarPath().string()));
        ASSERT_TRUE(f.open(QIODevice::ReadOnly));
        EXPECT_EQ(QJsonDocument::fromJson(f.readAll()).object()
                      .value(QStringLiteral("originalPath")).toString(),
                  QString::fromStdString(second.string()));
    }

    // Rebinding to "no document" clears the snapshot and goes quiet.
    engine.rebindDocument(nullptr, {});
    EXPECT_FALSE(engine.hasRecovery());
    EXPECT_FALSE(engine.isBoundToLiveDocument());
    EXPECT_FALSE(engine.autosaveNow());
}

// PdfCanvas::setDocument() releases the active tool's page when the document
// changes. "Changes" used to mean "the pointer differs"; a new Document at the
// old address kept the tool on a Page of the document that was gone.
TEST(SignReopenHoldersCanvas, SetDocumentReleasesTheToolPageWhenTheNewDocumentReusesTheAddress)
{
    QTemporaryDir tmp;
    ASSERT_TRUE(tmp.isValid());
    const auto dir = std::filesystem::path(tmp.path().toStdString());
    const auto withField = dir / "with_field.pdf";
    const auto plain = dir / "plain.pdf";
    std::filesystem::copy_file(fixturesDir() / "test_single.pdf", withField);
    std::filesystem::copy_file(fixturesDir() / "test_single.pdf", plain);

    auto ctx = std::make_shared<pdfe::core::MuPdfContext>();
    pdfe::forms::FormManager forms(ctx);
    pdfe::commands::UndoManager undo;
    const QRectF rect(100, 100, 200, 30);
    const QPointF onField = rect.center();
    const QPointF offField(500, 700);

    DocumentSlot slot;
    pdfe::core::Document* doc = slot.emplace(pdfe::core::Document::open(ctx, withField));
    ASSERT_NE(doc, nullptr);
    {
        auto page = doc->page(0);
        ASSERT_GE(forms.createFormField(page.get(), pdfe::forms::FormFieldType::Text,
                                        rect, "F1"), 0);
    }

    pdfe::ui::PdfCanvas canvas;
    canvas.resize(900, 1200);
    canvas.setDocument(doc, nullptr, nullptr);
    auto tool = std::make_unique<pdfe::forms::FormTool>(&forms, nullptr, &undo);
    pdfe::forms::FormTool* formTool = tool.get();
    canvas.setCurrentTool(std::move(tool));

    // PREMISE: the tool is bound to a Page of the first document.
    ASSERT_TRUE(canvas.clickByPdfCoord(0, onField.x(), onField.y()));
    ASSERT_TRUE(formTool->isEditingField())
        << "premise: a click on the first document's field starts an edit";
    ASSERT_TRUE(canvas.clickByPdfCoord(0, offField.x(), offField.y()));
    ASSERT_FALSE(formTool->isEditingField());

    // Replace the document with one that has NO field, at the same address.
    slot.destroy();
    doc = slot.emplace(pdfe::core::Document::open(ctx, plain));
    ASSERT_EQ(doc, slot.address());
    canvas.setDocument(doc, nullptr, nullptr);
    ASSERT_EQ(canvas.document(), doc);

    ASSERT_TRUE(canvas.clickByPdfCoord(0, onField.x(), onField.y()));
    EXPECT_FALSE(formTool->isEditingField())
        << "the click started an edit of a field that exists only in the "
           "replaced document: the tool is still on that document's Page";

    canvas.clearDocument();
}

// ---------------------------------------------------------------------------
// Class-level control. The defect class is "a site replaces the Document
// object and repoints only the holders its author remembered". This reads
// MainWindow.cpp and requires every site that assigns or resets document_,
// outside openFile() and closeDocument() (which build and tear down
// everything), to be followed in the same function by a call to
// rebindDocumentHoldersAfterReplace(), the one shared list.
// ---------------------------------------------------------------------------
namespace {

struct ReplacementSite {
    std::string function;
    int line = 0;
    bool rebindFollows = false;
};

std::string stripLineComment(const std::string& line)
{
    const auto pos = line.find("//");
    return pos == std::string::npos ? line : line.substr(0, pos);
}

// Top-level definitions in MainWindow.cpp start in column 0 and name the
// function as MainWindow::name( on that line or the one that opens it.
std::string functionNameOn(const std::string& line)
{
    if (line.empty() || line[0] == ' ' || line[0] == '\t' || line[0] == '}' ||
        line[0] == '#' || line[0] == '{') {
        return {};
    }
    const std::string marker = "MainWindow::";
    const auto pos = line.find(marker);
    if (pos == std::string::npos) return {};
    const auto start = pos + marker.size();
    const auto paren = line.find('(', start);
    if (paren == std::string::npos) return {};
    return line.substr(start, paren - start);
}

bool replacesDocument(const std::string& code)
{
    if (code.find("document_.reset(") != std::string::npos) return true;
    // "document_ = ..." but not "document_ == ...", and not another member
    // whose name merely ends in document_.
    std::size_t from = 0;
    while (true) {
        const auto pos = code.find("document_", from);
        if (pos == std::string::npos) return false;
        from = pos + 9;
        if (pos > 0) {
            const char before = code[pos - 1];
            if (std::isalnum(static_cast<unsigned char>(before)) || before == '_') continue;
        }
        std::size_t i = pos + 9;
        while (i < code.size() && code[i] == ' ') ++i;
        if (i < code.size() && code[i] == '=' &&
            (i + 1 >= code.size() || code[i + 1] != '=')) {
            return true;
        }
    }
}

std::vector<ReplacementSite> documentReplacementSites()
{
    const auto source = std::filesystem::path(TEST_FIXTURES_DIR).parent_path().parent_path()
                        / "src" / "ui" / "MainWindow.cpp";
    std::ifstream in(source, std::ios::binary);
    std::vector<ReplacementSite> sites;
    std::string line;
    std::string function;
    int lineNo = 0;
    while (std::getline(in, line)) {
        ++lineNo;
        const std::string name = functionNameOn(line);
        if (!name.empty()) function = name;
        const std::string code = stripLineComment(line);
        if (code.find("rebindDocumentHoldersAfterReplace(") != std::string::npos) {
            for (auto& site : sites) {
                if (site.function == function) site.rebindFollows = true;
            }
        }
        if (replacesDocument(code)) {
            sites.push_back({function, lineNo, false});
        }
    }
    return sites;
}

} // namespace

TEST(SignReopenHoldersSource, EveryDocumentReplacementSiteCallsTheSharedRebind)
{
    const auto sites = documentReplacementSites();

    // PREMISE: the scan sees the sites known to exist, so it is not passing
    // because it reads nothing.
    int inOpen = 0, inClose = 0, inSign = 0;
    for (const auto& s : sites) {
        if (s.function == "openFile") ++inOpen;
        if (s.function == "closeDocument") ++inClose;
        if (s.function == "signTargetFieldWithOptions") ++inSign;
    }
    ASSERT_EQ(1, inOpen) << "premise: openFile() opens the document once";
    ASSERT_EQ(1, inClose) << "premise: closeDocument() resets the document once";
    // Five since GitHub #501: the sign releases the document before it flushes
    // the pending text alignments into the saved file, then reopens it.
    ASSERT_EQ(5, inSign)
        << "premise: the sign replaces the document at five sites (the "
           "release before the GitHub #501 alignment flush, two reopens, the "
           "recovery reopen, the failed-recovery reset)";

    for (const auto& s : sites) {
        if (s.function == "openFile" || s.function == "closeDocument") continue;
        EXPECT_TRUE(s.rebindFollows)
            << "MainWindow::" << s.function << " replaces document_ at line "
            << s.line << " and no call to rebindDocumentHoldersAfterReplace() "
               "follows it in that function. Everything openFile() bound to "
               "the old Document object is left on freed memory.";
    }
}
