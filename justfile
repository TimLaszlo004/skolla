# Build directory used for all targets.
build_dir := "build"

# Path to the existing Unity reference demo project.
unity_project := "../../Unity/DemoEngine"

# Path to the Godot 4.8 C# demo project.
godot_project := "../../godot/demo-engine"

# Shared game content directory loaded identically by Unity and Godot.
game_dir := "demos/vampire_survivors"

# Unity's WebGL support, whose bundled Emscripten the WebGL plugin must be built with.
unity_webgl := env_var_or_default("UNITY_WEBGL", home_directory() + "/Unity/Hub/Editor/6000.5.0f1/Editor/Data/PlaybackEngines/WebGLSupport")

# Unity's bundled clang also builds the C guest used by the Phase 3 tests.
wasm_clang := unity_webgl / "BuildTools/Emscripten/llvm/clang"

# Default: show available recipes.
default:
    @just --list

# Configure the build (cached; safe to re-run).
configure:
    cmake -B {{build_dir}} -DCMAKE_BUILD_TYPE=Debug {{ if path_exists(wasm_clang) == "true" { "-DSKOLLA_WASM_CLANG='" + wasm_clang + "'" } else { "" } }}

# Build all targets (library, tests, demo).
build: configure
    cmake --build {{build_dir}} -j

# Build in Release mode (separate directory, does not clobber Debug).
build-release:
    cmake -B build-release -DCMAKE_BUILD_TYPE=Release
    cmake --build build-release -j

# Run the Phase 1 console test harness.
test: build
    {{build_dir}}/skolla_phase1_tests

# Run the Phase 2 physics & worker console test harness.
test-phase2: build
    {{build_dir}}/skolla_phase2_tests

# Run the Phase 3 WAMR WASM runtime & dependency graph test harness.
test-phase3: build
    {{build_dir}}/skolla_phase3_tests

# Run the Phase 4 RmlUi UI & ozz-animation skeletal skinning test harness.
test-phase4: build
    {{build_dir}}/skolla_phase4_tests

# Run all CTest-registered tests.
test-all: build
    ctest --test-dir {{build_dir}} --output-on-failure

# Build & test with AddressSanitizer + UndefinedBehaviorSanitizer.
test-asan:
    cmake -B build-asan -DCMAKE_BUILD_TYPE=Debug -DSKOLLA_ENABLE_ASAN=ON
    cmake --build build-asan -j
    ctest --test-dir build-asan --output-on-failure

# Build & test with ThreadSanitizer.
test-tsan:
    cmake -B build-tsan -DCMAKE_BUILD_TYPE=Debug -DSKOLLA_ENABLE_TSAN=ON
    cmake --build build-tsan -j
    ctest --test-dir build-tsan --output-on-failure

# Run the interactive terminal demo.
demo: build
    {{build_dir}}/skolla_demo

# Run the demo in scripted (CI-safe) auto mode.
demo-auto n="260": build
    {{build_dir}}/skolla_demo --auto {{n}}

# Compile a .wasm gameplay system for Compiled Mode (needs wamrc 2.4.6).
aot wasm *wamrc_args:
    python3 tools/skolla_aotc.py {{wasm}} -- {{wamrc_args}}

# Build the WebGL static plugin with Unity's own Emscripten (build-webgl/static/).
build-webgl:
    #!/usr/bin/env bash
    set -euo pipefail
    sdk="{{unity_webgl}}/BuildTools/Emscripten"
    mkdir -p build-webgl/em
    export EM_CONFIG="$PWD/build-webgl/em/config" EM_CACHE="$PWD/build-webgl/em/cache"
    printf "LLVM_ROOT='%s'\nBINARYEN_ROOT='%s'\nNODE_JS='%s'\n" "$sdk/llvm" "$sdk/binaryen" "$sdk/node/node" > "$EM_CONFIG"
    "$sdk/emscripten/emcmake" cmake -B build-webgl -DCMAKE_BUILD_TYPE=Release
    cmake --build build-webgl -j

