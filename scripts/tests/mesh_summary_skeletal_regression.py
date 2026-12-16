"""Regression check: AssetDiscoveryService.mesh_summary reads skeletal meshes and reports Nanite vertices.

mesh_summary used to refuse any mesh that is not a StaticMesh, and its Nanite part had triangles only. A skeletal
mesh's Nanite counts have no direct Python getter (USkeletalMesh::GetNumNaniteTriangles / GetNumNaniteVertices are
not UFUNCTIONs); scripts read them from the asset registry's NaniteTriangles / NaniteVertices tags. The summary now
accepts a SkeletalMesh (bounds, render LODs, material slots, Nanite on/off, counts and changed settings) and has
nanite_vertices for both kinds. Every number is compared with an engine value: the registry tags the engine computes
from the same getters (read after the summary, so after the mesh has finished building),
SkeletalMeshEditorSubsystem (vertex and section counts; its ListLODs tool for triangles and screen sizes), the
mesh's own bounds and materials, and the StaticMesh getters.

Checks named "engine_*" record what the engine does and pass on the old code too. With Nanite Assemblies the engine
counts every placed copy of every part in NaniteTriangles / NaniteVertices (and the skeletal base mesh once more);
the assembly checks record that and confirm the summary reports the same numbers, and that its LODs are the
fallback mesh's (the skeletal assembly's fallback has fewer vertices than its Nanite data).

Needs a project whose Windows target includes SM6 (D3D12TargetedShaderFormats=PCD3D_SM6, the UE5 template default):
without a Nanite-capable target the editor builds no Nanite data for an ordinary (non-assembly) skeletal mesh, which
the fixture check reports. The assembly checks need the NaniteAssemblyEditorUtils plugin (experimental, off by
default) and r.Nanite.AllowAssemblies=1 or r.Nanite.Foliage=1; without them they are listed under "skipped".

Run from an execute_python script with top-level await in a DISPOSABLE editor session (e.g.
scripts/run_isolated_editor.py). It creates unsaved assets under /Game/VibeUETests/MeshSummary/Run<ms>:

    import sys
    sys.path.insert(0, r"<VibeUE>/scripts/tests")
    import mesh_summary_skeletal_regression as t
    await t.run(call_tool)

Returns {"passed": [...], "failed": [...], "skipped": [...], "not_run": [...], "details": {...}}. "not_run" lists
checks that need an earlier summary call which raised.
"""

import json
import time

import unreal

FOLDER = ""
COPIES = 4
ASSEMBLY_CHECKS = ["engine_static_assembly_counts_every_copy", "static_assembly_summary_matches_engine",
                   "engine_skeletal_assembly_counts_every_copy", "skeletal_assembly_summary_matches_registry",
                   "skeletal_assembly_lods_are_the_fallback"]


def _check(results, name, ok, detail=None):
    (results["passed"] if ok else results["failed"]).append(name)
    if detail is not None:
        results["details"][name] = detail


def _raises(fn, *args):
    try:
        fn(*args)
    except Exception as exc:  # noqa: BLE001 - the script error is what is being tested
        return str(exc)
    return None


def _summary(path):
    """(summary, None) or (None, error text): the old code raises for a skeletal mesh."""
    try:
        return unreal.AssetDiscoveryService.mesh_summary(path), None
    except Exception as exc:  # noqa: BLE001
        return None, str(exc)


def _field(summary, name):
    """A summary field, or None when the struct has no such field (the old struct had no nanite_vertices)."""
    try:
        return summary.get_editor_property(name)
    except Exception:  # noqa: BLE001
        return None


def _tags(obj):
    """The registry tags the engine computes from the loaded object (U*Mesh::GetAssetRegistryTags). While the mesh
    still compiles these are the saved tags (none for an unsaved asset): call after a mesh_summary of it."""
    ad = unreal.AssetRegistryHelpers.get_asset_registry().get_asset_by_object_path(obj.get_path_name(), False)
    out = {}
    for key in ("NaniteEnabled", "NaniteTriangles", "NaniteVertices", "Triangles", "Vertices", "LODs"):
        value = ad.get_tag_value(key)
        out[key] = None if value is None else str(value)
    return out


def _int(value):
    try:
        return int(value)
    except (TypeError, ValueError):
        return None


