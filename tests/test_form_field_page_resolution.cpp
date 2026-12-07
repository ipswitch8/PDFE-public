// -*- coding: utf-8 -*-
//
// A form field is looked up on the page it is ON, not on the page at the
// centre of the viewport (DCA 0133, "Defect B" of the 2026-11-28 form/sign
// investigation).
//
// THE DEFECT
// ----------
// FormTool reported a selection as a bare widget index. MainWindow's
// onFormFieldSelected / onFormFieldValueChanged, and the Delete Field toolbar
// action, turned that index back into a field with canvas_->currentPage() --
// the page under the vertical centre of the viewport. With two pages visible
// that is routinely a different page from the one that was clicked:
//
//   * that page has no widget at the index -> FormManager::getFormField throws
//     MuPdfException("Widget index out of range: N") out of
//     PdfCanvas::mousePressEvent and the application terminates;
//   * that page has one -> the Form Properties panel shows THAT field (a
//     Signature field with "No editable value" for a clicked text field, in the
//     user's file), a panel edit is committed against it, and Delete Field
//     deletes it.
//
// WHAT THESE TESTS HOLD
// ---------------------
// Every test first ASSERTS its premise: the field's page is not
// canvas->currentPage(). Without that a test here would pass on the broken
// code, which is how the defect survived (every earlier MainWindow form test
// used page 0 of a document whose current page was 0).
//
// Click positions come from the field's own rectangle, read back through a
// FormManager, and are mapped with PdfCanvas::canvasRectFromPdf. Nothing is a
// guessed canvas offset.
//
// KEYBOARD: text is typed with tests/helpers/real_keyboard.h -- a shown,
// active MainWindow, focus given by a real mouse click, keys delivered to the
// top-level QWindow so Qt's focus routing and shortcut handling decide who
// receives them. No QKeyEvent is sent to a widget and no editor text is set.
//
// The containment tests (ToolDispatchContainment, and
// AThrowingFieldLookupIsContainedAndReported) force a REAL throwing lookup,
// FormManager::getFormField with an index the page does not have, from inside
// each tool handler the canvas dispatches to. Containment is the backstop; the
// page-resolution tests above do not depend on it.
//
// MUTATIONS KILLED: see docs/audit/dca/0133 and the pipeline's
// evidence/phase-2/mutation-checks.md.

#include <gtest/gtest.h>

#include "annotations/AnnotationManager.h"
#include "annotations/AnnotationTool.h"
#include "core/Document.h"
#include "core/MuPdfContext.h"
#include "core/Page.h"
#include "forms/FormFieldData.h"
#include "forms/FormFieldType.h"
#include "forms/FormManager.h"
#include "forms/FormTool.h"
#include "ui/FormFieldPropertiesPanel.h"
#include "ui/MainWindow.h"
#include "ui/PdfCanvas.h"

#include "helpers/real_keyboard.h"

#include <QAction>
#include <QApplication>
#include <QLabel>
#include <QLineEdit>
#include <QMenu>
#include <QMouseEvent>
#include <QStackedWidget>
#include <QStandardPaths>
#include <QStatusBar>
#include <QTemporaryDir>
#include <QTest>
#include <QTimer>

#include <array>
#include <exception>
#include <filesystem>
#include <fstream>
#include <memory>
#include <optional>
#include <regex>
#include <string>
#include <vector>

using namespace pdfe;
namespace realkb = pdfe::test::realkb;

namespace {

// The message MuPDF's wrapper gives for an index the page does not have. Both
// the original crash and the forced lookups below produce it.
const QString kLookupError = QStringLiteral("Widget index out of range");

// An index no page in these tests has.
constexpr int kNoSuchWidget = 9999;

void settle()
{
    for (int i = 0; i < 5; ++i) QApplication::processEvents();
}

// qWarning / qCritical text seen while a test runs. The containment tests
// assert the failure was logged; nothing else reads it.
QStringList& capturedWarnings()
{
    static QStringList list;
    return list;
}
QtMessageHandler g_previousHandler = nullptr;
void captureMessages(QtMsgType type, const QMessageLogContext& ctx, const QString& msg)
{
    if (type == QtWarningMsg || type == QtCriticalMsg) capturedWarnings() << msg;
    if (g_previousHandler) g_previousHandler(type, ctx, msg);
}

bool anyWarningContains(const QString& needle)
{
    for (const auto& w : capturedWarnings())
        if (w.contains(needle)) return true;
    return false;
}

// A tool whose handlers can each be armed to perform a form lookup that
// throws. It is installed with PdfCanvas::setCurrentTool, so the canvas
// dispatches to it exactly as it does to the Form Tool.
class ThrowingLookupTool : public annotations::AnnotationTool {
public:
    enum Handler { None, Press, Move, Release, DoubleClick, Key, ContextMenu, HandlerCount };

    explicit ThrowingLookupTool(std::shared_ptr<core::MuPdfContext> ctx)
        : manager_(std::move(ctx)) {}

    annotations::AnnotationType toolType() const override
    {
        return annotations::AnnotationType::Text;
    }

    void onMousePress(QMouseEvent*, int, QPointF) override { hit(Press); }
    void onMouseMove(QMouseEvent*, int, QPointF) override { hit(Move); }
    void onMouseRelease(QMouseEvent*, int, QPointF) override { hit(Release); }
    void onMouseDoubleClick(QMouseEvent*, int, QPointF) override { hit(DoubleClick); }
    void onKeyPress(QKeyEvent*) override { hit(Key); }
    QMenu* onContextMenu(QMouseEvent*, int, QPointF) override
    {
        hit(ContextMenu);
        return nullptr;
    }

    bool hasPage() const { return page_ != nullptr; }

