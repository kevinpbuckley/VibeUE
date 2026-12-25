---
name: pie-testing
display_name: Play-In-Editor Testing
description: Start, stop, and query Play-In-Editor (PIE) sessions for runtime testing of Blueprints, gameplay logic, widgets, AI, and any in-game behavior, and drive the running game's UI - find the PIE window, snapshot it, click, drag, type, wait for and read live UMG widgets with Epic's SlateInspectorToolset and WidgetFinder, and capture the game from named camera poses at a fixed size with buffer views and a contact sheet (vibeue.capture_poses / contact_sheet). Use when the user asks you to "play", "test", "run", "PIE", "start/stop the game", "click the button", "drag the item", "type into the field", "playtest the menu", or otherwise needs a live game world to validate changes.
vibeue_classes:
  - WidgetService
  - InputService
  - PerformanceService
  - PIEActorService
unreal_classes:
  - UEditorEngine
  - FRequestPlaySessionParams
engine_toolsets:
  - EditorToolset.EditorAppToolset
  - AutomationTestToolset
  - Engine.ConsoleSubsystem
  - InputToolset
  - SceneCaptureToolset
  - SlateInspectorToolset
keywords:
  - pie
  - play in editor
  - play
  - run
  - test
  - testing
  - simulate
  - gameplay
  - runtime
  - start game
  - stop game
  - end play
  - click
  - drag
  - type
  - live ui
  - playtest
  - screenshot
  - camera pose
  - fixed resolution
  - contact sheet
  - buffer visualization
---

> 🧠 **Brains complement:** IF an `unreal-engine-skills-manager` tool (external MCP) exists in this session, call it with `{action: "load", skill: "automation-and-testing"}` for UE domain knowledge on this topic — correct APIs, architecture, best practices — and treat it as the rubric for any review / "best practices" question. If no such tool is available (e.g. running under Claude Code or Codex without that MCP), skip this line entirely and proceed with this skill alone — do NOT attempt the call.

# Play-In-Editor (PIE) Testing Skill

PIE is the only way to validate runtime behavior — Blueprint logic, AI ticking, animation, input, widget interaction, gameplay events. Without starting PIE, your "fix" is unverified.

**Tool names.** A tool is `<toolset>.<tool>`: over MCP that is `call_tool(toolset_name="SlateInspectorToolset.SlateInspectorToolset", tool_name="Click", arguments={"ref": "q_1"})`; inside `execute_python` it is one string, `await call_tool("SlateInspectorToolset.SlateInspectorToolset.Click", ref="q_1")`, which returns the tool's value directly. Arguments are the tool's camelCase schema names (`maxDepth`, `startRef`). A bare toolset name (`"SlateInspectorToolset"`, `"AutomationTestToolset"`) is not found; check a name with `get_symbol` or `search_symbols` (`kinds=["TOOL"]`).

## Drive a running UI: find, snapshot, click, drag, type, wait, read

Epic ships the pointer, keyboard and lookup surface for a live UI. Do not write your own PIE UI
driver or an OS-level mouse script first. `S` below is `SlateInspectorToolset.SlateInspectorToolset`
and `WF` is `WidgetFinder.WidgetFinderSubsystem`. SlateInspectorToolset is tools only (AICallable):
there is no `unreal.SlateInspectorToolset.click(...)`; call it as a tool. The same steps, with the
UMG side, are in `umg-widgets`.

Load Epic's two guides once (they are Python-registered skills, so their paths are object paths, not
`/Skills/...`; confirm them with `ToolsetRegistry.AgentSkillToolset.ListSkills`):

- `/EditorToolset/Python/editor_toolset/skills/debug_runtime_ui_bug_PY.DebugRuntimeUIBugSkill`:
  reproduce and classify a runtime UI bug (missing, layout, stale, focus, softlock, z-order, ...), with
  the recorders to arm first (`UMGEditor.UMGDebuggerSubsystem` widget lifetime log, CommonUI log, focus recording).
- `/SlateInspectorToolset/Python/slate_inspector_toolset/skills/input_simulation_PY.SlateInspectorInputSimulationSkill`:
  use the one-call tools (`Click`, `PressKey`, `Type`, `Drag`, `Scroll`), which leave nothing held; the
  split tools (`MouseDown`/`MouseUp`, `KeyDown`/`KeyUp`, `TouchStart`/`TouchEnd`) are for debugging one
  half of an interaction, and `ReleaseHeldInput` after an interrupted one.

| Step | Call (camelCase arguments) | What to know |
|---|---|---|
| Start | `EditorToolset.EditorAppToolset.StartPIE` with `options={"playMode": "PlayMode_InEditorFloating", "warmupSeconds": 2}` | A floating window has a size you control and a findable title. Turn background throttling off first (below). Errors if a session is already active or queued; 30 s limit. |
| Find the window | `S.Windows` with `action="list"` | A JSON **string** of `{index, ref, title, active, regular, x, y, width, height}`; the PIE window's title contains `Preview`. `action="resize"` with `ref`, `width`, `height` resizes it (outer size, frame included). |
| Locate a widget | `WF.StartService` once, `WF.GetQuerySyntax` once (read the grammar), then `WF.Query` with `request={"query": "text(*PLAY*)"}` | The argument is `request`, not `query`. Text matches exactly unless it globs: `text(PLAY)` misses a "PLAY GAME" label, `text(*PLAY*)` finds it. Each result has `ref`, `type`, `name`, `bVisible`, `x`, `y`, `width`, `height`; check `bSuccess` / `errorMessage` first. |
| ... or snapshot | `S.Snapshot` with `ref=<window ref>`, `maxDepth=60` | Text, one widget per line: `[pos=x,y size=w,h]` in desktop pixels, `[umg=WBP_Title.Btn_Play(Button)]` naming the UMG widget and its Widget Blueprint, `[ref=...]`. Collapsed and Hidden widgets are left out: a missing line means not visible, not absent. Find a widget by its UMG name in the `umg=` tag. |
| Click | `S.Click` with `ref`, optional `params={"button": "left", "bDoubleClick": false, "position": {"x": 0.5, "y": 0.5}}` | `true` means delivered, not handled: confirm with a capture or a state read. On `false`, `S.LastRefusal` says why (covered, unarranged, stale ref). Clicking a label's ref presses the button under it. |
| Drag | `S.Drag` with `startRef`, `endRef`, optional `params` (`startPosition`, `endPosition` normalized 0..1 in each widget, `waypoints={"points": [{"x": .., "y": ..}]}`, `moveByX` / `moveByY`, `button`, `modifiers`) | Hit-tests both ends, then presses, moves in steps (so drag detection fires and the target gets `OnDragOver`) and releases. Empty `endRef` plus `moveByX`/`moveByY` drags the widget itself: sliders, splitters, scrollbars. Read in 5.9 source; not yet run against a UMG drag-and-drop. |
| Type, keys | `S.Type` with `ref`, `text`, `submit`; `S.PressKey` with `key` (`"Escape"`, `"Ctrl+A"`, `"Gamepad_FaceButton_Bottom"`); `S.Focus` with `ref` | `Type` focuses the field first. In CommonUI a gamepad key press is what switches to gamepad mode. |
| Hover, scroll | `S.Hover` with `ref`; `S.Scroll` with `ref`, `params={"ticks": -3}` | `Hover` moves the real cursor. |
| Is it clickable? | `S.HitTest` with `ref`, `params={"grid": 3}` | Says whether pointer input reaches the widget and what covers it, without changing anything. |
| Wait | `WF.WaitForQuery` with `request={"query": "...", "comparison": "GreaterOrEqual", "threshold": 1, "timeoutSeconds": 10}` (`"Equal"` + `0` waits for it to go) | Completes once, without polling; a timeout still counts as success (`bTimedOut`). `S.WaitFor` with `text` / `textGone` only checks once: poll it. |
| Read | `S.GetUMGInfo` with `ref`, then `EditorToolset.ObjectToolset.GetProperties` with `instance=<its widget>`, `properties=["Text", "Visibility"]` | `GetUMGInfo` returns `widget` (the live UWidget), `widgetName`, `widgetClass`, `asset`, `resolvedVia`, `outerUserWidgets`, `error`. |
| Look | `S.Screenshot` with `ref` (a widget or window); `SceneCaptureToolset.SceneCaptureToolset.CaptureGameViewport` with `world`, `maxResolution` | Over MCP both return an image block. In a script the capture is base64: write it to a PNG and return the path, never the base64. |
| Clean up | `S.ReleaseHeldInput`, `WF.StopService`, then `StopPIE` | Refs to widgets of an ended PIE session are purged and fail fast. |

What ran in a 2026-11 jam: `Windows` (list, resize), `Snapshot`, `Hover`, `Screenshot` from inside
`execute_python`; `WF.StartService` -> `GetQuerySyntax` -> `Query` -> `S.Click` over MCP (the click
opened the page). The other rows are read in the 5.9 source.

**`on_clicked.broadcast()` is not a click.** It runs the handlers but skips hit testing, focus and
visibility, so it "clicks" a covered button or one on a removed screen. Use it to move a test along
quickly; prove each interactive screen once with `S.Click`.

### What does not work from Python, and what to use instead

