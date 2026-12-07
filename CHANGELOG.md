# Changelog

## 0.1.0 — Walking Skeleton

- Implemented pure C++20 deterministic multi-pack POSIX `ustar` tar assembler (`tv_route_assemble_packs`, `tv_route_read_active_version`) with built-in SHA-256, `graph_epoch_id` enforcement, L0/L1 ancestor byte-equality deduplication, embedded `index.bin` stripping, unified `<QII` `index.bin` generation, `150 MiB` WAL safety reserve `ENOSPC` guard, and atomic `active_version` swap.
- Implemented serialized `RouterActor` (`tv_route_actor_open/close/route/locate/trace_attributes/tile_count/worker_stack_size`) on a dedicated `16 MiB` stack worker `pthread` with pinned read-only `mmap` FD (`0 SIGBUS` after `unlink(v1)`), strict Level 2 `search_cutoff <= 500 m` / error `171` isolation, `steps_factor: 50.0`, and pluggable `TV_ROUTE_WITH_VALHALLA=OFF|ON` seam.
- Added C++20 TDD unit/integration tests, full Swift wrapper (`OfflineRoutingCore`), XCTest suite, and end-to-end `examples/demo-app/` live atomic swap & dual-actor verification.
