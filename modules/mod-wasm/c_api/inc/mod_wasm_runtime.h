#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/*
 * Pure-C ABI over the C++23 `aerospike::wasm` runtime (`libmod_wasm.a`), consumed by
 * `as/src/base/mod_wasm.c` (server) and `aerospike-client-c/src/main/aerospike/mod_wasm.c` (client).
 *
 * General conventions:
 * - No C++ exceptions escape any function in this header.
 * - Optional `err_buf` / `err_buf_sz` out-parameters are cleared on entry (when non-NULL and > 0)
 *   and populated with a NUL-terminated diagnostic string on failure.
 * - All `mod_wasm_runtime_t*` functions are thread-safe across concurrent callers EXCEPT
 *   `mod_wasm_runtime_destroy()`, which must be externally synchronized against all other calls
 *   referencing the same `rt` handle.
 * - `mod_wasm_val_t*` handles are NOT thread-safe for concurrent mutation.
 */

/* Opaque handle owning a shared thread-safe `PluginRuntime` instance. */
typedef struct mod_wasm_runtime mod_wasm_runtime_t;
/* Opaque handle holding either an owned `Value` or a temporary borrowed read-only view. */
typedef struct mod_wasm_val mod_wasm_val_t;

/* Value tags matching `aerospike::wasm::ValueTag`. Returned by `mod_wasm_val_type()`. */
typedef enum mod_wasm_val_type_e {
    MOD_WASM_VAL_NULL = 0,       /* Null / nil value. */
    MOD_WASM_VAL_INT64 = 1,      /* Signed 64-bit integer. */
    MOD_WASM_VAL_FLOAT64 = 2,    /* IEEE-754 64-bit double. */
    MOD_WASM_VAL_BOOL = 3,       /* Boolean (`true` / `false`). */
    MOD_WASM_VAL_STRING = 4,     /* String byte payload (UTF-8 validated on wire encode/decode). */
    MOD_WASM_VAL_BLOB = 5,       /* Untyped raw byte buffer. */
    MOD_WASM_VAL_LIST = 6,       /* Ordered list of values. */
    MOD_WASM_VAL_MAP = 7,        /* Insertion-ordered list of (key, value) entries. */
    MOD_WASM_VAL_GEOJSON = 8,    /* GeoJSON string payload (UTF-8 validated on wire encode; JSON parsed on server staging). */
    MOD_WASM_VAL_TYPED_BLOB = 9, /* Aerospike subtype-tagged raw byte payload. */
} mod_wasm_val_type_t;

/* Return codes returned by C host callbacks (`mod_wasm_record_ops_t` / `mod_wasm_stream_ops_t`),
 * matching `aerospike::wasm::HostError`. Unrecognized codes map to `HostError::kInternal`. */
typedef enum mod_wasm_host_err_e {
    MOD_WASM_HOST_OK = 0,                    /* Callback succeeded. */
    MOD_WASM_HOST_ERR_INTERNAL = -1,         /* Host internal error. */
    MOD_WASM_HOST_ERR_NOT_FOUND = -2,        /* Absent bin, key, set name, or active record. */
    MOD_WASM_HOST_ERR_INVALID_ARGUMENT = -3, /* Invalid bin name, value, or callback argument. */
    MOD_WASM_HOST_ERR_TOO_LARGE = -4,        /* Value, wire limit, or record bin limit exceeded. */
    MOD_WASM_HOST_ERR_UNSUPPORTED = -7,      /* Operation unsupported in this context (e.g., `FROM_IUDF` `set_ttl`). */
    MOD_WASM_HOST_ERR_TIMEOUT = -8,          /* Transaction deadline or cancellation triggered. */
    MOD_WASM_HOST_ERR_STORAGE = -9,          /* Aerospike storage/record operation failed. */
} mod_wasm_host_err_t;

