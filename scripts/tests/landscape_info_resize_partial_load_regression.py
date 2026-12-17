"""Regression check: get_landscape_info and resize_landscape on a partly loaded World Partition landscape.

Under World Partition a landscape's components live in its streaming proxies, and the engine's landscape extent
covers the loaded ones only. get_landscape_info reported num_components 0 for the landscape however much was
loaded, a resolution of the loaded part only, and 2 x 2 with nothing loaded (the empty extent's MAX_int32..
MIN_int32 wrapped). resize_landscape sized its snapshot from the loaded part, deleted the landscape and reported
success: an unloaded proxy's terrain came back as made-up values and the proxy was left behind on disk. Even with
everything loaded, the new landscape was one actor, no longer split into streaming proxies.

Now get_landscape_info counts the loaded components of the whole landscape, reports the complete resolution and
unloaded_proxy_count, resize_landscape refuses while a proxy is unloaded (changing nothing), checks every layer
before deleting, and keeps the World Partition grid.

Run from execute_python scripts (top-level await) in a DISPOSABLE editor with a renderer (-RenderOffscreen, not
-nullrhi), e.g. scripts/run_isolated_editor.py. It creates and saves a World Partition test map under
/Game/VibeUETests/, so never run it in a real project's editor. run() resizes the landscape (it does not save):
call build_fixture() again before the next run().

    import sys
    sys.path.insert(0, r"<VibeUE>/scripts/tests")
    import landscape_info_resize_partial_load_regression as t
    await t.build_fixture()   # call 1: new WP map, a 61 x 61 landscape in 4 proxies, a painted layer, a second
                              # landscape that is not split, saved
    await t.run()             # call 2 (a fresh editor): {"passed", "failed", "details"}

Checks marked "(no false alarm)" also pass on the old code. Checks marked "fixture" prove the test map has what
the other checks rely on.
"""

import asyncio

import unreal

ROOT = "/Game/VibeUETests"
MAP = ROOT + "/L_VibeUE_LandscapeInfoPartial"
LABEL = "VibeUEInfoPartialLandscape"
LAYER = "VibeUEInfoPartialGrass"
# 4 x 4 components of 15 quads, 1 section: 61 x 61 vertices; a World Partition grid of 2 components: 4 proxies of
# 2 x 2 components each, at grid cells (0,0), (1,0), (0,1), (1,1).
COMPONENTS, QUADS, SECTIONS, GRID = 4, 15, 1, 2
RES = COMPONENTS * QUADS * SECTIONS + 1
SCALE = 100.0
PAINT_PT = (4500.0, 4500.0)   # vertex 45,45, in the far proxy (cell 1,1)
MONO = "VibeUEInfoPartialMonolithic"   # a second landscape in the same level, never split into proxies
MONO_LOCATION = unreal.Vector(10000.0, 0.0, 0.0)


def height(x, y):
    """A bowl: no resample of a partial snapshot reproduces it."""
    return 4.0 * ((x - 15) ** 2 + (y - 15) ** 2)


def _check(results, name, expected, actual, message=None):
    ok = expected == actual
    (results["passed"] if ok else results["failed"]).append(name)
    results["details"][name] = {"expected": expected, "actual": actual}
    if message is not None:
        results["details"][name]["message"] = message
    return ok


def _near(a, b, tolerance=1.0):
    return abs(a - b) <= tolerance


async def _settle(frames=10):
    for _ in range(frames):
        await asyncio.sleep(0.1)


def _proxy_descs():
    descs = []
    for d in unreal.WorldPartitionBlueprintLibrary.get_actor_descs():
        cls = d.get_editor_property("native_class")
        if cls and "LandscapeStreamingProxy" in cls.get_name():
            descs.append(d)
    return descs


