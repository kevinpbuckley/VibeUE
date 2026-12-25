"""Regression checks for AssetDiscoveryService.import_asset_with_options: an import with Interchange pipeline
overrides and asset property overrides that reports what it created and the settings each asset ended with.

import_asset takes no import options and returns one path. A mesh import through Interchange builds Nanite and
recomputes normals by default, a skeletal mesh gets no Nanite at all, and an ORM mask PNG imports as sRGB colour;
scripts find out by loading each asset afterwards. import_asset_with_options applies overrides to the project's
default Interchange pipeline stack for the file (checked before anything is imported), sets asset properties after the
import (e.g. Texture2D:SRGB=False), saves, and returns a report of every created asset with its effective settings.

Checks named "engine_*" record what the existing calls do and pass on the old code too. Expected values come from the
assets themselves (StaticMeshEditorSubsystem, the texture's own properties, the asset registry), never from the report.

The test makes its own fixtures: an FBX of a duplicated engine sphere with three LODs (exported with its LOD group), an
FBX of a skeletal cube (SkeletalMeshConversionSubsystem), and two solid PNGs written with zlib. It needs a full editor
(editor subsystems; -nullrhi is fine), not a commandlet. Run in a DISPOSABLE editor started with -VibeUETestSeams
(run_isolated_editor.py --extra=-VibeUETestSeams):

    import sys
    sys.path.insert(0, r"<VibeUE>/scripts/tests")
    import import_asset_options_regression as t
    res = await t.run()                 # imports and saves under /Game/VibeUETests/ImportOptions_<id>
    # then, in a FRESH process (a commandlet works), read the saved assets back and delete the run folder:
    res2 = t.verify(res["details"]["expect"])
    # and in another disposable editor started WITHOUT -VibeUETestSeams (it cleans up after itself):
    res3 = await t.run_no_switch()

Returns {"passed": [...], "failed": [...], "not_run": [...], "details": {...}}. "not_run" lists checks that need an
earlier call which raised (on a build without import_asset_with_options), or a fixture state the editor did not make.

Some checks set the service's test-only console variables (VibeUE.Test.ImportOptions.*, Development builds) to reach
states a blank editor cannot produce on demand: an importer that reports an asset outside the folder, a main asset
that is elsewhere or unresolved, an error after the import, a failed asset override. Each is reset to 0 afterwards.
The seams act only with -VibeUETestSeams on the command line AND a destination under /Game/VibeUETests/; the
"seams_ignored_*" checks (here with a folder outside it, in run_no_switch without the switch) prove an import with every
seam set then behaves normally and logs that they were ignored.
"""

import asyncio
import os
import re
import shutil
import struct
import time
import uuid
import zlib

import unreal

ROOT = "/Game/VibeUETests"
# Run folders this test creates and may delete: the generated run ID in full, nothing else.
RUN_ID = r"\d+_[0-9a-f]{8}"
OWNED_RE = re.compile(r"/Game/(?:VibeUETests/ImportOptions_|VibeUETestsSeamOff_)(%s)" % RUN_ID)
EAL = unreal.EditorAssetLibrary
FBX_CVAR = "Interchange.FeatureFlags.Import.FBX"
SEAM = "VibeUE.Test.ImportOptions."
SWITCH = "-VibeUETestSeams"
IGNORED_LOG = "test seams are set but ignored for '%s'"


def _import(file, folder, name, pipeline, assets):
    return unreal.AssetDiscoveryService.import_asset_with_options(file, folder, name, pipeline, assets)


def _seam(name, value):
    unreal.SystemLibrary.execute_console_command(None, "%s%s %s" % (SEAM, name, value))


def _has_switch():
    return re.search(r"(?i)(?:^|\s)%s(?:\s|$)" % SWITCH, unreal.SystemLibrary.get_command_line()) is not None


def _log_count(needle):
    """Lines of this editor's own log (the runner's -abslog) holding needle, or None when the log is unknown."""
    m = re.search(r'-abslog=(?:"([^"]+)"|(\S+))', unreal.SystemLibrary.get_command_line(), re.I)
    if not m or not os.path.isfile(m.group(1) or m.group(2)):
        return None
    with open(m.group(1) or m.group(2), encoding="utf-8", errors="replace") as handle:
        return sum(needle in line for line in handle)


def _dirty(obj):
    return unreal.EditorLoadingAndSavingUtils.is_package_dirty(obj.get_outermost()) if obj else None


def _no_files(folder):
    """No package file under folder (an import that failed after creating assets in memory saved nothing)."""
    disk = _disk(folder)
    return not any(n.endswith(".uasset") for _r, _d, names in os.walk(disk) for n in names)


def _check(results, name, ok, detail=None):
    (results["passed"] if ok else results["failed"]).append(name)
    if detail is not None:
        results["details"][name] = detail
    return ok


def _saved_dir(run_id):
    """The run's fixture files on disk: Saved/VibeUETests/ImportOptions_<run id>."""
    return os.path.join(unreal.Paths.convert_relative_path_to_full(unreal.Paths.project_saved_dir()),
                        "VibeUETests", "ImportOptions_" + run_id)


def _disk(folder):
    content = unreal.Paths.convert_relative_path_to_full(unreal.Paths.project_content_dir())
    return os.path.join(content, folder[len("/Game/"):].replace("/", os.sep))


def _png(path, rgb):
    """A 64 x 64 solid RGB PNG, written with zlib (no imaging library)."""
    raw = b"".join(b"\x00" + bytes(rgb) * 64 for _ in range(64))

    def chunk(kind, data):
        return struct.pack(">I", len(data)) + kind + data + struct.pack(">I", zlib.crc32(kind + data) & 0xFFFFFFFF)
    with open(path, "wb") as handle:
        handle.write(b"\x89PNG\r\n\x1a\n" + chunk(b"IHDR", struct.pack(">IIBBBBB", 64, 64, 8, 2, 0, 0, 0))
                     + chunk(b"IDAT", zlib.compress(raw)) + chunk(b"IEND", b""))
    return path


def _export_fbx(obj, filename, exporter, lods):
    task = unreal.AssetExportTask()
    task.object = obj
    task.filename = filename
    task.automated = True
    task.prompt = False
    task.replace_identical = True
    options = unreal.FbxExportOption()
    options.set_editor_property("level_of_detail", lods)
    task.options = options
    task.exporter = exporter
    return unreal.Exporter.run_asset_export_task(task) and os.path.isfile(filename)


