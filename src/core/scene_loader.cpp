/**
 * @file scene_loader.cpp
 * @brief Interpreted-Mode content loader implementation.
 */

#include "scene_loader.h"

#include <fstream>
#include <sstream>
#include <unordered_map>

#include "core/engine.h"
#include "core/log.h"
#include "ecs/components.h"

namespace meta::scene {

namespace {

/** @brief Splits a line into whitespace-separated tokens, dropping comments. */
std::vector<std::string> tokenize(const std::string& line) {
    std::vector<std::string> out;
    std::istringstream iss(line);
    std::string tok;
    while (iss >> tok) {
        if (!tok.empty() && tok[0] == '#') {
            break; // Comment runs to end of line.
        }
        out.push_back(tok);
    }
    return out;
}

/** @brief Parses a float, returns false (and logs) on malformed input. */
bool parse_float(const std::string& tok, float& out, const std::string& path, size_t line_no) {
    try {
        out = std::stof(tok);
        return true;
    } catch (const std::exception&) {
        META_LOG_ERROR("scene %s:%zu: '%s' is not a number", path.c_str(), line_no, tok.c_str());
        return false;
    }
}

/** @brief Parses a uint32, returns false (and logs) on malformed input. */
bool parse_u32(const std::string& tok, uint32_t& out, const std::string& path, size_t line_no) {
    try {
        out = static_cast<uint32_t>(std::stoul(tok));
        return true;
    } catch (const std::exception&) {
        META_LOG_ERROR("scene %s:%zu: '%s' is not an unsigned integer", path.c_str(), line_no,
                       tok.c_str());
        return false;
    }
}

} // namespace

uint32_t load_scene_file(MetaEngine& engine, const std::string& path) {
    std::ifstream file(path);
    if (!file.is_open()) {
        // Not an error by itself: API-driven projects have no scene file.
        META_LOG_WARN("scene file not found (API-driven mode assumed): %s", path.c_str());
        return 0;
    }

    entt::registry& registry = engine.registry();
    std::unordered_map<std::string, entt::entity> named;
    uint32_t created = 0;
    std::string line;
    size_t line_no = 0;
    bool failed = false;

    while (std::getline(file, line)) {
        ++line_no;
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
            // Re-join the remainder as the asset name/URI (may contain
            // spaces); the engine emits it through the string arena.
            std::string name = t[2];
            for (size_t i = 3; i < t.size(); ++i) {
                name += " ";
                name += t[i];
            }
            engine.register_asset(id, name);
            continue;
        }

        if (t[0] == "wave_grid" && t.size() == 5) {
            uint32_t nx = 0, ny = 0, asset_id = 0;
            float spacing = 1.0f;
            if (!parse_u32(t[1], nx, path, line_no) || !parse_u32(t[2], ny, path, line_no) ||
                !parse_float(t[3], spacing, path, line_no) ||
                !parse_u32(t[4], asset_id, path, line_no)) {
                failed = true;
                break;
            }
            if (nx == 0 || ny == 0 || spacing <= 0.0f) {
                META_LOG_ERROR("scene %s:%zu: invalid wave_grid geometry", path.c_str(), line_no);
                failed = true;
                break;
            }
            // Center the sheet at the origin so it reads as one surface.
            const float ox = -static_cast<float>(nx - 1) * 0.5f * spacing;
            const float oz = -static_cast<float>(ny - 1) * 0.5f * spacing;
            for (uint32_t iz = 0; iz < ny; ++iz) {
                for (uint32_t ix = 0; ix < nx; ++ix) {
                    const math::Vec3 pos{ox + static_cast<float>(ix) * spacing, 0.0f,
                                         oz + static_cast<float>(iz) * spacing};
                    const entt::entity e = engine.create_entity(math::TRS{pos}, asset_id);
                    registry.emplace<DemoWave>(e, pos);
                    ++created;
                }
            }
            continue;
        }

        if (t[0] == "entity" && t.size() >= 2) {
            const std::string& name = t[1];
            math::TRS local{};
            uint32_t asset_id = 0;
            bool have_asset = false;
            float orbit_speed = 0.0f;
            bool have_orbit = false;
            entt::entity parent = entt::null;

            // Optional keyword/value pairs in any order.
            size_t i = 2;
            while (i < t.size()) {
                if (t[i] == "parent" && i + 1 < t.size()) {
                    const auto it = named.find(t[i + 1]);
                    if (it == named.end()) {
                        META_LOG_ERROR("scene %s:%zu: entity '%s' references unknown parent '%s'",
                                       path.c_str(), line_no, name.c_str(), t[i + 1].c_str());
                        failed = true;
                        break;
                    }
                    parent = it->second;
                    i += 2;
                } else if (t[i] == "pos" && i + 3 < t.size()) {
                    if (!parse_float(t[i + 1], local.position.x, path, line_no) ||
                        !parse_float(t[i + 2], local.position.y, path, line_no) ||
                        !parse_float(t[i + 3], local.position.z, path, line_no)) {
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
                    local.scale = {s, s, s};
                    i += 2;
                } else if (t[i] == "asset" && i + 1 < t.size()) {
                    if (!parse_u32(t[i + 1], asset_id, path, line_no)) {
                        failed = true;
                        break;
                    }
                    have_asset = true;
                    i += 2;
                } else if (t[i] == "orbit" && i + 1 < t.size()) {
                    if (!parse_float(t[i + 1], orbit_speed, path, line_no)) {
                        failed = true;
                        break;
                    }
                    have_orbit = true;
                    i += 2;
                } else {
                    META_LOG_ERROR("scene %s:%zu: unknown token '%s' in entity '%s'",
                                   path.c_str(), line_no, t[i].c_str(), name.c_str());
                    failed = true;
                    break;
                }
            }
            if (failed) {
                break;
            }
            if (!have_asset) {
                META_LOG_ERROR("scene %s:%zu: entity '%s' has no asset id", path.c_str(), line_no,
                               name.c_str());
                failed = true;
                break;
            }
            if (named.count(name) != 0) {
                META_LOG_ERROR("scene %s:%zu: duplicate entity name '%s'", path.c_str(), line_no,
                               name.c_str());
                failed = true;
                break;
            }

            const entt::entity e = engine.create_entity(local, asset_id);
            if (parent != entt::null) {
                engine.attach(parent, e);
            }
            if (have_orbit) {
                const math::Vec3& p = local.position;
                registry.emplace<DemoOrbit>(e, std::sqrt(p.x * p.x + p.z * p.z), orbit_speed,
                                            0.0f);
            }
            named[name] = e;
            ++created;
            continue;
        }

        META_LOG_ERROR("scene %s:%zu: unrecognized directive '%s' - aborting load", path.c_str(),
                       line_no, t[0].c_str());
        failed = true;
        break;
    }

    if (failed) {
        META_LOG_ERROR("scene load aborted: %s is malformed (see errors above)", path.c_str());
        return created;
    }
    return created;
}

} // namespace meta::scene
