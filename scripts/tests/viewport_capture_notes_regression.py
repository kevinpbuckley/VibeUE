"""Regression checks for the hand-built SceneCapture2D and visualisation notes in Skills/viewport/SKILL.md.

The viewport skill documented capture_scene's own settings but not what a script that builds its own
SceneCapture2D runs into: show_only_actors cannot be set from Python, an empty show list does not switch the
capture to show-only mode, an empty scene-depth pass into a half-float target reads 65504 rather than 0, and
read_render_target_raw's default normalisation turns every depth into 1.0. Nor did it say how the Lumen and
Virtual Shadow Map visualisations are switched on. This test runs the recipe the skill gives (its "Hand-built
SceneCapture2D" section) and checks each fact the skill states against the engine.

Checks named "engine:" record the engine's behaviour and pass with or without the doc section; the "doc:" checks
fail while the section or its recipe is missing.

Fixture requirements: an editor session WITH a renderer (-RenderOffscreen, not -nullrhi) and a level viewport,
started with -abslog (run_isolated_editor.py does that), on a project with DX12 SM6, Lumen
(r.DynamicGlobalIlluminationMethod=1) and Virtual Shadow Maps (r.Shadow.Virtual.Enable=1). On SM5 or without
Lumen / VSM the visualisation picture checks are reported in not_run. The SetViewportViewMode checks need
call_tool (pass it in; without it they are not_run).

run() opens a never-saved scratch level, so use a DISPOSABLE editor: it refuses (one failed fixture check, nothing
touched) while any map has unsaved changes. It places a floor, a wall and a sun, captures them, and puts back
what it changes in the session: background throttling (setting and delegate), r.Lumen.Visualize,
r.Shadow.Virtual.Visualize and the level viewport's view mode. The visualisation section needs a Lit
perspective viewport and the default (or this service's own) throttling state; otherwise it fails its
fixture check and touches nothing. Its PNGs go to out_dir when given (kept as evidence), else nowhere.

    import sys
    sys.path.insert(0, r"<VibeUE>/scripts/tests")
    import viewport_capture_notes_regression as t
    res = await t.run(r"<VibeUE>/Skills/viewport/SKILL.md", globals().get("call_tool"), out_dir=None)

Returns {"passed": [...], "failed": [...], "not_run": [...], "details": {...}}.
"""

import ast
import asyncio
import json
import os
import re
import shutil
import tempfile

import unreal

import capture_scene_lighting_regression as png_tools      # _read_png: an 8-bit RGB(A) PNG reader, same folder

SECTION = "### Hand-built SceneCapture2D: show-only lists and scene depth"
HEIGHT = 1000.0                  # the camera hangs this far above the floor's top face
EMPTY = 65504.0                  # the largest half-float: what an empty scene-depth pass holds
SIZE = 64
SHOT = (unreal.Vector(-900.0, -900.0, 700.0), unreal.Rotator(roll=0.0, pitch=-30.0, yaw=45.0))
SHOT_EV100 = -4.0                # fixed exposure for the visualisation shots (measured: Lit reads about 225 of 255)


def _check(results, name, ok, detail=None):
    (results["passed"] if ok else results["failed"]).append(name)
    if detail is not None:
        results["details"][name] = detail
    return ok


def section_code(markdown):
    """The ```python blocks of the doc's hand-built capture section, joined, or None without the section."""
    text = markdown.replace("\r\n", "\n")
    start = text.find("\n" + SECTION + "\n")
    if start < 0:
        return None
    end = text.find("\n### ", start + 1)
    body = text[start:end if end >= 0 else len(text)]
    return "\n".join(re.findall(r"```python\n(.*?)```", body, re.S)) or None


async def _frames(n=6):
    for _ in range(n):
        await asyncio.sleep(0.05)


def _spawn_box(actors, location, scale):
    actor = actors.spawn_actor_from_class(unreal.StaticMeshActor, location)
    actor.static_mesh_component.set_static_mesh(unreal.load_asset("/Engine/BasicShapes/Cube"))
    actor.set_actor_scale3d(scale)
    return actor


