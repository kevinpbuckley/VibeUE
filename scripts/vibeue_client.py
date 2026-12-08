#!/usr/bin/env python3
# Copyright Buckley Builds LLC 2026 All Rights Reserved.
"""A small command-line client for the Unreal Editor's MCP endpoint (UE 5.9), standard library only.

For sessions whose MCP tools never connected, for shell scripts, and for any caller that needs
"wait while the editor is busy" done right. (#700)

    python vibeue_client.py [options] py FILE              run a Python file through execute_python
    python vibeue_client.py [options] exec "CODE"          run inline Python
    python vibeue_client.py [options] call TOOLSET TOOL ['{"json": "arguments"}']
    python vibeue_client.py [options] call TOOLSET.TOOL ['{"json": "arguments"}']
    python vibeue_client.py [options] call --image-out PATH TOOLSET.TOOL [...]   also save the reply's PNG
    python vibeue_client.py [options] job KEY              vibeue.job_status(KEY) (a vibeue.start_job job)
    python vibeue_client.py [options] tools [PATTERN]      tools/list; with a pattern, only the toolsets and
                                                           tools whose names match, one line each
    python vibeue_client.py [options] quit [--discard]     quit the editor (refused while packages are unsaved)
    python vibeue_client.py [options] health               the editor's VibeUE health signal (needs --project)
    python vibeue_client.py [options] build                the build lease (needs --project; no editor needed)

Options:
    --url URL            endpoint (default http://127.0.0.1:<port>/mcp)
    --port N             port when --url is not given (default 8000)
    --project DIR        the project folder: enables the health-signal checks below and `build`
    --timeout S          seconds to wait for one HTTP reply (default 120)
    --busy-wait S        how long to keep retrying while the editor runs a slow task (default 900)
    --json               print the raw tool result JSON instead of its text

What it does that a bare HTTP call does not:
- initializes an MCP session, sends Mcp-Session-Id, re-initializes once when the server forgets it
  (HTTP 404 / 400 after an editor restart);
- reads Server-Sent-Events replies as well as plain JSON;
- a call refused with "Not run: the Unreal Editor is running a slow task" made no change, so it is
  retried with a growing pause (2 s up to 30 s) until --busy-wait runs out (exit 2). With --project
  it watches Saved/VibeUE/Signals/editor-<pid>-health.json instead of calling again while slowTask is
  true;
- a modal dialog is NOT waited on: only a person can close it. It prints the dialog's title (from the
  health signal when --project is given) and exits 3, so a script never loops on it;
- a reply that does not come within --timeout exits 5 and says so: the editor may still be running the
  script, so do not send it again; read the Output Log or a job's status first. With --project and a local
  endpoint it adds one stderr line with the readings of that editor's health sample (its age, the game-thread
  stall, the slow task, an open modal, the shader jobs), or says that no usable sample was found. A sample is
  used only when its mcpPort is the endpoint's port with mcpListening true, its pid is a running process and
  it is under 20 s old;
- names are resolved leniently (#722): a short toolset name that one registered toolset ends with
  (`PythonScriptingTools`) is used as that toolset, a tool given as `Toolset.Tool` is split, a tool name
  in the wrong case is corrected, and the UE 5.8 `execute_python_code` (with its `code` argument) becomes
  `execute_python`; each correction prints one line on stderr. A name that matches nothing, or more than
  one toolset, fails with the candidates;
- `quit` answers before the editor goes: it runs `vibeue.quit_editor()`, which refuses while packages are
  unsaved (exit 1, listing them; `--discard` loses them) and otherwise quits a tick after replying, then
  waits up to --quit-wait seconds for the process to end. The "Canceled" reply an editor without that
  helper gives is the expected result of quitting and counts as success. Prints {"quit": true, ...};
- output is written as UTF-8 whatever the console's code page (a cp1252 console used to raise
  UnicodeEncodeError on an arrow in a result, which looked like a failed call);
- an image a tool returns (SceneCaptureToolset.Capture and the other capture actions) arrives over MCP as
  its own `image` content block; the text only carries a reference to it (`"image": "urn:toolresult:..."`),
  which is not the picture and does not decode to one. `call --image-out PATH` writes that block's PNG bytes
  to PATH (checked to be a complete PNG first, written beside PATH and renamed over it) and prints the text
  as usual. PATH is left as it was, and the exit code is 1, when the tool failed or the reply has no image
  block, more than one, or one that is not a valid PNG. Without --image-out, a reply that carries an image
  prints one line on stderr saying so.

Exit codes: 0 ok, 1 the tool or script failed (its error is printed), 2 still busy after --busy-wait,
3 a modal dialog is open, 4 cannot connect, 5 no reply within --timeout, 64 usage error.

    python vibeue_client.py --port 8000 --project C:/Proj exec "import unreal; unreal.SystemLibrary.get_engine_version()"
    python vibeue_client.py py C:/Proj/Tools/build_level.py
    python vibeue_client.py call EditorToolset.EditorAppToolset IsPIERunning
    python vibeue_client.py call PythonScriptingTools read_me
    python vibeue_client.py tools capture
    python vibeue_client.py call --image-out C:/Proj/Saved/shot.png SceneCaptureToolset.Capture '{"world": ...}'
    python vibeue_client.py quit
"""

