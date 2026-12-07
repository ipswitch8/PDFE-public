// -*- coding: utf-8 -*-
//
// GitHub #478 (second half) — process-wide modal watchdog for pdfe_tests.
//
// THE WEDGE THIS BOUNDS
// ---------------------
// A test that pops an UNEXPECTED app-modal dialog (e.g. MainWindow's
// "Save Error" box, which GitHub #477's save failure raised) wedges its whole
// shard: the modal's exec() spins the event loop forever, pywinauto's UIA
// backend cannot see a Qt app-modal from outside, and shards are sequential —
// measured cost in the v0.5.6 regression run: ~8 hours, shards 8-15 never ran.
//
// WHAT THIS DOES
// --------------
// A repeating 1 s timer (installed once in test_main.cpp, firing whenever any
// test spins the event loop — which is precisely the wedge condition) scans
// the application's top-level widgets for visible modal ones. A modal that
// stays visible past the threshold is:
//   1. named on stderr (class, objectName, windowTitle),
//   2. recorded as a gtest failure on the CURRENT test (Qt timers fire on the
//      main thread, so ADD_FAILURE attributes correctly), and
//   3. closed (QDialog::reject(), else close()) so the test can finish.
//
// Legitimate dialog tests run their modals for milliseconds-to-seconds and are
// never touched by the 60 s default threshold. The threshold is re-read from
// PDFE_TEST_MODAL_WATCHDOG_MS on every scan so the watchdog's own test can
// lower it at runtime; the test hook below lets that test consume the trigger
// instead of failing itself.
//
// Native (non-Qt) modals are out of scope here: CRT/WER dialogs are already
// suppressed by installCrashGuards() in test_main.cpp, and the common file
// dialogs are never reachable in the harness (PDFE_TEST_PIPES seams feed the
// paths instead).

#pragma once

#include <gtest/gtest.h>

#include <QApplication>
#include <QByteArray>
#include <QDateTime>
#include <QDialog>
#include <QPointer>
#include <QTimer>
#include <QWidget>

#include <cstdio>
#include <functional>
#include <map>
#include <string>

namespace pdfe_test {

using ModalWatchdogHook = std::function<void(QWidget*, const std::string&)>;

namespace modal_watchdog_detail {

inline ModalWatchdogHook& hookRef()
{
    static ModalWatchdogHook hook;
    return hook;
}

inline qint64 thresholdMs()
{
    const QByteArray env = qgetenv("PDFE_TEST_MODAL_WATCHDOG_MS");
    if (!env.isEmpty()) {
        bool ok = false;
        const qint64 v = env.toLongLong(&ok);
        if (ok && v > 0) return v;
    }
    return 60000;  // no legitimate test leaves a modal unattended this long
}

inline void scan()
{
    // QPointer keys: a dialog destroyed between scans nulls out and is pruned.
    static std::map<QWidget*, QPair<QPointer<QWidget>, qint64>> seen;

    const qint64 now = QDateTime::currentMSecsSinceEpoch();
    const qint64 limit = thresholdMs();

    // Prune entries whose widget is gone or no longer a visible modal.
    for (auto it = seen.begin(); it != seen.end();) {
        QWidget* w = it->second.first.data();
        if (!w || !w->isVisible() || !w->isModal()) {
            it = seen.erase(it);
        } else {
            ++it;
        }
    }

    const QWidgetList tops = QApplication::topLevelWidgets();
    for (QWidget* w : tops) {
        if (!w || !w->isVisible() || !w->isModal()) continue;
        auto it = seen.find(w);
        if (it == seen.end()) {
            seen.emplace(w, qMakePair(QPointer<QWidget>(w), now));
            continue;
        }
        if (now - it->second.second < limit) continue;

        // Past the threshold: name it, fail the current test (unless the
        // watchdog's own test consumes the trigger), close it, forget it.
        const std::string desc =
            std::string(w->metaObject()->className()) + " objectName='"
            + w->objectName().toStdString() + "' title='"
            + w->windowTitle().toStdString() + "'";
        std::fprintf(stderr,
                     "[ModalWatchdog] unattended modal past %lld ms: %s — "
                     "closing it (GitHub #478)\n",
                     static_cast<long long>(limit), desc.c_str());
        std::fflush(stderr);

        if (hookRef()) {
            hookRef()(w, desc);
        } else {
            ADD_FAILURE() << "unattended modal dialog wedged the test for "
                          << limit << " ms: " << desc
                          << " — closed by the modal watchdog (GitHub #478)";
        }

        if (auto* d = qobject_cast<QDialog*>(w)) {
            d->reject();
        } else {
            w->close();
        }
        seen.erase(it);
    }
}

}  // namespace modal_watchdog_detail

/// Install the watchdog once, after QApplication exists. The timer fires only
/// while some test spins an event loop — exactly the wedge condition.
inline void installModalWatchdog()
{
    auto* timer = new QTimer(qApp);
    timer->setInterval(1000);
    QObject::connect(timer, &QTimer::timeout,
                     [] { modal_watchdog_detail::scan(); });
    timer->start();
}

/// Test seam: when set, a triggered watchdog calls the hook INSTEAD of
/// ADD_FAILURE, so the watchdog's own test can observe the trigger and stay
/// green. Pass nullptr to restore the failing behaviour.
inline void setModalWatchdogHookForTest(ModalWatchdogHook hook)
{
    modal_watchdog_detail::hookRef() = std::move(hook);
}

}  // namespace pdfe_test
