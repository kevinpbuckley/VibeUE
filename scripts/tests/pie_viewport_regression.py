"""Regression checks for the PIE viewport size behind vibeue.pie_session(): the size asked for, the size
measured, and min_viewport. Needs UE 5.9 with VibeUE, a renderer (not -nullrhi) and -RenderOffscreen; run it
as the FIRST PIE of a newly started private editor (scripts/run_isolated_editor.py, editor mode, with a level
that can play, e.g. --map /Engine/Maps/Templates/Template_Default):

    import sys
    sys.path.insert(0, r"<VibeUE>/scripts/tests")
    import pie_viewport_regression as t
    await t.run()          # {"passed", "failed", "details"}

With -RenderOffscreen the screen Slate places windows on is virtual and r.SetRes in size, and a new PIE window
that exceeds it is clamped to it. A newly started editor holds the ini's 1280x720, so its first 2560x1440 window
came out 1280x720 (a 1274x682 viewport); the engine then sets r.SetRes to each window's requested size, so a window
larger than the last one was clamped too. pie_session() now raises r.SetRes to hold the window and its
frame first, records the measured viewport, notes a smaller one, and with min_viewport raises on it.

Checks marked "(no false alarm)" also pass on the old code, which never measured or raised; they guard the new
behaviour against firing when it should not. The run removes the Console setting of r.SetRes one check makes.
"""

import re

import unreal
import vibeue

SETRES = "r.SetRes"
SLACK = 8          # pixels a viewport may differ from the window asked for (the engine adds 2 to some heights)


def _check(results, name, expected, actual):
    ok = expected == actual
    (results["passed"] if ok else results["failed"]).append(name)
    results["details"][name] = {"expected": expected, "actual": actual}
    return ok


def _attempt(fn):
    """fn()'s value, or "<ExceptionType>: message" (a helper missing on the code under test is a failed check)."""
    try:
        return fn()
    except Exception as exc:
        return "{}: {}".format(type(exc).__name__, exc)


def _setres():
    return unreal.SystemLibrary.get_console_variable_string_value(SETRES).lower()


def _setres_size():
    match = re.match(r"(\d+)x(\d+)", _setres())
    return [int(match.group(1)), int(match.group(2))] if match else None


def _measured(session):
    size = unreal.WidgetLayoutLibrary.get_viewport_size(session["world"])
    return [int(round(size.x)), int(round(size.y))]


def _about(measured, width, height):
    """Whether measured is the window asked for, within SLACK pixels each way."""
    return bool(measured) and abs(measured[0] - width) <= SLACK and abs(measured[1] - height) <= SLACK


def _window_values():
    return [[o.get_editor_property("new_window_width"), o.get_editor_property("new_window_height")]
            for o in vibeue._play_settings_objects()]


def _reported(seen):
    viewport = (seen or {}).get("viewport")
    return list(viewport) if viewport is not None else None


def _viewport_notes(seen):
    return [n for n in (seen or {}).get("notes", []) if "viewport" in n or SETRES in n]


async def _session(width, height, **kwargs):
    """Enter and leave pie_session(width, height, **kwargs): (what it yielded, measured viewport, error text)."""
    try:
        session = vibeue.pie_session(width, height, **kwargs)
    except Exception as exc:
        return None, None, "{}: {}".format(type(exc).__name__, exc)
    try:
        async with session as state:
            measured = _measured(state)
            seen = {"viewport": state.get("viewport"), "window": list(state.get("window") or []),
                    "notes": list(state.get("notes", []))}
        return seen, measured, None
    except Exception as exc:
        return dict(session.state), None, "{}: {}".format(type(exc).__name__, exc)


async def run():
    results = {"passed": [], "failed": [], "details": {}}
    try:
        await _checks(results)
    finally:
        unreal.SystemLibrary.execute_console_command(None, "UnsetCVar {} -setby=Console".format(SETRES))
    return results


