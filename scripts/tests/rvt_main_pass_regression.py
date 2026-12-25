"""Regression check for Skills/landscape-auto-material/rvt-setup.md: "Draw in Main Pass" of a mesh that writes an RVT.

A static mesh assigned to a runtime virtual texture (runtime_virtual_textures) has virtual_texture_render_pass_type
("Draw in Main Pass"), which controls main-pass exclusion (not RVT output). It defaults to EXCLUSIVE: the mesh still
draws in the main view until an RVT volume with Hide Primitives is in the scene, then only ALWAYS keeps it there.
NEVER always excludes it from the main pass, even with no hiding volume. In editor views, a selected primitive or
the VirtualTexturePrimitives show flag bypasses main-pass hiding (PrimitiveSceneProxy.cpp:1562). RVT output itself
is not measured here. These checks capture an unselected red plane from above (SCS_BASE_COLOR, centre pixel):

  engine_*   the documented table: 3 pass types x (no RVT volume, volume with Hide Primitives off, on) plus a
             no-RVT control plane (reset to EXCLUSIVE) in all three states.
  api_*      the recipe's own calls (the test's copies, so they pass on a skill without the note too): the property
             names, the enum values, the default, and that the volume's hide_primitives starts off.

Run from an execute_python script (top-level await) in a DISPOSABLE editor session WITH a renderer
(scripts/run_isolated_editor.py, -RenderOffscreen, not -nullrhi) and with r.VirtualTextures=True in the host's
DefaultEngine.ini ([/Script/Engine.RendererSettings]); without it no RVT volume exists in the scene and every plane
stays visible. Refuses to call new_level() if any map or content package is dirty. It creates one run-owned folder
/Game/VibeUETests/RvtMainPass_<ms>_<hex> and an unpartitioned level in it:

    import sys
    sys.path.insert(0, r"<VibeUE>/scripts/tests")
    import rvt_main_pass_regression as t
    res = await t.run()                  # res["folder"] names the run folder
    # In a SEPARATE fresh process (e.g. a --commandlet run after the editor exits):
    res = t.cleanup(folder)              # removes only that folder (refuses if L_Rvt is still open)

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
FOLDER_RE = re.compile(r"/Game/VibeUETests/RvtMainPass_\d+_[0-9a-f]{8}")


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


def _is_red(c):
    return c.r > 150 and c.g < 80 and c.b < 80


def _refuse_if_dirty(utils=None):
    utils = unreal.EditorLoadingAndSavingUtils if utils is None else utils
    dirty_maps = sorted(p.get_name() for p in utils.get_dirty_map_packages())
    dirty_content = sorted(p.get_name() for p in utils.get_dirty_content_packages())
    if dirty_maps or dirty_content:
        raise RuntimeError(
            "refusing to replace the open level: unsaved maps %s, unsaved content %s"
            % (dirty_maps, dirty_content))


async def run():
    res = _new_results()
    _refuse_if_dirty()
    stamp = "RvtMainPass_%d_%s" % (int(time.time() * 1000), uuid.uuid4().hex[:8])
    folder = ROOT + "/" + stamp
    disk = os.path.join(unreal.Paths.project_content_dir(), "VibeUETests", stamp)
    if os.path.exists(disk) or unreal.EditorAssetLibrary.does_directory_exist(folder):
        raise RuntimeError("run folder already exists: " + folder)
    res["folder"] = folder
    if unreal.SystemLibrary.get_console_variable_int_value("r.VirtualTextures") != 1:
        raise RuntimeError("needs r.VirtualTextures=True in the project's renderer settings")
    les = unreal.get_editor_subsystem(unreal.LevelEditorSubsystem)
    eas = unreal.get_editor_subsystem(unreal.EditorActorSubsystem)
    mel = unreal.MaterialEditingLibrary
    spawned = []
    try:
        if not _check(res, "fixture: level created", True, les.new_level(folder + "/L_Rvt", False)):
            return res
        await _settle()
        world = unreal.get_editor_subsystem(unreal.UnrealEditorSubsystem).get_editor_world()

        # Red main-pass colour; green into the RVT through an RVT output node.
        mat = unreal.AssetToolsHelpers.get_asset_tools().create_asset(
            "M_RvtWriter", folder, unreal.Material, unreal.MaterialFactoryNew())
        red = mel.create_material_expression(mat, unreal.MaterialExpressionConstant3Vector, -600, 0)
        red.set_editor_property("constant", unreal.LinearColor(1, 0, 0, 1))
        green = mel.create_material_expression(mat, unreal.MaterialExpressionConstant3Vector, -600, 300)
        green.set_editor_property("constant", unreal.LinearColor(0, 1, 0, 1))
        out = mel.create_material_expression(mat, unreal.MaterialExpressionRuntimeVirtualTextureOutput, -300, 300)
        mel.connect_material_property(red, "", unreal.MaterialProperty.MP_BASE_COLOR)
        mel.connect_material_expressions(green, "", out, "BaseColor")
        errors = list(mel.recompile_material(mat) or [])
        if not _check(res, "fixture: material compiles", [], errors):
            return res
        made = unreal.RuntimeVirtualTextureService.create_runtime_virtual_texture(
            "RVT_Plane", folder, "BaseColor", 64, 128, 4, False, False)
        if not _check(res, "fixture: RVT created", True, made.success):
            return res
        rvt = unreal.load_asset(made.asset_path)

        plane = unreal.load_asset("/Engine/BasicShapes/Plane")
        actor = eas.spawn_actor_from_class(unreal.StaticMeshActor, unreal.Vector(0, 0, 0))
        spawned.append(actor)
        smc = actor.static_mesh_component
        smc.set_static_mesh(plane)
        smc.set_material(0, mat)
        actor.set_actor_scale3d(unreal.Vector(4, 4, 4))
        PT = unreal.RuntimeVirtualTextureMainPassType
        _check(res, "api_default pass type of a mesh component is EXCLUSIVE", PT.EXCLUSIVE,
               smc.get_editor_property("virtual_texture_render_pass_type"))

        cam = eas.spawn_actor_from_class(unreal.SceneCapture2D, unreal.Vector(0, 0, 1000))
        spawned.append(cam)
        cam.set_actor_rotation(unreal.Rotator(roll=0, pitch=-90, yaw=0), False)
        cc = cam.get_editor_property("capture_component2d")
        cc.set_editor_property("projection_type", unreal.CameraProjectionMode.ORTHOGRAPHIC)
        cc.set_editor_property("ortho_width", 600.0)
        cc.set_editor_property("capture_source", unreal.SceneCaptureSource.SCS_BASE_COLOR)
        cc.set_editor_property("capture_every_frame", False)
        cc.set_editor_property("capture_on_movement", False)
        rt = unreal.RenderingLibrary.create_render_target2d(world, 32, 32, unreal.TextureRenderTargetFormat.RTF_RGBA8)
        cc.set_editor_property("texture_target", rt)
        mel.get_statistics(mat)  # finishes the material's shader compile
        await _settle(10)

        async def drawn():
            """Centre pixel of two captures after settling: red means the plane was drawn in the main pass."""
            seen = []
            for _ in range(2):
                cc.capture_scene()
                await _settle(4, 0.15)
                seen.append(_is_red(unreal.RenderingLibrary.read_render_target_pixel(world, rt, 16, 16)))
            return seen

        _check(res, "fixture: plane actor is not selected", False,
               actor in list(eas.get_selected_level_actors()))
        controls = {}
        table = {}
        vol_comp = None
        states = ("no volume", "volume, Hide Primitives off", "volume, Hide Primitives on")
        for state in states:
            if state.startswith("volume") and vol_comp is None:
                vol = eas.spawn_actor_from_class(unreal.RuntimeVirtualTextureVolume, unreal.Vector(0, 0, 0))
                spawned.append(vol)
                vol.set_actor_scale3d(unreal.Vector(10, 10, 10))
                vol_comp = vol.get_editor_property("virtual_texture_component")
                vol_comp.set_editor_property("virtual_texture", rvt)
                _check(res, "api_a new RVT volume has Hide Primitives off", False,
                       vol_comp.get_editor_property("hide_primitives"))
            if state.endswith("on"):
                vol_comp.set_editor_property("hide_primitives", True)
            await _settle(10)
            # No-RVT control in every state, explicitly reset to EXCLUSIVE so prior ALWAYS/NEVER cannot leak.
            # Without an RVT the engine ignores the pass type (PrimitiveSceneProxy.cpp:322-323, 542-548).
            smc.set_editor_property("runtime_virtual_textures", [])
            smc.set_editor_property("virtual_texture_render_pass_type", PT.EXCLUSIVE)
            await _settle(6)
            controls[state] = await drawn()
            smc.set_editor_property("runtime_virtual_textures", [rvt])
            await _settle(6)
            for name, pt in (("NEVER", PT.NEVER), ("EXCLUSIVE", PT.EXCLUSIVE), ("ALWAYS", PT.ALWAYS)):
                smc.set_editor_property("virtual_texture_render_pass_type", pt)
                await _settle(6)
                table[(name, state)] = await drawn()
        for state in states:
            _check(res, "engine_control: no-RVT plane (EXCLUSIVE) with %s draws in the main pass" % state,
                   [True, True], controls[state])
        expected = {
            "NEVER": [False, False, False],
            "EXCLUSIVE": [True, True, False],
            "ALWAYS": [True, True, True],
        }
        for name, want in expected.items():
            for state, w in zip(states, want):
                _check(res, "engine_%s with %s draws in the main pass" % (name, state), [w, w], table[(name, state)])
    finally:
        for a in spawned:
            eas.destroy_actor(a)
    return res


def cleanup(folder):
    """Remove the run folder in a SEPARATE fresh process (only RvtMainPass_<ms>_<hex> under /Game/VibeUETests)."""
    res = _new_results()
    if not FOLDER_RE.fullmatch(folder):
        raise ValueError("refusing to clean " + folder)
    level_pkg = unreal.find_package(folder + "/L_Rvt")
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
