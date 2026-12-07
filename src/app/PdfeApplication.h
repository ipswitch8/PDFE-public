// -*- coding: utf-8 -*-
//
// GitHub #482 — the event-loop boundary for PDFE's own exceptions.
//
// Before this class, src/main.cpp built a plain QApplication and app.exec()
// had no try. Any pdfe::core::PdfeException that escaped an event handler,
// slot or queued call reached std::terminate -> CrashHandler::terminateHandler
// ("PDFE has encountered an error ... will now close") and the process aborted,
// taking every unsaved edit since the last autosave with it. The audit counted
// ~445 calls from src/ui into throwing core code with no enclosing try, so
// guarding them one by one was not a plan.
//
// POLICY (owner direction, from the issue's suggested approach):
//   * pdfe::core::PdfeException and its subclasses (MuPdfException,
//     QpdfException, IoException) are PDFE's own, *expected-failure*
//     exceptions — a malformed file, an out-of-range page, a refused save.
//     When one escapes a handler, notify() catches it, logs it with the
//     receiver and event type, reports it once WITHOUT a modal, and returns:
//     the application keeps running with the user's work.
//   * Everything else — std::bad_alloc, any other std::exception, a non-std
//     throw — is NOT caught here. It propagates out of notify(), out of
//     exec(), and reaches std::terminate -> the crash handler exactly as
//     before. A genuine fault still produces a crash report and a minidump.
//
// What "continue" means: the handler that threw was unwound part-way. The
// document is not rolled back; whatever the handler had already done stays
// done. That is the trade the issue names, and it is the right one for the
// class of exception caught here (they are thrown before or instead of a
// mutation, as refusals), whereas terminating loses everything for certain.

#pragma once

#include <QApplication>

#include <functional>
#include <string>

class QEvent;
class QObject;

namespace pdfe::app {

/// What a contained exception looks like to whoever reports it.
struct ContainedException {
    std::string what;           ///< exception message
    std::string exceptionType;  ///< "PdfeException", "MuPdfException", ...
    std::string receiverClass;  ///< metaObject()->className() of the receiver
    std::string receiverName;   ///< objectName() of the receiver (may be empty)
    int eventType = 0;          ///< QEvent::Type the receiver was handling
};

using ContainedExceptionReporter = std::function<void(const ContainedException&)>;

class PdfeApplication : public QApplication {
    Q_OBJECT
public:
    PdfeApplication(int& argc, char** argv);
    ~PdfeApplication() override;

    bool notify(QObject* receiver, QEvent* event) override;

    /// Install the reporter (main.cpp: status bar; tests: a recorder). Pass
    /// nullptr for the default, which only logs. Returns the previous one so
    /// a test can restore it.
    static ContainedExceptionReporter
    setContainedExceptionReporter(ContainedExceptionReporter reporter);

    /// How many PdfeExceptions notify() has contained in this process.
    static int containedExceptionCount();

    /// The production reporter (installed by main.cpp): a message on the
    /// active main window's status bar, else any visible QMainWindow's.
    /// Non-modal by design — a modal box would run a nested event loop inside
    /// the handler that has just failed.
    static ContainedExceptionReporter statusBarReporter();
};

} // namespace pdfe::app
