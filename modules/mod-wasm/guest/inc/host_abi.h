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

// Guest-side host bridge concepts, protocol validators, probed-read helpers, and Aerospike
// record/stream helpers.
//
// Probed-read contract: variable-length host read imports accept `(dst_ptr, dst_cap)` and return
// either a negative `HostError` code or the total required byte length `n >= 0`. When `n <= dst_cap`,
// the host has written all `n` bytes into `dst`; when `n > dst_cap`, the caller resizes to `n` and
// retries (up to `kMaxProbeRetries` times).
namespace aerospike::wasm {

// Initial stack probe buffer size (bytes) before falling back to heap allocation.
inline constexpr std::size_t kStackProbeCapacity = 256U;
// Maximum heap resize retries if a probed read's required size grows between attempts.
inline constexpr std::size_t kMaxProbeRetries = 4U;

// Byte buffer holding the output of a probed host read. `FromBytes()` stores payloads up to
// `kStackProbeCapacity` bytes inline and spills larger payloads to heap; `FromHeap()` always uses
// heap storage (including for small or empty vectors, e.g., when a heap retry shrinks).
// Default-constructs empty in inline storage; copy and move operations preserve active storage mode.
class ProbedBuffer {
   public:
    ProbedBuffer() noexcept = default;
    ~ProbedBuffer() = default;
    ProbedBuffer(const ProbedBuffer&) = default;
    ProbedBuffer(ProbedBuffer&&) noexcept = default;
    auto operator=(const ProbedBuffer&) -> ProbedBuffer& = default;
    auto operator=(ProbedBuffer&&) noexcept -> ProbedBuffer& = default;

    // Copies `data` into inline storage when `data.size() <= kStackProbeCapacity`, else heap.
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

    // Moves `data` into heap-backed storage (pass `std::move(vec)` to avoid copying into the
    // by-value parameter). Always marks `UsesInlineStorage() == false`.
    [[nodiscard]] static auto FromHeap(std::vector<std::byte> data) noexcept -> ProbedBuffer {
        ProbedBuffer buffer;
        buffer.heap_storage_ = std::move(data);
        buffer.using_heap_ = true;
        return buffer;
    }

    // Non-owning view over the stored bytes; valid until this buffer is modified or destroyed.
    [[nodiscard]] auto Bytes() const noexcept -> std::span<const std::byte> {
        if (using_heap_) {
            return std::span<const std::byte>{heap_storage_};
        }
        return std::span<const std::byte>{inline_storage_}.first(inline_size_);
    }

    // Returns the number of bytes stored in the buffer.
    [[nodiscard]] auto Size() const noexcept -> std::size_t { return using_heap_ ? heap_storage_.size() : inline_size_; }

    // Returns true when `Size() == 0`.
    [[nodiscard]] auto Empty() const noexcept -> bool { return Size() == 0U; }

    // Returns true when payload resides in inline storage rather than heap storage.
    [[nodiscard]] auto UsesInlineStorage() const noexcept -> bool { return !using_heap_; }

