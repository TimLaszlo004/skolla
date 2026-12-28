/**
 * @file wasm_runtime.cpp
 * @brief Embedded WAMR WebAssembly host implementation (pImpl) with bulk
 *        linear-memory gather/scatter ECS sync and deferred command read-back.
 */

#include "wasm/wasm_runtime.h"

#include <algorithm>
#include <cmath>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <mutex>
#include <utility>

#include "core/engine.h"
#include "core/log.h"
#include "core/math.h"
#include "ecs/components.h"
#include "wasm/wasm_abi.h"

#ifndef META_ENABLE_WASM
#define META_ENABLE_WASM 1
#endif

#if META_ENABLE_WASM
#include <wasm_export.h>
#endif

namespace meta::wasm {

namespace {

static_assert(sizeof(math::TRS) == sizeof(MetaWasmTransform),
              "math::TRS and MetaWasmTransform must share identical binary size");
static_assert(sizeof(Renderable) == sizeof(MetaWasmRenderable),
              "Renderable and MetaWasmRenderable must share identical binary size");
static_assert(sizeof(ScriptData) == sizeof(MetaWasmScriptData),
              "ScriptData and MetaWasmScriptData must share identical binary size");

#if META_ENABLE_WASM

constexpr uint32_t kDefaultMaxCommands = 256u;
constexpr uint32_t kDefaultStringArenaBytes = 4096u;
constexpr uint32_t kMaxCommandsCap = 65536u;
constexpr uint32_t kWasmPageSize = 65536u;
constexpr uint32_t kArenaAlignment = 16u;

[[nodiscard]] uint32_t align_up_u32(uint32_t value, uint32_t align) noexcept {
    return (value + (align - 1u)) & ~(align - 1u);
}

[[nodiscard]] bool checked_add_u32(uint32_t a, uint32_t b, uint32_t& out) noexcept {
    if (a > UINT32_MAX - b) {
        return false;
    }
    out = a + b;
    return true;
}

[[nodiscard]] bool checked_mul_u32(uint32_t a, uint32_t b, uint32_t& out) noexcept {
    const uint64_t p = static_cast<uint64_t>(a) * static_cast<uint64_t>(b);
    if (p > static_cast<uint64_t>(UINT32_MAX)) {
        return false;
    }
    out = static_cast<uint32_t>(p);
    return true;
}

[[nodiscard]] uint32_t float_to_u32_bits(float v) noexcept {
    uint32_t bits = 0u;
    std::memcpy(&bits, &v, sizeof(bits));
    return bits;
}

[[nodiscard]] bool read_binary_file(const std::string& path, std::vector<uint8_t>& out) {
    const std::u8string u8_path(reinterpret_cast<const char8_t*>(path.data()), path.size());
    std::ifstream file(std::filesystem::path{u8_path}, std::ios::binary | std::ios::ate);
    if (!file.is_open()) {
        return false;
    }
    const std::streampos end_pos = file.tellg();
    if (end_pos <= 0) {
        return false;
    }
    const size_t size = static_cast<size_t>(end_pos);
    file.seekg(0, std::ios::beg);
    out.resize(size);
    if (!file.read(reinterpret_cast<char*>(out.data()), static_cast<std::streamsize>(size))) {
        out.clear();
        return false;
    }
    return true;
}

// Process-global ref-counted WAMR runtime lifecycle (safe across multiple
// MetaEngine instances, matching PhysicsWorld's Jolt lifecycle).
std::mutex g_wamr_mutex;
uint32_t   g_wamr_refs = 0u;

bool acquire_wamr_global() {
    std::lock_guard<std::mutex> lock(g_wamr_mutex);
    if (g_wamr_refs == 0u) {
        RuntimeInitArgs init_args{};
        init_args.mem_alloc_type = Alloc_With_System_Allocator;
        if (!wasm_runtime_full_init(&init_args)) {
            META_LOG_ERROR("wasm: wasm_runtime_full_init failed");
            return false;
        }
    }
    ++g_wamr_refs;
    return true;
}

void release_wamr_global() noexcept {
    std::lock_guard<std::mutex> lock(g_wamr_mutex);
    if (g_wamr_refs == 0u) {
        return;
    }
    --g_wamr_refs;
    if (g_wamr_refs == 0u) {
        wasm_runtime_destroy();
    }
}

/** @brief Ensures WAMR thread-local state exists on worker threads (zero-cost on POSIX). */
struct ScopedWamrThreadEnv {
    bool owned = false;
    ScopedWamrThreadEnv() {
        if (!wasm_runtime_thread_env_inited()) {
            owned = wasm_runtime_init_thread_env();
        }
    }
    ~ScopedWamrThreadEnv() {
        if (owned) {
            wasm_runtime_destroy_thread_env();
        }
    }
    ScopedWamrThreadEnv(const ScopedWamrThreadEnv&) = delete;
    ScopedWamrThreadEnv& operator=(const ScopedWamrThreadEnv&) = delete;
};

bool check_func_signature(wasm_module_inst_t inst, wasm_function_inst_t fn,
                          const std::vector<wasm_valkind_t>& expected_params,
                          const std::vector<wasm_valkind_t>& expected_results) {
    if (fn == nullptr) {
        return false;
    }
    const uint32_t pc = wasm_func_get_param_count(fn, inst);
    const uint32_t rc = wasm_func_get_result_count(fn, inst);
    if (pc != static_cast<uint32_t>(expected_params.size()) ||
        rc != static_cast<uint32_t>(expected_results.size())) {
        return false;
    }
    if (pc > 0u) {
        std::vector<wasm_valkind_t> params(pc);
        wasm_func_get_param_types(fn, inst, params.data());
        for (uint32_t i = 0u; i < pc; ++i) {
            if (params[i] != expected_params[i]) {
                return false;
            }
        }
    }
    if (rc > 0u) {
        std::vector<wasm_valkind_t> results(rc);
        wasm_func_get_result_types(fn, inst, results.data());
        for (uint32_t i = 0u; i < rc; ++i) {
            if (results[i] != expected_results[i]) {
                return false;
            }
        }
    }
    return true;
}

struct ArenaLayout {
    uint32_t total_data_bytes = 0u;
    uint32_t entity_ids_off = 0u;
    uint32_t local_transforms_off = 0u;
    uint32_t world_transforms_off = 0u;
    uint32_t renderables_off = 0u;
    uint32_t physics_bodies_off = 0u;
    uint32_t script_data_off = 0u;
    uint32_t input_events_off = 0u;
    uint32_t pose_events_off = 0u;
    uint32_t commands_off = 0u;
    uint32_t string_arena_off = 0u;
    uint32_t command_capacity = 0u;
    uint32_t string_arena_capacity = 0u;
};

bool compute_arena_layout(uint32_t entity_count, uint32_t gather_mask, uint32_t flags,
                          uint32_t max_commands_req, uint32_t input_count, uint32_t pose_count,
                          ArenaLayout& out) {
    out = ArenaLayout{};
    uint32_t cursor = 0u;

    auto alloc_slice = [&](uint32_t count, uint32_t elem_size, uint32_t& out_off) -> bool {
        if (count == 0u) {
            out_off = 0u;
            return true;
        }
        const uint32_t aligned = align_up_u32(cursor, kArenaAlignment);
        if (aligned < cursor) {
            return false;
        }
        uint32_t bytes = 0u;
        if (!checked_mul_u32(count, elem_size, bytes)) {
            return false;
        }
        uint32_t next = 0u;
        if (!checked_add_u32(aligned, bytes, next)) {
            return false;
        }
        out_off = aligned;
        cursor = next;
        return true;
    };

    if (entity_count > 0u) {
        if (!alloc_slice(entity_count, sizeof(uint32_t), out.entity_ids_off)) {
            return false;
        }
        if ((gather_mask & META_WASM_COMP_LOCAL_TRANSFORM) != 0u &&
            !alloc_slice(entity_count, sizeof(MetaWasmTransform), out.local_transforms_off)) {
            return false;
        }
        if ((gather_mask & META_WASM_COMP_WORLD_TRANSFORM) != 0u &&
            !alloc_slice(entity_count, sizeof(MetaWasmTransform), out.world_transforms_off)) {
            return false;
        }
        if ((gather_mask & META_WASM_COMP_RENDERABLE) != 0u &&
            !alloc_slice(entity_count, sizeof(MetaWasmRenderable), out.renderables_off)) {
            return false;
        }
        if ((gather_mask & META_WASM_COMP_PHYSICS_BODY) != 0u &&
            !alloc_slice(entity_count, sizeof(MetaWasmPhysicsBody), out.physics_bodies_off)) {
            return false;
        }
        if ((gather_mask & META_WASM_COMP_SCRIPT_DATA) != 0u &&
            !alloc_slice(entity_count, sizeof(MetaWasmScriptData), out.script_data_off)) {
            return false;
        }
    }

    if ((flags & META_WASM_FLAG_READ_INPUT) != 0u && input_count > 0u) {
        if (!alloc_slice(input_count, sizeof(MetaInputEvent), out.input_events_off)) {
            return false;
        }
    }
    if ((flags & META_WASM_FLAG_READ_POSES) != 0u && pose_count > 0u) {
        if (!alloc_slice(pose_count, sizeof(MetaPoseEvent), out.pose_events_off)) {
            return false;
        }
    }
    if ((flags & META_WASM_FLAG_EMIT_COMMANDS) != 0u) {
        const uint32_t cmd_cap =
            (max_commands_req == 0u) ? kDefaultMaxCommands : std::min(max_commands_req, kMaxCommandsCap);
        out.command_capacity = cmd_cap;
        out.string_arena_capacity = kDefaultStringArenaBytes;
        if (!alloc_slice(cmd_cap, sizeof(MetaWasmCommand), out.commands_off) ||
            !alloc_slice(out.string_arena_capacity, 1u, out.string_arena_off)) {
            return false;
        }
    }

    const uint32_t total = align_up_u32(cursor, kArenaAlignment);
    if (total < cursor) {
        return false;
    }
    out.total_data_bytes = total;
    return true;
}

#endif // META_ENABLE_WASM

} // namespace

// ---------------------------------------------------------------------------
// pImpl implementation
// ---------------------------------------------------------------------------

struct WasmRuntime::Impl {
#if META_ENABLE_WASM
    struct LoadedSystem {
        SystemNodeMetadata   meta;
        MetaWasmSystemDesc   desc{};
        std::vector<uint8_t> binary; // MUST outlive wasm_module_t!

