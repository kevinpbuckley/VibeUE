"""Regression check: UVMappingService.pack_vertex_colors_to_uvs keeps skeletal vertex colours for Nanite.

UE 5.9 builds Nanite skeletal meshes without vertex colours (SkeletalMeshBuilder.cpp leaves the colour stream out,
so a material's VertexColor node reads white) but keeps every UV channel. pack_vertex_colors_to_uvs copies each
vertex instance's colour into two UV channels (R,G and B,A) of the mesh description, as the bytes the non-Nanite
build stores (rounded, no sRGB conversion, byte / 255), and requests a rebuild (PostEditChange). A LOD whose
colours are all opaque black (0, 0, 0, 1) is one the engine builds white (it treats it as having no colours), so
white is packed there (only triangle corners count, as in the engine's build). LODs the engine regenerates from
another LOD (reduction with BaseLOD below them) are skipped or refused, even when they still hold a mesh
description or are not reduced yet. Not reached by these fixtures: a reduced LOD that retains a mesh description,
a LOD with such reduction settings that is not reduced yet (copy_mesh_to_skeletal_mesh resets a LOD to inline
reduction, and SetLODProperties regenerates it at once), and a vertex instance no triangle uses (GeometryScript
writes one vertex instance per triangle corner).

Ground truth comes from the engine, not from the code under test:
  * fixture colours are known bytes: each cube corner gets fixed RGBA bytes plus a fraction (0.3 or 0.6 of a
    byte) so rounding, flooring and sRGB conversion all give different results;
  * the render data of the same mesh (the Nanite fallback, built by the engine) keeps the colour stream: every
    packed UV must equal that vertex's engine-built colour byte / 255.
Checks named "engine_*" record what the engine does and pass on the old code too: a skeletal build keeps at most
4 UV channels (MAX_TEXCOORDS), and the render data's colours are the rounded bytes.

Needs a project whose Windows target includes SM6 (Nanite builds) and the GeometryScripting plugin (fixtures).
Run in a DISPOSABLE editor (scripts/run_isolated_editor.py); it creates
/Game/VibeUETests/SkelVertexColorUV/Run<ms>_<hex>:

    import sys
    sys.path.insert(0, r"<VibeUE>/scripts/tests")
    import skeletal_vertex_color_uv_regression as t
    res = await t.run()                # full editor: fixtures, calls, saves the folder
    res = t.verify(res["details"]["folder"])   # fresh commandlet: reads the saved meshes back, then deletes the folder

Returns {"passed": [...], "failed": [...], "not_run": [...], "details": {...}}.
"""

import asyncio
import os
import re
import time

import unreal

ROOT = "/Game/VibeUETests/SkelVertexColorUV"
RUN_RE = re.compile(r"^/Game/VibeUETests/SkelVertexColorUV/Run\d+_[0-9a-f]{8}$")
GS = unreal.GeometryScript_AssetUtils
Q = unreal.GeometryScript_MeshQueries
FAIL_LINE = "UVMappingService failure on "
UV_TOL_SOURCE = 1e-6
UV_TOL_RENDER = 1e-3   # render data stores half-float UVs; one colour byte is 1/255 = 0.0039
UV_TOL_GENERATED = 0.1  # mean difference allowed on a generated LOD (measured 0.061; swapped pairs 0.189)


def _check(results, name, ok, detail=None):
    (results["passed"] if ok else results["failed"]).append(name)
    if detail is not None:
        results["details"][name] = detail


def _new_results(folder):
    return {"passed": [], "failed": [], "not_run": [], "details": {"folder": folder}}


# ------------------------------------------------------------------ fixture colours


def _corner(p):
    return int(p.x > 0) + 2 * int(p.y > 0) + 4 * int(p.z > 0)


def corner_bytes(k):
    """The RGBA bytes the non-Nanite build stores for a corner: R and B carry +0.3 (rounds down), G +0.6
    (rounds up), A is exact."""
    return 10 + 30 * k, 200 - 20 * k + 1, (37 * k) % 256, 255 - 17 * k


def _corner_linear(k):
    """The linear colour the mesh description holds for a corner (before rounding)."""
    return (10 + 30 * k + 0.3) / 255.0, (200 - 20 * k + 0.6) / 255.0, ((37 * k) % 256 + 0.3) / 255.0, \
        (255 - 17 * k) / 255.0


def _l2s(x):
    # LinearColors::LinearToSRGB (GeometryCore ColorConstants.h). copy_mesh_to_skeletal_mesh applies the inverse
    # (bTransformVtxColorsSRGBToLinear), so the mesh description gets the linear value back.
    return x * 12.92 if x <= 0.0031308 else 1.055 * x ** (1.0 / 2.4) - 0.055


# ------------------------------------------------------------------ mesh reads (GeometryScript)


