"""Regression check for Skills/landscape-materials/SKILL.md: component.set_material does not rebuild a landscape.

A landscape draws generated material instances, not its LandscapeMaterial. ULandscapeComponent::SetMaterial only
writes the owning proxy's LandscapeMaterial (LandscapeEdit.cpp:957-963, Landscape.cpp:2097-2100), so on an
unpartitioned landscape after component.set_material(0, B) every component reads B but still draws A.
PostEditChangeProperty on the component's OverrideMaterial rebuilds that component's instances. World Partition
streaming proxies are not tested here. Three flat constant-colour materials (A red, B blue, C green) give an
independent observation of what is drawn: the centre-of-each-component pixel of a top-down SCS_BASE_COLOR capture,
next to LandscapeService.get_render_materials (stale count, fallback count and base_material).

  engine_*   what each call leaves behind (pixels, assigned and base material, stale and fallback counts).
  api_*      the rebuild calls the skill names, run from the stale state (the test's own copies of the calls).

Run from an execute_python script (top-level await) in a DISPOSABLE editor session WITH a renderer
(scripts/run_isolated_editor.py, -RenderOffscreen, not -nullrhi). Refuses to call new_level() if any map or content
package is dirty. It creates one run-owned folder /Game/VibeUETests/LandscapeSetMaterial_<ms>_<hex> with an
unpartitioned level and three materials:

    import sys
    sys.path.insert(0, r"<VibeUE>/scripts/tests")
    import landscape_set_material_regression as t
    res = await t.run()                  # res["folder"] names the run folder
    # In a SEPARATE fresh process (e.g. a --commandlet run after the editor exits):
    res = t.cleanup(folder)              # removes only that folder (refuses if L_SetMaterial is still open)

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
FOLDER_RE = re.compile(r"/Game/VibeUETests/LandscapeSetMaterial_\d+_[0-9a-f]{8}")
LABEL = "VibeUESetMaterialLandscape"
COMPONENTS = 4  # 2 x 2


def _new_results():
    return {"passed": [], "failed": [], "not_run": [], "details": {}}


def _check(res, name, expected, actual):
    ok = expected == actual
    (res["passed"] if ok else res["failed"]).append(name)
    res["details"][name] = {"expected": expected, "actual": actual}
    return ok


async def _settle(frames=6, step=0.1):
    for _ in range(frames):
        await asyncio.sleep(step)


def _colour(c):
    if c.r > 150 and c.g < 80 and c.b < 80:
        return "red"
    if c.g > 150 and c.r < 80 and c.b < 80:
        return "green"
    if c.b > 150 and c.r < 80 and c.g < 80:
        return "blue"
    return "other"


def _refuse_if_dirty(utils=None):
    utils = unreal.EditorLoadingAndSavingUtils if utils is None else utils
    dirty_maps = sorted(p.get_name() for p in utils.get_dirty_map_packages())
    dirty_content = sorted(p.get_name() for p in utils.get_dirty_content_packages())
    if dirty_maps or dirty_content:
        raise RuntimeError(
            "refusing to replace the open level: unsaved maps %s, unsaved content %s"
            % (dirty_maps, dirty_content))


def _flat_material(folder, name, colour):
    mel = unreal.MaterialEditingLibrary
    mat = unreal.AssetToolsHelpers.get_asset_tools().create_asset(
        name, folder, unreal.Material, unreal.MaterialFactoryNew())
    node = mel.create_material_expression(mat, unreal.MaterialExpressionConstant3Vector, -400, 0)
    node.set_editor_property("constant", colour)
    mel.connect_material_property(node, "", unreal.MaterialProperty.MP_BASE_COLOR)
    mel.recompile_material(mat)
    return mat


async def run():
    res = _new_results()
    _refuse_if_dirty()
    stamp = "LandscapeSetMaterial_%d_%s" % (int(time.time() * 1000), uuid.uuid4().hex[:8])
    folder = ROOT + "/" + stamp
    disk = os.path.join(unreal.Paths.project_content_dir(), "VibeUETests", stamp)
    if os.path.exists(disk) or unreal.EditorAssetLibrary.does_directory_exist(folder):
        raise RuntimeError("run folder already exists: " + folder)
    res["folder"] = folder
    svc = unreal.LandscapeService
    les = unreal.get_editor_subsystem(unreal.LevelEditorSubsystem)
    eas = unreal.get_editor_subsystem(unreal.EditorActorSubsystem)
    lsub = unreal.get_editor_subsystem(unreal.LandscapeEditorSubsystem)
    spawned = []
    try:
        if not _check(res, "fixture: level created", True, les.new_level(folder + "/L_SetMaterial", False)):
            return res
        await _settle()
        world = unreal.get_editor_subsystem(unreal.UnrealEditorSubsystem).get_editor_world()
        mat_a = _flat_material(folder, "M_A_Red", unreal.LinearColor(1, 0, 0, 1))
        mat_b = _flat_material(folder, "M_B_Blue", unreal.LinearColor(0, 0, 1, 1))
        mat_c = _flat_material(folder, "M_C_Green", unreal.LinearColor(0, 1, 0, 1))
        path_a, path_b = mat_a.get_path_name(), mat_b.get_path_name()

        land = lsub.create_landscape(unreal.Vector(0, 0, 0), unreal.Rotator(0, 0, 0), unreal.Vector(100, 100, 100),
                                     unreal.IntPoint(2, 2), 1, 15, None, 2)
        if not _check(res, "fixture: landscape created", True, land is not None):
            return res
        spawned.append(land)
        land.set_actor_label(LABEL)
        comps = sorted(land.get_components_by_class(unreal.LandscapeComponent), key=lambda c: c.get_name())
        if not _check(res, "fixture: four components", COMPONENTS, len(comps)):
            return res
        if not _check(res, "fixture: unpartitioned landscape owns all four components",
                      [land.get_path_name()] * COMPONENTS, [c.get_outer().get_path_name() for c in comps]):
            return res
        # The landscape spans -1500..1500: component 0 is the south-west one (image: column 8, row 24).
        corner = {c.get_name(): c.get_world_location() for c in comps}
        _check(res, "fixture: component 0 is at the landscape's origin corner", [-1500, -1500],
               [round(corner[comps[0].get_name()].x), round(corner[comps[0].get_name()].y)])

        cam = eas.spawn_actor_from_class(unreal.SceneCapture2D, unreal.Vector(0, 0, 5000))
        spawned.append(cam)
        cam.set_actor_rotation(unreal.Rotator(roll=0, pitch=-90, yaw=0), False)
        cc = cam.get_editor_property("capture_component2d")
        cc.set_editor_property("projection_type", unreal.CameraProjectionMode.ORTHOGRAPHIC)
        cc.set_editor_property("ortho_width", 3200.0)
        cc.set_editor_property("capture_source", unreal.SceneCaptureSource.SCS_BASE_COLOR)
        cc.set_editor_property("capture_every_frame", False)
        cc.set_editor_property("capture_on_movement", False)
        rt = unreal.RenderingLibrary.create_render_target2d(world, 32, 32, unreal.TextureRenderTargetFormat.RTF_RGBA8)
        cc.set_editor_property("texture_target", rt)
        pixels = {"c0": (8, 24), "c1": (8, 8), "c2": (24, 24), "c3": (24, 8)}  # one per component quadrant

        async def look():
            """Drawn colours by quadrant, stale/fallback counts, base and assigned material names."""
            r = svc.get_render_materials(LABEL)  # compiles the shader maps first
            await _settle(8)
            seen = {}
            for tag, (x, y) in pixels.items():
                last = None
                for _ in range(2):
                    cc.capture_scene()
                    await _settle(4, 0.15)
                    last = _colour(unreal.RenderingLibrary.read_render_target_pixel(world, rt, x, y))
                seen[tag] = last
            comps_info = sorted(r.components, key=lambda c: c.component_name)
            return {
                "drawn": seen,
                "stale": r.num_components_stale,
                "falling_back": r.num_components_falling_back,
                "base": [c.base_material.split(".")[-1] for c in comps_info],
                "assigned": [c.assigned_material.split(".")[-1] for c in comps_info],
            }

        def all_of(colour):
            return {k: colour for k in pixels}

        _check(res, "api_set_landscape_material(A) rebuilds from nothing", True,
               svc.set_landscape_material(LABEL, path_a))
        await _settle()
        s = await look()
        _check(res, "engine_on A: every component draws A, nothing stale or falling back",
               [all_of("red"), 0, 0, ["M_A_Red"] * COMPONENTS],
               [s["drawn"], s["stale"], s["falling_back"], s["base"]])

        # The call under test.
        comps[0].set_material(0, mat_b)
        s = await look()
        _check(res, "engine_set_material on one component: every component's get_material(0) reads B",
               ["M_B_Blue"] * COMPONENTS, [c.get_material(0).get_name() for c in comps])
        _check(res, "engine_set_material: the owning landscape actor's LandscapeMaterial is now B", "M_B_Blue",
               land.get_editor_property("landscape_material").get_name())
        _check(res, "engine_set_material: every component is assigned B but still ends in A",
               [["M_B_Blue"] * COMPONENTS, ["M_A_Red"] * COMPONENTS], [s["assigned"], s["base"]])
        _check(res, "engine_set_material: still drawing A, every component stale, none falling back",
               [all_of("red"), COMPONENTS, 0], [s["drawn"], s["stale"], s["falling_back"]])

        # Same-value repair via set_editor_property: value already holds B, so nothing rebuilds.
        land.set_editor_property("landscape_material", mat_b)
        s = await look()
        _check(res, "engine_set_editor_property with the value it already holds does not rebuild",
               [all_of("red"), COMPONENTS, 0, ["M_A_Red"] * COMPONENTS],
               [s["drawn"], s["stale"], s["falling_back"], s["base"]])

        # Same-value repair via set_landscape_material: fires PostEditChangeProperty even when unchanged.
        _check(res, "api_set_landscape_material(B) returns True", True, svc.set_landscape_material(LABEL, path_b))
        s = await look()
        _check(res, "api_set_landscape_material(B) rebuilds every component",
               [all_of("blue"), 0, 0, ["M_B_Blue"] * COMPONENTS],
               [s["drawn"], s["stale"], s["falling_back"], s["base"]])

        # Different-material change via set_editor_property (to a third material C, from stale A-assigned / B-drawn).
        comps[1].set_material(0, mat_a)
        stale = await look()
        _check(res, "fixture: stale again (B drawn, A assigned)",
               [all_of("blue"), COMPONENTS, 0, ["M_A_Red"] * COMPONENTS, ["M_B_Blue"] * COMPONENTS],
               [stale["drawn"], stale["stale"], stale["falling_back"], stale["assigned"], stale["base"]])
        land.set_editor_property("landscape_material", mat_c)
        s = await look()
        _check(res, "api_a different value (C) through set_editor_property rebuilds and draws C",
               [all_of("green"), 0, 0, ["M_C_Green"] * COMPONENTS],
               [s["drawn"], s["stale"], s["falling_back"], s["base"]])

        # OverrideMaterial: per component, and it rebuilds.
        comps[0].set_editor_property("override_material", mat_a)
        s = await look()
        _check(res, "engine_override_material on component 0: only it draws A",
               [dict(all_of("green"), c0="red"), 0, 0, ["M_A_Red", "M_C_Green", "M_C_Green", "M_C_Green"]],
               [s["drawn"], s["stale"], s["falling_back"], s["base"]])
        comps[0].set_editor_property("override_material", None)
        s = await look()
        _check(res, "engine_clearing override_material rebuilds back to the landscape's material (C)",
               [all_of("green"), 0, 0, ["M_C_Green"] * COMPONENTS],
               [s["drawn"], s["stale"], s["falling_back"], s["base"]])
    finally:
        for a in spawned:
            eas.destroy_actor(a)
    return res


def cleanup(folder):
    """Remove the run folder in a SEPARATE fresh process (LandscapeSetMaterial_<ms>_<hex> only)."""
    res = _new_results()
    if not FOLDER_RE.fullmatch(folder):
        raise ValueError("refusing to clean " + folder)
    level_pkg = unreal.find_package(folder + "/L_SetMaterial")
    if level_pkg is not None:
        raise RuntimeError(
            "refusing to clean %s in the process holding %s open; run cleanup(folder) in a separate process"
            % (folder, level_pkg.get_name()))
    stamp = folder.rsplit("/", 1)[-1]
    disk = os.path.join(unreal.Paths.project_content_dir(), "VibeUETests", stamp)
    if os.path.isdir(disk):
        shutil.rmtree(disk, ignore_errors=True)
    _check(res, "run folder removed", False, os.path.exists(disk))
    return res
