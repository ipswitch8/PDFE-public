// -*- coding: utf-8 -*-
//
// GitHub #515, GitHub #517, GitHub #501 — changes to a SIGNED document.
//
// Document::runSignedRewriteGuard (src/core/Document.cpp) refuses any full
// rewrite of a document carrying applied signatures once a destructive
// structural change has been made: page insert / import / move / delete and
// Apply Redactions all set needsFullGc(). It refuses Save AND Save As. The UI
// used to carry the change out first, so the user learned at the save that the
// open document could not be saved anywhere:
//
//   * #515 — Apply Redactions burnt the redactions in, cleared undo, and only
//     then had its in-place save refused.
//   * #517 — the page operations were carried out with no word, and the next
//     save was refused.
//
// Now the question comes first (ui/SignedChangeGuard.h). Cancel changes
// nothing; Proceed is the guard's own consent route (AcceptLoss) and the
// result behaves as the question said: the redacted document is saved over the
// file and its signature no longer verifies; changed pages can be saved only
// under a new name, and the signed file stays signed.
//
//   * #501 — signing wrote the document without the text alignments still
//     waiting in the alignment queue, so the next File > Save rewrote the
//     signed file to apply them. The sign flow now flushes the queue into the
//     file before it is signed.
//
// Every test drives the real MainWindow: the document is signed through the
// product's own sign flow (the GitHub #360 seam) and the questions are real
// modal QMessageBoxes, answered by clicking their buttons. Only the committed
// dummy test_signer.pfx ("test123") is used.

#include <gtest/gtest.h>

#include "core/BookmarkManager.h"
#include "core/Document.h"
#include "core/MuPdfContext.h"
#include "core/Page.h"
#include "redaction/RedactionManager.h"
#include "reflow/AlignmentPipeline.h"
#include "reflow/BlockParamsBuilder.h"
#include "reflow/ReflowTypes.h"
#include "signatures/SignatureData.h"
#include "signatures/SignatureManager.h"
#include "ui/MainWindow.h"
#include "ui/PdfCanvas.h"
#include "ui/SignedChangeGuard.h"
#include "ui/TestDialogSeam.h"

extern "C" {
#include <mupdf/fitz.h>
}

#include <QAbstractButton>
#include <QAction>
#include <QApplication>
#include <QMessageBox>
#include <QStandardPaths>
#include <QTemporaryDir>
#include <QTimer>

#include <filesystem>
#include <fstream>
#include <iterator>
#include <memory>
#include <stdexcept>
#include <string>
#include <vector>

namespace {

using pdfe::core::Document;

std::filesystem::path fixturesDir() { return std::filesystem::path(TEST_FIXTURES_DIR); }

void settle()
{
    for (int i = 0; i < 5; ++i) QApplication::processEvents();
}

std::string fileBytes(const std::filesystem::path& p)
{
    std::ifstream in(p, std::ios::binary);
    return std::string(std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>());
}

int pagesInFile(const std::filesystem::path& p)
{
    auto ctx = std::make_shared<pdfe::core::MuPdfContext>();
    auto doc = Document::open(ctx, p);
    return doc ? doc->pageCount() : -1;
}

// Does the first signature of the file at `p` still verify, i.e. is the signed
// revision intact (its digest matches)? -1 when it has no signature at all.
// "Modified after signing" is deliberately NOT asked: an incremental append
// after the signature (what an ordinary File > Save of a signed document does)
// leaves the signature valid over its own revision, while a full rewrite -
// what the guard is about - breaks the digest.
int firstSignatureValid(const std::filesystem::path& p)
{
    auto ctx = std::make_shared<pdfe::core::MuPdfContext>();
    auto doc = Document::open(ctx, p);
    if (!doc) return -1;
    pdfe::signatures::SignatureManager mgr(ctx);
    const auto sigs = mgr.listSignatures(doc.get());
    if (sigs.empty()) return -1;
    auto page = doc->page(sigs.front().pageIndex);
    // The test signer is self-signed, so the certificate is not asked either.
    // A byte range that no longer resolves can make verification throw: that
    // is "not valid" too.
    try {
        const auto r = mgr.verifySignature(doc.get(), page.get(), sigs.front().widgetIndex);
        return r.digestValid ? 1 : 0;
    } catch (const std::exception&) {
        return 0;
    }
}

// Text of page 0 of the file, as a viewer extracts it.
std::string pageText(const std::filesystem::path& pdf)
{
    std::string out;
    fz_context* ctx = fz_new_context(nullptr, nullptr, FZ_STORE_DEFAULT);
    fz_register_document_handlers(ctx);
    fz_document* doc = nullptr;
    fz_stext_page* stext = nullptr;
    fz_try(ctx) {
        doc = fz_open_document(ctx, pdf.string().c_str());
        stext = fz_new_stext_page_from_page_number(ctx, doc, 0, nullptr);
        for (fz_stext_block* b = stext->first_block; b; b = b->next) {
            if (b->type != FZ_STEXT_BLOCK_TEXT) continue;
            for (fz_stext_line* ln = b->u.t.first_line; ln; ln = ln->next) {
                for (fz_stext_char* ch = ln->first_char; ch; ch = ch->next)
                    if (ch->c > 0 && ch->c < 128) out.push_back(static_cast<char>(ch->c));
                out.push_back('\n');
            }
        }
    }
    fz_always(ctx) {
        if (stext) fz_drop_stext_page(ctx, stext);
        if (doc) fz_drop_document(ctx, doc);
    }
    fz_catch(ctx) {}
    fz_drop_context(ctx);
    return out;
}

struct Shown {
    std::string objectName;
    std::string title;
    std::string text;
};

}  // namespace

