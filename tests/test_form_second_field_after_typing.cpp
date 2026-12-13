// -*- coding: utf-8 -*-
//
// Placing a second form field after typing into the first (crash report,
// 2026-12-13, installed v0.5.8 on Linux, a 16-page document).
//
// The user's steps, with the Form tool:
//   1. drag out a text field (sticky placement keeps the tool armed);
//   2. click the new field and type into it;
//   3. drag out another text field  ->  SIGSEGV, instantly.
//
// ROOT CAUSE (the user's own gdb backtrace, symbolised against the unstripped
// release binary): PdfCanvas::mousePressEvent -> PdfCanvas::bindToolToPage ->
// FormTool::onPageChangingImpl -> FormTool::commitEdit ->
// FormManager::getFormField -> Page::fzPage on a FREED Page.
// bindToolToPage() replaced its owning toolPage_ -- destroying the page the
// tool was bound to -- and only THEN called setPage(), whose page-changing hook
// commits the open edit against that page. It fires when the second press
// lands on a different page from the one being edited, which on a multi-page
// document is the ordinary case (scroll on, place the next field).
//
// The tests take the same route the user did: a real MainWindow, the Form Tool
// action, real drags and clicks delivered to the top-level QWindow and real key
// clicks (tests/helpers/real_keyboard.h). Nothing is called on the FormTool
// directly.
//
// DETERMINISM. A read of freed memory in a Release build can "work" by luck,
// so the fixture asks glibc to poison every freed block (M_PERTURB): the stale
// Page then holds garbage and the use faults every time, as it did for the
// user. The MSVC debug heap does the same with 0xDD.
//
// Every assertion runs unconditionally. No DISABLED_, GTEST_SKIP or
// "UIA cannot see it" escape: the outcome is read from the document.

#include <gtest/gtest.h>

#include "annotations/AnnotationTool.h"
#include "core/Document.h"
#include "core/Page.h"
#include "forms/FormFieldData.h"
#include "forms/FormFieldType.h"
#include "forms/FormManager.h"
#include "forms/FormTool.h"
#include "ui/MainWindow.h"
#include "ui/PdfCanvas.h"

#include <QAction>
#include <QApplication>
#include <QCoreApplication>
#include <QTest>
#include <QWidget>
#include <QWindow>

#include <filesystem>
#include <memory>
#include <string>
#include <vector>

#if defined(__GLIBC__)
#include <malloc.h>
#endif

#include "helpers/real_keyboard.h"

namespace realkb = pdfe::test::realkb;

using pdfe::forms::FormFieldData;
using pdfe::forms::FormFieldType;
using pdfe::forms::FormManager;
using pdfe::forms::FormTool;
using pdfe::ui::MainWindow;
using pdfe::ui::PdfCanvas;

namespace {

void settle() {
    QCoreApplication::processEvents();
    QCoreApplication::processEvents();
}

class FormSecondFieldAfterTyping : public ::testing::Test {
protected:
    void SetUp() override {
#if defined(__GLIBC__)
        mallopt(M_PERTURB, 0xA5);
#endif
    }
    void TearDown() override {
        canvas_ = nullptr;
        mw_.reset();
#if defined(__GLIBC__)
        mallopt(M_PERTURB, 0);
#endif
    }

    // Open @p fixture in a shown, active MainWindow; arm the Form Tool unless
    // @p armForm is false.
    void open(const char* fixture, bool armForm = true) {
        const auto path = std::filesystem::path(TEST_FIXTURES_DIR) / fixture;
        ASSERT_TRUE(std::filesystem::exists(path)) << "harness: " << fixture << " missing";
        mw_ = std::make_unique<MainWindow>();
        mw_->openFile(QString::fromStdString(path.string()));
        settle();
        ASSERT_NE(mw_->documentForTesting(), nullptr) << "harness: fixture did not open";
        mw_->resize(1280, 900);
        ASSERT_TRUE(realkb::showAndActivate(mw_.get()));
        settle();
        canvas_ = mw_->canvasForTesting();
        ASSERT_NE(canvas_, nullptr);
        if (armForm) ASSERT_NO_FATAL_FAILURE(armFormTool());
    }

    void triggerAction(const char* objectName) {
        auto* act = mw_->findChild<QAction*>(QString::fromLatin1(objectName));
        ASSERT_NE(act, nullptr) << "harness: no " << objectName;
        act->trigger();
        settle();
    }

    void armFormTool() {
        auto* formAct = mw_->findChild<QAction*>(QStringLiteral("formToolAction"));
        ASSERT_NE(formAct, nullptr) << "harness: no formToolAction";
        formAct->trigger();
        settle();
        auto* tool = dynamic_cast<FormTool*>(canvas_->currentTool());
        ASSERT_NE(tool, nullptr) << "harness: the Form Tool is not current";
        // Activating the Form Tool arms Text creation (sticky placement).
        ASSERT_TRUE(tool->isCreationMode()) << "harness: the Form Tool is not armed";
    }

    FormTool* tool() { return dynamic_cast<FormTool*>(canvas_->currentTool()); }

