#include <algorithm>
#include <array>
#include <catch2/catch_test_macros.hpp>
#include <cstddef>
#include <cstdint>
#include <expected>
#include <functional>
#include <limits>
#include <map>
#include <new>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "host_abi.h"
#include "plugin_abi.h"
#include "plugin_entry.h"
#include "wasm_abi.h"
#include "wire_value.h"

namespace {

using aerospike::wasm::AbiError;
using aerospike::wasm::AllocateBuffer;
using aerospike::wasm::AllocateBytes;
using aerospike::wasm::DeallocateBytes;
using aerospike::wasm::Decode;
using aerospike::wasm::Encode;
using aerospike::wasm::EncodedValueBuffer;
using aerospike::wasm::HostError;
using aerospike::wasm::kMaxProbeRetries;
using aerospike::wasm::kRecordDigestBytes;
using aerospike::wasm::kStackProbeCapacity;
using aerospike::wasm::LogLevel;
using aerospike::wasm::MakeSpan;
using aerospike::wasm::PluginError;
using aerospike::wasm::PluginResult;
using aerospike::wasm::PluginStatus;
using aerospike::wasm::ReadProbedWith;
using aerospike::wasm::RecBinNames;
using aerospike::wasm::RecDigest;
using aerospike::wasm::RecGetBin;
using aerospike::wasm::RecKey;
using aerospike::wasm::RecSetBin;
using aerospike::wasm::RecSetName;
using aerospike::wasm::RecordHostBridge;
using aerospike::wasm::RunEntry;
using aerospike::wasm::ToWireCode;
using aerospike::wasm::ValidateBoolStatus;
using aerospike::wasm::ValidateHostStatus;
using aerospike::wasm::ValidateNowMsResponse;
using aerospike::wasm::ValidateProbeResponse;
using aerospike::wasm::ValidateU16Response;
using aerospike::wasm::ValidateU32Response;
using aerospike::wasm::ValidateU64Response;
using aerospike::wasm::Value;
using aerospike::wasm::ValueList;

constexpr std::int64_t kFakeNowMs = 1'700'000'000'000LL;
constexpr std::uint16_t kFakeGen = 7U;
constexpr std::uint32_t kFakeTtl = 3'600U;
constexpr std::uint32_t kFakeSize = 512U;
constexpr std::uint64_t kFakeLutMs = 1'700'000'001'000ULL;
constexpr std::size_t kLargePayloadBytes = kStackProbeCapacity + 128U;
constexpr std::uint64_t kFakeRandom = 0xFEDC'BA98'7654'3210ULL;

class FakeRecordHost {
   public:
    auto Log(LogLevel /*level*/, std::string_view message) noexcept -> void { logs.emplace_back(message); }

    [[nodiscard]] static auto NowMs() noexcept -> std::expected<std::int64_t, HostError> { return kFakeNowMs; }

    [[nodiscard]] static auto RandomU64() noexcept -> std::expected<std::uint64_t, HostError> { return kFakeRandom; }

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
        return CopyToProbe(it->second, dst);
    }

    [[nodiscard]] auto RecSetBinRaw(std::string_view bin_name, std::span<const std::byte> payload) noexcept
        -> std::expected<void, HostError> {
        bins.insert_or_assign(std::string{bin_name}, std::vector<std::byte>{payload.begin(), payload.end()});
        return {};
    }

