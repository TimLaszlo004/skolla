# Vampire Survivors Showcase Walkthrough

`demos/vampire_survivors/` is Skolla's end-to-end showcase demonstrating how a **single portable game package** runs identically on both **Unity 6** and **Godot 4** without any game-specific code in either host.

---

## Package Structure

```text
demos/vampire_survivors/
├── skolla_scene.txt          # Scene manifest: assets, camera, arena, pillars, Hero, WASM, UI
├── game.wasm                 # Compiled freestanding C11 gameplay module
├── src/
│   └── game.c                # ~1,500 lines of zero-libc C11 (Skolla WASM ABI v2)
├── ui/
│   └── game.rml              # Full RmlUi HUD, pause, options (volume sliders), level-up & game-over UI
├── assets/                   # 13 procedural glTF 2.0 (.glb) 3D models
│   ├── hero.glb, arena_floor.glb, arena_wall.glb, pillar.glb
│   ├── enemy_slime.glb, enemy_bat.glb, enemy_skeleton.glb, enemy_boss.glb
│   └── projectile_bolt.glb, projectile_orb.glb, projectile_nova.glb, xp_gem.glb, heart_pickup.glb
├── audio/                    # 8 procedural .wav audio files (BGM + 7 SFX)
└── tools/
    └── generate_assets.py    # Deterministic Python generator for all .glb and .wav assets
```

---

## How the Scene Manifest Wires Everything Together

In `demos/vampire_survivors/skolla_scene.txt`:

1. **Assets**: Declares 13 `.glb` models (`asset 1..13`) and 8 `.wav` clips (`asset 100..107`). The engine emits `SKOLLA_CMD_REGISTER_ASSET` for each; hosts load `.glb` into GPU meshes and `.wav` into audio buffers.
2. **Camera & UI**: Configures a top-down perspective camera (`camera pos 0 22 14 look 0 0 0 fov 50`) and loads `ui/game.rml` at `1280x720`.
3. **WASM Gameplay**: Loads `wasm_system game.wasm name VampireSurvivors`.
4. **Static World**: Spawns the 80m x 80m arena floor, 4 perimeter walls, and 8 gothic pillars (`script 5` + Jolt static box colliders).
5. **Hero**: Spawns `entity Hero pos 0 0 0 asset 1 script 1`.

---

## Inside `src/game.c`

`game.c` declares a single `SkollaWasmSystemDesc`:

```c
static const SkollaWasmSystemDesc g_desc = {
    .abi_version  = SKOLLA_WASM_ABI_VERSION,
    .struct_size  = sizeof(SkollaWasmSystemDesc),
    .read_mask    = SKOLLA_WASM_COMP_LOCAL_TRANSFORM | SKOLLA_WASM_COMP_RENDERABLE | SKOLLA_WASM_COMP_SCRIPT_DATA,
    .write_mask   = SKOLLA_WASM_COMP_LOCAL_TRANSFORM | SKOLLA_WASM_COMP_RENDERABLE | SKOLLA_WASM_COMP_SCRIPT_DATA,
    .flags        = SKOLLA_WASM_FLAG_READ_INPUT | SKOLLA_WASM_FLAG_READ_UI_EVENTS | SKOLLA_WASM_FLAG_EMIT_COMMANDS,
    .script_kind  = 0u,
    .priority     = 0,
    .max_commands = 1024u,
    .name         = "VampireSurvivors",
};
```

Every tick inside `wasm_system_update(float dt, uint32_t count)`:

1. **Input & UI Dispatch**:
   - Reads `SkollaInputEvent[]` for `WASD` / arrow keys, gamepad left stick, `Escape` (pause), and `1/2/3` (quick level-up card pick), respecting `ev.ui_flags`.
   - Reads `SkollaWasmUiEvent[]` for menu button clicks (`Resume`, `Options`, `Restart`, `Quit`, upgrade cards) and volume slider `CHANGE` events.
2. **Game Modes & Pausing**:
   - Switches cleanly between `MODE_PLAYING`, `MODE_PAUSED`, `MODE_OPTIONS`, `MODE_LEVELUP`, and `MODE_GAMEOVER`.
   - Emits `SKOLLA_WASM_CMD_SET_TIME_SCALE` (`0.0f` when paused/in menus, `1.0f` while playing) while still receiving `ctx->unscaled_delta_time` for smooth menu responsiveness.
3. **Combat, Spawning & Visual Juice**:
   - Spawns waves of **Slimes**, **Bats**, **Skeletons**, and **Reaper Bosses** using `SPAWN_ENTITY` chained with `SET_SCRIPT_DATA`.
   - Fires 3 auto-weapons (**Magic Wand** bolts, **Orbital Blades**, **Arcane Nova** shockwaves), drops **XP Gems** and **Heart Pickups**, and applies per-instance damage hit-flash via `SkollaWasmRenderable::tint_rgba`.
4. **Camera, Audio & HUD**:
   - Smoothly follows the hero with impact screen-shake via `SKOLLA_WASM_CMD_SET_CAMERA`.
   - Drives looping BGM (`VOICE_BGM`), one-shot SFX (`AUDIO_PLAY`), pause/resume (`AUDIO_CONTROL`), and live Master/Music/SFX bus sliders (`AUDIO_BUS_VOLUME`).
   - Updates HP/XP bar widths (`UI_SET_PROPERTY`), wave timer & kill labels (`UI_SET_TEXT`), modal visibility (`UI_SET_CLASS`), and instant restart/exit (`SKOLLA_WASM_CMD_HOST_ACTION`).

---

## Rebuilding & Testing Across Both Hosts

```bash
# 1. Regenerate procedural 3D models, audio clips, and compile game.wasm
just build-game

# 2. Deploy identical package + generic C# bindings into Unity
just sync-unity

# 3. Deploy identical package + generic C# bindings into Godot 4
just sync-godot
```
