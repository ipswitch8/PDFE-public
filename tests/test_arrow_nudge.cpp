// Arrow keys nudge the selected item; they never steal the caret or the scroll.
//
// Reported 2026-12-10 (bugs.txt): "the arrow keys should move a selected item
// (image, form element, etc.), while keeping cursor movement when inside a
// form field being edited".
//
// The rule (core/ArrowNudge.h): Arrow = 1 pt, Shift+Arrow = 10 pt, in page
// space with y growing down the page (Up moves an item towards the top).
//   - ImageTool: the selected image, committed through resizeRequested like a
//     body drag (ResizeImageCommand in the app), within the page clamp.
//   - SelectTool: the selected annotation(s), image stamps included, through
//     annotationMoved (ModifyAnnotationCommand in the app).
//   - FormTool: the selected, NOT-being-edited field, through
//     MoveFormFieldCommand / FormManager::setFieldRect.
// Every nudge is one undo step. While a form text field or a text span is
// being edited the arrows move the caret instead. With nothing selected the
// key is ignored, so PdfCanvas scrolls.

#include <gtest/gtest.h>

#include "annotations/AnnotationCommands.h"
#include "annotations/AnnotationData.h"
#include "annotations/AnnotationManager.h"
#include "annotations/AnnotationType.h"
#include "annotations/SelectTool.h"
#include "core/ArrowNudge.h"
#include "core/Document.h"
#include "core/MuPdfContext.h"
#include "core/Page.h"
#include "core/UndoManager.h"
#include "forms/FormCommands.h"
#include "forms/FormFieldData.h"
#include "forms/FormManager.h"
#include "forms/FormTool.h"
#include "forms/JavaScriptEngine.h"
#include "image/ImageCommands.h"
#include "image/ImageContentEditor.h"
#include "image/ImageData.h"
#include "image/ImageManager.h"
#include "image/ImageTool.h"
#include "rendering/TileCache.h"
#include "rendering/TileRenderer.h"
#include "textedit/TextEditTool.h"
#include "ui/PdfCanvas.h"

#include <QApplication>
#include <QCoreApplication>
#include <QKeyEvent>
#include <QImage>
#include <QMouseEvent>
#include <QTemporaryDir>

#include <cmath>
#include <filesystem>
#include <memory>
#include <optional>
#include <string>
#include <vector>

#ifndef TEST_FIXTURES_DIR
#define TEST_FIXTURES_DIR "."
#endif

using namespace pdfe::core;
using namespace pdfe::image;
using pdfe::annotations::AnnotationData;
using pdfe::annotations::AnnotationManager;
using pdfe::annotations::AnnotationType;
using pdfe::annotations::ModifyAnnotationCommand;
using pdfe::annotations::SelectTool;
using pdfe::commands::UndoManager;

namespace {

void ensureQApplication()
{
    if (!QApplication::instance()) {
        static int argc = 0;
        static char* argv[] = {nullptr};
        static QApplication app(argc, argv);
    }
}

std::filesystem::path fixture(const char* name)
{
    return std::filesystem::path(TEST_FIXTURES_DIR) / name;
}

QKeyEvent key(int k, Qt::KeyboardModifiers mods = Qt::NoModifier)
{
    return QKeyEvent(QEvent::KeyPress, k, mods);
}

struct Dir {
    int key;
    QPointF unit;  // page-space direction of one step
    const char* name;
};
const Dir kDirs[] = {{Qt::Key_Left, {-1, 0}, "Left"},
                     {Qt::Key_Right, {1, 0}, "Right"},
                     {Qt::Key_Up, {0, -1}, "Up"},
                     {Qt::Key_Down, {0, 1}, "Down"}};

}  // namespace

// ---------------------------------------------------------------------------
// The shared rule.
// ---------------------------------------------------------------------------
TEST(ArrowNudgeRule, StepsAndDirections)
{
    for (const Dir& d : kDirs) {
        QKeyEvent plain = key(d.key);
        QKeyEvent shift = key(d.key, Qt::ShiftModifier);
        EXPECT_EQ(arrowNudgeDelta(&plain), d.unit * 1.0) << d.name;
        EXPECT_EQ(arrowNudgeDelta(&shift), d.unit * 10.0) << d.name;
        for (Qt::KeyboardModifier m : {Qt::ControlModifier, Qt::AltModifier, Qt::MetaModifier}) {
            QKeyEvent other = key(d.key, m);
            EXPECT_TRUE(arrowNudgeDelta(&other).isNull()) << d.name << ": Ctrl/Alt/Meta is not a nudge";
        }
    }
    QKeyEvent a = key(Qt::Key_A);
    EXPECT_TRUE(arrowNudgeDelta(&a).isNull());
    EXPECT_TRUE(arrowNudgeDelta(nullptr).isNull());
}

