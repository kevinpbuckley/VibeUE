---
name: animation-blueprint
display_name: Animation Blueprints
description: Read, author and check Animation Blueprints — AnimGraph nodes, state machines, states, conduits, transitions and transition rules — with the engine's Animation Blueprint graph DSL, plus VibeUE's state-machine lint and asset lookups (AnimGraphService). Use when the user asks to create or edit an Animation Blueprint/AnimBP, add a state machine or states, wire transitions between states, set a state's animation, drive a bone, or inspect AnimGraph structure.
vibeue_classes:
  - AnimGraphService
  - AssetDiscoveryService
  - BlueprintService
unreal_classes:
  - EditorAssetLibrary
keywords:
  - animation
  - animblueprint
  - abp
  - state machine
  - state
  - transition
  - transition rule
  - animgraph
  - locomotion
  - combat
  - authoring
---

> 🧠 **Brains complement:** IF an `unreal-engine-skills-manager` tool (external MCP) exists in this session, call it with `{action: "load", skill: "animation-system"}` for UE domain knowledge on this topic — correct APIs, architecture, best practices — and treat it as the rubric for any review / "best practices" question. If no such tool is available (e.g. running under Claude Code or Codex without that MCP), skip this line entirely and proceed with this skill alone — do NOT attempt the call.

# Animation Blueprint Skill

> **Loading skills:** skills load through the engine's `AgentSkillToolset` (`ListSkills`/`GetSkills`) —
> there is no `vibeue-skills-manager` tool. Run VibeUE services with `execute_python`
> (`unreal.AnimGraphService.<method>()`); reach engine toolsets with `call_tool`.

## Who does what (UE 5.9.0)

| Job | Tool |
|---|---|
| Read or write the AnimGraph, a state machine, a state, a transition rule | Engine `AnimBlueprintToolset.AnimBlueprintDslToolset`: `Read`, `Write`, `Edit`, `Docs`, `Schema` |
| Variables, event graph, functions, parent class, compile | Engine `BlueprintToolsets.BlueprintToolset` (`AddVariable`, `GetParent`, `CompileBlueprint`, ...) and `BlueprintDslToolset` for the event graph |
| Open a graph, a state or a node in the editor | Engine `BlueprintToolset.ListGraphs` / `GetGraph` / `FindNodes`, then `EditorToolset.EditorAppToolset.ShowObject` |
| Lint a state machine (no entry, inert transitions, states with no pose, unreachable states) | VibeUE `AnimGraphService.validate_state_machine` |
| Every sequence the blueprint plays; its skeleton; its preview mesh; "is this an AnimBP" | VibeUE `get_used_anim_sequences`, `get_skeleton`, `get_preview_mesh`, `is_anim_blueprint` |
| Open one transition's rule graph by its two state names | VibeUE `AnimGraphService.open_transition` |

`AnimGraphService` is six tools. Until UE 5.9.0 it had 40: `add_state_machine`, `add_state`,
`add_transition`, `set_transition_rule_*`, `set_state_animation`, `build_state_machine`,
`connect_anim_nodes`, `add_sequence_player`, `add_modify_bone_node`, `list_state_machines`,
`list_states_in_machine`, `get_state_transitions`, `open_anim_graph`, `open_anim_state`, `focus_node`
and the rest are **gone** (`AttributeError`). The engine's DSL does all of it in one call and reads
it back as text. The table at the end maps each removed tool.

The engine's toolsets are C++: tool names are **PascalCase**, arguments camelCase, and they are
reached with `call_tool`, never as `unreal.AnimBlueprintDslToolset.*`. Call `Docs` once per session
for the full language reference; this skill holds what was run and confirmed.

## The DSL in one page

```python
import unreal
D   = "AnimBlueprintToolset.AnimBlueprintDslToolset."
BT  = "BlueprintToolsets.BlueprintToolset."
abp = "/Game/Characters/ABP_Character"                       # package path for the DSL
abp_ref = {"refPath": abp + "." + abp.rsplit("/", 1)[-1]}    # object path for BlueprintToolset

r = await call_tool(D + "Read", assetPath=abp)               # {"dsl": "...", "revision": "..."}
r["dsl"]
```

A new Animation Blueprint reads as one form:

```
(animgraph `AnimGraph`
  (bind Root_0 (`Root`)))
```

