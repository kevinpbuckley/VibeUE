"""Regression checks for ViewportService.set_realtime against temporary realtime overrides.

FEditorViewportClient::SetRealtime writes only the viewport's base flag. While a temporary realtime override is
active, the most recent one decides IsRealtime() instead (EditorViewportClient.h, IsRealtime). The editor pushes
such overrides on its own: "Background Process" (realtime off) on every viewport each tick while the editor is
unfocused and background throttling is on, which is the normal state of an offscreen or unattended editor
(UEditorEngine::Tick), and LevelEditorSubsystem.editor_set_viewport_realtime(False) pushes another. set_realtime
used to return True in that case while the viewport stayed non-realtime, and get_viewport_info() could show that
is_realtime was off but not why.

Every conflicting request starts from the OPPOSITE base flag, so the checks see that set_realtime still writes the
flag while it refuses, and that the written flag takes effect by itself once the override is gone.

Run from an execute_python script (top-level await) in an editor session WITH a level viewport (a full editor,
-RenderOffscreen is enough; not a commandlet):

    import sys
    sys.path.insert(0, r"<VibeUE>/scripts/tests")
    import viewport_realtime_regression as t
    res = await t.run()

run() changes only session state of the active level viewport and puts it back at the end: the base realtime
flag, background throttling (PerformanceService: the setting AND its delegate; it refuses to start from a state
it could not put back), the override it adds itself and a stats display it turns on.
It saves nothing and never removes an override it did not add. Checks named "engine:" record the engine's
behaviour and pass before and after the change.

run_ensure_probe() is opt-in and NOT part of run(): it shows that editor_set_viewport_realtime(True) with no
override of its own trips an engine ensure. Run it alone, in a fresh disposable editor started with -abslog
(run_isolated_editor.py does both), because an ensure is reported once per session and goes to crash reporting.

Both return {"passed": [...], "failed": [...], "not_run": [...], "details": {...}}.
"""

import asyncio
import json
import re

import unreal

VS = unreal.ViewportService
PERF = unreal.PerformanceService
LES_OVERRIDE = "Level Editor Subsystem Realtime Override"        # LevelEditorSubsystem.cpp, EditorSetViewportRealtime
BACKGROUND_OVERRIDE = "Background Process"                       # EditorEngine.cpp, UEditorEngine::Tick
STATS_OVERRIDE = "Stats Display"                                 # EditorViewportClient.cpp, HandleViewportStatEnabled
MISSING = "<missing>"


def _check(results, name, ok, detail=None):
    (results["passed"] if ok else results["failed"]).append(name)
    if detail is not None:
        results["details"][name] = detail
    return ok


def _state():
    info = VS.get_viewport_info()
    return {"is_realtime": info.is_realtime, "realtime_base": info.realtime_base,
            "realtime_override": getattr(info, "realtime_override", MISSING),
            "realtime_override_message": getattr(info, "realtime_override_message", MISSING)}


def _throttling():
    """(throttling_enabled, delegate_override_active): set_background_throttling(False) both clears the setting
    and installs a ShouldDisableCPUThrottling delegate (UPerformanceService.cpp), so both are recorded."""
    reply = json.loads(PERF.get_background_throttling())
    return (bool(reply.get("throttling_enabled")), bool(reply.get("delegate_override_active")))


# The starting states set_background_throttling(start[0]) puts back exactly: the default, and this service's own
# override. Throttling switched off in the editor settings with no delegate would come back WITH one: refused.
RESTORABLE_THROTTLING = ((True, False), (False, True))


def _log_path():
    match = re.search(r'-abslog=(?:"([^"]+)"|(\S+))', unreal.SystemLibrary.get_command_line(), re.I)
    return (match.group(1) or match.group(2)) if match else None


def _count(log, needle):
    """Lines of the editor's own log that hold needle, or None when the log cannot be read."""
    if not log:
        return None
    try:
        with open(log, "r", encoding="utf-8", errors="replace") as handle:
            return sum(1 for line in handle if needle in line)
    except OSError:
        return None


def _refusal_line(requested, override):
    return "SetRealtime: base flag set to {}, but realtime override '{}' keeps the viewport {}".format(
        "true" if requested else "false", override, "non-realtime" if requested else "realtime")


async def _ticks(n=10):
    for _ in range(n):
        await asyncio.sleep(0.05)


