"""Regression check: whole-landscape file I/O refuses a World Partition landscape that is only partly loaded.

ULandscapeInfo::GetLandscapeExtent covers the registered proxies only, so with one proxy unloaded export_heightmap
wrote a full-size file whose unloaded part was not exported, import_heightmap wrote the loaded part only, and
diff_heightmap and the weight-map calls sized themselves from that part, all reporting success. They now refuse,
saying how many proxies are not loaded; import_heightmap_region refuses only when its own rectangle touches an
unloaded proxy (or when it is given a whole-landscape expected_baseline).

Run from execute_python scripts (top-level await) in a DISPOSABLE editor with a renderer (-RenderOffscreen, not
-nullrhi: the edit-layer merge needs the GPU), e.g. scripts/run_isolated_editor.py. It creates and saves a World
Partition test map under /Game/VibeUETests/, so never run it in a real project's editor. run() edits heights
without saving: start each run() in a fresh editor.

    import sys
    sys.path.insert(0, r"<VibeUE>/scripts/tests")
    import landscape_io_partial_load_regression as t
    await t.build_fixture()   # call 1: new WP map, a 61 x 61 landscape in 4 proxies, a painted layer, saved
    await t.run()             # call 2 (a fresh editor): {"passed", "failed", "details"}

Checks marked "(no false alarm)" also pass on the old code; they guard the refusal against firing when the
whole landscape, or the region written, is loaded.
"""

import asyncio
import os
import struct
import zlib

import unreal

ROOT = "/Game/VibeUETests"
MAP = ROOT + "/L_VibeUE_LandscapeIOPartial"
LABEL = "VibeUEPartialLoadLandscape"
LAYER = "VibeUEPartialLoadGrass"
# 4 x 4 components of 15 quads, 1 section: 61 x 61 vertices; World Partition grid of 2 components: 4 proxies,
# each 30 x 30 quads; the far proxy covers vertices 30..60 x 30..60.
COMPONENTS, QUADS, SECTIONS, GRID = 4, 15, 1, 2
RES = COMPONENTS * QUADS * SECTIONS + 1
FAR = 30           # first vertex of the far proxy on each axis
REGION = 10        # side of the region file, in vertices
ONE_UNLOADED = "1 landscape proxy of '%s' is not loaded" % LABEL


def _out_dir():
    path = os.path.join(unreal.Paths.project_saved_dir(), "VibeUE", "Tests", "LandscapeIOPartial")
    os.makedirs(path, exist_ok=True)
    return path


def _write_png(path, width, height, value, depth=16):
    """A greyscale PNG (16- or 8-bit), every pixel `value`."""
    pixel = struct.pack(">H", value) if depth == 16 else struct.pack("B", value)
    row = b"\x00" + pixel * width
    def chunk(kind, data):
        return struct.pack(">I", len(data)) + kind + data + struct.pack(">I", zlib.crc32(kind + data) & 0xFFFFFFFF)
    png = (b"\x89PNG\r\n\x1a\n" + chunk(b"IHDR", struct.pack(">IIBBBBB", width, height, depth, 0, 0, 0, 0))
           + chunk(b"IDAT", zlib.compress(row * height)) + chunk(b"IEND", b""))
    with open(path, "wb") as f:
        f.write(png)


def _read(path):
    with open(path, "rb") as f:
        return f.read()


def _check(results, name, expected, actual, message=None):
    ok = expected == actual
    (results["passed"] if ok else results["failed"]).append(name)
    results["details"][name] = {"expected": expected, "actual": actual}
    if message is not None:
        results["details"][name]["message"] = message
    return ok


def _refusal(results, name, result, says=ONE_UNLOADED):
    """Check that a result struct failed with a message containing `says`."""
    message = str(result.error_message)
    return _check(results, name, [False, True], [bool(result.success), says in message], message)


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


def _dims(svc, path):
    d = svc.get_heightmap_dimensions(path)
    return [d.width, d.height] if d.success else [None, None]


async def _settle(frames=10):
    for _ in range(frames):
        await asyncio.sleep(0.1)


