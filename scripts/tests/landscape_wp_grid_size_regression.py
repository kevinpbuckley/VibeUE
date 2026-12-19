"""Regression check: World Partition grid sizes outside the editor's range of 1 to 16 components per proxy.

The editor's New Landscape tool offers 1 to 16 components per streaming proxy per axis (LandscapeEditorObject.h,
WorldPartitionGridSize ClampMin=1 ClampMax=16; up to 256 components per proxy), and
LandscapeEditorSubsystem.create_landscape raises outside that range (0 included) in a World Partition level. The
engine's ChangeGridSize does not validate the grid-size range. LandscapeService passed any value on:
  - create_landscape(..., world_partition_grid_size) treated a negative size as 0 (one actor, reported as success)
    and split the landscape with a size above 16. 0 is the service's own "one actor" value, not a grid size;
  - resize_landscape keeps a split landscape split with cells of about the same world size, converting the grid to
    the new component size: a smaller component size gave more than 16 components per proxy (17 from a 120-quad
    cell at 7 quads per component).
Now create_landscape refuses a size below 0 or above 16 before it spawns anything, and resize_landscape keeps
between 1 and 16 components per proxy, logging a warning once the new landscape exists when the upper limit lowered
the grid. resize_landscape also runs create_landscape's grid-size check before it deletes the old landscape, so a
grid it cannot create is refused with the landscape and its proxies untouched (the *_terrain_kept checks; reachable
only when the clamp is weakened, as in the mutation run), and a refusal logs no clamp warning (the sublevel case: a
split landscape while a level without World Partition is current).

Run from an execute_python script with top-level await in a DISPOSABLE editor with a renderer
(scripts/run_isolated_editor.py, -RenderOffscreen). It creates two levels under a new
/Game/VibeUETests/LandscapeGridSize_<ms>_<random> folder (refused if it exists), saves nothing else, then opens
/Engine/Maps/Templates/Template_Default and deletes that folder:

    import sys
    sys.path.insert(0, r"<VibeUE>/scripts/tests")
    import landscape_wp_grid_size_regression as t
    await t.run()

Saved-layout readback in a fresh process: `await t.run(keep=True)` saves the World Partition level after the
resizes and keeps the folder (details["root"]); then, in a NEW editor, `await t.verify(root)` loads that level
from disk, checks every resized landscape's proxies and deletes the folder.

Returns {"passed": [...], "failed": [...], "not_run": [...], "details": {...}}. Checks named engine_* record what
the engine's own call does and pass on the old code too; fixture_* prove the state the other checks rely on.
"""

import asyncio
import os
import re
import time
import uuid

import unreal

ROOT_RE = re.compile(r"/Game/VibeUETests/LandscapeGridSize_\d+_[0-9a-f]{8}")
SCALE = 100.0
RANGE_MSG = "is out of range"
CLAMP_MSG = "World Partition grid clamped"
# create_landscape cases: 2 x 2 components of 7 quads, 1 section (15 x 15 vertices).
CREATE_CASES = (-1, 0, 1, 16, 17)
PLAIN_CREATE_CASES = (-1, 0, 1, 17)
WP_LEVEL, PLAIN_LEVEL = "/L_GridSizeWP", "/L_GridSizePlain"

# resize_landscape cases: (tag, label, y band, old quads, old grid in components, new components x, y, new quads,
# proxy component counts after, the clamp warning line or None). Each old landscape is 1 x 1 component, one proxy.
RESIZE_CASES = (
    # 120-quad cells at 7 quads: 17.1 -> 17, above the limit -> 16 and a warning.
    ("above_16", "VibeUEGridResize17", 0.0, 15, 8, 17, 1, 7, [1, 16],
     "'VibeUEGridResize17' %s: 17 components per proxy per axis (120-quad cells at 7 quads per component) is above "
     "the limit of 16; using 16 (112-quad cells)." % CLAMP_MSG),
    # 112-quad cells at 7 quads: exactly 16, kept, no warning.
    ("16_kept", "VibeUEGridResize16", 100000.0, 7, 16, 17, 1, 7, [1, 16], None),
    # 28-quad cells at 7 quads: 4 (a grid other than 16, so a constant 16 fails).
    ("grid_4", "VibeUEGridResize4", 300000.0, 7, 4, 17, 1, 7, [1, 4, 4, 4, 4], None),
    # 7-quad cells at 15 quads: 0.47 rounds to 0 -> at least 1.
    ("below_1", "VibeUEGridResize1", 400000.0, 7, 1, 2, 1, 15, [1, 1], None),
)
BAND = 50000.0


