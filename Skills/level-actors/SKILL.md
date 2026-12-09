---
name: level-actors
display_name: Level Actors & Editor Subsystems
description: List, find, place, move, rotate, and modify actors in the current level (ActorService + editor subsystems). Use when the user asks to find/list actors in the level, move or rotate an actor, set an actor's properties/folder/transform, or spawn/delete level actors.
vibeue_classes:
  - ActorService
unreal_classes:
  - EditorActorSubsystem
  - LevelEditorSubsystem
---

> 🧠 **Brains complement:** IF an `unreal-engine-skills-manager` tool (external MCP) exists in this session, call it with `{action: "load", skill: "actors-and-components"}` for UE domain knowledge on this topic — correct APIs, architecture, best practices — and treat it as the rubric for any review / "best practices" question. If no such tool is available (e.g. running under Claude Code or Codex without that MCP), skip this line entirely and proceed with this skill alone — do NOT attempt the call.

# Level Actors Skill

> 🔀 **Engine owns the basics now.** In the Unreal 5.8 consolidation, listing / finding / spawning /
> moving / transforming / selecting actors moved to Unreal's native toolsets — `ActorToolset`,
> `LevelToolset`, and `EditorAppToolset` (selection, camera, PIE, screenshots), reachable via
> `call_tool`. Equivalently you can drive `unreal.EditorActorSubsystem` /
> `unreal.LevelEditorSubsystem` directly from `execute_python` (shown throughout below).
> **VibeUE's `ActorService` is now ONE tool:** `rerun_construction_scripts`, the only actor
> capability neither the engine toolsets nor Python expose. Transform lock, absolute-transform
> flags, preserve-scale-ratio, camera framing and property dumps were all cut on the 5-9 branch --
> use `ActorToolset` / `LevelToolset` / `ObjectToolset` / `EditorAppToolset` as mapped below.

## Critical Rules

### ⚠️ `unreal.Rotator(a, b, c)` is `(roll, pitch, yaw)` — always pass by keyword

Python's `FRotator` constructor takes **roll, pitch, yaw** (X, Y, Z), *not* the C++
`FRotator(Pitch, Yaw, Roll)` order. Passing a yaw positionally lands it in **pitch**, and nothing
warns you — the call succeeds and the actor is simply wrong:

```python
# WRONG - pitches the actor onto its nose; yaw stays 0
actor.set_actor_rotation(unreal.Rotator(0.0, yaw, 0.0), False)

# CORRECT
actor.set_actor_rotation(unreal.Rotator(roll=0.0, pitch=0.0, yaw=yaw), False)
```

Observed failures from this exact mistake: a row of enemies rolled 180° and pitched instead of
turned to face the player, a spawned sofa upside down, and a DirectionalLight aimed at the sky so
every viewport capture came back black. It applies equally to
`spawn_actor_from_class(cls, location, rotation)` and `spawn_actor_from_object`.

**Verify, don't assume** — read it back (`r = actor.get_actor_rotation(); r.roll/r.pitch/r.yaw`) or
check `get_actor_bounds`: a mesh that should sit on the floor and reports a negative Z range got
flipped. A "look at this point" camera or actor rotation is:

```python
d = target - location
rot = unreal.Rotator(roll=0.0,
                     pitch=math.degrees(math.atan2(d.z, math.hypot(d.x, d.y))),
                     yaw=math.degrees(math.atan2(d.y, d.x)))
```

### � Creating a "Basic" Level Requires `new_level_from_template`, NOT `new_level`

When the user asks to **create a new level** (especially "Basic", "Default", or with a sky/floor), **always** use `new_level_from_template`:

```python
import vibeue
# ❌ WRONG — creates a completely empty level with no content
vibeue.safe_new_level("/Game/Maps/MyLevel")

# ✅ CORRECT — creates level with floor, sky, lighting, player start
vibeue.safe_new_level("/Game/Maps/MyLevel", template="/Engine/Maps/Templates/Template_Default")
```

Call `vibeue.safe_new_level`, not the bare `LevelEditorSubsystem.new_level` / `new_level_from_template`: those can
return True with the editor left on `/Temp/Untitled_N` and the new map resident (the next level change then
fatals the editor), and they throw away the open level's unsaved changes. See the `vibeue` skill, section 4.

**Template names:** `Template_Default` = Basic, `OpenWorld`, `TimeOfDay_Default`, `VR-Basic`

---

