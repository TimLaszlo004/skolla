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

#ifndef SKOLLA_ENABLE_WASM
#define SKOLLA_ENABLE_WASM 1
#endif

#if SKOLLA_ENABLE_WASM
#include <wasm_export.h>
#endif

namespace skolla::wasm {

namespace {

static_assert(sizeof(math::TRS) == sizeof(SkollaWasmTransform),
              "math::TRS and SkollaWasmTransform must share identical binary size");
static_assert(sizeof(Renderable) == sizeof(SkollaWasmRenderable),
              "Renderable and SkollaWasmRenderable must share identical binary size");
static_assert(sizeof(ScriptData) == sizeof(SkollaWasmScriptData),
              "ScriptData and SkollaWasmScriptData must share identical binary size");

#if SKOLLA_ENABLE_WASM

constexpr uint32_t kDefaultMaxCommands = 1024u;
constexpr uint32_t kDefaultStringArenaBytes = 32768u;
constexpr uint32_t kMaxCommandsCap = 65536u;
constexpr uint32_t kWasmPageSize = 65536u;
constexpr uint32_t kArenaAlignment = 16u;

// Custom section stamped by tools/skolla_aotc.py on modules it compiled with
// memory and stack bounds checks and an injected fuel counter (an exported
// mutable i64 global that traps the module when it reaches zero).
constexpr const char* kAotMarkerSection = "skolla.aot";
constexpr char kAotMarker[] = "bounds+stack+fuel:1";
constexpr const char* kAotFuelExport = "skolla.fuel";

[[nodiscard]] bool has_aot_marker(wasm_module_t module) noexcept {
    uint32_t len = 0u;
    const uint8_t* content = wasm_runtime_get_custom_section(module, kAotMarkerSection, &len);
    return content != nullptr && len == sizeof(kAotMarker) - 1u &&
           std::memcmp(content, kAotMarker, len) == 0;
}

// ---------------------------------------------------------------------------
// Load-time guest code. While instantiating, WAMR runs the start function,
// __post_instantiate() and __wasm_call_ctors() without any instruction budget,
// so a loop there would hang the loading thread. For bytecode the engine takes
// these over: it renames the two exports, turns the start section into an
// export, and calls all three itself. AOT modules are bounded by their fuel.
// ---------------------------------------------------------------------------
constexpr uint8_t kExportSectionId = 7u;
constexpr uint8_t kStartSectionId = 8u;

/** @brief Reads an unsigned LEB128 at `pos`; false if truncated or oversized. */
bool read_uleb(const std::vector<uint8_t>& data, size_t& pos, size_t end, uint32_t& out) {
    uint64_t value = 0u;
    for (uint32_t shift = 0u; shift < 35u && pos < end; shift += 7u) {
        const uint8_t byte = data[pos++];
        value |= static_cast<uint64_t>(byte & 0x7Fu) << shift;
        if ((byte & 0x80u) == 0u) {
            out = static_cast<uint32_t>(value);
            return value <= UINT32_MAX;
        }
    }
    return false;
}

void append_uleb(std::vector<uint8_t>& out, uint32_t value) {
    do {
        const auto byte = static_cast<uint8_t>(value & 0x7Fu);
        value >>= 7u;
        out.push_back(value != 0u ? static_cast<uint8_t>(byte | 0x80u) : byte);
    } while (value != 0u);
}

void append_export(std::vector<uint8_t>& out, std::string_view name, uint8_t kind,
                   uint32_t index) {
    append_uleb(out, static_cast<uint32_t>(name.size()));
    out.insert(out.end(), name.begin(), name.end());
    out.push_back(kind);
    append_uleb(out, index);
}

/**
 * @brief Rewrites `binary` so instantiation runs no guest code.
 * @return Exports to call, in WAMR's order. A malformed module is left as is,
 *         for the loader to reject.
 */
std::vector<const char*> defer_load_hooks(std::vector<uint8_t>& binary) {
    constexpr size_t kHeaderSize = 8u;
    constexpr uint8_t kFunctionKind = 0u;
    struct Section {
        uint8_t id;
        size_t  begin; // payload
        size_t  end;
    };

    std::vector<Section> sections;
    const Section* exports = nullptr;
    const Section* start = nullptr;
    for (size_t pos = kHeaderSize; pos < binary.size();) {
        const uint8_t id = binary[pos++];
        uint32_t size = 0u;
        if (!read_uleb(binary, pos, binary.size(), size) || size > binary.size() - pos) {
            return {};
        }
        sections.push_back({id, pos, pos + size});
        pos += size;
    }
    for (const Section& section : sections) {
        if (section.id == kExportSectionId) {
            if (exports != nullptr) {
                return {};
            }
            exports = &section;
        } else if (section.id == kStartSectionId) {
            if (start != nullptr) {
                return {};
            }
            start = &section;
        }
    }

    uint32_t start_function = 0u;
    if (start != nullptr) {
        size_t pos = start->begin;
        if (!read_uleb(binary, pos, start->end, start_function)) {
            return {};
        }
    }

    std::vector<uint8_t> entries;
    uint32_t entry_count = 0u;
    bool has_post_instantiate = false;
    bool has_ctors = false;
    if (exports != nullptr) {
        size_t pos = exports->begin;
        if (!read_uleb(binary, pos, exports->end, entry_count)) {
            return {};
        }
        for (uint32_t i = 0u; i < entry_count; ++i) {
            uint32_t length = 0u;
            if (!read_uleb(binary, pos, exports->end, length) || length >= exports->end - pos) {
                return {};
            }
            std::string_view name(reinterpret_cast<const char*>(binary.data()) + pos, length);
            pos += length;
            const uint8_t kind = binary[pos++];
            uint32_t index = 0u;
            if (!read_uleb(binary, pos, exports->end, index)) {
                return {};
            }
            if (kind == kFunctionKind && name == "__post_instantiate") {
                name = "skolla.post_instantiate";
                has_post_instantiate = true;
            } else if (kind == kFunctionKind && name == "__wasm_call_ctors") {
                name = "skolla.call_ctors";
                has_ctors = true;
            }
            append_export(entries, name, kind, index);
        }
    }
    if (start == nullptr && !has_post_instantiate && !has_ctors) {
        return {};
    }

    std::vector<const char*> hooks;
    if (start != nullptr) {
        append_export(entries, "skolla.start", kFunctionKind, start_function);
        ++entry_count;
        hooks.push_back("skolla.start");
    }
    if (has_post_instantiate) {
        hooks.push_back("skolla.post_instantiate");
    }
    if (has_ctors) {
        hooks.push_back("skolla.call_ctors");
    }

    std::vector<uint8_t> export_payload;
    append_uleb(export_payload, entry_count);
    export_payload.insert(export_payload.end(), entries.begin(), entries.end());

    std::vector<uint8_t> out(binary.begin(), binary.begin() + kHeaderSize);
    const auto emit = [&out](uint8_t id, const uint8_t* payload, size_t size) {
        out.push_back(id);
        append_uleb(out, static_cast<uint32_t>(size));
        out.insert(out.end(), payload, payload + size);
    };
    for (const Section& section : sections) {
        if (section.id == kStartSectionId) {
            if (exports == nullptr) { // the new export section takes its place
                emit(kExportSectionId, export_payload.data(), export_payload.size());
            }
        } else if (section.id == kExportSectionId) {
            emit(kExportSectionId, export_payload.data(), export_payload.size());
        } else {
            emit(section.id, binary.data() + section.begin, section.end - section.begin);
        }
    }
    binary = std::move(out);
    return hooks;
}

// A faulting system usually fails on every step: log the first occurrence and
// then only every Nth so it cannot flood the host's log callback.
constexpr uint64_t kFaultLogInterval = 600u;

[[nodiscard]] bool should_log_fault(uint64_t& occurrences) noexcept {
    return (occurrences++ % kFaultLogInterval) == 0u;
}

/** @brief Names are whitespace-separated tokens in graph files and scene directives. */
[[nodiscard]] bool is_token_name(const std::string& name) noexcept {
    return !name.empty() && name.front() != '#' &&
           std::none_of(name.begin(), name.end(), [](char c) {
               const auto u = static_cast<unsigned char>(c);
               return u <= 0x20u || u == 0x7Fu;
           });
}

/**
 * @brief Synced component storages, resolved once per stage: registry.get<T>()
 *        would repeat a type-map lookup for every entity and component.
 */
/** @brief FNV-1a, to recognise a module that is already loaded. */
[[maybe_unused]] uint64_t hash_bytes(const uint8_t* data, size_t size) noexcept {
    uint64_t hash = 0xcbf29ce484222325ull;
    for (size_t i = 0; i < size; ++i) {
        hash = (hash ^ data[i]) * 0x100000001b3ull;
    }
    return hash;
}

struct ComponentPools {
    explicit ComponentPools(entt::registry& reg)
        : local(reg.storage<LocalTransform>()),
          world(reg.storage<WorldTransform>()),
          renderable(reg.storage<Renderable>()),
          body(reg.storage<RigidBody>()),
          script(reg.storage<ScriptData>()) {}

