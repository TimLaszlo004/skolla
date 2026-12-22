# Build directory used for all targets.
build_dir := "build"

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

# Run all CTest-registered tests.
test-all: build
    ctest --test-dir {{build_dir}} --output-on-failure

# Run the interactive terminal demo.
demo: build
    {{build_dir}}/meta_demo

# Run the demo in scripted (CI-safe) auto mode.
demo-auto n="260": build
    {{build_dir}}/meta_demo --auto {{n}}

# Remove all build directories.
clean:
    rm -rf {{build_dir}} build-release

# Regenerate the build dir from scratch (fetch deps again).
rebuild: clean
    @just build