def read_mesh(mesh, render, lod=0):
    """Every triangle corner of a LOD: {"pos", "corner", "uv": [(u, v) per set], "col": (r, g, b, a) or None}.
    render=True reads the engine-built render data, False the mesh description (source model)."""
    dm = unreal.new_object(unreal.DynamicMesh)
    req = unreal.GeometryScriptMeshReadLOD()
    req.set_editor_property("lod_type", unreal.GeometryScriptLODType.RENDER_DATA if render
                            else unreal.GeometryScriptLODType.SOURCE_MODEL)
    req.set_editor_property("lod_index", lod)
    dm, outcome = GS.copy_mesh_from_skeletal_mesh(mesh, dm, unreal.GeometryScriptCopyMeshFromAssetOptions(), req)
    if outcome != unreal.GeometryScriptOutcomePins.SUCCESS:
        return None
    sets = Q.get_num_uv_sets(dm)
    has_col = Q.get_has_vertex_colors(dm)
    corners = []
    for t in range(Q.get_num_triangle_i_ds(dm)):
        pos = Q.get_triangle_positions(dm, t)
        uvs = [Q.get_triangle_u_vs(dm, s, t) for s in range(sets)]
        col = Q.get_triangle_vertex_colors(dm, t) if has_col else None
        for i in range(3):
            p = pos[1 + i]
            corners.append({"pos": (round(p.x, 3), round(p.y, 3), round(p.z, 3)), "corner": _corner(p),
                            "uv": [(uv[i].x, uv[i].y) for uv in uvs],
                            "col": None if col is None else (col[1 + i].r, col[1 + i].g, col[1 + i].b, col[1 + i].a)})
    return {"sets": sets, "corners": corners}


def _uv_snapshot(mesh):
    """Source and render UVs of every LOD, for "nothing changed" checks."""
    lods = unreal.SkeletalMeshEditorSubsystem.get_lod_count(mesh)
    snap = []
    for lod in range(lods):
        for render in (False, True):
            r = read_mesh(mesh, render, lod)
            snap.append(None if r is None else (r["sets"], [c["uv"] for c in r["corners"]]))
    return snap


def packed_errors(read, rg, ba, tol, truth="table"):
    """Compare packed channels with the truth for every corner; returns a list of mismatches (empty = all match).
    truth="table" uses the fixture's known bytes, truth="render" the engine-built colour of that corner."""
    bad = []
    if read is None or not read["corners"]:
        return ["no corners read"]
    for c in read["corners"]:
        if truth == "render":
            if c["col"] is None:
                return ["render data has no colours"]
            want = c["col"]
        else:
            want = tuple(b / 255.0 for b in corner_bytes(c["corner"]))
        for ch, pair in ((rg, (want[0], want[1])), (ba, (want[2], want[3]))):
            if ch < 0:
                continue
            if ch >= read["sets"]:
                bad.append({"pos": c["pos"], "missing": "UV%d" % ch, "sets": read["sets"]})
                continue
            got = c["uv"][ch]
            if abs(got[0] - pair[0]) > tol or abs(got[1] - pair[1]) > tol:
                bad.append({"pos": c["pos"], "ch": ch, "got": got, "want": pair})
    return bad[:6]


def _white_errors(read, rg, ba):
    """Packed channels hold white (1, 1) on every corner."""
    if read is None or not read["corners"]:
        return ["no corners read"]
    bad = [(c["pos"], ch, c["uv"][ch]) if ch < read["sets"] else (c["pos"], "missing UV%d" % ch)
           for c in read["corners"] for ch in (rg, ba)
           if ch >= read["sets"] or max(abs(x - 1.0) for x in c["uv"][ch]) > UV_TOL_RENDER]
    return bad[:6]


def _generated_match(read, rg, ba):
    """How closely a generated LOD's packed UVs follow its own engine-built colours: mean absolute difference
    with the pairs in place and with the pairs swapped (RG against B, A), or None when unreadable. Reduction
    interpolates UVs and colours separately, so single corners differ by several bytes; packed values must still
    follow their own pair far closer than the other one."""
    if read is None or not read["corners"] or max(rg, ba) >= read["sets"] or read["corners"][0]["col"] is None:
        return None
    own, swapped, n = 0.0, 0.0, 0
    for c in read["corners"]:
        col, a, b = c["col"], c["uv"][rg], c["uv"][ba]
        own += abs(a[0] - col[0]) + abs(a[1] - col[1]) + abs(b[0] - col[2]) + abs(b[1] - col[3])
        swapped += abs(a[0] - col[2]) + abs(a[1] - col[3]) + abs(b[0] - col[0]) + abs(b[1] - col[1])
        n += 4
    return round(own / n, 4), round(swapped / n, 4)


def _marker_errors(read, ch, value):
    """Channel ch holds the fixture's marker (value, triangle * 0.01) on every corner."""
    if read is None or ch >= read["sets"]:
        return ["UV%d missing" % ch]
    bad = [c["uv"][ch] for c in read["corners"] if abs(c["uv"][ch][0] - value) > UV_TOL_RENDER]
    return bad[:4]


# ------------------------------------------------------------------ fixtures


def _skeletal_cube(folder, name):
    sm = unreal.EditorAssetLibrary.duplicate_asset("/Engine/BasicShapes/Cube", folder + "/SM_" + name)
    opt = unreal.SkeletalMeshConversionOptions()
    opt.set_editor_property("destination_path", folder)
    res = unreal.get_editor_subsystem(unreal.SkeletalMeshConversionSubsystem).convert_static_mesh_to_skeletal_mesh(
        sm, opt)
    path = res.skeletal_mesh[len("/All"):] if res.skeletal_mesh.startswith("/All/") else res.skeletal_mesh
    mesh = unreal.load_asset(path)
    assert mesh is not None, "converting %s to a skeletal mesh failed" % name
    return mesh