def _make_fixtures(results, base, disk):
    """Source assets under <base>/Src, files under disk. Returns {name: file}."""
    sm_sub = unreal.get_editor_subsystem(unreal.StaticMeshEditorSubsystem)
    sphere = EAL.duplicate_asset("/Engine/BasicShapes/Sphere", base + "/Src/SM_TestSphere")
    options = unreal.StaticMeshReductionOptions()
    options.set_editor_property("auto_compute_lod_screen_size", False)
    settings = []
    for percent, screen in ((1.0, 1.0), (0.5, 0.5), (0.25, 0.25)):
        s = unreal.StaticMeshReductionSettings()
        s.set_editor_property("percent_triangles", percent)
        s.set_editor_property("screen_size", screen)
        settings.append(s)
    options.set_editor_property("reduction_settings", settings)
    sm_sub.set_lods(sphere, options)
    files = {"static": os.path.join(disk, "SM_TestSphere.fbx"), "skeletal": os.path.join(disk, "SK_TestCube.fbx"),
             "blue": _png(os.path.join(disk, "T_TestFlatBlue.png"), (128, 128, 255)),
             "orm": _png(os.path.join(disk, "T_TestMask_ORM.png"), (255, 140, 20)),
             "garbage": os.path.join(disk, "Broken.fbx")}
    ok_static = _export_fbx(sphere, files["static"], unreal.StaticMeshExporterFBX(), True)
    cube = EAL.duplicate_asset("/Engine/BasicShapes/Cube", base + "/Src/SM_TestCube")
    conversion = unreal.SkeletalMeshConversionOptions()
    conversion.set_editor_property("destination_path", base + "/Src")
    unreal.get_editor_subsystem(unreal.SkeletalMeshConversionSubsystem).convert_static_mesh_to_skeletal_mesh(
        cube, conversion)
    skeletal = [a for a in (unreal.load_asset(p) for p in EAL.list_assets(base + "/Src", True, False))
                if isinstance(a, unreal.SkeletalMesh)]
    ok_skeletal = len(skeletal) == 1 and _export_fbx(skeletal[0], files["skeletal"],
                                                     unreal.SkeletalMeshExporterFBX(), False)
    with open(files["garbage"], "wb") as handle:
        handle.write(b"not an fbx file " * 64)
    _check(results, "fixture_static_fbx_with_3_lods", ok_static and sm_sub.get_lod_count(sphere) == 3,
           {"file": files["static"], "source_lods": sm_sub.get_lod_count(sphere)})
    _check(results, "fixture_skeletal_fbx", ok_skeletal, files["skeletal"])
    return files


def _assets_in(folder):
    return sorted(str(p) for p in EAL.list_assets(folder, True, False))


def _obj(path):
    return path if "." in path.rsplit("/", 1)[-1] else path + "." + path.rsplit("/", 1)[-1]


def _path(obj):
    return obj.get_path_name() if obj else ""


def _settings(report, path):
    for asset in report.assets:
        if asset.path == path:
            return dict(s.split("=", 1) for s in asset.settings)
    return None


def _static_state(mesh):
    sub = unreal.get_editor_subsystem(unreal.StaticMeshEditorSubsystem)
    return {"lods": sub.get_lod_count(mesh), "nanite": mesh.get_editor_property("nanite_settings").enabled,
            "lod_group": str(mesh.get_editor_property("lod_group")),
            "recompute_normals": sub.get_lod_build_settings(mesh, 0).recompute_normals}


def _texture_state(texture):
    return {"srgb": texture.get_editor_property("srgb"),
            "compression": texture.get_editor_property("compression_settings").name}


def _saved(paths):
    return all(os.path.isfile(_disk(p.split(".")[0]) + ".uasset") for p in paths)


def _refusal(results, name, call, folder, code, needles, absent=(), extra_ok=True, extra=None):
    """A refusal: the exact code, a reason naming the problem (every needle, none of absent), nothing created."""
    r = call()
    needles = (needles,) if isinstance(needles, str) else needles
    ok = (not r.success and r.error_code == code and all(n in r.error_message for n in needles)
          and not any(a in r.error_message for a in absent) and len(r.assets) == 0
          and not _assets_in(folder) and not os.path.exists(_disk(folder)) and extra_ok)
    detail = {"code": r.error_code, "message": r.error_message, "assets": len(r.assets)}
    if extra:
        detail.update(extra)
    _check(results, name, ok, detail)


def _engine_checks(results, base, files):
    """What the existing calls do (pass before and after)."""
    svc = unreal.AssetDiscoveryService
    path, err = svc.import_asset(files["static"], base + "/EngStatic", "SM_TestSphere")
    mesh = unreal.load_asset(path) if path else None
    state = _static_state(mesh) if isinstance(mesh, unreal.StaticMesh) else None
    _check(results, "engine_import_asset_static_builds_nanite_by_default",
           state is not None and state["nanite"] and state["lods"] == 3, {"state": state, "err": err})
    path, err = svc.import_asset(files["skeletal"], base + "/EngSkel", "SK_TestCube")
    skel = unreal.load_asset(path) if path else None
    _check(results, "engine_import_asset_skeletal_has_no_nanite",
           isinstance(skel, unreal.SkeletalMesh) and not skel.get_editor_property("nanite_settings").enabled, err)
    path, err = svc.import_asset(files["orm"], base + "/EngOrm", "T_TestMask_ORM")
    tex = unreal.load_asset(path) if path else None
    state = _texture_state(tex) if tex else None
    _check(results, "engine_import_asset_orm_png_is_srgb_default",
           state == {"srgb": True, "compression": "TC_DEFAULT"}, state)
    path, err = svc.import_asset(files["blue"], base + "/EngBlue", "T_TestFlatBlue")
    tex = unreal.load_asset(path) if path else None
    state = _texture_state(tex) if tex else None
    _check(results, "engine_import_asset_flat_blue_png_stays_colour", state == {"srgb": True,
                                                                               "compression": "TC_DEFAULT"}, state)
    task = unreal.AssetImportTask()
    task.set_editor_properties({"filename": files["blue"], "destination_path": base + "/EngTaskBlue",
                                "destination_name": "T_TestFlatBlue", "automated": True, "save": False})
    unreal.AssetToolsHelpers.get_asset_tools().import_asset_tasks([task])
    tex = unreal.load_asset(base + "/EngTaskBlue/T_TestFlatBlue")
    state = _texture_state(tex) if tex else None
    _check(results, "engine_interchange_task_detects_flat_blue_as_normal_map",
           state == {"srgb": False, "compression": "TC_NORMALMAP"}, state)
    # AssetTools sanitizes the destination (AssetTools.cpp ~4319): "(1)" becomes "_1_", so the asset lands elsewhere.
    path, err = svc.import_asset(files["static"], base + "/EngProps(1)", "SM_TestSphere")
    _check(results, "engine_assettools_rewrites_destination_with_parentheses",
           bool(path) and path.startswith(base + "/EngProps_1_/") and not _assets_in(base + "/EngProps(1)"),
           {"path": path, "err": err})
    ui = unreal.FbxImportUI()
    ui.get_editor_property("static_mesh_import_data").set_editor_property("build_nanite", False)
    task = unreal.AssetImportTask()
    task.set_editor_properties({"filename": files["static"], "destination_path": base + "/EngFbxUI",
                                "destination_name": "SM_TestSphere", "automated": True, "save": False, "options": ui})
    unreal.AssetToolsHelpers.get_asset_tools().import_asset_tasks([task])
    mesh = unreal.load_asset(base + "/EngFbxUI/SM_TestSphere")
    _check(results, "engine_fbx_import_ui_build_nanite_is_converted_for_interchange",
           isinstance(mesh, unreal.StaticMesh) and not mesh.get_editor_property("nanite_settings").enabled,
           mesh.get_path_name() if mesh else None)


