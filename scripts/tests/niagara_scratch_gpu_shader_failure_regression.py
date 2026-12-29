"""Regression check: NiagaraScratchPadService.apply_changes saves nothing when a GPU shader fails to compile.

A GPU sim emitter's Custom HLSL can pass the Niagara translator and still fail in the shader compiler. The messages
then sit on the compute script's shader resource, not in the VM data apply_changes used to read, so it returned True
and saved the broken system over the last good one. It now reads them: a message marked "err0r" (the Niagara editor's
own split) fails the apply and get_compile_messages lists it; other messages are warnings and do not block the save.
With fx.Niagara.GpuScriptsCompiledBySystem=0 the shaders compile after the system does, so apply_changes waits for
them too. A disabled emitter is left out of the compile, so it blocks nothing, and a good system that was only loaded
is never reported.

Two calls, each in a fresh DISPOSABLE editor or commandlet (scripts/run_isolated_editor.py, with --commandlet if
wanted; needs the NiagaraToolsets plugin, which sets the sim target). It creates and deletes Niagara systems in a
run-owned folder under /Game/VibeUETests/, so never run it in a real project's editor:

    import sys
    sys.path.insert(0, r"<VibeUE>/scripts/tests")
    import niagara_scratch_gpu_shader_failure_regression as t
    res = t.run()             # call 1; res["folder"] is the run folder
    res = t.verify(folder)    # call 2, a new process: a system already saved broken, then deletes folder

Each returns {"passed", "failed", "not_run", "details"}. Checks named "fixture" prove the test system is in the state
the other checks rely on; "guard:" checks hold on the old code too.
"""

import json
import os
import re
import time
import uuid

import unreal
import vibeue

import niagara_scratch_apply_failure_regression as base

SERVICE = unreal.NiagaraScratchPadService
EMITTER = base.EMITTER
FOLDER_RE = re.compile(r"/Game/VibeUETests/NiagaraShaderFailure_\d+_[0-9a-f]{8}")
NAME = "NS_ShaderFailure"
PER_SCRIPT_NAME = "NS_ShaderFailurePerScript"
SAVED_NAME = "NS_ShaderFailureSaved"  # saved broken by the engine, for the new process
MANY_NAMES = ["NS_ShaderFailureMany{}".format(i) for i in range(8)]
DISABLED_NAME = "NS_ShaderFailureDisabled"
LOADED_NAME = "NS_ShaderFailureLoaded"  # two GPU emitters, one with a scratch module; only loaded by the new process
PLAIN_NAME = "NS_ShaderFailurePlain"  # a GPU emitter and no scratch module, likewise
NAMES = [NAME, PER_SCRIPT_NAME, SAVED_NAME, DISABLED_NAME, LOADED_NAME, PLAIN_NAME] + MANY_NAMES
SECOND_EMITTER = "SimpleSpriteBurst"
TOKEN = "VibeUE_UndeclaredSymbol"
GOOD_CODE = base.GOOD_CODE
BAD_CODE = "Result = {}(Scale);".format(TOKEN)
# Fails in the shader compiler only: the CPU VM compiles the other branch.
GPU_ONLY_BAD_CODE = "#if GPU_SIMULATION\n\tResult = {}(Scale);\n#else\n\tResult = Scale * 2.0;\n#endif".format(TOKEN)
BY_SYSTEM = "fx.Niagara.GpuScriptsCompiledBySystem"


def _set_emitter(path, values, emitter=None):
    ref = {"system": {"refPath": path + "." + path.rsplit("/", 1)[1]}, "emitterName": emitter or EMITTER,
           "scriptName": "", "moduleName": "", "rendererIndex": 0, "inputNameStack": []}
    vibeue.exec_tool("NiagaraToolsets.NiagaraToolset_System", "SetEmitterData",
                     {"emitterRef": ref, "emitterData": {"propertyValues": json.dumps(values)}})


def _set_sim_target(path, target, emitter=None):
    _set_emitter(path, {"SimTarget": target}, emitter)


