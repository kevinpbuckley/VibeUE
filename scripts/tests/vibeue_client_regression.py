"""Regression checks for scripts/vibeue_client.py against a scripted stand-in MCP server (#700). No editor needed.

    python scripts/tests/vibeue_client_regression.py

Each case starts a tiny HTTP server on 127.0.0.1 that answers the way UE 5.9's MCP server does (the refusal texts
and JSON-RPC error reasons are copied from ModelContextProtocolServer.cpp), runs the client against it and checks
its exit code, its output and how many calls it made. Prints one line per check and exits 1 on any failure.

Cases: a call refused twice as "running a slow task" then served (retried, exit 0); a modal dialog (reported at once,
exit 3, no retry); a session the server forgot (HTTP 404, re-initialized once); a server that never answers (exit 5);
no server at all (exit 4); --busy-wait running out (exit 2); a health signal that reports a modal (exit 3 before any
tools/call is sent).

#722 cases, against a stand-in that knows a small toolset catalogue and refuses unknown names with the engine's own
texts: a short toolset name resolved by suffix (one notice, the call sent again under the full name); a name two
toolsets end with (refused, both named); `Toolset.Tool` as one argument and a dotted tool name (split); a tool name in
the wrong case (corrected); `execute_python_code` with `code` (sent as `execute_python` with `script`); `tools
<pattern>` (only the matches, one line each); `quit` on a clean editor (exit 0 once the pid has ended), on unsaved
packages (exit 1, names them) and with the reply "Canceled" from an editor without vibeue.quit_editor (success); and
an arrow in a result printed through a cp1252 stdout (exit 0, UTF-8 bytes; UnicodeEncodeError before).

Image cases: a capture reply as UE 5.9 sends it over MCP, one text block whose `image` is a `urn:toolresult:...`
reference plus one `image` content block with the PNG. Plain `call` prints the text unchanged and says on stderr that
an image block came with it; `--json` prints both blocks; `call --image-out PATH` writes a file equal byte for byte to
the PNG (with and without --json, creating the folder, replacing an older file). A destination seeded with known
bytes keeps them, with exit 1 and a reason on stderr, after each of: no image block, two image blocks, invalid
base64, a truncated PNG, a PNG with a bad CRC, a non-PNG mime type, and a tool error that carries an image.

Timeout cases, with health files written into a temporary project: after "no reply within" (both of the client's
timeout branches, exit 5 and the do-not-resend note unchanged) one more stderr line gives the age and readings of the
health sample whose mcpPort is the endpoint's port and whose pid is running, also when another editor's file is
newer. One line says no usable sample was found for a stale sample, malformed files, values of the wrong type, another
port, a pid that has ended or is not the file's, an editor that is not listening, and no file. Nothing is added
without --project or for an endpoint on another machine.
"""

import contextlib
import base64
import io
import json
import os
import re
import socket
import subprocess
import sys
import tempfile
import threading
import time
import urllib.error
import zlib
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, os.path.dirname(HERE))
import vibeue_client  # noqa: E402

SLOW = ("Not run: the Unreal Editor is running a slow task, which blocks editor tools. This call made no changes. "
        "The task must finish before this call can run, so wait for it to finish, then retry. Retrying while it runs "
        "returns this message again.")
MODAL = ("Not run: the Unreal Editor is showing a modal dialog, which blocks editor tools. This call made no changes. "
         "The dialog must close before this call can run, so ask the user to close it, then retry. Retrying while it "
         "is open returns this message again.")


class Script(object):
    """What the stand-in server answers to the n-th tools/call."""

    def __init__(self, answers, forget_session_once=False, hang=False, catalogue=None):
        # Each answer is (kind, text) or (kind, text, [more content blocks, sent after the text block]).
        self.answers = list(answers)
        self.calls = 0
        self.initializes = 0
        self.forget_session_once = forget_session_once
        self.hang = hang
        self.catalogue = catalogue      # {toolset: [tool, ...]}: unknown names refused as the engine does
        self.sent = []                  # (toolset_name, tool_name, arguments) of every call_tool