async def _checks(results):
    # The size rules, without the engine.
    _check(results, "rule: 1274x682 is short of a 2560x1440 window", True,
           _attempt(lambda: vibeue._viewport_short((2560, 1440), (1274, 682))))
    _check(results, "rule: a title-bar clamp (1920x1048 of 1920x1080) is short", True,
           _attempt(lambda: vibeue._viewport_short((1920, 1080), (1920, 1048))))
    _check(results, "rule: 1920x1082 of 1920x1080 is not short", False,
           _attempt(lambda: vibeue._viewport_short((1920, 1080), (1920, 1082))))
    _check(results, "rule: min_viewport (2400, 0) accepts 2560x1440", True,
           _attempt(lambda: vibeue._viewport_meets((2560, 1440), (2400, 0))))
    _check(results, "rule: min_viewport (2400, 0) refuses 1274x682", False,
           _attempt(lambda: vibeue._viewport_meets((1274, 682), (2400, 0))))
    _check(results, "rule: r.SetRes 1280x720wf reads as 1280x720", (1280, 720),
           _attempt(lambda: vibeue._parse_setres("1280x720wf")))
    _check(results, "rule: r.SetRes 3840X2160w reads as 3840x2160", (3840, 2160),
           _attempt(lambda: vibeue._parse_setres("3840X2160w")))
    _check(results, "rule: r.SetRes '', '1280 x 720' and '1280x720 -x' are not read", [None, None, None],
           [_attempt(lambda: vibeue._parse_setres(v)) for v in ("", "1280 x 720", "1280x720 -x")])
    for bad in ((-1, 0), (1.5, 0), (float("inf"), 0), (True, 0), "1280x720", (1280,)):
        made = str(_attempt(lambda: vibeue.PieSession(640, 360, min_viewport=bad)))
        _check(results, "min_viewport {!r}: ValueError when made, before PIE".format(bad), ["ValueError", None],
               [made.split(":")[0], vibeue.game_world()])

    # The engine state this works around: an off-screen editor whose virtual screen is smaller than the window.
    line = unreal.SystemLibrary.get_command_line()
    _check(results, "fixture: the editor renders off screen", True,
           re.search(r"(^|\s)-renderoffscreen(\s|$)", line, re.IGNORECASE) is not None)
    start = _setres_size()
    _check(results, "fixture: a new editor's r.SetRes is smaller than a 2560x1440 window", True,
           bool(start) and (start[0] < 2560 or start[1] < 1440))

    # The first PIE of this editor, at 2560x1440: the viewport is the window asked for.
    seen, measured, error = await _session(2560, 1440)
    _check(results, "first session: no error", None, error)
    _check(results, "first session: the viewport is about 2560x1440", [True, measured], [_about(measured, 2560, 1440),
                                                                                          measured])
    _check(results, "first session: the measured viewport is reported", measured, _reported(seen))
    _check(results, "first session: the size asked for is kept apart", [2560, 1440], (seen or {}).get("window"))
    _check(results, "first session: no viewport note (no false alarm)", [], _viewport_notes(seen))

    # An intentionally small window, then a larger one (the engine has shrunk r.SetRes to the small one).
    seen, measured, error = await _session(640, 360)
    _check(results, "small window: about 640x360, no error", [True, None], [_about(measured, 640, 360), error])
    _check(results, "small window: reported", measured, _reported(seen))
    _check(results, "small window: no viewport note (no false alarm)", [], _viewport_notes(seen))
    seen, measured, error = await _session(1920, 1080)
    _check(results, "larger after smaller: about 1920x1080, no error", [True, None, measured],
           [_about(measured, 1920, 1080), error, measured])

    # min_viewport: met, then not met (the session is undone and the error says why).
    seen, measured, error = await _session(1280, 720, min_viewport=(1270, 710))
    _check(results, "min_viewport met: about 1280x720, no error", [True, None, measured],
           [_about(measured, 1280, 720), error, measured])
    window_before = _window_values()
    seen, measured, error = await _session(640, 360, min_viewport=(1280, 0))
    _check(results, "min_viewport not met: RuntimeError naming min_viewport", True,
           bool(error) and error.startswith("RuntimeError") and "min_viewport" in error)
    _check(results, "min_viewport not met: PIE stopped (no false alarm)", None, vibeue.game_world())
    _check(results, "min_viewport not met: window settings restored (no false alarm)", window_before,
           _window_values())

    # A viewport that comes out smaller than asked, and one that cannot be read (stood in).
    real = getattr(vibeue, "_game_viewport_size", None)
    try:
        vibeue._game_viewport_size = lambda world: (1274, 682)
        seen, measured, error = await _session(2560, 1440)
        _check(results, "short viewport: entered, reported, named in the notes", [None, [1274, 682], True],
               [error, _reported(seen), any("1274x682" in n for n in (seen or {}).get("notes", []))])
        seen, measured, error = await _session(2560, 1440, min_viewport=(2400, 0))
        _check(results, "short viewport with min_viewport: RuntimeError", True,
               bool(error) and error.startswith("RuntimeError") and "1274x682" in error)
        vibeue._game_viewport_size = lambda world: None
        seen, measured, error = await _session(1280, 720)
        _check(results, "unreadable viewport: entered, None, noted", [None, None, True],
               [error, _reported(seen), any("could not be read" in n for n in (seen or {}).get("notes", []))])
        seen, measured, error = await _session(1280, 720, min_viewport=(0, 0))
        _check(results, "unreadable viewport with min_viewport: RuntimeError", True,
               bool(error) and error.startswith("RuntimeError") and "could not be read" in error)
    finally:
        if real is not None:
            vibeue._game_viewport_size = real
        else:
            del vibeue._game_viewport_size

    # PIE that does not start (a game mode that does not exist): r.SetRes is put back.
    before = _setres()
    seen, measured, error = await _session(3000, 1700, game_mode="/Script/NoSuchModule.NoSuchGameMode")
    _check(results, "PIE did not start: refused as not a game mode", True,
           bool(error) and "is not a loadable AGameModeBase subclass" in error)
    _check(results, "PIE did not start: r.SetRes put back (no false alarm)", before, _setres())

    # The window settings applied without PIE ever starting (a start cut short at any point): put back too.
    before, have = _setres(), _setres_size() or [0, 0]
    expected = "{}x{}w".format(max(3200 + 64, have[0]), max(1800 + 64, have[1]))   # the window plus its frame
    session = vibeue.pie_session(3200, 1800)
    applied = _attempt(lambda: (session._apply_window(), _setres())[1])
    restored = [_attempt(lambda: session._restore_window()), _attempt(lambda: session._restore_offscreen_display())]
    _check(results, "no PIE window: r.SetRes raised for the window, then put back", [expected, [None, None], before],
           [applied, restored, _setres()])

    # r.SetRes held at Console priority (someone's own setting): not raised, and that is noted.
    unreal.SystemLibrary.execute_console_command(None, "{} 1280x720w".format(SETRES))
    seen, measured, error = await _session(1920, 1080)
    _check(results, "r.SetRes held at Console: entered, named in the notes", [None, True],
           [error, any(SETRES in n for n in (seen or {}).get("notes", []))])
