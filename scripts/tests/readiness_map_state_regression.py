"""Regression checks for the readiness signal's map-state fields. Needs a live UE 5.9 editor with VibeUE.

The readiness signal (Saved/VibeUE/Signals/editor-<pid>-true.json) first appears at the end of
FModule::RegisterToolsets, which runs at PostEngineInit, BEFORE the editor loads its startup map
(FUnrealEdMisc::OnInit). For those first seconds `currentMap` names the editor's throwaway start-up world
(/Temp/Untitled_N), and an agent cannot tell that from a level the editor really sits on. The fields
`currentMapIsTemp`, `mapOpenedSinceStart` and `editorInitialized` answer it; every publish also logs them, so
this test can read the start-up sequence from the editor's own log (-abslog, which run_isolated_editor passes).

Run each mode in its own PRIVATE editor (scripts/run_isolated_editor.py), in this order:

    prepare  --args mode=prepare root=/Game/VibeUETests/ReadyMap_<stamp>   saves the fixture level
    startup  --map <root>/L_ReadyFixture --args mode=startup expect=map:<root>/L_ReadyFixture
    startup  --args mode=startup expect=default                   the project's startup map (a template here)
    startup  --extra=-ini:EditorPerProjectUserSettings:[/Script/UnrealEd.EditorLoadingSavingSettings]:\
LoadLevelAtStartup=None --args mode=startup expect=none            no startup map at all
    open     --args mode=open root=<root>                          opens the saved level, a template, a new level
    cleanup  --args mode=cleanup root=<root>

A late load (VibeUE's module first loaded after start-up) needs an editor that starts WITHOUT VibeUE, so it
cannot use run_isolated_editor. Set the module's "LoadingPhase" to "None" in a test copy of VibeUE.uplugin and
launch the editor directly with a Python script that calls start_late_load(<report.json>):

    UnrealEditor.exe <Host>.uproject -ExecCmds="py <script>" -abslog=<log> -unattended -nullrhi ...

(`Module Reload VibeUE` is no substitute: UE 5.9 refuses to recreate VibeUE's classes outside hot reload and
Live Coding and stops the editor with a fatal error.)

    import sys
    sys.path.insert(0, r"<VibeUE>/scripts/tests")
    import readiness_map_state_regression as t
    res = await t.run(vibeue.run_args())          # {"passed", "failed", "not_run", "details"}

Checks named engine_* record what the engine and the existing `currentMap` field already show; they pass
with or without the map-state fields.
"""

import asyncio
import json
import os
import re

import unreal

TEMPLATE = "/Engine/Maps/Templates/Template_Default"
# World-partitioned template: its actors are saved as their own (external) packages.
PARTITIONED_TEMPLATE = "/Engine/Maps/Templates/OpenWorld"
FIXTURE_NAME = "L_ReadyFixture"
SAVED_NEW_NAME = "L_SavedNew"
FAILED_SAVE_NAME = "L_SaveFail"
ROOT_RE = re.compile(r"/Game/VibeUETests/ReadyMap_[A-Za-z0-9_]+")
FLAGS = ("currentMapIsTemp", "mapOpenedSinceStart", "editorInitialized")
PUBLISH_RE = re.compile(
    r"^\[[^\]]*\]\[\s*(\d+)\]LogVibeUESignal: Display: VibeUE: readiness signal published: .*?"
    r"(?: currentMap=(\S*) currentMapIsTemp=(true|false) mapOpenedSinceStart=(true|false)"
    r" editorInitialized=(true|false))?$")
STARTUP_DONE_RE = re.compile(r"^\[[^\]]*\]\[\s*\d+\]LogUnrealEdMisc: Total Editor Startup Time")
LATE_LOAD_TICKS = 3


def _check(results, name, expected, actual):
    ok = expected == actual
    (results["passed"] if ok else results["failed"]).append(name)
    results["details"][name] = {"expected": expected, "actual": actual}
    return ok


def _signal_path():
    saved = unreal.Paths.convert_relative_path_to_full(unreal.Paths.project_saved_dir())
    return os.path.join(saved, "VibeUE", "Signals", "editor-{}-true.json".format(os.getpid()))


def _signal():
    with open(_signal_path(), "r", encoding="utf-8") as handle:
        return json.load(handle)


