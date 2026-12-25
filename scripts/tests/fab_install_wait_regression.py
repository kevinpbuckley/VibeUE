"""Regression checks for vibeue.fab_install_baseline() / vibeue.wait_for_fab_install().

FabToolset.InstallFabListing only hands the download to the editor ("handed-to-editor"). The Fab plugin's end of
an install is one log record (UE 5.9 FabActiveWorkflowRegistry.cpp HandleWorkflowFinished):
    LogFab: Display: Fab workflow completed for asset <listing id>      (or "cancelled")
and for a Megascans / glTF / FBX import that record comes while the imported packages are still unsaved in memory
(QuixelImportWorkflow.cpp / GenericImportWorkflow.cpp: CompleteWorkflow() right after the import callback), so they
vanish when the editor closes unless something saves them. An asset pack is unpacked straight to disk.

A real Fab install needs a signed-in account and the network, so these checks write the Fab record themselves.

1. Offline (no editor, < 10 s):

       python scripts/tests/fab_install_wait_regression.py

   Loads Content/Python/vibeue.py against a stand-in `unreal` module whose log is a file in a temporary folder
   (unreal.log appends a stamped record, as the engine's file writer does) and whose dirty-package list and save are
   fakes. Covers: the exact listing id only (other ids, an id that is a prefix of another, a record before the
   baseline, a record copied into another category or into a continuation line are ignored), "cancelled", the
   timeout, two installs waited on at once, a record written in two pieces (and a split UTF-8 character), the log
   chosen by the baseline's marker when two editors share a log folder (<Project>_2.log) or -abslog points elsewhere,
   new-only dirty packages, a save of only the new packages inside the roots, no save after "cancelled", argument
   checks that refuse before anything is read (save must be a real bool), "no_log" when no log holds the baseline's
   marker, an end record with no registration record of that id after the marker, a log replaced / overwritten /
   truncated after the marker ("log_replaced"), saved_packages listing only what is on disk and clean (deletions
   apart), a deadline that caps the sleep and refuses an end record read after it, a marker and a record past the
   first read chunk, a package that a later save of the same pass dirties again (saved again, up to the pass bound;
   never a package dirty before the install; no further pass after a save error), and the docs naming the fields a
   caller must check. Prints one line per check, exits 1 on any failure.

2. Live, in a DISPOSABLE editor (scripts/run_isolated_editor.py), then a fresh --commandlet process:

       import sys
       sys.path.insert(0, r"<VibeUE>/scripts/tests")
       import fab_install_wait_regression as t
       res = await t.run()                  # {"passed", "failed", "details", "base", "not_run"}
       # NEW --commandlet process: t.verify(res["base"]) ; then t.cleanup(res["base"])

   run() writes only under /Game/Fab/VibeUETests_<tag> and /Game/VibeUETests/FabOut_<tag>. It writes the Fab records
   with unreal.log (category LogPython), so for those waits it stands vibeue._FAB_LOG_PREFIX in for "LogPython: "
   and puts it back in `finally`; one wait with the real prefix proves that such a LogPython copy is NOT taken as
   Fab's record.
"""

import asyncio
import importlib.util
import os
import re
import shutil
import sys
import tempfile
import time
import types

HERE = os.path.dirname(os.path.abspath(__file__))
VIBEUE_PY = os.path.normpath(os.path.join(HERE, "..", "..", "Content", "Python", "vibeue.py"))

FAB = "LogFab: Display: "


# --- offline -------------------------------------------------------------------------------------------------------

_RESULTS = {"passed": [], "failed": []}


def _check(name, expected, actual):
    ok = expected == actual
    _RESULTS["passed" if ok else "failed"].append(name)
    print("{}  {}{}".format("PASS" if ok else "FAIL", name,
                            "" if ok else "\n      expected {!r}\n      actual   {!r}".format(expected, actual)))
    return ok


def _stamp():
    return "[2026.12.20-10.00.00:000][  7]"


class _Unreal(types.ModuleType):
    """Stand-in `unreal`: a log file the editor writes to, a dirty-package list, package files on disk."""

    def __init__(self, root):
        super().__init__("unreal")
        self.root = root
        self.log_dir = os.path.join(root, "Saved", "Logs")
        os.makedirs(self.log_dir)
        self.content = os.path.join(root, "Content")
        self.engine_log = os.path.join(self.log_dir, "Host.log")
        self.command_line = "Host.uproject -unattended"
        self.dirty = set()
        self.reads = 0
        self.warnings = []
        stand_in = self

        class Paths(object):
            @staticmethod
            def project_log_dir():
                stand_in.reads += 1
                return stand_in.log_dir + "/"

            @staticmethod
            def convert_relative_path_to_full(path):
                return os.path.abspath(path)

        class SystemLibrary(object):
            @staticmethod
            def get_command_line():
                stand_in.reads += 1
                return stand_in.command_line

        class PythonTools(object):
            @staticmethod
            def get_dirty_packages(_include_maps=True):
                stand_in.reads += 1
                return sorted(stand_in.dirty)

            @staticmethod
            def is_play_session_running():
                return False

            @staticmethod
            def get_package_save_info(name):
                return types.SimpleNamespace(package_name=name, filename=stand_in.file_of(name), owner_package="",
                                             loaded=True)

        class EditorLoadingAndSavingUtils(object):
            @staticmethod
            def is_package_dirty(package):
                return package.name in stand_in.dirty

        self.Paths = Paths
        self.SystemLibrary = SystemLibrary
        self.PythonTools = PythonTools
        self.EditorLoadingAndSavingUtils = EditorLoadingAndSavingUtils

    def file_of(self, name):
        return os.path.join(self.content, name[len("/Game/"):].replace("/", os.sep)) + ".uasset"

    def write_file(self, name):
        path = self.file_of(name)
        os.makedirs(os.path.dirname(path), exist_ok=True)
        with open(path, "wb") as handle:
            handle.write(b"pkg")

    def find_package(self, name):
        return types.SimpleNamespace(name=name, get_name=lambda: name)

    def append(self, text, path=None):
        with open(path or self.engine_log, "ab") as handle:
            handle.write(text if isinstance(text, bytes) else text.encode("utf-8"))

    def record(self, body, path=None):
        self.append("{}{}\n".format(_stamp(), body), path)

    def log(self, text):
        self.record("LogPython: {}".format(text))

    def log_warning(self, text):
        self.warnings.append(str(text))

    def __getattr__(self, name):
        if name.startswith("_"):
            raise AttributeError(name)
        cls = type(name, (object,), {})
        setattr(self, name, cls)
        return cls


