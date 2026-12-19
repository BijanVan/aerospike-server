/*
 * mod_wasm.h
 *
 * Copyright (C) 2026 Aerospike, Inc.
 *
 * Portions may be licensed to Aerospike, Inc. under one or more contributor
 * license agreements.
 *
 * This program is free software: you can redistribute it and/or modify it under
 * the terms of the GNU Affero General Public License as published by the Free
 * Software Foundation, either version 3 of the License, or (at your option) any
 * later version.
 *
 * This program is distributed in the hope that it will be useful, but WITHOUT
 * ANY WARRANTY; without even the implied warranty of MERCHANTABILITY or FITNESS
 * FOR A PARTICULAR PURPOSE. See the GNU Affero General Public License for more
 * details.
 *
 * You should have received a copy of the GNU Affero General Public License
 * along with this program.  If not, see http://www.gnu.org/licenses/
 */

#pragma once

//==========================================================
// Includes.
//

#include <stdbool.h>
#include <stdint.h>

#include "aerospike/as_module.h"

#ifdef __cplusplus
extern "C" {
#endif

//==========================================================
// Forward declarations.
//

struct as_info_cmd_args_s;

//==========================================================
// Typedefs & constants.
//

// Configuration defaults and validation bounds for the `mod-wasm` block in
// `aerospike.conf` (enforced by server config parsing in `cfg.c`; direct
// `AS_MODULE_EVENT_CONFIGURE` calls bypass `cfg.c` bounds and are checked only
// against `PluginRuntimeOptions` validation rules):

// Maximum `.wasm` module file size in bytes (1 B .. 256 MiB, default 16 MiB).
#define MOD_WASM_MAX_MODULE_BYTES_DEFAULT (16ULL * 1024 * 1024)
#define MOD_WASM_MAX_MODULE_BYTES_MIN 1ULL
#define MOD_WASM_MAX_MODULE_BYTES_MAX (256ULL * 1024 * 1024)

// Per-slot Wasm linear memory limit in bytes (64 KiB .. 4 GiB, default 64 MiB).
#define MOD_WASM_SLOT_MEMORY_LIMIT_DEFAULT (64ULL * 1024 * 1024)
#define MOD_WASM_SLOT_MEMORY_LIMIT_MIN (64ULL * 1024)
#define MOD_WASM_SLOT_MEMORY_LIMIT_MAX (4ULL * 1024 * 1024 * 1024)

// Global reserved linear memory ceiling across all live slots in bytes
// (`0` = unlimited, max 1 TiB, default `0`).
#define MOD_WASM_MEMORY_BUDGET_DEFAULT 0ULL
#define MOD_WASM_MEMORY_BUDGET_MAX (1024ULL * 1024 * 1024 * 1024)

// Maximum concurrently published WASM modules (1 .. 65536, default 64).
#define MOD_WASM_MAX_MODULES_DEFAULT 64U
#define MOD_WASM_MAX_MODULES_MIN 1U
#define MOD_WASM_MAX_MODULES_MAX 65536U

// Wasmtime epoch preemption ticker period in milliseconds (1 .. 1000, default 1 ms).
#define MOD_WASM_TICK_MS_DEFAULT 1U
#define MOD_WASM_TICK_MS_MIN 1U
#define MOD_WASM_TICK_MS_MAX 1000U

// Server configuration passed via `AS_MODULE_EVENT_CONFIGURE` to initialize
// the global `mod_wasm` runtime. Passing `NULL` selects all defaults; when
// non-NULL, every field is copied directly into runtime options (zero
// `max_module_bytes`, `slot_memory_limit`, `max_modules`, or `tick_ms` fails
// runtime creation and crashes the server via `cf_crash()`, whereas zero
// `memory_budget` disables the global cap).
typedef struct mod_wasm_server_config_s {
	uint64_t max_module_bytes;  // `max-module-bytes` (must be > 0)
	uint64_t slot_memory_limit; // `slot-memory-limit` (must be > 0)
	uint64_t memory_budget;     // `memory-budget` (`0` = unlimited)
	uint32_t max_modules;       // `max-modules` (must be > 0)
	uint32_t tick_ms;           // `tick` (epoch ticker period in ms; must be > 0)
} mod_wasm_config;

//==========================================================
// Globals.
//

// Global Aerospike UDF module descriptor registered alongside `mod_lua`.
// Handles `AS_MODULE_EVENT_{CONFIGURE,FILE_ADD,FILE_REMOVE,CLEAR_CACHE}`,
// `validate`, `apply_record`, `apply_stream`, and `destroy` hooks
// (`AS_MODULE_EVENT_FILE_SCAN` is a no-op returning `0` on server because
// modules are loaded via SMD `FILE_ADD`). Lifecycle events (`CONFIGURE` and
// `destroy`) mutate the global runtime pointer without locking and must be
// externally synchronized against all concurrent API calls.
extern as_module mod_wasm;

//==========================================================
// Public API.
//

// Returns true if `stem` (module name without `.wasm` extension) is held by
// `mod_wasm` (published or failed/stale), or false if uninitialized, NULL,
// empty, or absent. Fails closed so a broken WASM stem never falls through to
// `mod_lua`. Safe concurrently once configured (externally synchronize against
// `CONFIGURE` / `destroy`).
bool mod_wasm_has(const char* stem);

// Records an SMD JSON/base64/file-write failure for a `.wasm` `filename` so
// its stem stays owned by `mod_wasm` with `file_stale = true` (preventing
// `CLEAR_CACHE` from resurrecting stale bytes from disk) while preserving any
// previously serving artifact. No-op if runtime is uninitialized or `filename`
// does not have a valid `.wasm` stem. Safe concurrently once configured
// (externally synchronize against `CONFIGURE` / `destroy`).
void mod_wasm_file_failed(const char* filename, const char* err_msg);

// Executes WASM record UDF `filename::function` on the calling thread's
// thread-local `PluginWorker` while reporting the mapped Aerospike error code
// via optional `out_err_code` (`AS_OK`, `AS_ERR_TIMEOUT`, or
// `AS_ERR_UDF_EXECUTION`).
//
// Parameters:
// - `ctx`: transaction UDF context (may supply `as` hooks and fallback `timer`).
// - `filename` / `function`: module stem (without `.wasm`) and exported entry.
// - `rec`: target Aerospike record (staged edits commit only via `udf_master_write()`).
// - `args`: optional positional argument list (`NULL` -> empty list).
// - `res`: optional initialized `as_result`; previous value is destroyed before
//   storing the returned `as_val*` (caller-owned via `res`) or failure string
//   (may be NULL on OOM).
// - `out_err_code`: optional out-parameter for the Aerospike status code.
//
// Timeout selection: prioritizes `rec`'s transaction `end_time` (when non-zero),
// falls back to `ctx->timer`, and otherwise uses the runtime default (`ctx->timer`
// is also polled in-call). Always returns `0` (setting `res->is_success = false`
// on errors) to avoid `as_module_err_string()` overwrites, and rechecks the
// deadline post-call and post-conversion. Thread-safe across distinct worker
// threads once configured (externally synchronize against `CONFIGURE`/`destroy`);
// non-reentrant on the same thread.
int mod_wasm_apply_record_ex(as_udf_context* ctx, const char* filename,
		const char* function, as_rec* rec, as_list* args, as_result* res,
		uint8_t* out_err_code);

// Executes server-side WASM stream UDF `filename::function` on the calling
// thread's `PluginWorker`.
//
// Parameters:
// - `ctx`: query UDF context (`ctx->timer` used as timeout fallback when
//   `deadline_ns` is NULL or returns `0`, and also polled in-call).
// - `filename` / `function`: module stem (without `.wasm`) and exported entry.
// - `istream`: readable input stream; borrows `AS_REC` items (bound to the
//   read-only record cursor until the next read) and converts non-record
//   `as_val*` items to `MOD_WASM_STREAM_ITEM_VALUE` without destroying them
//   (stream retains ownership, unlike the C client adapter).
// - `ostream`: writable output stream taking ownership of each emitted `as_val*`.
// - `args`: optional positional argument list (`NULL` -> empty list).
// - `is_abandoned` / `deadline_ns` / `aggr_udata`: optional abandonment and
//   `cf_getns()` absolute-deadline (`0` = fall back to `ctx->timer`) callbacks
//   receiving `aggr_udata`.
// - `res`: optional initialized `as_result` populated with failure text on error
//   (prior value destroyed; may be NULL on OOM).
// - `out_err_code`: optional out-parameter (`AS_OK`, `AS_ERR_TIMEOUT`, or
//   `AS_ERR_UDF_EXECUTION`).
//
// Returns `0` on success (writing `AS_STREAM_END` to `ostream` if writable);
// on failure or abandonment populates `res`, sets `*out_err_code`, and returns `1`.
// Thread-safe across distinct threads once configured (externally synchronize
// against `CONFIGURE`/`destroy`); non-reentrant on the same thread.
int mod_wasm_apply_stream_ex(as_udf_context* ctx, const char* filename,
		const char* function, as_stream* istream, as_list* args,
		as_stream* ostream, bool (*is_abandoned)(void*),
		uint64_t (*deadline_ns)(void*), void* aggr_udata, as_result* res,
		uint8_t* out_err_code);

// Info command handler for `"wasm-modules"` (`PERM_NONE`). Appends one
// semicolon-delimited record per tracked module (`name=...,state=ok|failed,
// gen=...,sha256=...[,error=...];`) sorted by name into `args->db`. Safe
// concurrently once configured (externally synchronize against `CONFIGURE`/`destroy`).
void mod_wasm_info_modules(struct as_info_cmd_args_s* args);

#ifdef __cplusplus
}
#endif
