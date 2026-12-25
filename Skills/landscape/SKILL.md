---
name: landscape
display_name: Landscape Terrain
description: Create and edit landscape terrain — heightmaps, sculpting, paint layers, terrain analysis, mesh projection, and procedural features like mountains/valleys/craters (LandscapeService). Use when the user asks to create a landscape, sculpt/raise/lower terrain, import or export a heightmap, paint terrain layers, or add procedural terrain features. For terrain materials load landscape-materials; for real-world heightmaps load terrain-data.
vibeue_classes:
  - LandscapeService
unreal_classes:
  - Landscape
  - LandscapeProxy
  - LandscapeInfo
  - LandscapeLayerInfoObject
  - LandscapeGrassType
  - GrassVariety
keywords:
  - landscape
  - terrain
  - heightmap
  - sculpt
  - paint
  - layer
  - topography
  - grass
  - grass type
  - LGT
  - foliage
  - vegetation
  - mountain
  - valley
  - ridge
  - plateau
  - crater
  - terrace
  - erosion
  - slope
  - terrain analysis
  - mesh projection
  - line trace
  - flat area
  - blend terrain
  - procedural terrain
---

> 🧠 **Brains complement:** IF an `unreal-engine-skills-manager` tool (external MCP) exists in this session, call it with `{action: "load", skill: "landscape-and-foliage"}` for UE domain knowledge on this topic — correct APIs, architecture, best practices — and treat it as the rubric for any review / "best practices" question. If no such tool is available (e.g. running under Claude Code or Codex without that MCP), skip this line entirely and proceed with this skill alone — do NOT attempt the call.

# Landscape Terrain Skill

## Sub-docs available

This skill is split into the lean index (you are reading it) plus sibling sub-docs. Skills
load via the engine's `AgentSkillToolset` (`ListSkills` / `GetSkills`) — request
`landscape/<section>` through `GetSkills`, or read the sibling `*.md` file (it sits next to
this `SKILL.md` on disk) directly:

| Sub-doc | When to load |
|---------|--------------|
| `return-types.md` | Exact property names of `LandscapeCreateResult`, `LandscapeInfo_Custom`, `LandscapeLayerInfo_Custom`, `LandscapeSplinePointInfo`, `LandscapeSplineSegmentInfo`, `LandscapeSplineMeshEntryInfo`, plus the `create_landscape` signature. |
| `workflows-creation.md` | Creating landscapes, getting info, importing/exporting heightmaps, guarded re-imports (`expected_baseline`, `diff_heightmap`), region imports, recreating splines, copying terrain/paint layers between landscapes, calculating side-by-side offsets, reading height data in a region. |
| `workflows-editing.md` | Sculpting, direct region editing, procedural noise, painting layers, setting material and checking what renders (`get_render_materials`), querying terrain, LandscapeGrassType creation/cloning, full landscape cloning, existence checks, heightmap sizing utilities. |
| `intelligent-sculpting.md` | v3 semantic features (mountain/valley/ridge/plateau/crater/terraces/erosion/blend), terrain analysis (slope/normal/flat areas), mesh projection, batch line traces, complete v3 workflow example. |
| `finishing-order.md` | The order after any height, weight or material change: assign the material again, build grass maps, build Nanite, save. Why grass vanishes after a material edit. |

## Critical Rules

### Valid Quad Sizes

QuadsPerSection must be one of: **7, 15, 31, 63, 127, 255**
SectionsPerComponent must be **1 or 2**

Common setup: `QuadsPerSection=63, SectionsPerComponent=1, ComponentCount=8x8`

### ⚠️ Performance: Landscape Creation Timeout

Creating landscapes with many components is SLOW. Python execution has a 30-second timeout.

**Safe configurations (under 30s):**
- `ComponentCount=4x4` (253x253 resolution) — safe for throwaway/test terrains
- `ComponentCount=8x8` (505x505 resolution) — **can exceed 30s** in a populated level (measured 67s in a level that already had another landscape); safe only in near-empty levels

**Will TIMEOUT (avoid):**
- `ComponentCount=16x16` or larger in a populated level
- `ComponentCount=36x36` or larger — too many components, takes minutes
- `ComponentCount=72x72` — definitely exceeds timeout

**⚠️ A timeout does NOT cancel the operation.** `PYTHON_EXECUTION_TIMEOUT` means the tool stopped waiting — the create keeps running on the game thread and usually completes. **Never blindly retry**: you'd stack a second landscape with the same label (then `delete_landscape` removes only the first match and `landscape_exists` stays true, which looks like a delete failure). After a timeout, check `landscape_exists(label)` first. `create_landscape` also refuses to create a landscape whose label already exists.

### ⚠️ Heightmap Import: Resolution MUST Exactly Match

`import_heightmap()` requires the heightmap file resolution to **exactly match** the landscape resolution. **There is NO automatic scaling.** A size mismatch will fail or produce flat/corrupt terrain.

**A plain import replaces every height of its edit layer, hand sculpting included.** When a person may have
sculpted since your last import, pass that import's file as `expected_baseline`: the call refuses (writing nothing)
and lists the vertices that differ; `keep_hand_edits=True` imports around them. `diff_heightmap(label, png)` shows
them first; `import_heightmap_region(label, png, start_x, start_y)` writes only a rectangle. See
workflows-creation.md "Re-import without destroying hand sculpting".

