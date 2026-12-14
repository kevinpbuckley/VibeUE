"""Regression checks for vibeue.safe_save_packages(). Needs a live UE 5.9 editor with VibeUE.

EditorLoadingAndSavingUtils.save_packages / EditorAssetLibrary.save_loaded_assets answer ONE bool for the whole
batch: when one package of several fails, the others are already on disk and nothing says which ones. Saving a
level that uses external actors (World Partition) also saves every dirty package under its __ExternalActors__ /
__ExternalObjects__ folders (FileHelpers.cpp SaveWorld -> SaveExternalPackages), so a script that saves "its" map
writes edits it never made. dirty_snapshot()/dirty_delta() cannot see a second edit to a package that was already
dirty.

The "engine:" checks record that baseline and pass with or without the helper. The other checks exercise
safe_save_packages: every target declared, everything validated before the first write, a refusal writes
nothing, a failure names what was saved and what was not.

Failures are injected by making a package file read-only (as move_assets_clean_regression does; verified on
Windows). Run run() in a DISPOSABLE editor (scripts/run_isolated_editor.py): it opens a new partitioned level,
needs PIE stopped and writes only under /Game/VibeUETests/Save_<id> (plus that level's __ExternalActors__ /
__ExternalObjects__ folders). The saved files are left for verify_reload(), which reads them back in a NEW
--commandlet process (it loads the map as an asset, which is only safe there); cleanup() then deletes them:

    import sys
    sys.path.insert(0, r"<VibeUE>/scripts/tests")
    import safe_save_packages_regression as t
    res = await t.run()       # {"passed", "failed", "details", "base", "expect"}
    # then, in a NEW --commandlet process: t.verify_reload(res["base"], res["expect"]); t.cleanup(res["base"])
"""

import asyncio
import hashlib
import os
import re
import shutil
import stat
import uuid

import unreal
import vibeue

ROOT = "/Game/VibeUETests"


def _check(results, name, ok, detail=None):
    (results["passed"] if ok else results["failed"]).append(name)
    if detail is not None:
        results["details"][name] = detail
    return ok


def _disk(package):
    content = unreal.Paths.convert_relative_path_to_full(unreal.Paths.project_content_dir())
    return os.path.join(content, package[len("/Game/"):].replace("/", os.sep))


def _file(package):
    for ext in (".uasset", ".umap"):
        if os.path.exists(_disk(package) + ext):
            return _disk(package) + ext
    return None


def _stamp(package):
    """(mtime_ns, sha256) of the package file, or None when there is no file."""
    path = _file(package)
    if not path:
        return None
    with open(path, "rb") as f:
        return os.stat(path).st_mtime_ns, hashlib.sha256(f.read()).hexdigest()


def _stamps(packages):
    return {p: _stamp(p) for p in packages}


def _dirty(package):
    return package in vibeue.dirty_snapshot()


def _new_physical_material(folder, name, friction):
    tools = unreal.AssetToolsHelpers.get_asset_tools()
    asset = tools.create_asset(name, folder, unreal.PhysicalMaterial, unreal.PhysicalMaterialFactoryNew())
    asset.set_editor_property("friction", friction)
    return asset.get_outermost().get_name()


def _set_friction(package, friction):
    asset = unreal.EditorAssetLibrary.load_asset(package)
    asset.set_editor_property("friction", friction)


def _save_now(packages):
    """Engine save, used only to set up fixtures."""
    pkgs = [unreal.find_package(p) for p in packages]
    return bool(unreal.EditorLoadingAndSavingUtils.save_packages(pkgs, False))


def _read_only(package, on):
    path = _file(package)
    os.chmod(path, stat.S_IREAD if on else (stat.S_IREAD | stat.S_IWRITE))


def _world():
    return unreal.get_editor_subsystem(unreal.UnrealEditorSubsystem).get_editor_world()


def _move(actor, x, y):
    actor.modify(True)      # set_actor_location alone does not mark the external package dirty
    actor.set_actor_location(unreal.Vector(x, y, 0), False, False)


def _actor_package(actor):
    return actor.get_package().get_name()