def _flags(signal):
    """The three map-state fields; a missing one reads as None (never as False)."""
    return {key: signal.get(key) for key in FLAGS}


def _log_path():
    """This editor's log file: -abslog when given (run_isolated_editor passes it), else the project log."""
    m = re.search(r'-abslog=(?:"([^"]+)"|(\S+))', unreal.SystemLibrary.get_command_line(), re.IGNORECASE)
    if m:
        return m.group(1) or m.group(2)
    logs = unreal.Paths.convert_relative_path_to_full(unreal.Paths.project_log_dir())
    return os.path.join(logs, "{}.log".format(unreal.SystemLibrary.get_game_name()))


def parse_publishes(lines):
    """Pure: the readiness publishes in log lines, in order, with the line index of the startup-finished line.

    Returns (publishes, startup_done_index). Each publish is {"index", "frame", "currentMap", <FLAGS>}; the
    map and flags are None when the line carries no state (a build without the map-state fields).
    """
    publishes, done = [], None
    for index, line in enumerate(lines):
        line = line.rstrip("\r\n")
        if done is None and STARTUP_DONE_RE.match(line):
            done = index
        m = PUBLISH_RE.match(line)
        if not m:
            continue
        entry = {"index": index, "frame": int(m.group(1)), "currentMap": m.group(2)}
        for key, value in zip(FLAGS, m.group(3, 4, 5)):
            entry[key] = None if value is None else value == "true"
        publishes.append(entry)
    return publishes, done


async def _settle(frames=3):
    for _ in range(frames):
        await asyncio.sleep(0.05)


def _read_log():
    with open(_log_path(), "r", encoding="utf-8", errors="replace") as handle:
        return handle.readlines()


def _editor_map():
    world = unreal.EditorLevelLibrary.get_editor_world()
    return world.get_outermost().get_name() if world else ""


def _fixture(root):
    if not ROOT_RE.fullmatch(root or ""):
        raise ValueError("root must match {}, got {!r}".format(ROOT_RE.pattern, root))
    return "{}/{}".format(root, FIXTURE_NAME)


def _content_file(package):
    content = unreal.Paths.convert_relative_path_to_full(unreal.Paths.project_content_dir())
    return os.path.join(content, package[len("/Game/"):] + ".umap")


def _unsaved_real_maps():
    """Dirty map packages outside /Temp/: replacing the open level would discard them."""
    dirty = unreal.EditorLoadingAndSavingUtils.get_dirty_map_packages()
    return sorted(p.get_name() for p in dirty if p and not p.get_name().startswith("/Temp/"))


def _common(results, signal):
    _check(results, "signal_map_state_fields_are_bools", True,
           all(isinstance(signal.get(key), bool) for key in FLAGS))
    _check(results, "signal_currentMapIsTemp_matches_currentMap",
           (signal.get("currentMap") or "").startswith("/Temp/"), signal.get("currentMapIsTemp"))