        wasm_module_t        module = nullptr;
        wasm_module_inst_t   inst = nullptr;
        wasm_exec_env_t      exec_env = nullptr;
        wasm_memory_inst_t   memory = nullptr;

        wasm_function_inst_t update_fn = nullptr;
        wasm_function_inst_t bind_fn = nullptr;
        wasm_function_inst_t init_fn = nullptr;
        wasm_function_inst_t shutdown_fn = nullptr;
        wasm_function_inst_t alloc_fn = nullptr;
        wasm_function_inst_t free_fn = nullptr;

        // Transfer arena tracking (reused across frames -> zero steady-state allocations).
        bool     using_dynamic_arena = false;
        bool     guest_alloc_owned = false;
        uint32_t dynamic_raw_ptr = 0u;   // raw pointer returned by wasm_alloc (for wasm_free)
        uint32_t dynamic_ctx_off = 0u;   // 16-byte aligned MetaWasmFrameContext offset
        uint32_t dynamic_data_off = 0u;  // 16-byte aligned slice data base offset
        uint32_t dynamic_data_cap = 0u;  // byte capacity starting at dynamic_data_off
        bool     initialized = false;

        ~LoadedSystem() { destroy_wamr_handles(); }

        LoadedSystem() = default;
        LoadedSystem(const LoadedSystem&) = delete;
        LoadedSystem& operator=(const LoadedSystem&) = delete;

        void destroy_wamr_handles() noexcept {
            if (initialized && shutdown_fn != nullptr && exec_env != nullptr) {
                (void)wasm_runtime_call_wasm(exec_env, shutdown_fn, 0u, nullptr);
                if (inst != nullptr) {
                    wasm_runtime_clear_exception(inst);
                }
                initialized = false;
            }
            if (guest_alloc_owned && dynamic_raw_ptr != 0u && free_fn != nullptr &&
                exec_env != nullptr) {
                uint32_t argv[1] = {dynamic_raw_ptr};
                (void)wasm_runtime_call_wasm(exec_env, free_fn, 1u, argv);
                if (inst != nullptr) {
                    wasm_runtime_clear_exception(inst);
                }
                dynamic_raw_ptr = 0u;
                guest_alloc_owned = false;
            }
            if (exec_env != nullptr) {
                wasm_runtime_destroy_exec_env(exec_env);
                exec_env = nullptr;
            }
            if (inst != nullptr) {
                wasm_runtime_deinstantiate(inst);
                inst = nullptr;
            }
            if (module != nullptr) {
                wasm_runtime_unload(module);
                module = nullptr;
            }
            memory = nullptr;
        }
    };

    bool                                        wamr_ready = false;
    bool                                        compiled_mode = false;
    std::vector<std::unique_ptr<LoadedSystem>>  systems;
    std::vector<uint32_t>                       var_indices;
    std::vector<uint32_t>                       fixed_indices;
    ExecutionSchedule                           var_schedule;
    ExecutionSchedule                           fixed_schedule;
    bool                                        schedule_dirty = true;
    bool                                        schedule_valid = true;
    std::string                                 baked_graph_path;

    // Reusable per-frame staging buffers (zero steady-state heap allocations).
    std::vector<entt::entity>    entity_scratch;
    std::vector<MetaWasmCommand> command_scratch;
    std::string                  asset_uri_scratch;

    WasmRuntimeStats stats{};

    explicit Impl(bool is_compiled) : compiled_mode(is_compiled) {
        wamr_ready = acquire_wamr_global();
    }

    ~Impl() {
        clear();
        if (wamr_ready) {
            release_wamr_global();
            wamr_ready = false;
        }
    }

    void clear() {
        ScopedWamrThreadEnv thread_env;
        for (auto& s : systems) {
            if (s) {
                s->destroy_wamr_handles();
            }
        }
        systems.clear();
        var_indices.clear();
        fixed_indices.clear();
        var_schedule = ExecutionSchedule{};
        fixed_schedule = ExecutionSchedule{};
        schedule_dirty = false;
        schedule_valid = true;
        stats.systems_loaded = 0u;
        stats.variable_systems = 0u;
        stats.fixed_systems = 0u;
        stats.variable_schedule_baked = false;
        stats.fixed_schedule_baked = false;
    }