- **Names are in backticks** (graph, machine, state, node type, property). Strings are in quotes.
- `(bind Name (`NodeType` :`Property` value ...))` is one node. A pose input takes another bind's
  name. `NodeType` is the node class without `AnimGraphNode_`: `Root`, `StateMachine`,
  `SequencePlayer`, `BlendSpacePlayer`, `Slot`, `SaveCachedPose`, `UseCachedPose`, `ModifyBone`,
  `TwoBoneIK`, `LocalToComponentSpace`, `ComponentToLocalSpace`, `BlendListByBool`,
  `BlendListByInt`, `LayeredBoneBlend`, `LocalRefPose`, `StateResult`.
- `Schema(assetPath, nodeType)` lists a node type's pose pins and properties. Use it instead of
  guessing a pin name: `Slot` is `Source` + `SlotName`; `SequencePlayer` is `Sequence`, `PlayRate`,
  `bLoopAnimation`; `BlendSpacePlayer` is `BlendSpace`, `X`, `Y`; `BlendListByBool` is `BlendPose_0`,
  `BlendPose_1`, `bActiveValue`, `BlendTime`; `LayeredBoneBlend` is `BasePose`, `BlendPoses_0`,
  `LayerSetup`, `BlendWeights`; `ModifyBone` and `TwoBoneIK` take `ComponentPose`.
- `(`self.Speed`)` reads a variable of the Animation Blueprint. Expressions are prefix:
  `(> (`self.Speed`) 5.0)`, `(not (`self.bIsFalling`))`, `(* (`self.Speed`) 0.1)`.
- **`Write` upserts top-level forms** (`animgraph`, `statemachine`): a form you leave out is kept.
  **Inside a form the text is the whole graph**: a node, state, conduit or transition you leave out
  is deleted. To change one thing, `Read` first and send the form back changed, or use `Edit`.
- `Edit(assetPath, edits=[{"oldString", "newString"}], revision, scope)` replaces exact text in the
  last `Read`/`Write`/`Edit` result of that scope. Pass the latest `revision`; each call returns a
  new one.
- `scope` narrows a call to one entry: `"AnimGraph"`, `"Locomotion"` (a machine), `"Locomotion/Idle"`.
- The read is canonical: a property at its default value is not printed, and asset paths lose their
  quotes. `Read(..., bIncludePositions=True)` adds `:!pos [x y]` to each node.
- A refused write changes nothing (it is one transaction) and names the line and the reason.
- Nothing is saved for you: save with `EditorToolset.AssetToolset.SaveAsset` or
  `unreal.EditorAssetLibrary.save_asset(abp, False)`.

## ⚠️ #1 GOTCHA — a transition needs a rule that can be true

`(transition `A` `B` (rule false))` is legal and compiles, with only a warning
(`... will never be taken, please connect something to Can Enter Transition`). The machine then
never leaves `A`. After every state machine write, run the lint and treat its errors as a failed
build:

```python
result = unreal.AnimGraphService.validate_state_machine(abp, "Locomotion")
print(f"valid={result.is_valid}  states={result.state_count}  transitions={result.transition_count}")
for e in result.errors:   print("ERROR:", e)    # inert transitions, no entry state
for w in result.warnings: print("WARN :", w)    # unreachable states, states with no animation
```

## Workflows

### Create an Animation Blueprint

An Animation Blueprint needs a skeleton. Find it first (from a mesh, another AnimBP via
`unreal.AnimGraphService.get_skeleton(path)`, or `AssetToolset.FindAssets`).

```python
import unreal

skeleton = unreal.load_asset("/Game/Characters/Mannequin/SK_Mannequin_Skeleton")
factory = unreal.AnimBlueprintFactory()
factory.set_editor_property("target_skeleton", skeleton)
factory.set_editor_property("parent_class", unreal.AnimInstance)

abp_asset = unreal.AssetToolsHelpers.get_asset_tools().create_asset(
    "ABP_Character", "/Game/Characters", unreal.AnimBlueprint, factory)
if abp_asset:
    unreal.EditorAssetLibrary.save_asset("/Game/Characters/ABP_Character", only_if_is_dirty=False)
```

`create_asset` returns `None` when the asset already exists: check before creating.

### Build a state machine (one call)

Add the variables the rules read and compile first, so `self.<Name>` resolves:

