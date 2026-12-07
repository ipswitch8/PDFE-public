// -*- coding: utf-8 -*-
//
// A shown, active MainWindow with the Form Tool on a one-page document, for
// tests that type into form fields (DCA 0134).
//
// Everything a test types goes through tests/helpers/real_keyboard.h: focus is
// given by a real mouse click at the field's own rectangle (read back from the
// document and mapped with PdfCanvas::canvasRectFromPdf), the focus widget is
// asserted, and the keys are delivered to the top-level QWindow. A shortcut is
// sent as the key chord its QAction declares, to the window, so it reaches the
// action through Qt's shortcut map the way a pressed key does.
//
// The fixture also keeps the test off the user's machine: QStandardPaths test
// mode (recovery sidecars), a temp directory for every file, the application's
// settings redirected to a file in that directory (PDFE_SETTINGS_PATH), and a
// watchdog that closes and reports any modal dialog or popup.

#pragma once

#include <gtest/gtest.h>

#include "core/AutosaveManager.h"
#include "core/Document.h"
#include "core/MuPdfContext.h"
#include "core/Page.h"
#include "core/UndoManager.h"
#include "forms/FormFieldData.h"
#include "forms/FormFieldType.h"
#include "forms/FormManager.h"
#include "forms/FormTool.h"
#include "ui/MainWindow.h"
#include "ui/PdfCanvas.h"

#include "helpers/real_keyboard.h"

#include <QAction>
#include <QApplication>
#include <QElapsedTimer>
#include <QFile>
#include <QImage>
#include <QKeySequence>
#include <QStandardPaths>
#include <QTemporaryDir>
#include <QTimer>

#include <filesystem>
#include <memory>
#include <optional>
#include <string>
#include <vector>

namespace pdfe::test {

/// Every field of the PDF at @p path, all pages, through a document and a
/// FormManager of the caller's own (never the window's).
inline std::vector<forms::FormFieldData> fieldsInFile(const std::filesystem::path& path)
{
    std::vector<forms::FormFieldData> out;
    auto ctx = std::make_shared<core::MuPdfContext>();
    auto doc = core::Document::open(ctx, path);
    if (!doc) return out;
    forms::FormManager mgr(ctx);
    for (int p = 0; p < doc->pageCount(); ++p) {
        auto page = doc->page(p);
        for (auto& f : mgr.getFormFields(page.get())) out.push_back(std::move(f));
    }
    return out;
}

inline std::optional<forms::FormFieldData> fieldInFile(const std::filesystem::path& path,
                                                       const std::string& name)
{
    for (auto& f : fieldsInFile(path))
        if (f.fieldName == name) return f;
    return std::nullopt;
}

/// How many dark pixels the page raster has inside @p field's rectangle, a few
/// points in from the border. An empty field created by the Form Tool has
/// none (a light background inside a border); a field showing text has some.
/// This is the "does the field still draw its value" oracle: it reads the
/// appearance the file carries, not the value string.
inline int inkInField(core::Document* doc, const forms::FormFieldData& field)
{
    if (!doc) return -1;
    auto page = doc->page(field.pageIndex);
    if (!page) return -1;
    const float scale = 2.0f;
    const QImage img = page->render(QRectF(), scale);
    if (img.isNull()) return -1;
    const QRectF inner = field.rect.adjusted(3, 3, -3, -3);
    const QRect px(static_cast<int>(inner.left() * scale), static_cast<int>(inner.top() * scale),
                   static_cast<int>(inner.width() * scale),
                   static_cast<int>(inner.height() * scale));
    int dark = 0;
    for (int y = px.top(); y <= px.bottom(); ++y) {
        for (int x = px.left(); x <= px.right(); ++x) {
            if (!img.rect().contains(x, y)) continue;
            if (qGray(img.pixel(x, y)) < 110) ++dark;
        }
    }
    return dark;
}

inline int inkInFieldOfFile(const std::filesystem::path& path, const forms::FormFieldData& field)
{
    auto ctx = std::make_shared<core::MuPdfContext>();
    auto doc = core::Document::open(ctx, path);
    return inkInField(doc.get(), field);
}

class FormWindowFixture : public ::testing::Test {
protected:
    /// 0: leave the production 30 s autosave interval, so no tick happens
    /// inside a test. Otherwise the interval in milliseconds (floor 250).
    virtual int autosaveIntervalMs() const { return 0; }

