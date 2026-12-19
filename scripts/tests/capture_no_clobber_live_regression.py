"""Live regression checks: the capture helpers replace an existing image only with a complete new one, keep it on a
failure, write nothing outside the targets and their own private folder, and refuse existing files with
overwrite=False. Needs a RENDERING editor (-RenderOffscreen is fine).

    python scripts/run_isolated_editor.py --project <Host>.uproject --map /Engine/Maps/Templates/Template_Default \\
        --script <runner that awaits run(out_dir) and passes it to vibeue.report>

run(out_dir) returns {"passed": [...], "failed": [...], "not_run": [...], "details": {...}}; every check compares an
expected and an actual value, and every check in CASES is reported (a case cut short by an exception fails its next
check and lists the rest as not run; a phase that never reached a case lists all of its checks as not run). out_dir
must be a new, empty folder: the checks own every file in it.

  engine   what the 5.9 engine does with the names it is given, recorded because the fix depends on it (they pass
           before and after the change): HighResShot filename= over an existing file writes exactly that name (no
           numbered copy); into a folder that does not exist it creates the folder; to a name ending .vibeue-tmp it
           writes a PNG at exactly that name; export_render_target onto an existing file replaces it at that name,
           and to a name ending .vibeue-tmp writes a PNG there.
  poses    capture_poses over existing files; a real failure half-way (a buffer mode the engine does not know, after
           the first shot was taken); overwrite=False (refused before the camera or a console variable is touched);
           last, a shot still pending when its wait ends (the wait cut to 0 s through the module's own _highres_shot)
           with PIE ended right after: the old files survive, the private folder goes and the watch ends by itself.
  game     capture_game over an existing file, and overwrite=False.
  warm     capture_scene_warm over an existing file; failures injected by giving vibeue a proxy of `unreal` through
           its module-level name (a seam every revision has): an export that leaves the file empty (as
           ExportRenderTarget does when encoding fails), a readback that raises, one that returns None (the engine's
           false), and destroy_actor returning False after really removing the actor; overwrite=False.
  sheet    contact_sheet: success, failed export, overwrite=False.
Every file that exists before a call is stamped (SHA-256 and mtime) right before that call; every absent one must
stay absent; each folder listing must hold nothing but the expected files afterwards (no .vibeue-stage-* folder).
"""

import asyncio
import contextlib
import os
import subprocess
import sys

import unreal
import vibeue

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from capture_fixtures import (SIGNATURE, Results, error_text, listing, make_old, png, png_size,  # noqa: E402
                              stamp)

SIZE = (320, 180)
POSES = [("pose_a", ((-600, 0, 300), 0, -15)), ("pose_b", ((-600, 300, 300), -20, -10))]
NAMES = ["pose_a.png", "pose_a_BaseColor.png", "pose_b.png", "pose_b_BaseColor.png"]
LATE_S = 8.0

CASES = {
    "engine HighResShot": ["over an existing file writes exactly that name (no copy)",
                           "into a folder that does not exist creates it",
                           "to a name ending .vibeue-tmp writes a PNG at exactly that name"],
    "poses success": ["no error", "every target is now a complete PNG of the size", "every old file was replaced",
                      "nothing left but the targets"],
    "poses bad buffer": ["raises", "the old shot keeps its bytes, absent targets stay absent",
                         "nothing left but the old files"],
    "poses overwrite=False": ["FileExistsError naming exactly the existing targets",
                              "camera, view target and console variable untouched", "nothing written"],
    "game success": ["replaced by a complete PNG larger than the old one, nothing else left"],
    "game overwrite=False": ["FileExistsError naming the file, file unchanged"],
    "game folder target": ["capture_game('hud.png/') raises IsADirectoryError, the file unchanged, nothing else"],
    "poses late shot": ["raises PoseCaptureError", "watched when PIE ended",
                        "PIE ended: the old files are as they were", "PIE ended: nothing left but the old files",
                        "PIE ended: the watch has ended"],
    "engine export": ["export_render_target onto an existing file replaces it at that name",
                      "export_render_target to a name ending .vibeue-tmp writes a PNG at exactly that name"],
    "warm success": ["replaced by a complete 256x144 PNG, nothing else left",
                     "the published file has the access list of a file made in its folder (Windows)"],
    "warm failed export": ["RuntimeError, old file unchanged, nothing else left"],
    "warm readback raises": ["RuntimeError, old file unchanged, nothing else left"],
    "warm readback returns None": ["RuntimeError, old file unchanged, nothing else left"],
    "warm destroy_actor returns False": ["RuntimeError, old file unchanged, nothing else left, actor gone"],
    "warm overwrite=False": ["FileExistsError naming the file, nothing spawned or written"],
    "sheet success": ["replaced by a complete PNG, nothing else left"],
    "sheet failed export": ["RuntimeError, old sheet unchanged, nothing else left"],
    "sheet overwrite=False": ["FileExistsError naming the sheet, sheet unchanged"],
}


