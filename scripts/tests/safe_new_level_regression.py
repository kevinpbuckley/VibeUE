"""Regression checks for vibeue.safe_new_level(). Needs a live UE 5.9 editor with VibeUE.

LevelEditorSubsystem.new_level names its new world /Temp/Untitled_N and saves it with SaveMap. /Temp/ is the
project's Saved/ folder, so when Saved/Untitled_N.umap exists the save takes FileHelpers.cpp SaveWorld's Save-As
branch: the world is DUPLICATED into the target, new_level returns True, the editor stays on /Temp/Untitled_N
and the new map is resident (the next level change fatals the editor). This test copies a map file to
Saved/Untitled_<N>.umap for the next few names to reproduce that on purpose, shows raw new_level leaving the map
resident, and shows safe_new_level refusing while a map is resident and recovering from the duplicate.

Best run in a PRIVATE editor (scripts/run_isolated_editor.py): it reproduces an engine state that is one level
change away from a fatal. It needs nothing dirty and no map resident, creates maps under
/Game/VibeUETests/NewLevel_<stamp>, removes the files it planted in Saved/, and cleanup() deletes its maps:

    import sys
    sys.path.insert(0, r"<VibeUE>/scripts/tests")
    import safe_new_level_regression as t
    res = await t.run()                                   # {"passed", "failed", "details", "root", "original"}
    res["cleanup"] = await t.cleanup(res["root"], res["original"])
"""

import asyncio
import os
import shutil
import time

import unreal
import vibeue

TEMPLATE = "/Engine/Maps/Templates/Template_Default"
PLANT_AHEAD = 8


def _check(results, name, expected, actual):
    ok = expected == actual
    (results["passed"] if ok else results["failed"]).append(name)
    results["details"][name] = {"expected": expected, "actual": actual}
    return ok


def _les():
    return unreal.get_editor_subsystem(unreal.LevelEditorSubsystem)


def _saved_dir():
    return unreal.Paths.convert_relative_path_to_full(unreal.Paths.project_saved_dir())


def _content_dir():
    return unreal.Paths.convert_relative_path_to_full(unreal.Paths.project_content_dir())


def _content_file(package):
    return os.path.join(_content_dir(), package[len("/Game/"):] + ".umap")


def _blank_temp_index():
    """Open a fresh /Temp/Untitled_K level and return K. Keeps no reference to the world."""
    name = unreal.EditorLoadingAndSavingUtils.new_blank_map(False).get_outermost().get_name()
    return int(name.rsplit("_", 1)[-1])


def _plant(after_index, source_file, planted):
    """Copy a real map file to Saved/Untitled_<after_index+1 .. +PLANT_AHEAD>.umap (names not on disk yet only)."""
    for n in range(after_index + 1, after_index + 1 + PLANT_AHEAD):
        path = os.path.join(_saved_dir(), "Untitled_%d.umap" % n)
        if not os.path.exists(path):
            shutil.copyfile(source_file, path)
            planted.append(path)


def _unplant(planted):
    for path in list(planted):
        try:
            os.remove(path)
        except OSError:
            pass
        planted.remove(path)


def _residents():
    return sorted(vibeue._map_package_name(m) for m in unreal.PythonTools.get_resident_maps())


def _release(packages):
    for pkg in packages:
        package = unreal.find_package(pkg)
        if package is not None:
            unreal.EditorLoadingAndSavingUtils.unload_packages([package])
        package = None


def _refusal(fn, *args, **kwargs):
    """The LevelLoadRefused text, or "not refused"."""
    try:
        fn(*args, **kwargs)
        return "not refused"
    except vibeue.LevelLoadRefused as exc:
        return str(exc)


def _exists(package):
    return bool(vibeue._registry_assets(package)) or os.path.exists(_content_file(package))


