---
name: viewport
display_name: Viewport Control
description: Control the Unreal Editor level viewport — viewport type, view mode, FOV, exposure, clip planes, layout, realtime and off-screen captures. VibeUE's ViewportService owns the setters for FOV/exposure/type/layout/realtime (set_realtime also reports the override that decides it) and the capture paths; camera transform, view-mode setting and viewport/FOV read-back are Epic's EditorAppToolset / SceneCaptureToolset. Use when the user asks to move the editor camera, change the view mode (Lit/Unlit/Wireframe), set FOV/exposure, switch viewport layout, or frame the level for a screenshot.
vibeue_classes:
  - ViewportService
unreal_classes:
  - LevelEditorSubsystem
  - EditorAppToolset
  - SceneCaptureToolset
keywords:
  - viewport
  - camera
  - perspective
  - orthographic
  - top
  - front
  - wireframe
  - fov
  - exposure
  - quad
  - layout
  - game view
  - realtime
---

# Viewport Control Skill

## 🚨 Two call styles — mixing them up is the #1 failure here

- **VibeUE's `ViewportService`** is `unreal.ViewportService.<method>()` run through
  **`execute_python`** (the table below).
- **Epic's 5.9 toolsets** (`EditorAppToolset`, `SceneCaptureToolset`) are **`call_tool` actions**.
  They carry no `PythonCallable`, so `unreal.EditorAppToolset` **does not exist** — run
  `describe_toolsets` on one for its exact action names, with `include_schemas: true` for the params.

Some getter/setter pairs are now **split across the two**. That is deliberate, not a bug: Epic ships
a reader with no writer in one case and a writer with no reader in the other, so each side keeps the
half the other lacks. The table in "What moved to the engine" says which is which.

## Methods (VibeUE `ViewportService` — `execute_python`)

| Method | Description |
|--------|-------------|
| `get_viewport_info()` | Get full viewport state (type, camera, FOV, exposure, layout, realtime and the override that decides it) |
| `set_viewport_type(type)` | Switch perspective/orthographic views |
| `get_view_mode()` | Get current rendering mode (**the setter is Epic's** — see below) |
| `set_fov(degrees)` | Set field of view (5-170, default 90). ⚠️ PERSISTS into the user's editor settings (**the getter is Epic's** — see below) |
| `set_near_clip_plane(distance)` | Set near clipping plane (-1 = engine default) |
| `set_far_clip_plane(distance)` | Set far clipping plane (0 = infinity) |
| `set_exposure(fixed, ev100)` | Set fixed/auto exposure with EV100 value. ⚠️ PERSISTS into the user's editor settings — snapshot + restore (see below) |
| `restore_viewport_info(info)` | Put camera, FOV, exposure, base realtime (`realtime_base`) and game view back to a `get_viewport_info()` snapshot (writes only what differs; skips the camera if the view type changed) |
| `capture_with_view(location, rotation, width, height, out_png, fov=0, fixed_exposure=False, ev100=0)` | Draw the REAL level viewport from a temporary camera/FOV/exposure into a PNG, then restore the viewport (on ordinary failures too; see the crash caveat below) |
| `get_editor_window_state()` | JSON: is the main editor window minimized / maximized / foreground |
| `set_editor_window_state(state)` | `"restore"` / `"front"` / `"minimize"` / `"maximize"` the main editor window (JSON reply) |
| `set_game_view(enable)` | Toggle Game View (hides editor icons) |
| `set_allow_cinematic_control(allow)` | Allow Sequencer to control viewport camera |
| `set_realtime(enable)` | Set the viewport's own (saved) realtime flag; returns `False` while another system's override keeps the viewport in the other state (see Realtime Mode) |
| `set_camera_speed(speed)` | Set camera movement speed (1-8) |
| `set_viewport_layout(name)` | Switch viewport layout (single, quad, etc.) |
| `get_viewport_layout()` | Get current layout name |
| `capture_scene(location, rotation, width, height, out_png, ortho_width=0, fov=90, manual_ev100=0)` | Synchronous SceneCapture2D → PNG that works while the editor is backgrounded (see below) |

---

## What moved to the engine (4 more `ViewportService` tools removed in 5.9)

| Was (removed) | Use instead | Style |
|---|---|---|
| `get_viewport_type()` | `SceneCaptureToolset.ListEditorViewports` (each entry's `DisplayName` is built from that client's viewport type) or `SceneCaptureToolset.GetActiveEditorView` → `Camera.ProjectionMode` | `call_tool` |
| `get_fov()` | `SceneCaptureToolset.GetActiveEditorView` → `Camera.FOV`. **Asymmetric on purpose:** the *getter* is Epic's, while the *setter* `set_fov` stays VibeUE's — Epic ships no FOV writer. | `call_tool` to read, `execute_python` to write |
| `set_view_mode(mode)` | `EditorAppToolset.SetViewportViewMode` — takes the full `EViewModeIndex`, so it is strictly broader than VibeUE's 9 strings. **Asymmetric the other way:** `get_view_mode()` stays VibeUE's because Epic ships the setter with no reader. | `call_tool` to write, `execute_python` to read |
| `set_exposure_game_settings()` | It was only an in-plugin duplicate of `set_exposure(False)`. Use that, or `EditorAppToolset.SetShowFlag("EyeAdaptation", true)` to put auto exposure back. | `execute_python` / `call_tool` |

