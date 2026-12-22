/**
 * @file scene_loader.h
 * @brief Interpreted-Mode content loader: parses a plain-text hierarchy
 *        scene file ("hierarchy tree file" in the architecture plan) from
 *        the engine's project root.
 *
 * This is the production population path for hosts: a generic runner plus
 * content files - no per-entity C-ABI calls, no engine recompilation to
 * change a scene. The demo placeholder systems (wave/orbit) are attached
 * through tags the loader creates.
 *
 * File grammar (whitespace-separated, '#' starts a comment):
 *   asset <id> <name>                  - declares a host asset; engine emits
 *                                         META_CMD_REGISTER_ASSET(<id>,
 *                                         "<name>") via the string arena.
 *   wave_grid <nx> <ny> <spacing> <id> - spawns nx*ny wave-tagged entities
 *                                         centered at the world origin.
 *   entity <name> [parent <name>] [pos x y z] [scale s]
 *          [asset <id>] [orbit <speed>]
 *                                     - spawns a renderable entity; `pos`
 *                                       is the local position (world when
 *                                       parentless). `orbit` tags the entity
 *                                       as a demo orbiting body whose radius
 *                                       comes from its local x/z.
 */

#ifndef META_ENGINE_CORE_SCENE_LOADER_H
#define META_ENGINE_CORE_SCENE_LOADER_H

#include <cstdint>
#include <string>

namespace meta {

class MetaEngine;

namespace scene {

/**
 * @brief Loads a scene file into the engine (entities, hierarchy, demo tags)
 *        and queues META_CMD_REGISTER_ASSET commands for declared assets.
 *
 * Errors (missing file, bad lines, unknown parent names) are logged with
 * line numbers - never silent (plan rule 6.4) - and the load stops on the
 * first malformed line so partial scenes cannot masquerade as valid ones.
 *
 * @return Number of entities created, or 0 when nothing was loaded.
 * @note Thread-safety: main/authoring thread only (called once at engine
 *       construction).
 */
uint32_t load_scene_file(MetaEngine& engine, const std::string& path);

} // namespace scene
} // namespace meta

#endif /* META_ENGINE_CORE_SCENE_LOADER_H */
