"""Regression checks for vibeue.pie_session() when StartPIE's own wait runs out while PIE is still coming up.

StartPIE (EditorToolset.EditorAppToolset, UE 5.9) waits at most 30 s for the session to start and warm up. When a
play session already exists by then it fails with "PIE is still starting: ..." (phase Starting) or "PIE started, but
the wait ran out before it settled ..." (phase WarmingUp), and asks not to call StartPIE again. pie_session() used to
stop that live session and raise; now it keeps it, never calls StartPIE again, and waits up to timeout_s for player 0.
Only those two errors are taken as this call's session: any other StartPIE error ("A play session is already
running.") raises and leaves a running PIE alone. A failure, timeout or cancellation after one of the two still sends
StopPIE, also before the PIE world exists. The live run covers the WarmingUp error only; Starting is offline only.

Offline (no editor, about 2 s): drives PieSession.start/stop against a stand-in `unreal` module and a fake editor.

    python scripts/tests/pie_slow_start_regression.py [report.json]

Live (a renderer, not -nullrhi; a level that can play, e.g. --map /Engine/Maps/Templates/Template_Default): warmup_s=35
is longer than StartPIE's 30 s wait, so the WarmingUp error is certain. About 40 s. From an execute_python script:

    import sys
    sys.path.insert(0, r"<VibeUE>/scripts/tests")
    import pie_slow_start_regression as t
    await t.run_live()      # {"passed", "failed", "not_run", "details"}

Checks named "engine: ..." record the engine's own behaviour and pass before and after the change.
"""

import asyncio
import importlib.util
import json
import os
import sys
import time
import types

HERE = os.path.dirname(os.path.abspath(__file__))
VIBEUE_PY = os.path.normpath(os.path.join(HERE, "..", "..", "Content", "Python", "vibeue.py"))
APP = "EditorToolset.EditorAppToolset"

# GetStartupTimeoutError in EditorAppToolset.cpp (UE 5.9), one per startup phase.
REQUESTED = "Timed out waiting for PIE to start."
STARTING = ("PIE is still starting: a play session exists, but it had not finished starting when the wait ran out. "
            "Do not call StartPIE again. The editor can refuse or not answer tool calls while PIE loads; wait and "
            "retry them.")
WARMING_UP = ("PIE started, but the wait ran out before it settled, so it may still be loading. The session is "
              "running; do not call StartPIE again. The editor can refuse or not answer tool calls while PIE loads; "
              "wait and retry them.")


def _check(results, name, expected, actual):
    ok = expected == actual
    results["passed" if ok else "failed"].append(name)
    results["details"][name] = {"expected": expected, "actual": actual}
    return ok


# --- offline ----------------------------------------------------------------------------------------------------

class _Unreal(types.ModuleType):
    """Stand-in `unreal`: logging, player 0 of a fake world, and empty classes for anything else."""

    def __init__(self):
        super().__init__("unreal")
        self.warnings = []

        class GameplayStatics(object):
            @staticmethod
            def get_player_controller(world, index):
                return getattr(world, "player", None) if index == 0 else None

        self.GameplayStatics = GameplayStatics

    def log(self, text):
        pass

    def log_warning(self, text):
        self.warnings.append(str(text))

    def __getattr__(self, name):
        if name.startswith("_"):
            raise AttributeError(name)
        cls = type(name, (object,), {})
        setattr(self, name, cls)
        return cls


def _load_vibeue():
    stand_in = _Unreal()
    real = sys.modules.get("unreal")
    sys.modules["unreal"] = stand_in
    try:
        spec = importlib.util.spec_from_file_location("vibeue_under_test", VIBEUE_PY)
        module = importlib.util.module_from_spec(spec)
        spec.loader.exec_module(module)
    finally:
        if real is None:
            del sys.modules["unreal"]
        else:
            sys.modules["unreal"] = real
    return module


class _World(object):
    player = "PlayerController_0"