    Handler armed = None;
    std::array<int, HandlerCount> calls{};

private:
    void hit(Handler h)
    {
        ++calls[h];
        if (armed == h) {
            // Throws pdfe::core::MuPdfException: the page has no such widget.
            (void)manager_.getFormField(page_, kNoSuchWidget);
        }
    }

    forms::FormManager manager_;
};

const char* handlerName(ThrowingLookupTool::Handler h)
{
    switch (h) {
        case ThrowingLookupTool::Press: return "Press";
        case ThrowingLookupTool::Move: return "Move";
        case ThrowingLookupTool::Release: return "Release";
        case ThrowingLookupTool::DoubleClick: return "DoubleClick";
        case ThrowingLookupTool::Key: return "Key";
        case ThrowingLookupTool::ContextMenu: return "ContextMenu";
        default: return "None";
    }
}

} // namespace

class FormFieldPageResolution : public ::testing::Test {
protected:
    void SetUp() override
    {
        const auto src = std::filesystem::path(TEST_FIXTURES_DIR) / "test_3page.pdf";
        ASSERT_TRUE(std::filesystem::exists(src)) << "test_3page.pdf fixture missing";

        // Recovery sidecars and settings go to Qt's test locations, never to
        // the directories the user's installed PDFE reads.
        savedTestMode_ = QStandardPaths::isTestModeEnabled();
        QStandardPaths::setTestModeEnabled(true);

        tempDir_ = std::make_unique<QTemporaryDir>();
        ASSERT_TRUE(tempDir_->isValid());
        workPdf_ = std::filesystem::path(tempDir_->path().toStdString()) / "three_pages.pdf";
        std::filesystem::copy_file(src, workPdf_);

        // A modal dialog or a popup menu would wedge the suite. Nothing here
        // should raise one; if something does, close it and fail the test
        // with what it was.
        modalWatcher_ = std::make_unique<QTimer>();
        QObject::connect(modalWatcher_.get(), &QTimer::timeout, [this]() {
            if (QWidget* w = QApplication::activeModalWidget()) {
                modalsSeen_ += QStringLiteral("modal '") + w->windowTitle() + QStringLiteral("' | ");
                w->close();
            }
            if (QWidget* w = QApplication::activePopupWidget()) {
                modalsSeen_ += QStringLiteral("popup '") + w->objectName() + QStringLiteral("' | ");
                w->close();
            }
        });
        modalWatcher_->start(20);

        capturedWarnings().clear();
        g_previousHandler = qInstallMessageHandler(captureMessages);
        handlerInstalled_ = true;

        mw_ = std::make_unique<ui::MainWindow>();
        mw_->resize(1280, 900);
        ASSERT_TRUE(realkb::showAndActivate(mw_.get()));
        mw_->openFile(QString::fromStdString(workPdf_.string()));
        settle();
        ASSERT_NE(mw_->documentForTesting(), nullptr);
        ASSERT_GE(mw_->documentForTesting()->pageCount(), 3);

        canvas_ = mw_->canvasForTesting();
        ASSERT_NE(canvas_, nullptr);
        ASSERT_TRUE(mw_->activateToolByObjectName(QStringLiteral("formToolAction")));
        settle();
        ASSERT_NE(formTool(), nullptr);

        // Zoom out until all three pages are inside the viewport, so a field
        // on any page can take a real mouse click while another page is the
        // current one. This is the situation the user was in: two pages
        // visible, the click on the page that is not at the centre.
        bool allVisible = false;
        for (float zoom : {0.5f, 0.4f, 0.3f, 0.25f, 0.2f, 0.15f, 0.1f}) {
            canvas_->setZoom(zoom);
            settle();
            if (pageIsFullyVisible(0) && pageIsFullyVisible(lastPage())) {
                allVisible = true;
                break;
            }
        }
        ASSERT_TRUE(allVisible) << "could not fit all pages in the canvas ("
                                << canvas_->width() << "x" << canvas_->height() << ")";
        // currentPage() is derived in paintEvent from the viewport centre.
        canvas_->repaint();
        settle();

        currentPage_ = canvas_->currentPage();
        // The page the fields under test go on: any page that is not current.
        otherPage_ = (currentPage_ == lastPage()) ? 0 : lastPage();
        ASSERT_NE(otherPage_, currentPage_);
        ASSERT_TRUE(fieldsOn(currentPage_).empty()) << "premise: the fixture has no fields";
        ASSERT_TRUE(fieldsOn(otherPage_).empty()) << "premise: the fixture has no fields";
    }

    void TearDown() override
    {
        if (mw_) mw_->clearRecoveryForTesting();
        mw_.reset();
        QApplication::processEvents();
        if (handlerInstalled_) qInstallMessageHandler(g_previousHandler);
        g_previousHandler = nullptr;
        if (modalWatcher_) modalWatcher_->stop();
        modalWatcher_.reset();
        tempDir_.reset();
        QStandardPaths::setTestModeEnabled(savedTestMode_);
        EXPECT_TRUE(modalsSeen_.isEmpty())
            << "a modal dialog or popup was raised: " << modalsSeen_.toStdString();
    }

    int lastPage() const { return mw_->documentForTesting()->pageCount() - 1; }

    forms::FormTool* formTool() const
    {
        return dynamic_cast<forms::FormTool*>(canvas_->currentTool());
    }

    bool pageIsFullyVisible(int page) const
    {
        const auto info = mw_->documentForTesting()->pageInfo(page);
        const QRectF onCanvas =
            canvas_->canvasRectFromPdf(page, QRectF(0, 0, info.widthPt, info.heightPt));
        return onCanvas.isValid() && QRectF(canvas_->rect()).contains(onCanvas);
    }

    // The fields on @p page of the LIVE document, through a FormManager of the
    // test's own.
    std::vector<forms::FormFieldData> fieldsOn(int page) const
    {
        auto* doc = mw_->documentForTesting();
        forms::FormManager mgr(doc->context());
        auto pg = doc->page(page);
        return mgr.getFormFields(pg.get());
    }