class SignedDocumentChanges : public ::testing::Test {
protected:
    enum class Answer { Proceed, Cancel };

    void SetUp() override
    {
        pfx_ = fixturesDir() / "test_signer.pfx";
        ASSERT_TRUE(std::filesystem::exists(pfx_)) << "test_signer.pfx fixture missing";
        savedTestMode_ = QStandardPaths::isTestModeEnabled();
        QStandardPaths::setTestModeEnabled(true);

        tempDir_ = std::make_unique<QTemporaryDir>();
        ASSERT_TRUE(tempDir_->isValid());
        dir_ = std::filesystem::path(tempDir_->path().toStdString());
        workPdf_ = dir_ / "three_pages.pdf";
        signedPdf_ = dir_ / "three_pages_signed.pdf";
        copyPdf_ = dir_ / "three_pages_copy.pdf";

        // Three pages, so every page operation has something to do.
        {
            auto ctx = std::make_shared<pdfe::core::MuPdfContext>();
            auto doc = Document::open(ctx, fixturesDir() / "test_single.pdf");
            ASSERT_TRUE(doc);
            doc->insertBlankPage(1, 612.0f, 792.0f);
            doc->insertBlankPage(2, 612.0f, 792.0f);
            doc->saveAs(workPdf_);
        }
        ASSERT_EQ(pagesInFile(workPdf_), 3);

        // Answers every modal: the signed-document question as `answer_`
        // says, the Delete Pages confirmation with Yes, anything else with OK.
        // Each one is recorded.
        clicker_ = std::make_unique<QTimer>();
        clicker_->setInterval(20);
        QObject::connect(clicker_.get(), &QTimer::timeout, [this]() {
            for (QWidget* w : QApplication::topLevelWidgets()) {
                auto* box = qobject_cast<QMessageBox*>(w);
                if (!box || !box->isVisible()) continue;
                shown_.push_back({box->objectName().toStdString(),
                                  box->windowTitle().toStdString(),
                                  box->text().toStdString()});
                if (box->objectName() == QLatin1String(pdfe::ui::signedchange::kDialogObjectName)) {
                    const char* name = answer_ == Answer::Proceed
                        ? pdfe::ui::signedchange::kProceedButtonObjectName
                        : pdfe::ui::signedchange::kCancelButtonObjectName;
                    if (auto* b = box->findChild<QAbstractButton*>(QString::fromLatin1(name)))
                        b->click();
                    else
                        box->reject();
                    continue;
                }
                QAbstractButton* b = box->button(QMessageBox::Yes);
                if (!b) b = box->button(QMessageBox::Ok);
                if (b) b->click(); else box->reject();
            }
        });
        clicker_->start();

        mw_ = std::make_unique<pdfe::ui::MainWindow>();
        settle();
        mw_->openFile(QString::fromStdString(workPdf_.string()));
        settle();
        ASSERT_NE(mw_->documentForTesting(), nullptr);
    }

