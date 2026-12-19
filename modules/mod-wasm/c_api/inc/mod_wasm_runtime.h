#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Opaque handles for pure C callers (e.g., as/src/base/mod_wasm.c). */
typedef struct mod_wasm_runtime mod_wasm_runtime_t;
typedef struct mod_wasm_val mod_wasm_val_t;

/* Value tags matching aerospike::wasm::ValueTag. */
typedef enum mod_wasm_val_type_e {
    MOD_WASM_VAL_NULL = 0,
    MOD_WASM_VAL_INT64 = 1,
    MOD_WASM_VAL_FLOAT64 = 2,
    MOD_WASM_VAL_BOOL = 3,
    MOD_WASM_VAL_STRING = 4,
    MOD_WASM_VAL_BLOB = 5,
    MOD_WASM_VAL_LIST = 6,
    MOD_WASM_VAL_MAP = 7,
    MOD_WASM_VAL_GEOJSON = 8,
    MOD_WASM_VAL_TYPED_BLOB = 9,
} mod_wasm_val_type_t;

/* Host callback return codes matching aerospike::wasm::HostError. */
typedef enum mod_wasm_host_err_e {
    MOD_WASM_HOST_OK = 0,
    MOD_WASM_HOST_ERR_INTERNAL = -1,
    MOD_WASM_HOST_ERR_NOT_FOUND = -2,
    MOD_WASM_HOST_ERR_INVALID_ARGUMENT = -3,
    MOD_WASM_HOST_ERR_TOO_LARGE = -4,
    MOD_WASM_HOST_ERR_UNSUPPORTED = -7,
    MOD_WASM_HOST_ERR_TIMEOUT = -8,
    MOD_WASM_HOST_ERR_STORAGE = -9,
} mod_wasm_host_err_t;

/* Record/Stream UDF call status codes for mapping cleanly into Aerospike status codes. */
typedef enum mod_wasm_call_status_e {
    MOD_WASM_CALL_OK = 0,
    MOD_WASM_CALL_TIMEOUT = 1,
    MOD_WASM_CALL_EXEC_ERROR = 2,
    MOD_WASM_CALL_INVALID_ARG = 3,
} mod_wasm_call_status_t;

/* Stream UDF execution scope matching aerospike::wasm::StreamScope. */
typedef enum mod_wasm_stream_scope_e {
    MOD_WASM_STREAM_SCOPE_SERVER = 1,
    MOD_WASM_STREAM_SCOPE_CLIENT = 2,
} mod_wasm_stream_scope_t;

/* Stream item kind matching aerospike::wasm::StreamItemKind. */
typedef enum mod_wasm_stream_item_kind_e {
    MOD_WASM_STREAM_ITEM_END = 0,
    MOD_WASM_STREAM_ITEM_RECORD = 1,
    MOD_WASM_STREAM_ITEM_VALUE = 2,
} mod_wasm_stream_item_kind_t;

/* Single-module lookup result for mod_wasm_get_module_status. */
typedef enum mod_wasm_module_lookup_e {
    MOD_WASM_MODULE_LOOKUP_ERROR = -1,
    MOD_WASM_MODULE_ABSENT = 0,
    MOD_WASM_MODULE_OK = 1,
    MOD_WASM_MODULE_FAILED = 2,
} mod_wasm_module_lookup_t;

typedef struct mod_wasm_config_s {
    uint64_t tick_ns;
    uint64_t init_timeout_ns;
    uint64_t call_timeout_ns;
    uint64_t ticker_idle_ticks;
    size_t slot_memory_limit_bytes;
    size_t memory_guard_size_bytes;
    size_t memory_budget_bytes;
    size_t max_module_bytes;
    size_t max_modules;
    size_t max_slots_per_worker;
    size_t max_concurrent_probes;
} mod_wasm_config_t;

typedef struct mod_wasm_module_status_s {
    const char* name;
    bool is_ok;
    bool file_stale;
    uint64_t generation;
    const char* serving_sha256;
    const char* error;
} mod_wasm_module_status_t;

typedef struct mod_wasm_map_entry_s {
    mod_wasm_val_t* key;
    mod_wasm_val_t* value;
} mod_wasm_map_entry_t;

typedef void (*mod_wasm_module_status_cb)(const mod_wasm_module_status_t* status, void* udata);
typedef bool (*mod_wasm_list_elem_cb)(size_t idx, const mod_wasm_val_t* elem, void* udata);
typedef bool (*mod_wasm_map_entry_cb)(size_t idx, const mod_wasm_val_t* key, const mod_wasm_val_t* value, void* udata);

/* Per-call opaque C callbacks implemented by as/src/base/mod_wasm.c over as_rec/as_aerospike/as_timer.
 * Ownership & lifetime contract:
 * - All string/name/msg parameters are length-delimited (not guaranteed NUL-terminated).
 * - rec_get_bin / rec_key: on MOD_WASM_HOST_OK, transfer ownership of a newly allocated mod_wasm_val_t*
 *   via *out_val (the runtime destroys it); on error, *out_val may be NULL or an allocated value (also destroyed).
 * - rec_set_bin: `val` is a temporary borrowed read-only handle valid only until the callback returns.
 * - rec_bin_names: `out_names_list` is a borrowed mutable list handle; append string values with mod_wasm_val_list_push.
 * - rec_digest: write 20 bytes into `out_digest` (when digest_cap >= 20). */
