"""Regression check: landscape reads refuse an unloaded World Partition proxy instead of returning made-up data.

Over an unloaded streaming proxy the engine's height and weight reads (FLandscapeEditDataInterface::GetHeightData,
GetWeightData) fill the missing vertices with values interpolated from loaded ones, or 0, and report nothing. The
LandscapeService readers passed those on as real: get_height_at_location returned a valid sample far below the
terrain, slope and normal read flat, layer weights 0, and analyze_terrain, get_slope_map and find_flat_areas worked
on part of the landscape and reported success. Each reader now refuses when a vertex it reads is on an unloaded
proxy (a vertex on that proxy's border counts, as in the engine's HasUnloadedComponentsInRegion); whole-landscape
reads refuse while any proxy is unloaded. Refusals return the reader's existing failure value and log the reason.

Run from execute_python scripts (top-level await) in a DISPOSABLE editor with a renderer (-RenderOffscreen, not
-nullrhi), e.g. scripts/run_isolated_editor.py. It creates and saves a World Partition test map under
/Game/VibeUETests/, so never run it in a real project's editor. run() changes nothing; it loads and unloads proxies.

    import sys
    sys.path.insert(0, r"<VibeUE>/scripts/tests")
    import landscape_read_partial_load_regression as t
    await t.build_fixture()   # call 1: new WP map, a 61 x 61 landscape in 4 proxies, a painted layer, holes, saved
    await t.run()             # call 2 (a fresh editor): {"passed", "failed", "details"}

Checks marked "(no false alarm)" also pass on the old code; they guard the refusal against firing where everything
read is loaded. Checks marked "fixture" prove the test terrain has what the other checks rely on.
"""

import asyncio
import re

import unreal

ROOT = "/Game/VibeUETests"
MAP = ROOT + "/L_VibeUE_LandscapeReadPartial"
LABEL = "VibeUEReadPartialLandscape"
LAYER = "VibeUEReadPartialGrass"
# 4 x 4 components of 15 quads, 1 section: 61 x 61 vertices; World Partition grid of 2 components: 4 proxies, each
# 30 x 30 quads. The far proxy covers vertices 30..60 x 30..60; vertex 30 is the border it shares.
COMPONENTS, QUADS, SECTIONS, GRID = 4, 15, 1, 2
RES = COMPONENTS * QUADS * SECTIONS + 1
SCALE = 100.0
FAR_PT = (4500.0, 4500.0)        # vertex 45,45: inside the far proxy
# Vertex 29,35, one vertex inside the loaded proxy next to the far one: the layer weight reads vertex 29 only (loaded),
# while the height's 2 x 2 window and the slope and normal's 3 x 3 patch reach the border vertex 30.
EDGE_PT = (2900.0, 3500.0)
NEAR_PT = (1500.0, 1500.0)       # vertex 15,15: inside a near proxy
HOLE_VERTEX = (30, 40)           # on the far proxy's border, also stored in the loaded proxy next to it
NEAR_HOLE_VERTEX = (20, 5)       # inside a near proxy, away from the other near reads
OUTSIDE_PT = (6100.0, 4500.0)    # past the landscape's +X edge: the old clamp moved it onto the far proxy (60,45)
WEIGHT_LOADED_PT = (2949.0, 3500.0)  # rounds to vertex 29 (loaded)
WEIGHT_BORDER_PT = (2951.0, 3500.0)  # rounds to vertex 30 (the far proxy's border)
FAR_RECT, NEAR_RECT, STRADDLE_RECT = (40, 40, 3, 3), (14, 14, 3, 3), (27, 27, 5, 5)
STRADDLE_RADIUS = (2800.0, 3500.0, 300.0)       # centre on a loaded proxy, square reaches vertex 31
STRADDLE_BOX = (2800.0, 2800.0, 3200.0, 3200.0)  # vertices 28..32


def height(x, y):
    """A flat corner (x, y < 12, for find_flat_areas) and a bowl elsewhere: no interpolation can reproduce it."""
    return 4.0 * (max(x - 12, 0) ** 2 + max(y - 12, 0) ** 2)


def _check(results, name, expected, actual, message=None):
    ok = expected == actual
    (results["passed"] if ok else results["failed"]).append(name)
    results["details"][name] = {"expected": expected, "actual": actual}
    if message is not None:
        results["details"][name]["message"] = message
    return ok


def _log_path():
    """This editor's log file: -abslog when given (run_isolated_editor passes it), else the project log."""
    m = re.search(r'-abslog=(?:"([^"]+)"|(\S+))', unreal.SystemLibrary.get_command_line(), re.IGNORECASE)
    if m:
        return m.group(1) or m.group(2)
    return unreal.Paths.convert_relative_path_to_full(
        unreal.Paths.project_log_dir() + unreal.SystemLibrary.get_game_name() + ".log")