Earlier moves still in force: `ViewportService` has no `set_camera_location` /
`set_camera_rotation`. Reading and positioning the viewport camera is Epic's **`EditorAppToolset`**
(`GetCameraTransform` / `SetCameraTransform`, plus `FocusOnActors` to frame actors).

`ViewportService` still owns: viewport type (set), view mode (get), FOV (set), clip planes,
exposure, game view, cinematic control, realtime (set, with the override that decides it), camera speed,
layout get/set, both capture paths, and the editor window state.

## Critical Rules

### 🛑 `set_exposure`, `set_fov` and `set_realtime` PERSIST — always snapshot and restore

The editor saves the level viewport's FOV, exposure and realtime flag into `EditorPerProjectUserSettings.ini`.
A script that calls `set_exposure` / `set_fov` / `set_realtime` and exits leaves the **user's** viewport that way —
and it comes back on **every later launch**. A fixed EV100 tuned for a capture (say 12) on a dim
map turns the Lit viewport black (only selection outlines and spline points stay visible); a
capture FOV of 73.8 stays forever. Never change them without putting them back:

```python
import unreal
info = unreal.ViewportService.get_viewport_info()   # snapshot FIRST
try:
    unreal.ViewportService.set_exposure(True, 12.0)
    unreal.ViewportService.set_fov(60.0)
    # ... capture ...
finally:
    unreal.ViewportService.restore_viewport_info(info)   # camera, FOV, exposure, base realtime, game view
```

Restore details: realtime is restored from `info.realtime_base` (the user's own setting, the one the
editor saves), never from `info.is_realtime` — that one includes temporary overrides, such as the
"Background Process" realtime-off override a backgrounded editor puts on every viewport. The camera
pose is only restored when the viewport is still in the snapshot's view type (`info.viewport_type`);
otherwise it is skipped with a warning — switch the type back first, then restore again.

Or let one call do it all — `capture_with_view` applies the camera/FOV/exposure, draws the real
level viewport once, writes the PNG and restores everything. The restore is scoped, so ordinary
failures and early returns restore too. **Crash caveat:** an access violation inside the draw is
caught by the Python runner's SEH guard, and SEH unwinding runs no destructors, so then the shot's
FOV/exposure/camera stay in the session (and get saved at exit). The snapshot is logged at Display
first (`CaptureWithView: snapshot before the temporary view: ...`) — put those values back by hand.
`res.view_applied` is False when it refused before touching the viewport:

```python
import unreal
res = unreal.ViewportService.capture_with_view(
    unreal.Vector(0, 0, 800), unreal.Rotator(roll=0, pitch=-20, yaw=90),
    1280, 720, "train_preview.png", 60.0, True, 10.0)   # fov, fixed_exposure, ev100
print(res.success, res.output_path, res.error_message)
```

If a viewport is already stuck on a fixed exposure, `set_exposure(False)` puts it back on game
settings (`set_exposure_game_settings` was removed — it only duplicated that call); if eye
adaptation itself is off, `call_tool SetShowFlag {"flagName": "EyeAdaptation", "bEnabled": true}`
re-enables it. `capture_with_view` refuses (and touches nothing) during PIE, in an orthographic
viewport, while the viewport pilots an actor or is locked to a Sequencer camera (moving the camera
would move that actor, and its FOV would override yours), and while the editor window is
minimized — `set_editor_window_state("restore")` fixes the last one.

### A minimized editor window freezes PIE and blocks captures

After a scripted relaunch the editor can come up minimized: PIE then ticks nothing (world time stays
0) and captures refuse with "window is minimized". Check and fix it from Python:

```python
import unreal, json
print(json.loads(unreal.ViewportService.get_editor_window_state()))
r = json.loads(unreal.ViewportService.set_editor_window_state("restore"))   # no-op if not minimized
assert r["success"] and not r["is_minimized"], r
```

`"front"` also asks the OS for the foreground; Windows may refuse that for a background process
(`success: false`, `error_code: "STATE_NOT_REACHED"`), but a restored window is all PIE and
the engine capture tools need. Headless hosts reply `{"success": false, "error_code": "NO_WINDOW"}`.

### ⚠️ A black capture usually means no lighting, not a broken mesh

The most common cause of an all-black (or blown-out white) capture is the **level**, not the camera
and not the asset you just built. Two things to check before you start debugging geometry:

1. **A level made with `new_level()` has no lighting at all** — no sun, no sky, no atmosphere. Use
   `new_level_from_template(path, "/Engine/Maps/Templates/Template_Default")` instead (see the
   `level-actors` skill). If you must light an empty level by hand you need a DirectionalLight that
   genuinely points **down** — `unreal.Rotator(roll=0, pitch=-48, yaw=125)`, and note the argument
   order is (roll, pitch, yaw), so a positionally-passed pitch aims the sun at the sky and the scene
   stays black — plus a SkyLight with `real_time_capture`, and a SkyAtmosphere.
