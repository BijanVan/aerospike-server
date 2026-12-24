#include <algorithm>
#include <array>
#include <atomic>
#include <catch2/catch_test_macros.hpp>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <expected>
#include <filesystem>
#include <fstream>
#include <functional>
#include <initializer_list>
#include <ios>
#include <limits>
#include <map>
#include <mutex>
#include <optional>
#include <span>
#include <stdexcept>
#include <stop_token>
#include <string>
#include <string_view>
#include <system_error>
#include <thread>
#include <utility>
#include <vector>

#include "plugin_abi.h"
#include "plugin_host.h"
#include "plugin_internal.h"
#include "sha256.h"
#include "wire_value.h"

namespace {

using aerospike::wasm::CallOptions;
using aerospike::wasm::CallTarget;
using aerospike::wasm::HostError;
using aerospike::wasm::HostInitErrorKind;
using aerospike::wasm::HostServices;
using aerospike::wasm::kMaxEntryNameBytes;
using aerospike::wasm::kMaxModuleEntries;
using aerospike::wasm::kRecordDigestBytes;
using aerospike::wasm::LogLevel;
using aerospike::wasm::ModuleContract;
using aerospike::wasm::ModuleHealth;
using aerospike::wasm::PluginCallErrorKind;
using aerospike::wasm::PluginRuntime;
using aerospike::wasm::PluginRuntimeOptions;
using aerospike::wasm::PluginStatus;
using aerospike::wasm::PluginWorker;
using aerospike::wasm::RecordServices;
using aerospike::wasm::SanitizeModuleError;
using aerospike::wasm::Value;
using aerospike::wasm::ValueList;
using aerospike::wasm::ValueMap;
using aerospike::wasm::WatSource;
using aerospike::wasm::detail::Sha256Hex;

constexpr std::byte kDigestFillByte{0x42};
constexpr std::uint16_t kInitialGen = 3U;
constexpr std::uint32_t kInitialTtl = 1'800U;
constexpr std::uint32_t kInitialRecordSize = 256U;
constexpr std::uint64_t kInitialLutMs = 1'700'000'000'000ULL;
constexpr std::size_t kSmallSlotMemoryBytes = std::size_t{2U} * 1'024U * 1'024U;
constexpr std::int64_t kHugeSpinIterations = 10'000'000'000LL;
constexpr auto kShortTimeout = std::chrono::milliseconds{25};
constexpr auto kTinyInitTimeout = std::chrono::milliseconds{20};

class InMemoryRecordBackend final : public HostServices, public RecordServices {
   public:
    InMemoryRecordBackend() { digest.fill(kDigestFillByte); }

    auto Log(LogLevel /*level*/, std::string_view message) -> void override {
        logs.emplace_back(message);
        if (expire_on_log) {
            force_deadline_expired = true;
        }
    }

    [[nodiscard]] auto Record() noexcept -> RecordServices* override { return this; }

    [[nodiscard]] auto DeadlineExpired() const noexcept -> bool override { return force_deadline_expired; }

    [[nodiscard]] auto GetBin(std::string_view bin_name) -> std::expected<Value, HostError> override {
        if (fail_next_get_bin.has_value()) {
            const HostError err = *fail_next_get_bin;
            fail_next_get_bin.reset();
            return std::unexpected(err);
        }
        if (expire_on_next_op) {
            force_deadline_expired = true;
        }
        const auto it = bins.find(bin_name);
        if (it == bins.end()) {
            return std::unexpected(HostError::kNotFound);
        }
        return it->second;
    }

    [[nodiscard]] auto SetBin(std::string_view bin_name, const Value& value) -> std::expected<void, HostError> override {
        if (value.IsNull()) {
            return RemoveBin(bin_name);
        }
        bins.insert_or_assign(std::string{bin_name}, value);
        return {};
    }

    [[nodiscard]] auto RemoveBin(std::string_view bin_name) -> std::expected<void, HostError> override {
        if (const auto it = bins.find(bin_name); it != bins.end()) {
            bins.erase(it);
        }
        return {};
    }

    [[nodiscard]] auto NumBins() -> std::expected<std::uint16_t, HostError> override { return static_cast<std::uint16_t>(bins.size()); }

    [[nodiscard]] auto BinNames() -> std::expected<std::vector<std::string>, HostError> override {
        std::vector<std::string> names;
        names.reserve(bins.size());
        for (const auto& [name, _] : bins) {
            names.push_back(name);
        }
        return names;
    }

    [[nodiscard]] auto Key() -> std::expected<Value, HostError> override {
        if (!key.has_value()) {
            return std::unexpected(HostError::kNotFound);
        }
        return *key;
    }

    [[nodiscard]] auto Digest() -> std::expected<std::array<std::byte, kRecordDigestBytes>, HostError> override { return digest; }

    [[nodiscard]] auto SetName() -> std::expected<std::string, HostError> override {
        if (set_name.empty()) {
            return std::unexpected(HostError::kNotFound);
        }
        return set_name;
    }

    [[nodiscard]] auto Gen() -> std::expected<std::uint16_t, HostError> override {
        if (fail_gen.has_value()) {
            return std::unexpected(*fail_gen);
        }
        return gen;
    }

    [[nodiscard]] auto Ttl() -> std::expected<std::uint32_t, HostError> override { return ttl; }

    [[nodiscard]] auto SetTtl(std::uint32_t next_ttl) -> std::expected<void, HostError> override {
        ttl = next_ttl;
        return {};
    }

    [[nodiscard]] auto DropKey() -> std::expected<void, HostError> override {
        key.reset();
        return {};
    }

    [[nodiscard]] auto LastUpdateTimeMs() -> std::expected<std::uint64_t, HostError> override { return lut_ms; }

    [[nodiscard]] auto Size() -> std::expected<std::uint32_t, HostError> override { return size_bytes; }

    [[nodiscard]] auto Create() -> std::expected<void, HostError> override {
        if (exists) {
            return std::unexpected(HostError::kStorageError);
        }
        exists = true;
        ++create_calls;
        return {};
    }

    [[nodiscard]] auto Update() -> std::expected<void, HostError> override {
        if (!exists) {
            return std::unexpected(HostError::kStorageError);
        }
        ++update_calls;
        return {};
    }

    [[nodiscard]] auto Exists() -> std::expected<bool, HostError> override { return exists; }

    [[nodiscard]] auto Remove() -> std::expected<void, HostError> override {
        if (!exists) {
            return std::unexpected(HostError::kStorageError);
        }
        exists = false;
        bins.clear();
        ++remove_calls;
        return {};
    }

    std::map<std::string, Value, std::less<>> bins;
    std::optional<Value> key = Value::String("user:42");
    std::array<std::byte, kRecordDigestBytes> digest{};
    std::string set_name = "profiles";
    std::uint16_t gen = kInitialGen;
    std::uint32_t ttl = kInitialTtl;
    std::uint32_t size_bytes = kInitialRecordSize;
    std::uint64_t lut_ms = kInitialLutMs;
    bool exists = false;
    bool force_deadline_expired = false;
    bool expire_on_next_op = false;
    bool expire_on_log = false;
    std::optional<HostError> fail_next_get_bin;
    std::optional<HostError> fail_gen;
    std::size_t create_calls = 0U;
    std::size_t update_calls = 0U;
    std::size_t remove_calls = 0U;
    std::vector<std::string> logs;
};

class TempDirGuard {
   public:
    explicit TempDirGuard(std::string_view prefix) {
        const auto stamp = std::chrono::steady_clock::now().time_since_epoch().count();
        path_ = std::filesystem::temp_directory_path() / (std::string{prefix} + "_" + std::to_string(stamp));
        std::filesystem::create_directories(path_);
    }

    ~TempDirGuard() noexcept {
        std::error_code ec;
        std::filesystem::remove_all(path_, ec);
    }

    TempDirGuard(const TempDirGuard&) = delete;
    auto operator=(const TempDirGuard&) -> TempDirGuard& = delete;
    TempDirGuard(TempDirGuard&&) = delete;
    auto operator=(TempDirGuard&&) -> TempDirGuard& = delete;

    [[nodiscard]] auto Path() const noexcept -> const std::filesystem::path& { return path_; }

   private:
    std::filesystem::path path_;
};

auto WriteTextFile(const std::filesystem::path& path, std::string_view text) -> void {
    std::ofstream out(path, std::ios::binary | std::ios::trunc);
    REQUIRE(out.is_open());
    out.write(text.data(), static_cast<std::streamsize>(text.size()));
    REQUIRE(out.good());
}

auto MakeArgs(std::initializer_list<Value> items) -> ValueList {
    ValueList list;
    for (const Value& item : items) {
        list.PushBack(item);
    }
    return list;
}

auto RequireModuleStatus(const PluginRuntime& runtime, std::string_view name) -> aerospike::wasm::ModuleStatusInfo {
    const auto status = runtime.ModuleStatus(name);
    if (!status.has_value()) {
        FAIL("expected module status for " << name);
        return {};
    }
    return *status;
}

auto RequireMapField(const ValueMap& map, std::string_view key) -> const Value& {
    const Value* field = map.FindString(key);
    REQUIRE(field != nullptr);
    return *field;
}

}  // namespace

TEST_CASE("Sha256Hex matches FIPS 180-4 NIST test vectors", "[sha256]") {
    const auto hash_str = [](std::string_view text) -> std::string {
        return Sha256Hex(std::as_bytes(std::span<const char>{text.data(), text.size()}));
    };

    CHECK(hash_str("") == "e3b0c44298fc1c149afbf4c8996fb92427ae41e4649b934ca495991b7852b855");
    CHECK(hash_str("abc") == "ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad");
    CHECK(hash_str("abcdefghbcdefghicdefghijdefghijkefghijklfghijklmghijklmnhijklmnoijklmnopjklmnopqklmnopqrlmnopqrsmnopqrstnopqrstu") ==
          "cf5b16a778af8380036ce59e7b0492370b249b11e8f07a51afac45037afee9d1");
}

TEST_CASE("SanitizeModuleError strips delimiters, controls, and truncates on UTF-8 boundary", "[runtime]") {
    const std::string sanitized = SanitizeModuleError("bad;err=1,foo\r\nbar\t\x01");
    CHECK(sanitized.find(';') == std::string::npos);
    CHECK(sanitized.find(',') == std::string::npos);
    CHECK(sanitized.find('=') == std::string::npos);
    CHECK(sanitized.find('\r') == std::string::npos);
    CHECK(sanitized.find('\n') == std::string::npos);

    // 4-byte emoji repeated; truncating to 5 bytes must back off cleanly to 4 bytes (valid UTF-8).
    const std::string emojis = "\xF0\x9F\x98\x80\xF0\x9F\x98\x80";
    constexpr std::size_t cut_limit = 5U;
    const std::string truncated = SanitizeModuleError(emojis, cut_limit);
    CHECK(truncated.size() == 4U);
    CHECK(aerospike::wasm::IsValidUtf8(truncated));
}

