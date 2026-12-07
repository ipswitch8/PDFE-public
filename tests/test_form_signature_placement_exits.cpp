// -*- coding: utf-8 -*-
//
// Placing a Signature field leaves creation mode; every other field type keeps
// sticky placement (DCA 0136, "Defect E" of the 2026-11-28 form/sign
// investigation).
//
// THE DEFECT
// ----------
// Sticky placement (form-field-bugs phase-9, bug 10) keeps the Form Tool armed
// after a field is placed, for every field type, so the next drag places
// another field. For Signature that is the wrong default: the user placed a
// signature field, clicked it, signed, and then "accidentally added another
// signature field because the form tool for signatures was still selected".
//
// WHAT THESE TESTS HOLD
// ---------------------
// In a shown MainWindow, with the field type armed by a real mouse click on its
// Form toolbar button and the field placed by a drag on the canvas:
//   * Signature: creationModeExited fires once, no field-type button stays
//     checked, the Form Tool is still the current tool and is in interaction
//     mode, and a second drag creates nothing;
//   * the next real click on the new field starts the signing flow (what
//     GitHub #369 asked for), and a drag after the sign creates nothing: the
//     user's accident;
//   * arming Signature again places a second signature field, so placing
//     several is still possible, one deliberate arming each;
//   * Text, Checkbox, Radio Button, Combo Box, List Box and Push Button stay
//     armed: no creationModeExited, the button stays checked, a second drag
//     creates a second field of that type.
//   * every checkable field-type button of the Form toolbar is in one of the
//     two groups, so a type added later has to be given a behaviour.
// And on a bare FormTool, with no window: the exit is fired exactly once, only
// for Signature, and only when a field was actually placed.
//
// No text is typed in this file. Mouse input goes through
// tests/helpers/real_keyboard.h (a click delivered to the top-level QWindow)
// or the canvas's own drag seam at PDF coordinates read back from the
// document; the signing flow runs through its test seam, so no dialog opens.

#include <gtest/gtest.h>

#include "helpers/form_window_fixture.h"

#include "core/UndoManager.h"
#include "forms/JavaScriptEngine.h"
#include "signatures/SignatureData.h"
#include "signatures/SignatureManager.h"

#include <QDir>
#include <QDirIterator>
#include <QFile>
#include <QFileInfo>
#include <QKeyEvent>
#include <QMouseEvent>
#include <QSettings>
#include <QTemporaryDir>
#include <QToolBar>
#include <QToolButton>

#include <filesystem>
#include <fstream>
#include <iterator>
#include <regex>
#include <set>
#include <string>

using namespace pdfe;

namespace {

struct TypeCase {
    forms::FormFieldType type;
    const char* actionName;
};

// The six field types that keep sticky placement.
const TypeCase kStickyTypes[] = {
    {forms::FormFieldType::Text, "formTextFieldAction"},
    {forms::FormFieldType::Checkbox, "formCheckboxAction"},
    {forms::FormFieldType::RadioButton, "formRadioButtonAction"},
    {forms::FormFieldType::ComboBox, "formComboBoxAction"},
    {forms::FormFieldType::ListBox, "formListBoxAction"},
    {forms::FormFieldType::PushButton, "formPushButtonAction"},
};

const char* const kAllTypeActions[] = {
    "formTextFieldAction",  "formCheckboxAction",   "formRadioButtonAction",
    "formComboBoxAction",   "formListBoxAction",    "formPushButtonAction",
    "formSignatureAction",
};

const QRectF kFirstRect(100, 300, 220, 50);
const QRectF kSecondRect(100, 420, 220, 50);

} // namespace

class FormSignaturePlacementExits : public pdfe::test::FormWindowFixture {
protected:
    void SetUp() override
    {
        FormWindowFixture::SetUp();
        ASSERT_NO_FATAL_FAILURE(copyFixture("test_single.pdf"));
        ASSERT_NO_FATAL_FAILURE(openWindow(workPdf_));
        ASSERT_TRUE(liveFields().empty()) << "premise: the document starts without fields";
        // Count the notifications and keep MainWindow's own handler (it is the
        // one that unchecks the toolbar).
        auto* tool = formTool();
        ASSERT_NE(tool, nullptr);
        ASSERT_TRUE(static_cast<bool>(tool->creationModeExited))
            << "premise: MainWindow wires creationModeExited";
        auto mainWindowHandler = tool->creationModeExited;
        tool->creationModeExited = [this, mainWindowHandler]() {
            ++exits_;
            mainWindowHandler();
        };
    }

