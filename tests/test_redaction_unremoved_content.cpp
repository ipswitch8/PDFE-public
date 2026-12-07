// -*- coding: utf-8 -*-
//
// GitHub #455 / GitHub #456 — Apply Redactions reports the image content under
// a mark that it could not remove, and never calls it removed.
//
// #455: MuPDF's redaction filter does not recurse into a tiling pattern, an
//       ExtGState soft-mask group or a Type 3 glyph, so an image drawn only
//       there survives the apply.
// #456: a redacted image XObject that another placement also draws keeps its
//       original pixels at that placement, by design.
//
// Every fixture is built here, in code. Each "not removed" case also checks the
// GROUND TRUTH in the saved file: the original, all-red image object is still
// there. So the warning is shown to be true, not merely emitted. The controls
// check the other direction: a single image under a mark is removed, and no
// warning is given; a mark that misses the pattern gives no warning.
//
// The last two tests drive the real MainWindow > Apply Redactions and read the
// result report the user sees.

#include <gtest/gtest.h>

#include "core/Document.h"
#include "core/MuPdfContext.h"
#include "core/Page.h"
#include "redaction/RedactionData.h"
#include "redaction/RedactionManager.h"
#include "ui/MainWindow.h"
#include "ui/PdfCanvas.h"

#include <QAbstractButton>
#include <QAction>
#include <QApplication>
#include <QMessageBox>
#include <QRectF>
#include <QTemporaryDir>
#include <QTimer>

#include <cstring>
#include <stdexcept>
#include <functional>
#include <memory>
#include <string>
#include <vector>

extern "C" {
#include <mupdf/fitz.h>
#include <mupdf/pdf.h>
}

using pdfe::core::Document;
using pdfe::core::MuPdfContext;
using pdfe::redaction::RedactionApplyOptions;
using pdfe::redaction::RedactionApplyResult;
using pdfe::redaction::RedactionImageMethod;
using pdfe::redaction::RedactionManager;
using pdfe::redaction::UnredactedContent;
using Kind = pdfe::redaction::UnredactedContent::Kind;

