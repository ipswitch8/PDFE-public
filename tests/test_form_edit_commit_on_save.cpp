// -*- coding: utf-8 -*-
//
// Text being typed into a form field is not lost by a save (DCA 0134, "Defect
// C" of the 2026-11-28 form/sign investigation).
//
// THE DEFECT
// ----------
// The Form Tool keeps the text of an edit in its own buffer until the edit is
// committed, and it was committed only by leaving the field (a click
// elsewhere, Tab, Return, a tool switch). Nothing committed it before the
// document was written. So: create a text field, click it, type, press Ctrl+S
// -- the file was saved with an empty field, and because the save released
// the tool's page the buffer was discarded as well and the field was redrawn
// empty. Save As, the save inside the signing flow, and the autosave recovery
// snapshot wrote the same empty field. The Form Properties panel's value box,
// which commits on focus-out, lost its text to Ctrl+S the same way.
//
// WHAT THESE TESTS DO
// -------------------
// Each one creates a text field with the real Form Tool, clicks it, types,
// and then writes the document one way WITHOUT leaving the field. It then
// opens what was written with a Document of its own and requires the typed
// value in the field AND dark pixels inside the field's rectangle when the
// page is rendered (the appearance stream, which is what a reader shows). The
// empty-field premise (no dark pixels) is asserted first, so the render
// oracle cannot pass on an empty field.
//
// KEYBOARD: tests/helpers/real_keyboard.h through tests/helpers/
// form_window_fixture.h. Focus comes from a real mouse click at the field's
// own rectangle; the focus widget is asserted; keys go to the top-level
// QWindow. Ctrl+S and Ctrl+Shift+S are sent as key chords to the window and
// reach saveAction / saveAsAction through their shortcuts. One test triggers
// File > Save through the QAction as well; it is an addition, not the
// Ctrl+S test.
//
// No dialog is shown: Save As takes its path from testseam's file-dialog
// queue and the signing flow from SignFlowTestInputs. Recovery snapshots go
// to Qt's test data location.
//
// MUTATIONS KILLED: docs/audit/dca/0134 and the pipeline's
// evidence/phase-3/mutation-checks.md.

#include <gtest/gtest.h>

#include "helpers/form_window_fixture.h"

#include "annotations/AnnotationManager.h"
#include "signatures/SignatureData.h"
#include "signatures/SignatureManager.h"
#include "ui/FormFieldPropertiesPanel.h"
#include "ui/TestDialogSeam.h"

#include <QImage>
#include <QLineEdit>

using namespace pdfe;
namespace realkb = pdfe::test::realkb;
using pdfe::test::fieldInFile;
using pdfe::test::fieldsInFile;
using pdfe::test::inkInField;
using pdfe::test::inkInFieldOfFile;

namespace {

const QString kTyped = QStringLiteral("typed 42");
const QRectF kFieldRect(100, 120, 240, 40);

int signaturesInFile(const std::filesystem::path& path)
{
    auto ctx = std::make_shared<core::MuPdfContext>();
    auto doc = core::Document::open(ctx, path);
    if (!doc) return -1;
    signatures::SignatureManager mgr(ctx);
    return static_cast<int>(mgr.listSignatures(doc.get()).size());
}

} // namespace

class FormEditCommitOnSave : public pdfe::test::FormWindowFixture {
protected:
    // A one-page document, a text field placed with the Form Tool, clicked
    // with the real mouse, and kTyped typed into it with the real keyboard.
    // The edit is left IN PROGRESS.
    void createFieldAndType(const char* fixture = "test_single.pdf")
    {
        ASSERT_NO_FATAL_FAILURE(copyFixture(fixture));
        ASSERT_NO_FATAL_FAILURE(openWindow(workPdf_));
        ASSERT_NO_FATAL_FAILURE(placeField(forms::FormFieldType::Text, kFieldRect, &field_));
        typeIntoField();
    }

    void typeIntoField()
    {
        // Premise for the render oracle: the empty field has no dark pixels.
        ASSERT_EQ(inkInField(mw_->documentForTesting(), field_), 0)
            << "premise: an empty field renders no text";
        ASSERT_TRUE(clickField(field_));
        ASSERT_NE(formTool(), nullptr);
        ASSERT_TRUE(formTool()->isEditingField()) << "the click on the field did not start an edit";
        ASSERT_TRUE(realkb::typeText(mw_.get(), canvas_, kTyped));
        settle();
        ASSERT_EQ(formTool()->editBufferForTesting(), kTyped.toStdString());
        // Premise: the edit is in progress and NOT in the document yet.
        ASSERT_TRUE(formTool()->isEditingField());
        const auto live = liveField(field_.fieldName);
        ASSERT_TRUE(live.has_value());
        ASSERT_EQ(live->value, "") << "premise: the typed text is not committed yet";
    }

    // The file at @p path holds @p value in the field and draws it.
    void expectFileHasValue(const std::filesystem::path& path, const std::string& value,
                            const char* where)
    {
        ASSERT_TRUE(std::filesystem::exists(path)) << where;
        const auto saved = fieldInFile(path, field_.fieldName);
        ASSERT_TRUE(saved.has_value()) << where << ": the field is not in the written file";
        EXPECT_EQ(saved->value, value) << where << ": the written file does not hold the typed text";
        EXPECT_GT(inkInFieldOfFile(path, *saved), 0)
            << where << ": the field in the written file draws no text";
    }

