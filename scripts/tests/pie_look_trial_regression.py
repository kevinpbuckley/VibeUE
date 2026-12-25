"""Regression check for Skills/pie-testing/SKILL.md: look trials in PIE that must not edit the level.

UE 5.9 Python returns a struct property BY REFERENCE into its owner (PyUtil.cpp:1935-1950,
EPyConversionMethod::Reference): setting a field on the struct that get_editor_property("settings") returns writes
straight into the PostProcessVolume. `.copy()` gives a detached struct. Checks:

  engine_view_*   in place: the volume's value changes, and its external actor package is NOT marked dirty
                  (control: set_editor_property with a changed struct does mark it).
  engine_copy_*   on a .copy(): the volume keeps its value and its package stays clean.
  engine_pie_*    during PIE, the same two edits on the EDITOR volume (the one a camera recipe would read from):
                  the in-place edit changes the editor level, survives StopPIE and leaves no dirty flag.

Run from an execute_python script (top-level await) in a DISPOSABLE editor session (scripts/run_isolated_editor.py),
passing the script's call_tool. Refuses to call new_level() if any map or content package is dirty. It creates one
run-owned folder /Game/VibeUETests/PieLookTrial_<ms>_<hex> with a World Partition level:

    import sys
    sys.path.insert(0, r"<VibeUE>/scripts/tests")
    import pie_look_trial_regression as t
    res = await t.run(call_tool)         # res["folder"] names the run folder
    # In a SEPARATE fresh process (e.g. a --commandlet run after the editor exits):
    res = t.cleanup(folder)              # removes only that folder and its external actor/object folders

Returns {"passed": [...], "failed": [...], "not_run": [...], "details": {...}}.
"""

import asyncio
import os
import re
import shutil
import time
import uuid

import unreal

ROOT = "/Game/VibeUETests"
FOLDER_RE = re.compile(r"/Game/VibeUETests/PieLookTrial_\d+_[0-9a-f]{8}")
LEVEL = "L_PieLookTrial"


def _new_results():
    return {"passed": [], "failed": [], "not_run": [], "details": {}}


def _check(res, name, expected, actual):
    ok = expected == actual
    (res["passed"] if ok else res["failed"]).append(name)
    res["details"][name] = {"expected": expected, "actual": actual}
    return ok


def _refuse_if_dirty(utils=None):
    utils = unreal.EditorLoadingAndSavingUtils if utils is None else utils
    dirty_maps = sorted(p.get_name() for p in utils.get_dirty_map_packages())
    dirty_content = sorted(p.get_name() for p in utils.get_dirty_content_packages())
    if dirty_maps or dirty_content:
        raise RuntimeError(
            "refusing to replace the open level: unsaved maps %s, unsaved content %s"
            % (dirty_maps, dirty_content))


def _ues():
    return unreal.get_editor_subsystem(unreal.UnrealEditorSubsystem)


def _dirty(pkg):
    return bool(unreal.EditorLoadingAndSavingUtils.is_package_dirty(pkg))


def _bloom(ppv):
    return round(ppv.get_editor_property("settings").get_editor_property("bloom_intensity"), 3)


def _save(pkg):
    return bool(unreal.EditorLoadingAndSavingUtils.save_packages([pkg], True))


async def _frames(seconds, step=0.05):
    end = time.perf_counter() + seconds
    while time.perf_counter() < end:
        await asyncio.sleep(step)


