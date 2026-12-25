"""Regression checks for the files vibeue.capture_poses writes: no two captures may share one. No editor needed.

    python scripts/tests/capture_poses_paths_regression.py

Loads Content/Python/vibeue.py against a stand-in `unreal` module. Part 1 calls the pure path planner
(vibeue._pose_capture_plan) with nothing replaced. Part 2 runs capture_poses itself with the camera, the gate, the
console-variable bracket and the two image writers replaced by recorders that write small PNG files carrying a
marker, so every check is on real paths and real files in a temporary folder. (capture_poses hands the writers a new
name in a private folder beside each target and moves the checked image onto the target at the end; the recorders
log the file id of what they wrote, which the move keeps.) Prints one line per check and exits 1 on any failure.
(capture_poses_regression.py is the rendering test and needs an editor; this one covers what needs none.)

Cases:
  1. plan: a normal request keeps the documented names and order (<name>.png, then <name>_<mode>.png per mode);
     names that need sanitizing keep their old file names.
  2. plan: each of these is refused with a ValueError that names both captures and the shared path: a pose named
     like another pose's buffer file, names that differ only by case (on every platform), a mode given twice, two
     modes with one file name, two poses with one file name, a mode pair that differs only by case.
  3. capture: a normal run returns the planned paths in order, calls the writers in that order, and every returned
     path is its own file.
  4. capture: the pose "ridge_BaseColor" beside "ridge" with buffers=("BaseColor",) raises before either writer
     runs and before the camera opens, and a file already at the shared path keeps its bytes. (Before the fix the
     second pose's shot deleted and replaced the first pose's BaseColor image: 4 paths returned, 3 files.)
  5. capture: the same for the other collisions of case 2; a collision is reported even when PIE is not running.
  6. capture: buffers given as a generator serve every pose (before, only the first pose got its buffers), and a
     bare string is refused instead of being read as one mode per character.
"""

import asyncio
import importlib.util
import os
import shutil
import sys
import tempfile
import types

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, HERE)
from capture_fixtures import marker, png  # noqa: E402

VIBEUE_PY = os.path.normpath(os.path.join(HERE, "..", "..", "Content", "Python", "vibeue.py"))

_RESULTS = {"passed": [], "failed": []}


def _check(name, expected, actual):
    ok = expected == actual
    _RESULTS["passed" if ok else "failed"].append(name)
    print("{}  {}{}".format("PASS" if ok else "FAIL", name,
                            "" if ok else "\n      expected {!r}\n      actual   {!r}".format(expected, actual)))
    return ok


class _Unreal(types.ModuleType):
    """Stand-in for the editor's `unreal` module: a Vector, logging, and empty classes for anything else."""

    def __init__(self):
        super().__init__("unreal")
        self.warnings = []

        class Vector(object):
            def __init__(self, x=0.0, y=0.0, z=0.0):
                self.x, self.y, self.z = x, y, z

        self.Vector = Vector

    def log(self, text):
        pass

    def log_warning(self, text):
        self.warnings.append(str(text))

    def __getattr__(self, name):
        if name.startswith("_"):
            raise AttributeError(name)
        cls = type(name, (object,), {})
        setattr(self, name, cls)
        return cls


def _load_vibeue():
    stand_in = _Unreal()
    real = sys.modules.get("unreal")
    sys.modules["unreal"] = stand_in
    try:
        spec = importlib.util.spec_from_file_location("vibeue_under_test", VIBEUE_PY)
        module = importlib.util.module_from_spec(spec)
        spec.loader.exec_module(module)
    finally:
        if real is None:
            del sys.modules["unreal"]
        else:
            sys.modules["unreal"] = real
    return module


class _Recorder(object):
    """What ran, in order: ("open",), ("shot", file), ("buffer", mode, file), ("close",)."""

    def __init__(self):
        self.events = []

    def writes(self):
        return [e for e in self.events if e[0] in ("shot", "buffer")]

    def written_names(self, folder):
        """The file name in folder each write ended up as (a move keeps the file id the writer logged)."""
        ids = {os.stat(os.path.join(folder, name)).st_ino: name for name in os.listdir(folder)}
        return [ids.get(e[-1]) for e in self.writes()]


def _install_fakes(vibeue, recorder, pie=True):
    """Replace everything in capture_poses that needs a running game. The path and collision logic is untouched."""

    class Gate(object):
        def __init__(self, *args, **kwargs):
            pass

        def enter(self):
            pass

        def exit(self):
            pass

    class Camera(object):
        def __init__(self, world, hide_ui=True):
            pass

        def open(self):
            recorder.events.append(("open",))

        def set_pose(self, name, pose):
            return vibeue._parse_pose(name, pose)

        def close(self):
            recorder.events.append(("close",))
            return []

    class Cvars(object):
        def __init__(self, world):
            pass

        def set(self, *args, **kwargs):
            pass

        def restore(self, world):
            return []

    async def shot(world, path, width, height, timeout_s=30.0):
        # As the real one does: a complete PNG of the requested size at the new name it is given.
        with open(path, "xb") as handle:
            handle.write(png(width, height, "shot"))
        recorder.events.append(("shot", os.stat(path).st_ino))
        return (width, height)

    async def buffer(world, parsed, mode, path, width, height):
        with open(path, "xb") as handle:
            handle.write(png(width, height, "buffer " + mode))
        recorder.events.append(("buffer", mode, os.stat(path).st_ino))
        return (width, height)

    world = object()
    vibeue.GateSession, vibeue.PoseCamera, vibeue._CvarBracket = Gate, Camera, Cvars
    vibeue._highres_shot, vibeue._buffer_capture = shot, buffer
    vibeue.game_world = lambda: world if pie else None
    vibeue._pie_running = lambda: pie