    // The window still shows the text and the same edit is still open.
    void expectStillEditingWith(const std::string& value, const char* where)
    {
        ASSERT_NE(formTool(), nullptr) << where << ": the Form Tool was replaced";
        EXPECT_TRUE(formTool()->isEditingField()) << where << ": the edit was closed";
        EXPECT_EQ(formTool()->editBufferForTesting(), value)
            << where << ": the field on screen no longer shows the typed text";
        EXPECT_EQ(formTool()->cursorPositionForTesting(), static_cast<int>(value.size()))
            << where << ": the caret moved";
        EXPECT_TRUE(realkb::focusIsOn(mw_.get(), canvas_)) << where;
        const auto live = liveField(field_.fieldName);
        ASSERT_TRUE(live.has_value()) << where;
        EXPECT_EQ(live->value, value) << where << ": the live document does not hold the text";
        EXPECT_GT(inkInField(mw_->documentForTesting(), *live), 0)
            << where << ": the page under the edit was redrawn with an empty field";
    }

    ui::MainWindow::SignFlowTestInputs signInputs(const std::filesystem::path& savePath) const
    {
        ui::MainWindow::SignFlowTestInputs in;
        in.dialogAccepted = true;
        in.pfxPath = QString::fromStdString(
            (std::filesystem::path(TEST_FIXTURES_DIR) / "test_signer.pfx").string());
        in.pfxPassword = QStringLiteral("test123");
        in.savePath = QString::fromStdString(savePath.string());
        in.suppressErrorDialogs = true;
        return in;
    }

    forms::FormFieldData field_;
};

// --- File > Save ----------------------------------------------------------

// The reported sequence: type, press Ctrl+S, do not click anywhere.
TEST_F(FormEditCommitOnSave, CtrlSDuringAnEditSavesTheTypedText)
{
    ASSERT_NO_FATAL_FAILURE(createFieldAndType());

    ASSERT_TRUE(pressShortcutOf(QStringLiteral("saveAction"), canvas_));

    EXPECT_TRUE(undo_->isClean()) << "the document is still modified after Ctrl+S";
    expectFileHasValue(workPdf_, kTyped.toStdString(), "after Ctrl+S");
    expectStillEditingWith(kTyped.toStdString(), "after Ctrl+S");
}

// File > Save through the QAction, in addition to the key chord above.
TEST_F(FormEditCommitOnSave, FileSaveActionDuringAnEditSavesTheTypedText)
{
    ASSERT_NO_FATAL_FAILURE(createFieldAndType());

    auto* save = mw_->findChild<QAction*>(QStringLiteral("saveAction"));
    ASSERT_NE(save, nullptr);
    ASSERT_TRUE(save->isEnabled());
    save->trigger();
    settle();

    EXPECT_TRUE(undo_->isClean());
    expectFileHasValue(workPdf_, kTyped.toStdString(), "after File > Save");
    expectStillEditingWith(kTyped.toStdString(), "after File > Save");
}

// After Ctrl+S the user keeps typing in the same field, with no click.
TEST_F(FormEditCommitOnSave, TypingContinuesInTheSameFieldAfterCtrlS)
{
    ASSERT_NO_FATAL_FAILURE(createFieldAndType());
    ASSERT_TRUE(pressShortcutOf(QStringLiteral("saveAction"), canvas_));
    ASSERT_TRUE(undo_->isClean());
    const int stackAfterSave = undo_->undoStackSize();

    // No click: the keys go wherever the focus is, which must be the canvas,
    // and the Form Tool must still be editing the same field.
    ASSERT_TRUE(realkb::typeText(mw_.get(), canvas_, QStringLiteral(" more")));
    settle();
    ASSERT_NE(formTool(), nullptr);
    ASSERT_TRUE(formTool()->isEditingField()) << "the save ended the edit";
    const std::string all = (kTyped + QStringLiteral(" more")).toStdString();
    EXPECT_EQ(formTool()->editBufferForTesting(), all)
        << "the keys typed after Ctrl+S did not continue the same edit";
    // Typing alone commits nothing: the saved document is still clean.
    EXPECT_TRUE(undo_->isClean());
    EXPECT_EQ(undo_->undoStackSize(), stackAfterSave);

    // Backspace still edits the same buffer.
    ASSERT_TRUE(realkb::pressKey(mw_.get(), canvas_, Qt::Key_Backspace));
    settle();
    EXPECT_EQ(formTool()->editBufferForTesting(), all.substr(0, all.size() - 1));
    ASSERT_TRUE(realkb::typeText(mw_.get(), canvas_, QStringLiteral("e")));
    settle();

    // A second Ctrl+S writes the longer text.
    ASSERT_TRUE(pressShortcutOf(QStringLiteral("saveAction"), canvas_));
    EXPECT_TRUE(undo_->isClean());
    expectFileHasValue(workPdf_, all, "after the second Ctrl+S");
    expectStillEditingWith(all, "after the second Ctrl+S");
}