    std::optional<forms::FormFieldData> fieldNamed(int page, const std::string& name) const
    {
        for (const auto& f : fieldsOn(page))
            if (f.fieldName == name) return f;
        return std::nullopt;
    }

    // Place a field with the real Form Tool by dragging @p pdfRect on @p page.
    // The rectangle says where the field is to GO; where it then IS comes back
    // from the document.
    void placeField(forms::FormFieldType type, int page, const QRectF& pdfRect,
                    forms::FormFieldData* out)
    {
        ASSERT_NE(formTool(), nullptr);
        const auto before = fieldsOn(page);
        formTool()->setCreationFieldType(type);
        ASSERT_TRUE(canvas_->dragByPdfCoord(page, pdfRect.left(), pdfRect.top(),
                                            pdfRect.right(), pdfRect.bottom()));
        settle();
        const auto after = fieldsOn(page);
        ASSERT_EQ(after.size(), before.size() + 1)
            << "the Form Tool did not create a field on page " << page;
        for (const auto& f : after) {
            bool existed = false;
            for (const auto& b : before)
                if (b.fieldName == f.fieldName) existed = true;
            if (!existed) {
                ASSERT_EQ(f.type, type);
                ASSERT_EQ(f.pageIndex, page);
                *out = f;
                return;
            }
        }
        FAIL() << "the new field has the name of an existing one";
    }

    // The canvas point for a PDF point on @p page.
    QPoint canvasPoint(int page, const QPointF& pdfPoint) const
    {
        return canvas_->canvasRectFromPdf(page, QRectF(pdfPoint.x(), pdfPoint.y(), 1.0, 1.0))
            .center()
            .toPoint();
    }

    // A real mouse click on the canvas at a PDF point. An exception leaving
    // the click is the original defect; it is reported as a failure carrying
    // the exception text instead of taking the test binary down.
    ::testing::AssertionResult clickOnPage(int page, const QPointF& pdfPoint)
    {
        try {
            auto clicked = realkb::clickAt(canvas_, canvasPoint(page, pdfPoint));
            settle();
            return clicked;
        } catch (const std::exception& e) {
            return ::testing::AssertionFailure()
                   << "an exception left the canvas mouse handler: " << e.what();
        }
    }

    ::testing::AssertionResult clickField(const forms::FormFieldData& field)
    {
        return clickOnPage(field.pageIndex, field.rect.center());
    }

    // A point on @p field's page that is on the page and in no field: below
    // the field's rectangle, checked against the document.
    QPointF emptyPointNear(const forms::FormFieldData& field) const
    {
        auto* doc = mw_->documentForTesting();
        forms::FormManager mgr(doc->context());
        auto pg = doc->page(field.pageIndex);
        const auto info = doc->pageInfo(field.pageIndex);
        for (const qreal dy : {80.0, -80.0, 160.0, -160.0}) {
            const QPointF p(field.rect.center().x(), field.rect.center().y() + dy);
            if (p.y() < 10 || p.y() > info.heightPt - 10) continue;
            if (!mgr.getFormFieldAt(pg.get(), p).has_value()) return p;
        }
        ADD_FAILURE() << "no empty point found near field " << field.fieldName;
        return {};
    }

    ui::FormFieldPropertiesPanel* panel() const
    {
        return mw_->findChild<ui::FormFieldPropertiesPanel*>(
            QStringLiteral("formFieldPropertiesPanel"));
    }
    QString panelName() const
    {
        auto* l = mw_->findChild<QLabel*>(QStringLiteral("formFieldNameLabel"));
        return l ? l->text() : QStringLiteral("(no name label)");
    }
    QString panelType() const
    {
        auto* l = mw_->findChild<QLabel*>(QStringLiteral("formFieldTypeLabel"));
        return l ? l->text() : QStringLiteral("(no type label)");
    }
    QLineEdit* panelTextEdit() const
    {
        return mw_->findChild<QLineEdit*>(QStringLiteral("formFieldTextEdit"));
    }
    // The widget the panel's editor stack is showing ("formFieldTextEdit" for
    // a single-line text field, "formFieldNoEditor" for a signature field).
    QString panelEditorShown() const
    {
        auto* stack = mw_->findChild<QStackedWidget*>(QStringLiteral("formFieldEditorStack"));
        if (!stack || !stack->currentWidget()) return QStringLiteral("(no editor stack)");
        return stack->currentWidget()->objectName();
    }

    static QString typeName(forms::FormFieldType t)
    {
        return QString::fromStdString(forms::formFieldTypeName(t));
    }

    // The premise every test states: the field is on a page that is not the
    // canvas's current page, at the moment of the click.
    ::testing::AssertionResult notOnTheCurrentPage(const forms::FormFieldData& field) const
    {
        if (canvas_->currentPage() == field.pageIndex)
            return ::testing::AssertionFailure()
                   << "premise broken: field " << field.fieldName << " is on page "
                   << field.pageIndex << ", which IS the canvas's current page";
        return ::testing::AssertionSuccess();
    }

    std::unique_ptr<QTemporaryDir> tempDir_;
    std::filesystem::path workPdf_;
    std::unique_ptr<QTimer> modalWatcher_;
    QString modalsSeen_;
    std::unique_ptr<ui::MainWindow> mw_;
    ui::PdfCanvas* canvas_ = nullptr;
    int currentPage_ = -1;
    int otherPage_ = -1;
    bool savedTestMode_ = false;
    bool handlerInstalled_ = false;
};

