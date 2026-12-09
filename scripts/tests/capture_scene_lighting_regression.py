"""Regression checks for what a one-shot ViewportService.capture_scene lights, and for which way the fixed
exposure of capture_scene (manual_ev100) and vibeue.capture_scene_warm (ev100) runs.

capture_scene rendered its one frame without a view state. A view without one cannot use Lumen, so on a Lumen
map with a real-time sky light every surface outside direct sunlight came out pure black (0.1 of 255 where the
viewport and capture_scene_warm showed 83). And capture_scene_warm, which has a view state, read ev100 the
opposite way to its documentation: -4 gave a black frame and +4 a lit one.

Run from an execute_python script (top-level await) in an editor session WITH a renderer (-RenderOffScreen, not
-nullrhi):

    import sys
    sys.path.insert(0, r"<VibeUE>/scripts/tests")
    import capture_scene_lighting_regression as t
    await t.run()

run() opens a never-saved scratch level (so use a DISPOSABLE editor: the open level is replaced), builds a
floor, a wall, a sun, a sky atmosphere and a real-time sky light in it, and looks straight down at the wall's
shadow. It writes nothing under /Game. Its PNGs go to Saved/VibeUE/Tests/CaptureLight_<id>, deleted at the end.

To check the level that is already open instead, changing nothing in it (the capture actors are transient):

    await t.run(fixture=False, location=unreal.Vector(...), rotation=unreal.Rotator(roll=0, pitch=-20, yaw=0),
                shaded=(0.1, 0.6, 0.9, 0.95))     # a region in shadow, as fractions of the image (x0, y0, x1, y1)

Whether the shaded region can be lit at all depends on the session (a sky light captured in real time needs a
rendered viewport frame first). capture_scene_warm, which always had a view state, is the reference: when it
cannot light the shaded region either, the lighting check is skipped and details["skipped"] says so.

Returns {"passed": [...], "failed": [...], "details": {...}}.
"""

import asyncio
import os
import shutil
import struct
import uuid
import zlib

import unreal
import vibeue

SIZE = 256
BLACK = 8.0                      # of 255: below this a region is black
# The fixture's camera hangs low over the wall's shadow, so the shade fills most of the frame. From 1500 cm
# up, the automatic exposure metered the sunlit floor and left the shade at 2.9 of 255 although the sky light
# reached it (44 at a fixed exposure, 0.1 with the sky light off): too dark to tell lit from black.
CAMERA = (unreal.Vector(300.0, 0.0, 500.0), unreal.Rotator(roll=0.0, pitch=-90.0, yaw=0.0))
SHADED = (0.45, 0.45, 0.55, 0.55)        # the floor right under the camera, inside the wall's shadow
SUNLIT = (0.45, 0.05, 0.55, 0.15)        # the floor 650 to 750 cm past the wall, beyond the shadow's end at 600


def _check(results, name, ok, detail=None):
    (results["passed"] if ok else results["failed"]).append(name)
    if detail is not None:
        results["details"][name] = detail
    return ok


