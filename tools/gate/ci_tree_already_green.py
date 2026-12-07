#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""ci_tree_already_green.py -- may a push re-use a green fast-checks result?

WHY. Every merge ran fast-checks twice, once for the pull request and once for
the push to master, and the push run repeated ~25 minutes of work on a tree the
pull-request run had just checked.  A pull-request run tests refs/pull/N/merge,
and the commit the merge then puts on master carries THE SAME TREE whenever
master did not move in between.  So the question is about trees, not commits:
"has a fast-checks run already passed on a commit whose root tree is this
push's root tree?"

HOW IT KNOWS.  A run's head_sha is the PR head, not the tested merge commit, so
the run list cannot answer it.  Instead the last job of every fully green run
("record-green" in fast-checks.yml) uploads an artifact named
``fast-checks-green-<tree sha>``, computed from the tree that run actually
checked out.  This script looks that name up for the push's tree and then
re-checks the run that owns the artifact.

THE DECISION IS EXACT OR IT IS "RUN EVERYTHING".  skip=true is printed only
when ALL of these hold; every other outcome -- an API error, a malformed
answer, no artifact, an expired artifact, a run that is not the success of
THIS workflow, the event not being a push -- prints skip=false:

  1. the event is ``push``  (pull requests and manual dispatches always run);
  2. the push commit's tree sha was read from the API and is 40 hex digits;
  3. an unexpired artifact ``fast-checks-green-<that tree>`` exists;
  4. the run that produced it is completed, concluded ``success``, is a run of
     .github/workflows/fast-checks.yml, and is not this run.

WHAT IS NOT COVERED by a skip, on purpose: the commit-range checks (DCA
presence, the commit-message half of the defect-reference check) describe the
pushed commits, not the tree, so fast-checks.yml runs them in a separate cheap
job whenever the heavy jobs are skipped.  Checks that read live GitHub state
(tracker text, recent run logs, repository visibility) are not re-run for a tree
that already passed them; they still run on every pull request and on every push
whose tree is new.

The script always exits 0: the workflow reads the ``skip`` output.  Failing the
precheck would otherwise be able to suppress the real checks.

Usage:
  python tools/gate/ci_tree_already_green.py --repo OWNER/NAME --sha SHA \
      --event push --run-id N [--github-output FILE]
  python tools/gate/ci_tree_already_green.py --self-test