async def check_startup(results, expect):
    """Start-up sequence from the log, plus the signal as the script finds it (after start-up)."""
    lines = _read_log()
    publishes, done = parse_publishes(lines)
    signal = _signal()
    results["details"]["publishes"] = publishes
    results["details"]["signal"] = signal
    if not publishes or done is None:
        _check(results, "engine_log_has_publish_and_startup_done", True, False)
        results["not_run"] += ["engine_signal_published_before_startup_done", "first_publish_state",
                               "editor_initialized_publish_in_startup_frame"]
    else:
        first = publishes[0]
        _check(results, "engine_signal_published_before_startup_done", True, first["index"] < done)
        _check(results, "first_publish_state",
               {"currentMapIsTemp": True, "mapOpenedSinceStart": False, "editorInitialized": False,
                "currentMap_under_temp": True},
               dict(_flags(first), currentMap_under_temp=(first["currentMap"] or "").startswith("/Temp/")))
        # OnEditorInitialized is broadcast at the end of FUnrealEdMisc::OnInit, before the first engine tick
        # (frame 0); the MCP start-up grace republish comes from a ticker, so it cannot stand in for it.
        late = [p for p in publishes if p["index"] > done and p["frame"] == first["frame"]]
        _check(results, "editor_initialized_publish_in_startup_frame", True,
               bool(late) and late[0]["editorInitialized"] is True)
    _common(results, signal)
    _check(results, "signal_editorInitialized_after_startup", True, signal.get("editorInitialized"))
    current = signal.get("currentMap") or ""
    if expect.startswith("map:"):
        wanted = expect[len("map:"):]
        _check(results, "engine_currentMap_is_requested_map", wanted, current)
        _check(results, "startup_map_flags", {"currentMapIsTemp": False, "mapOpenedSinceStart": True},
               {k: signal.get(k) for k in ("currentMapIsTemp", "mapOpenedSinceStart")})
        # The startup map opens inside FUnrealEdMisc::OnInit, before OnEditorInitialized: a watcher can see
        # the real map while editorInitialized is still false.
        _check(results, "map_published_before_editor_initialized", True,
               any(p["currentMap"] == wanted and p["mapOpenedSinceStart"] is True
                   and p["editorInitialized"] is False for p in publishes))
    elif expect == "none":
        _check(results, "engine_currentMap_under_temp", True, current.startswith("/Temp/"))
        # Fixture: the -ini override took effect, i.e. the editor ran no MAP LOAD before start-up finished.
        _check(results, "fixture_no_map_load_at_startup", 0,
               sum(1 for line in (lines if done is None else lines[:done]) if "]Cmd: MAP LOAD " in line))
        _check(results, "no_startup_map_flags", {"currentMapIsTemp": True, "mapOpenedSinceStart": False},
               {k: signal.get(k) for k in ("currentMapIsTemp", "mapOpenedSinceStart")})
        # No map was ever opened here, so a new level must leave mapOpenedSinceStart false.
        await check_new_level(results, current, {"currentMapIsTemp": True, "mapOpenedSinceStart": False,
                                                 "editorInitialized": True})
    elif expect == "default":
        # A blank project's EditorStartupMap is the engine's OpenWorld template, opened as a template: a
        # deliberately opened map that is still a /Temp/ package.
        _check(results, "engine_currentMap_under_temp", True, current.startswith("/Temp/"))
        _check(results, "template_startup_flags", {"currentMapIsTemp": True, "mapOpenedSinceStart": True},
               {k: signal.get(k) for k in ("currentMapIsTemp", "mapOpenedSinceStart")})
    else:
        raise ValueError("expect must be map:<package>, none or default, got {!r}".format(expect))


async def check_open(results, root):
    """Open the saved fixture level, then a template, reading the signal after each."""
    fixture = _fixture(root)
    blockers = _unsaved_real_maps()
    if blockers:
        raise RuntimeError("refusing to change the level: unsaved maps {}".format(blockers))
    les = unreal.get_editor_subsystem(unreal.LevelEditorSubsystem)
    _check(results, "fixture_saved_level_on_disk", True, os.path.isfile(_content_file(fixture)))
    _check(results, "fixture_load_level_ok", True, bool(les.load_level(fixture)))
    await _settle()
    signal = _signal()
    results["details"]["after_load_level"] = signal
    _check(results, "engine_currentMap_after_load_level", fixture, signal.get("currentMap"))
    _check(results, "load_level_flags", {"currentMapIsTemp": False, "mapOpenedSinceStart": True,
                                         "editorInitialized": True}, _flags(signal))
    _common(results, signal)

    world = unreal.EditorLoadingAndSavingUtils.new_map_from_template(TEMPLATE, False)
    await _settle()
    package = world.get_outermost().get_name() if world else ""
    signal = _signal()
    results["details"]["after_template"] = signal
    _check(results, "engine_template_world_under_temp", True, package.startswith("/Temp/"))
    _check(results, "engine_currentMap_after_template", package, signal.get("currentMap"))
    _check(results, "template_flags", {"currentMapIsTemp": True, "mapOpenedSinceStart": True,
                                       "editorInitialized": True}, _flags(signal))

    # File > New Level (UEditorEngine::NewMap) broadcasts MapChange(NewMap) but not OnMapOpened.
    previous = signal.get("currentMap")
    blank = await check_new_level(results, previous, {"currentMapIsTemp": True, "mapOpenedSinceStart": True,
                                                      "editorInitialized": True})

    # Saving the new /Temp/ world renames its package in place (PostSaveWorldWithContext, no OnMapOpened).
    saved_new = "{}/{}".format(root, SAVED_NEW_NAME)
    saved_new_file = _content_file(saved_new)
    if os.path.exists(saved_new_file):
        raise RuntimeError("saved-new fixture already exists: {}".format(saved_new))
    save_ok = bool(blank) and bool(unreal.EditorLoadingAndSavingUtils.save_map(blank, saved_new))
    await _settle()
    saved_editor_map = _editor_map()
    signal = _signal()
    results["details"]["after_save_new_level"] = {"editor_map": saved_editor_map, "signal": signal}
    _check(results, "fixture_save_new_level_ok", True, save_ok)
    _check(results, "fixture_saved_new_level_on_disk", True, os.path.isfile(saved_new_file))
    _check(results, "saved_new_level_currentMap", saved_editor_map, signal.get("currentMap"))
    _check(results, "saved_new_level_is_saved", saved_new, signal.get("currentMap"))
    _check(results, "saved_new_level_flags", {"currentMapIsTemp": False, "mapOpenedSinceStart": True,
                                              "editorInitialized": True}, _flags(signal))

    # Re-saving the same package identity must not republish.
    before_publishes, _ = parse_publishes(_read_log())
    resave_ok = bool(blank) and bool(unreal.EditorLoadingAndSavingUtils.save_map(blank, saved_new))
    await _settle()
    after_publishes, _ = parse_publishes(_read_log())
    results["details"]["after_resave_same_level"] = {
        "before_count": len(before_publishes), "after_count": len(after_publishes), "resave_ok": resave_ok}
    _check(results, "fixture_resave_same_level_ok", True, resave_ok)
    _check(results, "same_map_save_does_not_republish", len(before_publishes), len(after_publishes))

    await check_failed_save(results, root)


