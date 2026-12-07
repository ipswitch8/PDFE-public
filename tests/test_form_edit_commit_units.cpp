// -*- coding: utf-8 -*-
//
// The parts DCA 0134 and DCA 0135 added, each on its own.
//
// tests/test_form_edit_commit_on_save.cpp and tests/test_form_field_unique_
// names.cpp drive the defects through the real window and compile against the
// unfixed source, which is how they were recorded red. The tests here call
// the new interfaces directly, so they exist only with the fix:
//
//   * FormManager::usedFieldNames / unusedFieldName (the naming rule, and the
//     field trees a window test cannot reach: a widget missing from the field
//     tree, a /Kids loop);
//   * AutosaveManager's uncommitted-edit probe and post-snapshot restore;
//   * FormTool::commitEditForSave / resumeEdit, the refusals in particular;
//   * the writers that leave the document where it is and write something
//     else (Save with Encryption, Remove Password, Extract Pages, Export Form
//     Data) and Flatten Form, each with an edit open;
//   * the two class-level source checks at the end of the file.
//
// KEYBOARD: only the FormEditCommitOnCopy tests type, and they type through
// tests/helpers/real_keyboard.h (real click for focus, keys to the top-level
// window). The FormTool tests type nothing: an edit is opened by a press on
// the field and committed or resumed unchanged. The engine tests have no
// field at all.

#include <gtest/gtest.h>

#include "helpers/form_field_names.h"
#include "helpers/form_window_fixture.h"

#include "core/Command.h"
#include "encryption/EncryptionSettings.h"
#include "ui/TestDialogSeam.h"

#include <QMouseEvent>

#include <iterator>

#include <algorithm>
#include <fstream>
#include <initializer_list>
#include <map>
#include <stdexcept>

using namespace pdfe;
namespace realkb = pdfe::test::realkb;

namespace {

std::filesystem::path fixture(const char* name)
{
    return std::filesystem::path(TEST_FIXTURES_DIR) / name;
}

bool contains(const std::vector<std::string>& names, const std::string& name)
{
    return std::find(names.begin(), names.end(), name) != names.end();
}

class NoopCommand : public commands::Command {
public:
    void execute() override {}
    void undo() override {}
    [[nodiscard]] std::string description() const override { return "noop"; }
};

// A copy of test_single.pdf in a temp directory, opened with a context, a
// FormManager and an UndoManager of the test's own. No window.
class BareDocument : public ::testing::Test {
protected:
    void SetUp() override
    {
        ASSERT_TRUE(tmp_.isValid());
        path_ = std::filesystem::path(tmp_.path().toStdString()) / "doc.pdf";
        std::filesystem::copy_file(fixture("test_single.pdf"), path_);
        ctx_ = std::make_shared<core::MuPdfContext>();
        mgr_ = std::make_unique<forms::FormManager>(ctx_);
        open();
    }

    void TearDown() override
    {
        page_.reset();
        doc_.reset();
    }

    void open()
    {
        page_.reset();
        doc_ = core::Document::open(ctx_, path_);
        ASSERT_NE(doc_, nullptr);
        page_ = doc_->page(0);
        ASSERT_NE(page_, nullptr);
    }

    // Save, apply a raw field-tree edit to the file, reopen.
    void saveEditReopen(pdfe::test::TreeEdit edit)
    {
        page_.reset();
        ASSERT_NO_THROW(doc_->save(path_));
        doc_.reset();
        ASSERT_TRUE(pdfe::test::editFieldTree(path_, edit));
        open();
    }

    int addField(forms::FormFieldType type, const std::string& name, qreal y)
    {
        return mgr_->createFormField(page_.get(), type, QRectF(100, y, 200, 30), name);
    }

    QTemporaryDir tmp_;
    std::filesystem::path path_;
    std::shared_ptr<core::MuPdfContext> ctx_;
    std::unique_ptr<forms::FormManager> mgr_;
    std::unique_ptr<core::Document> doc_;
    std::unique_ptr<core::Page> page_;
};

} // namespace

// ---------------------------------------------------------------------------
// DCA 0135: the naming rule.
// ---------------------------------------------------------------------------

using FormFieldNameChoice = BareDocument;

TEST_F(FormFieldNameChoice, ADocumentWithNoFieldsGivesTheFirstNames)
{
    EXPECT_TRUE(mgr_->usedFieldNames(doc_.get()).empty());
    EXPECT_EQ(mgr_->unusedFieldName(doc_.get(), "Field", false), "Field1");
    EXPECT_EQ(mgr_->unusedFieldName(doc_.get(), "Signature", true), "Signature");
}

TEST_F(FormFieldNameChoice, TheSmallestFreeNumberIsChosen)
{
    ASSERT_GE(addField(forms::FormFieldType::Text, "Field1", 100), 0);
    ASSERT_GE(addField(forms::FormFieldType::Checkbox, "Field3", 150), 0);
    EXPECT_EQ(mgr_->unusedFieldName(doc_.get(), "Field", false), "Field2");

    ASSERT_GE(addField(forms::FormFieldType::Text, "Field2", 200), 0);
    EXPECT_EQ(mgr_->unusedFieldName(doc_.get(), "Field", false), "Field4");

    // A base that is free is not free with a number just because another
    // base's numbers are taken.
    EXPECT_EQ(mgr_->unusedFieldName(doc_.get(), "Other", false), "Other1");
}

