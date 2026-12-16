"""Regression checks for vibeue._CvarBracket, the set/restore of console variables behind capture_poses() and
measure_ab(). Needs UE 5.9 with VibeUE; runs in a private editor or a commandlet (scripts/run_isolated_editor.py).

A console variable remembers who set it (its set-by priority: Constructor < Scalability < ... < Temp < Console)
and a lower priority cannot override a higher one. Setting a value through the console, and putting the old
value back the same way, leaves the variable at Console priority: later scalability changes (sg.*) no longer
move it. The bracket sets at Temp priority with a tag of its own and restores by removing that tag
(UnsetCVarTag <tag>), so the variable returns to whatever value and priority are highest without
it, and brackets can end in any order. A variable already held at Console priority ignores Temp: then the bracket
writes it through the console and puts back the value held before (its priority was Console already), unless
someone changed it meanwhile; brackets overlapping on such a variable do not coordinate (not checked here).

The checks use r.ShadowQuality, which BaseScalability.ini sets to 0 at sg.ShadowQuality 0 and to 3 at 1. They
change console variables of the editor they run in (and finish by setting sg.ShadowQuality back and removing any
Console setting of it, of r.ShadowQuality and of r.ScreenPercentage, and the test's own Preview-priority
tag); run them in a private one:

    import sys
    sys.path.insert(0, r"<VibeUE>/scripts/tests")
    import cvar_bracket_regression as t
    t.run()          # {"passed", "failed", "details"}
"""

import unreal
import vibeue

CVAR = "r.ShadowQuality"
GROUP = "sg.ShadowQuality"
AT_LOW, AT_MEDIUM = 0, 3          # r.ShadowQuality at sg.ShadowQuality 0 and 1 (BaseScalability.ini)
PCT = "r.ScreenPercentage"
TEST_TAG = "VibeUECvarBracketTest"   # a Preview-priority (below Temp) setting this test makes and removes


def _check(results, name, expected, actual):
    ok = expected == actual
    (results["passed"] if ok else results["failed"]).append(name)
    results["details"][name] = {"expected": expected, "actual": actual}
    return ok


def _cmd(text):
    unreal.SystemLibrary.execute_console_command(None, text)


def _value():
    return int(unreal.SystemLibrary.get_console_variable_int_value(CVAR))


def _group(level):
    """Apply a scalability level to the shadow group; r.ShadowQuality follows unless something outranks Scalability."""
    _cmd("{} {}".format(GROUP, level))
    return _value()


def _unpin():
    """Drop any Console-priority value of CVAR, so it follows scalability again."""
    _cmd("UnsetCVar {} -setby=Console".format(CVAR))


def _follows_scalability():
    """Whether CVAR still moves with the shadow group: (value at level 1, value at level 0) == (3, 0)."""
    medium = _group(1)
    low = _group(0)
    return (medium, low) == (AT_MEDIUM, AT_LOW)


def _fresh():
    """Start a section unpinned, at sg.ShadowQuality 0, so each section fails only for its own reason."""
    _unpin()
    _group(0)


def _bracket():
    return vibeue._CvarBracket(None)


def run():
    results = {"passed": [], "failed": [], "details": {}}
    group_before = int(unreal.SystemLibrary.get_console_variable_int_value(GROUP))
    try:
        _checks(results)
    finally:
        _cmd("{} {}".format(GROUP, group_before))
        _cmd("UnsetCVar {} -setby=Console".format(GROUP))
        _cmd("UnsetCVarTag {}".format(TEST_TAG))
        _cmd("UnsetCVar {} -setby=Console".format(PCT))
        _unpin()
    return results