/* Return codes from `mod_wasm_apply_record()` and `mod_wasm_apply_stream()`. */
typedef enum mod_wasm_call_status_e {
    MOD_WASM_CALL_OK = 0,          /* Entry returned `PluginStatus::kOk` within deadline. */
    MOD_WASM_CALL_TIMEOUT = 1,     /* Pre-call, slot-init, in-call, or cancellation timeout expired. */
    MOD_WASM_CALL_EXEC_ERROR = 2,  /* Trap, guest error, missing module/entry, reentrancy, or internal error. */
    MOD_WASM_CALL_INVALID_ARG = 3, /* Null required pointer, invalid `scope`, or non-list `args_list`. */
} mod_wasm_call_status_t;

/* Stream UDF execution scope matching `aerospike::wasm::StreamScope`. */
typedef enum mod_wasm_stream_scope_e {
    MOD_WASM_STREAM_SCOPE_SERVER = 1, /* Server-side query/scan stage (reads records, writes values). */
    MOD_WASM_STREAM_SCOPE_CLIENT = 2, /* Client-side aggregation stage (reads values, writes values). */
} mod_wasm_stream_scope_t;

/* Stream item discriminator written to `*out_kind` by `mod_wasm_stream_ops_t::stream_read`,
 * matching `aerospike::wasm::StreamItemKind`. */
typedef enum mod_wasm_stream_item_kind_e {
    MOD_WASM_STREAM_ITEM_END = 0,    /* End of input stream. */
    MOD_WASM_STREAM_ITEM_RECORD = 1, /* Next item bound to active read-only record cursor. */
    MOD_WASM_STREAM_ITEM_VALUE = 2,  /* Next item returned as owned `mod_wasm_val_t*` via `*out_val`. */
} mod_wasm_stream_item_kind_t;

/* Single-module status lookup result returned by `mod_wasm_get_module_status()`. */
typedef enum mod_wasm_module_lookup_e {
    MOD_WASM_MODULE_LOOKUP_ERROR = -1, /* Invalid arguments (`rt == NULL` or `stem == NULL`) or internal error. */
    MOD_WASM_MODULE_ABSENT = 0,        /* Module stem is not tracked by this runtime. */
    MOD_WASM_MODULE_OK = 1,            /* Module is compiled and actively serving (`state == kOk`). */
    MOD_WASM_MODULE_FAILED = 2,        /* Module is in failed/stale state (diagnostic written to `err_buf`). */
} mod_wasm_module_lookup_t;

/* Runtime creation options mirroring `aerospike::wasm::PluginRuntimeOptions`.
 * Initialize with `mod_wasm_config_default()` before overriding individual fields. */
typedef struct mod_wasm_config_s {
    uint64_t tick_ns;               /* Epoch ticker interval in ns; must be in [1, INT64_MAX]. */
    uint64_t init_timeout_ns;       /* Validation/publish probe timeout in ns in [1, INT64_MAX] (lazy worker slots use call deadline). */
    uint64_t call_timeout_ns;       /* Default per-call timeout in ns; must be in [1, INT64_MAX]. */
    uint64_t ticker_idle_ticks;     /* Consecutive idle ticks before ticker parks; must be > 0. */
    size_t slot_memory_limit_bytes; /* Per-slot linear memory limit in [1, INT64_MAX]. */
    size_t memory_guard_size_bytes; /* Wasmtime guard region size per linear memory (<= INT64_MAX). */
    size_t memory_budget_bytes;     /* Global reserved ceiling across live slots (`0` = unlimited). */
    size_t max_module_bytes;        /* Max input `.wasm` module byte size in [1, INT64_MAX]. */
    size_t max_modules;             /* Max concurrently published modules; must be > 0. */
    size_t max_slots_per_worker;    /* Per-thread LRU warm slot cap (`0` = unlimited). */
    size_t max_concurrent_probes;   /* Max concurrent validation/publish probe stores; must be > 0. */
} mod_wasm_config_t;

/* Snapshot of one tracked module passed to `mod_wasm_module_status_cb`.
 * All string pointers are NUL-terminated borrowed views valid only until the callback returns. */
