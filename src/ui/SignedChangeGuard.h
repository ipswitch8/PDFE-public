#pragma once

// GitHub #515 / GitHub #517 — ask BEFORE a destructive structural change to a
// signed document, not after it has been made and the save has been refused.
//
// Document::runSignedRewriteGuard (src/core/Document.cpp) refuses to write a
// full rewrite of a document that carries applied signatures, once a
// destructive structural change (page delete / move / insert / import,
// redaction apply, ...) has set needsFullGc(). It refuses Save AND Save As:
// either would publish a file whose signatures no longer verify. Before this,
// the UI carried the change out first, so the user found out only at the save,
// with an open document that could then not be saved anywhere.
//
// The guard itself is unchanged. Its documented consent route is
// Document::SignedRewritePolicy::AcceptLoss, "the caller has told the user the
// signatures will be destroyed and the user accepted", per document. These
// helpers are that caller: they say what will happen, and only a Yes sets it.

#include <QString>

class QWidget;

namespace pdfe::core {
class Document;
}

namespace pdfe::ui::signedchange {

/// The kind of change the question is about; it decides the wording.
enum class Change {
    /// Insert Blank Page, Insert Pages from File, Move Page, Delete Pages.
    /// The changed document can then be saved only under a NEW name (Save As):
    /// MainWindow keeps the signed file itself from being overwritten.
    PageOperation,
    /// Apply Redactions, which saves over the open file by design.
    Redaction,
};

/// Applied signatures a destructive structural change would leave unsaveable:
/// the greater of the count when the document was opened and the count now,
/// as the guard counts them. 0 when there are none, or when the user has
/// already accepted the loss for this document (policy AcceptLoss) — so the
/// question is asked once per document.
int signaturesAtRisk(const pdfe::core::Document* doc);

/// The question's text, for @p signatures signatures in @p fileName.
/// @p leadText, when given, comes first (Apply Redactions passes its own
/// confirmation, so the user answers ONE question).
QString questionText(Change change, int signatures, const QString& fileName,
                     const QString& leadText = QString());

/// objectNames of the question and its buttons (stable, for UI automation).
inline constexpr const char* kDialogObjectName = "signedDocumentChangeDialog";
inline constexpr const char* kProceedButtonObjectName = "signedDocumentChangeProceedButton";
inline constexpr const char* kCancelButtonObjectName = "signedDocumentChangeCancelButton";

/// Ask before @p change. Shows nothing and returns true when
/// signaturesAtRisk(doc) is 0. Otherwise shows a modal question (registered
/// with registerDialogIntrospection, Cancel the default and the Escape
/// button) and returns true only for an explicit Proceed, in which case
/// @p doc's signed-rewrite policy is set to AcceptLoss. Cancel changes
/// nothing at all.
bool confirm(QWidget* parent, pdfe::core::Document* doc, Change change,
             const QString& fileName, const QString& leadText = QString());

}  // namespace pdfe::ui::signedchange