TEST_CASE("PluginRuntime::Validate is side-effect free and enforces discovery rules", "[runtime][validate]") {
    PluginRuntimeOptions opts;
    opts.init_timeout = kTinyInitTimeout;
    auto rt_res = PluginRuntime::Create(opts);
    REQUIRE(rt_res.has_value());
    const auto& runtime = *rt_res;

    SECTION("validates record_udf_guest with DiscoverAll without publishing") {
        const std::uint64_t initial_version = runtime->TableVersion();
        const auto info = runtime->ValidateFile(RECORD_UDF_GUEST_WASM_PATH, ModuleContract::DiscoverAll());
        REQUIRE(info.has_value());
        CHECK(info->sha256.size() == aerospike::wasm::detail::kSha256HexLength);
        CHECK(std::ranges::find(info->exported_entries, "increment_bin") != info->exported_entries.end());
        CHECK(std::ranges::find(info->exported_entries, "record_summary") != info->exported_entries.end());
        CHECK(std::ranges::find(info->exported_entries, "alloc") == info->exported_entries.end());
        CHECK(runtime->ModuleCount() == 0U);
        CHECK(!runtime->HasModule("record_udf_guest"));
        CHECK(runtime->TableVersion() == initial_version);
    }

    SECTION("rejects bad ABI version and infinite _initialize loop") {
        const std::string_view bad_abi_wat = R"wat(
            (module
              (memory (export "memory") 1)
              (func (export "_initialize"))
              (func (export "abi_version") (result i32) (i32.const 999))
              (func (export "alloc") (param i32 i32) (result i32) (i32.const 64))
              (func (export "dealloc") (param i32))
            )
        )wat";
        const auto bad_abi = runtime->ValidateWat(WatSource{.text = bad_abi_wat}, ModuleContract::DiscoverAll());
        REQUIRE(!bad_abi.has_value());
        CHECK(bad_abi.error().kind == HostInitErrorKind::kAbiVersionMismatch);

        const std::string_view hang_init_wat = R"wat(
            (module
              (memory (export "memory") 1)
              (func (export "_initialize") (loop (br 0)))
              (func (export "abi_version") (result i32) (i32.const 1))
              (func (export "alloc") (param i32 i32) (result i32) (i32.const 64))
              (func (export "dealloc") (param i32))
            )
        )wat";
        const auto hang_init = runtime->ValidateWat(WatSource{.text = hang_init_wat}, ModuleContract::DiscoverAll());
        REQUIRE(!hang_init.has_value());
        CHECK(hang_init.error().kind == HostInitErrorKind::kTimeout);
    }

    SECTION("rejects discovered exports exceeding kMaxEntryNameBytes or kMaxModuleEntries") {
        const std::string long_name(kMaxEntryNameBytes + 1U, 'a');
        const std::string long_wat = "(module (memory (export \"memory\") 1) "
                                     "(func (export \"_initialize\")) "
                                     "(func (export \"abi_version\") (result i32) (i32.const 1)) "
                                     "(func (export \"alloc\") (param i32 i32) (result i32) (i32.const 64)) "
                                     "(func (export \"dealloc\") (param i32)) "
                                     "(func (export \"" +
                                     long_name + "\") (param i32 i32) (result i32) (i32.const 0)))";
        const auto res_long = runtime->ValidateWat(WatSource{.text = long_wat}, ModuleContract::DiscoverAll());
        REQUIRE(!res_long.has_value());
        CHECK(res_long.error().kind == HostInitErrorKind::kInvalidExportSignature);

        std::string many_wat = "(module (memory (export \"memory\") 1) "
                               "(func (export \"_initialize\")) "
                               "(func (export \"abi_version\") (result i32) (i32.const 1)) "
                               "(func (export \"alloc\") (param i32 i32) (result i32) (i32.const 64)) "
                               "(func (export \"dealloc\") (param i32)) ";
        for (std::size_t idx = 0U; idx <= kMaxModuleEntries; ++idx) {
            many_wat += "(func (export \"fn_" + std::to_string(idx) + "\") (param i32 i32) (result i32) (i32.const 0)) ";
        }
        many_wat.push_back(')');
        const auto res_many = runtime->ValidateWat(WatSource{.text = many_wat}, ModuleContract::DiscoverAll());
        REQUIRE(!res_many.has_value());
        CHECK(res_many.error().kind == HostInitErrorKind::kInvalidExportSignature);
    }
}

TEST_CASE("Record UDF guest executes Aerospike record and server imports end-to-end", "[runtime][record]") {
    auto rt_res = PluginRuntime::Create();
    REQUIRE(rt_res.has_value());
    const auto& runtime = *rt_res;
    REQUIRE(runtime->PublishFile("rec_mod", RECORD_UDF_GUEST_WASM_PATH, ModuleContract::DiscoverAll()).has_value());

    auto worker_res = PluginWorker::Create(runtime);
    REQUIRE(worker_res.has_value());
    auto worker = std::move(*worker_res);

    InMemoryRecordBackend rec;

    SECTION("increment_bin creates, updates, rejects non-integer bin, and rejects signed overflow") {
        constexpr std::int64_t delta_a = 10;
        constexpr std::int64_t delta_b = 5;
        const auto r1 = worker.Call(CallTarget{.module = "rec_mod", .entry = "increment_bin"},
                                    MakeArgs({Value::String("cnt"), Value::Int64(delta_a)}), rec);
        REQUIRE(r1.has_value());
        CHECK(*r1 == Value::Int64(delta_a));
        CHECK(rec.create_calls == 1U);
        CHECK(rec.update_calls == 0U);
        CHECK(rec.bins.at("cnt") == Value::Int64(delta_a));

        const auto r2 = worker.Call(CallTarget{.module = "rec_mod", .entry = "increment_bin"},
                                    MakeArgs({Value::String("cnt"), Value::Int64(delta_b)}), rec);
        REQUIRE(r2.has_value());
        CHECK(*r2 == Value::Int64(delta_a + delta_b));
        CHECK(rec.update_calls == 1U);

        const auto overflow = worker.Call(
            CallTarget{.module = "rec_mod", .entry = "increment_bin"},
            MakeArgs({Value::String("cnt"), Value::Int64(std::numeric_limits<std::int64_t>::max())}), rec);
        REQUIRE(!overflow.has_value());
        CHECK(overflow.error().kind == PluginCallErrorKind::kGuestError);
        CHECK(overflow.error().status == PluginStatus::kDomainError);
        CHECK(rec.update_calls == 1U);

        rec.bins.insert_or_assign("str_bin", Value::String("not-an-int"));
        const auto wrong_type = worker.Call(CallTarget{.module = "rec_mod", .entry = "increment_bin"},
                                            MakeArgs({Value::String("str_bin"), Value::Int64(1)}), rec);
        REQUIRE(!wrong_type.has_value());
        CHECK(wrong_type.error().kind == PluginCallErrorKind::kGuestError);
        CHECK(wrong_type.error().status == PluginStatus::kDomainError);
    }

    SECTION("record_summary returns metadata and propagates operational errors") {
        rec.exists = true;
        rec.bins.insert_or_assign("alpha", Value::Int64(1));
        rec.bins.insert_or_assign("beta", Value::String("hello"));

        const auto summary = worker.Call(CallTarget{.module = "rec_mod", .entry = "record_summary"}, ValueList{}, rec);
        REQUIRE(summary.has_value());
        const ValueMap* map = summary->AsMap();
        REQUIRE(map != nullptr);
        CHECK(RequireMapField(*map, "gen") == Value::Int64(kInitialGen));
        CHECK(RequireMapField(*map, "ttl") == Value::Int64(kInitialTtl));
        CHECK(RequireMapField(*map, "size") == Value::Int64(kInitialRecordSize));
        CHECK(RequireMapField(*map, "lut") == Value::Int64(static_cast<std::int64_t>(kInitialLutMs)));
        CHECK(RequireMapField(*map, "num_bins") == Value::Int64(2));
        CHECK(RequireMapField(*map, "setname") == Value::String("profiles"));
        CHECK(RequireMapField(*map, "key") == Value::String("user:42"));

        const auto removed = worker.Call(CallTarget{.module = "rec_mod", .entry = "remove_bin_and_update"},
                                         MakeArgs({Value::String("alpha")}), rec);
        REQUIRE(removed.has_value());
        CHECK(*removed == Value::Bool(true));
        CHECK(!rec.bins.contains("alpha"));

        rec.fail_gen = HostError::kStorageError;
        const auto failed = worker.Call(CallTarget{.module = "rec_mod", .entry = "record_summary"}, ValueList{}, rec);
        REQUIRE(!failed.has_value());
        CHECK(failed.error().kind == PluginCallErrorKind::kGuestError);
        CHECK(failed.error().status == PluginStatus::kHostError);
    }

    SECTION("record call rejects returned map with invalid Aerospike map key") {
        ValueMap bad_map;
        bad_map.EmplaceBack(Value::Bool(true), Value::Int64(1));
        const auto res = worker.Call(CallTarget{.module = "rec_mod", .entry = "echo"}, MakeArgs({Value::Map(std::move(bad_map))}), rec);
        REQUIRE(!res.has_value());
        CHECK(res.error().kind == PluginCallErrorKind::kDecodeResultError);
    }
}

