// -*- coding: utf-8 -*-
//
// A click on an existing signature field signs it, under the tool a document
// opens with (the Select tool) as well as the Form Tool.
//
// THE DEFECT (reported 2026-12-10: "clicking one has no effect - it is not
// possible to sign a form using an existing signature field")
// ---------------------------------------------------------------------------
// A document opens with the Select tool. PdfCanvas hands a Select-tool press
// on a fillable field to MainWindow::switchToFormFillAt, which switches to the
// Form Tool for text, checkbox, radio, combo and list fields, and returned
// false for a signature field "so the Select tool keeps it". The Select tool
// has no signing behaviour, so the click did nothing. The only route into the
// signing flow from the canvas was the Form Tool's Signature arm, and every
// test of it clicked a field the same test had just CREATED with the Form
// Tool. A test even pinned the dead end (SignatureFieldKeepsTheSelectTool
// asserted that no dialog opened).
//
// A second, latent defect sat behind the Form Tool route:
// onSignatureFieldActivated translated the clicked widget to a signature
// index by field NAME or rect. FormManager names a field by its
// fully-qualified name, SignatureManager by pdf_annot_field_label, which is
// the /TU tooltip when there is one, so the names never agreed on a field
// with a tooltip or a parent. And when nothing matched it returned without a
// word.
//
// WHAT THESE TESTS HOLD
// ---------------------
// On sig_field_external.pdf (tests/fixtures/gen_sig_field_external.py: a text
// field, then a tooltip-labelled signature field, a hierarchical
// "approvals.manager" one and a read-only one, none created by PDFE), in a
// shown MainWindow, with a real mouse click delivered to the window
// (tests/helpers/real_keyboard.h):
//   * under the Select tool, a click on an unsigned signature field enters
//     the signing flow for THAT field (the signature-only index is checked),
//     for the tooltip-labelled and for the qualified-name field, and the
//     Select tool stays current;
//   * the full flow, with a real PFX, signs exactly the clicked field;
//   * the Form Tool route resolves the qualified-name field too, and two
//     signature fields stacked at one rect are told apart by widget order;
//   * a widget index the page does not have says "could not be read";
//   * a read-only signature field and an already-signed one do not enter the
//     flow, and the click says why on the status bar.
// The signing flow runs through MainWindow's SignFlowTestInputs seam, so no
// dialog opens; a modal that opened anyway would be closed and fail the test
// (FormWindowFixture's watcher).
//
// MUTATIONS (applied, pdfe_tests rebuilt, these tests run; recorded in the
// pipeline's phase-1 gate evidence):
//   * MainWindow::signatureFieldClickAt returns false at once (the old
//     dead end) -> the Select-tool tests fail.
//   * reportSignatureClickFeedback records nothing (the old silent
//     returns) -> the read-only and already-signed feedback tests fail.
//   * the order-based target lookup skipped, so only the rect fallback
//     resolves -> StackedFieldsAreToldApartByWidgetOrder fails.
//   * the "could not be read" catch returns silently
//     -> UnreadableWidgetSaysSoAndDoesNotSign fails.

#include <gtest/gtest.h>

#include "helpers/form_window_fixture.h"

#include "annotations/SelectTool.h"
#include "signatures/SignatureData.h"
#include "signatures/SignatureManager.h"

#include <filesystem>
#include <optional>
#include <string>

using namespace pdfe;

namespace {

std::filesystem::path fixturePath(const char* name)
{
    return std::filesystem::path(TEST_FIXTURES_DIR) / name;
}

} // namespace

class SelectToolSignsField : public pdfe::test::FormWindowFixture {
protected:
    void openWithSelectTool(const char* fixtureName)
    {
        ASSERT_NO_FATAL_FAILURE(copyFixture(fixtureName));
        ASSERT_NO_FATAL_FAILURE(openWindow(workPdf_, /*withFormTool=*/false));
        ASSERT_NE(dynamic_cast<annotations::SelectTool*>(canvas_->currentTool()), nullptr)
            << "premise: a document opens with the Select tool";
    }

    forms::FormFieldData field(const std::string& name) const
    {
        auto f = liveField(name);
        EXPECT_TRUE(f.has_value()) << "no field named " << name;
        return f.value_or(forms::FormFieldData{});
    }

    /// Inputs that enter the flow and cancel the Sign dialog: nothing is
    /// written, nothing opens.
    void cancelInputs()
    {
        ui::MainWindow::SignFlowTestInputs in;
        in.dialogAccepted = false;
        in.suppressErrorDialogs = true;
        mw_->setSignFlowTestInputsForTesting(in);
    }

    void signInputs(const std::filesystem::path& savePath)
    {
        ui::MainWindow::SignFlowTestInputs in;
        in.dialogAccepted = true;
        in.pfxPath = QString::fromStdString(fixturePath("test_signer.pfx").string());
        in.pfxPassword = QStringLiteral("test123");
        in.savePath = QString::fromStdString(savePath.string());
        in.suppressErrorDialogs = true;
        mw_->setSignFlowTestInputsForTesting(in);
    }

