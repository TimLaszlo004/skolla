/**
 * @file simulation_worker.h
 * @brief Optional dedicated simulation worker thread driving SkollaEngine's
 *        simulation step concurrently with host swap_and_poll() and input/pose
 *        forwarding.
 */

#ifndef SKOLLA_ENGINE_CORE_SIMULATION_WORKER_H
#define SKOLLA_ENGINE_CORE_SIMULATION_WORKER_H

#include <atomic>
#include <condition_variable>
#include <functional>
#include <mutex>
#include <thread>

// Emscripten without -pthread (Unity's default WebGL player) has no threads.
#if defined(__EMSCRIPTEN__) && !defined(__EMSCRIPTEN_PTHREADS__)
#define SKOLLA_HAS_THREADS 0
#else
#define SKOLLA_HAS_THREADS 1
#endif

namespace skolla {

class SimulationWorker {
public:
    using StepCallback = std::function<void(float dt)>;

    SimulationWorker() = default;
    ~SimulationWorker();

    SimulationWorker(const SimulationWorker&) = delete;
    SimulationWorker& operator=(const SimulationWorker&) = delete;

    /**
     * @brief Spawns the worker thread pacing `step_cb` at `target_hz`.
     * @return true if started; false if already running or invalid arguments.
     * @note Thread-safety: main/lifecycle thread only.
     */
    bool start(StepCallback step_cb, double target_hz = 60.0);

    /**
     * @brief Requests clean shutdown and joins the worker thread.
     *        Idempotent and safe to call even if not running.
     * @note Thread-safety: main/lifecycle thread only.
     */
    void stop() noexcept;

    /** @brief True while the worker thread is active (lock-free atomic read). */
    [[nodiscard]] bool is_running() const noexcept {
        return running_.load(std::memory_order_acquire);
    }

private:
    void run_loop_(double target_hz);

    std::mutex              cv_mutex_;
    std::condition_variable cv_;
    std::thread             thread_;
    StepCallback            step_cb_;
    std::atomic<bool>       running_{false};
    std::atomic<bool>       stop_requested_{false};
};

} // namespace skolla

#endif /* SKOLLA_ENGINE_CORE_SIMULATION_WORKER_H */
