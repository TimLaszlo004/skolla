/**
 * @file snapshot_manager.cpp
 * @brief Triple-buffered wait-free snapshot & durable command channel.
 */

#include "core/snapshot_manager.h"

namespace skolla {

void SnapshotManager::FrameBuffer::clear() noexcept {
    transforms.clear();
    batches.clear();
    bone_matrices.clear();
    ui_vertices.clear();
    ui_indices.clear();
    ui_commands.clear();
}

SnapshotManager::~SnapshotManager() {
    delete staging_chunk_;
    staging_chunk_ = nullptr;

    CommandChunk* head = pending_cmd_head_.exchange(nullptr, std::memory_order_acquire);
    while (head != nullptr) {
        CommandChunk* next = head->next;
        delete head;
        head = next;
    }

    while (host_pending_head_ != nullptr) {
        CommandChunk* next = host_pending_head_->next;
        delete host_pending_head_;
        host_pending_head_ = next;
    }
    host_pending_tail_ = nullptr;

    CommandChunk* recycled = nullptr;
    while (recycle_chunks_.try_pop(recycled)) {
        delete recycled;
    }
}

SnapshotManager::FrameBuffer& SnapshotManager::begin_write() noexcept {
    FrameBuffer& fb = buffers_[write_idx_];
    fb.clear();
    return fb;
}

SnapshotManager::CommandChunk& SnapshotManager::ensure_staging_chunk_() {
    if (staging_chunk_ == nullptr) {
        CommandChunk* recycled = nullptr;
        if (recycle_chunks_.try_pop(recycled) && recycled != nullptr) {
            staging_chunk_ = recycled;
        } else {
            staging_chunk_ = new CommandChunk();
        }
    }
    return *staging_chunk_;
}

void SnapshotManager::push_command(const SkollaCommand& cmd) {
    ensure_staging_chunk_().commands.push_back(cmd);
}

void SnapshotManager::push_register_asset(uint32_t asset_id, std::string_view uri) {
    CommandChunk& chunk = ensure_staging_chunk_();
    const uint32_t offset = static_cast<uint32_t>(chunk.string_arena.size());
    chunk.string_arena.insert(chunk.string_arena.end(), uri.begin(), uri.end());
    chunk.string_arena.push_back('\0');

    SkollaCommand cmd{};
    cmd.type = static_cast<uint32_t>(SKOLLA_CMD_REGISTER_ASSET);
    cmd.handle_id = asset_id;
    cmd.secondary_id = 0u;
    cmd.payload = offset;
    chunk.commands.push_back(cmd);
}

void SnapshotManager::push_create_texture(uint32_t texture_id, uint32_t width, uint32_t height,
                                          const uint8_t* rgba) {
    CommandChunk& chunk = ensure_staging_chunk_();
    const size_t bytes = static_cast<size_t>(width) * height * 4u;
    const uint32_t offset = static_cast<uint32_t>(chunk.string_arena.size());
    const char* pixels = reinterpret_cast<const char*>(rgba);
    chunk.string_arena.insert(chunk.string_arena.end(), pixels, pixels + bytes);

    SkollaCommand cmd{};
    cmd.type = static_cast<uint32_t>(SKOLLA_CMD_CREATE_TEXTURE);
    cmd.handle_id = texture_id;
    cmd.secondary_id = (width << 16u) | height;
    cmd.payload = offset;
    chunk.commands.push_back(cmd);
}

void SnapshotManager::commit_write(uint64_t frame_index) noexcept {
    FrameBuffer& fb = buffers_[write_idx_];

    fb.snapshot.transforms = fb.transforms.empty() ? nullptr : fb.transforms.data();
    fb.snapshot.batches = fb.batches.empty() ? nullptr : fb.batches.data();
    fb.snapshot.bone_matrices = fb.bone_matrices.empty() ? nullptr : fb.bone_matrices.data();
    fb.snapshot.ui_vertices = fb.ui_vertices.empty() ? nullptr : fb.ui_vertices.data();
    fb.snapshot.ui_indices = fb.ui_indices.empty() ? nullptr : fb.ui_indices.data();
    fb.snapshot.ui_commands = fb.ui_commands.empty() ? nullptr : fb.ui_commands.data();
    fb.snapshot.commands = nullptr;
    fb.snapshot.string_arena = nullptr;

    fb.snapshot.frame_index = frame_index;
    fb.snapshot.transform_count = static_cast<uint32_t>(fb.transforms.size());
    fb.snapshot.batch_count = static_cast<uint32_t>(fb.batches.size());
    fb.snapshot.bone_matrix_count = static_cast<uint32_t>(fb.bone_matrices.size());
    fb.snapshot.ui_vertex_count = static_cast<uint32_t>(fb.ui_vertices.size());
    fb.snapshot.ui_index_count = static_cast<uint32_t>(fb.ui_indices.size());
    fb.snapshot.ui_command_count = static_cast<uint32_t>(fb.ui_commands.size());
    fb.snapshot.command_count = 0u;
    fb.snapshot.string_arena_size = 0u;

    // Publish durable commands BEFORE flipping the state mailbox so every
    // chunk with frame_index <= N is visible once poll() acquires frame N.
    // Stamping frame_index allows poll() to hold back any N+1 chunk that
    // raced in after mailbox acquisition, preventing DESTROY from arriving
    // ahead of the state frame that removes the entity.
    if (staging_chunk_ != nullptr && !staging_chunk_->commands.empty()) {
        CommandChunk* chunk = staging_chunk_;
        staging_chunk_ = nullptr;
        chunk->frame_index = frame_index;
        CommandChunk* old_head = pending_cmd_head_.load(std::memory_order_relaxed);
        do {
            chunk->next = old_head;
        } while (!pending_cmd_head_.compare_exchange_weak(
            old_head, chunk, std::memory_order_release, std::memory_order_relaxed));
    }

    // Wait-free triple-buffer handoff: simulation receives the old mailbox
    // slot for its next write; host will acquire this slot on its next poll.
    const uint32_t prev = mailbox_.exchange(write_idx_ | kDirtyBit, std::memory_order_acq_rel);
    write_idx_ = prev & kSlotMask;
}

void SnapshotManager::poll(SkollaFrameSnapshot* out) {
    // 1) Acquire the newest state slot if one was committed since last poll.
    //    If not, stay on `read_idx_` (never flip backward to an older frame).
    const uint32_t m = mailbox_.load(std::memory_order_relaxed);
    if ((m & kDirtyBit) != 0u) {
        const uint32_t prev = mailbox_.exchange(read_idx_, std::memory_order_acq_rel);
        read_idx_ = prev & kSlotMask;
    }

    const uint64_t read_frame = buffers_[read_idx_].snapshot.frame_index;

    // 2) Steal newly published chunks, reverse LIFO -> chronological FIFO, and
    //    append to the host-owned FIFO.
    CommandChunk* head = pending_cmd_head_.exchange(nullptr, std::memory_order_acq_rel);
    if (head != nullptr) {
        CommandChunk* ordered_head = nullptr;
        CommandChunk* ordered_tail = head;
        while (head != nullptr) {
            CommandChunk* next = head->next;
            head->next = ordered_head;
            ordered_head = head;
            head = next;
        }
        ordered_tail->next = nullptr;

        if (host_pending_tail_ != nullptr) {
            host_pending_tail_->next = ordered_head;
            host_pending_tail_ = ordered_tail;
        } else {
            host_pending_head_ = ordered_head;
            host_pending_tail_ = ordered_tail;
        }
    }

    // 3) Release only chunks whose frame_index <= read_frame. Any chunk
    //    belonging to a future frame stays buffered until a subsequent poll()
    //    acquires that state frame.
    host_commands_.clear();
    host_string_arena_.clear();

    // Publish the state view before anything below can throw: a failed poll
    // must still leave the host pointing at the buffer it now owns.
    *out = buffers_[read_idx_].snapshot;

    // Reserve for every releasable chunk before consuming any of them, so an
    // allocation failure leaves all commands queued for the next poll.
    size_t command_total = 0u;
    size_t arena_total = 0u;
    for (const CommandChunk* c = host_pending_head_;
         c != nullptr && c->frame_index <= read_frame; c = c->next) {
        command_total += c->commands.size();
        arena_total += c->string_arena.size();
    }
    host_commands_.reserve(command_total);
    host_string_arena_.reserve(arena_total);

    while (host_pending_head_ != nullptr && host_pending_head_->frame_index <= read_frame) {
        CommandChunk* chunk = host_pending_head_;
        host_pending_head_ = chunk->next;
        if (host_pending_head_ == nullptr) {
            host_pending_tail_ = nullptr;
        }

        const uint32_t arena_base = static_cast<uint32_t>(host_string_arena_.size());
        if (!chunk->string_arena.empty()) {
            host_string_arena_.insert(host_string_arena_.end(),
                                      chunk->string_arena.begin(),
                                      chunk->string_arena.end());
        }
        for (SkollaCommand cmd : chunk->commands) {
            if (cmd.type == static_cast<uint32_t>(SKOLLA_CMD_REGISTER_ASSET) ||
                cmd.type == static_cast<uint32_t>(SKOLLA_CMD_CREATE_TEXTURE)) {
                cmd.payload += arena_base;
            }
            host_commands_.push_back(cmd);
        }
        chunk->clear();
        if (!recycle_chunks_.try_push(chunk)) {
            delete chunk;
        }
    }

    // 4) Attach the drained commands (all pointers valid until next poll).
    out->commands = host_commands_.empty() ? nullptr : host_commands_.data();
    out->command_count = static_cast<uint32_t>(host_commands_.size());
    out->string_arena = host_string_arena_.empty() ? nullptr : host_string_arena_.data();
    out->string_arena_size = static_cast<uint32_t>(host_string_arena_.size());
}

} // namespace skolla