TEST_F(FormFieldNameChoice, TheBareBaseIsUsedOnceThenNumberedFromTwo)
{
    EXPECT_EQ(mgr_->unusedFieldName(doc_.get(), "Signature", true), "Signature");
    ASSERT_GE(addField(forms::FormFieldType::Signature, "Signature", 100), 0);
    EXPECT_EQ(mgr_->unusedFieldName(doc_.get(), "Signature", true), "Signature2");
    ASSERT_GE(addField(forms::FormFieldType::Signature, "Signature2", 150), 0);
    EXPECT_EQ(mgr_->unusedFieldName(doc_.get(), "Signature", true), "Signature3");
    // Without the bare-base rule the same document gives "Signature1".
    EXPECT_EQ(mgr_->unusedFieldName(doc_.get(), "Signature", false), "Signature1");
}

TEST_F(FormFieldNameChoice, NamesAreCaseSensitiveAsPdfFieldNamesAre)
{
    ASSERT_GE(addField(forms::FormFieldType::Text, "field1", 100), 0);
    EXPECT_EQ(mgr_->unusedFieldName(doc_.get(), "Field", false), "Field1");
}

TEST_F(FormFieldNameChoice, ANonTerminalFieldAndItsChildAreBothUsedNames)
{
    ASSERT_NO_FATAL_FAILURE(saveEditReopen(pdfe::test::TreeEdit::AddHierarchy));

    const auto used = mgr_->usedFieldNames(doc_.get());
    EXPECT_TRUE(contains(used, "Field1")) << "the non-terminal field's own name";
    EXPECT_TRUE(contains(used, "Field1.child")) << "its child, fully qualified";
    EXPECT_TRUE(contains(used, "Field2"));
    EXPECT_FALSE(contains(used, "child")) << "a partial name is not a field name";
    // listFieldNames() is the terminal-only list and does not have "Field1":
    // that is the difference this function exists for.
    EXPECT_FALSE(contains(mgr_->listFieldNames(doc_.get()), "Field1"));

    EXPECT_EQ(mgr_->unusedFieldName(doc_.get(), "Field", false), "Field3");
}

TEST_F(FormFieldNameChoice, AWidgetMissingFromTheFieldTreeStillCounts)
{
    ASSERT_GE(addField(forms::FormFieldType::Text, "Field1", 100), 0);
    ASSERT_NO_FATAL_FAILURE(saveEditReopen(pdfe::test::TreeEdit::EmptyFieldsArray));
    {
        std::vector<std::string> tree;
        ASSERT_TRUE(pdfe::test::treeNamesInFile(path_, &tree));
        ASSERT_TRUE(tree.empty()) << "premise: the field tree lists no field";
        const auto onPage = mgr_->getFormFields(page_.get());
        ASSERT_EQ(onPage.size(), 1u) << "premise: the widget is still on the page";
        ASSERT_EQ(onPage[0].fieldName, "Field1");
    }

    EXPECT_TRUE(contains(mgr_->usedFieldNames(doc_.get()), "Field1"));
    EXPECT_EQ(mgr_->unusedFieldName(doc_.get(), "Field", false), "Field2");
}

TEST_F(FormFieldNameChoice, AKidsArrayThatContainsItsOwnFieldEndsTheWalk)
{
    ASSERT_GE(addField(forms::FormFieldType::Text, "Field1", 100), 0);
    ASSERT_NO_FATAL_FAILURE(saveEditReopen(pdfe::test::TreeEdit::AddKidsLoop));

    const auto used = mgr_->usedFieldNames(doc_.get());   // must return
    EXPECT_TRUE(contains(used, "Loop"));
    EXPECT_TRUE(contains(used, "Field1"));
    // Visited once: one name for it, not "Loop", "Loop.Loop", "Loop.Loop.Loop"
    // down to the depth cap.
    EXPECT_EQ(std::count_if(used.begin(), used.end(),
                            [](const std::string& n) { return n.rfind("Loop", 0) == 0; }),
              1)
        << "the looping field was visited more than once: " << pdfe::test::joined(used);
    EXPECT_EQ(mgr_->unusedFieldName(doc_.get(), "Field", false), "Field2");
}

TEST_F(FormFieldNameChoice, ABaseThatCouldNotBeAPartialNameIsRefused)
{
    EXPECT_THROW(mgr_->unusedFieldName(doc_.get(), "a.b", false), std::invalid_argument);
    EXPECT_THROW(mgr_->unusedFieldName(doc_.get(), "", true), std::invalid_argument);
}

// ---------------------------------------------------------------------------
// DCA 0134: the autosave engine's uncommitted-edit probe.
// ---------------------------------------------------------------------------

class AutosaveUncommittedEdit : public BareDocument {
protected:
    void SetUp() override
    {
        BareDocument::SetUp();
        if (HasFatalFailure()) return;
        engine_ = std::make_unique<core::AutosaveManager>(
            doc_.get(), &undo_, path_, std::filesystem::path(tmp_.path().toStdString()) / "rec");
        engine_->setUncommittedEditProbe([this]() {
            ++probes_;
            return token_;
        });
        engine_->setPreSnapshotFlush([this]() { order_ += "flush "; });
        engine_->setPostSnapshotRestore([this]() { order_ += "restore "; });
    }