2. **Auto-exposure lies about colour.** With adaptation on, a dark material renders near-white and a
   bright one renders grey, so you cannot judge a material from a capture. Add an unbound
   PostProcessVolume with `auto_exposure_method = AEM_MANUAL`; then `auto_exposure_bias` is a
   brightness stop — **higher is brighter**, and the usable window is narrow (0 was pitch black and
   13.5 blown out in one scene; 7.5 was correct). Tune it by capturing, not by reasoning.

Keep the volume out of frame (move it far below the set) — an unbound volume still applies globally
but its bounds box draws in the editor viewport.

### ⚠️ Valid View Types for `set_viewport_type`

Only these exact strings are accepted (case-insensitive):

| String | View |
|--------|------|
| `"perspective"` | Perspective (3D) |
| `"top"` | Top-down (XY) |
| `"bottom"` | Bottom-up (-XY) |
| `"left"` | Left side (-XZ) |
| `"right"` | Right side (XZ) |
| `"front"` | Front (-YZ) |
| `"back"` | Back (YZ) |

```python
# ✅ CORRECT
unreal.ViewportService.set_viewport_type("perspective")
unreal.ViewportService.set_viewport_type("top")

# ❌ WRONG — these are not valid strings
unreal.ViewportService.set_viewport_type("ortho")
unreal.ViewportService.set_viewport_type("iso")
```

### ⚠️ View modes — Epic sets, VibeUE reads

Setting the view mode is `EditorAppToolset.SetViewportViewMode` via `call_tool`
(`set_view_mode` was removed). It takes the engine's full `EViewModeIndex`, so it reaches modes
VibeUE's 9 strings never covered — run `describe_tools` on `EditorToolset.EditorAppToolset.SetViewportViewMode` for the live enum
names.

```
call_tool SetViewportViewMode {"viewMode": "VMI_Wireframe"}
call_tool SetViewportViewMode {"viewMode": "VMI_Lit"}
```

Reading it back is still VibeUE's `get_view_mode()`, which returns one of these strings (Epic ships
no reader):

| String | Rendering Mode |
|--------|----------------|
| `"lit"` | Default fully lit |
| `"unlit"` | No lighting |
| `"wireframe"` | Wireframe overlay |
| `"detaillighting"` | Detail lighting |
| `"lightingonly"` | Lighting only (no textures) |
| `"lightcomplexity"` | Light complexity heatmap |
| `"shadercomplexity"` | Shader complexity heatmap |
| `"pathtracing"` | Path tracing |
| `"clay"` | Clay rendering |

A mode set through the broader engine enum may read back as something outside this list — treat
`get_view_mode()` as a label, not a round-trip guarantee.

**Lumen and Virtual Shadow Map visualisations** (measured on UE 5.9.0 in a private `-RenderOffscreen`
editor on a DX12 SM6 project with Lumen and Virtual Shadow Maps on, read through `capture_with_view`):

- `r.Lumen.Visualize` takes the mode **number** listed in its help text, e.g. `3` Lumen Scene, `5`
  Surface Cache Coverage, `0` off; a name (`r.Lumen.Visualize LumenScene`) sets it to 0. On its own it
  turns the level viewport into that view while `get_view_mode()` still reads `lit`. It needs Lumen to
  render: a project on SM5 (a blank project without RHI settings) drew a red engine warning line
  instead, the same project on DX12 SM6 drew the visualisation. Put it back to `0` afterwards.
- A Virtual Shadow Map view needs the `VisualizeVirtualShadowMap` view mode (it sets the show flag)
  **and** an active visualisation mode. `r.Shadow.Virtual.Visualize <name>` (e.g. `mask`) sets that
  mode. While the cvar is empty, or `none` / `off`, it selects nothing, and the mode falls back to the
  viewport's own saved visualisation setting: `none` does not hide a saved mode. On the fresh viewport
  tested (no saved mode), both were needed: the cvar without the view mode, and the view mode with the
  cvar at `none`, each left the picture lit. Set the view mode with
  `call_tool SetViewportViewMode {"viewMode": "VMI_VisualizeVirtualShadowMap"}`: the console command
  `viewmode VisualizeVirtualShadowMap` sent through `unreal.SystemLibrary.execute_console_command` left
  the level viewport in `lit`. Afterwards put both back: the view mode to the exact `EViewModeIndex` it
  had (`get_view_mode()` is a label, and only `lit` maps one-to-one, onto `VMI_Lit`, so start from a Lit
  viewport or note the mode yourself) and the cvar to its earlier value
  (`unreal.SystemLibrary.get_console_variable_string_value("r.Shadow.Virtual.Visualize")`, often empty).

### ⚠️ Valid Layout Names for `set_viewport_layout`