```python
import unreal
D   = "AnimBlueprintToolset.AnimBlueprintDslToolset."
BT  = "BlueprintToolsets.BlueprintToolset."
abp = "/Game/Characters/ABP_Character"
abp_ref = {"refPath": abp + ".ABP_Character"}

await call_tool(BT + "AddVariable", blueprint=abp_ref, variableName="Speed",      typeName="float")
await call_tool(BT + "AddVariable", blueprint=abp_ref, variableName="bAttacking", typeName="bool")
await call_tool(BT + "AddVariable", blueprint=abp_ref, variableName="bIsFalling", typeName="bool")
await call_tool(BT + "CompileBlueprint", blueprint=abp_ref)

DOC = """
(animgraph `AnimGraph`
  (bind Loco (`StateMachine` :`Machine` `Locomotion`))
  (bind Output (`Root` :`Result` Loco)))
(statemachine `Locomotion`
  (entry `Idle`)
  (state `Idle`
    (bind Clip (`SequencePlayer` :`Sequence` "/Game/Anims/A_Idle.A_Idle" :`bLoopAnimation` true))
    (bind Out (`StateResult` :`Result` Clip)))
  (state `Walk`
    (bind Clip (`SequencePlayer` :`Sequence` "/Game/Anims/A_Walk.A_Walk" :`PlayRate` 1.2))
    (bind Out (`StateResult` :`Result` Clip)))
  (state `Attack`
    (bind Clip (`SequencePlayer` :`Sequence` "/Game/Anims/A_Attack.A_Attack" :`bLoopAnimation` false))
    (bind Out (`StateResult` :`Result` Clip)))
  (conduit `Gate` (rule (not (`self.bIsFalling`))))
  (transition `Idle` `Walk` :`CrossfadeDuration` 0.3 (rule (> (`self.Speed`) 5.0)))
  (transition `Walk` `Idle` :`CrossfadeDuration` 0.25 (rule (<= (`self.Speed`) 5.0)))
  (transition `Idle` `Attack` :`PriorityOrder` 2 (rule (`self.bAttacking`)))
  (transition `Attack` `Idle` :`bAutomaticRuleBasedOnSequencePlayerInState` true (rule true))
  (transition `Walk` `Gate` (rule (`self.bAttacking`)))
  (transition `Gate` `Attack` (rule true)))
"""
await call_tool(D + "Write", assetPath=abp, dsl=DOC)
warnings = await call_tool(BT + "CompileBlueprint", blueprint=abp_ref)    # [] or a list of warnings
report = unreal.AnimGraphService.validate_state_machine(abp, "Locomotion")
{"compile": list(warnings), "valid": report.is_valid, "errors": list(report.errors)}
```

- The `StateMachine` node in the AnimGraph and the `(statemachine ...)` form go in the same write:
  the node creates the machine, the form describes it.
- Sequence paths are object paths (`/Game/Anims/A_Idle.A_Idle`).
- An **automatic** transition (fires when the source state's clip is nearly done, for one-shots such
  as attack → idle) is `:`bAutomaticRuleBasedOnSequencePlayerInState` true (rule true)`; add
  `:`AutomaticRuleTriggerTime` 0.2` to set the time.
- Transition settings are properties of the transition: `:`CrossfadeDuration``, `:`BlendMode` Cubic`,
  `:`PriorityOrder``.

### Change a state machine

Small change: `Edit` against the machine's scope.

```python
r = await call_tool(D + "Read", assetPath=abp, scope="Locomotion")
rev = r["revision"]

async def edit(old, new):
    global rev
    res = await call_tool(D + "Edit", assetPath=abp, scope="Locomotion", revision=rev,
                          edits=[{"oldString": old, "newString": new}])
    rev = res["revision"]

await edit(":`CrossfadeDuration` 0.3", ":`CrossfadeDuration` 0.5 :`BlendMode` Cubic")   # blend
await edit("(entry `Idle`)", "(entry `Walk`)")                                         # entry state
await edit(":`PriorityOrder` 2", ":`PriorityOrder` 3")                                 # priority
await edit("  (transition `Walk` `Gate` (rule (`self.bAttacking`)))\n", "")            # remove one
```

- `oldString` must match the canonical text of the last read exactly and be unique.
- Removing a state or a conduit: remove every transition that names it **in the same edit**, or the
  edit is refused (`transition Gate -> Attack names 'Gate', which is not a state or conduit`).
- Adding a state is adding its `(state ...)` form and its transitions to the text.
- Each mutation returns the new `revision`; an `Edit` with an old one is refused: `Read` again.

