# Final Touches: Engine & Host Binding Additions for Real Games

This document lists everything that needs to be added to the **Skolla-Game Engine** (C++ core, C-ABI, WASM ABI, RmlUi bridge, scene loader) and the **generic host bindings** (Unity and Godot) so that a complete 3D top-down Vampire Survivors game—with 3D `.glb` assets, multiple enemy types, HUD, pause menu, volume settings, music, and SFX—runs **100% inside the Skolla** with **zero game-specific code** in Unity or Godot (apart from optional generic performance stats).

---

## 1. Engine Core & C-ABI Additions (Required)

### 1.1. Audio & Music Playback (C-ABI + Engine + WASM ABI)
The engine currently has no audio subsystem. Following the engine's headless architecture (`docs/architecture.md`: *Host renders & plays audio/haptics*), the Skolla stays free of OS audio drivers and drives host playback through the durable command channel:

- **Audio Asset Registration:** Reuse `SKOLLA_CMD_REGISTER_ASSET` / `SKOLLA_CMD_UNREGISTER_ASSET` with audio URIs (e.g., `audio/bgm.ogg`, `audio/hit.wav`).
- **Audio Buses (`SkollaAudioBus`):** `Master = 0`, `Music = 1`, `SFX = 2`, `UI = 3`.
- **New C-ABI Durable Commands (`SkollaCommandType`):**
  - `SKOLLA_CMD_AUDIO_PLAY`: starts a sound or looping music track (`voice_id`, `asset_id`, `bus`, `loop` flag, initial `volume`, `pitch`; optional 3D world position in `string_arena` or separate spatial command for 3D SFX).
  - `SKOLLA_CMD_AUDIO_CONTROL`: stops, pauses, resumes, or updates volume/pitch on a specific `voice_id` (or all voices on a bus, e.g., ducking/pausing SFX when paused).
  - `SKOLLA_CMD_AUDIO_BUS_VOLUME`: sets linear volume `[0.0, 1.0]` and mute bit on a bus (`Master`, `Music`, `SFX`, `UI`)—directly driven by the Options menu sliders/toggles.
- **New WASM Commands (`SkollaWasmCommandType`):**
  - `SKOLLA_WASM_CMD_AUDIO_PLAY`
  - `SKOLLA_WASM_CMD_AUDIO_CONTROL`
  - `SKOLLA_WASM_CMD_AUDIO_BUS_VOLUME`

### 1.2. Engine-Driven Camera (C-ABI + Engine + WASM ABI + Scene Loader)
Currently, `SkollaUnityDemo.cs` hardcodes an orbiting camera. With zero game code in hosts, the Skolla must own the active camera (top-down player follow, zoom, camera shake):

- **New C-ABI POD Struct (`SkollaCameraState`, 48 bytes, 16-byte aligned):**
  - Canonical RH Y-up world position `(px, py, pz)` and unit quaternion `(qx, qy, qz, qw)`.
  - Projection parameters: `fov_y_deg`, `near_plane`, `far_plane`, `ortho_size`, and `flags` (`SKOLLA_CAMERA_ACTIVE`, `SKOLLA_CAMERA_ORTHOGRAPHIC`).
  - Embedded in `SkollaFrameSnapshot` (hot-path triple-buffered state, so camera motion stays lockstep with interpolated transforms and wait-free).
- **WASM Command:** `SKOLLA_WASM_CMD_SET_CAMERA` to update position, orientation, FOV/ortho, and near/far every tick.
- **Scene Loader Directive:** `camera pos <x> <y> <z> look <tx> <ty> <tz> [fov <deg>] [near <n>] [far <f>]` for initial camera setup.

### 1.3. Bidirectional WASM <-> RmlUi Bridge (Engine + WASM ABI + UiSystem)
`UiSystem` already exposes C++ DOM methods (`set_element_text`, `set_element_property`, `get_input_value`, `bind_event`, `set_event_callback`), but **WASM systems currently cannot receive UI events or mutate the UI DOM**.