def _pos(*values):
    """True when every value is an int above 0 (a missing field or tag never compares equal to another)."""
    return all(isinstance(v, int) and not isinstance(v, bool) and v > 0 for v in values)


def _set_nanite(mesh, enabled):
    ns = mesh.get_editor_property("nanite_settings")
    ns.set_editor_property("enabled", enabled)
    mesh.set_editor_property("nanite_settings", ns)


def _skeletal_from_cube(name):
    """A skeletal mesh with a real mesh description (the engine's sample skeletal meshes have none to rebuild from)."""
    sm = unreal.EditorAssetLibrary.duplicate_asset("/Engine/BasicShapes/Cube", FOLDER + "/SM_" + name)
    opt = unreal.SkeletalMeshConversionOptions()
    opt.set_editor_property("destination_path", FOLDER)
    sub = unreal.get_editor_subsystem(unreal.SkeletalMeshConversionSubsystem)
    res = sub.convert_static_mesh_to_skeletal_mesh(sm, opt)
    path = res.skeletal_mesh[len("/All"):] if res.skeletal_mesh.startswith("/All/") else res.skeletal_mesh
    mesh = unreal.load_asset(path)
    assert mesh is not None, "converting %s to a skeletal mesh failed" % name
    return mesh


def _assemblies_available():
    cvar = unreal.SystemLibrary.get_console_variable_int_value
    return (hasattr(unreal, "NaniteAssemblyStaticMeshBuilder") and hasattr(unreal, "NaniteAssemblySkeletalMeshBuilder")
            and (cvar("r.Nanite.AllowAssemblies") != 0 or cvar("r.Nanite.Foliage") != 0))


def _new_params(name):
    p = unreal.NaniteAssemblyCreateNewParameters()
    p.set_editor_property("target_directory", unreal.DirectoryPath(FOLDER))
    p.set_editor_property("asset_name", name)
    return p


def _counts(s):
    return [s.nanite, s.nanite_triangles, _field(s, "nanite_vertices")]


async def _lods_match(call_tool, smes, mesh, summary, tags):
    """The summary's LODs against the editor: vertex and section counts (SkeletalMeshEditorSubsystem, render data),
    triangles and screen sizes (the ListLODs tool), and LOD 0 against the registry's Triangles / Vertices tags."""
    count = smes.get_lod_count(mesh)
    verts = [smes.get_num_verts(mesh, i) for i in range(count)]
    sections = [smes.get_num_sections(mesh, i) for i in range(count)]
    listed = await call_tool("SkeletalMeshEditor.SkeletalMeshEditorSubsystem.ListLODs", skeletalMesh=mesh)
    tris = [int(i["numTriangles"]) for i in listed]
    screen = [round(float(i["screenSize"]), 4) for i in listed]
    mine = [(l.triangles, l.vertices, l.sections, l.screen_size) for l in summary.lods]
    ok = (len(mine) == count == len(listed) > 0 and [m[1] for m in mine] == verts
          and [m[2] for m in mine] == sections and [m[0] for m in mine] == tris
          and all(abs(m[3] - b) < 1e-4 for m, b in zip(mine, screen))
          and mine[0][0] == _int(tags["Triangles"]) and mine[0][1] == _int(tags["Vertices"]))
    return ok, {"summary": mine, "editor_verts": verts, "editor_sections": sections, "listed_tris": tris,
                "listed_screen": screen, "tags": tags}


async def _payload(call_tool, path):
    value = await call_tool("VibeUE.AssetDiscoveryService.MeshSummary", meshPath=path)
    return value, len(json.dumps(value, separators=(",", ":")))


def _payload_get(value, key):
    return value.get(key) if isinstance(value, dict) else None