// ---------------------------------------------------------------------------
// ImageTool.
// ---------------------------------------------------------------------------
class ImageArrowNudge : public ::testing::Test {
protected:
    void SetUp() override
    {
        ensureQApplication();
        context_ = std::make_shared<MuPdfContext>();
        manager_ = std::make_unique<ImageManager>(context_);
        editor_ = std::make_unique<ImageContentEditor>(context_);
        tool_ = std::make_unique<ImageTool>(manager_.get());
        doc_ = Document::open(context_, fixture("ghost_drag.pdf").string());
        ASSERT_NE(doc_, nullptr);
        page_ = doc_->page(0);
        tool_->setPage(page_.get(), doc_.get());
        QObject::connect(tool_.get(), &ImageTool::resizeRequested,
                         [this](const std::string& n, float w, float h, float x, float y, float a) {
                             ++emits_;
                             lastName_ = n;
                             last_ = QRectF(x, y, w, h);
                             lastAngle_ = a;
                         });
    }
    void TearDown() override
    {
        tool_->clearPage();
        page_.reset();
        doc_.reset();
    }
    bool press(int k, Qt::KeyboardModifiers mods = Qt::NoModifier)
    {
        QKeyEvent e = key(k, mods);
        e.setAccepted(true);  // Qt delivers key events already accepted
        tool_->keyPressEvent(&e);
        return e.isAccepted();
    }
    std::optional<PageImageInfo> onPage(const std::string& name)
    {
        for (const auto& i : manager_->enumerateImages(page_.get(), doc_.get()))
            if (i.xobjectName == name) return i;
        return std::nullopt;
    }

    std::shared_ptr<MuPdfContext> context_;
    std::unique_ptr<ImageManager> manager_;
    std::unique_ptr<ImageContentEditor> editor_;
    std::unique_ptr<ImageTool> tool_;
    std::unique_ptr<Document> doc_;
    std::unique_ptr<Page> page_;
    int emits_ = 0;
    std::string lastName_;
    QRectF last_;
    float lastAngle_ = 0.0f;
};

TEST_F(ImageArrowNudge, EachArrowMovesTheSelectionOneOrTenPointsAndCommitsIt)
{
    for (bool shift : {false, true}) {
        for (const Dir& d : kDirs) {
            ASSERT_TRUE(tool_->selectImage("ImRed"));
            const QRectF before = tool_->selectedImage().boundingBox;
            const int n0 = emits_;
            ASSERT_TRUE(press(d.key, shift ? Qt::ShiftModifier : Qt::NoModifier)) << d.name;
            const QPointF want = d.unit * (shift ? 10.0 : 1.0);
            const QRectF after = tool_->selectedImage().boundingBox;
            EXPECT_NEAR(after.x() - before.x(), want.x(), 1e-6) << d.name << " shift=" << shift;
            EXPECT_NEAR(after.y() - before.y(), want.y(), 1e-6) << d.name << " shift=" << shift;
            EXPECT_EQ(after.size(), before.size()) << "a nudge never resizes";
            ASSERT_EQ(emits_, n0 + 1) << d.name << ": the nudge was not committed";
            EXPECT_EQ(lastName_, "ImRed");
            EXPECT_NEAR(last_.x(), after.x(), 1e-4);
            EXPECT_NEAR(last_.y(), after.y(), 1e-4);
            EXPECT_NEAR(last_.width(), before.width(), 1e-4);
            EXPECT_NEAR(last_.height(), before.height(), 1e-4);
            tool_->deselect();
        }
    }
}

