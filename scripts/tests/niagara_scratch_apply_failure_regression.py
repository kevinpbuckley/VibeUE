"""Regression check: NiagaraScratchPadService.apply_changes saves nothing when the compile fails.

apply_changes compiles the system and returns False when the compile has errors. It used to save the system before
looking at the result, so a failed call had already replaced the last good version on disk with the broken graph.
It now saves only after a compile with no errors: on failure the edits stay in memory (the package stays dirty) and
the file on disk is the last save (none for a system that was never saved).

Two calls, each in a fresh DISPOSABLE editor (e.g. scripts/run_isolated_editor.py); it creates and deletes two Niagara
systems in a run-owned folder under /Game/VibeUETests/, so never run it in a real project's editor:

    import sys
    sys.path.insert(0, r"<VibeUE>/scripts/tests")
    import niagara_scratch_apply_failure_regression as t
    res = t.run()             # call 1, full editor: two systems, failing applies; res["folder"] is the run folder
    res = t.verify(folder)    # call 2, a new process (--commandlet is enough): reads the saved systems, deletes folder

Each returns {"passed", "failed", "not_run", "details"}. Checks named "fixture" prove the test system is in the state
the other checks rely on; "engine:" checks record the compile failure itself and pass on the old code too.
"""

import hashlib
import os
import re
import time
import uuid

import unreal

ROOT = "/Game/VibeUETests"
FOLDER_RE = re.compile(r"/Game/VibeUETests/NiagaraApplyFailure_\d+_[0-9a-f]{8}")
NAME = "NS_ApplyFailure"
NEW_NAME = "NS_ApplyFailureNew"  # never saved before its first, failing apply
EMITTER = "OmnidirectionalBurst"
MODULE = "ApplyFailure"
GOOD_CODE = "Result = Scale * 2.0;"
BAD_CODE = "Result = this is not hlsl;"
SERVICE = unreal.NiagaraScratchPadService


def _results():
    return {"passed": [], "failed": [], "not_run": [], "details": {}}


def _check(results, name, expected, actual):
    ok = expected == actual
    (results["passed"] if ok else results["failed"]).append(name)
    results["details"][name] = {"expected": expected, "actual": actual}
    return ok


def _file(path):
    """The .uasset file a save of this /Game package writes."""
    content = unreal.Paths.convert_relative_path_to_full(unreal.Paths.project_content_dir())
    return os.path.join(content, path[len("/Game/"):] + ".uasset")


def _stamp(filename):
    """(size, sha256) of a file, or None when there is no file."""
    try:
        with open(filename, "rb") as fh:
            data = fh.read()
    except FileNotFoundError:
        return None
    return [len(data), hashlib.sha256(data).hexdigest()]


def _dirty(path):
    asset = unreal.EditorAssetLibrary.load_asset(path)
    return unreal.EditorLoadingAndSavingUtils.is_package_dirty(asset.get_outermost())


def _hlsl_node(path):
    """(module name, node id) of the one Custom HLSL node in the test module; None for what is not found."""
    modules = [m for m in SERVICE.list_scratch_modules(path, EMITTER) if m.startswith(MODULE)]
    if len(modules) != 1:
        return None, None
    nodes = [n.node_id for n in SERVICE.list_nodes(path, EMITTER, modules[0]) if n.node_type == "CustomHlsl"]
    return modules[0], (nodes[0] if len(nodes) == 1 else None)


