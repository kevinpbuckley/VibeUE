"""Live checks for scripts/run_isolated_editor.py (#720) against a real project. Starts six private editors.

    python scripts/tests/run_isolated_editor_regression.py --project C:/Host/Host.uproject [--priority idle]

Use a small host project with VibeUE, ModelContextProtocol and ToolsetRegistry enabled, never a project someone is
working in: the runs start full editors, and the save checks create, block and delete a test asset under
/Game/VibeUETests (a writable, disposable host; a save run that times out or crashes can leave its RunnerSave_*
folder there, possibly read-only). Prints one PASS / FAIL line per check, exits 1 on any
failure. About four minutes on a blank UE 5.9 host.

Checks: a script with --args returns its result and its vibeue.report() (exit 0, Unicode intact); a second run makes no
pip install (no Intermediate/PipInstall in its UserDir, the shared pip folder unchanged); a script that raises returns
its traceback (exit 1); a hung editor is killed at --timeout with its log kept (exit 2); two runs at once get
different ports; a script that quits the editor itself counts as ok. Then --commandlet (also alone with
--commandlet-only): the result, --args and report come back with VibeUE's toolsets registered and exec_tool working,
a raise returns only the script's traceback, a hang is killed, --map is a usage error.

Save failures: a script that saves a read-only (or, in --commandlet on Windows, locked) asset without checking the
bool still exits 0, and "save_failures" lists the engine's LogSavePackage lines for it, from the script's own part of
the log; with --strict-saves the same run is a script_error (exit 1); a clean save lists none. The log-scan rules
(scope markers, which lines count) are checked first on a fixed text, with no editor (alone: --scan-only).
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
    "cmdlet_ok.py": (
        "import os\n"
        "import vibeue\n"
        "await asyncio.sleep(0.2)\n"
        "args = vibeue.run_args()\n"
        "vibeue.report({'args': args, 'text': '\\u2192 15\\u00b0'})\n"
        "names = vibeue.list_toolset_names()\n"
        "env = vibeue.exec_tool('VibeUE.WorkflowService', 'GetEnvironment')\n"
        "{'args': args, 'vibeue_toolsets': len([n for n in names if n.startswith('VibeUE.')]),\n"
        " 'service': bool(unreal.WorkflowService.get_environment()), 'exec_tool': 'projectFile' in str(env)}\n"),
    # Saves an asset, blocks its file (block=readonly|lock|none), edits and saves it again WITHOUT checking the
    # bool, as an unchecked script would, then removes it. The script itself returns normally.
    "savefail.py": (
        "import ctypes, os, stat, uuid\n"
        "import vibeue\n"
        "block = vibeue.run_args().get('block', 'readonly')\n"
        "folder = '/Game/VibeUETests/RunnerSave_' + uuid.uuid4().hex[:8]\n"
        "path = folder + '/PM_Save'\n"
        "content = unreal.Paths.convert_relative_path_to_full(unreal.Paths.project_content_dir())\n"
        "filename = os.path.join(content, folder[len('/Game/'):], 'PM_Save.uasset')\n"
        "handle = None\n"
        "out = {'block': block}\n"
        "try:\n"
        "    tools = unreal.AssetToolsHelpers.get_asset_tools()\n"
        "    asset = tools.create_asset('PM_Save', folder, unreal.PhysicalMaterial,\n"
        "                               unreal.PhysicalMaterialFactoryNew())\n"
        "    out['first'] = unreal.EditorAssetLibrary.save_asset(path, only_if_is_dirty=False)\n"
        "    if block == 'readonly':\n"
        "        os.chmod(filename, stat.S_IREAD)\n"
        "    elif block == 'lock':\n"
        "        kernel32 = ctypes.WinDLL('kernel32', use_last_error=True)\n"
        "        kernel32.CreateFileW.restype = ctypes.c_void_p\n"
        "        handle = kernel32.CreateFileW(filename, 0x80000000, 0, None, 3, 0x80, None)   # read, no sharing\n"
        "        out['locked'] = handle not in (None, ctypes.c_void_p(-1).value)\n"
        "    asset.set_editor_property('friction', 0.37)\n"
        "    out['second'] = unreal.EditorAssetLibrary.save_asset(path, only_if_is_dirty=False)   # unchecked\n"
        "finally:\n"
        "    if handle not in (None, ctypes.c_void_p(-1).value):\n"
        "        kernel32.CloseHandle(ctypes.c_void_p(handle))\n"
        "    if os.path.exists(filename):\n"
        "        os.chmod(filename, stat.S_IREAD | stat.S_IWRITE)\n"
        "    out['removed'] = unreal.EditorAssetLibrary.delete_directory(folder) and not os.path.exists(filename)\n"
        "out\n"),
}

# A log as the runner reads it: scope markers around this run's script, and the lines that count.
_SCAN_LOG = (
    "[2026.01.01-00.00.00:000][  0]LogSavePackage: Error: Error saving 'D:/P/Content/Startup.uasset'\n"
    "[2026.01.01-00.00.01:000][  1]LogPython: VibeUE run other-run script start\n"
    "[2026.01.01-00.00.02:000][  2]LogPython: VibeUE run RUNID script start\n"
    "[2026.01.01-00.00.03:000][  3]LogFileManager: Warning: MoveFile was unable to move 'a.tmp' to 'a' "
    "(Error Code 32), retrying in .5s...\n"
    "[2026.01.01-00.00.03:500][  3]LogFileManager: Warning: MoveFile recovered during retry!\n"
    "[2026.01.01-00.00.04:000][  4]LogSavePackage: Error: Cannot remove 'D:/P/Content/A.uasset' as it is read only!\n"
    "[2026.01.01-00.00.04:000][  4]LogSavePackage: Error: Error saving 'D:/P/Content/A.uasset'\n"
    "[2026.01.01-00.00.04:000][  4]EditorErrors: Warning: Error saving 'D:/P/Content/A.uasset'\n"
    "[2026.01.01-00.00.05:000][  5]LogSavePackage: Warning: Error saving 'D:/P/Content/B.uasset'\n"
    "[2026.01.01-00.00.05:000][  5]LogSavePackage: Display: Saving 'D:/P/Content/C.uasset'\n"
    "[2026.01.01-00.00.05:000][  5]LogBlueprint: Error: an unrelated error\n"
    "[2026.01.01-00.00.06:000][  6]LogPython: VibeUE run RUNID script end\n"
    "[2026.01.01-00.00.07:000][  7]LogSavePackage: Error: Error saving 'D:/P/Content/Z.uasset'\n")
_SCAN_EXPECTED = ["LogSavePackage: Error: Cannot remove 'D:/P/Content/A.uasset' as it is read only!",
                  "LogSavePackage: Error: Error saving 'D:/P/Content/A.uasset'",
                  "LogSavePackage: Warning: Error saving 'D:/P/Content/B.uasset'"]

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


def scan_checks():
    """The log scan alone, on a fixed text: no editor."""
    try:
        import run_isolated_editor as runner
        scan = runner.save_failures_in_log
    except (ImportError, AttributeError) as exc:
        check("log scan: runner has save_failures_in_log", "present", repr(exc))
        return
    check("log scan: only LogSavePackage failures between this run's markers", _SCAN_EXPECTED,
          scan(_SCAN_LOG, "VibeUE run RUNID"))
    no_end = _SCAN_LOG.split("[2026.01.01-00.00.06")[0] + "[2026.01.01-00.00.09:000][  9]LogSavePackage: Error: late\n"
    check("log scan: no end marker (the script quit the editor) reads to the end",
          _SCAN_EXPECTED + ["LogSavePackage: Error: late"], scan(no_end, "VibeUE run RUNID"))
    check("log scan: no start marker is unknown (None), not clean", None, scan(_SCAN_LOG, "VibeUE run MISSING"))
    early_end = _SCAN_LOG.replace("[  3]LogFileManager", "[  2]LogPython: VibeUE run RUNID script end soon\n"
                                  "[2026.01.01-00.00.03:000][  3]LogFileManager")
    check("log scan: marker text inside another message is not a marker", _SCAN_EXPECTED,
          scan(early_end, "VibeUE run RUNID"))
    inner = _SCAN_LOG.replace("[  5]LogBlueprint: Error: an unrelated error\n",
                              "[  5]LogPython: a message over two lines\nLogSavePackage: Error: quoted, not logged\n")
    check("log scan: an unstamped line inside a stamped log is not a record", _SCAN_EXPECTED,
          scan(inner, "VibeUE run RUNID"))
    bare = "\n".join(line.split("]", 2)[-1].split(": ", 1)[-1] for line in _SCAN_LOG.splitlines())
    check("log scan: log categories switched off is unknown (None), not clean", None, scan(bare, "VibeUE run RUNID"))
    fake_end = _SCAN_LOG.replace("[  3]LogFileManager", "[  2]LogPython: a message over two lines\n"
                                 "LogPython: VibeUE run RUNID script end\n[2026.01.01-00.00.03:000][  3]LogFileManager")
    check("log scan: an unstamped end marker inside a stamped log does not end the scan", _SCAN_EXPECTED,
          scan(fake_end, "VibeUE run RUNID"))


def save_checks(project, extra, folder, label, block):
    """An unchecked failed save: exit 0 with the failure listed; --strict-saves fails the run; a clean save lists
    none."""
    code, out = run(project, "savefail.py", extra + ["--args", "block=" + block, "--timeout", "300"], folder)
    result = out.get("result") or {}
    failures = out.get("save_failures")
    check(label + " engine: the unchecked save returned False and the script returned (exit 0)",
          (0, True, False), (code, result.get("first"), result.get("second")))
    check(label + ": test asset removed", True, result.get("removed"))
    if block == "lock":
        check(label + ": the file was held open", True, result.get("locked"))
    check(label + ": save_failures lists the asset's LogSavePackage lines", True,
          bool(failures) and all(line.startswith("LogSavePackage:") and "PM_Save" in line for line in failures))
    code, strict = run(project, "savefail.py", extra + ["--args", "block=" + block, "--strict-saves",
                                                        "--timeout", "300"], folder)
    check(label + " --strict-saves: script_error, exit 1", (1, "script_error"), (code, strict.get("status")))
    check(label + " --strict-saves: the error names the failed save", True, "PM_Save" in (strict.get("error") or ""))
    check(label + " --strict-saves: test asset removed", True, (strict.get("result") or {}).get("removed"))
    code, clean = run(project, "savefail.py", extra + ["--args", "block=none", "--strict-saves", "--timeout", "300"],
                      folder)
    check(label + " clean save: ok under --strict-saves, save_failures empty", (0, True, []),
          (code, (clean.get("result") or {}).get("second"), clean.get("save_failures")))
    check(label + " clean save: test asset removed", True, (clean.get("result") or {}).get("removed"))


def commandlet_checks(project, priority, folder):
    """--commandlet: the same contract in UnrealEditor-Cmd -run=pythonscript, VibeUE's toolsets registered."""
    common = ["--commandlet", "--priority", priority]
    code, ok = run(project, "cmdlet_ok.py", common + ["--args", "a=1", "name=x y", "--timeout", "300"], folder)
    result = ok.get("result") or {}
    check("commandlet ok: exit code", 0, code)
    check("commandlet ok: mode and port", ("commandlet", None), (ok.get("mode"), ok.get("port")))
    check("commandlet ok: result args", {"a": "1", "name": "x y"}, result.get("args"))
    check("commandlet ok: report", "→ 15°", (ok.get("report") or {}).get("text"))
    check("commandlet ok: VibeUE toolsets registered", True, (result.get("vibeue_toolsets") or 0) > 0)
    check("commandlet ok: service and exec_tool", (True, True), (result.get("service"), result.get("exec_tool")))
    check("commandlet ok: process gone", False, vibeue_client.pid_alive(ok.get("pid")))
    print("     timings {}".format(ok.get("timings")))

    code, raised = run(project, "raise.py", common + ["--timeout", "300"], folder)
    error = raised.get("error", "")
    check("commandlet raise: exit code", 1, code)
    check("commandlet raise: traceback is the script's", (True, False),
          ("ValueError" in error and "inner" in error, "commandlet_entry" in error))
    check("commandlet raise: report kept", {"step": "before the error"}, raised.get("report"))

    code, hung = run(project, "hang.py", common + ["--start-timeout", "120", "--timeout", "20"], folder)
    check("commandlet hang: exit code", 2, code)
    check("commandlet hang: process killed", False, vibeue_client.pid_alive(hung.get("pid")))

    code, _ = run(project, "ok.py", common + ["--map", "/Game/Nothing"], folder)
    check("commandlet --map: usage error", 64, code)

    save_checks(project, common, folder, "commandlet save (read-only)", "readonly")
    if os.name == "nt":
        save_checks(project, common, folder, "commandlet save (file held open without sharing)", "lock")