def _case(results, label):
    return results.case(label, *CASES[label])


def _base_stamp(paths):
    return stamp(paths, key=os.path.basename)


async def _attempt(make):
    try:
        return await make(), None
    except Exception as exc:          # the checks compare the type and the text
        return None, exc


def _attempt_sync(make):
    try:
        return make(), None
    except Exception as exc:
        return None, exc


async def _wait_png(path, size, timeout_s=20.0):
    deadline = asyncio.get_event_loop().time() + timeout_s
    while asyncio.get_event_loop().time() < deadline:
        if png_size(path) == size:
            return True
        await asyncio.sleep(0.1)
    return False


def _acl(path):
    """The access entries icacls lists for path, without the path itself."""
    lines = subprocess.run(["icacls", path], capture_output=True, text=True).stdout.splitlines()
    entries = [lines[0][len(path):].strip()] if lines else []
    for line in lines[1:]:
        if not line.strip():
            break
        entries.append(line.strip())
    return entries


def _view_state(world):
    pc = unreal.GameplayStatics.get_player_controller(world, 0)
    return {"view_target": pc.get_view_target().get_name(),
            "r.HighResScreenshotDelay": vibeue._cvar_int("r.HighResScreenshotDelay"),
            "cameras": len(unreal.GameplayStatics.get_all_actors_of_class(world, unreal.CameraActor))}


def _shot(world, path):
    unreal.SystemLibrary.execute_console_command(world, 'HighResShot 64x36 filename="{}"'.format(
        path.replace("\\", "/")))