    bool load_system_bytes(const uint8_t* data, size_t size, const WasmSystemConfig& cfg) {
        if (!wamr_ready) {
            META_LOG_ERROR("wasm: runtime failed to initialize");
            return false;
        }
        if (data == nullptr || size == 0u || size > static_cast<size_t>(UINT32_MAX)) {
            META_LOG_ERROR("wasm: empty or oversized module buffer");
            return false;
        }

        ScopedWamrThreadEnv thread_env;

        const package_type_t pkg =
            wasm_runtime_get_file_package_type(data, static_cast<uint32_t>(size));
        if (pkg == Package_Type_Unknown) {
            META_LOG_ERROR("wasm: unrecognized binary format (expected .wasm or .aot)");
            return false;
        }
        if (compiled_mode && pkg == Wasm_Module_Bytecode) {
            META_LOG_INFO("wasm: compiled mode loading .wasm bytecode via interpreter fallback");
        }

        auto sys = std::make_unique<LoadedSystem>();
        sys->binary.assign(data, data + size);

        char err_buf[256] = {};
        sys->module = wasm_runtime_load(sys->binary.data(),
                                        static_cast<uint32_t>(sys->binary.size()), err_buf,
                                        sizeof(err_buf));
        if (sys->module == nullptr) {
            META_LOG_ERROR("wasm: failed to load module: %s", err_buf);
            return false;
        }

        const uint32_t stack_sz = std::max(cfg.stack_size, 8192u);
        sys->inst = wasm_runtime_instantiate(sys->module, stack_sz, cfg.heap_size, err_buf,
                                             sizeof(err_buf));
        if (sys->inst == nullptr) {
            META_LOG_ERROR("wasm: failed to instantiate module: %s", err_buf);
            return false;
        }

        sys->exec_env = wasm_runtime_create_exec_env(sys->inst, stack_sz);
        if (sys->exec_env == nullptr) {
            META_LOG_ERROR("wasm: failed to create execution environment");
            return false;
        }
#if defined(__SANITIZE_ADDRESS__) || (defined(__has_feature) && __has_feature(address_sanitizer))
        // Under ASan fake-stack (detect_stack_use_after_return), local variables
        // live in heap-allocated fake frames below the pthread stack base, which
        // trips WAMR's `&local < native_stack_boundary` check falsely.
        wasm_runtime_set_native_stack_boundary(sys->exec_env, reinterpret_cast<uint8_t*>(1));
#endif

        sys->memory = wasm_runtime_get_default_memory(sys->inst);
        if (sys->memory == nullptr) {
            META_LOG_ERROR("wasm: module does not export default linear memory");
            return false;
        }

        // Lookup and strictly validate required exports.
        wasm_function_inst_t desc_fn =
            wasm_runtime_lookup_function(sys->inst, "wasm_system_descriptor");
        if (!check_func_signature(sys->inst, desc_fn, {}, {WASM_I32})) {
            META_LOG_ERROR("wasm: missing or malformed export 'wasm_system_descriptor() -> i32'");
            return false;
        }

        sys->update_fn = wasm_runtime_lookup_function(sys->inst, "wasm_system_update");
        if (!check_func_signature(sys->inst, sys->update_fn, {WASM_F32, WASM_I32}, {})) {
            META_LOG_ERROR(
                "wasm: missing or malformed export 'wasm_system_update(f32, i32) -> void'");
            return false;
        }

        // Optional exports: validate signatures if present.
        sys->bind_fn = wasm_runtime_lookup_function(sys->inst, "wasm_system_bind");
        if (sys->bind_fn != nullptr &&
            !check_func_signature(sys->inst, sys->bind_fn, {WASM_I32}, {})) {
            META_LOG_ERROR("wasm: malformed export 'wasm_system_bind(i32) -> void'");
            return false;
        }
        sys->init_fn = wasm_runtime_lookup_function(sys->inst, "wasm_system_init");
        if (sys->init_fn != nullptr && !check_func_signature(sys->inst, sys->init_fn, {}, {})) {
            META_LOG_ERROR("wasm: malformed export 'wasm_system_init() -> void'");
            return false;
        }
        sys->shutdown_fn = wasm_runtime_lookup_function(sys->inst, "wasm_system_shutdown");
        if (sys->shutdown_fn != nullptr &&
            !check_func_signature(sys->inst, sys->shutdown_fn, {}, {})) {
            META_LOG_ERROR("wasm: malformed export 'wasm_system_shutdown() -> void'");
            return false;
        }
        sys->alloc_fn = wasm_runtime_lookup_function(sys->inst, "wasm_alloc");
        if (sys->alloc_fn != nullptr &&
            !check_func_signature(sys->inst, sys->alloc_fn, {WASM_I32}, {WASM_I32})) {
            META_LOG_ERROR("wasm: malformed export 'wasm_alloc(i32) -> i32'");
            return false;
        }
        sys->free_fn = wasm_runtime_lookup_function(sys->inst, "wasm_free");
        if (sys->free_fn != nullptr &&
            !check_func_signature(sys->inst, sys->free_fn, {WASM_I32}, {})) {
            META_LOG_ERROR("wasm: malformed export 'wasm_free(i32) -> void'");
            return false;
        }

        // Query self-describing MetaWasmSystemDesc from guest linear memory.
        uint32_t desc_argv[1] = {0u};
        if (!wasm_runtime_call_wasm(sys->exec_env, desc_fn, 0u, desc_argv)) {
            const char* exc = wasm_runtime_get_exception(sys->inst);
            META_LOG_ERROR("wasm: wasm_system_descriptor() trapped: %s",
                           exc != nullptr ? exc : "unknown");
            wasm_runtime_clear_exception(sys->inst);
            return false;
        }
        const uint32_t desc_off = desc_argv[0];
        if (!wasm_runtime_validate_app_addr(sys->inst, desc_off, sizeof(MetaWasmSystemDesc))) {
            META_LOG_ERROR("wasm: descriptor offset %u out of linear-memory bounds", desc_off);
            return false;
        }
        const void* desc_native = wasm_runtime_addr_app_to_native(sys->inst, desc_off);
        std::memcpy(&sys->desc, desc_native, sizeof(MetaWasmSystemDesc));

        // Strict descriptor ABI validation.
        if (sys->desc.abi_version != META_WASM_ABI_VERSION) {
            META_LOG_ERROR("wasm: descriptor ABI version mismatch (guest=%u, host=%u)",
                           sys->desc.abi_version, META_WASM_ABI_VERSION);
            return false;
        }
        if (sys->desc.struct_size != sizeof(MetaWasmSystemDesc)) {
            META_LOG_ERROR("wasm: descriptor struct_size mismatch (guest=%u, host=%zu)",
                           sys->desc.struct_size, sizeof(MetaWasmSystemDesc));
            return false;
        }
        if ((sys->desc.read_mask & ~META_WASM_COMP_ALL_READABLE) != 0u) {
            META_LOG_ERROR("wasm: descriptor has unknown read_mask bits 0x%x", sys->desc.read_mask);
            return false;
        }
        if ((sys->desc.write_mask & ~META_WASM_COMP_ALL_WRITABLE) != 0u) {
            META_LOG_ERROR(
                "wasm: descriptor has invalid or read-only write_mask bits 0x%x "
                "(WorldTransform is strictly read-only)",
                sys->desc.write_mask);
            return false;
        }
        if ((sys->desc.flags & ~META_WASM_FLAG_ALL_VALID) != 0u) {
            META_LOG_ERROR("wasm: descriptor has unknown flags 0x%x", sys->desc.flags);
            return false;
        }
        if (sys->desc.script_kind != 0u &&
            ((sys->desc.read_mask | sys->desc.write_mask) & META_WASM_COMP_SCRIPT_DATA) == 0u) {
            META_LOG_ERROR(
                "wasm: descriptor specifies script_kind=%u without SCRIPT_DATA in read/write mask",
                sys->desc.script_kind);
            return false;
        }

        // Validate static vs dynamic context binding contract.
        if (sys->desc.context_offset != 0u) {
            if ((sys->desc.context_offset % 8u) != 0u ||
                !wasm_runtime_validate_app_addr(sys->inst, sys->desc.context_offset,
                                                sizeof(MetaWasmFrameContext))) {
                META_LOG_ERROR("wasm: static context_offset %u is unaligned or out of bounds",
                               sys->desc.context_offset);
                return false;
            }
            if (sys->desc.arena_offset == 0u || sys->desc.arena_size == 0u) {
                META_LOG_ERROR(
                    "wasm: static context_offset requires non-zero arena_offset and arena_size");
                return false;
            }
            if ((sys->desc.arena_offset % kArenaAlignment) != 0u ||
                !wasm_runtime_validate_app_addr(sys->inst, sys->desc.arena_offset,
                                                sys->desc.arena_size)) {
                META_LOG_ERROR("wasm: static arena [%u, +%u) is unaligned or out of bounds",
                               sys->desc.arena_offset, sys->desc.arena_size);
                return false;
            }
            const uint64_t ctx_start = sys->desc.context_offset;
            const uint64_t ctx_end = ctx_start + sizeof(MetaWasmFrameContext);
            const uint64_t arena_start = sys->desc.arena_offset;
            const uint64_t arena_end = arena_start + sys->desc.arena_size;
            if (ctx_start < arena_end && arena_start < ctx_end) {
                META_LOG_ERROR("wasm: static context_offset overlaps static arena");
                return false;
            }
        } else if (sys->bind_fn == nullptr) {
            META_LOG_ERROR(
                "wasm: module must export 'wasm_system_bind(i32)' when context_offset == 0");
            return false;
        }

        // Extract validated system name.
        std::string name;
        if (!cfg.name_override.empty()) {
            name = cfg.name_override;
        } else {
            size_t len = 0u;
            while (len < sizeof(sys->desc.name) && sys->desc.name[len] != '\0') {
                ++len;
            }
            name.assign(sys->desc.name, len);
        }
        if (name.empty()) {
            META_LOG_ERROR("wasm: system descriptor has empty name");
            return false;
        }
        for (const auto& existing : systems) {
            if (existing->meta.name == name) {
                META_LOG_ERROR("wasm: duplicate system name '%s'", name.c_str());
                return false;
            }
        }

        sys->meta.name = std::move(name);
        sys->meta.read_mask = sys->desc.read_mask;
        sys->meta.write_mask = sys->desc.write_mask;
        sys->meta.flags = sys->desc.flags;
        sys->meta.script_kind = sys->desc.script_kind;
        sys->meta.priority = cfg.override_priority ? cfg.priority : sys->desc.priority;
        sys->meta.run_after = cfg.run_after;
        sys->meta.run_before = cfg.run_before;

        // Invoke optional one-time guest init hook.
        if (sys->init_fn != nullptr) {
            if (!wasm_runtime_call_wasm(sys->exec_env, sys->init_fn, 0u, nullptr)) {
                const char* exc = wasm_runtime_get_exception(sys->inst);
                META_LOG_ERROR("wasm: '%s' wasm_system_init() trapped: %s",
                               sys->meta.name.c_str(), exc != nullptr ? exc : "unknown");
                wasm_runtime_clear_exception(sys->inst);
                return false;
            }
        }
        sys->initialized = true;

        META_LOG_INFO("wasm: loaded %s system '%s' (%s, read=0x%x, write=0x%x, flags=0x%x)",
                      pkg == Wasm_Module_AoT ? "AOT" : "bytecode", sys->meta.name.c_str(),
                      (sys->meta.flags & META_WASM_FLAG_FIXED_STEP) != 0u ? "fixed" : "variable",
                      sys->meta.read_mask, sys->meta.write_mask, sys->meta.flags);

        systems.push_back(std::move(sys));
        schedule_dirty = true;
        refresh_counts();
        return true;
    }

