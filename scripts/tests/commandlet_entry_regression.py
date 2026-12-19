"""Checks for scripts/commandlet_entry.py: run_isolated_editor.py --commandlet refuses a script that execute_python
refuses before it runs (an import below the top level, a `from module import *`), with the same message, and runs
nothing of it; it does not apply execute_python's blocking-call rule.

    python scripts/tests/commandlet_entry_regression.py [--engine "C:/Program Files/Epic Games/UE_5.9"]
    python scripts/tests/commandlet_entry_regression.py --project C:/Host/Host.uproject [--priority below]

Offline (default, about a second): loads commandlet_entry.py with a stand-in `unreal` module and the engine's own
editor_toolset/toolsets/_script_ast.py (the module execute_python checks scripts with; --engine finds it), runs fixture
scripts through its main() and reads the result file it writes. Nested imports in def / async def / if / try / class /
with, `from module import *` (absolute and relative; a module-less `from . import *` is not checked, as in
execute_python), the line the engine reports first, a refused script's top-level code not running, a script's own
ValueError and a syntax error keeping their tracebacks, a `time.sleep(0)` that execute_python's blocking rule
(read from the engine's python_scripting.py) refuses still running, and the entry still running a script (with a
warning naming the import error) when the engine's module cannot be imported.

With --project (adds about eight minutes on a blank UE 5.9 host): every live fixture runs twice through
run_isolated_editor.py, in a private editor (-nullrhi; the script goes through execute_python over MCP) and with
--commandlet, side by side. Each refused fixture must come back with the same status, exit code and error text in both
modes and without its vibeue.report() (nothing ran). Use a disposable host project with VibeUE enabled. Prints one
PASS / FAIL line per check (and INFO lines), exits 1 on any failure.
"""

import argparse
import ast
import importlib.util
import json
import os
import subprocess
import sys
import tempfile
import threading
import types

HERE = os.path.dirname(os.path.abspath(__file__))
SCRIPTS_DIR = os.path.dirname(HERE)
ENTRY = os.path.join(SCRIPTS_DIR, "commandlet_entry.py")
RUNNER = os.path.join(SCRIPTS_DIR, "run_isolated_editor.py")
SCRIPT_AST = os.path.join("Engine", "Plugins", "Experimental", "Toolsets", "EditorToolset", "Content", "Python",
                          "editor_toolset", "toolsets", "_script_ast.py")
PYTHON_SCRIPTING = os.path.join(os.path.dirname(SCRIPT_AST), "python_scripting.py")
# Raised by the stand-in import of the engine's module (checker=False), so the warning must carry this text.
MISSING = "synthetic: the EditorToolset plugin is not enabled"
ENV_KEYS = ("VIBEUE_RUN_RESULT", "VIBEUE_RUN_SCRIPT", "VIBEUE_RUN_MARKER")

FAILURES = []
PASSES = []
RUNS = []


def check(name, expected, actual):
    if expected == actual:
        PASSES.append(name)
        print("PASS  " + name)
    else:
        FAILURES.append(name)
        print("FAIL  {}\n      expected {!r}\n      actual   {!r}".format(name, expected, actual))


def line_of(source, mark):
    """The 1-based line holding `mark`, so expected line numbers follow the fixture text."""
    return next(i for i, text in enumerate(source.split("\n"), 1) if mark in text)


def nested(source, mark="# <refused>"):
    return "ValueError: line {}: imports must be at the top level of the script.".format(line_of(source, mark))


def star(module):
    return "ValueError: 'from {} import *' is not permitted.".format(module)