def _load(root):
    stand_in = _Unreal(root)
    real = sys.modules.get("unreal")
    sys.modules["unreal"] = stand_in
    try:
        spec = importlib.util.spec_from_file_location("vibeue_fab_wait_under_test", VIBEUE_PY)
        module = importlib.util.module_from_spec(spec)
        spec.loader.exec_module(module)
    finally:
        if real is None:
            del sys.modules["unreal"]
        else:
            sys.modules["unreal"] = real
    stand_in.append(b"\xef\xbb\xbf" + "{}LogInit: Display: started\n".format(_stamp()).encode())
    return module, stand_in


class _FakeSave(object):
    """Stands in for vibeue.safe_save_packages: records each call, writes the files, cleans the packages."""

    def __init__(self, stand_in):
        self.stand_in = stand_in
        self.calls = []

    def __call__(self, packages, *, roots, before):
        self.calls.append({"packages": list(packages), "roots": list(roots), "before": sorted(before)})
        for name in packages:
            self.stand_in.write_file(name)
            self.stand_in.dirty.discard(name)
        return {"ok": True, "saved": list(packages), "deleted": [], "unchanged": [], "failed": [], "errors": {},
                "not_attempted": [], "refused": {}, "also_saved": []}


async def _later(delay, *steps):
    await asyncio.sleep(delay)
    for step in steps:
        step()
        await asyncio.sleep(0.03)


def _reg(u, listing_id, n=1, path=None):
    """The Fab registration record of one install (FabActiveWorkflowRegistry.cpp TryAddWorkflow)."""
    return lambda: u.record(FAB + "Fab workflow registered for asset {} ({} in flight)".format(listing_id, n), path)


async def _wait(v, listing_id, baseline, **kw):
    kw.setdefault("timeout_s", 2.0)
    kw.setdefault("poll_s", 0.01)
    return await v.wait_for_fab_install(listing_id, baseline, **kw)


async def _case_exact_id(v, u):
    base = v.fab_install_baseline()
    later = asyncio.ensure_future(_later(
        0.05,
        lambda: u.record(FAB + "Fab workflow registered for asset L-1 (1 in flight)"),
        lambda: u.record(FAB + "Fab workflow completed for asset L-10"),        # an id L-1 is a prefix of
        lambda: u.record(FAB + "Fab workflow completed for asset XL-1"),
        lambda: u.record(FAB + "Fab workflow completed for asset L-1 again"),
        lambda: u.record(FAB + "Fab workflow completed for asset L-1"),
        lambda: u.record(FAB + "Fab workflow cancelled for asset L-1")))
    out = await _wait(v, "L-1", base)
    await later
    _check("exact id: completed", "completed", out["status"])
    _check("exact id: log is the engine's log", os.path.normcase(u.engine_log), os.path.normcase(out["log_path"]))


async def _case_other_ids_only(v, u):
    u.record(FAB + "Fab workflow completed for asset L-2")    # an earlier install, before the baseline
    base = v.fab_install_baseline()
    later = asyncio.ensure_future(_later(
        0.05,
        _reg(u, "L-2"),
        lambda: u.record(FAB + "Fab workflow completed for asset L-20"),
        lambda: u.record(FAB + "Fab workflow completed for asset l-2"),          # ids are compared exactly
        lambda: u.record("LogPython: " + FAB + "Fab workflow completed for asset L-2"),
        lambda: u.record("LogPython: Display: Fab workflow completed for asset L-2"),
        lambda: u.append(FAB + "Fab workflow completed for asset L-2\n"),     # continuation line, no stamp
        lambda: u.record("LogFab: Warning: Fab workflow completed for asset L-2")))
    started = time.monotonic()
    out = await _wait(v, "L-2", base, timeout_s=1.0)
    await later
    _check("other ids, earlier record, copies: timeout", "timeout", out["status"])
    _check("timeout: waited the whole timeout", True, time.monotonic() - started >= 1.0)


async def _case_cancelled(v, u):
    base = v.fab_install_baseline()
    later = asyncio.ensure_future(_later(0.05, _reg(u, "L-3"),
                                        lambda: u.record(FAB + "Fab workflow cancelled for asset L-3")))
    out = await _wait(v, "L-3", base)
    await later
    _check("cancelled", "cancelled", out["status"])


