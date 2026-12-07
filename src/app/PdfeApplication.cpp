// -*- coding: utf-8 -*-
// GitHub #482 — see PdfeApplication.h for the policy and its reasoning.

#include "app/PdfeApplication.h"

#include "core/Error.h"

#include <QEvent>
#include <QMainWindow>
#include <QStatusBar>
#include <QWidget>
#include <QLoggingCategory>
#include <QObject>
#include <QString>

#include <atomic>
#include <mutex>
#include <typeinfo>
#include <utility>

Q_LOGGING_CATEGORY(lcContained, "pdfe.app.contained")

namespace pdfe::app {

namespace {

std::mutex& reporterMutex()
{
    static std::mutex m;
    return m;
}

ContainedExceptionReporter& reporterRef()
{
    static ContainedExceptionReporter r;
    return r;
}

std::atomic<int>& countRef()
{
    static std::atomic<int> n{0};
    return n;
}

const char* exceptionTypeName(const core::PdfeException& ex)
{
    if (dynamic_cast<const core::MuPdfException*>(&ex)) return "MuPdfException";
    if (dynamic_cast<const core::QpdfException*>(&ex)) return "QpdfException";
    if (dynamic_cast<const core::IoException*>(&ex)) return "IoException";
    return "PdfeException";
}

void report(QObject* receiver, QEvent* event, const core::PdfeException& ex)
{
    ContainedException info;
    info.what = ex.what();
    info.exceptionType = exceptionTypeName(ex);
    if (receiver) {
        info.receiverClass = receiver->metaObject()->className();
        info.receiverName = receiver->objectName().toStdString();
    }
    info.eventType = event ? static_cast<int>(event->type()) : 0;
    countRef().fetch_add(1);

    // Always logged, whoever else is told: the log is where a support report
    // finds it, and it names the handler that let the exception out.
    qCCritical(lcContained).noquote()
        << QStringLiteral("contained %1 escaping %2 '%3' (event type %4): %5")
               .arg(QString::fromStdString(info.exceptionType),
                    QString::fromStdString(info.receiverClass),
                    QString::fromStdString(info.receiverName))
               .arg(info.eventType)
               .arg(QString::fromStdString(info.what));

    ContainedExceptionReporter r;
    {
        std::lock_guard<std::mutex> lock(reporterMutex());
        r = reporterRef();
    }
    if (r) {
        // A reporter that throws must not turn a contained exception into an
        // uncontained one.
        try {
            r(info);
        } catch (...) {
            qCCritical(lcContained) << "contained-exception reporter threw; ignored";
        }
    }
}

} // namespace

PdfeApplication::PdfeApplication(int& argc, char** argv)
    : QApplication(argc, argv)
{
}

PdfeApplication::~PdfeApplication() = default;

bool PdfeApplication::notify(QObject* receiver, QEvent* event)
{
    try {
        return QApplication::notify(receiver, event);
    } catch (const core::PdfeException& ex) {
        // Only PDFE's own expected-failure exceptions are contained. Anything
        // else is deliberately NOT caught: it leaves notify(), leaves exec(),
        // and reaches std::terminate -> the crash handler, as before #482.
        report(receiver, event, ex);
        return false;
    }
}

ContainedExceptionReporter
PdfeApplication::setContainedExceptionReporter(ContainedExceptionReporter reporter)
{
    std::lock_guard<std::mutex> lock(reporterMutex());
    return std::exchange(reporterRef(), std::move(reporter));
}

int PdfeApplication::containedExceptionCount()
{
    return countRef().load();
}

ContainedExceptionReporter PdfeApplication::statusBarReporter()
{
    return [](const ContainedException& ex) {
        QMainWindow* target = qobject_cast<QMainWindow*>(QApplication::activeWindow());
        if (!target) {
            for (QWidget* w : QApplication::topLevelWidgets()) {
                if (auto* mw = qobject_cast<QMainWindow*>(w); mw && mw->isVisible()) {
                    target = mw;
                    break;
                }
            }
        }
        if (target && target->statusBar()) {
            target->statusBar()->showMessage(
                QApplication::translate("PdfeApplication",
                                        "The operation could not be completed: %1")
                    .arg(QString::fromStdString(ex.what)),
                15000);
        }
    };
}

} // namespace pdfe::app
