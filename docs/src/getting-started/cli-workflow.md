# Creating a Game with the CLI

The `skolla` CLI (`cli/`) is a zero-dependency Rust tool that streamlines the game-package lifecycle: **scaffold**, **build**, **validate**, and **serve**.

---

## Building the CLI

```bash
cargo build --release --manifest-path cli/Cargo.toml
# Binary is at cli/target/release/skolla
# Or install globally:
cargo install --path cli
```

---

## Command Reference

```text
USAGE:
    skolla <COMMAND> [ARGS]

COMMANDS:
    new <name> [--lang rust|python|c]   Scaffold a new game package directory
    validate [dir]                      Validate a package (manifest + referenced files)
    build-dir [dir] [--out <dir>]       Stage a package into <dir>/build and compile
                                        the wasm32 gameplay system
    serve [dir] [--port N] [--host H]   Serve a package over HTTP for the game
                                        browser (tip: serve the build dir)
```

---

## End-to-End Workflow

### 1. Scaffold a New Game Package

```bash
# Default: freestanding Rust (wasm32-unknown-unknown)
skolla new space_dodger

# Or freestanding C11 (requires clang + SKOLLA_ENGINE_ROOT)
skolla new space_dodger --lang c
```

This creates a ready-to-build package directory:

```text
space_dodger/
├── .gitignore            # ignores /build/
├── README.md
├── skolla_package.json   # package metadata (id, title, version, permissions)
├── skolla_scene.txt      # scene manifest (gravity, assets, camera, UI, wasm, entities)
├── src/
│   └── game.rs           # (or game.c / game.py) WASM ABI v2 gameplay system
├── ui/
│   └── main.rml          # RmlUi HUD document
├── assets/               # drop glTF 2.0 .glb meshes here
└── audio/                # drop .wav audio files here
```

### 2. Build & Stage the Package

```bash
cd space_dodger
skolla build-dir
```

What `skolla build-dir` does:
1. Cleans and recreates `<pkg>/build/` (or `--out <dir>`).
2. Copies `skolla_scene.txt`, `skolla_package.json`, `ui/`, `assets/`, and `audio/` (skipping `.gitkeep`).
3. Compiles your gameplay system into `game.wasm`:
   - **Rust (`src/game.rs`)**: runs `rustc --edition 2021 --target wasm32-unknown-unknown -O --crate-type cdylib src/game.rs -o game.wasm`.
   - **C (`src/game.c`)**: locates the Skolla engine headers (via `SKOLLA_ENGINE_ROOT` or walking parent directories for `src/wasm/wasm_abi.h`) and runs `clang --target=wasm32 -std=c11 -O2 -ffreestanding -fno-builtin -Wall -Wextra -nostdlib -Wl,--no-entry`.
   - **Python (`src/game.py`)**: currently scaffold-only (emits a warning; see [Platform Roadmap](../reference/roadmap.md)).
4. Runs `skolla validate` automatically against the staged `build/` output.

### 3. Validate a Package Manually

```bash
skolla validate build
```

`skolla validate` checks:
- Presence of `skolla_scene.txt` and `skolla_package.json` (required fields: `package_id`, `title`, `version`, `entry_scene`).
- Syntax of all 12 scene manifest directives (`gravity`, `physics_limits`, `asset`, `wasm_system`, `wasm_graph`, `skeleton`, `animation`, `ui_viewport`, `ui_document`, `camera`, `wave_grid`, `entity`).
- Existence of every referenced `.glb`, `.wav`, `.wasm`, `.graph`, `.ozz`, bone-order `.txt`, and `.rml` file on disk.
- Warnings for duplicate asset IDs or entities referencing undeclared assets, skeletons, or animations.

### 4. Serve Over Local HTTP

```bash
skolla serve build --port 8642
```

Starts a lightweight multithreaded HTTP server (default `http://127.0.0.1:8642/`) with:
- Path-traversal protection (`..` and NUL bytes rejected)
- Correct MIME types (`application/wasm`, `model/gltf-binary`, `audio/wav`, `application/json`, etc.)
- `Access-Control-Allow-Origin: *` and `Cache-Control: no-store` headers for rapid local iteration
- Automatic HTML directory listings

### 5. Run Inside a Host Engine

Point any Skolla host (`SkollaUnityDemo` or `SkollaGodotRunner`) at your staged `build/` directory — or copy its contents into Unity's `Assets/StreamingAssets/` or Godot's `game/` folder — and press Play.
