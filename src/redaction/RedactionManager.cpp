#include "RedactionManager.h"
#include "RedactionScrubber.h"
#include "core/MuPdfContext.h"
#include "core/Document.h"
#include "core/Page.h"
#include "core/QpdfWrapper.h"
// core/AtomicFileReplace.h is deliberately NOT included any more (WIN-87
// site #3, phase-57). This file used to reach for atomicReplaceFileWithRetry
// and, briefly, for openDenyWriteReadStream/StagingFile directly. The whole
// staging lifecycle now lives in Document::saveThroughExternalRewrite, and
// leaving the header included would keep the path-based primitive exactly one
// already-present #include away from being reached for again.
#include "core/Error.h"
#include "image/ImagePlacementScanner.h"

#include <mupdf/fitz.h>
#include <mupdf/pdf.h>

#include <cstdio>
#include <cstring>
#include <random>
#include <stdexcept>
#include <filesystem>
#include <system_error>
#include <set>
#include <utility>
#include <atomic>

namespace pdfe::redaction {

// Helper: Get the nth annotation from a page (only Redact type)
static pdf_annot* getNthRedactAnnot(fz_context* ctx, pdf_page* page, int targetIndex) {
    pdf_annot* annot = pdf_first_annot(ctx, page);
    int idx = 0;
    while (annot) {
        if (idx == targetIndex) {
            if (pdf_annot_type(ctx, annot) != PDF_ANNOT_REDACT) {
                return nullptr;  // Index exists but isn't a redaction
            }
            return annot;
        }
        annot = pdf_next_annot(ctx, annot);
        idx++;
    }
    return nullptr;
}

// Helper: Get any annotation by index
static pdf_annot* getNthAnnot(fz_context* ctx, pdf_page* page, int targetIndex) {
    pdf_annot* annot = pdf_first_annot(ctx, page);
    for (int i = 0; i < targetIndex && annot; i++) {
        annot = pdf_next_annot(ctx, annot);
    }
    return annot;
}

// --- Per-mark method overrides (GitHub #441) --------------------------------
//
// RedactionData::imageMethod / textMethod / lineArtMethod are stored on the
// mark's annotation dictionary under kMarkOptionsKey, as names, together with
// a token that identifies this process (sessionToken). They are read back,
// and honoured when the mark is applied, only when the token matches. A
// value found in a file therefore never counts: a document cannot carry
// marks that quietly leave their content in place when the user applies
// them (for example an image method of None under a black box). A mark made
// in an earlier session is applied with the RedactionApplyOptions methods.
static constexpr const char* kMarkOptionsKey = "PDFEMarkOptions";

// 128 random bits, hex, made once per process. Called OUTSIDE the MuPDF
// guarded regions (it builds a std::string); the regions get the C string.
static const std::string& sessionToken() {
    static const std::string token = [] {
        std::random_device rd;
        std::string t;
        static const char* hex = "0123456789abcdef";
        for (int i = 0; i < 4; ++i) {
            const unsigned v = static_cast<unsigned>(rd());
            for (int k = 0; k < 8; ++k) t.push_back(hex[(v >> (4 * k)) & 0xF]);
        }
        return t;
    }();
    return token;
}

static const char* imageMethodName(RedactionImageMethod m) {
    switch (m) {
        case RedactionImageMethod::None:                  return "None";
        case RedactionImageMethod::Remove:                return "Remove";
        case RedactionImageMethod::Pixels:                return "Pixels";
        case RedactionImageMethod::RemoveUnlessInvisible: return "RemoveUnlessInvisible";
    }
    return "Pixels";
}

static const char* textMethodName(RedactionTextMethod m) {
    return m == RedactionTextMethod::None ? "None" : "Remove";
}

static const char* lineArtMethodName(RedactionLineArtMethod m) {
    switch (m) {
        case RedactionLineArtMethod::None:            return "None";
        case RedactionLineArtMethod::RemoveIfCovered: return "RemoveIfCovered";
        case RedactionLineArtMethod::RemoveIfTouched: return "RemoveIfTouched";
    }
    return "RemoveIfCovered";
}

// The override dictionary of a mark, or null when it has none or it was not
// written in this session.
static pdf_obj* sessionMarkOptions(fz_context* ctx, pdf_obj* annotObj, const char* token) {
    pdf_obj* o = pdf_dict_gets(ctx, annotObj, kMarkOptionsKey);
    if (!pdf_is_dict(ctx, o)) return nullptr;
    pdf_obj* t = pdf_dict_gets(ctx, o, "Session");
    if (!pdf_is_string(ctx, t) || std::strcmp(pdf_to_str_buf(ctx, t), token) != 0) return nullptr;
    return o;
}

// True when `v` is the name `name`.
static bool isName(fz_context* ctx, pdf_obj* v, const char* name) {
    return pdf_is_name(ctx, v) && std::strcmp(pdf_to_name(ctx, v), name) == 0;
}

// Reads the overrides of a mark into `data` (only the ones present).
static void readMarkOverrides(fz_context* ctx, pdf_obj* annotObj, const char* token, RedactionData& data) {
    pdf_obj* o = sessionMarkOptions(ctx, annotObj, token);
    if (!o) return;
    pdf_obj* v = pdf_dict_gets(ctx, o, "Image");
    for (RedactionImageMethod m : {RedactionImageMethod::None, RedactionImageMethod::Remove,
                                   RedactionImageMethod::Pixels, RedactionImageMethod::RemoveUnlessInvisible})
        if (isName(ctx, v, imageMethodName(m))) data.imageMethod = m;
    v = pdf_dict_gets(ctx, o, "Text");
    for (RedactionTextMethod m : {RedactionTextMethod::Remove, RedactionTextMethod::None})
        if (isName(ctx, v, textMethodName(m))) data.textMethod = m;
    v = pdf_dict_gets(ctx, o, "LineArt");
    for (RedactionLineArtMethod m : {RedactionLineArtMethod::None, RedactionLineArtMethod::RemoveIfCovered,
                                     RedactionLineArtMethod::RemoveIfTouched})
        if (isName(ctx, v, lineArtMethodName(m))) data.lineArtMethod = m;
}

// Writes the overrides that are set (removes the key when none is).
static void writeMarkOverrides(fz_context* ctx, pdf_document* doc, pdf_obj* annotObj, const char* token,
                               const RedactionData& data) {
    if (!data.imageMethod && !data.textMethod && !data.lineArtMethod) {
        pdf_dict_dels(ctx, annotObj, kMarkOptionsKey);
        return;
    }
    pdf_obj* o = pdf_dict_puts_dict(ctx, annotObj, kMarkOptionsKey, 4);
    pdf_dict_puts_drop(ctx, o, "Session", pdf_new_string(ctx, token, std::strlen(token)));
    if (data.imageMethod)
        pdf_dict_puts_drop(ctx, o, "Image", pdf_new_name(ctx, imageMethodName(*data.imageMethod)));
    if (data.textMethod)
        pdf_dict_puts_drop(ctx, o, "Text", pdf_new_name(ctx, textMethodName(*data.textMethod)));
    if (data.lineArtMethod)
        pdf_dict_puts_drop(ctx, o, "LineArt", pdf_new_name(ctx, lineArtMethodName(*data.lineArtMethod)));
    (void)doc;
}

// Helper: Read redaction data from a MuPDF redaction annotation
static RedactionData readRedactionData(fz_context* ctx, pdf_annot* annot, int pageIndex, int annotIndex,
                                       const char* token) {
    RedactionData data;
    data.pageIndex = pageIndex;
    data.annotIndex = annotIndex;

    // Bounding rectangle
    fz_rect r = pdf_bound_annot(ctx, annot);
    data.rect = QRectF(r.x0, r.y0, r.x1 - r.x0, r.y1 - r.y0);

    // Interior color (fill color for redaction box)
    // Note: MuPDF's pdf_annot_has_interior_color() throws for Redact annotations,
    // so we access the IC dict entry directly.
    pdf_obj* annotObjIC = pdf_annot_obj(ctx, annot);
    pdf_obj* icObj = pdf_dict_get(ctx, annotObjIC, PDF_NAME(IC));
    if (icObj && pdf_is_array(ctx, icObj)) {
        int n = pdf_array_len(ctx, icObj);
        if (n >= 3) {
            float red   = pdf_array_get_real(ctx, icObj, 0);
            float green = pdf_array_get_real(ctx, icObj, 1);
            float blue  = pdf_array_get_real(ctx, icObj, 2);
            data.fillColor = QColor::fromRgbF(red, green, blue);
        }
    }

    // Overlay text via dict-level access
    pdf_obj* annotObj = pdf_annot_obj(ctx, annot);
    pdf_obj* overlayObj = pdf_dict_gets(ctx, annotObj, "OverlayText");
    if (overlayObj) {
        const char* text = pdf_to_text_string(ctx, overlayObj);
        if (text) {
            data.overlayText = text;
        }
    }

    readMarkOverrides(ctx, annotObj, token, data);

    return data;
}

// Helper: Convert our enum to MuPDF enum
static int toMuPdfImageMethod(RedactionImageMethod method) {
    switch (method) {
        case RedactionImageMethod::None:                 return PDF_REDACT_IMAGE_NONE;
        case RedactionImageMethod::Remove:               return PDF_REDACT_IMAGE_REMOVE;
        case RedactionImageMethod::Pixels:               return PDF_REDACT_IMAGE_PIXELS;
        case RedactionImageMethod::RemoveUnlessInvisible: return PDF_REDACT_IMAGE_REMOVE_UNLESS_INVISIBLE;
        default:                                         return PDF_REDACT_IMAGE_REMOVE;
    }
}

static int toMuPdfLineArt(RedactionLineArtMethod method) {
    switch (method) {
        case RedactionLineArtMethod::None:            return PDF_REDACT_LINE_ART_NONE;
        case RedactionLineArtMethod::RemoveIfCovered: return PDF_REDACT_LINE_ART_REMOVE_IF_COVERED;
        case RedactionLineArtMethod::RemoveIfTouched: return PDF_REDACT_LINE_ART_REMOVE_IF_TOUCHED;
        default:                                      return PDF_REDACT_LINE_ART_REMOVE_IF_COVERED;
    }
}

static int toMuPdfText(RedactionTextMethod method) {
    switch (method) {
        case RedactionTextMethod::Remove: return PDF_REDACT_TEXT_REMOVE;
        case RedactionTextMethod::None:   return PDF_REDACT_TEXT_NONE;
        default:                          return PDF_REDACT_TEXT_REMOVE;
    }
}

// The MuPDF options one mark is applied with: its own (session) overrides
// where set, the apply options otherwise. Plain C data: built inside the
// MuPDF guarded regions.
static pdf_redact_options markRedactOptions(fz_context* ctx, pdf_obj* annotObj, const char* token,
                                            const RedactionApplyOptions& options) {
    pdf_redact_options opts;
    std::memset(&opts, 0, sizeof opts);
    opts.black_boxes = options.blackBoxes ? 1 : 0;
    opts.image_method = toMuPdfImageMethod(options.imageMethod);
    opts.line_art = toMuPdfLineArt(options.lineArtMethod);
    opts.text = toMuPdfText(options.textMethod);
    pdf_obj* o = sessionMarkOptions(ctx, annotObj, token);
    if (!o) return opts;
    pdf_obj* v = pdf_dict_gets(ctx, o, "Image");
    for (RedactionImageMethod m : {RedactionImageMethod::None, RedactionImageMethod::Remove,
                                   RedactionImageMethod::Pixels, RedactionImageMethod::RemoveUnlessInvisible})
        if (isName(ctx, v, imageMethodName(m)))
            opts.image_method = toMuPdfImageMethod(m);
    v = pdf_dict_gets(ctx, o, "Text");
    for (RedactionTextMethod m : {RedactionTextMethod::Remove, RedactionTextMethod::None})
        if (isName(ctx, v, textMethodName(m)))
            opts.text = toMuPdfText(m);
    v = pdf_dict_gets(ctx, o, "LineArt");
    for (RedactionLineArtMethod m : {RedactionLineArtMethod::None, RedactionLineArtMethod::RemoveIfCovered,
                                     RedactionLineArtMethod::RemoveIfTouched})
        if (isName(ctx, v, lineArtMethodName(m)))
            opts.line_art = toMuPdfLineArt(m);
    return opts;
}

static bool sameRedactOptions(const pdf_redact_options& a, const pdf_redact_options& b) {
    return a.black_boxes == b.black_boxes && a.image_method == b.image_method &&
           a.line_art == b.line_art && a.text == b.text;
}

// Pimpl implementation
class RedactionManager::Impl {
public:
    std::shared_ptr<pdfe::core::MuPdfContext> context;