| Name | Layout |
|------|--------|
| `"OnePane"` | Single viewport (default) |
| `"TwoPanesHoriz"` | Two side-by-side |
| `"TwoPanesVert"` | Two stacked |
| `"ThreePanesLeft"` | Large left + 2 right |
| `"ThreePanesRight"` | Large right + 2 left |
| `"ThreePanesTop"` | Large top + 2 bottom |
| `"ThreePanesBottom"` | Large bottom + 2 top |
| `"FourPanesLeft"` | Large left + 3 |
| `"FourPanesRight"` | Large right + 3 |
| `"FourPanesTop"` | Large top + 3 |
| `"FourPanesBottom"` | Large bottom + 3 |
| `"FourPanes2x2"` | Quad view (2x2 grid) |
| `"Quad"` | Alias for FourPanes2x2 |

### 🚨 FOV Only Works in Perspective Mode

Setting FOV has no effect in orthographic views. Always switch to perspective first:

```python
unreal.ViewportService.set_viewport_type("perspective")
unreal.ViewportService.set_fov(75.0)   # ⚠️ persists — snapshot/restore (see Critical Rules)
```

To read the FOV back, use Epic's `call_tool GetActiveEditorView {}` → `Camera.FOV` (`get_fov` was
removed), or `get_viewport_info().fov`, which still carries it.

### 🚨 Realtime Mode vs On-Demand

When `set_realtime(False)`, the viewport only repaints on interaction. All ViewportService methods force a redraw after changes, so this is transparent to Python callers — but be aware users won't see continuous animation/particles until realtime is re-enabled.

**An override decides, not the flag.** `set_realtime` sets the viewport's own flag (the saved one,
`realtime_base`). While a temporary realtime override is active, the most recent one decides
`is_realtime` instead, and `set_realtime` removes none. It still writes the flag, so the new value
takes effect by itself once the override goes. While an override disagrees with the request, it returns
`False` and logs
`SetRealtime: base flag set to true, but realtime override '<name>' keeps the viewport non-realtime`.
An override that agrees with the request (`set_realtime(False)` under `Background Process`) returns `True`.
`get_viewport_info()` names the override in `realtime_override_message` (`realtime_override` is `True`).
`True` means the flag and the override agree with the request, not that frames are drawing: frames another
system requested make `is_realtime` read `True` for a while after `set_realtime(False)`.

```python
import unreal
if not unreal.ViewportService.set_realtime(True):
    info = unreal.ViewportService.get_viewport_info()
    print("still not realtime:", info.realtime_override_message)   # e.g. "Background Process"
```

Measured in a private `-RenderOffscreen` editor (UE 5.9.0):

| Override (`realtime_override_message`) | Pushed by | Lift it with |
|---|---|---|
| `Background Process` (off) | the editor, every tick while it is unfocused and background throttling is on: an offscreen or unattended editor has it from the first call | `unreal.PerformanceService.set_background_throttling(False)`; gone on the next tick |
| `Level Editor Subsystem Realtime Override` (off) | `LevelEditorSubsystem.editor_set_viewport_realtime(False, key)` | the same call with `True`, only while that override is there: with none, the engine logs an ensure (`No realtime override was found`) |
| `Stats Display` (on) | a stat display (`stat fps`) | the same stat command again |

PIE, Sequencer and some editor modes push overrides of their own (engine source); the same rule applies.

> ⚠️ **Multi-pane read-back caveat:** `get_viewport_info().is_realtime` reflects the *active* pane.
> In a multi-pane layout (e.g. `FourPanes2x2`) where the active pane isn't the primary, `set_realtime(True)`
> can succeed yet `is_realtime` reads back `False`. Verify realtime in `OnePane` layout, or don't rely on
> the read-back to gate logic when in a split layout. (Other fields like view type / FOV / camera read back
> correctly across layouts.)

### Epic's capture tools: the names that exist

All of these are on `SceneCaptureToolset.SceneCaptureToolset` (read from the live toolset, 5.9.0). Names
that agents have guessed and that do not exist: `CaptureScene`, `CaptureFromCamera`, `CaptureOffscreen`,
`CaptureWorld`, `RenderViews`.

| Tool | Required arguments | What it captures |
|---|---|---|
| `Capture` | `world`, `camera`, `mode`, `options` (all four) | Offscreen, from any camera, in a view or buffer mode |
| `CaptureActiveEditorView` | `mode`, `options` | Offscreen, from the editor camera, without changing the viewport |
| `CaptureEditorViewport` | none (`captureTransform`, `annotations`, `bShowUI`, `viewportId` are optional) | The editor viewport itself, redrawn; needs a visible window |
| `CaptureGameViewport` | `world`, `maxResolution` | The PIE or game viewport as drawn, with UI |
| `ListModes` | `bIncludeUnavailable` (`{}` is refused: "input params are required") | The mode names `Capture` takes |
| `DescribeMode` | `mode` | One mode |
| `ListWorlds` / `ListViews` | none / `world` | World paths / cameras to capture from |
| `GetActiveEditorView`, `ListEditorViewports` | none | The editor camera / viewport ids |