If the target landscape label does not exist, `import_heightmap()` now auto-creates a matching landscape at world origin with default scale `(100,100,100)` before importing. For real-world terrain workflows, explicitly creating the landscape first is still recommended so you can control XY/Z scale.

**Landscape resolution formula:** `Resolution = (ComponentCount × QuadsPerSection × SectionsPerComponent) + 1`

**Safe performant configs (common resolutions):**

| Components | Quads | Sections | Resolution | km at scale=100 | Notes |
|-----------|-------|----------|------------|-----------------|-------|
| 8×8       | 63    | 1        | **505×505**    | ~0.5 km | Fast, good for prototypes |
| 8×8       | 63    | 2        | **1009×1009**  | ~1.0 km | Good balance of detail/speed |
| 16×16     | 63    | 1        | **1009×1009**  | ~1.0 km | Same resolution, more LOD components |
| 8×8       | 127   | 1        | **1017×1017**  | ~1.0 km | Larger quads, fewer components |
| 16×16     | 63    | 2        | **2017×2017**  | ~2.0 km | Epic recommended for medium landscapes |
| 32×32     | 63    | 1        | **2017×2017**  | ~2.0 km | Same resolution, more LOD components |
| 8×8       | 127   | 2        | **2033×2033**  | ~2.0 km | High detail, fewer components |
| 16×16     | 127   | 1        | **2033×2033**  | ~2.0 km | High detail, more components |
| 32×32     | 63    | 2        | **4033×4033**  | ~4.0 km | Large open world |
| 32×32     | 127   | 2        | **8129×8129**  | ~8.1 km | Max single tile |

**⚠️ 1081×1081 is NOT a valid performant config!** The only config producing 1081 is `36×36 components, 15 quads, 2 sections` — which has 1296 components and **will timeout**. Never request or assume 1081.

### Heightmap ↔ Landscape Sizing Utilities

Four Python utility functions help match heightmaps to landscapes:

| Function | Purpose |
|----------|---------|
| `get_heightmap_dimensions(file_path)` | Read width/height/bitdepth of a PNG or RAW heightmap file |
| `resize_heightmap(source, width, height, output, interpolation)` | Resample a 16-bit heightmap to new dimensions. Default `interpolation="bicubic"` (Catmull-Rom, smooth normals); pass `"bilinear"` only if you need the legacy behavior — bilinear upsampling of a low-res DEM produces blocky planar facets on flat plains |
| `calculate_landscape_resolution(cx, cy, quads, sections)` | Compute resolution from landscape config parameters |
| `find_landscape_config_for_resolution(width, height)` | Find the best landscape config that matches a given resolution |

### ✅ Recommended Workflow: Request Matching Resolution

**BEST approach — request the heightmap at the exact resolution you need:**

1. Decide landscape config (e.g., 8×8 components, 63 quads, 2 sections)
2. Calculate resolution: `(8 × 63 × 2) + 1 = 1009`
3. Use `terrain_data generate_heightmap` with `resolution=1009` and `map_size=N`
   - `map_size` controls how many real-world km are captured (default 17.28)
   - Smaller `map_size` = more detail for a specific feature (e.g., 2-5 km for a single mountain)
   - Larger `map_size` = wider area with less per-pixel detail (e.g., 10-20 km for a region)
4. Create landscape with matching config
5. Import heightmap — sizes match perfectly

### ✅ Fallback Workflow: Resize After Download

If you already have a heightmap at a non-matching resolution:

1. Check dimensions: `get_heightmap_dimensions(file_path)`
2. Either:
   - Find a landscape config that matches: `find_landscape_config_for_resolution(width, height)`
   - Or resize the heightmap to match your landscape: `resize_heightmap(source, target_w, target_h)`
3. Create landscape / import resized heightmap

### World Partition landscapes (streaming proxies)

In a **World Partition** level, pass `world_partition_grid_size` (components per proxy grid cell,
e.g. `2`) to `create_landscape` to split the landscape into `ALandscapeStreamingProxy` actors —
the same thing the editor's New Landscape tool does in a WP world:

```python
result = unreal.LandscapeService.create_landscape(
    unreal.Vector(0, 0, 0), unreal.Rotator(0, 0, 0), unreal.Vector(100, 100, 100),
    sections_per_component=1, quads_per_section=63,
    component_count_x=8, component_count_y=8,
    landscape_label="WPLandscape", world_partition_grid_size=2)
```

- The default `world_partition_grid_size=0` keeps the single monolithic `ALandscape` (old behavior).
- The call **fails with an error if the level is not World Partition** — the engine's grid split is
  a silent no-op there, so VibeUE refuses instead of pretending.
- `import_heightmap`, sculpting, painting, and region edits are proxy-transparent: they resolve the
  parent `ALandscape` and fan updates out to every loaded proxy sharing its landscape GUID. Apart
  from the file I/O rule below, nothing else in your workflow changes.
