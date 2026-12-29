# C-ABI v3 Boundary & Memory Layout

The public contract between the Skolla Engine and any host engine consists of **three pure ISO C11 / C++20 headers** in `include/skolla_engine/`:

- `skolla_engine_c_api.h` — Engine lifecycle, snapshot structs, durable commands, and the 6 exported entry points (`SKOLLA_ENGINE_ABI_VERSION = 3u`).
- `skolla_input_event.h` — Canonical raw input event schema (`SkollaInputEvent`, 32 B).
- `skolla_pose_event.h` — Canonical 6DOF XR/tracker pose schema (`SkollaPoseEvent`, 48 B).

---

## The 6 Exported Symbols

The shared library exports **nothing else** (verified at build/test time):

```c
void*        skolla_engine_create(const SkollaEngineConfig* config);
void         skolla_engine_destroy(void* engine);
SkollaResult skolla_engine_push_input(void* engine, const void* input_events,
                                      uint32_t count, uint32_t event_stride);
SkollaResult skolla_engine_push_poses(void* engine, const void* pose_events,
                                      uint32_t count, uint32_t event_stride);
SkollaResult skolla_engine_step(void* engine, float delta_time);
SkollaResult skolla_engine_swap_and_poll(void* engine,
                                         SkollaFrameSnapshot* out_snapshot);
```

### ABI Safety Guarantees

- Every function is `noexcept` and catches all C++ exceptions into `SkollaResult`:
  - `SKOLLA_OK` (`0`)
  - `SKOLLA_ERR_INVALID_ARGUMENT` (`-1`)
  - `SKOLLA_ERR_ABI_MISMATCH` (`-2`)
  - `SKOLLA_ERR_OUT_OF_MEMORY` (`-3`)
  - `SKOLLA_ERR_QUEUE_FULL` (`-4`)
  - `SKOLLA_ERR_INTERNAL` (`-5`)
- **Fail-fast version checks**: `skolla_engine_create()` verifies both `config->abi_version == SKOLLA_ENGINE_ABI_VERSION` and `config->struct_size == sizeof(SkollaEngineConfig)`. `push_input()` and `push_poses()` verify `event_stride` (`32` and `48` bytes).
- **Fixed-width POD only**: Never `size_t`, `bool`, `std::string`, or `std::vector`.
- **Snapshot ownership**: Every pointer inside `SkollaFrameSnapshot` is owned by the engine and stays valid and immutable until the host's **next** call to `skolla_engine_swap_and_poll()` or `skolla_engine_destroy()`.

---

## Binary Struct Layout Reference

Every struct size and alignment is pinned by `SKOLLA_STATIC_ASSERT` in both C11 and C++20:

| Struct | Size (64-bit) | Alignment | Channel | Purpose |
|---|---:|---:|---|---|
| `SkollaEngineConfig` | 40 B (`3*ptr + 16`) | 8 B | Lifecycle | ABI version, struct size, `project_root_path`, `is_compiled_mode`, flags, log sink |
| `SkollaRenderTransform` | 64 B | 16 B | Hot state | Exactly 1 CPU cache line: TRS, `asset_id`, `flags`, `render_handle`, `bone_offset`, `bone_count`, `tint_rgba` |
| `SkollaRenderBatch` | 16 B | 16 B | Hot state | Contiguous slice of `transforms` grouped by `(asset_id, cast_shadows, skinned)` |
| `SkollaCameraState` | 48 B | 4 B | Hot state | Engine-driven camera (position, quaternion, FOV/ortho, near/far, flags). 4-byte aligned so `SkollaFrameSnapshot` stays safe for .NET `ref` |
| `SkollaBoneMatrix` | 64 B | 16 B | Animation | Column-major 4x4 skinning matrix (`float m[16]`) |
| `SkollaUIVertex` | 20 B | 4 B | UI overlay | Screen-space `(x, y)`, premultiplied `0xAABBGGRR` color, `(u, v)` |
| `SkollaUIDrawCommand` | 28 B | 4 B | UI overlay | `index_offset`, `index_count`, `texture_id`, scissor rect `(x, y, w, h)` |
| `SkollaCommand` | 16 B | 4 B | Durable | `type`, `handle_id`, `secondary_id`, `payload` |
| `SkollaFrameSnapshot` | 160 B (`8*ptr + 96`) | 8 B | Per-frame | All pointers grouped first (zero implicit padding), `camera`, `frame_index`, counts, `sim_time_scale` |
| `SkollaInputEvent` | 32 B | 16 B | Input SPSC | Device type, canonical code, `analog_x/y`, action, modifiers, instance ID, `ui_flags` |
| `SkollaPoseEvent` | 48 B | 16 B | Pose SPSC | Instance ID, `pose_slot`, RH Y-up position & unit quaternion, tracking flags |

