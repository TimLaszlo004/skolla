cmake_minimum_required(VERSION 3.24)
project(meta_game_engine VERSION 0.1.0 LANGUAGES C CXX)

# ---------------------------------------------------------------------------
# Global language / standard settings.
# C++20 is mandated by the architecture plan; C11 keeps the public C-ABI header
# compilable by strict C compilers (Unity/Unreal native plugin builds).
# ---------------------------------------------------------------------------
set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)
set(CMAKE_C_STANDARD 11)
set(CMAKE_C_STANDARD_REQUIRED ON)
set(CMAKE_C_EXTENSIONS OFF)

# ---------------------------------------------------------------------------
# Dependencies (declarative FetchContent, no manual Makefile editing).
# ---------------------------------------------------------------------------
include(FetchContent)

FetchContent_Declare(entt
    GIT_REPOSITORY https://github.com/skypjack/entt.git
    GIT_TAG        v3.15.0
    GIT_SHALLOW    TRUE
    SYSTEM               # headers are third-party: keep -Wall/-Wextra clean
)
FetchContent_MakeAvailable(entt)

# ---------------------------------------------------------------------------
# Core engine shared library (Windows .dll / Linux .so / macOS .dylib).
# ---------------------------------------------------------------------------
add_library(meta_engine SHARED
    src/api/meta_engine_c_api.cpp
    src/core/demo_systems.cpp
    src/core/engine.cpp
    src/core/scene_loader.cpp
    src/core/snapshot_manager.cpp
    src/ecs/hierarchy.cpp
)

target_include_directories(meta_engine
    PUBLIC  include   # public C-ABI boundary
    PRIVATE src       # internal implementation headers
)

target_link_libraries(meta_engine
    PUBLIC EnTT::EnTT
)

# High warning bar for a foundational, human-reviewed codebase.
if(MSVC)
    target_compile_options(meta_engine PRIVATE /W4 /permissive-)
else()
    target_compile_options(meta_engine PRIVATE -Wall -Wextra -Wpedantic -Wshadow -Wconversion)
endif()

# ---------------------------------------------------------------------------
# Phase 1 console test harness.
# Links the shared library and reaches into internal headers (src/) to
# author a scene, then drives the entire flow through the public C-ABI.
# ---------------------------------------------------------------------------
enable_testing()

add_executable(meta_phase1_tests tests/test_phase1.cpp)
target_include_directories(meta_phase1_tests PRIVATE src)
target_link_libraries(meta_phase1_tests PRIVATE meta_engine)
if(MSVC)
    target_compile_options(meta_phase1_tests PRIVATE /W4 /permissive-)
else()
    target_compile_options(meta_phase1_tests PRIVATE -Wall -Wextra -Wpedantic -Wshadow -Wconversion)
endif()
add_test(NAME phase1 COMMAND meta_phase1_tests)

# Compile-only check proving the C-ABI headers are valid ISO C11.
add_executable(meta_c_abi_compile_check tests/c_abi_compile_check.c)
target_link_libraries(meta_c_abi_compile_check PRIVATE meta_engine)

# ---------------------------------------------------------------------------
# Interactive terminal demo: a "mock host" driving the engine through the
# public C-ABI (WASD input, ASCII rasterizer, lifecycle command log).
# `meta_demo --auto N` runs a deterministic scripted session (CI-safe).
# ---------------------------------------------------------------------------
add_executable(meta_demo demo/terminal_demo.cpp)
target_include_directories(meta_demo PRIVATE src)
target_link_libraries(meta_demo PRIVATE meta_engine)
if(MSVC)
    target_compile_options(meta_demo PRIVATE /W4 /permissive-)
else()
    target_compile_options(meta_demo PRIVATE -Wall -Wextra -Wpedantic -Wshadow -Wconversion)
endif()
add_test(NAME demo_auto_scripted COMMAND meta_demo --auto 260)