TEST_F(ImageArrowNudge, NothingSelectedLeavesTheArrowToTheCanvas)
{
    tool_->deselect();
    for (const Dir& d : kDirs) {
        EXPECT_FALSE(press(d.key)) << d.name << ": an arrow with nothing selected was consumed";
    }
    EXPECT_EQ(emits_, 0);
}

TEST_F(ImageArrowNudge, ARotatedImageKeepsItsRotation)
{
    ASSERT_TRUE(tool_->selectImage("ImTilt"));
    const PageImageInfo info = tool_->selectedImage();
    ASSERT_GT(std::abs(info.rotationRadians), 0.1f) << "premise: ImTilt is rotated";
    ASSERT_TRUE(press(Qt::Key_Right, Qt::ShiftModifier));
    EXPECT_NEAR(lastAngle_, visualClockwiseDegrees(info), 1e-3) << "a nudge must not un-rotate the image";
    EXPECT_NEAR(tool_->selectedImage().boundingBox.x() - info.boundingBox.x(), 10.0, 1e-6);
}

TEST_F(ImageArrowNudge, ThePageClampStopsTheCentreOnTheEdge)
{
    // An image whose centre is 0.5 pt inside the left page edge: Shift+Left
    // (10 pt) can only take it 0.5 pt, onto the edge.
    ASSERT_TRUE(tool_->selectImage("ImRed"));
    PageImageInfo info = tool_->selectedImage();
    info.boundingBox.moveCenter(QPointF(0.5, 300.0));
    info.placementBox = info.boundingBox;
    tool_->setImagesForTest({info}, 0);
    ASSERT_TRUE(press(Qt::Key_Left, Qt::ShiftModifier));
    EXPECT_NEAR(tool_->selectedImage().boundingBox.center().x(), 0.0, 1e-6);
    ASSERT_EQ(emits_, 1);
    // At the limit: consumed (no scroll instead), but nothing more to commit.
    EXPECT_TRUE(press(Qt::Key_Left));
    EXPECT_EQ(emits_, 1) << "a nudge that cannot move committed a no-op";
}

TEST_F(ImageArrowNudge, ANudgeCommittedByTheImageCommandIsUndoableAndRedoable)
{
    // Commit exactly as MainWindow does: a ResizeImageCommand on the undo stack.
    UndoManager undo;
    QObject::disconnect(tool_.get(), &ImageTool::resizeRequested, nullptr, nullptr);
    QObject::connect(tool_.get(), &ImageTool::resizeRequested,
                     [&](const std::string& n, float w, float h, float x, float y, float a) {
                         undo.execute(std::make_unique<ResizeImageCommand>(
                             manager_.get(), editor_.get(), page_.get(), doc_.get(), n, w, h, x, y, a, 0));
                     });
    const auto start = onPage("ImRed");
    ASSERT_TRUE(start.has_value());
    ASSERT_TRUE(tool_->selectImage("ImRed"));
    ASSERT_TRUE(press(Qt::Key_Down, Qt::ShiftModifier));
    auto moved = onPage("ImRed");
    ASSERT_TRUE(moved.has_value());
    EXPECT_NEAR(moved->boundingBox.y() - start->boundingBox.y(), 10.0, 0.05) << "the page did not move";
    EXPECT_NEAR(moved->boundingBox.x(), start->boundingBox.x(), 0.05);
    ASSERT_TRUE(undo.canUndo());
    undo.undo();
    auto undone = onPage("ImRed");
    ASSERT_TRUE(undone.has_value());
    EXPECT_NEAR(undone->boundingBox.y(), start->boundingBox.y(), 0.05) << "undo did not put it back";
    undo.redo();
    auto redone = onPage("ImRed");
    ASSERT_TRUE(redone.has_value());
    EXPECT_NEAR(redone->boundingBox.y(), moved->boundingBox.y(), 0.05) << "redo did not move it again";
}

