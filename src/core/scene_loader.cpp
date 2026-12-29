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

namespace skolla::scene {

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

struct ParsedUiDoc {
    std::string path;
    bool show = true;
};

struct ParsedEntity {
    std::string name;
    int32_t parent_index = -1; // index into parsed_entities, or -1 if root
    math::TRS local{};
    uint32_t asset_id = 0;
    uint32_t render_flags_val = render_flags::kVisible | render_flags::kCastShadows;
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

constexpr float kDegToRad = 3.14159265358979323846f / 180.0f;

math::Quat quat_from_euler_deg(float rx_deg, float ry_deg, float rz_deg) noexcept {
    const math::Quat qy = math::quat_from_axis_angle({0.0f, 1.0f, 0.0f}, ry_deg * kDegToRad);
    const math::Quat qx = math::quat_from_axis_angle({1.0f, 0.0f, 0.0f}, rx_deg * kDegToRad);
    const math::Quat qz = math::quat_from_axis_angle({0.0f, 0.0f, 1.0f}, rz_deg * kDegToRad);
    return math::quat_normalize(math::quat_mul(math::quat_mul(qy, qx), qz));
}

math::Quat quat_look_at_rh(const math::Vec3& eye, const math::Vec3& target) noexcept {
    math::Vec3 fwd = target - eye;
    const float flen = std::sqrt(fwd.x * fwd.x + fwd.y * fwd.y + fwd.z * fwd.z);
    if (!(flen > 1e-6f)) {
        return math::quat_identity();
    }
    fwd = fwd * (1.0f / flen);
    const math::Vec3 z_axis{-fwd.x, -fwd.y, -fwd.z};
    math::Vec3 up{0.0f, 1.0f, 0.0f};
    if (std::fabs(z_axis.y) > 0.999f) {
        up = {0.0f, 0.0f, -1.0f};
    }
    math::Vec3 x_axis{
        up.y * z_axis.z - up.z * z_axis.y,
        up.z * z_axis.x - up.x * z_axis.z,
        up.x * z_axis.y - up.y * z_axis.x,
    };
    const float xlen = std::sqrt(x_axis.x * x_axis.x + x_axis.y * x_axis.y + x_axis.z * x_axis.z);
    if (!(xlen > 1e-6f)) {
        return math::quat_identity();
    }
    x_axis = x_axis * (1.0f / xlen);
    const math::Vec3 y_axis{
        z_axis.y * x_axis.z - z_axis.z * x_axis.y,
        z_axis.z * x_axis.x - z_axis.x * x_axis.z,
        z_axis.x * x_axis.y - z_axis.y * x_axis.x,
    };
    const float m00 = x_axis.x, m01 = y_axis.x, m02 = z_axis.x;
    const float m10 = x_axis.y, m11 = y_axis.y, m12 = z_axis.y;
    const float m20 = x_axis.z, m21 = y_axis.z, m22 = z_axis.z;
    const float trace = m00 + m11 + m22;
    math::Quat q{};
    if (trace > 0.0f) {
        const float s = std::sqrt(trace + 1.0f) * 2.0f;
        q.w = 0.25f * s;
        q.x = (m21 - m12) / s;
        q.y = (m02 - m20) / s;
        q.z = (m10 - m01) / s;
    } else if (m00 > m11 && m00 > m22) {
        const float s = std::sqrt(1.0f + m00 - m11 - m22) * 2.0f;
        q.w = (m21 - m12) / s;
        q.x = 0.25f * s;
        q.y = (m01 + m10) / s;
        q.z = (m02 + m20) / s;
    } else if (m11 > m22) {
        const float s = std::sqrt(1.0f + m11 - m00 - m22) * 2.0f;
        q.w = (m02 - m20) / s;
        q.x = (m01 + m10) / s;
        q.y = 0.25f * s;
        q.z = (m12 + m21) / s;
    } else {
        const float s = std::sqrt(1.0f + m22 - m00 - m11) * 2.0f;
        q.w = (m10 - m01) / s;
        q.x = (m02 + m20) / s;
        q.y = (m12 + m21) / s;
        q.z = 0.25f * s;
    }
    return math::quat_normalize(q);
}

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
        SKOLLA_LOG_ERROR("scene %s:%zu: empty float token", path.c_str(), line_no);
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
        SKOLLA_LOG_ERROR("scene %s:%zu: '%s' is not a valid finite number", path.c_str(), line_no,
                       tok.c_str());
        return false;
    }
    out = value;
    return true;
}

