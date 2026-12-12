#pragma once

// Arrow-key nudge (bugs.txt 2026-12-10): "the arrow keys should move a
// selected item (image, form element, etc.)".
//
// One rule, shared by every tool that nudges (ImageTool, SelectTool,
// FormTool), so the step sizes cannot drift apart:
//   Arrow        -> 1 pt
//   Shift+Arrow  -> 10 pt
// in page space with y growing DOWN the page (fitz / PdfCanvas convention),
// so Up moves an item towards the top of the page. Ctrl, Alt or Meta with an
// arrow is not a nudge (those combinations belong to other shortcuts).
//
// Header-only: pdfe_image, pdfe_annotations and pdfe_forms all use it and none
// of them should have to link another for two constants and a switch.

#include <QKeyEvent>
#include <QPointF>

namespace pdfe::core {

inline constexpr double kNudgeStep = 1.0;        ///< Arrow, in PDF points.
inline constexpr double kNudgeStepLarge = 10.0;  ///< Shift+Arrow, in PDF points.

/// The page-space displacement @p event asks for, or a null QPointF when the
/// key is not a nudge (not an arrow, or Ctrl/Alt/Meta held).
inline QPointF arrowNudgeDelta(const QKeyEvent* event)
{
    if (!event) return {};
    if (event->modifiers() & (Qt::ControlModifier | Qt::AltModifier | Qt::MetaModifier)) return {};
    const double step = (event->modifiers() & Qt::ShiftModifier) ? kNudgeStepLarge : kNudgeStep;
    switch (event->key()) {
    case Qt::Key_Left: return {-step, 0.0};
    case Qt::Key_Right: return {step, 0.0};
    case Qt::Key_Up: return {0.0, -step};
    case Qt::Key_Down: return {0.0, step};
    default: return {};
    }
}

/// True for the four arrow keys, whatever the modifiers.
inline bool isArrowKey(int key)
{
    return key == Qt::Key_Left || key == Qt::Key_Right || key == Qt::Key_Up || key == Qt::Key_Down;
}

}  // namespace pdfe::core
