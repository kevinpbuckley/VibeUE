"""Regression checks: a failed capture leaves the image already at its path untouched, nothing outside the call's own
private folder is ever written or deleted, and overwrite=False refuses existing targets before anything happens.
No editor needed.

    python scripts/tests/capture_no_clobber_regression.py [--json <report path>]

Loads Content/Python/vibeue.py against a stand-in `unreal` module whose engine calls write files the way the UE 5.9
source does, with a failure switched on per call:
  - HighResShot with filename= writes exactly that name (no numbered suffix; UnrealClient.cpp,
    FScreenshotRequest::RequestScreenshot), over a file already there (CREATE_ALWAYS), and re-creates a missing
    folder (FileManagerGeneric.cpp, CreateFileWriterInternal). Modes: nothing written, wrong size, unfinished, no
    image data, written only after the caller gave up (once or twice), written again later (one request can be
    written by two viewports), and a target created by someone else meanwhile.
  - export_render_target creates the file before it encodes, so a failed encode leaves it empty
    (KismetRenderingLibrary.cpp, ExportRenderTarget); a good one carries junk after IEND (ImageUtils.cpp).
    read_render_target can raise or return None (ReadRenderTarget returned false) or nothing; destroy_actor can
    raise or return False (DestroyActors refuses while PIE runs); release_render_target2d can raise.
  - SceneCaptureToolset Capture / CaptureGameViewport answer with base64 PNG bytes, nothing, malformed base64
    (garbage, odd length, a valid PNG wrapped in punctuation), an image that is neither text nor a dict, or bytes
    that are not a complete PNG.
Besides: stage folders moved away and replaced (by a folder or a junction) before clean-up, freeze or publish,
between two attempts of a move retried while a reader holds a file, and while a late-shot watch runs; a folder
identity that cannot be read; targets that name a folder; a target whose state cannot be read; PermissionError on
the slot for a moment; the access list of a published file (Windows; run it with Python 3.13 or later, where
tempfile.mkdtemp would differ).
Every file that exists before a call is stamped (SHA-256 and mtime) and every absent one must stay absent; folder
listings must hold nothing but the targets; Slate post-tick callbacks are counted.

Each case declares its checks up front: an exception fails the first check not yet made and lists the rest as not
run (capture_fixtures.Results), so the totals always cover every check, on any revision of vibeue.py.
"""

import asyncio
import base64
import errno
import importlib.util
import inspect
import json
import os
import re
import shutil
import stat
import struct
import subprocess
import sys
import tempfile
import time
import tracemalloc
import types
import zlib

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, HERE)
from capture_fixtures import (SIGNATURE, Results, chunk, error_text, ihdr, listing, make_old, marker,  # noqa: E402
                              png, png_size, stamp)

VIBEUE_PY = os.path.normpath(os.path.join(HERE, "..", "..", "Content", "Python", "vibeue.py"))
R = Results()
STAGE = ".vibeue-stage-"


def _png_no_idat(width, height):
    return SIGNATURE + ihdr(width, height) + chunk(b"IEND", b"")


def _png_bad_crc(width, height):
    data = bytearray(png(width, height, "bad crc"))
    data[data.find(b"IDAT") + 8] ^= 0xFF            # one byte of the compressed data: the CRC no longer matches
    return bytes(data)


def _png_bad_text_crc(width, height):
    data = bytearray(png(width, height, "bad text crc"))
    at = data.find(b"tEXt")
    length = struct.unpack(">I", bytes(data[at - 4:at]))[0]
    data[at + 4 + length] ^= 0xFF                   # the first byte of the tEXt chunk's CRC
    return bytes(data)


def _png_dup_ihdr(width, height):
    """A second IHDR (128 x 128) right after the first: one decoder could read a 128 x 128 image."""
    good = png(width, height, "dup ihdr")
    return good[:33] + ihdr(128, 128) + good[33:]


def _png_idat_split_by_text(width, height):
    """The image data in two IDAT chunks with a tEXt chunk between them (IDATs must be consecutive)."""
    data = zlib.compress(b"".join(b"\x00" + b"\x80" * (width * 3) for _ in range(height)))
    return (SIGNATURE + ihdr(width, height) + chunk(b"IDAT", data[:5]) + chunk(b"tEXt", b"k\x00v")
            + chunk(b"IDAT", data[5:]) + chunk(b"IEND", b""))


def _png_unknown_critical(width, height):
    good = png(width, height, "critical")
    return good[:33] + chunk(b"ABCD", b"X") + good[33:]


def _png_iend_data(width, height):
    return png(width, height, "iend")[:-12] + chunk(b"IEND", b"x")


def _png_with(width, height, kind, body):
    """A good PNG with one more chunk (correct CRC) right after IHDR."""
    good = png(width, height, "with " + repr(kind))
    return good[:33] + chunk(kind, body) + good[33:]


def _png_fake_ihdr(width, height):
    """IHDR's 13 bytes under another chunk kind (with a correct CRC), first; the real IHDR nowhere."""
    good = png(width, height, "fake ihdr")
    return good[:8] + chunk(b"iHDR", good[16:29]) + good[33:]


def _png_ihdr_not_first(width, height):
    good = png(width, height, "late ihdr")
    text_at, idat_at = good.find(b"tEXt") - 4, good.find(b"IDAT") - 4
    return good[:8] + good[text_at:idat_at] + good[8:text_at] + good[idat_at:]


# --- Stand-in unreal ----------------------------------------------------------------------------------------------

class _AnyMeta(type):
    def __getattr__(cls, name):
        if name.startswith("__"):
            raise AttributeError(name)
        return name


class _Engine(object):
    """What the stand-in engine did, and what its next calls should do."""

    def __init__(self):
        self.reset()

    def reset(self):
        self.shots = []          # HighResShot modes, one per call; "ok" when empty
        self.captures = []       # Capture / CaptureGameViewport modes, one per call
        self.exports = []        # export_render_target modes
        self.raises = set()      # "readback", "destroy", "release", "register", "close"
        self.readback = "ok"     # "none": read_render_target returns None; "empty": []
        self.destroyed = True    # what destroy_actor returns
        self.chdir_to = None     # CaptureGameViewport changes the working folder to this
        self.again = None        # (path, bytes) HighResShot writes again at the next tool call
        self.intruder = None     # the file someone else creates while HighResShot runs ("intruder")
        self.shot_paths = []     # every file name HighResShot was given
        self.console = []        # console commands run
        self.tools = []          # (toolset, tool) called
        self.imports = []        # images loaded with import_file_as_texture2d
        self.events = []         # camera / gate calls
        self.warnings = []       # unreal.log_warning texts
        self.spawned = 0
        self.callbacks = {}      # slate post-tick handle id -> (handle, callback)
        self.issued = {}         # id -> every handle handed out (kept alive, so ids are not reused)
        self.unregisters = 0     # unregister calls with a handle that was handed out (stale ones included)
        self.frame = 0


ENGINE = _Engine()


class _Unreal(types.ModuleType):
    def __init__(self):
        super().__init__("unreal")

        class Vector(object):
            def __init__(self, x=0.0, y=0.0, z=0.0):
                self.x, self.y, self.z = x, y, z

        self.Vector = Vector
        self.SystemLibrary = _SystemLibrary
        self.RenderingLibrary = _RenderingLibrary

    def log(self, text):
        pass

    def log_warning(self, text):
        ENGINE.warnings.append(text)

    def log_error(self, text):
        pass

    def load_object(self, outer, path):
        return None

    def get_editor_subsystem(self, cls):
        return _EditorSubsystem()

    def register_slate_post_tick_callback(self, callback):
        if "register" in ENGINE.raises:
            raise RuntimeError("injected: the callback could not be registered")
        handle = object()
        ENGINE.callbacks[id(handle)] = (handle, callback)
        ENGINE.issued[id(handle)] = handle
        return handle

    def unregister_slate_post_tick_callback(self, handle):
        if id(handle) in ENGINE.issued:
            ENGINE.unregisters += 1
        if id(handle) not in ENGINE.callbacks:
            raise TypeError("not a handle")      # as with Slate up: vibeue._slate_running() reads True
        del ENGINE.callbacks[id(handle)]

    def __getattr__(self, name):
        if name.startswith("_"):
            raise AttributeError(name)
        cls = _AnyMeta(name, (object,), {"__init__": lambda self, *a, **k: None})
        setattr(self, name, cls)
        return cls


def _tick_all(times=1):
    for _ in range(times):
        for _handle, callback in list(ENGINE.callbacks.values()):
            callback(0.016)


async def _drain(seconds):
    """Let the editor tick for `seconds`: Slate post-tick callbacks every 50 ms."""
    end = time.monotonic() + seconds
    while time.monotonic() < end:
        _tick_all()
        await asyncio.sleep(0.05)
    _tick_all()


def _engine_write(path, data):
    """FFileHelper::SaveArrayToFile: over whatever is there; a missing folder is created first."""
    os.makedirs(os.path.dirname(path), exist_ok=True)
    with open(path, "wb") as handle:
        handle.write(data)


