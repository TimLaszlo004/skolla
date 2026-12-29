# Host Integration Contract

Any host engine (Unity, Godot, Unreal, or a custom C/C++/Rust renderer) integrates the Skolla Engine strictly through the 6 exported C-ABI v3 functions. A well-behaved host is **completely generic** — it contains zero knowledge of any specific game.

---

## Minimal Host Frame Loop (C Pseudocode)

```c
#include "skolla_engine/skolla_engine_c_api.h"
#include "skolla_engine/skolla_input_event.h"
#include "skolla_engine/skolla_pose_event.h"

SkollaEngineConfig cfg = {0};
cfg.abi_version       = SKOLLA_ENGINE_ABI_VERSION;
cfg.struct_size       = sizeof(SkollaEngineConfig);
cfg.project_root_path = "/path/to/game_package";
cfg.is_compiled_mode  = 0; /* 1 for Compiled Mode (.aot) */
cfg.flags             = SKOLLA_CONFIG_NONE;
cfg.log_callback      = my_thread_safe_logger;

void* engine = skolla_engine_create(&cfg);

/* Main render loop */
while (running) {
    /* 1. Forward viewport (on startup/resize) + raw input & 6DOF poses */
    skolla_engine_push_input(engine, input_buf, input_count, sizeof(SkollaInputEvent));
    skolla_engine_push_poses(engine, pose_buf,  pose_count,  sizeof(SkollaPoseEvent));

    /* 2. Step simulation (omit if SKOLLA_CONFIG_ASYNC_SIM_THREAD is enabled) */
    skolla_engine_step(engine, frame_dt);

    /* 3. Acquire the single per-frame snapshot */
    SkollaFrameSnapshot snap = {0};
    if (skolla_engine_swap_and_poll(engine, &snap) == SKOLLA_OK) {
        /* 4. Drain durable commands */
        for (uint32_t i = 0; i < snap.command_count; ++i) {
            handle_command(&snap.commands[i], snap.string_arena, snap.string_arena_size);
        }

        /* 5. Apply engine camera if SKOLLA_CAMERA_ACTIVE */
        if (snap.camera.flags & SKOLLA_CAMERA_ACTIVE) {
            apply_host_camera(&snap.camera);
        }

        /* 6. Submit GPU instanced render batches */
        for (uint32_t b = 0; b < snap.batch_count; ++b) {
            const SkollaRenderBatch* batch = &snap.batches[b];
            submit_instanced_draw(batch->asset_id,
                                  snap.transforms + batch->transform_offset,
                                  batch->transform_count,
                                  batch->flags);
        }

        /* 7. Render RmlUi overlay */
        render_ui_overlay(snap.ui_vertices, snap.ui_vertex_count,
                          snap.ui_indices,  snap.ui_index_count,
                          snap.ui_commands, snap.ui_command_count);
    }
}

skolla_engine_destroy(engine);
```

---

## Host Responsibilities Checklist

1. **Validate ABI at startup**: Check `sizeof()` for every marshaled struct against the pinned C-ABI v3 sizes (`SkollaEngineConfig`, `SkollaRenderTransform`, `SkollaRenderBatch`, `SkollaCameraState`, `SkollaBoneMatrix`, `SkollaUIVertex`, `SkollaUIDrawCommand`, `SkollaCommand`, `SkollaFrameSnapshot`, `SkollaInputEvent`, `SkollaPoseEvent`).
2. **Coordinate handedness**: If the host is left-handed (Unity, Unreal), mirror Z on `SkollaRenderTransform`, `SkollaCameraState`, and incoming `SkollaPoseEvent`s. Right-handed hosts (Godot) upload transforms directly.
3. **Asset resolution (`REGISTER_ASSET` / `UNREGISTER_ASSET`)**:
   - Load `.glb` 3D meshes asynchronously or cached by URI.
   - Load `.wav` audio clips for `AUDIO_PLAY`.
   - Load `.png`/`.jpg` textures for RmlUi `<img>` elements.
   - Never block the simulation thread; rendering skips unresolved asset IDs gracefully until ready.
4. **UI textures & blending**:
   - Upload RGBA8 premultiplied pixel data from `SKOLLA_CMD_CREATE_TEXTURE` (rows top-to-bottom in `string_arena`).
   - Draw UI commands in order with blend mode `(ONE, ONE_MINUS_SRC_ALPHA)` and hardware scissor rects when `scissor_w >= 0 && scissor_h >= 0`.
5. **Audio buses & voices**:
   - Honor `MASTER`, `MUSIC`, `SFX`, and `UI` buses (`AUDIO_BUS_VOLUME`), one-shot (`voice_id == 0`) vs. addressable (`voice_id > 0`) looping voices (`AUDIO_PLAY`), and stop/pause/resume/volume/pitch updates (`AUDIO_CONTROL`).
6. **Host lifecycle (`HOST_ACTION`)**:
   - `SKOLLA_HOST_ACTION_QUIT`: quit application (or stop Editor Play Mode).
   - `SKOLLA_HOST_ACTION_RELOAD`: destroy and recreate the engine instance from `project_root_path` (reusing cached GPU meshes/audio if desired).
7. **Snapshot memory rules**: Never write to or free snapshot pointers; copy out any command data needed past the next `skolla_engine_swap_and_poll()` call.