namespace {

constexpr float kPageW = 612.0f;
constexpr float kPageH = 792.0f;

// fitz (Y-down) rectangle from PDF user-space edges.
QRectF fitzRect(double x0, double y0Pdf, double x1, double y1Pdf)
{
    return QRectF(x0, kPageH - y1Pdf, x1 - x0, y1Pdf - y0Pdf);
}

pdf_obj* addRedImage(fz_context* ctx, pdf_document* doc)
{
    fz_pixmap* pix = fz_new_pixmap(ctx, fz_device_rgb(ctx), 16, 16, nullptr, 0);
    unsigned char* s = fz_pixmap_samples(ctx, pix);
    for (int i = 0; i < 16 * 16; ++i) {
        s[3 * i] = 255;
        s[3 * i + 1] = 0;
        s[3 * i + 2] = 0;
    }
    fz_image* im = fz_new_image_from_pixmap(ctx, pix, nullptr);
    fz_drop_pixmap(ctx, pix);
    pdf_obj* o = pdf_add_image(ctx, doc, im);
    fz_drop_image(ctx, im);
    return o;
}

pdf_obj* addStream(fz_context* ctx, pdf_document* doc, const std::string& body)
{
    fz_buffer* b = fz_new_buffer_from_copied_data(ctx, reinterpret_cast<const unsigned char*>(body.data()),
                                                  body.size());
    pdf_obj* s = pdf_add_stream(ctx, doc, b, nullptr, 0);
    fz_drop_buffer(ctx, b);
    return s;
}

void putIn(fz_context* ctx, pdf_obj* res, pdf_obj* category, const char* name, pdf_obj* obj)
{
    pdf_obj* d = pdf_dict_get(ctx, res, category);
    if (!d) d = pdf_dict_put_dict(ctx, res, category, 2);
    pdf_dict_puts(ctx, d, name, obj);
}

pdf_obj* addForm(fz_context* ctx, pdf_document* doc, const std::string& body, pdf_obj* res, bool group)
{
    pdf_obj* f = addStream(ctx, doc, body);
    pdf_dict_put(ctx, f, PDF_NAME(Type), PDF_NAME(XObject));
    pdf_dict_put(ctx, f, PDF_NAME(Subtype), PDF_NAME(Form));
    pdf_dict_put_rect(ctx, f, PDF_NAME(BBox), fz_make_rect(0, 0, kPageW, kPageH));
    pdf_dict_put(ctx, f, PDF_NAME(Resources), res);
    if (group) {
        pdf_obj* g = pdf_dict_put_dict(ctx, f, PDF_NAME(Group), 2);
        pdf_dict_put(ctx, g, PDF_NAME(S), PDF_NAME(Transparency));
        pdf_dict_put(ctx, g, PDF_NAME(CS), PDF_NAME(DeviceRGB));
    }
    return f;
}

// Fills one page's resources; returns its content. Objects shared between
// pages are kept by the caller.
using PageFill = std::function<std::string(fz_context*, pdf_document*, pdf_obj* res, int page)>;

void buildPdf(MuPdfContext& mc, const std::string& path, int pages, const PageFill& fill)
{
    mc.execute([&](fz_context* ctx) {
        pdf_document* doc = pdf_create_document(ctx);
        for (int i = 0; i < pages; ++i) {
            pdf_obj* res = pdf_new_dict(ctx, doc, 4);
            const std::string body = fill(ctx, doc, res, i);
            fz_buffer* b = fz_new_buffer_from_copied_data(ctx, reinterpret_cast<const unsigned char*>(body.data()),
                                                          body.size());
            pdf_obj* page = pdf_add_page(ctx, doc, fz_make_rect(0, 0, kPageW, kPageH), 0, res, b);
            pdf_insert_page(ctx, doc, -1, page);
            pdf_drop_obj(ctx, page);
            fz_drop_buffer(ctx, b);
            pdf_drop_obj(ctx, res);
        }
        pdf_write_options wo = pdf_default_write_options;
        pdf_save_document(ctx, doc, path.c_str(), &wo);
        pdf_drop_document(ctx, doc);
    });
}

// --- the fixtures ----------------------------------------------------------

// A tiling pattern whose 100 x 100 cell draws the red image; the page fills
// x 50..350, y 300..600 (PDF) with it.
std::string tilingPattern(fz_context* ctx, pdf_document* doc, pdf_obj* res, int)
{
    pdf_obj* img = addRedImage(ctx, doc);
    pdf_obj* pres = pdf_new_dict(ctx, doc, 1);
    putIn(ctx, pres, PDF_NAME(XObject), "Im0", img);
    pdf_obj* pat = addStream(ctx, doc, "q 100 0 0 100 0 0 cm /Im0 Do Q");
    pdf_dict_put(ctx, pat, PDF_NAME(Type), PDF_NAME(Pattern));
    pdf_dict_put_int(ctx, pat, PDF_NAME(PatternType), 1);
    pdf_dict_put_int(ctx, pat, PDF_NAME(PaintType), 1);
    pdf_dict_put_int(ctx, pat, PDF_NAME(TilingType), 1);
    pdf_dict_put_rect(ctx, pat, PDF_NAME(BBox), fz_make_rect(0, 0, 100, 100));
    pdf_dict_put_int(ctx, pat, PDF_NAME(XStep), 100);
    pdf_dict_put_int(ctx, pat, PDF_NAME(YStep), 100);
    pdf_dict_put(ctx, pat, PDF_NAME(Resources), pres);
    putIn(ctx, res, PDF_NAME(Pattern), "P0", pat);
    pdf_drop_obj(ctx, pat);
    pdf_drop_obj(ctx, pres);
    pdf_drop_obj(ctx, img);
    return "/Pattern cs /P0 scn 50 300 300 300 re f";
}

// An ExtGState soft mask whose luminosity group draws the red image at
// x 50..350, y 300..600; the page fills that region through the mask.
std::string softMaskGroup(fz_context* ctx, pdf_document* doc, pdf_obj* res, int)
{
    pdf_obj* img = addRedImage(ctx, doc);
    pdf_obj* gres = pdf_new_dict(ctx, doc, 1);
    putIn(ctx, gres, PDF_NAME(XObject), "Im0", img);
    pdf_obj* group = addForm(ctx, doc, "q 300 0 0 300 50 300 cm /Im0 Do Q", gres, /*group=*/true);
    pdf_obj* gs = pdf_new_dict(ctx, doc, 2);
    pdf_dict_put(ctx, gs, PDF_NAME(Type), PDF_NAME(ExtGState));
    pdf_obj* sm = pdf_dict_put_dict(ctx, gs, PDF_NAME(SMask), 3);
    pdf_dict_put(ctx, sm, PDF_NAME(Type), PDF_NAME(Mask));
    pdf_dict_put(ctx, sm, PDF_NAME(S), PDF_NAME(Luminosity));
    pdf_dict_put(ctx, sm, PDF_NAME(G), group);
    putIn(ctx, res, PDF_NAME(ExtGState), "GS0", gs);
    pdf_drop_obj(ctx, gs);
    pdf_drop_obj(ctx, group);
    pdf_drop_obj(ctx, gres);
    pdf_drop_obj(ctx, img);
    return "q /GS0 gs 0 0 1 rg 50 300 300 300 re f Q";
}

// A Type 3 font whose glyph "A" paints the red image over its 1000 x 1000
// glyph space; drawn at 200 pt from (100, 300), so it covers x 100..300,
// y 300..500.
std::string type3Glyph(fz_context* ctx, pdf_document* doc, pdf_obj* res, int)
{
    pdf_obj* img = addRedImage(ctx, doc);
    pdf_obj* proc = addStream(ctx, doc, "1000 0 d0 q 1000 0 0 1000 0 0 cm /Im0 Do Q");
    pdf_obj* font = pdf_add_new_dict(ctx, doc, 10);
    pdf_dict_put(ctx, font, PDF_NAME(Type), PDF_NAME(Font));
    pdf_dict_put(ctx, font, PDF_NAME(Subtype), PDF_NAME(Type3));
    pdf_dict_put_rect(ctx, font, PDF_NAME(FontBBox), fz_make_rect(0, 0, 1000, 1000));
    pdf_dict_put_matrix(ctx, font, PDF_NAME(FontMatrix), fz_scale(0.001f, 0.001f));
    pdf_obj* procs = pdf_dict_put_dict(ctx, font, PDF_NAME(CharProcs), 1);
    pdf_dict_puts(ctx, procs, "g0", proc);
    pdf_obj* enc = pdf_dict_put_dict(ctx, font, PDF_NAME(Encoding), 2);
    pdf_dict_put(ctx, enc, PDF_NAME(Type), PDF_NAME(Encoding));
    pdf_obj* diff = pdf_dict_put_array(ctx, enc, PDF_NAME(Differences), 2);
    pdf_array_push_int(ctx, diff, 65);
    pdf_array_push_name(ctx, diff, "g0");
    pdf_dict_put_int(ctx, font, PDF_NAME(FirstChar), 65);
    pdf_dict_put_int(ctx, font, PDF_NAME(LastChar), 65);
    pdf_obj* widths = pdf_dict_put_array(ctx, font, PDF_NAME(Widths), 1);
    pdf_array_push_int(ctx, widths, 1000);
    pdf_obj* fres = pdf_dict_put_dict(ctx, font, PDF_NAME(Resources), 1);
    putIn(ctx, fres, PDF_NAME(XObject), "Im0", img);
    putIn(ctx, res, PDF_NAME(Font), "F0", font);
    pdf_drop_obj(ctx, font);
    pdf_drop_obj(ctx, proc);
    pdf_drop_obj(ctx, img);
    return "BT /F0 200 Tf 100 300 Td (A) Tj ET";
}

// One placement of the red image at x 100..300, y 300..450.
std::string singleImage(fz_context* ctx, pdf_document* doc, pdf_obj* res, int)
{
    pdf_obj* img = addRedImage(ctx, doc);
    putIn(ctx, res, PDF_NAME(XObject), "Im0", img);
    pdf_drop_obj(ctx, img);
    return "q 200 0 0 150 100 300 cm /Im0 Do Q";
}

// --- ground truth ------------------------------------------------------------

// Image objects in the file whose every pixel is still the original red.
int untouchedRedImages(MuPdfContext& mc, const std::string& path)
{
    int n = 0;
    mc.execute([&](fz_context* ctx) {
        pdf_document* doc = pdf_open_document(ctx, path.c_str());
        fz_try(ctx) {
            const int len = pdf_xref_len(ctx, doc);
            for (int i = 1; i < len; ++i) {
                pdf_obj* o = pdf_new_indirect(ctx, doc, i, 0);
                fz_image* im = nullptr;
                fz_pixmap* pix = nullptr;
                fz_var(im);
                fz_var(pix);
                fz_try(ctx) {
                    if (pdf_is_dict(ctx, o) &&
                        pdf_name_eq(ctx, pdf_dict_get(ctx, o, PDF_NAME(Subtype)), PDF_NAME(Image))) {
                        im = pdf_load_image(ctx, doc, o);
                        pix = fz_get_pixmap_from_image(ctx, im, nullptr, nullptr, nullptr, nullptr);
                        if (pix->n >= 3) {
                            bool allRed = pix->w > 0 && pix->h > 0;
                            for (int y = 0; y < pix->h && allRed; ++y) {
                                const unsigned char* row = pix->samples + static_cast<size_t>(y) * pix->stride;
                                for (int x = 0; x < pix->w && allRed; ++x) {
                                    const unsigned char* p = row + static_cast<size_t>(x) * pix->n;
                                    if (p[0] < 200 || p[1] > 60 || p[2] > 60) allRed = false;
                                }
                            }
                            if (allRed) ++n;
                        }
                    }
                }
                fz_always(ctx) {
                    fz_drop_pixmap(ctx, pix);
                    fz_drop_image(ctx, im);
                    pdf_drop_obj(ctx, o);
                }
                fz_catch(ctx) {
                    fz_rethrow_if(ctx, FZ_ERROR_SYSTEM);
                    fz_report_error(ctx);
                }
            }
        }
        fz_always(ctx) pdf_drop_document(ctx, doc);
        fz_catch(ctx) fz_rethrow(ctx);
    });
    return n;
}

// --- the engine-level fixture ------------------------------------------------

class RedactionUnremovedContent : public ::testing::Test {
protected:
    void SetUp() override
    {
        ASSERT_TRUE(tmp_.isValid());
        ctx_ = std::make_shared<MuPdfContext>();
        redact_ = std::make_unique<RedactionManager>(ctx_);
    }