# Refused before anything runs: (name, source, the error execute_python reports). Messages are the engine's
# (_script_ast.py), written out here; the engine check below confirms the engine still words them so.
NESTED = {
    "def": "import json\n\ndef helper():\n    import os  # <refused>\n    return os.sep\n\njson.dumps(1)\n",
    "async def": "async def helper():\n    from os import path  # <refused>\n    return path.sep\n\nawait helper()\n",
    "if": "import sys\nif sys.platform:\n    import json  # <refused>\n1\n",
    "try": "try:\n    import json  # <refused>\nexcept ImportError:\n    json = None\n1\n",
    "class": "class Holder:\n    import json  # <refused>\n\nHolder\n",
    "with": "import contextlib\nwith contextlib.nullcontext():\n    import json  # <refused>\n1\n",
}
# The engine walks the tree breadth-first and stops at the first nested import it meets: the shallow one at the end,
# not the deep one on line 3. A check that scanned line by line would report line 3.
FIRST_REFUSED = ("def outer():\n    def inner():\n        import os\n        return os.sep\n    return inner\n\n"
                 "if True:\n    import json  # <refused>\n1\n")
STARS = {
    "absolute star import": ("from os.path import *\njoin('a', 'b')\n", star("os.path")),
    "relative star import": ("from .sibling import *\n1\n", star("sibling")),
    "star import inside a function": ("def helper():\n    from os.path import *  # <refused>\n    return 1\n\n"
                                      "helper()\n", None),
}


class _MissingModule:
    """A sys.meta_path finder that makes importing the engine's module fail with MISSING."""

    def find_spec(self, name, path=None, target=None):
        if name == "editor_toolset.toolsets._script_ast":
            raise ImportError(MISSING)
        return None


def blocking_calls(engine):
    """The call names execute_python refuses as blocking: the engine's _BLOCKING_CALLS, read from its source (the
    module itself needs a running editor)."""
    with open(os.path.join(engine, PYTHON_SCRIPTING), "r", encoding="utf-8") as handle:
        tree = ast.parse(handle.read())
    names = set()
    for node in tree.body:
        if isinstance(node, ast.Assign) and any(getattr(t, "id", "") == "_BLOCKING_CALLS" for t in node.targets):
            for sub in ast.walk(node.value):
                if isinstance(sub, ast.Set):
                    names |= {c.value for c in sub.elts if isinstance(c, ast.Constant)}
    return names


def engine_blocking(script_ast, names, source):
    """The first call in `source` execute_python's blocking rule matches (as _find_blocking_call resolves it)."""
    tree = ast.parse(source)
    targets = script_ast.import_targets(tree, seed={"unreal": "unreal"})
    for node in ast.walk(tree):
        if isinstance(node, ast.Call):
            name = script_ast.resolve_call_name(node.func, targets)
            if name in names:
                return name, node.lineno
    return None


def stand_in_unreal(log):
    module = types.ModuleType("unreal")
    module.log = lambda text: log.append(("log", str(text)))
    module.log_warning = lambda text: log.append(("warning", str(text)))
    module.log_error = lambda text: log.append(("error", str(text)))
    return module


def load_entry(engine, log, checker=True):
    """Import commandlet_entry.py under a stand-in `unreal`, with the engine's _script_ast as
    editor_toolset.toolsets._script_ast (checker=True) or with that import failing (checker=False). Returns the
    module and the sys.modules entries to restore."""
    names = ("unreal", "editor_toolset", "editor_toolset.toolsets", "editor_toolset.toolsets._script_ast")
    saved = {name: sys.modules.get(name) for name in names}
    saved["<meta_path>"] = list(sys.meta_path)
    sys.modules["unreal"] = stand_in_unreal(log)
    package = types.ModuleType("editor_toolset")
    package.__path__ = []
    toolsets = types.ModuleType("editor_toolset.toolsets")
    toolsets.__path__ = []
    package.toolsets = toolsets
    sys.modules["editor_toolset"] = package
    sys.modules["editor_toolset.toolsets"] = toolsets
    if checker:
        spec = importlib.util.spec_from_file_location("editor_toolset.toolsets._script_ast",
                                                      os.path.join(engine, SCRIPT_AST))
        module = importlib.util.module_from_spec(spec)
        spec.loader.exec_module(module)
        toolsets._script_ast = module
        sys.modules["editor_toolset.toolsets._script_ast"] = module
    else:
        sys.modules.pop("editor_toolset.toolsets._script_ast", None)
        sys.meta_path.insert(0, _MissingModule())   # the import raises ImportError(MISSING)
    for key in ENV_KEYS:
        os.environ.pop(key, None)
    spec = importlib.util.spec_from_file_location("commandlet_entry_under_test", ENTRY)
    entry = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(entry)       # runs main() once with no script set: it only logs
    return entry, saved


