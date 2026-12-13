"""Regression checks for AssetDiscoveryService.list_soft_references / replace_soft_references (#763).

Reading a TSoftObjectPtr<UWorld> property from editor Python loads the world, and a map loaded as an asset stays
resident (the next level change is then fatal). These two calls read and retarget soft references as paths. The
scenario is the issue's: three saved, UNLOADED worlds, a table-like data asset (a Blueprint PrimaryDataAsset class
with an array of user-struct rows, each a soft map field, a reward number and an unrelated soft reward item) with
a null row; list the paths, preview, replace one row, save on purpose, unload the asset and read it back.

Asserted after EVERY call: the open level and the resident-map set are what they were, and none of the three
worlds is in memory (unreal.find_object, which never loads).

Run from an execute_python script (top-level await) in a DISPOSABLE editor session; PIE must be stopped. It writes
under /Game/VibeUETests/SoftRef_<id> (deleted at the end) and loads no level:

    import sys
    sys.path.insert(0, r"<VibeUE>/scripts/tests")
    import soft_reference_retarget_regression as t
    await t.run(call_tool)                 # with_pie=False skips the Play-In-Editor refusal (needs a renderer)

Returns {"passed": [...], "failed": [...], "details": {...}}.
"""

import asyncio
import hashlib
import json
import os
import shutil
import uuid

import unreal
import vibeue

ROOT = "/Game/VibeUETests"
CUBE = "/Engine/BasicShapes/Cube.Cube"
SPHERE = "/Engine/BasicShapes/Sphere.Sphere"
CONE = "/Engine/BasicShapes/Cone.Cone"


def _check(results, name, ok, detail=None):
    (results["passed"] if ok else results["failed"]).append(name)
    if detail is not None:
        results["details"][name] = detail
    return ok


def _disk(package):
    content = unreal.Paths.convert_relative_path_to_full(unreal.Paths.project_content_dir())
    return os.path.join(content, package[len("/Game/"):].replace("/", os.sep))


def _sha(path):
    with open(path, "rb") as handle:
        return hashlib.sha1(handle.read()).hexdigest()


def _dirty(package):
    """True when the package is dirty in memory (unreal.Package has no is_dirty in Python)."""
    return package in [str(p) for p in unreal.PythonTools.get_dirty_packages(False)]


def _registry():
    return unreal.AssetRegistryHelpers.get_asset_registry()


def _obj(package):
    return "%s.%s" % (package, package.rsplit("/", 1)[1])


def _make_world(folder, name):
    """A saved map that is NOT in memory afterwards (created as an asset, saved, unloaded, collected)."""
    tools = unreal.AssetToolsHelpers.get_asset_tools()
    world = tools.create_asset(name, folder, unreal.World, unreal.WorldFactory())
    unreal.EditorAssetLibrary.save_loaded_asset(world, False)
    world = None
    package = folder + "/" + name
    unreal.EditorLoadingAndSavingUtils.unload_packages([unreal.find_package(package)])
    unreal.SystemLibrary.collect_garbage()
    return package


def _loaded(worlds):
    """The test worlds that are in memory, as an object or as a package. Looks; never loads."""
    return sorted(w for w in worlds if unreal.find_object(None, _obj(w)) is not None
                  or unreal.find_package(w) is not None)


def _world_state(worlds):
    """What no call here may change: the open level, the resident maps, and which test worlds are in memory."""
    editor_world = unreal.get_editor_subsystem(unreal.UnrealEditorSubsystem).get_editor_world()
    return {
        "level": editor_world.get_path_name() if editor_world else None,
        "resident": sorted(str(m) for m in unreal.PythonTools.get_resident_maps()),
        "loaded": _loaded(worlds),
    }


def _field(f):
    return {"path": f.property_path, "kind": f.kind, "declared": f.declared_class, "null": f.is_null,
            "value": f.value, "package": f.package_name, "object": f.object_name, "status": f.target_status,
            "class": f.target_class, "writable": f.writable}