    bool load_system_file(const std::string& path, const WasmSystemConfig& cfg) {
        std::string resolved = path;
        if (compiled_mode && resolved.size() >= 5u &&
            resolved.compare(resolved.size() - 5u, 5u, ".wasm") == 0) {
            const std::string aot_candidate = resolved.substr(0u, resolved.size() - 5u) + ".aot";
            const std::u8string u8_aot(reinterpret_cast<const char8_t*>(aot_candidate.data()),
                                       aot_candidate.size());
            std::error_code ec;
            if (std::filesystem::exists(std::filesystem::path{u8_aot}, ec)) {
                resolved = aot_candidate;
            }
        }

        std::vector<uint8_t> bytes;
        if (!read_binary_file(resolved, bytes)) {
            META_LOG_ERROR("wasm: failed to read system module file: %s", resolved.c_str());
            return false;
        }
        return load_system_bytes(bytes.data(), bytes.size(), cfg);
    }

    bool unload_system(std::string_view name) {
        ScopedWamrThreadEnv thread_env;
        for (auto it = systems.begin(); it != systems.end(); ++it) {
            if ((*it)->meta.name == name) {
                (*it)->destroy_wamr_handles();
                systems.erase(it);
                schedule_dirty = true;
                refresh_counts();
                return true;
            }
        }
        return false;
    }

    void refresh_counts() noexcept {
        uint32_t var_n = 0u;
        uint32_t fix_n = 0u;
        for (const auto& s : systems) {
            if ((s->meta.flags & META_WASM_FLAG_FIXED_STEP) != 0u) {
                ++fix_n;
            } else {
                ++var_n;
            }
        }
        stats.systems_loaded = static_cast<uint32_t>(systems.size());
        stats.variable_systems = var_n;
        stats.fixed_systems = fix_n;
    }

    bool rebuild_schedule(const std::string& graph_path) {
        baked_graph_path = graph_path;
        var_indices.clear();
        fixed_indices.clear();
        std::vector<SystemNodeMetadata> var_meta;
        std::vector<SystemNodeMetadata> fixed_meta;

        for (uint32_t i = 0u; i < static_cast<uint32_t>(systems.size()); ++i) {
            if ((systems[i]->meta.flags & META_WASM_FLAG_FIXED_STEP) != 0u) {
                fixed_indices.push_back(i);
                fixed_meta.push_back(systems[i]->meta);
            } else {
                var_indices.push_back(i);
                var_meta.push_back(systems[i]->meta);
            }
        }

        ExecutionSchedule new_var{};
        ExecutionSchedule new_fixed{};
        std::string err;

        // Baked schedule applies to variable systems when present (or fixed if
        // only fixed systems exist).
        const std::string var_baked = !var_meta.empty() ? graph_path : std::string{};
        const std::string fixed_baked =
            (var_meta.empty() && !fixed_meta.empty()) ? graph_path : std::string{};

        if (!load_or_build_schedule(var_baked, var_meta, new_var, &err)) {
            META_LOG_ERROR("wasm: failed to schedule variable systems: %s", err.c_str());
            var_schedule = ExecutionSchedule{};
            fixed_schedule = ExecutionSchedule{};
            schedule_dirty = false;
            schedule_valid = false;
            stats.variable_schedule_baked = false;
            stats.fixed_schedule_baked = false;
            return false;
        }

        if (!load_or_build_schedule(fixed_baked, fixed_meta, new_fixed, &err)) {
            META_LOG_ERROR("wasm: failed to schedule fixed-step systems: %s", err.c_str());
            var_schedule = ExecutionSchedule{};
            fixed_schedule = ExecutionSchedule{};
            schedule_dirty = false;
            schedule_valid = false;
            stats.variable_schedule_baked = false;
            stats.fixed_schedule_baked = false;
            return false;
        }

        var_schedule = std::move(new_var);
        fixed_schedule = std::move(new_fixed);
        schedule_dirty = false;
        schedule_valid = true;
        stats.variable_schedule_baked = (var_schedule.source == ScheduleSource::Baked);
        stats.fixed_schedule_baked = (fixed_schedule.source == ScheduleSource::Baked);
        return true;
    }