def _external_prefixes(map_package):
    mount, rest = map_package[1:].split("/", 1)
    return ["/%s/__ExternalActors__/%s/" % (mount, rest), "/%s/__ExternalObjects__/%s/" % (mount, rest)]


def _externals(packages, level):
    return sorted(p for p in packages if any(p.startswith(x) for x in _external_prefixes(level)))


def _call(fn):
    try:
        return fn(), None
    except Exception as exc:   # noqa: BLE001 - the type is the check
        return None, exc


def _expect_refused(results, name, call, untouched, refused, reason=None):
    """call() must raise PackageSaveRefused for exactly the `refused` names (each reason containing `reason`),
    list every other name as not attempted, and leave every file in `untouched` exactly as it was."""
    before = _stamps(untouched)
    _, error = _call(call)
    res = getattr(error, "result", None) or {}
    got = res.get("refused", {})
    ok = (type(error).__name__ == "PackageSaveRefused" and set(got) == set(refused)
          and (reason is None or all(reason in v for v in got.values()))
          and not res.get("saved") and _stamps(untouched) == before)
    _check(results, name, ok, {"error": repr(error), "result": res, "files_unchanged": _stamps(untouched) == before})
    return res


async def run():
    results = {"passed": [], "failed": [], "details": {}, "base": None, "expect": {}}
    base = "%s/Save_%s" % (ROOT, uuid.uuid4().hex[:8])
    results["base"] = base
    data, sibling, maps = base + "/Data", base + "_Sibling/Data", base + "/Maps"
    read_only = []
    patched = None
    have_helper = hasattr(vibeue, "safe_save_packages")
    _check(results, "vibeue.safe_save_packages exists", have_helper)
    try:
        vibeue.require_no_pie("safe_save_packages regression")
        await asyncio.sleep(0)

        # --- Fixtures saved once, so each later edit dirties a package that exists on disk.
        a = _new_physical_material(data, "PM_A", 0.11)
        b = _new_physical_material(data, "PM_B", 0.12)
        other = _new_physical_material(data, "PM_Other", 0.13)
        out_of_root = _new_physical_material(sibling, "PM_Sibling", 0.14)
        _check(results, "fixtures saved", _save_now([a, b, other, out_of_root]), [a, b, other, out_of_root])

        # --- engine: one bool for a batch, with the first package already written.
        _set_friction(a, 0.21)
        _set_friction(b, 0.22)
        _read_only(b, True)
        read_only.append(b)
        stamp_a = _stamp(a)
        engine_ok = bool(unreal.EditorLoadingAndSavingUtils.save_packages(
            [unreal.find_package(a), unreal.find_package(b)], True))
        _read_only(b, False)
        read_only.remove(b)
        _check(results, "engine: batch save answers False while one package was written",
               engine_ok is False and _stamp(a) != stamp_a and not _dirty(a) and _dirty(b),
               {"returned": engine_ok, "a_written": _stamp(a) != stamp_a, "a_dirty": _dirty(a), "b_dirty": _dirty(b)})
        _save_now([b])

        # --- engine: dirty_delta does not see a second edit to an already-dirty package.
        _set_friction(other, 0.31)                     # someone else's unsaved work
        before = vibeue.dirty_snapshot()
        _set_friction(other, 0.32)                     # this script edits it too
        _check(results, "engine: dirty_delta misses edits to a pre-dirty package",
               other in before and other not in vibeue.dirty_delta(before)["dirtied"], vibeue.dirty_delta(before))

        if have_helper:
            save = vibeue.safe_save_packages

            # --- Refusals write nothing at all, not even the valid packages of the same request.
            _set_friction(a, 0.41)
            _set_friction(out_of_root, 0.44)
            res = _expect_refused(results, "pre-dirty package refused, nothing written",
                                  lambda: save([a, other], roots=[base], before=before), [a, other], [other],
                                  "already dirty")
            _check(results, "refusal lists the valid package as not attempted", res.get("not_attempted") == [a], res)
            _expect_refused(results, "sibling-prefix root refused, nothing written",
                            lambda: save([a, out_of_root], roots=[base], before=before), [a, out_of_root],
                            [out_of_root], "outside roots")
            _expect_refused(results, "unknown package refused", lambda: save([data + "/PM_Missing"], roots=[base],
                                                                             before=before), [a],
                            [data + "/PM_Missing"], "not loaded")
            _expect_refused(results, "/Temp package refused", lambda: save(["/Temp/Untitled_1"], roots=[base],
                                                                           before=before), [a], ["/Temp/Untitled_1"])
            for name, kwargs, kind in (
                    ("before=None", {"roots": [base], "before": None}, TypeError),
                    ("before is a dirty_delta dict", {"roots": [base], "before": vibeue.dirty_delta(before)},
                     TypeError),
                    ("roots is a string", {"roots": base, "before": before}, ValueError),
                    ("empty roots", {"roots": [], "before": before}, ValueError),
                    ("whole-mount root", {"roots": ["/Game"], "before": before}, ValueError),
                    ("/Temp root", {"roots": ["/Temp/Stuff"], "before": before}, ValueError),
                    ("external-folder root", {"roots": ["/Game/__ExternalActors__/X"], "before": before},
                     ValueError)):
                _, error = _call(lambda: save([a], **kwargs))
                _check(results, "argument check: " + name, type(error) is kind and _dirty(a), repr(error))
            _check(results, "refusals left the targets dirty", _dirty(a) and _dirty(other) and _dirty(out_of_root))

            # --- Clean success with an object path, a trailing-slash root and a clean package in the request.
            stamp_b = _stamp(b)
            result = save([a + ".PM_A", b], roots=[base + "/"], before=before)
            _check(results, "clean save: a saved, b unchanged and not rewritten",
                   result.get("ok") and result.get("saved") == [a] and result.get("unchanged") == [b]
                   and not _dirty(a) and _stamp(b) == stamp_b, result)
            results["expect"][a] = 0.41

            # --- Names are case-insensitive: a lower-case request saves the package under its real name.
            before = vibeue.dirty_snapshot()
            _set_friction(b, 0.43)
            stamp_b = _stamp(b)
            result, error = _call(lambda: save([b.lower()], roots=[base.lower()], before=before))
            _check(results, "lower-case name and root: saved under the engine's name",
                   error is None and result.get("saved") == [b] and _stamp(b) != stamp_b and not _dirty(b),
                   {"result": result, "error": repr(error)})
            results["expect"][b] = 0.43

            # --- A later save fails: the earlier one stays on disk and both are named.
            c = _new_physical_material(data, "PM_C", 0.15)
            d = _new_physical_material(data, "PM_D", 0.16)
            _save_now([c, d])
            before = vibeue.dirty_snapshot()
            _set_friction(c, 0.51)
            _set_friction(d, 0.52)
            _read_only(d, True)
            read_only.append(d)
            stamp_c, stamp_d = _stamp(c), _stamp(d)
            _, error = _call(lambda: save([c, d], roots=[base], before=before))
            res = getattr(error, "result", {}) or {}
            _check(results, "later failure raises PackageSaveFailed naming saved and failed",
                   type(error).__name__ == "PackageSaveFailed" and isinstance(error, vibeue.PackageSaveError)
                   and res.get("saved") == [c] and res.get("failed") == [d] and d in res.get("errors", {})
                   and not res.get("ok"), {"error": repr(error), "result": res})
            _check(results, "later failure: c on disk, d file untouched and still dirty",
                   _stamp(c) != stamp_c and _stamp(d) == stamp_d and _dirty(d) and not _dirty(c))
            results["expect"][c] = 0.51

            # --- The documented retry: same `before`, file writable again.
            _read_only(d, False)
            read_only.remove(d)
            result, error = _call(lambda: save([c, d], roots=[base], before=before))
            _check(results, "retry with the original before saves the failed package",
                   error is None and result.get("saved") == [d] and result.get("unchanged") == [c],
                   {"result": result, "error": repr(error)})

            # --- The first failure stops the batch.
            e = _new_physical_material(data, "PM_E", 0.17)
            _save_now([e])
            before = vibeue.dirty_snapshot()
            _set_friction(d, 0.61)
            _set_friction(e, 0.62)
            _read_only(d, True)
            read_only.append(d)
            stamp_e = _stamp(e)
            _, error = _call(lambda: save([d, e], roots=[base], before=before))
            res = getattr(error, "result", {}) or {}
            _check(results, "first failure stops the batch: e not attempted",
                   res.get("failed") == [d] and res.get("not_attempted") == [e] and _stamp(e) == stamp_e
                   and _dirty(e), res)
            _read_only(d, False)
            read_only.remove(d)
            _save_now([d, e])

        # --- World Partition: external actor and actor folder packages.
        level = maps + "/L_Save"
        vibeue.safe_new_level(level, partitioned=True)
        eas = unreal.get_editor_subsystem(unreal.EditorActorSubsystem)
        mine = eas.spawn_actor_from_class(unreal.StaticMeshActor, unreal.Vector(0, 0, 0))
        theirs = eas.spawn_actor_from_class(unreal.StaticMeshActor, unreal.Vector(500, 0, 0))
        mine.set_folder_path("SaveTest")
        mine_pkg, theirs_pkg = _actor_package(mine), _actor_package(theirs)
        _check(results, "actors are external packages", "/__ExternalActors__/" in mine_pkg, mine_pkg)
        _save_now([level] + _externals(vibeue.dirty_snapshot(), level))

        # --- engine: saving the map also saves another actor's dirty external package.
        _move(theirs, 550, 0)
        _world().get_world_settings().set_editor_property("kill_z", -12345.0)
        _check(results, "engine fixture: other actor and map dirty", _dirty(theirs_pkg) and _dirty(level))
        stamp_theirs = _stamp(theirs_pkg)
        engine_ok = _save_now([level])
        _check(results, "engine: map save also writes an undeclared dirty external actor",
               engine_ok and not _dirty(theirs_pkg) and _stamp(theirs_pkg) != stamp_theirs,
               {"returned": engine_ok, "theirs_dirty": _dirty(theirs_pkg),
                "theirs_written": _stamp(theirs_pkg) != stamp_theirs})

        if have_helper:
            _move(theirs, 600, 0)                       # someone else's edit
            before = vibeue.dirty_snapshot()
            _move(mine, 0, 100)
            folder_new = eas.spawn_actor_from_class(unreal.StaticMeshActor, unreal.Vector(0, 300, 0))
            folder_new.set_folder_path("SaveTest/Sub")
            _world().get_world_settings().set_editor_property("kill_z", -11111.0)
            dirty_ext = _externals(vibeue.dirty_delta(before)["dirtied"], level)
            folders = [p for p in dirty_ext if "/__ExternalObjects__/" in p]
            _check(results, "actor folder package dirtied under __ExternalObjects__", bool(folders), dirty_ext)
            _expect_refused(results, "map save that would sweep an undeclared dirty actor is refused",
                            lambda: save([level] + dirty_ext, roots=[base], before=before),
                            [level, theirs_pkg] + [p for p in dirty_ext if _file(p)], [level], theirs_pkg)
            stamp_theirs = _stamp(theirs_pkg)
            result = save(dirty_ext, roots=[base], before=before)
            _check(results, "external packages alone save; the other actor stays dirty and untouched",
                   result.get("ok") and sorted(result.get("saved", [])) == dirty_ext and _dirty(theirs_pkg)
                   and _stamp(theirs_pkg) == stamp_theirs and all(_file(p) for p in dirty_ext),
                   {"result": result, "theirs_dirty": _dirty(theirs_pkg)})
            results["expect"]["external"] = dirty_ext

            # --- Backstop: with the pre-write sweep check switched off, the post-save check still names the
            # unlisted package the engine wrote and fails the call.
            patched = vibeue._swept_by
            vibeue._swept_by = lambda *args: []
            _, error = _call(lambda: save([level], roots=[base], before=before))
            vibeue._swept_by = patched
            patched = None
            res = getattr(error, "result", {}) or {}
            _check(results, "backstop: also_saved names a package swept in by the engine",
                   type(error).__name__ == "PackageSaveFailed" and res.get("saved") == [level]
                   and res.get("also_saved") == [theirs_pkg] and not _dirty(theirs_pkg),
                   {"error": repr(error), "result": res})

            # --- The main path: map, its external actor and a new actor folder in one call, map saved last.
            before = vibeue.dirty_snapshot()
            _move(mine, 0, 200)
            folder_last = eas.spawn_actor_from_class(unreal.StaticMeshActor, unreal.Vector(0, 400, 0))
            folder_last.set_folder_path("SaveTest/Last")
            _world().get_world_settings().set_editor_property("kill_z", -54321.0)
            dirtied = vibeue.dirty_delta(before)["dirtied"]
            result, error = _call(lambda: save([level] + _externals(dirtied, level), roots=[base], before=before))
            saved = (result or {}).get("saved", [])
            _check(results, "map and its external packages in one call, map last",
                   error is None and sorted(saved) == sorted(dirtied) and saved[-1] == level
                   and not any(_dirty(p) for p in dirtied), {"result": result, "error": repr(error)})
            results["expect"]["external"] = sorted(set(results["expect"]["external"]) | set(_externals(dirtied,
                                                                                                    level)))
            results["expect"]["map"] = level
            results["expect"]["kill_z"] = -54321.0
        await asyncio.sleep(0)
    except Exception as exc:   # noqa: BLE001 - report, then clean up
        _check(results, "no exception", False, repr(exc))
    finally:
        if patched is not None:
            vibeue._swept_by = patched
        for p in read_only:
            if _file(p):
                _read_only(p, False)
    return results