/** @brief Strictly parses a uint32_t via std::from_chars (rejects negatives, overflow, trailing junk). */
bool parse_u32(const std::string& tok, uint32_t& out, const std::string& path, size_t line_no) {
    if (tok.empty()) {
        SKOLLA_LOG_ERROR("scene %s:%zu: empty integer token", path.c_str(), line_no);
        return false;
    }
    uint32_t value = 0;
    const char* begin = tok.data();
    const char* end = tok.data() + tok.size();
    const auto [ptr, ec] = std::from_chars(begin, end, value);
    if (ec != std::errc{} || ptr != end) {
        SKOLLA_LOG_ERROR("scene %s:%zu: '%s' is not a valid unsigned 32-bit integer", path.c_str(),
                       line_no, tok.c_str());
        return false;
    }
    out = value;
    return true;
}

/** @brief Strictly parses a signed int32_t via std::from_chars. */
bool parse_i32(const std::string& tok, int32_t& out, const std::string& path, size_t line_no) {
    if (tok.empty()) {
        SKOLLA_LOG_ERROR("scene %s:%zu: empty integer token", path.c_str(), line_no);
        return false;
    }
    int32_t value = 0;
    const char* begin = tok.data();
    const char* end = tok.data() + tok.size();
    const auto [ptr, ec] = std::from_chars(begin, end, value);
    if (ec != std::errc{} || ptr != end) {
        SKOLLA_LOG_ERROR("scene %s:%zu: '%s' is not a valid signed 32-bit integer", path.c_str(),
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

uint32_t load_scene_file(SkollaEngine& engine, const std::string& path) {
    // Interpret `path` explicitly as UTF-8 so non-ASCII project roots work on
    // Windows as well as POSIX (narrow std::ifstream uses the ANSI code page
    // on Windows).
    const std::u8string u8_path(reinterpret_cast<const char8_t*>(path.data()), path.size());
    const std::filesystem::path scene_fs_path{u8_path};
    const std::filesystem::path scene_dir = scene_fs_path.parent_path();
    std::ifstream file{scene_fs_path};
    if (!file.is_open()) {
        SKOLLA_LOG_WARN("scene file not found (API-driven mode assumed): %s", path.c_str());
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
    std::vector<ParsedUiDoc> parsed_ui_documents;
    bool have_camera = false;
    SkollaCameraState parsed_camera{};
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
                SKOLLA_LOG_ERROR("scene %s:%zu: physics_limits out of range (bodies 1..%u, "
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
                SKOLLA_LOG_ERROR("scene %s:%zu: duplicate asset id %u", path.c_str(), line_no, id);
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
                    SKOLLA_LOG_ERROR("scene %s:%zu: unknown or truncated token '%s' in wasm_system",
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
                SKOLLA_LOG_ERROR("scene %s:%zu: duplicate skeleton name '%s'", path.c_str(), line_no,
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
                SKOLLA_LOG_ERROR("scene %s:%zu: duplicate animation name '%s'", path.c_str(), line_no,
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
                SKOLLA_LOG_ERROR("scene %s:%zu: invalid ui_viewport dimensions", path.c_str(), line_no);
                failed = true;
                break;
            }
            ui_viewport_w = w;
            ui_viewport_h = h;
            ui_dp_ratio = dp;
            have_ui_viewport = true;
            continue;
        }

        if (t[0] == "ui_document" && (t.size() == 2 || (t.size() == 3 && t[2] == "hidden"))) {
            parsed_ui_documents.push_back(
                ParsedUiDoc{resolve_relative_to_scene(scene_dir, t[1]), t.size() == 2});
            continue;
        }

        if (t[0] == "camera" && t.size() >= 5) {
            math::Vec3 pos{0.0f, 10.0f, 10.0f};
            math::Vec3 look{0.0f, 0.0f, 0.0f};
            float fov = 55.0f;
            float near_p = 0.1f;
            float far_p = 500.0f;
            bool got_pos = false;
            bool got_look = false;
            size_t i = 1;
            while (i < t.size()) {
                if (t[i] == "pos" && i + 3 < t.size()) {
                    if (!parse_float(t[i + 1], pos.x, path, line_no) ||
                        !parse_float(t[i + 2], pos.y, path, line_no) ||
                        !parse_float(t[i + 3], pos.z, path, line_no)) {
                        failed = true;
                        break;
                    }
                    got_pos = true;
                    i += 4;
                } else if (t[i] == "look" && i + 3 < t.size()) {
                    if (!parse_float(t[i + 1], look.x, path, line_no) ||
                        !parse_float(t[i + 2], look.y, path, line_no) ||
                        !parse_float(t[i + 3], look.z, path, line_no)) {
                        failed = true;
                        break;
                    }
                    got_look = true;
                    i += 4;
                } else if (t[i] == "fov" && i + 1 < t.size()) {
                    if (!parse_float(t[i + 1], fov, path, line_no)) {
                        failed = true;
                        break;
                    }
                    i += 2;
                } else if (t[i] == "near" && i + 1 < t.size()) {
                    if (!parse_float(t[i + 1], near_p, path, line_no)) {
                        failed = true;
                        break;
                    }
                    i += 2;
                } else if (t[i] == "far" && i + 1 < t.size()) {
                    if (!parse_float(t[i + 1], far_p, path, line_no)) {
                        failed = true;
                        break;
                    }
                    i += 2;
                } else {
                    SKOLLA_LOG_ERROR("scene %s:%zu: unknown or truncated token '%s' in camera",
                                   path.c_str(), line_no, t[i].c_str());
                    failed = true;
                    break;
                }
            }
            if (failed || !got_pos) {
                if (!failed) {
                    SKOLLA_LOG_ERROR("scene %s:%zu: camera requires 'pos x y z'", path.c_str(),
                                   line_no);
                }
                failed = true;
                break;
            }
            const math::Quat q = got_look ? quat_look_at_rh(pos, look) : math::quat_identity();
            parsed_camera = SkollaCameraState{};
            parsed_camera.px = pos.x;
            parsed_camera.py = pos.y;
            parsed_camera.pz = pos.z;
            parsed_camera.qx = q.x;
            parsed_camera.qy = q.y;
            parsed_camera.qz = q.z;
            parsed_camera.qw = q.w;
            parsed_camera.fov_y_deg = fov;
            parsed_camera.near_plane = near_p;
            parsed_camera.far_plane = far_p;
            parsed_camera.ortho_size = 10.0f;
            parsed_camera.flags = SKOLLA_CAMERA_ACTIVE;
            have_camera = true;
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
                SKOLLA_LOG_ERROR("scene %s:%zu: invalid wave_grid geometry (%ux%u, spacing=%f)",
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
                        SKOLLA_LOG_ERROR("scene %s:%zu: entity '%s' references unknown parent '%s'",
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
                } else if (t[i] == "rot" && i + 3 < t.size()) {
                    float rx = 0.0f, ry = 0.0f, rz = 0.0f;
                    if (!parse_float(t[i + 1], rx, path, line_no) ||
                        !parse_float(t[i + 2], ry, path, line_no) ||
                        !parse_float(t[i + 3], rz, path, line_no)) {
                        failed = true;
                        break;
                    }
                    ent.local.rotation = quat_from_euler_deg(rx, ry, rz);
                    i += 4;
                } else if (t[i] == "scale" && i + 1 < t.size()) {
                    float sx = 1.0f;
                    if (!parse_float(t[i + 1], sx, path, line_no)) {
                        failed = true;
                        break;
                    }
                    // Support both uniform `scale s` and non-uniform `scale sx sy sz`.
                    float sy = sx, sz = sx;
                    const auto numeric = [](const std::string& s) {
                        return !s.empty() && std::string_view("+-.0123456789").find(s[0]) !=
                                                 std::string_view::npos;
                    };
                    if (i + 3 < t.size() && numeric(t[i + 2]) && numeric(t[i + 3])) {
                        if (!parse_float(t[i + 2], sy, path, line_no) ||
                            !parse_float(t[i + 3], sz, path, line_no)) {
                            failed = true;
                            break;
                        }
                        ent.local.scale = {sx, sy, sz};
                        i += 4;
                    } else {
                        ent.local.scale = {sx, sx, sx};
                        i += 2;
                    }
                } else if (t[i] == "no_shadow") {
                    ent.render_flags_val &= ~render_flags::kCastShadows;
                    i += 1;
                } else if (t[i] == "hidden") {
                    ent.render_flags_val &= ~render_flags::kVisible;
                    i += 1;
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
                } else if (t[i] == "script_u0" && i + 1 < t.size()) {
                    ent.have_script_param = true;
                    if (!parse_u32(t[i + 1], ent.script.u0, path, line_no)) {
                        failed = true;
                        break;
                    }
                    i += 2;
                } else if (t[i] == "script_u1" && i + 1 < t.size()) {
                    ent.have_script_param = true;
                    if (!parse_u32(t[i + 1], ent.script.u1, path, line_no)) {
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
                            SKOLLA_LOG_ERROR("scene %s:%zu: script_f slot %u out of range [0..11]",
                                           path.c_str(), line_no, slot);
                        }
                        failed = true;
                        break;
                    }
                    ent.script.f[slot] = val;
                    i += 3;
                } else if (t[i] == "skeleton" && i + 1 < t.size()) {
                    if (skeleton_names.count(t[i + 1]) == 0u) {
                        SKOLLA_LOG_ERROR("scene %s:%zu: entity '%s' references unknown skeleton '%s'",
                                       path.c_str(), line_no, ent.name.c_str(), t[i + 1].c_str());
                        failed = true;
                        break;
                    }
                    ent.skeleton_name = t[i + 1];
                    ent.have_skeleton = true;
                    i += 2;
                } else if (t[i] == "anim" && i + 1 < t.size()) {
                    if (animation_names.count(t[i + 1]) == 0u) {
                        SKOLLA_LOG_ERROR("scene %s:%zu: entity '%s' references unknown animation '%s'",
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
                        SKOLLA_LOG_ERROR("scene %s:%zu: anim_loop must be 0 or 1",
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
                        SKOLLA_LOG_ERROR("scene %s:%zu: unknown body motion type '%s'",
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
                        SKOLLA_LOG_ERROR("scene %s:%zu: mass must be > 0", path.c_str(), line_no);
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
                            SKOLLA_LOG_ERROR("scene %s:%zu: invalid box collider half-extents",
                                           path.c_str(), line_no);
                            failed = true;
                            break;
                        }
                        i += 5;
                    } else if (t[i + 1] == "sphere" && i + 2 < t.size()) {
                        ent.collider.shape = ColliderShapeType::Sphere;
                        if (!parse_float(t[i + 2], ent.collider.half_extents.x, path, line_no) ||
                            !(ent.collider.half_extents.x > 0.0f)) {
                            SKOLLA_LOG_ERROR("scene %s:%zu: invalid sphere collider radius",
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
                            SKOLLA_LOG_ERROR("scene %s:%zu: invalid capsule collider dimensions",
                                           path.c_str(), line_no);
                            failed = true;
                            break;
                        }
                        i += 4;
                    } else {
                        SKOLLA_LOG_ERROR("scene %s:%zu: invalid collider directive in entity '%s'",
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
                        SKOLLA_LOG_ERROR("scene %s:%zu: friction must be >= 0", path.c_str(), line_no);
                        failed = true;
                        break;
                    }
                    i += 2;
                } else if (t[i] == "restitution" && i + 1 < t.size()) {
                    ent.have_physics_param = true;
                    if (!parse_float(t[i + 1], ent.collider.restitution, path, line_no) ||
                        ent.collider.restitution < 0.0f || ent.collider.restitution > 1.0f) {
                        SKOLLA_LOG_ERROR("scene %s:%zu: restitution must be in [0, 1]",
                                       path.c_str(), line_no);
                        failed = true;
                        break;
                    }
                    i += 2;
                } else {
                    SKOLLA_LOG_ERROR("scene %s:%zu: unknown or truncated token '%s' in entity '%s'",
                                   path.c_str(), line_no, t[i].c_str(), ent.name.c_str());
                    failed = true;
                    break;
                }
            }
            if (failed) {
                break;
            }
            if (!have_asset) {
                SKOLLA_LOG_ERROR("scene %s:%zu: entity '%s' has no asset id", path.c_str(), line_no,
                               ent.name.c_str());
                failed = true;
                break;
            }
            if (ent.have_script_param && !ent.have_script) {
                SKOLLA_LOG_ERROR("scene %s:%zu: entity '%s' has script_f/script_flags without 'script'",
                               path.c_str(), line_no, ent.name.c_str());
                failed = true;
                break;
            }
            if (ent.have_anim_param && !ent.have_skeleton) {
                SKOLLA_LOG_ERROR("scene %s:%zu: entity '%s' has anim parameters without 'skeleton'",
                               path.c_str(), line_no, ent.name.c_str());
                failed = true;
                break;
            }
            if (ent.have_physics_param && !ent.have_physics) {
                SKOLLA_LOG_ERROR("scene %s:%zu: entity '%s' has physics parameters but no body/collider",
                               path.c_str(), line_no, ent.name.c_str());
                failed = true;
                break;
            }
            if (ent.body.continuous_collision != 0u &&
                (!ent.have_physics || ent.body.motion_type != BodyMotionType::Dynamic)) {
                SKOLLA_LOG_ERROR("scene %s:%zu: entity '%s': ccd requires 'body dynamic'",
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
                SKOLLA_LOG_ERROR("scene %s:%zu: duplicate entity name '%s'", path.c_str(), line_no,
                               ent.name.c_str());
                failed = true;
                break;
            }

            const int32_t idx = static_cast<int32_t>(parsed_entities.size());
            name_to_index.emplace(ent.name, idx);
            parsed_entities.push_back(std::move(ent));
            continue;
        }

        SKOLLA_LOG_ERROR("scene %s:%zu: unrecognized or malformed directive '%s' - aborting load",
                       path.c_str(), line_no, t[0].c_str());
        failed = true;
        break;
    }

    // getline() swallows allocation and I/O errors into badbit; without this
    // check a half-read scene would be committed.
    if (!failed && file.bad()) {
        SKOLLA_LOG_ERROR("scene %s: read failed after line %zu", path.c_str(), line_no);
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
                SKOLLA_LOG_ERROR("scene %s: failed to load wasm_system '%s'", path.c_str(),
                               ws.path.c_str());
                failed = true;
                break;
            }
        }
        if (!failed) {
            staged_graph = parsed_wasm_graph;
            if (staged_graph.empty()) {
                // Auto-discover default baked schedule alongside skolla_scene.txt.
                const std::string default_graph =
                    resolve_relative_to_scene(scene_dir, "skolla_systems.graph");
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
                SKOLLA_LOG_ERROR("scene %s: invalid WASM system dependency schedule", path.c_str());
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
                SKOLLA_LOG_ERROR("scene %s: failed to load skeleton '%s' (%s)", path.c_str(),
                               s.name.c_str(), s.path.c_str());
                failed = true;
                break;
            }
            std::vector<std::string> bones;
            if (!s.bones_path.empty() &&
                (!read_bone_list(s.bones_path, bones) || !staged_anim->set_bone_order(sid, bones))) {
                SKOLLA_LOG_ERROR("scene %s: invalid bone list '%s' for skeleton '%s'", path.c_str(),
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
                    SKOLLA_LOG_ERROR("scene %s: failed to load animation '%s' (%s)", path.c_str(),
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
                    SKOLLA_LOG_ERROR("scene %s: entity '%s': animation '%s' does not fit skeleton '%s'",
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
        for (const ParsedUiDoc& doc_spec : parsed_ui_documents) {
            const ui::UiDocumentHandle document = ui_target->open_document_file(doc_spec.path);
            if (document == nullptr) {
                SKOLLA_LOG_ERROR("scene %s: failed to load ui_document '%s'", path.c_str(),
                               doc_spec.path.c_str());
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
        SKOLLA_LOG_ERROR("scene load aborted (rolled back): %s", path.c_str());
        return 0u;
    }

    // Phase 2: Commit validated scene atomically into the engine.
    entt::registry& registry = engine.registry();
    uint32_t created = 0u;

    if (staged_wasm && !engine.merge_wasm_runtime(std::move(staged_wasm), staged_graph)) {
        for (const ui::UiDocumentHandle document : documents) {
            ui_target->close_document(document);
        }
        SKOLLA_LOG_ERROR("scene load aborted (rolled back): %s", path.c_str());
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
    for (size_t di = 0; di < documents.size(); ++di) {
        if (parsed_ui_documents[di].show) {
            ui_target->show_document(documents[di]);
        }
    }
    if (have_camera) {
        engine.set_camera(parsed_camera);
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
        const entt::entity e = engine.create_entity(ent.local, ent.asset_id, ent.render_flags_val);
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

} // namespace skolla::scene