- **UI -> WASM (Events in `SkollaWasmFrameContext`):**
  - Add `SKOLLA_WASM_FLAG_READ_UI_EVENTS` and `ui_events_ptr` / `ui_event_count` to `SkollaWasmFrameContext`.
  - Add `SkollaWasmUiEvent` POD struct containing:
    - `event_type` (click, change, submit, focus, blur)
    - `element_id_hash` (FNV-1a 32-bit hash for fast `switch` dispatch in WASM) + `element_id` offset/length in `string_arena` (or fixed char buffer)
    - `float_value` (parsed numeric value for `<input type="range">` volume sliders / checkboxes) + raw string value offset/length.
  - Auto-forward or declaratively bind `click`, `change`, and `submit` events on interactive elements that have an `id` (plus explicit `SKOLLA_WASM_CMD_UI_BIND_EVENT` / `ui_bind` scene directive).
- **WASM -> UI (Commands in `SkollaWasmCommandType`):**
  - `SKOLLA_WASM_CMD_UI_SET_TEXT`: update inner text/RML of an element by `id` (HP, XP, Level, Timer, Kills, Weapon/Upgrade cards, Volume percentage labels).
  - `SKOLLA_WASM_CMD_UI_SET_PROPERTY`: set inline RCSS property (HP/XP bar `width`, toggling overlays with `display: none` / `display: block`).
  - `SKOLLA_WASM_CMD_UI_SET_CLASS`: add/remove CSS class on an element (e.g., `.hidden`, `.active`, `.danger`).
  - `SKOLLA_WASM_CMD_UI_SET_VALUE`: set `<input>` value (syncing volume sliders / checkboxes programmatically).
  - `SKOLLA_WASM_CMD_UI_FOCUS`: focus a specific element by `id` (activating gamepad/keyboard menu navigation when Pause or Level-Up opens) or blur focus (`""`) when returning to gameplay.
- **`UiSystem` C++ Extensions (`src/ui/ui_system.h/.cpp`):**
  - Add `set_input_value()`, `set_element_class()`, `focus_element()`, `blur_focus()`.
  - Extend `DeferredEventListener` to capture the element's current form-control value at dispatch time.

### 1.4. Simulation Time Scale / Pause & Host App Lifecycle (C-ABI + Engine + WASM ABI)
Opening the Pause Menu or Level-Up modal must freeze gameplay, physics, and skeletal animations while **RmlUi remains live and interactive**:

- **Simulation Time Scale (`time_scale_`):**
  - Controlled by WASM via `SKOLLA_WASM_CMD_SET_TIME_SCALE` (`0.0f` = paused, `1.0f` = normal, or slow-motion).
  - Scales `delta_time` for Jolt physics accumulation and ozz skeletal animation advancement.
  - Passes **unscaled** `delta_time` to `UiSystem` (so hover/focus/gamepad repeats/animations still work while paused).
  - Exposes `unscaled_delta_time` (and `time_scale`) in `SkollaWasmFrameContext` so menu/input WASM logic keeps running while paused, while world gameplay freezes when `scaled_dt == 0`.
- **Host Lifecycle Commands (`SkollaCommandType` & `SkollaWasmCommandType`):**
  - `SKOLLA_CMD_HOST_ACTION` (with action enum: `SKOLLA_HOST_ACTION_QUIT`, `SKOLLA_HOST_ACTION_RELOAD`) triggered by `SKOLLA_WASM_CMD_HOST_ACTION`, allowing the Pause / Game Over **Quit** button to exit Unity/Godot cleanly without game-specific host code.

### 1.5. Extended WASM Entity Spawning & Component Control (WASM ABI + WasmRuntime)
- **Rich `ScriptData` Initialization on Spawn:**
  - Currently `SKOLLA_WASM_CMD_SPAWN_ENTITY` only writes `ScriptData::kind` and `flags`, leaving `u0`, `u1`, and `f[0..11]` zeroed.
  - Add `SKOLLA_WASM_CMD_SPAWN_SCRIPT_ENTITY` (or attach an optional `SkollaWasmScriptData` payload via `string_arena` offset in `SPAWN_ENTITY`) so newly spawned enemies, projectiles, and XP gems start on frame 0 with their HP, speed, velocity, damage, lifetime, and XP value.