// The crash. The current page has no field at all, so the old lookup asked it
// for widget 0 and threw. Uses the canvas click seam, which hands the press to
// PdfCanvas::mousePressEvent directly: anything that leaves the handler
// arrives here.
TEST_F(FormFieldPageResolution, ClickingAFieldOnANonCurrentPageDoesNotThrowAndShowsThatField)
{
    forms::FormFieldData field;
    ASSERT_NO_FATAL_FAILURE(
        placeField(forms::FormFieldType::Text, otherPage_, QRectF(100, 300, 220, 50), &field));
    ASSERT_TRUE(fieldsOn(currentPage_).empty())
        << "premise: the current page has no widget at the clicked field's index";
    ASSERT_TRUE(notOnTheCurrentPage(field));

    const QPointF at = field.rect.center();
    std::string thrown;
    bool clicked = false;
    try {
        clicked = canvas_->clickByPdfCoord(field.pageIndex, at.x(), at.y());
    } catch (const std::exception& e) {
        thrown = e.what();
    }
    settle();
    EXPECT_TRUE(thrown.empty())
        << "an exception left PdfCanvas::mousePressEvent: " << thrown;
    EXPECT_TRUE(clicked);
    ASSERT_TRUE(notOnTheCurrentPage(field)) << "the click must not have changed the page";

    EXPECT_EQ(panelName().toStdString(), field.fieldName);
    EXPECT_EQ(panelType().toStdString(), typeName(forms::FormFieldType::Text).toStdString());
    EXPECT_EQ(panelEditorShown().toStdString(), "formFieldTextEdit");
    ASSERT_NE(panel(), nullptr);
    EXPECT_EQ(panel()->currentWidgetIndex(), field.widgetIndex);
    // Contained or not, nothing went wrong, so nothing may have been reported.
    EXPECT_FALSE(anyWarningContains(kLookupError));
    EXPECT_FALSE(mw_->statusBar()->currentMessage().contains(kLookupError))
        << mw_->statusBar()->currentMessage().toStdString();
}

// The user's symptom. The current page has a SIGNATURE field at the same
// widget index as the clicked TEXT field; the panel used to show the signature
// field and "No editable value".
TEST_F(FormFieldPageResolution, PanelShowsTheClickedTextFieldNotTheCurrentPagesSignatureField)
{
    forms::FormFieldData signature;
    ASSERT_NO_FATAL_FAILURE(placeField(forms::FormFieldType::Signature, currentPage_,
                                       QRectF(100, 300, 220, 50), &signature));
    forms::FormFieldData text;
    ASSERT_NO_FATAL_FAILURE(
        placeField(forms::FormFieldType::Text, otherPage_, QRectF(100, 300, 220, 50), &text));
    ASSERT_EQ(signature.widgetIndex, text.widgetIndex)
        << "premise: both pages have a field at the same widget index";
    ASSERT_NE(signature.fieldName, text.fieldName);
    ASSERT_TRUE(notOnTheCurrentPage(text));
    ASSERT_EQ(canvas_->currentPage(), signature.pageIndex)
        << "premise: the signature field is on the current page";

    ASSERT_TRUE(clickField(text));
    ASSERT_TRUE(notOnTheCurrentPage(text));

    EXPECT_EQ(panelName().toStdString(), text.fieldName);
    EXPECT_EQ(panelType().toStdString(), typeName(forms::FormFieldType::Text).toStdString());
    EXPECT_EQ(panelEditorShown().toStdString(), "formFieldTextEdit")
        << "the panel must offer the text field's value editor";
    ASSERT_NE(panelTextEdit(), nullptr);
    EXPECT_FALSE(panelTextEdit()->isReadOnly());
    ASSERT_NE(formTool(), nullptr);
    EXPECT_TRUE(formTool()->isEditingField()) << "the click must also start the edit";
}

// Typing on the canvas into a field on a non-current page, with the real
// keyboard: the value lands on that field and the panel follows it.
TEST_F(FormFieldPageResolution, TypingOnTheCanvasFillsTheClickedFieldOnANonCurrentPage)
{
    forms::FormFieldData onCurrent;
    ASSERT_NO_FATAL_FAILURE(placeField(forms::FormFieldType::Text, currentPage_,
                                       QRectF(100, 300, 220, 50), &onCurrent));
    forms::FormFieldData target;
    ASSERT_NO_FATAL_FAILURE(
        placeField(forms::FormFieldType::Text, otherPage_, QRectF(100, 300, 220, 50), &target));
    ASSERT_TRUE(notOnTheCurrentPage(target));

    ASSERT_TRUE(clickField(target));
    ASSERT_TRUE(notOnTheCurrentPage(target));
    EXPECT_EQ(panelName().toStdString(), target.fieldName);

    ASSERT_TRUE(realkb::typeText(mw_.get(), canvas_, QStringLiteral("Hello 42")));
    settle();
    ASSERT_NE(formTool(), nullptr);
    EXPECT_EQ(formTool()->editBufferForTesting(), "Hello 42");

    ASSERT_TRUE(clickOnPage(target.pageIndex, emptyPointNear(target)));  // commit
    const auto after = fieldNamed(target.pageIndex, target.fieldName);
    ASSERT_TRUE(after.has_value());
    EXPECT_EQ(after->value, "Hello 42");
    const auto untouched = fieldNamed(onCurrent.pageIndex, onCurrent.fieldName);
    ASSERT_TRUE(untouched.has_value());
    EXPECT_EQ(untouched->value, "");
}