// The caret is in the MIDDLE of the text when Ctrl+S is pressed. What is typed
// next goes in at the caret, not at the end: the save put the caret back.
TEST_F(FormEditCommitOnSave, TextTypedAfterCtrlSLandsAtTheCaretLeftInTheMiddle)
{
    ASSERT_NO_FATAL_FAILURE(createFieldAndType());   // "typed 42", caret at the end
    for (int i = 0; i < 3; ++i) {
        ASSERT_TRUE(realkb::pressKey(mw_.get(), canvas_, Qt::Key_Left));
    }
    settle();
    const int middle = static_cast<int>(kTyped.size()) - 3;   // before " 42"
    ASSERT_EQ(formTool()->cursorPositionForTesting(), middle)
        << "premise: three Left presses moved the caret before \" 42\"";

    ASSERT_TRUE(pressShortcutOf(QStringLiteral("saveAction"), canvas_));

    ASSERT_NE(formTool(), nullptr);
    ASSERT_TRUE(formTool()->isEditingField()) << "the save ended the edit";
    EXPECT_EQ(formTool()->cursorPositionForTesting(), middle)
        << "the save moved the caret";
    ASSERT_TRUE(realkb::typeText(mw_.get(), canvas_, QStringLiteral("XY")));
    settle();
    const std::string expected = "typedXY 42";
    EXPECT_EQ(formTool()->editBufferForTesting(), expected)
        << "text typed after Ctrl+S did not go in where the caret was";
    EXPECT_EQ(formTool()->cursorPositionForTesting(), middle + 2);

    // Home, then a character at the very start, and the file gets it all.
    ASSERT_TRUE(realkb::pressKey(mw_.get(), canvas_, Qt::Key_Home));
    ASSERT_TRUE(realkb::typeText(mw_.get(), canvas_, QStringLiteral(">")));
    settle();
    ASSERT_TRUE(pressShortcutOf(QStringLiteral("saveAction"), canvas_));
    expectFileHasValue(workPdf_, ">" + expected, "after the second Ctrl+S");
    EXPECT_EQ(formTool()->editBufferForTesting(), ">" + expected);
    EXPECT_EQ(formTool()->cursorPositionForTesting(), 1)
        << "the second save moved the caret from just after the first character";
}

// The commits a save makes are ordinary undo steps, one per save that had new
// text, and they survive the save's page rebuild.
TEST_F(FormEditCommitOnSave, UndoAfterSavingDuringAnEditStepsBackThroughTheSavedValues)
{
    ASSERT_NO_FATAL_FAILURE(createFieldAndType());
    const int stackBefore = undo_->undoStackSize();   // the field's creation
    ASSERT_TRUE(pressShortcutOf(QStringLiteral("saveAction"), canvas_));
    EXPECT_EQ(undo_->undoStackSize(), stackBefore + 1) << "one undo step for the typed text";

    ASSERT_TRUE(realkb::typeText(mw_.get(), canvas_, QStringLiteral("!")));
    ASSERT_TRUE(clickOnPage(0, emptyPointNear(field_)));   // commit by leaving the field
    const std::string longer = (kTyped + QStringLiteral("!")).toStdString();
    {
        const auto live = liveField(field_.fieldName);
        ASSERT_TRUE(live.has_value());
        ASSERT_EQ(live->value, longer);
    }
    EXPECT_FALSE(undo_->isClean()) << "text committed after the save must make the document modified";
    EXPECT_EQ(undo_->undoStackSize(), stackBefore + 2);

    // Ctrl+Z, as a key chord: back to what was saved, and the document is
    // clean again because that is the saved state.
    ASSERT_TRUE(pressShortcutOf(QStringLiteral("undoAction"), canvas_));
    {
        const auto live = liveField(field_.fieldName);
        ASSERT_TRUE(live.has_value());
        EXPECT_EQ(live->value, kTyped.toStdString());
    }
    EXPECT_TRUE(undo_->isClean());

    // Again: the text the save committed is undone; the field is empty.
    ASSERT_TRUE(pressShortcutOf(QStringLiteral("undoAction"), canvas_));
    {
        const auto live = liveField(field_.fieldName);
        ASSERT_TRUE(live.has_value()) << "the second undo must undo the value, not the field";
        EXPECT_EQ(live->value, "");
    }
    EXPECT_FALSE(undo_->isClean());
}

// Ctrl+S with an edit open but nothing typed: no undo step, nothing modified,
// and the edit stays open.
TEST_F(FormEditCommitOnSave, CtrlSWithAnUnchangedEditAddsNoUndoStepAndStaysClean)
{
    ASSERT_NO_FATAL_FAILURE(createFieldAndType());
    ASSERT_TRUE(pressShortcutOf(QStringLiteral("saveAction"), canvas_));
    ASSERT_TRUE(undo_->isClean());
    const int stack = undo_->undoStackSize();
    const auto sizeOnDisk = std::filesystem::file_size(workPdf_);
    ASSERT_GT(sizeOnDisk, 0u);

    // The edit is open and its text equals the saved value. Save again.
    ASSERT_TRUE(pressShortcutOf(QStringLiteral("saveAction"), canvas_));

    EXPECT_EQ(undo_->undoStackSize(), stack) << "an unchanged edit must not add an undo step";
    EXPECT_TRUE(undo_->isClean());
    expectFileHasValue(workPdf_, kTyped.toStdString(), "after a save with nothing new typed");
    expectStillEditingWith(kTyped.toStdString(), "after a save with nothing new typed");
}

