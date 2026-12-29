# Verifies that the shared library exports strictly the 6 public C-ABI symbols
# (no leaked weak std:: templates, typeinfo, or internal EnTT/C++ symbols).

if(NOT DEFINED LIB_PATH OR NOT EXISTS "${LIB_PATH}")
    message(FATAL_ERROR "LIB_PATH not provided or does not exist: ${LIB_PATH}")
endif()

find_program(NM_EXECUTABLE nm)
if(NOT NM_EXECUTABLE)
    message(FATAL_ERROR "nm not found")
endif()

if(APPLE)
    execute_process(
        COMMAND "${NM_EXECUTABLE}" -gU --defined-only "${LIB_PATH}"
        OUTPUT_VARIABLE NM_OUT
        RESULT_VARIABLE NM_RES
    )
else()
    execute_process(
        COMMAND "${NM_EXECUTABLE}" -D --defined-only --format=posix "${LIB_PATH}"
        OUTPUT_VARIABLE NM_OUT
        RESULT_VARIABLE NM_RES
    )
endif()

if(NOT NM_RES EQUAL 0)
    message(FATAL_ERROR "nm failed with exit code ${NM_RES}")
endif()

set(EXPECTED
    "skolla_engine_create"
    "skolla_engine_destroy"
    "skolla_engine_push_input"
    "skolla_engine_push_poses"
    "skolla_engine_step"
    "skolla_engine_swap_and_poll"
)

set(FOUND "")
string(REPLACE "\n" ";" LINES "${NM_OUT}")
foreach(LINE IN LISTS LINES)
    string(STRIP "${LINE}" LINE)
    if(LINE STREQUAL "")
        continue()
    endif()
    # POSIX format: "<name> <type> <addr> <size>"
    if(LINE MATCHES "^([^ ]+) ([A-Za-z])")
        set(SYM "${CMAKE_MATCH_1}")
        set(TYPE "${CMAKE_MATCH_2}")
        # Ignore ELF linker-generated section/runtime metadata if present
        if(SYM MATCHES "^(__bss_start|_edata|_end|_fini|_init)$")
            continue()
        endif()
        # Strip leading underscore on macOS
        if(APPLE AND SYM MATCHES "^_(.*)$")
            set(SYM "${CMAKE_MATCH_1}")
        endif()
        list(APPEND FOUND "${SYM}")
    endif()
endforeach()

list(SORT FOUND)
list(SORT EXPECTED)

if(NOT "${FOUND}" STREQUAL "${EXPECTED}")
    message(FATAL_ERROR
        "Exported symbol table mismatch!\n"
        "  Expected: ${EXPECTED}\n"
        "  Found:    ${FOUND}")
endif()

message(STATUS "Exported symbol check passed: strictly 6 C-ABI symbols exported.")
