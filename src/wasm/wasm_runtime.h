/**
 * @file wasm_runtime.h
 * @brief Embedded WAMR WebAssembly runtime host completely encapsulated behind
 *        pImpl, implementing batched linear-memory gather/scatter ECS sync and
 *        single-call `wasm_system_update(dt, entity_count)` execution.
 *
 * ZERO WAMR headers are included here so engine, ECS, physics, and test
 * translation units stay completely decoupled from WAMR internals.
 *
 * Zero-Mistake Zone (plan section 4.4):
 *  - NEVER invokes a WASM host function inside a per-entity loop.
 *  - Gathers matching ECS component slices into WASM linear memory in bulk,
 *    calls `wasm_system_update(dt, entity_count)` ONCE per system, scatters
 *    ONLY `write_mask` components back into EnTT, and bulk-drains deferred
 *    SkollaWasmCommand records.
 */

#ifndef SKOLLA_ENGINE_WASM_RUNTIME_H
#define SKOLLA_ENGINE_WASM_RUNTIME_H

#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

#include "skolla_engine/skolla_input_event.h"
#include "skolla_engine/skolla_pose_event.h"
#include "wasm/dependency_graph.h"
#include "wasm/wasm_abi.h"

namespace skolla {
class SkollaEngine;
}

namespace skolla::wasm {

/** @brief Optional host-side overrides when registering a WASM gameplay system. */
struct WasmSystemConfig {
    std::string              name_override; /**< Non-empty overrides SkollaWasmSystemDesc::name. */
    bool                     override_priority{false};
    int32_t                  priority{0};
    std::vector<std::string> run_after;     /**< Explicit system names that must run before this. */
    std::vector<std::string> run_before;    /**< Explicit system names that must run after this. */
    uint32_t                 stack_size{64u * 1024u};
    uint32_t                 heap_size{0u};
    /**
     * Work one guest call may do before the system is stopped and disabled
     * until reloaded; 0 removes the limit. Deterministic. Counts instructions
     * when interpreted, loop iterations plus function calls when AOT-compiled.
     */
    uint32_t                 instruction_budget{200'000'000u};
};

/** @brief Diagnostic counters and traffic telemetry exposed by WasmRuntime. */
struct WasmRuntimeStats {
    uint32_t systems_loaded{0};
    uint32_t variable_systems{0};
    uint32_t fixed_systems{0};
    bool     variable_schedule_baked{false};
    bool     fixed_schedule_baked{false};
    uint64_t update_calls{0};
    uint64_t entities_processed{0};
    uint64_t commands_executed{0};
    uint64_t traps_caught{0};
    uint64_t budget_exhausted{0}; /**< Systems disabled for exceeding their budget. */
    uint64_t bytes_gathered{0};
    uint64_t bytes_scattered{0};
};

/**
 * @brief Owns loaded WASM/AOT system instances, component-dependency schedules,
 *        and reusable zero-allocation gather/scatter scratch buffers.
 *
 * @note Thread-safety: mutating and execution methods run on the simulation
 *       thread only. Global WAMR runtime initialization is process-wide
 *       ref-counted and thread-safe across multiple SkollaEngine instances.
 */
class WasmRuntime {
public:
    explicit WasmRuntime(bool compiled_mode = false);
    ~WasmRuntime();

    WasmRuntime(const WasmRuntime&) = delete;
    WasmRuntime& operator=(const WasmRuntime&) = delete;

    /**
     * @brief Loads and validates a WASM (.wasm bytecode) or AOT (.aot) system
     *        module from an in-memory byte buffer.
     * @return true on success, false on malformed binary, ABI mismatch, or
     *         duplicate system name.
     */
    bool load_system_bytes(const uint8_t* data, size_t size,
                           const WasmSystemConfig& config = {});

    /**
     * @brief Loads a WASM/AOT system module from disk.
     *
     * In Compiled Mode (`compiled_mode == true`), if `path` ends with `.wasm`
     * and a sibling `.aot` file exists, the pre-compiled `.aot` binary is
     * loaded automatically.
     */
    bool load_system_file(const std::string& path, const WasmSystemConfig& config = {});

    /** @brief Unloads a loaded system by name (invokes optional `wasm_system_shutdown`). */
    bool unload_system(std::string_view name);

    /**
     * @brief Moves the systems of `staged` into this runtime (additive scene
     *        loading). Running systems keep their guest memory. A module already
     *        loaded under the same name is skipped; a different one is rejected.
     * @param baked_graph_path  Schedule table for the union; empty keeps the current one.
     * @return false, with both runtimes unchanged, on a name clash or if the
     *         union cannot be scheduled.
     */
    bool adopt(WasmRuntime& staged, const std::string& baked_graph_path = {});

    /** @brief Unloads all systems and resets active schedules. */
    void clear();

    /**
     * @brief Builds or loads the component-dependency schedules for both
     *        variable-step and fixed-step systems.
     *
     * When `baked_graph_path` is non-empty and valid for the loaded systems,
     * uses the baked optimization schedule; otherwise falls back to the runtime
     * dependency graph builder.
     *
     * @return true if both schedules are valid; false on cyclic or unresolved
     *         explicit dependencies (leaves execution disabled until fixed).
     */
    bool rebuild_schedule(const std::string& baked_graph_path = {});

    /** @brief Executes all scheduled variable-rate WASM systems for one step. */
    void execute_variable_systems(SkollaEngine& engine, float dt, float unscaled_dt,
                                  float time_scale, uint64_t frame_index,
                                  const std::vector<SkollaInputEvent>& inputs,
                                  const std::vector<SkollaPoseEvent>& poses,
                                  const std::vector<SkollaWasmUiEvent>& ui_events);

    /** @brief Executes all scheduled fixed-timestep WASM systems inside a physics tick. */
    void execute_fixed_systems(SkollaEngine& engine, float fixed_dt, float time_scale,
                               uint64_t frame_index,
                               const std::vector<SkollaInputEvent>& inputs,
                               const std::vector<SkollaPoseEvent>& poses,
                               const std::vector<SkollaWasmUiEvent>& ui_events);

    [[nodiscard]] bool has_variable_systems() const noexcept;
    [[nodiscard]] bool has_fixed_systems() const noexcept;
    [[nodiscard]] bool empty() const noexcept;

    /** @brief Returns a copy of the active schedule (variable or fixed stage). */
    [[nodiscard]] ExecutionSchedule active_schedule(bool fixed_step = false) const;

    /** @brief Returns metadata of all systems in the given stage (for offline baking/tests). */
    [[nodiscard]] std::vector<SystemNodeMetadata> stage_metadata(bool fixed_step = false) const;

    /** @brief Returns runtime execution & copy-traffic telemetry. */
    [[nodiscard]] WasmRuntimeStats stats() const noexcept;

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

} // namespace skolla::wasm

#endif /* SKOLLA_ENGINE_WASM_RUNTIME_H */