def _log_text():
    match = re.search(r'-abslog=(?:"([^"]+)"|(\S+))', unreal.SystemLibrary.get_command_line(), re.I)
    path = (match.group(1) or match.group(2)) if match else None
    try:
        with open(path, encoding="utf-8", errors="replace") as handle:
            return handle.read()
    except (OSError, TypeError):
        return None


def _depth(world, rt, normalize):
    return [c.r for c in unreal.RenderingLibrary.read_render_target_raw(world, rt, normalize)]


async def _run_recipe(code, show):
    """Run the doc's recipe with its inputs bound; return the names it binds."""
    ns = {"unreal": unreal, "asyncio": asyncio, "location": unreal.Vector(300.0, 0.0, HEIGHT),
          "rotation": unreal.Rotator(roll=0.0, pitch=-90.0, yaw=0.0), "show": show}
    compiled = compile(code, "SKILL.md recipe", "exec", flags=ast.PyCF_ALLOW_TOP_LEVEL_AWAIT)
    pending = eval(compiled, ns)
    if pending is not None:
        await pending
    return ns


async def _engine_checks(results, world, actors, floor, wall):
    cap = actors.spawn_actor_from_class(unreal.SceneCapture2D, unreal.Vector(300.0, 0.0, HEIGHT),
                                        unreal.Rotator(roll=0.0, pitch=-90.0, yaw=0.0))
    try:
        cc = cap.capture_component2d
        cc.set_editor_property("capture_every_frame", False)
        try:
            cc.set_editor_property("show_only_actors", [wall])
            refused = None
        except Exception as exc:
            refused = str(exc)
        _check(results, "engine: set_editor_property('show_only_actors') is refused on a spawned capture",
               refused is not None and "cannot be edited on templates" in refused, refused)

        # An empty show list and no explicit mode: the spawned capture renders the whole scene.
        rt16 = unreal.RenderingLibrary.create_render_target2d(world, SIZE, SIZE,
                                                              unreal.TextureRenderTargetFormat.RTF_RGBA16F)
        cc.set_editor_property("texture_target", rt16)
        cc.set_editor_property("capture_source", unreal.SceneCaptureSource.SCS_SCENE_DEPTH)
        default_mode = cc.get_editor_property("primitive_render_mode")
        cc.capture_scene()
        await _frames()
        whole = _depth(world, rt16, False)
        _check(results, "engine: with an empty show list and the default mode, the capture renders the whole scene",
               default_mode != unreal.SceneCapturePrimitiveRenderMode.PRM_USE_SHOW_ONLY_LIST
               and len(whole) == SIZE * SIZE and EMPTY not in whole and min(whole) < HEIGHT - 1.0,
               {"default mode": str(default_mode), "depths": sorted(set(whole))[:4]})
        cc.show_only_actor_components(wall)
        _check(results, "engine: show_only_actor_components(actor) switches the mode to the show-only list",
               cc.get_editor_property("primitive_render_mode")
               == unreal.SceneCapturePrimitiveRenderMode.PRM_USE_SHOW_ONLY_LIST,
               str(cc.get_editor_property("primitive_render_mode")))

        rt8 = unreal.RenderingLibrary.create_render_target2d(world, SIZE, SIZE,
                                                             unreal.TextureRenderTargetFormat.RTF_RGBA8)
        cc.set_editor_property("texture_target", rt8)
        cc.set_editor_property("capture_source", unreal.SceneCaptureSource.SCS_BASE_COLOR)
        cc.capture_scene()
        await _frames()
        px = unreal.RenderingLibrary.read_render_target(world, rt8)
        black = sum(1 for c in px if c.r == 0 and c.g == 0 and c.b == 0)
        alphas = sorted(set(c.a for c in px))
        _check(results, "engine: base colour with a show-only list: the listed wall drawn, the rest black, alpha 0",
               len(px) == SIZE * SIZE and 0 < black < len(px) and alphas == [0],
               {"black": black, "drawn": len(px) - black, "alphas": alphas[:4]})

        cc.set_editor_property("texture_target", rt16)
        cc.set_editor_property("capture_source", unreal.SceneCaptureSource.SCS_SCENE_DEPTH)
        cc.clear_show_only_components()
        cc.capture_scene()
        await _frames()
        raw, norm = _depth(world, rt16, False), _depth(world, rt16, True)
        _check(results, "engine: an empty scene-depth pass into RTF_RGBA16F reads 65504, not 0",
               len(raw) == SIZE * SIZE and set(raw) == {EMPTY}, sorted(set(raw))[:4])
        cc.show_only_actor_components(floor)
        cc.capture_scene()
        await _frames()
        raw_floor, norm_floor = _depth(world, rt16, False), _depth(world, rt16, True)
        _check(results, "engine: the floor's depth reads raw in cm (the camera height above it)",
               len(raw_floor) == SIZE * SIZE and all(abs(d - HEIGHT) <= 1.0 for d in raw_floor),
               sorted(set(raw_floor))[:4])
        _check(results, "engine: normalize=True reads 1.0 for the empty pass AND the floor alike",
               len(norm) == len(norm_floor) == SIZE * SIZE and set(norm) == {1.0} and set(norm_floor) == {1.0},
               {"empty": sorted(set(norm))[:4], "floor": sorted(set(norm_floor))[:4]})
    finally:
        actors.destroy_actor(cap)