   private:
    std::array<std::byte, kStackProbeCapacity> inline_storage_{};
    std::size_t inline_size_ = 0U;
    std::vector<std::byte> heap_storage_;
    bool using_heap_ = false;
};

// Minimal host bridge required by every UDF entry (logging, host clock, CSPRNG entropy, result/error channels).
template <typename Host>
concept HostBridge = requires(Host& host, LogLevel level, std::string_view msg, std::span<const std::byte> payload) {
    { host.Log(level, msg) } noexcept -> std::same_as<void>;
    { host.NowMs() } noexcept -> std::same_as<std::expected<std::int64_t, HostError>>;
    { host.RandomU64() } noexcept -> std::same_as<std::expected<std::uint64_t, HostError>>;
    { host.SetResultRaw(payload) } noexcept -> std::same_as<std::expected<void, HostError>>;
    { host.SetError(msg) } noexcept -> std::same_as<std::expected<void, HostError>>;
};

// Host bridge extension for per-session key/value scratch state (`host.state_get`/`state_set`).
template <typename Host>
concept StateHostBridge =
    HostBridge<Host> && requires(Host& host, std::string_view key, std::span<std::byte> dst, std::span<const std::byte> payload) {
        { host.StateGetRaw(key, dst) } noexcept -> std::same_as<std::int64_t>;
        { host.StateSetRaw(key, payload) } noexcept -> std::same_as<std::expected<void, HostError>>;
    };

// Host bridge extension providing read-only access to the active record's bins and metadata.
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

// Host bridge extension adding mutable record bin, metadata, and lifecycle operations.
template <typename Host>
concept RecordHostBridge = ReadOnlyRecordHostBridge<Host> &&
                           requires(Host& host, std::string_view bin_name, std::span<const std::byte> payload, std::uint32_t ttl) {
                               { host.RecSetBinRaw(bin_name, payload) } noexcept -> std::same_as<std::expected<void, HostError>>;
                               { host.RecRemoveBin(bin_name) } noexcept -> std::same_as<std::expected<void, HostError>>;
                               { host.RecSetTtl(ttl) } noexcept -> std::same_as<std::expected<void, HostError>>;
                               { host.RecDropKey() } noexcept -> std::same_as<std::expected<void, HostError>>;
                               { host.AerospikeCreate() } noexcept -> std::same_as<std::expected<void, HostError>>;
                               { host.AerospikeUpdate() } noexcept -> std::same_as<std::expected<void, HostError>>;
                               { host.AerospikeExists() } noexcept -> std::same_as<std::expected<bool, HostError>>;
                               { host.AerospikeRemove() } noexcept -> std::same_as<std::expected<void, HostError>>;
                           };

// Host bridge extension providing stream UDF scope inspection, reads, and writes.
template <typename Host>
concept StreamHostBridge =
    HostBridge<Host> && requires(Host& host, std::uint8_t& out_kind, std::span<std::byte> dst, std::span<const std::byte> payload) {
        { host.StreamScope() } noexcept -> std::same_as<std::expected<aerospike::wasm::StreamScope, HostError>>;
        { host.StreamReadRaw(out_kind, dst) } noexcept -> std::same_as<std::int64_t>;
        { host.StreamWriteRaw(payload) } noexcept -> std::same_as<std::expected<void, HostError>>;
    };

// Combined bridge required by stream UDFs that inspect server-side records while streaming.
template <typename Host>
concept RecordStreamHostBridge = StreamHostBridge<Host> && ReadOnlyRecordHostBridge<Host>;

// Protocol validators for raw integer returns from `"host"` imports. Negative values always map
// through `HostErrorFromWireCode()`; out-of-domain non-negative values map to `kInvalidResponse`
// (except `ValidateProbeResponse()`, which maps lengths `> kMaxWireBytes` to `kTooLarge`).

// Accepts `0..kMaxWireBytes`; returns `kTooLarge` if `> kMaxWireBytes`.
[[nodiscard]] constexpr auto ValidateProbeResponse(std::int64_t raw_status) noexcept -> std::expected<std::size_t, HostError> {
    if (raw_status < 0) {
        return std::unexpected(HostErrorFromWireCode(raw_status));
    }
    if (std::cmp_greater(raw_status, kMaxWireBytes)) {
        return std::unexpected(HostError::kTooLarge);
    }
    return static_cast<std::size_t>(raw_status);
}

// Accepts non-negative millisecond timestamps (`>= 0`).
[[nodiscard]] constexpr auto ValidateNowMsResponse(std::int64_t raw_ms) noexcept -> std::expected<std::int64_t, HostError> {
    if (raw_ms < 0) {
        return std::unexpected(HostErrorFromWireCode(raw_ms));
    }
    return raw_ms;
}

// Accepts `0` for success; any positive value fails with `kInvalidResponse`.
[[nodiscard]] constexpr auto ValidateHostStatus(std::int32_t raw_status) noexcept -> std::expected<void, HostError> {
    if (raw_status == 0) {
        return {};
    }
    if (raw_status < 0) {
        return std::unexpected(HostErrorFromWireCode(raw_status));
    }
    return std::unexpected(HostError::kInvalidResponse);
}

// Accepts `0` (`false`) or `1` (`true`); any other positive value fails with `kInvalidResponse`.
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

// Accepts `0..UINT16_MAX`; values above `UINT16_MAX` fail with `kInvalidResponse`.
[[nodiscard]] constexpr auto ValidateU16Response(std::int32_t raw_val) noexcept -> std::expected<std::uint16_t, HostError> {
    if (raw_val < 0) {
        return std::unexpected(HostErrorFromWireCode(raw_val));
    }
    if (std::cmp_greater(raw_val, std::numeric_limits<std::uint16_t>::max())) {
        return std::unexpected(HostError::kInvalidResponse);
    }
    return static_cast<std::uint16_t>(raw_val);
}

// Accepts `0..UINT32_MAX`; values above `UINT32_MAX` fail with `kInvalidResponse`.
[[nodiscard]] constexpr auto ValidateU32Response(std::int64_t raw_val) noexcept -> std::expected<std::uint32_t, HostError> {
    if (raw_val < 0) {
        return std::unexpected(HostErrorFromWireCode(raw_val));
    }
    if (std::cmp_greater(raw_val, std::numeric_limits<std::uint32_t>::max())) {
        return std::unexpected(HostError::kInvalidResponse);
    }
    return static_cast<std::uint32_t>(raw_val);
}

// Accepts `0..INT64_MAX` (`>= 0`) and converts to `std::uint64_t`.
[[nodiscard]] constexpr auto ValidateU64Response(std::int64_t raw_val) noexcept -> std::expected<std::uint64_t, HostError> {
    if (raw_val < 0) {
        return std::unexpected(HostErrorFromWireCode(raw_val));
    }
    return static_cast<std::uint64_t>(raw_val);
}

// Accepts `StreamScope::kServer` (1) or `StreamScope::kClient` (2); other non-negative values fail
// with `kInvalidResponse`.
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

// Queries `host.NowMs()` and validates that the returned millisecond timestamp is non-negative.
template <HostBridge Host>
[[nodiscard]] auto ReadNowMs(Host& host) noexcept -> std::expected<std::int64_t, HostError> {
    const auto now = host.NowMs();
    if (!now.has_value()) {
        return std::unexpected(now.error());
    }
    return ValidateNowMsResponse(*now);
}

// Executes a probed read using `read_fn(dst)`. Probes into a `kStackProbeCapacity`-byte stack
// buffer first; if the required size exceeds capacity, allocates a heap buffer and retries up to
// `kMaxProbeRetries` times. Returns `HostError::kRetryLimitExceeded` if the required size keeps
// growing, or `HostError::kTooLarge` if the host reports a size above `kMaxWireBytes`.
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

// Reads a session state entry by `key` via `host.StateGetRaw()` using `ReadProbedWith()`.
template <StateHostBridge Host>
[[nodiscard]] auto ReadProbed(Host& host, std::string_view key) noexcept -> std::expected<ProbedBuffer, HostError> {
    return ReadProbedWith([&](std::span<std::byte> dst) noexcept -> std::int64_t { return host.StateGetRaw(key, dst); });
}

// Reads and wire-decodes bin `bin_name` from the active record.
// Returns `HostError::kNotFound` if the bin (or active record) is absent, or
// `HostError::kInvalidResponse` if the host payload fails wire decoding.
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

// Maps guest-side wire encoding errors to `HostError` (limit violations -> `kTooLarge`, others ->
// `kInvalidArgument`).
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

// Wire-encodes `value` and stages it into bin `bin_name` via `host.RecSetBinRaw()`.
// Note: passing `Value::Null()` stages deletion of `bin_name` on Aerospike server (`AS_NIL`).
template <RecordHostBridge Host>
[[nodiscard]] auto RecSetBin(Host& host, std::string_view bin_name, const Value& value) noexcept -> std::expected<void, HostError> {
    EncodedValueBuffer encoded;
    if (const auto enc = Encode(value, encoded); !enc.has_value()) {
        return std::unexpected(MapWireEncodeErrorToHostError(enc.error()));
    }
    return host.RecSetBinRaw(bin_name, encoded.Bytes());
}

// Reads and wire-decodes the user key on the active record (stored key, or client-supplied key
// populated from the transaction message on open). Fails with `HostError::kNotFound` if absent or
// `HostError::kInvalidResponse` if the host payload fails wire decoding.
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

// Reads the fixed 20-byte RIPEMD-160 digest of the active record.
// Negative host errors propagate unchanged; reported lengths `> kMaxWireBytes` fail with
// `HostError::kTooLarge`, and any other non-negative length != `kRecordDigestBytes` fails with
// `HostError::kInvalidResponse`.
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

// Reads the active record's set name and validates UTF-8 (`HostError::kNotFound` if the record has
// no set name, `HostError::kInvalidResponse` if the raw bytes from the host are not valid UTF-8).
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

// Reads and decodes the active record's bin names (host encodes a wire `ValueList` of strings).
// Fails with `HostError::kInvalidResponse` if the payload fails wire decoding, is not a list, or
// contains any non-string element.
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

// Discriminated item returned by `StreamReadNext()`: end-of-stream, a bound read-only record
// cursor, or a decoded `Value`.
struct StreamReadItem {
    StreamItemKind kind = StreamItemKind::kEnd;  // Active item discriminator.
    std::optional<Value> value;                  // Populated iff `kind == StreamItemKind::kValue`.

