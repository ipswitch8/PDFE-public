// A corner resize keeps the image's width:height; Shift frees it.
//
// Reported 2026-12-10 (bugs.txt): "when resizing using a corner handle the
// height vs width ratio should be locked to prevent distortion". Corners used
// to move freely (each axis by its own share of the drag), so any diagonal
// that was not exactly the image's own distorted it.
//
// resizeRectForHandle(..., keepAspect = true) projects the drag, in the
// image's own frame, onto the rect's diagonal and scales both sides by that
// one factor, floored at 10 pt per side; the opposite corner stays put on the
// page (GitHub #433 frame handling). keepAspect = false is the free corner,
// which ImageTool uses while Shift is held. Edge handles are unchanged.

#include <gtest/gtest.h>

#include "core/Document.h"
#include "core/MuPdfContext.h"
#include "core/Page.h"
#include "image/ImageData.h"
#include "image/ImageManager.h"
#include "image/ImageTool.h"

#include <QApplication>
#include <QMouseEvent>

#include <cmath>
#include <filesystem>
#include <memory>
#include <string>
#include <vector>

#ifndef TEST_FIXTURES_DIR
#define TEST_FIXTURES_DIR "."
#endif

using namespace pdfe::core;
using namespace pdfe::image;

namespace {

// Ratios are computed from doubles; 1e-9 is far below anything visible and
// far above double rounding for page-sized rects.
constexpr double kRatioTol = 1e-9;
// Where a rotated corner lands on the page goes through the float rotation
// ImageTool uses (rotateAbout), so it is compared to 1e-4 pt.
constexpr double kPageTol = 1e-4;

const HandlePosition kCorners[] = {HandlePosition::TopLeft, HandlePosition::TopRight,
                                   HandlePosition::BottomLeft, HandlePosition::BottomRight};

const char* name(HandlePosition h)
{
    switch (h) {
    case HandlePosition::TopLeft: return "TopLeft";
    case HandlePosition::TopRight: return "TopRight";
    case HandlePosition::BottomLeft: return "BottomLeft";
    case HandlePosition::BottomRight: return "BottomRight";
    case HandlePosition::TopCenter: return "TopCenter";
    case HandlePosition::BottomCenter: return "BottomCenter";
    case HandlePosition::MiddleLeft: return "MiddleLeft";
    case HandlePosition::MiddleRight: return "MiddleRight";
    default: return "?";
    }
}

/// The corner opposite @p h, in the rect's own (upright) frame.
QPointF oppositeLocal(HandlePosition h, const QRectF& r)
{
    switch (h) {
    case HandlePosition::TopLeft: return r.bottomRight();
    case HandlePosition::TopRight: return r.bottomLeft();
    case HandlePosition::BottomLeft: return r.topRight();
    default: return r.topLeft();
    }
}

/// Where local point @p p of upright rect @p r appears on the page when the
/// rect is turned by -rotationRadians about its centre (PageImageInfo
/// convention; the same inverse ImageTool's hit-test applies).
QPointF onPage(const QRectF& r, QPointF p, float rotationRadians)
{
    const QPointF c = r.center();
    const double a = -rotationRadians;
    const QPointF d = p - c;
    return c + QPointF(d.x() * std::cos(a) - d.y() * std::sin(a), d.x() * std::sin(a) + d.y() * std::cos(a));
}

void ensureQApplication()
{
    if (!QApplication::instance()) {
        static int argc = 0;
        static char* argv[] = {nullptr};
        static QApplication app(argc, argv);
    }
}

const QRectF kOrig(200.0, 300.0, 160.0, 90.0);  // 16:9, not square
const std::vector<QPointF> kDrags = {QPointF(37, 5),    QPointF(-12, 48), QPointF(80, -30),
                                    QPointF(-55, -70), QPointF(3, 120),  QPointF(-140, 2)};

}  // namespace

TEST(ImageCornerAspect, EveryCornerKeepsTheRatioForArbitraryDrags)
{
    const double want = kOrig.width() / kOrig.height();
    for (HandlePosition h : kCorners) {
        for (QPointF d : kDrags) {
            const QRectF r = resizeRectForHandle(h, kOrig, d, 0.0f);
            EXPECT_NEAR(r.width() / r.height(), want, kRatioTol) << name(h) << " drag " << d.x() << "," << d.y();
            EXPECT_GT(r.width(), 0.0);
            const QPointF anchor = oppositeLocal(h, kOrig);
            EXPECT_NEAR(oppositeLocal(h, r).x(), anchor.x(), 1e-9) << name(h) << ": the opposite corner stays";
            EXPECT_NEAR(oppositeLocal(h, r).y(), anchor.y(), 1e-9) << name(h);
        }
    }
}