async def _case_concurrent(v, u):
    base = v.fab_install_baseline()
    later = asyncio.ensure_future(_later(
        0.05,
        lambda: u.record(FAB + "Fab workflow registered for asset A-4 (1 in flight)"),
        lambda: u.record(FAB + "Fab workflow registered for asset B-4 (2 in flight)"),
        lambda: u.record(FAB + "Fab workflow completed for asset B-4"),
        lambda: u.record(FAB + "Fab workflow cancelled for asset A-4")))
    a, b = await asyncio.gather(_wait(v, "A-4", base), _wait(v, "B-4", base))
    await later
    _check("concurrent: each install gets its own record", ["cancelled", "completed"], [a["status"], b["status"]])


async def _case_partial_line(v, u):
    base = v.fab_install_baseline()
    head = "{}LogPython: caf\u00e9 ".format(_stamp()).encode("utf-8")
    _reg(u, "L-5")()
    task = asyncio.ensure_future(_wait(v, "L-5", base, timeout_s=3.0))
    await asyncio.sleep(0.05)
    u.append(head[:-2])                                                 # splits the two bytes of the e-acute
    u.append(head[-2:] + "\n{}{}Fab workflow comp".format(_stamp(), FAB).encode())
    await asyncio.sleep(0.2)
    _check("partial record: not finished on half a line", False, task.done())
    u.append("leted for asset L-5\r\n")                                 # CRLF too
    out = await task
    _check("partial record: completed once the line ends", "completed", out["status"])


async def _case_second_editor_log(v, u):
    other = u.engine_log                                                # another editor of the same project
    u.engine_log = os.path.join(u.log_dir, "Host_2.log")                # this editor got <Project>_2.log
    u.record("LogInit: Display: started")
    base = v.fab_install_baseline()
    later = asyncio.ensure_future(_later(
        0.05,
        _reg(u, "L-6", path=other),
        lambda: u.record(FAB + "Fab workflow completed for asset L-6", path=other),
        lambda: u.record("LogPython: " + base["marker"], path=other)))
    out = await _wait(v, "L-6", base, timeout_s=1.0)
    await later
    _check("two editors: the other editor's record is not taken", "timeout", out["status"])
    _check("two editors: the log with the marker", os.path.normcase(u.engine_log),
           os.path.normcase(out["log_path"] or ""))
    base = v.fab_install_baseline()
    later = asyncio.ensure_future(_later(0.05, _reg(u, "L-6"),
                                        lambda: u.record(FAB + "Fab workflow completed for asset L-6")))
    out = await _wait(v, "L-6", base)
    await later
    _check("two editors: this editor's record", "completed", out["status"])


async def _case_abslog(v, u):
    u.engine_log = os.path.join(u.root, "run folder", "editor.log")
    os.makedirs(os.path.dirname(u.engine_log))
    u.command_line = 'Host.uproject -unattended -abslog="{}" -nosound'.format(u.engine_log)
    u.record("LogInit: Display: started")
    base = v.fab_install_baseline()
    later = asyncio.ensure_future(_later(0.05, _reg(u, "L-7"),
                                        lambda: u.record(FAB + "Fab workflow completed for asset L-7")))
    out = await _wait(v, "L-7", base)
    await later
    _check("-abslog: completed", "completed", out["status"])
    _check("-abslog: that file", os.path.normcase(u.engine_log), os.path.normcase(out["log_path"] or ""))


def _install(u, names, record):
    def step():
        u.record(FAB + "Fab workflow registered for asset {} (1 in flight)".format(record.rsplit(" ", 1)[1]))
        for name in names:
            u.dirty.add(name)
        u.record(record)
    return step


async def _case_dirty_and_save(v, u):
    pre = "/Game/Fab/Old/Pre"                       # someone's unsaved work under the roots, dirty before
    u.dirty.add(pre)
    new = ["/Game/Fab/Kit/SM_A", "/Game/Fab/Kit/T_B"]
    out_of_roots = "/Game/Maps/Edited"
    fake = _FakeSave(u)
    v.safe_save_packages = fake

    base = v.fab_install_baseline()
    later = asyncio.ensure_future(_later(0.05, _install(u, new + [out_of_roots],
                                                        FAB + "Fab workflow completed for asset L-8")))
    out = await _wait(v, "L-8", base)
    await later
    _check("save=False: completed", "completed", out["status"])
    _check("save=False: only the new dirty packages", sorted(new + [out_of_roots]), out["dirty_packages"])
    _check("save=False: nothing saved", ([], []), (out["saved_packages"], fake.calls))
    _check("save=False: none of them on disk", sorted(new + [out_of_roots]), out["missing_on_disk"])
    _check("save=False: all still unsaved", sorted(new + [out_of_roots]), out["unsaved"])

    # Fresh baseline (the new packages are now someone's unsaved work too), a second install, save=True.
    base = v.fab_install_baseline()
    second = ["/Game/Fab/Kit2/SM_C", "/Game/Fab/Kit2/M_D"]
    outside = "/Game/Other/Touched"
    later = asyncio.ensure_future(_later(0.05, _install(u, second + [outside],
                                                        FAB + "Fab workflow completed for asset L-9")))
    out = await _wait(v, "L-9", base, save=True)
    await later
    _check("save=True: one save of the new packages inside the roots only",
           [{"packages": sorted(second), "roots": ["/Game/Fab"], "before": sorted(base["dirty"])}], fake.calls)
    _check("save=True: saved", sorted(second), sorted(out["saved_packages"]))
    _check("save=True: outside the roots, not saved", [outside], out["outside_roots"])
    _check("save=True: on disk now except the one outside", [outside], out["missing_on_disk"])
    _check("save=True: only the one outside still unsaved", [outside], out["unsaved"])
    _check("save=True: earlier unsaved packages untouched", True,
           all(p in u.dirty for p in [pre, out_of_roots] + new))

    fake.calls[:] = []
    base = v.fab_install_baseline()
    later = asyncio.ensure_future(_later(0.05, _install(u, ["/Game/Fab/Kit3/SM_E"],
                                                        FAB + "Fab workflow cancelled for asset L-11")))
    out = await _wait(v, "L-11", base, save=True)
    await later
    _check("save=True after cancelled: no save", ("cancelled", []), (out["status"], fake.calls))
    _check("save=True after cancelled: partial import reported", ["/Game/Fab/Kit3/SM_E"], out["missing_on_disk"])


