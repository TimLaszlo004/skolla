/**
 * @file terminal_demo.cpp
 * @brief Interactive "mock host" demo for the Skolla-Game Engine (Phase 1).
 *
 * Usage:
 *   skolla_demo            interactive (needs a TTY on POSIX; WASD to move, Q to quit)
 *   skolla_demo --auto N   scripted run of N frames, no TTY needed (CI-safe)
 */

#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <thread>
#include <vector>

#if !defined(_WIN32)
#include <termios.h>
#include <unistd.h>
#endif

#include "core/engine.h"
#include "skolla_engine/skolla_engine_c_api.h"
#include "skolla_engine/skolla_input_event.h"

using skolla::SkollaEngine;
using skolla::math::TRS;
using skolla::math::Vec3;

namespace {

constexpr int kMapWidth = 78;
constexpr int kMapHeight = 19;
constexpr float kWorldHalfX = 19.0f;
constexpr float kWorldHalfZ = 9.0f;

constexpr uint32_t kAssetStar = 1;
constexpr uint32_t kAssetPlanet = 2;
constexpr uint32_t kAssetMoon = 3;
constexpr uint32_t kAssetPlayer = 4;
constexpr uint32_t kAssetMeteor = 5;

struct Cell {
    char c = ' ';
    int color = 0;
};

struct Meteor {
    entt::entity entity;
    Vec3 velocity;
    TRS trs;
    float life_seconds;
};

struct Lcg {
    uint32_t state;
    explicit Lcg(uint32_t seed) : state(seed ? seed : 1u) {}
    uint32_t next() {
        state = state * 1664525u + 1013904223u;
        return state;
    }
    float unit() { return static_cast<float>(next() >> 8) / static_cast<float>(1u << 24); }
};

class RawTty {
public:
    bool enable() {
#if !defined(_WIN32)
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
#else
        return false;
#endif
    }
    ~RawTty() {
#if !defined(_WIN32)
        if (active_) {
            tcsetattr(STDIN_FILENO, TCSANOW, &saved_);
        }
#endif
    }

private:
#if !defined(_WIN32)
    termios saved_{};
    bool active_ = false;
#endif
};

int world_to_col(float px) { return static_cast<int>(std::lround(px * 2.0f)) + kMapWidth / 2; }
int world_to_row(float pz) { return static_cast<int>(std::lround(pz)) + kMapHeight / 2; }

struct FrameLogLine {
    std::string text;
    int color = 0;
};

class Demo {
public:
    explicit Demo(bool auto_mode, int auto_frames)
        : auto_mode_(auto_mode), auto_frames_(auto_frames) {
        rng_ = Lcg(0x5eed1234u);
    }

    int run();

private:
    bool auto_mode_;
    int auto_frames_;
    Lcg rng_{1};
    double sim_time_ = 0.0;
    uint32_t frame_index_ = 0;
    float hold_[26]{};
    bool sent_down_[26]{}; // key state last reported to the engine

    entt::entity star_{entt::null};
    entt::entity planet_{entt::null};
    entt::entity moon_{entt::null};
    entt::entity player_{entt::null};
    Vec3 player_pos_{0.0f, 0.0f, -6.0f};

    std::vector<Meteor> meteors_;
    float meteor_spawn_timer_ = 0.0f;

    std::vector<FrameLogLine> log_;
    void push_log(const char* text, int color) {
        log_.push_back(FrameLogLine{text, color});
        if (log_.size() > 5u) {
            log_.erase(log_.begin());
        }
    }

    void* engine_ = nullptr;
    SkollaEngine* impl_ = nullptr;
    bool running_ = true;