import argparse
import base64
import binascii
import difflib
import fnmatch
import glob
import itertools
import json
import os
import re
import socket
import sys
import time
import urllib.error
import urllib.request
import zlib

PYTHON_TOOLSET = "editor_toolset.toolsets.python_scripting.PythonScriptingTools"
# Tool names of the UE 5.8 VibeUE line that agents still call: old name -> 5.9 name.
RENAMED_TOOLS = {"execute_python_code": "execute_python"}
# The engine's refusals for an unknown name (ModelContextProtocol call_tool); nothing ran.
TOOLSET_NOT_FOUND = re.compile(r"^Toolset '([^']*)' not found")
TOOL_NOT_FOUND = re.compile(r"^Unknown tool (\S+) in toolset (\S+?)\.?(?:\s|$)")
SLOW_TASK_MARK = "running a slow task"
MODAL_MARK = "showing a modal dialog"

EXIT_OK, EXIT_FAILED, EXIT_BUSY, EXIT_MODAL, EXIT_CONNECT, EXIT_TIMEOUT, EXIT_USAGE = 0, 1, 2, 3, 4, 5, 64


class ClientError(Exception):
    """A failure with the exit code it maps to."""

    def __init__(self, message, code):
        super().__init__(message)
        self.code = code


def _log(message):
    sys.stderr.write("vibeue_client: {}\n".format(message))
    sys.stderr.flush()


def use_utf8_output():
    """Write stdout and stderr as UTF-8 (errors replaced): tool results carry characters such as an arrow
    or a degree sign that a cp1252 console cannot encode. Streams without reconfigure() are left alone."""
    for stream in (sys.stdout, sys.stderr):
        reconfigure = getattr(stream, "reconfigure", None)
        if reconfigure is not None:
            try:
                reconfigure(encoding="utf-8", errors="replace")
            except (ValueError, OSError):
                pass


def pid_alive(pid):
    """Whether process `pid` is still running (Windows: OpenProcess + GetExitCodeProcess; else kill 0)."""
    if not pid:
        return False
    pid = int(pid)
    if os.name == "nt":
        import ctypes
        from ctypes import wintypes
        kernel32 = ctypes.WinDLL("kernel32", use_last_error=True)
        kernel32.OpenProcess.restype = wintypes.HANDLE
        kernel32.OpenProcess.argtypes = (wintypes.DWORD, wintypes.BOOL, wintypes.DWORD)
        handle = kernel32.OpenProcess(0x1000, False, pid)      # PROCESS_QUERY_LIMITED_INFORMATION
        if not handle:
            return ctypes.get_last_error() == 5                 # access denied: it exists
        try:
            code = wintypes.DWORD()
            if not kernel32.GetExitCodeProcess(handle, ctypes.byref(code)):
                return True
            return code.value == 259                            # STILL_ACTIVE
        finally:
            kernel32.CloseHandle(handle)
    try:
        os.kill(pid, 0)
    except ProcessLookupError:
        return False
    except PermissionError:
        return True
    return True


def port_open(url, timeout=1.0):
    """Whether something accepts TCP connections on the URL's host and port."""
    from urllib.parse import urlparse
    parts = urlparse(url)
    try:
        with socket.create_connection((parts.hostname or "127.0.0.1", parts.port or 80), timeout=timeout):
            return True
    except OSError:
        return False


def _local_port(url):
    """The port a URL names on this machine (127.0.0.1, localhost, ::1), or None."""
    from urllib.parse import urlparse
    try:
        parts = urlparse(url)
        return parts.port if parts.hostname in ("127.0.0.1", "localhost", "::1") else None
    except ValueError:
        return None


class HealthSignal(object):
    """Reads <project>/Saved/VibeUE/Signals/editor-<pid>-health.json (the newest one)."""

    def __init__(self, project):
        self.project = project

    def samples(self):
        """Every health file of the project that reads as a JSON object, newest first, with _age_s and _path."""
        if not self.project:
            return
        pattern = os.path.join(self.project, "Saved", "VibeUE", "Signals", "editor-*-health.json")

        def modified(path):
            try:
                return os.path.getmtime(path)
            except OSError:         # the editor deletes its file when it exits
                return 0.0

        for path in sorted(glob.glob(pattern), key=modified, reverse=True):
            try:
                with open(path, "r", encoding="utf-8") as handle:
                    data = json.load(handle)
                age = time.time() - os.path.getmtime(path)
            except (OSError, ValueError):
                continue
            if not isinstance(data, dict):
                continue
            data["_age_s"] = round(age, 1)
            data["_path"] = path
            yield data

    def read(self):
        return next(self.samples(), None)

    def timeout_note(self, url):
        """One line for stderr after a call to `url` got no reply: what that editor's health sample says.

        None (nothing to print) without a project, or when `url` is not a port on this machine. A sample counts
        as that editor's only when its mcpPort is the port, mcpListening is true, its pid is the one in its file
        name and that process is running. Older than 20 s (it is rewritten every ~5 s) it is not described.
        These are readings, not a diagnosis."""
        port = _local_port(url)
        if not self.project or not port:
            return None
        for data in self.samples():
            try:
                pid = int(data.get("pid") or 0)
                if (int(data.get("mcpPort") or 0) != port or data.get("mcpListening") is not True or pid <= 0
                        or os.path.basename(data["_path"]) != "editor-{}-health.json".format(pid)
                        or not pid_alive(pid)):
                    continue
                if data["_age_s"] >= 20:
                    return "no usable health sample for port {}: the newest (pid {}) is {:.0f} s old".format(
                        port, pid, data["_age_s"])
                seen = []
                if "gameThreadStallSeconds" in data:
                    seen.append("game thread stalled {:.1f} s".format(float(data["gameThreadStallSeconds"])))
                if data.get("slowTask"):
                    seen.append("slow task '{}' for {:.1f} s".format(
                        data.get("slowTaskText") or "", float(data.get("slowTaskSeconds") or 0)))
                elif "slowTask" in data:
                    seen.append("no slow task")
                if data.get("modal"):
                    seen.append("modal dialog '{}'".format(data.get("modalTitle") or ""))
                if "shaderJobs" in data and int(data["shaderJobs"]) >= 0:      # -1 until first sampled
                    jobs = int(data["shaderJobs"])
                    seen.append("{} shader job{}".format(jobs, "" if jobs == 1 else "s"))
                return "health sample {:.1f} s old (pid {}): {}".format(
                    data["_age_s"], pid, ", ".join(seen) or "no stall, slow-task or shader values in it")
            except (OSError, TypeError, ValueError, OverflowError):
                continue
        return "no usable health sample for port {} (none from a running editor that listens on it)".format(port)


