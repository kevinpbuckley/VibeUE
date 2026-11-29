#!/usr/bin/env python3
# Copyright Buckley Builds LLC 2026 All Rights Reserved.
"""Generate the static API reference in docs/api (#723), so agents can read VibeUE's API with no editor running.

    python scripts/generate_api_docs.py --port 8000          # every page, from a running editor
    python scripts/generate_api_docs.py --module-only        # docs/api/vibeue-module.md only, no editor
    python scripts/generate_api_docs.py --port 8000 --check  # write nothing; fail when a page differs

Writes:
  docs/api/<Service>.md     one page per Python-visible VibeUE class (every service, unreal.PythonTools): each
                            method's Python signature, description, return shape, whether it is also an MCP tool (its
                            toolset, tool name and call_tool signature) and any demotion / deprecation note
  docs/api/vibeue-module.md the public helpers of Content/Python/vibeue.py (rendered from the file, no editor)
  docs/api/index.md         one line per page

The service pages come from the editor's reflection, through the same code Epic's get_symbol uses
(editor_toolset.toolsets.python_scripting: docstring signatures, editor properties, the ToolsetRegistry schemas).
So run it against an editor that runs a BUILD OF THIS TREE (BuildAndLaunchGame, or a host project with this
plugin's package): the script refuses when the editor's methods differ from the UFUNCTIONs in Source/ (a stale
build), unless --allow-mismatch. The editor must be on this machine: it writes its extraction to a temp file
that this script reads back.

Output is deterministic (sorted, no timestamps): regenerating an unchanged tree changes nothing.
scripts/check_api_docs.py (run by check_skills_consistency.py) fails when the pages fall behind the source.

Uses only the standard library and scripts/vibeue_client.py (the MCP client). Options: --url, --port, --timeout,
--check, --dump FILE (keep the raw extraction), --from-json FILE (render a kept extraction, no editor),
--allow-mismatch.
"""

import argparse
import json
import os
import re
import sys
import tempfile
from pathlib import Path

HERE = Path(__file__).resolve().parent
sys.path.insert(0, str(HERE))

import check_api_docs as source_scan  # noqa: E402  (same folder)

API_DIR = source_scan.API_DIR
REPO = source_scan.REPO