def _create_gpu(path, code):
    base._create(path)
    _set_sim_target(path, "GPUComputeSim")
    return base._build_module(path, code)


def _messages(path, errors_only=True):
    return list(SERVICE.get_compile_messages(path, errors_only))


def _names_error(path, text=TOKEN):
    """[an error of the test emitter's compute script contains text, the first messages]."""
    errors = _messages(path)
    prefix = "Error: [{}/GPUComputeScript]".format(EMITTER)
    return any(e.startswith(prefix) and text in e for e in errors), [e[:200] for e in errors[:3]]


def _set_code(res, path, module, node, code, label):
    base._check(res, "fixture: " + label, [True, code],
                [SERVICE.set_custom_hlsl_code(path, EMITTER, module, node, code),
                 SERVICE.get_custom_hlsl_code(path, EMITTER, module, node)])


def _check_refused(res, prefix, path, module, node, code, text=TOKEN):
    """A good GPU system is on disk; code must fail to apply and leave it alone."""
    filename = base._file(path)
    saved = base._stamp(filename)
    base._check(res, "fixture: {}a saved file before the failing apply".format(prefix), True, saved is not None)
    _set_code(res, path, module, node, code, prefix + "bad HLSL set in memory")
    base._check(res, prefix + "a failing GPU shader: apply_changes returns False", False, SERVICE.apply_changes(path))
    named, errors = _names_error(path, text)
    name = prefix + "a failing GPU shader: get_compile_messages reports the error"
    base._check(res, name, True, named)
    res["details"][name]["messages"] = errors
    base._check(res, prefix + "a failing GPU shader: the saved file is unchanged", saved, base._stamp(filename))
    base._check(res, prefix + "a failing GPU shader: the edit stays unsaved and in memory", [True, code],
                [base._dirty(path), SERVICE.get_custom_hlsl_code(path, EMITTER, module, node)])


def _check_saves(res, name, path):
    """apply_changes returns True, reports no error, writes the file and leaves the package clean."""
    filename = base._file(path)
    before = base._stamp(filename)
    ok = SERVICE.apply_changes(path)
    after = base._stamp(filename)
    base._check(res, name, [True, [], True, False],
                [ok, [e[:200] for e in _messages(path)], after is not None and after != before, base._dirty(path)])


