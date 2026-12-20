"""Regression check for Skills/asset-management/SKILL.md: a skeletal mesh's "Built Skeletal Mesh" log line is not
proof of a (re)build, nor its absence proof of none (UE 5.9).

Writing nanite_settings back with set_editor_property runs USkeletalMesh::PostEditChangeProperty, which calls Build()
for every non-interactive change (SkeletalMesh.cpp:1581-1589). The build first asks the DDC: a hit loads the cached
render data and logs only at Verbose ("Skeletal Mesh found in DDC"); the Log-level "Built Skeletal Mesh" line is
written on a miss only (SkeletalMeshRenderData.cpp:505-551 vs 553-673). The DDC key carries the Nanite settings
(SkeletalMesh.cpp:6113-6128), so switching Nanite back to a combination this DDC has built before brings the Nanite
data back with no "Built" line. Checks (the mesh's own Nanite triangle count via
AssetDiscoveryService.mesh_summary, which finishes the build first, is the independent observation):

The cube conversion is deterministic, so the first enable would hit the DDC on any rerun. The first enable therefore
also writes a per-run Nanite target_minimum_residency_in_kb (part of the DDC key, EngineTypes.cpp:166-185; it only
sets how much of the mesh stays resident, which a one-page cube always is). That makes a first-enable DDC hit
unlikely (a random 20-bit value can repeat across runs); the test checks for a miss. The later steps keep that
value, so they ask for a combination this run has already built.

  engine_ddc_*   per step: Nanite triangles and the number of new "Built Skeletal Mesh" lines in this editor's log.

Needs a host that targets SM6 (skeletal Nanite is built only for a Nanite-capable target) and the runner's -abslog.
Run from an execute_python script (top-level await) in a DISPOSABLE editor (scripts/run_isolated_editor.py). It
creates one run-owned folder /Game/VibeUETests/SkeletalNaniteLog_<ms>_<hex> and never saves it:

    import sys
    sys.path.insert(0, r"<VibeUE>/scripts/tests")
    import skeletal_nanite_rebuild_regression as t
    res = await t.run()
    res = t.cleanup(res["folder"])       # in a SEPARATE fresh process (nothing is saved; removes any leftover files)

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
FOLDER_RE = re.compile(r"/Game/VibeUETests/SkeletalNaniteLog_\d+_[0-9a-f]{8}")
NEEDLE = "Built Skeletal Mesh"


def _new_results():
    return {"passed": [], "failed": [], "not_run": [], "details": {}}


def _check(res, name, expected, actual):
    ok = expected == actual
    (res["passed"] if ok else res["failed"]).append(name)
    res["details"][name] = {"expected": expected, "actual": actual}
    return ok


def _log_count(needle, name):
    """Lines of this editor's own log (the runner's -abslog) holding needle and name, or None when unknown."""
    m = re.search(r'-abslog=(?:"([^"]+)"|(\S+))', unreal.SystemLibrary.get_command_line(), re.I)
    if not m or not os.path.isfile(m.group(1) or m.group(2)):
        return None
    with open(m.group(1) or m.group(2), encoding="utf-8", errors="replace") as handle:
        return sum(needle in line and name in line for line in handle)


async def _flush():
    unreal.SystemLibrary.execute_console_command(None, "FLUSHLOG")
    for _ in range(4):
        await asyncio.sleep(0.1)


def _set_nanite(mesh, enabled, residency_kb=None):
    ns = mesh.get_editor_property("nanite_settings")
    ns.set_editor_property("enabled", enabled)
    if residency_kb is not None:
        ns.set_editor_property("target_minimum_residency_in_kb", residency_kb)
    mesh.set_editor_property("nanite_settings", ns)


async def run():
    res = _new_results()
    run_hex = uuid.uuid4().hex[:8]
    stamp = "SkeletalNaniteLog_%d_%s" % (int(time.time() * 1000), run_hex)
    residency_kb = 1 + int(run_hex[:5], 16)  # per-run DDC key (1..1048576 KB), see the module docstring
    folder = ROOT + "/" + stamp
    disk = os.path.join(unreal.Paths.project_content_dir(), "VibeUETests", stamp)
    if os.path.exists(disk) or unreal.EditorAssetLibrary.does_directory_exist(folder):
        raise RuntimeError("run folder already exists: " + folder)
    res["folder"] = folder
    sm = unreal.EditorAssetLibrary.duplicate_asset("/Engine/BasicShapes/Cube", folder + "/SM_Cube")
    opt = unreal.SkeletalMeshConversionOptions()
    opt.set_editor_property("destination_path", folder)
    out = unreal.get_editor_subsystem(unreal.SkeletalMeshConversionSubsystem).convert_static_mesh_to_skeletal_mesh(
        sm, opt)
    path = out.skeletal_mesh[len("/All"):] if out.skeletal_mesh.startswith("/All/") else out.skeletal_mesh
    mesh = unreal.load_asset(path)
    if not _check(res, "fixture: skeletal mesh converted from a cube", True, mesh is not None):
        res["not_run"].append("engine_ddc")
        return res
    name = mesh.get_path_name()
    await _flush()
    if not _check(res, "fixture: this editor's log is readable", True, _log_count(NEEDLE, name) is not None):
        res["not_run"].append("engine_ddc")
        return res

    steps = []

    async def step(label, enabled, residency=None):
        n0 = _log_count(NEEDLE, name)
        _set_nanite(mesh, enabled, residency)
        s = unreal.AssetDiscoveryService.mesh_summary(path)
        await _flush()
        steps.append({"step": label, "nanite_enabled": bool(s.nanite), "nanite_triangles": int(s.nanite_triangles),
                      "residency_kb": int(mesh.get_editor_property("nanite_settings").get_editor_property(
                          "target_minimum_residency_in_kb")),
                      "new_built_lines": _log_count(NEEDLE, name) - n0})
        return steps[-1]

    res["details"]["residency_kb"] = residency_kb
    first_on = await step("1 enable (per-run residency)", True, residency_kb)
    off = await step("2 disable", False)
    again_on = await step("3 enable again", True)
    same = await step("4 write the same settings again", True)
    res["details"]["steps"] = steps
    _check(res, "fixture: the first enable builds Nanite data", True, first_on["nanite_triangles"] > 0)
    _check(res, "fixture: the first enable (a per-run DDC key) logs 'Built Skeletal Mesh'", True,
           first_on["new_built_lines"] > 0 and all(st["residency_kb"] == residency_kb for st in steps))
    _check(res, "engine_ddc: disabling drops the Nanite data", 0, off["nanite_triangles"])
    _check(res, "engine_ddc: enabling again restores the Nanite data", first_on["nanite_triangles"],
           again_on["nanite_triangles"])
    _check(res, "engine_ddc: ... and logs no 'Built Skeletal Mesh' line (served from the DDC)", 0,
           again_on["new_built_lines"])
    _check(res, "engine_ddc: writing unchanged settings logs no 'Built Skeletal Mesh' line", 0,
           same["new_built_lines"])
    return res


def cleanup(folder):
    """Remove leftovers of the run folder in a SEPARATE fresh process (SkeletalNaniteLog_<ms>_<hex> only)."""
    res = _new_results()
    if not FOLDER_RE.fullmatch(folder):
        raise ValueError("refusing to clean " + folder)
    disk = os.path.join(unreal.Paths.project_content_dir(), "VibeUETests", folder.rsplit("/", 1)[-1])
    if os.path.isdir(disk):
        shutil.rmtree(disk, ignore_errors=True)
    _check(res, "run folder absent", False, os.path.exists(disk))
    return res