The same toolset records video: `RecordViewport`, `StartViewportRecording`, `StopViewportRecording`,
`ListViewportRecordings`.

#### Check a recording for dark edge bands (opt-in)

A recording can come back with near-black rows along an edge on some frames, most often frame 0,
while the tool reports success. `scripts/check_video_bands.py` reads every frame through `ffmpeg`
(needs `ffmpeg` and `ffprobe` on PATH; stdlib Python otherwise) and lists them. Recordings land in
`<Project>/Saved/Recordings/Viewport_*.mp4`; the tool returns that file as `/Saved/Recordings/...`
(prefix the project folder). Run the check outside the editor:

```bash
python Plugins/VibeUE/scripts/check_video_bands.py C:/Proj/Saved/Recordings/Viewport_20260101-120000_abc.mp4
```

Or import it (`sys.path` must hold the plugin's `scripts/` folder):

```python
import check_video_bands
report = check_video_bands.check_video_bands("C:/Proj/Saved/Recordings/Viewport_20260101-120000_abc.mp4")
report["verdict"]       # "clean", "bands" or "inconclusive" (no frame bright enough to judge)
report["band_frames"]   # [{"frame": 0, "bands": [{"side": "top", "rows": 14, "fraction": 0.0778}]}]
```

Frames are numbered from 0 and measured at 320x180: `rows` counts analysis lines in from that edge
(columns for left/right), `fraction` is the approximate share of the height (width). A band must
cover a whole analysis line to be found: about height/180 source rows (6 at 1080p) at the top or
bottom, width/320 columns (6 at 1920 wide) at the sides. Not reported, on the frames bright enough
to judge: a letterbox or pillarbox (equal bars on opposite edges on every judged frame, including
frames where both bars read up to two lines deeper; a band past one bar, or further, still is)
and frames dimmed by a fade (listed in `dark_frames`, not judged). A shot whose edge really is
near-black (night sky) reads as a band, so look at the listed frames before re-recording.

A file that decodes to a different number of frames than its container declares (`nb_frames`; an
MP4 cut short after its index) is an error, not a verdict; containers without a declared count
(MKV) are compared with their readable packets, which does not catch a cut at a packet boundary.
Each `ffprobe`/`ffmpeg` run is killed after `--timeout` seconds (default 600). CLI exit codes:
0 clean, 2 bands, 3 inconclusive, 64 unreadable, incomplete or timed-out video or bad arguments,
69 `ffmpeg`/`ffprobe` not found. Thresholds are options (`--dark-level`, `--row-dark-fraction`,
`--dim-ratio`, `--letterbox-tolerance`).

### 📸 Epic's `Capture` action: the PNG is not in the text

The off-screen capture action is **`SceneCaptureToolset.SceneCaptureToolset.Capture`** (there is no
`CaptureOffscreen` or `CaptureScene` action; `capture_scene` is the `ViewportService` Python method
below). It takes an explicit world and camera and never touches a viewport:

```json
{"world": "/Game/Maps/L_Level.L_Level",
 "camera": {"location": {"x": 1200, "y": -800, "z": 900},
            "rotation": {"pitch": -20, "yaw": 45, "roll": 0},
            "projectionMode": "Perspective", "fOV": 90},
 "mode": "Lit",
 "options": {"width": 1280, "height": 720, "screenPercentage": 1.0, "visualizationSubMode": ""}}
```

(`ListWorlds` gives the world paths, `ListModes` the mode names.)

**`Lit` mode leaves everything outside direct light black on a Lumen map.** `Capture` builds its view
without a view state, and Lumen needs one, so sky and bounced light are missing: the sky and the sunlit
surfaces look right, every shaded surface is pure black, and `warnings` stays empty. Measured on a
daylit courtyard with a real-time sky light (UE 5.9.0, shaded ground, mean of 255): `Capture` `Lit` 0.1,
`Capture` `Unlit` 109, `CaptureEditorViewport` 153. This is not exposure and not a missing light. For a
lit offscreen picture use `ViewportService.capture_scene` (below) or `vibeue.capture_scene_warm`; for
the editor's own view use `CaptureEditorViewport` with a `captureTransform`, which needs the editor
window visible; `Unlit` is enough to check geometry and base colours.

**Where the bytes arrive depends on how you call it:**

- **Over MCP (`call_tool`)** the reply has two content blocks. The text block is
  `{"returnValue": {"image": "urn:toolresult:Capture:...", "warnings": [...]}}` and the PNG is in a
  separate **`image` content block** (`mimeType` `image/png`, base64 `data`). The `urn:toolresult:...`
  string is a **reference to that block, not image data**: base64-decoding it writes a few dozen bytes
  of garbage, not a PNG.
- **From a shell**, let the client save the block:

  ```bash
  python Plugins/VibeUE/scripts/vibeue_client.py call --image-out C:/Proj/Saved/shot.png \
      SceneCaptureToolset.SceneCaptureToolset.Capture '{"world": "...", "camera": {...}, "mode": "Lit", "options": {...}}'
  ```

  It checks the block is one complete PNG, writes it (the text is still printed), and exits 1 leaving
  the file as it was when the tool failed or the reply has no image, several, or a broken one. Without
  `--image-out` it prints the text and says on stderr that an image block came with it.
- **In-process (`vibeue.exec_tool_await` inside `execute_python`)** there is no reference: the result's
  `image` is `{"data": "<base64 PNG>", ...}`, which is what `vibeue.capture_poses(..., buffers=...)`
  decodes for you.

### 📸 Capture that works while backgrounded

A viewport capture needs a visible viewport. When the editor window is hidden, minimised or in a
background tab, 5.9's `SceneCaptureToolset.CaptureEditorViewport` (called `CaptureViewport` in 5.8)
refuses with `the viewport Level Viewport (Perspective) is in a background tab or a hidden or
minimized window`: it does not return an old frame. `CaptureEditorImage` and `HighResShot` were
measured on 5.8 only, where they returned a **stale frame** because the level viewport does not
pump frames. The
reliable path is **`ViewportService.capture_scene(...)`**: it spawns a transient `ASceneCapture2D`,
renders one frame synchronously with `CaptureScene()`, reads the pixels back and writes the PNG
in-call. No viewport pumping, no `editor_invalidate_viewports()` + sleep dance.

```python
import unreal

# Perspective grab of a spot in the level (works even when the editor window is hidden)
res = unreal.ViewportService.capture_scene(
    unreal.Vector(1200, -800, 900),          # camera location
    unreal.Rotator(pitch=-20, yaw=45, roll=0),  # kwargs — Rotator positional order is (roll,pitch,yaw)
    1280, 720,                                # width, height (px)
    "C:/temp/shot.png",                       # absolute path, or relative → Saved/VibeUE/Captures
    manual_ev100=-5.0)                        # 0 = auto; a fixed EV100 target for a hidden editor: lower = brighter — see below
if res.success:
    print("wrote", res.output_path, res.file_size_bytes, "bytes")
else:
    print("failed:", res.error_message)
```

**Baked-in facts (measured — these are why the hand-rolled recipe existed):**

- **Alpha.** The capture source is `SCS_FINAL_COLOR_LDR`, which yields **alpha 255**. `SCS_BASE_COLOR`
  writes **alpha 0**, producing a PNG that renders as a **blank white page** in most viewers even
  though the file is a full-size capture. `capture_scene` forces the exported alpha to 255 regardless,
  so its PNGs are always opaque. (Check the file *size*, not just the preview — a truly empty PNG is a
  few KB.)
- **Format.** The render target is `RTF_RGBA8`. The engine default (`RTF_RGBA16f`, a float format)
  writes non-PNG bytes; `capture_scene` never uses it.
- **Lighting.** The capture renders with a view state of its own, so Lumen and the sky and bounced
  light it carries apply, and surfaces outside direct sunlight are lit as in the viewport. Before
  that, on a Lumen map with a real-time sky light, they came out **pure black** while the sky and the
  sunlit surfaces looked right (shaded ground of a daylit courtyard, UE 5.9.0: 0.1 of 255 without the
  view state, 83 with it). It is still one frame with nothing rendered before it;
  `vibeue.capture_scene_warm` (the `pie-testing` pack) renders several first.
- **Exposure.** Leave `manual_ev100=0` (default) to keep the engine's **automatic** exposure; it read
  well with the editor window visible. In a hidden or offscreen editor pass a **fixed** exposure:
  with `manual_ev100` != 0, `capture_scene` switches to a manual exposure **decoupled from the physical
  camera**, where the value is the exposure **TARGET in EV100** — exactly like a camera's metered EV:
  **higher EV100 is DARKER** (it assumes a brighter scene and stops down), lower/negative is brighter,
  about one stop per unit. Measured on a daylit scene, mostly in shade (UE 5.9.0, mean of 255): `0`
  (auto) → 92, `+1` → 1.6, `-2` → 19, `-4` → 65, `-5` → 103, `-6` → 145, `-8` → 210. **Try `-5` first
  for a daylit scene.** Tune by capturing. `vibeue.capture_scene_warm(ev100=...)` reads the value the
  same way.
  > Note: the engine's own `AutoExposureBias` runs the other way (a compensation of `pow(2, bias)`:
  > positive brightens). Both calls negate the value for you; set the bias yourself on a hand-built
  > `SceneCapture2D` and a negative value is near-black. A `manual_ev100` tuned on a build where
  > `capture_scene` had no view state gives a brighter picture now (`-6` was 63 of 255 there): tune again.
