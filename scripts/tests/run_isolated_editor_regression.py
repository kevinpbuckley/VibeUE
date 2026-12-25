"""Live checks for scripts/run_isolated_editor.py (#720) against a real project. Starts eighteen private
editors and a few commandlets.

    python scripts/tests/run_isolated_editor_regression.py --project C:/Host/Host.uproject [--priority idle]

Use a small host project with VibeUE, ModelContextProtocol and ToolsetRegistry enabled, never a project someone is
working in: the runs start full editors, and the save checks create, block and delete a test asset under
/Game/VibeUETests (a writable, disposable host; a save run that times out or crashes can leave its RunnerSave_*
folder there, possibly read-only). Prints one PASS / FAIL line per check, exits 1 on any
failure. About twelve minutes on a blank UE 5.9 host.

Checks: a script with --args returns its result and its vibeue.report() (exit 0, Unicode intact); a second run makes no
pip install (no Intermediate/PipInstall in its UserDir, the shared pip folder unchanged); a script that raises returns
its traceback (exit 1); a hung editor is killed at --timeout with its log kept (exit 2); two runs at once get
different ports; a script that quits the editor itself counts as ok. Then --commandlet (also alone with
--commandlet-only): the result, --args and report come back with VibeUE's toolsets registered and exec_tool working,
a raise returns only the script's traceback, a hang is killed, --map is a usage error; a renderer check (a material's
statistics) is refused under the default -nullrhi and works with --rhi offscreen (-AllowCommandletRendering), and the
--rhi defaults and switches are checked first on fakes, with no editor (in --scan-only).

Save failures: a script that saves a read-only (or, in --commandlet on Windows, locked) asset without checking the
bool still exits 0, and "save_failures" lists the engine's LogSavePackage lines for it, from the script's own part of
the log; with --strict-saves the same run is a script_error (exit 1); a clean save lists none. The log-scan rules
(scope markers, which lines count) are checked first on a fixed text, with no editor (alone: --scan-only).

Log errors: the scan of a whole log for error records (Error verbosity and LoadErrors, by part around the script
markers; not the English message log's page lines, not the runner's own toolset wait; mixed-stamp logs and German
page lines tested offline) and --strict-log-errors / --strict-saves on fakes, with no editor (in --scan-only); live
(alone: --log-errors-only): a map whose mesh file is gone, opened with --map, reports its LoadErrors before the
script and still exits 0, and with --strict-log-errors exits 1; a script that opens the same map after a clean editor
start reports them during the script and none before, as does a commandlet script that logs an error itself; a clean
map loaded with load_level in a commandlet (pinned to -language=en) passes --strict-log-errors.

Resource limits (alone: --limits-only, about eight minutes; memory on 64-bit Windows): offline, the stall rule on
fixed samples, the memory reader on this process, the watcher on fakes (which phase each limit applies in, a
commandlet past its result, an editor already gone, a phase change racing the kill), the script call on a fake
client (a limit firing as it returns, a reply cut off by the kill, a retry) and the options' usage errors.
Live: engine checks that an allocating script raises the editor's private memory and that blocking the game thread
shows in the health signal (a slow task as slowTask); an editor past --max-private-gb is killed (memory_limit,
exit 2) during the script, during start-up and in --commandlet; a game thread blocked longer than --max-stall is
killed (stalled, exit 2); an ordinary script, a slow task and an awaiting script longer than --max-stall are not.

Paths in --args (in the --commandlet checks): run from another folder (with a relative --project), a relative path
resolves in the engine's Binaries folder (the working directory) and an absolute one with spaces arrives intact; the
--args help and relative --project handling are checked with no editor (in --scan-only).
"""

import argparse
import json
import math
import os
import shutil
import subprocess
import sys
import tempfile
import threading
import time

HERE = os.path.dirname(os.path.abspath(__file__))
RUNNER = os.path.join(os.path.dirname(HERE), "run_isolated_editor.py")
sys.path.insert(0, os.path.dirname(HERE))
import vibeue_client  # noqa: E402

