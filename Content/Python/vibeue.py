# Copyright Buckley Builds LLC 2026 All Rights Reserved.
"""Agent-ergonomics helpers for Unreal's ToolsetRegistry (issues #545, #547, #548).

Usage from execute_python:

    import unreal, vibeue

    schema = vibeue.get_toolset_schema("EditorToolset.EditorAppToolset")   # by NAME (issue #547)
    out = vibeue.exec_tool("EditorToolset.EditorAppToolset", "StartPIE")   # bare call just works
    print(out)                                                             # fully decoded (issue #548)

Why this exists:
- unreal.ToolsetRegistry.get_toolset_json_schema() takes a ToolsetDefinition CLASS, not the
  namespaced name string every other API uses (issue #547) — get_toolset_schema() bridges that.
- The engine's arg validation aborts on the FIRST optional param that lacks a schema default
  ("input param X needs a default value"), one param per attempt (issue #545) — exec_tool()
  pre-fills every missing optional param from the schema (or a type-appropriate zero) and reports
  ALL missing required params in one error.
- execute_tool results are inconsistently double-encoded ("returnValue" is sometimes a JSON string,
  issue #548) — exec_tool() decodes until stable and returns real Python values.

Also provides (agent helpers for PIE, async tools, and asset GC):
- pie_worlds() / role() — the live PIE worlds keyed by net role (server, clients, all, local),
  skipping the ~100 stale /Memory/UEDPIE_* shells that a name match would grab.
- exec_tool_async() / collect_tool_result() — fire a genuinely-async engine tool now (the editor
  does not tick mid-script, so it never completes in one call), collect its decoded value next call.
  exec_tool_collect() fires and collects in ONE call: the value if the tool completed synchronously,
  else the pending key to collect_tool_result() later.
- python_globals_holding() / release_globals() — find and drop the execute_python script
  globals that root an asset (a GCObjectReferencer root), so delete_asset_unattended can proceed.
- safe_load_level(level_path, *, allow_resident_target=False, discard_temp=True) —
  LevelEditorSubsystem.load_level behind a resident-map check: a map loaded as an ASSET (Save-As, a
  Level Instance, load_asset on a map) stays resident, and the next load_level then FATALS the editor
  ("World Memory Leaks"). Raises LevelLoadRefused instead of loading while any map other than the
  open level is resident, or when the target does not exist. Discards a dirty never-saved /Temp/
  open level (LevelEditorUnsavedChangesPolicy.DISCARD), never a dirty real map. Returns load_level's
  bool.
- safe_new_level(level_path, *, template=None, partitioned=False, discard_temp=True, recover=True) —
  LevelEditorSubsystem.new_level / new_level_from_template behind the same kind of checks (no PIE, no
  resident map, no dirty real map, nothing at the path), then read back: when the engine left the editor
  on /Temp/Untitled_N with the new map resident (a Saved/Untitled_N.umap on disk turns its save into a
  Save-As duplicate), it unloads the leftover and opens the new map, or raises NewLevelIncomplete.
- start_job() / job_status() / jobs() / cancel_job() / wait_job() / job_progress() — run a coroutine
  beyond the call that starts it, on the editor's asyncio loop, and read its progress, result or error
  from any later call (or the job's JSON file under Saved/VibeUE/Jobs). wait_idle() / editor_busy() — await no slow
  task, no modal, no shader jobs and no asset compiling. (#700)
- editor_state() / recent_transactions() / preserve_editor() — the first call of a session: world, PIE,
  dirty and resident maps, selection, viewport camera, throttling and the undo history split into the
  person's edits ("user_edits") and the scripts'; and a bracket that puts the person's camera,
  throttling, PIE settings and selection back. (#701)
- safe_reload_level(confirm_discard=True) / python_holders_of_level() — reload the open map from disk
  without the "World Memory Leaks" fatal: refuses PIE, a /Temp level, the person's unsaved edits, other
  resident maps; drops or purges the Python references into the map first. (#702)
- require_no_pie(operation) — raise PIEActiveError ("PIE_ACTIVE: ... Stop PIE first") while PIE runs, the
  refusal VibeUE's asset-writing services give; put it at the top of asset-writing scripts. (#705)
- pie_session() / capture_game() / game_world() — `async with vibeue.pie_session(1280, 720) as s:`
  sets throttling, the PIE window size (in both places it must go), starts PIE, waits for the player
  controller and hides screen messages, and restores all of it on exit; `await
  vibeue.capture_game(path)` writes CaptureGameViewport to a PNG and returns the path.
- capture_poses() / contact_sheet() / PoseCamera — `await vibeue.capture_poses({name: (location,
  yaw, pitch)}, folder, size=(1920, 1080))` captures the running game from named camera poses at a
  fixed size whatever the window size (HighResShot), optionally with buffer views (Epic's
  SceneCaptureToolset.Capture), and restores the view target, HUD and cvars; contact_sheet() tiles
  the PNGs into one labelled image with the engine (no Python packages).
- measure_ab() / measure_ab_jobs() — GPU, game-thread and render-thread medians, spread and paired
  differences for two or more states alternated inside one PIE session, split across calls, with
  the first state, screen percentage and view always restored.
- wait_for() / wait_until() / wait_for_players() / waits() / cancel_all_waits() — non-blocking
  waits for gate harnesses (a Slate post-tick callback with a wall-clock deadline; never sleep on
  the game thread), and player_ids() for the PIE server's PlayerState ids.
- set_prop_pie() / get_prop() / set_array_prop() — property writes that do not rebuild a live PIE
  actor's components, reads that do not raise, and array writes that really mark the package dirty.
- dirty_snapshot() / dirty_delta() — bracket an audit to see which packages it dirtied.
- safe_save_packages(packages, roots=..., before=...) — save exactly the listed packages, one at a time and
  checked: refuses (writing nothing) a package outside roots, one already dirty in `before`, or one whose
  save would also write a package not listed (external actors, map build data; asked of the engine through
  PythonTools.get_package_save_info); names what was saved when a later save fails.
- fab_install_baseline() / wait_for_fab_install(listing_id, baseline, save=False) — opt-in: wait for the Fab
  plugin's own registration and end-of-install log records for one listing id, then report the packages that
  became dirty since the baseline (a Megascans / glTF / FBX import finishes UNSAVED and is gone after a restart)
  and, with save=True, save just those inside `roots` through safe_save_packages; reports only what it verified
  on disk and clean.
- viewport_state() / gate_session() — context managers that restore the viewport camera, FOV and
  exposure, and the background-throttling and PIE net-mode settings (gate_session also has
  enter()/exit() for a gate that spans several calls).
- mapping_context_priority() / canvas_slot() / set_canvas_slot() — small API-trap wrappers.
- run_args() / report() / report_path() / quit_editor() — for scripts run by
  scripts/run_isolated_editor.py: its --args as a dict, a JSON report written atomically (temp file, then
  rename), and a quit that answers its caller first and quits a tick later, refusing while packages are
  unsaved unless discard=True. (#720, #722) run_args() and report() work the same in its --commandlet mode
  (UnrealEditor-Cmd -run=pythonscript); quit_editor() is not needed there, the commandlet exits by itself.
"""

import asyncio
import base64
import contextlib
import gc
import hashlib
import inspect
import json
import math
import os
import re
import stat
import struct
import sys
import time
import zlib
from typing import Any, Callable, Optional

import unreal

_ZERO_BY_TYPE = {
    "string": "",
    "number": 0,
    "integer": 0,
    "boolean": False,
    "object": {},
    "array": [],
}


def _parse_schema_entry(raw):
    if isinstance(raw, str):
        try:
            raw = json.loads(raw)
        except ValueError:
            return None
    if isinstance(raw, dict):
        return raw
    return None


def _all_schema_entries():
    """Toolset schema dicts from get_all_toolset_json_schemas(), which returns ONE JSON string
    holding a list of {name, version, description, tools} entries (not a list of strings)."""
    raw = unreal.ToolsetRegistry.get_all_toolset_json_schemas()
    if isinstance(raw, (str, bytes)) or not hasattr(raw, "__iter__"):
        try:
            doc = json.loads(str(raw))
        except ValueError:
            return []
        items = doc if isinstance(doc, list) else [doc]
    else:
        items = list(raw)
    return [e for e in (_parse_schema_entry(item) for item in items) if e]


def list_toolset_names():
    """Names of every registered toolset, parsed from get_all_toolset_json_schemas()."""
    names = []
    for parsed in _all_schema_entries():
        name = parsed.get("name") or parsed.get("toolsetName") or parsed.get("toolset_name")
        if name:
            names.append(name)
    return names


def get_toolset_schema(toolset_name):
    """Full JSON schema (as a dict) for one toolset, looked up by its namespaced NAME string.

    Accepts 'EditorToolset.EditorAppToolset' style names (the same string execute_tool takes);
    falls back to a case-insensitive suffix match so 'EditorAppToolset' also resolves.
    """
    fallback = None
    wanted = toolset_name.lower()
    for parsed in _all_schema_entries():
        name = parsed.get("name") or parsed.get("toolsetName") or parsed.get("toolset_name") or ""
        if name.lower() == wanted:
            return parsed
        if name.lower().endswith(wanted) and fallback is None:
            fallback = parsed
    if fallback is not None:
        return fallback
    raise KeyError(
        "Toolset '{}' not found. Registered toolsets: {}".format(
            toolset_name, ", ".join(sorted(list_toolset_names()))))


def _find_tool_schema(toolset_schema, tool_name):
    tools = None
    for key in ("tools", "functions", "toolSchemas"):
        candidate = toolset_schema.get(key)
        if isinstance(candidate, list):
            tools = candidate
            break
    if tools is None:
        return None
    wanted = tool_name.lower()
    for entry in tools:
        entry = _parse_schema_entry(entry)
        if not entry:
            continue
        name = entry.get("name") or entry.get("toolName") or ""
        # Tool names come fully qualified ("EditorToolset.EditorAppToolset.CaptureViewport");
        # match the bare tool name execute_tool takes as well.
        if name.lower() == wanted or name.rsplit(".", 1)[-1].lower() == wanted:
            return entry
    return None


def _synth_value(prop):
    """Best-effort neutral value for a schema property: default > first enum value > recursive
    object build > typed zero."""
    prop = _parse_schema_entry(prop) or {}
    if "default" in prop:
        return prop["default"]
    enum = prop.get("enum")
    if isinstance(enum, list) and enum:
        return enum[0]
    ptype = prop.get("type", "string")
    if ptype == "object":
        return {name: _synth_value(sub) for name, sub in (prop.get("properties") or {}).items()}
    return _ZERO_BY_TYPE.get(ptype, "")


def _fill_args_from_schema(tool_schema, args):
    """Fill missing params so bare calls work (issue #545): optional params always; required params
    when a neutral value is synthesizable (default, enum, object, bool/number/array — the classes
    the engine toolsets over-declare as required). Required STRINGS with no default stay caller's
    responsibility — but they are reported in ONE error naming all of them, with the full schema,
    instead of the engine's one-param-per-attempt loop."""
    input_schema = (tool_schema.get("inputSchema") or tool_schema.get("input_schema")
                    or tool_schema.get("parameters") or {})
    input_schema = _parse_schema_entry(input_schema) or {}
    properties = input_schema.get("properties") or {}
    required = set(input_schema.get("required") or [])

    missing_required = []
    for name in sorted(required):
        if name in args:
            continue
        prop = _parse_schema_entry(properties.get(name)) or {}
        if "default" in prop or prop.get("enum") or prop.get("type") in (
                "object", "boolean", "number", "integer", "array"):
            args[name] = _synth_value(prop)
        else:
            missing_required.append(name)
    if missing_required:
        raise ValueError(
            "Missing required param(s) {} for tool '{}'. Input schema: {}".format(
                missing_required, tool_schema.get("name", "?"), json.dumps(input_schema)))

    for name, prop in properties.items():
        if name in args:
            continue
        args[name] = _synth_value(prop)
    return args


def _decode_stable(value):
    """json.loads until the value stops being a JSON string (issue #548)."""
    for _ in range(4):
        if not isinstance(value, str):
            return value
        stripped = value.strip()
        if not stripped or stripped[0] not in "[{\"" :
            return value
        try:
            value = json.loads(stripped)
        except ValueError:
            return value
    return value


def exec_tool(toolset_name, tool_name, args=None, unwrap=True):
    """Execute a ToolsetRegistry tool with schema-aware arg filling and normalized decoding.

    Returns the tool's decoded returnValue (or the whole decoded result dict if unwrap=False /
    there is no returnValue key). Raises RuntimeError on tool errors.
    """
    args = dict(args or {})
    try:
        tool_schema = _find_tool_schema(get_toolset_schema(toolset_name), tool_name)
    except KeyError:
        raise
    if tool_schema is not None:
        _fill_args_from_schema(tool_schema, args)

    res = unreal.ToolsetRegistry.execute_tool(toolset_name, tool_name, json.dumps(args))
    if res.error:
        raise RuntimeError("{}::{} failed: {}".format(toolset_name, tool_name, res.error))
    if not res.is_complete:
        # The editor toolsets complete synchronously; a pending result here means a genuinely
        # async tool — hand the raw result back rather than blocking the game thread.
        return res

    out = _decode_stable(res.get_value_as_json_string())
    if unwrap and isinstance(out, dict) and "returnValue" in out:
        return _decode_stable(out["returnValue"])
    return out


# --- PIE worlds ------------------------------------------------------------------------------

def role(actor):
    """The net role of an actor as a string (e.g. 'NetRole.ROLE_AUTHORITY').

    A 2-client PIE run is Standalone by default: BOTH worlds' actors read ROLE_AUTHORITY. Check
    this before claiming a networked (server/client) result. Returns "" if the actor has no
    readable role property.
    """
    try:
        return str(actor.get_editor_property("role"))
    except Exception:
        return ""


def pie_worlds():
    """The live Play-In-Editor worlds, keyed by net role.

    Returns {"server": UWorld|None, "clients": [UWorld, ...], "all": [UWorld, ...],
    "local": UWorld|None}. The real PIE worlds have get_path_name() paths starting '/Game/' with
    'UEDPIE_<N>_' in them: N=0 is the server (dedicated) or the listen host, N>=1 are clients,
    ordered by N. Matching PIE worlds by name grabs one of the ~100 stale /Memory/UEDPIE_* shells
    (0 actors) that linger in a session, so this filters on the /Game/ path instead. "local" is the
    editor's own game world from UnrealEditorSubsystem.get_game_world().
    """
    marker = "UEDPIE_"
    indexed = []
    for world in unreal.ObjectIterator(unreal.World):
        try:
            path = world.get_path_name()
        except Exception:
            continue
        if not path.startswith("/Game/") or marker not in path:
            continue
        rest = path[path.find(marker) + len(marker):]
        digits = ""
        for ch in rest:
            if ch.isdigit():
                digits += ch
            else:
                break
        if not digits:
            continue
        indexed.append((int(digits), world))
    indexed.sort(key=lambda pair: pair[0])

    server = None
    clients = []
    for n, world in indexed:
        if n == 0 and server is None:
            server = world
        elif n >= 1:
            clients.append(world)

    local = None
    try:
        local = unreal.get_editor_subsystem(unreal.UnrealEditorSubsystem).get_game_world()
    except Exception:
        local = None

    return {"server": server, "clients": clients, "all": [w for _, w in indexed], "local": local}


# --- Async engine tools ----------------------------------------------------------------------

_PENDING = {}


async def exec_tool_await(toolset_name, tool_name, args=None, unwrap=True):
    """Call a ToolsetRegistry tool from a script that uses top-level await, and wait for its result.

    The editor ticks while this waits, so a genuinely-async tool (e.g.
    EditorAppToolset.CaptureAssetImage) finishes here, in one execute_python call:

        import vibeue
        image = await vibeue.exec_tool_await("EditorToolset.EditorAppToolset", "CaptureAssetImage", {...})

    Args are schema-filled and the result decoded exactly like exec_tool(). Raises RuntimeError on a
    tool error.
    """
    args = dict(args or {})
    tool_schema = _find_tool_schema(get_toolset_schema(toolset_name), tool_name)
    if tool_schema is not None:
        _fill_args_from_schema(tool_schema, args)
    res = unreal.ToolsetRegistry.execute_tool(toolset_name, tool_name, json.dumps(args))
    while not res.is_complete and not res.error:
        await asyncio.sleep(0)
    if res.error:
        raise RuntimeError("{}::{} failed: {}".format(toolset_name, tool_name, res.error))
    out = _decode_stable(res.get_value_as_json_string())
    if unwrap and isinstance(out, dict) and "returnValue" in out:
        return _decode_stable(out["returnValue"])
    return out


def exec_tool_async(toolset_name, tool_name, args=None, key=None):
    """Fire a genuinely-async ToolsetRegistry tool and stash its pending result for a later collect.

    Some engine tools (e.g. EditorAppToolset.CaptureAssetImage) never reach is_complete inside a
    script without an await — the editor does not tick mid-script. Fire on one call with this, then
    collect_tool_result(key) on the NEXT call, or await exec_tool_await() in one call instead. Args are schema-filled exactly like exec_tool(). The
    raw result object is stored in the module-level _PENDING dict (which persists across calls) under
    `key`, defaulting to "<toolset>.<tool>". Returns the key.
    """
    args = dict(args or {})
    if key is None:
        key = "{}.{}".format(toolset_name, tool_name)
    tool_schema = _find_tool_schema(get_toolset_schema(toolset_name), tool_name)
    if tool_schema is not None:
        _fill_args_from_schema(tool_schema, args)
    _PENDING[key] = unreal.ToolsetRegistry.execute_tool(toolset_name, tool_name, json.dumps(args))
    return key


def collect_tool_result(key, unwrap=True):
    """Decoded value of an exec_tool_async() fire stashed under `key`.

    Returns None while the result is still pending (is_complete False) — poll again next call. Once
    complete, returns the decoded returnValue (or the whole decoded dict if unwrap=False / there is
    no returnValue key), using the same stable-decode/unwrap logic as exec_tool(). Raises
    RuntimeError with the engine error string on failure, and KeyError if nothing was fired under
    `key`. A completed or failed result is dropped from _PENDING; a pending one is kept.
    """
    if key not in _PENDING:
        raise KeyError(
            "No pending async result under key '{}'. Fire exec_tool_async() first.".format(key))
    res = _PENDING[key]
    if res.error:
        del _PENDING[key]
        raise RuntimeError("async tool under '{}' failed: {}".format(key, res.error))
    if not res.is_complete:
        return None
    out = _decode_stable(res.get_value_as_json_string())
    del _PENDING[key]
    if unwrap and isinstance(out, dict) and "returnValue" in out:
        return _decode_stable(out["returnValue"])
    return out


def exec_tool_collect(toolset_name, tool_name, args=None, key=None):
    """Fire an engine tool and try to collect its result in the SAME call.

    A one-call convenience over exec_tool_async()/collect_tool_result(): fires the tool, then
    collects immediately if it already completed (a synchronous editor tool) and returns the decoded
    value; otherwise returns the pending key to pass to collect_tool_result() on a later call (a
    genuinely-async tool cannot finish here — the editor does not tick mid-script). Raises like
    collect_tool_result() on a tool error.
    """
    fired_key = exec_tool_async(toolset_name, tool_name, args=args, key=key)
    res = _PENDING[fired_key]
    if res.error or res.is_complete:
        return collect_tool_result(fired_key, unwrap=True)
    return fired_key


# --- Asset GC roots held by Python globals ---------------------------------------------------
#
# Namespace note: inside execute_python, __name__ == "__main__" but globals() is NOT
# sys.modules["__main__"].__dict__ — the script runs in a SEPARATE dict. UE 5.9's execute_python
# gives each call a fresh one, so a script global roots an asset only until that call ends (and
# across an `await` inside it); a global in an imported module, or in __main__, lives on. So
# `import __main__` never sees the script's own globals. These helpers resolve the CALLER's globals
# via the call stack AND scan __main__ as a fallback.
#
# Self-test (one execute_python call):
#   import unreal, vibeue
#   held = unreal.load_asset("/Game/UI/W_Prompt")            # a script global now roots the asset
#   found = vibeue.python_globals_holding("/Game/UI/W_Prompt")   # -> ['held']
#   [found, vibeue.release_globals(found)]                        # -> [['held'], ['held']]

def _script_namespaces():
    """The namespace dicts an execute_python global might live in, most-relevant first.

    Returns the CALLER's globals (found by walking the stack back past vibeue's own frames — the
    execute_python script namespace, a dict that is not sys.modules['__main__'])
    followed by sys.modules['__main__'].__dict__ as a fallback, deduplicated by dict identity.
    """
    module_ns = globals()
    namespaces = []
    seen = set()

    def _add(namespace):
        if isinstance(namespace, dict) and id(namespace) not in seen:
            seen.add(id(namespace))
            namespaces.append(namespace)

    frame = inspect.currentframe()
    walker = frame.f_back if frame is not None else None
    try:
        while walker is not None:
            if walker.f_globals is not module_ns:
                _add(walker.f_globals)
                break
            walker = walker.f_back
    finally:
        del frame
        del walker
    try:
        _add(sys.modules["__main__"].__dict__)
    except Exception:
        pass
    return namespaces


def python_globals_holding(asset_or_path):
    """Names of execute_python script globals that reference the given asset (a GC root).

    Accepts a loaded unreal.Object or an asset path (either the package form '/Game/Path/Name' or
    the object form '/Game/Path/Name.Name'). Scans the caller's script namespace and __main__ (see
    _script_namespaces) and returns the names whose value is that object, or is any unreal.Object
    whose get_path_name() matches the given path — deduplicated across namespaces.
    delete_asset_unattended refuses an asset still held by such a global; feed this list to
    release_globals() to free it.
    """
    wanted_obj = asset_or_path if isinstance(asset_or_path, unreal.Object) else None
    wanted_paths = set()
    if isinstance(asset_or_path, str):
        wanted_paths.add(asset_or_path)
        leaf = asset_or_path.rsplit("/", 1)[-1]
        if "." not in leaf:
            wanted_paths.add("{}.{}".format(asset_or_path, leaf))
    elif wanted_obj is not None:
        try:
            wanted_paths.add(wanted_obj.get_path_name())
        except Exception:
            pass

    hits = []
    seen_names = set()
    for namespace in _script_namespaces():
        for name, value in list(namespace.items()):
            if name.startswith("__") or name in seen_names:
                continue
            if wanted_obj is not None and value is wanted_obj:
                hits.append(name)
                seen_names.add(name)
                continue
            if isinstance(value, unreal.Object):
                try:
                    if value.get_path_name() in wanted_paths:
                        hits.append(name)
                        seen_names.add(name)
                except Exception:
                    pass
    return hits


def release_globals(names, namespace=None):
    """del the named script globals and collect_garbage(), freeing the GC roots they held.

    Pass the names python_globals_holding() returned. Deletes each name from every namespace that
    holds it (the caller's execute_python script namespace and __main__; see
    _script_namespaces), so a name defined in both is fully released. Pass an explicit `namespace`
    dict to delete from only that dict instead. Returns the names actually deleted (a name present
    in none is skipped). Run before retrying delete_asset_unattended on an asset it refused as
    rooted.
    """
    namespaces = [namespace] if isinstance(namespace, dict) else _script_namespaces()
    released = []
    for name in names:
        for ns in namespaces:
            if name in ns:
                del ns[name]
                if name not in released:
                    released.append(name)
    unreal.SystemLibrary.collect_garbage()
    return released


# --- Guarded level load ------------------------------------------------------------------------
#
# A map that is loaded as an ASSET (EditorLoadingAndSavingUtils.save_map Save-As, placed Level
# Instances, unreal.load_asset on a map path) stays resident, and the engine's stale-world check on
# the NEXT level load is a FATAL, not a warning ("World Memory Leaks", EditorServer.cpp).
# collect_garbage alone leaves such a map; unload_packages releases it once no Python variable holds
# it (python_globals_holding, release_globals). So the safe move is to not load a level while one is
# resident: release it first, or restart the editor. An editor whose host releases such maps before
# every load (unreal.PythonTools.host_releases_resident_maps(), set through the console variable
# VibeUE.HostReleasesResidentMaps) makes that load safe, so the check defers to it. (#613, #685)

class LevelLoadRefused(RuntimeError):
    """safe_load_level() refused to load: a map is resident, or the target does not exist."""


def _map_package_name(path):
    """'/Game/Maps/Foo.Foo' or '/Game/Maps/Foo' -> '/Game/Maps/Foo' (the long package name)."""
    path = str(path).strip()
    leaf = path.rsplit("/", 1)[-1]
    if "." in leaf:
        path = path[: len(path) - len(leaf)] + leaf.split(".", 1)[0]
    return path


def _open_level_package():
    """Package name of the editor world ('/Temp/Untitled_1', '/Game/Maps/Foo'), or '' if none."""
    try:
        world = unreal.get_editor_subsystem(unreal.UnrealEditorSubsystem).get_editor_world()
    except Exception:
        return ""
    if world is None:
        return ""
    try:
        return str(world.get_outermost().get_name())
    except Exception:
        return _map_package_name(world.get_path_name())


def _dirty_map_package_names():
    try:
        return [str(p.get_name()) for p in unreal.EditorLoadingAndSavingUtils.get_dirty_map_packages()]
    except Exception:
        return []


def _registry_assets(package):
    """AssetData of every asset in a package, per the asset registry ([] when none)."""
    found = unreal.AssetRegistryHelpers.get_asset_registry().get_assets_by_package_name(package)
    # A bool UFUNCTION with an out-param comes back as the list on success and None on failure;
    # unwrap a tuple too, in case a binding ever returns (bool, list).
    if isinstance(found, tuple):
        found = next((x for x in reversed(found) if not isinstance(x, bool)), None)
    return list(found or [])


def _registry_has_map(package):
    """True when the asset registry has a World in the package."""
    for asset in _registry_assets(package):
        try:
            if str(asset.asset_class_path.asset_name) == "World":
                return True
        except Exception:
            pass
    return False


def _unsaved_changes_policy(open_pkg, discard_temp):
    """(policy or None, reason) for load_level. None = no such enum in this engine (before 5.9).

    FAIL is always passed, never left to the default: the default was FAIL in the 5.9 previews and is DISCARD
    in the 5.9.0 release (LevelEditorSubsystem.h), where a plain load_level drops a dirty map's changes.

    DISCARD only when the open level is a /Temp/ level (a never-saved scratch world, e.g. a
    turnaround or preview render) AND every dirty map package is under /Temp/ too: discarding is
    then losing nothing anyone saved. A dirty real map keeps the engine's refusal (FAIL).
    """
    policy_enum = getattr(unreal, "LevelEditorUnsavedChangesPolicy", None)   # new in 5.9
    if policy_enum is None:
        return None, ""
    if not discard_temp or not open_pkg.startswith("/Temp/"):
        return policy_enum.FAIL, ""
    real_dirty = [p for p in _dirty_map_package_names() if not p.startswith("/Temp/")]
    if real_dirty:
        raise LevelLoadRefused(
            "safe_load_level: the open level {} is a temporary level, but real maps also have unsaved "
            "changes ({}). Save them (unreal.EditorLoadingAndSavingUtils.save_dirty_packages(True, True)) "
            "or load with load_level(path, unreal.LevelEditorUnsavedChangesPolicy.DISCARD) if losing "
            "them is intended.".format(open_pkg, ", ".join(real_dirty)))
    return policy_enum.DISCARD, "discarded the temporary level {}".format(open_pkg)


def safe_load_level(level_path, *, allow_resident_target=False, discard_temp=True):
    """Load a level with LevelEditorSubsystem.load_level, refusing when that would crash the editor.

    Reads unreal.PythonTools.get_resident_maps() (map worlds resident besides the open level: the
    resident_maps reply list minus streaming sublevels of the open level, which a level change unloads
    with it) and raises LevelLoadRefused, loading
    nothing, when:
      - any resident map is NOT the target (that is the fatal "World Memory Leaks" shape); the
        message lists them and how to release them;
      - the TARGET itself is resident, unless allow_resident_target=True (issue #613 shape: loading
        a map that is already resident as an asset);
      - level_path is empty, or the asset registry has no map at that package path;
      - the open level is a /Temp/ level but a real map also has unsaved changes (see below).
    With unreal.PythonTools.host_releases_resident_maps() true, the two resident checks are skipped:
    the host releases those maps before the load, and when it cannot, load_level returns False and the
    editor log says why. Without it, release a resident map with
    unreal.EditorLoadingAndSavingUtils.unload_packages once no Python variable holds it.

    Unsaved changes (issue #680): the load is refused (policy FAIL) while the open level has unsaved changes
    ("LoadLevel: There are unsaved level changes in /Temp/... Save them before loading a level, or
    load it with UnsavedChangesPolicy"). With discard_temp=True (default), when the open level is a
    never-saved /Temp/ level (a scratch world from a turnaround, preview or new_level) and no real map
    is dirty, it loads with unreal.LevelEditorUnsavedChangesPolicy.DISCARD (5.9). A dirty REAL map
    is never discarded: the engine still refuses, and the exception names the packages. Save first,
    or call load_level(path, unreal.LevelEditorUnsavedChangesPolicy.SAVE / DISCARD) yourself.
    Otherwise calls load_level and returns its bool.

    To reload the OPEN map from disk (dropping its unsaved changes), use safe_reload_level(confirm_discard=True)
    instead: this function never discards a dirty real map, and reload_packages() on the open map can fatal.

        import unreal, vibeue
        vibeue.safe_load_level("/Game/Maps/RunMap_01")
    """
    if not isinstance(level_path, str) or not level_path.strip():
        raise LevelLoadRefused("safe_load_level: level_path must be a non-empty package path such as /Game/Maps/Foo")
    target_pkg = _map_package_name(level_path)
    if not target_pkg.startswith("/"):
        raise LevelLoadRefused("safe_load_level: '{}' is not a long package path (expected /Game/...)".format(level_path))

    host_releases = unreal.PythonTools.host_releases_resident_maps()
    resident = [] if host_releases else [str(m) for m in unreal.PythonTools.get_resident_maps()]
    others = [m for m in resident if _map_package_name(m) != target_pkg]
    # each refusal says how to release the map, not only to restart
    release = ("Release a map first: drop the Python variables that hold it (vibeue.python_globals_holding, "
               "vibeue.release_globals), then unreal.EditorLoadingAndSavingUtils.unload_packages("
               "[unreal.find_package(path)]); or restart the editor.")
    if others:
        raise LevelLoadRefused(
            "safe_load_level: refusing to load '{}': {} map(s) other than the open level are resident "
            "({}). A level load can fail Unreal's fatal World Memory Leaks check if one cannot be released. {}".format(
                target_pkg, len(others), ", ".join(others), release))
    if resident and not allow_resident_target:
        raise LevelLoadRefused(
            "safe_load_level: refusing to load '{}': the target map is itself resident as an asset ({}). "
            "{} Or pass allow_resident_target=True if you know this load is safe.".format(
                target_pkg, ", ".join(resident), release))

    if not _registry_has_map(target_pkg):
        raise LevelLoadRefused(
            "safe_load_level: no map at '{}' in the asset registry; nothing was loaded".format(target_pkg))

    policy, note = _unsaved_changes_policy(_open_level_package(), discard_temp)
    subsystem = unreal.get_editor_subsystem(unreal.LevelEditorSubsystem)
    if policy is None:
        return subsystem.load_level(level_path)
    if note:
        unreal.log("vibeue.safe_load_level: {}".format(note))
    return subsystem.load_level(level_path, policy)


# --- Guarded new level -------------------------------------------------------------------------
#
# LevelEditorSubsystem.new_level and new_level_from_template build the new world in a package that
# MakeUniqueObjectName names /Temp/Untitled_N, then save it with UEditorLoadingAndSavingUtils::SaveMap. The
# /Temp/ mount point is the project's Saved/ folder. When Saved/Untitled_N.umap exists on disk (a scratch
# level once saved there), SaveWorld (FileHelpers.cpp) takes its Save-As branch and DUPLICATES the world into
# the target package instead of renaming it: new_level still returns True, but the editor stays on
# /Temp/Untitled_N and the new map is resident as an asset, so the next level change fatals the editor
# ("World Memory Leaks"). A project whose Saved/ held Untitled_2.umap met it as "the second new_level call of
# a session". new_level also throws the open level's unsaved changes away without asking, and NewMap does not
# go through FEditorFileUtils::LoadMap, so a host's VibeUE.HostReleasesResidentMaps does not cover it.
# safe_new_level() checks before the call and reads the result back after it.


class NewLevelIncomplete(RuntimeError):
    """safe_new_level() called new_level, but the editor did not end on the new map with nothing resident.

    .state is the read-back: {"created": False, "target", "level", "engine_result", "on_disk", "recovered",
    "released", "resident_maps", "stale_temp_maps", "notes"}. Load NO level while state["resident_maps"] is
    not empty: release them (unreal.EditorLoadingAndSavingUtils.unload_packages([unreal.find_package(path)])
    once no Python variable holds them) or relaunch the editor onto the target map.
    """

    def __init__(self, message, state=None):
        super().__init__(message)
        self.state = state or {}


def _stale_temp_maps():
    """Saved/Untitled*.umap files: /Temp/Untitled_N packages that exist on disk (see above)."""
    try:
        saved = unreal.Paths.convert_relative_path_to_full(unreal.Paths.project_saved_dir())
        return sorted(name for name in os.listdir(saved) if name.startswith("Untitled") and name.endswith(".umap"))
    except Exception:
        return []


def _map_file(package):
    """The .umap file a /Game/ package is saved to, or '' for another mount point."""
    if not package.startswith("/Game/"):
        return ""
    content = unreal.Paths.convert_relative_path_to_full(unreal.Paths.project_content_dir())
    return os.path.join(content, package[len("/Game/"):] + ".umap")


