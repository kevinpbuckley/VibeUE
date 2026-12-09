# Static mesh geometry from Python: Geometry Script, `DynamicMesh`, `StaticMeshDescription`

Read this before a script reads or edits a mesh's vertices and triangles. Every name and return shape
below was read from a UE 5.9.0 editor (5.9.0-60738873, 2026-12-07) on `/Engine/BasicShapes/Cube` and a
`DynamicMesh` box. They are the shapes agents guessed wrong, in the order the guesses failed.

## Class names: look, do not guess

`dir(unreal)` has 49 `GeometryScript_*` classes on 5.9.0. Guesses that do not exist, and the real name:

| Guess | Real |
|---|---|
| `GeometryScript_MeshUVs` | `GeometryScript_UVs` |
| `GeometryScript_MeshBasicEdit` | methods on the `unreal.DynamicMesh` object itself (`add_vertex_to_mesh`, `set_vertex_position`, `add_triangle_to_mesh`, `delete_triangle_from_mesh`, ...), or `GeometryScript_MeshEdits` |
| `GeometryScript_MeshMaterialEdits` | `GeometryScript_Materials` |
| `GeometryScript_ListUtils` | `GeometryScript_List` |

Others that exist: `GeometryScript_Primitives`, `GeometryScript_MeshQueries`, `GeometryScript_Normals`,
`GeometryScript_AssetUtils`, `GeometryScript_MeshRepair`, `GeometryScript_Collision`. List them all, or
find which class owns a method, before writing the call:

```python
import unreal
sorted(n for n in dir(unreal) if n.startswith("GeometryScript_"))
[(c, m) for c in dir(unreal) if c.startswith("GeometryScript_") for m in dir(getattr(unreal, c)) if "uv" in m.lower()]
```

## `DynamicMesh` return shapes

A query returns its value and a validity flag as a tuple. The value comes first.

| Call | Returns | Wrong guess |
|---|---|---|
| `dm.get_triangle_indices(t)` | `(IntVector, bool)`; an invalid id gives `((-1, -1, -1), False)` | `valid, idx = ...` |
| `dm.get_triangle_material_id(t)` | `(int, bool)`: two values | `a, b, c = ...` raises "not enough values to unpack" |
| `dm.get_all_vertex_positions(False)` | `(DynamicMesh, GeometryScriptVectorList, bool)` | `len(...)` or `.list` on the list: it has neither |

A `GeometryScriptVectorList` is opaque. Convert it:

```python
import unreal
_, vector_list, has_gaps = dm.get_all_vertex_positions(False)
positions = list(unreal.GeometryScript_List.convert_vector_list_to_array(vector_list))   # a box: 8
```

## `StaticMeshDescription` (`mesh.get_static_mesh_description(lod)`)

- There is no `get_vertices()`. Ids can have gaps: walk `unreal.VertexID(i)` and keep those for which
  `description.is_vertex_valid(...)` is true, until `get_vertex_count()` of them are found.
- The id field is `id_value` (`unreal.VertexID(0).id_value`), not `i_d_value` or `value`.
- `get_triangle_vertices(unreal.TriangleID(t))` returns an array of SIX entries, and the first three
  are not vertex ids (the cube gave `[-1741026576, 401, 6553705, 0, 1, 2]`). Go through the vertex
  instances, which gives exactly three:

```python
import unreal
d = unreal.load_asset("/Engine/BasicShapes/Cube").get_static_mesh_description(0)
tri = unreal.TriangleID(0)
ids = [d.get_vertex_instance_vertex(vi) for vi in d.get_triangle_vertex_instances(tri)]   # 3 VertexID
a, b, c = [d.get_vertex_position(i) for i in ids]
```

## Counts: the description and the render data differ

For the engine cube the description holds 26 vertices and 48 triangles; the render data
(`mesh.get_num_vertices(0)`, `mesh.get_num_triangles(0)`) holds 54 vertices and 48 triangles. Render
vertices are split wherever a normal or a UV seam needs two copies, so never compare a vertex count
across the two. Triangle counts usually agree, but not always: on one imported mesh the description
held 152,162 triangles and the render data 152,126, because the build drops degenerate triangles.
Predict what an edit will produce from the description, and read the render count back as a separate
fact, not as an equality check.

## Winding: which side of a triangle is the front

For both a `DynamicMesh` and a `StaticMeshDescription`, the outward (front) normal of a triangle
`(a, b, c)` is `(c - a) x (b - a)`. `(b - a) x (c - a)` points INTO the mesh: on the box and on the
cube it pointed inward for every triangle, and against `GeometryScript_MeshQueries.get_triangle_face_normal`
for every triangle.

Check a mesh you built before you trace against it or look at it. A face wound the wrong way is
invisible from the side you expect under a one-sided material, and a trace against complex collision
may not hit it from that side:

```python
def faces_up(a, b, c):                      # for a triangle that should be a top face
    n = (c - a).cross(b - a)
    return n.z > 0
```

## Small traps in the same scripts

- `unreal.Box(min, max, True)` raises `TypeError: call() takes at most 2 arguments`. Write
  `unreal.Box(min=..., max=...)`; `is_valid` then reads True.
- Rebuilding a static mesh that the open map uses can mark a sublevel dirty although nothing in it
  changed. Compare its file with your backup before deciding what to save.
- The first captures after binding or swapping a Nanite mesh can show holes, blobs or a missing mesh
  while its pages stream in (seen in three of four captures on one job). Collision traces are right
  at once. Let the editor tick, capture again, and judge the later frame.

UV channel edits have their own service: see the `uv-mapping` skill before reaching for
`GeometryScript_UVs`.
