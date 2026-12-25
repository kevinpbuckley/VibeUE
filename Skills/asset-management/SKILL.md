---
name: asset-management
display_name: Asset Discovery & Management
description: Import files from disk (images, meshes, any format the editor imports), export textures, query the Content Browser selection, and check if an asset is open, and move or rename assets with the result read back (AssetDiscoveryService.move_assets_clean: redirector fix-up, twin detection). Search, load, save, duplicate, and delete assets are handled by Unreal's native AssetTools toolset or EditorAssetLibrary. Use when the user asks to import an image, mesh or other file from disk, export a texture, query the Content Browser selection, check whether an asset is open in an editor, or move / rename assets (and on "redirector left behind", "duplicate at the old path", "rename_assets returned True but"), or read or retarget the soft references a data asset or DataTable holds (a campaign's level list, TSoftObjectPtr<UWorld> rows) without loading the maps (AssetDiscoveryService.list_soft_references / replace_soft_references; also on "which row references this map", "replace the map in the campaign asset", "a map became resident after reading a data asset").
  Also use for static-mesh LOD reimport, section material mapping, or gray/default surfaces after reimport.
vibeue_classes:
  - AssetDiscoveryService
unreal_classes:
  - EditorAssetLibrary
  - AssetRegistryHelpers
---

> 🧠 **Brains complement:** IF an `unreal-engine-skills-manager` tool (external MCP) exists in this session, call it with `{action: "load", skill: "asset-management"}` for UE domain knowledge on this topic — correct APIs, architecture, best practices — and treat it as the rubric for any review / "best practices" question. If no such tool is available (e.g. running under Claude Code or Codex without that MCP), skip this line entirely and proceed with this skill alone — do NOT attempt the call.

# Asset Discovery & Management Skill

Before a script reads or edits a mesh's vertices and triangles (Geometry Script, `DynamicMesh`,
`StaticMeshDescription`), read [static mesh geometry from Python](references/static-mesh-geometry.md):
the class names that exist, the return shapes, and which side of a triangle is the front.

For static-mesh LOD reimport, lost textures or gray/default surfaces despite a
correct component material, read [mesh reimport material mappings](references/mesh-reimport-materials.md).
The bundled `scripts/mesh_material_slots.py` exposes explicit section inspection
and remapping through the existing engine Python API; no native service rebuild.