def _new_level_leftovers(target, level):
    """Map packages resident besides the open level, plus the target when it is loaded but not open."""
    leftovers = {_map_package_name(m) for m in unreal.PythonTools.get_resident_maps()}
    if level != target:
        try:
            if unreal.find_package(target) is not None:
                leftovers.add(target)
        except Exception:
            pass
    return sorted(leftovers)


def _new_level_incomplete(state, why):
    state["created"] = False
    if state["resident_maps"]:
        advice = ("Load NO level now: release the resident map(s) first (unreal.EditorLoadingAndSavingUtils."
                  "unload_packages([unreal.find_package(path)]) once no Python variable holds them), or relaunch "
                  "the editor onto {}.".format(state["target"]))
    else:
        advice = "Nothing is resident; vibeue.safe_load_level('{}') opens the map if it was saved.".format(
            state["target"])
    return NewLevelIncomplete("safe_new_level: {} (open level {}, saved {}, resident {}). {}".format(
        why, state["level"] or "none", state["on_disk"], ", ".join(state["resident_maps"]) or "none", advice),
        state)


def safe_new_level(level_path, *, template=None, partitioned=False, discard_temp=True, recover=True):
    """Create, save and open a new map, refusing what would lose work or crash, and proving the result.

    Uses LevelEditorSubsystem.new_level(level_path, partitioned), or new_level_from_template(level_path,
    template) when template is given (e.g. "/Engine/Maps/Templates/Template_Default": floor, sky, light,
    player start). Raises LevelLoadRefused, creating and changing nothing, when:
      - PIE is running;
      - level_path is empty, not a long package path, or under /Temp/;
      - an asset already exists at level_path (new_level never overwrites);
      - template is given and the asset registry has no map there;
      - any map is resident besides the open level (unreal.PythonTools.get_resident_maps()): destroying the
        open world can then FATAL the editor. Unlike safe_load_level this does not defer to
        VibeUE.HostReleasesResidentMaps, because new_level does not go through the host's map load;
      - a real map has unsaved changes (new_level throws the open level away without asking), or the open
        /Temp/ level has unsaved changes and discard_temp=False.

    Then it reads back the open level, the resident maps and the asset registry. The engine can return True
    and still leave the editor on /Temp/Untitled_N with the new map resident: its save becomes a Save-As
    duplicate when Saved/Untitled_N.umap exists on disk. With recover=True (default) it unloads the
    leftover maps (none has unsaved changes: that was refused above) and opens the new map with load_level
    (DISCARD for the scratch /Temp level). Returns

        {"created": True, "target", "level": <the new map>, "engine_result", "on_disk": True,
         "recovered": bool, "released": [packages unloaded], "resident_maps": [],
         "stale_temp_maps": ["Untitled_2.umap", ...], "notes": [...]}

    and raises NewLevelIncomplete (its .state has the same keys) when the editor does not end on the new
    map with nothing resident, or at once with recover=False. Then load no level while
    .state["resident_maps"] is not empty; relaunch the editor onto the map if they cannot be released.

        import vibeue
        vibeue.safe_new_level("/Game/Maps/Test_01")
        vibeue.safe_new_level("/Game/Maps/Test_02", template="/Engine/Maps/Templates/Template_Default")
    """
    if _pie_running():
        raise LevelLoadRefused("safe_new_level: PIE is running; stop PIE first (EditorToolset.EditorAppToolset.StopPIE)")
    if not isinstance(level_path, str) or not level_path.strip():
        raise LevelLoadRefused("safe_new_level: level_path must be a non-empty package path such as /Game/Maps/Foo")
    target = _map_package_name(level_path)
    if not target.startswith("/") or target.startswith("/Temp/") or target.count("/") < 2:
        raise LevelLoadRefused(
            "safe_new_level: '{}' is not a long package path for a saved map (expected /Game/...)".format(level_path))
    map_file = _map_file(target)
    if _registry_assets(target) or (map_file and os.path.exists(map_file)):
        raise LevelLoadRefused(
            "safe_new_level: an asset already exists at '{}'; nothing was created. Pick another path, or open "
            "another map and delete it first (unreal.AssetDiscoveryService.delete_asset_unattended).".format(target))
    template_pkg = _map_package_name(template) if template else ""
    if template and not _registry_has_map(template_pkg):
        raise LevelLoadRefused(
            "safe_new_level: no map at template '{}' in the asset registry; nothing was created".format(template))
    resident = sorted({_map_package_name(m) for m in unreal.PythonTools.get_resident_maps()})
    if resident:
        raise LevelLoadRefused(
            "safe_new_level: refusing to create '{}': {} map(s) other than the open level are resident ({}). "
            "Creating a level now can FATAL the editor (World Memory Leaks). Release a map first: drop the Python "
            "variables that hold it (vibeue.python_globals_holding, vibeue.release_globals), then "
            "unreal.EditorLoadingAndSavingUtils.unload_packages([unreal.find_package(path)]); or restart the "
            "editor.".format(target, len(resident), ", ".join(resident)))
    dirty = _dirty_map_package_names()
    real_dirty = [p for p in dirty if not p.startswith("/Temp/")]
    if real_dirty:
        raise LevelLoadRefused(
            "safe_new_level: refusing to create '{}': maps have unsaved changes ({}), and new_level throws the "
            "open level away without asking. Save them (unreal.EditorLoadingAndSavingUtils.save_dirty_packages("
            "True, False)) or discard them (vibeue.safe_reload_level(confirm_discard=True)) first.".format(
                target, ", ".join(real_dirty)))
    if dirty and not discard_temp:
        raise LevelLoadRefused(
            "safe_new_level: refusing to create '{}': the temporary level(s) {} have unsaved changes and "
            "discard_temp=False.".format(target, ", ".join(dirty)))

    before = _open_level_package()
    stale = _stale_temp_maps()
    subsystem = unreal.get_editor_subsystem(unreal.LevelEditorSubsystem)
    if template_pkg:
        engine_result = bool(subsystem.new_level_from_template(target, template_pkg))
    else:
        engine_result = bool(subsystem.new_level(target, bool(partitioned)))
    level = _open_level_package()
    state = {"created": False, "target": target, "level": level, "engine_result": engine_result,
             "on_disk": _registry_has_map(target), "recovered": False, "released": [],
             "resident_maps": _new_level_leftovers(target, level), "stale_temp_maps": stale, "notes": []}
    if not engine_result and level == before and not state["on_disk"] and not state["resident_maps"]:
        raise LevelLoadRefused("safe_new_level: new_level returned False and changed nothing; the Output Log "
                               "(LogLevelEditorSubsystem) has the engine's reason")
    if level == target and state["on_disk"] and not state["resident_maps"]:
        state["created"] = True
        unreal.log("vibeue.safe_new_level: created and opened {}".format(target))
        return state

    if level != target and level.startswith("/Temp/Untitled"):
        stale_file = level.rsplit("/", 1)[-1] + ".umap"
        why = ""
        if stale_file in stale:
            why = ": Saved/{} exists on disk, so the engine saved a duplicate of the new world".format(stale_file)
        state["notes"].append("the engine left the editor on {}{}".format(level, why))
    if not recover:
        raise _new_level_incomplete(state, "the editor is not on the new map with nothing resident (recover=False)")

    dirty_now = set(_dirty_map_package_names())
    for pkg in list(state["resident_maps"]):
        if pkg in dirty_now:
            raise _new_level_incomplete(state, "{} is resident with unsaved changes; not unloading it".format(pkg))
        package = unreal.find_package(pkg)
        if package is not None:
            unreal.EditorLoadingAndSavingUtils.unload_packages([package])
            state["released"].append(pkg)
        package = None
    gc.collect()
    state["level"] = _open_level_package()
    state["resident_maps"] = _new_level_leftovers(target, state["level"])
    if state["resident_maps"]:
        raise _new_level_incomplete(state, "unload_packages did not release every leftover map (a Python variable "
                                           "may hold one: vibeue.python_globals_holding)")
    if state["level"] != target:
        if not state["on_disk"]:
            raise _new_level_incomplete(state, "no map was saved at the target")
        policy, note = _unsaved_changes_policy(state["level"], True)
        if policy is None:
            subsystem.load_level(target)
        else:
            subsystem.load_level(target, policy)
        state["notes"].append("opened {} with load_level{}".format(target, " ({})".format(note) if note else ""))
    state["level"] = _open_level_package()
    state["resident_maps"] = _new_level_leftovers(target, state["level"])
    state["recovered"] = True
    if state["level"] == target and state["on_disk"] and not state["resident_maps"]:
        state["created"] = True
        unreal.log_warning("vibeue.safe_new_level: recovered: {}; released {}".format(
            "; ".join(state["notes"]) or "-", ", ".join(state["released"]) or "nothing"))
        return state
    raise _new_level_incomplete(state, "the editor did not end on the new map with nothing resident after the recovery")


# --- Long-running jobs and waiting for an idle editor (issue #700) -----------------------------
#
# A call that outlives the MCP client's timeout ("The operation timed out") leaves the agent not knowing
# whether the work happened, and a resend can do it twice. start_job() runs the work as a task on the
# editor's own asyncio loop, the loop execute_python scripts run on. The engine polls that loop from its
# core ticker for as long as the loop has a task, so a job keeps running after the call that started it
# has returned, between calls and while no script runs (measured on UE 5.9: a task awaiting
# asyncio.sleep and one awaiting call_tool both advanced between calls). A job's state lives in a registry
# on the unreal module, so it survives importlib.reload(vibeue) and the fresh namespace of every call, and
# in one JSON file per key under Saved/VibeUE/Jobs (see _job_file), which a later editor session (or a
# shell) can still read.
#
# A job shares the game thread with the editor: it runs only while it awaits. Give a long loop an
# `await asyncio.sleep(0)` per step, or the editor (and every MCP call) waits for the step to finish.
# That yields to the loop, not for one frame: the engine resumes ready tasks several times per tick (UE 5.9:
# 1-4 asyncio.sleep(0) resumes per core-ticker tick), so several steps can share one frame.

_JOB_LOG_KEPT = 50
_JOB_FINISHED_KEPT = 50
_JOB_WRITE_INTERVAL_S = 1.0


class JobRefused(RuntimeError):
    """start_job() refused: a job with that key is already running."""


def _job_registry():
    """The live {"jobs": {key: Job}, "next_id": int, "current": ContextVar}, kept on the unreal module."""
    reg = getattr(unreal, "_vibeue_job_registry", None)
    if reg is None:
        import contextvars
        reg = {"jobs": {}, "next_id": 1, "current": contextvars.ContextVar("vibeue_current_job", default=None)}
        unreal._vibeue_job_registry = reg
    return reg


def _editor_loop():
    """The editor's asyncio loop: the running one inside a script, else the engine's shared editor loop."""
    try:
        return asyncio.get_running_loop()
    except RuntimeError:
        pass
    from _editor_asyncio.editor_event_loop_manager import EditorEventLoopManager
    return EditorEventLoopManager.get_or_create_loop()


def _utc_now() -> str:
    return time.strftime("%Y-%m-%dT%H:%M:%SZ", time.gmtime())


def _json_safe(value, depth: int = 0):
    """A JSON-ready copy: Unreal objects as their path, structs as text, containers recursively."""
    if depth > 8:
        return str(value)
    if value is None or isinstance(value, (bool, int, float, str)):
        return value
    if isinstance(value, dict):
        return {str(k): _json_safe(v, depth + 1) for k, v in value.items()}
    if isinstance(value, (list, tuple, set, frozenset)) or isinstance(value, unreal.Array):
        return [_json_safe(v, depth + 1) for v in value]
    if isinstance(value, unreal.Object):
        try:
            return value.get_path_name()
        except Exception:
            return str(value)
    if isinstance(value, unreal.StructBase):
        try:
            return value.export_text()
        except Exception:
            return str(value)
    return str(value)


def _jobs_dir() -> str:
    saved = unreal.Paths.convert_relative_path_to_full(unreal.Paths.project_saved_dir())
    return os.path.normpath(os.path.join(saved, "VibeUE", "Jobs"))


_JOB_FILE_PREFIX_MAX = 40       # the readable part of a job file's name; the digest carries the identity
_JOB_FILE_DIGEST_HEX = 16


def _job_file(key: str) -> str:
    """A job's record: Saved/VibeUE/Jobs/<readable prefix>-<digest of the exact key>.json.

    The prefix is the key with anything but letters, digits, "-", "_" and "." replaced by "_", cut to 40
    characters, for a person listing the folder. The digest (16 hex digits of the key's SHA-256) makes the
    name belong to this key alone: "bake pass" and "bake_pass", or "Bake" and "bake" on a file system that
    ignores case, used to share one file, and each read the other's record after an editor restart. It also
    keeps a long key within a file name's length and an empty one from being ".json".
    """
    digest = hashlib.sha256(key.encode("utf-8", "surrogatepass")).hexdigest()[:_JOB_FILE_DIGEST_HEX]
    prefix = "".join(ch if ch.isalnum() or ch in "-_." else "_" for ch in key)[:_JOB_FILE_PREFIX_MAX]
    return os.path.join(_jobs_dir(), "{}-{}.json".format(prefix or "job", digest))


def _legacy_job_file(key: str) -> str:
    """Where a job's record was written before file names carried a digest: <sanitized key>.json. Read only,
    and only believed when the record inside names this exact key (see job_status)."""
    safe = "".join(ch if ch.isalnum() or ch in "-_." else "_" for ch in key)
    return os.path.join(_jobs_dir(), safe + ".json")


def _read_job_record(path: str):
    """The JSON object in a job file, or None when the file is missing, unreadable or not an object."""
    try:
        with open(path, "r", encoding="utf-8") as handle:
            data = json.load(handle)
    except (OSError, ValueError):
        return None
    return data if isinstance(data, dict) else None


class Job(object):
    """One start_job() run. Read it with job_status(key); report from inside with job_progress().

    Attributes: key, description, status ("running", "done", "failed", "cancelled"), progress (any
    number you report, e.g. 0..1 or a step count), message, result (JSON-ready copy of what the coroutine
    returned), error (traceback text), started / finished (UTC), elapsed_s, and the last 50 log lines.
    """

    def __init__(self, key: str, description: str = ""):
        self.key = key
        self.description = description
        self.status = "running"
        self.progress = None
        self.message = ""
        self.result = None
        self.error = ""
        self.started = _utc_now()
        self.finished = ""
        self.file = _job_file(key)
        self._t0 = time.monotonic()
        self._t1 = None
        self._log = []
        self._task = None
        self._last_write = 0.0

    @property
    def elapsed_s(self) -> float:
        end = self._t1 if self._t1 is not None else time.monotonic()
        return round(end - self._t0, 2)

    @property
    def done(self) -> bool:
        return self.status != "running"

    def report(self, progress=None, message: Optional[str] = None) -> None:
        """Record progress and / or a status message (also written to the job file, at most once a second)."""
        if progress is not None:
            self.progress = progress
        if message is not None:
            self.message = str(message)
        self._write()

    def log(self, text: str) -> None:
        """Append a line to the job's log (the last 50 are kept) and to the Output Log."""
        line = "{} {}".format(time.strftime("%H:%M:%S"), text)
        self._log.append(line)
        del self._log[:-_JOB_LOG_KEPT]
        unreal.log("vibeue job {}: {}".format(self.key, text))
        self._write()

    def cancel(self) -> bool:
        """Cancel the job's task (it sees asyncio.CancelledError at its next await). False if already done."""
        if self.done or self._task is None:
            return False
        self._task.cancel()
        return True

    def to_dict(self, log_lines: int = 10) -> dict:
        return {"key": self.key, "description": self.description, "status": self.status,
                "progress": _json_safe(self.progress), "message": self.message, "result": self.result,
                "error": self.error, "started": self.started, "finished": self.finished,
                "elapsed_s": self.elapsed_s, "log": list(self._log[-log_lines:]) if log_lines else [],
                "file": self.file}

    def _write(self, force: bool = False) -> None:
        # The file belongs to the key's current job: one replaced under the same key (start_job(replace=True))
        # still finishes its cancellation, but must not write its state over the new job's record.
        if _job_registry()["jobs"].get(self.key) is not self:
            return
        now = time.monotonic()
        if not force and now - self._last_write < _JOB_WRITE_INTERVAL_S:
            return
        self._last_write = now
        try:
            os.makedirs(os.path.dirname(self.file), exist_ok=True)
            data = self.to_dict(log_lines=_JOB_LOG_KEPT)
            data["pid"] = os.getpid()
            temp = self.file + ".tmp"
            with open(temp, "w", encoding="utf-8") as handle:
                json.dump(data, handle, indent=1, default=str)
            os.replace(temp, self.file)
        except Exception as exc:
            unreal.log_warning("vibeue job {}: could not write {}: {}".format(self.key, self.file, exc))

    def __repr__(self) -> str:
        return "<vibeue.Job {!r} {} after {:.1f}s>".format(self.key, self.status, self.elapsed_s)


async def _run_job(job: Job, coro) -> None:
    reg = _job_registry()
    reg["current"].set(job)    # the task runs in its own context copy, so this marks only this job
    unreal.log("vibeue job {}: started".format(job.key))
    try:
        value = await coro
        job.result = _json_safe(value)
        job.status = "done"
    except asyncio.CancelledError:
        job.status = "cancelled"
        job.error = "cancelled"
    except Exception:
        import traceback
        job.status = "failed"
        job.error = traceback.format_exc()[-4000:]
    finally:
        _job_finished(job)


def _job_finished(job: Job) -> None:
    """Close a job's record once its status is final: times, the file, the log line, old records dropped."""
    reg = _job_registry()
    job._t1 = time.monotonic()
    job.finished = _utc_now()
    job._task = None
    job._write(force=True)
    unreal.log("vibeue job {}: {} after {:.1f} s".format(job.key, job.status, job.elapsed_s))
    finished = [k for k, j in reg["jobs"].items() if j.done]
    for old in finished[:-_JOB_FINISHED_KEPT]:
        reg["jobs"].pop(old, None)


def _job_task_done(job: Job, coro, task) -> None:
    """Task done-callback. A task cancelled before its first step never enters _run_job, so its cleanup
    never ran: the job would read "running" for ever, keep its key taken, and leave the work un-awaited."""
    coro.close()    # never started in that case (Python would warn about it); a no-op once it has run
    if job.done:
        return
    job.status = "cancelled"
    job.error = "cancelled"
    _job_finished(job)


def start_job(work, key: Optional[str] = None, *, description: str = "", replace: bool = False) -> dict:
    """Run a coroutine in the editor beyond the call that starts it, and return at once.

    work is a coroutine object (`build_level()`), or an async function, called as work(job) when it takes
    a parameter (so it can report progress) and as work() otherwise. The job runs on the editor's asyncio
    loop: it keeps running after this call returns, and every later call can read it by key.
    Returns job_status(key) right after the start. Raises JobRefused when a job with this key is still
    running, unless replace=True (the old one is cancelled first).

        import vibeue
        async def rebuild(job):
            for i, path in enumerate(paths):
                ...                                    # one step of real work
                job.report(i / len(paths), path)       # progress, message
                await asyncio.sleep(0)                 # yield (not one frame: see below)
            return {"rebuilt": len(paths)}
        vibeue.start_job(rebuild, "rebuild-materials")
        # ... any later call:
        vibeue.job_status("rebuild-materials")   # {"status": "running", "progress": 0.4, ...}

    From a shell: `python scripts/vibeue_client.py job rebuild-materials`. The job's state is also written
    to a JSON file of its own under Saved/VibeUE/Jobs, and job_status() reads it, so a job's last state is
    readable after an editor restart (it then reads "lost" if it was still running). The returned dict's
    "file" is that file's path: use it instead of building a name from the key, because the name ends in a
    digest of the exact key (so "bake pass" and "bake_pass" never share a record). The result is kept as a JSON-ready copy (objects as paths),
    so a finished job never pins Unreal objects. Inside the work, job_progress() / current_job() reach
    the job without a parameter. A job runs only while it awaits: give long loops an
    `await asyncio.sleep(0)` per step. Never time.sleep in a job. A step is not a frame: the engine resumes a
    job several times per tick, so pace once-per-frame work with unreal.register_ticker_callback.
    """
    reg = _job_registry()
    if key is None:
        key = "job-{}".format(reg["next_id"])
    key = str(key)
    reg["next_id"] += 1
    existing = reg["jobs"].get(key)
    if existing is not None and not existing.done:
        if not replace:
            if inspect.iscoroutine(work):
                work.close()   # never awaited otherwise: Python would warn about it
            raise JobRefused(
                "vibeue.start_job: a job '{}' is already running ({:.0f} s, status: {}). Read it with "
                "vibeue.job_status('{}'), stop it with vibeue.cancel_job('{}'), or pass replace=True.".format(
                    key, existing.elapsed_s, existing.message or existing.status, key, key))
        existing.cancel()

    coro = work
    if not inspect.iscoroutine(work):
        if not callable(work):
            raise TypeError("vibeue.start_job: work must be a coroutine or an async function, got {!r}".format(work))
        job_arg = False
        try:
            params = [p for p in inspect.signature(work).parameters.values()
                      if p.kind in (p.POSITIONAL_ONLY, p.POSITIONAL_OR_KEYWORD)]
            job_arg = bool(params)
        except (TypeError, ValueError):
            pass
        job_holder = Job(key, description)
        coro = work(job_holder) if job_arg else work()
        if not inspect.iscoroutine(coro):
            raise TypeError("vibeue.start_job: {!r} did not return a coroutine (is it `async def`?)".format(work))
        job = job_holder
    else:
        job = Job(key, description)

    reg["jobs"][key] = job
    job._write(force=True)
    job._task = _editor_loop().create_task(_run_job(job, coro))
    job._task.add_done_callback(lambda task: _job_task_done(job, coro, task))
    return job.to_dict()


def current_job() -> Optional[Job]:
    """The Job whose code is running right now (inside start_job work), else None."""
    return _job_registry()["current"].get()


def job_progress(progress=None, message: Optional[str] = None) -> bool:
    """Report progress on the current job from anywhere in its code; False outside a job."""
    job = current_job()
    if job is None:
        return False
    job.report(progress, message)
    return True


def job_status(key: str, log_lines: int = 10) -> dict:
    """The state of a start_job() job: {"key", "status", "progress", "message", "result", "error",
    "started", "finished", "elapsed_s", "log", "file"}.

    A job this editor session does not know is read from its file under Saved/VibeUE/Jobs (the "file" that
    start_job() and this dict name); one that was still "running" there reads "lost" (the editor restarted
    while it ran). Unknown everywhere: status "unknown".

    A record is returned only when it names exactly this key. A file written before job files carried a
    digest (<key with other characters as "_">.json) is still read on that condition, so an older job stays
    readable; when such a file holds a different key that shared its name ("bake_pass" for "bake pass"),
    this key reads "unknown", not that job's result.
    """
    key = str(key)
    job = _job_registry()["jobs"].get(key)
    if job is not None:
        return job.to_dict(log_lines=log_lines)
    path = _job_file(key)
    legacy = _legacy_job_file(key)
    data, other = None, ""
    for candidate in (path, legacy):
        record = _read_job_record(candidate)
        if record is None:
            continue
        if record.get("key") == key:
            data = record
            break
        other += " ({} holds job {!r}, not this one)".format(candidate, record.get("key"))
    if data is None:
        return {"key": key, "status": "unknown",
                "error": "no job '{}' in this session and no {}{}".format(key, path, other)}
    if data.get("status") == "running":
        data["status"] = "lost"
        data["error"] = ("this editor session has no such job running: the editor restarted (pid {} wrote the "
                         "file) while it ran, or its registry was cleared".format(data.get("pid")))
    data["log"] = (data.get("log") or [])[-log_lines:] if log_lines else []
    return data


def jobs() -> list:
    """Every job this session knows (running and the last 50 finished), as short dicts, oldest first."""
    return [{"key": j.key, "status": j.status, "progress": _json_safe(j.progress), "message": j.message,
             "elapsed_s": j.elapsed_s} for j in _job_registry()["jobs"].values()]


def cancel_job(key: str) -> bool:
    """Cancel a running job (it gets asyncio.CancelledError at its next await). False if not running."""
    job = _job_registry()["jobs"].get(str(key))
    return bool(job and job.cancel())


async def wait_job(key: str, timeout_s: float = 45.0, poll_s: float = 0.2) -> dict:
    """Await a job for up to timeout_s inside one call, then return job_status(key) (done or not)."""
    deadline = time.monotonic() + max(0.0, float(timeout_s))
    while True:
        job = _job_registry()["jobs"].get(str(key))
        if job is None or job.done or time.monotonic() >= deadline:
            return job_status(key)
        await asyncio.sleep(poll_s)


def editor_busy() -> dict:
    """What the editor is busy with right now: {"idle", "slow_task", "slow_task_text", "modal",
    "modal_title", "shader_jobs", "asset_compile_jobs"} (unreal.PythonTools.get_editor_busy_state)."""
    state = unreal.PythonTools.get_editor_busy_state()
    return {"idle": bool(state.idle), "slow_task": bool(state.slow_task), "slow_task_text": str(state.slow_task_text),
            "modal": bool(state.modal), "modal_title": str(state.modal_title),
            "shader_jobs": int(state.shader_jobs), "asset_compile_jobs": int(state.asset_compile_jobs)}


async def wait_idle(timeout_s: float = 60.0, *, settle_s: float = 0.5, poll_s: float = 0.1,
                    shaders: bool = True, assets: bool = True) -> dict:
    """Await until the editor is idle: no slow task, no modal window, no shader compile jobs and no asset
    still compiling (each of the last two can be ignored), for settle_s in a row (shader jobs arrive in
    bursts). Gives up after timeout_s. Returns {"idle": bool, "timed_out": bool, "waited_s", "state"}.

        await call_tool("EditorToolset.MaterialToolset.CompileMaterial", ...)
        r = await vibeue.wait_idle(120)      # shaders done before the capture
        if not r["idle"]: ...               # r["state"]["shader_jobs"] still pending

    The editor ticks while this awaits, which is what lets the compiles finish. Keep timeout_s under the
    client's limit (about 50 s per call), or run the wait inside a start_job() job.
    """
    t0 = time.monotonic()
    deadline = t0 + max(0.0, float(timeout_s))
    idle_since = None
    while True:
        state = editor_busy()
        busy = (state["slow_task"] or state["modal"] or (shaders and state["shader_jobs"] > 0)
                or (assets and state["asset_compile_jobs"] > 0))
        now = time.monotonic()
        if busy:
            idle_since = None
        elif idle_since is None:
            idle_since = now
        if idle_since is not None and now - idle_since >= settle_s:
            return {"idle": True, "timed_out": False, "waited_s": round(now - t0, 2), "state": state}
        if now >= deadline:
            return {"idle": False, "timed_out": True, "waited_s": round(now - t0, 2), "state": state}
        await asyncio.sleep(poll_s)


# --- Isolated runs: arguments in, a report out, and a quit that answers first (#720, #722) -----
#
# scripts/run_isolated_editor.py starts a private editor, runs one script in it and reads the script's
# result back. It hands the script its --args and the report path through environment variables, which
# the editor process inherits; outside such a run the defaults below apply, so the same script also runs
# in a GUI editor.

_RUN_ARGS_ENV = "VIBEUE_RUN_ARGS"
_RUN_REPORT_ENV = "VIBEUE_REPORT_PATH"
_RUN_DIR_ENV = "VIBEUE_RUN_DIR"


def run_args() -> dict:
    """The --args k=v pairs of run_isolated_editor.py as a dict of strings ({} outside such a run)."""
    raw = os.environ.get(_RUN_ARGS_ENV, "")
    if not raw:
        return {}
    try:
        value = json.loads(raw)
    except ValueError:
        return {}
    return value if isinstance(value, dict) else {}


def report_path() -> str:
    """Where report() writes: the isolated run's report file, else Saved/VibeUE/Reports/report.json."""
    path = os.environ.get(_RUN_REPORT_ENV, "")
    if path:
        return os.path.normpath(path)
    saved = unreal.Paths.convert_relative_path_to_full(unreal.Paths.project_saved_dir())
    return os.path.normpath(os.path.join(saved, "VibeUE", "Reports", "report.json"))


def _retry_while_locked(func, *args, check=None):
    """func(*args), retried for up to 2 s on PermissionError: on Windows a program that has a file open without
    FILE_SHARE_DELETE (a viewer, a virus scanner) blocks a rename onto or of it for a moment. check(), when given,
    runs right before every attempt (a capture's stage folder is rechecked each time) and its error is not retried."""
    for attempt in range(40):
        try:
            if check is not None:
                check()
            return func(*args)
        except PermissionError:
            if attempt == 39:
                raise
            time.sleep(0.05)


def _replace_file(source, target, check=None) -> None:
    """os.replace(source, target), retried while a reader holds target open (_retry_while_locked; check() before
    every attempt)."""
    _retry_while_locked(os.replace, source, target, check=check)


def report(obj, path: Optional[str] = None) -> str:
    """Write obj as JSON for whoever runs this script, atomically, and return the file's path.

    The file is written beside its final name and then renamed over it (os.replace), so a reader never
    sees a half-written report (a fixture once read `latest.json` while the editor was still writing it:
    "[WinError 32] ... being used by another process"). Unreal objects become their path, structs their
    text, as in job results. Call it as often as you like: the last report wins.

        import vibeue
        args = vibeue.run_args()                    # {"asset": "/Game/X"} from --args asset=/Game/X
        vibeue.report({"ok": True, "count": 12})    # run_isolated_editor.py prints this as "report"
    """
    target = os.path.normpath(path) if path else report_path()
    folder = os.path.dirname(target)
    if folder:
        os.makedirs(folder, exist_ok=True)
    temp = "{}.{}.tmp".format(target, os.getpid())
    with open(temp, "w", encoding="utf-8") as handle:
        json.dump(_json_safe(obj), handle, indent=1)
        handle.flush()
        os.fsync(handle.fileno())
    _replace_file(temp, target)
    return target


def _quit_state():
    state = getattr(unreal, "_vibeue_quit_state", None)
    if state is None:
        state = {"handle": None, "requested": None}
        unreal._vibeue_quit_state = state
    return state


def quit_editor(*, discard: bool = False, delay_s: float = 0.5, expected_pid: Optional[int] = None) -> dict:
    """Quit the editor on a LATER tick, so the call that asks for it gets its answer first.

    `unreal.SystemLibrary.quit_editor()` inside an execute_python script ends the engine loop before
    the reply leaves: the caller gets `isError: true, "Canceled"` although the work succeeded and the
    editor exited. This returns at once and quits delay_s (at least two ticks) later. The editor's quit
    path (UUnrealEdEngine::CloseEditor) never prompts to save: unsaved packages are simply lost. So it
    refuses while any package is dirty, unless discard=True. expected_pid guards a caller that found the
    editor by port: a different pid refuses.

    Returns {"pid", "project", "dirty", "quitting", "discarded", "reason"}; "quitting" False means nothing
    was scheduled ("reason" says why). A second call while a quit is pending answers the same way.

        vibeue.quit_editor()                 # from a shell: python scripts/vibeue_client.py quit
    """
    pid = os.getpid()
    try:
        dirty = sorted(str(p) for p in unreal.PythonTools.get_dirty_packages())
    except AttributeError:
        dirty = sorted(dirty_snapshot())
    result = {"pid": pid,
              "project": unreal.Paths.convert_relative_path_to_full(unreal.Paths.get_project_file_path()),
              "dirty": dirty, "quitting": False, "discarded": [], "reason": ""}
    if expected_pid is not None and int(expected_pid) != pid:
        result["reason"] = "this editor is pid {}, not {}".format(pid, expected_pid)
        return result
    if dirty and not discard:
        result["reason"] = ("{} unsaved package(s) would be lost: save them "
                            "(unreal.EditorLoadingAndSavingUtils.save_dirty_packages(True, True)) or pass "
                            "discard=True".format(len(dirty)))
        return result
    result["discarded"] = dirty if discard else []
    result["quitting"] = True
    state = _quit_state()
    if state["requested"] is not None:
        result["reason"] = "a quit was already requested"
        return result
    state["requested"] = time.monotonic()
    delay = max(0.0, float(delay_s))
    unreal.log("vibeue.quit_editor: quitting in {:.1f} s (discarded {} dirty package(s))".format(
        delay, len(result["discarded"])))
    if not _slate_running():
        # No Slate, no post-tick callbacks: quit now (the caller sees the cancellation instead of an answer).
        unreal.SystemLibrary.quit_editor()
        return result
    ticks = [0]

    def _tick(_delta_seconds):
        ticks[0] += 1
        if ticks[0] < 2 or time.monotonic() - state["requested"] < delay:
            return
        _unregister_handle(state["handle"])
        state["handle"] = None
        unreal.SystemLibrary.quit_editor()

    state["handle"] = unreal.register_slate_post_tick_callback(_tick)
    return result