    std::string path(const char* name) const { return tmp_.filePath(QString::fromLatin1(name)).toStdString(); }

    // Builds the file, puts `marks` (fitz space) on `markPage`, applies the way
    // the UI does (no external rewrite), saves to out_ and returns the result.
    RedactionApplyResult apply(int pages, const PageFill& fill, const std::vector<QRectF>& marks,
                               int markPage = 0, RedactionApplyOptions options = {})
    {
        const std::string in = path("in.pdf");
        out_ = path("out.pdf");
        buildPdf(*ctx_, in, pages, fill);
        auto doc = Document::open(ctx_, in);
        EXPECT_NE(doc, nullptr);
        if (!doc) return {};
        {
            auto page = doc->page(markPage);
            for (const QRectF& r : marks) redact_->createRedactionMark(page.get(), r);
        }
        options.rewriteDocument = false;
        RedactionApplyResult r = redact_->applyAllRedactions(doc.get(), options);
        EXPECT_TRUE(r.success) << r.errorMessage;
        doc->saveAs(out_);
        return r;
    }

    static int count(const RedactionApplyResult& r, Kind k)
    {
        int n = 0;
        for (const auto& u : r.unredacted) n += u.kind == k ? 1 : 0;
        return n;
    }

    static std::string dump(const RedactionApplyResult& r)
    {
        std::string s;
        for (const auto& u : r.unredacted) s += "\n  " + pdfe::redaction::describeUnredactedContent(u);
        return s.empty() ? std::string(" (none)") : s;
    }

