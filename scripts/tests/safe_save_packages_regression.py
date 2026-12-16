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
import types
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


def _temp_level():
    """The package of a new blank level: a loaded, never-saved, non-empty /Temp package whatever the startup map is,
    or "" when the editor made no /Temp level (the fixture check then fails). The startup level is no fixture: it is
    a non-empty /Temp level only for the default startup map. Raises RuntimeError before replacing the open level
    when a map besides it is resident or the engine lists a dirty map outside /Temp, as vibeue.safe_new_level
    refuses. A safeguard against an accidental run in a live editor, not a guarantee: unsaved /Temp levels are
    discarded."""
    resident = [str(m) for m in unreal.PythonTools.get_resident_maps()]
    dirty = [str(p.get_name()) for p in unreal.EditorLoadingAndSavingUtils.get_dirty_map_packages()]
    dirty = [p for p in dirty if not p.startswith("/Temp/")]
    if resident or dirty:
        raise RuntimeError("refusing to replace the open level: resident maps %s, unsaved maps %s. Run this suite "
                           "in a disposable editor (scripts/run_isolated_editor.py)." % (resident, dirty))
    world = unreal.EditorLoadingAndSavingUtils.new_blank_map(False)
    name = world.get_outermost().get_name() if world else ""
    return name if name.startswith("/Temp/") else ""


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


def _expect_refused(results, name, call, untouched, refused, not_attempted, reason=None):
    """call() must raise PackageSaveRefused for exactly the `refused` names (each reason containing `reason`),
    list exactly `not_attempted` as not attempted, write nothing, and leave every path in `untouched` (files or
    absent files) exactly as it was."""
    before = _stamps(untouched)
    _, error = _call(call)
    res = getattr(error, "result", None) or {}
    got = res.get("refused", {})
    unchanged = _stamps(untouched) == before
    ok = (type(error).__name__ == "PackageSaveRefused" and set(got) == set(refused)
          and (reason is None or all(reason in v for v in got.values()))
          and res.get("not_attempted") == list(not_attempted) and not res.get("ok")
          and not any(res.get(k) for k in ("saved", "deleted", "unchanged", "failed", "also_saved")) and unchanged)
    _check(results, name, ok, {"error": repr(error), "result": res, "files_unchanged": unchanged})
    return res


def _info(package):
    return unreal.PythonTools.get_package_save_info(package)


_INFO_FIELDS = ("package_name", "loaded", "dirty", "fully_loaded", "newly_created", "empty", "is_map", "filename",
                "file_exists", "owner_package", "external_packages", "dirty_external_packages", "map_data_packages")


def _fake_infos(overrides):
    """A stand-in for vibeue._package_save_info: the engine's answer, with fields replaced per package
    ({package: {field: value}}), to put the helper in states a blank project cannot reach (map build data, a
    never-saved level, chains of dependencies). Returns (real, fake)."""
    real = vibeue._package_save_info

    def fake(name):
        i = real(name)
        changes = {k.lower(): v for k, v in overrides.items()}.get(str(i.package_name).lower())   # live
        if not changes:
            return i
        out = types.SimpleNamespace(**{k: getattr(i, k) for k in _INFO_FIELDS})
        for k, v in changes.items():
            setattr(out, k, v)
        return out
    return real, fake


def _on_later_calls(package, change):
    """A stand-in for vibeue._package_save_info that answers truthfully for `package` the first time (the
    request's validation) and then returns change(info) (the re-read just before its save). Returns (real, fake)."""
    real, calls = vibeue._package_save_info, {"n": 0}

    def fake(name):
        i = real(name)
        if str(i.package_name).lower() != package.lower():
            return i
        calls["n"] += 1
        return i if calls["n"] == 1 else change(types.SimpleNamespace(**{k: getattr(i, k) for k in _INFO_FIELDS}))
    return real, fake


def _not_fully_loaded(i):
    i.fully_loaded = False
    return i


