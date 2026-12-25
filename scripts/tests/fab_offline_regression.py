"""Regression checks for the offline Fab facts in Skills/fab-content/SKILL.md. Needs UE 5.9 with VibeUE and the
engine's Fab plugin; runs in a full editor (through call_tool) or a --commandlet run (through vibeue.exec_tool).
No sign-in, no network: every call is refused by InstallFabListing's own argument checks before it reaches Fab.

    import sys
    sys.path.insert(0, r"<VibeUE>/scripts/tests")
    import fab_offline_regression as t
    await t.run(globals().get("call_tool"))     # {"passed": [...], "failed": [...], "not_run": [...], "details": {...}}

Creates nothing. Checks:
  * engine: InstallFabListing refuses assetFormat "texture-set" and "GLTF" (formats are case-sensitive) and names
    the formats it installs;
  * doc: the skill lists exactly those formats, and names texture-set as not installable;
  * doc: the skill's InstallFabListing recipe goes through call_tool, since unreal.FabToolset has no Python method
    for it (checked live).
"""

import os
import re

import unreal
import vibeue

REPO = os.path.abspath(os.path.join(os.path.dirname(os.path.abspath(__file__)), "..", ".."))
SKILL = os.path.join(REPO, "Skills", "fab-content", "SKILL.md")
TOOL = "FabToolset.FabToolset.InstallFabListing"


def _check(results, name, expected, actual):
    ok = expected == actual
    (results["passed"] if ok else results["failed"]).append(name)
    results["details"][name] = {"expected": expected, "actual": actual}
    return ok


async def _refusal(call_tool, **arguments):
    """The error text InstallFabListing gives for these arguments, or "" when it does not refuse."""
    try:
        if call_tool is not None:
            await call_tool(TOOL, **arguments)
        else:
            vibeue.exec_tool("FabToolset.FabToolset", "InstallFabListing", arguments)
    except Exception as exc:                           # noqa: BLE001 - the refusal is the result under test
        return str(exc)
    return ""


def formats_in_refusal(text):
    """["unreal-engine", "glb", ...] from "assetFormat must be a, b or c, copied ..."; [] when absent."""
    match = re.search(r"assetFormat must be (.+?), copied", text)
    return re.split(r", | or ", match.group(1)) if match else []


def doc_fact(text, title):
    """The text of the skill's bullet that starts with **<title>, continuation lines included ("" when absent)."""
    lines = text.splitlines()
    for i, line in enumerate(lines):
        if line.startswith("- **" + title):
            out = [line]
            for more in lines[i + 1:]:
                if not more.startswith("  "):
                    break
                out.append(more)
            return " ".join(l.strip() for l in out)
    return ""


def doc_installable_formats(text):
    """The backticked formats of the skill's "Installable formats" fact, up to its first ";"."""
    return re.findall(r"`([a-z-]+)`", doc_fact(text, "Installable formats").split(";")[0])


async def run(call_tool=None):
    results = {"passed": [], "failed": [], "not_run": [], "details": {}}
    route = "call_tool" if call_tool is not None else "vibeue.exec_tool"
    results["details"]["route"] = route
    content_fab = os.path.join(unreal.Paths.convert_relative_path_to_full(unreal.Paths.project_content_dir()), "Fab")
    fab_before = os.path.isdir(content_fab)

    texture_set = await _refusal(call_tool, listingId="probe0000", assetFormat="texture-set")
    engine_formats = formats_in_refusal(texture_set)
    _check(results, "engine: texture-set is refused, naming the installable formats", True, len(engine_formats) > 0)
    results["details"]["engine: texture-set is refused, naming the installable formats"]["error"] = texture_set
    upper = await _refusal(call_tool, listingId="probe0000", assetFormat="GLTF")
    _check(results, "engine: an upper-case format is refused the same way", engine_formats, formats_in_refusal(upper))
    _check(results, "engine: the refusals wrote nothing under Content/Fab", fab_before, os.path.isdir(content_fab))
    _check(results, "engine: unreal.FabToolset has no Python method for InstallFabListing", False,
           hasattr(unreal.FabToolset, "install_fab_listing"))

    with open(SKILL, encoding="utf-8") as handle:
        doc = handle.read()
    _check(results, "doc: the skill lists exactly the formats the engine installs", engine_formats,
           doc_installable_formats(doc))
    _check(results, "doc: the skill names texture-set as not installable", True,
           "`texture-set`" in doc_fact(doc, "Installable formats"))
    _check(results, "doc: InstallFabListing is called through call_tool", True,
           'call_tool("FabToolset.FabToolset.InstallFabListing"' in doc and "install_fab_listing(" not in doc)
    return results
