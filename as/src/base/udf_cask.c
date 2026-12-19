/*
 * udf_cask.c
 *
 * Copyright (C) 2012-2020 Aerospike, Inc.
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

//==========================================================
// Includes.
//

#include "base/udf_cask.h"

#include <dirent.h>
#include <errno.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#include "aerospike/as_module.h"
#include "aerospike/mod_lua.h"
#include "citrusleaf/alloc.h"
#include "citrusleaf/cf_b64.h"
#include "citrusleaf/cf_crypto.h"

#include "cf_str.h"
#include "dynbuf.h"
#include "jansson.h"
#include "log.h"
#include "shash.h"

#include "base/cfg.h"
#include "base/mod_wasm.h"
#include "base/smd.h"
#include "base/thr_info.h"

//==========================================================
// Typedefs & constants.
//

#define LUA_TYPE_STR "LUA"
#define WASM_TYPE_STR "WASM"

#define MAX_USER_PATH_SZ 256 // from g_config.mod_lua.user_path
#define MAX_FILE_NAME_SZ 128
#define MAX_FILE_PATH_SZ (MAX_USER_PATH_SZ + MAX_FILE_NAME_SZ)

#define MAX_UDF_CONTENT_LENGTH (1024 * 1024)

#define UDF_CACHED_TYPE_LUA 0U
#define UDF_CACHED_TYPE_WASM 1U

typedef struct udf_get_data_s {
	cf_dyn_buf* db;
	bool done;
} udf_get_data_t;

typedef struct udf_put_check_s {
	const char* filename;
	const char* stem;
	bool is_wasm;
	bool conflict_found;
	uint64_t other_smd_bytes;
	uint64_t existing_smd_bytes;
} udf_put_check_t;

//==========================================================
// Globals.
//

// Validated SMD JSON "type" cache (filename -> UDF_CACHED_TYPE_*), accessed
// exclusively under smd_lock() from udf_cask_smd_accept_cb and udf_cask_smd_get_all_cb.
static cf_shash* g_udf_type_cache = NULL;

//==========================================================
// Forward declarations.
//

// SMD callbacks.
static void udf_cask_smd_accept_cb(const cf_vector* items,
		as_smd_accept_type accept_type);
static void udf_cask_smd_get_all_cb(const cf_vector* items, void* udata);
static void udf_cask_put_check_cb(const cf_vector* items, void* udata);

// File utilities.
static uint8_t* file_read(const char* filename, size_t* p_sz, int* err);
static bool file_write(const char* filename, const uint8_t* buf, size_t sz);
static void file_remove(const char* filename);

//==========================================================
// Inlines & macros.
//

static inline bool
is_valid_udf_type(const char* type)
{
	return strcmp(type, LUA_TYPE_STR) == 0 || strcmp(type, WASM_TYPE_STR) == 0;
}

static inline bool
is_allowed_sandbox_udf(const char* filename)
{
	return udf_filename_has_ext(filename, ".lua") ||
			udf_filename_has_ext(filename, ".wasm");
}

static inline bool
udf_extract_stem(const char* filename, char* out_stem, size_t out_cap)
{
	const char* dot = strrchr(filename, '.');

	if (dot == NULL || dot == filename) {
		return false;
	}

	size_t stem_len = (size_t)(dot - filename);

	if (stem_len >= out_cap) {
		return false;
	}

	memcpy(out_stem, filename, stem_len);
	out_stem[stem_len] = '\0';
	return true;
}

static bool
parse_strict_u32(const char* s, uint32_t* out)
{
	if (s == NULL || *s < '0' || *s > '9') {
		return false;
	}

	uint64_t val = 0;

	while (*s >= '0' && *s <= '9') {
		val = (val * 10) + (uint64_t)(*s - '0');

		if (val > UINT32_MAX) {
			return false;
		}

		s++;
	}

	if (*s != '\0') {
		return false;
	}

	*out = (uint32_t)val;
	return true;
}

static void
udf_type_cache_set(const char* filename, uint8_t cached_type)
{
	if (g_udf_type_cache == NULL) {
		return;
	}

	char key[MAX_FILE_NAME_SZ] = { 0 };
	size_t len = strlen(filename);

	if (len >= sizeof(key)) {
		return;
	}

	memcpy(key, filename, len);
	cf_shash_put(g_udf_type_cache, key, &cached_type);
}

static void
udf_type_cache_delete(const char* filename)
{
	if (g_udf_type_cache == NULL) {
		return;
	}

	char key[MAX_FILE_NAME_SZ] = { 0 };
	size_t len = strlen(filename);

	if (len >= sizeof(key)) {
		return;
	}

	memcpy(key, filename, len);
	cf_shash_delete(g_udf_type_cache, key);
}

static const char*
udf_type_cache_lookup(const char* filename)
{
	if (g_udf_type_cache != NULL) {
		char key[MAX_FILE_NAME_SZ] = { 0 };
		size_t len = strlen(filename);

		if (len < sizeof(key)) {
			memcpy(key, filename, len);
			uint8_t cached_type = UDF_CACHED_TYPE_LUA;

			if (cf_shash_get(g_udf_type_cache, key, &cached_type) ==
					CF_SHASH_OK) {
				return cached_type == UDF_CACHED_TYPE_WASM ? WASM_TYPE_STR
														   : LUA_TYPE_STR;
			}
		}
	}

	return udf_filename_has_ext(filename, ".wasm") ? WASM_TYPE_STR
												   : LUA_TYPE_STR;
}

//==========================================================
// Public API - startup.
//

void
udf_cask_init(void)
{
	// Delete existing files in user path on startup.
	DIR* dir = opendir(g_config.mod_lua.user_path);

	if (dir == NULL) {
		cf_crash(AS_UDF, "could not open udf directory %s: %s",
				g_config.mod_lua.user_path, cf_strerror(errno));
	}

	struct dirent* entry = NULL;

	while ((entry = readdir(dir)) != NULL) {
		// readdir() also reads "." and ".." entries.
		if (strcmp(entry->d_name, ".") == 0 || strcmp(entry->d_name, "..") == 0) {
			continue;
		}

		char file_path[MAX_USER_PATH_SZ + strlen(entry->d_name) + 1];

		sprintf(file_path, "%s/%s", g_config.mod_lua.user_path, entry->d_name);

		if (remove(file_path) != 0) {
			cf_warning(AS_UDF, "failed to remove file %s: %s)", file_path,
					cf_strerror(errno));
		}
	}

	closedir(dir);

	g_udf_type_cache = cf_shash_create(cf_shash_fn_zstr, MAX_FILE_NAME_SZ,
			sizeof(uint8_t), 128, false);

	as_smd_module_load(AS_SMD_MODULE_UDF, udf_cask_smd_accept_cb, NULL, NULL);
}

//==========================================================
// Public API - info commands.
//

void
udf_cask_info_clear_cache(as_info_cmd_args* args)
{
	cf_dyn_buf* out = args->db;

	cf_debug(AS_UDF, "udf cask info clear cache");

	// Command format:
	// "udf-clear-cache:"

	mod_lua_wrlock(&mod_lua);

	as_module_event e = { .type = AS_MODULE_EVENT_CLEAR_CACHE };

	as_module_update(&mod_lua, &e);

	mod_lua_unlock(&mod_lua);

	as_module_update(&mod_wasm, &e);

	as_info_respond_ok(out);
}

void
udf_cask_info_get(as_info_cmd_args* args)
{
	const char* params = args->params;
	cf_dyn_buf* out = args->db;

	cf_debug(AS_UDF, "udf cask info get");

	// Command format:
	// "udf-get:filename=<name>"

	char filename[MAX_FILE_NAME_SZ];
	int filename_len = (int)sizeof(filename);

	if (as_info_parameter_get(params, "filename", filename, &filename_len) != 0) {
		cf_warning(AS_UDF, "invalid or missing filename");
		cf_dyn_buf_append_string(out, "error=invalid_filename");
		return;
	}

	if (! udf_filename_is_valid(filename)) {
		cf_warning(AS_UDF, "udf-get: rejecting invalid filename");
		cf_dyn_buf_append_string(out, "error=invalid_filename");
		return;
	}

	mod_lua_rdlock(&mod_lua);

	size_t buf_sz;
	int err = 0; // quiet older distros
	uint8_t* buf = file_read(filename, &buf_sz, &err);

	mod_lua_unlock(&mod_lua);

	if (buf != NULL) {
		// The "content" field is the raw file base-64 encoded.

		size_t content_len = cf_b64_encoded_len(buf_sz);
		uint8_t* content = cf_malloc(content_len);

		cf_b64_encode(buf, buf_sz, (char*)content);

		// Response format:
		// "type=<type>;content=<base-64-encoded-lua-code>"

		// Note - removed "gen" field (unused by client) in 5.8.

		const char* type_str = udf_filename_has_ext(filename, ".wasm")
				? WASM_TYPE_STR
				: LUA_TYPE_STR;

		cf_dyn_buf_append_string(out, "type=");
		cf_dyn_buf_append_string(out, type_str);
		cf_dyn_buf_append_string(out, ";content=");
		cf_dyn_buf_append_buf(out, content, content_len);
		cf_dyn_buf_append_string(out, ";");

		cf_free(buf);
		cf_free(content);
	}
	else {
		switch (err) {
		case 1:
			cf_dyn_buf_append_string(out, "error=not_found");
			break;
		case 2:
			cf_dyn_buf_append_string(out, "error=empty");
			break;
		default:
			cf_dyn_buf_append_string(out, "error=unknown_error");
			break;
		}
	}
}

void
udf_cask_info_list(as_info_cmd_args* args)
{
	cf_dyn_buf* out = args->db;
	cf_debug(AS_UDF, "udf cask info list");

	// Command format:
	// "udf-list"

	udf_get_data_t get_data = { .db = out, .done = false };

	// Collects a list with format:
	// "filename=<name>;hash=<hex-string-hash>;type=<type>; ... "

	// The "hash" field is the SMD value SHA1-hashed, as a hex string. The
	// SMD value is a JSON-formatted object, within which is base-64-encoded
	// LUA code (i.e. base-64-encoded raw file content). Note - this is
	// different to what the client generates in the "udf-get" command.

	as_smd_get_all(AS_SMD_MODULE_UDF, udf_cask_smd_get_all_cb, &get_data);
}

void
udf_cask_info_put(as_info_cmd_args* args)
{
	const char* params = args->params;
	cf_dyn_buf* out = args->db;

	cf_debug(AS_UDF, "UDF CASK INFO PUT");

	// Command format:
	// "udf-put:filename=<name>;content-len=<len>[;udf-type=<type>];content=<base-64-encoded-lua-code>"

	char filename[MAX_FILE_NAME_SZ];
	int filename_len = (int)sizeof(filename);

	if (as_info_parameter_get(params, "filename", filename, &filename_len) != 0) {
		cf_warning(AS_UDF, "invalid or missing filename");
		cf_dyn_buf_append_string(out, "error=invalid_filename");
		return;
	}

	if (! udf_filename_is_valid(filename)) {
		cf_warning(AS_UDF, "udf-put: rejecting invalid filename");
		cf_dyn_buf_append_string(out, "error=invalid_filename");
		return;
	}

	// Leading-dot is already rejected by udf_filename_is_valid.
	char* dot = strrchr(filename, '.');

	if (dot == NULL || strlen(dot) == 1) {
		// Invalid - no dot, OR dot at end.
		cf_warning(AS_UDF, "udf-put: filename must have an extension");
		cf_dyn_buf_append_string(out, "error=invalid_filename");
		return;
	}

	char udf_type[16] = { 0 };
	int udf_type_len = (int)sizeof(udf_type);

	int pg = as_info_parameter_get(params, "udf-type", udf_type, &udf_type_len);

	if (pg == -1) {
		// Default is LUA.
		strcpy(udf_type, LUA_TYPE_STR);
	}
	else if (pg == -2) {
		cf_warning(AS_UDF, "udf-put: udf-type parameter too long");
		cf_dyn_buf_append_string(out, "error=invalid_udf_type");
		return;
	}
	else if (! is_valid_udf_type(udf_type)) {
		cf_warning(AS_UDF, "invalid udf-type %s", udf_type);
		cf_dyn_buf_append_string(out, "error=invalid_udf_type");
		return;
	}

	bool is_wasm_ext = udf_filename_has_ext(filename, ".wasm");
	bool is_wasm_type = (strcmp(udf_type, WASM_TYPE_STR) == 0);

	if (is_wasm_type != is_wasm_ext) {
		cf_warning(AS_UDF, "udf-put: udf-type %s does not match filename %s",
				udf_type, filename);
		cf_dyn_buf_append_string(out, "error=invalid_udf_type");
		return;
	}

	// Allowlist: with the sandbox on, only .lua and .wasm UDFs are accepted.
	// Catches SONAME shapes (foo.so.1) and any other extension a ".so" denylist
	// would miss. Case-sensitive (see udf_filename_has_ext) - foo.LUA/foo.WASM
	// are rejected here rather than persisted and silently failing at invocation.
	if (g_config.mod_lua.unsafe_lua_disabled &&
			! is_allowed_sandbox_udf(filename)) {
		cf_warning(AS_UDF, "udf-put: unsafe Lua disabled: %s", filename);
		cf_dyn_buf_append_string(out, "error=unsafe_lua_disabled");
		return;
	}

	char content_len[10 + 1];
	int content_len_len = (int)sizeof(content_len);

	if (as_info_parameter_get(params, "content-len", content_len,
				&content_len_len) != 0) {
		cf_warning(AS_UDF, "invalid or missing content-len");
		cf_dyn_buf_append_string(out, "error=invalid_content_len");
		return;
	}

	char stem[MAX_FILE_NAME_SZ];

	if (! udf_extract_stem(filename, stem, sizeof(stem))) {
		cf_warning(AS_UDF, "udf-put: invalid stem for %s", filename);
		cf_dyn_buf_append_string(out, "error=invalid_filename");
		return;
	}

	// Best-effort stem conflict check and aggregate SMD size accounting.
	udf_put_check_t put_check = {
		.filename = filename,
		.stem = stem,
		.is_wasm = is_wasm_ext,
		.conflict_found = (! is_wasm_ext && mod_wasm_has(stem)),
		.other_smd_bytes = 0,
		.existing_smd_bytes = 0,
	};

	if (put_check.conflict_found) {
		cf_warning(AS_UDF, "udf-put: stem conflict registering %s", filename);
		cf_dyn_buf_append_string(out, "error=stem_conflict");
		return;
	}

	as_smd_get_all(AS_SMD_MODULE_UDF, udf_cask_put_check_cb, &put_check);

	if (put_check.conflict_found) {
		cf_warning(AS_UDF, "udf-put: stem conflict registering %s", filename);
		cf_dyn_buf_append_string(out, "error=stem_conflict");
		return;
	}

	uint32_t len32;

	if (! parse_strict_u32(content_len, &len32) || len32 == 0 ||
			len32 % 4 != 0) {
		cf_warning(AS_UDF, "invalid content-len %s", content_len);
		cf_dyn_buf_append_string(out, "error=invalid_content_len");
		return;
	}

	uint64_t max_decoded = is_wasm_ext ? g_config.mod_wasm.max_module_bytes
									   : (uint64_t)MAX_UDF_CONTENT_LENGTH;
	uint64_t decoded_bound = ((uint64_t)(len32 / 4)) * 3ULL;

	if (decoded_bound > max_decoded + 2ULL) {
		cf_warning(AS_UDF, "%s file encoded size:%u exceeds max %lu bytes",
				is_wasm_ext ? "wasm" : "lua", len32, max_decoded);
		cf_dyn_buf_append_string(out,
				is_wasm_ext ? "error=invalid_udf_content_len"
							: "error=invalid_udf_content_len,>1M");
		return;
	}

	size_t sz = (size_t)len32 + 1;
	char* content = (char*)cf_malloc(sz);
	int i_content_len = (int)sz;

	if (as_info_parameter_get(params, "content", content, &i_content_len) != 0 ||
			(uint32_t)i_content_len != len32) {
		cf_warning(AS_UDF, "invalid or missing content");
		cf_dyn_buf_append_string(out, "error=invalid_content");
		cf_free(content);
		return;
	}

	uint32_t encoded_len = len32;
	uint32_t decoded_len = cf_b64_decoded_buf_size(encoded_len);
	char* decoded_str = cf_malloc(decoded_len);

	if (! cf_b64_validate_and_decode(content, encoded_len,
				(uint8_t*)decoded_str, &decoded_len)) {
		cf_warning(AS_UDF, "invalid base64 content");
		cf_dyn_buf_append_string(out, "error=invalid_base64_content");
		cf_free(decoded_str);
		cf_free(content);
		return;
	}

	if ((uint64_t)decoded_len > max_decoded) {
		cf_warning(AS_UDF, "%s file size:%u > %lu",
				is_wasm_ext ? "wasm" : "lua", decoded_len, max_decoded);
		cf_dyn_buf_append_string(out,
				is_wasm_ext ? "error=invalid_udf_content_len"
							: "error=invalid_udf_content_len,>1M");
		cf_free(decoded_str);
		cf_free(content);
		return;
	}

	as_module_error err;
	int rv = as_module_validate(is_wasm_ext ? &mod_wasm : &mod_lua, NULL,
			filename, decoded_str, decoded_len, &err);

	cf_free(decoded_str);

	if (rv != 0) {
		cf_warning(AS_UDF, "udf-put: compile error: [%s:%d] %s", err.file,
				err.line, err.message);

		cf_dyn_buf_append_string(out, "error=compile_error");
		cf_dyn_buf_append_string(out, ";file=");
		cf_dyn_buf_append_string(out, err.file);
		cf_dyn_buf_append_string(out, ";line=");
		cf_dyn_buf_append_uint32(out, err.line);

		uint32_t message_len = strlen(err.message);
		uint32_t enc_message_len = cf_b64_encoded_len(message_len);
		char enc_message[enc_message_len];

		cf_b64_encode((const uint8_t*)err.message, message_len, enc_message);

		cf_dyn_buf_append_string(out, ";message=");
		cf_dyn_buf_append_buf(out, (uint8_t*)enc_message, enc_message_len);

		cf_free(content);
		return;
	}

	json_t* udf_obj = json_object();

	int e = 0;

	e += json_object_set_new(udf_obj, "content64", json_string(content));
	e += json_object_set_new(udf_obj, "type", json_string(udf_type));
	e += json_object_set_new(udf_obj, "name", json_string(filename));

	cf_free(content);

	if (e != 0) {
		cf_warning(AS_UDF, "could not encode UDF object");
		cf_dyn_buf_append_string(out, "error=json_error");
		json_decref(udf_obj);
		return;
	}

	char* udf_obj_str = json_dumps(udf_obj, 0);

	json_decref(udf_obj);

	if (udf_obj_str == NULL) {
		cf_warning(AS_UDF, "could not serialize UDF JSON object");
		cf_dyn_buf_append_string(out, "error=json_error");
		return;
	}

	size_t new_smd_bytes = strlen(udf_obj_str);

	if (put_check.other_smd_bytes + (uint64_t)new_smd_bytes >
					AS_SMD_UDF_MAX_TOTAL_VALUE_BYTES &&
			! (put_check.existing_smd_bytes > 0 &&
					(uint64_t)new_smd_bytes <= put_check.existing_smd_bytes)) {
		cf_warning(AS_UDF,
				"UDF module %s/%s would exceed aggregate SMD UDF size limit (%lu + %zu > %llu)",
				g_config.mod_lua.user_path, filename, put_check.other_smd_bytes,
				new_smd_bytes, AS_SMD_UDF_MAX_TOTAL_VALUE_BYTES);
		cf_dyn_buf_append_string(out, "error=invalid_udf_content_len");
		cf_free(udf_obj_str);
		return;
	}

	cf_debug(AS_UDF, "created json object %s", udf_obj_str);

	as_smd_set_status smd_status = as_smd_set_blocking_ex(AS_SMD_MODULE_UDF,
			filename, udf_obj_str, 0);

	if (smd_status == AS_SMD_SET_OK) {
		cf_info(AS_UDF, "UDF module %s/%s registered",
				g_config.mod_lua.user_path, filename);
		as_info_respond_ok(out);
	}
	else if (smd_status == AS_SMD_SET_REJECTED) {
		cf_warning(AS_UDF,
				"UDF module %s/%s registration rejected by SMD admission",
				g_config.mod_lua.user_path, filename);
		cf_dyn_buf_append_string(out, "error=invalid_udf_content_len");
	}
	else {
		cf_warning(AS_UDF, "UDF module %s/%s registration timed out",
				g_config.mod_lua.user_path, filename);
		cf_dyn_buf_append_string(out, "error=timeout");
	}

	cf_free(udf_obj_str);
}

void
udf_cask_info_remove(as_info_cmd_args* args)
{
	const char* params = args->params;
	cf_dyn_buf* out = args->db;

	cf_debug(AS_UDF, "udf cask info remove");

	// Command format:
	// "udf-remove:filename=<name>"

	char filename[MAX_FILE_NAME_SZ];
	int filename_len = (int)sizeof(filename);

	if (as_info_parameter_get(params, "filename", filename, &filename_len) != 0) {
		cf_warning(AS_UDF, "invalid or missing filename");
		cf_dyn_buf_append_string(out, "error=invalid_filename");
		return;
	}

	if (! udf_filename_is_valid(filename)) {
		cf_warning(AS_UDF, "udf-remove: rejecting invalid filename");
		cf_dyn_buf_append_string(out, "error=invalid_filename");
		return;
	}

	char file_path[strlen(g_config.mod_lua.user_path) + 1 + filename_len + 1];

	sprintf(file_path, "%s/%s", g_config.mod_lua.user_path, filename);

	if (! as_smd_delete_blocking(AS_SMD_MODULE_UDF, filename, 0)) {
		cf_warning(AS_UDF, "UDF module %s remove timed out", file_path);
		cf_dyn_buf_append_string(out, "error=timeout");
		return;
	}

	cf_info(AS_UDF, "UDF module %s removed", file_path);
	as_info_respond_ok(out);
}

//==========================================================
// Local helpers - SMD callbacks.
//

static void
udf_cask_smd_accept_cb(const cf_vector* items, as_smd_accept_type accept_type)
{
	for (uint32_t i = 0; i < cf_vector_size(items); i++) {
		as_smd_item* item = cf_vector_get_ptr(items, i);

		size_t key_len = strlen(item->key);

		if (key_len >= MAX_FILE_NAME_SZ) {
			cf_warning(AS_UDF, "ignoring UDF SMD item: filename too long (%zu)",
					key_len);
			continue;
		}

		// item->key fails the predicate, so by definition it contains a byte
		// outside [A-Za-z0-9._-$] or starts with '.' - don't echo it raw.
		if (! udf_filename_is_valid(item->key)) {
			cf_warning(AS_UDF,
					"ignoring UDF SMD item: invalid filename (len %zu)",
					key_len);
			continue;
		}

		bool is_wasm = udf_filename_has_ext(item->key, ".wasm");

		// Remove (never at startup).
		if (item->value == NULL) {
			cf_assert(accept_type != AS_SMD_ACCEPT_OPT_START, AS_UDF,
					"got smd tombstone at startup");

			udf_type_cache_delete(item->key);

			as_module_event e = { .type = AS_MODULE_EVENT_FILE_REMOVE,
				.data.filename = item->key };

			mod_lua_wrlock(&mod_lua);

			file_remove(item->key);

			if (! is_wasm) {
				as_module_update(&mod_lua, &e);
			}

			mod_lua_unlock(&mod_lua);

			if (is_wasm) {
				as_module_update(&mod_wasm, &e);
			}

			continue;
		}
		// else - set (startup and runtime).

		if (g_config.mod_lua.unsafe_lua_disabled &&
				! is_allowed_sandbox_udf(item->key)) {
			cf_warning(AS_UDF,
					"ignoring SMD UDF item (unsafe Lua disabled): %s (accept_type %d)",
					item->key, accept_type);
			continue;
		}

		json_error_t json_error;
		json_t* item_obj = json_loads(item->value, 0, &json_error);

		if (item_obj == NULL) {
			cf_warning(AS_UDF,
					"failed to parse UDF \"%s\" with JSON error: %s ; source: %s ; line: %d ; column: %d ; position: %d",
					item->key, json_error.text, json_error.source,
					json_error.line, json_error.column, json_error.position);
			udf_type_cache_delete(item->key);
			if (is_wasm) {
				mod_wasm_file_failed(item->key, "failed to parse SMD JSON");
			}
			continue;
		}

		json_t* type_obj = json_object_get(item_obj, "type");
		const char* json_type = json_string_value(type_obj);
		uint8_t cached_type = is_wasm ? UDF_CACHED_TYPE_WASM
									  : UDF_CACHED_TYPE_LUA;

		if (json_type != NULL && is_valid_udf_type(json_type)) {
			cached_type = (strcmp(json_type, WASM_TYPE_STR) == 0)
					? UDF_CACHED_TYPE_WASM
					: UDF_CACHED_TYPE_LUA;
		}

		udf_type_cache_set(item->key, cached_type);

		json_t* content64_obj = json_object_get(item_obj, "content64");
		const char* content = json_string_value(content64_obj);

		if (content == NULL) {
			cf_warning(AS_UDF, "missing content64 string for %s", item->key);
			if (is_wasm) {
				mod_wasm_file_failed(item->key, "missing content64 in SMD item");
			}
			json_decref(item_obj);
			continue;
		}

		size_t encoded_sz = strlen(content);
		uint64_t max_decoded = is_wasm ? g_config.mod_wasm.max_module_bytes
									   : (uint64_t)MAX_UDF_CONTENT_LENGTH;

		if (encoded_sz == 0 || encoded_sz % 4 != 0 ||
				encoded_sz > UINT32_MAX ||
				((uint64_t)(encoded_sz / 4)) * 3ULL > max_decoded + 2ULL) {
			cf_warning(AS_UDF, "invalid or oversized base64 content for %s",
					item->key);
			if (is_wasm) {
				mod_wasm_file_failed(item->key,
						"invalid or oversized base64 content in SMD item");
			}
			json_decref(item_obj);
			continue;
		}

		uint32_t encoded_len = (uint32_t)encoded_sz;
		uint32_t decoded_len = cf_b64_decoded_buf_size(encoded_len);
		char* decoded_str = cf_malloc(decoded_len);

		if (! cf_b64_validate_and_decode(content, encoded_len,
					(uint8_t*)decoded_str, &decoded_len) ||
				(uint64_t)decoded_len > max_decoded) {
			cf_warning(AS_UDF, "invalid base64 content for %s", item->key);
			if (is_wasm) {
				mod_wasm_file_failed(item->key,
						"invalid base64 content in SMD item");
			}
			cf_free(decoded_str);
			json_decref(item_obj);
			continue;
		}

		as_module_event e = { .type = AS_MODULE_EVENT_FILE_ADD,
			.data.filename = item->key };

		mod_lua_wrlock(&mod_lua);

		bool rv = file_write(item->key, (uint8_t*)decoded_str, decoded_len);

		cf_free(decoded_str);
		json_decref(item_obj);

		if (rv && ! is_wasm) {
			as_module_update(&mod_lua, &e);
		}

		mod_lua_unlock(&mod_lua);

		if (is_wasm) {
			if (rv) {
				// Compile/publish outside mod_lua_wrlock; note SMD accept still
				// executes under smd_lock().
				as_module_update(&mod_wasm, &e);
			}
			else {
				mod_wasm_file_failed(item->key,
						"failed to write wasm file to disk");
			}
		}
	}
}

static void
udf_cask_put_check_cb(const cf_vector* items, void* udata)
{
	udf_put_check_t* check = (udf_put_check_t*)udata;

	for (uint32_t i = 0; i < cf_vector_size(items); i++) {
		as_smd_item* item = cf_vector_get_ptr(items, i);

		if (item->value == NULL) {
			continue;
		}

		if (strcmp(item->key, check->filename) == 0) {
			check->existing_smd_bytes = (uint64_t)strlen(item->value);
			continue;
		}

		check->other_smd_bytes += (uint64_t)strlen(item->value);

		if (check->conflict_found) {
			continue;
		}

		if (strlen(item->key) >= MAX_FILE_NAME_SZ ||
				! udf_filename_is_valid(item->key)) {
			continue;
		}

		char item_stem[MAX_FILE_NAME_SZ];

		if (! udf_extract_stem(item->key, item_stem, sizeof(item_stem))) {
			continue;
		}

		bool item_is_wasm = udf_filename_has_ext(item->key, ".wasm");

		if (strcmp(item_stem, check->stem) == 0 &&
				item_is_wasm != check->is_wasm) {
			check->conflict_found = true;
		}
	}
}

static void
udf_cask_smd_get_all_cb(const cf_vector* items, void* udata)
{
	udf_get_data_t* get_data = (udf_get_data_t*)udata;
	cf_dyn_buf* out = get_data->db;

	for (uint32_t i = 0; i < cf_vector_size(items); i++) {
		as_smd_item* item = cf_vector_get_ptr(items, i);

		if (item->value == NULL) {
			continue;
		}

		// Belt-and-braces: udf_cask_smd_accept_cb already filters bad keys at
		// ingest, but list runs over whatever the local SMD store contains -
		// peer state from older builds or pre-fix on-disk state could still
		// hold a poisoned key, and the response separators are ',' and ';'.
		if (strlen(item->key) >= MAX_FILE_NAME_SZ ||
				! udf_filename_is_valid(item->key)) {
			continue;
		}

		const char* type_str = udf_type_cache_lookup(item->key);

		cf_dyn_buf_append_string(out, "filename=");
		cf_dyn_buf_append_string(out, item->key);
		cf_dyn_buf_append_string(out, ",");

		unsigned char hash[CF_SHA_DIGEST_LENGTH];

		cf_SHA1((uint8_t*)item->value, strlen(item->value), hash);

		char hex_buf[(CF_SHA_DIGEST_LENGTH * 2) + 1];
		char* at = hex_buf;

		for (uint32_t j = 0; j < CF_SHA_DIGEST_LENGTH; j++) {
			at += sprintf(at, "%02x", hash[j]);
		}

		cf_dyn_buf_append_string(out, "hash=");
		cf_dyn_buf_append_buf(out, (uint8_t*)hex_buf, CF_SHA_DIGEST_LENGTH * 2);
		cf_dyn_buf_append_string(out, ",type=");
		cf_dyn_buf_append_string(out, type_str);
		cf_dyn_buf_append_string(out, ";");
	}

	get_data->done = true;
}

//==========================================================
// Local helpers - file utilities.
//

static uint8_t*
file_read(const char* filename, size_t* p_sz, int* err)
{
	char file_path[MAX_FILE_PATH_SZ];
	int n = snprintf(file_path, sizeof(file_path), "%s/%s",
			g_config.mod_lua.user_path, filename);

	if (n < 0 || (size_t)n >= sizeof(file_path)) {
		cf_warning(AS_UDF, "file path too long for %s", filename);
		*err = -1;
		return NULL;
	}

	FILE* file = fopen(file_path, "rb");

	if (file == NULL) {
		cf_warning(AS_UDF, "failed to open file %s: %s", file_path,
				cf_strerror(errno));
		*err = 1;
		return NULL;
	}

	if (fseek(file, 0, SEEK_END) != 0) {
		cf_crash(AS_UDF, "failed file seek for %s: %s", file_path,
				cf_strerror(errno));
	}

	long int rv = ftell(file);

	if (rv < 0) {
		cf_crash(AS_UDF, "failed file tell for %s: %s", file_path,
				cf_strerror(errno));
	}

	if (rv == 0) {
		cf_warning(AS_UDF, "file %s is empty", file_path);
		fclose(file);
		*err = 2;
		return NULL;
	}

	if (fseek(file, 0, SEEK_SET) != 0) {
		cf_crash(AS_UDF, "failed file seek for %s: %s", file_path,
				cf_strerror(errno));
	}

	size_t sz = (size_t)rv;
	uint8_t* buf = cf_malloc(sz);

	if (fread(buf, sz, 1, file) != 1) {
		cf_warning(AS_UDF, "failed file read for %s: %s", file_path,
				cf_strerror(errno));
		cf_free(buf);
		fclose(file);
		*err = -1;
		return NULL;
	}

	fclose(file);
	*p_sz = sz;

	return buf;
}

static bool
file_write(const char* filename, const uint8_t* buf, size_t sz)
{
	char file_path[MAX_FILE_PATH_SZ];
	// Leading-dot template cannot collide with any valid UDF registration
	// (udf_filename_is_valid rejects leading '.') and mkstemp uses O_EXCL.
	char tmp_path[MAX_USER_PATH_SZ + 32];
	int n1 = snprintf(file_path, sizeof(file_path), "%s/%s",
			g_config.mod_lua.user_path, filename);
	int n2 = snprintf(tmp_path, sizeof(tmp_path), "%s/.udf.tmp.XXXXXX",
			g_config.mod_lua.user_path);

	if (n1 < 0 || (size_t)n1 >= sizeof(file_path) || n2 < 0 ||
			(size_t)n2 >= sizeof(tmp_path)) {
		cf_warning(AS_UDF, "file path too long for %s", filename);
		return false;
	}

	int fd = mkstemp(tmp_path);

	if (fd < 0) {
		cf_warning(AS_UDF, "failed to create temp file for %s: %s", file_path,
				cf_strerror(errno));
		return false;
	}

	FILE* file = fdopen(fd, "wb");

	if (file == NULL) {
		cf_warning(AS_UDF, "failed to wrap temp file %s: %s", tmp_path,
				cf_strerror(errno));
		close(fd);
		unlink(tmp_path);
		return false;
	}

	if (sz > 0 && fwrite(buf, 1, sz, file) != sz) {
		cf_warning(AS_UDF, "failed file write for %s: %s", tmp_path,
				cf_strerror(errno));
		fclose(file);
		unlink(tmp_path);
		return false;
	}

	if (fclose(file) != 0) {
		cf_warning(AS_UDF, "failed file close for %s: %s", tmp_path,
				cf_strerror(errno));
		unlink(tmp_path);
		return false;
	}

	if (rename(tmp_path, file_path) != 0) {
		cf_warning(AS_UDF, "failed atomic rename %s -> %s: %s", tmp_path,
				file_path, cf_strerror(errno));
		unlink(tmp_path);
		return false;
	}

	return true;
}

static void
file_remove(const char* filename)
{
	char file_path[MAX_FILE_PATH_SZ];
	int n = snprintf(file_path, sizeof(file_path), "%s/%s",
			g_config.mod_lua.user_path, filename);

	if (n < 0 || (size_t)n >= sizeof(file_path)) {
		cf_warning(AS_UDF, "file path too long to remove %s", filename);
		return;
	}

	if (unlink(file_path) != 0 && errno != ENOENT) {
		cf_warning(AS_UDF, "failed to remove file %s: %s", file_path,
				cf_strerror(errno));
	}
}