    // Returns true when the input stream is exhausted (`kEnd`).
    [[nodiscard]] auto IsEnd() const noexcept -> bool { return kind == StreamItemKind::kEnd; }

    // Returns true when the host bound a read-only record cursor (`kRecord`).
    [[nodiscard]] auto IsRecord() const noexcept -> bool { return kind == StreamItemKind::kRecord; }

    // Returns true when this item carries a decoded wire value (`kValue`).
    [[nodiscard]] auto IsValue() const noexcept -> bool { return kind == StreamItemKind::kValue && value.has_value(); }

    // Returns a non-owning pointer borrowing from `this->value` when `IsValue()` is true, or
    // `nullptr` otherwise. Invalidated if `value` is reset/replaced or this item is destroyed.
    [[nodiscard]] auto ValuePtr() const noexcept -> const Value* {
        return (kind == StreamItemKind::kValue && value.has_value()) ? &*value : nullptr;
    }

    // Constructs an end-of-stream item.
    [[nodiscard]] static auto End() noexcept -> StreamReadItem {
        return StreamReadItem{.kind = StreamItemKind::kEnd, .value = std::nullopt};
    }

    // Constructs a record-cursor item (`value` is `std::nullopt`).
    [[nodiscard]] static auto Record() noexcept -> StreamReadItem {
        return StreamReadItem{.kind = StreamItemKind::kRecord, .value = std::nullopt};
    }

