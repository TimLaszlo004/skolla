# Isolated WAMR static build wrapper.
#
# Built inside its own CMake subdirectory so WAMR's internal add_definitions(),
# include_directories(), and CMAKE_C_FLAGS mutations stay strictly scoped and
# never leak into Skolla targets.

if(NOT DEFINED WAMR_ROOT_DIR OR NOT EXISTS "${WAMR_ROOT_DIR}/build-scripts/runtime_lib.cmake")
    message(FATAL_ERROR "WAMR_ROOT_DIR is not set or invalid: '${WAMR_ROOT_DIR}'")
endif()

# Select WAMR platform from the TARGET system (not host) so cross-builds work.
if(CMAKE_SYSTEM_NAME STREQUAL "iOS" OR APPLE)
    set(WAMR_BUILD_PLATFORM "darwin")
elseif(ANDROID)
    set(WAMR_BUILD_PLATFORM "android")
elseif(WIN32)
    set(WAMR_BUILD_PLATFORM "windows")
else()
    string(TOLOWER "${CMAKE_SYSTEM_NAME}" WAMR_BUILD_PLATFORM)
endif()

# Select WAMR target architecture from the target processor.
if(CMAKE_SYSTEM_NAME STREQUAL "iOS")
    set(WAMR_BUILD_TARGET "AARCH64")
elseif(CMAKE_SYSTEM_PROCESSOR MATCHES "^(arm64|aarch64|ARM64)")
    set(WAMR_BUILD_TARGET "AARCH64")
elseif(CMAKE_SYSTEM_PROCESSOR MATCHES "^(x86_64|AMD64|amd64)")
    set(WAMR_BUILD_TARGET "X86_64")
elseif(CMAKE_SYSTEM_PROCESSOR MATCHES "^(riscv64)")
    set(WAMR_BUILD_TARGET "RISCV64")
elseif(CMAKE_SIZEOF_VOID_P EQUAL 8)
    set(WAMR_BUILD_TARGET "X86_64")
else()
    set(WAMR_BUILD_TARGET "X86_32")
endif()

# Execution engines:
#  - Fast Interpreter: portable C, works on all platforms (including iOS W^X,
#    ASan, and TSan) for Interpreted Mode (.wasm).
#  - AOT: enabled on desktop/Android for Compiled Mode (.aot); disabled on iOS
#    where dynamic executable code mapping is restricted by App Store policy.
#  - JIT: disabled (avoids LLVM dependency and W^X issues).
#  - Libc/WASI: disabled (pure deterministic sandbox; systems talk to the
#    engine exclusively through the bulk linear-memory ABI).
#  - SIMD: disabled (preserves x86 SSE4.2 CPU baseline without pulling SIMDe).
#  - HW bound checks: disabled so WAMR NEVER installs process-global SIGSEGV
#    signal handlers inside a host game engine (Unity/Godot/Unreal) or under
#    ASan/TSan.
set(WAMR_BUILD_INTERP 1)
set(WAMR_BUILD_FAST_INTERP 1)
if(CMAKE_SYSTEM_NAME STREQUAL "iOS" OR SKOLLA_ENABLE_TSAN)
    set(WAMR_BUILD_AOT 0)
else()
    set(WAMR_BUILD_AOT 1)
endif()
set(WAMR_BUILD_JIT 0)
set(WAMR_BUILD_FAST_JIT 0)
set(WAMR_BUILD_LIBC_BUILTIN 0)
set(WAMR_BUILD_LIBC_WASI 0)
set(WAMR_BUILD_LIB_PTHREAD 0)
set(WAMR_BUILD_LIB_WASI_THREADS 0)
# Per-call instruction budget, so a guest that never returns cannot hang the
# simulation thread (interpreter only; skolla_aotc.py instruments AOT modules).
set(WAMR_BUILD_INSTRUCTION_METERING 1)
# The AOT safety marker is a custom section (see tools/skolla_aotc.py).
set(WAMR_BUILD_LOAD_CUSTOM_SECTION 1)
set(WAMR_BUILD_SIMD 0)
# LLVM 19+ (clang, rustc, zig) emits reference-types encodings by default, e.g. a
# 5-byte table index in every call_indirect; without this they fail to load.
set(WAMR_BUILD_REF_TYPES 1)
set(WAMR_BUILD_BULK_MEMORY 1)
# Keep standard 64 KiB page geometry and full max_page_count even when a guest
# module does not emit `memory.grow`, so the host can enlarge linear memory
# cleanly for its transfer arena.
set(WAMR_BUILD_MULTI_MODULE 1)
set(WAMR_BUILD_SHRUNK_MEMORY 0)
set(WAMR_DISABLE_HW_BOUND_CHECK 1)
set(WAMR_DISABLE_STACK_HW_BOUND_CHECK 1)

include("${WAMR_ROOT_DIR}/build-scripts/runtime_lib.cmake")

add_library(vmlib STATIC ${WAMR_RUNTIME_LIB_SOURCE})
set_target_properties(vmlib PROPERTIES
    POSITION_INDEPENDENT_CODE ON
    C_VISIBILITY_PRESET hidden
    CXX_VISIBILITY_PRESET hidden
    VISIBILITY_INLINES_HIDDEN ON
    # Disable IPO on vmlib assembly/C objects to avoid toolchain LTO mismatches
    # with WAMR's hand-written AOT invokeNative assembly thunks.
    INTERPROCEDURAL_OPTIMIZATION OFF
)

# Force empty WASM_RUNTIME_API_EXTERN on both WAMR and its private callers so
# ZERO WAMR symbols are ever exported from libskolla_engine on Windows/macOS/Linux.
target_compile_definitions(vmlib PUBLIC "WASM_RUNTIME_API_EXTERN=")

target_include_directories(vmlib SYSTEM INTERFACE
    "${WAMR_ROOT_DIR}/core/iwasm/include"
)

if(WIN32)
    target_link_libraries(vmlib PRIVATE ntdll)
elseif(UNIX)
    target_link_libraries(vmlib PRIVATE m Threads::Threads)
endif()

if(NOT MSVC)
    target_compile_options(vmlib PRIVATE -fvisibility=hidden -Wno-unused-function -Wno-sign-compare)
    if(SKOLLA_ENABLE_ASAN)
        # WAMR's fast-interpreter bytecode stream intentionally packs unaligned
        # immediates (WAMR's own config_common.cmake uses -fno-sanitize=alignment).
        target_compile_options(vmlib PRIVATE
            -fsanitize=address,undefined -fno-sanitize=alignment -fno-omit-frame-pointer)
    elseif(SKOLLA_ENABLE_TSAN)
        target_compile_options(vmlib PRIVATE -fsanitize=thread -fno-omit-frame-pointer)
    endif()
endif()