    void TearDown() override
    {
        if (mw_) {
            mw_->setSignFlowTestInputsForTesting(std::nullopt);
            mw_->clearRecoveryForTesting();
        }
        mw_.reset();
        QApplication::processEvents();
        if (clicker_) clicker_->stop();
        clicker_.reset();
        while (!pdfe::ui::testseam::takeFileDialogPath().isEmpty()) {}
        tempDir_.reset();
        QStandardPaths::setTestModeEnabled(savedTestMode_);
    }

    // Sign through the real MainWindow flow; the window is then on signedPdf_.
    void signThroughTheProduct()
    {
        pdfe::ui::MainWindow::SignFlowTestInputs in;
        in.dialogAccepted = true;
        in.pfxPath = QString::fromStdString(pfx_.string());
        in.pfxPassword = QStringLiteral("test123");
        in.savePath = QString::fromStdString(signedPdf_.string());
        in.suppressErrorDialogs = true;
        mw_->setSignFlowTestInputsForTesting(in);
        mw_->triggerSignDocumentForTesting();
        settle();
        ASSERT_TRUE(mw_->lastSigningErrorForTesting().isEmpty())
            << "premise: the sign must succeed; got: "
            << mw_->lastSigningErrorForTesting().toStdString();
        ASSERT_NE(doc(), nullptr);
        ASSERT_GE(doc()->appliedSignatureCount(), 1) << "premise: the open document is signed";
        ASSERT_EQ(firstSignatureValid(signedPdf_), 1) << "premise: the signature verifies";
        shown_.clear();
    }

    Document* doc() const { return mw_->documentForTesting(); }

    void trigger(const char* actionName)
    {
        auto* a = mw_->findChild<QAction*>(QString::fromLatin1(actionName));
        ASSERT_NE(a, nullptr) << actionName;
        ASSERT_TRUE(a->isEnabled()) << actionName << " is disabled";
        a->trigger();
        settle();
    }

    // Run a page operation by its action. Move Up needs a page above it.
    void pageOperation(const std::string& action)
    {
        if (action == "insertPagesFromFileAction") {
            pdfe::ui::testseam::enqueueFileDialogPath(
                QString::fromStdString((fixturesDir() / "test_single.pdf").string()));
        }
        if (action == "movePageUpAction") {
            mw_->canvasForTesting()->goToPage(1);
            settle();
        }
        if (action == "deletePageAction") {
            // Not the signed page: the copy's signature must still be there
            // to be reported invalid.
            mw_->canvasForTesting()->goToPage(2);
            settle();
        }
        trigger(action.c_str());
        // A path the operation did not consume must not leak into the next.
        while (!pdfe::ui::testseam::takeFileDialogPath().isEmpty()) {}
    }

    int signedQuestionsShown() const
    {
        int n = 0;
        for (const auto& s : shown_)
            if (s.objectName == pdfe::ui::signedchange::kDialogObjectName) ++n;
        return n;
    }

    const Shown* lastSignedQuestion() const
    {
        for (auto it = shown_.rbegin(); it != shown_.rend(); ++it)
            if (it->objectName == pdfe::ui::signedchange::kDialogObjectName) return &*it;
        return nullptr;
    }

    bool shownWithTitle(const std::string& title) const
    {
        for (const auto& s : shown_)
            if (s.title == title) return true;
        return false;
    }

    // What "the document is untouched" means, captured and compared.
    struct State {
        int pages = 0;
        uint64_t version = 0;
        bool needsFullGc = false;
        bool acceptLoss = false;
        bool undoEnabled = false;
        bool recovery = false;
        int marks = 0;
        std::string fileBytes;
    };
    State capture()
    {
        State s;
        s.pages = doc()->pageCount();
        s.version = doc()->contentVersion();
        s.needsFullGc = doc()->needsFullGc();
        s.acceptLoss = doc()->signedRewritePolicy() == Document::SignedRewritePolicy::AcceptLoss;
        auto* undo = mw_->findChild<QAction*>(QStringLiteral("undoAction"));
        s.undoEnabled = undo && undo->isEnabled();
        s.recovery = mw_->hasRecoverySnapshotForTesting();
        pdfe::redaction::RedactionManager rm(doc()->context());
        s.marks = rm.pendingMarkCount(doc());
        s.fileBytes = fileBytes(signedPdf_);
        return s;
    }
    void expectSame(const State& a, const State& b, const std::string& where)
    {
        EXPECT_EQ(a.pages, b.pages) << where;
        EXPECT_EQ(a.version, b.version) << where << ": the document content changed";
        EXPECT_EQ(a.needsFullGc, b.needsFullGc) << where;
        EXPECT_EQ(a.acceptLoss, b.acceptLoss) << where << ": the signed-rewrite policy changed";
        EXPECT_EQ(a.undoEnabled, b.undoEnabled) << where << ": the undo stack changed";
        EXPECT_EQ(a.recovery, b.recovery) << where << ": the recovery state changed";
        EXPECT_EQ(a.marks, b.marks) << where;
        EXPECT_TRUE(a.fileBytes == b.fileBytes) << where << ": the signed file changed";
    }

