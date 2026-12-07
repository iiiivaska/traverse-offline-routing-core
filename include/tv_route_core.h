#ifndef TV_ROUTE_CORE_H
#define TV_ROUTE_CORE_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define TV_ROUTE_CORE_ABI_VERSION 1u

#define TV_ROUTE_DEFAULT_WAL_RESERVE_BYTES 157286400ull /* 150 MiB */
#define TV_ROUTE_DEFAULT_SEARCH_CUTOFF_M 500.0
#define TV_ROUTE_MAX_SEARCH_CUTOFF_M 500.0
#define TV_ROUTE_DEFAULT_STEPS_FACTOR 50.0
#define TV_ROUTE_ACTOR_STACK_SIZE_BYTES 16777216u /* 16 MiB */

#if defined(_WIN32) || defined(__CYGWIN__)
#  define TV_ROUTE_API __declspec(dllexport)
#elif defined(__GNUC__) || defined(__clang__)
#  define TV_ROUTE_API __attribute__((visibility("default")))
#else
#  define TV_ROUTE_API
#endif

typedef enum tv_route_status_t {
    TV_ROUTE_OK = 0,
    TV_ROUTE_ERR_INVALID_ARG = 1,
    TV_ROUTE_ERR_OUT_OF_MEMORY = 2,
    TV_ROUTE_ERR_IO = 3,
    TV_ROUTE_ERR_NO_PATH = 4,
    TV_ROUTE_ERR_EPOCH_MISMATCH = 5,
    TV_ROUTE_ERR_ENOSPC = 6,
    TV_ROUTE_ERR_NO_SPACE = 6,
    TV_ROUTE_ERR_CORRUPT_ARCHIVE = 7,
    TV_ROUTE_ERR_NOT_FOUND = 8,
    TV_ROUTE_ERR_INTERNAL = 9,
    TV_ROUTE_ERR_NO_SUITABLE_EDGES = 171
} tv_route_status_t;

typedef struct tv_route_buffer_t {
    uint8_t* data;
    size_t len;
} tv_route_buffer_t;

typedef struct tv_route_pack_input_t {
    const char* tar_path;
    const char* graph_epoch_id;
} tv_route_pack_input_t;

typedef struct tv_route_assembly_result_t {
    char combined_tar_path[512];
    char active_filename[64];
    char version_tag[16];
    uint32_t tile_count;
    uint32_t dedup_shared_tiles;
    uint32_t l0_tile_count;
    uint32_t l1_tile_count;
    uint32_t l2_tile_count;
    uint64_t tar_bytes;
} tv_route_assembly_result_t;

typedef struct tv_route_actor_t tv_route_actor_t;

typedef struct tv_route_coord_t {
    double lat;
    double lon;
} tv_route_coord_t;

typedef enum tv_route_costing_t {
    TV_ROUTE_COSTING_BICYCLE = 0
} tv_route_costing_t;

typedef struct tv_route_request_t {
    const tv_route_coord_t* waypoints;
    size_t waypoint_count;
    tv_route_costing_t costing;
    double search_cutoff_m;
    double steps_factor;
} tv_route_request_t;

typedef struct tv_route_response_t {
    double distance_m;
    double duration_s;
    double max_snap_distance_m;
    uint32_t tiles_traversed;
    uint32_t point_count;
    tv_route_coord_t* geometry_points;
    char* polyline6;
} tv_route_response_t;

typedef struct tv_route_locate_result_t {
    tv_route_coord_t snapped;
    double snap_distance_m;
    uint32_t packed_tile_id;
    uint8_t tile_level;
    uint32_t tile_index;
    uint32_t tile_byte_size;
} tv_route_locate_result_t;

typedef struct tv_route_trace_request_t {
    const tv_route_coord_t* shape;
    size_t shape_count;
    double search_cutoff_m;
} tv_route_trace_request_t;

typedef struct tv_route_trace_result_t {
    double matched_distance_m;
    uint32_t matched_point_count;
    uint32_t tiles_touched;
    uint32_t* tile_ids;
} tv_route_trace_result_t;

/* Returns the compiled C11 ABI version for offline-routing-core. */
TV_ROUTE_API uint32_t tv_route_abi_version(void);

/* Allocates a zero-initialized byte buffer owned by the SDK allocator. */
TV_ROUTE_API tv_route_status_t tv_route_buffer_alloc(size_t len, tv_route_buffer_t* out_buf);

