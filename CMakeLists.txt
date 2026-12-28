cmake_minimum_required(VERSION 3.24)

# Lowest iOS that Unity 6 and std::filesystem support. Must precede project().
if(CMAKE_SYSTEM_NAME STREQUAL "iOS" AND NOT CMAKE_OSX_DEPLOYMENT_TARGET)
    set(CMAKE_OSX_DEPLOYMENT_TARGET 13.0 CACHE STRING "Minimum iOS version")
endif()

project(meta_game_engine VERSION 0.4.0 LANGUAGES C CXX)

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

set(META_WASM_DEFAULT ON)
if(EMSCRIPTEN)
    set(META_WASM_DEFAULT OFF)
endif()
option(META_ENABLE_WASM "Build with embedded WAMR WebAssembly gameplay system runtime"
    ${META_WASM_DEFAULT})

# iOS and WebGL cannot load a shared library: Unity links the plugin into the
# player and imports it from "__Internal".
set(META_STATIC_DEFAULT OFF)
if(EMSCRIPTEN OR CMAKE_SYSTEM_NAME STREQUAL "iOS")
    set(META_STATIC_DEFAULT ON)
endif()
option(META_BUILD_STATIC "Build one static library (static/libmeta_engine.a) instead of the shared one"
    ${META_STATIC_DEFAULT})
# Emscripten: deliberately no exception flags. Objects without them link into a
# Unity player whatever its exception mode (JS and wasm exceptions do not mix).
# A C++ exception then aborts instead of returning a MetaResult; the only likely
# one is out of memory, which aborts a Unity WebGL player anyway.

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
option(META_ENABLE_LTO "Link-time optimization in Release builds" ON)
if(META_BUILD_STATIC)
    set(META_ENABLE_LTO OFF) # the archive is linked by the host's own toolchain
endif()
# The engine uses no GPU compute. Left on, Jolt would also pull in Metal (and
# shader compilation) on Apple platforms, DirectX or Vulkan elsewhere.
foreach(meta_compute DX12 VK MTL CPU_COMPUTE)
    set(JPH_USE_${meta_compute} OFF CACHE BOOL "" FORCE)
endforeach()
set(INTERPROCEDURAL_OPTIMIZATION ${META_ENABLE_LTO} CACHE BOOL "" FORCE)
# x86 baseline: SSE4.2 + POPCNT. Jolt enables AVX2 & co. by default and exports
# the flags to everything linking it, which crashes older CPUs (LZCNT would even
# silently compute wrong results there). ARM builds get no such flags anyway.
foreach(meta_isa AVX AVX2 AVX512 LZCNT TZCNT F16C FMADD)
    set(USE_${meta_isa} OFF CACHE BOOL "" FORCE)
endforeach()
set(OVERRIDE_CXX_FLAGS OFF CACHE BOOL "" FORCE)
set(ENABLE_ALL_WARNINGS OFF CACHE BOOL "" FORCE)
# Jolt's -g in every configuration makes the static bundle exceed 100 MB; Debug
# and RelWithDebInfo builds get debug info from CMake anyway.
set(GENERATE_DEBUG_SYMBOLS OFF CACHE BOOL "" FORCE)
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

# WAMR (Phase 3) — strictly PRIVATE static dependency isolated behind pImpl in
# src/wasm/wasm_runtime.cpp (zero HW signal handlers, zero exported symbols).
set(META_WASM_LIBS "")
if(META_ENABLE_WASM)
    FetchContent_Declare(wamr
        GIT_REPOSITORY https://github.com/bytecodealliance/wasm-micro-runtime.git
        GIT_TAG        WAMR-2.4.6
        GIT_SHALLOW    TRUE
        # core/ has no CMakeLists.txt so FetchContent_MakeAvailable downloads
        # WAMR without invoking its root CMakeLists.txt (we build vmlib inside
        # cmake/wamr/ with strict visibility, sanitizer, and cross-build control).
        SOURCE_SUBDIR  core
    )
    FetchContent_MakeAvailable(wamr)
    set(WAMR_ROOT_DIR "${wamr_SOURCE_DIR}")
    add_subdirectory(cmake/wamr)
    set(META_WASM_LIBS vmlib)