# Runs inside the editor (execute_python). __CLASSES__ / __OUT__ are replaced with JSON literals.
EDITOR_SCRIPT = r'''
import inspect
import json
import re
import unreal
from editor_toolset.toolsets import python_scripting as ps

PST = ps.PythonScriptingTools
CLASSES = __CLASSES__
OUT = __OUT__


def vibeue_type(type_name):
    """(kind, python class) when unreal.<type_name> is a struct, enum or class of /Script/VibeUE, else None."""
    t = getattr(unreal, type_name, None)
    if not inspect.isclass(t):
        return None
    for getter, kind in (("static_struct", "struct"), ("static_enum", "enum"), ("static_class", "class")):
        fn = getattr(t, getter, None)
        if not callable(fn):
            continue
        try:
            reflected = fn()
        except Exception:
            continue
        if reflected is not None and reflected.get_path_name().startswith("/Script/VibeUE."):
            return kind, t
    return None


def type_names(text):
    return set(re.findall(r"\b[A-Z]\w+\b", text or ""))


def describe_type(kind, t):
    entry = {"kind": kind, "description": "\n".join(PST._class_description(t)).strip()}
    if kind == "enum":
        values = []
        type_kind = PST._type_kind(unreal, t)
        for name in vars(t):
            if not name.startswith("_") and PST._is_enum_value(t, type_kind, name):
                values.append([name, int(ps._enum_attribute(t, name).value)])
        entry["values"] = sorted(values, key=lambda v: (v[1], v[0]))
    else:
        entry["fields"] = [list(p) for p in PST._editor_properties(t)]
    return entry


toolsets = {}
for toolset in ps._registered_toolsets():
    name = str(toolset.get("name", ""))
    if name.startswith("VibeUE."):
        tools = {}
        for tool in toolset.get("tools", []):
            full = str(tool.get("name", ""))
            short = full.rpartition(".")[2]
            tools[short] = {"name": full, "signature": PST._tool_signature(short, tool),
                            "description": str(tool.get("description", "")).strip()}
        toolsets[name.partition(".")[2]] = {"name": name, "tools": tools}

result = {"classes": {}, "missing": [], "types": {}}
pending = set()
for py_name in CLASSES:
    cls = getattr(unreal, py_name, None)
    if not inspect.isclass(cls):
        result["missing"].append(py_name)
        continue
    methods = {}
    for name in sorted(vars(cls)):
        if name.startswith("_") or not inspect.isroutine(getattr(cls, name, None)):
            continue
        member = vars(cls)[name]
        routine = PST._parse_routine(member)
        methods[name] = {
            "signature": PST._routine_signature(name, member),
            "returns": routine.returns if routine is not None else "",
            "body": (routine.body if routine is not None else ps._doc(member)).strip(),
        }
        pending |= type_names(methods[name]["signature"])
    toolset = toolsets.get(py_name)
    result["classes"][py_name] = {
        "description": "\n".join(PST._class_description(cls)).strip(),
        "methods": methods,
        "toolset": toolset["name"] if toolset else "",
        "tools": toolset["tools"] if toolset else {},
    }

seen = set()
while pending:
    type_name = pending.pop()
    if type_name in seen:
        continue
    seen.add(type_name)
    found = vibeue_type(type_name)
    if found is None or type_name in CLASSES:
        continue
    entry = describe_type(*found)
    result["types"][type_name] = entry
    for field in entry.get("fields", []):
        pending |= type_names(field[1])

with open(OUT, "w", encoding="utf-8") as handle:
    json.dump(result, handle, sort_keys=True, indent=1)
{"out": OUT, "classes": len(result["classes"]), "missing": result["missing"], "types": len(result["types"])}
'''

NOTE_RE = re.compile(r"deprecat|demoted|not an ai tool|superseded|replaced by|no longer|removed in", re.I)


def extract(url, timeout):
    """Run EDITOR_SCRIPT in the editor at url; return the extraction dict."""
    import vibeue_client  # noqa: E402  (scripts/, standard library only)

    classes = sorted(source_scan.scan_headers())
    handle, out = tempfile.mkstemp(prefix="vibeue_api_", suffix=".json")
    os.close(handle)
    script = EDITOR_SCRIPT.replace("__CLASSES__", json.dumps(classes)).replace(
        "__OUT__", json.dumps(out.replace("\\", "/")))
    client = vibeue_client.Client(url, timeout=timeout)
    try:
        text, is_error, _ = client.run_python(script)
    except vibeue_client.ClientError as exc:
        sys.exit("generate_api_docs: {}".format(exc))
    if is_error:
        sys.exit("generate_api_docs: the editor script failed:\n" + text)
    print("editor: " + text.strip())
    try:
        with open(out, encoding="utf-8") as fh:
            return json.load(fh)
    finally:
        os.remove(out)


# ---------------------------------------------------------------------------------------------
# Rendering
# ---------------------------------------------------------------------------------------------

def _cell(text):
    return " ".join((text or "").split()).replace("|", "\\|")


def _summary(body):
    """The description's first sentence (up to an Args:/Returns:/@param section)."""
    lines = []
    for line in (body or "").splitlines():
        stripped = line.strip()
        if not stripped and lines:
            break
        if re.match(r"(Args|Returns|Raises|Example|Python|@param|@return)\b", stripped):
            break
        if stripped:
            lines.append(stripped)
    text = " ".join(lines)
    m = re.match(r"(.+?[.!?])(\s|$)", text)
    text = m.group(1) if m else text
    if len(text) > 240:
        text = text[:240].rsplit(" ", 1)[0] + " ..."
    return text


def _sentences(text):
    return re.split(r"(?<=[.!?])\s+(?=[A-Z`(])", " ".join((text or "").split()))