def _coloured_dynamic_mesh(mesh, uv_sets, white=False, black=False):
    """The mesh's LOD 0 as a DynamicMesh with the fixture colours (or all white, or all opaque black) and uv_sets
    channels; channel s >= 1 holds the marker (0.1 * s, triangle * 0.01)."""
    dm = unreal.new_object(unreal.DynamicMesh)
    dm, _ = GS.copy_mesh_from_skeletal_mesh(mesh, dm, unreal.GeometryScriptCopyMeshFromAssetOptions(),
                                           unreal.GeometryScriptMeshReadLOD())
    gv = Q.get_all_vertex_positions(dm, False)
    plist = [x for x in (gv if isinstance(gv, tuple) else (gv,)) if isinstance(x, unreal.GeometryScriptVectorList)][0]
    cols = []
    for p in unreal.GeometryScript_List.convert_vector_list_to_array(plist):
        r, g, b, a = (1.0, 1.0, 1.0, 1.0) if white else (0.0, 0.0, 0.0, 1.0) if black else \
            _corner_linear(_corner(p))
        cols.append(unreal.LinearColor(_l2s(r), _l2s(g), _l2s(b), a))
    unreal.GeometryScript_VertexColors.set_mesh_per_vertex_colors(
        dm, unreal.GeometryScript_List.convert_array_to_color_list(cols))
    unreal.GeometryScript_UVs.set_num_uv_sets(dm, uv_sets)
    for s in range(1, uv_sets):
        for t in range(Q.get_num_triangle_i_ds(dm)):
            uvt = unreal.GeometryScriptUVTriangle()
            for k in ("uv0", "uv1", "uv2"):
                uvt.set_editor_property(k, unreal.Vector2D(0.1 * s, 0.01 * t))
            unreal.GeometryScript_UVs.set_mesh_triangle_u_vs(dm, s, t, uvt, True)
    return dm


def _write_lod(dm, mesh, lod):
    wl = unreal.GeometryScriptMeshWriteLOD()
    wl.set_editor_property("lod_index", lod)
    _, outcome = GS.copy_mesh_to_skeletal_mesh(dm, mesh, unreal.GeometryScriptCopyMeshToAssetOptions(), wl)
    return outcome == unreal.GeometryScriptOutcomePins.SUCCESS


def _set_nanite(mesh, enabled):
    ns = mesh.get_editor_property("nanite_settings")
    ns.set_editor_property("enabled", enabled)
    mesh.set_editor_property("nanite_settings", ns)


def coloured_skeletal(folder, name, uv_sets=1, lods=1, nanite=True, white=False, black_lods=(), lod_sets=None):
    """A skeletal cube whose mesh description holds the fixture colours. All white is what the engine treats as
    no vertex colours (copy_mesh_to_skeletal_mesh clears HasVertexColors when every colour is white). LODs in
    black_lods get all opaque black colours; lod_sets maps a LOD to its own channel count."""
    mesh = _skeletal_cube(folder, name)
    lod_sets = lod_sets or {}

    def dm_for(lod):
        return _coloured_dynamic_mesh(mesh, lod_sets.get(lod, uv_sets), white, lod in black_lods)
    lod0 = dm_for(0)
    ok = _write_lod(lod0, mesh, 0)
    if lods > 1:
        unreal.get_editor_subsystem(unreal.SkeletalMeshEditorSubsystem).regenerate_lod(mesh, lods, False, False)
        for lod in range(1, lods):
            ok = _write_lod(dm_for(lod) if (lod in black_lods or lod in lod_sets) else lod0, mesh, lod) and ok
    if nanite:
        _set_nanite(mesh, True)
    assert ok, "writing the fixture mesh %s failed" % name
    return mesh


def tags(mesh):
    """Registry tags computed from the loaded mesh; read after a render-data read (the build has finished)."""
    ad = unreal.AssetRegistryHelpers.get_asset_registry().get_asset_by_object_path(mesh.get_path_name(), False)
    out = {}
    for key in ("NaniteEnabled", "NaniteTriangles"):
        value = ad.get_tag_value(key)
        out[key] = None if value is None else str(value)
    return out


def nanite_built(mesh):
    t = tags(mesh)
    try:
        return t["NaniteEnabled"] == "True" and int(t["NaniteTriangles"]) > 0, t
    except (TypeError, ValueError):
        return False, t


def _pkg(mesh):
    return mesh.get_path_name().split(".")[0]


def _dirty(mesh):
    return unreal.EditorLoadingAndSavingUtils.is_package_dirty(mesh.get_outermost())


def _save(mesh):
    return unreal.EditorAssetLibrary.save_loaded_asset(mesh, False)


# ------------------------------------------------------------------ log lines


def _log_path():
    m = re.search(r'-abslog=(?:"([^"]+)"|(\S+))', unreal.SystemLibrary.get_command_line(), re.I)
    return (m.group(1) or m.group(2)) if m else None


async def _settled_fail_lines(path):
    """Failure lines in the editor's log once the writer has caught up (flush, then a few frames)."""
    unreal.SystemLibrary.execute_console_command(None, "FlushLog")
    for _ in range(3):
        await asyncio.sleep(0.05)
    return _fail_lines(path)


def _fail_lines(path):
    if not path:
        return None
    try:
        with open(path, encoding="utf-8", errors="replace") as fh:
            return sum(1 for line in fh if FAIL_LINE in line)
    except OSError:
        return None