def _pipeline_checks(results, base, files, expect):
    """Pipeline overrides and the report. Returns False when the call under test raised (a build without it)."""
    # The documented main path: a static FBX with pipeline overrides.
    folder = base + "/Static"
    overrides = ["MeshPipeline.bBuildNanite=False", "MeshPipeline.LodGroup=SmallProp",
                 "CommonMeshesProperties.bRecomputeNormals=False"]
    try:
        r = _import(files["static"], folder, "SM_TestSphere", overrides, [])
    except Exception as exc:  # noqa: BLE001 - a missing function is a failed check, not a crash
        _check(results, "static_overrides_import_succeeds", False, repr(exc))
        return False
    _check(results, "static_overrides_import_succeeds", r.success and r.error_code == "",
           {"code": r.error_code, "message": r.error_message})
    on_disk = _assets_in(folder)
    reported = sorted(a.path for a in r.assets)
    outside = list(getattr(r, "outside_assets", ["<no outside_assets field>"]))
    _check(results, "static_report_lists_every_created_asset", len(on_disk) >= 2
           and reported == sorted(_obj(p) for p in on_disk) and outside == [],
           {"reported": reported, "folder": on_disk, "outside": outside})
    _check(results, "static_report_assets_saved", r.saved and _saved(reported), reported)
    mesh = unreal.load_asset(r.main_asset) if r.main_asset else None
    state = _static_state(mesh) if isinstance(mesh, unreal.StaticMesh) else None
    _check(results, "static_overrides_took_effect", state is not None and not state["nanite"]
           and state["lod_group"] == "SmallProp" and not state["recompute_normals"], state)
    s = _settings(r, r.main_asset) or {}
    _check(results, "static_report_matches_mesh", state is not None and s.get("Nanite") == str(state["nanite"])
           and s.get("LODs") == str(state["lods"]) and s.get("LODGroup") == state["lod_group"]
           and s.get("RecomputeNormals") == str(state["recompute_normals"]), {"report": s, "mesh": state})
    applied = list(r.applied_pipeline_overrides)
    _check(results, "static_report_lists_applied_pipeline_overrides", len(applied) == 3
           and applied[0].endswith(".MeshPipeline.bBuildNanite=False")
           and applied[1].endswith(".MeshPipeline.LodGroup=SmallProp")
           and applied[2].endswith(".CommonMeshesProperties.bRecomputeNormals=False"), applied)
    _check(results, "static_report_importer_is_interchange", r.importer == "Interchange", r.importer)
    material = [p for p in reported if p != r.main_asset]
    _check(results, "static_report_material_settings", len(material) == 1 and (_settings(r, material[0]) or {}).get(
        "Parent", "") != "", {m: _settings(r, m) for m in material})
    expect["static"] = {"path": r.main_asset, "nanite": False, "lod_group": "SmallProp"}

    # No overrides: the same import as import_asset, now with a report.
    folder = base + "/Default"
    r = _import(files["static"], folder, "SM_TestSphere", [], [])
    mesh = unreal.load_asset(r.main_asset) if r.main_asset else None
    state = _static_state(mesh) if isinstance(mesh, unreal.StaticMesh) else None
    s = _settings(r, r.main_asset) or {}
    _check(results, "default_import_matches_import_asset", r.success and state is not None and state["nanite"]
           and state["lods"] == 3 and s.get("Nanite") == "True" and s.get("LODs") == "3",
           {"report": s, "mesh": state, "message": r.error_message})
    expect["default"] = {"path": r.main_asset, "nanite": True}

    # Skeletal: a pipeline override reaches the skeletal mesh; the report lists its skeleton and physics asset.
    folder = base + "/Skeletal"
    r = _import(files["skeletal"], folder, "SK_TestCube", ["CommonMeshesProperties.bRecomputeNormals=False"], [])
    skel = unreal.load_asset(r.main_asset) if r.main_asset else None
    on_disk = _assets_in(folder)
    reported = sorted(a.path for a in r.assets)
    classes = sorted(a.asset_class for a in r.assets)
    _check(results, "skeletal_import_succeeds", r.success and isinstance(skel, unreal.SkeletalMesh),
           {"code": r.error_code, "message": r.error_message})
    _check(results, "skeletal_report_lists_skeleton_and_physics_asset",
           reported == sorted(_obj(p) for p in on_disk) and "Skeleton" in classes and "PhysicsAsset" in classes,
           {"reported": reported, "folder": on_disk, "classes": classes})
    s = _settings(r, r.main_asset) or {}
    sk_sub = unreal.get_editor_subsystem(unreal.SkeletalMeshEditorSubsystem)
    normals = sk_sub.get_lod_build_settings(skel, 0).recompute_normals if isinstance(skel, unreal.SkeletalMesh) \
        else None
    _check(results, "skeletal_pipeline_override_took_effect", normals is False
           and s.get("RecomputeNormals") == "False" and s.get("Nanite") == "False", {"normals": normals, "report": s})
    _check(results, "skeletal_report_skeleton_matches", isinstance(skel, unreal.SkeletalMesh)
           and s.get("Skeleton") == _path(skel.get_editor_property("skeleton"))
           and s.get("PhysicsAsset") == _path(skel.get_editor_property("physics_asset")) != "", s)
    _check(results, "skeletal_report_assets_saved", r.saved and _saved(reported), reported)

    # Refusals: checked before anything is imported.
    def call(file_key, folder, pipeline):
        return lambda: _import(files[file_key], folder, "X_Refused", pipeline, [])
    _refusal(results, "refuses_unknown_pipeline_property",
             call("static", base + "/R1", ["MeshPipeline.bNoSuchSetting=True"]), base + "/R1",
             "BAD_OVERRIDE", "bNoSuchSetting")
    _refusal(results, "refuses_unparsable_pipeline_value",
             call("static", base + "/R2", ["MeshPipeline.bBuildNanite=Sometimes"]), base + "/R2",
             "BAD_OVERRIDE", "Sometimes")
    _refusal(results, "refuses_text_after_the_value",
             call("static", base + "/R11", ["MeshPipeline.bBuildNanite=False True"]), base + "/R11",
             "BAD_OVERRIDE", "False True")
    _refusal(results, "refuses_override_without_equals",
             call("static", base + "/R3", ["MeshPipeline.bBuildNanite"]), base + "/R3",
             "BAD_OVERRIDE", "Path=Value")
    _refusal(results, "refuses_pipeline_overrides_for_an_image",
             call("orm", base + "/R4", ["MeshPipeline.bBuildNanite=False"]), base + "/R4",
             "NOT_INTERCHANGE", "texture factory")
    # Read-only is refused outright, not reported as "matches no pipeline" after trying the others.
    _refusal(results, "refuses_read_only_pipeline_property",
             call("static", base + "/R8", ["MeshPipeline.LastSkeletalMeshImportContentType=All"]),
             base + "/R8", "BAD_OVERRIDE", "not editable", absent=("matches no pipeline",))
    # The sub-objects a path steps into are VisibleAnywhere: an override cannot repoint them.
    _refusal(results, "refuses_repointing_a_pipeline_sub_object",
             call("static", base + "/R12", ["MeshPipeline=None"]), base + "/R12", "BAD_OVERRIDE",
             ("'MeshPipeline'", "not editable"), absent=("matches no pipeline",))
    # A whole struct as text is refused: only scalar leaves, members of a struct by a dotted path.
    _refusal(results, "refuses_whole_struct_pipeline_value",
             call("static", base + "/R17", ["ImportOffsetTranslation=(X=1,Y=2,Z=3)"]), base + "/R17",
             "BAD_OVERRIDE", ("ImportOffsetTranslation", "dotted path"), absent=("matches no pipeline",))
    # Restore the variable to the value read before the test, not to a hard-coded one.
    original = unreal.SystemLibrary.get_console_variable_int_value(FBX_CVAR)
    unreal.SystemLibrary.execute_console_command(None, FBX_CVAR + " 0")
    try:
        r = _import(files["static"], base + "/R10", "X_Refused", ["MeshPipeline.bBuildNanite=False"], [])
    finally:
        unreal.SystemLibrary.execute_console_command(None, "%s %d" % (FBX_CVAR, original))
    restored = unreal.SystemLibrary.get_console_variable_int_value(FBX_CVAR)
    _refusal(results, "refuses_pipeline_overrides_when_fbx_is_not_interchange", lambda: r, base + "/R10",
             "NOT_INTERCHANGE", "Interchange", extra_ok=restored == original,
             extra={"cvar_before": original, "cvar_after": restored})

    # A failure in the import: reported, nothing claimed saved.
    r = _import(files["garbage"], base + "/Broken", "SM_Broken", [], [])
    _check(results, "import_failure_reported", not r.success and r.error_code == "IMPORT_FAILED" and not r.saved
           and r.error_message != "", {"code": r.error_code, "message": r.error_message})
    return True