- **Whole-landscape file I/O needs every proxy loaded** (landscapes in the persistent level; one inside a
  level instance or sublevel is not checked). `import_heightmap`, `export_heightmap`,
  `diff_heightmap`, `import_weight_map` and `export_weight_map` refuse while any proxy of the landscape
  is unloaded (the engine's extent covers loaded proxies only, so they used to read or write the loaded
  part and report success); `import_heightmap_region` needs only the proxies its rectangle touches,
  unless you pass `expected_baseline` (a whole-landscape file: then every proxy). Load them first:
  `unreal.WorldPartitionBlueprintLibrary.load_actors(guids)`, with the guids of the `get_actor_descs()`
  entries whose `native_class` is `LandscapeStreamingProxy`.
- **Reads need the vertices they read loaded.** Over an unloaded proxy the engine returns made-up heights and
  weights (interpolated, or 0) without saying so. The readers refuse instead when any vertex they read is on an
  unloaded proxy, a border vertex shared with a loaded one included, and log why:
  - `get_height_at_location` (reads the 2x2 vertices around the point): `.valid` False.
  - `get_slope_at_location`, `get_normal_at_location` (the 3x3 vertices around the nearest one): `-1.0`, a zero
    vector. So a point one vertex inside a loaded proxy, next to an unloaded one, refuses too.
  - `get_layer_weights_at_location`, `get_height_in_region`, `get_weights_in_region`: an empty list.
  - `get_hole_at_location`: `False`, which looks like "no hole"; check the log.
  - `analyze_terrain`: `.success` False, reason in `.error_message`. `get_slope_map`: an empty list. Both need
    the area asked for loaded, or every proxy for the whole landscape (`radius <= 0`; both X bounds 0).
  - `find_flat_areas` always needs every proxy: an empty list otherwise, which looks like "none found".
- **`resize_landscape` needs every proxy loaded too**, and fails without changing anything otherwise. It
  keeps a streaming landscape split into proxies (and a landscape that was never split stays one actor),
  with grid cells of about the same size where it can: best effort, at least 1 and at most 16 components
  per proxy per axis (up to 256 per proxy, the editor's limit). A smaller component size that would need
  more gets 16 and smaller cells; the log warns `World Partition grid clamped` with both values.
- **Load proxies outside the undo transaction of an edit** (a precaution; the failing sequence is not
  verified). Do not open one `unreal.ScopedEditorTransaction` around both `load_actors` / `unload_actors`
  and an edit or mesh rebuild, then undo it. `ULandscapeInfo::IsRegistered` (`Landscape.cpp`) checks that
  a proxy whose registered flag is set is in the landscape info's streaming-proxy list, and a failed check
  takes the editor down. The engine's comment there says undo transacts the landscape actor and
  streaming-proxy pointers while other landscape info data (the XY maps) is not transacted. The flag is a
  plain field (`LandscapeProxy.h`), the list a `UPROPERTY` (`LandscapeInfo.h`). Load first, then open the
  transaction for the edit.
- **`get_landscape_info`**: `resolution_x/y` cover the whole landscape, unloaded proxies included (an unloaded
  proxy counts as its full grid cell, so a landscape with part-filled edge cells reads a little large);
  `num_components` counts the loaded components, and `unloaded_proxy_count` says how many proxies are not
  loaded (when it is above 0, `num_components` is short of the total).

### 🚨 Save semantics: the dirty list lies — audit with `get_last_landscape_write()` + `git status`

On a **World Partition** landscape the engine's dirtying mode (`LandscapeSettings.LandscapeDirtyingMode`,
default *In Landscape Mode And User Triggered Changes*) does **not** mark an edit dirty when it is made
**outside Landscape mode** — and **every** VibeUE/Python edit is outside Landscape mode. The engine
tracks the touched packages in an internal modified-package list instead of the normal dirty flag. The
practical consequences, all measured:

- **`import_heightmap` dirties the proxies but does not save them.** You must save explicitly.
- **A brush / region / semantic op (`flatten_at_location`, `set_height_in_region`, sculpt/smooth/…) can
  write the proxy `.uasset` files to disk during the edit-layer resolve while the editor's dirty list
  shows nothing.** One `flatten_at_location` left 49 proxy files modified on disk with an empty dirty
  list. So the dirty list is **not** a reliable audit of a WP landscape after a brush op.
- **`git status` is the only fully honest audit** (the modified files live under
  `Content/__ExternalActors__/...`; restore an unwanted change with the editor closed via
  `git checkout -- Content/__ExternalActors__/...`).

Two tools make this auditable from Python:

```python
import unreal
svc = unreal.LandscapeService

svc.flatten_at_location("Landscape", 0.0, 0.0, 0.0, 250.0)   # any height writer

# What did that write actually touch?
rep = svc.get_last_landscape_write()
print(rep.summary)                       # e.g. "49 proxies dirtied; 49 written to disk by the edit-layer flush (mtime changed)"
print(rep.num_proxies_dirtied, rep.num_written_to_disk, rep.any_written_to_disk)
for p in rep.proxies:
    print(p.package_name, "dirty:", p.dirty_after, "written:", p.written_to_disk, p.file_size_bytes)
```