async def _doc_checks(results, not_run, skill_path, world, actors, floor):
    with open(skill_path, encoding="utf-8") as handle:
        markdown = handle.read()
    code = section_code(markdown)
    names = ["doc: the recipe reads the floor's depth from show=[floor]",
             "doc: the recipe reads nothing (all 65504) when the listed actor is out of view",
             "doc: the recipe reads nothing (all 65504) with an empty show list",
             "doc: the recipe leaves no capture actor behind"]
    if not _check(results, "doc: the skill has the hand-built capture section with a python recipe",
                  code is not None, {"section": SECTION}):
        not_run.extend(names)
        return
    before = len(unreal.GameplayStatics.get_all_actors_of_class(world, unreal.SceneCapture2D))
    far = _spawn_box(actors, unreal.Vector(0.0, 50000.0, 0.0), unreal.Vector(1.0, 1.0, 1.0))
    for name, show, floor_expected in ((names[0], [floor], True), (names[1], [far], False), (names[2], [], False)):
        try:
            ns = await _run_recipe(code, show)
            depth, hit = ns.get("depth"), ns.get("hit")
            if floor_expected:
                ok = (isinstance(depth, list) and len(depth) > 0 and isinstance(hit, list) and len(hit) == len(depth)
                      and all(abs(d - HEIGHT) <= 1.0 for d in hit))
            else:
                ok = isinstance(depth, list) and len(depth) > 0 and set(depth) == {EMPTY} and hit == []
            _check(results, name, ok, {"pixels": len(depth or []), "values": sorted(set(depth or []))[:4],
                                       "hit": len(hit or [])})
        except Exception as exc:
            _check(results, name, False, repr(exc))
    actors.destroy_actor(far)
    after = len(unreal.GameplayStatics.get_all_actors_of_class(world, unreal.SceneCapture2D))
    _check(results, names[3], after == before, {"before": before, "after": after})


def _diff(a, b):
    """Mean absolute difference (0..255) over the RGB channels of two same-size PNGs."""
    wa, ha, ca, ra = png_tools._read_png(a)
    wb, hb, cb, rb = png_tools._read_png(b)
    if (wa, ha) != (wb, hb):
        return None
    total, count = 0, 0
    for y in range(ha):
        for x in range(wa):
            for k in range(3):
                total += abs(ra[y][x * ca + k] - rb[y][x * cb + k])
                count += 1
    return round(total / count, 2)


