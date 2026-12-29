# Platform Roadmap

The Skolla Engine core (Phases 1–4) and reference host bindings (Unity 6 & Godot 4) are working today. The next chapter of the project turns the runtime into a full **Skolla Platform** supporting two complementary delivery models from the exact same game package artifact:

| Dimension | Interpreted Mode ("Skolla Browser") | Standalone Mode ("Electron-like") |
|---|---|---|
| **Experience** | A base launcher/browser package where games act like web pages: browse, download, launch, switch | One game embedded in a native app, launching straight into its entry scene |
| **Package Source** | Fetched from HTTP servers (`skolla serve` for dev, registries for production) | Embedded at build time (AOT-compiled) |
| **Runtime** | Identical engine, hosts, and ABI | Identical engine, hosts, and ABI |

---

## Engine Phase Status (Completed)

| Phase | Scope | Status |
|---|---|---|
| **Phase 1** | C-ABI boundary, triple-buffered snapshots, durable command channel, cache-line SPSC input/pose queues, cycle-safe `O(1)` hierarchy, pre-batched flattening, transactional scene loader, ASan/TSan suites | Done |
| **Phase 2** | Deterministic Jolt Physics (`v5.7.0`), 60 Hz fixed accumulator + TRS alpha interpolation, compound shapes, kinematic carriers, CCD, optional `SimulationWorker` | Done |
| **Phase 3** | WAMR (`v2.4.6`) Fast Interpreter + AOT (`tools/skolla_aotc.py`), zero-import bulk linear-memory ABI, deterministic budgets, component-dependency graph scheduler | Done |
| **Phase 4** | Headless RmlUi (`6.2`) + embedded 8x8 font engine + non-swallowing input/gamepad routing; ozz-animation (`0.16.0`) + binary validator + parallel rig evaluation | Done |
| **Phase 5** | Generic Unity 6 & Godot 4 C# host bindings, ABI v3 (camera, audio buses, DOM events, tinting, host actions), shared 3D Vampire Survivors demo | Done |

---

## Platform Milestones (`docs/skolla-platform-todo.md`)

- **M0 — CLI Scaffold & Serving (Done)**:
  `skolla new`, `skolla build-dir`, `skolla validate`, and `skolla serve` working for Rust and C authors with CORS and MIME types.
- **M1 — Host-Mediated Sandboxed Networking & Dev Loop**:
  Async command-based networking (`NET_OPEN` / `NET_SEND` / `NET_CLOSE` + `net_events` in frame context) keeping zero WASM imports, gated by `skolla_package.json` `permissions.net` allow-lists; plus `skolla doctor` and `skolla run`.
- **M2 — Local Skolla Browser**:
  A dogfooded browser package (RmlUi + WASM) enumerating `skolla serve --index`, mounting/unmounting packages on the fly, and supporting cross-game navigation (`LOAD_PACKAGE`) + isolated per-package save storage.
- **M3 — Remote Distribution (`.skollapkg`)**:
  Single-file `.skollapkg` archives with SHA-256 content indices, ed25519 signing, asset-ID namespacing per package, and `skolla publish` to static/CDN registries.
- **M4 — One-Click Standalone Builds (`skolla build`)**:
  `skolla build --target linux|windows|macos|android|ios|webgl --host godot|unity` with AOT gameplay, parameterized host templates, and app identity/signing.
- **M5 — Multiplayer & Python Toolchain**:
  Snapshot-delta netcode over the net API, headless trusted-server standalone mode, publishable `skolla-wasm` Rust crate, Unreal host binding, and a production Python -> `wasm32` gameplay toolchain.

For the full, authoritative engineering checklist, see `docs/skolla-platform-todo.md` in the repository.
