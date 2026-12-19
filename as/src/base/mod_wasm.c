/*
 * mod_wasm.c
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

//==========================================================
// Includes.
//

#include "base/mod_wasm.h"

#include <limits.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "aerospike/as_aerospike.h"
#include "aerospike/as_arraylist.h"
#include "aerospike/as_boolean.h"
#include "aerospike/as_bytes.h"
#include "aerospike/as_double.h"
#include "aerospike/as_geojson.h"
#include "aerospike/as_integer.h"
#include "aerospike/as_list.h"
#include "aerospike/as_map.h"
#include "aerospike/as_module.h"
#include "aerospike/as_nil.h"
#include "aerospike/as_orderedmap.h"
#include "aerospike/as_rec.h"
#include "aerospike/as_result.h"
#include "aerospike/as_string.h"
#include "aerospike/as_timer.h"
#include "aerospike/as_udf_context.h"
#include "aerospike/as_val.h"
#include "citrusleaf/alloc.h"
#include "citrusleaf/cf_clock.h"
#include "citrusleaf/cf_digest.h"

#include "dynbuf.h"
#include "log.h"

#include "base/cfg.h"
#include "base/datamodel.h"
#include "base/proto.h"
#include "base/thr_info.h"
#include "base/transaction.h"
#include "base/udf_cask.h"
#include "base/udf_record.h"
#include "geospatial/geospatial.h"

#include "mod_wasm_runtime.h"

//==========================================================
// Typedefs & constants.
//

// Match aerospike::wasm wire frame limits (modules/mod-wasm/shared/inc/plugin_abi.h).
#define MOD_WASM_MAX_WIRE_DEPTH 32U
#define MOD_WASM_MAX_WIRE_ELEMENTS 65536U
#define MOD_WASM_MAX_WIRE_BYTES (4U * 1024U * 1024U)
#define MOD_WASM_ERR_BUF_SZ 1024U
#define MOD_WASM_INFO_ERR_MAX 256U
#define MOD_WASM_LOG_MSG_MAX 1024U
#define MOD_WASM_STEM_MAX_SZ 128U
#define MOD_WASM_USER_PATH_MAX_SZ 256U
#define MOD_WASM_FILE_PATH_MAX_SZ \
	(MOD_WASM_USER_PATH_MAX_SZ + MOD_WASM_STEM_MAX_SZ + 8U)

typedef struct mod_wasm_state_s {
	mod_wasm_runtime_t* runtime;
	char user_path[MOD_WASM_USER_PATH_MAX_SZ];
} mod_wasm_state;

typedef struct mod_wasm_call_ctx_s {
	as_udf_context* udf_ctx;
	as_rec* rec;
	as_stream* istream;
	as_stream* ostream;
	bool (*is_abandoned)(void*);
	uint64_t (*deadline_ns)(void*);
	void* aggr_udata;
	bool is_stream;
} mod_wasm_call_ctx;

typedef struct wasm_conv_budget_s {
	size_t remaining_elements;
	size_t remaining_bytes;
	bool limit_exceeded;
} wasm_conv_budget;

typedef struct as_list_to_wasm_ctx_s {
	mod_wasm_val_t* list;
	wasm_conv_budget* budget;
	uint32_t depth;
	bool ok;
} as_list_to_wasm_ctx;

typedef struct as_map_to_wasm_ctx_s {
	mod_wasm_val_t* map;
	wasm_conv_budget* budget;
	uint32_t depth;
	bool ok;
} as_map_to_wasm_ctx;

typedef struct wasm_list_to_as_ctx_s {
	as_arraylist* list;
	uint32_t depth;
	bool ok;
} wasm_list_to_as_ctx;

typedef struct wasm_map_to_as_ctx_s {
	as_orderedmap* map;
	uint32_t depth;
	bool ok;
} wasm_map_to_as_ctx;

typedef struct wasm_bin_names_cb_ctx_s {
	mod_wasm_val_t* out_list;
	bool ok;
} wasm_bin_names_cb_ctx;

//==========================================================
// Forward declarations.
//

static int hook_destroy(as_module* m);
static int hook_update(as_module* m, as_module_event* e);
static int hook_validate(as_module* m, as_aerospike* as, const char* filename,
		const char* content, uint32_t size, as_module_error* err);
static int hook_apply_record(as_module* m, as_udf_context* ctx,
		const char* filename, const char* function, as_rec* rec, as_list* args,
		as_result* res);
static int hook_apply_stream(as_module* m, as_udf_context* ctx,
		const char* filename, const char* function, as_stream* istream,
		as_list* args, as_stream* ostream, as_result* res);

static mod_wasm_val_t* as_val_to_wasm(const as_val* val, uint32_t depth,
		wasm_conv_budget* budget);
static as_val* wasm_to_as_val(const mod_wasm_val_t* val, uint32_t depth);

//==========================================================
// Globals.
//

static mod_wasm_state g_wasm_state = { .runtime = NULL, .user_path = { 0 } };
static const as_map_hooks* g_orderedmap_hooks = NULL;

static const as_module_hooks g_mod_wasm_hooks = {
	.destroy = hook_destroy,
	.update = hook_update,
	.validate = hook_validate,
	.apply_record = hook_apply_record,
	.apply_stream = hook_apply_stream,
};

as_module mod_wasm = {
	.source = &g_wasm_state,
	.hooks = &g_mod_wasm_hooks,
};

//==========================================================
// Local helpers - utilities.
//

static bool
extract_wasm_stem(const char* filename, char* out_stem, size_t out_cap)
{
	if (filename == NULL || out_stem == NULL || out_cap == 0) {
		return false;
	}

	if (! udf_filename_has_ext(filename, ".wasm")) {
		return false;
	}

	size_t stem_len = strlen(filename) - 5;

	if (stem_len == 0 || stem_len >= out_cap) {
		return false;
	}

	memcpy(out_stem, filename, stem_len);
	out_stem[stem_len] = '\0';

	return true;
}

static bool
copy_bin_name(const char* name, size_t name_len, char out[AS_BIN_NAME_MAX_SZ])
{
	if ((name == NULL && name_len > 0) || name_len >= AS_BIN_NAME_MAX_SZ) {
		return false;
	}

	if (name_len > 0 && memchr(name, '\0', name_len) != NULL) {
		return false;
	}

	if (name_len > 0) {
		memcpy(out, name, name_len);
	}

	out[name_len] = '\0';
	return true;
}

static inline bool
ctx_is_timed_out(const mod_wasm_call_ctx* c)
{
	if (c == NULL) {
		return false;
	}

	if (c->is_stream) {
		if (c->is_abandoned != NULL && c->is_abandoned(c->aggr_udata)) {
			return true;
		}

		if (c->deadline_ns != NULL) {
			uint64_t deadline = c->deadline_ns(c->aggr_udata);

			if (deadline != 0 && cf_getns() >= deadline) {
				return true;
			}
		}
	}
	else if (c->rec != NULL) {
		const udf_record* urecord = (const udf_record*)as_rec_source(c->rec);

		if (urecord != NULL && urecord->tr != NULL &&
				urecord->tr->end_time != 0 &&
				cf_getns() >= urecord->tr->end_time) {
			return true;
		}
	}

	if (c->udf_ctx != NULL && c->udf_ctx->timer != NULL) {
		return as_timer_timedout(c->udf_ctx->timer);
	}

	return false;
}

static inline bool
budget_take_bytes(wasm_conv_budget* budget, size_t nbytes)
{
	if (nbytes > budget->remaining_bytes) {
		budget->limit_exceeded = true;
		return false;
	}

	budget->remaining_bytes -= nbytes;
	return true;
}

static inline bool
budget_take_elements(wasm_conv_budget* budget, size_t count)
{
	if (count > budget->remaining_elements) {
		budget->limit_exceeded = true;
		return false;
	}

	budget->remaining_elements -= count;
	return true;
}

static bool
is_supported_blob_subtype(uint8_t subtype)
{
	switch (subtype) {
	case AS_BYTES_BLOB:
	case AS_BYTES_JAVA:
	case AS_BYTES_CSHARP:
	case AS_BYTES_PYTHON:
	case AS_BYTES_RUBY:
	case AS_BYTES_PHP:
	case AS_BYTES_ERLANG:
	case AS_BYTES_VECTOR:
	case AS_BYTES_HLL:
		return true;
	default:
		return false;
	}
}

static bool
is_val_cached_in_urecord(const udf_record* urecord, const as_val* val)
{
	if (urecord == NULL || val == NULL) {
		return false;
	}

	for (uint32_t i = 0; i < urecord->n_updates; i++) {
		if (urecord->updates[i].value == val) {
			return true;
		}
	}

	return false;
}

static cf_log_level
map_wasm_log_level(int32_t level)
{
	switch (level) {
	case 0: // LogLevel::kError
	case 1: // LogLevel::kWarn
		return CF_WARNING;
	case 2: // LogLevel::kInfo
		return CF_INFO;
	case 3: // LogLevel::kDebug
	default:
		return CF_DEBUG;
	}
}

static int64_t
compute_call_timeout_ns(const as_udf_context* ctx, const as_rec* rec)
{
	const udf_record* urecord =
			(rec != NULL) ? (const udf_record*)as_rec_source(rec) : NULL;

	if (urecord != NULL && urecord->tr != NULL && urecord->tr->end_time != 0) {
		uint64_t now = cf_getns();

		if (now >= urecord->tr->end_time) {
			return -1;
		}

		uint64_t rem = urecord->tr->end_time - now;
		return (rem > (uint64_t)INT64_MAX) ? INT64_MAX : (int64_t)rem;
	}

	if (ctx != NULL && ctx->timer != NULL) {
		if (as_timer_timedout(ctx->timer)) {
			return -1;
		}

		uint64_t ms = as_timer_timeslice(ctx->timer);

		if (ms > (uint64_t)(INT64_MAX / 1000000ULL)) {
			return INT64_MAX;
		}

		return (int64_t)(ms * 1000000ULL);
	}

	return 0;
}

static void
append_sanitized_info_field(cf_dyn_buf* db, const char* s, size_t max_len)
{
	if (s == NULL) {
		return;
	}

	char buf[MOD_WASM_INFO_ERR_MAX];
	size_t limit = max_len < sizeof(buf) ? max_len : sizeof(buf);
	size_t out_len = 0;

	for (size_t i = 0; s[i] != '\0' && out_len < limit; i++) {
		unsigned char ch = (unsigned char)s[i];

		if (ch == ';' || ch == ',' || ch == '=' || ch == '\r' || ch == '\n' ||
				ch < 0x20 || ch == 0x7f) {
			buf[out_len++] = ' ';
		}
		else {
			buf[out_len++] = (char)ch;
		}
	}

	if (out_len > 0) {
		cf_dyn_buf_append_buf(db, (const uint8_t*)buf, out_len);
	}
}

//==========================================================
// Local helpers - as_val <-> mod_wasm_val_t bridge.
//

static bool
as_list_to_wasm_cb(as_val* val, void* udata)
{
	as_list_to_wasm_ctx* ctx = (as_list_to_wasm_ctx*)udata;
	mod_wasm_val_t* elem = as_val_to_wasm(val, ctx->depth + 1, ctx->budget);

	if (elem == NULL) {
		ctx->ok = false;
		return false;
	}

	if (! mod_wasm_val_list_push(ctx->list, elem)) {
		ctx->ok = false;
		return false;
	}

	return true;
}

static bool
as_map_to_wasm_cb(const as_val* key, const as_val* val, void* udata)
{
	as_map_to_wasm_ctx* ctx = (as_map_to_wasm_ctx*)udata;
	mod_wasm_val_t* wk = as_val_to_wasm(key, ctx->depth + 1, ctx->budget);

	if (wk == NULL) {
		ctx->ok = false;
		return false;
	}

	mod_wasm_val_t* wv = as_val_to_wasm(val, ctx->depth + 1, ctx->budget);

	if (wv == NULL) {
		mod_wasm_val_destroy(wk);
		ctx->ok = false;
		return false;
	}

	mod_wasm_map_entry_t entry = { .key = wk, .value = wv };

	if (! mod_wasm_val_map_put(ctx->map, entry)) {
		ctx->ok = false;
		return false;
	}

	return true;
}

// Read-only traversal of an as_orderedmap without triggering as_orderedmap_merge().
// Safe for shared background-UDF (FROM_IUDF) argument lists read concurrently.
static bool
orderedmap_foreach_readonly(const as_orderedmap* om, as_map_to_wasm_ctx* cb_ctx)
{
	uint32_t src_ix = 0;

	for (uint32_t h = 0; h < om->hold_count; h++) {
		uint32_t loc = om->hold_locations[h];

		while (src_ix < loc && src_ix < om->count) {
			if (! as_map_to_wasm_cb(om->table[src_ix].key,
						om->table[src_ix].value, cb_ctx)) {
				return false;
			}
			src_ix++;
		}

		if (! as_map_to_wasm_cb(om->hold_table[h].key, om->hold_table[h].value,
					cb_ctx)) {
			return false;
		}
	}

	while (src_ix < om->count) {
		if (! as_map_to_wasm_cb(om->table[src_ix].key, om->table[src_ix].value,
					cb_ctx)) {
			return false;
		}
		src_ix++;
	}

	return true;
}

static mod_wasm_val_t*
as_val_to_wasm(const as_val* val, uint32_t depth, wasm_conv_budget* budget)
{
	if (depth > MOD_WASM_MAX_WIRE_DEPTH) {
		budget->limit_exceeded = true;
		return NULL;
	}

	if (val == NULL) {
		if (! budget_take_bytes(budget, 1)) {
			return NULL;
		}
		return mod_wasm_val_new_null();
	}

	switch (as_val_type(val)) {
	case AS_NIL:
		if (! budget_take_bytes(budget, 1)) {
			return NULL;
		}
		return mod_wasm_val_new_null();

	case AS_BOOLEAN:
		if (! budget_take_bytes(budget, 2)) {
			return NULL;
		}
		return mod_wasm_val_new_bool(as_boolean_get(as_boolean_fromval(val)));

	case AS_INTEGER:
		if (! budget_take_bytes(budget, 9)) {
			return NULL;
		}
		return mod_wasm_val_new_int64(as_integer_get(as_integer_fromval(val)));

	case AS_DOUBLE:
		if (! budget_take_bytes(budget, 9)) {
			return NULL;
		}
		return mod_wasm_val_new_float64(as_double_get(as_double_fromval(val)));

	case AS_STRING: {
		const as_string* s = as_string_fromval(val);
		const char* ptr = as_string_get(s);
		// Avoid lazy mutation of s->len on shared FROM_IUDF arguments;
		// as_string_new() initializes len to SIZE_MAX.
		size_t len = (ptr != NULL)
				? (s->len == SIZE_MAX ? strlen(ptr) : s->len)
				: 0;

		if (! budget_take_bytes(budget, 5) ||
				! budget_take_bytes(budget, len)) {
			return NULL;
		}

		return mod_wasm_val_new_string(ptr != NULL ? ptr : "", len);
	}

	case AS_GEOJSON: {
		const as_geojson* g = as_geojson_fromval(val);
		const char* ptr = as_geojson_get(g);
		// Avoid lazy mutation of g->len on shared FROM_IUDF arguments;
		// as_geojson_new() initializes len to SIZE_MAX.
		size_t len = (ptr != NULL)
				? (g->len == SIZE_MAX ? strlen(ptr) : g->len)
				: 0;

		if (! budget_take_bytes(budget, 5) ||
				! budget_take_bytes(budget, len)) {
			return NULL;
		}

		return mod_wasm_val_new_geojson(ptr != NULL ? ptr : "", len);
	}

	case AS_BYTES: {
		as_bytes* b = as_bytes_fromval(val);
		const uint8_t* ptr = as_bytes_get(b);
		uint32_t sz = as_bytes_size(b);

		if (b->type == AS_BYTES_BLOB || b->type == AS_BYTES_UNDEF) {
			if (! budget_take_bytes(budget, 5) ||
					! budget_take_bytes(budget, (size_t)sz)) {
				return NULL;
			}
			return mod_wasm_val_new_blob(ptr, (size_t)sz);
		}

		if (! budget_take_bytes(budget, 6) ||
				! budget_take_bytes(budget, (size_t)sz)) {
			return NULL;
		}

		return mod_wasm_val_new_typed_blob((uint8_t)b->type, ptr, (size_t)sz);
	}

	case AS_LIST: {
		as_list* l = as_list_fromval((as_val*)val);
		uint32_t count = as_list_size(l);

		if (! budget_take_bytes(budget, 5) ||
				! budget_take_elements(budget, (size_t)count)) {
			return NULL;
		}

		mod_wasm_val_t* wlist = mod_wasm_val_new_list((size_t)count);

		if (wlist == NULL) {
			return NULL;
		}

		as_list_to_wasm_ctx cb_ctx = {
			.list = wlist,
			.budget = budget,
			.depth = depth,
			.ok = true,
		};

		if (! as_list_foreach(l, as_list_to_wasm_cb, &cb_ctx) || ! cb_ctx.ok) {
			mod_wasm_val_destroy(wlist);
			return NULL;
		}

		return wlist;
	}

	case AS_MAP: {
		const as_map* m = as_map_fromval(val);
		uint32_t count = as_map_size(m);

		if (count > MOD_WASM_MAX_WIRE_ELEMENTS / 2) {
			budget->limit_exceeded = true;
			return NULL;
		}

		if (! budget_take_bytes(budget, 5) ||
				! budget_take_elements(budget, (size_t)count * 2)) {
			return NULL;
		}

		mod_wasm_val_t* wmap = mod_wasm_val_new_map((size_t)count);

		if (wmap == NULL) {
			return NULL;
		}

		as_map_to_wasm_ctx cb_ctx = {
			.map = wmap,
			.budget = budget,
			.depth = depth,
			.ok = true,
		};

		bool iter_ok = (g_orderedmap_hooks != NULL &&
							   m->hooks == g_orderedmap_hooks)
				? orderedmap_foreach_readonly((const as_orderedmap*)m, &cb_ctx)
				: as_map_foreach(m, as_map_to_wasm_cb, &cb_ctx);

		if (! iter_ok || ! cb_ctx.ok) {
			mod_wasm_val_destroy(wmap);
			return NULL;
		}

		return wmap;
	}

	default:
		return NULL;
	}
}

static mod_wasm_val_t*
as_val_to_wasm_root(const as_val* val, bool* out_limit_exceeded)
{
	// Root element itself consumes 1 element in WireEncoder::EncodeRoot().
	wasm_conv_budget budget = {
		.remaining_elements = MOD_WASM_MAX_WIRE_ELEMENTS - 1,
		.remaining_bytes = MOD_WASM_MAX_WIRE_BYTES,
		.limit_exceeded = false,
	};

	mod_wasm_val_t* result = as_val_to_wasm(val, 0, &budget);

	if (out_limit_exceeded != NULL) {
		*out_limit_exceeded = budget.limit_exceeded;
	}

	return result;
}

static bool
wasm_list_to_as_cb(size_t idx, const mod_wasm_val_t* elem, void* udata)
{
	(void)idx;
	wasm_list_to_as_ctx* ctx = (wasm_list_to_as_ctx*)udata;
	as_val* asv = wasm_to_as_val(elem, ctx->depth + 1);

	if (asv == NULL) {
		ctx->ok = false;
		return false;
	}

	if (as_arraylist_append(ctx->list, asv) != AS_ARRAYLIST_OK) {
		as_val_destroy(asv);
		ctx->ok = false;
		return false;
	}

	return true;
}

static bool
wasm_map_to_as_cb(size_t idx, const mod_wasm_val_t* key,
		const mod_wasm_val_t* value, void* udata)
{
	(void)idx;
	wasm_map_to_as_ctx* ctx = (wasm_map_to_as_ctx*)udata;
	as_val* ask = wasm_to_as_val(key, ctx->depth + 1);

	if (ask == NULL) {
		ctx->ok = false;
		return false;
	}

	as_val* asv = wasm_to_as_val(value, ctx->depth + 1);

	if (asv == NULL) {
		as_val_destroy(ask);
		ctx->ok = false;
		return false;
	}

	if (as_orderedmap_set(ctx->map, ask, asv) != 0) {
		as_val_destroy(ask);
		as_val_destroy(asv);
		ctx->ok = false;
		return false;
	}

	return true;
}

static as_val*
wasm_to_as_val(const mod_wasm_val_t* val, uint32_t depth)
{
	if (val == NULL || depth > MOD_WASM_MAX_WIRE_DEPTH) {
		return NULL;
	}

	switch (mod_wasm_val_type(val)) {
	case MOD_WASM_VAL_NULL:
		return (as_val*)&as_nil;

	case MOD_WASM_VAL_BOOL: {
		bool flag = false;

		if (! mod_wasm_val_as_bool(val, &flag)) {
			return NULL;
		}

		return (as_val*)(flag ? &as_true : &as_false);
	}

	case MOD_WASM_VAL_INT64: {
		int64_t num = 0;

		if (! mod_wasm_val_as_int64(val, &num)) {
			return NULL;
		}

		return (as_val*)as_integer_new(num);
	}

	case MOD_WASM_VAL_FLOAT64: {
		double num = 0.0;

		if (! mod_wasm_val_as_float64(val, &num)) {
			return NULL;
		}

		return (as_val*)as_double_new(num);
	}

	case MOD_WASM_VAL_STRING: {
		const char* ptr = NULL;
		size_t len = 0;

		if (! mod_wasm_val_as_string(val, &ptr, &len)) {
			return NULL;
		}

		char* copy = cf_malloc(len + 1);

		if (copy == NULL) {
			return NULL;
		}

		if (len > 0) {
			memcpy(copy, ptr, len);
		}

		copy[len] = '\0';

		as_string* s = as_string_new_wlen(copy, len, true);

		if (s == NULL) {
			cf_free(copy);
			return NULL;
		}

		return (as_val*)s;
	}

	case MOD_WASM_VAL_GEOJSON: {
		const char* ptr = NULL;
		size_t len = 0;

		if (! mod_wasm_val_as_geojson(val, &ptr, &len) || len == 0 ||
				len > UINT32_MAX) {
			return NULL;
		}

		// Validate GeoJSON structurally before staging so geojson_from_asval()
		// never receives an unparseable payload.
		uint64_t cellid = 0;
		geo_region_t region = NULL;

		if (! as_geojson_parse(NULL, ptr, (uint32_t)len, &cellid, &region)) {
			return NULL;
		}

		if (region != NULL) {
			uint64_t cells[MAX_REGION_CELLS];
			uint32_t ncells = 0;
			bool cover_ok = geo_region_cover(NULL, region, MAX_REGION_CELLS,
					cells, NULL, NULL, &ncells);
			geo_region_destroy(region);

			if (! cover_ok) {
				return NULL;
			}
		}

		char* copy = cf_malloc(len + 1);

		if (copy == NULL) {
			return NULL;
		}

		memcpy(copy, ptr, len);
		copy[len] = '\0';

		as_geojson* g = as_geojson_new_wlen(copy, len, true);

		if (g == NULL) {
			cf_free(copy);
			return NULL;
		}

		return (as_val*)g;
	}

	case MOD_WASM_VAL_BLOB: {
		const void* ptr = NULL;
		size_t len = 0;

		if (! mod_wasm_val_as_blob(val, &ptr, &len) || len > UINT32_MAX) {
			return NULL;
		}

		uint8_t* copy = cf_malloc(len > 0 ? len : 1);

		if (copy == NULL) {
			return NULL;
		}

		if (len > 0) {
			memcpy(copy, ptr, len);
		}

		as_bytes* b = as_bytes_new_wrap(copy, (uint32_t)len, true);

		if (b == NULL) {
			cf_free(copy);
			return NULL;
		}

		b->type = AS_BYTES_BLOB;
		return (as_val*)b;
	}

	case MOD_WASM_VAL_TYPED_BLOB: {
		uint8_t subtype = 0;
		const void* ptr = NULL;
		size_t len = 0;

		if (! mod_wasm_val_as_typed_blob(val, &subtype, &ptr, &len) ||
				len > UINT32_MAX || ! is_supported_blob_subtype(subtype)) {
			return NULL;
		}

		// Validate HLL structure before staging; blob_from_asval() bypasses
		// hll_from_wire() structural validation.
		if (subtype == AS_BYTES_HLL &&
				! as_hll_is_valid((const uint8_t*)ptr, (uint32_t)len)) {
			return NULL;
		}

		uint8_t* copy = cf_malloc(len > 0 ? len : 1);

		if (copy == NULL) {
			return NULL;
		}

		if (len > 0) {
			memcpy(copy, ptr, len);
		}

		as_bytes* b = as_bytes_new_wrap(copy, (uint32_t)len, true);

		if (b == NULL) {
			cf_free(copy);
			return NULL;
		}

		b->type = (as_bytes_type)subtype;
		return (as_val*)b;
	}

	case MOD_WASM_VAL_LIST: {
		size_t sz = mod_wasm_val_list_size(val);

		if (sz > UINT32_MAX) {
			return NULL;
		}

		as_arraylist* list = as_arraylist_new((uint32_t)sz, 0);

		if (list == NULL) {
			return NULL;
		}

		wasm_list_to_as_ctx cb_ctx = {
			.list = list,
			.depth = depth,
			.ok = true,
		};

		if (! mod_wasm_val_list_foreach(val, wasm_list_to_as_cb, &cb_ctx) ||
				! cb_ctx.ok) {
			as_arraylist_destroy(list);
			return NULL;
		}

		return (as_val*)list;
	}

	case MOD_WASM_VAL_MAP: {
		size_t sz = mod_wasm_val_map_size(val);

		if (sz > UINT32_MAX) {
			return NULL;
		}

		// Reconstructed maps default to key-ordered (as_orderedmap), matching
		// Aerospike UDF map creation semantics; original map policy flags are
		// not preserved across the wire codec.
		as_orderedmap* map = as_orderedmap_new((uint32_t)sz);

		if (map == NULL) {
			return NULL;
		}

		wasm_map_to_as_ctx cb_ctx = {
			.map = map,
			.depth = depth,
			.ok = true,
		};

		if (! mod_wasm_val_map_foreach(val, wasm_map_to_as_cb, &cb_ctx) ||
				! cb_ctx.ok) {
			as_orderedmap_destroy(map);
			return NULL;
		}

		return (as_val*)map;
	}

	default:
		return NULL;
	}
}

//==========================================================
// Local helpers - record & aerospike host callbacks.
//

static int32_t
op_rec_get_bin(void* ctx, const char* name, size_t name_len,
		mod_wasm_val_t** out_val)
{
	mod_wasm_call_ctx* c = (mod_wasm_call_ctx*)ctx;

	if (ctx_is_timed_out(c)) {
		return MOD_WASM_HOST_ERR_TIMEOUT;
	}

	if (c == NULL || c->rec == NULL) {
		return MOD_WASM_HOST_ERR_NOT_FOUND;
	}

	char bin_name[AS_BIN_NAME_MAX_SZ];

	if (! copy_bin_name(name, name_len, bin_name)) {
		return MOD_WASM_HOST_ERR_INVALID_ARGUMENT;
	}

	udf_record* urecord = (udf_record*)as_rec_source(c->rec);

	if (urecord != NULL && urecord->is_open && ! urecord->is_loaded) {
		if (udf_record_load(urecord) != 0) {
			return MOD_WASM_HOST_ERR_STORAGE;
		}
	}

	as_val* val = as_rec_get(c->rec, bin_name);

	if (val == NULL || as_val_type(val) == AS_NIL) {
		return MOD_WASM_HOST_ERR_NOT_FOUND;
	}

	// If udf_record_cache_set() hit too_many_bins, udf_record_get() returned
	// an uncached freshly allocated as_val that we must release.
	bool uncached = (urecord != NULL && urecord->too_many_bins &&
			! is_val_cached_in_urecord(urecord, val));

	bool limit_exceeded = false;
	mod_wasm_val_t* wv = as_val_to_wasm_root(val, &limit_exceeded);

	if (uncached) {
		as_val_destroy(val);
	}

	if (wv == NULL) {
		return limit_exceeded ? MOD_WASM_HOST_ERR_TOO_LARGE
							  : MOD_WASM_HOST_ERR_INTERNAL;
	}

	*out_val = wv;
	return MOD_WASM_HOST_OK;
}

static int32_t
op_rec_set_bin(void* ctx, const char* name, size_t name_len,
		const mod_wasm_val_t* val)
{
	mod_wasm_call_ctx* c = (mod_wasm_call_ctx*)ctx;

	if (ctx_is_timed_out(c)) {
		return MOD_WASM_HOST_ERR_TIMEOUT;
	}

	char bin_name[AS_BIN_NAME_MAX_SZ];

	if (! copy_bin_name(name, name_len, bin_name)) {
		return MOD_WASM_HOST_ERR_INVALID_ARGUMENT;
	}

	as_val* asv = wasm_to_as_val(val, 0);

	if (asv == NULL) {
		return MOD_WASM_HOST_ERR_INVALID_ARGUMENT;
	}

	udf_record* urecord = (udf_record*)as_rec_source(c->rec);

	if (urecord != NULL && urecord->too_many_bins) {
		as_val_destroy(asv);
		return MOD_WASM_HOST_ERR_TOO_LARGE;
	}

	if (as_rec_set(c->rec, bin_name, asv) != 0) {
		as_val_destroy(asv);
		return MOD_WASM_HOST_ERR_INVALID_ARGUMENT;
	}

	if (urecord != NULL && urecord->too_many_bins) {
		// udf_record_cache_set did not take ownership when hitting bin limit.
		as_val_destroy(asv);
		return MOD_WASM_HOST_ERR_TOO_LARGE;
	}

	return MOD_WASM_HOST_OK;
}

static int32_t
op_rec_remove_bin(void* ctx, const char* name, size_t name_len)
{
	mod_wasm_call_ctx* c = (mod_wasm_call_ctx*)ctx;

	if (ctx_is_timed_out(c)) {
		return MOD_WASM_HOST_ERR_TIMEOUT;
	}

	char bin_name[AS_BIN_NAME_MAX_SZ];

	if (! copy_bin_name(name, name_len, bin_name)) {
		return MOD_WASM_HOST_ERR_INVALID_ARGUMENT;
	}

	udf_record* urecord = (udf_record*)as_rec_source(c->rec);

	if (urecord != NULL && urecord->too_many_bins) {
		return MOD_WASM_HOST_ERR_TOO_LARGE;
	}

	// udf_record_hooks does not implement .remove; staging AS_NIL deletes the bin.
	if (as_rec_set(c->rec, bin_name, &as_nil) != 0) {
		return MOD_WASM_HOST_ERR_INVALID_ARGUMENT;
	}

	if (urecord != NULL && urecord->too_many_bins) {
		return MOD_WASM_HOST_ERR_TOO_LARGE;
	}

	return MOD_WASM_HOST_OK;
}

static int32_t
op_rec_num_bins(void* ctx, uint16_t* out_count)
{
	mod_wasm_call_ctx* c = (mod_wasm_call_ctx*)ctx;

	if (ctx_is_timed_out(c)) {
		return MOD_WASM_HOST_ERR_TIMEOUT;
	}

	if (c == NULL || c->rec == NULL) {
		return MOD_WASM_HOST_ERR_NOT_FOUND;
	}

	udf_record* urecord = (udf_record*)as_rec_source(c->rec);

	if (urecord != NULL && urecord->is_open && ! urecord->is_loaded) {
		if (udf_record_load(urecord) != 0) {
			return MOD_WASM_HOST_ERR_STORAGE;
		}
	}

	*out_count = as_rec_numbins(c->rec);
	return MOD_WASM_HOST_OK;
}

static void
wasm_bin_names_cb(char* bin_names, uint32_t nbins, uint16_t max_name_size,
		void* udata)
{
	wasm_bin_names_cb_ctx* cb_ctx = (wasm_bin_names_cb_ctx*)udata;

	for (uint32_t i = 0; i < nbins; i++) {
		const char* s = &bin_names[i * max_name_size];
		size_t len = strnlen(s, max_name_size);
		mod_wasm_val_t* elem = mod_wasm_val_new_string(s, len);

		if (elem == NULL || ! mod_wasm_val_list_push(cb_ctx->out_list, elem)) {
			cb_ctx->ok = false;
			return;
		}
	}
}

static int32_t
op_rec_bin_names(void* ctx, mod_wasm_val_t* out_names_list)
{
	mod_wasm_call_ctx* c = (mod_wasm_call_ctx*)ctx;

	if (ctx_is_timed_out(c)) {
		return MOD_WASM_HOST_ERR_TIMEOUT;
	}

	if (c == NULL || c->rec == NULL) {
		return MOD_WASM_HOST_ERR_NOT_FOUND;
	}

	const udf_record* urecord = (const udf_record*)as_rec_source(c->rec);

	if (urecord != NULL && ! urecord->is_open) {
		return MOD_WASM_HOST_ERR_NOT_FOUND;
	}

	wasm_bin_names_cb_ctx cb_ctx = { .out_list = out_names_list, .ok = true };

	if (as_rec_bin_names(c->rec, wasm_bin_names_cb, &cb_ctx) != 0) {
		return MOD_WASM_HOST_ERR_STORAGE;
	}

	return cb_ctx.ok ? MOD_WASM_HOST_OK : MOD_WASM_HOST_ERR_INTERNAL;
}

static int32_t
op_rec_key(void* ctx, mod_wasm_val_t** out_val)
{
	mod_wasm_call_ctx* c = (mod_wasm_call_ctx*)ctx;

	if (ctx_is_timed_out(c)) {
		return MOD_WASM_HOST_ERR_TIMEOUT;
	}

	if (c == NULL || c->rec == NULL) {
		return MOD_WASM_HOST_ERR_NOT_FOUND;
	}

	udf_record* urecord = (udf_record*)as_rec_source(c->rec);

	if (urecord != NULL && urecord->is_open && ! urecord->is_loaded) {
		if (udf_record_load(urecord) != 0) {
			return MOD_WASM_HOST_ERR_STORAGE;
		}
	}

	as_val* key = as_rec_key(c->rec);

	if (key == NULL) {
		return MOD_WASM_HOST_ERR_NOT_FOUND;
	}

	bool limit_exceeded = false;
	mod_wasm_val_t* wv = as_val_to_wasm_root(key, &limit_exceeded);
	as_val_destroy(key);

	if (wv == NULL) {
		return limit_exceeded ? MOD_WASM_HOST_ERR_TOO_LARGE
							  : MOD_WASM_HOST_ERR_INTERNAL;
	}

	*out_val = wv;
	return MOD_WASM_HOST_OK;
}

static int32_t
op_rec_digest(void* ctx, uint8_t* out_digest, size_t digest_cap)
{
	mod_wasm_call_ctx* c = (mod_wasm_call_ctx*)ctx;

	if (ctx_is_timed_out(c)) {
		return MOD_WASM_HOST_ERR_TIMEOUT;
	}

	if (c == NULL || c->rec == NULL) {
		return MOD_WASM_HOST_ERR_NOT_FOUND;
	}

	if (digest_cap < CF_DIGEST_KEY_SZ) {
		return MOD_WASM_HOST_ERR_TOO_LARGE;
	}

	as_bytes* b = as_rec_digest(c->rec);

	if (b == NULL) {
		return MOD_WASM_HOST_ERR_INTERNAL;
	}

	if (as_bytes_size(b) != CF_DIGEST_KEY_SZ) {
		as_bytes_destroy(b);
		return MOD_WASM_HOST_ERR_INTERNAL;
	}

	memcpy(out_digest, as_bytes_get(b), CF_DIGEST_KEY_SZ);
	as_bytes_destroy(b);
	return MOD_WASM_HOST_OK;
}

static int32_t
op_rec_setname(void* ctx, char* out_buf, size_t buf_cap, size_t* out_len)
{
	mod_wasm_call_ctx* c = (mod_wasm_call_ctx*)ctx;

	if (ctx_is_timed_out(c)) {
		return MOD_WASM_HOST_ERR_TIMEOUT;
	}

	if (c == NULL || c->rec == NULL) {
		return MOD_WASM_HOST_ERR_NOT_FOUND;
	}

	const char* setname = as_rec_setname(c->rec);

	if (setname == NULL) {
		return MOD_WASM_HOST_ERR_NOT_FOUND;
	}

	size_t len = strlen(setname);

	if (len > buf_cap) {
		return MOD_WASM_HOST_ERR_TOO_LARGE;
	}

	if (len > 0) {
		memcpy(out_buf, setname, len);
	}

	*out_len = len;
	return MOD_WASM_HOST_OK;
}

static int32_t
op_rec_gen(void* ctx, uint16_t* out_gen)
{
	mod_wasm_call_ctx* c = (mod_wasm_call_ctx*)ctx;

	if (ctx_is_timed_out(c)) {
		return MOD_WASM_HOST_ERR_TIMEOUT;
	}

	if (c == NULL || c->rec == NULL) {
		return MOD_WASM_HOST_ERR_NOT_FOUND;
	}

	*out_gen = as_rec_gen(c->rec);
	return MOD_WASM_HOST_OK;
}

static int32_t
op_rec_ttl(void* ctx, uint32_t* out_ttl)
{
	mod_wasm_call_ctx* c = (mod_wasm_call_ctx*)ctx;

	if (ctx_is_timed_out(c)) {
		return MOD_WASM_HOST_ERR_TIMEOUT;
	}

	if (c == NULL || c->rec == NULL) {
		return MOD_WASM_HOST_ERR_NOT_FOUND;
	}

	*out_ttl = as_rec_ttl(c->rec);
	return MOD_WASM_HOST_OK;
}

static int32_t
op_rec_set_ttl(void* ctx, uint32_t ttl)
{
	mod_wasm_call_ctx* c = (mod_wasm_call_ctx*)ctx;

	if (ctx_is_timed_out(c)) {
		return MOD_WASM_HOST_ERR_TIMEOUT;
	}

	const udf_record* urecord = (const udf_record*)as_rec_source(c->rec);

	// Background UDF transactions (FROM_IUDF) share iudf_orig->msgp across
	// concurrent records, so mutating tr->msgp->msg.record_ttl is unsafe.
	if (urecord != NULL && urecord->tr != NULL &&
			urecord->tr->origin == FROM_IUDF) {
		return MOD_WASM_HOST_ERR_UNSUPPORTED;
	}

	return (as_rec_set_ttl(c->rec, ttl) == 0) ? MOD_WASM_HOST_OK
											  : MOD_WASM_HOST_ERR_INTERNAL;
}

static int32_t
op_rec_drop_key(void* ctx)
{
	mod_wasm_call_ctx* c = (mod_wasm_call_ctx*)ctx;

	if (ctx_is_timed_out(c)) {
		return MOD_WASM_HOST_ERR_TIMEOUT;
	}

	const udf_record* urecord = (const udf_record*)as_rec_source(c->rec);

	if (urecord != NULL && ! urecord->is_open) {
		return MOD_WASM_HOST_ERR_NOT_FOUND;
	}

	return (as_rec_drop_key(c->rec) == 0) ? MOD_WASM_HOST_OK
										  : MOD_WASM_HOST_ERR_STORAGE;
}

static int32_t
op_rec_last_update_time(void* ctx, uint64_t* out_epoch_ms)
{
	mod_wasm_call_ctx* c = (mod_wasm_call_ctx*)ctx;

	if (ctx_is_timed_out(c)) {
		return MOD_WASM_HOST_ERR_TIMEOUT;
	}

	if (c == NULL || c->rec == NULL) {
		return MOD_WASM_HOST_ERR_NOT_FOUND;
	}

	uint64_t lut = as_rec_last_update_time(c->rec);
	*out_epoch_ms = (lut != 0) ? (lut + CITRUSLEAF_EPOCH_MS) : 0;
	return MOD_WASM_HOST_OK;
}

static int32_t
op_rec_size(void* ctx, uint32_t* out_size)
{
	mod_wasm_call_ctx* c = (mod_wasm_call_ctx*)ctx;

	if (ctx_is_timed_out(c)) {
		return MOD_WASM_HOST_ERR_TIMEOUT;
	}

	if (c == NULL || c->rec == NULL) {
		return MOD_WASM_HOST_ERR_NOT_FOUND;
	}

	*out_size = as_rec_size(c->rec);
	return MOD_WASM_HOST_OK;
}

static int32_t
op_aerospike_create(void* ctx)
{
	mod_wasm_call_ctx* c = (mod_wasm_call_ctx*)ctx;

	if (ctx_is_timed_out(c)) {
		return MOD_WASM_HOST_ERR_TIMEOUT;
	}

	if (c->udf_ctx == NULL || c->udf_ctx->as == NULL) {
		return MOD_WASM_HOST_ERR_UNSUPPORTED;
	}

	return (as_aerospike_rec_create(c->udf_ctx->as, c->rec) == 0)
			? MOD_WASM_HOST_OK
			: MOD_WASM_HOST_ERR_STORAGE;
}

static int32_t
op_aerospike_update(void* ctx)
{
	mod_wasm_call_ctx* c = (mod_wasm_call_ctx*)ctx;

	if (ctx_is_timed_out(c)) {
		return MOD_WASM_HOST_ERR_TIMEOUT;
	}

	if (c->udf_ctx == NULL || c->udf_ctx->as == NULL) {
		return MOD_WASM_HOST_ERR_UNSUPPORTED;
	}

	return (as_aerospike_rec_update(c->udf_ctx->as, c->rec) == 0)
			? MOD_WASM_HOST_OK
			: MOD_WASM_HOST_ERR_STORAGE;
}

static int32_t
op_aerospike_exists(void* ctx, bool* out_exists)
{
	mod_wasm_call_ctx* c = (mod_wasm_call_ctx*)ctx;

	if (ctx_is_timed_out(c)) {
		return MOD_WASM_HOST_ERR_TIMEOUT;
	}

	if (c->udf_ctx == NULL || c->udf_ctx->as == NULL) {
		return MOD_WASM_HOST_ERR_UNSUPPORTED;
	}

	*out_exists = (as_aerospike_rec_exists(c->udf_ctx->as, c->rec) == 1);
	return MOD_WASM_HOST_OK;
}

static int32_t
op_aerospike_remove(void* ctx)
{
	mod_wasm_call_ctx* c = (mod_wasm_call_ctx*)ctx;

	if (ctx_is_timed_out(c)) {
		return MOD_WASM_HOST_ERR_TIMEOUT;
	}

	if (c->udf_ctx == NULL || c->udf_ctx->as == NULL) {
		return MOD_WASM_HOST_ERR_UNSUPPORTED;
	}

	return (as_aerospike_rec_remove(c->udf_ctx->as, c->rec) == 0)
			? MOD_WASM_HOST_OK
			: MOD_WASM_HOST_ERR_STORAGE;
}

static void
op_log(void* ctx, int32_t level, const char* msg, size_t msg_len)
{
	(void)ctx;

	if (msg == NULL) {
		return;
	}

	cf_log_level cf_level = map_wasm_log_level(level);

	if (! cf_log_check_level(AS_WASM, cf_level)) {
		return;
	}

	size_t clamped = msg_len < MOD_WASM_LOG_MSG_MAX ? msg_len
													: MOD_WASM_LOG_MSG_MAX;
	cf_log_write(AS_WASM, cf_level, __FILENAME__, __LINE__, "%.*s",
			(int)clamped, msg);
}

static int64_t
op_now_ms(void* ctx)
{
	mod_wasm_call_ctx* c = (mod_wasm_call_ctx*)ctx;

	if (c != NULL && c->udf_ctx != NULL && c->udf_ctx->as != NULL &&
			c->udf_ctx->as->hooks != NULL &&
			c->udf_ctx->as->hooks->get_current_time != NULL) {
		return (int64_t)as_aerospike_get_current_time(c->udf_ctx->as);
	}

	return (int64_t)cf_clock_getabsolute();
}

static bool
op_is_timed_out(void* ctx)
{
	return ctx_is_timed_out((const mod_wasm_call_ctx*)ctx);
}

static int32_t
op_stream_read(void* ctx, int32_t* out_kind, mod_wasm_val_t** out_val)
{
	mod_wasm_call_ctx* c = (mod_wasm_call_ctx*)ctx;
	*out_val = NULL;

	if (ctx_is_timed_out(c)) {
		return MOD_WASM_HOST_ERR_TIMEOUT;
	}

	if (c == NULL || ! as_stream_readable(c->istream)) {
		return MOD_WASM_HOST_ERR_UNSUPPORTED;
	}

	c->rec = NULL;
	as_val* val = as_stream_read(c->istream);

	if (val == NULL) {
		*out_kind = MOD_WASM_STREAM_ITEM_END;
		return MOD_WASM_HOST_OK;
	}

	if (as_val_type(val) == AS_REC) {
		c->rec = (as_rec*)val;
		*out_kind = MOD_WASM_STREAM_ITEM_RECORD;
		return MOD_WASM_HOST_OK;
	}

	bool limit_exceeded = false;
	mod_wasm_val_t* wv = as_val_to_wasm_root(val, &limit_exceeded);

	if (wv == NULL) {
		return limit_exceeded ? MOD_WASM_HOST_ERR_TOO_LARGE
							  : MOD_WASM_HOST_ERR_INTERNAL;
	}

	*out_kind = MOD_WASM_STREAM_ITEM_VALUE;
	*out_val = wv;
	return MOD_WASM_HOST_OK;
}

static int32_t
op_stream_write(void* ctx, const mod_wasm_val_t* val)
{
	mod_wasm_call_ctx* c = (mod_wasm_call_ctx*)ctx;

	if (ctx_is_timed_out(c)) {
		return MOD_WASM_HOST_ERR_TIMEOUT;
	}

	if (c == NULL || ! as_stream_writable(c->ostream)) {
		return MOD_WASM_HOST_ERR_UNSUPPORTED;
	}

	as_val* asv = wasm_to_as_val(val, 0);

	if (asv == NULL) {
		return MOD_WASM_HOST_ERR_INVALID_ARGUMENT;
	}

	// ostream_write takes ownership of `asv` and destroys it.
	as_stream_status st = as_stream_write(c->ostream, asv);

	if (st != AS_STREAM_OK) {
		return ctx_is_timed_out(c) ? MOD_WASM_HOST_ERR_TIMEOUT
								   : MOD_WASM_HOST_ERR_TOO_LARGE;
	}

	return MOD_WASM_HOST_OK;
}

static const mod_wasm_record_ops_t g_record_ops = {
	.rec_get_bin = op_rec_get_bin,
	.rec_set_bin = op_rec_set_bin,
	.rec_remove_bin = op_rec_remove_bin,
	.rec_num_bins = op_rec_num_bins,
	.rec_bin_names = op_rec_bin_names,
	.rec_key = op_rec_key,
	.rec_digest = op_rec_digest,
	.rec_setname = op_rec_setname,
	.rec_gen = op_rec_gen,
	.rec_ttl = op_rec_ttl,
	.rec_set_ttl = op_rec_set_ttl,
	.rec_drop_key = op_rec_drop_key,
	.rec_last_update_time = op_rec_last_update_time,
	.rec_size = op_rec_size,
	.aerospike_create = op_aerospike_create,
	.aerospike_update = op_aerospike_update,
	.aerospike_exists = op_aerospike_exists,
	.aerospike_remove = op_aerospike_remove,
	.log = op_log,
	.now_ms = op_now_ms,
	.is_timed_out = op_is_timed_out,
};

// Read-only record ops for server-side aggregation stream cursors (as_aggr_record_hooks).
static const mod_wasm_record_ops_t g_stream_record_ops = {
	.rec_get_bin = op_rec_get_bin,
	.rec_set_bin = NULL,
	.rec_remove_bin = NULL,
	.rec_num_bins = op_rec_num_bins,
	.rec_bin_names = op_rec_bin_names,
	.rec_key = op_rec_key,
	.rec_digest = op_rec_digest,
	.rec_setname = op_rec_setname,
	.rec_gen = op_rec_gen,
	.rec_ttl = op_rec_ttl,
	.rec_set_ttl = NULL,
	.rec_drop_key = NULL,
	.rec_last_update_time = op_rec_last_update_time,
	.rec_size = op_rec_size,
	.aerospike_create = NULL,
	.aerospike_update = NULL,
	.aerospike_exists = NULL,
	.aerospike_remove = NULL,
	.log = op_log,
	.now_ms = op_now_ms,
	.is_timed_out = op_is_timed_out,
};

static const mod_wasm_stream_ops_t g_stream_ops = {
	.stream_read = op_stream_read,
	.stream_write = op_stream_write,
	.log = op_log,
	.now_ms = op_now_ms,
	.is_timed_out = op_is_timed_out,
};

//==========================================================
// Local helpers - as_module hooks.
//

static int
hook_destroy(as_module* m)
{
	mod_wasm_state* state = (mod_wasm_state*)as_module_source(m);

	if (state != NULL && state->runtime != NULL) {
		mod_wasm_runtime_destroy(state->runtime);
		state->runtime = NULL;
	}

	return 0;
}

static int
configure_runtime(mod_wasm_state* state, const mod_wasm_config* cfg)
{
	if (g_orderedmap_hooks == NULL) {
		as_orderedmap sample;
		as_orderedmap_init(&sample, 0);
		g_orderedmap_hooks = sample._.hooks;
		as_orderedmap_destroy(&sample);
	}

	if (state->runtime != NULL) {
		mod_wasm_runtime_destroy(state->runtime);
		state->runtime = NULL;
	}

	mod_wasm_config_t rt_cfg;
	mod_wasm_config_default(&rt_cfg);

	if (cfg != NULL) {
		rt_cfg.max_module_bytes = (size_t)cfg->max_module_bytes;
		rt_cfg.slot_memory_limit_bytes = (size_t)cfg->slot_memory_limit;
		rt_cfg.memory_budget_bytes = (size_t)cfg->memory_budget;
		rt_cfg.max_modules = (size_t)cfg->max_modules;
		rt_cfg.tick_ns = (uint64_t)cfg->tick_ms * 1000000ULL;
	}

	snprintf(state->user_path, sizeof(state->user_path), "%s",
			g_config.mod_lua.user_path);

	char err_buf[MOD_WASM_ERR_BUF_SZ];
	state->runtime = mod_wasm_runtime_create(&rt_cfg, err_buf, sizeof(err_buf));

	if (state->runtime == NULL) {
		cf_crash(AS_WASM, "failed to initialize mod_wasm runtime: %s",
				err_buf[0] != '\0' ? err_buf : "unknown error");
	}

	cf_info(AS_WASM,
			"initialized mod_wasm runtime (max-module-bytes=%zu slot-memory-limit=%zu memory-budget=%zu max-modules=%zu tick=%ums)",
			rt_cfg.max_module_bytes, rt_cfg.slot_memory_limit_bytes,
			rt_cfg.memory_budget_bytes, rt_cfg.max_modules,
			cfg != NULL ? cfg->tick_ms : MOD_WASM_TICK_MS_DEFAULT);

	return 0;
}

static int
hook_update(as_module* m, as_module_event* e)
{
	mod_wasm_state* state = (mod_wasm_state*)as_module_source(m);

	if (state == NULL || e == NULL) {
		return 1;
	}

	switch (e->type) {
	case AS_MODULE_EVENT_CONFIGURE:
		return configure_runtime(state,
				(const mod_wasm_config*)e->data.config);

	case AS_MODULE_EVENT_FILE_SCAN:
		return 0;

	case AS_MODULE_EVENT_FILE_ADD: {
		if (state->runtime == NULL) {
			cf_warning(AS_WASM, "file add ignored: runtime not initialized");
			return 1;
		}

		char stem[MOD_WASM_STEM_MAX_SZ];

		if (! extract_wasm_stem(e->data.filename, stem, sizeof(stem))) {
			cf_warning(AS_WASM, "ignoring non-wasm file add: %s",
					e->data.filename != NULL ? e->data.filename : "<null>");
			return 1;
		}

		char file_path[MOD_WASM_FILE_PATH_MAX_SZ];
		int n = snprintf(file_path, sizeof(file_path), "%s/%s",
				state->user_path, e->data.filename);

		if (n < 0 || (size_t)n >= sizeof(file_path)) {
			mod_wasm_record_file_failed(state->runtime, stem,
					"wasm file path too long");
			cf_warning(AS_WASM, "wasm file path too long for %s",
					e->data.filename);
			return 1;
		}

		char err_buf[MOD_WASM_ERR_BUF_SZ];

		if (mod_wasm_register_file(state->runtime, stem, file_path, err_buf,
					sizeof(err_buf)) != 0) {
			cf_warning(AS_WASM, "failed to compile/register wasm module '%s': %s",
					stem, err_buf);
			return 1;
		}

		cf_info(AS_WASM, "registered wasm module '%s' from %s", stem,
				file_path);
		return 0;
	}

	case AS_MODULE_EVENT_FILE_REMOVE: {
		if (state->runtime == NULL) {
			return 0;
		}

		char stem[MOD_WASM_STEM_MAX_SZ];

		if (! extract_wasm_stem(e->data.filename, stem, sizeof(stem))) {
			return 0;
		}

		if (mod_wasm_unpublish(state->runtime, stem)) {
			cf_info(AS_WASM, "unpublished wasm module '%s'", stem);
		}

		return 0;
	}

	case AS_MODULE_EVENT_CLEAR_CACHE: {
		if (state->runtime == NULL) {
			return 0;
		}

		uint64_t gen = mod_wasm_clear_cache(state->runtime);
		cf_info(AS_WASM, "cleared wasm module cache (generation %lu)", gen);
		return 0;
	}

	default:
		return 1;
	}
}

static int
hook_validate(as_module* m, as_aerospike* as, const char* filename,
		const char* content, uint32_t size, as_module_error* err)
{
	(void)as;

	if (err != NULL) {
		memset(err, 0, sizeof(*err));

		if (filename != NULL) {
			snprintf(err->file, sizeof(err->file), "%s", filename);
		}
	}

	mod_wasm_state* state = (mod_wasm_state*)as_module_source(m);

	if (state == NULL || state->runtime == NULL) {
		if (err != NULL) {
			err->code = 1;
			snprintf(err->message, sizeof(err->message),
					"mod_wasm runtime not initialized");
		}
		return 1;
	}

	char err_buf[MOD_WASM_ERR_BUF_SZ];

	if (mod_wasm_validate_bytes(state->runtime, (const uint8_t*)content,
				(size_t)size, err_buf, sizeof(err_buf)) != 0) {
		if (err != NULL) {
			err->code = 1;
			snprintf(err->message, sizeof(err->message), "%s",
					err_buf[0] != '\0' ? err_buf : "wasm validation failed");
		}
		return 1;
	}

	return 0;
}

static int
hook_apply_record(as_module* m, as_udf_context* ctx, const char* filename,
		const char* function, as_rec* rec, as_list* args, as_result* res)
{
	(void)m;
	return mod_wasm_apply_record_ex(ctx, filename, function, rec, args, res,
			NULL);
}

static int
hook_apply_stream(as_module* m, as_udf_context* ctx, const char* filename,
		const char* function, as_stream* istream, as_list* args,
		as_stream* ostream, as_result* res)
{
	(void)m;
	return mod_wasm_apply_stream_ex(ctx, filename, function, istream, args,
			ostream, NULL, NULL, NULL, res, NULL);
}

static void
set_wasm_failure(as_result* res, const char* msg)
{
	if (res == NULL) {
		return;
	}

	const char* text = (msg != NULL && msg[0] != '\0') ? msg
													   : "WASM execution error";
	as_string* s = as_string_new_strdup(text);

	if (s != NULL) {
		as_result_setfailure(res, (as_val*)s);
	}
	else {
		as_result_setfailure(res, NULL);
	}
}

static void
wasm_modules_status_cb(const mod_wasm_module_status_t* status, void* udata)
{
	cf_dyn_buf* out = (cf_dyn_buf*)udata;

	if (status == NULL || out == NULL) {
		return;
	}

	cf_dyn_buf_append_string(out, "name=");
	append_sanitized_info_field(out, status->name != NULL ? status->name : "",
			MOD_WASM_STEM_MAX_SZ);
	cf_dyn_buf_append_string(out, ",state=");
	cf_dyn_buf_append_string(out, status->is_ok ? "ok" : "failed");
	cf_dyn_buf_append_string(out, ",gen=");
	cf_dyn_buf_append_uint64(out, status->generation);
	cf_dyn_buf_append_string(out, ",sha256=");
	append_sanitized_info_field(out,
			status->serving_sha256 != NULL ? status->serving_sha256 : "", 64);

	if (status->error != NULL && status->error[0] != '\0') {
		cf_dyn_buf_append_string(out, ",error=");
		append_sanitized_info_field(out, status->error, MOD_WASM_INFO_ERR_MAX);
	}

	cf_dyn_buf_append_string(out, ";");
}

//==========================================================
// Public API.
//

bool
mod_wasm_has(const char* stem)
{
	if (g_wasm_state.runtime == NULL || stem == NULL || stem[0] == '\0') {
		return false;
	}

	return mod_wasm_has_module(g_wasm_state.runtime, stem);
}

void
mod_wasm_file_failed(const char* filename, const char* err_msg)
{
	if (g_wasm_state.runtime == NULL) {
		return;
	}

	char stem[MOD_WASM_STEM_MAX_SZ];

	if (! extract_wasm_stem(filename, stem, sizeof(stem))) {
		return;
	}

	if (mod_wasm_record_file_failed(g_wasm_state.runtime, stem, err_msg) != 0) {
		cf_warning(AS_WASM, "failed to record stale file failure for '%s'",
				stem);
	}
}

int
mod_wasm_apply_record_ex(as_udf_context* ctx, const char* filename,
		const char* function, as_rec* rec, as_list* args, as_result* res,
		uint8_t* out_err_code)
{
	if (out_err_code != NULL) {
		*out_err_code = AS_OK;
	}

	if (g_wasm_state.runtime == NULL) {
		set_wasm_failure(res, "mod_wasm runtime not initialized");
		if (out_err_code != NULL) {
			*out_err_code = AS_ERR_UDF_EXECUTION;
		}
		return 0;
	}

	mod_wasm_val_t* wargs = NULL;

	if (args != NULL) {
		wargs = as_val_to_wasm_root((const as_val*)args, NULL);

		if (wargs == NULL) {
			set_wasm_failure(res,
					"failed to convert UDF argument list for WASM");
			if (out_err_code != NULL) {
				*out_err_code = AS_ERR_UDF_EXECUTION;
			}
			return 0;
		}
	}

	mod_wasm_call_ctx call_ctx = { .udf_ctx = ctx, .rec = rec };
	int64_t timeout_ns = compute_call_timeout_ns(ctx, rec);
	mod_wasm_val_t* wresult = NULL;
	char err_buf[MOD_WASM_ERR_BUF_SZ];

	int32_t rc = mod_wasm_apply_record(g_wasm_state.runtime, filename, function,
			wargs, &g_record_ops, &call_ctx, timeout_ns, &wresult, err_buf,
			sizeof(err_buf));

	mod_wasm_val_destroy(wargs);

	// Post-call host deadline check rejects success completed during epoch overshoot.
	if (rc == MOD_WASM_CALL_OK && ctx_is_timed_out(&call_ctx)) {
		mod_wasm_val_destroy(wresult);
		wresult = NULL;
		rc = MOD_WASM_CALL_TIMEOUT;
		snprintf(err_buf, sizeof(err_buf), "UDF transaction timed out");
	}

	if (rc != MOD_WASM_CALL_OK) {
		set_wasm_failure(res, err_buf);
		if (out_err_code != NULL) {
			*out_err_code = (rc == MOD_WASM_CALL_TIMEOUT)
					? AS_ERR_TIMEOUT
					: AS_ERR_UDF_EXECUTION;
		}
		return 0;
	}

	as_val* as_res = NULL;

	if (wresult != NULL) {
		as_res = wasm_to_as_val(wresult, 0);
		mod_wasm_val_destroy(wresult);

		if (as_res == NULL) {
			set_wasm_failure(res,
					"failed to convert WASM result to Aerospike value");
			if (out_err_code != NULL) {
				*out_err_code = AS_ERR_UDF_EXECUTION;
			}
			return 0;
		}
	}

	// Final deadline recheck after result conversion so writes never commit
	// if conversion itself pushed the transaction past its deadline.
	if (ctx_is_timed_out(&call_ctx)) {
		if (as_res != NULL) {
			as_val_destroy(as_res);
		}
		set_wasm_failure(res, "UDF transaction timed out");
		if (out_err_code != NULL) {
			*out_err_code = AS_ERR_TIMEOUT;
		}
		return 0;
	}

	if (res != NULL) {
		as_result_setsuccess(res, as_res);
	}
	else if (as_res != NULL) {
		as_val_destroy(as_res);
	}

	return 0;
}

static int64_t
compute_stream_timeout_ns(const as_udf_context* ctx,
		uint64_t (*deadline_ns)(void*), void* aggr_udata)
{
	if (deadline_ns != NULL) {
		uint64_t deadline = deadline_ns(aggr_udata);

		if (deadline != 0) {
			uint64_t now = cf_getns();

			if (now >= deadline) {
				return -1;
			}

			uint64_t rem = deadline - now;
			return (rem > (uint64_t)INT64_MAX) ? INT64_MAX : (int64_t)rem;
		}
	}

	if (ctx != NULL && ctx->timer != NULL) {
		if (as_timer_timedout(ctx->timer)) {
			return -1;
		}

		uint64_t ms = as_timer_timeslice(ctx->timer);

		if (ms > (uint64_t)(INT64_MAX / 1000000ULL)) {
			return INT64_MAX;
		}

		return (int64_t)(ms * 1000000ULL);
	}

	return 0;
}

int
mod_wasm_apply_stream_ex(as_udf_context* ctx, const char* filename,
		const char* function, as_stream* istream, as_list* args,
		as_stream* ostream, bool (*is_abandoned)(void*),
		uint64_t (*deadline_ns)(void*), void* aggr_udata, as_result* res,
		uint8_t* out_err_code)
{
	if (out_err_code != NULL) {
		*out_err_code = AS_OK;
	}

	if (g_wasm_state.runtime == NULL) {
		set_wasm_failure(res, "mod_wasm runtime not initialized");
		if (out_err_code != NULL) {
			*out_err_code = AS_ERR_UDF_EXECUTION;
		}
		return 1;
	}

	if (is_abandoned != NULL && is_abandoned(aggr_udata)) {
		set_wasm_failure(res, "aggregation query abandoned");
		if (out_err_code != NULL) {
			*out_err_code = AS_ERR_TIMEOUT;
		}
		return 1;
	}

	mod_wasm_val_t* wargs = NULL;

	if (args != NULL) {
		wargs = as_val_to_wasm_root((const as_val*)args, NULL);

		if (wargs == NULL) {
			set_wasm_failure(res,
					"failed to convert stream UDF argument list for WASM");
			if (out_err_code != NULL) {
				*out_err_code = AS_ERR_UDF_EXECUTION;
			}
			return 1;
		}
	}

	mod_wasm_call_ctx call_ctx = {
		.udf_ctx = ctx,
		.rec = NULL,
		.istream = istream,
		.ostream = ostream,
		.is_abandoned = is_abandoned,
		.deadline_ns = deadline_ns,
		.aggr_udata = aggr_udata,
		.is_stream = true,
	};

	int64_t timeout_ns = compute_stream_timeout_ns(ctx, deadline_ns, aggr_udata);
	char err_buf[MOD_WASM_ERR_BUF_SZ];

	int32_t rc = mod_wasm_apply_stream(g_wasm_state.runtime, filename, function,
			wargs, MOD_WASM_STREAM_SCOPE_SERVER, &g_stream_ops,
			&g_stream_record_ops, &call_ctx, timeout_ns, err_buf,
			sizeof(err_buf));

	mod_wasm_val_destroy(wargs);

	// Post-call host deadline/abandonment check rejects success completed during epoch overshoot.
	if (rc == MOD_WASM_CALL_OK && ctx_is_timed_out(&call_ctx)) {
		rc = MOD_WASM_CALL_TIMEOUT;
		snprintf(err_buf, sizeof(err_buf), "stream UDF timed out");
	}

	if (rc != MOD_WASM_CALL_OK) {
		set_wasm_failure(res, err_buf);
		if (out_err_code != NULL) {
			*out_err_code = (rc == MOD_WASM_CALL_TIMEOUT)
					? AS_ERR_TIMEOUT
					: AS_ERR_UDF_EXECUTION;
		}
		return 1;
	}

	if (as_stream_writable(ostream)) {
		(void)as_stream_write(ostream, AS_STREAM_END);
	}

	return 0;
}

void
mod_wasm_info_modules(as_info_cmd_args* args)
{
	cf_dyn_buf* out = args->db;

	if (g_wasm_state.runtime == NULL) {
		return;
	}

	mod_wasm_list_modules(g_wasm_state.runtime, wasm_modules_status_cb, out);
}