// A field that was only clicked, in a document with no other change: Ctrl+S
// must not make an undo step out of an edit that changed nothing.
TEST_F(FormEditCommitOnSave, CtrlSWithAnUntouchedEditInACleanDocumentChangesNothing)
{
    ASSERT_NO_FATAL_FAILURE(copyFixture("test_form.pdf"));
    ASSERT_NO_FATAL_FAILURE(openWindow(workPdf_));
    std::optional<forms::FormFieldData> text;
    for (const auto& f : liveFields())
        if (f.type == forms::FormFieldType::Text && !f.isReadOnly && f.pageIndex == 0) {
            text = f;
            break;
        }
    ASSERT_TRUE(text.has_value()) << "test_form.pdf has no editable text field on page 0";
    field_ = *text;

    ASSERT_TRUE(clickField(field_));
    ASSERT_TRUE(formTool()->isEditingField());
    ASSERT_EQ(undo_->undoStackSize(), 0);
    ASSERT_TRUE(undo_->isClean());

    ASSERT_TRUE(pressShortcutOf(QStringLiteral("saveAction"), canvas_));

    EXPECT_EQ(undo_->undoStackSize(), 0) << "an untouched edit made an undo step";
    EXPECT_TRUE(undo_->isClean());
    ASSERT_NE(formTool(), nullptr);
    EXPECT_TRUE(formTool()->isEditingField()) << "the save closed an edit the user had open";
    EXPECT_EQ(formTool()->editBufferForTesting(), field_.value);
    const auto saved = fieldInFile(workPdf_, field_.fieldName);
    ASSERT_TRUE(saved.has_value());
    EXPECT_EQ(saved->value, field_.value);
}

// The Form Properties panel's value box commits on focus-out or Return.
// Ctrl+S with the focus still in it must not lose what was typed there.
TEST_F(FormEditCommitOnSave, CtrlSWhileTypingInThePropertiesPanelSavesTheTypedText)
{
    ASSERT_NO_FATAL_FAILURE(copyFixture("test_single.pdf"));
    ASSERT_NO_FATAL_FAILURE(openWindow(workPdf_));
    ASSERT_NO_FATAL_FAILURE(placeField(forms::FormFieldType::Text, kFieldRect, &field_));
    ASSERT_EQ(inkInField(mw_->documentForTesting(), field_), 0);
    ASSERT_TRUE(clickField(field_));   // selects the field; the panel shows it

    auto* editor = mw_->findChild<QLineEdit*>(QStringLiteral("formFieldTextEdit"));
    ASSERT_NE(editor, nullptr);
    ASSERT_TRUE(realkb::clickWidget(editor));
    ASSERT_TRUE(realkb::typeText(mw_.get(), editor, kTyped));
    settle();
    ASSERT_EQ(editor->text(), kTyped);
    {
        const auto live = liveField(field_.fieldName);
        ASSERT_TRUE(live.has_value());
        ASSERT_EQ(live->value, "") << "premise: the panel has not committed yet";
    }

    ASSERT_TRUE(pressShortcutOf(QStringLiteral("saveAction"), editor));

    EXPECT_TRUE(undo_->isClean());
    expectFileHasValue(workPdf_, kTyped.toStdString(), "after Ctrl+S in the panel");
    EXPECT_EQ(editor->text(), kTyped) << "the panel's value box lost its text";
    EXPECT_TRUE(realkb::focusIsOn(mw_.get(), editor)) << "the save moved the focus";
    const auto live = liveField(field_.fieldName);
    ASSERT_TRUE(live.has_value());
    EXPECT_EQ(live->value, kTyped.toStdString());
}

// --- Save As --------------------------------------------------------------

TEST_F(FormEditCommitOnSave, SaveAsDuringAnEditSavesTheTypedText)
{
    ASSERT_NO_FATAL_FAILURE(createFieldAndType());
    const auto target = dir_ / "saved_as.pdf";
    ui::testseam::fileDialogPathQueue().clear();
    ui::testseam::enqueueFileDialogPath(QString::fromStdString(target.string()));

    // Ctrl+Shift+S as a key chord to the window.
    ASSERT_TRUE(pressShortcutOf(QStringLiteral("saveAsAction"), canvas_));
    ASSERT_TRUE(ui::testseam::fileDialogPathQueue().isEmpty())
        << "premise: Save As consumed the injected path";

    EXPECT_TRUE(undo_->isClean());
    expectFileHasValue(target, kTyped.toStdString(), "after Save As");
    expectStillEditingWith(kTyped.toStdString(), "after Save As");

    // And the edit goes on, into the new file.
    ASSERT_TRUE(realkb::typeText(mw_.get(), canvas_, QStringLiteral("+")));
    ASSERT_TRUE(pressShortcutOf(QStringLiteral("saveAction"), canvas_));
    expectFileHasValue(target, (kTyped + QStringLiteral("+")).toStdString(),
                       "after typing on and Ctrl+S following a Save As");
}