class _Session(object):
    """What run() changed, so that every section starts clean and the end puts the session back."""

    def __init__(self):
        self.les = unreal.get_editor_subsystem(unreal.LevelEditorSubsystem)
        self.key = self.les.get_active_viewport_config_key()
        self.les_override = False
        self.stats_on = False

    def add_les_override(self):
        self.les.editor_set_viewport_realtime(False, self.key)
        self.les_override = True

    def remove_les_override(self):
        if self.les_override:      # only the one this test added: removing none trips an engine ensure
            self.les.editor_set_viewport_realtime(True, self.key)
            self.les_override = False

    def stats(self, on):
        world = unreal.get_editor_subsystem(unreal.UnrealEditorSubsystem).get_editor_world()
        unreal.SystemLibrary.execute_console_command(world, "stat fps")      # a toggle
        self.stats_on = on

    async def fresh(self, base):
        """Throttling off, no override of ours, the base flag at `base`."""
        self.remove_les_override()
        if self.stats_on:
            self.stats(False)
        PERF.set_background_throttling(False)
        VS.set_realtime(base)
        await _ticks()


async def _refusal(results, log, requested, override, prefix):
    """set_realtime(requested) while `override` disagrees and the base flag is the opposite: returned False, the
    flag written anyway, the viewport still in the override's state, the override named, one warning logged."""
    before_state = _state()
    _check(results, prefix + ": fixture: the base flag starts opposite to the request and the override decides",
           before_state["realtime_base"] is (not requested) and before_state["is_realtime"] is (not requested),
           before_state)
    before = _count(log, _refusal_line(requested, override))
    returned = VS.set_realtime(requested)
    await _ticks(4)
    after_call = _state()
    after = _count(log, _refusal_line(requested, override))
    _check(results, "engine: " + prefix + ": the override still decides after set_realtime",
           after_call["is_realtime"] is (not requested), after_call)
    _check(results, prefix + ": set_realtime returns False", returned is False, {"returned": returned})
    _check(results, prefix + ": set_realtime still writes the base flag", after_call["realtime_base"] is requested,
           after_call)
    _check(results, prefix + ": get_viewport_info names the override",
           after_call["realtime_override"] is True and after_call["realtime_override_message"] == override,
           after_call)
    _check(results, prefix + ": one warning names the override",
           before is not None and after is not None and after - before == 1,
           {"log": log, "before": before, "after": after})


async def _section_les(results, session, log):
    """An override the test adds itself: LevelEditorSubsystem.editor_set_viewport_realtime(False)."""
    await session.fresh(True)
    clean = _state()
    _check(results, "fixture: with throttling off and no override the viewport is realtime",
           clean["is_realtime"] is True and clean["realtime_base"] is True, clean)
    _check(results, "get_viewport_info reports no override when none is active",
           clean["realtime_override"] is False and clean["realtime_override_message"] == "", clean)
    off = VS.set_realtime(False)
    await _ticks(4)
    _check(results, "set_realtime(False) with no override returns True and turns realtime off",
           off is True and _state()["is_realtime"] is False, {"returned": off, "state": _state()})

    session.add_les_override()
    await _ticks()
    await _refusal(results, log, True, LES_OVERRIDE, "LevelEditorSubsystem override (off) vs True")
    session.remove_les_override()
    await _ticks()
    lifted = _state()
    _check(results, "LevelEditorSubsystem override: once removed, the written True takes effect with no further call",
           lifted["is_realtime"] is True and lifted["realtime_base"] is True
           and lifted["realtime_override_message"] != LES_OVERRIDE, lifted)

    # An override that agrees with the request: True, and the flag is written from the opposite value.
    session.add_les_override()
    await _ticks()
    agreed = VS.set_realtime(False)
    state = _state()
    _check(results, "a matching override (off) vs False: returns True and writes the base flag",
           agreed is True and state["realtime_base"] is False and state["is_realtime"] is False,
           {"returned": agreed, "state": state})
    session.remove_les_override()
    await _ticks()
    _check(results, "matching override: once removed, the written False holds", _state()["is_realtime"] is False,
           _state())
    on = VS.set_realtime(True)
    await _ticks()
    _check(results, "set_realtime(True) with no override returns True and the viewport is realtime",
           on is True and _state()["is_realtime"] is True, {"returned": on, "state": _state()})