MEMORY = os.name == "nt" and sys.maxsize >= 2 ** 32     # where --max-private-gb works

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
    # Where paths in --args resolve: the working directory, the launch folder, and which of the given paths exist.
    "paths.py": (
        "import os\n"
        "import vibeue\n"
        "a = vibeue.run_args()\n"
        "{'cwd': os.getcwd(), 'launch_dir': unreal.Paths.launch_dir(), 'args': a,\n"
        " 'exists': {k: os.path.isfile(v) for k, v in a.items()}}\n"),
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
    # Allocates gb (--args gb=) in 256 MB steps, letting time pass between them, and holds it 3 s. The report after
    # each step says how far it got; private memory is read from the editor's own process (Windows).
    "alloc.py": (
        "import ctypes, os\n"
        "import vibeue\n"
        "class PMC(ctypes.Structure):\n"
        "    _fields_ = [('cb', ctypes.c_ulong), ('faults', ctypes.c_ulong)] + "
        "[(n, ctypes.c_size_t) for n in 'a b c d e f g h private'.split()]\n"
        "def private_gb():\n"
        "    k = ctypes.WinDLL('kernel32')\n"
        "    k.GetCurrentProcess.restype = ctypes.c_void_p\n"
        "    k.K32GetProcessMemoryInfo.argtypes = (ctypes.c_void_p, ctypes.c_void_p, ctypes.c_ulong)\n"
        "    c = PMC(); c.cb = ctypes.sizeof(c)\n"
        "    k.K32GetProcessMemoryInfo(k.GetCurrentProcess(), ctypes.byref(c), c.cb)\n"
        "    return c.private / 2.0 ** 30\n"
        "gb = float(vibeue.run_args().get('gb', '1.5'))\n"
        "out = {'pid': os.getpid(), 'start_gb': private_gb(), 'allocated_gb': 0.0}\n"
        "vibeue.report(out)\n"
        "held = []\n"
        "while out['allocated_gb'] < gb:\n"
        "    held.append(bytearray(256 * 2 ** 20))\n"
        "    out['allocated_gb'] = len(held) / 4.0\n"
        "    out['now_gb'] = private_gb()\n"
        "    vibeue.report(out)\n"
        "    await asyncio.sleep(0.25)\n"
        "await asyncio.sleep(3.0)\n"
        "out['end_gb'] = private_gb()\n"
        "del held\n"
        "out\n"),
    # Blocks the game thread for `sleep` seconds (--args sleep=) with a busy loop.
    "stall.py": (
        "import time\n"
        "import vibeue\n"
        "def busy(seconds):   # VibeUE refuses time.sleep; a busy loop blocks the game thread too\n"
        "    end = time.monotonic() + seconds\n"
        "    while time.monotonic() < end:\n"
        "        pass\n"
        "vibeue.report({'step': 'sleeping'})\n"
        "busy(float(vibeue.run_args().get('sleep', '40')))\n"
        "vibeue.report({'step': 'woke'})\n"
        "'woke'\n"),
    # What the health signal says during 16 s of blocking game-thread work and during a 16 s slow task (read right
    # after each, before the editor ticks again).
    "stallprobe.py": (
        "import json, os, time\n"
        "path = os.path.join(unreal.Paths.convert_relative_path_to_full(unreal.Paths.project_saved_dir()),\n"
        "                    'VibeUE', 'Signals', 'editor-{}-health.json'.format(os.getpid()))\n"
        "def health():\n"
        "    d = {}\n"
        "    for _ in range(20):   # it is replaced every ~5 s\n"
        "        try:\n"
        "            with open(path, encoding='utf-8') as f:\n"
        "                d = json.load(f)\n"
        "            break\n"
        "        except (OSError, ValueError):\n"
        "            busy(0.1)\n"
        "    return {'stall': d.get('gameThreadStallSeconds'), 'slowTask': d.get('slowTask')}\n"
        "def busy(seconds):   # VibeUE refuses time.sleep; a busy loop blocks the game thread too\n"
        "    end = time.monotonic() + seconds\n"
        "    while time.monotonic() < end:\n"
        "        pass\n"
        "busy(16)\n"
        "out = {'sleep': health()}\n"
        "with unreal.ScopedSlowTask(16, 'Working') as task:\n"
        "    for _ in range(16):\n"
        "        busy(1)\n"
        "        task.enter_progress_frame(1)\n"
        "    out['slow_task'] = health()\n"
        "out\n"),
    # Whether this process can render: a material's statistics need a renderer (they raise without one).
    "rhi_probe.py": (
        "out = {}\n"
        "try:\n"
        "    stats = unreal.MaterialEditingLibrary.get_statistics(\n"
        "        unreal.load_asset('/Engine/EngineMaterials/WorldGridMaterial'))\n"
        "    out['instructions'] = stats.num_pixel_shader_instructions\n"
        "except Exception as exc:\n"
        "    out['error'] = str(exc)\n"
        "out\n"),
    # 25 s of game-thread work inside a slow task that makes progress every second.
    "slowtask.py": (
        "import time\n"
        "def busy(seconds):   # VibeUE refuses time.sleep; a busy loop blocks the game thread too\n"
        "    end = time.monotonic() + seconds\n"
        "    while time.monotonic() < end:\n"
        "        pass\n"
        "with unreal.ScopedSlowTask(25, 'Working') as task:\n"
        "    for _ in range(25):\n"
        "        busy(1)\n"
        "        task.enter_progress_frame(1)\n"
        "'done'\n"),
    # 25 s that let frames pass.
    "awaitlong.py": (
        "for _ in range(25):\n"
        "    await asyncio.sleep(1)\n"
        "'done'\n"),
    # log_errors fixture (mode=make|open|openinscript|load|log|clean|cleanup): a clean plain level, and a plain level
    # with one actor whose mesh is a copy in the same folder, so deleting that file breaks the level's reference.
    "logerr_fixture.py": (
        "import os\n"
        "import vibeue\n"
        "a = vibeue.run_args()\n"
        "mode = a['mode']\n"
        "def file_of(path):\n"
        "    content = unreal.Paths.convert_relative_path_to_full(unreal.Paths.project_content_dir())\n"
        "    return os.path.normpath(os.path.join(content, path[len('/Game/'):]))\n"
        "out = {'mode': mode}\n"
        "if mode == 'make':\n"
        "    root = a['root']\n"
        "    levels = unreal.get_editor_subsystem(unreal.LevelEditorSubsystem)\n"
        "    clean = levels.new_level(root + '/L_Clean', False) and levels.save_current_level()\n"
        "    mesh = unreal.EditorAssetLibrary.duplicate_asset('/Engine/BasicShapes/Cube', root + '/SM_LogErr')\n"
        "    made = levels.new_level(root + '/L_LogErr', False)\n"
        "    actors = unreal.get_editor_subsystem(unreal.EditorActorSubsystem)\n"
        "    actor = actors.spawn_actor_from_class(unreal.StaticMeshActor, unreal.Vector(0, 0, 0))\n"
        "    actor.static_mesh_component.set_static_mesh(mesh)\n"
        "    saved = mesh and made and unreal.EditorAssetLibrary.save_asset(root + '/SM_LogErr', False)\n"
        "    out['saved'] = bool(clean and saved and levels.save_current_level())\n"
        "    out['mesh_file'] = file_of(root + '/SM_LogErr') + '.uasset'\n"
        "    out['level_file'] = file_of(root + '/L_LogErr') + '.umap'\n"
        "    out['clean_file'] = file_of(root + '/L_Clean') + '.umap'\n"
        "elif mode == 'open':\n"
        "    world = unreal.get_editor_subsystem(unreal.UnrealEditorSubsystem).get_editor_world()\n"
        "    out['open'] = world.get_name() == 'L_LogErr'\n"
        "elif mode == 'load':\n"
        "    out['loaded'] = unreal.load_asset(a['level']) is not None\n"
        "elif mode == 'openinscript':\n"
        "    levels = unreal.get_editor_subsystem(unreal.LevelEditorSubsystem)\n"
        "    policy = getattr(unreal, 'LevelEditorUnsavedChangesPolicy', None)\n"
        "    load = (lambda p: levels.load_level(p, policy.DISCARD)) if policy else levels.load_level\n"
        "    out['open'] = bool(load(a['level']))\n"
        "    for _ in range(10):   # the loader's explanation is queued for the game thread: let frames pass\n"
        "        await asyncio.sleep(0.05)\n"
        "elif mode == 'log':\n"
        "    unreal.log_error('RunnerLogErr synthetic error')\n"
        "elif mode == 'cleanup':\n"
        "    root = a['root']\n"
        "    if not root.startswith('/Game/RunnerTests/LogErr_') or '..' in root:\n"
        "        raise ValueError('not a test folder: ' + root)\n"
        "    folder = file_of(root)\n"
        "    names = [n for n in (os.listdir(folder) if os.path.isdir(folder) else [])]\n"
        "    out['unexpected'] = [n for n in names if n not in ('SM_LogErr.uasset', 'L_LogErr.umap', 'L_Clean.umap')]\n"
        "    for n in names:\n"
        "        if n not in out['unexpected']:\n"
        "            os.remove(os.path.join(folder, n))\n"
        "    if os.path.isdir(folder) and not os.listdir(folder):\n"
        "        os.rmdir(folder)\n"
        "    out['removed'] = not os.path.exists(folder)\n"
        "out\n"),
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

# A whole log as the runner reads it for log_errors: records before, during and after this run's script.
_ERR_LOG = (
    "LogInit: Display: Running engine for game: Host\n"
    "LogInit: Error: an early unstamped error\n"
    "[2026.01.01-00.00.00:000][  0]LoadErrors: Error: /Game/T/SM_Gone : Failed to load '/Game/T/SM_Gone': "
    "Can't find file. /Game/T/L_Map\n"
    "[2026.01.01-00.00.00:000][  0]LoadErrors: Failed to load /Game/T/SM_Gone Referenced by StaticMeshComponent0\n"
    "[2026.01.01-00.00.00:000][  0]LogLinker: Warning: Failed to load '/Game/T/SM_Gone': Can't find file.\n"
    "[2026.01.01-00.00.00:000][  0]LogToolsetRegistry: Error: Toolset 'PYTOOLSET' not found. Closest: X\n"
    "[2026.01.01-00.00.01:000][  1]LogPython: VibeUE run RUNID script start\n"
    "[2026.01.01-00.00.02:000][  2]LogPython: Error: synthetic error\n"
    "continued on a second line\n"
    "LogBlueprint: Error: quoted inside the message above, not a record\n"
    "[2026.01.01-00.00.02:000][  2]LogPython: Error: synthetic error\n"
    "[2026.01.01-00.00.03:000][  3]LogTemp: Warning: Error: a warning whose text starts with Error\n"
    "[2026.01.01-00.00.03:000][  3]LogTemp: Display: Error: displayed\n"
    "[2026.01.01-00.00.04:000][  4]LogSavePackage: Error: Error saving 'D:/P/Content/A.uasset'\n"
    "[2026.01.01-00.00.04:000][  4]LogErrorsAreFun: an Error: in the middle\n"
    "[2026.01.01-00.00.04:000][  4]LogToolsetRegistry: Error: Toolset 'PYTOOLSET' not found. Closest: X\n"
    "[2026.01.01-00.00.05:000][  5]LogPython: VibeUE run RUNID script end\n"
    "[2026.01.01-00.00.06:000][  6]LogExit: Error: after the script\n")
_ERR_LINES = ["LogInit: Error: an early unstamped error",
              "LoadErrors: Error: /Game/T/SM_Gone : Failed to load '/Game/T/SM_Gone': Can't find file. /Game/T/L_Map",
              "LoadErrors: Failed to load /Game/T/SM_Gone Referenced by StaticMeshComponent0",
              "LogPython: Error: synthetic error",
              "LogSavePackage: Error: Error saving 'D:/P/Content/A.uasset'",
              "LogToolsetRegistry: Error: Toolset 'PYTOOLSET' not found. Closest: X",
              "LogExit: Error: after the script"]
# What a commandlet's message log writes at Log verbosity (MessageLog.cpp FBasicMessageLog): not errors. The last
# two look alike but are not its lines (another verbosity, more text), so they count.
_PAGE_LOG = (
    "[2026.01.01-00.00.00:000][  0]LoadErrors: New Page: Loading map: L_Map.umap\n"
    "[2026.01.01-00.00.00:000][  0]LoadErrors: Set Current Page: 2\n"
    "[2026.01.01-00.00.00:000][  0]LoadErrors: Notify: Loading finished\n"
    "[2026.01.01-00.00.00:000][  0]LoadErrors: Open Log\n"
    "[2026.01.01-00.00.00:000][  0]LoadErrors: New Page: \n"
    "[2026.01.01-00.00.00:000][  0]LoadErrors: Warning: New Page: a warning that starts like a page\n"
    "[2026.01.01-00.00.00:000][  0]LoadErrors: Open Log failed for /Game/T/L_Map\n")
# Stamped startup followed by unstamped script markers and failures (round-2 regression: must not report clean).
_MIXED_STAMP_LOG = (
    "[2026.01.01-00.00.00:000][  0]LogInit: Display: startup with stamp\n"
    "LogPython: VibeUE run RUNID script start\n"
    "LogSavePackage: Error: Cannot remove 'D:/P/Content/A.uasset'\n"
    "LogSavePackage: Warning: Failed to move 'A.uasset'\n"
    "LogPython: VibeUE run RUNID script end\n")
