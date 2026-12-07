// -*- coding: utf-8 -*-
//
// Real UI keyboard and mouse input for MainWindow tests (DCA 0133).
//
// WHY THIS EXISTS
// ---------------
// A test that types with QApplication::sendEvent(widget, QKeyEvent) hands the
// key to a widget the TEST chose. Keyboard focus, QAction shortcuts and
// ShortcutOverride are all skipped, so such a test cannot see a click that
// left focus somewhere else, nor a shortcut that takes the key before the
// widget does. Setting an editor's text programmatically skips even more.
//
// Everything here enters through the TOP-LEVEL QWindow instead:
//
//   * mouse: QTest::mouseClick(QWindow*, ...) at a window position. Qt's own
//     hit test picks the widget under that point and its focus policy decides
//     whether the click gives it focus.
//   * keys:  QTest::keyClick / keyClicks(QWindow*, ...). Qt's shortcut map sees
//     the key first, then the window's focus widget receives it.
//
// Neither helper names the receiving widget in the call that delivers the
// event. The caller states which widget it EXPECTS to have focus and the
// helper refuses to type if a different one has it, so a focus defect fails
// the test instead of being typed around.
//
// RULES FOR CALLERS
//   1. showAndActivate() the MainWindow first (the offscreen platform is fine).
//   2. Give focus with clickWidget() / clickAt(); never with setFocus().
//   3. Type with typeText() / pressKey(); never with sendEvent of a QKeyEvent
//      and never by setting the editor's text.
//
// Every function returns a ::testing::AssertionResult so the caller writes
// ASSERT_TRUE(realkb::typeText(...)) and gets the reason on failure.

#pragma once

#include <gtest/gtest.h>

#include <QApplication>
#include <QPoint>
#include <QString>
#include <QTest>
#include <QWidget>
#include <QWindow>

#include <string>

namespace pdfe::test::realkb {

inline std::string describe(const QWidget* w)
{
    if (!w) return "(no widget)";
    return std::string(w->metaObject()->className()) + " '" +
           w->objectName().toStdString() + "'";
}

/// Show @p top, make it the active window and wait until Qt agrees.
inline ::testing::AssertionResult showAndActivate(QWidget* top)
{
    if (!top) return ::testing::AssertionFailure() << "no top-level widget";
    if (!top->isWindow())
        return ::testing::AssertionFailure() << describe(top) << " is not a top-level window";
    top->show();
    top->raise();
    top->activateWindow();
    if (!QTest::qWaitForWindowActive(top, 5000))
        return ::testing::AssertionFailure() << describe(top) << " did not become the active window";
    if (!top->windowHandle())
        return ::testing::AssertionFailure() << describe(top) << " has no QWindow";
    return ::testing::AssertionSuccess();
}

/// A real left click at @p posInTarget (target coordinates), delivered to the
/// top-level QWindow. Fails without clicking if the point is outside the
/// target, or if another widget is on top of the target at that point (the
/// click would go to that widget, exactly as it would for a user).
inline ::testing::AssertionResult clickAt(QWidget* target, const QPoint& posInTarget,
                                          Qt::MouseButton button = Qt::LeftButton)
{
    if (!target) return ::testing::AssertionFailure() << "no target widget";
    QWidget* top = target->window();
    if (!top || !top->windowHandle())
        return ::testing::AssertionFailure() << describe(target) << " is not in a shown window";
    if (!top->isActiveWindow())
        return ::testing::AssertionFailure() << describe(top) << " is not the active window";
    if (!target->isVisible())
        return ::testing::AssertionFailure() << describe(target) << " is not visible";
    if (!target->rect().contains(posInTarget))
        return ::testing::AssertionFailure()
               << "point (" << posInTarget.x() << "," << posInTarget.y() << ") is outside "
               << describe(target) << " (" << target->width() << "x" << target->height() << ")";
    const QPoint inWindow = target->mapTo(top, posInTarget);
    QWidget* under = top->childAt(inWindow);
    // childAt() reports CHILDREN only. With no child at the point, the widget
    // under it is the top-level itself (a canvas shown as its own window).
    if (!under) under = top;
    if (under != target && !(under && target->isAncestorOf(under)))
        return ::testing::AssertionFailure()
               << "the widget under the click point is " << describe(under) << ", not "
               << describe(target);
    QTest::mouseClick(top->windowHandle(), button, Qt::NoModifier, inWindow);
    return ::testing::AssertionSuccess();
}

/// A real left click on the centre of @p target, which must then hold the
/// keyboard focus (itself or, for a composite editor, one of its children).
inline ::testing::AssertionResult clickWidget(QWidget* target)
{
    if (!target) return ::testing::AssertionFailure() << "no target widget";
    auto clicked = clickAt(target, target->rect().center());
    if (!clicked) return clicked;
    QWidget* focus = QApplication::focusWidget();
    if (focus != target && !(focus && target->isAncestorOf(focus)))
        return ::testing::AssertionFailure()
               << "after clicking " << describe(target) << " the focus is on " << describe(focus);
    return ::testing::AssertionSuccess();
}

/// Precondition shared by the typing helpers: @p top is the active window and
/// @p expectedFocus is the widget Qt will route keys to.
inline ::testing::AssertionResult focusIsOn(QWidget* top, QWidget* expectedFocus)
{
    if (!top || !top->windowHandle())
        return ::testing::AssertionFailure() << "the top-level window is not shown";
    if (!top->isActiveWindow())
        return ::testing::AssertionFailure() << describe(top) << " is not the active window";
    QWidget* focus = QApplication::focusWidget();
    if (focus != expectedFocus)
        return ::testing::AssertionFailure()
               << "keyboard focus is on " << describe(focus) << ", expected "
               << describe(expectedFocus);
    return ::testing::AssertionSuccess();
}

/// Type @p text through the top-level QWindow. Refuses unless @p expectedFocus
/// has the keyboard focus, so the test states who should receive the keys and
/// Qt decides who does.
inline ::testing::AssertionResult typeText(QWidget* top, QWidget* expectedFocus,
                                           const QString& text)
{
    auto ok = focusIsOn(top, expectedFocus);
    if (!ok) return ok;
    // QTest has keyClicks() for a QWidget only; for a QWindow the characters
    // go one by one. ASCII uses QTest's own character-to-key mapping (key code,
    // Shift for capitals); anything else is sent as a key event carrying the
    // code point as its text, which is what an input method commit of a single
    // character looks like to the receiving widget.
    QWindow* window = top->windowHandle();
    const auto codePoints = text.toUcs4();
    for (const char32_t cp : codePoints) {
        if (cp < 0x80) {
            QTest::keyClick(window, static_cast<char>(cp));
        } else {
            QTest::sendKeyEvent(QTest::Click, window, Qt::Key_unknown,
                                QString::fromUcs4(&cp, 1), Qt::NoModifier);
        }
    }
    return ::testing::AssertionSuccess();
}

/// Press and release one key through the top-level QWindow, with the same
/// focus precondition as typeText().
inline ::testing::AssertionResult pressKey(QWidget* top, QWidget* expectedFocus, Qt::Key key,
                                           Qt::KeyboardModifiers modifiers = Qt::NoModifier)
{
    auto ok = focusIsOn(top, expectedFocus);
    if (!ok) return ok;
    QTest::keyClick(top->windowHandle(), key, modifiers);
    return ::testing::AssertionSuccess();
}

} // namespace pdfe::test::realkb