    bool selectToolIsCurrent() const
    {
        return dynamic_cast<annotations::SelectTool*>(canvas_->currentTool()) != nullptr;
    }
};

TEST_F(SelectToolSignsField, ClickOnTooltipLabelledFieldEntersTheSignFlowForIt)
{
    ASSERT_NO_FATAL_FAILURE(openWithSelectTool("sig_field_external.pdf"));
    const auto sig = field("ClientSignature");
    ASSERT_EQ(sig.type, forms::FormFieldType::Signature);
    ASSERT_EQ(sig.widgetIndex, 1) << "premise: a text field precedes it on the page";
    cancelInputs();

    ASSERT_TRUE(clickField(sig));
    spin(100);

    EXPECT_EQ(mw_->signFlowEntryCountForTesting(), 1)
        << "a Select-tool click on an unsigned signature field did not start signing; "
        << "feedback: " << mw_->lastSignatureClickFeedbackForTesting().toStdString();
    EXPECT_EQ(mw_->lastSignFlowTargetWidgetForTesting(), 0)
        << "the flow was entered for the wrong signature";
    EXPECT_TRUE(selectToolIsCurrent()) << "signing must not switch the user's tool";
}

TEST_F(SelectToolSignsField, ClickOnQualifiedNameFieldEntersTheSignFlowForIt)
{
    ASSERT_NO_FATAL_FAILURE(openWithSelectTool("sig_field_external.pdf"));
    const auto sig = field("approvals.manager");
    ASSERT_EQ(sig.type, forms::FormFieldType::Signature)
        << "premise: FormManager reports the fully-qualified name";
    cancelInputs();

    ASSERT_TRUE(clickField(sig));
    spin(100);

    EXPECT_EQ(mw_->signFlowEntryCountForTesting(), 1)
        << "feedback: " << mw_->lastSignatureClickFeedbackForTesting().toStdString();
    EXPECT_EQ(mw_->lastSignFlowTargetWidgetForTesting(), 1);
}

TEST_F(SelectToolSignsField, FullFlowSignsExactlyTheClickedField)
{
    ASSERT_NO_FATAL_FAILURE(openWithSelectTool("sig_field_external.pdf"));
    const auto sig = field("approvals.manager");
    const auto out = dir_ / "signed.pdf";
    signInputs(out);

    ASSERT_TRUE(clickField(sig));
    spin(300);

    ASSERT_EQ(mw_->signFlowEntryCountForTesting(), 1);
    EXPECT_TRUE(mw_->lastSigningErrorForTesting().isEmpty())
        << mw_->lastSigningErrorForTesting().toStdString();
    ASSERT_TRUE(std::filesystem::exists(out)) << "the signed copy was not written";

    auto ctx = std::make_shared<core::MuPdfContext>();
    auto doc = core::Document::open(ctx, out);
    ASSERT_NE(doc, nullptr);
    signatures::SignatureManager sigs(ctx);
    int signedCount = 0;
    bool managerSigned = false;
    for (const auto& s : sigs.listSignatures(doc.get())) {
        if (!s.isSigned) continue;
        ++signedCount;
        if (std::abs(s.rect.x() - sig.rect.x()) < 0.5 &&
            std::abs(s.rect.y() - sig.rect.y()) < 0.5)
            managerSigned = true;
    }
    EXPECT_EQ(signedCount, 1) << "exactly one field should be signed";
    EXPECT_TRUE(managerSigned) << "the signed field is not the one that was clicked";
}

TEST_F(SelectToolSignsField, FormToolRouteResolvesTheQualifiedNameField)
{
    ASSERT_NO_FATAL_FAILURE(copyFixture("sig_field_external.pdf"));
    ASSERT_NO_FATAL_FAILURE(openWindow(workPdf_, /*withFormTool=*/true));
    formTool()->setCreationFieldType(forms::FormFieldType::Unknown);
    const auto sig = field("approvals.manager");
    cancelInputs();

    ASSERT_TRUE(clickField(sig));
    spin(100);

    EXPECT_EQ(mw_->signFlowEntryCountForTesting(), 1)
        << "feedback: " << mw_->lastSignatureClickFeedbackForTesting().toStdString();
    EXPECT_EQ(mw_->lastSignFlowTargetWidgetForTesting(), 1);
}

TEST_F(SelectToolSignsField, ReadOnlyFieldSaysWhyAndDoesNotSign)
{
    ASSERT_NO_FATAL_FAILURE(openWithSelectTool("sig_field_external.pdf"));
    const auto sig = field("Witness");
    ASSERT_TRUE(sig.isReadOnly) << "premise: the fixture marks Witness read-only";
    cancelInputs();

    ASSERT_TRUE(clickField(sig));
    spin(100);

    EXPECT_EQ(mw_->signFlowEntryCountForTesting(), 0);
    EXPECT_TRUE(mw_->lastSignatureClickFeedbackForTesting().contains(
        QStringLiteral("read-only")))
        << "feedback: '" << mw_->lastSignatureClickFeedbackForTesting().toStdString() << "'";
}