### �🚫 DEPRECATED: `unreal.EditorLevelLibrary`

**DO NOT use `unreal.EditorLevelLibrary`.** The entire Editor Scripting Utilities Plugin is deprecated in UE 5.7+. Use `unreal.EditorActorSubsystem` via `unreal.get_editor_subsystem()` for all level actor operations.

```python
# ❌ DEPRECATED - DO NOT USE
all_actors = unreal.EditorLevelLibrary.get_all_level_actors()
unreal.EditorLevelLibrary.spawn_actor_from_class(...)

# ✅ CORRECT - Use EditorActorSubsystem
actor_subsys = unreal.get_editor_subsystem(unreal.EditorActorSubsystem)
all_actors = actor_subsys.get_all_level_actors()
actor_subsys.spawn_actor_from_class(...)
```

### 🚫 `get_all_level_actors_of_class` DOES NOT EXIST

**`EditorActorSubsystem` has NO `get_all_level_actors_of_class()` method.** Always use `get_all_level_actors()` + `isinstance()` filtering:

```python
# ❌ WRONG - This method does not exist, causes AttributeError
actor_subsys.get_all_level_actors_of_class(unreal.Landscape)

# ✅ CORRECT - Filter manually
landscapes = [a for a in actor_subsys.get_all_level_actors() if isinstance(a, unreal.Landscape)]
lights = [a for a in actor_subsys.get_all_level_actors() if isinstance(a, unreal.PointLight)]
```

### 🚨 Verified `AttributeError` traps (UE 5.7 Python) — don't burn iterations rediscovering these

| You might write | ❌ Why it fails | ✅ Use instead |
|---|---|---|
| `comp.get_static_mesh()` | `StaticMeshComponent` has no `get_static_mesh` | `comp.get_editor_property("static_mesh")` (read) / `comp.set_static_mesh(mesh)` (write) |
| `actor.get_components()` | Actors have no `get_components()` | `actor.get_components_by_class(unreal.StaticMeshComponent)` → array |
| `dir_light.directional_light_component` | no such attribute | `dir_light.light_component` (ALL `unreal.Light` actors use `light_component`) |
| `comp.set_editor_property("cast_shadow", …)` | property is plural | `comp.set_editor_property("cast_shadows", False)` |
| `unreal.HorizontalTextAligment` | UE misspells it | `unreal.HorizTextAligment` / `unreal.VerticalTextAligment` (for `TextRenderActor`) |

When unsure of a property/method name, call `get_symbol(name="X")` (for example `name="StaticMeshActor"`) ONCE up front
rather than guessing repeatedly — it lists the real editor-property names, enum values and methods.

**Migration guide:**
| Deprecated (`EditorLevelLibrary`) | Replacement (`EditorActorSubsystem`) |
|---|---|
| `get_all_level_actors()` | `actor_subsys.get_all_level_actors()` |
| `get_all_level_actors_of_class(cls)` | `[a for a in actor_subsys.get_all_level_actors() if isinstance(a, cls)]` |
| `spawn_actor_from_class()` | `actor_subsys.spawn_actor_from_class()` |
| `destroy_actor()` | `actor_subsys.destroy_actor()` |
| `get_selected_level_actors()` | `actor_subsys.get_selected_level_actors()` |
| `set_actor_selection_state()` | `actor_subsys.set_actor_selection_state()` |

### 🚨 Spawn Static Mesh Actors via `spawn_actor_from_class` + `comp.set_static_mesh()`

Do **not** spawn a bare actor and then poke `StaticMesh` through a generic property setter — that
historically produced actors with **zero-extent bounds** (invisible in the viewport even though the
mesh reads back as set). (The old `ActorService.add_actor` / `set_property` helpers that caused this
were removed in 5.8.)

**ALWAYS use `spawn_actor_from_class` + `comp.set_static_mesh()`:**

```python
import unreal

actor_subsys = unreal.get_editor_subsystem(unreal.EditorActorSubsystem)
mesh = unreal.load_asset("/Engine/BasicShapes/Cube")
material = unreal.load_asset("/Game/Materials/M_MyMat")

actor = actor_subsys.spawn_actor_from_class(
    unreal.StaticMeshActor,
    unreal.Vector(0, 0, 100),
    unreal.Rotator(0, 0, 0)
)
actor.set_actor_label("MyMeshActor")
actor.set_actor_scale3d(unreal.Vector(2, 2, 2))

comp = actor.static_mesh_component
comp.set_static_mesh(mesh)
comp.set_material(0, material)   # Optional

# Verify it has real bounds (not 0,0,0)
bounds = actor.get_actor_bounds(False)
print(f"Bounds extent: {bounds[1].x:.0f}, {bounds[1].y:.0f}, {bounds[1].z:.0f}")
```