POSE = ((0, 0, 100), 0, -10)

# (label, pose names, buffer modes, two words the message must contain besides the path)
COLLISIONS = [
    ("a pose named like another pose's buffer file", ["ridge", "ridge_BaseColor"], ("BaseColor",),
     ("'ridge_BaseColor'", "buffer 'BaseColor' of pose 'ridge'")),
    ("pose names that differ only by case", ["Ridge", "ridge"], (), ("'Ridge'", "'ridge'")),
    ("a buffer mode given twice", ["a"], ("BaseColor", "BaseColor"), ("buffer 'BaseColor' of pose 'a'", "a_BaseColor")),
    ("two modes with one file name", ["a"], ("Base Color", "Base_Color"), ("'Base Color'", "'Base_Color'")),
    ("two poses with one file name", ["a b", "a_b"], (), ("'a b'", "'a_b'")),
    ("modes that differ only by case", ["a"], ("BaseColor", "basecolor"), ("'BaseColor'", "'basecolor'")),
]


def _raised(call):
    try:
        call()
    except Exception as exc:            # the checks compare the type and the text
        return exc
    return None


def plan_cases(vibeue, folder):
    plan = vibeue._pose_capture_plan(["summit", "creek"], ("BaseColor", "WorldNormal"), folder)
    flat = [os.path.basename(p) for shot, extra in plan for p in [shot] + [path for _, path in extra]]
    _check("1 plan: documented names in capture order",
           ["summit.png", "summit_BaseColor.png", "summit_WorldNormal.png",
            "creek.png", "creek_BaseColor.png", "creek_WorldNormal.png"], flat)
    _check("1 plan: every path is in the given folder", {os.path.abspath(folder)},
           {os.path.dirname(p) for shot, extra in plan for p in [shot] + [path for _, path in extra]})
    _check("1 plan: each buffer path is paired with its mode", [("BaseColor", "summit_BaseColor.png"),
                                                                 ("WorldNormal", "summit_WorldNormal.png")],
           [(mode, os.path.basename(path)) for mode, path in plan[0][1]])
    plan = vibeue._pose_capture_plan(["north gate", "..hidden", ""], ("Scene Depth",), folder)
    _check("1 plan: sanitized names are the ones written before",
           ["north_gate.png", "north_gate_Scene_Depth.png", "hidden.png", "hidden_Scene_Depth.png",
            "pose.png", "pose_Scene_Depth.png"],
           [os.path.basename(p) for shot, extra in plan for p in [shot] + [path for _, path in extra]])
    _check("1 plan: no buffers gives one path per pose", [("a.png", []), ("b.png", [])],
           [(os.path.basename(shot), extra) for shot, extra in vibeue._pose_capture_plan(["a", "b"], (), folder)])

    for label, names, modes, words in COLLISIONS:
        exc = _raised(lambda: vibeue._pose_capture_plan(names, modes, folder))
        text = str(exc)
        _check("2 plan, {}: ValueError".format(label), ValueError, type(exc))
        _check("2 plan, {}: names both captures".format(label), (True, True), tuple(w in text for w in words))
        _check("2 plan, {}: names the shared path".format(label), True, os.path.abspath(folder) in text)
    _check("2 plan: nothing was created on disk", [], os.listdir(folder))