/* Releases a buffer allocated by tv_route_* APIs and resets its fields to zero. */
TV_ROUTE_API void tv_route_buffer_free(tv_route_buffer_t* buf);

/* Computes canonical Valhalla tile_index and packed GraphId ((tile_index << 3) | level) for WGS84 (lat, lon). */
TV_ROUTE_API tv_route_status_t tv_route_tile_id_for_lat_lon(
    double lat,
    double lon,
    uint8_t level,
    uint32_t* out_tile_index,
    uint32_t* out_packed_graph_id
);

/*
 * Deterministically assembles 1+ POSIX ustar pack archives into one versioned,
 * 512-byte-aligned active_tiles_<sha256[:12]>.tar with one unified member #0 index.bin (<QII).
 *
 * Enforces:
 * - Uniform graph_epoch_id across all input packs (TV_ROUTE_ERR_EPOCH_MISMATCH on mismatch).
 * - Stripping any embedded index.bin from input packs and validating ustar checksums & 512 B alignment.
 * - Canonical GraphId deduplication of shared L0/L1 ancestors with SHA-256 byte-equality checks
 *   (TV_ROUTE_ERR_EPOCH_MISMATCH on digest divergence).
 * - Preflight ENOSPC check requiring free_bytes >= estimated_tar_bytes + wal_reserve_bytes
 *   (defaults to 150 MiB when wal_reserve_bytes == 0; override_free_bytes > 0 injects a deterministic
 *   free-space limit for testing).
 * - Atomic swap: fsync(.tmp) -> rename -> atomic active_version pointer swap -> fsync(dir).
 */
TV_ROUTE_API tv_route_status_t tv_route_assemble_packs(
    const tv_route_pack_input_t* packs,
    size_t pack_count,
    const char* output_dir,
    uint64_t wal_reserve_bytes,
    uint64_t override_free_bytes,
    tv_route_assembly_result_t* out_result
);

/* Reads the active_version pointer file from output_dir into out_filename (NUL-terminated). */
TV_ROUTE_API tv_route_status_t tv_route_read_active_version(
    const char* output_dir,
    char* out_filename,
    size_t out_filename_cap,
    size_t* out_len
);

/* Opens a serialized Router Actor on a dedicated 16 MB stack pthread with a pinned read-only mmap FD. */
TV_ROUTE_API tv_route_status_t tv_route_actor_open(
    const char* tiles_tar_path,
    tv_route_actor_t** out_actor
);

/* Stops the worker pthread cleanly, munmaps the tile archive, closes the pinned FD, and frees the actor. */
TV_ROUTE_API void tv_route_actor_close(tv_route_actor_t* actor);

/* Returns the number of indexed tiles loaded from member #0 index.bin. */
TV_ROUTE_API tv_route_status_t tv_route_actor_tile_count(
    const tv_route_actor_t* actor,
    uint32_t* out_count
);

/* Returns the verified pthread stack size in bytes for the actor's dedicated worker thread. */
TV_ROUTE_API tv_route_status_t tv_route_actor_worker_stack_size(
    const tv_route_actor_t* actor,
    size_t* out_stack_bytes
);

/* Computes an offline bicycle route serialized on the actor's dedicated worker pthread. */
TV_ROUTE_API tv_route_status_t tv_route_actor_route(
    tv_route_actor_t* actor,
    const tv_route_request_t* req,
    tv_route_response_t* out_resp
);

/* Releases heap-owned fields inside tv_route_response_t and zeroes the struct. */
TV_ROUTE_API void tv_route_response_free(tv_route_response_t* resp);

/* Locates the nearest Level 2 graph tile/edge within search_cutoff_m (default/cap 500 m). */
TV_ROUTE_API tv_route_status_t tv_route_actor_locate(
    tv_route_actor_t* actor,
    double lat,
    double lon,
    double search_cutoff_m,
    tv_route_locate_result_t* out_loc
);

/* Matches an input GPS shape against installed Level 2 tiles (search_cutoff_m default/cap 500 m). */
TV_ROUTE_API tv_route_status_t tv_route_actor_trace_attributes(
    tv_route_actor_t* actor,
    const tv_route_trace_request_t* req,
    tv_route_trace_result_t* out_res
);

/* Releases heap-owned fields inside tv_route_trace_result_t and zeroes the struct. */
TV_ROUTE_API void tv_route_trace_result_free(tv_route_trace_result_t* res);

#ifdef __cplusplus
}
#endif

#endif /* TV_ROUTE_CORE_H */