def verify_reload(base, expect):
    """Run in a NEW --commandlet process after run(): the saved values and external packages are really on disk.
    It loads the map as an asset, which in a full editor would leave it resident."""
    results = {"passed": [], "failed": [], "details": {}}
    registry = unreal.AssetRegistryHelpers.get_asset_registry()
    for package, friction in expect.items():
        if not package.startswith("/"):
            continue
        asset = unreal.EditorAssetLibrary.load_asset(package)
        value = asset.get_editor_property("friction") if asset else None
        _check(results, "reload " + package.rsplit("/", 1)[-1], value is not None and abs(value - friction) < 1e-6,
               {"expected": friction, "actual": value})
    classes = {}
    for package in expect.get("external", []):
        assets = registry.get_assets_by_package_name(package, include_only_on_disk_assets=True)
        classes[package] = [str(x.asset_class_path.asset_name) for x in assets]
    _check(results, "registry has every saved external package", expect.get("external") and all(classes.values()),
           classes)
    _check(results, "registry finds ActorFolder packages",
           sum("ActorFolder" in v for v in classes.values()) >= 2, classes)
    if expect.get("map"):
        world = unreal.EditorAssetLibrary.load_asset(expect["map"])
        kill_z = world.get_world_settings().get_editor_property("kill_z") if world else None
        _check(results, "reload map kill_z", kill_z is not None and abs(kill_z - expect["kill_z"]) < 1e-3,
               {"expected": expect["kill_z"], "actual": kill_z})
    return results


def cleanup(base):
    """Delete what run() wrote for `base` (a /Game/VibeUETests/Save_<id> folder, nothing wider)."""
    if not re.fullmatch(r"/Game/VibeUETests/Save_[0-9a-f]{8}", base):
        raise ValueError("cleanup refuses %r: not a run() folder" % base)
    rest = base[len("/Game/"):]
    folders = [base, base + "_Sibling", "/Game/__ExternalActors__/" + rest, "/Game/__ExternalObjects__/" + rest]
    for folder in folders:
        path = _disk(folder)
        for dirpath, _, files in os.walk(path):
            for f in files:
                os.chmod(os.path.join(dirpath, f), stat.S_IREAD | stat.S_IWRITE)
        shutil.rmtree(path, ignore_errors=True)
    return not any(os.path.exists(_disk(f)) for f in folders)