async def _case_no_log(v, u):
    base = v.fab_install_baseline()
    base["marker"] = "vibeue.fab_install_baseline 0000000000000000"     # a marker no log holds
    _reg(u, "L-14")()
    u.record(FAB + "Fab workflow completed for asset L-14")
    out = await _wait(v, "L-14", base, timeout_s=0.5)
    _check("marker in no log: no_log, no log selected", ("no_log", None), (out["status"], out["log_path"]))


async def _case_pack_on_disk(v, u):
    base = v.fab_install_baseline()

    def unpack():
        _reg(u, "L-12")()
        u.write_file("/Game/PackRoot/Meshes/SM_Pack")      # a pack lands on disk, nothing becomes dirty
        u.record(FAB + "Fab workflow completed for asset L-12")
    later = asyncio.ensure_future(_later(0.05, unpack))
    out = await _wait(v, "L-12", base, save=True)
    await later
    _check("pack: completed, nothing dirty, nothing missing", ("completed", [], [], []),
           (out["status"], out["dirty_packages"], out["missing_on_disk"], out["saved_packages"]))


async def _case_refusals(v, u):
    base = v.fab_install_baseline()
    cases = [("", {}), ("L 13", {}), ("L-13\n", {}), (None, {}), ("L-13", {"timeout_s": float("inf")}),
             ("L-13", {"timeout_s": -1}), ("L-13", {"poll_s": 0}), ("L-13", {"save": True, "roots": ["/Game"]}),
             ("L-13", {"save": True, "roots": "/Game/Fab"}), ("L-13", {"save": True, "roots": {"/Game/Fab": 1}}),
             ("L-13", {"save": True, "roots": []}), ("L-13", {"save": "False"}), ("L-13", {"save": 1}),
             ("L-13", {"save": None}), ("L-13", {"timeout_s": "1"}), ("L-13", {"poll_s": True}),
             ("L-13", {"roots": ["/Game"]}), ("L-13", {"roots": "/Game/Fab"}), ("L-13", {"roots": []})]   # save=False
    refused = []
    for listing_id, kw in cases:
        u.reads = 0
        started = time.monotonic()
        try:
            await v.wait_for_fab_install(listing_id, base, **dict({"timeout_s": 3.0}, **kw))
            refused.append("returned")
        except (TypeError, ValueError):
            refused.append((u.reads, time.monotonic() - started < 0.5))
    _check("bad arguments refused before any read", [(0, True)] * len(cases), refused)
    for bad in (None, {}, dict(base, extra=1), dict(base, dirty="nope")):
        try:
            await v.wait_for_fab_install("L-13", bad, timeout_s=1.0)
            refused = "returned"
        except (TypeError, ValueError) as exc:
            refused = "baseline" in str(exc)
        _check("bad baseline refused: {!r}".format(type(bad).__name__ if not bad else sorted(bad)), True, refused)


async def _case_save_flag(v, u):
    """MUST 1: save="False" (a truthy string) must not save; refused before any read."""
    fake = _FakeSave(u)
    v.safe_save_packages = fake
    base = v.fab_install_baseline()
    _install(u, ["/Game/Fab/Kit/SM_F"], FAB + "Fab workflow completed for asset L-16")()
    u.reads = 0
    try:
        out = await _wait(v, "L-16", base, save="False")
        refused = "returned " + str(out["status"])
    except TypeError as exc:
        refused = "save" in str(exc)
    _check("save='False': TypeError naming save, nothing read, nothing saved", (True, 0, []),
           (refused, u.reads, fake.calls))


async def _case_registration_required(v, u):
    """MUST 3: the end record counts only after this id's registration record, after the marker."""
    _reg(u, "L-15")()                                           # an earlier install of the id, still in flight
    base = v.fab_install_baseline()
    later = asyncio.ensure_future(_later(
        0.05,
        lambda: u.record(FAB + "Fab workflow completed for asset L-15"),      # that earlier install ends
        _reg(u, "L-150"),                                                     # another id L-15 is a prefix of
        lambda: u.record("LogPython: " + FAB + "Fab workflow registered for asset L-15 (1 in flight)"),
        lambda: u.append(FAB + "Fab workflow registered for asset L-15 (1 in flight)\n"),   # continuation line
        lambda: u.record(FAB + "Fab workflow registered for asset L-15"),     # not the engine's form
        lambda: u.record(FAB + "Note: Fab workflow registered for asset L-15 (1 in flight)"),   # not the whole record
        lambda: u.record(FAB + "Fab workflow completed for asset L-15")))
    out = await _wait(v, "L-15", base, timeout_s=1.0)
    await later
    _check("no registration of this id after the marker: timeout", "timeout", out["status"])
    base = v.fab_install_baseline()
    later = asyncio.ensure_future(_later(0.05, _reg(u, "L-15", 2),
                                        lambda: u.record(FAB + "Fab workflow completed for asset L-15")))
    out = await _wait(v, "L-15", base)
    await later
    _check("registration then end record: completed", "completed", out["status"])


