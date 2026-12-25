"""Regression check for Skills/pie-testing/SKILL.md ("--commandlet: no editor at all") and the
scripts/run_isolated_editor.py docstring: what a Python commandlet does not have that the editor has (UE 5.9).

  prepare(call_tool)  IN AN EDITOR: StaticMeshEditorSubsystem is there (control); creates a run-owned folder
                      /Game/VibeUETests/CommandletLimits_<ms>_<hex> with a World Partition level holding three
                      cube actors and a cube StaticMesh whose Nanite is switched on by writing nanite_settings
                      back with set_editor_property, and saves them.
  verify(folder)      IN A FRESH --commandlet (run by the runner as -run=pythonscript, which is not on the asset
                      registry's CommandletsUsingAR list, so the registry does no start-up search:
                      AssetRegistry.cpp:11166-11212):
        engine_subsystem_*  get_editor_subsystem(StaticMeshEditorSubsystem) is None; the mesh's own methods work.
        engine_registry_*   list_assets of saved project content and of a plugin's content before and after
                            AssetRegistry.scan_paths_synchronous (list_assets itself only waits for a search
                            already running: EditorAssetSubsystem.cpp:51-66). Measured: /Game content is listed,
                            the plugin's is not until the scan.
        engine_wp_*         after load_level of a World Partition map the spatially loaded fixture actors are
                            absent until explicitly loaded; get_actor_descs() + load_actors(guids) loads them.
        engine_nanite_*     the nanite_settings written with set_editor_property persisted.
  cleanup(folder)     IN A THIRD fresh process: removes only that folder and its external actor/object folders.

    import sys
    sys.path.insert(0, r"<VibeUE>/scripts/tests")
    import commandlet_limits_regression as t
    res = await t.prepare(call_tool)     # editor; res["folder"] names the run folder
    res = t.verify(folder)               # fresh --commandlet
    res = t.cleanup(folder)              # another fresh process

Each returns {"passed": [...], "failed": [...], "not_run": [...], "details": {...}}.
"""

import os
import re
import shutil
import time
import uuid

import unreal

ROOT = "/Game/VibeUETests"
FOLDER_RE = re.compile(r"/Game/VibeUETests/CommandletLimits_\d+_[0-9a-f]{8}")
LEVEL = "L_CommandletLimits"
LABELS = ["VibeUECmdCube0", "VibeUECmdCube1", "VibeUECmdCube2"]
PLUGIN_PATH = "/Niagara/DefaultAssets"   # content of an engine plugin a blank project enables by default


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


def _labels(world):
    return sorted(a.get_actor_label() for a in unreal.GameplayStatics.get_all_actors_of_class(
        world, unreal.StaticMeshActor) if a.get_actor_label() in LABELS)


async def prepare(call_tool=None):
    res = _new_results()
    _refuse_if_dirty()
    stamp = "CommandletLimits_%d_%s" % (int(time.time() * 1000), uuid.uuid4().hex[:8])
    folder = ROOT + "/" + stamp
    disk = os.path.join(unreal.Paths.project_content_dir(), "VibeUETests", stamp)
    if os.path.exists(disk) or unreal.EditorAssetLibrary.does_directory_exist(folder):
        raise RuntimeError("run folder already exists: " + folder)
    res["folder"] = folder
    _check(res, "control: the editor has StaticMeshEditorSubsystem", True,
           unreal.get_editor_subsystem(unreal.StaticMeshEditorSubsystem) is not None)
    les = unreal.get_editor_subsystem(unreal.LevelEditorSubsystem)
    eas = unreal.get_editor_subsystem(unreal.EditorActorSubsystem)
    if not _check(res, "fixture: World Partition level created", True, les.new_level(folder + "/" + LEVEL, True)):
        return res
    cube = unreal.EditorAssetLibrary.load_asset("/Engine/BasicShapes/Cube")
    for i, label in enumerate(LABELS):
        a = eas.spawn_actor_from_class(unreal.StaticMeshActor, unreal.Vector(30000 * i, 0, 0))
        a.static_mesh_component.set_static_mesh(cube)
        a.set_actor_label(label)
    mesh = unreal.EditorAssetLibrary.duplicate_asset("/Engine/BasicShapes/Cube", folder + "/SM_NaniteCube")
    ns = mesh.get_editor_property("nanite_settings")
    ns.set_editor_property("enabled", True)
    mesh.set_editor_property("nanite_settings", ns)
    _check(res, "fixture: nanite_settings.enabled reads True after set_editor_property", True,
           bool(mesh.get_editor_property("nanite_settings").get_editor_property("enabled")))
    _check(res, "fixture: level and actors saved", True,
           unreal.EditorLoadingAndSavingUtils.save_dirty_packages(True, True))
    _check(res, "fixture: mesh saved", True, unreal.EditorAssetLibrary.save_loaded_asset(mesh, False))
    return res


