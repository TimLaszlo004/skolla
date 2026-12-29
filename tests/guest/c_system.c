/*
 * A gameplay system written in C, built by the test suite with a stock
 * clang/wasm-ld toolchain:
 *
 *   clang --target=wasm32 -O2 -nostdlib -Wl,--no-entry \
 *         -Iinclude -Isrc tests/guest/c_system.c -o c_system.wasm
 *
 * Per entity: py += ScriptData.f[0] * dt (or -= when ScriptData.u1 is odd) and
 * u0 += 1. ScriptData.flags == 0xDEAD makes it loop forever.
 */

#include "wasm/wasm_abi.h"

#define GUEST_EXPORT(name) __attribute__((export_name(name)))

static const SkollaWasmFrameContext* g_ctx;

static const SkollaWasmSystemDesc g_desc = {
    .abi_version = SKOLLA_WASM_ABI_VERSION,
    .struct_size = sizeof(SkollaWasmSystemDesc),
    .read_mask = SKOLLA_WASM_COMP_LOCAL_TRANSFORM | SKOLLA_WASM_COMP_SCRIPT_DATA,
    .write_mask = SKOLLA_WASM_COMP_LOCAL_TRANSFORM | SKOLLA_WASM_COMP_SCRIPT_DATA,
    .name = "CGuest",
};

typedef float (*Op)(float, float);
static float op_add(float a, float b) { return a + b; }
static float op_sub(float a, float b) { return a - b; }
static volatile Op g_ops[2] = {op_add, op_sub}; /* volatile: keep call_indirect */

GUEST_EXPORT("wasm_system_descriptor") uint32_t descriptor(void) {
    return (uint32_t)&g_desc;
}

GUEST_EXPORT("wasm_system_bind") void bind(uint32_t ctx) {
    g_ctx = (const SkollaWasmFrameContext*)ctx;
}

GUEST_EXPORT("wasm_system_update") void update(float dt, uint32_t count) {
    SkollaWasmTransform* transforms = (SkollaWasmTransform*)g_ctx->local_transforms_ptr;
    SkollaWasmScriptData* scripts = (SkollaWasmScriptData*)g_ctx->script_data_ptr;
    volatile float scratch[10000]; /* 40 KB of the default 64 KB stack */

    for (uint32_t i = 0; i < count; ++i) {
        while (scripts[i].flags == 0xDEADu) {
            scratch[0] += 1.0f;
        }
        scratch[i % 10000u] = scripts[i].f[0] * dt;
        transforms[i].py = g_ops[scripts[i].u1 & 1u](transforms[i].py, scratch[i % 10000u]);
        scripts[i].u0 += 1u;
    }
}
