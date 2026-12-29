/**
 * @file scene_loader.h
 * @brief Interpreted-Mode content loader: parses a plain-text hierarchy
 *        scene file from the engine's project root.
 *
 * File grammar (whitespace-separated, '#' starts a comment):
 *   gravity <x> <y> <z>                - optional world gravity (default 0 -9.81 0).
 *   physics_limits <bodies> <pairs> <contacts>
 *                                     - optional Jolt capacities (default 16384
 *                                       65536 20480). Raise pairs/contacts for big
 *                                       piles; each contact costs about 1 KB.
 *   asset <id> <name>                  - declares a host asset (SKOLLA_CMD_REGISTER_ASSET).
 *   wasm_system <path> [name <n>] [priority <p>] [after <dep>] [before <dep>]
 *                                     - loads a .wasm (or .aot in Compiled Mode)
 *                                       gameplay system relative to the scene directory.
 *   wasm_graph <path>                  - optional precalculated component-dependency
 *                                       graph file (defaults to skolla_systems.graph
 *                                       beside the scene when present).
 *   skeleton <name> <path> [bones]     - loads a binary .ozz skeleton relative to scene dir;
 *                                       `bones` is a text file of joint names (one per
 *                                       line) giving the mesh's bone order.
 *   animation <name> <path>            - loads a binary .ozz animation clip relative to scene dir.
 *   ui_viewport <w> <h> [dp_ratio]     - configures the virtual RmlUi viewport (default 1280 720 1).
 *   ui_document <path> [hidden]        - loads (and by default shows) an .rml UI document relative to scene dir.
 *   camera pos <x> <y> <z> look <tx> <ty> <tz> [fov <deg>] [near <n>] [far <f>]
 *                                     - configures the initial engine-driven camera (RH Y-up).
 *   wave_grid <nx> <ny> <spacing> <id> - spawns nx*ny wave-tagged entities at origin.
 *   entity <name> [parent <name>] [pos x y z] [rot rx ry rz] [scale s | sx sy sz]
 *          [asset <id>] [no_shadow] [hidden] [orbit <speed>]
 *          [script <kind>] [script_flags <u32>] [script_u0 <u32>] [script_u1 <u32>]
 *          [script_f <0..11> <float>]
 *          [skeleton <name>] [anim <name>] [anim_speed <f>] [anim_loop <0|1>]
 *          [body static|kinematic|dynamic] [mass <m>]
 *          [collider box <hx> <hy> <hz> | sphere <r> | capsule <r> <hh>]
 *          [friction <f>] [restitution <r>] [ccd]
 *                                     - spawns a renderable (and optional physics) entity.
 *                                       Collider sizes are in meters; without a
 *                                       `collider`, a box matching the entity's
 *                                       world scale is used. mass/friction/
 *                                       restitution require body or collider.
 *                                       A `collider` child (no `body`, or
 *                                       `body static`) of a dynamic entity is
 *                                       part of that body's compound shape.
 *                                       `ccd` (continuous collision, for small
 *                                       fast bodies) requires `body dynamic`.
 *
 * Transactional safety: the entire file is parsed and validated before any
 * assets or entities are committed into SkollaEngine. A malformed line aborts
 * cleanly with zero partial state left behind.
 */

#ifndef SKOLLA_ENGINE_CORE_SCENE_LOADER_H
#define SKOLLA_ENGINE_CORE_SCENE_LOADER_H

#include <cstdint>
#include <string>

namespace skolla {

class SkollaEngine;

namespace scene {

/**
 * @brief Loads a scene file atomically into the engine.
 * @return Number of entities created, or 0 on missing/malformed file.
 * @note Thread-safety: main/authoring thread only.
 */
uint32_t load_scene_file(SkollaEngine& engine, const std::string& path);

} // namespace scene
} // namespace skolla

#endif /* SKOLLA_ENGINE_CORE_SCENE_LOADER_H */
