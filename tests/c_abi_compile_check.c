/**
 * @file c_abi_compile_check.c
 * @brief Compile-and-run black-box proof that the public C-ABI headers are
 *        valid ISO C11, that the shared library exports all 6 entry points
 *        with zero EnTT/C++ leakage, and that a pure C host can drive the
 *        entire frame loop.
 */

#include <stdio.h>
#include <string.h>

#include "skolla_engine/skolla_engine_c_api.h"
#include "skolla_engine/skolla_input_event.h"
#include "skolla_engine/skolla_pose_event.h"

int main(void) {
    SkollaEngineConfig cfg;
    memset(&cfg, 0, sizeof(cfg));
    cfg.abi_version = SKOLLA_ENGINE_ABI_VERSION;
    cfg.struct_size = (uint32_t)sizeof(SkollaEngineConfig);
    cfg.project_root_path = ".";
    cfg.is_compiled_mode = 0u;

    void* engine = skolla_engine_create(&cfg);
    if (engine == NULL) {
        fprintf(stderr, "c_abi_compile_check: skolla_engine_create failed\n");
        return 1;
    }

    SkollaInputEvent events[2];
    memset(events, 0, sizeof(events));
    events[0].device_type = SKOLLA_INPUT_KEYBOARD;
    events[0].code = SKOLLA_KEY_SPACE;
    events[0].action = SKOLLA_INPUT_ACTION_PRESS;
    events[1].device_type = SKOLLA_INPUT_GAMEPAD;
    events[1].code = SKOLLA_GP_SOUTH;
    events[1].action = SKOLLA_INPUT_ACTION_PRESS;
    events[1].device_instance_id = 1u;

    if (skolla_engine_push_input(engine, events, 2u, (uint32_t)sizeof(SkollaInputEvent)) != SKOLLA_OK) {
        fprintf(stderr, "c_abi_compile_check: skolla_engine_push_input failed\n");
        skolla_engine_destroy(engine);
        return 1;
    }

    SkollaPoseEvent pose;
    memset(&pose, 0, sizeof(pose));
    pose.device_instance_id = 0u;
    pose.pose_slot = SKOLLA_POSE_HEAD;
    pose.py = 1.7f;
    pose.qw = 1.0f;
    pose.flags = SKOLLA_POSE_TRACKED;

    if (skolla_engine_push_poses(engine, &pose, 1u, (uint32_t)sizeof(SkollaPoseEvent)) != SKOLLA_OK) {
        fprintf(stderr, "c_abi_compile_check: skolla_engine_push_poses failed\n");
        skolla_engine_destroy(engine);
        return 1;
    }

    if (skolla_engine_step(engine, 1.0f / 60.0f) != SKOLLA_OK) {
        fprintf(stderr, "c_abi_compile_check: skolla_engine_step failed\n");
        skolla_engine_destroy(engine);
        return 1;
    }

    SkollaFrameSnapshot snapshot;
    memset(&snapshot, 0, sizeof(snapshot));
    if (skolla_engine_swap_and_poll(engine, &snapshot) != SKOLLA_OK) {
        fprintf(stderr, "c_abi_compile_check: skolla_engine_swap_and_poll failed\n");
        skolla_engine_destroy(engine);
        return 1;
    }

    if (snapshot.frame_index != 1u || snapshot.transform_count != 0u ||
        snapshot.batch_count != 0u || snapshot.command_count != 0u) {
        fprintf(stderr, "c_abi_compile_check: unexpected snapshot state\n");
        skolla_engine_destroy(engine);
        return 1;
    }

    skolla_engine_destroy(engine);
    printf("c_abi_compile_check: OK (strict ISO C11, C host loop ran)\n");
    return 0;
}