// The Save As automation pipe (PDFE_TEST_PIPES) promises to write what Save As
// writes. Writing a path into the pipe is how the pipe is driven; it is not
// typing into a field. The field's text is typed with the real keyboard.
TEST_F(FormEditCommitOnSave, TheSaveAsPipeDuringAnEditSavesTheTypedText)
{
    const bool hadPipes = qEnvironmentVariableIsSet("PDFE_TEST_PIPES");
    const QByteArray savedPipes = qgetenv("PDFE_TEST_PIPES");
    qputenv("PDFE_TEST_PIPES", "1");
    struct Restore {
        bool had;
        QByteArray value;
        ~Restore()
        {
            if (had) qputenv("PDFE_TEST_PIPES", value);
            else qunsetenv("PDFE_TEST_PIPES");
        }
    } restore{hadPipes, savedPipes};

    ASSERT_NO_FATAL_FAILURE(createFieldAndType());
    auto* pipe = mw_->findChild<QLineEdit*>(QStringLiteral("testSaveAsPipe"));
    ASSERT_NE(pipe, nullptr) << "premise: the window was built with its test pipes";
    const auto target = dir_ / "piped.pdf";

    pipe->setText(QString::fromStdString(target.string()));
    settle();

    expectFileHasValue(target, kTyped.toStdString(), "after the Save As pipe");
    expectStillEditingWith(kTyped.toStdString(), "after the Save As pipe");
}

// --- The save inside the signing flow -------------------------------------

// Sign Document with no signature field in the document: the flow creates the
// field, saves under the new name and signs.
TEST_F(FormEditCommitOnSave, SigningDuringAnEditSavesTheTypedText)
{
    ASSERT_NO_FATAL_FAILURE(createFieldAndType());
    const auto signedPdf = dir_ / "signed.pdf";
    mw_->setSignFlowTestInputsForTesting(signInputs(signedPdf));

    mw_->triggerSignDocumentForTesting();
    settle();

    ASSERT_TRUE(mw_->lastSigningErrorForTesting().isEmpty())
        << mw_->lastSigningErrorForTesting().toStdString();
    ASSERT_EQ(signaturesInFile(signedPdf), 1);
    expectFileHasValue(signedPdf, kTyped.toStdString(), "in the signed file");
    const auto live = liveField(field_.fieldName);
    ASSERT_TRUE(live.has_value());
    EXPECT_EQ(live->value, kTyped.toStdString())
        << "the document shown after the sign lost the typed text";
}

// Sign Document when an unsigned signature field already exists: no field is
// created, the flow goes straight to the save.
TEST_F(FormEditCommitOnSave, SigningAnExistingFieldDuringAnEditSavesTheTypedText)
{
    ASSERT_NO_FATAL_FAILURE(copyFixture("test_single.pdf"));
    ASSERT_NO_FATAL_FAILURE(openWindow(workPdf_));
    forms::FormFieldData sig;
    ASSERT_NO_FATAL_FAILURE(
        placeField(forms::FormFieldType::Signature, QRectF(100, 300, 200, 50), &sig));
    ASSERT_NO_FATAL_FAILURE(placeField(forms::FormFieldType::Text, kFieldRect, &field_));
    ASSERT_NO_FATAL_FAILURE(typeIntoField());
    ASSERT_EQ(mw_->signatureFieldCountForTesting(), 1);

    const auto signedPdf = dir_ / "signed_existing.pdf";
    mw_->setSignFlowTestInputsForTesting(signInputs(signedPdf));
    mw_->triggerSignDocumentForTesting();
    settle();

    ASSERT_TRUE(mw_->lastSigningErrorForTesting().isEmpty())
        << mw_->lastSigningErrorForTesting().toStdString();
    ASSERT_EQ(signaturesInFile(signedPdf), 1);
    expectFileHasValue(signedPdf, kTyped.toStdString(), "in the signed file");
}

// A sign that fails at its save rolls back the signature field it created
// with one undo. The typed text must be committed BEFORE that field is
// created, or the rollback undoes the text and leaves the field.
TEST_F(FormEditCommitOnSave, AFailedSignRollsBackItsFieldAndKeepsTheTypedText)
{
    ASSERT_NO_FATAL_FAILURE(createFieldAndType());
    ASSERT_EQ(mw_->signatureFieldCountForTesting(), 0);
    const auto unwritable = dir_ / "no_such_directory" / "signed.pdf";
    ASSERT_FALSE(std::filesystem::exists(unwritable.parent_path()));
    mw_->setSignFlowTestInputsForTesting(signInputs(unwritable));

    mw_->triggerSignDocumentForTesting();
    settle();

    ASSERT_FALSE(mw_->lastSigningErrorForTesting().isEmpty()) << "premise: the sign must fail";
    ASSERT_FALSE(std::filesystem::exists(unwritable)) << "premise: it failed at the save";
    EXPECT_EQ(mw_->signatureFieldCountForTesting(), 0)
        << "the signature field the failed sign created was not rolled back";
    const auto live = liveField(field_.fieldName);
    ASSERT_TRUE(live.has_value()) << "the rollback removed the text field";
    EXPECT_EQ(live->value, kTyped.toStdString())
        << "the failed sign's rollback took the typed text with it";
}