async def _logged(text):
    """How many lines of this editor's log contain text, once the log writer has caught up."""
    await _settle(5)
    with open(_log_path(), encoding="utf-8", errors="replace") as fh:
        return sum(text in line for line in fh)


def _near(a, b, tolerance=1.0):
    return abs(a - b) <= tolerance


def _proxy_descs():
    descs = []
    for d in unreal.WorldPartitionBlueprintLibrary.get_actor_descs():
        cls = d.get_editor_property("native_class")
        if cls and "LandscapeStreamingProxy" in cls.get_name():
            descs.append(d)
    return descs


def _loaded_proxies():
    actors = unreal.get_editor_subsystem(unreal.EditorActorSubsystem).get_all_level_actors()
    return [a for a in actors if isinstance(a, unreal.LandscapeStreamingProxy)]


def _min_corner(desc):
    b = desc.get_editor_property("bounds")
    return b.min.x + b.min.y


async def _settle(frames=10):
    for _ in range(frames):
        await asyncio.sleep(0.1)


def _r(value, digits=2):
    if isinstance(value, float):
        return round(value, digits)
    if isinstance(value, (list, tuple)):
        return [_r(v, digits) for v in value]
    return value


def _hole_material():
    """Holes need a landscape material with a Landscape Visibility Mask in its opacity mask."""
    tools, mel = unreal.AssetToolsHelpers.get_asset_tools(), unreal.MaterialEditingLibrary
    mat = tools.create_asset("M_VibeUEReadPartialHoles", ROOT, unreal.Material, unreal.MaterialFactoryNew())
    mat.set_editor_property("blend_mode", unreal.BlendMode.BLEND_MASKED)
    mask = mel.create_material_expression(mat, unreal.MaterialExpressionLandscapeVisibilityMask, -300, 0)
    assert mel.connect_material_property(mask, "", unreal.MaterialProperty.MP_OPACITY_MASK), "mask connect failed"
    mel.recompile_material(mat)
    landscape = next(a for a in unreal.get_editor_subsystem(unreal.EditorActorSubsystem).get_all_level_actors()
                     if isinstance(a, unreal.Landscape))
    landscape.set_editor_property("landscape_material", mat)


async def build_fixture():
    """New World Partition map, a 61 x 61 landscape split into 4 streaming proxies, a painted layer, a hole, saved."""
    svc = unreal.LandscapeService
    les = unreal.get_editor_subsystem(unreal.LevelEditorSubsystem)
    for path in (MAP, ROOT + "/M_VibeUEReadPartialHoles", ROOT + "/" + LAYER):
        if unreal.EditorAssetLibrary.does_asset_exist(path):
            unreal.EditorAssetLibrary.delete_asset(path)
    assert les.new_level(MAP, True), "new World Partition level failed"
    await _settle(1)
    res = svc.create_landscape(unreal.Vector(0, 0, 0), unreal.Rotator(0, 0, 0), unreal.Vector(SCALE, SCALE, SCALE),
                               SECTIONS, QUADS, COMPONENTS, COMPONENTS, LABEL, GRID)
    assert res.success, res.error_message
    assert svc.set_height_in_region(LABEL, 0, 0, RES, RES, [height(x, y) for y in range(RES) for x in range(RES)]), \
        "set_height_in_region failed"
    info = unreal.LandscapeMaterialService.create_layer_info_object(LAYER, ROOT, True)
    assert svc.add_layer(LABEL, info.asset_path), "add_layer failed"
    assert svc.paint_layer_at_location(LABEL, LAYER, FAR_PT[0], FAR_PT[1], 900.0, 1.0), "paint failed"
    _hole_material()
    for vx, vy in (HOLE_VERTEX, NEAR_HOLE_VERTEX):
        assert svc.set_hole_at_location(LABEL, vx * SCALE, vy * SCALE, 60.0, True), "hole failed"
    await _settle()
    assert unreal.EditorLoadingAndSavingUtils.save_dirty_packages(True, True), "save_dirty_packages failed"
    saved = svc.save_landscape(LABEL)
    assert saved.success, saved.error_message
    return {"proxies": len(_proxy_descs())}


def _point(x, y):
    """Every point reader at one world location."""
    svc = unreal.LandscapeService
    h = svc.get_height_at_location(LABEL, x, y)
    n = svc.get_normal_at_location(LABEL, x, y)
    return {
        "height": [bool(h.valid), _r(h.height)],
        "weights": {w.layer_name: _r(w.weight) for w in svc.get_layer_weights_at_location(LABEL, x, y)},
        "slope": _r(svc.get_slope_at_location(LABEL, x, y)),
        "normal": _r([n.x, n.y, n.z], 3),
    }


