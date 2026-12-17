"""Regression check: MaterialNodeService.get_compile_status reports whether a material or instance draws as authored.

A material that fails to compile, an instance whose own static-switch permutation fails, and an instance with no
parent anywhere up its chain all make meshes draw the engine default material (the grey WorldGridMaterial checker).
Recompiling the parent says nothing about an instance's permutation, MaterialToolset.Recompile edits and dirties the
material it checks, and UMaterialEditingLibrary.GetStatistics raises on compile errors but returns all-zero counts,
without raising, for an instance with no parent (and real-looking counts for a permutation compiled under a broken
chain). get_compile_status answers in one call that edits and dirties nothing: Status, bFallsBackToDefaultMaterial,
the errors with their nodes, and the shader map owner.

Every fallback claim is compared with what the engine actually draws: a plane is captured in base colour (no lighting)
with each fixture and with WorldGridMaterial itself; identical pixels mean the fixture draws the default material.

Checks named "engine_*" record what the engine does and pass on the old code too.

Run from an execute_python script with top-level await in a DISPOSABLE editor session (e.g.
scripts/run_isolated_editor.py):

    import sys
    sys.path.insert(0, r"<VibeUE>/scripts/tests")
    import material_compile_status_regression as t
    await t.run(call_tool)                       # full set; under -nullrhi (--commandlet) the no-renderer set
    await t.run(call_tool, "cold_prepare")       # saves two never-compiled materials, returns details["folder"]
    await t.run(call_tool, "cold_check", folder) # in a NEW editor: queries them before anything loads them

run() replaces the open level with an unsaved blank map (refusing when any map has unsaved changes), saves its
materials under /Game/VibeUETests/CompileStatus/Run_<ms>_<hex> and deletes that folder at the end; cold_check deletes
the cold_prepare folder. call_tool may be None (the MCP checks are then listed as not run).

Returns {"passed": [...], "failed": [...], "not_run": [...], "details": {...}}. "not_run" lists checks whose
precondition failed: an earlier get_compile_status call that raised, or a timing precondition (named in details).
"""

import asyncio
import os
import random
import re
import time

import unreal

ROOT = "/Game/VibeUETests/CompileStatus"
COLOR_TEX = "/Engine/EngineResources/DefaultTexture"
NORMAL_TEX = "/Engine/EngineMaterials/DefaultNormal"
DEFAULT_MATERIAL = "/Engine/EngineMaterials/WorldGridMaterial"
CAPTURE_SIZE = 32

mel = unreal.MaterialEditingLibrary
GLOBAL = unreal.MaterialParameterAssociation.GLOBAL_PARAMETER

# name: (status, falls back to the default material, shader map owner, base material); owner/base by fixture name,
# "" for none. In the no-renderer run only NoParent can be told apart.
EXPECTED = {
    "M_Good": ("Compiled", False, "M_Good", "M_Good"),
    "M_BadWire": ("Failed", True, "M_BadWire", "M_BadWire"),
    "M_BadHlsl": ("Failed", True, "M_BadHlsl", "M_BadHlsl"),
    "M_Switch": ("Compiled", False, "M_Switch", "M_Switch"),
    "MI_SwitchOff": ("Compiled", False, "M_Switch", "M_Switch"),
    "MI_SwitchOn": ("Failed", True, "MI_SwitchOn", "M_Switch"),
    "MI_SwitchOnOverride": ("Failed", True, "MI_SwitchOnOverride", "M_Switch"),
    "MI_ChildOfSwitchOn": ("Failed", True, "MI_SwitchOn", "M_Switch"),
    "MI_SwitchOnChildOff": ("Compiled", False, "MI_SwitchOnChildOff", "M_Switch"),
    "M_SwitchFixed": ("Compiled", False, "M_SwitchFixed", "M_SwitchFixed"),
    "MI_SwitchFixedOn": ("Compiled", False, "MI_SwitchFixedOn", "M_SwitchFixed"),
    "M_TexParam": ("Compiled", False, "M_TexParam", "M_TexParam"),
    "MI_WrongTex": ("Compiled", False, "M_TexParam", "M_TexParam"),
    "MI_NoParent": ("NoParent", True, "", ""),
    "MI_ChildOfNoParent": ("NoParent", True, "", ""),
    "MI_PermUnderBroken": ("NoParent", True, "", ""),
}
# The instance each NoParent note must name.
BROKEN_AT = {"MI_NoParent": "MI_NoParent", "MI_ChildOfNoParent": "MI_NoParent", "MI_PermUnderBroken": "MI_BrokenMid"}