// A visual signature (an image stamp, no certificate) writes nothing, but
// placing it changes the page's annotations, and that used to throw the open
// edit away with its text.
TEST_F(FormEditCommitOnSave, AVisualSignatureDuringAnEditKeepsTheTypedText)
{
    ASSERT_NO_FATAL_FAILURE(createFieldAndType());
    const auto image = dir_ / "signature.png";
    {
        QImage img(120, 40, QImage::Format_ARGB32);
        img.fill(Qt::white);
        for (int x = 10; x < 110; ++x) img.setPixel(x, 20, qRgb(0, 0, 160));
        ASSERT_TRUE(img.save(QString::fromStdString(image.string())));
    }
    auto in = signInputs(dir_ / "unused.pdf");
    in.visualOnly = true;
    in.imagePath = QString::fromStdString(image.string());
    in.hasFieldGeometry = true;
    in.fieldRect = QRectF(100, 400, 200, 60);
    in.fieldPageIndex = 0;
    mw_->setSignFlowTestInputsForTesting(in);

    mw_->triggerSignDocumentForTesting();
    settle();

    ASSERT_TRUE(mw_->lastSigningErrorForTesting().isEmpty())
        << mw_->lastSigningErrorForTesting().toStdString();
    {
        // Premise: the stamp was placed.
        auto* doc = mw_->documentForTesting();
        annotations::AnnotationManager annots(doc->context());
        auto page = doc->page(0);
        bool stamp = false;
        for (const auto& a : annots.getAnnotations(page.get()))
            if (a.type == annotations::AnnotationType::Stamp) stamp = true;
        ASSERT_TRUE(stamp) << "premise: the visual signature was placed";
    }
    const auto live = liveField(field_.fieldName);
    ASSERT_TRUE(live.has_value());
    EXPECT_EQ(live->value, kTyped.toStdString())
        << "placing a visual signature discarded the text being typed";

    ASSERT_TRUE(pressShortcutOf(QStringLiteral("saveAction"), QApplication::focusWidget()));
    expectFileHasValue(workPdf_, kTyped.toStdString(), "after the visual signature and Ctrl+S");
}

// --- Leaving the application ----------------------------------------------

// A session end that allows no interaction publishes a recovery snapshot when
// there are unsaved changes. Text typed into a field of an otherwise clean
// document is an unsaved change.
TEST_F(FormEditCommitOnSave, SessionEndWithAnEditInProgressPublishesTheTypedText)
{
    ASSERT_NO_FATAL_FAILURE(copyFixture("test_form.pdf"));
    ASSERT_NO_FATAL_FAILURE(openWindow(workPdf_));
    std::optional<forms::FormFieldData> text;
    for (const auto& f : liveFields())
        if (f.type == forms::FormFieldType::Text && !f.isReadOnly && f.pageIndex == 0) {
            text = f;
            break;
        }
    ASSERT_TRUE(text.has_value());
    field_ = *text;
    ASSERT_TRUE(clickField(field_));
    ASSERT_TRUE(realkb::typeText(mw_.get(), canvas_, kTyped));
    settle();
    const std::string expected = field_.value + kTyped.toStdString();
    ASSERT_EQ(formTool()->editBufferForTesting(), expected);
    ASSERT_TRUE(undo_->isClean()) << "premise: nothing but the open edit is unsaved";
    ASSERT_FALSE(mw_->hasRecoverySnapshotForTesting());

    EXPECT_EQ(mw_->handleSessionEnd(/*allowsInteraction=*/false),
              ui::MainWindow::SessionEndDecision::Proceed);

    ASSERT_TRUE(mw_->hasRecoverySnapshotForTesting())
        << "a forced session end with text typed into a field published nothing to recover";
    auto* engine = mw_->autosaveManagerForTesting();
    ASSERT_NE(engine, nullptr);
    const auto recovered = fieldInFile(engine->recoveryFilePath(), field_.fieldName);
    ASSERT_TRUE(recovered.has_value());
    EXPECT_EQ(recovered->value, expected);
}

// --- The user changes their mind about leaving -----------------------------

namespace {

// A MainWindow whose "save before closing?" prompt is answered Cancel without
// a dialog (the override MainWindow documents for exactly this). Cancel leaves
// closeEvent before it writes the window layout to the settings.
class CancellingWindow : public ui::MainWindow {
public:
    int prompts = 0;

protected:
    CloseAction promptSaveOnClose() override
    {
        ++prompts;
        return CloseAction::Cancel;
    }
};

} // namespace

class FormEditCloseCancelled : public FormEditCommitOnSave {
protected:
    std::unique_ptr<ui::MainWindow> makeWindow() override
    {
        auto window = std::make_unique<CancellingWindow>();
        cancelling_ = window.get();
        return window;
    }

    CancellingWindow* cancelling_ = nullptr;
};

