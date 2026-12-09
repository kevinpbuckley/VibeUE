"""Regression checks for vibeue.hit_info() and vibeue.line_trace().

unreal.HitResult has no readable attributes in Python, and a trace that hits nothing returns None, so
agents kept writing hit.actor, hit[9] and `a, b = hit`. These two helpers read a trace by name.

Run from an execute_python script in any editor session (no renderer needed):

    import sys
    sys.path.insert(0, r"<VibeUE>/scripts/tests")
    import vibeue_trace_regression as t
    t.run()

run() spawns one transient cube 5 km above the origin of the open level, traces at it and destroys it in
the same call. It saves nothing and leaves no package dirty that was not dirty before.

Returns {"passed": [...], "failed": [...], "details": {...}}; every check compares an expected and an
actual value.
"""

import unreal
import vibeue

CENTRE = unreal.Vector(123456.0, 234567.0, 500000.0)      # far from any level content
HALF = 50.0                                               # /Engine/BasicShapes/Cube is 100 cm


def _check(results, name, expected, actual):
    ok = expected == actual
    (results["passed"] if ok else results["failed"]).append(name)
    results["details"][name] = {"expected": str(expected), "actual": str(actual)}
    return ok


def _raises(kind, call):
    try:
        call()
    except kind:
        return True
    except Exception:
        return False
    return False


def _raw_line(world, start, end, ignore=()):
    return unreal.SystemLibrary.line_trace_single(
        world, start, end, unreal.TraceTypeQuery.ECC_VISIBILITY, True, list(ignore),
        unreal.DrawDebugTrace.NONE, True)


def run():
    results = {"passed": [], "failed": [], "details": {}}
    world = unreal.get_editor_subsystem(unreal.UnrealEditorSubsystem).get_editor_world()
    actors = unreal.get_editor_subsystem(unreal.EditorActorSubsystem)
    dirty_before = sorted(str(p) for p in unreal.PythonTools.get_dirty_packages())
    count_before = len(unreal.GameplayStatics.get_all_actors_of_class(world, unreal.StaticMeshActor))

    cube = actors.spawn_actor_from_class(unreal.StaticMeshActor, CENTRE, unreal.Rotator(), True)   # transient
    try:
        cube.static_mesh_component.set_static_mesh(unreal.load_asset("/Engine/BasicShapes/Cube"))
        above = unreal.Vector(CENTRE.x, CENTRE.y, CENTRE.z + 400.0)
        below = unreal.Vector(CENTRE.x, CENTRE.y, CENTRE.z - 400.0)
        beside = unreal.Vector(CENTRE.x + 500.0, CENTRE.y, 0.0)

        # The engine facts the helpers rest on.
        raw = _raw_line(world, above, below)
        _check(results, "engine: a trace that hits returns a HitResult", "HitResult", type(raw).__name__)
        miss = _raw_line(world, unreal.Vector(beside.x, beside.y, above.z), unreal.Vector(beside.x, beside.y, below.z))
        _check(results, "engine: a trace that misses returns None", None, miss)
        _check(results, "engine: hit.actor raises", True, _raises(Exception, lambda: raw.actor))
        _check(results, "engine: hit[9] raises", True, _raises(Exception, lambda: raw[9]))
        _check(results, "engine: to_dict() names the actor and the impact point", True,
               {"hit_actor", "hit_component", "impact_point", "location", "blocking_hit", "distance"} <= set(raw.to_dict()))

        # line_trace
        h = vibeue.line_trace(above, below)
        _check(results, "line_trace: hits the cube", cube, h and h["actor"])
        _check(results, "line_trace: the component belongs to the cube", cube, h and h["component"].get_owner())
        _check(results, "line_trace: impact point is on the top face", round(CENTRE.z + HALF, 1),
               h and round(h["impact_point"].z, 1))
        _check(results, "line_trace: impact point is on the trace line", (round(CENTRE.x, 1), round(CENTRE.y, 1)),
               h and (round(h["impact_point"].x, 1), round(h["impact_point"].y, 1)))
        _check(results, "line_trace: distance is start z minus impact z", round(400.0 - HALF, 1),
               h and round(h["distance"], 1))
        _check(results, "line_trace: blocking_hit is true", True, h and h["blocking_hit"])
        _check(results, "line_trace: actor and component are hit_actor and hit_component", True,
               bool(h) and h["actor"] == h["hit_actor"] and h["component"] == h["hit_component"])
        _check(results, "line_trace: ignore=[cube] no longer returns it", True,
               (vibeue.line_trace(above, below, ignore=[cube]) or {}).get("actor") != cube)
        _check(results, "line_trace: a line beside the cube misses", None,
               vibeue.line_trace(unreal.Vector(beside.x, beside.y, above.z), unreal.Vector(beside.x, beside.y, below.z)))
        simple = vibeue.line_trace(above, below, trace_complex=False)
        _check(results, "line_trace: trace_complex=False also hits the cube", cube, simple and simple["actor"])
        _check(results, "line_trace: an explicit world gives the same hit", cube,
               (vibeue.line_trace(above, below, world=world) or {}).get("actor"))

        # hit_info
        _check(results, "hit_info: a HitResult", cube, vibeue.hit_info(raw)["actor"])
        _check(results, "hit_info: (True, HitResult)", cube, vibeue.hit_info((True, raw))["actor"])
        _check(results, "hit_info: None is a miss", None, vibeue.hit_info(None))
        _check(results, "hit_info: (False, None) is a miss", None, vibeue.hit_info((False, None)))
        _check(results, "hit_info: (False, a default HitResult) is a miss", None,
               vibeue.hit_info((False, unreal.HitResult())))
        _check(results, "hit_info: a tuple without a HitResult is a miss", None, vibeue.hit_info((True, 5)))
        _check(results, "hit_info: a non-trace value raises TypeError", True,
               _raises(TypeError, lambda: vibeue.hit_info(5)))
        sphere = unreal.SystemLibrary.sphere_trace_single(
            world, above, below, 10.0, unreal.TraceTypeQuery.ECC_VISIBILITY, True, [],
            unreal.DrawDebugTrace.NONE, True)
        s = vibeue.hit_info(sphere)
        _check(results, "hit_info: a sphere trace's location is one radius above its impact point", 10.0,
               s and round(s["location"].z - s["impact_point"].z, 1))
        component = vibeue.hit_info(cube.static_mesh_component.line_trace_component(
            above, below, True, False, False))
        _check(results, "hit_info: line_trace_component's reply", cube, component and component["actor"])
    finally:
        actors.destroy_actor(cube)

    _check(results, "the cube is gone", count_before,
           len(unreal.GameplayStatics.get_all_actors_of_class(world, unreal.StaticMeshActor)))
    dirty_after = sorted(str(p) for p in unreal.PythonTools.get_dirty_packages())
    _check(results, "no package is newly dirty", [], [p for p in dirty_after if p not in dirty_before])
    return results