def _process_alive(pid):
    """Whether process `pid` exists. Never os.kill(pid, 0) on Windows: there 0 is CTRL_C_EVENT."""
    if pid <= 0:
        return False
    if os.name == "nt":
        import ctypes
        kernel32 = ctypes.windll.kernel32
        handle = kernel32.OpenProcess(0x1000, False, pid)   # PROCESS_QUERY_LIMITED_INFORMATION
        if not handle:
            return False
        try:
            code = ctypes.c_ulong()
            return bool(kernel32.GetExitCodeProcess(handle, ctypes.byref(code))) and code.value == 259   # STILL_ACTIVE
        finally:
            kernel32.CloseHandle(handle)
    try:
        os.kill(pid, 0)
    except ProcessLookupError:
        return False
    except PermissionError:
        return True
    return True


def read_build_lease(project):
    """<project>/Saved/VibeUE/Signals/build.json, the lease BuildAndLaunchGame holds while it builds (#721), or None.

    status: running | succeeded | failed | refused | cancelled, plus "abandoned" here when it says running but its
    process (pid) is gone. Readable with no editor running, which is the normal state during a build.
    """
    if not project:
        return None
    path = os.path.join(project, "Saved", "VibeUE", "Signals", "build.json")
    try:
        with open(path, "r", encoding="utf-8-sig") as handle:   # Windows PowerShell may write a BOM
            data = json.load(handle)
    except (OSError, ValueError):
        return None
    if data.get("status") == "running" and not _process_alive(int(data.get("pid") or 0)):
        data["status"] = "abandoned"
    data["_path"] = path
    return data