    // Constructs a value item taking ownership of `val`.
    [[nodiscard]] static auto FromValue(Value val) noexcept -> StreamReadItem {
        return StreamReadItem{.kind = StreamItemKind::kValue, .value = std::move(val)};
    }
};

// Pulls the next item from the host stream using the probed-read protocol.
// - `kEnd` and `kRecord` require a 0-byte payload (`kRecord` binds the host's read-only record
//   cursor for subsequent `Rec*` calls until the next `StreamReadNext()`).
// - `kValue` payloads exceeding `kStackProbeCapacity` are retried up to `kMaxProbeRetries` times;
//   the host caches the pending encoded value across retries so the item is not re-consumed.
// - Protocol errors return `kInvalidResponse` (unknown item kind, non-zero payload for `kEnd`/
//   `kRecord`, zero-length `kValue`, kind change on retry, or wire decode failure), `kTooLarge`
//   (reported length > `kMaxWireBytes`), or `kRetryLimitExceeded`.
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

// Wire-encodes `value` and emits it to the output stream via `host.StreamWriteRaw()`.
template <StreamHostBridge Host>
[[nodiscard]] auto StreamWrite(Host& host, const Value& value) noexcept -> std::expected<void, HostError> {
    EncodedValueBuffer encoded;
    if (const auto enc = Encode(value, encoded); !enc.has_value()) {
        return std::unexpected(MapWireEncodeErrorToHostError(enc.error()));
    }
    return host.StreamWriteRaw(encoded.Bytes());
}

// Stateless guest bridge backed directly by `"host"` WebAssembly module imports.
// Methods returning `std::int64_t` follow the probed-read contract (`>= 0` required byte size,
// `< 0` `HostError` wire code); all other fallible methods validate raw import returns into
// `std::expected<..., HostError>`. Invoking any `"host"` import outside an active host call
// (e.g., during `_initialize`) traps in the host. All integer-returning memory-accessing imports
// can also return `kInternal` if guest memory is unavailable and `kInvalidArgument` for
// out-of-bounds slices (`Log()` silently drops invalid slices or unavailable memory).
class WasmHost {
   public:
    // `host.log`: forwards valid UTF-8 `message` (truncated on a UTF-8 boundary to
    // `kMaxGuestMessageBytes` = 1024 bytes; routed to the `wasm` log context on the server).
    // Silently ignored if `level` is unknown, `message` is invalid UTF-8, or size > `kMaxWireBytes`.
    static auto Log(LogLevel level, std::string_view message) noexcept -> void;