    // Fields on @p pageIndex, read fresh from the live document every time.
    std::vector<FormFieldData> fields(int pageIndex) {
        auto* doc = mw_->documentForTesting();
        if (!doc) return {};
        auto page = doc->page(pageIndex);
        if (!page) return {};
        FormManager reader(doc->context());
        return reader.getFormFields(page.get());
    }

    QPoint canvasPointForPdf(int pageIndex, const QPointF& p) {
        return canvas_->canvasRectFromPdf(pageIndex, QRectF(p.x(), p.y(), 1.0, 1.0))
            .center()
            .toPoint();
    }

    // A real drag on page @p pageIndex from @p a to @p b (PDF points),
    // delivered to the top-level QWindow like realkb::clickAt.
    void dragPdf(int pageIndex, const QPointF& a, const QPointF& b) {
        QWindow* win = mw_->windowHandle();
        ASSERT_NE(win, nullptr);
        const QPoint from = canvas_->mapTo(mw_.get(), canvasPointForPdf(pageIndex, a));
        const QPoint to = canvas_->mapTo(mw_.get(), canvasPointForPdf(pageIndex, b));
        for (const QPoint& pt : {from, to}) {
            QWidget* under = mw_->childAt(pt);
            ASSERT_TRUE(under == canvas_ || canvas_->isAncestorOf(under))
                << "harness: (" << pt.x() << "," << pt.y() << ") is on "
                << realkb::describe(under) << ", not the canvas";
        }
        QTest::mousePress(win, Qt::LeftButton, Qt::NoModifier, from);
        QTest::mouseMove(win, (from + to) / 2);
        QTest::mouseMove(win, to);
        QTest::mouseRelease(win, Qt::LeftButton, Qt::NoModifier, to);
        settle();
    }

    void clickPdf(int pageIndex, const QPointF& p) {
        ASSERT_TRUE(realkb::clickAt(canvas_, canvasPointForPdf(pageIndex, p)));
        settle();
    }

    // Steps 1 and 2 on @p pageIndex: place a text field, click it, type.
    void placeAndType(int pageIndex, const QString& text) {
        ASSERT_NO_FATAL_FAILURE(dragPdf(pageIndex, QPointF(72, 100), QPointF(272, 130)));
        const auto placed = fields(pageIndex);
        ASSERT_EQ(placed.size(), 1u) << "harness: the first drag did not place a field";
        ASSERT_EQ(placed[0].type, FormFieldType::Text);
        ASSERT_TRUE(tool()->isCreationMode()) << "placement is sticky: the tool should stay armed";
        ASSERT_NO_FATAL_FAILURE(clickPdf(pageIndex, placed[0].rect.center()));
        ASSERT_TRUE(tool()->isEditingField()) << "harness: clicking the new field did not start an edit";
        ASSERT_TRUE(realkb::typeText(mw_.get(), canvas_, text));
        settle();
        ASSERT_EQ(tool()->editBufferForTesting(), text.toStdString()) << "harness: typing failed";
    }