    bool ensure_arena(LoadedSystem& sys, uint32_t required_data_bytes, uint32_t& out_ctx_off,
                      uint32_t& out_data_off) {
        // 1) Fast path: static arena already fits.
        if (!sys.using_dynamic_arena && sys.desc.context_offset != 0u &&
            required_data_bytes <= sys.desc.arena_size) {
            out_ctx_off = sys.desc.context_offset;
            out_data_off = sys.desc.arena_offset;
            return true;
        }

        // 2) Fast path: existing host-managed dynamic arena already fits.
        if (sys.using_dynamic_arena && required_data_bytes <= sys.dynamic_data_cap) {
            out_ctx_off = sys.dynamic_ctx_off;
            out_data_off = sys.dynamic_data_off;
            return true;
        }

        // 3) Slow path (amortized growth): need wasm_system_bind to move arena.
        if (sys.bind_fn == nullptr) {
            META_LOG_ERROR(
                "wasm: system '%s' static arena (%u B) too small for %u B and no wasm_system_bind",
                sys.meta.name.c_str(), sys.desc.arena_size, required_data_bytes);
            return false;
        }

        uint32_t target_data_cap = std::max(required_data_bytes, kWasmPageSize - 128u);
        if (sys.dynamic_data_cap > 0u && sys.dynamic_data_cap < UINT32_MAX / 2u) {
            target_data_cap = std::max(target_data_cap, sys.dynamic_data_cap * 2u);
        }
        const uint32_t header_bytes =
            align_up_u32(static_cast<uint32_t>(sizeof(MetaWasmFrameContext)), kArenaAlignment);
        uint32_t total_needed = 0u;
        if (!checked_add_u32(header_bytes, target_data_cap, total_needed)) {
            return false;
        }

        uint32_t new_ctx_off = 0u;
        uint32_t new_data_off = 0u;
        uint32_t new_data_cap = 0u;

        if (sys.alloc_fn != nullptr) {
            // Allocate extra kArenaAlignment bytes so we can 16-byte align inside.
            uint32_t alloc_req = 0u;
            if (!checked_add_u32(total_needed, kArenaAlignment, alloc_req)) {
                return false;
            }
            if (sys.guest_alloc_owned && sys.dynamic_raw_ptr != 0u && sys.free_fn != nullptr) {
                uint32_t free_argv[1] = {sys.dynamic_raw_ptr};
                (void)wasm_runtime_call_wasm(sys.exec_env, sys.free_fn, 1u, free_argv);
                wasm_runtime_clear_exception(sys.inst);
                sys.dynamic_raw_ptr = 0u;
                sys.guest_alloc_owned = false;
            }
            uint32_t alloc_argv[1] = {alloc_req};
            if (!wasm_runtime_call_wasm(sys.exec_env, sys.alloc_fn, 1u, alloc_argv)) {
                const char* exc = wasm_runtime_get_exception(sys.inst);
                META_LOG_ERROR("wasm: '%s' wasm_alloc(%u) trapped: %s", sys.meta.name.c_str(),
                               alloc_req, exc != nullptr ? exc : "unknown");
                wasm_runtime_clear_exception(sys.inst);
                return false;
            }
            const uint32_t raw_ptr = alloc_argv[0];
            if (raw_ptr == 0u ||
                !wasm_runtime_validate_app_addr(sys.inst, raw_ptr, alloc_req)) {
                META_LOG_ERROR("wasm: '%s' wasm_alloc(%u) returned invalid ptr %u",
                               sys.meta.name.c_str(), alloc_req, raw_ptr);
                return false;
            }
            new_ctx_off = align_up_u32(raw_ptr, kArenaAlignment);
            new_data_off = new_ctx_off + header_bytes;
            new_data_cap = target_data_cap;
            sys.dynamic_raw_ptr = raw_ptr;
            sys.guest_alloc_owned = true;
        } else {
            // Grow linear memory by whole pages; page-aligned base is guaranteed
            // 16-byte aligned and never collides with module stack/globals/data.
            const uint64_t bytes_per_page = wasm_memory_get_bytes_per_page(sys.memory);
            const uint64_t old_pages = wasm_memory_get_cur_page_count(sys.memory);
            const uint64_t inc_pages = (static_cast<uint64_t>(total_needed) + bytes_per_page - 1u) /
                                       bytes_per_page;
            const uint64_t base64 = old_pages * bytes_per_page;
            const uint64_t cap64 = inc_pages * bytes_per_page;
            if (base64 + cap64 > static_cast<uint64_t>(UINT32_MAX)) {
                META_LOG_ERROR("wasm: '%s' linear memory would exceed 4 GiB",
                               sys.meta.name.c_str());
                return false;
            }
            if (!wasm_memory_enlarge(sys.memory, inc_pages)) {
                META_LOG_ERROR("wasm: '%s' failed to grow linear memory by %llu pages",
                               sys.meta.name.c_str(), static_cast<unsigned long long>(inc_pages));
                return false;
            }
            new_ctx_off = static_cast<uint32_t>(base64);
            new_data_off = new_ctx_off + header_bytes;
            new_data_cap = static_cast<uint32_t>(cap64) - header_bytes;
            sys.guest_alloc_owned = false;
            sys.dynamic_raw_ptr = 0u;
        }

        uint32_t bind_argv[1] = {new_ctx_off};
        if (!wasm_runtime_call_wasm(sys.exec_env, sys.bind_fn, 1u, bind_argv)) {
            const char* exc = wasm_runtime_get_exception(sys.inst);
            META_LOG_ERROR("wasm: '%s' wasm_system_bind(%u) trapped: %s", sys.meta.name.c_str(),
                           new_ctx_off, exc != nullptr ? exc : "unknown");
            wasm_runtime_clear_exception(sys.inst);
            return false;
        }

        sys.using_dynamic_arena = true;
        sys.dynamic_ctx_off = new_ctx_off;
        sys.dynamic_data_off = new_data_off;
        sys.dynamic_data_cap = new_data_cap;

        out_ctx_off = new_ctx_off;
        out_data_off = new_data_off;
        return true;
    }

    void collect_matching_entities(entt::registry& reg, uint32_t gather_mask,
                                   uint32_t script_kind) {
        entity_scratch.clear();
        if (gather_mask == 0u) {
            return;
        }

        const bool need_local = (gather_mask & META_WASM_COMP_LOCAL_TRANSFORM) != 0u;
        const bool need_world = (gather_mask & META_WASM_COMP_WORLD_TRANSFORM) != 0u;
        const bool need_rend = (gather_mask & META_WASM_COMP_RENDERABLE) != 0u;
        const bool need_phys = (gather_mask & META_WASM_COMP_PHYSICS_BODY) != 0u;
        const bool need_script = (gather_mask & META_WASM_COMP_SCRIPT_DATA) != 0u;

        // Pick the tightest EnTT storage as the driver so we iterate the smallest
        // possible dense array without allocating.
        auto matches_all = [&](entt::entity e) -> bool {
            if (need_local && !reg.all_of<LocalTransform>(e)) {
                return false;
            }
            if (need_world && !reg.all_of<WorldTransform>(e)) {
                return false;
            }
            if (need_rend && !reg.all_of<Renderable>(e)) {
                return false;
            }
            if (need_phys && !reg.all_of<RigidBody>(e)) {
                return false;
            }
            if (need_script) {
                const auto* sd = reg.try_get<const ScriptData>(e);
                if (sd == nullptr) {
                    return false;
                }
                if (script_kind != 0u && sd->kind != script_kind) {
                    return false;
                }
            }
            return true;
        };

        auto scan_view = [&](auto view) {
            for (const entt::entity e : view) {
                if (matches_all(e)) {
                    entity_scratch.push_back(e);
                }
            }
        };

        if (need_script) {
            scan_view(reg.view<const ScriptData>());
        } else if (need_phys) {
            scan_view(reg.view<const RigidBody>());
        } else if (need_rend) {
            scan_view(reg.view<const Renderable>());
        } else if (need_local) {
            scan_view(reg.view<const LocalTransform>());
        } else if (need_world) {
            scan_view(reg.view<const WorldTransform>());
        }
    }

