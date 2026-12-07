// -*- coding: utf-8 -*-
//
// GitHub #478 (second half) — the modal watchdog's own oracle.
//
// Proves the process-wide watchdog installed by test_main.cpp turns an
// unattended app-modal (the shape that wedged the v0.5.6 regression run for
// ~8 hours) into a BOUNDED, attributed event: within threshold + one scan
// interval the modal is detected, described, and closed. The test lowers the
// threshold via PDFE_TEST_MODAL_WATCHDOG_MS (re-read every scan) and consumes
// the trigger through the test hook so this test itself stays green; without
// the hook the same trigger raises ADD_FAILURE on the wedging test, which is
// the production behaviour.

#include <gtest/gtest.h>

#include "helpers/modal_watchdog.h"

#include <QCoreApplication>
#include <QElapsedTimer>
#include <QEventLoop>
#include <QMessageBox>

#include <string>

namespace {

class ModalWatchdogTest : public ::testing::Test {
protected:
    void TearDown() override {
        pdfe_test::setModalWatchdogHookForTest(nullptr);
        qunsetenv("PDFE_TEST_MODAL_WATCHDOG_MS");
    }
};

TEST_F(ModalWatchdogTest, ClosesAndReportsAnUnattendedModalWithinBound) {
    // 400 ms threshold + 1 s scan interval: the watchdog must act well inside
    // the 10 s bound below — versus the unbounded wedge it replaces.
    qputenv("PDFE_TEST_MODAL_WATCHDOG_MS", "400");

    QWidget* triggered = nullptr;
    std::string description;
    pdfe_test::setModalWatchdogHookForTest(
        [&](QWidget* w, const std::string& d) {
            triggered = w;
            description = d;
        });

    QMessageBox box;
    box.setObjectName(QStringLiteral("wedgeProbeBox"));
    box.setWindowTitle(QStringLiteral("Wedge Probe"));
    box.setText(QStringLiteral("An unattended modal the watchdog must close."));
    box.setWindowModality(Qt::ApplicationModal);
    box.show();
    ASSERT_TRUE(box.isVisible());
    ASSERT_TRUE(box.isModal());

    // Spin the event loop the way a wedged exec() would, bounded.
    QElapsedTimer t;
    t.start();
    while (!triggered && t.elapsed() < 10000) {
        QCoreApplication::processEvents(QEventLoop::AllEvents, 50);
    }

    ASSERT_NE(triggered, nullptr)
        << "the watchdog never triggered on an unattended modal within 10 s";
    EXPECT_EQ(triggered, &box);
    EXPECT_NE(description.find("wedgeProbeBox"), std::string::npos)
        << "the report must name the dialog: " << description;
    EXPECT_NE(description.find("Wedge Probe"), std::string::npos)
        << "the report must carry the window title: " << description;

    // The watchdog closed it — the wedge is broken, not merely reported.
    // (reject() hides a shown dialog; one event-loop pass settles it.)
    QCoreApplication::processEvents(QEventLoop::AllEvents, 50);
    EXPECT_FALSE(box.isVisible())
        << "the watchdog reported the modal but did not close it";
}

TEST_F(ModalWatchdogTest, LeavesAPromptlyHandledModalAlone) {
    // A modal shown and closed inside the threshold — the shape of every
    // legitimate dialog test — must never trigger the watchdog.
    qputenv("PDFE_TEST_MODAL_WATCHDOG_MS", "60000");

    bool fired = false;
    pdfe_test::setModalWatchdogHookForTest(
        [&](QWidget*, const std::string&) { fired = true; });

    QMessageBox box;
    box.setObjectName(QStringLiteral("promptlyHandledBox"));
    box.setWindowModality(Qt::ApplicationModal);
    box.show();

    QElapsedTimer t;
    t.start();
    while (t.elapsed() < 1500) {
        QCoreApplication::processEvents(QEventLoop::AllEvents, 50);
    }
    box.close();
    QCoreApplication::processEvents(QEventLoop::AllEvents, 50);

    EXPECT_FALSE(fired)
        << "the watchdog must not fire on a modal handled inside the threshold";
}

}  // namespace