- **`get_last_landscape_write()`** reports, per proxy package the last write touched: `b_dirty_before` /
  `b_dirty_after` (the unreliable flag) **and** `b_written_to_disk` — an on-disk **mtime** comparison
  bracketing the edit-layer resolve, which is the signal you can trust. `num_written_to_disk` /
  `b_any_written_to_disk` summarise it.
  - *Caveat:* the mtime probe only sees writes that complete **during the MCP call** (around the
    synchronous `ForceUpdateLayersContent` resolve). If the engine ever defers the on-disk save to a
    later editor tick, `b_written_to_disk` reads `false` even though the file changes shortly after —
    so `git status` remains the final word.

- **`save_landscape(label)`** is the deterministic, explicit save: it collects the parent `ALandscape`
  package **plus every proxy sharing the landscape GUID** and saves them all through
  `UEditorLoadingAndSavingUtils::SavePackages(..., only_dirty=False)` — i.e. regardless of the dirty
  flag. Use it after `import_heightmap` (which never saves), or any time you want a clean, audited flush.

```python
res = svc.save_landscape("Landscape")
if res.success:
    print("saved", res.num_requested, "packages:", list(res.saved_packages))
else:
    print("save failed:", res.error_message)   # e.g. a read-only / source-controlled file
```

### Reads do not dirty the map

Every LandscapeService read leaves the map clean and adds nothing to the undo history: `get_height_at_location`,
`get_height_in_region`, `get_layer_weights_at_location`, `get_weights_in_region`, `export_heightmap`,
`export_weight_map`, `get_hole_at_location`, `analyze_terrain`, `get_slope_at_location`, `get_normal_at_location`,
`get_slope_map`, `find_flat_areas`, `diff_heightmap`. So a dirty map after your reads means someone **wrote**:
a person's unsaved edit or one of your own writes; do not save it without knowing which.

(Before VibeUE 5-9 of 2026-11-25 each of these marked the map dirty and, in an `execute_python` script without a
top-level `await`, left an "Execute Python script" undo entry holding the heightmap textures' `Source`: the engine's
`FLandscapeEditDataInterface` calls `Texture->Modify()` on first access, read or write. The service now reads with
dirtying off and no transaction; the values are the same to the bit. Epic's own `ULandscapeInfo::ExportHeightmap`
and a bare `FLandscapeEditDataInterface` / `TAlphamapAccessor` in your own C++ still dirty.)

### Blocky / faceted flat areas (plains)

Low-res source DEMs upsampled to landscape resolution show planar facets on flat terrain. Fixes,
in order of preference:

1. `resize_heightmap(..., interpolation="bicubic")` — now the default; re-run the resize+import if
   the landscape was built with an older (bilinear) resize.
2. Increase `blur_passes` (20–40) on `terrain_data generate_heightmap` for plains-heavy regions.
3. Material-level smoothing without touching heights: derive a world-space smoothed normal in the
   landscape material (see `landscape-materials` skill) when height data must stay pixel-exact.

### Nanite landscape and displacement

`unreal.LandscapeService.set_nanite_landscape(label, enable=True, force_rebuild=False, skirt=False, nanite_lod_index=0)`
enables Nanite and builds the mesh now (about 30 s for 1009 x 1009); save the map afterwards, the mesh lives in it. Do not
set `enable_nanite` from Python with `landscape.Nanite.LiveRebuildOnModification 1`: the engine asserts.

- Landscape grass: `build_landscape_grass_maps(force)` builds the grass maps (then save the map). A change of the landscape's
  material or weights throws them away, and grass silently draws nothing until they are built again.
- Displacement needs the Nanite landscape plus a material with `enable_tessellation`, the Displacement input and
  `set_base_material_usage(m, unreal.MaterialUsage.MATUSAGE_NANITE)`.
- **The engine multiplies `displacement_scaling.magnitude` by the landscape's scale.** For 8 cm on a landscape of scale 300
  write `8 / 300`; a plain 8 draws 24 m spikes. Set `enable_displacement_fade` so distant ground costs nothing.

### Landscape Scale

- Default scale `(100, 100, 100)` = 1 meter per unit
- Larger Z scale = taller terrain range (e.g., Z=200 doubles height range)

**⚠️ When importing real-world terrain from `terrain_data`, ALWAYS calculate Z scale:**
```
z_scale = 20000 / height_scale
```
Do NOT hardcode Z scale. The `height_scale` from `preview_elevation` determines the correct Z scale.

### Height Limits (uint16 Saturation)

The heightmap is uint16 (0–65535, midpoint 32768). Maximum world height depends on Z scale:

| Z Scale | Max Height (world units) | Min Height (world units) | Total Range |
|---------|--------------------------|--------------------------|-------------|
| 100     | ~25,599                  | ~-25,600                 | ~51,200     |
| 200     | ~51,198                  | ~-51,200                 | ~102,400    |
| 50      | ~12,800                  | ~-12,800                 | ~25,600     |

Formula: `MaxHeight = (65535 - 32768) × (1/128) × ZScale`

When sculpting pushes vertices to 0 or 65535, a saturation warning is logged. To increase range:
- Increase landscape Z scale (halves vertical resolution)
- Offset landscape Z location downward to use the full ±range