def _cell(desc):
    """Grid cell (x, y) of a proxy from its bounds: cells are 30 quads = 3000 units."""
    b = desc.get_editor_property("bounds")
    centre = (b.min + b.max) * 0.5
    return int(centre.x // (GRID * QUADS * SCALE)), int(centre.y // (GRID * QUADS * SCALE))


def _loaded_proxies():
    actors = unreal.get_editor_subsystem(unreal.EditorActorSubsystem).get_all_level_actors()
    return [a for a in actors if isinstance(a, unreal.LandscapeStreamingProxy)]


async def _load_only(cells):
    """Load the proxies at these grid cells, unload the rest, and let garbage collection run."""
    wpl = unreal.WorldPartitionBlueprintLibrary
    descs = _proxy_descs()
    wpl.load_actors([d.get_editor_property("guid") for d in descs if _cell(d) in cells])
    await _settle()
    unload = [d.get_editor_property("guid") for d in descs if _cell(d) not in cells]
    if unload:
        wpl.unload_actors(unload)
    await _settle()
    unreal.SystemLibrary.collect_garbage()
    await _settle()


def _info(label=LABEL):
    try:
        i = unreal.LandscapeService.get_landscape_info(label)
    except Exception as e:  # e.g. the landscape is gone: a failed check, not a crashed run
        return "raised: " + str(e)[:200]
    return {"num_components": i.num_components, "resolution": [i.resolution_x, i.resolution_y],
            "unloaded_proxy_count": getattr(i, "unloaded_proxy_count", None)}  # None: a build without the field


def _height(vx, vy, label=LABEL):
    h = unreal.LandscapeService.get_height_at_location(label, vx * SCALE, vy * SCALE)
    return [bool(h.valid), round(h.height, 2)]


def _weight(vx, vy, label=LABEL):
    for w in unreal.LandscapeService.get_layer_weights_at_location(label, vx * SCALE, vy * SCALE):
        if w.layer_name == LAYER:
            return round(w.weight, 2)
    return None


async def build_fixture():
    """New World Partition map, a 61 x 61 landscape split into 4 streaming proxies, a painted layer, saved."""
    svc = unreal.LandscapeService
    les = unreal.get_editor_subsystem(unreal.LevelEditorSubsystem)
    for path in (MAP, ROOT + "/" + LAYER):
        if unreal.EditorAssetLibrary.does_asset_exist(path):
            assert unreal.EditorAssetLibrary.delete_asset(path), "could not delete old " + path
    assert les.new_level(MAP, True), "new World Partition level failed"
    await _settle(1)
    res = svc.create_landscape(unreal.Vector(0, 0, 0), unreal.Rotator(0, 0, 0), unreal.Vector(SCALE, SCALE, SCALE),
                               SECTIONS, QUADS, COMPONENTS, COMPONENTS, LABEL, GRID)
    assert res.success, res.error_message
    assert svc.set_height_in_region(LABEL, 0, 0, RES, RES, [height(x, y) for y in range(RES) for x in range(RES)]), \
        "set_height_in_region failed"
    info = unreal.LandscapeMaterialService.create_layer_info_object(LAYER, ROOT, True)
    assert svc.add_layer(LABEL, info.asset_path), "add_layer failed"
    assert svc.paint_layer_at_location(LABEL, LAYER, PAINT_PT[0], PAINT_PT[1], 900.0, 1.0), "paint failed"
    mono = svc.create_landscape(MONO_LOCATION, unreal.Rotator(0, 0, 0), unreal.Vector(SCALE, SCALE, SCALE),
                                SECTIONS, QUADS, 2, 2, MONO, 0)
    assert mono.success, mono.error_message
    await _settle()
    assert unreal.EditorLoadingAndSavingUtils.save_dirty_packages(True, True), "save_dirty_packages failed"
    saved = svc.save_landscape(LABEL)
    assert saved.success, saved.error_message
    return {"proxies": len(_proxy_descs())}


ALL = {(0, 0), (1, 0), (0, 1), (1, 1)}
FULL_INFO = {"num_components": COMPONENTS * COMPONENTS, "resolution": [RES, RES], "unloaded_proxy_count": 0}
SAMPLES = [(0, 0), (15, 15), (45, 45), (60, 60), (30, 45)]


async def run():
    results = {"passed": [], "failed": [], "details": {}}
    les = unreal.get_editor_subsystem(unreal.LevelEditorSubsystem)
    svc = unreal.LandscapeService
    assert les.load_level(MAP), "fixture map missing (run build_fixture first)"
    await _settle()
    _check(results, "fixture: 4 streaming proxies in grid cells (0,0) (1,0) (0,1) (1,1)",
           sorted(ALL), sorted(_cell(d) for d in _proxy_descs()))

    # get_landscape_info as proxies load and unload.
    await _load_only(ALL)
    _check(results, "fixture: all loaded, 4 proxies live", 4, len(_loaded_proxies()))
    _check(results, "all loaded: get_landscape_info counts the components of every proxy", FULL_INFO, _info())
    ref = {"heights": [_height(*v) for v in SAMPLES], "weight": _weight(45, 45)}
    rows = {x.actor_label: x.num_components for x in svc.list_landscapes()}
    _check(results, "all loaded: list_landscapes keeps each streaming proxy's own component count (no false alarm)",
           [4, 4, 4, 4], sorted(n for label, n in rows.items() if label.startswith("LandscapeStreamingProxy")))
    _check(results, "fixture: the monolithic landscape is one actor of 2 x 2 components, in the same WP level",
           {"num_components": 4, "resolution": [31, 31], "unloaded_proxy_count": 0}, _info(MONO))
    _check(results, "fixture: all loaded, the bowl and the painted layer read back", [True, True],
           [all(h[0] and _near(h[1], height(*v)) for h, v in zip(ref["heights"], SAMPLES)), ref["weight"] == 1.0])

    await _load_only(ALL - {(1, 1)})
    _check(results, "far proxy unloaded: get_landscape_info counts the loaded components and the unloaded proxy",
           {"num_components": 12, "resolution": [RES, RES], "unloaded_proxy_count": 1}, _info())
    await _load_only({(0, 0), (0, 1)})
    _check(results, "+X half unloaded: get_landscape_info still reports the whole landscape's resolution",
           {"num_components": 8, "resolution": [RES, RES], "unloaded_proxy_count": 2}, _info())
    await _load_only(set())
    _check(results, "none loaded", 0, len(_loaded_proxies()))
    _check(results, "none loaded: get_landscape_info reports the whole landscape, not a wrapped empty extent",
           {"num_components": 0, "resolution": [RES, RES], "unloaded_proxy_count": 4}, _info())

    # resize_landscape refuses while partly loaded, and changes nothing.
    await _load_only(ALL - {(1, 1)})
    live_before = sorted(a.get_name() for a in _loaded_proxies())
    r = svc.resize_landscape(LABEL, COMPONENTS, COMPONENTS)
    await _settle()
    _check(results, "far proxy unloaded: resize_landscape refuses and says why",
           [False, True], [bool(r.success), "1 landscape proxy of '%s' is not loaded" % LABEL in str(r.error_message)],
           str(r.error_message))
    # Heights on the loaded proxies only: a read over the unloaded one is not this test's subject.
    _check(results, "far proxy unloaded: the refused resize changed nothing (same proxies, same terrain)",
           [live_before, 4, ref["heights"][:2]],
           [sorted(a.get_name() for a in _loaded_proxies()), len(_proxy_descs()), [_height(*v) for v in SAMPLES[:2]]])
    await _load_only(ALL)
    _check(results, "reloaded after the refused resize: every height and the painted layer unchanged",
           ref, {"heights": [_height(*v) for v in SAMPLES], "weight": _weight(45, 45)})

    # Sizes CreateLandscape would refuse: refused before the delete, so nothing is lost.
    r = svc.resize_landscape(LABEL, COMPONENTS, COMPONENTS, 8)
    await _settle()
    _check(results, "all loaded: resize_landscape with an invalid quads-per-section refuses before deleting anything",
           [False, True, 4, ref], [bool(r.success), "Invalid QuadsPerSection" in str(r.error_message),
                                   len(_loaded_proxies()),
                                   {"heights": [_height(*v) for v in SAMPLES], "weight": _weight(45, 45)}],
           str(r.error_message))

    # A landscape in the same World Partition level that was never split stays one actor.
    r = svc.resize_landscape(MONO, 3, 3)
    await _settle()
    _check(results, "resize_landscape keeps a landscape that was never split one actor (no new proxies)",
           [True, 4, {"num_components": 9, "resolution": [46, 46], "unloaded_proxy_count": 0}],
           [bool(r.success), len(_loaded_proxies()), _info(str(r.actor_label) or MONO)])

    # resize_landscape with everything loaded: same size, then twice the components.
    r = svc.resize_landscape(LABEL, COMPONENTS, COMPONENTS)
    await _settle()
    _check(results, "all loaded: resize_landscape to the same size succeeds (no false alarm)",
           [True, ""], [bool(r.success), str(r.error_message)])
    label = str(r.actor_label) or LABEL
    _check(results, "all loaded, resized: the terrain and the painted layer survive (no false alarm)", [True, True],
           [all(h[0] and _near(h[1], height(*v)) for h, v in zip([_height(*v, label=label) for v in SAMPLES], SAMPLES)),
            _weight(45, 45, label) == 1.0])
    _check(results, "all loaded, resized: still split into 4 streaming proxies (grid kept)",
           4, len(_loaded_proxies()))
    r = svc.resize_landscape(label, COMPONENTS * 2, COMPONENTS * 2)
    await _settle()
    label = str(r.actor_label) or label
    big = 2 * (RES - 1)
    _check(results, "all loaded, resized to 8 x 8 components: 16 proxies of 2 x 2 components, 121 x 121 vertices",
           [True, 16, {"num_components": 64, "resolution": [big + 1, big + 1], "unloaded_proxy_count": 0}],
           [bool(r.success), len(_loaded_proxies()), _info(label)])
    _check(results, "all loaded, resized to 8 x 8: the corners resample from the old corners",
           [[True, True], [True, True]],
           [[_height(0, 0, label)[0], _near(_height(0, 0, label)[1], height(0, 0))],
            [_height(big, big, label)[0], _near(_height(big, big, label)[1], height(60, 60))]])

    # A different component size: the grid is kept in world size (30 quads = 4 components of 7, rounded).
    r = svc.resize_landscape(label, COMPONENTS * 2, COMPONENTS * 2, 7)
    await _settle()
    label = str(r.actor_label) or label
    rows = {x.actor_label: x.num_components for x in svc.list_landscapes()}
    _check(results, "all loaded, resized to 8 x 8 components of 7 quads: 4 proxies of 4 x 4 components, 57 x 57",
           [True, [16, 16, 16, 16], {"num_components": 64, "resolution": [57, 57], "unloaded_proxy_count": 0}],
           [bool(r.success), sorted(n for lab, n in rows.items() if lab.startswith("LandscapeStreamingProxy")),
            _info(label)])
    return results