def _marker_span(u, base):
    data = open(u.engine_log, "rb").read()
    at = data.index(base["marker"].encode())
    return data, data.rindex(b"\n", 0, at) + 1, data.index(b"\n", at) + 1


def _replace(src, dst):
    for _ in range(100):
        try:
            os.replace(src, dst)
            return
        except PermissionError:     # the wait has the file open for a moment
            time.sleep(0.005)
    os.replace(src, dst)


async def _replaced_case(v, u, listing_id, damage):
    base = v.fab_install_baseline()
    task = asyncio.ensure_future(_wait(v, listing_id, base, timeout_s=1.5))
    await asyncio.sleep(0.05)
    for i in range(40):
        u.record("LogTemp: Display: filler {:04d} ..........................................".format(i))
    await asyncio.sleep(0.1)                                    # the wait has read past the filler
    damage(base)
    _reg(u, listing_id)()
    u.record(FAB + "Fab workflow completed for asset " + listing_id)
    out = await task
    return out


async def _case_log_replaced(v, u):
    """MUST 2: the log read is pinned to the file that held the marker."""
    def other_file(base):           # same bytes (marker included) in a new file moved over the log
        data, _, _ = _marker_span(u, base)
        tmp = u.engine_log + ".new"
        with open(tmp, "wb") as handle:
            handle.write(data)
        _replace(tmp, u.engine_log)

    def overwritten(base):          # same file, padding over the marker record, then more lines
        data, start, end = _marker_span(u, base)
        with open(u.engine_log, "r+b") as handle:
            handle.seek(start)
            handle.write(b"#" * (end - start - 1) + b"\n")

    def truncated(base):            # cut back to just after the marker: what follows lands before the read offset
        _, _, end = _marker_span(u, base)
        with open(u.engine_log, "r+b") as handle:
            handle.truncate(end)

    got = []
    for listing_id, damage in (("L-17", other_file), ("L-18", overwritten), ("L-19", truncated)):
        out = await _replaced_case(v, u, listing_id, damage)
        got.append((damage.__name__, out["status"], os.path.normcase(out["log_path"] or "")))
    want = os.path.normcase(u.engine_log)
    _check("log replaced / overwritten / truncated after the marker: log_replaced",
           [("other_file", "log_replaced", want), ("overwritten", "log_replaced", want),
            ("truncated", "log_replaced", want)], got)


class _PartialSave(object):
    """safe_save_packages stand-in whose result claims more than happened."""

    def __init__(self, stand_in, written, claimed, deleted, left_dirty):
        self.stand_in, self.written, self.claimed, self.deleted, self.left_dirty = (
            stand_in, written, claimed, deleted, left_dirty)
        self.calls = []

    def __call__(self, packages, *, roots, before):
        self.calls.append(list(packages))
        for name in self.written:
            self.stand_in.write_file(name)
        for name in list(packages):
            if name not in self.left_dirty:
                self.stand_in.dirty.discard(name)
        return {"ok": True, "saved": list(self.claimed), "deleted": list(self.deleted), "unchanged": [],
                "failed": [], "errors": {}, "not_attempted": [], "refused": {}, "also_saved": []}


async def _case_saved_verified(v, u):
    """MUST 4: saved_packages only lists packages on disk and clean; deletions are reported apart."""
    a, b, c, d, e, f = ("/Game/Fab/K/SM_" + x for x in "ABCDEF")
    # a: written and clean. b: claimed saved, never written, still dirty. c: an empty package "saved" by deleting
    # its file. d: written but still dirty. e: claimed saved and clean, but no file. f: claimed deleted, file there.
    v.safe_save_packages = _PartialSave(u, written=[a, d, f], claimed=[a, b, d, e], deleted=[c, f], left_dirty=[b, d])
    base = v.fab_install_baseline()
    later = asyncio.ensure_future(_later(0.05, _install(u, [a, b, c, d, e, f],
                                                        FAB + "Fab workflow completed for asset L-21")))
    out = await _wait(v, "L-21", base, save=True)
    await later
    _check("saved_packages: only on disk and clean; deleted apart; claimed-but-missing reported",
           {"saved": [a], "deleted": [c], "missing": [b, e], "unsaved": [b, d]},
           {"saved": out["saved_packages"], "deleted": out.get("deleted_packages"), "missing": out["missing_on_disk"],
            "unsaved": out["unsaved"]})


class _RedirtySave(_FakeSave):
    """safe_save_packages stand-in where saving a package dirties others again, as saving a Nanite static mesh sets
    the Nanite usage flag on its material instance (LogMaterial: "... needed to set usage flag Nanite")."""

    def __init__(self, stand_in, redirty, fail=False):
        super().__init__(stand_in)
        self.redirty, self.fail = redirty, fail

    def __call__(self, packages, *, roots, before):
        self.calls.append({"packages": list(packages), "roots": list(roots), "before": sorted(before)})
        for name in packages:                       # one at a time, each left clean, as safe_save_packages does
            self.stand_in.write_file(name)
            self.stand_in.dirty.discard(name)
            self.stand_in.dirty.update(self.redirty.get(name, ()))
        result = {"ok": True, "saved": list(packages), "deleted": [], "unchanged": [], "failed": [], "errors": {},
                  "not_attempted": [], "refused": {}, "also_saved": []}
        if self.fail:
            raise self.fail(list(packages), result)
        return result


