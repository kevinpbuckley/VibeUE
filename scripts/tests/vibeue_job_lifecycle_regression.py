"""Regression checks for the vibeue.start_job lifecycle around cancellation and replacement. No editor needed.

    python scripts/tests/vibeue_job_lifecycle_regression.py

Loads Content/Python/vibeue.py against a stand-in `unreal` module (only the few names the job code touches), with
the job files in a temporary folder, and drives real asyncio tasks on a private event loop. Every step is ordered
with asyncio.Event and counted loop turns, never with a timer. Prints one line per check and exits 1 on any failure.

Cases:
  1. cancel before the first tick: start_job and cancel_job in the same loop turn. The work body must never run,
     the inner coroutine must be closed (no "never awaited" warning), job_status and the JSON file must both say
     "cancelled", and the key must be free for a fresh job. (Before the fix the job read "running" for ever and the
     key raised JobRefused.)
  2. replace a running job: A awaits, B starts under the same key with replace=True and waits on an event. While B
     still waits, job_status and the JSON file must both describe B, running. (Before the fix A's cancellation
     wrote "A, cancelled" over B's file.) Then B is released and its result is read from disk.
  3. replace a job that has not had its first tick: both of the above in one loop turn.

Job files (one record per exact key):
  4. keys that used to share a file: "bake pass" and "bake_pass", then "Bake" and "bake". Each pair gets two
     files whose names differ even with case ignored, and after the registry is cleared (an editor restart) each
     key reads its own result. (Before, both of a pair wrote <sanitized key>.json and one read the other's result.)
  5. awkward keys: empty, 300 characters, a Windows device name, path separators, non-ASCII. Each writes a
     readable record directly in the Jobs folder, under a bounded file name that keeps a readable prefix, and
     reads back after a restart. The name is the same for the same key in a freshly loaded module.
  6. records written before this change (<sanitized key>.json): one for "bake_pass" is refused to the caller
     who asks for "bake pass" (status "unknown", saying whose record it is) and then still read, result intact,
     through "bake_pass"; one still "running" reads "lost"; a new-style record wins over an older one for the
     same key; a new-style file that names another key is not believed; a file that is not a JSON object is
     "unknown".
  7. the two guards from cases 1-3 on a key whose file name is digest-only different from another's: cancelling
     "bake pass" and replacing it leaves "bake_pass" and its file alone.
"""

import asyncio
import gc
import importlib.util
import inspect
import json
import os
import re
import shutil
import sys
import tempfile
import types
import warnings

HERE = os.path.dirname(os.path.abspath(__file__))
VIBEUE_PY = os.path.normpath(os.path.join(HERE, "..", "..", "Content", "Python", "vibeue.py"))

_RESULTS = {"passed": [], "failed": []}


def _check(name, expected, actual):
    ok = expected == actual
    _RESULTS["passed" if ok else "failed"].append(name)
    print("{}  {}{}".format("PASS" if ok else "FAIL", name,
                            "" if ok else "\n      expected {!r}\n      actual   {!r}".format(expected, actual)))
    return ok


class _Unreal(types.ModuleType):
    """Stand-in for the editor's `unreal` module: logging, the Saved folder, and empty classes for anything else."""

    def __init__(self, saved_dir):
        super().__init__("unreal")
        self.saved_dir = saved_dir
        self.warnings = []

        class Paths(object):
            @staticmethod
            def project_saved_dir():
                return saved_dir

            @staticmethod
            def convert_relative_path_to_full(path):
                return os.path.abspath(path)

        self.Paths = Paths

    def log(self, text):
        pass

    def log_warning(self, text):
        self.warnings.append(str(text))

    def __getattr__(self, name):
        if name.startswith("_"):
            raise AttributeError(name)
        cls = type(name, (object,), {})     # unreal.Object, unreal.Array, ...: only used in isinstance checks here
        setattr(self, name, cls)
        return cls


def _load_vibeue(saved_dir):
    """vibeue.py as a private module on a fresh stand-in `unreal` (so each case has an empty job registry)."""
    stand_in = _Unreal(saved_dir)
    real = sys.modules.get("unreal")
    sys.modules["unreal"] = stand_in
    try:
        spec = importlib.util.spec_from_file_location("vibeue_under_test", VIBEUE_PY)
        module = importlib.util.module_from_spec(spec)
        spec.loader.exec_module(module)
    finally:
        if real is None:
            del sys.modules["unreal"]
        else:
            sys.modules["unreal"] = real
    return module, stand_in


async def _turns(count=5):
    """Let the loop run `count` turns: enough for a cancellation and the callbacks it schedules."""
    for _ in range(count):
        await asyncio.sleep(0)


def _read(path):
    try:
        with open(path, "r", encoding="utf-8") as handle:
            return json.load(handle)
    except (OSError, ValueError) as exc:
        return {"status": "unreadable: {}".format(exc)}


