cmake_minimum_required(VERSION 3.24)
project(meta_game_engine VERSION 0.2.0 LANGUAGES C CXX)

# ---------------------------------------------------------------------------
# Global language / standard settings.
# C++20 is mandated by the architecture plan; C11 keeps the public C-ABI
# headers compilable by strict ISO C compilers.
# ---------------------------------------------------------------------------
set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)
set(CMAKE_C_STANDARD 11)
set(CMAKE_C_STANDARD_REQUIRED ON)
set(CMAKE_C_EXTENSIONS OFF)

option(META_ENABLE_ASAN "Build with AddressSanitizer + UndefinedBehaviorSanitizer" OFF)
option(META_ENABLE_TSAN "Build with ThreadSanitizer" OFF)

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

# Jolt Physics (Phase 2) — strictly PRIVATE static dependency in deterministic mode.
set(TARGET_UNIT_TESTS OFF CACHE BOOL "" FORCE)
set(TARGET_HELLO_WORLD OFF CACHE BOOL "" FORCE)
set(TARGET_PERFORMANCE_TEST OFF CACHE BOOL "" FORCE)
set(TARGET_SAMPLES OFF CACHE BOOL "" FORCE)
set(TARGET_VIEWER OFF CACHE BOOL "" FORCE)
set(BUILD_SHARED_LIBS OFF CACHE BOOL "" FORCE)
set(USE_STATIC_MSVC_RUNTIME_LIBRARY OFF CACHE BOOL "" FORCE)
set(INTERPROCEDURAL_OPTIMIZATION OFF CACHE BOOL "" FORCE)
set(OVERRIDE_CXX_FLAGS OFF CACHE BOOL "" FORCE)
set(ENABLE_ALL_WARNINGS OFF CACHE BOOL "" FORCE)
set(DEBUG_RENDERER_IN_DEBUG_AND_RELEASE OFF CACHE BOOL "" FORCE)
set(PROFILER_IN_DEBUG_AND_RELEASE OFF CACHE BOOL "" FORCE)
set(ENABLE_OBJECT_STREAM OFF CACHE BOOL "" FORCE)
set(CPP_RTTI_ENABLED ON CACHE BOOL "" FORCE)
set(CROSS_PLATFORM_DETERMINISTIC ON CACHE BOOL "" FORCE)
set(CMAKE_POSITION_INDEPENDENT_CODE ON)

FetchContent_Declare(JoltPhysics
    GIT_REPOSITORY https://github.com/jrouwe/JoltPhysics.git
    GIT_TAG        v5.7.0
    GIT_SHALLOW    TRUE
    SOURCE_SUBDIR  Build
    SYSTEM
)
FetchContent_MakeAvailable(JoltPhysics)

set_target_properties(Jolt PROPERTIES
    POSITION_INDEPENDENT_CODE ON
    CXX_VISIBILITY_PRESET hidden
    VISIBILITY_INLINES_HIDDEN ON
)
if(NOT MSVC)
    if(META_ENABLE_ASAN)
        target_compile_options(Jolt PRIVATE -fsanitize=address,undefined -fno-omit-frame-pointer)
    elseif(META_ENABLE_TSAN)
        target_compile_options(Jolt PRIVATE -fsanitize=thread -fno-omit-frame-pointer)
    endif()
endif()

find_package(Threads REQUIRED)

# ---------------------------------------------------------------------------
# Shared warning and sanitizer helper.
# ---------------------------------------------------------------------------
function(meta_apply_compile_flags target_name)
    if(MSVC)
        target_compile_options(${target_name} PRIVATE /W4 /permissive-)
    else()
        target_compile_options(${target_name} PRIVATE
            -Wall -Wextra -Wpedantic -Wshadow -Wconversion
            # Engine math feeds Jolt: forbid FMA fusing (as Jolt does in
            # deterministic mode) so results match across CPU architectures.
            -ffp-contract=off)
        if(META_ENABLE_ASAN)
            target_compile_options(${target_name} PRIVATE -fsanitize=address,undefined -fno-omit-frame-pointer)
            target_link_options(${target_name} PRIVATE -fsanitize=address,undefined)
        elseif(META_ENABLE_TSAN)
            target_compile_options(${target_name} PRIVATE -fsanitize=thread -fno-omit-frame-pointer)
            target_link_options(${target_name} PRIVATE -fsanitize=thread)
        endif()
    endif()
endfunction()

# ---------------------------------------------------------------------------
# Internal core objects (compiled once with PIC, reused by the shared C-ABI
# library and by internal white-box test/demo targets).
# ---------------------------------------------------------------------------
add_library(meta_engine_core OBJECT
    src/core/demo_systems.cpp
    src/core/engine.cpp
    src/core/log.cpp
    src/core/scene_loader.cpp
    src/core/simulation_worker.cpp
    src/core/snapshot_manager.cpp
    src/ecs/hierarchy.cpp
    src/physics/physics_world.cpp
)
set_target_properties(meta_engine_core PROPERTIES
    POSITION_INDEPENDENT_CODE ON
    CXX_VISIBILITY_PRESET hidden
    VISIBILITY_INLINES_HIDDEN ON
)
target_include_directories(meta_engine_core
    PRIVATE include src
)
target_link_libraries(meta_engine_core
    PRIVATE EnTT::EnTT Jolt Threads::Threads
)
meta_apply_compile_flags(meta_engine_core)