TEST_CASE("Deadlines, warm slot reuse/eviction, memory growth, and per-worker LRU work as specified", "[runtime][limits]") {
    PluginRuntimeOptions opts;
    opts.slot_memory_limit_bytes = kSmallSlotMemoryBytes;
    opts.max_slots_per_worker = 2U;
    auto rt_res = PluginRuntime::Create(opts);
    REQUIRE(rt_res.has_value());
    const auto& runtime = *rt_res;

    REQUIRE(runtime->PublishFile("m1", RECORD_UDF_GUEST_WASM_PATH, ModuleContract::DiscoverAll()).has_value());
    REQUIRE(runtime->PublishFile("m2", RECORD_UDF_GUEST_WASM_PATH, ModuleContract::DiscoverAll()).has_value());
    REQUIRE(runtime->PublishFile("m3", RECORD_UDF_GUEST_WASM_PATH, ModuleContract::DiscoverAll()).has_value());

    auto worker_res = PluginWorker::Create(runtime);
    REQUIRE(worker_res.has_value());
    auto worker = std::move(*worker_res);

    InMemoryRecordBackend rec;

    SECTION("pre-crossing timeout preserves warm slot; crossing timeout and trap evict slot") {
        const auto c1 = worker.Call(CallTarget{.module = "m1", .entry = "bump_slot_counter"}, ValueList{}, rec);
        REQUIRE(c1.has_value());
        CHECK(*c1 == Value::Int64(1));

        // Pre-crossing timeout (deadline already in the past): slot stays warm.
        const CallOptions expired_opts{.deadline = std::chrono::steady_clock::now() - std::chrono::milliseconds{1}, .timeout = std::nullopt};
        const auto pre_timeout = worker.Call(CallTarget{.module = "m1", .entry = "bump_slot_counter"}, ValueList{}, rec, expired_opts);
        REQUIRE(!pre_timeout.has_value());
        CHECK(pre_timeout.error().kind == PluginCallErrorKind::kTimeout);

        const auto c2 = worker.Call(CallTarget{.module = "m1", .entry = "bump_slot_counter"}, ValueList{}, rec);
        REQUIRE(c2.has_value());
        CHECK(*c2 == Value::Int64(2));

        // Crossing timeout on busy_spin: evicted -> counter resets to 1.
        const CallOptions short_opts{.deadline = std::nullopt, .timeout = kShortTimeout};
        const auto spin_res =
            worker.Call(CallTarget{.module = "m1", .entry = "busy_spin"}, MakeArgs({Value::Int64(kHugeSpinIterations)}), rec, short_opts);
        REQUIRE(!spin_res.has_value());
        CHECK(spin_res.error().kind == PluginCallErrorKind::kTimeout);

        const auto c3 = worker.Call(CallTarget{.module = "m1", .entry = "bump_slot_counter"}, ValueList{}, rec);
        REQUIRE(c3.has_value());
        CHECK(*c3 == Value::Int64(1));

        // Crossing trap: evicted -> counter resets to 1.
        const auto trap_res = worker.Call(CallTarget{.module = "m1", .entry = "trap_now"}, ValueList{}, rec);
        REQUIRE(!trap_res.has_value());
        CHECK(trap_res.error().kind == PluginCallErrorKind::kTrap);

        const auto c4 = worker.Call(CallTarget{.module = "m1", .entry = "bump_slot_counter"}, ValueList{}, rec);
        REQUIRE(c4.has_value());
        CHECK(*c4 == Value::Int64(1));
    }

    SECTION("post-call deadline check rejects guest kOk overshoot and evicts warm slot") {
        // WAT module that sets a valid wire result (tag 0 = Null) FIRST, then calls host.log (which flips
        // DeadlineExpired() = true), and returns PluginStatus::kOk (0) — proving FinalizeEntryResult rejects
        // guest kOk past deadline and evicts the warm slot.
        const std::string_view overshoot_wat = R"wat(
            (module
              (import "host" "result_set" (func $result_set (param i32 i32) (result i32)))
              (import "host" "log" (func $log (param i32 i32 i32)))
              (memory (export "memory") 1)
              (global $cnt (mut i64) (i64.const 0))
              (func (export "_initialize"))
              (func (export "abi_version") (result i32) (i32.const 1))
              (func (export "alloc") (param i32 i32) (result i32) (i32.const 1024))
              (func (export "dealloc") (param i32))
              (func (export "bump") (param i32 i32) (result i32)
                (global.set $cnt (i64.add (global.get $cnt) (i64.const 1)))
                (i32.store8 (i32.const 0) (i32.const 1))
                (i64.store (i32.const 1) (global.get $cnt))
                (drop (call $result_set (i32.const 0) (i32.const 9)))
                (i32.const 0))
              (func (export "result_then_log_ok") (param i32 i32) (result i32)
                (i32.store8 (i32.const 0) (i32.const 0))
                (drop (call $result_set (i32.const 0) (i32.const 1)))
                (call $log (i32.const 2) (i32.const 0) (i32.const 0))
                (i32.const 0))
            )
        )wat";
        REQUIRE(runtime->PublishWat("overshoot", WatSource{.text = overshoot_wat}, ModuleContract::DiscoverAll()).has_value());
        CHECK(worker.Call(CallTarget{.module = "overshoot", .entry = "bump"}, ValueList{}, rec) == Value::Int64(1));

        rec.expire_on_log = true;
        const auto res = worker.Call(CallTarget{.module = "overshoot", .entry = "result_then_log_ok"}, ValueList{}, rec);
        REQUIRE(!res.has_value());
        CHECK(res.error().kind == PluginCallErrorKind::kTimeout);

        // Post-crossing overshoot must have evicted the warm slot (counter resets to 1).
        rec.force_deadline_expired = false;
        rec.expire_on_log = false;
        CHECK(worker.Call(CallTarget{.module = "overshoot", .entry = "bump"}, ValueList{}, rec) == Value::Int64(1));
    }

    SECTION("native callback timeout and storage error propagate accurately") {
        rec.exists = true;
        rec.bins.insert_or_assign("x", Value::Int64(1));
        rec.fail_next_get_bin = HostError::kStorageError;
        const auto storage_err = worker.Call(CallTarget{.module = "m1", .entry = "increment_bin"},
                                             MakeArgs({Value::String("x"), Value::Int64(1)}), rec);
        REQUIRE(!storage_err.has_value());
        CHECK(storage_err.error().kind == PluginCallErrorKind::kGuestError);
        CHECK(storage_err.error().status == PluginStatus::kHostError);

        rec.expire_on_next_op = true;
        const auto native_timeout = worker.Call(CallTarget{.module = "m1", .entry = "increment_bin"},
                                                MakeArgs({Value::String("x"), Value::Int64(1)}), rec);
        REQUIRE(!native_timeout.has_value());
        CHECK(native_timeout.error().kind == PluginCallErrorKind::kTimeout);
    }

    SECTION("non-trapping memory.grow failure returns kDomainError and preserves warm slot") {
        REQUIRE(worker.Call(CallTarget{.module = "m1", .entry = "bump_slot_counter"}, ValueList{}, rec) == Value::Int64(1));
        const auto small_grow = worker.Call(CallTarget{.module = "m1", .entry = "grow_memory_pages"}, MakeArgs({Value::Int64(1)}), rec);
        REQUIRE(small_grow.has_value());

        constexpr std::int64_t excessive_pages = 1'000;
        const auto too_big =
            worker.Call(CallTarget{.module = "m1", .entry = "grow_memory_pages"}, MakeArgs({Value::Int64(excessive_pages)}), rec);
        REQUIRE(!too_big.has_value());
        CHECK(too_big.error().kind == PluginCallErrorKind::kGuestError);
        CHECK(too_big.error().status == PluginStatus::kDomainError);

        // Slot remained healthy after non-trapping memory.grow failure.
        CHECK(worker.Call(CallTarget{.module = "m1", .entry = "bump_slot_counter"}, ValueList{}, rec) == Value::Int64(2));
    }

    SECTION("per-worker LRU cap evicts least recently used module slot") {
        CHECK(worker.Call(CallTarget{.module = "m1", .entry = "bump_slot_counter"}, ValueList{}, rec) == Value::Int64(1));
        CHECK(worker.Call(CallTarget{.module = "m2", .entry = "bump_slot_counter"}, ValueList{}, rec) == Value::Int64(1));
        CHECK(worker.CachedSlotCount() == 2U);

        // Touch m1 so m2 becomes the LRU victim.
        CHECK(worker.Call(CallTarget{.module = "m1", .entry = "bump_slot_counter"}, ValueList{}, rec) == Value::Int64(2));

        // An already-expired cold call for m3 must NOT evict m2.
        const CallOptions expired_opts{.deadline = std::chrono::steady_clock::now() - std::chrono::milliseconds{1}, .timeout = std::nullopt};
        const auto expired_cold =
            worker.Call(CallTarget{.module = "m3", .entry = "bump_slot_counter"}, ValueList{}, rec, expired_opts);
        REQUIRE(!expired_cold.has_value());
        CHECK(expired_cold.error().kind == PluginCallErrorKind::kTimeout);
        CHECK(worker.CachedSlotCount() == 2U);
        CHECK(worker.Call(CallTarget{.module = "m2", .entry = "bump_slot_counter"}, ValueList{}, rec) == Value::Int64(2));
        // Touch m1 again so m2 is the LRU victim before calling m3 for real.
        CHECK(worker.Call(CallTarget{.module = "m1", .entry = "bump_slot_counter"}, ValueList{}, rec) == Value::Int64(3));

        // Calling m3 evicts m2 while keeping m1 warm.
        CHECK(worker.Call(CallTarget{.module = "m3", .entry = "bump_slot_counter"}, ValueList{}, rec) == Value::Int64(1));
        CHECK(worker.CachedSlotCount() == 2U);
        CHECK(worker.Call(CallTarget{.module = "m1", .entry = "bump_slot_counter"}, ValueList{}, rec) == Value::Int64(4));

        // Calling m2 now re-instantiates it (counter == 1) and evicts m3.
        CHECK(worker.Call(CallTarget{.module = "m2", .entry = "bump_slot_counter"}, ValueList{}, rec) == Value::Int64(1));
        CHECK(worker.CachedSlotCount() == 2U);
    }
}

