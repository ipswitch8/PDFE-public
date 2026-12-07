// -*- coding: utf-8 -*-
//
// GitHub #482 — PdfeApplication::notify is the event-loop boundary for PDFE's
// own exceptions. Before it, a PdfeException escaping any handler reached
// std::terminate and the application closed with the user's unsaved work.
//
// These tests run under the real PdfeApplication (tests/test_main.cpp builds
// one), so they exercise the same notify() users get, not a copy of it.
//
//   (b) a PdfeException from a real slot / event handler / queued call is
//       contained: the event loop keeps running, the widgets stay usable, the
//       report is produced and nothing modal appears;
//   (c) every OTHER exception is NOT contained — it propagates out of notify(),
//       which is what takes it to std::terminate and the crash handler in the
//       product. Proved by calling notify() directly, never by aborting.

#include <gtest/gtest.h>

#include "app/PdfeApplication.h"
#include "core/Error.h"

#include <QApplication>
#include <QCoreApplication>
#include <QElapsedTimer>
#include <QEvent>
#include <QEventLoop>
#include <QFile>
#include <QMainWindow>
#include <QProcess>
#include <QProcessEnvironment>
#include <QPushButton>
#include <QStatusBar>
#include <QTemporaryDir>
#include <QTest>
#include <QTimer>

#include <cstdio>
#include <cstdlib>
#include <exception>
#include <new>
#include <stdexcept>
#include <string>
#include <vector>