def run():
    res = base._results()
    run_id = uuid.uuid4().hex[:8]
    folder = "{}/NiagaraShaderFailure_{}_{}".format(base.ROOT, int(time.time() * 1000), run_id)
    res["folder"] = folder
    unreal.AssetRegistryHelpers.get_asset_registry().scan_paths_synchronous(["/Niagara"], True)

    # The default: GPU shaders compile as part of the system compile.
    path = folder + "/" + NAME
    module, node = _create_gpu(path, GOOD_CODE)
    _check_saves(res, "a good GPU system applies and saves", path)
    _check_refused(res, "", path, module, node, BAD_CODE)
    base._check(res, "a second apply of the same broken shader returns False", False, SERVICE.apply_changes(path))
    _set_code(res, path, module, node, GOOD_CODE, "HLSL fixed in memory")
    _check_saves(res, "the fixed shader applies and saves", path)

    # A warning: unique text per run, since a shader found in the DDC is not compiled and has no messages.
    token = "VibeUEShaderWarning_" + run_id
    _set_code(res, path, module, node, "#warning {}\nResult = Scale * 2.0;".format(token), "warning HLSL set")
    _check_saves(res, "a GPU shader with only a warning applies and saves", path)
    warnings = [m for m in _messages(path, False) if token in m]
    base._check(res, "the shader warning is listed as a warning", True,
                bool(warnings) and all(m.startswith("Warning: ") for m in warnings))
    res["details"]["the shader warning is listed as a warning"]["messages"] = [m[:200] for m in warnings[:3]]

    # Switching to CPU clears the compute script's messages in the engine, and apply_changes does not read that
    # script for a CPU emitter, so a shader error made while on GPU cannot block a CPU emitter.
    _set_code(res, path, module, node, GPU_ONLY_BAD_CODE, "GPU-only bad HLSL set")
    base._check(res, "a shader error in GPU-only HLSL returns False", False, SERVICE.apply_changes(path))
    _set_sim_target(path, "CPUSim")
    _check_saves(res, "guard: the same module on a CPU emitter applies and saves", path)

    # The system compile leaves a disabled emitter out, so its broken shader must not block a save.
    path = folder + "/" + DISABLED_NAME
    module, node = _create_gpu(path, GOOD_CODE)
    _check_saves(res, "disabled: the good GPU system applies and saves", path)
    _check_refused(res, "disabled: before disabling, ", path, module, node, BAD_CODE)
    _set_emitter(path, {"bIsEnabled": False})
    _check_saves(res, "disabled: with the broken emitter disabled, apply_changes saves", path)
    _set_emitter(path, {"bIsEnabled": True})
    base._check(res, "disabled: enabled again, apply_changes returns False", False, SERVICE.apply_changes(path))

    # Good systems for the new process to load without having compiled anything.
    loaded = folder + "/" + LOADED_NAME
    base._create(loaded)
    _set_sim_target(loaded, "GPUComputeSim")
    _set_sim_target(loaded, "GPUComputeSim", SECOND_EMITTER)
    base._build_module(loaded, "Result = Scale * {};".format(2.0 + int(run_id, 16) % 100000 / 100000.0))
    _check_saves(res, "fixture: a GPU system to load later applies and saves", loaded)
    plain = folder + "/" + PLAIN_NAME
    base._create(plain)
    _set_sim_target(plain, "GPUComputeSim")
    _check_saves(res, "fixture: a GPU system with no scratch module applies and saves", plain)

    # Per-script GPU compile: the shaders are queued after the system compile, so there is a second thing to wait for.
    previous = unreal.SystemLibrary.get_console_variable_int_value(BY_SYSTEM)
    unreal.SystemLibrary.execute_console_command(None, BY_SYSTEM + " 0")
    try:
        base._check(res, "fixture: per-script GPU compile is on", 0,
                    unreal.SystemLibrary.get_console_variable_int_value(BY_SYSTEM))
        path = folder + "/" + PER_SCRIPT_NAME
        module, node = _create_gpu(path, GOOD_CODE)
        _check_saves(res, "per-script: a good GPU system applies and saves", path)
        # Any error of the compute script: here the engine can queue two identical shader jobs and keep the messages
        # of neither (only that the shader is missing), so the symbol is not always named.
        _check_refused(res, "per-script: ", path, module, node, BAD_CODE, text="")
        _set_code(res, path, module, node, "Result = Scale * 3.0;", "per-script HLSL fixed in memory")
        _check_saves(res, "per-script: the fixed shader applies and saves", path)

        # This path can lose the messages of a failed compile, leaving only the missing shader. It does not happen
        # every time, so repeat: every broken system must be refused.
        outcomes = []
        for i, many_name in enumerate(MANY_NAMES):
            many = folder + "/" + many_name
            module, node = _create_gpu(many, "Result = Scale * {}.25;".format(i + 4))
            good = SERVICE.apply_changes(many)
            saved = base._stamp(base._file(many))
            SERVICE.set_custom_hlsl_code(many, EMITTER, module, node, "Result = {}{}(Scale);".format(TOKEN, i % 2))
            refused = not SERVICE.apply_changes(many)
            outcomes.append([good, refused, _names_error(many, "")[0], saved == base._stamp(base._file(many))])
        base._check(res, "per-script: every broken system is refused, reported and not saved",
                    [[True, True, True, True]] * len(MANY_NAMES), outcomes)
    finally:
        unreal.SystemLibrary.execute_console_command(None, "{} {}".format(BY_SYSTEM, previous))

    # A system the engine saved while its shader was broken, for the next session.
    path = folder + "/" + SAVED_NAME
    _create_gpu(path, BAD_CODE)
    SERVICE.apply_changes(path)
    base._check(res, "fixture: the broken system saved by the engine", [True, True],
                [unreal.EditorAssetLibrary.save_asset(path, False), base._stamp(base._file(path)) is not None])
    return res