    void TearDown() override
    {
        if (engine_) engine_->clearRecovery();
        engine_.reset();
        BareDocument::TearDown();
    }

    commands::UndoManager undo_;
    std::unique_ptr<core::AutosaveManager> engine_;
    std::string token_;
    std::string order_;
    int probes_ = 0;
};

TEST_F(AutosaveUncommittedEdit, ACleanDocumentWithNoUncommittedTextWritesNothing)
{
    ASSERT_TRUE(undo_.isClean());
    EXPECT_FALSE(engine_->autosaveNow());
    EXPECT_FALSE(engine_->hasRecovery());
    EXPECT_GE(probes_, 1) << "the probe is consulted before the decision to write";
    EXPECT_EQ(order_, "") << "nothing was written, so nothing is flushed or restored";
}

TEST_F(AutosaveUncommittedEdit, UncommittedTextInACleanDocumentIsSnapshotted)
{
    ASSERT_TRUE(undo_.isClean());
    token_ = "0:0:abc";
    EXPECT_TRUE(engine_->autosaveNow())
        << "text being typed in an otherwise clean document was not snapshotted";
    EXPECT_TRUE(engine_->hasRecovery());
    EXPECT_EQ(order_, "flush restore ") << "the restore runs after the flush and the write";
}

TEST_F(AutosaveUncommittedEdit, TheSameTextIsNotWrittenTwiceAndNewTextIs)
{
    token_ = "0:0:abc";
    ASSERT_TRUE(engine_->autosaveNow());
    order_.clear();

    EXPECT_FALSE(engine_->autosaveNow()) << "an unchanged edit rewrote the snapshot";
    EXPECT_EQ(order_, "");

    token_ = "0:0:abcd";
    EXPECT_TRUE(engine_->autosaveNow()) << "more text did not reach a new snapshot";
    EXPECT_EQ(order_, "flush restore ");
}

TEST_F(AutosaveUncommittedEdit, TextThatIsNoLongerBeingTypedLeavesTheSnapshot)
{
    token_ = "0:0:abc";
    ASSERT_TRUE(engine_->autosaveNow());

    // The edit is cancelled: there is no uncommitted text any more, and the
    // snapshot on disk still carries "abc". It is written again.
    token_.clear();
    EXPECT_TRUE(engine_->autosaveNow())
        << "the snapshot was left carrying text the user cancelled";
    EXPECT_FALSE(engine_->autosaveNow()) << "and then it is current";
}

TEST_F(AutosaveUncommittedEdit, ClearRecoveryForgetsTheSnapshottedText)
{
    token_ = "0:0:abc";
    ASSERT_TRUE(engine_->autosaveNow());
    engine_->clearRecovery();   // what a save does
    ASSERT_FALSE(engine_->hasRecovery());

    // The same text is still being typed after the save's own commit failed
    // to take it, say: with no snapshot on disk it has to be written again.
    EXPECT_TRUE(engine_->autosaveNow())
        << "after clearRecovery() the engine still believed a snapshot carried the text";
}

TEST_F(AutosaveUncommittedEdit, TheRestoreRunsWhenTheSnapshotCannotBeWritten)
{
    // A recovery directory that cannot exist: its parent is a regular file.
    const auto blocker = std::filesystem::path(tmp_.path().toStdString()) / "blocker";
    {
        QFile f(QString::fromStdString(blocker.string()));
        ASSERT_TRUE(f.open(QIODevice::WriteOnly));
        f.write("x");
    }
    core::AutosaveManager engine(doc_.get(), &undo_, path_, blocker / "rec");
    std::string order;
    engine.setUncommittedEditProbe([]() { return std::string("0:0:abc"); });
    engine.setPreSnapshotFlush([&order]() { order += "flush "; });
    engine.setPostSnapshotRestore([&order]() { order += "restore "; });

    EXPECT_FALSE(engine.autosaveNow()) << "premise: the write fails";
    EXPECT_EQ(order, "flush restore ")
        << "a failed snapshot left the flush's snapshot-only write in the live document";
}

TEST_F(AutosaveUncommittedEdit, AThrowingProbeOrRestoreDoesNotEscapeTheTick)
{
    undo_.execute(std::make_unique<NoopCommand>());
    ASSERT_FALSE(undo_.isClean());
    engine_->setUncommittedEditProbe([]() -> std::string { throw std::runtime_error("probe"); });
    engine_->setPostSnapshotRestore([]() { throw std::runtime_error("restore"); });

    bool wrote = false;
    EXPECT_NO_THROW(wrote = engine_->autosaveNow());
    EXPECT_TRUE(wrote) << "the dirty document is still snapshotted";
}

// ---------------------------------------------------------------------------
// DCA 0134: FormTool::commitEditForSave / resumeEdit / pendingEdit on a bare
// tool. Nothing is typed: an edit is opened by a press and left unchanged.
// ---------------------------------------------------------------------------