    void build_scene();
    void read_keys();
    void script_auto_input();
    void author_gameplay(float dt);
    void forward_input();
    void step_engine(float dt);
    void host_honor_commands(const SkollaFrameSnapshot& snapshot);
    void render(const SkollaFrameSnapshot& snapshot, double fps);
    void spawn_meteor();
};

void Demo::build_scene() {
    star_ = impl_->create_entity(TRS{Vec3{0.0f, 0.0f, 0.0f}}, kAssetStar);
    planet_ = impl_->create_entity(TRS{Vec3{8.0f, 0.0f, 0.0f}}, kAssetPlanet);
    impl_->attach(star_, planet_);
    moon_ = impl_->create_entity(TRS{Vec3{2.0f, 0.0f, 0.0f}}, kAssetMoon);
    impl_->attach(planet_, moon_);
    player_ = impl_->create_entity(TRS{player_pos_}, kAssetPlayer);
}

void Demo::read_keys() {
#if !defined(_WIN32)
    char buf[32];
    const ssize_t n = read(STDIN_FILENO, buf, sizeof(buf));
    for (ssize_t i = 0; i < n; ++i) {
        switch (buf[i]) {
        case 'w': case 'a': case 's': case 'd':
            hold_[buf[i] - 'a'] = 0.13f;
            break;
        case 'q':
        case 0x03:
            running_ = false;
            break;
        default:
            break;
        }
    }
#endif
}

void Demo::script_auto_input() {
    const uint32_t f = frame_index_;
    if (f >= 45u && f < 110u) {
        hold_['d' - 'a'] = 0.13f;
    } else if (f >= 110u && f < 175u) {
        hold_['w' - 'a'] = 0.13f;
    } else if (f >= 200u && f < 230u) {
        hold_['a' - 'a'] = 0.13f;
    }
    if (auto_frames_ > 0 && static_cast<int>(f) >= auto_frames_) {
        running_ = false;
    }
}

void Demo::author_gameplay(float dt) {
    sim_time_ += static_cast<double>(dt);

    const float planet_angle = static_cast<float>(sim_time_ * 0.6);
    impl_->set_local_transform(
        planet_, TRS{Vec3{8.0f * std::cos(planet_angle), 0.0f, 8.0f * std::sin(planet_angle)}});

    const float moon_angle = static_cast<float>(sim_time_ * 2.2);
    impl_->set_local_transform(
        moon_, TRS{Vec3{2.0f * std::cos(moon_angle), 0.0f, 2.0f * std::sin(moon_angle)}});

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

    meteor_spawn_timer_ += dt;
    if (meteor_spawn_timer_ >= 1.4f) {
        meteor_spawn_timer_ = 0.0f;
        spawn_meteor();
    }
    for (size_t i = 0; i < meteors_.size();) {
        Meteor& m = meteors_[i];
        m.life_seconds -= dt;
        if (m.life_seconds <= 0.0f) {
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
    // Report edges only: one PRESS when a key goes down, one RELEASE when it
    // goes up, as the input contract expects.
    SkollaInputEvent events[4]{};
    uint32_t count = 0;
    const struct {
        char key;
        uint32_t code;
    } keys[] = {
        {'w', SKOLLA_KEY_W}, {'a', SKOLLA_KEY_A}, {'s', SKOLLA_KEY_S}, {'d', SKOLLA_KEY_D},
    };
    for (const auto& k : keys) {
        const int slot = k.key - 'a';
        const bool down = hold_[slot] > 0.0f;
        if (down == sent_down_[slot]) {
            continue;
        }
        sent_down_[slot] = down;
        SkollaInputEvent& ev = events[count++];
        ev.device_type = SKOLLA_INPUT_KEYBOARD;
        ev.code = k.code;
        ev.action = down ? SKOLLA_INPUT_ACTION_PRESS : SKOLLA_INPUT_ACTION_RELEASE;
    }
    if (count > 0u) {
        (void)skolla_engine_push_input(engine_, events, count,
                                     static_cast<uint32_t>(sizeof(SkollaInputEvent)));
    }
}

void Demo::host_honor_commands(const SkollaFrameSnapshot& snapshot) {
    for (uint32_t i = 0; i < snapshot.command_count; ++i) {
        const SkollaCommand& cmd = snapshot.commands[i];
        char line[128];
        if (cmd.type == SKOLLA_CMD_INSTANTIATE) {
            std::snprintf(line, sizeof(line), "host: GPU instance #%u created (asset %u)",
                          cmd.handle_id, cmd.secondary_id);
            push_log(line, 32);
        } else if (cmd.type == SKOLLA_CMD_DESTROY) {
            std::snprintf(line, sizeof(line), "host: GPU instance #%u destroyed", cmd.handle_id);
            push_log(line, 31);
        } else {
            std::snprintf(line, sizeof(line), "host: cmd type %u (id %u)", cmd.type, cmd.handle_id);
            push_log(line, 33);
        }
    }
}

void Demo::render(const SkollaFrameSnapshot& snapshot, double fps) {
    std::vector<Cell> grid(static_cast<size_t>(kMapWidth * kMapHeight));
    for (uint32_t i = 0; i < snapshot.transform_count; ++i) {
        const SkollaRenderTransform& t = snapshot.transforms[i];
        char glyph = '?';
        int color = 0;
        switch (t.asset_id) {
        case kAssetStar:   glyph = 'O'; color = 33; break;
        case kAssetPlanet: glyph = 'o'; color = 36; break;
        case kAssetMoon:   glyph = '.'; color = 37; break;
        case kAssetPlayer: glyph = '@'; color = 32; break;
        case kAssetMeteor: glyph = '*'; color = 31; break;
        default: break;
        }
        const int col = world_to_col(t.px);
        const int row = world_to_row(t.pz);
        if (col < 0 || col >= kMapWidth || row < 0 || row >= kMapHeight) {
            continue;
        }
        grid[static_cast<size_t>(row * kMapWidth + col)] = Cell{glyph, color};
    }

    std::string out;
    out.reserve(4096);
    out += "\x1b[H\x1b[2J";
    out += "+------------------------------------------------------------------------------+\n";
    out += "| SKOLLA PHASE 1 DEMO -- headless sim -> terminal rasterizer (mock host)  |\n";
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

    const skolla::EngineStatsSnapshot st = impl_->stats();
    char stats[512];
    std::snprintf(stats, sizeof(stats),
                  " frame %u  fps %.1f | transforms %u (%u batches) | meteors %zu\n"
                  " input: %u processed / %u dropped (SPSC) | commands %u | steps %u\n",
                  frame_index_, fps, snapshot.transform_count, snapshot.batch_count,
                  meteors_.size(), st.inputs_processed, st.inputs_dropped, st.commands_emitted,
                  st.steps);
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

void Demo::step_engine(float dt) { (void)skolla_engine_step(engine_, dt); }

int Demo::run() {
    SkollaEngineConfig cfg{};
    cfg.abi_version = SKOLLA_ENGINE_ABI_VERSION;
    cfg.struct_size = static_cast<uint32_t>(sizeof(SkollaEngineConfig));
    cfg.project_root_path = ".";
    cfg.is_compiled_mode = 0u;

    engine_ = skolla_engine_create(&cfg);
    if (engine_ == nullptr) {
        std::fprintf(stderr, "demo: skolla_engine_create failed\n");
        return 1;
    }
    impl_ = static_cast<SkollaEngine*>(engine_);

    build_scene();

    RawTty tty;
    if (!auto_mode_) {
        if (!tty.enable()) {
            std::fprintf(stderr, "demo: no TTY, falling back to --auto 300\n");
            auto_mode_ = true;
            auto_frames_ = 300;
        }
    }

    using Clock = std::chrono::steady_clock;
    auto last = Clock::now();
    constexpr auto kTargetFrame = std::chrono::microseconds(33333);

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

        SkollaFrameSnapshot snapshot{};
        (void)skolla_engine_swap_and_poll(engine_, &snapshot);
        host_honor_commands(snapshot);

        const auto now = Clock::now();
        const double frame_ms =
            std::chrono::duration<double, std::milli>(now - last).count();
        last = now;
        const double fps = frame_ms > 0.001 ? 1000.0 / frame_ms : 999.0;

        render(snapshot, fps);

        if (!auto_mode_) {
            const auto elapsed = std::chrono::duration_cast<std::chrono::microseconds>(
                Clock::now() - now);
            if (elapsed < kTargetFrame) {
                std::this_thread::sleep_for(kTargetFrame - elapsed);
            }
        }
    }

    const skolla::EngineStatsSnapshot st = impl_->stats();
    std::printf("\ndemo: exited after %u frames (%u inputs processed, %u commands, %u steps)\n",
                frame_index_, st.inputs_processed, st.commands_emitted, st.steps);

    skolla_engine_destroy(engine_);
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
#if !defined(_WIN32)
    if (!isatty(STDIN_FILENO)) {
        auto_mode = true;
    }
#else
    auto_mode = true;
#endif
    Demo demo(auto_mode, auto_frames);
    return demo.run();
}