def _check(results, name, ok, detail=None):
    (results["passed"] if ok else results["failed"]).append(name)
    results["details"][name] = detail
    return ok


async def _settle(frames=5):
    for _ in range(frames):
        await asyncio.sleep(0.1)


def _log_path():
    m = re.search(r'-abslog=(?:"([^"]+)"|(\S+))', unreal.SystemLibrary.get_command_line(), re.IGNORECASE)
    return (m.group(1) or m.group(2)) if m else None


def _count_log(needle):
    """Lines of the editor's own log containing `needle`; None when the log cannot be read."""
    path = _log_path()
    if not path or not os.path.isfile(path):
        return None
    with open(path, encoding="utf-8", errors="replace") as handle:
        return sum(1 for line in handle if needle in line)


async def _log_delta(needle, before):
    await _settle(3)   # let the log writer catch up
    after = _count_log(needle)
    return None if before is None or after is None else after - before


def _actors():
    return unreal.get_editor_subsystem(unreal.EditorActorSubsystem).get_all_level_actors()


def _landscape_actors():
    """Every landscape actor of the level: parents and streaming proxies."""
    return sorted(a.get_name() for a in _actors() if isinstance(a, unreal.LandscapeProxy))


def _labels():
    return sorted(a.get_actor_label() for a in _actors() if isinstance(a, unreal.Landscape))


def _proxy_components(y_min, y_max):
    """Component count of each streaming proxy whose location is in [y_min, y_max): one landscape's proxies."""
    return sorted(len(p.get_components_by_class(unreal.LandscapeComponent)) for p in _actors()
                  if isinstance(p, unreal.LandscapeStreamingProxy) and y_min <= p.get_actor_location().y < y_max)


def _resolution(label):
    if label not in _labels():
        return None
    info = unreal.LandscapeService.get_landscape_info(label)
    return [info.resolution_x, info.resolution_y]


def _engine_create(ls, corner, components, sections, quads, grid):
    """LandscapeEditorSubsystem.create_landscape takes the centre; returns (landscape or None, error or None)."""
    half_x = components[0] * sections * quads * SCALE / 2
    half_y = components[1] * sections * quads * SCALE / 2
    try:
        land = ls.create_landscape(unreal.Vector(corner[0] + half_x, corner[1] + half_y, 0.0), unreal.Rotator(0, 0, 0),
                                   unreal.Vector(SCALE, SCALE, SCALE), unreal.IntPoint(*components), sections, quads,
                                   None, grid)
        return land, None
    except Exception as exc:  # noqa: BLE001 - the engine's refusal is what is recorded
        return None, str(exc)


async def run_engine(results, ls):
    """The engine's own create call refuses grid sizes outside 1..16 (0 included) in a World Partition level."""
    for grid in (-1, 0, 17):
        before = _landscape_actors()
        land, err = _engine_create(ls, (0.0, -500000.0), (2, 2), 1, 7, grid)
        await _settle()
        _check(results, "engine_create_landscape_grid_%d_raises_in_world_partition" % grid,
               land is None and err is not None and ("grid size %d is out of range" % grid) in err
               and _landscape_actors() == before, err)


async def run_create(results, svc, plain):
    """LandscapeService.create_landscape with each grid size; `plain`: in a level without World Partition."""
    where = "plain" if plain else "wp"
    for i, grid in enumerate(PLAIN_CREATE_CASES if plain else CREATE_CASES):
        label = "VibeUEGridCreate_%s_%s" % (where, str(grid).replace("-", "m"))
        y = 200000.0 + i * 10000.0   # each case in its own band, so its proxies can be told apart
        needle = "ULandscapeService::CreateLandscape: WorldPartitionGridSize %d %s" % (grid, RANGE_MSG)
        before, logs = _landscape_actors(), _count_log(needle)
        name = "create_landscape_%s_grid_%d" % (where, grid)
        try:
            res = svc.create_landscape(unreal.Vector(0.0, y, 0.0), unreal.Rotator(0, 0, 0),
                                       unreal.Vector(SCALE, SCALE, SCALE), 1, 7, 2, 2, label, grid)
        except Exception as exc:  # noqa: BLE001 - a failed check, not a crashed run
            _check(results, name, False, "raised: " + repr(exc))
            continue
        await _settle()
        detail = {"success": bool(res.success), "error": str(res.error_message), "labels": _labels(),
                  "proxies": _proxy_components(y, y + 10000.0)}
        detail["range_log_lines"] = await _log_delta(needle, logs)
        detail["created"] = sorted(set(_landscape_actors()) - set(before))
        if grid < 0 or grid > 16:
            _check(results, name + "_refused_nothing_created",
                   not res.success and RANGE_MSG in str(res.error_message) and "1 to 16" in str(res.error_message)
                   and detail["created"] == [] and label not in detail["labels"]
                   and detail["range_log_lines"] == 1, detail)
        elif grid == 0:
            _check(results, name + "_one_actor_no_proxies (no false alarm)",
                   bool(res.success) and label in detail["labels"] and detail["proxies"] == []
                   and detail["range_log_lines"] == 0, detail)
        elif plain:
            # 1 is in range, but a split needs a World Partition level: refused by that check, not the range.
            _check(results, name + "_refused_not_partitioned (not the range check)",
                   not res.success and "requires a World Partition level" in str(res.error_message)
                   and RANGE_MSG not in str(res.error_message) and detail["created"] == []
                   and label not in detail["labels"] and detail["range_log_lines"] == 0, detail)
        else:
            want = [1, 1, 1, 1] if grid == 1 else [4]   # 2 x 2 components: 4 proxies of 1, or 1 proxy of all 4
            _check(results, name + "_splits (no false alarm)",
                   bool(res.success) and label in detail["labels"] and detail["proxies"] == want
                   and detail["range_log_lines"] == 0, detail)