_MIXED_SAVES = [
    "LogSavePackage: Error: Cannot remove 'D:/P/Content/A.uasset'",
    "LogSavePackage: Warning: Failed to move 'A.uasset'",
]
# Localised commandlet page lines are NOT skipped (English-only documented limitation).
_GERMAN_PAGE_LOG = (
    "[2026.01.01-00.00.00:000][  0]LoadErrors: Neue Seite: Karte wird geladen: L_Map.umap\n")

RESULTS = []


def check(name, expected, actual):
    ok = expected == actual
    RESULTS.append(ok)
    print("{} {}: expected {!r}, got {!r}".format("PASS" if ok else "FAIL", name, expected, actual))
    sys.stdout.flush()


def run(project, script, extra, folder, cwd=None):
    cmd = [sys.executable, "-I", RUNNER, "--project", os.path.abspath(project),
           "--script", os.path.join(folder, script)] + extra
    proc = subprocess.run(cmd, capture_output=True, timeout=1800, cwd=cwd)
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


def commandlet_crlf_unit_checks():
    """--commandlet --exec writes the inline script with newline='' so CRLF does not become \r\r\n on Windows."""
    import run_isolated_editor as runner
    source = "x = 1\r\nraise ValueError('crlf line 2')\r\n"

    class Proc(object):
        pid = 0x7FFFFFF1

        def __init__(self, command, **kwargs):
            pass

        def poll(self):
            return 0

    folder = tempfile.mkdtemp(prefix="crlf-")
    real_popen = runner.subprocess.Popen
    runner.subprocess.Popen = Proc
    try:
        args = runner.parse_args(["--project", os.path.join(folder, "Host.uproject"),
                                  "--commandlet", "--exec", source, "--runs-dir", os.path.join(folder, "runs")])
        run_obj = runner.Run(args, os.path.join(folder, "Host.uproject"), folder)
        try:
            run_obj.launch()
            with open(run_obj.script_file, "rb") as handle:
                raw = handle.read()
        finally:
            run_obj.cleanup()
        check("commandlet --exec CRLF: inline script keeps single CRLF (no \\r\\r\\n)",
              source.encode("utf-8"), raw)
    except Exception as exc:
        check("commandlet --exec CRLF: inline script keeps single CRLF (no \\r\\r\\n)",
              source.encode("utf-8"), "raised {}: {}".format(type(exc).__name__, exc))
    finally:
        runner.subprocess.Popen = real_popen
        shutil.rmtree(folder, ignore_errors=True)


def commandlet_crlf_checks(project, priority):
    """--commandlet --exec with CRLF: a second-line exception reports line 2 (not line 3)."""
    source = "x = 1\r\nraise ValueError('crlf probe')"
    cmd = [sys.executable, "-I", RUNNER, "--project", os.path.abspath(project),
           "--commandlet", "--priority", priority, "--timeout", "300", "--exec", source]
    proc = subprocess.run(cmd, capture_output=True, timeout=1800)
    lines = [line for line in proc.stdout.decode("utf-8", "replace").splitlines() if line.strip()]
    try:
        out = json.loads(lines[-1])
    except (IndexError, ValueError):
        out = {"unparsed": proc.stdout.decode("utf-8", "replace")[-2000:]}
    error = out.get("error") or ""
    # The traceback's frame lines ('  File "...", line N, in <module>'); \r\r\n would make it line 3.
    frames = [line.split('", line ', 1)[1].split(",", 1)[0] for line in error.splitlines()
              if line.lstrip().startswith('File "') and '", line ' in line]
    check("commandlet --exec CRLF: second-line exception reports line 2",
          (1, ["2"], True), (proc.returncode, frames, "ValueError: crlf probe" in error))


def scan_checks():
    """The log scan alone, on a fixed text: no editor."""
    commandlet_crlf_unit_checks()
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


def _err_log(runner):
    """_ERR_LOG with the real name of the toolset the runner waits for."""
    return _ERR_LOG.replace("PYTOOLSET", runner.vibeue_client.PYTHON_TOOLSET)


def log_error_scan_checks():
    """The whole-log error scan on fixed texts, and --strict-log-errors on fakes: no editor."""
    import run_isolated_editor as runner
    scan = getattr(runner, "log_errors_in_log", None)
    if scan is None:
        check("log errors: runner has log_errors_in_log", "present", "missing")
        strict_log_checks(runner)      # main() exists either way: these fail for what they check
        return
    marker, log = "VibeUE run RUNID", _err_log(runner)
    tool = "LogToolsetRegistry: Error: Toolset '{}' not found. Closest: X".format(runner.vibeue_client.PYTHON_TOOLSET)
    lines = [tool if line.startswith("LogToolsetRegistry") else line for line in _ERR_LINES]
    check("log errors: error records by part, LoadErrors at any verbosity, distinct lines, the runner's own "
          "toolset wait not counted before the script",
          {"count": 8, "before_script": 3, "script": 4, "after_script": 1, "lines": lines, "lines_omitted": 0},
          scan(log, marker))
    check("log errors: no start marker counts the whole log, parts unknown (None)",
          {"count": 9, "before_script": None, "script": None, "after_script": None,
           "lines": lines[:3] + [tool] + lines[3:5] + lines[6:], "lines_omitted": 0}, scan(log, "VibeUE run MISSING"))
    no_end = log.split("[2026.01.01-00.00.05")[0] + "[2026.01.01-00.00.09:000][  9]LogPython: Error: late\n"
    check("log errors: no end marker (the script quit the editor) counts to the end as the script's",
          (3, 5, 0), tuple(scan(no_end, marker)[k] for k in ("before_script", "script", "after_script")))
    fake_end = log.replace("continued on a second line\n", "LogPython: VibeUE run RUNID script end\n")
    check("log errors: an unstamped end marker inside a stamped log does not end the script's part",
          (3, 4, 1), tuple(scan(fake_end, marker)[k] for k in ("before_script", "script", "after_script")))
    clean = "".join(line + "\n" for line in log.splitlines() if "Error" not in line and "LoadErrors" not in line)
    check("log errors: a log without error records", {"count": 0, "before_script": 0, "script": 0, "after_script": 0,
                                                       "lines": [], "lines_omitted": 0}, scan(clean, marker))
    many = "".join("[2026.01.01-00.00.0{}:000][  1]LogTemp: Error: number {}\n".format(i % 10, i) for i in range(25))
    got = scan(many + "[2026.01.01-00.00.09:000][  1]LogTemp: Error: number 0\n", marker)
    check("log errors: 20 distinct lines kept, the rest counted", (26, 20, ["LogTemp: Error: number 19"], 5),
          (got["count"], len(got["lines"]), got["lines"][-1:], got["lines_omitted"]))
    got = scan(_PAGE_LOG, marker)
    check("log errors: the message log's page lines (New Page, Set Current Page, Notify, Open Log, an empty title) "
          "are not errors; the same text at Warning or a longer line is",
          (2, ["LoadErrors: Warning: New Page: a warning that starts like a page",
               "LoadErrors: Open Log failed for /Game/T/L_Map"]), (got["count"], got["lines"]))
    got = scan(_GERMAN_PAGE_LOG, marker)
    check("log errors: a German page line is counted (English-only page-line skip limitation)",
          (1, ["LoadErrors: Neue Seite: Karte wird geladen: L_Map.umap"]), (got["count"], got["lines"]))
    check("save failures: mixed-stamp log (stamped startup, unstamped markers) keeps script failures",
          _MIXED_SAVES, runner.save_failures_in_log(_MIXED_STAMP_LOG, marker))
    got = scan(_MIXED_STAMP_LOG, marker)
    check("log errors: mixed-stamp log (stamped startup, unstamped markers) keeps script error",
          (1, 0, 1, 0, [_MIXED_SAVES[0]]),
          (got["count"], got["before_script"], got["script"], got["after_script"], got["lines"]))
    other = "[2026.01.01-00.00.00:000][  0]LogToolsetRegistry: Error: Toolset 'OtherToolset' not found. Closest: X"
    own = log.split("\n")[5]
    got = scan("\n".join([other, own, log.split("\n")[6], log.split("\n")[16]]) + "\n", marker)
    check("log errors: before the script only the runner's own toolset wait is skipped, not another toolset's error",
          (1, 0, ["LogToolsetRegistry: Error: Toolset 'OtherToolset' not found. Closest: X"]),
          (got["before_script"], got["script"], got["lines"]))
    diag = "\n".join([log.split("\n")[6],
                       "[2026.01.01-00.00.02:000][  2]LogSavePackage: Warning: /Game/T/A did not call Super::PreSave",
                       "[2026.01.01-00.00.02:000][  2]LogSavePackage: Warning: Failed to move 'D:/P/Content/A.uasset'",
                       log.split("\n")[16]]) + "\n"
    moved = "LogSavePackage: Warning: Failed to move 'D:/P/Content/A.uasset'"
    check("save failures (the shared record parser): a LogSavePackage warning is listed only for a failed write",
          [moved], runner.save_failures_in_log(diag, marker))
    spaces = " " * 40000
    long_log = (log.split("\n")[6] + "\n[2026.01.01-00.00.02:000][  2]LogTemp: Error: x" + spaces + "y\n"
                "[2026.01.01-00.00.02:000][  2]LogSavePackage: Error: x" + spaces + "y\n" + log.split("\n")[16] + "\n")
    t0 = time.monotonic()
    got, saves = scan(long_log, marker), runner.save_failures_in_log(long_log, marker)
    elapsed = time.monotonic() - t0
    check("log errors: two records with 40000 spaces inside are scanned in under 1 s by both scans, and counted",
          (True, 2, 1), (elapsed < 1.0, got["script"], len(saves or [])))
    print("     two 40000-space records: {:.3f} s".format(elapsed))
    strict_log_checks(runner)


