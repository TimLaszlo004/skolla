/**
 * @file dependency_graph.cpp
 * @brief Component-dependency graph builder, baked schedule loader/validator,
 *        and serializer implementation.
 */

#include "wasm/dependency_graph.h"

#include <algorithm>
#include <charconv>
#include <filesystem>
#include <fstream>
#include <numeric>
#include <queue>
#include <sstream>
#include <unordered_map>

#include "core/log.h"
#include "wasm/wasm_abi.h"

namespace skolla::wasm {

namespace {

constexpr uint32_t kGraphFormatVersion = 1u;
constexpr const char* kWaveDirective = "wave";
constexpr const char* kFixedWaveDirective = "fixed_wave";

std::ifstream open_utf8(const std::string& path) {
    const std::u8string u8_path(reinterpret_cast<const char8_t*>(path.data()), path.size());
    return std::ifstream{std::filesystem::path{u8_path}};
}

void append_waves(std::ostringstream& oss, const char* directive, const ExecutionSchedule& schedule,
                  const std::vector<SystemNodeMetadata>& systems) {
    for (uint32_t w = 0u; w < static_cast<uint32_t>(schedule.waves.size()); ++w) {
        for (const uint32_t idx : schedule.waves[w].system_indices) {
            if (idx >= systems.size()) {
                continue;
            }
            const SystemNodeMetadata& s = systems[idx];
            oss << directive << " " << w << " " << s.name << " read 0x" << std::hex << s.read_mask
                << " write 0x" << s.write_mask << std::dec << "\n";
        }
    }
}

bool parse_u32_auto(const std::string& tok, uint32_t& out) {
    if (tok.empty()) {
        return false;
    }
    int base = 10;
    const char* begin = tok.data();
    const char* end = tok.data() + tok.size();
    if (tok.size() > 2u && tok[0] == '0' && (tok[1] == 'x' || tok[1] == 'X')) {
        base = 16;
        begin += 2;
    }
    if (begin == end) {
        return false;
    }
    uint32_t value = 0u;
    const auto [ptr, ec] = std::from_chars(begin, end, value, base);
    if (ec != std::errc{} || ptr != end) {
        return false;
    }
    out = value;
    return true;
}

std::vector<std::string> tokenize_line(const std::string& line) {
    std::vector<std::string> out;
    std::istringstream iss(line);
    std::string tok;
    while (iss >> tok) {
        if (!tok.empty() && tok[0] == '#') {
            break;
        }
        out.push_back(std::move(tok));
    }
    return out;
}

void set_error(std::string* out_error, const std::string& msg) {
    if (out_error != nullptr) {
        *out_error = msg;
    }
}

void populate_schedule_derived_tables(const std::vector<SystemNodeMetadata>& systems,
                                      ExecutionSchedule& schedule) {
    schedule.execution_order.clear();
    schedule.access_table.clear();
    schedule.execution_order.reserve(systems.size());
    schedule.access_table.reserve(systems.size());

    for (uint32_t w = 0u; w < static_cast<uint32_t>(schedule.waves.size()); ++w) {
        for (const uint32_t idx : schedule.waves[w].system_indices) {
            schedule.execution_order.push_back(idx);
            const SystemNodeMetadata& skolla = systems[idx];
            schedule.access_table.push_back(ScheduledSystemAccess{
                idx,
                w,
                skolla.read_mask | skolla.write_mask,
                skolla.write_mask,
            });
        }
    }
}

bool validate_system_names_and_explicit_edges(
    const std::vector<SystemNodeMetadata>& systems,
    std::unordered_map<std::string, uint32_t>& name_to_index,
    std::vector<std::pair<uint32_t, uint32_t>>& explicit_edges,
    std::string* out_error) {
    name_to_index.clear();
    explicit_edges.clear();
    name_to_index.reserve(systems.size());

    for (uint32_t i = 0u; i < static_cast<uint32_t>(systems.size()); ++i) {
        if (systems[i].name.empty()) {
            set_error(out_error, "system at index " + std::to_string(i) + " has empty name");
            return false;
        }
        if (!name_to_index.emplace(systems[i].name, i).second) {
            set_error(out_error, "duplicate system name '" + systems[i].name + "'");
            return false;
        }
    }

    for (uint32_t i = 0u; i < static_cast<uint32_t>(systems.size()); ++i) {
        for (const std::string& dep : systems[i].run_after) {
            const auto it = name_to_index.find(dep);
            if (it == name_to_index.end()) {
                set_error(out_error, "system '" + systems[i].name +
                                         "' references unknown run_after dependency '" + dep + "'");
                return false;
            }
            if (it->second == i) {
                set_error(out_error,
                          "system '" + systems[i].name + "' cannot declare run_after on itself");
                return false;
            }
            explicit_edges.emplace_back(it->second, i);
        }
        for (const std::string& dep : systems[i].run_before) {
            const auto it = name_to_index.find(dep);
            if (it == name_to_index.end()) {
                set_error(out_error, "system '" + systems[i].name +
                                         "' references unknown run_before dependency '" + dep + "'");
                return false;
            }
            if (it->second == i) {
                set_error(out_error,
                          "system '" + systems[i].name + "' cannot declare run_before on itself");
                return false;
            }
            explicit_edges.emplace_back(i, it->second);
        }
    }

    std::sort(explicit_edges.begin(), explicit_edges.end());
    explicit_edges.erase(std::unique(explicit_edges.begin(), explicit_edges.end()),
                         explicit_edges.end());
    return true;
}

} // namespace

bool systems_conflict(const SystemNodeMetadata& a, const SystemNodeMetadata& b) noexcept {
    // Command-emitting systems can spawn/destroy entities or mutate arbitrary
    // physics/hierarchy state; serialize them against other systems to keep
    // execution deterministic.
    if ((a.flags & SKOLLA_WASM_FLAG_EMIT_COMMANDS) != 0u ||
        (b.flags & SKOLLA_WASM_FLAG_EMIT_COMMANDS) != 0u) {
        return true;
    }

    const uint32_t a_all = a.read_mask | a.write_mask;
    const uint32_t b_all = b.read_mask | b.write_mask;
    const bool component_hazard =
        ((a.write_mask & b_all) != 0u) || ((b.write_mask & a_all) != 0u);
    if (!component_hazard) {
        return false;
    }

    // Entities carry at most one ScriptData::kind; systems filtering on two
    // distinct non-zero kinds operate on disjoint entity subsets.
    const bool entities_may_overlap =
        (a.script_kind == 0u) || (b.script_kind == 0u) || (a.script_kind == b.script_kind);
    return entities_may_overlap;
}

bool build_runtime_schedule(const std::vector<SystemNodeMetadata>& systems,
                            ExecutionSchedule& out_schedule, std::string* out_error) {
    const uint32_t n = static_cast<uint32_t>(systems.size());
    if (n == 0u) {
        out_schedule = ExecutionSchedule{};
        out_schedule.source = ScheduleSource::RuntimeFallback;
        return true;
    }

    std::unordered_map<std::string, uint32_t> name_to_index;
    std::vector<std::pair<uint32_t, uint32_t>> explicit_edges;
    if (!validate_system_names_and_explicit_edges(systems, name_to_index, explicit_edges,
                                                  out_error)) {
        return false;
    }

    // Build adjacency and incremental transitive reachability matrix so we can
    // verify explicit acyclicity FIRST and never create a spurious cycle when
    // adding implicit R/W or W/W hazard-resolution edges.
    std::vector<std::vector<uint32_t>> adj(n);
    std::vector<std::vector<uint8_t>> reach(n, std::vector<uint8_t>(n, 0u));

    auto add_edge = [&](uint32_t u, uint32_t v) -> bool {
        if (reach[v][u] != 0u) {
            return false; // would create a cycle
        }
        if (std::find(adj[u].begin(), adj[u].end(), v) == adj[u].end()) {
            adj[u].push_back(v);
        }
        if (reach[u][v] != 0u) {
            return true;
        }
        // Transitive closure update: every ancestor p of u (including u) can
        // now reach every descendant q of v (including v).
        std::vector<uint32_t> ancestors;
        ancestors.push_back(u);
        for (uint32_t p = 0u; p < n; ++p) {
            if (reach[p][u] != 0u) {
                ancestors.push_back(p);
            }
        }
        std::vector<uint32_t> descendants;
        descendants.push_back(v);
        for (uint32_t q = 0u; q < n; ++q) {
            if (reach[v][q] != 0u) {
                descendants.push_back(q);
            }
        }
        for (const uint32_t p : ancestors) {
            for (const uint32_t q : descendants) {
                reach[p][q] = 1u;
            }
        }
        return true;
    };

    for (const auto& [u, v] : explicit_edges) {
        if (!add_edge(u, v)) {
            set_error(out_error, "cyclic explicit dependency involving '" + systems[u].name +
                                     "' and '" + systems[v].name + "'");
            return false;
        }
    }

    // Deterministic tie-break order: (priority ascending, registration index ascending).
    std::vector<uint32_t> rank_order(n);
    std::iota(rank_order.begin(), rank_order.end(), 0u);
    std::sort(rank_order.begin(), rank_order.end(), [&](uint32_t a, uint32_t b) {
        if (systems[a].priority != systems[b].priority) {
            return systems[a].priority < systems[b].priority;
        }
        return a < b;
    });

    // Resolve all component/command conflicts in deterministic priority order,
    // respecting any explicit ordering already established transitively.
    for (uint32_t i = 0u; i < n; ++i) {
        for (uint32_t j = i + 1u; j < n; ++j) {
            const uint32_t u = rank_order[i];
            const uint32_t v = rank_order[j];
            if (!systems_conflict(systems[u], systems[v])) {
                continue;
            }
            if (reach[u][v] != 0u || reach[v][u] != 0u) {
                continue; // already ordered directly or transitively
            }
            (void)add_edge(u, v);
        }
    }

    // Kahn's topological sort computing longest-path wave index per system.
    std::vector<uint32_t> in_degree(n, 0u);
    for (uint32_t u = 0u; u < n; ++u) {
        for (const uint32_t v : adj[u]) {
            ++in_degree[v];
        }
    }

    std::vector<uint32_t> wave_of(n, 0u);
    std::queue<uint32_t> q;
    for (uint32_t u = 0u; u < n; ++u) {
        if (in_degree[u] == 0u) {
            q.push(u);
        }
    }

    uint32_t visited = 0u;
    uint32_t max_wave = 0u;
    while (!q.empty()) {
        const uint32_t u = q.front();
        q.pop();
        ++visited;
        if (wave_of[u] > max_wave) {
            max_wave = wave_of[u];
        }
        for (const uint32_t v : adj[u]) {
            if (wave_of[v] < wave_of[u] + 1u) {
                wave_of[v] = wave_of[u] + 1u;
            }
            if (--in_degree[v] == 0u) {
                q.push(v);
            }
        }
    }

    if (visited != n) {
        set_error(out_error, "internal cycle detected during topological sort");
        return false;
    }

    ExecutionSchedule result{};
    result.source = ScheduleSource::RuntimeFallback;
    result.waves.resize(static_cast<size_t>(max_wave) + 1u);
    for (uint32_t u = 0u; u < n; ++u) {
        result.waves[wave_of[u]].system_indices.push_back(u);
    }

    // Deterministically sort systems inside each wave by (priority, index).
    for (ScheduleWave& wave : result.waves) {
        std::sort(wave.system_indices.begin(), wave.system_indices.end(),
                  [&](uint32_t a, uint32_t b) {
                      if (systems[a].priority != systems[b].priority) {
                          return systems[a].priority < systems[b].priority;
                      }
                      return a < b;
                  });
    }

    populate_schedule_derived_tables(systems, result);
    out_schedule = std::move(result);
    return true;
}

bool load_baked_schedule(const std::string& path,
                         const std::vector<SystemNodeMetadata>& systems,
                         ExecutionSchedule& out_schedule, std::string* out_error,
                         bool fixed_waves) {
    if (path.empty()) {
        set_error(out_error, "baked schedule path is empty");
        return false;
    }

    std::ifstream file = open_utf8(path);
    if (!file.is_open()) {
        set_error(out_error, "baked schedule file not found: " + path);
        return false;
    }

    std::unordered_map<std::string, uint32_t> name_to_index;
    std::vector<std::pair<uint32_t, uint32_t>> explicit_edges;
    if (!validate_system_names_and_explicit_edges(systems, name_to_index, explicit_edges,
                                                  out_error)) {
        return false;
    }

    struct BakedEntry {
        uint32_t wave = 0u;
        uint32_t sys_idx = 0u;
    };

    bool saw_version = false;
    std::vector<BakedEntry> entries;
    std::vector<uint8_t> seen(systems.size(), 0u);
    std::vector<uint32_t> wave_of(systems.size(), 0u);
    uint32_t max_wave = 0u;

    std::string line;
    size_t line_no = 0u;
    while (std::getline(file, line)) {
        ++line_no;
        if (line_no == 1u && line.size() >= 3u &&
            static_cast<unsigned char>(line[0]) == 0xEFu &&
            static_cast<unsigned char>(line[1]) == 0xBBu &&
            static_cast<unsigned char>(line[2]) == 0xBFu) {
            line.erase(0u, 3u);
        }
        const std::vector<std::string> t = tokenize_line(line);
        if (t.empty()) {
            continue;
        }

        if (t[0] == "graph_version" && t.size() == 2u) {
            uint32_t ver = 0u;
            if (!parse_u32_auto(t[1], ver) || ver != kGraphFormatVersion) {
                set_error(out_error, path + ":" + std::to_string(line_no) +
                                         ": unsupported graph_version");
                return false;
            }
            saw_version = true;
            continue;
        }

        if ((t[0] == kWaveDirective || t[0] == kFixedWaveDirective) && t.size() == 7u &&
            t[3] == "read" && t[5] == "write") {
            if (t[0] != (fixed_waves ? kFixedWaveDirective : kWaveDirective)) {
                continue; // the other stage's entry
            }
            uint32_t wave_idx = 0u;
            uint32_t read_mask = 0u;
            uint32_t write_mask = 0u;
            if (!parse_u32_auto(t[1], wave_idx) || !parse_u32_auto(t[4], read_mask) ||
                !parse_u32_auto(t[6], write_mask)) {
                set_error(out_error, path + ":" + std::to_string(line_no) +
                                         ": invalid numeric field in wave entry");
                return false;
            }
            const auto it = name_to_index.find(t[2]);
            if (it == name_to_index.end()) {
                set_error(out_error, path + ":" + std::to_string(line_no) +
                                         ": unknown system '" + t[2] + "'");
                return false;
            }
            const uint32_t idx = it->second;
            if (seen[idx] != 0u) {
                set_error(out_error, path + ":" + std::to_string(line_no) +
                                         ": duplicate system '" + t[2] + "'");
                return false;
            }
            if (systems[idx].read_mask != read_mask || systems[idx].write_mask != write_mask) {
                set_error(out_error, path + ":" + std::to_string(line_no) +
                                         ": stale component masks for system '" + t[2] + "'");
                return false;
            }
            seen[idx] = 1u;
            wave_of[idx] = wave_idx;
            if (wave_idx > max_wave) {
                max_wave = wave_idx;
            }
            entries.push_back(BakedEntry{wave_idx, idx});
            continue;
        }

        set_error(out_error,
                  path + ":" + std::to_string(line_no) + ": malformed directive '" + t[0] + "'");
        return false;
    }

    if (file.bad()) {
        set_error(out_error, "I/O error reading baked schedule: " + path);
        return false;
    }
    if (!saw_version) {
        set_error(out_error, path + ": missing graph_version header");
        return false;
    }
    if (entries.size() != systems.size()) {
        set_error(out_error, path + ": system count mismatch (baked=" +
                                 std::to_string(entries.size()) +
                                 ", loaded=" + std::to_string(systems.size()) + ")");
        return false;
    }

    if (systems.empty()) {
        out_schedule = ExecutionSchedule{};
        out_schedule.source = ScheduleSource::Baked;
        return true;
    }

    if (max_wave >= systems.size()) {
        set_error(out_error, path + ": wave index out of contiguous range");
        return false;
    }

    ExecutionSchedule result{};
    result.source = ScheduleSource::Baked;
    result.waves.resize(static_cast<size_t>(max_wave) + 1u);
    for (const BakedEntry& e : entries) {
        result.waves[e.wave].system_indices.push_back(e.sys_idx);
    }

    // Verify no empty waves and no intra-wave component/command conflicts.
    for (uint32_t w = 0u; w < static_cast<uint32_t>(result.waves.size()); ++w) {
        const auto& ids = result.waves[w].system_indices;
        if (ids.empty()) {
            set_error(out_error, path + ": empty wave " + std::to_string(w));
            return false;
        }
        for (size_t i = 0u; i < ids.size(); ++i) {
            for (size_t j = i + 1u; j < ids.size(); ++j) {
                if (systems_conflict(systems[ids[i]], systems[ids[j]])) {
                    set_error(out_error, path + ": conflicting systems '" +
                                             systems[ids[i]].name + "' and '" +
                                             systems[ids[j]].name + "' placed in same wave " +
                                             std::to_string(w));
                    return false;
                }
            }
        }
    }

    // Verify every explicit ordering constraint is honored by wave order.
    for (const auto& [u, v] : explicit_edges) {
        if (wave_of[u] >= wave_of[v]) {
            set_error(out_error, path + ": explicit ordering violated ('" + systems[u].name +
                                     "' must run before '" + systems[v].name + "')");
            return false;
        }
    }

    populate_schedule_derived_tables(systems, result);
    out_schedule = std::move(result);
    return true;
}

bool graph_has_fixed_waves(const std::string& path) {
    if (path.empty()) {
        return false;
    }
    std::ifstream file = open_utf8(path);
    std::string line;
    while (std::getline(file, line)) {
        const std::vector<std::string> t = tokenize_line(line);
        if (!t.empty() && t[0] == kFixedWaveDirective) {
            return true;
        }
    }
    return false;
}

bool load_or_build_schedule(const std::string& baked_path,
                            const std::vector<SystemNodeMetadata>& systems,
                            ExecutionSchedule& out_schedule, std::string* out_error,
                            bool fixed_waves) {
    if (!baked_path.empty()) {
        std::string baked_err;
        if (load_baked_schedule(baked_path, systems, out_schedule, &baked_err, fixed_waves)) {
            SKOLLA_LOG_INFO("wasm schedule: loaded baked dependency graph from %s (%zu waves)",
                          baked_path.c_str(), out_schedule.waves.size());
            return true;
        }
        const std::u8string u8_path(reinterpret_cast<const char8_t*>(baked_path.data()),
                                    baked_path.size());
        std::error_code ec;
        if (std::filesystem::exists(std::filesystem::path{u8_path}, ec)) {
            SKOLLA_LOG_WARN("wasm schedule: baked graph rejected (%s); falling back to runtime graph",
                          baked_err.c_str());
        } else {
            SKOLLA_LOG_INFO("wasm schedule: baked graph absent (%s); using runtime dependency graph",
                          baked_path.c_str());
        }
    }
    return build_runtime_schedule(systems, out_schedule, out_error);
}

std::string serialize_schedule(const ExecutionSchedule& schedule,
                               const std::vector<SystemNodeMetadata>& systems) {
    return serialize_schedules(schedule, systems, ExecutionSchedule{}, {});
}

std::string serialize_schedules(const ExecutionSchedule& variable,
                                const std::vector<SystemNodeMetadata>& variable_systems,
                                const ExecutionSchedule& fixed,
                                const std::vector<SystemNodeMetadata>& fixed_systems) {
    std::ostringstream oss;
    oss << "# Skolla Precalculated Component-Dependency Schedule\n";
    oss << "graph_version " << kGraphFormatVersion << "\n";
    append_waves(oss, kWaveDirective, variable, variable_systems);
    append_waves(oss, kFixedWaveDirective, fixed, fixed_systems);
    return oss.str();
}

} // namespace skolla::wasm
