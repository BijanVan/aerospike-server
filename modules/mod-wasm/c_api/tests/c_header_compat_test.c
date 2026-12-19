#include "mod_wasm_runtime.h"

#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#define CHECK_TRUE(cond)                                                 \
    do {                                                                 \
        if (!(cond)) {                                                   \
            (void)fprintf(stderr, "CHECK failed at line %d: %s\n",       \
                          __LINE__, #cond);                              \
            return 1;                                                    \
        }                                                                \
    } while (0)

enum {
    TEST_BIN_LEN = 3,
    TEST_DELTA = 7,
    TEST_ERR_BUF_SZ = 256,
};

typedef struct test_rec_ctx_s {
    bool exists;
    int64_t counter;
    uint32_t create_calls;
    uint32_t update_calls;
} test_rec_ctx_t;

static int32_t
cb_rec_get_bin(void* ctx, const char* name, size_t name_len, mod_wasm_val_t** out_val)
{
    const test_rec_ctx_t* r = (const test_rec_ctx_t*)ctx;
    if (!r->exists || name_len != TEST_BIN_LEN || memcmp(name, "cnt", TEST_BIN_LEN) != 0) {
        return MOD_WASM_HOST_ERR_NOT_FOUND;
    }
    *out_val = mod_wasm_val_new_int64(r->counter);
    return *out_val != NULL ? MOD_WASM_HOST_OK : MOD_WASM_HOST_ERR_INTERNAL;
}

static int32_t
cb_rec_set_bin(void* ctx, const char* name, size_t name_len, const mod_wasm_val_t* val)
{
    test_rec_ctx_t* r = (test_rec_ctx_t*)ctx;
    if (name_len != TEST_BIN_LEN || memcmp(name, "cnt", TEST_BIN_LEN) != 0) {
        return MOD_WASM_HOST_ERR_INVALID_ARGUMENT;
    }
    int64_t num = 0;
    if (!mod_wasm_val_as_int64(val, &num)) {
        return MOD_WASM_HOST_ERR_INVALID_ARGUMENT;
    }
    r->counter = num;
    return MOD_WASM_HOST_OK;
}

static int32_t
cb_aerospike_exists(void* ctx, bool* out_exists)
{
    const test_rec_ctx_t* r = (const test_rec_ctx_t*)ctx;
    *out_exists = r->exists;
    return MOD_WASM_HOST_OK;
}

static int32_t
cb_aerospike_create(void* ctx)
{
    test_rec_ctx_t* r = (test_rec_ctx_t*)ctx;
    r->exists = true;
    r->create_calls++;
    return MOD_WASM_HOST_OK;
}

static int32_t
cb_aerospike_update(void* ctx)
{
    test_rec_ctx_t* r = (test_rec_ctx_t*)ctx;
    r->update_calls++;
    return MOD_WASM_HOST_OK;
}

int
main(void)
{
    mod_wasm_config_t cfg;
    mod_wasm_config_default(&cfg);

    char err[TEST_ERR_BUF_SZ];
    mod_wasm_runtime_t* rt = mod_wasm_runtime_create(&cfg, err, sizeof(err));
    CHECK_TRUE(rt != NULL);

    int32_t reg_rc = mod_wasm_register_file(rt, "c_rec", RECORD_UDF_GUEST_WASM_PATH, err, sizeof(err));
    CHECK_TRUE(reg_rc == 0);
    CHECK_TRUE(mod_wasm_has_module(rt, "c_rec"));

    mod_wasm_val_t* args = mod_wasm_val_new_list(2);
    CHECK_TRUE(args != NULL);
    CHECK_TRUE(mod_wasm_val_list_push(args, mod_wasm_val_new_string("cnt", TEST_BIN_LEN)));
    CHECK_TRUE(mod_wasm_val_list_push(args, mod_wasm_val_new_int64(TEST_DELTA)));

    mod_wasm_record_ops_t ops = { 0 };
    ops.rec_get_bin = cb_rec_get_bin;
    ops.rec_set_bin = cb_rec_set_bin;
    ops.aerospike_exists = cb_aerospike_exists;
    ops.aerospike_create = cb_aerospike_create;
    ops.aerospike_update = cb_aerospike_update;

    test_rec_ctx_t rec_ctx = { .exists = false, .counter = 0, .create_calls = 0, .update_calls = 0 };
    mod_wasm_val_t* result = NULL;
    int32_t rc = mod_wasm_apply_record(rt, "c_rec", "increment_bin", args, &ops, &rec_ctx, 0, &result, err, sizeof(err));
    CHECK_TRUE(rc == MOD_WASM_CALL_OK);
    CHECK_TRUE(result != NULL);

    int64_t out_num = 0;
    CHECK_TRUE(mod_wasm_val_as_int64(result, &out_num));
    CHECK_TRUE(out_num == TEST_DELTA);
    CHECK_TRUE(rec_ctx.exists);
    CHECK_TRUE(rec_ctx.counter == TEST_DELTA);
    CHECK_TRUE(rec_ctx.create_calls == 1);
    CHECK_TRUE(rec_ctx.update_calls == 0);
    mod_wasm_val_destroy(result);

    /* Second call against the existing record exercises rec_get_bin ownership transfer and aerospike_update. */
    result = NULL;
    rc = mod_wasm_apply_record(rt, "c_rec", "increment_bin", args, &ops, &rec_ctx, 0, &result, err, sizeof(err));
    CHECK_TRUE(rc == MOD_WASM_CALL_OK);
    CHECK_TRUE(result != NULL);
    CHECK_TRUE(mod_wasm_val_as_int64(result, &out_num));
    CHECK_TRUE(out_num == (int64_t)TEST_DELTA * 2);
    CHECK_TRUE(rec_ctx.counter == (int64_t)TEST_DELTA * 2);
    CHECK_TRUE(rec_ctx.create_calls == 1);
    CHECK_TRUE(rec_ctx.update_calls == 1);

    mod_wasm_val_destroy(result);
    mod_wasm_val_destroy(args);

    /* Verify C99 stream UDF header and runtime integration. */
    CHECK_TRUE(mod_wasm_register_file(rt, "c_stream", STREAM_UDF_GUEST_WASM_PATH, err, sizeof(err)) == 0);
    mod_wasm_stream_ops_t s_ops = { 0 };
    rc = mod_wasm_apply_stream(rt, "c_stream", "echo_values", NULL, MOD_WASM_STREAM_SCOPE_CLIENT, &s_ops, NULL, NULL, 0, err, sizeof(err));
    CHECK_TRUE(rc == MOD_WASM_CALL_EXEC_ERROR);

    mod_wasm_thread_cleanup();
    mod_wasm_runtime_destroy(rt);
    return 0;
}