    QTemporaryDir tmp_;
    std::shared_ptr<MuPdfContext> ctx_;
    std::unique_ptr<RedactionManager> redact_;
    std::string out_;
};

}  // namespace

// --- GitHub #455 ---------------------------------------------------------------

TEST_F(RedactionUnremovedContent, AnImageInsideATilingPatternUnderAMarkIsReported)
{
    const auto r = apply(1, tilingPattern, {fitzRect(100, 400, 160, 450)});
    EXPECT_EQ(count(r, Kind::TilingPatternImage), 1) << dump(r);
    ASSERT_FALSE(r.unredacted.empty());
    EXPECT_EQ(r.unredacted[0].pageIndex, 0);
    EXPECT_GE(untouchedRedImages(*ctx_, out_), 1)
        << "ground truth: the pattern's image should still be in the saved file, unredacted";
}

TEST_F(RedactionUnremovedContent, AnImageInsideASoftMaskGroupUnderAMarkIsReported)
{
    const auto r = apply(1, softMaskGroup, {fitzRect(100, 400, 160, 450)});
    EXPECT_EQ(count(r, Kind::SoftMaskGroupImage), 1) << dump(r);
    EXPECT_GE(untouchedRedImages(*ctx_, out_), 1)
        << "ground truth: the soft-mask group's image should still be in the saved file, unredacted";
}