def _resize_name(tag):
    return {"above_16": "resize_landscape_above_16: at most 16 components per proxy, with a warning",
            "16_kept": "resize_landscape_16_kept: a cell of 16 is kept, no warning (no false alarm)",
            "grid_4": "resize_landscape_grid_4: cells of 4 components (not a constant 16)",
            "below_1": "resize_landscape_below_1: at least 1 component per proxy"}[tag]


async def run_resize(results, ls, svc):
    """resize_landscape converts the grid to the new component size: between 1 and 16 components per proxy."""
    for tag, label, y, quads, grid, nx, ny, nquads, want, warning in RESIZE_CASES:
        land, err = _engine_create(ls, (0.0, y), (1, 1), 1, quads, grid)
        if land is None:
            _check(results, "fixture_resize_%s" % tag, False, err)
            results["not_run"].append(_resize_name(tag))
            continue
        land.set_actor_label(label)
        await _settle()
        _check(results, "fixture_resize_%s: one proxy of one component" % tag,
               _proxy_components(y, y + BAND) == [1], _proxy_components(y, y + BAND))
        prefix = "ULandscapeService::ResizeLandscape: '%s' %s" % (label, CLAMP_MSG)
        logs_prefix = _count_log(prefix)
        logs_full = _count_log("ULandscapeService::ResizeLandscape: " + warning) if warning else None
        actors_before, proxies_before = _landscape_actors(), _proxy_components(y, y + BAND)
        try:
            res = svc.resize_landscape(label, nx, ny, nquads, 1)
        except Exception as exc:  # noqa: BLE001
            _check(results, _resize_name(tag), False, "raised: " + repr(exc))
            results["not_run"].append("resize_landscape_%s_terrain_kept" % tag)
            continue
        await _settle()
        new_label = str(res.actor_label) or label
        kept = {"success": bool(res.success), "error": str(res.error_message), "label_present": label in _labels(),
                "landscape_actors_before": len(actors_before), "landscape_actors_after": len(_landscape_actors()),
                "proxies_before": proxies_before, "proxies_after": _proxy_components(y, y + BAND)}
        # Never a deletion without a replacement: resized, or refused with the landscape and its proxies untouched.
        _check(results, "resize_landscape_%s_terrain_kept: resized, or refused with the landscape unchanged" % tag,
               (kept["success"] and new_label in _labels())
               or (not kept["success"] and kept["label_present"] and _landscape_actors() == actors_before
                   and kept["proxies_after"] == proxies_before), kept)
        detail = {"success": bool(res.success), "error": str(res.error_message), "labels": _labels(),
                  "proxies": _proxy_components(y, y + BAND), "resolution": _resolution(new_label),
                  "clamp_log_lines": await _log_delta(prefix, logs_prefix)}
        ok = (detail["success"] and detail["proxies"] == want
              and detail["resolution"] == [nx * nquads + 1, ny * nquads + 1])
        if warning:
            detail["clamp_log_full_lines"] = await _log_delta("ULandscapeService::ResizeLandscape: " + warning,
                                                              logs_full)
            ok = ok and detail["clamp_log_lines"] == 1 and detail["clamp_log_full_lines"] == 1
        else:
            ok = ok and detail["clamp_log_lines"] == 0
        _check(results, _resize_name(tag), ok, detail)