endif()

# ozz-animation (Phase 4) — strictly PRIVATE static dependency isolated behind
# pImpl in src/animation/animation_system.cpp (hidden visibility, no -Werror leak).
FetchContent_Declare(ozz_animation
    GIT_REPOSITORY https://github.com/guillaumeblanc/ozz-animation.git
    GIT_TAG        0.16.0
    GIT_SHALLOW    TRUE
    # include/ has no CMakeLists.txt so FetchContent_MakeAvailable fetches ozz
    # without invoking its root CMakeLists.txt (we build via cmake/ozz/).
    SOURCE_SUBDIR  include
)
FetchContent_MakeAvailable(ozz_animation)
set(OZZ_ROOT_DIR "${ozz_animation_SOURCE_DIR}")
add_subdirectory(cmake/ozz)
set(META_ANIM_LIBS ozz_animation_offline ozz_animation ozz_base)

# RmlUi (Phase 4) — strictly PRIVATE static dependency isolated behind pImpl in
# src/ui/ui_system.cpp. Uses RMLUI_FONT_ENGINE=none + built-in headless font
# engine so desktop, Android, iOS, and WebGL builds stay 100% self-contained.
set(RMLUI_SAMPLES OFF CACHE BOOL "" FORCE)
set(RMLUI_FONT_ENGINE "none" CACHE STRING "" FORCE)
set(RMLUI_LUA_BINDINGS OFF CACHE BOOL "" FORCE)
set(RMLUI_LOTTIE_PLUGIN OFF CACHE BOOL "" FORCE)
set(RMLUI_SVG_PLUGIN OFF CACHE BOOL "" FORCE)
set(RMLUI_PRECOMPILED_HEADERS OFF CACHE BOOL "" FORCE)
set(RMLUI_COMPILER_OPTIONS OFF CACHE BOOL "" FORCE)
set(RMLUI_WARNINGS_AS_ERRORS OFF CACHE BOOL "" FORCE)
FetchContent_Declare(RmlUi
    GIT_REPOSITORY https://github.com/mikke89/RmlUi.git
    GIT_TAG        6.2
    GIT_SHALLOW    TRUE
    SYSTEM
)
FetchContent_MakeAvailable(RmlUi)
set_target_properties(rmlui_core PROPERTIES
    POSITION_INDEPENDENT_CODE ON
    CXX_VISIBILITY_PRESET hidden
    VISIBILITY_INLINES_HIDDEN ON
)
if(NOT MSVC)
    target_compile_options(rmlui_core PRIVATE -fvisibility=hidden -ffp-contract=off)
    if(META_ENABLE_ASAN)
        # RmlUi's Element/ElementDocument/WidgetScroll destructors invoke helper
        # methods on parent elements mid-teardown, triggering UBSan's vptr check.
        target_compile_options(rmlui_core PRIVATE
            -fsanitize=address,undefined -fno-sanitize=vptr -fno-omit-frame-pointer)
    elseif(META_ENABLE_TSAN)
        target_compile_options(rmlui_core PRIVATE -fsanitize=thread -fno-omit-frame-pointer)
    endif()
endif()
set(META_UI_LIBS rmlui_core)

if(META_ENABLE_LTO)
    include(CheckIPOSupported)
    check_ipo_supported(RESULT META_IPO_SUPPORTED OUTPUT META_IPO_OUTPUT)
    if(META_IPO_SUPPORTED)
        set(CMAKE_INTERPROCEDURAL_OPTIMIZATION_RELEASE ON) # targets declared below
        # ozz was declared above. (RmlUi stays without: no measurable gain, and
        # link-time analysis floods the build with warnings from inside it.)
        set_property(TARGET ozz_base ozz_animation ozz_animation_offline
            PROPERTY INTERPROCEDURAL_OPTIMIZATION_RELEASE ON)
    else()
        message(WARNING "LTO not supported by this toolchain: ${META_IPO_OUTPUT}")
    endif()
