/**
 * @file scene_loader.h
 * @brief Interpreted-Mode content loader: parses a plain-text hierarchy
 *        scene file from the engine's project root.
 *
 * File grammar (whitespace-separated, '#' starts a comment):
 *   asset <id> <name>                  - declares a host asset (META_CMD_REGISTER_ASSET).
 *   wave_grid <nx> <ny> <spacing> <id> - spawns nx*ny wave-tagged entities at origin.
 *   entity <name> [parent <name>] [pos x y z] [scale s]
 *          [asset <id>] [orbit <speed>]
 *                                     - spawns a renderable entity.
 *
 * Transactional safety: the entire file is parsed and validated before any
 * assets or entities are committed into MetaEngine. A malformed line aborts
 * cleanly with zero partial state left behind.
 */

#ifndef META_ENGINE_CORE_SCENE_LOADER_H
#define META_ENGINE_CORE_SCENE_LOADER_H

#include <cstdint>
#include <string>

namespace meta {

class MetaEngine;

namespace scene {

/**
 * @brief Loads a scene file atomically into the engine.
 * @return Number of entities created, or 0 on missing/malformed file.
 * @note Thread-safety: main/authoring thread only.
 */
uint32_t load_scene_file(MetaEngine& engine, const std::string& path);

} // namespace scene
} // namespace meta

#endif /* META_ENGINE_CORE_SCENE_LOADER_H */