TEST_CASE("Node module state registry handles failed upgrades, file_stale, and RenewCache retries", "[runtime][registry]") {
    auto rt_res = PluginRuntime::Create();
    REQUIRE(rt_res.has_value());
    const auto& runtime = *rt_res;
    auto worker_res = PluginWorker::Create(runtime);
    REQUIRE(worker_res.has_value());
    auto worker = std::move(*worker_res);

    const TempDirGuard tmp("mod_wasm_reg");
    const std::filesystem::path mod_path = tmp.Path() / "sample.wasm";
    const std::filesystem::path stale_path = tmp.Path() / "stale.wasm";

    std::filesystem::copy_file(RECORD_UDF_GUEST_WASM_PATH, mod_path);
    const auto gen1 = runtime->RegisterFile("sample", mod_path, ModuleContract::DiscoverAll());
    REQUIRE(gen1.has_value());

    const auto st1 = RequireModuleStatus(*runtime, "sample");
    CHECK(st1.state == ModuleHealth::kOk);
    CHECK(!st1.file_stale);
    CHECK(st1.generation == *gen1);
    CHECK(st1.serving_sha256.size() == aerospike::wasm::detail::kSha256HexLength);
    const std::string original_sha = st1.serving_sha256;

    // Failed upgrade retains old serving artifact and serving_sha256 while reporting state=failed.
    WriteTextFile(mod_path, "not valid wasm bytes");
    const auto bad_upgrade = runtime->RegisterFile("sample", mod_path, ModuleContract::DiscoverAll());
    REQUIRE(!bad_upgrade.has_value());

    const auto st2 = RequireModuleStatus(*runtime, "sample");
    CHECK(st2.state == ModuleHealth::kFailed);
    CHECK(!st2.file_stale);
    CHECK(st2.serving_sha256 == original_sha);
    CHECK(!st2.error.empty());
    CHECK(runtime->HasModule("sample"));

    // Existing compiled version still serves calls while upgrade is failed.
    InMemoryRecordBackend rec;
    CHECK(worker.Call(CallTarget{.module = "sample", .entry = "echo"}, MakeArgs({Value::Int64(7)}), rec) == Value::Int64(7));

    // Fix backing file and RenewCache -> retries non-stale failed entry and transitions back to kOk.
    std::filesystem::copy_file(RECORD_UDF_GUEST_WASM_PATH, mod_path, std::filesystem::copy_options::overwrite_existing);
    static_cast<void>(runtime->RenewCache());

    const auto st3 = RequireModuleStatus(*runtime, "sample");
    CHECK(st3.state == ModuleHealth::kOk);
    CHECK(!st3.file_stale);
    CHECK(st3.error.empty());
    CHECK(st3.generation > *gen1);

    // Associate a real source_path with "stale" via a failed RegisterFile, then mark it file_stale=true via
    // RecordFileFailed; fixing the file on disk and running RenewCache must NOT republish a file_stale entry.
    WriteTextFile(stale_path, "corrupt");
    REQUIRE(!runtime->RegisterFile("stale", stale_path, ModuleContract::DiscoverAll()).has_value());
    std::filesystem::copy_file(RECORD_UDF_GUEST_WASM_PATH, stale_path, std::filesystem::copy_options::overwrite_existing);
    REQUIRE(runtime->RecordFileFailed("stale", "smd;write=failed,\nretry").has_value());
    CHECK(runtime->HasModule("stale"));
    const auto st_stale = RequireModuleStatus(*runtime, "stale");
    CHECK(st_stale.state == ModuleHealth::kFailed);
    CHECK(st_stale.file_stale);
    CHECK(st_stale.serving_sha256.empty());
    CHECK(st_stale.error.find(';') == std::string::npos);

    static_cast<void>(runtime->RenewCache());
    const auto st_stale_after = RequireModuleStatus(*runtime, "stale");
    CHECK(st_stale_after.state == ModuleHealth::kFailed);
    CHECK(st_stale_after.file_stale);
    CHECK(!runtime->ModuleGeneration("stale").has_value());

    // Sorted ListModuleStatus and Unpublish cleanup.
    const auto list = runtime->ListModuleStatus();
    REQUIRE(list.size() == 2U);
    CHECK(list.at(0U).name == "sample");
    CHECK(list.at(1U).name == "stale");

    CHECK(runtime->Unpublish("stale"));
    CHECK(!runtime->HasModule("stale"));
    CHECK(runtime->Unpublish("sample"));
    CHECK(!runtime->HasModule("sample"));
    CHECK(runtime->ListModuleStatus().empty());
}

TEST_CASE("Registry preserves fail-closed ownership at max_modules exhaustion and under concurrent RenewCache", "[runtime][registry]") {
    PluginRuntimeOptions opts;
    opts.max_modules = 1U;
    auto rt_res = PluginRuntime::Create(opts);
    REQUIRE(rt_res.has_value());
    const auto& runtime = *rt_res;

    const TempDirGuard tmp("mod_wasm_cap");
    const std::filesystem::path p1 = tmp.Path() / "first.wasm";
    const std::filesystem::path p2 = tmp.Path() / "second.wasm";
    std::filesystem::copy_file(RECORD_UDF_GUEST_WASM_PATH, p1);
    std::filesystem::copy_file(RECORD_UDF_GUEST_WASM_PATH, p2);

    REQUIRE(runtime->RegisterFile("first", p1, ModuleContract::DiscoverAll()).has_value());

    // Second stem exceeds max_modules but MUST still be owned fail-closed (HasModule == true).
    const auto second_res = runtime->RegisterFile("second", p2, ModuleContract::DiscoverAll());
    REQUIRE(!second_res.has_value());
    CHECK(second_res.error().kind == HostInitErrorKind::kRegistryFull);
    CHECK(runtime->HasModule("second"));
    const auto second_status = RequireModuleStatus(*runtime, "second");
    CHECK(second_status.state == ModuleHealth::kFailed);
    CHECK(!second_status.file_stale);

    // RecordFileFailed also retains fail-closed ownership even when max_modules is exhausted.
    REQUIRE(runtime->RecordFileFailed("third", "write failed").has_value());
    CHECK(runtime->HasModule("third"));

    // Once capacity frees up, RenewCache retries "second" and compiles it cleanly.
    CHECK(runtime->Unpublish("first"));
    static_cast<void>(runtime->RenewCache());
    const auto second_after = RequireModuleStatus(*runtime, "second");
    CHECK(second_after.state == ModuleHealth::kOk);
    CHECK(runtime->ModuleGeneration("second").has_value());

    // Concurrent RenewCache vs Unpublish + RegisterFile across two distinct failed paths exercises ABA protection:
    // bad_a is repaired to valid WASM while bad_b stays invalid; after churn ends on bad_b, no stale RenewCache
    // candidate for bad_a may publish over bad_b.
    const std::filesystem::path bad_a = tmp.Path() / "bad_a.wasm";
    const std::filesystem::path bad_b = tmp.Path() / "bad_b.wasm";
    WriteTextFile(bad_a, "invalid-a");
    WriteTextFile(bad_b, "invalid-b");
    REQUIRE(runtime->Unpublish("second"));
    REQUIRE(runtime->Unpublish("third"));

    constexpr int iterations = 20;
    std::jthread renewer([&] -> void {
        for (int i = 0; i < iterations; ++i) {
            static_cast<void>(runtime->RenewCache());
        }
    });
    for (int i = 0; i < iterations; ++i) {
        WriteTextFile(bad_a, "invalid-a");
        const auto fail_a = runtime->RegisterFile("churn", bad_a, ModuleContract::DiscoverAll());
        static_cast<void>(fail_a);
        static_cast<void>(runtime->Unpublish("churn"));
        const auto fail_b = runtime->RegisterFile("churn", bad_b, ModuleContract::DiscoverAll());
        static_cast<void>(fail_b);
        std::filesystem::copy_file(RECORD_UDF_GUEST_WASM_PATH, bad_a, std::filesystem::copy_options::overwrite_existing);
    }
    renewer.join();
    const auto final_churn = RequireModuleStatus(*runtime, "churn");
    CHECK(final_churn.state == ModuleHealth::kFailed);
    CHECK(!runtime->ModuleGeneration("churn").has_value());
    CHECK(runtime->Unpublish("churn"));
}

TEST_CASE("max_concurrent_probes validates option, enforces cap, and releases permits after failed probes", "[runtime][validate]") {
    PluginRuntimeOptions zero_opts;
    zero_opts.max_concurrent_probes = 0U;
    const auto bad_rt = PluginRuntime::Create(zero_opts);
    REQUIRE(!bad_rt.has_value());
    CHECK(bad_rt.error().kind == HostInitErrorKind::kInvalidOptions);

    PluginRuntimeOptions opts;
    opts.max_concurrent_probes = 2U;
    opts.init_timeout = kTinyInitTimeout;
    auto rt_res = PluginRuntime::Create(opts);
    REQUIRE(rt_res.has_value());
    const auto& runtime = *rt_res;

    // Failed probe must release its permit so subsequent concurrent validations never deadlock.
    const std::string_view trap_init_wat = R"wat(
        (module
          (memory (export "memory") 1)
          (func (export "_initialize") (unreachable))
          (func (export "abi_version") (result i32) (i32.const 1))
          (func (export "alloc") (param i32 i32) (result i32) (i32.const 64))
          (func (export "dealloc") (param i32))
        )
    )wat";
    for (int i = 0; i < 4; ++i) {
        const auto bad = runtime->ValidateWat(WatSource{.text = trap_init_wat}, ModuleContract::DiscoverAll());
        REQUIRE(!bad.has_value());
        CHECK(bad.error().kind == HostInitErrorKind::kInitializeTrap);
    }

    // Launch 4 concurrent long-running probes under max_concurrent_probes = 2 and verify peak concurrency <= 2.
    const std::string_view slow_init_wat = R"wat(
        (module
          (memory (export "memory") 1)
          (func (export "_initialize") (loop (br 0)))
          (func (export "abi_version") (result i32) (i32.const 1))
          (func (export "alloc") (param i32 i32) (result i32) (i32.const 64))
          (func (export "dealloc") (param i32))
        )
    )wat";
    constexpr std::size_t worker_threads = 4U;
    std::array<bool, worker_threads> timed_out{};
    {
        std::vector<std::jthread> threads;
        threads.reserve(worker_threads);
        for (std::size_t idx = 0U; idx < worker_threads; ++idx) {
            threads.emplace_back([&, idx] -> void {
                const auto res = runtime->ValidateWat(WatSource{.text = slow_init_wat}, ModuleContract::DiscoverAll());
                timed_out.at(idx) = (!res.has_value() && res.error().kind == HostInitErrorKind::kTimeout);
            });
        }
    }
    CHECK(std::ranges::all_of(timed_out, [](bool ok) noexcept -> bool { return ok; }));
    const std::size_t peak = aerospike::wasm::detail::RuntimeAccess::PeakActiveProbes(*runtime);
    CHECK(peak >= 1U);
    CHECK(peak <= opts.max_concurrent_probes);
}