# ------------------------------------------------------------------ the call


def pack(path, lod, rg, ba, overwrite=False):
    """(result, None) or (None, error text): the old code has no such method."""
    try:
        return unreal.UVMappingService.pack_vertex_colors_to_uvs(path, lod, rg, ba, overwrite), None
    except Exception as exc:  # noqa: BLE001 - a missing method is what the base run shows
        return None, str(exc)


async def _refusal(results, name, mesh, args, reason, log):
    """A call that must refuse: success False, message names the reason, one failure log line, mesh unchanged
    (source and render UVs of every LOD) and its saved package still clean."""
    before = _uv_snapshot(mesh)
    clean_before = not _dirty(mesh)
    n0 = await _settled_fail_lines(log)
    r, err = pack(*args)
    n1 = await _settled_fail_lines(log)
    after = _uv_snapshot(mesh)
    ok = (r is not None and r.success is False and reason in r.message and clean_before and not _dirty(mesh)
          and before == after and None not in before and n0 is not None and n1 == n0 + 1)
    _check(results, name, ok, {"error": err, "message": None if r is None else r.message, "args": list(args[1:]),
                               "clean_before": clean_before, "dirty_after": _dirty(mesh),
                               "unchanged": before == after, "log_lines": [n0, n1]})


# ------------------------------------------------------------------ run (full editor)


