#include "ui/SignedChangeGuard.h"

#include "core/Document.h"
#include "ui/TestDialogSeam.h"

#include <QAbstractButton>
#include <QCoreApplication>
#include <QFileInfo>
#include <QMessageBox>
#include <QPushButton>

#include <algorithm>

namespace pdfe::ui::signedchange {

namespace {
QString tr(const char* s, const char* disambiguation = nullptr, int n = -1)
{
    return QCoreApplication::translate("SignedChangeGuard", s, disambiguation, n);
}
}  // namespace

int signaturesAtRisk(const pdfe::core::Document* doc)
{
    if (!doc || !doc->isPdf()) return 0;
    if (doc->signedRewritePolicy() == pdfe::core::Document::SignedRewritePolicy::AcceptLoss)
        return 0;
    // The same count Document::runSignedRewriteGuard refuses on.
    return std::max(doc->appliedSignatureCountAtOpen(), doc->appliedSignatureCount());
}

QString questionText(Change change, int signatures, const QString& fileName,
                     const QString& leadText)
{
    const QString name = QFileInfo(fileName).fileName();
    const QString head =
        (leadText.isEmpty() ? QString() : leadText + QLatin1String("\n\n"))
        + tr("\"%1\" carries %n digital signature(s).", nullptr, signatures).arg(name);
    if (change == Change::Redaction) {
        return head + QStringLiteral("\n\n")
            + tr("Applying redactions rewrites the whole file, and a rewritten file "
                 "no longer matches what was signed: once the redacted document is "
                 "saved over \"%1\", every signature in it will be reported as "
                 "invalid or altered.\n\n"
                 "Apply the redactions, save over the file and invalidate the "
                 "signature(s)? Cancel leaves the document exactly as it is.")
                  .arg(name);
    }
    return head + QStringLiteral("\n\n")
        + tr("Inserting, moving or deleting pages rewrites the whole file, and a "
             "rewritten file no longer matches what was signed. The changed "
             "document can then be saved only under a new name with File > Save "
             "As, and the signatures in that copy will be reported as invalid. "
             "\"%1\" itself is not overwritten and stays signed.\n\n"
             "Change the pages? Cancel leaves the document exactly as it is.")
              .arg(name);
}

bool confirm(QWidget* parent, pdfe::core::Document* doc, Change change,
             const QString& fileName, const QString& leadText)
{
    const int signatures = signaturesAtRisk(doc);
    if (signatures <= 0) return true;

    QMessageBox box(QMessageBox::Warning,
                    change == Change::Redaction ? tr("Apply Redactions to a Signed Document")
                                                : tr("Change Pages of a Signed Document"),
                    questionText(change, signatures, fileName, leadText), QMessageBox::NoButton,
                    parent);
    box.setObjectName(QString::fromLatin1(kDialogObjectName));
    box.setAccessibleName(box.windowTitle());
    QPushButton* proceed = box.addButton(
        change == Change::Redaction ? tr("Apply and Invalidate Signatures")
                                    : tr("Change Pages"),
        QMessageBox::AcceptRole);
    proceed->setObjectName(QString::fromLatin1(kProceedButtonObjectName));
    QPushButton* cancel = box.addButton(QMessageBox::Cancel);
    cancel->setObjectName(QString::fromLatin1(kCancelButtonObjectName));
    box.setDefaultButton(cancel);
    box.setEscapeButton(cancel);
    pdfe::ui::testseam::registerDialogIntrospection(&box);
    box.exec();
    if (box.clickedButton() != proceed) return false;

    doc->setSignedRewritePolicy(pdfe::core::Document::SignedRewritePolicy::AcceptLoss);
    return true;
}

}  // namespace pdfe::ui::signedchange
