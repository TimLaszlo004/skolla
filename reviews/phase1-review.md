# Phase 1 Code Review: open items

Scope: Phase 1 of `meta-game-engine-implementation-plan.md`. Only items still
open are listed. None affects correctness today.

- `batch_lookup_` and `batch_buckets_` never shrink; they grow with every
  distinct `asset_id` ever seen. Kept on purpose so steady-state steps do not
  allocate. Revisit if a game streams many short-lived asset ids.
- Stats counters are `uint32_t` and wrap in long sessions (input counters after
  about 6 days at 8,000 events per second). Diagnostics only; nothing depends on
  them.
- `DemoState::time` is written but never read (demo placeholder, goes away in
  Phase 3).