def _check(results, name, ok, detail=None):
    (results["passed"] if ok else results["failed"]).append(name)
    if detail is not None:
        results["details"][name] = detail
    return ok


def _raises(fn, *args):
    try:
        fn(*args)
    except Exception as exc:  # noqa: BLE001 - the script error is what is being tested
        return str(exc)
    return None


def _status(path):
    """(status, None) or (None, error text): the old code has no get_compile_status."""
    try:
        return unreal.MaterialNodeService.get_compile_status(path), None
    except Exception as exc:  # noqa: BLE001
        return None, str(exc)


def _summary(s):
    if s is None:
        return None
    return {"material": s.material, "status": s.status, "falls_back": s.falls_back_to_default_material,
            "errors": list(s.compile_errors), "error_expressions": list(s.error_expressions),
            "owner": s.shader_map_owner, "base": s.base_material, "platform": s.shader_platform, "note": s.note}


def _no_renderer():
    return "-nullrhi" in unreal.SystemLibrary.get_command_line().lower().split()


def _dirty(asset):
    return unreal.EditorLoadingAndSavingUtils.is_package_dirty(asset.get_outermost())


def _new_folder(kind):
    folder = "%s/%s_%d_%s" % (ROOT, kind, int(time.time() * 1000), os.urandom(4).hex())
    if unreal.EditorAssetLibrary.does_directory_exist(folder):
        raise RuntimeError("run folder already exists: " + folder)
    return folder


def _delete_folder(results, folder):
    if not re.fullmatch(re.escape(ROOT) + r"/(Run|Cold)_\d+_[0-9a-f]{8}", folder):
        raise RuntimeError("refusing to delete " + folder)
    deleted = unreal.EditorAssetLibrary.delete_directory(folder)
    on_disk = os.path.join(unreal.Paths.project_content_dir(), folder[len("/Game/"):])
    _check(results, "cleanup", deleted and not unreal.EditorAssetLibrary.does_directory_exist(folder)
           and not os.path.exists(on_disk), {"deleted": deleted, "on_disk_left": os.path.exists(on_disk)})


# ------------------------------------------------------------------------------------------------ fixtures