def _notes(body, class_description="", names=()):
    """Sentences that say a call is demoted, deprecated or replaced: from its own description, and from the class
    description where a sentence names the call (by its C++ or Python name)."""
    notes = [s for s in _sentences(body) if NOTE_RE.search(s)]
    for sentence in _sentences(class_description):
        if NOTE_RE.search(sentence) and sentence not in notes and any(
                re.search(r"\b{}\b".format(re.escape(n)), sentence) for n in names if n):
            notes.append(sentence)
    return [n if len(n) <= 320 else n[:320].rsplit(" ", 1)[0] + " ..."
            for n in notes]


def _group_methods(info):
    """Methods grouped by their match key: {key: [names]} (a ScriptName alias shares its function's key)."""
    groups = {}
    for name in info["methods"]:
        groups.setdefault(source_scan.match_key(name), []).append(name)
    for names in groups.values():
        names.sort(key=lambda n: (len(n), n))
    return groups


def render_class(py, header_info, info, types):
    cpp = header_info["cpp"]
    groups = _group_methods(info)
    by_cpp_key = {source_scan.match_key(header_info["functions"][n]["script_name"].split(";")[0] or n): n
                  for n in header_info["functions"]}
    tools_by_key = {source_scan.match_key(short): tool for short, tool in info["tools"].items()}
    functions = sorted(header_info["functions"])
    lines = ["<!-- generated by scripts/generate_api_docs.py: class={} python={} source-hash={} functions={} -->"
             .format(cpp, py, header_info["hash"], ",".join(functions)), "",
             "# " + py, "",
             "`unreal.{}`: C++ `{}` in `{}`.".format(py, cpp, header_info["header"])]
    tool_count = len(info["tools"])
    if info["toolset"]:
        lines.append("MCP toolset `{}` ({} of its {} Python methods are also MCP tools; call them with `call_tool` "
                     "and camelCase arguments). The others are Python only: call them inside `execute_python`."
                     .format(info["toolset"], tool_count, len(groups)))
    else:
        lines.append("No MCP toolset: every method here is Python only. Call it inside `execute_python` as "
                     "`unreal.{}.<method>(...)`.".format(py))
    lines += ["Generated from the editor's reflection (what `get_symbol` shows). Back to the [API index](index.md).",
              ""]
    if info["description"]:
        lines += ["```text", info["description"], "```", ""]

    used_types = set()
    entries = []
    for key in sorted(groups, key=lambda k: groups[k][0]):
        names = groups[key]
        name = names[0]
        method = info["methods"][name]
        tool = tools_by_key.get(key)
        returned = [t for t in re.findall(r"\b[A-Z]\w+\b", method["returns"]) if t in types]
        params = [t for t in re.findall(r"\b[A-Z]\w+\b", method["signature"].split(")")[0]) if t in types]
        used_types.update(returned + params)
        entries.append((name, names[1:], method, tool, returned, by_cpp_key.get(key, "")))

    lines += ["## Methods", "", "| Method | MCP tool | Summary |", "|---|---|---|"]
    for name, _, method, tool, _, _ in entries:
        lines.append("| [`{}`](#{}) | {} | {} |".format(
            name, name, "`{}`".format(tool["name"].rpartition(".")[2]) if tool else "Python only",
            _cell(_summary(method["body"]))))

    lines += ["", "## Reference"]
    for name, aliases, method, tool, returned, cpp_name in entries:
        lines += ["", "### " + name, "", "```python", method["signature"], "```", ""]
        lines.append("- Call: `unreal.{}.{}(...)`{}".format(
            py, name, " (C++ `{}::{}`)".format(cpp, cpp_name) if cpp_name else ""))
        if tool:
            lines.append("- MCP tool: `{}`, `call_tool` signature `{}`".format(tool["name"], tool["signature"]))
        else:
            lines.append("- MCP tool: none (Python only: `execute_python`)")
        if aliases:
            lines.append("- Also exposed as: " + ", ".join("`{}`".format(a) for a in aliases))
        if returned:
            lines.append("- Returns: " + ", ".join("[`{}`](#{})".format(t, t.lower()) for t in returned))
        for note in _notes(method["body"], info["description"], [cpp_name] + [name] + aliases):
            lines.append("- Note: " + note)
        if not tool and cpp_name and header_info["functions"][cpp_name]["ai_callable"]:
            lines.append("- Note: marked AICallable in C++, but `{}` is not a registered toolset, so this is not an "
                         "MCP tool.".format(cpp))
        if method["body"]:
            lines += ["", "```text", method["body"], "```"]

    # Types used by this page, and the VibeUE types their fields use in turn.
    closure, queue = set(), sorted(used_types)
    while queue:
        t = queue.pop()
        if t in closure or t not in types:
            continue
        closure.add(t)
        for field in types[t].get("fields", []):
            queue.extend(x for x in re.findall(r"\b[A-Z]\w+\b", field[1]) if x in types)
    if closure:
        lines += ["", "## Types"]
        for t in sorted(closure):
            entry = types[t]
            lines += ["", "### " + t, "", "`unreal.{}` ({}).".format(t, entry["kind"])]
            if entry["description"]:
                lines += ["", "```text", entry["description"], "```"]
            if entry.get("fields"):
                described = any(field[3] for field in entry["fields"])
                lines += ["", "| Field | Type | Access |" + (" Description |" if described else ""),
                          "|---|---|---|" + ("---|" if described else "")]
                for field_name, field_type, access, description in entry["fields"]:
                    lines.append("| `{}` | `{}` | {} |".format(field_name, _cell(field_type), _cell(access))
                                 + (" {} |".format(_cell(description)) if described else ""))
            if entry.get("values"):
                lines += ["", "| Value | Number |", "|---|---|"]
                lines += ["| `{}` | {} |".format(v, n) for v, n in entry["values"]]
    return "\n".join(lines) + "\n"