def _values(svc, asset):
    """{property path: stored value} of every soft reference of the asset."""
    return {f.property_path: f.value for f in svc.list_soft_references(asset).fields}


def _result(r):
    return {"success": r.success, "preview": r.preview, "match_count": r.match_count,
            "changed_count": r.changed_count, "matches": [m.property_path for m in r.matches],
            "new_value": r.new_value, "dirty": r.package_dirty, "code": r.error_code, "message": r.error_message}


def _lower(value):
    """JSON with every key lower-cased (Epic's row JSON mixes authored and camelCase names)."""
    if isinstance(value, dict):
        return {str(k).lower(): _lower(v) for k, v in value.items()}
    if isinstance(value, list):
        return [_lower(v) for v in value]
    return value


def _raised(fn):
    try:
        fn()
    except Exception as exc:   # noqa: BLE001 - the text is the result
        return str(exc)
    return ""


async def _build_fixture(call_tool, base, a, b):
    """S_LevelRow {Map: SoftWorldReference, Reward: int, RewardItem: SoftObjectPath}; BP_LevelTable (PrimaryDataAsset)
    {Levels: [S_LevelRow], Maps: [soft Object], ByName: {Name: soft Object}, Pool: {soft Object}, Bonus:
    SoftWorldReference, SpawnClass: soft class of Actor, Payload: InstancedStruct}; DA_Levels with four rows, the
    last one null; DT_Levels with two rows whose soft references are still null. The data asset's soft references
    are written by Epic's ObjectToolset as paths, so nothing here loads a world either."""
    struct_ref = {"refPath": _obj(base + "/S_LevelRow")}
    uds = "EditorToolset.UserDefinedStructToolset."
    await call_tool(uds + "Create", folderPath=base, assetName="S_LevelRow")
    await call_tool(uds + "AddStructVariable", struct=struct_ref,
                    structType={"refPath": "/Script/Engine.SoftWorldReference"}, spec={"name": "Map"})
    await call_tool(uds + "AddVariable", struct=struct_ref, typeName="int", spec={"name": "Reward"})
    await call_tool(uds + "AddStructVariable", struct=struct_ref,
                    structType={"refPath": "/Script/CoreUObject.SoftObjectPath"}, spec={"name": "RewardItem"})
    await call_tool(uds + "RemoveVariable", struct=struct_ref, variableName="MemberVar_0")
    unreal.EditorAssetLibrary.save_asset(base + "/S_LevelRow", only_if_is_dirty=False)

    bpt = "BlueprintToolsets.BlueprintToolset."
    bp_ref = {"refPath": _obj(base + "/BP_LevelTable")}
    await call_tool(bpt + "Create", folderPath=base, assetName="BP_LevelTable",
                    assetType={"refPath": "/Script/Engine.PrimaryDataAsset"})
    await call_tool(bpt + "AddStructVariable", blueprint=bp_ref, variableName="Levels", structType=struct_ref,
                    options={"containerType": "Array"})
    await call_tool(bpt + "AddVariable", blueprint=bp_ref, variableName="Maps",
                    typeName="Array of Object Soft Object Reference")
    await call_tool(bpt + "AddVariable", blueprint=bp_ref, variableName="ByName",
                    typeName="Map of Name to Object Soft Object Reference")
    await call_tool(bpt + "AddVariable", blueprint=bp_ref, variableName="Pool",
                    typeName="Set of Object Soft Object Reference")
    await call_tool(bpt + "AddStructVariable", blueprint=bp_ref, variableName="Bonus",
                    structType={"refPath": "/Script/Engine.SoftWorldReference"})
    await call_tool(bpt + "AddVariable", blueprint=bp_ref, variableName="SpawnClass",
                    typeName="Actor Soft Class Reference")
    await call_tool(bpt + "AddStructVariable", blueprint=bp_ref, variableName="Payload",
                    structType={"refPath": "/Script/CoreUObject.InstancedStruct"})
    await call_tool(bpt + "CompileBlueprint", blueprint=bp_ref)
    unreal.EditorAssetLibrary.save_asset(base + "/BP_LevelTable", only_if_is_dirty=False)

    asset = base + "/DA_Levels"
    await call_tool("EditorToolset.DataAssetToolset.Create", folderPath=base, assetName="DA_Levels",
                    assetType={"refPath": _obj(base + "/BP_LevelTable") + "_C"})

    def row(world, reward, item):
        return {"map": {"worldAsset": {"refPath": _obj(world)} if world else None}, "reward": reward,
                "rewardItem": {"refPath": item} if item else None}

    values = {"levels": [row(a, 100, CUBE), row(b, 200, SPHERE), row(a, 300, CONE), row(None, 400, None)],
              "maps": [{"refPath": _obj(a)}, {"refPath": _obj(b)}],
              "byName": {"Boss": {"refPath": _obj(a)}},
              "pool": [{"refPath": _obj(b)}],
              "bonus": {"worldAsset": {"refPath": _obj(b)}}}
    await call_tool("EditorToolset.ObjectToolset.SetProperties", instance={"refPath": _obj(asset)},
                    values=json.dumps(values))
    unreal.EditorAssetLibrary.save_asset(asset, only_if_is_dirty=False)

    table = base + "/DT_Levels"
    table_ref = {"refPath": _obj(table)}
    dtt = "EditorToolset.DataTableToolset."
    await call_tool(dtt + "Create", folderPath=base, assetName="DT_Levels", schema=struct_ref)
    await call_tool(dtt + "AddRows", dataTable=table_ref, rowNames=["First", "Second"])
    # The table's soft references are filled by the test itself: SetRows takes the DataTable JSON format, not refPath.
    await call_tool(dtt + "SetRows", dataTable=table_ref,
                    values=json.dumps({"First": {"reward": 1}, "Second": {"reward": 2}}))
    unreal.EditorAssetLibrary.save_asset(table, only_if_is_dirty=False)
    return asset, table


