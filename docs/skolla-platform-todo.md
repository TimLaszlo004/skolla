# Skolla Platform TODO — Packages, Game Browser & Standalone Builds

Status: **planning** — this file is the authoritative task list for turning the
Skolla (a headless, host-driven runtime) into a game *platform*: a
browser-like distribution model where games are downloadable packages, plus
Electron-style standalone builds of a single game.

Related docs: [architecture.md](architecture.md) (engine internals),
`skolla-implementation-plan.md` (engine spec), `cli/` (developer CLI).

---

## 1. Vision & Modes

The engine stays what it is — a deterministic, sandboxed, host-driven runtime
(ECS + Jolt + WAMR WASM systems + RmlUi UI + ozz animation, glTF assets). The
platform adds two ways to *deliver* content built on it:

| | Interpreted Mode ("Skolla Browser") | Standalone Mode ("Electron-like") |
|---|---|---|
| Experience | A base "game" that is a search engine / launcher. Games are the "pages": browse, download, launch, switch | One game, launched instantly, nothing else |
| Base game | Yes — the browser package itself | None |
| Package source | Downloaded from servers (`skolla serve` for dev, a registry later) | Embedded at build time |
| Systems used | Identical (same engine, same hosts, same ABI) | Identical |
| Internet access | Required (fetch packages; multiplayer) | Required (multiplayer only) |
| Analogy | Browser + web pages | WebView app / Electron shell |

Long-term goals implied by this model:

- Any game can link to / load another game's package (like hyperlinks).
- Multiplayer works in both modes, so the runtime needs a real networking API.
- The same package a developer serves with `skolla serve` is what the browser
  downloads and what a standalone build embeds — one artifact, all modes.

---

## 2. Current State

Exists and working:

- Engine core: deterministic fixed-step sim, C-ABI host integration,
  snapshot/command channels, WASM systems (WAMR, instruction budgets),
  RmlUi headless UI, ozz skeletal animation, Jolt physics, glTF via host.
- Hosts: Unity and Godot C# bindings; WebGL (Emscripten) and iOS static
  bundles; Unreal host planned (see architecture.md).
- Content model: a game = folder with `skolla_scene.txt` + `.glb`/`.wav` assets
  + `.rml` UI + wasm32 system (`.wasm`, or `.aot` via `tools/skolla_aotc.py`).
- CLI (`cli/`, Rust, zero-dep): `skolla new` (Rust/C/Python scaffolds),
  `skolla validate` (manifest + file-reference checking), `skolla build-dir`
  (stages `build/`, compiles `src/game.rs` → `game.wasm` with rustc,
  `src/game.c` with clang), `skolla serve` (HTTP server for build dirs, CORS
  enabled, path-traversal safe).

Does not exist yet (everything below the line):

- **No networking anywhere in the runtime** (no sockets, no http, no dns).
- No package *format* (only an implicit folder layout), no metadata contract
  beyond the CLI's `skolla_package.json` sketch.
- No browser host, no package download/mount, no cross-game loading.
- No standalone build orchestration (the justfile syncs demo content into
  hand-made Unity/Godot projects; there is no `skolla build --target android`).
- No Python → wasm32 gameplay toolchain (Python scaffold is reference-only).
- No save-game/persistence API, no per-package storage isolation.

---

## 3. Package Format ("skollapkg")

A package is the single unit of distribution for both modes.

- [ ] **Freeze `skolla_package.json` schema v1** (CLI already writes it):
      `schema_version`, `package_id` (reverse-DNS), `title`, `version`
      (semver), `engine_abi` (currently `2` — gate loading on it),
      `entry_scene`, `description`, `authors`, `tags`, `permissions`
      (`net: []` allow-list — see §4).
- [ ] **Strict JSON validation in `skolla validate`** (today: field presence
      only). Define + validate `permissions` shape.
- [ ] **Pack format**: single-file `.skollapkg` (zip with content index +
      SHA-256 per file) produced by `skolla package`; the browser verifies
      hashes before mounting. Decide zip vs tar.zst (zip: random access for
      big `.glb` assets).
