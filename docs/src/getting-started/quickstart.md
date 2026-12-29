# Quick Start & Building

The Skolla Engine uses **CMake 3.24+** with declarative `FetchContent` for all C++ dependencies — there are no manual submodules or system libraries to hunt down.

---

## Prerequisites

| Tool | Required For | Notes |
|---|---|---|
| **CMake >= 3.24** | Engine & tests | Declaratively fetches EnTT, Jolt, WAMR, ozz-animation, and RmlUi |
| **C++20 / C11 Compiler** | Engine & tests | GCC, Clang, or MSVC |
| **`just`** (optional) | Convenience recipes | Wraps all build, test, sanitizer, and host-sync commands in `justfile` |
| **Clang with `wasm32` + `wasm-ld`** | Building C WASM gameplay systems | Optional for engine build; needed for `demos/vampire_survivors` & C guest test |
| **Rust (`rustc` + `wasm32-unknown-unknown`)** | Building the `skolla` CLI & Rust games | `rustup target add wasm32-unknown-unknown` |
| **Python 3** | Asset generator & `skolla_aotc.py` | Required for Vampire Survivors procedural `.glb`/`.wav` assets & AOT builds |
| **`wamrc` 2.4.6** (optional) | Compiled Mode (`.aot`) | Must match embedded WAMR `2.4.6` |

---

## Building the Engine

### Using `just` (Recommended)

```bash
# List all available recipes
just

# Configure & build Debug (shared library, tests, and terminal demo)
just build

# Build Release (separate build-release/ directory with LTO)
just build-release

# Run the complete CTest suite
just test-all
```

### Using CMake Directly

```bash
# Debug build
cmake -B build -DCMAKE_BUILD_TYPE=Debug
cmake --build build -j

# Run all tests
ctest --test-dir build --output-on-failure

# Release build (with Link-Time Optimization enabled by default)
cmake -B build-release -DCMAKE_BUILD_TYPE=Release
cmake --build build-release -j
```

---

## Build Artifacts

Depending on the target platform, CMake produces:

| Target | Output | Purpose |
|---|---|---|
| `skolla_engine` | `build/libskolla_engine.so` (Linux), `.dylib` (macOS), `.dll` (Windows) | Public shared library exporting strictly the 6 C-ABI functions |
| `skolla_engine_bundle` | `build-{webgl,ios}/static/libskolla_engine.a` | Single merged static archive (engine + Jolt + ozz + RmlUi + optional WAMR) for iOS & WebGL |
| `skolla_demo` | `build/skolla_demo` | Interactive ASCII terminal mock host |
| `skolla_c_abi_compile_check` | `build/skolla_c_abi_compile_check` | Pure ISO C11 black-box test linking the public library |
| `skolla_phase{1..4}_tests` | `build/skolla_phase{1..4}_tests` | White-box & integration test suites for all 4 engine phases |

---

## Key CMake Options

| Option | Default | Description |
|---|---|---|
| `SKOLLA_ENABLE_WASM` | `ON` (`OFF` on Emscripten) | Enables the embedded WAMR `2.4.6` WebAssembly gameplay runtime |
| `SKOLLA_BUILD_STATIC` | `OFF` (`ON` on iOS / Emscripten) | Produces a single merged `static/libskolla_engine.a` archive instead of a shared library |
| `SKOLLA_ENABLE_LTO` | `ON` (`OFF` when static) | Enables Link-Time Optimization in Release builds (with `-ffp-contract=off` preserved) |
| `SKOLLA_ENABLE_ASAN` | `OFF` | Builds with AddressSanitizer + UndefinedBehaviorSanitizer |
| `SKOLLA_ENABLE_TSAN` | `OFF` | Builds with ThreadSanitizer |
| `SKOLLA_WASM_CLANG` | auto-detected | Path to a `clang` binary capable of `--target=wasm32` |

---

## Building the `skolla` CLI

The developer CLI lives in `cli/` and is a zero-dependency Rust crate:

```bash
cargo build --release --manifest-path cli/Cargo.toml

# Optional: install onto your PATH
cargo install --path cli
```

Verify installation:

```bash
skolla --help
```

---

## Determinism & CPU Baseline Notes

- **x86-64 baseline**: SSE4.2 + POPCNT only (`AVX`, `AVX2`, `AVX512`, `F16C`, `LZCNT`, `TZCNT`, and `FMADD` are explicitly disabled in `CMakeLists.txt` so builds run safely across older CPUs without illegal instruction traps).
- **ARM64**: Uses NEON.
- **Floating-point contraction**: `-ffp-contract=off` is enforced at both compile and LTO link stages (matching Jolt's `CROSS_PLATFORM_DETERMINISTIC=ON`) so physics and math behave deterministically across architectures.