// The drag along the diagonal moves the corner with the pointer: a drag that
// is already the image's own diagonal gives exactly the free result.
TEST(ImageCornerAspect, ADragAlongTheDiagonalFollowsThePointerExactly)
{
    const QRectF r = resizeRectForHandle(HandlePosition::BottomRight, kOrig, QPointF(32, 18), 0.0f);
    EXPECT_NEAR(r.width(), 192.0, 1e-9);
    EXPECT_NEAR(r.height(), 108.0, 1e-9);
    const QRectF g = resizeRectForHandle(HandlePosition::TopLeft, kOrig, QPointF(32, 18), 0.0f);
    EXPECT_NEAR(g.width(), 128.0, 1e-9) << "TopLeft dragged inward along the diagonal shrinks";
    EXPECT_NEAR(g.height(), 72.0, 1e-9);
}

TEST(ImageCornerAspect, ShiftCornerIsFreeAndGivesADifferentRatioForTheSameDrag)
{
    const double want = kOrig.width() / kOrig.height();
    for (HandlePosition h : kCorners) {
        const QPointF d(37, 48);
        const QRectF locked = resizeRectForHandle(h, kOrig, d, 0.0f, /*keepAspect=*/true);
        const QRectF free = resizeRectForHandle(h, kOrig, d, 0.0f, /*keepAspect=*/false);
        EXPECT_NEAR(locked.width() / locked.height(), want, kRatioTol) << name(h);
        EXPECT_GT(std::abs(free.width() / free.height() - want), 0.05) << name(h) << ": free must distort";
        // The free corner is the pointer: each axis moved by its own share.
        const double sx = (h == HandlePosition::TopRight || h == HandlePosition::BottomRight) ? 1 : -1;
        const double sy = (h == HandlePosition::BottomLeft || h == HandlePosition::BottomRight) ? 1 : -1;
        EXPECT_NEAR(free.width(), kOrig.width() + sx * d.x(), 1e-9) << name(h);
        EXPECT_NEAR(free.height(), kOrig.height() + sy * d.y(), 1e-9) << name(h);
    }
}

TEST(ImageCornerAspect, EdgeHandlesStillChangeOneDimensionOnly)
{
    const QPointF d(37, 48);
    for (bool keep : {true, false}) {
        QRectF r = resizeRectForHandle(HandlePosition::MiddleRight, kOrig, d, 0.0f, keep);
        EXPECT_NEAR(r.width(), kOrig.width() + 37, 1e-9);
        EXPECT_NEAR(r.height(), kOrig.height(), 1e-9);
        r = resizeRectForHandle(HandlePosition::MiddleLeft, kOrig, d, 0.0f, keep);
        EXPECT_NEAR(r.width(), kOrig.width() - 37, 1e-9);
        EXPECT_NEAR(r.height(), kOrig.height(), 1e-9);
        r = resizeRectForHandle(HandlePosition::BottomCenter, kOrig, d, 0.0f, keep);
        EXPECT_NEAR(r.height(), kOrig.height() + 48, 1e-9);
        EXPECT_NEAR(r.width(), kOrig.width(), 1e-9);
        r = resizeRectForHandle(HandlePosition::TopCenter, kOrig, d, 0.0f, keep);
        EXPECT_NEAR(r.height(), kOrig.height() - 48, 1e-9);
        EXPECT_NEAR(r.width(), kOrig.width(), 1e-9);
    }
}

// GitHub #433: on a rotated image the handles belong to the image's own frame.
// The ratio is kept in that frame, and the opposite corner stays where it is
// on the page.
TEST(ImageCornerAspect, RotatedImageKeepsTheRatioInItsOwnFrameAndItsAnchorOnThePage)
{
    const double want = kOrig.width() / kOrig.height();
    for (float rot : {0.6f, -1.1f, 2.5f}) {
        for (HandlePosition h : kCorners) {
            for (QPointF d : kDrags) {
                const QRectF r = resizeRectForHandle(h, kOrig, d, rot);
                EXPECT_NEAR(r.width() / r.height(), want, kRatioTol) << name(h) << " rot " << rot;
                const QPointF before = onPage(kOrig, oppositeLocal(h, kOrig), rot);
                const QPointF after = onPage(r, oppositeLocal(h, r), rot);
                EXPECT_NEAR(after.x(), before.x(), kPageTol) << name(h) << " rot " << rot;
                EXPECT_NEAR(after.y(), before.y(), kPageTol) << name(h) << " rot " << rot;
            }
        }
    }
}