typedef struct mod_wasm_module_status_s {
    const char* name; /* Module stem (without `.wasm`). */
    bool is_ok;       /* True when `state == ModuleHealth::kOk`, false when failed. */
    bool file_stale; /* True if recorded via `mod_wasm_record_file_failed()` (skips disk reload on `clear_cache`; retained serving artifacts
                        still renew generation). */
    uint64_t generation;        /* Generation of the currently serving artifact (`0` if none serving). */
    const char* serving_sha256; /* Lowercase hex SHA-256 of the serving artifact (`""` if none serving). */
    const char* error;          /* Sanitized diagnostic from latest failure (`""` when `is_ok`). */
} mod_wasm_module_status_t;

/* Owned `(key, value)` handle pair transferred into `mod_wasm_val_map_put()`. */
typedef struct mod_wasm_map_entry_s {
    mod_wasm_val_t* key;   /* Distinct owned key handle (consumed by `mod_wasm_val_map_put()`). */
    mod_wasm_val_t* value; /* Distinct owned value handle (consumed by `mod_wasm_val_map_put()`). */
} mod_wasm_map_entry_t;

/* Visitor invoked by `mod_wasm_list_modules()` once per tracked module (sorted by `status->name`). */
typedef void (*mod_wasm_module_status_cb)(const mod_wasm_module_status_t* status, void* udata);
/* Visitor invoked by `mod_wasm_val_list_foreach()`; return `true` to continue, `false` to abort early.
 * `elem` is a temporary borrowed handle valid only during the callback (never destroy it). */
typedef bool (*mod_wasm_list_elem_cb)(size_t idx, const mod_wasm_val_t* elem, void* udata);
/* Visitor invoked by `mod_wasm_val_map_foreach()`; return `true` to continue, `false` to abort early.
 * `key` and `value` are temporary borrowed handles valid only during the callback (never destroy them). */
typedef bool (*mod_wasm_map_entry_cb)(size_t idx, const mod_wasm_val_t* key, const mod_wasm_val_t* value, void* udata);

/* Per-call opaque C callbacks implemented by the host embedder (e.g., `as/src/base/mod_wasm.c`).
 * Every callback receives the caller-supplied `ops_ctx` as `ctx`. Any NULL callback pointer is
 * treated as unsupported (`MOD_WASM_HOST_ERR_UNSUPPORTED`), except `log` (no-op), `now_ms`
 * (falls back to system clock), and `is_timed_out` (returns `false`).
 *
 * Ownership & lifetime contract:
 * - All string/name/msg parameters are length-delimited (not guaranteed NUL-terminated) and valid
 *   only for the duration of the callback.
 * - `rec_get_bin` / `rec_key`: on `MOD_WASM_HOST_OK`, transfer ownership of a newly allocated
 *   `mod_wasm_val_t*` via `*out_val` (destroyed by runtime); on error, `*out_val` may be NULL or an
 *   allocated value (also destroyed by runtime).
 * - `rec_set_bin`: `val` is a temporary borrowed read-only handle valid only until the callback returns.
 * - `rec_bin_names`: `out_names_list` is a borrowed mutable list handle; append owned string values
 *   via `mod_wasm_val_list_push()`. */