def _external_actors_dir(package):
    """Folder that holds a /Game/ level's actor packages (Content/__ExternalActors__/<level path>)."""
    content = unreal.Paths.convert_relative_path_to_full(unreal.Paths.project_content_dir())
    return os.path.join(content, "__ExternalActors__", package[len("/Game/"):])


async def check_failed_save(results, root):
    """A save that fails after the world package was written is rolled back: the signal follows the rollback.

    FileHelpers.cpp SaveWorld renames a /Temp/ world to its new package and saves it (the world package's
    PostSaveWorldWithContext reports success), then saves the level's external packages; when that step fails
    it renames package and world back to their /Temp/ names and broadcasts nothing more. Fixture: a
    world-partitioned template level and a plain FILE where the save must create the new level's
    __ExternalActors__ folder, so only the external-package step fails.
    """
    blockers = _unsaved_real_maps()
    if blockers:
        raise RuntimeError("refusing to change the level: unsaved maps {}".format(blockers))
    target = "{}/{}".format(root, FAILED_SAVE_NAME)
    blocker = _external_actors_dir(target)
    if os.path.exists(blocker) or os.path.exists(_content_file(target)):
        raise RuntimeError("failed-save fixture already exists: {}".format(target))
    world = unreal.EditorLoadingAndSavingUtils.new_map_from_template(PARTITIONED_TEMPLATE, False)
    await _settle()
    package = world.get_outermost().get_name() if world else ""
    _check(results, "fixture_partitioned_template_under_temp", True, package.startswith("/Temp/"))
    _check(results, "fixture_partitioned_template_signal", package, _signal().get("currentMap"))
    # Every external package the save attempts fails after ~5 s of move retries: keep one ordinary actor package
    # (plus WorldDataLayers: destroying it asserts in DataLayerManager.cpp CanResolveDataLayers()).
    eas = unreal.get_editor_subsystem(unreal.EditorActorSubsystem)
    external = sorted((a for a in eas.get_all_level_actors() if world and a.get_package() != world.get_outermost()
                       and not isinstance(a, unreal.WorldDataLayers)), key=lambda a: a.get_path_name())
    if len(external) > 1:
        eas.destroy_actors(external[1:])
    await _settle()
    kept = [a for a in eas.get_all_level_actors() if world and a.get_package() != world.get_outermost()
            and not isinstance(a, unreal.WorldDataLayers)]
    results["details"]["failed_save_external_actors"] = {"before": len(external), "kept": len(kept)}
    _check(results, "fixture_one_external_actor", 1, len(kept))
    os.makedirs(os.path.dirname(blocker), exist_ok=True)
    with open(blocker, "w", encoding="utf-8") as handle:
        handle.write("test fixture: blocks the external-actor folder\n")
    save_ok = bool(world) and bool(unreal.EditorLoadingAndSavingUtils.save_map(world, target))
    await _settle()
    editor_map = _editor_map()
    signal = _signal()
    results["details"]["after_failed_save"] = {"editor_map": editor_map, "package_before": package,
                                               "save_ok": save_ok, "signal": signal}
    _check(results, "fixture_failed_save_returned_false", False, save_ok)
    # The world package itself was written (so its PostSaveWorldWithContext reported success) ...
    _check(results, "engine_failed_save_wrote_world_package", True, os.path.isfile(_content_file(target)))
    # ... and SaveWorld then renamed the package back to the /Temp/ name it had before the save.
    _check(results, "engine_failed_save_rolled_back", package, editor_map)
    _check(results, "failed_save_signal_matches_editor_world", editor_map, signal.get("currentMap"))
    _check(results, "failed_save_flags", {"currentMapIsTemp": True, "mapOpenedSinceStart": True,
                                          "editorInitialized": True}, _flags(signal))