class Fixtures:
    def __init__(self, folder):
        self.folder = folder
        self.tools = unreal.AssetToolsHelpers.get_asset_tools()
        self.assets = {}
        self.nodes = {}
        self.recompile = {}

    def material(self, name):
        m = self.tools.create_asset(name, self.folder, unreal.Material, unreal.MaterialFactoryNew())
        assert m is not None, "creating %s failed" % name
        self.assets[name] = m
        return m

    def instance(self, name, parent, switch=None, texture=None):
        mi = self.tools.create_asset(name, self.folder, unreal.MaterialInstanceConstant,
                                     unreal.MaterialInstanceConstantFactoryNew())
        assert mi is not None, "creating %s failed" % name
        if parent is not None:
            mel.set_material_instance_parent(mi, parent)
        if switch is not None:
            mel.set_material_instance_static_switch_parameter_value(mi, "UseDetail", switch, GLOBAL)
        if texture is not None:
            mel.set_material_instance_texture_parameter_value(mi, texture[0], unreal.load_asset(texture[1]), GLOBAL)
        self.assets[name] = mi
        return mi

    def texture_node(self, mat, cls, texture, param=None):
        node = mel.create_material_expression(mat, cls, -600, 0)
        node.set_editor_property("texture", unreal.load_asset(texture))
        node.set_editor_property("sampler_type", unreal.MaterialSamplerType.SAMPLERTYPE_COLOR)
        if param:
            node.set_editor_property("parameter_name", param)
        return node

    def colour(self, mat, rgb, x=-600, y=300):
        node = mel.create_material_expression(mat, unreal.MaterialExpressionConstant3Vector, x, y)
        node.set_editor_property("constant", unreal.LinearColor(rgb[0], rgb[1], rgb[2], 1.0))
        return node

    def bad_wire(self, mat):
        """float2 * float3: 'Arithmetic between types float2 and float3 are undefined'."""
        a = mel.create_material_expression(mat, unreal.MaterialExpressionConstant2Vector, -800, 0)
        b = mel.create_material_expression(mat, unreal.MaterialExpressionConstant3Vector, -800, 200)
        mul = mel.create_material_expression(mat, unreal.MaterialExpressionMultiply, -400, 0)
        mel.connect_material_expressions(a, "", mul, "A")
        mel.connect_material_expressions(b, "", mul, "B")
        mel.connect_material_property(mul, "", unreal.MaterialProperty.MP_BASE_COLOR)
        return mul

    def build(self, compile_materials):
        m = self.material("M_Good")
        t = self.texture_node(m, unreal.MaterialExpressionTextureSample, COLOR_TEX)
        mel.connect_material_property(t, "RGB", unreal.MaterialProperty.MP_BASE_COLOR)

        self.nodes["M_BadWire"] = self.bad_wire(self.material("M_BadWire"))

        m = self.material("M_BadHlsl")
        custom = mel.create_material_expression(m, unreal.MaterialExpressionCustom, -400, 0)
        custom.set_editor_property("code", "return this is not hlsl;")
        mel.connect_material_property(custom, "", unreal.MaterialProperty.MP_BASE_COLOR)

        # A static switch whose on-branch samples a normal map through a Color sampler: the parent compiles the
        # off-branch only and is clean; an instance that turns the switch on compiles its own permutation, which fails.
        for name, texture in (("M_Switch", NORMAL_TEX), ("M_SwitchFixed", COLOR_TEX)):
            m = self.material(name)
            sw = mel.create_material_expression(m, unreal.MaterialExpressionStaticSwitchParameter, -300, 0)
            sw.set_editor_property("parameter_name", "UseDetail")
            sw.set_editor_property("default_value", False)
            t = self.texture_node(m, unreal.MaterialExpressionTextureSampleParameter2D, texture, "Detail")
            mel.connect_material_expressions(t, "RGB", sw, "True")
            mel.connect_material_expressions(self.colour(m, (1, 0, 0)), "", sw, "False")
            mel.connect_material_property(sw, "", unreal.MaterialProperty.MP_BASE_COLOR)
            self.nodes[name] = t

        m = self.material("M_TexParam")
        t = self.texture_node(m, unreal.MaterialExpressionTextureSampleParameter2D, COLOR_TEX, "Tex")
        mel.connect_material_property(t, "RGB", unreal.MaterialProperty.MP_BASE_COLOR)

        m = self.material("M_Stale")
        mel.connect_material_property(self.colour(m, (0, 1, 0)), "", unreal.MaterialProperty.MP_BASE_COLOR)
        m = self.material("M_RecompileDirties")
        mel.connect_material_property(self.colour(m, (0, 0, 1)), "", unreal.MaterialProperty.MP_BASE_COLOR)

        for name, mat in list(self.assets.items()):
            if compile_materials:
                self.recompile[name] = list(mel.recompile_material(mat))

        self.instance("MI_SwitchOff", self.assets["M_Switch"])
        self.instance("MI_SwitchOn", self.assets["M_Switch"], switch=True)
        self.instance("MI_SwitchOnOverride", self.assets["M_Switch"], switch=True, texture=("Detail", COLOR_TEX))
        self.instance("MI_ChildOfSwitchOn", self.assets["MI_SwitchOn"])
        self.instance("MI_SwitchOnChildOff", self.assets["MI_SwitchOn"], switch=False)
        self.instance("MI_SwitchFixedOn", self.assets["M_SwitchFixed"], switch=True)
        self.instance("MI_WrongTex", self.assets["M_TexParam"], texture=("Tex", NORMAL_TEX))
        self.instance("MI_NoParent", None)
        self.instance("MI_ChildOfNoParent", self.assets["MI_NoParent"])
        # A permutation owner whose own parent is valid but whose grandparent is missing: the engine compiles the
        # permutation against GetMaterial(), the default material.
        mid = self.instance("MI_BrokenMid", self.assets["M_SwitchFixed"])
        self.instance("MI_PermUnderBroken", mid, switch=True)
        mid.set_editor_property("parent", None)
        for asset in self.assets.values():
            if isinstance(asset, unreal.MaterialInstanceConstant):
                mel.update_material_instance(asset)

    def path(self, name):
        return self.assets[name].get_path_name() if name else ""