def _build_module(path, code=GOOD_CODE):
    """A scratch module whose Custom HLSL (code) writes Particles.ApplyFailureValue. Returns (module, node id)."""
    created = SERVICE.create_scratch_module(path, EMITTER, "ParticleUpdate", MODULE)
    assert created.success, created.message
    module = created.module_name
    result = SERVICE.add_module_input(path, EMITTER, module, "Scale", "float")
    assert result.success, result.message
    result = SERVICE.add_module_output(path, EMITTER, module, "Particles.ApplyFailureValue", "float")
    assert result.success, result.message
    node = SERVICE.add_custom_hlsl_node(path, EMITTER, module, code, 200, 0)
    assert node.success, node.message
    for direction, pin in [("Input", "Scale"), ("Output", "Result")]:
        result = SERVICE.add_pin(path, EMITTER, module, node.node_id, direction, "float", pin)
        assert result.success, result.message
    nodes = {n.node_type: n.node_id for n in SERVICE.list_nodes(path, EMITTER, module)}
    assert SERVICE.connect_pins(path, EMITTER, module, nodes["MapGet"], "Module.Scale", node.node_id, "Scale")
    assert SERVICE.connect_pins(path, EMITTER, module, node.node_id, "Result", nodes["MapSet"],
                                "Particles.ApplyFailureValue")
    return module, node.node_id


def _compile_error(path):
    """The compile reported an error for the test emitter that names the invalid token."""
    errors = list(SERVICE.get_compile_messages(path, True))
    return any(e.startswith("Error: [{}/".format(EMITTER)) and "'this'" in e for e in errors), errors[:3]


def _create(path):
    if not unreal.EditorAssetLibrary.duplicate_asset("/Niagara/DefaultAssets/Templates/Systems/SimpleExplosion", path):
        raise RuntimeError("could not create the test system at " + path)


def run():
    """Call 1 (full editor).

    NAME: a good apply saves it; invalid HLSL then fails to apply and must leave the file alone; a reload with
    ASSUME_POSITIVE discards the edit. NEW_NAME: never saved, its first apply fails and must create no file; the
    HLSL is then fixed in memory and applied again, which must save it.
    """
    res = _results()
    folder = "{}/NiagaraApplyFailure_{}_{}".format(ROOT, int(time.time() * 1000), uuid.uuid4().hex[:8])
    res["folder"] = folder
    if unreal.EditorAssetLibrary.does_directory_exist(folder):
        raise RuntimeError("run folder already exists: " + folder)
    path = folder + "/" + NAME
    filename = _file(path)
    _create(path)
    module, node = _build_module(path)
    _check(res, "fixture: no file before the first apply", None, _stamp(filename))

    good = SERVICE.apply_changes(path)
    _check(res, "fixture: the good module applies", [True, []], [good, list(SERVICE.get_compile_messages(path, True))])
    saved = _stamp(filename)
    _check(res, "a successful apply saves the system", True, saved is not None)
    _check(res, "a successful apply leaves the package clean", False, _dirty(path))

    _check(res, "fixture: invalid HLSL set in memory", [True, BAD_CODE],
           [SERVICE.set_custom_hlsl_code(path, EMITTER, module, node, BAD_CODE),
            SERVICE.get_custom_hlsl_code(path, EMITTER, module, node)])
    _check(res, "fixture: package dirty before the failing apply", True, _dirty(path))

    failed = SERVICE.apply_changes(path)
    reported, errors = _compile_error(path)
    _check(res, "a failing apply returns False", False, failed)
    _check(res, "engine: the compile reports an error", True, reported)
    res["details"]["engine: the compile reports an error"]["messages"] = errors
    if saved is None:
        res["failed"].append("a failing apply leaves the saved file unchanged")
        res["details"]["a failing apply leaves the saved file unchanged"] = {"error": "no file after the good apply"}
    else:
        _check(res, "a failing apply leaves the saved file unchanged", saved, _stamp(filename))
    _check(res, "a failing apply keeps the edit unsaved (package dirty)", True, _dirty(path))
    _check(res, "a failing apply keeps the edit in memory", BAD_CODE,
           SERVICE.get_custom_hlsl_code(path, EMITTER, module, node))

    # The documented way to discard the failed edit: reload the package from disk. The default interaction
    # mode refuses a dirty package (unattended) or asks (interactive); ASSUME_POSITIVE reloads it.
    reloaded, message = unreal.EditorLoadingAndSavingUtils.reload_packages(
        [unreal.find_package(path)], unreal.ReloadPackagesInteractionMode.ASSUME_POSITIVE)
    _check(res, "reloading discards the failed edit", [True, GOOD_CODE, False, []],
           [reloaded, SERVICE.get_custom_hlsl_code(path, EMITTER, module, node), _dirty(path),
            list(SERVICE.get_compile_messages(path, True))])
    res["details"]["reloading discards the failed edit"]["message"] = str(message)

    new_path = folder + "/" + NEW_NAME
    new_file = _file(new_path)
    _create(new_path)
    new_module, new_node = _build_module(new_path, BAD_CODE)
    _check(res, "fixture: never-saved system has no file", None, _stamp(new_file))
    failed = SERVICE.apply_changes(new_path)
    reported, errors = _compile_error(new_path)
    _check(res, "never saved: a failing first apply returns False", [False, True], [failed, reported])
    res["details"]["never saved: a failing first apply returns False"]["messages"] = errors
    _check(res, "never saved: a failing first apply creates no file", None, _stamp(new_file))
    _check(res, "never saved: the package stays dirty", True, _dirty(new_path))
    _check(res, "fixture: HLSL fixed in memory", True,
           SERVICE.set_custom_hlsl_code(new_path, EMITTER, new_module, new_node, GOOD_CODE))
    fixed = SERVICE.apply_changes(new_path)
    _check(res, "fixed in memory: the next apply succeeds and saves", [True, [], True, False],
           [fixed, list(SERVICE.get_compile_messages(new_path, True)), _stamp(new_file) is not None,
            _dirty(new_path)])
    return res


