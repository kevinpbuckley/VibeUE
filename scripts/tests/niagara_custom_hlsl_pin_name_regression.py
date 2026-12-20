"""Regression check: add_pin refuses a Custom HLSL pin name that Niagara would rename.

When a pin is added to a Custom HLSL node, Niagara turns its name into a valid HLSL symbol
(UNiagaraNodeCustomHlsl::OnNewTypedPinAdded): an HLSL keyword becomes <KEYWORD>_VAR ("Packed" ->
"PACKED_VAR", from the HLSLKeywordReplacements table in the engine's DefaultNiagara.ini), a character
HLSL does not allow becomes ASC<code>, whitespace is dropped, a leading digit gets INTEGER_, and a name the
node already has gets a numeric suffix.
add_pin reported success anyway, so the next connect_pins by the requested name failed and the HLSL body
referred to a name the node does not have. add_pin now refuses such a name, names what Niagara would
use, and leaves the node's pins as they were. Map Get / Map Set pins keep their names and are not affected.

Run in a DISPOSABLE editor (scripts/run_isolated_editor.py). It duplicates the engine's SimpleExplosion
template into a new run-owned folder under /Game/VibeUETests/, compiles and saves it there, and deletes
that folder at the end:

    import sys
    sys.path.insert(0, r"<VibeUE>/scripts/tests")
    import niagara_custom_hlsl_pin_name_regression as t
    t.run()   # {"passed": [...], "failed": [...], "not_run": [...], "details": {...}}

Checks named engine_* record Niagara's rename as the service reports it, and pass on the old code too.
"""

import os
import time

import unreal

ROOT = "/Game/VibeUETests"
TEMPLATE = "/Niagara/DefaultAssets/Templates/Systems/SimpleExplosion"
EMITTER = "OmnidirectionalBurst"
SVC = unreal.NiagaraScratchPadService


def _check(results, name, expected, actual, message=None):
    ok = expected == actual
    (results["passed"] if ok else results["failed"]).append(name)
    results["details"][name] = {"expected": expected, "actual": actual}
    if message is not None:
        results["details"][name]["message"] = message
    return ok


def _pins(path, module, node_id):
    pins = SVC.get_node_pins(path, EMITTER, module, node_id)
    return [(str(p.pin_name), str(p.direction), str(p.type_name), str(p.pin_id), str(p.default_value),
             bool(p.is_connected)) for p in pins]


def _names(path, module, node_id):
    return [pin[0] for pin in _pins(path, module, node_id)]


def _refusal(results, name, path, module, node_id, direction, pin, renamed):
    """add_pin must fail, name both the requested and the renamed pin, and leave the node's pins unchanged."""
    before = _pins(path, module, node_id)
    result = SVC.add_pin(path, EMITTER, module, node_id, direction, "float", pin)
    message = str(result.message)
    says = "Niagara would rename it to '%s'" % renamed
    _check(results, name, [False, True, True], [bool(result.success), says in message, ("'%s'" % pin) in message],
           message)
    _check(results, name + "_node_unchanged", before, _pins(path, module, node_id))
    return result


def _clean_up(results, folder):
    unreal.EditorAssetLibrary.delete_directory(folder)
    disk = os.path.join(unreal.Paths.project_content_dir(), folder[len("/Game/"):])
    _check(results, "cleanup", [False, False],
           [unreal.EditorAssetLibrary.does_directory_exist(folder), os.path.isdir(disk)])