async def run():
    results = {"passed": [], "failed": [], "details": {}}
    root = "/Game/VibeUETests/NewLevel_%d" % int(time.time())
    original = vibeue._open_level_package()
    results["root"], results["original"] = root, original
    results["details"]["saved dir"] = _saved_dir()
    clean, raw, refused_b, rec, norec, tpl, dirty_d = [root + leaf for leaf in (
        "/L_Clean", "/L_Raw", "/L_RefusedB", "/L_Recovered", "/L_NoRecover", "/L_Template", "/L_DirtyD")]
    planted = []
    pre = [vibeue._dirty_map_package_names(), _residents()]
    if not _check(results, "precondition: no dirty map, no resident map", [[], []], pre):
        return results
    try:
        # 1. Argument refusals change nothing.
        _check(results, "empty path refused", True, "non-empty" in _refusal(vibeue.safe_new_level, ""))
        _check(results, "/Temp target refused", True,
               "long package path" in _refusal(vibeue.safe_new_level, "/Temp/VibeUE_NewLevelTest"))
        _check(results, "missing template refused", True, "no map at template" in _refusal(
            vibeue.safe_new_level, root + "/L_X", template="/Game/VibeUETests/NoSuchTemplate"))
        _check(results, "argument refusals left the level", original, vibeue._open_level_package())

        # 2. Clean path.
        k = _blank_temp_index()
        natural = [n for n in range(k + 1, k + 1 + PLANT_AHEAD)
                   if os.path.exists(os.path.join(_saved_dir(), "Untitled_%d.umap" % n))]
        results["details"]["stale names already on disk ahead of the counter"] = natural
        r = vibeue.safe_new_level(clean)
        results["details"]["clean result"] = r
        _check(results, "clean: created", True, r["created"])
        _check(results, "clean: editor on the new map", clean, vibeue._open_level_package())
        _check(results, "clean: nothing resident", [], _residents())
        _check(results, "clean: map file on disk", True, os.path.isfile(_content_file(clean)))
        if not natural:
            _check(results, "clean: no recovery needed", False, r["recovered"])

        # 3. An existing path is refused.
        _check(results, "existing path refused", True, "already exists" in _refusal(vibeue.safe_new_level, clean))
        _check(results, "refusal left the editor on the map", clean, vibeue._open_level_package())

        # 4. A dirty real map is refused, not thrown away.
        unreal.get_editor_subsystem(unreal.EditorActorSubsystem).spawn_actor_from_class(
            unreal.StaticMeshActor, unreal.Vector(0, 0, 0))
        _check(results, "dirty real map refused", True, "unsaved changes" in _refusal(vibeue.safe_new_level, dirty_d))
        _check(results, "nothing created for the refused call", False, _exists(dirty_d))
        _check(results, "the dirty map is still open and dirty", [clean, True],
               [vibeue._open_level_package(), clean in vibeue._dirty_map_package_names()])
        vibeue.safe_reload_level(confirm_discard=True)
        _check(results, "test edit discarded", [], vibeue._dirty_map_package_names())

        # 5. Reproduce the engine defect with a bare new_level.
        k = _blank_temp_index()
        _plant(k, _content_file(clean), planted)
        results["details"]["planted"] = [os.path.basename(p) for p in planted]
        ok = bool(_les().new_level(raw))
        after = vibeue._open_level_package()
        results["details"]["raw new_level open level"] = after
        _check(results, "raw new_level returned True", True, ok)
        _check(results, "raw new_level left the editor on a planted /Temp name", True,
               after.startswith("/Temp/Untitled_")
               and (after.rsplit("/", 1)[-1] + ".umap") in [os.path.basename(p) for p in planted])
        _check(results, "raw new_level left the new map resident", [raw], _residents())

        # 6. safe_new_level refuses while that map is resident (the AB#262 state).
        msg = _refusal(vibeue.safe_new_level, refused_b)
        _check(results, "resident map refused", True, "resident" in msg and raw in msg)
        _check(results, "refused call created nothing", False, _exists(refused_b))
        _check(results, "refused call left the level", after, vibeue._open_level_package())
        _release([raw])
        _check(results, "unload_packages released the raw map", [], _residents())

        # 7. safe_new_level meets the same defect on its own call and recovers.
        r = vibeue.safe_new_level(rec)
        results["details"]["recovered result"] = r
        _check(results, "recover: created", True, r["created"])
        _check(results, "recover: the duplicate was detected", True, r["recovered"])
        _check(results, "recover: released the new map", [rec], r["released"])
        _check(results, "recover: editor on the new map", rec, vibeue._open_level_package())
        _check(results, "recover: nothing resident", [], _residents())
        _check(results, "recover: map file on disk", True, os.path.isfile(_content_file(rec)))
        _check(results, "recover: stale Saved/Untitled names reported", True, bool(r["stale_temp_maps"]))

        # 8. recover=False reports instead of acting.
        state = None
        try:
            vibeue.safe_new_level(norec, recover=False)
        except vibeue.NewLevelIncomplete as exc:
            state = exc.state
        _check(results, "recover=False raises NewLevelIncomplete", True, state is not None)
        if state is not None:
            results["details"]["recover=False state"] = state
            _check(results, "recover=False: state names the resident map", [norec], state["resident_maps"])
            _check(results, "recover=False: editor left on /Temp", True, state["level"].startswith("/Temp/"))
            _release(state["resident_maps"])
        _check(results, "manual release after recover=False", [], _residents())
        vibeue.safe_load_level(rec)
        _check(results, "back on a saved map", rec, vibeue._open_level_package())

        # 9. Template path, with the planted files gone (the engine's normal branch).
        _unplant(planted)
        r = vibeue.safe_new_level(tpl, template=TEMPLATE)
        results["details"]["template result"] = r
        _check(results, "template: created", True, r["created"])
        _check(results, "template: editor on the new map", tpl, vibeue._open_level_package())
        _check(results, "template: nothing resident", [], _residents())
        _check(results, "template: the map has actors", True,
               len(unreal.get_editor_subsystem(unreal.EditorActorSubsystem).get_all_level_actors()) > 0)
    except Exception as exc:
        results["failed"].append("raised")
        results["details"]["error"] = repr(exc)
    finally:
        _unplant(planted)
        _release([m for m in _residents() if m.startswith(root)])      # only this test's maps
        results["details"]["resident at end"] = _residents()
        results["details"]["dirty maps at end"] = vibeue._dirty_map_package_names()
        results["details"]["open level at end"] = vibeue._open_level_package()
    return results


