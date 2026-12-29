# Godot 4 Host Binding

The generic Godot 4 (.NET / C#) binding lives in `bindings/godot/`. Like the Unity host, it contains **zero game-specific code** and loads the exact same portable game package.

Because Godot 4 natively shares Skolla's **Right-Handed, Y-up, forward `-Z`** coordinate system, transforms and camera poses upload with **zero handedness conversion**.

---

## Binding Files (`bindings/godot/`)

| File | Responsibility |
|---|---|
| `SkollaNative.cs` | P/Invoke declarations for the 6 C-ABI v3 symbols + `[StructLayout]` POD mirrors |
| `SkollaHost.cs` | Engine lifetime, ABI validation, log forwarding to `GD.Print` / `GD.PushWarning` / `GD.PushError`, `Frame()`, and durable command dispatching |
| `SkollaGodotRenderer.cs` | GPU instanced renderer mapping `SkollaRenderBatch` slices directly into reusable `MultiMeshInstance3D` slots with zero RH->LH math and per-instance `tint_rgba` support |
| `SkollaGodotAssetLoader.cs` | Runtime `.glb` (`GltfDocument` + `GltfState`) and `.wav` loader directly from the package directory on disk |
| `SkollaGodotUIRenderer.cs` | Renders `SkollaUIVertex` / `SkollaUIDrawCommand` batches on a `CanvasLayer` with premultiplied alpha and scissor clipping |
| `SkollaGodotAudioPlayer.cs` | Manages `AudioStreamPlayer` voices, Master/Music/SFX/UI bus volumes, looping BGM, and one-shot SFX |
| `SkollaGodotInputForwarder.cs` | Translates Godot `InputEvent` (keyboard, text, mouse, touch, joypad) + viewport size into `SkollaInputEvent[]` |
| `SkollaGodotRunner.cs` | Drop-in generic `Node3D` runner (boots from `res://game` or `game/` beside executable; creates default `Camera3D`, lighting, `WorldEnvironment`, and F3 performance stats overlay) |

---

## Deploying to a Godot 4 C# Project

Configure `godot_project` in `justfile` (default `../../godot/demo-engine`), then run:

```bash
just sync-godot
```

What `sync-godot` does:
1. Builds `build-release/libskolla_engine.so` and `demos/vampire_survivors/game.wasm`.
2. Copies `bindings/godot/*.cs` into `<godot_project>/scripts/SkollaEngine/`.
3. Copies `build-release/libskolla_engine.so` into `<godot_project>/bin/libskolla_engine.so`.
4. Copies the game package (`skolla_scene.txt`, `game.wasm`, `assets/`, `audio/`, `ui/`) into `<godot_project>/game/` and writes `game/.gdignore` so Godot's importer leaves the portable package files untouched.
5. Runs `dotnet build` on the Godot C# project.

Attach `SkollaGodotRunner` to the root `Node3D` of your scene and press **Play**. Press **F3** at runtime to toggle the live performance HUD (FPS, engine step ms, render pack ms, draw calls, drawn instances).
