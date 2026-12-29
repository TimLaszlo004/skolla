/**
 * @file dependency_graph.h
 * @brief Component-dependency graph builder, baked optimization schedule
 *        loader/validator, and offline serializer for WASM gameplay systems.
 *
 * Dual Execution Mode contract (plan sections 1.2 & 7):
 *  - Compiled Mode (or whenever a precalculated `skolla_systems.graph` table is
 *    supplied): loads the baked wave schedule directly after validating that
 *    its system set, read/write masks, conflict-free waves, and explicit
 *    ordering constraints match the loaded WASM modules.
 *  - Interpreted Mode / Runtime Fallback: when baked metadata is absent or
 *    stale, constructs the DAG at load time from each system's declared
 *    read/write component masks and explicit `run_after`/`run_before` rules,
 *    resolves R/W and W/W hazards deterministically without introducing
 *    spurious cycles, and produces conflict-free execution waves.
 */

#ifndef SKOLLA_ENGINE_WASM_DEPENDENCY_GRAPH_H
#define SKOLLA_ENGINE_WASM_DEPENDENCY_GRAPH_H

#include <cstdint>
#include <string>
#include <vector>

namespace skolla::wasm {

/** @brief Declared component access & ordering metadata for one WASM system. */
struct SystemNodeMetadata {
    std::string              name;
    uint32_t                 read_mask{0u};
    uint32_t                 write_mask{0u};
    uint32_t                 flags{0u};
    uint32_t                 script_kind{0u};
    int32_t                  priority{0};
    std::vector<std::string> run_after;
    std::vector<std::string> run_before;
};

/** @brief One conflict-free wave of system indices into the input vector. */
struct ScheduleWave {
    std::vector<uint32_t> system_indices;
};

/** @brief Effective gather/scatter masks derived for a scheduled system. */
struct ScheduledSystemAccess {
    uint32_t system_index{0u};
    uint32_t wave_index{0u};
    uint32_t gather_mask{0u};  /**< read_mask | write_mask (EnTT -> WASM). */
    uint32_t scatter_mask{0u}; /**< write_mask only (WASM -> EnTT). */
};

/** @brief Provenance of the active ExecutionSchedule. */
enum class ScheduleSource : uint8_t {
    RuntimeFallback = 0, /**< Computed at runtime from component masks & constraints. */
    Baked           = 1  /**< Loaded & verified from precalculated optimization table. */
};

/** @brief Complete validated execution plan for a set of WASM systems. */
struct ExecutionSchedule {
    ScheduleSource                     source{ScheduleSource::RuntimeFallback};
    std::vector<ScheduleWave>          waves;
    std::vector<uint32_t>              execution_order;
    std::vector<ScheduledSystemAccess> access_table; /**< Indexed by execution_order position. */
};

/**
 * @brief Returns true if two systems have a data/command hazard and therefore
 *        cannot execute in the same wave.
 */
[[nodiscard]] bool systems_conflict(const SystemNodeMetadata& a,
                                    const SystemNodeMetadata& b) noexcept;

/**
 * @brief Runtime fallback: builds a deterministic, cycle-checked, wave-grouped
 *        execution schedule from system component masks and explicit constraints.
 *
 * @param systems      Input system metadata list.
 * @param out_schedule Populated on success (unchanged on failure).
 * @param out_error    Optional human-readable diagnostic on failure.
 * @return true on success, false on duplicate names, unknown dependencies, or cycles.
 */
[[nodiscard]] bool build_runtime_schedule(const std::vector<SystemNodeMetadata>& systems,
                                          ExecutionSchedule& out_schedule,
                                          std::string* out_error = nullptr);

/**
 * @brief Loads and strictly validates a precalculated `skolla_systems.graph`
 *        optimization table against the loaded systems.
 *
 * Validates graph version, exact 1:1 system set, read/write mask parity,
 * intra-wave conflict freedom, and explicit `run_after`/`run_before` ordering.
 *
 * A graph file holds `wave` lines (variable stage) and `fixed_wave` lines
 * (fixed stage); `fixed_waves` selects which of the two `systems` belong to.
 *
 * @return true if the baked file exists and passes every invariant; false
 *         otherwise (caller should fall back to build_runtime_schedule()).
 */
[[nodiscard]] bool load_baked_schedule(const std::string& path,
                                       const std::vector<SystemNodeMetadata>& systems,
                                       ExecutionSchedule& out_schedule,
                                       std::string* out_error = nullptr,
                                       bool fixed_waves = false);

/** @brief True if the graph file has at least one `fixed_wave` line. */
[[nodiscard]] bool graph_has_fixed_waves(const std::string& path);

/**
 * @brief Loads baked metadata from `baked_path` when non-empty and valid,
 *        automatically falling back to build_runtime_schedule() otherwise.
 */
[[nodiscard]] bool load_or_build_schedule(const std::string& baked_path,
                                          const std::vector<SystemNodeMetadata>& systems,
                                          ExecutionSchedule& out_schedule,
                                          std::string* out_error = nullptr,
                                          bool fixed_waves = false);

/**
 * @brief Serializes a validated ExecutionSchedule into the canonical
 *        `skolla_systems.graph` plain-text format for Compiled Mode baking.
 */
[[nodiscard]] std::string serialize_schedule(const ExecutionSchedule& schedule,
                                             const std::vector<SystemNodeMetadata>& systems);

/** @brief Like serialize_schedule(), for a project's variable and fixed stages. */
[[nodiscard]] std::string serialize_schedules(
    const ExecutionSchedule& variable, const std::vector<SystemNodeMetadata>& variable_systems,
    const ExecutionSchedule& fixed, const std::vector<SystemNodeMetadata>& fixed_systems);

} // namespace skolla::wasm

#endif /* SKOLLA_ENGINE_WASM_DEPENDENCY_GRAPH_H */