    // `host.now_ms`: returns host wall-clock milliseconds since the Unix epoch (`kTimeout` if the
    // call deadline expired, `kInvalidResponse` if the host returned a negative non-error code).
    [[nodiscard]] static auto NowMs() noexcept -> std::expected<std::int64_t, HostError>;

    // `host.random_u64`: returns 64 bits of host OS CSPRNG entropy (`kTimeout` on deadline expiry,
    // `kInternal` if host entropy generation failed).
    [[nodiscard]] static auto RandomU64() noexcept -> std::expected<std::uint64_t, HostError>;

    // `host.state_get`: probed read of per-session scratch state into `dst`. Requires non-empty
    // valid UTF-8 `key` (`<= kMaxStateKeyBytes` = 4096 B). Fails with `kInvalidArgument`,
    // `kTooLarge`, `kNotFound`, `kTimeout`, or `kUnsupported` when state storage is not bound
    // (including production Aerospike server and client bridges).
    [[nodiscard]] static auto StateGetRaw(std::string_view key, std::span<std::byte> dst) noexcept -> std::int64_t;

    // `host.state_set`: writes a validated wire frame `payload` (`<= kMaxWireBytes`) under
    // non-empty valid UTF-8 `key` (`<= kMaxStateKeyBytes` = 4096 B). Fails with `kInvalidArgument`,
    // `kTooLarge`, `kTimeout`, or `kUnsupported` when state storage is not bound.
    [[nodiscard]] static auto StateSetRaw(std::string_view key, std::span<const std::byte> payload) noexcept
        -> std::expected<void, HostError>;

    // `host.result_set`: unconditionally clears any prior stored result (even if this call fails;
    // does not clear a prior `SetError()` diagnostic) and decodes wire frame `payload`
    // (`<= kMaxWireBytes`). A malformed frame records a decode error that takes precedence over
    // guest status and result-channel checks (after timeout checks) at call finalization unless
    // cleared by a subsequent `SetResultRaw()`. Fails with `kInvalidArgument`, `kTooLarge`, or
    // `kTimeout`.
    [[nodiscard]] static auto SetResultRaw(std::span<const std::byte> payload) noexcept -> std::expected<void, HostError>;

    // `host.result_error`: stores a valid UTF-8 diagnostic message (`<= kMaxWireBytes`, truncated
    // on a UTF-8 boundary to `kMaxGuestMessageBytes` = 1024 bytes in the C++ host). Note: the C API
    // copies up to `err_buf_sz - 1` bytes into a NUL-terminated buffer without UTF-8 boundary
    // preservation (1023 bytes in the server/client adapters; embedded NULs terminate C strings).
    // Fails with `kInvalidArgument` on invalid UTF-8 or `kTooLarge`.
    [[nodiscard]] static auto SetError(std::string_view message) noexcept -> std::expected<void, HostError>;

    // `host.rec_get_bin`: probed read returning the wire-encoded value of bin `bin_name`
    // (`<= kMaxBinNameBytes` valid UTF-8, no embedded NUL); checks staged cache before storage.
    // Fails with `kUnsupported`, `kNotFound`, `kInvalidArgument`, `kTooLarge`, `kStorageError`,
    // `kInternal` (conversion/encoding failure), or `kTimeout`.
    [[nodiscard]] static auto RecGetBinRaw(std::string_view bin_name, std::span<std::byte> dst) noexcept -> std::int64_t;