async def run():
    folder = "%s/Run%d_%s" % (ROOT, int(time.time() * 1000), os.urandom(4).hex())
    results = _new_results(folder)
    if unreal.EditorAssetLibrary.does_directory_exist(folder):
        raise RuntimeError("run folder %s already exists" % folder)
    log = _log_path()
    results["details"]["log"] = bool(log)

    # ---------------------------------------------------------- engine facts
    five = _skeletal_cube(folder, "FiveUV")
    _write_lod(_coloured_dynamic_mesh(five, 5), five, 0)
    src, ren = read_mesh(five, False), read_mesh(five, True)
    _check(results, "engine_skeletal_build_keeps_4_uv_channels",
           src is not None and ren is not None and src["sets"] == 5 and ren["sets"] == 4,
           {"source_sets": src and src["sets"], "render_sets": ren and ren["sets"]})
    bad = ["no render data"] if not ren or not ren["corners"] else [
        (c["pos"], c["col"]) for c in ren["corners"] if c["col"] is None
        or any(abs(c["col"][i] - corner_bytes(c["corner"])[i] / 255.0) > UV_TOL_SOURCE for i in range(4))]
    _check(results, "engine_render_colours_are_rounded_bytes", bad == [], {"mismatches": bad[:6]})

    # ---------------------------------------------------------- main path: every LOD, RG -> UV2, BA -> UV3
    main = coloured_skeletal(folder, "Main", uv_sets=2, lods=2)
    built, t0 = nanite_built(main) if read_mesh(main, True) else (False, None)
    _check(results, "fixture_main_nanite_built", built, t0)
    pre = [read_mesh(main, False, lod) for lod in (0, 1)]
    _check(results, "fixture_main_two_lods_two_channels",
           unreal.SkeletalMeshEditorSubsystem.get_lod_count(main) == 2 and None not in pre
           and [p["sets"] for p in pre] == [2, 2], [p and p["sets"] for p in pre])
    _save(main)
    main_clean_before = not _dirty(main)
    r, err = pack(_pkg(main), -1, 2, 3)
    _check(results, "main_pack_succeeds", r is not None and r.success is True and "LODs [0, 1]" in r.message
           and "RG -> UV2 BA -> UV3" in r.message and "created" not in r.message and "replaced" not in r.message,
           err if r is None else r.message)
    if r is None:
        results["failed"].append("main_source_uvs_match_colours")
        results["details"]["main_source_uvs_match_colours"] = err
        results["not_run"] += ["main_render_uvs_match_engine_colours", "main_existing_channels_unchanged",
                               "main_nanite_still_built", "main_marks_package_dirty"]
    else:
        src = [read_mesh(main, False, lod) for lod in (0, 1)]
        ren = [read_mesh(main, True, lod) for lod in (0, 1)]
        bad = [packed_errors(s, 2, 3, UV_TOL_SOURCE) for s in src]
        _check(results, "main_source_uvs_match_colours", bad == [[], []] and [s["sets"] for s in src] == [4, 4],
               {"mismatches": bad, "sets": [s and s["sets"] for s in src]})
        bad = [packed_errors(x, 2, 3, UV_TOL_RENDER, truth="render") for x in ren]
        bad += [packed_errors(x, 2, 3, UV_TOL_RENDER) for x in ren]
        _check(results, "main_render_uvs_match_engine_colours",
               bad == [[], [], [], []] and [x["sets"] for x in ren] == [4, 4],
               {"mismatches": bad, "sets": [x and x["sets"] for x in ren]})
        same = all(s is not None and p is not None and [c["uv"][:2] for c in s["corners"]]
                   == [c["uv"][:2] for c in p["corners"]] for s, p in zip(src, pre))
        _check(results, "main_existing_channels_unchanged", same and _marker_errors(src[0], 1, 0.1) == [], same)
        built, t1 = nanite_built(main)
        _check(results, "main_nanite_still_built", built, t1)
        _check(results, "main_marks_package_dirty", main_clean_before and _dirty(main),
               {"clean_before": main_clean_before, "dirty_after": _dirty(main)})

    # ---------------------------------------------------------- refusals, each on its own untouched, saved mesh
    # (a refusal that wrongly writes then cannot make the next refusal fail for the wrong reason)
    occ = coloured_skeletal(folder, "Occupied", uv_sets=3)
    read_mesh(occ, True)
    _save(occ)
    occ_src = read_mesh(occ, False)
    _check(results, "fixture_occupied_saved_clean_three_channels",
           not _dirty(occ) and occ_src is not None and occ_src["sets"] == 3, occ_src and occ_src["sets"])
    p = _pkg(occ)
    await _refusal(results, "occupied_channel_refused", occ, (p, -1, 0, 2),
                   "UV channels already in use: LOD0 UV0, LOD0 UV2", log)
    for i, (name, lod, rg, ba, reason) in enumerate((
            ("channel_above_skeletal_limit_refused", -1, 4, 3, "UV channel 4 is out of range"),
            ("channel_below_minus_one_refused", -1, 3, -2, "UV channel -2 is out of range"),
            ("both_channels_skipped_refused", -1, -1, -1, "nothing to pack"),
            ("same_channel_twice_refused", -1, 3, 3, "are both UV3"),
            ("lod_above_range_refused", 1, 3, -1, "LOD 1 is out of range: the mesh has 1 LODs"),
            ("lod_below_minus_one_refused", -2, 3, -1, "LOD -2 is out of range"))):
        own = coloured_skeletal(folder, "Refuse%d" % i, uv_sets=3, nanite=False)
        _save(own)
        await _refusal(results, name, own, (_pkg(own), lod, rg, ba), reason, log)
    # a channel free on LOD 0 but taken on LOD 1: the whole call refuses, LOD 0 included
    late = coloured_skeletal(folder, "LateCollision", uv_sets=2, lods=2, nanite=False, lod_sets={1: 3})
    late_sets = [(read_mesh(late, False, lod) or {}).get("sets") for lod in (0, 1)]
    _check(results, "fixture_late_collision_sets", late_sets == [2, 3], late_sets)
    _save(late)
    await _refusal(results, "later_lod_collision_refused", late, (_pkg(late), -1, 2, 3),
                   "UV channels already in use: LOD1 UV2.", log)
    static = unreal.EditorAssetLibrary.duplicate_asset("/Engine/BasicShapes/Cube", folder + "/SM_Static")
    r, err = pack(_pkg(static), -1, 3, -1)
    _check(results, "static_mesh_refused", r is not None and r.success is False
           and "is a StaticMesh, not a SkeletalMesh" in r.message, err if r is None else r.message)
    r, err = pack(folder + "/SKM_Nothing", -1, 3, -1)
    _check(results, "missing_mesh_refused", r is not None and r.success is False
           and "SkeletalMesh not found" in r.message, err if r is None else r.message)
    plain = coloured_skeletal(folder, "White", nanite=False, white=True)
    _save(plain)
    await _refusal(results, "mesh_without_vertex_colours_refused", plain, (_pkg(plain), -1, 1, -1),
             "has no vertex colours", log)

    # ---------------------------------------------------------- overwrite path
    r, err = pack(p, -1, 2, 3, True)
    _check(results, "overwrite_succeeds", r is not None and r.success is True and "replaced LOD0 UV2" in r.message,
           err if r is None else r.message)
    if r is None:
        results["failed"].append("overwrite_uvs_match_colours")
        results["details"]["overwrite_uvs_match_colours"] = err
    else:
        src, ren = read_mesh(occ, False), read_mesh(occ, True)
        bad = [packed_errors(src, 2, 3, UV_TOL_SOURCE), packed_errors(ren, 2, 3, UV_TOL_RENDER, truth="render")]
        _check(results, "overwrite_uvs_match_colours", bad == [[], []] and src["sets"] == 4 and ren["sets"] == 4
               and _marker_errors(src, 1, 0.1) == [], {"mismatches": bad, "sets": [src["sets"], ren["sets"]]})

    # ---------------------------------------------------------- one pair only, with a gap below it
    gap = coloured_skeletal(folder, "Gap", uv_sets=1, nanite=False)
    r, err = pack(_pkg(gap), 0, 2, -1)
    _check(results, "gap_pack_succeeds", r is not None and r.success is True
           and "created zero-filled LOD0 UV1" in r.message and "BA ->" not in r.message,
           err if r is None else r.message)
    if r is None:
        results["failed"].append("gap_channels")
        results["details"]["gap_channels"] = err
    else:
        src = read_mesh(gap, False)
        zero = src is not None and src["sets"] == 3 and all(c["uv"][1] == (0.0, 0.0) for c in src["corners"])
        _check(results, "gap_channels", zero and packed_errors(src, 2, -1, UV_TOL_SOURCE) == [],
               {"sets": src and src["sets"], "mismatches": packed_errors(src, 2, -1, UV_TOL_SOURCE)})

    # ---------------------------------------------------------- explicit LOD and generated LODs
    two = coloured_skeletal(folder, "TwoLOD", uv_sets=2, lods=2, nanite=False)
    r, err = pack(_pkg(two), 1, 2, 3)
    s0, s1 = read_mesh(two, False, 0), read_mesh(two, False, 1)
    _check(results, "explicit_lod_only_that_lod", r is not None and r.success is True and "LODs [1]" in r.message
           and s0 is not None and s0["sets"] == 2 and s1 is not None and packed_errors(s1, 2, 3, UV_TOL_SOURCE) == [],
           err if r is None else {"message": r.message, "sets": [s0 and s0["sets"], s1 and s1["sets"]]})
    gen = coloured_skeletal(folder, "Generated", uv_sets=1, nanite=False)
    unreal.get_editor_subsystem(unreal.SkeletalMeshEditorSubsystem).regenerate_lod(gen, 2, False, False)
    _check(results, "fixture_generated_has_two_lods", unreal.SkeletalMeshEditorSubsystem.get_lod_count(gen) == 2,
           unreal.SkeletalMeshEditorSubsystem.get_lod_count(gen))
    _save(gen)
    await _refusal(results, "generated_lod_refused", gen, (_pkg(gen), 1, 1, 2),
                   "LOD 1 is generated by reduction from LOD 0; pack LOD 0 instead", log)
    r, err = pack(_pkg(gen), -1, 1, 2)
    ren1 = read_mesh(gen, True, 1)
    _check(results, "all_lods_skips_generated_lod", r is not None and r.success is True and "LODs [0]" in r.message
           and "skipped generated LODs [1]" in r.message, err if r is None else r.message)
    # The reduction that builds a generated LOD interpolates UVs and colours separately, so its packed values
    # follow its colours only roughly; what must hold is that the packed channels reach it.
    match = _generated_match(ren1, 1, 2)
    _check(results, "generated_lod_has_packed_channels", r is not None and ren1 is not None and ren1["sets"] == 3
           and match is not None and match[0] <= UV_TOL_GENERATED and match[0] * 2 < match[1],
           {"sets": ren1 and ren1["sets"], "mean_difference_own_and_swapped": match})

    # ---------------------------------------------------------- all-opaque-black LODs: the engine builds them white
    mix = coloured_skeletal(folder, "MixedBlack", uv_sets=2, lods=2, nanite=False, black_lods=(1,))
    m0, m1 = read_mesh(mix, True, 0), read_mesh(mix, True, 1)
    white1 = m1 is not None and m1["corners"] and all(c["col"] == (1.0, 1.0, 1.0, 1.0) for c in m1["corners"])
    col0 = m0 is not None and m0["corners"] and all(
        c["col"] is not None and all(abs(c["col"][i] - corner_bytes(c["corner"])[i] / 255.0) <= UV_TOL_SOURCE
                                     for i in range(4)) for c in m0["corners"])
    _check(results, "engine_all_black_lod_builds_white", bool(white1) and bool(col0),
           {"lod1_colours": None if m1 is None else sorted({c["col"] for c in m1["corners"]}, key=str)[:3]})
    r, err = pack(_pkg(mix), -1, 2, 3)
    _check(results, "mixed_black_pack_succeeds", r is not None and r.success is True and "LODs [0, 1]:" in r.message
           and "packed white for all-opaque-black LODs [1]" in r.message, err if r is None else r.message)
    if r is None or not r.success:
        results["not_run"] += ["mixed_black_uvs_match_engine_colours"]
    else:
        src = [read_mesh(mix, False, lod) for lod in (0, 1)]
        ren = [read_mesh(mix, True, lod) for lod in (0, 1)]
        bad = [packed_errors(src[0], 2, 3, UV_TOL_SOURCE), _white_errors(src[1], 2, 3)]
        bad += [packed_errors(x, 2, 3, UV_TOL_RENDER, truth="render") for x in ren]
        _check(results, "mixed_black_uvs_match_engine_colours", bad == [[], [], [], []], {"mismatches": bad})
    blk = coloured_skeletal(folder, "Black", uv_sets=2, nanite=False, black_lods=(0,))
    b0 = read_mesh(blk, True)
    has_vc = blk.has_vertex_colors()
    _check(results, "fixture_black_mesh_builds_white", b0 is not None and b0["corners"]
           and all(c["col"] in (None, (1.0, 1.0, 1.0, 1.0)) for c in b0["corners"]),
           {"has_vertex_colors": has_vc, "colours": None if b0 is None else sorted({c["col"] for c in b0["corners"]},
                                                                                    key=str)[:3]})
    r, err = pack(_pkg(blk), -1, 2, 3)
    if has_vc:
        src = read_mesh(blk, False)
        _check(results, "black_mesh_packs_white", r is not None and r.success is True
               and "packed white for all-opaque-black LODs [0]" in r.message and _white_errors(src, 2, 3) == [],
               {"message": err if r is None else r.message, "mismatches": _white_errors(src, 2, 3)})
    else:
        _check(results, "black_mesh_packs_white", r is not None and r.success is False
               and "has no vertex colours" in r.message,
               {"has_vertex_colors": False, "message": err if r is None else r.message})

    # ---------------------------------------------------------- save for the fresh-process readback
    saved = unreal.EditorAssetLibrary.save_directory(folder, only_if_is_dirty=False, recursive=True)
    _check(results, "fixtures_saved", saved, saved)
    return results