def restore(saved):
    sys.meta_path[:] = saved.pop("<meta_path>")
    for name, module in saved.items():
        if module is None:
            sys.modules.pop(name, None)
        else:
            sys.modules[name] = module


def run_entry(entry, folder, name, source):
    """Run `source` through the entry's main() as the commandlet would; returns the payload it wrote."""
    RUNS.append(name)   # a new file pair per run: a run that writes no result cannot pass on an earlier one's
    script = os.path.join(folder, "{}_{}.py".format(name, len(RUNS)))
    result = os.path.join(folder, "{}_{}.json".format(name, len(RUNS)))
    with open(script, "w", encoding="utf-8") as handle:
        handle.write(source)
    os.environ["VIBEUE_RUN_SCRIPT"] = script
    os.environ["VIBEUE_RUN_RESULT"] = result
    try:
        entry.main()
    finally:
        for key in ENV_KEYS:
            os.environ.pop(key, None)
    with open(result, "r", encoding="utf-8") as handle:
        return json.load(handle)


def engine_message(script_ast, source):
    """What the engine's own pre-run checks raise for `source` (execute_python's order), or None."""
    tree = ast.parse(source)
    try:
        script_ast.assert_top_level_imports_only(tree)
        script_ast.import_targets(tree)
    except ValueError as exc:
        return "ValueError: {}".format(exc)
    return None


def offline(engine):
    path = os.path.join(engine, SCRIPT_AST)
    if not os.path.isfile(path):
        check("engine module found (pass --engine <UE root>)", True, path)
        return
    print("INFO  engine module " + path)
    log = []
    with tempfile.TemporaryDirectory(prefix="cmdlet_entry_") as folder:
        entry, saved = load_entry(engine, log)
        try:
            script_ast = sys.modules["editor_toolset.toolsets._script_ast"]
            refused = [(name, source, nested(source)) for name, source in NESTED.items()]
            refused.append(("first nested import the engine meets", FIRST_REFUSED, nested(FIRST_REFUSED)))
            for name, (source, message) in STARS.items():
                refused.append((name, source, message or nested(source)))
            for name, source, message in refused:
                check("engine: execute_python's check refuses " + name, message, engine_message(script_ast, source))
                out = run_entry(entry, folder, "refused", source)
                check("refused, same message: " + name, (False, None, message),
                      (out.get("ok"), out.get("result"), out.get("error")))

            ok_source = "import json\nfrom os import path\nawait asyncio.sleep(0)\njson.loads('[1, 2]') + [path.sep]\n"
            out = run_entry(entry, folder, "valid", ok_source)
            check("top-level imports, await and a final expression still run", (True, [1, 2, os.sep], ""),
                  (out.get("ok"), out.get("result"), out.get("error")))

            sentinel = os.path.join(folder, "ran.txt")
            effect = "open({!r}, 'w').close()\n".format(sentinel)
            out = run_entry(entry, folder, "control", effect + "1\n")
            check("control: the same top-level code runs when nothing is refused", (True, True),
                  (out.get("ok"), os.path.exists(sentinel)))
            os.remove(sentinel)
            source = effect + "def later():\n    import json  # <refused>\n    return json\n1\n"
            out = run_entry(entry, folder, "effect", source)
            check("a refused script runs none of its code (top-level code before the nested import)",
                  (False, nested(source), False), (out.get("ok"), out.get("error"), os.path.exists(sentinel)))

            own = "raise ValueError('line 1: imports must be at the top level of the script.')\n"
            out = run_entry(entry, folder, "own", own)
            error = out.get("error") or ""
            check("a script's own ValueError keeps its traceback", (False, True, True),
                  (out.get("ok"), error.startswith("Traceback"), error.rstrip().endswith(
                      "ValueError: line 1: imports must be at the top level of the script.")))
            out = run_entry(entry, folder, "syntax", "def broken(:\n    pass\n")
            check("a syntax error is still a SyntaxError traceback", (False, True),
                  (out.get("ok"), "SyntaxError" in (out.get("error") or "")))
            out = run_entry(entry, folder, "dotstar", "from . import *\n1\n")
            check("'from . import *' passes the engine's checks and fails on import, as in execute_python",
                  (False, None, True),
                  (out.get("ok"), engine_message(script_ast, "from . import *\n"),
                   "ImportError" in (out.get("error") or "")))
            sleep_source = "import time\ntime.sleep(0)  # <blocking>\n1\n"
            check("engine: execute_python's blocking rule matches a zero-duration time.sleep",
                  ("time.sleep", line_of(sleep_source, "# <blocking>")),
                  engine_blocking(script_ast, blocking_calls(engine), sleep_source))
            out = run_entry(entry, folder, "sleep0", sleep_source)
            check("a zero-duration time.sleep still runs (the blocking rule is not applied)", (True, 1, ""),
                  (out.get("ok"), out.get("result"), out.get("error")))
            check("no warning while the engine's module is there", [],
                  [text for kind, text in log if kind == "warning"])
            check("the entry logged no errors (every result file was written)", [],
                  [text for kind, text in log if kind == "error"])
        finally:
            restore(saved)

        del log[:]
        entry, saved = load_entry(engine, log, checker=False)
        try:
            out = run_entry(entry, folder, "unchecked", NESTED["def"])
            warnings = [text for kind, text in log if kind == "warning"]
            check("without the engine's module the script still runs", (True, '"1"'),
                  (out.get("ok"), json.dumps(out.get("result")) if out.get("ok") else out.get("error")))
            check("... and one warning says its imports were not checked, naming the import error", (1, True, True),
                  (len(warnings), any("not checked" in w for w in warnings),
                   any("ImportError: " + MISSING in w for w in warnings)))
        finally:
            restore(saved)