TEST_CASE("StreamServices supports server record streams, client probed value streams, and guardrails", "[runtime][stream]") {
    using aerospike::wasm::StreamItem;
    using aerospike::wasm::StreamScope;
    using aerospike::wasm::StreamServices;

    struct Row {
        std::string group;
        std::int64_t val = 0;
    };

    class InMemoryStreamBackend final : public HostServices, public StreamServices, public RecordServices {
       public:
        StreamScope scope = StreamScope::kServer;
        std::vector<Row> rows;
        std::vector<Value> input_values;
        std::size_t cursor = 0U;
        bool has_active_record = false;
        std::vector<Value> outputs;
        std::optional<std::size_t> fail_write_after;

        [[nodiscard]] auto Record() noexcept -> RecordServices* override {
            return (scope == StreamScope::kServer) ? static_cast<RecordServices*>(this) : nullptr;
        }
        [[nodiscard]] auto Stream() noexcept -> StreamServices* override { return this; }
        [[nodiscard]] auto Scope() const noexcept -> StreamScope override { return scope; }

        [[nodiscard]] auto Read() -> std::expected<StreamItem, HostError> override {
            if (scope == StreamScope::kServer) {
                if (cursor >= rows.size()) {
                    has_active_record = false;
                    return StreamItem::End();
                }
                ++cursor;
                has_active_record = true;
                return StreamItem::Record();
            }
            has_active_record = false;
            if (cursor >= input_values.size()) {
                return StreamItem::End();
            }
            return StreamItem::FromValue(input_values.at(cursor++));
        }

        [[nodiscard]] auto Write(const Value& value) -> std::expected<void, HostError> override {
            if (fail_write_after.has_value() && outputs.size() >= *fail_write_after) {
                return std::unexpected(HostError::kStorageError);
            }
            outputs.push_back(value);
            return {};
        }

        [[nodiscard]] auto GetBin(std::string_view bin_name) -> std::expected<Value, HostError> override {
            if (!has_active_record || cursor == 0U || cursor > rows.size()) {
                return std::unexpected(HostError::kNotFound);
            }
            const Row& row = rows.at(cursor - 1U);
            if (bin_name == "g") {
                return Value::String(row.group);
            }
            if (bin_name == "v") {
                return Value::Int64(row.val);
            }
            return std::unexpected(HostError::kNotFound);
        }

        [[nodiscard]] auto SetBin(std::string_view /*bin_name*/, const Value& /*value*/) -> std::expected<void, HostError> override {
            return std::unexpected(HostError::kUnsupported);
        }
        [[nodiscard]] auto RemoveBin(std::string_view /*bin_name*/) -> std::expected<void, HostError> override {
            return std::unexpected(HostError::kUnsupported);
        }
        [[nodiscard]] auto NumBins() -> std::expected<std::uint16_t, HostError> override { return std::uint16_t{2U}; }
        [[nodiscard]] auto BinNames() -> std::expected<std::vector<std::string>, HostError> override {
            return std::vector<std::string>{"g", "v"};
        }
        [[nodiscard]] auto Key() -> std::expected<Value, HostError> override { return std::unexpected(HostError::kNotFound); }
        [[nodiscard]] auto Digest() -> std::expected<std::array<std::byte, kRecordDigestBytes>, HostError> override {
            std::array<std::byte, kRecordDigestBytes> d{};
            d.fill(kDigestFillByte);
            return d;
        }
        [[nodiscard]] auto SetName() -> std::expected<std::string, HostError> override { return std::string{"stream_set"}; }
        [[nodiscard]] auto Gen() -> std::expected<std::uint16_t, HostError> override { return kInitialGen; }
        [[nodiscard]] auto Ttl() -> std::expected<std::uint32_t, HostError> override { return kInitialTtl; }
        [[nodiscard]] auto SetTtl(std::uint32_t /*ttl*/) -> std::expected<void, HostError> override {
            return std::unexpected(HostError::kUnsupported);
        }
        [[nodiscard]] auto DropKey() -> std::expected<void, HostError> override { return std::unexpected(HostError::kUnsupported); }
        [[nodiscard]] auto LastUpdateTimeMs() -> std::expected<std::uint64_t, HostError> override { return kInitialLutMs; }
        [[nodiscard]] auto Size() -> std::expected<std::uint32_t, HostError> override { return kInitialRecordSize; }
        [[nodiscard]] auto Create() -> std::expected<void, HostError> override { return std::unexpected(HostError::kUnsupported); }
        [[nodiscard]] auto Update() -> std::expected<void, HostError> override { return std::unexpected(HostError::kUnsupported); }
        [[nodiscard]] auto Exists() -> std::expected<bool, HostError> override { return std::unexpected(HostError::kUnsupported); }
        [[nodiscard]] auto Remove() -> std::expected<void, HostError> override { return std::unexpected(HostError::kUnsupported); }
    };

    auto rt_res = PluginRuntime::Create();
    REQUIRE(rt_res.has_value());
    const auto& runtime = *rt_res;
    REQUIRE(runtime->PublishFile("stream_mod", STREAM_UDF_GUEST_WASM_PATH, ModuleContract::DiscoverAll()).has_value());

    auto worker_res = PluginWorker::Create(runtime);
    REQUIRE(worker_res.has_value());
    PluginWorker& worker = *worker_res;

    // 1. Server-side group_sum over two slices followed by client-side group_sum reduce!
    constexpr std::int64_t row_a1 = 10;
    constexpr std::int64_t row_b1 = 5;
    constexpr std::int64_t row_a2 = 7;
    constexpr std::int64_t row_b2 = 20;
    constexpr std::int64_t row_c1 = 3;
    InMemoryStreamBackend slice1;
    slice1.rows = {Row{.group = "a", .val = row_a1}, Row{.group = "b", .val = row_b1}, Row{.group = "a", .val = row_a2}};
    InMemoryStreamBackend slice2;
    slice2.rows = {Row{.group = "b", .val = row_b2}, Row{.group = "c", .val = row_c1}};

    ValueList group_args;
    group_args.PushBack(Value::String("g"));
    group_args.PushBack(Value::String("v"));

    REQUIRE(worker.Call(CallTarget{.module = "stream_mod", .entry = "group_sum"}, group_args, slice1).has_value());
    REQUIRE(worker.Call(CallTarget{.module = "stream_mod", .entry = "group_sum"}, group_args, slice2).has_value());
    REQUIRE(slice1.outputs.size() == 1U);
    REQUIRE(slice2.outputs.size() == 1U);

    InMemoryStreamBackend client_reduce;
    client_reduce.scope = StreamScope::kClient;
    client_reduce.input_values.push_back(slice1.outputs.front());
    client_reduce.input_values.push_back(slice2.outputs.front());
    REQUIRE(worker.Call(CallTarget{.module = "stream_mod", .entry = "group_sum"}, ValueList{}, client_reduce).has_value());
    REQUIRE(client_reduce.outputs.size() == 1U);
    const ValueMap* merged = client_reduce.outputs.front().AsMap();
    REQUIRE(merged != nullptr);
    REQUIRE(merged->FindString("a") != nullptr);
    CHECK(*merged->FindString("a") == Value::Int64(row_a1 + row_a2));
    REQUIRE(merged->FindString("b") != nullptr);
    CHECK(*merged->FindString("b") == Value::Int64(row_b1 + row_b2));
    REQUIRE(merged->FindString("c") != nullptr);
    CHECK(*merged->FindString("c") == Value::Int64(row_c1));

    // 2. Client-side value stream probe-retry (> 256B values) does not skip or corrupt adjacent elements.
    InMemoryStreamBackend large_stream;
    large_stream.scope = StreamScope::kClient;
    constexpr std::size_t big_bytes = 2'048U;
    const std::string big_str(big_bytes, 'Q');
    large_stream.input_values.push_back(Value::Int64(1));
    large_stream.input_values.push_back(Value::String(big_str));
    large_stream.input_values.push_back(Value::Int64(2));
    REQUIRE(worker.Call(CallTarget{.module = "stream_mod", .entry = "echo_values"}, ValueList{}, large_stream).has_value());
    REQUIRE(large_stream.outputs.size() == 3U);
    CHECK(large_stream.outputs.at(0U) == Value::Int64(1));
    CHECK(large_stream.outputs.at(1U) == Value::String(big_str));
    CHECK(large_stream.outputs.at(2U) == Value::Int64(2));

    // 3. Server-side stream guardrails: no record before first read or after EOS; mutations return kUnsupported.
    InMemoryStreamBackend guard_stream;
    guard_stream.rows = {Row{.group = "x", .val = 1}};
    REQUIRE(worker.Call(CallTarget{.module = "stream_mod", .entry = "probe_stream_guards"}, ValueList{}, guard_stream).has_value());
    REQUIRE(guard_stream.outputs.size() == 1U);
    const ValueMap* report = guard_stream.outputs.front().AsMap();
    REQUIRE(report != nullptr);
    constexpr std::array<std::string_view, 9U> expected_guard_keys{
        "before_not_found",
        "saw_record",
        "set_bin_unsupported",
        "remove_bin_unsupported",
        "set_ttl_unsupported",
        "drop_key_unsupported",
        "update_unsupported",
        "exists_unsupported",
        "after_not_found",
    };
    for (const std::string_view key : expected_guard_keys) {
        REQUIRE(report->FindString(key) != nullptr);
        CHECK(*report->FindString(key) == Value::Bool(true));
    }

    // 4. Write failure propagates cleanly as kGuestError (kHostError) and stops emission.
    constexpr std::int64_t write_attempt_count = 5;
    InMemoryStreamBackend fail_write_stream;
    fail_write_stream.fail_write_after = 2U;
    ValueList count_args;
    count_args.PushBack(Value::Int64(write_attempt_count));
    const auto wr_err = worker.Call(CallTarget{.module = "stream_mod", .entry = "stream_write_count"}, count_args, fail_write_stream);
    REQUIRE(!wr_err.has_value());
    CHECK(wr_err.error().kind == PluginCallErrorKind::kGuestError);
    CHECK(wr_err.error().status == PluginStatus::kHostError);
    CHECK(fail_write_stream.outputs.size() == 2U);

    // 5. Overlapping kind_ptr and dst_ptr in host.stream_read is rejected with kInvalidArgument without consuming input.
    const std::string_view overlap_wat = R"wat(
        (module
          (import "host" "stream_read" (func $stream_read (param i32 i32 i32) (result i64)))
          (import "host" "result_set" (func $result_set (param i32 i32) (result i32)))
          (memory (export "memory") 1)
          (func (export "_initialize"))
          (func (export "abi_version") (result i32) (i32.const 1))
          (func (export "alloc") (param i32 i32) (result i32) (i32.const 1024))
          (func (export "dealloc") (param i32))
          (func (export "check_overlap") (param i32 i32) (result i32)
            (local $rc i64)
            ;; kind_ptr=16 overlaps dst=[8, 8+32)
            (local.set $rc (call $stream_read (i32.const 16) (i32.const 8) (i32.const 32)))
            (if (i64.ne (local.get $rc) (i64.const -3))
              (then (return (i32.const 5))))
            ;; Encode Value::Null (tag 0x00) at offset 0 and send result_set
            (i32.store8 (i32.const 0) (i32.const 0))
            (drop (call $result_set (i32.const 0) (i32.const 1)))
            (i32.const 0)
          )
        )
    )wat";
    REQUIRE(runtime->PublishWat("overlap_mod", WatSource{.text = overlap_wat}, ModuleContract::DiscoverAll()).has_value());
    constexpr std::int64_t sentinel_val = 99;
    InMemoryStreamBackend untouched;
    untouched.scope = StreamScope::kClient;
    untouched.input_values.push_back(Value::Int64(sentinel_val));
    REQUIRE(worker.Call(CallTarget{.module = "overlap_mod", .entry = "check_overlap"}, ValueList{}, untouched).has_value());
    CHECK(untouched.cursor == 0U);
}