    void execute_command(MetaEngine& engine, const MetaWasmCommand& cmd, const uint8_t* str_arena,
                         uint32_t str_arena_cap) {
        entt::registry& reg = engine.registry();

        switch (static_cast<MetaWasmCommandType>(cmd.type)) {
        case META_WASM_CMD_NONE:
            return;

        case META_WASM_CMD_SPAWN_ENTITY: {
            math::TRS trs{};
            trs.position = {cmd.f[0], cmd.f[1], cmd.f[2]};
            trs.rotation = {cmd.f[3], cmd.f[4], cmd.f[5], cmd.f[6]};
            trs.scale = {cmd.f[7], cmd.f[8], cmd.f[9]};
            if (!math::is_finite(trs)) {
                META_LOG_WARN("wasm cmd SPAWN_ENTITY: rejected non-finite TRS");
                return;
            }
            trs.rotation = math::quat_normalize(trs.rotation);
            const entt::entity e = engine.create_entity(trs, cmd.u0, cmd.u1);
            if (cmd.u2 != 0u || cmd.u3 != 0u) {
                ScriptData sd{};
                sd.kind = cmd.u2;
                sd.flags = cmd.u3;
                reg.emplace<ScriptData>(e, sd);
            }
            ++stats.commands_executed;
            return;
        }

        case META_WASM_CMD_DESTROY_ENTITY: {
            const auto e = static_cast<entt::entity>(cmd.entity_id);
            if (!reg.valid(e)) {
                META_LOG_WARN("wasm cmd DESTROY_ENTITY: invalid entity %u", cmd.entity_id);
                return;
            }
            engine.destroy_entity(e);
            ++stats.commands_executed;
            return;
        }

        case META_WASM_CMD_APPLY_IMPULSE: {
            const auto e = static_cast<entt::entity>(cmd.entity_id);
            const math::Vec3 imp{cmd.f[0], cmd.f[1], cmd.f[2]};
            if (!reg.valid(e) || !math::is_finite(imp)) {
                return;
            }
            engine.apply_impulse(e, imp);
            ++stats.commands_executed;
            return;
        }

        case META_WASM_CMD_APPLY_FORCE: {
            const auto e = static_cast<entt::entity>(cmd.entity_id);
            const math::Vec3 force{cmd.f[0], cmd.f[1], cmd.f[2]};
            if (!reg.valid(e) || !math::is_finite(force)) {
                return;
            }
            engine.apply_force(e, force);
            ++stats.commands_executed;
            return;
        }

        case META_WASM_CMD_SET_LINEAR_VELOCITY: {
            const auto e = static_cast<entt::entity>(cmd.entity_id);
            const math::Vec3 vel{cmd.f[0], cmd.f[1], cmd.f[2]};
            if (!reg.valid(e) || !math::is_finite(vel)) {
                return;
            }
            engine.set_linear_velocity(e, vel);
            ++stats.commands_executed;
            return;
        }

        case META_WASM_CMD_TELEPORT: {
            const auto e = static_cast<entt::entity>(cmd.entity_id);
            math::TRS trs{};
            trs.position = {cmd.f[0], cmd.f[1], cmd.f[2]};
            trs.rotation = {cmd.f[3], cmd.f[4], cmd.f[5], cmd.f[6]};
            trs.scale = {cmd.f[7], cmd.f[8], cmd.f[9]};
            if (!reg.valid(e) || !math::is_finite(trs)) {
                return;
            }
            engine.teleport_body(e, trs);
            ++stats.commands_executed;
            return;
        }

        case META_WASM_CMD_EMIT_HAPTIC: {
            if (cmd.u1 > static_cast<uint32_t>(META_HAPTIC_BOTH)) {
                META_LOG_WARN("wasm cmd EMIT_HAPTIC: invalid slot %u", cmd.u1);
                return;
            }
            engine.emit_haptic(cmd.u0, static_cast<MetaHapticSlot>(cmd.u1), cmd.f[0], cmd.u2);
            ++stats.commands_executed;
            return;
        }

        case META_WASM_CMD_SET_GRAVITY: {
            const math::Vec3 g{cmd.f[0], cmd.f[1], cmd.f[2]};
            if (!math::is_finite(g)) {
                return;
            }
            engine.set_gravity(g);
            ++stats.commands_executed;
            return;
        }

        case META_WASM_CMD_REGISTER_ASSET: {
            if (str_arena == nullptr || cmd.u2 == 0u || cmd.u1 > str_arena_cap ||
                cmd.u2 > str_arena_cap - cmd.u1) {
                META_LOG_WARN("wasm cmd REGISTER_ASSET: string slice [%u, +%u) out of bounds",
                              cmd.u1, cmd.u2);
                return;
            }
            const char* start = reinterpret_cast<const char*>(str_arena + cmd.u1);
            if (std::memchr(start, '\0', cmd.u2) != nullptr) {
                META_LOG_WARN("wasm cmd REGISTER_ASSET: embedded NUL byte rejected");
                return;
            }
            asset_uri_scratch.assign(start, cmd.u2);
            engine.register_asset(cmd.u0, asset_uri_scratch);
            ++stats.commands_executed;
            return;
        }

        case META_WASM_CMD_UNREGISTER_ASSET:
            engine.unregister_asset(cmd.u0);
            ++stats.commands_executed;
            return;

        case META_WASM_CMD_ATTACH_CHILD: {
            const auto parent = static_cast<entt::entity>(cmd.entity_id);
            const auto child = static_cast<entt::entity>(cmd.u0);
            if (engine.attach(parent, child)) {
                ++stats.commands_executed;
            }
            return;
        }

        case META_WASM_CMD_DETACH_CHILD: {
            const auto child = static_cast<entt::entity>(cmd.entity_id);
            if (reg.valid(child)) {
                engine.detach(child);
                ++stats.commands_executed;
            }
            return;
        }

        default:
            META_LOG_WARN("wasm cmd: unknown command type %u ignored", cmd.type);
            return;
        }
    }