def strict_log_checks(runner):
    """main() with --strict-log-errors / --strict-saves (and without) on fake runs: no editor."""
    import contextlib
    import io

    class Proc(object):
        pid = 1
        returncode = 0

        def poll(self):
            return 0

    def fake(log_text):
        class Logged(runner.Run):
            """main() with a script that returned ok and a log the test wrote."""

            def launch(self):
                os.makedirs(self.userdir)
                self.proc = Proc()
                if log_text is not None:
                    with open(self.log_path, "w", encoding="utf-8") as handle:
                        handle.write(log_text.replace("RUNID", os.path.basename(self.run_dir)))

            def wait_ready(self):
                pass

            def run_script(self):
                return runner.EXIT_OK

            def shutdown(self, kill_now=False):
                pass
        return Logged

    log = _err_log(runner)
    after_only = "\n".join(line for line in log.splitlines() if ("Error" not in line and "LoadErrors" not in line)
                           or "after the script" in line) + "\n"
    unmarked = "\n".join(line for line in after_only.splitlines() if " script " not in line
                         and "Error" not in line) + "\n"
    folder = tempfile.mkdtemp(prefix="strict-")
    real = runner.Run, runner.find_engine
    try:
        with open(os.path.join(folder, "Host.uproject"), "w") as handle:
            handle.write("{}")
        runner.find_engine = lambda *args, **kwargs: folder
        # (label, log text, options, (exit, status, before_script, script), in "error", not in "error")
        cases = (
            ("errors before the script, default: still ok", log, [], (0, "ok", 3, 4), None, None),
            ("errors before and after the script's end, --strict-log-errors: script_error naming only those before",
             log, ["--strict-log-errors"], (1, "script_error", 3, 4), "LoadErrors: Error: /Game/T/SM_Gone",
             "after the script"),
            ("errors only after the script, --strict-log-errors: ok", after_only, ["--strict-log-errors"],
             (0, "ok", 0, 0), None, None),
            ("no start marker and no error record, --strict-log-errors: script_error (the script's part unknown)",
             unmarked, ["--strict-log-errors"], (1, "script_error", None, None), "script markers are not in", None),
            ("no log file, --strict-log-errors: script_error (not read)", None, ["--strict-log-errors"],
             (1, "script_error", None, None), "could not be read", None),
            ("mixed-stamp log with save failure and failed-move warning, --strict-saves: script_error",
             _MIXED_STAMP_LOG, ["--strict-saves"], (1, "script_error", 0, 1),
             "Failed to move 'A.uasset'", None),
            ("mixed-stamp log with save failure, --strict-log-errors: script_error",
             _MIXED_STAMP_LOG, ["--strict-log-errors"], (1, "script_error", 0, 1),
             "Cannot remove 'D:/P/Content/A.uasset'", None))
        for label, text, extra, expected, named, unnamed in cases:
            runner.Run = fake(text)
            printed = io.StringIO()
            try:
                with contextlib.redirect_stdout(printed):
                    code = runner.main(["--project", folder, "--exec", "1", "--runs-dir", os.path.join(folder, "runs")]
                                       + extra)
                out = json.loads(printed.getvalue().strip().splitlines()[-1])
                errors = out.get("log_errors") or {}
                got = (code, out["status"], errors.get("before_script"), errors.get("script"))
                error = out.get("error") or ""
                if (named and named not in error) or (unnamed and unnamed in error):
                    got += ("error: " + repr(error),)
                if text is _MIXED_STAMP_LOG and (out.get("save_failures") != _MIXED_SAVES
                                                 or errors.get("lines") != [_MIXED_SAVES[0]]):
                    got += ("saves/err_lines: " + repr((out.get("save_failures"), errors.get("lines"))),)
            except Exception as exc:
                got = "raised {}: {}".format(type(exc).__name__, exc)
            check("log errors: main: " + label, expected, got)
    finally:
        runner.Run, runner.find_engine = real
        shutil.rmtree(folder, ignore_errors=True)


def _count_in_log(path, text):
    """How many lines of a run's editor.log contain text (None when it cannot be read)."""
    try:
        with open(path or "", "r", encoding="utf-8-sig", errors="replace") as handle:
            return sum(text in line for line in handle)
    except OSError:
        return None


def limit_unit_checks():
    """The --max-stall rule and the memory reader on fixed input, and the options' usage errors: no editor."""
    try:
        import run_isolated_editor as runner
        stall, memory = runner.stall_seconds, runner.ProcessMemory
    except (ImportError, AttributeError) as exc:
        check("limits: runner has stall_seconds and ProcessMemory", "present", repr(exc))
        stall = memory = None
    if stall is not None:
        sample = {"pid": 7, "gameThreadStallSeconds": 12.5, "slowTask": False, "modal": False}
        cases = [
            ("a stall at the limit", dict(sample, gameThreadStallSeconds=10.0), 4.0, 30.0, 10.0),
            ("a stall above the limit", sample, 4.0, 30.0, 12.5),
            ("a stall below the limit", dict(sample, gameThreadStallSeconds=9.9), 4.0, 30.0, None),
            ("a slow task is open", dict(sample, slowTask=True), 4.0, 30.0, None),
            ("a modal dialog is open", dict(sample, modal=True), 4.0, 30.0, None),
            ("another pid's sample", dict(sample, pid=8), 4.0, 30.0, None),
            ("a sample 20 s old", sample, 20.0, 30.0, None),
            ("a sample from before the script", sample, 4.0, -1.0, None),
            ("stall time from before the script", dict(sample, gameThreadStallSeconds=60.0), 4.0, 8.0, None),
            ("only the script's part counts", dict(sample, gameThreadStallSeconds=60.0), 4.0, 11.0, 11.0),
            ("no stall field (an older VibeUE)", {"pid": 7}, 4.0, 30.0, None),
            ("no slowTask / modal flags (an older VibeUE)", {"pid": 7, "gameThreadStallSeconds": 12.5}, 4.0, 30.0,
             None),
            ("an infinite stall", dict(sample, gameThreadStallSeconds=float("inf")), 4.0, 30.0, None),
            ("not a JSON object", ["pid", 7], 4.0, 30.0, None),
        ]
        for label, given, age, since, expected in cases:
            check("limits: stall rule: " + label, expected, stall(given, 10.0, 7, age, since))
    if memory is not None and MEMORY:
        own = memory(os.getpid())
        reading = own.read()
        own.close()
        check("limits: memory reader: this process's private and peak bytes", True,
              bool(reading) and 0 < reading[0] <= reading[1])
        gone = memory(0x7FFFFFF0)
        check("limits: memory reader: no such process reads None", None, gone.read())
        gone.close()
    for label, extra in (("--max-stall with --commandlet", ["--max-stall", "10", "--commandlet"]),
                         ("--max-stall 0", ["--max-stall", "0"]),
                         ("--max-private-gb -1", ["--max-private-gb", "-1"]),
                         ("--max-private-gb nan", ["--max-private-gb", "nan"]),
                         ("--max-stall inf", ["--max-stall", "inf"]),
                         ("--max-private-gb inf", ["--max-private-gb", "inf"])) + (
                            () if MEMORY else (("--max-private-gb off 64-bit Windows", ["--max-private-gb", "8"]),)):
        proc = subprocess.run([sys.executable, "-I", RUNNER, "--project", HERE, "--exec", "1"] + extra,
                              capture_output=True, timeout=120)
        check("limits: usage error: " + label, (64, True),
              (proc.returncode, b"error: --max-" in proc.stderr))
    if stall is not None and hasattr(runner, "Run"):
        watch_checks(runner)
        script_call_checks(runner)
        shutdown_checks(runner)