SUB_NAME = ("resize_landscape_sublevel_refused: a non-partitioned current level refuses, landscape unchanged, "
            "no clamp warning")


async def run_sublevel_refusal(results, ls, svc, root):
    """A split landscape whose resize would be clamped (17 -> 16), while a streaming sublevel without World
    Partition is the current level: refused before anything changes, and no clamp warning for a grid never made."""
    label, y = "VibeUEGridResizeSub", 600000.0
    land, err = _engine_create(ls, (0.0, y), (1, 1), 1, 15, 8)
    if land is None:
        _check(results, "fixture_sublevel_resize", False, err)
        results["not_run"].append(SUB_NAME)
        return
    land.set_actor_label(label)
    await _settle()
    les = unreal.get_editor_subsystem(unreal.LevelEditorSubsystem)
    sub_level = unreal.EditorLevelUtils.create_new_streaming_level(unreal.LevelStreamingAlwaysLoaded,
                                                                  root + "/L_GridSizeSub", False)
    if sub_level:
        les.set_current_level_by_name("L_GridSizeSub")
    await _settle()
    current = les.get_current_level()
    if not _check(results, "fixture_sublevel_resize: one proxy, a sublevel without World Partition is current",
                  _proxy_components(y, y + BAND) == [1] and current is not None
                  and "/L_GridSizeSub." in current.get_path_name(), str(current)):
        results["not_run"].append(SUB_NAME)
        return
    prefix = "ULandscapeService::ResizeLandscape: '%s' %s" % (label, CLAMP_MSG)
    logs = _count_log(prefix)
    actors_before, proxies_before = _landscape_actors(), _proxy_components(y, y + BAND)
    try:
        res = svc.resize_landscape(label, 17, 1, 7, 1)
    except Exception as exc:  # noqa: BLE001
        _check(results, SUB_NAME, False, "raised: " + repr(exc))
        return
    finally:
        les.set_current_level_by_name(WP_LEVEL[1:])   # back to the World Partition persistent level
    await _settle()
    detail = {"success": bool(res.success), "error": str(res.error_message), "labels": _labels(),
              "landscape_actors_before": len(actors_before), "landscape_actors_after": len(_landscape_actors()),
              "proxies_before": proxies_before, "proxies_after": _proxy_components(y, y + BAND),
              "clamp_log_lines": await _log_delta(prefix, logs)}
    _check(results, SUB_NAME,
           not res.success and "current level is not partitioned" in detail["error"] and label in detail["labels"]
           and _landscape_actors() == actors_before and detail["proxies_after"] == [1]
           and detail["clamp_log_lines"] == 0, detail)


async def run_plain_resize(results, ls, svc):
    """In a level without World Partition, resize_landscape asks the service's CreateLandscape for grid 0: one
    actor, as before (no false alarm). This is the service's 0 path that every build reaches."""
    label = "VibeUEGridResizePlain"
    land, err = _engine_create(ls, (0.0, 0.0), (2, 2), 1, 7, 2)   # the grid is ignored outside World Partition
    if land is None:
        _check(results, "fixture_plain_resize", False, err)
        results["not_run"].append("resize_landscape_plain")
        return
    land.set_actor_label(label)
    await _settle()
    _check(results, "fixture_plain_resize: one actor, no streaming proxies",
           label in _labels() and _proxy_components(-1e9, 1e9) == [], _landscape_actors())
    needle = "ULandscapeService::CreateLandscape: WorldPartitionGridSize"   # the range and #394 refusals
    logs = _count_log(needle)
    try:
        res = svc.resize_landscape(label, 3, 1, 7, 1)
    except Exception as exc:  # noqa: BLE001
        _check(results, "resize_landscape_plain", False, "raised: " + repr(exc))
        return
    await _settle()
    new_label = str(res.actor_label) or label
    detail = {"success": bool(res.success), "error": str(res.error_message), "labels": _labels(),
              "proxies": _proxy_components(-1e9, 1e9), "resolution": _resolution(new_label),
              "create_error_lines": await _log_delta(needle, logs)}
    _check(results, "resize_landscape_plain: grid 0 makes one actor (no false alarm)",
           detail["success"] and new_label in detail["labels"] and detail["proxies"] == []
           and detail["resolution"] == [22, 8] and detail["create_error_lines"] == 0, detail)


