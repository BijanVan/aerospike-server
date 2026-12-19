#pragma once

#include <algorithm>
#include <array>
#include <concepts>
#include <cstddef>
#include <cstdint>
#include <expected>
#include <limits>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "plugin_abi.h"
#include "wire_value.h"

// Guest-side host bridge concepts, protocol checks, probed-read helpers, and Aerospike record helpers.
namespace aerospike::wasm {

inline constexpr std::size_t kStackProbeCapacity = 256U;
inline constexpr std::size_t kMaxProbeRetries = 4U;

class ProbedBuffer {
   public:
    ProbedBuffer() noexcept = default;
    ~ProbedBuffer() = default;
    ProbedBuffer(const ProbedBuffer&) = default;
    ProbedBuffer(ProbedBuffer&&) noexcept = default;
    auto operator=(const ProbedBuffer&) -> ProbedBuffer& = default;
    auto operator=(ProbedBuffer&&) noexcept -> ProbedBuffer& = default;

    [[nodiscard]] static auto FromBytes(std::span<const std::byte> data) -> ProbedBuffer {
        if (data.size() <= kStackProbeCapacity) {
            ProbedBuffer buffer;
            std::ranges::copy(data, buffer.inline_storage_.begin());
            buffer.inline_size_ = data.size();
            buffer.using_heap_ = false;
            return buffer;
        }
        return FromHeap(std::vector<std::byte>{data.begin(), data.end()});
    }

    [[nodiscard]] static auto FromHeap(std::vector<std::byte> data) noexcept -> ProbedBuffer {
        ProbedBuffer buffer;
        buffer.heap_storage_ = std::move(data);
        buffer.using_heap_ = true;
        return buffer;
    }

    [[nodiscard]] auto Bytes() const noexcept -> std::span<const std::byte> {
        if (using_heap_) {
            return std::span<const std::byte>{heap_storage_};
        }
        return std::span<const std::byte>{inline_storage_}.first(inline_size_);
    }

    [[nodiscard]] auto Size() const noexcept -> std::size_t { return using_heap_ ? heap_storage_.size() : inline_size_; }
    [[nodiscard]] auto Empty() const noexcept -> bool { return Size() == 0U; }
    [[nodiscard]] auto UsesInlineStorage() const noexcept -> bool { return !using_heap_; }