    void execute_system(LoadedSystem& sys, const ScheduledSystemAccess& access, MetaEngine& engine,
                        float dt, uint64_t frame_index, const std::vector<MetaInputEvent>& inputs,
                        const std::vector<MetaPoseEvent>& poses) {
        entt::registry& reg = engine.registry();

        const uint32_t gather_mask = access.gather_mask;
        const uint32_t scatter_mask = access.scatter_mask;
        const uint32_t flags = sys.meta.flags;

        collect_matching_entities(reg, gather_mask, sys.meta.script_kind);
        const uint32_t entity_count = static_cast<uint32_t>(entity_scratch.size());

        // Pure component-transform system with 0 matching entities has nothing to run.
        const bool has_global_io =
            (flags & (META_WASM_FLAG_READ_INPUT | META_WASM_FLAG_READ_POSES |
                      META_WASM_FLAG_EMIT_COMMANDS)) != 0u;
        if (gather_mask != 0u && entity_count == 0u && !has_global_io) {
            return;
        }

        const uint32_t input_count =
            ((flags & META_WASM_FLAG_READ_INPUT) != 0u) ? static_cast<uint32_t>(inputs.size()) : 0u;
        const uint32_t pose_count =
            ((flags & META_WASM_FLAG_READ_POSES) != 0u) ? static_cast<uint32_t>(poses.size()) : 0u;

        ArenaLayout layout{};
        if (!compute_arena_layout(entity_count, gather_mask, flags, sys.desc.max_commands,
                                  input_count, pose_count, layout)) {
            META_LOG_ERROR("wasm: '%s' arena byte-size overflow", sys.meta.name.c_str());
            return;
        }

        uint32_t ctx_off = 0u;
        uint32_t data_base = 0u;
        if (!ensure_arena(sys, layout.total_data_bytes, ctx_off, data_base)) {
            return;
        }

        auto* base_ptr = static_cast<uint8_t*>(wasm_memory_get_base_address(sys.memory));
        const uint64_t mem_bytes =
            wasm_memory_get_cur_page_count(sys.memory) * wasm_memory_get_bytes_per_page(sys.memory);
        if (base_ptr == nullptr ||
            static_cast<uint64_t>(ctx_off) + sizeof(MetaWasmFrameContext) > mem_bytes ||
            static_cast<uint64_t>(data_base) + layout.total_data_bytes > mem_bytes) {
            META_LOG_ERROR("wasm: '%s' arena bounds check failed", sys.meta.name.c_str());
            return;
        }

        // Build per-frame MetaWasmFrameContext header in linear memory.
        MetaWasmFrameContext ctx{};
        ctx.entity_count = entity_count;
        ctx.entity_ids_ptr = (entity_count > 0u) ? (data_base + layout.entity_ids_off) : 0u;
        ctx.local_transforms_ptr =
            (entity_count > 0u && (gather_mask & META_WASM_COMP_LOCAL_TRANSFORM) != 0u)
                ? (data_base + layout.local_transforms_off)
                : 0u;
        ctx.world_transforms_ptr =
            (entity_count > 0u && (gather_mask & META_WASM_COMP_WORLD_TRANSFORM) != 0u)
                ? (data_base + layout.world_transforms_off)
                : 0u;
        ctx.renderables_ptr = (entity_count > 0u && (gather_mask & META_WASM_COMP_RENDERABLE) != 0u)
                                  ? (data_base + layout.renderables_off)
                                  : 0u;
        ctx.physics_bodies_ptr =
            (entity_count > 0u && (gather_mask & META_WASM_COMP_PHYSICS_BODY) != 0u)
                ? (data_base + layout.physics_bodies_off)
                : 0u;
        ctx.script_data_ptr =
            (entity_count > 0u && (gather_mask & META_WASM_COMP_SCRIPT_DATA) != 0u)
                ? (data_base + layout.script_data_off)
                : 0u;
        ctx.input_events_ptr = (input_count > 0u) ? (data_base + layout.input_events_off) : 0u;
        ctx.input_event_count = input_count;
        ctx.pose_events_ptr = (pose_count > 0u) ? (data_base + layout.pose_events_off) : 0u;
        ctx.pose_event_count = pose_count;
        ctx.commands_ptr =
            (layout.command_capacity > 0u) ? (data_base + layout.commands_off) : 0u;
        ctx.command_capacity = layout.command_capacity;
        ctx.command_count = 0u;
        ctx.string_arena_ptr =
            (layout.string_arena_capacity > 0u) ? (data_base + layout.string_arena_off) : 0u;
        ctx.string_arena_capacity = layout.string_arena_capacity;
        ctx.frame_index = frame_index;
        ctx.delta_time = dt;
        ctx.reserved0 = 0u;

        std::memcpy(base_ptr + ctx_off, &ctx, sizeof(ctx));

        // -----------------------------------------------------------------
        // 1) BULK GATHER: EnTT -> WASM linear memory (respecting gather_mask)
        // -----------------------------------------------------------------
        uint64_t gathered_bytes = 0u;
        if (entity_count > 0u) {
            auto* ids_dst = reinterpret_cast<uint32_t*>(base_ptr + ctx.entity_ids_ptr);
            for (uint32_t i = 0u; i < entity_count; ++i) {
                ids_dst[i] = static_cast<uint32_t>(entt::to_integral(entity_scratch[i]));
            }
            gathered_bytes += static_cast<uint64_t>(entity_count) * sizeof(uint32_t);

            if (ctx.local_transforms_ptr != 0u) {
                auto* dst =
                    reinterpret_cast<MetaWasmTransform*>(base_ptr + ctx.local_transforms_ptr);
                for (uint32_t i = 0u; i < entity_count; ++i) {
                    const auto& lt = reg.get<const LocalTransform>(entity_scratch[i]);
                    std::memcpy(&dst[i], &lt.trs, sizeof(MetaWasmTransform));
                }
                gathered_bytes += static_cast<uint64_t>(entity_count) * sizeof(MetaWasmTransform);
            }
            if (ctx.world_transforms_ptr != 0u) {
                auto* dst =
                    reinterpret_cast<MetaWasmTransform*>(base_ptr + ctx.world_transforms_ptr);
                for (uint32_t i = 0u; i < entity_count; ++i) {
                    const auto& wt = reg.get<const WorldTransform>(entity_scratch[i]);
                    std::memcpy(&dst[i], &wt.trs, sizeof(MetaWasmTransform));
                }
                gathered_bytes += static_cast<uint64_t>(entity_count) * sizeof(MetaWasmTransform);
            }
            if (ctx.renderables_ptr != 0u) {
                auto* dst = reinterpret_cast<MetaWasmRenderable*>(base_ptr + ctx.renderables_ptr);
                for (uint32_t i = 0u; i < entity_count; ++i) {
                    const auto& r = reg.get<const Renderable>(entity_scratch[i]);
                    std::memcpy(&dst[i], &r, sizeof(MetaWasmRenderable));
                }
                gathered_bytes += static_cast<uint64_t>(entity_count) * sizeof(MetaWasmRenderable);
            }
            if (ctx.physics_bodies_ptr != 0u) {
                auto* dst =
                    reinterpret_cast<MetaWasmPhysicsBody*>(base_ptr + ctx.physics_bodies_ptr);
                for (uint32_t i = 0u; i < entity_count; ++i) {
                    const auto& rb = reg.get<const RigidBody>(entity_scratch[i]);
                    dst[i].vx = rb.linear_velocity.x;
                    dst[i].vy = rb.linear_velocity.y;
                    dst[i].vz = rb.linear_velocity.z;
                    dst[i].wx = rb.angular_velocity.x;
                    dst[i].wy = rb.angular_velocity.y;
                    dst[i].wz = rb.angular_velocity.z;
                    dst[i].mass = rb.mass;
                    dst[i].motion_type = static_cast<uint32_t>(rb.motion_type);
                }
                gathered_bytes += static_cast<uint64_t>(entity_count) * sizeof(MetaWasmPhysicsBody);
            }
            if (ctx.script_data_ptr != 0u) {
                auto* dst = reinterpret_cast<MetaWasmScriptData*>(base_ptr + ctx.script_data_ptr);
                for (uint32_t i = 0u; i < entity_count; ++i) {
                    const auto& sd = reg.get<const ScriptData>(entity_scratch[i]);
                    std::memcpy(&dst[i], &sd, sizeof(MetaWasmScriptData));
                }
                gathered_bytes += static_cast<uint64_t>(entity_count) * sizeof(MetaWasmScriptData);
            }
        }

        if (input_count > 0u) {
            const size_t bytes = static_cast<size_t>(input_count) * sizeof(MetaInputEvent);
            std::memcpy(base_ptr + ctx.input_events_ptr, inputs.data(), bytes);
            gathered_bytes += bytes;
        }
        if (pose_count > 0u) {
            const size_t bytes = static_cast<size_t>(pose_count) * sizeof(MetaPoseEvent);
            std::memcpy(base_ptr + ctx.pose_events_ptr, poses.data(), bytes);
            gathered_bytes += bytes;
        }
        stats.bytes_gathered += gathered_bytes;

        // -----------------------------------------------------------------
        // 2) SINGLE CALL: wasm_system_update(dt, entity_count)
        // -----------------------------------------------------------------
        uint32_t argv[2] = {float_to_u32_bits(dt), entity_count};
        const bool ok = wasm_runtime_call_wasm(sys.exec_env, sys.update_fn, 2u, argv);
        ++stats.update_calls;
        stats.entities_processed += entity_count;

        if (!ok) {
            const char* exc = wasm_runtime_get_exception(sys.inst);
            META_LOG_ERROR("wasm: system '%s' trapped during update (scatter & commands skipped): "
                           "%s",
                           sys.meta.name.c_str(), exc != nullptr ? exc : "unknown trap");
            wasm_runtime_clear_exception(sys.inst);
            ++stats.traps_caught;
            return;
        }

        // Re-fetch linear memory base pointer after the WASM call! The guest
        // may have executed `memory.grow` internally, relocating backing memory.
        base_ptr = static_cast<uint8_t*>(wasm_memory_get_base_address(sys.memory));
        const uint64_t post_mem_bytes =
            wasm_memory_get_cur_page_count(sys.memory) * wasm_memory_get_bytes_per_page(sys.memory);
        if (base_ptr == nullptr ||
            static_cast<uint64_t>(ctx_off) + sizeof(MetaWasmFrameContext) > post_mem_bytes ||
            static_cast<uint64_t>(data_base) + layout.total_data_bytes > post_mem_bytes) {
            META_LOG_ERROR("wasm: '%s' linear memory invalid after update", sys.meta.name.c_str());
            return;
        }

        // -----------------------------------------------------------------
        // 3) BULK SCATTER: WASM linear memory -> EnTT (write_mask ONLY!)
        // -----------------------------------------------------------------
        uint64_t scattered_bytes = 0u;
        if (entity_count > 0u && scatter_mask != 0u) {
            if ((scatter_mask & META_WASM_COMP_LOCAL_TRANSFORM) != 0u &&
                ctx.local_transforms_ptr != 0u) {
                const auto* src =
                    reinterpret_cast<const MetaWasmTransform*>(base_ptr + ctx.local_transforms_ptr);
                for (uint32_t i = 0u; i < entity_count; ++i) {
                    math::TRS trs{};
                    trs.position = {src[i].px, src[i].py, src[i].pz};
                    trs.rotation = {src[i].qx, src[i].qy, src[i].qz, src[i].qw};
                    trs.scale = {src[i].sx, src[i].sy, src[i].sz};
                    if (!math::is_finite(trs)) {
                        META_LOG_WARN("wasm: '%s' wrote non-finite LocalTransform for entity %u",
                                      sys.meta.name.c_str(),
                                      static_cast<uint32_t>(entt::to_integral(entity_scratch[i])));
                        continue;
                    }
                    trs.rotation = math::quat_normalize(trs.rotation);
                    const entt::entity e = entity_scratch[i];
                    auto& lt = reg.get<LocalTransform>(e);
                    if (!math::same_bits(lt.trs, trs)) {
                        lt.trs = trs;
                        if (auto* handle = reg.try_get<PhysicsBodyHandle>(e)) {
                            if (const auto* rb = reg.try_get<const RigidBody>(e);
                                rb != nullptr && rb->motion_type != BodyMotionType::Kinematic) {
                                handle->needs_teleport = true;
                                reg.emplace_or_replace<TeleportPendingTag>(e);
                            }
                        }
                    }
                }
                scattered_bytes += static_cast<uint64_t>(entity_count) * sizeof(MetaWasmTransform);
            }

            if ((scatter_mask & META_WASM_COMP_RENDERABLE) != 0u && ctx.renderables_ptr != 0u) {
                const auto* src =
                    reinterpret_cast<const MetaWasmRenderable*>(base_ptr + ctx.renderables_ptr);
                for (uint32_t i = 0u; i < entity_count; ++i) {
                    auto& r = reg.get<Renderable>(entity_scratch[i]);
                    r.asset_id = src[i].asset_id;
                    r.flags = src[i].flags;
                }
                scattered_bytes += static_cast<uint64_t>(entity_count) * sizeof(MetaWasmRenderable);
            }

            if ((scatter_mask & META_WASM_COMP_PHYSICS_BODY) != 0u &&
                ctx.physics_bodies_ptr != 0u) {
                const auto* src =
                    reinterpret_cast<const MetaWasmPhysicsBody*>(base_ptr + ctx.physics_bodies_ptr);
                for (uint32_t i = 0u; i < entity_count; ++i) {
                    const math::Vec3 lin{src[i].vx, src[i].vy, src[i].vz};
                    const math::Vec3 ang{src[i].wx, src[i].wy, src[i].wz};
                    if (!math::is_finite(lin) || !math::is_finite(ang)) {
                        META_LOG_WARN("wasm: '%s' wrote non-finite velocity for entity %u",
                                      sys.meta.name.c_str(),
                                      static_cast<uint32_t>(entt::to_integral(entity_scratch[i])));
                        continue;
                    }
                    const entt::entity e = entity_scratch[i];
                    auto& rb = reg.get<RigidBody>(e);
                    if (!math::same_bits(rb.linear_velocity, lin)) {
                        engine.set_linear_velocity(e, lin);
                    }
                    rb.angular_velocity = ang;
                }
                scattered_bytes +=
                    static_cast<uint64_t>(entity_count) * sizeof(MetaWasmPhysicsBody);
            }

            if ((scatter_mask & META_WASM_COMP_SCRIPT_DATA) != 0u && ctx.script_data_ptr != 0u) {
                const auto* src =
                    reinterpret_cast<const MetaWasmScriptData*>(base_ptr + ctx.script_data_ptr);
                for (uint32_t i = 0u; i < entity_count; ++i) {
                    auto& sd = reg.get<ScriptData>(entity_scratch[i]);
                    sd.kind = src[i].kind;
                    sd.flags = src[i].flags;
                    sd.u0 = src[i].u0;
                    sd.u1 = src[i].u1;
                    std::memcpy(sd.f, src[i].f, sizeof(sd.f));
                }
                scattered_bytes += static_cast<uint64_t>(entity_count) * sizeof(MetaWasmScriptData);
            }
        }
        stats.bytes_scattered += scattered_bytes;

        // -----------------------------------------------------------------
        // 4) BULK COMMAND READ-BACK (deferred execution after scatter)
        // -----------------------------------------------------------------
        if (ctx.commands_ptr != 0u && ctx.command_capacity > 0u) {
            MetaWasmFrameContext post_ctx{};
            std::memcpy(&post_ctx, base_ptr + ctx_off, sizeof(post_ctx));
            uint32_t cmd_count = post_ctx.command_count;
            if (cmd_count > ctx.command_capacity) {
                META_LOG_WARN("wasm: '%s' reported command_count=%u > capacity=%u; clamping",
                              sys.meta.name.c_str(), cmd_count, ctx.command_capacity);
                cmd_count = ctx.command_capacity;
            }
            if (cmd_count > 0u) {
                command_scratch.resize(cmd_count);
                std::memcpy(command_scratch.data(), base_ptr + ctx.commands_ptr,
                            static_cast<size_t>(cmd_count) * sizeof(MetaWasmCommand));
                const uint8_t* str_arena =
                    (ctx.string_arena_ptr != 0u) ? (base_ptr + ctx.string_arena_ptr) : nullptr;
                for (uint32_t i = 0u; i < cmd_count; ++i) {
                    execute_command(engine, command_scratch[i], str_arena,
                                    ctx.string_arena_capacity);
                }
            }
        }
    }

