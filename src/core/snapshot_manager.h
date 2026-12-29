/**
 * @file snapshot_manager.h
 * @brief Triple-buffered, wait-free state snapshots + durable lock-free
 *        command channel (plan rule 4.2).
 *
 * WHY triple buffering instead of double buffering:
 *  - With only 2 buffers, an async simulation worker thread writing frame
 *    N+1 into buffer B would race against a concurrent host poll flipping
 *    to buffer B.
 *  - With 3 buffers (`read_idx_`, `mailbox_`, `write_idx_`), the simulation
 *    exclusively owns `write_idx_` (safe to mutate and grow vectors) and the
 *    host exclusively owns `read_idx_` (safe to read across the entire render
 *    frame). Atomic exchange on `mailbox_` hands off completed frames with
 *    zero mutexes and zero data races.
 *  - Repeated polls without an intervening step keep `read_idx_` intact
 *    (never flip backward to stale state).
 *
 * WHY a separate durable command channel:
 *  - Transform/UI/bone state is idempotent (frame N+1 supersedes frame N),
 *    so overwriting an unpolled mailbox state slot is desirable.
 *  - Lifecycle/asset/haptic commands are deltas: they must NEVER be lost if
 *    step() runs multiple times before swap_and_poll(), and NEVER replayed if
 *    swap_and_poll() runs without an intervening step.
 *  - Each step with non-empty commands pushes a CommandChunk onto an atomic
 *    single-producer stack (`pending_cmd_head_`). Host poll steals the whole
 *    chain in one atomic exchange, reverses it to FIFO order, flattens into
 *    host-owned buffers, and recycles the chunks via a lock-free SPSC ring.
 *    Steady-state frames with 0 commands perform zero allocations.
 */

#ifndef SKOLLA_ENGINE_CORE_SNAPSHOT_MANAGER_H
#define SKOLLA_ENGINE_CORE_SNAPSHOT_MANAGER_H

#include <atomic>
#include <cstdint>
#include <string_view>
#include <vector>

#include "core/input_queue.h"
#include "skolla_engine/skolla_engine_c_api.h"

namespace skolla {

class SnapshotManager {
public:
    /**
     * @brief One complete state snapshot slot (transforms, batches, bones, UI).
     */
    struct FrameBuffer {
        std::vector<SkollaRenderTransform> transforms;
        std::vector<SkollaRenderBatch>     batches;
        std::vector<SkollaBoneMatrix>      bone_matrices;
        std::vector<SkollaUIVertex>        ui_vertices;
        std::vector<uint32_t>            ui_indices;
        std::vector<SkollaUIDrawCommand>   ui_commands;
        SkollaFrameSnapshot                snapshot{};

        /** @brief Empties every array while retaining warmed capacity. */
        void clear() noexcept;
    };

    SnapshotManager() = default;
    ~SnapshotManager();

    SnapshotManager(const SnapshotManager&) = delete;
    SnapshotManager& operator=(const SnapshotManager&) = delete;

    /**
     * @brief Returns the simulation-owned write buffer (cleared, capacity warm).
     * @note Thread-safety: simulation thread only.
     */
    FrameBuffer& begin_write() noexcept;

    /**
     * @brief Appends a lifecycle or haptic command to the current step's
     *        durable command chunk.
     * @note Thread-safety: simulation/authoring thread only.
     */
    void push_command(const SkollaCommand& cmd);

    /**
     * @brief Appends a SKOLLA_CMD_REGISTER_ASSET command paired with its UTF-8
     *        URI into the durable command chunk.
     * @note Thread-safety: simulation/authoring thread only.
     */
    void push_register_asset(uint32_t asset_id, std::string_view uri);

    /**
     * @brief Appends a SKOLLA_CMD_CREATE_TEXTURE command paired with its
     *        width*height*4 RGBA bytes into the durable command chunk.
     * @note Thread-safety: simulation/authoring thread only.
     */
    void push_create_texture(uint32_t texture_id, uint32_t width, uint32_t height,
                             const uint8_t* rgba);

    /**
     * @brief Publishes the completed write buffer into the triple-buffer
     *        mailbox and pushes any staged commands to the durable channel.
     * @param frame_index  Monotonic step index (>= 1).
     * @note Thread-safety: simulation thread only.
     */
    void commit_write(uint64_t frame_index) noexcept;

    /**
     * @brief Acquires the latest committed state buffer (if newer) and drains
     *        all pending durable commands into host-owned storage.
     * @note Thread-safety: host render/poll thread only; concurrent with
     *       begin_write()/commit_write() on the simulation thread.
     */
    void poll(SkollaFrameSnapshot* out);

private:
    struct CommandChunk {
        std::vector<SkollaCommand> commands;
        std::vector<char>        string_arena;
        uint64_t                 frame_index = 0;
        CommandChunk*            next = nullptr;

        void clear() noexcept {
            commands.clear();
            string_arena.clear();
            frame_index = 0;
            next = nullptr;
        }
    };

    CommandChunk& ensure_staging_chunk_();

    static constexpr uint32_t kSlotMask = 0x3u;
    static constexpr uint32_t kDirtyBit = 0x4u;

    FrameBuffer buffers_[3];

    // Simulation-owned state (separate cache line from mailbox and host).
    alignas(64) uint32_t write_idx_{1};
    CommandChunk* staging_chunk_{nullptr};

    // Shared atomic handoff points.
    alignas(64) std::atomic<uint32_t> mailbox_{2};
    alignas(64) std::atomic<CommandChunk*> pending_cmd_head_{nullptr};

    // Host-owned state (only touched inside poll() and ~SnapshotManager).
    alignas(64) uint32_t read_idx_{0};
    CommandChunk*            host_pending_head_{nullptr};
    CommandChunk*            host_pending_tail_{nullptr};
    std::vector<SkollaCommand> host_commands_;
    std::vector<char>        host_string_arena_;

    // Lock-free SPSC recycle ring: host pushes spent chunks, sim pops them.
    SpscQueue<CommandChunk*, 64u> recycle_chunks_;
};

} // namespace skolla

#endif /* SKOLLA_ENGINE_CORE_SNAPSHOT_MANAGER_H */