async def phase_pie(results, out_dir):
    """engine HighResShot checks, capture_poses and capture_game, in one PIE session."""
    engine = os.path.join(out_dir, "engine")
    folder = os.path.join(out_dir, "poses")
    targets = [os.path.join(folder, n) for n in NAMES]
    late = {}
    async with vibeue.pie_session(1280, 720) as session:
        world = session["world"]
        await asyncio.sleep(1.0)

        with _case(results, "engine HighResShot") as case:
            existing = os.path.join(engine, "existing.png")
            make_old(existing)
            _shot(world, existing)
            arrived = await _wait_png(existing, (64, 36))
            case.check(CASES["engine HighResShot"][0], (True, ["existing.png"]), (arrived, listing(engine)))
            nested = os.path.join(engine, "missing", "0-shot.png")
            _shot(world, nested)
            arrived = await _wait_png(nested, (64, 36))
            case.check(CASES["engine HighResShot"][1], (True, ["0-shot.png"]),
                       (arrived, listing(os.path.dirname(nested))))
            tmp = os.path.join(engine, "tmpext", "0.vibeue-tmp")
            _shot(world, tmp)
            arrived = await _wait_png(tmp, (64, 36))
            case.check(CASES["engine HighResShot"][2], (True, ["0.vibeue-tmp"]),
                       (arrived, listing(os.path.dirname(tmp))))

        with _case(results, "poses success") as case:
            for path in targets:
                make_old(path, "old " + os.path.basename(path))
            before = _base_stamp(targets)
            paths, exc = await _attempt(lambda: vibeue.capture_poses(POSES, folder, size=SIZE, settle=0.3,
                                                                     buffers=("BaseColor",)))
            case.check("no error", None, error_text(exc))
            case.check("every target is now a complete PNG of the size", [SIZE] * 4, [png_size(p) for p in targets])
            after = _base_stamp(targets)
            case.check("every old file was replaced", [True] * 4, [after[n] != before[n] for n in NAMES])
            case.check("nothing left but the targets", NAMES, listing(folder))

        with _case(results, "poses bad buffer") as case:
            bad = [os.path.join(folder, n) for n in ("pose_a.png", "pose_a_NoSuchBuffer.png", "pose_b.png",
                                                     "pose_b_NoSuchBuffer.png")]
            for path in targets[2:]:
                if os.path.exists(path):
                    os.remove(path)
            make_old(targets[0], "old pose_a")
            make_old(targets[1], "old pose_a buffer")
            kept = listing(folder)
            before = _base_stamp(bad + targets)
            _, exc = await _attempt(lambda: vibeue.capture_poses(POSES, folder, size=SIZE, settle=0.3,
                                                                 buffers=("NoSuchBuffer",)))
            results.details["poses bad buffer: error"] = error_text(exc)
            case.check("raises", True, exc is not None)
            case.check("the old shot keeps its bytes, absent targets stay absent", before, _base_stamp(bad + targets))
            case.check("nothing left but the old files", kept, listing(folder))

        with _case(results, "poses overwrite=False") as case:
            unreal.SystemLibrary.execute_console_command(world, "r.HighResScreenshotDelay 3")
            state = _view_state(world)
            kept = listing(folder)
            before = _base_stamp(targets)
            _, exc = await _attempt(lambda: vibeue.capture_poses(POSES, folder, size=SIZE, settle=0.3,
                                                                 buffers=("BaseColor",), overwrite=False))
            case.check("FileExistsError naming exactly the existing targets",
                       ("FileExistsError", [True, True, False, False]),
                       (type(exc).__name__, [p in str(exc) for p in targets]))
            case.check("camera, view target and console variable untouched", state, _view_state(world))
            case.check("nothing written", (before, kept), (_base_stamp(targets), listing(folder)))
            unreal.SystemLibrary.execute_console_command(world, "r.HighResScreenshotDelay 4")

        hud = os.path.join(out_dir, "game", "hud.png")
        with _case(results, "game success") as case:
            make_old(hud)
            before = _base_stamp([hud])
            _, exc = await _attempt(lambda: vibeue.capture_game(hud))
            size = png_size(hud)
            case.check(CASES["game success"][0], (None, True, True, ["hud.png"]),
                       (error_text(exc), _base_stamp([hud]) != before, bool(size) and size[0] > 4,
                        listing(os.path.dirname(hud))))
        with _case(results, "game folder target") as case:
            if not os.path.exists(hud):
                make_old(hud)
            before = _base_stamp([hud])
            _, exc = await _attempt(lambda: vibeue.capture_game(hud + "/"))
            case.check(CASES["game folder target"][0], ("IsADirectoryError", before, ["hud.png"]),
                       (type(exc).__name__, _base_stamp([hud]), listing(os.path.dirname(hud))))
        with _case(results, "game overwrite=False") as case:
            if not os.path.exists(hud):
                make_old(hud)
            before = _base_stamp([hud])
            _, exc = await _attempt(lambda: vibeue.capture_game(hud, overwrite=False))
            case.check(CASES["game overwrite=False"][0], ("FileExistsError", True, before),
                       (type(exc).__name__, hud in str(exc), _base_stamp([hud])))

        # The shot is still pending when the wait ends (wait cut to 0 s), and PIE ends right after, while the late
        # shot is being watched. It may land before PIE ends or never.
        with _case(results, "poses late shot") as case:
            real_shot = vibeue._highres_shot

            async def no_wait(world_, path, width, height, timeout_s=30.0):
                return await real_shot(world_, path, width, height, timeout_s=0.0)

            for path in targets:
                make_old(path, "old " + os.path.basename(path))
            late["listing"], late["before"] = listing(folder), _base_stamp(targets)
            vibeue._highres_shot = no_wait
            try:
                _, late["exc"] = await _attempt(lambda: vibeue.capture_poses(POSES, folder, size=SIZE, settle=0.3,
                                                                             buffers=("BaseColor",)))
            finally:
                vibeue._highres_shot = real_shot
            late["watches"] = len(getattr(vibeue, "_LATE_WATCHES", ()))
            case.done.update(CASES["poses late shot"])     # checked below, once PIE has ended
    if "watches" in late:                       # the case above ran to its end
        name = "poses late shot: "
        results.details[name + "error"] = error_text(late.get("exc"))
        results.check(name + "raises PoseCaptureError", vibeue.PoseCaptureError, type(late.get("exc")))
        results.check(name + "watched when PIE ended", 1, late["watches"])
        await asyncio.sleep(LATE_S + 2.0)       # the editor keeps ticking; the watch must end by itself
        results.check(name + "PIE ended: the old files are as they were", late["before"], _base_stamp(targets))
        results.check(name + "PIE ended: nothing left but the old files", late["listing"], listing(folder))
        results.check(name + "PIE ended: the watch has ended", 0,
                      len(getattr(vibeue, "_LATE_WATCHES", {"no _LATE_WATCHES in this vibeue"})))