PY_TOOLSET = "editor_toolset.toolsets.python_scripting.PythonScriptingTools"
CATALOGUE = {
    PY_TOOLSET: ["execute_python", "read_me", "get_symbol"],
    "EditorToolset.EditorAppToolset": ["IsPIERunning", "StartPIE"],
    "SceneCaptureToolset.SceneCaptureToolset": ["Capture", "CaptureGameViewport", "ListWorlds"],
    "Alpha.SharedName": ["Run"],
    "Beta.SharedName": ["Run"],
}


def catalogue_reply(script, name, arguments):
    """(kind, text) for list_toolsets / describe_toolsets / a refused call_tool, else None (answer normally).
    The texts follow UE 5.9's ModelContextProtocol call_tool and list_toolsets."""
    cat = script.catalogue
    if name == "list_toolsets":
        return "ok", "\n".join("- {}: The {} toolset.\nA second line.".format(n, n.split(".")[-1]) for n in cat)
    if name == "describe_toolsets":
        wanted = arguments.get("toolset_names") or list(cat)
        return "ok", json.dumps({"toolsets": {n: {"name": n, "tools": [
            {"name": n + "." + t, "description": "Does {}.\nMore text.".format(t)} for t in cat[n]]}
            for n in wanted if n in cat}})
    toolset, tool = arguments.get("toolset_name", ""), arguments.get("tool_name", "")
    script.sent.append((toolset, tool, arguments.get("arguments")))
    if "." in tool and tool.rsplit(".", 1)[0] in cat:
        toolset, tool = tool.rsplit(".", 1)
    if toolset not in cat:
        return "error", "Toolset '{}' not found. Closest registered toolsets: {}".format(
            toolset, ", ".join(list(cat)[:3]))
    if tool not in cat[toolset]:
        return "error", "Unknown tool {} in toolset {}. Closest tools: {}".format(
            tool, toolset, ", ".join(cat[toolset]))
    return None


def make_handler(script):
    class Handler(BaseHTTPRequestHandler):
        def log_message(self, *args):
            pass

        def _reply(self, code, payload, session="s-1"):
            body = json.dumps(payload).encode()
            self.send_response(code)
            self.send_header("Content-Type", "application/json")
            self.send_header("Mcp-Session-Id", session)
            self.send_header("Content-Length", str(len(body)))
            self.end_headers()
            self.wfile.write(body)

        def do_POST(self):
            length = int(self.headers.get("Content-Length", 0))
            msg = json.loads(self.rfile.read(length) or b"{}")
            method = msg.get("method")
            if method == "initialize":
                script.initializes += 1
                return self._reply(200, {"jsonrpc": "2.0", "id": msg["id"], "result": {"protocolVersion": "2025-06-18"}},
                                   session="s-{}".format(script.initializes))
            if method == "notifications/initialized":
                self.send_response(202)
                self.end_headers()
                return None
            if method == "tools/call":
                if script.hang:
                    threading.Event().wait(5)
                    return None
                if script.forget_session_once and script.initializes == 1:
                    script.forget_session_once = False
                    self.send_response(404)
                    self.end_headers()
                    return None
                params = msg.get("params") or {}
                if script.catalogue is not None:
                    special = catalogue_reply(script, params.get("name"), params.get("arguments") or {})
                    if special is not None:
                        kind, text = special
                        return self._reply(200, {"jsonrpc": "2.0", "id": msg["id"], "result": {
                            "content": [{"type": "text", "text": text}], "isError": kind == "error"}})
                script.calls += 1
                answer = script.answers.pop(0) if script.answers else ("ok", '{"returnValue": "done"}')
                kind, text = answer[0], answer[1]
                if kind == "rpc-error":
                    return self._reply(400, {"jsonrpc": "2.0", "id": msg["id"], "error": {
                        "code": -32603, "message": "busy", "data": {"reason": text}}})
                more = list(answer[2]) if len(answer) > 2 else []
                return self._reply(200, {"jsonrpc": "2.0", "id": msg["id"], "result": {
                    "content": [{"type": "text", "text": text}] + more, "isError": kind == "error"}})
            if method == "tools/list":
                return self._reply(200, {"jsonrpc": "2.0", "id": msg["id"], "result": {"tools": [
                    {"name": "call_tool", "description": "Call a tool by name."},
                    {"name": "list_toolsets", "description": "Lists the toolsets."}]}})
            return self._reply(200, {"jsonrpc": "2.0", "id": msg.get("id"), "result": {}})

    return Handler