class FormToolEditSession : public BareDocument {
protected:
    void SetUp() override
    {
        BareDocument::SetUp();
        if (HasFatalFailure()) return;
        text_ = addField(forms::FormFieldType::Text, "name", 100);
        box_ = addField(forms::FormFieldType::Checkbox, "tick", 200);
        other_ = addField(forms::FormFieldType::Text, "other", 300);
        ASSERT_GE(text_, 0);
        ASSERT_GE(box_, 0);
        ASSERT_GE(other_, 0);
        mgr_->setFieldValue(page_.get(), text_, "stored");
        tool_ = std::make_unique<forms::FormTool>(mgr_.get(), nullptr, &undo_);
        tool_->activate();
        tool_->setPage(page_.get());
    }

    void TearDown() override
    {
        tool_.reset();
        BareDocument::TearDown();
    }

    void press(int widgetIndex)
    {
        const QPointF at = mgr_->getFormField(page_.get(), widgetIndex).rect.center();
        QMouseEvent ev(QEvent::MouseButtonPress, QPointF(0, 0), QPointF(0, 0), Qt::LeftButton,
                       Qt::LeftButton, Qt::NoModifier);
        tool_->onMousePress(&ev, 0, at);
    }

    commands::UndoManager undo_;
    std::unique_ptr<forms::FormTool> tool_;
    int text_ = -1;
    int box_ = -1;
    int other_ = -1;
};

TEST_F(FormToolEditSession, NoEditMeansNoSessionAndNothingPending)
{
    EXPECT_FALSE(tool_->commitEditForSave().has_value());
    EXPECT_FALSE(tool_->pendingEdit().has_value());
    press(box_);   // a checkbox is toggled, not edited
    EXPECT_FALSE(tool_->isEditingField());
    EXPECT_FALSE(tool_->commitEditForSave().has_value());
}

TEST_F(FormToolEditSession, AnUnchangedEditCommitsNothingAndIsNotPending)
{
    press(text_);
    ASSERT_TRUE(tool_->isEditingField());
    ASSERT_EQ(tool_->editBufferForTesting(), "stored");
    const int stack = undo_.undoStackSize();
    EXPECT_FALSE(tool_->pendingEdit().has_value())
        << "an edit whose text equals the stored value has nothing to snapshot";

    const auto session = tool_->commitEditForSave();

    ASSERT_TRUE(session.has_value());
    EXPECT_EQ(session->pageIndex, 0);
    EXPECT_EQ(session->widgetIndex, text_);
    EXPECT_EQ(session->fieldName, "name");
    EXPECT_EQ(session->text, "stored");
    EXPECT_EQ(session->cursorPosition, 6);
    EXPECT_FALSE(tool_->isEditingField()) << "the edit is committed, i.e. closed";
    EXPECT_EQ(undo_.undoStackSize(), stack) << "an unchanged edit made an undo entry";
}

TEST_F(FormToolEditSession, ResumeReopensTheSameField)
{
    press(text_);
    const auto session = tool_->commitEditForSave();
    ASSERT_TRUE(session.has_value());
    ASSERT_FALSE(tool_->isEditingField());

    EXPECT_TRUE(tool_->resumeEdit(*session));

    EXPECT_TRUE(tool_->isEditingField());
    EXPECT_EQ(tool_->selectedFieldIndex(), text_);
    EXPECT_EQ(tool_->editBufferForTesting(), "stored");
    EXPECT_EQ(tool_->cursorPositionForTesting(), 6);
}

TEST_F(FormToolEditSession, ResumePutsTheCaretBackOnlyWhenTheTextIsWhatWasCommitted)
{
    press(text_);
    auto session = tool_->commitEditForSave();
    ASSERT_TRUE(session.has_value());

    // The caret was in the middle.
    session->cursorPosition = 2;
    ASSERT_TRUE(tool_->resumeEdit(*session));
    EXPECT_EQ(tool_->cursorPositionForTesting(), 2);

    // The stored value is no longer the committed text (a format script
    // rewrote it, say): an offset into the old text means nothing, so the
    // caret goes to the end of what is there.
    auto again = tool_->commitEditForSave();
    ASSERT_TRUE(again.has_value());
    again->text = "something else";
    again->cursorPosition = 2;
    ASSERT_TRUE(tool_->resumeEdit(*again));
    EXPECT_EQ(tool_->cursorPositionForTesting(), 6);
}

TEST_F(FormToolEditSession, ResumeRefusesAnythingThatIsNotTheSameEditableTextField)
{
    press(text_);
    const auto session = tool_->commitEditForSave();
    ASSERT_TRUE(session.has_value());

    {   // the index now names a field with another name
        auto s = *session;
        s.widgetIndex = other_;
        EXPECT_FALSE(tool_->resumeEdit(s));
    }
    {   // the index now names a field of another type
        auto s = *session;
        s.widgetIndex = box_;
        s.fieldName = "tick";
        EXPECT_FALSE(tool_->resumeEdit(s));
    }
    {   // no widget at the index
        auto s = *session;
        s.widgetIndex = 99;
        EXPECT_FALSE(tool_->resumeEdit(s));
    }
    {   // negative index
        auto s = *session;
        s.widgetIndex = -1;
        EXPECT_FALSE(tool_->resumeEdit(s));
    }
    {   // the tool is bound to another page than the session's
        auto s = *session;
        s.pageIndex = 5;
        EXPECT_FALSE(tool_->resumeEdit(s));
    }
    EXPECT_FALSE(tool_->isEditingField()) << "a refused resume changed the tool";

    // Another edit is open: resume does not end it.
    press(other_);
    ASSERT_TRUE(tool_->isEditingField());
    EXPECT_FALSE(tool_->resumeEdit(*session));
    EXPECT_EQ(tool_->selectedFieldIndex(), other_);

    // No page at all.
    tool_->setPage(nullptr);
    EXPECT_FALSE(tool_->resumeEdit(*session));
}