// An edit made in the Form Properties panel lands on the clicked field. Both
// pages have a text field at the same widget index, so the old code committed
// the panel's text to the current page's field.
TEST_F(FormFieldPageResolution, PanelEditLandsOnTheClickedFieldAndLeavesTheOtherPageAlone)
{
    forms::FormFieldData onCurrent;
    ASSERT_NO_FATAL_FAILURE(placeField(forms::FormFieldType::Text, currentPage_,
                                       QRectF(100, 300, 220, 50), &onCurrent));
    forms::FormFieldData target;
    ASSERT_NO_FATAL_FAILURE(
        placeField(forms::FormFieldType::Text, otherPage_, QRectF(100, 300, 220, 50), &target));
    ASSERT_EQ(onCurrent.widgetIndex, target.widgetIndex)
        << "premise: both pages have a text field at the same widget index";

    // Give the current page's field a value of its own, typed on the canvas.
    ASSERT_TRUE(clickField(onCurrent));
    ASSERT_TRUE(realkb::typeText(mw_.get(), canvas_, QStringLiteral("alpha")));
    ASSERT_TRUE(clickOnPage(onCurrent.pageIndex, emptyPointNear(onCurrent)));  // commit
    {
        const auto f = fieldNamed(onCurrent.pageIndex, onCurrent.fieldName);
        ASSERT_TRUE(f.has_value());
        ASSERT_EQ(f->value, "alpha") << "premise: the current page's field holds 'alpha'";
    }

    ASSERT_TRUE(notOnTheCurrentPage(target));
    ASSERT_TRUE(clickField(target));
    ASSERT_TRUE(notOnTheCurrentPage(target));
    EXPECT_EQ(panelName().toStdString(), target.fieldName);
    EXPECT_EQ(panelType().toStdString(), typeName(forms::FormFieldType::Text).toStdString());

    // Type into the panel's value editor: a real click for focus, real keys,
    // Return to commit.
    QLineEdit* editor = panelTextEdit();
    ASSERT_NE(editor, nullptr);
    ASSERT_EQ(panelEditorShown().toStdString(), "formFieldTextEdit");
    ASSERT_TRUE(realkb::clickWidget(editor));
    ASSERT_TRUE(realkb::typeText(mw_.get(), editor, QStringLiteral("bravo")));
    ASSERT_TRUE(realkb::pressKey(mw_.get(), editor, Qt::Key_Return));
    settle();
    ASSERT_TRUE(notOnTheCurrentPage(target));

    const auto edited = fieldNamed(target.pageIndex, target.fieldName);
    ASSERT_TRUE(edited.has_value());
    EXPECT_EQ(edited->value, "bravo") << "the panel edit must land on the clicked field";
    const auto other = fieldNamed(onCurrent.pageIndex, onCurrent.fieldName);
    ASSERT_TRUE(other.has_value());
    EXPECT_EQ(other->value, "alpha") << "the field on the current page must be unchanged";
    // No other page gained or lost a field.
    for (int p = 0; p <= lastPage(); ++p) {
        const std::size_t expected = (p == currentPage_ || p == otherPage_) ? 1u : 0u;
        EXPECT_EQ(fieldsOn(p).size(), expected) << "page " << p;
    }
}

// The Delete Field toolbar action resolved its target the same way: widget
// index from the panel, page from the canvas.
TEST_F(FormFieldPageResolution, DeleteFieldActionDeletesTheSelectedFieldOnItsOwnPage)
{
    forms::FormFieldData onCurrent;
    ASSERT_NO_FATAL_FAILURE(placeField(forms::FormFieldType::Text, currentPage_,
                                       QRectF(100, 300, 220, 50), &onCurrent));
    forms::FormFieldData target;
    ASSERT_NO_FATAL_FAILURE(
        placeField(forms::FormFieldType::Text, otherPage_, QRectF(100, 300, 220, 50), &target));
    ASSERT_EQ(onCurrent.widgetIndex, target.widgetIndex);
    ASSERT_TRUE(notOnTheCurrentPage(target));

    ASSERT_TRUE(clickField(target));
    ASSERT_TRUE(notOnTheCurrentPage(target));

    auto* deleteField = mw_->findChild<QAction*>(QStringLiteral("formDeleteFieldAction"));
    ASSERT_NE(deleteField, nullptr);
    std::string thrown;
    try {
        deleteField->trigger();
    } catch (const std::exception& e) {
        thrown = e.what();
    }
    settle();
    EXPECT_TRUE(thrown.empty()) << "Delete Field threw: " << thrown;

    EXPECT_FALSE(fieldNamed(target.pageIndex, target.fieldName).has_value())
        << "the selected field must be the one deleted";
    EXPECT_TRUE(fieldNamed(onCurrent.pageIndex, onCurrent.fieldName).has_value())
        << "the field on the current page must survive";
}

// Tab moves the selection from the keyboard handler, not the mouse handler.
// Same lookup, same exposure.
TEST_F(FormFieldPageResolution, TabToTheNextFieldOnANonCurrentPageShowsThatField)
{
    forms::FormFieldData first;
    ASSERT_NO_FATAL_FAILURE(
        placeField(forms::FormFieldType::Text, otherPage_, QRectF(100, 300, 220, 50), &first));
    forms::FormFieldData second;
    ASSERT_NO_FATAL_FAILURE(
        placeField(forms::FormFieldType::Text, otherPage_, QRectF(100, 450, 220, 50), &second));
    // The current page has ONE field, so it has widget 0 but not widget 1.
    forms::FormFieldData onCurrent;
    ASSERT_NO_FATAL_FAILURE(placeField(forms::FormFieldType::Text, currentPage_,
                                       QRectF(100, 300, 220, 50), &onCurrent));
    ASSERT_TRUE(notOnTheCurrentPage(first));

    ASSERT_TRUE(clickField(first));
    EXPECT_EQ(panelName().toStdString(), first.fieldName);

    std::string thrown;
    try {
        ASSERT_TRUE(realkb::pressKey(mw_.get(), canvas_, Qt::Key_Tab));
    } catch (const std::exception& e) {
        thrown = e.what();
    }
    settle();
    EXPECT_TRUE(thrown.empty()) << "an exception left the canvas key handler: " << thrown;
    ASSERT_TRUE(notOnTheCurrentPage(first));
    EXPECT_EQ(QApplication::focusWidget(), canvas_) << "Tab must stay with the Form Tool";

    ASSERT_NE(formTool(), nullptr);
    const auto selected = formTool()->selectedFieldData();
    EXPECT_EQ(selected.fieldName, second.fieldName) << "premise: Tab selected the second field";
    EXPECT_EQ(panelName().toStdString(), second.fieldName);
    EXPECT_FALSE(anyWarningContains(kLookupError));
}

