/**
 * @file test_phase3.cpp
 * @brief Comprehensive Phase 3 test suite: embedded WAMR runtime, strict ABI
 *        validation, bulk linear-memory gather/scatter sync, read-only vs
 *        read-write slice isolation, single-call wasm_system_update invariant,
 *        input & 6DOF pose bulk delivery, deferred command read-back, fixed-
 *        timestep WASM + Jolt interpolation, component-dependency graph
 *        (runtime fallback, baked schedule, cycle detection), trap containment,
 *        internal memory.grow safety, zero steady-state allocations,
 *        transactional scene loading, and SimulationWorker TSan concurrency.
 */

#include <atomic>
#include <chrono>
#include <cmath>
#include <cstddef>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <functional>
#include <mutex>
#include <limits>
#include <new>
#include <string>
#include <thread>
#include <vector>

#include "core/engine.h"
#include "core/scene_loader.h"
#include "ecs/components.h"
#include "skolla_engine/skolla_engine_c_api.h"
#include "skolla_engine/skolla_input_event.h"
#include "skolla_engine/skolla_pose_event.h"
#include "wasm/dependency_graph.h"
#include "wasm/wasm_abi.h"
#include "wasm/wasm_runtime.h"

// Track steady-state C++ heap allocations on non-sanitizer builds.
#if !defined(__SANITIZE_ADDRESS__) && !defined(__SANITIZE_THREAD__)
#define SKOLLA_TEST_TRACK_ALLOCS 1
namespace {
std::atomic<bool>     g_track_allocs{false};
std::atomic<uint64_t> g_alloc_count{0};
} // namespace

void* operator new(std::size_t size) {
    if (g_track_allocs.load(std::memory_order_relaxed)) {
        g_alloc_count.fetch_add(1u, std::memory_order_relaxed);
    }
    if (size == 0u) {
        size = 1u;
    }
    void* p = std::malloc(size);
    if (p == nullptr) {
        throw std::bad_alloc();
    }
    return p;
}

#if defined(__GNUC__)
#define SKOLLA_TEST_NOINLINE __attribute__((noinline))
#else
#define SKOLLA_TEST_NOINLINE
#endif
SKOLLA_TEST_NOINLINE void operator delete(void* p) noexcept { std::free(p); }
SKOLLA_TEST_NOINLINE void operator delete(void* p, std::size_t) noexcept { std::free(p); }
#else
#define SKOLLA_TEST_TRACK_ALLOCS 0
#endif

// Pin key SkollaWasmFrameContext offsets used by generated WASM test modules.
static_assert(offsetof(SkollaWasmFrameContext, entity_count) == 0);
static_assert(offsetof(SkollaWasmFrameContext, entity_ids_ptr) == 4);
static_assert(offsetof(SkollaWasmFrameContext, local_transforms_ptr) == 8);
static_assert(offsetof(SkollaWasmFrameContext, world_transforms_ptr) == 12);
static_assert(offsetof(SkollaWasmFrameContext, renderables_ptr) == 16);
static_assert(offsetof(SkollaWasmFrameContext, physics_bodies_ptr) == 20);
static_assert(offsetof(SkollaWasmFrameContext, script_data_ptr) == 24);
static_assert(offsetof(SkollaWasmFrameContext, input_events_ptr) == 28);
static_assert(offsetof(SkollaWasmFrameContext, input_event_count) == 32);
static_assert(offsetof(SkollaWasmFrameContext, pose_events_ptr) == 36);
static_assert(offsetof(SkollaWasmFrameContext, pose_event_count) == 40);
static_assert(offsetof(SkollaWasmFrameContext, commands_ptr) == 44);
static_assert(offsetof(SkollaWasmFrameContext, command_capacity) == 48);
static_assert(offsetof(SkollaWasmFrameContext, command_count) == 52);
static_assert(offsetof(SkollaWasmFrameContext, string_arena_ptr) == 56);
static_assert(offsetof(SkollaWasmFrameContext, string_arena_capacity) == 60);

namespace {

int g_failures = 0;

void check(bool cond, const char* expr, const char* file, int line) {
    if (!cond) {
        std::fprintf(stderr, "FAIL %s:%d: %s\n", file, line, expr);
        ++g_failures;
    }
}

#define CHECK(expr) check((expr), #expr, __FILE__, __LINE__)
#define CHECK_NEAR(a, b, eps) CHECK(std::fabs((a) - (b)) <= (eps))

struct LogCapture {
    std::atomic<uint32_t> aot_loads{0};
    std::atomic<uint32_t> infos{0};
    std::atomic<uint32_t> warns{0};
    std::atomic<uint32_t> errors{0};