---

## Hot-Path `SkollaRenderTransform` Layout (64 Bytes)

Sized to fit cleanly into one 64-byte cache line with zero splits and 16-byte alignment for SIMD / Unity Burst:

```text
Offset  Size  Field(s)          Description
------  ----  ----------------  --------------------------------------------
 0..11   12B  px, py, pz        World position (RH Y-up, meters)
12..27   16B  qx, qy, qz, qw    World unit quaternion (Hamilton order)
28..39   12B  sx, sy, sz        World scale
40..43    4B  asset_id          Asset ID from SKOLLA_CMD_REGISTER_ASSET
44..47    4B  flags             VISIBLE | DIRTY | CAST_SHADOWS | SKINNED
48..51    4B  render_handle     Stable handle from SKOLLA_CMD_INSTANTIATE
52..55    4B  bone_offset       Start index into snapshot->bone_matrices
56..59    4B  bone_count        Number of bones (0 if unskinned)
60..63    4B  tint_rgba         0xAABBGGRR per-instance tint (0 = untinted)
```

---

## Durable Command Types (`SkollaCommandType`)

All cold-path lifecycle, asset, UI, audio, haptic, and host actions flow over the durable command channel inside `snapshot.commands`:

| Value | Command | Payload Semantics |
|---:|---|---|
| `1` | `SKOLLA_CMD_REGISTER_ASSET` | `handle_id = AssetID`, `payload = UTF-8 offset in string_arena` |
| `2` | `SKOLLA_CMD_UNREGISTER_ASSET` | `handle_id = AssetID` |
| `3` | `SKOLLA_CMD_INSTANTIATE` | `handle_id = RenderHandle`, `secondary_id = AssetID` |
| `4` | `SKOLLA_CMD_DESTROY` | `handle_id = RenderHandle` |
| `5` | `SKOLLA_CMD_HAPTIC` | `handle_id = device_id`, `secondary_id = (slot<<16)\|amp_u16`, `payload = duration_ms` |
| `6` | `SKOLLA_CMD_CREATE_TEXTURE` | `handle_id = tex_id`, `secondary_id = (w<<16)\|h`, `payload = RGBA8 premul offset in string_arena` |
| `7` | `SKOLLA_CMD_RELEASE_TEXTURE` | `handle_id = tex_id` |
| `8` | `SKOLLA_CMD_UI_VIEWPORT` | `handle_id = width`, `secondary_id = height`, `payload = dp_ratio * 1000` |
| `9` | `SKOLLA_CMD_UI_STATE` | `handle_id = SkollaUIStateFlags` (`POINTER_OVER \| TEXT_FOCUS \| NAV_FOCUS`) |
| `10` | `SKOLLA_CMD_AUDIO_PLAY` | `handle_id = voice_id`, `secondary_id = asset_id`, `payload = packed(bus, flags, pitch_pct, vol_u16)` |
| `11` | `SKOLLA_CMD_AUDIO_CONTROL` | `handle_id = voice_id/bus`, `secondary_id = SkollaAudioControlAction`, `payload = value * 1000` |
| `12` | `SKOLLA_CMD_AUDIO_BUS_VOLUME` | `handle_id = SkollaAudioBus`, `secondary_id = muted (0/1)`, `payload = volume * 1000` |
| `13` | `SKOLLA_CMD_HOST_ACTION` | `handle_id = SkollaHostAction` (`QUIT = 1`, `RELOAD = 2`) |

Notice that `string_arena` carries both UTF-8 NUL-terminated URIs (`REGISTER_ASSET`) and raw RGBA8 pixel buffers (`CREATE_TEXTURE`), while compact commands like `HAPTIC` and `AUDIO_PLAY` bit-pack their fields directly into `SkollaCommand` integers so hosts never do unaligned binary reads from `string_arena`.