// Dragged far inward, the corner stops at the 10 pt floor: the SHORT side is
// 10 pt and the long side keeps the ratio. Never inverted, never distorted.
TEST(ImageCornerAspect, TheTenPointFloorKeepsTheRatioAndNeverInverts)
{
    const double want = kOrig.width() / kOrig.height();
    const QPointF inward[] = {QPointF(500, 500), QPointF(-500, 500), QPointF(500, -500), QPointF(-500, -500)};
    int i = 0;
    for (HandlePosition h : {HandlePosition::BottomRight, HandlePosition::BottomLeft, HandlePosition::TopRight,
                             HandlePosition::TopLeft}) {
        const QPointF d = -inward[i++];  // towards the opposite corner and past it
        for (float rot : {0.0f, 0.8f}) {
            const QRectF r = resizeRectForHandle(h, kOrig, d, rot);
            EXPECT_NEAR(r.height(), 10.0, 1e-9) << name(h) << ": the short side sits on the floor";
            EXPECT_NEAR(r.width() / r.height(), want, kRatioTol) << name(h);
            EXPECT_GT(r.width(), 0.0);
            const QPointF before = onPage(kOrig, oppositeLocal(h, kOrig), rot);
            const QPointF after = onPage(r, oppositeLocal(h, r), rot);
            EXPECT_NEAR(after.x(), before.x(), kPageTol) << name(h) << ": not inverted past its anchor";
            EXPECT_NEAR(after.y(), before.y(), kPageTol) << name(h);
        }
    }
}

// The page clamp (centre stays on the page) holds a locked corner at the
// limit with its ratio, upright and rotated.
TEST(ImageCornerAspect, PageClampKeepsTheRatio)
{
    const QRectF page(0.0, 0.0, 612.0, 792.0);
    const QRectF orig(420.0, 650.0, 160.0, 90.0);
    const double want = orig.width() / orig.height();
    for (float rot : {0.0f, 0.5f}) {
        for (HandlePosition h : kCorners) {
            for (QPointF d : {QPointF(3000, 2000), QPointF(-3000, 2500), QPointF(2500, -3000)}) {
                const QRectF r = clampResizedRectToPage(h, orig, d, rot, page);
                EXPECT_NEAR(r.width() / r.height(), want, kRatioTol) << name(h) << " rot " << rot;
                EXPECT_GE(r.center().x(), page.left() - 1e-3);
                EXPECT_LE(r.center().x(), page.right() + 1e-3);
                EXPECT_GE(r.center().y(), page.top() - 1e-3);
                EXPECT_LE(r.center().y(), page.bottom() + 1e-3);
            }
        }
    }
    // A drag whose locked result is already on the page is not touched.
    const QRectF inside = clampResizedRectToPage(HandlePosition::TopLeft, orig, QPointF(-20, -5), 0.0f, page);
    EXPECT_EQ(inside, resizeRectForHandle(HandlePosition::TopLeft, orig, QPointF(-20, -5), 0.0f));
}

// The tool reads Shift from the mouse event on every move.
class ImageCornerAspectTool : public ::testing::Test {
protected:
    void SetUp() override
    {
        ensureQApplication();
        context_ = std::make_shared<MuPdfContext>();
        manager_ = std::make_unique<ImageManager>(context_);
        tool_ = std::make_unique<ImageTool>(manager_.get());
        doc_ = Document::open(context_, (std::filesystem::path(TEST_FIXTURES_DIR) / "ghost_drag.pdf").string());
        ASSERT_NE(doc_, nullptr);
        page_ = doc_->page(0);
        tool_->setPage(page_.get(), doc_.get());
        ASSERT_TRUE(tool_->selectImage("ImRed"));
    }
    void TearDown() override
    {
        tool_->clearPage();
        page_.reset();
        doc_.reset();
    }
    void press(QPointF p)
    {
        QMouseEvent e(QEvent::MouseButtonPress, p, p, Qt::LeftButton, Qt::LeftButton, Qt::NoModifier);
        tool_->mousePressEvent(&e, p, 1.0f);
    }
    void moveTo(QPointF p, Qt::KeyboardModifiers mods)
    {
        QMouseEvent e(QEvent::MouseMove, p, p, Qt::NoButton, Qt::LeftButton, mods);
        tool_->mouseMoveEvent(&e, p, 1.0f);
    }
    QRectF bbox() const { return tool_->selectedImage().boundingBox; }