    std::unique_ptr<QTemporaryDir> tempDir_;
    std::filesystem::path dir_, workPdf_, signedPdf_, copyPdf_, pfx_;
    std::unique_ptr<QTimer> clicker_;
    std::vector<Shown> shown_;
    Answer answer_ = Answer::Cancel;
    std::unique_ptr<pdfe::ui::MainWindow> mw_;
    bool savedTestMode_ = false;
};

// ---------------------------------------------------------------------------
// GitHub #517 — page operations, one test of each answer for each kind.

class SignedDocumentPageOperation
    : public SignedDocumentChanges,
      public ::testing::WithParamInterface<std::pair<const char*, int>> {};

TEST_P(SignedDocumentPageOperation, CancelLeavesTheSignedDocumentUntouched)
{
    ASSERT_NO_FATAL_FAILURE(signThroughTheProduct());
    const State before = capture();
    answer_ = Answer::Cancel;
    pageOperation(GetParam().first);

    ASSERT_EQ(signedQuestionsShown(), 1) << "no question before the page operation";
    const Shown* q = lastSignedQuestion();
    EXPECT_NE(q->text.find("digital signature"), std::string::npos) << q->text;
    EXPECT_NE(q->text.find("Save As"), std::string::npos) << q->text;
    expectSame(before, capture(), GetParam().first);
}

TEST_P(SignedDocumentPageOperation, ProceedChangesThePagesOnceAndOnlySaveAsSavesThem)
{
    ASSERT_NO_FATAL_FAILURE(signThroughTheProduct());
    const std::string signedBytes = fileBytes(signedPdf_);
    answer_ = Answer::Proceed;
    pageOperation(GetParam().first);

    ASSERT_EQ(signedQuestionsShown(), 1);
    EXPECT_EQ(doc()->pageCount(), 3 + GetParam().second) << "the operation was not carried out";
    EXPECT_TRUE(doc()->sessionRequiresFullRewrite())
        << "premise: the operation forces a full rewrite of the signed file";

    // No second question in the same session.
    pageOperation("insertBlankPageAction");
    EXPECT_EQ(signedQuestionsShown(), 1) << "asked again for the same document";
    const int pagesNow = doc()->pageCount();

    // File > Save goes to Save As; the signed file is not overwritten.
    pdfe::ui::testseam::enqueueFileDialogPath(QString::fromStdString(copyPdf_.string()));
    trigger("saveAction");
    EXPECT_FALSE(shownWithTitle("Save Error")) << "the save was refused";
    EXPECT_TRUE(fileBytes(signedPdf_) == signedBytes) << "the signed file was overwritten";
    EXPECT_EQ(firstSignatureValid(signedPdf_), 1) << "the signed file no longer verifies";
    ASSERT_TRUE(std::filesystem::exists(copyPdf_)) << "File > Save did not offer Save As";
    EXPECT_EQ(pagesInFile(copyPdf_), pagesNow) << "the copy lacks the changed pages";
    EXPECT_EQ(firstSignatureValid(copyPdf_), 0)
        << "as the question said, the copy's signature is reported invalid";
}

INSTANTIATE_TEST_SUITE_P(
    EachKind, SignedDocumentPageOperation,
    ::testing::Values(std::make_pair("insertBlankPageAction", 1),
                      std::make_pair("insertPagesFromFileAction", 1),
                      std::make_pair("movePageUpAction", 0),
                      std::make_pair("movePageDownAction", 0),
                      std::make_pair("deletePageAction", -1)),
    [](const ::testing::TestParamInfo<std::pair<const char*, int>>& info) {
        std::string n = info.param.first;
        return n.substr(0, n.size() - std::string("Action").size());
    });

