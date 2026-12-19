#include <algorithm>
#include <array>
#include <catch2/catch_test_macros.hpp>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <fstream>
#include <ios>
#include <latch>
#include <memory>
#include <stdexcept>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

#include "mod_wasm_runtime.h"
#include "plugin_abi.h"

namespace {

struct ValDeleter {
    auto operator()(mod_wasm_val_t* val) const noexcept -> void { mod_wasm_val_destroy(val); }
};

struct RuntimeDeleter {
    auto operator()(mod_wasm_runtime_t* rt) const noexcept -> void { mod_wasm_runtime_destroy(rt); }
};

using ValPtr = std::unique_ptr<mod_wasm_val_t, ValDeleter>;
using RuntimePtr = std::unique_ptr<mod_wasm_runtime_t, RuntimeDeleter>;

constexpr std::size_t kErrBufSize = 256U;
constexpr std::int64_t kSampleInt = 123'456;
constexpr double kSampleFloat = 2.75;
constexpr std::int64_t kHugeSpin = 10'000'000'000LL;
constexpr std::int64_t kShortTimeoutNs = 25'000'000LL;

struct ListedModule {
    std::string name;
    bool is_ok = false;
    bool file_stale = false;
    std::uint64_t generation = 0ULL;
    std::string sha256;
    std::string error;
};

auto CollectModuleStatus(const mod_wasm_module_status_t* status, void* udata) -> void {
    auto* out = static_cast<std::vector<ListedModule>*>(udata);
    out->push_back(ListedModule{
        .name = status->name,
        .is_ok = status->is_ok,
        .file_stale = status->file_stale,
        .generation = status->generation,
        .sha256 = status->serving_sha256,
        .error = status->error,
    });
}

auto ReadFileBytes(const char* path) -> std::vector<std::uint8_t> {
    std::ifstream in(path, std::ios::binary | std::ios::ate);
    REQUIRE(in.is_open());
    const auto sz = static_cast<std::size_t>(in.tellg());
    in.seekg(0, std::ios::beg);
    std::string raw(sz, '\0');
    in.read(raw.data(), static_cast<std::streamsize>(sz));
    REQUIRE(in.good());
    std::vector<std::uint8_t> buf(sz);
    if (sz > 0U) {
        std::memcpy(buf.data(), raw.data(), sz);
    }
    return buf;
}

}  // namespace

