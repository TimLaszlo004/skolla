# Isolated ozz-animation static build wrapper.
#
# Built inside its own CMake subdirectory so ozz's internal -Werror and output
# directory overrides never leak into Skolla targets, and so hidden symbol
# visibility, PIC, -ffp-contract=off, and sanitizer flags match the engine.

if(NOT DEFINED OZZ_ROOT_DIR OR NOT EXISTS "${OZZ_ROOT_DIR}/include/ozz/animation/runtime/skeleton.h")
    message(FATAL_ERROR "OZZ_ROOT_DIR is not set or invalid: '${OZZ_ROOT_DIR}'")
endif()

function(skolla_ozz_configure_target target_name)
    set_target_properties(${target_name} PROPERTIES
        POSITION_INDEPENDENT_CODE ON
        CXX_VISIBILITY_PRESET hidden
        VISIBILITY_INLINES_HIDDEN ON
    )
    target_include_directories(${target_name}
        PRIVATE "${OZZ_ROOT_DIR}/src"
    )
    target_include_directories(${target_name} SYSTEM PUBLIC
        "${OZZ_ROOT_DIR}/include"
    )
    if(NOT MSVC)
        target_compile_options(${target_name} PRIVATE
            -fvisibility=hidden
            -ffp-contract=off
            -Wno-ignored-attributes
        )
        # Same x86 baseline as the engine and Jolt (universal Apple builds that
        # include arm64 keep the compiler default).
        if(CMAKE_SYSTEM_PROCESSOR MATCHES "^(x86_64|AMD64|amd64|i[3-6]86|x86)$"
                AND NOT EMSCRIPTEN AND NOT CMAKE_OSX_ARCHITECTURES MATCHES "arm64")
            target_compile_options(${target_name} PRIVATE -msse4.2 -mpopcnt)
        endif()
        if(SKOLLA_ENABLE_ASAN)
            # ozz's MemoryStream calls memcpy(..., nullptr, 0) on empty buffers
            # during initial resize/read.
            target_compile_options(${target_name} PRIVATE
                -fsanitize=address,undefined -fno-sanitize=nonnull-attribute -fno-omit-frame-pointer)
        elseif(SKOLLA_ENABLE_TSAN)
            target_compile_options(${target_name} PRIVATE
                -fsanitize=thread -fno-omit-frame-pointer)
        endif()
    else()
        target_compile_definitions(${target_name} PRIVATE _CRT_SECURE_NO_WARNINGS)
        target_compile_options(${target_name} PUBLIC /wd4251)
    endif()
endfunction()

add_library(ozz_base STATIC
    "${OZZ_ROOT_DIR}/src/base/memory/allocator.cc"
    "${OZZ_ROOT_DIR}/src/base/platform.cc"
    "${OZZ_ROOT_DIR}/src/base/log.cc"
    "${OZZ_ROOT_DIR}/src/base/containers/string_archive.cc"
    "${OZZ_ROOT_DIR}/src/base/encode/group_varint.cc"
    "${OZZ_ROOT_DIR}/src/base/io/archive.cc"
    "${OZZ_ROOT_DIR}/src/base/io/stream.cc"
    "${OZZ_ROOT_DIR}/src/base/maths/box.cc"
    "${OZZ_ROOT_DIR}/src/base/maths/simd_math.cc"
    "${OZZ_ROOT_DIR}/src/base/maths/math_archive.cc"
    "${OZZ_ROOT_DIR}/src/base/maths/soa_math_archive.cc"
    "${OZZ_ROOT_DIR}/src/base/maths/simd_math_archive.cc"
)
skolla_ozz_configure_target(ozz_base)

add_library(ozz_animation STATIC
    "${OZZ_ROOT_DIR}/src/animation/runtime/animation.cc"
    "${OZZ_ROOT_DIR}/src/animation/runtime/animation_utils.cc"
    "${OZZ_ROOT_DIR}/src/animation/runtime/blending_job.cc"
    "${OZZ_ROOT_DIR}/src/animation/runtime/ik_aim_job.cc"
    "${OZZ_ROOT_DIR}/src/animation/runtime/ik_two_bone_job.cc"
    "${OZZ_ROOT_DIR}/src/animation/runtime/local_to_model_job.cc"
    "${OZZ_ROOT_DIR}/src/animation/runtime/motion_blending_job.cc"
    "${OZZ_ROOT_DIR}/src/animation/runtime/sampling_job.cc"
    "${OZZ_ROOT_DIR}/src/animation/runtime/skeleton.cc"
    "${OZZ_ROOT_DIR}/src/animation/runtime/skeleton_utils.cc"
    "${OZZ_ROOT_DIR}/src/animation/runtime/track.cc"
    "${OZZ_ROOT_DIR}/src/animation/runtime/track_sampling_job.cc"
    "${OZZ_ROOT_DIR}/src/animation/runtime/track_triggering_job.cc"
)
target_link_libraries(ozz_animation PUBLIC ozz_base)
skolla_ozz_configure_target(ozz_animation)

add_library(ozz_animation_offline STATIC
    "${OZZ_ROOT_DIR}/src/animation/offline/raw_animation.cc"
    "${OZZ_ROOT_DIR}/src/animation/offline/raw_animation_archive.cc"
    "${OZZ_ROOT_DIR}/src/animation/offline/raw_animation_utils.cc"
    "${OZZ_ROOT_DIR}/src/animation/offline/animation_builder.cc"
    "${OZZ_ROOT_DIR}/src/animation/offline/animation_optimizer.cc"
    "${OZZ_ROOT_DIR}/src/animation/offline/additive_animation_builder.cc"
    "${OZZ_ROOT_DIR}/src/animation/offline/motion_extractor.cc"
    "${OZZ_ROOT_DIR}/src/animation/offline/raw_skeleton.cc"
    "${OZZ_ROOT_DIR}/src/animation/offline/raw_skeleton_archive.cc"
    "${OZZ_ROOT_DIR}/src/animation/offline/skeleton_builder.cc"
    "${OZZ_ROOT_DIR}/src/animation/offline/raw_track.cc"
    "${OZZ_ROOT_DIR}/src/animation/offline/raw_track_utils.cc"
    "${OZZ_ROOT_DIR}/src/animation/offline/track_builder.cc"
    "${OZZ_ROOT_DIR}/src/animation/offline/track_optimizer.cc"
)
target_link_libraries(ozz_animation_offline PUBLIC ozz_animation)
skolla_ozz_configure_target(ozz_animation_offline)