def _asset_override_checks(results, base, files, expect):
    """Asset overrides, set after the import with the edit notifications, then saved."""
    # Skeletal: an asset override turns Nanite on after the import (the mesh pipeline's bBuildNanite is static-only);
    # an override for a class the file does not bring is listed, not an error.
    folder = base + "/SkeletalNanite"
    r = _import(files["skeletal"], folder, "SK_TestCube", [],
                ["SkeletalMesh:NaniteSettings.bEnabled=True", "Texture2D:SRGB=False"])
    skel = unreal.load_asset(r.main_asset) if r.main_asset else None
    nanite = isinstance(skel, unreal.SkeletalMesh) and skel.get_editor_property("nanite_settings").enabled
    s = _settings(r, r.main_asset) or {}
    _check(results, "skeletal_asset_override_took_effect", r.success and nanite and s.get("Nanite") == "True"
           and list(r.applied_asset_overrides) == [r.main_asset + ":NaniteSettings.bEnabled=True"],
           {"nanite": nanite, "report": s, "applied": list(r.applied_asset_overrides), "message": r.error_message})
    _check(results, "unmatched_asset_override_is_listed", r.success and list(r.unmatched_asset_overrides) == [
        "Texture2D:SRGB=False"], list(r.unmatched_asset_overrides))
    expect["skeletal_nanite"] = {"path": r.main_asset, "nanite": True}

    # Texture: asset overrides make an ORM mask linear; the image takes import_asset's texture-factory path.
    folder = base + "/Orm"
    r = _import(files["orm"], folder, "T_TestMask_ORM", [],
                ["Texture2D:SRGB=False", "Texture:CompressionSettings=TC_Masks"])
    tex = unreal.load_asset(r.main_asset) if r.main_asset else None
    state = _texture_state(tex) if tex else None
    s = _settings(r, r.main_asset) or {}
    _check(results, "texture_asset_overrides_took_effect", r.success and state == {"srgb": False,
                                                                                "compression": "TC_MASKS"},
           {"state": state, "message": r.error_message})
    _check(results, "texture_report_matches_texture", s.get("SRGB") == "False"
           and s.get("CompressionSettings") == "TC_Masks" and r.importer == "TextureFactory"
           and list(r.applied_asset_overrides) == [r.main_asset + ":SRGB=False",
                                                   r.main_asset + ":CompressionSettings=TC_Masks"],
           {"report": s, "importer": r.importer, "applied": list(r.applied_asset_overrides)})
    _check(results, "texture_report_saved", r.saved and _saved([r.main_asset]), r.main_asset)
    expect["orm"] = {"path": r.main_asset, "srgb": False, "compression": "TC_MASKS"}

    # Texture, compression only: the texture's own PostEditChangeProperty validation turns SRGB off for TC_Masks
    # (UTexture::ValidateSettingsAfterImportOrEdit), so SRGB ends False without being asked for. Only the edit
    # notification does that; setting the property alone leaves SRGB True.
    folder = base + "/OrmMasks"
    r = _import(files["orm"], folder, "T_TestMask_ORM", [], ["Texture:CompressionSettings=TC_Masks"])
    tex = unreal.load_asset(r.main_asset) if r.main_asset else None
    state = _texture_state(tex) if tex else None
    s = _settings(r, r.main_asset) or {}
    _check(results, "texture_compression_override_validates_srgb", r.success and state == {
        "srgb": False, "compression": "TC_MASKS"} and s.get("SRGB") == "False"
        and s.get("CompressionSettings") == "TC_Masks"
        and list(r.applied_asset_overrides) == [r.main_asset + ":CompressionSettings=TC_Masks"],
        {"state": state, "report": s, "applied": list(r.applied_asset_overrides), "message": r.error_message})
    expect["orm_masks"] = {"path": r.main_asset, "srgb": False, "compression": "TC_MASKS"}

    # Refusals: checked before anything is imported.
    def call(file_key, folder, asset):
        return lambda: _import(files[file_key], folder, "X_Refused", [], asset)
    _refusal(results, "refuses_unknown_asset_class",
             call("orm", base + "/R5", ["NoSuchAssetClass:SRGB=False"]), base + "/R5",
             "BAD_OVERRIDE", "NoSuchAssetClass")
    _refusal(results, "refuses_read_only_asset_property",
             call("orm", base + "/R6", ["Texture:AssetImportData=None"]), base + "/R6",
             "BAD_OVERRIDE", "not editable")
    _refusal(results, "refuses_unparsable_asset_value",
             call("orm", base + "/R7", ["Texture:CompressionSettings=TC_NoSuchSetting"]), base + "/R7",
             "BAD_OVERRIDE", ("TC_NoSuchSetting", "invalid value of"))
    _refusal(results, "refuses_asset_override_path_through_an_object",
             call("skeletal", base + "/R9", ["SkeletalMesh:Skeleton.PreviewForwardAxis=X"]), base + "/R9",
             "BAD_OVERRIDE", "Skeleton")
    # Every property on the path must be a Details panel setting: LightingGuid is not (UPROPERTY()), its member A is.
    _refusal(results, "refuses_asset_override_through_a_hidden_struct",
             call("orm", base + "/R13", ["Texture:LightingGuid.A=1"]), base + "/R13",
             "BAD_OVERRIDE", ("'LightingGuid'", "not editable"))
    # A read-only struct makes its members read-only: SolverIterations is VisibleAnywhere, JointIterations EditAnywhere.
    _refusal(results, "refuses_asset_override_through_a_read_only_struct",
             call("skeletal", base + "/R16", ["PhysicsAsset:SolverIterations.JointIterations=4"]), base + "/R16",
             "BAD_OVERRIDE", ("'SolverIterations'", "not editable"))
    # AssetUserData is EditAnywhere but holds instanced sub-objects.
    _refusal(results, "refuses_instanced_asset_property",
             call("orm", base + "/R14", ["Texture:AssetUserData=()"]), base + "/R14",
             "BAD_OVERRIDE", ("AssetUserData", "instanced"))
    # The reviewer's case: a whole struct as text would bypass the per-member checks (NaniteAssemblyData is not
    # EditAnywhere). Refused for its kind before any parse.
    _refusal(results, "refuses_whole_struct_asset_value",
             call("orm", base + "/R18", ["StaticMesh:NaniteSettings=(NaniteAssemblyData=(Nodes=()))"]),
             base + "/R18", "BAD_OVERRIDE", ("NaniteSettings", "dotted path"))
    _refusal(results, "refuses_invalid_class_path",
             call("orm", base + "/R15", ["/Script/Engine..Texture2D:SRGB=False"]), base + "/R15",
             "BAD_OVERRIDE", "no class named")

    # An asset override that fails after the import (seam): reported with what was made, nothing saved.
    folder = base + "/InjOverride"
    _seam("Fail", 2)
    try:
        r = _import(files["orm"], folder, "T_TestInjected", [], ["Texture2D:SRGB=False"])
    finally:
        _seam("Fail", 0)
    # The seam fails the override after the value was set: the report must describe the asset as it now is.
    tex = unreal.find_object(None, _obj(folder + "/T_TestInjected"))
    s = _settings(r, _obj(folder + "/T_TestInjected")) or {}
    _check(results, "override_failure_lists_assets", not r.success and r.error_code == "OVERRIDE_FAILED"
           and not r.saved and [a.path for a in r.assets] == [_obj(folder + "/T_TestInjected")]
           and tex is not None and not tex.get_editor_property("srgb") and s.get("SRGB") == "False"
           and _no_files(folder), {"code": r.error_code, "message": r.error_message, "report": s,
                                   "assets": [a.path for a in r.assets]})

    # A save failure after the overrides: reported with the assets as they ended, nothing claimed saved.
    folder = base + "/ReadOnly"
    first = _import(files["blue"], folder, "T_TestLocked", [], [])
    locked = _disk(folder + "/T_TestLocked") + ".uasset"
    if first.success and os.path.isfile(locked):
        before = os.path.getmtime(locked)
        os.chmod(locked, 0o444)
        try:
            r = _import(files["blue"], folder, "T_TestLocked", [], ["Texture2D:SRGB=False"])
        finally:
            os.chmod(locked, 0o666)
        s = _settings(r, first.main_asset) or {}
        _check(results, "save_failure_reported", not r.success and r.error_code == "SAVE_FAILED" and not r.saved
               and "T_TestLocked" in r.error_message and os.path.getmtime(locked) == before
               and [a.path for a in r.assets] == [first.main_asset] and s.get("SRGB") == "False",
               {"code": r.error_code, "message": r.error_message, "assets": [a.path for a in r.assets],
                "report": s})
    else:
        _check(results, "save_failure_reported", False, {"fixture": first.error_message})