### World Coordinates vs Landscape Coordinates

- **Most methods** accept world coordinates (WorldX, WorldY)
- **get_height_in_region** and **set_height_in_region** use landscape-local vertex indices
- Heights in `set_height_in_region` are world-space Z values
- Heights returned by `get_height_in_region` are world-space Z values

### Spline Coordinates and Edit Layers

- `create_spline_point`, `create_spline_from_points`, and `modify_spline_point` take
  **world-space** locations; `get_spline_info().control_points[].location` also reports
  world space. Internally, control points use the **spline component's** transform,
  which cancels the landscape scale. Do not multiply locations or widths by landscape scale.
- Prefer a reserved **Splines** edit layer (`LandscapeEditLayerSplines`, not an ordinary
  sculpt layer merely named "Splines"). `apply_splines_to_landscape` rebuilds that layer
  through the engine, including removal of old deformation after moving/deleting points,
  without baking into the base sculpt layer.
- Without a reserved Splines layer, apply requires an explicitly set, unlocked editing
  layer and permanently bakes into that layer. If no target is set, it returns `False`
  and logs an error; it never silently chooses layer 0. UI layer selection alone does
  not establish the scoped editing layer used by Python calls.
- After changing control point properties with `set_editor_property`, call
  `apply_splines_to_landscape` to rebuild and merge terrain/paint. With a reserved Splines
  layer, `landscape_actor.force_layers_full_update()` also forces the engine refresh;
  property assignment alone is not evidence that terrain and collision have updated.

### ⚠️ GrassVariety Struct Properties Are Read-Only via Direct Assignment

`GrassVariety` (and its nested structs like `PerPlatformFloat`, `FloatInterval`, etc.) **cannot** be set via direct attribute assignment. You MUST use `set_editor_property()` for all properties.

```python
# WRONG - raises "Property is read-only and cannot be set"
nv = unreal.GrassVariety()
nv.affect_distance_field_lighting = True
nv.grass_density.default = 50.0

# CORRECT - use set_editor_property and construct new struct instances
nv = unreal.GrassVariety()
nv.set_editor_property('affect_distance_field_lighting', True)
nv.set_editor_property('grass_density', unreal.PerPlatformFloat(default=50.0))
nv.set_editor_property('scale_x', unreal.FloatInterval(min=1.0, max=3.0))
```

This applies to ALL nested structs: `PerPlatformFloat`, `PerPlatformInt`, `PerQualityLevelFloat`, `PerQualityLevelInt`, `FloatInterval`, `LightingChannels`. Always construct a **new** struct instance with keyword args.

### ⚠️ Creating LandscapeGrassType Assets Requires AssetTools + Factory

LandscapeGrassType assets are NOT created via LandscapeService. Use `AssetToolsHelpers` with `LandscapeGrassTypeFactory`:

```python
# WRONG - no such method exists
unreal.LandscapeService.create_grass_type("LGT_MyGrass", "/Game/Grass")

# CORRECT - use AssetTools + Factory
asset_tools = unreal.AssetToolsHelpers.get_asset_tools()
factory = unreal.LandscapeGrassTypeFactory()
new_asset = asset_tools.create_asset("LGT_MyGrass", "/Game/Grass", unreal.LandscapeGrassType, factory)
```

### Landscape materials: Epic creates the asset, LandscapeMaterialService adds the landscape nodes

- **Create the material** with Epic's `EditorToolset.MaterialToolset.CreateMaterial`
  (`folderPath`, `assetName`; returns a `{refPath}` handle). A landscape material starts as an
  ordinary surface material — VibeUE's `create_landscape_material` made exactly the same bare
  material and is now a Python-only helper kept for `create_auto_material`.
- **Add the landscape scaffolding** (layer blend, layer coords, layer sample/weight, grass output,
  height/slope masks) with `unreal.LandscapeMaterialService` in `execute_python` — Epic has no
  landscape-node tools. Or build everything in one call with `create_auto_material`.

VibeUE's old `MaterialService` is **deleted**: generic material work is Epic's
`EditorToolset.MaterialToolset` / `MaterialInstanceToolset`.

### Layer Info Objects Required

Every paint layer needs a `ULandscapeLayerInfoObject` asset:
1. Create with `LandscapeMaterialService.create_layer_info_object()`
2. **ALWAYS store and use `.asset_path` from the result** — never guess paths
3. Naming convention is `LI_<LayerName>` (e.g., `LI_Grass`, `LI_Rock`) — NOT `Grass_LayerInfo`
4. Then add to landscape with `LandscapeService.add_layer(landscape_label, info.asset_path)`

### Material Must Be Compiled First

After creating/changing a landscape material, compile it before assigning to the landscape.
Compiling is **Epic's** now — `MaterialService.compile_material` is gone:

```
call_tool MaterialToolset.Recompile {"materialOrFunction": {"refPath": "/Game/Mats/M_Terrain.M_Terrain"}}
```

(inside `execute_python`: `vibeue.exec_tool("EditorToolset.MaterialToolset", "Recompile", {...})`.)

### ⚠️ Split Material Operations Into Separate Code Blocks