"""
from __future__ import annotations

import argparse
import json
import os
import re
import shutil
import subprocess
import sys

for _n in ("stdout", "stderr"):
    _s = getattr(sys, _n, None)
    if _s is not None and hasattr(_s, "reconfigure"):
        _s.reconfigure(encoding="utf-8", errors="replace")

ARTIFACT_PREFIX = "fast-checks-green-"
WORKFLOW_PATH = ".github/workflows/fast-checks.yml"
_TREE_RE = re.compile(r"^[0-9a-f]{40}$")


def decide(event, tree, artifacts, runs, this_run_id):
    """Pure decision. Returns (skip: bool, reason: str).

    artifacts: list of dicts as returned by GET /actions/artifacts?name=...
    runs: dict run_id(int) -> run dict (or None when it could not be read)
    """
    if event != "push":
        return False, "event is %r, not push: always run" % (event,)
    if not isinstance(tree, str) or not _TREE_RE.match(tree):
        return False, "push tree sha unreadable: run"
    want = ARTIFACT_PREFIX + tree
    for art in artifacts or []:
        if not isinstance(art, dict) or art.get("name") != want:
            continue
        if art.get("expired") is not False:
            continue
        run_id = (art.get("workflow_run") or {}).get("id")
        if not isinstance(run_id, int) or run_id == this_run_id:
            continue
        run = (runs or {}).get(run_id)
        if not isinstance(run, dict):
            continue
        if (run.get("status") == "completed"
                and run.get("conclusion") == "success"
                and run.get("path") == WORKFLOW_PATH):
            return True, ("tree %s already passed fast-checks in run %d"
                          % (tree, run_id))
    return False, "no green fast-checks run recorded for tree %s: run" % tree


def _gh():
    return os.environ.get("PDFE_GH") or shutil.which("gh")


def _api(gh, path):
    p = subprocess.run([gh, "api", path], stdout=subprocess.PIPE,
                       stderr=subprocess.PIPE, timeout=60)
    if p.returncode != 0:
        return None
    try:
        return json.loads(p.stdout.decode("utf-8"))
    except ValueError:
        return None


def gather(gh, repo, sha):
    """(tree, artifacts, runs) from the API; any failure leaves a hole that
    decide() turns into skip=false."""
    commit = _api(gh, "repos/%s/git/commits/%s" % (repo, sha))
    tree = ((commit or {}).get("tree") or {}).get("sha")
    if not isinstance(tree, str) or not _TREE_RE.match(tree):
        return None, [], {}
    listing = _api(gh, "repos/%s/actions/artifacts?name=%s%s&per_page=100"
                   % (repo, ARTIFACT_PREFIX, tree))
    artifacts = (listing or {}).get("artifacts") or []
    runs = {}
    for art in artifacts[:10]:
        rid = (art.get("workflow_run") or {}).get("id")
        if isinstance(rid, int) and rid not in runs:
            runs[rid] = _api(gh, "repos/%s/actions/runs/%d" % (repo, rid))
    return tree, artifacts, runs


def emit(path, skip, reason):
    line = "skip=%s" % ("true" if skip else "false")
    print("precheck: %s -- %s" % (line, reason))
    if path:
        with open(path, "a", encoding="utf-8") as fh:
            fh.write(line + "\n")


def self_test():
    T = "a" * 40
    ok_art = {"name": ARTIFACT_PREFIX + T, "expired": False,
              "workflow_run": {"id": 11}}
    ok_run = {"status": "completed", "conclusion": "success",
              "path": WORKFLOW_PATH}
    fails = []

    def case(name, got, want):
        good = got[0] is want
        print("  [%s] %s" % ("ok " if good else "BAD", name))
        if not good:
            fails.append(name)

    case("green run on the same tree skips",
         decide("push", T, [ok_art], {11: ok_run}, 99), True)
    case("a pull_request event never skips",
         decide("pull_request", T, [ok_art], {11: ok_run}, 99), False)
    case("workflow_dispatch never skips",
         decide("workflow_dispatch", T, [ok_art], {11: ok_run}, 99), False)
    case("no artifact runs",
         decide("push", T, [], {}, 99), False)
    case("artifact of a different tree runs",
         decide("push", T, [dict(ok_art, name=ARTIFACT_PREFIX + "b" * 40)],
                {11: ok_run}, 99), False)
    case("expired artifact runs",
         decide("push", T, [dict(ok_art, expired=True)], {11: ok_run}, 99),
         False)
    case("artifact with no 'expired' field runs",
         decide("push", T, [{k: v for k, v in ok_art.items() if k != "expired"}],
                {11: ok_run}, 99), False)
    case("run that could not be read runs",
         decide("push", T, [ok_art], {11: None}, 99), False)
    case("failed run runs",
         decide("push", T, [ok_art],
                {11: dict(ok_run, conclusion="failure")}, 99), False)
    case("cancelled run runs",
         decide("push", T, [ok_art],
                {11: dict(ok_run, conclusion="cancelled")}, 99), False)
    case("in-progress run runs",
         decide("push", T, [ok_art],
                {11: dict(ok_run, status="in_progress", conclusion=None)}, 99),
         False)
    case("success of another workflow runs",
         decide("push", T, [ok_art],
                {11: dict(ok_run, path=".github/workflows/other.yml")}, 99),
         False)
    case("this very run never vouches for itself",
         decide("push", T, [ok_art], {11: ok_run}, 11), False)
    case("unreadable tree runs",
         decide("push", None, [ok_art], {11: ok_run}, 99), False)
    case("malformed tree runs",
         decide("push", "xyz", [ok_art], {11: ok_run}, 99), False)
    case("garbage artifact entries are ignored, a good later one still counts",
         decide("push", T, ["x", None, ok_art], {11: ok_run}, 99), True)
    case("artifact without a run id runs",
         decide("push", T, [dict(ok_art, workflow_run={})], {}, 99), False)
    print("self-test: %d failure(s)" % len(fails))
    return 1 if fails else 0


def main(argv=None):
    ap = argparse.ArgumentParser(description=__doc__.split("\n")[0])
    ap.add_argument("--repo")
    ap.add_argument("--sha")
    ap.add_argument("--event", default="")
    ap.add_argument("--run-id", type=int, default=0)
    ap.add_argument("--github-output", default=os.environ.get("GITHUB_OUTPUT"))
    ap.add_argument("--self-test", action="store_true")
    a = ap.parse_args(argv)
    if a.self_test:
        return self_test()
    try:
        if a.event != "push":
            skip, why = decide(a.event, None, [], {}, a.run_id)
        else:
            gh = _gh()
            if not (gh and a.repo and a.sha):
                skip, why = False, "gh, --repo or --sha missing: run"
            else:
                tree, arts, runs = gather(gh, a.repo, a.sha)
                skip, why = decide(a.event, tree, arts, runs, a.run_id)
    except Exception as exc:  # any surprise falls through to the full checks
        skip, why = False, "precheck error (%s): run" % type(exc).__name__
    emit(a.github_output, skip, why)
    return 0


if __name__ == "__main__":
    sys.exit(main())