- [ ] **Signing**: ed25519 detached signature over the index (`skolla sign`,
      key in package author's keychain; browser checks against a keyring).
      Needed before any third-party registry; dev/`skolla serve` may skip.
- [ ] **Asset-id namespacing per package** so a game can mount another
      game's assets without collisions (engine change: `SKOLLA_CMD_REGISTER_ASSET`
      ids are currently global per engine instance).
- [ ] **Semver + engine-abi compatibility rules**: which package versions a
      browser/engine release may load; refuse `engine_abi > supported`.

## 4. Networking in the Runtime (blocks §5, §6, §7)

Design constraint: today's WASM ABI v2 says *"modules must not import
anything"* — guests are 100 % passive and sandboxed. Networking must keep
that guarantee (no raw sockets in guests). Preferred design:

- [ ] **Design doc: host-mediated async net API** (ABI v3):
      - New commands `SKOLLA_WASM_CMD_NET_OPEN / NET_SEND / NET_CLOSE` carrying
        an offset into the string arena (URL / payload), returning a
        host-issued `request_id` in ScriptData or a new slot.
      - New read channel in `SkollaWasmFrameContext`: `net_events_ptr /
        net_event_count` (completion/failure/data-ready events, like
        `ui_events_ptr` today). Non-blocking, poll-per-tick, budgeted.
      - All I/O on an engine worker thread; guests never block.
- [ ] **Alternatives to evaluate in the design doc** before committing:
      WAMR's WASI-socket extension (imports ⇒ breaks ABI rule + weaker
      sandbox) vs command-based API (recommended) vs custom section imports.
- [ ] **Permission enforcement**: engine consults `skolla_package.json`
      `permissions.net` (origin/allow-list) before opening anything; deny by
      default; violations surface as net events with a permission-error code.
- [ ] **Transports host-side**: HTTP(S) client (fetch packages, REST),
      WebSocket client (multiplayer), UDP relay (standalone low-latency),
      WebRTC data channels (browser-mode peer games, later).
- [ ] **TLS only host-side**; guests see bytes, never keys/certs.
- [ ] **Byte + instruction budgets** for net-event handling (a game that
      floods itself with downloads must not starve the tick).
- [ ] Tests: loopback HTTP + WS server in `tests/test_phase5_net.cpp`,
      permission-denial cases, budget-exceeded cases.

## 5. Multiplayer

- [ ] **Netcode model on existing snapshots**: engine already produces
      triple-buffered POD snapshots and deterministic fixed-step ticks —
      define a snapshot *delta* + input-echo wire format.
