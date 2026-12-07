// -*- coding: utf-8 -*-
//
// A new form field never takes a name the document already uses (DCA 0135,
// "Defect D" of the 2026-11-28 form/sign investigation).
//
// THE DEFECT
// ----------
// MainWindow::createFormField named fields "Field<N>" from a function-static
// counter. The counter started at 1 in every process and never looked at the
// document, so the first field placed in a reopened document was "Field1"
// again, next to the "Field1" it already had. The signing flow named the field
// it creates "Signature", every time. Two fields with one fully qualified name
// are one field to a conforming reader: they share a value, and a form-data
// export or import addresses both.
//
// WHAT THESE TESTS HOLD
// ---------------------
// Fields are placed with the real Form Tool (and the real signing flow) in a
// real MainWindow, the document is saved, and the SAVED FILE is read with
// MuPDF directly, not through FormManager: the names of every node of the
// /AcroForm field tree that carries a /T, non-terminal ones included, fully
// qualified (tests/helpers/form_field_names.h). No name may occur twice.
//
// RED ON THE UNFIXED CODE, ONE TEST PER PROCESS. The defect is per process: the
// old counter's value depends on how many fields the process has created so
// far, so inside one long test run most of these would pass by accident on
// the unfixed code. They were recorded red one process each (the counter at
// 0), see the pipeline's evidence/phase-3/. NamesAreChosenPerDocumentNotPer
// Process is the exception: it is red at any counter value.
//
// No text is typed in this file. The save is Ctrl+S as a key chord to the
// window (tests/helpers/form_window_fixture.h).

#include <gtest/gtest.h>

#include "helpers/form_field_names.h"
#include "helpers/form_window_fixture.h"

#include "signatures/SignatureData.h"
#include "signatures/SignatureManager.h"

#include <set>

using namespace pdfe;

using pdfe::test::duplicatesIn;
using pdfe::test::joined;
using pdfe::test::treeNamesInFile;

class FormFieldUniqueNames : public pdfe::test::FormWindowFixture {
protected:
    // Ctrl+S as a key chord to the window, whichever widget has the focus.
    void saveWithCtrlS()
    {
        ASSERT_TRUE(pressShortcutOf(QStringLiteral("saveAction"), QApplication::focusWidget()));
        ASSERT_TRUE(undo_->isClean()) << "the save did not complete";
    }

    // The saved file's field-tree names contain no duplicate.
    void expectNoDuplicateNames(const std::filesystem::path& path, std::size_t expectedCount,
                                std::vector<std::string>* namesOut = nullptr)
    {
        std::vector<std::string> names;
        ASSERT_TRUE(treeNamesInFile(path, &names)) << "cannot read " << path;
        EXPECT_EQ(names.size(), expectedCount) << "names: " << joined(names);
        EXPECT_EQ(duplicatesIn(names), "")
            << "the document has two fields with one name. All names: " << joined(names);
        if (namesOut) *namesOut = names;
    }

    // test_single.pdf with the given fields added by a FormManager of the
    // test's own, saved to workPdf_: a document "from an earlier session".
    void makeDocumentWithFields(const std::vector<std::string>& names)
    {
        ASSERT_NO_FATAL_FAILURE(copyFixture("test_single.pdf"));
        auto ctx = std::make_shared<core::MuPdfContext>();
        auto doc = core::Document::open(ctx, workPdf_);
        ASSERT_NE(doc, nullptr);
        forms::FormManager mgr(ctx);
        {
            auto page = doc->page(0);
            qreal y = 400;
            for (const auto& n : names) {
                ASSERT_GE(mgr.createFormField(page.get(), forms::FormFieldType::Text,
                                              QRectF(100, y, 200, 30), n),
                          0);
                y += 50;
            }
        }
        ASSERT_NO_THROW(doc->save(workPdf_));
        doc.reset();
        std::vector<std::string> saved;
        ASSERT_TRUE(treeNamesInFile(workPdf_, &saved));
        ASSERT_EQ(saved, names) << "premise: the document holds exactly these fields";
    }

    ui::MainWindow::SignFlowTestInputs signInputs(const std::filesystem::path& savePath) const
    {
        ui::MainWindow::SignFlowTestInputs in;
        in.dialogAccepted = true;
        in.pfxPath = QString::fromStdString(
            (std::filesystem::path(TEST_FIXTURES_DIR) / "test_signer.pfx").string());
        in.pfxPassword = QStringLiteral("test123");
        in.savePath = QString::fromStdString(savePath.string());
        in.suppressErrorDialogs = true;
        return in;
    }
};

// The user's file in miniature: the document already has Field1 and Field2.
TEST_F(FormFieldUniqueNames, ANewFieldAvoidsField1AndField2AlreadyInTheDocument)
{
    ASSERT_NO_FATAL_FAILURE(makeDocumentWithFields({"Field1", "Field2"}));
    ASSERT_NO_FATAL_FAILURE(openWindow(workPdf_));

    forms::FormFieldData created;
    ASSERT_NO_FATAL_FAILURE(
        placeField(forms::FormFieldType::Text, QRectF(100, 120, 240, 40), &created));
    EXPECT_NE(created.fieldName, "Field1");
    EXPECT_NE(created.fieldName, "Field2");
    EXPECT_EQ(created.fieldName, "Field3") << "the first free Field<N>";

    ASSERT_NO_FATAL_FAILURE(saveWithCtrlS());
    expectNoDuplicateNames(workPdf_, 3);
}