async def _visualisation_checks(results, not_run, world, call_tool, out_dir):
    """What the skill says about the visualisation console variables and view modes, with picture evidence."""
    cmd = unreal.SystemLibrary.execute_console_command
    get_int = unreal.SystemLibrary.get_console_variable_int_value
    get_str = unreal.SystemLibrary.get_console_variable_string_value
    vs = unreal.ViewportService
    perf = unreal.PerformanceService
    def throttling():
        reply = json.loads(perf.get_background_throttling())
        return [bool(reply.get("throttling_enabled")), bool(reply.get("delegate_override_active"))]

    def state():
        return {"r.Lumen.Visualize": get_int("r.Lumen.Visualize"),
                "r.Shadow.Virtual.Visualize": get_str("r.Shadow.Virtual.Visualize"), "view mode": vs.get_view_mode(),
                "viewport type": vs.get_viewport_info().viewport_type, "throttling": throttling()}

    start = state()
    results["details"]["visualisation start"] = start
    # Refuse, touching nothing, unless the start can be put back exactly. get_view_mode() is a label; only "lit"
    # maps one-to-one onto an enum (VMI_Lit), so the section needs a Lit perspective viewport. Throttling must be
    # the default or this service's own override: set_background_throttling(False) also installs a delegate, so
    # a setting switched off without one could not come back as it was.
    if not _check(results, "fixture: a Lit perspective viewport and restorable throttling (else nothing is touched)",
                  start["view mode"] == "lit" and start["viewport type"] == "perspective"
                  and start["throttling"] in ([True, False], [False, True]), start):
        return
    original_view_mode = "VMI_Lit"
    log = _log_text() or ""
    sm6 = 'shaderplatform="PCD3D_SM6"' in log
    lumen_vsm = get_int("r.DynamicGlobalIlluminationMethod") == 1 and get_int("r.Shadow.Virtual.Enable") == 1
    results["details"]["fixture"] = {"SM6": sm6, "Lumen and VSM": lumen_vsm}
    folder = out_dir or tempfile.mkdtemp(prefix="vibeue_vis_")
    os.makedirs(folder, exist_ok=True)
    shots = {}

    async def shot(name):
        await _frames(10)
        path = os.path.join(folder, name + ".png")
        res = vs.capture_with_view(SHOT[0], SHOT[1], 320, 180, path, 0.0, True, SHOT_EV100)
        shots[name] = path if res.success else None
        if not res.success:
            results["details"]["shot " + name] = res.error_message

    async def view_mode(mode):
        await call_tool("EditorToolset.EditorAppToolset.SetViewportViewMode", viewMode=mode)
        await _frames()

    try:
        perf.set_background_throttling(False)
        cmd(world, "r.Lumen.Visualize 3")
        three = get_int("r.Lumen.Visualize")
        cmd(world, "r.Lumen.Visualize LumenScene")
        named = get_int("r.Lumen.Visualize")
        cmd(world, "r.Lumen.Visualize 0")
        _check(results, "engine: r.Lumen.Visualize takes the mode number; a mode name sets 0",
               three == 3 and named == 0, {"3": three, "LumenScene": named})

        cmd(world, "viewmode VisualizeVirtualShadowMap")
        await _frames()
        console = vs.get_view_mode()
        _check(results, "engine: 'viewmode ...' through execute_console_command leaves the level viewport's mode",
               console == "lit", {"start": start["view mode"], "after console": console})

        picture_names = ["engine: r.Lumen.Visualize 3 alone changes the picture (SM6, Lumen)",
                         "engine: r.Shadow.Virtual.Visualize mask alone leaves the picture lit",
                         "engine: VisualizeVirtualShadowMap view mode, cvar none, no saved mode: picture stays lit",
                         "engine: the view mode plus r.Shadow.Virtual.Visualize mask changes the picture"]
        if call_tool is None:
            not_run.append("engine: EditorAppToolset.SetViewportViewMode reaches VisualizeVirtualShadowMap")
            not_run.extend(picture_names)
            return
        if not (sm6 and lumen_vsm):
            not_run.extend(picture_names)
        await shot("lit")
        await shot("lit_again")
        cmd(world, "r.Lumen.Visualize 3")
        await shot("lumen_3")
        cmd(world, "r.Lumen.Visualize 0")
        cmd(world, "r.Shadow.Virtual.Visualize mask")
        await shot("vsm_cvar_only")
        await view_mode("VMI_VisualizeVirtualShadowMap")
        tool = vs.get_view_mode()
        # get_view_mode() labels only its 9 modes and reads "unknown" for the rest; either way the viewport left
        # Lit. That it is the VSM view is shown by the picture check (view mode plus cvar changes the picture).
        _check(results, "engine: EditorAppToolset.SetViewportViewMode reaches VisualizeVirtualShadowMap",
               tool in ("visualizevirtualshadowmap", "unknown"), tool)
        await shot("vsm_cvar_and_view_mode")
        cmd(world, "r.Shadow.Virtual.Visualize none")
        await shot("vsm_view_mode_only")
        if None in shots.values():
            not_run.extend(n for n in picture_names if n not in not_run)
            return
        noise = _diff(shots["lit"], shots["lit_again"])
        floor_diff = max(3.0, 4.0 * noise)
        diffs = {name: _diff(shots["lit"], path) for name, path in shots.items() if name != "lit"}
        results["details"]["picture differences from lit (mean abs, 0..255)"] = dict(diffs, threshold=floor_diff)
        if sm6 and lumen_vsm:
            _check(results, picture_names[0], diffs["lumen_3"] > floor_diff, diffs)
            _check(results, picture_names[1], diffs["vsm_cvar_only"] <= floor_diff, diffs)
            _check(results, picture_names[2], diffs["vsm_view_mode_only"] <= floor_diff, diffs)
            _check(results, picture_names[3], diffs["vsm_cvar_and_view_mode"] > floor_diff, diffs)
    finally:
        try:
            cmd(world, "r.Lumen.Visualize {}".format(start["r.Lumen.Visualize"]))
            cmd(world, "r.Shadow.Virtual.Visualize {}".format(start["r.Shadow.Virtual.Visualize"] or '""'))
            if call_tool is not None:
                await view_mode(original_view_mode)      # the exact enum the section started from
        finally:
            perf.set_background_throttling(start["throttling"][0])   # also when the view-mode call raised
            if out_dir is None:
                shutil.rmtree(folder, ignore_errors=True)
            end = state()
            _check(results, "visualisation: cvars, view mode, viewport type and throttling (both parts) are put back",
                   end == start, {"start": start, "end": end})