async def run(call_tool):
    global FOLDER
    FOLDER = "/Game/VibeUETests/MeshSummary/Run%d" % int(time.time() * 1000)
    results = {"passed": [], "failed": [], "skipped": [], "not_run": [], "details": {"folder": FOLDER}}
    smes = unreal.get_editor_subsystem(unreal.SkeletalMeshEditorSubsystem)

    # ------------------------------------------------------------------ fixtures
    sk = _skeletal_from_cube("SkelNanite")
    plain = _skeletal_from_cube("SkelPlain")
    _set_nanite(sk, True)

    # ------------------------------------------------------------------ skeletal mesh with Nanite
    s, err = _summary(sk.get_path_name())
    sk_tags = _tags(sk)   # after the summary: the build has finished
    _check(results, "fixture_skeletal_nanite_built",
           sk_tags["NaniteEnabled"] == "True"
           and _pos(_int(sk_tags["NaniteTriangles"]), _int(sk_tags["NaniteVertices"])),
           {"tags": sk_tags, "hint": "0 Nanite triangles: the project targets no Nanite-capable shader format (SM6)"})
    _check(results, "skeletal_summary_returns", s is not None and s.mesh == sk.get_path_name(),
           err if s is None else s.mesh)
    if s is None:
        results["not_run"] += ["skeletal_nanite_counts_match_registry", "skeletal_lods_match_editor",
                               "skeletal_bounds_match_editor", "skeletal_slots_match_editor",
                               "skeletal_static_only_fields_empty", "skeletal_default_nanite_settings_empty",
                               "skeletal_mcp_payload"]
    else:
        _check(results, "skeletal_nanite_counts_match_registry",
               s.nanite is True and _pos(s.nanite_triangles, _field(s, "nanite_vertices"))
               and s.nanite_triangles == _int(sk_tags["NaniteTriangles"])
               and _field(s, "nanite_vertices") == _int(sk_tags["NaniteVertices"]),
               {"summary": _counts(s), "tags": sk_tags})
        ok, detail = await _lods_match(call_tool, smes, sk, s, sk_tags)
        _check(results, "skeletal_lods_match_editor", ok, detail)
        b = sk.get_bounds()
        bmin = b.origin - b.box_extent
        bmax = b.origin + b.box_extent
        _check(results, "skeletal_bounds_match_editor",
               all(abs(a - c) < 0.011 for a, c in zip((s.bounds_min.x, s.bounds_min.y, s.bounds_min.z,
                                                       s.bounds_max.x, s.bounds_max.y, s.bounds_max.z),
                                                      (bmin.x, bmin.y, bmin.z, bmax.x, bmax.y, bmax.z))),
               {"summary": [str(s.bounds_min), str(s.bounds_max)], "editor": [str(bmin), str(bmax)]})
        mats = sk.get_editor_property("materials")
        expect_slots = [(str(m.get_editor_property("material_slot_name")),
                         m.get_editor_property("material_interface").get_path_name()
                         if m.get_editor_property("material_interface") else "None") for m in mats]
        _check(results, "skeletal_slots_match_editor", [(x.slot, x.material) for x in s.slots] == expect_slots
               and len(expect_slots) > 0 and "None" not in [m for _, m in expect_slots],
               {"summary": [(x.slot, x.material) for x in s.slots], "editor": expect_slots})
        _check(results, "skeletal_static_only_fields_empty",
               s.collision_complexity == "" and s.collision_profile == "" and s.simple_collision == ""
               and s.auto_compute_lod_screen_size is False,
               [s.collision_complexity, s.collision_profile, s.simple_collision, s.auto_compute_lod_screen_size])
        _check(results, "skeletal_default_nanite_settings_empty", list(s.nanite_settings) == [],
               list(s.nanite_settings))
        payload, size = await _payload(call_tool, sk.get_path_name())
        got = [_payload_get(payload, "mesh"), _payload_get(payload, "naniteTriangles"),
               _payload_get(payload, "naniteVertices")]
        _check(results, "skeletal_mcp_payload", size < 1024 and got == [s.mesh, s.nanite_triangles,
                                                                         _field(s, "nanite_vertices")],
               {"bytes": size, "fields": got, "payload": payload})

    # ------------------------------------------------------------------ material slot without a material
    mats = list(sk.get_editor_property("materials"))
    for i, m in enumerate(mats):
        m = m.copy()
        m.set_editor_property("material_interface", None)
        mats[i] = m
    sk.set_editor_property("materials", mats)
    n, err = _summary(sk.get_path_name())
    _check(results, "skeletal_slot_without_material",
           n is not None and [x.material for x in n.slots] == ["None"] * len(mats) and len(mats) > 0,
           err if n is None else [(x.slot, x.material) for x in n.slots])

    # ------------------------------------------------------------------ skeletal mesh without Nanite, three LODs
    smes.regenerate_lod(plain, 3, False, False)
    _check(results, "fixture_skeletal_plain_has_3_lods", smes.get_lod_count(plain) == 3, smes.get_lod_count(plain))
    p, err = _summary(plain.get_path_name())
    plain_tags = _tags(plain)
    _check(results, "skeletal_without_nanite",
           p is not None and p.nanite is False and p.nanite_triangles == 0 and _field(p, "nanite_vertices") == 0
           and plain_tags["NaniteEnabled"] == "False",
           err if p is None else {"summary": _counts(p), "tags": plain_tags})
    if p is None:
        results["not_run"].append("skeletal_lods_match_editor_3_lods")
    else:
        ok, detail = await _lods_match(call_tool, smes, plain, p, plain_tags)
        _check(results, "skeletal_lods_match_editor_3_lods", ok, detail)

    # read right after the edit, with no wait: the summary finishes the mesh's build first
    fresh = _skeletal_from_cube("SkelFresh")
    _set_nanite(fresh, True)
    f, err = _summary(fresh.get_path_name())
    fresh_tags = _tags(fresh)
    _check(results, "skeletal_summary_right_after_enabling_nanite",
           f is not None and f.nanite is True and _pos(f.nanite_triangles, _field(f, "nanite_vertices"))
           and f.nanite_triangles == _int(fresh_tags["NaniteTriangles"])
           and _field(f, "nanite_vertices") == _int(fresh_tags["NaniteVertices"]),
           err if f is None else {"summary": _counts(f), "tags": fresh_tags})

    # a changed Nanite setting is listed for a skeletal mesh too
    ns = fresh.get_editor_property("nanite_settings")
    ns.set_editor_property("keep_percent_triangles", 0.5)
    fresh.set_editor_property("nanite_settings", ns)
    s2, err = _summary(fresh.get_path_name())
    _check(results, "skeletal_changed_nanite_setting_listed",
           s2 is not None and [x for x in s2.nanite_settings if x.startswith("KeepPercentTriangles=")]
           == ["KeepPercentTriangles=0.500000"],
           err if s2 is None else list(s2.nanite_settings))

    # Nanite switched off again after it was built: the summary reports it off with no counts
    _set_nanite(fresh, False)
    off, err = _summary(fresh.get_path_name())
    _check(results, "skeletal_nanite_switched_off_after_build",
           off is not None and _counts(off) == [False, 0, 0], err if off is None else _counts(off))

    # ------------------------------------------------------------------ static meshes: the new field
    sm = unreal.EditorAssetLibrary.duplicate_asset("/Engine/BasicShapes/Cube", FOLDER + "/SM_StaticNanite")
    _set_nanite(sm, True)
    st, err = _summary(sm.get_path_name())
    _check(results, "static_nanite_vertices_match_engine",
           st is not None and _pos(_field(st, "nanite_vertices"), st.nanite_triangles)
           and _field(st, "nanite_vertices") == sm.get_num_nanite_vertices()
           and st.nanite_triangles == sm.get_num_nanite_triangles(),
           err if st is None else {"summary": _counts(st),
                                   "engine": [sm.get_num_nanite_triangles(), sm.get_num_nanite_vertices()]})
    _set_nanite(sm, False)
    so, err = _summary(sm.get_path_name())
    _check(results, "static_nanite_switched_off_after_build",
           so is not None and _counts(so) == [False, 0, 0], err if so is None else _counts(so))
    sm_off = unreal.EditorAssetLibrary.duplicate_asset("/Engine/BasicShapes/Cube", FOLDER + "/SM_StaticPlain")
    so, err = _summary(sm_off.get_path_name())
    _check(results, "static_without_nanite_vertices_zero",
           so is not None and _counts(so) == [False, 0, 0], err if so is None else _counts(so))
    _set_nanite(sm, True)

    # ------------------------------------------------------------------ refusals
    err = _raises(unreal.AssetDiscoveryService.mesh_summary, "/Engine/EngineMaterials/DefaultMaterial")
    _check(results, "wrong_class_raises", err is not None and "is a Material, not a StaticMesh or SkeletalMesh" in err,
           err)
    err = _raises(unreal.AssetDiscoveryService.mesh_summary, FOLDER + "/SKM_Nothing")
    _check(results, "missing_raises", err is not None and "no StaticMesh or SkeletalMesh at" in err, err)

    # ------------------------------------------------------------------ Nanite Assemblies
    if not _assemblies_available():
        results["skipped"] += ASSEMBLY_CHECKS
        results["details"]["skipped_reason"] = ("NaniteAssemblyEditorUtils off, or neither r.Nanite.AllowAssemblies "
                                                "nor r.Nanite.Foliage on")
        return results

    part_tris, part_verts = sm.get_num_nanite_triangles(), sm.get_num_nanite_vertices()
    builder = unreal.NaniteAssemblyStaticMeshBuilder.begin_new_static_mesh_assembly_build(_new_params("SM_Assembly"))
    builder.add_assembly_parts(sm, [unreal.Transform(location=[i * 200.0, 0, 0]) for i in range(COPIES)])
    asm = builder.finish_assembly_build()
    asm = asm[1] if isinstance(asm, tuple) else asm
    asm_counts = [asm.get_num_nanite_triangles(), asm.get_num_nanite_vertices()] if asm else None
    _check(results, "engine_static_assembly_counts_every_copy",
           asm is not None and _pos(part_tris, part_verts) and asm_counts == [COPIES * part_tris, COPIES * part_verts],
           {"assembly": asm_counts, "part": [part_tris, part_verts], "copies": COPIES})
    sa, err = _summary(asm.get_path_name()) if asm else (None, "no assembly")
    if sa is None:
        _check(results, "static_assembly_summary_matches_engine", False, err)
    else:
        engine_lods = [(asm.get_num_triangles(i), asm.get_num_vertices(i)) for i in range(asm.get_num_lods())]
        _check(results, "static_assembly_summary_matches_engine",
               sa.nanite is True and _pos(sa.nanite_triangles, _field(sa, "nanite_vertices"))
               and [sa.nanite_triangles, _field(sa, "nanite_vertices")] == asm_counts
               and len(engine_lods) > 0 and [(l.triangles, l.vertices) for l in sa.lods] == engine_lods,
               {"summary": _counts(sa), "lods": [(l.triangles, l.vertices) for l in sa.lods],
                "engine_lods": engine_lods})

    base_tris, base_verts = _int(sk_tags["NaniteTriangles"]), _int(sk_tags["NaniteVertices"])
    skb = unreal.NaniteAssemblySkeletalMeshBuilder.begin_new_skeletal_mesh_assembly_build(
        _new_params("SKM_Assembly"), sk)
    bindings = []
    for i in range(COPIES):
        influence = unreal.NaniteAssemblyBoneInfluence()
        influence.set_editor_property("bone_index", 0)
        influence.set_editor_property("bone_weight", 1.0)
        binding = unreal.NaniteAssemblySkeletalMeshPartBinding()
        binding.set_editor_property("bone_influences", [influence])
        binding.set_editor_property("transform", unreal.Transform(location=[i * 200.0, 0, 0]))
        bindings.append(binding)
    skb.add_assembly_parts(sk, bindings)
    skasm = skb.finish_assembly_build()
    skasm = skasm[1] if isinstance(skasm, tuple) else skasm
    ska, err = _summary(skasm.get_path_name()) if skasm else (None, "no assembly")
    skasm_tags = _tags(skasm) if skasm else {}
    _check(results, "engine_skeletal_assembly_counts_every_copy",
           skasm is not None and _pos(base_tris, base_verts)
           and _int(skasm_tags.get("NaniteTriangles")) == (COPIES + 1) * base_tris
           and _int(skasm_tags.get("NaniteVertices")) == (COPIES + 1) * base_verts,
           {"tags": skasm_tags, "base": [base_tris, base_verts], "copies": COPIES})
    if ska is None:
        _check(results, "skeletal_assembly_summary_matches_registry", False, err)
        results["not_run"].append("skeletal_assembly_lods_are_the_fallback")
    else:
        _check(results, "skeletal_assembly_summary_matches_registry",
               ska.nanite is True and _pos(ska.nanite_triangles, _field(ska, "nanite_vertices"))
               and ska.nanite_triangles == _int(skasm_tags["NaniteTriangles"])
               and _field(ska, "nanite_vertices") == _int(skasm_tags["NaniteVertices"]),
               {"summary": _counts(ska), "tags": skasm_tags})
        ok, detail = await _lods_match(call_tool, smes, skasm, ska, skasm_tags)
        detail["nanite_vertices"] = _field(ska, "nanite_vertices")
        _check(results, "skeletal_assembly_lods_are_the_fallback",
               ok and _pos(_field(ska, "nanite_vertices"))
               and ska.lods[0].vertices < _field(ska, "nanite_vertices"), detail)
    return results