class Client(object):
    def __init__(self, url, timeout=120.0, busy_wait=900.0, project=None):
        self.url = url
        self.timeout = float(timeout)
        self.busy_wait = float(busy_wait)
        self.health = HealthSignal(project)
        self.session = None
        self._ids = itertools.count(int.from_bytes(os.urandom(3), "big"))

    # --- transport -------------------------------------------------------------------------

    def _post(self, payload):
        req = urllib.request.Request(self.url, data=json.dumps(payload).encode("utf-8"), method="POST")
        req.add_header("Content-Type", "application/json")
        req.add_header("Accept", "application/json, text/event-stream")
        req.add_header("MCP-Protocol-Version", "2025-06-18")
        if self.session:
            req.add_header("Mcp-Session-Id", self.session)
        try:
            with urllib.request.urlopen(req, timeout=self.timeout) as reply:
                sid = reply.headers.get("Mcp-Session-Id")
                if sid:
                    self.session = sid
                body = reply.read().decode("utf-8", "replace")
                ctype = reply.headers.get("Content-Type", "")
        except urllib.error.HTTPError as exc:
            body = exc.read().decode("utf-8", "replace") if exc.fp else ""
            parsed = _parse_body(body, exc.headers.get("Content-Type", "") if exc.headers else "", payload)
            if parsed is not None and "error" in parsed:
                return parsed, exc.code
            raise
        except (socket.timeout, TimeoutError):
            raise ClientError("no reply within {:.0f} s. The editor may still be running the call: do not send it "
                              "again; read the Output Log (or vibeue.job_status) first.".format(self.timeout),
                              EXIT_TIMEOUT)
        except urllib.error.URLError as exc:
            if isinstance(exc.reason, (socket.timeout, TimeoutError)):
                raise ClientError("no reply within {:.0f} s. The editor may still be running the call: do not "
                                  "send it again.".format(self.timeout), EXIT_TIMEOUT)
            raise ClientError("cannot connect to {}: {}. Is the editor running with its MCP server on this "
                              "port?".format(self.url, exc.reason), EXIT_CONNECT)
        except ConnectionError as exc:
            raise ClientError("connection to {} failed: {}".format(self.url, exc), EXIT_CONNECT)
        return _parse_body(body, ctype, payload), 200

    def initialize(self):
        self.session = None
        reply, _ = self._post({"jsonrpc": "2.0", "id": next(self._ids), "method": "initialize",
                               "params": {"protocolVersion": "2025-06-18", "capabilities": {},
                                          "clientInfo": {"name": "vibeue_client", "version": "1.0"}}})
        if reply and "error" in reply:
            raise ClientError("initialize failed: {}".format(json.dumps(reply["error"])), EXIT_FAILED)
        self._post({"jsonrpc": "2.0", "method": "notifications/initialized"})
        return reply

    def rpc(self, method, params=None):
        """One JSON-RPC call with session handling and busy-editor retries. Returns its result."""
        if self.session is None:
            self.initialize()
        deadline = time.monotonic() + self.busy_wait
        pause = 2.0
        reinitialized = False
        while True:
            self._check_modal_before_call()
            payload = {"jsonrpc": "2.0", "id": next(self._ids), "method": method, "params": params or {}}
            try:
                reply, status = self._post(payload)
            except urllib.error.HTTPError as exc:
                if exc.code in (400, 404) and not reinitialized:
                    reinitialized = True      # the server forgot the session (editor restarted)
                    self.initialize()
                    continue
                raise ClientError("HTTP {} from {}".format(exc.code, self.url), EXIT_FAILED)
            if reply is None:
                return None
            if "error" in reply:
                error = reply["error"] or {}
                reason = ((error.get("data") or {}).get("reason") or "") if isinstance(error, dict) else ""
                text = json.dumps(error)
                if reason == "modalDialogOpen":
                    raise self._modal_error()
                if reason == "slowTaskInProgress":
                    pause = self._wait_busy(deadline, pause, "a slow task")
                    continue
                if "session" in text.lower() and not reinitialized:
                    reinitialized = True
                    self.initialize()
                    continue
                raise ClientError("JSON-RPC error: {}".format(text), EXIT_FAILED)
            result = reply.get("result")
            text = _result_text(result)
            if isinstance(result, dict) and result.get("isError"):
                if text.startswith("Not run:") and MODAL_MARK in text:
                    raise self._modal_error()
                if text.startswith("Not run:") and SLOW_TASK_MARK in text:
                    pause = self._wait_busy(deadline, pause, "a slow task")
                    continue
            return result

    def _check_modal_before_call(self):
        signal = self.health.read()
        if signal and signal.get("_age_s", 99) < 20 and signal.get("modal"):
            raise self._modal_error(signal)

    def _modal_error(self, signal=None):
        signal = signal or self.health.read() or {}
        title = signal.get("modalTitle") or "(title unknown: pass --project to read it)"
        return ClientError("the editor is showing a modal dialog: {}. Only a person can close it; nothing was "
                           "run. Ask the user to close it, then call again.".format(title), EXIT_MODAL)

    def _wait_busy(self, deadline, pause, what):
        """Sleep before retrying a refused call; with a health signal, until slowTask turns false."""
        if time.monotonic() >= deadline:
            raise ClientError("the editor was still running {} after {:.0f} s (--busy-wait). Nothing was run; "
                              "call again later.".format(what, self.busy_wait), EXIT_BUSY)
        signal = self.health.read()
        if signal and signal.get("_age_s", 99) < 20 and signal.get("slowTask"):
            _log("editor busy: {} ({:.0f} s so far); waiting".format(
                signal.get("slowTaskText") or "slow task", signal.get("slowTaskSeconds") or 0))
            while time.monotonic() < deadline:
                time.sleep(min(pause, max(0.5, deadline - time.monotonic())))
                signal = self.health.read()
                if not signal or not signal.get("slowTask"):
                    break
                if signal.get("modal"):
                    raise self._modal_error(signal)
            return min(pause * 1.5, 30.0)
        _log("editor busy ({}); retrying in {:.0f} s".format(what, pause))
        time.sleep(min(pause, max(0.5, deadline - time.monotonic())))
        return min(pause * 1.5, 30.0)

    # --- calls -----------------------------------------------------------------------------

    def call_exact(self, toolset, tool, arguments=None):
        """call_tool(toolset_name, tool_name, arguments) as given. Returns (text, is_error, raw result)."""
        result = self.rpc("tools/call", {"name": "call_tool", "arguments": {
            "toolset_name": toolset, "tool_name": tool, "arguments": arguments or {}}})
        return _result_text(result), bool((result or {}).get("isError")), result

    def call(self, toolset, tool, arguments=None):
        """call_tool with lenient names (#722). Returns (text, is_error, raw result).

        Before the call a dotted tool name (`Toolset.Tool`) is split, and a renamed 5.8 tool is mapped
        (`execute_python_code` -> `execute_python`, its `code` argument wrapped into `script`). After a
        "Toolset ... not found" or "Unknown tool" refusal (nothing ran), the name is looked up in the
        editor's catalogue and the call is sent once more when exactly one name fits; otherwise the
        refusal is returned with the candidates added."""
        toolset, tool, arguments = _normalize_call(toolset or "", tool or "", dict(arguments or {}))
        text, is_error, raw = self.call_exact(toolset, tool, arguments)
        if not is_error:
            return text, is_error, raw
        match = TOOLSET_NOT_FOUND.match(text)
        if match and match.group(1) == toolset:
            resolved, candidates = self.resolve_toolset(toolset)
            if resolved is None:
                hint = ("several toolsets end with '{}': {}".format(toolset, ", ".join(candidates))
                        if len(candidates) > 1 else "no registered toolset ends with '{}'".format(toolset))
                return "{}\n{}. Search with: vibeue_client.py tools {}".format(text, hint, toolset), True, raw
            _log("toolset '{}' -> '{}'".format(toolset, resolved))
            toolset = resolved
            text, is_error, raw = self.call_exact(toolset, tool, arguments)
            if not is_error:
                return text, is_error, raw
        match = TOOL_NOT_FOUND.match(text)
        if match and match.group(1) == tool:
            resolved = self.resolve_tool(toolset, tool)
            if resolved and resolved != tool:
                _log("tool '{}' -> '{}'".format(tool, resolved))
                return self.call_exact(toolset, resolved, arguments)
        return text, is_error, raw

    def run_python(self, source):
        """execute_python with the script text. Returns (text, is_error, raw result)."""
        return self.call(PYTHON_TOOLSET, "execute_python",
                         {"script": {"language": "Python", "content": source}})

    def tools(self):
        return self.rpc("tools/list")

    # --- the catalogue: toolset and tool names, for lenient names and `tools <pattern>` ------

    def toolsets(self):
        """{toolset name: first description line} from list_toolsets (cached for this client)."""
        if getattr(self, "_toolsets", None) is None:
            result = self.rpc("tools/call", {"name": "list_toolsets", "arguments": {}})
            text = _result_text(result)
            if isinstance(result, dict) and result.get("isError"):
                raise ClientError("list_toolsets failed: {}".format(text[:300]), EXIT_FAILED)
            self._toolsets = _parse_toolset_list(text)
        return self._toolsets

    def toolset_tools(self, names=None):
        """{toolset name: [(full tool name, first description line), ...]} from describe_toolsets."""
        names = list(names) if names is not None else list(self.toolsets())
        if not names:
            return {}
        result = self.rpc("tools/call", {"name": "describe_toolsets", "arguments": {"toolset_names": names}})
        text = _result_text(result)
        if isinstance(result, dict) and result.get("isError"):
            raise ClientError("describe_toolsets failed: {}".format(text[:300]), EXIT_FAILED)
        try:
            data = json.loads(text)
        except ValueError:
            raise ClientError("describe_toolsets did not answer JSON: {}".format(text[:300]), EXIT_FAILED)
        out = {}
        for name, entry in (data.get("toolsets") or {}).items():
            out[name] = [(tool.get("name", ""), _first_line(tool.get("description", "")))
                         for tool in (entry or {}).get("tools") or []]
        return out

    def resolve_toolset(self, name):
        """(the one registered toolset `name` stands for or None, the candidates).

        An exact match ignoring case, else the one toolset whose name ends with "." + name, else None with
        every toolset that ends so (ambiguous) or the closest spellings."""
        names = list(self.toolsets())
        lowered = name.lower()
        exact = [n for n in names if n.lower() == lowered]
        if len(exact) == 1:
            return exact[0], exact
        suffix = [n for n in names if n.lower().endswith("." + lowered)]
        if len(suffix) == 1:
            return suffix[0], suffix
        if suffix:
            return None, sorted(suffix)
        return None, difflib.get_close_matches(name, names, n=5, cutoff=0.6)

    def resolve_tool(self, toolset, tool):
        """The tool of `toolset` whose short name equals `tool` ignoring case, or None."""
        tools = self.toolset_tools([toolset]).get(toolset) or []
        shorts = [full.rsplit(".", 1)[-1] for full, _ in tools]
        same = [short for short in shorts if short.lower() == tool.lower()]
        return same[0] if len(same) == 1 else None

    def search(self, pattern, descriptions=False):
        """Toolsets and tools whose names match `pattern` (a case-insensitive substring, or a glob when it
        has * or ?), with their first description line: [{"kind", "name", "description"}]. A tool matches on
        its own name (on its full Toolset.Tool name when the pattern has a dot), so `capture` does not list
        every tool of SceneCaptureToolset. With descriptions=True the descriptions are searched too. The
        top-level MCP tools are included."""
        matches = _matcher(pattern)
        found = []
        for tool in (self.tools() or {}).get("tools") or []:
            name, description = tool.get("name", ""), _first_line(tool.get("description", ""))
            if matches(name) or (descriptions and matches(description)):
                found.append({"kind": "mcp-tool", "name": name, "description": description})
        toolsets = self.toolsets()
        for name, description in sorted(toolsets.items()):
            if matches(name) or (descriptions and matches(description)):
                found.append({"kind": "toolset", "name": name, "description": description})
        for _, tools in sorted(self.toolset_tools(toolsets).items()):
            for full, description in tools:
                name = full if "." in pattern else full.rsplit(".", 1)[-1]   # a dotted pattern: the full name
                if matches(name) or (descriptions and matches(description)):
                    found.append({"kind": "tool", "name": full, "description": description})
        return found

    def quit_editor(self, discard=False, wait=60.0, expected_pid=None):
        """Ask the editor to quit and wait for its process to end (#722). Returns {"quit": True, "pid",
        "waited_s", "discarded", "how"}.

        Raises ClientError(EXIT_FAILED) when the editor refuses (unsaved packages, another pid) or still
        runs after `wait` seconds. A reply cancelled by the quit itself counts as success."""
        script = _QUIT_SCRIPT.format(discard=bool(discard), expected_pid=expected_pid)
        started = time.monotonic()
        answer = None
        try:
            text, is_error, _ = self.run_python(script)
        except ClientError as exc:
            if exc.code not in (EXIT_CONNECT, EXIT_TIMEOUT):
                raise
            text, is_error = "", True          # the connection went with the editor: expected when quitting
        if not is_error:
            try:
                answer = json.loads(_unwrap_call_tool_text(text))
            except ValueError:
                raise ClientError("unexpected answer to the quit request: {}".format(text[:400]), EXIT_FAILED)
            if not answer.get("quitting"):
                dirty = answer.get("dirty") or []
                raise ClientError("the editor did not quit: {}{}".format(
                    answer.get("reason") or "refused",
                    (". Unsaved: " + ", ".join(dirty[:20]) + (" ..." if len(dirty) > 20 else "")) if dirty else ""),
                    EXIT_FAILED)
        elif text and text.strip() not in ("Canceled", "Cancelled"):
            raise ClientError("the quit request failed: {}".format(text[:600]), EXIT_FAILED)
        pid = (answer or {}).get("pid") or expected_pid
        if not pid:
            signal = self.health.read()
            pid = signal.get("pid") if signal else None
        deadline = started + float(wait)
        while True:
            gone = not pid_alive(pid) if pid else not port_open(self.url)
            if gone:
                return {"quit": True, "pid": pid, "waited_s": round(time.monotonic() - started, 1),
                        "discarded": (answer or {}).get("discarded", []),
                        "how": "vibeue.quit_editor" if answer else "quit_editor (reply cancelled by the quit)"}
            if time.monotonic() >= deadline:
                break
            time.sleep(0.25)
        raise ClientError("asked the editor to quit, but {} still runs after {:.0f} s".format(
            "pid {}".format(pid) if pid else "its MCP port", float(wait)), EXIT_FAILED)