// ---------------------------------------------------------------------------
// DCA 0134: Save with Encryption writes a copy of the live document.
// ---------------------------------------------------------------------------

class FormEditCommitOnCopy : public pdfe::test::FormWindowFixture {
protected:
    // A text field placed with the Form Tool, clicked with the real mouse and
    // typed into with the real keyboard. The edit is left open.
    void typeIntoANewField()
    {
        ASSERT_NO_FATAL_FAILURE(copyFixture("test_single.pdf"));
        ASSERT_NO_FATAL_FAILURE(openWindow(workPdf_));
        ASSERT_NO_FATAL_FAILURE(
            placeField(forms::FormFieldType::Text, QRectF(100, 120, 240, 40), &field_));
        ASSERT_EQ(pdfe::test::inkInField(mw_->documentForTesting(), field_), 0)
            << "premise: an empty field renders no text";
        ASSERT_TRUE(clickField(field_));
        ASSERT_TRUE(formTool()->isEditingField());
        ASSERT_TRUE(realkb::typeText(mw_.get(), canvas_, typed_));
        settle();
        ASSERT_EQ(formTool()->editBufferForTesting(), typed_.toStdString());
        const auto live = liveField(field_.fieldName);
        ASSERT_TRUE(live.has_value());
        ASSERT_EQ(live->value, "") << "premise: the typed text is not committed yet";
        stack_ = undo_->undoStackSize();
    }

    void trigger(const char* actionObjectName)
    {
        auto* action = mw_->findChild<QAction*>(QString::fromLatin1(actionObjectName));
        ASSERT_NE(action, nullptr) << actionObjectName;
        ASSERT_TRUE(action->isEnabled()) << actionObjectName << " is disabled";
        action->trigger();
        settle();
    }

    // The copy at @p path holds the typed text in the field and draws it.
    void expectCopyHasTheText(const std::filesystem::path& path)
    {
        ASSERT_TRUE(std::filesystem::exists(path)) << "nothing was written to " << path;
        const auto written = pdfe::test::fieldInFile(path, field_.fieldName);
        ASSERT_TRUE(written.has_value()) << "the field is not in the copy";
        EXPECT_EQ(written->value, typed_.toStdString()) << "the copy does not hold the typed text";
        EXPECT_GT(pdfe::test::inkInFieldOfFile(path, *written), 0)
            << "the field in the copy draws no text";
    }

    // The text went in as an ordinary undo step, the document itself was not
    // saved, and the same edit is still open and takes more typing.
    void expectCommittedAndStillEditing()
    {
        EXPECT_EQ(undo_->undoStackSize(), stack_ + 1);
        EXPECT_FALSE(undo_->isClean());
        ASSERT_NE(formTool(), nullptr);
        EXPECT_TRUE(formTool()->isEditingField()) << "writing a copy closed the edit";
        EXPECT_EQ(formTool()->editBufferForTesting(), typed_.toStdString());
        ASSERT_TRUE(realkb::typeText(mw_.get(), canvas_, QStringLiteral("!")));
        settle();
        EXPECT_EQ(formTool()->editBufferForTesting(),
                  (typed_ + QStringLiteral("!")).toStdString());
    }

    const QString typed_ = QStringLiteral("typed 42");
    forms::FormFieldData field_;
    int stack_ = 0;
};

// The write half of Security > Save with Encryption, with the settings its
// dialog returns for "no encryption", so the copy is a PDF the test can open.
// The encrypting branch runs after the same commit.
TEST_F(FormEditCommitOnCopy, SaveWithEncryptionDuringAnEditWritesTheTypedText)
{
    ASSERT_NO_FATAL_FAILURE(typeIntoANewField());
    const auto copy = dir_ / "copy.pdf";

    encryption::EncryptionSettings settings;
    ASSERT_EQ(settings.algorithm, encryption::EncryptionAlgorithm::None);
    mw_->saveWithEncryptionForTesting(settings, QString::fromStdString(copy.string()));
    settle();

    expectCopyHasTheText(copy);
    expectCommittedAndStillEditing();
}

// Security > Remove Password writes an unencrypted copy. The Save dialog's
// path comes from the file-dialog queue.
TEST_F(FormEditCommitOnCopy, RemovePasswordDuringAnEditWritesTheTypedText)
{
    ASSERT_NO_FATAL_FAILURE(typeIntoANewField());
    const auto copy = dir_ / "unencrypted.pdf";
    ui::testseam::fileDialogPathQueue().clear();
    ui::testseam::enqueueFileDialogPath(QString::fromStdString(copy.string()));

    ASSERT_NO_FATAL_FAILURE(trigger("removePasswordAction"));
    ASSERT_TRUE(ui::testseam::fileDialogPathQueue().isEmpty())
        << "premise: the action consumed the injected path";

    expectCopyHasTheText(copy);
    expectCommittedAndStillEditing();
}