class _FakeEditor(object):
    """The editor as PieSession sees it. StartPIE starts a session (or not) and then fails with start_error; the
    world with player 0 appears world_delay_s after StartPIE (never with None). With query_lags, IsPIERunning answers
    False until that world exists (a query refused while PIE loads falls back to the world). StopPIE fails as the
    engine's does when no session runs, and refuses the first stop_refusals calls."""

    def __init__(self, start_error=None, session=True, world_delay_s=0.0, query_lags=False, stop_refusals=0):
        self.start_error = start_error
        self.session = session
        self.world_delay_s = world_delay_s
        self.query_lags = query_lags
        self.stop_refusals = stop_refusals
        self.calls = []
        self.running = False
        self.world_at = None
        self.started = False

    async def exec_tool_await(self, toolset, tool, args=None, unwrap=True):
        self.calls.append(tool)
        await asyncio.sleep(0)
        if tool == "StartPIE":
            self.started = True
            if self.session:
                self.running = True
                if self.world_delay_s is not None:
                    self.world_at = time.monotonic() + self.world_delay_s
            if self.start_error:
                raise RuntimeError("{}::{} failed: {}".format(toolset, tool, self.start_error))
        elif tool == "StopPIE":
            if self.stop_refusals > 0:
                self.stop_refusals -= 1
                raise RuntimeError("{}::{} failed: the editor did not answer".format(toolset, tool))
            if not self.running:
                raise RuntimeError("{}::{} failed: A play session is not currently running.".format(toolset, tool))
            self.running = False
            self.world_at = None
        return None

    def pie_running(self):
        return self.running and not (self.query_lags and self.game_world() is None)

    def game_world(self):
        return _World() if self.world_at is not None and time.monotonic() >= self.world_at else None


class _FakeGate(object):
    def __init__(self):
        self.entered = 0
        self.exited = 0

    def enter(self):
        self.entered += 1
        return {}

    def exit(self):
        self.exited += 1


def _session(vibeue, editor, timeout_s, on_measure=None, stop_on_exit=True):
    vibeue.exec_tool_await = editor.exec_tool_await
    vibeue._pie_running = editor.pie_running
    vibeue.game_world = editor.game_world
    s = vibeue.PieSession(640, 360, hide_screen_messages=False, warmup_s=35.0, timeout_s=timeout_s,
                          stop_on_exit=stop_on_exit)
    gate = _FakeGate()
    s._gate = gate
    s._apply_window = lambda: None
    s._restore_window = lambda: None
    s._restore_offscreen_display = lambda: None

    async def _measure(world):
        s.state["viewport"] = (640, 360)
        if on_measure:
            on_measure()

    s._measure_viewport = _measure
    return s, gate


async def _start(s):
    """(state or None, error text or "", seconds) of s.start()."""
    t0 = time.monotonic()
    try:
        state = await s.start()
        return state, "", time.monotonic() - t0
    except BaseException as exc:
        return None, "{}: {}".format(type(exc).__name__, exc), time.monotonic() - t0


async def _kept(results, vibeue, label, error, query_lags=False, world_delay_s=0.3):
    """StartPIE fails with error while its session comes up: the session is kept and player 0 awaited."""
    editor = _FakeEditor(error, world_delay_s=world_delay_s, query_lags=query_lags)
    s, gate = _session(vibeue, editor, timeout_s=5.0)
    state, err, _ = await _start(s)
    _check(results, label + ": start() returns", "", err)
    _check(results, label + ": StartPIE called once", 1, editor.calls.count("StartPIE"))
    _check(results, label + ": the session was not stopped", [], [c for c in editor.calls if c == "StopPIE"])
    _check(results, label + ": player 0 found", "PlayerController_0", (state or {}).get("player_controller"))
    _check(results, label + ": started_pie", True, (state or {}).get("started_pie"))
    notes = (state or {}).get("notes") or []
    _check(results, label + ": a note names StartPIE's error", 1, sum(1 for n in notes if error in n))
    await s.stop()
    _check(results, label + ": stop() ends the session (one StopPIE)", 1, editor.calls.count("StopPIE"))
    _check(results, label + ": the gate is put back", 1, gate.exited)