# Runs in the editor for `quit`. vibeue.quit_editor() answers first and quits a tick later; an editor
# without it (an older VibeUE) quits at once and the caller sees the reply cancelled. execute_python
# wants import statements at the top level, so the optional vibeue is reached through importlib.
_QUIT_SCRIPT = """import importlib
import importlib.util
import json
import os
discard = {discard}
expected_pid = {expected_pid}
answer = None
if importlib.util.find_spec("vibeue") is not None:
    vibeue = importlib.import_module("vibeue")
    if hasattr(vibeue, "quit_editor"):
        answer = vibeue.quit_editor(discard=discard, expected_pid=expected_pid)
if answer is None:
    utils = unreal.EditorLoadingAndSavingUtils
    dirty = sorted(set(p.get_name() for p in list(utils.get_dirty_content_packages())
                       + list(utils.get_dirty_map_packages())))
    answer = {{"pid": os.getpid(), "dirty": dirty, "quitting": False, "discarded": [], "reason": ""}}
    if expected_pid is not None and expected_pid != os.getpid():
        answer["reason"] = "this editor is pid " + str(os.getpid())
    elif dirty and not discard:
        answer["reason"] = str(len(dirty)) + " unsaved package(s) would be lost"
    else:
        answer["quitting"] = True
        answer["discarded"] = dirty if discard else []
        unreal.SystemLibrary.quit_editor()
json.dumps(answer)
"""


