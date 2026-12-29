# Testing, Sanitizers & Verification

Skolla ships with a comprehensive CTest suite covering every phase of the engine, pure ISO C11 ABI checks, symbol export verification, AOT execution, WebGL Node.js tests, and Address/Undefined/Thread sanitizers.

---

## Test Targets

| CTest Name | Target / Source | What It Verifies |
|---|---|---|
| `c_abi_check` | `tests/c_abi_compile_check.c` | Strict ISO C11 compilation & black-box linking against `skolla_engine` (or static bundle); zero C++ / EnTT leakage |
| `exported_symbols` | `tests/check_exported_symbols.cmake` | Inspects `libskolla_engine` via `nm` to verify **strictly** the 6 C-ABI functions are exported |
| `phase1` | `tests/test_phase1.cpp` | C-ABI validation, triple buffering, durable command ordering/non-drop/non-replay, SPSC queues, cycle-safe `O(1)` hierarchy, pre-batched flattening, transactional scene loader, multithreaded stress |
| `phase2` | `tests/test_phase2.cpp` | Jolt Physics determinism, fixed 60 Hz accumulator, TRS alpha render interpolation, compound shapes, kinematic carriers, CCD, zero steady-state allocations, `SimulationWorker` thread |
| `phase3` | `tests/test_phase3.cpp` (+ `tests/guest/c_system.c`) | WAMR Fast Interpreter, linear-memory bulk gather/scatter, `memory.grow` safety, trap containment, instruction budget enforcement, component-dependency graph & baked schedules, additive `adopt()` |
| `phase3_aot` | `skolla_phase3_tests --aot` | Runs the entire Phase 3 suite compiled to native `.aot` via `tools/skolla_aotc.py` (enabled automatically when `wamrc` & Python 3 are present) |
| `phase4` | `tests/test_phase4.cpp` | RmlUi headless rendering, embedded font atlas textures, non-swallowing `ui_flags` press/release matching, gamepad menu navigation, ozz-animation blending, authoring bone order, `.ozz` archive corruption validation, parallel rig evaluation |
| `demo_auto_scripted` | `skolla_demo --auto 260` | 260-frame end-to-end scripted mock host execution |

---

## Running Tests

### Standard Suite

```bash
# Run all registered CTest targets
just test-all

# Or individual phase suites
just test          # Phase 1
just test-phase2   # Phase 2 (Physics & Worker)
just test-phase3   # Phase 3 (WAMR & Dependency Graph)
just test-phase4   # Phase 4 (RmlUi & ozz-animation)
```

### AddressSanitizer + UndefinedBehaviorSanitizer

Builds the engine, Jolt, WAMR, ozz, RmlUi, and all test suites in `build-asan/` with `-fsanitize=address,undefined` and runs CTest:

```bash
just test-asan
```

### ThreadSanitizer

Builds everything in `build-tsan/` with `-fsanitize=thread` to verify lock-free SPSC queues, triple-buffered mailbox, durable command chain, `WorkerPool`, and `SimulationWorker` are data-race free:

```bash
just test-tsan
```

### WebGL (Node.js WebAssembly)

Compiles the static WebGL bundle + tests with Emscripten (including strict 256 KB stack overflow checks) and runs them under Node.js:

```bash
just test-webgl
```