async def cleanup(root, original=None):
    """Leave the test maps (back to `original`, or a blank /Temp level) and delete them. Returns what is left."""
    await asyncio.sleep(0)      # leave the script's editor transaction: delete_asset_unattended refuses inside one
    if original and not original.startswith("/Temp/"):
        vibeue.safe_load_level(original)
    else:
        unreal.EditorLoadingAndSavingUtils.new_blank_map(False).get_name()
    await asyncio.sleep(0)
    registry = unreal.AssetRegistryHelpers.get_asset_registry()
    deleted = []
    for data in registry.get_assets_by_path(root, recursive=True) or []:
        package = str(data.package_name)
        reply = unreal.AssetDiscoveryService.delete_asset_unattended(package, True)
        deleted.append([package, bool(reply.success), str(reply.error_message)])
        await asyncio.sleep(0)
    folder = os.path.join(_content_dir(), root[len("/Game/"):])
    shutil.rmtree(folder, ignore_errors=True)
    parent = os.path.dirname(folder)
    if os.path.isdir(parent) and not os.listdir(parent):
        os.rmdir(parent)                  # /Game/VibeUETests, when this test was its only user
    registry.scan_paths_synchronous(["/Game/VibeUETests"], True)
    return {"deleted": deleted, "folder_exists": os.path.isdir(folder),
            "left": [str(d.package_name) for d in registry.get_assets_by_path(root, recursive=True) or []],
            "open_level": vibeue._open_level_package(), "resident_maps": _residents(),
            "dirty_maps": vibeue._dirty_map_package_names()}