def _normalize_call(toolset, tool, arguments):
    """Split `Toolset.Tool` and map renamed 5.8 tools. Returns (toolset, tool, arguments)."""
    if "." in tool:
        prefix, short = tool.rsplit(".", 1)
        if toolset and toolset != prefix and not prefix.lower().endswith(toolset.lower()):
            _log("tool '{}' names toolset '{}'; using it instead of '{}'".format(tool, prefix, toolset))
        toolset, tool = prefix, short
    if tool in RENAMED_TOOLS:
        _log("'{}' is the UE 5.8 name; calling '{}'".format(tool, RENAMED_TOOLS[tool]))
        tool = RENAMED_TOOLS[tool]
        if "script" not in arguments and isinstance(arguments.get("code"), str):
            arguments = {"script": {"language": "Python", "content": arguments.pop("code")}}
    return toolset, tool, arguments


def _parse_toolset_list(text):
    """list_toolsets text ("- Name: description" plus continuation lines) -> {name: first line}."""
    out = {}
    for line in text.splitlines():
        match = re.match(r"^- ([A-Za-z0-9_.]+):\s*(.*)$", line)
        if match:
            out[match.group(1)] = match.group(2).strip()
    return out


def _first_line(text):
    text = (text or "").strip()
    return text.splitlines()[0].strip() if text else ""


def _matcher(pattern):
    pattern = (pattern or "").lower()
    if any(ch in pattern for ch in "*?["):
        return lambda value: fnmatch.fnmatchcase((value or "").lower(), pattern)
    return lambda value: pattern in (value or "").lower()


