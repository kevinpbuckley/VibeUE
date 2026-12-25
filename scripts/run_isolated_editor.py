#!/usr/bin/env python3
# Copyright Buckley Builds LLC 2026 All Rights Reserved.
"""Run one Python script in a private, headless Unreal Editor and get its result back (UE 5.9, #720).

Standard library only; runs under the engine's own python.exe
(<Engine>/Binaries/ThirdParty/Python3/3.13/Win64/python.exe on UE 5.9.0, Python3/Win64/python.exe
on the 5.9 previews) as well as any Python 3.9+.

    python run_isolated_editor.py --project C:/Proj/Proj.uproject --script check.py
           [--map /Game/Maps/Test] [--args key=value ...] [--timeout 600] [--port auto]
           [--keep-userdir] [--rhi offscreen|null] [--priority normal|below|idle]
           [--max-private-gb 24] [--max-stall 120]
    python run_isolated_editor.py --project C:/Proj --exec "unreal.SystemLibrary.get_engine_version()"
    python run_isolated_editor.py --project C:/Proj --gc 24       remove finished runs older than 24 hours

What a run does:
1. Makes a run folder, <project>/Saved/VibeUE/IsolatedRuns/<stamp>-<id>/ (--runs-dir moves it), with a private
   -UserDir inside it, so the run's Saved/ and Intermediate/ never touch the project's or another run's.
2. Picks a free MCP port (--port auto, the default): from --port-range, never 8000 (the default editor port) nor
   any port in --avoid-ports, nor one that answers a connection or that another run of this script holds (a
   lock file under <runs-dir>/_ports, released at the end), so parallel runs get different ports.
3. Starts UnrealEditor.exe <project> [map] -unattended -nosplash -NoLiveCoding -NoCompile -RenderOffscreen
   -nosound -ModelContextProtocolStartServer -ModelContextProtocolPort=<port> -UserDir=<run>/UserDir
   -abslog=<run>/editor.log, with pip's install on startup and the recovery hub switched off by -ini overrides.
4. Waits for VibeUE's readiness signal (<UserDir>/Saved/VibeUE/Signals/editor-<pid>-true.json with
   mcpListening, and the requested map open), then sends the script through execute_python over MCP, so
   it runs under the usual contract: top-level imports, top-level `await`, the final expression is the
   result. In the script, `vibeue.run_args()` is the --args dict and `vibeue.report(obj)` writes the run's
   report (atomically: temp file, then rename). --args values arrive as given, and the engine makes its own
   Binaries folder (e.g. Engine/Binaries/Win64) the working directory at start-up, so a relative path in them
   resolves there, not in your folder: pass absolute paths (--script itself is made absolute for you).
5. Asks the editor to quit (vibeue.quit_editor(discard=True): a private editor's unsaved packages are
   thrown away; save what you need in the script), kills it if it does not go within --quit-wait seconds,
   copies any crash folder into the run folder, and deletes the UserDir unless --keep-userdir.
6. Prints ONE JSON line on stdout: {"status", "exit_code", "result", "report", "error", "run_dir", "log",
   "save_failures", "log_errors", "port", "pid", "timings", ...}. Progress goes to stderr.

Save failures: a failed save does not raise. unreal.EditorAssetLibrary.save_asset and friends return False and
the engine logs the reason, so a script that ignores the bool returns normally. After the editor exits, the
runner reads the part of editor.log between the markers it logged around the script ("VibeUE run <id> script
start" / "end"; to the end of the log when there is no end marker: the script quit the editor, or a timeout or
interrupt) and lists in "save_failures" each LogSavePackage error there, plus its warnings that report a failed
write ("Error saving ...", "Failed to move ..."), not its diagnostics. These cover failed writes (read-only or
locked file, move, serialization); a save the engine refuses before writing (package not allowed to save, only
partly loaded, asset not found, or failing validation such as an illegal reference) is not logged under
LogSavePackage and not listed: check the bool for those.
[] = none listed; null = not checked (markers missing, start marker not logged, log unreadable, editor still
running; the reason is in "notes"). With --strict-saves an otherwise ok run with save failures, or unchecked,
is a script_error (exit 1). Saves made outside the script (start-up, the discard-quit) are not counted.

Log errors: a run can end ok while the engine logged errors, before the script (a --map whose references are broken)
or during it (a load that failed). Once the editor has exited, "log_errors" counts the error records in the whole
editor.log: every record at Error verbosity ("<Category>: Error: ..."), and every LoadErrors record at any
verbosity, since the engine reports a missing or unloadable reference there at Error, Warning or Info level (a map
whose mesh file is gone logs an Info line: "a dependent package ... was not available"). Not counted: the English
Log-verbosity LoadErrors lines a commandlet's message log writes at every map load or new map ("New Page: ...",
"Set Current Page: ...", "Notify: ...", "Open Log"), and the toolset-not-found error that the runner's own first
call can cause before the script (the Python toolset registers late). The page-line skip recognises English lines
only (FBasicMessageLog localises them via LOCTEXT): pass --extra=-language=en for --strict-log-errors commandlets
on non-English locales. A save failure's LogSavePackage errors are counted; its warnings that report a failed write
are only in save_failures. {"count", "before_script", "script", "after_script" (by the script markers; null when
the start marker is missing), "lines" (the first 20 distinct records, without the [time][frame] prefix),
"lines_omitted"}; null = not read (log unreadable, editor still running; the reason is in "notes"). The exit code
does not change. With --strict-log-errors an otherwise ok run is a script_error (exit 1) when its log has an error
record before the script's end marker (those records in "error"), or when that is unknown (the log not read, no
start marker: the reason in "error"). Records after the end marker never fail it: the discard-quit's, and an error
the engine queued for the game thread during the script but logged after the script returned (in an editor, await a
few frames at the end of the script to log it inside).

--commandlet: the same run without a full editor. Steps 2-5 become: start UnrealEditor-Cmd.exe <project>
-run=pythonscript -script=commandlet_entry.py -nullrhi (same -UserDir, log, pip and -ini overrides; no MCP port, no
map), which runs your script under the same contract (unreal and asyncio imported, top-level `await`, the final
expression is the result, vibeue.run_args() / vibeue.report()) and exits by itself. VibeUE's services
(unreal.<Name>Service) and every ToolsetRegistry toolset, VibeUE's included, are there (vibeue.exec_tool); what needs
the editor loop is not: no PIE, no viewport or scene capture, no MCP, and `await` does not let frames pass.
StaticMeshEditorSubsystem is not there either (get_editor_subsystem returns None). The asset registry does no
start-up search in this commandlet: call AssetRegistry.scan_paths_synchronous([path], True) before listing a
plugin's content (list_assets returned nothing for /Niagara/DefaultAssets until then). After load_level of a
World Partition map, the spatially loaded fixture actors were absent until explicitly loaded with
WorldPartitionBlueprintLibrary.load_actors(<guids of get_actor_descs()>).
Use it for read-only audits and batch asset work; it does not depend on an editor that someone else may close.
The JSON line carries "mode": "commandlet", "port": null.
--commandlet --rhi offscreen passes -AllowCommandletRendering -RenderOffscreen instead of -nullrhi: the commandlet
then has a renderer (FApp::CanEverRender), so calls that refuse to run without one, such as compiling a material
(MaterialEditingLibrary.recompile_material, get_statistics), work there. It is still a commandlet: no editor loop,
PIE, viewport or MCP. It uses the GPU, as an offscreen editor does. "rhi" in the JSON line is the selected RHI mode
(a -nullrhi or similar switch in --extra overrides it).

Resource limits (opt-in; without them a run waits up to --timeout whatever the editor does). Once a second the
runner reads the editor process and kills it (its process tree, as at --timeout) when:
- --max-private-gb GB: its private memory (commit charge, Task Manager's "Commit size"; the editor process only,
  not the shader compile workers it starts) is above GB (2^30 bytes), from launch until the script returns
  (with --commandlet: until it writes its result). Windows, 64-bit Python. "status": "memory_limit".
- --max-stall SECONDS: during the script, VibeUE's health signal (<UserDir>/Saved/VibeUE/Signals/
  editor-<pid>-health.json, rewritten every ~5 s) reports that the game thread has not ticked for SECONDS, with
  no slow task or modal dialog open. Only stall time after the script was sent counts. A script that works
  synchronously for longer than SECONDS counts as stalled unless it runs in a slow task (unreal.ScopedSlowTask)
  and calls enter_progress_frame before each long step; `await` lets frames pass. The signal clears its slow-task
  flag only when the game thread ticks again, so a stall later in the same synchronous stretch as any progress
  frame (the script's, or one inside an engine call such as a load or save) is not caught, nor is a modal
  dialog: those wait out --timeout as before. Editor mode only (a commandlet has no editor loop).
  "status": "stalled".
Both end with exit code 2 and the reason in "error"; the log is kept. "peak_private_gb" in the JSON line is the
editor's highest private memory over the run (Windows, 64-bit Python; else null), with or without a limit.

Exit codes: 0 ok, 1 the script raised (its traceback is in "error"), 2 timeout or a resource limit (the editor
was killed, its log kept), 3 the editor crashed or exited during the script (log and crash folder kept), 4 the
editor could not start (or never became ready, or did not open --map), 64 usage error.

Python packages: the engine's PythonScriptPlugin installs plugins' pip requirements into
<UserDir>/Intermediate/PipInstall at every start of a new UserDir (250-400 MB each, minutes). There is no
-NoPipInstall switch in UE 5.9; the setting bRunPipInstallOnStartup=False (passed with -ini) stops the
install, and UE_PIPINSTALL_PATH chooses where the packages are read from. This script points
UE_PIPINSTALL_PATH at --pip-dir, by default the project's own Intermediate/PipInstall when the GUI editor has
installed there (same packages as the GUI editor, no copy), else one shared <runs-dir>/_pip. So pip never
runs per run. --pip-install lets ONE run install the requirements into that folder (once, when a script
needs packages such as cv2 and nothing installed them yet).

Known-bad launch flags (Codex review, 2026-11): -ExecutePythonScript= quits when the script returns and exits
1 on any error (use this script, or -ExecCmds="py <file>"); -nullrhi crashed one project at startup
("Null assigned to TNotNull", it works for others: --rhi null); -RenderOffscreen -NoShaderCompile asserts in
MaterialShader.cpp AllowShaderCompiling. Scene captures in an offscreen editor need a few frames of history
before the shot (vibeue.capture_scene_warm).
"""

