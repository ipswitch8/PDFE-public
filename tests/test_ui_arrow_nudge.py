# -*- coding: utf-8 -*-
"""Arrow keys nudge the selected image in the real app (bugs.txt 2026-12-10).

THE REPORT
----------
"The arrow keys should move a selected item (image, form element, etc.)".

WHAT THIS TEST PROVES, END TO END
---------------------------------
In a live PDFE.exe:

  1. open ``tests/fixtures/ghost_drag.pdf`` (ImRed: a 100 x 100 pt image at
     PDF x 200..300, y 450..550 on a 612 x 792 page);
  2. activate the Image tool (``imageToolAction`` through the tool-activate
     pipe);
  3. CLICK the image with a real SendInput click at a point computed by
     ``tests.helpers.canvas_geometry.point_on_page`` -- the app is asked where
     the page is; no canvas offset is guessed -- which both selects it and
     gives the canvas keyboard focus;
  4. press Right, then Shift+Down, as real keystrokes;
  5. read the selection back through the ``imageSelectionDiag`` seam and
     assert it moved by exactly (+1, 0) and then (0, +10) PDF points.

The seam is a readback only: the selection and the nudges are driven by real
input through the same event path a user's mouse and keyboard take. Undo/redo
of a nudge is pinned in GoogleTest (ImageArrowNudge.*), where the document can
be read directly.
"""

from __future__ import annotations

import os
import sys
import time
from pathlib import Path
from typing import Optional, Tuple

import pytest

REPO_ROOT = Path(__file__).resolve().parent.parent
FIXTURES_DIR = REPO_ROOT / "tests" / "fixtures"

sys.path.insert(0, str(REPO_ROOT))

# ImRed in the rendered (Y-down) frame: x 200..300, y 792-550 .. 792-450.
_PAGE_W, _PAGE_H = 612.0, 792.0
_IMRED_CENTRE = (250.0, _PAGE_H - 500.0)


def _has_pywinauto() -> bool:
    try:
        import pywinauto  # noqa: F401
        return True
    except Exception:
        return False


def _pdfe_exe() -> Path:
    config = os.environ.get("PDFE_BUILD_CONFIG", "Debug")
    return REPO_ROOT / "build" / "vs2022" / "bin" / config / "pdfe.exe"


def _is_interactive_session() -> bool:
    if os.environ.get("PDFE_UI_FORCE_HEADLESS") == "1":
        return False
    return bool(os.environ.get("SESSIONNAME"))


REQUIRES_LIVE_UI = pytest.mark.skipif(
    not (_has_pywinauto() and _pdfe_exe().exists() and _is_interactive_session()),
    reason="Live PDFE.exe + interactive Windows desktop required.",
)

_IMG_SEL_QUERY_PIPE = "testImageSelectionQueryPipe"
_IMG_SEL_RESULT_PIPE = "testImageSelectionResultPipe"


def _read_image_selection(session, settle: float = 0.3) -> Optional[str]:
    from tests.helpers.qinvoke import _write_to_pipe, _find_pipe  # noqa: PLC0415

    if not _write_to_pipe(session, _IMG_SEL_QUERY_PIPE, "1", settle=settle):
        return None
    el = _find_pipe(session, _IMG_SEL_RESULT_PIPE)
    if el is None:
        return None
    try:
        return (el.get_value() or "").strip()
    except Exception:  # noqa: BLE001
        return None


def _parse_bbox(diag: str) -> Optional[Tuple[str, float, float, float, float]]:
    """"sel=1;xobj=<name>;bbox=x,y,w,h" -> (name, x, y, w, h), else None."""
    if not diag or not diag.startswith("sel=1"):
        return None
    name = ""
    bbox = None
    for part in diag.split(";"):
        if part.startswith("xobj="):
            name = part[len("xobj="):]
        elif part.startswith("bbox="):
            nums = part[len("bbox="):].split(",")
            if len(nums) == 4:
                try:
                    bbox = tuple(float(v) for v in nums)
                except ValueError:
                    return None
    if bbox is None:
        return None
    return (name, bbox[0], bbox[1], bbox[2], bbox[3])


def _click_image(session) -> None:
    """Real click on ImRed's centre, located by asking the app (never a guess)."""
    from tests.helpers.canvas_geometry import point_on_page  # noqa: PLC0415
    from tests.helpers.win32_input import send_click  # noqa: PLC0415

    pt = point_on_page(session, 0, _IMRED_CENTRE[0] / _PAGE_W, _IMRED_CENTRE[1] / _PAGE_H)
    assert pt is not None, (
        "point_on_page did not answer; refusing to guess canvas coordinates "
        "(project rule)."
    )
    send_click(pt[0], pt[1])
    time.sleep(0.5)


def _selection(session) -> Tuple[str, float, float, float, float]:
    diag = _read_image_selection(session)
    assert diag is not None, (
        "imageSelectionDiag seam did not answer (needs PDFE_TEST_PIPES and this build)."
    )
    parsed = _parse_bbox(diag)
    assert parsed is not None, f"no image selected (diag={diag!r})"
    return parsed


@REQUIRES_LIVE_UI
def test_arrow_keys_nudge_the_selected_image():
    from pywinauto.keyboard import send_keys  # noqa: PLC0415
    from tests.helpers.pdfe_session import PDFESession  # noqa: PLC0415
    from tests.helpers.qinvoke import activate_tool_by_name  # noqa: PLC0415

    pdf_fixture = FIXTURES_DIR / "ghost_drag.pdf"
    assert pdf_fixture.exists(), f"fixture missing: {pdf_fixture}"

    with PDFESession(pdf_path=str(pdf_fixture)) as session:
        assert activate_tool_by_name(session, "imageToolAction", settle=0.6), (
            "imageToolAction could not be triggered"
        )

        # Select ImRed with a real click (also gives the canvas focus).
        _click_image(session)
        name, x0, y0, w0, h0 = _selection(session)
        assert name == "ImRed", f"the click selected {name!r}, not ImRed"
        assert abs(w0 - 100.0) < 0.5 and abs(h0 - 100.0) < 0.5, (w0, h0)

        # Right: +1 pt. The readback above moved focus to a pipe; a click on
        # the selected image puts it back on the canvas without moving it.
        _click_image(session)
        send_keys("{RIGHT}")
        time.sleep(0.8)
        _, x1, y1, w1, h1 = _selection(session)
        assert abs((x1 - x0) - 1.0) < 0.05, f"Right moved x by {x1 - x0} (want +1)"
        assert abs(y1 - y0) < 0.05, f"Right moved y by {y1 - y0} (want 0)"
        assert abs(w1 - w0) < 0.05 and abs(h1 - h0) < 0.05, "a nudge resized the image"

        # Shift+Down: +10 pt down the page.
        _click_image(session)
        send_keys("+{DOWN}")
        time.sleep(0.8)
        _, x2, y2, _, _ = _selection(session)
        assert abs(x2 - x1) < 0.05, f"Shift+Down moved x by {x2 - x1} (want 0)"
        assert abs((y2 - y1) - 10.0) < 0.05, f"Shift+Down moved y by {y2 - y1} (want +10)"
    # PDFESession.__exit__ closes the window and kills any orphan pdfe.exe.