// A signature-type field placed with the Form Tool is named the same way.
TEST_F(FormFieldUniqueNames, ASignatureFieldPlacedWithTheFormToolAvoidsExistingNames)
{
    ASSERT_NO_FATAL_FAILURE(makeDocumentWithFields({"Field1"}));
    ASSERT_NO_FATAL_FAILURE(openWindow(workPdf_));

    forms::FormFieldData created;
    ASSERT_NO_FATAL_FAILURE(
        placeField(forms::FormFieldType::Signature, QRectF(100, 120, 240, 60), &created));
    EXPECT_EQ(created.fieldName, "Field2");

    ASSERT_NO_FATAL_FAILURE(saveWithCtrlS());
    expectNoDuplicateNames(workPdf_, 2);
}

// Create, save, close the window; open the file in a NEW MainWindow and create
// again. Nothing carried over in memory may be what keeps the names apart.
TEST_F(FormFieldUniqueNames, AFieldCreatedAfterReopeningInAFreshWindowGetsItsOwnName)
{
    ASSERT_NO_FATAL_FAILURE(makeDocumentWithFields({"Field1"}));

    ASSERT_NO_FATAL_FAILURE(openWindow(workPdf_));
    forms::FormFieldData first;
    ASSERT_NO_FATAL_FAILURE(
        placeField(forms::FormFieldType::Text, QRectF(100, 120, 240, 40), &first));
    ASSERT_NO_FATAL_FAILURE(saveWithCtrlS());
    expectNoDuplicateNames(workPdf_, 2);

    mw_->clearRecoveryForTesting();
    mw_.reset();
    canvas_ = nullptr;
    undo_ = nullptr;
    QApplication::processEvents();

    ASSERT_NO_FATAL_FAILURE(openWindow(workPdf_));
    forms::FormFieldData second;
    ASSERT_NO_FATAL_FAILURE(
        placeField(forms::FormFieldType::Text, QRectF(100, 200, 240, 40), &second));
    ASSERT_NO_FATAL_FAILURE(saveWithCtrlS());

    std::vector<std::string> names;
    expectNoDuplicateNames(workPdf_, 3, &names);
    EXPECT_EQ(first.fieldName, "Field2");
    EXPECT_EQ(second.fieldName, "Field3");
}

// The name comes from the document, not from how many fields this process has
// created: the first field of each of two fresh documents is "Field1".
TEST_F(FormFieldUniqueNames, NamesAreChosenPerDocumentNotPerProcess)
{
    std::string firstNames[2];
    for (int i = 0; i < 2; ++i) {
        const auto path = dir_ / ("doc" + std::to_string(i) + ".pdf");
        std::filesystem::copy_file(std::filesystem::path(TEST_FIXTURES_DIR) / "test_single.pdf",
                                   path);
        ASSERT_NO_FATAL_FAILURE(openWindow(path));
        ASSERT_TRUE(liveFields().empty()) << "premise: the document has no fields";
        forms::FormFieldData created;
        ASSERT_NO_FATAL_FAILURE(
            placeField(forms::FormFieldType::Text, QRectF(100, 120, 240, 40), &created));
        firstNames[i] = created.fieldName;
        mw_->clearRecoveryForTesting();
        mw_.reset();
        canvas_ = nullptr;
        undo_ = nullptr;
        QApplication::processEvents();
    }
    EXPECT_EQ(firstNames[0], "Field1");
    EXPECT_EQ(firstNames[1], "Field1")
        << "the second document's first field was numbered after the first document's";
}

// "Field1" exists only as a NON-TERMINAL field (it has a child field,
// "Field1.child"). A new top-level field called "Field1" would be a second
// node with that fully qualified name.
TEST_F(FormFieldUniqueNames, ANonTerminalFieldNameIsNotReused)
{
    ASSERT_NO_FATAL_FAILURE(copyFixture("test_single.pdf"));
    ASSERT_TRUE(pdfe::test::editFieldTree(workPdf_, pdfe::test::TreeEdit::AddHierarchy));
    {
        std::vector<std::string> before;
        ASSERT_TRUE(treeNamesInFile(workPdf_, &before));
        ASSERT_EQ(before, (std::vector<std::string>{"Field1", "Field1.child", "Field2"}))
            << "premise: a non-terminal Field1 with one child, and a terminal Field2";
        // And the only widgets are the child's and Field2's: no widget is
        // called "Field1", so a per-page or per-widget scan cannot see it.
        std::set<std::string> widgetNames;
        for (const auto& f : pdfe::test::fieldsInFile(workPdf_)) widgetNames.insert(f.fieldName);
        ASSERT_EQ(widgetNames, (std::set<std::string>{"Field1.child", "Field2"}));
    }
    ASSERT_NO_FATAL_FAILURE(openWindow(workPdf_));

    forms::FormFieldData created;
    ASSERT_NO_FATAL_FAILURE(
        placeField(forms::FormFieldType::Text, QRectF(100, 120, 240, 40), &created));
    EXPECT_NE(created.fieldName, "Field1") << "the name of a non-terminal field was reused";
    EXPECT_NE(created.fieldName, "Field2");
    EXPECT_NE(created.fieldName, "Field1.child");
    EXPECT_EQ(created.fieldName, "Field3");

    ASSERT_NO_FATAL_FAILURE(saveWithCtrlS());
    expectNoDuplicateNames(workPdf_, 4);
}