@contextlib.contextmanager
def server(script):
    httpd = ThreadingHTTPServer(("127.0.0.1", 0), make_handler(script))
    thread = threading.Thread(target=httpd.serve_forever, daemon=True)
    thread.start()
    try:
        yield httpd.server_address[1]
    finally:
        httpd.shutdown()
        httpd.server_close()


def run_client(argv):
    out, err = io.StringIO(), io.StringIO()
    with contextlib.redirect_stdout(out), contextlib.redirect_stderr(err):
        code = vibeue_client.main(argv)
    return code, out.getvalue(), err.getvalue()


RESULTS = []


def check(name, expected, actual):
    ok = expected == actual
    RESULTS.append(ok)
    print("{} {}: expected {!r}, got {!r}".format("PASS" if ok else "FAIL", name, expected, actual))


def main():
    vibeue_client.use_utf8_output()      # the checks below print arrows
    # Shorten the busy pause so the suite runs in seconds.
    real_sleep = vibeue_client.time.sleep
    vibeue_client.time.sleep = lambda s: real_sleep(min(s, 0.05))

    # 1. Slow task twice, then served.
    script = Script([("error", SLOW), ("error", SLOW)])
    with server(script) as port:
        code, out, err = run_client(["--port", str(port), "call", "EditorToolset.EditorAppToolset", "IsPIERunning"])
    check("slow task: exit code", 0, code)
    check("slow task: calls made (2 refused + 1 served)", 3, script.calls)
    check("slow task: result printed", "done", out.strip())
    check("slow task: says it waited", True, "editor busy" in err)

    # 2. Modal: reported at once, never retried.
    script = Script([("error", MODAL)])
    with server(script) as port:
        code, out, err = run_client(["--port", str(port), "exec", "1+1"])
    check("modal: exit code", vibeue_client.EXIT_MODAL, code)
    check("modal: calls made", 1, script.calls)
    check("modal: message", True, "modal dialog" in err)

    # 3. JSON-RPC level refusals (other methods): slowTaskInProgress retried, modalDialogOpen reported.
    script = Script([("rpc-error", "slowTaskInProgress"), ("rpc-error", "modalDialogOpen")])
    with server(script) as port:
        code, out, err = run_client(["--port", str(port), "exec", "1+1"])
    check("rpc refusals: exit code", vibeue_client.EXIT_MODAL, code)
    check("rpc refusals: calls made", 2, script.calls)

    # 4. A forgotten session (editor restarted): re-initialized once, then served.
    script = Script([], forget_session_once=True)
    with server(script) as port:
        code, out, err = run_client(["--port", str(port), "exec", "1+1"])
    check("forgotten session: exit code", 0, code)
    check("forgotten session: initialize count", 2, script.initializes)

    # 5. Busy longer than --busy-wait: exit 2, nothing run.
    script = Script([("error", SLOW)] * 50)
    with server(script) as port:
        code, out, err = run_client(["--port", str(port), "--busy-wait", "0.2", "exec", "1+1"])
    check("busy-wait runs out: exit code", vibeue_client.EXIT_BUSY, code)

    # 6. No reply within --timeout: exit 5 and a do-not-resend note.
    script = Script([], hang=True)
    with server(script) as port:
        code, out, err = run_client(["--port", str(port), "--timeout", "1", "exec", "1+1"])
    check("timeout: exit code", vibeue_client.EXIT_TIMEOUT, code)
    check("timeout: says do not resend", True, "do not send it again" in err)

    # 7. Nothing listening: exit 4.
    with server(Script([])) as port:
        pass
    code, out, err = run_client(["--port", str(port), "exec", "1+1"])
    check("no server: exit code", vibeue_client.EXIT_CONNECT, code)

    # 8. A health signal that says a modal is open: refused before any tools/call goes out.
    project = tempfile.mkdtemp(prefix="vibeue_client_test_")
    signals = os.path.join(project, "Saved", "VibeUE", "Signals")
    os.makedirs(signals)
    with open(os.path.join(signals, "editor-1234-health.json"), "w") as handle:
        json.dump({"signal": "health", "pid": 1234, "slowTask": False, "modal": True,
                   "modalTitle": "Save Content"}, handle)
    script = Script([])
    with server(script) as port:
        code, out, err = run_client(["--port", str(port), "--project", project, "exec", "1+1"])
    check("health modal: exit code", vibeue_client.EXIT_MODAL, code)
    check("health modal: no tools/call sent", 0, script.calls)
    check("health modal: names the dialog", True, "Save Content" in err)

    lenient_cases()
    quit_cases()
    utf8_case()
    image_cases()
    timeout_health_cases()

    vibeue_client.time.sleep = real_sleep
    failed = RESULTS.count(False)
    print("{} passed, {} failed".format(RESULTS.count(True), failed))
    return 1 if failed else 0