def _parse_body(body, ctype, payload):
    if not body or not body.strip():
        return None
    if "text/event-stream" in (ctype or ""):
        messages = []
        for block in body.replace("\r\n", "\n").split("\n\n"):
            lines = [line[5:].lstrip() for line in block.splitlines() if line.startswith("data:")]
            if lines:
                try:
                    messages.append(json.loads("\n".join(lines)))
                except ValueError:
                    pass
        for message in reversed(messages):
            if message.get("id") == payload.get("id"):
                return message
        return messages[-1] if messages else None
    try:
        return json.loads(body)
    except ValueError:
        return {"error": {"message": body.strip()[:500]}}


def _result_text(result):
    if not isinstance(result, dict):
        return ""
    parts = [c.get("text", "") for c in result.get("content") or [] if c.get("type") == "text"]
    return "\n".join(parts)


def _image_blocks(result):
    """The `image` content blocks of a tools/call result (a capture's pixels travel there, not in the text)."""
    if not isinstance(result, dict):
        return []
    return [c for c in result.get("content") or [] if isinstance(c, dict) and c.get("type") == "image"]


_PNG_SIGNATURE = b"\x89PNG\r\n\x1a\n"


def _png_problem(data):
    """None when data is one complete PNG (signature, IHDR first, every chunk's CRC, IEND last), else what is wrong."""
    if not data.startswith(_PNG_SIGNATURE):
        return "it does not start with the PNG signature"
    offset, kinds = len(_PNG_SIGNATURE), []
    while offset < len(data):
        if len(data) - offset < 12:
            return "it is cut short inside a chunk header"
        length = int.from_bytes(data[offset:offset + 4], "big")
        kind = data[offset + 4:offset + 8]
        end = offset + 12 + length
        if end > len(data):
            return "it is cut short inside its {} chunk".format(kind.decode("latin-1"))
        if zlib.crc32(data[offset + 4:end - 4]) & 0xFFFFFFFF != int.from_bytes(data[end - 4:end], "big"):
            return "its {} chunk fails its CRC".format(kind.decode("latin-1"))
        kinds.append(kind)
        offset = end
        if kind == b"IEND":
            break
    if not kinds or kinds[0] != b"IHDR":
        return "its first chunk is not IHDR"
    if kinds[-1] != b"IEND":
        return "it has no IEND chunk"
    if offset != len(data):
        return "{} bytes follow its IEND chunk".format(len(data) - offset)
    return None


def png_from_result(result):
    """The bytes of the one PNG a tools/call result carries as an `image` content block.

    Raises ValueError, saying what to do, when there is no image block, more than one, or one that is not a
    complete PNG. Nothing is written here."""
    blocks = _image_blocks(result)
    if not blocks:
        hint = ""
        if "urn:toolresult:" in _result_text(result):
            hint = (" The text's \"urn:toolresult:...\" value is a reference to an image block, not image data, "
                    "and this reply came without that block.")
        raise ValueError("the reply has no image content block, so there is nothing to save.{} Check that the "
                         "tool is one that returns an image (e.g. SceneCaptureToolset.Capture) and read its "
                         "warnings in the text above.".format(hint))
    if len(blocks) > 1:
        raise ValueError("the reply has {} image content blocks and --image-out saves exactly one. Call a tool "
                         "that returns a single image, or use --json and decode the block you want.".format(
                             len(blocks)))
    block = blocks[0]
    mime = block.get("mimeType") or ""
    if mime and mime.lower() != "image/png":
        raise ValueError("the reply's image is {}, and --image-out writes PNG only. Use --json and decode "
                         "content[].data yourself.".format(mime))
    data = block.get("data")
    if not isinstance(data, str) or not data.strip():
        raise ValueError("the reply's image content block has no data.")
    try:
        raw = base64.b64decode(data, validate=True)
    except (binascii.Error, ValueError) as exc:
        raise ValueError("the reply's image data is not valid base64 ({}).".format(exc))
    problem = _png_problem(raw)
    if problem:
        raise ValueError("the reply's image data ({} bytes) is not a complete PNG: {}.".format(len(raw), problem))
    return raw


def write_file_atomic(path, data):
    """Write bytes beside path and rename them over it, so path is the old file or the new one, never a part."""
    path = os.path.abspath(path)
    folder = os.path.dirname(path)
    os.makedirs(folder, exist_ok=True)
    temp = "{}.{}.tmp".format(path, os.getpid())
    try:
        with open(temp, "wb") as handle:
            handle.write(data)
        os.replace(temp, path)
    except OSError:
        try:
            os.remove(temp)
        except OSError:
            pass
        raise
    return path


def _unwrap_call_tool_text(text):
    """call_tool wraps the tool's value as {"returnValue": ...}; show the value itself."""
    try:
        data = json.loads(text)
    except ValueError:
        return text
    if isinstance(data, dict) and set(data) == {"returnValue"}:
        value = data["returnValue"]
        return value if isinstance(value, str) else json.dumps(value, indent=1)
    return json.dumps(data, indent=1)