def _saved_texture(file, path):
    """A texture imported and saved at path (import_asset saves), or None."""
    folder, asset = path.rsplit("/", 1)
    saved, _err = unreal.AssetDiscoveryService.import_asset(file, folder, asset)
    return unreal.load_asset(saved) if saved else None


def _dirty_stamp(tex):
    """Dirty the saved texture in memory and stamp its file: a save by the call under test would clean it."""
    tex.modify()
    file = _disk(tex.get_outermost().get_name()) + ".uasset"
    ok = bool(_dirty(tex)) and os.path.isfile(file) and tex.get_editor_property("srgb")
    return ok, (os.path.getmtime(file) if ok else None)


def _untouched(tex, mtime):
    """Not overridden (SRGB still True) and not saved by the call (still dirty, file unchanged)."""
    return (tex.get_editor_property("srgb") and _dirty(tex)
            and os.path.getmtime(_disk(tex.get_outermost().get_name()) + ".uasset") == mtime)


def _redirector_fixture(results, base, files, folder):
    """A redirector at <folder>/T_TestMoved to a texture outside folder. The rename leaves one only when a referencer
    is not loaded (AssetRenameManager.cpp ~1105), so a saved material references the texture and is unloaded first."""
    tex = _saved_texture(files["blue"], folder + "/T_TestMoved")
    detail = {"texture": _path(tex)}
    if tex:
        tools = unreal.AssetToolsHelpers.get_asset_tools()
        mat = tools.create_asset("M_TestRef", base + "/RedirRef", unreal.Material, unreal.MaterialFactoryNew())
        sample = unreal.MaterialEditingLibrary.create_material_expression(mat, unreal.MaterialExpressionTextureSample)
        sample.set_editor_property("texture", tex)
        unreal.MaterialEditingLibrary.connect_material_property(sample, "RGB", unreal.MaterialProperty.MP_BASE_COLOR)
        detail["material_saved"] = EAL.save_loaded_asset(mat, False)
        unreal.EditorLoadingAndSavingUtils.unload_packages([mat.get_outermost()])
        detail["renamed"] = EAL.rename_asset(folder + "/T_TestMoved", base + "/RedirTarget/T_TestMoved")
        tex = unreal.load_asset(base + "/RedirTarget/T_TestMoved")
        detail["resaved"] = bool(tex) and EAL.save_loaded_asset(tex, False)
    redirector = unreal.find_object(None, _obj(folder + "/T_TestMoved"))
    detail["redirector"] = redirector.get_class().get_name() if redirector else None
    if not tex or detail["redirector"] != "ObjectRedirector":
        # The rename fixed the referencer up instead of leaving a redirector: the state is not reachable here.
        results["details"]["fixture_in_folder_redirector_to_dirty_texture"] = detail
        results["not_run"].append("fixture_in_folder_redirector_to_dirty_texture")
        return None, None
    ok, mtime = _dirty_stamp(tex)
    _check(results, "fixture_in_folder_redirector_to_dirty_texture", ok, detail)
    return (tex, mtime) if ok else (None, None)