async def check_new_level(results, previous, expected_flags):
    """New blank level: the signal follows it, mapOpenedSinceStart unchanged (NewMap opens no map)."""
    blockers = _unsaved_real_maps()
    if blockers:
        raise RuntimeError("refusing to change the level: unsaved maps {}".format(blockers))
    blank = unreal.EditorLoadingAndSavingUtils.new_blank_map(False)
    await _settle()
    package = blank.get_outermost().get_name() if blank else ""
    signal = _signal()
    results["details"]["after_new_blank_map"] = {"editor_map": package, "previous": previous, "signal": signal}
    _check(results, "engine_new_blank_map_under_temp", True, package.startswith("/Temp/"))
    _check(results, "fixture_new_level_differs_from_previous_signal", True, bool(package) and package != previous)
    _check(results, "new_level_currentMap", package, signal.get("currentMap"))
    _check(results, "new_level_flags", expected_flags, _flags(signal))
    return blank


async def prepare(results, root):
    fixture = _fixture(root)
    if os.path.exists(os.path.dirname(_content_file(fixture))):
        raise RuntimeError("fixture folder already exists: {}".format(root))
    les = unreal.get_editor_subsystem(unreal.LevelEditorSubsystem)
    _check(results, "fixture_new_level_ok", True, bool(les.new_level(fixture)))
    await _settle()
    editor_map = _editor_map()
    signal = _signal()
    results["details"]["after_prepare"] = {"editor_map": editor_map, "signal": signal}
    _check(results, "fixture_editor_on_saved_level", fixture, editor_map)
    _check(results, "fixture_saved_level_on_disk", True, os.path.isfile(_content_file(fixture)))
    _check(results, "prepare_signal_matches_editor_world", editor_map, signal.get("currentMap"))
    _check(results, "prepare_signal_currentMapIsTemp", False, signal.get("currentMapIsTemp"))
    _check(results, "prepare_signal_editorInitialized", True, signal.get("editorInitialized"))


async def cleanup(results, root):
    fixture = _fixture(root)
    saved_new = "{}/{}".format(root, SAVED_NEW_NAME)
    unreal.EditorLoadingAndSavingUtils.new_blank_map(False)
    await _settle()
    failed = "{}/{}".format(root, FAILED_SAVE_NAME)
    packages = [p for p in (unreal.find_package(fixture), unreal.find_package(saved_new),
                            unreal.find_package(failed)) if p]
    if packages:
        unreal.EditorLoadingAndSavingUtils.unload_packages(packages)
    folder = os.path.dirname(_content_file(fixture))
    allowed = {FIXTURE_NAME + ".umap", SAVED_NEW_NAME + ".umap", FAILED_SAVE_NAME + ".umap"}
    left = []
    if os.path.isdir(folder):
        for name in os.listdir(folder):
            path = os.path.join(folder, name)
            # The failed save may also have written the new level's HLOD layer assets (L_SaveFail_HLODLayer_*).
            ok_name = name in allowed or (name.startswith(FAILED_SAVE_NAME + "_") and name.endswith(".uasset"))
            if ok_name and os.path.isfile(path) and not os.path.islink(path):
                os.remove(path)
            else:
                left.append(name)
        if not left:
            os.rmdir(folder)
    # The failed-save fixture's blocker file, plus anything the save wrote under this run's own
    # __ExternalActors__ / __ExternalObjects__ folders (both named after the run root).
    content = unreal.Paths.convert_relative_path_to_full(unreal.Paths.project_content_dir())
    run_rel = root[len("/Game/"):]
    mirrors = [os.path.join(content, top, run_rel) for top in ("__ExternalActors__", "__ExternalObjects__")]
    for mirror in mirrors:
        if not os.path.isdir(mirror):
            continue
        for base, dirs, files in os.walk(mirror, topdown=False, followlinks=False):
            for name in files:
                path = os.path.join(base, name)
                if os.path.islink(path):
                    left.append(os.path.relpath(path, content))
                else:
                    os.remove(path)
            for name in dirs:
                path = os.path.join(base, name)
                if not os.path.islink(path) and not os.listdir(path):
                    os.rmdir(path)
        if not os.listdir(mirror):
            os.rmdir(mirror)
        # Remove now-empty parents up to (not including) the __External*__ root.
        parent = os.path.dirname(mirror)
        while os.path.basename(os.path.dirname(parent)) != "Content" and os.path.isdir(parent) \
                and not os.listdir(parent):
            os.rmdir(parent)
            parent = os.path.dirname(parent)
    _check(results, "cleanup", {"left": [], "folder_gone": True, "mirrors_gone": True},
           {"left": left, "folder_gone": not os.path.exists(folder),
            "mirrors_gone": not any(os.path.exists(m) for m in mirrors)})