typedef struct mod_wasm_record_ops_s {
    /* Reads bin `name[0..name_len)` and returns an owned value via `*out_val` (`MOD_WASM_HOST_ERR_NOT_FOUND` if absent). */
    int32_t (*rec_get_bin)(void* ctx, const char* name, size_t name_len, mod_wasm_val_t** out_val);
    /* Stages Aerospike-validated borrowed `val` into bin `name[0..name_len)` (`MOD_WASM_VAL_NULL` deletes bin on server). */
    int32_t (*rec_set_bin)(void* ctx, const char* name, size_t name_len, const mod_wasm_val_t* val);
    /* Stages deletion of bin `name[0..name_len)` (record UDFs only). */
    int32_t (*rec_remove_bin)(void* ctx, const char* name, size_t name_len);
    /* Writes the active record's bin count into `*out_count`. */
    int32_t (*rec_num_bins)(void* ctx, uint16_t* out_count);
    /* Appends string bin names onto borrowed mutable `out_names_list` via `mod_wasm_val_list_push()`. */
    int32_t (*rec_bin_names)(void* ctx, mod_wasm_val_t* out_names_list);
    /* Reads the record's stored user key into owned `*out_val` (`MOD_WASM_HOST_ERR_NOT_FOUND` if absent). */
    int32_t (*rec_key)(void* ctx, mod_wasm_val_t** out_val);
    /* Writes the 20-byte RIPEMD-160 record digest into `out_digest[0..digest_cap)` (`digest_cap >= 20`). */
    int32_t (*rec_digest)(void* ctx, uint8_t* out_digest, size_t digest_cap);
    /* Writes raw set name bytes into `out_buf[0..buf_cap)` (bridge supplies 256 B) and sets `*out_len`. */
    int32_t (*rec_setname)(void* ctx, char* out_buf, size_t buf_cap, size_t* out_len);
    /* Writes the record generation counter into `*out_gen`. */
    int32_t (*rec_gen)(void* ctx, uint16_t* out_gen);
    /* Writes remaining record TTL in seconds into `*out_ttl` (`0` if no expiration/expired/unopened). */
    int32_t (*rec_ttl)(void* ctx, uint32_t* out_ttl);
    /* Sets write-side TTL in seconds (`ttl`); returns `MOD_WASM_HOST_ERR_UNSUPPORTED` in `FROM_IUDF`. */
    int32_t (*rec_set_ttl)(void* ctx, uint32_t ttl);
    /* Clears the stored user key on the record (`MOD_WASM_HOST_ERR_NOT_FOUND` if unopened). */
    int32_t (*rec_drop_key)(void* ctx);
    /* Writes last-update timestamp in Unix epoch milliseconds (`0` if unset) into `*out_epoch_ms`. */
    int32_t (*rec_last_update_time)(void* ctx, uint64_t* out_epoch_ms);
    /* Writes record storage size in bytes into `*out_size`. */
    int32_t (*rec_size)(void* ctx, uint32_t* out_size);
    /* Applies staged bin edits to create the record (`MOD_WASM_HOST_ERR_STORAGE` on failure). */
    int32_t (*aerospike_create)(void* ctx);
    /* Applies staged bin edits to update the record (`MOD_WASM_HOST_ERR_STORAGE` on failure). */
    int32_t (*aerospike_update)(void* ctx);
    /* Writes whether the transaction record is open and live into `*out_exists`. */
    int32_t (*aerospike_exists)(void* ctx, bool* out_exists);
    /* Discards staged bin edits and stages record removal (`MOD_WASM_HOST_ERR_STORAGE` on failure). */
    int32_t (*aerospike_remove)(void* ctx);
    /* Receives a validated UTF-8 guest log message `msg[0..msg_len)` (borrowed; `level` = `0` Error, `1` Warn, `2` Info, `3` Debug). */
    void (*log)(void* ctx, int32_t level, const char* msg, size_t msg_len);
    /* Returns current wall-clock time in Unix epoch milliseconds (falls back to system clock if NULL). */
    int64_t (*now_ms)(void* ctx);
    /* Polled before calls, in callbacks, and from epoch deadline callback; return `true` when expired/cancelled (must be fast and
     * non-blocking). */
    bool (*is_timed_out)(void* ctx);
} mod_wasm_record_ops_t;

/* Per-call opaque C callbacks for stream UDFs (server-side or client-side).
 * Any NULL callback behaves as in `mod_wasm_record_ops_t` (`stream_read`/`stream_write` ->
 * `MOD_WASM_HOST_ERR_UNSUPPORTED`; `log` -> no-op; `now_ms` -> system clock; `is_timed_out` -> false). */