// The backstop, through the real Form Tool wiring. The selection callback is
// replaced by one that performs a lookup the page cannot satisfy; the press
// that triggers it must not let the exception out, must say what happened, and
// must leave a working application behind.
TEST_F(FormFieldPageResolution, AThrowingFieldLookupIsContainedAndReported)
{
    forms::FormFieldData field;
    ASSERT_NO_FATAL_FAILURE(
        placeField(forms::FormFieldType::Text, otherPage_, QRectF(100, 300, 220, 50), &field));
    ASSERT_TRUE(notOnTheCurrentPage(field));
    ASSERT_NE(formTool(), nullptr);

    const auto original = formTool()->fieldSelected;
    ASSERT_TRUE(static_cast<bool>(original));
    int lookups = 0;
    auto* doc = mw_->documentForTesting();
    const int page = field.pageIndex;
    formTool()->fieldSelected = [&lookups, doc, page](auto...) {
        ++lookups;
        forms::FormManager mgr(doc->context());
        auto pg = doc->page(page);
        (void)mgr.getFormField(pg.get(), kNoSuchWidget);  // throws MuPdfException
    };

    const QPointF at = field.rect.center();
    std::string thrown;
    try {
        canvas_->clickByPdfCoord(field.pageIndex, at.x(), at.y());
    } catch (const std::exception& e) {
        thrown = e.what();
    }
    settle();
    ASSERT_EQ(lookups, 1) << "premise: the press reached the throwing lookup";
    EXPECT_TRUE(thrown.empty()) << "an exception left PdfCanvas::mousePressEvent: " << thrown;
    EXPECT_TRUE(anyWarningContains(kLookupError))
        << "the failure must be logged; warnings seen: "
        << capturedWarnings().join(QStringLiteral(" || ")).toStdString();
    EXPECT_TRUE(mw_->statusBar()->currentMessage().contains(kLookupError))
        << "the failure must be shown in the status bar; it says: "
        << mw_->statusBar()->currentMessage().toStdString();

    // The application is still working: with the real callback back, clicking
    // away and then on the field selects it and shows it.
    formTool()->fieldSelected = original;
    ASSERT_TRUE(mw_->isVisible());
    ASSERT_TRUE(clickOnPage(field.pageIndex, emptyPointNear(field)));
    ASSERT_TRUE(clickField(field));
    EXPECT_EQ(panelName().toStdString(), field.fieldName);
    ASSERT_TRUE(realkb::typeText(mw_.get(), canvas_, QStringLiteral("ok")));
    EXPECT_EQ(formTool()->editBufferForTesting(), "ok");
}

// The same mistake with an ANNOTATION index. deleteSelectedAnnotation() (the
// invokable behind the annotation-delete automation pipe) paired the selected
// annotation's index with canvas_->currentPage() although MainWindow records
// the page of the selection next to the index.
TEST_F(FormFieldPageResolution, DeleteSelectedAnnotationActsOnTheSelectionsOwnPage)
{
    auto* doc = mw_->documentForTesting();
    auto* annots = mw_->annotationManagerForTesting();
    ASSERT_NE(annots, nullptr);
    const auto countOn = [&](int page) {
        auto pg = doc->page(page);
        return annots->getAnnotations(pg.get()).size();
    };
    ASSERT_EQ(countOn(currentPage_), 0u);
    ASSERT_EQ(countOn(otherPage_), 0u);
    {
        auto cur = doc->page(currentPage_);
        annots->createAnnotation(cur.get(), annotations::AnnotationType::Square,
                                 QRectF(100, 100, 80, 40));
        auto other = doc->page(otherPage_);
        annots->createAnnotation(other.get(), annotations::AnnotationType::Square,
                                 QRectF(100, 100, 80, 40));
        annots->createAnnotation(other.get(), annotations::AnnotationType::Circle,
                                 QRectF(100, 300, 80, 40));
    }
    ASSERT_EQ(countOn(currentPage_), 1u);
    ASSERT_EQ(countOn(otherPage_), 2u);
    ASSERT_NE(canvas_->currentPage(), otherPage_)
        << "premise: the selected annotation is not on the current page";

    // Annotation 1 of the non-current page. The current page has no index 1.
    mw_->setSelectedAnnotationForTesting(otherPage_, 1);
    std::string thrown;
    bool deleted = false;
    try {
        deleted = mw_->deleteSelectedAnnotation();
    } catch (const std::exception& e) {
        thrown = e.what();
    }
    settle();
    EXPECT_TRUE(thrown.empty()) << "deleteSelectedAnnotation threw: " << thrown;
    EXPECT_TRUE(deleted);
    EXPECT_EQ(countOn(otherPage_), 1u) << "the selected annotation must be the one deleted";
    EXPECT_EQ(countOn(currentPage_), 1u) << "the current page's annotation must survive";
    {
        auto other = doc->page(otherPage_);
        const auto left = annots->getAnnotations(other.get());
        ASSERT_EQ(left.size(), 1u);
        EXPECT_EQ(left[0].type, annotations::AnnotationType::Square)
            << "annotation 1 (the circle) was selected; annotation 0 must remain";
    }
}

// Containment at every handler the canvas dispatches to the current tool.
class ToolDispatchContainment
    : public FormFieldPageResolution,
      public ::testing::WithParamInterface<ThrowingLookupTool::Handler> {};

