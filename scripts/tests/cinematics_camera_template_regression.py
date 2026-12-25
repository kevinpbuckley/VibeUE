"""Regression check for Skills/cinematics/SKILL.md: reading a spawnable CineCameraActor's camera component.

On the sequence-owned template of a spawnable CineCameraActor (binding.get_object_template()),
get_cine_camera_component() can return None, while get_editor_property("camera_component") returns the
CineCameraComponent. On a live actor (a level actor, the actor create_camera returns, the actor Sequencer spawns
when a frame is scrubbed) both work. The skill tells readers to use the property on a template. These checks run
that recipe on every kind of template and on live actors, in the editor that made them and in a fresh commandlet
that loads the saved sequence. They are the test's own copies of the calls, so they pass on a skill without the
note too: the probe output recorded under details ("cine_getter_on_template") is the observation the note rests on.
The test does not fail if the getter stops returning None (an engine fix would then fail it for no real reason);
instead, details["ue59_getter_characterisation"] and res["warnings"] (plus unreal.log_warning) flag any drift from
the UE 5.9 None behaviour as a separate characterisation warning.

Run from execute_python scripts (top-level await) in a DISPOSABLE editor session (scripts/run_isolated_editor.py,
--rhi null is enough), in three steps; it creates one run-owned folder /Game/VibeUETests/CineCameraTemplate_<ms>_<hex>:

    import sys
    sys.path.insert(0, r"<VibeUE>/scripts/tests")
    import cinematics_camera_template_regression as t
    res = await t.run()                 # editor: build, check, save; res["folder"] names the run folder
    res = t.verify_saved(folder)        # --commandlet run: loads the saved sequence in a fresh process
    res = t.cleanup(folder)             # removes only the run folder

Each returns {"passed": [...], "failed": [...], "not_run": [...], "warnings": [...], "details": {...}}.
"""

import asyncio
import os
import re
import shutil
import time
import uuid

import unreal

ROOT = "/Game/VibeUETests"
FOLDER_RE = re.compile(r"/Game/VibeUETests/CineCameraTemplate_\d+_[0-9a-f]{8}")
SEQ_NAME = "LS_CineCameraTemplate"


def _new_results():
    return {"passed": [], "failed": [], "not_run": [], "warnings": [], "details": {}}


def _check(res, name, expected, actual):
    ok = expected == actual
    (res["passed"] if ok else res["failed"]).append(name)
    res["details"][name] = {"expected": expected, "actual": actual}
    return ok


def _path(obj):
    return None if obj is None else obj.get_path_name()


def _read_component(actor):
    """The recipe the skill documents for a template: the reflected property."""
    try:
        return actor.get_editor_property("camera_component")
    except Exception as exc:  # noqa: BLE001 - recorded as a failed check by the caller
        return repr(exc)


def _check_actor(res, label, actor, want_getter):
    comp = _read_component(actor)
    ok = isinstance(comp, unreal.CineCameraComponent)
    _check(res, label + ": camera_component property is a CineCameraComponent", True, ok)
    if not ok:
        return
    _check(res, label + ": the component belongs to this actor", _path(actor), _path(comp.get_outer()))
    if want_getter:
        getter = actor.get_cine_camera_component()
        _check(res, label + ": get_cine_camera_component() is the same component", _path(comp), _path(getter))
    else:
        getter = actor.get_cine_camera_component()
        getter_path = _path(getter)
        comp_path = _path(comp)
        res["details"].setdefault("cine_getter_on_template", {})[label] = getter_path
        res["details"].setdefault("ue59_getter_characterisation", {})[label] = {
            "getter_path": getter_path,
            "camera_component_path": comp_path,
            "matches_ue59_none": getter is None,
        }
        if getter is not None:
            msg = (
                "UE 5.9 characterisation drift on %s: get_cine_camera_component() returned %s "
                "(expected None on UE 5.9; camera_component=%s)" % (label, getter_path, comp_path)
            )
            res["warnings"].append(msg)
            unreal.log_warning(msg)


async def _settle(frames=10):
    for _ in range(frames):
        await asyncio.sleep(0.1)


