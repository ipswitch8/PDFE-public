// -*- coding: utf-8 -*-
//
// The image preview keeps an image's transparency.
//
// THE DEFECT (reported 2026-12-10, bugs.txt: "when the background is
// transparent, the preview of the image renders as solid black")
// ----------------------------------------------------------------------
// While an image is moved, resized or rotated, ImageTool paints a live
// preview of its pixels (ImageTool::Impl::buildPreview ->
// ImageManager::extractImage). extractImage decoded the image with
// fz_get_pixmap_from_image, which returns the base image only: the soft mask
// (/SMask, fz_image::mask) is applied by the draw device when the page
// renders, never by that call. So every transparent pixel came out as the
// colour stored under it, at full opacity. A PNG stores black there, hence
// the black box. Gray images with a mask and any layout other than 8-bit
// gray / RGB / RGBA fell to Format_Invalid and gave no preview at all.
//
// WHAT THESE TESTS HOLD
// ---------------------
// On tests/fixtures/smask_images.pdf (tests/fixtures/gen_smask_images.py),
// reading the pixels the preview paints (ImageTool::previewPixelsForTest,
// which runs the drag-start capture):
//   * an RGB image with a same-size /SMask is transparent (alpha 0) where the
//     mask is 0 and opaque in its own colour where it is 255;
//   * a /SMask SMALLER than the image is scaled to it;
//   * a DeviceGray image with a /SMask gets the same transparency;
//   * an image without a mask stays opaque and keeps its colour;
// and through the production insert path, a transparent PNG inserted with
// ImageManager::insertImage previews transparent, not black. The mask is
// applied only for the preview (extractImage's applySoftMask): Extract Image
// still writes the image's own samples, the decided behaviour
// (docs/image-placement-model.md).
//
// MUTATION (applied, pdfe_tests rebuilt, these tests run; recorded in the
// pipeline's phase-2 evidence): the mask application in extractImage
// disabled -> the masked-image tests and the inserted-PNG test fail; the
// preview asking without the mask -> the same tests fail.

#include <gtest/gtest.h>

#include "core/Document.h"
#include "core/MuPdfContext.h"
#include "core/Page.h"
#include "image/ImageData.h"
#include "image/ImageManager.h"
#include "image/ImageTool.h"

#include <QApplication>
#include <QImage>
#include <QPainter>
#include <QTemporaryDir>

#include <cstdlib>
#include <filesystem>
#include <memory>
#include <string>

#include <mupdf/fitz.h>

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

::testing::AssertionResult isColour(QRgb px, int r, int g, int b, int a, int tol = 8)
{
    if (std::abs(qRed(px) - r) <= tol && std::abs(qGreen(px) - g) <= tol &&
        std::abs(qBlue(px) - b) <= tol && std::abs(qAlpha(px) - a) <= tol)
        return ::testing::AssertionSuccess();
    return ::testing::AssertionFailure()
           << "pixel is (" << qRed(px) << "," << qGreen(px) << "," << qBlue(px) << ", a="
           << qAlpha(px) << "), expected (" << r << "," << g << "," << b << ", a=" << a << ")";
}

} // namespace

class ImagePreviewTransparency : public ::testing::Test {
protected:
    void SetUp() override
    {
        ensureQApplication();
        ASSERT_TRUE(tmp_.isValid());
        context_ = std::make_shared<MuPdfContext>();
        manager_ = std::make_unique<ImageManager>(context_);
        tool_ = std::make_unique<ImageTool>(manager_.get());
    }

    void TearDown() override
    {
        tool_->clearPage();
        page_.reset();
        doc_.reset();
    }

    void open(const std::string& path)
    {
        doc_ = Document::open(context_, path);
        ASSERT_NE(doc_, nullptr) << path;
        page_ = doc_->page(0);
        ASSERT_NE(page_, nullptr);
        tool_->setPage(page_.get(), doc_.get());
    }

    /// The preview pixels of @p xobjectName, unpremultiplied ARGB32.
    QImage preview(const std::string& xobjectName)
    {
        EXPECT_TRUE(tool_->selectImage(xobjectName)) << xobjectName << " not selectable";
        QImage img = tool_->previewPixelsForTest();
        EXPECT_FALSE(img.isNull()) << "no preview pixels for " << xobjectName;
        return img.convertToFormat(QImage::Format_ARGB32);
    }

    QTemporaryDir tmp_;
    std::shared_ptr<MuPdfContext> context_;
    std::unique_ptr<ImageManager> manager_;
    std::unique_ptr<ImageTool> tool_;
    std::unique_ptr<Document> doc_;
    std::unique_ptr<Page> page_;
};