### AnimGraph nodes: slots, cached poses, blends

```
(animgraph `AnimGraph`
  (bind Loco (`StateMachine` :`Machine` `Locomotion`))
  (bind Upper (`Slot` :`Source` Loco :`SlotName` "UpperBody"))
  (bind Saved (`SaveCachedPose` :`Pose` Upper :`CacheName` "Base"))
  (bind Use (`UseCachedPose` :`Cache` "Base"))
  (bind Output (`Root` :`Result` Use)))
```

**A pose output feeds one pose input.** Using the same bind as two pose inputs is refused
(`'Ref' already feeds ByBool :`BlendPose_1`, and a pose output feeds one pose input. Give ... its
own source bind`): write a second source node, or go through a cached pose.

### Driving bones directly — skeletal controls, no state machine

A spinning rotor, a windmill sail, a turret yaw: a pose piped through Modify Bone nodes. Skeletal
controls work in component space, so the chain is always pose → **Local To Component** → one
Modify Bone per bone → **Component To Local** → Output, and nothing inserts the conversions for you.

```
(animgraph `AnimGraph`
  (bind Ref (`LocalRefPose`))
  (bind ToComp (`LocalToComponentSpace` :`LocalPose` Ref))
  (bind Sail (`ModifyBone` :`ComponentPose` ToComp
               :`BoneToModify` (struct :`BoneName` "sails")
               :`RotationMode` BMM_Additive :`RotationSpace` BCS_ComponentSpace
               :`Rotation` (`self.SailRotation`)))
  (bind ToLocal (`ComponentToLocalSpace` :`ComponentPose` Sail))
  (bind Output (`Root` :`Result` ToLocal)))
```

- **Set the mode.** A Modify Bone node's rotation, translation and scale modes all default to
  Ignore: with `:`RotationMode`` left out the Rotation input is wired, the blueprint compiles, and
  nothing moves. `BMM_Additive` and `BMM_Replace` behave the same when the bone is at identity in
  the reference pose.
- The compile result names a bone that is not in the skeleton
  (`Warning: Transform (Modify) Bone - Bone: sails - Bone sails not found in Skeleton`): read it.

### Continuous motion without an animation asset

Put the accumulator in the Animation Blueprint's **EventGraph** on `Event Blueprint Update
Animation` (its `DeltaTimeX` pin), write a float, and convert it to the Rotator the Modify Bone
reads. That graph is an ordinary Blueprint graph: build it with `BlueprintToolsets.BlueprintToolset`
or `BlueprintDslToolset` (the `blueprint-graphs` skill).

```
DeltaTimeX ─┐
            ├─ float * float ─ float * float ─┐        (RPM → deg/sec is × 6)
SpinRPM ────┘                    6.0 ─────────┤
                                              ├─ float + float ─→ SET SailAngle
SailAngle (get) ──────────────────────────────┘
SailAngle (get) ─→ MakeRotator(Roll=) ─→ SET SailRotation
```

Blueprint "float" is a double in UE5: the maths nodes are `KismetMathLibrary.Multiply_DoubleDouble`
and `KismetMathLibrary.Add_DoubleDouble`; `KismetMathLibrary.MakeRotator` has pins `Roll`, `Pitch`,
`Yaw`. Find the exact node reference with `BlueprintToolset.FindNodeReferences` before creating one.

Verify it is running rather than trusting the compile: in PIE read the variable off the live
instance, twice, in **separate** `execute_python` calls (see the pie-testing skill — Python blocks
the game thread, so a sampling loop inside one call returns the same value every time).

```python
comp = actor.get_components_by_class(unreal.SkeletalMeshComponent)[0]
ai = comp.get_anim_instance()
print(ai.get_editor_property("SailAngle"), comp.get_socket_rotation("sails").roll)
```

### Inspect an Animation Blueprint

```python
import unreal
abp = "/Game/Characters/ABP_Character"
if unreal.AnimGraphService.is_anim_blueprint(abp):
    text = (await call_tool("AnimBlueprintToolset.AnimBlueprintDslToolset.Read", assetPath=abp))["dsl"]
    skeleton = unreal.AnimGraphService.get_skeleton(abp)            # "" when none
    preview  = unreal.AnimGraphService.get_preview_mesh(abp)        # "" when none is set
    clips = [(s.sequence_name, s.sequence_path, s.used_in_graph)
             for s in unreal.AnimGraphService.get_used_anim_sequences(abp)]
