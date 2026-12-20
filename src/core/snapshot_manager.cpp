/**
 * @file snapshot_manager.cpp
 * @brief Implementation of the double-buffered snapshot storage.
 */

#include "snapshot_manager.h"

#include <cstring>

namespace meta {

void SnapshotManager::FrameBuffer::clear() {
    // clear() (not shrink/free) keeps the warmed capacity: after the first
    // frames the hot path performs zero heap allocations.
    transforms.clear();
    bone_matrices.clear();
    ui_vertices.clear();
    ui_indices.clear();
    ui_commands.clear();
    commands.clear();
    string_arena.clear();
}

SnapshotManager::FrameBuffer& SnapshotManager::begin_write() {
    // Write side = the buffer the host is NOT reading. published_ only ever
    // holds 0 or 1, so this is always the other one.
    return buffers_[1 - published_.load(std::memory_order_relaxed)];
}

void SnapshotManager::publish() {
    FrameBuffer& fb = buffers_[1 - published_.load(std::memory_order_relaxed)];

    // Assemble the C-ABI view: POD struct of raw pointers into our own
    // storage. data() on an empty vector may return nullptr - that is a
    // legal snapshot value; hosts must honor the count fields.
    fb.snapshot.transforms = fb.transforms.empty() ? nullptr : fb.transforms.data();
    fb.snapshot.transform_count = static_cast<uint32_t>(fb.transforms.size());
    fb.snapshot.bone_matrices = fb.bone_matrices.empty() ? nullptr : fb.bone_matrices.data();
    fb.snapshot.bone_matrix_count = static_cast<uint32_t>(fb.bone_matrices.size());
    fb.snapshot.ui_vertices = fb.ui_vertices.empty() ? nullptr : fb.ui_vertices.data();
    fb.snapshot.ui_vertex_count = static_cast<uint32_t>(fb.ui_vertices.size());
    fb.snapshot.ui_indices = fb.ui_indices.empty() ? nullptr : fb.ui_indices.data();
    fb.snapshot.ui_index_count = static_cast<uint32_t>(fb.ui_indices.size());
    fb.snapshot.ui_commands = fb.ui_commands.empty() ? nullptr : fb.ui_commands.data();
    fb.snapshot.ui_command_count = static_cast<uint32_t>(fb.ui_commands.size());
    fb.snapshot.commands = fb.commands.empty() ? nullptr : fb.commands.data();
    fb.snapshot.command_count = static_cast<uint32_t>(fb.commands.size());
    fb.snapshot.string_arena = fb.string_arena.empty() ? nullptr : fb.string_arena.data();
    fb.snapshot.string_arena_size = static_cast<uint32_t>(fb.string_arena.size());

    // The single atomic frame-boundary flip. Release ordering pairs with the
    // acquire load in published_snapshot(): the assembled POD (and every
    // payload write before it) is visible to the host before the flip is.
    published_.store(1 - published_.load(std::memory_order_relaxed), std::memory_order_release);
}

const MetaFrameSnapshot& SnapshotManager::published_snapshot() const {
    return buffers_[published_.load(std::memory_order_acquire)].snapshot;
}

} // namespace meta