async def _section_background(results, not_run, session, log):
    """The override the editor itself pushes every tick while unfocused with background throttling on."""
    prefix = "Background Process override (off) vs True"
    # Presence is told from the effective state with the base flag ON: only an override can then keep the
    # viewport off. An absent override (a focused, on-screen editor) is not_run; a present override whose name
    # is not reported fails in _refusal.
    await session.fresh(True)
    PERF.set_background_throttling(True)
    await _ticks(20)
    throttled = _state()
    results["details"]["background: precondition"] = throttled
    if throttled["is_realtime"] is not False:
        not_run.append(prefix + ": the section (no off override: the editor has focus)")
        return
    VS.set_realtime(False)            # agrees with the override; the conflicting request below starts opposite
    await _ticks(4)
    await _refusal(results, log, True, BACKGROUND_OVERRIDE, prefix)
    PERF.set_background_throttling(False)
    await _ticks()
    lifted = _state()
    _check(results, "Background Process: once throttling is off, the written True takes effect with no further call",
           lifted["is_realtime"] is True and lifted["realtime_base"] is True, lifted)


async def _section_on_override(results, not_run, session, log):
    """The other direction: an override that keeps the viewport realtime (a stats display)."""
    prefix = "Stats Display override (on) vs False"
    await session.fresh(True)
    session.stats(True)
    await _ticks()
    shown = _state()
    if shown["is_realtime"] is not True or shown["realtime_base"] is not True:
        results["details"]["stats: precondition"] = shown
        not_run.append(prefix + ": the section (no stats override)")
        return
    await _refusal(results, log, False, STATS_OVERRIDE, prefix)
    session.stats(False)
    await _ticks()
    hidden = _state()
    _check(results, "Stats Display: once the stat is off, the written False takes effect with no further call",
           hidden["realtime_override_message"] != STATS_OVERRIDE and hidden["is_realtime"] is False
           and hidden["realtime_base"] is False, hidden)


async def run():
    results = {"passed": [], "failed": [], "not_run": [], "details": {}}
    log = _log_path()
    results["details"]["log"] = log
    session = _Session()
    start = _state()
    throttle_start = _throttling()
    results["details"]["start"] = dict(start, throttling=throttle_start)
    if not _check(results, "fixture: background throttling starts in a state this test can put back",
                  throttle_start in RESTORABLE_THROTTLING,
                  {"throttling_enabled, delegate_override_active": throttle_start}):
        return results
    try:
        for name, section in (("les", _section_les(results, session, log)),
                              ("background", _section_background(results, results["not_run"], session, log)),
                              ("stats", _section_on_override(results, results["not_run"], session, log))):
            try:
                await section
            except Exception as exc:          # one section's failure must not hide the others
                _check(results, "{}: section raised".format(name), False, repr(exc))
    finally:
        session.remove_les_override()
        if session.stats_on:
            session.stats(False)
        PERF.set_background_throttling(throttle_start[0])
        VS.set_realtime(start["realtime_base"])
        await _ticks(20)
        end = dict(_state(), throttling=_throttling())
        # Read back the real state, not the test's own bookkeeping: base flag, throttling and the deciding
        # override (with throttling back on, an unfocused editor's Background Process returns by itself).
        _check(results, "the session is put back (base flag, throttling, the same deciding override as at start)",
               end["realtime_base"] == start["realtime_base"] and end["throttling"] == throttle_start
               and end["realtime_override_message"] == start["realtime_override_message"]
               and end["realtime_override_message"] not in (LES_OVERRIDE, STATS_OVERRIDE),
               {"start": results["details"]["start"], "end": end})
    return results


async def run_ensure_probe():
    """OPT-IN, not part of run(): editor_set_viewport_realtime(True) with no override of its own trips an engine
    ensure ("No realtime override was found", EditorViewportClient.cpp RemoveRealtimeOverride). Run it alone in a
    fresh disposable editor started with -abslog."""
    results = {"passed": [], "failed": [], "not_run": [], "details": {}}
    log = _log_path()
    state = _state()
    results["details"]["start"] = state
    if not _check(results, "probe: the editor log is readable (-abslog)", _count(log, "") is not None, log):
        return results
    if state["realtime_override_message"] == LES_OVERRIDE:
        results["not_run"].append("probe: a LevelEditorSubsystem override is already active")
        return results
    les = unreal.get_editor_subsystem(unreal.LevelEditorSubsystem)
    before = _count(log, "No realtime override was found")
    les.editor_set_viewport_realtime(True, les.get_active_viewport_config_key())
    await _ticks(4)
    after = _count(log, "No realtime override was found")
    _check(results, "engine: editor_set_viewport_realtime(True) with no override of its own logs an ensure",
           after > before, {"before": before, "after": after})
    _check(results, "probe: the viewport's realtime state is unchanged by it", _state() == state,
           {"before": state, "after": _state()})
    return results