def script_call_checks(runner):
    """Run.run_script on a fake MCP client: what a limit kill does to the call's outcome (no editor)."""
    import http.client

    calls = []

    class Client(object):
        def __init__(self, *args, **kwargs):
            pass

        def call_exact(self, toolset, tool, arguments):
            calls.append(run.phase)
            return step.pop(0)()

    def limit_then(value):
        def act():
            run.limit = ("stalled", "the game thread did not tick")
            if isinstance(value, Exception):
                raise value
            return value
        return act

    folder = tempfile.mkdtemp(prefix="call-")
    real_client, real_sleep = runner.Client, runner.time.sleep
    sleeps = []
    runner.Client = Client
    runner.time.sleep = lambda seconds: sleeps.append(run.phase)
    try:
        def call(steps):
            fresh = runner.Run.__new__(runner.Run)
            fresh.args = argparse.Namespace(timeout=60.0, start_timeout=60.0, max_private_gb=None, max_stall=None,
                                            commandlet=False)
            fresh.out = {"port": 1, "result": None, "report": None, "error": None, "notes": []}
            fresh.timings, fresh.limit, fresh.phase = {}, None, "start"
            fresh.watch_lock, fresh.userdir = threading.Lock(), folder
            fresh.report_path = os.path.join(folder, "report.json")
            with open(fresh.report_path, "w") as handle:
                json.dump({"step": "reported"}, handle)
            marks = []
            fresh._script_source = lambda: "1"
            fresh._mark = lambda url, what: marks.append(what)
            del calls[:], sleeps[:]
            step[:] = steps
            return fresh, marks

        step = []
        run, marks = call([limit_then(("1", False, None))])
        code = run.run_script()
        check("limits: script call: a limit firing as the call returns: exit 2, no result, report kept, no end marker",
              (runner.EXIT_TIMEOUT, None, {"step": "reported"}, ["start"]),
              (code, run.out["result"], run.out["report"], marks))
        run, marks = call([limit_then(http.client.IncompleteRead(b""))])
        try:
            run.run_script()
            raised = None
        except http.client.IncompleteRead:
            raised = "IncompleteRead"
        check("limits: script call: a reply cut off by the kill: raised to main, phase after, script_s kept",
              ("IncompleteRead", "after", True), (raised, run.phase, "script_s" in run.timings))
        run, marks = call([lambda: ("Toolset 'PythonTools' not found".replace("PythonTools",
                                    runner.vibeue_client.PYTHON_TOOLSET), True, None),
                           lambda: ("1", False, None)])
        code = run.run_script()
        check("limits: script call: the toolset retry waits in phase start, each call in phase script",
              (runner.EXIT_OK, ["start"], ["script", "script"]), (code, sleeps, calls))

        class Exited(object):
            returncode = 1

            def wait(self, timeout=None):
                return 1

        run, _ = call([])
        run.proc, run.t_launch, run.limit = Exited(), time.monotonic(), ("memory_limit", "above the limit")
        run.result_path = os.path.join(folder, "script_result.json")
        with open(run.result_path, "w") as handle:
            json.dump({"ok": True, "result": 5}, handle)
        check("limits: commandlet outcome: a limit kill as the result appeared: exit 2, no result, report kept",
              (runner.EXIT_TIMEOUT, None, {"step": "reported"}),
              (run.run_commandlet(), run.out["result"], run.out["report"]))
    finally:
        runner.Client, runner.time.sleep = real_client, real_sleep
        shutil.rmtree(folder, ignore_errors=True)


def shutdown_checks(runner):
    """Run.shutdown and main() once a limit killed the editor, on fakes (no editor)."""
    import contextlib
    import http.client
    import io

    quits = []

    class Proc(object):
        pid = 1
        returncode = None

        def __init__(self, alive):
            self.alive = alive

        def poll(self):
            return None if self.alive else 0

        def wait(self, timeout=None):
            self.alive = False
            return 0

    class Client(object):
        def __init__(self, *args, **kwargs):
            pass

        def quit_editor(self, **kwargs):
            quits.append(state["run"].phase)
            state["run"].proc.alive = False

    class Cut(runner.Run):
        """main() with a script whose reply the kill cut off mid-read."""

        def launch(self):
            os.makedirs(self.userdir)
            self.proc = Proc(False)

        def wait_ready(self):
            pass

        def run_script(self):
            with open(self.report_path, "w") as handle:
                json.dump({"step": "reported"}, handle)
            self.limit = ("memory_limit", "reached 9 GB, above --max-private-gb 8")
            raise http.client.IncompleteRead(b"")

        def check_saves(self):
            pass

    def killed(pid):
        state["run"].proc.alive = False

    state = {}
    folder = tempfile.mkdtemp(prefix="cut-")
    real = runner.Client, runner.kill_tree, runner.Run, runner.find_engine
    runner.Client, runner.kill_tree = Client, killed
    try:
        results = []
        for limit in (None, ("stalled", "the game thread did not tick")):
            run = state["run"] = runner.Run.__new__(runner.Run)
            run.args = argparse.Namespace(commandlet=False, quit_wait=5.0)
            run.out = {"port": 1, "notes": []}
            run.timings, run.limit, run.phase = {}, limit, "script"
            run.watch_lock, run.userdir, run.proc = threading.Lock(), folder, Proc(True)
            del quits[:]
            run.shutdown()
            results.append((list(quits), run.phase))
        check("limits: shutdown: a graceful quit in phase after; none once a limit killed the editor",
              [(["after"], "after"), ([], "after")], results)

        with open(os.path.join(folder, "Host.uproject"), "w") as handle:
            handle.write("{}")
        runner.Run, runner.find_engine = Cut, lambda *args, **kwargs: folder
        printed = io.StringIO()
        try:
            with contextlib.redirect_stdout(printed):
                code = runner.main(["--project", folder, "--exec", "1", "--runs-dir", os.path.join(folder, "runs")])
            out = json.loads(printed.getvalue().strip().splitlines()[-1])
            got = (code, out["status"], out["error"], out["report"],
                   any(n.startswith("after the kill: IncompleteRead") for n in out["notes"]))
        except Exception as exc:
            got = "raised {}".format(type(exc).__name__)
        check("limits: main: a reply cut off by the kill reports the limit and keeps the report",
              (runner.EXIT_TIMEOUT, "memory_limit", "reached 9 GB, above --max-private-gb 8", {"step": "reported"},
               True), got)
    finally:
        runner.Client, runner.kill_tree, runner.Run, runner.find_engine = real
        shutil.rmtree(folder, ignore_errors=True)