    // `host.rec_set_bin`: decodes `payload` (`<= kMaxWireBytes`), enforces `ValidateForAerospike()`,
    // and stages it into bin `bin_name` (`<= kMaxBinNameBytes` valid UTF-8, no embedded NUL).
    // Note: a `ValueTag::kNull` payload stages bin deletion on Aerospike server (`AS_NIL`).
    // Fails with `kUnsupported` in stream scope or without `RecordServices`, `kInvalidArgument`,
    // `kTooLarge`, or `kTimeout`.
    [[nodiscard]] static auto RecSetBinRaw(std::string_view bin_name, std::span<const std::byte> payload) noexcept
        -> std::expected<void, HostError>;

    // `host.rec_remove_bin`: stages removal of bin `bin_name` (`<= kMaxBinNameBytes` valid UTF-8,
    // no embedded NUL). Fails with `kUnsupported` in stream scope or without `RecordServices`,
    // `kInvalidArgument`, `kTooLarge`, or `kTimeout`.
    [[nodiscard]] static auto RecRemoveBin(std::string_view bin_name) noexcept -> std::expected<void, HostError>;

    // `host.rec_num_bins`: returns the number of loaded storage bins on the active record (`0` on
    // an unopened server record; does not include unapplied staged cache edits). Fails with
    // `kUnsupported`, `kNotFound` if no active stream record, `kStorageError`, or `kTimeout`.
    [[nodiscard]] static auto RecNumBins() noexcept -> std::expected<std::uint16_t, HostError>;

    // `host.rec_bin_names`: probed read returning a wire-encoded `ValueList` of loaded storage bin
    // names (does not include unapplied staged cache edits). Fails with `kUnsupported`, `kNotFound`
    // (no active stream record or unopened server record), `kTooLarge`, `kStorageError`, `kInternal`,
    // or `kTimeout`.
    [[nodiscard]] static auto RecBinNamesRaw(std::span<std::byte> dst) noexcept -> std::int64_t;

    // `host.rec_key`: probed read returning the wire-encoded user key (stored key, or client-supplied
    // key populated from the transaction message on open). Fails with `kNotFound` if absent or no
    // active stream record, `kUnsupported`, `kTooLarge`, `kStorageError`, `kInternal`, or `kTimeout`.
    [[nodiscard]] static auto RecKeyRaw(std::span<std::byte> dst) noexcept -> std::int64_t;

    // `host.rec_digest`: probed read returning the raw 20-byte RIPEMD-160 digest (`kUnsupported`,
    // `kNotFound` if no active stream record, `kInternal`, or `kTimeout`).
    [[nodiscard]] static auto RecDigestRaw(std::span<std::byte> dst) noexcept -> std::int64_t;

    // `host.rec_setname`: probed read returning raw set name bytes (not wire-framed and not UTF-8
    // validated by the raw import; use `RecSetName()` for UTF-8 validation). Fails with `kNotFound`
    // if no set name or active stream record, `kUnsupported`, `kTooLarge` (exceeds bridge cap), or
    // `kTimeout`.
    [[nodiscard]] static auto RecSetNameRaw(std::span<std::byte> dst) noexcept -> std::int64_t;

    // `host.rec_gen`: returns the record generation counter (`0` on an unopened server record;
    // fails with `kUnsupported`, `kNotFound` if no active stream record, or `kTimeout`).
    [[nodiscard]] static auto RecGen() noexcept -> std::expected<std::uint16_t, HostError>;

    // `host.rec_ttl`: returns remaining TTL in seconds (`0` if no expiration, already expired, or
    // unopened server record; fails with `kUnsupported`, `kNotFound` if no active stream record, or
    // `kTimeout`).
    [[nodiscard]] static auto RecTtl() noexcept -> std::expected<std::uint32_t, HostError>;

    // `host.rec_set_ttl`: updates the transaction record TTL in seconds (`kUnsupported` in stream
    // scope, without `RecordServices`, or in server background UDFs `FROM_IUDF`; `kTimeout`,
    // `kInternal`).
    [[nodiscard]] static auto RecSetTtl(std::uint32_t ttl) noexcept -> std::expected<void, HostError>;