// A field on ANOTHER page counts: the walk is over the document.
TEST_F(FormFieldUniqueNames, AFieldOnAnotherPageCounts)
{
    const auto src = std::filesystem::path(TEST_FIXTURES_DIR) / "test_3page.pdf";
    ASSERT_TRUE(std::filesystem::exists(src));
    workPdf_ = dir_ / "work.pdf";
    std::filesystem::copy_file(src, workPdf_);
    {
        auto ctx = std::make_shared<core::MuPdfContext>();
        auto doc = core::Document::open(ctx, workPdf_);
        ASSERT_NE(doc, nullptr);
        ASSERT_GE(doc->pageCount(), 3);
        forms::FormManager mgr(ctx);
        {
            auto last = doc->page(doc->pageCount() - 1);
            ASSERT_GE(mgr.createFormField(last.get(), forms::FormFieldType::Text,
                                          QRectF(100, 100, 200, 30), "Field1"),
                      0);
        }
        ASSERT_NO_THROW(doc->save(workPdf_));
    }
    ASSERT_NO_FATAL_FAILURE(openWindow(workPdf_));

    forms::FormFieldData created;
    ASSERT_NO_FATAL_FAILURE(
        placeField(forms::FormFieldType::Text, QRectF(100, 120, 240, 40), &created));
    ASSERT_EQ(created.pageIndex, 0);
    EXPECT_EQ(created.fieldName, "Field2") << "Field1 is on the last page";

    ASSERT_NO_FATAL_FAILURE(saveWithCtrlS());
    expectNoDuplicateNames(workPdf_, 2);
}

// The signing flow creates its field as "Signature". A document that already
// has a field of that name must get a different one.
TEST_F(FormFieldUniqueNames, TheSignFlowDoesNotReuseAnExistingFieldNamedSignature)
{
    ASSERT_NO_FATAL_FAILURE(makeDocumentWithFields({"Signature"}));
    ASSERT_NO_FATAL_FAILURE(openWindow(workPdf_, /*withFormTool=*/false));
    const auto signedPdf = dir_ / "signed.pdf";
    mw_->setSignFlowTestInputsForTesting(signInputs(signedPdf));

    mw_->triggerSignDocumentForTesting();
    settle();
    ASSERT_TRUE(mw_->lastSigningErrorForTesting().isEmpty())
        << mw_->lastSigningErrorForTesting().toStdString();
    ASSERT_TRUE(std::filesystem::exists(signedPdf));

    std::vector<std::string> names;
    expectNoDuplicateNames(signedPdf, 2, &names);
    // The text field kept its name; the signature got another.
    auto ctx = std::make_shared<core::MuPdfContext>();
    auto doc = core::Document::open(ctx, signedPdf);
    ASSERT_NE(doc, nullptr);
    signatures::SignatureManager sigs(ctx);
    const auto list = sigs.listSignatures(doc.get());
    ASSERT_EQ(list.size(), 1u);
    EXPECT_TRUE(list[0].isSigned);
    EXPECT_NE(list[0].fieldName, "Signature");
}

// Sign Document twice in one session. Each sign creates a field; the second
// must not be called what the first one is.
TEST_F(FormFieldUniqueNames, ASecondSignCreatedFieldGetsItsOwnName)
{
    ASSERT_NO_FATAL_FAILURE(copyFixture("test_single.pdf"));
    ASSERT_NO_FATAL_FAILURE(openWindow(workPdf_, /*withFormTool=*/false));

    const auto first = dir_ / "signed_once.pdf";
    mw_->setSignFlowTestInputsForTesting(signInputs(first));
    mw_->triggerSignDocumentForTesting();
    settle();
    ASSERT_TRUE(mw_->lastSigningErrorForTesting().isEmpty())
        << mw_->lastSigningErrorForTesting().toStdString();
    ASSERT_EQ(mw_->signatureFieldCountForTesting(), 1);

    const auto second = dir_ / "signed_twice.pdf";
    auto in = signInputs(second);
    in.hasFieldGeometry = true;
    in.fieldRect = QRectF(50, 200, 200, 60);
    in.fieldPageIndex = 0;
    mw_->setSignFlowTestInputsForTesting(in);
    mw_->triggerSignDocumentForTesting();
    settle();
    ASSERT_TRUE(mw_->lastSigningErrorForTesting().isEmpty())
        << "premise: the second sign must succeed; got: "
        << mw_->lastSigningErrorForTesting().toStdString();
    ASSERT_EQ(mw_->signatureFieldCountForTesting(), 2);

    expectNoDuplicateNames(second, 2);
}