- **Cleanup.** The transient capture actor and its render target are destroyed inside the call — no
  stray actors are left in the level.

**Minimap / top-down map recipe (orthographic, north-up):**

```python
import unreal
# Ortho capture centred over the map, looking straight down, north-up.
# ortho_width = the world-space span you want to cover (e.g. the landscape size in uu).
map_size = 500000.0  # uu across
res = unreal.ViewportService.capture_scene(
    unreal.Vector(0, 0, 100000),                    # high above centre; Z only needs to clear geometry
    unreal.Rotator(pitch=-90, yaw=-90, roll=0),     # pitch=-90 looks down; yaw=-90 makes +X point up = north-up
    2048, 2048,
    "minimap.png",                                  # → Saved/VibeUE/Captures/minimap.png
    ortho_width=map_size,
    manual_ev100=-5.0)   # fixed exposure for a hidden editor; LOWER (more negative) = brighter
```

- `ortho_width > 0` selects **orthographic** projection (and `fov` is ignored); `ortho_width == 0`
  (default) is **perspective** using `fov`.
- The rotation `(pitch=-90, yaw=-90, roll=0)` yields a **north-up** image (world +X points to the top).
  This is a convention of the caller's rotation, not something the API forces — pass a different yaw to
  rotate the map.
- For flat map labels, a `TextRenderActor` at rotation `(roll=0, pitch=90, yaw=90)` reads correctly in
  this north-up view.