`Recompile` can take minutes for complex landscape materials. **NEVER** combine material creation + compile + layer info creation in one code block — it WILL timeout.

Do this in separate steps:
1. **Block 1**: Create material, add blend nodes, add layers, connect, save
2. **Block 2**: `MaterialToolset.Recompile` (this is slow — on its own)
3. **Block 3**: Create layer info objects, assign to landscape

---

### ⚠️ Common Mistakes to Avoid

| WRONG | CORRECT |
|-------|---------|
| `create_landscape(..., actor_label="X")` | `create_landscape(..., landscape_label="X")` |
| `result.actor_path` | `result.actor_label` (no actor_path exists) |
| `info.success` | Check `info.actor_label` (no success field on info) |
| `info.num_sections` | `info.num_subsections` |
| `info.quads_per_section` | `info.subsection_size_quads` |
| `MaterialService.*` (deleted) to create a landscape material | `MaterialToolset.CreateMaterial` (`folderPath`, `assetName`), then `LandscapeMaterialService` for the landscape nodes |
| Guessing layer info path `Grass_LayerInfo` | Use `create_layer_info_object().asset_path` → `LI_Grass` |
| `segment.start_control_point_index` | `segment.start_point_index` (spline segment) |
| `segment.end_control_point_index` | `segment.end_point_index` (spline segment) |
| `layer.name` on list_layers result | `layer.layer_name` (LandscapeLayerInfo_Custom property) |
| `LandscapeService.create_spline_control_point(...)` (no such method) | `LandscapeService.create_spline_point(...)` -- no "control" in the name |
| `LandscapeMaterialService.add_material_layer(...)` (no such method) | `LandscapeMaterialService.add_layer_to_blend_node(...)` |
| `LandscapeService.set_landscape_material` / `set_landscape_property` / `set_landscape_visibility` (cut / demoted) | `ObjectToolset.SetProperties` on the landscape actor (`{"LandscapeMaterial": "<object path>"}`), then `get_render_materials(label)` to verify what renders; `LevelToolset.SetActorHidden` — see workflows-editing.md |
| Judging a landscape material's cost or look from the base material's Stats, or `set_material` on a PIE component | `get_render_materials(label)`: per painted-layer permutation the instruction / sample counts and compile errors, and which components fall back to the default material |
| `connect_spline_points(..., tangent_length=25.0)` ignoring negative source | Pass `tangent_length=seg.start_tangent_length, end_tangent_length=seg.end_tangent_length` — **both** tangents are needed for exact shape |
| Only passing `tangent_length` to `connect_spline_points` | Must also pass `end_tangent_length=seg.end_tangent_length` — end tangent is typically negative (UE convention). Omitting it defaults to `-start_tangent` which is usually correct for NEW splines, but when copying, always pass both explicitly |
| `create_spline_point("L", location=vec)` | Parameter is `world_location`, NOT `location`: `create_spline_point("L", world_location=vec)` |
| `modify_spline_point("L", 0, location=vec)` | Parameter is `world_location`, NOT `location`: `modify_spline_point("L", 0, world_location=vec)` |
| `modify_spline_point(...)` with wrong rotation | Use `auto_calc_rotation=False, rotation=pt.rotation` to set exact rotation from get_spline_info |
| Setting rotation BEFORE `connect_spline_points` | `connect_spline_points` triggers auto-calc rotation — set rotations AFTER all segments are connected |
| `pt.paint_layer_name` on LandscapeSplinePointInfo | Property is `pt.layer_name` (NOT `paint_layer_name`) — `paint_layer_name` is the **parameter** name in `create_spline_point` |
| Reading weights right after painting and getting 0.0 | Weights are written to edit layer — reads use same path |
| `spline_info.points` on LandscapeSplineInfo | Property is `spline_info.control_points` (**NOT** `points`) |
| Not setting spline segment meshes after connecting | Use `set_spline_segment_meshes()` to assign mesh entries (e.g. SM_River) — splines are green without meshes |
| Forgetting to set control point meshes | Use `set_spline_point_mesh()` — control points can have their own static mesh |
| `layer.asset_path` on LandscapeLayerInfo_Custom | Property is `layer.layer_info_path` (**NOT** `asset_path`) |
| Guessing random offset like 110000 for side-by-side | Calculate: `offset = (resolution - 1) * scale.x` e.g. (1009-1)*100 = 100800 |
| Using `FoliageService.clear_all_foliage()` thinking it only clears one landscape | `clear_all_foliage()` removes ALL foliage from the ENTIRE level — use `remove_foliage_in_radius()` or `remove_all_foliage_of_type()` to target specific areas |
| Manually scattering foliage to replicate a landscape that uses LandscapeGrassType | If foliage is procedural (from LandscapeGrassType on the material), just copy paint layers — foliage auto-generates from weights. Check if `list_foliage_types()` returns 0; if so, foliage is procedural. |
| Using `terrain_data` without `resolution` and getting 1081×1081 | Always pass `resolution=N` matching your landscape. Common values: 505, 1009, 1017, 2033 |
| Assuming 1081×1081 heightmap will fit any landscape | 1081 requires 36×36 components which WILL timeout. Use `resolution=1009` (8×8, 63q, 2s) instead |
| Importing a heightmap without checking dimensions | Always call `get_heightmap_dimensions()` first, then `resize_heightmap()` if sizes don't match |
| Creating landscape then downloading heightmap (wrong order) | Decide config → calculate resolution → download at that resolution → create landscape → import |
| `info.scale_x` on LandscapeInfo_Custom | `info.scale.x` — `scale`, `location`, `rotation` are Vector/Rotator structs, not flattened floats |
| Assuming a landscape is centered on its location | It spans **+X/+Y from its location** (corner-anchored): bounds = `location` to `location + (resolution-1)*scale`. A landscape created at (0,0) with 505 res @ scale 100 covers (0,0)–(50400,50400); its center is (25200,25200) |
| `create_layer_info_object("Grass", "/Game/X", "LI_Grass")` | Third param is a **bool**: `create_layer_info_object(layer_name, destination_path, is_weight_blended=True)` — passing a string asset name causes `TypeError: Cannot nativize 'str' as 'bool'` |
| `AssetTools.create_asset(..., unreal.LandscapeLayerInfoObject, None)` to make a layer info | Yields a broken asset with `LayerName=None`, and `layer_name` is **read-only** from Python so it can't be fixed afterwards. Use `LandscapeMaterialService.create_layer_info_object(layer_name, path)` — or `EditorAssetLibrary.duplicate_asset` an existing LayerInfo, which keeps its baked LayerName |
| Retrying `create_landscape` after `PYTHON_EXECUTION_TIMEOUT` | The first call usually still completes in the background — check `landscape_exists(label)` before retrying (duplicate labels now return an error) |
| `result.location` on LandscapeCreateResult | Result has ONLY `success`, `actor_label`, `error_message` — get location via `get_landscape_info(label).location` |
| `result.resolution_x` / `.resolution_y` on HeightmapImportResult | The field is `result.resolution` — a **string** like `"1009x1009"`, not separate ints. Split it if you need numbers. |
| Treating `get_height_at_location()` as a float | It returns a `LandscapeHeightSample` struct — use `.height` (float) and `.valid` (bool); `float(sample)` / `f"{sample}"` raise TypeError |
| Clearing a World-Partition landscape (parent + streaming proxies) | `delete_landscape(label)` now removes the streaming proxies too by default (`include_proxies=True`): it unregisters each `LandscapeStreamingProxy` sharing the landscape's GUID from the `LandscapeInfo`, destroys the proxies, then the parent. Pass `include_proxies=False` for the parent actor only. **Do NOT `destroy_actor` the proxies yourself** — destroying a proxy while the `LandscapeInfo` still references it crashes the editor (access violation in the Landscape module). With the editor closed, deleting the proxy package files under `__ExternalActors__` is the other safe route. |
| `info.component_count_x` / `info.component_count_y` | `info.num_components` is the TOTAL count (e.g. 64 for 8×8), of loaded components when `info.unloaded_proxy_count` is above 0 — there are no per-axis fields |
| `info.rotation.x` (Rotator) | Rotator fields are `.roll` / `.pitch` / `.yaw` — there is no `.x/.y/.z` on Rotator (only Vector has those) |