// ---------------------------------------------------------------------------
// SelectTool (annotations, image stamps included).
// ---------------------------------------------------------------------------
class AnnotationArrowNudge : public ::testing::Test {
protected:
    void SetUp() override
    {
        ensureQApplication();
        context_ = std::make_shared<MuPdfContext>();
        doc_ = Document::open(context_, fixture("ghost_drag.pdf").string());
        ASSERT_NE(doc_, nullptr);
        page_ = doc_->page(0);
        manager_ = std::make_unique<AnnotationManager>(context_);
        tool_ = std::make_unique<SelectTool>(manager_.get());
        tool_->setPage(page_.get());
        // Wired as MainWindow wires it: a ModifyAnnotationCommand per move.
        tool_->annotationMoved = [this](int, int idx, QRectF oldRect, QRectF newRect) {
            ++moves_;
            AnnotationData oldData = manager_->getAnnotation(page_.get(), idx);
            AnnotationData newData = oldData;
            oldData.rect = oldRect;
            newData.rect = newRect;
            undo_.execute(std::make_unique<ModifyAnnotationCommand>(
                manager_.get(), page_.get(), idx, ModifyAnnotationCommand::Property::Rect, oldData, newData));
        };
    }
    void TearDown() override
    {
        tool_.reset();
        manager_.reset();
        page_.reset();
        doc_.reset();
    }
    int create(AnnotationType t, QRectF r)
    {
        const auto d = manager_->createAnnotation(page_.get(), t, r);
        EXPECT_GE(d.annotIndex, 0);
        return d.annotIndex;
    }
    QRectF rectOf(int idx) { return manager_->getAnnotation(page_.get(), idx).rect; }
    bool press(int k, Qt::KeyboardModifiers mods = Qt::NoModifier)
    {
        QKeyEvent e = key(k, mods);
        e.setAccepted(true);
        tool_->onKeyPress(&e);
        return e.isAccepted();
    }

    std::shared_ptr<MuPdfContext> context_;
    std::unique_ptr<Document> doc_;
    std::unique_ptr<Page> page_;
    std::unique_ptr<AnnotationManager> manager_;
    std::unique_ptr<SelectTool> tool_;
    UndoManager undo_;
    int moves_ = 0;
};

TEST_F(AnnotationArrowNudge, EachArrowMovesTheSelectedAnnotationAndEachStepUndoes)
{
    for (AnnotationType type : {AnnotationType::Square, AnnotationType::Stamp}) {
        const int idx = create(type, QRectF(100, 120, 80, 40));
        tool_->selectByIndex(0, idx);
        for (bool shift : {false, true}) {
            for (const Dir& d : kDirs) {
                const QRectF before = rectOf(idx);
                ASSERT_TRUE(press(d.key, shift ? Qt::ShiftModifier : Qt::NoModifier)) << d.name;
                const QPointF want = d.unit * (shift ? 10.0 : 1.0);
                const QRectF after = rectOf(idx);
                EXPECT_NEAR(after.x() - before.x(), want.x(), 0.01) << d.name << " type " << int(type);
                EXPECT_NEAR(after.y() - before.y(), want.y(), 0.01) << d.name << " type " << int(type);
                EXPECT_NEAR(after.width(), before.width(), 0.01);
                undo_.undo();
                EXPECT_NEAR(rectOf(idx).x(), before.x(), 0.01) << d.name << ": undo";
                EXPECT_NEAR(rectOf(idx).y(), before.y(), 0.01) << d.name << ": undo";
                undo_.redo();
                EXPECT_NEAR(rectOf(idx).x(), after.x(), 0.01) << d.name << ": redo";
                EXPECT_NEAR(rectOf(idx).y(), after.y(), 0.01) << d.name << ": redo";
            }
        }
    }
}

TEST_F(AnnotationArrowNudge, AMultiSelectionMovesTogether)
{
    const int a = create(AnnotationType::Square, QRectF(100, 120, 40, 40));
    const int b = create(AnnotationType::Circle, QRectF(200, 120, 40, 40));
    // Rubber-band both, as a user would: press on empty page, drag, release.
    auto mouse = [&](QEvent::Type t, QPointF p) {
        QMouseEvent e(t, p, p, Qt::LeftButton, t == QEvent::MouseButtonRelease ? Qt::NoButton : Qt::LeftButton,
                      Qt::NoModifier);
        if (t == QEvent::MouseButtonPress) tool_->onMousePress(&e, 0, p);
        else if (t == QEvent::MouseMove) tool_->onMouseMove(&e, 0, p);
        else tool_->onMouseRelease(&e, 0, p);
    };
    mouse(QEvent::MouseButtonPress, QPointF(60, 60));
    mouse(QEvent::MouseMove, QPointF(300, 220));
    mouse(QEvent::MouseButtonRelease, QPointF(300, 220));
    ASSERT_EQ(tool_->selectedAnnotIndices().size(), 2u) << "premise: both annotations rubber-banded";
    const QRectF ra = rectOf(a), rb = rectOf(b);
    ASSERT_TRUE(press(Qt::Key_Right, Qt::ShiftModifier));
    EXPECT_NEAR(rectOf(a).x() - ra.x(), 10.0, 0.01);
    EXPECT_NEAR(rectOf(b).x() - rb.x(), 10.0, 0.01);
}