def lenient_cases():
    # 9. A short toolset name: one toolset ends with it, so it is used (notice on stderr) and the call resent.
    script = Script([], catalogue=CATALOGUE)
    with server(script) as port:
        code, out, err = run_client(["--port", str(port), "call", "PythonScriptingTools", "execute_python",
                                     '{"script": {"language": "Python", "content": "1+1"}}'])
    check("short toolset: exit code", 0, code)
    check("short toolset: resent under the full name",
          [("PythonScriptingTools", "execute_python"), (PY_TOOLSET, "execute_python")], [s[:2] for s in script.sent])
    check("short toolset: notice", True, "-> '{}'".format(PY_TOOLSET) in err)

    # 10. Two toolsets end with the name: refused with both named, not resent.
    script = Script([], catalogue=CATALOGUE)
    with server(script) as port:
        code, out, err = run_client(["--port", str(port), "call", "SharedName", "Run"])
    check("ambiguous toolset: exit code", 1, code)
    check("ambiguous toolset: names both", True, "Alpha.SharedName" in out and "Beta.SharedName" in out)
    check("ambiguous toolset: calls sent", 1, len(script.sent))

    # 11. Toolset.Tool as ONE argument, and a dotted tool name after a short toolset: split before sending.
    script = Script([], catalogue=CATALOGUE)
    with server(script) as port:
        code1, _, _ = run_client(["--port", str(port), "call", "EditorToolset.EditorAppToolset.IsPIERunning"])
        code2, _, _ = run_client(["--port", str(port), "call", "PythonScriptingTools", PY_TOOLSET + ".read_me"])
    check("dotted names: exit codes", (0, 0), (code1, code2))
    check("dotted names: sent split", [("EditorToolset.EditorAppToolset", "IsPIERunning"), (PY_TOOLSET, "read_me")],
          [s[:2] for s in script.sent])

    # 12. A tool name in the wrong case: corrected from the catalogue.
    script = Script([], catalogue=CATALOGUE)
    with server(script) as port:
        code, out, err = run_client(["--port", str(port), "call", "EditorToolset.EditorAppToolset", "ispierunning"])
    check("tool case: exit code", 0, code)
    check("tool case: resent as IsPIERunning", "IsPIERunning", script.sent[-1][1])

    # 13. The 5.8 execute_python_code with its code argument goes out as execute_python with script.
    script = Script([], catalogue=CATALOGUE)
    with server(script) as port:
        code, out, err = run_client(["--port", str(port), "call", PY_TOOLSET, "execute_python_code", '{"code": "2+2"}'])
    check("5.8 name: exit code", 0, code)
    check("5.8 name: sent", (PY_TOOLSET, "execute_python", {"script": {"language": "Python", "content": "2+2"}}),
          script.sent[0])
    check("5.8 name: notice", True, "UE 5.8 name" in err)

    # 14. tools <pattern>: only the matches, one line each with the first description line.
    script = Script([], catalogue=CATALOGUE)
    with server(script) as port:
        code, out, err = run_client(["--port", str(port), "tools", "capture"])
        code_none, _, err_none = run_client(["--port", str(port), "tools", "zzz"])
    lines = [line for line in out.splitlines() if line.strip()]
    check("tools capture: exit code", 0, code)
    check("tools capture: lines (the toolset and its 2 capture tools)", 3, len(lines))
    check("tools capture: one-line description", True,
          any(line.endswith("- Does CaptureGameViewport.") for line in lines))
    check("tools zzz: exit 1 and says so", (1, True), (code_none, "nothing is named like" in err_none))