async def _case_resave_redirtied(v, u):
    """A save of the pass dirties a package the pass already saved: that package is saved again; a package dirty
    before the install is still never saved, even when a save dirties it again."""
    pre = "/Game/Fab/Old/Pre"
    u.dirty.add(pre)
    mi, sm, tex = "/Game/Fab/Rock/MI_Rock", "/Game/Fab/Rock/SM_Rock", "/Game/Fab/Rock/T_Rock_D"
    outside = "/Game/Other/Touched"
    fake = _RedirtySave(u, {sm: [mi, pre, outside]})          # saved in this order: mi, sm (dirties mi again), tex
    v.safe_save_packages = fake
    base = v.fab_install_baseline()
    later = asyncio.ensure_future(_later(0.05, _install(u, [mi, sm, tex, outside],
                                                        FAB + "Fab workflow completed for asset L-25")))
    out = await _wait(v, "L-25", base, save=True)
    await later
    _check("re-dirtied: saved again, nothing in the install's set left unsaved",
           {"saved": [mi, sm, tex], "unsaved": [outside], "missing": [outside], "outside": [outside]},
           {"saved": out["saved_packages"], "unsaved": out["unsaved"], "missing": out["missing_on_disk"],
            "outside": out["outside_roots"]})
    _check("re-dirtied: a second pass of only the re-dirtied package, same roots and before",
           [{"packages": [mi, sm, tex], "roots": ["/Game/Fab"], "before": sorted(base["dirty"])},
            {"packages": [mi], "roots": ["/Game/Fab"], "before": sorted(base["dirty"])}], fake.calls)
    _check("re-dirtied: save_passes", 2, out.get("save_passes"))
    _check("re-dirtied: the package dirty before the install never saved", (True, False, False),
           (pre in u.dirty, any(pre in c["packages"] for c in fake.calls), os.path.exists(u.file_of(pre))))


async def _case_resave_bound(v, u):
    """Two packages whose saves keep dirtying each other: the passes stop at the bound and the one left dirty is
    reported; after a save error there is no further pass."""
    mi, sm = "/Game/Fab/Loop/MI_Loop", "/Game/Fab/Loop/SM_Loop"
    fake = _RedirtySave(u, {sm: [mi], mi: [sm]})
    v.safe_save_packages = fake
    base = v.fab_install_baseline()
    later = asyncio.ensure_future(_later(0.05, _install(u, [mi, sm], FAB + "Fab workflow completed for asset L-26")))
    out = await _wait(v, "L-26", base, save=True)
    await later
    _check("dirtied again every pass: 3 passes, then reported unsaved",
           {"calls": [[mi, sm], [mi], [sm]], "passes": 3, "saved": [sm], "unsaved": [mi], "error": ""},
           {"calls": [c["packages"] for c in fake.calls], "passes": out.get("save_passes"),
            "saved": out["saved_packages"], "unsaved": out["unsaved"], "error": out["save_error"]})

    mi2, sm2 = "/Game/Fab/Fail/MI_Fail", "/Game/Fab/Fail/SM_Fail"
    fake = _RedirtySave(u, {sm2: [mi2]}, fail=lambda msg, res: v.PackageSaveFailed("stand-in failure", res))
    v.safe_save_packages = fake
    base = v.fab_install_baseline()
    later = asyncio.ensure_future(_later(0.05, _install(u, [mi2, sm2], FAB + "Fab workflow completed for asset L-27")))
    out = await _wait(v, "L-27", base, save=True)
    await later
    _check("save error: no further pass, the re-dirtied package reported unsaved",
           {"calls": 1, "error": "stand-in failure", "unsaved": [mi2], "saved": [sm2]},
           {"calls": len(fake.calls), "error": out["save_error"], "unsaved": out["unsaved"],
            "saved": out["saved_packages"]})


async def _case_deadline(v, u):
    """MUST 6: the sleep is capped to the time left, and an end record read after the deadline is not taken."""
    base = v.fab_install_baseline()
    started = time.monotonic()
    out = await _wait(v, "L-22", base, timeout_s=0.3, poll_s=5.0)
    _check("poll_s longer than timeout_s: returns at the deadline", ("timeout", True),
           (out["status"], time.monotonic() - started < 1.5))

    fake = _FakeSave(u)
    v.safe_save_packages = fake
    shift = [0.0]
    v.time = types.SimpleNamespace(monotonic=lambda: time.monotonic() + shift[0])

    def late():                    # the records land, and the clock jumps past the deadline before they are read
        _install(u, ["/Game/Fab/Kit/SM_G"], FAB + "Fab workflow completed for asset L-23")()
        shift[0] = 60.0
    base = v.fab_install_baseline()
    later = asyncio.ensure_future(_later(0.05, late))
    out = await _wait(v, "L-23", base, timeout_s=2.0, save=True)
    await later
    _check("end record read after the deadline: timeout, no save", ("timeout", []), (out["status"], fake.calls))


async def _case_read_cursor(v, u):
    """SHOULD: reads are bounded per poll and the cursors advance, so a marker past the first chunk is found."""
    v._FAB_READ_CAP = 256
    log = u.log

    def busy_log(text):            # other lines land between the size snapshot and the marker
        for i in range(30):
            u.record("LogTemp: Display: busy {:04d} ..........................................".format(i))
        log(text)
    u.log = busy_log
    base = v.fab_install_baseline()
    u.log = log
    later = asyncio.ensure_future(_later(
        0.05, *([lambda: u.record("LogTemp: Display: more ................................................")] * 20
                + [_reg(u, "L-24"), lambda: u.record(FAB + "Fab workflow completed for asset L-24")])))
    out = await _wait(v, "L-24", base, timeout_s=3.0)
    await later
    _check("marker and record past the first read chunk: completed", "completed", out["status"])