typedef struct mod_wasm_record_ops_s {
    int32_t (*rec_get_bin)(void* ctx, const char* name, size_t name_len, mod_wasm_val_t** out_val);
    int32_t (*rec_set_bin)(void* ctx, const char* name, size_t name_len, const mod_wasm_val_t* val);
    int32_t (*rec_remove_bin)(void* ctx, const char* name, size_t name_len);
    int32_t (*rec_num_bins)(void* ctx, uint16_t* out_count);
    int32_t (*rec_bin_names)(void* ctx, mod_wasm_val_t* out_names_list);
    int32_t (*rec_key)(void* ctx, mod_wasm_val_t** out_val);
    int32_t (*rec_digest)(void* ctx, uint8_t* out_digest, size_t digest_cap);
    int32_t (*rec_setname)(void* ctx, char* out_buf, size_t buf_cap, size_t* out_len);
    int32_t (*rec_gen)(void* ctx, uint16_t* out_gen);
    int32_t (*rec_ttl)(void* ctx, uint32_t* out_ttl);
    int32_t (*rec_set_ttl)(void* ctx, uint32_t ttl);
    int32_t (*rec_drop_key)(void* ctx);
    int32_t (*rec_last_update_time)(void* ctx, uint64_t* out_epoch_ms);
    int32_t (*rec_size)(void* ctx, uint32_t* out_size);
    int32_t (*aerospike_create)(void* ctx);
    int32_t (*aerospike_update)(void* ctx);
    int32_t (*aerospike_exists)(void* ctx, bool* out_exists);
    int32_t (*aerospike_remove)(void* ctx);
    void (*log)(void* ctx, int32_t level, const char* msg, size_t msg_len);
    int64_t (*now_ms)(void* ctx);
    bool (*is_timed_out)(void* ctx);
} mod_wasm_record_ops_t;

/* Per-call opaque C callbacks for stream UDFs (server-side or client-side).
 * - stream_read: on MOD_WASM_HOST_OK, sets *out_kind to MOD_WASM_STREAM_ITEM_END (0),
 *   MOD_WASM_STREAM_ITEM_RECORD (1), or MOD_WASM_STREAM_ITEM_VALUE (2).
 *   When *out_kind == MOD_WASM_STREAM_ITEM_VALUE, transfers ownership of a newly allocated
 *   mod_wasm_val_t* via *out_val (destroyed by the runtime); otherwise *out_val may be NULL
 *   (and is also destroyed if non-NULL).
 * - stream_write: `val` is a temporary borrowed read-only handle valid only until the callback returns. */
typedef struct mod_wasm_stream_ops_s {
    int32_t (*stream_read)(void* ctx, int32_t* out_kind, mod_wasm_val_t** out_val);
    int32_t (*stream_write)(void* ctx, const mod_wasm_val_t* val);
    void (*log)(void* ctx, int32_t level, const char* msg, size_t msg_len);
    int64_t (*now_ms)(void* ctx);
    bool (*is_timed_out)(void* ctx);
} mod_wasm_stream_ops_t;

/* Runtime lifecycle */
void mod_wasm_config_default(mod_wasm_config_t* out);
mod_wasm_runtime_t* mod_wasm_runtime_create(const mod_wasm_config_t* config, char* err_buf, size_t err_buf_sz);
void mod_wasm_runtime_destroy(mod_wasm_runtime_t* rt);
void mod_wasm_thread_cleanup(void);

/* Validation & registry management */
int32_t mod_wasm_validate_bytes(const mod_wasm_runtime_t* rt, const uint8_t* bytes, size_t len, char* err_buf, size_t err_buf_sz);
int32_t mod_wasm_register_file(mod_wasm_runtime_t* rt, const char* stem, const char* file_path, char* err_buf, size_t err_buf_sz);
int32_t mod_wasm_record_file_failed(mod_wasm_runtime_t* rt, const char* stem, const char* message);
bool mod_wasm_unpublish(mod_wasm_runtime_t* rt, const char* stem);
uint64_t mod_wasm_clear_cache(mod_wasm_runtime_t* rt);
/* Returns true if `stem` is held by this runtime (published or failed/stale). Fails closed (true) on internal error. */
bool mod_wasm_has_module(const mod_wasm_runtime_t* rt, const char* stem);
/* O(1) single-module status lookup: returns MOD_WASM_MODULE_ABSENT, MOD_WASM_MODULE_OK,
 * MOD_WASM_MODULE_FAILED (writing diagnostic into err_buf), or MOD_WASM_MODULE_LOOKUP_ERROR on invalid args / internal error. */
int32_t mod_wasm_get_module_status(const mod_wasm_runtime_t* rt, const char* stem, char* err_buf, size_t err_buf_sz);
void mod_wasm_list_modules(const mod_wasm_runtime_t* rt, mod_wasm_module_status_cb cb, void* udata);