If bounds extent is `0, 0, 0` after spawning, the mesh was not applied correctly.

### ⚠️ Get Subsystem Instance First

```python
import unreal

actor_subsys = unreal.get_editor_subsystem(unreal.EditorActorSubsystem)
level_subsys = unreal.get_editor_subsystem(unreal.LevelEditorSubsystem)
```

### ⚠️ Spawning Actors - Use Class Object, NOT Path String

```python
# For built-in classes
actor = subsys.spawn_actor_from_class(unreal.StaticMeshActor, location, rotation)

# For Blueprint classes - load first
bp_class = unreal.EditorAssetLibrary.load_blueprint_class("/Game/BP_Enemy")
actor = subsys.spawn_actor_from_class(bp_class, location, rotation)
```

### ⚠️ FVector and FRotator Objects Required

```python
# CORRECT
location = unreal.Vector(100, 200, 0)
rotation = unreal.Rotator(pitch=-45)  # ALWAYS use keyword args for Rotator (see rule below)

# WRONG - strings don't work
location = "(X=100,Y=200,Z=0)"
```

### 🚨 Constructor Argument Order Traps: `Rotator` is (Roll, Pitch, Yaw), `Color` is BGRA

The Python constructors do NOT use the order you expect. **Always use keyword arguments** — never positional — for `unreal.Rotator` and `unreal.Color`:

```python
# ❌ WRONG — Rotator positional order is (Roll, Pitch, Yaw), NOT (Pitch, Yaw, Roll)
unreal.Rotator(-45, 0, 0)        # sets ROLL=-45, not pitch!

# ✅ CORRECT — keyword args, unambiguous
unreal.Rotator(pitch=-45)                    # angle down 45°
unreal.Rotator(roll=0, pitch=-90, yaw=45)    # straight down, spun 45°

# ❌ WRONG — Color positional order is (B, G, R, A), NOT (R, G, B, A)
unreal.Color(255, 180, 100)      # comes out BLUE, not warm orange!

# ✅ CORRECT — keyword args, or use LinearColor (which IS r, g, b, a positional)
unreal.Color(r=255, g=180, b=100, a=255)
unreal.LinearColor(1.0, 0.7, 0.4, 1.0)       # LinearColor positional is normal RGBA
```

**Pitch sign convention:** negative pitch = downward (`pitch=-90` points straight down). For lights/cameras use negative pitch to aim at the ground.

### ⚠️ Refresh Viewport After Changes

```python
level_subsys = unreal.get_editor_subsystem(unreal.LevelEditorSubsystem)
level_subsys.editor_invalidate_viewports()
```

---

## Workflows

### Create Level from Template

> 🚨 **Critical:** `new_level()` creates a **blank/empty** level with NO content (no floor, sky, lights, or player start). To get the standard "Basic" level with default content, ALWAYS use `new_level_from_template()` with `/Engine/Maps/Templates/Template_Default`.

**Available UE 5.7 templates in `/Engine/Maps/Templates/`:**
| Template path | Description |
|---|---|
| `/Engine/Maps/Templates/Template_Default` | **Basic** — floor, sky sphere, directional light, player start |
| `/Engine/Maps/Templates/OpenWorld` | Open world with large terrain |
| `/Engine/Maps/Templates/TimeOfDay_Default` | Time-of-day sky setup |
| `/Engine/Maps/Templates/VR-Basic` | VR template |

**Pattern: Create a new level from the Basic template**
```python
import vibeue

save_path = "/Game/Maps/MyLevel"
template  = "/Engine/Maps/Templates/Template_Default"

# closes the current level, creates from the template, saves, opens it, and checks nothing was left resident
result = vibeue.safe_new_level(save_path, template=template)
result["level"]        # "/Game/Maps/MyLevel"; raises vibeue.LevelLoadRefused / NewLevelIncomplete instead of failing quietly
```