async def _case_docs(v, u):
    """MUST 5: the docs make callers check every field that can say "not durable" and state the limits."""
    skill = open(os.path.join(HERE, "..", "..", "Skills", "fab-content", "SKILL.md"), encoding="utf-8").read()
    doc = getattr(v.wait_for_fab_install, "__doc__", "") or ""
    need = ["save_error", "outside_roots", "missing_on_disk", "unsaved", "no_log", "log_replaced", "autosave",
            "real Fab install", "save_passes"]
    _check("docs: skill and docstring name the fields to check and the limits", ([], []),
           ([w for w in need if w not in skill], [w for w in need if w not in doc]))


CASES = (_case_exact_id, _case_other_ids_only, _case_cancelled, _case_concurrent, _case_partial_line,
         _case_second_editor_log, _case_abslog, _case_dirty_and_save, _case_no_log, _case_pack_on_disk,
         _case_refusals, _case_save_flag, _case_registration_required, _case_log_replaced, _case_saved_verified,
         _case_resave_redirtied, _case_resave_bound, _case_deadline, _case_read_cursor, _case_docs)


def main():
    for case in CASES:
        root = tempfile.mkdtemp(prefix="vibeue-fab-wait-")
        try:
            v, u = _load(root)
            try:
                asyncio.run(asyncio.wait_for(case(v, u), 30))
            except Exception as exc:    # noqa: BLE001 - a missing helper (base) or a crash is a failed case
                _check("{} ran to its end".format(case.__name__), "no exception", repr(exc))
        finally:
            shutil.rmtree(root, ignore_errors=True)
    print("\n{} passed, {} failed".format(len(_RESULTS["passed"]), len(_RESULTS["failed"])))
    return 1 if _RESULTS["failed"] else 0


# --- live ----------------------------------------------------------------------------------------------------------

_BASE_RE = r"/Game/Fab/VibeUETests_[0-9]{13}_[0-9a-f]{8}"


def _live_check(results, name, expected, actual):
    ok = expected == actual
    (results["passed"] if ok else results["failed"]).append(name)
    results["details"][name] = {"expected": expected, "actual": actual}
    return ok


def _disk(package):
    import unreal
    content = unreal.Paths.convert_relative_path_to_full(unreal.Paths.project_content_dir())
    return os.path.join(content, package[len("/Game/"):].replace("/", os.sep)) + ".uasset"


def _new_asset(folder, name):
    import unreal
    tools = unreal.AssetToolsHelpers.get_asset_tools()
    asset = tools.create_asset(name, folder, unreal.PhysicalMaterial, unreal.PhysicalMaterialFactoryNew())
    return asset.get_outermost().get_name()


def _dirty(package):
    import unreal
    pkg = unreal.find_package(package)
    return pkg is not None and bool(unreal.EditorLoadingAndSavingUtils.is_package_dirty(pkg))


def _abslog():
    import unreal
    m = re.search(r'-abslog=(?:"([^"]+)"|(\S+))', unreal.SystemLibrary.get_command_line(), re.I)
    return os.path.normcase(os.path.abspath(m.group(1) or m.group(2))) if m else None


def _folders(base):
    tag = base.rsplit("_", 2)
    return base, "/Game/VibeUETests/FabOut_{}_{}".format(tag[-2], tag[-1])