import argparse
import datetime
import json
import math
import os
import random
import re
import shutil
import socket
import subprocess
import sys
import threading
import time

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, HERE)
import vibeue_client  # noqa: E402  (same folder; standard library only)
from vibeue_client import Client, ClientError, pid_alive, port_open  # noqa: E402

EXIT_OK, EXIT_SCRIPT, EXIT_TIMEOUT, EXIT_CRASH, EXIT_START, EXIT_USAGE = 0, 1, 2, 3, 4, 64
COMMANDLET_ENTRY = os.path.join(HERE, "commandlet_entry.py")
DEFAULT_PORT_RANGE = "8100-8999"
ALWAYS_AVOID = {8000}
STATUS = {EXIT_OK: "ok", EXIT_SCRIPT: "script_error", EXIT_TIMEOUT: "timeout", EXIT_CRASH: "crash",
          EXIT_START: "could_not_start"}


def _log(message):
    sys.stderr.write("run_isolated_editor: {}\n".format(message))
    sys.stderr.flush()


class RunError(Exception):
    def __init__(self, message, code):
        super().__init__(message)
        self.code = code


# --- project and engine ------------------------------------------------------------------------

def find_uproject(path):
    path = os.path.abspath(path)
    if os.path.isfile(path) and path.lower().endswith(".uproject"):
        return path
    if os.path.isdir(path):
        found = [f for f in os.listdir(path) if f.lower().endswith(".uproject")]
        if len(found) == 1:
            return os.path.join(path, found[0])
    raise RunError("no single .uproject at {}".format(path), EXIT_USAGE)


def _engine_ok(root):
    return bool(root) and os.path.isfile(editor_exe(root))


def editor_exe(root):
    if os.name == "nt":
        return os.path.join(root, "Engine", "Binaries", "Win64", "UnrealEditor.exe")
    if sys.platform == "darwin":
        return os.path.join(root, "Engine", "Binaries", "Mac", "UnrealEditor.app", "Contents", "MacOS", "UnrealEditor")
    return os.path.join(root, "Engine", "Binaries", "Linux", "UnrealEditor")


def editor_cmd_exe(root):
    """The console editor for commandlets: UnrealEditor-Cmd.exe on Windows, the same binary elsewhere."""
    if os.name == "nt":
        return os.path.join(root, "Engine", "Binaries", "Win64", "UnrealEditor-Cmd.exe")
    return editor_exe(root)


def find_engine(uproject, explicit=None):
    """The engine root for the project: --engine, the custom-build registry, the Epic launcher's install
    list, the old HKLM key, the engine this Python belongs to, then common install folders (the same order as
    BuildAndLaunchGame.ps1)."""
    if explicit:
        if _engine_ok(explicit):
            return os.path.abspath(explicit)
        raise RunError("--engine {} has no {}".format(explicit, editor_exe("<engine>")), EXIT_USAGE)
    with open(uproject, "r", encoding="utf-8-sig") as handle:
        association = (json.load(handle).get("EngineAssociation") or "").strip()
    candidates = []
    if os.name == "nt":
        try:
            import winreg
            with winreg.OpenKey(winreg.HKEY_CURRENT_USER, r"SOFTWARE\Epic Games\Unreal Engine\Builds") as key:
                candidates.append(winreg.QueryValueEx(key, association)[0])
        except OSError:
            pass
        dat = os.path.join(os.environ.get("ProgramData", r"C:\ProgramData"), "Epic", "UnrealEngineLauncher",
                           "LauncherInstalled.dat")
        try:
            with open(dat, "r", encoding="utf-8") as handle:
                for item in json.load(handle).get("InstallationList") or []:
                    if item.get("AppName") == "UE_" + association:
                        candidates.append(item.get("InstallLocation"))
        except (OSError, ValueError):
            pass
        try:
            import winreg
            with winreg.OpenKey(winreg.HKEY_LOCAL_MACHINE, r"SOFTWARE\EpicGames\Unreal Engine\\" + association) as key:
                candidates.append(winreg.QueryValueEx(key, "InstalledDirectory")[0])
        except OSError:
            pass
    here = os.path.abspath(sys.executable)
    marker = os.sep + os.path.join("Engine", "Binaries", "ThirdParty") + os.sep
    if marker in here:
        candidates.append(here.split(marker)[0])
    for drive in ("C:", "D:", "E:"):
        candidates.append(os.path.join(drive + os.sep, "Program Files", "Epic Games", "UE_" + association))
    for root in candidates:
        if _engine_ok(root):
            return os.path.abspath(root)
    raise RunError("cannot find engine '{}' for {}: pass --engine <engine root>".format(association, uproject),
                   EXIT_USAGE)


# --- ports ---------------------------------------------------------------------------------------

def _port_free(port):
    if port_open("http://127.0.0.1:{}/".format(port), timeout=0.3):
        return False
    probe = socket.socket(socket.AF_INET, socket.SOCK_STREAM)
    try:
        if os.name == "nt":
            probe.setsockopt(socket.SOL_SOCKET, getattr(socket, "SO_EXCLUSIVEADDRUSE", -5), 1)
        probe.bind(("127.0.0.1", port))
        return True
    except OSError:
        return False
    finally:
        probe.close()


def _lock_alive(path):
    try:
        with open(path, "r", encoding="utf-8") as handle:
            data = json.load(handle)
    except (OSError, ValueError):
        return False
    return pid_alive(data.get("runner_pid")) or pid_alive(data.get("editor_pid"))


class PortLock(object):
    """A port this run holds: <runs>/_ports/<port>.lock, created exclusively, removed at the end."""

    def __init__(self, folder, port):
        self.path = os.path.join(folder, "{}.lock".format(port))
        self.port = port

    def acquire(self):
        os.makedirs(os.path.dirname(self.path), exist_ok=True)
        if os.path.exists(self.path) and not _lock_alive(self.path):
            try:
                os.remove(self.path)          # left by a run that died
            except OSError:
                return False
        try:
            fd = os.open(self.path, os.O_CREAT | os.O_EXCL | os.O_WRONLY)
        except FileExistsError:
            return False
        with os.fdopen(fd, "w", encoding="utf-8") as handle:
            json.dump({"runner_pid": os.getpid(), "editor_pid": None, "since": _now()}, handle)
        return True

    def note_editor(self, pid):
        try:
            with open(self.path, "w", encoding="utf-8") as handle:
                json.dump({"runner_pid": os.getpid(), "editor_pid": pid, "since": _now()}, handle)
        except OSError:
            pass

    def release(self):
        try:
            os.remove(self.path)
        except OSError:
            pass


