"""Regression checks for AssetDiscoveryService.move_assets_clean / check_moved_asset (ULTHRAX AB#273).

AssetTools.rename_assets returns True while leaving a move half done (a redirector at the old path when a referencer
cannot be re-saved, a twin copy when a live object held the asset). move_assets_clean must fix up the redirectors it
caused and report every pair from what is really on disk, in the registry and in memory.

Run from an execute_python script (top-level await) in a DISPOSABLE editor session; PIE must be stopped. It writes
under /Game/VibeUETests/Move_<id> (deleted at the end) and loads no level:

    import sys
    sys.path.insert(0, r"<VibeUE>/scripts/tests")
    import move_assets_clean_regression as t
    await t.run(call_tool)

Returns {"passed": [...], "failed": [...], "details": {...}}.
"""

import asyncio
import os
import shutil
import stat
import uuid

import unreal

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
    return _disk(package) + ".uasset"


def _registry():
    return unreal.AssetRegistryHelpers.get_asset_registry()


def _redirector_count(base):
    assets = _registry().get_assets_by_path(base, recursive=True)
    return len([a for a in assets if str(a.asset_class_path.asset_name) == "ObjectRedirector"])


def _classes_at(package):
    return [str(a.asset_class_path.asset_name) for a in _registry().get_assets_by_package_name(package)]


def _make_pair(folder, mat_name, mi_folder, mi_name):
    tools = unreal.AssetToolsHelpers.get_asset_tools()
    mat = tools.create_asset(mat_name, folder, unreal.Material, unreal.MaterialFactoryNew())
    mi = tools.create_asset(mi_name, mi_folder, unreal.MaterialInstanceConstant,
                            unreal.MaterialInstanceConstantFactoryNew())
    unreal.MaterialEditingLibrary.set_material_instance_parent(mi, mat)
    unreal.EditorAssetLibrary.save_loaded_asset(mat, False)
    unreal.EditorAssetLibrary.save_loaded_asset(mi, False)
    return folder + "/" + mat_name, mi_folder + "/" + mi_name


def _make_map_pair(folder, mat_name, map_folder, map_name):
    """A data layer asset and a SAVED, UNLOADED map whose World Settings hold it (Base Navmesh Data Layers)."""
    tools = unreal.AssetToolsHelpers.get_asset_tools()
    layer = tools.create_asset(mat_name, folder, unreal.DataLayerAsset, unreal.DataLayerFactory())
    unreal.EditorAssetLibrary.save_loaded_asset(layer, False)
    world = tools.create_asset(map_name, map_folder, unreal.World, unreal.WorldFactory())
    world.get_world_settings().set_editor_property("base_navmesh_data_layers", [layer])
    layer = None
    unreal.EditorAssetLibrary.save_loaded_asset(world, False)
    package = map_folder + "/" + map_name
    world = None
    unreal.EditorLoadingAndSavingUtils.unload_packages([unreal.find_package(package)])
    unreal.SystemLibrary.collect_garbage()
    return folder + "/" + mat_name, package


def _map_reference(map_package):
    """The object path the map's World Settings hold, read from the registry's dependencies (the map stays unloaded)."""
    deps = _registry().get_dependencies(map_package, unreal.AssetRegistryDependencyOptions()) or []
    for dep in deps:
        name = str(dep)
        if "/VibeUETests/" in name:
            return name + "." + name.rsplit("/", 1)[1]
    return None


def _parent_path(mi_package):
    name = mi_package.rsplit("/", 1)[1]
    mi = unreal.load_object(None, "%s.%s" % (mi_package, name))
    parent = mi.get_editor_property("parent") if mi else None
    return parent.get_outermost().get_name() if parent else None


def _entry(e):
    return {"source": e.source, "destination": e.destination, "status": e.status, "class": e.destination_class,
            "file": e.source_file_on_disk, "classes": list(e.source_classes),
            "referencers": list(e.redirector_referencers), "dirty_cleared": e.source_dirty_flag_cleared,
            "message": e.message}