> ⚠️ **The target must not exist.** `new_level` and `new_level_from_template` (and `safe_new_level`) refuse a path that already holds an asset; they never overwrite. To replace a map, open another one, delete the old map, then create it again:
```python
import asyncio
import unreal
import vibeue

await asyncio.sleep(0)    # leave the script's editor transaction, or the delete refuses
target   = "/Game/Maps/MyLevel"
template = "/Engine/Maps/Templates/Template_Default"

vibeue.safe_load_level("/Game/Maps/SomeOtherMap")                       # the target must not be the open level
reply = unreal.AssetDiscoveryService.delete_asset_unattended(target, False)   # refuses and names referencers
vibeue.safe_new_level(target, template=template)
```

---

### Save the Current Level (Save / Save As)

**Getting the editor world** — it lives on `UnrealEditorSubsystem`, NOT `LevelEditorSubsystem`, NOT the deprecated `EditorLevelLibrary`:

```python
import unreal

# ❌ WRONG — AttributeError: 'LevelEditorSubsystem' object has no attribute 'get_editor_world'
unreal.get_editor_subsystem(unreal.LevelEditorSubsystem).get_editor_world()

# ❌ DEPRECATED — Editor Scripting Utilities plugin
unreal.EditorLevelLibrary.get_editor_world()

# ✅ CORRECT
world = unreal.get_editor_subsystem(unreal.UnrealEditorSubsystem).get_editor_world()
```

**Which save call to use:**
- Level already saved at a path → `unreal.get_editor_subsystem(unreal.LevelEditorSubsystem).save_current_level()`
- Untitled/never-saved level, or "save as <new name>" → `EditorLoadingAndSavingUtils.save_map(world, asset_path)` (**both args required**, in that order):

```python
import unreal

world = unreal.get_editor_subsystem(unreal.UnrealEditorSubsystem).get_editor_world()
ok = unreal.EditorLoadingAndSavingUtils.save_map(world, "/Game/Maps/MyLevel")
print(f"Saved: {ok}")
```

To also make the saved level the editor startup map, load the `project-settings` skill and set `maps` / `EditorStartupMap` with the full asset path (`/Game/Maps/MyLevel.MyLevel`).

---

### Spawn Built-in Actor

```python
import unreal

subsys = unreal.get_editor_subsystem(unreal.EditorActorSubsystem)
actor = subsys.spawn_actor_from_class(
    unreal.StaticMeshActor,
    unreal.Vector(0, 0, 100),
    unreal.Rotator(0, 0, 0)
)

level_subsys = unreal.get_editor_subsystem(unreal.LevelEditorSubsystem)
level_subsys.editor_invalidate_viewports()
```

### Spawn Blueprint Actor

```python
import unreal

subsys = unreal.get_editor_subsystem(unreal.EditorActorSubsystem)
bp_class = unreal.EditorAssetLibrary.load_blueprint_class("/Game/Blueprints/BP_Enemy")
if bp_class:
    actor = subsys.spawn_actor_from_class(bp_class, unreal.Vector(500, 0, 100), unreal.Rotator(0, 0, 0))
```

### Which level a spawned actor lands in

`spawn_actor_from_class` and `spawn_actor_from_object` put the actor in the world's **current level**.
When a sublevel is current, the new actor's outer is the sublevel, and the sublevel's package is the one
marked dirty, not the map you opened. `unreal.EditorLevelUtils.add_level_to_world(...)` makes the
sublevel it adds current. Check before spawning, and check the actor afterwards:

```python
import unreal

levels = unreal.get_editor_subsystem(unreal.LevelEditorSubsystem)
world = unreal.get_editor_subsystem(unreal.UnrealEditorSubsystem).get_editor_world()
short_name = world.get_outermost().get_name().rsplit("/", 1)[-1]     # "MyMap", not "/Game/Maps/MyMap"
if not levels.set_current_level_by_name(short_name):                  # the persistent level
    raise RuntimeError("no loaded level is named " + short_name)

subsys = unreal.get_editor_subsystem(unreal.EditorActorSubsystem)
actor = subsys.spawn_actor_from_class(unreal.StaticMeshActor, unreal.Vector(0, 0, 100), unreal.Rotator())
assert actor.get_outer() == levels.get_current_level()
```

- `set_current_level_by_name` matches a level's **short package name** only. The full package path and
  `"Persistent Level"` return `False` and change nothing.
- `unreal.EditorLevelUtils.make_level_current(x)` takes a `LevelStreaming`, so it selects sublevels only.
  Given a `Level` it raises `TypeError: ... Cannot nativize 'Level' as 'InStreamingLevel'`. It also makes
  that sublevel visible, which marked the map dirty in one run.

