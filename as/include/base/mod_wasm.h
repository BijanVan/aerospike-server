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

#define MOD_WASM_MAX_MODULE_BYTES_DEFAULT (16ULL * 1024 * 1024)
#define MOD_WASM_MAX_MODULE_BYTES_MIN 1ULL
#define MOD_WASM_MAX_MODULE_BYTES_MAX (256ULL * 1024 * 1024)

#define MOD_WASM_SLOT_MEMORY_LIMIT_DEFAULT (64ULL * 1024 * 1024)
#define MOD_WASM_SLOT_MEMORY_LIMIT_MIN (64ULL * 1024)
#define MOD_WASM_SLOT_MEMORY_LIMIT_MAX (4ULL * 1024 * 1024 * 1024)

#define MOD_WASM_MEMORY_BUDGET_DEFAULT 0ULL
#define MOD_WASM_MEMORY_BUDGET_MAX (1024ULL * 1024 * 1024 * 1024)

#define MOD_WASM_MAX_MODULES_DEFAULT 64U
#define MOD_WASM_MAX_MODULES_MIN 1U
#define MOD_WASM_MAX_MODULES_MAX 65536U

#define MOD_WASM_TICK_MS_DEFAULT 1U
#define MOD_WASM_TICK_MS_MIN 1U
#define MOD_WASM_TICK_MS_MAX 1000U

typedef struct mod_wasm_server_config_s {
	uint64_t max_module_bytes;
	uint64_t slot_memory_limit;
	uint64_t memory_budget;
	uint32_t max_modules;
	uint32_t tick_ms;
} mod_wasm_config;

//==========================================================
// Globals.
//

extern as_module mod_wasm;

//==========================================================
// Public API.
//

// Returns true if `stem` (module name without extension) is held by mod_wasm
// (published or failed/stale). Fails closed so a broken WASM stem never falls
// through to mod_lua.
bool mod_wasm_has(const char* stem);

// Records an SMD JSON/base64/file-write failure for a .wasm filename so the
// stem stays owned by mod_wasm with file_stale=true (preventing CLEAR_CACHE
// from resurrecting stale bytes from disk).
void mod_wasm_file_failed(const char* filename, const char* err_msg);

// Executes a WASM record UDF while reporting the mapped Aerospike error code
// (AS_OK, AS_ERR_TIMEOUT, or AS_ERR_UDF_EXECUTION) via `out_err_code`. Always
// returns 0 on execution/timeout errors with diagnostic text in `res->value`
// and `res->is_success = false`, avoiding as_module_err_string() overwrites.
int mod_wasm_apply_record_ex(as_udf_context* ctx, const char* filename,
		const char* function, as_rec* rec, as_list* args, as_result* res,
		uint8_t* out_err_code);

// Executes a server-side WASM stream UDF (AS_REC input cursor, as_val output
// stream). Returns 0 on success; on failure populates `res` with failure text,
// sets `*out_err_code` (AS_ERR_TIMEOUT or AS_ERR_UDF_EXECUTION), and returns 1.
int mod_wasm_apply_stream_ex(as_udf_context* ctx, const char* filename,
		const char* function, as_stream* istream, as_list* args,
		as_stream* ostream, bool (*is_abandoned)(void*),
		uint64_t (*deadline_ns)(void*), void* aggr_udata, as_result* res,
		uint8_t* out_err_code);

// Info command: "wasm-modules" (PERM_NONE).
void mod_wasm_info_modules(struct as_info_cmd_args_s* args);

#ifdef __cplusplus
}
#endif