TEST_F(ImagePreviewTransparency, RgbImageWithSoftMaskIsTransparentWhereTheMaskIsZero)
{
    ASSERT_NO_FATAL_FAILURE(open(fixturePath("smask_images.pdf")));
    const QImage img = preview("ImRed");
    ASSERT_EQ(img.size(), QSize(4, 4));
    for (int y = 0; y < 4; ++y) {
        EXPECT_EQ(qAlpha(img.pixel(0, y)), 0) << "row " << y << " column 0 is masked out";
        EXPECT_EQ(qAlpha(img.pixel(1, y)), 0) << "row " << y << " column 1 is masked out";
        EXPECT_TRUE(isColour(img.pixel(2, y), 255, 0, 0, 255)) << "row " << y;
        EXPECT_TRUE(isColour(img.pixel(3, y), 255, 0, 0, 255)) << "row " << y;
    }
}

TEST_F(ImagePreviewTransparency, SoftMaskSmallerThanTheImageIsScaledToIt)
{
    ASSERT_NO_FATAL_FAILURE(open(fixturePath("smask_images.pdf")));
    const QImage img = preview("ImGreen");
    ASSERT_EQ(img.size(), QSize(4, 4));
    // A 2x2 mask (left column 0, right column 255) stretched over 4x4: the
    // outer columns keep their values; the inner ones may blend.
    for (int y = 0; y < 4; ++y) {
        EXPECT_LT(qAlpha(img.pixel(0, y)), 64) << "row " << y;
        EXPECT_GT(qAlpha(img.pixel(3, y)), 191) << "row " << y;
        EXPECT_GT(qGreen(img.pixel(3, y)), 191) << "row " << y;
    }
}

TEST_F(ImagePreviewTransparency, GrayImageWithSoftMaskIsTransparentWhereTheMaskIsZero)
{
    ASSERT_NO_FATAL_FAILURE(open(fixturePath("smask_images.pdf")));
    const QImage img = preview("ImGray");
    ASSERT_EQ(img.size(), QSize(4, 4));
    for (int y = 0; y < 4; ++y) {
        EXPECT_EQ(qAlpha(img.pixel(0, y)), 0) << "row " << y;
        EXPECT_TRUE(isColour(img.pixel(3, y), 128, 128, 128, 255)) << "row " << y;
    }
}

TEST_F(ImagePreviewTransparency, ImageWithoutMaskStaysOpaqueAndKeepsItsColour)
{
    ASSERT_NO_FATAL_FAILURE(open(fixturePath("smask_images.pdf")));
    const QImage img = preview("ImBlue");
    ASSERT_EQ(img.size(), QSize(4, 4));
    for (int y = 0; y < 4; ++y)
        for (int x = 0; x < 4; ++x)
            EXPECT_TRUE(isColour(img.pixel(x, y), 0, 0, 255, 255)) << x << "," << y;
}

TEST_F(ImagePreviewTransparency, InsertedTransparentPngPreviewsTransparentNotBlack)
{
    // The user's flow: a PNG whose left half is fully transparent (stored
    // black, as encoders do) and right half opaque red, inserted through the
    // production insert path.
    QImage png(40, 20, QImage::Format_ARGB32);
    png.fill(QColor(0, 0, 0, 0));
    {
        QPainter p(&png);
        p.fillRect(20, 0, 20, 20, QColor(255, 0, 0, 255));
    }
    const std::string pngPath = tmp_.filePath("half.png").toStdString();
    ASSERT_TRUE(png.save(QString::fromStdString(pngPath)));

    ASSERT_NO_FATAL_FAILURE(open(fixturePath("test_single.pdf")));
    InsertImageOptions o;
    o.filePath = pngPath;
    o.targetRect = QRectF(100, 150, 200, 100);
    o.maintainAspectRatio = false;
    const auto r = manager_->insertImage(page_.get(), doc_.get(), o);
    ASSERT_TRUE(r.success) << r.errorMessage;
    tool_->setPage(page_.get(), doc_.get());

    const QImage img = preview(r.imageInfo.xobjectName);
    ASSERT_FALSE(img.isNull());
    const int w = img.width(), h = img.height();
    ASSERT_GE(w, 4);
    const QRgb left = img.pixel(w / 8, h / 2);
    const QRgb right = img.pixel(w - 1 - w / 8, h / 2);
    EXPECT_LT(qAlpha(left), 16)
        << "the transparent half previews opaque (rgb " << qRed(left) << "," << qGreen(left)
        << "," << qBlue(left) << ")";
    EXPECT_TRUE(isColour(right, 255, 0, 0, 255, 24));
}