    QAction* action(const char* name) const
    {
        return mw_->findChild<QAction*>(QString::fromLatin1(name));
    }

    /// Arm a field type the way the user does: a real mouse click on its
    /// button in the Form toolbar.
    ::testing::AssertionResult armByToolbarClick(const char* actionName)
    {
        QAction* act = action(actionName);
        if (!act) return ::testing::AssertionFailure() << "no action " << actionName;
        // The Form toolbar wraps its buttons (WrappingToolBar), so
        // QToolBar::widgetForAction() has no answer; the button is the
        // QToolButton whose default action this is.
        QToolBar* bar = mw_->formToolBarForTesting();
        if (!bar) return ::testing::AssertionFailure() << "no Form toolbar";
        QWidget* button = nullptr;
        for (QToolButton* b : bar->findChildren<QToolButton*>()) {
            if (b->defaultAction() == act) {
                button = b;
                break;
            }
        }
        if (!button)
            return ::testing::AssertionFailure() << actionName << " has no toolbar button";
        auto clicked = pdfe::test::realkb::clickAt(button, button->rect().center());
        settle();
        if (!clicked) return clicked;
        if (!act->isChecked())
            return ::testing::AssertionFailure()
                   << "clicking the " << actionName << " button did not check it";
        return ::testing::AssertionSuccess();
    }

    std::string checkedTypeActions() const
    {
        std::string out;
        for (const char* name : kAllTypeActions) {
            QAction* act = action(name);
            if (act && act->isChecked()) out += std::string(name) + " ";
        }
        return out;
    }

    int countOfType(forms::FormFieldType type) const
    {
        int n = 0;
        for (const auto& f : liveFields())
            if (f.type == type) ++n;
        return n;
    }

