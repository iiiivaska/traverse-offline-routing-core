# Changelog

## 1.0.0 — 2026-12-09

- Verified static Android NDK r28 `Valhalla 3.9.3` SDK integration under `TV_ROUTE_WITH_VALHALLA=ON` (including explicit `<cerrno>` / `errno` handling in `src/router_actor.cpp`).
- Added standalone CMake sanitizer toggles (`TV_ROUTE_ENABLE_ASAN`, `TV_ROUTE_ENABLE_TSAN`) and achieved clean `.clang-tidy` and ASan/UBSan/LSan/TSan verification across `RouterActor`, multi-pack tar assembly, and Valhalla JSON parser tests.
- Promoted the `tv_route_*` C11 ABI (`TV_ROUTE_CORE_ABI_VERSION = 1u`) to stable `v1.0.0` for Split-Push release.

## 0.2.1

- Updated `route_log.cpp` to match the Valhalla 3.9.3 `LogLevel` enum.

## 0.2.0

- Added autonomous zero-coupling C11 typed log sink (`tv_route_log_register_sink`, `tv_route_log_set_channel_level`, `tv_route_log_get_channel_level`, `tv_route_log_event_name`, `tv_route_log_channel_name`, `tv_route_log_key_name`, `tv_route_log_dict_version`) with fixed `128 B` POD `tv_route_log_record_t` records, numeric `sdk.route.*` channels, and mandatory per-field `sensitivity = NONE|GEO|PHI|PATH` (`ADR-006`).
- Added `Valhalla midgard` log capture and Release `ERROR` hard clamp (`tv_route_log_set_runtime_profile`, `tv_route_midgard_ingest_message`), discarding raw free-form text and coordinates before mapping to typed numeric events.

## 0.1.0 — Walking Skeleton

- Implemented pure C++20 deterministic multi-pack POSIX `ustar` tar assembler (`tv_route_assemble_packs`, `tv_route_read_active_version`) with built-in SHA-256, `graph_epoch_id` enforcement, L0/L1 ancestor byte-equality deduplication, embedded `index.bin` stripping, unified `<QII` `index.bin` generation, `150 MiB` WAL safety reserve `ENOSPC` guard, and atomic `active_version` swap.
- Implemented serialized `RouterActor` (`tv_route_actor_open/close/route/locate/trace_attributes/tile_count/worker_stack_size`) on a dedicated `16 MiB` stack worker `pthread` with pinned read-only `mmap` FD (`0 SIGBUS` after `unlink(v1)`), strict Level 2 `search_cutoff <= 500 m` / error `171` isolation, `steps_factor: 50.0`, and pluggable `TV_ROUTE_WITH_VALHALLA=OFF|ON` seam.
- Added C++20 TDD unit/integration tests, full Swift wrapper (`OfflineRoutingCore`), XCTest suite, and end-to-end `examples/demo-app/` live atomic swap & dual-actor verification.