    std::unique_ptr<MainWindow> mw_;
    PdfCanvas* canvas_ = nullptr;
};

// The reported sequence with the second field on ANOTHER page -- the route of
// the user's crash. Before the fix the press on page 2 committed page 1's open
// edit through a freed Page and the process died with SIGSEGV.
TEST_F(FormSecondFieldAfterTyping, PlacingTheNextFieldOnAnotherPageCommitsTheEditAndDoesNotCrash) {
    ASSERT_NO_FATAL_FAILURE(open("test_3page.pdf"));
    ASSERT_GE(mw_->documentForTesting()->pageCount(), 2);
    auto* const armed = tool();
    ASSERT_NO_FATAL_FAILURE(placeAndType(0, QStringLiteral("Hello")));

    // Bring page 2 into view (scrolling does not rebind the tool) and place
    // the next field there.
    canvas_->goToPage(1);
    settle();
    ASSERT_NO_FATAL_FAILURE(dragPdf(1, QPointF(72, 100), QPointF(272, 130)));

    const auto page1 = fields(0);
    const auto page2 = fields(1);
    ASSERT_EQ(page1.size(), 1u) << "the first field is gone";
    EXPECT_EQ(page1[0].value, "Hello") << "the edit open on page 1 was not committed";
    ASSERT_EQ(page2.size(), 1u) << "the drag on page 2 did not place a field there";
    EXPECT_EQ(page2[0].type, FormFieldType::Text);
    EXPECT_EQ(tool(), armed) << "placing the second field replaced the FormTool";
    EXPECT_FALSE(tool()->isEditingField());
}

// The same steps with both fields on one page. This route never crashed (the
// tool stays bound to the same page, so no rebind runs); it pins that the
// press which places the second field still commits the first field's text.
TEST_F(FormSecondFieldAfterTyping, PlacingTheNextFieldOnTheSamePageCommitsTheEdit) {
    ASSERT_NO_FATAL_FAILURE(open("test_blank.pdf"));
    auto* const armed = tool();
    ASSERT_NO_FATAL_FAILURE(placeAndType(0, QStringLiteral("Hello")));

    ASSERT_NO_FATAL_FAILURE(dragPdf(0, QPointF(72, 200), QPointF(272, 230)));

    const auto after = fields(0);
    ASSERT_EQ(after.size(), 2u) << "the second drag did not place a second field";
    int withText = 0;
    for (const auto& f : after) {
        EXPECT_EQ(f.type, FormFieldType::Text);
        if (f.value == "Hello") ++withText;
    }
    EXPECT_EQ(withText, 1) << "the text typed into the first field was not committed";
    EXPECT_EQ(tool(), armed) << "placing the second field replaced the FormTool";
    EXPECT_FALSE(tool()->isEditingField());
}

// Sibling route (phase-2 audit): leave the Form tool with an edit open. The
// outgoing tool commits that edit in deactivate(), so the Page it is bound to
// must still be alive when the next tool is installed. Another tool clicks the
// page first, so the canvas is already bound to it when the Form tool arrives
// and the Form tool's first press does not rebind it; the switch away is to
// the Ink tool, whose activation replaces MainWindow's own tool page.
TEST_F(FormSecondFieldAfterTyping, SwitchingToolsWithAnEditOpenCommitsTheEditAndDoesNotCrash) {
    ASSERT_NO_FATAL_FAILURE(open("test_blank.pdf", /*armForm=*/false));
    ASSERT_NO_FATAL_FAILURE(triggerAction("selectToolAction"));
    ASSERT_NO_FATAL_FAILURE(clickPdf(0, QPointF(300, 500)));
    ASSERT_NO_FATAL_FAILURE(armFormTool());
    ASSERT_NO_FATAL_FAILURE(placeAndType(0, QStringLiteral("Hello")));

    ASSERT_NO_FATAL_FAILURE(triggerAction("inkToolAction"));
    EXPECT_EQ(tool(), nullptr) << "the Ink tool did not replace the Form tool";

    const auto after = fields(0);
    ASSERT_EQ(after.size(), 1u) << "the field is gone";
    EXPECT_EQ(after[0].value, "Hello") << "the edit open when the tool changed was not committed";
}

// ═══════════════════════════════════════════════════════════════════════════
// Class level (DCA 0182): the page-changing hook contract, for ANY tool.
//
// AnnotationTool::onPageChangingImpl() is documented to run "BEFORE setPage()
// replaces page_, while the OLD page is still" valid. FormTool's crash was the
// canvas breaking that promise for every tool -- FormTool was merely the only
// one whose hook used the page. This probe tool reads page_->index() in the
// hook, so if the canvas ever frees the outgoing page first again, whichever
// tool is current, this fails: with M_PERTURB the freed Page reads back as
// poison (0xA5A5A5A5), not as the page it was.
// ═══════════════════════════════════════════════════════════════════════════

class PageHookProbeTool : public pdfe::annotations::AnnotationTool {
public:
    explicit PageHookProbeTool(std::vector<int>* leaving, std::vector<int>* entered)
        : leaving_(leaving), entered_(entered) {}
    pdfe::annotations::AnnotationType toolType() const override {
        return pdfe::annotations::AnnotationType::Unknown;
    }
    void onMousePress(QMouseEvent*, int, QPointF) override {}
    void onMouseMove(QMouseEvent*, int, QPointF) override {}
    void onMouseRelease(QMouseEvent*, int, QPointF) override {}

protected:
    void onPageChangingImpl() override {
        if (page_) leaving_->push_back(page_->index());
    }
    void onPageChangedImpl() override {
        if (page_) entered_->push_back(page_->index());
    }

private:
    std::vector<int>* leaving_;
    std::vector<int>* entered_;
};

TEST_F(FormSecondFieldAfterTyping, AnyToolSeesTheOutgoingPageIntactWhenAPressMovesItToAnotherPage) {
    ASSERT_NO_FATAL_FAILURE(open("test_3page.pdf", /*armForm=*/false));
    std::vector<int> leaving;
    std::vector<int> entered;
    canvas_->setCurrentTool(std::make_unique<PageHookProbeTool>(&leaving, &entered));
    settle();

    ASSERT_NO_FATAL_FAILURE(clickPdf(0, QPointF(300, 500)));
    canvas_->goToPage(1);
    settle();
    ASSERT_NO_FATAL_FAILURE(clickPdf(1, QPointF(300, 500)));
    canvas_->goToPage(2);
    settle();
    ASSERT_NO_FATAL_FAILURE(clickPdf(2, QPointF(300, 500)));

    // Each press on a new page binds the tool to it (entered), and every rebind
    // away from a page lets the hook read that page while it is still alive.
    EXPECT_EQ(entered, (std::vector<int>{0, 1, 2}))
        << "harness: the presses did not bind the tool to pages 1, 2 and 3 in turn";
    EXPECT_EQ(leaving, (std::vector<int>{0, 1}))
        << "the page-changing hook did not see the page being left intact (a freed Page reads as poison)";
}

}  // namespace