    ::testing::AssertionResult drag(const QRectF& r)
    {
        const bool ok = canvas_->dragByPdfCoord(0, r.left(), r.top(), r.right(), r.bottom());
        settle();
        if (!ok) return ::testing::AssertionFailure() << "the drag was not delivered";
        return ::testing::AssertionSuccess();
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

    static int signaturesInFile(const std::filesystem::path& path)
    {
        auto ctx = std::make_shared<core::MuPdfContext>();
        auto doc = core::Document::open(ctx, path);
        if (!doc) return -1;
        signatures::SignatureManager sigs(ctx);
        int n = 0;
        for (const auto& s : sigs.listSignatures(doc.get()))
            if (s.isSigned) ++n;
        return n;
    }

    /// Arm Signature from the toolbar and place one field at kFirstRect.
    void placeSignatureFromToolbar(forms::FormFieldData* out)
    {
        ASSERT_TRUE(armByToolbarClick("formSignatureAction"));
        ASSERT_NE(formTool(), nullptr);
        ASSERT_EQ(formTool()->creationFieldType(), forms::FormFieldType::Signature)
            << "premise: the toolbar click armed Signature";
        ASSERT_EQ(exits_, 0);
        ASSERT_TRUE(drag(kFirstRect));
        const auto fields = liveFields();
        ASSERT_EQ(fields.size(), 1u) << "premise: the drag placed one field";
        ASSERT_EQ(fields[0].type, forms::FormFieldType::Signature);
        *out = fields[0];
    }

    int exits_ = 0;
};

// The reported accident, up to the second drag.
TEST_F(FormSignaturePlacementExits, PlacingASignatureFieldLeavesCreationMode)
{
    forms::FormFieldData sig;
    ASSERT_NO_FATAL_FAILURE(placeSignatureFromToolbar(&sig));

    EXPECT_EQ(exits_, 1) << "placing a Signature field must fire creationModeExited once";
    EXPECT_FALSE(action("formSignatureAction")->isChecked())
        << "the Signature button is still down after the field was placed";
    EXPECT_EQ(checkedTypeActions(), "") << "no field-type button may be left checked";
    ASSERT_NE(formTool(), nullptr) << "the Form Tool must stay the current tool";
    EXPECT_FALSE(formTool()->isCreationMode())
        << "the Form Tool is still armed after placing a Signature field";
    EXPECT_TRUE(action("formToolAction")->isChecked())
        << "the Form Tool's own toolbar action must stay checked";

    // The second drag: the accident. It must create nothing.
    ASSERT_TRUE(drag(kSecondRect));
    EXPECT_EQ(liveFields().size(), 1u)
        << "a second drag created another field although the tool had been left";
    EXPECT_EQ(countOfType(forms::FormFieldType::Signature), 1);
    EXPECT_EQ(exits_, 1) << "the second drag must not notify again";
}

// What the user does next: click the new field. The Form Tool is in
// interaction mode, so the click reaches the signing flow (GitHub #369), and
// the drag after the sign, the user's accident, creates nothing.
TEST_F(FormSignaturePlacementExits, TheNextClickOnThePlacedFieldSignsAndALaterDragAddsNothing)
{
    forms::FormFieldData sig;
    ASSERT_NO_FATAL_FAILURE(placeSignatureFromToolbar(&sig));
    const auto signedPdf = dir_ / "signed.pdf";
    mw_->setSignFlowTestInputsForTesting(signInputs(signedPdf));

    ASSERT_TRUE(clickField(sig));
    spin(300);

    ASSERT_TRUE(mw_->lastSigningErrorForTesting().isEmpty())
        << mw_->lastSigningErrorForTesting().toStdString();
    ASSERT_TRUE(std::filesystem::exists(signedPdf))
        << "one click on the placed signature field did not start the signing flow";
    EXPECT_EQ(signaturesInFile(signedPdf), 1);

    ASSERT_NE(formTool(), nullptr) << "the Form Tool is still current after the sign";
    EXPECT_FALSE(formTool()->isCreationMode()) << "the sign must not arm the tool again";
    EXPECT_EQ(checkedTypeActions(), "");

    ASSERT_TRUE(drag(kSecondRect));
    EXPECT_EQ(liveFields().size(), 1u) << "a drag after signing added a second field";
    EXPECT_EQ(mw_->signatureFieldCountForTesting(), 1);
}

// Several signature fields are still possible: one deliberate arming each.
TEST_F(FormSignaturePlacementExits, ArmingSignatureAgainPlacesASecondSignatureField)
{
    forms::FormFieldData sig;
    ASSERT_NO_FATAL_FAILURE(placeSignatureFromToolbar(&sig));
    ASSERT_EQ(exits_, 1);

    ASSERT_TRUE(armByToolbarClick("formSignatureAction"));
    ASSERT_TRUE(formTool()->isCreationMode());
    ASSERT_TRUE(drag(kSecondRect));

    EXPECT_EQ(countOfType(forms::FormFieldType::Signature), 2);
    EXPECT_EQ(exits_, 2) << "the second placement leaves creation mode as well";
    EXPECT_EQ(checkedTypeActions(), "");
}

// After a Signature placement another type can be armed and is sticky.
TEST_F(FormSignaturePlacementExits, ATextFieldArmedAfterASignatureIsStickyAgain)
{
    forms::FormFieldData sig;
    ASSERT_NO_FATAL_FAILURE(placeSignatureFromToolbar(&sig));
    ASSERT_EQ(exits_, 1);

    ASSERT_TRUE(armByToolbarClick("formTextFieldAction"));
    ASSERT_TRUE(drag(kSecondRect));
    ASSERT_TRUE(drag(QRectF(100, 540, 220, 50)));

    EXPECT_EQ(countOfType(forms::FormFieldType::Text), 2);
    EXPECT_EQ(countOfType(forms::FormFieldType::Signature), 1);
    EXPECT_EQ(exits_, 1);
    EXPECT_TRUE(action("formTextFieldAction")->isChecked());
}

// Undoing the placement does not arm the tool again.
TEST_F(FormSignaturePlacementExits, UndoOfThePlacementDoesNotArmTheToolAgain)
{
    forms::FormFieldData sig;
    ASSERT_NO_FATAL_FAILURE(placeSignatureFromToolbar(&sig));
    ASSERT_TRUE(undo_->canUndo());
    undo_->undo();
    settle();
    ASSERT_TRUE(liveFields().empty()) << "premise: the undo removed the field";

    ASSERT_NE(formTool(), nullptr);
    EXPECT_FALSE(formTool()->isCreationMode());
    EXPECT_EQ(checkedTypeActions(), "");
    ASSERT_TRUE(drag(kSecondRect));
    EXPECT_TRUE(liveFields().empty()) << "a drag after the undo placed a field";
}

// The class-level guard. Whether a field type stays armed after a placement
// is a decision made per type, and this file holds the decisions: Signature
// leaves creation mode, the six types of kStickyTypes stay armed. A field
// type added to the Form toolbar later appears here as a checkable button
// that is in neither list, and this test fails until somebody decides which
// behaviour it gets and adds it to one of them.
TEST_F(FormSignaturePlacementExits, EveryFieldTypeButtonHasADecidedPlacementBehaviour)
{
    QToolBar* bar = mw_->formToolBarForTesting();
    ASSERT_NE(bar, nullptr);
    std::set<std::string> onToolbar;
    for (QAction* act : bar->actions())
        if (act->isCheckable()) onToolbar.insert(act->objectName().toStdString());

    std::set<std::string> decided{"formSignatureAction"};
    for (const TypeCase& tc : kStickyTypes) {
        EXPECT_NE(tc.type, forms::FormFieldType::Signature);
        EXPECT_TRUE(decided.insert(tc.actionName).second) << tc.actionName << " is listed twice";
    }

    EXPECT_EQ(onToolbar, decided)
        << "the checkable field-type buttons of the Form toolbar and the types this file "
           "decides a placement behaviour for are not the same set";
    EXPECT_EQ(onToolbar.size(), std::size(kAllTypeActions));
    for (const char* name : kAllTypeActions)
        EXPECT_EQ(onToolbar.count(name), 1u) << name;
}

class FormStickyTypesStaySticky : public FormSignaturePlacementExits,
                                  public ::testing::WithParamInterface<TypeCase> {};

// form-field-bugs phase-9, bug 10, unchanged for every other type.
TEST_P(FormStickyTypesStaySticky, TheToolStaysArmedAndASecondDragPlacesASecondField)
{
    const TypeCase tc = GetParam();
    ASSERT_TRUE(armByToolbarClick(tc.actionName));
    ASSERT_EQ(formTool()->creationFieldType(), tc.type);

    ASSERT_TRUE(drag(kFirstRect));
    ASSERT_EQ(countOfType(tc.type), 1) << "premise: the first drag placed a field";
    EXPECT_EQ(exits_, 0) << "placing this type must not leave creation mode";
    EXPECT_TRUE(action(tc.actionName)->isChecked()) << "the button must stay down";
    ASSERT_NE(formTool(), nullptr);
    EXPECT_EQ(formTool()->creationFieldType(), tc.type);

    ASSERT_TRUE(drag(kSecondRect));
    EXPECT_EQ(countOfType(tc.type), 2) << "the second drag must place a second field";
    EXPECT_EQ(liveFields().size(), 2u);
    EXPECT_EQ(exits_, 0);
    EXPECT_EQ(checkedTypeActions(), std::string(tc.actionName) + " ");
}

INSTANTIATE_TEST_SUITE_P(
    AllOtherTypes, FormStickyTypesStaySticky, ::testing::ValuesIn(kStickyTypes),
    [](const ::testing::TestParamInfo<TypeCase>& info) {
        std::string n = info.param.actionName;  // e.g. formTextFieldAction
        return n.substr(4, n.size() - 4 - 6);   // TextField
    });

// ---------------------------------------------------------------------------
// The fixture itself: a window test must leave the account's settings alone.
// ---------------------------------------------------------------------------
//
// Found by the phase-4 real-GUI work, not by a user: after a run of these
// tests the settings file of the account that ran them listed the tests'
// temporary "work.pdf" files as recent documents. MainWindow::openFile records
// the file in the recent-files list and the last-used directory, the test
// binary runs under the product's own settings identity (tests/test_main.cpp),
// and nothing in FormWindowFixture pointed the settings anywhere else. The
// fixture now sets PDFE_SETTINGS_PATH to a file in its temporary directory for
// the life of each test.
//
// That was half of it. PDFE_SETTINGS_PATH used to move AppSettings, the theme
// and the toolbar layout only; the image-stamp library and the
// signature-image library each constructed a QSettings of their own and kept
// writing to the account's store. A MainWindow saves the (empty) image-stamp
// list when it is destroyed, so on a profile that had no settings file yet,
// one window test created it. The first version of this test compared the
// account's file before and after and passed on a machine whose file already
// held that key; the full-suite runner, which gives every suite an empty
// profile, showed the file appearing. Those writers now open the store
// through pdfe::app::openSettingsStore() (src/app/SettingsStore.h), which
// honours the variable. The trust-anchor store does not, on purpose; see
// SettingsStoreSource below.
//
// The test therefore does not depend on what the machine's settings file
// holds: for its own duration it points the DEFAULT settings location of this
// process at an empty directory of its own (QSettings::setPath, the fresh
// profile), runs a window through open, edit, save and destruction, and
// requires that directory to be still empty. That is a probe in this one test,
// not how the fixture isolates anything: the fixture's only redirection is
// PDFE_SETTINGS_PATH. It also still compares the account's real file before
// and after, byte for byte, and requires the private file to have received
// the recent-files entry, so that "nothing written" cannot be the reason.
//
// On Windows the default store is the registry and QSettings::setPath does not
// move it, so the fresh-profile half is compiled out there and only the
// private-file half remains; the test has been run on Linux only.
class FormWindowFixtureSettings : public pdfe::test::FormWindowFixture {
protected:
    static QByteArray bytesOf(const QString& path, bool* exists)
    {
        QFile f(path);
        *exists = f.exists();
        if (!*exists || !f.open(QIODevice::ReadOnly)) return {};
        return f.readAll();
    }