async def run_level(results, root, state, plain, keep):
    les = unreal.get_editor_subsystem(unreal.LevelEditorSubsystem)
    path = root + (PLAIN_LEVEL if plain else WP_LEVEL)
    made = les.new_level(path, not plain)
    state["level_made"] = state["level_made"] or bool(made)
    if not _check(results, "fixture_%s_level" % ("plain" if plain else "world_partition"), bool(made)):
        return
    await _settle()
    ls = unreal.get_editor_subsystem(unreal.LandscapeEditorSubsystem)
    svc = unreal.LandscapeService
    if plain:
        await run_plain_resize(results, ls, svc)
    else:
        await run_engine(results, ls)
        await run_resize(results, ls, svc)
        if not keep:   # the level saved for the readback stays free of the sublevel
            await run_sublevel_refusal(results, ls, svc, root)
        else:
            results["not_run"].append(SUB_NAME + " (keep mode)")
        if keep:
            saved = unreal.EditorLoadingAndSavingUtils.save_dirty_packages(True, True)
            for case in RESIZE_CASES:
                if case[1] in _labels():
                    saved = saved and bool(svc.save_landscape(case[1]).success)
            _check(results, "fixture_saved_for_readback", bool(saved), path)
    await run_create(results, svc, plain)


async def run(keep=False):
    results = {"passed": [], "failed": [], "not_run": [], "details": {}}
    run_id = "%d_%s" % (int(time.time() * 1000), uuid.uuid4().hex[:8])
    root = "/Game/VibeUETests/LandscapeGridSize_" + run_id
    results["details"]["root"] = root
    results["details"]["log"] = _log_path()
    state = {"level_made": False}
    owned = ROOT_RE.fullmatch(root) is not None and not unreal.EditorAssetLibrary.does_directory_exist(root)
    _check(results, "fixture_folder_is_new", owned, root)
    _check(results, "fixture_editor_log_readable", _count_log(RANGE_MSG) is not None, results["details"]["log"])
    try:
        if owned:
            for plain in (False, True):
                try:
                    await run_level(results, root, state, plain, keep)
                except Exception as exc:  # noqa: BLE001 - report, then clean up
                    _check(results, "level_checks_ran_%s" % ("plain" if plain else "wp"), False, repr(exc))
    finally:
        if state["level_made"]:
            left = unreal.get_editor_subsystem(unreal.LevelEditorSubsystem).load_level(
                "/Engine/Maps/Templates/Template_Default")
            if keep:
                results["details"]["kept"] = root   # verify(root) in a new editor deletes it
            else:
                _cleanup(results, root, left)
    return results


def _cleanup(results, root, left):
    deleted = bool(left) and unreal.EditorAssetLibrary.delete_directory(root)
    gone = not unreal.EditorAssetLibrary.does_directory_exist(root)
    _check(results, "cleanup", bool(left) and bool(deleted) and gone,
           {"left_level": bool(left), "deleted": bool(deleted)})


async def verify(root):
    """Fresh editor: the World Partition level saved by run(keep=True) reads back from disk with each resized
    landscape's proxies; then the run folder is deleted."""
    results = {"passed": [], "failed": [], "not_run": [], "details": {"root": root}}
    owned = ROOT_RE.fullmatch(root or "") is not None and unreal.EditorAssetLibrary.does_directory_exist(root)
    if not _check(results, "fixture_kept_folder_exists", owned, root):
        return results
    les = unreal.get_editor_subsystem(unreal.LevelEditorSubsystem)
    try:
        loaded = les.load_level(root + WP_LEVEL)
        if _check(results, "fixture_saved_level_loads", bool(loaded), root + WP_LEVEL):
            await _settle()
            wpl = unreal.WorldPartitionBlueprintLibrary
            descs = wpl.get_actor_descs()
            proxy_descs = [d for d in descs if d.get_editor_property("native_class")
                           and "LandscapeStreamingProxy" in d.get_editor_property("native_class").get_name()]
            wpl.load_actors([d.get_editor_property("guid") for d in descs])
            await _settle(10)
            want_total = sum(len(case[8]) for case in RESIZE_CASES)
            _check(results, "readback: streaming proxy descriptors on disk = the resized proxies (none orphaned)",
                   len(proxy_descs) == want_total, {"descriptors": len(proxy_descs), "expected": want_total})
            for tag, label, y, _q, _g, nx, ny, nquads, want, _w in RESIZE_CASES:
                detail = {"proxies": _proxy_components(y, y + BAND), "resolution": _resolution(label)}
                _check(results, "readback_%s: saved proxies %s, %d x %d vertices" % (
                    tag, want, nx * nquads + 1, ny * nquads + 1),
                    detail["proxies"] == want and detail["resolution"] == [nx * nquads + 1, ny * nquads + 1], detail)
    finally:
        left = les.load_level("/Engine/Maps/Templates/Template_Default")
        _cleanup(results, root, left)
    return results
