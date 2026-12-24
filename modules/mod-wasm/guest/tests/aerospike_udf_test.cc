#include "aerospike_udf.h"

#include <algorithm>
#include <catch2/catch_test_macros.hpp>
#include <cstddef>
#include <cstdint>
#include <expected>
#include <functional>
#include <map>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "host_abi.h"
#include "plugin_abi.h"
#include "plugin_entry.h"
#include "wire_value.h"

namespace {

namespace sdk = aerospike::wasm::sdk;

using aerospike::wasm::Decode;
using aerospike::wasm::Encode;
using aerospike::wasm::EncodedValueBuffer;
using aerospike::wasm::HostError;
using aerospike::wasm::LogLevel;
using aerospike::wasm::PluginResult;
using aerospike::wasm::PluginStatus;
using aerospike::wasm::RecordHostBridge;
using aerospike::wasm::ToWireCode;
using aerospike::wasm::Value;
using aerospike::wasm::ValueList;
using aerospike::wasm::ValueMap;

constexpr std::int64_t kSampleInt = 42;
constexpr double kSampleFloat = 3.5;
constexpr std::int64_t kSampleNowMs = 1'700'000'123'456LL;
constexpr std::uint16_t kSampleGen = 5U;
constexpr std::uint32_t kSampleTtl = 900U;
constexpr std::uint32_t kSampleSize = 128U;
constexpr std::uint64_t kSampleLutMs = 1'700'000'100'000ULL;
constexpr std::uint64_t kSampleRandom = 0x0123'4567'89AB'CDEFULL;

class MockRecordHost {
   public:
    auto Log(LogLevel level, std::string_view message) noexcept -> void { logs.emplace_back(level, std::string{message}); }

    [[nodiscard]] static auto NowMs() noexcept -> std::expected<std::int64_t, HostError> { return kSampleNowMs; }

    [[nodiscard]] static auto RandomU64() noexcept -> std::expected<std::uint64_t, HostError> { return kSampleRandom; }

    [[nodiscard]] auto SetResultRaw(std::span<const std::byte> payload) noexcept -> std::expected<void, HostError> {
        result_bytes.assign(payload.begin(), payload.end());
        return {};
    }

    [[nodiscard]] auto SetError(std::string_view message) noexcept -> std::expected<void, HostError> {
        last_error.assign(message);
        return {};
    }

    [[nodiscard]] auto RecGetBinRaw(std::string_view bin_name, std::span<std::byte> dst) const noexcept -> std::int64_t {
        const auto it = bins.find(bin_name);
        if (it == bins.end()) {
            return ToWireCode(HostError::kNotFound);
        }
        return CopyProbe(it->second, dst);
    }

    [[nodiscard]] auto RecSetBinRaw(std::string_view bin_name, std::span<const std::byte> payload) noexcept
        -> std::expected<void, HostError> {
        bins.insert_or_assign(std::string{bin_name}, std::vector<std::byte>{payload.begin(), payload.end()});
        return {};
    }

    [[nodiscard]] auto RecRemoveBin(std::string_view bin_name) noexcept -> std::expected<void, HostError> {
        if (const auto it = bins.find(bin_name); it != bins.end()) {
            bins.erase(it);
        }
        return {};
    }

    [[nodiscard]] auto RecNumBins() const noexcept -> std::expected<std::uint16_t, HostError> {
        return static_cast<std::uint16_t>(bins.size());
    }

    [[nodiscard]] auto RecBinNamesRaw(std::span<std::byte> dst) const noexcept -> std::int64_t {
        ValueList names;
        for (const auto& [name, _] : bins) {
            names.PushBack(Value::String(name));
        }
        EncodedValueBuffer encoded;
        if (!Encode(names, encoded).has_value()) {
            return ToWireCode(HostError::kInternal);
        }
        return CopyProbe(encoded.Bytes(), dst);
    }

    [[nodiscard]] auto RecKeyRaw(std::span<std::byte> dst) const noexcept -> std::int64_t {
        if (key_bytes.empty()) {
            return ToWireCode(HostError::kNotFound);
        }
        return CopyProbe(key_bytes, dst);
    }

    [[nodiscard]] auto RecDigestRaw(std::span<std::byte> dst) const noexcept -> std::int64_t { return CopyProbe(digest_bytes, dst); }

    [[nodiscard]] auto RecSetNameRaw(std::span<std::byte> dst) const noexcept -> std::int64_t {
        if (set_name.empty()) {
            return ToWireCode(HostError::kNotFound);
        }
        return CopyProbe(std::as_bytes(std::span<const char>{set_name.data(), set_name.size()}), dst);
    }

    [[nodiscard]] static auto RecGen() noexcept -> std::expected<std::uint16_t, HostError> { return kSampleGen; }
    [[nodiscard]] auto RecTtl() const noexcept -> std::expected<std::uint32_t, HostError> { return ttl; }