async def _offline_checks(results):
    vibeue = _load_vibeue()

    # The engine's two "session exists" errors, with IsPIERunning lagging, so the error text alone decides.
    await _kept(results, vibeue, "Starting", STARTING, query_lags=True)
    await _kept(results, vibeue, "WarmingUp", WARMING_UP, query_lags=True)
    # The usual case: WarmingUp while IsPIERunning already says so.
    await _kept(results, vibeue, "WarmingUp, running", WARMING_UP)

    # Not this call's session: another one began between the IsPIERunning check and StartPIE, which refuses. Raised,
    # and that session is left running. The same for wording this code does not know while PIE runs.
    for label, error in (("already running", "A play session is already running."),
                         ("other wording", "The wait for PIE ran out.")):
        editor = _FakeEditor(error)
        s, gate = _session(vibeue, editor, timeout_s=5.0)
        state, err, took = await _start(s)
        _check(results, label + ": raises StartPIE's error", True, err.startswith("RuntimeError") and error in err)
        _check(results, label + ": fails at once", True, took < 2.0)
        _check(results, label + ": no StopPIE", 0, editor.calls.count("StopPIE"))
        _check(results, label + ": that session still runs", True, editor.running)
        await s.stop(force=True)
        _check(results, label + ": a later stop(force=True) leaves it too", 0, editor.calls.count("StopPIE"))
        _check(results, label + ": the gate is put back once", 1, gate.exited)

    # Starting, then enter ends before the world exists (IsPIERunning lagging): StopPIE is still sent.
    editor = _FakeEditor(STARTING, world_delay_s=0.5, query_lags=True)
    s, gate = _session(vibeue, editor, timeout_s=0.1)
    state, err, took = await _start(s)
    _check(results, "Starting, timeout before the world: raises TimeoutError", True, err.startswith("TimeoutError"))
    _check(results, "Starting, timeout before the world: one StopPIE", 1, editor.calls.count("StopPIE"))
    _check(results, "Starting, timeout before the world: PIE stopped", False, editor.running)
    _check(results, "Starting, timeout before the world: the gate is put back", 1, gate.exited)

    editor = _FakeEditor(STARTING, world_delay_s=1.0, query_lags=True)
    s, gate = _session(vibeue, editor, timeout_s=5.0)
    task = asyncio.ensure_future(_start(s))
    await asyncio.sleep(0.2)
    task.cancel()
    try:
        _, err, _ = await task
    except asyncio.CancelledError:
        err = "CancelledError (outer)"
    _check(results, "Starting, cancelled before the world: cancelled", True, err.startswith("CancelledError"))
    _check(results, "Starting, cancelled before the world: one StopPIE", 1, editor.calls.count("StopPIE"))
    _check(results, "Starting, cancelled before the world: PIE stopped", False, editor.running)
    _check(results, "Starting, cancelled before the world: the gate is put back", 1, gate.exited)

    # A StopPIE that failed is sent again by the next stop(); the settings are put back once.
    editor = _FakeEditor(WARMING_UP, world_delay_s=0.0, stop_refusals=1)
    s, gate = _session(vibeue, editor, timeout_s=5.0)
    state, err, _ = await _start(s)
    _check(results, "stop retried: start() returns", "", err)
    try:
        await s.stop()
        first = ""
    except RuntimeError as exc:
        first = str(exc)
    _check(results, "stop retried: the first stop() raises StopPIE's error", True, "did not answer" in first)
    await s.stop()
    _check(results, "stop retried: StopPIE sent twice", 2, editor.calls.count("StopPIE"))
    _check(results, "stop retried: PIE stopped", False, editor.running)
    _check(results, "stop retried: the gate is put back once", 1, gate.exited)
    await s.stop()
    _check(results, "stop retried: a third stop() sends nothing", 2, editor.calls.count("StopPIE"))

    # stop_on_exit=False and a failed start: its forced StopPIE fails once; the next plain stop() still sends it.
    editor = _FakeEditor(STARTING, world_delay_s=None, stop_refusals=1)
    s, gate = _session(vibeue, editor, timeout_s=0.3, stop_on_exit=False)
    state, err, _ = await _start(s)
    _check(results, "forced stop retried: start() raises StopPIE's error", True, "did not answer" in err)
    _check(results, "forced stop retried: one StopPIE so far, PIE still runs", (1, True),
           (editor.calls.count("StopPIE"), editor.running))
    try:
        await s.stop()
        second = ""
    except Exception as exc:
        second = repr(exc)
    _check(results, "forced stop retried: a plain stop() does not raise", "", second)
    _check(results, "forced stop retried: StopPIE sent again", 2, editor.calls.count("StopPIE"))
    _check(results, "forced stop retried: PIE stopped", False, editor.running)
    _check(results, "forced stop retried: the gate is put back once", 1, gate.exited)
    await s.stop()
    _check(results, "forced stop retried: a third stop() sends nothing", 2, editor.calls.count("StopPIE"))

    # The session the error named ended on its own before exit: StopPIE's "not running" is no error.
    editor = _FakeEditor(WARMING_UP, world_delay_s=0.0)
    s, gate = _session(vibeue, editor, timeout_s=5.0)
    state, err, _ = await _start(s)
    editor.running, editor.world_at = False, None
    try:
        await s.stop()
        stop_err = ""
    except Exception as exc:
        stop_err = repr(exc)
    _check(results, "WarmingUp, PIE ended in the block: stop() does not raise", "", stop_err)
    _check(results, "WarmingUp, PIE ended in the block: a note says so", 1,
           sum(1 for n in (state or {}).get("notes") or [] if "no play session left" in n))

    # PIE ends while enter measures the viewport: enter raises instead of handing out a dead session.
    editor = _FakeEditor(None, world_delay_s=0.0)

    def _end():
        editor.running, editor.world_at = False, None

    s, gate = _session(vibeue, editor, timeout_s=5.0, on_measure=_end)
    state, err, _ = await _start(s)
    _check(results, "PIE ended during enter: raises", True, err.startswith("RuntimeError") and "PIE ended" in err)
    _check(results, "PIE ended during enter: the gate is put back", 1, gate.exited)

    # The same with the ended session's world still found (a teardown in progress): IsPIERunning decides.
    editor = _FakeEditor(None, world_delay_s=0.0)

    def _end_session_only():
        editor.running = False

    s, gate = _session(vibeue, editor, timeout_s=5.0, on_measure=_end_session_only)
    state, err, _ = await _start(s)
    _check(results, "PIE ended during enter, world left: raises", True,
           err.startswith("RuntimeError") and "PIE ended" in err)

    # _await_until takes no value after its deadline and does not sleep past it.
    calls = []

    def _second_call():
        calls.append(1)
        return "late" if len(calls) > 1 else None

    t0 = time.monotonic()
    got = await vibeue._await_until(_second_call, 0.1, 0.3)
    _check(results, "await_until: a value after the deadline is not taken", None, got)
    _check(results, "await_until: the late value was offered", 2, len(calls))

    def _slow():
        time.sleep(0.25)
        return "slow"

    _check(results, "await_until: a slow predicate past the deadline is not taken", None,
           await vibeue._await_until(_slow, 0.1, 0.05))
    t0 = time.monotonic()
    await vibeue._await_until(lambda: None, 0.2, 2.0)
    _check(results, "await_until: no sleep past the deadline", True, time.monotonic() - t0 < 1.0)
    calls = []
    _check(results, "await_until: a value in time is taken", "late", await vibeue._await_until(_second_call, 2.0, 0.05))

    # Requested: no session came up. Fails at once with the engine's text, without waiting out timeout_s.
    editor = _FakeEditor(REQUESTED, session=False)
    s, gate = _session(vibeue, editor, timeout_s=5.0)
    state, err, took = await _start(s)
    _check(results, "Requested: raises StartPIE's error", True, err.startswith("RuntimeError") and REQUESTED in err)
    _check(results, "Requested: fails at once (not after timeout_s)", True, took < 2.0)
    _check(results, "Requested: StartPIE called once", 1, editor.calls.count("StartPIE"))
    _check(results, "Requested: no StopPIE (nothing runs)", 0, editor.calls.count("StopPIE"))
    _check(results, "Requested: the gate is put back", 1, gate.exited)

    # Deadline: the session exists but player 0 never appears: TimeoutError after timeout_s, the session stopped.
    editor = _FakeEditor(STARTING, world_delay_s=None)
    s, gate = _session(vibeue, editor, timeout_s=0.5)
    state, err, took = await _start(s)
    _check(results, "deadline: raises TimeoutError", True, err.startswith("TimeoutError"))
    _check(results, "deadline: waited timeout_s for player 0", True, 0.5 <= took < 3.0)
    _check(results, "deadline: StartPIE called once", 1, editor.calls.count("StartPIE"))
    _check(results, "deadline: the session is stopped (one StopPIE)", 1, editor.calls.count("StopPIE"))
    _check(results, "deadline: the gate is put back", 1, gate.exited)

    # No false alarm: a StartPIE that returns normally adds no note.
    editor = _FakeEditor(None, world_delay_s=0.0)
    s, gate = _session(vibeue, editor, timeout_s=5.0)
    state, err, _ = await _start(s)
    _check(results, "normal start: start() returns", "", err)
    _check(results, "normal start: no note", [], (state or {}).get("notes"))
    await s.stop()
    _check(results, "normal start: StartPIE once, StopPIE once", ["StartPIE", "StopPIE"], editor.calls)