def choose_port(requested, port_range, avoid, lock_folder):
    if requested != "auto":
        port = int(requested)
        lock = PortLock(lock_folder, port)
        if not lock.acquire():
            raise RunError("port {} is held by another isolated run".format(port), EXIT_START)
        if not _port_free(port):
            lock.release()
            raise RunError("port {} is in use".format(port), EXIT_START)
        return lock
    low, _, high = port_range.partition("-")
    low, high = int(low), int(high or low)
    ports = [p for p in range(low, high + 1) if p not in avoid and p not in ALWAYS_AVOID]
    if not ports:
        raise RunError("no port left in {} after --avoid-ports".format(port_range), EXIT_USAGE)
    start = random.randrange(len(ports))
    for port in ports[start:] + ports[:start]:
        lock = PortLock(lock_folder, port)
        if not lock.acquire():
            continue
        if _port_free(port):
            return lock
        lock.release()
    raise RunError("no free port in {}".format(port_range), EXIT_START)


# --- processes -----------------------------------------------------------------------------------

def kill_tree(pid):
    if not pid_alive(pid):
        return
    if os.name == "nt":
        subprocess.run(["taskkill", "/PID", str(pid), "/T", "/F"], stdout=subprocess.DEVNULL,
                       stderr=subprocess.DEVNULL)
    else:
        import signal
        try:
            os.killpg(os.getpgid(pid), signal.SIGKILL)
        except OSError:
            try:
                os.kill(pid, signal.SIGKILL)
            except OSError:
                pass


class ProcessMemory(object):
    """Private memory of one process on Windows: its commit charge (Task Manager's "Commit size") and its peak.

    Holds one PROCESS_QUERY_LIMITED_INFORMATION handle from the start, so a pid reused after the process exits is
    never read. read() is None off Windows, under a 32-bit Python (its counters cannot hold a 64-bit editor's
    sizes) or when the process cannot be read."""

    def __init__(self, pid):
        self.handle = None
        if os.name != "nt" or sys.maxsize < 2 ** 32:
            return
        import ctypes
        from ctypes import wintypes

        class Counters(ctypes.Structure):       # PROCESS_MEMORY_COUNTERS_EX
            _fields_ = [("cb", wintypes.DWORD), ("PageFaultCount", wintypes.DWORD)] + [
                (name, ctypes.c_size_t) for name in (
                    "PeakWorkingSetSize", "WorkingSetSize", "QuotaPeakPagedPoolUsage", "QuotaPagedPoolUsage",
                    "QuotaPeakNonPagedPoolUsage", "QuotaNonPagedPoolUsage", "PagefileUsage", "PeakPagefileUsage",
                    "PrivateUsage")]

        self.ctypes = ctypes
        self.Counters = Counters
        self.kernel32 = ctypes.WinDLL("kernel32", use_last_error=True)
        self.kernel32.OpenProcess.restype = wintypes.HANDLE
        self.kernel32.OpenProcess.argtypes = (wintypes.DWORD, wintypes.BOOL, wintypes.DWORD)
        self.kernel32.K32GetProcessMemoryInfo.restype = wintypes.BOOL
        self.kernel32.K32GetProcessMemoryInfo.argtypes = (wintypes.HANDLE, ctypes.c_void_p, wintypes.DWORD)
        self.kernel32.CloseHandle.restype = wintypes.BOOL
        self.kernel32.CloseHandle.argtypes = (wintypes.HANDLE,)
        self.handle = self.kernel32.OpenProcess(0x1000, False, int(pid)) or None

    def read(self):
        """(private bytes, peak private bytes over the process's life), or None."""
        if not self.handle:
            return None
        counters = self.Counters()
        counters.cb = self.ctypes.sizeof(counters)
        if not self.kernel32.K32GetProcessMemoryInfo(self.handle, self.ctypes.byref(counters), counters.cb):
            return None
        return counters.PrivateUsage, counters.PeakPagefileUsage

    def close(self):
        if self.handle:
            self.kernel32.CloseHandle(self.handle)
            self.handle = None


def stall_seconds(sample, max_stall, pid, age_s, script_s):
    """The game-thread stall a health sample shows, when it reaches max_stall; else None.

    `sample` is the parsed editor-<pid>-health.json, `age_s` how long ago it was written, `script_s` how long after
    the script was sent. Not a stall: a sample of another pid, one older than 20 s (it is rewritten every ~5 s) or
    written before the script, an open slow task or modal dialog (the game thread does not tick during either), a
    sample without those flags (an older VibeUE) or with a stall that is not a finite number. Stall time from before
    the script does not count."""
    if not isinstance(sample, dict) or age_s >= 20.0:
        return None
    if sample.get("slowTask") is not False or sample.get("modal") is not False:
        return None
    try:
        if int(sample.get("pid")) != int(pid):
            return None
        stall = float(sample.get("gameThreadStallSeconds"))
    except (TypeError, ValueError, OverflowError):
        return None
    if not math.isfinite(stall):
        return None
    stall = min(stall, script_s)
    return stall if stall >= max_stall else None


def rhi_flags(rhi, commandlet):
    """The editor's renderer switches for --rhi. A commandlet renders only with -AllowCommandletRendering
    (LaunchEngineLoop.cpp reads it into GAllowCommandletRendering; FApp::CanEverRender needs it in a commandlet)."""
    if rhi == "null":
        return ["-nullrhi"]
    return ["-AllowCommandletRendering", "-RenderOffscreen"] if commandlet else ["-RenderOffscreen"]


def _priority_flags(priority):
    if os.name != "nt":
        return 0
    return {"normal": 0, "below": 0x4000, "idle": 0x40}[priority]


def _command_line(cmd):
    """Windows command line the engine parses: -Key="value with spaces", other spaced args quoted whole."""
    parts = []
    for arg in cmd:
        if arg and not any(ch in arg for ch in ' \t"'):
            parts.append(arg)
        elif arg.startswith("-") and "=" in arg:
            key, _, value = arg.partition("=")
            parts.append('{}="{}"'.format(key, value.replace('"', '\\"')))
        else:
            parts.append('"{}"'.format(arg.replace('"', '\\"')))
    return " ".join(parts)


def _now():
    return datetime.datetime.now(datetime.timezone.utc).strftime("%Y-%m-%dT%H:%M:%SZ")


def _read_json(path):
    for _ in range(20):
        try:
            with open(path, "r", encoding="utf-8") as handle:
                return json.load(handle)
        except FileNotFoundError:
            return None
        except (PermissionError, ValueError):
            time.sleep(0.1)          # being replaced right now
    return None


def _rmtree(path):
    for attempt in range(10):
        try:
            shutil.rmtree(path)
            return True
        except FileNotFoundError:
            return True
        except OSError:
            time.sleep(0.5 + attempt * 0.5)   # a shader worker still closing its files
    return False


LOG_STAMP = r"\[[^\]]*\]\[[^\]]*\]"           # [time][frame]
LOG_PREFIX = r"(" + LOG_STAMP + r")?"           # absent on some lines (e.g. very early ones)
# "<Category>: <message>": (.*) and rstrip, not (.*?)\s*$, which backtracks quadratically on a long run of spaces.
LOG_RECORD = re.compile(r"^" + LOG_PREFIX + r"([A-Za-z][A-Za-z0-9_]*): (.*)")
SAVE_FAILURE_WARNINGS = ("Error saving ", "Failed to move ")


def _log_records(text):
    """(offset, has_stamp, category, message) of each candidate record line of a log, the message right-stripped.
    The caller decides whether an unprefixed line is a record or part of a multi-line message (before the script
    start marker, once a [time][frame] prefix was seen; from the start marker on, by the start marker's own
    prefix, so a stamped start-up followed by unstamped script markers still counts the script's lines)."""
    offset = 0
    for line in text.split("\n"):                 # not splitlines: U+2028 etc.
        at, offset = offset, offset + len(line) + 1
        match = LOG_RECORD.match(line)
        if match is not None:
            yield at, bool(match.group(1)), match.group(2), match.group(3).rstrip()