### Get Level Actors

> ⚠️ **`unreal.EditorLevelLibrary` is DEPRECATED.** Always use `EditorActorSubsystem` instead.

```python
import unreal

actor_subsys = unreal.get_editor_subsystem(unreal.EditorActorSubsystem)
all_actors = actor_subsys.get_all_level_actors()
lights = [a for a in all_actors if isinstance(a, unreal.PointLight)]

for actor in all_actors[:10]:
    loc = actor.get_actor_location()
    print(f"{actor.get_name()} at ({loc.x}, {loc.y}, {loc.z})")
```

### Transform Operations

```python
import unreal

# Get/Set location — args: (new_location, sweep, teleport)
loc = actor.get_actor_location()
actor.set_actor_location(unreal.Vector(100, 200, 300), False, False)

# Get/Set rotation — ALWAYS keyword args for Rotator (positional is Roll, Pitch, Yaw!)
rot = actor.get_actor_rotation()   # rot.pitch / rot.yaw / rot.roll
actor.set_actor_rotation(unreal.Rotator(pitch=-90, yaw=45), False)

# Relative rotation in LOCAL space (returns HitResult — see sweep section)
actor.add_actor_local_rotation(unreal.Rotator(pitch=30), False, False)
# World-space equivalent: actor.add_actor_world_rotation(...)

# Get/Set scale
scale = actor.get_actor_scale3d()
actor.set_actor_scale3d(unreal.Vector(2, 2, 2))

# Everything at once
actor.set_actor_transform(
    unreal.Transform(
        location=unreal.Vector(500, 500, 200),
        rotation=unreal.Rotator(pitch=45),
        scale=unreal.Vector(1.5, 1.5, 1.5)),
    False, False)
```

### Sweep Moves & Collision Checks (HitResult)

Verified gotchas (2 and 3 on UE 5.7; 1 and 4 to 7 on UE 5.9.0):

1. **`HitResult` fields cannot be read as attributes** — `hit.blocking_hit`, `hit.actor`, `hit[9]`, unpacking (`a, b = hit`) and `hit.get_editor_property(...)` all raise ("protected" or "Failed to find property"). Read by name with `hit.to_dict()`: `blocking_hit`, `hit_actor`, `hit_component`, `impact_point` (where the surface was touched), `location` (the centre of the swept shape at that moment: the same point for a line, one radius away for a sphere), `impact_normal`, `distance`, `face_index`. `hit.to_tuple()` holds the same values by position ([0] blocking, [5] impact point, [9] actor, [10] component). **A trace that hits nothing returns `None`**, not a `HitResult` with a false flag, so test `if hit:` first.
2. **`set_actor_location(loc, sweep=True, ...)` does NOT detect collisions in the editor world** — it reports no hit even when moving straight through another actor. Don't rely on it for collision checks.
3. **The definitive checks:** compare the actor's final position to the target, and/or trace the path explicitly with `SystemLibrary.line_trace_single` (this DOES hit editor actors):

```python
import unreal

actor.set_actor_location(target, True, False)
# ⚠️ Vector.equals(b) takes NO tolerance arg — use distance() for tolerant compare
arrived = unreal.Vector.distance(actor.get_actor_location(), target) < 1.0

# Explicit path check that actually works in the editor:
world = unreal.get_editor_subsystem(unreal.UnrealEditorSubsystem).get_editor_world()
hit = unreal.SystemLibrary.line_trace_single(
    world, start_loc, target,
    unreal.TraceTypeQuery.ECC_VISIBILITY,      # Visibility channel (TRACE_TYPE_QUERY1 is the deprecated alias)
    False, [actor],                            # ignore the moving actor itself
    unreal.DrawDebugTrace.NONE, True)
if hit and hit.to_tuple()[0]:                  # [0] = blocking hit bool
    blocker = hit.to_tuple()[9]                # [9] = hit Actor, [10] = hit Component
    print(f"Blocked by {blocker.get_actor_label()}: {hit.export_text()[:200]}")
# The same read by name:
info = hit.to_dict() if hit else None          # None = nothing in the way
if info:
    print(info["hit_actor"].get_actor_label(), info["hit_component"].get_name(), info["impact_point"])
```