def _raise(_info):
    raise RuntimeError("injected engine error")


def _with_writes(*packages):
    def change(i):
        i.dirty_external_packages = list(packages)
        return i
    return change


async def run():
    results = {"passed": [], "failed": [], "details": {}, "base": None, "expect": {}}
    base = "%s/Save_%s" % (ROOT, uuid.uuid4().hex[:8])
    results["base"] = base
    data, sibling, maps = base + "/Data", base + "_Sibling/Data", base + "/Maps"
    read_only = []
    patched = None
    have_helper = hasattr(vibeue, "safe_save_packages") and hasattr(unreal.PythonTools, "get_package_save_info")
    _check(results, "vibeue.safe_save_packages and PythonTools.get_package_save_info exist", have_helper)
    try:
        vibeue.require_no_pie("safe_save_packages regression")
        await asyncio.sleep(0)
        temp_level = _temp_level() if have_helper else None
        if have_helper:
            cb = "/Feature/__ExternalActors__/ContentBundle/0A1B/Maps/L/0/AB/XYZ"   # mount stripped by the engine
            for name, got, want in (
                    ("root covers its folder, not a sibling prefix", vibeue._under_root("/Game/ToolKit/A",
                                                                                         "/Game/Tool"), False),
                    ("root does not cover itself", vibeue._under_root("/Game/Tool", "/Game/Tool"), False),
                    ("ASCII-only case folding", vibeue._under_root("/Game/Stra\u00dfe/A", "/Game/Strasse"), False),
                    ("case-insensitive", vibeue._under_root("/game/tool/A", "/Game/Tool"), True),
                    ("external actor in scope through its path", vibeue._in_scope(
                        "/Game/__ExternalActors__/Maps/L/0/AB/XYZ", "", ["/Game/Maps"]), True),
                    ("another mount's actor is not in scope through its level",
                     vibeue._in_scope(cb, "/Game/Maps/L", ["/Game/Maps"]), False),
                    ("another mount's actor needs a root on that mount",
                     vibeue._in_scope(cb, "/Game/Maps/L", ["/Feature/ContentBundle"]), True),
                    ("same-mount Data Layer actor in scope through its level", vibeue._in_scope(
                        "/Game/__ExternalActors__/EDL/0A1B/Game/Maps/L/0/AB/XYZ", "/Game/Maps/L", ["/Game/Maps"]),
                     True),
                    ("same-mount actor of a level outside the roots", vibeue._in_scope(
                        "/Game/__ExternalActors__/EDL/0A1B/Game/Other/L/0/AB/XYZ", "/Game/Other/L", ["/Game/Maps"]),
                     False)):
                _check(results, "scope rule: " + name, got is want, got)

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
            _expect_refused(results, "pre-dirty package refused, nothing written",
                            lambda: save([a, other], roots=[base], before=before), [a, other], [other], [a],
                            "already dirty")
            _expect_refused(results, "sibling-prefix root refused, nothing written",
                            lambda: save([a, out_of_root], roots=[base], before=before), [a, out_of_root],
                            [out_of_root], [a], "outside roots")
            _expect_refused(results, "unknown package refused", lambda: save([data + "/PM_Missing"], roots=[base],
                                                                             before=before), [a],
                            [data + "/PM_Missing"], [], "not loaded")
            malformed = ["None", maps + "/L_Nope.L_Nope:PersistentLevel.A",       # unloaded package
                         a + ".Missing:" + "X" * 600 + "." + "Y" * 600,              # suffix past NAME_SIZE
                         a + "\x00oops", a + "..oops",                              # NUL, empty name
                         "/Game/" + "\U0001F600" * 600, "/Game/\ud800"]              # UTF-16 length, lone surrogate
            _expect_refused(results, "malformed names and unresolved subobject paths refused, nothing loaded",
                            lambda: save(malformed + [a], roots=[base], before=before), [a], malformed, [a])
            dotted = _info(a + "." + a.rsplit("/", 1)[-1])
            _check(results, "save info: invalid names answer not loaded, and nothing is loaded or created",
                   not _info("None").loaded and not dotted.loaded and unreal.find_package(maps + "/L_Nope") is None,
                   {"dotted_loaded": dotted.loaded})
            temp_info = _info(temp_level)
            _check(results, "fixture: a never-saved level is a loaded, non-empty /Temp package",
                   temp_level.startswith("/Temp/") and unreal.find_package(temp_level) is not None
                   and temp_info.loaded and temp_info.fully_loaded and bool(str(temp_info.filename))
                   and not temp_info.empty and not temp_info.file_exists,
                   {"package": temp_level, "loaded": temp_info.loaded, "fully_loaded": temp_info.fully_loaded,
                    "has_filename": bool(str(temp_info.filename)), "empty": temp_info.empty,
                    "file_exists": temp_info.file_exists})
            _expect_refused(results, "loaded /Temp package refused as outside roots",
                            lambda: save([temp_level, a], roots=[base], before=before), [a], [temp_level], [a],
                            "outside roots")
            for name, packages, kwargs, kind in (
                    ("before=None", [a], {"roots": [base], "before": None}, TypeError),
                    ("before is a dirty_delta dict", [a], {"roots": [base], "before": vibeue.dirty_delta(before)},
                     TypeError),
                    ("before holds a non-name", [a], {"roots": [base], "before": {"PM_A"}}, ValueError),
                    ("roots is a string", [a], {"roots": base, "before": before}, ValueError),
                    ("empty roots", [a], {"roots": [], "before": before}, ValueError),
                    ("whole-mount root", [a], {"roots": ["/Game"], "before": before}, ValueError),
                    ("/Temp root", [a], {"roots": ["/Temp/Stuff"], "before": before}, ValueError),
                    ("external-folder root", [a], {"roots": ["/Game/__ExternalActors__/X"], "before": before},
                     ValueError),
                    ("packages is a dirty_delta dict", vibeue.dirty_delta(before), {"roots": [base], "before": before},
                     TypeError),
                    ("empty packages", [], {"roots": [base], "before": before}, ValueError)):
                _, error = _call(lambda: save(packages, **kwargs))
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

            # --- Other input forms: one string, a loaded object, duplicates in any spelling, several roots.
            before = vibeue.dirty_snapshot()
            _set_friction(a, 0.45)
            result, error = _call(lambda: save([a, a.lower(), unreal.EditorAssetLibrary.load_asset(a)],
                                               roots=[base + "_Sibling", base], before=before))
            _check(results, "object, duplicates and several roots: saved once", error is None
                   and result.get("saved") == [a] and not _dirty(a), {"result": result, "error": repr(error)})
            result, error = _call(lambda: save(b, roots=[base], before=before))
            _check(results, "one string, clean: unchanged", error is None and result.get("unchanged") == [b],
                   {"result": result, "error": repr(error)})
            results["expect"][a] = 0.45

            # --- A package created in this session and never saved.
            before = vibeue.dirty_snapshot()
            fresh = _new_physical_material(data, "PM_F", 0.18)
            _check(results, "engine: a new package reports newly_created", _info(fresh).newly_created
                   and not _info(fresh).file_exists)
            result, error = _call(lambda: save([fresh], roots=[base], before=before))
            _check(results, "never-saved package: saved and on disk", error is None
                   and result.get("saved") == [fresh] and _file(fresh) is not None,
                   {"result": result, "error": repr(error)})
            results["expect"][fresh] = 0.18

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

            # --- Plans the engine could produce (through the vibeue._package_save_info seam).
            before = vibeue.dirty_snapshot()
            _set_friction(b, 0.71)
            _set_friction(c, 0.72)
            patched, vibeue._package_save_info = _fake_infos({b: {"dirty_external_packages": [c]},
                                                              c: {"dirty_external_packages": [b]}})
            _expect_refused(results, "dependency cycle refused", lambda: save([b, c], roots=[base], before=before),
                            [b, c], [b, c], [], "cycle")
            vibeue._package_save_info = patched
            patched, vibeue._package_save_info = _fake_infos({b: {"dirty_external_packages": [d]},
                                                              d: {"dirty_external_packages": [other]}})
            _expect_refused(results, "a dependency's own unlisted write refuses the request",
                            lambda: save([b, d], roots=[base], before=before), [b, d, other], [d], [b], "did not list")
            vibeue._package_save_info = patched
            patched, vibeue._package_save_info = _fake_infos({b: {"fully_loaded": False}})
            _expect_refused(results, "partly loaded package refused", lambda: save([b], roots=[base], before=before),
                            [b], [b], [], "partly loaded")
            vibeue._package_save_info = patched
            # The write set is read again just before each save: a change stops the run before that save.
            stamp_b, stamp_c = _stamp(b), _stamp(c)
            patched, vibeue._package_save_info = _on_later_calls(c, _with_writes(other))
            _, error = _call(lambda: save([b, c], roots=[base], before=before))
            vibeue._package_save_info = patched
            res = getattr(error, "result", {}) or {}
            _check(results, "write set that changes before the save stops the run there",
                   type(error).__name__ == "PackageSaveFailed" and res.get("saved") == [b]
                   and res.get("failed") == [c] and "would now also write" in res.get("errors", {}).get(c, "")
                   and _stamp(b) != stamp_b and _stamp(c) == stamp_c and _dirty(c), res)
            # An engine call that raises mid-run still gives the per-package result.
            _set_friction(b, 0.73)
            patched, vibeue._package_save_info = _on_later_calls(b, _raise)
            _, error = _call(lambda: save([b, c], roots=[base], before=before))
            vibeue._package_save_info = patched
            patched = None
            res = getattr(error, "result", {}) or {}
            _check(results, "engine error mid-run: PackageSaveFailed with the result",
                   type(error).__name__ == "PackageSaveFailed" and res.get("failed") == [b]
                   and "injected" in res.get("errors", {}).get(b, "") and res.get("not_attempted") == [c]
                   and _dirty(b) and _dirty(c), res)
            _save_now([b, c])
            # Just before its save, a package is partly loaded, or its save would write a listed package that was
            # not part of the validated plan (clean C, never checked): the run stops before writing it.
            _set_friction(b, 0.74)
            for label, change, reason in (("partly loaded", _not_fully_loaded, "partly loaded"),
                                          ("new dependency on a listed clean package", _with_writes(c),
                                           "outside the validated plan")):
                stamp_b, stamp_c = _stamp(b), _stamp(c)
                patched, vibeue._package_save_info = _on_later_calls(b, change)
                _, error = _call(lambda: save([b, c], roots=[base], before=before))
                vibeue._package_save_info = patched
                patched = None
                res = getattr(error, "result", {}) or {}
                _check(results, "re-read before save: " + label + " stops the run",
                       type(error).__name__ == "PackageSaveFailed" and res.get("failed") == [b]
                       and reason in res.get("errors", {}).get(b, "") and res.get("not_attempted") == [c]
                       and _stamp(b) == stamp_b and _stamp(c) == stamp_c and _dirty(b), res)
            _save_now([b])
            results["expect"][b], results["expect"][c] = 0.74, 0.72

        # --- World Partition: external actor and actor folder packages.
        level = maps + "/L_Save"
        vibeue.safe_new_level(level, partitioned=True)
        eas = unreal.get_editor_subsystem(unreal.EditorActorSubsystem)
        mine = eas.spawn_actor_from_class(unreal.StaticMeshActor, unreal.Vector(0, 0, 0))
        theirs = eas.spawn_actor_from_class(unreal.StaticMeshActor, unreal.Vector(500, 0, 0))
        mine.set_folder_path("SaveTest")
        mine_pkg, theirs_pkg = _actor_package(mine), _actor_package(theirs)
        _check(results, "actors are external packages", "/__ExternalActors__/" in mine_pkg, mine_pkg)
        if have_helper:
            level_info, mine_info = _info(level), _info(mine_pkg)
            _check(results, "engine: save info lists the level's external packages and the actor's owner",
                   level_info.is_map and {mine_pkg, theirs_pkg} <= set(level_info.external_packages)
                   and str(mine_info.owner_package) == level and not mine_info.is_map,
                   {"level_externals": list(level_info.external_packages), "owner": str(mine_info.owner_package)})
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
                            [level, theirs_pkg] + dirty_ext, [level], dirty_ext, theirs_pkg)
            stamp_theirs = _stamp(theirs_pkg)
            result = save(dirty_ext, roots=[base], before=before)
            _check(results, "external packages alone save; the other actor stays dirty and untouched",
                   result.get("ok") and sorted(result.get("saved", [])) == dirty_ext and _dirty(theirs_pkg)
                   and _stamp(theirs_pkg) == stamp_theirs and all(_file(p) for p in dirty_ext),
                   {"result": result, "theirs_dirty": _dirty(theirs_pkg)})
            results["expect"]["external"] = dirty_ext

            # --- Backstop: with the engine's external packages hidden from the pre-write check, the check after
            # each save names the unlisted package the engine wrote and stops before the next listed package.
            later = _new_physical_material(data, "PM_G", 0.19)
            patched, vibeue._package_save_info = _fake_infos(
                {level: {"external_packages": [], "dirty_external_packages": []}})
            _, error = _call(lambda: save([level, later], roots=[base], before=before))
            vibeue._package_save_info = patched
            patched = None
            res = getattr(error, "result", {}) or {}
            _check(results, "backstop: also_saved names the swept actor and stops the run",
                   type(error).__name__ == "PackageSaveFailed" and res.get("saved") == [level]
                   and res.get("also_saved") == [theirs_pkg] and res.get("not_attempted") == [later]
                   and not _dirty(theirs_pkg) and _dirty(later) and _file(later) is None,
                   {"error": repr(error), "result": res})

            # --- Map build data (faked: a blank project has no lighting build). The level's save would rewrite
            # PM_B as its build data, so an unlisted PM_B refuses the save.
            fakes = {level: {"map_data_packages": [b]}}
            patched, vibeue._package_save_info = _fake_infos(fakes)
            before = vibeue.dirty_snapshot()
            _world().get_world_settings().set_editor_property("kill_z", -22222.0)
            _expect_refused(results, "unlisted (clean) map build data refuses the map save",
                            lambda: save([level], roots=[base], before=before), [level, b], [level], [],
                            "map build data")
            # Listed but read-only: it is saved first, on its own, and its failure stops the run before the map.
            _read_only(b, True)
            read_only.append(b)
            stamp_level, stamp_b = _stamp(level), _stamp(b)
            _, error = _call(lambda: save([level, b], roots=[base], before=before))
            res = getattr(error, "result", {}) or {}
            _check(results, "listed build data fails first: map not attempted, nothing written",
                   type(error).__name__ == "PackageSaveFailed" and res.get("failed") == [b]
                   and res.get("not_attempted") == [level] and _dirty(level) and _stamp(level) == stamp_level
                   and _stamp(b) == stamp_b, res)
            _read_only(b, False)
            read_only.remove(b)
            # Two dependencies of one save keep the order they were listed in (not alphabetical).
            fakes[level] = {"map_data_packages": [b, c]}
            result, error = _call(lambda: save([level, c, b], roots=[base], before=before))
            _check(results, "sibling dependencies saved in the order listed, before the map",
                   error is None and result.get("saved") == [c, b, level], {"result": result, "error": repr(error)})
            _world().get_world_settings().set_editor_property("kill_z", -22223.0)
            fakes[level] = {"map_data_packages": [b]}
            stamp_b = _stamp(b)
            # A chain: the level writes PM_B, PM_B's save writes PM_C. Clean PM_B and PM_C are saved, deepest first.
            fakes[b] = {"dirty_external_packages": [c]}
            stamp_c = _stamp(c)
            result, error = _call(lambda: save([level, b, c], roots=[base], before=before))
            _check(results, "dependency chain saved deepest first, clean dependencies written",
                   error is None and result.get("saved") == [c, b, level] and _stamp(c) != stamp_c
                   and _stamp(b) != stamp_b and not _dirty(level), {"result": result, "error": repr(error)})
            # A never-saved level writes ALL its external packages, clean ones included.
            vibeue._package_save_info = patched
            patched, vibeue._package_save_info = _fake_infos({level: {"newly_created": True}})
            before = vibeue.dirty_snapshot()
            _world().get_world_settings().set_editor_property("kill_z", -33333.0)
            _expect_refused(results, "never-saved level with clean external packages is refused",
                            lambda: save([level], roots=[base], before=before), [level, mine_pkg], [level], [],
                            "never-saved")
            vibeue._package_save_info = patched
            patched = None
            _save_now([level])

            # --- The main path: map, its external actor and a new actor folder in one call, map saved last.
            before = vibeue.dirty_snapshot()
            _move(mine, 0, 200)
            folder_last = eas.spawn_actor_from_class(unreal.StaticMeshActor, unreal.Vector(0, 400, 0))
            folder_last.set_folder_path("SaveTest/Last")
            _world().get_world_settings().set_editor_property("kill_z", -54321.0)
            dirtied = vibeue.dirty_delta(before)["dirtied"]
            folder_pkgs = [p for p in _externals(dirtied, level) if "/__ExternalObjects__/" in p]
            request = [level, mine, folder_last.get_path_name()] + folder_pkgs    # objects and an actor's path
            result, error = _call(lambda: save(request, roots=[base], before=before))
            saved = (result or {}).get("saved", [])
            expected = {level, mine_pkg, _actor_package(folder_last)} | set(folder_pkgs)
            _check(results, "map, actors (as object and path) and folder in one call, map last",
                   error is None and set(saved) == expected == set(dirtied) and bool(folder_pkgs)
                   and saved[-1] == level and not any(_dirty(p) for p in dirtied),
                   {"result": result, "error": repr(error), "dirtied": dirtied})
            results["expect"]["external"] = sorted(set(results["expect"]["external"]) | set(_externals(dirtied,
                                                                                                    level)))
            results["expect"]["actors"] = sorted({mine_pkg, _actor_package(folder_last)})
            results["expect"]["map"] = level
            results["expect"]["kill_z"] = -54321.0

            # --- A deleted actor: its now-empty package is saved by deleting its file.
            before = vibeue.dirty_snapshot()
            doomed = _actor_package(folder_new)
            had_file = _file(doomed) is not None
            eas.destroy_actor(folder_new)
            info = _info(doomed)
            result, error = _call(lambda: save([doomed], roots=[base], before=before))
            _check(results, "deleted actor: still owned by its level, reported deleted, file gone",
                   had_file and info.empty and str(info.owner_package) == level and error is None
                   and result.get("deleted") == [doomed] and _file(doomed) is None,
                   {"result": result, "error": repr(error), "empty": info.empty, "owner": str(info.owner_package)})
            results["expect"]["external"] = [p for p in results["expect"]["external"] if p != doomed]
            results["expect"]["deleted"] = [doomed]

            # --- A deleted actor whose file is already gone: nothing to delete, refused.
            gone = eas.spawn_actor_from_class(unreal.StaticMeshActor, unreal.Vector(0, 500, 0))
            gone_pkg = _actor_package(gone)
            _save_now([level, gone_pkg])
            before = vibeue.dirty_snapshot()
            eas.destroy_actor(gone)
            os.remove(_file(gone_pkg))
            _expect_refused(results, "deleted actor with its file already gone is refused",
                            lambda: save([gone_pkg], roots=[base], before=before), [gone_pkg], [gone_pkg], [],
                            "no file on disk")
        await asyncio.sleep(0)
    except Exception as exc:   # noqa: BLE001 - report, then clean up
        _check(results, "no exception", False, repr(exc))
    finally:
        if patched is not None:
            vibeue._package_save_info = patched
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
    actors = {p: [str(x.asset_class_path.asset_name) for x in
                  registry.get_assets_by_package_name(p, include_only_on_disk_assets=True)]
              for p in expect.get("actors", [])}
    _check(results, "registry has the spawned actors", bool(actors)
           and all(v == ["StaticMeshActor"] for v in actors.values()), actors)
    gone = {p: len(registry.get_assets_by_package_name(p, include_only_on_disk_assets=True))
            for p in expect.get("deleted", [])}
    _check(results, "deleted actor is not in the registry", bool(gone) and not any(gone.values()), gone)
    if expect.get("map"):
        world = unreal.EditorAssetLibrary.load_asset(expect["map"])
        kill_z = world.get_world_settings().get_editor_property("kill_z") if world else None
        _check(results, "reload map kill_z", kill_z is not None and abs(kill_z - expect["kill_z"]) < 1e-3,
               {"expected": expect["kill_z"], "actual": kill_z})
    return results