def _fixture_state_ok(results, fx):
    """The instance edits took effect (a setter that silently did nothing would leave the parent's permutation)."""
    sw = mel.get_material_instance_static_switch_parameter_value
    tex = mel.get_material_instance_texture_parameter_value
    state = {
        "MI_SwitchOn": sw(fx.assets["MI_SwitchOn"], "UseDetail"),
        "MI_SwitchOnOverride": sw(fx.assets["MI_SwitchOnOverride"], "UseDetail"),
        "MI_SwitchOnOverride_tex": tex(fx.assets["MI_SwitchOnOverride"], "Detail").get_path_name(),
        "MI_ChildOfSwitchOn": sw(fx.assets["MI_ChildOfSwitchOn"], "UseDetail"),
        "MI_SwitchOnChildOff": sw(fx.assets["MI_SwitchOnChildOff"], "UseDetail"),
        "MI_SwitchFixedOn": sw(fx.assets["MI_SwitchFixedOn"], "UseDetail"),
        "MI_WrongTex_tex": tex(fx.assets["MI_WrongTex"], "Tex").get_path_name(),
        "MI_NoParent_parent": fx.assets["MI_NoParent"].get_editor_property("parent"),
        "MI_BrokenMid_parent": fx.assets["MI_BrokenMid"].get_editor_property("parent"),
        "MI_PermUnderBroken_parent": fx.assets["MI_PermUnderBroken"].get_editor_property("parent").get_name(),
    }
    want = {"MI_SwitchOn": True, "MI_SwitchOnOverride": True, "MI_ChildOfSwitchOn": True, "MI_SwitchOnChildOff": False,
            "MI_SwitchFixedOn": True, "MI_SwitchOnOverride_tex": COLOR_TEX + "." + COLOR_TEX.rsplit("/", 1)[-1],
            "MI_WrongTex_tex": NORMAL_TEX + "." + NORMAL_TEX.rsplit("/", 1)[-1], "MI_NoParent_parent": None,
            "MI_BrokenMid_parent": None, "MI_PermUnderBroken_parent": "MI_BrokenMid"}
    _check(results, "fixture_instance_edits_took_effect", state == want,
           {k: str(v) for k, v in state.items()})


# ------------------------------------------------------------------------------------------------ capture