def start_late_load(report_path, ticks=LATE_LOAD_TICKS):
    """Late load: load VibeUE's module after `ticks` Slate ticks, then check the signal it publishes.

    Needs an editor started without VibeUE (see the module docstring). A late load misses
    FEditorDelegates::OnEditorInitialized, which the editor broadcasts once per process before its first tick.
    The report is written to report_path; the editor then quits.
    """
    results = {"passed": [], "failed": [], "not_run": [], "details": {"mode": "late_load", "ticks": ticks}}
    state = {"ticks": 0, "handle": None}

    def finish(error=None):
        if error:
            results["details"]["error"] = error
            results["failed"].append("late_load_run_error")
        with open(report_path, "w", encoding="utf-8") as handle:
            json.dump(results, handle, indent=1)
        unreal.unregister_slate_post_tick_callback(state["handle"])
        unreal.SystemLibrary.quit_editor()

    def tick(_delta):
        state["ticks"] += 1
        if state["ticks"] != ticks:
            return
        try:
            # Fixture: the load happens after the engine's first frame (the editor's start-up is over).
            results["details"]["frame_at_load"] = unreal.SystemLibrary.get_frame_count()
            _check(results, "fixture_load_after_first_frame", True, results["details"]["frame_at_load"] > 0)
            # Fixture: VibeUE is not loaded yet, so no signal exists and the editor already sits on its map.
            _check(results, "fixture_no_signal_before_load", False, os.path.exists(_signal_path()))
            editor_map = _editor_map()
            results["details"]["editor_map"] = editor_map
            _check(results, "fixture_editor_has_map_before_load", True, bool(editor_map))
            unreal.SystemLibrary.execute_console_command(None, "Module Load VibeUE")
            signal = _signal()
            results["details"]["signal"] = signal
            _check(results, "engine_currentMap_after_late_load", editor_map, signal.get("currentMap"))
            _common(results, signal)
            _check(results, "late_load_editor_initialized", True, signal.get("editorInitialized"))
            # mapOpenedSinceStart counts since VibeUE loaded: the startup map opened before that.
            _check(results, "late_load_map_opened_since_load", False, signal.get("mapOpenedSinceStart"))
        except Exception as error:  # report it; the editor must still quit
            finish("{}: {}".format(type(error).__name__, error))
            return
        finish()

    state["handle"] = unreal.register_slate_post_tick_callback(tick)


async def run(args):
    results = {"passed": [], "failed": [], "not_run": [], "details": {"mode": args.get("mode")}}
    mode = args.get("mode")
    if mode == "startup":
        await check_startup(results, args.get("expect", ""))
    elif mode == "open":
        await check_open(results, args.get("root", ""))
    elif mode == "prepare":
        await prepare(results, args.get("root", ""))
    elif mode == "cleanup":
        await cleanup(results, args.get("root", ""))
    else:
        raise ValueError("mode must be startup, open, prepare or cleanup, got {!r}".format(mode))
    return results