    /// Everything under @p root, files and directories, relative to it.
    static QStringList entriesUnder(const QString& root)
    {
        QStringList out;
        QDirIterator it(root, QDir::AllEntries | QDir::NoDotAndDotDot | QDir::Hidden,
                        QDirIterator::Subdirectories);
        while (it.hasNext()) out << QDir(root).relativeFilePath(it.next());
        out.sort();
        return out;
    }

    void SetUp() override
    {
        // Where a default QSettings() of this process lives: the product's
        // own identity, i.e. the settings of whoever runs the tests.
        accountSettingsPath_ = QSettings().fileName();
        ASSERT_FALSE(accountSettingsPath_.isEmpty());
        before_ = bytesOf(accountSettingsPath_, &existedBefore_);
#ifndef Q_OS_WIN
        // <root>/<organisation>/<application>.conf
        QDir root = QFileInfo(accountSettingsPath_).dir();
        ASSERT_TRUE(root.cdUp());
        accountRoot_ = root.absolutePath();
        freshProfile_ = std::make_unique<QTemporaryDir>();
        ASSERT_TRUE(freshProfile_->isValid());
        QSettings::setPath(QSettings::NativeFormat, QSettings::UserScope, freshProfile_->path());
        defaultMoved_ = true;
        ASSERT_TRUE(QSettings().fileName().startsWith(freshProfile_->path()))
            << "premise: a default QSettings() now resolves inside the fresh profile, got "
            << QSettings().fileName().toStdString();
        ASSERT_TRUE(entriesUnder(freshProfile_->path()).isEmpty());
#endif
        FormWindowFixture::SetUp();
    }