   private:
    std::array<std::byte, kStackProbeCapacity> inline_storage_{};
    std::size_t inline_size_ = 0U;
    std::vector<std::byte> heap_storage_;
    bool using_heap_ = false;
};

template <typename Host>
concept HostBridge = requires(Host& host, LogLevel level, std::string_view msg, std::span<const std::byte> payload) {
    { host.Log(level, msg) } noexcept -> std::same_as<void>;
    { host.NowMs() } noexcept -> std::same_as<std::expected<std::int64_t, HostError>>;
    { host.SetResultRaw(payload) } noexcept -> std::same_as<std::expected<void, HostError>>;
    { host.SetError(msg) } noexcept -> std::same_as<std::expected<void, HostError>>;
};

template <typename Host>
concept StateHostBridge = HostBridge<Host> && requires(Host& host, std::string_view key, std::span<std::byte> dst,
                                                       std::span<const std::byte> payload) {
    { host.StateGetRaw(key, dst) } noexcept -> std::same_as<std::int64_t>;
    { host.StateSetRaw(key, payload) } noexcept -> std::same_as<std::expected<void, HostError>>;
};

template <typename Host>
concept ReadOnlyRecordHostBridge = HostBridge<Host> && requires(Host& host, std::string_view bin_name, std::span<std::byte> dst) {
    { host.RecGetBinRaw(bin_name, dst) } noexcept -> std::same_as<std::int64_t>;
    { host.RecNumBins() } noexcept -> std::same_as<std::expected<std::uint16_t, HostError>>;
    { host.RecBinNamesRaw(dst) } noexcept -> std::same_as<std::int64_t>;
    { host.RecKeyRaw(dst) } noexcept -> std::same_as<std::int64_t>;
    { host.RecDigestRaw(dst) } noexcept -> std::same_as<std::int64_t>;
    { host.RecSetNameRaw(dst) } noexcept -> std::same_as<std::int64_t>;
    { host.RecGen() } noexcept -> std::same_as<std::expected<std::uint16_t, HostError>>;
    { host.RecTtl() } noexcept -> std::same_as<std::expected<std::uint32_t, HostError>>;
    { host.RecLastUpdateTimeMs() } noexcept -> std::same_as<std::expected<std::uint64_t, HostError>>;
    { host.RecSize() } noexcept -> std::same_as<std::expected<std::uint32_t, HostError>>;
};

template <typename Host>
concept RecordHostBridge = ReadOnlyRecordHostBridge<Host> && requires(Host& host, std::string_view bin_name,
                                                                      std::span<const std::byte> payload, std::uint32_t ttl) {
    { host.RecSetBinRaw(bin_name, payload) } noexcept -> std::same_as<std::expected<void, HostError>>;
    { host.RecRemoveBin(bin_name) } noexcept -> std::same_as<std::expected<void, HostError>>;
    { host.RecSetTtl(ttl) } noexcept -> std::same_as<std::expected<void, HostError>>;
    { host.RecDropKey() } noexcept -> std::same_as<std::expected<void, HostError>>;
    { host.AerospikeCreate() } noexcept -> std::same_as<std::expected<void, HostError>>;
    { host.AerospikeUpdate() } noexcept -> std::same_as<std::expected<void, HostError>>;
    { host.AerospikeExists() } noexcept -> std::same_as<std::expected<bool, HostError>>;
    { host.AerospikeRemove() } noexcept -> std::same_as<std::expected<void, HostError>>;
};

template <typename Host>
concept StreamHostBridge = HostBridge<Host> && requires(Host& host, std::uint8_t& out_kind, std::span<std::byte> dst,
                                                        std::span<const std::byte> payload) {
    { host.StreamScope() } noexcept -> std::same_as<std::expected<aerospike::wasm::StreamScope, HostError>>;
    { host.StreamReadRaw(out_kind, dst) } noexcept -> std::same_as<std::int64_t>;
    { host.StreamWriteRaw(payload) } noexcept -> std::same_as<std::expected<void, HostError>>;
};

template <typename Host>
concept RecordStreamHostBridge = StreamHostBridge<Host> && ReadOnlyRecordHostBridge<Host>;

[[nodiscard]] constexpr auto ValidateProbeResponse(std::int64_t raw_status) noexcept -> std::expected<std::size_t, HostError> {
    if (raw_status < 0) {
        return std::unexpected(HostErrorFromWireCode(raw_status));
    }
    if (std::cmp_greater(raw_status, kMaxWireBytes)) {
        return std::unexpected(HostError::kTooLarge);
    }
    return static_cast<std::size_t>(raw_status);
}

[[nodiscard]] constexpr auto ValidateNowMsResponse(std::int64_t raw_ms) noexcept -> std::expected<std::int64_t, HostError> {
    if (raw_ms < 0) {
        return std::unexpected(HostErrorFromWireCode(raw_ms));
    }
    return raw_ms;
}

[[nodiscard]] constexpr auto ValidateHostStatus(std::int32_t raw_status) noexcept -> std::expected<void, HostError> {
    if (raw_status == 0) {
        return {};
    }
    if (raw_status < 0) {
        return std::unexpected(HostErrorFromWireCode(raw_status));
    }
    return std::unexpected(HostError::kInvalidResponse);
}

[[nodiscard]] constexpr auto ValidateBoolStatus(std::int32_t raw_status) noexcept -> std::expected<bool, HostError> {
    if (raw_status == 0) {
        return false;
    }
    if (raw_status == 1) {
        return true;
    }
    if (raw_status < 0) {
        return std::unexpected(HostErrorFromWireCode(raw_status));
    }
    return std::unexpected(HostError::kInvalidResponse);
}

[[nodiscard]] constexpr auto ValidateU16Response(std::int32_t raw_val) noexcept -> std::expected<std::uint16_t, HostError> {
    if (raw_val < 0) {
        return std::unexpected(HostErrorFromWireCode(raw_val));
    }
    if (std::cmp_greater(raw_val, std::numeric_limits<std::uint16_t>::max())) {
        return std::unexpected(HostError::kInvalidResponse);
    }
    return static_cast<std::uint16_t>(raw_val);
}

[[nodiscard]] constexpr auto ValidateU32Response(std::int64_t raw_val) noexcept -> std::expected<std::uint32_t, HostError> {
    if (raw_val < 0) {
        return std::unexpected(HostErrorFromWireCode(raw_val));
    }
    if (std::cmp_greater(raw_val, std::numeric_limits<std::uint32_t>::max())) {
        return std::unexpected(HostError::kInvalidResponse);
    }
    return static_cast<std::uint32_t>(raw_val);
}

[[nodiscard]] constexpr auto ValidateU64Response(std::int64_t raw_val) noexcept -> std::expected<std::uint64_t, HostError> {
    if (raw_val < 0) {
        return std::unexpected(HostErrorFromWireCode(raw_val));
    }
    return static_cast<std::uint64_t>(raw_val);
}

[[nodiscard]] inline auto ValidateStreamScopeResponse(std::int32_t raw_val) noexcept -> std::expected<StreamScope, HostError> {
    if (raw_val < 0) {
        return std::unexpected(HostErrorFromWireCode(raw_val));
    }
    const auto scope = StreamScopeFromWireCode(raw_val);
    if (!scope.has_value()) {
        return std::unexpected(HostError::kInvalidResponse);
    }
    return *scope;
}

template <HostBridge Host>
[[nodiscard]] auto ReadNowMs(Host& host) noexcept -> std::expected<std::int64_t, HostError> {
    const auto now = host.NowMs();
    if (!now.has_value()) {
        return std::unexpected(now.error());
    }
    return ValidateNowMsResponse(*now);
}

template <typename ReadFn>
    requires requires(const ReadFn& fn, std::span<std::byte> dst) {
        { fn(dst) } noexcept -> std::same_as<std::int64_t>;
    }
[[nodiscard]] auto ReadProbedWith(const ReadFn& read_fn) noexcept -> std::expected<ProbedBuffer, HostError> {
    std::array<std::byte, kStackProbeCapacity> stack_buf{};
    const auto initial_needed = ValidateProbeResponse(read_fn(std::span<std::byte>{stack_buf}));
    if (!initial_needed.has_value()) {
        return std::unexpected(initial_needed.error());
    }
    if (*initial_needed <= stack_buf.size()) {
        return ProbedBuffer::FromBytes(std::span<const std::byte>{stack_buf}.first(*initial_needed));
    }

    std::size_t needed = *initial_needed;
    std::vector<std::byte> heap_buf;
    for (std::size_t attempt = 0U; attempt < kMaxProbeRetries; ++attempt) {
        heap_buf.resize(needed);
        const auto retry_needed = ValidateProbeResponse(read_fn(std::span<std::byte>{heap_buf}));
        if (!retry_needed.has_value()) {
            return std::unexpected(retry_needed.error());
        }
        if (*retry_needed <= heap_buf.size()) {
            heap_buf.resize(*retry_needed);
            return ProbedBuffer::FromHeap(std::move(heap_buf));
        }
        needed = *retry_needed;
    }

    return std::unexpected(HostError::kRetryLimitExceeded);
}

template <StateHostBridge Host>
[[nodiscard]] auto ReadProbed(Host& host, std::string_view key) noexcept -> std::expected<ProbedBuffer, HostError> {
    return ReadProbedWith([&](std::span<std::byte> dst) noexcept -> std::int64_t { return host.StateGetRaw(key, dst); });
}

template <ReadOnlyRecordHostBridge Host>
[[nodiscard]] auto RecGetBin(Host& host, std::string_view bin_name) noexcept -> std::expected<Value, HostError> {
    const auto raw = ReadProbedWith([&](std::span<std::byte> dst) noexcept -> std::int64_t { return host.RecGetBinRaw(bin_name, dst); });
    if (!raw.has_value()) {
        return std::unexpected(raw.error());
    }
    auto decoded = Decode(raw->Bytes());
    if (!decoded.has_value()) {
        return std::unexpected(HostError::kInvalidResponse);
    }
    return std::move(*decoded);
}

[[nodiscard]] constexpr auto MapWireEncodeErrorToHostError(WireError err) noexcept -> HostError {
    switch (err) {
        case WireError::kSizeLimitExceeded:
        case WireError::kElementLimitExceeded:
        case WireError::kDepthExceeded:
            return HostError::kTooLarge;
        default:
            return HostError::kInvalidArgument;
    }
}

template <RecordHostBridge Host>
[[nodiscard]] auto RecSetBin(Host& host, std::string_view bin_name, const Value& value) noexcept -> std::expected<void, HostError> {
    EncodedValueBuffer encoded;
    if (const auto enc = Encode(value, encoded); !enc.has_value()) {
        return std::unexpected(MapWireEncodeErrorToHostError(enc.error()));
    }
    return host.RecSetBinRaw(bin_name, encoded.Bytes());
}

template <ReadOnlyRecordHostBridge Host>
[[nodiscard]] auto RecKey(Host& host) noexcept -> std::expected<Value, HostError> {
    const auto raw = ReadProbedWith([&](std::span<std::byte> dst) noexcept -> std::int64_t { return host.RecKeyRaw(dst); });
    if (!raw.has_value()) {
        return std::unexpected(raw.error());
    }
    auto decoded = Decode(raw->Bytes());
    if (!decoded.has_value()) {
        return std::unexpected(HostError::kInvalidResponse);
    }
    return std::move(*decoded);
}

template <ReadOnlyRecordHostBridge Host>
[[nodiscard]] auto RecDigest(Host& host) noexcept -> std::expected<std::array<std::byte, kRecordDigestBytes>, HostError> {
    std::array<std::byte, kRecordDigestBytes> digest{};
    const auto needed = ValidateProbeResponse(host.RecDigestRaw(std::span<std::byte>{digest}));
    if (!needed.has_value()) {
        return std::unexpected(needed.error());
    }
    if (*needed != kRecordDigestBytes) {
        return std::unexpected(HostError::kInvalidResponse);
    }
    return digest;
}

template <ReadOnlyRecordHostBridge Host>
[[nodiscard]] auto RecSetName(Host& host) noexcept -> std::expected<std::string, HostError> {
    const auto raw = ReadProbedWith([&](std::span<std::byte> dst) noexcept -> std::int64_t { return host.RecSetNameRaw(dst); });
    if (!raw.has_value()) {
        return std::unexpected(raw.error());
    }
    const auto bytes = raw->Bytes();
    if (!IsValidUtf8(bytes)) {
        return std::unexpected(HostError::kInvalidResponse);
    }
    std::string name;
    name.reserve(bytes.size());
    for (const std::byte byte : bytes) {
        name.push_back(static_cast<char>(std::to_integer<std::uint8_t>(byte)));
    }
    return name;
}

template <ReadOnlyRecordHostBridge Host>
[[nodiscard]] auto RecBinNames(Host& host) noexcept -> std::expected<std::vector<std::string>, HostError> {
    const auto raw = ReadProbedWith([&](std::span<std::byte> dst) noexcept -> std::int64_t { return host.RecBinNamesRaw(dst); });
    if (!raw.has_value()) {
        return std::unexpected(raw.error());
    }
    auto decoded = Decode(raw->Bytes());
    if (!decoded.has_value()) {
        return std::unexpected(HostError::kInvalidResponse);
    }
    const ValueList* list = decoded->AsList();
    if (list == nullptr) {
        return std::unexpected(HostError::kInvalidResponse);
    }
    std::vector<std::string> names;
    names.reserve(list->Size());
    for (const Value& item : list->Items()) {
        const std::string* text = item.AsString();
        if (text == nullptr) {
            return std::unexpected(HostError::kInvalidResponse);
        }
        names.push_back(*text);
    }
    return names;
}

struct StreamReadItem {
    StreamItemKind kind = StreamItemKind::kEnd;
    std::optional<Value> value;