async def run(call_tool):
    results = {"passed": [], "failed": [], "details": {}}
    svc = unreal.AssetDiscoveryService
    base = "%s/Move_%s" % (ROOT, uuid.uuid4().hex[:8])
    src, ref, dst = base + "/Src", base + "/Ref", base + "/Dst"
    read_only = None
    try:
        await asyncio.sleep(0)   # no open undo transaction from here on
        m_a, mi_a = _make_pair(src, "M_A", ref, "MI_A")
        m_b, _ = _make_pair(src, "M_B", ref, "MI_B")

        # --- Refusals: nothing moves.
        r = svc.move_assets_clean([m_a], [])
        _check(results, "length mismatch refused", not r.success and r.error_code == "INVALID_ARGUMENTS",
               r.error_message)
        r = svc.move_assets_clean([m_a, m_b], [mi_a, dst + "/M_B"])
        statuses = [e.status for e in r.entries]
        _check(results, "taken destination refuses the whole call",
               not r.success and r.error_code == "REFUSED" and statuses == ["refused", "not_attempted"]
               and unreal.EditorAssetLibrary.does_asset_exist(m_a) and unreal.EditorAssetLibrary.does_asset_exist(m_b),
               [_entry(e) for e in r.entries])
        r = svc.move_assets_clean([src + "/M_Missing"], [dst + "/M_Missing"])
        _check(results, "missing source refused", r.error_code == "REFUSED" and r.entries[0].status == "refused",
               r.entries[0].message)
        r = svc.move_assets_clean([m_a, m_b], [dst + "/M_X", dst + "/M_X"])
        _check(results, "two pairs to one destination refused", r.error_code == "REFUSED", [e.message for e in r.entries])
        with unreal.ScopedEditorTransaction("AB273 transaction check"):
            r = svc.move_assets_clean([m_a], [dst + "/M_A_Moved"])
        _check(results, "open transaction refused", r.error_code == "TRANSACTION_OPEN", r.error_message)
        _check(results, "refusals moved nothing", unreal.EditorAssetLibrary.does_asset_exist(m_a)
               and not unreal.EditorAssetLibrary.does_asset_exist(dst + "/M_A_Moved"))

        # --- A clean move with a referencer, and a folder destination that keeps the name.
        r = svc.move_assets_clean([m_a + ".M_A", m_b], [dst + "/M_A_Moved", dst + "/"])
        details = [_entry(e) for e in r.entries]
        _check(results, "clean move reports moved", r.success and [e.status for e in r.entries] == ["moved", "moved"],
               details)
        _check(results, "folder destination keeps the name", r.entries[1].destination == dst + "/M_B", details)
        _check(results, "referencer points at the new path", _parent_path(mi_a) == dst + "/M_A_Moved", _parent_path(mi_a))
        _check(results, "old files gone", not os.path.exists(_file(m_a)) and not os.path.exists(_file(m_b)))
        _check(results, "old registry entries gone", _classes_at(m_a) == [] and _classes_at(m_b) == [],
               {"a": _classes_at(m_a), "b": _classes_at(m_b)})
        _check(results, "no redirector in the test folder", _redirector_count(base) == 0, _redirector_count(base))
        _check(results, "resident maps reported empty", list(r.resident_maps) == [], list(r.resident_maps))

        # --- A map referencer: the rename does not load maps, so it leaves a redirector; the call must fix it up,
        # re-save the map with the new path and leave no map resident.
        m_d, l_d = _make_map_pair(src, "DL_D", ref, "L_D")
        r = svc.move_assets_clean([m_d], [dst + "/DL_D"])
        e = r.entries[0]
        _check(results, "map referencer: redirector fixed up, entry moved",
               r.success and e.status == "moved" and r.redirectors_fixed_up >= 1, dict(_entry(e), fixed=r.redirectors_fixed_up))
        _check(results, "map re-saved with the new path", _map_reference(l_d) == dst + "/DL_D.DL_D", _map_reference(l_d))
        _check(results, "map fix-up left no map resident", list(r.resident_maps) == []
               and list(unreal.PythonTools.get_resident_maps()) == [], list(r.resident_maps))
        _check(results, "map case: no redirector in the test folder", _redirector_count(base) == 0, _redirector_count(base))

        # --- A READ-ONLY map referencer: the engine returns True and the redirector cannot be fixed up; the call
        # must say redirector_left and name the map instead of reporting success.
        m_e, l_e = _make_map_pair(src, "DL_E", ref, "L_E")
        read_only = _disk(l_e) + ".umap"
        os.chmod(read_only, stat.S_IREAD)
        r = svc.move_assets_clean([m_e], [dst + "/DL_E"])
        e = r.entries[0]
        _check(results, "read-only map: engine True, entry redirector_left",
               r.engine_rename_returned and not r.success and e.status == "redirector_left" and r.redirectors_left == 1,
               _entry(e))
        _check(results, "redirector_left names the map", l_e in list(e.redirector_referencers),
               list(e.redirector_referencers))
        _check(results, "registry shows the redirector", _redirector_count(base) == 1, _redirector_count(base))
        _check(results, "read-only map case left no map resident", list(r.resident_maps) == [], list(r.resident_maps))
        os.chmod(read_only, stat.S_IWRITE | stat.S_IREAD)
        read_only = None
        await call_tool("EditorToolset.AssetToolset.FixUpRedirectors", path=m_e, bDeleteRedirectors=True)
        await asyncio.sleep(0)
        e = svc.check_moved_asset(m_e, dst + "/DL_E")
        _check(results, "after a writable fix-up check_moved_asset says moved", e.status == "moved", _entry(e))
        _check(results, "after the fix-up the redirector count is 0", _redirector_count(base) == 0,
               _redirector_count(base))
        unreal.EditorLoadingAndSavingUtils.unload_packages([p for p in [unreal.find_package(l_e)] if p])
        _check(results, "no map resident after the manual fix-up", list(unreal.PythonTools.get_resident_maps()) == [],
               list(unreal.PythonTools.get_resident_maps()))
        # --- A twin: a file left at the old path that the registry did not know about.
        shutil.copyfile(_file(dst + "/M_A_Moved"), _file(m_a))
        e = svc.check_moved_asset(m_a, dst + "/M_A_Moved")
        _check(results, "stray old file reported as twin_left", e.status == "twin_left" and e.source_file_on_disk,
               _entry(e))
        os.remove(_file(m_a))
        _registry().scan_files_synchronous([_file(m_a)], True)
        e = svc.check_moved_asset(m_a, dst + "/M_A_Moved")
        _check(results, "twin file removed: moved again", e.status == "moved", _entry(e))

        e = svc.check_moved_asset(src + "/M_Never", dst + "/M_Never")
        _check(results, "check of a move that never happened says failed", e.status == "failed", _entry(e))
    except Exception as exc:   # noqa: BLE001 - report, then clean up
        _check(results, "no exception", False, repr(exc))
    finally:
        if read_only and os.path.exists(read_only):
            os.chmod(read_only, stat.S_IWRITE | stat.S_IREAD)
        await asyncio.sleep(0)
        for asset in _registry().get_assets_by_path(base, recursive=True):
            unreal.AssetDiscoveryService.delete_asset_unattended(str(asset.package_name), True)
            await asyncio.sleep(0)
        shutil.rmtree(_disk(base), ignore_errors=True)
        _check(results, "cleanup removed the test folder", not os.path.exists(_disk(base))
               and len(_registry().get_assets_by_path(base, recursive=True)) == 0)
    return results
