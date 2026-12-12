// The spot a dragged image leaves shows the page beneath it, not a ghost.
//
// Reported 2026-12-10 (bugs.txt): "when dragging or resizing, an unnecessary
// 'ghost' of the image remains at the original size and location". The page
// tiles keep drawing the image where it was until the edit is committed on
// release; ImageTool::paint covered that spot with a 75% white wash
// (QColor(255,255,255,190)), so a faded copy of the image stayed visible and
// whatever lay beneath a transparent image was washed out too.
//
// Now paint() covers the original footprint with the paper colour and the page
// rendered WITHOUT the selected placement
// (ImageManager::renderRegionWithoutPlacement), clipped to the footprint.
//
// Each test composes what the canvas shows: the page tile (Page::render on
// white paper, exactly as PdfCanvas paints it), then ImageTool::paint on top.
// Fixture: tests/fixtures/ghost_drag.pdf (gen_ghost_drag.py). Rendered frame:
// blue stripe y 282..302 across x 50..550; ImRed (opaque) x 200..300,
// y 242..342 over the stripe; ImHalf (left half transparent) x 350..450.

#include <gtest/gtest.h>

#include "core/Document.h"
#include "core/MuPdfContext.h"
#include "core/Page.h"
#include "image/ImageData.h"
#include "image/ImageManager.h"
#include "image/ImageTool.h"
#include "ui/AccessibilityHelper.h"
#include "ui/PdfCanvas.h"

#include <QApplication>
#include <QImage>
#include <QMouseEvent>
#include <QPainter>

#include <cmath>
#include <cstdlib>
#include <filesystem>
#include <memory>
#include <string>

#ifndef TEST_FIXTURES_DIR
#define TEST_FIXTURES_DIR "."
#endif

using namespace pdfe::core;
using namespace pdfe::image;

namespace {

void ensureQApplication()
{
    if (!QApplication::instance()) {
        static int argc = 0;
        static char* argv[] = {nullptr};
        static QApplication app(argc, argv);
    }
}

std::string fixturePath(const char* name)
{
    return (std::filesystem::path(TEST_FIXTURES_DIR) / name).string();
}

bool isBlue(QRgb p) { return qRed(p) < 40 && qGreen(p) < 40 && qBlue(p) > 215; }
bool isRed(QRgb p) { return qRed(p) > 215 && qGreen(p) < 40 && qBlue(p) < 40; }
bool isWhite(QRgb p) { return qRed(p) > 245 && qGreen(p) > 245 && qBlue(p) > 245; }

std::string describe(QRgb p)
{
    return "(" + std::to_string(qRed(p)) + "," + std::to_string(qGreen(p)) + "," +
           std::to_string(qBlue(p)) + ")";
}

}  // namespace

class ImageDragGhost : public ::testing::Test {
protected:
    void SetUp() override
    {
        ensureQApplication();
        context_ = std::make_shared<MuPdfContext>();
        manager_ = std::make_unique<ImageManager>(context_);
        tool_ = std::make_unique<ImageTool>(manager_.get());
        doc_ = Document::open(context_, fixturePath("ghost_drag.pdf"));
        ASSERT_NE(doc_, nullptr);
        page_ = doc_->page(0);
        ASSERT_NE(page_, nullptr);
        tool_->setPage(page_.get(), doc_.get());
        tile_ = page_->render(QRectF(), 1.0f).convertToFormat(QImage::Format_ARGB32_Premultiplied);
        ASSERT_FALSE(tile_.isNull());
    }

    void TearDown() override
    {
        tool_->clearPage();
        page_.reset();
        doc_.reset();
    }

    void select(const char* name)
    {
        ASSERT_TRUE(tool_->selectImage(name)) << name;
    }

    QRectF bbox() const { return tool_->selectedImage().boundingBox; }

    void press(QPointF p)
    {
        QMouseEvent e(QEvent::MouseButtonPress, p, p, Qt::LeftButton, Qt::LeftButton, Qt::NoModifier);
        tool_->mousePressEvent(&e, p, 1.0f);
    }
    void moveTo(QPointF p)
    {
        QMouseEvent e(QEvent::MouseMove, p, p, Qt::NoButton, Qt::LeftButton, Qt::NoModifier);
        tool_->mouseMoveEvent(&e, p, 1.0f);
    }