typedef struct mod_wasm_stream_ops_s {
    /* Pulls the next stream item: on `MOD_WASM_HOST_OK`, sets `*out_kind` to `END` (0), `RECORD` (1,
     * requires non-NULL `record_ops`), or `VALUE` (2, transferring owned `mod_wasm_val_t*` via
     * `*out_val`, destroyed by runtime; any non-NULL `*out_val` on other paths is also destroyed). */
    int32_t (*stream_read)(void* ctx, int32_t* out_kind, mod_wasm_val_t** out_val);
    /* Consumes a temporary borrowed read-only `val` (valid only until callback returns) and emits it downstream. */
    int32_t (*stream_write)(void* ctx, const mod_wasm_val_t* val);
    /* Receives a validated UTF-8 guest log message `msg[0..msg_len)` (borrowed; `level` = `0..3`). */
    void (*log)(void* ctx, int32_t level, const char* msg, size_t msg_len);
    /* Returns current wall-clock time in Unix epoch milliseconds (falls back to system clock if NULL). */
    int64_t (*now_ms)(void* ctx);
    /* Polled before calls, in callbacks, and from epoch deadline callback; return `true` when expired/abandoned. */
    bool (*is_timed_out)(void* ctx);
} mod_wasm_stream_ops_t;

/* --- Runtime lifecycle --- */

/* Populates `*out` with `PluginRuntimeOptions` defaults (no-op if `out == NULL`). */
void mod_wasm_config_default(mod_wasm_config_t* out);

/* Creates a new thread-safe runtime (`config == NULL` uses defaults). Returns an owned handle to
 * be freed with `mod_wasm_runtime_destroy()`, or `NULL` on failure (writing error to `err_buf`). */
mod_wasm_runtime_t* mod_wasm_runtime_create(const mod_wasm_config_t* config, char* err_buf, size_t err_buf_sz);

/* Unpublishes all modules and IMMEDIATELY frees the `rt` handle before returning (no-op on `NULL`).
 * Callers must externally synchronize this call so no other thread is accessing `rt`. If the
 * calling thread's thread-local worker is bound to `rt`, that worker is destroyed immediately
 * unless called reentrantly inside an active callback (in which case only worker teardown is
 * deferred until unwind, while `rt` itself is already freed). Other threads that executed on `rt`
 * should call `mod_wasm_thread_cleanup()` or exit to drop their worker slots. */
void mod_wasm_runtime_destroy(mod_wasm_runtime_t* rt);

/* Destroys the calling thread's thread-local `PluginWorker` and cached warm slots. Safe to call
 * on any thread; if invoked reentrantly inside an active call, cleanup is deferred until unwind. */
void mod_wasm_thread_cleanup(void);

/* --- Validation & registry management (all thread-safe while `rt` is alive) --- */

/* Non-publishing validation of raw `.wasm` bytes under `ModuleContract::DiscoverAll()`.
 * Returns `0` on success, `-1` on failure (writing diagnostic to `err_buf`). Rejects `rt == NULL`
 * or `(bytes == NULL && len > 0)`. */
int32_t mod_wasm_validate_bytes(const mod_wasm_runtime_t* rt, const uint8_t* bytes, size_t len, char* err_buf, size_t err_buf_sz);

/* SMD-aligned file registration under module stem `stem` using `ModuleContract::DiscoverAll()`.
 * Returns `0` on success, `-1` on error (populating `err_buf`). For valid non-NULL arguments and
 * valid `stem`, compilation/probe/capacity failures record `stem` as failed (`file_stale = false`)
 * while retaining any previously serving artifact. */
int32_t mod_wasm_register_file(mod_wasm_runtime_t* rt, const char* stem, const char* file_path, char* err_buf, size_t err_buf_sz);

/* Marks `stem` failed with `file_stale = true` (preventing `mod_wasm_clear_cache()` from reloading
 * stale bytes from disk) while preserving fail-closed ownership and any serving artifact.
 * `message == NULL` defaults to `"file failure"`. Returns `0` on success, `-1` on invalid args/error. */
int32_t mod_wasm_record_file_failed(mod_wasm_runtime_t* rt, const char* stem, const char* message);

/* Removes `stem` from the live module table and status map, sweeping idle workers' cached slots.
 * Returns `true` if `stem` was tracked, `false` if absent or on NULL arguments. */
bool mod_wasm_unpublish(mod_wasm_runtime_t* rt, const char* stem);

/* Renews live module generations (recycling warm slots) and retries failed modules whose
 * `file_stale` is false and whose stored `file_path` is non-empty. Returns the updated table
 * version, or `0` on NULL `rt` / error. */