    [[nodiscard]] auto IsEnd() const noexcept -> bool { return kind == StreamItemKind::kEnd; }
    [[nodiscard]] auto IsRecord() const noexcept -> bool { return kind == StreamItemKind::kRecord; }
    [[nodiscard]] auto IsValue() const noexcept -> bool { return kind == StreamItemKind::kValue && value.has_value(); }
    [[nodiscard]] auto ValuePtr() const noexcept -> const Value* {
        return (kind == StreamItemKind::kValue && value.has_value()) ? &*value : nullptr;
    }

    [[nodiscard]] static auto End() noexcept -> StreamReadItem {
        return StreamReadItem{.kind = StreamItemKind::kEnd, .value = std::nullopt};
    }
    [[nodiscard]] static auto Record() noexcept -> StreamReadItem {
        return StreamReadItem{.kind = StreamItemKind::kRecord, .value = std::nullopt};
    }
    [[nodiscard]] static auto FromValue(Value val) noexcept -> StreamReadItem {
        return StreamReadItem{.kind = StreamItemKind::kValue, .value = std::move(val)};
    }
};

template <StreamHostBridge Host>
[[nodiscard]] auto StreamReadNext(Host& host) noexcept -> std::expected<StreamReadItem, HostError> {
    std::array<std::byte, kStackProbeCapacity> stack_buf{};
    std::uint8_t raw_kind = std::numeric_limits<std::uint8_t>::max();
    const auto initial_needed = ValidateProbeResponse(host.StreamReadRaw(raw_kind, std::span<std::byte>{stack_buf}));
    if (!initial_needed.has_value()) {
        return std::unexpected(initial_needed.error());
    }
    const auto kind = StreamItemKindFromWireCode(raw_kind);
    if (!kind.has_value()) {
        return std::unexpected(HostError::kInvalidResponse);
    }
    if (*kind == StreamItemKind::kEnd) {
        if (*initial_needed != 0U) {
            return std::unexpected(HostError::kInvalidResponse);
        }
        return StreamReadItem::End();
    }
    if (*kind == StreamItemKind::kRecord) {
        if (*initial_needed != 0U) {
            return std::unexpected(HostError::kInvalidResponse);
        }
        return StreamReadItem::Record();
    }
    if (*initial_needed == 0U) {
        return std::unexpected(HostError::kInvalidResponse);
    }
    if (*initial_needed <= stack_buf.size()) {
        auto decoded = Decode(std::span<const std::byte>{stack_buf}.first(*initial_needed));
        if (!decoded.has_value()) {
            return std::unexpected(HostError::kInvalidResponse);
        }
        return StreamReadItem::FromValue(std::move(*decoded));
    }

    std::size_t needed = *initial_needed;
    std::vector<std::byte> heap_buf;
    for (std::size_t attempt = 0U; attempt < kMaxProbeRetries; ++attempt) {
        heap_buf.resize(needed);
        std::uint8_t retry_kind = std::numeric_limits<std::uint8_t>::max();
        const auto retry_needed = ValidateProbeResponse(host.StreamReadRaw(retry_kind, std::span<std::byte>{heap_buf}));
        if (!retry_needed.has_value()) {
            return std::unexpected(retry_needed.error());
        }
        if (StreamItemKindFromWireCode(retry_kind) != StreamItemKind::kValue || *retry_needed == 0U) {
            return std::unexpected(HostError::kInvalidResponse);
        }
        if (*retry_needed <= heap_buf.size()) {
            auto decoded = Decode(std::span<const std::byte>{heap_buf}.first(*retry_needed));
            if (!decoded.has_value()) {
                return std::unexpected(HostError::kInvalidResponse);
            }
            return StreamReadItem::FromValue(std::move(*decoded));
        }
        needed = *retry_needed;
    }

    return std::unexpected(HostError::kRetryLimitExceeded);
}

template <StreamHostBridge Host>
[[nodiscard]] auto StreamWrite(Host& host, const Value& value) noexcept -> std::expected<void, HostError> {
    EncodedValueBuffer encoded;
    if (const auto enc = Encode(value, encoded); !enc.has_value()) {
        return std::unexpected(MapWireEncodeErrorToHostError(enc.error()));
    }
    return host.StreamWriteRaw(encoded.Bytes());
}

class WasmHost {
   public:
    static auto Log(LogLevel level, std::string_view message) noexcept -> void;
    [[nodiscard]] static auto NowMs() noexcept -> std::expected<std::int64_t, HostError>;
    [[nodiscard]] static auto StateGetRaw(std::string_view key, std::span<std::byte> dst) noexcept -> std::int64_t;
    [[nodiscard]] static auto StateSetRaw(std::string_view key, std::span<const std::byte> payload) noexcept
        -> std::expected<void, HostError>;
    [[nodiscard]] static auto SetResultRaw(std::span<const std::byte> payload) noexcept -> std::expected<void, HostError>;
    [[nodiscard]] static auto SetError(std::string_view message) noexcept -> std::expected<void, HostError>;