def quit_cases():
    # A process that has already ended stands in for the editor that quit.
    gone = subprocess.Popen([sys.executable, "-c", "pass"])
    gone.wait()

    # 15. A clean editor: vibeue.quit_editor answers, the pid ends, exit 0 and {"quit": true}.
    answer = json.dumps({"pid": gone.pid, "dirty": [], "quitting": True, "discarded": [], "reason": ""})
    script = Script([("ok", json.dumps({"returnValue": answer}))])
    with server(script) as port:
        code, out, err = run_client(["--port", str(port), "quit", "--quit-wait", "5"])
    check("quit: exit code", 0, code)
    check("quit: prints quit true", True, json.loads(out or "{}").get("quit"))

    # 16. Unsaved packages: refused, exit 1, the packages named.
    refused = json.dumps({"pid": os.getpid(), "dirty": ["/Game/Maps/A"], "quitting": False, "discarded": [],
                          "reason": "1 unsaved package(s) would be lost"})
    script = Script([("ok", json.dumps({"returnValue": refused}))])
    with server(script) as port:
        code, out, err = run_client(["--port", str(port), "quit"])
    check("quit refused: exit code", 1, code)
    check("quit refused: names the package", True, "/Game/Maps/A" in err)

    # 17. An editor without vibeue.quit_editor quits at once: the reply is "Canceled". That is success once
    # the editor's port has closed (stood in for here: the stand-in itself must stay up to send the reply).
    script = Script([("error", "Canceled")])
    with server(script) as port:
        client = vibeue_client.Client("http://127.0.0.1:{}/mcp".format(port), timeout=5)
        real_port_open = vibeue_client.port_open
        vibeue_client.port_open = lambda url, timeout=1.0: False
        try:
            result = client.quit_editor(wait=2)
        finally:
            vibeue_client.port_open = real_port_open
    check("quit cancelled: counted as success", (True, "quit_editor (reply cancelled by the quit)"),
          (result.get("quit"), result.get("how")))


def utf8_case():
    # 18. An arrow in a result through a cp1252 stdout: printed as UTF-8, exit 0 (UnicodeEncodeError before #722).
    script = Script([("ok", json.dumps({"returnValue": "\u2192 15\u00b0"}))])
    env = dict(os.environ, PYTHONIOENCODING="cp1252", PYTHONUTF8="0")
    with server(script) as port:
        proc = subprocess.run([sys.executable, "-I", os.path.join(os.path.dirname(HERE), "vibeue_client.py"),
                               "--port", str(port), "exec", "1"], env=env, capture_output=True, timeout=60)
    check("cp1252 stdout: exit code", 0, proc.returncode)
    check("cp1252 stdout: UTF-8 arrow", "\u2192 15\u00b0", proc.stdout.decode("utf-8", "replace").strip())


def _png_chunk(kind, data):
    return (len(data).to_bytes(4, "big") + kind + data
            + (zlib.crc32(kind + data) & 0xFFFFFFFF).to_bytes(4, "big"))


def _png_fixture():
    """A complete 2x1 RGB PNG (red, blue), built here so the suite needs no binary file."""
    header = (2).to_bytes(4, "big") + (1).to_bytes(4, "big") + bytes([8, 2, 0, 0, 0])
    pixels = zlib.compress(b"\x00" + b"\xff\x00\x00" + b"\x00\x00\xff")
    return (b"\x89PNG\r\n\x1a\n" + _png_chunk(b"IHDR", header) + _png_chunk(b"IDAT", pixels)
            + _png_chunk(b"IEND", b""))


CAPTURE = "SceneCaptureToolset.SceneCaptureToolset.Capture"
CAPTURE_TEXT = json.dumps({"returnValue": {"image": "urn:toolresult:Capture:fixture:/returnValue/image",
                                           "warnings": []}})


def _image_block(data, mime="image/png"):
    return {"type": "image", "mimeType": mime, "data": data}


def _read_bytes(path):
    try:
        with open(path, "rb") as handle:
            return handle.read()
    except OSError:
        return None