def _refused(vibeue, work, key):
    try:
        vibeue.start_job(work, key)
    except vibeue.JobRefused:
        return True
    return False


async def _cancel_before_first_tick(vibeue):
    ran = []

    async def work():
        ran.append("ran")
        return "body result"

    coro = work()
    started = vibeue.start_job(coro, "sample")
    _check("1 start_job reports the new job running", "running", started["status"])
    _check("1 cancel_job in the same loop turn returns True", True, vibeue.cancel_job("sample"))
    _check("1 a second cancel_job before the loop runs still returns True", True, vibeue.cancel_job("sample"))
    await _turns()

    status = vibeue.job_status("sample")
    _check("1 the work body never ran", [], ran)
    _check("1 the inner coroutine was closed", inspect.CORO_CLOSED, inspect.getcoroutinestate(coro))
    _check("1 job_status says cancelled", "cancelled", status["status"])
    _check("1 job_status carries the cancelled error and a finish time", ("cancelled", True),
           (status["error"], bool(status["finished"])))
    _check("1 the JSON file says cancelled", "cancelled", _read(started["file"]).get("status"))
    _check("1 cancel_job on the cancelled job returns False", False, vibeue.cancel_job("sample"))

    async def fresh(job):
        return {"fresh": True}

    try:
        again = vibeue.start_job(fresh, "sample")
        _check("1 the key is free for a fresh job", "running", again["status"])
    except vibeue.JobRefused as exc:
        _check("1 the key is free for a fresh job", "running", "JobRefused: {}".format(exc)[:80])
        return
    done = await vibeue.wait_job("sample", 5, poll_s=0)
    _check("1 the fresh job finishes with its own result", ("done", {"fresh": True}), (done["status"], done["result"]))
    _check("1 the JSON file holds the fresh job's result", ("done", {"fresh": True}),
           (_read(again["file"]).get("status"), _read(again["file"]).get("result")))

    # The async-function form: start_job makes the coroutine itself, so nothing else can close it.
    ran_fn = []

    async def work_fn(job):
        ran_fn.append("ran")

    with warnings.catch_warnings(record=True) as caught:
        warnings.simplefilter("always")
        vibeue.start_job(work_fn, "sample-fn")
        vibeue.cancel_job("sample-fn")
        await _turns()
        gc.collect()
    never_awaited = [str(w.message) for w in caught if "never awaited" in str(w.message)]
    _check("1 async-function form: body never ran, no 'never awaited' warning, status cancelled",
           ([], [], "cancelled"), (ran_fn, never_awaited, vibeue.job_status("sample-fn")["status"]))


async def _replace_running(vibeue):
    a_waiting = asyncio.Event()
    b_waiting = asyncio.Event()
    release_b = asyncio.Event()

    async def work_a(job):
        a_waiting.set()
        await asyncio.Event().wait()        # until cancelled

    async def work_b(job):
        b_waiting.set()
        await release_b.wait()
        return {"who": "B"}

    vibeue.start_job(work_a, "sample", description="A")
    await a_waiting.wait()
    job_a = vibeue._job_registry()["jobs"]["sample"]
    _check("2 the same key is refused while A runs", True, _refused(vibeue, work_b, "sample"))

    started_b = vibeue.start_job(work_b, "sample", description="B", replace=True)
    await b_waiting.wait()
    await _turns()                          # A handles its cancellation while B still waits

    _check("2 the outgoing job A cleaned up as cancelled", ("cancelled", True), (job_a.status, job_a.done))
    memory = vibeue.job_status("sample")
    _check("2 job_status describes B, running", ("B", "running"), (memory["description"], memory["status"]))
    on_disk = _read(started_b["file"])
    _check("2 the JSON file describes B, running (while B still waits)", ("B", "running"),
           (on_disk.get("description"), on_disk.get("status")))

    release_b.set()
    done = await vibeue.wait_job("sample", 5, poll_s=0)
    _check("2 B finishes with its result", ("done", {"who": "B"}), (done["status"], done["result"]))
    on_disk = _read(started_b["file"])
    _check("2 the JSON file holds B's final result", ("B", "done", {"who": "B"}),
           (on_disk.get("description"), on_disk.get("status"), on_disk.get("result")))