TEST_CASE("C API value constructors and accessors round-trip every ValueTag", "[c_api]") {
    const ValPtr null_v{mod_wasm_val_new_null()};
    REQUIRE(null_v != nullptr);
    CHECK(mod_wasm_val_type(null_v.get()) == MOD_WASM_VAL_NULL);

    const ValPtr int_v{mod_wasm_val_new_int64(kSampleInt)};
    std::int64_t out_i = 0;
    CHECK(mod_wasm_val_as_int64(int_v.get(), &out_i));
    CHECK(out_i == kSampleInt);

    const ValPtr dbl_v{mod_wasm_val_new_float64(kSampleFloat)};
    double out_d = 0.0;
    CHECK(mod_wasm_val_as_float64(dbl_v.get(), &out_d));
    CHECK(out_d == kSampleFloat);

    const ValPtr bool_v{mod_wasm_val_new_bool(true)};
    bool out_b = false;
    CHECK(mod_wasm_val_as_bool(bool_v.get(), &out_b));
    CHECK(out_b);

    const std::string_view text = "hello-wasm";
    const ValPtr str_v{mod_wasm_val_new_string(text.data(), text.size())};
    const char* out_s = nullptr;
    std::size_t out_s_len = 0U;
    CHECK(mod_wasm_val_as_string(str_v.get(), &out_s, &out_s_len));
    CHECK(std::string_view{out_s, out_s_len} == text);

    constexpr std::array<std::uint8_t, 3U> blob_data{0x01U, 0x02U, 0x03U};
    const ValPtr blob_v{mod_wasm_val_new_blob(blob_data.data(), blob_data.size())};
    const void* out_blob = nullptr;
    std::size_t out_blob_len = 0U;
    CHECK(mod_wasm_val_as_blob(blob_v.get(), &out_blob, &out_blob_len));
    REQUIRE(out_blob_len == blob_data.size());
    CHECK(std::memcmp(out_blob, blob_data.data(), blob_data.size()) == 0);

    const std::string_view geo_text = R"({"type":"Point","coordinates":[0,0]})";
    const ValPtr geo_v{mod_wasm_val_new_geojson(geo_text.data(), geo_text.size())};
    const char* out_g = nullptr;
    std::size_t out_g_len = 0U;
    CHECK(mod_wasm_val_as_geojson(geo_v.get(), &out_g, &out_g_len));
    CHECK(std::string_view{out_g, out_g_len} == geo_text);

    const ValPtr hll_v{mod_wasm_val_new_typed_blob(aerospike::wasm::kBytesSubtypeHll, blob_data.data(), blob_data.size())};
    std::uint8_t out_sub = 0U;
    const void* out_tb = nullptr;
    std::size_t out_tb_len = 0U;
    CHECK(mod_wasm_val_as_typed_blob(hll_v.get(), &out_sub, &out_tb, &out_tb_len));
    CHECK(out_sub == aerospike::wasm::kBytesSubtypeHll);
    CHECK(out_tb_len == blob_data.size());

    const ValPtr list_v{mod_wasm_val_new_list(2U)};
    CHECK(mod_wasm_val_list_push(list_v.get(), mod_wasm_val_new_int64(1)));
    CHECK(mod_wasm_val_list_push(list_v.get(), mod_wasm_val_new_int64(2)));
    CHECK(mod_wasm_val_list_size(list_v.get()) == 2U);
    std::int64_t list_sum = 0;
    const auto sum_cb = [](std::size_t /*idx*/, const mod_wasm_val_t* elem, void* udata) -> bool {
        std::int64_t num = 0;
        if (!mod_wasm_val_as_int64(elem, &num)) {
            return false;
        }
        *static_cast<std::int64_t*>(udata) += num;
        return true;
    };
    CHECK(mod_wasm_val_list_foreach(list_v.get(), sum_cb, &list_sum));
    CHECK(list_sum == 3);

    const ValPtr map_v{mod_wasm_val_new_map(1U)};
    CHECK(mod_wasm_val_map_put(
        map_v.get(), mod_wasm_map_entry_t{.key = mod_wasm_val_new_string("k", 1U), .value = mod_wasm_val_new_int64(kSampleInt)}));
    CHECK(mod_wasm_val_map_size(map_v.get()) == 1U);
    std::size_t map_seen = 0U;
    const auto map_cb = [](std::size_t /*idx*/, const mod_wasm_val_t* key, const mod_wasm_val_t* value, void* udata) -> bool {
        if (mod_wasm_val_type(key) != MOD_WASM_VAL_STRING || mod_wasm_val_type(value) != MOD_WASM_VAL_INT64) {
            return false;
        }
        ++(*static_cast<std::size_t*>(udata));
        return true;
    };
    CHECK(mod_wasm_val_map_foreach(map_v.get(), map_cb, &map_seen));
    CHECK(map_seen == 1U);

    // Passing non-list to list_push safely consumes and destroys value without leaking.
    CHECK(!mod_wasm_val_list_push(int_v.get(), mod_wasm_val_new_int64(1)));

    // Self-insertion and key/value aliasing are rejected without double-free or corrupting containers.
    CHECK(!mod_wasm_val_list_push(list_v.get(), list_v.get()));
    CHECK(mod_wasm_val_list_size(list_v.get()) == 2U);

    mod_wasm_val_t* aliased = mod_wasm_val_new_string("same", 4U);
    CHECK(!mod_wasm_val_map_put(map_v.get(), mod_wasm_map_entry_t{.key = aliased, .value = aliased}));
    CHECK(!mod_wasm_val_map_put(map_v.get(), mod_wasm_map_entry_t{.key = map_v.get(), .value = mod_wasm_val_new_int64(1)}));
    CHECK(!mod_wasm_val_map_put(map_v.get(), mod_wasm_map_entry_t{.key = mod_wasm_val_new_string("x", 1U), .value = map_v.get()}));
    CHECK(mod_wasm_val_map_size(map_v.get()) == 1U);

    // Throwing foreach callbacks are contained and return false instead of escaping across extern "C".
    const auto throwing_list_cb = [](std::size_t /*idx*/, const mod_wasm_val_t* /*elem*/, void* /*udata*/) -> bool {
        throw std::runtime_error("list callback error");
    };
    CHECK(!mod_wasm_val_list_foreach(list_v.get(), throwing_list_cb, nullptr));

    const auto throwing_map_cb = [](std::size_t /*idx*/, const mod_wasm_val_t* /*key*/, const mod_wasm_val_t* /*value*/,
                                    void* /*udata*/) -> bool { throw std::runtime_error("map callback error"); };
    CHECK(!mod_wasm_val_map_foreach(map_v.get(), throwing_map_cb, nullptr));
}