- [ ] **Trusted-server option**: standalone headless host ("dedicated
      server" = Standalone Mode with no renderer) running authoritative
      simulation; clients send inputs, receive snapshot deltas.
- [ ] **Client-side prediction / rollback**: research; deterministic core
      makes rollback feasible, but this is explicitly post-M4 (see §10).
- [ ] **Session/matchmaking API surface** for guests (as net commands, not
      imports).
- [ ] Demo: two standalone builds of the vampire-survivors demo playing
      co-op over LAN WebSocket.

## 6. Interpreted Mode — the "Skolla Browser"

The browser itself is a Skolla package (dogfood: RmlUi UI + a wasm
system). It ships prebuilt per platform — a Standalone Mode build of the
browser package (§7 machinery reused).

- [ ] **Browser package (the base game)**:
      - [ ] Home/search screen (RmlUi): list, search, install, launch,
            uninstall, update games — backed by the registry index (§8) via
            the net API (§4).
      - [ ] Installed-package cache layout + per-package storage isolation
            (saves, settings) — needs a persistence API (§9).
      - [ ] "Back to browser" navigation stack + suspend/resume of games.
- [ ] **Host: package mount/unmount**:
      - [ ] Download manager: fetch `.skollapkg`, verify hashes/signature,
            extract into per-package content dir.
      - [ ] Engine: **full scene unload + wasm module unload** (today
            `RELOAD` re-reads a scene; module lifecycle teardown needs
            work — see §9).
      - [ ] Scene-load from an arbitrary directory (not just project root).
- [ ] **Cross-game loading** (games are "pages"):
      - [ ] `SKOLLA_WASM_CMD_LOAD_PACKAGE` command (ABI v3) — guest requests
            another package by id/version; permission-gated like net.
      - [ ] `SKOLLA_WASM_CMD_QUIT_TO_HOME` / navigation events.
- [ ] **Prebuilt browser binaries** per platform (result of §7 applied to
      the browser package): the thing end users install once.
- [ ] **Package storage quota + cache eviction** policy.

## 7. Standalone Mode — one-click executables

`skolla build --target <t>` wraps host-engine builds; the package (validated +
AOT-compiled) is embedded, base game skipped, entry scene auto-launched.

- [ ] **`skolla build` command in the CLI**:
      - [ ] `--target linux|windows|macos|android|ios|webgl`
      - [ ] `--host unity|godot|unreal` (auto-detect per target where unique).
      - [ ] `--aot` (default on): compile `game.wasm` → `game.aot` via
            `tools/skolla_aotc.py` (wamrc present on this machine already).
      - [ ] `skolla doctor`: probe rustc+wasm32 target, clang, wamrc, python3,
            Unity (+unity-cli), Godot, Emscripten; report what each target
            needs. Run automatically before builds.
- [ ] **Host project templates** (checked-in, parameterized by package):
      - [ ] Godot: extend existing `bindings/godot` + a template
            `project.godot`; export via Godot headless CLI
            (`godot --headless --export-release`) per platform.
      - [ ] Unity: generate project from template; build via **unity-cli**
            (Linux/Windows/macOS/Android/iOS/WebGL build targets).
      - [ ] Unreal: new C++ host binding (already a planned engine item —
            architecture.md) then a project template; target later.
- [ ] **Target matrix**:
      - [ ] linux (Godot first — engine `.so` exists; then Unity)
      - [ ] windows (cross-compile engine with mingw or CI MSVC)
      - [ ] macos (CI on mac runner; xcodebuild)
      - [ ] android (Godot android template / Unity gradle; engine
            `.so` for arm64/armv7/x86_64 — rust android targets already
            installed on this machine, useful for toolchain probes)
      - [ ] ios (static bundle exists today: `just build-ios`; needs the
            same project-template treatment)
      - [ ] webgl (Emscripten bundle exists today: `just build-webgl` —
            becomes the "browser fallback" target where the *browser itself*
            is the host)
- [ ] **App identity**: package title/icon/version → generated host-project
      identifiers; signing (Android keystore, iOS provisioning, macOS
      notarization) documented and wired as `skolla build` flags.
- [ ] **CI**: build matrix (targets × hosts) running on the demo package.

## 8. Serving & Registry

- [ ] **`skolla serve` (dev)** — done minimally; TODO:
      - [ ] `--index` : serve an `index.json` listing served packages (id,
            title, version, entry, file list + hashes) so a browser can
            enumerate, not just fetch.
      - [ ] multi-package serving (serve a directory of build dirs).
      - [ ] optional watch mode: rebuild `build/` on source change
            (recompile wasm, restage) — fast game-browser dev loop.
- [ ] **Registry protocol (production)**: static or thin API service
      serving the same `index.json` shape + package files; search endpoint;
      semver resolution (`GET /pkg/<id>/latest`, `/pkg/<id>/<version>`).
      Content-addressed assets optional (dedupe big `.glb`s across games).
- [ ] Decide hosting for a first public registry (S3 + CDN is enough; the
      index format is the contract, not the server).

## 9. Engine Gaps (blockers for the above, engine-repo work)

- [ ] **ABI v3**: net commands (§4), `LOAD_PACKAGE` (§6), storage commands
      (`SAVE_OPEN / SAVE_WRITE / SAVE_READ / SAVE_CLOSE` on isolated
      per-package dirs), navigation commands. Bump `SKOLLA_WASM_ABI_VERSION`,
      update `wasm_abi.h` + both demo hosts + CLI templates + `skolla-wasm`
      crate (§10) in one atomic change.
- [ ] **Wasm module unload lifecycle** (`wasm_system_shutdown` exists but
      full module/arena teardown + reload needs a test).
- [ ] **Multi-scene / multi-package content mounts** and asset-id
      namespacing (§3).
- [ ] **Persistence API** host-side (saves, settings) with quotas.
- [ ] **Instruction/memory caps per package** enforced at load (today
      budgets are per system; add per-package totals for browser mode).
- [ ] Unreal host binding (also tracked in the engine plan).

## 10. Developer Experience (Rust & Python authors)

- [ ] **`skolla-wasm` crate** (publishable): the ABI v2/v3 structs, flags and
      command builders as `#[repr(C)]` types (the CLI's `game.rs` template
      is the seed); `cargo build --target wasm32-unknown-unknown` as the
      canonical Rust path; a `skolla-build` helper crate later.
- [ ] **Rust**: richer templates (input/UI events, command emission),
      examples mirroring the C demo (`demos/vampire_survivors/src/game.c`).
- [ ] **Python toolchain (research spike)**: evaluate py2wasm / RustPython /
      MicroPython → wasm32 for: no-import ABI conformance, binary size vs
      instruction budgets, determinism. Until one lands, `--lang python`
      scaffolds a reference-only module (current behaviour, documented).
- [ ] **`skolla run`**: launch a package in the terminal mock-host
      (`skolla_demo`) or an installed host for quick smoke tests.
- [ ] **`skolla lint`**: rml/RCSS syntax check, `.glb` sanity (valid glTF 2.0,
      RH Y-up), manifest style hints (camera far vs arena size, etc.).
- [ ] **CLI ergonomics**: migrate arg handling to `clap` once the surface
      grows past `new/validate/build-dir/serve`; real JSON parsing; colored
      diagnostics; `skolla init` (scaffold into an existing dir).

---

## 11. Milestones & Acceptance Criteria

Each milestone is demoable end-to-end; no half-stages.

**M0 — CLI scaffold + serving (DONE)**
`skolla new → build-dir → validate → serve` works for a Rust or C author on
this machine; build dir is fetchable over HTTP with correct MIME types.

**M1 — Engine networking + dev loop**
Net commands + net events + permission gate in the engine, proven by
`tests/test_phase5_net.cpp` (loopback HTTP + WebSocket) and a demo system
that fetches a URL. `skolla doctor` + `skolla run` land here.
*Accept*: guest wasm performs an HTTP GET through the ABI with an allow-list
entry, fails cleanly without one.

**M2 — Browser host (local)**
The browser package (list + launch UI) runs in a host; it enumerates
`skolla serve --index` output and launches served packages, including
navigation back home. Engine: full package mount/unmount.
*Accept*: `skolla serve` two packages; browse + play both in the prebuilt
browser with keyboard/gamepad; no restart between games.

**M3 — Remote distribution**
`.skollapkg` packaging, hashes (+ optional signatures), download-verify-mount
in the browser, registry index format, `skolla publish`.
*Accept*: a fresh browser install on another machine discovers and plays a
package from a remote registry URL.

**M4 — Standalone one-click builds**
`skolla build --target linux --host godot` (then Unity, then the matrix:
windows, macos, android, ios, webgl) with AOT gameplay and app identity.
*Accept*: CI produces runnable artifacts for every target from the demo
package with zero manual host-project editing.

**M5 — Multiplayer & Python**
Snapshot-delta netcode over the net API, trusted-server standalone mode,
co-op demo; Python → wasm toolchain chosen and integrated (`--lang python`
produces a loadable `game.wasm`).

---

## 12. Task Map (who touches what)

| Area | Repo location | Key files |
|---|---|---|
| CLI | `cli/` | `src/{main,new,validate,build_dir,serve,templates}.rs` |
| ABI v3 | `src/wasm/` | `wasm_abi.h`, `wasm_runtime.{h,cpp}`, `dependency_graph` |
| Scene/package loading | `src/core/` | `scene_loader.{h,cpp}`, `engine.{h,cpp}` |
| Net stack | new `src/net/` | (worker threads, transports, permission gate) |
| Browser package | new `demos/skolla_browser/` | `skolla_scene.txt`, `ui/*.rml`, `src/*.rs` |
| Host templates | new `hosts/{unity,godot}/template/` | generated host projects |
| Registry/publish | `cli/` + registry host | `index.json` schema |
| Rust guest crate | new `guest-rs/skolla-wasm/` | published crate |
