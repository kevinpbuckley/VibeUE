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
"""

import asyncio
import gc
import importlib.util
import inspect
import json
import os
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


def main():
    for case in (_cancel_before_first_tick, _replace_running, _replace_before_first_tick):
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