TEST_F(AnnotationArrowNudge, NothingSelectedLeavesTheArrowToTheCanvas)
{
    create(AnnotationType::Square, QRectF(100, 120, 80, 40));
    // Nothing selected: a fresh tool has no selection.
    ASSERT_FALSE(tool_->wantsDeleteKey()) << "premise: nothing selected";
    for (const Dir& d : kDirs) {
        EXPECT_FALSE(press(d.key)) << d.name;
    }
    EXPECT_EQ(moves_, 0);
}

// ---------------------------------------------------------------------------
// FormTool, FormManager::setFieldRect and MoveFormFieldCommand.
// ---------------------------------------------------------------------------
class FormArrowNudge : public ::testing::Test {
protected:
    void SetUp() override
    {
        ensureQApplication();
        context_ = std::make_shared<MuPdfContext>();
        doc_ = Document::open(context_, fixture("test_form.pdf"));
        ASSERT_NE(doc_, nullptr);
        manager_ = std::make_unique<pdfe::forms::FormManager>(context_);
        js_ = std::make_unique<pdfe::forms::JavaScriptEngine>(context_);
        tool_ = std::make_unique<pdfe::forms::FormTool>(manager_.get(), js_.get(), &undo_);
        page_ = doc_->page(0);
        tool_->activate();
        tool_->setPage(page_.get());
        for (const auto& f : manager_->getFormFields(page_.get())) {
            if (f.type == pdfe::forms::FormFieldType::Text && !f.isReadOnly) {
                text_ = f.widgetIndex;
                break;
            }
        }
        ASSERT_GE(text_, 0) << "test_form.pdf must contain an editable text field";
    }
    void TearDown() override
    {
        tool_.reset();
        page_.reset();
        doc_.reset();
    }
    QRectF rectOf(int idx) { return manager_->getFormField(page_.get(), idx).rect; }
    bool press(int k, Qt::KeyboardModifiers mods = Qt::NoModifier, const QString& text = {})
    {
        QKeyEvent e(QEvent::KeyPress, k, mods, text);
        e.setAccepted(true);
        tool_->onKeyPress(&e);
        return e.isAccepted();
    }
    /// Click the text field (starts an edit), type, then Escape: the field is
    /// selected and NOT being edited -- the state a nudge acts in.
    void selectWithoutEditing()
    {
        clickField();
        ASSERT_TRUE(tool_->isEditingField()) << "premise: a click starts the edit";
        QKeyEvent esc(QEvent::KeyPress, Qt::Key_Escape, Qt::NoModifier);
        tool_->onKeyPress(&esc);
        ASSERT_FALSE(tool_->isEditingField());
        ASSERT_EQ(tool_->selectedFieldIndex(), text_) << "premise: Escape keeps the selection";
    }
    void clickField()
    {
        const QPointF c = rectOf(text_).center();
        QMouseEvent m(QEvent::MouseButtonPress, QPointF(0, 0), Qt::LeftButton, Qt::LeftButton, Qt::NoModifier);
        tool_->onMousePress(&m, 0, c);
    }

    std::shared_ptr<MuPdfContext> context_;
    std::unique_ptr<Document> doc_;
    std::unique_ptr<Page> page_;
    std::unique_ptr<pdfe::forms::FormManager> manager_;
    std::unique_ptr<pdfe::forms::JavaScriptEngine> js_;
    UndoManager undo_;
    std::unique_ptr<pdfe::forms::FormTool> tool_;
    int text_ = -1;
};

