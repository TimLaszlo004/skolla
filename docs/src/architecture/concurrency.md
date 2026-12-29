# Concurrency, Triple Buffering & Durable Commands

Skolla is architected so the simulation thread and the host render thread **never block each other** on the hot path and perform **zero steady-state heap allocations**.

---

## Threading Model

| Entry Point | Allowed Thread | Blocking / Concurrency |
|---|---|---|
| `skolla_engine_create` / `destroy` | Any thread (e.g. background loader); must not race other calls on the *same* engine | Loads project synchronously; other engine instances keep stepping concurrently |
| `skolla_engine_push_input` | Single input producer thread | Lock-free batch copy; never blocks; returns `SKOLLA_ERR_QUEUE_FULL` on overflow |
| `skolla_engine_push_poses` | Single pose producer thread | Lock-free batch copy; never blocks; returns `SKOLLA_ERR_QUEUE_FULL` on overflow |
| `skolla_engine_step` | Simulation thread (or internal `SimulationWorker`) | Concurrent with `push_input`, `push_poses`, and `swap_and_poll` |
| `skolla_engine_swap_and_poll` | Host render / poll thread | Wait-free mailbox swap + durable command drain |

### Synchronous vs. Async Simulation Mode

- **Default (`SKOLLA_CONFIG_NONE`)**: The host calls `skolla_engine_step(dt)` directly each frame. Fixed physics runs at 60 Hz inside the accumulator, and render poses interpolate smoothly to the host's exact display refresh rate (e.g. 120 Hz or 144 Hz).
- **Async Worker (`SKOLLA_CONFIG_ASYNC_SIM_THREAD`)**: The engine spawns an internal `SimulationWorker` thread paced at 60 Hz via `steady_clock` + condition variable. Calling `skolla_engine_step()` manually while the worker is active returns `SKOLLA_ERR_INVALID_ARGUMENT`. (Unavailable on threadless WebGL.)

---

## Frame Pipeline Architecture

```text
Host Input Thread                 Simulation Thread                    Host Render Thread
-----------------                 -----------------                    ------------------
push_input()  ---> [InputQueue SPSC (2048)] --+
push_poses()  ---> [PoseQueue  SPSC (512) ] --+
                                              v
                                      step(delta_time)
                                        |-- drain rings
                                        |-- systems + physics + anim + UI
                                        |-- write FrameBuffer[write_idx_]
                                        |-- stamp & push CommandChunk ---> [pending_cmd_head_]
                                        +-- atomic exchange -------------> [   mailbox_      ]
                                                                                  |
                                                                                  v
                                                                       swap_and_poll(&snap)
                                                                         |-- swap mailbox_ <-> read_idx_
                                                                         |-- steal & FIFO-order chunks
                                                                         +-- release chunks <= read_frame
```

---

## Cache-Line-Padded SPSC Queues (`src/core/input_queue.h`)

`SpscQueue<T, Capacity>` implements a power-of-two ring buffer for trivially copyable POD structs (`InputQueue` = 2048 slots of 32 B; `PoseQueue` = 512 slots of 48 B):

- Producer state (`tail_`, `head_cache_`, `dropped_`), consumer state (`head_`, `tail_cache_`), and the ring storage `slots_` are separated onto distinct **64-byte cache lines** to prevent false sharing.
- `try_push_batch` and `drain_batch` transfer an entire frame's events with at most two `memcpy` calls and a **single** `memory_order_release` store.
- **Overflow recovery**: If `InputQueue` overflows, `push_input` drops the excess and returns `SKOLLA_ERR_QUEUE_FULL`. On the next `step()`, the engine logs the drop and cleanly releases all held keys (in both gameplay and UI, without triggering clicks) so a lost `RELEASE` event can never leave a key stuck.

---

## Wait-Free Triple Buffering (`src/core/snapshot_manager.h`)

Three pre-warmed `FrameBuffer` instances rotate across three roles:

1. **`write_idx_`** — exclusively owned by the simulation thread during `step()`.
2. **`read_idx_`** — exclusively owned by the host thread between `swap_and_poll()` calls.
3. **`mailbox_`** — atomic slot holding the latest completed buffer index plus a `kDirtyBit`.

Key properties:
- **Never flips backward**: `poll()` swaps `read_idx_` with `mailbox_` *only* when `kDirtyBit` is set. Calling `swap_and_poll()` repeatedly without an intervening `step()` keeps the host on its current `read_idx_` and returns `command_count = 0`.
- **Warmed capacity**: `FrameBuffer::clear()` clears vector sizes while retaining allocated capacity, so steady-state frames perform zero heap allocations.

---

## Durable Command Channel

State snapshots are *latest-wins* (if simulation ticks twice before the host polls, the intermediate transform frame is superseded). **Commands cannot be dropped** — missing an `INSTANTIATE`, `DESTROY`, `REGISTER_ASSET`, or `AUDIO_PLAY` would corrupt host state.

Skolla solves this with a separate wait-free durable channel inside `SnapshotManager`:

1. Whenever a command is emitted during a tick, it appends into a lazily acquired/recycled `CommandChunk` (zero allocations when a tick emits no commands).
2. At `commit_write(frame_index)`, any non-empty chunk is stamped with `frame_index` and pushed onto an atomic singly-linked stack (`pending_cmd_head_`). Because there is a single producer (simulation) and a single consumer (host) that atomically steals the entire list (`exchange(nullptr)`), it is **ABA-free**.
3. On `poll()`, the host steals `pending_cmd_head_`, reverses the LIFO stack into a host-owned FIFO queue, and drains **only** chunks where `chunk.frame_index <= read_snapshot.frame_index`.
4. Arena offsets inside commands are patched into the consolidated `host_string_arena_`, and drained chunks are returned to the simulation thread through a lock-free SPSC recycle ring.

This guarantees commands are:
- **Never dropped** (even when simulation outpaces rendering)
- **Never replayed** (even when rendering outpaces simulation)
- **Never delivered ahead of the state frame** that produced them

---

## Fork/Join Worker Pool (`src/core/worker_pool.h`)

For CPU-heavy parallel fan-out (such as evaluating skeletal rigs when a frame has `>= 1024` joints), `WorkerPool::acquire()` provides a process-wide ref-counted pool of up to **3 worker threads** (joining cleanly when the last engine releases it, and compiling to a no-op on threadless WebGL). `try_run()` is allocation-free and falls back to inline execution if another engine currently owns the pool.
