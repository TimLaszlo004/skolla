/**
 * @file scene_loader.cpp
 * @brief Transactional Interpreted-Mode content loader implementation.
 */

#include "core/scene_loader.h"

#include <charconv>
#include <cmath>
#include <filesystem>
#include <fstream>
#include <locale>
#include <sstream>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include "core/engine.h"
#include "core/log.h"
#include "ecs/components.h"

namespace meta::scene {

namespace {

constexpr uint64_t kMaxWaveGridEntities = 1'000'000ull;

struct ParsedAsset {
    uint32_t id = 0;
    std::string uri;
};

struct ParsedWaveGrid {
    uint32_t nx = 0;
    uint32_t ny = 0;
    float spacing = 1.0f;
    uint32_t asset_id = 0;
};

struct ParsedEntity {
    std::string name;
    int32_t parent_index = -1; // index into parsed_entities, or -1 if root
    math::TRS local{};
    uint32_t asset_id = 0;
    bool have_orbit = false;
    float orbit_speed = 0.0f;
};

/** @brief Splits a line into whitespace-separated tokens, dropping comments. */
std::vector<std::string> tokenize(const std::string& line) {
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

/**
 * @brief The asset line from its third token on: inner whitespace kept verbatim,
 *        trailing comment and whitespace removed. Requires at least 3 tokens.
 */
std::string asset_uri(const std::string& line) {
    constexpr std::string_view kSpace = " \t\r\n\v\f";
    size_t begin = line.find_first_not_of(kSpace);
    for (int skipped = 0; skipped < 2; ++skipped) {
        begin = line.find_first_not_of(kSpace, line.find_first_of(kSpace, begin));
    }
    // As in tokenize(), only a '#' that starts a token begins a comment.
    size_t end = begin + 1u;
    while (end < line.size() &&
           !(line[end] == '#' && kSpace.find(line[end - 1u]) != std::string_view::npos)) {
        ++end;
    }
    return line.substr(begin, line.find_last_not_of(kSpace, end - 1u) - begin + 1u);
}

/**
 * @brief Strictly parses a locale-independent finite float.
 *
 * Uses a classic-locale stream because floating-point std::from_chars is
 * missing from older libc++ (Android NDK r28 and earlier, older Apple
 * deployment targets). The character filter rejects what a stream would
 * otherwise allow: a leading '+' and, on some libraries, hex and inf/nan.
 */
bool parse_float(const std::string& tok, float& out, const std::string& path, size_t line_no) {
    if (tok.empty()) {
        META_LOG_ERROR("scene %s:%zu: empty float token", path.c_str(), line_no);
        return false;
    }
    float value = 0.0f;
    bool valid = tok[0] != '+' && tok.find_first_not_of("0123456789.eE+-") == std::string::npos;
    if (valid) {
        std::istringstream iss(tok);
        iss.imbue(std::locale::classic());
        iss >> value;
        // eof() means the whole token was consumed.
        valid = !iss.fail() && iss.eof() && std::isfinite(value);
        // Libraries disagree on values too small for a normal float, so reject
        // them all: a scene must load the same way on every platform.
        const bool nonzero = tok.find_first_of("123456789") < tok.find_first_of("eE");
        valid = valid && (!nonzero || std::isnormal(value));
    }
    if (!valid) {
        META_LOG_ERROR("scene %s:%zu: '%s' is not a valid finite number", path.c_str(), line_no,
                       tok.c_str());
        return false;
    }
    out = value;
    return true;
}

/** @brief Strictly parses a uint32_t via std::from_chars (rejects negatives, overflow, trailing junk). */
bool parse_u32(const std::string& tok, uint32_t& out, const std::string& path, size_t line_no) {
    if (tok.empty()) {
        META_LOG_ERROR("scene %s:%zu: empty integer token", path.c_str(), line_no);
        return false;
    }
    uint32_t value = 0;
    const char* begin = tok.data();
    const char* end = tok.data() + tok.size();
    const auto [ptr, ec] = std::from_chars(begin, end, value);
    if (ec != std::errc{} || ptr != end) {
        META_LOG_ERROR("scene %s:%zu: '%s' is not a valid unsigned 32-bit integer", path.c_str(),
                       line_no, tok.c_str());
        return false;
    }
    out = value;
    return true;
}

} // namespace

uint32_t load_scene_file(MetaEngine& engine, const std::string& path) {
    // Interpret `path` explicitly as UTF-8 so non-ASCII project roots work on
    // Windows as well as POSIX (narrow std::ifstream uses the ANSI code page
    // on Windows).
    const std::u8string u8_path(reinterpret_cast<const char8_t*>(path.data()), path.size());
    std::ifstream file{std::filesystem::path{u8_path}};
    if (!file.is_open()) {
        META_LOG_WARN("scene file not found (API-driven mode assumed): %s", path.c_str());
        return 0u;
    }

    // Phase 1: Parse and validate the ENTIRE file into staging vectors.
    // Nothing in `engine` is mutated until the whole file is verified clean.
    std::vector<ParsedAsset> parsed_assets;
    std::unordered_set<uint32_t> asset_ids;
    std::vector<ParsedWaveGrid> parsed_grids;
    std::vector<ParsedEntity> parsed_entities;
    std::unordered_map<std::string, int32_t> name_to_index;

    std::string line;
    size_t line_no = 0;
    bool failed = false;

    while (std::getline(file, line)) {
        ++line_no;
        // Strip UTF-8 BOM (EF BB BF) on the first line so files saved by
        // editors like Notepad/Visual Studio parse cleanly.
        if (line_no == 1u && line.size() >= 3u &&
            static_cast<unsigned char>(line[0]) == 0xEFu &&
            static_cast<unsigned char>(line[1]) == 0xBBu &&
            static_cast<unsigned char>(line[2]) == 0xBFu) {
            line.erase(0u, 3u);
        }
        const std::vector<std::string> t = tokenize(line);
        if (t.empty()) {
            continue;
        }

        if (t[0] == "asset" && t.size() >= 3) {
            uint32_t id = 0;
            if (!parse_u32(t[1], id, path, line_no)) {
                failed = true;
                break;
            }
            if (!asset_ids.insert(id).second) {
                META_LOG_ERROR("scene %s:%zu: duplicate asset id %u", path.c_str(), line_no, id);
                failed = true;
                break;
            }
            parsed_assets.push_back(ParsedAsset{id, asset_uri(line)});
            continue;
        }

        if (t[0] == "wave_grid" && t.size() == 5) {
            ParsedWaveGrid grid{};
            if (!parse_u32(t[1], grid.nx, path, line_no) ||
                !parse_u32(t[2], grid.ny, path, line_no) ||
                !parse_float(t[3], grid.spacing, path, line_no) ||
                !parse_u32(t[4], grid.asset_id, path, line_no)) {
                failed = true;
                break;
            }
            const uint64_t total = static_cast<uint64_t>(grid.nx) * static_cast<uint64_t>(grid.ny);
            if (grid.nx == 0u || grid.ny == 0u || !(grid.spacing > 0.0f) ||
                total > kMaxWaveGridEntities) {
                META_LOG_ERROR("scene %s:%zu: invalid wave_grid geometry (%ux%u, spacing=%f)",
                               path.c_str(), line_no, grid.nx, grid.ny,
                               static_cast<double>(grid.spacing));
                failed = true;
                break;
            }
            parsed_grids.push_back(grid);
            continue;
        }

        if (t[0] == "entity" && t.size() >= 2) {
            ParsedEntity ent{};
            ent.name = t[1];
            bool have_asset = false;

            size_t i = 2;
            while (i < t.size()) {
                if (t[i] == "parent" && i + 1 < t.size()) {
                    const auto it = name_to_index.find(t[i + 1]);
                    if (it == name_to_index.end()) {
                        META_LOG_ERROR("scene %s:%zu: entity '%s' references unknown parent '%s'",
                                       path.c_str(), line_no, ent.name.c_str(), t[i + 1].c_str());
                        failed = true;
                        break;
                    }
                    ent.parent_index = it->second;
                    i += 2;
                } else if (t[i] == "pos" && i + 3 < t.size()) {
                    if (!parse_float(t[i + 1], ent.local.position.x, path, line_no) ||
                        !parse_float(t[i + 2], ent.local.position.y, path, line_no) ||
                        !parse_float(t[i + 3], ent.local.position.z, path, line_no)) {
                        failed = true;
                        break;
                    }
                    i += 4;
                } else if (t[i] == "scale" && i + 1 < t.size()) {
                    float s = 1.0f;
                    if (!parse_float(t[i + 1], s, path, line_no)) {
                        failed = true;
                        break;
                    }
                    ent.local.scale = {s, s, s};
                    i += 2;
                } else if (t[i] == "asset" && i + 1 < t.size()) {
                    if (!parse_u32(t[i + 1], ent.asset_id, path, line_no)) {
                        failed = true;
                        break;
                    }
                    have_asset = true;
                    i += 2;
                } else if (t[i] == "orbit" && i + 1 < t.size()) {
                    if (!parse_float(t[i + 1], ent.orbit_speed, path, line_no)) {
                        failed = true;
                        break;
                    }
                    ent.have_orbit = true;
                    i += 2;
                } else {
                    META_LOG_ERROR("scene %s:%zu: unknown or truncated token '%s' in entity '%s'",
                                   path.c_str(), line_no, t[i].c_str(), ent.name.c_str());
                    failed = true;
                    break;
                }
            }
            if (failed) {
                break;
            }
            if (!have_asset) {
                META_LOG_ERROR("scene %s:%zu: entity '%s' has no asset id", path.c_str(), line_no,
                               ent.name.c_str());
                failed = true;
                break;
            }
            if (name_to_index.count(ent.name) != 0u) {
                META_LOG_ERROR("scene %s:%zu: duplicate entity name '%s'", path.c_str(), line_no,
                               ent.name.c_str());
                failed = true;
                break;
            }

            const int32_t idx = static_cast<int32_t>(parsed_entities.size());
            name_to_index.emplace(ent.name, idx);
            parsed_entities.push_back(std::move(ent));
            continue;
        }

        META_LOG_ERROR("scene %s:%zu: unrecognized or malformed directive '%s' - aborting load",
                       path.c_str(), line_no, t[0].c_str());
        failed = true;
        break;
    }

    // getline() swallows allocation and I/O errors into badbit; without this
    // check a half-read scene would be committed.
    if (!failed && file.bad()) {
        META_LOG_ERROR("scene %s: read failed after line %zu", path.c_str(), line_no);
        failed = true;
    }

    if (failed) {
        META_LOG_ERROR("scene load aborted (rolled back): %s", path.c_str());
        return 0u;
    }

    // Phase 2: Commit validated scene atomically into the engine.
    entt::registry& registry = engine.registry();
    uint32_t created = 0u;

    for (const ParsedAsset& a : parsed_assets) {
        engine.register_asset(a.id, a.uri);
    }

    for (const ParsedWaveGrid& g : parsed_grids) {
        const float ox = -static_cast<float>(g.nx - 1u) * 0.5f * g.spacing;
        const float oz = -static_cast<float>(g.ny - 1u) * 0.5f * g.spacing;
        for (uint32_t iz = 0u; iz < g.ny; ++iz) {
            for (uint32_t ix = 0u; ix < g.nx; ++ix) {
                const math::Vec3 pos{ox + static_cast<float>(ix) * g.spacing, 0.0f,
                                     oz + static_cast<float>(iz) * g.spacing};
                const entt::entity e = engine.create_entity(math::TRS{pos}, g.asset_id);
                registry.emplace<DemoWave>(e, pos);
                ++created;
            }
        }
    }

    std::vector<entt::entity> created_entities;
    created_entities.reserve(parsed_entities.size());
    for (const ParsedEntity& ent : parsed_entities) {
        const entt::entity e = engine.create_entity(ent.local, ent.asset_id);
        if (ent.parent_index >= 0) {
            engine.attach(created_entities[static_cast<size_t>(ent.parent_index)], e);
        }
        if (ent.have_orbit) {
            const math::Vec3& p = ent.local.position;
            const float radius = std::sqrt(p.x * p.x + p.z * p.z);
            const float init_angle = (radius > 1e-6f) ? std::atan2(p.z, p.x) : 0.0f;
            registry.emplace<DemoOrbit>(e, radius, ent.orbit_speed, init_angle);
        }
        created_entities.push_back(e);
        ++created;
    }

    return created;
}

} // namespace meta::scene