async def build_fixture():
    """New World Partition map, a 61 x 61 landscape split into 4 streaming proxies, a painted layer, saved."""
    svc = unreal.LandscapeService
    les = unreal.get_editor_subsystem(unreal.LevelEditorSubsystem)
    if unreal.EditorAssetLibrary.does_asset_exist(MAP):
        unreal.EditorAssetLibrary.delete_asset(MAP)
    assert les.new_level(MAP, True), "new World Partition level failed"
    await _settle(1)
    res = svc.create_landscape(unreal.Vector(0, 0, 0), unreal.Rotator(0, 0, 0), unreal.Vector(100, 100, 100),
                               SECTIONS, QUADS, COMPONENTS, COMPONENTS, LABEL, GRID)
    assert res.success, res.error_message
    heights = [13.0 * x - 7.5 * y for y in range(RES) for x in range(RES)]
    assert svc.set_height_in_region(LABEL, 0, 0, RES, RES, heights), "set_height_in_region failed"
    info = unreal.LandscapeMaterialService.create_layer_info_object(LAYER, ROOT, True)
    svc.add_layer(LABEL, info.asset_path)
    assert svc.paint_layer_at_location(LABEL, LAYER, 1500.0, 1500.0, 900.0, 1.0), "paint failed"
    await _settle()
    unreal.EditorLoadingAndSavingUtils.save_dirty_packages(True, True)
    svc.save_landscape(LABEL)
    return {"proxies": len(_proxy_descs())}