# Run the physics tests and the ABI check as WebAssembly under node.
test-webgl: build-webgl
    ctest --test-dir build-webgl --output-on-failure

# Build the iOS device static plugin (build-ios/static/). macOS with Xcode only.
build-ios:
    cmake -B build-ios -G Xcode -DCMAKE_SYSTEM_NAME=iOS -DCMAKE_OSX_ARCHITECTURES=arm64
    cmake --build build-ios --config Release --target skolla_engine_bundle

# Build the Vampire Survivors WASM gameplay module and (re)generate 3D/audio assets.
build-game:
    python3 {{game_dir}}/tools/generate_assets.py
    "{{wasm_clang}}" --target=wasm32 -std=c11 -O2 -ffreestanding -fno-builtin -Wall -Wextra -nostdlib -Wl,--no-entry -Iinclude -Isrc {{game_dir}}/src/game.c -o {{game_dir}}/game.wasm

# Deploy the generic C# bindings, materials, shader, and shared game into Unity.
sync-unity-scripts:
    test -d {{unity_project}}/Assets
    mkdir -p {{unity_project}}/Assets/SkollaEngine/Scripts {{unity_project}}/Assets/SkollaEngine/Resources {{unity_project}}/Assets/StreamingAssets
    cp bindings/unity/*.cs {{unity_project}}/Assets/SkollaEngine/Scripts/
    cp bindings/unity/Resources/* {{unity_project}}/Assets/SkollaEngine/Resources/
    rm -rf {{unity_project}}/Assets/StreamingAssets/assets {{unity_project}}/Assets/StreamingAssets/audio {{unity_project}}/Assets/StreamingAssets/ui
    cp {{game_dir}}/skolla_scene.txt {{game_dir}}/game.wasm {{unity_project}}/Assets/StreamingAssets/
    cp -r {{game_dir}}/assets {{game_dir}}/audio {{game_dir}}/ui {{unity_project}}/Assets/StreamingAssets/

# Build Release and deploy the Linux plugin (plus bindings & game) into Unity.
sync-unity: build-release build-game sync-unity-scripts
    cp --remove-destination build-release/libskolla_engine.so {{unity_project}}/Assets/Plugins/x86_64/skolla_engine.so

# Deploy generic Godot 4.8 C# bindings, Release native plugin, and shared game into Godot.
sync-godot: build-release build-game
    test -f {{godot_project}}/project.godot
    mkdir -p {{godot_project}}/scripts/SkollaEngine {{godot_project}}/bin {{godot_project}}/game
    cp bindings/godot/*.cs {{godot_project}}/scripts/SkollaEngine/
    cp --remove-destination build-release/libskolla_engine.so {{godot_project}}/bin/libskolla_engine.so
    rm -rf {{godot_project}}/game/assets {{godot_project}}/game/audio {{godot_project}}/game/ui
    cp {{game_dir}}/skolla_scene.txt {{game_dir}}/game.wasm {{godot_project}}/game/
    cp -r {{game_dir}}/assets {{game_dir}}/audio {{game_dir}}/ui {{godot_project}}/game/
    touch {{godot_project}}/game/.gdignore
    dotnet build {{godot_project}}/DemoEngine.csproj

# Same for the WebGL player.
sync-unity-webgl: build-webgl sync-unity-scripts
    mkdir -p {{unity_project}}/Assets/Plugins/WebGL
    cp build-webgl/static/libskolla_engine.a {{unity_project}}/Assets/Plugins/WebGL/

# Same for iOS (run on the Mac).
sync-unity-ios: build-ios sync-unity-scripts
    mkdir -p {{unity_project}}/Assets/Plugins/iOS
    cp build-ios/static/libskolla_engine.a {{unity_project}}/Assets/Plugins/iOS/

# Remove all build directories.
clean:
    rm -rf {{build_dir}} build-release build-asan build-tsan build-webgl build-ios

# Regenerate the build dir from scratch (fetch deps again).
rebuild: clean
    @just build