def _region(rect):
    svc = unreal.LandscapeService
    return {"heights": _r(list(svc.get_height_in_region(LABEL, *rect))),
            "weights": _r(list(svc.get_weights_in_region(LABEL, LAYER, *rect)))}


def _analysis(*args):
    a = unreal.LandscapeService.analyze_terrain(LABEL, *args)
    return [bool(a.success), _r([a.min_height, a.max_height, a.average_height]), str(a.error_message)]


def _slope_map(*args):
    return _r(list(unreal.LandscapeService.get_slope_map(LABEL, *args)))


def _hole(vertex=HOLE_VERTEX):
    return bool(unreal.LandscapeService.get_hole_at_location(LABEL, vertex[0] * SCALE, vertex[1] * SCALE))


def _height(x, y):
    h = unreal.LandscapeService.get_height_at_location(LABEL, x, y)
    return [bool(h.valid), _r(h.height)]


def _weights(x, y):
    return {w.layer_name: _r(w.weight) for w in unreal.LandscapeService.get_layer_weights_at_location(LABEL, x, y)}


def _flat():
    return [[_r(v.x), _r(v.y)] for v in unreal.LandscapeService.find_flat_areas(LABEL, 5.0, 300.0)]


NOT_ALL = "are not all on loaded landscape proxies"
ONE_UNLOADED = "1 landscape proxy of '%s' is not loaded" % LABEL
REFUSED_POINT = {"height": [False, 0.0], "weights": {}, "slope": -1.0, "normal": [0.0, 0.0, 0.0]}
FAR_RADIUS, NEAR_RADIUS = (FAR_PT[0], FAR_PT[1], 300.0), (NEAR_PT[0], NEAR_PT[1], 300.0)
FAR_BOX = (4000.0, 4000.0, 4400.0, 4400.0)
NEAR_BOX = (1000.0, 1000.0, 1400.0, 1400.0)


