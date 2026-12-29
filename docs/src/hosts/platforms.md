# Cross-Platform Builds (Desktop, WebGL, iOS)

The Skolla Engine builds as either a **shared library** (Desktop & Android) or a **single merged static archive** (WebGL & iOS) so every host platform links cleanly with zero external runtime dependencies.

---

## Platform Matrix

| Platform | Library Artifact | Linking / P/Invoke | Threads | WASM Runtime |
|---|---|---|---|---|
| **Linux (x86-64 / ARM64)** | `libskolla_engine.so` | `DllImport("skolla_engine")` | Yes (Jolt jobs, `WorkerPool`, optional `SimulationWorker`) | WAMR Fast Interpreter + AOT |
| **Windows (x86-64)** | `skolla_engine.dll` | `DllImport("skolla_engine")` | Yes | WAMR Fast Interpreter + AOT |
| **macOS (Apple Silicon / x86-64)** | `libskolla_engine.dylib` | `DllImport("skolla_engine")` | Yes | WAMR Fast Interpreter + AOT |
| **Android (ARM64 / ARMv7 / x86-64)** | `libskolla_engine.so` | `DllImport("skolla_engine")` | Yes | WAMR Fast Interpreter + AOT |
| **iOS (ARM64)** | `static/libskolla_engine.a` | `DllImport("__Internal")` | Yes | WAMR Fast Interpreter (+ AOT) |
| **WebGL (Emscripten)** | `static/libskolla_engine.a` | `DllImport("__Internal")` | No (`SKOLLA_HAS_THREADS=0`) | Disabled (`SKOLLA_ENABLE_WASM=OFF`) |

---

## Static Bundle Merging (`cmake/merge_static.cmake`)

On **iOS** and **WebGL**, hosts cannot load dynamic `.so`/`.dylib` plugins at runtime. Setting `-DSKOLLA_BUILD_STATIC=ON` (automatic for iOS and Emscripten) runs `cmake/merge_static.cmake` to merge:
- `skolla_engine_internal`
- `Jolt`
- `ozz_animation_offline`, `ozz_animation`, `ozz_base`
- `rmlui_core`
- `vmlib` (WAMR, when `SKOLLA_ENABLE_WASM=ON`)

into one self-contained `static/libskolla_engine.a` archive.

---

## Building for WebGL (Unity Emscripten)

Unity WebGL plugins must be compiled with the exact Emscripten toolchain bundled inside the target Unity Editor (`UNITY_WEBGL`):

```bash
# Override UNITY_WEBGL if your Unity Editor lives elsewhere
export UNITY_WEBGL="$HOME/Unity/Hub/Editor/6000.5.0f1/Editor/Data/PlaybackEngines/WebGLSupport"

# Build build-webgl/static/libskolla_engine.a
just build-webgl

# Run physics, UI/animation, and C-ABI checks under Node.js WebAssembly
just test-webgl

# Deploy static library + bindings + game into Unity WebGL plugin folder
just sync-unity-webgl
```

### WebGL Runtime Constraints
- **No threads**: Single-threaded Jolt job system; `WorkerPool` runs inline; `SKOLLA_CONFIG_ASYNC_SIM_THREAD` returns `SKOLLA_ERR_INVALID_ARGUMENT`.
- **No C++ exceptions**: Compiled without Emscripten exception flags so objects link cleanly regardless of Unity player exception settings (an out-of-memory exception aborts).
- **Strict stack verification**: WebGL CTest runs with `-sALLOW_MEMORY_GROWTH=1 -sSTACK_SIZE=256KB -sSTACK_OVERFLOW_CHECK=2` (half of Unity's 512 KB stack) to prove safe stack headroom.

---

## Building for iOS (macOS + Xcode)

```bash
# Minimum deployment target defaults to iOS 13.0
just build-ios

# Deploy build-ios/static/libskolla_engine.a into Unity's Assets/Plugins/iOS/
just sync-unity-ios
```