    void SetUp() override
    {
        savedTestMode_ = QStandardPaths::isTestModeEnabled();
        QStandardPaths::setTestModeEnabled(true);

        hadInterval_ = qEnvironmentVariableIsSet("PDFE_AUTOSAVE_INTERVAL_MS");
        savedInterval_ = qgetenv("PDFE_AUTOSAVE_INTERVAL_MS");
        if (autosaveIntervalMs() > 0) {
            qputenv("PDFE_AUTOSAVE_INTERVAL_MS", QByteArray::number(autosaveIntervalMs()));
        } else {
            qunsetenv("PDFE_AUTOSAVE_INTERVAL_MS");
        }

        tempDir_ = std::make_unique<QTemporaryDir>();
        ASSERT_TRUE(tempDir_->isValid());
        dir_ = std::filesystem::path(tempDir_->path().toStdString());

        // The application's settings go to a file of the test's own. The test
        // binary runs under the product's settings identity, and opening a
        // file records it in the recent-files list and the last-used
        // directory: without this every test here wrote those into the
        // settings file of the account that runs the tests (DCA 0136,
        // FormWindowFixtureSettings). PDFE_SETTINGS_PATH is the seam
        // pdfe::app::AppSettings reads each time one is constructed.
        hadSettingsPath_ = qEnvironmentVariableIsSet("PDFE_SETTINGS_PATH");
        savedSettingsPath_ = qgetenv("PDFE_SETTINGS_PATH");
        qputenv("PDFE_SETTINGS_PATH",
                QFile::encodeName(tempDir_->filePath(QStringLiteral("settings.ini"))));

        modalWatcher_ = std::make_unique<QTimer>();
        QObject::connect(modalWatcher_.get(), &QTimer::timeout, [this]() {
            if (QWidget* w = QApplication::activeModalWidget()) {
                modalsSeen_ += QStringLiteral("modal '") + w->windowTitle() + QStringLiteral("' | ");
                w->close();
            }
            if (QWidget* w = QApplication::activePopupWidget()) {
                modalsSeen_ += QStringLiteral("popup '") + w->objectName() + QStringLiteral("' | ");
                w->close();
            }
        });
        modalWatcher_->start(20);
    }

    void TearDown() override
    {
        if (mw_) {
            mw_->setSignFlowTestInputsForTesting(std::nullopt);
            mw_->clearRecoveryForTesting();
        }
        mw_.reset();
        QApplication::processEvents();
        if (modalWatcher_) modalWatcher_->stop();
        modalWatcher_.reset();
        // After the window is gone: its teardown may still write settings.
        if (hadSettingsPath_) {
            qputenv("PDFE_SETTINGS_PATH", savedSettingsPath_);
        } else {
            qunsetenv("PDFE_SETTINGS_PATH");
        }
        tempDir_.reset();
        if (hadInterval_) {
            qputenv("PDFE_AUTOSAVE_INTERVAL_MS", savedInterval_);
        } else {
            qunsetenv("PDFE_AUTOSAVE_INTERVAL_MS");
        }
        QStandardPaths::setTestModeEnabled(savedTestMode_);
        EXPECT_TRUE(modalsSeen_.isEmpty())
            << "a modal dialog or popup was raised: " << modalsSeen_.toStdString();
    }

    static void settle()
    {
        for (int i = 0; i < 5; ++i) QApplication::processEvents();
    }

    static void spin(int ms)
    {
        QElapsedTimer t;
        t.start();
        while (t.elapsed() < ms) QApplication::processEvents(QEventLoop::AllEvents, 20);
    }

    /// Copy the fixture @p name into the temp directory as "work.pdf".
    void copyFixture(const char* name)
    {
        const auto src = std::filesystem::path(TEST_FIXTURES_DIR) / name;
        ASSERT_TRUE(std::filesystem::exists(src)) << name << " fixture missing";
        workPdf_ = dir_ / "work.pdf";
        std::filesystem::copy_file(src, workPdf_);
    }

    /// The window openWindow() opens. A fixture that needs a MainWindow
    /// subclass (to answer the close prompt, say) overrides this.
    virtual std::unique_ptr<ui::MainWindow> makeWindow()
    {
        return std::make_unique<ui::MainWindow>();
    }

    /// A shown, active MainWindow on @p path with the Form Tool current.
    void openWindow(const std::filesystem::path& path, bool withFormTool = true)
    {
        mw_ = makeWindow();
        mw_->resize(1280, 900);
        ASSERT_TRUE(realkb::showAndActivate(mw_.get()));
        mw_->openFile(QString::fromStdString(path.string()));
        settle();
        ASSERT_NE(mw_->documentForTesting(), nullptr);
        canvas_ = mw_->canvasForTesting();
        ASSERT_NE(canvas_, nullptr);
        undo_ = mw_->findChild<commands::UndoManager*>();
        ASSERT_NE(undo_, nullptr);
        if (withFormTool) {
            ASSERT_TRUE(mw_->activateToolByObjectName(QStringLiteral("formToolAction")));
            settle();
            ASSERT_NE(formTool(), nullptr);
        }
    }

    forms::FormTool* formTool() const
    {
        return canvas_ ? dynamic_cast<forms::FormTool*>(canvas_->currentTool()) : nullptr;
    }

    /// The fields of the LIVE document, through a FormManager of the test's own.
    std::vector<forms::FormFieldData> liveFields() const
    {
        std::vector<forms::FormFieldData> out;
        auto* doc = mw_->documentForTesting();
        if (!doc) return out;
        forms::FormManager mgr(doc->context());
        for (int p = 0; p < doc->pageCount(); ++p) {
            auto pg = doc->page(p);
            for (auto& f : mgr.getFormFields(pg.get())) out.push_back(std::move(f));
        }
        return out;
    }