// Pages > Extract Pages writes the current page to a new file.
TEST_F(FormEditCommitOnCopy, ExtractPagesDuringAnEditWritesTheTypedText)
{
    ASSERT_NO_FATAL_FAILURE(typeIntoANewField());
    const auto copy = dir_ / "extracted.pdf";
    ui::testseam::fileDialogPathQueue().clear();
    ui::testseam::enqueueFileDialogPath(QString::fromStdString(copy.string()));

    ASSERT_NO_FATAL_FAILURE(trigger("extractPagesAction"));
    ASSERT_TRUE(ui::testseam::fileDialogPathQueue().isEmpty())
        << "premise: the action consumed the injected path";

    expectCopyHasTheText(copy);
    expectCommittedAndStillEditing();
}

// Forms > Export Form Data writes the fields' values as XFDF.
TEST_F(FormEditCommitOnCopy, ExportFormDataDuringAnEditExportsTheTypedText)
{
    ASSERT_NO_FATAL_FAILURE(typeIntoANewField());
    const auto xfdf = dir_ / "data.xfdf";
    ui::testseam::fileDialogPathQueue().clear();
    ui::testseam::enqueueFileDialogPath(QString::fromStdString(xfdf.string()));

    ASSERT_NO_FATAL_FAILURE(trigger("exportFormDataAction"));
    ASSERT_TRUE(ui::testseam::fileDialogPathQueue().isEmpty())
        << "premise: the action consumed the injected path";

    ASSERT_TRUE(std::filesystem::exists(xfdf)) << "nothing was exported";
    std::ifstream in(xfdf, std::ios::binary);
    const std::string exported((std::istreambuf_iterator<char>(in)),
                               std::istreambuf_iterator<char>());
    ASSERT_NE(exported.find(field_.fieldName), std::string::npos)
        << "premise: the export names the field. Export: " << exported;
    EXPECT_NE(exported.find(typed_.toStdString()), std::string::npos)
        << "the exported form data does not hold the typed text. Export: " << exported;
    expectCommittedAndStillEditing();
}

// Forms > Flatten Form bakes each field's value into the page, for good. The
// confirmation is answered by the same seam the existing flatten tests use
// (PDFE_TEST_PIPES + PDFE_TEST_AUTO_CONFIRM).
TEST_F(FormEditCommitOnCopy, FlattenDuringAnEditBakesTheTypedText)
{
    struct Env {
        const char* name;
        bool had;
        QByteArray value;
        explicit Env(const char* n)
            : name(n), had(qEnvironmentVariableIsSet(n)), value(qgetenv(n))
        {
            qputenv(n, "1");
        }
        ~Env()
        {
            if (had) qputenv(name, value);
            else qunsetenv(name);
        }
    };
    Env pipes("PDFE_TEST_PIPES");
    Env confirm("PDFE_TEST_AUTO_CONFIRM");

    ASSERT_NO_FATAL_FAILURE(typeIntoANewField());

    ASSERT_NO_FATAL_FAILURE(trigger("flattenFormAction"));

    ASSERT_TRUE(liveFields().empty()) << "premise: the form was flattened";
    // The field is gone; what it showed is page content now. The rectangle
    // the field had must show the typed text.
    EXPECT_GT(pdfe::test::inkInField(mw_->documentForTesting(), field_), 0)
        << "the flattened page shows an empty box where the text was being typed";
}

// ---------------------------------------------------------------------------
// DCA 0134: the snapshot's write into the live field is undone even when the
// write itself fails part-way.
// ---------------------------------------------------------------------------

class FormEditSnapshotFault : public pdfe::test::FormWindowFixture {
protected:
    int autosaveIntervalMs() const override { return 250; }
};