async def capture_scene_warm(location, rotation, path: str, width: int = 1280, height: int = 720, *,
                             fov: float = 90.0, warmup_frames: int = 16, ev100: Optional[float] = None,
                             timeout_s: float = 30.0, world=None, overwrite: bool = True) -> dict:
    """A scene capture of the editor world that has rendered warmup_frames frames before the shot.

    A one-shot capture (ViewportService.capture_scene, SceneCaptureToolset.Capture) renders one frame
    with no history: no temporal anti-aliasing history, eye adaptation at its starting value, Lumen
    not converged. In an offscreen editor (an isolated run with -RenderOffscreen) such shots came back
    nearly black. This spawns a transient SceneCapture2D that captures every frame with a persistent
    view state, awaits warmup_frames rendered frames (the editor ticks while it awaits), writes the
    last one to path (PNG) and removes the actor. ev100 sets a fixed manual exposure instead of the
    automatic one, with capture_scene's meaning: the exposure target in EV100, so HIGHER is DARKER and
    negative brightens, about one stop per unit (a daylit scene: about -5).

    A file already at path is replaced only when the whole call has succeeded: the image is a complete PNG of
    width x height, the render target was read back, and the actor was removed (destroy_actor returned True; it
    returns False while PIE runs). Otherwise RuntimeError, and the file at path is as it was. A path that names a
    folder (it ends in a separator, or a folder is there) is refused with IsADirectoryError. overwrite=False refuses
    with FileExistsError, before anything is spawned or written, when path exists.

    Returns {"path", "width", "height", "frames", "seconds", "mean_luma"} (mean_luma 0..255 over a pixel
    sample: a quick check that the shot is not black). Await it: `r = await vibeue.capture_scene_warm(...)`.
    """
    _check_target(path, "capture_scene_warm")       # before ".png" is added: "shots/" stays a folder
    path = os.path.normpath(os.path.abspath(path if path.lower().endswith(".png") else path + ".png"))
    stage = _ImageStage([path], overwrite, "capture_scene_warm")    # overwrite=False: refuses an existing file
    world = world or unreal.get_editor_subsystem(unreal.UnrealEditorSubsystem).get_editor_world()
    if world is None:
        raise RuntimeError("capture_scene_warm: no editor world")
    t0 = time.monotonic()
    actors = unreal.get_editor_subsystem(unreal.EditorActorSubsystem)
    actor = actors.spawn_actor_from_class(unreal.SceneCapture2D, location, rotation, True)
    if actor is None:
        raise RuntimeError("capture_scene_warm: could not spawn a SceneCapture2D")
    with stage:
        try:
            target = unreal.RenderingLibrary.create_render_target2d(
                world, int(width), int(height), unreal.TextureRenderTargetFormat.RTF_RGBA8)
            comp = actor.capture_component2d
            comp.set_editor_property("texture_target", target)
            comp.set_editor_property("capture_source", unreal.SceneCaptureSource.SCS_FINAL_COLOR_LDR)
            comp.set_editor_property("fov_angle", float(fov))
            comp.set_editor_property("always_persist_rendering_state", True)
            comp.set_editor_property("capture_every_frame", True)
            if ev100 is not None:
                settings = comp.get_editor_property("post_process_settings")
                settings.set_editor_property("override_auto_exposure_method", True)
                settings.set_editor_property("auto_exposure_method", unreal.AutoExposureMethod.AEM_MANUAL)
                settings.set_editor_property("override_auto_exposure_apply_physical_camera_exposure", True)
                settings.set_editor_property("auto_exposure_apply_physical_camera_exposure", False)
                settings.set_editor_property("override_auto_exposure_bias", True)
                # The engine's bias is a compensation of pow(2, bias): positive brightens. ev100 is a target,
                # where higher is darker, so it is negated. (It was passed as it was until capture_scene got a
                # view state: ev100=-4 then gave a black frame here, mean luma 0.1, and +4 a lit one, 65.)
                settings.set_editor_property("auto_exposure_bias", -float(ev100))
                comp.set_editor_property("post_process_settings", settings)
            start = unreal.SystemLibrary.get_frame_count()
            deadline = time.monotonic() + float(timeout_s)
            while unreal.SystemLibrary.get_frame_count() - start < max(1, int(warmup_frames)):
                if time.monotonic() > deadline:
                    raise RuntimeError("capture_scene_warm: only {} of {} frames in {} s".format(
                        unreal.SystemLibrary.get_frame_count() - start, warmup_frames, timeout_s))
                await asyncio.sleep(0.01)
            frames = unreal.SystemLibrary.get_frame_count() - start
            comp.set_editor_property("capture_every_frame", False)
            comp.capture_scene()
            slot = stage.slot(path)
            unreal.RenderingLibrary.export_render_target(world, target, os.path.dirname(slot), os.path.basename(slot))
            stage.freeze(path, (width, height))
            samples = unreal.RenderingLibrary.read_render_target(world, target, False)
            if not samples:     # ReadRenderTarget returns false (None here) for a format it cannot read
                raise RuntimeError("capture_scene_warm: the render target could not be read back ({!r}); {} was left "
                                   "as it was".format(samples, path))
            step = max(1, len(samples) // 4096)
            picked = [samples[i] for i in range(0, len(samples), step)]   # unreal.Array slices take no step
            mean = round(sum(0.2126 * c.r + 0.7152 * c.g + 0.0722 * c.b for c in picked) / len(picked), 2)
        finally:
            removed = actors.destroy_actor(actor)
        if not removed:         # DestroyActors returns false while PIE runs or when the world refuses to delete it
            raise RuntimeError("capture_scene_warm: the capture actor could not be removed (destroy_actor returned "
                               "{!r}); {} was left as it was".format(removed, path))
        stage.publish()
    return {"path": path, "width": int(width), "height": int(height), "frames": int(frames),
            "seconds": round(time.monotonic() - t0, 2), "mean_luma": mean}


# --- Editor state in one call, and putting the user's editor back (issue #701) ----------------
#
# Agents checked dirty packages in 597 calls and resident maps in 359 of one week's transcripts, with
# hand-written snippets around every step, and read the undo history to tell the person's edits from
# their own. editor_state() is all of it in one call. Who made a transaction is recorded by VibeUE as it
# begins (unreal.TransactionService.get_transaction_origin): "user" when Slate was dispatching an input
# event at that moment (a gizmo drag, a details-panel edit, a menu entry or hotkey), "script" when it
# began anywhere else (execute_python, an MCP tool call, a timer), "unknown" when it began before VibeUE
# started tracking. The labels and undo state come from Epic's EditorToolset.UndoHistoryToolset.
#
# Two limits of the input rule: a key or click an agent injects through Slate (SlateInspectorToolset
# PressKey / Click) counts as "user", because to the editor it is input; and a person's edit that the
# editor commits later from a timer (rare) counts as "script".

_UNDO_TOOLSET = "EditorToolset.UndoHistoryToolset"


def _field(entry, *names, default=None):
    """The first of names present in a tool result dict (tool field names are camelCase with surprises)."""
    if isinstance(entry, dict):
        for name in names:
            if name in entry:
                return entry[name]
    return default


def _guid_text(value) -> str:
    """A transaction id from a tool result as text FGuid::Parse accepts (a string, or {a, b, c, d})."""
    if isinstance(value, str):
        return value
    if isinstance(value, dict) and all(k in value for k in ("a", "b", "c", "d")):
        return "".join("{:08X}".format(int(value[k]) & 0xFFFFFFFF) for k in ("a", "b", "c", "d"))
    return str(value)


def _path_text(value) -> str:
    """An object path from a tool result: a plain string or an object reference {"refPath": path}."""
    if isinstance(value, dict):
        value = value.get("refPath") or value.get("assetPath") or ""
    return str(value or "")


def recent_transactions(count: int = 20) -> list:
    """The newest `count` undo-history entries, newest first, each with who made it:
    [{"label", "id", "origin" ("user" / "script" / "unknown"), "undone", "recency", "objects"}].

    "objects" is up to five object paths the transaction modified (the primary object first). Undone
    entries (the redo side of the buffer) are listed with undone True.
    """
    entries = exec_tool(_UNDO_TOOLSET, "GetRecentTransactions", {"count": int(count), "offset": 0}) or []
    out = []
    for recency, entry in enumerate(entries):
        tid = _guid_text(_field(entry, "transactionId", "TransactionId", default=""))
        item = {"label": str(_field(entry, "label", "Label", default="")), "id": tid,
                "origin": unreal.TransactionService.get_transaction_origin(tid), "undone": False,
                "recency": recency, "objects": []}
        try:
            details = exec_tool(_UNDO_TOOLSET, "GetTransactionDetails", {"transactionId": tid, "maxObjects": 5})
            item["undone"] = bool(_field(details, "bIsUndone", "isUndone", default=False))
            primary = _path_text(_field(details, "primaryObject", "PrimaryObject", default=""))
            objects = [_path_text(_field(o, "object", "Object", default="")) for o in
                       (_field(details, "modifiedObjects", "ModifiedObjects", default=[]) or [])]
            if primary:
                objects.insert(0, primary)
            seen = []
            for path in objects:
                if path and path not in seen:
                    seen.append(path)
            item["objects"] = seen[:5]
        except Exception as exc:
            item["details_error"] = str(exc)
        out.append(item)
    return out


def _since_recency(entries, since) -> Optional[int]:
    """How many of `entries` (newest first) are newer than `since` (a previous editor_state() dict or a
    transaction id). None = no cut-off (since not given or not found in the buffer)."""
    if since is None:
        return None
    marker = since.get("undo", {}).get("newest_id", "") if isinstance(since, dict) else str(since)
    if not marker:
        return 0 if isinstance(since, dict) else None   # the earlier state had an empty buffer
    for index, entry in enumerate(entries):
        if entry["id"] == marker:
            return index
    return None


def _viewport_state_dict():
    try:
        info = unreal.ViewportService.get_viewport_info()
    except Exception:
        return None
    if not get_prop(info, "viewport_type", ""):
        return None
    return _viewport_state_dict_from(info)


def _selection_dict() -> dict:
    out = {"actors": [], "assets": []}
    try:
        for actor in unreal.get_editor_subsystem(unreal.EditorActorSubsystem).get_selected_level_actors() or []:
            out["actors"].append({"label": actor.get_actor_label(), "path": actor.get_path_name()})
    except Exception:
        pass
    try:
        for data in unreal.EditorUtilityLibrary.get_selected_asset_data() or []:
            out["assets"].append(str(data.package_name))
    except Exception:
        pass
    return out


def _throttling_enabled():
    reply = _decode_json_reply(unreal.PerformanceService.get_background_throttling())
    return bool(reply.get("throttling_enabled", True)) if reply.get("success") else None


def editor_state(*, undo_count: int = 20, since=None) -> dict:
    """Everything an agent checks before and after a step, in one call. Call it first in a session.

    Returns {
      "world": the editor world path, "level": the open level package, "level_dirty": bool,
      "pie": {"running": bool, "worlds": [PIE world paths]},
      "dirty": {"maps": [...], "content": [...]}, "resident_maps": [maps a level load would trip over],
      "selection": {"actors": [{"label", "path"}], "assets": [package names]},
      "viewport": {"location", "rotation", "fov", "exposure_fixed", "ev100", "type"} or None,
      "background_throttling": bool or None,
      "undo": {"from_user": [...], "from_scripts": [...], "unknown": [...], "newest_id": str,
               "tracking": bool},
      "user_edits": [{"label", "id", "objects"}],
      "notes": [...] }

    The undo lists hold the newest undo_count transactions (see recent_transactions()). "user_edits" is
    the person's transactions that are still applied: after a script-only change it is empty; after a
    gizmo move it names "Move Actors" (or whatever the editor titled it). Pass since=<an earlier
    editor_state()> (or a transaction id) to count only what happened after it, e.g. to see whether the
    person edited anything while your job ran.

        import vibeue
        s = vibeue.editor_state()
        if s["pie"]["running"] or s["user_edits"] or s["dirty"]["maps"]:
            ...   # the person is working: do not reload, discard or load a level
    """
    notes = []
    world = None
    try:
        world = unreal.get_editor_subsystem(unreal.UnrealEditorSubsystem).get_editor_world()
    except Exception:
        pass
    level = _open_level_package()
    dirty_maps = _dirty_map_package_names()
    try:
        dirty_content = sorted(str(p.get_name()) for p in unreal.EditorLoadingAndSavingUtils.get_dirty_content_packages())
    except Exception:
        dirty_content = []
    worlds = pie_worlds()
    pie_paths = [w.get_path_name() for w in worlds["all"]]
    running = bool(pie_paths) or game_world() is not None

    undo = {"from_user": [], "from_scripts": [], "unknown": [], "newest_id": "", "tracking": False}
    user_edits = []
    try:
        undo["tracking"] = bool(unreal.TransactionService.is_tracking_origins())
        entries = recent_transactions(undo_count)
        undo["newest_id"] = entries[0]["id"] if entries else ""
        cut = _since_recency(entries, since)
        if cut is not None:
            entries = entries[:cut]
        bucket = {"user": "from_user", "script": "from_scripts"}
        for entry in entries:
            undo[bucket.get(entry["origin"], "unknown")].append(entry)
            if entry["origin"] == "user" and not entry["undone"]:
                user_edits.append({"label": entry["label"], "id": entry["id"], "objects": entry["objects"]})
        if since is not None and cut is None:
            notes.append("since: that transaction is no longer in the undo buffer; all {} listed".format(undo_count))
    except Exception as exc:
        notes.append("undo history unavailable: {}".format(exc))

    return {
        "world": world.get_path_name() if world is not None else "",
        "level": level,
        "level_dirty": level in dirty_maps,
        "pie": {"running": running, "worlds": pie_paths},
        "dirty": {"maps": dirty_maps, "content": dirty_content},
        "resident_maps": [str(m) for m in unreal.PythonTools.get_resident_maps()],
        "selection": _selection_dict(),
        "viewport": _viewport_state_dict(),
        "background_throttling": _throttling_enabled(),
        "undo": undo,
        "user_edits": user_edits,
        "notes": notes,
    }


class PreserveEditor(object):
    """The person's editor settings, recorded by enter() and put back by exit(); see preserve_editor()."""

    def __init__(self, camera: bool = True, throttling: bool = True, pie_settings: bool = True,
                 selection: bool = True):
        self.flags = {"camera": camera, "throttling": throttling, "pie_settings": pie_settings,
                      "selection": selection}
        self.state = {"restored": [], "notes": []}
        self._viewport = None
        self._throttle = None
        self._pie = None
        self._selection = None
        self.entered = False
        self.exited = False

    def enter(self) -> dict:
        if self.entered:
            return self.state
        self.entered = True
        if self.flags["camera"]:
            try:
                info = unreal.ViewportService.get_viewport_info()
                self._viewport = info if get_prop(info, "viewport_type", "") else None
            except Exception as exc:
                self.state["notes"].append("camera not recorded: {}".format(exc))
        if self.flags["throttling"]:
            self._throttle = _throttling_enabled()
        if self.flags["pie_settings"]:
            try:
                pie = unreal.EngineSettingsService.get_pie_settings()
                if get_prop(pie, "success", False):
                    self._pie = (pie.net_mode, int(pie.num_clients), bool(pie.run_under_one_process))
            except Exception as exc:
                self.state["notes"].append("PIE settings not recorded: {}".format(exc))
        if self.flags["selection"]:
            self._selection = [a["path"] for a in _selection_dict()["actors"]]
        self.state["recorded"] = {"camera": self._viewport is not None, "throttling": self._throttle,
                                  "pie_settings": self._pie, "selection": self._selection}
        return self.state

    def exit(self) -> dict:
        if self.exited or not self.entered:
            return self.state
        self.exited = True
        restored = self.state["restored"]
        if self._viewport is not None:
            if _viewport_state_dict() != _viewport_state_dict_from(self._viewport):
                _restore_viewport(self._viewport)
                restored.append("camera")
        if self._throttle is not None and _throttling_enabled() != self._throttle:
            unreal.PerformanceService.set_background_throttling(self._throttle)
            restored.append("throttling")
        if self._pie is not None:
            try:
                now = unreal.EngineSettingsService.get_pie_settings()
                current = (now.net_mode, int(now.num_clients), bool(now.run_under_one_process))
                if current != self._pie:
                    unreal.EngineSettingsService.set_pie_settings(self._pie[0], max(1, self._pie[1]), self._pie[2])
                    restored.append("pie_settings")
            except Exception as exc:
                self.state["notes"].append("PIE settings not restored: {}".format(exc))
        if self._selection is not None:
            current = [a["path"] for a in _selection_dict()["actors"]]
            if current != self._selection:
                actors = [unreal.find_object(None, path) for path in self._selection]
                alive = [a for a in actors if a is not None]
                try:
                    unreal.get_editor_subsystem(unreal.EditorActorSubsystem).set_selected_level_actors(alive)
                    restored.append("selection")
                    if len(alive) < len(self._selection):
                        self.state["notes"].append("{} selected actor(s) no longer exist".format(
                            len(self._selection) - len(alive)))
                except Exception as exc:
                    self.state["notes"].append("selection not restored: {}".format(exc))
        return self.state

    def __enter__(self) -> dict:
        return self.enter()

    def __exit__(self, exc_type, exc, tb) -> bool:
        self.exit()
        return False


def _viewport_state_dict_from(info):
    loc, rot = info.location, info.rotation
    return {"location": [round(loc.x, 2), round(loc.y, 2), round(loc.z, 2)],
            "rotation": [round(rot.pitch, 3), round(rot.yaw, 3), round(rot.roll, 3)],
            "fov": round(float(info.fov), 3), "exposure_fixed": bool(info.exposure_fixed),
            "ev100": round(float(info.exposure_ev100), 3), "type": str(info.viewport_type)}


def preserve_editor(*, camera: bool = True, throttling: bool = True, pie_settings: bool = True,
                    selection: bool = True) -> PreserveEditor:
    """Record the person's viewport camera (location, rotation, FOV, exposure), background throttling,
    PIE settings and actor selection, and put back whatever changed on exit.

        with vibeue.preserve_editor():
            vibeue.exec_tool("EditorToolset.EditorAppToolset", "SetCameraTransform", {...})
            unreal.PerformanceService.set_background_throttling(False)
            # ... captures, a PIE run ...
        # camera, throttling, PIE settings and selection are as the person left them

    A `with` block stays inside one execute_python call. For work that spans calls (or a start_job job),
    keep the object: `p = vibeue.preserve_editor(); p.enter()` ... `p.exit()` (idempotent). exit() returns
    {"restored": [what it put back], "notes": [...]}.
    """
    return PreserveEditor(camera=camera, throttling=throttling, pie_settings=pie_settings, selection=selection)


# --- Reloading the open level from disk (issue #702) ------------------------------------------
#
# Agents reload the open map to drop changes they did not mean to make. A hand-written reload_packages()
# on the open map's package crashed the editor with "World Memory Leaks" (Python still held a reference
# into the map). safe_reload_level() reloads through load_level(map, DISCARD), the editor's own map load:
# it destroys the old world after broadcasting PrepareToCleanseEditorObject, which the Python plugin
# answers by purging every Python reference into that world (PythonScriptPlugin.cpp
# OnPrepareToCleanseEditorObject). Before that it refuses what it must not discard, names and drops the
# script variables that still point into the map, purges the rest itself, and collects garbage.


class LevelReloadRefused(LevelLoadRefused):
    """safe_reload_level() refused: nothing was reloaded or discarded."""


def _object_in_package(value, package: str, world_path: str) -> bool:
    if not isinstance(value, unreal.Object):
        return False
    try:
        path = value.get_path_name()
    except Exception:
        return False         # a wrapper whose object is already gone holds nothing
    if path == world_path or path.startswith(world_path + ":") or path.startswith(world_path + "."):
        return True
    try:
        return str(value.get_outermost().get_name()) == package
    except Exception:
        return False


def _holds_map_object(value, package: str, world_path: str) -> bool:
    """value is, or directly contains (a list, tuple, set or dict one level deep), an object of the map."""
    if _object_in_package(value, package, world_path):
        return True
    if isinstance(value, dict):
        items = list(value.keys()) + list(value.values())
    elif isinstance(value, (list, tuple, set, frozenset)):
        items = list(value)
    else:
        return False
    return any(_object_in_package(item, package, world_path) for item in items[:10000])


def python_holders_of_level(package: Optional[str] = None) -> list:
    """Python variables that hold (or directly contain) an object of a map: [{"where", "name", "value"}].

    package defaults to the open level. Looks in the calling script's namespace, __main__, builtins and
    every imported module (module-level names), one container level deep. "where" is "script",
    "__main__", "builtins" or "module <name>".
    """
    package = _map_package_name(package) if package else _open_level_package()
    world_path = "{}.{}".format(package, package.rsplit("/", 1)[-1])
    found = []
    seen = set()

    def scan(namespace, where):
        if id(namespace) in seen:
            return
        seen.add(id(namespace))
        for name, value in list(namespace.items()):
            if name.startswith("__"):
                continue
            if _holds_map_object(value, package, world_path):
                found.append({"where": where, "name": name, "value": _json_safe(value)})

    namespaces = _script_namespaces()
    if namespaces:
        scan(namespaces[0], "script")
    try:
        scan(sys.modules["__main__"].__dict__, "__main__")
    except Exception:
        pass
    import builtins
    scan(builtins.__dict__, "builtins")
    for mod_name, module in list(sys.modules.items()):
        if module is None or mod_name in ("unreal", "builtins", "__main__") or mod_name == __name__:
            continue
        namespace = getattr(module, "__dict__", None)
        if isinstance(namespace, dict):
            scan(namespace, "module " + mod_name)
    return found


def _user_edits_on_level(package: str, world_path: str, undo_count: int = 50) -> list:
    """Applied user transactions (editor_state's rule) that modified an object of the map."""
    edits = []
    for entry in recent_transactions(undo_count):
        if entry["origin"] != "user" or entry["undone"]:
            continue
        if any(p == world_path or p.startswith(world_path + ":") or p.startswith(package + ".")
               for p in entry["objects"]):
            edits.append({"label": entry["label"], "id": entry["id"], "objects": entry["objects"]})
    return edits


def safe_reload_level(*, confirm_discard: bool = False, force: bool = False) -> dict:
    """Reload the open map from disk, discarding its unsaved changes, without the "World Memory Leaks" fatal.

    Refuses (vibeue.LevelReloadRefused, nothing changed) when:
      - PIE is running;
      - the open level was never saved (a /Temp/ level has nothing on disk to reload);
      - the map has unsaved changes and confirm_discard is not True (the message lists them);
      - the undo history holds edits a PERSON made to this map (editor_state()'s "user" origin) and the
        map is dirty, unless force=True: those may be the person's unsaved work. The message names them;
      - a map other than the open one is resident (the next level load would fatal; see safe_load_level).

    Then: drops the calling script's, __main__'s and builtins' variables that hold an object of the map
    (named in "released"), purges Python references to the map that other modules still hold (named in
    "purged": those variables then raise "ObjectInstance is null" instead of pinning the old world),
    collects garbage, reloads with LevelEditorSubsystem.load_level(map, DISCARD) and reports:

        {"reloaded": bool, "level", "discarded": [the map packages that were dirty], "released": [...],
         "purged": [...], "resident_maps": [...], "level_dirty": bool}

        import vibeue
        actor = unreal.EditorLevelLibrary...          # a variable into the map is fine: it is dropped
        vibeue.safe_reload_level(confirm_discard=True)

    For loading a DIFFERENT map use safe_load_level(); it never discards a dirty real map.
    """
    if _pie_running():
        raise LevelReloadRefused("safe_reload_level: PIE is running; stop PIE first "
                                 "(EditorToolset.EditorAppToolset.StopPIE)")
    package = _open_level_package()
    if not package:
        raise LevelReloadRefused("safe_reload_level: no level is open")
    if package.startswith("/Temp/"):
        raise LevelReloadRefused(
            "safe_reload_level: the open level {} was never saved, so there is nothing on disk to reload. Open a "
            "saved map with vibeue.safe_load_level(path) (it discards a dirty /Temp level).".format(package))
    world_path = "{}.{}".format(package, package.rsplit("/", 1)[-1])
    dirty_maps = _dirty_map_package_names()
    discarded = [p for p in dirty_maps if p == package or not p.startswith("/Temp/")]
    if discarded and not confirm_discard:
        raise LevelReloadRefused(
            "safe_reload_level: refusing to discard unsaved changes in {}. Pass confirm_discard=True to discard "
            "them, or save first (unreal.EditorLoadingAndSavingUtils.save_dirty_packages(True, False)).".format(
                ", ".join(discarded)))
    if discarded and not force:
        edits = _user_edits_on_level(package, world_path)
        if edits:
            raise LevelReloadRefused(
                "safe_reload_level: the undo history holds {} edit(s) a person made to {} that are not saved: {}. "
                "Reloading would discard their work. Ask them, or pass force=True if discarding it is "
                "intended.".format(len(edits), package, "; ".join('"{}"'.format(e["label"]) for e in edits[:8])))
    resident = [] if unreal.PythonTools.host_releases_resident_maps() else [
        str(m) for m in unreal.PythonTools.get_resident_maps()]
    others = [m for m in resident if _map_package_name(m) != package]
    if others:
        raise LevelReloadRefused(
            "safe_reload_level: {} map(s) other than the open level are resident ({}); loading any level now "
            "FATALS the editor (World Memory Leaks). Release them first (unreal.EditorLoadingAndSavingUtils."
            "unload_packages) or restart the editor.".format(len(others), ", ".join(others)))

    holders = python_holders_of_level(package)
    released, purged = [], []
    namespaces = _script_namespaces()
    script_ns = namespaces[0] if namespaces else {}
    import builtins
    for holder in holders:
        where, name = holder["where"], holder["name"]
        target = {"script": script_ns, "builtins": builtins.__dict__}.get(where)
        if where == "__main__":
            target = sys.modules["__main__"].__dict__
        if target is not None and name in target:
            del target[name]
            released.append("{} {}".format(where, name))
        else:
            purged.append("{}.{}".format(where.replace("module ", ""), name))
    # Waits and jobs of this module can hold objects too.
    for wait in waits():
        if _holds_map_object(wait.result, package, world_path):
            wait.result = None
            released.append("vibeue wait #{} result".format(wait.id))
    world = None
    try:
        world = unreal.get_editor_subsystem(unreal.UnrealEditorSubsystem).get_editor_world()
    except Exception:
        pass
    if world is not None:
        purge = getattr(unreal, "purge_object_references", None)
        if purge is not None:
            purge(world, True)          # every remaining Python reference into the old world
    world = None
    import gc
    gc.collect()
    unreal.SystemLibrary.collect_garbage()

    policy = unreal.LevelEditorUnsavedChangesPolicy.DISCARD
    unreal.log("vibeue.safe_reload_level: reloading {} (discarding {}; released {}; purged {})".format(
        package, discarded or "nothing", released or "nothing", purged or "nothing"))
    loaded = unreal.get_editor_subsystem(unreal.LevelEditorSubsystem).load_level(package, policy)
    level = _open_level_package()
    return {"reloaded": bool(loaded), "level": level, "discarded": discarded, "released": released,
            "purged": purged, "resident_maps": [str(m) for m in unreal.PythonTools.get_resident_maps()],
            "level_dirty": level in _dirty_map_package_names()}


# --- Refusing asset writes during PIE (issue #705) --------------------------------------------
#
# During PIE, EditorAssetLibrary.load_asset returns None. An import script took that for "asset missing",
# re-imported twelve textures over the existing ones with default settings and left them dirty; others
# failed later with "'NoneType' object has no attribute ...". VibeUE's own asset-writing services refuse
# during PIE with one message (C++: VIBEUE_REFUSE_ASSET_WRITE_DURING_PIE at the top of each writing
# function; their read-only calls keep working). require_no_pie() gives a script the same refusal.


class PIEActiveError(RuntimeError):
    """require_no_pie() refused: a Play-In-Editor session is running."""


def require_no_pie(operation: str = "this script") -> None:
    """Raise PIEActiveError ("PIE_ACTIVE: <operation> refused: ... Stop PIE first ...") while PIE runs.

    Put it at the top of any script or helper that creates, imports, edits or saves assets:

        import vibeue
        vibeue.require_no_pie("texture import")
        # ... load_asset / import / save ...

    The text is the one VibeUE's services use (unreal.PythonTools.get_pie_write_refusal). Read-only work
    does not need it; for reads during PIE use unreal.load_object(None, "/Game/Path/Asset.Asset") or
    unreal.load_asset, not EditorAssetLibrary.load_asset.
    """
    running = False
    try:
        running = bool(unreal.PythonTools.is_play_session_running())
    except Exception:
        running = _pie_running()
    if not running:
        return
    try:
        message = unreal.PythonTools.get_pie_write_refusal(str(operation))
    except Exception:
        message = ("PIE_ACTIVE: {} refused: a Play-In-Editor session is running. Stop PIE first "
                   "(EditorToolset.EditorAppToolset.StopPIE), then call again.".format(operation))
    raise PIEActiveError(message)


# --- Non-blocking waits (gate harnesses) -----------------------------------------------------
#
# execute_python runs on the GAME THREAD. time.sleep() there freezes the editor, the PIE
# server and every PIE client together (a 20 s sleep logged "Very long time between ticks" on all
# three net drivers and corrupted the replication it was waiting for). And the editor does not tick
# while a script runs, so nothing a script waits on can change during that call anyway.
#
# wait_for() instead registers a Slate post-tick callback that re-evaluates a predicate between
# calls and stops itself on success or at a WALL-CLOCK deadline (time.monotonic(); world time
# restarts on every PIE session, so a world-time deadline can deadlock). Every pending wait is kept
# in a registry that survives a reload of this module, so a wait whose Wait object the caller lost
# (overwritten global, reloaded script) can still be found and cancelled: cancel_all_waits().
# A finished wait has already unregistered its handle (the engine removes it at once, even from
# inside the callback's own broadcast).
#
# No Python-shutdown hook is needed: PySlate's ShutdownModule clears every Python Slate tick handle
# when the Python plugin shuts down.

_RECENT_WAITS_KEPT = 32


def _wait_registry():
    """The live {wait_id: Wait} registry and the recent-finished list, created on first use.

    Stored on the unreal module (like init_unreal.py's skill-class cache) so an
    importlib.reload(vibeue) does not orphan handles that are still registered with Slate.
    """
    reg = getattr(unreal, "_vibeue_wait_registry", None)
    if reg is None:
        reg = {"active": {}, "recent": [], "next_id": 1}
        unreal._vibeue_wait_registry = reg
    return reg


def _unregister_handle(handle) -> bool:
    if handle is None:
        return True
    try:
        unreal.unregister_slate_post_tick_callback(handle)
        return True
    except Exception:
        return False


def _slate_running() -> bool:
    """Whether FSlateApplication is initialized, i.e. whether post-tick callbacks can ever run.

    Python has no direct check. unregister_slate_post_tick_callback() rejects a non-handle argument
    with TypeError only when Slate is initialized; without Slate it returns None and does nothing
    (PySlate.cpp UnregisterSlatePostTickCallback). Passing a plain object() is therefore a
    side-effect-free probe.
    """
    try:
        unreal.unregister_slate_post_tick_callback(object())
    except TypeError:
        return True
    except Exception:
        return False
    return False


class Wait(object):
    """A pending wait_for() — poll it in a LATER execute_python call, or chain .then().

    Attributes:
        id          -- registry id (int)
        description -- the caller's label
        done        -- True once it succeeded, timed out, raised, or was cancelled
        ok          -- True only when the predicate returned a truthy value
        result      -- that truthy value (None otherwise)
        timed_out   -- True when the wall-clock deadline passed first
        cancelled   -- True when cancel() / cancel_all_waits() ended it
        error       -- the predicate's exception text, or "" (a raising predicate ends the wait)
        ticks       -- how many times the predicate was evaluated
        registered  -- True only when Slate is running and the callback was added; False when
                       registration raised (then done is True) or Slate is not initialized
                       (headless: the engine hands back an empty handle that never ticks)
        elapsed_s   -- wall-clock seconds since start (frozen once done)

    Example:
        w = vibeue.wait_for(lambda: pawn_is_seated(), timeout_s=8, description="seated")
        # ... next call:
        print(w.done, w.ok, w.elapsed_s)
    """

    def __init__(self, predicate, timeout_s: float, poll_s: float, description: str = ""):
        self.id = 0
        self.description = description
        self.done = False
        self.ok = False
        self.result = None
        self.timed_out = False
        self.cancelled = False
        self.error = ""
        self.ticks = 0
        self.registered = False
        self.callback_errors = []
        self._predicate = predicate
        self._timeout_s = max(0.0, float(timeout_s))
        self._poll_s = max(0.0, float(poll_s))
        self._started = time.monotonic()
        self._finished = None
        self._last_poll = None
        self._handle = None
        self._callbacks = []

    @property
    def elapsed_s(self) -> float:
        end = self._finished if self._finished is not None else time.monotonic()
        return end - self._started

    def then(self, callback: Callable[["Wait"], Any]) -> "Wait":
        """Run callback(wait) on the game thread when this wait finishes (any outcome).

        If it has already finished, the callback runs immediately. Exceptions are caught, logged
        as a warning, and kept in .callback_errors. Returns self so calls chain:
            vibeue.wait_for_players(3).then(lambda w: print("players:", w.ok))
        """
        if self.done:
            self._run_callback(callback)
        else:
            self._callbacks.append(callback)
        return self

    def cancel(self) -> None:
        """End the wait now (ok stays False, cancelled becomes True) and unregister its handle."""
        if not self.done:
            self.cancelled = True
            self._finish()

    def _run_callback(self, callback) -> None:
        try:
            callback(self)
        except Exception as exc:
            self.callback_errors.append(str(exc))
            unreal.log_warning("vibeue.wait_for({!r}) .then callback raised: {}".format(
                self.description, exc))

    def _tick(self, _delta_seconds) -> None:
        if self.done:
            return
        now = time.monotonic()
        if self._last_poll is None or self._poll_s <= 0.0 or now - self._last_poll >= self._poll_s:
            self._last_poll = now
            self.ticks += 1
            try:
                value = self._predicate()
            except Exception as exc:
                self.error = "{}: {}".format(type(exc).__name__, exc)
                self._finish()
                return
            if value:
                self.ok = True
                self.result = value
                self._finish()
                return
        if now - self._started >= self._timeout_s:
            self.timed_out = True
            self._finish()

    def _finish(self) -> None:
        if self._finished is None:
            self._finished = time.monotonic()
        self.done = True
        self._predicate = None   # drop the closure and anything it captured
        _unregister_handle(self._handle)
        self._handle = None
        reg = _wait_registry()
        reg["active"].pop(self.id, None)
        if self not in reg["recent"]:
            reg["recent"].append(self)
            del reg["recent"][:-_RECENT_WAITS_KEPT]
        callbacks, self._callbacks = self._callbacks, []
        for callback in callbacks:
            self._run_callback(callback)

    def __repr__(self) -> str:
        state = ("ok" if self.ok else "cancelled" if self.cancelled else "timed_out" if self.timed_out
                 else "error" if self.error else "done" if self.done else "pending")
        return "<vibeue.Wait #{} {!r} {} after {:.2f}s, {} ticks>".format(
            self.id, self.description, state, self.elapsed_s, self.ticks)


def wait_for(predicate: Callable[[], Any], timeout_s: float = 10.0, poll_s: float = 0.1, *,
             description: str = "") -> Wait:
    """Wait for predicate() to return a truthy value WITHOUT blocking the game thread.

    Registers a Slate post-tick callback that calls predicate() at most every poll_s seconds and
    stops at the first truthy value or when timeout_s of WALL-CLOCK time (time.monotonic) has
    passed. Never time.sleep() on the game thread instead: it freezes every PIE net driver. Returns
    a Wait at once; it unregisters its own handle when it finishes, and cancel_all_waits() ends any
    pending wait whose Wait object you no longer hold. timeout_s must be finite.

    The editor does not tick while execute_python runs, so a wait CANNOT finish inside the call
    that starts it (the first evaluation happens on the next tick). Two usage patterns:

        # 1) start in one call ...
        import vibeue
        w = vibeue.wait_for(lambda: unreal.GameplayStatics.get_player_pawn(world, 0),
                            timeout_s=5, description="pawn")
        # ... and read it back in a LATER call. Script globals do not survive the call in 5.9,
        # so find it again through the registry:
        vibeue.waits()                       # [<vibeue.Wait #1 'pawn' ok after 0.40s, 4 ticks>]
        # Inside ONE call, top-level `await asyncio.sleep(...)` lets the editor tick instead.

        # 2) chain the follow-up so it runs on the game thread when the wait completes:
        vibeue.wait_for(lambda: door.is_open()).then(lambda w: print("door", w.ok, w.elapsed_s))

    PIE objects: at PIE end the Python plugin purges wrapper references to each PIE world and the
    objects inside it, so a pending predicate that touches one raises on its next tick and the wait
    ends with .error set. The purge does NOT reach PIE objects outside the world (LocalPlayer,
    GameInstance, EnhancedInputLocalPlayerSubsystem): a finished wait's .result holding one stays
    in the recent list and keeps it alive. Call cancel_all_waits() before StopPIE; it ends pending
    waits and clears the finished list. A finished wait drops its predicate itself.

    A predicate that raises ends the wait with .error set. Without Slate (a headless process) the
    engine hands back an empty handle that never ticks: .registered is False and the wait only
    ends through cancel()/cancel_all_waits().

    While cancel_all_waits() runs (it fires each cancelled wait's .then callbacks), wait_for()
    returns an already-cancelled Wait, so a chained phase cannot re-arm itself mid-cancel.
    """
    if not math.isfinite(float(timeout_s)):
        raise ValueError("wait_for: timeout_s must be finite, got {!r}".format(timeout_s))
    reg = _wait_registry()
    wait = Wait(predicate, timeout_s, poll_s, description)
    wait.id = reg["next_id"]
    reg["next_id"] += 1
    reg["active"][wait.id] = wait
    if reg.get("cancelling"):
        wait.cancelled = True
        wait._finish()
        return wait
    try:
        wait._handle = unreal.register_slate_post_tick_callback(wait._tick)
        wait.registered = _slate_running()
    except Exception as exc:
        wait.error = "register_slate_post_tick_callback failed: {}".format(exc)
        wait._finish()
    return wait


wait_until = wait_for


def waits() -> list:
    """The active waits followed by the most recently finished ones (up to 32), oldest first.

    Example:
        for w in vibeue.waits():
            print(w)          # <vibeue.Wait #3 'seated' ok after 1.20s, 12 ticks>
    """
    reg = _wait_registry()
    return list(reg["recent"]) + [w for _, w in sorted(reg["active"].items())]


def cancel_all_waits() -> int:
    """Cancel every active wait, unregister every handle, and clear the finished list.

    Returns how many active waits were cancelled. Run it at the end of a gate, or when a callback
    seems to have leaked (output keeps appearing after a wait should have stopped).

    Example:
        print(vibeue.cancel_all_waits())   # -> 0 when nothing was pending
    """
    reg = _wait_registry()
    cancelled = 0
    reg["cancelling"] = True
    try:
        # A fresh snapshot each pass, since a .then callback may touch the registry. wait_for()
        # hands back already-cancelled waits while "cancelling" is set, so this converges; the
        # pass cap is only a backstop.
        for _ in range(100):
            if not reg["active"]:
                break
            for wait in list(reg["active"].values()):
                if not wait.done:
                    cancelled += 1
                wait.cancel()
                reg["active"].pop(wait.id, None)
        for wait in list(reg["active"].values()):
            # Reached only if the cap was hit: unregister each handle instead of dropping it live.
            _unregister_handle(wait._handle)
            wait._handle = None
            wait.done = wait.cancelled = True
        reg["active"].clear()
    finally:
        reg["cancelling"] = False
    del reg["recent"][:]
    return cancelled


def _active_wait_count() -> int:
    """How many waits are registered and not finished (for the automation test)."""
    return len(_wait_registry()["active"])


def _server_pie_world(world=None):
    """The PIE server/host world: the given one, else pie_worlds()['server'], else the editor game
    world when its path is a real /Game/...UEDPIE_0_ world (not a stale /Memory/ shell)."""
    if world is not None:
        return world
    found = pie_worlds().get("server")
    if found is not None:
        return found
    try:
        local = unreal.get_editor_subsystem(unreal.UnrealEditorSubsystem).get_game_world()
    except Exception:
        local = None
    if local is not None:
        try:
            path = local.get_path_name()
        except Exception:
            path = ""
        if path.startswith("/Game/") and "UEDPIE_0_" in path:
            return local
    return None


def player_ids(world=None) -> list:
    """Sorted distinct PlayerState player ids of the PlayerControllers in the PIE server world.

    Reads `get_editor_property("player_id")` because APlayerState.get_player_id() is not exposed
    to Python. Returns [] when no PIE server world exists; any other read failure raises (inside
    wait_for_players that ends the wait with .error set).

    Example:
        print(vibeue.player_ids())   # -> [256, 257, 258] in a 3-player listen session
    """
    world = _server_pie_world(world)
    if world is None:
        return []
    ids = set()
    controllers = unreal.GameplayStatics.get_all_actors_of_class(world, unreal.PlayerController)
    for pc in controllers or []:
        ps = get_prop(pc, "player_state", strict=True)
        if ps is None:
            continue    # not assigned yet
        pid = get_prop(ps, "player_id", strict=True)
        if pid is not None:
            ids.add(int(pid))
    return sorted(ids)


def wait_for_players(n: int, timeout_s: float = 15.0, world=None) -> Wait:
    """Wait until the PIE server world has at least n distinct PlayerController player ids.

    Built on wait_for(), so it never blocks: start it right after StartPIE (StartPIE is async too)
    and read it in a later call. The world is re-resolved every poll unless one is passed, because
    the PIE worlds do not exist yet in the call that starts PIE. Result is the id list.

    Example:
        vibeue.exec_tool("EditorToolset.EditorAppToolset", "StartPIE")
        w = vibeue.wait_for_players(3, timeout_s=20)
        # ... next call:
        print(w.ok, w.result)        # True [256, 257, 258]
    """
    wanted = int(n)

    def _enough():
        ids = player_ids(world)
        return ids if len(ids) >= wanted else None

    return wait_for(_enough, timeout_s=timeout_s, poll_s=0.25,
                    description="{} PIE players".format(wanted))


# --- Property access in PIE and on assets ----------------------------------------------------

def set_prop_pie(obj, name: str, value) -> bool:
    """set_editor_property with notify_mode NEVER — the safe way to write a LIVE PIE object.

    The default notify mode runs PostEditChange, and on a component of a Blueprint actor that calls
    RerunConstructionScripts() even in PIE (GIsEditor is true): every BP-added component of that
    actor is destroyed and recreated LOCALLY. On a client that leaves fresh empty components the
    server never resends; on the server the clients lose the pawn's components
    ("ReadContentBlockPayload failed ..."). NEVER skips the Pre/PostEditChange notifications, so no
    rebuild, no undo entry and no dirty mark (right for PIE, where nothing should be saved).

    Example:
        arm = pawn.get_component_by_class(unreal.SpringArmComponent)
        vibeue.set_prop_pie(arm, "target_arm_length", 0.0)
    """
    obj.set_editor_property(name, value, unreal.PropertyAccessChangeNotifyMode.NEVER)
    return True


_PROTECTED_READ = "is protected and cannot be read"


def get_prop(obj, name: str, default=None, *, strict: bool = False):
    """get_editor_property that returns `default` for a None obj or a PROTECTED property.

    Only the protected-property error ("Property 'X' for attribute 'x' on 'Y' is protected and
    cannot be read") is swallowed; anything else, such as a misspelled name ("Failed to find
    property ..."), still raises so a typo cannot pass as "no value". With strict=True only the
    None obj returns `default`.

    Example:
        ps = vibeue.get_prop(pc, "player_state")
        pid = vibeue.get_prop(ps, "player_id", -1)
    """
    if obj is None:
        return default
    try:
        return obj.get_editor_property(name)
    except Exception as exc:
        if not strict and _PROTECTED_READ in str(exc):
            return default
        raise


def dirty_snapshot() -> set:
    """Names of every dirty content AND map package right now (a set of '/Game/...' strings).

    Bracket a read-only audit with it so the audit's own dirt can be told apart from the user's
    unsaved work (and pass auto_save=false on those calls):

        before = vibeue.dirty_snapshot()
        # ... the audit ...
        print(vibeue.dirty_delta(before))   # {'dirtied': [], 'cleaned': []}
    """
    names = set()
    utils = unreal.EditorLoadingAndSavingUtils
    for getter in (utils.get_dirty_content_packages, utils.get_dirty_map_packages):
        try:
            packages = getter()
        except Exception:
            continue
        for package in packages or []:
            try:
                names.add(package.get_name())
            except Exception:
                pass
    return names


def dirty_delta(before: set) -> dict:
    """{'dirtied': [...], 'cleaned': [...]} between a dirty_snapshot() and now, sorted.

    Example:
        before = vibeue.dirty_snapshot()
        unreal.BlueprintService.get_timelines("/Game/BP_Player")
        delta = vibeue.dirty_delta(before)
        assert not delta["dirtied"], delta
    """
    now = dirty_snapshot()
    before = set(before or ())
    return {"dirtied": sorted(now - before), "cleaned": sorted(before - now)}


def _package_name(obj):
    try:
        return obj.get_outermost().get_name()
    except Exception:
        return None


def set_array_prop(obj, name: str, values, *, force_dirty: bool = True) -> dict:
    """Replace an array property so the change is REAL: notified, undoable and marked dirty.

    get_editor_property() returns a LIVE reference to an array, so the usual
    `arr = obj.get_editor_property(n); arr.append(x); obj.set_editor_property(n, arr)` edits the
    asset with no notification, then the set compares the array with itself, finds it identical and
    skips PreEditChange/PostEditChange: no Modify(), no dirty mark, no undo entry, and any
    "save if dirty" path silently skips the edit. This helper copies `values` into a fresh list,
    sets it with PropertyAccessChangeNotifyMode.ALWAYS (Pre/PostEditChange run even when the value
    reads identical) and, with force_dirty, calls obj.modify(True), which marks the package dirty
    (UPackage.mark_package_dirty is not exposed to Python in 5.8).

    Build `values` from a COPY taken before touching the live array, never from the live array you
    already mutated (the undo snapshot would then hold the mutated state too). Still save with
    `unreal.EditorAssetLibrary.save_asset(path, only_if_is_dirty=False)` and confirm the file
    changed on disk.

    Returns {"applied": bool, "dirty": bool|None, "error": str}; dirty is whether the outermost
    package is in dirty_snapshot() afterwards (None if the package cannot be named).

    Example:
        frags = list(da.get_editor_property("fragments"))      # a COPY
        s = unreal.InstancedStruct()
        s.import_text("/Script/MyGame.WeightFragment(WeightPerUnit=0.02)")
        print(vibeue.set_array_prop(da, "fragments", frags + [s]))
        unreal.EditorAssetLibrary.save_asset(da.get_path_name(), only_if_is_dirty=False)
    """
    out = {"applied": False, "dirty": None, "error": ""}
    try:
        obj.set_editor_property(name, list(values), unreal.PropertyAccessChangeNotifyMode.ALWAYS)
        out["applied"] = True
    except Exception as exc:
        out["error"] = str(exc)
        return out
    if force_dirty:
        try:
            obj.modify(True)
        except Exception as exc:
            out["error"] = "modify failed: {}".format(exc)
    package = _package_name(obj)
    if package:
        out["dirty"] = package in dirty_snapshot()
    return out


# --- Checked, scoped package saves --------------------------------------------------------------

class PackageSaveError(RuntimeError):
    """Base of the safe_save_packages() errors. `.result` is the per-package outcome dict."""

    def __init__(self, message: str, result: dict):
        super().__init__(message)
        self.result = result


class PackageSaveRefused(PackageSaveError):
    """safe_save_packages() refused the request before writing anything."""


class PackageSaveFailed(PackageSaveError):
    """A save in safe_save_packages() failed, or the engine also saved a package that was not listed. Packages
    saved before the failure stay saved (there is no rollback)."""


_EXTERNAL_FOLDERS = ("__ExternalActors__", "__ExternalObjects__")
_UNSCOPABLE_MOUNTS = ("/Temp", "/Script", "/Memory", "/Config")
_ASCII_LOWER = str.maketrans("ABCDEFGHIJKLMNOPQRSTUVWXYZ", "abcdefghijklmnopqrstuvwxyz")


def _fold(name: str) -> str:
    """Package names compare case-insensitively, ASCII letters only (as FName does)."""
    return name.translate(_ASCII_LOWER)


def _clean_root(value) -> str:
    if not isinstance(value, str):
        raise ValueError("root must be a folder path string such as '/Game/MyTool': {!r}".format(value))
    root = value.strip().rstrip("/")
    if not root.startswith("/") or "//" in root or "." in root or ":" in root or root.count("/") < 2:
        raise ValueError("root must be a folder inside a mount point, such as '/Game/MyTool' (a whole mount "
                         "like '/Game' is too wide to scope a save): {!r}".format(value))
    if _fold(root).startswith(tuple(_fold(m) + "/" for m in _UNSCOPABLE_MOUNTS)):
        raise ValueError("{} hold no saveable content: {!r}".format(", ".join(_UNSCOPABLE_MOUNTS), value))
    if any("/{}/".format(_fold(f)) in _fold(root) + "/" for f in _EXTERNAL_FOLDERS):
        raise ValueError("give the level's folder as the root, not its {} folder: {!r}".format(
            " / ".join(_EXTERNAL_FOLDERS), value))
    return root


def _under_root(path: str, root: str) -> bool:
    """A package inside the folder `root` ('/Game/Tool' covers '/Game/Tool/A', not '/Game/ToolKit/A')."""
    return _fold(path).startswith(_fold(root) + "/")


def _mount(name: str) -> str:
    parts = name.split("/", 2)
    return _fold(parts[1]) if name.startswith("/") and len(parts) > 1 else ""


_INVALID_PACKAGE_CHARS = set("\\:*?\"<>|' ,.&!~\n\r\t@#")   # INVALID_LONGPACKAGE_CHARACTERS (NameTypes.h)
_INVALID_OBJECT_CHARS = set("\"' ,/.:|&!~\n\r\t@#(){}[]=;^%$`")   # INVALID_OBJECTNAME_CHARACTERS
_MAX_NAME = 1023                                              # NAME_SIZE - 1, in UTF-16 units (TCHAR)


def _tchar_len(text: str) -> int:
    try:
        return len(text.encode("utf-16-le")) // 2
    except UnicodeEncodeError:   # a lone surrogate: not a name the engine can hold
        return _MAX_NAME + 1


def _is_package_name(name) -> bool:
    """A long package name ('/Game/A/B'): not an object path, not a file path."""
    if not (isinstance(name, str) and name.startswith("/") and name.count("/") >= 2 and "\x00" not in name):
        return False
    parts = name.split("/")[1:]
    return all(parts) and _tchar_len(name) <= _MAX_NAME and not _INVALID_PACKAGE_CHARS & set(name)


def _package_of_path(path: str):
    """'/Game/A/B', '/Game/A/B.B' or '/Game/A/B.B:Sub.Sub' -> ('/Game/A/B', subobject path or None); None when
    the text is not one of those forms (checked here, so a malformed path never reaches an engine lookup)."""
    package, sep, objects = path.partition(".")
    if not _is_package_name(package):
        return None
    if not sep:
        return package, None
    top, colon, sub = objects.partition(":")
    names = [top] + ([n for n in sub.split(".")] if colon else [])
    # The whole suffix is bounded, not only each name: an unresolved subobject path can leave the rest of it to be
    # made into one FName (UObjectGlobals.cpp ResolveName2 / StaticFindObject), which asserts past NAME_SIZE.
    if "\x00" in objects or _tchar_len(objects) > _MAX_NAME:
        return None
    if not all(n and not _INVALID_OBJECT_CHARS & set(n) for n in names):
        return None
    return package, (path if colon else None)


def _scope_path(package: str) -> str:
    """'/Game/__ExternalActors__/Maps/L/0/AB/XYZ' -> '/Game/Maps/L/0/AB/XYZ'; other names unchanged."""
    parts = package.split("/")
    if len(parts) > 3 and _fold(parts[2]) in {_fold(f) for f in _EXTERNAL_FOLDERS}:
        return "/".join(parts[:2] + parts[3:])
    return package


def _in_scope(name: str, owner: str, roots: list) -> bool:
    """In a root by its own path, or an external package of a level in a root and stored on the level's mount.
    (External packages on another mount, such as a plugin's Content Bundle or External Data Layer actors, need a
    root on that mount, e.g. '/MyPlugin/ContentBundle'.)"""
    if any(_under_root(_scope_path(name), r) for r in roots):
        return True
    return bool(owner) and _mount(owner) == _mount(name) and any(_under_root(owner, r) for r in roots)


def _resolve_package_name(value) -> str:
    """A package name from a name, an object path or a loaded object. A loaded subobject path
    ('/Game/Maps/L.L:PersistentLevel.Actor') resolves to the object's own package, which for an external actor
    is its external package, not the level. An unresolved subobject path comes back unchanged (and is refused)."""
    if isinstance(value, unreal.Object):
        package = value.get_package()
        if package is None:
            raise ValueError("object has no package: {!r}".format(value))
        return package.get_name()
    if not isinstance(value, str):
        raise TypeError("not a package name or object: {!r}".format(value))
    value = value.strip()
    parsed = _package_of_path(value)
    if parsed is None:
        return value                                           # refused: not a package name
    package_name, subobject = parsed
    if subobject is None:
        return package_name
    obj = unreal.find_object(None, subobject) if unreal.find_package(package_name) is not None else None
    package = obj.get_package() if obj is not None else None
    return package.get_name() if package is not None else value


def _package_save_info(name: str):
    """unreal.PythonTools.get_package_save_info(name); one place, so a test can stand in for the engine."""
    return unreal.PythonTools.get_package_save_info(name)


def _would_write(info) -> set:
    """The other packages the engine writes when it saves this package (FileHelpers.cpp SaveWorld / SaveAsset)."""
    externals = info.external_packages if info.newly_created else info.dirty_external_packages
    return {str(p) for p in externals} | {str(p) for p in info.map_data_packages}


_NO_FILE = "no file"


def _file_stamp(filename: str):
    """(mtime_ns, size); _NO_FILE when there is no such file. Other errors raise: an unreadable state is not an
    absent file."""
    try:
        stat_result = os.stat(filename)
    except FileNotFoundError:
        return _NO_FILE
    return (stat_result.st_mtime_ns, stat_result.st_size)


def safe_save_packages(packages, *, roots, before) -> dict:
    """Save exactly the packages you name, check each save, and refuse anything that would write other work.

    The engine's batch saves (EditorLoadingAndSavingUtils.save_packages, EditorAssetLibrary.save_loaded_assets)
    answer ONE bool: when a later package fails, the earlier ones are already on disk and nothing says which.
    Saving a package also saves its dirty external packages: for a World Partition level, every dirty actor and
    actor folder, including actors someone else edited; for a never-saved package, all of them, dirty or not. A
    level's save also rewrites its map build data even when that is clean. And dirty_delta() cannot see a second
    edit to a package that was already dirty. So:

    1. The WHOLE request is validated before the first write. PackageSaveRefused (nothing written) when a name is
       not a package, a package is not loaded (or only partly loaded: its save would load the rest first, so
       what it writes cannot be known), is outside `roots`, was already dirty in `before` (it may hold someone
       else's unsaved edits), is empty and was never saved (nothing to write: discard it), or a save the request
       makes would also write a package you did not list, or the request's dependencies form a cycle.
       What a save writes comes from the engine (unreal.PythonTools.get_package_save_info): external packages,
       External Data Layer and Content Bundle actors included, and map build data.
    2. Packages are saved one at a time, each checked, a package before any listed package whose save writes it
       (otherwise in the order given). Just before each save the package is read again; if it is now partly
       loaded or would write a package outside the validated plan, the run stops there. A save must return
       True, leave the package clean and leave its file on disk. A listed package that another listed save
       writes is saved on its own first, even when it is clean (so map build data you list is written twice).
       An empty package (a deleted actor's) is saved by deleting its file: "deleted", checked by the file being
       gone. A listed package that is clean and that no listed save writes is not written: "unchanged", with a
       warning (already saved, or the edit never marked it dirty: use modify() or set_array_prop()).

    3. The first failure stops the run with PackageSaveFailed. Packages saved before it STAY saved (no rollback,
       no retry); a later package whose state cannot be told apart from a write is listed in "failed" with the
       reason in "errors". A save that also saved an unlisted dirty package stops the run the same way
       ("also_saved"); an unlisted package that was clean cannot be seen this way, which is why step 1 refuses
       such saves.

    packages: package names ('/Game/Tool/DA_X'), object paths ('/Game/Tool/DA_X.DA_X') or loaded objects; one or
        a list. For a level with external actors, list the actor and actor folder packages you changed too
        (dirty_delta(before)["dirtied"] lists them); they are in scope through their level's folder when they
        are on the level's mount. External packages on another mount (a plugin's Content Bundle or External Data
        Layer actors) need a root on that mount, e.g. '/MyPlugin/ContentBundle'.
    roots: list of folders the save may write in, e.g. ['/Game/Tool']. '/Game/Tool' covers '/Game/Tool/A', not
        '/Game/ToolKit/A' or '/Game/Tool' itself. A whole mount ('/Game'), /Temp, /Script, /Memory, /Config and
        __ExternalActors__ / __ExternalObjects__ folders are refused (ValueError).
    before: the names of the packages that were dirty BEFORE your edits: a set (or list/tuple). Take it with
        set(unreal.PythonTools.get_dirty_packages(True)), the same enumeration this helper uses (dirty_snapshot()
        skips packages whose names it cannot read, which would make someone else's package look like yours). After a
        PackageSaveFailed, retry with the SAME `before`: a fresh snapshot counts your own unsaved packages as
        someone else's. A package that was already dirty when your work began (for example one the engine
        dirtied while loading a level) cannot be saved through this helper; save or discard it first.

    Raises PIEActiveError while PIE runs, TypeError / ValueError for malformed arguments (an empty `packages`
    included), PackageSaveRefused / PackageSaveFailed (both PackageSaveError) otherwise.

    Returns {"ok": True, "saved": [...], "deleted": [...], "unchanged": [...], "failed": [], "errors": {},
    "not_attempted": [], "refused": {}, "also_saved": []}; the exceptions carry the same dict as `.result`.
    "refused" and "errors" map package names to reasons. Names use the engine's spelling. Each package is its own
    engine save (and source-control checkout), which is slower than one batch save.

    Example:
        before = set(unreal.PythonTools.get_dirty_packages(True))
        # ... create or edit assets under /Game/MyTool ...
        out = vibeue.safe_save_packages(vibeue.dirty_delta(before)["dirtied"], roots=["/Game/MyTool"],
                                        before=before)
    """
    require_no_pie("safe_save_packages")
    if not isinstance(before, (set, frozenset, list, tuple)):
        raise TypeError("before must be the set of dirty package names from before your edits "
                        "(set(unreal.PythonTools.get_dirty_packages(True))), got {}".format(type(before).__name__))
    bad = [p for p in before if not _is_package_name(p)]
    if bad:
        raise ValueError("before holds entries that are not package names: {!r}".format(bad[:5]))
    if isinstance(roots, (str, bytes, dict)):
        raise ValueError("roots must be a list of folders such as ['/Game/MyTool'], got {}".format(
            type(roots).__name__))
    clean_roots = [_clean_root(r) for r in roots]
    if not clean_roots:
        raise ValueError("roots is empty")
    if isinstance(packages, (str, unreal.Object)):
        packages = [packages]
    if isinstance(packages, (bytes, dict)):
        raise TypeError("packages must be a list of package names or objects, got {} (for dirty_delta() pass its "
                        "['dirtied'] list)".format(type(packages).__name__))
    requested = [_resolve_package_name(p) for p in packages]
    if not requested:
        raise ValueError("packages is empty")
    pre_dirty = {_fold(p) for p in before}
    utils = unreal.EditorLoadingAndSavingUtils

    # Enumerate first: listing dirty world packages can itself mark a never-saved world dirty
    # (FileHelpers.cpp EnumerateDirtyWorldPackages), so every package's state is read after it.
    dirty_now = set(unreal.PythonTools.get_dirty_packages(True))
    result = {"ok": False, "saved": [], "deleted": [], "unchanged": [], "failed": [], "errors": {},
              "not_attempted": [], "refused": {}, "also_saved": []}
    names, info, seen = [], {}, set()
    for value in requested:
        if not _is_package_name(value):
            if _fold(value) not in seen:
                seen.add(_fold(value))
                names.append(value)
                result["refused"][value] = "not loaded, or not a package name"
            continue
        i = _package_save_info(value)
        name = str(i.package_name)
        if _fold(name) not in seen:
            seen.add(_fold(name))
            names.append(name)
            info[name] = i

    for name in names:
        i = info.get(name)
        if name in result["refused"]:
            continue
        if not i.loaded:
            result["refused"][name] = "not loaded (no such package in memory)"
        elif not i.fully_loaded:
            result["refused"][name] = ("only partly loaded: its save would load the rest first, so what it writes "
                                       "cannot be checked (load it fully, e.g. EditorAssetLibrary.load_asset)")
        elif not str(i.filename):
            result["refused"][name] = "no file path for this package"
        elif i.empty and not i.file_exists:
            result["refused"][name] = "empty and no file on disk: nothing to write or delete (discard it instead)"
        elif not _in_scope(name, str(i.owner_package), clean_roots):
            result["refused"][name] = "outside roots {}".format(clean_roots)
        elif _fold(name) in pre_dirty:
            result["refused"][name] = ("already dirty in `before`: it may hold unsaved edits that are not yours "
                                       "(after a failed save, retry with the original `before`)")

    # The write plan: the dirty listed packages, plus every listed package one of their saves writes (which is
    # then saved too, so its own writes count), to a fixed point.
    by_fold = {_fold(n): n for n in names}
    valid = [n for n in names if n not in result["refused"]]
    to_save = {n for n in valid if info[n].dirty}
    pending = list(to_save)
    while pending:
        for w in _would_write(info[pending.pop()]):
            listed = by_fold.get(_fold(w))
            if listed in info and listed not in to_save and listed not in result["refused"]:
                to_save.add(listed)
                pending.append(listed)
    for name in [n for n in valid if n in to_save]:
        i = info[name]
        unlisted = [w for w in sorted(_would_write(i)) if _fold(w) not in seen]
        if unlisted:
            why = []
            if set(unlisted) & {str(d) for d in i.map_data_packages}:
                why.append("a level's save rewrites its map build data even when it is clean")
            if i.newly_created and set(unlisted) & {str(e) for e in i.external_packages}:
                why.append("a never-saved package's save writes all its external packages")
            result["refused"][name] = "saving it would also write {} package(s) you did not list{}: {}".format(
                len(unlisted), " ({})".format("; ".join(why)) if why else "", unlisted)
    if result["refused"]:
        result["not_attempted"] = [n for n in names if n not in result["refused"]]
        raise PackageSaveRefused("safe_save_packages refused, nothing was written: {}".format(
            "; ".join("{}: {}".format(k, v) for k, v in result["refused"].items())), result)

    # Dependencies first: a package before every listed save that writes it; otherwise the caller's order.
    position = {n: k for k, n in enumerate(names)}
    deps = {n: sorted({by_fold[_fold(w)] for w in _would_write(info[n]) if _fold(w) in by_fold},
                      key=position.get) if n in to_save else [] for n in names}
    order, placed, visiting, cycle = [], set(), [], []

    def _place(name):
        if name in placed or cycle:
            return
        if name in visiting:
            cycle.extend(visiting[visiting.index(name):] + [name])
            return
        visiting.append(name)
        for dep in deps[name]:
            _place(dep)
        visiting.pop()
        placed.add(name)
        order.append(name)
    for name in names:
        _place(name)
    if cycle:
        result["refused"] = {n: "each of these saves writes the next, in a cycle: {}".format(" -> ".join(cycle))
                             for n in dict.fromkeys(cycle)}
        result["not_attempted"] = [n for n in names if n not in result["refused"]]
        raise PackageSaveRefused("safe_save_packages refused, nothing was written: dependency cycle {}".format(
            " -> ".join(cycle)), result)

    unlisted_dirty = sorted(p for p in dirty_now if _fold(p) not in seen)
    stamps = {}
    for n in order:
        try:
            stamps[n] = _file_stamp(str(info[n].filename))
        except OSError as exc:
            result["refused"][n] = "cannot read its file: {!r}".format(exc)
            continue
        if info[n].empty and stamps[n] == _NO_FILE:   # the baseline every later "deleted" is judged against
            result["refused"][n] = "empty and no file on disk: nothing to write or delete"
    if result["refused"]:
        result["not_attempted"] = [n for n in order if n not in result["refused"]]
        raise PackageSaveRefused("safe_save_packages refused, nothing was written: {}".format(
            "; ".join("{}: {}".format(k, v) for k, v in result["refused"].items())), result)

    def _swept():
        out = []
        for p in unlisted_dirty:
            package = unreal.find_package(p)
            if package is None or not utils.is_package_dirty(package):
                out.append(p)
        return out

    def _sort_rest(index):
        """Sort order[index + 1:] by what is on disk and in memory now: written, deleted, not attempted, or (when
        the two disagree) failed with the reason."""
        for later in order[index + 1:]:
            i = info[later]
            try:
                now = _file_stamp(str(i.filename))
                package = unreal.find_package(later)
                dirty = package is not None and bool(utils.is_package_dirty(package))
            except Exception as exc:   # noqa: BLE001 - report it as unknown
                result["failed"].append(later)
                result["errors"][later] = "outcome unknown: {!r}".format(exc)
                continue
            changed = now != stamps[later]
            if i.empty and stamps[later] != _NO_FILE and now == _NO_FILE:
                result["deleted"].append(later)
            elif package is None:
                result["failed"].append(later)
                result["errors"][later] = "outcome unknown: no longer loaded (file {})".format(
                    "changed" if changed else "unchanged")
            elif changed and not dirty and now != _NO_FILE:
                result["saved"].append(later)
            elif not changed and (dirty or not i.dirty):
                result["not_attempted"].append(later)
            else:
                result["failed"].append(later)
                result["errors"][later] = "outcome unknown: file {}, package {}".format(
                    "changed" if changed else "unchanged", "dirty" if dirty else "clean")

    def _stop(index, message):
        _sort_rest(index)
        if not result["also_saved"] and "also_saved" not in result["errors"]:
            try:
                result["also_saved"] = _swept()
            except Exception as exc:   # noqa: BLE001 - keep the outcome
                result["errors"]["also_saved"] = "could not check: {!r}".format(exc)
        return PackageSaveFailed("{}; already saved: {}; not attempted: {}; unlisted packages also saved: {}".format(
            message, result["saved"] + result["deleted"] or "none", result["not_attempted"] or "none",
            result["also_saved"] or "none"), result)

    index, name = -1, None
    try:
        for index, name in enumerate(order):
            i = info[name]
            if name not in to_save:
                result["unchanged"].append(name)
                continue
            filename = str(i.filename)
            package = unreal.find_package(name)
            fresh = _package_save_info(name)
            planned = {_fold(w) for w in _would_write(i)}
            new_writes = [w for w in sorted(_would_write(fresh)) if _fold(w) not in planned]
            problem = ("no longer loaded" if package is None or not fresh.loaded else
                       "now only partly loaded" if not fresh.fully_loaded else
                       "its save would now also write package(s) outside the validated plan: {}".format(new_writes)
                       if new_writes else None)
            if problem:
                result["failed"].append(name)
                result["errors"][name] = problem
                raise _stop(index, "{} not saved: {}".format(name, problem))
            returned = bool(utils.save_packages([package], False))
            after = unreal.find_package(name)
            now = _file_stamp(filename)
            if i.empty:
                ok = returned and now == _NO_FILE
                error = "save returned {}; file {}".format(returned, "gone" if now == _NO_FILE else "still on disk")
            else:
                still_dirty = after is None or bool(utils.is_package_dirty(after))
                ok = returned and not still_dirty and now != _NO_FILE
                error = "save returned {}; package {}; file {}".format(
                    returned, "still dirty" if still_dirty else "clean", "missing" if now == _NO_FILE else "on disk")
            if not ok:
                result["failed"].append(name)
                result["errors"][name] = error
                raise _stop(index, "saving {} failed ({})".format(name, error))
            result["deleted" if i.empty else "saved"].append(name)
            swept = _swept()
            if swept:
                result["also_saved"] = swept
                raise _stop(index, "saving {} also saved package(s) that were not listed: {}; stopped".format(
                    name, swept))
    except PackageSaveFailed:
        raise
    except Exception as exc:   # noqa: BLE001 - an engine call raised mid-run: report what is known
        recorded = result["saved"] + result["deleted"] + result["unchanged"] + result["failed"]
        if name not in recorded:
            result["failed"].append(name)
            result["errors"][name] = "raised {!r}".format(exc)
            raise _stop(index, "saving {} raised {!r}".format(name, exc)) from exc
        result["errors"]["also_saved"] = "checking after saving {} raised {!r}".format(name, exc)
        raise _stop(index, "checking for unlisted writes after saving {} raised {!r}".format(name, exc)) from exc

    try:
        result["also_saved"] = sorted(p for p in dirty_now - set(unreal.PythonTools.get_dirty_packages(True))
                                      if _fold(p) not in seen)
    except Exception as exc:   # noqa: BLE001 - every save is done; the final check could not run
        result["errors"]["also_saved"] = "final check raised {!r}".format(exc)
        raise PackageSaveFailed("every listed save succeeded, but the final check for unlisted writes raised {!r}"
                                .format(exc), result) from exc
    if result["also_saved"]:
        raise PackageSaveFailed("the engine also saved package(s) that were not listed: {}".format(
            result["also_saved"]), result)
    if result["unchanged"]:
        try:
            unreal.log_warning("vibeue.safe_save_packages: not dirty, not written (already saved, or the edit did "
                               "not mark them dirty): {}".format(result["unchanged"]))
        except Exception:   # noqa: BLE001 - logging is best effort
            pass
    result["ok"] = True
    return result


# --- Fab installs ------------------------------------------------------------------------------

# UE 5.9 Fab plugin, FabActiveWorkflowRegistry.cpp:
#   TryAddWorkflow (:59):         FAB_LOG("Fab workflow registered for asset %s (%d in flight)", *AssetId, Num)
#   HandleWorkflowFinished (:30): FAB_LOG("Fab workflow %s for asset %s", bCancelled ? "cancelled" : "completed", ...)
# FAB_LOG is UE_LOG(LogFab, Display, ...) (FabLog.h), so the records read "LogFab: Display: Fab workflow ...". The
# registry is private to the plugin (no FAB_API), so these records are the only signal a script can read.
_FAB_LOG_PREFIX = "LogFab: Display: "
_FAB_REGISTERED = re.compile(r"Fab workflow registered for asset (.+) \(\d+ in flight\)")
_FAB_END = re.compile(r"Fab workflow (completed|cancelled) for asset (.+)")
_LOG_STAMP = re.compile(r"\[[^\]\r\n]*\]\[[ \d]*\]")            # "[2026.12.20-10.00.00:123][ 42]"
_LOG_ARG = re.compile(r'(?<![A-Za-z0-9])(?:abslog|log|logfilename)=(?:"([^"]+)"|(\S+))', re.I)
_FAB_READ_CAP = 4 * 1024 * 1024        # bytes read from one log file per poll


def _log_records(data: bytes):
    """(line, end offset) of each complete line of `data`, decoded; the incomplete tail is left out."""
    start = 0
    while True:
        end = data.find(b"\n", start)
        if end < 0:
            return
        yield data[start:end].decode("utf-8", "replace").rstrip("\r").lstrip("\ufeff"), end + 1
        start = end + 1


def _record_body(line: str, stamped: bool):
    """The record without its time stamp; None for a line that is no record (no stamp when the log has them: a
    later line of a multi-line message)."""
    m = _LOG_STAMP.match(line)
    if m:
        return line[m.end():]
    return None if stamped else line


def _fab_find_marker(data: bytes, marker: str):
    """((start of the marker's record, offset just past it, whether it is stamped) or None, bytes of complete lines
    read). An incomplete last line is not consumed."""
    start = 0
    for line, end in _log_records(data):
        m = _LOG_STAMP.match(line)
        if (line[m.end():] if m else line) == "LogPython: " + marker:
            return (start, end, bool(m)), end
        start = end
    return None, start


def _fab_scan(data: bytes, listing_id: str, stamped: bool, registered: bool, prefix: str = None):
    """("completed" / "cancelled" / None, bytes consumed, registered) over the complete lines of `data`.

    The end record of exactly `listing_id` counts only after that id's own registration record (`registered`
    carries it across reads): an end record with no registration after the baseline belongs to an earlier install.
    Other ids, other categories or verbosities, and unstamped lines in a stamped log are not records. An incomplete
    last line is not consumed: read it again with what follows.
    """
    prefix = _FAB_LOG_PREFIX if prefix is None else prefix
    consumed = 0
    for line, end in _log_records(data):
        consumed = end
        body = _record_body(line, stamped)
        if body is None or not body.startswith(prefix):
            continue
        body = body[len(prefix):]
        if not registered:
            m = _FAB_REGISTERED.fullmatch(body)
            registered = bool(m and m.group(1) == listing_id)
            continue
        m = _FAB_END.fullmatch(body)
        if m and m.group(2) == listing_id:
            return m.group(1), consumed, True
    return None, consumed, registered


def _log_candidates() -> list:
    """Files this editor may be logging to: -abslog= / -log= / -logfilename= of its command line, and every *.log
    in the project's log folder (a second editor of a project writes <Project>_2.log, OutputDeviceFile.cpp)."""
    log_dir = unreal.Paths.convert_relative_path_to_full(unreal.Paths.project_log_dir())
    paths = []
    for m in _LOG_ARG.finditer(unreal.SystemLibrary.get_command_line() or ""):
        value = m.group(1) or m.group(2)
        paths.append(value if os.path.isabs(value) else os.path.join(log_dir, value))
    try:
        paths += [os.path.join(log_dir, n) for n in sorted(os.listdir(log_dir)) if n.lower().endswith(".log")]
    except OSError:
        pass
    return list({os.path.normcase(os.path.abspath(p)): os.path.abspath(p) for p in paths}.values())


def _file_identity(st) -> tuple:
    """What stays the same while a log file is only appended to: device and file id (Windows fills st_ino from the
    file index) and, on Windows, the creation time."""
    birth = getattr(st, "st_birthtime", None)
    if birth is None and os.name == "nt":
        birth = st.st_ctime
    return (st.st_dev, st.st_ino, birth)


def _read_chunk(path: str, offset: int):
    """(at most _FAB_READ_CAP bytes from offset, identity of the file read) or (b"", None) when it cannot be read."""
    try:
        with open(path, "rb") as handle:
            identity = _file_identity(os.fstat(handle.fileno()))
            handle.seek(offset)
            return handle.read(_FAB_READ_CAP), identity
    except OSError:
        return b"", None


def _read_pinned(pin: dict, offset: int):
    """(bytes from offset, None), or (b"", reason) when the file is no longer the one that held the marker: another
    file id, shorter than what was read, or other bytes where the marker record was. Checked on the handle read."""
    try:
        with open(pin["path"], "rb") as handle:
            st = os.fstat(handle.fileno())
            if _file_identity(st) != pin["identity"]:
                return b"", "replaced by another file"
            if st.st_size < offset:
                return b"", "truncated"
            handle.seek(pin["marker_at"])
            if handle.read(len(pin["marker_bytes"])) != pin["marker_bytes"]:
                return b"", "marker record overwritten"
            handle.seek(offset)
            return handle.read(_FAB_READ_CAP), None
    except FileNotFoundError:
        return b"", "removed"
    except OSError:
        return b"", None


def fab_install_baseline() -> dict:
    """Take the "before" for wait_for_fab_install(): call it right BEFORE FabToolset InstallFabListing.

    Records the dirty packages (unreal.PythonTools.get_dirty_packages(True)) and the size of each log file this
    editor may be writing, then logs a unique marker record; wait_for_fab_install() reads the log that holds the
    marker, from the marker on. Returns a plain dict {"marker", "dirty", "logs"}; keep it unchanged.

    Example:
        b = vibeue.fab_install_baseline()
        await call_tool("FabToolset.FabToolset.InstallFabListing", listingId=row["listingId"], ...)
        out = await vibeue.wait_for_fab_install(row["listingId"], b, timeout_s=900, save=True)
    """
    logs = {}
    for path in _log_candidates():
        try:
            logs[path] = os.path.getsize(path)
        except FileNotFoundError:
            logs[path] = 0
        except OSError:
            continue
    dirty = sorted(str(p) for p in unreal.PythonTools.get_dirty_packages(True))
    marker = "vibeue.fab_install_baseline {}".format(os.urandom(8).hex())
    unreal.log(marker)
    return {"marker": marker, "dirty": dirty, "logs": logs}


def _check_baseline(baseline) -> None:
    if not isinstance(baseline, dict) or set(baseline) != {"marker", "dirty", "logs"}:
        raise TypeError("baseline must be the dict fab_install_baseline() returned, got {!r}".format(
            type(baseline).__name__ if not isinstance(baseline, dict) else sorted(baseline)))
    marker, dirty, logs = baseline["marker"], baseline["dirty"], baseline["logs"]
    if not (isinstance(marker, str) and marker.startswith("vibeue.fab_install_baseline ")
            and isinstance(dirty, list) and all(isinstance(p, str) for p in dirty)
            and isinstance(logs, dict) and all(isinstance(k, str) and isinstance(n, int) for k, n in logs.items())):
        raise ValueError("baseline is not a fab_install_baseline() result (marker, dirty list, logs dict)")


_FAB_SAVE_PASSES = 3     # wait_for_fab_install: a first save pass, then passes for packages it dirtied again


async def wait_for_fab_install(listing_id: str, baseline: dict, *, timeout_s: float = 600.0, save: bool = False,
                               roots=("/Game/Fab",), poll_s: float = 0.5) -> dict:
    """Wait for ONE Fab install to end, and tell a finished workflow apart from an install that is on disk.

    FabToolset InstallFabListing returns at once ("handed-to-editor"). The Fab plugin logs
    `LogFab: Display: Fab workflow registered for asset <listing id> (<n> in flight)` when it starts an install and
    `LogFab: Display: Fab workflow completed for asset <listing id>` (or `cancelled`) when it ends
    (FabActiveWorkflowRegistry.cpp). For an asset pack the files are on disk by then. For a Megascans / glTF / FBX
    import the end record comes right after the import, with the new assets still UNSAVED in memory: closing the
    editor without saving loses them, and the next session finds nothing.

    This helper (opt-in; needs a top-level `await`, as in scripts run by run_isolated_editor.py):
    1. reads the log that holds `baseline`'s marker, from the marker on, for the registration record of exactly
       `listing_id` and then its end record (records of other ids, copies of the text in other categories, lines
       that are not records, and an end record with no registration after the marker are ignored). The log file
       is pinned when the marker is found (file id, creation time on Windows, the marker's bytes at its offset)
       and checked on every read: a log replaced or truncated, or with its marker record overwritten, ends the
       wait as "log_replaced";
    2. lists the packages dirty now that were not dirty in `baseline` (anything else that became dirty during
       the wait is listed too: do not edit packages while waiting);
    3. with save=True and status "completed" only, saves those of them inside `roots` (default the Fab import
       root /Game/Fab; pass a narrower folder when you know it) with safe_save_packages(..., before=baseline's
       dirty set), so nothing that was dirty before, nothing outside `roots` and nothing unlisted is written. A
       later save of the pass can dirty a package the pass already saved (saving a Nanite static mesh sets the
       Nanite usage flag on its material instance), so those are saved again, in at most 3 passes in all (none
       after a save error);
    4. checks each new package on disk and in memory, and reports as saved only what it verified.

    It sees ONLY packages that became dirty since the baseline. Files an install writes straight to disk are not
    listed: an asset pack's files, and the parent materials a Megascans import copies with autosave
    (QuixelImportWorkflow.cpp, AdvancedCopyPackages with bForceAutosave=true). Tested against stand-in records
    written to the log, not against a real Fab install (that needs a signed-in account and the network).

    listing_id: the `listingId` passed to InstallFabListing (compared exactly).
    baseline: fab_install_baseline(), taken before the install call.
    timeout_s: seconds to wait (a number, finite, >= 0); an end record read after it is not accepted.
    save: True or False (a real bool). poll_s: seconds between log reads (a number > 0; capped to the time left).

    Arguments are checked before anything is read; TypeError / ValueError otherwise (`roots` as for
    safe_save_packages, also with save=False).

    Returns {
      "status": "completed" | "cancelled" | "timeout" | "no_log" (no marker found before the deadline; no log
                selected) | "log_replaced" (the marked log was replaced or truncated, or its marker record was
                overwritten),
      "log_path": the log read (None for "no_log"),
      "dirty_packages": new dirty packages (sorted),
      "saved_packages": new packages safe_save_packages reported saved AND now on disk and clean ([] without save),
      "deleted_packages": new packages safe_save_packages saved by deleting their file (empty packages), file gone
                          and clean,
      "outside_roots": new dirty packages left unsaved because they are outside `roots` (save=True only),
      "missing_on_disk": new packages with no file on disk, other than deleted_packages (lost on restart),
      "unsaved": new packages still dirty (also one that each pass dirtied again),
      "save_error": the PackageSaveError text when the save refused or failed (else ""),
      "save_passes": the save passes made (0 when nothing was saved, at most 3)}.
    Nothing this helper saw is left unsaved only when status is "completed" and save_error, outside_roots,
    missing_on_disk and unsaved are all empty.

    Example:
        b = vibeue.fab_install_baseline()
        await call_tool("FabToolset.FabToolset.InstallFabListing", listingId=lid, title=title, **opt)
        out = await vibeue.wait_for_fab_install(lid, b, timeout_s=900, save=True)
        problems = {k: out[k] for k in ("save_error", "outside_roots", "missing_on_disk", "unsaved") if out[k]}
        assert out["status"] == "completed" and not problems, out
    """
    if not isinstance(listing_id, str):
        raise TypeError("listing_id must be a string, got {}".format(type(listing_id).__name__))
    if not listing_id or any(c.isspace() or ord(c) < 32 for c in listing_id):
        raise ValueError("listing_id must be a non-empty id without spaces: {!r}".format(listing_id))
    _check_baseline(baseline)
    if not isinstance(save, bool):
        raise TypeError("save must be True or False, got {!r}".format(save))
    for name, value in (("timeout_s", timeout_s), ("poll_s", poll_s)):
        if isinstance(value, bool) or not isinstance(value, (int, float)):
            raise TypeError("{} must be a number, got {!r}".format(name, value))
    timeout_s, poll_s = float(timeout_s), float(poll_s)
    if not (math.isfinite(timeout_s) and timeout_s >= 0):
        raise ValueError("timeout_s must be finite and >= 0, got {!r}".format(timeout_s))
    if not (math.isfinite(poll_s) and poll_s > 0):
        raise ValueError("poll_s must be finite and > 0, got {!r}".format(poll_s))
    if isinstance(roots, (str, bytes, dict)):
        raise ValueError("roots must be a list of folders such as ['/Game/Fab'], got {}".format(
            type(roots).__name__))
    clean_roots = [_clean_root(r) for r in roots]
    if not clean_roots:
        raise ValueError("roots is empty")
    if save:
        require_no_pie("wait_for_fab_install(save=True)")

    result = {"status": None, "log_path": None, "dirty_packages": [], "saved_packages": [], "deleted_packages": [],
              "outside_roots": [], "missing_on_disk": [], "unsaved": [], "save_error": "", "save_passes": 0}
    deadline = time.monotonic() + timeout_s
    search = {path: [size, b""] for path, size in baseline["logs"].items()}    # read offset, incomplete last line
    pin, offset, pending, registered = None, 0, b"", False
    while True:
        if pin is None:
            for path, cursor in search.items():
                data, identity = _read_chunk(path, cursor[0])
                buf = cursor[1] + data
                found, used = _fab_find_marker(buf, baseline["marker"])
                at = cursor[0] - len(cursor[1])                  # file offset of buf[0]
                if found:
                    start, end, stamped = found
                    pin = {"path": path, "identity": identity, "marker_at": at + start, "marker_bytes": buf[start:end],
                           "stamped": stamped}
                    offset = at + end
                    break
                cursor[0] += len(data)
                cursor[1] = buf[used:]
        if pin is not None:
            data, problem = _read_pinned(pin, offset)
            if problem:
                unreal.log_warning("wait_for_fab_install: log {} {}".format(pin["path"], problem))
                result["status"] = "log_replaced"
                break
            offset += len(data)
            status, used, registered = _fab_scan(pending + data, listing_id, pin["stamped"], registered)
            pending = (pending + data)[used:]
            if status and time.monotonic() <= deadline:
                result["status"] = status
                break
        remaining = deadline - time.monotonic()
        if remaining <= 0:
            result["status"] = "timeout" if pin is not None else "no_log"
            break
        await asyncio.sleep(min(poll_s, remaining))
    result["log_path"] = pin["path"] if pin else None

    before = {_fold(p) for p in baseline["dirty"]}
    new = sorted(str(p) for p in unreal.PythonTools.get_dirty_packages(True) if _fold(str(p)) not in before)
    result["dirty_packages"] = new
    claimed_saved, claimed_deleted = set(), set()
    if save and result["status"] == "completed" and new:
        infos = {p: _package_save_info(p) for p in new}
        inside = [p for p in new if _in_scope(p, str(getattr(infos[p], "owner_package", "") or ""), clean_roots)]
        result["outside_roots"] = [p for p in new if p not in inside]
        batch = inside
        while batch and result["save_passes"] < _FAB_SAVE_PASSES:
            result["save_passes"] += 1
            try:
                saved = safe_save_packages(batch, roots=clean_roots, before=set(baseline["dirty"]))
            except PackageSaveError as exc:
                saved = exc.result or {}
                result["save_error"] = str(exc)
            claimed_saved |= {_fold(str(p)) for p in saved.get("saved", [])}
            claimed_deleted |= {_fold(str(p)) for p in saved.get("deleted", [])}
            if result["save_error"]:
                break
            # A later save can dirty a package this pass already saved (saving a Nanite static mesh sets the Nanite
            # usage flag on its material instance): save those again. Only packages of `inside` are ever saved.
            batch = [p for p in inside if _fold(p) in claimed_saved and _fab_is_dirty(p)]
    for p in new:
        filename = str(_package_save_info(p).filename or "")
        on_disk = bool(filename) and os.path.isfile(filename)
        dirty = _fab_is_dirty(p)
        if dirty:
            result["unsaved"].append(p)
        if _fold(p) in claimed_deleted and not on_disk and not dirty:
            result["deleted_packages"].append(p)
        elif not on_disk:
            result["missing_on_disk"].append(p)
        elif _fold(p) in claimed_saved and not dirty:
            result["saved_packages"].append(p)
    return result


def _fab_is_dirty(name: str) -> bool:
    package = unreal.find_package(name)
    return package is not None and bool(unreal.EditorLoadingAndSavingUtils.is_package_dirty(package))


# --- Editor-state brackets -------------------------------------------------------------------

@contextlib.contextmanager
def viewport_state():
    """Snapshot the level viewport's camera, FOV and exposure, and put them back on exit.

    ViewportService.set_exposure / set_fov PERSIST into the user's
    Saved/Config/.../EditorPerProjectUserSettings.ini, so a capture script that leaves a fixed
    exposure behind leaves the user a black Lit viewport on every later launch (2026-10-19: a
    script stepped exposure and quit at fixed EV100 12 with FOV 73.8). Wrap every capture that
    changes the camera, FOV or exposure. Restores with ViewportService.restore_viewport_info(info)
    when the plugin has it, else with the engine's EditorAppToolset.SetCameraTransform plus
    ViewportService.set_fov + set_exposure(fixed, ev100), which puts both exposure fields back. Yields the snapshot (a ViewportInfo, or None when
    there is no level viewport, in which case nothing is restored).

    Example:
        with vibeue.viewport_state() as info:
            unreal.ViewportService.set_exposure(True, 11.5)
            vibeue.exec_tool("EditorToolset.EditorAppToolset", "SetCameraTransform",
                             {"translation": {"x": 0, "y": 0, "z": 500},
                              "rotation": {"pitch": -30, "yaw": 0, "roll": 0}})
            # ... capture ...
        # camera, FOV and exposure are back as they were
    """
    info = None
    try:
        info = unreal.ViewportService.get_viewport_info()
        if not get_prop(info, "viewport_type", ""):
            info = None     # no active level viewport: GetViewportInfo returned the defaults
    except Exception:
        info = None
    try:
        yield info
    finally:
        if info is not None:
            _restore_viewport(info)


def _restore_viewport(info) -> None:
    restore = getattr(unreal.ViewportService, "restore_viewport_info", None)
    if restore is not None:
        try:
            restore(info)
            return
        except Exception as exc:
            unreal.log_warning("vibeue.viewport_state: restore_viewport_info failed ({}); "
                               "restoring field by field".format(exc))
    try:
        # ActorService.set_viewport_camera was removed on the 5-9 branch; the engine's
        # EditorAppToolset.SetCameraTransform is AICallable-only, so it goes through exec_tool.
        exec_tool("EditorToolset.EditorAppToolset", "SetCameraTransform", {
            "translation": {"x": info.location.x, "y": info.location.y, "z": info.location.z},
            "rotation": {"pitch": info.rotation.pitch, "yaw": info.rotation.yaw,
                         "roll": info.rotation.roll},
        })
    except Exception as exc:
        unreal.log_warning("vibeue.viewport_state: camera restore failed: {}".format(exc))
    try:
        unreal.ViewportService.set_fov(info.fov)
    except Exception as exc:
        unreal.log_warning("vibeue.viewport_state: FOV restore failed: {}".format(exc))
    try:
        # One call writes both fields. Do NOT substitute set_exposure(False, 1.0) here: that
        # resets the saved FixedEV100 to 1.0 when the user was on Game Settings.
        unreal.ViewportService.set_exposure(bool(info.exposure_fixed), info.exposure_ev100)
    except Exception as exc:
        unreal.log_warning("vibeue.viewport_state: exposure restore failed: {}".format(exc))


def _decode_json_reply(raw) -> dict:
    try:
        value = json.loads(raw) if isinstance(raw, str) else {}
    except ValueError:
        value = {}
    return value if isinstance(value, dict) else {}


class GateSession(object):
    """Editor settings for a gate run, applied by enter() and put back by exit().

    Made by gate_session(); see there. A plain object, not a generator, so a session entered in
    one execute_python call and exited in a later one cannot run its restore early when an
    intermediate reference is garbage-collected. exit() is idempotent.

    enter() is transactional: it reads and validates every setting first, then applies the changes
    one by one. If an apply step raises, every change already made is put back in reverse order and
    the exception propagates; the session stays un-entered, so exit() is then a no-op.

    perf / settings default to unreal.PerformanceService / unreal.EngineSettingsService; tests pass
    fakes with the same methods.
    """

    def __init__(self, clients: Optional[int] = None, net_mode: Optional[str] = None,
                 throttle: bool = False, perf=None, settings=None):
        self.clients = clients
        self.net_mode = net_mode
        self.throttle = bool(throttle)
        self.state = {"throttle_before": None, "pie_before": None, "pie_applied": None,
                      "throttle_applied": None, "notes": []}
        self.entered = False
        self.exited = False
        self._changed_pie = False
        self._changed_throttle = False
        self._perf = perf
        self._settings = settings

    def _services(self):
        perf = self._perf if self._perf is not None else unreal.PerformanceService
        settings = self._settings if self._settings is not None else unreal.EngineSettingsService
        return perf, settings

    def _reset_state(self):
        state = self.state
        for key in ("throttle_before", "pie_before", "pie_applied", "throttle_applied"):
            state[key] = None
        state["notes"] = []
        self._changed_pie = False
        self._changed_throttle = False
        return state

    def _restore_pie(self):
        _, settings = self._services()
        prior = self.state["pie_before"]
        if not settings.set_pie_settings(
                prior["net_mode"], max(1, prior["num_clients"]), prior["run_under_one_process"]):
            unreal.log_warning("vibeue.gate_session: PIE settings restore did not read back")

    def _restore_throttle(self):
        perf, _ = self._services()
        perf.set_background_throttling(self.state["throttle_before"])

    def enter(self) -> dict:
        """Record the current settings and apply the requested ones. Returns self.state."""
        if self.entered:
            return self.state
        perf, settings = self._services()
        state = self._reset_state()

        # Phase 1: read and validate everything. Nothing has changed yet, so a raise here leaves
        # the editor exactly as it was.
        before = _decode_json_reply(perf.get_background_throttling())
        if before.get("success"):
            state["throttle_before"] = bool(before.get("throttling_enabled", True))
        else:
            # Nothing could restore it, so leave it alone.
            state["notes"].append("get_background_throttling failed ({}); throttling left unchanged"
                                  .format(before.get("error", "?")))

        pie = settings.get_pie_settings()
        if get_prop(pie, "success", False):
            state["pie_before"] = {"net_mode": pie.net_mode,
                                   "num_clients": int(pie.num_clients),
                                   "run_under_one_process": bool(pie.run_under_one_process)}
        else:
            state["notes"].append("get_pie_settings failed: {}".format(get_prop(pie, "error_message", "?")))

        pie_target = None
        if self.clients is not None or self.net_mode is not None:
            if state["pie_before"] is None:
                state["notes"].append("PIE settings left unchanged: the current ones could not be read")
            else:
                prior = state["pie_before"]
                mode = self.net_mode if self.net_mode is not None else prior["net_mode"]
                count = int(self.clients) if self.clients is not None else max(1, prior["num_clients"])
                pie_target = (mode, count)

        # Phase 2: apply one change at a time. Each restore is recorded BEFORE its setter runs,
        # because a setter that raises may still have written part of its change; restoring the
        # recorded prior value is harmless when it wrote nothing.
        undo = []
        try:
            if state["throttle_before"] is not None:
                undo.append(self._restore_throttle)
                perf.set_background_throttling(self.throttle)
                self._changed_throttle = True
                state["throttle_applied"] = self.throttle
            if pie_target is not None:
                mode, count = pie_target
                undo.append(self._restore_pie)
                ok = settings.set_pie_settings(mode, count, True)
                self._changed_pie = True
                state["pie_applied"] = {"net_mode": mode, "num_clients": count,
                                        "run_under_one_process": True, "ok": bool(ok)}
        except BaseException:
            for restore in reversed(undo):
                try:
                    restore()
                except Exception as exc:
                    unreal.log_warning("vibeue.gate_session: rollback step failed: {}".format(exc))
            self._changed_pie = False
            self._changed_throttle = False
            state["throttle_applied"] = None
            state["pie_applied"] = None
            state["notes"].append("enter() failed; every applied change was rolled back")
            raise
        self.entered = True
        return state

    def exit(self) -> dict:
        """Put back whatever enter() changed. Safe to call twice. Returns self.state."""
        if self.exited or not self.entered:
            return self.state
        self.exited = True
        state = self.state
        try:
            if self._changed_pie:
                self._restore_pie()
        finally:
            if self._changed_throttle:
                self._restore_throttle()
        return state

    def __enter__(self) -> dict:
        return self.enter()

    def __exit__(self, exc_type, exc, tb) -> bool:
        self.exit()
        return False


def gate_session(*, clients: Optional[int] = None, net_mode: Optional[str] = None,
                 throttle: bool = False) -> GateSession:
    """Set up the editor for a gate run and restore it afterwards.

    On enter: records PerformanceService.get_background_throttling() and
    EngineSettingsService.get_pie_settings(), then calls set_background_throttling(throttle)
    (False = full frame rate while the editor is unfocused; an unfocused editor otherwise drops to
    ~3 FPS and stalls PIE), and, when clients or net_mode is given,
    set_pie_settings(net_mode or current, clients or current, True). A setting whose current value
    could not be read is left unchanged (noted in "notes"), since nothing could restore it. On exit:
    puts back what it changed. set_pie_settings saves to EditorPerProjectUserSettings.ini (it
    survives a restart), so the restore matters. The state dict is {"throttle_before",
    "throttle_applied", "pie_before", "pie_applied", "notes"}.

    Start PIE inside the block, in a later call than the one that entered it if you need the new
    net mode to apply (StartPIE is async). A `with` block must stay inside ONE execute_python
    call; for a gate spanning calls, keep the session in a script global and call enter()/exit():

        gs = vibeue.gate_session(clients=3, net_mode="ListenServer")
        state = gs.enter()                   # call 1
        # ... calls 2..N run the gate ...
        gs.exit()                            # last call: restore (idempotent)

    Example (one call):
        with vibeue.gate_session(clients=2, net_mode="ListenServer") as s:
            print(s["pie_before"], s["pie_applied"])
    """
    return GateSession(clients=clients, net_mode=net_mode, throttle=throttle)


# --- PIE session and game capture (issue #679) -----------------------------------------------
#
# Every PIE check in the 2026-11 jam re-implemented the same setup: throttling off, the floating
# window size written to BOTH the LevelEditorSubsystem play settings and the LevelEditorPlaySettings
# CDO (with only one set, the window comes back at the size it was last closed at), StartPIE, a
# wait for the local player controller, DisableAllScreenMessages, and base64-to-PNG saving of a
# CaptureGameViewport result. pie_session() and capture_game() are that code, written once.
# Both are coroutines: use them from an execute_python script with top-level await.

_EDITOR_APP = "EditorToolset.EditorAppToolset"
_SCENE_CAPTURE = "SceneCaptureToolset.SceneCaptureToolset"
_WINDOW_FIELDS = ("new_window_width", "new_window_height", "new_window_position")


def game_world():
    """The PIE (or Simulate) world from UnrealEditorSubsystem.get_game_world(), or None."""
    try:
        return unreal.get_editor_subsystem(unreal.UnrealEditorSubsystem).get_game_world()
    except Exception:
        return None


def _play_settings_objects() -> list:
    """The subsystem's play settings object and the LevelEditorPlaySettings CDO (different objects)."""
    objects = []
    try:
        objects.append(unreal.get_editor_subsystem(unreal.LevelEditorSubsystem).get_play_settings())
    except Exception:
        pass
    try:
        cdo = unreal.LevelEditorPlaySettings.get_default_object()
        if not any(cdo == o for o in objects):
            objects.append(cdo)
    except Exception:
        pass
    return [o for o in objects if o is not None]


def _pie_running() -> bool:
    try:
        return bool(exec_tool(_EDITOR_APP, "IsPIERunning"))
    except Exception:
        return game_world() is not None


# StartPIE gives up after its own 30 s. When its play session exists by then, its error says so and asks not to call
# StartPIE again (GetStartupTimeoutError, EditorAppToolset.cpp, UE 5.9: phases Starting and WarmingUp).
_PIE_STILL_COMING_UP = ("PIE is still starting:", "PIE started, but the wait ran out")
# StopPIE's error when no play session is left (EditorAppToolset.cpp, UE 5.9).
_PIE_NOT_RUNNING = "A play session is not currently running"


def _pie_outlived_start(error) -> bool:
    """Whether StartPIE's error is one of the engine's two that say its play session exists and keeps loading."""
    return any(text in str(error) for text in _PIE_STILL_COMING_UP)


# A measured game viewport smaller than the window asked for by more than this (pixels) is reported.
_VIEWPORT_SLACK_PX = 8
# Room around a floating PIE window for its frame and title bar (about 6 x 40 px in UE 5.9), with spare.
_WINDOW_FRAME_PX = 64


def _game_viewport_size(world):
    """(width, height) of world's game viewport in pixels, or None when unknown. The engine answers 1x1 for
    a world without a game viewport (a dedicated server), so 1 or less counts as unknown. One place for
    the read, so a test can stand in a fake."""
    try:
        size = unreal.WidgetLayoutLibrary.get_viewport_size(world)
        width, height = int(round(size.x)), int(round(size.y))
    except Exception:
        return None
    return (width, height) if width > 1 and height > 1 else None


def _viewport_short(asked, got) -> bool:
    """Whether the measured viewport got is smaller than the window asked for, beyond a few pixels."""
    return got[0] < asked[0] - _VIEWPORT_SLACK_PX or got[1] < asked[1] - _VIEWPORT_SLACK_PX


def _viewport_meets(got, minimum) -> bool:
    """Whether got is at least minimum in both dimensions (0 in minimum: any size)."""
    return got[0] >= minimum[0] and got[1] >= minimum[1]


def _min_viewport(value):
    """min_viewport as a (width, height) tuple of non-negative ints, or None; ValueError otherwise."""
    if value is None:
        return None
    try:
        width, height = value
        if isinstance(width, bool) or isinstance(height, bool) or int(width) != width or int(height) != height:
            raise ValueError
        width, height = int(width), int(height)
    except (TypeError, ValueError, OverflowError):
        raise ValueError("vibeue.pie_session: min_viewport must be (width, height) in whole pixels, got {!r}".format(
            value)) from None
    if width < 0 or height < 0:
        raise ValueError("vibeue.pie_session: min_viewport must not be negative, got {!r}".format(value))
    return (width, height)


def _rendering_offscreen() -> bool:
    """Whether this editor runs with -RenderOffscreen (Slate's null application, no real display)."""
    try:
        line = unreal.SystemLibrary.get_command_line() or ""
    except Exception:
        return False
    return re.search(r"(^|\s)-renderoffscreen(\s|$)", line, re.IGNORECASE) is not None


def _parse_setres(text):
    """(width, height) from an r.SetRes value of the form WIDTHxHEIGHT plus mode letters ("1280x720wf",
    "3840X2160w"), or None for anything else (such a value is left alone, never written back)."""
    match = re.fullmatch(r"(\d+)x(\d+)[a-z]*", (text or "").strip(), re.IGNORECASE)
    return (int(match.group(1)), int(match.group(2))) if match else None


def _fit_offscreen_display(width: int, height: int):
    """With -RenderOffscreen, make the editor's virtual display hold the PIE window about to open.

    There, the display Slate places windows on is r.SetRes in size (NullApplication.cpp) and a new PIE
    window larger than it is clamped to it (SWindow SaneWindowPlacement). A newly started editor holds the
    ini's 1280x720, so a larger first PIE window came out 1280x720 (a 1274x682 viewport); the engine then
    sets r.SetRes to each window's size from the play settings, so a later, larger window was clamped again.
    r.SetRes is only raised (never lowered), to the window plus its frame, at the priority the ini value
    has (SystemSettingsIni), as the engine's own write keeps it. Returns (value before, value written,
    note): nothing written when the display is already large enough or the editor renders on screen."""
    if not _rendering_offscreen() or width <= 0 or height <= 0:
        return None, None, None
    need = (int(width) + _WINDOW_FRAME_PX, int(height) + _WINDOW_FRAME_PX)
    before = unreal.SystemLibrary.get_console_variable_string_value("r.SetRes")
    have = _parse_setres(before)
    if have is None:
        return None, None, ("r.SetRes is {!r}, not WIDTHxHEIGHT: left alone, so with -RenderOffscreen the PIE "
                            "window may be clamped to it".format(before))
    if have[0] >= need[0] and have[1] >= need[1]:
        return None, None, None
    need = (max(need[0], have[0]), max(need[1], have[1]))
    want = "{}x{}w".format(need[0], need[1])
    unreal.SystemLibrary.execute_console_command(None, "SetCVar r.SetRes {} -setby=SystemSettingsIni".format(want))
    now = unreal.SystemLibrary.get_console_variable_string_value("r.SetRes")
    if now.lower() == want:
        return before.strip(), want, None
    return None, None, ("r.SetRes stays {} (set at a higher priority than the ini): with -RenderOffscreen the PIE "
                        "window is clamped to that size".format(now))


async def _await_until(predicate, timeout_s: float, step_s: float = 0.1):
    """Poll predicate() with await asyncio.sleep(step_s) until it is truthy or the wall-clock deadline
    passes; returns the truthy value or None. A value predicate() returns after the deadline is not
    taken, and no sleep runs past it. The editor ticks during each await."""
    deadline = time.monotonic() + max(0.0, float(timeout_s))
    while True:
        value = predicate()
        remaining = deadline - time.monotonic()
        if remaining < 0:
            return None
        if value:
            return value
        await asyncio.sleep(min(step_s, remaining))


class PieSession(object):
    """A PIE run with its editor settings, made by pie_session(); see there.

    start() / stop() are the coroutines `async with` runs. stop() is idempotent and puts back
    everything start() changed, also after a start() that failed half-way.
    """

    def __init__(self, width: int = 1280, height: int = 720, hide_screen_messages: bool = True, *,
                 position=(0, 0), play_mode: str = "PlayMode_InEditorFloating",
                 warmup_s: float = 2.0, timeout_s: float = 30.0, clients: Optional[int] = None,
                 net_mode: Optional[str] = None, stop_on_exit: bool = True,
                 game_mode: Optional[str] = None, min_viewport=None):
        self.min_viewport = _min_viewport(min_viewport)
        self.width = int(width)
        self.height = int(height)
        self.hide_screen_messages = bool(hide_screen_messages)
        self.position = position
        self.play_mode = play_mode
        self.warmup_s = float(warmup_s)
        self.timeout_s = float(timeout_s)
        self.stop_on_exit = bool(stop_on_exit)
        self.game_mode = game_mode or None
        self.state = {"world": None, "player_controller": None, "started_pie": False,
                      "window": (self.width, self.height), "viewport": None, "gate": None, "game_mode": None,
                      "notes": []}
        self._gate = GateSession(clients=clients, net_mode=net_mode, throttle=False)
        self._window_before = []      # [(settings object, {field: value}), ...]
        self._hid_messages = False
        self._setres_before = None    # r.SetRes before _fit_offscreen_display raised it, and the value written
        self._setres_written = None
        self._requested_pie = False   # StartPIE was sent (it may have raised after PIE came up)
        self._pie_confirmed = False   # StartPIE's error said its session exists (it may have no world yet)
        self._started = False
        self._stopped = False
        self._pie_done = False        # stop() finished its StopPIE step (a failed one is retried)
        self._force_pending = False   # a failed start asked for StopPIE: kept until a StopPIE step succeeds

    def _apply_window(self):
        position = self.position
        if position is not None and not isinstance(position, unreal.IntPoint):
            position = unreal.IntPoint(int(position[0]), int(position[1]))
        for settings in _play_settings_objects():
            before = {}
            for field in _WINDOW_FIELDS:
                try:
                    value = settings.get_editor_property(field)
                except Exception:
                    continue
                if isinstance(value, unreal.IntPoint):
                    # A copy: restoring the read-back wrapper itself did not put the position back.
                    value = unreal.IntPoint(value.x, value.y)
                before[field] = value
            self._window_before.append((settings, before))
            settings.set_editor_property("new_window_width", self.width)
            settings.set_editor_property("new_window_height", self.height)
            if position is not None:
                settings.set_editor_property("new_window_position", position)
        if self._floating():
            self._setres_before, self._setres_written, note = _fit_offscreen_display(self.width, self.height)
            if note:
                self.state["notes"].append(note)

    def _restore_offscreen_display(self):
        """Put r.SetRes back while it still holds the value written here: no PIE window opened (one that opens
        sets r.SetRes to its window size from the play settings, which never equals the window plus its frame)."""
        written, self._setres_written = self._setres_written, None
        if written is None:
            return
        try:
            if unreal.SystemLibrary.get_console_variable_string_value("r.SetRes").lower() == written:
                unreal.SystemLibrary.execute_console_command(
                    None, "SetCVar r.SetRes {} -setby=SystemSettingsIni".format(self._setres_before))
        except Exception as exc:
            unreal.log_warning("vibeue.pie_session: could not restore r.SetRes: {}".format(exc))

    def _floating(self) -> bool:
        """Whether this session opens new PIE windows (the ones sized from the play settings)."""
        return bool(self.game_mode) or self.play_mode == "PlayMode_InEditorFloating"

    async def _measure_viewport(self, world):
        """Record the game viewport's size; note a smaller one than asked for; enforce min_viewport."""
        server = False
        try:
            server = bool(unreal.SystemLibrary.is_dedicated_server(world))
        except Exception:
            pass

        def _read():
            if not server:
                return _game_viewport_size(world)
            # A dedicated server has no viewport: the first client world that has one (any mount, not only /Game).
            try:
                others = list(unreal.EditorLevelLibrary.get_pie_worlds(False))
            except Exception:
                return None
            for other in others:
                if other is None:
                    continue
                size = _game_viewport_size(other)
                if size is not None:
                    return size
            return None

        size = await _await_until(_read, 5.0)
        self.state["viewport"] = size
        if size is None:
            self.state["notes"].append("the game viewport size could not be read")
        else:
            if server:
                self.state["notes"].append("viewport {}x{} is a client's (a dedicated server has none); not "
                                           "compared with the window asked for".format(size[0], size[1]))
            elif self._floating() and _viewport_short((self.width, self.height), size):
                self.state["notes"].append(
                    "the game viewport is {}x{}, smaller than the {}x{} window asked for (a window larger than "
                    "the screen?): shots keep their size, but detail that follows the screen size, such as "
                    "texture streaming, follows the viewport".format(size[0], size[1], self.width, self.height))
        if self.min_viewport is not None:
            if size is None:
                raise RuntimeError("vibeue.pie_session: min_viewport={}x{} is set and the game viewport size could "
                                   "not be read".format(*self.min_viewport))
            if not _viewport_meets(size, self.min_viewport):
                raise RuntimeError("vibeue.pie_session: the game viewport is {}x{}, smaller than min_viewport="
                                   "{}x{}".format(size[0], size[1], *self.min_viewport))

    def _restore_window(self):
        for settings, before in reversed(self._window_before):
            for field, value in before.items():
                try:
                    settings.set_editor_property(field, value)
                except Exception as exc:
                    unreal.log_warning("vibeue.pie_session: could not restore {}: {}".format(field, exc))
        self._window_before = []

    async def start(self) -> dict:
        """Throttling off, window size, StartPIE, wait for player 0's controller, screen messages off."""
        if self._started:
            return self.state
        if _pie_running():
            raise RuntimeError("vibeue.pie_session: a PIE session is already running; stop it first "
                               "(EditorToolset.EditorAppToolset.StopPIE)")
        self._started = True
        try:
            self.state["gate"] = self._gate.enter()
            self._apply_window()
            self._requested_pie = True
            if self.game_mode:
                # The editor's own GameModeOverride (in-process PIE, new windows); raises on a bad class.
                self.state["game_mode"] = unreal.EngineSettingsService.start_pie_with_game_mode(self.game_mode)
            else:
                try:
                    await exec_tool_await(_EDITOR_APP, "StartPIE", {
                        "options": {"playMode": self.play_mode, "warmupSeconds": self.warmup_s}})
                except RuntimeError as exc:
                    if not _pie_outlived_start(exc):
                        # Not this call's session (e.g. "A play session is already running." for one that began
                        # after the check above): stop() leaves whatever runs alone.
                        self._requested_pie = False
                        raise
                    # The session exists: keep it and never call StartPIE again; the wait below covers the rest.
                    self._pie_confirmed = True
                    self.state["notes"].append("StartPIE stopped waiting while PIE was still coming up; waited for "
                                               "player 0 instead ({})".format(exc))
            self.state["started_pie"] = True

            def _player():
                world = game_world()
                if world is None:
                    return None
                return unreal.GameplayStatics.get_player_controller(world, 0)

            pc = await _await_until(_player, self.timeout_s)
            if pc is None:
                raise TimeoutError("vibeue.pie_session: no player controller after {:.0f} s".format(
                    self.timeout_s))
            world = game_world()
            await self._measure_viewport(world)
            if self.hide_screen_messages:
                unreal.SystemLibrary.execute_console_command(world, "DisableAllScreenMessages")
                self._hid_messages = True
            # Enter awaited since player 0 was found: hand out only a session that is still up.
            world, pc = game_world(), _player()
            if world is None or pc is None or not _pie_running():
                raise RuntimeError("vibeue.pie_session: PIE ended while the session was starting")
            self.state["world"] = world
            self.state["player_controller"] = pc
            return self.state
        except BaseException:
            await self.stop(force=True)
            raise

    async def stop(self, force: bool = False) -> dict:
        """StopPIE (if this session started it), then put back messages, window size and settings."""
        if not self._started or (self._stopped and self._pie_done):
            return self.state
        first = not self._stopped
        self._stopped = True
        # Drop PIE object references first: one kept past StopPIE asserts on PIE teardown.
        self.state["world"] = None
        self.state["player_controller"] = None
        if first:
            try:
                if self._hid_messages:
                    unreal.SystemLibrary.execute_console_command(None, "EnableAllScreenMessages")
                    self._hid_messages = False
            except Exception as exc:
                unreal.log_warning("vibeue.pie_session: could not re-enable screen messages: {}".format(exc))
        # A forced stop (a failed start) stays required until its StopPIE step succeeds, so a later plain stop()
        # retries it even with stop_on_exit=False.
        self._force_pending = self._force_pending or bool(force)
        try:
            await self._stop_pie(self._force_pending)
            self._pie_done = True
            self._force_pending = False
        finally:
            if first:
                self._restore_window()
                self._restore_offscreen_display()
                self._gate.exit()
        return self.state

    async def _stop_pie(self, force: bool):
        """StopPIE for this session's PIE. PIE was not running when start() began, so one that runs now is
        this session's when StartPIE returned or was cut short; not after a StartPIE error other than the two
        that name its session. A failed start stops it even with stop_on_exit=False."""
        if not ((self.state["started_pie"] or self._requested_pie) and (self.stop_on_exit or force)):
            return
        if self._pie_confirmed:
            # StartPIE's error said the session exists, but it may have no world yet and IsPIERunning can be
            # refused while it loads: StopPIE directly (it waits for the world itself).
            try:
                await exec_tool_await(_EDITOR_APP, "StopPIE")
            except RuntimeError as exc:
                if _PIE_NOT_RUNNING not in str(exc):
                    raise
                self.state["notes"].append("StopPIE found no play session left to stop")
                return
        elif _pie_running():
            await exec_tool_await(_EDITOR_APP, "StopPIE")
        else:
            return
        if await _await_until(lambda: game_world() is None, 10.0) is None:
            self.state["notes"].append("the PIE world was still alive 10 s after StopPIE")

    async def __aenter__(self) -> dict:
        return await self.start()

    async def __aexit__(self, exc_type, exc, tb) -> bool:
        await self.stop()
        return False


def pie_session(width: int = 1280, height: int = 720, hide_screen_messages: bool = True, *,
                position=(0, 0), play_mode: str = "PlayMode_InEditorFloating", warmup_s: float = 2.0,
                timeout_s: float = 30.0, clients: Optional[int] = None,
                net_mode: Optional[str] = None, stop_on_exit: bool = True,
                game_mode: Optional[str] = None, min_viewport=None) -> PieSession:
    """Start a PIE session set up for an agent, and put the editor back afterwards.

    An async context manager, for an execute_python script with top-level await:

        import unreal, vibeue
        async with vibeue.pie_session(1280, 720) as s:
            pc = s["player_controller"]
            # ... drive the game: await call_tool(...), await asyncio.sleep(...) ...
            shot = await vibeue.capture_game("C:/Proj/Saved/Shots/menu.png")
        shot

    On enter, in order: background throttling off (gate_session; with clients / net_mode it also
    sets the PIE net mode); new_window_width / new_window_height / new_window_position written to
    BOTH the LevelEditorSubsystem play settings and the LevelEditorPlaySettings CDO; StartPIE with
    play_mode (floating window by default, so the size applies) and warmup_s; a wait, with awaits
    (never time.sleep), for player 0's controller up to timeout_s (TimeoutError after); then
    DisableAllScreenMessages when hide_screen_messages. Yields a dict {"world", "player_controller",
    "started_pie", "window", "viewport", "gate", "notes"}: "window" is the size asked for, "viewport" the
    game viewport's measured (width, height) (None if unreadable).

    The viewport is about the window's size; it can be smaller where the window does not fit the screen,
    and then it is named in "notes". With -RenderOffscreen (as in scripts/run_isolated_editor.py) the
    screen is virtual and r.SetRes in size, and the engine clamps a new PIE window that exceeds it: a
    newly started editor's first 2560x1440 window came out 1280x720 (a 1274x682 viewport). There, for a
    floating window, r.SetRes is raised first to hold the window and its frame (never lowered; put back
    if no PIE window opened; otherwise left as the engine leaves it, at the last window's size).
    min_viewport=(width, height) (0: any) makes a smaller or unreadable viewport raise RuntimeError, after
    the session is undone; use it when the shots are judged for detail. With a dedicated server the
    viewport is the first client's that has one, and is not compared with the window (untested).

    On exit, on every path (exceptions included): EnableAllScreenMessages, StopPIE and a wait until
    the PIE world is gone (skipped with stop_on_exit=False), the window settings and the throttling /
    net-mode settings put back. Raises RuntimeError at once if PIE is already running. A failure
    half-way through enter undoes what was done, and stops this call's PIE even with
    stop_on_exit=False; if that StopPIE fails, the next stop() sends it again.

    StartPIE waits at most 30 s, warmup included. When that wait runs out after its play session
    exists, its error says so ("PIE is still starting: ..." or "PIE started, but the wait ran out
    ..."): the session is kept, StartPIE is not called again, a note says so, and the wait for
    player 0 runs as above; a later failure, timeout or cancellation of enter still sends StopPIE,
    also before the PIE world exists. Any other StartPIE error raises and leaves a running PIE
    alone, since it may not be this call's ("A play session is already running."). Before enter
    returns, PIE, its world and player 0 are checked once more. Tested live for the "PIE started"
    error (after about 30 s); the "still starting" one is tested offline only.

    When PIE ends, the engine itself writes the floating window's last size and position to the
    LevelEditorPlaySettings CDO and saves EditorPerProjectUserSettings.ini (PlayLevel.cpp). The
    in-memory settings are put back after that, so the next PIE opens at the old size, but the ini
    file keeps this session's size until the editor next saves its play settings.

    game_mode runs the level under another game mode (an alias such as "Coop", or a Blueprint / class
    path): StartPIE is replaced by EngineSettingsService.start_pie_with_game_mode, the editor's own
    FRequestPlaySessionParams::GameModeOverride, in-process, in new windows (play_mode and warmup_s
    do not apply). The resolved class path is in the yielded dict's "game_mode". With clients=2,
    net_mode="ListenServer" this runs a map whose own mode is single-player as a co-op session.

    The whole block runs inside one execute_python call, so keep it short (a client times out after
    roughly a minute while the script keeps running). The yielded world and controller are dropped
    on exit; do not keep PIE objects in a module past the block.
    """
    return PieSession(width, height, hide_screen_messages, position=position, play_mode=play_mode,
                      warmup_s=warmup_s, timeout_s=timeout_s, clients=clients, net_mode=net_mode,
                      stop_on_exit=stop_on_exit, game_mode=game_mode, min_viewport=min_viewport)


async def capture_game(path: str, max_res: Optional[int] = None, world=None, *, overwrite: bool = True) -> str:
    """Capture the running game viewport, UMG included, to a PNG file and return its path.

    Calls SceneCaptureToolset.SceneCaptureToolset.CaptureGameViewport (as Slate draws it: scene plus
    every widget over the viewport) and writes the decoded image to `path` (folders are created).
    world defaults to game_world(); pass one of pie_worlds()["clients"] for a client window.
    max_res caps the longest edge; None uses the viewport's own longest edge (a 1:1 shot; the tool's
    default would be 1024), capped by the toolset's configured maximum. Raises RuntimeError when
    there is no game world or the capture comes back empty, not base64, or not a complete PNG; a file already at
    `path` is then as it was (the image is written to a private folder beside it and moved onto it only once it is
    complete; its size is not checked: the tool chooses it). A `path` that names a folder (it ends in a separator,
    or a folder is there) is refused with IsADirectoryError, and overwrite=False refuses with FileExistsError when
    `path` exists, both before capturing. The file goes where `path` pointed when the call started, even if the
    working folder changes meanwhile; `path` is returned as given. Return the path, not the image, from your script,
    then open the PNG with your file-reading tool.

        path = await vibeue.capture_game("C:/Proj/Saved/Shots/hud.png")
    """
    stage = _ImageStage([path], overwrite, "vibeue.capture_game")    # refuses a folder; overwrite=False: a file
    target = stage.targets[0]       # absolute now: the working folder may change while the capture is awaited
    if world is None:
        world = game_world()
    if world is None:
        raise RuntimeError("vibeue.capture_game: no PIE or Game world; start PIE first")
    if max_res is None:
        try:
            size = unreal.WidgetLayoutLibrary.get_viewport_size(world)
            max_res = int(round(max(size.x, size.y)))
        except Exception:
            max_res = 0
        if max_res <= 0:
            max_res = 1024
    result = await exec_tool_await(_SCENE_CAPTURE, "CaptureGameViewport",
                                   {"world": world.get_path_name(), "maxResolution": int(max_res)})
    image = result.get("image") if isinstance(result, dict) else None
    data = image.get("data") if isinstance(image, dict) else image
    if not data:
        warnings = result.get("warnings") if isinstance(result, dict) else result
        raise RuntimeError("vibeue.capture_game: the capture came back empty ({})".format(warnings))
    image = _decode_base64(data, "vibeue.capture_game", RuntimeError)
    with stage:
        with open(stage.slot(target), "xb") as handle:
            handle.write(image)
        stage.freeze(target)
        stage.publish()
    return path


# --- Camera poses, fixed-size captures and contact sheets (issue #698) -----------------------
#
# A week of agent work on one landscape level made 690 calls to a private capture harness and none
# to capture_game(): an agent needs to look from named places, at a fixed size, without the HUD,
# several views per call. capture_poses() is that harness.
#
# Why each part is the way it is (read in the 5.9 engine source, then run):
# - The size. CaptureGameViewport only scales the viewport DOWN. The engine's HighResShot
#   (FViewport::HighResScreenshot, UnrealClient.cpp) draws the game viewport client into a dummy
#   viewport of the requested size after r.HighResScreenshotDelay run-up frames (temporal AA and
#   exposure settle), so "HighResShot 1920x1080 filename=..." gives a 1920x1080 PNG from a 1280x720
#   window. It draws the scene and the AHUD canvas, never Slate, so UMG is never in the image.
# - The camera. A CameraActor spawned with PIEActorService (Python cannot spawn into a PIE world
#   otherwise) and made the player's view target, so the shot is the GAME's render: its view state,
#   exposure history, post-process volumes and a sky driven at run time. Off-screen captures of the
#   editor world have none of that (they came back black in levels with a run-time sky).
# - The buffers. Epic's SceneCaptureToolset.Capture renders GBuffer and buffer-visualization modes
#   ("BaseColor", "WorldNormal", "Roughness", ...) off screen at any width x height from the same
#   world and camera, so those go through it: no show flag or cvar of the game view is touched.

class PoseCaptureError(RuntimeError):
    """capture_poses() could not run (no PIE, no player controller, a capture that never arrived)."""


def _vector(value):
    if isinstance(value, unreal.Vector):
        return unreal.Vector(value.x, value.y, value.z)
    x, y, z = value
    return unreal.Vector(float(x), float(y), float(z))


def _parse_pose(name, pose) -> dict:
    """(location, yaw, pitch[, fov]) or {"location", "yaw", "pitch", "roll", "fov"} -> a dict."""
    if isinstance(pose, dict):
        location = pose.get("location")
        yaw, pitch = pose.get("yaw", 0.0), pose.get("pitch", 0.0)
        roll, fov = pose.get("roll", 0.0), pose.get("fov")
    else:
        pose = tuple(pose)
        if len(pose) not in (3, 4):
            raise ValueError("pose {!r}: expected (location, yaw, pitch) or (location, yaw, pitch, fov), "
                             "got {!r}".format(name, pose))
        location, yaw, pitch = pose[0], pose[1], pose[2]
        roll, fov = 0.0, (pose[3] if len(pose) == 4 else None)
    if location is None:
        raise ValueError("pose {!r} has no location".format(name))
    return {"location": _vector(location), "yaw": float(yaw), "pitch": float(pitch),
            "roll": float(roll), "fov": None if fov is None else float(fov)}


def _safe_file_stem(name) -> str:
    stem = "".join(ch if ch.isalnum() or ch in "-_." else "_" for ch in str(name)).strip("._")
    return stem or "pose"


def _png_size(path):
    """(width, height) from a PNG's IHDR, or None when the file is not a complete PNG."""
    try:
        with open(path, "rb") as handle:
            head = handle.read(24)
            if len(head) < 24 or head[:8] != b"\x89PNG\r\n\x1a\n" or head[12:16] != b"IHDR":
                return None
            handle.seek(-12, os.SEEK_END)
            if handle.read(12)[4:8] != b"IEND":
                return None     # still being written
        return int.from_bytes(head[16:20], "big"), int.from_bytes(head[20:24], "big")
    except OSError:
        return None


def _png_trim(path) -> int:
    """Cut anything after a PNG's IEND chunk; returns the bytes removed.

    UE 5.9's FImageUtils::ExportRenderTarget2DAsPNG (ImageUtils.cpp) writes the compressed buffer's
    GetAllocatedSize(), not its Num(), so export_render_target leaves up to half a megabyte of
    uninitialised memory after IEND. Readers stop at IEND, but a file that does not end with it
    looks unfinished. The chunks are walked from the start, so bytes in the junk that happen to
    spell IEND cannot fool it.
    """
    with open(path, "rb") as handle:
        data = handle.read()
    if data[:8] != b"\x89PNG\r\n\x1a\n":
        return 0
    pos = 8
    while pos + 12 <= len(data):
        length = int.from_bytes(data[pos:pos + 4], "big")
        kind = data[pos + 4:pos + 8]
        pos += 12 + length
        if kind == b"IEND":
            if pos < len(data):
                with open(path, "wb") as handle:
                    handle.write(data[:pos])
                return len(data) - pos
            return 0
    return 0


# --- Replacing an image only with a complete new one ------------------------------------------------------------
#
# The capture helpers used to delete or truncate the file at the target before the new image existed (os.remove
# before HighResShot and export_render_target, open(path, "wb") before decoding), so a capture that then failed lost
# the image that was there; ExportRenderTarget (KismetRenderingLibrary.cpp) even creates the file before it encodes
# and leaves it empty when encoding fails. Now every call writes its images in a private folder of its own beside
# its targets (_ImageStage) and moves each finished, checked image onto its target only at the very end.

_STAGE_PREFIX = ".vibeue-stage-"
_SLOT_EXT = ".vibeue-tmp"   # no importer handles it: the auto-reimport of a /Game folder leaves the images alone
_LATE_TEMP_S = 60.0     # how long a stage folder is kept for a HighResShot that had not arrived when its call ended
_LATE_QUIET_S = 2.0     # ... and, once that shot has arrived, how long with nothing new before the folder goes
_LATE_WATCHES = set()   # handles of the watches still running


_PNG_CHANNELS = {0: 1, 2: 3, 4: 2, 6: 4}    # PNG colour type -> channels: grey, RGB, grey + alpha, RGBA
_PNG_CRITICAL = (b"IHDR", b"PLTE", b"IDAT", b"IEND")
_PNG_LENGTHS = {b"IHDR": 13, b"IEND": 0, b"pHYs": 9, b"gAMA": 4, b"sRGB": 1, b"cHRM": 32, b"tIME": 7}
_INFLATE_STEP = 1 << 20


def _png_complete(path):
    """(width, height) when path holds one complete PNG image, else None. Checked from the file's own bytes: the
    signature; exactly one IHDR, first, with a width and height above 0, a colour type and bit depth PNG allows for
    grey, RGB, grey + alpha or RGBA (the engine's PNG writer produces grey or RGBA, 8 or 16 bits:
    PngImageWrapper.cpp; palette images are refused), and no interlacing; every chunk inside the file with a
    matching CRC, a chunk type of four ASCII letters, the length the PNG specification fixes for IHDR, IEND, pHYs,
    gAMA, sRGB, cHRM and tIME (PLTE: 1-256 entries of 3 bytes), and no critical chunk (first letter upper case)
    other than IHDR, PLTE, IDAT and IEND; the IDAT
    chunks one after another; an empty IEND last, at the very end; and the IDAT data one zlib stream that ends, with
    nothing after it, and inflates to exactly height * (1 + bytes per row), every row starting with a filter type
    0-4. Inflating works in 1 MB steps and stops as soon as it passes that size, so memory stays bounded and a
    stream that inflates far beyond it costs no more than one step past it."""
    try:
        with open(path, "rb") as handle:
            data = handle.read()
    except OSError:
        return None
    if data[:8] != b"\x89PNG\r\n\x1a\n":
        return None
    pos, kinds, idat, idat_ended = 8, [], [], False
    while pos + 12 <= len(data) and (not kinds or kinds[-1] != b"IEND"):
        length = int.from_bytes(data[pos:pos + 4], "big")
        end = pos + 12 + length
        kind = data[pos + 4:pos + 8]
        if end > len(data) or zlib.crc32(data[pos + 4:end - 4]) != int.from_bytes(data[end - 4:end], "big"):
            return None
        if (kind == b"IHDR") != (not kinds) or not kind.isalpha():      # one IHDR, the first chunk; ASCII letters
            return None
        if not kind[0] & 0x20 and kind not in _PNG_CRITICAL or _PNG_LENGTHS.get(kind, length) != length:
            return None
        if kind == b"PLTE" and (not length or length % 3 or length > 768):
            return None
        if kind == b"IDAT":
            if idat_ended:          # IDAT chunks must follow one another
                return None
            idat.append(data[pos + 8:end - 4])
        elif idat:
            idat_ended = True
        kinds.append(kind)
        pos = end
    if pos != len(data) or not kinds or kinds[-1] != b"IEND" or not idat:
        return None
    width, height, depth, colour, compression, filtering, interlace = struct.unpack(">IIBBBBB", data[16:29])
    channels = _PNG_CHANNELS.get(colour)
    if (width < 1 or height < 1 or channels is None or depth not in ((1, 2, 4, 8, 16) if colour == 0 else (8, 16))
            or compression or filtering or interlace):
        return None
    stride = 1 + (width * channels * depth + 7) // 8
    expected, got = stride * height, 0
    inflater, rest = zlib.decompressobj(), b"".join(idat)
    while True:
        try:
            out = inflater.decompress(rest, _INFLATE_STEP)
        except zlib.error:
            return None
        filters = out[(-got) % stride::stride]      # the first byte of every row that starts in this piece
        if filters and max(filters) > 4:
            return None
        got += len(out)
        rest = inflater.unconsumed_tail
        if got > expected:
            return None
        if not rest and (inflater.eof or len(out) < _INFLATE_STEP):
            break
    if not inflater.eof or inflater.unused_data or got != expected:
        return None
    return width, height


def _decode_base64(data, who, error):
    """The bytes of a tool's base64 image text; `error` (saying "base64") when it is not strict base64."""
    try:
        return base64.b64decode(data, validate=True)
    except (ValueError, TypeError) as exc:      # binascii.Error is a ValueError
        raise error("{}: the image data is not valid base64 ({}); nothing was written".format(who, exc)) from exc


def _check_target(path, who) -> None:
    """ValueError for an empty path; IsADirectoryError when path names a folder: it ends in a path separator, or a
    folder is there."""
    text = os.fspath(path)
    if not text:
        raise ValueError("{}: the path is empty; nothing was captured or written".format(who))
    if text.endswith(tuple(sep for sep in (os.sep, os.altsep) if sep)) or os.path.isdir(text):
        raise IsADirectoryError("{}: {} names a folder, not an image file; nothing was captured or written".format(
            who, path))


def _absent(path) -> bool:
    """True only when nothing is at path (os.lstat raises FileNotFoundError, or a folder on the way is a file).
    Any other error (access denied) is raised: a state that cannot be read counts as present."""
    try:
        os.lstat(path)
    except (FileNotFoundError, NotADirectoryError):
        return True
    return False


def _stage_identity(path):
    """(device, file id, creation time) of the plain folder at path; None when path is missing or is not a plain
    folder (a file, a link, a junction). A folder moved there later has another identity."""
    try:
        info = os.lstat(path)
    except OSError:
        return None
    if not stat.S_ISDIR(info.st_mode) or getattr(info, "st_file_attributes", 0) & stat.FILE_ATTRIBUTE_REPARSE_POINT:
        return None
    return info.st_dev, info.st_ino, getattr(info, "st_birthtime", None)


class _StageLost(OSError):
    """A stage folder is gone, was replaced, or became a link or junction (or its identity cannot be read)."""


def _require_stage(path, identity) -> None:
    """_StageLost unless path is still the folder whose identity was recorded (an unreadable identity never is)."""
    if identity is None or _stage_identity(path) != identity:
        raise _StageLost("{} is gone or is no longer the folder this call made".format(path))


def _make_stage(folder):
    """(path, identity) of a new folder .vibeue-stage-<random> in folder (made when missing). os.mkdir fails on a
    name that exists, so the folder is this call's alone. Not tempfile.mkdtemp: its mode 0o700 becomes, on Windows
    with Python 3.13+, an access list that every image published from the folder would keep instead of the
    permissions the target folder passes on."""
    os.makedirs(folder, exist_ok=True)
    for _attempt in range(100):
        path = os.path.join(folder, _STAGE_PREFIX + os.urandom(6).hex())
        try:
            os.mkdir(path)
        except FileExistsError:
            continue
        identity = _stage_identity(path)
        if identity is None:        # without it no later clean-up or move could be proved to be ours
            try:
                os.rmdir(path)
            except OSError:
                pass
            raise OSError("vibeue: the identity of the new folder {} cannot be read".format(path))
        return path, identity
    raise FileExistsError("vibeue: could not make a new folder in {}".format(folder))


def _clear_stage(path, identity, names, who):
    """Delete the files `names` in the stage folder, then the folder, but only while path is still the folder the
    call made (same identity, not a link or junction), rechecked right before each removal and before the folder's.
    True: removed; False: still there (a file in it is still open, or holds a file the call did not name), try again
    later; None: path is gone or is another folder: nothing more was deleted (logged)."""
    def lost():
        if identity is None or _stage_identity(path) != identity:
            unreal.log_warning("{}: {} is gone or is no longer the folder this call made; nothing more in it was "
                               "deleted".format(who, path))
            return True
        return False

    for name in names:
        if lost():
            return None
        try:
            os.remove(os.path.join(path, name))
        except OSError:
            pass                # not there, or still open: then the folder stays
    if lost():
        return None
    try:
        os.rmdir(path)          # only an empty folder
    except OSError:
        return False
    return True


def _watch_stage(path, identity, names, pending, who) -> None:
    """Finish the clean-up of a stage folder later: its call ended while a HighResShot it asked for had not arrived
    (`pending`: the file names the engine was given), or the folder could not be removed at once (a file in it still
    open).

    On every Slate post-tick, while path is still the folder the call made (_stage_identity, rechecked before each
    removal), it deletes the call's own files in it (`names`; an arriving shot is deleted at once). Once every
    pending shot has arrived and _LATE_QUIET_S has passed with nothing new, or after _LATE_TEMP_S, it removes the
    folder and stops. It never deletes anything else: not a file it did not name, and nothing more once path is
    gone or is another folder, a link or a junction (then it stops and logs it). A tick queued before the watch
    stopped does nothing. Left behind can be a .vibeue-stage-* folder (logged): a shot that lands after the watch
    ended (the engine re-creates the folder: FileManagerGeneric.cpp, CreateFileWriterInternal), a file still open
    after _LATE_TEMP_S, a file the call did not name, or a folder that was moved or replaced.
    """
    start = time.monotonic()
    state = {"active": True, "handle": None, "waiting": set(pending), "last": start}

    def stop(note):
        state["active"] = False
        if note:
            unreal.log_warning("{}: {}".format(who, note))
        _unregister_handle(state["handle"])
        _LATE_WATCHES.discard(state["handle"])

    def _tick(_delta_seconds):
        if not state["active"]:
            return              # queued before the watch stopped
        now = time.monotonic()
        for name in names:
            if identity is None or _stage_identity(path) != identity:
                stop("{} is gone or is no longer the folder this call made; nothing more in it was "
                     "deleted".format(path))
                return
            try:
                os.remove(os.path.join(path, name))
            except OSError:
                continue        # not there (yet), or still open
            state["waiting"].discard(name)
            state["last"] = now
        late = now - start >= _LATE_TEMP_S
        if not state["waiting"] and now - state["last"] >= _LATE_QUIET_S or late:
            removed = _clear_stage(path, identity, names, who)
            if removed is not False or late:
                stop(None if removed is not False else "could not remove {}; it holds no file of anyone else's "
                     "this call knows of".format(path))

    state["handle"] = unreal.register_slate_post_tick_callback(_tick)
    _LATE_WATCHES.add(state["handle"])


def _publish_new(source, target, check=None) -> None:
    """Put source at target only when target does not exist, with no window between the check and the write;
    FileExistsError otherwise. Windows: os.rename (MoveFileEx without MOVEFILE_REPLACE_EXISTING). POSIX: os.link,
    which refuses an existing name; source stays where it is (its stage folder goes later). Any other failure, a
    file system without hard links for one, raises and writes nothing: there is no other way to write without the
    risk of replacing a file created meanwhile. check(), when given, runs right before the move."""
    if check is not None:
        check()
    if os.name == "nt":
        os.rename(source, target)
    else:
        os.link(source, target)


class _ImageStage(object):
    """A capture call's private folder: an image already at a target is replaced only by a complete new one.

        stage = _ImageStage([out], overwrite, "contact_sheet")   # overwrite=False: FileExistsError if out exists
        with stage:
            write_png(stage.slot(out))          # the only name the engine (or the helper) is given for out's image
            stage.freeze(out, (width, height))  # moved to a name nobody was given, then checked
            stage.publish()                     # every frozen image onto its target, in target order
        # leaving the block removes the stage folder and the call's files in it

    The targets must be distinct files in one folder; a target that names a folder (a trailing separator, or a
    folder is there) is refused with IsADirectoryError. The first slot() makes that folder when missing and in it a
    new folder .vibeue-stage-<random> with os.mkdir, which fails on an existing name, so the folder is this call's;
    its identity (device, file id) is recorded. Slots are named <index>.vibeue-tmp, an extension no importer
    handles, so the editor's auto-reimport of a Content folder ignores them; the engine writers still write PNG
    there (export_render_target writes PNG for an 8-bit target whatever the name; HighResShot keeps a name that has
    an extension and its image writer falls back to PNG for one it does not know). What is guaranteed:
    - Outside the stage folder only the targets are ever written, by publish(), and nothing is ever deleted.
    - Inside it only the call's own file names are ever deleted, and only while the folder is still the one the call
      made: once it is gone, moved, replaced or turned into a link or junction (or its identity cannot be read),
      nothing is deleted (logged), and freeze() and publish() refuse. The folder is rechecked right before every
      move out of or inside it, including each retry while a reader holds a file; what remains is the moment
      between that check and the rename itself (another process swapping the folder in that moment is not covered).
    - A published image passed _png_complete (and has the expected size, when one was given) as the file that is
      published: freeze() moves it from its slot first (retried while a reader holds it), and nothing writes to the
      frozen name. (The engine writes a HighResShot or export_render_target image on the game thread, which is
      where Python runs, so a write is never half-way when Python looks; a write the engine repeats later lands on
      the slot name, not on the frozen file.)
    - Until publish() starts, a failure writes no target. Once it has started, a target that cannot be written
      raises `error` naming the targets written, the one that failed and those not attempted. Nothing is rolled back.
    - overwrite=False: FileExistsError naming every existing target before anything is created (a target whose state
      cannot be read counts as existing); publish() refuses the whole batch, writing nothing, when a target is
      present at its final recheck; and each image is written without replacing (_publish_new), so a target created
      after that recheck is refused, not replaced. Where that is not possible (no hard links on POSIX) the image is
      not written.
    - Clean-up removes the call's files and the stage folder only. When a HighResShot asked for in it had not
      arrived (late=True slot, not frozen) or a file in it is still open, the folder is kept and removed later by
      _watch_stage. A .vibeue-stage-* folder can be left behind (a shot that lands after the watch ended, Slate
      stopping first, a file still open after _LATE_TEMP_S, a file the call did not name, or a folder that was
      replaced); nothing else can be.
    Not covered: other processes writing inside the stage folder.
    """

    def __init__(self, targets, overwrite: bool = True, who: str = "vibeue", error=RuntimeError):
        if not isinstance(overwrite, bool):     # "false" or 0 must not quietly mean replace (or keep)
            raise TypeError("{}: overwrite must be True or False, not {!r}; nothing was captured or written".format(
                who, overwrite))
        for target in targets:
            _check_target(target, who)
        self.targets = [os.path.abspath(t) for t in targets]
        self._keys = [os.path.normcase(t) for t in self.targets]
        if len(set(self._keys)) != len(self._keys):
            raise ValueError("{}: the same file is given twice: {}".format(who, self.targets))
        if len({os.path.dirname(k) for k in self._keys}) != 1:
            raise ValueError("{}: the images of one call go to one folder".format(who))   # one stage folder, renames
        self.overwrite, self.who, self.error = overwrite, who, error
        self.dir = self._identity = None
        self._slots, self._frozen, self._pending = {}, {}, set()
        if not self.overwrite:
            existing = [t for t in self.targets if not _absent(t)]
            if existing:
                raise FileExistsError("{}: overwrite=False, and these files already exist: {}. Nothing was captured "
                                      "or written.".format(who, ", ".join(existing)))

    def __enter__(self):
        return self

    def __exit__(self, *exc_info):
        self.close()
        return False

    def _index(self, target) -> int:
        return self._keys.index(os.path.normcase(os.path.abspath(target)))

    def _names(self) -> list:
        return [name for index in self._slots for name in ("{}{}".format(index, _SLOT_EXT), "{}.frozen".format(index))]

    def _owned(self) -> None:
        _require_stage(self.dir, self._identity)

    def _check_owned(self) -> None:
        try:
            self._owned()
        except _StageLost:
            raise self.error("{}: {} is gone or is no longer the folder this call made; nothing was written".format(
                self.who, self.dir))

    def slot(self, target, late: bool = False) -> str:
        """Where target's image is to be written: <stage folder>/<index>.vibeue-tmp, a name that does not exist yet.
        late=True: HighResShot is asked to write it and may do so after the call has ended."""
        index = self._index(target)
        if self.dir is None:
            self.dir, self._identity = _make_stage(os.path.dirname(self.targets[0]))
        else:
            self._check_owned()
        path = os.path.join(self.dir, "{}{}".format(index, _SLOT_EXT))
        self._slots[index] = path
        if late:
            self._pending.add(os.path.basename(path))
        return path

    def freeze(self, target, size=None):
        """Move target's image from its slot to a name nobody was given, cut off anything after IEND, and check it:
        a complete PNG (_png_complete) of `size` when given. Returns (width, height); raises `error` otherwise."""
        index = self._index(target)
        target, slot = self.targets[index], self._slots[index]
        frozen = os.path.join(self.dir, "{}.frozen".format(index))
        self._check_owned()
        try:
            _retry_while_locked(os.rename, slot, frozen, check=self._owned)
        except _StageLost as exc:
            raise self.error("{}: {}; nothing was written".format(self.who, exc)) from exc
        except FileNotFoundError as exc:
            raise self.error("{}: no image was written for {}; the file there was left as it was".format(
                self.who, target)) from exc
        except OSError as exc:
            raise self.error("{}: the image for {} could not be moved inside {} ({}); the file there was left as it "
                             "was".format(self.who, target, self.dir, exc)) from exc
        self._pending.discard(os.path.basename(slot))
        _png_trim(frozen)
        got = _png_complete(frozen)
        if got is None:
            raise self.error("{}: the image for {} is not a complete PNG; the file there was left as it was".format(
                self.who, target))
        if size is not None and got != (int(size[0]), int(size[1])):
            raise self.error("{}: the image for {} is {}x{}, expected {}x{}; the file there was left as it was".format(
                self.who, target, got[0], got[1], int(size[0]), int(size[1])))
        self._frozen[index] = frozen
        return got

    def publish(self) -> list:
        """Move every frozen image onto its target, in target order; returns the targets written."""
        order = sorted(self._frozen)
        self._check_owned()
        if not self.overwrite:
            existing = [self.targets[i] for i in order if not _absent(self.targets[i])]
            if existing:
                raise self.error("{}: overwrite=False, and these files appeared while it ran: {}; nothing was "
                                 "written.".format(self.who, ", ".join(existing)))
        move = _replace_file if self.overwrite else _publish_new
        written = []
        for position, index in enumerate(order):
            target = self.targets[index]
            try:
                move(self._frozen[index], target, check=self._owned)     # rechecked before every attempt
            except OSError as exc:
                raise self.error("{}: could not write {} ({}); written: {}; not attempted: {}. Files not written keep "
                                 "what they had.".format(self.who, target, exc, ", ".join(written) or "none",
                                                         ", ".join(self.targets[i] for i in order[position + 1:])
                                                         or "none")) from exc
            written.append(target)
        return written

    def close(self) -> None:
        """Remove the call's files in the stage folder and the folder (_clear_stage). Never raises: it runs while
        another error may be on its way out."""
        path, self.dir = self.dir, None
        if path is None:
            return
        names = self._names()
        try:
            if not self._pending and _clear_stage(path, self._identity, names, self.who) is not False:
                return
            if _slate_running():
                _watch_stage(path, self._identity, names, self._pending, self.who)
                return
        except Exception as exc:
            unreal.log_warning("{}: could not watch {}: {}".format(self.who, path, exc))
        if _clear_stage(path, self._identity, names, self.who) is False:
            unreal.log_warning("{}: could not remove {}".format(self.who, path))


def _cvar_float(name):
    try:
        return float(unreal.SystemLibrary.get_console_variable_float_value(name))
    except Exception:
        return None


def _cvar_int(name):
    try:
        return int(unreal.SystemLibrary.get_console_variable_int_value(name))
    except Exception:
        return None


def _format_cvar(value) -> str:
    if isinstance(value, float) and value == int(value):
        return str(int(value))
    return repr(value) if isinstance(value, float) else str(value)


def _same_cvar_value(a, b) -> bool:
    """Equal as the engine stores them: a float console variable holds a 32-bit float (99.999 reads back as
    99.9990005...), so both sides are rounded to that before comparing."""
    if a is None or b is None:
        return False
    try:
        return struct.pack("<f", float(a)) == struct.pack("<f", float(b))
    except OverflowError:
        return float(a) == float(b)


class _CvarBracket(object):
    """Set console variables for a while, then take those settings back.

    A console variable remembers who set it (its priority: Constructor < Scalability < ... < Temp < Console) and
    a lower priority cannot override a higher one. A plain console set, and putting the old value back the same
    way, would leave the variable at Console priority, so later scalability changes would no longer move it.
    Instead each value is set at Temp priority with this bracket's own tag (SetCVar <name> <value> -setby=Temp
    -tag=<tag>), and restore() removes the tag (UnsetCVarTag), so each variable falls back to the highest setting
    left without it: one that followed the scalability settings still does, a Console setting someone made
    meanwhile stays, and brackets may end in any order.

    A variable already held at Console priority (someone's own setting, or one an older VibeUE pinned) ignores
    Temp; the engine logs a warning and the value stays. The bracket then writes it through the console, and
    restore() puts back the value it held before, unless someone has changed it since. Brackets overlapping on
    such a variable do not coordinate: the value left at the end may be another bracket's (capture_poses and
    measure_ab set each variable once per bracket).
    Python cannot read a variable's priority, so a variable whose setter clamps or rejects the value looks held
    and may be left at Console priority. Scalability groups (sg.*) are refused: their member variables follow
    only a console set of the group. SetCVar does not check the read-only and cheat flags that a plain console
    set checks; delegated variables cannot be unset.
    """

    def __init__(self, world):
        self.world = world        # kept for callers; console variable commands need no world
        self.tag = "VibeUECvarBracket_" + os.urandom(6).hex()
        # [[name, value before, read, value before the first console write or None, last console write], ...]
        self.before = []

    def set(self, name, value, read=_cvar_float):
        if name.lower().startswith("sg."):
            raise PoseCaptureError("console variable {}: scalability groups cannot be bracketed".format(name))
        old = read(name)
        if old is None:
            raise PoseCaptureError("console variable {} does not exist".format(name))
        entry = next((e for e in self.before if e[0].lower() == name.lower()), None)
        if entry is None:
            entry = [name, old, read, None, None]
            self.before.append(entry)
        text = _format_cvar(value)
        unreal.SystemLibrary.execute_console_command(
            None, "SetCVar {} {} -setby=Temp -tag={}".format(name, text, self.tag))
        now = read(name)
        if now is None:
            raise PoseCaptureError("console variable {}: could not read it back after setting it".format(name))
        if not _same_cvar_value(now, old) and _same_cvar_value(now, value):
            entry[3] = entry[4] = None    # Temp took effect: no console write of ours is left to take back
        elif _same_cvar_value(now, old) and not _same_cvar_value(value, old):
            # Unchanged: a Console-priority setting outranks Temp. Write it the way that setting was made.
            if entry[3] is None or not _same_cvar_value(now, entry[4]):
                entry[3] = now        # first console write, or someone changed it since ours
            unreal.SystemLibrary.execute_console_command(None, "{} {}".format(name, text))
            applied = read(name)
            entry[4] = applied if applied is not None else value
            if applied is None:
                raise PoseCaptureError("console variable {}: could not read it back after setting it".format(name))
            if not _same_cvar_value(applied, value):
                raise PoseCaptureError("console variable {}: {} was not applied (it is {})".format(
                    name, text, _format_cvar(applied)))
        return old

    def restore(self, world=None) -> list:
        """Take this bracket's settings back. world is accepted for callers and not used."""
        notes = []
        try:
            unreal.SystemLibrary.execute_console_command(None, "UnsetCVarTag {}".format(self.tag))
        except Exception as exc:
            notes.append("could not remove the Temp settings ({}): {}".format(self.tag, exc))
        for name, _, read, held, written in reversed(self.before):
            if held is None:
                continue
            try:
                now = read(name)
                if now is None:
                    notes.append("could not read {} back; left at {}".format(name, _format_cvar(written)))
                elif _same_cvar_value(now, written):        # nobody else changed it since
                    unreal.SystemLibrary.execute_console_command(None, "{} {}".format(name, _format_cvar(held)))
            except Exception as exc:
                notes.append("could not restore {}: {}".format(name, exc))
        self.before = []
        return notes


def _pie_selector(world):
    """(PIEActorService selector, is_client) for a PIE world, matched by its path."""
    want = world.get_path_name()
    for index in range(0, 9):
        try:
            info = json.loads(unreal.PIEActorService.resolve_world("instance:{}".format(index)))
        except Exception:
            continue
        if info.get("success") and info.get("world_path") == want:
            return "instance:{}".format(index), index > 0 and not info.get("is_authority", True)
    raise PoseCaptureError("vibeue: {} is not one of the running PIE worlds".format(want))


def _pie_session_hides_messages() -> bool:
    """Whether a live pie_session() has the on-screen messages turned off.

    The engine keeps that switch in a C++ global (GAreScreenMessagesEnabled) that Python cannot read,
    so the only known owner of a "hidden" state is a PieSession of this module that has not stopped.
    """
    try:
        return any(type(o) is PieSession and o._hid_messages and not o._stopped for o in gc.get_objects())
    except Exception:
        return False


class PoseCamera(object):
    """A CameraActor in a PIE world, made the player's view target; see capture_poses().

    open() spawns it and remembers the view target (and, with hide_ui, the HUD and the on-screen
    debug messages); set_pose() moves it; close() puts all of it back and destroys the camera. close()
    is idempotent and survives a PIE session that already ended. Used by capture_poses() and
    measure_ab(); usable on its own for a custom loop:

        cam = vibeue.PoseCamera()
        try:
            cam.open()
            cam.set_pose("ridge", ((1200, -300, 400), 135, -15))
            await asyncio.sleep(2)
        finally:
            cam.close()
    """

    def __init__(self, world=None, hide_ui: bool = False):
        self.world = world
        self.hide_ui = bool(hide_ui)
        self.handle = None
        self.camera = None
        self.pc = None
        self.notes = []
        self._view_target = None
        self._hud = None
        self._hud_shown = None
        self._messages_were_on = None
        self._opened = False

    def open(self):
        if self._opened:
            return self
        world = self.world if self.world is not None else game_world()
        if world is None or not _pie_running():
            raise PoseCaptureError("vibeue: PIE is not running. Start it first, e.g. "
                                   "`async with vibeue.pie_session(1280, 720):`")
        pc = unreal.GameplayStatics.get_player_controller(world, 0)
        if pc is None:
            raise PoseCaptureError("vibeue: the PIE world has no player controller (yet)")
        selector, is_client = _pie_selector(world)
        self.world, self.pc, self._opened = world, pc, True
        try:
            self._view_target = pc.get_view_target()
            reply = json.loads(unreal.PIEActorService.spawn_actor(
                selector, "/Script/Engine.CameraActor", unreal.Transform(), "AlwaysSpawn", is_client,
                "vibeue_pose_camera"))
            if not reply.get("success"):
                raise PoseCaptureError("vibeue: could not spawn the pose camera: {} {}".format(
                    reply.get("error_code"), reply.get("message")))
            self.handle = reply["handle"]
            self.camera = unreal.find_object(None, reply["actor_path"])
            if self.camera is None:
                raise PoseCaptureError("vibeue: spawned camera {} not found".format(reply["actor_path"]))
            pc.set_view_target_with_blend(self.camera, 0.0)
            if self.hide_ui:
                self._hide_ui()
        except BaseException:
            self.close()
            raise
        return self

    def _hide_ui(self):
        hud = self.pc.get_hud()
        if hud is not None:
            self._hud = hud
            self._hud_shown = bool(hud.get_editor_property("show_hud"))
            set_prop_pie(hud, "show_hud", False)
        # Python cannot read whether messages are on; a live pie_session() that hid them is the only
        # known case of "off", and then they stay off. Otherwise they are off for the run and back on
        # afterwards (the engine default).
        self._messages_were_on = not _pie_session_hides_messages()
        if self._messages_were_on:
            unreal.SystemLibrary.execute_console_command(self.world, "DisableAllScreenMessages")

    def set_pose(self, name, pose) -> dict:
        """Move the camera to a pose ((location, yaw, pitch[, fov]) or a dict); returns the parsed pose."""
        parsed = _parse_pose(name, pose)
        rotation = unreal.Rotator(roll=parsed["roll"], pitch=parsed["pitch"], yaw=parsed["yaw"])
        self.camera.set_actor_location_and_rotation(parsed["location"], rotation, False, True)
        component = self.camera.get_editor_property("camera_component")
        if parsed["fov"] is not None:
            component.set_field_of_view(parsed["fov"])
        parsed["fov"] = float(component.get_editor_property("field_of_view"))
        if self.pc.get_view_target() != self.camera:
            self.pc.set_view_target_with_blend(self.camera, 0.0)   # something took the view back
        return parsed

    def close(self) -> list:
        if not self._opened:
            return self.notes
        self._opened = False
        alive = game_world() is not None
        if alive and self.pc is not None:
            try:
                target = self._view_target
                if target is None or not unreal.SystemLibrary.is_valid(target):
                    target = self.pc.get_pawn() or self.pc
                self.pc.set_view_target_with_blend(target, 0.0)
            except Exception as exc:
                self.notes.append("could not restore the view target: {}".format(exc))
            if self._hud is not None and self._hud_shown is not None:
                try:
                    set_prop_pie(self._hud, "show_hud", self._hud_shown)
                except Exception as exc:
                    self.notes.append("could not restore the HUD: {}".format(exc))
            if self.hide_ui and self._messages_were_on:
                unreal.SystemLibrary.execute_console_command(self.world, "EnableAllScreenMessages")
        if self.handle is not None and alive:
            try:
                unreal.PIEActorService.destroy_actor(self.handle)
            except Exception as exc:
                self.notes.append("could not destroy the pose camera: {}".format(exc))
        # Drop PIE object references: one kept past StopPIE asserts on PIE teardown.
        self.handle = self.camera = self.pc = self._view_target = self._hud = None
        self.world = None
        return self.notes


async def _highres_shot(world, path, width, height, timeout_s=30.0):
    """HighResShot <w>x<h> to an exact file that must not exist yet (an _ImageStage slot); waits until the PNG is
    complete. Returns (w, h). With filename= the engine writes exactly that name (no numbered suffix; an extension
    is added only to a name without one: UnrealClient.cpp, FScreenshotRequest::RequestScreenshot), so a file already
    there would be taken for the finished shot: it is refused."""
    if os.path.lexists(path):
        raise ValueError("vibeue._highres_shot: {} already exists; give a new name (an _ImageStage slot)".format(path))
    folder = os.path.dirname(path)
    if folder:
        os.makedirs(folder, exist_ok=True)
    unreal.SystemLibrary.execute_console_command(
        world, 'HighResShot {}x{} filename="{}"'.format(int(width), int(height), path.replace("\\", "/")))
    size = await _await_until(lambda: _png_size(path), timeout_s, 0.05)
    if size is None:
        exr = os.path.splitext(path)[0] + ".exr"
        if os.path.exists(exr):
            raise PoseCaptureError("vibeue: HighResShot wrote an HDR .exr ({}): the viewport outputs HDR"
                                   .format(exr))
        raise PoseCaptureError("vibeue: HighResShot wrote no PNG to {} within {:.0f} s (is the PIE "
                               "viewport drawing?)".format(path, timeout_s))
    return size


async def _buffer_capture(world, parsed, mode, path, width, height):
    """Epic's SceneCaptureToolset.Capture of one buffer mode at width x height, written to path."""
    rotation = {"pitch": parsed["pitch"], "yaw": parsed["yaw"], "roll": parsed["roll"]}
    location = parsed["location"]
    result = await exec_tool_await(_SCENE_CAPTURE, "Capture", {
        "world": world.get_path_name(),
        "camera": {"location": {"x": location.x, "y": location.y, "z": location.z},
                   "rotation": rotation, "projectionMode": "Perspective", "fOV": parsed["fov"]},
        "mode": mode,
        "options": {"width": int(width), "height": int(height), "screenPercentage": 1.0,
                    "visualizationSubMode": ""},
    })
    image = result.get("image") if isinstance(result, dict) else None
    data = image.get("data") if isinstance(image, dict) else None
    if not data:
        raise PoseCaptureError("vibeue: Capture({}) came back empty: {}".format(
            mode, result.get("warnings") if isinstance(result, dict) else result))
    image = _decode_base64(data, "vibeue: Capture({})".format(mode), PoseCaptureError)
    with open(path, "xb") as handle:       # a new file (an _ImageStage slot), never one that exists
        handle.write(image)
    return _png_size(path)


def _pose_capture_plan(names, buffers, folder) -> list:
    """Every file capture_poses will write, in capture order: [(shot_path, [(mode, buffer_path), ...]), ...],
    one entry per pose name. Touches nothing on disk.

    Raises ValueError naming both captures and the shared path when two of them would be written to the same
    file: two pose names with one file name ("a b" and "a_b"), a pose named like another pose's buffer file
    ("ridge_BaseColor" beside "ridge" with buffers=("BaseColor",)), a buffer mode given twice, or names that
    differ only by case. Case is ignored on every platform, so a set of names that works on one works on all.
    """
    folder = os.path.abspath(folder)
    plan, taken = [], {}

    def claim(path, what):
        key = os.path.normpath(path).casefold()
        other = taken.get(key)
        if other is not None:
            raise ValueError(
                "capture_poses: {} and {} would both be written to {} (file names are compared without regard "
                "to case, on every platform), so one image would replace the other. Rename a pose or drop the "
                "repeated buffer mode; nothing was captured.".format(other, what, path))
        taken[key] = what

    for name in names:
        stem = _safe_file_stem(name)
        shot = os.path.join(folder, stem + ".png")
        claim(shot, "the shot of pose {!r}".format(name))
        extra = []
        for mode in buffers:
            path = os.path.join(folder, "{}_{}.png".format(stem, _safe_file_stem(mode)))
            claim(path, "buffer {!r} of pose {!r}".format(mode, name))
            extra.append((mode, path))
        plan.append((shot, extra))
    return plan


async def capture_poses(poses, folder: str, size=(1920, 1080), hide_ui: bool = True,
                        settle: float = 2.0, buffers=(), *, screen_percentage: Optional[float] = 100.0,
                        run_up_frames: Optional[int] = 8, world=None, overwrite: bool = True) -> list:
    """Capture the running PIE game from named camera poses at a fixed size; returns the PNG paths.

        async with vibeue.pie_session(1280, 720):
            paths = await vibeue.capture_poses({
                "summit": ((0, 0, 9000), 45, -20),              # (location, yaw, pitch)
                "creek":  ((-3500, 2200, 400), 200, -5, 70),    # optional 4th value: horizontal FOV
            }, "C:/Proj/Saved/Shots/pass3", buffers=("BaseColor", "WorldNormal"))
            sheet = vibeue.contact_sheet(paths, "C:/Proj/Saved/Shots/pass3/sheet.png")

    poses is {name: (location, yaw, pitch[, fov])} (or a list of (name, pose) pairs, kept in order;
    a pose may also be a dict with location / yaw / pitch / roll / fov). For each pose, in order: the
    camera moves there, the game runs `settle` seconds (streaming, exposure, temporal history), then
    HighResShot writes <folder>/<name>.png at exactly size (from any window size: the engine renders
    a dummy viewport of that size; detail that follows the screen size, such as texture streaming,
    follows the PIE viewport, so for shots judged on detail open pie_session at the output size, with
    min_viewport) and, for each mode in `buffers`, Epic's SceneCaptureToolset.Capture
    writes <folder>/<name>_<mode>.png at the same size and camera (mode names as SceneCaptureToolset
    ListModes gives them: "BaseColor", "WorldNormal" / "Normal", "Roughness", "Metallic",
    "SceneDepth", ...). Returns the paths in that order.

    Every path is worked out before the first shot, and two captures that would share a file raise
    ValueError naming both and the path, with nothing captured: a pose named like another pose's buffer
    file ("ridge_BaseColor" beside "ridge" with buffers=("BaseColor",)), a buffer mode given twice, or
    names that become one file name ("a b" and "a_b"). File names are compared without regard to case on
    every platform, Linux included, so "Ridge" and "ridge" conflict everywhere and a set of names that
    works on one machine works on all. `buffers` is read once (a generator is fine) and every pose gets
    every mode; a bare string is refused (write buffers=("BaseColor",)).

    Files already at those paths are replaced only when the whole run has succeeded: every shot and buffer is
    written in a private folder beside them and checked (a complete PNG of exactly `size`), and all are moved onto
    their paths after the last capture and after the camera and settings below were put back (best effort, as
    before: what could not be put back is logged as a warning and does not stop the run). A failure or cancellation
    before then writes none of them, so every old file is as it was and no new one appears; a failure while they are
    being moved raises PoseCaptureError naming those written, the one that failed and those not attempted.
    overwrite=False refuses with FileExistsError naming every path that exists, before the camera, a console
    variable or the folder is touched; a path present at the final recheck, just before the first file is moved,
    refuses the whole batch, and no file is ever replaced.

    hide_ui hides the player's AHUD (bShowHUD) and the on-screen debug messages for the run. UMG is
    never in these images: HighResShot draws the scene and the HUD canvas, not Slate (use
    capture_game() for a shot with the UI). screen_percentage (default 100) is set for the run so the
    shot is rendered at its own size, not upscaled from the viewport's setting; None leaves it alone.
    run_up_frames sets r.HighResScreenshotDelay (engine default 4) for the run.

    Restored on every path, exceptions included: the player's view target, the HUD, the on-screen
    messages, r.ScreenPercentage and r.HighResScreenshotDelay (set at Temp priority and taken back
    afterwards, so each falls back to the highest setting left: a value that followed the scalability
    settings still does), the background-throttling setting
    (turned off for the run so an unfocused editor does not drop to 3 fps), and the spawned camera
    is destroyed. Raises PoseCaptureError (a RuntimeError) at once when PIE is not running.

    Each pose costs settle + about 1 s; keep a call under about 45 s (the client times out after
    roughly a minute while the script keeps running): about twelve poses with settle=2.
    """
    width, height = int(size[0]), int(size[1])
    if width <= 0 or height <= 0:
        raise ValueError("size must be positive, got {!r}".format(size))
    items = list(poses.items()) if isinstance(poses, dict) else [tuple(p) for p in poses]
    parsed_all = [(str(n), _parse_pose(n, p)) for n, p in items]     # validate before touching anything
    if not parsed_all:
        raise ValueError("capture_poses: no poses given")
    if isinstance(buffers, (str, bytes)):
        raise ValueError("capture_poses: buffers must be a list of mode names, e.g. buffers=({!r},), got the "
                         "string {!r}".format(buffers, buffers))
    buffers = tuple(str(mode) for mode in (buffers or ()))     # read once: a generator serves every pose
    plan = _pose_capture_plan([n for n, _ in parsed_all], buffers, folder)   # refuses shared files up front
    stage = _ImageStage([path for shot, extra in plan for path in [shot] + [p for _, p in extra]],
                        overwrite, "vibeue.capture_poses", PoseCaptureError)   # overwrite=False: refuses existing files
    if world is None:
        world = game_world()
    if world is None or not _pie_running():
        raise PoseCaptureError("vibeue.capture_poses: PIE is not running. Start it first, e.g. "
                               "`async with vibeue.pie_session(1280, 720):`")
    gate = GateSession(throttle=False)
    camera = PoseCamera(world, hide_ui=hide_ui)
    cvars = _CvarBracket(world)
    paths = []
    with stage:     # a run that stops early: every target keeps what it had, the private folder goes
        try:
            gate.enter()
            camera.open()
            if screen_percentage is not None:
                cvars.set("r.ScreenPercentage", float(screen_percentage))
            if run_up_frames is not None:
                cvars.set("r.HighResScreenshotDelay", int(run_up_frames), read=_cvar_int)
            for (name, pose), (shot, extra) in zip(items, plan):
                parsed = camera.set_pose(name, pose)
                await asyncio.sleep(max(0.0, float(settle)))
                await _highres_shot(world, stage.slot(shot, late=True), width, height)
                stage.freeze(shot, (width, height))
                paths.append(shot)
                for mode, buffer_path in extra:
                    await _buffer_capture(world, parsed, mode, stage.slot(buffer_path), width, height)
                    stage.freeze(buffer_path, (width, height))
                    paths.append(buffer_path)
        finally:
            notes = cvars.restore(world if game_world() is not None else None)
            notes += camera.close()
            gate.exit()
            for note in notes:
                unreal.log_warning("vibeue.capture_poses: " + note)
        stage.publish()     # only now, after the camera and settings, are files written
    return paths


# contact_sheet's ceiling: the editor's own cap on a render target's side (TextureRenderTarget2D::
# PostEditChangeProperty MaxSize) and the D3D11, D3D12 and desktop Metal limit; Vulkan takes the driver's, 16384 or
# more on desktop GPUs. A target over the active RHI's limit fails an assertion when it is created, which can take
# the editor down (measured on D3D12).
_SHEET_MAX_SIDE = 16384


def _sheet_world():
    try:
        world = unreal.get_editor_subsystem(unreal.UnrealEditorSubsystem).get_editor_world()
    except Exception:
        world = None
    return world if world is not None else game_world()


def contact_sheet(paths, out: str, labels=None, *, columns: Optional[int] = None, tile_width: int = 640,
                  background=(0.16, 0.16, 0.16), label_height: int = 34, overwrite: bool = True) -> str:
    """Tile PNG/JPG images into one labelled PNG and return its path.

        vibeue.contact_sheet(paths, "C:/Proj/Saved/Shots/sheet.png")                  # labels = file names
        vibeue.contact_sheet(paths, out, ["before", "after"], columns=2, tile_width=960)

    The engine does the work, so no Python package is needed (the editor's Python has no imaging
    library): each image is loaded with RenderingLibrary.import_file_as_texture2d and drawn scaled,
    with its label (the engine's Roboto font) underneath, on a Canvas into one RGBA8 render target
    at target gamma 2.2 (which keeps the source colours), and the target is written with
    export_render_target (whose PNG carries junk after IEND in 5.9; it is cut off). Tiles take the
    first image's aspect ratio and every image is fitted inside its tile; columns defaults to
    ceil(sqrt(n)). Needs a rendering editor (not -nullrhi). Raises ValueError for a missing file or
    a label count that does not match, and (after loading only the first image) for a sheet wider or
    taller than 16384 px, the render target size the editor allows and desktop GPUs support; a sheet
    near that size needs several GB of memory. The target's gamma is set without editor change notification, so the open
    map is not marked dirty and a sheet over 2048 px keeps its full size.

    A sheet already at `out` is replaced only by a complete PNG of the sheet's size, after the render target was
    released; an export that fails raises RuntimeError and leaves it as it was. An `out` that names a folder (it ends
    in a separator, or a folder is there) is refused with IsADirectoryError, and overwrite=False refuses with
    FileExistsError when `out` exists, both before any image is loaded.
    """
    paths = [os.path.abspath(p) for p in paths]
    if not paths:
        raise ValueError("contact_sheet: no images")
    missing = [p for p in paths if not os.path.isfile(p)]
    if missing:
        raise ValueError("contact_sheet: missing files: {}".format(missing))
    if labels is None:
        labels = [os.path.splitext(os.path.basename(p))[0] for p in paths]
    labels = [str(label) for label in labels]
    if len(labels) != len(paths):
        raise ValueError("contact_sheet: {} labels for {} images".format(len(labels), len(paths)))
    _check_target(out, "contact_sheet")       # before ".png" is added: "sheets/" stays a folder
    out = os.path.abspath(out)
    if not out.lower().endswith(".png"):
        out += ".png"
    stage = _ImageStage([out], overwrite, "contact_sheet")    # overwrite=False: refuses an existing sheet
    world = _sheet_world()
    if world is None:
        raise RuntimeError("contact_sheet: no editor world to draw with")

    def load(path):
        texture = unreal.RenderingLibrary.import_file_as_texture2d(world, path)
        if texture is None:
            raise RuntimeError("contact_sheet: the engine could not load {}".format(path))
        return texture

    first = load(paths[0])
    aspect = float(first.blueprint_get_size_y()) / max(1, first.blueprint_get_size_x())
    columns = int(columns) if columns else int(math.ceil(math.sqrt(len(paths))))
    rows = int(math.ceil(len(paths) / float(columns)))
    gap = 8
    tile_w = int(tile_width)
    tile_h = int(round(tile_w * aspect))
    cell_h = tile_h + int(label_height)
    sheet_w = columns * tile_w + (columns + 1) * gap
    sheet_h = rows * cell_h + (rows + 1) * gap
    if sheet_w > _SHEET_MAX_SIDE or sheet_h > _SHEET_MAX_SIDE:
        if sheet_w > _SHEET_MAX_SIDE and sheet_h > _SHEET_MAX_SIDE:
            hint = "split the images over several sheets"
        else:
            hint = "fewer columns" if sheet_w > _SHEET_MAX_SIDE else "more columns"
        raise ValueError("contact_sheet: a {} x {} px sheet is larger than the render target limit of {} px a side; "
                         "use a smaller tile_width or {}".format(sheet_w, sheet_h, _SHEET_MAX_SIDE, hint))
    textures = [first] + [load(path) for path in paths[1:]]

    clear = unreal.LinearColor(float(background[0]), float(background[1]), float(background[2]), 1.0)
    target = unreal.RenderingLibrary.create_render_target2d(
        world, sheet_w, sheet_h, unreal.TextureRenderTargetFormat.RTF_RGBA8, clear, False)
    # Measured: an RGBA8 target at TargetGamma 2.2 reproduces the source pixels (mean RGB 108.7 /
    # 149.2 / 137.3 against 108.7 / 149.2 / 137.2); the defaults (gamma 0, or an sRGB target) came
    # out darker (72.6 ...) or washed out (134.1 ...).
    # Without notification: the target lives in the open map's package, and the editor's change
    # notification marks that map dirty and, over 2048 px a side, asks "Are you sure?" (unattended:
    # no), then shrinks the target to 2048, which cut off the columns and rows past it.
    with stage:
        try:
            target.set_editor_property("target_gamma", 2.2, unreal.PropertyAccessChangeNotifyMode.NEVER)
            _draw_sheet(world, target, textures, labels, columns, tile_w, tile_h, cell_h, gap)
            slot = stage.slot(out)
            unreal.RenderingLibrary.export_render_target(world, target, os.path.dirname(slot), os.path.basename(slot))
        finally:
            unreal.RenderingLibrary.release_render_target2d(target)
        stage.freeze(out, (sheet_w, sheet_h))     # export_render_target's junk after IEND is cut off here
        stage.publish()
    return out


def _draw_sheet(world, target, textures, labels, columns, tile_w, tile_h, cell_h, gap):
    font = unreal.load_object(None, "/Engine/EngineFonts/Roboto.Roboto")
    canvas, _size, context = unreal.RenderingLibrary.begin_draw_canvas_to_render_target(world, target)
    try:
        for index, (texture, label) in enumerate(zip(textures, labels)):
            col, row = index % columns, index // columns
            x = gap + col * (tile_w + gap)
            y = gap + row * (cell_h + gap)
            # Fit each image inside the tile with its own aspect ratio (letterboxed when it differs).
            tex_w = max(1, texture.blueprint_get_size_x())
            tex_h = max(1, texture.blueprint_get_size_y())
            scale = min(tile_w / float(tex_w), tile_h / float(tex_h))
            draw_w, draw_h = tex_w * scale, tex_h * scale
            canvas.draw_texture(texture, unreal.Vector2D(x + (tile_w - draw_w) / 2.0, y + (tile_h - draw_h) / 2.0),
                                unreal.Vector2D(draw_w, draw_h),
                                unreal.Vector2D(0, 0), unreal.Vector2D(1, 1),
                                unreal.LinearColor(1, 1, 1, 1), unreal.BlendMode.BLEND_OPAQUE)
            if font is not None:
                canvas.draw_text(font, label, unreal.Vector2D(x + 6, y + tile_h + 4),
                                 unreal.Vector2D(1.0, 1.0), unreal.LinearColor(0.92, 0.92, 0.92, 1.0))
    finally:
        unreal.RenderingLibrary.end_draw_canvas_to_render_target(world, context)


# --- A/B frame-cost measurement in one PIE session (issue #699) -------------------------------
#
# "What does this feature cost?" was answered 259 times in a week by private GetFrameTimings loops.
# Session-to-session noise is 1-3 ms, so only states alternated INSIDE one PIE session give a usable
# difference, and the hand-written loops left the level in their last state. measure_ab() alternates
# the states in each round in ABBA order (drift cancels), samples Epic's
# PerfToolset.StatsToolset.GetFrameTimings once per frame from a Slate post-tick callback, reports
# per-round medians, their spread and the paired per-round differences, and always puts the first
# state, the screen percentage and the view back.
#
# Two measurement traps it reports instead of hiding:
# - A capped frame (t.MaxFPS, vsync, editor smoothing) measures nothing in FrameMs: the frame is the
#   cap. Thread and GPU times still measure the work; the result says "capped" and why.
# - GRenderThreadTime is computed per WINDOW by the Slate renderer, so in an editor with a PIE window
#   the last window drawn leaves about zero behind: RenderThreadMs reads ~0 there. The result marks
#   the render thread "unreliable" rather than report a difference of zero.
#
# Long runs split themselves across calls (each call stays under budget_s, below the ~60 s client
# timeout): the job's samples live in a registry on the unreal module, and every call ends with the
# first state, the screen percentage and the view restored, so an abandoned job leaves nothing behind.
# MeasureAB.run(set_state, budget_s) is the resumable unit a background-job runner can drive.

_STATS_TOOLSET = "PerfToolset.StatsToolset"
_TIMING_FIELDS = (("frame_ms", "frameMs"), ("game_ms", "gameThreadMs"), ("render_ms", "renderThreadMs"),
                  ("rhi_ms", "rhiThreadMs"), ("gpu_ms", "gpuMs"))
_REPORTED = ("gpu_ms", "game_ms", "render_ms", "rhi_ms", "frame_ms")


def _median(values):
    values = sorted(values)
    n = len(values)
    if n == 0:
        return None
    mid = n // 2
    return values[mid] if n % 2 else 0.5 * (values[mid - 1] + values[mid])


def _frame_timings() -> dict:
    """One GetFrameTimings reading as {frame_ms, game_ms, render_ms, rhi_ms, gpu_ms}."""
    res = unreal.ToolsetRegistry.execute_tool(_STATS_TOOLSET, "GetFrameTimings", "{}")
    if res.error:
        raise RuntimeError("{}::GetFrameTimings failed: {}".format(_STATS_TOOLSET, res.error))
    value = _decode_stable(res.get_value_as_json_string())
    if isinstance(value, dict) and "returnValue" in value:
        value = _decode_stable(value["returnValue"])
    lowered = {str(k).lower(): v for k, v in value.items()}
    return {ours: float(lowered.get(theirs.lower(), 0.0)) for ours, theirs in _TIMING_FIELDS}


class _FrameSampler(object):
    """Reads GetFrameTimings once per engine frame while recording (Slate post-tick callback; a 20 ms
    await loop when Slate is not running). Keeps its own cost so the report can show it."""

    def __init__(self):
        self.frames = None
        self.cost_s = 0.0
        self.calls = 0
        self._handle = None

    def start(self):
        if self._handle is None and _slate_running():
            self._handle = unreal.register_slate_post_tick_callback(self._tick)

    def _tick(self, _delta):
        if self.frames is None:
            return
        began = time.perf_counter()
        try:
            self.frames.append(_frame_timings())
        except Exception as exc:
            self.frames.append({"error": str(exc)})
        self.cost_s += time.perf_counter() - began
        self.calls += 1

    async def record(self, seconds: float) -> list:
        self.frames = []
        deadline = time.monotonic() + max(0.1, float(seconds))
        try:
            if self._handle is not None:
                while time.monotonic() < deadline:
                    await asyncio.sleep(0.05)
            else:
                last = None
                while time.monotonic() < deadline:
                    frame = unreal.SystemLibrary.get_frame_count()
                    if frame != last:
                        last = frame
                        self._tick(0.0)
                    await asyncio.sleep(0.02)
            return [f for f in self.frames if "error" not in f]
        finally:
            self.frames = None

    def stop(self):
        _unregister_handle(self._handle)
        self._handle = None


def _measure_jobs() -> dict:
    jobs = getattr(unreal, "_vibeue_measure_jobs", None)
    if jobs is None:
        jobs = {}
        unreal._vibeue_measure_jobs = jobs
    return jobs


async def _call_state(set_state, state):
    value = set_state(state)
    if inspect.isawaitable(value):
        value = await value
    return value


class MeasureAB(object):
    """One A/B measurement job; made and resumed by measure_ab(), see there.

    run(set_state, budget_s) does as many (round, pose) units as fit in budget_s (at least one),
    restores everything, and returns a progress dict, or the final result once every unit is done.
    It keeps only plain numbers between calls, so it is safe to hold across PIE sessions.
    """

    def __init__(self, job_id, poses, states, rounds, seconds, resolution, warmup_s, settle_s):
        items = list(poses.items()) if isinstance(poses, dict) else [tuple(p) for p in poses]
        if not items:
            raise ValueError("measure_ab: no poses given")
        self.pose_names = [str(n) for n, _ in items]
        self.poses = {str(n): _parse_pose(n, p) for n, p in items}
        if len(set(self.pose_names)) != len(self.pose_names):
            raise ValueError("measure_ab: duplicate pose names")
        self.states = [s for s in states]
        if len(self.states) < 2 or len(set(map(repr, self.states))) != len(self.states):
            raise ValueError("measure_ab: need at least two distinct states, got {!r}".format(states))
        self.rounds = int(rounds)
        if self.rounds < 1:
            raise ValueError("measure_ab: rounds must be >= 1")
        self.seconds = float(seconds)
        self.resolution = None if resolution is None else (int(resolution[0]), int(resolution[1]))
        self.warmup_s = float(warmup_s)
        self.settle_s = float(settle_s)
        self.id = job_id
        self.units = [(r, name) for r in range(self.rounds) for name in self.pose_names]
        self.next_unit = 0
        self.calls = 0
        # rounds[pose][state] = [per-round summary dict, ...]
        self.data = {name: {repr(s): [] for s in self.states} for name in self.pose_names}
        self.notes = []
        self.environment = {}
        self.sampler_ms = []
        self.result = None

    def signature(self):
        return (self.pose_names, [(self.poses[n]["location"].x, self.poses[n]["location"].y,
                                   self.poses[n]["location"].z, self.poses[n]["yaw"],
                                   self.poses[n]["pitch"]) for n in self.pose_names],
                [repr(s) for s in self.states], self.rounds, self.seconds, self.resolution)

    @property
    def done(self) -> bool:
        return self.next_unit >= len(self.units)

    def _order(self, round_index):
        states = list(self.states)
        if len(states) == 2:
            return states if round_index % 2 == 0 else states[::-1]      # ABBA
        shift = round_index % len(states)
        return states[shift:] + states[:shift]

    def _apply_resolution(self, world, cvars):
        if self.resolution is None:
            return
        viewport = unreal.WidgetLayoutLibrary.get_viewport_size(world)
        vw, vh = float(viewport.x), float(viewport.y)
        if vw <= 0 or vh <= 0:
            self.notes.append("viewport size unknown; resolution not applied")
            return
        rw, rh = self.resolution
        percentage = 100.0 * rh / vh
        cvars.set("r.ScreenPercentage", round(percentage, 3))
        render = (int(round(vw * percentage / 100.0)), int(round(vh * percentage / 100.0)))
        self.environment.update({"viewport": [int(vw), int(vh)], "screen_percentage": round(percentage, 3),
                                 "render_resolution": list(render)})
        if abs(rw / float(rh) - vw / vh) > 0.01:
            note = ("viewport {}x{} has another aspect ratio than {}x{}: scenes render at {}x{} "
                    "(height matched)".format(int(vw), int(vh), rw, rh, render[0], render[1]))
            if note not in self.notes:
                self.notes.append(note)

    def _read_environment(self):
        self.environment.update({"t.MaxFPS": _cvar_float("t.MaxFPS"), "r.VSync": _cvar_int("r.VSync"),
                                 "r.VSyncEditor": _cvar_int("r.VSyncEditor")})

    async def run(self, set_state, budget_s: float = 40.0, world=None) -> dict:
        if self.done:
            return self.result
        if world is None:
            world = game_world()
        if world is None or not _pie_running():
            raise PoseCaptureError("vibeue.measure_ab: PIE is not running. Start it first, e.g. "
                                   "`async with vibeue.pie_session(1280, 720):`")
        started = time.monotonic()
        self.calls += 1
        gate = GateSession(throttle=False)
        camera = PoseCamera(world, hide_ui=False)
        cvars = _CvarBracket(world)
        sampler = _FrameSampler()
        touched_state = False
        failure = None
        restore_errors = []
        state_restore_error = None
        unit_s = self.settle_s + len(self.states) * (self.warmup_s + self.seconds) + 0.5
        try:
            gate.enter()
            camera.open()
            self._apply_resolution(world, cvars)
            self._read_environment()
            sampler.start()
            done_here = 0
            while not self.done:
                if done_here and time.monotonic() - started + unit_s > float(budget_s):
                    break
                round_index, name = self.units[self.next_unit]
                camera.set_pose(name, self.poses[name])
                await asyncio.sleep(self.settle_s)
                for state in self._order(round_index):
                    touched_state = True
                    await _call_state(set_state, state)
                    await asyncio.sleep(self.warmup_s)
                    frames = await sampler.record(self.seconds)
                    self._store(name, state, round_index, frames)
                self.next_unit += 1
                done_here += 1
        except BaseException as exc:
            failure = exc
            raise
        finally:
            sampler.stop()
            if sampler.calls:
                self.sampler_ms.append(1000.0 * sampler.cost_s / sampler.calls)
            if touched_state:
                try:
                    await _call_state(set_state, self.states[0])
                except BaseException as exc:
                    state_restore_error = "set_state({!r}) to restore the first state raised: {!r}".format(
                        self.states[0], exc)
                    restore_errors.append(state_restore_error)
            restore_errors += cvars.restore(world if game_world() is not None else None)
            restore_errors += camera.close()
            gate.exit()
            for note in restore_errors:
                unreal.log_warning("vibeue.measure_ab: " + note)
                if note not in self.notes:
                    self.notes.append(note)
            if state_restore_error and failure is None:
                raise RuntimeError("vibeue.measure_ab: " + state_restore_error)
        if self.done:
            self.result = self._summarize()
            return self.result
        return {"done": False, "job": self.id, "units_done": self.next_unit, "units": len(self.units),
                "call_seconds": round(time.monotonic() - started, 1),
                "next": "call measure_ab again with job={!r} (same poses, set_state and settings)"
                        .format(self.id),
                "notes": list(self.notes)}

    def _store(self, name, state, round_index, frames):
        summary = {"round": round_index, "frames": len(frames)}
        for key in _REPORTED:
            summary[key] = _median([f[key] for f in frames]) if frames else None
        self.data[name][repr(state)].append(summary)

    def _summarize(self) -> dict:
        first, poses_out, warnings = self.states[0], {}, list(self.notes)
        max_fps = self.environment.get("t.MaxFPS") or 0.0
        for name in self.pose_names:
            per_state = {}
            for state in self.states:
                rounds = self.data[name][repr(state)]
                entry = {"frames": sum(r["frames"] for r in rounds)}
                for key in _REPORTED:
                    values = [r[key] for r in rounds if r[key] is not None]
                    entry[key] = {"median": _rnd(_median(values)),
                                  "spread": _rnd(max(values) - min(values)) if values else None,
                                  "rounds": [_rnd(v) for v in values]}
                per_state[str(state)] = entry
            diffs = {}
            for state in self.states[1:]:
                by_round_a = {r["round"]: r for r in self.data[name][repr(first)]}
                by_round_b = {r["round"]: r for r in self.data[name][repr(state)]}
                entry = {}
                for key in _REPORTED:
                    paired = [by_round_b[i][key] - by_round_a[i][key] for i in sorted(by_round_a)
                              if i in by_round_b and by_round_a[i][key] is not None
                              and by_round_b[i][key] is not None]
                    noise = max([per_state[str(s)][key]["spread"] or 0.0 for s in (first, state)])
                    median_diff = _median(paired)
                    diff_spread = (max(paired) - min(paired)) if paired else None
                    entry[key] = {
                        "median": _rnd(median_diff),
                        "rounds": [_rnd(v) for v in paired],
                        "spread": _rnd(diff_spread),
                        "noise": _rnd(noise),
                        "significant": _significant(paired),
                    }
                diffs["{} - {}".format(state, first)] = entry
            # Honest flags: a capped frame, an unmeasured render thread.
            flags = {}
            frames = [per_state[str(s)]["frame_ms"]["median"] for s in self.states]
            busiest = [max(per_state[str(s)][k]["median"] or 0.0 for k in ("game_ms", "gpu_ms", "render_ms",
                                                                             "rhi_ms")) for s in self.states]
            capped = [f is not None and b > 0 and f > 1.15 * b for f, b in zip(frames, busiest)]
            if any(capped):
                flags["frame_capped"] = True
                why = ("t.MaxFPS {}".format(_format_cvar(max_fps)) if max_fps else
                       "a frame limiter (r.VSync / r.VSyncEditor, the editor's or the display's limit)")
                warnings.append(
                    "{}: the frame ({} ms) is longer than its busiest thread / the GPU ({} ms): it is "
                    "held by {}, so frame_ms measures the cap, not the work. Compare gpu_ms, game_ms "
                    "and rhi_ms.".format(name, frames[0], _rnd(busiest[0]), why))
            render = [per_state[str(s)]["render_ms"]["median"] or 0.0 for s in self.states]
            gpu = [per_state[str(s)]["gpu_ms"]["median"] or 0.0 for s in self.states]
            if all(r < max(0.2, 0.05 * g) for r, g in zip(render, gpu)):
                flags["render_thread_unreliable"] = True
                warnings.append(
                    "{}: render_ms reads ~0 ({}): with an editor and a PIE window the Slate renderer "
                    "computes GRenderThreadTime per window and the last one drawn leaves ~0, so the "
                    "render thread is NOT measured here (a packaged single-window game reads it)."
                    .format(name, render))
            poses_out[name] = {"states": per_state, "diff": diffs, "flags": flags}
        if self.sampler_ms:
            warnings.append("the sampler (one GetFrameTimings call per frame) costs about {} ms of game "
                            "thread per frame in every state; it cancels in the differences"
                            .format(_rnd(_median(self.sampler_ms))))
        seen, unique = set(), []
        for w in warnings:
            if w not in seen:
                seen.add(w)
                unique.append(w)
        return {"done": True, "job": self.id, "states": [str(s) for s in self.states],
                "rounds": self.rounds, "seconds": self.seconds, "warmup_s": self.warmup_s,
                "resolution": list(self.resolution) if self.resolution else None,
                "environment": dict(self.environment), "calls": self.calls, "poses": poses_out,
                "warnings": unique}


def _significant(paired):
    """Whether paired per-round differences show a real change: at least three rounds, every round
    the same sign, and the median larger than the rounds' own spread. None with fewer rounds.

    The per-state spread ("noise") is NOT the yardstick: it holds the drift between rounds (another
    process taking the GPU for a while), which pairing a round's states cancels. Measured on a
    shared GPU: 100 % vs 200 % screen percentage paired +3.07 / +3.36 / +0.92 ms while the states
    themselves wandered 4 ms from round to round.
    """
    if len(paired) < 3:
        return None
    same_sign = all(v > 0 for v in paired) or all(v < 0 for v in paired)
    return bool(same_sign and abs(_median(paired)) > (max(paired) - min(paired)))


def _rnd(value, digits=3):
    return None if value is None else round(float(value), digits)


async def measure_ab(poses, set_state, states=("off", "on"), rounds: int = 3, seconds: float = 3.0,
                     resolution=(1920, 1080), *, warmup_s: float = 1.0, settle_s: float = 1.0,
                     budget_s: float = 40.0, job: Optional[str] = None, reset: bool = False,
                     world=None) -> dict:
    """Measure what a state change costs: GPU, game-thread (and render-thread) medians per pose for
    each state, alternated inside ONE PIE session, with spread and paired differences.

        def set_state(state):                       # sync or async; called with each entry of states
            unreal.SystemLibrary.execute_console_command(vibeue.game_world(),
                "r.Nanite {}".format(1 if state == "on" else 0))

        async with vibeue.pie_session(1280, 720):
            r = await vibeue.measure_ab({"summit": ((0, 0, 9000), 45, -20)}, set_state, job="nanite")
        r          # {"done": False, "job": "nanite", ...} -> send the same script again until done

    For every (round, pose): the pose camera moves there (as in capture_poses), the game settles
    settle_s, then each state in turn is applied with set_state(state), given warmup_s, and sampled
    for `seconds` with one PerfToolset.StatsToolset.GetFrameTimings reading per frame. Rounds
    alternate the order (ABBA for two states) so a slow drift cancels. resolution sets
    r.ScreenPercentage so the scene renders that many pixels (height matched) whatever the window
    size; None leaves it.

    The result, per pose: states[<state>][gpu_ms|game_ms|render_ms|rhi_ms|frame_ms] = {median of the
    per-round medians, spread (max - min of them), rounds}, and diff["<state> - <first>"][...] =
    {median of the paired per-round differences, their rounds and spread, noise (the larger state
    spread: drift between rounds, which the pairing cancels), significant (three or more rounds, all
    of one sign, |median| above their spread; None with fewer rounds)}; flags frame_capped /
    render_thread_unreliable with
    the reasons in warnings (see the notes above this function); environment (viewport, screen
    percentage, render resolution, t.MaxFPS, r.VSync). The sampler's own game-thread cost per frame is
    reported; it is the same in every state.

    Splitting: one call does as many (round, pose) units as fit in budget_s (at least one, each
    settle_s + len(states) * (warmup_s + seconds)), then returns {"done": False, "job", ...}; call
    again with job=<id> and the same arguments to continue (set_state is taken from the newest call).
    A finished job returns its result again; reset=True starts it over. job=None makes a new id.
    PIE may be stopped and restarted between calls (it is not compared across sessions: each pair
    of states is measured inside one unit).

    Restored at the end of EVERY call, after success, an exception or cancellation: set_state(states[0])
    (when any state was applied), r.ScreenPercentage, the view target (the pose camera is destroyed)
    and background throttling (off during the run). Raises PoseCaptureError when PIE is not running,
    RuntimeError when restoring the first state fails.
    """
    jobs = _measure_jobs()
    if job is None:
        job = "measure_ab_{}".format(int(time.time() * 1000) % 100000000)
    job = str(job)
    candidate = MeasureAB(job, poses, states, rounds, seconds, resolution, warmup_s, settle_s)
    existing = jobs.get(job)
    if existing is not None and not reset:
        if existing.signature() != candidate.signature():
            raise ValueError("measure_ab: job {!r} exists with other poses / states / rounds / seconds / "
                             "resolution; pass reset=True to start it over".format(job))
        runner = existing
    else:
        runner = candidate
        jobs[job] = runner
    return await runner.run(set_state, budget_s=budget_s, world=world)


def measure_ab_jobs() -> dict:
    """{job id: "done" or "<units done>/<units>"} for the measure_ab() jobs of this editor session."""
    return {k: ("done" if v.done else "{}/{}".format(v.next_unit, len(v.units)))
            for k, v in _measure_jobs().items()}


# --- Small API traps -------------------------------------------------------------------------

def mapping_context_priority(subsystem, ctx) -> Optional[int]:
    """The priority an Input Mapping Context is applied at, or None when it is not applied.

    EnhancedInputLocalPlayerSubsystem.has_mapping_context(ctx) in 5.8 Python returns the found
    PRIORITY (an int) or None: the C++ bool return becomes None-or-out-param. Priority 0 is common
    (IMC_Default), so `if subsystem.has_mapping_context(ctx):` reads an applied context as absent.
    Also tolerates a (bool, priority) tuple or a bare bool from other builds (True -> 0, priority
    unknown).

    Example:
        prio = vibeue.mapping_context_priority(eis, imc)
        print("applied" if prio is not None else "absent", prio)
    """
    if subsystem is None or ctx is None:
        return None
    try:
        found = subsystem.has_mapping_context(ctx)
    except Exception:
        return None
    if found is None or found is False:
        return None
    if found is True:
        return 0
    if isinstance(found, tuple):
        if not found or not found[0]:
            return None
        return int(found[1]) if len(found) > 1 else 0
    try:
        return int(found)
    except (TypeError, ValueError):
        return None


def hit_info(result) -> Optional[dict]:
    """A trace result as a dict of named fields, or None for a miss.

    unreal.HitResult has no readable attributes in Python (hit.actor, hit[9], unpacking and
    get_editor_property all raise), and a trace that hits nothing returns None, not a HitResult. This
    accepts None, a HitResult, or a tuple that holds one ((bool, HitResult), where a false bool is a
    miss, or line_trace_component's (location, normal, bone, HitResult)) and returns
    HitResult.to_dict() plus "actor" and "component" (the same objects as "hit_actor" and
    "hit_component"). "impact_point" is where the surface was touched; "location" is the centre of the
    swept shape at that moment (the same point for a line trace).

    Example:
        h = vibeue.hit_info(unreal.SystemLibrary.sphere_trace_single(world, a, b, 10.0, ...))
        if h: print(h["actor"].get_actor_label(), h["impact_point"])
    """
    if result is None or result is False:
        return None
    if isinstance(result, (tuple, list)):
        if result and result[0] is False:
            return None
        result = next((r for r in result if isinstance(r, unreal.HitResult)), None)
        if result is None:
            return None
    if not isinstance(result, unreal.HitResult):
        raise TypeError("hit_info: not a trace result: {}".format(type(result).__name__))
    info = dict(result.to_dict())
    info["actor"] = info.get("hit_actor")
    info["component"] = info.get("hit_component")
    return info


def line_trace(start, end, *, world=None, ignore=(), trace_complex: bool = True,
               channel=None) -> Optional[dict]:
    """One line trace in the editor world (or `world`): hit_info() of the result, None for a miss.

    channel defaults to TraceTypeQuery.ECC_VISIBILITY (TRACE_TYPE_QUERY1 is its deprecated alias).
    ignore is a list of actors to skip. trace_complex requests a complex (True) or simple (False)
    collision query; the mesh's Collision Complexity setting determines the geometry that answers
    it. A zero-width line can pass between two meshes at a seam: for a clearance or support check
    sweep a shape (SystemLibrary.sphere_trace_single) and read it with hit_info().

    Example:
        h = vibeue.line_trace(unreal.Vector(x, y, 500), unreal.Vector(x, y, -500))
        ground_z = h["impact_point"].z if h else None
    """
    world = world or unreal.get_editor_subsystem(unreal.UnrealEditorSubsystem).get_editor_world()
    if world is None:
        raise RuntimeError("line_trace: no editor world")
    channel = channel or unreal.TraceTypeQuery.ECC_VISIBILITY
    return hit_info(unreal.SystemLibrary.line_trace_single(
        world, start, end, channel, bool(trace_complex), list(ignore),
        unreal.DrawDebugTrace.NONE, True))


def _split_asset_path(path: str):
    """'/Game/UI/W_X' or '/Game/UI/W_X.W_X' -> ('/Game/UI/W_X', 'W_X')."""
    package, _, asset = path.partition(".")
    if not asset:
        asset = package.rsplit("/", 1)[-1]
    return package, asset


def canvas_slot(widget_bp_path: str, widget_name: str):
    """The DESIGN-TIME CanvasPanelSlot of a widget in a Widget Blueprint (or None).

    Loads `<pkg>.<Asset>:WidgetTree.<widget_name>`, the editable source tree. The asset also holds
    `<Asset>_C:WidgetTree`, the generated copy compile rebuilds: never edit that one.
    WidgetBlueprint has no Python widget_tree property, hence the object path.

    Example:
        slot = vibeue.canvas_slot("/Game/UI/W_PlayerHUD", "AmmoText")
        print(slot.get_anchors(), slot.get_offsets())
    """
    package, asset = _split_asset_path(widget_bp_path)
    widget = unreal.load_object(None, "{}.{}:WidgetTree.{}".format(package, asset, widget_name))
    if widget is None:
        return None
    slot = get_prop(widget, "slot")
    if slot is None:
        slot = getattr(widget, "slot", None)
    if slot is None or not isinstance(slot, unreal.CanvasPanelSlot):
        return None
    return slot


def _vec2(value):
    if isinstance(value, unreal.Vector2D):
        return value
    x, y = value
    return unreal.Vector2D(float(x), float(y))


def set_canvas_slot(widget_bp_path: str, widget_name: str, *, anchor_min=None, anchor_max=None,
                    offsets=None, alignment=None, auto_size: Optional[bool] = None) -> dict:
    """Edit a widget's design-time CanvasPanelSlot, then compile and save the Widget Blueprint.

    Only the given arguments change: anchor_min / anchor_max / alignment are (x, y) or Vector2D
    (the other anchor is kept), offsets is (left, top, right, bottom) or a Margin, auto_size a
    bool. Then BlueprintEditorLibrary.compile_blueprint(bp) and EditorAssetLibrary.save_asset(path,
    only_if_is_dirty=False). Returns {"applied": [...], "compiled": bool, "saved": bool, "error"}.

    For a single scalar, go through the engine: ObjectToolset.SetProperties on the slot object
    (WidgetService.set_property and its "Position X/Y" / "Anchor Min X/Y" slot aliases were removed
    on the 5-9 branch). Use this helper for whole anchors/offsets at once. It edits `<Asset>:WidgetTree` (the editable source),
    not `<Asset>_C:WidgetTree` (the generated copy).

    Example:
        print(vibeue.set_canvas_slot("/Game/UI/W_PlayerHUD", "AmmoText",
                                     anchor_min=(1, 1), anchor_max=(1, 1), alignment=(1, 1),
                                     offsets=(-40, -40, 200, 48)))
    """
    out = {"applied": [], "compiled": False, "saved": False, "error": ""}
    slot = canvas_slot(widget_bp_path, widget_name)
    if slot is None:
        out["error"] = "no CanvasPanelSlot for '{}' in {}".format(widget_name, widget_bp_path)
        return out
    try:
        slot.modify(True)
    except Exception:
        pass
    try:
        if anchor_min is not None or anchor_max is not None:
            anchors = slot.get_anchors()
            minimum = _vec2(anchor_min) if anchor_min is not None else anchors.minimum
            maximum = _vec2(anchor_max) if anchor_max is not None else anchors.maximum
            slot.set_anchors(unreal.Anchors(minimum=minimum, maximum=maximum))
            out["applied"].append("anchors")
        if offsets is not None:
            if not isinstance(offsets, unreal.Margin):
                left, top, right, bottom = offsets
                offsets = unreal.Margin(left=float(left), top=float(top),
                                        right=float(right), bottom=float(bottom))
            slot.set_offsets(offsets)
            out["applied"].append("offsets")
        if alignment is not None:
            slot.set_alignment(_vec2(alignment))
            out["applied"].append("alignment")
        if auto_size is not None:
            slot.set_auto_size(bool(auto_size))
            out["applied"].append("auto_size")
    except Exception as exc:
        out["error"] = str(exc)
        return out

    package, _ = _split_asset_path(widget_bp_path)
    bp = unreal.EditorAssetLibrary.load_asset(package)
    if bp is None:
        out["error"] = "could not load {}".format(package)
        return out
    try:
        unreal.BlueprintEditorLibrary.compile_blueprint(bp)
        out["compiled"] = True
    except Exception as exc:
        out["error"] = "compile failed: {}".format(exc)
        return out
    out["saved"] = bool(unreal.EditorAssetLibrary.save_asset(package, only_if_is_dirty=False))
    return out
