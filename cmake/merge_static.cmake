# Merges static libraries into one archive.
#   cmake -DOUT=<lib> -DLIBS=<a|b|...> -DAR=<ar> -DAPPLE=<bool> -P merge_static.cmake
string(REPLACE "|" ";" LIBS "${LIBS}")
file(REMOVE "${OUT}")
if(APPLE)
    execute_process(COMMAND xcrun libtool -static -o "${OUT}" ${LIBS}
        RESULT_VARIABLE result)
else()
    # An MRI script for GNU ar, llvm-ar or emar. Paths must not contain spaces.
    set(script "create ${OUT}\n")
    foreach(lib IN LISTS LIBS)
        string(APPEND script "addlib ${lib}\n")
    endforeach()
    string(APPEND script "save\nend\n")
    file(WRITE "${OUT}.mri" "${script}")
    execute_process(COMMAND "${AR}" -M INPUT_FILE "${OUT}.mri"
        RESULT_VARIABLE result)
endif()
if(NOT result EQUAL 0)
    message(FATAL_ERROR "merging static libraries into ${OUT} failed: ${result}")
endif()