async def run():
    import unreal
    import vibeue
    tag = "{}_{}".format(int(time.time() * 1000), os.urandom(4).hex())
    base = "/Game/Fab/VibeUETests_" + tag
    _, out_folder = _folders(base)
    results = {"passed": [], "failed": [], "details": {}, "base": base, "not_run": []}
    for folder in (base, out_folder):
        if os.path.exists(os.path.dirname(_disk(folder + "/x"))):
            raise RuntimeError("run folder already exists: " + folder)
    prefix = getattr(vibeue, "_FAB_LOG_PREFIX", None)
    try:
        # Someone's unsaved asset under the default roots, dirty before the install.
        pre = _new_asset(base + "/Pre", "PM_Pre")
        _live_check(results, "fixture: the earlier asset is dirty and not on disk", (True, False),
                    (_dirty(pre), os.path.exists(_disk(pre))))
        if not hasattr(vibeue, "wait_for_fab_install"):
            _live_check(results, "wait_for_fab_install exists", True, False)
            results["not_run"] += ["save=False: status", "save=False: new dirty only", "save=False: nothing on disk",
                                   "save=True: status", "save=True: saved new inside roots",
                                   "save=True: file on disk", "save=True: outside root not saved",
                                   "save=True: earlier asset untouched", "real prefix: LogPython copy ignored",
                                   "no registration: timeout",
                                   "log is the -abslog file"]
            return results
        vibeue._FAB_LOG_PREFIX = "LogPython: "     # unreal.log writes category LogPython

        # save=False: what an import leaves behind.
        b = vibeue.fab_install_baseline()
        first = _new_asset(base + "/Kit", "PM_Kit")
        unreal.log("Fab workflow registered for asset T19-a-{} (1 in flight)".format(tag))
        unreal.log("Fab workflow completed for asset T19-other-" + tag)
        unreal.log("Fab workflow completed for asset T19-a-" + tag)
        out = await vibeue.wait_for_fab_install("T19-a-" + tag, b, timeout_s=30.0)
        results["details"]["save=False result"] = out
        _live_check(results, "log is the -abslog file", _abslog(), os.path.normcase(out["log_path"] or ""))
        _live_check(results, "save=False: status", "completed", out["status"])
        _live_check(results, "save=False: new dirty only", [first], out["dirty_packages"])
        _live_check(results, "save=False: nothing on disk", ([], [first], [first], False),
                    (out["saved_packages"], out["missing_on_disk"], out["unsaved"], os.path.exists(_disk(first))))

        # save=True: a second install; the first one's package is now earlier unsaved work too.
        b = vibeue.fab_install_baseline()
        second = _new_asset(base + "/Kit2", "PM_Kit2")
        outside = _new_asset(out_folder, "PM_Out")
        unreal.log("Fab workflow registered for asset T19-b-{} (1 in flight)".format(tag))
        unreal.log("Fab workflow completed for asset T19-b-" + tag)
        out = await vibeue.wait_for_fab_install("T19-b-" + tag, b, timeout_s=30.0, save=True)
        results["details"]["save=True result"] = out
        _live_check(results, "save=True: status", "completed", out["status"])
        _live_check(results, "save=True: saved new inside roots", ([second], []),
                    (out["saved_packages"], out.get("deleted_packages")))
        _live_check(results, "save=True: file on disk", (True, False), (os.path.exists(_disk(second)), _dirty(second)))
        _live_check(results, "save=True: outside root not saved", ([outside], [outside], True, False),
                    (out["outside_roots"], out["missing_on_disk"], _dirty(outside), os.path.exists(_disk(outside))))
        _live_check(results, "save=True: earlier asset untouched", (True, True, False, False),
                    (_dirty(pre), _dirty(first), os.path.exists(_disk(pre)), os.path.exists(_disk(first))))

        # An end record with no registration record after the marker is an earlier install's.
        b = vibeue.fab_install_baseline()
        unreal.log("Fab workflow completed for asset T19-d-" + tag)
        out = await vibeue.wait_for_fab_install("T19-d-" + tag, b, timeout_s=3.0)
        _live_check(results, "no registration: timeout", "timeout", out["status"])

        # The real prefix: a LogPython copy of Fab's text is not Fab's record.
        vibeue._FAB_LOG_PREFIX = prefix
        b = vibeue.fab_install_baseline()
        unreal.log("LogFab: Display: Fab workflow registered for asset T19-c-{} (1 in flight)".format(tag))
        unreal.log("LogFab: Display: Fab workflow completed for asset T19-c-" + tag)
        unreal.log("Fab workflow completed for asset T19-c-" + tag)
        out = await vibeue.wait_for_fab_install("T19-c-" + tag, b, timeout_s=3.0)
        _live_check(results, "real prefix: LogPython copy ignored", ("timeout", True),
                    (out["status"], os.path.normcase(out["log_path"] or "") == _abslog()))
    except Exception as exc:    # noqa: BLE001 - recorded, so the report is still written
        _live_check(results, "run raised", "no exception", repr(exc))
    finally:
        if prefix is not None:
            vibeue._FAB_LOG_PREFIX = prefix
    results["expect_on_disk"] = [p for p in (locals().get("second"),) if p]
    results["expect_missing"] = [p for p in (locals().get("pre"), locals().get("first"), locals().get("outside")) if p]
    return results


def verify(base, expect_on_disk, expect_missing):
    """In a NEW --commandlet process: what was saved loads from disk; the unsaved ones are gone."""
    import unreal
    if not re.fullmatch(_BASE_RE, base):
        raise ValueError("verify refuses %r: not a run() folder" % base)
    results = {"passed": [], "failed": [], "details": {}}
    _live_check(results, "fresh process: saved asset loads", [True] * len(expect_on_disk),
                [unreal.EditorAssetLibrary.load_asset(p) is not None for p in expect_on_disk] or [False])
    _live_check(results, "fresh process: unsaved assets are gone", [False] * len(expect_missing),
                [unreal.EditorAssetLibrary.does_asset_exist(p) or os.path.exists(_disk(p)) for p in expect_missing]
                or [True])
    return results


def cleanup(base):
    """Delete the run's two folders (nothing wider); unloads what is loaded from them first."""
    import unreal
    if not re.fullmatch(_BASE_RE, base):
        raise ValueError("cleanup refuses %r: not a run() folder" % base)
    loaded = []
    for folder in _folders(base):
        path = os.path.dirname(_disk(folder + "/x"))
        for dirpath, _, files in os.walk(path):
            for f in files:
                stem = os.path.relpath(os.path.join(dirpath, os.path.splitext(f)[0]), os.path.dirname(_disk("/Game/x")))
                package = unreal.find_package("/Game/" + stem.replace(os.sep, "/"))
                if package is not None:
                    loaded.append(package)
    if loaded:
        unreal.EditorLoadingAndSavingUtils.unload_packages(loaded)
    for folder in _folders(base):
        shutil.rmtree(os.path.dirname(_disk(folder + "/x")), ignore_errors=True)
    for parent in ("/Game/Fab", "/Game/VibeUETests"):
        try:
            os.rmdir(os.path.dirname(_disk(parent + "/x")))
        except OSError:
            pass
    return not any(os.path.exists(os.path.dirname(_disk(f + "/x"))) for f in _folders(base))


if __name__ == "__main__":
    sys.exit(main())