def watch_checks(runner):
    """Run._watch on fakes, a few tenths of a second each: what it kills, when, and what it records (no editor)."""
    gb = 2 ** 30

    class Proc(object):
        pid = 4242

        def __init__(self, alive):
            self.alive = alive

        def poll(self):
            return None if self.alive else 0

    class Memory(object):
        def __init__(self, private, stop=None):
            self.private = private
            self.stop = stop         # set: reads fail once the watch ends (the process is gone)
            self.closed = False

        def read(self):
            if self.private is None or (self.stop is not None and self.stop.is_set()):
                return None
            return self.private, self.private + 256 * 2 ** 20

        def close(self):
            self.closed = True

    killed = []
    real_kill, real_stall = runner.kill_tree, runner.stall_seconds
    runner.kill_tree = killed.append
    userdir = tempfile.mkdtemp(prefix="watch-")
    signals = os.path.join(userdir, "Saved", "VibeUE", "Signals")
    os.makedirs(signals)
    health = os.path.join(signals, "editor-4242-health.json")

    def watch(phase, private=None, max_gb=None, max_stall=None, stall=None, commandlet=False, result=False,
              alive=True, race=None, interval=0.05, last_read_fails=False):
        run = runner.Run.__new__(runner.Run)
        run.args = argparse.Namespace(max_private_gb=max_gb, max_stall=max_stall, commandlet=commandlet)
        run.userdir, run.proc, run.phase, run.limit = userdir, Proc(alive), phase, None
        run.out = {"peak_private_gb": None, "notes": []}
        run.script_wall = time.time() - 30.0
        run.watch_lock, run.watch_stop, run.watch_interval = threading.Lock(), threading.Event(), interval
        run.result_path = os.path.join(userdir, "script_result.json")
        if result:
            with open(run.result_path, "w") as handle:
                handle.write("{}")
        elif os.path.exists(run.result_path):
            os.remove(run.result_path)
        if stall is None:
            if os.path.exists(health):
                os.remove(health)
        else:
            with open(health, "w") as handle:
                json.dump({"pid": 4242, "gameThreadStallSeconds": stall, "slowTask": False, "modal": False}, handle)
        if race:     # between the watcher's reading and its kill: the script returns / the result appears
            def raced(*args):
                if race == "phase":
                    run.phase = "after"
                else:
                    with open(run.result_path, "w") as handle:
                        handle.write("{}")
                return real_stall(*args)
            runner.stall_seconds = raced
        del killed[:]
        timer = threading.Timer(0.6, run.watch_stop.set)
        timer.start()
        memory = Memory(private, run.watch_stop if last_read_fails else None)
        try:
            run._watch(memory)
        finally:
            timer.cancel()
            runner.stall_seconds = real_stall
        return (run.limit or (None,))[0], list(killed), run, memory

    try:
        for label, kwargs, expected in (
                ("memory past the limit during start-up", dict(phase="start", private=9 * gb, max_gb=8),
                 ("memory_limit", [4242])),
                ("memory past the limit during the script", dict(phase="script", private=9 * gb, max_gb=8),
                 ("memory_limit", [4242])),
                ("memory below the limit", dict(phase="script", private=7 * gb, max_gb=8), (None, [])),
                ("memory past the limit after the script", dict(phase="after", private=9 * gb, max_gb=8),
                 (None, [])),
                ("memory past the limit, the editor already gone",
                 dict(phase="script", private=9 * gb, max_gb=8, alive=False), (None, [])),
                ("a commandlet past the limit once it wrote its result",
                 dict(phase="start", private=9 * gb, max_gb=8, commandlet=True, result=True), (None, [])),
                ("a commandlet past the limit before its result",
                 dict(phase="start", private=9 * gb, max_gb=8, commandlet=True), ("memory_limit", [4242])),
                ("a stall during the script", dict(phase="script", max_stall=10, stall=12.0), ("stalled", [4242])),
                ("a stall during start-up", dict(phase="start", max_stall=10, stall=12.0), (None, [])),
                ("a stall as the script returns (phase changes before the kill)",
                 dict(phase="script", max_stall=10, stall=12.0, race="phase"), (None, [])),
                ("a commandlet's result appearing as the kill is decided",
                 dict(phase="script", max_stall=10, stall=12.0, commandlet=True, race="result"), (None, [])),
                ("no limits", dict(phase="script", private=9 * gb, stall=60.0), (None, []))):
            limit, kills, _, _ = watch(**kwargs)
            check("limits: watcher: " + label, expected, (limit, kills))
        limit, kills, run, memory = watch("start", private=None, max_gb=8)
        check("limits: watcher: memory unreadable with --max-private-gb: noted, nothing killed", (True, None, []),
              (any("--max-private-gb was not enforced" in n for n in run.out["notes"]), limit, kills))
        for label, kwargs in (("while running (the last read fails)", dict(last_read_fails=True)),
                              ("at the end (a run shorter than one interval)", dict(interval=30.0))):
            _, _, run, memory = watch("start", private=3 * gb, **kwargs)
            check("limits: watcher: peak_private_gb recorded " + label + ", handle closed", (3.25, True),
                  (run.out["peak_private_gb"], memory.closed))
    finally:
        runner.kill_tree, runner.stall_seconds = real_kill, real_stall
        shutil.rmtree(userdir, ignore_errors=True)


def limit_checks(project, common, folder):
    """--max-private-gb (Windows) and --max-stall against real editors (and commandlets)."""
    if MEMORY:
        memory_limit_checks(project, common, folder)
    stall_limit_checks(project, common, folder)


def memory_limit_checks(project, common, folder):
    # Engine: an allocating script raises the editor's private memory (no limit set).
    code, base = run(project, "alloc.py", common + ["--args", "gb=1.5", "--timeout", "300"], folder)
    result = base.get("result") or {}
    start_gb = result.get("start_gb")
    highest = max(result.get("now_gb") or 0, result.get("end_gb") or 0)
    check("limits engine: allocating 1.5 GB raises the editor's private memory by 1 GB or more", (0, True),
          (code, isinstance(start_gb, float) and highest - start_gb >= 1.0))
    peak = base.get("peak_private_gb")
    check("limits: peak_private_gb at least the script's own highest reading", True,
          isinstance(peak, float) and peak >= (highest or math.inf) - 0.01)
    print("     editor private memory {} GB at the script's start, peak {} GB".format(start_gb, peak))
    limit = math.ceil((start_gb or 0) + 2.0)

    # An ordinary script with both limits set: untouched.
    code, ok = run(project, "ok.py", common + ["--max-private-gb", str(limit), "--max-stall", "10",
                                               "--timeout", "300"], folder)
    check("limits: an ordinary script with both limits is ok", (0, "ok"), (code, ok.get("status")))
    check("limits: ... and its peak is below the limit", True,
          isinstance(ok.get("peak_private_gb"), float) and ok["peak_private_gb"] < limit)

    # Past --max-private-gb: killed during the script.
    t0 = time.monotonic()
    code, mem = run(project, "alloc.py", common + ["--args", "gb=6", "--max-private-gb", str(limit),
                                                   "--timeout", "300"], folder)
    report = mem.get("report") or {}
    check("limits: past --max-private-gb: memory_limit, exit 2", (2, "memory_limit"), (code, mem.get("status")))
    check("limits: ... the error names the limit", True, "--max-private-gb" in (mem.get("error") or ""))
    check("limits: ... killed while the script was allocating (between 1 and 6 GB in)", True,
          1.0 <= (report.get("allocated_gb") or 0) < 6.0)
    check("limits: ... peak_private_gb at or above the limit", True, (mem.get("peak_private_gb") or 0) >= limit)
    check("limits: ... editor gone", False, vibeue_client.pid_alive(mem.get("pid")))
    check("limits: ... log kept", True, os.path.isfile(mem.get("log", "")) and os.path.getsize(mem.get("log", "")) > 0)
    print("     memory limit {} GB: killed at {} GB allocated, peak {} GB, {:.0f} s".format(
        limit, report.get("allocated_gb"), mem.get("peak_private_gb"), time.monotonic() - t0))

    # Past --max-private-gb during start-up (the editor needs more than 1 GB to start): killed before the script.
    code, boot = run(project, "ok.py", common + ["--max-private-gb", "1", "--timeout", "300"], folder)
    check("limits: past --max-private-gb during start-up: memory_limit, exit 2", (2, "memory_limit"),
          (code, boot.get("status")))
    check("limits: ... the error names the limit, the script never ran", (True, None),
          ("--max-private-gb" in (boot.get("error") or ""), boot.get("result")))
    check("limits: ... editor gone", False, vibeue_client.pid_alive(boot.get("pid")))

    # --commandlet: the memory limit works there too.
    cmd = ["--commandlet", "--priority", common[common.index("--priority") + 1]]
    code, cbase = run(project, "alloc.py", cmd + ["--args", "gb=0.5", "--timeout", "300"], folder)
    cstart = (cbase.get("result") or {}).get("start_gb")
    check("limits commandlet: the allocating script runs (no limit)", (0, True), (code, isinstance(cstart, float)))
    climit = math.ceil((cstart or 0) + 2.0)
    code, cmem = run(project, "alloc.py", cmd + ["--args", "gb=6", "--max-private-gb", str(climit),
                                                 "--timeout", "300"], folder)
    check("limits commandlet: past --max-private-gb: memory_limit, exit 2", (2, "memory_limit"),
          (code, cmem.get("status")))
    check("limits commandlet: ... killed while allocating", True,
          1.0 <= ((cmem.get("report") or {}).get("allocated_gb") or 0) < 6.0)
    check("limits commandlet: ... process gone", False, vibeue_client.pid_alive(cmem.get("pid")))
    print("     commandlet private memory {} GB at the script's start, limit {} GB".format(cstart, climit))