class _SystemLibrary(object):
    @staticmethod
    def execute_console_command(world, command):
        ENGINE.console.append(command)
        if not command.startswith("HighResShot"):
            return
        size, rest = command.split()[1], command.split("filename=", 1)[1]
        width, height = (int(v) for v in size.split("x"))
        path = rest.strip().strip('"')
        path = path if os.path.splitext(path)[1] else path + ".png"
        ENGINE.shot_paths.append(os.path.normpath(path))
        mode = ENGINE.shots.pop(0) if ENGINE.shots else "ok"
        loop = asyncio.get_running_loop()
        if mode in ("ok", "intruder", "again"):
            _engine_write(path, png(width, height, "new shot"))
        if mode == "intruder":         # meanwhile someone else creates a target
            with open(ENGINE.intruder, "wb") as handle:
                handle.write(png(4, 4, "intruder"))
        elif mode == "again":          # the same request written once more, later, at a wrong size
            ENGINE.again = (path, png(9, 9, "written again"))
        elif mode == "wrong_size":
            _engine_write(path, png(width // 2, height, "new shot"))
        elif mode == "unfinished":
            _engine_write(path, png(width, height, "new shot")[:-20])
        elif mode == "no_idat":
            _engine_write(path, _png_no_idat(width, height))
        elif mode == "late":
            loop.call_later(0.3, _engine_write, path, png(width, height, "late shot"))
        elif mode == "late_twice":
            loop.call_later(0.3, _engine_write, path, png(width, height, "late shot"))
            loop.call_later(0.45, _engine_write, path, png(width, height, "late shot again"))
        # "nothing": no file

    @staticmethod
    def get_frame_count():
        ENGINE.frame += 1
        return ENGINE.frame

    @staticmethod
    def is_valid(obj):
        return obj is not None


class _Texture(object):
    def __init__(self, size):
        self.size = size

    def blueprint_get_size_x(self):
        return self.size[0]

    def blueprint_get_size_y(self):
        return self.size[1]


class _Target(object):
    def __init__(self, width, height):
        self.width, self.height = width, height

    def set_editor_property(self, *args):
        pass


class _Canvas(object):
    def draw_texture(self, *args):
        pass

    def draw_text(self, *args):
        pass


class _RenderingLibrary(object):
    @staticmethod
    def import_file_as_texture2d(world, path):
        ENGINE.imports.append(path)
        with open(path, "rb") as handle:
            head = handle.read(24)
        return _Texture(struct.unpack(">II", head[16:24]))

    @staticmethod
    def create_render_target2d(world, width, height, *args):
        return _Target(int(width), int(height))

    @staticmethod
    def begin_draw_canvas_to_render_target(world, target):
        return _Canvas(), None, object()

    @staticmethod
    def end_draw_canvas_to_render_target(world, context):
        pass

    @staticmethod
    def release_render_target2d(target):
        if "release" in ENGINE.raises:
            raise RuntimeError("injected: release failed")

    @staticmethod
    def read_render_target(world, target, normalize):
        if "readback" in ENGINE.raises:
            raise RuntimeError("injected: readback failed")
        if ENGINE.readback == "none":
            return None
        if ENGINE.readback == "empty":
            return []
        return [types.SimpleNamespace(r=100, g=100, b=100)] * 64

    @staticmethod
    def export_render_target(world, target, folder, name):
        mode = ENGINE.exports.pop(0) if ENGINE.exports else "ok"
        width = target.width // 2 if mode == "wrong_size" else target.width
        data = png(width, target.height, "new export") + b"\x00" * 64 if mode in ("ok", "wrong_size") else b""
        _engine_write(os.path.join(folder, name), data)      # created before encoding: empty when that fails


class _Component(object):
    def set_editor_property(self, *args):
        pass

    def get_editor_property(self, name):
        return _Component()

    def capture_scene(self):
        pass


class _Actor(object):
    capture_component2d = _Component()


class _World(object):
    def get_path_name(self):
        return "/Temp/World"


class _EditorSubsystem(object):
    def get_editor_world(self):
        return _World()

    def spawn_actor_from_class(self, cls, location, rotation, transient=False):
        ENGINE.spawned += 1
        return _Actor()

    def destroy_actor(self, actor):
        if "destroy" in ENGINE.raises:
            raise RuntimeError("injected: destroy failed")
        return ENGINE.destroyed


def _load_vibeue():
    stand_in = _Unreal()
    real = sys.modules.get("unreal")
    sys.modules["unreal"] = stand_in
    try:
        spec = importlib.util.spec_from_file_location("vibeue_no_clobber_under_test", VIBEUE_PY)
        module = importlib.util.module_from_spec(spec)
        spec.loader.exec_module(module)
    finally:
        if real is None:
            del sys.modules["unreal"]
        else:
            sys.modules["unreal"] = real
    return module


# --- Fakes for what capture_poses needs from a running game -------------------------------------------------------

_REAL = {}
POSE = ((0, 0, 100), 0, -10)
POSES = [("pose_a", POSE), ("pose_b", ((5, 5, 100), 90, -5))]
NAMES = ["pose_a.png", "pose_a_BaseColor.png", "pose_b.png", "pose_b_BaseColor.png"]
SIZE = (64, 36)


def _install(vibeue, pie=True, shot_timeout=0.2):
    """Replace the camera, gate, cvars and PIE checks; keep the real _highres_shot (with a short timeout) and
    _buffer_capture, whose engine calls the stand-in answers."""

    class Gate(object):
        def __init__(self, *args, **kwargs):
            pass

        def enter(self):
            ENGINE.events.append("gate")

        def exit(self):
            ENGINE.events.append("gate_exit")

    class Camera(object):
        def __init__(self, world, hide_ui=True):
            pass

        def open(self):
            ENGINE.events.append("open")

        def set_pose(self, name, pose):
            return vibeue._parse_pose(name, pose)

        def close(self):
            ENGINE.events.append("close")
            if "close" in ENGINE.raises:
                raise RuntimeError("injected: camera close failed")
            return []

    class Cvars(object):
        def __init__(self, world):
            pass

        def set(self, name, *args, **kwargs):
            ENGINE.events.append("cvar " + name)

        def restore(self, world):
            return []

    async def tool(toolset, tool, args):
        ENGINE.tools.append((toolset, tool))
        if ENGINE.again:                  # the engine writes an earlier request again, during this await
            _engine_write(*ENGINE.again)
            ENGINE.again = None
        mode = ENGINE.captures.pop(0) if ENGINE.captures else "ok"
        if mode == "bad_b64":
            return {"image": {"data": "iVBORw0KGgo!!not base64"}}
        if mode == "b64_odd":
            return {"image": {"data": "iVBORw0KG"}}
        if mode == "b64_wrapped":       # a valid PNG inside punctuation: lenient decoding would accept it
            return {"image": {"data": "!!" + base64.b64encode(png(40, 20, "wrapped")).decode() + "!!"}}
        if mode == "image_int":
            return {"image": 12345}
        if tool == "Capture":
            width, height = args["options"]["width"], args["options"]["height"]
            if mode == "empty":
                return {"warnings": ["no image"]}
            if mode == "wrong_size":
                width = width // 2
            return {"image": {"data": base64.b64encode(png(width, height, "buffer " + args["mode"])).decode()}}
        if tool == "CaptureGameViewport":
            data = {"not_png": b"GIF89a this is not a png", "no_idat": _png_no_idat(40, 20),
                    "bad_crc": _png_bad_crc(40, 20), "ihdr_late": _png_ihdr_not_first(40, 20),
                    "zero_idat": png(40, 20, "zero idat", idat=b""),
                    "short_idat": png(40, 20, "short", idat=zlib.compress(b"abc")),
                    "dup_ihdr": _png_dup_ihdr(8, 8), "idat_text": _png_idat_split_by_text(8, 8),
                    "critical": _png_unknown_critical(8, 8),
                    "iend_data": _png_iend_data(8, 8), "bad_type": _png_with(8, 8, b"a\x00AA", b"x"),
                    "bad_phys": _png_with(8, 8, b"pHYs", b"x")}.get(mode, png(40, 20, "game"))
            if ENGINE.chdir_to:
                os.chdir(ENGINE.chdir_to)
            return {"image": {"data": base64.b64encode(data).decode()}}
        raise AssertionError("unexpected tool " + tool)

    world = _World()
    vibeue.GateSession, vibeue.PoseCamera, vibeue._CvarBracket = Gate, Camera, Cvars
    vibeue.game_world = lambda: world if pie else None
    vibeue._pie_running = lambda: pie
    vibeue.exec_tool_await = tool
    real_shot = _REAL["_highres_shot"]

    async def shot(world, path, width, height, timeout_s=30.0):
        return await real_shot(world, path, width, height, timeout_s=shot_timeout)

    vibeue._highres_shot = shot
    return world


async def _attempt(make):
    """Await make(); (result, None) or (None, the exception). A lambda, so a refused keyword is recorded too."""
    try:
        return await make(), None
    except Exception as exc:          # the checks compare the type and the text
        return None, exc


def _attempt_sync(make):
    try:
        return make(), None
    except Exception as exc:
        return None, exc


def _poses(vibeue, folder, **kwargs):
    return lambda: vibeue.capture_poses(POSES, folder, size=SIZE, settle=kwargs.pop("settle", 0),
                                        buffers=("BaseColor",), **kwargs)


def _case_folder(root, name, old_count):
    """A new folder with old files at the first `old_count` targets; returns (folder, targets)."""
    folder = os.path.join(root, name)
    targets = [os.path.join(folder, n) for n in NAMES]
    os.makedirs(folder)
    for path in targets[:old_count]:
        make_old(path, "old " + os.path.basename(path))
    return folder, targets


def _stage_folders(folder):
    return [n for n in (listing(folder) or []) if n.startswith(STAGE)]


def _given_names_staged(folder):
    """Whether every name HighResShot was given lies in a .vibeue-stage-* folder directly inside `folder`."""
    return [os.path.dirname(os.path.dirname(p)) == os.path.normpath(folder)
            and os.path.basename(os.path.dirname(p)).startswith(STAGE) for p in ENGINE.shot_paths]


def _says_written(text, written):
    """Whether an error text says exactly these targets were written."""
    return "written: {};".format(", ".join(written) or "none") in text


def _says_failed(text, failed, after):
    """Whether an error text names the target that could not be written and every one after it."""
    return "could not write {} ".format(failed) in text and all(t in text for t in after)


def _slot_names():
    """Whether each name HighResShot was given is <index>.vibeue-tmp (no extension an importer handles)."""
    return [re.fullmatch(r"\d+\.vibeue-tmp", os.path.basename(p)) is not None for p in ENGINE.shot_paths]


def _acl(path):
    """The access entries icacls lists for path (Windows), without the path itself."""
    lines = subprocess.run(["icacls", path], capture_output=True, text=True).stdout.splitlines()
    if not lines:
        return None
    entries = [lines[0][len(path):].strip()]
    for line in lines[1:]:
        if not line.strip():
            break
        entries.append(line.strip())
    return entries


def _refuse_rmdir(path):
    raise PermissionError(errno.EACCES, "injected: the folder is in use", path)


class _Proxy(object):
    """Forwards every attribute to `real` except the ones given."""

    def __init__(self, real, **override):
        self._real, self._override = real, override

    def __getattr__(self, name):
        return self._override[name] if name in self._override else getattr(self._real, name)


# --- 1. success ---------------------------------------------------------------------------------------------------

async def success_cases(vibeue, root):
    with R.case("1 success", "no exception", "the documented paths, in order",
                "every target is a complete PNG of the size, holding the new image",
                "HighResShot was given only names inside a .vibeue-stage- folder of the target folder",
                "HighResShot was given only <index>.vibeue-tmp names", "nothing left but the targets",
                "no tick callback") as case:
        ENGINE.reset()
        _install(vibeue)
        folder, targets = _case_folder(root, "success", 4)
        paths, exc = await _attempt(_poses(vibeue, folder))
        case.check("no exception", None, error_text(exc))
        case.check("the documented paths, in order", targets, paths)
        case.check("every target is a complete PNG of the size, holding the new image",
                   [(SIZE, "new shot"), (SIZE, "buffer BaseColor")] * 2, [(png_size(p), marker(p)) for p in targets])
        case.check("HighResShot was given only names inside a .vibeue-stage- folder of the target folder",
                   [True, True], _given_names_staged(folder))
        case.check("HighResShot was given only <index>.vibeue-tmp names", [True, True], _slot_names())
        case.check("nothing left but the targets", NAMES, listing(folder))
        case.check("no tick callback", 0, len(ENGINE.callbacks))
    with R.case("1 fresh folder", "four new PNGs, nothing else") as case:
        ENGINE.reset()
        _install(vibeue)
        fresh = os.path.join(root, "fresh")
        _, exc = await _attempt(_poses(vibeue, fresh))
        case.check("four new PNGs, nothing else", (None, [SIZE] * 4, NAMES),
                   (error_text(exc), [png_size(os.path.join(fresh, n)) for n in NAMES], listing(fresh)))


# --- 2. failures --------------------------------------------------------------------------------------------------

FAILURES = [
    # (label, HighResShot modes, Capture modes, what the message must contain, whether a shot is still pending)
    ("the second shot writes nothing", ["ok", "nothing"], ["ok"], "wrote no PNG", True),
    ("the first shot never finishes its PNG", ["unfinished"], [], "wrote no PNG", True),
    ("the second shot has the wrong size", ["ok", "wrong_size"], ["ok"], "32x36", False),
    ("the first shot has no image data (IHDR + IEND only)", ["no_idat"], [], "complete PNG", False),
    ("the second buffer comes back empty", ["ok", "ok"], ["ok", "empty"], "came back empty", False),
    ("the first buffer has the wrong size", ["ok"], ["wrong_size"], "32x36", False),
    ("the first buffer is malformed base64", ["ok"], ["bad_b64"], "base64", False),
    ("the first buffer is a valid PNG wrapped in punctuation", ["ok"], ["b64_wrapped"], "base64", False),
]


async def failure_cases(vibeue, root):
    for index, (label, shots, captures, words, pending) in enumerate(FAILURES):
        names = ["PoseCaptureError saying why", "old files untouched, absent targets still absent",
                 "camera closed and gate left", "a watch only while a shot is pending"]
        names += ["the watch ends, nothing left but the old files"] if pending else ["nothing left but the old files"]
        with R.case("2 " + label, *names) as case:
            ENGINE.reset()
            ENGINE.shots, ENGINE.captures = list(shots), list(captures)
            _install(vibeue)
            folder, targets = _case_folder(root, "fail{}".format(index), 2)
            before = stamp(targets)
            _, exc = await _attempt(_poses(vibeue, folder))
            case.check("PoseCaptureError saying why", (vibeue.PoseCaptureError, True), (type(exc), words in str(exc)))
            case.check("old files untouched, absent targets still absent", before, stamp(targets))
            case.check("camera closed and gate left", True, "close" in ENGINE.events and "gate_exit" in ENGINE.events)
            case.check("a watch only while a shot is pending", 1 if pending else 0, len(ENGINE.callbacks))
            if pending:
                await _drain(vibeue._LATE_TEMP_S + 0.3)
                case.check("the watch ends, nothing left but the old files", (0, NAMES[:2]),
                           (len(ENGINE.callbacks), listing(folder)))
            else:
                case.check("nothing left but the old files", NAMES[:2], listing(folder))

    for mode in ("late", "late_twice"):
        with R.case("2 a shot written after the wait gave up ({})".format(mode),
                    "PoseCaptureError, watched, the private folder kept meanwhile",
                    "old files untouched once it has arrived", "nothing left but the old files",
                    "the watch ends after the last write", "a tick queued before the end does nothing",
                    "a tick queued before the end leaves someone else's file at the freed name alone") as case:
            ENGINE.reset()
            ENGINE.shots = [mode]
            _install(vibeue, shot_timeout=0.1)
            folder, targets = _case_folder(root, mode, 2)
            before = stamp(targets)
            _, exc = await _attempt(_poses(vibeue, folder))
            case.check("PoseCaptureError, watched, the private folder kept meanwhile",
                       (vibeue.PoseCaptureError, 1, 1), (type(exc), len(ENGINE.callbacks), len(_stage_folders(folder))))
            stale = [callback for _handle, callback in ENGINE.callbacks.values()]
            await _drain(1.0)                 # the stand-in writes it 0.3 s (and 0.45 s) after the command
            case.check("old files untouched once it has arrived", before, stamp(targets))
            case.check("nothing left but the old files", NAMES[:2], listing(folder))
            case.check("the watch ends after the last write", (0, 0, 1),
                       (len(ENGINE.callbacks), len(vibeue._LATE_WATCHES), ENGINE.unregisters))
            # The name the engine was given is free again and someone else's file appears there (a later call's,
            # say); then the stale tick runs.
            theirs = ENGINE.shot_paths[0]
            made = not os.path.isdir(os.path.dirname(theirs))
            os.makedirs(os.path.dirname(theirs), exist_ok=True)
            with open(theirs, "wb") as handle:
                handle.write(png(8, 8, "someone else's"))
            for callback in stale:
                callback(0.016)
            case.check("a tick queued before the end does nothing", 1, ENGINE.unregisters)
            case.check("a tick queued before the end leaves someone else's file at the freed name alone",
                       "someone else's", marker(theirs))
            if os.path.exists(theirs):
                os.remove(theirs)
            if made:
                os.rmdir(os.path.dirname(theirs))

    with R.case("2 a watch that cannot be registered", "the capture's own PoseCaptureError",
                "camera closed, gate left, old files untouched", "nothing left but the old files") as case:
        ENGINE.reset()
        ENGINE.shots = ["nothing"]
        ENGINE.raises = {"register"}
        _install(vibeue)
        folder, targets = _case_folder(root, "noregister", 2)
        before = stamp(targets)
        _, exc = await _attempt(_poses(vibeue, folder))
        case.check("the capture's own PoseCaptureError", (vibeue.PoseCaptureError, True),
                   (type(exc), "wrote no PNG" in str(exc)))
        case.check("camera closed, gate left, old files untouched", (True, True, before),
                   ("close" in ENGINE.events, "gate_exit" in ENGINE.events, stamp(targets)))
        case.check("nothing left but the old files", NAMES[:2], listing(folder))

    # Files of others beside the targets, named like what a call writes, and another call's stage folder.
    with R.case("2 files of others in the folder", "a failed run and a good run leave them all as they were",
                "and leave no folder of their own") as case:
        ENGINE.reset()
        ENGINE.shots = ["nothing"]
        _install(vibeue)
        folder, targets = _case_folder(root, "others", 0)
        theirs = [os.path.join(folder, n) for n in ("0-pose_a.png", "0.frozen", "pose_a.0123abcd.vibeue-tmp.png",
                                                    "pose_a.0123abcd.vibeue-tmp.EXR")]
        other_stage = os.path.join(folder, STAGE + "notours")
        theirs.append(os.path.join(other_stage, "0-pose_a.png"))
        for path in theirs:
            make_old(path, "theirs")
        before = stamp(theirs)
        await _attempt(_poses(vibeue, folder))
        await _drain(vibeue._LATE_TEMP_S + 0.3)
        ENGINE.shots = []
        await _attempt(_poses(vibeue, folder))
        case.check("a failed run and a good run leave them all as they were", before, stamp(theirs))
        case.check("and leave no folder of their own", [os.path.basename(other_stage)], _stage_folders(folder))


# --- 3. an image written again after it was checked ---------------------------------------------------------------

async def written_again_cases(vibeue, root):
    with R.case("3 the engine writes a checked shot again during the next buffer capture",
                "no exception", "the target holds the checked image, not the later write",
                "nothing left but the targets") as case:
        ENGINE.reset()
        ENGINE.shots = ["again", "ok"]
        _install(vibeue)
        folder, targets = _case_folder(root, "again", 4)
        _, exc = await _attempt(_poses(vibeue, folder))
        case.check("no exception", None, error_text(exc))
        case.check("the target holds the checked image, not the later write", (SIZE, "new shot"),
                   (png_size(targets[0]), marker(targets[0])))
        case.check("nothing left but the targets", NAMES, listing(folder))


# --- 4. publication -----------------------------------------------------------------------------------------------

async def publish_cases(vibeue, root):
    names = ["PoseCaptureError naming written, failed and not attempted", "the targets before it hold the new image",
             "the target that could not be written and the one after it keep their bytes",
             "nothing left but the targets"]
    with R.case("4 a target that cannot be replaced (read-only, Windows)", *names) as case:
        if os.name == "nt":           # a read-only file does not stop a rename on POSIX: recorded as not run
            ENGINE.reset()
            _install(vibeue)
            folder, targets = _case_folder(root, "readonly", 4)
            os.chmod(targets[2], stat.S_IREAD)
            try:
                before = stamp(targets[2:])
                _, exc = await _attempt(_poses(vibeue, folder))
                text = str(exc)
                case.check(names[0], (vibeue.PoseCaptureError, True, True),
                           (type(exc), _says_written(text, targets[:2]), _says_failed(text, targets[2], targets[3:])))
                case.check(names[1], ["new shot", "buffer BaseColor"], [marker(p) for p in targets[:2]])
                case.check(names[2], before, stamp(targets[2:]))
                case.check(names[3], NAMES, listing(folder))
            finally:
                os.chmod(targets[2], stat.S_IREAD | stat.S_IWRITE)

    with R.case("4 the private folder cannot be removed at the end", "the call succeeds and writes every target",
                "the folder is kept, then a watch removes it once it can") as case:
        ENGINE.reset()
        _install(vibeue)
        folder, targets = _case_folder(root, "stuck", 0)
        real = vibeue.os
        vibeue.os = _Proxy(os, rmdir=_refuse_rmdir)
        try:
            paths, exc = await _attempt(_poses(vibeue, folder))
        finally:
            vibeue.os = real
        case.check("the call succeeds and writes every target", (None, targets, [SIZE] * 4),
                   (error_text(exc), paths, [png_size(p) for p in targets]))
        kept = len(_stage_folders(folder))
        await _drain(vibeue._LATE_TEMP_S + 0.3)
        case.check("the folder is kept, then a watch removes it once it can", (1, [], 0),
                   (kept, _stage_folders(folder), len(ENGINE.callbacks)))


# --- 5. overwrite=False -------------------------------------------------------------------------------------------

async def refuse_cases(vibeue, root):
    with R.case("5 overwrite=False with existing targets", "FileExistsError naming exactly the existing targets",
                "nothing ran (no camera, gate, cvar, console command or tool call)",
                "every target as it was, nothing created") as case:
        ENGINE.reset()
        _install(vibeue)
        folder = os.path.join(root, "refuse")
        targets = [os.path.join(folder, n) for n in NAMES]
        make_old(targets[0], "old a")
        make_old(targets[3], "old b buffer")
        before = stamp(targets)
        _, exc = await _attempt(_poses(vibeue, folder, overwrite=False))
        case.check("FileExistsError naming exactly the existing targets", (FileExistsError, [True, False, False, True]),
                   (type(exc), [p in str(exc) for p in targets]))
        case.check("nothing ran (no camera, gate, cvar, console command or tool call)", ([], [], []),
                   (ENGINE.events, ENGINE.console, ENGINE.tools))
        case.check("every target as it was, nothing created", (before, [NAMES[0], NAMES[3]]),
                   (stamp(targets), listing(folder)))

    with R.case("5 overwrite=False", "on a fresh folder: captures", "with a name collision: the collision first",
                "without PIE: the refusal first") as case:
        ENGINE.reset()
        _install(vibeue)
        fresh = os.path.join(root, "refuse_fresh")
        _, exc = await _attempt(_poses(vibeue, fresh, overwrite=False))
        case.check("on a fresh folder: captures", (None, [SIZE] * 4, NAMES),
                   (error_text(exc), [png_size(os.path.join(fresh, n)) for n in NAMES], listing(fresh)))
        clash = os.path.join(root, "refuse_clash")
        make_old(os.path.join(clash, "ridge.png"), "old ridge")
        _, exc = await _attempt(lambda: vibeue.capture_poses([("Ridge", POSE), ("ridge", POSE)], clash, settle=0,
                                                             overwrite=False))
        case.check("with a name collision: the collision first", ValueError, type(exc))
        _install(vibeue, pie=False)
        _, exc = await _attempt(_poses(vibeue, os.path.join(root, "refuse"), overwrite=False))
        case.check("without PIE: the refusal first", FileExistsError, type(exc))

    with R.case("5 overwrite=False, the third target created during the run",
                "PoseCaptureError naming it, nothing written", "the intruder kept, the others still absent",
                "nothing left but the intruder", "no tick callback") as case:
        ENGINE.reset()
        ENGINE.shots = ["ok", "intruder"]
        _install(vibeue)
        late = os.path.join(root, "refuse_late")
        os.makedirs(late)
        targets = [os.path.join(late, n) for n in NAMES]
        ENGINE.intruder = targets[2]
        _, exc = await _attempt(_poses(vibeue, late, overwrite=False))
        case.check("PoseCaptureError naming it, nothing written", (vibeue.PoseCaptureError, True, True),
                   (type(exc), targets[2] in str(exc), "nothing was written" in str(exc)))
        case.check("the intruder kept, the others still absent", ("intruder", [None, None, None]),
                   (marker(targets[2]), [stamp([p])[p] for p in (targets[0], targets[1], targets[3])]))
        case.check("nothing left but the intruder", [NAMES[2]], listing(late))
        case.check("no tick callback", 0, len(ENGINE.callbacks))

    with R.case("5 overwrite=False, the second target created right before its own write",
                "PoseCaptureError naming written, failed and not attempted",
                "the intruder kept, the first written, the rest absent", "nothing left but those two") as case:
        ENGINE.reset()
        _install(vibeue)
        race = os.path.join(root, "refuse_race")
        os.makedirs(race)
        targets = [os.path.join(race, n) for n in NAMES]
        real_publish = vibeue._publish_new

        def publish(source, target, **kwargs):
            if target == targets[1]:
                with open(target, "wb") as handle:
                    handle.write(png(4, 4, "intruder"))
            return real_publish(source, target, **kwargs)

        vibeue._publish_new = publish
        try:
            _, exc = await _attempt(_poses(vibeue, race, overwrite=False))
        finally:
            vibeue._publish_new = real_publish
        text = str(exc)
        case.check("PoseCaptureError naming written, failed and not attempted", (vibeue.PoseCaptureError, True, True),
                   (type(exc), _says_written(text, targets[:1]), _says_failed(text, targets[1], targets[2:])))
        case.check("the intruder kept, the first written, the rest absent", ("intruder", "new shot", None, None),
                   (marker(targets[1]), marker(targets[0]), stamp([targets[2]])[targets[2]],
                    stamp([targets[3]])[targets[3]]))
        case.check("nothing left but those two", NAMES[:2], listing(race))


def _refuse_unlink(path):
    raise PermissionError(errno.EACCES, "injected: cannot remove", path)


async def unreadable_cases(vibeue, root):
    with R.case("5 overwrite=False, a target whose state cannot be read (lstat denied)",
                "the error comes out, nothing captured", "the file keeps its bytes") as case:
        ENGINE.reset()
        world = _install(vibeue)
        target = os.path.join(root, "unreadable", "hud.png")
        make_old(target, "old hud")
        before = stamp([target])

        def lstat(path, *args, **kwargs):
            if os.path.abspath(path) == target:
                raise PermissionError(errno.EACCES, "injected: access denied", path)
            return os.lstat(path, *args, **kwargs)

        real = vibeue.os
        vibeue.os = _Proxy(os, lstat=lstat)
        try:
            _, exc = await _attempt(lambda: vibeue.capture_game(target, max_res=40, world=world, overwrite=False))
        finally:
            vibeue.os = real
        case.check("the error comes out, nothing captured", (PermissionError, []), (type(exc), ENGINE.tools))
        case.check("the file keeps its bytes", before, stamp([target]))


# --- 6. POSIX publication without replacing (simulated: os.name "posix", os.link as given) ------------------------

async def posix_cases(vibeue, root):
    def posix(link):
        renames = []

        def rename(source, target):
            renames.append(target)
            return os.rename(source, target)

        return _Proxy(os, name="posix", link=link, rename=rename), renames

    async def run(folder, link):
        fake, renames = posix(link)
        real = vibeue.os
        vibeue.os = fake
        try:
            result = await _attempt(_poses(vibeue, folder, overwrite=False))
        finally:
            vibeue.os = real
        return result, renames

    with R.case("6 POSIX, hard links work", "every target written by a link, none by a rename",
                "each holds the new image", "nothing left but the targets") as case:
        ENGINE.reset()
        _install(vibeue)
        folder = os.path.join(root, "posix_ok")
        targets = [os.path.join(folder, n) for n in NAMES]
        (paths, exc), renames = await run(folder, os.link)
        case.check("every target written by a link, none by a rename", (None, []),
                   (error_text(exc), [t for t in renames if t in targets]))
        case.check("each holds the new image", ["new shot", "buffer BaseColor"] * 2, [marker(p) for p in targets])
        case.check("nothing left but the targets", NAMES, listing(folder))

    with R.case("6 POSIX, links work but a linked source cannot be removed", "the call succeeds, every target written",
                "nothing outside the call's stage folder but the targets") as case:
        ENGINE.reset()
        _install(vibeue)
        folder = os.path.join(root, "posix_unlink")
        targets = [os.path.join(folder, n) for n in NAMES]
        fake, _renames = posix(os.link)
        fake._override["unlink"] = fake._override["remove"] = _refuse_unlink
        real = vibeue.os
        vibeue.os = fake
        try:
            paths, exc = await _attempt(_poses(vibeue, folder, overwrite=False))
        finally:
            vibeue.os = real
        case.check("the call succeeds, every target written", (None, ["new shot", "buffer BaseColor"] * 2),
                   (error_text(exc), [marker(p) for p in targets]))
        case.check("nothing outside the call's stage folder but the targets", NAMES,
                   [n for n in listing(folder) if not n.startswith(STAGE)])

    with R.case("6 POSIX, the file system has no hard links", "PoseCaptureError naming the first target, written: none",
                "no target written, no rename onto one", "nothing left") as case:
        ENGINE.reset()
        _install(vibeue)
        folder = os.path.join(root, "posix_nolink")
        targets = [os.path.join(folder, n) for n in NAMES]

        def no_link(source, target):
            raise OSError(errno.EPERM, "hard links not supported")

        (_, exc), renames = await run(folder, no_link)
        case.check("PoseCaptureError naming the first target, written: none", (vibeue.PoseCaptureError, True, True),
                   (type(exc), _says_written(str(exc), []), _says_failed(str(exc), targets[0], targets[1:])))
        case.check("no target written, no rename onto one", ([None] * 4, []),
                   (list(stamp(targets).values()), [t for t in renames if t in targets]))
        case.check("nothing left", [], listing(folder))

    with R.case("6 POSIX, the second target created right before its link", "PoseCaptureError naming it",
                "the intruder kept, the first written, the rest absent") as case:
        ENGINE.reset()
        _install(vibeue)
        folder = os.path.join(root, "posix_race")
        targets = [os.path.join(folder, n) for n in NAMES]

        def link(source, target):
            if target == targets[1]:
                with open(target, "wb") as handle:
                    handle.write(png(4, 4, "intruder"))
            return os.link(source, target)

        (_, exc), _renames = await run(folder, link)
        case.check("PoseCaptureError naming it", (vibeue.PoseCaptureError, True),
                   (type(exc), _says_failed(str(exc), targets[1], targets[2:])))
        case.check("the intruder kept, the first written, the rest absent", ("intruder", "new shot", None, None),
                   (marker(targets[1]), marker(targets[0]), marker(targets[2]), marker(targets[3])))


# --- 7. capture_game ----------------------------------------------------------------------------------------------

async def game_cases(vibeue, root):
    folder = os.path.join(root, "game")
    target = os.path.join(folder, "hud.png")
    world = _World()
    with R.case("7 capture_game", "replaces an existing PNG and returns the path") as case:
        ENGINE.reset()
        world = _install(vibeue)
        make_old(target, "old hud")
        result, exc = await _attempt(lambda: vibeue.capture_game(target, max_res=40, world=world))
        case.check("replaces an existing PNG and returns the path", (None, target, "game", ["hud.png"]),
                   (error_text(exc), result, marker(target), listing(folder)))

    for mode, words in (("not_png", "not a PNG"), ("no_idat", "no image data"), ("bad_crc", "a bad CRC"),
                        ("ihdr_late", "IHDR not the first chunk"), ("bad_b64", "malformed base64"),
                        ("zero_idat", "an IDAT of zero bytes"), ("short_idat", "an IDAT too short for the size"),
                        ("dup_ihdr", "a second IHDR claiming 128x128 in an 8x8 PNG"),
                        ("idat_text", "the IDAT split by a tEXt chunk"), ("critical", "an unknown critical chunk"),
                        ("iend_data", "an IEND that holds data"),
                        ("bad_type", "a chunk type b'a\\x00AA'"), ("bad_phys", "a pHYs chunk of 1 byte")):
        with R.case("7 capture_game, " + words, "RuntimeError, the old PNG keeps its bytes, nothing else left") as case:
            ENGINE.reset()
            _install(vibeue)
            ENGINE.captures = [mode]
            make_old(target, "old hud")
            before = stamp([target])
            _, exc = await _attempt(lambda: vibeue.capture_game(target, max_res=40, world=world))
            case.check("RuntimeError, the old PNG keeps its bytes, nothing else left",
                       (RuntimeError, before, ["hud.png"]), (type(exc), stamp([target]), listing(folder)))

    for mode, words in (("b64_odd", "odd-length base64"), ("b64_wrapped", "a valid PNG wrapped in punctuation"),
                        ("image_int", "an image that is neither text nor a dict")):
        with R.case("7 capture_game, " + words, "RuntimeError saying base64", "the old PNG keeps its bytes, nothing "
                    "else left", "into a new folder: no folder made") as case:
            ENGINE.reset()
            _install(vibeue)
            ENGINE.captures = [mode, mode]
            make_old(target, "old hud")
            before = stamp([target])
            _, exc = await _attempt(lambda: vibeue.capture_game(target, max_res=40, world=world))
            case.check("RuntimeError saying base64", (RuntimeError, True), (type(exc), "base64" in str(exc)))
            case.check("the old PNG keeps its bytes, nothing else left", (before, ["hud.png"]),
                       (stamp([target]), listing(folder)))
            fresh = os.path.join(root, "game_b64_" + mode)
            await _attempt(lambda: vibeue.capture_game(os.path.join(fresh, "hud.png"), max_res=40, world=world))
            case.check("into a new folder: no folder made", None, listing(fresh))

    with R.case("7 capture_game to a 255-character file name", "written, nothing else left") as case:
        ENGINE.reset()
        _install(vibeue)
        long_name = os.path.join(root, "game_long", "x" * 251 + ".png")
        _, exc = await _attempt(lambda: vibeue.capture_game(long_name, max_res=40, world=world))
        case.check("written, nothing else left", (None, "game", [os.path.basename(long_name)]),
                   (error_text(exc), marker(long_name), listing(os.path.dirname(long_name))))

    with R.case("7 capture_game overwrite=False", "FileExistsError naming the file, before the tool call",
                "the old PNG keeps its bytes", "on a new path: writes it") as case:
        ENGINE.reset()
        _install(vibeue)
        absent = os.path.join(root, "game_new", "menu.png")
        before = stamp([target, absent])
        _, exc = await _attempt(lambda: vibeue.capture_game(target, max_res=40, world=world, overwrite=False))
        case.check("FileExistsError naming the file, before the tool call", (FileExistsError, True, []),
                   (type(exc), target in str(exc), ENGINE.tools))
        case.check("the old PNG keeps its bytes", before, stamp([target, absent]))
        _, exc = await _attempt(lambda: vibeue.capture_game(absent, max_res=40, world=world, overwrite=False))
        case.check("on a new path: writes it", (None, "game", ["menu.png"]),
                   (error_text(exc), marker(absent), listing(os.path.dirname(absent))))

    with R.case("7 capture_game, a relative path while the working folder changes during the capture",
                "written where the path pointed when the call started, nothing in the other folder",
                "returns the path as given") as case:
        here, there = os.path.join(root, "cwd_here"), os.path.join(root, "cwd_there")
        os.makedirs(here)
        os.makedirs(there)
        ENGINE.reset()
        _install(vibeue)
        ENGINE.chdir_to = there
        cwd = os.getcwd()
        os.chdir(here)
        try:
            given = os.path.join("rel", "hud.png")
            result, exc = await _attempt(lambda: vibeue.capture_game(given, max_res=40, world=world))
        finally:
            os.chdir(cwd)
        case.check("written where the path pointed when the call started, nothing in the other folder",
                   (None, "game", []), (error_text(exc), marker(os.path.join(here, "rel", "hud.png")), listing(there)))
        case.check("returns the path as given", given, result)

    with R.case("7 capture_game to a name without extension", "that exact name, a PNG, nothing else") as case:
        ENGINE.reset()
        _install(vibeue)
        noext = os.path.join(root, "game_noext", "hud")
        _, exc = await _attempt(lambda: vibeue.capture_game(noext, max_res=40, world=world))
        case.check("that exact name, a PNG, nothing else", (None, "game", ["hud"]),
                   (error_text(exc), marker(noext), listing(os.path.dirname(noext))))


# --- 8. contact_sheet ---------------------------------------------------------------------------------------------

def sheet_cases(vibeue, root):
    folder = os.path.join(root, "sheet_in")
    os.makedirs(folder)
    inputs = []
    for name in ("a", "b"):
        inputs.append(os.path.join(folder, name + ".png"))
        with open(inputs[-1], "wb") as handle:
            handle.write(png(16, 9, name))
    world = _World()
    vibeue._sheet_world = lambda: world
    folder = os.path.join(root, "sheet")
    out = os.path.join(folder, "sheet.png")
    with R.case("8 contact_sheet", "replaces an existing sheet with a complete PNG (junk after IEND cut off)") as case:
        ENGINE.reset()
        make_old(out, "old sheet")
        result, exc = _attempt_sync(lambda: vibeue.contact_sheet(inputs, out, tile_width=32))
        case.check("replaces an existing sheet with a complete PNG (junk after IEND cut off)",
                   (None, out, "new export", True, ["sheet.png"]),
                   (error_text(exc), result, marker(out), png_size(out) is not None, listing(folder)))

    for label, setup in (("an export that leaves an empty file", lambda: ENGINE.exports.append("empty")),
                         ("an export of the wrong size", lambda: ENGINE.exports.append("wrong_size")),
                         ("releasing the render target raises", lambda: ENGINE.raises.add("release"))):
        with R.case("8 contact_sheet, " + label,
                    "RuntimeError, the old sheet keeps its bytes, nothing else left") as case:
            ENGINE.reset()
            setup()
            make_old(out, "old sheet")
            before = stamp([out])
            _, exc = _attempt_sync(lambda: vibeue.contact_sheet(inputs, out, tile_width=32))
            case.check("RuntimeError, the old sheet keeps its bytes, nothing else left",
                       (RuntimeError, before, ["sheet.png"]), (type(exc), stamp([out]), listing(folder)))

    with R.case("8 contact_sheet overwrite=False",
                "FileExistsError naming the sheet, no image loaded, sheet kept") as case:
        ENGINE.reset()
        before = stamp([out])
        _, exc = _attempt_sync(lambda: vibeue.contact_sheet(inputs, out, tile_width=32, overwrite=False))
        case.check("FileExistsError naming the sheet, no image loaded, sheet kept", (FileExistsError, True, [], before),
                   (type(exc), out in str(exc), ENGINE.imports, stamp([out])))


# --- 9. capture_scene_warm ----------------------------------------------------------------------------------------

async def warm_cases(vibeue, root):
    folder = os.path.join(root, "warm")
    out = os.path.join(folder, "warm.png")

    def warm(**kwargs):
        return lambda: vibeue.capture_scene_warm((0, 0, 0), (0, 0, 0), out, 32, 18, warmup_frames=1, **kwargs)

    with R.case("9 capture_scene_warm", "replaces an existing PNG, reports the mean luma, nothing else left") as case:
        ENGINE.reset()
        make_old(out, "old warm")
        result, exc = await _attempt(warm())
        case.check("replaces an existing PNG, reports the mean luma, nothing else left",
                   (None, out, "new export", (32, 18), 100.0, ["warm.png"]),
                   (error_text(exc), result and result["path"], marker(out), png_size(out),
                    result and result["mean_luma"], listing(folder)))

    def setup(exports=(), raises=(), readback="ok", destroyed=True):
        def apply():
            ENGINE.exports, ENGINE.raises = list(exports), set(raises)
            ENGINE.readback, ENGINE.destroyed = readback, destroyed
        return apply

    for label, apply in (("an export that leaves an empty file", setup(exports=["empty"])),
                         ("the readback raises", setup(raises=["readback"])),
                         ("the readback fails without raising (None)", setup(readback="none")),
                         ("the readback returns nothing", setup(readback="empty")),
                         ("removing the actor raises after a good export", setup(raises=["destroy"])),
                         ("removing the actor fails without raising (False)", setup(destroyed=False))):
        with R.case("9 capture_scene_warm, " + label,
                    "RuntimeError, the old PNG keeps its bytes, nothing else left") as case:
            ENGINE.reset()
            apply()
            make_old(out, "old warm")
            before = stamp([out])
            _, exc = await _attempt(warm())
            case.check("RuntimeError, the old PNG keeps its bytes, nothing else left",
                       (RuntimeError, before, ["warm.png"]), (type(exc), stamp([out]), listing(folder)))

    with R.case("9 capture_scene_warm overwrite=False",
                "FileExistsError naming the file, no actor spawned, the old PNG kept") as case:
        ENGINE.reset()
        before = stamp([out])
        _, exc = await _attempt(warm(overwrite=False))
        case.check("FileExistsError naming the file, no actor spawned, the old PNG kept",
                   (FileExistsError, True, 0, before), (type(exc), out in str(exc), ENGINE.spawned, stamp([out])))

    with R.case("9 capture_poses, closing the camera raises", "the error comes out, old files keep their bytes",
                "nothing left but the old files") as case:
        ENGINE.reset()
        ENGINE.raises = {"close"}
        _install(vibeue)
        folder, targets = _case_folder(root, "close_raises", 4)
        before = stamp(targets)
        _, exc = await _attempt(_poses(vibeue, folder))
        case.check("the error comes out, old files keep their bytes", (RuntimeError, before),
                   (type(exc), stamp(targets)))
        case.check("nothing left but the old files", NAMES, listing(folder))


# --- 10. PNG validation -------------------------------------------------------------------------------------------

def _raw(width, height, channels, filter_byte=0, value=0x10):
    return b"".join(bytes([filter_byte]) + bytes([value]) * (width * channels) for _ in range(height))


def _png_bytes(header, idat_chunks):
    return SIGNATURE + header + b"".join(chunk(b"IDAT", d) for d in idat_chunks) + chunk(b"IEND", b"")


PNG_CASES = [
    # (label, bytes, what _png_complete must return)
    ("8-bit RGB", png(8, 4, "good"), (8, 4)),
    ("8-bit RGBA, what the engine writes", _png_bytes(ihdr(8, 4, 8, 6), [zlib.compress(_raw(8, 4, 4))]), (8, 4)),
    ("16-bit grey", _png_bytes(ihdr(8, 4, 16, 0), [zlib.compress(_raw(8, 4, 2))]), (8, 4)),
    ("the image data split over three IDAT chunks",
     _png_bytes(ihdr(8, 4), [zlib.compress(_raw(8, 4, 3))[a:b] for a, b in ((0, 5), (5, 9), (9, None))]), (8, 4)),
    ("image data that inflates past 1 MB", png(700, 600, "big"), (700, 600)),
    ("bytes after IEND", png(8, 4) + b"\x00" * 16, None),
    ("a bad CRC", _png_bad_crc(8, 4), None),
    ("a bad CRC on a chunk that is not image data", _png_bad_text_crc(8, 4), None),
    ("a first chunk laid out like IHDR but of another kind", _png_fake_ihdr(8, 4), None),
    ("a second IHDR claiming 128x128 in an 8x8 PNG", _png_dup_ihdr(8, 8), None),
    ("the IDAT split by a tEXt chunk", _png_idat_split_by_text(8, 8), None),
    ("an unknown critical chunk", _png_unknown_critical(8, 8), None),
    ("an IEND that holds data", _png_iend_data(8, 8), None),
    ("a suggested palette (PLTE) in an RGB image", png(8, 4)[:33] + chunk(b"PLTE", b"\x00\x00\x00") + png(8, 4)[33:],
     (8, 4)),
    ("a chunk type b'a\\x00AA' (not four ASCII letters)", _png_with(8, 4, b"a\x00AA", b"x"), None),
    ("a chunk type b'tEX1'", _png_with(8, 4, b"tEX1", b"x"), None),
    ("a pHYs chunk of 1 byte", _png_with(8, 4, b"pHYs", b"x"), None),
    ("a gAMA chunk of 5 bytes", _png_with(8, 4, b"gAMA", b"\x00" * 5), None),
    ("an sRGB chunk of 0 bytes", _png_with(8, 4, b"sRGB", b""), None),
    ("a cHRM chunk of 31 bytes", _png_with(8, 4, b"cHRM", b"\x00" * 31), None),
    ("a tIME chunk of 8 bytes", _png_with(8, 4, b"tIME", b"\x00" * 8), None),
    ("a PLTE of 4 bytes", _png_with(8, 4, b"PLTE", b"\x00" * 4), None),
    ("a PLTE of 257 entries", _png_with(8, 4, b"PLTE", b"\x00" * 771), None),
    ("pHYs 9, gAMA 4, sRGB 1, cHRM 32 and tIME 7 bytes, as the PNG specification fixes them",
     png(8, 4)[:33] + b"".join(chunk(k, b"\x00" * n) for k, n in ((b"pHYs", 9), (b"gAMA", 4), (b"sRGB", 1),
                                                                   (b"cHRM", 32), (b"tIME", 7))) + png(8, 4)[33:],
     (8, 4)),
    ("a zlib stream without its checksum", png(8, 4, idat=zlib.compress(_raw(8, 4, 3))[:-4]), None),
    ("IHDR not the first chunk", _png_ihdr_not_first(8, 4), None),
    ("no IDAT", _png_no_idat(8, 4), None),
    ("an IDAT of zero bytes", png(8, 4, idat=b""), None),
    ("an IDAT of garbage", png(8, 4, idat=b"this is not a zlib stream"), None),
    ("a tiny valid zlib stream", png(8, 4, idat=zlib.compress(b"abc")), None),
    ("a zlib stream one byte longer than the size needs", png(8, 4, idat=zlib.compress(_raw(8, 4, 3) + b"\x00")),
     None),
    ("a truncated zlib stream", png(8, 4, idat=zlib.compress(_raw(8, 4, 3))[:-6]), None),
    ("data after the zlib stream", png(8, 4, idat=zlib.compress(_raw(8, 4, 3)) + b"\x00\x00"), None),
    ("a row with filter type 5", png(8, 4, idat=zlib.compress(_raw(8, 4, 3, filter_byte=5))), None),
    ("width 0", png(8, 4, header=ihdr(0, 4), idat=zlib.compress(b"\x00" * 4)), None),
    ("height 0", png(8, 4, header=ihdr(8, 0), idat=zlib.compress(b"")), None),
    ("a palette image", png(8, 4, header=ihdr(8, 4, 8, 3), idat=zlib.compress(_raw(8, 4, 1))), None),
    ("an interlaced image", png(8, 4, header=ihdr(8, 4, 8, 2, 1), idat=zlib.compress(_raw(8, 4, 3))), None),
    ("RGB at 4 bits, which PNG does not allow", png(8, 4, header=ihdr(8, 4, 4, 2),
                                                    idat=zlib.compress(_raw(4, 4, 3))), None),
    ("a header claiming 100000 x 100000 over a small stream",
     png(8, 4, header=ihdr(100000, 100000), idat=zlib.compress(b"\x00" * 1000)), None),
    ("a file cut short", png(8, 4)[:-5], None),
]


def _zlib_bomb(megabytes):
    packer = zlib.compressobj(9)
    zeros = b"\x00" * (1 << 20)
    return b"".join(packer.compress(zeros) for _ in range(megabytes)) + packer.flush()


def png_cases(vibeue, root):
    folder = os.path.join(root, "png")
    os.makedirs(folder)
    with R.case("10 _png_complete", *[label for label, _, _ in PNG_CASES]) as case:
        for index, (label, data, expected) in enumerate(PNG_CASES):
            path = os.path.join(folder, "{}.png".format(index))
            with open(path, "wb") as handle:
                handle.write(data)
            case.check(label, expected, vibeue._png_complete(path))
    with R.case("10 _png_complete, 200 MB of zeros under an 8x4 header", "refused",
                "Python memory peaks under 32 MB while checking it") as case:
        path = os.path.join(folder, "bomb.png")
        with open(path, "wb") as handle:
            handle.write(png(8, 4, "bomb", idat=_zlib_bomb(200)))
        tracemalloc.start()
        try:
            got = vibeue._png_complete(path)
            peak = tracemalloc.get_traced_memory()[1]
        finally:
            tracemalloc.stop()
        case.check("refused", None, got)
        case.check("Python memory peaks under 32 MB while checking it", True, peak < 32 << 20)
        R.details[case.name("Python memory peaks under 32 MB while checking it")]["peak_bytes"] = peak


# --- 11. the stage and the private helpers ------------------------------------------------------------------------

async def stage_cases(vibeue, root):
    with R.case("11 _ImageStage", "refuses targets in two folders", "slot() refuses a path that is not a target",
                "nothing is created before the first slot()",
                "two stages in one folder get two folders of their own") as case:
        folder = os.path.join(root, "stage")
        target = os.path.join(folder, "shot.png")
        _, exc = _attempt_sync(lambda: vibeue._ImageStage([target, os.path.join(root, "elsewhere", "b.png")]))
        case.check("refuses targets in two folders", ValueError, type(exc))
        stage = vibeue._ImageStage([target])
        _, exc = _attempt_sync(lambda: stage.slot(os.path.join(folder, "other.png")))
        case.check("slot() refuses a path that is not a target", ValueError, type(exc))
        case.check("nothing is created before the first slot()", None, listing(folder))
        with vibeue._ImageStage([target]) as first, vibeue._ImageStage([target]) as second:
            dirs = {os.path.dirname(first.slot(target)), os.path.dirname(second.slot(target))}
        case.check("two stages in one folder get two folders of their own", (2, []), (len(dirs), listing(folder)))

    with R.case("11 _ImageStage, the same file twice", "refused", "refused with case changed (Windows)") as case:
        target = os.path.join(root, "dup", "a.png")
        _, exc = _attempt_sync(lambda: vibeue._ImageStage([target, target]))
        case.check("refused", ValueError, type(exc))
        if os.name == "nt":
            _, exc = _attempt_sync(lambda: vibeue._ImageStage([target, target.upper()]))
            case.check("refused with case changed (Windows)", ValueError, type(exc))

    with R.case("11 freeze()", "retried while the slot is held for a moment (PermissionError twice): published",
                "no file at the slot: says no image was written", "the slot held for good: says it could not be moved",
                "the target keeps its bytes after both failures") as case:
        folder = os.path.join(root, "freeze")
        target = os.path.join(folder, "a.png")
        make_old(target, "old")
        before = stamp([target])
        calls = []

        def flaky(source, destination):
            calls.append(source)
            if len(calls) <= 2:
                raise PermissionError(errno.EACCES, "injected: in use", source)
            return os.rename(source, destination)

        real = vibeue.os
        with vibeue._ImageStage([target]) as stage:
            with open(stage.slot(target), "wb") as handle:
                handle.write(png(8, 8, "new"))
            vibeue.os = _Proxy(os, rename=flaky)
            try:
                _, exc = _attempt_sync(lambda: (stage.freeze(target), stage.publish()))
            finally:
                vibeue.os = real
        case.check("retried while the slot is held for a moment (PermissionError twice): published",
                   (None, "new", 3), (error_text(exc), marker(target), len(calls)))
        make_old(target, "old")
        with vibeue._ImageStage([target]) as stage:
            stage.slot(target)
            _, exc = _attempt_sync(lambda: stage.freeze(target))
        case.check("no file at the slot: says no image was written", True, "no image was written" in str(exc))

        def held(source, destination):
            raise PermissionError(errno.EACCES, "injected: in use", source)

        with vibeue._ImageStage([target]) as stage:
            with open(stage.slot(target), "wb") as handle:
                handle.write(png(8, 8, "new"))
            vibeue.os = _Proxy(os, rename=held)
            try:
                _, exc = _attempt_sync(lambda: stage.freeze(target))
            finally:
                vibeue.os = real
        case.check("the slot held for good: says it could not be moved", True, "could not be moved" in str(exc))
        case.check("the target keeps its bytes after both failures", (before, ["a.png"]), (stamp([target]),
                                                                                         listing(folder)))

    with R.case("11 _highres_shot on a name that exists", "refused, nothing run, the file untouched") as case:
        ENGINE.reset()
        existing = os.path.join(root, "names_shot", "old.png")
        make_old(existing, "old")
        before = stamp([existing])
        _, exc = await _attempt(lambda: _REAL["_highres_shot"](_World(), existing, 8, 8, timeout_s=0.1))
        case.check("refused, nothing run, the file untouched", (True, [], before),
                   (exc is not None, ENGINE.console, stamp([existing])))

    with R.case("11 _buffer_capture on a name that exists", "refused, the file untouched") as case:
        ENGINE.reset()
        world = _install(vibeue)
        existing = os.path.join(root, "names_shot", "old.png")
        before = stamp([existing])
        _, exc = await _attempt(lambda: vibeue._buffer_capture(world, vibeue._parse_pose("pose_a", POSE), "BaseColor",
                                                               existing, 8, 8))
        case.check("refused, the file untouched", (True, before), (exc is not None, stamp([existing])))


# --- 14. the stage folder moved away and replaced (finding B) ------------------------------------------------------

BAIT = ("0.vibeue-tmp", "0.frozen", "unrelated.png")


def _foreign(path):
    """A folder of someone else's, holding files named like the call's own."""
    os.makedirs(path)
    for name in BAIT:
        with open(os.path.join(path, name), "wb") as handle:
            handle.write(png(9, 9, "foreign " + name))


def _foreign_kept(path):
    return [marker(os.path.join(path, name)) for name in BAIT]


def _swap(stage_dir, other, junction=False):
    """Move the stage folder away, then put `other` (or, junction=True, a junction / symlink to it) at its name."""
    moved = stage_dir + "-moved"
    os.rename(stage_dir, moved)
    if not junction:
        os.rename(other, stage_dir)
    elif os.name == "nt":
        import _winapi
        _winapi.CreateJunction(other, stage_dir)
    else:
        os.symlink(other, stage_dir)
    return moved


def _junction(target, path):
    if os.name == "nt":
        import _winapi
        _winapi.CreateJunction(target, path)
    else:
        os.symlink(target, path)


async def ownership_cases(vibeue, root):
    expected = ["foreign " + name for name in BAIT]
    for junction in (False, True):
        kind = "a junction to another folder" if junction else "another folder"
        with R.case("14 the stage folder moved away and {} put at its name before clean-up".format(kind),
                    "nothing in it is deleted", "the moved folder keeps the call's file",
                    "a warning names the folder") as case:
            ENGINE.reset()
            folder = os.path.join(root, "own_close_{}".format(int(junction)))
            target = os.path.join(folder, "shot.png")
            stage = vibeue._ImageStage([target])
            slot = stage.slot(target)
            with open(slot, "wb") as handle:
                handle.write(png(8, 8, "ours"))
            stage_dir, other = os.path.dirname(slot), os.path.join(root, "own_other_{}".format(int(junction)))
            _foreign(other)
            moved = _swap(stage_dir, other, junction)
            stage.close()
            case.check("nothing in it is deleted", expected, _foreign_kept(stage_dir))
            case.check("the moved folder keeps the call's file", "ours", marker(os.path.join(moved, "0.vibeue-tmp")))
            case.check("a warning names the folder", True, any(stage_dir in w for w in ENGINE.warnings))
            if junction:
                os.rmdir(stage_dir) if os.name == "nt" else os.remove(stage_dir)

    for when in ("freeze", "publish"):
        with R.case("14 the stage folder replaced before {}()".format(when), "refused with the stage's error",
                    "the target keeps its bytes", "nothing in the folder now at that name is deleted") as case:
            ENGINE.reset()
            folder = os.path.join(root, "own_" + when)
            target = os.path.join(folder, "shot.png")
            make_old(target, "old")
            before = stamp([target])
            stage = vibeue._ImageStage([target])
            slot = stage.slot(target)
            with open(slot, "wb") as handle:
                handle.write(png(8, 8, "ours"))
            if when == "publish":
                stage.freeze(target)
            other = os.path.join(root, "own_other_" + when)
            _foreign(other)
            _swap(os.path.dirname(slot), other)
            _, exc = _attempt_sync(lambda: stage.freeze(target) if when == "freeze" else stage.publish())
            stage.close()
            case.check("refused with the stage's error", (RuntimeError, True),
                       (type(exc), "no longer the folder" in str(exc)))
            case.check("the target keeps its bytes", before, stamp([target]))
            case.check("nothing in the folder now at that name is deleted", expected,
                       _foreign_kept(os.path.dirname(slot)))

    for empty in (False, True):
        kind = "an empty folder" if empty else "another folder"
        with R.case("14 the stage folder replaced by {} right after clean-up's first removal".format(kind),
                    "clean-up stops (None) after one removal", "nothing in the folder now at that name is deleted",
                    "the moved folder keeps the call's other file", "a warning names the folder") as case:
            ENGINE.reset()
            folder = os.path.join(root, "own_clear_{}".format(int(empty)))
            os.makedirs(folder)
            stage_dir, identity = vibeue._make_stage(folder)
            names = ["0.vibeue-tmp"] if empty else ["0.vibeue-tmp", "0.frozen"]
            for name in names:
                with open(os.path.join(stage_dir, name), "wb") as handle:
                    handle.write(png(8, 8, "ours " + name))
            other = os.path.join(root, "own_clear_other_{}".format(int(empty)))
            os.makedirs(other) if empty else _foreign(other)
            calls, moved = [], []

            def remove(path):
                calls.append(path)
                os.remove(path)
                if len(calls) == 1:
                    moved.append(_swap(stage_dir, other))

            real = vibeue.os
            vibeue.os = _Proxy(os, remove=remove)
            try:
                result = vibeue._clear_stage(stage_dir, identity, names, "test")
            finally:
                vibeue.os = real
            case.check("clean-up stops (None) after one removal", (None, 1), (result, len(calls)))
            case.check("nothing in the folder now at that name is deleted", [] if empty else expected,
                       listing(stage_dir) if empty else _foreign_kept(stage_dir))
            case.check("the moved folder keeps the call's other file", [] if empty else ["0.frozen"],
                       listing(moved[0]) if moved else None)
            case.check("a warning names the folder", True, any(stage_dir in w for w in ENGINE.warnings))


def _swap_on_first(real, name, stage_dir, other, calls):
    """os.<name> that, on its first call, swaps the stage folder for `other` and fails as a held file does."""
    def move(source, destination, *args, **kwargs):
        calls.append(source)
        if len(calls) == 1:
            _swap(stage_dir, other)
            raise PermissionError(errno.EACCES, "injected: the file is in use", destination)
        return getattr(real, name)(source, destination, *args, **kwargs)
    return move


async def retry_ownership_cases(vibeue, root):
    expected = ["foreign " + name for name in BAIT]
    for when, overwrite, name in (("publish", True, "replace"), ("freeze", True, "rename")):
        label = "14 the stage folder swapped between two attempts of {}() (overwrite={})".format(when, overwrite)
        with R.case(label, "refused with the stage's error", "the target keeps its bytes",
                    "nothing in the folder now at that name is moved or deleted", "no second move") as case:
            ENGINE.reset()
            folder = os.path.join(root, "own_retry_{}_{}".format(when, int(overwrite)))
            target = os.path.join(folder, "shot.png")
            if overwrite:
                make_old(target, "old")
            before = stamp([target])
            stage = vibeue._ImageStage([target], overwrite)
            slot = stage.slot(target)
            with open(slot, "wb") as handle:
                handle.write(png(8, 8, "ours"))
            if when == "publish":
                stage.freeze(target)
            other = os.path.join(root, "own_retry_other_{}_{}".format(when, int(overwrite)))
            _foreign(other)
            calls = []
            real = vibeue.os
            vibeue.os = _Proxy(os, **{name: _swap_on_first(os, name, os.path.dirname(slot), other, calls)})
            try:
                _, exc = _attempt_sync(lambda: stage.freeze(target) if when == "freeze" else stage.publish())
            finally:
                vibeue.os = real
            stage.close()
            case.check("refused with the stage's error", (RuntimeError, True),
                       (type(exc), "no longer the folder" in str(exc)))
            case.check("the target keeps its bytes", before, stamp([target]))
            case.check("nothing in the folder now at that name is moved or deleted", expected,
                       _foreign_kept(os.path.dirname(slot)))
            case.check("no second move", 1, len(calls))

    with R.case("14 overwrite=False, the stage folder swapped right after the first of two targets was written",
                "refused naming the first as written and the second as failed",
                "the second target stays absent", "nothing in the folder now at that name is moved or deleted") as case:
        ENGINE.reset()
        folder = os.path.join(root, "own_new_two")
        targets = [os.path.join(folder, n) for n in ("a.png", "b.png")]
        stage = vibeue._ImageStage(targets, False)
        for target in targets:
            with open(stage.slot(target), "wb") as handle:
                handle.write(png(8, 8, "ours"))
            stage.freeze(target)
        other = os.path.join(root, "own_new_two_other")
        _foreign(other)
        name = "rename" if os.name == "nt" else "link"
        calls = []

        def move(source, destination):
            calls.append(source)
            getattr(os, name)(source, destination)
            if len(calls) == 1:
                _swap(stage.dir, other)

        real = vibeue.os
        vibeue.os = _Proxy(os, **{name: move})
        try:
            _, exc = _attempt_sync(stage.publish)
        finally:
            vibeue.os = real
        stage_dir = stage.dir
        stage.close()
        text = str(exc)
        case.check("refused naming the first as written and the second as failed", (RuntimeError, True, True, True),
                   (type(exc), _says_written(text, targets[:1]), _says_failed(text, targets[1], []),
                    "no longer the folder" in text))
        case.check("the second target stays absent", (None, 1), (stamp([targets[1]])[targets[1]], len(calls)))
        case.check("nothing in the folder now at that name is moved or deleted", expected, _foreign_kept(stage_dir))

    with R.case("14 the stage folder replaced between two slot() calls", "the second slot() refuses",
                "nothing in the folder now at that name is moved or deleted") as case:
        ENGINE.reset()
        folder = os.path.join(root, "own_slot")
        targets = [os.path.join(folder, n) for n in ("a.png", "b.png")]
        stage = vibeue._ImageStage(targets)
        stage_dir = os.path.dirname(stage.slot(targets[0]))
        other = os.path.join(root, "own_slot_other")
        _foreign(other)
        _swap(stage_dir, other)
        _, exc = _attempt_sync(lambda: stage.slot(targets[1]))
        stage.close()
        case.check("the second slot() refuses", (RuntimeError, True), (type(exc), "no longer the folder" in str(exc)))
        case.check("nothing in the folder now at that name is moved or deleted", expected, _foreign_kept(stage_dir))

    with R.case("14 a folder identity that cannot be read", "slot() refuses, no folder left",
                "freeze() through a junction with no recorded identity refuses, the other folder untouched") as case:
        ENGINE.reset()
        folder = os.path.join(root, "own_none")
        target = os.path.join(folder, "shot.png")
        real = vibeue._stage_identity
        vibeue._stage_identity = lambda path: None
        try:
            _, exc = _attempt_sync(lambda: vibeue._ImageStage([target]).slot(target))
        finally:
            vibeue._stage_identity = real
        case.check("slot() refuses, no folder left", (True, []), (isinstance(exc, OSError), listing(folder)))
        other = os.path.join(root, "own_none_other")
        _foreign(other)
        os.remove(os.path.join(other, "0.frozen"))     # so a rename through the junction would succeed
        link = os.path.join(folder, ".vibeue-stage-link")
        _junction(other, link)
        stage = vibeue._ImageStage([target])
        stage.dir, stage._identity = link, None
        stage._slots[0] = os.path.join(link, "0.vibeue-tmp")
        _, exc = _attempt_sync(lambda: stage.freeze(target))
        case.check("freeze() through a junction with no recorded identity refuses, the other folder untouched",
                   (RuntimeError, ["foreign 0.vibeue-tmp", "foreign unrelated.png"], False),
                   (type(exc), [marker(os.path.join(other, n)) for n in ("0.vibeue-tmp", "unrelated.png")],
                    os.path.exists(os.path.join(other, "0.frozen"))))
        stage.dir = None
        os.rmdir(link) if os.name == "nt" else os.remove(link)


async def watch_ownership_cases(vibeue, root):
    with R.case("14 the stage folder moved away and another folder put at its name while its watch runs",
                "nothing in it is deleted", "the watch stops", "a warning names the folder") as case:
        ENGINE.reset()
        folder = os.path.join(root, "own_watch")
        target = os.path.join(folder, "shot.png")
        stage = vibeue._ImageStage([target])
        slot = stage.slot(target, late=True)
        stage.close()                    # the shot is pending: watched
        other = os.path.join(root, "own_other_watch")
        _foreign(other)
        _swap(os.path.dirname(slot), other)
        await _drain(0.2)
        case.check("nothing in it is deleted", ["foreign " + name for name in BAIT],
                   _foreign_kept(os.path.dirname(slot)))
        case.check("the watch stops", 0, len(ENGINE.callbacks))
        case.check("a warning names the folder", True, any(os.path.dirname(slot) in w for w in ENGINE.warnings))

    with R.case("14 the watch through a junction with no recorded identity", "deletes nothing, stops") as case:
        ENGINE.reset()
        other = os.path.join(root, "own_watch_none_other")
        _foreign(other)
        link = os.path.join(root, "own_watch_none", ".vibeue-stage-link")
        os.makedirs(os.path.dirname(link))
        _junction(other, link)
        vibeue._watch_stage(link, None, ["0.vibeue-tmp", "0.frozen"], set(), "test")
        await _drain(0.2)
        case.check("deletes nothing, stops", (["foreign " + name for name in BAIT], 0),
                   (_foreign_kept(other), len(ENGINE.callbacks)))
        os.rmdir(link) if os.name == "nt" else os.remove(link)

    with R.case("14 the stage folder replaced right after the watch's first removal",
                "one removal, then nothing in the folder now at that name is deleted", "the watch stops",
                "the moved folder keeps the call's other file") as case:
        ENGINE.reset()
        folder = os.path.join(root, "own_watch_mid")
        os.makedirs(folder)
        stage_dir, identity = vibeue._make_stage(folder)
        names = ["0.vibeue-tmp", "0.frozen"]
        for name in names:
            with open(os.path.join(stage_dir, name), "wb") as handle:
                handle.write(png(8, 8, "ours " + name))
        other = os.path.join(root, "own_watch_mid_other")
        _foreign(other)
        calls, moved = [], []

        def remove(path):
            calls.append(path)
            os.remove(path)
            if len(calls) == 1:
                moved.append(_swap(stage_dir, other))

        real = vibeue.os
        vibeue.os = _Proxy(os, remove=remove)
        try:
            vibeue._watch_stage(stage_dir, identity, names, set(), "test")
            await _drain(0.2)
        finally:
            vibeue.os = real
        case.check("one removal, then nothing in the folder now at that name is deleted",
                   (1, ["foreign " + name for name in BAIT]), (len(calls), _foreign_kept(stage_dir)))
        case.check("the watch stops", 0, len(ENGINE.callbacks))
        case.check("the moved folder keeps the call's other file", ["0.frozen"], listing(moved[0]) if moved else None)


# --- 15. targets that name a folder (finding C), access lists (finding F) --------------------------------------------

async def destination_cases(vibeue, root):
    folder = os.path.join(root, "dest")
    old = os.path.join(folder, "x.png")
    existing_dir = os.path.join(folder, "adir")
    world = _World()
    vibeue._sheet_world = lambda: world
    sheet_in = os.path.join(root, "dest_in", "a.png")
    os.makedirs(os.path.dirname(sheet_in))
    with open(sheet_in, "wb") as handle:
        handle.write(png(16, 9, "a"))
    calls = [
        ("capture_game('x.png/')", lambda: vibeue.capture_game(old + "/", max_res=40, world=world)),
        ("capture_game('x.png' + os.sep)", lambda: vibeue.capture_game(old + os.sep, max_res=40, world=world)),
        ("capture_game(an existing folder)", lambda: vibeue.capture_game(existing_dir, max_res=40, world=world)),
        ("capture_scene_warm('x.png/')", lambda: vibeue.capture_scene_warm((0, 0, 0), (0, 0, 0), old + "/", 32, 18,
                                                                          warmup_frames=1)),
        ("capture_scene_warm(an existing folder)", lambda: vibeue.capture_scene_warm((0, 0, 0), (0, 0, 0),
                                                                                    existing_dir + ".png", 32, 18,
                                                                                    warmup_frames=1)),
        ("contact_sheet(out='x.png/')", lambda: _async(vibeue.contact_sheet, [sheet_in], old + "/", tile_width=32)),
        ("capture_game('')", lambda: vibeue.capture_game("", max_res=40, world=world)),
        ("capture_poses(a target path that is a folder)", lambda: vibeue.capture_poses(
            [("adir", POSE)], folder, size=SIZE, settle=0)),
    ]
    for label, make in calls:
        refusal = ValueError if label == "capture_game('')" else IsADirectoryError
        with R.case("15 " + label, refusal.__name__, "nothing run, every file and folder as it was") as case:
            ENGINE.reset()
            _install(vibeue)
            make_old(old, "old x")
            os.makedirs(existing_dir, exist_ok=True)
            os.makedirs(existing_dir + ".png", exist_ok=True)
            before = (stamp([old]), listing(folder), listing(existing_dir))
            _, exc = await _attempt(make)
            case.check(refusal.__name__, refusal, type(exc))
            case.check("nothing run, every file and folder as it was", (before, [], [], 0, []),
                       ((stamp([old]), listing(folder), listing(existing_dir)), ENGINE.tools, ENGINE.events,
                        ENGINE.spawned, ENGINE.imports))


async def _async(func, *args, **kwargs):
    return func(*args, **kwargs)


async def acl_cases(vibeue, root):
    with R.case("15 a published image has the access list of a file made in its folder (Windows)",
                "capture_game", "capture_scene_warm") as case:
        if os.name == "nt":
            ENGINE.reset()
            world = _install(vibeue)
            folder = os.path.join(root, "acl")
            os.makedirs(folder)
            direct = os.path.join(folder, "direct.png")
            with open(direct, "wb") as handle:
                handle.write(png(4, 4, "direct"))
            hud = os.path.join(folder, "hud.png")
            await vibeue.capture_game(hud, max_res=40, world=world)
            case.check("capture_game", _acl(direct), _acl(hud))
            warm = os.path.join(folder, "warm.png")
            await vibeue.capture_scene_warm((0, 0, 0), (0, 0, 0), warm, 32, 18, warmup_frames=1)
            case.check("capture_scene_warm", _acl(direct), _acl(warm))


# --- 12. cancellation ---------------------------------------------------------------------------------------------

async def _cancel_after(coroutine, seconds):
    task = asyncio.ensure_future(coroutine)
    await asyncio.sleep(seconds)
    task.cancel()
    try:
        await task
        return "finished"
    except asyncio.CancelledError:
        return "cancelled"


async def cancel_cases(vibeue, root):
    with R.case("12 cancelled between poses", "cancelled after the first shot, old files keep their bytes",
                "camera closed, no tick callback", "nothing left but the old files") as case:
        ENGINE.reset()
        _install(vibeue)
        folder, targets = _case_folder(root, "cancel_mid", 4)
        before = stamp(targets)
        outcome = await _cancel_after(_poses(vibeue, folder, settle=0.3)(), 0.45)
        shots = len([c for c in ENGINE.console if c.startswith("HighResShot")])
        case.check("cancelled after the first shot, old files keep their bytes", ("cancelled", 1, before),
                   (outcome, shots, stamp(targets)))
        case.check("camera closed, no tick callback", (True, 0), ("close" in ENGINE.events, len(ENGINE.callbacks)))
        case.check("nothing left but the old files", NAMES, listing(folder))

    with R.case("12 cancelled while a HighResShot is pending", "cancelled, watched",
                "once the shot has landed: old files keep their bytes, the watch ends, nothing left") as case:
        ENGINE.reset()
        ENGINE.shots = ["late"]
        _install(vibeue, shot_timeout=5.0)
        folder, targets = _case_folder(root, "cancel_shot", 4)
        before = stamp(targets)
        outcome = await _cancel_after(_poses(vibeue, folder)(), 0.15)
        case.check("cancelled, watched", ("cancelled", 1), (outcome, len(ENGINE.callbacks)))
        await _drain(1.0)                     # the shot lands 0.3 s after the command
        case.check("once the shot has landed: old files keep their bytes, the watch ends, nothing left",
                   (before, 0, NAMES), (stamp(targets), len(ENGINE.callbacks), listing(folder)))


# --- 13. keyword-only ---------------------------------------------------------------------------------------------

async def keyword_cases(vibeue, root):
    with R.case("13 overwrite", "keyword-only and True by default on every helper",
                "capture_game(path, max_res, world, False): TypeError, nothing captured") as case:
        kinds = {}
        for name in ("capture_poses", "capture_game", "capture_scene_warm", "contact_sheet"):
            parameter = inspect.signature(getattr(vibeue, name)).parameters.get("overwrite")
            kinds[name] = (parameter.kind.name, parameter.default) if parameter else None
        case.check("keyword-only and True by default on every helper",
                   {n: ("KEYWORD_ONLY", True) for n in kinds}, kinds)
        ENGINE.reset()
        world = _install(vibeue)
        _, exc = await _attempt(lambda: vibeue.capture_game(os.path.join(root, "kw", "a.png"), 40, world, False))
        case.check("capture_game(path, max_res, world, False): TypeError, nothing captured", (TypeError, []),
                   (type(exc), ENGINE.tools))

    folder = os.path.join(root, "kw_text")
    old = os.path.join(folder, "x.png")
    world = _World()
    vibeue._sheet_world = lambda: world
    sheet_in = os.path.join(root, "kw_text_in", "a.png")
    os.makedirs(os.path.dirname(sheet_in))
    with open(sheet_in, "wb") as handle:
        handle.write(png(16, 9, "a"))
    calls = [
        ("capture_game", lambda: vibeue.capture_game(old, max_res=40, world=world, overwrite="false")),
        ("capture_scene_warm", lambda: vibeue.capture_scene_warm((0, 0, 0), (0, 0, 0), old, 32, 18,
                                                                 warmup_frames=1, overwrite="false")),
        ("contact_sheet", lambda: _async(vibeue.contact_sheet, [sheet_in], old, tile_width=32, overwrite="false")),
        ("capture_poses", lambda: vibeue.capture_poses([("x", POSE)], folder, size=SIZE, settle=0,
                                                       overwrite="false")),
    ]
    for label, make in calls:
        with R.case("13 {}(overwrite='false')".format(label), "TypeError naming overwrite",
                    "nothing run, the old file and the folder as they were") as case:
            ENGINE.reset()
            _install(vibeue)
            make_old(old, "old x")
            before = (stamp([old]), listing(folder))
            _, exc = await _attempt(make)
            case.check("TypeError naming overwrite", (TypeError, True), (type(exc), "overwrite" in str(exc)))
            case.check("nothing run, the old file and the folder as they were", (before, [], [], 0, []),
                       ((stamp([old]), listing(folder)), ENGINE.tools, ENGINE.events, ENGINE.spawned,
                        ENGINE.imports))


async def all_cases(vibeue, root):
    for section in (success_cases, failure_cases, written_again_cases, publish_cases, refuse_cases,
                    unreadable_cases, posix_cases, game_cases, warm_cases, stage_cases, ownership_cases,
                    retry_ownership_cases, watch_ownership_cases, destination_cases,
                    acl_cases, cancel_cases, keyword_cases):
        await section(vibeue, root)
    sheet_cases(vibeue, root)
    png_cases(vibeue, root)


def main(argv):
    vibeue = _load_vibeue()
    _REAL["_highres_shot"] = vibeue._highres_shot
    vibeue._LATE_TEMP_S, vibeue._LATE_QUIET_S = 1.0, 0.3     # watches end within the test's patience
    # Not tempfile.mkdtemp: on Windows with Python 3.13+ its folder gets an access list of its own, which would
    # hide the difference the access-list cases look for.
    root = os.path.join(tempfile.gettempdir(), "vibeue-no-clobber-" + os.urandom(4).hex())
    os.mkdir(root)
    try:
        asyncio.run(asyncio.wait_for(all_cases(vibeue, root), 300))
    finally:
        for dirpath, _dirs, files in os.walk(root):
            for name in files:
                os.chmod(os.path.join(dirpath, name), stat.S_IREAD | stat.S_IWRITE)
        shutil.rmtree(root, ignore_errors=True)
    print("\n{} passed, {} failed, {} not run".format(len(R.passed), len(R.failed), len(R.not_run)))
    if "--json" in argv:
        report = dict(R.as_dict(), python=sys.version, source=VIBEUE_PY)
        with open(argv[argv.index("--json") + 1], "w", encoding="utf-8") as handle:
            json.dump(report, handle, indent=1)
    return 1 if R.failed else 0


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))
