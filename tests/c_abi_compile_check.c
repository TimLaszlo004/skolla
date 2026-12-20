/**
 * @file c_abi_compile_check.c
 * @brief Compile-and-run proof that the public C-ABI headers are valid ISO
 *        C11 and that the boundary is fully drivable from a plain C host
 *        (no C++ runtime knowledge required).
 *
 * Exercises: create -> push_input -> step -> swap_and_poll -> destroy.
 */

#include <stdio.h>
#include <string.h>

#include "meta_engine/meta_engine_c_api.h"
#include "meta_engine/meta_input_event.h"

int main(void) {
    void* engine = meta_engine_create(".", 0u);
    if (engine == NULL) {
        fprintf(stderr, "c_abi_compile_check: meta_engine_create failed\n");
        return 1;
    }

    MetaInputEvent events[2];
    memset(events, 0, sizeof(events));
    events[0].device_type = META_INPUT_KEYBOARD;
    events[0].code = 32u; /* space */
    events[0].action = META_INPUT_ACTION_PRESS;
    events[1].device_type = META_INPUT_MOUSE;
    events[1].code = 0u;
    events[1].action = META_INPUT_ACTION_MOVE;
    events[1].analog_x = 128.0f;
    events[1].analog_y = 64.0f;
    meta_engine_push_input(engine, events, 2u);

    meta_engine_step(engine, 1.0f / 60.0f);

    MetaFrameSnapshot snapshot;
    memset(&snapshot, 0, sizeof(snapshot));
    meta_engine_swap_and_poll(engine, &snapshot);

    /* Empty scene: the contract is zero counts with no host-side deref. */
    if (snapshot.transform_count != 0u || snapshot.command_count != 0u) {
        fprintf(stderr, "c_abi_compile_check: unexpected non-empty empty-scene snapshot\n");
        meta_engine_destroy(engine);
        return 1;
    }

    meta_engine_destroy(engine);
    printf("c_abi_compile_check: OK (headers valid C11, C host loop ran)\n");
    return 0;
}
