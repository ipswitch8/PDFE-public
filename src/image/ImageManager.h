#pragma once

#include "image/ImageData.h"
#include <QImage>
#include <array>
#include <memory>
#include <string>
#include <vector>

extern "C" {
typedef struct fz_pixmap fz_pixmap;
}

namespace pdfe::core {
class MuPdfContext;
class Document;
class Page;
}

namespace pdfe::image {

/// Manages image operations on PDF pages.
///
/// Provides enumeration, insertion, removal, extraction, and transform
/// operations for images embedded in PDF pages. Uses MuPDF's structured
/// text API for image discovery and content stream filtering for modifications.
class ImageManager {
public:
    explicit ImageManager(std::shared_ptr<pdfe::core::MuPdfContext> context);
    ~ImageManager();

    // Non-copyable
    ImageManager(const ImageManager&) = delete;
    ImageManager& operator=(const ImageManager&) = delete;

    /// Enumerate every image placement on a page: one entry per `Do`, in
    /// content order, including Do's inside Form XObjects (GitHub #427).
    /// Geometry is reported in fitz device space of the RENDERED page - Y-down,
    /// origin at the rendered page's TOP-left, /Rotate and box origin applied
    /// (GitHub #373/#426); boundingBox is the visible (cropped) region. See
    /// PageImageInfo and docs/image-placement-model.md.
    std::vector<PageImageInfo> enumerateImages(
        const pdfe::core::Page* page, const pdfe::core::Document* doc);

    /// Get info about a specific image by index.
    PageImageInfo getImageInfo(
        const pdfe::core::Page* page, const pdfe::core::Document* doc, int imageIndex);

    /// Count images on a page.
    int imageCount(const pdfe::core::Page* page, const pdfe::core::Document* doc);

    /// Insert an image from a file onto a page. opts.targetRect is fitz
    /// Y-down (y = distance of the image's visual top edge from the page
    /// top); the writer converts once to the Y-up `cm` matrix (GitHub #373).
    ImageOperationResult insertImage(
        const pdfe::core::Page* page, const pdfe::core::Document* doc,
        const InsertImageOptions& opts);

    /// Remove the image placement at @p imageIndex (enumeration order).
    ImageOperationResult removeImage(
        const pdfe::core::Page* page, const pdfe::core::Document* doc, int imageIndex);

    /// Remove ONE placement: the n-th `Do` of @p xobjectName in the page
    /// content (PageImageInfo::occurrence; GitHub #421). The other placements
    /// are left as they were; the XObject resource is removed with the last
    /// placement of that name. removeImage(index) does this for the indexed
    /// placement. A placement inside a Form XObject is not removable.
    ImageOperationResult removePlacement(
        const pdfe::core::Page* page, const pdfe::core::Document* doc,
        const std::string& xobjectName, int occurrence);

    /// Remove @p xobjectName from the page's XObject resources if nothing on
    /// the page draws it any more (no page-level Do, and no Do inside a form
    /// that inherits the page's resources). Used by InsertImageCommand::undo
    /// once the content is restored (GitHub #434). Returns true if removed.
    bool removeImageResourceIfUnused(
        const pdfe::core::Page* page, const pdfe::core::Document* doc,
        const std::string& xobjectName);

    /// Restore a previously removed or edited state (for undo): the page's
    /// /Contents and its ExtGState / Properties resources from a
    /// saveContentsRef snapshot, and the XObject from saveImageRef.
    ImageOperationResult restoreImage(
        const pdfe::core::Page* page, const pdfe::core::Document* doc,
        const PageImageInfo& savedInfo,
        void* savedImageRef, void* savedContentsRef);

    /// Extract an image to a file.
    bool extractImageToFile(
        const pdfe::core::Page* page, const pdfe::core::Document* doc,
        int imageIndex, const std::string& outputPath);

    /// Extract an image as a QImage: the image XObject's own samples.
    ///
    /// By default its /SMask (a separate image XObject) is NOT applied: an
    /// extract is the image's pixels, not the page's composite (decided,
    /// docs/image-placement-model.md, ImageExtractDecisionTest). With
    /// @p applySoftMask the mask is applied as the alpha channel, the way the
    /// page draws the image: the live drag preview needs that, or every
    /// transparent pixel shows as the colour stored under it (black for a
    /// PNG; reported 2026-12-10).
    QImage extractImage(
        const pdfe::core::Page* page, const pdfe::core::Document* doc, int imageIndex,
        bool applySoftMask = false);

    /// The page inside @p region (rendered fitz frame: Y-down, the frame of
    /// PageImageInfo::boundingBox) as it would look WITHOUT one image
    /// placement: everything the page draws there except the image drawn with
    /// the matrix @p placementCtm (PageImageInfo::pageCtm, unit square ->
    /// rendered page frame). Rendered at @p scale pixels per point onto a
    /// transparent background, like Page::render; the caller paints the paper
    /// under it. Used by ImageTool so the spot an image is being dragged away
    /// from shows what lies beneath it instead of a white wash (reported
    /// 2026-12-10). Annotations and widgets are drawn as fz_run_page draws
    /// them. A second placement with exactly the same matrix (an image
    /// stamped twice in one place) is left out too. Null on failure.
    QImage renderRegionWithoutPlacement(const pdfe::core::Page* page, const QRectF& region,
                                        const std::array<float, 6>& placementCtm, float scale);

    // --- Undo support (opaque void* wrapping pdf_obj*) ---

    /// Save a reference to an image XObject for later undo.
    void* saveImageRef(
        const pdfe::core::Page* page, const pdfe::core::Document* doc,
        const std::string& xobjectName);

    /// Snapshot the page's content stream(s), plus its ExtGState and
    /// Properties resource dicts, for later undo (restoreImage).
    void* saveContentsRef(
        const pdfe::core::Page* page, const pdfe::core::Document* doc);

    /// Release a saved reference without restoring.
    void releaseRef(void* ref);

    /// TEST SEAM. How many image draws the last renderRegionWithoutPlacement
    /// left out (1 for one placement; 0 when the matrix matched nothing).
    int lastSkippedPlacementDrawsForTest() const { return lastSkippedPlacementDraws_; }

private:
    int lastSkippedPlacementDraws_ = 0;
    class Impl;
    std::unique_ptr<Impl> impl_;
};

/// The QImage extractImage builds from a decoded colour pixmap @p use (gray or
/// RGB, with or without its own alpha) and an optional mask pixmap @p m of the
/// same size (its first component is coverage; ignored when the size
/// differs). Without a mask, gray, RGB and RGB-with-alpha keep their direct
/// layouts (Grayscale8, RGB888, premultiplied RGBA). With a mask, and for gray
/// with alpha, the result is premultiplied RGBA. Null for any other layout.
/// Exposed so the layouts no PDF test document produces (gray with its own
/// alpha comes only from JPX, which is off by default) can be tested.
QImage pixmapSamplesToQImage(const fz_pixmap* use, const fz_pixmap* m);

} // namespace pdfe::image