async def _replace_before_first_tick(vibeue):
    ran = []
    release_b = asyncio.Event()

    async def work_a(job):
        ran.append("A")

    async def work_b(job):
        ran.append("B")
        await release_b.wait()
        return "B result"

    vibeue.start_job(work_a, "sample", description="A")
    job_a = vibeue._job_registry()["jobs"]["sample"]
    started_b = vibeue.start_job(work_b, "sample", description="B", replace=True)     # same loop turn
    await _turns()

    _check("3 A never ran and reads cancelled; B runs", (["B"], "cancelled"), (ran, job_a.status))
    on_disk = _read(started_b["file"])
    memory = vibeue.job_status("sample")
    _check("3 job_status and the JSON file both describe B, running", [("B", "running"), ("B", "running")],
           [(memory["description"], memory["status"]), (on_disk.get("description"), on_disk.get("status"))])
    release_b.set()
    done = await vibeue.wait_job("sample", 5, poll_s=0)
    _check("3 B finishes; the JSON file holds its result", ("done", "B result", "B result"),
           (done["status"], done["result"], _read(started_b["file"]).get("result")))


def _restart(vibeue):
    """What an editor restart leaves: the files, and an empty registry."""
    vibeue._job_registry()["jobs"].clear()


def _same_file(a, b):
    return os.path.normcase(os.path.abspath(a)).casefold() == os.path.normcase(os.path.abspath(b)).casefold()


async def _run_to_end(vibeue, key, result):
    async def work():
        return result

    started = vibeue.start_job(work(), key)
    done = await vibeue.wait_job(key, 5, poll_s=0)
    return started, done


async def _keys_that_shared_a_file(vibeue):
    for a, b in (("bake pass", "bake_pass"), ("Bake", "bake")):
        started_a, done_a = await _run_to_end(vibeue, a, {"who": a})
        started_b, done_b = await _run_to_end(vibeue, b, {"who": b})
        label = "4 {!r} and {!r}".format(a, b)
        _check(label + ": two files, case ignored", False, _same_file(started_a["file"], started_b["file"]))
        _check(label + ": both finished with their own result", [{"who": a}, {"who": b}],
               [done_a["result"], done_b["result"]])
        _check(label + ": each file holds its own key", [a, b],
               [_read(started_a["file"]).get("key"), _read(started_b["file"]).get("key")])
        _restart(vibeue)
        after_a, after_b = vibeue.job_status(a), vibeue.job_status(b)
        _check(label + ": after a restart each key reads its own record",
               [(a, "done", {"who": a}), (b, "done", {"who": b})],
               [(after_a.get("key"), after_a["status"], after_a.get("result")),
                (after_b.get("key"), after_b["status"], after_b.get("result"))])
        _check(label + ": and names its own file", [True, True],
               [_same_file(after_a["file"], started_a["file"]), _same_file(after_b["file"], started_b["file"])])
    files = sorted(os.listdir(vibeue._jobs_dir()))
    _check("4 four records, no temporary file left", (4, []), (len(files), [f for f in files if f.endswith(".tmp")]))


async def _awkward_keys(vibeue):
    jobs_dir = vibeue._jobs_dir()
    keys = [("empty", ""), ("300 characters", "x" * 300), ("a device name", "CON"),
            ("path separators", "..\\up/and:out"), ("non-ASCII", "b\u00e2timent \u2192 3")]
    files = {}
    for label, key in keys:
        started, done = await _run_to_end(vibeue, key, {"key": key})
        path = started["file"]
        name = os.path.basename(path)
        files[key] = path
        _check("5 {} key: finished".format(label), "done", done["status"])
        _check("5 {} key: the record is a file directly in the Jobs folder".format(label), (True, True),
               (os.path.isfile(path), _same_file(os.path.dirname(path), jobs_dir)))
        _check("5 {} key: bounded name, readable prefix, 16 hex digits".format(label), True,
               bool(re.fullmatch(r"[^\\/:*?\"<>|\s]{1,40}-[0-9a-f]{16}\.json", name)))
        _check("5 {} key: the file holds the exact key".format(label), key, _read(path).get("key"))
    _check("5 a readable key keeps its text in the name", True,
           os.path.basename(files["CON"]).startswith("CON-"))
    _check("5 five keys, five files", 5, len({os.path.basename(p).casefold() for p in files.values()}))
    _restart(vibeue)
    for label, key in keys:
        after = vibeue.job_status(key)
        _check("5 {} key: read back after a restart".format(label), ("done", {"key": key}),
               (after["status"], after.get("result")))
    again, _ = _load_vibeue(os.path.dirname(os.path.dirname(jobs_dir)))
    _check("5 the same key gives the same file in a freshly loaded module", [files[k] for _, k in keys],
           [again._job_file(k) for _, k in keys])


def _seed(path, **record):
    os.makedirs(os.path.dirname(path), exist_ok=True)
    with open(path, "w", encoding="utf-8") as handle:
        json.dump(record, handle)


