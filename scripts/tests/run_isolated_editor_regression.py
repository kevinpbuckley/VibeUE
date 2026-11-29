"""Live checks for scripts/run_isolated_editor.py (#720) against a real project. Starts six private editors.

    python scripts/tests/run_isolated_editor_regression.py --project C:/Host/Host.uproject [--priority idle]

Use a small host project with VibeUE, ModelContextProtocol and ToolsetRegistry enabled, never a project someone is
working in (the runs only read it, but they start full editors). Prints one PASS / FAIL line per check, exits 1 on any
failure. About four minutes on a blank UE 5.9 host.

Checks: a script with --args returns its result and its vibeue.report() (exit 0, Unicode intact); a second run makes no
pip install (no Intermediate/PipInstall in its UserDir, the shared pip folder unchanged); a script that raises returns
its traceback (exit 1); a hung editor is killed at --timeout with its log kept (exit 2); two runs at once get
different ports; a script that quits the editor itself counts as ok.
"""

import argparse
import json
import os
import shutil
import subprocess
import sys
import tempfile
import threading

HERE = os.path.dirname(os.path.abspath(__file__))
RUNNER = os.path.join(os.path.dirname(HERE), "run_isolated_editor.py")
sys.path.insert(0, os.path.dirname(HERE))
import vibeue_client  # noqa: E402

SCRIPTS = {
    "ok.py": (
        "import os\n"
        "import vibeue\n"
        "await asyncio.sleep(0.2)\n"
        "args = vibeue.run_args()\n"
        "vibeue.report({'args': args, 'pid': os.getpid(), 'text': '\\u2192 15\\u00b0'})\n"
        "{'args': args, 'world': unreal.get_editor_subsystem(unreal.UnrealEditorSubsystem).get_editor_world()"
        ".get_path_name()}\n"),
    "raise.py": (
        "import vibeue\n"
        "vibeue.report({'step': 'before the error'})\n"
        "def inner():\n"
        "    raise ValueError('deliberate failure')\n"
        "inner()\n"),
    "hang.py": (
        "import vibeue\n"
        "vibeue.report({'step': 'hanging the game thread'})\n"
        "n = 0\n"
        "while True:\n"
        "    n += 1\n"),
    "selfquit.py": (
        "import vibeue\n"
        "vibeue.report({'step': 'quitting'})\n"
        "unreal.SystemLibrary.quit_editor()\n"),
}

RESULTS = []


def check(name, expected, actual):
    ok = expected == actual
    RESULTS.append(ok)
    print("{} {}: expected {!r}, got {!r}".format("PASS" if ok else "FAIL", name, expected, actual))
    sys.stdout.flush()


def run(project, script, extra, folder):
    cmd = [sys.executable, "-I", RUNNER, "--project", project, "--script", os.path.join(folder, script)] + extra
    proc = subprocess.run(cmd, capture_output=True, timeout=1800)
    lines = [line for line in proc.stdout.decode("utf-8", "replace").splitlines() if line.strip()]
    try:
        result = json.loads(lines[-1])
    except (IndexError, ValueError):
        result = {"unparsed": proc.stdout.decode("utf-8", "replace")[-2000:],
                  "stderr": proc.stderr.decode("utf-8", "replace")[-2000:]}
    return proc.returncode, result


def folder_state(path):
    """(file count, total bytes) of a folder tree, (0, 0) when it does not exist. Not the mtimes: every editor
    start rewrites the pip folder's few listing files (pyreqs_plugins.list, merged_requirements.in, ...) with
    the same content; an install adds files and megabytes."""
    count, size = 0, 0
    for root, _, files in os.walk(path):
        for name in files:
            count += 1
            try:
                size += os.path.getsize(os.path.join(root, name))
            except OSError:
                pass
    return count, size


