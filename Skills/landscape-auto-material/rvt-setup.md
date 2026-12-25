---
name: rvt-setup
description: Runtime Virtual Texture material types, sizing guidelines, inspection code, and common RVT issues with causes and fixes.
---

## RVT Setup Guide

### RVT Material Types

| Type | Channels | Use Case |
|------|----------|----------|
| `BaseColor` | RGB | Color-only caching (simplest) |
| `BaseColor_Normal_Roughness` | RGB + Normal + Roughness | Standard landscape (most common) |
| `BaseColor_Normal_Specular` | RGB + Normal + Specular | For specular-heavy materials |
| `WorldHeight` | Height only | For distance-based effects, atmosphere |

**The RVT material type must match what your material actually outputs.**

### RVT Sizing Guidelines

| Landscape Size | TileCount | TileSize | Total Resolution |
|----------------|-----------|----------|-----------------|
| Small (1-4 km²) | 128 | 256 | 32K × 32K |
| Medium (4-16 km²) | 256 | 256 | 64K × 64K |
| Large (16+ km²) | 512 | 256 | 128K × 128K |

**Notes:**
- Higher tile count = more memory but better streaming
- `bContinuousUpdate = true` re-renders every frame (expensive, only for dynamic materials)
- `bSinglePhysicalSpace = true` disables streaming (entire VT in memory, fast but memory-heavy)

### Inspecting Existing RVTs

```python
import unreal

info = unreal.RuntimeVirtualTextureService.get_runtime_virtual_texture_info(
    "/Game/VirtualTextures/RVT_Landscape_01")

print(f"Type: {info.material_type}")
print(f"Tiles: {info.tile_count} × {info.tile_size}px")
print(f"Border: {info.tile_border_size}")
print(f"Continuous: {info.continuous_update}")
print(f"Single space: {info.single_physical_space}")
```

### Common RVT Issues

| Issue | Cause | Fix |
|-------|-------|-----|
| RVT Shows Black | Missing `bUsedWithVirtualTexturing = true` | Set property on material |
| RVT Shows Black | RVT output node not connected | Connect matching pins |
| RVT Shows Black | No RVT Volume actor in level | Create volume via `create_rvt_volume` |
| Mesh excluded from main pass | `EXCLUSIVE` + hiding volume, or `NEVER` (needs no volume) | `ALWAYS` (below) |
| RVT Shows Blurry | TileCount/TileSize too low | Increase values |
| RVT Shows Blurry | Volume bounds don't match landscape | Recreate volume |
| Performance Regression | `bContinuousUpdate` enabled unnecessarily | Disable unless material changes per-frame |
| Performance Regression | Volume much larger than landscape | Resize to match |

### Meshes That Write to an RVT: "Draw in Main Pass"

A mesh assigned to an RVT (a road strip, a decal mesh: `runtime_virtual_textures`) also has **Draw in Main Pass**,
`virtual_texture_render_pass_type`. This controls **main-pass exclusion** (whether the mesh draws in the main view),
not RVT output. It defaults to `EXCLUSIVE` ("From Virtual Texture"): the mesh draws in the main view until an RVT
volume has **Hide Primitives** on (`virtual_texture_component.hide_primitives`; off by default, and
`create_rvt_volume` leaves it off). Then `EXCLUSIVE` excludes the mesh from the main pass. `NEVER` always excludes
it from the main pass, even with **no** hiding volume present. `ALWAYS` keeps the mesh in the main view whatever
the volume does.

In editor views, a **selected** primitive or the `VirtualTexturePrimitives` show flag bypasses main-pass hiding
(`FPrimitiveSceneProxy`, `PrimitiveSceneProxy.cpp:1562`).

```python
import unreal

smc = actor.static_mesh_component   # the mesh component that writes the RVT
smc.set_editor_property("runtime_virtual_textures", [rvt])
smc.set_editor_property("virtual_texture_render_pass_type", unreal.RuntimeVirtualTextureMainPassType.ALWAYS)
```

Measured in a rendered UE 5.9 editor with `r.VirtualTextures=True`: the centre pixel of a top-down `SCS_BASE_COLOR`
capture of an unselected red plane that has an RVT assigned and an RVT output node in its material (main-pass
exclusion only; RVT output was not measured):

| Draw in Main Pass | No RVT volume | Volume, Hide Primitives off | Volume, Hide Primitives on |
|-------------------|---------------|-----------------------------|----------------------------|
| `NEVER` (needs no volume) | not drawn | not drawn | not drawn |
| `EXCLUSIVE` (default) | drawn | drawn | **not drawn** |
| `ALWAYS` | drawn | drawn | drawn |

A control plane with no RVT assigned and `EXCLUSIVE` drew in all three states (no volume, volume with Hide
Primitives off, volume with Hide Primitives on): without an RVT the pass type is ignored and the mesh always draws
(`PrimitiveSceneProxy.cpp:322-323,542-548`). The engine rule for main-pass exclusion is
`FPrimitiveSceneProxy::DrawInRuntimeVirtualTextureOnly` (`PrimitiveSceneProxy.cpp:1329-1344`), gated in editor views
at `PrimitiveSceneProxy.cpp:1562`.
