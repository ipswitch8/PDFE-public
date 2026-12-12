# -*- coding: utf-8 -*-
"""tests/fixtures/ghost_drag.pdf is exactly what gen_ghost_drag.py writes, so
the page ImageDragGhost.* relies on is the one its generator documents. Needs
no app or desktop."""

from __future__ import annotations

import importlib.util
from pathlib import Path

REPO_ROOT = Path(__file__).resolve().parent.parent
FIXTURES = REPO_ROOT / "tests" / "fixtures"


def test_ghost_fixture_is_what_its_generator_writes():
    gen = FIXTURES / "gen_ghost_drag.py"
    spec = importlib.util.spec_from_file_location("gen_ghost_drag", gen)
    mod = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(mod)
    assert (FIXTURES / "ghost_drag.pdf").read_bytes() == mod.build(), (
        "ghost_drag.pdf differs from its generator; re-run "
        "python tests/fixtures/gen_ghost_drag.py")