# ---------------------------------------------------------------------------
# Public engine shared library (Windows .dll / Linux .so / macOS .dylib).
# Exports ONLY the 6 C-ABI entry points; EnTT, Jolt, and all C++ internals
# stay strictly PRIVATE and hidden.
# ---------------------------------------------------------------------------
add_library(meta_engine SHARED
    $<TARGET_OBJECTS:meta_engine_core>
    src/api/meta_engine_c_api.cpp
)
set_target_properties(meta_engine PROPERTIES
    CXX_VISIBILITY_PRESET hidden
    C_VISIBILITY_PRESET hidden
    VISIBILITY_INLINES_HIDDEN ON
)
target_compile_definitions(meta_engine PRIVATE META_ENGINE_BUILDING)
target_include_directories(meta_engine
    PUBLIC  include   # public C-ABI boundary only
    PRIVATE src
)
target_link_libraries(meta_engine PRIVATE EnTT::EnTT Jolt Threads::Threads)
meta_apply_compile_flags(meta_engine)

# Enforce the strict 6-symbol C-ABI export table (hides weak std:: templates
# and typeinfo that -fvisibility=hidden alone does not suppress).
if(APPLE)
    target_link_options(meta_engine PRIVATE
        "-Wl,-exported_symbols_list,${CMAKE_CURRENT_SOURCE_DIR}/src/api/meta_engine.exp")
    set_target_properties(meta_engine PROPERTIES
        LINK_DEPENDS "${CMAKE_CURRENT_SOURCE_DIR}/src/api/meta_engine.exp")
elseif(UNIX)
    target_link_options(meta_engine PRIVATE
        "-Wl,--version-script=${CMAKE_CURRENT_SOURCE_DIR}/src/api/meta_engine.map")
    set_target_properties(meta_engine PROPERTIES
        LINK_DEPENDS "${CMAKE_CURRENT_SOURCE_DIR}/src/api/meta_engine.map")
endif()

# ---------------------------------------------------------------------------
# Internal static library for white-box tests and the mock-host demo that
# author scenes via internal C++ headers while driving the public C-ABI.
# ---------------------------------------------------------------------------
add_library(meta_engine_internal STATIC
    $<TARGET_OBJECTS:meta_engine_core>
    src/api/meta_engine_c_api.cpp
)
target_compile_definitions(meta_engine_internal PUBLIC META_ENGINE_STATIC)
target_include_directories(meta_engine_internal PUBLIC include src)
target_link_libraries(meta_engine_internal PUBLIC EnTT::EnTT Threads::Threads PRIVATE Jolt)
meta_apply_compile_flags(meta_engine_internal)

# ---------------------------------------------------------------------------
# Tests (CTest).
# ---------------------------------------------------------------------------
enable_testing()

# 1. Pure ISO C11 black-box test linking the SHARED library (verifies exports,
#    hidden C++ internals, zero EnTT leakage, and full C11 compatibility).
add_executable(meta_c_abi_compile_check tests/c_abi_compile_check.c)
target_link_libraries(meta_c_abi_compile_check PRIVATE meta_engine)
if(NOT MSVC)
    target_compile_options(meta_c_abi_compile_check PRIVATE -Wall -Wextra -Wpedantic)
    if(META_ENABLE_ASAN)
        target_compile_options(meta_c_abi_compile_check PRIVATE -fsanitize=address,undefined)
        target_link_options(meta_c_abi_compile_check PRIVATE -fsanitize=address,undefined)
    elseif(META_ENABLE_TSAN)
        target_compile_options(meta_c_abi_compile_check PRIVATE -fsanitize=thread)
        target_link_options(meta_c_abi_compile_check PRIVATE -fsanitize=thread)
    endif()
endif()
add_test(NAME c_abi_check COMMAND meta_c_abi_compile_check)

# 1b. Verify the shared library exports strictly the 6 public C-ABI symbols.
if(UNIX AND NOT META_ENABLE_ASAN AND NOT META_ENABLE_TSAN)
    add_test(
        NAME exported_symbols
        COMMAND ${CMAKE_COMMAND}
            -DLIB_PATH=$<TARGET_FILE:meta_engine>
            -P ${CMAKE_CURRENT_SOURCE_DIR}/tests/check_exported_symbols.cmake
    )
endif()

# 2. Comprehensive Phase 1 unit, regression, and multithreaded concurrency suite.
add_executable(meta_phase1_tests tests/test_phase1.cpp)
target_link_libraries(meta_phase1_tests PRIVATE meta_engine_internal Threads::Threads)
meta_apply_compile_flags(meta_phase1_tests)
add_test(NAME phase1 COMMAND meta_phase1_tests)
set_tests_properties(phase1 PROPERTIES TIMEOUT 60) # a deadlock regression fails, not hangs

# 3. Comprehensive Phase 2 Jolt Physics, interpolation & async worker suite.
add_executable(meta_phase2_tests tests/test_phase2.cpp)
target_link_libraries(meta_phase2_tests PRIVATE meta_engine_internal Threads::Threads)
meta_apply_compile_flags(meta_phase2_tests)
add_test(NAME phase2 COMMAND meta_phase2_tests)
set_tests_properties(phase2 PROPERTIES TIMEOUT 60)

# ---------------------------------------------------------------------------
# Interactive terminal demo: mock host driving the engine through the C-ABI.
# ---------------------------------------------------------------------------
add_executable(meta_demo demo/terminal_demo.cpp)
target_link_libraries(meta_demo PRIVATE meta_engine_internal)
meta_apply_compile_flags(meta_demo)
add_test(NAME demo_auto_scripted COMMAND meta_demo --auto 260)