TEST_CASE("C API handles validation, registry status, timeouts, traps, and runtime replacement", "[c_api]") {
    mod_wasm_config_t cfg{};
    mod_wasm_config_default(&cfg);
    std::array<char, kErrBufSize> err{};

    const RuntimePtr rt{mod_wasm_runtime_create(&cfg, err.data(), err.size())};
    REQUIRE(rt != nullptr);

    const auto wasm_bytes = ReadFileBytes(RECORD_UDF_GUEST_WASM_PATH);
    CHECK(mod_wasm_validate_bytes(rt.get(), wasm_bytes.data(), wasm_bytes.size(), err.data(), err.size()) == 0);
    CHECK(!mod_wasm_has_module(rt.get(), "sample"));

    CHECK(mod_wasm_register_file(rt.get(), "sample", RECORD_UDF_GUEST_WASM_PATH, err.data(), err.size()) == 0);
    CHECK(mod_wasm_has_module(rt.get(), "sample"));
    CHECK(mod_wasm_record_file_failed(rt.get(), "broken", "smd;fail") == 0);
    CHECK(mod_wasm_has_module(rt.get(), "broken"));

    std::vector<ListedModule> listed;
    mod_wasm_list_modules(rt.get(), &CollectModuleStatus, &listed);
    REQUIRE(listed.size() == 2U);
    CHECK(listed.at(0U).name == "broken");
    CHECK(!listed.at(0U).is_ok);
    CHECK(listed.at(0U).file_stale);
    CHECK(listed.at(1U).name == "sample");
    CHECK(listed.at(1U).is_ok);
    CHECK(!listed.at(1U).file_stale);

    const mod_wasm_record_ops_t empty_ops{};
    mod_wasm_val_t* out_val = nullptr;

    // Negative timeout_ns fails immediately with MOD_WASM_CALL_TIMEOUT.
    CHECK(mod_wasm_apply_record(rt.get(), "sample", "echo", nullptr, &empty_ops, nullptr, -1, &out_val, err.data(), err.size()) ==
          MOD_WASM_CALL_TIMEOUT);
    CHECK(out_val == nullptr);

    // Crossing timeout maps to MOD_WASM_CALL_TIMEOUT.
    const ValPtr spin_args{mod_wasm_val_new_list(1U)};
    REQUIRE(mod_wasm_val_list_push(spin_args.get(), mod_wasm_val_new_int64(kHugeSpin)));
    CHECK(mod_wasm_apply_record(rt.get(), "sample", "busy_spin", spin_args.get(), &empty_ops, nullptr, kShortTimeoutNs, &out_val,
                                err.data(), err.size()) == MOD_WASM_CALL_TIMEOUT);
    CHECK(out_val == nullptr);

    // Crossing trap maps to MOD_WASM_CALL_EXEC_ERROR with diagnostic text.
    CHECK(mod_wasm_apply_record(rt.get(), "sample", "trap_now", nullptr, &empty_ops, nullptr, 0, &out_val, err.data(), err.size()) ==
          MOD_WASM_CALL_EXEC_ERROR);
    CHECK(std::string_view{err.data()}.find("trapped") != std::string_view::npos);

    // Clear cache & unpublish.
    CHECK(mod_wasm_clear_cache(rt.get()) > 0ULL);
    CHECK(mod_wasm_unpublish(rt.get(), "broken"));
    CHECK(!mod_wasm_has_module(rt.get(), "broken"));

    // Replacing runtime on the same thread works cleanly without stale thread-local worker references.
    const RuntimePtr rt2{mod_wasm_runtime_create(&cfg, err.data(), err.size())};
    REQUIRE(rt2 != nullptr);
    CHECK(mod_wasm_register_file(rt2.get(), "m2", RECORD_UDF_GUEST_WASM_PATH, err.data(), err.size()) == 0);
    const ValPtr echo_args{mod_wasm_val_new_list(1U)};
    REQUIRE(mod_wasm_val_list_push(echo_args.get(), mod_wasm_val_new_int64(kSampleInt)));
    CHECK(mod_wasm_apply_record(rt2.get(), "m2", "echo", echo_args.get(), &empty_ops, nullptr, 0, &out_val, err.data(), err.size()) ==
          MOD_WASM_CALL_OK);
    const ValPtr result{out_val};
    std::int64_t echoed = 0;
    REQUIRE(mod_wasm_val_as_int64(result.get(), &echoed));
    CHECK(echoed == kSampleInt);

    mod_wasm_thread_cleanup();
}