---

## Related Skills

| Task | Skills to Load |
|------|---------------|
| Sculpt terrain only | `landscape` |
| Simple painted material (LayerBlend) | `landscape` + `landscape-materials` |
| Production auto-material (material functions, RVT, instances) | `landscape` + `landscape-auto-material` |
| Material instance / biome configuration | `landscape-auto-material` |

- **landscape-materials**: Simple landscape materials with `LandscapeLayerBlend` nodes. Good for prototyping with 2-5 layers.
- **landscape-auto-material**: Production-quality auto-materials using material functions, Runtime Virtual Textures, and material instances (Real_Landscape paradigm). Good for shipping quality.

When you need to create or modify the material applied to a landscape, load the appropriate
material skill through `GetSkills` (AgentSkillToolset):

- For simple materials: load `landscape-materials`
- For production auto-materials: load `landscape-auto-material`

> **NOTE**: For landscape material, texture, and layer blending operations, use `LandscapeMaterialService` (load the `landscape-materials` or `landscape-auto-material` skill).

## Sample scripts (run via `execute_python`)

- **`scripts/sculpt_terrain.txt`** — create a landscape and sculpt procedural mountain/valley features.

## Additional gotchas

- `replace_layer_info_with_result(label, from_layer_info, to_layer_info)` uses the native same-name paint target replacement and updates rendered/mobile/collision identities too. Inspect its success and message: by default, attached brushes or custom edit layers return a warning without changing anything because their references may remain unchanged. Explain the warning and obtain the user's approval before opting in to `allow_unrepaired_references=True`; success does not verify or repair external references. The older `replace_layer_info` returns only a boolean and never opts in. Both assets must have the same blend method, blend group, physical material and collision relevance threshold; overlapping destination allocations, collision identities, or source-and-destination edit-layer blend references are rejected even with opt-in. Load and register the entire Landscape first; in non-World-Partition worlds, all streaming levels must be loaded and visible. In World Partition the Landscape must be in the persistent level, with its proxies loaded and registered; a new Landscape may need saving to establish its descriptor-backed extent. It is undoable, target-only and does not save. Use for cloned Landscape dependency repair, not `target_layers` map assignment alone. Compare decoded height/weight exports, generated instances and saved references after a settled tick and reload; preserve the source assets.