TEST_F(SignedDocumentChanges, SaveAsCannotOverwriteTheSignedFileAfterAPageChange)
{
    ASSERT_NO_FATAL_FAILURE(signThroughTheProduct());
    const std::string signedBytes = fileBytes(signedPdf_);
    answer_ = Answer::Proceed;
    pageOperation("insertBlankPageAction");
    ASSERT_EQ(doc()->pageCount(), 4);

    pdfe::ui::testseam::enqueueFileDialogPath(QString::fromStdString(signedPdf_.string()));
    trigger("saveAsAction");
    bool refused = false;
    for (const auto& s : shown_)
        if (s.objectName == "signedOriginalSaveAsRefusedDialog") refused = true;
    EXPECT_TRUE(refused) << "Save As over the signed file was not refused";
    EXPECT_TRUE(fileBytes(signedPdf_) == signedBytes) << "the signed file was overwritten";
    EXPECT_EQ(firstSignatureValid(signedPdf_), 1);
}

TEST_F(SignedDocumentChanges, AnUnsignedDocumentIsNotAsked)
{
    answer_ = Answer::Cancel;  // would cancel, if anything asked
    ASSERT_EQ(doc()->appliedSignatureCount(), 0) << "premise: unsigned";
    pageOperation("insertBlankPageAction");
    pageOperation("movePageDownAction");
    EXPECT_EQ(signedQuestionsShown(), 0);
    EXPECT_EQ(doc()->pageCount(), 4);
    EXPECT_EQ(doc()->signedRewritePolicy(), Document::SignedRewritePolicy::Refuse);
}

// ---------------------------------------------------------------------------
// GitHub #515 — Apply Redactions on a signed document.

TEST_F(SignedDocumentChanges, CancellingApplyRedactionsLeavesTheSignedDocumentUntouched)
{
    ASSERT_NO_FATAL_FAILURE(signThroughTheProduct());
    ASSERT_TRUE(mw_->canvasForTesting()->addRedactionMarkAtPdfRect(0, QRectF(100, 100, 200, 60)));
    settle();
    const State before = capture();
    ASSERT_EQ(before.marks, 1) << "premise: one pending mark";

    answer_ = Answer::Cancel;
    trigger("applyRedactionsAction");
    ASSERT_EQ(signedQuestionsShown(), 1) << "the confirmation did not mention the signature";
    const Shown* q = lastSignedQuestion();
    EXPECT_NE(q->text.find("permanently and irreversibly remove content"), std::string::npos)
        << "the confirmation lost what it confirms: " << q->text;
    EXPECT_NE(q->text.find("invalid"), std::string::npos) << q->text;
    EXPECT_EQ(shown_.size(), 1u) << "more than one question was shown";
    expectSame(before, capture(), "after Cancel");
}

TEST_F(SignedDocumentChanges, ProceedingAppliesSavesOverTheFileAndInvalidatesTheSignature)
{
    ASSERT_NO_FATAL_FAILURE(signThroughTheProduct());
    ASSERT_TRUE(mw_->canvasForTesting()->addRedactionMarkAtPdfRect(0, QRectF(100, 100, 200, 60)));
    settle();
    const std::string signedBytes = fileBytes(signedPdf_);

    answer_ = Answer::Proceed;
    trigger("applyRedactionsAction");
    ASSERT_EQ(signedQuestionsShown(), 1);
    EXPECT_FALSE(shownWithTitle("Redaction Save Error"))
        << "the save the user consented to was still refused";
    ASSERT_NE(doc(), nullptr);
    pdfe::redaction::RedactionManager rm(doc()->context());
    EXPECT_EQ(rm.pendingMarkCount(doc()), 0) << "the redaction was not applied";
    EXPECT_FALSE(fileBytes(signedPdf_) == signedBytes) << "nothing was saved over the file";
    EXPECT_NE(firstSignatureValid(signedPdf_), 1)
        << "as the question said, the signature no longer verifies";
}