TEST_CASE("C API blocks cross-runtime reentrancy, contains throwing is_timed_out, and cleans up TLS workers", "[c_api]") {
    mod_wasm_config_t cfg{};
    mod_wasm_config_default(&cfg);
    std::array<char, kErrBufSize> err{};

    const RuntimePtr rt1{mod_wasm_runtime_create(&cfg, err.data(), err.size())};
    const RuntimePtr rt2{mod_wasm_runtime_create(&cfg, err.data(), err.size())};
    REQUIRE(rt1 != nullptr);
    REQUIRE(rt2 != nullptr);
    REQUIRE(mod_wasm_register_file(rt1.get(), "m1", RECORD_UDF_GUEST_WASM_PATH, err.data(), err.size()) == 0);
    REQUIRE(mod_wasm_register_file(rt2.get(), "m2", RECORD_UDF_GUEST_WASM_PATH, err.data(), err.size()) == 0);

    // Reentrant callback targeting a different runtime must be rejected without destroying active TLS worker.
    struct ReentrantCtx {
        mod_wasm_runtime_t* other_rt = nullptr;
        std::int32_t nested_rc = MOD_WASM_CALL_OK;
    };
    ReentrantCtx re_ctx{.other_rt = rt2.get(), .nested_rc = MOD_WASM_CALL_OK};
    mod_wasm_record_ops_t re_ops{};
    re_ops.aerospike_exists = [](void* ctx, bool* out_exists) -> std::int32_t {
        auto* rc_ctx = static_cast<ReentrantCtx*>(ctx);
        const mod_wasm_record_ops_t inner_ops{};
        std::array<char, kErrBufSize> inner_err{};
        rc_ctx->nested_rc =
            mod_wasm_apply_record(rc_ctx->other_rt, "m2", "echo", nullptr, &inner_ops, nullptr, 0, nullptr, inner_err.data(), inner_err.size());
        mod_wasm_thread_cleanup();
        *out_exists = false;
        return MOD_WASM_HOST_OK;
    };
    re_ops.rec_set_bin = [](void* /*ctx*/, const char* /*name*/, std::size_t /*len*/, const mod_wasm_val_t* /*val*/) -> std::int32_t {
        return MOD_WASM_HOST_OK;
    };
    re_ops.aerospike_create = [](void* /*ctx*/) -> std::int32_t { return MOD_WASM_HOST_OK; };

    const ValPtr inc_args{mod_wasm_val_new_list(2U)};
    REQUIRE(mod_wasm_val_list_push(inc_args.get(), mod_wasm_val_new_string("cnt", 3U)));
    REQUIRE(mod_wasm_val_list_push(inc_args.get(), mod_wasm_val_new_int64(1)));
    mod_wasm_val_t* out_val = nullptr;
    CHECK(mod_wasm_apply_record(rt1.get(), "m1", "increment_bin", inc_args.get(), &re_ops, &re_ctx, 0, &out_val, err.data(), err.size()) ==
          MOD_WASM_CALL_OK);
    const ValPtr owned_out{out_val};
    CHECK(re_ctx.nested_rc == MOD_WASM_CALL_EXEC_ERROR);

    // Throwing is_timed_out callback fails closed as MOD_WASM_CALL_TIMEOUT without std::terminate.
    mod_wasm_record_ops_t throwing_ops{};
    throwing_ops.is_timed_out = [](void* /*ctx*/) -> bool { throw std::runtime_error("timer callback failure"); };
    CHECK(mod_wasm_apply_record(rt1.get(), "m1", "echo", nullptr, &throwing_ops, nullptr, 0, nullptr, err.data(), err.size()) ==
          MOD_WASM_CALL_TIMEOUT);

    // Multi-thread independent TLS workers + thread-exit deregistration.
    constexpr std::size_t thread_count = 4U;
    std::array<bool, thread_count> thread_ok{};
    {
        std::vector<std::jthread> threads;
        threads.reserve(thread_count);
        for (std::size_t idx = 0U; idx < thread_count; ++idx) {
            threads.emplace_back([&, idx] -> void {
                const mod_wasm_record_ops_t ops{};
                const ValPtr args{mod_wasm_val_new_list(1U)};
                if (!mod_wasm_val_list_push(args.get(), mod_wasm_val_new_int64(static_cast<std::int64_t>(idx)))) {
                    return;
                }
                mod_wasm_val_t* res_raw = nullptr;
                std::array<char, kErrBufSize> t_err{};
                const std::int32_t rc =
                    mod_wasm_apply_record(rt1.get(), "m1", "echo", args.get(), &ops, nullptr, 0, &res_raw, t_err.data(), t_err.size());
                const ValPtr res{res_raw};
                std::int64_t echoed = -1;
                thread_ok.at(idx) =
                    (rc == static_cast<std::int32_t>(MOD_WASM_CALL_OK) && mod_wasm_val_as_int64(res.get(), &echoed) &&
                     std::cmp_equal(echoed, idx));
            });
        }
    }
    CHECK(std::ranges::all_of(thread_ok, [](bool ok) noexcept -> bool { return ok; }));

    // Destroying a runtime while another still-alive thread holds an idle TLS worker must remain safe.
    RuntimePtr temp_rt{mod_wasm_runtime_create(&cfg, err.data(), err.size())};
    REQUIRE(temp_rt != nullptr);
    REQUIRE(mod_wasm_register_file(temp_rt.get(), "tmp", RECORD_UDF_GUEST_WASM_PATH, err.data(), err.size()) == 0);
    std::latch worker_cached{1};
    std::latch allow_exit{1};
    std::jthread idle_holder([&] -> void {
        const mod_wasm_record_ops_t ops{};
        std::array<char, kErrBufSize> t_err{};
        static_cast<void>(mod_wasm_apply_record(temp_rt.get(), "tmp", "echo", nullptr, &ops, nullptr, 0, nullptr, t_err.data(), t_err.size()));
        worker_cached.count_down();
        allow_exit.wait();
    });
    worker_cached.wait();
    temp_rt.reset();
    allow_exit.count_down();
    idle_holder.join();

    mod_wasm_thread_cleanup();
}