def render_index(headers, data):
    lines = ["<!-- generated by scripts/generate_api_docs.py: do not edit by hand -->", "",
             "# VibeUE API reference", "",
             "Every Python-visible VibeUE class and the `vibeue` helper module, readable with no editor running.",
             "Search it like any text: `rg set_pie_settings docs/api` finds the signature, whether the call is an MCP",
             "tool, and its notes. In a live editor `get_symbol` / `search_symbols` show the same reflection data.",
             "",
             "- Python methods are called inside `execute_python` as `unreal.<Class>.<method>(...)`.",
             "- \"MCP tools\" are the methods also registered with Epic's ToolsetRegistry: `call_tool(toolset_name=",
             "  \"VibeUE.<Class>\", tool_name=\"<Tool>\", arguments={camelCase})`, or `await call_tool(\"VibeUE.<Class>.<Tool>\",",
             "  ...)` in a script. A method marked Python only is not a tool (often a demoted helper: see its note).",
             "- [`vibeue` module](vibeue-module.md): the helpers in `Content/Python/vibeue.py` (`import vibeue`):",
             "  `pie_session`, `gate_session`, `safe_load_level`, `capture_game`, `start_job`, `wait_for` and the rest.",
             "",
             "| Class | MCP toolset | Methods | Tools | Summary |", "|---|---|---|---|---|"]
    for py in sorted(headers):
        info = data["classes"][py]
        groups = _group_methods(info)
        lines.append("| [{}]({}.md) | {} | {} | {} | {} |".format(
            py, py, "`{}`".format(info["toolset"]) if info["toolset"] else "none", len(groups), len(info["tools"]),
            _cell(_summary(info["description"]))))
    lines += ["", "## Keeping it current", "",
              "Generated by `scripts/generate_api_docs.py` (service pages from a running editor that runs a build of",
              "this tree; `--module-only` for the `vibeue` page alone). `scripts/check_api_docs.py`, which",
              "`scripts/check_skills_consistency.py` runs, fails when a page falls behind the source."]
    return "\n".join(lines) + "\n"


