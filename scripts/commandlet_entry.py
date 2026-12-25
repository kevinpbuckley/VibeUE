# Copyright Buckley Builds LLC 2026 All Rights Reserved.
"""Entry script of `run_isolated_editor.py --commandlet`: runs inside UnrealEditor-Cmd -run=pythonscript.

Do not run it yourself. It executes the script named by VIBEUE_RUN_SCRIPT under the execute_python contract
(unreal and asyncio already imported, top-level imports, top-level `await`, the final expression is the result)
and writes {"ok", "result", "error"} to VIBEUE_RUN_RESULT. It never raises, so the commandlet exits normally and
the runner reads the outcome from that file. There is no editor tick here: `await` runs plain asyncio (sleeps,
your own coroutines), not anything that waits for the engine to advance frames.

Like execute_python, it refuses a script before running any of it when the script has an import below its top
level or a `from module import *`. The checks are the engine's own (editor_toolset's _script_ast, in
execute_python's order), so for a script file the "error" is execute_python's, e.g. "ValueError: line 4: imports
must be at the top level of the script.". Neither checks a module-less `from . import *`; it fails when it runs.
If editor_toolset cannot be imported, the script runs unchecked and a warning names the import error.
execute_python's refusal of calls that block the game thread (time.sleep, subprocess.run, ...) is not applied: a
commandlet has no editor frames to hold up.
"""

import ast
import asyncio
import inspect
import json
import os
import time
import traceback

import unreal

try:   # the module execute_python checks scripts with (EditorToolset plugin)
    from editor_toolset.toolsets import _script_ast
    _SCRIPT_AST_ERROR = ""
except ImportError as _exc:
    _script_ast = None
    _SCRIPT_AST_ERROR = "{}: {}".format(type(_exc).__name__, _exc)
    del _exc


class _Refused(Exception):
    """The script was refused before it ran; the message is the "error" as execute_python reports it."""


def _json_ready(value):
    try:
        json.dumps(value)
        return value
    except (TypeError, ValueError):
        pass
    try:
        import vibeue
        return vibeue._json_safe(value)
    except Exception:  # noqa: BLE001 (any failure: fall back to text)
        return str(value)


def _write(path, payload):
    folder = os.path.dirname(path)
    if folder:
        os.makedirs(folder, exist_ok=True)
    temp = "{}.{}.tmp".format(path, os.getpid())
    with open(temp, "w", encoding="utf-8") as handle:
        json.dump(payload, handle, indent=1)
    os.replace(temp, path)


def _user_traceback(exc):
    """The traceback without this file's own frames, so it reads as the script's (as execute_python's does)."""
    here = os.path.normcase(os.path.abspath(__file__))
    tb = traceback.TracebackException.from_exception(exc)
    frames = [f for f in tb.stack if os.path.normcase(os.path.abspath(f.filename)) != here]
    if frames and len(frames) != len(tb.stack):
        tb.stack = traceback.StackSummary.from_list(frames)
    return "".join(tb.format())


def _check(tree):
    """Raise _Refused for what execute_python refuses before running a script: an import below the top level, then a
    `from module import *` (the engine's functions, in execute_python's order, so the same message names the same
    line). Without the engine's module, log a warning with the import error and check nothing."""
    if _script_ast is None:
        unreal.log_warning("VibeUE commandlet entry: editor_toolset is not available ({}), so the script's imports "
                           "are not checked as execute_python checks them".format(_SCRIPT_AST_ERROR))
        return
    try:
        _script_ast.assert_top_level_imports_only(tree)
        _script_ast.import_targets(tree)
    except ValueError as exc:
        raise _Refused("ValueError: {}".format(exc)) from None


def _run(script_path):
    with open(script_path, "r", encoding="utf-8-sig") as handle:
        source = handle.read()
    tree = ast.parse(source, filename=script_path)
    _check(tree)
    last = None
    if tree.body and isinstance(tree.body[-1], ast.Expr):
        last = ast.Expression(tree.body.pop().value)
    flags = ast.PyCF_ALLOW_TOP_LEVEL_AWAIT
    namespace = {"__name__": "__main__", "__file__": script_path, "unreal": unreal, "asyncio": asyncio}
    loop = asyncio.new_event_loop()
    try:
        asyncio.set_event_loop(loop)
        outcome = eval(compile(tree, script_path, "exec", flags=flags), namespace)  # noqa: S307 (the user's script)
        if inspect.iscoroutine(outcome):
            loop.run_until_complete(outcome)
        if last is None:
            return None
        value = eval(compile(last, script_path, "eval", flags=flags), namespace)  # noqa: S307
        if inspect.iscoroutine(value):
            value = loop.run_until_complete(value)
        return value
    finally:
        asyncio.set_event_loop(None)
        loop.close()


def main():
    result_path = os.environ.get("VIBEUE_RUN_RESULT", "")
    script_path = os.environ.get("VIBEUE_RUN_SCRIPT", "")
    payload = {"ok": False, "result": None, "error": "", "script_s": None}
    marker = os.environ.get("VIBEUE_RUN_MARKER", "")
    if marker:   # bounds the script's part of the log, where the runner looks for save failures
        unreal.log("{} script start".format(marker))
    started = time.monotonic()
    try:
        if not result_path or not script_path:
            raise RuntimeError("VIBEUE_RUN_RESULT and VIBEUE_RUN_SCRIPT must be set (run it through "
                               "run_isolated_editor.py --commandlet)")
        payload["result"] = _json_ready(_run(script_path))
        payload["ok"] = True
    except _Refused as exc:
        payload["error"] = str(exc)
    except BaseException as exc:  # noqa: BLE001 (SystemExit too: the runner reports it, the commandlet still exits)
        payload["error"] = _user_traceback(exc)
    payload["script_s"] = round(time.monotonic() - started, 1)
    if marker:
        unreal.log("{} script end".format(marker))
    if result_path:
        try:
            _write(result_path, payload)
        except Exception:  # noqa: BLE001
            unreal.log_error("VibeUE commandlet entry: could not write {}:\n{}".format(result_path,
                                                                                       traceback.format_exc()))
    unreal.log("VibeUE commandlet entry: script {} ({} s)".format("ok" if payload["ok"] else "raised",
                                                                    payload["script_s"]))


main()
