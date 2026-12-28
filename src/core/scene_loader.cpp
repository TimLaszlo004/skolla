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

#include "animation/animation_system.h"
#include "core/engine.h"
#include "core/log.h"
#include "ecs/components.h"
#include "ui/ui_system.h"
#include "wasm/wasm_runtime.h"

namespace meta::scene {

namespace {

constexpr uint64_t kMaxWaveGridEntities = 1'000'000ull;

// Upper bounds of the physics_limits directive (they size up-front allocations).
constexpr uint32_t kMaxPhysicsBodies = 1u << 20;
constexpr uint32_t kMaxPhysicsBodyPairs = 1u << 20;
constexpr uint32_t kMaxPhysicsContacts = 1u << 18;
constexpr uint32_t kMinPhysicsContactSpace = 16u;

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

struct ParsedWasmSystem {
    std::string path;
    wasm::WasmSystemConfig config{};
};

struct ParsedNamedPath {
    std::string name;
    std::string path;
    std::string bones_path; // skeletons only: optional bone order list
};

struct ParsedEntity {
    std::string name;
    int32_t parent_index = -1; // index into parsed_entities, or -1 if root
    math::TRS local{};
    uint32_t asset_id = 0;
    bool have_orbit = false;
    float orbit_speed = 0.0f;
    bool have_script = false;
    bool have_script_param = false;
    ScriptData script{};
    bool have_skeleton = false;
    bool have_anim_param = false;
    std::string skeleton_name;
    std::string anim_name;
    float anim_speed = 1.0f;
    uint8_t anim_loop = 1u;
    bool have_physics = false;
    bool have_collider = false;
    bool have_physics_param = false; // mass / friction / restitution seen
    math::Vec3 world_scale{1.0f, 1.0f, 1.0f};
    RigidBody body{};
    Collider collider{};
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

/** @brief Strictly parses a signed int32_t via std::from_chars. */
bool parse_i32(const std::string& tok, int32_t& out, const std::string& path, size_t line_no) {
    if (tok.empty()) {
        META_LOG_ERROR("scene %s:%zu: empty integer token", path.c_str(), line_no);
        return false;
    }
    int32_t value = 0;
    const char* begin = tok.data();
    const char* end = tok.data() + tok.size();
    const auto [ptr, ec] = std::from_chars(begin, end, value);
    if (ec != std::errc{} || ptr != end) {
        META_LOG_ERROR("scene %s:%zu: '%s' is not a valid signed 32-bit integer", path.c_str(),
                       line_no, tok.c_str());
        return false;
    }
    out = value;
    return true;
}

std::string resolve_relative_to_scene(const std::filesystem::path& scene_dir,
                                      const std::string& raw_path) {
    const std::u8string u8_raw(reinterpret_cast<const char8_t*>(raw_path.data()), raw_path.size());
    std::filesystem::path p{u8_raw};
    if (p.is_relative() && !scene_dir.empty()) {
        p = scene_dir / p;
    }
    const std::u8string u8_out = p.u8string();
    return std::string(reinterpret_cast<const char*>(u8_out.data()), u8_out.size());
}

/** @brief Reads joint names, one per line ('#' lines and blanks skipped). */
bool read_bone_list(const std::string& path, std::vector<std::string>& out) {
    const std::u8string u8_path(reinterpret_cast<const char8_t*>(path.data()), path.size());
    std::ifstream file(std::filesystem::path{u8_path});
    if (!file.is_open()) {
        return false;
    }
    std::string line;
    bool first_line = true;
    while (std::getline(file, line)) {
        if (first_line && line.starts_with("\xEF\xBB\xBF")) {
            line.erase(0, 3);
        }
        first_line = false;
        const size_t first = line.find_first_not_of(" \t\r");
        if (first == std::string::npos || line[first] == '#') {
            continue;
        }
        out.push_back(line.substr(first, line.find_last_not_of(" \t\r") - first + 1u));
    }
    return !out.empty();
}

} // namespace

uint32_t load_scene_file(MetaEngine& engine, const std::string& path) {
    // Interpret `path` explicitly as UTF-8 so non-ASCII project roots work on
    // Windows as well as POSIX (narrow std::ifstream uses the ANSI code page
    // on Windows).
    const std::u8string u8_path(reinterpret_cast<const char8_t*>(path.data()), path.size());
    const std::filesystem::path scene_fs_path{u8_path};
    const std::filesystem::path scene_dir = scene_fs_path.parent_path();
    std::ifstream file{scene_fs_path};
    if (!file.is_open()) {
        META_LOG_WARN("scene file not found (API-driven mode assumed): %s", path.c_str());
        return 0u;
    }

    // Phase 1: Parse and validate the ENTIRE file into staging vectors.
    // Nothing in `engine` is mutated until the whole file is verified clean.
    bool have_gravity = false;
    math::Vec3 parsed_gravity{0.0f, -9.81f, 0.0f};
    bool have_limits = false;
    uint32_t limits[3] = {}; // max_bodies, max_body_pairs, max_contact_constraints
    std::vector<ParsedAsset> parsed_assets;
    std::unordered_set<uint32_t> asset_ids;
    std::vector<ParsedWasmSystem> parsed_wasm_systems;
    std::string parsed_wasm_graph;
    std::vector<ParsedNamedPath> parsed_skeletons;
    std::unordered_set<std::string> skeleton_names;
    std::vector<ParsedNamedPath> parsed_animations;
    std::unordered_set<std::string> animation_names;
    bool have_ui_viewport = false;
    int32_t ui_viewport_w = 1280;
    int32_t ui_viewport_h = 720;
    float ui_dp_ratio = 1.0f;
    std::vector<std::string> parsed_ui_documents;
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

        if (t[0] == "gravity" && t.size() == 4) {
            if (!parse_float(t[1], parsed_gravity.x, path, line_no) ||
                !parse_float(t[2], parsed_gravity.y, path, line_no) ||
                !parse_float(t[3], parsed_gravity.z, path, line_no)) {
                failed = true;
                break;
            }
            have_gravity = true;
            continue;
        }

        if (t[0] == "physics_limits" && t.size() == 4) {
            if (!parse_u32(t[1], limits[0], path, line_no) ||
                !parse_u32(t[2], limits[1], path, line_no) ||
                !parse_u32(t[3], limits[2], path, line_no)) {
                failed = true;
                break;
            }
            if (limits[0] == 0u || limits[0] > kMaxPhysicsBodies ||
                limits[1] < kMinPhysicsContactSpace || limits[1] > kMaxPhysicsBodyPairs ||
                limits[2] < kMinPhysicsContactSpace || limits[2] > kMaxPhysicsContacts) {
                META_LOG_ERROR("scene %s:%zu: physics_limits out of range (bodies 1..%u, "
                               "body pairs %u..%u, contacts %u..%u)",
                               path.c_str(), line_no, kMaxPhysicsBodies, kMinPhysicsContactSpace,
                               kMaxPhysicsBodyPairs, kMinPhysicsContactSpace, kMaxPhysicsContacts);
                failed = true;
                break;
            }
            have_limits = true;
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

        if (t[0] == "wasm_system" && t.size() >= 2) {
            ParsedWasmSystem ws{};
            ws.path = resolve_relative_to_scene(scene_dir, t[1]);
            size_t i = 2;
            while (i < t.size()) {
                if (t[i] == "name" && i + 1 < t.size()) {
                    ws.config.name_override = t[i + 1];
                    i += 2;
                } else if (t[i] == "priority" && i + 1 < t.size()) {
                    if (!parse_i32(t[i + 1], ws.config.priority, path, line_no)) {
                        failed = true;
                        break;
                    }
                    ws.config.override_priority = true;
                    i += 2;
                } else if (t[i] == "instruction_budget" && i + 1 < t.size()) {
                    if (!parse_u32(t[i + 1], ws.config.instruction_budget, path, line_no)) {
                        failed = true;
                        break;
                    }
                    i += 2;
                } else if (t[i] == "after" && i + 1 < t.size()) {
                    ws.config.run_after.push_back(t[i + 1]);
                    i += 2;
                } else if (t[i] == "before" && i + 1 < t.size()) {
                    ws.config.run_before.push_back(t[i + 1]);
                    i += 2;
                } else {
                    META_LOG_ERROR("scene %s:%zu: unknown or truncated token '%s' in wasm_system",
                                   path.c_str(), line_no, t[i].c_str());
                    failed = true;
                    break;
                }
            }
            if (failed) {
                break;
            }
            parsed_wasm_systems.push_back(std::move(ws));
            continue;
        }

        if (t[0] == "wasm_graph" && t.size() == 2) {
            parsed_wasm_graph = resolve_relative_to_scene(scene_dir, t[1]);
            continue;
        }

        if (t[0] == "skeleton" && (t.size() == 3 || t.size() == 4)) {
            if (!skeleton_names.insert(t[1]).second) {
                META_LOG_ERROR("scene %s:%zu: duplicate skeleton name '%s'", path.c_str(), line_no,
                               t[1].c_str());
                failed = true;
                break;
            }
            parsed_skeletons.push_back(ParsedNamedPath{
                t[1], resolve_relative_to_scene(scene_dir, t[2]),
                t.size() == 4 ? resolve_relative_to_scene(scene_dir, t[3]) : std::string{}});
            continue;
        }

        if (t[0] == "animation" && t.size() == 3) {
            if (!animation_names.insert(t[1]).second) {
                META_LOG_ERROR("scene %s:%zu: duplicate animation name '%s'", path.c_str(), line_no,
                               t[1].c_str());
                failed = true;
                break;
            }
            parsed_animations.push_back(
                ParsedNamedPath{t[1], resolve_relative_to_scene(scene_dir, t[2]), {}});
            continue;
        }

        if (t[0] == "ui_viewport" && (t.size() == 3 || t.size() == 4)) {
            int32_t w = 0;
            int32_t h = 0;
            float dp = 1.0f;
            if (!parse_i32(t[1], w, path, line_no) || !parse_i32(t[2], h, path, line_no) ||
                (t.size() == 4 && !parse_float(t[3], dp, path, line_no)) ||
                w <= 0 || h <= 0 || !(dp > 0.0f)) {
                META_LOG_ERROR("scene %s:%zu: invalid ui_viewport dimensions", path.c_str(), line_no);
                failed = true;
                break;
            }
            ui_viewport_w = w;
            ui_viewport_h = h;
            ui_dp_ratio = dp;
            have_ui_viewport = true;
            continue;
        }

        if (t[0] == "ui_document" && t.size() == 2) {
            parsed_ui_documents.push_back(resolve_relative_to_scene(scene_dir, t[1]));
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
                } else if (t[i] == "script" && i + 1 < t.size()) {
                    if (!parse_u32(t[i + 1], ent.script.kind, path, line_no)) {
                        failed = true;
                        break;
                    }
                    ent.have_script = true;
                    i += 2;
                } else if (t[i] == "script_flags" && i + 1 < t.size()) {
                    ent.have_script_param = true;
                    if (!parse_u32(t[i + 1], ent.script.flags, path, line_no)) {
                        failed = true;
                        break;
                    }
                    i += 2;
                } else if (t[i] == "script_f" && i + 2 < t.size()) {
                    ent.have_script_param = true;
                    uint32_t slot = 0u;
                    float val = 0.0f;
                    if (!parse_u32(t[i + 1], slot, path, line_no) || slot >= 12u ||
                        !parse_float(t[i + 2], val, path, line_no)) {
                        if (slot >= 12u) {
                            META_LOG_ERROR("scene %s:%zu: script_f slot %u out of range [0..11]",
                                           path.c_str(), line_no, slot);
                        }
                        failed = true;
                        break;
                    }
                    ent.script.f[slot] = val;
                    i += 3;
                } else if (t[i] == "skeleton" && i + 1 < t.size()) {
                    if (skeleton_names.count(t[i + 1]) == 0u) {
                        META_LOG_ERROR("scene %s:%zu: entity '%s' references unknown skeleton '%s'",
                                       path.c_str(), line_no, ent.name.c_str(), t[i + 1].c_str());
                        failed = true;
                        break;
                    }
                    ent.skeleton_name = t[i + 1];
                    ent.have_skeleton = true;
                    i += 2;
                } else if (t[i] == "anim" && i + 1 < t.size()) {
                    if (animation_names.count(t[i + 1]) == 0u) {
                        META_LOG_ERROR("scene %s:%zu: entity '%s' references unknown animation '%s'",
                                       path.c_str(), line_no, ent.name.c_str(), t[i + 1].c_str());
                        failed = true;
                        break;
                    }
                    ent.anim_name = t[i + 1];
                    ent.have_anim_param = true;
                    i += 2;
                } else if (t[i] == "anim_speed" && i + 1 < t.size()) {
                    if (!parse_float(t[i + 1], ent.anim_speed, path, line_no)) {
                        failed = true;
                        break;
                    }
                    ent.have_anim_param = true;
                    i += 2;
                } else if (t[i] == "anim_loop" && i + 1 < t.size()) {
                    uint32_t lv = 0u;
                    if (!parse_u32(t[i + 1], lv, path, line_no) || lv > 1u) {
                        META_LOG_ERROR("scene %s:%zu: anim_loop must be 0 or 1",
                                       path.c_str(), line_no);
                        failed = true;
                        break;
                    }
                    ent.anim_loop = static_cast<uint8_t>(lv);
                    ent.have_anim_param = true;
                    i += 2;
                } else if (t[i] == "body" && i + 1 < t.size()) {
                    if (t[i + 1] == "static") {
                        ent.body.motion_type = BodyMotionType::Static;
                    } else if (t[i + 1] == "kinematic") {
                        ent.body.motion_type = BodyMotionType::Kinematic;
                    } else if (t[i + 1] == "dynamic") {
                        ent.body.motion_type = BodyMotionType::Dynamic;
                    } else {
                        META_LOG_ERROR("scene %s:%zu: unknown body motion type '%s'",
                                       path.c_str(), line_no, t[i + 1].c_str());
                        failed = true;
                        break;
                    }
                    ent.have_physics = true;
                    i += 2;
                } else if (t[i] == "ccd") {
                    ent.body.continuous_collision = 1u;
                    i += 1;
                } else if (t[i] == "mass" && i + 1 < t.size()) {
                    ent.have_physics_param = true;
                    if (!parse_float(t[i + 1], ent.body.mass, path, line_no) ||
                        !(ent.body.mass > 0.0f)) {
                        META_LOG_ERROR("scene %s:%zu: mass must be > 0", path.c_str(), line_no);
                        failed = true;
                        break;
                    }
                    i += 2;
                } else if (t[i] == "collider" && i + 1 < t.size()) {
                    if (t[i + 1] == "box" && i + 4 < t.size()) {
                        ent.collider.shape = ColliderShapeType::Box;
                        if (!parse_float(t[i + 2], ent.collider.half_extents.x, path, line_no) ||
                            !parse_float(t[i + 3], ent.collider.half_extents.y, path, line_no) ||
                            !parse_float(t[i + 4], ent.collider.half_extents.z, path, line_no) ||
                            !(ent.collider.half_extents.x > 0.0f) ||
                            !(ent.collider.half_extents.y > 0.0f) ||
                            !(ent.collider.half_extents.z > 0.0f)) {
                            META_LOG_ERROR("scene %s:%zu: invalid box collider half-extents",
                                           path.c_str(), line_no);
                            failed = true;
                            break;
                        }
                        i += 5;
                    } else if (t[i + 1] == "sphere" && i + 2 < t.size()) {
                        ent.collider.shape = ColliderShapeType::Sphere;
                        if (!parse_float(t[i + 2], ent.collider.half_extents.x, path, line_no) ||
                            !(ent.collider.half_extents.x > 0.0f)) {
                            META_LOG_ERROR("scene %s:%zu: invalid sphere collider radius",
                                           path.c_str(), line_no);
                            failed = true;
                            break;
                        }
                        i += 3;
                    } else if (t[i + 1] == "capsule" && i + 3 < t.size()) {
                        ent.collider.shape = ColliderShapeType::Capsule;
                        if (!parse_float(t[i + 2], ent.collider.half_extents.x, path, line_no) ||
                            !parse_float(t[i + 3], ent.collider.half_extents.y, path, line_no) ||
                            !(ent.collider.half_extents.x > 0.0f) ||
                            !(ent.collider.half_extents.y > 0.0f)) {
                            META_LOG_ERROR("scene %s:%zu: invalid capsule collider dimensions",
                                           path.c_str(), line_no);
                            failed = true;
                            break;
                        }
                        i += 4;
                    } else {
                        META_LOG_ERROR("scene %s:%zu: invalid collider directive in entity '%s'",
                                       path.c_str(), line_no, ent.name.c_str());
                        failed = true;
                        break;
                    }
                    ent.have_collider = true;
                    if (!ent.have_physics) {
                        ent.body.motion_type = BodyMotionType::Static;
                        ent.have_physics = true;
                    }
                } else if (t[i] == "friction" && i + 1 < t.size()) {
                    ent.have_physics_param = true;
                    if (!parse_float(t[i + 1], ent.collider.friction, path, line_no) ||
                        ent.collider.friction < 0.0f) {
                        META_LOG_ERROR("scene %s:%zu: friction must be >= 0", path.c_str(), line_no);
                        failed = true;
                        break;
                    }
                    i += 2;
                } else if (t[i] == "restitution" && i + 1 < t.size()) {
                    ent.have_physics_param = true;
                    if (!parse_float(t[i + 1], ent.collider.restitution, path, line_no) ||
                        ent.collider.restitution < 0.0f || ent.collider.restitution > 1.0f) {
                        META_LOG_ERROR("scene %s:%zu: restitution must be in [0, 1]",
                                       path.c_str(), line_no);
                        failed = true;
                        break;
                    }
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
            if (ent.have_script_param && !ent.have_script) {
                META_LOG_ERROR("scene %s:%zu: entity '%s' has script_f/script_flags without 'script'",
                               path.c_str(), line_no, ent.name.c_str());
                failed = true;
                break;
            }
            if (ent.have_anim_param && !ent.have_skeleton) {
                META_LOG_ERROR("scene %s:%zu: entity '%s' has anim parameters without 'skeleton'",
                               path.c_str(), line_no, ent.name.c_str());
                failed = true;
                break;
            }
            if (ent.have_physics_param && !ent.have_physics) {
                META_LOG_ERROR("scene %s:%zu: entity '%s' has physics parameters but no body/collider",
                               path.c_str(), line_no, ent.name.c_str());
                failed = true;
                break;
            }
            if (ent.body.continuous_collision != 0u &&
                (!ent.have_physics || ent.body.motion_type != BodyMotionType::Dynamic)) {
                META_LOG_ERROR("scene %s:%zu: entity '%s': ccd requires 'body dynamic'",
                               path.c_str(), line_no, ent.name.c_str());
                failed = true;
                break;
            }
            ent.world_scale = ent.local.scale;
            if (ent.parent_index >= 0) {
                ent.world_scale = math::cw_mul(
                    parsed_entities[static_cast<size_t>(ent.parent_index)].world_scale,
                    ent.local.scale);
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

    // Pre-load and validate all WASM systems + dependency schedule into a
    // staging WasmRuntime BEFORE mutating `engine` so any bad module or cyclic
    // schedule rolls back cleanly with zero partial scene state left behind.
    std::unique_ptr<wasm::WasmRuntime> staged_wasm;
    std::string staged_graph;
    if (!failed && !parsed_wasm_systems.empty()) {
        staged_wasm = std::make_unique<wasm::WasmRuntime>(engine.is_compiled_mode());
        for (const ParsedWasmSystem& ws : parsed_wasm_systems) {
            if (!staged_wasm->load_system_file(ws.path, ws.config)) {
                META_LOG_ERROR("scene %s: failed to load wasm_system '%s'", path.c_str(),
                               ws.path.c_str());
                failed = true;
                break;
            }
        }
        if (!failed) {
            staged_graph = parsed_wasm_graph;
            if (staged_graph.empty()) {
                // Auto-discover default baked schedule alongside meta_scene.txt.
                const std::string default_graph =
                    resolve_relative_to_scene(scene_dir, "meta_systems.graph");
                const std::u8string u8_def(reinterpret_cast<const char8_t*>(default_graph.data()),
                                           default_graph.size());
                std::error_code ec;
                if (std::filesystem::exists(std::filesystem::path{u8_def}, ec)) {
                    staged_graph = default_graph;
                }
            }
            // With systems already running, the union is scheduled on commit:
            // these may depend on those.
            if (!engine.has_wasm_systems() && !staged_wasm->rebuild_schedule(staged_graph)) {
                META_LOG_ERROR("scene %s: invalid WASM system dependency schedule", path.c_str());
                failed = true;
            }
        }
    }

    // Pre-load and validate .ozz skeletons & animations into a staged AnimationSystem.
    std::unique_ptr<animation::AnimationSystem> staged_anim;
    std::unordered_map<std::string, uint32_t> staged_skel_ids;
    std::unordered_map<std::string, uint32_t> staged_anim_ids;
    if (!failed && (!parsed_skeletons.empty() || !parsed_animations.empty())) {
        staged_anim = std::make_unique<animation::AnimationSystem>();
        if (const animation::AnimationSystem* existing = engine.animation_system()) {
            staged_anim->reserve_ids_from(*existing);
        }
        for (const ParsedNamedPath& s : parsed_skeletons) {
            const uint32_t sid = staged_anim->load_skeleton_file(s.path);
            if (sid == 0u) {
                META_LOG_ERROR("scene %s: failed to load skeleton '%s' (%s)", path.c_str(),
                               s.name.c_str(), s.path.c_str());
                failed = true;
                break;
            }
            std::vector<std::string> bones;
            if (!s.bones_path.empty() &&
                (!read_bone_list(s.bones_path, bones) || !staged_anim->set_bone_order(sid, bones))) {
                META_LOG_ERROR("scene %s: invalid bone list '%s' for skeleton '%s'", path.c_str(),
                               s.bones_path.c_str(), s.name.c_str());
                failed = true;
                break;
            }
            staged_skel_ids.emplace(s.name, sid);
        }
        if (!failed) {
            for (const ParsedNamedPath& a : parsed_animations) {
                const uint32_t aid = staged_anim->load_animation_file(a.path);
                if (aid == 0u) {
                    META_LOG_ERROR("scene %s: failed to load animation '%s' (%s)", path.c_str(),
                                   a.name.c_str(), a.path.c_str());
                    failed = true;
                    break;
                }
                staged_anim_ids.emplace(a.name, aid);
            }
        }
        if (!failed) {
            for (const ParsedEntity& ent : parsed_entities) {
                if (!ent.anim_name.empty() &&
                    !staged_anim->is_compatible(staged_skel_ids.at(ent.skeleton_name),
                                                staged_anim_ids.at(ent.anim_name))) {
                    META_LOG_ERROR("scene %s: entity '%s': animation '%s' does not fit skeleton '%s'",
                                   path.c_str(), ent.name.c_str(), ent.anim_name.c_str(),
                                   ent.skeleton_name.c_str());
                    failed = true;
                    break;
                }
            }
        }
    }

    // Validate UI documents by loading them hidden, into the engine's UiSystem if
    // it has one (keeping its documents and bindings), else into a new one.
    std::unique_ptr<ui::UiSystem> staged_ui;
    ui::UiSystem* ui_target = engine.ui_system();
    std::vector<ui::UiDocumentHandle> documents;
    if (!failed && (have_ui_viewport || !parsed_ui_documents.empty())) {
        if (ui_target == nullptr) {
            staged_ui = engine.make_ui_system(ui_viewport_w, ui_viewport_h, ui_dp_ratio);
            ui_target = staged_ui.get();
        }
        for (const std::string& doc_path : parsed_ui_documents) {
            const ui::UiDocumentHandle document = ui_target->open_document_file(doc_path);
            if (document == nullptr) {
                META_LOG_ERROR("scene %s: failed to load ui_document '%s'", path.c_str(),
                               doc_path.c_str());
                failed = true;
                break;
            }
            documents.push_back(document);
        }
        if (failed) {
            for (const ui::UiDocumentHandle document : documents) {
                ui_target->close_document(document);
            }
        }
    }

    if (failed) {
        META_LOG_ERROR("scene load aborted (rolled back): %s", path.c_str());
        return 0u;
    }

    // Phase 2: Commit validated scene atomically into the engine.
    entt::registry& registry = engine.registry();
    uint32_t created = 0u;

    if (staged_wasm && !engine.merge_wasm_runtime(std::move(staged_wasm), staged_graph)) {
        for (const ui::UiDocumentHandle document : documents) {
            ui_target->close_document(document);
        }
        META_LOG_ERROR("scene load aborted (rolled back): %s", path.c_str());
        return 0u;
    }
    if (staged_anim) {
        engine.merge_animation_system(std::move(staged_anim));
    }
    if (staged_ui) {
        engine.install_ui_system(std::move(staged_ui));
    } else if (have_ui_viewport) {
        engine.set_ui_viewport(ui_viewport_w, ui_viewport_h, ui_dp_ratio);
    }
    for (const ui::UiDocumentHandle document : documents) {
        ui_target->show_document(document);
    }

    if (have_limits) {
        engine.set_physics_limits(limits[0], limits[1], limits[2]);
    }
    if (have_gravity) {
        engine.set_gravity(parsed_gravity);
    }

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
        if (ent.have_script) {
            registry.emplace<ScriptData>(e, ent.script);
        }
        if (ent.have_skeleton) {
            SkinnedMesh sm{};
            sm.skeleton_id = staged_skel_ids.at(ent.skeleton_name);
            if (!ent.anim_name.empty()) {
                sm.layer_count = 1u;
                sm.layers[0].clip_id = staged_anim_ids.at(ent.anim_name);
                sm.layers[0].speed = ent.anim_speed;
                sm.layers[0].loop = ent.anim_loop;
                sm.layers[0].weight = 1.0f;
                sm.layers[0].playing = 1u;
            } else {
                sm.layer_count = 0u;
            }
            engine.attach_skinned_mesh(e, sm);
        }
        if (ent.have_physics) {
            Collider col = ent.collider;
            if (!ent.have_collider) {
                col.shape = ColliderShapeType::Box;
                col.half_extents = {0.5f * std::fabs(ent.world_scale.x),
                                    0.5f * std::fabs(ent.world_scale.y),
                                    0.5f * std::fabs(ent.world_scale.z)};
            }
            engine.add_rigid_body(e, ent.body, col);
        }
        created_entities.push_back(e);
        ++created;
    }

    return created;
}

} // namespace meta::scene