async def run(call_tool, with_pie=True):
    results = {"passed": [], "failed": [], "details": {}}
    svc = unreal.AssetDiscoveryService
    base = "%s/SoftRef_%s" % (ROOT, uuid.uuid4().hex[:8])
    worlds = []
    try:
        await asyncio.sleep(0)   # no open undo transaction from here on
        a, b, c = (_make_world(base, name) for name in ("L_A", "L_B", "L_C"))
        worlds = [a, b, c]
        oa, ob, oc = _obj(a), _obj(b), _obj(c)
        before = _world_state(worlds)
        _check(results, "setup: the three worlds are saved and not in memory", before["loaded"] == []
               and all(os.path.exists(_disk(w) + ".umap") for w in worlds), before)

        def unchanged(step):
            now = _world_state(worlds)
            return _check(results, step + ": open level, resident maps and unloaded worlds unchanged", now == before,
                          None if now == before else {"before": before, "now": now})

        asset, table = await _build_fixture(call_tool, base, a, b)
        unchanged("fixture written with Epic's path-only SetProperties")
        row1 = "Levels[1].Map.WorldAsset"

        # --- List: every soft reference, as paths, with a distinct null row.
        listing = svc.list_soft_references(asset)
        fields = {f.property_path: _field(f) for f in listing.fields}
        unchanged("list")
        expected_paths = (["Levels[%d].%s" % (i, leaf) for i in range(4) for leaf in ("Map.WorldAsset", "RewardItem")]
                          + ["Maps[0]", "Maps[1]", 'ByName["Boss"]', "Pool[0]", "Bonus.WorldAsset", "SpawnClass"])
        _check(results, "list returns exactly the soft reference paths, in property order",
               [f.property_path for f in listing.fields] == expected_paths and listing.total_fields == len(expected_paths)
               and not listing.truncated, [f.property_path for f in listing.fields])
        got = fields.get(row1, {})
        _check(results, "a row's map field: path, package, object name, class and status",
               got == {"path": row1, "kind": "SoftObject", "declared": "/Script/Engine.World", "null": False,
                       "value": ob, "package": b, "object": "L_B", "status": "found",
                       "class": "/Script/Engine.World", "writable": True}, got)
        null_row = fields.get("Levels[3].Map.WorldAsset", {})
        _check(results, "the null row is distinct: is_null, value None, no package, status null",
               null_row.get("null") is True and null_row.get("value") == "None" and null_row.get("package") == ""
               and null_row.get("object") == "" and null_row.get("status") == "null", null_row)
        _check(results, "non-null rows are not flagged null",
               [fields[p]["null"] for p in expected_paths if p.startswith("Levels[0]")] == [False, False])
        item = fields.get("Levels[0].RewardItem", {})
        _check(results, "the unrelated reward field is listed as its own soft path",
               item.get("kind") == "SoftObjectPath" and item.get("value") == CUBE and item.get("class") == "/Script/Engine.StaticMesh",
               item)
        _check(results, "a set element is listed read-only, a map value writable",
               fields.get("Pool[0]", {}).get("writable") is False and fields.get('ByName["Boss"]', {}).get("writable") is True,
               {"pool": fields.get("Pool[0]"), "by_name": fields.get('ByName["Boss"]')})

        # --- Filters.
        by_class = [f.property_path for f in svc.list_soft_references(asset, "World").fields]
        _check(results, "ReferencedClass World: the declared World fields (null row included) and fields holding a world",
               by_class == [p for p in expected_paths if "RewardItem" not in p and p != "SpawnClass"], by_class)
        by_target = [f.property_path for f in svc.list_soft_references(asset, "", a).fields]
        _check(results, "TargetPath finds the rows that reference one map",
               by_target == ["Levels[0].Map.WorldAsset", "Levels[2].Map.WorldAsset", "Maps[0]", 'ByName["Boss"]'], by_target)
        by_null = [f.property_path for f in svc.list_soft_references(asset, "", "None").fields]
        _check(results, "TargetPath None finds the null fields",
               by_null == ["Levels[3].Map.WorldAsset", "Levels[3].RewardItem", "SpawnClass"], by_null)
        by_scope = [f.property_path for f in svc.list_soft_references(asset, "", "", "Levels.Map").fields]
        _check(results, "PropertyPath without subscripts scopes to every row's field",
               by_scope == ["Levels[%d].Map.WorldAsset" % i for i in range(4)], by_scope)
        by_row = [f.property_path for f in svc.list_soft_references(asset, "", "", "Levels[1]").fields]
        _check(results, "PropertyPath with a subscript scopes to one row",
               by_row == [row1, "Levels[1].RewardItem"], by_row)
        unchanged("filtered lists")

        epic = json.loads(await call_tool("EditorToolset.ObjectToolset.GetProperties",
                                          instance={"refPath": _obj(asset)}, properties=[row1, "Levels"]))
        _check(results, "the listed property path is also a path of Epic's ObjectToolset.GetProperties",
               (epic.get(row1) or {}).get("refPath") == ob, epic.get(row1))
        rewards_before = [(r.get("reward"), (r.get("rewardItem") or {}).get("refPath")) for r in epic["Levels"]]
        _check(results, "fixture rewards are in place",
               rewards_before == [(100, CUBE), (200, SPHERE), (300, CONE), (400, "")], rewards_before)
        unchanged("Epic GetProperties")

        values_before = _values(svc, asset)
        file_before = _sha(_disk(asset) + ".uasset")

        def untouched(step):
            now = _values(svc, asset)
            ok = now == values_before and not _dirty(asset) and _sha(_disk(asset) + ".uasset") == file_before
            return _check(results, step + ": no field changed, package not dirty, file unchanged", ok,
                          None if ok else {"changed": {k: [values_before.get(k), v] for k, v in now.items()
                                                       if values_before.get(k) != v}, "dirty": _dirty(asset)})

        # --- Preview: validates, reports the match, writes nothing.
        r = svc.replace_soft_references(asset, b, c, row1, preview=True)
        _check(results, "preview: success, one match, nothing changed",
               r.success and r.preview and r.match_count == 1 and r.changed_count == 0
               and [m.property_path for m in r.matches] == [row1] and r.matches[0].value == ob
               and r.new_value == oc and not r.package_dirty and r.error_code == "", _result(r))
        untouched("preview")
        unchanged("preview")

        # --- Refusals: each says what to do, and writes nothing.
        def refused(name, r, code, *needles):
            detail = _result(r)
            ok = (not r.success and r.error_code == code and r.changed_count == 0
                  and all(n in r.error_message for n in needles))
            _check(results, name, ok, detail)
            untouched(name)
            unchanged(name)
            return r

        refused("missing asset refused with ASSET_NOT_FOUND",
                svc.replace_soft_references(base + "/DA_Nope", b, c, row1), "ASSET_NOT_FOUND", "DA_Nope", "FindAssets")
        refused("missing destination refused with DESTINATION_NOT_FOUND",
                svc.replace_soft_references(asset, b, base + "/L_Nope", row1), "DESTINATION_NOT_FOUND", "L_Nope",
                "not in the asset registry")
        refused("wrong destination type refused with DESTINATION_WRONG_CLASS",
                svc.replace_soft_references(asset, b, CUBE, row1), "DESTINATION_WRONG_CLASS",
                "/Script/Engine.StaticMesh", "/Script/Engine.World", row1)
        r = refused("stale expected value refused with STALE_EXPECTED_VALUE",
                    svc.replace_soft_references(asset, a, c, row1), "STALE_EXPECTED_VALUE", ob, "ListSoftReferences")
        _check(results, "stale: Matches shows what the field holds now",
               [(m.property_path, m.value) for m in r.matches] == [(row1, ob)], _result(r))
        r = refused("ambiguous field refused with AMBIGUOUS",
                    svc.replace_soft_references(asset, a, c), "AMBIGUOUS", "Levels[0].Map.WorldAsset",
                    "Levels[2].Map.WorldAsset", "bReplaceAllMatches")
        _check(results, "ambiguous: MatchCount and Matches name every candidate",
               r.match_count == 4 and [m.property_path for m in r.matches] == by_target, _result(r))
        r = refused("ambiguous inside a scope refused too",
                    svc.replace_soft_references(asset, a, c, "Levels.Map"), "AMBIGUOUS", "PropertyPath")
        _check(results, "ambiguous scope: two rows", r.match_count == 2, _result(r))
        refused("unknown property path refused with PROPERTY_NOT_FOUND",
                svc.replace_soft_references(asset, b, c, "Levels[9].Map.WorldAsset"), "PROPERTY_NOT_FOUND", row1)
        refused("a set element refused with READ_ONLY_FIELD",
                svc.replace_soft_references(asset, b, c, "Pool[0]"), "READ_ONLY_FIELD", "set element")
        refused("empty expected value refused", svc.replace_soft_references(asset, "", c, row1),
                "INVALID_ARGUMENTS", "ExpectedValue")
        refused("empty new value refused (None is the explicit null)", svc.replace_soft_references(asset, b, "", row1),
                "INVALID_ARGUMENTS", "None")
        refused("null expected value with no property path refused",
                svc.replace_soft_references(asset, "None", c), "INVALID_ARGUMENTS", "PropertyPath")
        refused("a map as the asset refused with ASSET_IS_MAP, and not loaded",
                svc.replace_soft_references(a, b, c), "ASSET_IS_MAP", "GetReferencers")
        text = _raised(lambda: svc.list_soft_references(a))
        _check(results, "list on a map raises ASSET_IS_MAP", "ASSET_IS_MAP" in text, text)
        text = _raised(lambda: svc.list_soft_references(base + "/DA_Nope"))
        _check(results, "list on a missing asset raises ASSET_NOT_FOUND", "ASSET_NOT_FOUND" in text, text)
        unchanged("list refusals")
        refused("a Blueprint refused with BLUEPRINT_DEFAULTS and the engine route",
                svc.replace_soft_references(base + "/BP_LevelTable", "None", c, "Bonus.WorldAsset"),
                "BLUEPRINT_DEFAULTS", "ObjectToolset.SetProperties")
        bp_list = svc.list_soft_references(base + "/BP_LevelTable")
        _check(results, "a Blueprint lists its class defaults, with a note",
               [f.property_path for f in bp_list.fields] == ["Bonus.WorldAsset", "SpawnClass"]
               and "class defaults" in bp_list.note,
               {"fields": [f.property_path for f in bp_list.fields], "note": bp_list.note})
        unchanged("Blueprint list")

        # --- The MCP route (what an agent without Python calls).
        mcp = await call_tool("VibeUE.AssetDiscoveryService.ListSoftReferences", assetPath=asset, targetPath=b,
                              propertyPath="Levels")
        mcp_fields = mcp.get("fields", []) if isinstance(mcp, dict) else []
        _check(results, "MCP ListSoftReferences returns the row",
               [f.get("propertyPath") for f in mcp_fields] == [row1] and mcp_fields[0].get("bIsNull") is False
               and mcp_fields[0].get("packageName") == b, mcp)
        mcp = await call_tool("VibeUE.AssetDiscoveryService.ReplaceSoftReferences", assetPath=asset, expectedValue=b,
                              newValue=c, propertyPath=row1, bPreview=True)
        _check(results, "MCP ReplaceSoftReferences preview returns the result struct",
               isinstance(mcp, dict) and mcp.get("bSuccess") is True and mcp.get("matchCount") == 1
               and mcp.get("changedCount") == 0, mcp)
        untouched("MCP preview")
        unchanged("MCP calls")

        # --- Play-In-Editor: a write is refused with the shared PIE_ACTIVE text; reads and previews still run.
        if with_pie:
            async with vibeue.pie_session(640, 360, warmup_s=1.0):
                _check(results, "PIE is running", bool(unreal.PythonTools.is_play_session_running()))
                text = _raised(lambda: svc.replace_soft_references(asset, b, c, row1))
                _check(results, "PIE: the write is refused with PIE_ACTIVE",
                       "PIE_ACTIVE: AssetDiscoveryService.replace_soft_references refused" in text
                       and "Stop PIE first" in text, text)
                r = svc.replace_soft_references(asset, b, c, row1, preview=True)
                _check(results, "PIE: a preview still runs", r.success and r.match_count == 1 and r.changed_count == 0,
                       _result(r))
                _check(results, "PIE: the list still runs", _values(svc, asset) == values_before)
                _check(results, "PIE: no test world was loaded", _loaded(worlds) == [], _loaded(worlds))
            await asyncio.sleep(0)
            untouched("after PIE")
            unchanged("after PIE")
        else:
            results["details"]["PIE"] = "skipped (with_pie=False)"

        # --- Replace exactly one row. Nothing is saved for the caller.
        r = svc.replace_soft_references(asset, b, c, row1)
        _check(results, "replace: one match, one field changed, package dirty",
               r.success and not r.preview and r.match_count == 1 and r.changed_count == 1 and r.new_value == oc
               and r.package_dirty and r.error_code == "" and r.matches[0].value == ob, _result(r))
        unchanged("replace")
        values_after = _values(svc, asset)
        changed = {k: [values_before[k], v] for k, v in values_after.items() if values_before[k] != v}
        _check(results, "replace changed exactly that row", changed == {row1: [ob, oc]}, changed)
        _check(results, "replace did not save: the file is unchanged and the package is dirty",
               _sha(_disk(asset) + ".uasset") == file_before and _dirty(asset))
        epic = json.loads(await call_tool("EditorToolset.ObjectToolset.GetProperties",
                                          instance={"refPath": _obj(asset)}, properties=["Levels"]))
        rewards_after = [(r.get("reward"), (r.get("rewardItem") or {}).get("refPath")) for r in epic["Levels"]]
        _check(results, "the reward fields of every row are unchanged", rewards_after == rewards_before, rewards_after)
        _check(results, "Epic reads the new map on that row, the old ones on the others",
               [((r.get("map") or {}).get("worldAsset") or {}).get("refPath") for r in epic["Levels"]]
               == [oa, oc, oa, None], epic["Levels"])
        r = svc.replace_soft_references(asset, b, c, row1)
        _check(results, "the same call again is stale, not a second write",
               not r.success and r.error_code == "STALE_EXPECTED_VALUE" and r.changed_count == 0, _result(r))
        unchanged("stale repeat")

        # --- Save on purpose, drop the asset from memory, read it back from disk.
        unreal.EditorAssetLibrary.save_asset(asset, only_if_is_dirty=False)
        _check(results, "explicit save wrote the file", _sha(_disk(asset) + ".uasset") != file_before
               and not _dirty(asset))
        unchanged("save")
        listing = fields = bp_list = None
        unreal.EditorLoadingAndSavingUtils.unload_packages([unreal.find_package(asset)])
        unreal.SystemLibrary.collect_garbage()
        await asyncio.sleep(0)
        _check(results, "the owning asset was unloaded before the read-back",
               unreal.find_object(None, _obj(asset)) is None)
        reread = _values(svc, asset)
        _check(results, "read back after save and reload: the new value, every other field as before",
               reread == dict(values_before, **{row1: oc}),
               {k: [values_before[k], v] for k, v in reread.items() if values_before[k] != v})
        unchanged("read back")

        # --- Null on purpose, a null row filled, and an explicit all-matches switch.
        null_path = "Levels[3].Map.WorldAsset"
        r = svc.replace_soft_references(asset, "None", a, null_path)
        _check(results, "a null row is filled when None is the expected value",
               r.success and r.changed_count == 1 and _values(svc, asset)[null_path] == oa, _result(r))
        r = svc.replace_soft_references(asset, a, "None", null_path)
        cleared = svc.list_soft_references(asset, "", "", null_path).fields[0]
        _check(results, "None as the new value clears the field",
               r.success and r.changed_count == 1 and r.new_value == "None" and cleared.is_null and cleared.value == "None",
               _result(r))
        r = svc.replace_soft_references(asset, a, c, "Levels.Map", replace_all_matches=True)
        now = _values(svc, asset)
        _check(results, "bReplaceAllMatches writes every match in the scope and nothing outside it",
               r.success and r.match_count == 2 and r.changed_count == 2
               and [now["Levels[%d].Map.WorldAsset" % i] for i in range(4)] == [oc, oc, oc, "None"]
               and now["Maps[0]"] == oa and now['ByName["Boss"]'] == oa and now["Bonus.WorldAsset"] == ob, _result(r))
        r = svc.replace_soft_references(asset, a, c, 'ByName["Boss"]')
        _check(results, "a map value is written by its key", r.success and r.changed_count == 1
               and _values(svc, asset)['ByName["Boss"]'] == oc, _result(r))
        unchanged("null, all-matches and map-value writes")

        # --- A soft CLASS field: the new target must be a class that derives from the declared one.
        spawn = svc.list_soft_references(asset, "", "", "SpawnClass").fields[0]
        _check(results, "a soft class field is listed with its declared class",
               (spawn.kind, spawn.declared_class, spawn.is_null) == ("SoftClass", "/Script/Engine.Actor", True), _field(spawn))
        r = svc.replace_soft_references(asset, "None", "/Script/Engine.Texture2D", "SpawnClass")
        _check(results, "soft class: a class outside the declared one is DESTINATION_WRONG_CLASS",
               not r.success and r.error_code == "DESTINATION_WRONG_CLASS" and "/Script/Engine.Actor" in r.error_message,
               _result(r))
        r = svc.replace_soft_references(asset, "None", base + "/BP_LevelTable", "SpawnClass")
        _check(results, "soft class: a Blueprint asset path is refused and the _C path is named",
               not r.success and r.error_code == "DESTINATION_WRONG_CLASS" and "BP_LevelTable_C" in r.error_message,
               _result(r))
        r = svc.replace_soft_references(asset, "None", "/Script/Engine.Pawn", "SpawnClass")
        _check(results, "soft class: a subclass of the declared class is written",
               r.success and r.changed_count == 1 and _values(svc, asset)["SpawnClass"] == "/Script/Engine.Pawn", _result(r))

        # --- An instanced struct's fields, and a sub-object the asset owns, are part of the walk.
        # (Written through Epic's tool: wrapping the instance in Python would pin its Blueprint class until restart.)
        await call_tool("EditorToolset.ObjectToolset.SetProperties", instance={"refPath": _obj(asset)},
                        values=json.dumps({"payload": {"_structType": "/Script/Engine.SoftWorldReference",
                                                       "worldAsset": {"refPath": ob}}}))
        r = svc.replace_soft_references(asset, b, a, "Payload.WorldAsset")
        _check(results, "a field inside an instanced struct is listed and written",
               r.success and r.changed_count == 1 and _values(svc, asset).get("Payload.WorldAsset") == oa, _result(r))
        cue = svc.list_soft_references("/Engine/EditorSounds/Notifications/CompileSuccess_Cue")
        _check(results, "a sub-object the asset owns is walked (a SoundCue's wave player)",
               [(f.property_path, f.target_class) for f in cue.fields]
               == [("FirstNode.SoundWaveAssetPtr", "/Script/Engine.SoundWave")],
               [(f.property_path, f.value, f.target_class) for f in cue.fields])
        unchanged("soft class, instanced struct and sub-object")

        # --- DataTable rows are not UPROPERTY storage: they are listed and written as Rows["Name"].Field.
        first, second = 'Rows["First"].Map.WorldAsset', 'Rows["Second"].Map.WorldAsset'
        fills = [svc.replace_soft_references(table, "None", a, first),
                 svc.replace_soft_references(table, "None", CUBE, 'Rows["First"].RewardItem'),
                 svc.replace_soft_references(table, "None", b, second)]
        _check(results, "DataTable: null row fields are filled by path",
               all(r.success and r.changed_count == 1 for r in fills), [_result(r) for r in fills])
        t_list = svc.list_soft_references(table)
        t_fields = [(f.property_path, f.value) for f in t_list.fields]
        _check(results, "a DataTable lists its rows",
               t_fields == [(first, oa), ('Rows["First"].RewardItem', CUBE), (second, ob), ('Rows["Second"].RewardItem', "None")]
               and "DataTable" in t_list.note, {"fields": t_fields, "note": t_list.note})
        r = svc.replace_soft_references(table, a, c, first)
        rows = _lower(json.loads(await call_tool("EditorToolset.DataTableToolset.GetRows",
                                                 dataTable={"refPath": _obj(table)}, rowNames=["First", "Second"])))
        row_first, row_second = rows.get("first", {}), rows.get("second", {})
        _check(results, "a DataTable row is retargeted, its other columns and the other row are not",
               r.success and r.changed_count == 1 and _dirty(table)
               and (row_first.get("map") or {}).get("worldasset") == oc and row_first.get("reward") == 1
               and "Cube" in json.dumps(row_first.get("rewarditem"))
               and (row_second.get("map") or {}).get("worldasset") == ob and row_second.get("reward") == 2,
               {"result": _result(r), "rows": rows})
        unchanged("DataTable")
    except Exception as exc:   # noqa: BLE001 - report, then clean up
        _check(results, "no exception", False, repr(exc))
    finally:
        await asyncio.sleep(0)
        for name in ("DT_Levels", "DA_Levels", "BP_LevelTable", "S_LevelRow", "L_A", "L_B", "L_C"):
            if _registry().get_assets_by_package_name(base + "/" + name):
                unreal.AssetDiscoveryService.delete_asset_unattended(base + "/" + name, True)
                await asyncio.sleep(0)
        unreal.SystemLibrary.collect_garbage()
        shutil.rmtree(_disk(base), ignore_errors=True)
        _check(results, "cleanup removed the test folder and left no map resident", not os.path.exists(_disk(base))
               and len(_registry().get_assets_by_path(base, recursive=True)) == 0
               and list(unreal.PythonTools.get_resident_maps()) == [],
               [str(m) for m in unreal.PythonTools.get_resident_maps()])
    return results