# --- live: private editor (execute_python over MCP) vs --commandlet ------------------------------------------------

LIVE = {
    "valid": "import json\nimport vibeue\nawait asyncio.sleep(0)\nvibeue.report({'step': 'ran'})\n"
             "json.loads('[1, 2]')\n",
    "nested_def": NESTED["def"],
    "nested_async": NESTED["async def"],
    "star": STARS["absolute star import"][0],
    "relative_star": STARS["relative star import"][0],
    "report_then_nested": "import vibeue\nvibeue.report({'step': 'ran'})\n\ndef later():\n"
                          "    import json  # <refused>\n    return json\n\nlater()\n",
    "dot_star": "from . import *\n1\n",
    "time_sleep": "import time\ntime.sleep(0)\n1\n",
}
# execute_python's blocking-call refusal (python_scripting.py _compile_repl), which the commandlet does not apply.
SLEEP_REFUSED = ("ValueError: line 2: 'time.sleep(...)' blocks for the full duration - use `await asyncio.sleep(...)`"
                 " instead.")
REFUSED = {"nested_def": nested(NESTED["def"]), "nested_async": nested(NESTED["async def"]),
           "star": STARS["absolute star import"][1], "relative_star": STARS["relative star import"][1],
           "report_then_nested": nested(LIVE["report_then_nested"])}


def run(project, script, extra):
    cmd = [sys.executable, "-I", RUNNER, "--project", project, "--script", script, "--timeout", "120"] + extra
    proc = subprocess.run(cmd, capture_output=True, timeout=1800)
    lines = [line for line in proc.stdout.decode("utf-8", "replace").splitlines() if line.strip()]
    try:
        return proc.returncode, json.loads(lines[-1])
    except (IndexError, ValueError):
        return proc.returncode, {"unparsed": proc.stdout.decode("utf-8", "replace")[-2000:],
                                 "stderr": proc.stderr.decode("utf-8", "replace")[-2000:]}