uint64_t mod_wasm_clear_cache(mod_wasm_runtime_t* rt);

/* Returns `true` if `stem` is held by `rt` (published or failed/stale), `false` if absent or if
 * `rt`/`stem` is NULL. Fails closed (`true`) on internal error so lookups never fall through to Lua. */
bool mod_wasm_has_module(const mod_wasm_runtime_t* rt, const char* stem);

/* O(1) single-module status lookup. Returns `MOD_WASM_MODULE_ABSENT`, `MOD_WASM_MODULE_OK`,
 * `MOD_WASM_MODULE_FAILED` (writing sanitized diagnostic into optional `err_buf`), or
 * `MOD_WASM_MODULE_LOOKUP_ERROR` on NULL `rt`/`stem` or internal error. */
int32_t mod_wasm_get_module_status(const mod_wasm_runtime_t* rt, const char* stem, char* err_buf, size_t err_buf_sz);

/* Invokes `cb(&status, udata)` for every tracked module sorted lexicographically by `name`
 * (no-op if `rt == NULL` or `cb == NULL`). Borrowed fields in `status` are valid only during `cb`. */
void mod_wasm_list_modules(const mod_wasm_runtime_t* rt, mod_wasm_module_status_cb cb, void* udata);

/* --- Execution (thread-safe across distinct threads while `rt` is alive; uses thread-local PluginWorker) --- */

/* Executes record UDF `module_name::func_name` on the calling thread's `PluginWorker`.
 * Validation precedence:
 * 1. `rt`, `module_name`, `func_name`, and `ops` must be non-NULL (`MOD_WASM_CALL_INVALID_ARG`).
 * 2. `timeout_ns < 0` fails immediately with `MOD_WASM_CALL_TIMEOUT` (`0` uses `call_timeout_ns`;
 *    `> 0` overrides `call_timeout_ns`).
 * 3. `args_list` may be NULL (empty arg list) or a `MOD_WASM_VAL_LIST` (`MOD_WASM_CALL_INVALID_ARG`).
 * 4. Reentrant invocations on the same thread are rejected with `MOD_WASM_CALL_EXEC_ERROR`.
 * Ownership & lifetimes: `args_list`, `ops`, and optional `ops_ctx` (may be NULL) are borrowed
 * synchronously for the duration of the call; callers retain ownership. When `out_result != NULL`,
 * `*out_result` is initialized to NULL on entry; on `MOD_WASM_CALL_OK`, ownership of the newly
 * allocated result handle transfers to caller (`mod_wasm_val_destroy()`). */
int32_t mod_wasm_apply_record(mod_wasm_runtime_t* rt, const char* module_name, const char* func_name, const mod_wasm_val_t* args_list,
                              const mod_wasm_record_ops_t* ops, void* ops_ctx, int64_t timeout_ns, mod_wasm_val_t** out_result,
                              char* err_buf, size_t err_buf_sz);

/* Executes stream UDF `module_name::func_name` on the calling thread's `PluginWorker`.
 * Validation precedence:
 * 1. `rt`, `module_name`, `func_name`, `stream_ops` must be non-NULL and `scope` must be
 *    `MOD_WASM_STREAM_SCOPE_SERVER` (1) or `MOD_WASM_STREAM_SCOPE_CLIENT` (2) (`MOD_WASM_CALL_INVALID_ARG`).
 * 2. `timeout_ns < 0` fails immediately with `MOD_WASM_CALL_TIMEOUT` (`0` uses `call_timeout_ns`;
 *    `> 0` overrides `call_timeout_ns`).
 * 3. `args_list` may be NULL (empty arg list) or a `MOD_WASM_VAL_LIST` (`MOD_WASM_CALL_INVALID_ARG`).
 * 4. Reentrant invocations on the same thread are rejected with `MOD_WASM_CALL_EXEC_ERROR`.
 * Ownership & lifetimes: `args_list`, `stream_ops`, optional `record_ops`, and optional `ops_ctx`
 * (may be NULL) are borrowed synchronously for the call duration; callers retain ownership.
 * Pass read-only `record_ops` on server (where `stream_read` yields `MOD_WASM_STREAM_ITEM_RECORD`),
 * or NULL on client (where `stream_read` yields values). Both callback tables receive `ops_ctx`. */
