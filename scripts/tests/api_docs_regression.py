"""Regression checks for the static API reference (#723): scripts/check_api_docs.py and scripts/generate_api_docs.py.

    python scripts/tests/api_docs_regression.py               # offline: no editor needed
    python scripts/tests/api_docs_regression.py --port 8000   # also: docs/api equals what that editor reflects

Offline, it copies the parts of the tree the check reads (Source/, docs/api, Content/Python/vibeue.py and the two
files that link the reference) into a temp folder and changes the COPY: the check must pass on the untouched copy and
fail, naming the culprit, after each of: a UFUNCTION added to a service header, a UFUNCTION renamed, a doc comment
edited, a public def added to vibeue.py, a service page deleted, the index skill's link removed. It also checks that
--module-only regeneration is deterministic (renders the same text twice).

With --port, it runs `generate_api_docs.py --check` against that editor, which must run a build of this tree: every
page on disk must equal what the editor's reflection renders to.

Prints one line per check and exits 1 on any failure.
"""

import argparse
import contextlib
import io
import os
import shutil
import subprocess
import sys
import tempfile
from pathlib import Path

HERE = Path(__file__).resolve().parent
SCRIPTS = HERE.parent
REPO = SCRIPTS.parent
sys.path.insert(0, str(SCRIPTS))
import check_api_docs  # noqa: E402

FAILURES = []


def report(name, ok, detail=""):
    print("{} {}{}".format("PASS" if ok else "FAIL", name, (": " + detail) if detail else ""))
    if not ok:
        FAILURES.append(name)


def copy_tree(dst):
    shutil.copytree(REPO / "Source", dst / "Source", ignore=shutil.ignore_patterns("*.cpp"))
    shutil.copytree(REPO / "docs" / "api", dst / "docs" / "api")
    for relative in ["Content/Python/vibeue.py"] + list(check_api_docs.LINKERS):
        (dst / relative).parent.mkdir(parents=True, exist_ok=True)
        shutil.copy2(REPO / relative, dst / relative)


def run_check(root):
    with contextlib.redirect_stdout(io.StringIO()):
        errors, _ = check_api_docs.check(root)
    return errors


def edit(path, old, new):
    text = path.read_text(encoding="utf-8")
    assert old in text, "probe anchor not found in {}: {!r}".format(path, old)
    path.write_text(text.replace(old, new, 1), encoding="utf-8")


def probe(name, mutate, expect):
    with tempfile.TemporaryDirectory(prefix="vibeue_api_docs_") as tmp:
        root = Path(tmp)
        copy_tree(root)
        mutate(root)
        errors = run_check(root)
        hit = [e for e in errors if expect in e]
        report(name, bool(hit), hit[0] if hit else "no error naming {!r}; errors: {}".format(expect, errors))


def offline():
    with tempfile.TemporaryDirectory(prefix="vibeue_api_docs_") as tmp:
        root = Path(tmp)
        copy_tree(root)
        errors = run_check(root)
        report("untouched copy passes", not errors, "; ".join(errors))

    header = "Source/VibeUE/Public/PythonAPI/UEngineSettingsService.h"
    declaration = "static bool SetPIESettings(const FString& NetMode, int32 NumClients, bool bRunUnderOneProcess);"
    probe("UFUNCTION added without regenerating fails",
          lambda r: edit(r / header, declaration, declaration + "\n\n\t/** Probe. */\n\tUFUNCTION(BlueprintCallable, "
                         "Category = \"VibeUE|EngineSettings\")\n\tstatic int32 ApiDocsProbe();"),
          "not documented: ApiDocsProbe")
    probe("UFUNCTION renamed fails",
          lambda r: edit(r / header, "static FPIESettingsInfo GetPIESettings();",
                         "static FPIESettingsInfo GetPIESettingsRenamed();"),
          "documented but gone from the source: GetPIESettings")
    probe("doc comment edited fails",
          lambda r: edit(r / header, "@param NumClients - Number of client windows, 1-10.",
                         "@param NumClients - Number of client windows, 1-12."),
          "EngineSettingsService.md is behind")
    with tempfile.TemporaryDirectory(prefix="vibeue_api_docs_") as tmp:
        root = Path(tmp)
        copy_tree(root)
        edit(root / header, declaration, declaration + "\n\n\tUFUNCTION()\n\tvoid NotPythonVisible();")
        errors = run_check(root)
        report("a UFUNCTION that is not BlueprintCallable is ignored", not errors, "; ".join(errors))
    probe("public def added to vibeue.py fails",
          lambda r: (r / "Content/Python/vibeue.py").open("a", encoding="utf-8").write(
              "\n\ndef api_docs_probe(x: int = 1) -> int:\n    \"\"\"Probe.\"\"\"\n    return x\n"),
          "not documented: api_docs_probe")
    probe("service page deleted fails",
          lambda r: (r / "docs/api/BlackboardService.md").unlink(),
          "no docs/api/BlackboardService.md")
    probe("index skill link removed fails",
          lambda r: (r / "Skills/vibeue/SKILL.md").write_text(
              (r / "Skills/vibeue/SKILL.md").read_text(encoding="utf-8").replace("docs/api/index.md", "docs/api"),
              encoding="utf-8"),
          "Skills/vibeue/SKILL.md no longer points")

    first = check_api_docs.render_module_page()
    report("vibeue-module.md renders deterministically", first == check_api_docs.render_module_page())
    report("set_pie_settings is findable in docs/api with no editor",
           "def set_pie_settings(" in (REPO / "docs/api/EngineSettingsService.md").read_text(encoding="utf-8"))


def live(port):
    command = [sys.executable, str(SCRIPTS / "generate_api_docs.py"), "--port", str(port), "--check"]
    result = subprocess.run(command, capture_output=True, text=True, timeout=900)
    report("docs/api equals the editor's reflection (port {})".format(port), result.returncode == 0,
           (result.stdout + result.stderr).strip().splitlines()[-1] if (result.stdout + result.stderr).strip() else "")


def main():
    parser = argparse.ArgumentParser(description=__doc__.split("\n\n")[0])
    parser.add_argument("--port", type=int, help="also compare docs/api against the editor on this MCP port")
    args = parser.parse_args()
    offline()
    if args.port:
        live(args.port)
    print("{} failure(s)".format(len(FAILURES)))
    return 1 if FAILURES else 0


if __name__ == "__main__":
    sys.exit(main())