def live(project, priority, out_path):
    raw = {}
    with tempfile.TemporaryDirectory(prefix="cmdlet_parity_") as folder:
        for name, source in LIVE.items():
            script = os.path.join(folder, name + ".py")
            with open(script, "w", encoding="utf-8") as handle:
                handle.write(source)
            modes = {"editor": ["--rhi", "null", "--priority", priority],
                     "commandlet": ["--commandlet", "--priority", priority]}
            got = {}
            threads = [threading.Thread(target=lambda m=m, x=x: got.__setitem__(m, run(project, script, x)))
                       for m, x in modes.items()]
            for thread in threads:
                thread.start()
            for thread in threads:
                thread.join()
            raw[name] = {mode: {"exit": code, **{k: out.get(k) for k in ("status", "error", "result", "report",
                                                                           "run_dir", "unparsed", "stderr")}}
                         for mode, (code, out) in got.items()}
            print("INFO  {}: editor {} / commandlet {}".format(name, raw[name]["editor"]["status"],
                                                               raw[name]["commandlet"]["status"]))
    if out_path:
        with open(out_path, "w", encoding="utf-8") as handle:
            json.dump(raw, handle, indent=1)

    def shape(mode, name):
        r = raw[name][mode]
        return r["exit"], r["status"], r["error"], r["report"]

    ed, cm = raw["valid"]["editor"], raw["valid"]["commandlet"]
    check("live valid: ok in both modes, same result and report", ((0, [1, 2], {"step": "ran"}),) * 2,
          ((ed["exit"], ed["result"], ed["report"]), (cm["exit"], cm["result"], cm["report"])))
    for name, message in REFUSED.items():
        check("engine: the editor refuses {} with execute_python's message, nothing ran".format(name),
              (1, "script_error", message, None), shape("editor", name))
        check("parity {}: commandlet = editor (exit, status, error, no report)".format(name),
              shape("editor", name), shape("commandlet", name))
    ed, cm = raw["dot_star"]["editor"], raw["dot_star"]["commandlet"]
    # Not refused by the checks in either mode: both run it and fail on the import. A runtime error's text is
    # formatted differently by the two modes (execute_python leads with it, the commandlet gives a traceback).
    message = "ImportError: attempted relative import with no known parent package"
    check("parity dot_star: both run it and fail on the import", ((1, "script_error", True),) * 2,
          tuple((r["exit"], r["status"], message in (r["error"] or "")) for r in (ed, cm)))
    check("engine: the editor refuses time.sleep(0) as a blocking call, nothing ran",
          (1, "script_error", SLEEP_REFUSED, None), shape("editor", "time_sleep"))
    cm = raw["time_sleep"]["commandlet"]
    check("commandlet runs time.sleep(0) (the blocking rule is not applied)", (0, "ok", "", 1),
          (cm["exit"], cm["status"], cm["error"], cm["result"]))


def main():
    parser = argparse.ArgumentParser(description=__doc__.split("\n")[0])
    parser.add_argument("--engine", default=os.path.join("C:" + os.sep, "Program Files", "Epic Games", "UE_5.9"),
                        help="engine root (the folder that holds Engine/)")
    parser.add_argument("--project", help="host .uproject: also run the live editor vs commandlet parity checks")
    parser.add_argument("--priority", choices=("normal", "below", "idle"), default="below")
    parser.add_argument("--live-out", help="write the live runs' raw outcomes to this JSON file")
    args = parser.parse_args()
    print("INFO  python {} | {}".format(sys.version.split()[0], " ".join([os.path.basename(__file__)] + sys.argv[1:])))
    offline(args.engine)
    if args.project:
        live(args.project, args.priority, args.live_out)
    print("{} passed, {} failed".format(len(PASSES), len(FAILURES)))
    return 1 if FAILURES else 0


if __name__ == "__main__":
    sys.exit(main())