def stall_limit_checks(project, common, folder):
    # Engine: the health signal shows a blocked game thread, and a slow task as slowTask.
    code, probe = run(project, "stallprobe.py", common + ["--timeout", "300"], folder)
    result = probe.get("result") or {}
    sleep = result.get("sleep") or {}
    slow = result.get("slow_task") or {}
    check("limits engine: a 16 s game-thread sleep shows gameThreadStallSeconds >= 10, no slow task", (0, True, False),
          (code, (sleep.get("stall") or 0) >= 10, bool(sleep.get("slowTask"))))
    check("limits engine: a slow task with progress shows slowTask", True, slow.get("slowTask"))

    # A game-thread sleep past --max-stall: killed soon after the limit, long before --timeout.
    code, hung = run(project, "stall.py", common + ["--args", "sleep=40", "--max-stall", "10", "--timeout", "120"],
                     folder)
    script_s = (hung.get("timings") or {}).get("script_s")
    check("limits: a 40 s game-thread sleep with --max-stall 10: stalled, exit 2", (2, "stalled"),
          (code, hung.get("status")))
    check("limits: ... ended within 25 s of the script's start", True, isinstance(script_s, (int, float))
          and 10 <= script_s < 25)
    check("limits: ... the error names the limit", True, "--max-stall" in (hung.get("error") or ""))
    check("limits: ... the script had not woken", {"step": "sleeping"}, hung.get("report"))
    check("limits: ... editor gone", False, vibeue_client.pid_alive(hung.get("pid")))
    print("     stall: script_s {}".format(script_s))

    # Longer than --max-stall but not stalled: a slow task with progress, and a script that awaits.
    for script in ("slowtask.py", "awaitlong.py"):
        code, out = run(project, script, common + ["--max-stall", "10", "--timeout", "120"], folder)
        check("limits: 25 s {} with --max-stall 10 is ok".format(script), (0, "ok", "done"),
              (code, out.get("status"), out.get("result")))


def rhi_unit_checks():
    """--rhi: the default per mode and the switches launch() passes, on a fake process (no editor)."""
    import run_isolated_editor as runner
    project = os.path.join(HERE, "Host.uproject")
    cases = ((["--commandlet"], "null", ["-nullrhi"]),
             (["--commandlet", "--rhi", "null"], "null", ["-nullrhi"]),
             (["--commandlet", "--rhi", "offscreen"], "offscreen", ["-AllowCommandletRendering", "-RenderOffscreen"]),
             ([], "offscreen", ["-RenderOffscreen"]),
             (["--rhi", "null"], "null", ["-nullrhi"]))
    launched = []

    class Proc(object):
        pid = 0x7FFFFFF0

        def __init__(self, command, **kwargs):
            launched.append(command)

        def poll(self):
            return 0

    class Lock(object):
        port = 1

        def note_editor(self, pid):
            pass

        def release(self):
            pass

    folder = tempfile.mkdtemp(prefix="rhi-")
    real = runner.subprocess.Popen, runner.choose_port
    runner.subprocess.Popen, runner.choose_port = Proc, lambda *args: Lock()
    try:
        for extra, mode, switches in cases:
            label = " ".join(extra) or "editor default"
            try:
                runs = os.path.join(folder, str(len(os.listdir(folder))))
                args = runner.parse_args(["--project", project, "--exec", "1", "--runs-dir", runs] + extra)
                run = runner.Run(args, project, folder)
                del launched[:]
                try:
                    run.launch()
                finally:
                    run.cleanup()          # stops the watcher, releases the pip and port locks
                command = launched[0] if isinstance(launched[0], list) else launched[0].split()
                renderer = [a for a in command if a.lower() in ("-nullrhi", "-renderoffscreen",
                                                                "-allowcommandletrendering")]
                got = (args.rhi, run.out.get("rhi"), renderer)
            except Exception as exc:
                got = "raised {}: {}".format(type(exc).__name__, exc)
            check("rhi: {}: mode and renderer switches".format(label), (mode, mode, switches), got)
    finally:
        runner.subprocess.Popen, runner.choose_port = real
        shutil.rmtree(folder, ignore_errors=True)


def commandlet_rhi_checks(project, common, folder):
    """A check that needs a renderer: refused in the default commandlet (-nullrhi), run with --rhi offscreen."""
    def switches(out):
        try:
            with open(os.path.join(out.get("run_dir", ""), "command.txt"), encoding="utf-8") as handle:
                words = handle.read().split()
        except OSError:
            return None
        return [w for w in words if w.lower() in ("-nullrhi", "-renderoffscreen", "-allowcommandletrendering")]

    code, plain = run(project, "rhi_probe.py", common + ["--timeout", "300"], folder)
    result = plain.get("result") or {}
    check("commandlet rhi engine: by default (-nullrhi) a material's statistics raise 'no renderer'",
          (0, True, None), (code, "no renderer" in (result.get("error") or ""), result.get("instructions")))
    check("commandlet rhi: the default passes -nullrhi only", ["-nullrhi"], switches(plain))
    code, lit = run(project, "rhi_probe.py", common + ["--rhi", "offscreen", "--timeout", "300"], folder)
    result = lit.get("result") or {}
    check("commandlet rhi: with --rhi offscreen the statistics come back (instructions > 0), no error",
          (0, True, None), (code, (result.get("instructions") or 0) > 0, result.get("error")))
    check("commandlet rhi: --rhi offscreen passes -AllowCommandletRendering -RenderOffscreen, no -nullrhi",
          ["-AllowCommandletRendering", "-RenderOffscreen"], switches(lit))
    check("commandlet rhi: the JSON line names the selected RHI mode", ("null", "offscreen"),
          (plain.get("rhi"), lit.get("rhi")))
    print("     offscreen commandlet: {} pixel shader instructions, {} s".format(
        result.get("instructions"), (lit.get("timings") or {}).get("total_s")))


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


def log_error_checks(project, priority, rhi, folder):
    """log_errors against real runs: a map with a broken reference before the script (editor, --map) and during it
    (after a clean editor start), a clean map loaded in a commandlet (pinned to -language=en), an error the script
    logs itself, a clean run."""
    import uuid
    root = "/Game/RunnerTests/LogErr_{}_{}".format(int(time.time() * 1000), uuid.uuid4().hex[:8])
    editor = ["--priority", priority, "--rhi", rhi, "--timeout", "300"]
    cmdlet = ["--commandlet", "--priority", priority, "--extra=-language=en", "--timeout", "300"]
    code, made = run(project, "logerr_fixture.py", editor + ["--args", "mode=make", "root=" + root], folder)
    fixture = made.get("result") or {}
    check("log errors fixture: a clean level, and a level whose mesh is in the same folder, all saved", (0, True),
          (code, bool(fixture.get("saved"))))
    mesh_file = fixture.get("mesh_file") or ""
    try:
        if mesh_file and os.path.isfile(mesh_file):
            os.remove(mesh_file)          # the reference breaks: the level still names the mesh
        check("log errors fixture: the mesh file is gone, both level files are there", (False, True, True),
              (os.path.isfile(mesh_file), os.path.isfile(fixture.get("level_file") or ""),
               os.path.isfile(fixture.get("clean_file") or "")))
        level = root + "/L_LogErr"
        code, before = run(project, "logerr_fixture.py", editor + ["--map", level, "--args", "mode=open"], folder)
        errors = before.get("log_errors") or {}
        named = [line for line in errors.get("lines") or [] if "SM_LogErr" in line]
        check("log errors engine: the map opens with its mesh missing and the script returns ok (exit 0)",
              (0, "ok", True), (code, before.get("status"), (before.get("result") or {}).get("open")))
        check("log errors: the broken reference is counted before the script, none during it", (True, 0, True),
              ((errors.get("before_script") or 0) >= 1, errors.get("script"), bool(named)))
        print("     before the script: {}".format(named[:3]))
        code, strict = run(project, "logerr_fixture.py",
                           editor + ["--map", level, "--strict-log-errors", "--args", "mode=open"], folder)
        check("log errors --strict-log-errors: script_error, exit 1, the error names the mesh",
              (1, "script_error", True), (code, strict.get("status"), "SM_LogErr" in (strict.get("error") or "")))
        code, during = run(project, "logerr_fixture.py", editor + ["--args", "mode=openinscript", "level=" + level],
                           folder)
        errors = during.get("log_errors") or {}
        named = [line for line in errors.get("lines") or [] if "SM_LogErr" in line]
        check("log errors engine: the script opens the map with its mesh missing and returns ok (exit 0)", (0, True),
              (code, (during.get("result") or {}).get("open")))
        check("log errors: the broken reference is counted during the script, and a clean editor start has none "
              "before it", (True, True, 0),
              ((errors.get("script") or 0) >= 1, bool(named), errors.get("before_script")))
        print("     during the script: {}".format(named[:3]))
        clean_map = cmdlet + ["--args", "mode=openinscript", "level=" + root + "/L_Clean"]
        code, cmap = run(project, "logerr_fixture.py", clean_map, folder)
        errors = cmap.get("log_errors") or {}
        pages = _count_in_log(cmap.get("log"), "LoadErrors: New Page: Loading map: L_Clean")
        check("log errors commandlet engine: load_level of the clean map logs the message log's page line, exit 0",
              (0, True, True), (code, (cmap.get("result") or {}).get("open"), (pages or 0) >= 1))
        check("log errors commandlet: that page line is not counted (no error record)", (0, 0, 0),
              (errors.get("count"), errors.get("before_script"), errors.get("script")))
        code, cmap = run(project, "logerr_fixture.py", clean_map + ["--strict-log-errors"], folder)
        check("log errors commandlet: the same clean map load passes --strict-log-errors", (0, "ok"),
              (code, cmap.get("status")))
        code, cload = run(project, "logerr_fixture.py", cmdlet + ["--args", "mode=load", "level=" + level], folder)
        errors = cload.get("log_errors") or {}
        check("log errors commandlet engine: loading the map in a commandlet script returns ok (exit 0)", (0, True),
              (code, (cload.get("result") or {}).get("loaded")))
        print("     commandlet load of the same map: log_errors {}".format(errors))
    finally:
        code, gone = run(project, "logerr_fixture.py", cmdlet + ["--args", "mode=cleanup", "root=" + root], folder)
        check("log errors fixture: cleanup removed the run folder", (0, True, []),
              (code, (gone.get("result") or {}).get("removed"), (gone.get("result") or {}).get("unexpected")))
    code, logged = run(project, "logerr_fixture.py", cmdlet + ["--args", "mode=log"], folder)
    errors = logged.get("log_errors") or {}
    check("log errors commandlet: an error the script logs is counted during the script, exit 0", (0, 1, True),
          (code, errors.get("script"), "LogPython: Error: RunnerLogErr synthetic error" in (errors.get("lines") or [])))
    code, clean = run(project, "logerr_fixture.py", cmdlet + ["--args", "mode=clean", "--strict-log-errors"], folder)
    errors = clean.get("log_errors") or {}
    check("log errors commandlet: a clean run has no error record before the script's end, ok under strict",
          (0, "ok", 0, 0), (code, clean.get("status"), errors.get("before_script"), errors.get("script")))
    print("     clean commandlet log_errors {}".format(errors))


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
    commandlet_crlf_checks(project, priority)

    code, raised = run(project, "raise.py", common + ["--timeout", "300"], folder)
    error = raised.get("error", "")
    check("commandlet raise: exit code", 1, code)
    check("commandlet raise: traceback is the script's", (True, False),
          ("ValueError" in error and "inner" in error, "commandlet_entry" in error))
    check("commandlet raise: report kept", {"step": "before the error"}, raised.get("report"))

    args_path_checks(project, common, folder)

    code, hung = run(project, "hang.py", common + ["--start-timeout", "120", "--timeout", "20"], folder)
    check("commandlet hang: exit code", 2, code)
    check("commandlet hang: process killed", False, vibeue_client.pid_alive(hung.get("pid")))

    code, _ = run(project, "ok.py", common + ["--map", "/Game/Nothing"], folder)
    check("commandlet --map: usage error", 64, code)

    commandlet_rhi_checks(project, common, folder)

    save_checks(project, common, folder, "commandlet save (read-only)", "readonly")
    if os.name == "nt":
        save_checks(project, common, folder, "commandlet save (file held open without sharing)", "lock")