    std::shared_ptr<MuPdfContext> context_;
    std::unique_ptr<ImageManager> manager_;
    std::unique_ptr<ImageTool> tool_;
    std::unique_ptr<Document> doc_;
    std::unique_ptr<Page> page_;
};

TEST_F(ImageCornerAspectTool, CornerDragKeepsTheRatioAndShiftFreesItMidDrag)
{
    const QRectF b = bbox();  // ImRed, 100 x 100
    ASSERT_EQ(tool_->hitTestHandleForTest(b.bottomRight(), 1.0f), HandlePosition::BottomRight);
    press(b.bottomRight());
    moveTo(b.bottomRight() + QPointF(60, 10), Qt::NoModifier);
    EXPECT_NEAR(bbox().width(), bbox().height(), 1e-6) << "no Shift: the square stays square";
    EXPECT_NEAR(bbox().width(), 135.0, 1e-6) << "(160 + 110) / 2";
    moveTo(b.bottomRight() + QPointF(60, 10), Qt::ShiftModifier);
    EXPECT_NEAR(bbox().width(), 160.0, 1e-6) << "Shift: the free corner follows the pointer";
    EXPECT_NEAR(bbox().height(), 110.0, 1e-6);
    moveTo(b.bottomRight() + QPointF(60, 10), Qt::NoModifier);
    EXPECT_NEAR(bbox().width(), bbox().height(), 1e-6) << "Shift released: locked again";
}

// ---------------------------------------------------------------------------
// SelectTool: an image (or text) STAMP annotation resized by a corner keeps
// its ratio too; Shift frees it; other annotation types keep free corners.
// ---------------------------------------------------------------------------
#include "annotations/AnnotationManager.h"
#include "annotations/SelectTool.h"

namespace {
using pdfe::annotations::AnnotationManager;
using pdfe::annotations::AnnotationType;
using pdfe::annotations::SelectTool;
using SH = SelectTool::Handle;
}  // namespace

class StampCornerAspect : public ::testing::Test {
protected:
    void SetUp() override
    {
        ensureQApplication();
        context_ = std::make_shared<MuPdfContext>();
        doc_ = Document::open(context_, (std::filesystem::path(TEST_FIXTURES_DIR) / "ghost_drag.pdf").string());
        ASSERT_NE(doc_, nullptr);
        page_ = doc_->page(0);
        manager_ = std::make_unique<AnnotationManager>(context_);
        tool_ = std::make_unique<SelectTool>(manager_.get());
        tool_->setPage(page_.get());
    }
    void TearDown() override
    {
        tool_.reset();
        manager_.reset();
        page_.reset();
        doc_.reset();
    }

    /// Create an annotation of @p type, select it with a real click and
    /// press its bottom-right handle, as a user would.
    QRectF pressBottomRightOf(AnnotationType type)
    {
        const auto data = manager_->createAnnotation(page_.get(), type, QRectF(100, 100, 160, 90));
        EXPECT_GE(data.annotIndex, 0);
        const QRectF r = manager_->getAnnotation(page_.get(), data.annotIndex).rect;
        click(QEvent::MouseButtonPress, r.center(), Qt::NoModifier);
        click(QEvent::MouseButtonRelease, r.center(), Qt::NoModifier);
        click(QEvent::MouseButtonPress, r.bottomRight(), Qt::NoModifier);
        return r;
    }
    void click(QEvent::Type t, QPointF p, Qt::KeyboardModifiers mods)
    {
        QMouseEvent e(t, p, p, Qt::LeftButton, t == QEvent::MouseButtonRelease ? Qt::NoButton : Qt::LeftButton,
                      mods);
        if (t == QEvent::MouseButtonPress) tool_->onMousePress(&e, 0, p);
        else tool_->onMouseRelease(&e, 0, p);
    }
    QRectF moveAndRelease(QPointF to, Qt::KeyboardModifiers mods)
    {
        QRectF committed;
        tool_->annotationMoved = [&](int, int, QRectF, QRectF n) { committed = n; };
        QMouseEvent m(QEvent::MouseMove, to, to, Qt::NoButton, Qt::LeftButton, mods);
        tool_->onMouseMove(&m, 0, to);
        click(QEvent::MouseButtonRelease, to, mods);
        return committed;
    }