TEST_F(RedactionUnremovedContent, AnImageDrawnByAType3GlyphUnderAMarkIsReported)
{
    const auto r = apply(1, type3Glyph, {fitzRect(150, 350, 200, 400)});
    EXPECT_EQ(count(r, Kind::Type3GlyphImage), 1) << dump(r);
    EXPECT_GE(untouchedRedImages(*ctx_, out_), 1)
        << "ground truth: the glyph's image should still be in the saved file, unredacted";
}

TEST_F(RedactionUnremovedContent, AnImageInsideAPatternUsedForStrokingIsReported)
{
    // The same pattern, painted by a 40 pt wide stroke along the rectangle's
    // edges instead of a fill: the left edge runs through the mark.
    const PageFill fill = [](fz_context* ctx, pdf_document* doc, pdf_obj* res, int page) {
        tilingPattern(ctx, doc, res, page);
        return std::string("/Pattern CS /P0 SCN 40 w 50 300 300 300 re S");
    };
    const auto r = apply(1, fill, {fitzRect(40, 400, 60, 450)});
    EXPECT_EQ(count(r, Kind::TilingPatternImage), 1) << dump(r);
    EXPECT_GE(untouchedRedImages(*ctx_, out_), 1)
        << "ground truth: the stroke pattern's image should still be in the saved file, unredacted";
}

TEST_F(RedactionUnremovedContent, AMarkThatMissesThePatternGivesNoWarning)
{
    // The pattern fills x 50..350, y 300..600; the mark is far below it.
    const auto r = apply(1, tilingPattern, {fitzRect(400, 50, 450, 100)});
    EXPECT_TRUE(r.unredacted.empty()) << dump(r);
}

// --- GitHub #456 ---------------------------------------------------------------

TEST_F(RedactionUnremovedContent, AnImageDrawnTwiceOnThePageIsReported)
{
    const PageFill fill = [](fz_context* ctx, pdf_document* doc, pdf_obj* res, int) {
        pdf_obj* img = addRedImage(ctx, doc);
        putIn(ctx, res, PDF_NAME(XObject), "Im0", img);
        pdf_drop_obj(ctx, img);
        return std::string("q 200 0 0 150 50 500 cm /Im0 Do Q q 200 0 0 150 350 100 cm /Im0 Do Q");
    };
    const auto r = apply(1, fill, {fitzRect(50, 600, 110, 650)});
    ASSERT_EQ(count(r, Kind::SharedImage), 1) << dump(r);
    const UnredactedContent& u = r.unredacted[0];
    EXPECT_EQ(u.pageIndex, 0);
    EXPECT_GT(u.imageObject, 0);
    EXPECT_EQ(u.otherPlacements, 1);
    EXPECT_EQ(u.otherPages, std::vector<int>({0}));
    EXPECT_GE(untouchedRedImages(*ctx_, out_), 1)
        << "ground truth: the other placement should still draw the original image";
}

TEST_F(RedactionUnremovedContent, AnImageSharedWithAnotherPageIsReported)
{
    pdf_obj* shared = nullptr;
    const PageFill fill = [&shared](fz_context* ctx, pdf_document* doc, pdf_obj* res, int page) {
        if (!shared) shared = addRedImage(ctx, doc);
        putIn(ctx, res, PDF_NAME(XObject), "Im0", shared);
        if (page == 1) {
            pdf_drop_obj(ctx, shared);
            shared = nullptr;
        }
        return std::string("q 200 0 0 150 100 300 cm /Im0 Do Q");
    };
    const auto r = apply(2, fill, {fitzRect(100, 400, 160, 450)});
    ASSERT_EQ(count(r, Kind::SharedImage), 1) << dump(r);
    EXPECT_EQ(r.unredacted[0].pageIndex, 0);
    EXPECT_EQ(r.unredacted[0].otherPlacements, 1);
    EXPECT_EQ(r.unredacted[0].otherPages, std::vector<int>({1}));
    EXPECT_GE(untouchedRedImages(*ctx_, out_), 1)
        << "ground truth: page 2 should still draw the original image";
}

