# AOT Compilation & Sandboxing (`skolla_aotc.py`)

In **Interpreted Mode**, WAMR runs `.wasm` bytecode directly in its Fast Interpreter with deterministic instruction metering. For production **Compiled Mode** (`is_compiled_mode = 1`), Skolla supports ahead-of-time native `.aot` binaries compiled with `tools/skolla_aotc.py`.

---

## Why You Must Use `tools/skolla_aotc.py` (Never Plain `wamrc`)

Running stock `wamrc` directly produces binaries that are **unsafe** for Skolla and will be **rejected** by `WasmRuntime`:

1. **Missing software bounds checks**: On 64-bit targets, `wamrc` omits linear-memory bounds checks by default (assuming OS signal-handler guard pages, which Skolla intentionally disables).
2. **No runaway-loop protection**: Native AOT code has no instruction counter; an infinite loop in a guest module would hang the simulation thread forever.
3. **Frozen linear memory**: If a `.wasm` module never executes `memory.size` or `memory.grow`, `wamrc` freezes its memory size, preventing the host from growing linear memory for the transfer arena.

`tools/skolla_aotc.py` solves all three automatically before invoking `wamrc`:
- Injects a mutable `i64` global export (`skolla.fuel`, refilled before every guest call) and inserts a deterministic fuel check (`if (fuel == 0) unreachable; fuel -= 1;`) at **every function entry and every loop header**.
- Appends a never-called helper containing `memory.size` so `wamrc` keeps linear memory growable.
- Forces `--bounds-checks=1`, `--stack-bounds-checks=1`, and `--disable-simd`.
- Stamps the custom section `skolla.aot` with marker `bounds+stack+fuel:1`, which `WasmRuntime` verifies before loading any `.aot` file.

---

## Installing `wamrc` (v2.4.6)

`wamrc` must match the embedded WAMR version (`2.4.6`). Official prebuilt archives are published on the WAMR release page:

```bash
# Linux x86_64 example (macOS and Windows archives are on the same GitHub release)
curl -LO https://github.com/bytecodealliance/wasm-micro-runtime/releases/download/WAMR-2.4.6/wamrc-2.4.6-x86_64-ubuntu-22.04.tar.gz
echo "e80b2bae235264dd6f30c03b36b85d308de0433a3e8b5c6e3b646b337af923ff  wamrc-2.4.6-x86_64-ubuntu-22.04.tar.gz" | sha256sum -c
tar -xzf wamrc-2.4.6-x86_64-ubuntu-22.04.tar.gz
install -m 755 wamrc ~/.local/bin/
```

---

## Compiling a System to `.aot`

```bash
# Using just (produces game.aot beside game.wasm)
just aot demos/vampire_survivors/game.wasm

# Or invoke the Python wrapper directly
python3 tools/skolla_aotc.py path/to/system.wasm

# Cross-compiling for another architecture (pass wamrc flags after --)
python3 tools/skolla_aotc.py path/to/system.wasm -- --target=aarch64
```

### Runtime Loading Behavior

When `SkollaEngineConfig::is_compiled_mode` is non-zero and `skolla_scene.txt` references `wasm_system game.wasm`:
1. `WasmRuntime::load_system_file()` checks for a sibling `game.aot`.
2. It verifies the `skolla.aot` marker section and loads the native AOT code.
3. If `game.aot` is missing, corrupt, or built for the wrong CPU architecture, it logs a warning and falls back cleanly to interpreting `game.wasm`.

> **Security note:** `.aot` files contain native machine code. Only ship `.aot` binaries compiled by your own trusted build pipeline — never run untrusted third-party `.aot` files.