def main(argv=None):
    use_utf8_output()
    parser = argparse.ArgumentParser(description=__doc__.split("\n\n")[0])
    parser.add_argument("--url")
    parser.add_argument("--port", type=int, default=8000)
    parser.add_argument("--project")
    parser.add_argument("--timeout", type=float, default=120.0)
    parser.add_argument("--busy-wait", type=float, default=900.0)
    parser.add_argument("--json", action="store_true")
    sub = parser.add_subparsers(dest="command")
    p_py = sub.add_parser("py")
    p_py.add_argument("file")
    p_exec = sub.add_parser("exec")
    p_exec.add_argument("code")
    p_call = sub.add_parser("call")
    p_call.add_argument("toolset")
    p_call.add_argument("tool", nargs="?", default="")
    p_call.add_argument("arguments", nargs="?", default="{}")
    p_call.add_argument("--image-out", metavar="PATH",
                        help="write the reply's one PNG image block to PATH (the text is printed as usual)")
    p_job = sub.add_parser("job")
    p_job.add_argument("key")
    p_tools = sub.add_parser("tools")
    p_tools.add_argument("pattern", nargs="?", default="")
    p_tools.add_argument("--descriptions", action="store_true", help="search the descriptions too")
    p_quit = sub.add_parser("quit")
    p_quit.add_argument("--discard", action="store_true", help="quit even with unsaved packages (they are lost)")
    p_quit.add_argument("--quit-wait", type=float, default=60.0, help="seconds to wait for the process to end")
    p_quit.add_argument("--pid", type=int, help="refuse unless the editor on this port is this process")
    sub.add_parser("health")
    sub.add_parser("build")
    args = parser.parse_args(argv)
    if not args.command:
        parser.print_help()
        return EXIT_USAGE

    url = args.url or "http://127.0.0.1:{}/mcp".format(args.port)
    client = Client(url, timeout=args.timeout, busy_wait=args.busy_wait, project=args.project)
    try:
        if args.command == "build":
            lease = read_build_lease(args.project)
            if lease is None:
                _log("no build lease found (pass --project <project folder>; BuildAndLaunchGame writes "
                     "Saved/VibeUE/Signals/build.json when it builds)")
                return EXIT_FAILED
            print(json.dumps(lease, indent=1))
            return EXIT_OK
        if args.command == "health":
            signal = client.health.read()
            if signal is None:
                _log("no health signal found (pass --project <project folder>; the editor writes it every ~5 s)")
                return EXIT_FAILED
            print(json.dumps(signal, indent=1))
            return EXIT_OK
        if args.command == "tools":
            if not args.pattern:
                print(json.dumps(client.tools(), indent=1))
                return EXIT_OK
            found = client.search(args.pattern, descriptions=args.descriptions)
            if args.json:
                print(json.dumps(found, indent=1))
            else:
                for entry in found:
                    print("{:<7} {}{}".format(entry["kind"].replace("mcp-tool", "mcp"), entry["name"],
                                              "  - " + entry["description"] if entry["description"] else ""))
            if not found:
                _log("nothing is named like '{}' (add --descriptions to search the descriptions too)".format(
                    args.pattern))
            return EXIT_OK if found else EXIT_FAILED
        if args.command == "quit":
            print(json.dumps(client.quit_editor(discard=args.discard, wait=args.quit_wait, expected_pid=args.pid)))
            return EXIT_OK
        if args.command == "py":
            with open(args.file, "r", encoding="utf-8") as handle:
                text, is_error, raw = client.run_python(handle.read())
        elif args.command == "exec":
            text, is_error, raw = client.run_python(args.code)
        elif args.command == "job":
            text, is_error, raw = client.run_python(
                "import vibeue\nvibeue.job_status({!r})".format(args.key))
        else:
            toolset, tool, raw_arguments = args.toolset, args.tool, args.arguments
            if not tool or tool.lstrip().startswith("{"):
                # call TOOLSET.TOOL ['{json}']
                if tool:
                    raw_arguments = tool
                if "." not in toolset:
                    _log("call needs TOOLSET TOOL or TOOLSET.TOOL")
                    return EXIT_USAGE
                toolset, tool = toolset.rsplit(".", 1)
            try:
                arguments = json.loads(raw_arguments)
            except ValueError as exc:
                _log("arguments must be a JSON object: {}".format(exc))
                return EXIT_USAGE
            text, is_error, raw = client.call(toolset, tool, arguments)
    except ClientError as exc:
        _log(str(exc))
        if exc.code == EXIT_TIMEOUT:
            note = client.health.timeout_note(url)
            if note:
                _log(note)
        return exc.code
    if args.json:
        print(json.dumps(raw, indent=1))
    else:
        print(text if is_error else _unwrap_call_tool_text(text))
    image_out = getattr(args, "image_out", None)
    if image_out:
        if is_error:
            _log("the tool failed, so no image was written to {}".format(image_out))
            return EXIT_FAILED
        try:
            data = png_from_result(raw)
            written = write_file_atomic(image_out, data)
        except (ValueError, OSError) as exc:
            _log("--image-out {}: {} The file was not written.".format(image_out, str(exc).rstrip()))
            return EXIT_FAILED
        _log("wrote {} ({} bytes)".format(written, len(data)))
    elif not args.json and not is_error:
        count = len(_image_blocks(raw))
        if count:
            _log("the reply also carries {} that this text does not show (an \"image\": \"urn:toolresult:...\" "
                 "value is only a reference to it). Save it with `call --image-out PATH ...`, or print it with "
                 "--json.".format("an image content block" if count == 1 else "{} image content blocks".format(count)))
    return EXIT_FAILED if is_error else EXIT_OK


if __name__ == "__main__":
    sys.exit(main())