TEST_CASE("StreamServices enforces read-only guards, cursor validity, EOS latch, and pending-value teardown", "[runtime][stream]") {
    using aerospike::wasm::StreamItem;
    using aerospike::wasm::StreamScope;
    using aerospike::wasm::StreamServices;

    auto rt_res = PluginRuntime::Create();
    REQUIRE(rt_res.has_value());
    const auto& runtime = *rt_res;
    REQUIRE(runtime->PublishFile("stream_mod", STREAM_UDF_GUEST_WASM_PATH, ModuleContract::DiscoverAll()).has_value());

    auto worker_res = PluginWorker::Create(runtime);
    REQUIRE(worker_res.has_value());
    PluginWorker& worker = *worker_res;

    constexpr std::array<std::string_view, 9U> expected_guard_keys{
        "before_not_found",
        "saw_record",
        "set_bin_unsupported",
        "remove_bin_unsupported",
        "set_ttl_unsupported",
        "drop_key_unsupported",
        "update_unsupported",
        "exists_unsupported",
        "after_not_found",
    };

    // Host runtime itself enforces read-only stream records, cursor validity, and EOS latching
    // even against a permissive backend whose callbacks would otherwise succeed.
    class PermissiveStreamBackend final : public HostServices, public StreamServices, public RecordServices {
       public:
        StreamScope scope = StreamScope::kServer;
        std::size_t records_left = 1U;
        std::size_t read_calls = 0U;
        std::size_t mutation_calls = 0U;
        std::size_t record_read_calls = 0U;
        std::optional<std::size_t> fail_on_read_call;
        bool throw_on_read = false;
        std::vector<Value> value_items;
        std::vector<Value> outputs;

        [[nodiscard]] auto Record() noexcept -> RecordServices* override { return this; }
        [[nodiscard]] auto Stream() noexcept -> StreamServices* override { return this; }
        [[nodiscard]] auto Scope() const noexcept -> StreamScope override { return scope; }

        [[nodiscard]] auto Read() -> std::expected<StreamItem, HostError> override {
            ++read_calls;
            if (throw_on_read) {
                throw std::runtime_error("simulated stream_read exception");
            }
            if (fail_on_read_call.has_value() && read_calls == *fail_on_read_call) {
                return std::unexpected(HostError::kStorageError);
            }
            if (scope == StreamScope::kClient) {
                if (value_items.empty()) {
                    return StreamItem::End();
                }
                Value next = std::move(value_items.front());
                value_items.erase(value_items.begin());
                return StreamItem::FromValue(std::move(next));
            }
            if (records_left == 0U) {
                return StreamItem::End();
            }
            --records_left;
            return StreamItem::Record();
        }

        [[nodiscard]] auto Write(const Value& value) -> std::expected<void, HostError> override {
            outputs.push_back(value);
            return {};
        }

        [[nodiscard]] auto GetBin(std::string_view /*bin_name*/) -> std::expected<Value, HostError> override {
            ++record_read_calls;
            return Value::Int64(1);
        }
        [[nodiscard]] auto SetBin(std::string_view /*bin_name*/, const Value& /*value*/) -> std::expected<void, HostError> override {
            ++mutation_calls;
            return {};
        }
        [[nodiscard]] auto RemoveBin(std::string_view /*bin_name*/) -> std::expected<void, HostError> override {
            ++mutation_calls;
            return {};
        }
        [[nodiscard]] auto NumBins() -> std::expected<std::uint16_t, HostError> override {
            ++record_read_calls;
            return std::uint16_t{1U};
        }
        [[nodiscard]] auto BinNames() -> std::expected<std::vector<std::string>, HostError> override {
            ++record_read_calls;
            return std::vector<std::string>{"v"};
        }
        [[nodiscard]] auto Key() -> std::expected<Value, HostError> override {
            ++record_read_calls;
            return Value::String("k");
        }
        [[nodiscard]] auto Digest() -> std::expected<std::array<std::byte, kRecordDigestBytes>, HostError> override {
            ++record_read_calls;
            return std::array<std::byte, kRecordDigestBytes>{};
        }
        [[nodiscard]] auto SetName() -> std::expected<std::string, HostError> override {
            ++record_read_calls;
            return std::string{"s"};
        }
        [[nodiscard]] auto Gen() -> std::expected<std::uint16_t, HostError> override {
            ++record_read_calls;
            return std::uint16_t{1U};
        }
        [[nodiscard]] auto Ttl() -> std::expected<std::uint32_t, HostError> override {
            ++record_read_calls;
            return std::uint32_t{1U};
        }
        [[nodiscard]] auto SetTtl(std::uint32_t /*ttl*/) -> std::expected<void, HostError> override {
            ++mutation_calls;
            return {};
        }
        [[nodiscard]] auto DropKey() -> std::expected<void, HostError> override {
            ++mutation_calls;
            return {};
        }
        [[nodiscard]] auto LastUpdateTimeMs() -> std::expected<std::uint64_t, HostError> override {
            ++record_read_calls;
            return std::uint64_t{1ULL};
        }
        [[nodiscard]] auto Size() -> std::expected<std::uint32_t, HostError> override {
            ++record_read_calls;
            return std::uint32_t{1U};
        }
        [[nodiscard]] auto Create() -> std::expected<void, HostError> override {
            ++mutation_calls;
            return {};
        }
        [[nodiscard]] auto Update() -> std::expected<void, HostError> override {
            ++mutation_calls;
            return {};
        }
        [[nodiscard]] auto Exists() -> std::expected<bool, HostError> override {
            ++mutation_calls;
            return true;
        }
        [[nodiscard]] auto Remove() -> std::expected<void, HostError> override {
            ++mutation_calls;
            return {};
        }
    };

    PermissiveStreamBackend permissive;
    REQUIRE(worker.Call(CallTarget{.module = "stream_mod", .entry = "probe_stream_guards"}, ValueList{}, permissive).has_value());
    CHECK(permissive.mutation_calls == 0U);
    CHECK(permissive.record_read_calls == 0U);
    REQUIRE(permissive.outputs.size() == 1U);
    const ValueMap* perm_report = permissive.outputs.front().AsMap();
    REQUIRE(perm_report != nullptr);
    for (const std::string_view key : expected_guard_keys) {
        REQUIRE(perm_report->FindString(key) != nullptr);
        CHECK(*perm_report->FindString(key) == Value::Bool(true));
    }

    // 7. WAT probes: EOS latching (repeated stream_read after EOS does not re-call backend),
    // failed-read cursor invalidation, repeated undersized probes, abandoned pending value across slot reuse,
    // and malformed stream_write rejection.
    const std::string_view stream_edge_wat = R"wat(
        (module
          (import "host" "stream_read" (func $stream_read (param i32 i32 i32) (result i64)))
          (import "host" "stream_write" (func $stream_write (param i32 i32) (result i32)))
          (import "host" "rec_gen" (func $rec_gen (result i32)))
          (import "host" "result_set" (func $result_set (param i32 i32) (result i32)))
          (memory (export "memory") 1)
          (func (export "_initialize"))
          (func (export "abi_version") (result i32) (i32.const 1))
          (func (export "alloc") (param i32 i32) (result i32) (i32.const 2048))
          (func (export "dealloc") (param i32))
          (func (export "eos_latch_and_bad_write") (param i32 i32) (result i32)
            ;; Consume 1 record -> EOS -> call stream_read 2 more times after EOS and verify kind==0 (kEnd), len==0.
            (if (i64.ne (call $stream_read (i32.const 0) (i32.const 16) (i32.const 64)) (i64.const 0))
              (then (return (i32.const 5))))
            (if (i32.ne (i32.load8_u (i32.const 0)) (i32.const 1))
              (then (return (i32.const 5))))
            (if (i64.ne (call $stream_read (i32.const 0) (i32.const 16) (i32.const 64)) (i64.const 0))
              (then (return (i32.const 5))))
            (if (i32.ne (i32.load8_u (i32.const 0)) (i32.const 0))
              (then (return (i32.const 5))))
            (i32.store8 (i32.const 0) (i32.const 99))
            (if (i64.ne (call $stream_read (i32.const 0) (i32.const 16) (i32.const 64)) (i64.const 0))
              (then (return (i32.const 5))))
            (if (i32.ne (i32.load8_u (i32.const 0)) (i32.const 0))
              (then (return (i32.const 5))))
            (i32.store8 (i32.const 0) (i32.const 99))
            (if (i64.ne (call $stream_read (i32.const 0) (i32.const 16) (i32.const 64)) (i64.const 0))
              (then (return (i32.const 5))))
            (if (i32.ne (i32.load8_u (i32.const 0)) (i32.const 0))
              (then (return (i32.const 5))))
            ;; rec_gen after EOS must return kNotFound (-2).
            (if (i32.ne (call $rec_gen) (i32.const -2))
              (then (return (i32.const 5))))
            ;; Malformed wire tag 0xFF written via stream_write must return kInvalidArgument (-3).
            (i32.store8 (i32.const 32) (i32.const 255))
            (if (i32.ne (call $stream_write (i32.const 32) (i32.const 1)) (i32.const -3))
              (then (return (i32.const 5))))
            (i32.store8 (i32.const 0) (i32.const 0))
            (drop (call $result_set (i32.const 0) (i32.const 1)))
            (i32.const 0)
          )
          (func (export "fail_read_clears_cursor") (param i32 i32) (result i32)
            ;; First read yields record -> rec_gen succeeds (1).
            (drop (call $stream_read (i32.const 0) (i32.const 16) (i32.const 64)))
            (if (i32.ne (call $rec_gen) (i32.const 1))
              (then (return (i32.const 5))))
            ;; Second read fails (-9 storage error) -> rec_gen must now return kNotFound (-2).
            (if (i64.ne (call $stream_read (i32.const 0) (i32.const 16) (i32.const 64)) (i64.const -9))
              (then (return (i32.const 5))))
            (if (i32.ne (call $rec_gen) (i32.const -2))
              (then (return (i32.const 5))))
            (i32.store8 (i32.const 0) (i32.const 0))
            (drop (call $result_set (i32.const 0) (i32.const 1)))
            (i32.const 0)
          )
          (func (export "undersized_probe_abandon") (param i32 i32) (result i32)
            ;; Two undersized probes (cap=1, cap=2) on a 9-byte int64 value leave pending_stream_value populated,
            ;; then return cleanly so ServicesBindGuard must clear pending state before next call on same warm slot.
            (if (i64.ne (call $stream_read (i32.const 0) (i32.const 16) (i32.const 1)) (i64.const 9))
              (then (return (i32.const 5))))
            (if (i64.ne (call $stream_read (i32.const 0) (i32.const 16) (i32.const 2)) (i64.const 9))
              (then (return (i32.const 5))))
            (i32.store8 (i32.const 0) (i32.const 0))
            (drop (call $result_set (i32.const 0) (i32.const 1)))
            (i32.const 0)
          )
          (func (export "read_one_value") (param i32 i32) (result i32)
            (local $len i64)
            (local.set $len (call $stream_read (i32.const 0) (i32.const 16) (i32.const 64)))
            (if (i64.le_s (local.get $len) (i64.const 0))
              (then (return (i32.const 5))))
            (drop (call $stream_write (i32.const 16) (i32.wrap_i64 (local.get $len))))
            (i32.store8 (i32.const 0) (i32.const 0))
            (drop (call $result_set (i32.const 0) (i32.const 1)))
            (i32.const 0)
          )
        )
    )wat";
    REQUIRE(runtime->PublishWat("stream_edge", WatSource{.text = stream_edge_wat}, ModuleContract::DiscoverAll()).has_value());

    PermissiveStreamBackend eos_backend;
    eos_backend.records_left = 1U;
    REQUIRE(worker.Call(CallTarget{.module = "stream_edge", .entry = "eos_latch_and_bad_write"}, ValueList{}, eos_backend).has_value());
    CHECK(eos_backend.read_calls == 2U);  // 1 record + 1 EOS; the 2 extra reads were latched without calling backend.

    PermissiveStreamBackend fail_second;
    fail_second.records_left = 2U;
    fail_second.fail_on_read_call = 2U;
    REQUIRE(worker.Call(CallTarget{.module = "stream_edge", .entry = "fail_read_clears_cursor"}, ValueList{}, fail_second).has_value());

    // Abandoned pending_stream_value is cleared before the next call reuses the warm slot.
    constexpr std::int64_t sentinel_val = 99;
    PermissiveStreamBackend abandon_backend;
    abandon_backend.scope = StreamScope::kClient;
    abandon_backend.value_items.push_back(Value::Int64(sentinel_val));
    REQUIRE(worker.Call(CallTarget{.module = "stream_edge", .entry = "undersized_probe_abandon"}, ValueList{}, abandon_backend).has_value());
    CHECK(abandon_backend.read_calls == 1U);

    constexpr std::int64_t next_call_val = 1234;
    PermissiveStreamBackend next_backend;
    next_backend.scope = StreamScope::kClient;
    next_backend.value_items.push_back(Value::Int64(next_call_val));
    REQUIRE(worker.Call(CallTarget{.module = "stream_edge", .entry = "read_one_value"}, ValueList{}, next_backend).has_value());
    REQUIRE(next_backend.outputs.size() == 1U);
    CHECK(next_backend.outputs.front() == Value::Int64(next_call_val));

    const auto read_slot_calls = [&](PermissiveStreamBackend& backend) -> std::int64_t {
        REQUIRE(backend.outputs.size() == 1U);
        const ValueMap* map = backend.outputs.front().AsMap();
        REQUIRE(map != nullptr);
        const Value* calls_val = map->FindString("calls");
        REQUIRE(calls_val != nullptr);
        const std::int64_t* num = calls_val->AsInt64();
        REQUIRE(num != nullptr);
        return *num;
    };

    // Prime warm slot counter (1 -> 2), then verify throwing callback and guest trap both evict the slot (resetting counter to 1).
    PermissiveStreamBackend slot_before;
    slot_before.records_left = 1U;
    REQUIRE(worker.Call(CallTarget{.module = "stream_mod", .entry = "stream_slot_counter"}, ValueList{}, slot_before).has_value());
    CHECK(read_slot_calls(slot_before) == 1);

    PermissiveStreamBackend slot_reuse;
    slot_reuse.records_left = 1U;
    REQUIRE(worker.Call(CallTarget{.module = "stream_mod", .entry = "stream_slot_counter"}, ValueList{}, slot_reuse).has_value());
    CHECK(read_slot_calls(slot_reuse) == 2);

    PermissiveStreamBackend throwing_backend;
    throwing_backend.throw_on_read = true;
    const auto throw_res = worker.Call(CallTarget{.module = "stream_mod", .entry = "echo_values"}, ValueList{}, throwing_backend);
    REQUIRE(!throw_res.has_value());
    CHECK(throw_res.error().kind == PluginCallErrorKind::kTrap);

    PermissiveStreamBackend slot_after_throw;
    slot_after_throw.records_left = 1U;
    REQUIRE(worker.Call(CallTarget{.module = "stream_mod", .entry = "stream_slot_counter"}, ValueList{}, slot_after_throw).has_value());
    CHECK(read_slot_calls(slot_after_throw) == 1);

    PermissiveStreamBackend trap_backend;
    trap_backend.records_left = 1U;
    const auto trap_res = worker.Call(CallTarget{.module = "stream_mod", .entry = "stream_trap"}, ValueList{}, trap_backend);
    REQUIRE(!trap_res.has_value());
    CHECK(trap_res.error().kind == PluginCallErrorKind::kTrap);

    PermissiveStreamBackend slot_after_trap;
    slot_after_trap.records_left = 1U;
    REQUIRE(worker.Call(CallTarget{.module = "stream_mod", .entry = "stream_slot_counter"}, ValueList{}, slot_after_trap).has_value());
    CHECK(read_slot_calls(slot_after_trap) == 1);

    // Signed overflow boundary in sum_bin returns kDomainError cleanly without UB.
    PermissiveStreamBackend overflow_stream;
    overflow_stream.scope = StreamScope::kClient;
    overflow_stream.value_items.push_back(Value::Int64(std::numeric_limits<std::int64_t>::max()));
    overflow_stream.value_items.push_back(Value::Int64(1));
    const auto ovf_res = worker.Call(CallTarget{.module = "stream_mod", .entry = "sum_bin"}, ValueList{}, overflow_stream);
    REQUIRE(!ovf_res.has_value());
    CHECK(ovf_res.error().kind == PluginCallErrorKind::kGuestError);
    CHECK(ovf_res.error().status == PluginStatus::kDomainError);

    // Concurrent cancellation via DeadlineExpired() preempts a pure CPU-bound spin well before a long timeout
    // and evicts the previously warm slot (verified by priming slot counter > 1 and checking reset to 1).
    PermissiveStreamBackend prime_before_cancel;
    prime_before_cancel.records_left = 1U;
    REQUIRE(worker.Call(CallTarget{.module = "stream_mod", .entry = "stream_slot_counter"}, ValueList{}, prime_before_cancel).has_value());
    CHECK(read_slot_calls(prime_before_cancel) == 2);

    class CancellableStreamBackend final : public HostServices, public StreamServices {
       public:
        std::atomic<bool> cancelled{false};
        std::mutex mu;
        std::condition_variable_any cv;
        bool started = false;

        auto Log(LogLevel /*level*/, std::string_view message) -> void override {
            if (message == "stream_spin_start") {
                {
                    const std::scoped_lock lock{mu};
                    started = true;
                }
                cv.notify_all();
            }
        }
        [[nodiscard]] auto Stream() noexcept -> StreamServices* override { return this; }
        [[nodiscard]] auto Scope() const noexcept -> StreamScope override { return StreamScope::kServer; }
        [[nodiscard]] auto DeadlineExpired() const noexcept -> bool override { return cancelled.load(std::memory_order::acquire); }
        [[nodiscard]] auto Read() -> std::expected<StreamItem, HostError> override { return StreamItem::End(); }
        [[nodiscard]] auto Write(const Value& /*value*/) -> std::expected<void, HostError> override { return {}; }
    };

    CancellableStreamBackend cancel_backend;
    constexpr auto long_timeout = std::chrono::seconds{10};
    constexpr auto max_cancel_elapsed = std::chrono::seconds{2};
    ValueList spin_args;
    spin_args.PushBack(Value::Int64(kHugeSpinIterations));

    std::jthread canceller([&cancel_backend](const std::stop_token& st) -> void {
        std::unique_lock lock{cancel_backend.mu};
        if (cancel_backend.cv.wait(lock, st, [&cancel_backend] -> bool { return cancel_backend.started; })) {
            cancel_backend.cancelled.store(true, std::memory_order::release);
        }
    });
    const auto start = std::chrono::steady_clock::now();
    const auto cancel_res = worker.Call(CallTarget{.module = "stream_mod", .entry = "stream_spin"}, spin_args, cancel_backend,
                                        CallOptions{.deadline = std::nullopt, .timeout = long_timeout});
    const auto elapsed = std::chrono::steady_clock::now() - start;
    canceller.request_stop();
    canceller.join();
    REQUIRE(!cancel_res.has_value());
    CHECK(cancel_res.error().kind == PluginCallErrorKind::kTimeout);
    CHECK(elapsed < max_cancel_elapsed);

    PermissiveStreamBackend slot_after_cancel;
    slot_after_cancel.records_left = 1U;
    REQUIRE(worker.Call(CallTarget{.module = "stream_mod", .entry = "stream_slot_counter"}, ValueList{}, slot_after_cancel).has_value());
    CHECK(read_slot_calls(slot_after_cancel) == 1);

    // Cancellation during guest scratch alloc and dealloc (CancelBindGuard) preempts CPU-bound allocators
    // while keeping host imports phase-trapped. Publish probes call alloc(1, 1) -> 512 and dealloc(512);
    // live calls request >= 4096 bytes.
    const std::string_view dealloc_cancel_wat = R"wat(
        (module
          (import "host" "result_set" (func $result_set (param i32 i32) (result i32)))
          (memory (export "memory") 1)
          (func (export "_initialize"))
          (func (export "abi_version") (result i32) (i32.const 1))
          (func (export "alloc") (param $sz i32) (param $align i32) (result i32)
            (if (i32.eq (local.get $sz) (i32.const 1))
              (then (return (i32.const 512))))
            (i32.const 1024)
          )
          (func (export "dealloc") (param $ptr i32)
            (if (i32.eq (local.get $ptr) (i32.const 1024))
              (then (loop (br 0))))
          )
          (func (export "noop") (param i32 i32) (result i32)
            (i32.store8 (i32.const 0) (i32.const 0))
            (drop (call $result_set (i32.const 0) (i32.const 1)))
            (i32.const 0)
          )
        )
    )wat";
    REQUIRE(runtime->PublishWat("dealloc_cancel", WatSource{.text = dealloc_cancel_wat}, ModuleContract::DiscoverAll()).has_value());

    const std::string_view alloc_cancel_wat = R"wat(
        (module
          (import "host" "result_set" (func $result_set (param i32 i32) (result i32)))
          (memory (export "memory") 1)
          (func (export "_initialize"))
          (func (export "abi_version") (result i32) (i32.const 1))
          (func (export "alloc") (param $sz i32) (param $align i32) (result i32)
            (if (i32.gt_u (local.get $sz) (i32.const 4096))
              (then (loop (br 0))))
            (i32.const 512)
          )
          (func (export "dealloc") (param $ptr i32))
          (func (export "noop") (param i32 i32) (result i32)
            (i32.store8 (i32.const 0) (i32.const 0))
            (drop (call $result_set (i32.const 0) (i32.const 1)))
            (i32.const 0)
          )
        )
    )wat";
    REQUIRE(runtime->PublishWat("alloc_cancel", WatSource{.text = alloc_cancel_wat}, ModuleContract::DiscoverAll()).has_value());

    const std::string_view alloc_import_trap_wat = R"wat(
        (module
          (import "host" "now_ms" (func $now_ms (result i64)))
          (import "host" "result_set" (func $result_set (param i32 i32) (result i32)))
          (memory (export "memory") 1)
          (func (export "_initialize"))
          (func (export "abi_version") (result i32) (i32.const 1))
          (func (export "alloc") (param $sz i32) (param $align i32) (result i32)
            (if (i32.gt_u (local.get $sz) (i32.const 4096))
              (then (drop (call $now_ms))))
            (i32.const 512)
          )
          (func (export "dealloc") (param $ptr i32))
          (func (export "noop") (param i32 i32) (result i32)
            (i32.store8 (i32.const 0) (i32.const 0))
            (drop (call $result_set (i32.const 0) (i32.const 1)))
            (i32.const 0)
          )
        )
    )wat";
    REQUIRE(runtime->PublishWat("alloc_import_trap", WatSource{.text = alloc_import_trap_wat}, ModuleContract::DiscoverAll()).has_value());

    constexpr auto cancel_after = std::chrono::milliseconds{30};

    // 1. First call with small_args allocates 4 KiB scratch (ptr=1024); second call with >4 KiB args spins in dealloc(1024) and is cancelled.
    ValueList small_args;
    small_args.PushBack(Value::Int64(1));
    CancellableStreamBackend dealloc_cancel_backend;
    REQUIRE(worker.Call(CallTarget{.module = "dealloc_cancel", .entry = "noop"}, small_args, dealloc_cancel_backend).has_value());

    constexpr std::size_t grow_args_bytes = 5'000U;
    ValueList big_args;
    big_args.PushBack(Value::String(std::string(grow_args_bytes, 'A')));

    std::jthread dealloc_canceller([&dealloc_cancel_backend, cancel_after] -> void {
        std::this_thread::sleep_for(cancel_after);
        dealloc_cancel_backend.cancelled.store(true, std::memory_order::release);
    });
    const auto d_start = std::chrono::steady_clock::now();
    const auto dealloc_res = worker.Call(CallTarget{.module = "dealloc_cancel", .entry = "noop"}, big_args, dealloc_cancel_backend,
                                         CallOptions{.deadline = std::nullopt, .timeout = long_timeout});
    const auto d_elapsed = std::chrono::steady_clock::now() - d_start;
    const bool dealloc_cancelled_before_return = dealloc_cancel_backend.cancelled.load(std::memory_order::acquire);
    dealloc_canceller.join();
    REQUIRE(!dealloc_res.has_value());
    CHECK(dealloc_cancelled_before_return);
    CHECK(dealloc_res.error().kind == PluginCallErrorKind::kTimeout);
    CHECK(dealloc_res.error().message == "dealloc timed out");
    CHECK(d_elapsed < max_cancel_elapsed);

    // 2. Call spinning inside scratch alloc(>4096) is also preempted by asynchronous cancellation.
    CancellableStreamBackend alloc_cancel_backend;
    std::jthread alloc_canceller([&alloc_cancel_backend, cancel_after] -> void {
        std::this_thread::sleep_for(cancel_after);
        alloc_cancel_backend.cancelled.store(true, std::memory_order::release);
    });
    const auto a_start = std::chrono::steady_clock::now();
    const auto alloc_res = worker.Call(CallTarget{.module = "alloc_cancel", .entry = "noop"}, big_args, alloc_cancel_backend,
                                       CallOptions{.deadline = std::nullopt, .timeout = long_timeout});
    const auto a_elapsed = std::chrono::steady_clock::now() - a_start;
    const bool alloc_cancelled_before_return = alloc_cancel_backend.cancelled.load(std::memory_order::acquire);
    alloc_canceller.join();
    REQUIRE(!alloc_res.has_value());
    CHECK(alloc_cancelled_before_return);
    CHECK(alloc_res.error().kind == PluginCallErrorKind::kTimeout);
    CHECK(alloc_res.error().message == "alloc timed out");
    CHECK(a_elapsed < max_cancel_elapsed);

    // 3. Host import invoked during scratch alloc must still phase-trap even with CancelBindGuard active.
    CancellableStreamBackend trap_alloc_backend;
    const auto import_trap_res = worker.Call(CallTarget{.module = "alloc_import_trap", .entry = "noop"}, big_args, trap_alloc_backend);
    REQUIRE(!import_trap_res.has_value());
    CHECK(import_trap_res.error().kind == PluginCallErrorKind::kTrap);
}