    void TearDown() override
    {
        FormWindowFixture::TearDown();
#ifndef Q_OS_WIN
        if (defaultMoved_) {
            QSettings::setPath(QSettings::NativeFormat, QSettings::UserScope, accountRoot_);
            EXPECT_EQ(QSettings().fileName().toStdString(), accountSettingsPath_.toStdString())
                << "the default settings location was not put back; later tests in this "
                   "process would use the wrong store";
        }
        freshProfile_.reset();
#endif
    }

    QString accountSettingsPath_;
    QString accountRoot_;
    QByteArray before_;
    bool existedBefore_ = false;
    bool defaultMoved_ = false;
    std::unique_ptr<QTemporaryDir> freshProfile_;
};

TEST_F(FormWindowFixtureSettings, AWindowTestDoesNotWriteTheAccountsSettingsFile)
{
    // Not fatal: without the redirection the rest of the test still runs and
    // shows the consequence.
    const QString privatePath = QString::fromLocal8Bit(qgetenv("PDFE_SETTINGS_PATH"));
    const bool redirected = !privatePath.isEmpty();
    EXPECT_TRUE(redirected)
        << "the fixture did not point the application's settings at a private file";
    if (redirected) {
        EXPECT_NE(QFileInfo(privatePath).absoluteFilePath(),
                  QFileInfo(accountSettingsPath_).absoluteFilePath());
        EXPECT_TRUE(privatePath.startsWith(QString::fromStdString(dir_.string())))
            << "the private settings file must be inside the test's temporary directory";
    }

    // What a window test does: open a file, change it, save it, close down.
    ASSERT_NO_FATAL_FAILURE(copyFixture("test_single.pdf"));
    ASSERT_NO_FATAL_FAILURE(openWindow(workPdf_));
    forms::FormFieldData field;
    ASSERT_NO_FATAL_FAILURE(placeField(forms::FormFieldType::Text, kFirstRect, &field));
    ASSERT_TRUE(pressShortcutOf(QStringLiteral("saveAction"), QApplication::focusWidget()));
    ASSERT_TRUE(undo_->isClean()) << "premise: the save completed";
    mw_->clearRecoveryForTesting();
    mw_.reset();
    settle();

    // The writes went to the private file ...
    if (redirected) {
        QSettings priv(privatePath, QSettings::IniFormat);
        const QStringList recent = priv.value("RecentFiles/list").toStringList();
        EXPECT_TRUE(recent.contains(QString::fromStdString(workPdf_.string())))
            << "premise: opening a file records it in the settings the application uses; "
               "recent files there: "
            << recent.join(QStringLiteral(", ")).toStdString();
    }

#ifndef Q_OS_WIN
    // ... nothing at all appeared in the fresh profile, whatever the machine's
    // own settings file holds ...
    const QStringList appeared = entriesUnder(freshProfile_->path());
    QString shown;
    for (const QString& e : appeared) {
        QFile f(QDir(freshProfile_->path()).filePath(e));
        shown += QStringLiteral("\n  ") + e;
        if (QFileInfo(f).isFile() && f.open(QIODevice::ReadOnly))
            shown += QStringLiteral(":\n") + QString::fromUtf8(f.read(600));
    }
    EXPECT_TRUE(appeared.isEmpty())
        << "a window test wrote to the default settings store although PDFE_SETTINGS_PATH "
           "was set. Written under the fresh profile:"
        << shown.toStdString();
#endif

    // ... and the account's own file is byte for byte what it was.
    bool existsAfter = false;
    const QByteArray after = bytesOf(accountSettingsPath_, &existsAfter);
    EXPECT_EQ(existsAfter, existedBefore_)
        << "the test created or removed " << accountSettingsPath_.toStdString();
    EXPECT_TRUE(after == before_)
        << "the test changed the settings file of the account that runs it ("
        << accountSettingsPath_.toStdString() << "): " << before_.size() << " bytes before, "
        << after.size() << " after";
}

// The class-level guard for the settings store: no code under src/ constructs
// a QSettings at the default location by itself. Every reader and writer goes
// through pdfe::app::openSettingsStore(), the one place that knows
// PDFE_SETTINGS_PATH. A new library that persists something with a bare
// `QSettings s;` would be one more store the test seam cannot move; this test
// names the line.
//
// ONE NAMED EXCEPTION: src/signatures/TrustAnchorManager.cpp, four sites. The
// trust-anchor store holds the certificates the application trusts when it
// verifies a signature. Making it follow an environment variable would change
// where the application takes its trust from, which is a change to the
// signing trust model: nobody asked for it, nobody has reviewed it, and it is
// not needed for the defect this guards (a window test writing the account's
// settings; opening and closing a window does not write trust anchors). It
// stays on the default store until somebody decides otherwise, on purpose.
// The exception is exact: the test fails if that file has any other number of
// such constructions than four, so the exception cannot outlive its reason
// unnoticed, and it fails for any other file.
TEST(SettingsStoreSource, NoDefaultQSettingsOutsideTheSharedHelper)
{
    const auto src = std::filesystem::path(TEST_FIXTURES_DIR).parent_path().parent_path() / "src";
    ASSERT_TRUE(std::filesystem::is_directory(src));
    const std::regex bare(R"(\bQSettings\s+[A-Za-z_]\w*\s*;|\bQSettings\s*\(\s*\)|\bQSettings\s*>\s*\(\s*\)|\bnew\s+QSettings\s*;|\bQSettings\s+[A-Za-z_]\w*\s*\{\s*\})");
    int filesRead = 0;
    int helperHits = 0;
    // The named exception (see above): this file, exactly this many sites.
    const std::string kTrustAnchorFile = "signatures/TrustAnchorManager.cpp";
    const int kTrustAnchorSites = 4;
    int trustAnchorHits = 0;
    std::string trustAnchorLines;
    std::string offenders;
    for (const auto& entry : std::filesystem::recursive_directory_iterator(src)) {
        if (!entry.is_regular_file()) continue;
        const auto ext = entry.path().extension().string();
        if (ext != ".cpp" && ext != ".h") continue;
        std::ifstream in(entry.path(), std::ios::binary);
        ASSERT_TRUE(in.good()) << entry.path();
        ++filesRead;
        const bool isHelper = entry.path().filename() == "SettingsStore.h";
        const bool isTrustAnchors =
            std::filesystem::relative(entry.path(), src).generic_string() == kTrustAnchorFile;
        std::string line;
        int n = 0;
        while (std::getline(in, line)) {
            ++n;
            const auto comment = line.find("//");
            const std::string code = comment == std::string::npos ? line : line.substr(0, comment);
            if (!std::regex_search(code, bare)) continue;
            if (isHelper) {
                ++helperHits;
            } else if (isTrustAnchors) {
                ++trustAnchorHits;
                trustAnchorLines += " " + std::to_string(n);
            } else {
                offenders += "\n  " + std::filesystem::relative(entry.path(), src).string() + ":" +
                             std::to_string(n) + ": " + code;
            }
        }
    }
    ASSERT_GT(filesRead, 100) << "premise: the scan really read the source tree";
    EXPECT_EQ(helperHits, 1)
        << "premise: the shared helper itself is where the one default QSettings is made, so "
           "the pattern does match what it is looking for";
    EXPECT_EQ(trustAnchorHits, kTrustAnchorSites)
        << "the exception for src/" << kTrustAnchorFile
        << " is out of date. It is allowed exactly " << kTrustAnchorSites
        << " default-located QSettings constructions, because the trust-anchor store is "
           "deliberately NOT moved by PDFE_SETTINGS_PATH (a signing-trust decision nobody has "
           "made). Found " << trustAnchorHits << " (lines:" << trustAnchorLines
        << "). If the trust-anchor store now goes through openSettingsStore(), remove the "
           "exception from this test and record who reviewed the change; if a site was added "
           "or removed, update the count deliberately.";
    EXPECT_EQ(offenders, "")
        << "a default-located QSettings is constructed outside src/app/SettingsStore.h; open "
           "the store with pdfe::app::openSettingsStore() instead:"
        << offenders;
}

// ---------------------------------------------------------------------------
// The tool on its own: no window, no toolbar.
// ---------------------------------------------------------------------------

class FormToolSignaturePlacement : public ::testing::Test {
protected:
    void SetUp() override
    {
        context_ = std::make_shared<core::MuPdfContext>();
        const auto pdf = std::filesystem::path(TEST_FIXTURES_DIR) / "test_single.pdf";
        ASSERT_TRUE(std::filesystem::exists(pdf));
        document_ = core::Document::open(context_, pdf);
        ASSERT_NE(document_, nullptr);
        manager_ = std::make_unique<forms::FormManager>(context_);
        js_ = std::make_unique<forms::JavaScriptEngine>(context_);
        undo_ = std::make_unique<commands::UndoManager>();
        tool_ = std::make_unique<forms::FormTool>(manager_.get(), js_.get(), undo_.get());
        page_ = document_->page(0);
        tool_->activate();
        tool_->setPage(page_.get());
        tool_->creationModeExited = [this]() {
            ++exits_;
            typeAtExit_ = tool_->creationFieldType();
        };
        tool_->fieldCreated = [this](int, forms::FormFieldType type, QRectF r) {
            ++creates_;
            // The notification must come AFTER the field exists.
            EXPECT_EQ(exits_, exitsBeforeCreate_) << "creationModeExited fired before the field "
                                                     "was created";
            manager_->createFormField(page_.get(), type, r,
                                      "Placed" + std::to_string(creates_));
        };
    }