### Hand-built SceneCapture2D: show-only lists and scene depth

`capture_scene` covers a lit picture. For a mask or a depth pass of chosen actors (cover, shade or
height checks), build the `SceneCapture2D` yourself. Measured on UE 5.9.0 in a private
`-RenderOffscreen` editor (a renderer is needed; `-nullrhi` cannot capture):

- **`show_only_actors` cannot be set from Python**, not even on a spawned capture:
  `set_editor_property("show_only_actors", [...])` raises `Property 'ShowOnlyActors' ... cannot be
  edited on templates`. Call `cc.show_only_actor_components(actor)` per actor (it fills the component
  list, so `show_only_actors` still reads `[]`) and `cc.clear_show_only_components()` to empty it.
- **Set `primitive_render_mode` to `PRM_USE_SHOW_ONLY_LIST` yourself.** `show_only_actor_components`
  switches the mode as a side effect, but only when it is given an actor: with an empty list nothing
  switches it, the capture keeps rendering the whole scene, and "nothing listed" reads as the floor.
- **Base colour** (`SCS_BASE_COLOR` into `RTF_RGBA8`) with that list draws the listed actors in flat
  colour and everything else black, with alpha 0 on every pixel.
- **Scene depth** (`SCS_SCENE_DEPTH` into `RTF_RGBA16F`) holds the distance along the view axis in cm
  in R. Read it with `read_render_target_raw(world, rt, False)`: with the default normalisation
  (`True`) an empty pass and a floor 1000 cm away both read 1.0. A pixel where nothing listed was hit
  reads **65504** (the largest half-float), not 0, so an empty pass is all 65504.

```python
import asyncio
import unreal
# Inputs: location, rotation (unreal.Rotator(roll=0, pitch=-90, yaw=0) looks straight down), show = [actors]
world = unreal.get_editor_subsystem(unreal.UnrealEditorSubsystem).get_editor_world()
actors = unreal.get_editor_subsystem(unreal.EditorActorSubsystem)
cap = actors.spawn_actor_from_class(unreal.SceneCapture2D, location, rotation)
try:
    cc = cap.capture_component2d
    cc.set_editor_property("capture_every_frame", False)
    cc.set_editor_property("primitive_render_mode",       # explicit: an empty show list switches nothing
                           unreal.SceneCapturePrimitiveRenderMode.PRM_USE_SHOW_ONLY_LIST)
    for actor in show:              # not set_editor_property("show_only_actors", ...): Python cannot set it
        cc.show_only_actor_components(actor)
    rt = unreal.RenderingLibrary.create_render_target2d(
        world, 256, 256, unreal.TextureRenderTargetFormat.RTF_RGBA16F)
    cc.set_editor_property("texture_target", rt)
    cc.set_editor_property("capture_source", unreal.SceneCaptureSource.SCS_SCENE_DEPTH)
    cc.capture_scene()
    await asyncio.sleep(0.3)        # let it render (execute_python allows a top-level await)
    depth = [c.r for c in unreal.RenderingLibrary.read_render_target_raw(world, rt, False)]   # cm, raw
finally:
    actors.destroy_actor(cap)
hit = [d for d in depth if d < 65504.0]   # 65504 = nothing listed was hit at that pixel
```

---

## Workflows

### Inspect Current Viewport State

```python
import unreal
info = unreal.ViewportService.get_viewport_info()
view_mode = unreal.ViewportService.get_view_mode()
print(f"Type: {info.viewport_type}")
print(f"View Mode: {view_mode}")
print(f"Location: {info.location}")
print(f"Rotation: {info.rotation}")
print(f"FOV: {info.fov}")
print(f"Layout: {info.layout}")
print(f"Realtime: {info.is_realtime}")
print(f"Game View: {info.is_game_view}")
```

### Cycle Through Orthographic Views

```python
import unreal
for view in ["top", "front", "right", "perspective"]:
    unreal.ViewportService.set_viewport_type(view)
```

### Switch to Quad View and Back

```python
import unreal
# Switch to quad (2x2) layout
unreal.ViewportService.set_viewport_layout("Quad")

# Switch back to single pane
unreal.ViewportService.set_viewport_layout("OnePane")
```