def _is_error(message):
    return message.startswith("Error: ") or message == "Error:"


def _script_bounds(text, marker):
    """(end of the "<marker> script start" record, start of the "... script end" record or None, start_has_stamp)
    in a log, or None without a start record. The markers must be whole LogPython records (what unreal.log writes),
    so a script printing the marker text inside another message does not move them; when the start record has a
    [time][frame] prefix, the end record needs one too."""
    record = r"^{}LogPython: " + re.escape(marker) + r" script {}\s*$"
    start = re.search(record.format(LOG_PREFIX, "start"), text, re.MULTILINE)
    if start is None:
        return None
    stamped = bool(start.group(1))
    end = re.compile(record.format(LOG_STAMP if stamped else LOG_PREFIX, "end"), re.MULTILINE).search(text, start.end())
    return start.end(), end.start() if end else None, stamped


def save_failures_in_log(text, marker):
    """LogSavePackage failure lines between the "<marker> script start" and "... script end" records of a log.

    Every LogSavePackage error counts; a warning only when it reports a failed write (SAVE_FAILURE_WARNINGS), since
    the category also warns about recoverable things. Records follow _log_records and the markers _script_bounds
    (the marker text inside another message is not a marker): when the start record has a [time][frame] prefix,
    failure lines need one too; when the start record has none, unprefixed failure lines count even after stamped
    start-up lines. No end record: to the end of the text (the script quit the editor, or the run timed out or was
    interrupted, so the kill or quit phase is included). No start record: None, as nothing can be said about the
    script's saves (also when log categories are switched off and no record matches).
    """
    bounds = _script_bounds(text, marker)
    if bounds is None:
        return None
    start, end, stamped = bounds
    failures = []
    for at, has_stamp, category, message in _log_records(text):
        if at < start or (end is not None and at >= end):
            continue
        if stamped and not has_stamp:
            continue
        if category != "LogSavePackage":
            continue
        if _is_error(message) or (message.startswith("Warning: ") and message[9:].startswith(SAVE_FAILURE_WARNINGS)):
            failures.append("LogSavePackage: " + message)
    return failures


LOG_ERRORS_KEPT = 20
# A commandlet's message log (FBasicMessageLog, MessageLog.cpp) writes its page changes, notifications and opens as
# Log-verbosity records of its category; LoadErrors gets one at every map load (Map_Load: "New Page: Loading map:
# ...", EditorServer.cpp), new map and UPackageTools::LoadPackage. They report no error. A full editor binds the
# Message Log module instead (MessageLogModule.cpp), which shows pages in its window, not in the log.
# English-only: FBasicMessageLog emits these via LOCTEXT (BasicMessageLog_NewPage, _SetCurrentPageTitle,
# _SetCurrentPageIndex, _Notify, _Open), so pass --extra=-language=en for --strict-log-errors commandlets.
MESSAGE_LOG_LINES = ("New Page: ", "Set Current Page: ", "Notify: ")
# The runner's own wait for the Python toolset (see _mark): logged before the script, not the project's error.
RUNNER_OWN_ERRORS = ("LogToolsetRegistry: Error: Toolset '{}' not found".format(vibeue_client.PYTHON_TOOLSET),)


def _is_error_record(category, message):
    """Error verbosity, or LoadErrors at any verbosity except the English message log's own page lines."""
    if category == "LoadErrors":
        # + " ": a page with an empty title reads "New Page:" once right-stripped.
        return message != "Open Log" and not (message + " ").startswith(MESSAGE_LOG_LINES)
    return _is_error(message)


def log_errors_in_log(text, marker, keep=LOG_ERRORS_KEPT, before_end=False):
    """The error records of a whole editor log, counted by part: before, during and after this run's script.

    A record is an error when it is logged at Error verbosity ("<Category>: Error: ...") or in the LoadErrors
    category at any verbosity: the engine reports failed loads there at Error, Warning or Info level (Linker.cpp
    LogGetPackageLinkerError; AsyncLoading2.cpp logs a missing dependency of a package as Info). Not errors: the
    English message log's page lines (MESSAGE_LOG_LINES, "Open Log") and, before the start record, the error the
    runner's own first marker call can cause (RUNNER_OWN_ERRORS: the Python toolset was not registered yet).
    Records follow _log_records and the parts _script_bounds: before the start record (or when there is none),
    unprefixed lines after the first prefixed line are continuations; from the start record on, the start record's
    own prefix governs, matching save_failures_in_log. Without the start record the parts are None (the count still
    covers the whole text). before_end: leave out the records after the end record. Returns {"count",
    "before_script", "script", "after_script", "lines" (the first `keep` distinct records without the prefix),
    "lines_omitted" (how many more distinct ones)}.
    """
    bounds = _script_bounds(text, marker)
    counts = [0, 0, 0]
    lines, seen = [], set()
    stamped_seen = False
    for at, has_stamp, category, message in _log_records(text):
        if has_stamp:
            stamped_seen = True
        if bounds is None or at < bounds[0]:
            if not has_stamp and stamped_seen:
                continue
            part = 0
        else:
            if bounds[2] and not has_stamp:
                continue
            if bounds[1] is None or at < bounds[1]:
                part = 1
            elif before_end:
                continue
            else:
                part = 2
        if not _is_error_record(category, message):
            continue
        record = "{}: {}".format(category, message)
        if part == 0 and bounds is not None and record.startswith(RUNNER_OWN_ERRORS):
            continue
        counts[part] += 1
        if record not in seen:
            seen.add(record)
            lines.append(record)
    parts = (None, None, None) if bounds is None else counts
    return {"count": sum(counts), "before_script": parts[0], "script": parts[1], "after_script": parts[2],
            "lines": lines[:keep], "lines_omitted": max(0, len(lines) - keep)}


def _map_package(path):
    path = (path or "").strip()
    if not path:
        return ""
    package = path.split(".")[0] if "." in path.rsplit("/", 1)[-1] else path
    return package.rstrip("/")


# --- pip ------------------------------------------------------------------------------------------

def choose_pip_dir(uproject, runs_root, explicit):
    if explicit:
        return os.path.abspath(explicit), "--pip-dir"
    project_pip = os.path.join(os.path.dirname(uproject), "Intermediate", "PipInstall")
    if os.path.isdir(os.path.join(project_pip, "Lib", "site-packages")) or \
            os.path.isdir(os.path.join(project_pip, "lib")):
        return project_pip, "the project's own install"
    return os.path.join(runs_root, "_pip"), "shared by isolated runs"


def _venv_exists(pip_dir):
    return os.path.isfile(os.path.join(pip_dir, "Scripts", "python.exe")) or \
        os.path.isfile(os.path.join(pip_dir, "bin", "python"))


def _no_venv_needed(locks, pip_dir, set_to=None):
    """Whether a run already started fully on pip_dir and the editor made no venv there (no plugin of the
    project has pip requirements). With set_to, record that answer."""
    path = os.path.join(locks, "pip_state.json")
    state = _read_json(path) or {}
    key = os.path.normcase(os.path.abspath(pip_dir))
    if set_to is None:
        return bool(state.get(key))
    state[key] = bool(set_to)
    temp = "{}.{}.tmp".format(path, os.getpid())
    try:
        with open(temp, "w", encoding="utf-8") as handle:
            json.dump(state, handle, indent=1)
        os.replace(temp, path)
    except OSError:
        pass
    return bool(set_to)


# --- garbage collection ---------------------------------------------------------------------------

def gc_runs(runs_root, hours):
    """Delete run folders older than `hours` whose runner and editor are both gone."""
    removed, kept = [], []
    if not os.path.isdir(runs_root):
        return removed, kept
    cutoff = time.time() - float(hours) * 3600.0
    for name in sorted(os.listdir(runs_root)):
        path = os.path.join(runs_root, name)
        if name.startswith("_") or not os.path.isdir(path):
            continue
        info = _read_json(os.path.join(path, "run.json")) or {}
        if pid_alive(info.get("editor_pid")) or (pid_alive(info.get("runner_pid")) and not info.get("finished")):
            kept.append(name)
            continue
        if os.path.getmtime(path) > cutoff:
            kept.append(name)
            continue
        (removed if _rmtree(path) else kept).append(name)
    ports = os.path.join(runs_root, "_ports")
    if os.path.isdir(ports):
        for name in os.listdir(ports):
            lock = os.path.join(ports, name)
            if name.endswith(".lock") and not _lock_alive(lock):
                try:
                    os.remove(lock)
                except OSError:
                    pass
    return removed, kept


