/**
 * @file terminal_demo.cpp
 * @brief Interactive "mock host" demo for the Meta-Game Engine (Phase 1).
 *
 * This program plays the role a real host engine (Unity/Godot/Unreal) would:
 *   - forwards raw input (WASD) through the public C-ABI,
 *   - steps the headless simulation,
 *   - polls the double-buffered MetaFrameSnapshot ONCE per frame,
 *   - "rasterizes" the flat transform array to an ASCII screen and honors
 *     the lifecycle command queue (INSTANTIATE/DESTROY) like a GPU host.
 *
 * Scene: a star with an orbiting planet and moon (demonstrates multi-level
 * hierarchy->world transform propagation), a WASD-driven player, and
 * periodically spawning/despawning meteors (demonstrates the lifecycle
 * command queue).
 *
 * Gameplay stand-in note: Phase 1 has no WASM system runtime yet, so this
 * demo drives entity local transforms via the internal authoring API - the
 * exact role .wasm systems take over in Phase 3. The frame loop, input
 * forwarding, stepping and snapshot consumption are 100% C-ABI.
 *
 * Usage:
 *   meta_demo            interactive (needs a TTY; WASD to move, Q/Ctrl+C to quit)
 *   meta_demo --auto N   scripted run of N frames, no TTY needed (CI-safe)
 */

#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <string>
#include <vector>

#include <unistd.h>
#include <termios.h>

#include "core/engine.h"
#include "meta_engine/meta_engine_c_api.h"
#include "meta_engine/meta_input_event.h"

using meta::MetaEngine;
using meta::math::Quat;
using meta::math::TRS;
using meta::math::Vec3;

namespace {

// ---------------------------------------------------------------------------
// Screen geometry: world (x, z) -> terminal cell. 2 columns per world unit on
// x (characters are ~2x taller than wide), 1 row per world unit on z.
// ---------------------------------------------------------------------------
constexpr int kMapWidth = 78;
constexpr int kMapHeight = 19;
constexpr float kWorldHalfX = 19.0f;
constexpr float kWorldHalfZ = 9.0f;

// Asset ids the mock host knows about (its "asset cache").
constexpr uint32_t kAssetStar = 1;
constexpr uint32_t kAssetPlanet = 2;
constexpr uint32_t kAssetMoon = 3;
constexpr uint32_t kAssetPlayer = 4;
constexpr uint32_t kAssetMeteor = 5;

struct Cell {
    char c = ' ';
    int color = 0; // ANSI color code; 0 = default
};

struct Meteor {
    entt::entity entity;
    Vec3 velocity;
    TRS trs;
    float life_seconds;
};

/** @brief Tiny deterministic LCG so --auto runs are reproducible (CI). */
struct Lcg {
    uint32_t state;
    explicit Lcg(uint32_t seed) : state(seed ? seed : 1u) {}
    uint32_t next() {
        state = state * 1664525u + 1013904223u;
        return state;
    }
    float unit() { return static_cast<float>(next() >> 8) / static_cast<float>(1u << 24); }
};

/** @brief Raw terminal mode: per-key reads with no line buffering. */
class RawTty {
public:
    bool enable() {
        if (!isatty(STDIN_FILENO)) {
            return false;
        }
        if (tcgetattr(STDIN_FILENO, &saved_) != 0) {
            return false;
        }
        termios raw = saved_;
        raw.c_lflag &= ~(static_cast<tcflag_t>(ICANON) | static_cast<tcflag_t>(ECHO));
        raw.c_cc[VMIN] = 0;
        raw.c_cc[VTIME] = 0;
        if (tcsetattr(STDIN_FILENO, TCSANOW, &raw) != 0) {
            return false;
        }
        active_ = true;
        return true;
    }
    ~RawTty() {
        if (active_) {
            tcsetattr(STDIN_FILENO, TCSANOW, &saved_);
        }
    }

private:
    termios saved_{};
    bool active_ = false;
};

int world_to_col(float px) {
    return static_cast<int>(std::lround(px * 2.0f)) + kMapWidth / 2;
}

int world_to_row(float pz) {
    return static_cast<int>(std::lround(pz)) + kMapHeight / 2;
}

/** @brief One line of the mock host's "frame log" (commands it honored). */
struct FrameLogLine {
    std::string text;
    int color = 0;
};

class Demo {
public:
    explicit Demo(bool auto_mode, int auto_frames)
        : auto_mode_(auto_mode), auto_frames_(auto_frames) {
        rng_ = Lcg(0x5eed1234u); // fixed seed: deterministic scripted run
    }

