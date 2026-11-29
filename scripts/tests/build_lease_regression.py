"""Regression check for the "build" object of the health heartbeat (issue #721).

BuildAndLaunchGame.ps1 / .sh write the build lease <Project>/Saved/VibeUE/Signals/build.json while they build and
with the result afterwards; every heartbeat (Saved/VibeUE/Signals/editor-<pid>-health.json, ~5 s) carries its path
and a summary, and reports a lease that says "running" for a process that no longer exists as "abandoned".

Run from an execute_python script (top-level await) in a disposable editor session:

    import sys
    sys.path.insert(0, r"<VibeUE>/scripts/tests")
    import build_lease_regression as b
    await b.run()

It writes four leases in turn (running with a dead pid, running with this editor's pid, failed, none at all), waits
for a heartbeat after each, and puts the original build.json back (or removes it if there was none). Takes ~25 s.
Returns {"passed": [...], "failed": [...], "details": {...}}.
"""

import asyncio
import json
import os
import time

import unreal

DEAD_PID = 2147483644   # far above any real Windows / Linux / macOS pid


def _signals_dir():
    project = unreal.Paths.convert_relative_path_to_full(unreal.Paths.project_dir())
    return os.path.join(project, "Saved", "VibeUE", "Signals")


def _health_path():
    return os.path.join(_signals_dir(), "editor-{}-health.json".format(os.getpid()))


def _lease_path():
    return os.path.join(_signals_dir(), "build.json")


def _write_lease(payload):
    path = _lease_path()
    if payload is None:
        if os.path.exists(path):
            os.remove(path)
        return
    temp = path + ".regression.tmp"
    with open(temp, "w", encoding="utf-8") as handle:
        json.dump(payload, handle)
    os.replace(temp, path)


def _lease(status, pid, **extra):
    payload = {"schema": "vibeue.buildlease.v1", "status": status, "phase": "compiling" if status == "running" else "done",
               "pid": pid, "target": "RegressionEditor", "config": "Development",
               "startedUtc": "2026-01-01T00:00:00Z", "finishedUtc": None if status == "running" else "2026-01-01T00:00:09Z",
               "exitCode": None, "result": "", "errorCount": 0, "errorsTail": []}
    payload.update(extra)
    return payload


async def _next_heartbeat(after_wall_time, timeout_s=14.0):
    """The first health file written after `after_wall_time` (time.time())."""
    deadline = time.time() + timeout_s
    while time.time() < deadline:
        try:
            if os.path.getmtime(_health_path()) > after_wall_time + 0.05:
                with open(_health_path(), "r", encoding="utf-8") as handle:
                    return json.load(handle)
        except (OSError, ValueError):
            pass
        await asyncio.sleep(0.25)
    return None


def _check(results, name, expected, actual):
    ok = expected == actual
    (results["passed"] if ok else results["failed"]).append(name)
    results["details"][name] = {"expected": expected, "actual": actual}


async def run():
    results = {"passed": [], "failed": [], "details": {}}
    original = None
    if os.path.exists(_lease_path()):
        with open(_lease_path(), "rb") as handle:
            original = handle.read()
    try:
        cases = [
            ("running, owner gone -> abandoned", _lease("running", DEAD_PID), "abandoned"),
            ("running, owner alive -> running", _lease("running", os.getpid()), "running"),
            ("failed -> failed", _lease("failed", DEAD_PID, exitCode=6, result="Failed (OtherCompilationError)", errorCount=1,
                                        errorsTail=["X.cpp(4,31): error C2065: 'y': undeclared identifier"]), "failed"),
            ("no lease -> none", None, "none"),
        ]
        for name, payload, expected in cases:
            written = time.time()
            _write_lease(payload)
            health = await _next_heartbeat(written)
            build = (health or {}).get("build") or {}
            _check(results, name, expected, build.get("status"))
            results["details"][name]["build"] = build
        failed_build = results["details"]["failed -> failed"]["build"]
        _check(results, "failed: exitCode and result carried", [6, "Failed (OtherCompilationError)", 1],
               [failed_build.get("exitCode"), failed_build.get("result"), failed_build.get("errorCount")])
        lease_field = (results["details"]["no lease -> none"]["build"] or {}).get("lease", "")
        _check(results, "lease path is <Project>/Saved/VibeUE/Signals/build.json",
               os.path.normcase(os.path.normpath(_lease_path())), os.path.normcase(os.path.normpath(lease_field)))
    finally:
        if original is None:
            _write_lease(None)
        else:
            with open(_lease_path(), "wb") as handle:
                handle.write(original)
    return results
