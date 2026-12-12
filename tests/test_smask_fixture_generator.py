# -*- coding: utf-8 -*-
"""tests/fixtures/smask_images.pdf is exactly what gen_smask_images.py writes,
so the images ImagePreviewTransparency.* rely on are the ones its generator
documents. Needs no app or desktop."""

from __future__ import annotations

import importlib.util
from pathlib import Path

REPO_ROOT = Path(__file__).resolve().parent.parent
FIXTURES = REPO_ROOT / "tests" / "fixtures"


def test_smask_fixture_is_what_its_generator_writes():
    gen = FIXTURES / "gen_smask_images.py"
    spec = importlib.util.spec_from_file_location("gen_smask_images", gen)
    mod = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(mod)
    assert (FIXTURES / "smask_images.pdf").read_bytes() == mod.build(), (
        "smask_images.pdf differs from its generator; re-run "
        "python tests/fixtures/gen_smask_images.py")