endif()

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
# The validator reads ozz's private compressed key layouts.
set_source_files_properties(src/animation/ozz_validate.cpp PROPERTIES
    INCLUDE_DIRECTORIES "${OZZ_ROOT_DIR}/src")
add_library(meta_engine_core OBJECT
    src/animation/animation_system.cpp
    src/animation/ozz_validate.cpp
    src/core/demo_systems.cpp
    src/core/engine.cpp
    src/core/log.cpp
    src/core/scene_loader.cpp
    src/core/simulation_worker.cpp
    src/core/snapshot_manager.cpp
    src/core/worker_pool.cpp
    src/ecs/hierarchy.cpp
    src/physics/physics_world.cpp
    src/ui/ui_system.cpp
    src/wasm/dependency_graph.cpp
    src/wasm/wasm_runtime.cpp
)
set_target_properties(meta_engine_core PROPERTIES
    POSITION_INDEPENDENT_CODE ON
    CXX_VISIBILITY_PRESET hidden
    VISIBILITY_INLINES_HIDDEN ON
)
target_compile_definitions(meta_engine_core
    PRIVATE META_ENABLE_WASM=$<BOOL:${META_ENABLE_WASM}>
)
target_include_directories(meta_engine_core
    PRIVATE include src
)
target_link_libraries(meta_engine_core
    PRIVATE EnTT::EnTT Jolt ${META_WASM_LIBS} ${META_ANIM_LIBS} ${META_UI_LIBS} Threads::Threads
)
meta_apply_compile_flags(meta_engine_core)

if(NOT META_BUILD_STATIC)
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
if(NOT MSVC)
    # LTO generates code at link time: keep the no-FMA determinism rule there.
    target_link_options(meta_engine PRIVATE -ffp-contract=off)
endif()
target_include_directories(meta_engine
    PUBLIC  include   # public C-ABI boundary only
    PRIVATE src
)
target_link_libraries(meta_engine PRIVATE EnTT::EnTT Jolt ${META_WASM_LIBS} ${META_ANIM_LIBS} ${META_UI_LIBS} Threads::Threads)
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
endif() # NOT META_BUILD_STATIC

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
target_link_libraries(meta_engine_internal PUBLIC EnTT::EnTT Threads::Threads PRIVATE Jolt ${META_WASM_LIBS} ${META_ANIM_LIBS} ${META_UI_LIBS})
meta_apply_compile_flags(meta_engine_internal)

# ---------------------------------------------------------------------------
# Static plugin: engine + Jolt + ozz + RmlUi (+ WAMR when enabled) in one archive (iOS, WebGL).
# ---------------------------------------------------------------------------
if(META_BUILD_STATIC)
    set(META_BUNDLE ${CMAKE_BINARY_DIR}/static/libmeta_engine.a)
    set(META_BUNDLE_LIBS "$<TARGET_FILE:meta_engine_internal>|$<TARGET_FILE:Jolt>|$<TARGET_FILE:ozz_animation_offline>|$<TARGET_FILE:ozz_animation>|$<TARGET_FILE:ozz_base>|$<TARGET_FILE:rmlui_core>")
    set(META_BUNDLE_DEPS meta_engine_internal Jolt ozz_animation_offline ozz_animation ozz_base rmlui_core)
    if(META_ENABLE_WASM)
        string(APPEND META_BUNDLE_LIBS "|$<TARGET_FILE:vmlib>")
        list(APPEND META_BUNDLE_DEPS vmlib)
    endif()
    file(MAKE_DIRECTORY ${CMAKE_BINARY_DIR}/static)
    add_custom_command(OUTPUT ${META_BUNDLE}
        COMMAND ${CMAKE_COMMAND}
            -DOUT=${META_BUNDLE}
            "-DLIBS=${META_BUNDLE_LIBS}"
            -DAR=${CMAKE_AR}
            -DAPPLE=${APPLE}
            -P ${CMAKE_CURRENT_SOURCE_DIR}/cmake/merge_static.cmake
        DEPENDS ${META_BUNDLE_DEPS} ${CMAKE_CURRENT_SOURCE_DIR}/cmake/merge_static.cmake
        VERBATIM)
    add_custom_target(meta_engine_bundle ALL DEPENDS ${META_BUNDLE})