    [[nodiscard]] auto RecSetTtl(std::uint32_t next_ttl) noexcept -> std::expected<void, HostError> {
        ttl = next_ttl;
        return {};
    }

    [[nodiscard]] auto RecDropKey() noexcept -> std::expected<void, HostError> {
        key_bytes.clear();
        return {};
    }

    [[nodiscard]] static auto RecLastUpdateTimeMs() noexcept -> std::expected<std::uint64_t, HostError> { return kSampleLutMs; }
    [[nodiscard]] static auto RecSize() noexcept -> std::expected<std::uint32_t, HostError> { return kSampleSize; }

    [[nodiscard]] auto AerospikeCreate() noexcept -> std::expected<void, HostError> {
        ++create_calls;
        exists = true;
        return {};
    }

    [[nodiscard]] auto AerospikeUpdate() noexcept -> std::expected<void, HostError> {
        ++update_calls;
        if (!exists) {
            return std::unexpected(HostError::kStorageError);
        }
        return {};
    }

    [[nodiscard]] auto AerospikeExists() const noexcept -> std::expected<bool, HostError> { return exists; }

    [[nodiscard]] auto AerospikeRemove() noexcept -> std::expected<void, HostError> {
        ++remove_calls;
        exists = false;
        return {};
    }

    std::map<std::string, std::vector<std::byte>, std::less<>> bins;
    std::vector<std::byte> key_bytes;
    sdk::Digest digest_bytes{};
    std::string set_name;
    std::uint32_t ttl = kSampleTtl;
    bool exists = false;
    int create_calls = 0;
    int update_calls = 0;
    int remove_calls = 0;
    std::vector<std::pair<LogLevel, std::string>> logs;
    std::vector<std::byte> result_bytes;
    std::string last_error;

   private:
    [[nodiscard]] static auto CopyProbe(std::span<const std::byte> src, std::span<std::byte> dst) noexcept -> std::int64_t {
        if (src.size() <= dst.size()) {
            std::ranges::copy(src, dst.begin());
        }
        return static_cast<std::int64_t>(src.size());
    }
};

static_assert(RecordHostBridge<MockRecordHost>);

class MockStreamHost final : public MockRecordHost {
   public:
    aerospike::wasm::StreamScope scope = aerospike::wasm::StreamScope::kClient;
    std::vector<std::vector<std::byte>> encoded_values;
    std::size_t read_cursor = 0U;
    std::optional<std::vector<std::byte>> pending;
    std::vector<Value> written;
    bool force_invalid_kind = false;

    [[nodiscard]] auto StreamScope() const noexcept -> std::expected<aerospike::wasm::StreamScope, HostError> { return scope; }

    [[nodiscard]] auto StreamReadRaw(std::uint8_t& out_kind, std::span<std::byte> dst) noexcept -> std::int64_t {
        constexpr std::uint8_t invalid_kind = 99U;
        if (force_invalid_kind) {
            out_kind = invalid_kind;
            return 0;
        }
        if (pending.has_value()) {
            out_kind = aerospike::wasm::ToWireCode(aerospike::wasm::StreamItemKind::kValue);
            const std::size_t size = pending->size();
            if (size <= dst.size()) {
                std::ranges::copy(*pending, dst.begin());
                pending.reset();
            }
            return static_cast<std::int64_t>(size);
        }
        if (read_cursor >= encoded_values.size()) {
            out_kind = aerospike::wasm::ToWireCode(aerospike::wasm::StreamItemKind::kEnd);
            return 0;
        }
        std::vector<std::byte> next = encoded_values.at(read_cursor++);
        out_kind = aerospike::wasm::ToWireCode(aerospike::wasm::StreamItemKind::kValue);
        const std::size_t size = next.size();
        if (size <= dst.size()) {
            std::ranges::copy(next, dst.begin());
        } else {
            pending = std::move(next);
        }
        return static_cast<std::int64_t>(size);
    }

    [[nodiscard]] auto StreamWriteRaw(std::span<const std::byte> payload) noexcept -> std::expected<void, HostError> {
        auto decoded = Decode(payload);
        if (!decoded.has_value()) {
            return std::unexpected(HostError::kInvalidArgument);
        }
        written.push_back(std::move(*decoded));
        return {};
    }
};

static_assert(aerospike::wasm::RecordStreamHostBridge<MockStreamHost>);

}  // namespace