TEST_F(RedactionUnremovedContent, AnImageInASharedFormOnTwoPagesIsReported)
{
    pdf_obj* form = nullptr;
    const PageFill fill = [&form](fz_context* ctx, pdf_document* doc, pdf_obj* res, int page) {
        if (!form) {
            pdf_obj* img = addRedImage(ctx, doc);
            pdf_obj* fres = pdf_new_dict(ctx, doc, 1);
            putIn(ctx, fres, PDF_NAME(XObject), "Im0", img);
            form = addForm(ctx, doc, "q 200 0 0 150 100 300 cm /Im0 Do Q", fres, false);
            pdf_drop_obj(ctx, fres);
            pdf_drop_obj(ctx, img);
        }
        putIn(ctx, res, PDF_NAME(XObject), "Fm0", form);
        if (page == 1) {
            pdf_drop_obj(ctx, form);
            form = nullptr;
        }
        return std::string("/Fm0 Do");
    };
    const auto r = apply(2, fill, {fitzRect(100, 400, 160, 450)});
    ASSERT_EQ(count(r, Kind::SharedImage), 1) << dump(r);
    EXPECT_EQ(r.unredacted[0].otherPages, std::vector<int>({1}));
    EXPECT_GE(untouchedRedImages(*ctx_, out_), 1)
        << "ground truth: page 2's copy of the form should still draw the original image";
}

TEST_F(RedactionUnremovedContent, AMarkWhoseImageMethodIsNoneDoesNotReportTheSharedImage)
{
    // The user chose to leave images alone: nothing is claimed, so nothing is
    // reported.
    const PageFill fill = [](fz_context* ctx, pdf_document* doc, pdf_obj* res, int) {
        pdf_obj* img = addRedImage(ctx, doc);
        putIn(ctx, res, PDF_NAME(XObject), "Im0", img);
        pdf_drop_obj(ctx, img);
        return std::string("q 200 0 0 150 50 500 cm /Im0 Do Q q 200 0 0 150 350 100 cm /Im0 Do Q");
    };
    RedactionApplyOptions o;
    o.imageMethod = RedactionImageMethod::None;
    const auto r = apply(1, fill, {fitzRect(50, 600, 110, 650)}, 0, o);
    EXPECT_TRUE(r.unredacted.empty()) << dump(r);
}

// --- when the check itself cannot run --------------------------------------------

namespace {

void failPageZero(int pageIndex)
{
    if (pageIndex == 0) throw std::runtime_error("injected check failure");
}

struct CheckHookGuard {
    explicit CheckHookGuard(RedactionManager::UnredactableCheckHook h)
        : prev(RedactionManager::setUnredactableCheckHookForTesting(h)) {}
    ~CheckHookGuard() { RedactionManager::setUnredactableCheckHookForTesting(prev); }
    RedactionManager::UnredactableCheckHook prev;
};

}  // namespace

TEST_F(RedactionUnremovedContent, ACheckThatFailsIsReportedAsNotCheckedAndTheApplyStillSucceeds)
{
    CheckHookGuard guard(&failPageZero);
    const auto r = apply(1, tilingPattern, {fitzRect(100, 400, 160, 450)});
    ASSERT_TRUE(r.success) << "the apply must not fail because the check did";
    ASSERT_EQ(r.unredacted.size(), 1u) << dump(r);
    EXPECT_EQ(r.unredacted[0].kind, Kind::NotChecked) << dump(r);
    EXPECT_EQ(r.unredacted[0].pageIndex, 0);
    EXPECT_NE(r.unredacted[0].detail.find("injected check failure"), std::string::npos) << dump(r);
    EXPECT_EQ(count(r, Kind::TilingPatternImage), 0) << "a failed check cannot also have found something";
}