async def capture_cases(vibeue, root):
    # 3. A normal run.
    recorder = _Recorder()
    _install_fakes(vibeue, recorder)
    folder = os.path.join(root, "normal")
    poses = [("summit", POSE), ("creek", ((1, 2, 3), 200, -5, 70))]
    paths = await vibeue.capture_poses(poses, folder, size=(64, 36), settle=0, buffers=("BaseColor", "WorldNormal"))
    names = ["summit.png", "summit_BaseColor.png", "summit_WorldNormal.png",
             "creek.png", "creek_BaseColor.png", "creek_WorldNormal.png"]
    _check("3 capture: returned paths, in order", [os.path.join(folder, n) for n in names], paths)
    _check("3 capture: writers ran in that order", names, recorder.written_names(folder))
    _check("3 capture: one file per returned path", sorted(names), sorted(os.listdir(folder)))
    _check("3 capture: each buffer file holds its own mode", ["buffer BaseColor", "buffer WorldNormal"],
           [marker(os.path.join(folder, n)) for n in names[4:]])
    _check("3 capture: camera opened once and closed once", (1, 1),
           (recorder.events.count(("open",)), recorder.events.count(("close",))))
    as_dict = await vibeue.capture_poses({"summit": POSE}, os.path.join(root, "dict"), size=(64, 36), settle=0)
    _check("3 capture: a dict of poses and no buffers", ["summit.png"], [os.path.basename(p) for p in as_dict])

    # 4. The reported case, with an older image already at the shared path.
    recorder = _Recorder()
    _install_fakes(vibeue, recorder)
    folder = os.path.join(root, "ridge")
    os.makedirs(folder)
    older = os.path.join(folder, "ridge_BaseColor.png")
    with open(older, "w", encoding="utf-8") as handle:
        handle.write("an earlier capture")
    exc = None
    try:
        await vibeue.capture_poses([("ridge", POSE), ("ridge_BaseColor", POSE)], folder, size=(64, 36), settle=0,
                                   buffers=("BaseColor",))
    except Exception as caught:
        exc = caught
    _check("4 ridge: ValueError", ValueError, type(exc))
    _check("4 ridge: neither image writer ran", [], recorder.writes())
    _check("4 ridge: the camera never opened", [], recorder.events)
    _check("4 ridge: the older file keeps its bytes", "an earlier capture", open(older, encoding="utf-8").read())
    _check("4 ridge: nothing else was written", ["ridge_BaseColor.png"], os.listdir(folder))
    _check("4 ridge: the message names the shared path", True, older in str(exc))

    # 5. Every other collision, through capture_poses; and with PIE stopped the collision is still what is reported.
    for index, (label, names, modes, _) in enumerate(COLLISIONS[1:]):
        recorder = _Recorder()
        _install_fakes(vibeue, recorder)
        folder = os.path.join(root, "collision{}".format(index))
        exc = None
        try:
            await vibeue.capture_poses([(n, POSE) for n in names], folder, size=(64, 36), settle=0, buffers=modes)
        except Exception as caught:
            exc = caught
        _check("5 capture, {}: ValueError, no writer ran, no folder made".format(label), (ValueError, [], False),
               (type(exc), recorder.events, os.path.exists(folder)))
    recorder = _Recorder()
    _install_fakes(vibeue, recorder, pie=False)
    exc = None
    try:
        await vibeue.capture_poses([("Ridge", POSE), ("ridge", POSE)], os.path.join(root, "nopie"), settle=0)
    except Exception as caught:
        exc = caught
    _check("5 capture: a collision is reported before the PIE check", ValueError, type(exc))
    exc = None
    try:
        await vibeue.capture_poses([("ridge", POSE)], os.path.join(root, "nopie"), settle=0)
    except Exception as caught:
        exc = caught
    _check("5 capture: valid names without PIE still raise PoseCaptureError", vibeue.PoseCaptureError, type(exc))

    # 6. A generator of modes serves every pose; a bare string is refused.
    recorder = _Recorder()
    _install_fakes(vibeue, recorder)
    folder = os.path.join(root, "generator")
    paths = await vibeue.capture_poses([("a", POSE), ("b", POSE)], folder, size=(64, 36), settle=0,
                                       buffers=(mode for mode in ("BaseColor", "SceneDepth")))
    _check("6 generator: every pose gets every mode",
           ["a.png", "a_BaseColor.png", "a_SceneDepth.png", "b.png", "b_BaseColor.png", "b_SceneDepth.png"],
           [os.path.basename(p) for p in paths])
    _check("6 generator: and the files are there", 6, len(os.listdir(folder)))
    recorder = _Recorder()
    _install_fakes(vibeue, recorder)
    exc = None
    try:
        await vibeue.capture_poses([("a", POSE)], os.path.join(root, "string"), settle=0, buffers="BaseColor")
    except Exception as caught:
        exc = caught
    _check("6 a bare string for buffers: ValueError that shows the tuple form, nothing ran",
           (ValueError, True, []), (type(exc), "buffers=('BaseColor',)" in str(exc), recorder.events))


def main():
    vibeue = _load_vibeue()
    root = tempfile.mkdtemp(prefix="vibeue-capture-poses-paths-")
    try:
        plan_folder = os.path.join(root, "plan")
        os.makedirs(plan_folder)
        try:
            plan_cases(vibeue, plan_folder)
        except Exception as exc:
            _check("plan cases ran to their end", "no exception", repr(exc))
        try:
            asyncio.run(asyncio.wait_for(capture_cases(vibeue, root), 30))
        except Exception as exc:
            _check("capture cases ran to their end", "no exception", repr(exc))
    finally:
        shutil.rmtree(root, ignore_errors=True)
    print("\n{} passed, {} failed".format(len(_RESULTS["passed"]), len(_RESULTS["failed"])))
    return 1 if _RESULTS["failed"] else 0


if __name__ == "__main__":
    sys.exit(main())