// Close the window with an edit open, then answer Cancel. The typed text
// counted as unsaved (the prompt appeared), the window is still there, and
// the user is back in the same edit.
TEST_F(FormEditCloseCancelled, CancellingTheClosePromptLeavesTheUserInTheSameEdit)
{
    ASSERT_NO_FATAL_FAILURE(createFieldAndType());

    EXPECT_FALSE(mw_->close()) << "premise: the close was cancelled";
    settle();

    ASSERT_NE(cancelling_, nullptr);
    EXPECT_EQ(cancelling_->prompts, 1);
    EXPECT_TRUE(mw_->isVisible());
    expectStillEditingWith(kTyped.toStdString(), "after cancelling the close");
    ASSERT_TRUE(realkb::typeText(mw_.get(), canvas_, QStringLiteral("!")));
    settle();
    EXPECT_EQ(formTool()->editBufferForTesting(), (kTyped + QStringLiteral("!")).toStdString());
}

// The same for a session end that allows interaction.
TEST_F(FormEditCloseCancelled, CancellingTheSessionEndPromptLeavesTheUserInTheSameEdit)
{
    ASSERT_NO_FATAL_FAILURE(createFieldAndType());

    EXPECT_EQ(mw_->handleSessionEnd(/*allowsInteraction=*/true),
              ui::MainWindow::SessionEndDecision::Cancel);
    settle();

    ASSERT_NE(cancelling_, nullptr);
    EXPECT_EQ(cancelling_->prompts, 1);
    expectStillEditingWith(kTyped.toStdString(), "after cancelling the session end");
}

// --- The autosave recovery snapshot ----------------------------------------

class FormEditAutosaveSnapshot : public FormEditCommitOnSave {
protected:
    int autosaveIntervalMs() const override { return 250; }

    // Wait for a TIMER-driven snapshot in which the field holds @p value.
    // Never calls autosaveNow(): the point is what the tick writes.
    bool waitForSnapshotValue(const std::string& value, int timeoutMs = 6000)
    {
        auto* engine = mw_->autosaveManagerForTesting();
        if (!engine) return false;
        QElapsedTimer t;
        t.start();
        while (t.elapsed() < timeoutMs) {
            spin(60);
            if (!mw_->hasRecoverySnapshotForTesting()) continue;
            const auto f = fieldInFile(engine->recoveryFilePath(), field_.fieldName);
            if (f.has_value() && f->value == value) return true;
        }
        return false;
    }
};

// The text being typed is in the recovery snapshot, and taking the snapshot
// changes nothing the user can see or undo.
TEST_F(FormEditAutosaveSnapshot, SnapshotCarriesTheTextBeingTypedAndLeavesTheEditAlone)
{
    ASSERT_NO_FATAL_FAILURE(createFieldAndType());
    const int stack = undo_->undoStackSize();

    ASSERT_TRUE(waitForSnapshotValue(kTyped.toStdString()))
        << "no autosave snapshot carries the text typed into the field";
    auto* engine = mw_->autosaveManagerForTesting();
    const auto snap = fieldInFile(engine->recoveryFilePath(), field_.fieldName);
    ASSERT_TRUE(snap.has_value());
    EXPECT_GT(inkInFieldOfFile(engine->recoveryFilePath(), *snap), 0)
        << "the field in the snapshot draws no text";

    // The snapshot is a copy. The edit is still open and uncommitted: no undo
    // step appeared on a timer, and the live document has not been written.
    EXPECT_EQ(undo_->undoStackSize(), stack) << "an autosave tick added an undo step";
    ASSERT_NE(formTool(), nullptr);
    EXPECT_TRUE(formTool()->isEditingField());
    EXPECT_EQ(formTool()->editBufferForTesting(), kTyped.toStdString());
    EXPECT_TRUE(realkb::focusIsOn(mw_.get(), canvas_));
    {
        const auto live = liveField(field_.fieldName);
        ASSERT_TRUE(live.has_value());
        EXPECT_EQ(live->value, "") << "an autosave tick committed the edit";
    }

    // More typing reaches a later snapshot.
    ASSERT_TRUE(realkb::typeText(mw_.get(), canvas_, QStringLiteral("z")));
    EXPECT_TRUE(waitForSnapshotValue((kTyped + QStringLiteral("z")).toStdString()))
        << "text typed after a snapshot never reached a later one";

    // Escape still cancels the whole edit, and the snapshot follows. The Form
    // Tool is still armed to place text fields (sticky placement), so the
    // first Escape leaves placement mode and the second one cancels the edit.
    ASSERT_TRUE(formTool()->isCreationMode()) << "premise: the tool is still armed";
    ASSERT_TRUE(realkb::pressKey(mw_.get(), canvas_, Qt::Key_Escape));
    settle();
    ASSERT_FALSE(formTool()->isCreationMode());
    ASSERT_TRUE(formTool()->isEditingField()) << "premise: the first Escape only disarmed";
    ASSERT_TRUE(realkb::pressKey(mw_.get(), canvas_, Qt::Key_Escape));
    settle();
    EXPECT_FALSE(formTool()->isEditingField());
    {
        const auto live = liveField(field_.fieldName);
        ASSERT_TRUE(live.has_value());
        EXPECT_EQ(live->value, "") << "Escape no longer cancels the edit";
    }
    EXPECT_EQ(undo_->undoStackSize(), stack);
    EXPECT_TRUE(waitForSnapshotValue(""))
        << "the snapshot still carries text the user cancelled";
}