// FormManager::setFieldValue writes the value and then regenerates the
// appearance. The seam makes the next call throw between the two, so the
// typed text IS in the live field when the pre-snapshot flush fails.
TEST_F(FormEditSnapshotFault, AWriteThatThrowsPartWayIsStillTakenOutOfTheLiveDocument)
{
    const QString typed = QStringLiteral("typed 42");
    ASSERT_NO_FATAL_FAILURE(copyFixture("test_single.pdf"));
    ASSERT_NO_FATAL_FAILURE(openWindow(workPdf_));
    forms::FormFieldData field;
    ASSERT_NO_FATAL_FAILURE(
        placeField(forms::FormFieldType::Text, QRectF(100, 120, 240, 40), &field));
    ASSERT_TRUE(clickField(field));
    ASSERT_TRUE(formTool()->isEditingField());
    const int stack = undo_->undoStackSize();

    // Armed BEFORE any text exists: nothing between here and the next
    // autosave tick with text to carry calls setFieldValue, so that tick's
    // flush is what consumes the fault.
    forms::FormManager::failNextValueWriteAfterSetForTest();
    struct Disarm {
        ~Disarm()
        {
            // If the test fails before the fault is consumed, disarm it so
            // it cannot fire in a later test.
            if (forms::FormManager::valueWriteFaultArmedForTest()) {
                forms::FormManager::failNextValueWriteAfterSetForTest(false);
                ADD_FAILURE() << "the injected fault was never consumed";
            }
        }
    } disarm;

    ASSERT_TRUE(realkb::typeText(mw_.get(), canvas_, typed));
    settle();
    ASSERT_EQ(formTool()->editBufferForTesting(), typed.toStdString());

    QElapsedTimer waited;
    waited.start();
    while (forms::FormManager::valueWriteFaultArmedForTest() && waited.elapsed() < 6000) spin(40);
    ASSERT_FALSE(forms::FormManager::valueWriteFaultArmedForTest())
        << "premise: an autosave tick ran the snapshot write, and the write threw";
    settle();

    const auto live = liveField(field.fieldName);
    ASSERT_TRUE(live.has_value());
    EXPECT_EQ(live->value, "")
        << "the snapshot write threw after setting the value, and the typed text was "
           "left in the live document";
    EXPECT_EQ(undo_->undoStackSize(), stack);
    ASSERT_NE(formTool(), nullptr);
    EXPECT_TRUE(formTool()->isEditingField());
    EXPECT_EQ(formTool()->editBufferForTesting(), typed.toStdString());

    // Escape still cancels to the value before the edit. (The Form Tool is
    // still armed to place fields, so the first Escape only disarms it.)
    ASSERT_TRUE(realkb::pressKey(mw_.get(), canvas_, Qt::Key_Escape));
    ASSERT_TRUE(realkb::pressKey(mw_.get(), canvas_, Qt::Key_Escape));
    settle();
    EXPECT_FALSE(formTool()->isEditingField());
    const auto after = liveField(field.fieldName);
    ASSERT_TRUE(after.has_value());
    EXPECT_EQ(after->value, "");
}

// ---------------------------------------------------------------------------
// Class-level source checks (DCA 0134, DCA 0135).
//
// Both defects were "one more place that does X without first doing Y". The
// behavioural tests hold the places that exist today. These two read
// src/ui/MainWindow.cpp and hold the RULE, so a writer or a field-creation
// site added later fails here if it skips the shared step.
// ---------------------------------------------------------------------------

namespace {

struct SourceLine {
    int number = 0;
    std::string function;   // the MainWindow member the line is in
    std::string code;       // the line without its // comment
};

// Top-level definitions in MainWindow.cpp start in column 0 and name the
// function as MainWindow::name( on that line.
std::string memberDefinedOn(const std::string& line)
{
    if (line.empty() || line[0] == ' ' || line[0] == '\t' || line[0] == '}' ||
        line[0] == '#' || line[0] == '{' || line[0] == '/') {
        return {};
    }
    // The LAST "MainWindow::" before the parameter list: a return type can
    // be a nested type ("MainWindow::SessionEndDecision MainWindow::name(").
    const std::string marker = "MainWindow::";
    const auto paren = line.find('(');
    if (paren == std::string::npos) return {};
    const auto pos = line.rfind(marker, paren);
    if (pos == std::string::npos) return {};
    const auto start = pos + marker.size();
    return line.substr(start, paren - start);
}

std::vector<SourceLine> mainWindowSource()
{
    const auto source = std::filesystem::path(TEST_FIXTURES_DIR).parent_path().parent_path() /
                        "src" / "ui" / "MainWindow.cpp";
    std::ifstream in(source, std::ios::binary);
    std::vector<SourceLine> lines;
    std::string line;
    std::string function;
    int number = 0;
    while (std::getline(in, line)) {
        ++number;
        const std::string name = memberDefinedOn(line);
        if (!name.empty()) function = name;
        const auto comment = line.find("//");
        lines.push_back({number, function,
                         comment == std::string::npos ? line : line.substr(0, comment)});
    }
    return lines;
}

bool hasAny(const std::string& code, std::initializer_list<const char*> tokens)
{
    for (const char* t : tokens)
        if (code.find(t) != std::string::npos) return true;
    return false;
}

// True when one of @p tokens occurs in the same function as lines[index], on
// one of the @p window lines above it.
bool precededBy(const std::vector<SourceLine>& lines, std::size_t index, int window,
                std::initializer_list<const char*> tokens)
{
    for (std::size_t back = 1; back <= static_cast<std::size_t>(window) && back <= index; ++back) {
        const SourceLine& l = lines[index - back];
        if (l.function != lines[index].function) return false;
        if (hasAny(l.code, tokens)) return true;
    }
    return false;
}

bool functionCalls(const std::vector<SourceLine>& lines, const std::string& function,
                   const char* token)
{
    for (const auto& l : lines)
        if (l.function == function && l.code.find(token) != std::string::npos) return true;
    return false;
}

} // namespace