    // `host.rec_drop_key`: clears the stored user key on the storage descriptor (`kUnsupported` in
    // stream scope or without `RecordServices`, `kNotFound` if the server record is not open,
    // `kStorageError`, or `kTimeout`).
    [[nodiscard]] static auto RecDropKey() noexcept -> std::expected<void, HostError>;

    // `host.rec_last_update_time`: returns last-update time in Unix epoch milliseconds (`0` if
    // unset or unopened server record). Fails with `kUnsupported`, `kNotFound` if no active stream
    // record, `kInternal` if the host timestamp exceeds `INT64_MAX`, or `kTimeout`.
    [[nodiscard]] static auto RecLastUpdateTimeMs() noexcept -> std::expected<std::uint64_t, HostError>;

    // `host.rec_size`: returns the record's storage size in bytes (`0` on an unopened server
    // record; fails with `kUnsupported`, `kNotFound` if no active stream record, or `kTimeout`).
    [[nodiscard]] static auto RecSize() noexcept -> std::expected<std::uint32_t, HostError>;

    // `host.aerospike_create`: applies currently staged bin edits to create the in-memory record
    // (`kUnsupported` in stream scope or without `RecordServices`, `kStorageError`, or `kTimeout`).
    [[nodiscard]] static auto AerospikeCreate() noexcept -> std::expected<void, HostError>;

    // `host.aerospike_update`: applies currently staged bin edits to update the in-memory record
    // (`kUnsupported` in stream scope or without `RecordServices`, `kStorageError`, or `kTimeout`).
    [[nodiscard]] static auto AerospikeUpdate() noexcept -> std::expected<void, HostError>;

    // `host.aerospike_exists`: returns whether the transaction record is open and live (may return
    // `true` after `AerospikeCreate()` before persistence, or while `AerospikeRemove()` is staged).
    // Fails with `kUnsupported` in stream scope or without `RecordServices`, or `kTimeout`.
    [[nodiscard]] static auto AerospikeExists() noexcept -> std::expected<bool, HostError>;

    // `host.aerospike_remove`: discards previously cached bin edits and stages record deletion
    // (`kUnsupported` in stream scope or without `RecordServices`, `kStorageError` if unopened or
    // staging fails, or `kTimeout`).
    [[nodiscard]] static auto AerospikeRemove() noexcept -> std::expected<void, HostError>;

    // `host.stream_scope`: returns `StreamScope::kServer` or `StreamScope::kClient` (`kUnsupported`
    // outside stream calls, or `kTimeout`).
    [[nodiscard]] static auto StreamScope() noexcept -> std::expected<aerospike::wasm::StreamScope, HostError>;

    // `host.stream_read`: probed read pulling the next stream item into `out_kind` (`StreamItemKind`)
    // and `dst`. Rejects overlap between `&out_kind` and `dst` (`kInvalidArgument`), caches
    // oversized `kValue` frames across retries, and updates the active read-only record cursor.
    // Fails with `kUnsupported` (outside stream calls or unreadable stream), `kTooLarge`,
    // `kStorageError`, `kInternal` (conversion/encoding/invalid item/missing record services), or `kTimeout`.
    [[nodiscard]] static auto StreamReadRaw(std::uint8_t& out_kind, std::span<std::byte> dst) noexcept -> std::int64_t;

    // `host.stream_write`: decodes `payload` (`<= kMaxWireBytes`), enforces `ValidateForAerospike()`,
    // and emits the value downstream. Fails with `kUnsupported` (outside stream calls or unwritable
    // stream), `kInvalidArgument`, `kTooLarge` (wire limit or failed server output write),
    // `kTimeout`, or bridge-specific `kStorageError`.
    [[nodiscard]] static auto StreamWriteRaw(std::span<const std::byte> payload) noexcept -> std::expected<void, HostError>;
};

static_assert(StateHostBridge<WasmHost>);
static_assert(ReadOnlyRecordHostBridge<WasmHost>);
static_assert(RecordHostBridge<WasmHost>);
static_assert(StreamHostBridge<WasmHost>);
static_assert(RecordStreamHostBridge<WasmHost>);

}  // namespace aerospike::wasm