def write(path, text):
    old = path.read_text(encoding="utf-8") if path.is_file() else None
    if old != text:
        path.write_text(text, encoding="utf-8", newline="\n")
        return True
    return False


def main(argv=None):
    parser = argparse.ArgumentParser(description=__doc__.split("\n\n")[0])
    parser.add_argument("--url")
    parser.add_argument("--port", type=int, default=8000)
    parser.add_argument("--timeout", type=float, default=300.0)
    parser.add_argument("--module-only", action="store_true", help="regenerate vibeue-module.md only (no editor)")
    parser.add_argument("--check", action="store_true",
                        help="write nothing; exit 1 when a page on disk differs from what this editor reflects")
    parser.add_argument("--dump", help="also write the raw editor extraction to this JSON file")
    parser.add_argument("--from-json", help="render from a kept extraction instead of asking an editor")
    parser.add_argument("--allow-mismatch", action="store_true",
                        help="write pages even when the editor's methods differ from Source/ (stale build)")
    args = parser.parse_args(argv)

    pages = {source_scan.MODULE_PAGE: source_scan.render_module_page()}
    if not args.module_only:
        headers = source_scan.scan_headers()
        if args.from_json:
            with open(args.from_json, encoding="utf-8") as fh:
                data = json.load(fh)
        else:
            data = extract(args.url or "http://127.0.0.1:{}/mcp".format(args.port), args.timeout)
        if args.dump:
            with open(args.dump, "w", encoding="utf-8") as fh:
                json.dump(data, fh, sort_keys=True, indent=1)

        problems = ["unreal.{} does not exist in the editor".format(m) for m in data.get("missing", [])]
        for py, header_info in headers.items():
            info = data["classes"].get(py)
            if info is None:
                continue
            source_keys = {source_scan.match_key(f["script_name"].split(";")[0] or n)
                           for n, f in header_info["functions"].items()}
            editor_keys = set(_group_methods(info))
            if source_keys - editor_keys:
                problems.append("{}: in Source/ but not in the editor: {}".format(
                    py, sorted(source_keys - editor_keys)))
            if editor_keys - source_keys:
                problems.append("{}: in the editor but not in Source/: {}".format(
                    py, sorted(editor_keys - source_keys)))
        if problems:
            print("generate_api_docs: the editor does not run a build of this tree:")
            for p in problems:
                print("  - " + p)
            if not args.allow_mismatch:
                print("Build this tree into the editor and run again (or pass --allow-mismatch).")
                return 2

        present = [py for py in headers if py in data["classes"]]
        for py in present:
            pages[py + ".md"] = render_class(py, headers[py], data["classes"][py], data["types"])
        pages[source_scan.INDEX_PAGE] = render_index(present, data)

    stale = []
    if not args.module_only and API_DIR.is_dir():
        stale = [page for page in sorted(API_DIR.glob("*.md"))
                 if page.name not in pages and source_scan.read_marker(page)]

    if args.check:
        differ = [name for name, text in sorted(pages.items())
                  if not (API_DIR / name).is_file() or (API_DIR / name).read_text(encoding="utf-8") != text]
        differ += [page.name + " (stale)" for page in stale]
        if differ:
            print("generate_api_docs --check: FAIL, {} page(s) differ from the editor: {}".format(
                len(differ), ", ".join(differ)))
            return 1
        print("generate_api_docs --check: OK, {} page(s) match".format(len(pages)))
        return 0

    API_DIR.mkdir(parents=True, exist_ok=True)
    changed = [name for name, text in sorted(pages.items()) if write(API_DIR / name, text)]
    for page in stale:
        page.unlink()
        changed.append(page.name + " (deleted)")
    print("generate_api_docs: {} page(s) written, {} changed{}".format(
        len(pages), len(changed), (": " + ", ".join(changed)) if changed else ""))
    return 0


if __name__ == "__main__":
    sys.exit(main())
