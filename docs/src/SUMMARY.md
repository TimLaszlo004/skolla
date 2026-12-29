# Summary

[Introduction](introduction.md)

# Getting Started
- [Quick Start & Building](getting-started/quickstart.md)
- [Running the Demos](getting-started/demos.md)
- [Creating a Game with the CLI](getting-started/cli-workflow.md)

# Architecture & Internals
- [Engine Architecture & Design Philosophy](architecture/overview.md)
- [C-ABI v3 Boundary & Memory Layout](architecture/c-abi.md)
- [Concurrency, Triple Buffering & Durable Commands](architecture/concurrency.md)
- [ECS & Transform Hierarchy](architecture/ecs-hierarchy.md)
- [Deterministic Physics (Jolt)](architecture/physics.md)
- [WASM Gameplay Runtime (WAMR) & Scheduler](architecture/wasm-runtime.md)
- [Headless UI (RmlUi) & Input Routing](architecture/ui-and-input.md)
- [Skeletal Animation (ozz-animation)](architecture/animation.md)

# Authoring Games
- [Scene Manifest Grammar (`skolla_scene.txt`)](authoring/scene-manifest.md)
- [Writing WASM Gameplay Systems](authoring/wasm-systems.md)
- [AOT Compilation & Sandboxing (`skolla_aotc.py`)](authoring/aot-compilation.md)
- [Building HUDs & Menus with RmlUi](authoring/rmlui-guide.md)
- [Vampire Survivors Showcase Walkthrough](authoring/vampire-survivors.md)

# Host Integrations & Deployment
- [Host Integration Contract](hosts/contract.md)
- [Unity Host Binding](hosts/unity.md)
- [Godot 4 Host Binding](hosts/godot.md)
- [Cross-Platform Builds (Desktop, WebGL, iOS)](hosts/platforms.md)

# Reference
- [Public C-ABI & Source Map](reference/api-and-source.md)
- [Testing, Sanitizers & Verification](reference/testing.md)
- [Platform Roadmap](reference/roadmap.md)