def _read_png(path):
    """(width, height, channels, rows) of an 8-bit RGB / RGBA PNG without interlacing."""
    with open(path, "rb") as handle:
        data = handle.read()
    pos, idat, width, height, channels = 8, b"", 0, 0, 0
    while pos + 8 <= len(data):                  # export_render_target pads the file with zeros after IEND
        length, kind = struct.unpack(">I4s", data[pos:pos + 8])
        body = data[pos + 8:pos + 8 + length]
        pos += 12 + length
        if kind == b"IEND":
            break
        if kind == b"IHDR":
            width, height, depth, color = struct.unpack(">IIBB", body[:10])
            if depth != 8 or color not in (2, 6) or body[12]:
                raise ValueError("{}: not an 8-bit RGB(A) PNG without interlacing".format(path))
            channels = 3 if color == 2 else 4
        elif kind == b"IDAT":
            idat += body
    raw, stride, rows, prev, at = zlib.decompress(idat), width * channels, [], bytearray(width * channels), 0
    for _ in range(height):
        kind, line = raw[at], bytearray(raw[at + 1:at + 1 + stride])
        at += 1 + stride
        for i in range(stride):
            left = line[i - channels] if i >= channels else 0
            up = prev[i]
            corner = prev[i - channels] if i >= channels else 0
            if kind == 1:
                line[i] = (line[i] + left) & 255
            elif kind == 2:
                line[i] = (line[i] + up) & 255
            elif kind == 3:
                line[i] = (line[i] + (left + up) // 2) & 255
            elif kind == 4:
                pa, pb, pc = abs(up - corner), abs(left - corner), abs(left + up - 2 * corner)
                line[i] = (line[i] + (left if pa <= pb and pa <= pc else up if pb <= pc else corner)) & 255
        rows.append(line)
        prev = line
    return width, height, channels, rows


def _mean(path, box=(0.0, 0.0, 1.0, 1.0)):
    """Mean luma (0..255) of a region of a PNG, given as fractions (x0, y0, x1, y1)."""
    width, height, channels, rows = _read_png(path)
    total, count = 0.0, 0
    for y in range(int(height * box[1]), max(int(height * box[3]), int(height * box[1]) + 1)):
        row = rows[y]
        for x in range(int(width * box[0]), max(int(width * box[2]), int(width * box[0]) + 1)):
            total += 0.2126 * row[x * channels] + 0.7152 * row[x * channels + 1] + 0.0722 * row[x * channels + 2]
            count += 1
    return round(total / count, 1)


def _capture_actors(world):
    return len(unreal.GameplayStatics.get_all_actors_of_class(world, unreal.SceneCapture2D))


def _spawn_cube(actors, location, scale):
    actor = actors.spawn_actor_from_class(unreal.StaticMeshActor, location)
    actor.static_mesh_component.set_static_mesh(unreal.load_asset("/Engine/BasicShapes/Cube"))
    actor.set_actor_scale3d(scale)
    return actor


async def _build_fixture():
    """A scratch level: a floor, a wall across it, a sun at 45 degrees, a sky atmosphere, a real-time sky light.

    The sun travels toward +X, so the 600 cm wall on the Y axis shadows the floor from X 0 to 600."""
    unreal.EditorLoadingAndSavingUtils.new_blank_map(False)
    actors = unreal.get_editor_subsystem(unreal.EditorActorSubsystem)
    _spawn_cube(actors, unreal.Vector(0.0, 0.0, -5.0), unreal.Vector(60.0, 60.0, 0.1))
    _spawn_cube(actors, unreal.Vector(0.0, 0.0, 300.0), unreal.Vector(0.1, 30.0, 6.0))
    sun = actors.spawn_actor_from_class(unreal.DirectionalLight, unreal.Vector(0.0, 0.0, 1000.0),
                                        unreal.Rotator(roll=0.0, pitch=-45.0, yaw=0.0))
    sun.light_component.set_mobility(unreal.ComponentMobility.MOVABLE)
    sun.light_component.set_editor_property("atmosphere_sun_light", True)
    actors.spawn_actor_from_class(unreal.SkyAtmosphere, unreal.Vector(0.0, 0.0, 0.0))
    sky = actors.spawn_actor_from_class(unreal.SkyLight, unreal.Vector(0.0, 0.0, 500.0))
    sky.light_component.set_mobility(unreal.ComponentMobility.MOVABLE)
    sky.light_component.set_editor_property("real_time_capture", True)
    await vibeue.wait_idle(60)
    for _ in range(30):                          # viewport frames: the sky light's capture, shaders, shadows
        await asyncio.sleep(0.05)


async def _checks(results, out_dir, location, rotation, shaded, sunlit):
    world = unreal.get_editor_subsystem(unreal.UnrealEditorSubsystem).get_editor_world()
    capture = unreal.ViewportService.capture_scene
    results["details"]["engine"] = unreal.SystemLibrary.get_engine_version()
    results["details"]["r.DynamicGlobalIlluminationMethod"] = unreal.SystemLibrary.get_console_variable_int_value(
        "r.DynamicGlobalIlluminationMethod")
    actors_before = _capture_actors(world)
    dirty_before = sorted(str(p) for p in unreal.PythonTools.get_dirty_packages())

    def png(name):
        return os.path.join(out_dir, name + ".png")

    # The reference: capture_scene_warm renders with a view state on every version.
    await vibeue.capture_scene_warm(location, rotation, png("warm_auto"), SIZE, SIZE, warmup_frames=4)
    warm_shaded = _mean(png("warm_auto"), shaded)
    results["details"]["warm capture, shaded region"] = warm_shaded
    if sunlit is not None:
        warm_sunlit = _mean(png("warm_auto"), sunlit)
        _check(results, "fixture: the sunlit region is brighter than the shaded one",
               warm_sunlit > warm_shaded * 1.2 and warm_sunlit > BLACK, {"sunlit": warm_sunlit, "shaded": warm_shaded})

    one = capture(location, rotation, SIZE, SIZE, png("one_auto"))
    if _check(results, "one shot: the capture succeeds", one.success, one.error_message):
        one_shaded = _mean(png("one_auto"), shaded)
        if warm_shaded <= BLACK:
            results["details"]["skipped"] = ("one shot: the shaded region is lit (this session cannot light it even "
                                             "with a view state: the warm capture reads {})".format(warm_shaded))
        else:
            _check(results, "one shot: the shaded region is lit", one_shaded >= max(BLACK, 0.5 * warm_shaded),
                   {"one shot": one_shaded, "warm": warm_shaded})

    # A fixed exposure is a target in EV100: lower is brighter, for both calls.
    one_ev = {}
    for ev in (-2.0, -4.0, -6.0):
        r = capture(location, rotation, SIZE, SIZE, png("one_ev{}".format(int(ev))), 0.0, 90.0, ev)
        one_ev[ev] = _mean(png("one_ev{}".format(int(ev)))) if r.success else None
    _check(results, "capture_scene: a lower manual_ev100 is brighter",
           None not in one_ev.values() and one_ev[-6.0] > one_ev[-4.0] * 1.2 and one_ev[-4.0] > one_ev[-2.0] * 1.2, one_ev)
    warm_ev = {}
    for ev in (-2.0, -4.0, -6.0):
        r = await vibeue.capture_scene_warm(location, rotation, png("warm_ev{}".format(int(ev))), SIZE, SIZE,
                                            warmup_frames=2, ev100=ev)
        warm_ev[ev] = r["mean_luma"]
    _check(results, "capture_scene_warm: a lower ev100 is brighter",
           warm_ev[-6.0] > warm_ev[-4.0] * 1.2 and warm_ev[-4.0] > warm_ev[-2.0] * 1.2, warm_ev)
    pair = (one_ev[-4.0], _mean(png("warm_ev-4")))
    _check(results, "both calls expose alike at -4", pair[0] is not None and pair[1] > BLACK
           and 0.5 <= pair[0] / pair[1] <= 2.0, {"capture_scene": pair[0], "capture_scene_warm": pair[1]})

    _check(results, "no capture actor is left behind", _capture_actors(world) == actors_before,
           (actors_before, _capture_actors(world)))
    dirty_after = sorted(str(p) for p in unreal.PythonTools.get_dirty_packages())
    _check(results, "the captures dirty no package", dirty_after == dirty_before,
           [p for p in dirty_after if p not in dirty_before])


async def run(fixture=True, location=None, rotation=None, shaded=None, sunlit=None):
    results = {"passed": [], "failed": [], "details": {}}
    tag = uuid.uuid4().hex[:12]
    saved = unreal.Paths.convert_relative_path_to_full(unreal.Paths.project_saved_dir())
    out_dir = os.path.join(saved, "VibeUE", "Tests", "CaptureLight_{}".format(tag))
    os.makedirs(out_dir, exist_ok=True)
    try:
        if fixture:
            await _build_fixture()
            location, rotation, shaded, sunlit = CAMERA[0], CAMERA[1], SHADED, SUNLIT
        elif location is None or rotation is None or shaded is None:
            raise ValueError("run(fixture=False) needs location, rotation and a shaded region")
        await _checks(results, out_dir, location, rotation, shaded, sunlit)
    finally:
        shutil.rmtree(out_dir, ignore_errors=True)  # this run's own folder only
    return results