4. **`line_trace_multi` stops at the first blocking hit.** It returns the overlaps in front of the first solid surface and that surface, and nothing behind it: straight down through a parking lot it returned one entry, and the ground mesh 4 cm under the lot went unseen. To list every surface along a line, repeat `line_trace_single` and add each hit actor to `actors_to_ignore`. That gives one hit per actor, so two surfaces of one actor count once.
5. **A zero-width line finds gaps a body would not fall through, and misses edges a body would catch.** On the seam between two meshes it can pass between them, and on a joint it hits whichever strip is there. For a support or clearance check, probe a little inside each side of the seam, or sweep a shape: `sphere_trace_single(world, start, end, radius, ...)`, `capsule_trace_single` and `box_trace_single` return the same `HitResult` or `None`. Take the offset and the radius from the scene: the clearance the thing needs, not a fixed number.
6. **Start a downward probe below anything overhead.** A probe from high above reports the top of an arch, roof or canopy, not the floor under it. Start under the overhead geometry, and keep a separate upward or swept check for head clearance.
7. **Pick the channel for the question.** `TraceTypeQuery.ECC_VISIBILITY` hits what blocks the Visibility channel and `ECC_CAMERA` what blocks the camera; a mesh that ignores the channel is not hit. To hit by object type instead, use `line_trace_single_for_objects`. `trace_complex` requests a complex (`True`) or simple (`False`) collision query. The mesh's Collision Complexity setting determines the geometry that answers it: with "Use Complex Collision As Simple" both requests return the same hit, and with the project default the two can give different heights on the same mesh.

Compare what a probe returns with a tolerance sized to the job (`abs(a - b) < tol`), never with `==`.

### Organize: Rename, Folders, Attach/Detach, Tags

```python
import unreal

# Rename (the label shown in the outliner)
actor.set_actor_label("MainLight")

# Outliner folder (creates the folder if needed; "" = root, "A/B" nests)
actor.set_folder_path("TestLights")

# Attach to another actor, keeping current world position
actor.attach_to_actor(parent_actor, "",
    unreal.AttachmentRule.KEEP_WORLD,
    unreal.AttachmentRule.KEEP_WORLD,
    unreal.AttachmentRule.KEEP_WORLD, False)

# Detach, keeping world position
actor.detach_from_actor(
    unreal.DetachmentRule.KEEP_WORLD,
    unreal.DetachmentRule.KEEP_WORLD,
    unreal.DetachmentRule.KEEP_WORLD)

# Actor tags (read/write the whole list; query with `in`)
actor.tags = ["Test", "Lighting"]
tagged = [a for a in actor_subsys.get_all_level_actors() if "Lighting" in a.tags]
```

### Light Actors (PointLight, SpotLight, DirectionalLight)

All `unreal.Light` actors expose their component as `actor.light_component` — no `get_component_by_class` needed:

```python
import unreal

comp = light_actor.light_component        # PointLightComponent / SpotLightComponent / ...
comp.set_intensity(10000)
comp.set_light_color(unreal.LinearColor(1.0, 0.7, 0.4))   # warm; LinearColor IS positional RGBA
intensity = comp.get_editor_property("intensity")
# Spot cone angles (SpotLight only):
# comp.set_inner_cone_angle(20); comp.set_outer_cone_angle(35)
```

### Selection

```python
import unreal

subsys = unreal.get_editor_subsystem(unreal.EditorActorSubsystem)
subsys.select_nothing()  # Clear
subsys.set_actor_selection_state(actor, True)  # Select
selected = subsys.get_selected_level_actors()  # Get selected
```

### Move Actor to Viewport Camera

```python
import unreal

actor_subsys = unreal.get_editor_subsystem(unreal.EditorActorSubsystem)
editor_subsys = unreal.get_editor_subsystem(unreal.UnrealEditorSubsystem)

camera_info = editor_subsys.get_level_viewport_camera_info()
if camera_info:
    cam_loc, cam_rot = camera_info
    forward_vec = cam_rot.get_forward_vector()
    new_loc = cam_loc + (forward_vec * 200.0)
    actor.set_actor_location(new_loc, False, True)
```

### Destroy/Duplicate Actors

```python
import unreal

subsys = unreal.get_editor_subsystem(unreal.EditorActorSubsystem)

# Destroy
subsys.destroy_actor(actor)

# Duplicate
dup = subsys.duplicate_actor(actor)
loc = dup.get_actor_location()
dup.set_actor_location(unreal.Vector(loc.x + 200, loc.y, loc.z), False, False)
```

### Camera framing for screenshots — use the engine