# ------------------------------------------------------------------ render check (full editor, renderer on)


def _material(folder, name, packed, alpha=False):
    """Base colour = VertexColor.rgb, or = (TexCoord[2].x, TexCoord[2].y, TexCoord[3].x) for the packed mesh.
    alpha=True draws alpha as grey instead: VertexColor.a, or TexCoord[3].y."""
    mel = unreal.MaterialEditingLibrary
    m = unreal.AssetToolsHelpers.get_asset_tools().create_asset(name, folder, unreal.Material,
                                                                unreal.MaterialFactoryNew())
    m.set_editor_property("used_with_skeletal_mesh", True)
    if "used_with_nanite" in dir(m):
        m.set_editor_property("used_with_nanite", True)
    if packed:
        ba = mel.create_material_expression(m, unreal.MaterialExpressionTextureCoordinate, -600, 200)
        ba.set_editor_property("coordinate_index", 3)
        mask = mel.create_material_expression(m, unreal.MaterialExpressionComponentMask, -400, 200)
        for k, v in (("r", not alpha), ("g", alpha), ("b", False), ("a", False)):
            mask.set_editor_property(k, v)
        mel.connect_material_expressions(ba, "", mask, "")
        if alpha:
            mel.connect_material_property(mask, "", unreal.MaterialProperty.MP_BASE_COLOR)
        else:
            rg = mel.create_material_expression(m, unreal.MaterialExpressionTextureCoordinate, -600, 0)
            rg.set_editor_property("coordinate_index", 2)
            app = mel.create_material_expression(m, unreal.MaterialExpressionAppendVector, -200, 0)
            mel.connect_material_expressions(rg, "", app, "A")
            mel.connect_material_expressions(mask, "", app, "B")
            mel.connect_material_property(app, "", unreal.MaterialProperty.MP_BASE_COLOR)
    else:
        vc = mel.create_material_expression(m, unreal.MaterialExpressionVertexColor, -300, 0)
        mel.connect_material_property(vc, "A" if alpha else "", unreal.MaterialProperty.MP_BASE_COLOR)
    mel.recompile_material(m)
    return m