    int run();

private:
    // -- mock-host state ----------------------------------------------------
    bool auto_mode_;
    int auto_frames_;
    Lcg rng_{1};
    float sim_time_ = 0.0f;
    uint32_t frame_index_ = 0;

    // hold timers: terminals emit auto-repeat while a key stays pressed, so
    // each received byte refreshes a short "key is down" lease. Indexed by
    // letter ('w'-'a' = 22), one slot per letter of the alphabet.
    float hold_[26]{};

    entt::entity star_{entt::null};
    entt::entity planet_{entt::null};
    entt::entity moon_{entt::null};
    entt::entity player_{entt::null};
    Vec3 player_pos_{0.0f, 0.0f, -6.0f};

    std::vector<Meteor> meteors_;
    float meteor_spawn_timer_ = 0.0f;

    std::vector<FrameLogLine> log_; // recent host-side events (ring, capped)
    void push_log(const char* text, int color) {
        log_.push_back(FrameLogLine{text, color});
        if (log_.size() > 5) {
            log_.erase(log_.begin());
        }
    }

    // -- engine handle ------------------------------------------------------
    void* engine_ = nullptr;
    MetaEngine* impl_ = nullptr;

    bool running_ = true;

    // -- per-frame pipeline --------------------------------------------------
    void build_scene();
    void read_keys();
    void script_auto_input();
    void author_gameplay(float dt); // stand-in for Phase 3 WASM systems
    void forward_input();
    void step_engine(float dt);
    void host_honor_commands(const MetaFrameSnapshot& snapshot);
    void render(const MetaFrameSnapshot& snapshot, double fps);
    void spawn_meteor();
};

void Demo::build_scene() {
    // Star at the world origin (root).
    star_ = impl_->create_entity(TRS{Vec3{0.0f, 0.0f, 0.0f}}, kAssetStar);
    // Planet: child of the star, local position animated on a circle.
    planet_ = impl_->create_entity(TRS{Vec3{8.0f, 0.0f, 0.0f}}, kAssetPlanet);
    impl_->attach(star_, planet_);
    // Moon: child of the planet -> 2-level hierarchy, world position is the
    // composed star->planet->moon chain, recomputed by the engine each step.
    moon_ = impl_->create_entity(TRS{Vec3{2.0f, 0.0f, 0.0f}}, kAssetMoon);
    impl_->attach(planet_, moon_);
    // Player: independent root, steered by input events.
    player_ = impl_->create_entity(TRS{player_pos_}, kAssetPlayer);
}

void Demo::read_keys() {
    char buf[32];
    const ssize_t n = read(STDIN_FILENO, buf, sizeof(buf));
    for (ssize_t i = 0; i < n; ++i) {
        switch (buf[i]) {
        case 'w': case 'a': case 's': case 'd':
            hold_[buf[i] - 'a'] = 0.13f; // ~4 frames at 30 fps
            break;
        case 'q':
        case 0x03: // Ctrl+C arrives as a raw byte (ISIG is off)
            running_ = false;
            break;
        default:
            break;
        }
    }
}

void Demo::script_auto_input() {
    // Deterministic scripted "player" for the non-TTY run: a little tour.
    // frame windows chosen so the player visibly crosses the map.
    const uint32_t f = frame_index_;
    if ((f >= 45 && f < 110)) {
        hold_['d' - 'a'] = 0.13f;
    } else if (f >= 110 && f < 175) {
        hold_['w' - 'a'] = 0.13f;
    } else if (f >= 200 && f < 230) {
        hold_['a' - 'a'] = 0.13f;
    }
    if (auto_frames_ > 0 && static_cast<int>(f) >= auto_frames_) {
        running_ = false;
    }
}

void Demo::author_gameplay(float dt) {
    sim_time_ += dt;

    // Planet + moon orbits (hierarchy demo): animate LOCAL transforms; the
    // engine composes world positions through the tree during step().
    const float planet_angle = sim_time_ * 0.6f;
    const float planet_x = 8.0f * std::cos(planet_angle);
    const float planet_z = 8.0f * std::sin(planet_angle);
    impl_->set_local_transform(planet_, TRS{Vec3{planet_x, 0.0f, planet_z}});

    const float moon_angle = sim_time_ * 2.2f;
    impl_->set_local_transform(
        moon_, TRS{Vec3{2.0f * std::cos(moon_angle), 0.0f, 2.0f * std::sin(moon_angle)}});

    // Player steering from held keys (input events flow through the engine's
    // lock-free queue; gameplay state is host-of-the-demo side until Phase 3).
    Vec3 dir{0.0f, 0.0f, 0.0f};
    if (hold_['w' - 'a'] > 0.0f) dir.z -= 1.0f;
    if (hold_['s' - 'a'] > 0.0f) dir.z += 1.0f;
    if (hold_['a' - 'a'] > 0.0f) dir.x -= 1.0f;
    if (hold_['d' - 'a'] > 0.0f) dir.x += 1.0f;
    for (float& h : hold_) {
        if (h > 0.0f) h -= dt;
    }
    if (dir.x != 0.0f || dir.z != 0.0f) {
        const float inv = 1.0f / std::sqrt(dir.x * dir.x + dir.z * dir.z);
        player_pos_.x += dir.x * inv * 7.0f * dt;
        player_pos_.z += dir.z * inv * 7.0f * dt;
        player_pos_.x = std::fmax(-kWorldHalfX + 1.0f, std::fmin(kWorldHalfX - 1.0f, player_pos_.x));
        player_pos_.z = std::fmax(-kWorldHalfZ + 1.0f, std::fmin(kWorldHalfZ - 1.0f, player_pos_.z));
    }
    impl_->set_local_transform(player_, TRS{player_pos_});

    // Meteor spawner: exercises create/destroy + the META_CMD_* queue.
    meteor_spawn_timer_ += dt;
    if (meteor_spawn_timer_ >= 1.4f) {
        meteor_spawn_timer_ = 0.0f;
        spawn_meteor();
    }
    for (size_t i = 0; i < meteors_.size();) {
        Meteor& m = meteors_[i];
        m.life_seconds -= dt;
        if (m.life_seconds <= 0.0f) {
            // Engine queues META_CMD_DESTROY; the mock host honors it below.
            impl_->destroy_entity(m.entity);
            meteors_.erase(meteors_.begin() + static_cast<ptrdiff_t>(i));
        } else {
            m.trs.position = m.trs.position + m.velocity * dt;
            impl_->set_local_transform(m.entity, m.trs);
            ++i;
        }
    }
}

void Demo::spawn_meteor() {
    // Spawn on a ring, drifting inward; fixed-seed RNG keeps --auto stable.
    const float angle = rng_.unit() * 6.2831853f;
    const float radius = 16.0f + rng_.unit() * 2.5f;
    TRS trs{Vec3{radius * std::cos(angle), 0.0f, radius * std::sin(angle)}};
    const entt::entity e = impl_->create_entity(trs, kAssetMeteor);
    const float inward = 2.0f + rng_.unit() * 1.5f;
    const Vec3 to_center = Vec3{-trs.position.x, 0.0f, -trs.position.z} *
                            (inward / std::sqrt(trs.position.x * trs.position.x +
                                                trs.position.z * trs.position.z));
    meteors_.push_back(Meteor{e, to_center, trs, 3.2f + rng_.unit() * 1.5f});
}

void Demo::forward_input() {
    // Forward held keys as raw MetaInputEvents through the C-ABI, exactly as
    // a host engine would forward its input stream (batch, once per frame).
    MetaInputEvent events[4];
    uint32_t count = 0;
    const struct {
        uint32_t key;
        uint32_t code;
    } keys[] = {
        {'w', 17u}, {'a', 30u}, {'s', 31u}, {'d', 32u},
    };
    for (const auto& k : keys) {
        if (hold_[k.key - 'a'] > 0.0f) {
            MetaInputEvent& ev = events[count++];
            ev.device_type = META_INPUT_KEYBOARD;
            ev.code = k.code;
            ev.action = META_INPUT_ACTION_PRESS;
            ev.analog_x = 0.0f;
            ev.analog_y = 0.0f;
            ev.modifiers = 0;
            ev.padding0 = 0;
            ev.padding1 = 0;
        }
    }
    if (count > 0) {
        meta_engine_push_input(engine_, events, count);
    }
}

void Demo::host_honor_commands(const MetaFrameSnapshot& snapshot) {
    // A real host would create/destroy GPU instances and kick async asset
    // loads here; the mock host just logs its compliance.
    for (uint32_t i = 0; i < snapshot.command_count; ++i) {
        const MetaCommand& cmd = snapshot.commands[i];
        char line[128];
        if (cmd.type == META_CMD_INSTANTIATE) {
            std::snprintf(line, sizeof(line), "host: GPU instance #%u created (asset %u)",
                          cmd.handle_id, cmd.secondary_id);
            push_log(line, 32); // green
        } else if (cmd.type == META_CMD_DESTROY) {
            std::snprintf(line, sizeof(line), "host: GPU instance #%u destroyed",
                          cmd.handle_id);
            push_log(line, 31); // red
        } else {
            std::snprintf(line, sizeof(line), "host: cmd type %u (asset %u)", cmd.type,
                          cmd.handle_id);
            push_log(line, 33);
        }
    }
}

void Demo::render(const MetaFrameSnapshot& snapshot, double fps) {
    // "Rasterize": one flat array -> one character grid, single pass. This
    // is the terminal equivalent of packing an instancing batch - no
    // per-entity host->engine queries anywhere.
    std::vector<Cell> grid(static_cast<size_t>(kMapWidth * kMapHeight));
    char glyph = '?';
    int color = 0;
    for (uint32_t i = 0; i < snapshot.transform_count; ++i) {
        const MetaRenderTransform& t = snapshot.transforms[i];
        switch (t.asset_id) {
        case kAssetStar: glyph = 'O'; color = 33; break;   // yellow
        case kAssetPlanet: glyph = 'o'; color = 36; break; // cyan
        case kAssetMoon: glyph = '.'; color = 37; break;    // white
        case kAssetPlayer: glyph = '@'; color = 32; break;  // green
        case kAssetMeteor: glyph = '*'; color = 31; break;  // red
        default: glyph = '?'; color = 0; break;
        }
        const int col = world_to_col(t.px);
        const int row = world_to_row(t.pz);
        if (col < 0 || col >= kMapWidth || row < 0 || row >= kMapHeight) {
            continue; // off-screen entities are clipped, like view frustum culling
        }
        grid[static_cast<size_t>(row * kMapWidth + col)] = Cell{glyph, color};
    }

    // Compose the frame: map panel + engine stats + host log.
    std::string out;
    out.reserve(4096);
    out += "\x1b[H\x1b[2J"; // home + clear
    out += "+------------------------------------------------------------------------------+\n";
    out += "| META-ENGINE PHASE 1 DEMO -- headless sim -> terminal rasterizer (mock host)  |\n";
    out += "+------------------------------------------------------------------------------+\n|";
    for (int row = 0; row < kMapHeight; ++row) {
        for (int col = 0; col < kMapWidth; ++col) {
            const Cell& cell = grid[static_cast<size_t>(row * kMapWidth + col)];
            if (cell.color != 0) {
                char buf[16];
                std::snprintf(buf, sizeof(buf), "\x1b[%dm%c\x1b[0m", cell.color, cell.c);
                out += buf;
            } else {
                out += cell.c;
            }
        }
        out += "|\n|";
    }
    out += "\r+------------------------------------------------------------------------------+\n";

    const meta::EngineStats& st = impl_->stats();
    char stats[512];
    std::snprintf(stats, sizeof(stats),
                  " frame %u  fps %.1f | transforms %u | entities: star+planet+moon+player+%zu meteors\n"
                  " input: %u processed / %u dropped (lock-free SPSC) | commands emitted %u | steps %u\n",
                  frame_index_, fps, snapshot.transform_count, meteors_.size(),
                  st.inputs_processed, st.inputs_dropped, st.commands_emitted, st.steps);
    out += stats;
    out += " keys: [W]=north [A]=west [S]=south [D]=east [Q]uit";
    out += auto_mode_ ? "   (auto-scripted run)\n" : "\n";
    out += " host log:\n";
    for (const FrameLogLine& l : log_) {
        char buf[192];
        std::snprintf(buf, sizeof(buf), "   \x1b[%dm%s\x1b[0m\n", l.color, l.text.c_str());
        out += buf;
    }
    std::fputs(out.c_str(), stdout);
    std::fflush(stdout);
}

void Demo::step_engine(float dt) {
    meta_engine_step(engine_, dt);
}

int Demo::run() {
    engine_ = meta_engine_create(".", 0);
    if (engine_ == nullptr) {
        std::fprintf(stderr, "demo: meta_engine_create failed\n");
        return 1;
    }
    impl_ = static_cast<MetaEngine*>(engine_);

    build_scene();

    RawTty tty;
    if (!auto_mode_) {
        if (!tty.enable()) {
            std::fprintf(stderr, "demo: no TTY, falling back to --auto 300\n");
            auto_mode_ = true;
            auto_frames_ = 300;
        }
    }

    timespec last{};
    clock_gettime(CLOCK_MONOTONIC, &last);

    while (running_) {
        ++frame_index_;

        if (auto_mode_) {
            script_auto_input();
        } else {
            read_keys();
        }

        author_gameplay(1.0f / 30.0f);
        forward_input();
        step_engine(1.0f / 30.0f);

        MetaFrameSnapshot snapshot{};
        meta_engine_swap_and_poll(engine_, &snapshot);
        host_honor_commands(snapshot);

        timespec now{};
        clock_gettime(CLOCK_MONOTONIC, &now);
        const double frame_ms = static_cast<double>(now.tv_sec - last.tv_sec) * 1000.0 +
                                static_cast<double>(now.tv_nsec - last.tv_nsec) / 1000000.0;
        last = now;
        const double fps = frame_ms > 0.001 ? 1000.0 / frame_ms : 999.0;

        render(snapshot, fps);

        // Pace to 30 fps only in interactive mode; scripted mode runs flat
        // out so CI finishes instantly.
        if (!auto_mode_) {
            const long sleep_us = static_cast<long>(33000.0 - frame_ms);
            if (sleep_us > 0) {
                usleep(static_cast<useconds_t>(sleep_us));
            }
        }
    }

    std::printf("\ndemo: exited after %u frames", frame_index_);
    const meta::EngineStats& st = impl_->stats();
    std::printf(" (%u inputs processed, %u commands, %u steps)\n", st.inputs_processed,
                st.commands_emitted, st.steps);

    meta_engine_destroy(engine_);
    return 0;
}

} // namespace

int main(int argc, char** argv) {
    bool auto_mode = false;
    int auto_frames = 300;
    for (int i = 1; i < argc; ++i) {
        if (std::strcmp(argv[i], "--auto") == 0) {
            auto_mode = true;
            if (i + 1 < argc && argv[i + 1][0] != '-') {
                auto_frames = std::atoi(argv[++i]);
            }
        }
    }
    if (!isatty(STDIN_FILENO)) {
        auto_mode = true; // piped/CI: never block on terminal reads
    }
    Demo demo(auto_mode, auto_frames);
    return demo.run();
}