def image_cases():
    png = _png_fixture()
    good = _image_block(base64.b64encode(png).decode("ascii"))
    reply = ("ok", CAPTURE_TEXT, [good])
    folder = tempfile.mkdtemp(prefix="vibeue_client_image_")
    shown = vibeue_client._unwrap_call_tool_text(CAPTURE_TEXT)

    # 19. The reply shape itself: plain output is the text (the reference), and stderr says an image came with it.
    script = Script([reply])
    with server(script) as port:
        code, out, err = run_client(["--port", str(port), "call", CAPTURE])
    check("image, plain: exit code", 0, code)
    check("image, plain: stdout is the unwrapped text, unchanged", shown, out.rstrip("\n"))
    check("image, plain: stderr names --image-out", True, "--image-out" in err and "image content block" in err)

    # 20. --json prints both blocks, bytes included, and needs no hint.
    script = Script([reply])
    with server(script) as port:
        code, out, err = run_client(["--port", str(port), "--json", "call", CAPTURE])
    raw = json.loads(out)
    check("image, --json: exit code", 0, code)
    check("image, --json: both content blocks", ["text", "image"], [c.get("type") for c in raw["content"]])
    check("image, --json: the block decodes to the PNG", png, base64.b64decode(raw["content"][1]["data"]))
    check("image, --json: no hint on stderr", "", err)

    # 21. A reply without an image block prints no hint.
    script = Script([("ok", '{"returnValue": "done"}')])
    with server(script) as port:
        code, out, err = run_client(["--port", str(port), "call", CAPTURE])
    check("no image, plain: nothing on stderr", (0, "done", ""), (code, out.strip(), err))

    # 22. --image-out writes the PNG byte for byte, creating the folder; stdout is what it is without the option.
    target = os.path.join(folder, "new", "shot.png")
    script = Script([reply])
    with server(script) as port:
        code, out, err = run_client(["--port", str(port), "call", "--image-out", target, CAPTURE])
    check("--image-out: exit code", 0, code)
    check("--image-out: file equals the PNG", png, _read_bytes(target))
    check("--image-out: stdout unchanged", shown, out.rstrip("\n"))
    check("--image-out: says what it wrote", True, "wrote" in err and "shot.png" in err)
    check("--image-out: no temporary file left", ["shot.png"], os.listdir(os.path.dirname(target)))

    # 23. After the positional arguments, with --json, over an older file: replaced, and stdout is the raw JSON.
    with open(target, "wb") as handle:
        handle.write(b"older capture")
    script = Script([reply])
    with server(script) as port:
        code, out, err = run_client(["--port", str(port), "--json", "call", CAPTURE, "{}", "--image-out", target])
    check("--image-out with --json: exit code", 0, code)
    check("--image-out with --json: file replaced by the PNG", png, _read_bytes(target))
    check("--image-out with --json: stdout is the raw result", ["text", "image"],
          [c.get("type") for c in json.loads(out)["content"]])

    # 24. Replies that must not be written: the seeded destination keeps its bytes, exit 1, a reason on stderr.
    seeded = os.path.join(folder, "seeded.png")
    seed = b"known bytes that must survive"
    bad_crc = bytearray(png)
    bad_crc[-13] ^= 0xFF                 # inside IDAT's CRC
    refused = [
        ("no image block", ("ok", CAPTURE_TEXT), "no image content block"),
        ("two image blocks", ("ok", CAPTURE_TEXT, [good, good]), "2 image content blocks"),
        ("invalid base64", ("ok", CAPTURE_TEXT, [_image_block("urn:toolresult:Capture:fixture")]), "base64"),
        ("truncated PNG", ("ok", CAPTURE_TEXT, [_image_block(base64.b64encode(png[:-20]).decode("ascii"))]),
         "not a complete PNG"),
        ("PNG with a bad CRC", ("ok", CAPTURE_TEXT, [_image_block(base64.b64encode(bytes(bad_crc)).decode("ascii"))]),
         "CRC"),
        ("not a PNG", ("ok", CAPTURE_TEXT, [_image_block(base64.b64encode(b"GIF89a....").decode("ascii"))]),
         "PNG signature"),
        ("another mime type", ("ok", CAPTURE_TEXT, [_image_block(good["data"], "image/jpeg")]), "image/jpeg"),
        ("tool error with an image", ("error", "Capture failed: no such world", [good]), "the tool failed"),
    ]
    for name, answer, reason in refused:
        with open(seeded, "wb") as handle:
            handle.write(seed)
        script = Script([answer])
        with server(script) as port:
            code, out, err = run_client(["--port", str(port), "call", "--image-out", seeded, CAPTURE])
        check("--image-out, {}: exit code".format(name), vibeue_client.EXIT_FAILED, code)
        check("--image-out, {}: destination untouched".format(name), seed, _read_bytes(seeded))
        check("--image-out, {}: stderr says why".format(name), True, reason in err)
        check("--image-out, {}: the text is still printed".format(name), True, bool(out.strip()))
    check("--image-out refusals: no temporary file left", ["new", "seeded.png"], sorted(os.listdir(folder)))

    # 25. The missing-block message explains the reference when the text carries one, and not otherwise.
    script = Script([("ok", '{"returnValue": "done"}')])
    with server(script) as port:
        code, out, err = run_client(["--port", str(port), "call", "--image-out", seeded, CAPTURE])
    check("--image-out, plain result: exit code and no urn talk", (vibeue_client.EXIT_FAILED, False),
          (code, "urn:toolresult" in err))