async def run():
    res = _new_results()
    stamp = "CineCameraTemplate_%d_%s" % (int(time.time() * 1000), uuid.uuid4().hex[:8])
    folder = ROOT + "/" + stamp
    disk = os.path.join(unreal.Paths.project_content_dir(), "VibeUETests", stamp)
    if os.path.exists(disk) or unreal.EditorAssetLibrary.does_directory_exist(folder):
        raise RuntimeError("run folder already exists: " + folder)
    res["folder"] = folder
    lse = unreal.get_editor_subsystem(unreal.LevelSequenceEditorSubsystem)
    lib = unreal.LevelSequenceEditorBlueprintLibrary
    eas = unreal.get_editor_subsystem(unreal.EditorActorSubsystem)
    seq = unreal.AssetToolsHelpers.get_asset_tools().create_asset(
        SEQ_NAME, folder, unreal.LevelSequence, unreal.LevelSequenceFactoryNew())
    level_actor = None
    try:
        seq.set_display_rate(unreal.FrameRate(30, 1))
        seq.set_playback_start(0)
        seq.set_playback_end(60)
        lse.open_level_sequence_async(seq)
        await _settle()

        # Templates: a spawnable made from the class, one made by create_camera, one made from an instance.
        from_class = lse.add_spawnable_from_class(seq, unreal.CineCameraActor)
        made, made_actor = lse.create_camera(True)
        level_actor = eas.spawn_actor_from_class(unreal.CineCameraActor, unreal.Vector(0, 0, 0))
        from_instance = lse.add_spawnable_from_instance(seq, level_actor)
        if not _check(res, "fixture: three valid spawnable bindings", [True, True, True],
                      [from_class.is_valid(), made.is_valid(), from_instance.is_valid()]):
            return res
        _check_actor(res, "template from add_spawnable_from_class", from_class.get_object_template(), False)
        _check_actor(res, "template from create_camera", made.get_object_template(), False)
        _check_actor(res, "template from add_spawnable_from_instance", from_instance.get_object_template(), False)

        # Live actors.
        _check_actor(res, "level actor", level_actor, True)
        _check_actor(res, "create_camera's returned actor", made_actor, True)
        params = unreal.MovieSceneSequencePlaybackParams(
            frame=unreal.FrameTime(unreal.FrameNumber(10)), position_type=unreal.MovieScenePositionType.FRAME)
        lib.set_global_position(params, unreal.MovieSceneTimeUnit.DISPLAY_RATE)
        await _settle()
        bound = list(lib.get_bound_objects(seq.get_binding_id(from_class)))
        if _check(res, "scrubbed frame 10 spawned the class template's actor", 1, len(bound)):
            _check_actor(res, "scrubbed live actor", bound[0], True)
        else:
            res["not_run"].append("scrubbed live actor checks")

        _check(res, "sequence saved", True, unreal.EditorAssetLibrary.save_loaded_asset(seq, False))
    finally:
        if level_actor is not None:
            eas.destroy_actor(level_actor)
    return res


def verify_saved(folder):
    """Fresh process: the templates loaded from disk (run in a --commandlet run, after run())."""
    res = _new_results()
    seq = unreal.load_asset(folder + "/" + SEQ_NAME)
    if not _check(res, "saved sequence loads", True, seq is not None):
        return res
    templates = [b.get_object_template() for b in seq.get_bindings()]
    templates = [t for t in templates if isinstance(t, unreal.CineCameraActor)]
    _check(res, "three CineCameraActor templates loaded", 3, len(templates))
    for i, tmpl in enumerate(templates):
        _check_actor(res, "loaded template %d" % i, tmpl, False)
    return res


def cleanup(folder):
    """Remove the run folder (only a CineCameraTemplate_<ms>_<hex> folder under /Game/VibeUETests)."""
    res = _new_results()
    if not FOLDER_RE.fullmatch(folder):
        raise ValueError("refusing to clean " + folder)
    stamp = folder.rsplit("/", 1)[-1]
    disk = os.path.join(unreal.Paths.project_content_dir(), "VibeUETests", stamp)
    package = unreal.find_package(folder + "/" + SEQ_NAME)
    if package is not None:
        unreal.EditorLoadingAndSavingUtils.unload_packages([package])
    if os.path.isdir(disk):
        shutil.rmtree(disk, ignore_errors=True)
    _check(res, "run folder removed", False, os.path.exists(disk))
    return res