TEST_F(RedactionUnremovedContent, AScanThatRunsOutOfBudgetErrsTowardsTheWarning)
{
    // A Type 3 glyph that draws a chain of image-FREE forms, each drawing the
    // next one four times, eight deep: 4^8 = 65536 Do's to walk. The scan's
    // budget runs out first; running out must answer "draws an image" (warn),
    // never "no image" (stay silent), and the scan must end.
    const PageFill fill = [](fz_context* ctx, pdf_document* doc, pdf_obj* res, int page) {
        pdf_obj* next = nullptr;
        for (int level = 0; level < 8; ++level) {
            pdf_obj* fres = pdf_new_dict(ctx, doc, 1);
            std::string body = "0 0 1 1 re f";
            if (next) {
                putIn(ctx, fres, PDF_NAME(XObject), "Fn", next);
                body = "/Fn Do /Fn Do /Fn Do /Fn Do";
            }
            pdf_obj* form = addForm(ctx, doc, body, fres, false);
            pdf_drop_obj(ctx, fres);
            if (next) pdf_drop_obj(ctx, next);
            next = form;
        }
        // The same Type 3 font as type3Glyph, but the glyph draws the chain.
        const std::string content = type3Glyph(ctx, doc, res, page);
        pdf_obj* font = pdf_dict_gets(ctx, pdf_dict_get(ctx, res, PDF_NAME(Font)), "F0");
        pdf_obj* fres = pdf_dict_get(ctx, font, PDF_NAME(Resources));
        putIn(ctx, fres, PDF_NAME(XObject), "Im0", next);  // Im0 is now the form chain
        pdf_drop_obj(ctx, next);
        return content;
    };
    const auto r = apply(1, fill, {fitzRect(150, 350, 200, 400)});
    EXPECT_EQ(count(r, Kind::Type3GlyphImage), 1)
        << "running out of budget must report, not stay silent" << dump(r);
}

// --- the control ---------------------------------------------------------------

TEST_F(RedactionUnremovedContent, AnOrdinarySingleImageUnderAMarkGivesNoWarning)
{
    // Fully covered: removed, and nothing to report.
    const auto r = apply(1, singleImage, {fitzRect(90, 290, 310, 460)});
    EXPECT_TRUE(r.unredacted.empty()) << dump(r);
    EXPECT_EQ(untouchedRedImages(*ctx_, out_), 0) << "premise: the single image was removed";
}

TEST(RedactionUnremovedContentText, TheDescriptionNamesThePagesAndNeverSaysRemoved)
{
    UnredactedContent shared;
    shared.kind = Kind::SharedImage;
    shared.pageIndex = 0;
    shared.imageObject = 12;
    shared.otherPlacements = 3;
    shared.otherPages = {0, 2};
    const std::string s = pdfe::redaction::describeUnredactedContent(shared);
    EXPECT_NE(s.find("Page 1"), std::string::npos) << s;
    EXPECT_NE(s.find("object 12"), std::string::npos) << s;
    EXPECT_NE(s.find("3 other placement"), std::string::npos) << s;
    EXPECT_NE(s.find("1, 3"), std::string::npos) << s;
    EXPECT_NE(s.find("ORIGINAL, unredacted"), std::string::npos) << s;
    for (Kind k : {Kind::TilingPatternImage, Kind::SoftMaskGroupImage, Kind::Type3GlyphImage, Kind::SharedImage,
                   Kind::NotChecked}) {
        UnredactedContent u = shared;
        u.kind = k;
        const std::string t = pdfe::redaction::describeUnredactedContent(u);
        EXPECT_NE(t.find("Page 1"), std::string::npos) << t;
        // Every "removed" is negated ("NOT removed", "may NOT have been removed").
        for (size_t at = t.find("removed"); at != std::string::npos; at = t.find("removed", at + 1)) {
            const std::string before = t.substr(at >= 16 ? at - 16 : 0, at >= 16 ? 16 : at);
            EXPECT_NE(before.find("NOT"), std::string::npos) << "an un-negated 'removed' in: " << t;
        }
    }
}

// --- the report the user sees (MainWindow > Apply Redactions) ------------------