async def run():
    results = {"passed": [], "failed": [], "details": {}}
    les = unreal.get_editor_subsystem(unreal.LevelEditorSubsystem)
    wpl = unreal.WorldPartitionBlueprintLibrary
    assert les.load_level(MAP), "fixture map missing (run build_fixture first)"
    await _settle()

    descs = _proxy_descs()
    _check(results, "fixture: 4 streaming proxies", 4, len(descs))
    guids = [d.get_editor_property("guid") for d in descs]
    far = max(descs, key=_min_corner)
    far_guid = far.get_editor_property("guid")
    wpl.load_actors(guids)
    await _settle()

    # Everything loaded: the reference values, and the fixture properties the checks below rely on.
    ref = {"far": _point(*FAR_PT), "edge": _point(*EDGE_PT), "near": _point(*NEAR_PT),
           "far region": _region(FAR_RECT), "near region": _region(NEAR_RECT),
           "straddle region": _region(STRADDLE_RECT), "hole": _hole(),
           "analysis whole": _analysis(), "analysis far": _analysis(*FAR_RADIUS),
           "analysis near": _analysis(*NEAR_RADIUS), "slope map near": _slope_map(*NEAR_BOX),
           "slope map whole": len(_slope_map()), "flat": _flat(), "near hole": _hole(NEAR_HOLE_VERTEX),
           "outside height": _height(*OUTSIDE_PT), "weights loaded side": _weights(*WEIGHT_LOADED_PT),
           "weights border": _weights(*WEIGHT_BORDER_PT), "analysis straddle": _analysis(*STRADDLE_RADIUS),
           "slope map straddle": _slope_map(*STRADDLE_BOX), "slope map far": _slope_map(*FAR_BOX)}
    results["details"]["reference (all loaded)"] = ref
    # Heights are stored as 16-bit steps of 1/128 unit x the Z scale (0.78 cm here), so compare within 1 cm.
    _check(results, "fixture: all loaded, the far point reads the terrain (height, painted weight, a slope)",
           [True, True, 1.0, True],
           [ref["far"]["height"][0], _near(ref["far"]["height"][1], height(45, 45)),
            ref["far"]["weights"].get(LAYER), ref["far"]["slope"] > 45.0])
    _check(results, "fixture: all loaded, the far region reads the terrain", True,
           len(ref["far region"]["heights"]) == 9 and all(
               _near(h, height(x, y)) for h, (x, y) in
               zip(ref["far region"]["heights"], [(x, y) for y in range(40, 43) for x in range(40, 43)])))
    _check(results, "fixture: all loaded, both holes read as holes", [True, True], [ref["hole"], ref["near hole"]])
    # Every baseline the refusal and no-false-alarm checks compare against is a real, successful read.
    _check(results, "fixture: all loaded, every baseline read succeeds",
           {"near height valid": True, "edge height valid": True, "outside height valid": True,
            "normals are unit vectors (far, edge, near)": [True, True, True],
            "slopes read (far, edge, near)": [True, True, True],
            "layer read at points (far, edge, near)": [True, True, True],
            "region sizes, heights and weights (far, near, straddle)": [[9, 9], [9, 9], [25, 25]],
            "far region weights painted": True,
            "analyses succeed (near, far, straddle)": [True, True, True],
            "slope map sizes (whole, near, far, straddle)": [RES * RES, 25, 25, 25],
            "layer weights read (loaded side, border)": [True, True]},
           {"near height valid": ref["near"]["height"][0], "edge height valid": ref["edge"]["height"][0],
            "outside height valid": ref["outside height"][0],
            "normals are unit vectors (far, edge, near)": [
                _near(sum(v * v for v in ref[k]["normal"]), 1.0, 0.01) for k in ("far", "edge", "near")],
            "slopes read (far, edge, near)": [ref[k]["slope"] >= 0.0 for k in ("far", "edge", "near")],
            "layer read at points (far, edge, near)": [LAYER in ref[k]["weights"] for k in ("far", "edge", "near")],
            "region sizes, heights and weights (far, near, straddle)": [
                [len(ref[k]["heights"]), len(ref[k]["weights"])]
                for k in ("far region", "near region", "straddle region")],
            "far region weights painted": len(ref["far region"]["weights"]) == 9 and min(
                ref["far region"]["weights"]) > 0.0,  # brush falloff: 0.1 to 0.6 here
            "analyses succeed (near, far, straddle)": [ref["analysis near"][0], ref["analysis far"][0],
                                                       ref["analysis straddle"][0]],
            "slope map sizes (whole, near, far, straddle)": [ref["slope map whole"], len(ref["slope map near"]),
                                                             len(ref["slope map far"]),
                                                             len(ref["slope map straddle"])],
            "layer weights read (loaded side, border)": [LAYER in ref["weights loaded side"],
                                                         LAYER in ref["weights border"]]})
    _check(results, "fixture: all loaded, analyze_terrain and find_flat_areas succeed over the whole landscape",
           [True, True, True],
           [ref["analysis whole"][0], _near(ref["analysis whole"][1][1], height(60, 60)), len(ref["flat"]) > 0])

    # Unload the far proxy and read at once, before garbage collection can remove it from memory.
    wpl.unload_actors([far_guid])
    just = {"far": _point(*FAR_PT), "analysis whole": _analysis()}
    _check(results, "just unloaded (proxy still in memory): point reads over the far proxy refuse",
           REFUSED_POINT, just["far"])
    _check(results, "just unloaded: analyze_terrain over the whole landscape refuses",
           [False, True], [just["analysis whole"][0], ONE_UNLOADED in just["analysis whole"][2]],
           just["analysis whole"][2])
    await _settle()
    far_min = far.get_editor_property("bounds").min
    still_far = [a.get_name() for a in _loaded_proxies()
                 if a.get_actor_location().x >= far_min.x - 1 and a.get_actor_location().y >= far_min.y - 1]
    _check(results, "the far proxy is the one unloaded", [3, []], [len(_loaded_proxies()), still_far])

    # Partly loaded.
    _check(results, "partly loaded: point reads over the far proxy refuse", REFUSED_POINT, _point(*FAR_PT))
    edge_expected = dict(REFUSED_POINT, weights=ref["edge"]["weights"])
    _check(results, "partly loaded: next to the far proxy, height, slope and normal (which read its border vertex) "
           "refuse; the layer weight (which does not) is unchanged", edge_expected, _point(*EDGE_PT))
    _check(results, "partly loaded: point reads over a near proxy are unchanged (no false alarm)",
           ref["near"], _point(*NEAR_PT))
    _check(results, "partly loaded: get_height_at_location past the edge, which clamps onto the far proxy, refuses",
           [False, 0.0], _height(*OUTSIDE_PT))
    _check(results, "partly loaded: layer weights 0.01 vertex either side of the far proxy's border "
           "(nearest vertex loaded: unchanged; nearest vertex on the border: refused)",
           [ref["weights loaded side"], {}], [_weights(*WEIGHT_LOADED_PT), _weights(*WEIGHT_BORDER_PT)])
    _check(results, "partly loaded: get_hole_at_location in a near proxy still finds its hole (no false alarm)",
           True, _hole(NEAR_HOLE_VERTEX))
    # Refused and wrong look alike here (the old code also returned False: the unloaded vertex reads as no hole),
    # so the log line is what tells them apart.
    hole_warnings = await _logged("ULandscapeService::GetHoleAtLocation: Vertices")
    hole = _hole()
    _check(results, "partly loaded: get_hole_at_location on the far proxy's border refuses (False, and says why)",
           [False, 1], [hole, await _logged("ULandscapeService::GetHoleAtLocation: Vertices") - hole_warnings])
    _check(results, "partly loaded: region reads over the far proxy refuse", {"heights": [], "weights": []},
           _region(FAR_RECT))
    _check(results, "partly loaded: region reads straddling the far proxy's border refuse",
           {"heights": [], "weights": []}, _region(STRADDLE_RECT))
    _check(results, "partly loaded: region reads over a near proxy are unchanged (no false alarm)",
           ref["near region"], _region(NEAR_RECT))
    whole, far_a, near_a = _analysis(), _analysis(*FAR_RADIUS), _analysis(*NEAR_RADIUS)
    _check(results, "partly loaded: analyze_terrain over the whole landscape refuses",
           [False, True], [whole[0], ONE_UNLOADED in whole[2]], whole[2])
    _check(results, "partly loaded: analyze_terrain around a far point refuses",
           [False, True], [far_a[0], NOT_ALL in far_a[2]], far_a[2])
    _check(results, "partly loaded: analyze_terrain around a near point is unchanged (no false alarm)",
           ref["analysis near"], near_a)
    straddle_a = _analysis(*STRADDLE_RADIUS)
    _check(results, "partly loaded: analyze_terrain centred on a loaded proxy, reaching the far one, refuses",
           [False, True], [straddle_a[0], NOT_ALL in straddle_a[2]], straddle_a[2])
    _check(results, "partly loaded: get_slope_map over the whole landscape refuses", [], _slope_map())
    _check(results, "partly loaded: get_slope_map over a far box refuses", [], _slope_map(*FAR_BOX))
    _check(results, "partly loaded: get_slope_map over a box straddling the far proxy's border refuses", [],
           _slope_map(*STRADDLE_BOX))
    _check(results, "partly loaded: get_slope_map over a near box is unchanged (no false alarm)",
           ref["slope map near"], _slope_map(*NEAR_BOX))
    _check(results, "partly loaded: find_flat_areas refuses", [], _flat())

    # Nothing loaded: the readers still refuse (no extent to clamp to).
    near = [g for g in guids if g != far_guid]
    wpl.unload_actors(near)
    await _settle()
    _check(results, "none loaded", 0, len(_loaded_proxies()))
    _check(results, "none loaded: point reads refuse everywhere", [REFUSED_POINT, REFUSED_POINT],
           [_point(*FAR_PT), _point(*NEAR_PT)])
    # With nothing loaded there is no extent to clamp to: the height read must still refuse, and say so, before it
    # would fall back to the engine's collision query (the check before the clamp; it also covers sparse landscapes,
    # where the loaded extent's edge can face a gap rather than an unloaded proxy).
    height_warnings = await _logged("ULandscapeService::GetHeightAtLocation: Vertices")
    none_height = _height(*NEAR_PT)
    _check(results, "none loaded: get_height_at_location refuses and says why", [[False, 0.0], 1],
           [none_height, await _logged("ULandscapeService::GetHeightAtLocation: Vertices") - height_warnings])
    none_whole = _analysis()
    _check(results, "none loaded: analyze_terrain refuses with the proxy count",
           [False, True], [none_whole[0], "4 landscape proxies of '%s' are not loaded" % LABEL in none_whole[2]],
           none_whole[2])

    # Reloaded: the same values as before (no false alarm).
    wpl.load_actors(guids)
    await _settle()
    again = {"far": _point(*FAR_PT), "edge": _point(*EDGE_PT), "far region": _region(FAR_RECT),
             "straddle region": _region(STRADDLE_RECT), "hole": _hole(), "analysis whole": _analysis(),
             "analysis far": _analysis(*FAR_RADIUS), "slope map whole": len(_slope_map()), "flat": _flat(),
             "outside height": _height(*OUTSIDE_PT), "weights border": _weights(*WEIGHT_BORDER_PT),
             "analysis straddle": _analysis(*STRADDLE_RADIUS), "slope map straddle": _slope_map(*STRADDLE_BOX)}
    _check(results, "reloaded: every reader returns the all-loaded values again (no false alarm)",
           {k: ref[k] for k in again}, again)
    return results