def _write_health(signals, pid, port, age_s=0.0, name_pid=None, **fields):
    """A health file as VibeUEHealthSignal.cpp writes it, for editor `pid` on `port`, last written age_s ago."""
    data = {"signal": "health", "pid": pid, "gameThreadStallSeconds": 0.03, "mcpPort": port, "mcpListening": True,
            "shaderJobs": 0, "assetCompilations": 0, "slowTask": False, "slowTaskText": "", "slowTaskSeconds": 0,
            "modal": False, "modalTitle": "", "modalSeconds": 0}
    data.update(fields)
    path = os.path.join(signals, "editor-{}-health.json".format(pid if name_pid is None else name_pid))
    with open(path, "w") as handle:
        json.dump(data, handle)
    stamp = time.time() - age_s
    os.utime(path, (stamp, stamp))
    return path


@contextlib.contextmanager
def no_reply(error):
    """urlopen raises `error` at once: the client's timeout handling without the wait or a server."""
    real_urlopen = vibeue_client.urllib.request.urlopen

    def raising(*args, **kwargs):
        raise error

    vibeue_client.urllib.request.urlopen = raising
    try:
        yield
    finally:
        vibeue_client.urllib.request.urlopen = real_urlopen


def timeout_health_cases():
    """After a timeout: one more stderr line from the health sample of the editor on that port, exit 5 as before."""
    project = tempfile.mkdtemp(prefix="vibeue_client_timeout_")
    signals = os.path.join(project, "Saved", "VibeUE", "Signals")
    os.makedirs(signals)
    me = os.getpid()                     # a running process stands in for the editor
    gone = subprocess.Popen([sys.executable, "-c", "pass"])
    gone.wait()
    other = subprocess.Popen([sys.executable, "-c", "import time; time.sleep(120)"])   # a second running editor
    timed_out = socket.timeout("timed out")
    port = 8765                          # nothing listens here: urlopen is stubbed in every case but the first

    def clear():
        for name in os.listdir(signals):
            os.remove(os.path.join(signals, name))

    def run(*extra):
        return run_client(list(extra) + ["--project", project, "exec", "1+1"])

    def lines(err):
        return [line for line in err.splitlines() if line.strip()]

    try:
        # 26. A fresh sample of the editor on this port, against a server that never answers (the first timeout
        # branch): exit 5 and the do-not-resend note as before, then the sample's age and readings.
        script = Script([], hang=True)
        with server(script) as live:
            _write_health(signals, me, live, gameThreadStallSeconds=12.34, slowTask=True, slowTaskText="Saving...",
                          slowTaskSeconds=11.9, shaderJobs=14)
            code, out, err = run("--port", str(live), "--timeout", "1")
        check("timeout, fresh sample: exit code", vibeue_client.EXIT_TIMEOUT, code)
        check("timeout, fresh sample: says do not resend", True, "do not send it again; read the Output Log" in err)
        check("timeout, fresh sample: two stderr lines", 2, len(lines(err)))
        check("timeout, fresh sample: age and readings", True, bool(re.search(
            r"health sample \d+\.\d s old \(pid {}\): game thread stalled 12\.3 s, slow task 'Saving\.\.\.' for "
            r"11\.9 s, 14 shader jobs$".format(me), err.strip())))

        # 27. The second timeout branch (URLError around a timeout, as a connect that times out raises): the same.
        clear()
        _write_health(signals, me, port)
        with no_reply(urllib.error.URLError(timed_out)):
            code, out, err = run("--port", str(port))
        check("timeout, URLError branch: exit code", vibeue_client.EXIT_TIMEOUT, code)
        check("timeout, URLError branch: says do not resend", True, "do not send it again." in err)
        check("timeout, URLError branch: readings of an idle editor", True, bool(re.search(
            r"health sample \d+\.\d s old \(pid {}\): game thread stalled 0\.0 s, no slow task, 0 shader jobs$".format(
                me), err.strip())))

        # 28. Two editors of one project: the sample is the one for this port, not the newest file. An open modal
        # is named; shaderJobs -1 (not sampled yet) is left out.
        clear()
        _write_health(signals, me, port, age_s=4, modal=True, modalTitle="Message", shaderJobs=-1)
        _write_health(signals, other.pid, port + 1, gameThreadStallSeconds=99)
        with no_reply(timed_out):
            code, out, err = run("--port", str(port))
        check("timeout, two editors: exit code", vibeue_client.EXIT_TIMEOUT, code)
        check("timeout, two editors: the sample for this port", True, bool(re.search(
            r"health sample [45]\.\d s old \(pid {}\): game thread stalled 0\.0 s, no slow task, modal dialog "
            r"'Message'$".format(me), err.strip())))

        # 29. Samples that are not usable: one short line, never the readings, exit 5 unchanged.
        def stale():
            _write_health(signals, me, port, age_s=300, gameThreadStallSeconds=77)

        def malformed():
            for pid, text in ((me, '{"signal": "health", "pid": '), (other.pid, "[]"), (gone.pid, '"health"')):
                with open(os.path.join(signals, "editor-{}-health.json".format(pid)), "w") as handle:
                    handle.write(text)

        def wrong_types():
            _write_health(signals, me, "eight thousand")
            _write_health(signals, other.pid, port, gameThreadStallSeconds="long")

        unusable = [
            ("stale sample", stale, r"no usable health sample for port {}: the newest \(pid {}\) is 30\d s old$".format(
                port, me)),
            ("malformed files", malformed, None),
            ("values of the wrong type", wrong_types, None),
            ("another port", lambda: _write_health(signals, me, port + 1, gameThreadStallSeconds=77), None),
            ("a pid that has ended", lambda: _write_health(signals, gone.pid, port, gameThreadStallSeconds=77), None),
            ("a pid that is not the file's", lambda: _write_health(signals, me, port, name_pid=gone.pid), None),
            ("an editor that is not listening", lambda: _write_health(signals, me, port, mcpListening=False), None),
            ("no health file", lambda: None, None),
        ]
        for name, prepare, pattern in unusable:
            clear()
            prepare()
            with no_reply(timed_out):
                code, out, err = run("--port", str(port))
            pattern = pattern or r"no usable health sample for port {} \(none from a running editor".format(port)
            check("timeout, {}: exit code".format(name), vibeue_client.EXIT_TIMEOUT, code)
            check("timeout, {}: says do not resend".format(name), True, "do not send it again" in err)
            check("timeout, {}: one line, no readings".format(name), (2, True, False),
                  (len(lines(err)), bool(re.search(pattern, lines(err)[-1])), "game thread" in err))
        clear()
        malformed()
        check("malformed files: the reader skips them (a TypeError before)", None,
              vibeue_client.HealthSignal(project).read())

        # 30. Nothing is added without --project, or for an endpoint on another machine: stderr is the one line.
        clear()
        _write_health(signals, me, port, gameThreadStallSeconds=77)
        with no_reply(timed_out):
            code_bare, _, err_bare = run_client(["--port", str(port), "exec", "1+1"])
            code_far, _, err_far = run("--url", "http://192.0.2.1:{}/mcp".format(port))
            code_name, _, err_name = run("--url", "http://localhost:{}/mcp".format(port))
        check("timeout, no --project: exit code and one stderr line", (vibeue_client.EXIT_TIMEOUT, 1),
              (code_bare, len(lines(err_bare))))
        check("timeout, remote --url: exit code and one stderr line", (vibeue_client.EXIT_TIMEOUT, 1),
              (code_far, len(lines(err_far))))
        check("timeout, localhost --url: the sample is read", (vibeue_client.EXIT_TIMEOUT, True),
              (code_name, "game thread stalled 77.0 s" in err_name))
    finally:
        other.kill()
        other.wait()


if __name__ == "__main__":
    sys.exit(main())