class Capture:
    """A plane seen from above in base colour (no lighting): identical pixels to WorldGridMaterial's = default."""

    def __init__(self):
        eas = unreal.get_editor_subsystem(unreal.EditorActorSubsystem)
        self.world = unreal.EditorLoadingAndSavingUtils.new_blank_map(False)
        assert self.world is not None, "new_blank_map failed"
        self.plane = eas.spawn_actor_from_class(unreal.StaticMeshActor, unreal.Vector(0, 0, 0))
        self.plane.static_mesh_component.set_static_mesh(unreal.load_asset("/Engine/BasicShapes/Plane"))
        self.plane.set_actor_scale3d(unreal.Vector(4, 4, 1))
        self.camera = eas.spawn_actor_from_class(unreal.SceneCapture2D, unreal.Vector(0, 0, 500),
                                                 unreal.Rotator(roll=0, pitch=-90, yaw=0))
        cc = self.camera.capture_component2d
        self.rt = unreal.RenderingLibrary.create_render_target2d(self.world, CAPTURE_SIZE, CAPTURE_SIZE,
                                                                 unreal.TextureRenderTargetFormat.RTF_RGBA8)
        cc.set_editor_property("texture_target", self.rt)
        cc.set_editor_property("capture_source", unreal.SceneCaptureSource.SCS_BASE_COLOR)
        cc.set_editor_property("projection_type", unreal.CameraProjectionMode.ORTHOGRAPHIC)
        cc.set_editor_property("ortho_width", 300.0)
        cc.set_editor_property("capture_every_frame", False)
        cc.set_editor_property("capture_on_movement", False)
        self.cc = cc
        self.reference = None

    async def grab(self, material, settle=6, read=6):
        self.plane.static_mesh_component.set_material(0, material)
        for _ in range(settle):
            await asyncio.sleep(0.05)
        self.cc.capture_scene()
        for _ in range(read):
            await asyncio.sleep(0.05)
        px = unreal.RenderingLibrary.read_render_target(self.world, self.rt)
        if isinstance(px, tuple):
            px = px[-1]
        px = [(c.r, c.g, c.b) for c in px]
        assert len(px) == CAPTURE_SIZE * CAPTURE_SIZE, "incomplete capture: %d pixels" % len(px)
        return px

    async def draws_default(self, material, settle=6, read=6):
        px = await self.grab(material, settle, read)
        return px == self.reference, px[len(px) // 2]

    def destroy(self):
        self.plane.static_mesh_component.set_material(0, None)
        for actor in (self.plane, self.camera):
            actor.destroy_actor()


# ------------------------------------------------------------------------------------------------ checks

def _expect(results, name, s, err, expected_status, fx=None, path=None):
    """The status check for one query: status and fallback flag, plus the material path the call reports."""
    if s is None:
        return _check(results, "status_" + name, False, {"expected": expected_status, "error": err})
    actual = (s.status, s.falls_back_to_default_material)
    ok = actual == expected_status and (path is None or s.material == path)
    return _check(results, "status_" + name, ok, {"expected": expected_status, "actual": _summary(s)})


def _statistics(asset):
    try:
        st = mel.get_statistics(asset)
        return {"raised": None, "counts": [st.num_pixel_shader_instructions, st.num_pixel_texture_samples,
                                           st.num_samplers]}
    except Exception as exc:  # noqa: BLE001
        return {"raised": str(exc)[:300], "counts": None}


async def _mcp_checks(results, fx, call_tool):
    names = ["mcp_failed_payload", "mcp_no_parent_payload", "mcp_refusal_raises", "engine_toolset_recompile_raises"]
    if call_tool is None:
        results["not_run"].extend(names)
        results["details"]["mcp"] = "no call_tool"
        return
    tool = "VibeUE.MaterialNodeService.GetCompileStatus"
    for check, name, status in (("mcp_failed_payload", "M_BadWire", "Failed"),
                                ("mcp_no_parent_payload", "MI_NoParent", "NoParent")):
        try:
            payload = await call_tool(tool, materialPath=fx.path(name))
            err = None
        except Exception as exc:  # noqa: BLE001
            payload, err = None, str(exc)
        fallback_keys = [k for k in (payload or {}) if "fallsback" in k.lower()]
        _check(results, check, isinstance(payload, dict) and payload.get("status") == status
               and len(fallback_keys) == 1 and payload[fallback_keys[0]] is True
               and payload.get("material") == fx.path(name), {"payload": payload, "error": err})
    try:
        await call_tool(tool, materialPath=COLOR_TEX)
        err = None
    except Exception as exc:  # noqa: BLE001
        err = str(exc)
    _check(results, "mcp_refusal_raises", err is not None and "not a material or material instance" in err, err)
    try:
        await call_tool("EditorToolset.MaterialToolset.Recompile",
                        materialOrFunction={"refPath": fx.path("M_BadWire")})
        err = None
    except Exception as exc:  # noqa: BLE001
        err = str(exc)
    _check(results, "engine_toolset_recompile_raises", err is not None and "float2 and float3" in err, err)


async def _run_rendering(results, fx, call_tool):
    not_run = results["not_run"]
    cap = Capture()
    try:
        cap.reference = await cap.grab(unreal.load_asset(DEFAULT_MATERIAL))
        good_px = await cap.grab(fx.assets["M_Good"])
        _check(results, "fixture_capture_tells_materials_apart",
               len(set(cap.reference)) > 1 and good_px != cap.reference,
               {"reference_colours": len(set(cap.reference)), "good_centre": good_px[len(good_px) // 2]})
        _fixture_state_ok(results, fx)

        # Read-only: every saved fixture package is clean before and after the queries.
        clean_before = [n for n, a in fx.assets.items() if not _dirty(a)]
        _check(results, "fixture_saved_packages_clean", len(clean_before) == len(fx.assets),
               {"clean": len(clean_before), "assets": len(fx.assets)})

        truth = {}
        for name in EXPECTED:
            truth[name], centre = await cap.draws_default(fx.assets[name])
            _check(results, "engine_draws_default_" + name, truth[name] == EXPECTED[name][1],
                   {"expected": EXPECTED[name][1], "actual": truth[name], "centre": centre})

        statuses = {}
        for name, (status, falls_back, owner, base) in EXPECTED.items():
            s, err = _status(fx.path(name))
            statuses[name] = s
            _expect(results, name, s, err, (status, falls_back), path=fx.path(name))
            if s is None:
                not_run.extend(["fallback_matches_drawn_" + name, "owner_and_base_" + name])
                continue
            _check(results, "fallback_matches_drawn_" + name, s.falls_back_to_default_material == truth[name],
                   {"reported": s.falls_back_to_default_material, "drawn_default": truth[name]})
            _check(results, "owner_and_base_" + name, (s.shader_map_owner, s.base_material)
                   == (fx.path(owner), fx.path(base)), _summary(s))

        if any(s is not None for s in statuses.values()):
            dirty_after = [n for n in clean_before if _dirty(fx.assets[n])]
            _check(results, "read_only_no_package_dirtied", dirty_after == [], {"dirty_after": dirty_after})
        else:
            not_run.append("read_only_no_package_dirtied")

        # What the existing calls report for the same fixtures.
        _check(results, "engine_recompile_parent_clean_while_instance_falls_back",
               fx.recompile.get("M_Switch") == [] and truth["MI_SwitchOn"] is True,
               {"recompile_M_Switch": fx.recompile.get("M_Switch"), "MI_SwitchOn_draws_default": truth["MI_SwitchOn"]})
        _check(results, "engine_library_recompile_returns_wire_error",
               len(fx.recompile.get("M_BadWire", [])) == 1 and "float2 and float3" in fx.recompile["M_BadWire"][0],
               fx.recompile.get("M_BadWire"))
        stats = {n: _statistics(fx.assets[n]) for n in ("M_BadWire", "M_Switch", "MI_SwitchOn", "MI_SwitchOnOverride",
                                                         "MI_ChildOfSwitchOn", "MI_NoParent", "MI_ChildOfNoParent",
                                                         "MI_PermUnderBroken")}
        results["details"]["engine_statistics"] = stats
        _check(results, "engine_statistics_raises_for_failed_compiles",
               all(stats[n]["raised"] for n in ("M_BadWire", "MI_SwitchOn", "MI_SwitchOnOverride",
                                                "MI_ChildOfSwitchOn")) and stats["M_Switch"]["raised"] is None)
        _check(results, "engine_statistics_silent_zeros_for_no_parent",
               all(stats[n]["raised"] is None and stats[n]["counts"] == [0, 0, 0]
                   for n in ("MI_NoParent", "MI_ChildOfNoParent")) and truth["MI_NoParent"] and truth["MI_ChildOfNoParent"])
        perm = stats["MI_PermUnderBroken"]
        _check(results, "engine_statistics_counts_for_permutation_under_broken_parent",
               perm["raised"] is None and perm["counts"] not in (None, [0, 0, 0])
               and truth["MI_PermUnderBroken"] is True, perm)
        dirty_probe = fx.assets["M_RecompileDirties"]
        was_dirty = _dirty(dirty_probe)
        mel.recompile_material(dirty_probe)
        _check(results, "engine_recompile_dirties_the_material", (was_dirty, _dirty(dirty_probe)) == (False, True))

        # Fields.
        def field_check(check, name, ok_fn):
            s = statuses[name]
            if s is None:
                not_run.append(check)
            else:
                _check(results, check, ok_fn(s), _summary(s))

        field_check("bad_wire_error_and_node", "M_BadWire", lambda s:
                    len(s.compile_errors) == 1 and "float2 and float3" in s.compile_errors[0]
                    and list(s.error_expressions) == [fx.nodes["M_BadWire"].get_path_name()]
                    and s.note.startswith("Fails to compile (1 error)"))
        field_check("switch_on_instance_error_names_base_node", "MI_SwitchOn", lambda s:
                    len(s.compile_errors) == 1 and "should be Normal" in s.compile_errors[0]
                    and list(s.error_expressions) == [fx.nodes["M_Switch"].get_path_name()])
        field_check("child_instance_reports_parent_permutation_error", "MI_ChildOfSwitchOn", lambda s:
                    len(s.compile_errors) == 1 and "should be Normal" in s.compile_errors[0])
        field_check("compiled_has_no_errors", "MI_SwitchOff", lambda s:
                    list(s.compile_errors) == [] and list(s.error_expressions) == [] and s.shader_platform != "")
        field_check("shader_compiler_error_has_no_node", "M_BadHlsl", lambda s:
                    len(s.compile_errors) > 0 and list(s.error_expressions) == [])
        for name, broken in BROKEN_AT.items():
            field_check("no_parent_note_names_" + name, name, lambda s, b=broken: fx.path(b) in s.note
                        and "no parent" in s.note and list(s.compile_errors) == [])

        s, err = _status(fx.folder + "/M_Good")
        _expect(results, "package_path_form", s, err, ("Compiled", False), path=fx.path("M_Good"))

        await _mcp_checks(results, fx, call_tool)

        # A loop in the parent chain, made without the setter's cycle check (no PostEditChange). Not drawn.
        loop_a = fx.instance("MI_LoopA", fx.assets["M_Good"])
        loop_b = fx.instance("MI_LoopB", loop_a)
        loop_a.set_editor_property("parent", loop_b, unreal.PropertyAccessChangeNotifyMode.NEVER)
        try:
            s, err = _status(fx.path("MI_LoopA"))
            if _expect(results, "loop", s, err, ("NoParent", True)):
                _check(results, "loop_note", "loops" in s.note and (s.shader_map_owner, s.base_material) == ("", ""),
                       _summary(s))
            else:
                not_run.append("loop_note")
        finally:
            loop_a.set_editor_property("parent", None, unreal.PropertyAccessChangeNotifyMode.NEVER)

        # A material that was never compiled or loaded from disk has no resource.
        transient = unreal.new_object(unreal.Material)
        s, err = _status(transient.get_path_name())
        _expect(results, "transient_material_no_resource", s, err, ("NoResource", False))

        # Not a recompile: a graph edited without recompiling still draws its compiled shader map, and so is
        # reported; recompiling it then fails.
        stale = fx.assets["M_Stale"]
        fx.bad_wire(stale)
        s, err = _status(fx.path("M_Stale"))
        drawn_default, centre = await cap.draws_default(stale)
        if _check(results, "unrecompiled_edit_reports_drawn_shader_map",
                  s is not None and (s.status, list(s.compile_errors)) == ("Compiled", []) and drawn_default is False,
                  {"status": _summary(s) or err, "drawn_default": drawn_default, "centre": centre}):
            errors = list(mel.recompile_material(stale))
            s, err = _status(fx.path("M_Stale"))
            _check(results, "same_edit_fails_once_recompiled",
                   len(errors) == 1 and s is not None and s.status == "Failed",
                   {"recompile": errors, "status": _summary(s) or err})
        else:
            not_run.append("same_edit_fails_once_recompiled")

        # Still compiling: a new graph (a random constant, so no cached shader map) draws the default material until
        # its shaders are compiled. The call waits for them, so it reports Compiled and the next capture shows it.
        pending = fx.material("M_Pending")
        rgb = (random.random() * 0.5, 1.0, random.random() * 0.5)
        mel.connect_material_property(fx.colour(pending, rgb), "", unreal.MaterialProperty.MP_BASE_COLOR)
        pending.set_editor_property("two_sided", True)  # PostEditChangeProperty: schedules the compile
        drawn_default, centre = await cap.draws_default(pending, settle=1, read=2)
        results["details"]["pending_precondition"] = {"drawn_default": drawn_default, "centre": centre}
        if drawn_default:
            s, err = _status(fx.path("M_Pending"))
            drawn_default, centre = await cap.draws_default(pending)
            _check(results, "pending_reported_after_compiling",
                   s is not None and s.status == "Compiled" and drawn_default is False,
                   {"status": _summary(s) or err, "drawn_default": drawn_default, "centre": centre})
        else:
            not_run.append("pending_reported_after_compiling")

        # Never drawn: Custom HLSL errors come from the shader compiler, so they appear only once the scheduled
        # shader jobs are submitted and finished; nothing but the call itself submits them here.
        undrawn = fx.material("M_UndrawnHlsl")
        custom = mel.create_material_expression(undrawn, unreal.MaterialExpressionCustom, -400, 0)
        custom.set_editor_property("code", "return this is not hlsl %d;" % random.randrange(1 << 30))
        mel.connect_material_property(custom, "", unreal.MaterialProperty.MP_BASE_COLOR)
        undrawn.set_editor_property("two_sided", True)
        s, err = _status(fx.path("M_UndrawnHlsl"))
        if _expect(results, "undrawn_shader_compile_error", s, err, ("Failed", True)):
            _check(results, "undrawn_shader_compile_error_messages", len(s.compile_errors) > 0, _summary(s))
        else:
            not_run.append("undrawn_shader_compile_error_messages")
    finally:
        cap.destroy()


def _run_no_renderer(results, fx):
    not_run = results["not_run"]
    err = _raises(mel.get_statistics, fx.assets["M_Good"])
    _check(results, "engine_statistics_raises_without_renderer", err is not None and "no renderer" in err, err)
    err = _raises(mel.recompile_material, fx.assets["M_Good"])
    _check(results, "engine_recompile_raises_without_renderer", err is not None and "no renderer" in err, err)
    for name in ("M_Good", "M_BadWire", "MI_SwitchOn"):
        s, err = _status(fx.path(name))
        if _expect(results, "nullrhi_" + name, s, err, ("NoRenderer", False), path=fx.path(name)):
            _, _, owner, base = EXPECTED[name]
            _check(results, "nullrhi_fields_" + name, "no renderer" in s.note and list(s.compile_errors) == []
                   and (s.shader_map_owner, s.base_material) == (fx.path(owner), fx.path(base)), _summary(s))
        else:
            not_run.append("nullrhi_fields_" + name)
    for name, broken in BROKEN_AT.items():
        s, err = _status(fx.path(name))
        if _expect(results, "nullrhi_" + name, s, err, ("NoParent", True), path=fx.path(name)):
            _check(results, "nullrhi_fields_" + name, fx.path(broken) in s.note
                   and (s.shader_map_owner, s.base_material) == ("", ""), _summary(s))
        else:
            not_run.append("nullrhi_fields_" + name)


def _refusals(results, fx):
    have = hasattr(unreal.MaterialNodeService, "get_compile_status")
    for name, path, want in (("refuses_texture", COLOR_TEX, "is a Texture2D, not a material or material instance"),
                             ("refuses_missing", fx.folder + "/M_DoesNotExist", "no material or material instance at"),
                             ("refuses_class_default", "/Script/Engine.Default__Material",
                              "is a class default object, not a material asset")):
        err = _raises(unreal.MaterialNodeService.get_compile_status, path) if have else "no get_compile_status"
        _check(results, name, err is not None and want in err, err)


# ------------------------------------------------------------------------------------------------ cold load

COLD = {"M_ColdGood": ("Compiled", False), "M_ColdBad": ("Failed", True)}


def _cold_prepare(results):
    """Two materials saved with graphs that were never compiled (connected after the factory's own compile, never
    recompiled), each with a random constant so no shader map for them is cached."""
    folder = _new_folder("Cold")
    fx = Fixtures(folder)
    good = fx.material("M_ColdGood")
    mel.connect_material_property(fx.colour(good, (random.random(), 0.5, 0.25)), "",
                                  unreal.MaterialProperty.MP_BASE_COLOR)
    bad = fx.material("M_ColdBad")
    mel.connect_material_expressions(fx.colour(bad, (random.random(), 0.5, 0.25), -1000, 600), "",
                                     fx.bad_wire(bad), "B")
    saved = [n for n, a in fx.assets.items() if unreal.EditorAssetLibrary.save_loaded_asset(a, False)]
    _check(results, "cold_fixture_saved", sorted(saved) == sorted(COLD), saved)
    results["details"]["folder"] = folder


def _cold_check(results, folder):
    """In a new editor: the materials are not loaded yet, nothing draws them; the call loads and compiles them."""
    try:
        for name, expected in COLD.items():
            path = "%s/%s.%s" % (folder, name, name)
            loaded_before = unreal.find_object(None, path) is not None
            _check(results, "cold_fixture_not_loaded_" + name, not loaded_before)
            s, err = _status("%s/%s" % (folder, name))
            if _expect(results, "cold_" + name, s, err, expected, path=path):
                asset = unreal.find_object(None, path)
                _check(results, "cold_not_dirtied_" + name, asset is not None and not _dirty(asset), _summary(s))
            else:
                results["not_run"].append("cold_not_dirtied_" + name)
    finally:
        _delete_folder(results, folder)


# ------------------------------------------------------------------------------------------------ entry

async def run(call_tool=None, mode="run", folder=None):
    results = {"passed": [], "failed": [], "not_run": [], "details": {}}
    results["details"]["mode"] = "%s/%s" % (mode, "nullrhi" if _no_renderer() else "renderer")
    if mode == "cold_prepare":
        _cold_prepare(results)
        return results
    if mode == "cold_check":
        _cold_check(results, folder)
        return results
    dirty_maps = [p.get_name() for p in unreal.EditorLoadingAndSavingUtils.get_dirty_map_packages()]
    if dirty_maps:
        raise RuntimeError("refusing to replace the open level: unsaved maps %s" % dirty_maps)
    fx = Fixtures(_new_folder("Run"))
    try:
        fx.build(compile_materials=not _no_renderer())
        if not _no_renderer():
            saved = [n for n, a in fx.assets.items() if unreal.EditorAssetLibrary.save_loaded_asset(a, False)]
            _check(results, "fixture_saved", len(saved) == len(fx.assets), {"saved": len(saved)})
            await _run_rendering(results, fx, call_tool)
        else:
            _run_no_renderer(results, fx)
        _refusals(results, fx)
    finally:
        _delete_folder(results, fx.folder)
    return results
