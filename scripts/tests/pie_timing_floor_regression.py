"""Regression check for Skills/pie-testing/SKILL.md: what a PIE check can trust about timing, possession and floors.

Each check records an engine behaviour the skill tells PIE testers to plan around (UE 5.9):

  engine_start_*     StartPIE completes from a core-ticker watcher after PostPIEStarted plus warmupSeconds
                     (EditorAppToolset.cpp:1703-1745, 1811-1835), so even with warmupSeconds=0 the awaited call
                     returns after the play world has ticked; a tick observer registered BEFORE the call sees
                     earlier frames.
  engine_possess_*   PlayerController.get_controlled_pawn() names the pawn the controller possesses.
  engine_floor_*     a walking Character rests 1.9-2.4 cm above its floor (CharacterMovementComponent.cpp:99-100,
                     MIN_FLOOR_DIST / MAX_FLOOR_DIST), measured independently from the capsule and the floor box.
  engine_input_*     InputToolset.ApplyInput holds the key from the next tick of the play world
                     (InputToolset.cpp:49-53); a per-tick observer sees the request, the first key-down and the
                     first displacement as separate times (the reply only counts ticks).
  engine_identity_*  a PIE actor is a copy in the PIE world: its package is not the editor actor's external
                     package.

Run from an execute_python script (top-level await) in a DISPOSABLE editor session (scripts/run_isolated_editor.py),
passing the script's call_tool. Refuses to call new_level() if any map or content package is dirty. It creates one
run-owned folder /Game/VibeUETests/PieTimingFloor_<ms>_<hex> with a World Partition level:

    import sys
    sys.path.insert(0, r"<VibeUE>/scripts/tests")
    import pie_timing_floor_regression as t
    res = await t.run(call_tool)         # res["folder"] names the run folder
    # In a SEPARATE fresh process (e.g. a --commandlet run after the editor exits):
    res = t.cleanup(folder)              # removes only that folder and its external actor/object folders

Returns {"passed": [...], "failed": [...], "not_run": [...], "details": {...}}.
"""

import asyncio
import json
import os
import re
import shutil
import time
import uuid

import unreal

ROOT = "/Game/VibeUETests"
FOLDER_RE = re.compile(r"/Game/VibeUETests/PieTimingFloor_\d+_[0-9a-f]{8}")
LEVEL = "L_PieTiming"
CAPSULE_HALF_HEIGHT = 88.0  # ACharacter's default capsule


def _new_results():
    return {"passed": [], "failed": [], "not_run": [], "details": {}}


def _check(res, name, expected, actual):
    ok = expected == actual
    (res["passed"] if ok else res["failed"]).append(name)
    res["details"][name] = {"expected": expected, "actual": actual}
    return ok


def _refuse_if_dirty(utils=None):
    utils = unreal.EditorLoadingAndSavingUtils if utils is None else utils
    dirty_maps = sorted(p.get_name() for p in utils.get_dirty_map_packages())
    dirty_content = sorted(p.get_name() for p in utils.get_dirty_content_packages())
    if dirty_maps or dirty_content:
        raise RuntimeError(
            "refusing to replace the open level: unsaved maps %s, unsaved content %s"
            % (dirty_maps, dirty_content))


def _ues():
    return unreal.get_editor_subsystem(unreal.UnrealEditorSubsystem)


async def _frames(seconds, step=0.05):
    end = time.perf_counter() + seconds
    while time.perf_counter() < end:
        await asyncio.sleep(step)


async def _call(call_tool, names, **kwargs):
    """call_tool under the first toolset spelling this editor accepts; raises the last error."""
    err = None
    for name in names:
        try:
            return await call_tool(name, **kwargs)
        except Exception as e:  # noqa: BLE001 - try the next spelling, report the last error
            err = e
    raise err


def _pie_spawn(class_path, location, label):
    """Spawn into the PIE world through VibeUE's PIEActorService (Python has no PIE-world spawn)."""
    reply = json.loads(unreal.PIEActorService.spawn_actor(
        "server", class_path, unreal.Transform(location=location), "AlwaysSpawn", False, label))
    if not reply.get("success"):
        raise RuntimeError("PIEActorService.spawn_actor failed: %s" % reply)
    return unreal.find_object(None, reply["actor_path"])


