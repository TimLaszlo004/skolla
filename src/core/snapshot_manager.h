/**
 * @file snapshot_manager.h
 * @brief Double-buffered, lock-free MetaFrameSnapshot storage (plan rule 4.2).
 *
 * Memory model:
 *  - Two complete frame buffers (A/B). While the host reads the published
 *    buffer for frame N, the simulation's next step writes frame N+1 into
 *    the other buffer.
 *  - meta_engine_swap_and_poll() flips a single atomic index at the frame
 *    boundary. There is no mutex anywhere on this path: the host render
 *    thread can never stall on the Meta-Engine.
 *  - Host contract (documented on the C-ABI): snapshot pointers stay valid
 *    until the host's NEXT call to meta_engine_swap_and_poll(), i.e. the
 *    host must finish rendering frame N before polling for frame N+1.
 *
 * Buffer growth: std::vectors are cleared() but never shrunk, so after the
 * first few frames all hot-path pushes reuse warmed capacity - zero heap
 * traffic in the steady state. This is why per-frame clear (not free) was
 * chosen over a fixed arena.
 */

#ifndef META_ENGINE_CORE_SNAPSHOT_MANAGER_H
#define META_ENGINE_CORE_SNAPSHOT_MANAGER_H

#include <atomic>
#include <cstdint>
#include <vector>

#include "meta_engine/meta_engine_c_api.h"

namespace meta {

class SnapshotManager {
public:
    /**
     * @brief One complete frame buffer: all flat arrays plus the assembled
     *        C-ABI snapshot struct pointing into them.
     */
    struct FrameBuffer {
        std::vector<MetaRenderTransform> transforms;
        std::vector<MetaBoneMatrix> bone_matrices;
        std::vector<MetaUIVertex> ui_vertices;
        std::vector<uint32_t> ui_indices;
        std::vector<MetaUIDrawCommand> ui_commands;
        std::vector<MetaCommand> commands;
        std::vector<char> string_arena;
        MetaFrameSnapshot snapshot{}; // pointers into the vectors above

        /** @brief Empties every array, keeping capacity (warm for reuse). */
        void clear();
    };

    /**
     * @brief Returns the write-side buffer for the frame currently being
     *        simulated. Call once per frame, before filling.
     *
     * The write side is always the buffer that is NOT published: the host is
     * still reading the published one, so writing here cannot tear a frame
     * the host might be rasterizing.
     *
     * @note Thread-safety: simulation thread only (same thread as the
     *       matching publish()).
     */
    FrameBuffer& begin_write();

    /**
     * @brief Atomically publishes the write-side buffer so the next read
     *        returns it.
     *
     * WHY an index flip instead of swapping pointers under a lock: the flip
     * is one relaxed RMW-free store of a 32-bit index; the host's read side
     * does one acquire load. No lock is ever taken, satisfying the
     * zero-mutex-stall rule even if the host polls from its render thread.
     *
     * @note Thread-safety: frame-boundary thread only (paired with the last
     *       begin_write()).
     */
    void publish();

    /**
     * @brief Returns the most recently published snapshot.
     * @note Thread-safety: host thread only, once per frame after publish().
     *       Valid until the next publish() (host frame-boundary contract).
     */
    [[nodiscard]] const MetaFrameSnapshot& published_snapshot() const;

private:
    FrameBuffer buffers_[2];
    /** Index of the buffer currently published for the host to read. */
    std::atomic<uint32_t> published_{0};
};

} // namespace meta

#endif /* META_ENGINE_CORE_SNAPSHOT_MANAGER_H */