int32_t mod_wasm_apply_stream(mod_wasm_runtime_t* rt, const char* module_name, const char* func_name, const mod_wasm_val_t* args_list,
                              int32_t scope, const mod_wasm_stream_ops_t* stream_ops, const mod_wasm_record_ops_t* record_ops,
                              void* ops_ctx, int64_t timeout_ns, char* err_buf, size_t err_buf_sz);

/* --- Value constructors & lifecycle ---
 * All `mod_wasm_val_new_*` constructors return a newly allocated owned handle (free with
 * `mod_wasm_val_destroy()`), or NULL on allocation failure or invalid arguments (non-zero `len`
 * with NULL data pointer). None validate UTF-8, JSON, or Aerospike data-model rules. */

/* Destroys an owned `mod_wasm_val_t*` handle (no-op on NULL). Never pass borrowed callback handles. */
void mod_wasm_val_destroy(mod_wasm_val_t* val);
/* Allocates an owned `MOD_WASM_VAL_NULL` handle, or NULL on allocation failure. */
mod_wasm_val_t* mod_wasm_val_new_null(void);
/* Allocates an owned `MOD_WASM_VAL_INT64` handle, or NULL on allocation failure. */
mod_wasm_val_t* mod_wasm_val_new_int64(int64_t v);
/* Allocates an owned `MOD_WASM_VAL_FLOAT64` handle, or NULL on allocation failure. */
mod_wasm_val_t* mod_wasm_val_new_float64(double v);
/* Allocates an owned `MOD_WASM_VAL_BOOL` handle, or NULL on allocation failure. */
mod_wasm_val_t* mod_wasm_val_new_bool(bool v);
/* Allocates an owned `MOD_WASM_VAL_STRING` copying `len` raw bytes from `s` (`s == NULL` allowed iff `len == 0`); NULL on error. */
mod_wasm_val_t* mod_wasm_val_new_string(const char* s, size_t len);
/* Allocates an owned `MOD_WASM_VAL_BLOB` copying `len` bytes from `data` (`data == NULL` allowed iff `len == 0`); NULL on error. */
mod_wasm_val_t* mod_wasm_val_new_blob(const void* data, size_t len);
/* Allocates an owned `MOD_WASM_VAL_GEOJSON` copying `len` raw bytes from `json` (`json == NULL` allowed iff `len == 0`); NULL on error. */
mod_wasm_val_t* mod_wasm_val_new_geojson(const char* json, size_t len);
/* Allocates an owned `MOD_WASM_VAL_TYPED_BLOB` with Aerospike `subtype` copying `len` bytes
 * (`data == NULL` allowed iff `len == 0`); NULL on error. */
mod_wasm_val_t* mod_wasm_val_new_typed_blob(uint8_t subtype, const void* data, size_t len);
/* Allocates an owned empty `MOD_WASM_VAL_LIST` with optional initial capacity `reserve_cap`; NULL on OOM. */
mod_wasm_val_t* mod_wasm_val_new_list(size_t reserve_cap);
/* Appends owned `value` to mutable list handle `list` (either caller-owned or a borrowed mutable
 * list such as `rec_bin_names`'s `out_names_list`). Passing a stack-backed borrowed callback
 * handle as `value` is forbidden (causes invalid `delete` via ownership transfer). Returns `true`
 * on success; returns `false` on NULL `list`/`value`, non-list or read-only `list`, OOM, or
 * self-insertion (`value == list`). Owned `value` is consumed on both success and failure, except
 * `value == list`, which leaves `list` intact. */
