#!/usr/bin/env python3
"""Consistency check between the functional-area dispatcher table in
Skills/vibeue/SKILL.md and the actual skill packs on disk.

Fails (exit 1) on:
  * dead routes  — a slug in the table's "Load skill(s)" column with no
                   Skills/<slug>/SKILL.md behind it
  * orphan packs — a Skills/<slug>/SKILL.md no dispatcher row routes to
                   (the dispatcher itself, `vibeue`, is exempt)
  * missing descriptions — a SKILL.md without a non-empty frontmatter
                   `description:` (UE 5.9's native markdown skill discovery
                   reads it, and Epic's AgentSkillToolset.ListSkills HIDES
                   skills whose description is empty — an invisible skill)
  * `describe_toolset` — the singular tool name in a skill file or the README (the MCP
                   tools are describe_toolsets and describe_tools)
  * a stale API reference — docs/api behind Source/ or Content/Python/vibeue.py
                   (scripts/check_api_docs.py, run from here; #723)

Stdlib only. Run from anywhere:  python3 scripts/check_skills_consistency.py
"""
import re
import sys
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
import check_api_docs  # noqa: E402  (scripts/, the docs/api check of #723)

REPO = Path(__file__).resolve().parent.parent
SKILLS_DIR = REPO / "Skills"
DISPATCHER = SKILLS_DIR / "vibeue" / "SKILL.md"
DISPATCHER_SLUG = "vibeue"


def dispatcher_routed_slugs(text):
    """Backticked skill slugs from the Load column of dispatcher table rows.

    Rows start with '| **<Area>**'; the Load column is the last cell. Slugs are
    lowercase/digits/hyphens only, which excludes toolset names like
    `list_toolsets` (underscore) or `PhysicsToolsets` (capitals).
    """
    routed = set()
    for line in text.splitlines():
        if not line.startswith("| **"):
            continue
        cells = [c.strip() for c in line.split("|")]
        if len(cells) < 4:
            continue
        load_cell = cells[-2]
        routed.update(re.findall(r"`([a-z0-9]+(?:-[a-z0-9]+)*)`", load_cell))
    return routed


def frontmatter_description(text):
    if not text.startswith("---"):
        return None
    close = text.find("\n---", 3)
    if close == -1:
        return None
    for line in text[3:close].splitlines():
        stripped = line.strip()
        if stripped.startswith("description:"):
            return stripped[len("description:"):].strip().strip('"').strip("'")
    return None


def main():
    errors = []

    if not DISPATCHER.is_file():
        print(f"FATAL: dispatcher not found at {DISPATCHER}", file=sys.stderr)
        return 1

    routed = dispatcher_routed_slugs(DISPATCHER.read_text(encoding="utf-8"))
    packs = {p.name for p in SKILLS_DIR.iterdir() if (p / "SKILL.md").is_file()}

    dead = sorted(routed - packs)
    orphans = sorted(packs - routed - {DISPATCHER_SLUG})
    if dead:
        errors.append(f"dead routes (in dispatcher table, no pack on disk): {dead}")
    if orphans:
        errors.append(f"orphan packs (on disk, no dispatcher row routes to them): {orphans}")

    for slug in sorted(packs):
        desc = frontmatter_description((SKILLS_DIR / slug / "SKILL.md").read_text(encoding="utf-8"))
        if not desc:
            errors.append(
                f"{slug}/SKILL.md has no frontmatter description — the registered "
                "skill would be hidden from ListSkills")

    # The MCP tools are describe_toolsets and describe_tools. The singular name does not exist, and
    # an agent that copies it gets "tool not found".
    singular = re.compile(r"describe_toolset(?![s\w])")
    docs = [p for p in SKILLS_DIR.rglob("*") if p.suffix in (".md", ".txt")] + [REPO / "README.md"]
    for path in sorted(docs):
        if not path.is_file():
            continue
        for number, line in enumerate(path.read_text(encoding="utf-8").splitlines(), 1):
            if singular.search(line):
                errors.append(f"{path.relative_to(REPO).as_posix()}:{number} says "
                              "describe_toolset: the tools are describe_toolsets and describe_tools")

    # The static API reference (docs/api) must match the source it documents (#723).
    api_status = check_api_docs.main()

    if errors:
        print("skills-consistency: FAIL")
        for e in errors:
            print(f"  - {e}")
        return 1
    if api_status:
        return 1

    print(f"skills-consistency: OK — {len(routed)} routed slugs match "
          f"{len(packs) - 1} packs (+ dispatcher), all descriptions present")
    return 0


if __name__ == "__main__":
    sys.exit(main())