def main():
    vibeue_client.use_utf8_output()
    parser = argparse.ArgumentParser()
    parser.add_argument("--project", required=True)
    parser.add_argument("--priority", default="normal")
    parser.add_argument("--rhi", default="offscreen")
    args = parser.parse_args()
    common = ["--priority", args.priority, "--rhi", args.rhi]
    folder = tempfile.mkdtemp(prefix="isolated_runner_test_")
    for name, text in SCRIPTS.items():
        with open(os.path.join(folder, name), "w", encoding="utf-8") as handle:
            handle.write(text)

    # 1. A script with --args: its result and its report come back.
    code, first = run(args.project, "ok.py", common + ["--args", "a=1", "name=x y", "--timeout", "300"], folder)
    check("ok: exit code", 0, code)
    check("ok: status", "ok", first.get("status"))
    check("ok: result args", {"a": "1", "name": "x y"}, (first.get("result") or {}).get("args"))
    check("ok: report", ({"a": "1", "name": "x y"}, "\u2192 15\u00b0"),
          ((first.get("report") or {}).get("args"), (first.get("report") or {}).get("text")))
    check("ok: editor gone", False, vibeue_client.pid_alive(first.get("pid")))
    check("ok: UserDir deleted", False, os.path.isdir(os.path.join(first.get("run_dir", ""), "UserDir")))
    print("     timings {}".format(first.get("timings")))

    # 2. A second run makes no pip install: nothing in its UserDir, the shared pip folder untouched.
    pip_dir = first.get("pip_dir") or ""
    pip_before = folder_state(pip_dir)
    code, second = run(args.project, "ok.py", common + ["--keep-userdir", "--timeout", "300"], folder)
    userdir = os.path.join(second.get("run_dir", ""), "UserDir")
    check("second run: exit code", 0, code)
    check("second run: no PipInstall in its UserDir", False,
          os.path.isdir(os.path.join(userdir, "Intermediate", "PipInstall")))
    check("second run: pip folder the same files and bytes", pip_before, folder_state(pip_dir))
    print("     UserDir {} files after the run; pip folder {} files".format(folder_state(userdir)[0], pip_before[0]))
    shutil.rmtree(userdir, ignore_errors=True)

    # 3. A script that raises: exit 1 with its traceback, and the report written before the error.
    code, raised = run(args.project, "raise.py", common + ["--timeout", "300"], folder)
    check("raise: exit code", 1, code)
    check("raise: traceback", True, "ValueError" in raised.get("error", "") and "inner" in raised.get("error", ""))
    check("raise: report kept", {"step": "before the error"}, raised.get("report"))

    # 4. A hung editor: killed at --timeout, its log kept.
    code, hung = run(args.project, "hang.py", common + ["--timeout", "20"], folder)
    check("hang: exit code", 2, code)
    check("hang: editor killed", False, vibeue_client.pid_alive(hung.get("pid")))
    check("hang: log kept", True, os.path.isfile(hung.get("log", "")) and os.path.getsize(hung.get("log", "")) > 0)

    # 5. Two runs at once: different ports.
    both = {}

    def one(key):
        both[key] = run(args.project, "ok.py", common + ["--args", "run=" + key, "--timeout", "300"], folder)

    threads = [threading.Thread(target=one, args=(key,)) for key in ("A", "B")]
    for thread in threads:
        thread.start()
    for thread in threads:
        thread.join()
    check("parallel: exit codes", (0, 0), (both["A"][0], both["B"][0]))
    check("parallel: different ports", True, both["A"][1].get("port") != both["B"][1].get("port"))
    print("     ports {} and {}".format(both["A"][1].get("port"), both["B"][1].get("port")))

    # 6. A script that quits the editor itself (the reply is cancelled): ok.
    code, quit_run = run(args.project, "selfquit.py", common + ["--timeout", "120"], folder)
    check("self quit: exit code", 0, code)
    check("self quit: report", {"step": "quitting"}, quit_run.get("report"))

    shutil.rmtree(folder, ignore_errors=True)
    failed = RESULTS.count(False)
    print("{} passed, {} failed".format(RESULTS.count(True), failed))
    return 1 if failed else 0


if __name__ == "__main__":
    sys.exit(main())