async def _capture(world, actor, mesh, material):
    """Base colour of the mesh seen from above (orthographic, 32 x 32), once two captures in a row agree (new
    shader permutations compile on first use). Returns the inner 12 x 12 pixels as (r, g, b) bytes."""
    comp = actor.skeletal_mesh_component
    comp.set_skeletal_mesh_asset(mesh)
    comp.set_material(0, material)
    cap = _capture.cap
    seen = []
    for _ in range(60):
        cap.capture_component2d.capture_scene()
        for _ in range(3):
            await asyncio.sleep(0.05)
        px = unreal.RenderingLibrary.read_render_target(world, cap.capture_component2d.texture_target)
        img = [(px[y * 32 + x].r, px[y * 32 + x].g, px[y * 32 + x].b) for y in range(10, 22) for x in range(10, 22)]
        seen.append(img)
        if len(seen) >= 4 and seen[-1] == seen[-2] == seen[-3] == seen[-4]:
            return img
        await asyncio.sleep(1.0)
    return None


def _close(a, b, tol=3):
    return a is not None and b is not None and len(a) == len(b) and all(
        abs(x - y) <= tol for p, q in zip(a, b) for x, y in zip(p, q))


async def run_render():
    """The user-visible outcome: under Nanite a VertexColor material draws white, the packed UVs draw the colours
    the non-Nanite mesh draws with VertexColor. Nothing is saved (a /Temp level, unsaved assets)."""
    folder = "%s/Run%d_%s" % (ROOT, int(time.time() * 1000), os.urandom(4).hex())
    results = _new_results(folder)
    world = unreal.EditorLoadingAndSavingUtils.new_blank_map(False)
    if world is None or not world.get_outermost().get_name().startswith("/Temp/"):
        raise RuntimeError("could not open a blank /Temp level")
    plain = coloured_skeletal(folder, "RenderPlain", uv_sets=2, nanite=False)
    nan = coloured_skeletal(folder, "RenderNanite", uv_sets=2, nanite=True)
    read_mesh(nan, True)
    built, t = nanite_built(nan)
    _check(results, "fixture_render_nanite_built", built, t)
    m_vc = _material(folder, "M_VertexColor", False)
    m_uv = _material(folder, "M_PackedUV", True)
    m_vca = _material(folder, "M_VertexAlpha", False, alpha=True)
    m_uva = _material(folder, "M_PackedAlpha", True, alpha=True)
    eas = unreal.get_editor_subsystem(unreal.EditorActorSubsystem)
    actor = eas.spawn_actor_from_class(unreal.SkeletalMeshActor, unreal.Vector(0, 0, 0))
    cap = eas.spawn_actor_from_class(unreal.SceneCapture2D, unreal.Vector(0, 0, 500),
                                     unreal.Rotator(roll=0, pitch=-90, yaw=0))
    cc = cap.capture_component2d
    cc.set_editor_property("projection_type", unreal.CameraProjectionMode.ORTHOGRAPHIC)
    cc.set_editor_property("ortho_width", 200.0)
    cc.set_editor_property("capture_source", unreal.SceneCaptureSource.SCS_BASE_COLOR)
    cc.set_editor_property("capture_every_frame", False)
    cc.set_editor_property("texture_target", unreal.RenderingLibrary.create_render_target2d(
        world, 32, 32, unreal.TextureRenderTargetFormat.RTF_RGBA8))
    _capture.cap = cap
    # References come from the untouched meshes, before anything is packed.
    truth = await _capture(world, actor, plain, m_vc)
    _check(results, "fixture_truth_image_has_colours", truth is not None and len(set(truth)) > 4
           and not all(min(p) >= 250 for p in truth), None if truth is None else sorted(set(truth))[:6])
    truth_a = await _capture(world, actor, plain, m_vca)
    _check(results, "fixture_truth_alpha_image_is_grey_levels", truth_a is not None and len(set(truth_a)) > 2
           and all(p[0] == p[1] == p[2] for p in truth_a) and not all(p[0] >= 250 for p in truth_a),
           None if truth_a is None else sorted(set(truth_a))[:6])
    white = await _capture(world, actor, nan, m_vc)
    _check(results, "engine_nanite_skeletal_vertex_colour_draws_white",
           white is not None and all(min(p) >= 250 for p in white) and not _close(white, truth),
           None if white is None else sorted(set(white))[:6])
    r, err = pack(_pkg(nan), -1, 2, 3)
    packed_plain, err2 = pack(_pkg(plain), -1, 2, 3) if r is not None else (None, err)
    names = ["packed_uvs_draw_vertex_colours_under_nanite", "packed_uvs_draw_vertex_colours_without_nanite",
             "packed_uv_alpha_draws_vertex_alpha_under_nanite"]
    if r is None or not r.success or packed_plain is None or not packed_plain.success:
        for n in names:
            _check(results, n, False, {"nanite": err if r is None else r.message,
                                       "plain": err2 if packed_plain is None else packed_plain.message})
    else:
        read_mesh(nan, True)
        got = await _capture(world, actor, nan, m_uv)
        _check(results, names[0], _close(got, truth), {"truth": truth and truth[:4], "got": got and got[:4]})
        ctrl = await _capture(world, actor, plain, m_uv)
        _check(results, names[1], _close(ctrl, truth), {"truth": truth and truth[:4], "got": ctrl and ctrl[:4]})
        got_a = await _capture(world, actor, nan, m_uva)
        _check(results, names[2], _close(got_a, truth_a),
               {"truth": truth_a and truth_a[:4], "got": got_a and got_a[:4]})
    return results