    static void callback(uint32_t level, const char* msg, void* ud) {
        auto* self = static_cast<LogCapture*>(ud);
        if (std::strstr(msg, "loaded AOT system") != nullptr) {
            self->aot_loads.fetch_add(1u, std::memory_order_relaxed);
        }
        if (level == SKOLLA_LOG_LEVEL_INFO) {
            self->infos.fetch_add(1u, std::memory_order_relaxed);
        } else if (level == SKOLLA_LOG_LEVEL_WARN) {
            self->warns.fetch_add(1u, std::memory_order_relaxed);
        } else {
            self->errors.fetch_add(1u, std::memory_order_relaxed);
            if (std::getenv("SKOLLA_TEST_VERBOSE") != nullptr) {
                std::fprintf(stderr, "  [ERR] %s\n", msg);
            }
        }
    }
};

SkollaEngineConfig make_config(LogCapture* logs = nullptr, const char* root = nullptr,
                             uint32_t flags = SKOLLA_CONFIG_NONE) {
    SkollaEngineConfig cfg{};
    cfg.abi_version = SKOLLA_ENGINE_ABI_VERSION;
    cfg.struct_size = static_cast<uint32_t>(sizeof(SkollaEngineConfig));
    cfg.project_root_path = root;
    cfg.flags = flags;
    if (logs != nullptr) {
        cfg.log_callback = &LogCapture::callback;
        cfg.log_user_data = logs;
    }
    return cfg;
}

// ---------------------------------------------------------------------------
// Minimal, zero-dependency WebAssembly 1.0 binary encoder for deterministic
// cross-platform WASM test modules (works on Linux/macOS/Windows/ASan/TSan).
// ---------------------------------------------------------------------------

namespace wbin {

constexpr uint8_t kI32 = 0x7Fu;
constexpr uint8_t kF32 = 0x7Du;

void push_uleb(std::vector<uint8_t>& out, uint32_t v) {
    do {
        uint8_t b = static_cast<uint8_t>(v & 0x7Fu);
        v >>= 7u;
        if (v != 0u) {
            b |= 0x80u;
        }
        out.push_back(b);
    } while (v != 0u);
}

void push_sleb(std::vector<uint8_t>& out, int32_t v) {
    bool more = true;
    while (more) {
        uint8_t b = static_cast<uint8_t>(v & 0x7F);
        v >>= 7;
        if ((v == 0 && (b & 0x40u) == 0u) || (v == -1 && (b & 0x40u) != 0u)) {
            more = false;
        } else {
            b |= 0x80u;
        }
        out.push_back(b);
    }
}

void push_str(std::vector<uint8_t>& out, const std::string& s) {
    push_uleb(out, static_cast<uint32_t>(s.size()));
    out.insert(out.end(), s.begin(), s.end());
}

void push_f32_bytes(std::vector<uint8_t>& out, float v) {
    uint8_t bytes[4];
    std::memcpy(bytes, &v, 4u);
    out.insert(out.end(), bytes, bytes + 4u);
}

void push_section(std::vector<uint8_t>& mod, uint8_t id, const std::vector<uint8_t>& payload) {
    mod.push_back(id);
    push_uleb(mod, static_cast<uint32_t>(payload.size()));
    mod.insert(mod.end(), payload.begin(), payload.end());
}

struct Code {
    std::vector<uint8_t> b;
    void op(uint8_t o) { b.push_back(o); }
    void unreachable() { op(0x00u); }
    void block() { op(0x02u); op(0x40u); }
    void loop() { op(0x03u); op(0x40u); }
    void if_void() { op(0x04u); op(0x40u); }
    void end() { op(0x0Bu); }
    void br(uint32_t depth) { op(0x0Cu); push_uleb(b, depth); }
    void br_if(uint32_t depth) { op(0x0Du); push_uleb(b, depth); }
    void drop() { op(0x1Au); }
    void local_get(uint32_t i) { op(0x20u); push_uleb(b, i); }
    void local_set(uint32_t i) { op(0x21u); push_uleb(b, i); }
    void global_get(uint32_t i) { op(0x23u); push_uleb(b, i); }
    void global_set(uint32_t i) { op(0x24u); push_uleb(b, i); }
    void i32_load(uint32_t off = 0u) { op(0x28u); push_uleb(b, 2u); push_uleb(b, off); }
    void f32_load(uint32_t off = 0u) { op(0x2Au); push_uleb(b, 2u); push_uleb(b, off); }
    void i32_store(uint32_t off = 0u) { op(0x36u); push_uleb(b, 2u); push_uleb(b, off); }
    void i32_store8(uint32_t off = 0u) { op(0x3Au); push_uleb(b, 0u); push_uleb(b, off); }
    void f32_store(uint32_t off = 0u) { op(0x38u); push_uleb(b, 2u); push_uleb(b, off); }
    void memory_grow() { op(0x40u); op(0x00u); }
    void i32_const(int32_t v) { op(0x41u); push_sleb(b, v); }
    void f32_const(float v) { op(0x43u); push_f32_bytes(b, v); }
    void i32_eqz() { op(0x45u); }
    void i32_eq() { op(0x46u); }
    void i32_lt_u() { op(0x49u); }
    void i32_ge_u() { op(0x4Fu); }
    void i32_add() { op(0x6Au); }
    void i32_mul() { op(0x6Cu); }
    void f32_add() { op(0x92u); }
    void f32_mul() { op(0x94u); }
};

struct FuncDef {
    std::string          export_name;
    std::vector<uint8_t> params;
    std::vector<uint8_t> results;
    std::vector<uint8_t> locals; // each entry is one local of that valtype
    Code                 body;
};

struct ModuleSpec {
    SkollaWasmSystemDesc   desc{};
    uint32_t             desc_offset{64u};
    uint32_t             initial_pages{2u};
    bool                 export_memory{true};
    bool                 export_descriptor{true};
    bool                 export_bind{true};
    bool                 export_update{true};
    std::vector<uint8_t> update_params{kF32, kI32};
    std::vector<uint8_t> update_locals;
    Code                 update_body;
    std::vector<FuncDef> extra_funcs;
    int32_t              start_func{-1}; // >= 0: start section
    int32_t              table_func{-1}; // >= 0: 1-slot funcref table holding this function
};

SkollaWasmSystemDesc make_desc(const char* name, uint32_t read_mask, uint32_t write_mask,
                             uint32_t flags = SKOLLA_WASM_FLAG_NONE, uint32_t script_kind = 0u,
                             int32_t priority = 0) {
    SkollaWasmSystemDesc d{};
    d.abi_version = SKOLLA_WASM_ABI_VERSION;
    d.struct_size = static_cast<uint32_t>(sizeof(SkollaWasmSystemDesc));
    d.read_mask = read_mask;
    d.write_mask = write_mask;
    d.flags = flags;
    d.script_kind = script_kind;
    d.priority = priority;
    if (name != nullptr) {
        std::strncpy(d.name, name, sizeof(d.name) - 1u);
    }
    return d;
}

// Emits a valid WASM binary where:
//  - global 0 (mut i32) holds bound ctx_ptr (initialized to desc.context_offset)
//  - global 1 (mut i32) is a scratch counter available to tests
std::vector<uint8_t> build_module(const ModuleSpec& spec) {
    std::vector<FuncDef> funcs;

    if (spec.export_descriptor) {
        FuncDef f;
        f.export_name = "wasm_system_descriptor";
        f.results = {kI32};
        f.body.i32_const(static_cast<int32_t>(spec.desc_offset));
        funcs.push_back(std::move(f));
    }
    if (spec.export_bind) {
        FuncDef f;
        f.export_name = "wasm_system_bind";
        f.params = {kI32};
        f.body.local_get(0u);
        f.body.global_set(0u);
        funcs.push_back(std::move(f));
    }
    if (spec.export_update) {
        FuncDef f;
        f.export_name = "wasm_system_update";
        f.params = spec.update_params;
        f.locals = spec.update_locals;
        f.body = spec.update_body;
        funcs.push_back(std::move(f));
    }
    for (const FuncDef& extra : spec.extra_funcs) {
        funcs.push_back(extra);
    }

    std::vector<uint8_t> mod = {0x00u, 0x61u, 0x73u, 0x6Du, 0x01u, 0x00u, 0x00u, 0x00u};

    // Type section (one type per function for simplicity).
    {
        std::vector<uint8_t> sec;
        push_uleb(sec, static_cast<uint32_t>(funcs.size()));
        for (const FuncDef& f : funcs) {
            sec.push_back(0x60u);
            push_uleb(sec, static_cast<uint32_t>(f.params.size()));
            sec.insert(sec.end(), f.params.begin(), f.params.end());
            push_uleb(sec, static_cast<uint32_t>(f.results.size()));
            sec.insert(sec.end(), f.results.begin(), f.results.end());
        }
        push_section(mod, 1u, sec);
    }

    // Function section.
    {
        std::vector<uint8_t> sec;
        push_uleb(sec, static_cast<uint32_t>(funcs.size()));
        for (uint32_t i = 0u; i < static_cast<uint32_t>(funcs.size()); ++i) {
            push_uleb(sec, i);
        }
        push_section(mod, 3u, sec);
    }

    // Table section (one funcref slot).
    if (spec.table_func >= 0) {
        push_section(mod, 4u, {0x01u, 0x70u, 0x00u, 0x01u});
    }

    // Memory section.
    {
        std::vector<uint8_t> sec;
        push_uleb(sec, 1u);
        sec.push_back(0x00u); // min only (unbounded grow)
        push_uleb(sec, spec.initial_pages);
        push_section(mod, 5u, sec);
    }

    // Global section: global 0 = ctx_ptr, global 1 = scratch counter.
    {
        std::vector<uint8_t> sec;
        push_uleb(sec, 2u);
        // global 0
        sec.push_back(kI32);
        sec.push_back(0x01u); // mutable
        sec.push_back(0x41u);
        push_sleb(sec, static_cast<int32_t>(spec.desc.context_offset));
        sec.push_back(0x0Bu);
        // global 1
        sec.push_back(kI32);
        sec.push_back(0x01u); // mutable
        sec.push_back(0x41u);
        push_sleb(sec, 0);
        sec.push_back(0x0Bu);
        push_section(mod, 6u, sec);
    }

    // Export section.
    {
        std::vector<uint8_t> sec;
        uint32_t export_count = spec.export_memory ? 1u : 0u;
        for (const FuncDef& f : funcs) {
            if (!f.export_name.empty()) {
                ++export_count;
            }
        }
        push_uleb(sec, export_count);
        if (spec.export_memory) {
            push_str(sec, "memory");
            sec.push_back(0x02u); // memory export
            push_uleb(sec, 0u);
        }
        for (uint32_t i = 0u; i < static_cast<uint32_t>(funcs.size()); ++i) {
            if (!funcs[i].export_name.empty()) {
                push_str(sec, funcs[i].export_name);
                sec.push_back(0x00u); // func export
                push_uleb(sec, i);
            }
        }
        push_section(mod, 7u, sec);
    }

    if (spec.start_func >= 0) {
        std::vector<uint8_t> sec;
        push_uleb(sec, static_cast<uint32_t>(spec.start_func));
        push_section(mod, 8u, sec);
    }

    // Element section: table[0] = spec.table_func.
    if (spec.table_func >= 0) {
        std::vector<uint8_t> sec = {0x01u, 0x00u, 0x41u, 0x00u, 0x0Bu, 0x01u};
        push_uleb(sec, static_cast<uint32_t>(spec.table_func));
        push_section(mod, 9u, sec);
    }

    // Code section.
    {
        std::vector<uint8_t> sec;
        push_uleb(sec, static_cast<uint32_t>(funcs.size()));
        for (const FuncDef& f : funcs) {
            std::vector<uint8_t> body;
            push_uleb(body, static_cast<uint32_t>(f.locals.size()));
            for (const uint8_t lt : f.locals) {
                push_uleb(body, 1u);
                body.push_back(lt);
            }
            body.insert(body.end(), f.body.b.begin(), f.body.b.end());
            body.push_back(0x0Bu); // function end
            push_uleb(sec, static_cast<uint32_t>(body.size()));
            sec.insert(sec.end(), body.begin(), body.end());
        }
        push_section(mod, 10u, sec);
    }

    // Data section: embed SkollaWasmSystemDesc at spec.desc_offset.
    {
        std::vector<uint8_t> sec;
        push_uleb(sec, 1u);
        sec.push_back(0x00u); // active segment for memory 0
        sec.push_back(0x41u);
        push_sleb(sec, static_cast<int32_t>(spec.desc_offset));
        sec.push_back(0x0Bu);
        push_uleb(sec, static_cast<uint32_t>(sizeof(SkollaWasmSystemDesc)));
        const auto* raw = reinterpret_cast<const uint8_t*>(&spec.desc);
        sec.insert(sec.end(), raw, raw + sizeof(SkollaWasmSystemDesc));
        push_section(mod, 11u, sec);
    }

    return mod;
}

// Helper: builds a WASM system that loops i = 0..entity_count-1 and runs:
//   local_transforms[i].py += script_data[i].f[0] * dt
//   script_data[i].u0 += 1
std::vector<uint8_t> build_velocity_integrator_wasm(const char* name, uint32_t flags = 0u,
                                                    uint32_t script_kind = 0u,
                                                    int32_t priority = 0) {
    ModuleSpec spec{};
    spec.desc = make_desc(name,
                          SKOLLA_WASM_COMP_LOCAL_TRANSFORM | SKOLLA_WASM_COMP_SCRIPT_DATA,
                          SKOLLA_WASM_COMP_LOCAL_TRANSFORM | SKOLLA_WASM_COMP_SCRIPT_DATA,
                          flags, script_kind, priority);
    // params: 0=dt(f32), 1=count(i32)
    // locals: 2=i(i32), 3=lt_ptr(i32), 4=sd_ptr(i32), 5=lt_addr(i32), 6=sd_addr(i32)
    spec.update_locals = {kI32, kI32, kI32, kI32, kI32};
    Code& c = spec.update_body;
    // lt_ptr = ctx->local_transforms_ptr (offset 8)
    c.global_get(0u); c.i32_load(8u); c.local_set(3u);
    // sd_ptr = ctx->script_data_ptr (offset 24)
    c.global_get(0u); c.i32_load(24u); c.local_set(4u);
    // i = 0
    c.i32_const(0); c.local_set(2u);
    c.block();
      c.loop();
        // if i >= count: br 1
        c.local_get(2u); c.local_get(1u); c.i32_ge_u(); c.br_if(1u);
        // lt_addr = lt_ptr + i * 40
        c.local_get(3u); c.local_get(2u); c.i32_const(40); c.i32_mul(); c.i32_add(); c.local_set(5u);
        // sd_addr = sd_ptr + i * 64
        c.local_get(4u); c.local_get(2u); c.i32_const(64); c.i32_mul(); c.i32_add(); c.local_set(6u);
        // lt->py (off 4) = lt->py + sd->f[0] (off 16) * dt
        c.local_get(5u);
        c.local_get(5u); c.f32_load(4u);
        c.local_get(6u); c.f32_load(16u);
        c.local_get(0u); c.f32_mul();
        c.f32_add();
        c.f32_store(4u);
        // sd->u0 (off 8) += 1
        c.local_get(6u);
        c.local_get(6u); c.i32_load(8u);
        c.i32_const(1); c.i32_add();
        c.i32_store(8u);
        // i += 1; br 0
        c.local_get(2u); c.i32_const(1); c.i32_add(); c.local_set(2u);
        c.br(0u);
      c.end();
    c.end();
    return build_module(spec);
}

// for i < entity_count: script_data[i].u<to> = value pushed by `load_value`.
template <typename LoadValue>
void emit_script_loop(Code& c, uint32_t store_offset, const LoadValue& load_value) {
    // locals: 2 = i, 3 = &script_data[i]
    c.i32_const(0); c.local_set(2u);
    c.block();
      c.loop();
        c.local_get(2u); c.local_get(1u); c.i32_ge_u(); c.br_if(1u);
        c.global_get(0u); c.i32_load(24u);
        c.local_get(2u); c.i32_const(64); c.i32_mul(); c.i32_add(); c.local_set(3u);
        c.local_get(3u); load_value(); c.i32_store(store_offset);
        c.local_get(2u); c.i32_const(1); c.i32_add(); c.local_set(2u);
        c.br(0u);
      c.end();
    c.end();
}

// Counts its own updates in a guest global (lost if the instance is replaced)
// and writes the count to script_data[i].u0.
std::vector<uint8_t> build_counter_wasm(const char* name) {
    ModuleSpec spec{};
    spec.desc = make_desc(name, SKOLLA_WASM_COMP_SCRIPT_DATA, SKOLLA_WASM_COMP_SCRIPT_DATA);
    spec.update_locals = {kI32, kI32};
    Code& c = spec.update_body;
    c.global_get(1u); c.i32_const(1); c.i32_add(); c.global_set(1u);
    emit_script_loop(c, 8u, [&c] { c.global_get(1u); });
    return build_module(spec);
}

// script_data[i].u1 = script_data[i].u0.
std::vector<uint8_t> build_copier_wasm(const char* name) {
    ModuleSpec spec{};
    spec.desc = make_desc(name, SKOLLA_WASM_COMP_SCRIPT_DATA, SKOLLA_WASM_COMP_SCRIPT_DATA);
    spec.update_locals = {kI32, kI32};
    Code& c = spec.update_body;
    emit_script_loop(c, 12u, [&c] { c.local_get(3u); c.i32_load(8u); });
    return build_module(spec);
}

} // namespace wbin

using namespace wbin;

// ---------------------------------------------------------------------------
// AOT mode (`--aot`): every module is compiled with tools/skolla_aotc.py first.
// ---------------------------------------------------------------------------
bool g_aot = false;

std::filesystem::path test_dir(const char* name) {
    return std::filesystem::temp_directory_path() /
           (std::string(name) + (g_aot ? "_aot" : ""));
}

[[maybe_unused]] void write_file(const std::filesystem::path& path, const std::vector<uint8_t>& bytes) {
    std::ofstream ofs(path, std::ios::binary);
    ofs.write(reinterpret_cast<const char*>(bytes.data()),
              static_cast<std::streamsize>(bytes.size()));
}

#if defined(SKOLLA_TEST_WAMRC)
std::string quoted(const std::string& s) { return "\"" + s + "\""; }

bool run_command(std::string command) {
#if defined(_WIN32)
    command = quoted(command); // cmd.exe strips the outermost pair
#endif
    return std::system(command.c_str()) == 0;
}

/** @brief `safe` compiles through skolla_aotc.py, otherwise with plain wamrc. */
std::vector<uint8_t> compile_aot(const std::vector<uint8_t>& wasm, bool safe = true) {
    const std::filesystem::path dir = test_dir("skolla_phase3_aotc");
    std::filesystem::create_directories(dir);
    write_file(dir / "in.wasm", wasm);
    std::filesystem::remove(dir / "out.aot");
    const std::string tool = safe ? quoted(SKOLLA_TEST_PYTHON) + " " + quoted(SKOLLA_TEST_AOTC) +
                                        " --wamrc " + quoted(SKOLLA_TEST_WAMRC)
                                  : quoted(SKOLLA_TEST_WAMRC);
    const std::string io = " -o " + quoted((dir / "out.aot").string()) + " " +
                           quoted((dir / "in.wasm").string());
#if defined(_WIN32)
    const char* quiet = " > NUL";
#else
    const char* quiet = " > /dev/null";
#endif
    if (!run_command(tool + io + quiet)) {
        return {};
    }
    std::ifstream file(dir / "out.aot", std::ios::binary);
    return {std::istreambuf_iterator<char>(file), std::istreambuf_iterator<char>()};
}
#endif

bool load_system(skolla::SkollaEngine& engine, const std::vector<uint8_t>& wasm,
                 const skolla::wasm::WasmSystemConfig& config = {}) {
#if defined(SKOLLA_TEST_WAMRC)
    if (g_aot) {
        const std::vector<uint8_t> aot = compile_aot(wasm);
        CHECK(!aot.empty());
        return engine.load_wasm_system_bytes(aot.data(), aot.size(), config);
    }
#endif
    return engine.load_wasm_system_bytes(wasm.data(), wasm.size(), config);
}

// ---------------------------------------------------------------------------
// Test 1: ABI & descriptor validation guards
// ---------------------------------------------------------------------------
void test_wasm_abi_and_validation_guards() {
    std::printf("[1/31] WASM ABI & validation guards...\n");
    LogCapture logs;
    skolla::SkollaEngine engine(make_config(&logs));

    // Corrupt / empty bytes rejected cleanly.
    const uint8_t garbage[] = {0xDEu, 0xADu, 0xBEu, 0xEFu};
    CHECK(!engine.load_wasm_system_bytes(nullptr, 0u));
    CHECK(!engine.load_wasm_system_bytes(garbage, sizeof(garbage)));

    // Missing wasm_system_update rejected.
    {
        ModuleSpec s{};
        s.desc = make_desc("NoUpdate", SKOLLA_WASM_COMP_LOCAL_TRANSFORM, 0u);
        s.export_update = false;
        const auto bin = build_module(s);
        CHECK(!load_system(engine, bin));
    }

    // Wrong wasm_system_update signature (i32 instead of f32, i32) rejected.
    {
        ModuleSpec s{};
        s.desc = make_desc("BadSig", SKOLLA_WASM_COMP_LOCAL_TRANSFORM, 0u);
        s.update_params = {kI32};
        const auto bin = build_module(s);
        CHECK(!load_system(engine, bin));
    }

    // Wrong abi_version and struct_size rejected.
    {
        ModuleSpec s{};
        s.desc = make_desc("BadAbi", SKOLLA_WASM_COMP_LOCAL_TRANSFORM, 0u);
        s.desc.abi_version = 99u;
        const auto bin = build_module(s);
        CHECK(!load_system(engine, bin));
    }
    {
        ModuleSpec s{};
        s.desc = make_desc("BadSize", SKOLLA_WASM_COMP_LOCAL_TRANSFORM, 0u);
        s.desc.struct_size = 48u;
        const auto bin = build_module(s);
        CHECK(!load_system(engine, bin));
    }

    // WORLD_TRANSFORM is strictly read-only; writing it must be rejected.
    {
        ModuleSpec s{};
        s.desc = make_desc("WriteWorld", 0u, SKOLLA_WASM_COMP_WORLD_TRANSFORM);
        const auto bin = build_module(s);
        CHECK(!load_system(engine, bin));
    }

    // script_kind != 0 without SCRIPT_DATA bit rejected.
    {
        ModuleSpec s{};
        s.desc = make_desc("BadKind", SKOLLA_WASM_COMP_LOCAL_TRANSFORM, 0u, 0u, 7u);
        const auto bin = build_module(s);
        CHECK(!load_system(engine, bin));
    }

    // Missing wasm_system_bind when context_offset == 0 rejected.
    {
        ModuleSpec s{};
        s.desc = make_desc("NoBind", SKOLLA_WASM_COMP_LOCAL_TRANSFORM, 0u);
        s.export_bind = false;
        const auto bin = build_module(s);
        CHECK(!load_system(engine, bin));
    }

    // Duplicate system name rejected.
    const auto good = build_velocity_integrator_wasm("UniqueSys");
    CHECK(load_system(engine, good));
    CHECK(!load_system(engine, good));
    CHECK(engine.wasm_stats().systems_loaded == 1u);
    CHECK(logs.errors.load() >= 9u);
}

// ---------------------------------------------------------------------------
// Test 2: Bulk linear-memory gather/scatter & single-call invariant (1000 ents)
// ---------------------------------------------------------------------------
void test_bulk_gather_scatter_and_single_call_invariant() {
    std::printf("[2/31] Bulk gather/scatter & single-call invariant (1000 entities)...\n");
    LogCapture logs;
    skolla::SkollaEngine engine(make_config(&logs));

    const auto bin = build_velocity_integrator_wasm("Integrator1000");
    CHECK(load_system(engine, bin));

    constexpr uint32_t kCount = 1000u;
    std::vector<entt::entity> ents;
    ents.reserve(kCount);
    for (uint32_t i = 0u; i < kCount; ++i) {
        skolla::math::TRS trs{};
        trs.position = {static_cast<float>(i), 1.0f, 0.0f};
        const entt::entity e = engine.create_entity(trs, 1u);
        skolla::ScriptData sd{};
        sd.kind = 1u;
        sd.f[0] = 0.5f * static_cast<float>(i + 1u); // vy
        engine.registry().emplace<skolla::ScriptData>(e, sd);
        ents.push_back(e);
    }

    constexpr float kDt = 0.02f;
    constexpr uint32_t kSteps = 5u;
    SkollaFrameSnapshot snap{};
    for (uint32_t s = 0u; s < kSteps; ++s) {
        CHECK(engine.step(kDt) == SKOLLA_OK);
        CHECK(engine.swap_and_poll(&snap) == SKOLLA_OK);
    }

    const auto ws = engine.wasm_stats();
    // Single-call invariant: strictly 1 WASM invocation per step (never 1000!).
    CHECK(ws.update_calls == kSteps);
    CHECK(ws.entities_processed == static_cast<uint64_t>(kSteps) * kCount);
    CHECK(ws.traps_caught == 0u);
    CHECK(snap.transform_count == kCount);

    for (uint32_t i = 0u; i < kCount; ++i) {
        const auto& lt = engine.registry().get<skolla::LocalTransform>(ents[i]);
        const auto& sd = engine.registry().get<skolla::ScriptData>(ents[i]);
        const float expected_y = 1.0f + 0.5f * static_cast<float>(i + 1u) * kDt * kSteps;
        CHECK_NEAR(lt.trs.position.y, expected_y, 1e-3f);
        CHECK(sd.u0 == kSteps);
    }
    CHECK(logs.errors.load() == 0u);
}

// ---------------------------------------------------------------------------
// Test 3: Read-only vs read-write mask enforcement (halves scatter traffic)
// ---------------------------------------------------------------------------
void test_readonly_vs_readwrite_mask_enforcement() {
    std::printf("[3/31] Read-only vs read-write mask enforcement...\n");
    LogCapture logs;
    skolla::SkollaEngine engine(make_config(&logs));

    // Declares LOCAL_TRANSFORM and RENDERABLE as READ-ONLY, SCRIPT_DATA as WRITE.
    // Guest deliberately scribbles over local_transforms[i].px and
    // renderables[i].asset_id AND copies original px + 10 into script_data[i].f[0].
    ModuleSpec spec{};
    spec.desc = make_desc("RogueReader",
                          SKOLLA_WASM_COMP_LOCAL_TRANSFORM | SKOLLA_WASM_COMP_RENDERABLE,
                          SKOLLA_WASM_COMP_SCRIPT_DATA);
    // locals: 2=i, 3=lt_ptr, 4=r_ptr, 5=sd_ptr, 6=lt_a, 7=r_a, 8=sd_a
    spec.update_locals = {kI32, kI32, kI32, kI32, kI32, kI32, kI32};
    Code& c = spec.update_body;
    c.global_get(0u); c.i32_load(8u);  c.local_set(3u); // local_transforms_ptr
    c.global_get(0u); c.i32_load(16u); c.local_set(4u); // renderables_ptr
    c.global_get(0u); c.i32_load(24u); c.local_set(5u); // script_data_ptr
    c.i32_const(0); c.local_set(2u);
    c.block();
      c.loop();
        c.local_get(2u); c.local_get(1u); c.i32_ge_u(); c.br_if(1u);
        c.local_get(3u); c.local_get(2u); c.i32_const(40); c.i32_mul(); c.i32_add(); c.local_set(6u);
        c.local_get(4u); c.local_get(2u); c.i32_const(8);  c.i32_mul(); c.i32_add(); c.local_set(7u);
        c.local_get(5u); c.local_get(2u); c.i32_const(64); c.i32_mul(); c.i32_add(); c.local_set(8u);

        // sd->f[0] = lt->px + 10.0f
        c.local_get(8u);
        c.local_get(6u); c.f32_load(0u);
        c.f32_const(10.0f); c.f32_add();
        c.f32_store(16u);

        // Rogue writes into READ-ONLY slices:
        c.local_get(6u); c.f32_const(999.0f); c.f32_store(0u);
        c.local_get(7u); c.i32_const(777); c.i32_store(0u);

        c.local_get(2u); c.i32_const(1); c.i32_add(); c.local_set(2u);
        c.br(0u);
      c.end();
    c.end();

    const auto bin = build_module(spec);
    CHECK(load_system(engine, bin));

    constexpr uint32_t kN = 10u;
    std::vector<entt::entity> ents;
    for (uint32_t i = 0u; i < kN; ++i) {
        skolla::math::TRS trs{};
        trs.position = {static_cast<float>(i) + 1.0f, 0.0f, 0.0f};
        const entt::entity e = engine.create_entity(trs, 5u);
        engine.registry().emplace<skolla::ScriptData>(e);
        ents.push_back(e);
    }

    CHECK(engine.step(0.016f) == SKOLLA_OK);

    // Read-only components MUST remain untouched; writable ScriptData updated.
    for (uint32_t i = 0u; i < kN; ++i) {
        const auto& lt = engine.registry().get<skolla::LocalTransform>(ents[i]);
        const auto& r = engine.registry().get<skolla::Renderable>(ents[i]);
        const auto& sd = engine.registry().get<skolla::ScriptData>(ents[i]);
        CHECK_NEAR(lt.trs.position.x, static_cast<float>(i) + 1.0f, 1e-6f);
        CHECK(r.asset_id == 5u);
        CHECK_NEAR(sd.f[0], static_cast<float>(i) + 11.0f, 1e-5f);
    }

    // Verify zero scatter bytes for read-only LocalTransform & Renderable!
    const auto ws = engine.wasm_stats();
    CHECK(ws.bytes_scattered == static_cast<uint64_t>(kN) * sizeof(SkollaWasmScriptData));
    const uint64_t expected_gathered =
        static_cast<uint64_t>(kN) * (sizeof(uint32_t) + sizeof(SkollaWasmTransform) +
                                     sizeof(SkollaWasmRenderable) + sizeof(SkollaWasmScriptData));
    CHECK(ws.bytes_gathered == expected_gathered);
}

// ---------------------------------------------------------------------------
// Test 4: script_kind filtering & read-only WorldTransform observation
// ---------------------------------------------------------------------------
void test_script_kind_filtering_and_world_transform_readonly() {
    std::printf("[4/31] script_kind filtering & read-only WorldTransform...\n");
    LogCapture logs;
    skolla::SkollaEngine engine(make_config(&logs));

    // Only matches ScriptData::kind == 1; reads WorldTransform.px -> writes ScriptData.f[0].
    ModuleSpec spec{};
    spec.desc = make_desc("WorldObserver",
                          SKOLLA_WASM_COMP_WORLD_TRANSFORM,
                          SKOLLA_WASM_COMP_SCRIPT_DATA,
                          SKOLLA_WASM_FLAG_NONE, 1u);
    spec.update_locals = {kI32, kI32, kI32, kI32, kI32};
    Code& c = spec.update_body;
    c.global_get(0u); c.i32_load(12u); c.local_set(3u); // world_transforms_ptr
    c.global_get(0u); c.i32_load(24u); c.local_set(4u); // script_data_ptr
    c.i32_const(0); c.local_set(2u);
    c.block();
      c.loop();
        c.local_get(2u); c.local_get(1u); c.i32_ge_u(); c.br_if(1u);
        c.local_get(3u); c.local_get(2u); c.i32_const(40); c.i32_mul(); c.i32_add(); c.local_set(5u);
        c.local_get(4u); c.local_get(2u); c.i32_const(64); c.i32_mul(); c.i32_add(); c.local_set(6u);
        c.local_get(6u); c.local_get(5u); c.f32_load(0u); c.f32_store(16u);
        c.local_get(2u); c.i32_const(1); c.i32_add(); c.local_set(2u);
        c.br(0u);
      c.end();
    c.end();

    const auto bin = build_module(spec);
    CHECK(load_system(engine, bin));

    const entt::entity root = engine.create_entity(skolla::math::TRS{{10.0f, 0.0f, 0.0f}}, 1u);
    const entt::entity child1 = engine.create_entity(skolla::math::TRS{{2.5f, 0.0f, 0.0f}}, 1u);
    const entt::entity child2 = engine.create_entity(skolla::math::TRS{{7.5f, 0.0f, 0.0f}}, 1u);
    CHECK(engine.attach(root, child1));
    CHECK(engine.attach(root, child2));
    engine.registry().emplace<skolla::ScriptData>(child1, skolla::ScriptData{1u, 0u, 0u, 0u, {}});
    engine.registry().emplace<skolla::ScriptData>(child2, skolla::ScriptData{2u, 0u, 0u, 0u, {}});

    // Step 1 computes hierarchy WorldTransform; step 2 observes it cleanly.
    CHECK(engine.step(0.016f) == SKOLLA_OK);
    CHECK(engine.step(0.016f) == SKOLLA_OK);

    CHECK_NEAR(engine.registry().get<skolla::ScriptData>(child1).f[0], 12.5f, 1e-5f);
    CHECK_NEAR(engine.registry().get<skolla::ScriptData>(child2).f[0], 0.0f, 1e-6f);
    CHECK(engine.wasm_stats().entities_processed == 2u); // 1 entity * 2 steps
}

// ---------------------------------------------------------------------------
// Test 5: Input & 6DOF pose bulk delivery into WASM linear memory
// ---------------------------------------------------------------------------
void test_input_and_pose_bulk_delivery() {
    std::printf("[5/31] Input & 6DOF pose bulk delivery...\n");
    LogCapture logs;
    skolla::SkollaEngine engine(make_config(&logs));

    // Reads input_events[0].code & analog_x, and pose_events[0].px/py/pz,
    // writes pose position into entity 0's LocalTransform and input fields into ScriptData.
    ModuleSpec spec{};
    spec.desc = make_desc("InputPoseSys",
                          SKOLLA_WASM_COMP_LOCAL_TRANSFORM | SKOLLA_WASM_COMP_SCRIPT_DATA,
                          SKOLLA_WASM_COMP_LOCAL_TRANSFORM | SKOLLA_WASM_COMP_SCRIPT_DATA,
                          SKOLLA_WASM_FLAG_READ_INPUT | SKOLLA_WASM_FLAG_READ_POSES);
    // locals: 2=lt_ptr, 3=sd_ptr, 4=in_ptr, 5=pose_ptr
    spec.update_locals = {kI32, kI32, kI32, kI32};
    Code& c = spec.update_body;
    c.local_get(1u); c.i32_eqz(); c.if_void(); c.op(0x0Fu); c.end(); // if entity_count == 0 return
    c.global_get(0u); c.i32_load(8u);  c.local_set(2u); // lt_ptr
    c.global_get(0u); c.i32_load(24u); c.local_set(3u); // sd_ptr
    c.global_get(0u); c.i32_load(28u); c.local_set(4u); // in_ptr
    c.global_get(0u); c.i32_load(36u); c.local_set(5u); // pose_ptr

    // if input_event_count > 0: sd->u0 = in[0].code (off 4), sd->f[0] = in[0].analog_x (off 8)
    c.global_get(0u); c.i32_load(32u);
    c.if_void();
      c.local_get(3u); c.local_get(4u); c.i32_load(4u); c.i32_store(8u);
      c.local_get(3u); c.local_get(4u); c.f32_load(8u); c.f32_store(16u);
    c.end();

    // if pose_event_count > 0: lt->px/py/pz = pose[0].px/py/pz (off 8/12/16)
    c.global_get(0u); c.i32_load(40u);
    c.if_void();
      c.local_get(2u); c.local_get(5u); c.f32_load(8u);  c.f32_store(0u);
      c.local_get(2u); c.local_get(5u); c.f32_load(12u); c.f32_store(4u);
      c.local_get(2u); c.local_get(5u); c.f32_load(16u); c.f32_store(8u);
    c.end();

    const auto bin = build_module(spec);
    CHECK(load_system(engine, bin));

    const entt::entity e = engine.create_entity(skolla::math::TRS{}, 1u);
    engine.registry().emplace<skolla::ScriptData>(e);

    SkollaInputEvent ev{};
    ev.device_type = SKOLLA_INPUT_GAMEPAD;
    ev.code = SKOLLA_GP_AXIS_LEFT_STICK;
    ev.analog_x = 0.75f;
    ev.action = SKOLLA_INPUT_ACTION_MOVE;
    CHECK(engine.push_input(&ev, 1u) == SKOLLA_OK);

    SkollaPoseEvent pose{};
    pose.device_instance_id = 1u;
    pose.pose_slot = SKOLLA_POSE_RIGHT_HAND;
    pose.px = 1.5f;
    pose.py = 2.5f;
    pose.pz = -3.5f;
    pose.qw = 1.0f;
    pose.flags = SKOLLA_POSE_TRACKED;
    CHECK(engine.push_poses(&pose, 1u) == SKOLLA_OK);

    CHECK(engine.step(0.016f) == SKOLLA_OK);
    SkollaFrameSnapshot snap{};
    CHECK(engine.swap_and_poll(&snap) == SKOLLA_OK);
    CHECK(snap.transform_count == 1u);
    CHECK_NEAR(snap.transforms[0].px, 1.5f, 1e-5f);
    CHECK_NEAR(snap.transforms[0].py, 2.5f, 1e-5f);
    CHECK_NEAR(snap.transforms[0].pz, -3.5f, 1e-5f);
    CHECK(engine.registry().get<skolla::ScriptData>(e).u0 == SKOLLA_GP_AXIS_LEFT_STICK);
    CHECK_NEAR(engine.registry().get<skolla::ScriptData>(e).f[0], 0.75f, 1e-5f);
}

// ---------------------------------------------------------------------------
// Test 6: Bulk command read-back (spawn, destroy, impulse, haptic, asset)
// ---------------------------------------------------------------------------
void test_bulk_command_readback() {
    std::printf("[6/31] Bulk command read-back (spawn/destroy/impulse/haptic/asset)...\n");
    LogCapture logs;
    skolla::SkollaEngine engine(make_config(&logs));

    // System emits 5 commands once (on first step via global 1 guard):
    //   cmd 0: REGISTER_ASSET(asset_id=42, "crate.glb")
    //   cmd 1: SPAWN_ENTITY(pos=(3,4,5), asset_id=42, flags=VISIBLE)
    //   cmd 2: EMIT_HAPTIC(device=2, slot=BOTH, dur=150, amp=0.5)
    //   and iterates entity_ids/script_data (order-independent!):
    //     if script_data[i].flags == 1 -> APPLY_IMPULSE(entity_ids[i], (0, 20, 0))
    //     if script_data[i].flags == 2 -> DESTROY_ENTITY(entity_ids[i])
    ModuleSpec spec{};
    spec.desc = make_desc("Commander",
                          SKOLLA_WASM_COMP_SCRIPT_DATA, 0u,
                          SKOLLA_WASM_FLAG_EMIT_COMMANDS);
    // locals: 2=cmd_ptr, 3=str_ptr, 4=ids_ptr, 5=sd_ptr, 6=i, 7=cmd_idx, 8=dst, 9=flags
    spec.update_locals = {kI32, kI32, kI32, kI32, kI32, kI32, kI32, kI32};
    Code& c = spec.update_body;
    // Run only once (if global 1 != 0 return).
    c.global_get(1u); c.if_void(); c.op(0x0Fu); c.end();
    c.i32_const(1); c.global_set(1u);

    c.global_get(0u); c.i32_load(44u); c.local_set(2u); // commands_ptr
    c.global_get(0u); c.i32_load(56u); c.local_set(3u); // string_arena_ptr
    c.global_get(0u); c.i32_load(4u);  c.local_set(4u); // entity_ids_ptr
    c.global_get(0u); c.i32_load(24u); c.local_set(5u); // script_data_ptr

    // Write "crate.glb" (9 bytes) into string_arena_ptr[0..8]
    const char uri[] = "crate.glb";
    for (uint32_t i = 0u; i < 9u; ++i) {
        c.local_get(3u); c.i32_const(static_cast<int32_t>(uri[i])); c.i32_store8(i);
    }

    // cmd[0] (offset 0): REGISTER_ASSET
    c.local_get(2u); c.i32_const(SKOLLA_WASM_CMD_REGISTER_ASSET); c.i32_store(0u);
    c.local_get(2u); c.i32_const(42); c.i32_store(8u);  // u0 = asset_id
    c.local_get(2u); c.i32_const(0);  c.i32_store(12u); // u1 = string offset
    c.local_get(2u); c.i32_const(9);  c.i32_store(16u); // u2 = string len

    // cmd[1] (offset 64): SPAWN_ENTITY
    c.local_get(2u); c.i32_const(SKOLLA_WASM_CMD_SPAWN_ENTITY); c.i32_store(64u + 0u);
    c.local_get(2u); c.i32_const(42); c.i32_store(64u + 8u); // u0 = asset_id
    c.local_get(2u); c.i32_const(static_cast<int32_t>(SKOLLA_RENDER_VISIBLE)); c.i32_store(64u + 12u); // u1
    c.local_get(2u); c.f32_const(3.0f); c.f32_store(64u + 24u); // px
    c.local_get(2u); c.f32_const(4.0f); c.f32_store(64u + 28u); // py
    c.local_get(2u); c.f32_const(5.0f); c.f32_store(64u + 32u); // pz
    c.local_get(2u); c.f32_const(1.0f); c.f32_store(64u + 48u); // qw
    c.local_get(2u); c.f32_const(1.0f); c.f32_store(64u + 52u); // sx
    c.local_get(2u); c.f32_const(1.0f); c.f32_store(64u + 56u); // sy
    c.local_get(2u); c.f32_const(1.0f); c.f32_store(64u + 60u); // sz

    // cmd[2] (offset 128): EMIT_HAPTIC
    c.local_get(2u); c.i32_const(SKOLLA_WASM_CMD_EMIT_HAPTIC); c.i32_store(128u + 0u);
    c.local_get(2u); c.i32_const(2); c.i32_store(128u + 8u);                   // u0 = device_id
    c.local_get(2u); c.i32_const(SKOLLA_HAPTIC_BOTH); c.i32_store(128u + 12u);   // u1 = slot
    c.local_get(2u); c.i32_const(150); c.i32_store(128u + 16u);                // u2 = duration_ms
    c.local_get(2u); c.f32_const(0.5f); c.f32_store(128u + 24u);               // f[0] = amp

    // cmd_idx = 3; loop over entities to emit APPLY_IMPULSE / DESTROY_ENTITY
    c.i32_const(3); c.local_set(7u);
    c.i32_const(0); c.local_set(6u);
    c.block();
      c.loop();
        c.local_get(6u); c.local_get(1u); c.i32_ge_u(); c.br_if(1u);
        // flags = sd[i].flags (offset 4)
        c.local_get(5u); c.local_get(6u); c.i32_const(64); c.i32_mul(); c.i32_add();
        c.i32_load(4u); c.local_set(9u);
        // dst = commands_ptr + cmd_idx * 64
        c.local_get(2u); c.local_get(7u); c.i32_const(64); c.i32_mul(); c.i32_add();
        c.local_set(8u);

        // if flags == 1: APPLY_IMPULSE
        c.local_get(9u); c.i32_const(1); c.i32_eq();
        c.if_void();
          c.local_get(8u); c.i32_const(SKOLLA_WASM_CMD_APPLY_IMPULSE); c.i32_store(0u);
          c.local_get(8u);
          c.local_get(4u); c.local_get(6u); c.i32_const(4); c.i32_mul(); c.i32_add(); c.i32_load(0u);
          c.i32_store(4u);
          c.local_get(8u); c.f32_const(20.0f); c.f32_store(28u); // f[1] = iy
          c.local_get(7u); c.i32_const(1); c.i32_add(); c.local_set(7u);
        c.end();

        // if flags == 2: DESTROY_ENTITY
        c.local_get(9u); c.i32_const(2); c.i32_eq();
        c.if_void();
          c.local_get(8u); c.i32_const(SKOLLA_WASM_CMD_DESTROY_ENTITY); c.i32_store(0u);
          c.local_get(8u);
          c.local_get(4u); c.local_get(6u); c.i32_const(4); c.i32_mul(); c.i32_add(); c.i32_load(0u);
          c.i32_store(4u);
          c.local_get(7u); c.i32_const(1); c.i32_add(); c.local_set(7u);
        c.end();

        c.local_get(6u); c.i32_const(1); c.i32_add(); c.local_set(6u);
        c.br(0u);
      c.end();
    c.end();

    // ctx->command_count = cmd_idx (offset 52)
    c.global_get(0u); c.local_get(7u); c.i32_store(52u);

    const auto bin = build_module(spec);
    CHECK(load_system(engine, bin));

    // Dynamic rigid body tagged flags=1 (receives upward impulse).
    const entt::entity dyn_e = engine.create_entity(skolla::math::TRS{{0.0f, 1.0f, 0.0f}}, 1u);
    engine.registry().emplace<skolla::ScriptData>(dyn_e, skolla::ScriptData{0u, 1u, 0u, 0u, {}});
    skolla::RigidBody rb{};
    rb.motion_type = skolla::BodyMotionType::Dynamic;
    rb.mass = 1.0f;
    rb.gravity_factor = 0.0f; // zero gravity so upward impulse is purely measurable
    skolla::Collider col{};
    CHECK(engine.add_rigid_body(dyn_e, rb, col));

    // Doomed entity tagged flags=2 (destroyed by WASM command).
    const entt::entity doomed = engine.create_entity(skolla::math::TRS{{9.0f, 0.0f, 0.0f}}, 2u);
    engine.registry().emplace<skolla::ScriptData>(doomed, skolla::ScriptData{0u, 2u, 0u, 0u, {}});

    CHECK(engine.step(1.0f / 60.0f) == SKOLLA_OK);
    SkollaFrameSnapshot snap{};
    CHECK(engine.swap_and_poll(&snap) == SKOLLA_OK);

    CHECK(engine.wasm_stats().commands_executed == 5u);
    CHECK(!engine.registry().valid(doomed));

    bool saw_asset = false;
    bool saw_haptic = false;
    bool saw_spawn_inst = false;
    for (uint32_t i = 0u; i < snap.command_count; ++i) {
        const SkollaCommand& cmd = snap.commands[i];
        if (cmd.type == SKOLLA_CMD_REGISTER_ASSET && cmd.handle_id == 42u) {
            CHECK(cmd.payload < snap.string_arena_size);
            saw_asset = (std::strcmp(snap.string_arena + cmd.payload, "crate.glb") == 0);
        } else if (cmd.type == SKOLLA_CMD_HAPTIC && cmd.handle_id == 2u) {
            const uint32_t slot = cmd.secondary_id >> 16u;
            const uint32_t amp = cmd.secondary_id & 0xFFFFu;
            saw_haptic = (slot == SKOLLA_HAPTIC_BOTH && amp >= 32767u && amp <= 32768u &&
                          cmd.payload == 150u);
        } else if (cmd.type == SKOLLA_CMD_INSTANTIATE && cmd.secondary_id == 42u) {
            saw_spawn_inst = true;
        }
    }
    CHECK(saw_asset);
    CHECK(saw_haptic);
    CHECK(saw_spawn_inst);

    bool saw_spawn_transform = false;
    for (uint32_t i = 0u; i < snap.transform_count; ++i) {
        if (snap.transforms[i].asset_id == 42u) {
            CHECK_NEAR(snap.transforms[i].px, 3.0f, 1e-5f);
            CHECK_NEAR(snap.transforms[i].py, 4.0f, 1e-5f);
            CHECK_NEAR(snap.transforms[i].pz, 5.0f, 1e-5f);
            saw_spawn_transform = true;
        }
    }
    CHECK(saw_spawn_transform);

    // Step a couple more physics ticks and verify dynamic body rose upward from impulse.
    for (int s = 0; s < 5; ++s) {
        CHECK(engine.step(1.0f / 60.0f) == SKOLLA_OK);
    }
    CHECK(engine.registry().get<skolla::WorldTransform>(dyn_e).trs.position.y > 2.0f);
    CHECK(logs.errors.load() == 0u);
}

// ---------------------------------------------------------------------------
// Test 7: Fixed-timestep WASM system + 120 Hz render interpolation
// ---------------------------------------------------------------------------
void test_fixed_timestep_wasm_and_jolt_interpolation() {
    std::printf("[7/31] Fixed-timestep WASM system + 120 Hz Jolt interpolation...\n");
    LogCapture logs;
    skolla::SkollaEngine engine(make_config(&logs));
    engine.set_fixed_timestep(1.0 / 60.0);

    // Fixed-step WASM system moves LocalTransform.py += ScriptData.f[0] * fixed_dt.
    const auto bin = build_velocity_integrator_wasm("FixedMover", SKOLLA_WASM_FLAG_FIXED_STEP);
    CHECK(load_system(engine, bin));

    const entt::entity e = engine.create_entity(skolla::math::TRS{{0.0f, 0.0f, 0.0f}}, 1u);
    skolla::ScriptData sd{};
    sd.f[0] = 6.0f; // 6 m/s => 0.1 m per 60 Hz fixed tick
    engine.registry().emplace<skolla::ScriptData>(e, sd);
    skolla::RigidBody rb{};
    rb.motion_type = skolla::BodyMotionType::Kinematic;
    skolla::Collider col{};
    CHECK(engine.add_rigid_body(e, rb, col));

    const float dt120 = 1.0f / 120.0f;
    SkollaFrameSnapshot snap{};

    // Frame 1 (t=1/120): accumulator = 0.5 fixed tick -> 0 fixed ticks yet.
    CHECK(engine.step(dt120) == SKOLLA_OK);
    CHECK(engine.wasm_stats().update_calls == 0u);

    // Frame 2 (t=2/120): 1 fixed tick -> WorldTransform.y = 0.1, alpha = 0.0 -> rendered y = 0.0.
    CHECK(engine.step(dt120) == SKOLLA_OK);
    CHECK(engine.wasm_stats().update_calls == 1u);
    CHECK(engine.swap_and_poll(&snap) == SKOLLA_OK);
    CHECK_NEAR(snap.transforms[0].py, 0.0f, 1e-3f);

    // Frame 3 (t=3/120): still 1 fixed tick, alpha = 0.5 -> rendered y = 0.05 (midpoint!).
    CHECK(engine.step(dt120) == SKOLLA_OK);
    CHECK(engine.wasm_stats().update_calls == 1u);
    CHECK(engine.swap_and_poll(&snap) == SKOLLA_OK);
    CHECK_NEAR(snap.transforms[0].py, 0.05f, 1e-3f);

    // Frame 4 (t=4/120): 2nd fixed tick -> WorldTransform.y = 0.2, Prev = 0.1, alpha = 0 -> rendered y = 0.1.
    CHECK(engine.step(dt120) == SKOLLA_OK);
    CHECK(engine.wasm_stats().update_calls == 2u);
    CHECK(engine.swap_and_poll(&snap) == SKOLLA_OK);
    CHECK_NEAR(snap.transforms[0].py, 0.1f, 1e-3f);
    CHECK(logs.errors.load() == 0u);
}

// ---------------------------------------------------------------------------
// Test 8: Component-dependency graph (runtime fallback, baked load, stale
//         fallback, priority inversion without false cycle, cycle rejection)
// ---------------------------------------------------------------------------
void test_dependency_graph_runtime_and_baked_fallback() {
    std::printf("[8/31] Component-dependency graph (runtime + baked + cycle detection)...\n");
    LogCapture logs;

    // Producer: writes ScriptData.f[0] = 42.0f
    auto make_producer = []() {
        ModuleSpec s{};
        s.desc = make_desc("Producer", 0u, SKOLLA_WASM_COMP_SCRIPT_DATA, 0u, 1u, 10);
        s.update_locals = {kI32};
        Code& c = s.update_body;
        c.local_get(1u); c.i32_eqz(); c.if_void(); c.op(0x0Fu); c.end();
        c.global_get(0u); c.i32_load(24u); c.local_set(2u);
        c.local_get(2u); c.f32_const(42.0f); c.f32_store(16u);
        return build_module(s);
    };
    // Consumer: reads ScriptData.f[0], writes LocalTransform.px = f[0] + 1.0f
    auto make_consumer = []() {
        ModuleSpec s{};
        s.desc = make_desc("Consumer", SKOLLA_WASM_COMP_SCRIPT_DATA, SKOLLA_WASM_COMP_LOCAL_TRANSFORM,
                           0u, 1u, 0); // lower priority than Producer, but runs AFTER Producer!
        s.update_locals = {kI32, kI32};
        Code& c = s.update_body;
        c.local_get(1u); c.i32_eqz(); c.if_void(); c.op(0x0Fu); c.end();
        c.global_get(0u); c.i32_load(8u);  c.local_set(2u); // lt_ptr
        c.global_get(0u); c.i32_load(24u); c.local_set(3u); // sd_ptr
        c.local_get(2u);
        c.local_get(3u); c.f32_load(16u);
        c.f32_const(1.0f); c.f32_add();
        c.f32_store(0u);
        return build_module(s);
    };
    // DisjointKind: operates on script_kind=2 -> conflict-free with Producer & Consumer!
    auto make_disjoint = []() {
        ModuleSpec s{};
        s.desc = make_desc("DisjointKind", SKOLLA_WASM_COMP_SCRIPT_DATA,
                           SKOLLA_WASM_COMP_LOCAL_TRANSFORM, 0u, 2u, 5);
        s.update_locals = {kI32};
        Code& c = s.update_body;
        c.local_get(1u); c.i32_eqz(); c.if_void(); c.op(0x0Fu); c.end();
        c.global_get(0u); c.i32_load(8u); c.local_set(2u);
        c.local_get(2u); c.f32_const(7.0f); c.f32_store(0u);
        return build_module(s);
    };
    // LateWriter: doubles LocalTransform.px on all entities (runs after Consumer & DisjointKind).
    auto make_late = []() {
        ModuleSpec s{};
        s.desc = make_desc("LateWriter", SKOLLA_WASM_COMP_LOCAL_TRANSFORM,
                           SKOLLA_WASM_COMP_LOCAL_TRANSFORM, 0u, 0u, 20);
        s.update_locals = {kI32, kI32, kI32};
        Code& c = s.update_body;
        c.global_get(0u); c.i32_load(8u); c.local_set(3u);
        c.i32_const(0); c.local_set(2u);
        c.block();
          c.loop();
            c.local_get(2u); c.local_get(1u); c.i32_ge_u(); c.br_if(1u);
            c.local_get(3u); c.local_get(2u); c.i32_const(40); c.i32_mul(); c.i32_add(); c.local_set(4u);
            c.local_get(4u);
            c.local_get(4u); c.f32_load(0u);
            c.f32_const(2.0f); c.f32_mul();
            c.f32_store(0u);
            c.local_get(2u); c.i32_const(1); c.i32_add(); c.local_set(2u);
            c.br(0u);
          c.end();
        c.end();
        return build_module(s);
    };

    const auto prod_bin = make_producer();
    const auto cons_bin = make_consumer();
    const auto disj_bin = make_disjoint();
    const auto late_bin = make_late();

    skolla::wasm::WasmSystemConfig cons_cfg{};
    cons_cfg.run_after = {"Producer"};
    skolla::wasm::WasmSystemConfig late_cfg{};
    late_cfg.run_after = {"Consumer", "DisjointKind"};

    // A) Runtime fallback schedule: register Consumer BEFORE Producer to verify
    //    explicit run_after beats both registration order AND priority!
    skolla::SkollaEngine engine_rt(make_config(&logs));
    CHECK(load_system(engine_rt, cons_bin, cons_cfg));
    CHECK(load_system(engine_rt, prod_bin));
    CHECK(load_system(engine_rt, disj_bin));
    CHECK(load_system(engine_rt, late_bin, late_cfg));
    CHECK(engine_rt.load_wasm_schedule());

    const auto sched_rt = engine_rt.wasm_schedule(false);
    CHECK(sched_rt.source == skolla::wasm::ScheduleSource::RuntimeFallback);
    // Wave 0: Producer & DisjointKind (conflict-free!), Wave 1: Consumer, Wave 2: LateWriter.
    CHECK(sched_rt.waves.size() == 3u);
    CHECK(sched_rt.waves[0].system_indices.size() == 2u);
    CHECK(sched_rt.waves[1].system_indices.size() == 1u);
    CHECK(sched_rt.waves[2].system_indices.size() == 1u);

    const entt::entity e1 = engine_rt.create_entity(skolla::math::TRS{}, 1u);
    engine_rt.registry().emplace<skolla::ScriptData>(e1, skolla::ScriptData{1u, 0u, 0u, 0u, {}});
    const entt::entity e2 = engine_rt.create_entity(skolla::math::TRS{}, 1u);
    engine_rt.registry().emplace<skolla::ScriptData>(e2, skolla::ScriptData{2u, 0u, 0u, 0u, {}});

    CHECK(engine_rt.step(0.016f) == SKOLLA_OK);
    // Producer(42) -> Consumer(43) -> LateWriter(86); DisjointKind(7) -> LateWriter(14).
    CHECK_NEAR(engine_rt.registry().get<skolla::LocalTransform>(e1).trs.position.x, 86.0f, 1e-4f);
    CHECK_NEAR(engine_rt.registry().get<skolla::LocalTransform>(e2).trs.position.x, 14.0f, 1e-4f);

    // B) Bake schedule to disk and load into a fresh engine -> must use Baked!
    const std::filesystem::path tmp_dir =
        test_dir("skolla_phase3_graph_test");
    std::filesystem::create_directories(tmp_dir);
    const std::filesystem::path baked_file = tmp_dir / "skolla_systems.graph";
    {
        std::ofstream ofs(baked_file);
        ofs << skolla::wasm::serialize_schedule(sched_rt, engine_rt.wasm_stage_metadata(false));
    }

    skolla::SkollaEngine engine_baked(make_config(&logs));
    CHECK(load_system(engine_baked, cons_bin, cons_cfg));
    CHECK(load_system(engine_baked, prod_bin));
    CHECK(load_system(engine_baked, disj_bin));
    CHECK(load_system(engine_baked, late_bin, late_cfg));
    CHECK(engine_baked.load_wasm_schedule(baked_file.string()));
    CHECK(engine_baked.wasm_stats().variable_schedule_baked);

    const entt::entity b1 = engine_baked.create_entity(skolla::math::TRS{}, 1u);
    engine_baked.registry().emplace<skolla::ScriptData>(b1, skolla::ScriptData{1u, 0u, 0u, 0u, {}});
    CHECK(engine_baked.step(0.016f) == SKOLLA_OK);
    CHECK_NEAR(engine_baked.registry().get<skolla::LocalTransform>(b1).trs.position.x, 86.0f, 1e-4f);

    // C) Tamper with baked graph (conflicting Producer & Consumer in same wave)
    //    -> must reject stale baked graph and fall back cleanly to runtime!
    {
        std::ofstream ofs(baked_file);
        ofs << "graph_version 1\n"
            << "wave 0 Producer read 0x0 write 0x10\n"
            << "wave 0 Consumer read 0x10 write 0x1\n"
            << "wave 0 DisjointKind read 0x10 write 0x1\n"
            << "wave 1 LateWriter read 0x1 write 0x1\n";
    }
    CHECK(engine_baked.load_wasm_schedule(baked_file.string()));
    CHECK(!engine_baked.wasm_stats().variable_schedule_baked); // fell back!

    // D) Cyclic explicit dependencies rejected cleanly (no hang / no partial run).
    skolla::SkollaEngine engine_cyc(make_config(&logs));
    skolla::wasm::WasmSystemConfig cyc_a{};
    cyc_a.run_after = {"Producer"};
    skolla::wasm::WasmSystemConfig cyc_b{};
    cyc_b.run_after = {"Consumer"};
    CHECK(load_system(engine_cyc, cons_bin, cyc_a));
    CHECK(load_system(engine_cyc, prod_bin, cyc_b));
    CHECK(!engine_cyc.load_wasm_schedule());

    // E) Variable and fixed stages are baked together in one file.
    const auto var_bin = build_velocity_integrator_wasm("VarMover");
    const auto fix_bin = build_velocity_integrator_wasm("FixMover", SKOLLA_WASM_FLAG_FIXED_STEP);
    skolla::SkollaEngine both_src(make_config(&logs));
    CHECK(load_system(both_src, var_bin));
    CHECK(load_system(both_src, fix_bin));
    CHECK(both_src.load_wasm_schedule());
    const std::string both = skolla::wasm::serialize_schedules(
        both_src.wasm_schedule(false), both_src.wasm_stage_metadata(false),
        both_src.wasm_schedule(true), both_src.wasm_stage_metadata(true));

    const auto load_both = [&](const std::string& graph, bool variable_baked, bool fixed_baked) {
        { std::ofstream(baked_file) << graph; }
        skolla::SkollaEngine engine(make_config(&logs));
        CHECK(load_system(engine, var_bin));
        CHECK(load_system(engine, fix_bin));
        CHECK(engine.load_wasm_schedule(baked_file.string()));
        CHECK(engine.wasm_stats().variable_schedule_baked == variable_baked);
        CHECK(engine.wasm_stats().fixed_schedule_baked == fixed_baked);
    };
    load_both(both, true, true);
    // A stale fixed section falls back alone.
    load_both("graph_version 1\nwave 0 VarMover read 0x11 write 0x11\n"
              "fixed_wave 0 Renamed read 0x11 write 0x11\n",
              true, false);
    load_both("graph_version 1\nwave 0 VarMover read 0x11 write 0x11\n", true, false);

    // F) A fixed-only project may still use plain `wave` lines.
    { std::ofstream(baked_file) << "graph_version 1\nwave 0 FixMover read 0x11 write 0x11\n"; }
    skolla::SkollaEngine fixed_only(make_config(&logs));
    CHECK(load_system(fixed_only, fix_bin));
    CHECK(fixed_only.load_wasm_schedule(baked_file.string()));
    CHECK(fixed_only.wasm_stats().fixed_schedule_baked);

    std::filesystem::remove_all(tmp_dir);
}

// ---------------------------------------------------------------------------
// Test 9: Trap containment & NaN sanitization
// ---------------------------------------------------------------------------
void test_trap_containment_and_nan_sanitization() {
    std::printf("[9/31] WASM trap containment & NaN sanitization...\n");
    LogCapture logs;
    skolla::SkollaEngine engine(make_config(&logs));

    // Module scribbles px = 1234.0f and then traps via `unreachable`.
    {
        ModuleSpec s{};
        s.desc = make_desc("Trapper", SKOLLA_WASM_COMP_LOCAL_TRANSFORM,
                           SKOLLA_WASM_COMP_LOCAL_TRANSFORM);
        s.update_locals = {kI32};
        Code& c = s.update_body;
        c.global_get(0u); c.i32_load(8u); c.local_set(2u);
        c.local_get(2u); c.f32_const(1234.0f); c.f32_store(0u);
        c.unreachable();
        const auto bin = build_module(s);
        CHECK(load_system(engine, bin));
    }

    const entt::entity e = engine.create_entity(skolla::math::TRS{{5.0f, 0.0f, 0.0f}}, 1u);
    CHECK(engine.step(0.016f) == SKOLLA_OK);
    CHECK(engine.wasm_stats().traps_caught == 1u);
    // Scribbled write MUST NOT have been scattered back after a trap!
    CHECK_NEAR(engine.registry().get<skolla::LocalTransform>(e).trs.position.x, 5.0f, 1e-6f);

    // Unload trapper, load NaN writer -> host must reject non-finite transform!
    CHECK(engine.unload_wasm_system("Trapper"));
    {
        ModuleSpec s{};
        s.desc = make_desc("NaNWriter", SKOLLA_WASM_COMP_LOCAL_TRANSFORM,
                           SKOLLA_WASM_COMP_LOCAL_TRANSFORM);
        s.update_locals = {kI32};
        Code& c = s.update_body;
        c.global_get(0u); c.i32_load(8u); c.local_set(2u);
        c.local_get(2u); c.f32_const(std::numeric_limits<float>::quiet_NaN()); c.f32_store(0u);
        const auto bin = build_module(s);
        CHECK(load_system(engine, bin));
    }
    CHECK(engine.step(0.016f) == SKOLLA_OK);
    CHECK(std::isfinite(engine.registry().get<skolla::LocalTransform>(e).trs.position.x));
    CHECK_NEAR(engine.registry().get<skolla::LocalTransform>(e).trs.position.x, 5.0f, 1e-6f);
}

// ---------------------------------------------------------------------------
// Test 10: Guest internal memory.grow safety (linear memory relocation)
// ---------------------------------------------------------------------------
void test_guest_internal_memory_grow_safety() {
    std::printf("[10/31] Guest internal memory.grow safety...\n");
    LogCapture logs;
    skolla::SkollaEngine engine(make_config(&logs));

    // Inside wasm_system_update, guest calls `memory.grow(16)` BEFORE writing
    // updated position.x = 77.5f; host MUST re-fetch linear memory base pointer!
    ModuleSpec s{};
    s.desc = make_desc("Grower", SKOLLA_WASM_COMP_LOCAL_TRANSFORM, SKOLLA_WASM_COMP_LOCAL_TRANSFORM);
    s.update_locals = {kI32};
    Code& c = s.update_body;
    c.i32_const(16); c.memory_grow(); c.drop();
    c.global_get(0u); c.i32_load(8u); c.local_set(2u);
    c.local_get(2u); c.f32_const(77.5f); c.f32_store(0u);

    const auto bin = build_module(s);
    CHECK(load_system(engine, bin));

    const entt::entity e = engine.create_entity(skolla::math::TRS{{1.0f, 0.0f, 0.0f}}, 1u);
    CHECK(engine.step(0.016f) == SKOLLA_OK);
    CHECK_NEAR(engine.registry().get<skolla::LocalTransform>(e).trs.position.x, 77.5f, 1e-5f);
    CHECK(logs.errors.load() == 0u);
}

// ---------------------------------------------------------------------------
// Test 11: Static arena fast path (zero wasm_system_bind required)
// ---------------------------------------------------------------------------
void test_static_arena_zero_bind_path() {
    std::printf("[11/31] Static arena zero-bind path...\n");
    LogCapture logs;
    skolla::SkollaEngine engine(make_config(&logs));

    ModuleSpec s{};
    s.desc = make_desc("StaticArenaSys", SKOLLA_WASM_COMP_LOCAL_TRANSFORM,
                       SKOLLA_WASM_COMP_LOCAL_TRANSFORM);
    s.desc.context_offset = 256u; // 8-byte aligned, after descriptor at 64..160
    s.desc.arena_offset = 512u;   // 16-byte aligned, non-overlapping
    s.desc.arena_size = 65536u;
    s.export_bind = false;        // NO wasm_system_bind exported!
    s.update_locals = {kI32};
    Code& c = s.update_body;
    // Read ctx->local_transforms_ptr from constant address 256 + 8.
    c.i32_const(256); c.i32_load(8u); c.local_set(2u);
    c.local_get(2u); c.f32_const(-12.25f); c.f32_store(0u);

    const auto bin = build_module(s);
    CHECK(load_system(engine, bin));

    const entt::entity e = engine.create_entity(skolla::math::TRS{}, 1u);
    CHECK(engine.step(0.016f) == SKOLLA_OK);
    CHECK_NEAR(engine.registry().get<skolla::LocalTransform>(e).trs.position.x, -12.25f, 1e-5f);
    CHECK(logs.errors.load() == 0u);
}

// ---------------------------------------------------------------------------
// Test 12: Zero steady-state C++ heap allocations with active WASM system
// ---------------------------------------------------------------------------
void test_zero_steady_state_allocations() {
    std::printf("[12/31] Zero steady-state heap allocations...\n");
    LogCapture logs;
    skolla::SkollaEngine engine(make_config(&logs));

    const auto bin = build_velocity_integrator_wasm("ZeroAllocSys", SKOLLA_WASM_FLAG_READ_INPUT);
    CHECK(load_system(engine, bin));

    for (uint32_t i = 0u; i < 200u; ++i) {
        const entt::entity e = engine.create_entity(skolla::math::TRS{}, 1u);
        skolla::ScriptData sd{};
        sd.f[0] = 1.0f;
        engine.registry().emplace<skolla::ScriptData>(e, sd);
    }

    SkollaInputEvent ev{};
    ev.device_type = SKOLLA_INPUT_KEYBOARD;
    ev.code = SKOLLA_KEY_W;
    ev.action = SKOLLA_INPUT_ACTION_PRESS;

    // Warm up arenas, snapshot triple buffers, and scratch vectors.
    SkollaFrameSnapshot snap{};
    for (int i = 0; i < 6; ++i) {
        CHECK(engine.push_input(&ev, 1u) == SKOLLA_OK);
        CHECK(engine.step(0.016f) == SKOLLA_OK);
        CHECK(engine.swap_and_poll(&snap) == SKOLLA_OK);
    }

#if SKOLLA_TEST_TRACK_ALLOCS
    g_alloc_count.store(0u, std::memory_order_relaxed);
    g_track_allocs.store(true, std::memory_order_release);
    for (int i = 0; i < 60; ++i) {
        CHECK(engine.push_input(&ev, 1u) == SKOLLA_OK);
        CHECK(engine.step(0.016f) == SKOLLA_OK);
        CHECK(engine.swap_and_poll(&snap) == SKOLLA_OK);
    }
    g_track_allocs.store(false, std::memory_order_release);
    const uint64_t allocs = g_alloc_count.load(std::memory_order_relaxed);
    if (allocs != 0u) {
        std::fprintf(stderr, "  unexpected steady-state allocations: %llu\n",
                     static_cast<unsigned long long>(allocs));
    }
    CHECK(allocs == 0u);
#else
    for (int i = 0; i < 10; ++i) {
        CHECK(engine.step(0.016f) == SKOLLA_OK);
        CHECK(engine.swap_and_poll(&snap) == SKOLLA_OK);
    }
#endif
}

// ---------------------------------------------------------------------------
// Test 13: Scene loader integration (wasm_system, wasm_graph, script) & rollback
// ---------------------------------------------------------------------------
void test_scene_loader_wasm_and_transactional_rollback() {
    std::printf("[13/31] Scene loader WASM integration & transactional rollback...\n");
    LogCapture logs;

    const std::filesystem::path tmp_dir =
        test_dir("skolla_phase3_scene_test");
    std::filesystem::remove_all(tmp_dir);
    std::filesystem::create_directories(tmp_dir / "systems");

    // Write a real .wasm module + baked skolla_systems.graph + skolla_scene.txt.
    const auto bin = build_velocity_integrator_wasm("SceneMover", 0u, 3u);
    {
        std::ofstream ofs(tmp_dir / "systems" / "mover.wasm", std::ios::binary);
        ofs.write(reinterpret_cast<const char*>(bin.data()),
                  static_cast<std::streamsize>(bin.size()));
    }
    {
        std::ofstream ofs(tmp_dir / "skolla_systems.graph");
        ofs << "graph_version 1\n"
            << "wave 0 SceneMover read 0x11 write 0x11\n";
    }
    {
        std::ofstream ofs(tmp_dir / "skolla_scene.txt");
        ofs << "asset 1 cube.glb\n"
            << "wasm_system systems/mover.wasm\n"
            << "entity BoxA pos 0 2 0 asset 1 script 3 script_f 0 4.0\n";
    }

    // Boot purely through the 6-symbol C-ABI!
    const std::string root_str = tmp_dir.string();
    SkollaEngineConfig cfg = make_config(&logs, root_str.c_str());
    void* handle = skolla_engine_create(&cfg);
    CHECK(handle != nullptr);
    if (handle != nullptr) {
        CHECK(skolla_engine_step(handle, 0.25f) == SKOLLA_OK);
        SkollaFrameSnapshot snap{};
        CHECK(skolla_engine_swap_and_poll(handle, &snap) == SKOLLA_OK);
        CHECK(snap.transform_count == 1u);
        // py = 2.0 + 4.0 * 0.25 = 3.0!
        CHECK_NEAR(snap.transforms[0].py, 3.0f, 1e-4f);
        auto* cpp_eng = static_cast<skolla::SkollaEngine*>(handle);
        CHECK(cpp_eng->wasm_stats().variable_schedule_baked);
        skolla_engine_destroy(handle);
    }

    // Transactional rollback test: scene referencing missing .wasm file must
    // leave zero entities and zero commands in the engine!
    const std::filesystem::path bad_scene = tmp_dir / "bad_scene.txt";
    {
        std::ofstream ofs(bad_scene);
        ofs << "asset 99 ghost.glb\n"
            << "wasm_system systems/does_not_exist.wasm\n"
            << "entity Ghost pos 0 0 0 asset 99\n";
    }
    skolla::SkollaEngine clean_eng(make_config(&logs));
    CHECK(skolla::scene::load_scene_file(clean_eng, bad_scene.string()) == 0u);
    CHECK(clean_eng.stats().entities_created == 0u);
    CHECK(clean_eng.stats().commands_emitted == 0u);
    CHECK(clean_eng.wasm_stats().systems_loaded == 0u);

    std::filesystem::remove_all(tmp_dir);
}

// ---------------------------------------------------------------------------
// Test 14: Dedicated SimulationWorker thread concurrency with WAMR + Jolt (TSan)
// ---------------------------------------------------------------------------
void test_async_sim_worker_with_wasm_concurrency() {
    std::printf("[14/31] Async SimulationWorker + WAMR + Jolt concurrency...\n");
    LogCapture logs;
    skolla::SkollaEngine engine(make_config(&logs));

    const auto bin = build_velocity_integrator_wasm("WorkerSys", SKOLLA_WASM_FLAG_READ_INPUT);
    CHECK(load_system(engine, bin));

    for (uint32_t i = 0u; i < 32u; ++i) {
        const entt::entity e = engine.create_entity(skolla::math::TRS{{0.0f, 1.0f, 0.0f}}, 1u);
        skolla::ScriptData sd{};
        sd.f[0] = 1.0f;
        engine.registry().emplace<skolla::ScriptData>(e, sd);
    }

    CHECK(engine.start_sim_worker(120.0));

    uint64_t last_frame = 0u;
    uint32_t polls = 0u;
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(600);
    while (std::chrono::steady_clock::now() < deadline && last_frame < 10u) {
        SkollaInputEvent ev{};
        ev.device_type = SKOLLA_INPUT_KEYBOARD;
        ev.code = SKOLLA_KEY_W;
        ev.action = SKOLLA_INPUT_ACTION_PRESS;
        (void)engine.push_input(&ev, 1u);

        SkollaFrameSnapshot snap{};
        CHECK(engine.swap_and_poll(&snap) == SKOLLA_OK);
        CHECK(snap.frame_index >= last_frame);
        if (snap.transform_count > 0u) {
            CHECK(snap.transform_count == 32u);
            CHECK(std::isfinite(snap.transforms[0].py));
        }
        last_frame = snap.frame_index;
        ++polls;
        std::this_thread::sleep_for(std::chrono::milliseconds(2));
    }

    engine.stop_sim_worker();
    CHECK(last_frame >= 10u);
    CHECK(polls > 0u);
    CHECK(engine.wasm_stats().update_calls >= 10u);
    CHECK(engine.wasm_stats().traps_caught == 0u);
    CHECK(logs.errors.load() == 0u);
}

// ---------------------------------------------------------------------------
// Test 15: Lifecycle hooks, guest wasm_alloc/wasm_free, PhysicsBody scatter,
//          and 0-entity global input-spawner system
// ---------------------------------------------------------------------------
void test_lifecycle_hooks_guest_alloc_and_physics_velocity_sync() {
    std::printf("[15/31] Lifecycle hooks, guest alloc, PhysicsBody scatter & 0-entity spawner...\n");
    LogCapture logs;
    skolla::SkollaEngine engine(make_config(&logs));

    // A) System using guest `wasm_alloc`/`wasm_free`, `wasm_system_init`/`shutdown`,
    //    and writing PhysicsBody linear velocity directly (vy = 15.0f).
    {
        ModuleSpec s{};
        s.initial_pages = 8u; // room for bump allocator starting at 4096
        s.desc = make_desc("PhysVelGuestAlloc", SKOLLA_WASM_COMP_PHYSICS_BODY,
                           SKOLLA_WASM_COMP_PHYSICS_BODY);
        // update: pb[0].vy (offset 4) = 15.0f
        s.update_locals = {kI32};
        Code& c = s.update_body;
        c.local_get(1u); c.i32_eqz(); c.if_void(); c.op(0x0Fu); c.end();
        c.global_get(0u); c.i32_load(20u); c.local_set(2u); // physics_bodies_ptr
        c.local_get(2u); c.f32_const(15.0f); c.f32_store(4u);

        // wasm_system_init: set global 1 = 4096 (bump heap cursor)
        FuncDef init_fn;
        init_fn.export_name = "wasm_system_init";
        init_fn.body.i32_const(4096);
        init_fn.body.global_set(1u);
        s.extra_funcs.push_back(std::move(init_fn));

        // wasm_system_shutdown: no-op (verifies clean invocation on unload)
        FuncDef shut_fn;
        shut_fn.export_name = "wasm_system_shutdown";
        s.extra_funcs.push_back(std::move(shut_fn));

        // wasm_alloc(size) -> ptr: simple bump allocator from global 1
        FuncDef alloc_fn;
        alloc_fn.export_name = "wasm_alloc";
        alloc_fn.params = {kI32};
        alloc_fn.results = {kI32};
        alloc_fn.locals = {kI32}; // local 1 = old_ptr
        alloc_fn.body.global_get(1u);
        alloc_fn.body.local_set(1u);
        alloc_fn.body.local_get(1u);
        alloc_fn.body.local_get(0u);
        alloc_fn.body.i32_add();
        alloc_fn.body.global_set(1u);
        alloc_fn.body.local_get(1u);
        s.extra_funcs.push_back(std::move(alloc_fn));

        // wasm_free(ptr): no-op
        FuncDef free_fn;
        free_fn.export_name = "wasm_free";
        free_fn.params = {kI32};
        s.extra_funcs.push_back(std::move(free_fn));

        const auto bin = build_module(s);
        CHECK(load_system(engine, bin));
    }

    // B) Global 0-entity spawner (read_mask=0, write_mask=0, READ_INPUT|EMIT_COMMANDS):
    //    spawns an entity at (1, 2, 3) whenever any input event arrives!
    {
        ModuleSpec s{};
        s.desc = make_desc("ZeroEntitySpawner", 0u, 0u,
                           SKOLLA_WASM_FLAG_READ_INPUT | SKOLLA_WASM_FLAG_EMIT_COMMANDS);
        s.update_locals = {kI32};
        Code& c = s.update_body;
        // if input_event_count (off 32) > 0: emit SPAWN_ENTITY(asset=9, pos=(1,2,3))
        c.global_get(0u); c.i32_load(32u);
        c.if_void();
          c.global_get(0u); c.i32_load(44u); c.local_set(2u); // commands_ptr
          c.local_get(2u); c.i32_const(SKOLLA_WASM_CMD_SPAWN_ENTITY); c.i32_store(0u);
          c.local_get(2u); c.i32_const(9); c.i32_store(8u); // asset_id
          c.local_get(2u); c.i32_const(static_cast<int32_t>(SKOLLA_RENDER_VISIBLE)); c.i32_store(12u);
          c.local_get(2u); c.f32_const(1.0f); c.f32_store(24u);
          c.local_get(2u); c.f32_const(2.0f); c.f32_store(28u);
          c.local_get(2u); c.f32_const(3.0f); c.f32_store(32u);
          c.local_get(2u); c.f32_const(1.0f); c.f32_store(48u);
          c.local_get(2u); c.f32_const(1.0f); c.f32_store(52u);
          c.local_get(2u); c.f32_const(1.0f); c.f32_store(56u);
          c.local_get(2u); c.f32_const(1.0f); c.f32_store(60u);
          c.global_get(0u); c.i32_const(1); c.i32_store(52u); // command_count = 1
        c.end();
        const auto bin = build_module(s);
        CHECK(load_system(engine, bin));
    }

    // Step with 0 entities + 1 input event -> ZeroEntitySpawner spawns entity!
    SkollaInputEvent key{};
    key.device_type = SKOLLA_INPUT_KEYBOARD;
    key.code = SKOLLA_KEY_SPACE;
    key.action = SKOLLA_INPUT_ACTION_PRESS;
    CHECK(engine.push_input(&key, 1u) == SKOLLA_OK);
    CHECK(engine.step(1.0f / 60.0f) == SKOLLA_OK);

    SkollaFrameSnapshot snap{};
    CHECK(engine.swap_and_poll(&snap) == SKOLLA_OK);
    CHECK(snap.transform_count == 1u);
    CHECK(snap.transforms[0].asset_id == 9u);
    CHECK_NEAR(snap.transforms[0].px, 1.0f, 1e-5f);
    CHECK_NEAR(snap.transforms[0].py, 2.0f, 1e-5f);
    CHECK_NEAR(snap.transforms[0].pz, 3.0f, 1e-5f);

    // Add a dynamic body and verify PhysVelGuestAlloc sets its velocity via scatter!
    const entt::entity dyn = engine.create_entity(skolla::math::TRS{{0.0f, 0.0f, 0.0f}}, 2u);
    skolla::RigidBody rb{};
    rb.motion_type = skolla::BodyMotionType::Dynamic;
    rb.mass = 1.0f;
    rb.gravity_factor = 0.0f;
    skolla::Collider col{};
    CHECK(engine.add_rigid_body(dyn, rb, col));

    for (int i = 0; i < 4; ++i) {
        CHECK(engine.step(1.0f / 60.0f) == SKOLLA_OK);
    }
    CHECK(engine.registry().get<skolla::WorldTransform>(dyn).trs.position.y > 0.5f);
    CHECK(engine.unload_wasm_system("PhysVelGuestAlloc"));
    CHECK(logs.errors.load() == 0u);
}

// ---------------------------------------------------------------------------
// Test 16: Fixed-step systems see every input event exactly once
// ---------------------------------------------------------------------------
void test_fixed_step_input_delivered_exactly_once() {
    std::printf("[16/31] Fixed-step input & pose exactly-once delivery...\n");
    LogCapture logs;
    skolla::SkollaEngine engine(make_config(&logs));

    // sd[0].u0 += input_event_count; sd[0].u1 += pose_event_count.
    ModuleSpec s{};
    s.desc = make_desc("FixedInputCounter", SKOLLA_WASM_COMP_SCRIPT_DATA, SKOLLA_WASM_COMP_SCRIPT_DATA,
                       SKOLLA_WASM_FLAG_READ_INPUT | SKOLLA_WASM_FLAG_READ_POSES |
                           SKOLLA_WASM_FLAG_FIXED_STEP);
    s.update_locals = {kI32};
    Code& c = s.update_body;
    c.global_get(0u); c.i32_load(24u); c.local_set(2u);
    c.local_get(2u); c.local_get(2u); c.i32_load(8u);
    c.global_get(0u); c.i32_load(32u); c.i32_add(); c.i32_store(8u);
    c.local_get(2u); c.local_get(2u); c.i32_load(12u);
    c.global_get(0u); c.i32_load(40u); c.i32_add(); c.i32_store(12u);
    const auto bin = build_module(s);
    CHECK(load_system(engine, bin));

    const entt::entity e = engine.create_entity(skolla::math::TRS{}, 1u);
    engine.registry().emplace<skolla::ScriptData>(e);

    SkollaInputEvent ev{};
    ev.device_type = SKOLLA_INPUT_KEYBOARD;
    ev.code = SKOLLA_KEY_SPACE;
    ev.action = SKOLLA_INPUT_ACTION_PRESS;
    SkollaPoseEvent pose{};
    pose.qw = 1.0f;

    // 120 Hz host: the event arrives on a frame that runs no fixed tick.
    CHECK(engine.push_input(&ev, 1u) == SKOLLA_OK);
    CHECK(engine.push_poses(&pose, 1u) == SKOLLA_OK);
    CHECK(engine.step(1.0f / 120.0f) == SKOLLA_OK);
    CHECK(engine.step(1.0f / 120.0f) == SKOLLA_OK);
    CHECK(engine.wasm_stats().update_calls == 1u);
    CHECK(engine.registry().get<skolla::ScriptData>(e).u0 == 1u);
    CHECK(engine.registry().get<skolla::ScriptData>(e).u1 == 1u);

    // 30 Hz host: two fixed ticks in one step must not see the event twice.
    CHECK(engine.push_input(&ev, 1u) == SKOLLA_OK);
    CHECK(engine.push_poses(&pose, 1u) == SKOLLA_OK);
    CHECK(engine.step(1.0f / 30.0f) == SKOLLA_OK);
    CHECK(engine.wasm_stats().update_calls == 3u);
    CHECK(engine.registry().get<skolla::ScriptData>(e).u0 == 2u);
    CHECK(engine.registry().get<skolla::ScriptData>(e).u1 == 2u);
    CHECK(logs.errors.load() == 0u);
}

// ---------------------------------------------------------------------------
// Test 17: A system that writes nothing must not perturb the simulation
// ---------------------------------------------------------------------------
void test_untouched_write_slices_do_not_perturb_physics() {
    std::printf("[17/31] Untouched read-write slices leave physics bit-identical...\n");
    LogCapture logs;
    skolla::SkollaEngine control(make_config(&logs));
    skolla::SkollaEngine scripted(make_config(&logs));

    ModuleSpec s{};
    s.desc = make_desc("NoOp", SKOLLA_WASM_COMP_LOCAL_TRANSFORM | SKOLLA_WASM_COMP_PHYSICS_BODY,
                       SKOLLA_WASM_COMP_LOCAL_TRANSFORM | SKOLLA_WASM_COMP_PHYSICS_BODY);
    const auto bin = build_module(s);
    CHECK(load_system(scripted, bin));

    for (skolla::SkollaEngine* engine : {&control, &scripted}) {
        for (int i = 0; i < 8; ++i) {
            skolla::math::TRS trs{};
            trs.position = {static_cast<float>(i) * 3.0f, 5.0f, 0.0f};
            trs.rotation = skolla::math::quat_normalize({0.1f * static_cast<float>(i), 0.3f, 0.2f, 0.9f});
            const entt::entity e = engine->create_entity(trs, 1u);
            skolla::RigidBody rb{};
            rb.angular_velocity = {1.0f, 2.0f, 3.0f};
            CHECK(engine->add_rigid_body(e, rb, skolla::Collider{}));
        }
    }

    uint32_t mismatches = 0u;
    for (int frame = 0; frame < 120; ++frame) {
        CHECK(control.step(1.0f / 120.0f) == SKOLLA_OK);
        CHECK(scripted.step(1.0f / 120.0f) == SKOLLA_OK);
        SkollaFrameSnapshot a{};
        SkollaFrameSnapshot b{};
        CHECK(control.swap_and_poll(&a) == SKOLLA_OK);
        CHECK(scripted.swap_and_poll(&b) == SKOLLA_OK);
        CHECK(a.transform_count == b.transform_count);
        if (a.transform_count == b.transform_count &&
            std::memcmp(a.transforms, b.transforms,
                        a.transform_count * sizeof(SkollaRenderTransform)) != 0) {
            ++mismatches;
        }
    }
    CHECK(mismatches == 0u);
}

// ---------------------------------------------------------------------------
// Test 18: Angular velocity written by a system reaches the Jolt body
// ---------------------------------------------------------------------------
void test_angular_velocity_write_reaches_physics() {
    std::printf("[18/31] PhysicsBody angular velocity write-back...\n");
    LogCapture logs;
    skolla::SkollaEngine engine(make_config(&logs));

    // pb[0].wy (offset 16) = 5.0f
    ModuleSpec s{};
    s.desc = make_desc("Spinner", SKOLLA_WASM_COMP_PHYSICS_BODY, SKOLLA_WASM_COMP_PHYSICS_BODY);
    Code& c = s.update_body;
    c.global_get(0u); c.i32_load(20u); c.f32_const(5.0f); c.f32_store(16u);
    const auto bin = build_module(s);

    const entt::entity e = engine.create_entity(skolla::math::TRS{}, 1u);
    skolla::RigidBody rb{};
    rb.gravity_factor = 0.0f;
    rb.angular_damping = 0.0f;
    CHECK(engine.add_rigid_body(e, rb, skolla::Collider{}));
    CHECK(engine.step(1.0f / 60.0f) == SKOLLA_OK); // body exists before the first write
    CHECK(load_system(engine, bin));

    for (int i = 0; i < 30; ++i) {
        CHECK(engine.step(1.0f / 60.0f) == SKOLLA_OK);
    }
    CHECK_NEAR(engine.registry().get<skolla::RigidBody>(e).angular_velocity.y, 5.0f, 1e-3f);
    CHECK(std::fabs(engine.registry().get<skolla::WorldTransform>(e).trs.rotation.y) > 0.5f);
    CHECK(logs.errors.load() == 0u);
}

// ---------------------------------------------------------------------------
// Test 19: A failed arena reallocation must never leave a freed arena in use
// ---------------------------------------------------------------------------
void test_failed_arena_growth_keeps_a_live_arena() {
    std::printf("[19/31] Failed arena growth never reuses freed guest memory...\n");
    LogCapture logs;
    skolla::SkollaEngine engine(make_config(&logs));

    ModuleSpec s{};
    s.initial_pages = 4u;
    s.desc = make_desc("OneShotAlloc",
                       SKOLLA_WASM_COMP_LOCAL_TRANSFORM | SKOLLA_WASM_COMP_SCRIPT_DATA,
                       SKOLLA_WASM_COMP_SCRIPT_DATA);
    // if (mem[16] == ctx) -> the bound arena was freed: sd[0].u1 = 1. Always sd[0].u0 += 1.
    s.update_locals = {kI32};
    Code& c = s.update_body;
    c.global_get(0u); c.i32_load(24u); c.local_set(2u);
    c.local_get(2u); c.local_get(2u); c.i32_load(8u); c.i32_const(1); c.i32_add(); c.i32_store(8u);
    c.i32_const(16); c.i32_load(0u); c.global_get(0u); c.i32_eq();
    c.if_void();
      c.local_get(2u); c.i32_const(1); c.i32_store(12u);
    c.end();

    // wasm_alloc: succeeds once (4096), then always reports out-of-memory.
    FuncDef alloc_fn;
    alloc_fn.export_name = "wasm_alloc";
    alloc_fn.params = {kI32};
    alloc_fn.results = {kI32};
    alloc_fn.body.global_get(1u);
    alloc_fn.body.op(0x04u); alloc_fn.body.op(kI32); // if (result i32)
      alloc_fn.body.i32_const(0);
    alloc_fn.body.op(0x05u); // else
      alloc_fn.body.i32_const(1); alloc_fn.body.global_set(1u);
      alloc_fn.body.i32_const(4096);
    alloc_fn.body.end();
    s.extra_funcs.push_back(std::move(alloc_fn));
    // wasm_free(ptr): records the freed pointer at address 16.
    FuncDef free_fn;
    free_fn.export_name = "wasm_free";
    free_fn.params = {kI32};
    free_fn.body.i32_const(16); free_fn.body.local_get(0u); free_fn.body.i32_store(0u);
    s.extra_funcs.push_back(std::move(free_fn));

    const auto bin = build_module(s);
    CHECK(load_system(engine, bin));

    const entt::entity first = engine.create_entity(skolla::math::TRS{}, 1u);
    engine.registry().emplace<skolla::ScriptData>(first);
    CHECK(engine.step(0.016f) == SKOLLA_OK);
    CHECK(engine.registry().get<skolla::ScriptData>(first).u0 == 1u);

    std::vector<entt::entity> crowd;
    for (int i = 0; i < 2000; ++i) {
        crowd.push_back(engine.create_entity(skolla::math::TRS{}, 1u));
        engine.registry().emplace<skolla::ScriptData>(crowd.back());
    }
    CHECK(engine.step(0.016f) == SKOLLA_OK); // growth fails; the system is skipped
    CHECK(engine.wasm_stats().update_calls == 1u);
    for (const entt::entity e : crowd) {
        engine.destroy_entity(e);
    }

    CHECK(engine.step(0.016f) == SKOLLA_OK);
    CHECK(engine.wasm_stats().update_calls == 2u);
    CHECK(engine.registry().get<skolla::ScriptData>(first).u0 == 2u);
    CHECK(engine.registry().get<skolla::ScriptData>(first).u1 == 0u);
}

// ---------------------------------------------------------------------------
// Test 20: call_indirect as emitted by LLVM 19+ (clang, rustc, zig)
// ---------------------------------------------------------------------------
void test_modern_toolchain_call_indirect_encoding() {
    std::printf("[20/31] LLVM 19+ call_indirect encoding...\n");
    LogCapture logs;
    skolla::SkollaEngine engine(make_config(&logs));

    ModuleSpec s{};
    s.desc = make_desc("FnPointers", SKOLLA_WASM_COMP_LOCAL_TRANSFORM, SKOLLA_WASM_COMP_LOCAL_TRANSFORM);
    FuncDef callee; // function 3 (after descriptor, bind, update); type index 3
    callee.body.global_get(0u); callee.body.i32_load(8u);
    callee.body.f32_const(42.0f); callee.body.f32_store(0u);
    s.extra_funcs.push_back(std::move(callee));
    s.table_func = 3;
    Code& c = s.update_body;
    c.i32_const(0);
    c.op(0x11u); c.op(0x03u); // call_indirect (type 3)
    for (const uint8_t byte : std::initializer_list<uint8_t>{0x80, 0x80, 0x80, 0x80, 0x00}) {
        c.op(byte); // table 0 as a relocatable 5-byte LEB128
    }
    const auto bin = build_module(s);
    CHECK(load_system(engine, bin));

    const entt::entity e = engine.create_entity(skolla::math::TRS{}, 1u);
    CHECK(engine.step(0.016f) == SKOLLA_OK);
    CHECK_NEAR(engine.registry().get<skolla::LocalTransform>(e).trs.position.x, 42.0f, 1e-5f);
}

// ---------------------------------------------------------------------------
// Test 21: Compiled Mode falls back to .wasm when the sibling .aot is unusable
// ---------------------------------------------------------------------------
void test_compiled_mode_unusable_aot_falls_back_to_bytecode() {
    std::printf("[21/31] Compiled Mode .aot -> .wasm fallback...\n");
    LogCapture logs;
    const std::filesystem::path tmp_dir =
        test_dir("skolla_phase3_aot_test");
    std::filesystem::create_directories(tmp_dir);
    const auto bin = build_velocity_integrator_wasm("AotFallback");
    {
        std::ofstream ofs(tmp_dir / "sys.wasm", std::ios::binary);
        ofs.write(reinterpret_cast<const char*>(bin.data()),
                  static_cast<std::streamsize>(bin.size()));
        std::ofstream bad(tmp_dir / "sys.aot", std::ios::binary);
        bad << std::string("\0aot\xff\xff\xff\xff stale", 14);
    }
    SkollaEngineConfig cfg = make_config(&logs);
    cfg.is_compiled_mode = 1u;
    skolla::SkollaEngine engine(cfg);
    CHECK(engine.load_wasm_system_file((tmp_dir / "sys.wasm").string()));
    CHECK(engine.wasm_stats().systems_loaded == 1u);
    CHECK(logs.errors.load() == 0u); // a load that succeeds reports no error
    std::filesystem::remove_all(tmp_dir);
}

// ---------------------------------------------------------------------------
// Test 22: Repeating faults are rate limited; unbakeable names are rejected
// ---------------------------------------------------------------------------
void test_fault_log_rate_limit_and_name_validation() {
    std::printf("[22/31] Fault log rate limiting & system name validation...\n");
    LogCapture logs;
    skolla::SkollaEngine engine(make_config(&logs));

    ModuleSpec bad{};
    bad.desc = make_desc("Has Space", 0u, 0u);
    const auto bad_bin = build_module(bad);
    CHECK(!load_system(engine, bad_bin));

    ModuleSpec s{};
    s.desc = make_desc("AlwaysTraps", 0u, 0u);
    s.update_body.unreachable();
    const auto bin = build_module(s);
    CHECK(load_system(engine, bin));

    const uint32_t errors_before = logs.errors.load();
    for (int i = 0; i < 100; ++i) {
        CHECK(engine.step(0.016f) == SKOLLA_OK);
    }
    CHECK(engine.wasm_stats().traps_caught == 100u);
    CHECK(logs.errors.load() - errors_before == 1u);
}

// ---------------------------------------------------------------------------
// Test 23: A guest that never returns is stopped and disabled
// ---------------------------------------------------------------------------
void test_runaway_guest_is_terminated_and_disabled() {
    std::printf("[23/31] Runaway guest is terminated, disabled, and the sim continues...\n");
    LogCapture logs;
    skolla::SkollaEngine engine(make_config(&logs));

    skolla::wasm::WasmSystemConfig limited{};
    limited.instruction_budget = 1'000'000u;
    limited.priority = -10;
    limited.override_priority = true;

    // Writes px = 999 and then spins, once through `br` and once through `br_if`.
    for (const bool conditional : {false, true}) {
        ModuleSpec s{};
        s.desc = make_desc(conditional ? "SpinBrIf" : "SpinBr", SKOLLA_WASM_COMP_LOCAL_TRANSFORM,
                           SKOLLA_WASM_COMP_LOCAL_TRANSFORM);
        Code& c = s.update_body;
        c.global_get(0u); c.i32_load(8u); c.f32_const(999.0f); c.f32_store(0u);
        c.loop();
        if (conditional) {
            c.i32_const(1); c.br_if(0u);
        } else {
            c.br(0u);
        }
        c.end();
        const auto bin = build_module(s);
        CHECK(load_system(engine, bin, limited));
    }
    const auto healthy = build_velocity_integrator_wasm("Healthy");
    CHECK(load_system(engine, healthy));

    const entt::entity e = engine.create_entity(skolla::math::TRS{}, 1u);
    skolla::ScriptData sd{};
    sd.f[0] = 1.0f;
    engine.registry().emplace<skolla::ScriptData>(e, sd);

    for (int i = 0; i < 5; ++i) {
        CHECK(engine.step(0.016f) == SKOLLA_OK);
    }
    CHECK(engine.wasm_stats().budget_exhausted == 2u);
    CHECK(engine.wasm_stats().update_calls == 7u); // 5 healthy + 1 per runaway
    CHECK_NEAR(engine.registry().get<skolla::LocalTransform>(e).trs.position.x, 0.0f, 1e-6f);
    CHECK_NEAR(engine.registry().get<skolla::LocalTransform>(e).trs.position.y, 0.08f, 1e-5f);
    CHECK(logs.errors.load() == 2u);

    // A hanging wasm_system_init() fails the load instead of the process.
    ModuleSpec s{};
    s.desc = make_desc("SpinInit", 0u, 0u);
    FuncDef init_fn;
    init_fn.export_name = "wasm_system_init";
    init_fn.body.loop(); init_fn.body.br(0u); init_fn.body.end();
    s.extra_funcs.push_back(std::move(init_fn));
    const auto bin = build_module(s);
    CHECK(!load_system(engine, bin, limited));
    CHECK(engine.wasm_stats().systems_loaded == 3u);
    CHECK(engine.unload_wasm_system("SpinBr"));
}

// ---------------------------------------------------------------------------
// Test 24: A trap is not sticky: the system runs again on the next step
// ---------------------------------------------------------------------------
void test_trap_is_not_sticky() {
    std::printf("[24/31] A trapped system runs again next step...\n");
    LogCapture logs;
    skolla::SkollaEngine engine(make_config(&logs));

    // First call traps; later calls do sd[0].u0 += 1 in a loop of 3.
    ModuleSpec s{};
    s.desc = make_desc("TrapOnce", SKOLLA_WASM_COMP_SCRIPT_DATA, SKOLLA_WASM_COMP_SCRIPT_DATA);
    s.update_locals = {kI32, kI32};
    Code& c = s.update_body;
    c.global_get(1u); c.i32_eqz(); c.if_void();
      c.i32_const(1); c.global_set(1u);
      c.unreachable();
    c.end();
    c.global_get(0u); c.i32_load(24u); c.local_set(2u);
    c.loop();
      c.local_get(2u); c.local_get(2u); c.i32_load(8u); c.i32_const(1); c.i32_add(); c.i32_store(8u);
      c.local_get(3u); c.i32_const(1); c.i32_add(); c.local_set(3u);
      c.local_get(3u); c.i32_const(3); c.i32_lt_u(); c.br_if(0u);
    c.end();
    const auto bin = build_module(s);
    CHECK(load_system(engine, bin));

    const entt::entity e = engine.create_entity(skolla::math::TRS{}, 1u);
    engine.registry().emplace<skolla::ScriptData>(e);
    for (int i = 0; i < 3; ++i) {
        CHECK(engine.step(0.016f) == SKOLLA_OK);
    }
    CHECK(engine.wasm_stats().traps_caught == 1u);
    CHECK(engine.wasm_stats().budget_exhausted == 0u);
    CHECK(engine.registry().get<skolla::ScriptData>(e).u0 == 6u);
}

// ---------------------------------------------------------------------------
// Test 25: Out-of-bounds accesses and runaway recursion trap
// ---------------------------------------------------------------------------
void test_memory_and_stack_bounds() {
    std::printf("[25/31] Out-of-bounds access & stack overflow are contained...\n");
    LogCapture logs;
    skolla::SkollaEngine engine(make_config(&logs));

    for (const bool is_store : {false, true}) {
        ModuleSpec s{};
        s.desc = make_desc(is_store ? "OobStore" : "OobLoad", 0u, 0u);
        Code& c = s.update_body;
        c.i32_const(0x7FFFFFF0);
        if (is_store) {
            c.i32_const(1); c.i32_store(0u);
        } else {
            c.i32_load(0u); c.drop();
        }
        const auto bin = build_module(s);
        CHECK(load_system(engine, bin));
    }
    uint32_t expected_traps = 2u;

#if defined(__SANITIZE_ADDRESS__)
    const bool check_recursion = !g_aot; // WAMR's native stack check is off under ASan
#else
    const bool check_recursion = true;
#endif
    if (check_recursion) {
        ModuleSpec s{};
        s.desc = make_desc("Recursor", 0u, 0u);
        FuncDef rec; // function 3 calls itself
        rec.body.op(0x10u); rec.body.op(0x03u);
        // A store after the call keeps AOT from turning recursion into a loop.
        rec.body.i32_const(0); rec.body.i32_const(0); rec.body.i32_load(0u);
        rec.body.i32_const(1); rec.body.i32_add(); rec.body.i32_store(0u);
        s.extra_funcs.push_back(std::move(rec));
        s.update_body.op(0x10u); s.update_body.op(0x03u);
        const auto bin = build_module(s);
        CHECK(load_system(engine, bin));
        ++expected_traps;
    }

    CHECK(engine.step(0.016f) == SKOLLA_OK);
    CHECK(engine.wasm_stats().traps_caught == expected_traps);
    CHECK(engine.wasm_stats().budget_exhausted == 0u);
}

// ---------------------------------------------------------------------------
// Test 26: Only .aot files built by skolla_aotc.py are loaded
// ---------------------------------------------------------------------------
void test_aot_requires_safety_marker() {
    std::printf("[26/31] AOT modules require skolla_aotc.py...\n");
#if defined(SKOLLA_TEST_WAMRC)
    if (!g_aot) {
        return;
    }
    LogCapture logs;
    const auto wasm = build_velocity_integrator_wasm("Marked");
    const auto unmarked = compile_aot(wasm, false);
    const auto marked = compile_aot(wasm, true);
    CHECK(!unmarked.empty());
    CHECK(!marked.empty());

    skolla::SkollaEngine direct(make_config(&logs));
    CHECK(!direct.load_wasm_system_bytes(unmarked.data(), unmarked.size()));

    // Compiled Mode: the marked sibling is used, an unmarked one is skipped.
    const std::filesystem::path dir = test_dir("skolla_phase3_marker");
    std::filesystem::create_directories(dir);
    write_file(dir / "sys.wasm", wasm);
    SkollaEngineConfig cfg = make_config(&logs);
    cfg.is_compiled_mode = 1u;

    write_file(dir / "sys.aot", unmarked);
    skolla::SkollaEngine fallback(cfg);
    CHECK(fallback.load_wasm_system_file((dir / "sys.wasm").string()));
    CHECK(logs.aot_loads.load() == 0u);

    write_file(dir / "sys.aot", marked);
    skolla::SkollaEngine compiled(cfg);
    CHECK(compiled.load_wasm_system_file((dir / "sys.wasm").string()));
    CHECK(logs.aot_loads.load() == 1u);
    std::filesystem::remove_all(dir);
#endif
}

// ---------------------------------------------------------------------------
// Test 27: A system written in C and built with a stock clang toolchain
// ---------------------------------------------------------------------------
void test_clang_built_c_guest() {
    std::printf("[27/31] clang-built C guest...\n");
#if defined(SKOLLA_TEST_C_GUEST)
    std::ifstream file(SKOLLA_TEST_C_GUEST, std::ios::binary);
    const std::vector<uint8_t> wasm{std::istreambuf_iterator<char>(file),
                                    std::istreambuf_iterator<char>()};
    CHECK(!wasm.empty());

    LogCapture logs;
    skolla::SkollaEngine engine(make_config(&logs));
    skolla::wasm::WasmSystemConfig cfg{};
    cfg.instruction_budget = 1'000'000u;
    CHECK(load_system(engine, wasm, cfg));

    const entt::entity up = engine.create_entity(skolla::math::TRS{}, 1u);
    const entt::entity down = engine.create_entity(skolla::math::TRS{}, 1u);
    skolla::ScriptData sd{};
    sd.f[0] = 10.0f;
    engine.registry().emplace<skolla::ScriptData>(up, sd);
    sd.u1 = 1u;
    engine.registry().emplace<skolla::ScriptData>(down, sd);

    for (int i = 0; i < 3; ++i) {
        CHECK(engine.step(0.1f) == SKOLLA_OK);
    }
    CHECK_NEAR(engine.registry().get<skolla::LocalTransform>(up).trs.position.y, 3.0f, 1e-5f);
    CHECK_NEAR(engine.registry().get<skolla::LocalTransform>(down).trs.position.y, -3.0f, 1e-5f);
    CHECK(engine.registry().get<skolla::ScriptData>(up).u0 == 3u);
    CHECK(logs.errors.load() == 0u);

    engine.registry().get<skolla::ScriptData>(up).flags = 0xDEADu; // loop forever
    CHECK(engine.step(0.1f) == SKOLLA_OK);
    CHECK(engine.wasm_stats().budget_exhausted == 1u);
#else
    std::printf("      skipped: no wasm-capable clang (SKOLLA_WASM_CLANG)\n");
#endif
}

// ---------------------------------------------------------------------------
// Runtime loading (plan "Interpreted Mode"): the host loads further projects,
// each as its own engine instance, while others keep running. These tests use
// only the six C-ABI functions, as a host does.
// ---------------------------------------------------------------------------
struct HostLog {
    std::mutex                       mutex;
    std::string                      text;
    std::atomic<uint32_t>            errors{0};
    std::function<void(const char*)> on_message; // set before the engine exists