### Set Up Architecture Review Camera

```python
import unreal
# ⚠️ FOV, exposure and realtime persist into the user's editor settings: snapshot first and call
# unreal.ViewportService.restore_viewport_info(info) when the review is over.
info = unreal.ViewportService.get_viewport_info()
# Perspective with narrow FOV for minimal distortion
unreal.ViewportService.set_viewport_type("perspective")
unreal.ViewportService.set_fov(60.0)
unreal.ViewportService.set_game_view(True)
unreal.ViewportService.set_exposure(True, 1.0)  # Fixed exposure
unreal.ViewportService.set_realtime(True)  # False while an override keeps it off: see Realtime Mode
```

### Wireframe Debugging

Setting the mode is a `call_tool`, reading it back is Python:

```
call_tool SetViewportViewMode {"viewMode": "VMI_Wireframe"}
# ... inspect mesh topology ...
call_tool SetViewportViewMode {"viewMode": "VMI_Lit"}
```

```python
import unreal
print(unreal.ViewportService.get_view_mode())   # confirm where you ended up
```

### Position Camera at Specific Location

Camera placement now lives in the engine **`EditorAppToolset`** (`SetCameraTransform`), called via
`call_tool`. From Python you can still drive it through the editor subsystem:

```python
import unreal
# Move camera to a bird's-eye view (location, rotation)
# ⚠️ Rotator positional order is (Roll, Pitch, Yaw) — always use kwargs
unreal.get_editor_subsystem(unreal.UnrealEditorSubsystem).set_level_viewport_camera_info(
    unreal.Vector(0, 0, 5000), unreal.Rotator(pitch=-90))
```

To frame specific actors instead of guessing coordinates, prefer the engine
`EditorAppToolset.FocusOnActors` action (or load the `level-actors` skill for
`EditorAppToolset.FocusOnActors`, which frames the selected actors from their bounds).

### Configure Clipping Planes

```python
import unreal
# Tighten near clip for close-up work
unreal.ViewportService.set_near_clip_plane(1.0)

# Set far clip to avoid rendering distant objects
unreal.ViewportService.set_far_clip_plane(50000.0)

# Reset to defaults
unreal.ViewportService.set_near_clip_plane(-1)  # Engine default
unreal.ViewportService.set_far_clip_plane(0)     # Infinity
```

### Exposure Control

```python
import unreal
# ⚠️ Exposure persists into the user's editor settings: snapshot, and restore when done
info = unreal.ViewportService.get_viewport_info()

# Fix exposure for consistent lighting review
unreal.ViewportService.set_exposure(True, 1.0)

# Adjust to bright/dark scene
unreal.ViewportService.set_exposure(True, -2.0)  # Darker
unreal.ViewportService.set_exposure(True, 4.0)   # Brighter

# Return to auto exposure (game settings) — set_exposure_game_settings was removed as a duplicate
unreal.ViewportService.set_exposure(False)

# Or put back exactly what the user had (fixed or game settings, EV100, FOV, camera)
unreal.ViewportService.restore_viewport_info(info)
```

## Sample scripts (run via `execute_python`)

- **`scripts/set_camera.txt`** — position the editor camera and set the view mode.

## Additional gotchas

- **5.9's `SceneCaptureToolset.CaptureEditorViewport` honours `captureTransform` and puts the viewport back.** Checked on 5.9.0 with only `captureTransform` passed (`translation`, `rotation`, `scale3D`; no `annotations`): the reply's `metadata.camera` was the requested pose, and `ViewportService.get_viewport_info()` read the same location and rotation before and after the call. The older statement in this pack, that both optional params had to be present and that the transform was ignored, was measured against 5.8's `CaptureViewport` and does not hold on 5.9. `capture_with_view` remains for what `CaptureEditorViewport` does not take: a field of view, a fixed exposure and an output size for the one shot, written straight to a PNG path.
- The ~1 MB base64 result of an engine capture still has to be decoded to a file before it can be viewed.
- Outside PIE the MCP-driven viewport does not pump frames, so captures are stale — static actors render but dynamic FX are absent and `HighResShot` never fires. Call `PerformanceService.set_background_throttling(False)` first (still a VibeUE tool, and the only thing that defeats background throttling); asset thumbnails still render fine while backgrounded.
- `CaptureEditorImage` returns the previous frame unless you call `editor_invalidate_viewports()` and wait briefly first.
- Use `capture_scene` for a real off-screen render instead of hand-building a `SceneCapture2D`; in a hidden or offscreen editor pass a fixed `manual_ev100` (an EV100 target: negative = brighter, around `-5` for daylight; see the measured values above) instead of relying on automatic exposure.
- Never A/B a capture against one taken earlier in the session — streaming, LOD and lighting drift between moments; after a material change, recompile and discard one warm-up capture or the thumbnail shows the default checker.

## Reference pages

Open these with the paths below; UE rewrites them to absolute paths when it serves this skill.

- [scripts/set_camera.txt](scripts/set_camera.txt) - runnable sample