namespace {

struct Box {
    std::string title;
    std::string text;
};

void settle()
{
    QCoreApplication::processEvents();
    QCoreApplication::processEvents();
}

// Opens `file` in a MainWindow, marks `mark` (fitz space) on page 0 through
// the canvas's command path, triggers Apply Redactions, and answers every
// QMessageBox (Yes, else OK) from inside its own loop, recording it.
std::vector<Box> applyInMainWindow(const std::string& file, const QRectF& mark)
{
    std::vector<Box> boxes;
    pdfe::ui::MainWindow mw;
    settle();
    mw.openFile(QString::fromStdString(file));
    settle();
    EXPECT_NE(mw.documentForTesting(), nullptr);
    if (!mw.documentForTesting()) return boxes;
    EXPECT_TRUE(mw.canvasForTesting()->addRedactionMarkAtPdfRect(0, mark));
    settle();
    auto* apply = mw.findChild<QAction*>(QStringLiteral("applyRedactionsAction"));
    EXPECT_NE(apply, nullptr);
    if (!apply) return boxes;
    QTimer clicker;
    clicker.setInterval(30);
    QObject::connect(&clicker, &QTimer::timeout, [&boxes]() {
        for (QWidget* w : QApplication::topLevelWidgets()) {
            auto* box = qobject_cast<QMessageBox*>(w);
            if (!box || !box->isVisible()) continue;
            QAbstractButton* b = box->button(QMessageBox::Yes);
            if (!b) b = box->button(QMessageBox::Ok);
            if (!b) continue;
            boxes.push_back({box->windowTitle().toStdString(), box->text().toStdString()});
            b->click();
        }
    });
    clicker.start();
    EXPECT_TRUE(apply->isEnabled()) << "premise: the document has a pending redaction";
    apply->trigger();  // MainWindow::onApplyRedactions
    settle();
    clicker.stop();
    return boxes;
}

}  // namespace

TEST(RedactionUnremovedContentReport, ApplyRedactionsWarnsAndNeverCallsTheContentRemoved)
{
    QTemporaryDir tmp;
    ASSERT_TRUE(tmp.isValid());
    MuPdfContext mc;
    const std::string file = tmp.filePath(QStringLiteral("pattern.pdf")).toStdString();
    buildPdf(mc, file, 1, tilingPattern);

    const std::vector<Box> boxes = applyInMainWindow(file, fitzRect(100, 400, 160, 450));
    ASSERT_GE(boxes.size(), 2u) << "premise: the confirmation and the result were both shown";
    const Box& result = boxes.back();
    EXPECT_EQ(result.title, "Redactions Applied — Content Not Removed") << result.text;
    EXPECT_NE(result.text.find("NOT REMOVED"), std::string::npos) << result.text;
    EXPECT_NE(result.text.find("Page 1"), std::string::npos) << result.text;
    EXPECT_NE(result.text.find("tiling pattern"), std::string::npos) << result.text;
    EXPECT_EQ(result.text.find("Successfully"), std::string::npos) << result.text;
    EXPECT_EQ(result.text.find("not recoverable"), std::string::npos) << result.text;
    EXPECT_EQ(QApplication::activeModalWidget(), nullptr) << "a modal was left up";
}

TEST(RedactionUnremovedContentReport, ACheckThatFailsIsShownAsNotCheckedNotAsVerified)
{
    QTemporaryDir tmp;
    ASSERT_TRUE(tmp.isValid());
    MuPdfContext mc;
    const std::string file = tmp.filePath(QStringLiteral("unchecked.pdf")).toStdString();
    buildPdf(mc, file, 1, singleImage);

    CheckHookGuard guard(&failPageZero);
    const std::vector<Box> boxes = applyInMainWindow(file, fitzRect(90, 290, 310, 460));
    ASSERT_GE(boxes.size(), 2u) << "premise: the confirmation and the result were both shown";
    const Box& result = boxes.back();
    EXPECT_EQ(result.title, "Redactions Applied — Content Not Removed") << result.text;
    EXPECT_NE(result.text.find("could not be checked"), std::string::npos) << result.text;
    EXPECT_EQ(result.text.find("Successfully"), std::string::npos) << result.text;
    EXPECT_EQ(result.text.find("not recoverable"), std::string::npos) << result.text;
}

TEST(RedactionUnremovedContentReport, AnOrdinaryImageGivesTheUsualReport)
{
    QTemporaryDir tmp;
    ASSERT_TRUE(tmp.isValid());
    MuPdfContext mc;
    const std::string file = tmp.filePath(QStringLiteral("single.pdf")).toStdString();
    buildPdf(mc, file, 1, singleImage);

    const std::vector<Box> boxes = applyInMainWindow(file, fitzRect(90, 290, 310, 460));
    ASSERT_GE(boxes.size(), 2u) << "premise: the confirmation and the result were both shown";
    const Box& result = boxes.back();
    EXPECT_EQ(result.title.find("Content Not Removed"), std::string::npos) << result.title;
    EXPECT_EQ(result.text.find("NOT REMOVED"), std::string::npos) << result.text;
    EXPECT_NE(result.text.find("Successfully applied"), std::string::npos) << result.text;
}