def _scene_captures():
    actors = unreal.get_editor_subsystem(unreal.EditorActorSubsystem).get_all_level_actors()
    return len([a for a in actors if isinstance(a, unreal.SceneCapture2D)])


class _Proxy(object):
    """Forwards every attribute to `real` except the ones given."""

    def __init__(self, real, **override):
        self._real, self._override = real, override

    def __getattr__(self, name):
        return self._override[name] if name in self._override else getattr(self._real, name)


@contextlib.contextmanager
def _unreal(rendering=None, actors=None):
    """vibeue sees `unreal` with RenderingLibrary functions (and the EditorActorSubsystem's) replaced: the same
    seam on every revision, the module's `unreal` name."""
    real = vibeue.unreal
    override = {}
    if rendering:
        override["RenderingLibrary"] = _Proxy(real.RenderingLibrary, **rendering)
    if actors:
        def get_editor_subsystem(cls):
            found = real.get_editor_subsystem(cls)
            return _Proxy(found, **actors) if cls is real.EditorActorSubsystem else found
        override["get_editor_subsystem"] = get_editor_subsystem
    vibeue.unreal = _Proxy(real, **override)
    try:
        yield
    finally:
        vibeue.unreal = real


def _failing_export(world, target, folder, name):
    """What ExportRenderTarget (KismetRenderingLibrary.cpp) leaves when encoding fails: the writer was created,
    nothing was written."""
    open(os.path.join(folder, name), "wb").close()


def _raising_read(*args):
    raise RuntimeError("injected: read_render_target failed")


def _none_read(*args):
    return None


def _destroy_then_false(actor):
    """destroy_actor that removes the actor but reports False, as DestroyActors does when it refuses."""
    unreal.get_editor_subsystem(unreal.EditorActorSubsystem).destroy_actor(actor)
    return False