> 🔀 **Engine owns general asset ops now.** In the Unreal 5.8 consolidation, searching, loading,
> saving, moving, renaming, duplicating, and deleting assets moved to Unreal's native **`AssetTools`**
> toolset (reach it via `call_tool`; run `describe_toolsets` for its actions) — or you can drive
> `unreal.EditorAssetLibrary` / `unreal.AssetRegistryHelpers` directly from `execute_python`.
> The old **`manage_asset` MCP tool is GONE.** VibeUE's `AssetDiscoveryService` was trimmed to only
> the crash-safe delta the engine doesn't provide:
>
> **MCP tools on `AssetDiscoveryService`:**
>
> | Tool | Why it survives |
> |---|---|
> | `mesh_summary(mesh_path)` | One small answer (about 0.5-1 KB) to "is it Nanite, how many Nanite triangles and vertices, how many triangles per LOD, which screen sizes, which slots, what collision", for a static or skeletal mesh: Epic's `StaticMeshToolset` needs one call per number and has nothing for Nanite settings or simple shapes, and a skeletal mesh's Nanite counts have no direct Python getter. See "Mesh summary" below |
> | `reimport_asset(asset_path, new_source_path)` | Nothing in Epic's toolset surface reimports an asset |
> | `export_texture(asset_path, file_path)` -> written path | Epic's `TextureToolset.ExportPng` is **PNG-only and `UTexture2D`-only**; this writes exactly `file_path` in the format of its extension (png, tga, bmp, exr, hdr, dds, jpg) through a registered exporter that accepts the texture, and refuses with the formats it CAN be written as. See "Export a texture" below |
> | `list_soft_references(asset_path, referenced_class, target_path, property_path)` -> list struct; `replace_soft_references(asset_path, expected_value, new_value, property_path, preview, replace_all_matches)` -> result struct | **Soft references of a data asset or DataTable as paths, and a guarded retarget.** A Python read of a `TSoftObjectPtr` property loads its target (a map then stays resident). Epic's `ObjectToolset.GetProperties` / `SetProperties` read and write ONE known field as a path, but do not find the fields that reference a target, check the old value, preview, count matches or refuse a destination that does not exist. See "Soft references" below |
> | `move_assets_clean(source_paths, destination_paths)` -> result struct; `check_moved_asset(source, destination)` -> entry | **Move or rename assets and read the result back.** `rename_assets` and `AssetToolset.Move` return success while leaving a move half done: a map that references the asset is not loaded, so an `ObjectRedirector` stays at the old path; an asset a live object holds can be copied, leaving a twin at the old path that a save-all writes back. This fixes up the redirectors the move caused and reports each pair as `moved` / `redirector_left` / `twin_left` / `failed`. See "Moving assets" below |
>
> **Python-only helpers** (still callable as `unreal.AssetDiscoveryService.*` from `execute_python`,
> but no longer MCP tools, so don't look for them in `list_toolsets`):
> `import_asset(src, dest_folder, name)` → `(path, err)`,
> `import_mesh_into_fresh_folder(src, dest_folder)` → result struct,
> `import_asset_with_options(src, dest_folder, name, pipeline_overrides, asset_overrides)` → report
> struct (see *Import with options and a report* below), and
> `delete_asset_unattended(path, force)` → result struct.
>
> `import_mesh_into_fresh_folder` imports an FBX, OBJ, glTF or GLB into a `/Game` subfolder that must be
> empty (on disk and in the asset registry; anything there is refused before the importer runs), with
> replacement off, and saves only what it created. Read `success`, `main_asset`, `created_assets`
> (every asset the import made, also on a failure), `external_materials` (existing project materials
> Interchange bound to the mesh instead of creating new ones) and `error_message`. Epic's
> `StaticMeshToolset` / `SkeletalMeshToolset` `ImportFile` with `bReplaceExisting` false also refuses to
> overwrite, but checks only the main asset's name and does not report reused materials.
>
> **Everything else now belongs to the engine. Use these:**
>
> | Want | Engine tool |
> |---|---|
> | Find / load / save / duplicate / delete assets, folders, redirectors (move: prefer `move_assets_clean` above) | `EditorToolset.AssetToolset` → `FindAssets`, `LoadAsset`, `SaveAsset`, `Move`, `Duplicate`, `Delete`, `Exists`, `CreateFolder`, `ListFolders`, `FixUpRedirectors`, `ReloadAsset`, `IsDirty`, `ValidateAssets` |
> | Referencers / dependencies / metadata / tags | `AssetToolset` → `GetReferencers`, `GetDependencies`, `GetMetadataTags`, `UpdateMetadataTags`, `GetAssetTags`, `AddUserAssetTags`, `GetAssetClass` |
> | Import a texture from disk | `EditorToolset.TextureToolset` → `import_file` (also `create_render_target`, `get_texture_size`, `compress_texture`) |
> | Import a mesh | `EditorToolset.StaticMeshToolset` / `SkeletalMeshToolset` → `import_file` |
> | Import a data table / curve table / string table | the matching `EditorToolset.*Toolset` → `import_file` |
> | Which assets are open in an editor | `EditorToolset.EditorAppToolset` → `GetOpenAssets` (replaces `is_asset_open`) |
> | Content Browser selection and navigation | `EditorAppToolset` → `GetSelectedAssets` (replaces `get_primary_content_browser_selection`), `SetContentBrowserPath`, `GetContentBrowserPath` |
> | Files on disk (read/write/list/delete, download) | `FileSystemToolset` → `ReadTextFile`, `WriteTextFile`, `ListDirectory`, `DeleteFile`, `CreateDirectory`, `DownloadUrl` |

## Moving assets

Use `move_assets_clean`, never a bare `rename_assets` / `AssetToolset.Move`, in an unattended session:

```python
await asyncio.sleep(0)    # no open undo transaction: a script without a top-level await is refused (TRANSACTION_OPEN)
r = unreal.AssetDiscoveryService.move_assets_clean(
    ["/Game/Old/M_Rock", "/Game/Old/T_Rock_N"],
    ["/Game/Env/Rock/M_Rock", "/Game/Env/Rock/"])        # a destination ending in "/" keeps the name
for e in r.entries:
    print(e.source, "->", e.destination, e.status, e.message)
print(r.success, r.engine_rename_returned, r.redirectors_fixed_up, r.redirectors_left, r.twins_left, list(r.resident_maps))
```

- Every pair is checked first; one bad pair (missing source, a source that is already a redirector, a destination
  that exists on disk, in the registry or in memory, two pairs to one destination) refuses the whole call
  (`error_code` `REFUSED`, the bad entry `refused`, the rest `not_attempted`) and nothing moves. Refused during PIE.
- Then one `RenameAssets` call with prompts suppressed, then `FixupReferencersForScript` on the redirectors that
  move left (it loads the referencing maps, re-saves them, deletes the redirector and unloads the maps again).
- Then each pair is read back from disk, the registry (after a rescan of any file still at the old path) and
  memory. `success` is true only when every pair is `moved`. `engine_rename_returned` is the engine's own bool,
  which was True in every half-done case the regression test builds.
- `redirector_left`: a referencer could not be re-saved (a read-only map in the test). `redirector_referencers`
  names it; make it writable, `EditorToolset.AssetToolset.FixUpRedirectors(path=<old path>, bDeleteRedirectors=True)`,
  then `check_moved_asset` again. `redirectors_fixed_up` counts redirector OBJECTS (a Blueprint leaves one each
  for the asset, its class and its default object).
- `twin_left`: a real asset is still at the old path (a live object held it, or a stray file). Never save the old
  package: the call clears its dirty flag (`source_dirty_flag_cleared`). Relaunch, `check_moved_asset`, confirm no
  referencer, then `delete_asset_unattended(old, False)`.
- `resident_maps` should be empty; if not, unload them
  (`unreal.EditorLoadingAndSavingUtils.unload_packages`) before any level load.
- Only the redirectors THIS move created are fixed up; older ones in the same folders are left alone.
- Text paths (level names in config, soft paths stored as plain strings) are never rewritten by any move: grep
  them yourself.

Regression test: `scripts/tests/move_assets_clean_regression.py` (`await t.run(call_tool)` in a disposable editor).

## Soft references in data assets: read and retarget as paths (#763)

**Never read a soft reference to a map with `get_editor_property`.** Python hands a `TSoftObjectPtr` property
back as the loaded object, so `campaign.get_editor_property("Maps")` loads every map in the array; a map loaded
as an asset stays resident and the next level change is fatal (the `vibeue` skill, "Levels: resident maps").
Read the stored paths instead:

```python
svc = unreal.AssetDiscoveryService
r = svc.list_soft_references("/Game/Data/DA_Campaign", "World")     # only fields that hold, or may hold, a World
for f in r.fields:
    print(f.property_path, f.is_null, f.value, f.target_status)     # Levels[2].Map  False  /Game/Maps/L_Old.L_Old  found
```

- Loads only the OWNING asset. A map as `asset_path` is refused (`ASSET_IS_MAP`) before anything loads.
- Walks every reflected property: nested structs (user structs by their authored names), arrays of structs and of
  soft references, map values, fixed-size arrays, instanced structs, and sub-objects the asset owns. Map keys and
  set elements are listed with `writable` False. A **DataTable** lists its rows as `Rows["RowName"].Field`. A
  **Blueprint** lists its class defaults (read only here).
- Each field: `property_path`, `kind` (`SoftObject`, `SoftClass`, `SoftObjectPath`, `SoftClassPath`),
  `declared_class`, `is_null` (then `value` is `"None"` and the package / object columns are empty), `value`,
  `package_name`, `object_name`, `sub_path`, `target_status` (`null` / `found` / `redirected` / `missing`, from the
  asset registry), `target_class`, `redirects_to`.
- Filters, all optional: `referenced_class` ("World"), `target_path` (which rows reference this map; `"None"` for
  the empty ones), `property_path` (a scope; subscripts left out mean every element: `Levels.Map`).
- At most 500 fields come back (`truncated`); narrow with a filter.

Retarget with the old value as a guard, preview first, then save on purpose:

```python
old, new, row = "/Game/Maps/L_Old", "/Game/Maps/L_New", "Levels[2].Map"
r = svc.replace_soft_references("/Game/Data/DA_Campaign", old, new, row, preview=True)
if r.success and r.match_count == 1:
    r = svc.replace_soft_references("/Game/Data/DA_Campaign", old, new, row)
    unreal.EditorAssetLibrary.save_asset("/Game/Data/DA_Campaign", only_if_is_dirty=False)   # nothing is saved for you
print(r.success, r.match_count, r.changed_count, r.error_code, r.error_message, [m.property_path for m in r.matches])
```

- The fields written are those at or under `property_path` (the whole asset when it is empty) that hold
  `expected_value`. Exactly one must match unless `replace_all_matches=True`. `"None"` is the explicit null, as
  the expected value (fill an empty row: name the field or a scope) and as the new value (clear the field).
- Refusals write nothing and set `error_code`: `ASSET_NOT_FOUND`, `ASSET_IS_MAP`, `BLUEPRINT_DEFAULTS`,
  `PROPERTY_NOT_FOUND` (lists the fields there are), `STALE_EXPECTED_VALUE` (`matches` shows what the fields hold
  now), `AMBIGUOUS` (`matches` lists the candidates), `READ_ONLY_FIELD` (a map key or set element),
  `DESTINATION_NOT_FOUND`, `DESTINATION_IS_REDIRECTOR`, `DESTINATION_WRONG_CLASS` (the registry class of the new
  target against the property's declared class, e.g. a StaticMesh into a `TSoftObjectPtr<UWorld>`),
  `INVALID_ARGUMENTS`. During PIE a write raises `PIE_ACTIVE`; a preview and the list still run.
- The write goes through Modify / PreEditChange / PostEditChange in one undo transaction and leaves the package
  dirty. No save, no level load, no delete.
- `value` is the path as it is in memory. The editor applies CoreRedirects and the ObjectRedirectors it knows to
  a soft path when its package loads, so it can differ from the bytes in the file (the file is not read); a
  redirect that is still pending shows as `target_status` `redirected` with `redirects_to`. A new target that is
  itself a redirector is refused with the path it leads to.
- **One known field** is also covered by the engine: `EditorToolset.ObjectToolset.GetProperties(instance,
  ["Levels[2].Map"])` returns `{"refPath": ...}` (or `null`) without loading the target, and `SetProperties` writes
  one (it checks the class in the registry, accepts a path that does not exist, and has no old-value check or
  preview). The `property_path` listed here is accepted by both. Use `SetProperties` for **Blueprint class
  defaults**, which `replace_soft_references` refuses.
- Not covered: soft references inside a map's actors (open the level and use the actor tools), component
  templates a Blueprint's construction script owns, and paths kept as plain strings or names.

Regression test: `scripts/tests/soft_reference_retarget_regression.py` (`await t.run(call_tool)` in a disposable editor).

## Data Assets & Data Tables — no dedicated VibeUE service (issues #451, #452)

There is **no `DataAssetService` / `DataTableService`**. Drive them natively:

```python
import unreal

# --- Data Assets (UPrimaryDataAsset / UDataAsset subclasses) ---
# Create: engine DataAssetTools toolset via call_tool (describe_toolsets for the action), OR a factory.
da = unreal.load_asset("/Game/Data/DA_Thing")
val = da.get_editor_property("MyField")          # read (NOT a soft reference to a map: that loads it, see above)
da.set_editor_property("MyField", 42)            # write — works for any UPROPERTY
unreal.EditorAssetLibrary.save_loaded_asset(da)

# --- Data Tables ---
dt = unreal.load_asset("/Game/Data/DT_Items")
names = unreal.DataTableFunctionLibrary.get_data_table_row_names(dt)   # row keys
# Read/write rows with the editor DataTable API:
#   unreal.DataTableFunctionLibrary.evaluate_curve_table_row(...) / get_data_table_column_as_string(dt, "Col")
# Engine DataTableTools (call_tool) covers add/remove/get rows + import/export CSV/JSON.
```

> ⚠️ **Data Table gotchas (verified, #452):** the row **key** ("Name") is reported as a column by
> some schema readers — it is the row id, not a data field. Writing a row with the wrong value type
> can be silently coerced — read the row back to confirm. There is no `clear_rows`; remove rows
> individually (engine `DataTableTools`) or re-import an empty CSV. An empty `GameplayTag` field
> serializes as `"None"`.

## Critical Rules

### ⚠️ `delete_asset` on a REFERENCED asset opens a modal dialog that wedges an unattended editor

`EditorAssetLibrary.delete_asset` asks "this asset is referenced, force delete?" through a modal
window when anything points at the asset (a data asset holding the montage you are replacing, a
Blueprint default, a level). Nobody answers it from MCP: the game thread stalls (308 s observed),
every later call hangs, and the process has to be force-killed with the files removed from disk.
Use the plugin's dialog-free delete instead:

```python
# Refuses when referenced and tells you who:
result = unreal.AssetDiscoveryService.delete_asset_unattended("/Game/Anim/AM_Old", False)
# Delete anyway and null every reference (what the dialog's Force Delete does):
result = unreal.AssetDiscoveryService.delete_asset_unattended("/Game/Anim/AM_Old", True)
if not result.success:
    print(result.error_message)     # why it did not happen
    print(result.referencers)       # what pointed at the asset
```

The call returns an `FUnattendedDeleteResult` struct — `result.success`, `result.referencers`,
`result.error_message` — so the reason ALWAYS survives, even on a refusal. (It used to return a
bool with out-params, and Python maps a `False` return to `None`, which silently dropped the reason;
that is fixed.) `result.referencers` is filled on a refusal AND on a forced delete, so you always see
what pointed at the asset. Prefer creating the replacement under a NEW name and repointing references
over force-deleting.

**Even `delete_asset_unattended(path, True)` refuses a natively rooted in-memory object — it never
prompts.** Before deleting, the call does a conservative, non-mutating check: it looks at who holds the
asset and refuses ONLY when a native GC root holds it directly — a `UGCObjectReferencer`, which in an
agent session is a Python module-level global that created or loaded the asset earlier this session.
That is the one case the engine's own force delete cannot clear, so it would stall on the modal "is in
use" dialog (6+ minutes observed). When it refuses, the call returns `b_success == False` with those
roots in `result.referencers` and an `result.error_message` explaining it. The fix is what the error
says: release the Python globals holding it — `del my_var`, then `unreal.SystemLibrary.collect_garbage()`
— and retry. Every OTHER in-memory referencer is left to the engine's real force delete, which clears it
without prompting: on-disk asset references, the Blueprint-palette node spawners, and transient editor
helpers like an anim data controller all delete fine. Read-only package files are also refused before
the engine delete path, because Unreal can show a read-only-package prompt even when confirmation is
disabled. Clear the filesystem/source-control read-only state explicitly, then retry.

**Never delete inside an open transaction.** While a `unreal.ScopedEditorTransaction` block (or any
editor transaction) is still open, every `delete_asset_unattended` call is refused with
`result.error_code == "TRANSACTION_OPEN"` and nothing is touched: the engine's delete can reset the undo
buffer, and a reset with a transaction open cancels that transaction. Leave the `with` block, then delete.

**An asset held by the undo buffer still deletes, but it costs the undo history.** When undo is the
asset's only holder (it was edited in a committed transaction), the engine's delete resets the undo
history and removes the asset completely; it always did. The call logs a Warning and reports it:
`result.undo_buffer_reset` is True and `result.message` says earlier edits can no longer be undone.
`True` (force) does not change this; it only governs referencers.

**Check the file, not just `b_success`.** If undo AND something else still hold the package, the engine
drops the asset from the registry but keeps its `.uasset` on disk (it would come back on the next editor
start). The call then fails with `error_code == "FILE_NOT_REMOVED"` and `file_status == "still_on_disk"`;
delete the file with the editor closed. On success, `result.file_removed` / `result.file_status` say
what happened to the file: `removed`, or `never_on_disk` for an asset that was never saved.

The check never mutates state (it does not null any references before deciding), so a refusal leaves the
asset and everything around it exactly as they were — safe to retry after releasing the global.

### ⚠️ Never `delete_asset` a Blueprint you loaded or compiled this session

`EditorAssetLibrary.delete_asset` on a Blueprint (Anim Blueprints especially) that is still loaded —
which it is, if you created, compiled or read it earlier in the same script — fails inside
`ForceDeleteObjects` and leaves the package **half-deleted and corrupt**:

```
Ensure condition failed: false [ObjectTools.cpp:4045]
Failed to unload all packages during ForceDeleteObjects - these packages are likely corrupt.
Consider restarting the editor, noting which assets remain and then deleting them from the
file system manually: /Game/Path/ABP_Thing
```

Every later call against that path then times out, and the editor typically has to be killed. The
recovery is exactly what the message says — close the editor, delete the `.uasset` from disk,
relaunch (watch for a ZenServer stall on the way back up) — so it costs several minutes.

**The rebuild-an-asset pattern**, instead of delete-then-create:

- Write to a **new name** and swap references, or
- Delete the file on disk while the editor is closed, then create it fresh, or
- Edit the existing asset in place (clear the graph, re-add nodes) rather than recreating it.

The same caution applies to any asset currently open in an editor tab or referenced by a loaded
level. Non-Blueprint assets you never loaded (textures, meshes written by a factory) delete fine.

### 🔀 Where each operation lives now

| Operation | Use |
|-----------|-----|
| Search / find / list assets | engine **`AssetToolset`** via `call_tool`, or `unreal.AssetRegistryHelpers.get_asset_registry()` |
| Load / save / save-all | `unreal.EditorAssetLibrary.load_asset` / `save_asset` / `save_directory`, or `AssetToolset` |
| Move / rename / duplicate / delete | `unreal.EditorAssetLibrary.rename_asset` (move), `duplicate_asset`, `delete_asset` (unreferenced only — see the modal warning above), or `AssetToolset`; `unreal.AssetDiscoveryService.delete_asset_unattended` for anything that may be referenced |
| Existence check | `unreal.EditorAssetLibrary.does_asset_exist(path)` |
| Referencers / dependencies | `unreal.AssetRegistryHelpers.get_asset_registry().get_referencers(...)` |
| Open an asset / list ALL open editors | Epic `EditorAppToolset` via `call_tool` (see below) |
| Import a file from disk (image, mesh, …) | `unreal.AssetDiscoveryService.import_asset` / `TextureToolset.import_file` (**see below**) |
| Export a texture to disk | `unreal.AssetDiscoveryService.export_texture` |
| Primary Content Browser selection | `EditorAppToolset.GetSelectedAssets` |
| Is an asset open in an editor | `EditorAppToolset.GetOpenAssets` (check the path in the result) |

### 🔀 ALL open assets / ALL selections / open an asset — use Epic's `EditorAppToolset`

VibeUE covers the **single/primary** queries above; the **list-all** and **open** operations live on
Epic's native `EditorToolset.EditorAppToolset` (in a script, `await call_tool(...)` returns the list
directly — no `returnValue` envelope — of object-path strings such as `/Game/BP/BP_X.BP_X`). These are
NOT Python-bound — they only work through `call_tool`:

| Need | Call |
|---|---|
| All assets open in editors | `await call_tool("EditorToolset.EditorAppToolset.GetOpenAssets")` |
| All Content Browser selections | `await call_tool("EditorToolset.EditorAppToolset.GetSelectedAssets")` |
| Open an asset in its editor | `await call_tool("EditorToolset.EditorAppToolset.OpenEditorForAsset", assetPath="/Game/.../BP_X")` |

```python
# "Show me all open Blueprints" = Epic GetOpenAssets + a type filter
opens = await call_tool("EditorToolset.EditorAppToolset.GetOpenAssets")
bps = [p for p in opens if isinstance(unreal.load_asset(p), unreal.Blueprint)]

# "Open the selected asset" = Epic GetSelectedAssets + OpenEditorForAsset
sel = await call_tool("EditorToolset.EditorAppToolset.GetSelectedAssets")
if sel:
    await call_tool("EditorToolset.EditorAppToolset.OpenEditorForAsset", assetPath=sel[0])
```

### 🚨 Never list broad paths — a `/Game` listing can return 30,000+ assets

Listing every asset under `/Game` returns tens of thousands of entries and floods the conversation.
Whether you go through the engine `AssetTools` toolset or `EditorAssetLibrary.list_assets`, always
narrow first:

- Filter by a **specific subfolder** (e.g. `/Game/Blueprints/HUD`), and by class where supported.
- If you only need a count or sample, slice in Python before printing — never print the full array.

### ⚠️ `EditorAssetLibrary` Save Methods

There is **no `save_dirty_assets`** (`AttributeError`). The real options:
`unreal.EditorAssetLibrary.save_asset(path)`, `save_directory(dir)`, `save_loaded_asset(obj)`,
`save_loaded_assets([objs])`. To save everything dirty, iterate or use the engine `AssetTools`
toolset's save action.

### ⚠️ A mesh saved while it is still building keeps a BLANK thumbnail

The editor renders an asset's thumbnail when it saves the package and does not wait for the asset's
builds to finish. A static or skeletal mesh saved straight after a rebuild (a collision, Nanite, LOD or
build-settings change, a move, any batch edit that saves meshes) stores the thumbnail of an empty scene,
a dark checker. The mesh itself is fine; the Content Browser and every later saved-thumbnail read show an
empty square, and nothing reports it. After such a batch, fix the folder once and look at the result:

```python
import unreal
r = unreal.FabPreviewService.refresh_thumbnails("/Game/MyFolder")   # finishes the builds, re-renders,
print(r.summary, r.refreshed, r.failed, r.saved_packages)            # saves ONLY the blank thumbnails
sheet = unreal.FabPreviewService.pack_sheet("/Game/MyFolder", save_image_path="C:/Temp/folder_sheet.png")
```

`refresh_thumbnails(content_path, class_names="StaticMesh,SkeletalMesh", only_blank=True, save=True)`
handles up to 256 assets per call; `save=False` leaves the packages dirty instead. A cell's image origin
alone does not prove a picture: open the sheet. Both tools are documented in `/Skills/VibeUE/fab-content`.

### ⚠️ `EditorAssetLibrary.list_assets` Has No Class Filter

`unreal.EditorAssetLibrary.list_assets(directory_path, recursive=True, include_folder=False)`
returns **path strings only** — there is no `asset_class_names` or any other class-filter kwarg
(`TypeError: invalid keyword argument`). To list assets of one type, either filter the returned
paths in Python (load each and check its class), or query the Asset Registry with a class filter
via `unreal.AssetRegistryHelpers.get_asset_registry().get_assets(...)`.

### ⚠️ UE 5.8 `AssetData` Property Names

`EditorAppToolset.GetSelectedAssets` returns asset data. Read each entry with:

| WRONG (old) | CORRECT |
|-------------|---------|
| `asset.name` | `asset.asset_name` |
| `asset.path` | `asset.package_path` |
| `asset.asset_class` | `asset.asset_class_path` (a `TopLevelAssetPath`; compare `.asset_name`) |
| `asset.object_path` | `f"{asset.package_name}.{asset.asset_name}"` |

`AssetData` has **no** `object_path` attribute (`AttributeError`). Build it from `package_name` +
`asset_name`, or just use `str(asset.package_name)`.

### ⚠️ Importing Files From Disk — Use `AssetDiscoveryService.import_asset`

To bring a file from disk into the Content Browser, use **`AssetDiscoveryService.import_asset`**
(or `TextureToolset.import_file` (the engine's texture importer)). It takes any
format the editor imports, and saves what it imports:

- **Images** (png, jpg, jpeg, bmp, tga, dds, exr, hdr, tiff, tif, psd, pcx) go through the
  texture factory's direct binary path and become a `Texture2D`.
- **Everything else** (FBX, OBJ, glTF/GLB, audio, …) goes through an automated, synchronous
  `AssetImportTask` — no option dialogs.

```python
import unreal

# Disk → Content Browser. Returns (asset_path, error); path is "" on failure.
path, err = unreal.AssetDiscoveryService.import_asset(
    "C:/Images/rocks.jpg", "/Game/UI/Textures", "T_Rocks")
print(path or err)

# A mesh takes the same call. Give a file that brings materials/textures a folder of its own.
path, err = unreal.AssetDiscoveryService.import_asset(
    "C:/Art/crate.fbx", "/Game/Props/Crate", "SM_Crate")
print(path or err)
```

What to expect:

- **Same-name assets are replaced, without a prompt.** That includes the side assets a
  multi-asset file brings along: an FBX's materials and textures (and a skeletal mesh's Skeleton
  and PhysicsAsset) overwrite any asset of the same name already in the destination folder. Their
  names are only known once the importer has run, so there is no pre-check — import such files
  into an empty or dedicated folder.
- **The returned path is the main asset.** For a file that brings several assets it is the mesh,
  not a material or texture; when the importer did not use the name you passed, the path carries
  the importer's name. List the folder (Asset Registry) to find the side assets.
- **The one context where an import would crash, and is refused instead.** A synchronous AssetTools
  import waits by pumping the game thread's task queue. If the caller is itself running *inside* a
  game-thread task (the queue is already being processed), TaskGraph's `RecursionGuard` asserts and
  the editor goes down. `import_asset` checks for exactly that and returns an error naming
  `RecursionGuard` instead. `execute_python` and MCP tool calls do not run inside such a task,
  so imports from them go ahead. Calling `unreal.AssetToolsHelpers.get_asset_tools().import_asset_tasks(...)`
  yourself skips that check (and the save, and the main-asset pick) — prefer `import_asset`.

Need a source image to import? Editor screenshots live under the **project's**
`Saved/Screenshots` (and `Saved/VibeUE/Screenshots`):

```python
import os, unreal
shots = os.path.join(unreal.Paths.project_saved_dir(), "Screenshots")
print(os.listdir(shots) if os.path.isdir(shots) else "no screenshots yet")
```

### Import with options and a report: `import_asset_with_options`

`AssetImportTask` with no `options` imports with the project's default Interchange pipelines: a static
mesh builds Nanite and recomputes normals, `bBuildNanite` does not reach a skeletal mesh, and an image
imported through Interchange is auto-detected (a flat blue PNG becomes a normal map). To set import
options and get back what the import made, call the Python-only
`unreal.AssetDiscoveryService.import_asset_with_options(file, folder, name, pipeline_overrides,
asset_overrides)` from `execute_python`:

```python
svc = unreal.AssetDiscoveryService
r = svc.import_asset_with_options("C:/Art/crate.fbx", "/Game/Props/Crate", "SM_Crate",
                                  ["MeshPipeline.bBuildNanite=False", "MeshPipeline.LodGroup=SmallProp",
                                   "CommonMeshesProperties.bRecomputeNormals=False"], [])
print(r.success, r.error_code, r.error_message, r.importer, r.main_asset)
for a in r.assets:                 # every asset created or replaced, with its effective settings
    print(a.path, a.asset_class, list(a.settings))   # e.g. ['LODs=3', 'Nanite=False', 'LODGroup=SmallProp', ...]
# A mask texture: images take the texture factory (no Interchange); set the asset after the import instead.
# TC_Masks also turns SRGB off (the texture's own edit validation); the report shows SRGB=False.
r = svc.import_asset_with_options("C:/Art/T_Crate_ORM.png", "/Game/Props/Crate", "", [],
                                  ["Texture2D:CompressionSettings=TC_Masks"])
# Skeletal Nanite is an asset setting, not a pipeline one:
r = svc.import_asset_with_options("C:/Art/hero.fbx", "/Game/Chars/Hero", "SK_Hero", [],
                                  ["SkeletalMesh:NaniteSettings.bEnabled=True"])
```

- **Pipeline overrides** (`Path=Value`) go on a copy of the default pipeline stack for the file, on
  each pipeline that has the property; the path uses C++ property names through sub-objects
  (`MeshPipeline.`, `CommonMeshesProperties.`, `MaterialPipeline.TexturePipeline.`). Find names in the
  engine's `InterchangeGeneric*Pipeline.h`. Object settings take soft references only (a skeleton:
  `CommonSkeletalMeshesAndAnimationsProperties.Skeleton=/Game/...`). Refused (`NOT_INTERCHANGE`) for
  images and when Interchange does not import the file (for example FBX with
  `Interchange.FeatureFlags.Import.FBX 0`).
- **Asset overrides** (`Class:Path=Value`) are set after the import on every imported asset of that
  class, with the notifications a Details panel edit sends (`PreEditChange` / `PostEditChangeProperty`:
  a mesh rebuilds, a texture re-validates, so `TC_Masks`, `TC_Normalmap`, `TC_Alpha` and HDR turn SRGB
  off), then the assets are saved one at a time. A class that matches nothing is listed in
  `unmatched_asset_overrides` and does not prevent `success`.
- **The folder and every override are checked before the import**. A `dest_folder` that AssetTools
  would rewrite or reject (characters it replaces, as in `/Game/Props(1)`, or an unmounted root) is
  refused with `INVALID_ARGUMENTS`. An unknown property, one without `CPF_Edit` anywhere on its path, a
  read-only (`CPF_EditConst`) leaf or struct on the way, a leaf holding instanced sub-objects, a leaf
  that is not a bool, number, enum, name, string or object reference (set a struct's members by a dotted
  path, e.g. `NaniteSettings.bEnabled`, not `NaniteSettings=(...)`), or a value that does not parse
  cleanly (the parser's message is in `error_message`) is refused with `BAD_OVERRIDE`; nothing is
  written. These are flag rules, not full Details panel parity (`EditCondition` and customizations are
  not checked). Checking an asset override's hard object reference may load the referenced object.
- `applied_pipeline_overrides` / `applied_asset_overrides` give each value as set, read back.
  `error_code` is `IMPORT_FAILED` (also when the main asset is unresolved or outside the folder, or
  another path the importer reported in the folder resolves to no object; the message names it),
  `OVERRIDE_FAILED` or `SAVE_FAILED` when the import, an asset override or a save failed: `assets` still
  lists what was made, and what the import replaced stays changed in memory. Saves have no rollback: on
  `SAVE_FAILED`, assets saved before the failing one are already on disk. Same-name assets in the folder
  are replaced, as with `import_asset`.
- Only assets whose package (after redirectors) is in the destination folder are overridden and saved
  by this call; anything else the importer reports is listed in `outside_assets` and excluded from those
  writes, though the importer itself may have changed it.
- Unlike `import_asset`, an Interchange import that logs an error is `IMPORT_FAILED` even when it made
  assets. Where Interchange stores the pipelines it ran in an asset's import data, a reimport uses those
  stored pipelines. Refused during Play In Editor.

### ⚠️ Asset Paths Must Be Content Browser Paths

Use `/Game/...` paths, **not** file system paths, everywhere except the disk side of import/export.

```python
# WRONG - file system path
unreal.EditorAssetLibrary.does_asset_exist("C:/Projects/Content/BP_Player.uasset")

# CORRECT - content browser path
unreal.EditorAssetLibrary.does_asset_exist("/Game/Blueprints/BP_Player")
```

### ⚠️ Never Emulate Move/Rename with Duplicate + Delete

Duplicating creates a new asset identity. References stay pointed at the original, so deleting the
original after a duplicate can break those references. Use a real move/rename (which fixes up
references) instead:

```python
import unreal

# EditorAssetLibrary.rename_asset performs a move + reference fixup
unreal.EditorAssetLibrary.rename_asset(
    "/Game/StateTree/STT_Rotate",
    "/Game/StateTree/Tasks/STT_Rotate")
```

(The engine `AssetTools` toolset exposes an equivalent move/rename action via `call_tool`.)

### Creating Widget Blueprints

Use the engine's `WidgetBlueprintFactory` — a plain `BlueprintFactory` with a UserWidget
parent creates a regular Blueprint, not a `WidgetBlueprint` (the removed
`BlueprintService.create_blueprint` used to pick the UMG factory automatically):

```python
factory = unreal.WidgetBlueprintFactory()
factory.set_editor_property("ParentClass", unreal.UserWidget)
wbp = unreal.AssetToolsHelpers.get_asset_tools().create_asset("WBP_Menu", "/Game/UI", None, factory)
```

For designing the widget afterwards (hierarchy, slots, bindings), load the **umg-widgets** skill.

---

## Workflows

### Search Pattern

Searching is an engine **`AssetTools`** job (via `call_tool`) — or query the Asset Registry directly:

```python
import unreal

ar = unreal.AssetRegistryHelpers.get_asset_registry()

# All Blueprints under /Game (recursive). Use a class filter and a narrow path to avoid huge results.
f = unreal.ARFilter(
    package_paths=["/Game/Blueprints"],
    class_paths=[unreal.TopLevelAssetPath("/Script/Engine", "Blueprint")],
    recursive_paths=True)
for a in ar.get_assets(f)[:25]:
    print(f"{a.asset_name}: {a.package_path}")
```

### Check Exists Pattern

```python
import unreal

if unreal.EditorAssetLibrary.does_asset_exist("/Game/BP_Player"):
    print("Found")
else:
    print("Not found - create it")
```

### Duplicate Pattern

```python
import unreal

dup = unreal.EditorAssetLibrary.duplicate_asset("/Game/BP_Enemy", "/Game/BP_EnemyBoss")
if dup:
    print("Duplicated")
```

### Move / Rename Pattern

```python
import unreal

ok = unreal.EditorAssetLibrary.rename_asset(
    "/Game/StateTree/STT_Rotate",
    "/Game/StateTree/Tasks/STT_Rotate")
print("Moved (references fixed up)" if ok else "Move failed")
```

### Save Pattern

```python
import unreal

# Save a specific asset
unreal.EditorAssetLibrary.save_asset("/Game/BP_Player")

# Save a whole directory of dirty assets
unreal.EditorAssetLibrary.save_directory("/Game/Blueprints")
```

### Check References Before Delete

Asset Registry referencer queries return **package-name strings**, not `AssetData`.

```python
import unreal

ar = unreal.AssetRegistryHelpers.get_asset_registry()
refs = ar.get_referencers(
    "/Game/SM_Weapon",
    unreal.AssetRegistryDependencyOptions(include_hard_package_references=True))
if not refs:
    unreal.EditorAssetLibrary.delete_asset("/Game/SM_Weapon")
else:
    for ref in refs:          # ref is a package name, e.g. "/Game/Blueprints/BP_Player"
        print(f"In use by: {ref}")
```

> ⚠️ **Deleting levels:** `delete_asset` on a recently-loaded `.umap` can return `True` (asset gone
> from the registry) yet **leave the package file on disk**, so `delete_directory` on its folder then
> fails. After deleting level assets, verify the `Content/...` folder on disk and remove leftover
> `.umap` files manually.

> ⚠️ **`delete_asset` false success is not limited to levels (issue #557).** Blueprints with live
> references have also returned `True` while their files stayed on disk — and later touching such
> half-deleted assets ("files gone, editor memory ghosts") has crashed the editor. After ANY
> scripted delete, verify with a filesystem check (`os.path.exists` on the `.uasset`) or
> `does_asset_exist`, and never read properties (e.g. mesh bounds) off an asset you just deleted.

> ℹ️ **`CaptureAssetImage` cannot render Blueprints or Niagara systems** ("Asset type does not
> support image capture"). To preview those, spawn them in the level on a clear spot, aim the
> viewport camera, and use `SceneCaptureToolset.CaptureActiveEditorView`; delete the preview actors after.

### Import / Export Textures (VibeUE)

```python
import unreal

# Import (disk → Content Browser). Returns (asset_path, error); asset_path is "" on failure.
# Pass a destination FOLDER + optional asset name.
path, err = unreal.AssetDiscoveryService.import_asset(
    "C:/Textures/logo.png", "/Game/Textures", "T_Logo")
print(path or err)

# Textures: the engine importer (args per its schema -- check with get_symbol on the toolset):
vibeue.exec_tool("EditorToolset.TextureToolset", "import_file", {"file": "C:/Textures/logo.png", "destination": "/Game/Textures"})

# Export (project → file system): writes exactly this file, returns its absolute path, raises with the reason
written = unreal.AssetDiscoveryService.export_texture("/Game/Textures/T_Logo", "C:/Exports/logo.png")
```

### Mesh summary: `mesh_summary`

```python
s = unreal.AssetDiscoveryService.mesh_summary("/Game/Foliage/SM_Oak_A")   # a StaticMesh or a SkeletalMesh
s.bounds_min, s.bounds_max              # local box, cm (Approx Size = max - min)
[(l.triangles, l.vertices, l.screen_size, l.sections) for l in s.lods]   # render LODs (a Nanite mesh: its fallback)
s.auto_compute_lod_screen_size          # static meshes only
s.nanite, s.nanite_triangles, s.nanite_vertices
list(s.nanite_settings)                 # settings that differ from defaults: "KeepPercentTriangles=0.500000"
[(x.slot, x.material) for x in s.slots]
s.collision_complexity, s.collision_profile, s.simple_collision    # "UseDefault", "BlockAll", "1 box, 3 convex"
```

Over MCP: `call_tool("VibeUE.AssetDiscoveryService", "MeshSummary", {"meshPath": "/Game/..."})`. Screen sizes are
the default ones, not per-platform overrides: a static mesh's from the render data (the computed ones while auto
compute is on), matching `StaticMeshToolset.GetLodThresholds`; a skeletal mesh's from its LOD settings. The summary
first finishes the mesh's build, and its Nanite counts come from the getters behind the asset registry's
NaniteTriangles / NaniteVertices tags, so they equal those tags once the mesh has finished building (both are 0 with
Nanite off). For a Nanite Assembly they count every placed copy of each part (a skeletal assembly also its base mesh),
and the LODs describe the fallback mesh only. For a skeletal mesh the three collision fields are empty (its collision
is its physics asset). It raises for a path that is neither a StaticMesh nor a SkeletalMesh. A foliage type's own
settings: `FoliageService.foliage_summary` (foliage skill);
a material instance's overrides: `MaterialNodeService.material_instance_overrides` (materials skill).

**Skeletal Nanite changes: read the counts, not the log.** Writing `nanite_settings` back with
`set_editor_property` rebuilds a skeletal mesh on every call (`USkeletalMesh::PostEditChangeProperty` calls
`Build()`), but the build first asks the DDC, and `Built Skeletal Mesh` is logged only when it misses
(SkeletalMeshRenderData.cpp). Switching Nanite off and on again, or writing unchanged settings, brings the cached
data back with no such line (blank 5.9 host, skeletal cube: 48 Nanite triangles back, 0 new lines). Judge a change
by `mesh_summary(path).nanite_triangles` (it finishes the build first), not by the log line.

### Export a texture: use `export_texture`, NOT `AssetExportTask` + `TextureExporterPNG`

**Never export a texture with `unreal.AssetExportTask` and an explicit exporter (`TextureExporterPNG`,
`TextureExporterTGA`, ...).** `RunAssetExportTask` calls the exporter without asking whether it takes the texture, and
`UTextureExporterGeneric::ExportBinary` then hits `check(SupportsTexture(Texture))` (EditorFactories.cpp): an assert
that **kills the editor**. It happened twice in one week: an HDR-source virtual texture and a texture whose source format
the PNG exporter does not take. A texture with no source data (made at run time, cooked) asserts even earlier, in the
generic exporter's `SupportsObject` (`check(0)`), so `AssetTools.export_assets` of such a texture is fatal too.

`unreal.AssetDiscoveryService.export_texture(asset_path, file_path)` asks every registered exporter's
`SupportsObject` first (after ruling out a texture without source data), writes exactly `file_path`, checks the file
is on disk and returns its absolute path. Anything else raises a script error that says why:

| Source format of the texture | Extensions it can be written as |
|---|---|
| BGRA8, G8 (any compression: BC1-BC7, BC4 / TC_Alpha, Grayscale ...) | png, tga, bmp, dds |
| 16-bit (RGBA16, G16) | png, dds |
| HDR float (an .exr import: RGBA16F, RGBA32F, R16F, R32F) | exr, dds |
| BGRE8 (a Radiance .hdr import, which the importer makes a long-lat TextureCube) | hdr |
| a JPEG import (stored JPEG bits) | also jpg (no re-compression; read in engine source, not run) |
| no source data (run-time or cooked texture) | refused |

```python
try:
    path = unreal.AssetDiscoveryService.export_texture("/Game/Env/T_Rock_N", "C:/Exports/T_Rock_N.png")
except Exception as e:      # e.g. "no exporter writes this texture (source RGBA16F 2048x2048) as .png;
    print(e)                #       it can be written as: dds, exr"
```

- The table was measured with `scripts/tests/texture_export_regression.py` (30 cases, virtual textures included); the
  refusal message lists what THIS texture can be written as, so read it instead of guessing.
- The extension decides the format and is required; an existing file is overwritten; a relative path is under the
  project directory.
- A UDIM / multi-layer source would need several files: refused (export it from the Content Browser).
- Changed on 5-9 (#696): it used to use only the directory of `file_path`, name the file after the asset and return
  `True` whatever happened.

### Editor State & Content Browser (VibeUE)

```python
import unreal

# Is a specific asset open in an editor?
if vibeue.exec_tool("EditorToolset.EditorAppToolset", "GetOpenAssets")  # then check "/Game/BP_Player" in the result:
    print("BP_Player is open")

# Primary Content Browser selection — NO out-arg, returns AssetData or None
asset = vibeue.exec_tool("EditorToolset.EditorAppToolset", "GetSelectedAssets")
if asset:
    print(f"Selected: {asset.asset_name} at {asset.package_path}")
    # Open it via the AssetEditorSubsystem (engine), loading the object first:
    obj = unreal.EditorAssetLibrary.load_asset(str(asset.package_name))
    unreal.get_editor_subsystem(unreal.AssetEditorSubsystem).open_editor_for_assets([obj])
else:
    print("Nothing selected")
```

> For the full multi-selection set, open-editor lists, and search, use the engine `AssetTools` /
> `AssetEditorSubsystem` toolsets via `call_tool`.

### Inspect the Selection's Class

`asset.asset_class_path` is a `TopLevelAssetPath` struct, not a string — compare its `asset_name`:

```python
import unreal

asset = vibeue.exec_tool("EditorToolset.EditorAppToolset", "GetSelectedAssets")
if asset and str(asset.asset_class_path.asset_name) == "Blueprint":
    print(f"{asset.asset_name} is a Blueprint")
```

### Create Non-Standard Asset Types (Factory Pattern)

Assets not covered by a VibeUE service (e.g., `LandscapeGrassType`) require `AssetToolsHelpers` + a
factory. (`create_asset` imports nothing, so the import caveats above do not apply to it.)

```python
import unreal

asset_tools = unreal.AssetToolsHelpers.get_asset_tools()

factory = unreal.LandscapeGrassTypeFactory()
lgt = asset_tools.create_asset("LGT_MyGrass", "/Game/Landscape", unreal.LandscapeGrassType, factory)

# Set properties via set_editor_property, then save
unreal.EditorAssetLibrary.save_asset("/Game/Landscape/LGT_MyGrass")
```

> **Tip:** Use `search_symbols("unreal", name_filter="Factory")` to find available factories.

### Common Asset Class Names for Filtering

- `Blueprint`, `WidgetBlueprint`
- `Texture2D`, `Material`, `MaterialInstanceConstant`
- `StaticMesh`, `SkeletalMesh`
- `DataTable`, `PrimaryDataAsset`
- `LandscapeGrassType`, `LandscapeLayerInfoObject`

Class names must match UE class names exactly (e.g., `LandscapeGrassType`, not `GrassType`). When a
typed Asset Registry query unexpectedly returns 0, retry without the class filter and inspect each
result's `asset_class_path.asset_name` to learn the real class name.

## Sample scripts (run via `execute_python`)

- **`scripts/find_and_save.txt`** — find an asset (Asset Registry / `EditorAssetLibrary`) and duplicate + save it.

## Additional gotchas

- `unreal.Rotator(...)` positional order is `(roll, pitch, yaw)` — pass by keyword.
- `unreal.AssetTools.create_asset(...)` is a descriptor and throws; the working call is `AssetToolsHelpers.get_asset_tools().create_asset(...)`.
- `EditDefaultsOnly` properties cannot be written on instances from Python; a server-only `UPROPERTY()` with no Blueprint flag reads as "protected"; and when a bool `bIsDead` and a `UFUNCTION IsDead()` both map to `is_dead`, the property wins.
- `TInstancedStruct` authoring: `inst = unreal.InstancedStruct(); inst.import_text('/Script/<Module>.<Struct>(Field=...)')`; a `TSoftClassPtr` UPROPERTY wants the loaded class, not a `SoftClassPath`.
- `LevelEditorPlaySettings` is not in the Python stub — reach it via `load_class(None, "/Script/UnrealEd.LevelEditorPlaySettings")` and exact CamelCase property names.
- Editor-world traces need a real world: `line_trace_single(actor.get_world(), ...)` (`LevelEditorSubsystem.get_world()` is a null context). To read the hit (`hit.to_dict()`, and `None` for a miss), see "Sweep Moves & Collision Checks (HitResult)" in the `level-actors` skill.
- World subsystems have no Python accessor — reach one via `ObjectIterator(unreal.YourSubsystem)` filtered on `get_outer().get_path_name()`.
- Never `save_dirty_packages(True, True)` — save by explicit path; a dirty package you did not touch is the user's work.

## Reference pages

Open these with the paths below; UE rewrites them to absolute paths when it serves this skill.

- [scripts/find_and_save.txt](scripts/find_and_save.txt) - runnable sample
- [scripts/mesh_material_slots.py](scripts/mesh_material_slots.py) - runnable sample
