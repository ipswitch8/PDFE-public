// -*- coding: utf-8 -*-
//
// Field names read from, and awkward field trees written into, a PDF file
// with MuPDF directly (DCA 0135). The readers are the tests' own oracle: they
// do not go through FormManager, which is the code under test. The writers
// build structures PDFE itself cannot create.
//
// A MuPDF error raised inside one of the walks would longjmp past the
// std::strings on its stack and leak them. Accepted here: these are tests
// reading files the tests themselves wrote, and the walks only read
// dictionary entries.

#pragma once

#include <mupdf/fitz.h>
#include <mupdf/pdf.h>

#include <filesystem>
#include <map>
#include <string>
#include <vector>

namespace pdfe::test {

/// Fully qualified names of every field-tree node under @p nodes that has a
/// /T, in tree order, non-terminal nodes included. Depth-limited, so a /Kids
/// loop in a broken file ends the walk.
inline void collectTreeNames(fz_context* ctx, pdf_obj* nodes, const std::string& prefix,
                             int depth, std::vector<std::string>* out)
{
    if (!nodes || !pdf_is_array(ctx, nodes) || depth > 8) return;
    const int n = pdf_array_len(ctx, nodes);
    for (int i = 0; i < n; ++i) {
        pdf_obj* node = pdf_array_get(ctx, nodes, i);
        if (!node) continue;
        std::string name = prefix;
        pdf_obj* t = pdf_dict_get(ctx, node, PDF_NAME(T));
        if (t) {
            const char* s = pdf_to_text_string(ctx, t);
            if (!name.empty()) name += ".";
            name += s ? s : "";
            out->push_back(name);
        }
        collectTreeNames(ctx, pdf_dict_get(ctx, node, PDF_NAME(Kids)), name, depth + 1, out);
    }
}

/// The field-tree names in the file at @p path. False if it cannot be read.
inline bool treeNamesInFile(const std::filesystem::path& path, std::vector<std::string>* out)
{
    bool ok = false;
    fz_context* ctx = fz_new_context(nullptr, nullptr, FZ_STORE_DEFAULT);
    if (!ctx) return false;
    pdf_document* doc = nullptr;
    std::vector<std::string> gathered;
    fz_var(doc);
    fz_try(ctx) {
        fz_register_document_handlers(ctx);
        doc = pdf_open_document(ctx, path.string().c_str());
        pdf_obj* root = pdf_dict_get(ctx, pdf_trailer(ctx, doc), PDF_NAME(Root));
        pdf_obj* fields =
            pdf_dict_get(ctx, pdf_dict_get(ctx, root, PDF_NAME(AcroForm)), PDF_NAME(Fields));
        collectTreeNames(ctx, fields, "", 0, &gathered);
        ok = true;
    }
    fz_always(ctx) {
        pdf_drop_document(ctx, doc);
    }
    fz_catch(ctx) {
        ok = false;
    }
    fz_drop_context(ctx);
    *out = gathered;
    return ok;
}

/// "'name' xN " for every name that occurs more than once; empty when none.
inline std::string duplicatesIn(const std::vector<std::string>& names)
{
    std::map<std::string, int> count;
    for (const auto& n : names) ++count[n];
    std::string dup;
    for (const auto& [name, c] : count)
        if (c > 1) dup += "'" + name + "' x" + std::to_string(c) + " ";
    return dup;
}

inline std::string joined(const std::vector<std::string>& names)
{
    std::string s;
    for (const auto& n : names) s += "'" + n + "' ";
    return s;
}

/// What a tree-shaping helper does to the open document.
enum class TreeEdit {
    /// Add a NON-TERMINAL field "Field1" whose one kid is a text field
    /// "child" (fully qualified "Field1.child") with a widget on page 0, and
    /// a terminal text field "Field2" with a widget on page 0.
    AddHierarchy,
    /// Empty the field tree's /Fields array, leaving every widget on its
    /// page: fields that exist only as page annotations.
    EmptyFieldsArray,
    /// Add a field "Loop" whose /Kids array contains the field itself.
    AddKidsLoop,
};

/// Apply @p edit to the PDF at @p path, in place. False on any failure.
inline bool editFieldTree(const std::filesystem::path& path, TreeEdit edit)
{
    bool done = false;
    fz_context* ctx = fz_new_context(nullptr, nullptr, FZ_STORE_DEFAULT);
    if (!ctx) return false;
    pdf_document* doc = nullptr;
    pdf_page* page = nullptr;
    pdf_obj* parent = nullptr;
    const std::string tmp = path.string() + ".tree.pdf";
    fz_var(doc);
    fz_var(page);
    fz_var(parent);
    fz_try(ctx) {
        fz_register_document_handlers(ctx);
        doc = pdf_open_document(ctx, path.string().c_str());
        page = pdf_load_page(ctx, doc, 0);

        pdf_obj* root = pdf_dict_get(ctx, pdf_trailer(ctx, doc), PDF_NAME(Root));
        pdf_obj* acro = pdf_dict_get(ctx, root, PDF_NAME(AcroForm));
        if (!acro) acro = pdf_dict_put_dict(ctx, root, PDF_NAME(AcroForm), 2);
        pdf_obj* fields = pdf_dict_get(ctx, acro, PDF_NAME(Fields));
        if (!fields) fields = pdf_dict_put_array(ctx, acro, PDF_NAME(Fields), 4);

        switch (edit) {
        case TreeEdit::AddHierarchy: {
            parent = pdf_add_new_dict(ctx, doc, 4);
            pdf_dict_put_text_string(ctx, parent, PDF_NAME(T), "Field1");
            pdf_dict_put(ctx, parent, PDF_NAME(FT), PDF_NAME(Tx));
            pdf_obj* kids = pdf_dict_put_array(ctx, parent, PDF_NAME(Kids), 1);

            pdf_annot* childWidget = pdf_create_annot(ctx, page, PDF_ANNOT_WIDGET);
            pdf_obj* child = pdf_annot_obj(ctx, childWidget);
            pdf_dict_put_text_string(ctx, child, PDF_NAME(T), "child");
            pdf_dict_put_text_string(ctx, child, PDF_NAME(DA), "/Helv 12 Tf 0 g");
            pdf_dict_put(ctx, child, PDF_NAME(Parent), parent);
            pdf_set_annot_rect(ctx, childWidget, fz_make_rect(100, 400, 300, 430));
            pdf_array_push(ctx, kids, child);
            pdf_array_push(ctx, fields, parent);

            pdf_annot* w2 = pdf_create_annot(ctx, page, PDF_ANNOT_WIDGET);
            pdf_obj* f2 = pdf_annot_obj(ctx, w2);
            pdf_dict_put(ctx, f2, PDF_NAME(FT), PDF_NAME(Tx));
            pdf_dict_put_text_string(ctx, f2, PDF_NAME(T), "Field2");
            pdf_dict_put_text_string(ctx, f2, PDF_NAME(DA), "/Helv 12 Tf 0 g");
            pdf_set_annot_rect(ctx, w2, fz_make_rect(100, 460, 300, 490));
            pdf_array_push(ctx, fields, f2);
            break;
        }
        case TreeEdit::EmptyFieldsArray:
            pdf_dict_put_array(ctx, acro, PDF_NAME(Fields), 1);
            break;
        case TreeEdit::AddKidsLoop: {
            parent = pdf_add_new_dict(ctx, doc, 4);
            pdf_dict_put_text_string(ctx, parent, PDF_NAME(T), "Loop");
            pdf_obj* kids = pdf_dict_put_array(ctx, parent, PDF_NAME(Kids), 1);
            pdf_array_push(ctx, kids, parent);
            pdf_array_push(ctx, fields, parent);
            break;
        }
        }

        pdf_save_document(ctx, doc, tmp.c_str(), nullptr);
        done = true;
    }
    fz_always(ctx) {
        pdf_drop_obj(ctx, parent);
        fz_drop_page(ctx, reinterpret_cast<fz_page*>(page));
        pdf_drop_document(ctx, doc);
    }
    fz_catch(ctx) {
        done = false;
    }
    fz_drop_context(ctx);
    if (done) std::filesystem::rename(tmp, path);
    return done;
}

} // namespace pdfe::test