TEST_CASE("C API mod_wasm_apply_stream supports server record streams, client value streams, and error handling", "[c_api][stream]") {
    mod_wasm_config_t cfg{};
    mod_wasm_config_default(&cfg);
    std::array<char, kErrBufSize> err{};

    const RuntimePtr rt{mod_wasm_runtime_create(&cfg, err.data(), err.size())};
    REQUIRE(rt != nullptr);
    CHECK(mod_wasm_get_module_status(nullptr, "stream_mod", err.data(), err.size()) == MOD_WASM_MODULE_LOOKUP_ERROR);
    CHECK(mod_wasm_get_module_status(rt.get(), "stream_mod", err.data(), err.size()) == MOD_WASM_MODULE_ABSENT);
    REQUIRE(mod_wasm_register_file(rt.get(), "stream_mod", STREAM_UDF_GUEST_WASM_PATH, err.data(), err.size()) == 0);
    CHECK(mod_wasm_get_module_status(rt.get(), "stream_mod", err.data(), err.size()) == MOD_WASM_MODULE_OK);
    REQUIRE(mod_wasm_record_file_failed(rt.get(), "broken_mod", "stale failure") == 0);
    CHECK(mod_wasm_get_module_status(rt.get(), "broken_mod", err.data(), err.size()) == MOD_WASM_MODULE_FAILED);
    CHECK(std::string_view{err.data()}.find("stale failure") != std::string_view::npos);

    // Invalid scope rejected with MOD_WASM_CALL_INVALID_ARG.
    const mod_wasm_stream_ops_t empty_stream_ops{};
    CHECK(mod_wasm_apply_stream(rt.get(), "stream_mod", "sum_bin", nullptr, 99, &empty_stream_ops, nullptr, nullptr, 0, err.data(),
                                err.size()) == MOD_WASM_CALL_INVALID_ARG);

    // Server record stream: sum_bin over [10, 20, 30] -> 60.
    struct ServerCtx {
        std::vector<std::int64_t> vals{10, 20, 30};
        std::size_t idx = 0U;
        bool active = false;
        std::vector<std::int64_t> written;
    };
    ServerCtx sctx;

    mod_wasm_stream_ops_t s_ops{};
    s_ops.stream_read = [](void* ctx, std::int32_t* out_kind, mod_wasm_val_t** out_val) -> std::int32_t {
        auto* s = static_cast<ServerCtx*>(ctx);
        *out_val = nullptr;
        if (s->idx >= s->vals.size()) {
            s->active = false;
            *out_kind = MOD_WASM_STREAM_ITEM_END;
            return MOD_WASM_HOST_OK;
        }
        ++s->idx;
        s->active = true;
        *out_kind = MOD_WASM_STREAM_ITEM_RECORD;
        return MOD_WASM_HOST_OK;
    };
    s_ops.stream_write = [](void* ctx, const mod_wasm_val_t* val) -> std::int32_t {
        auto* s = static_cast<ServerCtx*>(ctx);
        std::int64_t num = 0;
        if (!mod_wasm_val_as_int64(val, &num)) {
            return MOD_WASM_HOST_ERR_INVALID_ARGUMENT;
        }
        s->written.push_back(num);
        return MOD_WASM_HOST_OK;
    };

    mod_wasm_record_ops_t r_ops{};
    r_ops.rec_get_bin = [](void* ctx, const char* name, std::size_t name_len, mod_wasm_val_t** out_val) -> std::int32_t {
        const auto* s = static_cast<const ServerCtx*>(ctx);
        if (!s->active || name_len != 1U || std::string_view{name, name_len} != "v") {
            return MOD_WASM_HOST_ERR_NOT_FOUND;
        }
        *out_val = mod_wasm_val_new_int64(s->vals.at(s->idx - 1U));
        return (*out_val != nullptr) ? MOD_WASM_HOST_OK : MOD_WASM_HOST_ERR_INTERNAL;
    };

    const ValPtr sum_args{mod_wasm_val_new_list(1U)};
    REQUIRE(mod_wasm_val_list_push(sum_args.get(), mod_wasm_val_new_string("v", 1U)));
    CHECK(mod_wasm_apply_stream(rt.get(), "stream_mod", "sum_bin", sum_args.get(), MOD_WASM_STREAM_SCOPE_SERVER, &s_ops, &r_ops, &sctx, 0,
                                err.data(), err.size()) == MOD_WASM_CALL_OK);
    REQUIRE(sctx.written.size() == 1U);
    CHECK(sctx.written.front() == 60);

    // Client value stream: sum_bin reduces partial sums [60, 40] -> 100 with record_ops == nullptr.
    struct ClientCtx {
        std::vector<std::int64_t> partials{60, 40};
        std::size_t idx = 0U;
        std::vector<std::int64_t> written;
    };
    ClientCtx cctx;
    mod_wasm_stream_ops_t c_ops{};
    c_ops.stream_read = [](void* ctx, std::int32_t* out_kind, mod_wasm_val_t** out_val) -> std::int32_t {
        auto* c = static_cast<ClientCtx*>(ctx);
        if (c->idx >= c->partials.size()) {
            *out_kind = MOD_WASM_STREAM_ITEM_END;
            *out_val = nullptr;
            return MOD_WASM_HOST_OK;
        }
        *out_kind = MOD_WASM_STREAM_ITEM_VALUE;
        *out_val = mod_wasm_val_new_int64(c->partials.at(c->idx++));
        return (*out_val != nullptr) ? MOD_WASM_HOST_OK : MOD_WASM_HOST_ERR_INTERNAL;
    };
    c_ops.stream_write = [](void* ctx, const mod_wasm_val_t* val) -> std::int32_t {
        auto* c = static_cast<ClientCtx*>(ctx);
        std::int64_t num = 0;
        if (!mod_wasm_val_as_int64(val, &num)) {
            return MOD_WASM_HOST_ERR_INVALID_ARGUMENT;
        }
        c->written.push_back(num);
        return MOD_WASM_HOST_OK;
    };

    CHECK(mod_wasm_apply_stream(rt.get(), "stream_mod", "sum_bin", nullptr, MOD_WASM_STREAM_SCOPE_CLIENT, &c_ops, nullptr, &cctx, 0,
                                err.data(), err.size()) == MOD_WASM_CALL_OK);
    REQUIRE(cctx.written.size() == 1U);
    CHECK(cctx.written.front() == 100);

    // Timeout preemption on stream_spin maps to MOD_WASM_CALL_TIMEOUT.
    const ValPtr spin_args{mod_wasm_val_new_list(1U)};
    REQUIRE(mod_wasm_val_list_push(spin_args.get(), mod_wasm_val_new_int64(kHugeSpin)));
    CHECK(mod_wasm_apply_stream(rt.get(), "stream_mod", "stream_spin", spin_args.get(), MOD_WASM_STREAM_SCOPE_SERVER, &s_ops, &r_ops, &sctx,
                                kShortTimeoutNs, err.data(), err.size()) == MOD_WASM_CALL_TIMEOUT);

    mod_wasm_thread_cleanup();
}