def _checks(results):
    read = vibeue._cvar_int
    _unpin()
    _check(results, "fixture: r.ShadowQuality follows sg.ShadowQuality", True, _follows_scalability())

    # The engine behaviour this works around: a console set pins the variable at Console priority.
    _cmd("{} 2".format(CVAR))
    _check(results, "engine: after a console set, sg.ShadowQuality no longer moves it", (2, 2),
           (_group(1), _group(0)))
    _unpin()
    _check(results, "engine: UnsetCVar -setby=Console lets it follow again", True, _follows_scalability())

    # One bracket: the value is applied and put back, and the variable still follows scalability.
    _fresh()
    bracket = _bracket()
    old = bracket.set(CVAR, 2, read=read)
    _check(results, "set: returns the value before and applies the new one", (AT_LOW, 2), (old, _value()))
    notes = bracket.restore()
    _check(results, "restore: old value back, no notes", (AT_LOW, []), (_value(), notes))
    _check(results, "restore: the variable still follows sg.ShadowQuality (not pinned)", True,
           _follows_scalability())

    # Two brackets ending out of order: each takes back only its own value.
    _fresh()
    outer, inner = _bracket(), _bracket()
    outer.set(CVAR, 2, read=read)
    inner.set(CVAR, 4, read=read)
    _check(results, "nested: the later set wins while both are open", 4, _value())
    outer.restore()
    _check(results, "nested: ending the outer bracket first keeps the inner value", 4, _value())
    inner.restore()
    _check(results, "nested: ending both restores the original value", AT_LOW, _value())
    _check(results, "nested: the variable still follows sg.ShadowQuality", True, _follows_scalability())

    # Setting the same variable twice in one bracket: restore still puts back the first value.
    _fresh()
    twice = _bracket()
    twice.set(CVAR, 2, read=read)
    twice.set(CVAR, 4, read=read)
    _check(results, "same bracket, two sets: the last value applies", 4, _value())
    twice.restore()
    _check(results, "same bracket, two sets: restore puts back the original value", AT_LOW, _value())
    _check(results, "same bracket, two sets: still follows sg.ShadowQuality", True, _follows_scalability())

    # A variable already held at Console priority (a user's own setting): still applied, restored, and left
    # at Console as it was, not unpinned.
    _fresh()
    _cmd("{} 1".format(CVAR))
    held = _bracket()
    held.set(CVAR, 4, read=read)
    _check(results, "held at Console: the new value is still applied", 4, _value())
    held.restore()
    _check(results, "held at Console: the user's value is back", 1, _value())
    _check(results, "held at Console: it stays at Console priority (sg does not move it)", (1, 1),
           (_group(1), _group(0)))
    _unpin()
    _check(results, "held at Console: no Temp setting left behind", True, _follows_scalability())

    # Two brackets on a Console-held variable, ending in order.
    _fresh()
    _cmd("{} 1".format(CVAR))
    outer, inner = _bracket(), _bracket()
    outer.set(CVAR, 2, read=read)
    inner.set(CVAR, 4, read=read)
    inner.restore()
    _check(results, "held, nested: ending the inner bracket puts the outer value back", 2, _value())
    outer.restore()
    _check(results, "held, nested: ending both puts the held value back", 1, _value())

    # One bracket setting a Console-held variable twice: the first held value comes back.
    _fresh()
    _cmd("{} 1".format(CVAR))
    again = _bracket()
    again.set(CVAR, 2, read=read)
    again.set(CVAR, 4, read=read)
    again.restore()
    _check(results, "held, same bracket, two sets: the held value is back", 1, _value())
    # ... and someone else's Console setting made between the two sets comes back instead.
    _fresh()
    _cmd("{} 1".format(CVAR))
    again = _bracket()
    again.set(CVAR, 2, read=read)
    _cmd("{} 5".format(CVAR))
    again.set(CVAR, 4, read=read)
    again.restore()
    _check(results, "held, same bracket, edited between sets: the newer Console setting is back", 5, _value())

    # Held at Console, the hold is removed while the bracket is open, then the bracket sets again (now at Temp):
    # restore must not write the old held value back over it.
    _fresh()
    _cmd("{} 1".format(CVAR))
    released = _bracket()
    released.set(CVAR, AT_LOW, read=read)
    _unpin()
    released.set(CVAR, 2, read=read)
    released.restore()
    _check(results, "held, then released while open: not pinned again on restore", (AT_LOW, True),
           (_value(), _follows_scalability()))

    # A value the engine stores rounded (32-bit float: 99.999 reads back as 99.9990005) is applied at Temp,
    # not taken for a Console hold: afterwards a lower-priority setting still moves the variable.
    _cmd("SetCVar {} 100 -setby=Preview -tag={}".format(PCT, TEST_TAG))
    _check(results, "fixture: r.ScreenPercentage 100 from a lower priority", 100.0,
           unreal.SystemLibrary.get_console_variable_float_value(PCT))
    rounded = _bracket()
    rounded.set(PCT, 99.999)
    rounded.restore()
    _check(results, "rounded float: value restored", 100.0, unreal.SystemLibrary.get_console_variable_float_value(PCT))
    _cmd("SetCVar {} 80 -setby=Preview -tag={}".format(PCT, TEST_TAG))
    _check(results, "rounded float: not pinned (a lower-priority change still applies)", 80.0,
           unreal.SystemLibrary.get_console_variable_float_value(PCT))
    _cmd("UnsetCVarTag {}".format(TEST_TAG))

    # Someone else's Console setting made while a bracket is open is kept.
    _fresh()
    _cmd("{} 1".format(CVAR))
    held = _bracket()
    held.set(CVAR, 4, read=read)
    _cmd("{} 5".format(CVAR))
    held.restore()
    _check(results, "held: a newer Console setting made meanwhile is kept", 5, _value())
    _fresh()
    temp = _bracket()
    temp.set(CVAR, 2, read=read)
    _cmd("{} 5".format(CVAR))
    temp.restore()
    _check(results, "Temp: a Console setting made meanwhile is kept", 5, _value())

    # Set at Temp, then someone pins it, then the same bracket sets it again: back to their value.
    _fresh()
    mixed = _bracket()
    mixed.set(CVAR, 2, read=read)
    _cmd("{} 5".format(CVAR))
    mixed.set(CVAR, 4, read=read)
    _check(results, "mixed: the second set is applied over the Console setting", 4, _value())
    mixed.restore()
    _check(results, "mixed: restore puts back the Console setting made in between", 5, _value())

    # A scalability group is refused: its member variables follow only a console set of the group.
    group = _bracket()
    try:
        group.set(GROUP, 1, read=read)
        refused = False
    except vibeue.PoseCaptureError:
        refused = True
    _check(results, "a scalability group (sg.*) is refused", True, refused)

    # A float variable, and a restore with no world.
    before = unreal.SystemLibrary.get_console_variable_float_value(PCT)
    floats = _bracket()
    floats.set(PCT, 50.0)
    _check(results, "float: applied", 50.0, unreal.SystemLibrary.get_console_variable_float_value(PCT))
    floats.restore(None)
    _check(results, "float: restored", before, unreal.SystemLibrary.get_console_variable_float_value(PCT))