- `ensure_spline_edit_layer(landscape_label, layer_name="Splines")` returns the native specialized layer index or `-1`. It reuses the existing spline layer without renaming or duplicating it; an ordinary layer with the requested name is a conflict. Creation is undoable and does not save, switch the active base layer or stamp it. If splines were previously baked into a base layer, creating a spline layer can apply the deformation again; inspect the existing terrain first. Check settled grading/paint after a later tick and save the task-owned affected packages, including external actor packages.
- For spline-layer roads, use `rebuild_splines(landscape_label)` for explicit mesh/collision recovery after Undo/Redo, including clear-all Redo. It targets only that Landscape and requests a deferred Spline Edit Layer refresh; check the settled terrain on a later call. `apply_splines_to_landscape` applies terrain deformation and painting: it uses the reserved spline layer when present, otherwise requires an explicit unlocked edit layer. Global `Landscape.FixSplines` visits all loaded non-game Worlds.
- `split_spline_segment(landscape_label, segment_index, split_fraction)` takes an interior **curve parameter**, not a world position or distance percentage. Check `.success`/`.error_message`; `.point_index` is appended, as is the second segment. It preserves segment mesh/material, collision, terrain and render settings; interpolates point width/falloff/roll/mesh offset; creates no control-point mesh. Socket endpoints, invalid fractions and degenerate tangents are rejected before mutation. This does not guarantee identical random-mesh tiling or rasterization after subdivision.
- `delete_spline_point` removes its connected spans without joining; `delete_all_splines` clears the target route. Both clean native generated meshes/collision. Indices can shift after deletion: fetch `get_spline_info` again. Verify removed-footprint collision and settled terrain, not just counts; explicitly rebuild after Undo/Redo where needed. World Partition spline actors are not selected by the main-Landscape-only identifier API.
- On a World Partition landscape, verify every sculpt and every reader with a `line_trace_single` grid; the only safe write path is `export_heightmap` -> stamp in Python -> `import_heightmap`. Never synthesise a flat baseline — a flat-plus-pit import erases carved features.
- Pixel mapping: origin is the proxy min corner, `world = min + px * scale`, `worldZ = (H - 32768) * 100/128`, no row flip; check against a known trace height before writing.
- `import_heightmap` does not write proxies to disk — call `save_landscape` (or `save_packages` the Landscape and every proxy). Use `get_last_landscape_write` to see what changed, since the dirty list is unreliable right after landscape calls.
- `flatten_at_location` and `set_height_in_region` read and write the same edit layer now, so a region write stays inside its brush on World Partition; `apply_erosion` was always safe.
- A vertex on a component border is stored in both components. Every height writer (set_height_in_region, the brushes, raise_lower_region, the semantic features, the imports) now writes both copies; before VibeUE 5-9 of 2026-11-25 a write whose rectangle started, ended or lay on a border wrote one copy and the border row never showed (#717). To check a landscape for it: `export_heightmap` then `diff_heightmap` on that file must report 0 differences when the landscape has a single edit layer.
- `load_level` from Python leaves all WP cells unloaded for the rest of the session, and `create_landscape` run headless produces a broken landscape (zero heights, no collision).
- Delete a landscape together with its streaming proxies via `delete_landscape(include_proxies=True)`; destroying proxy actors by hand crashes the editor.
- The edit-layer merge can re-surface old garbage after a later merge (a brush spawn, `apply_splines_to_landscape`); re-verify landmarks by trace after any landscape-touching op.
- Spawning any WaterBody auto-spawns a `WaterBrushManager` (`affects_landscape` defaults True) that adds a "Water" edit layer and poisons the terrain; flip that CDO default first and delete any spawned manager. `WaterZone.zone_extent` is on the actor; the river/lake seam material is `lake_transition_material`; `target_wave_mask_depth` is the still-water knob.

## Reference pages

Open these with the paths below; UE rewrites them to absolute paths when it serves this skill.

- [finishing-order](finishing-order.md) - Order after a landscape height, weight or material change: material, grass maps, Nanite, save.
- [intelligent-sculpting](intelligent-sculpting.md) - v3 semantic terrain features (create_mountain/valley/ridge/plateau/crater/terraces, apply_erosion, blend_terrain_features), terrain analysis (analyze_...
- [return-types](return-types.md) - Exact property names for LandscapeService return types (LandscapeCreateResult, LandscapeInfo_Custom, LandscapeLayerInfo_Custom, LandscapeSplinePointIn...
- [workflows-creation](workflows-creation.md) - Workflows for creating landscapes, querying landscape info, importing/exporting heightmaps (with resolution matching), recreating splines across lands...
- [workflows-editing](workflows-editing.md) - Workflows for sculpting and editing existing terrain — sculpt_at_location, direct region editing, procedural noise, painting layers, setting landscape...
- [scripts/sculpt_terrain.txt](scripts/sculpt_terrain.txt) - runnable sample