def _scope_checks(results, base, files, expect, pending):
    """DestinationFolder is used unchanged, and only what resolves into it is overridden and saved."""
    # A folder AssetTools would rewrite ("(1)" -> "_1_"): refused, nothing in either folder.
    folder = base + "/Props(1)"
    _refusal(results, "refuses_destination_assettools_would_rewrite",
             lambda: _import(files["static"], folder, "SM_TestSphere", [], []), folder, "INVALID_ARGUMENTS",
             ("Props(1)", "Props_1_"), extra_ok=not _assets_in(base + "/Props_1_")
             and not os.path.exists(_disk(base + "/Props_1_")))
    r = _import(files["static"], "/NoSuchMountT21/Folder", "X_Refused", [], [])
    _check(results, "refuses_unmounted_destination", not r.success and r.error_code == "INVALID_ARGUMENTS"
           and "not a mounted content folder" in r.error_message and len(r.assets) == 0,
           {"code": r.error_code, "message": r.error_message})

    # The importer reports an asset outside the folder (seam): listed in outside_assets, not overridden or saved.
    tex = _saved_texture(files["blue"], base + "/Outside/T_TestOutside")
    ok, mtime = _dirty_stamp(tex) if tex else (False, None)
    _check(results, "fixture_outside_texture_dirty", ok, _path(tex))
    folder = base + "/Scoped"
    if ok:
        outside = _obj(base + "/Outside/T_TestOutside")
        _seam("ExtraImportedPath", outside)
        try:
            r = _import(files["orm"], folder, "T_TestScoped", [], OUTSIDE_ASSET_OVERRIDES)
        finally:
            _seam("ExtraImportedPath", 0)
        _check(results, "outside_asset_excluded_from_overrides_and_saves", r.success
               and list(r.outside_assets) == [outside]
               and [a.path for a in r.assets] == [_obj(folder + "/T_TestScoped")] and _untouched(tex, mtime),
               {"message": r.error_message, "outside": list(r.outside_assets),
                "assets": [a.path for a in r.assets], "srgb": tex.get_editor_property("srgb"), "dirty": _dirty(tex)})
    else:
        results["not_run"].append("outside_asset_excluded_from_overrides_and_saves")
    # Seams set, folder outside /Game/VibeUETests/ (same prefix, no slash): ignored. Cleaned up right away.
    if ok:
        off = "/Game/VibeUETestsSeamOff_" + base.split("/ImportOptions_", 1)[1]
        if EAL.does_directory_exist(off) or os.path.exists(_disk(off)):
            raise RuntimeError("folder already exists: " + off)
        try:
            _seams_ignored(results, "seams_ignored_outside_test_folder", off, files, tex, mtime, pending)
        finally:
            _check(results, "cleanup_outside_test_folder", _unload_and_delete(off, None), off)
    else:
        results["not_run"] += SEAM_OFF_CHECKS

    # A redirector in the folder to an asset elsewhere (seam): scope is the resolved object's package.
    folder = base + "/Redir"
    tex, mtime = _redirector_fixture(results, base, files, folder)
    if tex:
        _seam("ExtraImportedPath", _obj(folder + "/T_TestMoved"))
        try:
            r = _import(files["orm"], folder, "T_TestScoped", [], OUTSIDE_ASSET_OVERRIDES)
        finally:
            _seam("ExtraImportedPath", 0)
        _check(results, "outside_redirect_target_excluded", r.success
               and list(r.outside_assets) == [_obj(folder + "/T_TestMoved")]
               and [a.path for a in r.assets] == [_obj(folder + "/T_TestScoped")] and _untouched(tex, mtime),
               {"message": r.error_message, "outside": list(r.outside_assets), "assets": [a.path for a in r.assets],
                "srgb": tex.get_editor_property("srgb"), "dirty": _dirty(tex)})
    else:
        results["not_run"].append("outside_redirect_target_excluded")

    # The main asset must itself resolve into the folder (seam): elsewhere or unresolved is IMPORT_FAILED.
    for name, main in (("main_asset_outside_folder_fails", _obj(base + "/Outside/T_TestOutside")),
                       ("main_asset_unresolved_fails", _obj(base + "/MainNone/T_Nope"))):
        folder = base + "/" + name
        _seam("MainAsset", main)
        try:
            r = _import(files["orm"], folder, "T_TestMain", [], [])
        finally:
            _seam("MainAsset", 0)
        _check(results, name, not r.success and r.error_code == "IMPORT_FAILED" and not r.saved
               and "main asset" in r.error_message and [a.path for a in r.assets] == [_obj(folder + "/T_TestMain")]
               and _no_files(folder), {"code": r.error_code, "message": r.error_message,
                                       "assets": [a.path for a in r.assets]})

    # Another reported path in the folder that resolves to no object (seam): IMPORT_FAILED naming it, nothing saved.
    folder = base + "/Unresolved"
    ghost = _obj(folder + "/T_Ghost")
    _seam("ExtraImportedPath", ghost)
    try:
        r = _import(files["orm"], folder, "T_TestMain", [], [])
    finally:
        _seam("ExtraImportedPath", 0)
    _check(results, "unresolved_in_folder_path_fails", not r.success and r.error_code == "IMPORT_FAILED"
           and not r.saved and ghost in r.error_message and [a.path for a in r.assets] == [_obj(folder + "/T_TestMain")]
           and list(r.outside_assets) == [] and _no_files(folder),
           {"code": r.error_code, "message": r.error_message, "assets": [a.path for a in r.assets]})

    # An error reported after the import made assets (seam): IMPORT_FAILED with what was made, nothing saved.
    folder = base + "/InjImport"
    _seam("Fail", 1)
    try:
        r = _import(files["orm"], folder, "T_TestInjected", [], [])
    finally:
        _seam("Fail", 0)
    _check(results, "import_failure_after_import_lists_assets", not r.success and r.error_code == "IMPORT_FAILED"
           and not r.saved and [a.path for a in r.assets] == [_obj(folder + "/T_TestInjected")]
           and _no_files(folder), {"code": r.error_code, "message": r.error_message,
                                   "assets": [a.path for a in r.assets]})