/* Record UDF execution on the calling thread's thread-local PluginWorker.
 * timeout_ns > 0 overrides call_timeout; 0 uses runtime default; < 0 fails immediately with MOD_WASM_CALL_TIMEOUT.
 * On MOD_WASM_CALL_OK, if out_result != NULL, transfers ownership of the result handle to caller (free via mod_wasm_val_destroy).
 * Reentrant invocations on the same thread are rejected with MOD_WASM_CALL_EXEC_ERROR. */
int32_t mod_wasm_apply_record(mod_wasm_runtime_t* rt, const char* module_name, const char* func_name, const mod_wasm_val_t* args_list,
                              const mod_wasm_record_ops_t* ops, void* ops_ctx, int64_t timeout_ns, mod_wasm_val_t** out_result,
                              char* err_buf, size_t err_buf_sz);

/* Stream UDF execution on the calling thread's thread-local PluginWorker.
 * `scope` must be MOD_WASM_STREAM_SCOPE_SERVER (1) or MOD_WASM_STREAM_SCOPE_CLIENT (2).
 * `record_ops` is optional: pass read-only record callbacks on server (where stream_read yields RECORD),
 * or NULL on client (where stream_read yields VALUE). Both `stream_ops` and `record_ops` receive `ops_ctx`.
 * timeout_ns > 0 overrides call_timeout; 0 uses runtime default; < 0 fails immediately with MOD_WASM_CALL_TIMEOUT.
 * Reentrant invocations on the same thread are rejected with MOD_WASM_CALL_EXEC_ERROR. */
int32_t mod_wasm_apply_stream(mod_wasm_runtime_t* rt, const char* module_name, const char* func_name, const mod_wasm_val_t* args_list,
                              int32_t scope, const mod_wasm_stream_ops_t* stream_ops, const mod_wasm_record_ops_t* record_ops,
                              void* ops_ctx, int64_t timeout_ns, char* err_buf, size_t err_buf_sz);

/* Value constructors & lifecycle */
void mod_wasm_val_destroy(mod_wasm_val_t* val);
mod_wasm_val_t* mod_wasm_val_new_null(void);
mod_wasm_val_t* mod_wasm_val_new_int64(int64_t v);
mod_wasm_val_t* mod_wasm_val_new_float64(double v);
mod_wasm_val_t* mod_wasm_val_new_bool(bool v);
mod_wasm_val_t* mod_wasm_val_new_string(const char* s, size_t len);
mod_wasm_val_t* mod_wasm_val_new_blob(const void* data, size_t len);
mod_wasm_val_t* mod_wasm_val_new_geojson(const char* json, size_t len);
mod_wasm_val_t* mod_wasm_val_new_typed_blob(uint8_t subtype, const void* data, size_t len);
mod_wasm_val_t* mod_wasm_val_new_list(size_t reserve_cap);
/* Takes ownership of `value` (destroying it on failure), except self-insertion (`value == list`),
 * which returns false without destroying `list`. */
bool mod_wasm_val_list_push(mod_wasm_val_t* list, mod_wasm_val_t* value);
mod_wasm_val_t* mod_wasm_val_new_map(size_t reserve_cap);
/* Takes ownership of distinct non-`map` `entry.key` and `entry.value` handles (destroying them once on failure).
 * Rejects aliased (`entry.key == entry.value`) and self-inserting (`entry.key == map || entry.value == map`) calls
 * without double-freeing or destroying `map`. */
bool mod_wasm_val_map_put(mod_wasm_val_t* map, mod_wasm_map_entry_t entry);

/* Value accessors. Returned data pointers remain valid while the owning mod_wasm_val_t* lives (and is unmodified). */
int32_t mod_wasm_val_type(const mod_wasm_val_t* val);
bool mod_wasm_val_as_int64(const mod_wasm_val_t* val, int64_t* out);
bool mod_wasm_val_as_float64(const mod_wasm_val_t* val, double* out);
bool mod_wasm_val_as_bool(const mod_wasm_val_t* val, bool* out);
bool mod_wasm_val_as_string(const mod_wasm_val_t* val, const char** out_ptr, size_t* out_len);
bool mod_wasm_val_as_blob(const mod_wasm_val_t* val, const void** out_ptr, size_t* out_len);
bool mod_wasm_val_as_geojson(const mod_wasm_val_t* val, const char** out_ptr, size_t* out_len);
bool mod_wasm_val_as_typed_blob(const mod_wasm_val_t* val, uint8_t* out_subtype, const void** out_ptr, size_t* out_len);
size_t mod_wasm_val_list_size(const mod_wasm_val_t* val);
/* Calls `cb` for each element with a temporary read-only handle valid only during the callback. */
bool mod_wasm_val_list_foreach(const mod_wasm_val_t* val, mod_wasm_list_elem_cb cb, void* udata);
size_t mod_wasm_val_map_size(const mod_wasm_val_t* val);
/* Calls `cb` for each entry with temporary read-only handles valid only during the callback. */
bool mod_wasm_val_map_foreach(const mod_wasm_val_t* val, mod_wasm_map_entry_cb cb, void* udata);

#ifdef __cplusplus
}
#endif
