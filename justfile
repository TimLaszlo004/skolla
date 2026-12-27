# Build directory used for all targets.
build_dir := "build"

# Path to the existing Unity reference demo project.
unity_project := "../../Unity/DemoEngine"

# Default: show available recipes.
default:
    @just --list

# Configure the build (cached; safe to re-run).
configure:
    cmake -B {{build_dir}} -DCMAKE_BUILD_TYPE=Debug

# Build all targets (library, tests, demo).
build: configure
    cmake --build {{build_dir}} -j

# Build in Release mode (separate directory, does not clobber Debug).
build-release:
    cmake -B build-release -DCMAKE_BUILD_TYPE=Release
    cmake --build build-release -j

# Run the Phase 1 console test harness.
test: build
    {{build_dir}}/meta_phase1_tests

# Run the Phase 2 physics & worker console test harness.
test-phase2: build
    {{build_dir}}/meta_phase2_tests

# Run all CTest-registered tests.
test-all: build
    ctest --test-dir {{build_dir}} --output-on-failure

# Build & test with AddressSanitizer + UndefinedBehaviorSanitizer.
test-asan:
    cmake -B build-asan -DCMAKE_BUILD_TYPE=Debug -DMETA_ENABLE_ASAN=ON
    cmake --build build-asan -j
    ctest --test-dir build-asan --output-on-failure

# Build & test with ThreadSanitizer.
test-tsan:
    cmake -B build-tsan -DCMAKE_BUILD_TYPE=Debug -DMETA_ENABLE_TSAN=ON
    cmake --build build-tsan -j
    ctest --test-dir build-tsan --output-on-failure

# Run the interactive terminal demo.
demo: build
    {{build_dir}}/meta_demo

# Run the demo in scripted (CI-safe) auto mode.
demo-auto n="260": build
    {{build_dir}}/meta_demo --auto {{n}}

# Build Release and deploy the native plugin and C# bindings into the Unity demo.
sync-unity: build-release
    test -d {{unity_project}}/Assets
    cp build-release/libmeta_engine.so {{unity_project}}/Assets/Plugins/x86_64/meta_engine.so
    cp bindings/unity/MetaHost.cs bindings/unity/MetaInstancedRenderer.cs bindings/unity/MetaNative.cs bindings/unity/MetaUnityDemo.cs {{unity_project}}/Assets/MetaEngine/Scripts/
    cp bindings/unity/meta_scene.txt {{unity_project}}/Assets/StreamingAssets/meta_scene.txt

# Remove all build directories.
clean:
    rm -rf {{build_dir}} build-release build-asan build-tsan

# Regenerate the build dir from scratch (fetch deps again).
rebuild: clean
    @just build
