# Copyright Buckley Builds LLC 2026 All Rights Reserved.
"""Entry script of `run_isolated_editor.py --commandlet`: runs inside UnrealEditor-Cmd -run=pythonscript.

Do not run it yourself. It executes the script named by VIBEUE_RUN_SCRIPT under the execute_python contract
(unreal and asyncio already imported, top-level imports, top-level `await`, the final expression is the result)
and writes {"ok", "result", "error"} to VIBEUE_RUN_RESULT. It never raises, so the commandlet exits normally and
the runner reads the outcome from that file. There is no editor tick here: `await` runs plain asyncio (sleeps,
your own coroutines), not anything that waits for the engine to advance frames.
"""

import ast
import asyncio
import inspect
import json
import os
import time
import traceback

import unreal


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


def _run(script_path):
    with open(script_path, "r", encoding="utf-8-sig") as handle:
        source = handle.read()
    tree = ast.parse(source, filename=script_path)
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