async def phase_editor(results, out_dir):
    """engine export check, capture_scene_warm and contact_sheet, without PIE."""
    world = unreal.get_editor_subsystem(unreal.UnrealEditorSubsystem).get_editor_world()
    with _case(results, "engine export") as case:
        engine = os.path.join(out_dir, "engine_export")
        existing = os.path.join(engine, "rt.png")
        make_old(existing)
        target = unreal.RenderingLibrary.create_render_target2d(world, 64, 36,
                                                                unreal.TextureRenderTargetFormat.RTF_RGBA8)
        try:
            unreal.RenderingLibrary.export_render_target(world, target, engine, "rt.png")
        finally:
            unreal.RenderingLibrary.release_render_target2d(target)
        with open(existing, "rb") as handle:
            head = handle.read(24)
        case.check(CASES["engine export"][0], ((64, 36), ["rt.png"]),
                   ((int.from_bytes(head[16:20], "big"), int.from_bytes(head[20:24], "big")), listing(engine)))
        tmp_dir = os.path.join(engine, "tmpext")
        os.makedirs(tmp_dir)
        target = unreal.RenderingLibrary.create_render_target2d(world, 64, 36,
                                                                unreal.TextureRenderTargetFormat.RTF_RGBA8)
        try:
            unreal.RenderingLibrary.export_render_target(world, target, tmp_dir, "0.vibeue-tmp")
        finally:
            unreal.RenderingLibrary.release_render_target2d(target)
        with open(os.path.join(tmp_dir, "0.vibeue-tmp"), "rb") as handle:
            head = handle.read(24)     # the PNG header (the engine leaves bytes after IEND: no png_size here)
        case.check(CASES["engine export"][1], ((64, 36), True, ["0.vibeue-tmp"]),
                   ((int.from_bytes(head[16:20], "big"), int.from_bytes(head[20:24], "big")), head[:8] == SIGNATURE,
                    listing(tmp_dir)))

    warm = os.path.join(out_dir, "warm", "warm.png")
    rotation = unreal.Rotator(roll=0, pitch=-15, yaw=0)
    location = unreal.Vector(-600, 0, 300)

    def capture_warm(**kwargs):
        return lambda: vibeue.capture_scene_warm(location, rotation, warm, 256, 144, warmup_frames=4, **kwargs)

    with _case(results, "warm success") as case:
        make_old(warm)
        before = _base_stamp([warm])
        _, exc = await _attempt(capture_warm())
        case.check(CASES["warm success"][0], (None, True, (256, 144), ["warm.png"]),
                   (error_text(exc), _base_stamp([warm]) != before, png_size(warm), listing(os.path.dirname(warm))))
        if os.name == "nt":
            direct = os.path.join(out_dir, "warm", "direct.bin")
            open(direct, "wb").close()
            try:
                same = _acl(direct) == _acl(warm)
            finally:
                os.remove(direct)
            case.check(CASES["warm success"][1], True, same)
    for label, override in (("warm failed export", {"rendering": {"export_render_target": _failing_export}}),
                            ("warm readback raises", {"rendering": {"read_render_target": _raising_read}}),
                            ("warm readback returns None", {"rendering": {"read_render_target": _none_read}})):
        with _case(results, label) as case:
            make_old(warm)
            before = _base_stamp([warm])
            with _unreal(**override):
                _, exc = await _attempt(capture_warm())
            case.check(CASES[label][0], ("RuntimeError", before, ["warm.png"]),
                       (type(exc).__name__, _base_stamp([warm]), listing(os.path.dirname(warm))))
    with _case(results, "warm destroy_actor returns False") as case:
        make_old(warm)
        before = _base_stamp([warm])
        captures = _scene_captures()
        with _unreal(actors={"destroy_actor": _destroy_then_false}):
            _, exc = await _attempt(capture_warm())
        case.check(CASES["warm destroy_actor returns False"][0], ("RuntimeError", before, ["warm.png"], captures),
                   (type(exc).__name__, _base_stamp([warm]), listing(os.path.dirname(warm)), _scene_captures()))
    with _case(results, "warm overwrite=False") as case:
        captures = _scene_captures()
        before = _base_stamp([warm])
        _, exc = await _attempt(capture_warm(overwrite=False))
        case.check(CASES["warm overwrite=False"][0], ("FileExistsError", True, captures, before),
                   (type(exc).__name__, warm in str(exc), _scene_captures(), _base_stamp([warm])))

    inputs = []
    for name in ("in_a.png", "in_b.png"):
        path = os.path.join(out_dir, "sheet_in", name)
        os.makedirs(os.path.dirname(path), exist_ok=True)
        with open(path, "wb") as handle:
            handle.write(png(64, 36, name))
        inputs.append(path)
    sheet = os.path.join(out_dir, "sheet", "sheet.png")
    with _case(results, "sheet success") as case:
        make_old(sheet)
        before = _base_stamp([sheet])
        _, exc = _attempt_sync(lambda: vibeue.contact_sheet(inputs, sheet, tile_width=64))
        case.check(CASES["sheet success"][0], (None, True, True, ["sheet.png"]),
                   (error_text(exc), _base_stamp([sheet]) != before, png_size(sheet) is not None,
                    listing(os.path.dirname(sheet))))
    with _case(results, "sheet failed export") as case:
        make_old(sheet)
        before = _base_stamp([sheet])
        with _unreal(rendering={"export_render_target": _failing_export}):
            _, exc = _attempt_sync(lambda: vibeue.contact_sheet(inputs, sheet, tile_width=64))
        case.check(CASES["sheet failed export"][0], ("RuntimeError", before, ["sheet.png"]),
                   (type(exc).__name__, _base_stamp([sheet]), listing(os.path.dirname(sheet))))
    with _case(results, "sheet overwrite=False") as case:
        before = _base_stamp([sheet])
        _, exc = _attempt_sync(lambda: vibeue.contact_sheet(inputs, sheet, tile_width=64, overwrite=False))
        case.check(CASES["sheet overwrite=False"][0], ("FileExistsError", True, before),
                   (type(exc).__name__, sheet in str(exc), _base_stamp([sheet])))


async def run(out_dir):
    out_dir = os.path.abspath(out_dir)      # the helpers name files by their absolute, normalised paths
    if os.path.exists(out_dir) and os.listdir(out_dir):
        raise ValueError("run: {} is not empty; give a new folder".format(out_dir))
    os.makedirs(out_dir, exist_ok=True)
    results = Results(echo=False)
    results.expect(*["{}: {}".format(label, n) for label, names in CASES.items() for n in names])
    saved = getattr(vibeue, "_LATE_TEMP_S", None)
    vibeue._LATE_TEMP_S = LATE_S          # a late-shot watch ends within the test's patience
    try:
        for phase in (phase_pie, phase_editor):
            try:
                await phase(results, out_dir)
            except Exception as exc:
                results.check("{} ran to its end".format(phase.__name__), "no exception", error_text(exc))
    finally:
        if saved is None:
            del vibeue._LATE_TEMP_S
        else:
            vibeue._LATE_TEMP_S = saved
    results.finish()
    return results.as_dict()