endif()

# iOS cannot run plain executables: library only.
if(CMAKE_SYSTEM_NAME STREQUAL "iOS")
    return()
endif()

# ---------------------------------------------------------------------------
# Tests (CTest).
# ---------------------------------------------------------------------------
enable_testing()

# 1. Pure ISO C11 black-box test linking the SHARED library (verifies exports,
#    hidden C++ internals, zero EnTT leakage, and full C11 compatibility), or
#    the static bundle (verifies it is self-contained).
add_executable(meta_c_abi_compile_check tests/c_abi_compile_check.c)
if(META_BUILD_STATIC)
    add_dependencies(meta_c_abi_compile_check meta_engine_bundle)
    set_target_properties(meta_c_abi_compile_check PROPERTIES LINKER_LANGUAGE CXX)
    target_compile_definitions(meta_c_abi_compile_check PRIVATE META_ENGINE_STATIC)
    target_include_directories(meta_c_abi_compile_check PRIVATE include)
    target_link_libraries(meta_c_abi_compile_check PRIVATE ${META_BUNDLE} Threads::Threads)
else()
    target_link_libraries(meta_c_abi_compile_check PRIVATE meta_engine)
endif()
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
if(UNIX AND NOT META_BUILD_STATIC AND NOT META_ENABLE_ASAN AND NOT META_ENABLE_TSAN)
    add_test(
        NAME exported_symbols
        COMMAND ${CMAKE_COMMAND}
            -DLIB_PATH=$<TARGET_FILE:meta_engine>
            -P ${CMAKE_CURRENT_SOURCE_DIR}/tests/check_exported_symbols.cmake
    )
endif()

# 2. Comprehensive Phase 1 unit, regression, and multithreaded concurrency suite.
if(NOT EMSCRIPTEN) # built on threads throughout
    add_executable(meta_phase1_tests tests/test_phase1.cpp)
    target_link_libraries(meta_phase1_tests PRIVATE meta_engine_internal Threads::Threads)
    meta_apply_compile_flags(meta_phase1_tests)
    add_test(NAME phase1 COMMAND meta_phase1_tests)
    set_tests_properties(phase1 PROPERTIES TIMEOUT 60) # a deadlock regression fails, not hangs
endif()

# 3. Comprehensive Phase 2 Jolt Physics, interpolation & async worker suite.
add_executable(meta_phase2_tests tests/test_phase2.cpp)
# Jolt: the allocation test hooks its allocator.
target_link_libraries(meta_phase2_tests PRIVATE meta_engine_internal Jolt Threads::Threads)
meta_apply_compile_flags(meta_phase2_tests)
add_test(NAME phase2 COMMAND meta_phase2_tests)
set_tests_properties(phase2 PROPERTIES TIMEOUT 60)