    explicit Impl(std::shared_ptr<pdfe::core::MuPdfContext> ctx)
        : context(std::move(ctx)) {}

    pdf_page* getPdfPage(const pdfe::core::Page* page) {
        fz_page* fzPage = page->fzPage();
        return context->executeReturn<pdf_page*>([fzPage](fz_context* ctx) {
            return pdf_page_from_fz_page(ctx, fzPage);
        });
    }

    pdf_document* getPdfDoc(fz_document* fzDoc) {
        return context->executeReturn<pdf_document*>([fzDoc](fz_context* ctx) {
            return pdf_document_from_fz_document(ctx, fzDoc);
        });
    }
};

// --- RedactionManager public methods ---

RedactionManager::RedactionManager(std::shared_ptr<pdfe::core::MuPdfContext> ctx)
    : pImpl(std::make_unique<Impl>(std::move(ctx))) {}

RedactionManager::~RedactionManager() = default;

RedactionManager::RedactionManager(RedactionManager&&) noexcept = default;
RedactionManager& RedactionManager::operator=(RedactionManager&&) noexcept = default;

RedactionData RedactionManager::createRedactionMark(
    const pdfe::core::Page* page,
    QRectF rect
) {
    if (!page) {
        throw std::invalid_argument("Page cannot be null");
    }

    pdf_page* pdfPage = pImpl->getPdfPage(page);
    int pageIndex = page->index();
    int newAnnotIndex = 0;

    pImpl->context->execute([&](fz_context* ctx) {
        // Create a Redact annotation
        pdf_annot* annot = pdf_create_annot(
            ctx, pdfPage, PDF_ANNOT_REDACT
        );

        // Set bounding rectangle
        fz_rect r = {
            static_cast<float>(rect.left()),
            static_cast<float>(rect.top()),
            static_cast<float>(rect.right()),
            static_cast<float>(rect.bottom())
        };
        pdf_set_annot_rect(ctx, annot, r);

        // Set default interior color (black fill) via dict-level IC entry
        // (pdf_set_annot_interior_color rejects Redact annotations)
        pdf_obj* annotObj = pdf_annot_obj(ctx, annot);
        pdf_obj* icArr = pdf_new_array(ctx, pdfPage->doc, 3);
        pdf_array_push_real(ctx, icArr, 0.0f);
        pdf_array_push_real(ctx, icArr, 0.0f);
        pdf_array_push_real(ctx, icArr, 0.0f);
        pdf_dict_put(ctx, annotObj, PDF_NAME(IC), icArr);

        // Set the annotation border color to red (visual indicator for marks)
        float red[3] = {1.0f, 0.0f, 0.0f};
        pdf_set_annot_color(ctx, annot, 3, red);

        pdf_update_annot(ctx, annot);

        // Manually generate appearance stream with filled rectangle.
        // MuPDF does not auto-generate filled appearance for Redact annotations.
        fz_rect annotRect = pdf_annot_rect(ctx, annot);
        float w = annotRect.x1 - annotRect.x0;
        float h = annotRect.y1 - annotRect.y0;

        // Build appearance stream: black fill + red border
        char apBuf[256];
        snprintf(apBuf, sizeof(apBuf),
            "q 0 0 0 rg 0 0 %g %g re f "   // black filled rect
            "1 0 0 RG 1 w 0 0 %g %g re S "  // red border
            "Q",
            static_cast<double>(w), static_cast<double>(h),
            static_cast<double>(w), static_cast<double>(h));

        fz_buffer* apBufObj = fz_new_buffer_from_copied_data(ctx,
            reinterpret_cast<const unsigned char*>(apBuf),
            strlen(apBuf));

        fz_rect apBbox = {0, 0, w, h};
        pdf_set_annot_appearance(ctx, annot, "N", nullptr,
            fz_make_matrix(1, 0, 0, 1, annotRect.x0, annotRect.y0),
            apBbox, nullptr, apBufObj);
        fz_drop_buffer(ctx, apBufObj);

        // Find the index of the newly created annotation
        pdf_annot* current = pdf_first_annot(ctx, pdfPage);
        int index = 0;
        while (current) {
            if (current == annot) {
                newAnnotIndex = index;
                break;
            }
            current = pdf_next_annot(ctx, current);
            index++;
        }
    });

    return getRedactionMark(page, newAnnotIndex);
}

RedactionData RedactionManager::deleteRedactionMark(
    const pdfe::core::Page* page,
    int annotIndex
) {
    if (!page) {
        throw std::invalid_argument("Page cannot be null");
    }

    pdf_page* pdfPage = pImpl->getPdfPage(page);

    // Get data before deletion (for undo)
    RedactionData data = getRedactionMark(page, annotIndex);

    pImpl->context->execute([&](fz_context* ctx) {
        pdf_annot* annot = getNthAnnot(ctx, pdfPage, annotIndex);
        if (!annot) {
            fz_throw(ctx, FZ_ERROR_ARGUMENT, "Annotation index out of range");
        }
        if (pdf_annot_type(ctx, annot) != PDF_ANNOT_REDACT) {
            fz_throw(ctx, FZ_ERROR_ARGUMENT, "Annotation is not a redaction mark");
        }
        pdf_delete_annot(ctx, pdfPage, annot);
    });

    return data;
}

int RedactionManager::restoreRedactionMark(
    const pdfe::core::Page* page,
    const RedactionData& data
) {
    if (!page) {
        throw std::invalid_argument("Page cannot be null");
    }

    pdf_page* pdfPage = pImpl->getPdfPage(page);
    int newAnnotIndex = 0;
    const char* token = sessionToken().c_str();

    pImpl->context->execute([&](fz_context* ctx) {
        // Re-create the redaction annotation
        pdf_annot* annot = pdf_create_annot(
            ctx, pdfPage, PDF_ANNOT_REDACT
        );

        // Set bounding rectangle
        fz_rect r = {
            static_cast<float>(data.rect.left()),
            static_cast<float>(data.rect.top()),
            static_cast<float>(data.rect.right()),
            static_cast<float>(data.rect.bottom())
        };
        pdf_set_annot_rect(ctx, annot, r);

        // Set interior color (fill color) via dict-level IC entry
        pdf_obj* restoreAnnotObj = pdf_annot_obj(ctx, annot);
        pdf_obj* restoreIcArr = pdf_new_array(ctx, pdfPage->doc, 3);
        pdf_array_push_real(ctx, restoreIcArr, static_cast<float>(data.fillColor.redF()));
        pdf_array_push_real(ctx, restoreIcArr, static_cast<float>(data.fillColor.greenF()));
        pdf_array_push_real(ctx, restoreIcArr, static_cast<float>(data.fillColor.blueF()));
        pdf_dict_put(ctx, restoreAnnotObj, PDF_NAME(IC), restoreIcArr);

        // Set border color to red (visual indicator)
        float red[3] = {1.0f, 0.0f, 0.0f};
        pdf_set_annot_color(ctx, annot, 3, red);

        // Set overlay text if present
        if (!data.overlayText.empty()) {
            pdf_obj* annotObj = pdf_annot_obj(ctx, annot);
            pdf_dict_puts(ctx, annotObj, "OverlayText",
                pdf_new_text_string(ctx, data.overlayText.c_str()));
        }

        // The mark's own image / text / line-art methods (GitHub #441).
        writeMarkOverrides(ctx, pdfPage->doc, restoreAnnotObj, token, data);

        pdf_update_annot(ctx, annot);

        // Find the index
        pdf_annot* current = pdf_first_annot(ctx, pdfPage);
        int index = 0;
        while (current) {
            if (current == annot) {
                newAnnotIndex = index;
                break;
            }
            current = pdf_next_annot(ctx, current);
            index++;
        }
    });

    return newAnnotIndex;
}

void RedactionManager::setFillColor(
    const pdfe::core::Page* page,
    int annotIndex,
    QColor color
) {
    if (!page) {
        throw std::invalid_argument("Page cannot be null");
    }

    pdf_page* pdfPage = pImpl->getPdfPage(page);

    pImpl->context->execute([&](fz_context* ctx) {
        pdf_annot* annot = getNthAnnot(ctx, pdfPage, annotIndex);
        if (!annot) {
            fz_throw(ctx, FZ_ERROR_ARGUMENT, "Annotation index out of range");
        }

        // Set IC via dict-level access (pdf_set_annot_interior_color rejects Redact annotations)
        pdf_obj* colorAnnotObj = pdf_annot_obj(ctx, annot);
        pdf_obj* colorIcArr = pdf_new_array(ctx, pdfPage->doc, 3);
        pdf_array_push_real(ctx, colorIcArr, static_cast<float>(color.redF()));
        pdf_array_push_real(ctx, colorIcArr, static_cast<float>(color.greenF()));
        pdf_array_push_real(ctx, colorIcArr, static_cast<float>(color.blueF()));
        pdf_dict_put(ctx, colorAnnotObj, PDF_NAME(IC), colorIcArr);
        pdf_update_annot(ctx, annot);
    });
}

void RedactionManager::setOverlayText(
    const pdfe::core::Page* page,
    int annotIndex,
    const std::string& text
) {
    if (!page) {
        throw std::invalid_argument("Page cannot be null");
    }

    pdf_page* pdfPage = pImpl->getPdfPage(page);

    pImpl->context->execute([&](fz_context* ctx) {
        pdf_annot* annot = getNthAnnot(ctx, pdfPage, annotIndex);
        if (!annot) {
            fz_throw(ctx, FZ_ERROR_ARGUMENT, "Annotation index out of range");
        }

        pdf_obj* annotObj = pdf_annot_obj(ctx, annot);
        if (text.empty()) {
            pdf_dict_dels(ctx, annotObj, "OverlayText");
        } else {
            pdf_dict_puts(ctx, annotObj, "OverlayText",
                pdf_new_text_string(ctx, text.c_str()));
        }
        pdf_update_annot(ctx, annot);
    });
}

void RedactionManager::setRect(
    const pdfe::core::Page* page,
    int annotIndex,
    QRectF rect
) {
    if (!page) {
        throw std::invalid_argument("Page cannot be null");
    }

    pdf_page* pdfPage = pImpl->getPdfPage(page);

    pImpl->context->execute([&](fz_context* ctx) {
        pdf_annot* annot = getNthAnnot(ctx, pdfPage, annotIndex);
        if (!annot) {
            fz_throw(ctx, FZ_ERROR_ARGUMENT, "Annotation index out of range");
        }

        fz_rect r = {
            static_cast<float>(rect.left()),
            static_cast<float>(rect.top()),
            static_cast<float>(rect.right()),
            static_cast<float>(rect.bottom())
        };
        pdf_set_annot_rect(ctx, annot, r);
        pdf_update_annot(ctx, annot);
    });
}

std::vector<RedactionData> RedactionManager::getRedactionMarks(const pdfe::core::Page* page) {
    if (!page) {
        throw std::invalid_argument("Page cannot be null");
    }

    pdf_page* pdfPage = pImpl->getPdfPage(page);
    int pageIndex = page->index();
    std::vector<RedactionData> marks;
    const char* token = sessionToken().c_str();

    pImpl->context->execute([&](fz_context* ctx) {
        pdf_annot* annot = pdf_first_annot(ctx, pdfPage);
        int idx = 0;
        while (annot) {
            if (pdf_annot_type(ctx, annot) == PDF_ANNOT_REDACT) {
                marks.push_back(readRedactionData(ctx, annot, pageIndex, idx, token));
            }
            annot = pdf_next_annot(ctx, annot);
            idx++;
        }
    });

    return marks;
}

RedactionData RedactionManager::getRedactionMark(const pdfe::core::Page* page, int annotIndex) {
    if (!page) {
        throw std::invalid_argument("Page cannot be null");
    }

    pdf_page* pdfPage = pImpl->getPdfPage(page);
    int pageIndex = page->index();
    RedactionData data;
    const char* token = sessionToken().c_str();

    pImpl->context->execute([&](fz_context* ctx) {
        pdf_annot* annot = getNthAnnot(ctx, pdfPage, annotIndex);
        if (!annot) {
            fz_throw(ctx, FZ_ERROR_ARGUMENT, "Annotation index out of range");
        }
        if (pdf_annot_type(ctx, annot) != PDF_ANNOT_REDACT) {
            fz_throw(ctx, FZ_ERROR_ARGUMENT, "Annotation is not a redaction mark");
        }
        data = readRedactionData(ctx, annot, pageIndex, annotIndex, token);
    });

    return data;
}

std::vector<RedactionData> RedactionManager::getAllRedactionMarks(pdfe::core::Document* document) {
    if (!document) {
        throw std::invalid_argument("Document cannot be null");
    }

    std::vector<RedactionData> allMarks;
    int pageCount = document->pageCount();

    for (int i = 0; i < pageCount; i++) {
        auto page = document->page(i);
        auto marks = getRedactionMarks(page.get());
        allMarks.insert(allMarks.end(), marks.begin(), marks.end());
    }

    return allMarks;
}

int RedactionManager::pendingMarkCount(pdfe::core::Document* document) {
    if (!document) {
        throw std::invalid_argument("Document cannot be null");
    }

    int count = 0;
    int pageCount = document->pageCount();

    for (int i = 0; i < pageCount; i++) {
        auto page = document->page(i);
        auto marks = getRedactionMarks(page.get());
        count += static_cast<int>(marks.size());
    }

    return count;
}

std::optional<int> RedactionManager::getRedactionMarkAt(
    const pdfe::core::Page* page,
    QPointF pdfPoint
) {
    if (!page) {
        throw std::invalid_argument("Page cannot be null");
    }

    pdf_page* pdfPage = pImpl->getPdfPage(page);
    std::optional<int> result;

    pImpl->context->execute([&](fz_context* ctx) {
        pdf_annot* annot = pdf_first_annot(ctx, pdfPage);
        int idx = 0;
        while (annot) {
            if (pdf_annot_type(ctx, annot) == PDF_ANNOT_REDACT) {
                fz_rect r = pdf_bound_annot(ctx, annot);
                QRectF rect(r.x0, r.y0, r.x1 - r.x0, r.y1 - r.y0);
                if (rect.contains(pdfPoint)) {
                    // fix-tre-writetarget (sweep Finding 5): on overlapping
                    // redaction marks, select the TOPMOST, i.e. the one drawn
                    // last. Annotations render in array order, so the later
                    // annot is painted on top and is what the user clicked.
                    // The old code returned on the FIRST containing mark (lowest
                    // index), selecting the one underneath. Keep scanning and let
                    // the last match win rather than early-returning the first.
                    result = idx;
                }
            }
            annot = pdf_next_annot(ctx, annot);
            idx++;
        }
    });

    return result;
}

bool RedactionManager::applyPageRedactions(
    const pdfe::core::Page* page,
    const RedactionApplyOptions& options
) {
    if (!page) {
        throw std::invalid_argument("Page cannot be null");
    }

    // Applying redactions is destructive intent: it MUST NOT be persisted via
    // an incremental-append save (which leaves the redacted bytes physically in
    // the file, defeating the redaction). Flag the owning document up front —
    // unconditionally, regardless of pdf_redact_page's return value — so the
    // next save takes the full-rewrite path that scrubs the orphaned objects.
    // markNeedsFullGc (Tier 2) escalates to do_garbage=3 so the redacted
    // objects are fully de-duplicated/collected, not merely unreferenced.
    // Tainting here (not just in applyAllRedactions) covers every caller,
    // including BatchEngine, which calls applyPageRedactions directly.
    if (auto* doc = page->ownerDocument()) {
        // markNeedsFullGc() sets BOTH needsFullGc_ (GC level -> do_garbage=3) AND
        // requiresFullRewrite_ (routing -> never saveIncremental) — see
        // Document::markNeedsFullGc(). So this single call already forces the
        // full-rewrite path that scrubs the redacted bytes; no separate
        // markRequiresFullRewrite() is needed.
        doc->markNeedsFullGc();
    }

    pdf_page* pdfPage = pImpl->getPdfPage(page);
    bool applied = false;

    // --- Confidentiality-surface scrubbing (gaps PDF-60..PDF-66) ------------
    // pdf_redact_page below only clears the page content stream, its images
    // and the redaction annotations. Everything else that can carry the
    // redacted text has to be scrubbed by us, and it has to happen BEFORE the
    // redaction destroys the evidence: the text under each mark is what the
    // document-scoped matching keys on, and the redaction annotations are what
    // identifies the overlapping annotations to remove.
    //
    // These containers are owned by THIS frame — never constructed inside the
    // execute() lambda, whose fz_try/fz_catch is setjmp/longjmp and would skip
    // their destructors.
    std::vector<fz_rect> redactRects;
    std::vector<std::string> redactedWords;
    // The marks whose text is removed (their effective text method is not
    // None, GitHub #441), and the words under them: only those words are
    // blanked from the page content by the residual scrub below, so a mark
    // whose text method is None really leaves its text in place.
    std::vector<fz_rect> textRemoveRects;
    std::vector<std::string> textRemovedWords;
    ScrubStats scrubStats;
    const char* token = sessionToken().c_str();

    const bool wantScrub = options.scrubPageSurfaces || options.scrubDocumentSurfaces
                        || options.fullSanitize;

    if (wantScrub) {
        pImpl->context->execute([&](fz_context* ctx) {
            for (pdf_annot* a = pdf_first_annot(ctx, pdfPage); a;
                 a = pdf_next_annot(ctx, a)) {
                if (pdf_annot_type(ctx, a) == PDF_ANNOT_REDACT) {
                    const fz_rect r = pdf_bound_annot(ctx, a);
                    redactRects.push_back(r);
                    if (markRedactOptions(ctx, pdf_annot_obj(ctx, a), token, options).text != PDF_REDACT_TEXT_NONE)
                        textRemoveRects.push_back(r);
                }
            }
        });
    }

    if (!redactRects.empty()) {
        fz_page* fzPage = page->fzPage();
        pImpl->context->execute([&](fz_context* ctx) {
            collectRedactedWords(ctx, fzPage, redactRects, redactedWords);
        });
        if (textRemoveRects.size() == redactRects.size()) {
            textRemovedWords = redactedWords;
        } else if (!textRemoveRects.empty()) {
            pImpl->context->execute([&](fz_context* ctx) {
                collectRedactedWords(ctx, fzPage, textRemoveRects, textRemovedWords);
            });
        }

        if (options.scrubPageSurfaces) {
            pImpl->context->execute([&](fz_context* ctx) {
                scrubPageScopedSurfaces(ctx, pdfPage->doc, pdfPage, redactRects,
                                        redactedWords, scrubStats);
            });
        }
        if (options.scrubDocumentSurfaces || options.fullSanitize) {
            pImpl->context->execute([&](fz_context* ctx) {
                scrubDocumentScopedSurfaces(ctx, pdfPage->doc, redactedWords,
                                            options.fullSanitize, scrubStats);
            });
        }
    }

    // Each mark is applied with its own methods (GitHub #441): the options'
    // methods, or the mark's own where restoreRedactionMark stored them in
    // this session. MuPDF takes one set of methods per call, so when every
    // mark of the page has the same set the page is redacted in one
    // pdf_redact_page call, as before; otherwise each mark is applied on its
    // own with pdf_apply_redaction, which filters the page for that mark only
    // (text, line art, images and its black box) and removes it.
    //
    // Images (GitHub #440): the default method is Pixels. MuPDF maps the mark
    // through the inverse of the image's full CTM at its Do (rotation, flips,
    // skew, and the crop's unit-square clip do not move the pixels), blanks
    // the covered pixels and the matching soft-mask pixels, writes the
    // result as a NEW image XObject for this page and leaves every other
    // placement (another Do of the name, another page) on the original. An
    // image the mark covers completely is removed. Form XObjects are copied
    // per page before they are filtered. See docs/image-placement-model.md.
    pImpl->context->execute([&](fz_context* ctx) {
        pdf_document* pdfDoc = pdf_page_from_fz_page(ctx, page->fzPage())->doc;

        int marks = 0;
        bool uniform = true;
        pdf_redact_options first;
        std::memset(&first, 0, sizeof first);
        for (pdf_annot* a = pdf_first_annot(ctx, pdfPage); a; a = pdf_next_annot(ctx, a)) {
            if (pdf_annot_type(ctx, a) != PDF_ANNOT_REDACT) continue;
            const pdf_redact_options o = markRedactOptions(ctx, pdf_annot_obj(ctx, a), token, options);
            if (marks == 0) first = o;
            else if (!sameRedactOptions(first, o)) uniform = false;
            ++marks;
        }
        if (marks == 0) return;

        if (uniform) {
            int result = pdf_redact_page(ctx, pdfDoc, pdfPage, &first);
            applied = (result != 0);
            return;
        }
        // One mark at a time. Each call removes the mark it applied, so the
        // first remaining mark is the next one; `marks` bounds the loop.
        for (int k = 0; k < marks; ++k) {
            pdf_annot* target = pdf_first_annot(ctx, pdfPage);
            while (target && pdf_annot_type(ctx, target) != PDF_ANNOT_REDACT)
                target = pdf_next_annot(ctx, target);
            if (!target) break;
            pdf_redact_options o = markRedactOptions(ctx, pdf_annot_obj(ctx, target), token, options);
            if (pdf_apply_redaction(ctx, target, &o)) applied = true;
        }
    });

    // Residual page-content scrub (PDF-61, marked-content half): a redacted
    // word can survive the redaction as a marked-content property —
    // `/Span << /ActualText (secret) >> BDC` — which is not a text-showing
    // operator and so is not what pdf_redact_page removes, yet PDFE's own
    // extractor reads /ActualText. No-op when the content is already clean.
    // Only the words under marks that remove text: a mark whose text method
    // is None keeps its text (GitHub #441).
    if (applied && options.scrubPageSurfaces && !textRemovedWords.empty()) {
        pImpl->context->execute([&](fz_context* ctx) {
            scrubPageContentResiduals(ctx, pdfPage->doc, pdfPage, textRemovedWords,
                                      scrubStats);
        });
    }

    return applied;
}

bool RedactionManager::flattenAnnotations(pdfe::core::Document* document) {
    if (!document) {
        throw std::invalid_argument("Document cannot be null");
    }

    fz_document* fzDoc = document->fzDocument();
    if (!fzDoc) {
        return false;
    }

    bool baked = false;
    pImpl->context->execute([&](fz_context* ctx) {
        pdf_document* pdfDoc = pdf_document_from_fz_document(ctx, fzDoc);
        if (!pdfDoc) {
            fz_throw(ctx, FZ_ERROR_ARGUMENT, "Not a PDF document");
        }
        // bake_annots = 1, bake_widgets = 0: annotations are flattened into
        // page content; form fields are left to FormManager::flattenForm.
        pdf_bake_document(ctx, pdfDoc, 1, 0);
        baked = true;
    });

    // Baking is a destructive structural change (annotation objects are
    // orphaned), so force the full-rewrite save path with do_garbage=3.
    document->markNeedsFullGc();

    return baked;
}

// ===========================================================================
// GitHub #455 / GitHub #456 — content under a mark that the apply cannot remove
// ===========================================================================
//
// Found BEFORE the apply, while the marks exist, and reported afterwards (the
// caller shows it to the user). Nothing here changes the document.
//
// #455. MuPDF's redaction filter reaches images drawn in the page content and
// inside Form XObjects. It does not recurse into a tiling pattern, the
// transparency group of an ExtGState soft mask, or a Type 3 glyph. The page is
// run through a recording device: an image that arrives between begin_tile and
// end_tile, between begin_mask and end_mask, or that is drawn by a Type 3
// glyph whose procedure paints an image, and that lies under an
// image-redacting mark, is reported. For a tile the region tested is the area
// the pattern FILLS on the page (it repeats), not the one cell.
//
// #456. Every image placement in the document is listed with
// placement::scanPage (Form XObjects followed). An image XObject with a
// placement under an image-redacting mark that ALSO has a placement under no
// such mark keeps its original pixels there, by design.
//
// The device keeps only plain C data (fixed arrays, a borrowed pointer to the
// mark rectangles): its callbacks run inside MuPDF's setjmp/longjmp regions,
// where a C++ exception or destructor must never be needed.

namespace {

constexpr int kMaxTileDepth = 32;

struct UnreachableImageDevice {
    fz_device super;
    const fz_rect* marks;
    int markCount;
    fz_rect tiles[kMaxTileDepth];  // areas of the open tiles (outermost first)
    int tileDepth;
    int maskDepth;
    int inTile;
    int inMask;
    int inType3;
    int budget;  // kScanBudget at the start of the page
};

int hitsMark(const UnreachableImageDevice* d, fz_rect r)
{
    if (fz_is_empty_rect(r)) return 0;
    for (int i = 0; i < d->markCount; ++i) {
        if (!fz_is_empty_rect(fz_intersect_rect(r, d->marks[i]))) return 1;
    }
    return 0;
}

void noteImage(fz_context*, fz_device* dev, fz_matrix ctm)
{
    auto* d = reinterpret_cast<UnreachableImageDevice*>(dev);
    if (d->tileDepth > 0) {
        if (hitsMark(d, d->tiles[0])) d->inTile = 1;
    } else if (d->maskDepth > 0) {
        if (hitsMark(d, fz_transform_rect(fz_unit_rect, ctm))) d->inMask = 1;
    }
}

void devFillImage(fz_context* ctx, fz_device* dev, fz_image*, fz_matrix ctm, float, fz_color_params)
{
    noteImage(ctx, dev, ctm);
}

void devFillImageMask(fz_context* ctx, fz_device* dev, fz_image*, fz_matrix ctm, fz_colorspace*,
                      const float*, float, fz_color_params)
{
    noteImage(ctx, dev, ctm);
}

void devClipImageMask(fz_context* ctx, fz_device* dev, fz_image*, fz_matrix ctm, fz_rect)
{
    noteImage(ctx, dev, ctm);
}

int devBeginTile(fz_context*, fz_device* dev, fz_rect area, fz_rect, float, float, fz_matrix, int, int)
{
    auto* d = reinterpret_cast<UnreachableImageDevice*>(dev);
    if (d->tileDepth < kMaxTileDepth) d->tiles[d->tileDepth] = area;
    ++d->tileDepth;
    return 0;  // not cached: run the cell's content, so its images are seen
}

void devEndTile(fz_context*, fz_device* dev)
{
    auto* d = reinterpret_cast<UnreachableImageDevice*>(dev);
    if (d->tileDepth > 0) --d->tileDepth;
}

void devBeginMask(fz_context*, fz_device* dev, fz_rect, int, fz_colorspace*, const float*, fz_color_params)
{
    ++reinterpret_cast<UnreachableImageDevice*>(dev)->maskDepth;
}

void devEndMask(fz_context*, fz_device* dev, fz_function*)
{
    auto* d = reinterpret_cast<UnreachableImageDevice*>(dev);
    if (d->maskDepth > 0) --d->maskDepth;
}

bool isDelim(unsigned char c)
{
    return c == ' ' || c == '\t' || c == '\r' || c == '\n' || c == '\f' || c == 0 || c == '(' || c == ')' ||
           c == '<' || c == '>' || c == '[' || c == ']' || c == '{' || c == '}' || c == '/' || c == '%';
}

// `budget` bounds the work for one page: each Do resolved and each form
// looked into spends one. A crafted chain of image-free forms with many Do's
// each would otherwise be rescanned exponentially (security-audit, phase 2).
// Running out answers "draws an image": the safe error for this warning.
constexpr int kScanBudget = 20000;

int xobjectDrawsImage(fz_context* ctx, pdf_obj* xobj, int depth, int* budget);

// Does this content (a Type 3 glyph procedure or a form's stream) paint an
// image: an inline image (BI), or a Do of an image XObject or of a form that
// paints one? A Do whose name cannot be resolved counts as an image: for a
// warning about content that may survive redaction, the safe error is to warn.
int contentDrawsImage(fz_context* ctx, const unsigned char* p, size_t n, pdf_obj* res, int depth, int* budget)
{
    const unsigned char* name = nullptr;
    size_t nameLen = 0;
    size_t i = 0;
    while (i < n) {
        const unsigned char c = p[i];
        if (c == ' ' || c == '\t' || c == '\r' || c == '\n' || c == '\f' || c == 0) { ++i; continue; }
        if (c == '%') { while (i < n && p[i] != '\r' && p[i] != '\n') ++i; continue; }
        if (c == '/') {
            const size_t s = ++i;
            while (i < n && !isDelim(p[i])) ++i;
            name = p + s;
            nameLen = i - s;
            continue;
        }
        if (c == '(') {
            int nest = 0;
            for (; i < n; ++i) {
                if (p[i] == '\\') { ++i; continue; }
                if (p[i] == '(') ++nest;
                else if (p[i] == ')' && --nest == 0) { ++i; break; }
            }
            name = nullptr;
            continue;
        }
        if (c == '<' && i + 1 < n && p[i + 1] != '<') {
            while (i < n && p[i] != '>') ++i;
            ++i;
            name = nullptr;
            continue;
        }
        if (isDelim(c)) { ++i; name = nullptr; continue; }
        const size_t s = i;
        while (i < n && !isDelim(p[i])) ++i;
        const size_t len = i - s;
        if (len == 2 && p[s] == 'B' && p[s + 1] == 'I') return 1;
        if (len == 2 && p[s] == 'D' && p[s + 1] == 'o') {
            if (--*budget <= 0) return 1;
            if (!name) return 1;
            char key[128];
            if (nameLen >= sizeof key) return 1;
            std::memcpy(key, name, nameLen);
            key[nameLen] = 0;
            pdf_obj* xo = pdf_dict_gets(ctx, pdf_dict_get(ctx, res, PDF_NAME(XObject)), key);
            if (!xo) return 1;
            if (xobjectDrawsImage(ctx, xo, depth + 1, budget)) return 1;
        }
        name = nullptr;
    }
    return 0;
}

int xobjectDrawsImage(fz_context* ctx, pdf_obj* xobj, int depth, int* budget)
{
    if (depth > 8 || --*budget <= 0) return 1;
    if (pdf_name_eq(ctx, pdf_dict_get(ctx, xobj, PDF_NAME(Subtype)), PDF_NAME(Image))) return 1;
    if (!pdf_name_eq(ctx, pdf_dict_get(ctx, xobj, PDF_NAME(Subtype)), PDF_NAME(Form))) return 0;
    if (pdf_mark_obj(ctx, xobj)) return 0;  // a cycle: already being looked at
    int found = 0;
    fz_buffer* buf = nullptr;
    fz_var(buf);
    fz_try(ctx) {
        buf = pdf_load_stream(ctx, xobj);
        unsigned char* data = nullptr;
        const size_t len = fz_buffer_storage(ctx, buf, &data);
        found = contentDrawsImage(ctx, data, len, pdf_dict_get(ctx, xobj, PDF_NAME(Resources)), depth, budget);
    }
    fz_always(ctx) {
        fz_drop_buffer(ctx, buf);
        pdf_unmark_obj(ctx, xobj);
    }
    fz_catch(ctx) fz_rethrow(ctx);
    return found;
}

int type3GlyphDrawsImage(fz_context* ctx, fz_font* font, int gid, int* budget)
{
    if (!font->t3procs || gid < 0 || gid >= 256 || !font->t3procs[gid]) return 0;
    unsigned char* data = nullptr;
    const size_t len = fz_buffer_storage(ctx, font->t3procs[gid], &data);
    return contentDrawsImage(ctx, data, len, static_cast<pdf_obj*>(font->t3resources), 0, budget);
}

void noteText(fz_context* ctx, fz_device* dev, const fz_text* text, const fz_stroke_state* stroke,
              fz_matrix ctm)
{
    auto* d = reinterpret_cast<UnreachableImageDevice*>(dev);
    if (d->inType3) return;
    for (const fz_text_span* span = text->head; span; span = span->next) {
        if (!span->font || !span->font->t3procs) continue;
        for (int i = 0; i < span->len; ++i) {
            if (type3GlyphDrawsImage(ctx, span->font, span->items[i].gid, &d->budget)) {
                if (hitsMark(d, fz_bound_text(ctx, text, stroke, ctm))) d->inType3 = 1;
                return;
            }
        }
    }
}

void devFillText(fz_context* ctx, fz_device* dev, const fz_text* text, fz_matrix ctm, fz_colorspace*,
                 const float*, float, fz_color_params)
{
    noteText(ctx, dev, text, nullptr, ctm);
}

void devStrokeText(fz_context* ctx, fz_device* dev, const fz_text* text, const fz_stroke_state* stroke,
                   fz_matrix ctm, fz_colorspace*, const float*, float, fz_color_params)
{
    noteText(ctx, dev, text, stroke, ctm);
}

void devClipText(fz_context* ctx, fz_device* dev, const fz_text* text, fz_matrix ctm, fz_rect)
{
    noteText(ctx, dev, text, nullptr, ctm);
}

void devClipStrokeText(fz_context* ctx, fz_device* dev, const fz_text* text, const fz_stroke_state* stroke,
                       fz_matrix ctm, fz_rect)
{
    noteText(ctx, dev, text, stroke, ctm);
}

void devIgnoreText(fz_context* ctx, fz_device* dev, const fz_text* text, fz_matrix ctm)
{
    noteText(ctx, dev, text, nullptr, ctm);
}

struct PlacedImage {
    int page;
    int object;
    bool underMark;
};

}  // namespace

std::string describeUnredactedContent(const UnredactedContent& u)
{
    const std::string page =
        u.pageIndex < 0 ? std::string("Document: ") : "Page " + std::to_string(u.pageIndex + 1) + ": ";
    switch (u.kind) {
        case UnredactedContent::Kind::TilingPatternImage:
            return page + "an image inside a tiling pattern under a redaction mark was NOT removed "
                          "(redaction does not reach into patterns).";
        case UnredactedContent::Kind::SoftMaskGroupImage:
            return page + "an image inside a soft-mask group under a redaction mark was NOT removed "
                          "(redaction does not reach into soft masks).";
        case UnredactedContent::Kind::Type3GlyphImage:
            return page + "an image drawn by a Type 3 font glyph under a redaction mark was NOT removed "
                          "(redaction does not reach into Type 3 glyphs).";
        case UnredactedContent::Kind::SharedImage: {
            std::string pages;
            for (size_t i = 0; i < u.otherPages.size(); ++i) {
                if (i) pages += ", ";
                pages += std::to_string(u.otherPages[i] + 1);
            }
            return page + "the redacted image (object " + std::to_string(u.imageObject) + ") is also drawn at " +
                   std::to_string(u.otherPlacements) + " other placement(s) on page(s) " + pages +
                   "; those placements still show the ORIGINAL, unredacted image.";
        }
        case UnredactedContent::Kind::NotChecked:
            return page + "content under the redaction marks could not be checked for images inside patterns, "
                          "soft masks, Type 3 glyphs or shared images (" + u.detail +
                   "); some of it may NOT have been removed.";
    }
    return page + "content under a redaction mark may not have been removed.";
}

// Test seam (GitHub #455): called at the start of each page's check, inside
// its guarded region. A hook that throws makes that page's check fail.
static std::atomic<RedactionManager::UnredactableCheckHook>& unredactableCheckHook()
{
    static std::atomic<RedactionManager::UnredactableCheckHook> h{nullptr};
    return h;
}

RedactionManager::UnredactableCheckHook
RedactionManager::setUnredactableCheckHookForTesting(UnredactableCheckHook hook)
{
    return unredactableCheckHook().exchange(hook);
}

std::vector<UnredactedContent> RedactionManager::findUnredactableContent(
    pdfe::core::Document* document,
    const RedactionApplyOptions& options)
{
    namespace pl = pdfe::image::placement;
    std::vector<UnredactedContent> out;
    if (!document) return out;
    const int pageCount = document->pageCount();
    const char* token = sessionToken().c_str();

    // Image-redacting marks per page, in fitz page space.
    std::vector<std::vector<fz_rect>> marks(static_cast<size_t>(pageCount));
    std::vector<PlacedImage> placed;

    for (int pi = 0; pi < pageCount; ++pi) {
        // The WHOLE check of a page is in one try: loading it, reading its
        // marks and placements, and running its content. Whatever fails, the
        // page is reported as NotChecked and the apply goes on; nothing is
        // thrown out of applyAllRedactions, and nothing is silently dropped.
        // The page's placements join `placed` only once its check completes.
        std::vector<fz_rect>& pageMarks = marks[static_cast<size_t>(pi)];
        std::vector<PlacedImage> pagePlaced;
        int inTile = 0, inMask = 0, inType3 = 0;
        try {
            if (auto hook = unredactableCheckHook().load()) hook(pi);
            std::unique_ptr<pdfe::core::Page> page = document->page(pi);
            pdf_page* pdfPage = page ? pImpl->getPdfPage(page.get()) : nullptr;
            if (!pdfPage) throw std::runtime_error("the page could not be loaded");
            std::vector<pl::DoSite> sites;
            pl::Affine pageT;
            pImpl->context->execute([&](fz_context* ctx) {
                for (pdf_annot* a = pdf_first_annot(ctx, pdfPage); a; a = pdf_next_annot(ctx, a)) {
                    if (pdf_annot_type(ctx, a) != PDF_ANNOT_REDACT) continue;
                    if (markRedactOptions(ctx, pdf_annot_obj(ctx, a), token, options).image_method ==
                        PDF_REDACT_IMAGE_NONE)
                        continue;
                    pageMarks.push_back(pdf_bound_annot(ctx, a));
                }
                sites = pl::scanPage(ctx, pdfPage, /*recurseForms=*/true);
                pageT = pl::pageTransform(ctx, pdfPage);
            });

            for (const pl::DoSite& s : sites) {
                if (!s.isImage || !s.xobject) continue;
                const pl::Affine m = pl::concat(s.ctm, pageT);
                const QPointF c[4] = {m.apply(0, 0), m.apply(1, 0), m.apply(0, 1), m.apply(1, 1)};
                fz_rect bb = fz_empty_rect;
                for (const QPointF& q : c)
                    bb = fz_include_point_in_rect(bb, fz_make_point(static_cast<float>(q.x()),
                                                                    static_cast<float>(q.y())));
                bool under = false;
                for (const fz_rect& r : pageMarks)
                    if (!fz_is_empty_rect(fz_intersect_rect(bb, r))) under = true;
                int object = 0;
                pImpl->context->execute([&](fz_context* ctx) { object = pdf_to_num(ctx, s.xobject); });
                if (object > 0) pagePlaced.push_back({pi, object, under});
            }

            if (!pageMarks.empty()) {
                // #455: run the page content through the recording device.
                fz_page* fzPage = page->fzPage();
                const fz_rect* markData = pageMarks.data();
                const int markCount = static_cast<int>(pageMarks.size());
                pImpl->context->execute([&](fz_context* ctx) {
                    auto* dev = fz_new_derived_device(ctx, UnreachableImageDevice);
                    dev->super.fill_image = devFillImage;
                    dev->super.fill_image_mask = devFillImageMask;
                    dev->super.clip_image_mask = devClipImageMask;
                    dev->super.begin_tile = devBeginTile;
                    dev->super.end_tile = devEndTile;
                    dev->super.begin_mask = devBeginMask;
                    dev->super.end_mask = devEndMask;
                    dev->super.fill_text = devFillText;
                    dev->super.stroke_text = devStrokeText;
                    dev->super.clip_text = devClipText;
                    dev->super.clip_stroke_text = devClipStrokeText;
                    dev->super.ignore_text = devIgnoreText;
                    dev->budget = kScanBudget;
                    dev->marks = markData;
                    dev->markCount = markCount;
                    fz_try(ctx) {
                        fz_run_page_contents(ctx, fzPage, &dev->super, fz_identity, nullptr);
                        fz_close_device(ctx, &dev->super);
                        inTile = dev->inTile;
                        inMask = dev->inMask;
                        inType3 = dev->inType3;
                    }
                    fz_always(ctx) fz_drop_device(ctx, &dev->super);
                    fz_catch(ctx) fz_rethrow(ctx);
                });
            }
        } catch (const std::exception& e) {
            UnredactedContent u;
            u.kind = UnredactedContent::Kind::NotChecked;
            u.pageIndex = pi;
            u.detail = e.what();
            out.push_back(u);
            continue;
        }

        placed.insert(placed.end(), pagePlaced.begin(), pagePlaced.end());
        const std::pair<int, UnredactedContent::Kind> found[] = {
            {inTile, UnredactedContent::Kind::TilingPatternImage},
            {inMask, UnredactedContent::Kind::SoftMaskGroupImage},
            {inType3, UnredactedContent::Kind::Type3GlyphImage},
        };
        for (const auto& [hit, kind] : found) {
            if (!hit) continue;
            UnredactedContent u;
            u.kind = kind;
            u.pageIndex = pi;
            out.push_back(u);
        }
    }

    // #456: an image XObject redacted somewhere that another placement still draws.
    std::set<std::pair<int, int>> reported;  // (page with the mark, object)
    for (const PlacedImage& r : placed) {
        if (!r.underMark || reported.count({r.page, r.object})) continue;
        reported.insert({r.page, r.object});
        UnredactedContent u;
        u.kind = UnredactedContent::Kind::SharedImage;
        u.pageIndex = r.page;
        u.imageObject = r.object;
        std::set<int> pages;
        for (const PlacedImage& o : placed) {
            if (o.object != r.object || o.underMark) continue;
            ++u.otherPlacements;
            pages.insert(o.page);
        }
        if (u.otherPlacements == 0) continue;
        u.otherPages.assign(pages.begin(), pages.end());
        out.push_back(u);
    }
    return out;
}

RedactionApplyResult RedactionManager::applyAllRedactions(
    pdfe::core::Document* document,
    const RedactionApplyOptions& options
) {
    if (!document) {
        throw std::invalid_argument("Document cannot be null");
    }

    RedactionApplyResult result;
    int pageCount = document->pageCount();
    std::set<int> affectedPages;

    // First, find all pages with redaction marks
    for (int i = 0; i < pageCount; i++) {
        auto page = document->page(i);
        auto marks = getRedactionMarks(page.get());
        if (!marks.empty()) {
            affectedPages.insert(i);
            result.marksApplied += static_cast<int>(marks.size());
        }
    }

    if (affectedPages.empty()) {
        result.success = true;
        return result;
    }

    // GitHub #455 / #456: what the marks cover that this apply cannot remove.
    // Looked for NOW, while the marks still exist; reported by the caller.
    try {
        result.unredacted = findUnredactableContent(document, options);
    } catch (const std::exception& e) {
        UnredactedContent u;
        u.kind = UnredactedContent::Kind::NotChecked;
        u.detail = e.what();
        result.unredacted.push_back(u);
    }

    // Destructive + dedup-worthy: full-rewrite with do_garbage=3 (pipeline
    // b2e47d91, Tiers 1+2). Belt-and-suspenders with the per-page taint in
    // applyPageRedactions.
    document->markNeedsFullGc();

    // Apply redactions page by page
    try {
        for (int pageIdx : affectedPages) {
            auto page = document->page(pageIdx);
            applyPageRedactions(page.get(), options);
        }
        result.pagesAffected = static_cast<int>(affectedPages.size());
        result.success = true;
    } catch (const std::exception& e) {
        result.success = false;
        result.errorMessage = e.what();
        return result;
    }

    // QPDF single-revision rewrite to eliminate data ghosts
    if (options.rewriteDocument && result.success) {
        // WIN-87 site #3, phase-57 — THERE IS NO LONGER A ".redact_tmp" OR A
        // ".redact_out", AND THE NAMES GOING AWAY *IS* THE FIX.
        //
        // This block used to be a THREE-STEP BY-PATH RELAY, and the dangerous
        // window in it was not the rename:
        //
        //     document->save("<doc>.redact_tmp")       MuPDF writes it by path
        //     ---- window A ----                       nothing holds it
        //     qpdf.open("<doc>.redact_tmp")            QPDF REOPENS IT BY NAME
        //     qpdf.save("<doc>.redact_out")            writes it by path
        //     ---- window B ----                       nothing holds it
        //     atomicReplaceFileWithRetry(out, filePath)
        //
        // Both names were derived directly from the user's own document path,
        // so an attacker who knew the document knew both. Window B is the one
        // an audit finds first; WINDOW A IS THE ONE THAT MATTERS MORE, because
        // the artifact published here IS the redaction — bytes stamped into the
        // intermediate are parsed by QPDF and republished as the document the
        // user believes had content removed from it. Making the final rename
        // atomic does not touch window A at all: the rename faithfully
        // publishes whatever QPDF produced.
        //
        // TWO THINGS THAT LOOKED LIKE THEY CLOSED WINDOW A AND DID NOT. Both
        // are recorded because each is a shape a later reader will reach for.
        //
        //   * "The reopened Document HOLDS the temp open" (task #46). It does —
        //     but MuPDF opens through the CRT in the default share mode, which
        //     permits other openers WRITE access. "Something has it open" is not
        //     "nobody else can write to it"; the share mode is the property, and
        //     it was never checked.
        //   * Publishing the bake and handing back a DUPLICATE of the staging
        //     handle (Document::saveAndRetainPublishedReader). MEASURED not to
        //     work: with commitOver having closed the original handle, a
        //     concurrent process still obtained GENERIC_WRITE on the published
        //     file. A surviving duplicate does not carry the share reservation
        //     the original open made. Tombstoned in AtomicFileReplace.h.
        //   * Pinning the published temp with openDenyWriteReadStream() the
        //     instant save() returned. That NARROWS window A to the interval
        //     between publication and the pin — and the hostile test measured
        //     the attacker winning that interval reliably, because
        //     Document::save() itself reopens the temp it just published.
        //     Narrowing a substitution window on a redaction publish path is
        //     not closing it.
        //
        // WHAT IT IS NOW: THE BAKE IS NEVER PUBLISHED UNDER A NAME AT ALL.
        // Document::saveThroughExternalRewrite full-rewrites into a StagingFile
        // (128-bit CSPRNG name, CREATE_NEW, exclusive handle held from creation
        // to destruction), hands QPDF a DUPLICATE of that still-held handle,
        // stages QPDF's output in a second such file, and publishes only that
        // one — by renaming THROUGH its handle. There is no instant at which
        // either artifact exists under a guessable name, and no instant at
        // which either is unheld, so there is no window to win rather than a
        // small one. Window B closed the same way, and the F10/WIN-85 data-loss
        // guarantee is unchanged: on any failure the original is byte-intact
        // and the caller learns the rewrite did not happen.
        //
        // WHAT THE NAMES GOING AWAY COST, PAID RATHER THAN SKIPPED. The DCA
        // 0007/0010 oracles named ".redact_tmp"/".redact_out" literally, so
        // after this they would pass VACUOUSLY — a check for a name nothing
        // produces reads as coverage while testing nothing. They are re-pointed
        // at the DIRECTORY (final listing == expected set exactly), which is
        // name-blind and catches residue whatever it is called. Same for the
        // Python sweeps in tests/conftest.py and tests/fixtures/.
        // Document::registerScratchTempForCleanup loses its only caller; see
        // the note at its declaration for why it is kept rather than deleted.
        try {
            document->saveThroughExternalRewrite(
                [](std::FILE* in, std::FILE* out) {
                    // Ownership of BOTH streams is ours on every path — a
                    // stream still open in THIS process blocks the publishing
                    // rename. QpdfWrapper takes each over as it receives it
                    // (close_file = true, on its throwing paths too), so the
                    // only gap to cover is `out` while openFromStream runs.
                    struct OutGuard {
                        std::FILE* f;
                        ~OutGuard() { if (f) std::fclose(f); }
                    } outGuard{out};

                    pdfe::core::QpdfWrapper qpdf;
                    qpdf.openFromStream(in, "<staged redaction bake handle>");
                    std::FILE* owned = outGuard.f;
                    outGuard.f = nullptr;
                    qpdf.saveToStream(owned, false);
                });
            result.documentRewritten = true;
        } catch (const std::exception& e) {
            result.documentRewritten = false;
            // Non-fatal: the redaction WAS applied in memory, it just was not
            // baked into a single-revision rewrite. The original file is
            // byte-intact, and the caller is told why — a silent false here
            // would leave the user believing previous revisions were
            // eliminated when they were not.
            if (result.errorMessage.empty()) {
                result.errorMessage =
                    std::string("Redactions applied but rewrite failed: ")
                    + e.what();
            }
        }
    }

    return result;
}

} // namespace pdfe::redaction