    /// What the canvas shows at zoom 1: white paper, the page tile, the tool.
    /// With @p withTool false, only paper and tile (the "before" picture).
    QImage composite(bool withTool = true)
    {
        QImage canvas(tile_.size(), QImage::Format_ARGB32_Premultiplied);
        canvas.fill(Qt::white);
        QPainter p(&canvas);
        p.drawImage(0, 0, tile_);
        if (withTool) tool_->paint(p, 1.0f);
        p.end();
        return canvas.convertToFormat(QImage::Format_RGB32);
    }

    QPointF rotationHandle()
    {
        const QRectF b = bbox();
        for (double dy = 0; dy < 80; dy += 0.5) {
            const QPointF p(b.center().x(), b.top() - dy);
            if (tool_->hitTestHandleForTest(p, 1.0f) == HandlePosition::Rotation) return p;
        }
        ADD_FAILURE() << "no rotation handle found above the image";
        return b.center();
    }

    std::shared_ptr<MuPdfContext> context_;
    std::unique_ptr<ImageManager> manager_;
    std::unique_ptr<ImageTool> tool_;
    std::unique_ptr<Document> doc_;
    std::unique_ptr<Page> page_;
    QImage tile_;
};

// Premise for every test below: the tile really shows ImRed over the stripe,
// so the stale tile WOULD put red in the footprint if nothing covered it.
TEST_F(ImageDragGhost, FixtureTileShowsTheImagesWhereThePageDrawsThem)
{
    const QImage before = composite(false);
    EXPECT_TRUE(isRed(before.pixel(250, 292))) << describe(before.pixel(250, 292));
    EXPECT_TRUE(isRed(before.pixel(250, 260))) << describe(before.pixel(250, 260));
    EXPECT_TRUE(isBlue(before.pixel(100, 292))) << describe(before.pixel(100, 292));
    EXPECT_TRUE(isBlue(before.pixel(375, 292))) << "ImHalf's transparent half shows the stripe";
    EXPECT_TRUE(isRed(before.pixel(425, 292))) << describe(before.pixel(425, 292));
}

TEST_F(ImageDragGhost, MoveLeavesThePageBeneathNotAGhost)
{
    select("ImRed");
    const QRectF before = bbox();
    ASSERT_NEAR(before.left(), 200, 0.5);
    ASSERT_NEAR(before.top(), 242, 0.5);
    press(before.center());
    ASSERT_TRUE(tool_->hasLivePreviewForTest());
    moveTo(before.center() + QPointF(0, 250));
    const QImage img = composite();

    // In the footprint: the stripe the image covered, and bare paper elsewhere.
    // The old wash left (255,190,190) here: a faded copy of the red image.
    for (int x : {205, 250, 295}) {
        EXPECT_TRUE(isBlue(img.pixel(x, 292))) << "stripe under the old spot at x=" << x << ": "
                                                << describe(img.pixel(x, 292));
        EXPECT_TRUE(isWhite(img.pixel(x, 260))) << "paper in the old spot at x=" << x << ": "
                                                 << describe(img.pixel(x, 260));
        EXPECT_TRUE(isWhite(img.pixel(x, 330))) << describe(img.pixel(x, 330));
    }
    // The live preview at the new rect still shows the image.
    EXPECT_TRUE(isRed(img.pixel(250, 542))) << "preview at the new spot: " << describe(img.pixel(250, 542));

    // Nothing outside the footprint changed: a band around it, every pixel
    // more than 1 px from the footprint, equals the tile alone.
    const QImage base = composite(false);
    int changed = 0;
    for (int y = 220; y < 370; ++y)
        for (int x = 150; x < 340; ++x) {
            const bool nearFootprint = x >= 199 && x <= 301 && y >= 241 && y <= 343;
            if (!nearFootprint && img.pixel(x, y) != base.pixel(x, y)) ++changed;
        }
    EXPECT_EQ(changed, 0) << "pixels outside the old footprint changed";
    EXPECT_EQ(img.pixel(100, 292), base.pixel(100, 292));
    EXPECT_EQ(img.pixel(425, 292), base.pixel(425, 292)) << "the other image is untouched";
}

TEST_F(ImageDragGhost, TransparentImageLeavesWhatWasBeneathItVisible)
{
    select("ImHalf");
    const QRectF before = bbox();
    press(before.center());
    moveTo(before.center() + QPointF(0, 250));
    const QImage img = composite();
    // Left half was transparent (stripe visible), right half covered the
    // stripe with red: both now show the stripe, and paper above it.
    EXPECT_TRUE(isBlue(img.pixel(375, 292))) << describe(img.pixel(375, 292));
    EXPECT_TRUE(isBlue(img.pixel(425, 292))) << describe(img.pixel(425, 292));
    EXPECT_TRUE(isWhite(img.pixel(425, 260))) << describe(img.pixel(425, 260));
    EXPECT_TRUE(isWhite(img.pixel(375, 260))) << describe(img.pixel(375, 260));
    // The stripe passes ImRed, which is not the one being dragged: still red.
    EXPECT_TRUE(isRed(img.pixel(250, 292))) << describe(img.pixel(250, 292));
}