    [[nodiscard]] static auto RecGetBinRaw(std::string_view bin_name, std::span<std::byte> dst) noexcept -> std::int64_t;
    [[nodiscard]] static auto RecSetBinRaw(std::string_view bin_name, std::span<const std::byte> payload) noexcept
        -> std::expected<void, HostError>;
    [[nodiscard]] static auto RecRemoveBin(std::string_view bin_name) noexcept -> std::expected<void, HostError>;
    [[nodiscard]] static auto RecNumBins() noexcept -> std::expected<std::uint16_t, HostError>;
    [[nodiscard]] static auto RecBinNamesRaw(std::span<std::byte> dst) noexcept -> std::int64_t;
    [[nodiscard]] static auto RecKeyRaw(std::span<std::byte> dst) noexcept -> std::int64_t;
    [[nodiscard]] static auto RecDigestRaw(std::span<std::byte> dst) noexcept -> std::int64_t;
    [[nodiscard]] static auto RecSetNameRaw(std::span<std::byte> dst) noexcept -> std::int64_t;
    [[nodiscard]] static auto RecGen() noexcept -> std::expected<std::uint16_t, HostError>;
    [[nodiscard]] static auto RecTtl() noexcept -> std::expected<std::uint32_t, HostError>;
    [[nodiscard]] static auto RecSetTtl(std::uint32_t ttl) noexcept -> std::expected<void, HostError>;
    [[nodiscard]] static auto RecDropKey() noexcept -> std::expected<void, HostError>;
    [[nodiscard]] static auto RecLastUpdateTimeMs() noexcept -> std::expected<std::uint64_t, HostError>;
    [[nodiscard]] static auto RecSize() noexcept -> std::expected<std::uint32_t, HostError>;
    [[nodiscard]] static auto AerospikeCreate() noexcept -> std::expected<void, HostError>;
    [[nodiscard]] static auto AerospikeUpdate() noexcept -> std::expected<void, HostError>;
    [[nodiscard]] static auto AerospikeExists() noexcept -> std::expected<bool, HostError>;
    [[nodiscard]] static auto AerospikeRemove() noexcept -> std::expected<void, HostError>;

    [[nodiscard]] static auto StreamScope() noexcept -> std::expected<aerospike::wasm::StreamScope, HostError>;
    [[nodiscard]] static auto StreamReadRaw(std::uint8_t& out_kind, std::span<std::byte> dst) noexcept -> std::int64_t;
    [[nodiscard]] static auto StreamWriteRaw(std::span<const std::byte> payload) noexcept -> std::expected<void, HostError>;
};

static_assert(StateHostBridge<WasmHost>);
static_assert(ReadOnlyRecordHostBridge<WasmHost>);
static_assert(RecordHostBridge<WasmHost>);
static_assert(StreamHostBridge<WasmHost>);
static_assert(RecordStreamHostBridge<WasmHost>);

}  // namespace aerospike::wasm