async def run(call_tool):
    res = _new_results()
    if call_tool is None:
        raise RuntimeError("run(call_tool) needs the editor's call_tool (not available in a commandlet)")
    _refuse_if_dirty()
    stamp = "PieLookTrial_%d_%s" % (int(time.time() * 1000), uuid.uuid4().hex[:8])
    folder = ROOT + "/" + stamp
    disk = os.path.join(unreal.Paths.project_content_dir(), "VibeUETests", stamp)
    if os.path.exists(disk) or unreal.EditorAssetLibrary.does_directory_exist(folder):
        raise RuntimeError("run folder already exists: " + folder)
    res["folder"] = folder
    les = unreal.get_editor_subsystem(unreal.LevelEditorSubsystem)
    eas = unreal.get_editor_subsystem(unreal.EditorActorSubsystem)
    gs = unreal.GameplayStatics
    started = False
    try:
        if not _check(res, "fixture: World Partition level created", True, les.new_level(folder + "/" + LEVEL, True)):
            return res
        await _frames(0.3)
        ppv = eas.spawn_actor_from_class(unreal.PostProcessVolume, unreal.Vector(0, 0, 0))
        ppv.set_actor_label("VibeUELookVolume")
        s = ppv.get_editor_property("settings")
        s.set_editor_property("override_bloom_intensity", True)
        s.set_editor_property("bloom_intensity", 1.0)
        _check(res, "fixture: level saved", True, unreal.EditorLoadingAndSavingUtils.save_dirty_packages(True, True))
        pkg = ppv.get_package()
        _check(res, "fixture: the volume lives in its own external package", True,
               pkg.get_name().startswith("/Game/__ExternalActors__/"))
        _check(res, "fixture: the volume's package is clean after the save", False, _dirty(pkg))
        _check(res, "fixture: bloom starts at 1.0", 1.0, _bloom(ppv))

        # -- Editor world: in place vs a copy.
        view = ppv.get_editor_property("settings")
        view.bloom_intensity = 3.0
        _check(res, "engine_view: an in-place edit changes the volume", 3.0, _bloom(ppv))
        _check(res, "engine_view: an in-place edit does NOT mark the volume's external package dirty", False,
               _dirty(pkg))
        changed = ppv.get_editor_property("settings").copy()
        changed.bloom_intensity = 3.5
        ppv.set_editor_property("settings", changed)
        _check(res, "control: set_editor_property with a changed struct does mark it dirty", [3.5, True],
               [_bloom(ppv), _dirty(pkg)])
        _check(res, "fixture: volume saved again", True, _save(pkg))
        _check(res, "fixture: clean before the copy edit", False, _dirty(pkg))
        copy = ppv.get_editor_property("settings").copy()
        copy.bloom_intensity = 7.0
        _check(res, "engine_copy: the copy holds the new value", 7.0, round(copy.bloom_intensity, 3))
        _check(res, "engine_copy: the volume keeps its value", 3.5, _bloom(ppv))
        _check(res, "engine_copy: the volume's package stays clean", False, _dirty(pkg))

        # -- PIE.
        await call_tool("EditorToolset.EditorAppToolset.StartPIE",
                        options={"playMode": "PlayMode_InEditorFloating", "warmupSeconds": 0.5})
        started = True
        world = _ues().get_game_world()
        if not _check(res, "fixture: PIE world", True, world is not None):
            res["not_run"] += ["engine_pie"]
            return res
        copy = ppv.get_editor_property("settings").copy()
        copy.bloom_intensity = 9.0
        _check(res, "engine_pie: a copy of the editor volume's settings leaves the editor package clean", False,
               _dirty(pkg))
        view = ppv.get_editor_property("settings")
        view.bloom_intensity = 5.0
        _check(res, "engine_pie: an in-place edit of the editor volume during PIE changes the editor volume", 5.0,
               _bloom(ppv))
        _check(res, "engine_pie: ... without marking its package dirty", False, _dirty(pkg))
        world = None
    except Exception as e:  # noqa: BLE001 - a failed check with the error; the report still goes out
        _check(res, "error: the run raised", None, "%s: %s" % (type(e).__name__, e))
    finally:
        if started:
            try:
                await call_tool("EditorToolset.EditorAppToolset.StopPIE")
            except Exception as e:  # noqa: BLE001 - record, the report still goes out
                res["details"]["stop_pie_error"] = str(e)
            for _ in range(100):
                if _ues().get_game_world() is None:
                    break
                await asyncio.sleep(0.05)
    if started:
        _check(res, "engine_pie: the editor volume still holds the in-PIE edit after StopPIE", 5.0, _bloom(ppv))
        _check(res, "engine_pie: ... and its package is still not dirty", False, _dirty(pkg))
    res["details"]["dirty_after_pie"] = sorted(
        p.get_name() for p in unreal.EditorLoadingAndSavingUtils.get_dirty_map_packages())
    return res


def cleanup(folder):
    """Remove the run folder in a SEPARATE fresh process (PieLookTrial_<ms>_<hex> only), with its
    __ExternalActors__ / __ExternalObjects__ mirrors."""
    res = _new_results()
    if not FOLDER_RE.fullmatch(folder):
        raise ValueError("refusing to clean " + folder)
    level_pkg = unreal.find_package(folder + "/" + LEVEL)
    if level_pkg is not None:
        raise RuntimeError(
            "refusing to clean %s in the process holding %s open; run cleanup(folder) in a separate process"
            % (folder, level_pkg.get_name()))
    stamp = folder.rsplit("/", 1)[-1]
    content = unreal.Paths.project_content_dir()
    for sub in ("", "__ExternalActors__", "__ExternalObjects__"):
        disk = os.path.join(content, sub, "VibeUETests", stamp) if sub else os.path.join(content, "VibeUETests", stamp)
        if os.path.isdir(disk):
            shutil.rmtree(disk, ignore_errors=True)
        _check(res, "removed " + (sub or "run folder"), False, os.path.exists(disk))
    return res