TEST_F(ImageDragGhost, ResizeLeavesNoGhostWhereTheImageNoLongerReaches)
{
    select("ImRed");
    const QRectF before = bbox();
    ASSERT_EQ(tool_->hitTestHandleForTest(before.bottomRight(), 1.0f), HandlePosition::BottomRight);
    press(before.bottomRight());
    moveTo(before.bottomRight() - QPointF(60, 60));  // shrink towards the top-left
    const QRectF now = bbox();
    ASSERT_LT(now.right(), 260);
    ASSERT_LT(now.bottom(), 300);
    const QImage img = composite();
    EXPECT_TRUE(isWhite(img.pixel(285, 325))) << "old spot, outside the new rect: "
                                              << describe(img.pixel(285, 325));
    EXPECT_TRUE(isBlue(img.pixel(285, 292))) << describe(img.pixel(285, 292));
    EXPECT_TRUE(isRed(img.pixel(static_cast<int>(now.center().x()), static_cast<int>(now.center().y()))))
        << "the preview at the resized rect";
}

TEST_F(ImageDragGhost, RotateLeavesNoGhostInTheCornersTheImageLeaves)
{
    select("ImRed");
    const QRectF b = bbox();
    const QPointF c = b.center();
    const QPointF h = rotationHandle();
    const double r = std::hypot(h.x() - c.x(), h.y() - c.y());
    press(h);
    // Swing the handle 45 degrees around the centre.
    constexpr double kPi = 3.14159265358979323846;
    const double a = -kPi / 2 + kPi / 4;
    moveTo(QPointF(c.x() + r * std::cos(a), c.y() + r * std::sin(a)));
    const QImage img = composite();
    // A square turned 45 degrees about its centre leaves its corners: they
    // show paper, not the image the tile still draws there. Probed 10 pt in
    // from each corner along the diagonal (56.6 pt from the centre, beyond the
    // turned square's 50) so the selection handles at the corners are clear.
    for (QPointF corner : {QPointF(210, 252), QPointF(290, 252), QPointF(210, 332), QPointF(290, 332)})
        EXPECT_TRUE(isWhite(img.pixel(corner.toPoint())))
            << "corner " << corner.x() << "," << corner.y() << ": " << describe(img.pixel(corner.toPoint()));
    EXPECT_TRUE(isRed(img.pixel(250, 270))) << "the rotated preview covers the centre region";
}

// The page tiles of High-Contrast mode sit on the HC Base colour, not white:
// the uncovered spot shows whatever paper the canvas hands the tool.
TEST_F(ImageDragGhost, TheSpotShowsThePaperColourTheCanvasSets)
{
    tool_->setPaperColour(QColor(0, 0, 0));
    select("ImRed");
    const QRectF before = bbox();
    press(before.center());
    moveTo(before.center() + QPointF(0, 250));
    const QImage img = composite();
    const QRgb p = img.pixel(250, 260);
    EXPECT_TRUE(qRed(p) < 10 && qGreen(p) < 10 && qBlue(p) < 10) << describe(p);
    EXPECT_TRUE(isBlue(img.pixel(250, 292))) << "the stripe is still drawn over the paper";
}

// The renderer leaves out exactly the selected placement, matched by its
// matrix, and nothing when the matrix matches no image (sensitivity).
TEST_F(ImageDragGhost, RenderWithoutPlacementSkipsExactlyThatPlacement)
{
    select("ImRed");
    const PageImageInfo info = tool_->selectedImage();
    const QRectF region(190, 232, 120, 120);
    const QImage without = manager_->renderRegionWithoutPlacement(page_.get(), region, info.pageCtm, 1.0f)
                               .convertToFormat(QImage::Format_ARGB32);
    ASSERT_FALSE(without.isNull());
    EXPECT_EQ(manager_->lastSkippedPlacementDrawsForTest(), 1);
    EXPECT_TRUE(isBlue(without.pixel(60, 60))) << "stripe at (250,292): " << describe(without.pixel(60, 60));
    EXPECT_EQ(qAlpha(without.pixel(60, 28)), 0) << "nothing drawn at (250,260)";

    std::array<float, 6> nowhere = info.pageCtm;
    nowhere[4] += 7.0f;
    const QImage with = manager_->renderRegionWithoutPlacement(page_.get(), region, nowhere, 1.0f)
                            .convertToFormat(QImage::Format_ARGB32);
    ASSERT_FALSE(with.isNull());
    EXPECT_EQ(manager_->lastSkippedPlacementDrawsForTest(), 0);
    EXPECT_TRUE(isRed(with.pixel(60, 60))) << describe(with.pixel(60, 60));
}