TEST_F(SignedDocumentChanges, AnUnsignedDocumentGetsTheUsualConfirmation)
{
    ASSERT_TRUE(mw_->canvasForTesting()->addRedactionMarkAtPdfRect(0, QRectF(100, 100, 200, 60)));
    settle();
    trigger("applyRedactionsAction");
    EXPECT_EQ(signedQuestionsShown(), 0);
    ASSERT_FALSE(shown_.empty());
    EXPECT_EQ(shown_.front().title, "Apply Redactions");
    EXPECT_EQ(shown_.front().text.find("signature"), std::string::npos) << shown_.front().text;
}

// ---------------------------------------------------------------------------
// GitHub #501 — signing flushes the text-alignment queue.

TEST_F(SignedDocumentChanges, SigningAppliesPendingAlignmentsAndTheNextSaveLeavesTheSignedFileAlone)
{
    using namespace pdfe::reflow;
    auto* pipeline = mw_->alignmentPipelineForTesting();
    ASSERT_NE(pipeline, nullptr);
    pipeline->queueAlignment(
        0, BlockParamsBuilder::build("SIGNED ALIGN MARKER", QRectF(72.0, 400.0, 400.0, 40.0),
                                     14.0f, Alignment::Center));
    ASSERT_EQ(pipeline->pendingPageCount(), 1u) << "premise: an alignment is waiting";

    ASSERT_NO_FATAL_FAILURE(signThroughTheProduct());
    EXPECT_EQ(mw_->alignmentPipelineForTesting()->pendingPageCount(), 0u)
        << "the alignment is still queued after the sign";
    EXPECT_NE(pageText(signedPdf_).find("SIGNED ALIGN MARKER"), std::string::npos)
        << "the signed file lacks the alignment that was waiting";

    const std::string signedBytes = fileBytes(signedPdf_);
    trigger("saveAction");
    // An incremental append is allowed; a rewrite of the signed revision is not.
    const std::string after = fileBytes(signedPdf_);
    EXPECT_TRUE(after.size() >= signedBytes.size()
                && after.compare(0, signedBytes.size(), signedBytes) == 0)
        << "the Save after the sign rewrote the signed revision";
    EXPECT_EQ(firstSignatureValid(signedPdf_), 1) << "the signature no longer verifies";
}


// The same Save with nothing queued: no edit at all since the sign. It used to
// full-rewrite the file anyway, because File > Save always committed the
// bookmark tree, and committing an unchanged tree marked a full rewrite; the
// signature was destroyed with no question and no refusal.
TEST_F(SignedDocumentChanges, AnUneditedSaveAfterSigningKeepsTheSignedRevision)
{
    ASSERT_NO_FATAL_FAILURE(signThroughTheProduct());
    const std::string signedBytes = fileBytes(signedPdf_);
    trigger("saveAction");
    const std::string after = fileBytes(signedPdf_);
    EXPECT_TRUE(after.size() >= signedBytes.size()
                && after.compare(0, signedBytes.size(), signedBytes) == 0)
        << "the Save rewrote the signed revision (" << signedBytes.size() << " -> "
        << after.size() << " bytes)";
    EXPECT_EQ(firstSignatureValid(signedPdf_), 1) << "the signature no longer verifies";
}

// The mechanism under the test above, at the unit level.
TEST(BookmarkCommitDirtiness, AnUneditedTreeIsNotWrittenAndForcesNoFullRewrite)
{
    auto ctx = std::make_shared<pdfe::core::MuPdfContext>();
    auto doc = Document::open(ctx, fixturesDir() / "test_single.pdf");
    ASSERT_TRUE(doc);
    pdfe::core::BookmarkManager mgr(ctx);
    mgr.load(doc.get());
    EXPECT_FALSE(mgr.hasUncommittedChanges());
    mgr.commit(doc.get());
    EXPECT_FALSE(doc->sessionRequiresFullRewrite())
        << "committing an unchanged outline forced a full rewrite";

    mgr.createBookmark({}, "Edited", pdfe::core::BookmarkDest{});
    EXPECT_TRUE(mgr.hasUncommittedChanges());
    mgr.commit(doc.get());
    EXPECT_TRUE(doc->sessionRequiresFullRewrite()) << "an edited outline must still be written";
    EXPECT_FALSE(mgr.hasUncommittedChanges());
    EXPECT_EQ(pdfe::core::BookmarkManager(ctx).load(doc.get()).size(), 1u)
        << "the edited outline did not reach the document";
}