TEST_P(ToolDispatchContainment, AThrowingLookupInTheToolHandlerIsContainedAndReported)
{
    const auto handler = GetParam();

    auto owned = std::make_unique<ThrowingLookupTool>(mw_->documentForTesting()->context());
    ThrowingLookupTool* tool = owned.get();
    canvas_->setCurrentTool(std::move(owned));
    settle();
    ASSERT_EQ(canvas_->currentTool(), tool);

    // Two points on the non-current page, well inside it.
    const auto info = mw_->documentForTesting()->pageInfo(otherPage_);
    const QPointF pdfA(info.widthPt * 0.4, info.heightPt * 0.5);
    const QPointF pdfB(info.widthPt * 0.6, info.heightPt * 0.5);
    const QPoint a = canvas_->mapTo(mw_.get(), canvasPoint(otherPage_, pdfA));
    const QPoint b = canvas_->mapTo(mw_.get(), canvasPoint(otherPage_, pdfB));
    ASSERT_NE(a, b);
    QWindow* window = mw_->windowHandle();
    ASSERT_NE(window, nullptr);

    // An ordinary click first: binds the tool to the page and gives the canvas
    // the keyboard focus the way a user does.
    ASSERT_TRUE(clickOnPage(otherPage_, pdfA));
    ASSERT_EQ(tool->calls[ThrowingLookupTool::Press], 1);
    ASSERT_TRUE(tool->hasPage());
    ASSERT_EQ(QApplication::focusWidget(), canvas_);
    ASSERT_NE(canvas_->currentPage(), otherPage_);
    ASSERT_FALSE(anyWarningContains(kLookupError));

    std::string thrown;
    try {
        switch (handler) {
            case ThrowingLookupTool::Press:
                tool->armed = handler;
                QTest::mouseClick(window, Qt::LeftButton, Qt::NoModifier, a);
                break;
            case ThrowingLookupTool::Move:
                QTest::mousePress(window, Qt::LeftButton, Qt::NoModifier, a);
                tool->armed = handler;
                QTest::mouseMove(window, b);
                tool->armed = ThrowingLookupTool::None;
                QTest::mouseRelease(window, Qt::LeftButton, Qt::NoModifier, b);
                break;
            case ThrowingLookupTool::Release:
                QTest::mousePress(window, Qt::LeftButton, Qt::NoModifier, a);
                tool->armed = handler;
                QTest::mouseRelease(window, Qt::LeftButton, Qt::NoModifier, a);
                break;
            case ThrowingLookupTool::DoubleClick:
                tool->armed = handler;
                QTest::mouseDClick(window, Qt::LeftButton, Qt::NoModifier, a);
                break;
            case ThrowingLookupTool::Key:
                tool->armed = handler;
                ASSERT_TRUE(realkb::typeText(mw_.get(), canvas_, QStringLiteral("a")));
                break;
            case ThrowingLookupTool::ContextMenu: {
                // The right PRESS is what reaches AnnotationTool::onContextMenu
                // (PdfCanvas::mousePressEvent). It is handed to the canvas
                // directly, not through the window: a right click through the
                // window is followed by Qt's own QContextMenuEvent, for which
                // the canvas opens its default popup menu (menu.exec) whatever
                // the tool did -- a modal loop this suite must not enter.
                tool->armed = handler;
                const QPointF local = canvasPoint(otherPage_, pdfA);
                QMouseEvent press(QEvent::MouseButtonPress, local,
                                  canvas_->mapToGlobal(local), Qt::RightButton,
                                  Qt::RightButton, Qt::NoModifier);
                QApplication::sendEvent(canvas_, &press);
                break;
            }
            default:
                FAIL() << "unhandled handler";
        }
    } catch (const std::exception& e) {
        thrown = e.what();
    }
    tool->armed = ThrowingLookupTool::None;
    settle();

    ASSERT_GE(tool->calls[handler], 1)
        << "premise: the canvas dispatched " << handlerName(handler) << " to the tool";
    EXPECT_TRUE(thrown.empty())
        << "an exception left the canvas " << handlerName(handler) << " handler: " << thrown;
    EXPECT_TRUE(anyWarningContains(kLookupError))
        << "the failure must be logged; warnings seen: "
        << capturedWarnings().join(QStringLiteral(" || ")).toStdString();
    EXPECT_TRUE(mw_->statusBar()->currentMessage().contains(kLookupError))
        << "the failure must be shown in the status bar; it says: "
        << mw_->statusBar()->currentMessage().toStdString();

    // Still alive and still dispatching: the next ordinary click reaches the
    // tool.
    ASSERT_TRUE(mw_->isVisible());
    ASSERT_EQ(canvas_->currentTool(), tool);
    const int pressesBefore = tool->calls[ThrowingLookupTool::Press];
    ASSERT_TRUE(clickOnPage(otherPage_, pdfB));
    EXPECT_EQ(tool->calls[ThrowingLookupTool::Press], pressesBefore + 1);
}

INSTANTIATE_TEST_SUITE_P(
    Handlers, ToolDispatchContainment,
    ::testing::Values(ThrowingLookupTool::Press, ThrowingLookupTool::Move,
                      ThrowingLookupTool::Release, ThrowingLookupTool::DoubleClick,
                      ThrowingLookupTool::Key, ThrowingLookupTool::ContextMenu),
    [](const ::testing::TestParamInfo<ThrowingLookupTool::Handler>& info) {
        return std::string(handlerName(info.param));
    });