TEST_CASE("ArgsView validates argument counts and extracts all wire types", "[sdk]") {
    ValueList args;
    args.PushBack(Value::Int64(kSampleInt));
    args.PushBack(Value::Float64(kSampleFloat));
    args.PushBack(Value::Bool(true));
    args.PushBack(Value::String("hello"));
    constexpr std::byte blob_byte_0{0x0A};
    constexpr std::byte blob_byte_1{0x0B};
    args.PushBack(Value::Blob({blob_byte_0, blob_byte_1}));
    args.PushBack(Value::GeoJson(R"({"type":"Point","coordinates":[0,0]})"));
    args.PushBack(Value::TypedBlob(sdk::kBytesSubtypeHll, {std::byte{0x01}}));

    ValueList nested_list;
    nested_list.PushBack(Value::Int64(1));
    args.PushBack(Value::List(std::move(nested_list)));

    ValueMap nested_map;
    nested_map.EmplaceBack(Value::String("k"), Value::Int64(2));
    args.PushBack(Value::Map(std::move(nested_map)));

    const sdk::ArgsView view{args};
    constexpr std::size_t expected_count = 9U;
    CHECK(view.Size() == expected_count);
    CHECK(!view.Empty());
    CHECK(view.RequireCount(expected_count).has_value());
    CHECK(!view.RequireCount(1U).has_value());
    CHECK(view.RequireMinCount(expected_count).has_value());
    CHECK(!view.RequireMinCount(expected_count + 1U).has_value());

    CHECK(view.RequireInt64(0U) == kSampleInt);
    CHECK(view.RequireFloat64(1U) == kSampleFloat);
    CHECK(view.RequireBool(2U) == true);
    CHECK(view.RequireString(3U) == "hello");

    const auto blob = view.RequireBlob(4U);
    REQUIRE(blob.has_value());
    CHECK(blob->size() == 2U);

    CHECK(view.RequireGeoJson(5U) == R"({"type":"Point","coordinates":[0,0]})");

    const auto typed_blob = view.RequireTypedBlob(6U);
    REQUIRE(typed_blob.has_value());
    CHECK((*typed_blob)->subtype == sdk::kBytesSubtypeHll);

    const auto list = view.RequireList(7U);
    REQUIRE(list.has_value());
    CHECK((*list)->Size() == 1U);

    const auto map = view.RequireMap(8U);
    REQUIRE(map.has_value());
    CHECK((*map)->Size() == 1U);

    CHECK(view.AtOrNull(expected_count) == nullptr);
    const auto wrong_type = view.RequireInt64(3U);
    REQUIRE(!wrong_type.has_value());
    CHECK(wrong_type.error().status == PluginStatus::kInvalidArgs);
    CHECK(wrong_type.error().message == "argument 3 must be an integer");

    const auto missing_arg = view.RequireString(expected_count);
    REQUIRE(!missing_arg.has_value());
    CHECK(missing_arg.error().message == "missing argument 9");
}