def main():
    vibeue_client.use_utf8_output()
    parser = argparse.ArgumentParser()
    parser.add_argument("--project")
    parser.add_argument("--priority", default="normal")
    parser.add_argument("--rhi", default="offscreen")
    only = parser.add_mutually_exclusive_group()
    only.add_argument("--scan-only", action="store_true", help="only the offline log-scan checks (no editor)")
    only.add_argument("--commandlet-only", action="store_true",
                        help="only the --commandlet checks (no editor is started; under a minute when warm)")
    args = parser.parse_args()
    if not args.project and not args.scan_only:
        parser.error("--project is required (except with --scan-only)")
    common = ["--priority", args.priority, "--rhi", args.rhi]
    folder = tempfile.mkdtemp(prefix="isolated_runner_test_")
    for name, text in SCRIPTS.items():
        with open(os.path.join(folder, name), "w", encoding="utf-8") as handle:
            handle.write(text)
    scan_checks()
    if args.scan_only or args.commandlet_only:
        if args.commandlet_only:
            commandlet_checks(args.project, args.priority, folder)
        shutil.rmtree(folder, ignore_errors=True)
        failed = RESULTS.count(False)
        print("{} passed, {} failed".format(RESULTS.count(True), failed))
        return 1 if failed else 0

    # 1. A script with --args: its result and its report come back.
    code, first = run(args.project, "ok.py", common + ["--args", "a=1", "name=x y", "--timeout", "300"], folder)
    check("ok: exit code", 0, code)
    check("ok: status", "ok", first.get("status"))
    check("ok: result args", {"a": "1", "name": "x y"}, (first.get("result") or {}).get("args"))
    check("ok: report", ({"a": "1", "name": "x y"}, "\u2192 15\u00b0"),
          ((first.get("report") or {}).get("args"), (first.get("report") or {}).get("text")))
    check("ok: editor gone", False, vibeue_client.pid_alive(first.get("pid")))
    check("ok: UserDir deleted", False, os.path.isdir(os.path.join(first.get("run_dir", ""), "UserDir")))
    check("ok: no save failures", [], first.get("save_failures"))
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

    # 7. A save that fails while the script returns normally.
    save_checks(args.project, common, folder, "editor save (read-only)", "readonly")

    # 8. --commandlet: the same script contract with no editor.
    commandlet_checks(args.project, args.priority, folder)

    shutil.rmtree(folder, ignore_errors=True)
    failed = RESULTS.count(False)
    print("{} passed, {} failed".format(RESULTS.count(True), failed))
    return 1 if failed else 0


if __name__ == "__main__":
    sys.exit(main())