# ------------------------------------------------------------------ verify (fresh commandlet) + cleanup


def verify(folder):
    results = _new_results(folder)
    if not RUN_RE.match(folder):
        raise ValueError("not a run folder: %r" % folder)
    try:
        main = unreal.load_asset(folder + "/SKM_Main")
        occ = unreal.load_asset(folder + "/SKM_Occupied")
        _check(results, "reload_meshes_load", main is not None and occ is not None, [bool(main), bool(occ)])
        if main is not None:
            src = [read_mesh(main, False, lod) for lod in (0, 1)]
            ren = [read_mesh(main, True, lod) for lod in (0, 1)]
            bad = [packed_errors(s, 2, 3, UV_TOL_SOURCE) for s in src]
            bad += [packed_errors(x, 2, 3, UV_TOL_RENDER, truth="render") for x in ren]
            _check(results, "reload_main_uvs_match_colours", bad == [[], [], [], []], {"mismatches": bad})
            built, t = nanite_built(main)
            _check(results, "reload_main_nanite_built", built, t)
        if occ is not None:
            src = read_mesh(occ, False)
            _check(results, "reload_overwrite_uvs_match_colours",
                   packed_errors(src, 2, 3, UV_TOL_SOURCE) == [] and _marker_errors(src, 1, 0.1) == [],
                   packed_errors(src, 2, 3, UV_TOL_SOURCE))
        mix = unreal.load_asset(folder + "/SKM_MixedBlack")
        src = None if mix is None else read_mesh(mix, False, 1)
        _check(results, "reload_mixed_black_lod_packed_white", _white_errors(src, 2, 3) == [],
               _white_errors(src, 2, 3))
    finally:
        ok, detail = cleanup(folder)
        _check(results, "cleanup", ok, detail)
    return results


def cleanup(folder):
    """Unload and delete only this run's folder (assets the run created), then check nothing is left."""
    if not RUN_RE.match(folder):
        return False, "not a run folder: %r" % folder
    disk = unreal.Paths.convert_relative_path_to_full(unreal.Paths.project_content_dir()) + folder[len("/Game/"):]
    if not os.path.isdir(disk):
        return False, "no folder on disk: " + disk
    pkgs = []
    for dp, dn, fn in os.walk(disk):
        for f in fn:
            if f.endswith((".uasset", ".umap")):
                rel = os.path.relpath(os.path.join(dp, f), disk).replace("\\", "/").rsplit(".", 1)[0]
                p = unreal.find_package(folder + "/" + rel)
                if p is not None:
                    pkgs.append(p)
    if pkgs:
        unreal.EditorLoadingAndSavingUtils.unload_packages(pkgs)
    left = []
    for dp, dn, fn in os.walk(disk, topdown=False):
        for f in fn:
            full = os.path.join(dp, f)
            if f.endswith((".uasset", ".umap")) and not os.path.islink(full):
                try:
                    os.remove(full)
                except OSError:
                    left.append(full)
            else:
                left.append(full)
        if not os.listdir(dp):
            os.rmdir(dp)
    return not left and not os.path.exists(disk), {"unloaded": len(pkgs), "left": left}
