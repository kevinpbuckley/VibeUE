# Terrain Data Tests

Tests for the terrain_data tool — real-world heightmap generation, satellite imagery, and full landscape build workflow. Run from the TerrainTest level.

---

## Setup — Delete All Existing Landscapes

Before running any tests, clean the level completely:

1. Load the `landscape` skill
2. Use `LandscapeService.list_landscapes()` to find every landscape in the level
3. Delete **all** of them with `LandscapeService.delete_landscape(label)` for each one
4. Confirm the level has zero landscapes remaining

This ensures every test below creates its own fresh landscape from scratch.

---

## Discovery

What map styles are available for terrain images?

---

## Preview Elevation — Flat Area

Preview the elevation around Tokyo, Japan (lng=139.6917, lat=35.6895).

---

## Preview Elevation — Mountains

Preview the elevation around Mount Fuji (lng=138.7274, lat=35.3606). What height range does it have and what settings do you suggest?

---

## Preview Elevation — Coastal

Preview the elevation for San Francisco (lng=-122.4194, lat=37.7749). Note the mix of hills and bay.

---

## Generate Heightmap — PNG (default)

Generate a heightmap for Mount Fuji. Use the suggested settings from the preview. Save as PNG.

---

## Generate Heightmap — RAW format

Generate a heightmap for Tokyo using format=raw. Use base_level=0 and height_scale=250 since it's very flat.

---

## Generate Heightmap — ZIP format

Generate a heightmap for San Francisco as a ZIP (includes info.txt). Use the suggested settings from the earlier preview.

---

## Generate Heightmap — Mountain Tilt

Generate a heightmap for the Swiss Alps near Zermatt (lng=7.7480, lat=46.0207). Use preview first, then generate with gravity_center=6 so water flows south.

---

## Get Map Image — Satellite

Get a satellite image of Mount Fuji (lng=138.7274, lat=35.3606).

---

## Get Map Image — All Styles

Get map images of San Francisco in all 5 available styles (satellite-v9, outdoors-v11, streets-v11, light-v10, dark-v10).

---

## Get Map Image — Custom Size

Get a satellite image of Zermatt (lng=7.7480, lat=46.0207) at 640x640 pixels.

---

---

## Full Build — Mount Fuji Landscape

*This section builds a complete landscape from real-world data and paints it using the satellite image as a reference. All previous landscapes were deleted in Setup.*

---

### Step 1 — Elevation Preview

Preview the elevation around Mount Fuji (lng=138.7274, lat=35.3606, map_size=17.28). Report the min/max height and the suggested base_level and height_scale.

---

### Step 2 — Generate Heightmap

Generate the heightmap for Mount Fuji using the suggested settings from step 1. Format PNG.

---

### Step 3 — Get Satellite Reference Image

Get a satellite image of Mount Fuji (lng=138.7274, lat=35.3606, style=satellite-v9). Save it alongside the heightmap.

---

### Step 4 — Analyze the Satellite Image

Attach and analyze the satellite image we just downloaded. Identify the main land cover types visible (e.g. snow/ice cap, bare volcanic rock, forest, grassland, developed areas). List what you see and the approximate regions.

---

### Step 5 — Import Heightmap as Landscape

Create a new landscape called "FujiTerrain" by importing the heightmap PNG from step 2. Use:
- QuadsPerSection=63, SectionsPerComponent=2, ComponentCount=8x8
- Set the Z scale so that the full elevation range fits (use the min/max from step 1 to calculate it)
- Place it at the origin

---

### Step 6 — Create Landscape Material

Create a landscape material called M_FujiTerrain in /Game/Terrain/Materials. Add these layers based on what we saw in the satellite image:
- **Snow** — white, apply to highest elevations
- **Rock** — dark grey/brown, bare volcanic rock on steep slopes
- **Forest** — dark green, mid-elevation forested areas
- **Grass** — lighter green, lower slopes and meadows

Connect the layer blend to BaseColor and add a simple height-based roughness (snow=0.8, rock=0.7, forest=0.6, grass=0.5).

---

### Step 7 — Create Layer Info Objects

Create weight-blended layer info objects for Snow, Rock, Forest, and Grass in /Game/Terrain/Layers.

---

### Step 8 — Assign Material to Landscape

Assign M_FujiTerrain to FujiTerrain with all four layer info objects.