# 4. Comprehensive Phase 3 WAMR WASM runtime, dependency graph & linear-memory sync suite.
if(META_ENABLE_WASM)
    add_executable(meta_phase3_tests tests/test_phase3.cpp)
    target_link_libraries(meta_phase3_tests PRIVATE meta_engine_internal Threads::Threads)
    meta_apply_compile_flags(meta_phase3_tests)
    add_test(NAME phase3 COMMAND meta_phase3_tests)
    set_tests_properties(phase3 PROPERTIES TIMEOUT 60)

    # A C guest built like a game developer would (skipped without clang + wasm-ld).
    find_program(META_WASM_CLANG clang DOC "clang able to target wasm32 (with wasm-ld)")
    if(META_WASM_CLANG)
        set(meta_guest_flags --target=wasm32 -std=c11 -O2 -nostdlib -Wl,--no-entry)
        file(WRITE ${CMAKE_BINARY_DIR}/guest/probe.c "int probe;\n")
        execute_process(
            COMMAND ${META_WASM_CLANG} ${meta_guest_flags} probe.c -o probe.wasm
            WORKING_DIRECTORY ${CMAKE_BINARY_DIR}/guest
            RESULT_VARIABLE meta_guest_probe OUTPUT_QUIET ERROR_QUIET)
    endif()
    if(META_WASM_CLANG AND meta_guest_probe EQUAL 0)
        set(meta_guest_wasm ${CMAKE_BINARY_DIR}/guest/c_system.wasm)
        add_custom_command(OUTPUT ${meta_guest_wasm}
            COMMAND ${META_WASM_CLANG} ${meta_guest_flags}
                -I${CMAKE_CURRENT_SOURCE_DIR}/include -I${CMAKE_CURRENT_SOURCE_DIR}/src
                ${CMAKE_CURRENT_SOURCE_DIR}/tests/guest/c_system.c -o ${meta_guest_wasm}
            DEPENDS tests/guest/c_system.c src/wasm/wasm_abi.h
                include/meta_engine/meta_engine_c_api.h
                include/meta_engine/meta_input_event.h
                include/meta_engine/meta_pose_event.h
            VERBATIM)
        add_custom_target(meta_test_guest DEPENDS ${meta_guest_wasm})
        add_dependencies(meta_phase3_tests meta_test_guest)
        target_compile_definitions(meta_phase3_tests PRIVATE META_TEST_C_GUEST="${meta_guest_wasm}")
    else()
        message(STATUS "No wasm-capable clang (set META_WASM_CLANG): C guest test skipped")
    endif()

    # The same suite with every module compiled to AOT (skipped without wamrc).
    find_program(META_WAMRC wamrc DOC "wamrc matching the embedded WAMR version")
    find_package(Python3 COMPONENTS Interpreter QUIET)
    if(META_WAMRC AND Python3_FOUND AND NOT META_ENABLE_TSAN) # TSan builds have no AOT
        target_compile_definitions(meta_phase3_tests PRIVATE
            META_TEST_WAMRC="${META_WAMRC}"
            META_TEST_PYTHON="${Python3_EXECUTABLE}"
            META_TEST_AOTC="${CMAKE_CURRENT_SOURCE_DIR}/tools/meta_aotc.py")
        add_test(NAME phase3_aot COMMAND meta_phase3_tests --aot)
        set_tests_properties(phase3_aot PROPERTIES TIMEOUT 180)
    elseif(NOT META_ENABLE_TSAN)
        message(STATUS "wamrc or Python 3 not found: AOT tests skipped")
    endif()
endif()

# 5. Comprehensive Phase 4 RmlUi UI & ozz-animation skeletal skinning suite.
add_executable(meta_phase4_tests tests/test_phase4.cpp)
target_link_libraries(meta_phase4_tests PRIVATE meta_engine_internal Threads::Threads)
meta_apply_compile_flags(meta_phase4_tests)
add_test(NAME phase4 COMMAND meta_phase4_tests)
set_tests_properties(phase4 PROPERTIES TIMEOUT 60)

if(EMSCRIPTEN)
    # Stricter than a Unity player: a growing heap, and half of its 512 KB stack
    # (its other half is for the C# frames above the engine).
    foreach(meta_test meta_phase2_tests meta_phase4_tests meta_c_abi_compile_check)
        target_link_options(${meta_test} PRIVATE
            -sALLOW_MEMORY_GROWTH=1 -sSTACK_SIZE=256KB -sSTACK_OVERFLOW_CHECK=2)
    endforeach()
endif()

# ---------------------------------------------------------------------------
# Interactive terminal demo: mock host driving the engine through the C-ABI.
# ---------------------------------------------------------------------------
if(NOT EMSCRIPTEN)
    add_executable(meta_demo demo/terminal_demo.cpp)
    target_link_libraries(meta_demo PRIVATE meta_engine_internal)
    meta_apply_compile_flags(meta_demo)
    add_test(NAME demo_auto_scripted COMMAND meta_demo --auto 260)
endif()
