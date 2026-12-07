# `offline-routing-core` C11 ABI Contract (`tv_route_core.h`)

- **ABI Version**: `TV_ROUTE_CORE_ABI_VERSION = 1u`
- **Export Prefix**: `tv_route_*` (compiled with `-fvisibility=hidden`; public symbols marked `TV_ROUTE_API`)
- **Exception Boundary**: Zero C++ exceptions cross the C11 ABI.
- **Engine Seam**: `TV_ROUTE_WITH_VALHALLA=OFF` (default host/SwiftPM CI deterministic L2 spatial-tile router over live `mmap` pages) or `TV_ROUTE_WITH_VALHALLA=ON` (`valhalla::tyr::actor_t` on `mjolnir.tile_extract`).

## Constants & Defaults

- `TV_ROUTE_DEFAULT_WAL_RESERVE_BYTES` = `150 MiB` (`157,286,400` bytes)
- `TV_ROUTE_DEFAULT_SEARCH_CUTOFF_M` / `TV_ROUTE_MAX_SEARCH_CUTOFF_M` = `500.0` m
- `TV_ROUTE_DEFAULT_STEPS_FACTOR` = `50.0`
- `TV_ROUTE_ACTOR_STACK_SIZE_BYTES` = `16 MiB` (`16,777,216` bytes)

## Status Codes (`tv_route_status_t`)

| Code | Value | Meaning |
| --- | --- | --- |
| `TV_ROUTE_OK` | `0` | Success. |
| `TV_ROUTE_ERR_INVALID_ARG` | `1` | Null pointer, out-of-range WGS84 coordinate, invalid level, or bad parameter. |
| `TV_ROUTE_ERR_OUT_OF_MEMORY` | `2` | Allocation failure. |
| `TV_ROUTE_ERR_IO` | `3` | Filesystem, `mmap`, or `fsync` I/O failure. |
| `TV_ROUTE_ERR_NO_PATH` | `4` | Waypoints snapped to disconnected installed Level 2 tiles. |
| `TV_ROUTE_ERR_EPOCH_MISMATCH` | `5` | Mismatched `graph_epoch_id` or divergent SHA-256 bytes on a shared L0/L1 ancestor tile. |
| `TV_ROUTE_ERR_NO_SPACE` / `TV_ROUTE_ERR_ENOSPC` | `6` | Insufficient free disk space (`< estimated_tar_bytes + wal_reserve_bytes`) or kernel `ENOSPC`. |
| `TV_ROUTE_ERR_CORRUPT_ARCHIVE` | `7` | Non-512-byte-aligned tar, bad POSIX `ustar` checksum, missing/malformed `index.bin`, or empty tile set. |
| `TV_ROUTE_ERR_NOT_FOUND` | `8` | Missing input pack archive, tile extract, or `active_version` file. |
| `TV_ROUTE_ERR_INTERNAL` | `9` | Unexpected internal/thread error. |
| `TV_ROUTE_ERR_NO_SUITABLE_EDGES` | `171` | Canonical Valhalla error `171`: no installed Level 2 graph edges within `search_cutoff_m` (`<= 500 m`). |

## Public Symbols (`v0.2.0`)