---

### Step 9 — Paint Layers from Satellite Reference

Looking at the satellite image of Fuji we analyzed in step 4, paint the FujiTerrain landscape approximately:

- Paint **Snow** at full strength across the summit area (center of the landscape, high elevation)
- Paint **Rock** on the mid-upper slopes surrounding the snow cap
- Paint **Forest** across the lower-mid slopes (the large forested belt around the mountain)
- Paint **Grass** on the outer lower areas and flat surroundings

This should be an approximate visual match to the satellite image — the goal is the right color zones in the right areas, not pixel-perfect accuracy.

---

### Step 10 — Verify

Take a screenshot of the viewport showing FujiTerrain from above at a good angle. Analyze it — does the painted material roughly match the satellite image layout (snow at top, rock below it, forest ring, grass at the base)?

---

---

## Full Build — Grand Canyon Landscape

*Second full build test with a very different terrain type — flat mesa with deep canyon cuts. Delete FujiTerrain first so we start clean.*

---

### Step 1 — Delete Previous Landscape

List all landscapes and delete each one (FujiTerrain from the previous build).

---

### Step 2 — Preview

Preview elevation at the Grand Canyon South Rim (lng=-112.1401, lat=36.0544).

---

### Step 3 — Generate

Generate the heightmap using suggested settings. The canyon has dramatic elevation drops — make sure base_level accounts for it.

---

### Step 4 — Satellite Image

Get the satellite image of the Grand Canyon at the same coordinates.

---

### Step 5 — Analyze

Attach and analyze the satellite. Identify the main visual zones (canyon walls, river, plateau, vegetation).

---

### Step 6 — Import as Landscape

Import as "CanyonTerrain" with appropriate settings. Place at origin.

---

### Step 7 — Material and Paint

Create a material M_Canyon with layers: RedRock, SandRock, River, PlateauGrass. Paint it based on the satellite analysis — red/orange rock walls, sandy canyon floor, green plateau vegetation.

---

### Step 8 — Screenshot and Verify

Take a screenshot from above, analyze it, and confirm the painted zones roughly match the satellite image.

---


---

# Water Features Test — Tower Hill Pond, Auburn NH

Build a landscape of Tower Hill Pond in Auburn, New Hampshire with realistic water features. The area should be large enough to capture the full pond, surrounding hills, and nearby lakes.

---

## Setup — Clean Level

Delete all existing landscapes from the level so we start clean.

---

## Step 1 — Preview Elevation

Preview the elevation around Tower Hill Pond in Auburn, NH. Report the elevation stats and recommended import settings.

---

## Step 2 — Generate Heightmap

Generate a heightmap for Tower Hill Pond using the recommended settings from step 1. This is gentle New England terrain — rolling hills and a pond — so use appropriate smoothing.

---

## Step 3 — Get Satellite Reference Image

Get a satellite image of the same area for visual reference.

---

## Step 4 — Analyze the Satellite Image

Analyze the satellite image. Identify the main land cover types — water bodies, forests, fields, roads, and anything else visible. This will inform the material layers.

---

## Step 5 — Import Heightmap as Landscape

Import the heightmap as a new landscape called "TowerHillPond". Use the XY scale and Z scale from the elevation preview so the landscape matches real-world geography.

---

## Step 6 — Create Landscape Material

Based on what the satellite image shows, create a landscape material with appropriate layers — water, shoreline, forest, grass, and any other cover types that are visible.

---

## Step 7 — Create Layer Info Objects

Create weight-blended layer info objects for all the material layers.

---

## Step 8 — Assign Material to Landscape

Assign the material to the landscape with all layer info objects.

---

## Step 9 — Paint Layers

Using the satellite image as a guide, paint the landscape layers to match the real-world land cover.

---

## Step 10 — Get Water Features

Fetch water features for the area. Report what water bodies were found.

---

## Step 11 — Verify

Take a screenshot from above. Confirm:
1. The terrain looks like New England rolling hills
2. No giant planes covering the landscape
3. Painted materials roughly match the satellite image

---

## Quick Tests

*Standalone tests that validate water features without a full landscape build.*

### Fetch Water Features

Fetch water features for the Tower Hill Pond area. List the water bodies found.

### Larger Area