- **Dynamic Physics & Animation Commands from WASM:**
  - `SKOLLA_WASM_CMD_ADD_RIGID_BODY`: attach a Static/Kinematic/Dynamic `RigidBody` + Box/Sphere/Capsule `Collider` to a spawned or existing entity (supporting a sentinel for the most recently spawned entity).
  - `SKOLLA_WASM_CMD_SET_ANIMATION`: attach or switch an ozz `SkinnedMesh` skeleton/clip, playback speed, loop, and blend weight from WASM (if animated rigs are used).
- **Configurable / Larger WASM `string_arena`:**
  - Raise the default `kDefaultStringArenaBytes` from `4096` to `32768` (or make it configurable in `SkollaWasmSystemDesc`) so bulk per-frame HUD text/property updates never run out of arena space.

### 1.6. Per-Instance Color / Hit-Flash Tint (Zero-Size-Cost C-ABI Upgrade)
- Repurpose `SkollaRenderTransform::reserved0` (currently an unused `uint32_t` inside the 64-byte cache-line struct) as `uint32_t tint_rgba` (`0` = untinted white `0xFFFFFFFF`, otherwise packed `0xAABBGGRR` multiplier/flash).
- Expose `tint_rgba` on `Renderable` / `SkollaWasmRenderable` (updating `SkollaWasmRenderable` from 8 B to 12 B or packing flags+tint).
- Enables white/red enemy damage flashes, elite enemy tinting, and XP gem color tiers inside a single instanced GPU draw batch without growing `SkollaRenderTransform` beyond 64 bytes.

### 1.7. Scene Loader (`skolla_scene.txt`) Additions
- Support non-uniform scale `scale <sx> <sy> <sz>` (keeping single-float `scale <s>` backwards-compatible) and Euler rotation `rot <rx_deg> <ry_deg> <rz_deg>`.
- Support `script_u0 <u32>` and `script_u1 <u32>` on `entity`.
- Support `no_shadow` and `hidden` entity flags.
- Support `camera pos <x> <y> <z> look <tx> <ty> <tz> [fov <deg>] [near <n>] [far <f>]`.
- Support `ui_document <path> [hidden]` and `ui_bind <element_id> <event_type>`.
- Note: Bumping `SKOLLA_ENGINE_ABI_VERSION` from `2u` to `3u` (and `SKOLLA_WASM_ABI_VERSION` from `1u` to `2u`) guarantees fail-fast ABI validation across C++, WASM, Unity, and Godot.

---

## 2. Optional / Nice-to-Have Engine Additions

- **TrueType (`.ttf`) Font Rendering in `UiSystem`:** Currently RmlUi uses the embedded 8x8 monochrome bitmap font. Keeping the bitmap font works well for a crisp retro Vampire Survivors look with zero dependencies; optionally embedding single-header `stb_truetype` would enable smooth scalable TTF fonts for menus.
- **Physics Contact / Sensor Events to WASM:** Forwarding Jolt `ContactListener` pairs into `SkollaWasmFrameContext` (optional for Vampire Survivors, where fast WASM spatial circle checks handle hundreds of enemies/projectiles/gems while Jolt handles arena walls/obstacles, though useful for general games).
- **Environment / Lighting Command (`SKOLLA_CMD_SET_ENVIRONMENT`):** Engine-driven sky/clear color, ambient tint, and directional light direction/color so Unity and Godot match visually with zero manual scene lighting tweaks.
- **Skinned Mesh Rendering in Host Bindings:** The engine (Phase 4) already emits `snapshot.bone_matrices` and `SKOLLA_RENDER_SKINNED`, while `SkollaInstancedRenderer.cs` does not yet upload bone matrices. Needed only if the 3D assets use skeletal rigs rather than rigid/hierarchical 3D `.glb` meshes.
- **Settings Persistence:** Optional key-value save/load command or host file hook if volume settings should persist across restarts (otherwise session-scoped inside WASM).

---

## 2.5. Deferred / Future Phase (Not Needed for This Demo)