TEST_F(FormArrowNudge, SetFieldRectWritesTheWidgetRectAndRejectsBadInput)
{
    const QRectF r = rectOf(text_);
    ASSERT_TRUE(manager_->setFieldRect(page_.get(), text_, r.translated(7, -3)));
    EXPECT_NEAR(rectOf(text_).x(), r.x() + 7, 0.01);
    EXPECT_NEAR(rectOf(text_).y(), r.y() - 3, 0.01);
    EXPECT_NEAR(rectOf(text_).width(), r.width(), 0.01);
    EXPECT_FALSE(manager_->setFieldRect(page_.get(), 9999, r)) << "bad index";
    EXPECT_FALSE(manager_->setFieldRect(nullptr, text_, r));
    EXPECT_FALSE(manager_->setFieldRect(page_.get(), text_, QRectF()));
    EXPECT_FALSE(manager_->setFieldRect(page_.get(), text_, QRectF(qQNaN(), 0, 10, 10)));
}

TEST_F(FormArrowNudge, EachArrowMovesTheSelectedFieldWithUndoAndRedo)
{
    selectWithoutEditing();
    for (bool shift : {false, true}) {
        for (const Dir& d : kDirs) {
            const QRectF before = rectOf(text_);
            ASSERT_TRUE(press(d.key, shift ? Qt::ShiftModifier : Qt::NoModifier)) << d.name;
            const QPointF want = d.unit * (shift ? 10.0 : 1.0);
            const QRectF after = rectOf(text_);
            EXPECT_NEAR(after.x() - before.x(), want.x(), 0.01) << d.name << " shift=" << shift;
            EXPECT_NEAR(after.y() - before.y(), want.y(), 0.01) << d.name << " shift=" << shift;
            EXPECT_NEAR(after.width(), before.width(), 0.01);
            EXPECT_NEAR(after.height(), before.height(), 0.01);
            ASSERT_TRUE(undo_.canUndo());
            undo_.undo();
            EXPECT_NEAR(rectOf(text_).x(), before.x(), 0.01) << d.name << ": undo";
            EXPECT_NEAR(rectOf(text_).y(), before.y(), 0.01) << d.name << ": undo";
            undo_.redo();
            EXPECT_NEAR(rectOf(text_).x(), after.x(), 0.01) << d.name << ": redo";
            EXPECT_NEAR(rectOf(text_).y(), after.y(), 0.01) << d.name << ": redo";
        }
    }
}

TEST_F(FormArrowNudge, TheHostCallbackGetsTheMoveWhenWired)
{
    // MainWindow wires moveSelectedField (parks the Page); the tool must hand
    // it the move and not ALSO execute its own command.
    int calls = 0;
    QRectF gotOld, gotNew;
    tool_->moveSelectedField = [&](int, int w, QRectF o, QRectF n) {
        ++calls;
        gotOld = o;
        gotNew = n;
        undo_.execute(std::make_unique<pdfe::forms::MoveFormFieldCommand>(manager_.get(), page_.get(), w, o, n));
        return true;
    };
    selectWithoutEditing();
    const QRectF before = rectOf(text_);
    ASSERT_TRUE(press(Qt::Key_Up, Qt::ShiftModifier));
    EXPECT_EQ(calls, 1);
    EXPECT_EQ(gotOld, before);
    EXPECT_NEAR(gotNew.y(), before.y() - 10.0, 1e-9);
    EXPECT_NEAR(rectOf(text_).y(), before.y() - 10.0, 0.01) << "moved exactly once";
}

TEST_F(FormArrowNudge, WhileEditingArrowsMoveTheCaretNotTheField)
{
    clickField();
    ASSERT_TRUE(tool_->isEditingField());
    for (QChar c : QStringLiteral("abc")) {
        press(Qt::Key_A, Qt::NoModifier, QString(c));
    }
    const QRectF before = rectOf(text_);
    const int caret = tool_->cursorPositionForTesting();
    ASSERT_GT(caret, 0) << "premise: the caret is after the typed text";
    press(Qt::Key_Left);
    EXPECT_EQ(tool_->cursorPositionForTesting(), caret - 1) << "Left must move the caret";
    press(Qt::Key_Right);
    EXPECT_EQ(tool_->cursorPositionForTesting(), caret) << "Right must move the caret back";
    for (const Dir& d : kDirs) {
        press(d.key);
        press(d.key, Qt::ShiftModifier);
    }
    EXPECT_EQ(rectOf(text_), before) << "an arrow moved the field being edited";
    EXPECT_TRUE(tool_->isEditingField()) << "an arrow ended the edit";
    EXPECT_FALSE(undo_.canUndo()) << "an arrow pushed a command while editing";
}

