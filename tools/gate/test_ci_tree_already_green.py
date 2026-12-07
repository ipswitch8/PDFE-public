# -*- coding: utf-8 -*-
"""Pins for ci_tree_already_green.py: it may only say skip=true on an exact,
verified match, and must never fail the precheck job."""
import os
import subprocess
import sys

import pytest

_HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, _HERE)
import ci_tree_already_green as m  # noqa: E402

T = "c" * 40
ART = {"name": m.ARTIFACT_PREFIX + T, "expired": False, "workflow_run": {"id": 5}}
RUN = {"status": "completed", "conclusion": "success", "path": m.WORKFLOW_PATH}


def test_builtin_self_test_passes():
    assert m.self_test() == 0


def test_exact_match_skips():
    assert m.decide("push", T, [ART], {5: RUN}, 1)[0] is True


@pytest.mark.parametrize("mut", [
    {"conclusion": "failure"}, {"conclusion": None, "status": "queued"},
    {"path": ".github/workflows/x.yml"}])
def test_any_deviation_in_the_run_runs_everything(mut):
    assert m.decide("push", T, [ART], {5: dict(RUN, **mut)}, 1)[0] is False


def test_main_without_gh_falls_through(tmp_path, monkeypatch):
    out = tmp_path / "o.txt"
    monkeypatch.setenv("PDFE_GH", str(tmp_path / "no-such-gh"))
    rc = m.main(["--repo", "o/r", "--sha", "a" * 40, "--event", "push",
                 "--run-id", "1", "--github-output", str(out)])
    assert rc == 0
    assert out.read_text(encoding="utf-8").strip() == "skip=false"


def test_api_error_falls_through_as_a_subprocess(tmp_path):
    fake = tmp_path / "gh"
    fake.write_text("#!/bin/sh\nexit 1\n", encoding="utf-8")
    fake.chmod(0o755)
    out = tmp_path / "o.txt"
    env = dict(os.environ, PDFE_GH=str(fake))
    p = subprocess.run([sys.executable, "-I", os.path.join(_HERE, "ci_tree_already_green.py"),
                        "--repo", "o/r", "--sha", "a" * 40, "--event", "push",
                        "--run-id", "1", "--github-output", str(out)], env=env)
    assert p.returncode == 0
    assert out.read_text(encoding="utf-8").strip() == "skip=false"


def test_pull_request_never_calls_the_api(tmp_path, monkeypatch):
    out = tmp_path / "o.txt"
    monkeypatch.setenv("PDFE_GH", "/definitely/not/executed")
    assert m.main(["--repo", "o/r", "--sha", "a" * 40, "--event", "pull_request",
                   "--github-output", str(out)]) == 0
    assert out.read_text(encoding="utf-8").strip() == "skip=false"
