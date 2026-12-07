# `offline-routing-core`

Autonomous C++20 / C11 ABI SDK for on-device Valhalla 3.9+ bicycle routing
(`mmap` `tiles.tar`, dedicated 16 MB stack worker `pthread`, `search_cutoff: 500`,
`steps_factor: 50.0`, canonical error `171` isolation) and deterministic multi-pack
POSIX `ustar` tar assembly (`active_tiles_<sha256[:12]>.tar`, unified `index.bin`,
`graph_epoch_id` + L0/L1 SHA-256 deduplication, `ENOSPC` + `150 MiB` WAL safety reserve,
atomic `active_version` swap, and active-session `mmap` FD pinning with `0 SIGBUS`).

- **Pure routing engine**: zero spatial hex indexing and zero rendering dependencies.
- **Dual-mode CMake**: builds standalone (`TRAVERSE_UNIFIED_BUILD=OFF`) or as an `OBJECT` library (`traverse_offline_routing_obj`) for unified host linking (`TRAVERSE_UNIFIED_BUILD=ON`).
- **Pluggable Valhalla seam**: `-DTV_ROUTE_WITH_VALHALLA=OFF` (default deterministic L2 spatial-tile router over live `mmap` pages for fast host/SwiftPM CI) or `-DTV_ROUTE_WITH_VALHALLA=ON` (`valhalla::tyr::actor_t`).

## Standalone Build & Test

```bash
cmake -S . -B build -DTRAVERSE_UNIFIED_BUILD=OFF
cmake --build build
ctest --test-dir build --output-on-failure
```

## SwiftPM Verification (macOS / iOS)

```bash
swift test
```