    [[nodiscard]] auto RecRemoveBin(std::string_view bin_name) noexcept -> std::expected<void, HostError> {
        const auto it = bins.find(bin_name);
        if (it != bins.end()) {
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
        return CopyToProbe(encoded.Bytes(), dst);
    }

    [[nodiscard]] auto RecKeyRaw(std::span<std::byte> dst) const noexcept -> std::int64_t {
        if (key_bytes.empty()) {
            return ToWireCode(HostError::kNotFound);
        }
        return CopyToProbe(key_bytes, dst);
    }

    [[nodiscard]] auto RecDigestRaw(std::span<std::byte> dst) const noexcept -> std::int64_t { return CopyToProbe(digest_bytes, dst); }

    [[nodiscard]] auto RecSetNameRaw(std::span<std::byte> dst) const noexcept -> std::int64_t {
        if (set_name.empty()) {
            return ToWireCode(HostError::kNotFound);
        }
        return CopyToProbe(std::as_bytes(std::span<const char>{set_name.data(), set_name.size()}), dst);
    }

    [[nodiscard]] static auto RecGen() noexcept -> std::expected<std::uint16_t, HostError> { return kFakeGen; }
    [[nodiscard]] auto RecTtl() const noexcept -> std::expected<std::uint32_t, HostError> { return ttl; }

    [[nodiscard]] auto RecSetTtl(std::uint32_t next_ttl) noexcept -> std::expected<void, HostError> {
        ttl = next_ttl;
        return {};
    }

    [[nodiscard]] auto RecDropKey() noexcept -> std::expected<void, HostError> {
        key_bytes.clear();
        return {};
    }

    [[nodiscard]] static auto RecLastUpdateTimeMs() noexcept -> std::expected<std::uint64_t, HostError> { return kFakeLutMs; }
    [[nodiscard]] static auto RecSize() noexcept -> std::expected<std::uint32_t, HostError> { return kFakeSize; }
    [[nodiscard]] auto AerospikeCreate() noexcept -> std::expected<void, HostError> {
        exists = true;
        return {};
    }
    [[nodiscard]] auto AerospikeUpdate() const noexcept -> std::expected<void, HostError> {
        if (!exists) {
            return std::unexpected(HostError::kStorageError);
        }
        return {};
    }
    [[nodiscard]] auto AerospikeExists() const noexcept -> std::expected<bool, HostError> { return exists; }
    [[nodiscard]] auto AerospikeRemove() noexcept -> std::expected<void, HostError> {
        exists = false;
        return {};
    }

    std::map<std::string, std::vector<std::byte>, std::less<>> bins;
    std::vector<std::byte> key_bytes;
    std::array<std::byte, kRecordDigestBytes> digest_bytes{};
    std::string set_name = "users";
    std::uint32_t ttl = kFakeTtl;
    bool exists = true;
    std::vector<std::string> logs;
    std::vector<std::byte> result_bytes;
    std::string last_error;

   private:
    [[nodiscard]] static auto CopyToProbe(std::span<const std::byte> src, std::span<std::byte> dst) noexcept -> std::int64_t {
        if (src.size() <= dst.size()) {
            std::ranges::copy(src, dst.begin());
        }
        return static_cast<std::int64_t>(src.size());
    }
};

static_assert(RecordHostBridge<FakeRecordHost>);

}  // namespace

TEST_CASE("Host ABI response validators preserve error codes and bounds", "[host_abi]") {
    CHECK(ValidateNowMsResponse(kFakeNowMs) == kFakeNowMs);
    CHECK(ValidateNowMsResponse(ToWireCode(HostError::kTimeout)) == std::unexpected(HostError::kTimeout));
    CHECK(ValidateNowMsResponse(ToWireCode(HostError::kUnsupported)) == std::unexpected(HostError::kUnsupported));

    constexpr std::int32_t unknown_negative_code = -99;
    CHECK(ValidateNowMsResponse(unknown_negative_code) == std::unexpected(HostError::kInvalidResponse));

    CHECK(ValidateHostStatus(0).has_value());
    CHECK(ValidateHostStatus(1) == std::unexpected(HostError::kInvalidResponse));
    CHECK(ValidateHostStatus(ToWireCode(HostError::kStorageError)) == std::unexpected(HostError::kStorageError));

    CHECK(ValidateBoolStatus(0) == false);
    CHECK(ValidateBoolStatus(1) == true);
    CHECK(ValidateBoolStatus(2) == std::unexpected(HostError::kInvalidResponse));

    CHECK(ValidateU16Response(kFakeGen) == kFakeGen);
    CHECK(ValidateU16Response(static_cast<std::int32_t>(std::numeric_limits<std::uint16_t>::max()) + 1) ==
          std::unexpected(HostError::kInvalidResponse));
    CHECK(ValidateU32Response(kFakeTtl) == kFakeTtl);
    CHECK(ValidateU32Response(static_cast<std::int64_t>(std::numeric_limits<std::uint32_t>::max()) + 1LL) ==
          std::unexpected(HostError::kInvalidResponse));
    CHECK(ValidateU64Response(kFakeNowMs) == static_cast<std::uint64_t>(kFakeNowMs));
    CHECK(ValidateProbeResponse(ToWireCode(HostError::kNotFound)) == std::unexpected(HostError::kNotFound));
}

TEST_CASE("ReadProbedWith handles inline reads, heap growth retries, and retry exhaustion", "[host_abi]") {
    SECTION("inline read uses inline storage") {
        const std::array<std::byte, 4U> payload{std::byte{1}, std::byte{2}, std::byte{3}, std::byte{4}};
        const auto res = ReadProbedWith([&](std::span<std::byte> dst) noexcept -> std::int64_t {
            if (payload.size() <= dst.size()) {
                std::ranges::copy(payload, dst.begin());
            }
            return static_cast<std::int64_t>(payload.size());
        });
        REQUIRE(res.has_value());
        CHECK(res->UsesInlineStorage());
        CHECK(res->Size() == payload.size());
    }

    SECTION("large payload falls back to heap and succeeds on retry") {
        constexpr std::byte fill_byte{0x5A};
        std::vector<std::byte> large(kLargePayloadBytes, fill_byte);
        std::size_t attempts = 0U;
        const auto res = ReadProbedWith([&](std::span<std::byte> dst) noexcept -> std::int64_t {
            ++attempts;
            if (large.size() <= dst.size()) {
                std::ranges::copy(large, dst.begin());
            }
            return static_cast<std::int64_t>(large.size());
        });
        REQUIRE(res.has_value());
        CHECK(!res->UsesInlineStorage());
        CHECK(res->Size() == kLargePayloadBytes);
        CHECK(attempts == 2U);
    }

    SECTION("continuously growing payload stops at retry limit") {
        std::size_t reported = kStackProbeCapacity + 16U;
        const auto res = ReadProbedWith([&](std::span<std::byte> /*dst*/) noexcept -> std::int64_t {
            reported += 64U;
            return static_cast<std::int64_t>(reported);
        });
        REQUIRE(!res.has_value());
        CHECK(res.error() == HostError::kRetryLimitExceeded);
        CHECK(reported == kStackProbeCapacity + 16U + ((kMaxProbeRetries + 1U) * 64U));
    }
}