async def run(skill_path, call_tool=None, out_dir=None):
    results = {"passed": [], "failed": [], "not_run": [], "details": {}}
    results["details"]["engine"] = unreal.SystemLibrary.get_engine_version()
    dirty = [str(p.get_name()) for p in unreal.EditorLoadingAndSavingUtils.get_dirty_map_packages()]
    if not _check(results, "fixture: no map has unsaved changes (the scratch level would discard them)",
                  not dirty, dirty):
        return results
    world = unreal.EditorLoadingAndSavingUtils.new_blank_map(False)
    editor_world = unreal.get_editor_subsystem(unreal.UnrealEditorSubsystem).get_editor_world()
    if not _check(results, "fixture: the scratch level opened and is the editor world",
                  world is not None and editor_world == world, {"returned": str(world), "editor": str(editor_world)}):
        return results
    actors = unreal.get_editor_subsystem(unreal.EditorActorSubsystem)
    floor = _spawn_box(actors, unreal.Vector(0.0, 0.0, -50.0), unreal.Vector(60.0, 60.0, 1.0))   # top face at 0
    wall = _spawn_box(actors, unreal.Vector(0.0, 0.0, 300.0), unreal.Vector(0.1, 30.0, 6.0))
    sun = actors.spawn_actor_from_class(unreal.DirectionalLight, unreal.Vector(0.0, 0.0, 1000.0),
                                        unreal.Rotator(roll=0.0, pitch=-45.0, yaw=0.0))
    sun.light_component.set_mobility(unreal.ComponentMobility.MOVABLE)
    await _frames(20)
    for name, section in (("engine", _engine_checks(results, world, actors, floor, wall)),
                          ("doc", _doc_checks(results, results["not_run"], skill_path, world, actors, floor)),
                          ("visualisation", _visualisation_checks(results, results["not_run"], world, call_tool,
                                                                  out_dir))):
        try:
            await section
        except Exception as exc:          # one section's failure must not hide the others
            _check(results, "{}: section raised".format(name), False, repr(exc))
    return results