// Every statement in MainWindow.cpp that writes the document out, or hands it
// to something that reads the field values (print, form-data export,
// flatten), comes after the shared commit of the form text being typed.
TEST(FormEditCommitSource, EveryDocumentWriterCommitsTheFormTextFirst)
{
    const auto lines = mainWindowSource();
    ASSERT_GT(lines.size(), 10000u) << "premise: MainWindow.cpp was read";

    // What counts as writing the document or reading every field value.
    const std::initializer_list<const char*> writers = {
        "saveWithCommandPageRebind(", "saveAsWithCommandPageRebind(", "document_->save(",
        "document_->saveAs(",         "saveEncrypted(",               "removeEncryption(",
        "extractPagesToFile(",        "exportToXfdf(",                "PrintDialog dialog(",
        "PrintPreviewDialog dialog(", "flattenForm(",
    };
    const std::initializer_list<const char*> commit = {
        "commitInProgressFormEdit()", "checkpointInProgressFormEdit()"};

    std::map<std::string, int> perFunction;
    int sites = 0;
    for (std::size_t i = 0; i < lines.size(); ++i) {
        if (!hasAny(lines[i].code, writers)) continue;
        ++sites;
        ++perFunction[lines[i].function];
        if (lines[i].function == "onApplyRedactions") {
            // The one writer that does not call the shared path: it clears
            // the canvas's tool first, and FormTool::deactivate() commits an
            // open edit. Held to that.
            EXPECT_TRUE(precededBy(lines, i, 120, {"clearCurrentTool()"}))
                << "MainWindow::onApplyRedactions saves at line " << lines[i].number
                << " without clearing the current tool first, which is what "
                   "commits an open form edit there";
            continue;
        }
        EXPECT_TRUE(precededBy(lines, i, 120, commit))
            << "MainWindow::" << lines[i].function << " writes the document at line "
            << lines[i].number << " (" << lines[i].code
            << ") and no commitInProgressFormEdit() / checkpointInProgressFormEdit() "
               "comes before it in that function. Text being typed into a form "
               "field would be left out of what is written.";
    }

    // PREMISE: the scan sees the writers known to exist, so it is not passing
    // because it matched nothing.
    EXPECT_EQ(perFunction["onSaveFile"], 2) << "both branches of File > Save";
    EXPECT_EQ(perFunction["onSaveAsFile"], 2) << "both branches of Save As";
    EXPECT_EQ(perFunction["signTargetFieldWithOptions"], 1);
    EXPECT_EQ(perFunction["writeEncryptedCopy"], 2) << "encrypt, and save without encryption";
    EXPECT_EQ(perFunction["onRemovePassword"], 1);
    EXPECT_EQ(perFunction["onExtractPages"], 1);
    EXPECT_EQ(perFunction["onExportFormData"], 1);
    EXPECT_EQ(perFunction["onPrint"], 1);
    EXPECT_EQ(perFunction["onPrintPreview"], 1);
    EXPECT_EQ(perFunction["onFlattenForm"], 1);
    EXPECT_EQ(perFunction["onApplyRedactions"], 1);
    EXPECT_GE(sites, 16) << "fourteen in named slots plus the two automation pipes";

    // The two "may this window go away?" decisions count the text as unsaved.
    EXPECT_TRUE(functionCalls(lines, "closeEvent", "hasUnsavedChangesAfterCommittingEdits("))
        << "closeEvent decides without committing the form text being typed";
    EXPECT_TRUE(
        functionCalls(lines, "handleSessionEnd", "hasUnsavedChangesAfterCommittingEdits("))
        << "handleSessionEnd decides without committing the form text being typed";

    // ...and reopen the edit when the user stays (Cancel, or a failed save).
    EXPECT_TRUE(functionCalls(lines, "closeEvent", "resumeFormEdit(formEdit)"));
    EXPECT_TRUE(functionCalls(lines, "handleSessionEnd", "resumeFormEdit(formEdit)"));

    // The recovery snapshot gets the text through the engine's three hooks,
    // installed where the engine is created.
    EXPECT_TRUE(functionCalls(lines, "openFile", "installAutosaveHooks()"));
    EXPECT_TRUE(functionCalls(lines, "installAutosaveHooks", "setUncommittedEditProbe("));
    EXPECT_TRUE(functionCalls(lines, "installAutosaveHooks", "setPreSnapshotFlush("));
    EXPECT_TRUE(functionCalls(lines, "installAutosaveHooks", "setPostSnapshotRestore("));
}

// Every place in MainWindow.cpp that creates a field asks the document for a
// name that is not in it.
TEST(FormFieldNamesSource, EveryFieldCreationSiteAsksTheDocumentForAName)
{
    const auto lines = mainWindowSource();
    ASSERT_GT(lines.size(), 10000u) << "premise: MainWindow.cpp was read";

    int formSites = 0;
    int signatureSites = 0;
    for (std::size_t i = 0; i < lines.size(); ++i) {
        const bool form = lines[i].code.find("CreateFormFieldCommand>(") != std::string::npos;
        const bool sig = lines[i].code.find("CreateSignatureFieldCommand>(") != std::string::npos;
        if (!form && !sig) continue;
        (form ? formSites : signatureSites) += 1;
        EXPECT_TRUE(precededBy(lines, i, 40, {"unusedFieldName("}))
            << "MainWindow::" << lines[i].function << " creates a field at line "
            << lines[i].number
            << " without taking its name from FormManager::unusedFieldName(): the "
               "name can be one the document already uses";
    }
    EXPECT_EQ(formSites, 1) << "premise: createFormField is the one form-field creation site";
    EXPECT_EQ(signatureSites, 1)
        << "premise: onSignDocument is the one signature-field creation site";

    for (const auto& l : lines) {
        EXPECT_EQ(l.code.find("fieldCounter"), std::string::npos)
            << "line " << l.number << ": a counter kept by the process is naming fields again";
    }
}