def _seams_ignored(results, prefix, folder, files, outside, mtime, pending):
    """Every seam set, but they may not act here: two imports behave normally (success, own asset only, nothing
    outside touched, the override applied, saved). The ignored-seams log line is checked later (pending)."""
    outside_path = _obj(_path(outside))
    for case, fail in (("a", 1), ("b", 2)):
        sub = "%s/Seams%s" % (folder, case.upper())
        own = _obj(sub + "/T_TestSeamsOff")
        _seam("ExtraImportedPath", outside_path)
        _seam("MainAsset", outside_path)
        _seam("Fail", fail)
        try:
            r = _import(files["orm"], sub, "T_TestSeamsOff", [], OUTSIDE_ASSET_OVERRIDES)
        finally:
            _seam("ExtraImportedPath", 0)
            _seam("MainAsset", 0)
            _seam("Fail", 0)
        tex = unreal.find_object(None, own)
        _check(results, "%s_%s_import_behaves_normally" % (prefix, case), r.success and r.error_code == ""
               and r.saved and r.main_asset == own and [a.path for a in r.assets] == [own]
               and list(r.outside_assets) == [] and list(r.applied_asset_overrides) == [own + ":SRGB=False"]
               and tex is not None and not tex.get_editor_property("srgb") and _saved([own])
               and _untouched(outside, mtime),
               {"code": r.error_code, "message": r.error_message, "main": r.main_asset,
                "assets": [a.path for a in r.assets], "outside": list(r.outside_assets),
                "applied": list(r.applied_asset_overrides), "outside_srgb": outside.get_editor_property("srgb"),
                "outside_dirty": _dirty(outside)})
        pending.append(("%s_%s_logged" % (prefix, case), IGNORED_LOG % sub))


async def _log_checks(results, pending):
    """One ignored-seams log line per import that set them (the needle holds the call's own folder)."""
    for _ in range(10):
        await asyncio.sleep(0.2)
    for name, needle in pending:
        count = _log_count(needle)
        _check(results, name, count == 1, {"needle": needle, "count": count})


# The outside asset is a texture like the import's: an override applied to it would turn its SRGB off.
OUTSIDE_ASSET_OVERRIDES = ["Texture2D:SRGB=False"]

SCOPE_CHECKS = [
    "refuses_destination_assettools_would_rewrite", "refuses_unmounted_destination",
    "fixture_outside_texture_dirty", "outside_asset_excluded_from_overrides_and_saves",
    "fixture_in_folder_redirector_to_dirty_texture", "outside_redirect_target_excluded",
    "main_asset_outside_folder_fails", "main_asset_unresolved_fails", "unresolved_in_folder_path_fails",
    "import_failure_after_import_lists_assets"]
PIPELINE_CHECKS = [
    "static_report_lists_every_created_asset", "static_report_assets_saved", "static_overrides_took_effect",
    "static_report_matches_mesh", "static_report_lists_applied_pipeline_overrides",
    "static_report_importer_is_interchange", "static_report_material_settings", "default_import_matches_import_asset",
    "skeletal_import_succeeds", "skeletal_report_lists_skeleton_and_physics_asset",
    "skeletal_pipeline_override_took_effect", "skeletal_report_skeleton_matches", "skeletal_report_assets_saved",
    "refuses_unknown_pipeline_property", "refuses_unparsable_pipeline_value", "refuses_text_after_the_value",
    "refuses_override_without_equals", "refuses_pipeline_overrides_for_an_image",
    "refuses_read_only_pipeline_property", "refuses_repointing_a_pipeline_sub_object",
    "refuses_whole_struct_pipeline_value", "refuses_pipeline_overrides_when_fbx_is_not_interchange",
    "import_failure_reported"]
SEAM_OFF_CHECKS = [
    "seams_ignored_outside_test_folder_a_import_behaves_normally", "seams_ignored_outside_test_folder_a_logged",
    "seams_ignored_outside_test_folder_b_import_behaves_normally", "seams_ignored_outside_test_folder_b_logged",
    "cleanup_outside_test_folder"]
SCOPE_CHECKS += SEAM_OFF_CHECKS
ASSET_OVERRIDE_CHECKS = [
    "skeletal_asset_override_took_effect", "unmatched_asset_override_is_listed",
    "texture_asset_overrides_took_effect", "texture_report_matches_texture", "texture_report_saved",
    "texture_compression_override_validates_srgb", "refuses_unknown_asset_class",
    "refuses_read_only_asset_property", "refuses_unparsable_asset_value",
    "refuses_asset_override_path_through_an_object", "refuses_asset_override_through_a_hidden_struct",
    "refuses_asset_override_through_a_read_only_struct",
    "refuses_instanced_asset_property", "refuses_whole_struct_asset_value", "refuses_invalid_class_path",
    "override_failure_lists_assets", "save_failure_reported"]


async def run():
    stamp = "%d_%s" % (int(time.time() * 1000), uuid.uuid4().hex[:8])
    base = "%s/ImportOptions_%s" % (ROOT, stamp)
    disk = _saved_dir(stamp)
    results = {"passed": [], "failed": [], "not_run": [], "details": {}}
    _cleanup_ownership_checks(results, stamp)
    expect = {"base": base, "disk": disk}
    if EAL.does_directory_exist(base) or os.path.exists(_disk(base)) or os.path.exists(disk):
        raise RuntimeError("run folder already exists: " + base)
    os.makedirs(disk)
    pending = []
    _check(results, "fixture_editor_started_with_test_seams_switch", _has_switch(), SWITCH)
    files = _make_fixtures(results, base, disk)
    _engine_checks(results, base, files)
    if _pipeline_checks(results, base, files, expect):
        _scope_checks(results, base, files, expect, pending)
        try:
            _asset_override_checks(results, base, files, expect)
        except Exception as exc:  # noqa: BLE001 - a build without asset overrides: a failed check, not a crash
            _check(results, ASSET_OVERRIDE_CHECKS[0], False, repr(exc))
            results["not_run"] += [n for n in ASSET_OVERRIDE_CHECKS[1:]]
    else:
        results["not_run"] += PIPELINE_CHECKS + SCOPE_CHECKS + ASSET_OVERRIDE_CHECKS
    await _log_checks(results, pending)
    results["details"]["expect"] = expect
    return results