    void TearDown() override
    {
        tool_.reset();
        page_.reset();
        undo_.reset();
        js_.reset();
        manager_.reset();
        document_.reset();
        context_.reset();
    }

    void dragRect(const QRectF& r)
    {
        exitsBeforeCreate_ = exits_;
        QMouseEvent press(QEvent::MouseButtonPress, QPointF(0, 0), QPointF(0, 0), Qt::LeftButton,
                          Qt::LeftButton, Qt::NoModifier);
        tool_->onMousePress(&press, 0, r.topLeft());
        QMouseEvent move(QEvent::MouseMove, QPointF(0, 0), QPointF(0, 0), Qt::LeftButton,
                         Qt::LeftButton, Qt::NoModifier);
        tool_->onMouseMove(&move, 0, r.bottomRight());
        QMouseEvent release(QEvent::MouseButtonRelease, QPointF(0, 0), QPointF(0, 0),
                            Qt::LeftButton, Qt::LeftButton, Qt::NoModifier);
        tool_->onMouseRelease(&release, 0, r.bottomRight());
    }

    std::size_t fieldCount() const { return manager_->getFormFields(page_.get()).size(); }

    std::shared_ptr<core::MuPdfContext> context_;
    std::unique_ptr<core::Document> document_;
    std::unique_ptr<forms::FormManager> manager_;
    std::unique_ptr<forms::JavaScriptEngine> js_;
    std::unique_ptr<commands::UndoManager> undo_;
    std::unique_ptr<forms::FormTool> tool_;
    std::unique_ptr<core::Page> page_;
    int exits_ = 0;
    int exitsBeforeCreate_ = 0;
    int creates_ = 0;
    forms::FormFieldType typeAtExit_ = forms::FormFieldType::Text;
};

TEST_F(FormToolSignaturePlacement, ASignaturePlacementFiresTheExitOnceAndDisarms)
{
    tool_->setCreationFieldType(forms::FormFieldType::Signature);
    dragRect(QRectF(72, 72, 180, 54));
    ASSERT_EQ(creates_, 1);
    ASSERT_EQ(fieldCount(), 1u);

    EXPECT_EQ(exits_, 1);
    EXPECT_FALSE(tool_->isCreationMode());
    EXPECT_EQ(typeAtExit_, forms::FormFieldType::Unknown)
        << "the tool must already be disarmed when it notifies";

    // A second drag is an interaction-mode gesture: nothing is created.
    dragRect(QRectF(72, 200, 180, 54));
    EXPECT_EQ(creates_, 1);
    EXPECT_EQ(fieldCount(), 1u);
    EXPECT_EQ(exits_, 1);
}

// A press and release without a drag places nothing, so it must not disarm:
// the user who clicks once on the page by mistake still has Signature armed.
TEST_F(FormToolSignaturePlacement, ADragTooSmallToPlaceAFieldKeepsSignatureArmed)
{
    tool_->setCreationFieldType(forms::FormFieldType::Signature);
    dragRect(QRectF(72, 72, 4, 4));
    ASSERT_EQ(creates_, 0) << "premise: a 4pt drag places nothing";

    EXPECT_EQ(exits_, 0);
    EXPECT_TRUE(tool_->isCreationMode());
    EXPECT_EQ(tool_->creationFieldType(), forms::FormFieldType::Signature);

    dragRect(QRectF(72, 72, 180, 54));
    EXPECT_EQ(creates_, 1) << "the real drag that follows still places the field";
    EXPECT_EQ(exits_, 1);
}

// Esc during the rubber band cancels the placement and leaves creation mode
// once; the release that follows creates nothing and does not notify again.
TEST_F(FormToolSignaturePlacement, EscDuringTheDragStillNotifiesExactlyOnce)
{
    tool_->setCreationFieldType(forms::FormFieldType::Signature);
    QMouseEvent press(QEvent::MouseButtonPress, QPointF(0, 0), QPointF(0, 0), Qt::LeftButton,
                      Qt::LeftButton, Qt::NoModifier);
    tool_->onMousePress(&press, 0, QPointF(72, 72));
    QMouseEvent move(QEvent::MouseMove, QPointF(0, 0), QPointF(0, 0), Qt::LeftButton,
                     Qt::LeftButton, Qt::NoModifier);
    tool_->onMouseMove(&move, 0, QPointF(252, 126));
    ASSERT_TRUE(tool_->cancelInProgress());
    QMouseEvent release(QEvent::MouseButtonRelease, QPointF(0, 0), QPointF(0, 0), Qt::LeftButton,
                        Qt::LeftButton, Qt::NoModifier);
    tool_->onMouseRelease(&release, 0, QPointF(252, 126));

    EXPECT_EQ(creates_, 0);
    EXPECT_EQ(exits_, 1);
    EXPECT_FALSE(tool_->isCreationMode());
}

class FormToolStickyTypes : public FormToolSignaturePlacement,
                            public ::testing::WithParamInterface<TypeCase> {};

TEST_P(FormToolStickyTypes, PlacementDoesNotFireTheExit)
{
    const auto type = GetParam().type;
    tool_->setCreationFieldType(type);
    dragRect(QRectF(72, 72, 180, 54));
    dragRect(QRectF(72, 200, 180, 54));

    EXPECT_EQ(creates_, 2);
    EXPECT_EQ(exits_, 0);
    EXPECT_TRUE(tool_->isCreationMode());
    EXPECT_EQ(tool_->creationFieldType(), type);
}

INSTANTIATE_TEST_SUITE_P(
    AllOtherTypes, FormToolStickyTypes, ::testing::ValuesIn(kStickyTypes),
    [](const ::testing::TestParamInfo<TypeCase>& info) {
        std::string n = info.param.actionName;
        return n.substr(4, n.size() - 4 - 6);
    });