// Extract Image (extractImageToFile, the other caller of extractImage) keeps
// the decided behaviour: the image's own samples, without its soft mask
// (docs/image-placement-model.md; ImageExtractDecisionTest). Only the preview
// asks for the mask.
TEST_F(ImagePreviewTransparency, ExtractImageToFileStillWritesTheImagesOwnSamples)
{
    ASSERT_NO_FATAL_FAILURE(open(fixturePath("smask_images.pdf")));
    int red = -1;
    const auto images = manager_->enumerateImages(page_.get(), doc_.get());
    for (const auto& i : images)
        if (i.xobjectName == "ImRed") red = i.imageIndex;
    ASSERT_GE(red, 0) << "premise: ImRed is enumerated";
    const std::string out = tmp_.filePath("red.png").toStdString();
    ASSERT_TRUE(manager_->extractImageToFile(page_.get(), doc_.get(), red, out));
    QImage back(QString::fromStdString(out));
    ASSERT_FALSE(back.isNull());
    back = back.convertToFormat(QImage::Format_ARGB32);
    EXPECT_TRUE(isColour(back.pixel(0, 0), 255, 0, 0, 255)) << "the mask was applied";
    EXPECT_TRUE(isColour(back.pixel(3, 0), 255, 0, 0, 255));
}

// A gray pixmap that carries its OWN alpha (n == 2). No PDF image in the test
// documents decodes to one (in a PDF only JPX with an alpha channel does, and
// JPX decoding is off by default), so the pixmap is built directly and handed
// to the conversion extractImage uses. Before, n == 2 had no QImage layout and
// the extract returned a null image.
TEST_F(ImagePreviewTransparency, GrayPixmapWithItsOwnAlphaConvertsToRgba)
{
    QImage img;
    context_->execute([&](fz_context* ctx) {
        fz_pixmap* pix = fz_new_pixmap(ctx, fz_device_gray(ctx), 2, 1, nullptr, 1);
        ASSERT_EQ(pix->n, 2);
        // MuPDF keeps colour premultiplied: gray 200 at alpha 128 is 100.
        pix->samples[0] = 100;
        pix->samples[1] = 128;
        pix->samples[2] = 0;   // fully transparent
        pix->samples[3] = 0;
        img = pixmapSamplesToQImage(pix, nullptr);
        fz_drop_pixmap(ctx, pix);
    });
    ASSERT_FALSE(img.isNull()) << "gray with alpha gave no image";
    EXPECT_EQ(img.format(), QImage::Format_RGBA8888_Premultiplied);
    const QImage argb = img.convertToFormat(QImage::Format_ARGB32);
    EXPECT_TRUE(isColour(argb.pixel(0, 0), 200, 200, 200, 128, 3));
    EXPECT_EQ(qAlpha(argb.pixel(1, 0)), 0);
}

// A /Mask stencil (1-bit /ImageMask) instead of a /SMask. Its polarity is
// the stencil's own (sample value vs /Decode), so the test does not assume
// it: it renders the PAGE, reads which half of ImStencil the page paints
// (cyan) and which it leaves blank, and requires the preview to be
// opaque cyan exactly where the page paints and transparent where it does
// not. An inverted or ignored stencil fails one half or the other.
TEST_F(ImagePreviewTransparency, StencilMaskPreviewsTheHalfThePageDraws)
{
    ASSERT_NO_FATAL_FAILURE(open(fixturePath("smask_images.pdf")));
    // ImStencil sits at PDF (222..322, 450..550); the page raster is y-down.
    const QImage page = page_->render(QRectF(), 1.0f).convertToFormat(QImage::Format_ARGB32);
    ASSERT_FALSE(page.isNull());
    const int py = 792 - 500;
    const QRgb pageLeft = page.pixel(222 + 12, py);   // image column 0
    const QRgb pageRight = page.pixel(322 - 12, py);  // image column 3
    const auto isCyan = [](QRgb p) { return qAlpha(p) > 215 && qRed(p) < 40 && qGreen(p) > 215 && qBlue(p) > 215; };
    // The page raster has no background: an unpainted pixel is alpha 0
    // (a white background, if one were drawn, also counts as blank).
    const auto isWhite = [](QRgb p) {
        return qAlpha(p) < 16 || (qRed(p) > 215 && qGreen(p) > 215 && qBlue(p) > 215);
    };
    // Premise: the page draws exactly one half of the stencilled image.
    ASSERT_TRUE((isCyan(pageLeft) && isWhite(pageRight)) || (isWhite(pageLeft) && isCyan(pageRight)))
        << "page pixels left=(" << qRed(pageLeft) << "," << qGreen(pageLeft) << "," << qBlue(pageLeft)
        << ") right=(" << qRed(pageRight) << "," << qGreen(pageRight) << "," << qBlue(pageRight) << ")";
    const bool leftPainted = isCyan(pageLeft);

    const QImage img = preview("ImStencil");
    ASSERT_EQ(img.size(), QSize(4, 4));
    for (int y = 0; y < 4; ++y) {
        for (int x = 0; x < 4; ++x) {
            const bool painted = (x < 2) == leftPainted;
            if (painted)
                EXPECT_TRUE(isColour(img.pixel(x, y), 0, 255, 255, 255))
                    << x << "," << y << " is drawn by the page, so the preview shows it";
            else
                EXPECT_EQ(qAlpha(img.pixel(x, y)), 0)
                    << x << "," << y << " is masked out on the page, so the preview hides it";
        }
    }
}