    static void callback(uint32_t level, const char* msg, void* ud) {
        auto* self = static_cast<HostLog*>(ud);
        if (level == SKOLLA_LOG_LEVEL_ERROR) {
            self->errors.fetch_add(1u);
        }
        {
            std::lock_guard<std::mutex> lock(self->mutex);
            self->text.append(msg).push_back('\n');
        }
        if (self->on_message) {
            self->on_message(msg);
        }
    }

    bool mentions(const char* needle) {
        std::lock_guard<std::mutex> lock(mutex);
        return text.find(needle) != std::string::npos;
    }
};

/** @brief Writes `<tmp>/<dir>/skolla_scene.txt` plus its WASM system. */
std::string write_project(const char* dir, const std::vector<uint8_t>& wasm, float speed,
                          const std::string& asset, const std::string& system_options = {}) {
    const std::filesystem::path root = test_dir(dir);
    std::filesystem::remove_all(root);
    std::filesystem::create_directories(root / "systems");
    write_file(root / "systems" / "main.wasm", wasm);
#if defined(SKOLLA_TEST_WAMRC)
    if (g_aot) {
        write_file(root / "systems" / "main.aot", compile_aot(wasm));
    }
#endif
    std::ofstream(root / "skolla_scene.txt")
        << "asset 1 " << asset << "\n"
        << "wasm_system systems/main.wasm " << system_options << "\n"
        << "entity Mover pos 0 0 0 asset 1 script 1 script_f 0 " << speed << "\n"
        << "entity Crate pos 3 5 0 asset 1 body dynamic\n"
        << "entity Floor pos -3 -1 0 asset 1 collider box 10 1 10\n";
    return root.string();
}

SkollaEngineConfig host_config(const std::string& root, HostLog& log,
                             uint32_t flags = SKOLLA_CONFIG_NONE) {
    SkollaEngineConfig cfg{};
    cfg.abi_version = SKOLLA_ENGINE_ABI_VERSION;
    cfg.struct_size = static_cast<uint32_t>(sizeof(cfg));
    cfg.project_root_path = root.c_str();
    cfg.is_compiled_mode = g_aot ? 1u : 0u; // AOT mode: load the .aot siblings
    cfg.flags = flags;
    cfg.log_callback = &HostLog::callback;
    cfg.log_user_data = &log;
    return cfg;
}

constexpr float kFrame = 1.0f / 60.0f;

SkollaFrameSnapshot step_and_poll(void* engine) {
    SkollaFrameSnapshot snap{};
    CHECK(skolla_engine_step(engine, kFrame) == SKOLLA_OK);
    CHECK(skolla_engine_swap_and_poll(engine, &snap) == SKOLLA_OK);
    return snap;
}

/** @brief Height of the Mover (the only entity at x = 0). */
float mover_height(const SkollaFrameSnapshot& snap) {
    for (uint32_t i = 0u; i < snap.transform_count; ++i) {
        if (snap.transforms[i].px == 0.0f) {
            return snap.transforms[i].py;
        }
    }
    return std::numeric_limits<float>::quiet_NaN();
}

uint32_t count_commands(const SkollaFrameSnapshot& snap, uint32_t type) {
    uint32_t n = 0u;
    for (uint32_t i = 0u; i < snap.command_count; ++i) {
        n += snap.commands[i].type == type ? 1u : 0u;
    }
    return n;
}

/**
 * @brief Loads a project on a loader thread while `frame()` keeps running on
 *        this one. Returns the new engine.
 */
template <typename Frame>
void* load_while_running(const SkollaEngineConfig& cfg, Frame&& frame) {
    std::atomic<bool> loaded{false};
    void* engine = nullptr;
    std::thread loader([&] {
        engine = skolla_engine_create(&cfg);
        loaded.store(true, std::memory_order_release);
    });
    while (!loaded.load(std::memory_order_acquire)) {
        frame();
    }
    loader.join();
    return engine;
}

/** @brief Parks the loading thread until `frames` advances: proves no blocking. */
void require_progress_during_load(HostLog& log, const char* at_message,
                                  const std::atomic<uint64_t>& frames,
                                  std::atomic<bool>& progressed) {
    log.on_message = [&frames, &progressed, at_message](const char* msg) {
        if (std::strstr(msg, at_message) == nullptr) {
            return;
        }
        const uint64_t start = frames.load();
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(10);
        while (frames.load() < start + 10u && std::chrono::steady_clock::now() < deadline) {
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
        progressed.store(frames.load() >= start + 10u);
    };
}

void test_runtime_load_while_another_engine_runs() {
    std::printf("[28/31] Loading a project while another one runs...\n");
    HostLog log_a;
    HostLog log_b;
    HostLog log_control;
    const std::string dir_a =
        write_project("skolla_rt_a", build_velocity_integrator_wasm("MoverA"), 1.0f, "a.glb");
    const std::string dir_b =
        write_project("skolla_rt_b", build_velocity_integrator_wasm("MoverB"), 2.0f, "b.glb");

    const SkollaEngineConfig cfg_a = host_config(dir_a, log_a);
    const SkollaEngineConfig cfg_b = host_config(dir_b, log_b);
    const SkollaEngineConfig cfg_control = host_config(dir_a, log_control);
    void* a = skolla_engine_create(&cfg_a);
    void* control = skolla_engine_create(&cfg_control); // never shares a moment with B

    std::atomic<uint64_t> frames{0};
    uint32_t mismatches = 0u;
    float a_expected = 0.0f; // the guest adds speed * dt once per step
    float a_height = 0.0f;
    const auto frame = [&] {
        const SkollaFrameSnapshot sa = step_and_poll(a);
        const SkollaFrameSnapshot sc = step_and_poll(control);
        a_height = mover_height(sa);
        if (sa.transform_count != 3u || sc.transform_count != 3u ||
            std::memcmp(sa.transforms, sc.transforms, 3u * sizeof(SkollaRenderTransform)) != 0) {
            ++mismatches;
        }
        a_expected += kFrame;
        frames.fetch_add(1u);
    };
    frame();

    std::atomic<bool> progressed{false};
    require_progress_during_load(log_b, "system 'MoverB'", frames, progressed);
    void* b = load_while_running(cfg_b, frame);
    log_b.on_message = nullptr;
    CHECK(b != nullptr);
    CHECK(progressed.load()); // A kept stepping while B was mid-load

    // B announces itself on its first step, with its own handles and assets.
    SkollaFrameSnapshot sb = step_and_poll(b);
    CHECK(count_commands(sb, SKOLLA_CMD_REGISTER_ASSET) == 1u);
    CHECK(count_commands(sb, SKOLLA_CMD_INSTANTIATE) == 3u);
    for (uint32_t i = 0u; i < sb.command_count; ++i) {
        if (sb.commands[i].type == SKOLLA_CMD_REGISTER_ASSET) {
            CHECK(std::strcmp(sb.string_arena + sb.commands[i].payload, "b.glb") == 0);
        } else if (sb.commands[i].type == SKOLLA_CMD_INSTANTIATE) {
            CHECK(sb.commands[i].handle_id >= 1u && sb.commands[i].handle_id <= 3u);
        }
    }
    float b_expected = 2.0f * kFrame;
    for (int i = 0; i < 9; ++i) {
        frame();
        sb = step_and_poll(b);
        b_expected += 2.0f * kFrame;
    }
    CHECK(mismatches == 0u); // loading and running B did not perturb A
    CHECK(a_height == a_expected);
    CHECK(mover_height(sb) == b_expected);

    // Each callback hears its own engine only.
    CHECK(log_a.mentions("MoverA") && !log_a.mentions("MoverB"));
    CHECK(log_b.mentions("MoverB") && !log_b.mentions("MoverA"));
    const SkollaInputEvent ev{};
    CHECK(skolla_engine_push_input(a, &ev, 1u, 16u) == SKOLLA_ERR_ABI_MISMATCH);
    CHECK(log_a.errors.load() == 1u);
    CHECK(log_b.errors.load() == 0u);

    // Unload and reload the second project, on a loader thread, repeatedly.
    for (int round = 0; round < 3; ++round) {
        std::thread unloader([b] { skolla_engine_destroy(b); });
        frame();
        unloader.join();
        b = load_while_running(cfg_b, frame);
        CHECK(b != nullptr);
        sb = step_and_poll(b);
        CHECK(sb.transform_count == 3u);
        CHECK(count_commands(sb, SKOLLA_CMD_INSTANTIATE) == 3u);
    }
    CHECK(mismatches == 0u);

    // The first engine may also go first; the second one keeps working.
    skolla_engine_destroy(a);
    skolla_engine_destroy(control);
    const float before = mover_height(step_and_poll(b));
    CHECK_NEAR(mover_height(step_and_poll(b)) - before, 2.0f * kFrame, 1e-5f);
    CHECK(log_b.errors.load() == 0u);
    skolla_engine_destroy(b);
}

void test_runtime_load_beside_a_sim_worker() {
    std::printf("[29/31] Loading a project beside a sim worker engine...\n");
    HostLog log_a;
    HostLog log_b;
    const std::string dir_a =
        write_project("skolla_rt_wa", build_velocity_integrator_wasm("WorkerA"), 1.0f, "a.glb");
    const std::string dir_b =
        write_project("skolla_rt_wb", build_velocity_integrator_wasm("WorkerB"), 2.0f, "b.glb");

    const SkollaEngineConfig cfg_a = host_config(dir_a, log_a, SKOLLA_CONFIG_ASYNC_SIM_THREAD);
    const SkollaEngineConfig cfg_b = host_config(dir_b, log_b, SKOLLA_CONFIG_ASYNC_SIM_THREAD);
    void* a = skolla_engine_create(&cfg_a);

    std::atomic<uint64_t> frames{0};
    std::atomic<bool> progressed{false};
    const auto poll_a = [&] {
        SkollaFrameSnapshot snap{};
        CHECK(skolla_engine_swap_and_poll(a, &snap) == SKOLLA_OK);
        frames.store(snap.frame_index);
        std::this_thread::sleep_for(std::chrono::milliseconds(2));
    };
    require_progress_during_load(log_b, "system 'WorkerB'", frames, progressed);
    void* b = load_while_running(cfg_b, poll_a);
    log_b.on_message = nullptr;
    CHECK(b != nullptr);
    CHECK(progressed.load());

    SkollaFrameSnapshot sb{};
    uint32_t instantiated = 0u;
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(10);
    while (sb.frame_index < 5u && std::chrono::steady_clock::now() < deadline) {
        poll_a();
        CHECK(skolla_engine_swap_and_poll(b, &sb) == SKOLLA_OK);
        instantiated += count_commands(sb, SKOLLA_CMD_INSTANTIATE);
    }
    CHECK(sb.frame_index >= 5u);
    CHECK(instantiated == 3u);
    CHECK(!log_a.mentions("WorkerB") && !log_b.mentions("WorkerA"));
    CHECK(log_a.errors.load() == 0u && log_b.errors.load() == 0u);
    skolla_engine_destroy(b);
    skolla_engine_destroy(a);
}

/** @brief sd[0].u0 = value left by start function then static constructor. */
std::vector<uint8_t> build_hooked_wasm(bool hang_in_start, bool hang_in_ctors) {
    ModuleSpec s{};
    s.desc = make_desc("Hooked", SKOLLA_WASM_COMP_SCRIPT_DATA, SKOLLA_WASM_COMP_SCRIPT_DATA);
    s.update_locals = {kI32};
    Code& c = s.update_body;
    c.global_get(0u); c.i32_load(24u); c.local_set(2u);
    c.local_get(2u); c.i32_const(20); c.i32_load(0u); c.i32_store(8u);

    FuncDef start; // function 3: mem[16] = 7
    if (hang_in_start) {
        start.body.loop(); start.body.br(0u); start.body.end();
    }
    start.body.i32_const(16); start.body.i32_const(7); start.body.i32_store(0u);
    s.extra_funcs.push_back(std::move(start));
    s.start_func = 3;

    FuncDef ctors; // mem[20] = mem[16] + 1
    ctors.export_name = "__wasm_call_ctors";
    if (hang_in_ctors) {
        ctors.body.loop(); ctors.body.br(0u); ctors.body.end();
    }
    ctors.body.i32_const(20); ctors.body.i32_const(16); ctors.body.i32_load(0u);
    ctors.body.i32_const(1); ctors.body.i32_add(); ctors.body.i32_store(0u);
    s.extra_funcs.push_back(std::move(ctors));
    return build_module(s);
}

void test_runtime_load_of_broken_or_hanging_projects() {
    std::printf("[30/31] Broken or hanging projects cannot disturb a running one...\n");

    // Well-behaved load-time code still runs, start function first.
    {
        LogCapture logs;
        skolla::SkollaEngine engine(make_config(&logs));
        CHECK(load_system(engine, build_hooked_wasm(false, false)));
        const entt::entity e = engine.create_entity(skolla::math::TRS{}, 1u);
        engine.registry().emplace<skolla::ScriptData>(e);
        CHECK(engine.step(kFrame) == SKOLLA_OK);
        CHECK(engine.registry().get<skolla::ScriptData>(e).u0 == 8u);
        CHECK(logs.errors.load() == 0u);
    }

    ModuleSpec spin_init{};
    spin_init.desc = make_desc("SpinInit", 0u, 0u);
    FuncDef init_fn;
    init_fn.export_name = "wasm_system_init";
    init_fn.body.loop(); init_fn.body.br(0u); init_fn.body.end();
    spin_init.extra_funcs.push_back(std::move(init_fn));

    const std::string budget = "instruction_budget 1000000";
    const std::string projects[] = {
        write_project("skolla_rt_bad_module", {0x00u, 0x61u, 0x73u, 0x6Du}, 1.0f, "x.glb"),
        write_project("skolla_rt_spin_init", build_module(spin_init), 1.0f, "x.glb", budget),
        write_project("skolla_rt_spin_start", build_hooked_wasm(true, false), 1.0f, "x.glb", budget),
        write_project("skolla_rt_spin_ctors", build_hooked_wasm(false, true), 1.0f, "x.glb", budget),
    };

    HostLog log_a;
    const std::string dir_a =
        write_project("skolla_rt_good", build_velocity_integrator_wasm("Good"), 1.0f, "a.glb");
    const SkollaEngineConfig cfg_a = host_config(dir_a, log_a);
    void* a = skolla_engine_create(&cfg_a);
    float a_expected = 0.0f; // the guest adds speed * dt once per step
    float a_height = 0.0f;
    const auto frame = [&] {
        a_height = mover_height(step_and_poll(a));
        a_expected += kFrame;
    };

    for (const std::string& dir : projects) {
        HostLog log_bad;
        const SkollaEngineConfig cfg = host_config(dir, log_bad);
        void* bad = load_while_running(cfg, frame);
        // The handle is valid but empty; the errors tell the host the load failed.
        CHECK(bad != nullptr);
        CHECK(log_bad.errors.load() > 0u);
        const SkollaFrameSnapshot snap = step_and_poll(bad);
        CHECK(snap.transform_count == 0u);
        CHECK(snap.command_count == 0u);
        skolla_engine_destroy(bad);
    }
    frame();
    CHECK(log_a.errors.load() == 0u);
    CHECK(a_height == a_expected);
    skolla_engine_destroy(a);
}

} // namespace

// ---------------------------------------------------------------------------
// Test 31: a second scene adds systems beside the running ones
// ---------------------------------------------------------------------------
void test_additive_scene_keeps_running_systems() {
    std::printf("[31/31] Additive scenes keep running WASM systems...\n");
    LogCapture logs;
    const std::filesystem::path dir = test_dir("skolla_phase3_additive");
    std::filesystem::remove_all(dir);
    std::filesystem::create_directories(dir / "systems");

    const auto write_system = [&dir](const char* file, const std::vector<uint8_t>& wasm) {
#if defined(SKOLLA_TEST_WAMRC)
        if (g_aot) {
            write_file(dir / "systems" / file, compile_aot(wasm));
            return;
        }
#endif
        write_file(dir / "systems" / file, wasm);
    };
    write_system("counter.wasm", build_counter_wasm("counter"));
    write_system("copier.wasm", build_copier_wasm("copier"));
    write_system("impostor.wasm", build_copier_wasm("counter"));

    const auto scene = [&dir](const char* file, const std::string& systems) {
        std::ofstream(dir / file) << "asset 1 a.glb\n" << systems
                                  << "entity e asset 1 script 0\n";
        return (dir / file).string();
    };
    scene("skolla_scene.txt", "wasm_system systems/counter.wasm\n");
    const std::string more = scene("more.txt",
                                   "wasm_system systems/counter.wasm\n"
                                   "wasm_system systems/copier.wasm after counter\n");
    const std::string clash = scene("clash.txt", "wasm_system systems/impostor.wasm\n");
    const std::string unschedulable =
        scene("bad.txt", "wasm_system systems/copier.wasm name other after nobody\n");

    const std::string root = dir.string();
    skolla::SkollaEngine engine(make_config(&logs, root.c_str()));
    for (int i = 0; i < 3; ++i) {
        CHECK(engine.step(0.016f) == SKOLLA_OK);
    }

    const auto check_counts = [&engine](size_t entities, uint32_t count) {
        size_t seen = 0;
        bool ok = true;
        for (const auto [e, data] : engine.registry().view<const skolla::ScriptData>().each()) {
            ++seen;
            ok = ok && data.u0 == count && data.u1 == count;
        }
        return ok && seen == entities;
    };

    CHECK(skolla::scene::load_scene_file(engine, more) == 1u);
    CHECK(engine.wasm_stats().systems_loaded == 2u);
    CHECK(engine.step(0.016f) == SKOLLA_OK);
    // The counter kept its guest state, and the copier ran after it.
    CHECK(check_counts(2u, 4u));

    CHECK(skolla::scene::load_scene_file(engine, clash) == 0u);
    CHECK(skolla::scene::load_scene_file(engine, unschedulable) == 0u);
    CHECK(engine.wasm_stats().systems_loaded == 2u);
    CHECK(engine.step(0.016f) == SKOLLA_OK);
    CHECK(check_counts(2u, 5u));

    std::filesystem::remove_all(dir);
}

int main(int argc, char** argv) {
    g_aot = argc > 1 && std::strcmp(argv[1], "--aot") == 0;
#if !defined(SKOLLA_TEST_WAMRC)
    if (g_aot) {
        std::fprintf(stderr, "built without wamrc: AOT mode unavailable\n");
        return 1;
    }
#endif
    std::printf("=== Skolla-Game Engine Phase 3 (WAMR WASM Runtime) Test Suite ===\n");

    test_wasm_abi_and_validation_guards();
    test_bulk_gather_scatter_and_single_call_invariant();
    test_readonly_vs_readwrite_mask_enforcement();
    test_script_kind_filtering_and_world_transform_readonly();
    test_input_and_pose_bulk_delivery();
    test_bulk_command_readback();
    test_fixed_timestep_wasm_and_jolt_interpolation();
    test_dependency_graph_runtime_and_baked_fallback();
    test_trap_containment_and_nan_sanitization();
    test_guest_internal_memory_grow_safety();
    test_static_arena_zero_bind_path();
    test_zero_steady_state_allocations();
    test_scene_loader_wasm_and_transactional_rollback();
    test_async_sim_worker_with_wasm_concurrency();
    test_lifecycle_hooks_guest_alloc_and_physics_velocity_sync();
    test_fixed_step_input_delivered_exactly_once();
    test_untouched_write_slices_do_not_perturb_physics();
    test_angular_velocity_write_reaches_physics();
    test_failed_arena_growth_keeps_a_live_arena();
    test_modern_toolchain_call_indirect_encoding();
    test_compiled_mode_unusable_aot_falls_back_to_bytecode();
    test_fault_log_rate_limit_and_name_validation();
    test_runaway_guest_is_terminated_and_disabled();
    test_trap_is_not_sticky();
    test_memory_and_stack_bounds();
    test_aot_requires_safety_marker();
    test_clang_built_c_guest();
    test_runtime_load_while_another_engine_runs();
    test_runtime_load_beside_a_sim_worker();
    test_runtime_load_of_broken_or_hanging_projects();
    test_additive_scene_keeps_running_systems();

    if (g_failures == 0) {
        std::printf("=== ALL 31 PHASE 3 TESTS PASSED ===\n");
        return 0;
    }
    std::fprintf(stderr, "=== PHASE 3 FAILED (%d checks) ===\n", g_failures);
    return 1;
}