TEST_CASE("BasicContext, BasicRecord, and DispatchRecordUdf manage lifecycle and optional metadata", "[sdk]") {
    MockRecordHost host;
    constexpr std::byte digest_byte{0x7E};
    host.digest_bytes.fill(digest_byte);

    ValueList args;
    args.PushBack(Value::String("counter"));
    args.PushBack(Value::Int64(kSampleInt));
    EncodedValueBuffer encoded_args;
    REQUIRE(Encode(args, encoded_args).has_value());

    const PluginStatus first_status = sdk::DispatchRecordUdf(
        host, encoded_args.Bytes(), [](const sdk::BasicContext<MockRecordHost>& ctx, sdk::ArgsView in) -> PluginResult {
            if (const auto count_ok = in.RequireCount(2U); !count_ok.has_value()) {
                return std::unexpected(count_ok.error());
            }
            const auto bin = in.RequireString(0U);
            const auto delta = in.RequireInt64(1U);
            if (!bin.has_value()) {
                return std::unexpected(bin.error());
            }
            if (!delta.has_value()) {
                return std::unexpected(delta.error());
            }

            const auto rec = ctx.Record();
            const auto current = rec.TryGetBin(*bin);
            if (!current.has_value()) {
                return sdk::HostFailure("get_bin", current.error());
            }
            const std::int64_t base = (current->has_value() && (*current)->AsInt64() != nullptr) ? *(*current)->AsInt64() : 0;
            const std::int64_t next = base + *delta;

            if (const auto set_ok = rec.SetBin(*bin, Value::Int64(next)); !set_ok.has_value()) {
                return sdk::HostFailure("set_bin", set_ok.error());
            }
            if (const auto upsert_ok = rec.Upsert(); !upsert_ok.has_value()) {
                return sdk::HostFailure("upsert", upsert_ok.error());
            }
            ctx.LogInfo("upserted");
            return Value::Int64(next);
        });

    REQUIRE(first_status == PluginStatus::kOk);
    CHECK(host.create_calls == 1);
    CHECK(host.update_calls == 0);
    REQUIRE(host.logs.size() == 1U);
    CHECK(host.logs.front().first == LogLevel::kInfo);
    const auto first_out = Decode(host.result_bytes);
    REQUIRE(first_out.has_value());
    CHECK(*first_out == Value::Int64(kSampleInt));

    // Second invocation sees existing record and updates instead of creating.
    const PluginStatus second_status = sdk::DispatchRecordUdf(
        host, encoded_args.Bytes(), [](const sdk::BasicContext<MockRecordHost>& ctx, sdk::ArgsView in) -> PluginResult {
            const auto bin = in.RequireString(0U);
            const auto delta = in.RequireInt64(1U);
            REQUIRE(bin.has_value());
            REQUIRE(delta.has_value());
            const auto rec = ctx.Record();
            const auto current = rec.TryGetBin(*bin);
            REQUIRE(current.has_value());
            REQUIRE(current->has_value());
            const std::int64_t* base = (*current)->AsInt64();
            REQUIRE(base != nullptr);
            const std::int64_t next = *base + *delta;
            REQUIRE(rec.SetBin(*bin, Value::Int64(next)).has_value());
            REQUIRE(rec.Upsert().has_value());

            CHECK(rec.TryKey().value() == std::nullopt);
            CHECK(rec.TrySetName().value() == std::nullopt);
            CHECK(rec.Generation() == kSampleGen);
            CHECK(rec.Ttl() == kSampleTtl);
            CHECK(rec.Size() == kSampleSize);
            CHECK(rec.LastUpdateTimeMs() == kSampleLutMs);
            CHECK(ctx.NowMs() == kSampleNowMs);
            return Value::Int64(next);
        });

    REQUIRE(second_status == PluginStatus::kOk);
    CHECK(host.create_calls == 1);
    CHECK(host.update_calls == 1);
    const auto second_out = Decode(host.result_bytes);
    REQUIRE(second_out.has_value());
    CHECK(*second_out == Value::Int64(kSampleInt * 2));

    // Args-only overload works without taking BasicContext.
    const PluginStatus args_only_status = sdk::DispatchRecordUdf(
        host, encoded_args.Bytes(), [](sdk::ArgsView in) -> PluginResult { return Value::Int64(static_cast<std::int64_t>(in.Size())); });
    REQUIRE(args_only_status == PluginStatus::kOk);
    const auto args_only_out = Decode(host.result_bytes);
    REQUIRE(args_only_out.has_value());
    CHECK(*args_only_out == Value::Int64(2));
}

TEST_CASE("BasicStream, BasicReadOnlyRecord, and DispatchStreamUdf handle record and probed value streams", "[sdk][stream]") {
    MockStreamHost host;
    constexpr std::size_t large_payload_len = 1'024U;
    const std::string large_text(large_payload_len, 'Z');
    constexpr std::int64_t first_num = 7;
    constexpr std::int64_t last_num = 9;
    for (const Value& item : {Value::Int64(first_num), Value::String(large_text), Value::Int64(last_num)}) {
        EncodedValueBuffer enc;
        REQUIRE(Encode(item, enc).has_value());
        host.encoded_values.emplace_back(enc.Bytes().begin(), enc.Bytes().end());
    }

    ValueList empty_args;
    EncodedValueBuffer encoded_args;
    REQUIRE(Encode(empty_args, encoded_args).has_value());

    const PluginStatus st =
        sdk::DispatchStreamUdf(host, encoded_args.Bytes(), [](const sdk::BasicStreamContext<MockStreamHost>& ctx) -> sdk::StreamResult {
            const auto scope = ctx.Stream().Scope();
            if (!scope.has_value() || *scope != sdk::StreamScope::kClient) {
                return sdk::DomainError("unexpected stream scope");
            }
            while (true) {
                auto next = ctx.Stream().Read();
                if (!next.has_value()) {
                    return sdk::HostFailure("stream_read", next.error());
                }
                if (next->IsEnd()) {
                    break;
                }
                const Value* val = next->ValuePtr();
                if (val == nullptr) {
                    return sdk::DomainError("expected value item");
                }
                if (const auto wr = ctx.Stream().Write(*val); !wr.has_value()) {
                    return sdk::HostFailure("stream_write", wr.error());
                }
            }
            return {};
        });

    REQUIRE(st == PluginStatus::kOk);
    REQUIRE(host.written.size() == 3U);
    CHECK(host.written.at(0U) == Value::Int64(first_num));
    CHECK(host.written.at(1U) == Value::String(large_text));
    CHECK(host.written.at(2U) == Value::Int64(last_num));
    const auto final_result = Decode(host.result_bytes);
    REQUIRE(final_result.has_value());
    CHECK(final_result->IsNull());

    // Invalid kind code from host maps to kInvalidResponse.
    host.force_invalid_kind = true;
    const auto bad_read = aerospike::wasm::StreamReadNext(host);
    REQUIRE(!bad_read.has_value());
    CHECK(bad_read.error() == HostError::kInvalidResponse);
}