    std::optional<forms::FormFieldData> liveField(const std::string& name) const
    {
        for (auto& f : liveFields())
            if (f.fieldName == name) return f;
        return std::nullopt;
    }

    /// Place a field with the real Form Tool by dragging @p pdfRect on page
    /// 0. Where the field then IS, and what it is called, comes back from the
    /// document. A new field that shares its name with an existing one is
    /// reported by position (the last widget on the page).
    void placeField(forms::FormFieldType type, const QRectF& pdfRect, forms::FormFieldData* out)
    {
        ASSERT_NE(formTool(), nullptr);
        const auto before = liveFields();
        formTool()->setCreationFieldType(type);
        ASSERT_TRUE(canvas_->dragByPdfCoord(0, pdfRect.left(), pdfRect.top(), pdfRect.right(),
                                            pdfRect.bottom()));
        settle();
        const auto after = liveFields();
        ASSERT_EQ(after.size(), before.size() + 1) << "the Form Tool did not create a field";
        // A created widget is appended to its page: the highest index on page 0.
        std::optional<forms::FormFieldData> created;
        for (const auto& f : after) {
            if (f.pageIndex != 0) continue;
            if (!created || f.widgetIndex > created->widgetIndex) created = f;
        }
        ASSERT_TRUE(created.has_value());
        ASSERT_EQ(created->type, type);
        *out = *created;
    }

    QPoint canvasPoint(int page, const QPointF& pdfPoint) const
    {
        return canvas_->canvasRectFromPdf(page, QRectF(pdfPoint.x(), pdfPoint.y(), 1.0, 1.0))
            .center()
            .toPoint();
    }

    /// A real mouse click on the canvas at a PDF point, after which the canvas
    /// must hold the keyboard focus.
    ::testing::AssertionResult clickOnPage(int page, const QPointF& pdfPoint)
    {
        auto clicked = realkb::clickAt(canvas_, canvasPoint(page, pdfPoint));
        settle();
        if (!clicked) return clicked;
        return realkb::focusIsOn(mw_.get(), canvas_);
    }

    ::testing::AssertionResult clickField(const forms::FormFieldData& field)
    {
        return clickOnPage(field.pageIndex, field.rect.center());
    }

    /// A point on the field's page that is in no field, below or above it.
    QPointF emptyPointNear(const forms::FormFieldData& field) const
    {
        auto* doc = mw_->documentForTesting();
        forms::FormManager mgr(doc->context());
        auto pg = doc->page(field.pageIndex);
        const auto info = doc->pageInfo(field.pageIndex);
        for (const qreal dy : {90.0, -90.0, 170.0, -170.0, 250.0}) {
            const QPointF p(field.rect.center().x(), field.rect.center().y() + dy);
            if (p.y() < 10 || p.y() > info.heightPt - 10) continue;
            if (!mgr.getFormFieldAt(pg.get(), p).has_value()) return p;
        }
        ADD_FAILURE() << "no empty point found near field " << field.fieldName;
        return {};
    }

    /// Press the key chord the QAction named @p actionObjectName declares as
    /// its shortcut, on the top-level window, while @p expectedFocus has the
    /// focus. The action is only looked up to READ its shortcut and to check
    /// it is enabled; it is never triggered from here.
    ::testing::AssertionResult pressShortcutOf(const QString& actionObjectName,
                                               QWidget* expectedFocus)
    {
        auto* action = mw_->findChild<QAction*>(actionObjectName);
        if (!action)
            return ::testing::AssertionFailure() << "no action " << actionObjectName.toStdString();
        if (!action->isEnabled())
            return ::testing::AssertionFailure()
                   << actionObjectName.toStdString() << " is disabled";
        const QKeySequence seq = action->shortcut();
        if (seq.count() != 1)
            return ::testing::AssertionFailure()
                   << actionObjectName.toStdString() << " has no single-chord shortcut ('"
                   << seq.toString().toStdString() << "')";
        const QKeyCombination chord = seq[0];
        auto pressed =
            realkb::pressKey(mw_.get(), expectedFocus, chord.key(), chord.keyboardModifiers());
        settle();
        return pressed;
    }

    bool savedTestMode_ = false;
    bool hadInterval_ = false;
    QByteArray savedInterval_;
    bool hadSettingsPath_ = false;
    QByteArray savedSettingsPath_;
    std::unique_ptr<QTemporaryDir> tempDir_;
    std::filesystem::path dir_;
    std::filesystem::path workPdf_;
    std::unique_ptr<QTimer> modalWatcher_;
    QString modalsSeen_;
    std::unique_ptr<ui::MainWindow> mw_;
    ui::PdfCanvas* canvas_ = nullptr;
    commands::UndoManager* undo_ = nullptr;
};

} // namespace pdfe::test