    std::shared_ptr<MuPdfContext> context_;
    std::unique_ptr<Document> doc_;
    std::unique_ptr<Page> page_;
    std::unique_ptr<AnnotationManager> manager_;
    std::unique_ptr<SelectTool> tool_;
};

TEST_F(StampCornerAspect, ComputedCornerKeepsTheRatioOnlyWhenAskedEdgesAlwaysFree)
{
    const QRectF start(100, 100, 160, 90);
    for (SH h : {SH::TopLeft, SH::TopRight, SH::BottomLeft, SH::BottomRight}) {
        for (QPointF d : kDrags) {
            tool_->beginHandleDragForTest(h, QPointF(0, 0), start);
            const QRectF locked = tool_->computeResizedRect(h, d, true);
            EXPECT_NEAR(locked.width() / locked.height(), 160.0 / 90.0, kRatioTol);
            EXPECT_GE(locked.height(), 10.0 - 1e-9);
        }
        tool_->beginHandleDragForTest(h, QPointF(0, 0), start);
        const QRectF free = tool_->computeResizedRect(h, QPointF(37, 48), false);
        EXPECT_GT(std::abs(free.width() / free.height() - 160.0 / 90.0), 0.05) << "free corner distorts";
    }
    tool_->beginHandleDragForTest(SH::RightCenter, QPointF(0, 0), start);
    const QRectF edge = tool_->computeResizedRect(SH::RightCenter, QPointF(37, 48), true);
    EXPECT_NEAR(edge.width(), 197.0, 1e-9);
    EXPECT_NEAR(edge.height(), 90.0, 1e-9);
    // Dragged far inward: the 10 floor keeps the ratio, anchor (top-left) fixed.
    tool_->beginHandleDragForTest(SH::BottomRight, QPointF(0, 0), start);
    const QRectF tiny = tool_->computeResizedRect(SH::BottomRight, QPointF(-900, -900), true);
    EXPECT_NEAR(tiny.height(), 10.0, 1e-9);
    EXPECT_NEAR(tiny.width() / tiny.height(), 160.0 / 90.0, kRatioTol);
    EXPECT_NEAR(tiny.left(), 100.0, 1e-9);
    EXPECT_NEAR(tiny.top(), 100.0, 1e-9);
}

TEST_F(StampCornerAspect, StampCornerDragKeepsItsRatioAndShiftFreesIt)
{
    const QRectF r = pressBottomRightOf(AnnotationType::Stamp);
    ASSERT_TRUE(tool_->dragLocksAspectForTest()) << "a stamp's handle drag must lock the ratio";
    const QRectF locked = moveAndRelease(r.bottomRight() + QPointF(60, 10), Qt::NoModifier);
    ASSERT_FALSE(locked.isNull()) << "the resize committed nothing";
    EXPECT_NEAR(locked.width() / locked.height(), r.width() / r.height(), 1e-6);

    tool_->annotationMoved = nullptr;
    click(QEvent::MouseButtonPress, locked.bottomRight(), Qt::NoModifier);
    const QRectF free = moveAndRelease(locked.bottomRight() + QPointF(60, 10), Qt::ShiftModifier);
    ASSERT_FALSE(free.isNull());
    EXPECT_NEAR(free.width(), locked.width() + 60, 1e-6) << "Shift: the free corner";
    EXPECT_NEAR(free.height(), locked.height() + 10, 1e-6);
}

TEST_F(StampCornerAspect, OtherAnnotationsKeepFreeCorners)
{
    const QRectF r = pressBottomRightOf(AnnotationType::Square);
    EXPECT_FALSE(tool_->dragLocksAspectForTest());
    const QRectF n = moveAndRelease(r.bottomRight() + QPointF(60, 10), Qt::NoModifier);
    ASSERT_FALSE(n.isNull());
    EXPECT_NEAR(n.width(), r.width() + 60, 1e-6);
    EXPECT_NEAR(n.height(), r.height() + 10, 1e-6);
}