async def run_no_switch():
    """In an editor started WITHOUT -VibeUETestSeams: an import into /Game/VibeUETests/ with every seam set behaves
    normally. Makes its own run folder and deletes it at the end."""
    stamp = "%d_%s" % (int(time.time() * 1000), uuid.uuid4().hex[:8])
    base = "%s/ImportOptions_%s" % (ROOT, stamp)
    disk = _saved_dir(stamp)
    results = {"passed": [], "failed": [], "not_run": [], "details": {}}
    if EAL.does_directory_exist(base) or os.path.exists(_disk(base)) or os.path.exists(disk):
        raise RuntimeError("run folder already exists: " + base)
    os.makedirs(disk)
    pending = []
    try:
        _check(results, "fixture_editor_started_without_test_seams_switch", not _has_switch(), SWITCH)
        files = {"orm": _png(os.path.join(disk, "T_TestMask_ORM.png"), (255, 140, 20)),
                 "blue": _png(os.path.join(disk, "T_TestFlatBlue.png"), (128, 128, 255))}
        tex = _saved_texture(files["blue"], base + "/Outside/T_TestOutside")
        ok, mtime = _dirty_stamp(tex) if tex else (False, None)
        _check(results, "fixture_outside_texture_dirty", ok, _path(tex))
        if ok:
            _seams_ignored(results, "seams_ignored_without_switch", base + "/NoSwitch", files, tex, mtime, pending)
        else:
            results["not_run"] += [n.replace("outside_test_folder", "without_switch") for n in SEAM_OFF_CHECKS[:4]]
        await _log_checks(results, pending)
    finally:
        _check(results, "cleanup", _unload_and_delete(base, disk), base)
    return results


def _owned_paths(base, disk):
    """(base, disk) when base is a run folder of this test (its generated run ID matched in full) and disk is None or
    that run's own Saved fixture folder; raises ValueError otherwise, before anything is touched."""
    m = OWNED_RE.fullmatch(base if isinstance(base, str) else "")
    if not m:
        raise ValueError("refusing to delete outside a run folder: %r" % (base,))
    # The editor that made the files may have had another user dir (a fresh process), so the Saved folder itself can
    # differ: require its last three parts to be exactly Saved/VibeUETests/ImportOptions_<this run ID>.
    tail = os.path.normcase(os.path.join("Saved", "VibeUETests", "ImportOptions_" + m.group(1)))
    full = os.path.normcase(os.path.abspath(disk)) if isinstance(disk, str) and disk else ""
    if disk is not None and (not full.endswith(os.sep + tail) or os.path.islink(full)):
        raise ValueError("refusing to delete %r: not the fixture folder of %s" % (disk, base))
    return base, disk


def _cleanup_ownership_checks(results, stamp):
    """Cleanup refuses paths it did not derive from a run ID (pure checks, nothing is deleted)."""
    base = "%s/ImportOptions_%s" % (ROOT, stamp)
    own = _saved_dir(stamp)
    cases = {"parent folder": (ROOT, None), "run ID with a suffix": (base + "_x", None),
             "subfolder": (base + "/Sub", None), "foreign disk folder": (base, os.path.dirname(own)),
             "another run's disk folder": (base, _saved_dir("1_00000000")),
             "disk folder not under Saved": (base, os.path.join(os.path.dirname(os.path.dirname(
                 os.path.dirname(own))), "Other", "VibeUETests", os.path.basename(own))),
             "empty disk folder": (base, "")}
    refused = {}
    for label, (b, d) in cases.items():
        try:
            _owned_paths(b, d)
            refused[label] = False
        except ValueError:
            refused[label] = True
    accepted = _owned_paths(base, _saved_dir(stamp)) == (base, _saved_dir(stamp))
    _check(results, "cleanup_refuses_paths_not_owned_by_the_run", all(refused.values()) and accepted,
           {"refused": refused, "own_paths_accepted": accepted})


def _unload_and_delete(base, disk):
    """Unload what this run saved under base, then delete only base's files and the fixture folder. Refuses (raises)
    a base or disk this run did not derive from its run ID."""
    base, disk = _owned_paths(base, disk)
    folder = _disk(base)
    packages = []
    for root, _dirs, names in os.walk(folder):
        for name in names:
            if name.endswith((".uasset", ".umap")):
                rel = os.path.relpath(os.path.join(root, name[:-7] if name.endswith(".uasset") else name[:-5]),
                                      folder).replace(os.sep, "/")
                package = unreal.find_package(base + "/" + rel)
                if package:
                    packages.append(package)
    if packages:
        unreal.EditorLoadingAndSavingUtils.unload_packages(packages)
    shutil.rmtree(folder, ignore_errors=True)
    if disk:
        shutil.rmtree(disk, ignore_errors=True)
    return not os.path.exists(folder) and not (disk and os.path.exists(disk))


READBACKS = (("static", "readback_static_overrides_saved"), ("default", "readback_default_import_kept_nanite"),
             ("skeletal_nanite", "readback_skeletal_nanite_saved"), ("orm", "readback_texture_saved"),
             ("orm_masks", "readback_texture_compression_validated_srgb_saved"))


def verify(expect):
    """Fresh process: the saved assets carry the applied settings; the default import kept the defaults."""
    results = {"passed": [], "failed": [], "not_run": [], "details": {}}
    base = expect["base"]
    m = OWNED_RE.fullmatch(base) if isinstance(base, str) and base.startswith(ROOT + "/") else None
    if not m:
        raise RuntimeError("refusing to verify outside a run folder: %r" % (base,))
    # The fixture folder must be Saved/VibeUETests/ImportOptions_<this run ID> (the run's editor had its own user
    # dir); anything else in the file is refused before anything is read or deleted.
    disk = _owned_paths(base, expect.get("disk"))[1]
    try:
        for key, check in READBACKS:
            want = expect.get(key)
            if not want:
                results["not_run"].append(check)
                continue
            asset = unreal.load_asset(want["path"])
            if key in ("static", "default"):
                got = {"nanite": asset.get_editor_property("nanite_settings").enabled} if asset else None
                if got is not None and "lod_group" in want:
                    got["lod_group"] = str(asset.get_editor_property("lod_group"))
            elif key == "skeletal_nanite":
                got = {"nanite": asset.get_editor_property("nanite_settings").enabled} if asset else None
            else:
                got = _texture_state(asset) if asset else None
            _check(results, check, got == {k: v for k, v in want.items() if k != "path"}, {"want": want, "got": got})
    finally:
        _check(results, "cleanup", _unload_and_delete(base, disk), base)
    return results