TEST_F(FormArrowNudge, NothingSelectedLeavesTheArrowToTheCanvas)
{
    ASSERT_LT(tool_->selectedFieldIndex(), 0);
    for (const Dir& d : kDirs) {
        EXPECT_FALSE(press(d.key)) << d.name << ": consumed with nothing selected";
    }
    EXPECT_FALSE(undo_.canUndo());
}

// ---------------------------------------------------------------------------
// PdfCanvas: arrows with nothing selected still scroll; a text span being
// edited keeps every arrow away from the nudge handlers.
// ---------------------------------------------------------------------------
class CanvasArrowNudge : public ::testing::Test {
protected:
    void SetUp() override
    {
        ensureQApplication();
        ctx_ = std::make_shared<MuPdfContext>();
        doc_ = Document::open(ctx_, fixture("test_3page.pdf"));
        ASSERT_NE(doc_, nullptr);
        cache_ = std::make_unique<pdfe::rendering::TileCache>(8 * 1024 * 1024);
        renderer_ = std::make_unique<pdfe::rendering::TileRenderer>(doc_.get());
        canvas_ = std::make_unique<pdfe::ui::PdfCanvas>();
        canvas_->resize(800, 600);
        canvas_->setDocument(doc_.get(), cache_.get(), renderer_.get());
        canvas_->setZoom(3.0f);  // taller and wider than the viewport: room to scroll
        QCoreApplication::processEvents();
        manager_ = std::make_unique<AnnotationManager>(ctx_);
        auto tool = std::make_unique<SelectTool>(manager_.get());
        select_ = tool.get();
        select_->annotationMoved = [this](int, int, QRectF, QRectF) { ++moves_; };
        canvas_->setCurrentTool(std::move(tool));
        page_ = doc_->page(0);
        select_->setPage(page_.get());
    }
    void TearDown() override
    {
        canvas_.reset();
        page_.reset();
        renderer_.reset();
        cache_.reset();
        doc_.reset();
    }
    void send(int k)
    {
        QKeyEvent e(QEvent::KeyPress, k, Qt::NoModifier);
        QCoreApplication::sendEvent(canvas_.get(), &e);
    }

    std::shared_ptr<MuPdfContext> ctx_;
    std::unique_ptr<Document> doc_;
    std::unique_ptr<pdfe::rendering::TileCache> cache_;
    std::unique_ptr<pdfe::rendering::TileRenderer> renderer_;
    std::unique_ptr<pdfe::ui::PdfCanvas> canvas_;
    std::unique_ptr<AnnotationManager> manager_;
    std::unique_ptr<Page> page_;
    SelectTool* select_ = nullptr;
    int moves_ = 0;
};

TEST_F(CanvasArrowNudge, NothingSelectedArrowsScrollTheCanvas)
{
    const int y0 = canvas_->scrollOffsetY();
    send(Qt::Key_Down);
    EXPECT_GT(canvas_->scrollOffsetY(), y0) << "Down did not scroll with nothing selected";
    const int x0 = canvas_->scrollOffsetX();
    send(Qt::Key_Right);
    EXPECT_GT(canvas_->scrollOffsetX(), x0) << "Right did not scroll with nothing selected";
    EXPECT_EQ(moves_, 0);
}

TEST_F(CanvasArrowNudge, ASelectedAnnotationIsNudgedInsteadOfScrolling)
{
    const int idx = manager_->createAnnotation(page_.get(), AnnotationType::Square, QRectF(100, 120, 80, 40)).annotIndex;
    select_->selectByIndex(0, idx);
    const int y0 = canvas_->scrollOffsetY();
    send(Qt::Key_Down);
    EXPECT_EQ(moves_, 1) << "the selected annotation was not nudged";
    EXPECT_EQ(canvas_->scrollOffsetY(), y0) << "the canvas scrolled as well";
}

