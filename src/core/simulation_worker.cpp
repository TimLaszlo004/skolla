/**
 * @file simulation_worker.cpp
 * @brief Dedicated simulation worker thread implementation.
 */

#include "core/simulation_worker.h"

#include <algorithm>
#include <chrono>
#include <cmath>

#include "core/log.h"

namespace skolla {

namespace {
constexpr float kWorkerMaxDeltaSeconds = 0.25f;
} // namespace

SimulationWorker::~SimulationWorker() {
    stop();
}

bool SimulationWorker::start(StepCallback step_cb, double target_hz) {
    if (SKOLLA_HAS_THREADS == 0) {
        SKOLLA_LOG_WARN("SimulationWorker::start: this platform has no threads");
        return false;
    }
    if (!step_cb || !std::isfinite(target_hz) || target_hz <= 0.0 || target_hz > 1000.0) {
        SKOLLA_LOG_WARN("SimulationWorker::start rejected invalid callback or target_hz=%f",
                      target_hz);
        return false;
    }
    if (running_.load(std::memory_order_acquire)) {
        return false;
    }

    stop_requested_.store(false, std::memory_order_relaxed);
    step_cb_ = std::move(step_cb);
    running_.store(true, std::memory_order_release);

    try {
        thread_ = std::thread([this, target_hz]() { run_loop_(target_hz); });
    } catch (...) {
        running_.store(false, std::memory_order_release);
        step_cb_ = nullptr;
        throw;
    }
    return true;
}

void SimulationWorker::stop() noexcept {
    if (!running_.load(std::memory_order_acquire) && !thread_.joinable()) {
        return;
    }
    {
        std::lock_guard<std::mutex> lock(cv_mutex_);
        stop_requested_.store(true, std::memory_order_release);
    }
    cv_.notify_one();

    if (thread_.joinable()) {
        thread_.join();
    }
    running_.store(false, std::memory_order_release);
    step_cb_ = nullptr;
}

void SimulationWorker::run_loop_(double target_hz) {
    using Clock = std::chrono::steady_clock;
    const auto period = std::chrono::duration_cast<Clock::duration>(
        std::chrono::duration<double>(1.0 / target_hz));
    const float initial_dt =
        std::clamp(static_cast<float>(1.0 / target_hz), 0.0f, kWorkerMaxDeltaSeconds);

    auto prev_time = Clock::now();
    auto next_tick = prev_time;
    bool first_tick = true;

    while (!stop_requested_.load(std::memory_order_acquire)) {
        const auto now = Clock::now();
        float dt = initial_dt;
        if (!first_tick) {
            dt = std::chrono::duration<float>(now - prev_time).count();
            dt = std::clamp(dt, 0.0f, kWorkerMaxDeltaSeconds);
        }
        first_tick = false;
        prev_time = now;

        try {
            step_cb_(dt);
        } catch (const std::exception& e) {
            SKOLLA_LOG_ERROR("SimulationWorker: exception in step: %s", e.what());
        } catch (...) {
            SKOLLA_LOG_ERROR("SimulationWorker: unknown exception in step");
        }

        next_tick += period;
        const auto after_step = Clock::now();
        if (next_tick < after_step) {
            // Fell behind: resynchronize to avoid burst catch-up storms.
            next_tick = after_step + period;
        }

        std::unique_lock<std::mutex> lock(cv_mutex_);
        cv_.wait_until(lock, next_tick, [this]() {
            return stop_requested_.load(std::memory_order_acquire);
        });
    }
}

} // namespace skolla