- **Custom Cross-Engine Shaders & Advanced Material Overrides:**
  - Standard PBR materials and embedded textures (albedo, normal, metallic/roughness, AO, emissive, alpha blend/mask, unlit) are handled automatically by `.glb` (glTF 2.0) across both Unity (`URP/Lit`) and Godot (`StandardMaterial3D`), while dynamic per-instance color/hit-flash is covered by `SkollaRenderTransform::tint_rgba`.
  - Custom shaders (e.g., toon/outlines, dissolve, animated UV/water, custom VFX, post-processing) cannot travel inside `.glb` because Unity (HLSL/URP) and Godot (GDShader) use different shader languages. Supporting them in a later phase would mean either a small engine-defined set of generic material/effect modes implemented in each host binding, or a portable shader pipeline (e.g., Slang/SPIR-V cross-compiled per host).

---

## 3. Generic Host Binding Additions (Zero Game Logic)

Both Unity and Godot hosts act strictly as **generic runners** pointing at the exact same game content directory (`skolla_scene.txt`, `.wasm`, `.rml`, `.glb`, `.wav`/`.ogg`). No gameplay code lives in either host.

### 3.1. Unity Bindings (`bindings/unity/` -> `../../Unity/DemoEngine/`)
- **`SkollaNative.cs` & `SkollaHost.cs`:** Upgrade to ABI v3 (`SkollaCameraState`, `tint_rgba`, audio commands, `SKOLLA_CMD_HOST_ACTION`).
- **`SkollaAssetLoader.cs` (Generic `.glb` Loader):** Loads `.glb` (glTF 2.0 binary) files referenced by `SKOLLA_CMD_REGISTER_ASSET` at runtime into Unity `Mesh` + `Material` pairs (supporting multi-mesh/multi-material glTF scenes, PBR base color/emissive/metallic/roughness, and RH -> LH conversion), replacing all hardcoded primitives in `SkollaUnityDemo.cs`.
- **`SkollaAudioPlayer.cs` (Generic Audio Engine):** Loads `.wav`/`.ogg` files from `SKOLLA_CMD_REGISTER_ASSET`, manages a pooled `AudioSource` bank for `AUDIO_PLAY` / `AUDIO_CONTROL`, and applies `Master` / `Music` / `SFX` / `UI` bus volumes and mute state.
- **`SkollaCameraDriver.cs` (Generic Camera Sync):** Applies `snapshot.camera` (RH -> LH converted) to Unity's `Camera` every frame.
- **`SkollaInstancedRenderer.cs`:** Support multi-primitive assets per `asset_id` and per-instance `tint_rgba` color buffers (for hit flashes / tints) while remaining zero-GC.
- **`SkollaRunner.cs`:** Generic composition root with zero game-specific code, plus an optional toggleable **Performance Stats Overlay** (FPS, frame ms, engine step ms, Burst pack ms, transform/batch counts, UI draw calls, active audio voices).

### 3.2. Godot 4.8 C# Bindings (`bindings/godot/` -> `../../godot/demo-engine/`)
The Godot project (`../../godot/demo-engine/project.godot`) is configured as a **Godot 4.8 C# (.NET)** project (`assembly_name="DemoEngine"`). Using C# P/Invoke against `libskolla_engine.so` shares the same ABI layout as Unity while staying natively **Right-Handed Y-up** (no Z-mirror conversion needed):