def args_relative_project_check():
    """run() resolves a relative --project before launching the child with another cwd (no editor)."""
    parent = tempfile.mkdtemp(prefix="relproj-")
    other = tempfile.mkdtemp(prefix="relcwd-")
    old_cwd = os.getcwd()
    real_run = subprocess.run
    seen = []

    class FakeProc(object):
        returncode = 0
        stdout = b'{"status": "ok"}\n'
        stderr = b""

    def fake_run(cmd, **kwargs):
        seen.append((cmd, kwargs.get("cwd")))
        return FakeProc()

    try:
        with open(os.path.join(parent, "Host.uproject"), "w", encoding="utf-8") as handle:
            handle.write("{}")
        os.chdir(parent)
        expected = os.path.abspath("Host.uproject")
        subprocess.run = fake_run
        run("Host.uproject", "paths.py", [], parent, cwd=other)
        cmd, cwd = seen[0]
        got_project = cmd[cmd.index("--project") + 1]
        check("args paths: run() resolves a relative --project before launching with another cwd",
              (True, expected, other), (os.path.isabs(got_project), got_project, cwd))
    finally:
        subprocess.run = real_run
        os.chdir(old_cwd)
        shutil.rmtree(parent, ignore_errors=True)
        shutil.rmtree(other, ignore_errors=True)


def args_help_checks():
    """The --args help says paths must be absolute and why (no editor)."""
    proc = subprocess.run([sys.executable, "-I", RUNNER, "--help"], capture_output=True, timeout=120)
    text = " ".join(proc.stdout.decode("utf-8", "replace").split())
    check("args help: --args tells to pass absolute paths and names the working directory", (0, True, True),
          (proc.returncode, "Make paths absolute" in text, "working directory is the engine's Binaries folder" in text))
    args_relative_project_check()


def args_path_checks(project, common, folder):
    """Relative vs absolute paths in --args (and a relative --project), run from another folder, with spaces."""
    caller = tempfile.mkdtemp(prefix="args caller ")
    abs_project = os.path.abspath(project)
    old_cwd = os.getcwd()
    try:
        os.makedirs(os.path.join(caller, "sub dir"))
        data = os.path.join(caller, "sub dir", "data file.txt")
        with open(data, "w", encoding="utf-8") as handle:
            handle.write("x")
        os.chdir(os.path.dirname(abs_project))
        rel_project = os.path.basename(abs_project)
        code, out = run(rel_project, "paths.py", common + ["--timeout", "300", "--args", "rel=sub dir/data file.txt",
                                                           "abs=" + data], folder, cwd=caller)
        result = out.get("result") or {}
        cwd = os.path.normcase(os.path.normpath(result.get("cwd") or ""))
        launch = os.path.normcase(os.path.normpath(result.get("launch_dir") or ""))
        check("args paths: the values arrive as given (spaces kept)", {"rel": "sub dir/data file.txt", "abs": data},
              result.get("args"))
        check("args paths engine: the working directory is the engine's Binaries folder, not the caller's or the run's",
              (0, True, False), (code, cwd.endswith(os.path.normcase(os.path.join("Engine", "Binaries", "Win64")))
                                 if os.name == "nt" else "binaries" in cwd.lower(),
                                 cwd == os.path.normcase(os.path.normpath(caller))))
        check("args paths engine: Paths.launch_dir() is the run folder",
              os.path.normcase(os.path.normpath(out.get("run_dir") or "?")), launch)
        check("args paths engine: the relative path is not found there, the absolute one is",
              {"rel": False, "abs": True}, result.get("exists"))
    finally:
        os.chdir(old_cwd)
        shutil.rmtree(caller, ignore_errors=True)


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
    only.add_argument("--log-errors-only", action="store_true",
                      help="only the log_errors checks (offline ones first; editor runs use --rhi)")
    only.add_argument("--limits-only", action="store_true",
                      help="only the --max-private-gb / --max-stall checks (offline ones first)")
    args = parser.parse_args()
    if not args.project and not args.scan_only:
        parser.error("--project is required (except with --scan-only)")
    common = ["--priority", args.priority, "--rhi", args.rhi]
    args_help_checks()
    folder = tempfile.mkdtemp(prefix="isolated_runner_test_")
    for name, text in SCRIPTS.items():
        with open(os.path.join(folder, name), "w", encoding="utf-8") as handle:
            handle.write(text)
    scan_checks()
    limit_unit_checks()
    log_error_scan_checks()
    if args.log_errors_only:
        log_error_checks(args.project, args.priority, args.rhi, folder)
        shutil.rmtree(folder, ignore_errors=True)
        failed = RESULTS.count(False)
        print("{} passed, {} failed".format(RESULTS.count(True), failed))
        return 1 if failed else 0
    if args.limits_only:
        limit_checks(args.project, common, folder)
        shutil.rmtree(folder, ignore_errors=True)
        failed = RESULTS.count(False)
        print("{} passed, {} failed".format(RESULTS.count(True), failed))
        return 1 if failed else 0
    rhi_unit_checks()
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

    # 9. Errors in the editor log: a broken --map reference before the script, a failed load during it.
    log_error_checks(args.project, args.priority, args.rhi, folder)

    # 10. --max-private-gb and --max-stall.
    limit_checks(args.project, common, folder)

    shutil.rmtree(folder, ignore_errors=True)
    failed = RESULTS.count(False)
    print("{} passed, {} failed".format(RESULTS.count(True), failed))
    return 1 if failed else 0


if __name__ == "__main__":
    sys.exit(main())