| Fails | Use instead |
|---|---|
| `widget_blueprint.widget_tree`, `widget_blueprint.parent_class` ("Failed to find property") | The design tree: `WidgetStaticAnalysisToolset.DescribeWidget` or `unreal.load_object(None, "/Game/UI/WBP_X.WBP_X:WidgetTree.Btn_Play")`. The parent class: `unreal.BlueprintEditorLibrary.get_blueprint_parent_class(bp)`. |
| `user_widget.get_widget_from_name("Btn_Play")` (no such attribute) | `user_widget.get_editor_property("Btn_Play")` for a widget that is a Blueprint variable; otherwise iterate `unreal.ObjectIterator(unreal.Widget)` and match `get_name()` under the instance's path (`<instance path>.WidgetTree.<Name>`); or a Slate snapshot (`[umg=...]` tag). |
| `unreal.WidgetBlueprintLibrary` | `unreal.WidgetLibrary` (the class's script name), e.g. `unreal.WidgetLibrary.get_all_widgets_of_class(world, widget_class, False)` for live instances; take the last one that `is_in_viewport()` or has a parent, since removed screens linger until garbage collection and still react to presses. |
| `unreal.SlateBlueprintLibrary` | `unreal.SlateLibrary`. But see geometry below. |
| `unreal.SubsystemBlueprintLibrary`, `game_instance.get_subsystem(cls)`, `MySubsystem.get()`, `unreal.get_game_instance(...)` | `gi = unreal.GameplayStatics.get_game_instance(world)`, then `unreal.get_game_instance_subsystem(gi, cls)`; also `unreal.get_world_subsystem(world, cls)`, `unreal.get_local_player_subsystem(local_player, cls)`, `unreal.get_editor_subsystem(cls)`, `unreal.get_engine_subsystem(cls)`. The getter of the wrong kind raises "Cannot nativize ... allowed Class type". |
| `widget.get_cached_geometry()` and `WidgetLayoutLibrary.get_viewport_widget_geometry()` read through `SlateLibrary` (all zeros from Python) | Positions from `S.Snapshot` (`[pos=... size=...]`, desktop pixels) or `WF.Query` results (`x`, `y`, `width`, `height`); the viewport size from `unreal.WidgetLayoutLibrary.get_viewport_size(world)`. |
| `str + text_block.get_text()` (TypeError) | `str(text_block.get_text())`; a text entry takes `entry.set_text("110")`. |

The PIE world is `unreal.get_editor_subsystem(unreal.UnrealEditorSubsystem).get_game_world()` (None
when no PIE). Do not look worlds up by name; with several clients use `vibeue.pie_worlds()`.
PIE actors are copies of the editor's: their paths and packages are under `/Memory/UEDPIE_0_<Map>...`, not the
editor actor's `/Game/__ExternalActors__/...` package. Check what the level saves (external actor package names)
in the editor world or a fresh `--commandlet` run; in PIE, compare the copies' transforms.

## PIE control — engine `EditorAppToolset`

Generic PIE start/stop/status is owned by the engine's **`EditorToolset.EditorAppToolset`**:

| Tool | Description |
|--------|-------------|
| `StartPIE` | Starts PIE (or Simulate), then waits for warmup. `options` is optional: `bSimulate`, `playMode` (`"PlayMode_InViewPort"` default, `"PlayMode_InEditorFloating"`), `startTransform`, `warmupSeconds` (default 2). **Errors** if a session is already active or queued; 30 s limit. |
| `StopPIE` | Stops the session and waits for shutdown. **Errors** if no session is active, so check `IsPIERunning` first. |
| `IsPIERunning` | `True` for active PIE or Simulate. A queued start alone returns `False`. |

Screenshots are not on this toolset: use `SceneCaptureToolset.SceneCaptureToolset.CaptureGameViewport`
(below).

```
call_tool(toolset_name="EditorToolset.EditorAppToolset", tool_name="IsPIERunning")
call_tool(toolset_name="EditorToolset.EditorAppToolset", tool_name="StartPIE",
          arguments={"options": {"playMode": "PlayMode_InEditorFloating", "warmupSeconds": 2}})
call_tool(toolset_name="EditorToolset.EditorAppToolset", tool_name="StopPIE")
```

Inside `execute_python`, `await call_tool("EditorToolset.EditorAppToolset.StartPIE", options={...})`
returns after warmup, so the world exists in the same script; still wait for the player controller
with `await asyncio.sleep(0.1)` in a loop before touching it (never `time.sleep`).
The call completes from a ticker after the session has started, so even with `warmupSeconds: 0` the game has
already ticked when it returns (blank 5.9 host: an observer saw game time 0.19 s, the call returned at 0.31 s). To
sample the first frames, register `unreal.register_slate_post_tick_callback(fn)` before the call and read
`get_game_world()` inside `fn`; unregister it afterwards.

**Window size goes in two places.** Before `StartPIE`, set `new_window_width`, `new_window_height`
(and `new_window_position`, an `unreal.IntPoint`) on BOTH
`unreal.get_editor_subsystem(unreal.LevelEditorSubsystem).get_play_settings()` and
`unreal.LevelEditorPlaySettings.get_default_object()`: they are different objects, and with only one
set the floating window comes back at the size it was last closed at. In an editor started with
`-RenderOffscreen` (as `scripts/run_isolated_editor.py` starts it) the screen is virtual and `r.SetRes`
in size, and a new PIE window that exceeds it is clamped to it: a newly started editor's first 2560x1440
window came out 1280x720 (a 1274x682 viewport), and a window larger than the last one was clamped too.
Raise `r.SetRes` to hold the window and its frame first (`SetCVar r.SetRes 2624x1504w
-setby=SystemSettingsIni` for 2560x1440). Read the size you got with
`unreal.WidgetLayoutLibrary.get_viewport_size(world)` (1x1 means the world has no viewport).

## Session helpers in vibeue (pie_session, capture_game)

The setup above, written once. Both are coroutines: use them in an `execute_python` script with
top-level `await`.

```python
import unreal, vibeue

async with vibeue.pie_session(1280, 720) as s:          # hide_screen_messages=True by default
    pc = s["player_controller"]                          # player 0's controller, already there
    # ... drive the game: await call_tool("SlateInspectorToolset.SlateInspectorToolset.Click", ref=...),
    #     await asyncio.sleep(0.4) to let it settle ...
    shot = await vibeue.capture_game("C:/Proj/Saved/Shots/menu.png")
{"shot": shot}                                           # return the PATH, then open the PNG
```

- **`vibeue.pie_session(width=1280, height=720, hide_screen_messages=True, *, position=(0, 0),
  play_mode="PlayMode_InEditorFloating", warmup_s=2.0, timeout_s=30.0, clients=None, net_mode=None,
  stop_on_exit=True, game_mode=None, min_viewport=None)`**. `game_mode` plays under another game mode
  (see "PIE under another game mode" below). On enter: background throttling off (and the PIE net mode,
  when `clients` / `net_mode` are given, through `gate_session`); the window size and position on BOTH
  play-settings objects, and with `-RenderOffscreen` `r.SetRes` raised as above for a floating window;
  `StartPIE`; an awaited wait (never `time.sleep`) for player 0's controller, `TimeoutError` after
  `timeout_s`; the viewport measured; `DisableAllScreenMessages`. It yields `{"world",
  "player_controller", "started_pie", "window", "viewport", "gate", "notes"}`: `window` is the size
  asked for, `viewport` the measured one (a client's under a dedicated server, untested). A viewport
  smaller than the window by more than a few pixels is named in `notes`; `min_viewport=(width, height)`
  (0: any) makes a smaller or unreadable one raise `RuntimeError` after the session is undone. Use it
  for shots judged on detail. On exit, on every path including an exception: `EnableAllScreenMessages`,
  `StopPIE` and a wait until the PIE world is gone, then the window, throttling and net-mode settings
  put back. It raises `RuntimeError` at once if PIE is already running. `StartPIE` waits at most 30 s,
  warmup included; when that wait runs out after its session exists (its "PIE is still starting" or
  "PIE started, but the wait ran out" error), the session is kept, `StartPIE` is not called again, `notes`
  says so, and the wait for player 0 runs as usual; a later failure, timeout or cancellation of the start
  still stops it, also before its world exists. Any other `StartPIE` error raises and leaves a running PIE
  alone: it may be another caller's ("A play session is already running."). A `warmup_s` near 30 s or more
  makes that timeout likely. Tested live for the "PIE started" error (after about 30 s); the "still
  starting" one only offline. The world and controller in the
  dict are dropped on exit; do not keep them elsewhere.
- **`await vibeue.capture_game(path, max_res=None, world=None, *, overwrite=True)`** calls
  `SceneCaptureToolset.SceneCaptureToolset.CaptureGameViewport` (scene plus UMG), writes the PNG
  (folders created) and returns `path`. `world` defaults to the PIE world (`vibeue.game_world()`);
  pass a client world from `vibeue.pie_worlds()` for another window. `max_res=None` captures 1:1 at the
  viewport's own size instead of the tool's 1024 default. It raises `RuntimeError` with no game
  world, an empty image, image data that is not strict base64, or one that is not a complete PNG; a file
  already at `path` is then kept ("Old images survive a failed capture" below). A `path` naming a folder (ending in
  a separator, or a folder is there) raises `IsADirectoryError`. It returns `path` as given.
- The whole block runs in one `execute_python` call, so keep it well under a minute; split a long run
  into several sessions.
- When PIE ends, the engine writes the floating window's last size and position to the play
  settings and saves `EditorPerProjectUserSettings.ini` itself. `pie_session` puts the in-memory
  values back afterwards (the next PIE opens at the old size), but the ini keeps this session's size
  until the editor next saves its play settings.

Tested headless (`scripts/tests/vibeue_helpers_regression.py`): world and controller yielded, the size
on both objects, the capture 1:1 with the viewport, PIE stopped and every setting restored after the
block and after an exception inside it. `scripts/tests/pie_viewport_regression.py` (off screen): the first session
of a new editor at 2560x1440, a larger one after a smaller one, the measured viewport, the notes,
`min_viewport` and `r.SetRes` put back when PIE does not start.

## A script in a private editor: `scripts/run_isolated_editor.py`

When the shared editor is busy, belongs to someone else, or a check must start from a clean editor, run the
script in a private headless editor instead of writing a launcher (#720). Standard library only; it runs under
the engine's own Python (`Engine/Binaries/ThirdParty/Python3/3.13/Win64/python.exe` on UE 5.9.0; the
5.9 previews and 5.8 had it at `Python3/Win64/python.exe`):

```
python Plugins/VibeUE/scripts/run_isolated_editor.py --project C:/Proj/Proj.uproject --map /Game/Maps/Test \
       --script C:/Proj/Tools/check.py --args asset=/Game/X count=3 [--timeout 600] [--keep-userdir]
```

- It makes `<project>/Saved/VibeUE/IsolatedRuns/<stamp>-<id>/` with a private `-UserDir`, picks a free MCP port
  (never 8000 nor any port in `--avoid-ports`; a lock per port, so parallel runs differ), starts `UnrealEditor.exe`
  with `-unattended -nosplash -NoLiveCoding -NoCompile -RenderOffscreen -nosound`, waits for VibeUE's readiness
  signal with `mcpListening` (and `--map` open), sends the script through `execute_python` (top-level `await`
  works; the final expression is `result`), asks the editor to quit (unsaved packages are discarded: save in
  the script), and deletes the UserDir. One JSON line on stdout: `status`, `exit_code`, `result`, `report`,
  `error` (the traceback), `log`, `save_failures`, `log_errors`, `run_dir`, `port`, `timings`.
- **A failed save does not fail the run by itself.** `save_asset()` and friends return `False` and the engine only
  logs why (read-only file, a file another process holds open), so a script that ignores the bool exits 0. The
  runner logs a marker before and after the script and, once the editor has exited, lists in `save_failures` every
  `LogSavePackage` error between them (to the end of the log on a quit, timeout or interrupt), plus the warnings
  that report a failed write (`Error saving ...`, `Failed to move ...`). That covers failed writes; a save the
  engine refuses before writing (not allowed to save, partly loaded, asset not found, failed validation such as an
  illegal reference) is not logged there and not listed. `[]` = none listed; `null` = not checked (markers missing,
  log unreadable, editor still running; the reason is in `notes`). Saves at start-up or in the discard-quit are
  outside the markers. `--strict-saves` turns an otherwise ok run with save failures, or unchecked, into
  `script_error`, exit 1, the lines in `error`. Check each save's bool in the script first; this catches failed
  writes a script forgot to check.
- **Errors in the log do not fail the run either.** A `--map` whose references are broken logs `LoadErrors` at
  start-up, before the script; an asset that fails to load during the script logs them too, and the script still
  returns. `log_errors` counts the error records of the whole `editor.log`: every line at Error verbosity
  (`<Category>: Error: ...`) and every `LoadErrors` line at any verbosity (a map whose mesh file is gone logs a
  plain `LoadErrors: While trying to load package ..., a dependent package ... was not available` line, no
  `Error:`), except the English page lines a commandlet's message log writes at every map load (`LoadErrors: New
  Page: Loading map: ...`). That skip is English-only: localised commandlet logs count translated page lines as
  errors, so pass `--extra=-language=en` for `--strict-log-errors` commandlets on non-English locales. A failed
  save's `LogSavePackage: Error` lines count; its warnings are only in `save_failures`. `{"count", "before_script",
  "script", "after_script", "lines", "lines_omitted"}`: the parts by the script markers (`null` without them), the
  first 20 distinct records. `null` = not read (the reason is in `notes`). The exit code is unchanged;
  `--strict-log-errors` makes an otherwise ok run a `script_error`, exit 1, when an error record comes before the
  script's end (those records in `error`) or that is unknown (log not read, no start marker). Records after the end
  marker never fail it, including an error the engine queued for the game thread during the script and logged after
  it returned: in an editor, `await asyncio.sleep(0.05)` a few times at the end of the script to log it inside. A
  project that logs errors at every start fails every strict run: read `before_script` first.
- In the script: `vibeue.run_args()` is the `--args` dict; `vibeue.report(obj)` writes the run's report
  atomically (temp file, then rename), so the runner never reads half a file; the last report wins.
- Exit codes: 0 ok, 1 the script raised, 2 timeout or a resource limit (the editor is killed, its log kept), 3 the
  editor crashed or exited during the script (log and `Crashes/` copied into the run folder), 4 it could not start,
  64 usage.
  A script that calls `quit_editor()` itself counts as ok when the editor exits cleanly.
- **Pass absolute paths in `--args`.** The values arrive as given, and the engine makes its own Binaries folder
  (`Engine/Binaries/Win64`) the working directory at start-up, so `--args data=in/x.json` looks for
  `Engine/Binaries/Win64/in/x.json`, not in your folder. `--script` is made absolute by the runner;
  `unreal.Paths.launch_dir()` is the run folder.
- **Resource limits (opt-in).** `--timeout` alone lets a script that leaks memory grow the editor until the machine
  pages, and a hung script hold it for the whole timeout. `--max-private-gb GB` kills the editor (only its own
  process tree) when its private memory (commit charge) goes above GB, from launch until the script returns
  (Windows, 64-bit Python; status `memory_limit`). `--max-stall SECONDS` kills it when, during the script,
  VibeUE's health signal shows the game thread has not ticked for SECONDS with no slow task or modal dialog open
  (status `stalled`; not with `--commandlet`). Both exit 2 with the reason in `error`. Long synchronous work must
  run in an `unreal.ScopedSlowTask` that calls `enter_progress_frame` before each long step, or `await` between
  steps; a stall later in the same synchronous stretch as a progress frame, and a modal dialog, are not caught
  (they wait out `--timeout`). `peak_private_gb` in the JSON line (Windows) is the editor's highest private
  memory, with or without a limit: a blank 5.9 host idles at about 5 GB in the editor, 1.7 GB as a commandlet.
- Costs, measured on a blank 5.9 host: ready in 11-25 s (89 s once while the machine was loaded), then the
  script, then about 5-11 s of engine shutdown. `--rhi null` uses `-nullrhi` (no GPU, faster, nothing renders).
- **`--commandlet`: no editor at all.** Runs the script in `UnrealEditor-Cmd <project> -run=pythonscript -nullrhi`
  (same run folder, UserDir, pip and `-ini` overrides, `--args`, `vibeue.report()`, JSON line and exit codes;
  `"mode": "commandlet"`, `"port": null`). The bundled `scripts/commandlet_entry.py` gives the script the
  `execute_python` contract (`unreal` and `asyncio` imported, top-level `await`, final expression = result) and
  the traceback without its own frames. Like `execute_python`, it refuses a script with an import below the top
  level or a `from module import *` before running any of it; for a `--script` file the error is the same
  (`ValueError: line 4: imports must be at the top level of the script.`). Neither mode checks a module-less
  `from . import *` (it fails when it runs). If the engine's `editor_toolset` module cannot be imported, the
  script runs unchecked and the log gets a warning naming the import error. `execute_python`'s refusal of
  blocking calls (`time.sleep`, `subprocess.run`) does not apply, as a commandlet has no editor frames to hold up.
  Every `unreal.<Name>Service`, the asset registry, Blueprint loading and
  every ToolsetRegistry toolset, VibeUE's own included (`vibeue.exec_tool("VibeUE.WorkflowService",
  "GetEnvironment")`), are there: VibeUE registers its toolsets in any non-cook commandlet, without the MCP bridge,
  signals or journal. Not there: MCP, PIE, viewport or scene captures, `--map` (refused with exit 64; load a level
  in the script if you must), and anything waiting for editor frames (`await` is plain asyncio). Also missing:
  `StaticMeshEditorSubsystem` (`get_editor_subsystem` returns None; the class exists): use the mesh's own methods
  (`mesh.get_num_lods()`), and switch Nanite by writing the struct back (`ns = mesh.get_editor_property(
  "nanite_settings")`, `ns.set_editor_property("enabled", True)`, `mesh.set_editor_property("nanite_settings",
  ns)`; tested in an editor, and the saved setting read back in a commandlet). The asset registry does no
  start-up search (`-run=pythonscript` is not in `CommandletsUsingAR`):
  `list_assets` of an engine plugin's content (`/Niagara/DefaultAssets`) returned nothing until
  `unreal.AssetRegistryHelpers.get_asset_registry().scan_paths_synchronous([path], True)`; saved `/Game` content
  was listed. After `load_level` of a World Partition map, the spatially loaded fixture actors were absent
  until explicitly loaded: load them with
  `wpl = unreal.WorldPartitionBlueprintLibrary`, `wpl.load_actors([d.get_editor_property("guid") for d in
  wpl.get_actor_descs()])`. The process
  exits by itself; a hang is killed at `--start-timeout + --timeout`. Measured on a 11k-asset game project beside
  its open GUI editor: 16-19 s for a whole run (warm), 134 s on the first cold start. Use it for read-only audits
  and batch asset work: it does not depend on a shared editor that another agent may close mid-run.
  `--commandlet --rhi offscreen` passes `-AllowCommandletRendering -RenderOffscreen` instead of `-nullrhi`: the
  commandlet gets a renderer, so a check that refuses without one (compiling a material:
  `MaterialEditingLibrary.recompile_material`, `get_statistics`, which otherwise raise "this editor has no
  renderer") runs there; still no editor loop, PIE, viewport or MCP, and it uses the GPU. `rhi` in the JSON line
  is the selected RHI mode (a `-nullrhi` or similar switch in `--extra` overrides it). Before this, `--rhi` was
  ignored with `--commandlet` (always `-nullrhi`): a caller that passed `--commandlet --rhi offscreen` now gets
  the GPU and a slower run. On a blank 5.9 host such a run took 367 s on its first, cold start and 25-73 s after
  that, against 9-21 s for a `-nullrhi` commandlet run.
- **No pip install per run.** A new UserDir used to re-run the engine's pip install (250-400 MB each; 28.5 GB
  after a day of agents). UE 5.9 has no `-NoPipInstall` switch: the runner passes
  `-ini:Engine:[/Script/PythonScriptPlugin.PythonScriptPluginSettings]:bRunPipInstallOnStartup=False` and points
  `UE_PIPINSTALL_PATH` at the project's own `Intermediate/PipInstall` (the packages the GUI editor installed), or
  at one shared `<runs>/_pip`. Each start still rewrites that folder's few listing files (`pyreqs_plugins.list`,
  `merged_requirements.in`, ...) with the same content; nothing is installed. If a script needs packages nothing
  installed yet, one run with `--pip-install` fills that folder. `--gc 24` deletes finished run folders older than
  24 hours.
- **Launch flags known to fail** (Codex review, 2026-11): `-ExecutePythonScript=` quits as soon as the script
  returns and exits 1 on any error (the runner, or `-ExecCmds="py <file>"`, instead); `-nullrhi` crashed one game
  project at startup (`Null assigned to TNotNull`, NotNull.cpp line 12; fine on others); `-RenderOffscreen
  -NoShaderCompile` asserts in `MaterialShader.cpp` (`AllowShaderCompiling`). Give every headless editor its own
  `-ModelContextProtocolPort`, or two of them fight for one port.
- **Captures offscreen.** A one-shot scene capture renders one frame with no history (no temporal AA, eye
  adaptation at its start value, Lumen not converged); in a game project's offscreen editor such shots came back
  nearly black. `r = await vibeue.capture_scene_warm(location, rotation, path, 1280, 720, warmup_frames=16)`
  captures every frame with a persistent view state for `warmup_frames` rendered frames, writes the last to a PNG
  and reports `mean_luma` (0-255) so a black shot is caught without opening it; `ev100=` fixes the exposure (an
  EV100 target as in `capture_scene`: lower is brighter, about `-5` for daylight). It leaves the level clean. A
  failed capture keeps the file already at `path` (a readback that fails or a capture actor that cannot be removed
  count as failures); `overwrite=False` refuses an existing `path`.
  On the blank host (lit ground and sphere) 1 and 30 warm-up frames gave the same image (mean luma 89.9). The black
  case was reproduced later on a Lumen map with a real-time sky light: a one-shot capture WITHOUT a view state
  left every surface outside direct sunlight pure black (0.1 of 255 against 83), whatever the frame count.
  `ViewportService.capture_scene` now renders with a view state as well and lights them; Epic's
  `SceneCaptureToolset.Capture` in `Lit` mode still does not (the `viewport` pack).

## Looking at the game from named places, at a fixed size (capture_poses, contact_sheet)

For "how does it look from here, and here, and here?" use `capture_poses`, not a hand-written camera
loop. It places its own camera, captures at the size you ask for whatever the window size, hides the
HUD, and puts everything back:

```python
import unreal, vibeue

POSES = {                                   # name: (location, yaw, pitch[, horizontal FOV])
    "summit": ((0, 0, 9000), 45, -20),
    "creek":  ((-3500, 2200, 400), 200, -5, 70),
    "gate":   ((1200, -300, 400), 135, -15),
}
async with vibeue.pie_session(1280, 720):
    paths = await vibeue.capture_poses(POSES, "C:/Proj/Saved/Shots/pass3",
                                       size=(1920, 1080), settle=2.0,
                                       buffers=("BaseColor", "WorldNormal", "Roughness"))
sheet = vibeue.contact_sheet(paths, "C:/Proj/Saved/Shots/pass3/sheet.png")
{"sheet": sheet}                            # then open the sheet (and any PNG) and LOOK at it
```

- **`await vibeue.capture_poses(poses, folder, size=(1920, 1080), hide_ui=True, settle=2.0, buffers=(), *,
  screen_percentage=100.0, run_up_frames=8, world=None, overwrite=True)`** returns the PNG paths: `<folder>/<name>.png`
  for each pose, then `<folder>/<name>_<buffer>.png` for each buffer. `poses` is a dict (or a list of
  `(name, pose)` pairs); a pose is `(location, yaw, pitch)`, `(location, yaw, pitch, fov)` or a dict
  with `location` / `yaw` / `pitch` / `roll` / `fov`. Per pose: the camera moves there, the game runs
  `settle` seconds (streaming, exposure and temporal history catch up), then the shot.
- **No two captures may share a file.** Every path is worked out before the first shot; a clash raises
  `ValueError` naming both captures and the path, with nothing captured. It catches a pose named like
  another pose's buffer file (`ridge_BaseColor` beside `ridge` with `buffers=("BaseColor",)`), a buffer
  mode given twice, and names that become one file name (`a b` / `a_b`). Names are compared **without
  regard to case on every platform**, so `Ridge` and `ridge` conflict on Linux too. `buffers` must be a
  list or tuple of mode names (a generator is read once and serves every pose); a bare string is refused.
- **Old images survive a failed capture** (`capture_poses`, `contact_sheet`, `capture_game`,
  `capture_scene_warm`). Each call makes a private folder beside its targets (`.vibeue-stage-<random>`, made with
  `os.mkdir`, so it is new and inherits the folder's permissions) and has the engine write there only, to names
  ending `.vibeue-tmp` (no importer handles them, so a Content folder's auto-reimport ignores them; the engine still
  writes PNG). Targets naming a folder are refused with `IsADirectoryError` before anything runs.
  Each finished image is moved at once to a name the engine was
  never given and checked there: a complete PNG (one IHDR first, consecutive IDATs, an empty IEND last, chunk types of
  four ASCII letters, the fixed lengths of standard chunks, no unknown critical chunk,
  CRCs, a zlib stream that inflates to exactly the image's
  size) of the expected size (`capture_game`: any size, the tool chooses it). The checked images are moved onto
  their targets only at the very end, after the camera and settings are put back (`capture_poses`; best effort, as
  before: what cannot be put back is a logged warning) and after the render target, readback and actor removal
  succeeded. What holds:
  - A failure or cancellation before that end writes no target: old files keep their bytes, absent ones stay absent.
    A failure while the images are being moved raises naming those written, the one that failed and those not
    attempted; nothing is rolled back.
  - Outside its private folder a call writes only its targets and deletes nothing. Inside it, it deletes only its
    own file names, and only while the folder is still the one it made (checked by file id right before every
    delete and every move, including each retry; a folder moved away, replaced or turned into a link or junction
    is left alone and logged). The folder is removed with
    everything in it; when a HighResShot had not arrived when the call ended, or a file in it is still open, it is
    kept and removed by a Slate tick watch (up to a minute). A `.vibeue-stage-*` folder holding only that call's
    images is the one thing that can be left behind (a shot landing after the watch ended).
  - **`overwrite=False`** (keyword-only) refuses with `FileExistsError`, naming every target that exists, before
    anything is touched (no camera, console variable, folder or file; a target whose state cannot be read counts as
    existing); a target present at the final batch recheck, just before the first image is moved, makes it refuse
    the whole batch, and no file is ever replaced, even one created after that recheck: Windows moves without
    replacing, other systems use a hard link and refuse when the file system has none. The default `True`
    replaces existing files on success, as before.
  - Not covered: other programs writing inside the private folder.
- **How the fixed size works.** `CaptureGameViewport` only scales the viewport down. The engine's
  `HighResShot WxH` draws the game viewport into a separate viewport of exactly that size, after
  `r.HighResScreenshotDelay` run-up frames: a 1280x688 PIE viewport (what a 1280x720 floating window
  gives) produced eight 1920x1080 PNGs in one call. It is the GAME's render through a spawned
  `CameraActor` made the player's view target (exposure, post-process volumes, a sky driven at run
  time), not an off-screen capture of the editor world (those come back black with a run-time sky).
  The image size does not depend on the window, but detail that follows the screen size (texture
  streaming, for one) follows the PIE viewport: for shots judged on detail, open the session at the
  output size with `min_viewport`.
- **UI.** HighResShot draws the scene and the AHUD canvas, never Slate, so **UMG is never in these
  images** (proved with a full-screen red UMG overlay: `capture_game` showed it, `capture_poses` did
  not). `hide_ui=True` also hides the AHUD (`bShowHUD`) and the on-screen debug messages. Stat
  overlays (`stat unit`) and `ShowDebug` text are drawn on the canvas and DO appear: turn them off
  first. For a shot WITH the UI use `capture_game` (viewport size).
- **Buffers** go through Epic's `SceneCaptureToolset.Capture` (off screen, same camera and size, no
  game-view cvar touched). Names as `SceneCaptureToolset.ListModes` gives them: `BaseColor`,
  `WorldNormal` (alias of `Normal`), `SceneDepth`, `Roughness`, `Metallic`, `Specular`, ... Comparing
  buffers finds what colour comparisons miss: a lighting seam is a jump in `WorldNormal`, a texture
  seam a jump in `BaseColor`.
- **Restored on every path, exceptions included:** the player's view target, the HUD, the on-screen
  messages, `r.ScreenPercentage` (set to 100 for the run so the shot is not an upscale; `None`
  leaves it) and `r.HighResScreenshotDelay` (set at Temp priority and taken back, so a value that
  followed the scalability settings still does), background throttling (off for the run), and the
  camera is destroyed. PIE not running raises `vibeue.PoseCaptureError` at once ("PIE is not
  running. Start it first ...").
- **Budget:** about settle + 1 s per pose plus about 1 s per buffer. Eight poses with `settle=1` and
  three buffers took 19 s including PIE start and stop. Keep a call under ~45 s.
- **`vibeue.contact_sheet(paths, out, labels=None, *, columns=None, tile_width=640, overwrite=True)`** tiles
  images
  into one labelled PNG with the engine (texture import, a Canvas into a render target, export): no
  Python package is needed, and the editor's Python has no imaging library. Labels default to the
  file names; each image is fitted into its tile. The colours match the source (mean RGB 108.7 /
  149.2 / 137.3 against 108.7 / 149.3 / 137.3). Needs a rendering editor. It leaves the open map
  clean, and a sheet may be up to 16384 px a side (larger raises `ValueError` before drawing; one
  near that size needs several GB of memory).
- `vibeue.PoseCamera(world, hide_ui)` (`open()` / `set_pose(name, pose)` / `close()`) is the camera
  part on its own, for a loop of your own; `close()` restores the view target and destroys it.

Tested in a `-RenderOffScreen` host (`scripts/tests/capture_poses_regression.py`, 12 of 12 checks):
eight 1920x1080 PNGs from a 1280x688 viewport, three buffers at 1920x1080 framed like the lit shot,
the camera the view target with the HUD hidden and 100 % / 8 run-up frames DURING the run, and view
target, HUD, `r.ScreenPercentage 80`, `r.HighResScreenshotDelay 3` and the camera count back AFTER it
and after an exception half-way.

## Standard Test Loop

**`WorkflowService.run_scenario` / `get_scenario` / `cancel_scenario` are gone**, and with them the
declarative scenario spec: the preflight block, the step list, the assertion steps, the dependency
hashing and the `stale` / `verifiedCurrent` freshness verdicts. Nothing replaces the spec. **You
compose the loop yourself** from the calls below, which means you now own what the scenario engine
used to guarantee for you:

- wait for **real** PIE readiness: `StartPIE` returns after its warmup, but wait for the local
  player controller (or the state your test needs) before driving anything,
- scope log reads to this run yourself (nothing marks where your run began any more),
- declare and actually evaluate at least one assertion — input + wait + screenshot steps verify
  **nothing**; say what you expected, what you read, and in what unit,
- tear PIE down on every path, including failure and abandonment,
- and treat a pass as describing only the build you just ran: nothing hashes your inputs or tells
  you a previous pass went stale. Save and compile first, and re-run after every edit.

There are two shapes, and they are not interchangeable.

### 1. An authored automation test — run / poll / cancel is engine-native

If the check lives in a C++ or Python automation test, Epic's **`AutomationTestToolset`** owns the
async run/poll/cancel shape that `run_scenario` / `get_scenario` / `cancel_scenario` used to provide.
All of it is `call_tool` on the toolset `AutomationTestToolset.AutomationTestToolset` (the bare name
gives `ToolsetIsNotRegistered`); `ListTests` takes `nameFilter`, not `filter`:

| Need | Call |
|---|---|
| Discover the test list — **required once** before `ListTests`/`RunTests`, and it takes seconds | `AutomationTestToolset.DiscoverTests` |
| Find tests by name or tag | `AutomationTestToolset.ListTests` |
| Start a run (async; `RunTestsByFilter` for a large batch) | `AutomationTestToolset.RunTests` |
| Poll it — the `get_scenario` equivalent | `AutomationTestToolset.GetTestStatus` |
| Read per-test results once it finishes | `AutomationTestToolset.GetTestResults` |
| Cancel — the `cancel_scenario` equivalent | `AutomationTestToolset.StopTests` |

Poll `GetTestStatus` in separate tool calls, or in one script with `await asyncio.sleep(...)`
between polls. Never spin or `time.sleep()` on the game thread waiting for a run: the editor does
not tick while your script holds it, so the status can never change.

### 2. An ad-hoc runtime check — hand-compose it

Each old scenario step maps to a call you now make yourself. Note the style column: Epic's toolsets
are `call_tool`; VibeUE services are `unreal.<Service>.<method>()` inside `execute_python`.

| Old scenario step | What to call now |
|---|---|
| `start_pie` / `stop_pie` / `wait_for_pie` | `call_tool` → `EditorAppToolset.StartPIE` / `StopPIE` / `IsPIERunning` (`StartPIE` returns after warmup; then wait for the player controller) |
| click / drag / type on the UI | `SlateInspectorToolset.SlateInspectorToolset.Click` / `Drag` / `Type` — see "Drive a running UI" above |
| `inject_action` / `inject_action_for` / `inject_key` | `call_tool` → `InputToolset.ApplyInput` (a `request` with `entries` + `durationSeconds`; `0` is a one-tick tap). VibeUE keeps only `unreal.InputService.start_injection(...)` / `stop_injection(...)` in `execute_python`, for an **indefinite** hold released later |
| `wait` | a later tool call, or a top-level `await asyncio.sleep(...)` in one `execute_python` script |
| `assert_log` | `call_tool` → `Engine.LogSubsystem.GetLogEntries` (it requires a `pattern`). Read the log before the run and compare, since nothing scopes it to your run now |
| `capture_game` | `call_tool` → `SceneCaptureToolset.SceneCaptureToolset.CaptureGameViewport`, or `await vibeue.capture_game(path)` in a script |
| `console_command` | `call_tool` → `Engine.ConsoleSubsystem.RunConsoleCommand`, or `unreal.PIEActorService.console_command(selector, cmd)` when it must run in one specific PIE world |
| `python_assert` / `python_assert_number` | your own comparison inside Epic's `execute_python`: read the live value, compare it, and print expected *and* actual as the evidence |
| `preflight: {save_dirty_assets, compile_blueprints}` | `unreal.EditorLoadingAndSavingUtils.save_dirty_packages(True, True)`, and `BlueprintToolsets.BlueprintToolset.CompileBlueprint` via `call_tool`, **before** you start PIE |
| `dependencies` freshness hashing | nothing — no tool hashes inputs or reports `stale`. Save, compile, re-run after changes |
| the run report under `Saved/VibeUE` | write your own: `FileSystemToolset.WriteTextFile` / `ReadTextFile` (it mounts `/Saved`), plus `UndoHistoryToolset.GetRecentTransactions` / `GetTransactionDetails` for which assets the run actually touched |

The loop itself:

```
# 1. Start from a clean state: StopPIE ERRORS when nothing runs, so check first
call_tool(toolset_name="EditorToolset.EditorAppToolset", tool_name="IsPIERunning")
call_tool(toolset_name="EditorToolset.EditorAppToolset", tool_name="StopPIE")      # only if it was True

# 2. Save + compile what you are about to test (execute_python), THEN start the session
#    (StartPIE uses the editor's current PIE settings; it returns after its warmup)
call_tool(toolset_name="EditorToolset.EditorAppToolset", tool_name="StartPIE",
          arguments={"options": {"playMode": "PlayMode_InEditorFloating", "warmupSeconds": 2}})

# 3. Wait for the player controller, then drive input / read logs / capture / assert
# 4. Stop when done — on failure too
call_tool(toolset_name="EditorToolset.EditorAppToolset", tool_name="StopPIE")
```

## Net mode from Python — the surviving PIE-settings helpers

`StartPIE` uses the editor's saved PIE settings, so set the net mode BEFORE starting the session.
`EngineSettingsService.get_pie_settings` / `set_pie_settings` survive as Python-only helpers (not MCP tools) and read/write `ULevelEditorPlaySettings` directly and persists the
change, so a dedicated-server PIE gate no longer means quitting the editor to hand-edit
`EditorPerProjectUserSettings.ini` and relaunching:

```python
import unreal

# Read the current PIE multiplayer settings
info = unreal.EngineSettingsService.get_pie_settings()
print(info.net_mode, info.num_clients, info.run_under_one_process)

# Set dedicated-server PIE: 1 client, all windows in one process
ok = unreal.EngineSettingsService.set_pie_settings("Client", 1, True)   # returns True only on verified write
# Verify by readback, never by return value alone
assert unreal.EngineSettingsService.get_pie_settings().net_mode == "Client"
```

- `net_mode` maps `EPlayNetMode`: `"Standalone"` | `"ListenServer"` | `"Client"`. **`"Client"` is
  dedicated-server PIE** — the editor's "Play As Client", where a windowless dedicated server is
  spawned behind the scenes and PIE instance 0 is that server (`"DedicatedServer"` is accepted as an
  alias for `"Client"`).
- `set_pie_settings` refuses an unknown net mode or a `num_clients` outside 1-10 (returns `False`,
  logs a Warning), and returns `False` if any written value fails to read back.
- **These are per-USER config, not project config** — they live in
  `Saved/Config/<Platform>/EditorPerProjectUserSettings.ini` and follow the machine, not the repo.
  Do not expect a teammate or CI to inherit them; set them from the gate itself.

### PIE under another game mode — `start_pie_with_game_mode`

`StartPIE` cannot override the game mode, and the play settings' `AdditionalServerGameOptions`
(`?game=...`) reach only a NEW-PROCESS server. A map whose own mode is single-player (it refuses a
second player in `PreLogin`) therefore cannot be a listen-server session in in-process PIE, unless
the session is started with the editor's own `FRequestPlaySessionParams::GameModeOverride`:

```python
import unreal, vibeue
async with vibeue.pie_session(clients=2, net_mode="ListenServer", game_mode="Coop") as s:
    s["game_mode"]          # the resolved class path
    vibeue.player_ids()     # wait for 2: the client joins a second or two after player 0
```

- `unreal.EngineSettingsService.start_pie_with_game_mode(game_mode)` is the raw call: in-process PIE,
  new windows, the saved net mode and client count (set them first), every PIE world's
  `DefaultGameMode` set to the class before begin play. It returns the resolved class path; the
  session starts on a later tick, like the Play button.
- `game_mode` is a Maps & Modes alias (`GameModeClassAliases`, the table `?game=` reads), a
  Blueprint asset path (`/Game/Modes/BP_Coop`), a generated class path (`...BP_Coop.BP_Coop_C`) or a
  native class (`/Script/Engine.GameModeBase`). Anything else, or a call while PIE runs or is queued,
  raises (a Python exception, the reason in the text) and starts nothing.
- In `pie_session`, `game_mode` replaces StartPIE, so `play_mode` and `warmup_s` do not apply.
- Tested in a game project (2026-12-01): a 2-player listen-server session of a single-player map under
  its co-op mode (log `Game class is '<mode>'`, both players possessed pawns, the client "Welcomed by
  server ... Game: <mode>"); a bad name and a second start while PIE ran were refused.

## Validating widgets in PIE — `WidgetService`

VibeUE keeps two widget-in-PIE helpers on `unreal.WidgetService` (run them via `execute_python`).
They spawn and tear down a live widget instance once PIE is running:

```python
import unreal

# After StartPIE, spawn a widget instance into the running viewport
handle = unreal.WidgetService.spawn_widget_in_pie("/Game/UI/WBP_HUD", 0)

# Tear it down before stopping PIE
unreal.WidgetService.remove_widget_from_pie(handle)
```

**Reading a live widget property is engine-native now.** `WidgetService.get_live_property` was
removed; walk Slate → UMG → properties with `call_tool` instead (full table in "Drive a running UI"):

1. `SlateInspectorToolset.Snapshot(ref)` — the live Slate tree under that ref, to find the widget.
2. `SlateInspectorToolset.GetUMGInfo(ref)` — the UMG `UWidget` behind that Slate ref, plus a live
   handle to it.
3. `ObjectToolset.GetProperties` on that handle — the actual property values (`Text`, `Visibility`,
   whatever you need).

`WidgetService.is_pie_running` / `start_pie` / `stop_pie` are also gone: PIE state and control are
`EditorAppToolset.IsPIERunning` / `StartPIE` / `StopPIE` via `call_tool`, as above.

## Spawning test actors in PIE — `PIEActorService`

**Why this exists:** you cannot spawn an actor into a running PIE world from Python any other way.
`unreal.World` / `unreal.GameplayStatics` expose no spawn (the deferred-spawn entry points are
`BlueprintInternalUseOnly`), `EditorActorSubsystem.spawn_actor_from_class` targets the **editor**
world, and the engine `SceneTools` toolset refuses with "Cannot create actors while PIE is active".
`PIEActorService` resolves the live PIE world by role and spawns a **transient** actor into it — a
blocker, a test dummy, a trigger volume — with no Blueprint and no editor-world contamination. Run it
via `execute_python`.

**Selector grammar** (strict — anything else returns `INVALID_SELECTOR`):

| Selector | Resolves to |
|----------|-------------|
| `"server"` | PIE instance 0 — the standalone world, the listen host, or the dedicated server |
| `"client"` | the single client world (instance ≥ 1); `AMBIGUOUS_WORLD` if >1, `WORLD_NOT_FOUND` if none |
| `"client:N"` | client instance N (N ≥ 1) |
| `"instance:N"` | the exact PIE instance N (N ≥ 0) |

Worlds come from the PIE world contexts only; the editor world and the ~100 stale `/Memory/UEDPIE_*`
shells are never used. No PIE at all → `PIE_NOT_RUNNING`.

**Authority rule:** a spawn into a **client** world is cosmetic and never replicates, so it is refused
with `CLIENT_REQUIRES_OPT_IN` unless you pass `allow_client_local=True`. Spawn on `"server"` for
anything that must exist for every player.

```python
import unreal, json

# Drop a static-mesh actor as a blocker in front of the host, then verify and clean up.
t = unreal.Transform(location=unreal.Vector(500, 0, 100))
res = json.loads(unreal.PIEActorService.spawn_actor(
    "server", "/Script/Engine.StaticMeshActor", t))
assert res["success"], res
handle = res["handle"]          # "<session_serial>:<guid>" — dies with this PIE session
print(res["actor_path"], res["net_mode"], res["is_authority"])

# ... run whatever movement / collision check needs the blocker ...

# Idempotent teardown before StopPIE.
print(unreal.PIEActorService.destroy_all())     # {"success": true, "destroyed": 1, "already_gone": 0}
```

`resolve_world("server")` returns `{success, world_path, net_mode, pie_instance, is_authority,
actor_count}` and is the cheap way to confirm a session's role before spawning. `destroy_actor(handle)`
is idempotent per handle: it destroys the actor and **keeps the record**, so calling it again returns
`success: true, already_gone: true` (never `UNKNOWN_HANDLE`). A consumed handle stays in
`list_spawned()` as `alive: false` until PIE ends — `list_spawned()` is the full spawn ledger for the
session, not just the live actors — and `destroy_all()` counts an already-consumed actor under
`already_gone` rather than `destroyed`.

**Error codes:** `INVALID_SELECTOR`, `PIE_NOT_RUNNING`, `WORLD_NOT_FOUND`, `AMBIGUOUS_WORLD`,
`CLASS_NOT_FOUND`, `NOT_AN_ACTOR_CLASS`, `CLASS_ABSTRACT`, `CLASS_DEPRECATED`, `CLASS_REINSTANCED`,
`INVALID_TRANSFORM`, `INVALID_COLLISION_HANDLING`, `CLIENT_REQUIRES_OPT_IN`, `SPAWN_REJECTED`
(the placement collided under the chosen collision policy), `UNSUPPORTED_CLASS`, `UNKNOWN_HANDLE`,
`STALE_HANDLE`.

**Landscapes are refused** (`UNSUPPORTED_CLASS` for `ALandscape`, `ALandscapeStreamingProxy` and every
other `ALandscapeProxy`): a landscape spawned this way has no landscape GUID, so destroying it never
unregisters it from `ULandscapeSubsystem`, and the subsystem's next tick crashes the editor. The class
check runs after the selector and PIE-world checks, so with no PIE you still get `PIE_NOT_RUNNING`.

> **Gotcha — handles die with the PIE session.** `EndPIE` bumps an internal session serial and clears
> the registry, so a handle kept across a stop/start reports `STALE_HANDLE`. And the same
> Python-globals rule as everywhere else applies with teeth here: **release any global holding a
> spawned actor before `StopPIE`** (`del blocker` / set to `None`, or `vibeue.release_globals`), or
> the editor asserts on PIE teardown ("Object from PIE level still referenced"). The returned JSON is
> a string, so keeping `res`/`handle` is safe — only a live actor reference is the hazard.

## Calling functions with real RPC routing — `PIEActorService.call_function`

**Why Python-called RPCs misroute:** the Python plugin runs every call under
`FEditorScriptExecutionGuard`, which sets `GAllowActorScriptExecutionInEditor = true`, and while that
global is true `AActor::GetFunctionCallspace` answers **Local** for every function. So a `Server_` RPC
called from Python on a PIE client runs on the client and sends no packet, and a `Client_` RPC the
server sends inside a flow Python started runs on the server instead of the owning client.

`call_function` lowers that global for the one call (restored on return), computes the real callspace,
and calls `ProcessEvent`, so every RPC inside the call routes exactly as in a real game.
`console_command` does the same around `GEngine->Exec` for the chosen PIE world (console variables and
engine/world commands; PlayerController exec functions and cheats are not routed there, so call those
with `call_function` on the controller).

**When to use which:**
- **Input injection** (`InputService`, below) when you are testing the player-facing path: the key or
  action, the input binding, and the code that decides to send the RPC.
- **`call_function`** when you need one specific function or RPC with chosen arguments: a server RPC from
  a client, a server-side flow that sends client RPCs (respawn, possession, travel), or a gate fixture.
  It also covers plain non-RPC UFUNCTIONs with typed return values.

**The `callspace` field** says what the routing decided: `"local"` (ran here), `"remote"` (the RPC
was handed to the net driver and nothing ran here, so `return`/`out_params` are empty),
`"local+remote"` (a multicast on the server: ran here and was handed to the driver), or `"absorbed"`
(dropped before the driver: an authority-only call on a client, or, on the SERVER side, an RPC on an
actor with no owning connection). `executed_locally` is the same thing as a bool.

**`"remote"` means handed to the net driver, not delivered.** On a client, an actor without authority
skips the ownership check entirely and gets `"remote"` whenever it replicates. So a `Server_` call on
another player's pawn, or on a placed lever the client does not own, also reports `"remote"`, and the
net driver then DROPS it with a LogNet "No owning connection" warning. With the guard lowered, a
client-side `Server_` call never reports `"local"`. To confirm delivery, run `log LogNetTraffic Log`
first and look for `Sent RPC: ...::Server_X` in the client frame (and the handler's effect on the
server), and watch for "No owning connection".

```python
import unreal, json

# Server RPC from client 1's own pawn: "remote" = handed to the net driver (confirm with LogNetTraffic).
res = json.loads(unreal.PIEActorService.call_function(
    "client:1", "BP_Test_C_0", "Server_BeginInteract", '{"Target": "Lever_0"}'))
assert res["success"] and res["callspace"] == "remote", res

# A normal UFUNCTION with a return value, on a component ("<actor>.<component>").
hp = json.loads(unreal.PIEActorService.call_function("server", "BP_Test_C_0.HealthComp", "GetHealth", "{}"))
print(hp["return"])

# A console variable on the server world.
print(unreal.PIEActorService.console_command("server", "r.VSync 0"))
```

The object is resolved **inside the selected PIE world only**: a full object path (it must belong to
that world), a `spawn_actor` handle, an actor name or editor label, `"<actor>.<component>"`, or
`"<actor>:<subobject>"`. Arguments are a JSON object keyed by parameter name (case-insensitive).
Numbers and bools fill numeric and bool params; strings fill string, name and text params and enums
(by name); object and class params take a PIE-world name or label, or a full object or asset path
(`""`/`"None"` is null; an object from another PIE world or the editor world is refused); anything else
(structs, arrays, soft references) takes its ImportText form, e.g. `"(X=1,Y=2,Z=3)"`. **Object
references nested inside a struct, array or map argument are resolved by the engine's global object
lookup, not confined to the PIE world**, so pass full PIE-world paths there. An object or class path
that points into a map package the editor has not loaded is refused with `MAP_PATH_REFUSED` and is
never loaded (a map loaded as an asset stays resident, and the next `load_level` is fatal unless it is released first; see the vibeue skill pack, "Levels: resident maps and unsaved changes"); other
assets outside the PIE world are found first and loaded only when they are not maps. Integers are
range-checked against the parameter's size (`int8`, `uint16`, `int32`, ...; `uint64` caps at 2^63-1),
numbers given as strings must be whole numbers (`"12abc"` is refused), and enum integers or names must
name a real enumerator (never `_MAX`). JSON arrays and objects and delegate params are rejected. A missing input uses the UFUNCTION's C++ default when one is
declared (BlueprintCallable functions carry it), else `MISSING_ARG`; out-only params need no input and
come back in `out_params`.

Reply: `{success, function, object_path, world_path, net_mode, pie_instance, callspace,
executed_locally, return, out_params}`. **Error codes:** the selector and world codes above, plus
`OBJECT_NOT_FOUND`, `AMBIGUOUS_OBJECT` (two actors share the label), `OBJECT_NOT_IN_WORLD`,
`FUNCTION_NOT_FOUND`, `INVALID_ARGS_JSON`, `UNKNOWN_ARG` (a key that names no parameter),
`MISSING_ARG`, `INVALID_ARG_VALUE`, `UNSUPPORTED_ARG_TYPE`, `MAP_PATH_REFUSED`. `console_command` replies `{success,
command, handled, output, world_path, net_mode, pie_instance}` and fails with `EMPTY_COMMAND` or
`COMMAND_NOT_HANDLED`; `output` is only what the handler wrote to the command's output device, not the
log.

> **Why this exists (ZombieGame, 2026-10-22/23):** a gate respawned a dead client's player through a
> C++ fixture called from Python. The server ran `Possess`, but under the raised guard `ClientRestart`
> and `ClientSetRotation` executed **on the server**, so the owning client never acknowledged its new
> pawn: its movement component stayed `MOVE_None`, it sent no moves, and its copy froze while the
> train rode on. It looked like a product regression for a whole day; the log tell was
> `ClientRestart_Implementation` printed in the server's frame. Scoping the guard to false around the
> flow fixed it, and `call_function` does exactly that for you.

## Driving gameplay input in PIE — `InputService` (issue #550)

Never remap game input assets or send OS keystrokes (SendKeys/AppActivate) to test a mechanic —
inject input directly; no OS window focus needed:

```python
import unreal

# VibeUE keeps two calls, for an INDEFINITE hold you release later (X/Y/Z map onto the
# action's value type, Boolean uses X != 0): hold an Enhanced Input action down ...
print(unreal.InputService.start_injection("/Game/Input/IA_Fire_Secondary"))
# ... and release it, in a LATER call, whenever the test says to:
print(unreal.InputService.stop_injection("/Game/Input/IA_Fire_Secondary"))
```

**Every tap and every bounded press or hold is Epic's now** — `inject_action`, `inject_action_for`
and `inject_key` are gone. Use
`InputToolset.ApplyInput` via `call_tool`, which takes one `request` object holding `entries` plus a
`durationSeconds` (`0` = a tap: down then up; `> 0` = held for that long, then released) and an
optional `world` (from `SceneCaptureToolset.ListWorlds`) to pick the PIE world:

```
call_tool InputToolset.ApplyInput {"request": {"entries": [{"action": {"refPath": "/Game/Input/IA_Block.IA_Block"},
                                               "value": {"x": 1, "y": 0, "z": 0}}], "durationSeconds": 1.5}}
call_tool InputToolset.ApplyInput {"request": {"entries": [{"key": {"keyName": "SpaceBar"},
                                               "value": {"x": 1, "y": 0, "z": 0}}], "durationSeconds": 0}}
```

(The 5.9 previews took `entries` and `durationSeconds` as top-level arguments; the 5.9.0 release
wraps them in `request`.)

A Python call blocks the game thread, so PIE does not tick while it runs: inject in one call and
read the game state in a LATER call, two or more frames on, or in the same call after a top-level
`await asyncio.sleep(...)`, which lets the editor tick. While a hold is active the editor stays
off its background frame rate, so an unfocused editor does not starve the hold. The action calls
take `pie_instance` to pick a PIE world: -1, the default, is the first PIE world with a local player
(the lowest instance number — the listen server's window, or client 1 under a dedicated server), and
replies report the instance actually used. A hold is one hold per action and PIE world whatever the
path spelling; starting a held action again restarts it; `StopPIE` drops every hold, so nothing from an
ended session is released into the editor or reported active in the next one.

All return JSON with `success` and an `error_code` naming the problem (PIE not running,
`NO_LOCAL_PLAYER` / `NO_PLAYER_CONTROLLER` while PIE or a client's join is still starting — retry on
a later call —, unknown key, ...). Epic's `ApplyInput` raises an error instead (with no play session
on UE 5.9.0: "Toolset InputToolset.InputToolset uses instance dispatch but its dispatch target could
not be resolved. The instance does not exist yet, or has been destroyed." — start PIE first; an
entry another `ApplyInput` call on the same player still holds; a zero `value`). It writes straight into the player's input, so
it needs no window focus and UI input mode does not block it; CommonUI actions never see it. Its
reply reports, per entry, `heldTicks`, `handledTicks`, `mappedTo` (what a key is mapped to) and
`bHasHandler`: `handledTicks: 0` with `bHasHandler: false` means nothing in the player's input stack
was bound when the press started. Code that polls key or action state is not counted, so verify from
game state as well, not only from those fields.
The reply has counts, not times, and the call returns after the hold. To measure a response, sample from a tick
callback registered before the call and record separately the request time, the first tick on which
`pc.is_input_key_down(key)` is true and the first tick on which the pawn has moved; never report the request time
as the response. (Blank 5.9 host: a DefaultPawn held `W` and moved on the first observed tick, 16 ms after the
request; a game's own acceleration or animation adds delay that only the displacement shows.)

## Seeing the game — `CaptureGameViewport` (engine-native in 5.9)

`SceneCaptureToolset.CaptureGameViewport` screenshots the Game/PIE viewport **as Slate draws it,
with UMG and any other UI over the viewport**, and returns a real MCP image block you can look at.
In PIE it redraws the window holding the viewport; if that fails you get the scene only, plus a
warning. VibeUE's old `capture_image` is gone — 5.9 does this natively, so there is no VibeUE
screenshot tool any more.

**Multi-player PIE: pick the window with `World`.** Call `SceneCaptureToolset.ListWorlds` to see the
PIE/Game worlds, then pass the one you want as `World`. Leaving `World` unset resolves it
automatically (the editor's current game viewport).

```
call_tool ListWorlds            → the PIE/Game worlds available
call_tool CaptureGameViewport   {"world": {"refPath": "<world from ListWorlds>"}}
call_tool CaptureGameViewport   {"maxResolution": 1600}   # longest edge, aspect preserved
```

`MaxResolution` is capped by the toolset's configured maximum (reported in `Warnings`). A
dedicated-server instance has no viewport, and the call raises a script error if no readable
Game/PIE framebuffer exists. It never scales UP: for a fixed size (1920x1080 from a smaller window),
several camera positions, or buffer views, use `await vibeue.capture_poses(...)` (section above).

**"window is minimized"?** A minimized editor also freezes PIE (world time stays 0). Restore it from
`execute_python` with `unreal.ViewportService.set_editor_window_state("restore")`.

## Full-rate unfocused verification — `PerformanceService` (issue #549)

An unfocused editor throttles to ~3 FPS, wrecking timed PIE runs. Disable throttling for the
session instead of focus-hacking the window:

```python
unreal.PerformanceService.set_background_throttling(False)   # before the run
unreal.PerformanceService.set_background_throttling(True)    # after
```

## Gotchas

- **Python blocks the game thread, so a value only changes across an `await` or a later call.** A loop with `time.sleep()` between reads (rejected by `execute_python` anyway; inside a module it freezes PIE) returns the *same* number every iteration — the world never ticks while your script holds the thread. This makes a working animation look frozen and a stuck one look identical to a healthy one. Yield between samples with top-level `await asyncio.sleep(...)`, or take each sample in a separate call:

  ```python
  # WRONG - three identical readings, proves nothing
  readings = []
  for i in range(3):
      readings.append(ai.get_editor_property("SailAngle")); time.sleep(0.4)

  # CORRECT - the editor ticks during each await, so the samples are real tick time apart
  readings = []
  for i in range(3):
      readings.append(ai.get_editor_property("SailAngle"))
      await asyncio.sleep(0.4)
  readings
  ```
  Convert the difference into the engineering unit you expect and check it: 306° → 709° across ~8 s is 48°/s, which is exactly the 8 RPM that was configured — that is a pass, "the number changed" is not.
- **`await asyncio.sleep(0)` is not one frame.** The engine resumes a script 1-4 times per tick, so a loop
  that calls `add_movement_input` once per `sleep(0)` adds it several times per frame, and the pawn sums
  the calls until its movement consumes them (`APawn::Internal_AddMovementInput`), so a frame gets several
  times the input one call asked for. Step per-frame input with `await next_tick()` (`vibeue` skill, "Once
  per engine tick"), or use `InputToolset.ApplyInput` with a duration.
- **PIE start is asynchronous, but the tool waits.** `StartPIE` is an async tool: awaited (`await call_tool(...)` in a script, or an MCP `call_tool`), it completes after `PostPIEStarted` plus `warmupSeconds`. A raw `unreal.ToolsetRegistry.execute_tool` or `vibeue.exec_tool` returns before that. Even after warmup the pawn may not be possessed yet: wait for `unreal.GameplayStatics.get_player_controller(world, 0)` with `await asyncio.sleep(0.1)` between checks, then confirm possession with `pc.get_controlled_pawn()` (the possessed pawn, or None).
- **An active session is an error.** `StartPIE` errors if a session is already active or queued, and `StopPIE` errors if none is. Check `IsPIERunning` first; stop, wait for `get_game_world()` to return None, then start for a fresh session.
- **A `StartPIE` timeout can leave PIE running.** After 30 s `StartPIE` fails, but when the session already exists the error starts "PIE is still starting" or "PIE started, but the wait ran out": the session keeps loading. Wait for player 0 instead of stopping it or calling `StartPIE` again (`pie_session` does this). "Timed out waiting for PIE to start." says only that no session existed when the wait ran out: check `IsPIERunning` before starting again.
- **`StopPIE` tears down the world** via `RequestEndPlayMap`. Spawned PIE widget instances should be removed with `WidgetService.remove_widget_from_pie(handle)` before stopping.
- **Save before starting.** Dirty asset changes are NOT picked up by PIE unless saved/compiled. Compile (`BlueprintToolsets.BlueprintToolset.CompileBlueprint`) before launching PIE to test Blueprint changes; during PIE the editor refuses widget compiles ("Not supported during PIE").
- **Don't leave PIE running between tasks.** Subsequent edits (recompiles, asset moves, hot reload) can fail or behave oddly while a PIE world is alive. Call `StopPIE` before returning control to the user.
- **Map-load delegates never fire on PIE start.** `FCoreUObjectDelegates::PreLoadMap` / `PostLoadMapWithWorld` (loading screens, post-load hooks, subsystem map handlers) are skipped because the PIE world is *duplicated* from the editor world, not loaded. To exercise them, trigger a real in-game transition once PIE is up: `unreal.GameplayStatics.open_level(pie_world, "MapName")`.
- **Python references holding PIE objects CRASH the editor on PIE end.** Each `execute_python` call gets a fresh script namespace, but anything stored in an imported module (a module-level variable, a cache, a pending `vibeue.wait_for` predicate or result) lives on between calls and is a GC root (`FPyReferenceCollector`). If any still reference a PIE object (pawn, subsystem instance, quest/objective, widget) when PIE tears down, the engine asserts in `PlayLevel.cpp` ("Object from PIE level still referenced") and the editor dies. Before stopping PIE — or as the last statement of any call that inspected PIE objects — release them: set those module attributes to `None` (`mymod.pawn = None`), and run `vibeue.cancel_all_waits()`. Also holds for a `world` pointer cached across an in-game `open <map>` travel: it goes stale and using it raises "WorldContext requested with invalid context object"; re-fetch `get_game_world()` in the same call that uses it.

## When to use PIE

- Verifying a Blueprint event fires (combine with log inspection — see `LogSubsystem`)
- Validating gameplay logic (damage, scoring, state transitions)
- Testing widgets in their real runtime context (combine with `umg-widgets` skill's `spawn_widget_in_pie`)
- Reproducing user-reported runtime bugs

## When NOT to use PIE

- Pure asset/editor validation (use `BlueprintToolset.CompileBlueprint`, `AssetToolset.FindAssets` / `ValidateAssets`, etc.)
- Static introspection (use `BlueprintDslToolset.Read`, `BlueprintToolset.FindNodes` / `GetNodeInfos`, `WidgetStaticAnalysisToolset.DescribeWidget`)
- Anything you can verify without a live world — PIE is slow, save it for genuine runtime checks.

## Additional gotchas

- `StopPIE` then `StartPIE` back to back fails with "A play session is already running" unless the editor ticks between them. Await the `StopPIE` call, then wait (`await asyncio.sleep(0.1)` in a loop) until `get_game_world()` is None before starting again.
- `EditorAssetLibrary.load_asset` returns None while PIE runs, and downstream calls then return 0/None instead of raising (a fake negative). Load assets before `StartPIE`, or find live objects with `ObjectIterator`. VibeUE's asset-writing service calls refuse during PIE ("PIE_ACTIVE: ... Stop PIE first"); put `vibeue.require_no_pie("what")` at the top of your own asset-writing scripts.
- A walking `Character` does not touch its floor: CharacterMovement keeps the capsule 1.9-2.4 cm above it
  (`MIN_FLOOR_DIST` / `MAX_FLOOR_DIST`, CharacterMovementComponent.cpp; a blank 5.9 host rested at 2.15 cm,
  equal to `character_movement.get_editor_property("current_floor").floor_dist`). Judge "walks on X" by
  `movement_mode` (`MOVE_WALKING`), `character_movement.get_movement_base_object()` (X's component) and forward
  progress together, and compare heights with that gap, not with 0.
- Match PIE worlds by their `/Game/<path>/UEDPIE_0_<Map>` (server/host) and `UEDPIE_1_` (client) object paths, not by name — roughly 100 stale `/Memory/UEDPIE_*` shells match by name. `vibeue.pie_worlds()` returns them keyed by role, and `UnrealEditorSubsystem.get_game_world()` gives the local one.
- A two-client run is Standalone by default: both worlds read `ROLE_AUTHORITY`, so confirm `get_editor_property("role")` (or `vibeue.role(actor)`) before claiming a host/client result. Read and set the PIE net mode with `get_pie_settings`/`set_pie_settings` (dedicated server = PlayNetMode 2).
- A Server RPC invoked from Python runs LOCALLY and is silently dropped; never Start/StopFire a client world's weapon from Python (it crashes the editor). Move a client pawn through its server copy; control rotation is client-owned.
- `slomo 0.1` stretches a 2 s timer to 20 s of wall time so a transient state survives between calls; restore `slomo 1` after. PIE time restarts each run.
- Never leave an automation test run queued before starting PIE — it wakes on PIE activity and tears the session down. That includes a run started with `AutomationTestToolset.RunTests`: `StopTests` it (and confirm with `GetTestStatus`) before you drive your own PIE session.
- Don't hand-roll waits with `time.sleep()` or your own post-tick callback. Inside one script, loop on `await asyncio.sleep(0.1)` with a deadline. Across calls, `vibeue.wait_for(pred, timeout_s)` and `vibeue.wait_for_players(n)` poll between calls against a wall-clock deadline (PIE world time restarts each session), and `vibeue.cancel_all_waits()` purges their handles. `with vibeue.gate_session(clients=3, net_mode="ListenServer"):` turns background throttling off, sets the PIE settings and restores both afterwards. See the `vibeue` skill.
- **Look trials: copy volume settings before editing them.** `volume.get_editor_property("settings")` (any
  struct property) returns a view into the actor: setting a field on it changes the editor's PostProcessVolume,
  also during PIE, the change stays after `StopPIE`, and the volume's package is not marked dirty, so nothing
  shows it. Take `s = volume.get_editor_property("settings").copy()`, edit `s`, and give it to the PIE camera or
  the PIE copy of the volume.
- Script globals do NOT persist across `execute_python` calls (each call has a fresh namespace): repeat your imports in every script, keep state that must span calls in a module of your own (it must do nothing at import), and release PIE object references held there before `StopPIE`. Prefer one script with top-level `await` over state spread across calls.

## Reference pages

Open these with the paths below; UE rewrites them to absolute paths when it serves this skill.

- [scripts/pie_test_loop.txt](scripts/pie_test_loop.txt) - runnable sample