| Symbol | Signature | Semantics |
| --- | --- | --- |
| `tv_route_abi_version` | `uint32_t tv_route_abi_version(void)` | Returns `TV_ROUTE_CORE_ABI_VERSION` (`1u`). |
| `tv_route_buffer_alloc` | `tv_route_status_t tv_route_buffer_alloc(size_t len, tv_route_buffer_t* out_buf)` | Allocates a zero-initialized byte buffer owned by the SDK allocator. |
| `tv_route_buffer_free` | `void tv_route_buffer_free(tv_route_buffer_t* buf)` | Frees a buffer allocated by `tv_route_*` and resets fields to zero. |
| `tv_route_tile_id_for_lat_lon` | `tv_route_status_t tv_route_tile_id_for_lat_lon(double lat, double lon, uint8_t level, uint32_t* out_tile_index, uint32_t* out_packed_graph_id)` | Computes canonical Valhalla tile index and packed GraphId `(tile_index << 3) \| level`. |
| `tv_route_assemble_packs` | `tv_route_status_t tv_route_assemble_packs(const tv_route_pack_input_t* packs, size_t pack_count, const char* output_dir, uint64_t wal_reserve_bytes, uint64_t override_free_bytes, tv_route_assembly_result_t* out_result)` | Deterministically assembles 1+ POSIX `ustar` packs into `active_tiles_<sha256[:12]>.tar` with unified member #0 `index.bin` (`<QII`), stripping embedded `index.bin`, verifying `graph_epoch_id` + L0/L1 SHA-256, enforcing `150 MiB` WAL reserve, and atomically swapping `active_version`. |
| `tv_route_read_active_version` | `tv_route_status_t tv_route_read_active_version(const char* output_dir, char* out_filename, size_t out_filename_cap, size_t* out_len)` | Reads the active tar filename from `<output_dir>/active_version`. |
| `tv_route_actor_open` | `tv_route_status_t tv_route_actor_open(const char* tiles_tar_path, tv_route_actor_t** out_actor)` | Opens a pinned read-only `mmap` FD on `active_tiles_*.tar`, parses member #0 `index.bin`, and spawns a dedicated `16 MiB` stack worker `pthread`. |
| `tv_route_actor_close` | `void tv_route_actor_close(tv_route_actor_t* actor)` | Cleanly stops the worker `pthread`, calls `munmap` and `close(fd)`, and releases the actor without blocking sibling actors. |
| `tv_route_actor_tile_count` | `tv_route_status_t tv_route_actor_tile_count(const tv_route_actor_t* actor, uint32_t* out_count)` | Returns the number of indexed tiles parsed from `index.bin`. |
| `tv_route_actor_worker_stack_size` | `tv_route_status_t tv_route_actor_worker_stack_size(const tv_route_actor_t* actor, size_t* out_stack_bytes)` | Returns the verified worker `pthread` stack size (`>= 16 MiB`). |
| `tv_route_actor_route` | `tv_route_status_t tv_route_actor_route(tv_route_actor_t* actor, const tv_route_request_t* req, tv_route_response_t* out_resp)` | Computes an offline bicycle route serialized on the worker `pthread` (`search_cutoff_m <= 500`, `steps_factor = 50.0`). |
| `tv_route_response_free` | `void tv_route_response_free(tv_route_response_t* resp)` | Releases heap-owned `geometry_points` and `polyline6` inside `tv_route_response_t`. |
| `tv_route_actor_locate` | `tv_route_status_t tv_route_actor_locate(tv_route_actor_t* actor, double lat, double lon, double search_cutoff_m, tv_route_locate_result_t* out_loc)` | Strictly Level 2 spatial locate within `search_cutoff_m <= 500 m` (returns `171` on uninstalled tiles with zero L0/L1 leakage). |
| `tv_route_actor_trace_attributes` | `tv_route_status_t tv_route_actor_trace_attributes(tv_route_actor_t* actor, const tv_route_trace_request_t* req, tv_route_trace_result_t* out_res)` | Maps a coordinate shape against installed Level 2 tiles on the worker `pthread`. |
| `tv_route_trace_result_free` | `void tv_route_trace_result_free(tv_route_trace_result_t* res)` | Releases heap-owned `tile_ids` inside `tv_route_trace_result_t`. |

### Zero-Coupling Typed C11 Logging & `Valhalla midgard` Clamp (`ADR-006`, added in `v0.2.0`)

| Symbol | Signature | Semantics |
| --- | --- | --- |
| `tv_route_log_register_sink` | `tv_route_status_t tv_route_log_register_sink(tv_route_log_sink_fn fn, void* ctx)` | Registers one-time immutable process-lifetime `128 B` POD log sink strictly before opening any actor (`TV_ROUTE_ERR_INVALID_ARG` on repeat). |
| `tv_route_log_set_channel_level` | `void tv_route_log_set_channel_level(uint16_t channel_id, tv_route_log_level_t min_level)` | Atomically updates minimum emit level per channel (`sdk.route.midgard` enforces runtime profile floor). |
| `tv_route_log_get_channel_level` | `tv_route_log_level_t tv_route_log_get_channel_level(uint16_t channel_id)` | Reads current effective atomic minimum emit level for a channel. |
| `tv_route_log_set_runtime_profile` | `void tv_route_log_set_runtime_profile(tv_route_log_profile_t profile)` | Sets Release (`midgard` hard-clamped to `ERROR`), Beta/Diagnostic (`WARN`), or Debug (`DEBUG`). |
| `tv_route_midgard_ingest_message` | `void tv_route_midgard_ingest_message(tv_route_log_level_t severity, const char* raw_message, int32_t code)` | Discards raw free text/coordinates and maps `Valhalla midgard` signatures into numeric `sdk.route.midgard` events under the Release `ERROR` clamp. |
| `tv_route_log_event_name` | `const char* tv_route_log_event_name(uint16_t event_id)` | Static compile-time event dictionary decoder (zero allocation, never returns `NULL`). |
| `tv_route_log_channel_name` | `const char* tv_route_log_channel_name(uint16_t channel_id)` | Static compile-time channel dictionary decoder (zero allocation, never returns `NULL`). |
| `tv_route_log_key_name` | `const char* tv_route_log_key_name(uint16_t key_id)` | Static compile-time KV key dictionary decoder (zero allocation, never returns `NULL`; fields carry `sensitivity = NONE\|GEO\|PHI\|PATH`). |
| `tv_route_log_dict_version` | `uint16_t tv_route_log_dict_version(void)` | Returns `TV_ROUTE_LOG_DICT_VERSION` (`1u`). |