// ---------------------------------------------------------------------------
// CLASS-LEVEL: no form-widget lookup in MainWindow takes its page from the
// viewport.
//
// A widget index is an index into ONE page's widget list. This reads
// src/ui/MainWindow.cpp and, for every statement that uses such an index
// (FormManager::getFormField, and the commands that take a widget index),
// finds the document_->page(...) call that supplied its page and follows that
// call's argument back to where it was given a value. A page that comes from
// canvas_->currentPage() fails, whichever callback it is in -- including one
// written after this test.
// ---------------------------------------------------------------------------
namespace {

struct WidgetIndexSite {
    std::string function;   // enclosing top-level MainWindow:: definition
    int line = 0;           // the statement that uses a widget index
    int pageLine = 0;       // the document_->page(...) call that feeds it
    std::string pageArg;    // that call's argument
    std::string pageSource; // the code that gave the argument its value
};

std::string withoutLineComment(const std::string& line)
{
    const auto pos = line.find("//");
    return pos == std::string::npos ? line : line.substr(0, pos);
}

// Top-level definitions in MainWindow.cpp start in column 0 and name the
// function as MainWindow::name( on that line.
std::string topLevelFunctionOn(const std::string& line)
{
    if (line.empty() || line[0] == ' ' || line[0] == '\t' || line[0] == '}' ||
        line[0] == '#' || line[0] == '{' || line[0] == '/') {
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

bool usesAWidgetIndex(const std::string& code)
{
    for (const char* needle :
         {"formManager_->getFormField(", "SetFieldValueCommand>(",
          "SetChoiceSelectionCommand>(", "DeleteFormFieldCommand>(",
          "SetFieldAppearanceCommand>("}) {
        if (code.find(needle) != std::string::npos) return true;
    }
    return false;
}

std::vector<WidgetIndexSite> widgetIndexSites()
{
    const auto source = std::filesystem::path(TEST_FIXTURES_DIR).parent_path().parent_path()
                        / "src" / "ui" / "MainWindow.cpp";
    std::ifstream in(source, std::ios::binary);
    std::vector<std::string> code;      // comment-stripped, index = line - 1
    std::vector<std::string> function;  // enclosing top-level function per line
    std::string line, current;
    while (std::getline(in, line)) {
        const std::string name = topLevelFunctionOn(line);
        if (!name.empty()) current = name;
        code.push_back(withoutLineComment(line));
        function.push_back(current);
    }

    const std::regex pageCall(R"(document_->page\(([^()]*(?:\([^()]*\))?[^()]*)\))");
    std::vector<WidgetIndexSite> sites;
    for (std::size_t i = 0; i < code.size(); ++i) {
        if (!usesAWidgetIndex(code[i])) continue;
        WidgetIndexSite site;
        site.function = function[i];
        site.line = static_cast<int>(i) + 1;

        // The nearest document_->page(...) above, inside the same function.
        for (std::size_t j = i + 1; j-- > 0 && function[j] == function[i];) {
            std::smatch m;
            if (std::regex_search(code[j], m, pageCall)) {
                site.pageLine = static_cast<int>(j) + 1;
                site.pageArg = m[1].str();
                break;
            }
        }
        if (site.pageLine == 0) {
            sites.push_back(site);
            continue;
        }

        // Where the argument got its value. An expression is its own source;
        // a plain identifier is followed to its nearest initialisation or
        // assignment above (a parameter has none and is its own source).
        site.pageSource = site.pageArg;
        static const std::regex identifier(R"(^\s*[A-Za-z_]\w*\s*$)");
        if (std::regex_match(site.pageArg, identifier)) {
            const std::string name =
                std::regex_replace(site.pageArg, std::regex(R"(\s+)"), "");
            const std::regex assigned("\\b" + name + R"(\s*=[^=])");
            for (std::size_t j = static_cast<std::size_t>(site.pageLine); j-- > 0 &&
                                                          function[j] == function[i];) {
                if (std::regex_search(code[j], assigned)) {
                    site.pageSource = code[j];
                    break;
                }
            }
        }
        sites.push_back(site);
    }
    return sites;
}

} // namespace

TEST(FormFieldPageResolutionSource, NoFormWidgetLookupTakesItsPageFromTheViewport)
{
    const auto sites = widgetIndexSites();

    // PREMISE: the scan sees the sites known to exist and resolved a page for
    // each, so it is not passing because it reads nothing.
    int inSelected = 0, inValueChanged = 0, inFontChanged = 0;
    for (const auto& s : sites) {
        if (s.function == "onFormFieldSelected") ++inSelected;
        if (s.function == "onFormFieldValueChanged") ++inValueChanged;
        if (s.function == "onFormFieldFontChanged") ++inFontChanged;
    }
    ASSERT_GE(sites.size(), 10u) << "premise: MainWindow.cpp uses widget indices in many places";
    ASSERT_EQ(1, inSelected) << "premise: onFormFieldSelected looks the field up once";
    ASSERT_EQ(3, inValueChanged)
        << "premise: onFormFieldValueChanged reads the old selection and builds two commands";
    ASSERT_EQ(2, inFontChanged);

    for (const auto& s : sites) {
        ASSERT_NE(0, s.pageLine)
            << "MainWindow::" << s.function << " line " << s.line
            << " uses a widget index and no document_->page(...) call above it "
               "in that function supplies the page; the scan cannot vouch for it.";

        // The one deliberate exception: a read-back seam for the choice-routing
        // test, documented as reading "the LIVE current page". Its index comes
        // from firstListBoxForTesting(), which enumerates that same page.
        if (s.function == "committedSelectionForTesting") {
            EXPECT_NE(s.pageSource.find("currentPage()"), std::string::npos)
                << "the exception is stale: this seam no longer reads the current page";
            continue;
        }

        EXPECT_EQ(s.pageSource.find("currentPage()"), std::string::npos)
            << "MainWindow::" << s.function << " line " << s.line
            << " uses a form widget index on a page taken from the viewport:\n    "
            << s.pageSource << "\n(page argument '" << s.pageArg << "' at line "
            << s.pageLine << "). A widget index belongs to the page the tool or "
               "the panel says the field is on (DCA 0133).";
    }
}