// The only unsaved thing is the text being typed. There must still be a
// snapshot: a crash now would otherwise lose it with nothing to recover.
TEST_F(FormEditAutosaveSnapshot, AnEditInAnOtherwiseCleanDocumentIsSnapshotted)
{
    ASSERT_NO_FATAL_FAILURE(copyFixture("test_form.pdf"));
    ASSERT_NO_FATAL_FAILURE(openWindow(workPdf_));
    std::optional<forms::FormFieldData> text;
    for (const auto& f : liveFields())
        if (f.type == forms::FormFieldType::Text && !f.isReadOnly && f.pageIndex == 0) {
            text = f;
            break;
        }
    ASSERT_TRUE(text.has_value());
    field_ = *text;

    // An edit that is open but unchanged is nothing to recover.
    ASSERT_TRUE(clickField(field_));
    ASSERT_TRUE(formTool()->isEditingField());
    spin(3 * autosaveIntervalMs());
    EXPECT_FALSE(mw_->hasRecoverySnapshotForTesting())
        << "an open, unchanged edit in a clean document produced a recovery snapshot";

    ASSERT_TRUE(realkb::typeText(mw_.get(), canvas_, kTyped));
    settle();
    const std::string expected = field_.value + kTyped.toStdString();
    ASSERT_EQ(formTool()->editBufferForTesting(), expected);
    ASSERT_TRUE(undo_->isClean());

    EXPECT_TRUE(waitForSnapshotValue(expected))
        << "text typed into a field of a clean document never reached a recovery snapshot";
    EXPECT_TRUE(undo_->isClean()) << "the snapshot made the document modified";
    EXPECT_EQ(undo_->undoStackSize(), 0);
    EXPECT_TRUE(formTool()->isEditingField());
    const auto live = liveField(field_.fieldName);
    ASSERT_TRUE(live.has_value());
    EXPECT_EQ(live->value, field_.value) << "the snapshot changed the live document";
}

// Text typed into the Form Properties panel's value box is uncommitted text
// too, and reaches the snapshot the same way.
TEST_F(FormEditAutosaveSnapshot, SnapshotCarriesTextBeingTypedInThePropertiesPanel)
{
    ASSERT_NO_FATAL_FAILURE(copyFixture("test_single.pdf"));
    ASSERT_NO_FATAL_FAILURE(openWindow(workPdf_));
    ASSERT_NO_FATAL_FAILURE(placeField(forms::FormFieldType::Text, kFieldRect, &field_));
    ASSERT_TRUE(clickField(field_));
    auto* editor = mw_->findChild<QLineEdit*>(QStringLiteral("formFieldTextEdit"));
    ASSERT_NE(editor, nullptr);
    ASSERT_TRUE(realkb::clickWidget(editor));
    ASSERT_TRUE(realkb::typeText(mw_.get(), editor, kTyped));
    settle();
    const int stack = undo_->undoStackSize();

    EXPECT_TRUE(waitForSnapshotValue(kTyped.toStdString()))
        << "no autosave snapshot carries the text typed into the panel's value box";
    EXPECT_EQ(undo_->undoStackSize(), stack) << "an autosave tick added an undo step";
    EXPECT_EQ(editor->text(), kTyped);
    EXPECT_TRUE(realkb::focusIsOn(mw_.get(), editor));
    const auto live = liveField(field_.fieldName);
    ASSERT_TRUE(live.has_value());
    EXPECT_EQ(live->value, "") << "an autosave tick committed the panel's text";
}

// --- Destroying the window --------------------------------------------------

// The window is destroyed while the panel's value box has the focus and holds
// uncommitted text (a test teardown; any exit that does not close the window
// first). The focus-out on the way down made the panel commit into a
// MainWindow whose document was already gone: SIGSEGV in Document::pageCount.
TEST_F(FormEditCommitOnSave, DestroyingTheWindowWithUncommittedPanelTextDoesNotCrash)
{
    ASSERT_NO_FATAL_FAILURE(copyFixture("test_single.pdf"));
    ASSERT_NO_FATAL_FAILURE(openWindow(workPdf_));
    ASSERT_NO_FATAL_FAILURE(placeField(forms::FormFieldType::Text, kFieldRect, &field_));
    ASSERT_TRUE(clickField(field_));
    auto* editor = mw_->findChild<QLineEdit*>(QStringLiteral("formFieldTextEdit"));
    ASSERT_NE(editor, nullptr);
    ASSERT_TRUE(realkb::clickWidget(editor));
    ASSERT_TRUE(realkb::typeText(mw_.get(), editor, kTyped));
    settle();
    ASSERT_TRUE(realkb::focusIsOn(mw_.get(), editor))
        << "premise: the value box has the focus when the window goes";
    ASSERT_EQ(editor->text(), kTyped);

    mw_->clearRecoveryForTesting();
    mw_.reset();   // must not crash
    canvas_ = nullptr;
    undo_ = nullptr;
    QApplication::processEvents();
    SUCCEED();
}