TEST_F(CanvasArrowNudge, WhileATextSpanIsEditedArrowsNeverNudgeTheSelectedImage)
{
    // The image tool is the one nudger that coexists with the text-edit tool
    // (an annotation / form tool is cleared when the text-edit tool is
    // installed). Put an image on the text page, select it, start editing a
    // span, and press every arrow: none may move the image.
    QTemporaryDir tmp;
    ASSERT_TRUE(tmp.isValid());
    QImage px(8, 8, QImage::Format_RGB32);
    px.fill(Qt::green);
    const std::string png = tmp.filePath("g.png").toStdString();
    ASSERT_TRUE(px.save(QString::fromStdString(png)));
    ImageManager images(ctx_);
    InsertImageOptions o;
    o.filePath = png;
    o.targetRect = QRectF(300, 400, 60, 60);
    o.maintainAspectRatio = false;
    auto ins = images.insertImage(page_.get(), doc_.get(), o);
    ASSERT_TRUE(ins.success) << ins.errorMessage;
    ImageTool imageTool(&images);
    imageTool.setPage(page_.get(), doc_.get());
    ASSERT_TRUE(imageTool.selectImage(ins.imageInfo.xobjectName));
    int imageNudges = 0;
    QObject::connect(&imageTool, &ImageTool::resizeRequested,
                     [&](const std::string&, float, float, float, float, float) { ++imageNudges; });
    canvas_->setImageTool(&imageTool);

    // Premise: with no span being edited, an arrow DOES nudge the image here
    // (so a zero below means the guard held, not that the key never arrived).
    send(Qt::Key_Down);
    ASSERT_EQ(imageNudges, 1) << "premise: the canvas routes an arrow to the selected image";

    auto te = std::make_unique<pdfe::textedit::TextEditTool>(doc_.get(), ctx_);
    canvas_->setTextEditTool(std::move(te));
    auto* tool = canvas_->textEditTool();
    ASSERT_NE(tool, nullptr);
    tool->setPage(0);
    ASSERT_GT(tool->spanCountForTesting(), 0) << "premise: fixture page 0 has an editable span";
    ASSERT_TRUE(tool->selectSpanForTesting(0));
    ASSERT_TRUE(tool->isEditing()) << "premise: a span is being edited";
    ASSERT_TRUE(imageTool.hasSelection()) << "premise: the image is still selected";
    for (int k : {Qt::Key_Up, Qt::Key_Down, Qt::Key_Left, Qt::Key_Right}) {
        send(k);
    }
    EXPECT_EQ(imageNudges, 1) << "an arrow nudged the selected image while a text span was edited";
    canvas_->clearImageTool();
}

// The drift the nudge exposed: getAnnotation() reports the BOUNDS (stroke
// included) and setRect() used to write them back as MuPDF's inner rect, so
// each move grew a bordered shape by its stroke. Ten moves must leave the
// size exactly as it was, and a requested rect must read back as itself.
TEST_F(AnnotationArrowNudge, SetRectRoundTripsTheReportedBoundsWithoutDrift)
{
    for (AnnotationType type : {AnnotationType::Square, AnnotationType::Circle, AnnotationType::Stamp}) {
        const int idx = create(type, QRectF(100, 120, 80, 40));
        const QRectF start = rectOf(idx);
        for (int i = 0; i < 10; ++i) {
            manager_->setRect(page_.get(), idx, rectOf(idx).translated(1.0, 0.0));
        }
        const QRectF end = rectOf(idx);
        EXPECT_NEAR(end.width(), start.width(), 0.01) << "type " << int(type) << " grew while moving";
        EXPECT_NEAR(end.height(), start.height(), 0.01) << "type " << int(type);
        EXPECT_NEAR(end.x() - start.x(), 10.0, 0.01) << "type " << int(type);
        // A stamp's appearance re-fits its rect to the stamp's own aspect
        // (MuPDF), so an arbitrary rect reads back only for free shapes.
        if (type == AnnotationType::Stamp) continue;
        const QRectF asked(150, 300, 90, 50);
        manager_->setRect(page_.get(), idx, asked);
        EXPECT_NEAR(rectOf(idx).x(), asked.x(), 0.01) << "type " << int(type);
        EXPECT_NEAR(rectOf(idx).width(), asked.width(), 0.01) << "type " << int(type);
        EXPECT_NEAR(rectOf(idx).height(), asked.height(), 0.01) << "type " << int(type);
    }
}
