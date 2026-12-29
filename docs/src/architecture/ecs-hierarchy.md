# ECS & Transform Hierarchy

Skolla uses **EnTT `v3.15.0`** as its internal Entity-Component-System database (`src/ecs/components.h`, `src/ecs/hierarchy.cpp`). EnTT is linked strictly `PRIVATE` — external hosts and WASM guests never see EnTT types directly.

---

## Core Components (`src/ecs/components.h`)

| Component | Purpose |
|---|---|
| `RootTag` | Empty tag marking root entities (no parent) for `O(1)` root-view iteration |
| `LocalTransform` | Local-space `math::TRS` (position, unit quaternion, scale) |
| `WorldTransform` | Propagated world-space `math::TRS` |
| `PrevWorldTransform` / `PrevLocalTransform` | Previous fixed-tick transforms used for smooth render interpolation |
| `RenderPose` | Final interpolated world transform flattened into `SkollaRenderTransform` |
| `HierarchyNode` | Intrusive doubly-linked parent / first-child / prev-sibling / next-sibling pointers |
| `Renderable` | `asset_id`, `flags` (`SkollaRenderFlags`), and `tint_rgba` (`0xAABBGGRR`) |
| `RenderHandle` | Stable monotonic `uint32_t` announced by `SKOLLA_CMD_INSTANTIATE` / `DESTROY` |
| `RigidBody` / `Collider` / `PhysicsBodyHandle` | Jolt Physics body description, shape, and live body ID |
| `ScriptData` | 64-byte POD gameplay state (`kind`, `flags`, `u0`, `u1`, `float f[12]`) synced directly with WASM linear memory |
| `DemoWave` / `DemoOrbit` | Lightweight built-in C++ demo components |

### Physics Dirty-Tracking Tags

To avoid scanning the entire registry on every 60 Hz physics tick, narrow empty tags restrict each physics pass to only the entities that can have changed:
`CompoundPart`, `CompoundRebuildTag`, `CompoundMovedTag`, `StaticBodyTag`, `KinematicBodyTag`, `CarriedBodyTag`, `SpawnPendingTag`, `TeleportPendingTag`, and `MovedBodyTag`.

---

## Cycle-Safe `O(1)` Transform Hierarchy (`src/ecs/hierarchy.cpp`)

Parent-child relationships are stored intrusively in `HierarchyNode`:

- **`attach_child(registry, parent, child)`**
  - Validates both entities.
  - Walks the ancestor chain of `parent` to **reject cycles** (attempting to parent an ancestor under its descendant is cleanly rejected).
  - Unlinks `child` from any previous parent without leaving a stale `RootTag`, strips `RootTag` in `O(1)`, and prepends `child` to `parent`'s sibling list.
- **`detach_child(registry, child)`** — unlinks from parent and restores `RootTag`.
- **`update_world_transforms(registry, scratch)`**
  - Iterates only the `RootTag` view.
  - **Childless root fast path**: directly copies `LocalTransform -> WorldTransform` without touching the DFS stack.
  - **Tree propagation**: iterative DFS using a caller-owned reusable scratch stack (zero per-frame allocations).
  - **Dynamic body ownership**: Spawned Jolt Dynamic bodies keep their physics-owned `WorldTransform`; their `LocalTransform` is derived via `inverse_compose(parent_world, body_world)`.

---

## Fixed-Step Interpolation (`build_render_poses`)

Physics and fixed-step WASM gameplay run at a deterministic **60 Hz** (`fixed_dt = 1/60 s`), while the host monitor may render at 60, 120, 144, or variable Hz.

To eliminate temporal stutter:
1. Before each fixed tick, `snapshot_previous_transforms()` saves `WorldTransform -> PrevWorldTransform` for bodies that moved, and `LocalTransform -> PrevLocalTransform` for non-Dynamic descendants of bodies.
2. `commit_fixed_step_locals()` and `snap_externally_changed_locals()` distinguish in-tick writes (which interpolate smoothly) from between-tick writes (such as teleports or variable-step camera/UI edits, which snap immediately).
3. After all fixed ticks for the frame finish, `build_render_poses(registry, alpha, scratch)` computes `RenderPose` using `trs_lerp(prev, curr, alpha)` (`lerp` for position/scale, `quat_nlerp` for rotation) where `alpha = accumulator / fixed_dt`.
4. Descendants of moving bodies (including carried Kinematic bodies) compose cleanly from their parent's interpolated `RenderPose`.

---

## Pre-Batched Render Flattening

Before committing a frame to `SnapshotManager`, `SkollaEngine` flattens all entities with `SKOLLA_RENDER_VISIBLE` into `FrameBuffer::transforms` and groups them contiguously into `FrameBuffer::batches` keyed by:

```text
(asset_id, cast_shadows, skinned)
```

For skinned meshes, bone matrices are laid out in matching contiguous order in `FrameBuffer::bone_matrices`. Because grouping happens once inside the engine, host renderers (Unity `RenderMeshInstanced`, Godot `MultiMeshInstance3D`) iterate `snapshot.batches` directly with **zero per-entity dictionary lookups or sorting**.
