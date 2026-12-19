#pragma once

#include <cstddef>
#include <cstdint>
#include <optional>
#include <string_view>

// Numeric ABI contract shared between host (libmod_wasm) and wasm32-wasip1 guests.
namespace aerospike::wasm {

// Required return value of the guest's `abi_version` export.
// Host module validation rejects any module returning a different version.
inline constexpr std::int32_t kPluginAbiVersion = 1;

// Limits on a single binary wire frame, enforced identically by `EncodedSize`, `EncodeInto`,
// `Encode`, `Decode`, and `ValidateWireFrame`:
// - `kMaxWireDepth`: maximum container nesting depth (root is depth 0; child depth > 32 fails).
// - `kMaxWireElements`: maximum total values in one frame (root counts as 1, each list item as 1,
//   and each map entry as 2 for key + value).
// - `kMaxWireBytes`: maximum encoded frame size in bytes (4 MiB).
inline constexpr std::size_t kMaxWireDepth = 32U;
inline constexpr std::size_t kMaxWireElements = 65'536U;
inline constexpr std::size_t kMaxWireBytes = std::size_t{4U} * std::size_t{1024U} * std::size_t{1024U};

// Byte widths of little-endian wire frame headers:
inline constexpr std::size_t kWireTagBytes = 1U;      // Leading 1-byte `ValueTag` discriminator.
inline constexpr std::size_t kWireSubtypeBytes = 1U;  // 1-byte Aerospike subtype in `kTypedBlob`.
inline constexpr std::size_t kWireLengthBytes = 4U;   // 4-byte LE byte length or container count.
inline constexpr std::size_t kWireLengthPrefixedHeaderBytes =
    kWireTagBytes + kWireLengthBytes;  // Tag + length (`kString`/`kBlob`/`kGeoJson`).
inline constexpr std::size_t kWireTypedBlobHeaderBytes = kWireTagBytes + kWireSubtypeBytes + kWireLengthBytes;  // Tag + subtype + length.

// Aerospike-aligned naming, digest, and module export bounds (string limits exclude NUL).
inline constexpr std::size_t kMaxBinNameBytes = 15U;      // AS_BIN_NAME_MAX_SZ (16) - 1
inline constexpr std::size_t kRecordDigestBytes = 20U;    // CF_DIGEST_KEY_SZ
inline constexpr std::size_t kMaxModuleNameBytes = 127U;  // UDF_MAX_STRING_SZ (128) - 1
inline constexpr std::size_t kMaxEntryNameBytes = 127U;   // UDF_MAX_STRING_SZ (128) - 1
inline constexpr std::size_t kMaxModuleEntries = 256U;    // Max discovered UDF entry exports per module

// Aerospike `as_bytes_type` wire subtype constants (kept header-independent from server C headers).
// `ValidateForAerospike()` accepts the 9 particle blob subtypes (`Blob`, `Java`, `Csharp`, `Python`,
// `Ruby`, `Php`, `Erlang`, `Vector`, `Hll`) inside `TypedBlobValue`; `Undef` is unassigned, and
// scalar/container/GeoJSON values use dedicated `ValueTag` variants instead of `TypedBlobValue`.
inline constexpr std::uint8_t kBytesSubtypeUndef = 0U;     // Unspecified / invalid bytes subtype.
inline constexpr std::uint8_t kBytesSubtypeInteger = 1U;   // Scalar integer (use `ValueTag::kInt64`).
inline constexpr std::uint8_t kBytesSubtypeDouble = 2U;    // Scalar float64 (use `ValueTag::kFloat64`).
inline constexpr std::uint8_t kBytesSubtypeString = 3U;    // UTF-8 string (use `ValueTag::kString`).
inline constexpr std::uint8_t kBytesSubtypeBlob = 4U;      // Generic raw bytes (`AS_BYTES_BLOB`).
inline constexpr std::uint8_t kBytesSubtypeJava = 7U;      // Java serialized blob (`AS_BYTES_JAVA`).
inline constexpr std::uint8_t kBytesSubtypeCsharp = 8U;    // C# serialized blob (`AS_BYTES_CSHARP`).
inline constexpr std::uint8_t kBytesSubtypePython = 9U;    // Python serialized blob (`AS_BYTES_PYTHON`).
inline constexpr std::uint8_t kBytesSubtypeRuby = 10U;     // Ruby serialized blob (`AS_BYTES_RUBY`).
inline constexpr std::uint8_t kBytesSubtypePhp = 11U;      // PHP serialized blob (`AS_BYTES_PHP`).
inline constexpr std::uint8_t kBytesSubtypeErlang = 12U;   // Erlang serialized blob (`AS_BYTES_ERLANG`).
inline constexpr std::uint8_t kBytesSubtypeVector = 16U;   // Vector blob (`AS_BYTES_VECTOR`).
inline constexpr std::uint8_t kBytesSubtypeBool = 17U;     // Scalar bool (use `ValueTag::kBool`).
inline constexpr std::uint8_t kBytesSubtypeHll = 18U;      // HyperLogLog blob (`AS_BYTES_HLL`).
inline constexpr std::uint8_t kBytesSubtypeMap = 19U;      // MsgPack map bytes (use `ValueTag::kMap`).
inline constexpr std::uint8_t kBytesSubtypeList = 20U;     // MsgPack list bytes (use `ValueTag::kList`).
inline constexpr std::uint8_t kBytesSubtypeGeoJson = 23U;  // GeoJSON string (use `ValueTag::kGeoJson`).

// Severity level passed as the first argument of `host.log`. Unknown wire codes are ignored by the host.
// On Aerospike server, both `kError` and `kWarn` log at `CF_WARNING` under the `wasm` context
// (`kInfo` -> `CF_INFO`, `kDebug` -> `CF_DEBUG`).
enum class LogLevel : std::uint8_t {
    kError = 0,  // Error severity (mapped to `CF_WARNING` on server, `as_log_error` on C client).
    kWarn = 1,   // Warning severity (`CF_WARNING` on server, `as_log_warn` on C client).
    kInfo = 2,   // Informational severity (`CF_INFO` on server, `as_log_info` on C client).
    kDebug = 3,  // Debug severity (`CF_DEBUG` on server, `as_log_debug` on C client).
};

// Execution scope of a stream UDF invocation (matches Aerospike `mod_lua` scope codes).
enum class StreamScope : std::uint8_t {
    kServer = 1,  // Server-side query/scan stage; stream yields read-only records.
    kClient = 2,  // Client-side aggregation stage; stream yields wire-encoded partial values.
};

// Item kind written to `out_kind` by `host.stream_read`.
enum class StreamItemKind : std::uint8_t {
    kEnd = 0,     // End of stream reached; no further items are available.
    kRecord = 1,  // Current stream cursor is bound to a read-only record accessible via `host.rec_*`.
    kValue = 2,   // Wire-encoded value payload was returned (or requires a larger probed buffer).
};

// Negative failure codes shared across integer-returning `"host"` imports so non-negative returns
// carry success/counts/sizes and negative returns carry structured errors.
enum class HostError : std::int8_t {
    kInternal = -1,            // Host slot or runtime internal failure.
    kNotFound = -2,            // Absent key, bin, record key, set name, or active stream record.
    kInvalidArgument = -3,     // OOB range, invalid name/UTF-8, malformed wire frame, or invalid map key.
    kTooLarge = -4,            // Key, payload, bin limit, or session quota exceeded.
    kRetryLimitExceeded = -5,  // Guest-only: probed read size kept growing across retries.
    kInvalidResponse = -6,     // Guest-only: host returned an unrecognized or out-of-protocol code.
    kUnsupported = -7,         // Host capability not bound in this call context (e.g., record mutations in stream scope).
    kTimeout = -8,             // Call or transaction deadline expired.
    kStorageError = -9,        // Aerospike storage/record operation failed.
};

// Return value of every plugin entry export `(args_ptr: i32, args_len: i32) -> i32`.
// Returning `kOk` requires that the guest delivered a result via `host.result_set` with no accepted
// `host.result_error` diagnostic; the host always rejects completion if the call deadline expired,
// and when `RecordServices` is bound it additionally runs `ValidateForAerospike()` on the decoded
// result (failing with `kDecodeResultError` if invalid). Any non-`kOk` status aborts staged writes.
enum class PluginStatus : std::uint8_t {
    kOk = 0,           // Entry succeeded; result payload delivered via `host.result_set`.
    kAbiError = 1,     // Invalid ABI slice, bounds, or linear-memory invariant violation.
    kDecodeError = 2,  // Failed to decode the incoming wire argument frame.
    kEncodeError = 3,  // Failed to encode the outgoing result wire frame.
    kInvalidArgs = 4,  // UDF argument count or types did not match the handler's expectations.
    kDomainError = 5,  // Application-level error reported by UDF business logic.
    kHostError = 6,    // Unhandled `"host"` import failure propagated by the UDF.
};

// Lossless conversions from strongly typed ABI enums to their wire integer representations.
[[nodiscard]] constexpr auto ToWireCode(LogLevel level) noexcept -> std::int32_t { return static_cast<std::int32_t>(level); }

[[nodiscard]] constexpr auto ToWireCode(StreamScope scope) noexcept -> std::int32_t { return static_cast<std::int32_t>(scope); }

[[nodiscard]] constexpr auto ToWireCode(StreamItemKind kind) noexcept -> std::uint8_t { return static_cast<std::uint8_t>(kind); }

[[nodiscard]] constexpr auto ToWireCode(HostError error) noexcept -> std::int32_t { return static_cast<std::int32_t>(error); }

[[nodiscard]] constexpr auto ToWireCode(PluginStatus status) noexcept -> std::int32_t { return static_cast<std::int32_t>(status); }

// Parses wire integer codes into ABI enums.
// Optional-returning parsers return `std::nullopt` for unrecognized wire values.
// `HostErrorFromWireCode` maps any unrecognized or non-negative code to `HostError::kInvalidResponse`.
[[nodiscard]] auto LogLevelFromWireCode(std::int32_t code) noexcept -> std::optional<LogLevel>;
[[nodiscard]] auto StreamScopeFromWireCode(std::int32_t code) noexcept -> std::optional<StreamScope>;
[[nodiscard]] auto StreamItemKindFromWireCode(std::uint8_t code) noexcept -> std::optional<StreamItemKind>;
[[nodiscard]] auto HostErrorFromWireCode(std::int64_t code) noexcept -> HostError;
[[nodiscard]] auto PluginStatusFromWireCode(std::int32_t code) noexcept -> std::optional<PluginStatus>;

// Returns static, non-owning human-readable labels for logging and diagnostics.
[[nodiscard]] auto ToString(LogLevel level) noexcept -> std::string_view;
[[nodiscard]] auto ToString(StreamScope scope) noexcept -> std::string_view;
[[nodiscard]] auto ToString(StreamItemKind kind) noexcept -> std::string_view;
[[nodiscard]] auto ToString(HostError error) noexcept -> std::string_view;
[[nodiscard]] auto ToString(PluginStatus status) noexcept -> std::string_view;

}  // namespace aerospike::wasm