def verify(folder):
    res = _new_results()
    if not FOLDER_RE.fullmatch(folder):
        raise ValueError("not a run folder: " + folder)
    ar = unreal.AssetRegistryHelpers.get_asset_registry()
    eal = unreal.EditorAssetLibrary

    # Subsystem.
    cls = getattr(unreal, "StaticMeshEditorSubsystem", None)
    res["details"]["StaticMeshEditorSubsystem class registered"] = cls is not None
    _check(res, "engine_subsystem: no StaticMeshEditorSubsystem instance in a commandlet", True,
           cls is None or unreal.get_editor_subsystem(cls) is None)

    # Registry, before anything loads or scans the run folder.
    before = {"project": sorted(eal.list_assets(folder, True, False)),
              "plugin": len(eal.list_assets(PLUGIN_PATH, True, False)),
              "registry_project": len(ar.get_assets_by_path(folder, True))}
    ar.scan_paths_synchronous([folder, PLUGIN_PATH], True)
    after = {"project": sorted(eal.list_assets(folder, True, False)),
             "plugin": len(eal.list_assets(PLUGIN_PATH, True, False)),
             "registry_project": len(ar.get_assets_by_path(folder, True))}
    res["details"]["registry"] = {"before": before, "after": after}
    _check(res, "engine_registry: saved project (/Game) content is listed without a scan", True,
           folder + "/SM_NaniteCube.SM_NaniteCube" in before["project"])
    _check(res, "engine_registry: list_assets of plugin content is empty before a scan", 0, before["plugin"])
    _check(res, "engine_registry: after scan_paths_synchronous the project assets are listed", True,
           folder + "/SM_NaniteCube.SM_NaniteCube" in after["project"])
    _check(res, "engine_registry: after scan_paths_synchronous the plugin content is listed", True, after["plugin"] > 0)

    # The mesh: its own methods, and the Nanite setting that was written with set_editor_property.
    mesh = unreal.load_asset(folder + "/SM_NaniteCube")
    if _check(res, "fixture: mesh loads in the commandlet", True, mesh is not None):
        _check(res, "engine_subsystem: StaticMesh.get_num_lods() works without the subsystem", 1, mesh.get_num_lods())
        _check(res, "engine_nanite: nanite_settings written with set_editor_property persisted", True,
               bool(mesh.get_editor_property("nanite_settings").get_editor_property("enabled")))
    else:
        res["not_run"] += ["engine_subsystem: get_num_lods", "engine_nanite"]

    # World Partition actor loading.
    les = unreal.get_editor_subsystem(unreal.LevelEditorSubsystem)
    loaded = les.load_level(folder + "/" + LEVEL) if les is not None else False
    if not _check(res, "fixture: the World Partition level loads in the commandlet", True, bool(loaded)):
        res["not_run"] += ["engine_wp"]
        return res
    world = unreal.get_editor_subsystem(unreal.UnrealEditorSubsystem).get_editor_world()
    wpl = unreal.WorldPartitionBlueprintLibrary
    labels_before = _labels(world)
    descs = [d for d in wpl.get_actor_descs() if str(d.get_editor_property("label")) in LABELS]
    guids = [d.get_editor_property("guid") for d in descs]
    _check(res, "engine_wp: after load_level the spatially loaded fixture actors are absent until explicitly "
           "loaded", [], labels_before)
    _check(res, "engine_wp: get_actor_descs() lists all three", sorted(LABELS),
           sorted(str(d.get_editor_property("label")) for d in descs))
    wpl.load_actors(guids)
    _check(res, "engine_wp: load_actors(guids) loads them", sorted(LABELS), _labels(world))
    world = None
    return res


def cleanup(folder):
    """Remove the run folder in a SEPARATE fresh process (CommandletLimits_<ms>_<hex> only), with its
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