TEST_F(SelectToolSignsField, AlreadySignedFieldSaysSoAndIsNotResigned)
{
    ASSERT_NO_FATAL_FAILURE(openWithSelectTool("sig_clean_signed.pdf"));
    std::optional<forms::FormFieldData> sig;
    for (const auto& f : liveFields())
        if (f.type == forms::FormFieldType::Signature) sig = f;
    ASSERT_TRUE(sig.has_value()) << "premise: sig_clean_signed.pdf has a signature field";
    {
        signatures::SignatureManager sm(mw_->documentForTesting()->context());
        bool anySigned = false;
        for (const auto& s : sm.listSignatures(mw_->documentForTesting()))
            anySigned = anySigned || s.isSigned;
        ASSERT_TRUE(anySigned) << "premise: the fixture's signature is signed";
    }
    cancelInputs();

    ASSERT_TRUE(clickField(*sig));
    spin(100);

    EXPECT_EQ(mw_->signFlowEntryCountForTesting(), 0) << "a signed field entered the sign flow";
    EXPECT_TRUE(mw_->lastSignatureClickFeedbackForTesting().contains(
        QStringLiteral("already signed")))
        << "feedback: '" << mw_->lastSignatureClickFeedbackForTesting().toStdString() << "'";
}

TEST_F(SelectToolSignsField, ClickOffAnyFieldDoesNotEnterTheFlow)
{
    ASSERT_NO_FATAL_FAILURE(openWithSelectTool("sig_field_external.pdf"));
    const auto sig = field("ClientSignature");
    cancelInputs();
    ASSERT_TRUE(clickOnPage(0, emptyPointNear(sig)));
    spin(100);
    EXPECT_EQ(mw_->signFlowEntryCountForTesting(), 0);
    EXPECT_TRUE(mw_->lastSignatureClickFeedbackForTesting().isEmpty());
    EXPECT_TRUE(selectToolIsCurrent());
}

// Two signature fields at the SAME rect (StackA, StackB). Only the widget
// order tells them apart: a click resolved by rect alone signs StackA whatever
// was clicked. Driven through the Form Tool's signatureFieldActivated callback
// (the one MainWindow wires, with the widget index the tool's own hit-test
// would report), because a mouse click can only ever hit one of the two.
TEST_F(SelectToolSignsField, StackedFieldsAreToldApartByWidgetOrder)
{
    ASSERT_NO_FATAL_FAILURE(copyFixture("sig_field_external.pdf"));
    ASSERT_NO_FATAL_FAILURE(openWindow(workPdf_, /*withFormTool=*/true));
    const auto a = field("StackA");
    const auto b = field("StackB");
    ASSERT_EQ(a.rect, b.rect) << "premise: the two fields share one rect";
    ASSERT_EQ(a.widgetIndex, 4);
    ASSERT_EQ(b.widgetIndex, 5);
    ASSERT_TRUE(static_cast<bool>(formTool()->signatureFieldActivated));
    cancelInputs();

    formTool()->signatureFieldActivated(0, b.widgetIndex);
    spin(100);
    EXPECT_EQ(mw_->signFlowEntryCountForTesting(), 1);
    EXPECT_EQ(mw_->lastSignFlowTargetWidgetForTesting(), 4)
        << "StackB is the fifth signature widget; a rect match would give StackA (3)";

    formTool()->signatureFieldActivated(0, a.widgetIndex);
    spin(100);
    EXPECT_EQ(mw_->signFlowEntryCountForTesting(), 2);
    EXPECT_EQ(mw_->lastSignFlowTargetWidgetForTesting(), 3);
}

// A widget index the page does not have (a stale index after the page
// changed under the tool) says so instead of returning silently.
TEST_F(SelectToolSignsField, UnreadableWidgetSaysSoAndDoesNotSign)
{
    ASSERT_NO_FATAL_FAILURE(copyFixture("sig_field_external.pdf"));
    ASSERT_NO_FATAL_FAILURE(openWindow(workPdf_, /*withFormTool=*/true));
    ASSERT_TRUE(static_cast<bool>(formTool()->signatureFieldActivated));
    cancelInputs();

    formTool()->signatureFieldActivated(0, 99);
    spin(100);

    EXPECT_EQ(mw_->signFlowEntryCountForTesting(), 0);
    EXPECT_TRUE(mw_->lastSignatureClickFeedbackForTesting().contains(
        QStringLiteral("could not be read")))
        << "feedback: '" << mw_->lastSignatureClickFeedbackForTesting().toStdString() << "'";
}
