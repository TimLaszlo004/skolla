# Deterministic Physics (Jolt)

Skolla embeds **Jolt Physics `v5.7.0`** as a strictly `PRIVATE` static dependency isolated behind pImpl inside `src/physics/physics_world.cpp`. Zero Jolt headers ever leak into `src/core/`, `src/ecs/`, tests, or host bindings.

---

## Cross-Platform Determinism

Deterministic simulation across x86-64, ARM64, desktop, mobile, and WebGL is enforced at the build system level:

- Jolt is compiled with `CROSS_PLATFORM_DETERMINISTIC=ON`.
- Engine math and Jolt both compile with `-ffp-contract=off` (preserved across LTO link time) to forbid fused multiply-add (FMA) drift across CPUs.
- All Jolt GPU compute backends (`DX12`, `VK`, `MTL`, `CPU_COMPUTE`) are disabled so the library pulls in zero graphics/compute APIs.
- Fixed physics ticks run inside a double-precision accumulator (default **60 Hz**).

---

## Motion Types, Hierarchies & Compound Shapes

| Motion Type | Simulation Ownership | Behavior Under a Parent |
|---|---|---|
| **Dynamic** | Simulated in world space by Jolt | Owns its `WorldTransform`; its `LocalTransform` is derived back from its parent |
| **Static** | Follows hierarchy transform | A solid Static collider below a Dynamic body automatically becomes a **`CompoundPart`** of that Dynamic body |
| **Kinematic** | Follows hierarchy transform via `MoveKinematic` | Below a Dynamic body, stays a **carried** body of its own |

### Compound Shapes (`CompoundPart`)
A child of a Dynamic body that has a solid Static collider (in `skolla_scene.txt`: a child with `collider ...` and either no `body` or `body static`) is folded into that Dynamic body's Jolt `MutableCompoundShape`:
- Hits on the child apply forces/impulses to the parent Dynamic body.
- `mass` stays the parent body's total mass, and the parent's friction/restitution apply.
- Rebuilt automatically when compound children are attached/detached (`CompoundRebuildTag`).
- Moving a compound child relative to its parent updates the sub-shape transform in-place (`CompoundMovedTag`) **without heap allocation**.

### Carried Bodies (`CarriedBodyTag`)
Kinematic bodies and sensors placed below a Dynamic body stay independent Jolt bodies filtered by `SkollaCarrierGroupFilter`:
- They **never collide** with their carrier Dynamic ancestor.
- They collide normally with everything else in the world.
- They add no mass or collision shape to the Dynamic ancestor.

### Frame-Driven Kinematic Motion
When a Kinematic body is moved per-host-frame rather than per-fixed-tick, Jolt's `MoveKinematic` advances it by `fixed_dt / accumulator` toward its target `WorldTransform` on each fixed substep, producing accurate contact velocities regardless of host framerate.

---

## Continuous Collision Detection (CCD)

- CCD is **off** by default for maximum performance.
- Enable per small, fast-moving body via `RigidBody::continuous_collision` (scene token `ccd`, or `SKOLLA_WASM_CMD_ADD_RIGID_BODY` flag bit 2).
- Sets Jolt `EMotionQuality::LinearCast` on **Dynamic non-sensor** bodies. (Note: LinearCast covers translational tunneling, not missed collisions caused purely by high-speed rotation.)

---

## Limits, Memory & Performance

| Limit | Default | Scene Directive | Notes |
|---|---:|---|---|
| Max Bodies | `16,384` | `physics_limits <bodies> <pairs> <contacts>` | Upper cap `1,048,576` (`1 << 20`) |
| Max Body Pairs | `65,536` | `physics_limits` | Exceeding drops collisions (rate-limited log warning) |
| Max Contact Constraints | `20,480` | `physics_limits` | Each contact costs ~1 KB; sizes the pre-allocated `SkollaTempAllocator` |

### Zero-Allocation Steady State
- `SkollaTempAllocator` pre-allocates a stack arena sized from `max_contact_constraints` with a tracked fallback counter if exceeded.
- Identical collider shapes share cached `JPH::ShapeRefC` instances via an internal shape cache.
- `sync_to_ecs()` reads back only **awake and just-slept** bodies (tracked via `SkollaSleepListener`), and `update_moved_body_subtrees()` propagates transforms only under bodies tagged `MovedBodyTag`.
- Destroying a body, teleporting a body, or changing world gravity automatically wakes sleeping neighbors so stacks collapse naturally.
- `SkollaEngine`'s EnTT `on_destroy<PhysicsBodyHandle>()` listener guarantees Jolt bodies are removed immediately when entities are destroyed.