# --- the run --------------------------------------------------------------------------------------

class Run(object):
    def __init__(self, args, uproject, engine):
        self.args = args
        self.uproject = uproject
        self.engine = engine
        project_dir = os.path.dirname(uproject)
        self.runs_root = os.path.abspath(args.runs_dir or os.path.join(project_dir, "Saved", "VibeUE", "IsolatedRuns"))
        stamp = datetime.datetime.now().strftime("%Y%m%d-%H%M%S")
        self.run_dir = os.path.join(self.runs_root, "{}-{:04x}".format(stamp, random.randrange(0x10000)))
        self.userdir = os.path.join(self.run_dir, "UserDir")
        self.log_path = os.path.join(self.run_dir, "editor.log")
        self.report_path = os.path.join(self.run_dir, "report.json")
        self.started_iso = _now()
        self.proc = None
        self.port_lock = None
        self.pip_lock = None
        self.timings = {}
        self.result_path = os.path.join(self.run_dir, "script_result.json")
        self.marker = "VibeUE run {}".format(os.path.basename(self.run_dir))
        self.unchecked = ""     # why save_failures (and log_errors' parts) stayed null, when known
        self.log_read, self.log_text = False, None      # editor.log, read once by read_log()
        self.phase = "start"    # "start", "script" (sent, not returned), "after": what the --max-* limits watch
        self.script_wall = None
        self.limit = None       # (status, why) once a --max-* limit killed the editor
        self.watch_stop = threading.Event()
        self.watch_lock = threading.Lock()     # phase changes vs the watcher's decision to kill
        self.watch_interval = 1.0
        self.watcher = None
        self.out = {"status": None, "exit_code": None, "result": None, "report": None, "error": "",
                    "mode": "commandlet" if args.commandlet else "editor", "rhi": args.rhi,
                    "run_dir": self.run_dir, "log": self.log_path, "save_failures": None,
                    "report_path": None, "port": None,
                    "pid": None, "map": args.map or "", "userdir_kept": bool(args.keep_userdir),
                    "pip_dir": None, "crash_dir": None, "editor_exit_code": None, "peak_private_gb": None,
                    "log_errors": None, "notes": []}

    # -- bookkeeping
    def _write_run_json(self, **extra):
        info = {"runner_pid": os.getpid(), "editor_pid": self.out["pid"], "port": self.out["port"],
                "project": self.uproject, "started": self.started_iso, "finished": None}
        info.update(extra)
        try:
            with open(os.path.join(self.run_dir, "run.json"), "w", encoding="utf-8") as handle:
                json.dump(info, handle, indent=1)
        except OSError:
            pass

    def _script_source(self):
        if self.args.exec_code is not None:
            return self.args.exec_code
        with open(self.args.script, "r", encoding="utf-8-sig") as handle:
            return handle.read()

    # -- launch
    def launch(self):
        args = self.args
        os.makedirs(self.userdir, exist_ok=True)
        locks = os.path.join(self.runs_root, "_ports")
        port = None
        if not args.commandlet:
            self.port_lock = choose_port(args.port, args.port_range, set(args.avoid_ports), locks)
            port = self.port_lock.port
        self.out["port"] = port
        pip_dir, pip_why = choose_pip_dir(self.uproject, self.runs_root, args.pip_dir)
        self.out["pip_dir"] = pip_dir
        self.pip_dir = pip_dir
        if args.pip_install or (not _venv_exists(pip_dir) and not _no_venv_needed(locks, pip_dir)):
            # The editor creates the venv in the pip folder at its first start (when a plugin has pip
            # requirements), and --pip-install fills it: one run at a time, until that run is ready.
            self.pip_lock = PortLock(locks, "pip")
            waited = time.monotonic()
            while not self.pip_lock.acquire():
                if time.monotonic() - waited > args.start_timeout:
                    raise RunError("another run holds the pip folder lock", EXIT_START)
                time.sleep(1.0)
        _log("pip packages from {} ({}){}".format(
            pip_dir, pip_why, "; installing this run" if args.pip_install else ""))
        if args.commandlet:
            # No editor loop, no MCP server, no rendering unless --rhi offscreen: it runs the entry script and exits.
            script_file = os.path.abspath(args.script) if args.script else os.path.join(self.run_dir, "script.py")
            if not args.script:
                with open(script_file, "w", encoding="utf-8", newline="") as handle:
                    handle.write(self._script_source())
            self.script_file = script_file
            cmd = [editor_cmd_exe(self.engine), self.uproject, "-run=pythonscript",
                   "-script={}".format(COMMANDLET_ENTRY), "-unattended", "-nosplash", "-NoLiveCoding",
                   "-NoCompile"] + rhi_flags(args.rhi, True)
        else:
            cmd = [editor_exe(self.engine), self.uproject]
            if args.map:
                cmd.append(args.map)
            cmd += ["-unattended", "-nosplash", "-NoLiveCoding", "-NoCompile"] + rhi_flags(args.rhi, False) + [
                "-ModelContextProtocolStartServer", "-ModelContextProtocolPort={}".format(port)]
        cmd += ["-UserDir={}".format(self.userdir), "-abslog={}".format(self.log_path),
                "-ini:Engine:[/Script/PythonScriptPlugin.PythonScriptPluginSettings]:bRunPipInstallOnStartup={}".format(
                    "True" if args.pip_install else "False"),
                "-ini:Engine:[/Script/DisasterRecoveryClient.DisasterRecoverClientConfig]:bIsEnabled=False"]
        if not args.sound:
            cmd.append("-nosound")
        cmd += list(args.extra or [])
        env = dict(os.environ)
        env["UE_PIPINSTALL_PATH"] = pip_dir
        env["VIBEUE_RUN_ARGS"] = json.dumps(dict(args.args))
        env["VIBEUE_REPORT_PATH"] = self.report_path
        env["VIBEUE_RUN_DIR"] = self.run_dir
        env["VIBEUE_RUN_MARKER"] = self.marker
        if args.script:
            env["VIBEUE_RUN_SCRIPT"] = os.path.abspath(args.script)
        if args.commandlet:
            env["VIBEUE_RUN_SCRIPT"] = self.script_file
            env["VIBEUE_RUN_RESULT"] = self.result_path
        # Started in the run folder (unreal.Paths.launch_dir()); the engine then makes its Binaries folder the
        # working directory (FPlatformProcess::SetCurrentWorkingDirectoryToBaseDir): relative paths resolve there.
        kwargs = {"env": env, "cwd": self.run_dir, "stdin": subprocess.DEVNULL, "stdout": subprocess.DEVNULL,
                  "stderr": subprocess.DEVNULL}
        if os.name == "nt":
            kwargs["creationflags"] = _priority_flags(args.priority)
        else:
            kwargs["start_new_session"] = True
        command = _command_line(cmd) if os.name == "nt" else cmd
        with open(os.path.join(self.run_dir, "command.txt"), "w", encoding="utf-8") as handle:
            handle.write(command if os.name == "nt" else " ".join(cmd))
        self.t_launch = time.monotonic()
        self.proc = subprocess.Popen(command, **kwargs)
        if os.name != "nt" and args.priority != "normal":
            try:
                os.setpriority(os.PRIO_PROCESS, self.proc.pid, 19 if args.priority == "idle" else 10)
            except (AttributeError, OSError):
                pass
        self.out["pid"] = self.proc.pid
        watcher = threading.Thread(target=self._watch, args=(ProcessMemory(self.proc.pid),),
                                   name="resource-watch", daemon=True)
        watcher.start()
        self.watcher = watcher
        if self.port_lock is not None:
            self.port_lock.note_editor(self.proc.pid)
        self._write_run_json()
        if args.commandlet:
            _log("commandlet pid {}, run folder {}".format(self.proc.pid, self.run_dir))
        else:
            _log("editor pid {} on port {}, run folder {}".format(self.proc.pid, port, self.run_dir))

    def _set_phase(self, phase):
        with self.watch_lock:
            self.phase = phase

    def _watch(self, memory):
        """Once a second until the run ends: the editor's private memory, and the --max-* limits (see the top)."""
        args = self.args
        health = os.path.join(self.userdir, "Saved", "VibeUE", "Signals",
                              "editor-{}-health.json".format(self.proc.pid))
        unread = False
        try:
            while not self.watch_stop.wait(self.watch_interval):
                reading = memory.read()
                if reading:
                    self.out["peak_private_gb"] = round(reading[1] / 2.0 ** 30, 2)
                elif args.max_private_gb and not unread and self.phase in ("start", "script") \
                        and self.proc.poll() is None:
                    unread = True
                    _log("the editor's memory cannot be read: --max-private-gb is not enforced while that lasts")
                    self.out["notes"].append("the editor's memory could not be read at least once, so --max-private-gb "
                                             "was not enforced then")
                why = None
                if args.max_private_gb and reading and reading[0] > args.max_private_gb * 2.0 ** 30:
                    why = ("memory_limit", "the editor's private memory reached {:.2f} GB, above --max-private-gb {:g}"
                           .format(reading[0] / 2.0 ** 30, args.max_private_gb))
                elif args.max_stall and self.phase == "script":
                    try:
                        written = os.path.getmtime(health)
                        sample = _read_json(health)
                    except OSError:
                        written = sample = None
                    if written is not None:
                        stall = stall_seconds(sample, args.max_stall, self.proc.pid,
                                              time.time() - written, written - self.script_wall)
                        if stall is not None:
                            why = ("stalled", "the game thread did not tick for {:.1f} s with no slow task or modal "
                                   "dialog open (--max-stall {:g})".format(stall, args.max_stall))
                if why:
                    with self.watch_lock:
                        if self.phase not in ("start", "script") or self.proc.poll() is not None \
                                or (args.commandlet and os.path.isfile(self.result_path)):
                            continue     # the script returned, the editor exited, the commandlet reported
                        self.limit = why
                        _log(why[1] + ": killing the editor")
                        kill_tree(self.proc.pid)
                    return
        finally:
            reading = memory.read()
            if reading:
                self.out["peak_private_gb"] = round(reading[1] / 2.0 ** 30, 2)
            memory.close()

    def run_commandlet(self):
        """Wait for the commandlet to run the entry script and exit; read the outcome it wrote."""
        args = self.args
        try:
            self.proc.wait(timeout=args.start_timeout + args.timeout)
        except subprocess.TimeoutExpired:
            raise RunError("the commandlet did not finish within --start-timeout + --timeout ({:.0f} s); see {}"
                           .format(args.start_timeout + args.timeout, self.log_path), EXIT_TIMEOUT)
        self.timings["process_s"] = round(time.monotonic() - self.t_launch, 1)
        self.out["editor_exit_code"] = self.proc.returncode
        self._collect_report()
        if self.limit is not None:
            return EXIT_TIMEOUT      # a --max-* limit killed it; main reports it
        outcome = _read_json(self.result_path)
        if outcome is None:
            crashed = self._copy_crashes()
            raise RunError("the commandlet {} before the script reported (exit code {}); see {}".format(
                "crashed" if crashed else "exited", self.proc.returncode, self.log_path),
                EXIT_CRASH if crashed or self.proc.returncode not in (0, None) else EXIT_START)
        self.timings["script_s"] = outcome.get("script_s")
        if not outcome.get("ok"):
            self.out["error"] = outcome.get("error") or "the script failed"
            return EXIT_SCRIPT
        self.out["result"] = outcome.get("result")
        return EXIT_OK

    def wait_ready(self):
        args = self.args
        signal_path = os.path.join(self.userdir, "Saved", "VibeUE", "Signals",
                                   "editor-{}-true.json".format(self.proc.pid))
        url = "http://127.0.0.1:{}/mcp".format(self.out["port"])
        deadline = self.t_launch + args.start_timeout
        wanted_map = _map_package(args.map)
        port_seen = None
        last_map = ""
        while True:
            if self.proc.poll() is not None:
                raise RunError("the editor exited during start-up (exit code {}); see {}".format(
                    self.proc.returncode, self.log_path), EXIT_START)
            signal = _read_json(signal_path)
            if signal and signal.get("mcpListening"):
                last_map = signal.get("currentMap") or ""
                if not wanted_map or _map_package(last_map).lower() == wanted_map.lower():
                    break
            elif signal is None and port_open(url, timeout=0.3):
                # No VibeUE signal (VibeUE missing or older): accept a port that has been open for 30 s.
                port_seen = port_seen or time.monotonic()
                if time.monotonic() - port_seen > 30.0 and not wanted_map:
                    self.out["notes"].append("no VibeUE readiness signal; started on an open MCP port")
                    break
            if time.monotonic() >= deadline:
                if signal and signal.get("mcpListening") and wanted_map:
                    raise RunError("the editor did not open {} within {:.0f} s (it has {})".format(
                        args.map, args.start_timeout, last_map or "no map"), EXIT_START)
                raise RunError("the editor was not ready within --start-timeout {:.0f} s; see {}".format(
                    args.start_timeout, self.log_path), EXIT_START)
            time.sleep(0.5)
        self.timings["start_s"] = round(time.monotonic() - self.t_launch, 1)
        if self.pip_lock is not None:
            # No venv after a full start: no plugin has pip requirements, so later runs need not queue.
            _no_venv_needed(os.path.dirname(self.pip_lock.path), self.pip_dir, set_to=not _venv_exists(self.pip_dir))
            self.pip_lock.release()
            self.pip_lock = None
        _log("ready after {} s".format(self.timings["start_s"]))

    # -- the script
    def run_script(self):
        args = self.args
        url = "http://127.0.0.1:{}/mcp".format(self.out["port"])
        source = self._script_source()
        self._mark(url, "start")     # before the clock starts: --timeout is the script's own time
        t0 = time.monotonic()
        deadline = t0 + args.timeout
        client = Client(url, timeout=args.timeout, busy_wait=args.timeout, project=self.userdir)
        while True:
            remaining = max(1.0, deadline - time.monotonic())
            client.timeout = remaining
            client.busy_wait = remaining
            self.script_wall = time.time()
            self._set_phase("script")
            try:
                text, is_error, _ = client.call_exact(vibeue_client.PYTHON_TOOLSET, "execute_python",
                                                      {"script": {"language": "Python", "content": source}})
            except ClientError as exc:
                self._set_phase("after")
                self.timings["script_s"] = round(time.monotonic() - t0, 1)
                if exc.code in (vibeue_client.EXIT_TIMEOUT, vibeue_client.EXIT_BUSY):
                    raise RunError("the script did not finish within --timeout {:.0f} s".format(args.timeout),
                                   EXIT_TIMEOUT)
                if exc.code == vibeue_client.EXIT_CONNECT:
                    return self._after_lost_editor(str(exc))
                if exc.code == vibeue_client.EXIT_MODAL:
                    raise RunError("the editor opened a modal dialog: {}".format(exc), EXIT_TIMEOUT)
                raise RunError(str(exc), EXIT_SCRIPT)
            except Exception:
                self._set_phase("after")     # a reply cut off mid-read (the editor was killed): main reports it
                self.timings["script_s"] = round(time.monotonic() - t0, 1)
                raise
            self._set_phase("after")
            # Python toolsets register a moment after the C++ ones (and after the readiness signal).
            if is_error and text.startswith("Toolset '{}' not found".format(vibeue_client.PYTHON_TOOLSET)) \
                    and time.monotonic() - t0 < 60.0:
                self._set_phase("start")     # not the script yet: the memory limit still applies
                time.sleep(1.0)
                continue
            break
        self.timings["script_s"] = round(time.monotonic() - t0, 1)
        if self.limit is not None:
            self._collect_report()
            return EXIT_TIMEOUT      # a --max-* limit killed the editor as the call returned; main reports it
        if is_error and (text.strip() in ("Canceled", "Cancelled") or not pid_alive(self.proc.pid)):
            return self._after_lost_editor(text.strip())
        self._mark(url, "end")
        if is_error:
            self.out["error"] = text
            self._collect_report()
            return EXIT_SCRIPT
        value = vibeue_client._unwrap_call_tool_text(text)
        try:
            self.out["result"] = json.loads(value)
        except (ValueError, TypeError):
            self.out["result"] = value
        self._collect_report()
        return EXIT_OK

    def _mark(self, url, what):
        """Log "<marker> script start|end", which bounds the script's part of editor.log for save_failures."""
        # unreal.log answers at once. A slow task in progress is a "busy" refusal, which the start marker waits out
        # as long as the script's own call would; an editor that does not answer within 30 s is hung.
        client = Client(url, timeout=30.0, busy_wait=max(30.0, self.args.timeout) if what == "start" else 30.0,
                        project=self.userdir)
        source = "unreal.log({!r})".format("{} script {}".format(self.marker, what))
        t0 = time.monotonic()
        while True:
            try:
                text, is_error, _ = client.call_exact(vibeue_client.PYTHON_TOOLSET, "execute_python",
                                                      {"script": {"language": "Python", "content": source}})
            except ClientError as exc:
                if what == "start" and exc.code == vibeue_client.EXIT_TIMEOUT:
                    raise RunError("the editor did not answer within 30 s before the script was sent: {}".format(exc),
                                   EXIT_TIMEOUT)
                self._mark_failed(what, str(exc))
                return
            # Python toolsets register a moment after the C++ ones (and after the readiness signal).
            if is_error and text.startswith("Toolset '{}' not found".format(vibeue_client.PYTHON_TOOLSET)) \
                    and time.monotonic() - t0 < 60.0:
                time.sleep(1.0)
                continue
            if is_error:
                self._mark_failed(what, text.strip())
            return

    def _mark_failed(self, what, why):
        self.out["notes"].append("could not log the script {} marker: {}".format(what, why))
        if what == "start":
            self.unchecked = "the script start marker could not be logged ({})".format(why)

    def read_log(self):
        """The whole editor.log, read once and kept for both checks; None when it cannot be read (the reason in
        unchecked and notes). Call it once the editor has exited: before that the log may not be flushed."""
        if not self.log_read:
            self.log_read = True
            try:
                with open(self.log_path, "r", encoding="utf-8-sig", errors="replace") as handle:
                    self.log_text = handle.read()
            except OSError as exc:
                self.out["notes"].append("could not read {}: {}".format(self.log_path, exc))
                self.unchecked = "{} could not be read ({})".format(self.log_path, exc)
        return self.log_text

    def check_saves(self):
        """Fill "save_failures" from the script's part of editor.log (read_log)."""
        text = self.read_log()
        if text is not None:
            self.out["save_failures"] = save_failures_in_log(text, self.marker)
        if self.out["save_failures"] is None and not self.unchecked:
            self.unchecked = "this run's script markers are not in {} (log categories switched off?)".format(
                self.log_path)
            self.out["notes"].append("save failures not checked: " + self.unchecked)
        failures = self.out["save_failures"]
        if failures:
            self.out["notes"].append("{} save-failure log line(s) during the script; see save_failures".format(
                len(failures)))

    def check_log_errors(self):
        """Fill "log_errors" from the whole editor.log (read_log; null when it cannot be read)."""
        text = self.read_log()
        if text is None:
            return
        errors = self.out["log_errors"] = log_errors_in_log(text, self.marker)
        if errors["count"]:
            self.out["notes"].append("{} error record(s) in the editor log{}; see log_errors".format(
                errors["count"], "" if errors["script"] is None else
                " ({} before the script, {} during it, {} after it)".format(
                    errors["before_script"], errors["script"], errors["after_script"])))

    def _after_lost_editor(self, what):
        """The call ended because the editor went away: a quit in the script (ok) or a crash."""
        try:
            self.proc.wait(timeout=60)
        except subprocess.TimeoutExpired:
            pass
        self._collect_report()
        code = self.proc.poll()
        crashed = self._copy_crashes() or (code not in (None, 0))
        if not crashed and code == 0:
            self.out["notes"].append("the editor quit during the script ({}): the script called quit_editor"
                                     .format(what or "connection closed"))
            return EXIT_OK
        self.out["error"] = "the editor {} during the script ({}); exit code {}".format(
            "crashed" if crashed else "stopped answering", what, code)
        return EXIT_CRASH

    def _collect_report(self):
        report = _read_json(self.report_path)
        if report is not None:
            self.out["report"] = report
            self.out["report_path"] = self.report_path

    def _copy_crashes(self):
        crashes = os.path.join(self.userdir, "Saved", "Crashes")
        if not os.path.isdir(crashes) or not os.listdir(crashes):
            return False
        target = os.path.join(self.run_dir, "Crashes")
        try:
            shutil.copytree(crashes, target, dirs_exist_ok=True)
            self.out["crash_dir"] = target
        except OSError as exc:
            self.out["notes"].append("could not copy {}: {}".format(crashes, exc))
            self.out["crash_dir"] = crashes
        return True

    # -- shutdown
    def shutdown(self, kill_now=False):
        if self.proc is None:
            return
        self._set_phase("after")
        t0 = time.monotonic()
        if self.proc.poll() is None and not kill_now and self.limit is None and not self.args.commandlet:
            url = "http://127.0.0.1:{}/mcp".format(self.out["port"])
            client = Client(url, timeout=30.0, busy_wait=30.0, project=self.userdir)
            try:
                client.quit_editor(discard=True, wait=self.args.quit_wait, expected_pid=self.proc.pid)
            except ClientError as exc:
                self.out["notes"].append("graceful quit failed ({}); killed".format(exc))
        if self.proc.poll() is None:
            kill_tree(self.proc.pid)
            try:
                self.proc.wait(timeout=30)
            except subprocess.TimeoutExpired:
                pass
        self.out["editor_exit_code"] = self.proc.poll()
        self.timings["quit_s"] = round(time.monotonic() - t0, 1)

    def cleanup(self):
        self.watch_stop.set()
        if self.watcher is not None:
            self.watcher.join(10.0)
        if self.pip_lock is not None:
            self.pip_lock.release()
        if self.port_lock is not None:
            self.port_lock.release()
        if self.out["crash_dir"] is None:
            self._copy_crashes()
        if not self.args.keep_userdir and os.path.isdir(self.userdir):
            if not _rmtree(self.userdir):
                self.out["notes"].append("could not delete {}".format(self.userdir))
                self.out["userdir_kept"] = True
        self._write_run_json(finished=_now(), status=self.out["status"])