def _release(folders):
    """Unload the packages under `folders` that are still in memory. On Windows a loaded package keeps its file
    open, so a file that verify_reload() loaded cannot be deleted in the same process until it is unloaded."""
    content = unreal.Paths.convert_relative_path_to_full(unreal.Paths.project_content_dir())
    loaded = {}
    for folder in folders:
        for dirpath, _, files in os.walk(_disk(folder)):
            for f in files:
                stem, ext = os.path.splitext(os.path.relpath(os.path.join(dirpath, f), content))
                name = "/Game/" + stem.replace(os.sep, "/")
                package = unreal.find_package(name) if ext.lower() in (".uasset", ".umap") else None
                if package is not None:
                    loaded[name.lower()] = package
    if loaded:
        unreal.EditorLoadingAndSavingUtils.unload_packages(list(loaded.values()))


def cleanup(base):
    """Delete what run() wrote for `base` (a /Game/VibeUETests/Save_<id> folder, nothing wider). Unloads the packages
    it finds loaded under those folders first, so it also works right after verify_reload() in the same process.
    The engine's unload clears the editor selection and the undo history, and skips a dirty package (which may then
    keep its file open, so cleanup() can return False)."""
    if not re.fullmatch(r"/Game/VibeUETests/Save_[0-9a-f]{8}", base):
        raise ValueError("cleanup refuses %r: not a run() folder" % base)
    rest = base[len("/Game/"):]
    folders = [base, base + "_Sibling", "/Game/__ExternalActors__/" + rest, "/Game/__ExternalObjects__/" + rest]
    _release(folders)
    for folder in folders:
        path = _disk(folder)
        for dirpath, _, files in os.walk(path):
            for f in files:
                os.chmod(os.path.join(dirpath, f), stat.S_IREAD | stat.S_IWRITE)
        shutil.rmtree(path, ignore_errors=True)
    for parent in ["/Game/VibeUETests", "/Game/__ExternalActors__/VibeUETests", "/Game/__ExternalObjects__/VibeUETests",
                   "/Game/__ExternalActors__", "/Game/__ExternalObjects__"]:
        try:
            os.rmdir(_disk(parent))   # only when empty: other runs' folders stay
        except OSError:
            pass
    return not any(os.path.exists(_disk(f)) for f in folders)