bool mod_wasm_val_list_push(mod_wasm_val_t* list, mod_wasm_val_t* value);
/* Allocates an owned empty `MOD_WASM_VAL_MAP` with optional initial capacity `reserve_cap`; NULL on OOM. */
mod_wasm_val_t* mod_wasm_val_new_map(size_t reserve_cap);
/* Appends owned `(entry.key, entry.value)` to mutable map handle `map`. Passing stack-backed
 * borrowed callback handles as `entry.key` or `entry.value` is forbidden (causes invalid `delete`).
 * Returns `true` on success; returns `false` on NULL `map`/`entry.key`/`entry.value`, non-map or
 * read-only `map`, OOM, aliasing, or self-insertion. Owned non-`map` handles are consumed on both
 * success and failure: for aliased handles (`entry.key == entry.value != map`), that handle is
 * destroyed ONCE (caller must NOT free it again); self-inserting handles (`== map`) are never destroyed. */
bool mod_wasm_val_map_put(mod_wasm_val_t* map, mod_wasm_map_entry_t entry);

/* --- Value accessors (work on both owned and borrowed handles) ---
 * Every `mod_wasm_val_as_*` requires all output pointers to be non-NULL and returns `false` on
 * NULL arguments or tag mismatch. Returned data pointers remain valid while the owning
 * `mod_wasm_val_t*` lives and is unmodified. */

/* Returns the `mod_wasm_val_type_t` tag (`0..9`), or `-1` if `val == NULL` or empty. */
int32_t mod_wasm_val_type(const mod_wasm_val_t* val);
/* Extracts `int64_t` into `*out`; returns `false` on NULL args or tag mismatch. */
bool mod_wasm_val_as_int64(const mod_wasm_val_t* val, int64_t* out);
/* Extracts `double` into `*out`; returns `false` on NULL args or tag mismatch. */
bool mod_wasm_val_as_float64(const mod_wasm_val_t* val, double* out);
/* Extracts `bool` into `*out`; returns `false` on NULL args or tag mismatch. */
bool mod_wasm_val_as_bool(const mod_wasm_val_t* val, bool* out);
/* Borrows string buffer into `*out_ptr`/`*out_len`; returns `false` on NULL args or tag mismatch. */
bool mod_wasm_val_as_string(const mod_wasm_val_t* val, const char** out_ptr, size_t* out_len);
/* Borrows blob bytes into `*out_ptr`/`*out_len` (`*out_ptr` is set to NULL when `*out_len == 0`);
 * returns `false` on NULL args or tag mismatch. */
bool mod_wasm_val_as_blob(const mod_wasm_val_t* val, const void** out_ptr, size_t* out_len);
/* Borrows GeoJSON buffer into `*out_ptr`/`*out_len`; returns `false` on NULL args or tag mismatch. */
bool mod_wasm_val_as_geojson(const mod_wasm_val_t* val, const char** out_ptr, size_t* out_len);
/* Borrows typed blob subtype/bytes into mandatory `*out_subtype`, `*out_ptr` (set to NULL when
 * `*out_len == 0`), and `*out_len`; returns `false` on NULL args or tag mismatch. */
bool mod_wasm_val_as_typed_blob(const mod_wasm_val_t* val, uint8_t* out_subtype, const void** out_ptr, size_t* out_len);
/* Returns list item count, or `0` if `val == NULL` or not a `MOD_WASM_VAL_LIST`. */
size_t mod_wasm_val_list_size(const mod_wasm_val_t* val);
/* Calls `cb(idx, elem, udata)` for each list element with a temporary borrowed handle valid only
 * during `cb`. Returns `false` if `val` is not a list, `cb == NULL`, or `cb` aborts early. */
bool mod_wasm_val_list_foreach(const mod_wasm_val_t* val, mod_wasm_list_elem_cb cb, void* udata);
/* Returns map entry count, or `0` if `val == NULL` or not a `MOD_WASM_VAL_MAP`. */
size_t mod_wasm_val_map_size(const mod_wasm_val_t* val);
/* Calls `cb(idx, key, value, udata)` for each map entry in insertion order with temporary borrowed
 * handles valid only during `cb`. Returns `false` if `val` is not a map, `cb == NULL`, or `cb` aborts early. */
bool mod_wasm_val_map_foreach(const mod_wasm_val_t* val, mod_wasm_map_entry_cb cb, void* udata);

#ifdef __cplusplus
}
#endif