def parse_args(argv):
    parser = argparse.ArgumentParser(description=__doc__.split("\n\n")[0],
                                     formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("--project", required=True, help="the .uproject, or the folder that holds one")
    source = parser.add_mutually_exclusive_group()
    source.add_argument("--script", help="Python file to run (execute_python contract)")
    source.add_argument("--exec", dest="exec_code", help="inline Python to run instead of --script")
    parser.add_argument("--map", default="", help="map to open, e.g. /Game/Maps/Test (default: the project's)")
    parser.add_argument("--args", nargs="*", default=[], metavar="KEY=VALUE",
                        help="values for the script: vibeue.run_args() returns them as a dict, as given. Make "
                             "paths absolute: the editor's working directory is the engine's Binaries folder")
    parser.add_argument("--timeout", type=float, default=600.0, help="seconds the script may run (default 600)")
    parser.add_argument("--start-timeout", type=float, default=900.0,
                        help="seconds the editor may take to become ready (default 900: a first start "
                             "compiles shaders)")
    parser.add_argument("--quit-wait", type=float, default=60.0,
                        help="seconds to wait for a graceful exit (default 60)")
    parser.add_argument("--port", default="auto", help="MCP port, or auto (default)")
    parser.add_argument("--port-range", default=DEFAULT_PORT_RANGE, help="where auto looks (default 8100-8999)")
    parser.add_argument("--avoid-ports", default="", help="comma-separated ports auto must not take (8000 never is)")
    parser.add_argument("--rhi", choices=("offscreen", "null"),
                        help="offscreen = -RenderOffscreen (renders; the editor's default), null = -nullrhi (no GPU; "
                             "the default with --commandlet, where offscreen adds -AllowCommandletRendering)")
    parser.add_argument("--sound", action="store_true", help="leave sound on (default -nosound)")
    parser.add_argument("--priority", choices=("normal", "below", "idle"), default="normal")
    parser.add_argument("--keep-userdir", action="store_true", help="keep <run>/UserDir (Saved, Intermediate)")
    parser.add_argument("--runs-dir", help="where run folders go (default <project>/Saved/VibeUE/IsolatedRuns)")
    parser.add_argument("--pip-dir", help="UE_PIPINSTALL_PATH for the editor (default: see above)")
    parser.add_argument("--pip-install", action="store_true",
                        help="let this run pip-install the plugins' requirements into the pip folder")
    parser.add_argument("--engine", help="engine root (the folder that holds Engine/)")
    parser.add_argument("--extra", action="append", default=[], metavar="ARG",
                        help="one more editor argument, e.g. --extra=-ExecCmds=stat unit (repeatable)")
    parser.add_argument("--gc", type=float, metavar="HOURS",
                        help="delete finished run folders older than HOURS (alone: only that)")
    parser.add_argument("--strict-saves", action="store_true",
                        help="a run whose script logged a save failure (LogSavePackage), or whose saves could not "
                             "be checked, is a script_error, even when the script returned")
    parser.add_argument("--strict-log-errors", action="store_true",
                        help="a run whose editor log has an error record (Error verbosity, or LoadErrors) before the "
                             "script's end, or where that is unknown (log not read, no start marker), is a "
                             "script_error, even when the script returned (English page lines only; pass "
                             "--extra=-language=en for strict commandlets)")
    parser.add_argument("--max-private-gb", type=float, metavar="GB",
                        help="kill the editor when its private memory (commit charge) goes above GB, from launch "
                             "until the script returns (Windows, 64-bit Python; status memory_limit, exit 2)")
    parser.add_argument("--max-stall", type=float, metavar="SECONDS",
                        help="kill the editor when, during the script, its game thread has not ticked for SECONDS "
                             "with no slow task or modal dialog open (VibeUE health signal; status stalled, exit 2)")
    parser.add_argument("--commandlet", action="store_true",
                        help="run the script in UnrealEditor-Cmd -run=pythonscript instead of a full editor: no MCP "
                             "server, no editor tick, no rendering unless --rhi offscreen; same script contract and "
                             "output")
    args = parser.parse_args(argv)
    if args.rhi is None:
        args.rhi = "null" if args.commandlet else "offscreen"
    for flag, value in (("--max-private-gb", args.max_private_gb), ("--max-stall", args.max_stall)):
        if value is not None and not (math.isfinite(value) and value > 0):
            parser.error("{} takes a number above 0".format(flag))
    if args.max_private_gb is not None and (os.name != "nt" or sys.maxsize < 2 ** 32):
        parser.error("--max-private-gb needs Windows and a 64-bit Python")
    if args.max_stall is not None and args.commandlet:
        parser.error("--max-stall needs the editor mode: a commandlet has no editor loop or health signal")
    if args.commandlet and args.map:
        parser.error("--map needs the editor mode: a commandlet opens no map (load one in the script if you must)")
    pairs = {}
    for item in args.args:
        key, sep, value = item.partition("=")
        if not sep or not key:
            parser.error("--args takes KEY=VALUE pairs, got {!r}".format(item))
        pairs[key] = value
    args.args = pairs
    args.avoid_ports = [int(p) for p in args.avoid_ports.split(",") if p.strip()]
    if not re.match(r"^\d+(-\d+)?$", args.port_range):
        parser.error("--port-range is LOW-HIGH")
    if args.script is None and args.exec_code is None and args.gc is None:
        parser.error("one of --script, --exec or --gc is required")
    if args.script and not os.path.isfile(args.script):
        parser.error("no such script: {}".format(args.script))
    return args


def main(argv=None):
    vibeue_client.use_utf8_output()
    try:
        args = parse_args(argv)
    except SystemExit as exc:
        return EXIT_USAGE if exc.code else 0
    try:
        uproject = find_uproject(args.project)
    except RunError as exc:
        _log(str(exc))
        return exc.code
    runs_root = os.path.abspath(args.runs_dir or os.path.join(os.path.dirname(uproject), "Saved", "VibeUE",
                                                              "IsolatedRuns"))
    if args.gc is not None:
        removed, kept = gc_runs(runs_root, args.gc)
        if args.script is None and args.exec_code is None:
            print(json.dumps({"gc": True, "removed": removed, "kept": kept, "runs_dir": runs_root}))
            return EXIT_OK
        _log("gc removed {} old run(s)".format(len(removed)))
    try:
        engine = find_engine(uproject, args.engine)
    except RunError as exc:
        _log(str(exc))
        return exc.code
    run = Run(args, uproject, engine)
    t0 = time.monotonic()
    code = EXIT_START
    try:
        try:
            run.launch()
            if args.commandlet:
                code = run.run_commandlet()
            else:
                run.wait_ready()
                code = run.run_script()
            run.shutdown()
        except RunError as exc:
            code = exc.code
            run.out["error"] = str(exc)
            run._collect_report()
            if code in (EXIT_TIMEOUT, EXIT_START) and run.proc is not None:
                if run.limit is None:          # else the watcher already killed it and said why
                    _log("{}: killing the editor".format(STATUS[code]))
                run.shutdown(kill_now=True)
                if run._copy_crashes() and code == EXIT_START:
                    run.out["notes"].append("the editor crashed while starting")
            else:
                run.shutdown()
        except KeyboardInterrupt:
            code = EXIT_TIMEOUT
            run.out["error"] = "interrupted"
            run.shutdown(kill_now=True)
        except Exception as exc:
            if run.limit is None:
                raise
            # The kill broke a call in a way the client does not wrap (a reply cut off mid-read).
            run.out["error"] = "{}: {}".format(type(exc).__name__, exc)
            run._collect_report()
            run.shutdown(kill_now=True)
        if run.limit is not None:
            # The kill made the editor's calls fail (lost connection, exit during start-up): report the limit.
            if run.out["error"] and run.out["error"] != run.limit[1]:
                run.out["notes"].append("after the kill: " + run.out["error"])
            run.out["error"] = run.limit[1]
            code = EXIT_TIMEOUT
        if run.proc is not None and run.proc.poll() is not None:
            run.check_saves()      # only once the editor is gone: before that the log may not be flushed
            run.check_log_errors()
        elif run.proc is not None:
            run.unchecked = "the editor was still running at the end, so its log was not read"
            run.out["notes"].append(run.unchecked)
        failures = run.out["save_failures"]
        if args.strict_saves and code == EXIT_OK and failures != []:
            code = EXIT_SCRIPT
            run.out["error"] = ("the script returned, but {} save-failure log line(s) were written (--strict-saves):"
                                "\n{}".format(len(failures), "\n".join(failures)) if failures else
                                "--strict-saves: the script's saves are unchecked: {}".format(
                                    run.unchecked or "this run's script markers are not in " + run.log_path))
        errors = run.out["log_errors"]
        if args.strict_log_errors and code == EXIT_OK and (errors is None or errors["before_script"] is None):
            code = EXIT_SCRIPT       # check_saves set unchecked for both: the log was not read, or no start marker
            run.out["error"] = "--strict-log-errors: the error records before the script's end are unknown: {}".format(
                run.unchecked)
        elif args.strict_log_errors and code == EXIT_OK and errors["before_script"] + errors["script"]:
            code = EXIT_SCRIPT
            early = log_errors_in_log(run.read_log(), run.marker, before_end=True)    # the records it fails on
            run.out["error"] = ("the script returned, but the editor log has {} error record(s) before the script's "
                                "end (--strict-log-errors):\n{}".format(early["count"], "\n".join(early["lines"])))
    finally:
        run.out["exit_code"] = code
        limited = run.limit is not None and code == EXIT_TIMEOUT
        run.out["status"] = run.limit[0] if limited else STATUS.get(code, "error")
        run.cleanup()
        run.timings["total_s"] = round(time.monotonic() - t0, 1)
        run.out["timings"] = run.timings
        with open(os.path.join(run.run_dir, "result.json"), "w", encoding="utf-8") as handle:
            json.dump(run.out, handle, indent=1)
        print(json.dumps(run.out))
        sys.stdout.flush()
    return code


if __name__ == "__main__":
    sys.exit(main())