async def _legacy_records(vibeue):
    jobs_dir = vibeue._jobs_dir()
    legacy = os.path.join(jobs_dir, "bake_pass.json")       # what both "bake pass" and "bake_pass" used to write
    _seed(legacy, key="bake_pass", status="done", result={"who": "bake_pass"}, log=["a", "b", "c"], pid=4321)

    wrong = vibeue.job_status("bake pass")
    _check("6 a legacy record of another key: unknown to the key that shared its name", ("bake pass", "unknown"),
           (wrong.get("key"), wrong["status"]))
    _check("6 ... with no result, and an error that says whose record it is", (None, True),
           (wrong.get("result"), "'bake_pass'" in wrong.get("error", "") and "bake_pass.json" in wrong["error"]))
    right = vibeue.job_status("bake_pass", log_lines=2)
    _check("6 the same legacy record through its own key: its result is still there",
           ("bake_pass", "done", {"who": "bake_pass"}, ["b", "c"]),
           (right.get("key"), right["status"], right.get("result"), right.get("log")))
    _check("6 reading did not change the legacy file", {"who": "bake_pass"}, _read(legacy).get("result"))

    _seed(os.path.join(jobs_dir, "import.json"), key="import", status="running", pid=4321, log=[])
    lost = vibeue.job_status("import")
    _check("6 a legacy record still running: lost, naming the pid", ("lost", True),
           (lost["status"], "4321" in lost.get("error", "")))

    started, _ = await _run_to_end(vibeue, "bake_pass", {"who": "new run"})
    _check("6 a new run writes its own file, not the legacy one", (False, {"who": "bake_pass"}),
           (_same_file(started["file"], legacy), _read(legacy).get("result")))
    _restart(vibeue)
    _check("6 after a restart the new record wins over the legacy one", {"who": "new run"},
           vibeue.job_status("bake_pass").get("result"))

    _seed(vibeue._job_file("mine"), key="someone else", status="done", result=1)
    _check("6 a current-style file that names another key is not believed", "unknown",
           vibeue.job_status("mine")["status"])
    with open(vibeue._job_file("list"), "w", encoding="utf-8") as handle:
        handle.write("[1, 2, 3]")
    _check("6 a file that is not a JSON object: unknown", "unknown", vibeue.job_status("list")["status"])
    _check("6 a key with no file at all: unknown", "unknown", vibeue.job_status("never started")["status"])


async def _guards_across_similar_keys(vibeue):
    release = asyncio.Event()

    async def waits(job):
        await release.wait()
        return job.key

    other = vibeue.start_job(waits, "bake_pass", description="other")
    first = vibeue.start_job(waits, "bake pass", description="first")
    await _turns()
    _check("7 cancelling 'bake pass' returns True", True, vibeue.cancel_job("bake pass"))
    await _turns()
    _check("7 'bake pass' reads cancelled in memory and on disk", ("cancelled", "cancelled"),
           (vibeue.job_status("bake pass")["status"], _read(first["file"]).get("status")))
    _check("7 'bake_pass' is still running in memory and on disk", ("running", "running", "other"),
           (vibeue.job_status("bake_pass")["status"], _read(other["file"]).get("status"),
            _read(other["file"]).get("description")))
    second = vibeue.start_job(waits, "bake pass", description="second", replace=True)
    third = vibeue.start_job(waits, "bake pass", description="third", replace=True)
    await _turns()
    _check("7 a replaced 'bake pass' keeps one file, describing the current job", (True, "third", "running"),
           (_same_file(second["file"], third["file"]), _read(third["file"]).get("description"),
            _read(third["file"]).get("status")))
    _check("7 'bake_pass' and its file were not touched by the replacements", ("running", "other"),
           (_read(other["file"]).get("status"), _read(other["file"]).get("description")))
    release.set()
    done_a = await vibeue.wait_job("bake pass", 5, poll_s=0)
    done_b = await vibeue.wait_job("bake_pass", 5, poll_s=0)
    _check("7 both finish with their own key as the result, in memory and on disk",
           ["bake pass", "bake_pass", "bake pass", "bake_pass"],
           [done_a["result"], done_b["result"], _read(third["file"]).get("result"), _read(other["file"]).get("result")])


def main():
    for case in (_cancel_before_first_tick, _replace_running, _replace_before_first_tick,
                 _keys_that_shared_a_file, _awkward_keys, _legacy_records, _guards_across_similar_keys):
        saved = tempfile.mkdtemp(prefix="vibeue-job-lifecycle-")
        try:
            vibeue, stand_in = _load_vibeue(saved)
            try:
                asyncio.run(asyncio.wait_for(case(vibeue), 30))
            except Exception as exc:        # a hang or a crash in a case is a failure, not a lost run
                _check("{} ran to its end".format(case.__name__), "no exception", repr(exc))
            _check("{}: no job file write failed".format(case.__name__), [], stand_in.warnings)
        finally:
            shutil.rmtree(saved, ignore_errors=True)
    print("\n{} passed, {} failed".format(len(_RESULTS["passed"]), len(_RESULTS["failed"])))
    return 1 if _RESULTS["failed"] else 0


if __name__ == "__main__":
    sys.exit(main())