namespace {

using pdfe::app::ContainedException;
using pdfe::app::PdfeApplication;

const QEvent::Type kThrowEvent = static_cast<QEvent::Type>(QEvent::User + 482);

// An object whose event handler throws whatever it was told to.
class Thrower : public QObject {
public:
    enum class Kind { Pdfe, MuPdf, Runtime, BadAlloc };
    explicit Thrower(Kind k) : kind_(k) { setObjectName(QStringLiteral("issue482Thrower")); }
    bool event(QEvent* e) override
    {
        if (e->type() == kThrowEvent) {
            switch (kind_) {
            case Kind::Pdfe:     throw pdfe::core::PdfeException("pdfe failure 482");
            case Kind::MuPdf:    throw pdfe::core::MuPdfException("mupdf failure 482");
            case Kind::Runtime:  throw std::runtime_error("not a pdfe exception");
            case Kind::BadAlloc: throw std::bad_alloc();
            }
        }
        return QObject::event(e);
    }
private:
    Kind kind_;
};

// Swap in a recording reporter for the test; restore the suite's afterwards.
class ContainedRecorder {
public:
    ContainedRecorder()
    {
        previous_ = PdfeApplication::setContainedExceptionReporter(
            [this](const ContainedException& ex) { seen.push_back(ex); });
    }
    ~ContainedRecorder() { PdfeApplication::setContainedExceptionReporter(previous_); }
    std::vector<ContainedException> seen;
private:
    pdfe::app::ContainedExceptionReporter previous_;
};

TEST(PdfeApplicationBoundary, TheTestBinaryRunsUnderThePdfeApplication)
{
    // Premise of every test below: qApp IS the product's class.
    ASSERT_NE(qobject_cast<PdfeApplication*>(qApp), nullptr)
        << "tests/test_main.cpp no longer builds a PdfeApplication";
}

TEST(PdfeApplicationBoundary, APdfeExceptionFromAnEventHandlerIsContainedAndTheLoopRuns)
{
    ContainedRecorder rec;
    Thrower thrower(Thrower::Kind::MuPdf);
    QObject survivor;
    bool survivorDelivered = false;
    const int before = PdfeApplication::containedExceptionCount();

    QEventLoop loop;
    QCoreApplication::postEvent(&thrower, new QEvent(kThrowEvent));
    // Queued AFTER the throwing event: delivered only if the loop survived it.
    QTimer::singleShot(0, &survivor, [&] { survivorDelivered = true; loop.quit(); });
    QTimer::singleShot(5000, &loop, &QEventLoop::quit);  // bound, never hang
    loop.exec();

    EXPECT_TRUE(survivorDelivered)
        << "the event loop did not deliver the event queued after the throw";
    ASSERT_EQ(rec.seen.size(), 1u);
    EXPECT_EQ(rec.seen[0].exceptionType, "MuPdfException");
    EXPECT_EQ(rec.seen[0].what, "mupdf failure 482");
    EXPECT_EQ(rec.seen[0].receiverName, "issue482Thrower");
    EXPECT_EQ(rec.seen[0].eventType, static_cast<int>(kThrowEvent));
    EXPECT_EQ(PdfeApplication::containedExceptionCount(), before + 1);
}

TEST(PdfeApplicationBoundary, AThrowingSlotOnARealClickIsContainedAndTheWindowStaysUsable)
{
    ContainedRecorder rec;
    QMainWindow window;
    window.setObjectName(QStringLiteral("issue482Window"));
    auto* button = new QPushButton(QStringLiteral("Replace Page"), &window);
    button->setObjectName(QStringLiteral("issue482Button"));
    window.setCentralWidget(button);
    int clicks = 0;
    QObject::connect(button, &QPushButton::clicked, &window, [&] {
        ++clicks;
        // The shape of the issue's real-screen case: Replace Page on a file
        // that is not a PDF throws PdfeException out of the slot.
        throw pdfe::core::PdfeException("Not a PDF: notapdf.pdf");
    });
    window.show();
    ASSERT_TRUE(QTest::qWaitForWindowExposed(&window));

    QTest::mouseClick(button, Qt::LeftButton);
    ASSERT_EQ(rec.seen.size(), 1u) << "the slot's exception was not contained";
    EXPECT_EQ(rec.seen[0].exceptionType, "PdfeException");
    EXPECT_EQ(rec.seen[0].what, "Not a PDF: notapdf.pdf");
    EXPECT_EQ(QApplication::activeModalWidget(), nullptr)
        << "containment must not raise a modal";

    // Still usable: the same control works again and the window is alive.
    EXPECT_TRUE(button->isEnabled());
    EXPECT_TRUE(window.isVisible());
    QTest::mouseClick(button, Qt::LeftButton);
    EXPECT_EQ(clicks, 2);
    EXPECT_EQ(rec.seen.size(), 2u);
}

TEST(PdfeApplicationBoundary, TheProductionReporterPutsANonModalMessageOnTheStatusBar)
{
    // main.cpp installs PdfeApplication::statusBarReporter(); drive that one.
    auto previous = PdfeApplication::setContainedExceptionReporter(
        PdfeApplication::statusBarReporter());
    QMainWindow window;
    window.setObjectName(QStringLiteral("issue482ReporterWindow"));
    window.statusBar();  // create it
    window.show();
    ASSERT_TRUE(QTest::qWaitForWindowExposed(&window));
    window.activateWindow();

    Thrower thrower(Thrower::Kind::Pdfe);
    QEvent ev(kThrowEvent);
    const bool handled = QCoreApplication::sendEvent(&thrower, &ev);

    PdfeApplication::setContainedExceptionReporter(previous);
    EXPECT_FALSE(handled);
    EXPECT_TRUE(window.statusBar()->currentMessage().contains(QStringLiteral("pdfe failure 482")))
        << "status bar says: " << window.statusBar()->currentMessage().toStdString();
    EXPECT_EQ(QApplication::activeModalWidget(), nullptr);
}

TEST(PdfeApplicationBoundary, AnExceptionThatIsNotAPdfeExceptionIsNotContained)
{
    // (c) Anything else must leave notify() — in the product that is what takes
    // it to std::terminate and the crash handler, unchanged by GitHub #482.
    ContainedRecorder rec;
    {
        Thrower runtime(Thrower::Kind::Runtime);
        QEvent ev(kThrowEvent);
        EXPECT_THROW(qApp->notify(&runtime, &ev), std::runtime_error);
    }
    {
        Thrower oom(Thrower::Kind::BadAlloc);
        QEvent ev(kThrowEvent);
        EXPECT_THROW(qApp->notify(&oom, &ev), std::bad_alloc);
    }
    EXPECT_TRUE(rec.seen.empty())
        << "a non-PdfeException was reported as contained";
}

// ---------------------------------------------------------------------------
// The rest of the path, end to end, in a CHILD PROCESS: a non-PdfeException
// escaping a handler must leave notify(), leave QCoreApplication::exec(), and
// reach std::terminate — where, in the product, CrashHandler::terminateHandler
// is installed. Run in-process that would kill the whole test binary, so (as in
// test_crash_handler_fault_children.cpp) a copy of THIS executable runs one
// child test, selected by an environment variable, and the parent reads the
// marker it leaves.
//
// THE SEAM is std::set_terminate: the child installs a recording terminate
// handler in place of the crash handler, which writes a marker and _Exits(77).
// Reaching it proves the exception got all the way to std::terminate; the
// crash handler sitting there in the product is unchanged by GitHub #482.
//
// exec() is called from a noexcept frame. That models main()'s
// `return app.exec();`, which has no try above it: an exception escaping exec()
// there is unhandled, and an unhandled exception is std::terminate. (Inside a
// gtest body, gtest's own try would otherwise catch it first.)
// ---------------------------------------------------------------------------

const char* const kChildRoleVar = "PDFE_482_CHILD_ROLE";
const char* const kChildMarkerVar = "PDFE_482_CHILD_MARKER";
constexpr int kTerminateExit = 77;

std::string& childMarkerPath()
{
    static std::string p;
    return p;
}

void writeChildMarker(const char* text)
{
    if (FILE* f = std::fopen(childMarkerPath().c_str(), "wb")) {
        std::fputs(text, f);
        std::fclose(f);
    }
}

[[noreturn]] void recordingTerminate()
{
    std::string kind = "unknown";
    if (auto ep = std::current_exception()) {
        try {
            std::rethrow_exception(ep);
        } catch (const pdfe::core::PdfeException&) {
            kind = "PdfeException";
        } catch (const std::bad_alloc&) {
            kind = "bad_alloc";
        } catch (const std::exception&) {
            kind = "std::exception";
        } catch (...) {
            kind = "non-std";
        }
    }
    writeChildMarker(("TERMINATE_REACHED " + kind).c_str());
    std::_Exit(kTerminateExit);
}

void runExecUnguarded() noexcept
{
    QCoreApplication::exec();
}

// The child body. Skipped unless spawned by the parent test below.
TEST(PdfeApplicationTerminateChild, Run)
{
    const char* role = std::getenv(kChildRoleVar);
    if (!role) {
        GTEST_SKIP() << "not a GitHub #482 terminate child (" << kChildRoleVar << " unset)";
    }
    const char* marker = std::getenv(kChildMarkerVar);
    ASSERT_NE(marker, nullptr);
    childMarkerPath() = marker;
    const std::string r = role;

    if (r == "suite-reporter") {
        // Keep tests/test_main.cpp's reporter in place: this role exists to
        // prove that a contained PdfeException FAILS the running test.
        Thrower contained(Thrower::Kind::Pdfe);
        QCoreApplication::postEvent(&contained, new QEvent(kThrowEvent));
        QElapsedTimer t;
        t.start();
        while (t.elapsed() < 300) {
            QCoreApplication::processEvents(QEventLoop::AllEvents, 50);
        }
        writeChildMarker("SUITE_REPORTER_RAN");
        return;  // gtest reports this child test FAILED iff the reporter fired
    }

    // The contained case must not trip the suite's fail-on-contain reporter.
    PdfeApplication::setContainedExceptionReporter(nullptr);
    std::set_terminate(&recordingTerminate);

    Thrower::Kind kind = Thrower::Kind::Runtime;
    if (r == "pdfe") kind = Thrower::Kind::Pdfe;
    else if (r == "badalloc") kind = Thrower::Kind::BadAlloc;
    Thrower thrower(kind);

    QCoreApplication::postEvent(&thrower, new QEvent(kThrowEvent));
    // Reached only if the loop survives the throw (the PdfeException role).
    QTimer::singleShot(0, qApp, [] {
        writeChildMarker("LOOP_CONTINUED");
        QCoreApplication::quit();
    });
    QTimer::singleShot(20000, qApp, [] { QCoreApplication::quit(); });  // bound
    runExecUnguarded();
}

struct ChildResult {
    bool finished = false;
    int exitCode = -1;
    std::string marker;
    std::string output;
};

ChildResult runTerminateChild(const std::string& role)
{
    ChildResult res;
    QTemporaryDir dir;
    if (!dir.isValid()) return res;
    const QString markerPath = dir.filePath(QStringLiteral("marker.txt"));

    QProcess child;
    QProcessEnvironment env = QProcessEnvironment::systemEnvironment();
    env.insert(QString::fromLatin1(kChildRoleVar), QString::fromStdString(role));
    env.insert(QString::fromLatin1(kChildMarkerVar), markerPath);
    child.setProcessEnvironment(env);
    child.setProcessChannelMode(QProcess::MergedChannels);
    child.start(QCoreApplication::applicationFilePath(),
                {QStringLiteral("--gtest_filter=PdfeApplicationTerminateChild.Run")});
    if (!child.waitForStarted(30000)) return res;
    res.finished = child.waitForFinished(90000);
    if (!res.finished) {
        child.kill();
        child.waitForFinished(5000);
        return res;
    }
    res.exitCode = child.exitCode();
    res.output = child.readAll().toStdString();
    QFile f(markerPath);
    if (f.open(QIODevice::ReadOnly)) res.marker = f.readAll().toStdString();
    return res;
}

TEST(PdfeApplicationBoundary, ANonPdfeExceptionFromTheEventLoopReachesStdTerminate)
{
    for (const char* role : {"runtime", "badalloc"}) {
        SCOPED_TRACE(role);
        const ChildResult r = runTerminateChild(role);
        ASSERT_TRUE(r.finished) << "the child did not finish";
        EXPECT_EQ(r.exitCode, kTerminateExit)
            << "the child did not end through the recording terminate handler";
        const std::string expected =
            std::string("TERMINATE_REACHED ") +
            (std::string(role) == "badalloc" ? "bad_alloc" : "std::exception");
        EXPECT_EQ(r.marker, expected)
            << "the exception did not reach std::terminate (marker: '" << r.marker << "')";
    }
}

TEST(PdfeApplicationBoundary, APdfeExceptionFromTheEventLoopDoesNotReachStdTerminate)
{
    // The contrast, through the same unguarded exec(): contained, the loop keeps
    // running, the child exits normally and terminate is never reached.
    const ChildResult r = runTerminateChild("pdfe");
    ASSERT_TRUE(r.finished) << "the child did not finish";
    EXPECT_EQ(r.exitCode, 0) << "marker: '" << r.marker << "'";
    EXPECT_EQ(r.marker, "LOOP_CONTINUED")
        << "a PdfeException reached std::terminate or stopped the event loop";
}

TEST(PdfeApplicationBoundary, InTheTestBinaryAContainedPdfeExceptionFailsTheTest)
{
    // tests/test_main.cpp promises that a PdfeException contained in a test
    // fails that test (naming the handler) instead of hiding. Prove it with the
    // suite's own reporter, in a child so the deliberate failure stays there.
    const ChildResult r = runTerminateChild("suite-reporter");
    ASSERT_TRUE(r.finished) << "the child did not finish";
    EXPECT_EQ(r.marker, "SUITE_REPORTER_RAN") << "the child never reached its end";
    EXPECT_NE(r.exitCode, 0)
        << "the child test PASSED although a PdfeException was contained in it";
    EXPECT_NE(r.output.find("was contained by PdfeApplication::notify"), std::string::npos)
        << "the suite reporter's failure message is missing; child output:\n" << r.output;
    EXPECT_NE(r.output.find("issue482Thrower"), std::string::npos)
        << "the failure does not name the handler that let the exception out";
}

}  // namespace