def verify(folder):
    """Call 2 (a new process): apply a system already saved with a broken shader, then delete the run folder."""
    if not FOLDER_RE.fullmatch(folder):
        raise ValueError("not a run folder of this test: " + folder)
    res = base._results()
    path = folder + "/" + SAVED_NAME
    try:
        base._check(res, "fixture: the system is not loaded yet (fresh process)", True,
                    unreal.find_object(None, path + "." + SAVED_NAME) is None)
        saved = base._stamp(base._file(path))
        base._check(res, "fixture: the broken saved system exists", True, saved is not None)
        # Nothing has compiled it in this session, so a missing shader must not be read as a failed one.
        good = folder + "/" + PER_SCRIPT_NAME
        unreal.EditorAssetLibrary.load_asset(good)
        base._check(res, "guard: new session: a good GPU system has no messages after loading", [],
                    [m[:200] for m in _messages(good)])
        ok = SERVICE.apply_changes(good)
        base._check(res, "guard: new session: a good GPU system applies", [True, []],
                    [ok, [m[:200] for m in _messages(good)]])
        base._check(res, "new session: a saved broken shader makes apply_changes return False", False,
                    SERVICE.apply_changes(path))
        named, errors = _names_error(path)
        name = "new session: get_compile_messages names the error"
        base._check(res, name, True, named)
        res["details"][name]["messages"] = errors
        base._check(res, "new session: the saved file is unchanged", saved, base._stamp(base._file(path)))

        # Per-script GPU compile in a session that has not compiled these: their HLSL is saved, their shaders are not.
        previous = unreal.SystemLibrary.get_console_variable_int_value(BY_SYSTEM)
        unreal.SystemLibrary.execute_console_command(None, BY_SYSTEM + " 0")
        try:
            for good_name in (LOADED_NAME, PLAIN_NAME):
                good = folder + "/" + good_name
                prefix = "guard: new session, per-script, {}: ".format(good_name)
                base._check(res, "fixture: {} is not loaded yet".format(good_name), True,
                            unreal.find_object(None, good + "." + good_name) is None)
                base._check(res, prefix + "no messages after loading", [], [m[:200] for m in _messages(good)])
                ok = SERVICE.apply_changes(good)
                base._check(res, prefix + "applies", [True, []], [ok, [m[:200] for m in _messages(good)]])
        finally:
            unreal.SystemLibrary.execute_console_command(None, "{} {}".format(BY_SYSTEM, previous))
    finally:
        paths = [folder + "/" + n for n in NAMES]
        packages = [p for p in (unreal.find_package(p) for p in paths) if p is not None]
        if packages:
            # A refused apply leaves its package dirty, which does not unload: discard the change first.
            unreal.EditorLoadingAndSavingUtils.reload_packages(
                packages, unreal.ReloadPackagesInteractionMode.ASSUME_POSITIVE)
            packages = [p for p in (unreal.find_package(p) for p in paths) if p is not None]
            unreal.EditorLoadingAndSavingUtils.unload_packages(packages)
        # Remove only the files this test writes, and the folder once it is empty.
        disk = os.path.join(unreal.Paths.convert_relative_path_to_full(unreal.Paths.project_content_dir()),
                            folder[len("/Game/"):])
        left = []
        if os.path.isdir(disk) and not os.path.islink(disk) and not os.path.isjunction(disk):
            for entry in os.listdir(disk):
                full = os.path.join(disk, entry)
                if entry in [n + ".uasset" for n in NAMES] and os.path.isfile(full) and not os.path.islink(full):
                    os.remove(full)
                else:
                    left.append(entry)
            if not left:
                os.rmdir(disk)
        base._check(res, "cleanup", [False, []], [os.path.exists(disk), left])
    return res
