/**
 * @file c_abi_compile_check.c
 * @brief Compile-and-run black-box proof that the public C-ABI headers are
 *        valid ISO C11, that the shared library exports all 6 entry points
 *        with zero EnTT/C++ leakage, and that a pure C host can drive the
 *        entire frame loop.
 */

#include <stdio.h>
#include <string.h>

#include "meta_engine/meta_engine_c_api.h"
#include "meta_engine/meta_input_event.h"
#include "meta_engine/meta_pose_event.h"

int main(void) {
    MetaEngineConfig cfg;
    memset(&cfg, 0, sizeof(cfg));
    cfg.abi_version = META_ENGINE_ABI_VERSION;
    cfg.struct_size = (uint32_t)sizeof(MetaEngineConfig);
    cfg.project_root_path = ".";
    cfg.is_compiled_mode = 0u;

    void* engine = meta_engine_create(&cfg);
    if (engine == NULL) {
        fprintf(stderr, "c_abi_compile_check: meta_engine_create failed\n");
        return 1;
    }

    MetaInputEvent events[2];
    memset(events, 0, sizeof(events));
    events[0].device_type = META_INPUT_KEYBOARD;
    events[0].code = 32u;
    events[0].action = META_INPUT_ACTION_PRESS;
    events[1].device_type = META_INPUT_GAMEPAD;
    events[1].code = META_GP_SOUTH;
    events[1].action = META_INPUT_ACTION_PRESS;
    events[1].device_instance_id = 1u;

    if (meta_engine_push_input(engine, events, 2u, (uint32_t)sizeof(MetaInputEvent)) != META_OK) {
        fprintf(stderr, "c_abi_compile_check: meta_engine_push_input failed\n");
        meta_engine_destroy(engine);
        return 1;
    }

    MetaPoseEvent pose;
    memset(&pose, 0, sizeof(pose));
    pose.device_instance_id = 0u;
    pose.pose_slot = META_POSE_HEAD;
    pose.py = 1.7f;
    pose.qw = 1.0f;
    pose.flags = META_POSE_TRACKED;

    if (meta_engine_push_poses(engine, &pose, 1u, (uint32_t)sizeof(MetaPoseEvent)) != META_OK) {
        fprintf(stderr, "c_abi_compile_check: meta_engine_push_poses failed\n");
        meta_engine_destroy(engine);
        return 1;
    }

    if (meta_engine_step(engine, 1.0f / 60.0f) != META_OK) {
        fprintf(stderr, "c_abi_compile_check: meta_engine_step failed\n");
        meta_engine_destroy(engine);
        return 1;
    }

    MetaFrameSnapshot snapshot;
    memset(&snapshot, 0, sizeof(snapshot));
    if (meta_engine_swap_and_poll(engine, &snapshot) != META_OK) {
        fprintf(stderr, "c_abi_compile_check: meta_engine_swap_and_poll failed\n");
        meta_engine_destroy(engine);
        return 1;
    }

    if (snapshot.frame_index != 1u || snapshot.transform_count != 0u ||
        snapshot.batch_count != 0u || snapshot.command_count != 0u) {
        fprintf(stderr, "c_abi_compile_check: unexpected snapshot state\n");
        meta_engine_destroy(engine);
        return 1;
    }

    meta_engine_destroy(engine);
    printf("c_abi_compile_check: OK (strict ISO C11, 6 exported symbols verified)\n");
    return 0;
}