def main():
    results = {"passed": [], "failed": [], "details": {}}
    try:
        asyncio.run(asyncio.wait_for(_offline_checks(results), 60))
    except Exception as exc:
        _check(results, "offline checks ran to their end", "no exception", repr(exc))
    for name in results["passed"]:
        print("PASS  " + name)
    for name in results["failed"]:
        d = results["details"][name]
        print("FAIL  {}\n      expected {!r}\n      actual   {!r}".format(name, d["expected"], d["actual"]))
    print("{} passed, {} failed".format(len(results["passed"]), len(results["failed"])))
    if len(sys.argv) > 1:
        with open(sys.argv[1], "w", encoding="utf-8") as handle:
            json.dump(results, handle, indent=1)
    return 1 if results["failed"] else 0


# --- live -------------------------------------------------------------------------------------------------------

async def run_live(warmup_s=35.0, timeout_s=60.0):
    """One pie_session whose warmup outlasts StartPIE's 30 s wait. Counts the StartPIE / StopPIE calls the session
    makes (vibeue.exec_tool_await wrapped for the run) and records StartPIE's own error."""
    import unreal
    import vibeue

    results = {"passed": [], "failed": [], "not_run": [], "details": {}}
    calls = []
    start_error = {}
    real = vibeue.exec_tool_await

    async def counting(toolset, tool, args=None, unwrap=True):
        calls.append(tool)
        t0 = time.monotonic()
        try:
            return await real(toolset, tool, args, unwrap)
        except Exception as exc:
            if tool == "StartPIE":
                start_error.update(text=str(exc), seconds=round(time.monotonic() - t0, 1))
            raise

    def running():
        return bool(unreal.PythonTools.is_play_session_running())

    _check(results, "fixture: no PIE before the run", False, running())
    inside = None
    error = ""
    t0 = time.monotonic()
    vibeue.exec_tool_await = counting
    try:
        try:
            async with vibeue.pie_session(640, 360, warmup_s=warmup_s, timeout_s=timeout_s) as s:
                inside = {"seconds": round(time.monotonic() - t0, 1), "running": running(),
                          "player": s["player_controller"] is not None, "notes": list(s["notes"]),
                          "calls": list(calls)}
                world = s["world"]
                await asyncio.sleep(2.0)
                inside["same_world_2s_later"] = vibeue.game_world() == world and running()
                world = None
        except Exception as exc:
            error = "{}: {}".format(type(exc).__name__, exc)
    finally:
        vibeue.exec_tool_await = real

    text = start_error.get("text", "")
    _check(results, "engine: StartPIE failed with its WarmingUp timeout", True,
           "PIE started, but the wait ran out" in text)
    _check(results, "engine: after its own ~30 s wait", True, 28.0 <= start_error.get("seconds", 0) <= 40.0)
    _check(results, "the session was entered", "", error)
    _check(results, "StartPIE called once", 1, calls.count("StartPIE"))
    if inside is None:
        results["not_run"] += ["inside: PIE running", "inside: player 0", "inside: a note names StartPIE's error",
                               "inside: no StopPIE before the body", "inside: same session 2 s later"]
    else:
        _check(results, "inside: PIE running", True, inside["running"])
        _check(results, "inside: player 0", True, inside["player"])
        _check(results, "inside: a note names StartPIE's error", True,
               bool(text) and any(text.split("failed: ")[-1] in n for n in inside["notes"]))
        _check(results, "inside: no StopPIE before the body", ["StartPIE"], inside["calls"])
        _check(results, "inside: same session 2 s later", True, inside["same_world_2s_later"])
    _check(results, "after: PIE stopped", False, running())
    _check(results, "after: one StopPIE", 1, calls.count("StopPIE"))
    results["details"]["_run"] = {"error": error, "start_error": start_error, "inside": inside, "calls": calls}
    return results


if __name__ == "__main__":
    sys.exit(main())