// A placement that is already rotated (ImTilt, 30 degrees): the renderer must
// still match its matrix, and the spot it leaves is its turned square, not
// its axis-aligned box.
TEST_F(ImageDragGhost, AlreadyRotatedPlacementLeavesNoGhost)
{
    select("ImTilt");
    const QRectF b = bbox();
    ASSERT_NEAR(b.center().x(), 505, 0.5);
    ASSERT_NEAR(b.center().y(), 292, 0.5);
    ASSERT_GT(std::abs(tool_->selectedImage().rotationRadians), 0.4f) << "premise: a rotated placement";
    const QImage base = composite(false);
    ASSERT_TRUE(isRed(base.pixel(505, 292))) << "premise: the tile draws ImTilt over the stripe";
    ASSERT_TRUE(isRed(base.pixel(505, 272)));

    press(b.center());
    moveTo(b.center() + QPointF(0, 250));
    const QImage img = composite();
    EXPECT_TRUE(isBlue(img.pixel(505, 292))) << describe(img.pixel(505, 292));
    EXPECT_TRUE(isWhite(img.pixel(505, 272))) << describe(img.pixel(505, 272));
    EXPECT_TRUE(isWhite(img.pixel(505, 312))) << describe(img.pixel(505, 312));
    EXPECT_EQ(img.pixel(470, 292), base.pixel(470, 292)) << "outside the turned square";

    // Inside ImTilt's bounding box but outside its turned square sits a
    // 50%-opacity green square. The overlay must stay clipped to the turned
    // square: the page render it draws covers the whole bounding box, and
    // drawn over the tile there it would lay the translucent green down a
    // second time and darken it.
    const QRgb green = base.pixel(471, 326);
    ASSERT_TRUE(qGreen(green) > qRed(green) + 40 && qRed(green) > 100 && qRed(green) < 160 &&
                qBlue(green) > 100 && qBlue(green) < 160)
        << "premise: half-opacity green on white, " << describe(green);
    for (QPoint p : {QPoint(468, 323), QPoint(471, 326), QPoint(474, 329)})
        EXPECT_EQ(img.pixel(p), base.pixel(p))
            << "translucent content outside the turned square changed at " << p.x() << "," << p.y()
            << ": " << describe(img.pixel(p)) << " vs " << describe(base.pixel(p));
}

// The canvas hands the tool the paper it paints the page on, before each
// paint: white normally, the palette's Base colour in High-Contrast mode.
TEST_F(ImageDragGhost, CanvasHandsTheToolItsPaperColourOnEveryPaint)
{
    select("ImRed");
    pdfe::ui::PdfCanvas canvas;
    canvas.resize(700, 900);
    canvas.setDocument(doc_.get(), nullptr, nullptr);
    canvas.setZoom(1.0f);
    canvas.setImageTool(tool_.get());

    tool_->setPaperColour(QColor(1, 2, 3));
    pdfe::ui::AccessibilityHelper::setHighContrastOverrideForTesting(false);
    (void)canvas.grab();
    EXPECT_EQ(tool_->paperColourForTest(), QColor(Qt::white)) << "normal mode: white paper";

    // A Base colour that is not white, so the two modes are told apart.
    const QPalette saved = QApplication::palette();
    QPalette hc = saved;
    hc.setColor(QPalette::Base, QColor(10, 20, 30));
    QApplication::setPalette(hc);
    pdfe::ui::AccessibilityHelper::setHighContrastOverrideForTesting(true);
    (void)canvas.grab();
    EXPECT_EQ(tool_->paperColourForTest().rgb(), QColor(10, 20, 30).rgb())
        << "High-Contrast mode: the Base colour";
    pdfe::ui::AccessibilityHelper::clearHighContrastOverrideForTesting();
    QApplication::setPalette(saved);

    canvas.clearImageTool();
    canvas.clearDocument();
}