Fetch water features for a larger area around Auburn, NH. Are there additional ponds or lakes beyond what the smaller area shows?

### Compare with Satellite

Get a satellite image and water features for the same area. Do the water bodies match what's visible in the satellite image?

---

## The Editor Keeps Running

terrain_data waits for the terrain server off the game thread, so the editor and other tool calls go on meanwhile.

### Another Call Meanwhile

From a second MCP client, while "Preview the elevation around Tokyo" runs in the first, ask for the name of the open level.

Expected: the level name comes back at once, not after the preview finishes.

### Cancel

Start a 2017 x 2017 heightmap for Mount Rainier and cancel the call from the client before it finishes.

Expected: the call ends at once with "Request cancelled", and the next terrain_data call works normally.

### The Same Place Twice at Once

Ask for the heightmap of Mount Fuji twice at once (two parallel tool calls, no save_path).

Expected: both succeed and name the same file under Saved/Terrain; neither fails with SAVE_ERROR.

## Enchanted Rock aligned terrain

These prompts use longitude −98.819936, latitude 30.505025 and a 3 km square. Files are under `Saved/Terrain/`. Each result with server attribution should preserve it with its asset.

| Action | Prompt | Expected result |
| --- | --- | --- |
| `preview_elevation` and `generate_heightmap` | Preview Enchanted Rock, then generate a 1009-square PNG there. Repeat with exact_center=false. | Both replies report `alignment=exact` by default and `legacy` for the second crop. Prior preview and heightmap fields remain present. |
| `get_map_features` | Fetch roads, buildings and pois at Enchanted Rock. Request high-detail geometry with min_spacing_m=0. | A mapfeatures JSON path, counts, `first_names` (distinct), source, license, attribution, notes and truncation flags. Open the file to inspect geometry and UE centimetres. North of centre has negative Y. |
| `get_feature_masks` | Fetch all four masks for Enchanted Rock with resolution=2017. Then request just road_distance at resolution=4033. | Four PNG paths plus the manifest for the first request. The distance-only result reports actual resolution 2017. Inspect the lossless 16-bit distance PNG and the manifest's channel meanings. |
| `get_ortho_image` | Get a 4096-square NAIP RGB and canopy image for Enchanted Rock. Return the import settings and attribution. | One stitched JPEG and one grayscale PNG, both 4096-square. Ground spacing is about 0.732601 m. Check the source reason, years, attribution and license. On the exact landscape, row zero is north and the roads line up with the surface mask. |
| `get_water_features` | Fetch Enchanted Rock water with landscape_space=true, detail=high and min_spacing_m=0. | The existing compact summary and saved geometry are available (more waterways and points than without the two options). North is negative Y, and the response can include water outside the playable bounds. |
| `get_water_features`, older coordinates | Fetch Enchanted Rock water with no option at all. | The file older builds wrote: the same waterways, `ue5_points` / `ue5_rings` with north as POSITIVE Y, and a `ue5_coordinate_note` that says +Y=North. |
| `get_water_features` with `join_paths` | Fetch Enchanted Rock water with landscape_space=true, min_spacing_m=0 and join_paths=true. Then fetch it again without join_paths to another save_path. | The reply has `joined_paths` (path, node, gap and duplicate counts, the longest paths) and a second file `<water file>_joined.json`. The two water files are byte-identical. In the joined file every path has `ue5_points`, `distance_cm` and `segments` naming the source waterway by `feature_index`. |
| `join_paths` | Join the saved Enchanted Rock water file again with join_tolerance_cm=500, then ask for the route between the two ends of the longest path. | No network call. Fewer or equal gaps than at 100 cm, `tolerance_cm` 500 in the file. With `anchor_a` / `anchor_b` the file has `route` (`found`, `legs`, `ue5_points`, `distance_cm`); a pair on unconnected paths gives `found: false` with a reason. |
| `generate_vista_heightmap` | Generate a PNG vista at Enchanted Rock with factor 8 and resolution 1009, base_level=0 and height_scale=100 for both landscapes. | A 24 km heightmap with a JSON sidecar. Expect inner_rect (441,441) to (567,567), XY scale 2380.952381 cm per quad, Z scale 200 and a clipping report. |

The offline C++ automation group is `VibeUE.Terrain.`. It covers the summit projection, tile orientation, request bodies, parameter forms and the missing-key path.