TEST_CASE("Host random_u64 delivers CSPRNG entropy, custom providers, and bounds validation", "[mod_wasm][runtime][random]") {
    const std::string_view random_wat = R"wat(
        (module
          (import "host" "log" (func $log (param i32 i32 i32)))
          (import "host" "random_u64" (func $random_u64 (param i32) (result i32)))
          (import "host" "result_set" (func $result_set (param i32 i32) (result i32)))
          (memory (export "memory") 1)
          (data (i32.const 512) "ok_timeout_untouched")
          (data (i32.const 544) "bad_rc_or_modified")
          (func (export "_initialize"))
          (func (export "abi_version") (result i32) (i32.const 1))
          (func (export "alloc") (param i32 i32) (result i32) (i32.const 1024))
          (func (export "dealloc") (param i32))
          (func (export "draw") (param i32 i32) (result i32)
            (local $rc i32)
            (local.set $rc (call $random_u64 (i32.const 128)))
            (if (i32.ne (local.get $rc) (i32.const 0))
              (then
                (i32.store8 (i32.const 0) (i32.const 1))
                (i64.store align=1 (i32.const 1) (i64.extend_i32_s (local.get $rc)))
                (drop (call $result_set (i32.const 0) (i32.const 9)))
                (return (i32.const 0))))
            (i32.store8 (i32.const 0) (i32.const 5))
            (i32.store align=1 (i32.const 1) (i32.const 8))
            (i64.store align=1 (i32.const 5) (i64.load (i32.const 128)))
            (drop (call $result_set (i32.const 0) (i32.const 13)))
            (i32.const 0)
          )
          (func (export "oob") (param i32 i32) (result i32)
            (local $rc i32)
            (local.set $rc (call $random_u64 (i32.const 65532)))
            (i32.store8 (i32.const 0) (i32.const 1))
            (i64.store align=1 (i32.const 1) (i64.extend_i32_s (local.get $rc)))
            (drop (call $result_set (i32.const 0) (i32.const 9)))
            (i32.const 0)
          )
          (func (export "timeout_probe") (param i32 i32) (result i32)
            (local $rc i32)
            (i64.store (i32.const 256) (i64.const -6510615555426900571))
            (local.set $rc (call $random_u64 (i32.const 256)))
            (if (i32.and
                  (i32.eq (local.get $rc) (i32.const -8))
                  (i64.eq (i64.load (i32.const 256)) (i64.const -6510615555426900571)))
              (then (call $log (i32.const 1) (i32.const 512) (i32.const 20)))
              (else (call $log (i32.const 1) (i32.const 544) (i32.const 18))))
            (i32.const 0)
          )
        )
    )wat";

    auto runtime = PluginRuntime::Create();
    REQUIRE(runtime.has_value());
    REQUIRE((*runtime)->PublishWat("random_mod", WatSource{.text = random_wat}, ModuleContract::DiscoverAll()).has_value());

    auto worker = PluginWorker::Create(*runtime);
    REQUIRE(worker.has_value());

    aerospike::wasm::SessionState session;
    const ValueList empty_args;
    const auto first = worker->Call(CallTarget{.module = "random_mod", .entry = "draw"}, empty_args, session);
    const auto second = worker->Call(CallTarget{.module = "random_mod", .entry = "draw"}, empty_args, session);
    REQUIRE(first.has_value());
    REQUIRE(second.has_value());
    REQUIRE(first->AsBlob() != nullptr);
    REQUIRE(second->AsBlob() != nullptr);
    CHECK(first->AsBlob()->size() == sizeof(std::uint64_t));
    CHECK(*first->AsBlob() != *second->AsBlob());

    static constexpr std::uint64_t kInjectedEntropy = 0x1122'3344'5566'7788ULL;
    session.SetRandomU64([] -> std::expected<std::uint64_t, HostError> { return kInjectedEntropy; });
    const auto injected = worker->Call(CallTarget{.module = "random_mod", .entry = "draw"}, empty_args, session);
    REQUIRE(injected.has_value());
    REQUIRE(injected->AsBlob() != nullptr);
    REQUIRE(injected->AsBlob()->size() == sizeof(std::uint64_t));
    std::uint64_t decoded = 0ULL;
    std::memcpy(&decoded, injected->AsBlob()->data(), sizeof(decoded));
    CHECK(decoded == kInjectedEntropy);

    session.SetRandomU64([] -> std::expected<std::uint64_t, HostError> { return std::unexpected(HostError::kInternal); });
    const auto failed = worker->Call(CallTarget{.module = "random_mod", .entry = "draw"}, empty_args, session);
    REQUIRE(failed.has_value());
    REQUIRE(failed->AsInt64() != nullptr);
    CHECK(*failed->AsInt64() == static_cast<std::int64_t>(aerospike::wasm::ToWireCode(HostError::kInternal)));

    const auto oob = worker->Call(CallTarget{.module = "random_mod", .entry = "oob"}, empty_args, session);
    REQUIRE(oob.has_value());
    REQUIRE(oob->AsInt64() != nullptr);
    CHECK(*oob->AsInt64() == static_cast<std::int64_t>(aerospike::wasm::ToWireCode(HostError::kInvalidArgument)));

    // Post-provider deadline expiry must return kTimeout immediately without writing guest memory.
    constexpr auto short_timeout = std::chrono::milliseconds{20};
    constexpr auto slow_provider_sleep = std::chrono::milliseconds{40};
    session.ClearLogs();
    session.SetRandomU64([slow_provider_sleep] -> std::expected<std::uint64_t, HostError> {
        std::this_thread::sleep_for(slow_provider_sleep);
        return kInjectedEntropy;
    });
    const auto timed_out = worker->Call(CallTarget{.module = "random_mod", .entry = "timeout_probe"}, empty_args, session,
                                        CallOptions{.deadline = std::nullopt, .timeout = short_timeout});
    REQUIRE(!timed_out.has_value());
    CHECK(timed_out.error().kind == PluginCallErrorKind::kTimeout);
    REQUIRE(session.Logs().size() == 1U);
    CHECK(session.Logs().front().message == "ok_timeout_untouched");
}
