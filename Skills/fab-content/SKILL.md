---
name: fab-content
display_name: Fab Content (find, see, install)
description: Find Fab content the user owns or that is free, SEE what it looks like before and after installing it, install it, and check what an installed pack holds (FabPreviewService on top of the engine's FabToolset). Use when the user asks for assets from Fab or "my library", wants to pick between Fab listings or packs by how they look, asks what a pack contains, or before building or generating an asset that might already exist on Fab.
keywords:
  - fab
  - marketplace
  - my library
  - owned assets
  - asset pack
  - install from fab
  - thumbnail
  - contact sheet
  - what does it look like
vibeue_classes:
  - FabPreviewService
---

# Fab content: find, see, install

The engine (UE 5.9, plugin `Fab`) owns the Fab account work in `FabToolset.FabToolset`:

| Tool | Does |
|---|---|
| `SearchFabMyLibrary` | What the signed-in account owns: `listingId`, `title`, `seller`, `sellerId`, `installable`, `installOptions`, `thumbnailUrl`, `nextCursor` |
| `SearchFabListings` | The public catalog (`bFreeOnly` for free ones) |
| `SearchFabSellers(sellerName, count=12, cursor="")` | Sellers by name (3+ characters), for the `sellers=<id>` filter of the two searches. UE 5.9 Preview 2 and later |
| `GetFabListingDetails` | Description, licence, `fabUrl` of a LIVE listing. Needs a signed-in account since Preview 2 (it signs in silently when it can) |
| `InstallFabListing` | Starts the download of one install option (fire-and-forget). Since Preview 2 a glb / gltf / fbx / converted-files install can answer `choose-file`: call again with the `fileId` of one listed entry |
| `FabSignIn` | Opens the browser sign-in (only when a search says nobody is signed in) |

Preview 2 (engine changelist 60738873, Fab plugin 0.0.23) also added tag, rating and date-added filters and more
sort orders to both searches: read the live parameter list with `get_symbol` before relying on a filter, the
"Facts" below were measured on Preview 1.

VibeUE adds what those cannot do, `VibeUE.FabPreviewService`, with results that arrive as **real images**
(an MCP image block; in Python a `ToolsetImage` with base64 `data`, plus `save_image_path` to write a file):

| Tool | Does |
|---|---|
| `ListingImageSheet(imageUrls, labels, cellSize=256, columns=0, saveImagePath="")` | Downloads up to 48 listing pictures (the `thumbnailUrl` of search results) and tiles them into ONE numbered contact sheet. Each cell reports the picture's real size; `bLowDetail` (orange number) = under 256 px, too small to judge by |
| `PackSheet(contentPath, classNames="StaticMesh,SkeletalMesh", maxAssets=30, cellSize=256, columns=0, bRenderMissing=true, saveImagePath="")` | After an install: the assets under a folder as one numbered sheet (saved thumbnails, rendering the ones without a usable one), the folder's asset count by class and its bytes on disk |
| `RefreshThumbnails(contentPath, classNames="StaticMesh,SkeletalMesh", bOnlyBlank=true, bSave=true)` | Re-renders (after finishing the asset's builds) and saves the saved thumbnails under a folder that are missing or blank, so the Content Browser and later sheets show the asset |

For one asset at full size use `EditorToolset.EditorAppToolset.CaptureAssetImage`; for saved thumbnails one
image per asset, `GetAssetThumbnails`.

## Workflow

```python
import json
lib = json.loads(await call_tool("FabToolset.FabToolset.SearchFabMyLibrary", keywords="military vehicle", count=24))
rows = lib["results"]
sheet = await call_tool("VibeUE.FabPreviewService.ListingImageSheet",
                        imageUrls=[r["thumbnailUrl"] for r in rows], labels=[r["title"] for r in rows])
{"summary": sheet["summary"], "cells": [(c["index"], c["label"], c["bLowDetail"]) for c in sheet["cells"]]}
```

Over MCP call it directly to get the picture in front of you:
`call_tool(toolset_name="VibeUE.FabPreviewService", tool_name="ListingImageSheet", arguments={"imageUrls": [...], "labels": [...]})`.
From a script the image is base64 in the result (`sheet["sheet"]["data"]`): pass `saveImagePath` and open the
file with your image viewer / file-reading tool. Then install the pick:

```python
import vibeue
opt = row["installOptions"][0]   # prefer assetFormat "unreal-engine"
b = vibeue.fab_install_baseline()   # right before the install: dirty packages + a marker in this editor's log
await call_tool("FabToolset.FabToolset.InstallFabListing", listingId=row["listingId"], title=row["title"], **opt)
out = await vibeue.wait_for_fab_install(row["listingId"], b, timeout_s=900, save=True)
problems = {k: out[k] for k in ("save_error", "outside_roots", "missing_on_disk", "unsaved") if out[k]}
assert out["status"] == "completed" and not problems, out
```

`wait_for_fab_install` waits for the Fab plugin's own records for exactly that listing id: its registration
(`Fab workflow registered for asset <id> (<n> in flight)`) after the baseline, then its end (`completed`,
`cancelled`). Other statuses: `timeout`; `no_log` (no marker found before the deadline; no log selected);
`log_replaced` (the log was replaced or truncated, or its marker record overwritten, during the wait). It then lists
the packages that became dirty since the baseline and, with `save=True` after `completed` only, saves those inside
`roots` (default `/Game/Fab`) through `safe_save_packages`. A package that a later save of the same pass dirties
again (saving a Nanite static mesh sets the Nanite usage flag on its material instance) is saved again, in at most
3 passes in all (`save_passes`). `saved_packages` lists only packages verified on disk and clean
(`deleted_packages` the empty ones saved by deleting their file). Nothing it saw is left unsaved only
when the status is `completed` and `save_error`, `outside_roots`, `missing_on_disk` and `unsaved` are all empty.
Limits: it sees only packages that became dirty, so files an install writes straight to disk are not listed (an
asset pack; the parent materials a Megascans import copies with autosave, `QuixelImportWorkflow.cpp`); do not
edit assets while it waits, since anything dirtied meanwhile is counted as the install's; and it was tested with
stand-in log records, not against a real Fab install.

and once it has landed (see below) look at what came in:

```python
s = unreal.FabPreviewService.pack_sheet("/Game/<PackRoot>/<Pack>", "StaticMesh,SkeletalMesh", 30, 256, 0, True,
                                        r"<abs path>/pack.jpg")
(s.summary, [(c.index, c.label, c.asset_class, c.image_origin) for c in s.cells])
```

## Facts (measured on UE 5.9.0, 2026-11-17)

- **Delisted listings still install.** A pack whose seller left Fab stays in the owner's library as
  `installable: true` with its install options, and `InstallFabListing` downloads it. `GetFabListingDetails`
  answers "no such listing" for it, and its `thumbnailUrl` is a blurred ~143x78 placeholder of 1.7-2.5 KB:
  `ListingImageSheet` flags those `bLowDetail`. Install and judge it with `PackSheet` instead.
- **Filter by seller with the id.** `SearchFabMyLibrary(keywords="<seller name>")` once, take every
  `sellerId` of that seller, then page with `sellers=<id>`, `sortBy="title"`, `count=24` and `cursor` until
  `nextCursor` is absent. There is no total count.
- **Install is fire-and-forget**: `status` is `handed-to-editor`, never "installed". An asset pack downloads
  straight into the project's `Content/<PackRoot>/` and is done when the log has
  `LogFab: Display: Scanning <N> assets for plugin dependencies...` followed by
  `LogFab: Display: Fab workflow completed for asset <listingId>` (35-100 s per pack of a few hundred MB here).
- **"Completed" is not "saved" for imports.** A Megascans, glTF or FBX install is imported into
  `/Game/Fab/...` and the same `Fab workflow completed` record comes right after the import, with the new
  assets still UNSAVED in memory (source: `QuixelImportWorkflow.cpp`, `GenericImportWorkflow.cpp`): close the
  editor without saving and they are gone, and the next session finds nothing. An asset pack's files are on
  disk already. Use `vibeue.wait_for_fab_install(..., save=True)` above, or save the new packages yourself.
  Install one pack at a time: packs of one seller share folders (`<PackRoot>/Shared`) and later packs rewrite
  them. Do not load or open a pack's assets while another install of the same seller runs.
- **Demo content is most of the bytes.** A typical vehicle pack was 597 MB on disk, 340 MB of it the demo
  level's lighting build data; the meshes, materials and textures were about 255 MB. Measure with `PackSheet`'s
  `bytesOnDisk` per folder before deciding what to keep.
- **Packs can write outside `Content/`.** Eleven 4.27/5.0 vehicle packs each dropped a 192x192 `<PackFolder>.png`
  into the PROJECT ROOT. After an install run `git status` on the whole project, not only `Content/`, and remove
  what the pack left there (a file of the same name may already be tracked: check before deleting).
- **Delete an unwanted pack root from disk, not asset by asset.** `AssetDiscoveryService.delete_asset_unattended`
  took about 2.5 s per asset (403 assets would be 17 min) and refuses inside an editor transaction: a script with no
  top-level `await` runs inside one, so `await asyncio.sleep(0)` first. Faster and safe: check with the registry that
  nothing outside the root refers to it, relaunch the editor (nothing from it is loaded then), delete the folder on
  disk, relaunch again so the asset registry forgets it.
- **A re-saved mesh can keep a blank thumbnail.** The editor renders the thumbnail at save time without waiting
  for the asset to finish building, so meshes saved right after a move plus a collision or Nanite change got a
  dark empty-scene checker as their saved thumbnail (13 of 25 in one kit). `PackSheet` does not trust a saved
  thumbnail that holds no picture (no opaque pixel, or near-uniform): it renders that asset, notes it in the cell's
  `error` and the summary, and with `bRenderMissing=false` leaves the cell empty. Fix the packages with
  `RefreshThumbnails(folder)` after any batch edit, before committing. A cell's `imageOrigin` alone does not prove a
  picture: look at the sheet.
- Never press a "Missing plugins: Enable and restart" notification for a pack from an unattended agent; record
  it instead.

## What installs, and what an install writes (UE 5.9.0)

Checked offline in a blank project (no sign-in; each call refused before it reached Fab), and in the engine
source where marked.

- **Installable formats**: `unreal-engine`, `glb`, `gltf`, `fbx`, `converted-files`, `metahuman`; exact
  lower case. Anything else is refused before a download, e.g. `texture-set` (Megascans surfaces and atlases) or
  `GLTF`: "assetFormat must be unreal-engine, glb, gltf, fbx, converted-files or metahuman, ...". So an
  agent cannot install a texture-only listing; that needs a person (the Fab tab or fab.com).
- **Copy the install option from a search row.** `SearchFabMyLibrary` and `SearchFabListings` rows carry
  `installOptions` (only the installable formats, with `engineVersion` / `distributionMethod`);
  `GetFabListingDetails` has only the `assetFormats` codes (source: `FabToolsetJson.cpp`). Refused before any
  download (source only, `FabToolset.cpp`; not run offline): `unreal-engine` without `engineVersion`, a
  `fileId` with `unreal-engine`, a malformed `fileId` or one not belonging to this format.
- **Call it through `call_tool`.** `unreal.FabToolset` has no Python method for the tools
  (`install_fab_listing` does not exist): use `await call_tool("FabToolset.FabToolset.InstallFabListing", ...)`.
- **Not in a commandlet.** A `--commandlet` run skips the Fab plugin's editor start-up (no Fab browser and no
  sign-in set-up, source: `FabModule.cpp`; its log has no `LogFab: Plugin initialized`). The toolset is still
  registered there and refuses bad arguments the same way, but search and install need a full editor with a
  signed-in account.
- **A Megascans import also saves parent materials** (source: `QuixelImportWorkflow.cpp`, not run here): when
  `Content/Fab/Materials` does not exist, the import first copies Fab's parent materials there and saves them
  (`AdvancedCopyPackages` with force-autosave), then records them in the Megascans settings config. The asset
  itself goes to `/Game/Fab/Megascans/<type>/<name>_<id>/<tier>`. Check for `Content/Fab/Materials` before an
  import that must write nothing else.

## Rules

- Before generating or building an asset, look for one: the project, then the owner's library, then free
  listings. Install only from those two searches; never buy.
- Look at the picture before choosing. A keyword match is not a fit.
- After an install, apply the project's content layout (move what is used, delete the rest) through
  `unreal.AssetDiscoveryService.move_assets_clean` (it fixes up the redirectors and reports a twin left at the old
  path; a bare `rename_assets` returns True either way) - never by moving files on disk.