    void execute_stage(bool fixed_step, MetaEngine& engine, float dt, uint64_t frame_index,
                       const std::vector<MetaInputEvent>& inputs,
                       const std::vector<MetaPoseEvent>& poses) {
        if (systems.empty()) {
            return;
        }
        if (schedule_dirty) {
            (void)rebuild_schedule(baked_graph_path);
        }
        if (!schedule_valid) {
            return;
        }

        const ExecutionSchedule& sched = fixed_step ? fixed_schedule : var_schedule;
        const std::vector<uint32_t>& stage_map = fixed_step ? fixed_indices : var_indices;
        if (sched.access_table.empty()) {
            return;
        }

        ScopedWamrThreadEnv thread_env;
        for (const ScheduledSystemAccess& access : sched.access_table) {
            const uint32_t global_idx = stage_map[access.system_index];
            execute_system(*systems[global_idx], access, engine, dt, frame_index, inputs, poses);
        }
    }
#else
    // Stub implementation for platforms without WAMR (e.g. Emscripten/WebGL).
    WasmRuntimeStats stats{};
    explicit Impl(bool) {}
    void clear() {}
    bool load_system_bytes(const uint8_t*, size_t, const WasmSystemConfig&) {
        META_LOG_ERROR("wasm: WAMR runtime is disabled on this build target");
        return false;
    }
    bool load_system_file(const std::string&, const WasmSystemConfig&) {
        META_LOG_ERROR("wasm: WAMR runtime is disabled on this build target");
        return false;
    }
    bool unload_system(std::string_view) { return false; }
    bool rebuild_schedule(const std::string&) { return true; }
    void execute_stage(bool, MetaEngine&, float, uint64_t, const std::vector<MetaInputEvent>&,
                       const std::vector<MetaPoseEvent>&) {}
#endif
};

// ---------------------------------------------------------------------------
// Public WasmRuntime forwarding methods
// ---------------------------------------------------------------------------

WasmRuntime::WasmRuntime(bool compiled_mode) : impl_(std::make_unique<Impl>(compiled_mode)) {}

WasmRuntime::~WasmRuntime() = default;

bool WasmRuntime::load_system_bytes(const uint8_t* data, size_t size,
                                    const WasmSystemConfig& config) {
    return impl_->load_system_bytes(data, size, config);
}

bool WasmRuntime::load_system_file(const std::string& path, const WasmSystemConfig& config) {
    return impl_->load_system_file(path, config);
}

bool WasmRuntime::unload_system(std::string_view name) {
    return impl_->unload_system(name);
}

void WasmRuntime::clear() {
    impl_->clear();
}

bool WasmRuntime::rebuild_schedule(const std::string& baked_graph_path) {
    return impl_->rebuild_schedule(baked_graph_path);
}

void WasmRuntime::execute_variable_systems(MetaEngine& engine, float dt, uint64_t frame_index,
                                           const std::vector<MetaInputEvent>& inputs,
                                           const std::vector<MetaPoseEvent>& poses) {
    impl_->execute_stage(false, engine, dt, frame_index, inputs, poses);
}

void WasmRuntime::execute_fixed_systems(MetaEngine& engine, float fixed_dt, uint64_t frame_index,
                                        const std::vector<MetaInputEvent>& inputs,
                                        const std::vector<MetaPoseEvent>& poses) {
    impl_->execute_stage(true, engine, fixed_dt, frame_index, inputs, poses);
}

bool WasmRuntime::has_variable_systems() const noexcept {
    return impl_->stats.variable_systems > 0u;
}

bool WasmRuntime::has_fixed_systems() const noexcept {
    return impl_->stats.fixed_systems > 0u;
}

bool WasmRuntime::empty() const noexcept {
    return impl_->stats.systems_loaded == 0u;
}

ExecutionSchedule WasmRuntime::active_schedule(bool fixed_step) const {
#if META_ENABLE_WASM
    if (impl_->schedule_dirty) {
        (void)impl_->rebuild_schedule(impl_->baked_graph_path);
    }
    return fixed_step ? impl_->fixed_schedule : impl_->var_schedule;
#else
    (void)fixed_step;
    return ExecutionSchedule{};
#endif
}

std::vector<SystemNodeMetadata> WasmRuntime::stage_metadata(bool fixed_step) const {
    std::vector<SystemNodeMetadata> out;
#if META_ENABLE_WASM
    for (const auto& s : impl_->systems) {
        const bool is_fixed = (s->meta.flags & META_WASM_FLAG_FIXED_STEP) != 0u;
        if (is_fixed == fixed_step) {
            out.push_back(s->meta);
        }
    }
#else
    (void)fixed_step;
#endif
    return out;
}

WasmRuntimeStats WasmRuntime::stats() const noexcept {
    return impl_->stats;
}

} // namespace meta::wasm