def run():
    results = {"passed": [], "failed": [], "not_run": [], "details": {}}
    folder = "%s/CustomHlslPinName_%d_%s" % (ROOT, int(time.time() * 1000), os.urandom(4).hex())
    if unreal.EditorAssetLibrary.does_directory_exist(folder):
        raise RuntimeError("run folder already exists: " + folder)
    path = folder + "/NS_PinName"
    try:
        made = unreal.EditorAssetLibrary.duplicate_asset(TEMPLATE, path)
        created = SVC.create_scratch_module(path, EMITTER, "ParticleUpdate", "PinNameRegression") if made else None
        if not _check(results, "fixture", [True, True], [bool(made), bool(created and created.success)],
                      created.message if created else "duplicate_asset failed"):
            results["not_run"].append("every check after the fixture")
            return results
        module = created.module_name

        # Main path: the docstring workflow with ordinary names, compiled.
        node = SVC.add_custom_hlsl_node(path, EMITTER, module, "Result = Scale * Gain;", 300, 0)
        added = [SVC.add_pin(path, EMITTER, module, node.node_id, d, "float", n)
                 for d, n in (("Input", "Scale"), ("Input", "Gain"), ("Output", "Result"))]
        _check(results, "accepts_ordinary_names", [[True, "Scale"], [True, "Gain"], [True, "Result"]],
               [[bool(r.success), str(r.message)] for r in added])
        for name in ("Scale", "Gain"):
            SVC.add_module_input(path, EMITTER, module, name, "float")
        SVC.add_module_output(path, EMITTER, module, "Particles.PinNameValue", "float")
        nodes = {n.node_type: n.node_id for n in SVC.list_nodes(path, EMITTER, module)}
        links = [SVC.connect_pins(path, EMITTER, module, nodes["MapGet"], "Module.Scale", node.node_id, "Scale"),
                 SVC.connect_pins(path, EMITTER, module, nodes["MapGet"], "Module.Gain", node.node_id, "Gain"),
                 SVC.connect_pins(path, EMITTER, module, node.node_id, "Result", nodes["MapSet"],
                                  "Particles.PinNameValue")]
        _check(results, "main_path_connects", [True, True, True], links)
        _check(results, "main_path_compiles", [True, []],
               [bool(SVC.apply_changes(path)), list(SVC.get_compile_messages(path))])

        # The reported case: an HLSL keyword on the same, compiled node.
        packed = _refusal(results, "refuse_packed", path, module, node.node_id, "Input", "Packed", "PACKED_VAR")
        names = _names(path, module, node.node_id)
        _check(results, "engine_packed_becomes_PACKED_VAR", [True, False],
               ["PACKED_VAR" in str(packed.message), "Packed" in names], str(packed.message))
        _check(results, "engine_connect_by_requested_name_fails", False,
               SVC.connect_pins(path, EMITTER, module, nodes["MapGet"], "Module.Scale", node.node_id, "Packed"))

        # The other renames OnNewTypedPinAdded applies, and an output pin.
        _refusal(results, "refuse_output_keyword", path, module, node.node_id, "Output", "Sample", "SAMPLE_VAR")
        _refusal(results, "refuse_invalid_character", path, module, node.node_id, "Input", "Wave-Height",
                 "WaveASC45Height")
        _refusal(results, "refuse_name_on_node", path, module, node.node_id, "Input", "Scale", "Scale001")
        _refusal(results, "refuse_whitespace", path, module, node.node_id, "Input", "Wave Height", "WaveHeight")
        _refusal(results, "refuse_leading_digit", path, module, node.node_id, "Input", "2Phase", "INTEGER_2Phase")

        # The node still takes an ordinary pin after the refusals, and compiles with nothing left behind:
        # apply_changes rebuilds the node's pins from its signature, so a refused name left there comes back.
        # Offset_2 is stored as an FName with a number; the comparison must still see the same name.
        offset = SVC.add_pin(path, EMITTER, module, node.node_id, "Input", "float", "Offset_2")
        _check(results, "accepts_after_refusals", [True, "Offset_2"], [bool(offset.success), str(offset.message)])
        # A successful add rebuilds the signature from the pins, so refuse once more as the last edit.
        _refusal(results, "refuse_packed_last_edit", path, module, node.node_id, "Input", "Packed", "PACKED_VAR")
        SVC.set_custom_hlsl_code(path, EMITTER, module, node.node_id, "Result = Scale * Gain + Offset_2;")
        _check(results, "compiles_after_refusals", [True, []],
               [bool(SVC.apply_changes(path)), list(SVC.get_compile_messages(path))])
        after = _names(path, module, node.node_id)
        _check(results, "no_renamed_pin_after_apply", [],
               [n for n in after if n not in ("Scale", "Gain", "Offset_2", "Result", "Add")], after)
        _check(results, "pins_after_apply", ["Scale", "Gain", "Offset_2", "Result", "Add", "Add"], after)

        # Map Get / Map Set keep the name (a parameter name, not an HLSL symbol): no refusal there.
        get = SVC.add_pin(path, EMITTER, module, nodes["MapGet"], "Output", "float", "Packed")
        _check(results, "map_get_keeps_keyword_name", [True, "Module.Packed"], [bool(get.success), str(get.message)])
        put = SVC.add_pin(path, EMITTER, module, nodes["MapSet"], "Input", "float", "Particles.Packed")
        _check(results, "map_set_keeps_keyword_name", [True, "Particles.Packed"],
               [bool(put.success), str(put.message)])
        return results
    except Exception as error:  # report the checks so far rather than only a traceback
        _check(results, "no_exception", None, repr(error))
        return results
    finally:
        _clean_up(results, folder)
