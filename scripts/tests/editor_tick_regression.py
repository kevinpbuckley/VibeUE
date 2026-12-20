"""Regression checks for the editor-tick guidance in Skills/vibeue/SKILL.md (await vs. engine ticks).
Needs a live UE 5.9 editor with VibeUE (a full editor; -nullrhi is enough). Not for a commandlet: it has no
editor tick.

    import sys
    sys.path.insert(0, r"<VibeUE>/scripts/tests")
    import editor_tick_regression as t
    await t.run()      # {"passed": [...], "failed": [...], "not_run": [...], "details": {...}}

Creates nothing. Checks:
  * engine: `await asyncio.sleep(0)` resumes more than once within one core-ticker tick (the engine polls the
    editor's asyncio loop for up to ~16 ms per tick), so it is not a frame step;
  * the skill's once-per-tick recipe (the python block that defines `next_tick`) runs as written and each
    `await next_tick()` resumes in a later core-ticker tick and a later frame;
  * no shipped doc text says the editor ticks between `asyncio.sleep(0)` steps.
"""

import asyncio
import os
import re

import unreal

REPO = os.path.abspath(os.path.join(os.path.dirname(os.path.abspath(__file__)), "..", ".."))
SKILL = os.path.join(REPO, "Skills", "vibeue", "SKILL.md")
CLAIM_FILES = ("Content/Python/vibeue.py", "Skills/vibeue/SKILL.md", "Skills/pie-testing/SKILL.md",
               "docs/api/vibeue-module.md")
# The wrong claim: the editor ticks (once) between two asyncio.sleep(0) steps of a loop.
CLAIM = re.compile(r"editor\s+ticks?\s+between\s+steps", re.I)


def _check(results, name, expected, actual):
    ok = expected == actual
    (results["passed"] if ok else results["failed"]).append(name)
    results["details"][name] = {"expected": expected, "actual": actual}
    return ok


def recipe_source(text):
    """The python fenced block of the skill that defines `next_tick`, or None."""
    for block in re.findall(r"```python\r?\n(.*?)```", text, re.S):
        if re.search(r"^\s*(async\s+)?def\s+next_tick\s*\(", block, re.M):
            return block
    return None


def claim_hits(root=REPO):
    hits = []
    for rel in CLAIM_FILES:
        with open(os.path.join(root, rel), encoding="utf-8") as handle:
            for number, line in enumerate(handle, 1):
                if CLAIM.search(line):
                    hits.append("{}:{}".format(rel, number))
    return hits


async def run():
    results = {"passed": [], "failed": [], "not_run": [], "details": {}}
    ticks = {"n": 0}

    def _count(_dt):
        ticks["n"] += 1
        return True

    handle = unreal.register_ticker_callback(_count)
    try:
        await asyncio.sleep(0.2)                       # let the counter start
        per_tick = {}
        for _ in range(500):
            await asyncio.sleep(0)
            per_tick[ticks["n"]] = per_tick.get(ticks["n"], 0) + 1
        _check(results, "engine: asyncio.sleep(0) resumes more than once in one core-ticker tick", True,
               max(per_tick.values()) > 1)
        results["details"]["engine: asyncio.sleep(0) resumes more than once in one core-ticker tick"].update(
            {"resumes": 500, "ticker_ticks_spanned": len(per_tick), "max_per_tick": max(per_tick.values())})

        with open(SKILL, encoding="utf-8") as handle_md:
            src = recipe_source(handle_md.read())
        name = "doc: Skills/vibeue/SKILL.md has a once-per-tick recipe (`def next_tick`)"
        if _check(results, name, True, src is not None):
            ns = {"unreal": unreal, "asyncio": asyncio}
            try:
                exec(compile(src, SKILL + ":next_tick", "exec"), ns)
                seen = []
                for _ in range(30):
                    await ns["next_tick"]()
                    seen.append((ticks["n"], unreal.SystemLibrary.get_frame_count()))
                tick_steps = sorted({b[0] - a[0] for a, b in zip(seen, seen[1:])})
                frame_steps = sorted({b[1] - a[1] for a, b in zip(seen, seen[1:])})
                _check(results, "api: each await next_tick() resumes in a later core-ticker tick", True,
                       min(tick_steps) >= 1)
                results["details"]["api: each await next_tick() resumes in a later core-ticker tick"]["steps"] = \
                    tick_steps
                _check(results, "api: each await next_tick() resumes in a later frame", True, min(frame_steps) >= 1)
                results["details"]["api: each await next_tick() resumes in a later frame"]["steps"] = frame_steps
            except Exception as exc:                   # noqa: BLE001 - a broken recipe is the failure
                _check(results, "api: each await next_tick() resumes in a later core-ticker tick", "ran",
                       "{}: {}".format(type(exc).__name__, exc))
                results["not_run"].append("api: each await next_tick() resumes in a later frame")
        else:
            results["not_run"] += ["api: each await next_tick() resumes in a later core-ticker tick",
                                   "api: each await next_tick() resumes in a later frame"]
    finally:
        unreal.unregister_ticker_callback(handle)

    _check(results, "doc: no text says the editor ticks between asyncio.sleep(0) steps", [], claim_hits())
    return results