def _saved_code(res, name, path):
    """Check that the module saved in path (read from disk in this process) holds GOOD_CODE."""
    module, node = _hlsl_node(path)
    if node is None:
        res["failed"].append(name)
        res["details"][name] = {"error": "module or node not found", "module": module}
    else:
        _check(res, name, GOOD_CODE, SERVICE.get_custom_hlsl_code(path, EMITTER, module, node))


def verify(folder):
    """Call 2 (a new process): what is on disk after call 1, then delete the run folder."""
    if not FOLDER_RE.fullmatch(folder):
        raise ValueError("not a run folder of this test: " + folder)
    res = _results()
    paths = [folder + "/" + NAME, folder + "/" + NEW_NAME]
    try:
        _check(res, "fixture: the systems are not loaded yet (fresh process)", [True, True],
               [unreal.find_object(None, p + "." + p.rsplit("/", 1)[1]) is None for p in paths])
        _check(res, "fixture: both saved systems exist", [True, True], [_stamp(_file(p)) is not None for p in paths])
        _saved_code(res, "the saved module holds the last good HLSL", paths[0])
        _saved_code(res, "never saved: the fixed module was saved by the next apply", paths[1])
    finally:
        packages = [p for p in (unreal.find_package(path) for path in paths) if p is not None]
        if packages:
            unreal.EditorLoadingAndSavingUtils.unload_packages(packages)
        # Remove only the files this test writes, and the folder once it is empty; anything else stays and fails the
        # check. (EditorAssetLibrary.delete_directory would delete every asset in the folder, and in a commandlet it
        # logged "Could not remove the directory" and left the files.)
        disk = os.path.join(unreal.Paths.convert_relative_path_to_full(unreal.Paths.project_content_dir()),
                            folder[len("/Game/"):])
        left = []
        if os.path.isdir(disk) and not os.path.islink(disk) and not os.path.isjunction(disk):
            for entry in os.listdir(disk):
                full = os.path.join(disk, entry)
                if entry in (NAME + ".uasset", NEW_NAME + ".uasset") and os.path.isfile(full) \
                        and not os.path.islink(full):
                    os.remove(full)
                else:
                    left.append(entry)
            if not left:
                os.rmdir(disk)
        _check(res, "cleanup", [False, []], [os.path.exists(disk), left])
    return res