```

The DSL text is the structure: every `(statemachine ...)` form is a machine, with its `(entry ...)`,
states, conduits and transitions and each rule spelled out. Read one machine with
`scope="Locomotion"`.

`get_skeleton` and `get_preview_mesh` stay because the engine's `ObjectToolset.GetProperties` on a
Blueprint reference reads the class default object, which has neither property.

### Open something in the editor

```python
BT = "BlueprintToolsets.BlueprintToolset."
abp_ref = {"refPath": "/Game/Characters/ABP_Character.ABP_Character"}

graph = await call_tool(BT + "GetGraph", blueprint=abp_ref, graphName="Idle")     # AnimGraph, a machine, a state
await call_tool("EditorToolset.EditorAppToolset.ShowObject", object=graph)        # opens the editor on it

# A transition's rule graph: every one is named "Transition", so GetGraph cannot pick one.
unreal.AnimGraphService.open_transition("/Game/Characters/ABP_Character", "Locomotion", "Idle", "Walk")
```

`BlueprintToolset.ListGraphs` returns every graph of the blueprint as a reference whose path shows
where it sits (`...:AnimGraph.AnimGraphNode_X.Locomotion.AnimStateNode_0.Idle`): use it when two
machines each have a state of the same name. `ShowObject` also takes a node reference
(`BlueprintToolset.FindNodes`) and selects the node.

## Data structures

`AnimStateMachineValidationResult` (from `validate_state_machine`): `is_valid` (bool), `state_count`,
`transition_count`, `errors` (blocking: inert transitions, no entry state), `warnings`
(unreachable states, states with no animation).

`AnimSequenceUsageInfo` (from `get_used_anim_sequences`): `sequence_path`, `sequence_name`,
`used_in_graph`, `used_by_node`.

Bool fields drop the C++ `b` prefix in Python (`is_valid`, not `b_is_valid`).

## Removed tools and their replacements

| Removed `AnimGraphService` tool | Now |
|---|---|
| `add_state_machine`, `add_state`, `add_conduit`, `add_transition`, `remove_state`, `remove_transition`, `build_state_machine` | DSL `Write` / `Edit` of the `(statemachine ...)` form |
| `set_entry_state` | `(entry `Name`)` |
| `set_transition_priority`, `set_transition_blend` | `:`PriorityOrder``, `:`CrossfadeDuration``, `:`BlendMode`` on the transition |
| `set_transition_rule_from_bool`, `set_transition_rule_comparison` | `(rule (`self.bFlag`))`, `(rule (not (`self.bFlag`)))`, `(rule (> (`self.Speed`) 10.0))` |
| `set_transition_rule_automatic` | `:`bAutomaticRuleBasedOnSequencePlayerInState` true`, `:`AutomaticRuleTriggerTime`` |
| `clear_transition_rule` | `(rule false)` |
| `set_state_animation`, `set_sequence_player_asset`, `set_blend_space_asset`, `get_node_animation_asset` | the `:`Sequence`` / `:`BlendSpace`` property of the player node |
| `add_sequence_player`, `add_blend_space_player`, `add_slot_node`, `add_modify_bone_node`, `add_blend_by_bool`, `add_blend_by_int`, `add_layered_blend`, `add_save_cached_pose`, `add_use_cached_pose`, `add_two_bone_ik_node` | a `(bind ...)` of that node type |
| `connect_anim_nodes`, `connect_to_output_pose`, `disconnect_anim_node`, `get_output_pose_node_id` | a pose input names its source bind; the output is the `Root` node's `:`Result`` |
| `list_graphs`, `list_state_machines`, `list_states_in_machine`, `get_state_transitions`, `get_state_machine_info`, `get_state_info` | DSL `Read` (whole asset or a `scope`); `BlueprintToolset.ListGraphs` for graph references |
| `open_anim_graph`, `open_anim_state`, `focus_node` | `BlueprintToolset.GetGraph` / `FindNodes`, then `EditorAppToolset.ShowObject` |

## Sample scripts (run via `execute_python`)

- **`scripts/build_state_machine.txt`** — add variables, write a two-state machine with the engine's
  DSL, compile, lint.

## Reference pages

Open these with the paths below; UE rewrites them to absolute paths when it serves this skill.

- [scripts/build_state_machine.txt](scripts/build_state_machine.txt) - runnable sample