async def run():
    results = {"passed": [], "failed": [], "details": {}}
    svc = unreal.LandscapeService
    les = unreal.get_editor_subsystem(unreal.LevelEditorSubsystem)
    wpl = unreal.WorldPartitionBlueprintLibrary
    assert les.load_level(MAP), "fixture map missing (run build_fixture first)"
    await _settle()
    out = _out_dir()
    full, weight, weight_after = (os.path.join(out, n) for n in ("full.png", "weight.png", "weight_after.png"))
    partial, weight_partial = os.path.join(out, "partial.png"), os.path.join(out, "weight_partial.png")
    raised, region, solid = (os.path.join(out, n) for n in ("raised.png", "region.png", "solid_weight.png"))
    for path in (full, weight, weight_after, partial, weight_partial):
        if os.path.exists(path):
            os.remove(path)
    _write_png(raised, RES, RES, 40000)
    _write_png(region, REGION, REGION, 45000)
    _write_png(solid, RES, RES, 255, depth=8)

    descs = _proxy_descs()
    _check(results, "fixture: 4 streaming proxies", 4, len(descs))
    guids = [d.get_editor_property("guid") for d in descs]
    far = max(descs, key=_min_corner)
    wpl.load_actors(guids)
    await _settle()

    # Everything loaded: the reference files (no false alarm).
    _check(results, "all loaded: export_heightmap writes the whole landscape (no false alarm)",
           [True, RES, RES], [bool(svc.export_heightmap(LABEL, full))] + _dims(svc, full))
    exported = svc.export_weight_map(LABEL, LAYER, weight)
    _check(results, "all loaded: export_weight_map succeeds (no false alarm)", True, bool(exported.success),
           str(exported.error_message))

    # Unload the far proxy and call at once, before garbage collection can remove it from memory.
    wpl.unload_actors([far.get_editor_property("guid")])
    ok = bool(svc.export_heightmap(LABEL, partial))
    _check(results, "just unloaded (proxy still in memory): export_heightmap refuses and writes no file",
           [False, False], [ok, os.path.exists(partial)])
    if os.path.exists(partial):
        os.remove(partial)
    await _settle()
    far_min = far.get_editor_property("bounds").min
    still_far = [a.get_name() for a in _loaded_proxies()
                 if a.get_actor_location().x >= far_min.x - 1 and a.get_actor_location().y >= far_min.y - 1]
    _check(results, "the far proxy is the one unloaded", [3, []], [len(_loaded_proxies()), still_far])

    # Read-only calls first, then nothing loaded, then the writes: on the old code the writes go through and
    # leave the proxies modified, and World Partition does not unload modified actors.
    ok = bool(svc.export_heightmap(LABEL, partial))
    _check(results, "partly loaded: export_heightmap refuses and writes no file",
           [False, False], [ok, os.path.exists(partial)])
    results["details"]["partly loaded: export_heightmap refuses and writes no file"]["file size"] = (
        _dims(svc, partial) if os.path.exists(partial) else None)
    _refusal(results, "partly loaded: diff_heightmap refuses", svc.diff_heightmap(LABEL, full))
    exp = svc.export_weight_map(LABEL, LAYER, weight_partial)
    _refusal(results, "partly loaded: export_weight_map refuses", exp)
    _check(results, "partly loaded: export_weight_map writes no file", False, os.path.exists(weight_partial))

    # Nothing loaded: still the clear refusal, not "Failed to get landscape extent". Then back to three loaded.
    near = [g for g in guids if g != far.get_editor_property("guid")]
    wpl.unload_actors(near)
    await _settle()
    _check(results, "none loaded", 0, len(_loaded_proxies()))
    _refusal(results, "none loaded: export_weight_map refuses", svc.export_weight_map(LABEL, LAYER, weight_partial),
             "4 landscape proxies of '%s' are not loaded" % LABEL)
    _refusal(results, "none loaded: import_heightmap_region refuses", svc.import_heightmap_region(LABEL, region, 2, 2),
             "is not loaded")
    wpl.load_actors(near)
    await _settle()

    # Writes (the baseline case first: on the old code a write before it would break the baseline).
    _refusal(results, "partly loaded: import_heightmap_region with a whole-landscape baseline refuses",
             svc.import_heightmap_region(LABEL, region, 2, 2, full))
    _refusal(results, "partly loaded: import_heightmap refuses", svc.import_heightmap(LABEL, raised))
    _refusal(results, "partly loaded: import_heightmap_region over the unloaded proxy refuses",
             svc.import_heightmap_region(LABEL, region, 40, 40), "is not loaded")
    _refusal(results, "partly loaded: import_heightmap_region touching the unloaded proxy's border refuses",
             svc.import_heightmap_region(LABEL, region, FAR - REGION + 1, FAR - REGION + 1), "is not loaded")
    _refusal(results, "partly loaded: import_weight_map refuses", svc.import_weight_map(LABEL, LAYER, solid))
    # One vertex short of the unloaded proxy's border (FAR - REGION .. FAR - 1): allowed.
    inside = svc.import_heightmap_region(LABEL, region, FAR - REGION, FAR - REGION)
    _check(results, "partly loaded: import_heightmap_region next to the unloaded proxy succeeds (no false alarm)", True,
           bool(inside.success), str(inside.error_message))
    await _settle()

    # Reload: only the region written above may differ, and the weights are unchanged.
    wpl.load_actors(guids)
    await _settle()
    diff = svc.diff_heightmap(LABEL, full, 0)
    _check(results, "reloaded: only the loaded region import changed heights",
           [True, REGION * REGION, [FAR - REGION, FAR - REGION, FAR - 1, FAR - 1]],
           [bool(diff.success), diff.num_different, [diff.min_x, diff.min_y, diff.max_x, diff.max_y]])
    svc.export_weight_map(LABEL, LAYER, weight_after)
    _check(results, "reloaded: the refused weight import changed no weights", True,
           os.path.exists(weight_after) and _read(weight_after) == _read(weight))

    # Everything loaded: the imports run (no false alarm).
    imp = svc.import_weight_map(LABEL, LAYER, solid)
    await _settle()
    if os.path.exists(weight_after):
        os.remove(weight_after)
    svc.export_weight_map(LABEL, LAYER, weight_after)
    _check(results, "all loaded: import_weight_map succeeds and changes the weights (no false alarm)", [True, True],
           [bool(imp.success), os.path.exists(weight_after) and _read(weight_after) != _read(weight)],
           str(imp.error_message))
    _check(results, "all loaded: import_heightmap succeeds (no false alarm)", True,
           bool(svc.import_heightmap(LABEL, raised).success))
    await _settle()
    after = svc.diff_heightmap(LABEL, raised, 0)
    _check(results, "all loaded: the import reached every vertex (no false alarm)", [True, 0],
           [bool(after.success), after.num_different])
    return results