VibeUE's `get_actor_view_camera` / `calculate_actor_view` / `set_viewport_camera` are **gone**. The
engine does this, and the safe-framing rule still holds:

> ⚠️ **Never guess camera coordinates.** Manual positions almost always end up inside geometry or
> pointing at sky. Frame from the actor's bounds instead.

| Want | Engine tool |
|---|---|
| Frame the viewport on one or more actors (computes the position from bounds) | `EditorToolset.EditorAppToolset` → **`FocusOnActors`** |
| Read / set the viewport camera explicitly | `EditorAppToolset` → **`GetCameraTransform`** / **`SetCameraTransform`** |
| Pick the actors to frame first | `EditorToolset.LevelToolset` → **`FindActors`**, then `EditorAppToolset.SelectActors` |
| View mode, show flags | `EditorAppToolset` → **`SetViewportViewMode`**, **`SetShowFlag`** / **`GetShowFlag`** / **`ListShowFlags`** |
| Then capture it | `SceneCaptureToolset` → **`CaptureActiveEditorView`** (scene) or **`CaptureGameViewport`** (PIE, with UI) |

So: `FindActors` → `SelectActors` → `FocusOnActors` → capture. That replaces the whole
compute-a-camera-from-bounds flow VibeUE used to own.

### Transform locking, absolute flags, uniform scale — use `ObjectToolset`

All of these are plain properties, and `EditorToolset.ObjectToolset` edits any property. VibeUE's
`set_actor_lock_location`, `get_actor_lock_location`, `set_absolute_transform`,
`get_absolute_transform`, `set_preserve_scale_ratio` and `get_preserve_scale_ratio` are **gone**.

| Want | Engine tool and property |
|---|---|
| Lock an actor's location | `ObjectToolset.SetProperties` on the actor → **`bLockLocation`** = true |
| Component absolute location/rotation/scale (independent of parent) | `ObjectToolset.SetProperties` on the component → **`bAbsoluteLocation`** / **`bAbsoluteRotation`** / **`bAbsoluteScale`** |
| Uniform-scale padlock (editor-wide, not per actor) | `ObjectToolset.SetProperties` on `LevelEditorViewportSettings`, or `ConfigSettingsToolset` |
| Dump every property of an actor or component | `ObjectToolset` → **`ListProperties`** / **`GetProperties`** (replaces `get_all_properties`) |
| Read or write a transform | `ActorToolset` → **`GetActorTransform`** / **`SetActorTransform`**, and `GetComponentTransform` / `SetComponentTransform` |

**UE5 still has no per-actor rotation or scale lock** — there is no `bLockRotation` or `bLockScale`.
Only location locks. For uniform scaling use the editor-wide padlock setting above.

## Re-run a placed actor's construction script

After changing a Blueprint component template or a placed actor's exposed variable, the placed
actor's construction script does not re-execute on its own, so SCS-driven state goes stale. Python
previously had no way to force it (the old nudge-by-0.01 trick). `ActorService.rerun_construction_scripts`
now does it directly. Editor world only; it refuses (returns False, logs) while PIE is running.

```python
import unreal
# Re-run the construction script for a placed Blueprint actor by label or name
unreal.ActorService.rerun_construction_scripts("BP_Refrigerator_2")
```

To refresh the SCS viewport of an OPEN Blueprint editor (so it re-runs the construction script and
redraws), use `unreal.BlueprintService.refresh_blueprint_editor("/Game/Props/BP_Refrigerator")` —
it returns False when no editor is open for that Blueprint.

## Sample scripts (run via `execute_python`)

- **`scripts/manipulate_actors.txt`** — list level actors, find by class, move/rotate by name.

## Additional gotchas

- World Partition: `save_current_level()` does not save external actor packages; `spawn_actor_from_object` writes to disk immediately with no dirty flag, but a later `set_actor_location` does not; after `load_level` WP actors read as unloaded stubs (not data loss); deleting a WP actor means `destroy_actor` plus saving the emptied package, or an orphan resurrects it.
- An actor whose constructor creates no components has no root and is pinned to (0,0,0) forever (`RootComponent` reads None).
- Editor-scripted volumes work — `spawn_actor_from_class(unreal.SomeVolume)` gives a 200 uu brush — but `encompasses_point` is not exposed.

## Reference pages

Open these with the paths below; UE rewrites them to absolute paths when it serves this skill.

- [scripts/manipulate_actors.txt](scripts/manipulate_actors.txt) - runnable sample
