# Skolla

```
   )                      )   (        (    (         (        (
 ( /(         (        ( /(   )\ )     )\ )  )\ )      )\ )     )\ )
 )\())  (     )\       )\()) (()/(    (()/( (()/( (   (()/(    (()/(     THE HEADLESS
(_)/   )\   (((_)     ((_)\   /(_))    /(_)) /(_)))\   /(_))_   /(_))_     SIMULATION
 (_)  ((_)   )\___      _((_) (_))_   (_))  (_)) ((_) (_)) __| (_)) __|    ENGINE
| _ \ | __| /( / __|   | \| | |   \  | |   | _ \| __|  | (_ |    | (_ |    FOR HOST
|   / | _| >_) \__ \   | .` | | |) | | |__ |   /| _|    \___|     \___|    GAME ENGINES
|_|_\ |___|/   |___/   |_|\_| |___/  |____||_|_\|___|   (___/     (___/
```

> **Everyone should read the book.** The full architecture, authoring, and hosting
> documentation lives in `docs/` as an mdBook — see
> [Read the Book](#read-the-book) below. It is the single best way to understand
> how Skolla works, why it is built the way it is, and where it is going.

---

## The Legend of Skolla

In the old songs, the gods set two wolves to run across the sky. **Sköll**, the
one they call *Treachery* or *Mockery*, chases the sun — Sól, the shining
chariot — from the moment she rises until she slips beneath the world. His
brother Hati hunts the moon. The wolves never catch their prey; that is not
their purpose. Their purpose is the *chase itself*: tireless, exact, and
utterly dependable. Sól can shine only because a wolf she never sees runs
ahead of her, keeping the sky honest and the hours true. And the songs say
that at the end of days, when the bindings fail, Sköll will finally close his
jaws upon the sun — and only then does the story end.

Skolla is that wolf, reborn as an engine.

A game engine's players see only the sun: the rendered frame, the golden light
of a GPU. But no sun shines on its own. Something unseen must run the
simulation — the physics that hold, the worlds that tick, the wolves that
never rest. So Skolla was built **headless**. It has no window, no camera, no
voice of its own. It does not render; it *runs ahead of the render*, exactly
and deterministically, sixty times a second, forever chasing the frame the
hosts will paint.

And like the wolf of the old songs, Skolla is bound by oath. The gods
tethered Sköll with the grip of the mountains so his strength would serve the
sky and never devour it before the appointed hour. Skolla is bound by its
ABI: **six symbols**, and only six. All its strength — ECS, physics, sandboxed
gameplay, UI, skeletal animation — is held behind that narrow gate, so no
host, no game, and no guest module can ever be devoured by an engine that
grew too greedy. Guests run inside WebAssembly sandboxes, fed by command and
measured by the fuel-drop, so even a treacherous module can only exhaust
itself. The engine never asks the host a single question; data flows one way,
like the sun who never looks back.

The legend ends with the wolf swallowing the sun at Ragnarök. Skolla's legend
aims the other way: the chase never ends, and the light never goes out.

---

## What Skolla Is

Skolla is a **portable game runtime** built around the **Skolla Engine**, a
passive, headless, data-oriented **C++20 simulation library** with a strict
**6-function C-ABI boundary**. It splits "game" into two clean halves:

| | |
|---|---|
| **Skolla Engine** | Owns the *simulation*: EnTT ECS, cycle-safe transform hierarchy, deterministic **Jolt Physics** (60 Hz fixed-step), sandboxed **WebAssembly** gameplay systems (**WAMR**, zero imports, deterministic budgets), headless **RmlUi** menus/HUDs, and **ozz-animation** skeletal skinning. |
| **Host Game Engine** | Unity 6 or Godot 4 act as thin, *generic* translators: GPU rasterizer, glTF `.glb` / `.wav` asset loader, audio player, and raw input forwarder. **Zero game-specific code.** |

The game itself is a **portable package**: a plain-text
[`skolla_scene.txt`](docs/src/authoring/scene-manifest.md) manifest, `.glb`
meshes, `.wav` audio, `.rml` UI documents, and a freestanding `wasm32`
gameplay module. The included **3D Vampire Survivors demo**
(`demos/vampire_survivors/`) runs *identically* on Unity and Godot from one
package — same `game.wasm`, same assets, same UI, not one line of host code
changed.

```text
+----------------+  raw input  +---------------------+  flat POD   +----------------+
| Host (Unity /  |  & poses    | Skolla Engine       |  snapshot   | Host renders   |
| Godot / mock)  |------------>| ECS · Jolt · WASM · |------------>| · instances UI |
| thin translator|  lock-free  | RmlUi · ozz         |  + durable  | · audio haptics|
+----------------+  SPSC rings +---------------------+  commands   +----------------+
        ^                                                               |
        +--------- NEVER: the engine queries scene state from host -----+
```

### Highlights

- **Strictly 6 exported symbols** — enforced by linker scripts and verified by an `nm` test; every per-frame byte crosses in *one* `skolla_engine_swap_and_poll()`.
- **Wait-free frame path** — triple-buffered snapshots, durable never-dropped/never-replayed command channel, cache-line-padded SPSC input/pose rings; clean under TSan/ASan/UBSan.
- **Sandboxed, batched gameplay** — zero per-entity FFI: bulk gather → one `wasm_system_update(dt, count)` → bulk scatter, under instruction/fuel budgets; traps contained; AOT via `tools/skolla_aotc.py`.
- **Deterministic everywhere** — Jolt cross-platform deterministic mode, `-ffp-contract=off`, RH Y-up canonical space, SSE4.2-only x86 baseline.
- **Cross-platform** — Desktop/Android shared library; iOS and WebGL single merged static bundle (`libskolla_engine.a`).
- **Tooling** — zero-dependency Rust CLI: `skolla new / build-dir / validate / serve`.

### Get Running

```bash
just build          # engine + tests + terminal demo
just test-all       # full CTest suite
just demo           # interactive ASCII mock host (WASD, Q)
just sync-unity     # deploy Vampire Survivors into Unity  (edit justfile paths)
just sync-godot     # ...and into Godot, from the SAME package
cargo install --path cli   # the skolla CLI
```

---

## The Road Ahead

The engine core is done and battle-tested; the *platform* around it is being
forged. These are the great works still to come (full engineering checklist:
`docs/skolla-platform-todo.md`).

### Internet Support
Today guests are hermetically sealed: **WASM modules import nothing**, and the
runtime has no sockets, no DNS, no HTTP — anywhere. The plan keeps that
sandbox intact while opening the world:
- Host-mediated **async networking commands** (`NET_OPEN / NET_SEND /
  NET_CLOSE` + completion events in the frame context), so guests never
  block and never see a socket.
- **Permission-gated by default**: `skolla_package.json` `permissions.net`
  allow-lists, deny-by-default, violations surfaced as events.
- All transports **host-side only**: HTTP(S) fetch, WebSocket, UDP relay, and
  later WebRTC — TLS keys and certs stay host-side forever; guests see bytes.

### The Game Browsers — Finished & Released
Interpreted Mode's endgame is a real **"Skolla Browser"**: the browser itself
is just another Skolla package (dogfooded RmlUi UI + a wasm system), shipped
as prebuilt per-platform binaries, where *games are the pages*:
- Browse, download, launch, switch, and uninstall games with a navigation
  stack — no restarts between games.
- A real package format: single-file **`.skollapkg`** (zip + per-file
  SHA-256 index), **ed25519 signatures**, semver + ABI compatibility gating.
- A **registry protocol** (`index.json` + CDN is enough) and
  `skolla publish`.
- Cross-game hyperlinks: a game can load another game's package
  (`LOAD_PACKAGE`), permission-gated like the network.

### Developer-Friendly Tools
Authoring against the raw ABI should feel like legend, not labor:
- **A friendly single-include C header** (`skolla.h`) that hides the ugly
  stuff — a thin, well-documented convenience layer over the 6-symbol ABI
  (window-loop scaffolding, command decoding, input building) so small hosts
  and prototypes don't hand-roll marshaling.
- A publishable **`skolla-wasm` Rust crate**: `#[repr(C)]` ABI structs and
  command builders, `cargo build --target wasm32-unknown-unknown` as the
  canonical Rust path (the CLI's `game.rs` template is the seed).
- A real **Python → wasm32 toolchain** (today `--lang python` scaffolds a
  reference-only module).
- CLI upgrades: `skolla doctor` (toolchain probes), `skolla run` (smoke-test
  a package), `skolla lint` (RML/RCSS + `.glb` sanity), watch mode, colored
  diagnostics, `clap` ergonomics.

### And Beyond
Multiplayer on the deterministic core (snapshot deltas, trusted headless
servers, rollback as research), one-click standalone builds
(`skolla build --target linux|windows|macos|android|ios|webgl`), and an
Unreal host binding.

---

## Read the Book

**Everyone working on or with Skolla should read the book.** It explains the
architecture, the contracts, the authoring workflow, and the platform plan far
better than this page can.

```bash
cargo install mdbook
mdbook serve docs --open     # live-reloading preview
mdbook build docs            # static HTML into docs/book/
```

The book covers:

| Part | Chapters |
|---|---|
| **Getting Started** | Quick start & building · Running the demos · Creating a game with the CLI |
| **Architecture & Internals** | Design philosophy · C-ABI v3 & memory layout · Concurrency, triple buffering & durable commands · ECS & hierarchy · Deterministic physics · WASM runtime & scheduler · Headless UI & input · Skeletal animation |
| **Authoring Games** | Scene manifest grammar · Writing WASM systems · AOT compilation · RmlUi HUDs · Vampire Survivors walkthrough |
| **Hosts & Deployment** | Host integration contract · Unity · Godot · Cross-platform builds |
| **Reference** | API & source map · Testing & sanitizers · Platform roadmap |

---

## License

MIT — see [LICENSE](LICENSE).