- **`SkollaNative.cs` & `SkollaHost.cs`:** C# P/Invoke wrapper for ABI v3 (`libskolla_engine.so` / `skolla_engine.dll` / `libskolla_engine.dylib`), log routing to `GD.Print`/`GD.PushWarning`/`GD.PushError`, command draining, and ABI size validation.
- **`SkollaGodotAssetLoader.cs`:** Loads `.glb` 3D assets via Godot's built-in `GltfDocument` + `GltfState`, extracting meshes/materials for instanced rendering, and loads `.png`/`.jpg` UI images and `.wav`/`.ogg` audio streams.
- **`SkollaGodotRenderer.cs`:** High-speed GPU instanced renderer using `RenderingServer.Multimesh*` / `MultiMeshInstance3D` per active `(asset_id, cast_shadows)` batch, writing native RH `Transform3D` and per-instance `tint_rgba` colors directly from `snapshot.transforms`.
- **`SkollaGodotUIRenderer.cs`:** Draws RmlUi `ui_vertices` / `ui_indices` / `ui_commands` on a top-level `CanvasLayer` with premultiplied alpha blending, scissor clipping, and `CREATE_TEXTURE` font atlas / registered UI image uploads.
- **`SkollaGodotInputForwarder.cs`:** Translates Godot `InputEventKey` (to USB HID `SkollaKeyCode`), Unicode text (`SKOLLA_INPUT_TEXT`), `InputEventMouse*`, `InputEventScreenTouch`/`Drag`, `InputEventJoypad*`, and viewport resize (`SKOLLA_INPUT_VIEWPORT`) into canonical `SkollaInputEvent[]`.
- **`SkollaGodotAudioPlayer.cs`:** Pooled `AudioStreamPlayer` / `AudioStreamPlayer3D` playback mapped onto Godot `AudioServer` buses (`Master`, `Music`, `SFX`, `UI`) driven by `AUDIO_PLAY` / `AUDIO_CONTROL` / `AUDIO_BUS_VOLUME`.
- **`SkollaGodotCameraDriver.cs`:** Applies `snapshot.camera` directly to Godot's `Camera3D` (native RH Y-up).
- **`SkollaGodotRunner.cs`:** Generic root `Node3D` script with zero game logic, plus an optional toggleable **Performance Stats Overlay** matching the Unity runner.

---

## 4. Shared Game Content (`demos/vampire_survivors/`)

Both Unity and Godot load the **exact same** game directory:
- `skolla_scene.txt`: arena geometry, obstacles, camera, UI document, WASM gameplay module, 3D `.glb` assets, and audio assets.
- `game.wasm` (compiled from C via `clang --target=wasm32`): complete Vampire Survivors simulation (WASD/Arrows/Gamepad movement, top-down smooth follow camera + hit shake, 3–4 enemy archetypes with wave escalation, auto-aiming weapons/projectiles + orbital aura, XP gems with magnetic pickup, level-up 3-choice upgrade modal, enemy hit flash, pause menu, options menu with Master/Music/SFX volume sliders & mute, restart, and quit).
- `ui/game.rml` & `ui/game.rcss`: HUD (HP bar, XP bar, level, kill counter, survival timer, active weapon icons/levels), Pause Menu, Options Menu (volume sliders + mute), Level-Up Upgrade screen, and Game Over screen.
- `assets/*.glb`: stylized low-poly 3D assets (hero, 3–4 distinct enemies e.g. slime/skeleton/bat/boss, projectiles, aura orb, XP gems, healing pickup, tiled arena floor & pillars).
- `audio/*.wav` / `*.ogg`: looping chiptune/synth background music and SFX (weapon fire, enemy hit, enemy death, XP pickup, level up, player hurt, UI click).

---

## 5. Implementation Status: Differences From the List Above

**Not implemented** (the demo does not need them):

- UI `focus` / `blur` events, string values in `SkollaWasmUiEvent` (only `float_value` and the checked flag), `SKOLLA_WASM_CMD_UI_BIND_EVENT` and the `ui_bind` scene directive. `click` / `change` / `submit` are forwarded automatically.
- `SKOLLA_WASM_CMD_SET_ANIMATION`; the demo's assets are rigid meshes, and the hosts do not skin.
- `.ogg` audio: both hosts load `.wav` only.
- The host `.glb` loaders ignore node transforms (the generated assets have none). The Unity loader reads embedded textures and material factors only.

**Named or shaped differently:**

- Spawn-time `ScriptData` is `SKOLLA_WASM_CMD_SET_SCRIPT_DATA` following `SPAWN_ENTITY`.
- `SkollaCameraState` is 4-byte aligned.
- Unity: `SkollaGlbLoader.cs` is the asset loader; `SkollaUnityDemo.cs` is the runner and camera driver.
- Godot: `SkollaGodotRunner.cs` is also the camera driver.