    entt::storage_for_t<LocalTransform>& local;
    entt::storage_for_t<WorldTransform>& world;
    entt::storage_for_t<Renderable>&     renderable;
    entt::storage_for_t<RigidBody>&      body;
    entt::storage_for_t<ScriptData>&     script;
};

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
// SkollaEngine instances, matching PhysicsWorld's Jolt lifecycle).
std::mutex g_wamr_mutex;
uint32_t   g_wamr_refs = 0u;

bool acquire_wamr_global() {
    std::lock_guard<std::mutex> lock(g_wamr_mutex);
    if (g_wamr_refs == 0u) {
        RuntimeInitArgs init_args{};
        init_args.mem_alloc_type = Alloc_With_System_Allocator;
        if (!wasm_runtime_full_init(&init_args)) {
            SKOLLA_LOG_ERROR("wasm: wasm_runtime_full_init failed");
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
    uint32_t ui_events_off = 0u;
    uint32_t commands_off = 0u;
    uint32_t string_arena_off = 0u;
    uint32_t command_capacity = 0u;
    uint32_t string_arena_capacity = 0u;
};

bool compute_arena_layout(uint32_t entity_count, uint32_t gather_mask, uint32_t flags,
                          uint32_t max_commands_req, uint32_t input_count, uint32_t pose_count,
                          uint32_t ui_event_count, ArenaLayout& out) {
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
        if ((gather_mask & SKOLLA_WASM_COMP_LOCAL_TRANSFORM) != 0u &&
            !alloc_slice(entity_count, sizeof(SkollaWasmTransform), out.local_transforms_off)) {
            return false;
        }
        if ((gather_mask & SKOLLA_WASM_COMP_WORLD_TRANSFORM) != 0u &&
            !alloc_slice(entity_count, sizeof(SkollaWasmTransform), out.world_transforms_off)) {
            return false;
        }
        if ((gather_mask & SKOLLA_WASM_COMP_RENDERABLE) != 0u &&
            !alloc_slice(entity_count, sizeof(SkollaWasmRenderable), out.renderables_off)) {
            return false;
        }
        if ((gather_mask & SKOLLA_WASM_COMP_PHYSICS_BODY) != 0u &&
            !alloc_slice(entity_count, sizeof(SkollaWasmPhysicsBody), out.physics_bodies_off)) {
            return false;
        }
        if ((gather_mask & SKOLLA_WASM_COMP_SCRIPT_DATA) != 0u &&
            !alloc_slice(entity_count, sizeof(SkollaWasmScriptData), out.script_data_off)) {
            return false;
        }
    }

    if ((flags & SKOLLA_WASM_FLAG_READ_INPUT) != 0u && input_count > 0u) {
        if (!alloc_slice(input_count, sizeof(SkollaInputEvent), out.input_events_off)) {
            return false;
        }
    }
    if ((flags & SKOLLA_WASM_FLAG_READ_POSES) != 0u && pose_count > 0u) {
        if (!alloc_slice(pose_count, sizeof(SkollaPoseEvent), out.pose_events_off)) {
            return false;
        }
    }
    if ((flags & SKOLLA_WASM_FLAG_READ_UI_EVENTS) != 0u && ui_event_count > 0u) {
        if (!alloc_slice(ui_event_count, sizeof(SkollaWasmUiEvent), out.ui_events_off)) {
            return false;
        }
    }
    if ((flags & SKOLLA_WASM_FLAG_EMIT_COMMANDS) != 0u) {
        const uint32_t cmd_cap =
            (max_commands_req == 0u) ? kDefaultMaxCommands : std::min(max_commands_req, kMaxCommandsCap);
        out.command_capacity = cmd_cap;
        out.string_arena_capacity = kDefaultStringArenaBytes;
        if (!alloc_slice(cmd_cap, sizeof(SkollaWasmCommand), out.commands_off) ||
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

#endif // SKOLLA_ENABLE_WASM

} // namespace

// ---------------------------------------------------------------------------
// pImpl implementation
// ---------------------------------------------------------------------------

struct WasmRuntime::Impl {
#if SKOLLA_ENABLE_WASM
    struct LoadedSystem {
        SystemNodeMetadata   skolla;
        SkollaWasmSystemDesc   desc{};
        std::vector<uint8_t> binary; // MUST outlive wasm_module_t!
        uint64_t             source_hash = 0u; // of the bytes as loaded (binary is patched)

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
        bool     static_arena = false;   // guest still uses its descriptor-declared arena
        bool     dynamic_bound = false;  // guest accepted the host-reserved region below
        uint32_t dynamic_raw_ptr = 0u;   // wasm_alloc block to wasm_free, 0 if none
        uint32_t dynamic_ctx_off = 0u;   // 16-byte aligned SkollaWasmFrameContext offset
        uint32_t dynamic_data_off = 0u;  // 16-byte aligned slice data base offset, 0 = no region
        uint32_t dynamic_data_cap = 0u;  // byte capacity starting at dynamic_data_off
        bool     initialized = false;

        uint32_t budget = 0u;       // per guest call, 0 = unlimited
        void*    aot_fuel = nullptr; // i64 fuel global of AOT modules
        bool     disabled = false;   // exhausted its budget: guest state is undefined

        // Rate-limited diagnostics.
        uint64_t trap_faults = 0u;
        uint64_t arena_faults = 0u;
        uint64_t data_faults = 0u;

        ~LoadedSystem() { destroy_wamr_handles(); }

        LoadedSystem() = default;
        LoadedSystem(const LoadedSystem&) = delete;
        LoadedSystem& operator=(const LoadedSystem&) = delete;

        /**
         * @brief Every guest call goes through here to run under the budget.
         *        On false, clear the exception before the next call.
         */
        bool call(wasm_function_inst_t fn, uint32_t argc, uint32_t* argv) noexcept {
            if (aot_fuel != nullptr) {
                const int64_t fuel = budget != 0u ? static_cast<int64_t>(budget) : INT64_MAX;
                std::memcpy(aot_fuel, &fuel, sizeof(fuel));
            } else {
                constexpr uint32_t kMaxLimit = static_cast<uint32_t>(INT32_MAX);
                wasm_runtime_set_instruction_count_limit(
                    exec_env, budget != 0u ? static_cast<int>(std::min(budget, kMaxLimit)) : -1);
            }
            if (wasm_runtime_call_wasm(exec_env, fn, argc, argv)) {
                return true;
            }
            if (budget == 0u || !ran_out_of_budget()) {
                return false;
            }
            disabled = true;
            wasm_runtime_clear_exception(inst);
            SKOLLA_LOG_ERROR("wasm: system '%s' exceeded its instruction budget of %u and is "
                           "disabled until reloaded",
                           skolla.name.empty() ? "<loading>" : skolla.name.c_str(), budget);
            return false;
        }

        [[nodiscard]] bool ran_out_of_budget() const noexcept {
            if (aot_fuel != nullptr) {
                int64_t fuel = 0;
                std::memcpy(&fuel, aot_fuel, sizeof(fuel));
                return fuel == 0;
            }
            const char* exception = wasm_runtime_get_exception(inst);
            return exception != nullptr &&
                   std::strstr(exception, "instruction limit exceeded") != nullptr;
        }

        void destroy_wamr_handles() noexcept {
            if (disabled) {
                dynamic_raw_ptr = 0u;
            } else if (initialized && shutdown_fn != nullptr && exec_env != nullptr) {
                (void)call(shutdown_fn, 0u, nullptr);
                if (inst != nullptr) {
                    wasm_runtime_clear_exception(inst);
                }
                initialized = false;
            }
            free_guest_block(dynamic_raw_ptr);
            dynamic_raw_ptr = 0u;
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

        /** @brief wasm_free() on a block from wasm_alloc(); no-op for 0. */
        void free_guest_block(uint32_t raw_ptr) noexcept {
            if (raw_ptr == 0u || free_fn == nullptr || exec_env == nullptr) {
                return;
            }
            uint32_t argv[1] = {raw_ptr};
            (void)call(free_fn, 1u, argv);
            wasm_runtime_clear_exception(inst);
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
    std::vector<SkollaWasmCommand> command_scratch;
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
            SKOLLA_LOG_ERROR("wasm: runtime failed to initialize");
            return false;
        }
        if (data == nullptr || size == 0u || size > static_cast<size_t>(UINT32_MAX)) {
            SKOLLA_LOG_ERROR("wasm: empty or oversized module buffer");
            return false;
        }

        ScopedWamrThreadEnv thread_env;

        const package_type_t pkg =
            wasm_runtime_get_file_package_type(data, static_cast<uint32_t>(size));
        if (pkg == Package_Type_Unknown) {
            SKOLLA_LOG_ERROR("wasm: unrecognized binary format (expected .wasm or .aot)");
            return false;
        }
        if (compiled_mode && pkg == Wasm_Module_Bytecode) {
            SKOLLA_LOG_INFO("wasm: compiled mode loading .wasm bytecode via interpreter fallback");
        }

        auto sys = std::make_unique<LoadedSystem>();
        sys->binary.assign(data, data + size);
        sys->source_hash = hash_bytes(data, size);
        std::vector<const char*> load_hooks;
        if (pkg == Wasm_Module_Bytecode) {
            load_hooks = defer_load_hooks(sys->binary);
        }

        char err_buf[256] = {};
        sys->module = wasm_runtime_load(sys->binary.data(),
                                        static_cast<uint32_t>(sys->binary.size()), err_buf,
                                        sizeof(err_buf));
        if (sys->module == nullptr) {
            SKOLLA_LOG_ERROR("wasm: failed to load module: %s", err_buf);
            return false;
        }
        // Before instantiation, which already runs guest code.
        if (pkg == Wasm_Module_AoT && !has_aot_marker(sys->module)) {
            SKOLLA_LOG_ERROR("wasm: AOT module was not compiled by tools/skolla_aotc.py and may lack "
                           "bounds checks or a fuel counter; rejected");
            return false;
        }
        sys->budget = cfg.instruction_budget;

        const uint32_t stack_sz = std::max(cfg.stack_size, 8192u);
        sys->inst = wasm_runtime_instantiate(sys->module, stack_sz, cfg.heap_size, err_buf,
                                             sizeof(err_buf));
        if (sys->inst == nullptr) {
            SKOLLA_LOG_ERROR("wasm: failed to instantiate module: %s", err_buf);
            return false;
        }

        if (pkg == Wasm_Module_AoT) {
            wasm_global_inst_t fuel{};
            if (!wasm_runtime_get_export_global_inst(sys->inst, kAotFuelExport, &fuel) ||
                fuel.kind != WASM_I64 || !fuel.is_mutable) {
                SKOLLA_LOG_ERROR("wasm: AOT module lacks its fuel counter; rejected");
                return false;
            }
            sys->aot_fuel = fuel.global_data;
        }

        sys->exec_env = wasm_runtime_create_exec_env(sys->inst, stack_sz);
        if (sys->exec_env == nullptr) {
            SKOLLA_LOG_ERROR("wasm: failed to create execution environment");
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
            SKOLLA_LOG_ERROR("wasm: module does not export default linear memory");
            return false;
        }

        for (const char* hook : load_hooks) {
            wasm_function_inst_t fn = wasm_runtime_lookup_function(sys->inst, hook);
            if (!check_func_signature(sys->inst, fn, {}, {})) {
                continue; // WAMR ignores these unless they are () -> ()
            }
            if (!sys->call(fn, 0u, nullptr)) {
                if (!sys->disabled) {
                    const char* exc = wasm_runtime_get_exception(sys->inst);
                    SKOLLA_LOG_ERROR("wasm: load-time function '%s' trapped: %s", hook,
                                   exc != nullptr ? exc : "unknown");
                }
                return false;
            }
        }

        // Lookup and strictly validate required exports.
        wasm_function_inst_t desc_fn =
            wasm_runtime_lookup_function(sys->inst, "wasm_system_descriptor");
        if (!check_func_signature(sys->inst, desc_fn, {}, {WASM_I32})) {
            SKOLLA_LOG_ERROR("wasm: missing or malformed export 'wasm_system_descriptor() -> i32'");
            return false;
        }

        sys->update_fn = wasm_runtime_lookup_function(sys->inst, "wasm_system_update");
        if (!check_func_signature(sys->inst, sys->update_fn, {WASM_F32, WASM_I32}, {})) {
            SKOLLA_LOG_ERROR(
                "wasm: missing or malformed export 'wasm_system_update(f32, i32) -> void'");
            return false;
        }

        // Optional exports: validate signatures if present.
        sys->bind_fn = wasm_runtime_lookup_function(sys->inst, "wasm_system_bind");
        if (sys->bind_fn != nullptr &&
            !check_func_signature(sys->inst, sys->bind_fn, {WASM_I32}, {})) {
            SKOLLA_LOG_ERROR("wasm: malformed export 'wasm_system_bind(i32) -> void'");
            return false;
        }
        sys->init_fn = wasm_runtime_lookup_function(sys->inst, "wasm_system_init");
        if (sys->init_fn != nullptr && !check_func_signature(sys->inst, sys->init_fn, {}, {})) {
            SKOLLA_LOG_ERROR("wasm: malformed export 'wasm_system_init() -> void'");
            return false;
        }
        sys->shutdown_fn = wasm_runtime_lookup_function(sys->inst, "wasm_system_shutdown");
        if (sys->shutdown_fn != nullptr &&
            !check_func_signature(sys->inst, sys->shutdown_fn, {}, {})) {
            SKOLLA_LOG_ERROR("wasm: malformed export 'wasm_system_shutdown() -> void'");
            return false;
        }
        sys->alloc_fn = wasm_runtime_lookup_function(sys->inst, "wasm_alloc");
        if (sys->alloc_fn != nullptr &&
            !check_func_signature(sys->inst, sys->alloc_fn, {WASM_I32}, {WASM_I32})) {
            SKOLLA_LOG_ERROR("wasm: malformed export 'wasm_alloc(i32) -> i32'");
            return false;
        }
        sys->free_fn = wasm_runtime_lookup_function(sys->inst, "wasm_free");
        if (sys->free_fn != nullptr &&
            !check_func_signature(sys->inst, sys->free_fn, {WASM_I32}, {})) {
            SKOLLA_LOG_ERROR("wasm: malformed export 'wasm_free(i32) -> void'");
            return false;
        }

        // Query self-describing SkollaWasmSystemDesc from guest linear memory.
        uint32_t desc_argv[1] = {0u};
        if (!sys->call(desc_fn, 0u, desc_argv)) {
            if (!sys->disabled) { // a budget overrun is already logged
                const char* exc = wasm_runtime_get_exception(sys->inst);
                SKOLLA_LOG_ERROR("wasm: wasm_system_descriptor() trapped: %s",
                               exc != nullptr ? exc : "unknown");
            }
            wasm_runtime_clear_exception(sys->inst);
            return false;
        }
        const uint32_t desc_off = desc_argv[0];
        if (!wasm_runtime_validate_app_addr(sys->inst, desc_off, sizeof(SkollaWasmSystemDesc))) {
            SKOLLA_LOG_ERROR("wasm: descriptor offset %u out of linear-memory bounds", desc_off);
            return false;
        }
        const void* desc_native = wasm_runtime_addr_app_to_native(sys->inst, desc_off);
        std::memcpy(&sys->desc, desc_native, sizeof(SkollaWasmSystemDesc));

        // Strict descriptor ABI validation.
        if (sys->desc.abi_version != SKOLLA_WASM_ABI_VERSION) {
            SKOLLA_LOG_ERROR("wasm: descriptor ABI version mismatch (guest=%u, host=%u)",
                           sys->desc.abi_version, SKOLLA_WASM_ABI_VERSION);
            return false;
        }
        if (sys->desc.struct_size != sizeof(SkollaWasmSystemDesc)) {
            SKOLLA_LOG_ERROR("wasm: descriptor struct_size mismatch (guest=%u, host=%zu)",
                           sys->desc.struct_size, sizeof(SkollaWasmSystemDesc));
            return false;
        }
        if ((sys->desc.read_mask & ~SKOLLA_WASM_COMP_ALL_READABLE) != 0u) {
            SKOLLA_LOG_ERROR("wasm: descriptor has unknown read_mask bits 0x%x", sys->desc.read_mask);
            return false;
        }
        if ((sys->desc.write_mask & ~SKOLLA_WASM_COMP_ALL_WRITABLE) != 0u) {
            SKOLLA_LOG_ERROR(
                "wasm: descriptor has invalid or read-only write_mask bits 0x%x "
                "(WorldTransform is strictly read-only)",
                sys->desc.write_mask);
            return false;
        }
        if ((sys->desc.flags & ~SKOLLA_WASM_FLAG_ALL_VALID) != 0u) {
            SKOLLA_LOG_ERROR("wasm: descriptor has unknown flags 0x%x", sys->desc.flags);
            return false;
        }
        if (sys->desc.script_kind != 0u &&
            ((sys->desc.read_mask | sys->desc.write_mask) & SKOLLA_WASM_COMP_SCRIPT_DATA) == 0u) {
            SKOLLA_LOG_ERROR(
                "wasm: descriptor specifies script_kind=%u without SCRIPT_DATA in read/write mask",
                sys->desc.script_kind);
            return false;
        }

        // Validate static vs dynamic context binding contract.
        if (sys->desc.context_offset != 0u) {
            if ((sys->desc.context_offset % 8u) != 0u ||
                !wasm_runtime_validate_app_addr(sys->inst, sys->desc.context_offset,
                                                sizeof(SkollaWasmFrameContext))) {
                SKOLLA_LOG_ERROR("wasm: static context_offset %u is unaligned or out of bounds",
                               sys->desc.context_offset);
                return false;
            }
            if (sys->desc.arena_offset == 0u || sys->desc.arena_size == 0u) {
                SKOLLA_LOG_ERROR(
                    "wasm: static context_offset requires non-zero arena_offset and arena_size");
                return false;
            }
            if ((sys->desc.arena_offset % kArenaAlignment) != 0u ||
                !wasm_runtime_validate_app_addr(sys->inst, sys->desc.arena_offset,
                                                sys->desc.arena_size)) {
                SKOLLA_LOG_ERROR("wasm: static arena [%u, +%u) is unaligned or out of bounds",
                               sys->desc.arena_offset, sys->desc.arena_size);
                return false;
            }
            const uint64_t ctx_start = sys->desc.context_offset;
            const uint64_t ctx_end = ctx_start + sizeof(SkollaWasmFrameContext);
            const uint64_t arena_start = sys->desc.arena_offset;
            const uint64_t arena_end = arena_start + sys->desc.arena_size;
            if (ctx_start < arena_end && arena_start < ctx_end) {
                SKOLLA_LOG_ERROR("wasm: static context_offset overlaps static arena");
                return false;
            }
        } else if (sys->bind_fn == nullptr) {
            SKOLLA_LOG_ERROR(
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
        if (!is_token_name(name)) {
            SKOLLA_LOG_ERROR("wasm: system name '%s' is empty, starts with '#' or contains "
                           "whitespace/control characters",
                           name.c_str());
            return false;
        }
        for (const auto& existing : systems) {
            if (existing->skolla.name == name) {
                SKOLLA_LOG_ERROR("wasm: duplicate system name '%s'", name.c_str());
                return false;
            }
        }

        sys->skolla.name = std::move(name);
        sys->skolla.read_mask = sys->desc.read_mask;
        sys->skolla.write_mask = sys->desc.write_mask;
        sys->skolla.flags = sys->desc.flags;
        sys->skolla.script_kind = sys->desc.script_kind;
        sys->skolla.priority = cfg.override_priority ? cfg.priority : sys->desc.priority;
        sys->skolla.run_after = cfg.run_after;
        sys->skolla.run_before = cfg.run_before;
        sys->static_arena = sys->desc.context_offset != 0u;

        // Invoke optional one-time guest init hook.
        if (sys->init_fn != nullptr) {
            if (!sys->call(sys->init_fn, 0u, nullptr)) {
                if (!sys->disabled) {
                    const char* exc = wasm_runtime_get_exception(sys->inst);
                    SKOLLA_LOG_ERROR("wasm: '%s' wasm_system_init() trapped: %s",
                                   sys->skolla.name.c_str(), exc != nullptr ? exc : "unknown");
                }
                wasm_runtime_clear_exception(sys->inst);
                return false;
            }
        }
        sys->initialized = true;

        SKOLLA_LOG_INFO("wasm: loaded %s system '%s' (%s, read=0x%x, write=0x%x, flags=0x%x)",
                      pkg == Wasm_Module_AoT ? "AOT" : "bytecode", sys->skolla.name.c_str(),
                      (sys->skolla.flags & SKOLLA_WASM_FLAG_FIXED_STEP) != 0u ? "fixed" : "variable",
                      sys->skolla.read_mask, sys->skolla.write_mask, sys->skolla.flags);

        systems.push_back(std::move(sys));
        schedule_dirty = true;
        refresh_counts();
        return true;
    }

    bool adopt(Impl& staged, const std::string& graph_path) {
        std::vector<size_t> incoming; // indices into staged.systems
        for (size_t i = 0; i < staged.systems.size(); ++i) {
            const LoadedSystem& candidate = *staged.systems[i];
            const auto loaded =
                std::find_if(systems.begin(), systems.end(), [&candidate](const auto& s) {
                    return s->skolla.name == candidate.skolla.name;
                });
            if (loaded == systems.end()) {
                incoming.push_back(i);
            } else if ((*loaded)->source_hash != candidate.source_hash) {
                SKOLLA_LOG_ERROR("wasm: a different system named '%s' is already loaded",
                               candidate.skolla.name.c_str());
                return false;
            }
        }
        if (incoming.empty()) {
            return true;
        }

        const std::string previous_graph = baked_graph_path;
        const size_t before = systems.size();
        systems.reserve(before + incoming.size());
        for (const size_t i : incoming) {
            systems.push_back(std::move(staged.systems[i]));
        }
        refresh_counts();
        if (rebuild_schedule(graph_path.empty() ? previous_graph : graph_path)) {
            std::erase(staged.systems, nullptr);
            staged.refresh_counts();
            staged.schedule_dirty = true;
            return true;
        }
        for (size_t k = 0; k < incoming.size(); ++k) {
            staged.systems[incoming[k]] = std::move(systems[before + k]);
        }
        systems.resize(before);
        refresh_counts();
        (void)rebuild_schedule(previous_graph);
        return false;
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
                // A stale or foreign-target .aot (or a build without AOT, e.g.
                // iOS) must not take the system down when bytecode ships too.
                std::vector<uint8_t> aot;
                const log::ErrorsAsWarnings not_fatal_yet;
                if (read_binary_file(aot_candidate, aot) &&
                    load_system_bytes(aot.data(), aot.size(), cfg)) {
                    return true;
                }
                SKOLLA_LOG_WARN("wasm: unusable %s, falling back to %s", aot_candidate.c_str(),
                              resolved.c_str());
            }
        }

        std::vector<uint8_t> bytes;
        if (!read_binary_file(resolved, bytes)) {
            SKOLLA_LOG_ERROR("wasm: failed to read system module file: %s", resolved.c_str());
            return false;
        }
        return load_system_bytes(bytes.data(), bytes.size(), cfg);
    }

    bool unload_system(std::string_view name) {
        ScopedWamrThreadEnv thread_env;
        for (auto it = systems.begin(); it != systems.end(); ++it) {
            if ((*it)->skolla.name == name) {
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
            if ((s->skolla.flags & SKOLLA_WASM_FLAG_FIXED_STEP) != 0u) {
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
            if ((systems[i]->skolla.flags & SKOLLA_WASM_FLAG_FIXED_STEP) != 0u) {
                fixed_indices.push_back(i);
                fixed_meta.push_back(systems[i]->skolla);
            } else {
                var_indices.push_back(i);
                var_meta.push_back(systems[i]->skolla);
            }
        }

        ExecutionSchedule new_var{};
        ExecutionSchedule new_fixed{};
        std::string err;

        // `wave` lines bake the variable stage and `fixed_wave` lines the fixed
        // one. With no variable systems, a file with only `wave` lines is the
        // fixed stage's.
        const bool fixed_waves = graph_has_fixed_waves(graph_path);
        const std::string var_baked = !var_meta.empty() ? graph_path : std::string{};
        const std::string fixed_baked =
            (!fixed_meta.empty() && (fixed_waves || var_meta.empty())) ? graph_path
                                                                       : std::string{};

        if (!load_or_build_schedule(var_baked, var_meta, new_var, &err)) {
            SKOLLA_LOG_ERROR("wasm: failed to schedule variable systems: %s", err.c_str());
            var_schedule = ExecutionSchedule{};
            fixed_schedule = ExecutionSchedule{};
            schedule_dirty = false;
            schedule_valid = false;
            stats.variable_schedule_baked = false;
            stats.fixed_schedule_baked = false;
            return false;
        }

        if (!load_or_build_schedule(fixed_baked, fixed_meta, new_fixed, &err, fixed_waves)) {
            SKOLLA_LOG_ERROR("wasm: failed to schedule fixed-step systems: %s", err.c_str());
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

    /**
     * @brief Reserves a new host-managed region with room for `required` slice
     *        bytes. On failure the current region stays valid and untouched.
     */
    bool reserve_region(LoadedSystem& sys, uint32_t required) {
        uint32_t data_cap = std::max(required, kWasmPageSize - 128u);
        if (sys.dynamic_data_cap > 0u && sys.dynamic_data_cap < UINT32_MAX / 2u) {
            data_cap = std::max(data_cap, sys.dynamic_data_cap * 2u);
        }
        const uint32_t header_bytes =
            align_up_u32(static_cast<uint32_t>(sizeof(SkollaWasmFrameContext)), kArenaAlignment);
        uint32_t total_needed = 0u;
        if (!checked_add_u32(header_bytes, data_cap, total_needed)) {
            return false;
        }

        uint32_t ctx_off = 0u;
        uint32_t raw_ptr = 0u;

        if (sys.alloc_fn != nullptr) {
            // Allocate extra kArenaAlignment bytes so we can 16-byte align inside.
            uint32_t alloc_req = 0u;
            if (!checked_add_u32(total_needed, kArenaAlignment, alloc_req)) {
                return false;
            }
            uint32_t alloc_argv[1] = {alloc_req};
            if (!sys.call(sys.alloc_fn, 1u, alloc_argv)) {
                if (!sys.disabled && should_log_fault(sys.arena_faults)) {
                    const char* exc = wasm_runtime_get_exception(sys.inst);
                    SKOLLA_LOG_ERROR("wasm: '%s' wasm_alloc(%u) trapped: %s", sys.skolla.name.c_str(),
                                   alloc_req, exc != nullptr ? exc : "unknown");
                }
                wasm_runtime_clear_exception(sys.inst);
                return false;
            }
            raw_ptr = alloc_argv[0];
            if (raw_ptr == 0u || !wasm_runtime_validate_app_addr(sys.inst, raw_ptr, alloc_req)) {
                // validate_app_addr() raises a guest exception on failure.
                wasm_runtime_clear_exception(sys.inst);
                if (should_log_fault(sys.arena_faults)) {
                    SKOLLA_LOG_ERROR("wasm: '%s' wasm_alloc(%u) returned invalid ptr %u",
                                   sys.skolla.name.c_str(), alloc_req, raw_ptr);
                }
                return false;
            }
            ctx_off = align_up_u32(raw_ptr, kArenaAlignment);
        } else {
            // Grow linear memory by whole pages; page-aligned base is guaranteed
            // 16-byte aligned and never collides with module stack/globals/data.
            const uint64_t bytes_per_page = wasm_memory_get_bytes_per_page(sys.memory);
            const uint64_t old_pages = wasm_memory_get_cur_page_count(sys.memory);
            const uint64_t inc_pages = (static_cast<uint64_t>(total_needed) + bytes_per_page - 1u) /
                                       bytes_per_page;
            const uint64_t base64 = old_pages * bytes_per_page;
            const uint64_t cap64 = inc_pages * bytes_per_page;
            if (base64 + cap64 > static_cast<uint64_t>(UINT32_MAX) ||
                !wasm_memory_enlarge(sys.memory, inc_pages)) {
                if (should_log_fault(sys.arena_faults)) {
                    SKOLLA_LOG_ERROR("wasm: '%s' failed to grow linear memory by %llu pages",
                                   sys.skolla.name.c_str(),
                                   static_cast<unsigned long long>(inc_pages));
                }
                return false;
            }
            ctx_off = static_cast<uint32_t>(base64);
            data_cap = static_cast<uint32_t>(cap64) - header_bytes;
        }

        // update() only runs after a successful bind of the newest region, so
        // the old block is unreachable from here on.
        sys.free_guest_block(sys.dynamic_raw_ptr);
        sys.dynamic_raw_ptr = raw_ptr;
        sys.dynamic_ctx_off = ctx_off;
        sys.dynamic_data_off = ctx_off + header_bytes;
        sys.dynamic_data_cap = data_cap;
        sys.dynamic_bound = false;
        sys.static_arena = false;
        return true;
    }

    /** @brief Provides a bound transfer arena holding `required_data_bytes`. */
    bool ensure_arena(LoadedSystem& sys, uint32_t required_data_bytes, uint32_t& out_ctx_off,
                      uint32_t& out_data_off) {
        // Fast path: static arena already fits.
        if (sys.static_arena && required_data_bytes <= sys.desc.arena_size) {
            out_ctx_off = sys.desc.context_offset;
            out_data_off = sys.desc.arena_offset;
            return true;
        }

        // Slow path (amortized growth): need wasm_system_bind to move the arena.
        if (sys.dynamic_data_off == 0u || required_data_bytes > sys.dynamic_data_cap) {
            if (sys.bind_fn == nullptr) {
                if (should_log_fault(sys.arena_faults)) {
                    SKOLLA_LOG_ERROR("wasm: system '%s' static arena (%u B) too small for %u B and "
                                   "no wasm_system_bind",
                                   sys.skolla.name.c_str(), sys.desc.arena_size,
                                   required_data_bytes);
                }
                return false;
            }
            if (!reserve_region(sys, required_data_bytes)) {
                return false;
            }
        }

        if (!sys.dynamic_bound) {
            uint32_t bind_argv[1] = {sys.dynamic_ctx_off};
            if (!sys.call(sys.bind_fn, 1u, bind_argv)) {
                if (!sys.disabled && should_log_fault(sys.arena_faults)) {
                    const char* exc = wasm_runtime_get_exception(sys.inst);
                    SKOLLA_LOG_ERROR("wasm: '%s' wasm_system_bind(%u) trapped: %s",
                                   sys.skolla.name.c_str(), sys.dynamic_ctx_off,
                                   exc != nullptr ? exc : "unknown");
                }
                wasm_runtime_clear_exception(sys.inst);
                return false;
            }
            sys.dynamic_bound = true;
        }

        out_ctx_off = sys.dynamic_ctx_off;
        out_data_off = sys.dynamic_data_off;
        return true;
    }

    void collect_matching_entities(const ComponentPools& pools, uint32_t gather_mask,
                                   uint32_t script_kind) {
        entity_scratch.clear();

        const entt::sparse_set* required[5] = {};
        size_t required_count = 0u;
        const auto require = [&](uint32_t bit, const entt::sparse_set& pool) {
            if ((gather_mask & bit) != 0u) {
                required[required_count++] = &pool;
            }
        };
        require(SKOLLA_WASM_COMP_SCRIPT_DATA, pools.script);
        require(SKOLLA_WASM_COMP_PHYSICS_BODY, pools.body);
        require(SKOLLA_WASM_COMP_RENDERABLE, pools.renderable);
        require(SKOLLA_WASM_COMP_LOCAL_TRANSFORM, pools.local);
        require(SKOLLA_WASM_COMP_WORLD_TRANSFORM, pools.world);
        if (required_count == 0u) {
            return;
        }

        // Drive the scan from the smallest required storage.
        const entt::sparse_set* driver = required[0];
        for (size_t i = 1u; i < required_count; ++i) {
            if (required[i]->size() < driver->size()) {
                driver = required[i];
            }
        }

        const bool filter_kind =
            script_kind != 0u && (gather_mask & SKOLLA_WASM_COMP_SCRIPT_DATA) != 0u;
        for (const entt::entity e : *driver) {
            bool match = true;
            for (size_t i = 0u; match && i < required_count; ++i) {
                match = required[i] == driver || required[i]->contains(e);
            }
            if (match && (!filter_kind || pools.script.get(e).kind == script_kind)) {
                entity_scratch.push_back(e);
            }
        }
    }

    bool read_arena_slice(const uint8_t* str_arena, uint32_t str_arena_cap, uint32_t off,
                          uint32_t len, std::string& out) const {
        if (len == 0u) {
            out.clear();
            return true;
        }
        if (str_arena == nullptr || off > str_arena_cap || len > str_arena_cap - off) {
            return false;
        }
        const char* start = reinterpret_cast<const char*>(str_arena + off);
        if (std::memchr(start, '\0', len) != nullptr) {
            return false;
        }
        out.assign(start, len);
        return true;
    }

    void execute_command(SkollaEngine& engine, const SkollaWasmCommand& cmd, const uint8_t* str_arena,
                         uint32_t str_arena_cap, entt::entity& last_spawned) {
        entt::registry& reg = engine.registry();

        switch (static_cast<SkollaWasmCommandType>(cmd.type)) {
        case SKOLLA_WASM_CMD_NONE:
            return;

        case SKOLLA_WASM_CMD_SPAWN_ENTITY: {
            math::TRS trs{};
            trs.position = {cmd.f[0], cmd.f[1], cmd.f[2]};
            trs.rotation = {cmd.f[3], cmd.f[4], cmd.f[5], cmd.f[6]};
            trs.scale = {cmd.f[7], cmd.f[8], cmd.f[9]};
            if (!math::is_finite(trs)) {
                SKOLLA_LOG_WARN("wasm cmd SPAWN_ENTITY: rejected non-finite TRS");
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
            last_spawned = e;
            ++stats.commands_executed;
            return;
        }

        case SKOLLA_WASM_CMD_DESTROY_ENTITY: {
            const auto e = static_cast<entt::entity>(cmd.entity_id);
            if (!reg.valid(e)) {
                SKOLLA_LOG_WARN("wasm cmd DESTROY_ENTITY: invalid entity %u", cmd.entity_id);
                return;
            }
            engine.destroy_entity(e);
            ++stats.commands_executed;
            return;
        }

        case SKOLLA_WASM_CMD_APPLY_IMPULSE: {
            const auto e = static_cast<entt::entity>(cmd.entity_id);
            const math::Vec3 imp{cmd.f[0], cmd.f[1], cmd.f[2]};
            if (!reg.valid(e) || !math::is_finite(imp)) {
                return;
            }
            engine.apply_impulse(e, imp);
            ++stats.commands_executed;
            return;
        }

        case SKOLLA_WASM_CMD_APPLY_FORCE: {
            const auto e = static_cast<entt::entity>(cmd.entity_id);
            const math::Vec3 force{cmd.f[0], cmd.f[1], cmd.f[2]};
            if (!reg.valid(e) || !math::is_finite(force)) {
                return;
            }
            engine.apply_force(e, force);
            ++stats.commands_executed;
            return;
        }

        case SKOLLA_WASM_CMD_SET_LINEAR_VELOCITY: {
            const auto e = static_cast<entt::entity>(cmd.entity_id);
            const math::Vec3 vel{cmd.f[0], cmd.f[1], cmd.f[2]};
            if (!reg.valid(e) || !math::is_finite(vel)) {
                return;
            }
            engine.set_linear_velocity(e, vel);
            ++stats.commands_executed;
            return;
        }

        case SKOLLA_WASM_CMD_TELEPORT: {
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

        case SKOLLA_WASM_CMD_EMIT_HAPTIC: {
            if (cmd.u1 > static_cast<uint32_t>(SKOLLA_HAPTIC_BOTH)) {
                SKOLLA_LOG_WARN("wasm cmd EMIT_HAPTIC: invalid slot %u", cmd.u1);
                return;
            }
            engine.emit_haptic(cmd.u0, static_cast<SkollaHapticSlot>(cmd.u1), cmd.f[0], cmd.u2);
            ++stats.commands_executed;
            return;
        }

        case SKOLLA_WASM_CMD_SET_GRAVITY: {
            const math::Vec3 g{cmd.f[0], cmd.f[1], cmd.f[2]};
            if (!math::is_finite(g)) {
                return;
            }
            engine.set_gravity(g);
            ++stats.commands_executed;
            return;
        }

        case SKOLLA_WASM_CMD_REGISTER_ASSET: {
            if (str_arena == nullptr || cmd.u2 == 0u || cmd.u1 > str_arena_cap ||
                cmd.u2 > str_arena_cap - cmd.u1) {
                SKOLLA_LOG_WARN("wasm cmd REGISTER_ASSET: string slice [%u, +%u) out of bounds",
                              cmd.u1, cmd.u2);
                return;
            }
            const char* start = reinterpret_cast<const char*>(str_arena + cmd.u1);
            if (std::memchr(start, '\0', cmd.u2) != nullptr) {
                SKOLLA_LOG_WARN("wasm cmd REGISTER_ASSET: embedded NUL byte rejected");
                return;
            }
            asset_uri_scratch.assign(start, cmd.u2);
            engine.register_asset(cmd.u0, asset_uri_scratch);
            ++stats.commands_executed;
            return;
        }

        case SKOLLA_WASM_CMD_UNREGISTER_ASSET:
            engine.unregister_asset(cmd.u0);
            ++stats.commands_executed;
            return;

        case SKOLLA_WASM_CMD_ATTACH_CHILD: {
            const auto parent = static_cast<entt::entity>(cmd.entity_id);
            const auto child = static_cast<entt::entity>(cmd.u0);
            if (engine.attach(parent, child)) {
                ++stats.commands_executed;
            }
            return;
        }

        case SKOLLA_WASM_CMD_DETACH_CHILD: {
            const auto child = static_cast<entt::entity>(cmd.entity_id);
            if (reg.valid(child)) {
                engine.detach(child);
                ++stats.commands_executed;
            }
            return;
        }

        case SKOLLA_WASM_CMD_SET_CAMERA: {
            SkollaCameraState cam{};
            cam.px = cmd.f[0];
            cam.py = cmd.f[1];
            cam.pz = cmd.f[2];
            cam.qx = cmd.f[3];
            cam.qy = cmd.f[4];
            cam.qz = cmd.f[5];
            cam.qw = cmd.f[6];
            cam.flags = cmd.u0 | static_cast<uint32_t>(SKOLLA_CAMERA_ACTIVE);
            if ((cam.flags & static_cast<uint32_t>(SKOLLA_CAMERA_ORTHOGRAPHIC)) != 0u) {
                cam.ortho_size = cmd.f[7] > 0.0f ? cmd.f[7] : 10.0f;
                cam.fov_y_deg = 60.0f;
            } else {
                cam.fov_y_deg = cmd.f[7] > 0.0f ? cmd.f[7] : 60.0f;
                cam.ortho_size = 10.0f;
            }
            cam.near_plane = cmd.f[8] > 0.0f ? cmd.f[8] : 0.1f;
            cam.far_plane = cmd.f[9] > cam.near_plane ? cmd.f[9] : 500.0f;
            engine.set_camera(cam);
            ++stats.commands_executed;
            return;
        }

        case SKOLLA_WASM_CMD_SET_TIME_SCALE: {
            engine.set_time_scale(cmd.f[0]);
            ++stats.commands_executed;
            return;
        }

        case SKOLLA_WASM_CMD_AUDIO_PLAY: {
            if (cmd.u2 > static_cast<uint32_t>(SKOLLA_AUDIO_BUS_UI)) {
                SKOLLA_LOG_WARN("wasm cmd AUDIO_PLAY: invalid bus %u", cmd.u2);
                return;
            }
            const float vol = std::isfinite(cmd.f[0]) ? cmd.f[0] : 1.0f;
            const float pitch = (std::isfinite(cmd.f[1]) && cmd.f[1] > 0.0f) ? cmd.f[1] : 1.0f;
            engine.play_audio(cmd.u0, cmd.u1, static_cast<SkollaAudioBus>(cmd.u2), cmd.u3, vol,
                              pitch);
            ++stats.commands_executed;
            return;
        }

        case SKOLLA_WASM_CMD_AUDIO_CONTROL: {
            if (cmd.u1 > static_cast<uint32_t>(SKOLLA_AUDIO_RESUME_BUS)) {
                SKOLLA_LOG_WARN("wasm cmd AUDIO_CONTROL: invalid action %u", cmd.u1);
                return;
            }
            engine.control_audio(cmd.u0, static_cast<SkollaAudioControlAction>(cmd.u1), cmd.f[0]);
            ++stats.commands_executed;
            return;
        }

        case SKOLLA_WASM_CMD_AUDIO_BUS_VOLUME: {
            if (cmd.u0 > static_cast<uint32_t>(SKOLLA_AUDIO_BUS_UI)) {
                SKOLLA_LOG_WARN("wasm cmd AUDIO_BUS_VOLUME: invalid bus %u", cmd.u0);
                return;
            }
            engine.set_audio_bus_volume(static_cast<SkollaAudioBus>(cmd.u0), cmd.f[0], cmd.u1 != 0u);
            ++stats.commands_executed;
            return;
        }

        case SKOLLA_WASM_CMD_HOST_ACTION: {
            if (cmd.u0 != static_cast<uint32_t>(SKOLLA_HOST_ACTION_QUIT) &&
                cmd.u0 != static_cast<uint32_t>(SKOLLA_HOST_ACTION_RELOAD)) {
                SKOLLA_LOG_WARN("wasm cmd HOST_ACTION: invalid action %u", cmd.u0);
                return;
            }
            engine.emit_host_action(static_cast<SkollaHostAction>(cmd.u0));
            ++stats.commands_executed;
            return;
        }

        case SKOLLA_WASM_CMD_UI_SET_TEXT: {
            std::string id;
            std::string text;
            if (cmd.u1 == 0u || !read_arena_slice(str_arena, str_arena_cap, cmd.u0, cmd.u1, id) ||
                !read_arena_slice(str_arena, str_arena_cap, cmd.u2, cmd.u3, text)) {
                SKOLLA_LOG_WARN("wasm cmd UI_SET_TEXT: invalid string slice");
                return;
            }
            (void)engine.set_ui_element_text(id, text);
            ++stats.commands_executed;
            return;
        }

        case SKOLLA_WASM_CMD_UI_SET_PROPERTY: {
            const uint32_t prop_len = cmd.u3 & 0xFFFFu;
            const uint32_t val_len = cmd.u3 >> 16u;
            std::string id;
            std::string prop;
            std::string val;
            if (cmd.u1 == 0u || prop_len == 0u ||
                !read_arena_slice(str_arena, str_arena_cap, cmd.u0, cmd.u1, id) ||
                !read_arena_slice(str_arena, str_arena_cap, cmd.u2, prop_len, prop) ||
                !read_arena_slice(str_arena, str_arena_cap, cmd.u2 + prop_len, val_len, val)) {
                SKOLLA_LOG_WARN("wasm cmd UI_SET_PROPERTY: invalid string slice");
                return;
            }
            (void)engine.set_ui_element_property(id, prop, val);
            ++stats.commands_executed;
            return;
        }

        case SKOLLA_WASM_CMD_UI_SET_CLASS: {
            const uint32_t cls_len = cmd.u3 & 0xFFFFu;
            const bool active = (cmd.u3 >> 16u) != 0u;
            std::string id;
            std::string cls;
            if (cmd.u1 == 0u || cls_len == 0u ||
                !read_arena_slice(str_arena, str_arena_cap, cmd.u0, cmd.u1, id) ||
                !read_arena_slice(str_arena, str_arena_cap, cmd.u2, cls_len, cls)) {
                SKOLLA_LOG_WARN("wasm cmd UI_SET_CLASS: invalid string slice");
                return;
            }
            (void)engine.set_ui_element_class(id, cls, active);
            ++stats.commands_executed;
            return;
        }

        case SKOLLA_WASM_CMD_UI_SET_VALUE: {
            std::string id;
            std::string val;
            if (cmd.u1 == 0u || !read_arena_slice(str_arena, str_arena_cap, cmd.u0, cmd.u1, id) ||
                !read_arena_slice(str_arena, str_arena_cap, cmd.u2, cmd.u3, val)) {
                SKOLLA_LOG_WARN("wasm cmd UI_SET_VALUE: invalid string slice");
                return;
            }
            (void)engine.set_ui_input_value(id, val);
            ++stats.commands_executed;
            return;
        }

        case SKOLLA_WASM_CMD_UI_FOCUS: {
            if (cmd.u1 == 0u) {
                engine.blur_ui_focus();
            } else {
                std::string id;
                if (!read_arena_slice(str_arena, str_arena_cap, cmd.u0, cmd.u1, id)) {
                    SKOLLA_LOG_WARN("wasm cmd UI_FOCUS: invalid string slice");
                    return;
                }
                (void)engine.focus_ui_element(id);
            }
            ++stats.commands_executed;
            return;
        }

        case SKOLLA_WASM_CMD_SET_SCRIPT_DATA: {
            const entt::entity target =
                (cmd.entity_id == 0u) ? last_spawned : static_cast<entt::entity>(cmd.entity_id);
            if (!reg.valid(target)) {
                return;
            }
            auto& sd = reg.get_or_emplace<ScriptData>(target);
            sd.u0 = cmd.u0;
            sd.u1 = cmd.u1;
            for (int k = 0; k < 10; ++k) {
                sd.f[k] = std::isfinite(cmd.f[k]) ? cmd.f[k] : 0.0f;
            }
            if (cmd.u2 != 0u) {
                if (auto* r = reg.try_get<Renderable>(target)) {
                    r->tint_rgba = cmd.u2;
                }
            }
            ++stats.commands_executed;
            return;
        }

        case SKOLLA_WASM_CMD_ADD_RIGID_BODY: {
            const entt::entity target =
                (cmd.entity_id == 0u) ? last_spawned : static_cast<entt::entity>(cmd.entity_id);
            if (!reg.valid(target) || cmd.u0 > static_cast<uint32_t>(BodyMotionType::Dynamic) ||
                cmd.u1 > static_cast<uint32_t>(ColliderShapeType::Capsule)) {
                return;
            }
            RigidBody rb{};
            rb.motion_type = static_cast<BodyMotionType>(cmd.u0);
            rb.mass = (std::isfinite(cmd.f[3]) && cmd.f[3] > 0.0f) ? cmd.f[3] : 1.0f;
            rb.linear_damping = (std::isfinite(cmd.f[6]) && cmd.f[6] >= 0.0f) ? cmd.f[6] : 0.05f;
            if ((cmd.u2 & (1u << 1u)) != 0u) {
                rb.lock_rotation_x = 1u;
                rb.lock_rotation_y = 1u;
                rb.lock_rotation_z = 1u;
            }
            if ((cmd.u2 & (1u << 2u)) != 0u && rb.motion_type == BodyMotionType::Dynamic) {
                rb.continuous_collision = 1u;
            }
            Collider col{};
            col.shape = static_cast<ColliderShapeType>(cmd.u1);
            col.half_extents = {cmd.f[0] > 0.0f ? cmd.f[0] : 0.5f,
                                cmd.f[1] > 0.0f ? cmd.f[1] : 0.5f,
                                cmd.f[2] > 0.0f ? cmd.f[2] : 0.5f};
            col.friction = (std::isfinite(cmd.f[4]) && cmd.f[4] >= 0.0f) ? cmd.f[4] : 0.5f;
            col.restitution =
                (std::isfinite(cmd.f[5]) && cmd.f[5] >= 0.0f && cmd.f[5] <= 1.0f) ? cmd.f[5] : 0.1f;
            col.is_sensor = (cmd.u2 & (1u << 0u)) != 0u ? 1u : 0u;
            if (engine.add_rigid_body(target, rb, col)) {
                ++stats.commands_executed;
            }
            return;
        }

        default:
            SKOLLA_LOG_WARN("wasm cmd: unknown command type %u ignored", cmd.type);
            return;
        }
    }

    void execute_system(LoadedSystem& sys, const ScheduledSystemAccess& access, SkollaEngine& engine,
                        ComponentPools& pools, float dt, float unscaled_dt, float time_scale,
                        uint64_t frame_index, const std::vector<SkollaInputEvent>& inputs,
                        const std::vector<SkollaPoseEvent>& poses,
                        const std::vector<SkollaWasmUiEvent>& ui_events) {
        if (sys.disabled) {
            return;
        }
        entt::registry& reg = engine.registry();

        const uint32_t gather_mask = access.gather_mask;
        const uint32_t scatter_mask = access.scatter_mask;
        const uint32_t flags = sys.skolla.flags;

        collect_matching_entities(pools, gather_mask, sys.skolla.script_kind);
        const uint32_t entity_count = static_cast<uint32_t>(entity_scratch.size());

        // Pure component-transform system with 0 matching entities has nothing to run.
        const bool has_global_io =
            (flags & (SKOLLA_WASM_FLAG_READ_INPUT | SKOLLA_WASM_FLAG_READ_POSES |
                      SKOLLA_WASM_FLAG_EMIT_COMMANDS | SKOLLA_WASM_FLAG_READ_UI_EVENTS)) != 0u;
        if (gather_mask != 0u && entity_count == 0u && !has_global_io) {
            return;
        }

        const uint32_t input_count =
            ((flags & SKOLLA_WASM_FLAG_READ_INPUT) != 0u) ? static_cast<uint32_t>(inputs.size()) : 0u;
        const uint32_t pose_count =
            ((flags & SKOLLA_WASM_FLAG_READ_POSES) != 0u) ? static_cast<uint32_t>(poses.size()) : 0u;
        const uint32_t ui_event_count = ((flags & SKOLLA_WASM_FLAG_READ_UI_EVENTS) != 0u)
                                            ? static_cast<uint32_t>(ui_events.size())
                                            : 0u;

        ArenaLayout layout{};
        if (!compute_arena_layout(entity_count, gather_mask, flags, sys.desc.max_commands,
                                  input_count, pose_count, ui_event_count, layout)) {
            SKOLLA_LOG_ERROR("wasm: '%s' arena byte-size overflow", sys.skolla.name.c_str());
            return;
        }

        uint32_t ctx_off = 0u;
        uint32_t data_base = 0u;
        if (!ensure_arena(sys, layout.total_data_bytes, ctx_off, data_base)) {
            if (sys.disabled) {
                ++stats.budget_exhausted;
            }
            return;
        }

        auto* base_ptr = static_cast<uint8_t*>(wasm_memory_get_base_address(sys.memory));
        const uint64_t mem_bytes =
            wasm_memory_get_cur_page_count(sys.memory) * wasm_memory_get_bytes_per_page(sys.memory);
        if (base_ptr == nullptr ||
            static_cast<uint64_t>(ctx_off) + sizeof(SkollaWasmFrameContext) > mem_bytes ||
            static_cast<uint64_t>(data_base) + layout.total_data_bytes > mem_bytes) {
            SKOLLA_LOG_ERROR("wasm: '%s' arena bounds check failed", sys.skolla.name.c_str());
            return;
        }

        // Build per-frame SkollaWasmFrameContext header in linear memory.
        SkollaWasmFrameContext ctx{};
        ctx.entity_count = entity_count;
        ctx.entity_ids_ptr = (entity_count > 0u) ? (data_base + layout.entity_ids_off) : 0u;
        ctx.local_transforms_ptr =
            (entity_count > 0u && (gather_mask & SKOLLA_WASM_COMP_LOCAL_TRANSFORM) != 0u)
                ? (data_base + layout.local_transforms_off)
                : 0u;
        ctx.world_transforms_ptr =
            (entity_count > 0u && (gather_mask & SKOLLA_WASM_COMP_WORLD_TRANSFORM) != 0u)
                ? (data_base + layout.world_transforms_off)
                : 0u;
        ctx.renderables_ptr = (entity_count > 0u && (gather_mask & SKOLLA_WASM_COMP_RENDERABLE) != 0u)
                                  ? (data_base + layout.renderables_off)
                                  : 0u;
        ctx.physics_bodies_ptr =
            (entity_count > 0u && (gather_mask & SKOLLA_WASM_COMP_PHYSICS_BODY) != 0u)
                ? (data_base + layout.physics_bodies_off)
                : 0u;
        ctx.script_data_ptr =
            (entity_count > 0u && (gather_mask & SKOLLA_WASM_COMP_SCRIPT_DATA) != 0u)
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
        ctx.unscaled_delta_time = unscaled_dt;
        ctx.time_scale = time_scale;
        ctx.ui_events_ptr = (ui_event_count > 0u) ? (data_base + layout.ui_events_off) : 0u;
        ctx.ui_event_count = ui_event_count;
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
                    reinterpret_cast<SkollaWasmTransform*>(base_ptr + ctx.local_transforms_ptr);
                for (uint32_t i = 0u; i < entity_count; ++i) {
                    const auto& lt = pools.local.get(entity_scratch[i]);
                    std::memcpy(&dst[i], &lt.trs, sizeof(SkollaWasmTransform));
                }
                gathered_bytes += static_cast<uint64_t>(entity_count) * sizeof(SkollaWasmTransform);
            }
            if (ctx.world_transforms_ptr != 0u) {
                auto* dst =
                    reinterpret_cast<SkollaWasmTransform*>(base_ptr + ctx.world_transforms_ptr);
                for (uint32_t i = 0u; i < entity_count; ++i) {
                    const auto& wt = pools.world.get(entity_scratch[i]);
                    std::memcpy(&dst[i], &wt.trs, sizeof(SkollaWasmTransform));
                }
                gathered_bytes += static_cast<uint64_t>(entity_count) * sizeof(SkollaWasmTransform);
            }
            if (ctx.renderables_ptr != 0u) {
                auto* dst = reinterpret_cast<SkollaWasmRenderable*>(base_ptr + ctx.renderables_ptr);
                for (uint32_t i = 0u; i < entity_count; ++i) {
                    const auto& r = pools.renderable.get(entity_scratch[i]);
                    std::memcpy(&dst[i], &r, sizeof(SkollaWasmRenderable));
                }
                gathered_bytes += static_cast<uint64_t>(entity_count) * sizeof(SkollaWasmRenderable);
            }
            if (ctx.physics_bodies_ptr != 0u) {
                auto* dst =
                    reinterpret_cast<SkollaWasmPhysicsBody*>(base_ptr + ctx.physics_bodies_ptr);
                for (uint32_t i = 0u; i < entity_count; ++i) {
                    const auto& rb = pools.body.get(entity_scratch[i]);
                    dst[i].vx = rb.linear_velocity.x;
                    dst[i].vy = rb.linear_velocity.y;
                    dst[i].vz = rb.linear_velocity.z;
                    dst[i].wx = rb.angular_velocity.x;
                    dst[i].wy = rb.angular_velocity.y;
                    dst[i].wz = rb.angular_velocity.z;
                    dst[i].mass = rb.mass;
                    dst[i].motion_type = static_cast<uint32_t>(rb.motion_type);
                }
                gathered_bytes += static_cast<uint64_t>(entity_count) * sizeof(SkollaWasmPhysicsBody);
            }
            if (ctx.script_data_ptr != 0u) {
                auto* dst = reinterpret_cast<SkollaWasmScriptData*>(base_ptr + ctx.script_data_ptr);
                for (uint32_t i = 0u; i < entity_count; ++i) {
                    const auto& sd = pools.script.get(entity_scratch[i]);
                    std::memcpy(&dst[i], &sd, sizeof(SkollaWasmScriptData));
                }
                gathered_bytes += static_cast<uint64_t>(entity_count) * sizeof(SkollaWasmScriptData);
            }
        }

        if (input_count > 0u) {
            const size_t bytes = static_cast<size_t>(input_count) * sizeof(SkollaInputEvent);
            std::memcpy(base_ptr + ctx.input_events_ptr, inputs.data(), bytes);
            gathered_bytes += bytes;
        }
        if (pose_count > 0u) {
            const size_t bytes = static_cast<size_t>(pose_count) * sizeof(SkollaPoseEvent);
            std::memcpy(base_ptr + ctx.pose_events_ptr, poses.data(), bytes);
            gathered_bytes += bytes;
        }
        if (ui_event_count > 0u) {
            const size_t bytes = static_cast<size_t>(ui_event_count) * sizeof(SkollaWasmUiEvent);
            std::memcpy(base_ptr + ctx.ui_events_ptr, ui_events.data(), bytes);
            gathered_bytes += bytes;
        }
        stats.bytes_gathered += gathered_bytes;

        // -----------------------------------------------------------------
        // 2) SINGLE CALL: wasm_system_update(dt, entity_count)
        // -----------------------------------------------------------------
        uint32_t argv[2] = {float_to_u32_bits(dt), entity_count};
        const bool ok = sys.call(sys.update_fn, 2u, argv);
        ++stats.update_calls;
        stats.entities_processed += entity_count;

        if (!ok) {
            if (sys.disabled) {
                ++stats.budget_exhausted;
                return;
            }
            if (should_log_fault(sys.trap_faults)) {
                const char* exc = wasm_runtime_get_exception(sys.inst);
                SKOLLA_LOG_ERROR("wasm: system '%s' trapped during update (scatter & commands "
                               "skipped, occurrence %llu): %s",
                               sys.skolla.name.c_str(),
                               static_cast<unsigned long long>(sys.trap_faults),
                               exc != nullptr ? exc : "unknown trap");
            }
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
            static_cast<uint64_t>(ctx_off) + sizeof(SkollaWasmFrameContext) > post_mem_bytes ||
            static_cast<uint64_t>(data_base) + layout.total_data_bytes > post_mem_bytes) {
            SKOLLA_LOG_ERROR("wasm: '%s' linear memory invalid after update", sys.skolla.name.c_str());
            return;
        }

        // -----------------------------------------------------------------
        // 3) BULK SCATTER: WASM linear memory -> EnTT (write_mask ONLY!)
        // -----------------------------------------------------------------
        uint64_t scattered_bytes = 0u;
        uint32_t rejected = 0u; // non-finite records left unapplied
        if (entity_count > 0u && scatter_mask != 0u) {
            if ((scatter_mask & SKOLLA_WASM_COMP_LOCAL_TRANSFORM) != 0u &&
                ctx.local_transforms_ptr != 0u) {
                const auto* src =
                    reinterpret_cast<const SkollaWasmTransform*>(base_ptr + ctx.local_transforms_ptr);
                for (uint32_t i = 0u; i < entity_count; ++i) {
                    const entt::entity e = entity_scratch[i];
                    auto& lt = pools.local.get(e);
                    // Untouched records must be skipped before normalizing:
                    // that alone can flip a bit, teleporting the body.
                    if (std::memcmp(&src[i], &lt.trs, sizeof(SkollaWasmTransform)) == 0) {
                        continue;
                    }
                    math::TRS trs{};
                    trs.position = {src[i].px, src[i].py, src[i].pz};
                    trs.rotation = {src[i].qx, src[i].qy, src[i].qz, src[i].qw};
                    trs.scale = {src[i].sx, src[i].sy, src[i].sz};
                    if (!math::is_finite(trs)) {
                        ++rejected;
                        continue;
                    }
                    trs.rotation = math::quat_normalize(trs.rotation);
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
                scattered_bytes += static_cast<uint64_t>(entity_count) * sizeof(SkollaWasmTransform);
            }

            if ((scatter_mask & SKOLLA_WASM_COMP_RENDERABLE) != 0u && ctx.renderables_ptr != 0u) {
                const auto* src =
                    reinterpret_cast<const SkollaWasmRenderable*>(base_ptr + ctx.renderables_ptr);
                for (uint32_t i = 0u; i < entity_count; ++i) {
                    std::memcpy(static_cast<void*>(&pools.renderable.get(entity_scratch[i])), &src[i],
                                sizeof(SkollaWasmRenderable));
                }
                scattered_bytes += static_cast<uint64_t>(entity_count) * sizeof(SkollaWasmRenderable);
            }

            if ((scatter_mask & SKOLLA_WASM_COMP_PHYSICS_BODY) != 0u &&
                ctx.physics_bodies_ptr != 0u) {
                const auto* src =
                    reinterpret_cast<const SkollaWasmPhysicsBody*>(base_ptr + ctx.physics_bodies_ptr);
                for (uint32_t i = 0u; i < entity_count; ++i) {
                    const math::Vec3 lin{src[i].vx, src[i].vy, src[i].vz};
                    const math::Vec3 ang{src[i].wx, src[i].wy, src[i].wz};
                    if (!math::is_finite(lin) || !math::is_finite(ang)) {
                        ++rejected;
                        continue;
                    }
                    const entt::entity e = entity_scratch[i];
                    const auto& rb = pools.body.get(e);
                    if (!math::same_bits(rb.linear_velocity, lin)) {
                        engine.set_linear_velocity(e, lin);
                    }
                    if (!math::same_bits(rb.angular_velocity, ang)) {
                        engine.set_angular_velocity(e, ang);
                    }
                }
                scattered_bytes +=
                    static_cast<uint64_t>(entity_count) * sizeof(SkollaWasmPhysicsBody);
            }

            if ((scatter_mask & SKOLLA_WASM_COMP_SCRIPT_DATA) != 0u && ctx.script_data_ptr != 0u) {
                const auto* src =
                    reinterpret_cast<const SkollaWasmScriptData*>(base_ptr + ctx.script_data_ptr);
                for (uint32_t i = 0u; i < entity_count; ++i) {
                    std::memcpy(static_cast<void*>(&pools.script.get(entity_scratch[i])), &src[i],
                                sizeof(SkollaWasmScriptData));
                }
                scattered_bytes += static_cast<uint64_t>(entity_count) * sizeof(SkollaWasmScriptData);
            }
        }
        if (rejected > 0u && should_log_fault(sys.data_faults)) {
            SKOLLA_LOG_WARN("wasm: '%s' wrote %u non-finite records; they were not applied",
                          sys.skolla.name.c_str(), rejected);
        }
        stats.bytes_scattered += scattered_bytes;

        // -----------------------------------------------------------------
        // 4) BULK COMMAND READ-BACK (deferred execution after scatter)
        // -----------------------------------------------------------------
        if (ctx.commands_ptr != 0u && ctx.command_capacity > 0u) {
            SkollaWasmFrameContext post_ctx{};
            std::memcpy(&post_ctx, base_ptr + ctx_off, sizeof(post_ctx));
            uint32_t cmd_count = post_ctx.command_count;
            if (cmd_count > ctx.command_capacity) {
                SKOLLA_LOG_WARN("wasm: '%s' reported command_count=%u > capacity=%u; clamping",
                              sys.skolla.name.c_str(), cmd_count, ctx.command_capacity);
                cmd_count = ctx.command_capacity;
            }
            if (cmd_count > 0u) {
                command_scratch.resize(cmd_count);
                std::memcpy(command_scratch.data(), base_ptr + ctx.commands_ptr,
                            static_cast<size_t>(cmd_count) * sizeof(SkollaWasmCommand));
                const uint8_t* str_arena =
                    (ctx.string_arena_ptr != 0u) ? (base_ptr + ctx.string_arena_ptr) : nullptr;
                entt::entity last_spawned = entt::null;
                for (uint32_t i = 0u; i < cmd_count; ++i) {
                    execute_command(engine, command_scratch[i], str_arena,
                                    ctx.string_arena_capacity, last_spawned);
                }
            }
        }
    }

    void execute_stage(bool fixed_step, SkollaEngine& engine, float dt, float unscaled_dt,
                       float time_scale, uint64_t frame_index,
                       const std::vector<SkollaInputEvent>& inputs,
                       const std::vector<SkollaPoseEvent>& poses,
                       const std::vector<SkollaWasmUiEvent>& ui_events) {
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
        ComponentPools pools(engine.registry());
        for (const ScheduledSystemAccess& access : sched.access_table) {
            const uint32_t global_idx = stage_map[access.system_index];
            execute_system(*systems[global_idx], access, engine, pools, dt, unscaled_dt, time_scale,
                           frame_index, inputs, poses, ui_events);
        }
    }
#else
    // Stub implementation for platforms without WAMR (e.g. Emscripten/WebGL).
    WasmRuntimeStats stats{};
    explicit Impl(bool) {}
    void clear() {}
    bool load_system_bytes(const uint8_t*, size_t, const WasmSystemConfig&) {
        SKOLLA_LOG_ERROR("wasm: WAMR runtime is disabled on this build target");
        return false;
    }
    bool load_system_file(const std::string&, const WasmSystemConfig&) {
        SKOLLA_LOG_ERROR("wasm: WAMR runtime is disabled on this build target");
        return false;
    }
    bool unload_system(std::string_view) { return false; }
    bool adopt(Impl&, const std::string&) { return true; } // nothing can be loaded
    bool rebuild_schedule(const std::string&) { return true; }
    void execute_stage(bool, SkollaEngine&, float, float, float, uint64_t,
                       const std::vector<SkollaInputEvent>&, const std::vector<SkollaPoseEvent>&,
                       const std::vector<SkollaWasmUiEvent>&) {}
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

bool WasmRuntime::adopt(WasmRuntime& staged, const std::string& baked_graph_path) {
    return impl_->adopt(*staged.impl_, baked_graph_path);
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

void WasmRuntime::execute_variable_systems(SkollaEngine& engine, float dt, float unscaled_dt,
                                           float time_scale, uint64_t frame_index,
                                           const std::vector<SkollaInputEvent>& inputs,
                                           const std::vector<SkollaPoseEvent>& poses,
                                           const std::vector<SkollaWasmUiEvent>& ui_events) {
    impl_->execute_stage(false, engine, dt, unscaled_dt, time_scale, frame_index, inputs, poses,
                         ui_events);
}

void WasmRuntime::execute_fixed_systems(SkollaEngine& engine, float fixed_dt, float time_scale,
                                        uint64_t frame_index,
                                        const std::vector<SkollaInputEvent>& inputs,
                                        const std::vector<SkollaPoseEvent>& poses,
                                        const std::vector<SkollaWasmUiEvent>& ui_events) {
    impl_->execute_stage(true, engine, fixed_dt, fixed_dt, time_scale, frame_index, inputs, poses,
                         ui_events);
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
#if SKOLLA_ENABLE_WASM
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
#if SKOLLA_ENABLE_WASM
    for (const auto& s : impl_->systems) {
        const bool is_fixed = (s->skolla.flags & SKOLLA_WASM_FLAG_FIXED_STEP) != 0u;
        if (is_fixed == fixed_step) {
            out.push_back(s->skolla);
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

} // namespace skolla::wasm