async def run(call_tool):
    res = _new_results()
    if call_tool is None:
        raise RuntimeError("run(call_tool) needs the editor's call_tool (not available in a commandlet)")
    _refuse_if_dirty()
    stamp = "PieTimingFloor_%d_%s" % (int(time.time() * 1000), uuid.uuid4().hex[:8])
    folder = ROOT + "/" + stamp
    disk = os.path.join(unreal.Paths.project_content_dir(), "VibeUETests", stamp)
    if os.path.exists(disk) or unreal.EditorAssetLibrary.does_directory_exist(folder):
        raise RuntimeError("run folder already exists: " + folder)
    res["folder"] = folder
    les = unreal.get_editor_subsystem(unreal.LevelEditorSubsystem)
    eas = unreal.get_editor_subsystem(unreal.EditorActorSubsystem)
    gs = unreal.GameplayStatics
    handle = None
    samples = []
    started = False
    try:
        if not _check(res, "fixture: World Partition level created", True, les.new_level(folder + "/" + LEVEL, True)):
            return res
        await _frames(0.3)
        cube = unreal.EditorAssetLibrary.load_asset("/Engine/BasicShapes/Cube")
        floor = eas.spawn_actor_from_class(unreal.StaticMeshActor, unreal.Vector(0, 0, -50))
        floor.static_mesh_component.set_static_mesh(cube)
        floor.set_actor_scale3d(unreal.Vector(60, 60, 1))     # 6000 x 6000 cm, top face at z = 0
        floor.set_actor_label("VibeUEFloor")
        eas.spawn_actor_from_class(unreal.PlayerStart, unreal.Vector(0, 0, 100))
        _check(res, "fixture: level saved", True, unreal.EditorLoadingAndSavingUtils.save_dirty_packages(True, True))
        floor_pkg = floor.get_package().get_name()
        _check(res, "fixture: editor floor actor lives in its own external package", True,
               floor_pkg.startswith("/Game/__ExternalActors__/"))

        # -- StartPIE with warmupSeconds=0, observed by a tick callback registered BEFORE the call.
        def on_tick(_dt):
            try:
                w = _ues().get_game_world()
                if w is not None:
                    samples.append(gs.get_time_seconds(w))
            except Exception:  # noqa: BLE001 - never raise from a Slate tick
                pass
        handle = unreal.register_slate_post_tick_callback(on_tick)
        await _call(call_tool, ["EditorToolset.EditorAppToolset.StartPIE"],
                    options={"playMode": "PlayMode_InEditorFloating", "warmupSeconds": 0})
        started = True
        world = _ues().get_game_world()
        returned_at = gs.get_time_seconds(world) if world else None
        first = samples[0] if samples else None
        res["details"]["start_timing"] = {"first_observed_s": first, "returned_at_s": returned_at,
                                          "samples_before_return": len(samples)}
        _check(res, "engine_start: the observer registered before StartPIE saw play frames before the call returned",
               True, len(samples) > 0 and returned_at is not None and first < returned_at)
        _check(res, "engine_start: StartPIE (warmupSeconds=0) returns after game time has advanced", True,
               returned_at is not None and returned_at > 0.0)

        pc = None
        for _ in range(100):
            pc = gs.get_player_controller(world, 0)
            if pc is not None and pc.get_controlled_pawn() is not None:
                break
            await asyncio.sleep(0.05)
        if not _check(res, "fixture: player 0 controls a pawn", True,
                      pc is not None and pc.get_controlled_pawn() is not None):
            res["not_run"] += ["engine_input", "engine_possess", "engine_floor", "engine_identity"]
            return res
        default_pawn = pc.get_controlled_pawn()
        res["details"]["default_pawn_class"] = default_pawn.get_class().get_name()

        # -- ApplyInput: request time vs first observed key-down vs first displacement (DefaultPawn binds W).
        key = unreal.Key()
        key.import_text("W")
        trace = []
        t_request = [None]

        def on_input_tick(_dt):
            try:
                if t_request[0] is None:
                    return
                w = _ues().get_game_world()
                p = gs.get_player_controller(w, 0) if w else None
                if p is None or p.get_controlled_pawn() is None:
                    return
                trace.append((time.perf_counter() - t_request[0], bool(p.is_input_key_down(key)),
                              p.get_controlled_pawn().get_actor_location().x))
            except Exception:  # noqa: BLE001 - never raise from a Slate tick
                pass
        h2 = unreal.register_slate_post_tick_callback(on_input_tick)
        x0 = default_pawn.get_actor_location().x
        try:
            t_request[0] = time.perf_counter()
            reply = await _call(call_tool, ["InputToolset.InputToolset.ApplyInput", "InputToolset.ApplyInput"],
                                request={"entries": [{"key": {"keyName": "W"}, "value": {"x": 1, "y": 0, "z": 0}}],
                                         "durationSeconds": 0.5})
        finally:
            unreal.unregister_slate_post_tick_callback(h2)
        first_down = next((t for t, down, _x in trace if down), None)
        first_move = next((t for t, _down, x in trace if abs(x - x0) > 0.1), None)
        res["details"]["input_timing"] = {"first_key_down_s": first_down, "first_move_s": first_move,
                                          "ticks_observed": len(trace), "reply": str(reply)[:600]}
        _check(res, "engine_input: the pawn moved under the held key", True, first_move is not None)
        _check(res, "engine_input: the first observed key-down comes after the request, not at it", True,
               first_down is not None and first_down > 0.0)
        _check(res, "engine_input: displacement is first observed at or after the first key-down", True,
               first_down is not None and first_move is not None and first_move >= first_down)

        # -- Possession and the floor gap of a walking Character.
        char = _pie_spawn("/Script/Engine.Character", [300, 0, 150], "VibeUEWalker")
        pc.possess(char)
        await _frames(1.5)
        _check(res, "engine_possess: get_controlled_pawn() returns the possessed Character", True,
               pc.get_controlled_pawn() == char)
        _check(res, "engine_possess: the previous pawn is no longer the controlled one", True,
               pc.get_controlled_pawn() != default_pawn)
        cmc = char.get_editor_property("character_movement")
        gaps, dists = [], []
        for _ in range(5):
            gaps.append(round(char.get_actor_location().z - CAPSULE_HALF_HEIGHT - 0.0, 3))
            dists.append(round(cmc.get_editor_property("current_floor").get_editor_property("floor_dist"), 3))
            await asyncio.sleep(0.05)
        base = cmc.get_movement_base_object()
        base_label = base.get_owner().get_actor_label() if isinstance(base, unreal.ActorComponent) else None
        res["details"]["floor"] = {"capsule_to_floor_cm": gaps, "current_floor.floor_dist": dists,
                                   "movement_mode": str(cmc.get_editor_property("movement_mode")),
                                   "movement_base": base_label}
        _check(res, "engine_floor: the Character is walking", True,
               "WALKING" in str(cmc.get_editor_property("movement_mode")).upper())
        _check(res, "engine_floor: its movement base is the floor", "VibeUEFloor", base_label)
        _check(res, "engine_floor: capsule bottom rests 1.9-2.4 cm above the floor (measured from geometry)", True,
               all(1.9 - 0.01 <= g <= 2.4 + 0.01 for g in gaps))
        _check(res, "engine_floor: CurrentFloor.FloorDist agrees with the geometry within 0.05 cm", True,
               all(abs(g - d) <= 0.05 for g, d in zip(gaps, dists)))

        # -- PIE actor identity.
        pie_floor = next((a for a in gs.get_all_actors_of_class(world, unreal.StaticMeshActor)
                          if a.get_actor_label() == "VibeUEFloor"), None)
        if _check(res, "fixture: the floor's PIE copy is found by label", True, pie_floor is not None):
            res["details"]["identity"] = {"editor_package": floor_pkg,
                                          "pie_package": pie_floor.get_package().get_name(),
                                          "pie_path": pie_floor.get_path_name()}
            _check(res, "engine_identity: the PIE copy is not the editor actor", True, pie_floor != floor)
            _check(res, "engine_identity: the PIE copy's package is not the editor actor's external package", True,
                   pie_floor.get_package().get_name() != floor_pkg)
            _check(res, "engine_identity: the PIE copy's path names the PIE world (UEDPIE_)", True,
                   "UEDPIE_" in pie_floor.get_path_name())
        else:
            res["not_run"] += ["engine_identity"]
        char = pie_floor = default_pawn = pc = world = None
    except Exception as e:  # noqa: BLE001 - a failed check with the error; the report still goes out
        _check(res, "error: the run raised", None, "%s: %s" % (type(e).__name__, e))
    finally:
        if handle is not None:
            unreal.unregister_slate_post_tick_callback(handle)
        if started:
            try:
                unreal.PIEActorService.destroy_all()
            except Exception:  # noqa: BLE001 - StopPIE removes them anyway
                pass
            try:
                await _call(call_tool, ["EditorToolset.EditorAppToolset.StopPIE"])
            except Exception as e:  # noqa: BLE001 - record, the run's report still goes out
                res["details"]["stop_pie_error"] = str(e)
            for _ in range(100):
                if _ues().get_game_world() is None:
                    break
                await asyncio.sleep(0.05)
    return res


def cleanup(folder):
    """Remove the run folder in a SEPARATE fresh process (PieTimingFloor_<ms>_<hex> only), with its
    __ExternalActors__ / __ExternalObjects__ mirrors."""
    res = _new_results()
    if not FOLDER_RE.fullmatch(folder):
        raise ValueError("refusing to clean " + folder)
    level_pkg = unreal.find_package(folder + "/" + LEVEL)
    if level_pkg is not None:
        raise RuntimeError(
            "refusing to clean %s in the process holding %s open; run cleanup(folder) in a separate process"
            % (folder, level_pkg.get_name()))
    stamp = folder.rsplit("/", 1)[-1]
    content = unreal.Paths.project_content_dir()
    for sub in ("", "__ExternalActors__", "__ExternalObjects__"):
        disk = os.path.join(content, sub, "VibeUETests", stamp) if sub else os.path.join(content, "VibeUETests", stamp)
        if os.path.isdir(disk):
            shutil.rmtree(disk, ignore_errors=True)
        _check(res, "removed " + (sub or "run folder"), False, os.path.exists(disk))
    return res