TEST_CASE("RecordHostBridge helpers round-trip bins and metadata against fake host", "[host_abi]") {
    constexpr std::byte digest_fill_byte{0xAB};
    FakeRecordHost host;
    host.digest_bytes.fill(digest_fill_byte);
    EncodedValueBuffer key_enc;
    REQUIRE(Encode(Value::String("pk-1"), key_enc).has_value());
    host.key_bytes.assign(key_enc.Bytes().begin(), key_enc.Bytes().end());

    const Value large_string = Value::String(std::string(kLargePayloadBytes, 'x'));
    REQUIRE(RecSetBin(host, "big", large_string).has_value());

    const auto loaded = RecGetBin(host, "big");
    REQUIRE(loaded.has_value());
    CHECK(*loaded == large_string);

    const auto missing = RecGetBin(host, "absent");
    REQUIRE(!missing.has_value());
    CHECK(missing.error() == HostError::kNotFound);

    const auto names = RecBinNames(host);
    REQUIRE(names.has_value());
    REQUIRE(names->size() == 1U);
    CHECK(names->front() == "big");

    const auto key = RecKey(host);
    REQUIRE(key.has_value());
    CHECK(*key == Value::String("pk-1"));

    const auto digest = RecDigest(host);
    REQUIRE(digest.has_value());
    CHECK(*digest == host.digest_bytes);

    const auto set_name = RecSetName(host);
    REQUIRE(set_name.has_value());
    CHECK(*set_name == "users");

    // Verify invalid UTF-8 fails cleanly with kInvalidArgument while over-depth maps to kTooLarge.
    const Value bad_utf8 = Value::String(std::string{"\xFF", 1U});
    CHECK(RecSetBin(host, "bad", bad_utf8) == std::unexpected(HostError::kInvalidArgument));

    Value deep = Value::Null();
    for (std::size_t i = 0U; i <= aerospike::wasm::kMaxWireDepth; ++i) {
        ValueList wrapper;
        wrapper.PushBack(std::move(deep));
        deep = Value::List(std::move(wrapper));
    }
    CHECK(RecSetBin(host, "deep", deep) == std::unexpected(HostError::kTooLarge));
}

TEST_CASE("RunEntry and wasm_abi handle args, errors, and allocations cleanly", "[plugin_entry][wasm_abi]") {
    FakeRecordHost host;

    ValueList args;
    args.PushBack(Value::Int64(kFakeGen));
    EncodedValueBuffer encoded_args;
    REQUIRE(Encode(args, encoded_args).has_value());

    const PluginStatus ok_status = RunEntry(host, encoded_args.Bytes(), [](const ValueList& in) -> PluginResult {
        return Value::Int64(*in.Items().front().AsInt64() * 2);
    });
    CHECK(ok_status == PluginStatus::kOk);
    const auto decoded_result = Decode(host.result_bytes);
    REQUIRE(decoded_result.has_value());
    CHECK(*decoded_result == Value::Int64(static_cast<std::int64_t>(kFakeGen) * 2));

    const PluginStatus err_status = RunEntry(host, {}, [](const ValueList& /*in*/) -> PluginResult {
        return std::unexpected(PluginError{.status = PluginStatus::kOk, .message = "forced domain error"});
    });
    CHECK(err_status == PluginStatus::kDomainError);
    CHECK(host.last_error == "forced domain error");

    constexpr std::size_t invalid_alignment = 64U;
    CHECK(AllocateBytes(16U, std::align_val_t{invalid_alignment}) == std::unexpected(AbiError::kInvalidAlignment));
    const auto buf = AllocateBuffer<std::uint32_t>(4U);
    REQUIRE(buf.has_value());
    CHECK(buf->Size() == 4U);

    const std::byte* null_ptr = nullptr;
    CHECK(MakeSpan(null_ptr, 1U) == std::unexpected(AbiError::kNullPointer));
    CHECK(MakeSpan(null_ptr, 0U).has_value());
    DeallocateBytes(nullptr);
}
