#pragma once

#include <cstddef>
#include <cstdint>
#include <optional>
#include <string_view>

// Numeric ABI contract shared between host (libmod_wasm) and wasm32-wasip1 guests.
namespace aerospike::wasm {

// Required return value of the guest's `abi_version` export.
inline constexpr std::int32_t kPluginAbiVersion = 1;

// Limits on one wire frame, enforced by every encode, decode, and validate path.
inline constexpr std::size_t kMaxWireDepth = 32U;
inline constexpr std::size_t kMaxWireElements = 65'536U;
inline constexpr std::size_t kMaxWireBytes = std::size_t{4U} * std::size_t{1024U} * std::size_t{1024U};

// Encoded wire header sizes.
inline constexpr std::size_t kWireTagBytes = 1U;
inline constexpr std::size_t kWireSubtypeBytes = 1U;
inline constexpr std::size_t kWireLengthBytes = 4U;
inline constexpr std::size_t kWireLengthPrefixedHeaderBytes = kWireTagBytes + kWireLengthBytes;
inline constexpr std::size_t kWireTypedBlobHeaderBytes = kWireTagBytes + kWireSubtypeBytes + kWireLengthBytes;

// Aerospike-aligned naming and digest bounds (excluding NUL terminator).
inline constexpr std::size_t kMaxBinNameBytes = 15U;     // AS_BIN_NAME_MAX_SZ (16) - 1
inline constexpr std::size_t kRecordDigestBytes = 20U;   // CF_DIGEST_KEY_SZ
inline constexpr std::size_t kMaxModuleNameBytes = 127U; // UDF_MAX_STRING_SZ (128) - 1
inline constexpr std::size_t kMaxEntryNameBytes = 127U;  // UDF_MAX_STRING_SZ (128) - 1
inline constexpr std::size_t kMaxModuleEntries = 256U;

// Aerospike `as_bytes_type` wire subtype constants (kept header-independent from server C headers).
inline constexpr std::uint8_t kBytesSubtypeUndef = 0U;
inline constexpr std::uint8_t kBytesSubtypeInteger = 1U;
inline constexpr std::uint8_t kBytesSubtypeDouble = 2U;
inline constexpr std::uint8_t kBytesSubtypeString = 3U;
inline constexpr std::uint8_t kBytesSubtypeBlob = 4U;
inline constexpr std::uint8_t kBytesSubtypeJava = 7U;
inline constexpr std::uint8_t kBytesSubtypeCsharp = 8U;
inline constexpr std::uint8_t kBytesSubtypePython = 9U;
inline constexpr std::uint8_t kBytesSubtypeRuby = 10U;
inline constexpr std::uint8_t kBytesSubtypePhp = 11U;
inline constexpr std::uint8_t kBytesSubtypeErlang = 12U;
inline constexpr std::uint8_t kBytesSubtypeVector = 16U;
inline constexpr std::uint8_t kBytesSubtypeBool = 17U;
inline constexpr std::uint8_t kBytesSubtypeHll = 18U;
inline constexpr std::uint8_t kBytesSubtypeMap = 19U;
inline constexpr std::uint8_t kBytesSubtypeList = 20U;
inline constexpr std::uint8_t kBytesSubtypeGeoJson = 23U;

// First argument of `host.log`. Unknown integers are ignored by the host.
enum class LogLevel : std::uint8_t {
    kError = 0,
    kWarn = 1,
    kInfo = 2,
    kDebug = 3,
};

// Execution scope of a stream UDF invocation (matches Aerospike mod_lua scope values).
enum class StreamScope : std::uint8_t {
    kServer = 1,
    kClient = 2,
};

// Item kind written to `out_kind` by `host.stream_read`.
enum class StreamItemKind : std::uint8_t {
    kEnd = 0,
    kRecord = 1,
    kValue = 2,
};

// Negative failure codes shared across all `"host"` imports so non-negative returns carry
// success/counts/sizes and negative returns carry structured errors.
enum class HostError : std::int8_t {
    kInternal = -1,            // host slot or runtime internal failure
    kNotFound = -2,            // absent key, bin, record key, or set name
    kInvalidArgument = -3,     // OOB range, invalid name/UTF-8, malformed frame, invalid Aerospike map key
    kTooLarge = -4,            // key, payload, bin limit, or quota exceeded
    kRetryLimitExceeded = -5,  // guest-only: probed read size grew across retries
    kInvalidResponse = -6,     // guest-only: host returned an out-of-protocol code
    kUnsupported = -7,         // host capability not bound in this call context
    kTimeout = -8,             // call/transaction deadline expired
    kStorageError = -9,        // Aerospike storage/record operation failed
};

// Return value of every plugin entry export `(i32, i32) -> i32`.
// `kOk` promises a result was sent via `host.result_set` and no error via `host.result_error`.
enum class PluginStatus : std::uint8_t {
    kOk = 0,
    kAbiError = 1,
    kDecodeError = 2,
    kEncodeError = 3,
    kInvalidArgs = 4,
    kDomainError = 5,
    kHostError = 6,
};

[[nodiscard]] constexpr auto ToWireCode(LogLevel level) noexcept -> std::int32_t { return static_cast<std::int32_t>(level); }

[[nodiscard]] constexpr auto ToWireCode(StreamScope scope) noexcept -> std::int32_t { return static_cast<std::int32_t>(scope); }

[[nodiscard]] constexpr auto ToWireCode(StreamItemKind kind) noexcept -> std::uint8_t { return static_cast<std::uint8_t>(kind); }

[[nodiscard]] constexpr auto ToWireCode(HostError error) noexcept -> std::int32_t { return static_cast<std::int32_t>(error); }

[[nodiscard]] constexpr auto ToWireCode(PluginStatus status) noexcept -> std::int32_t { return static_cast<std::int32_t>(status); }

[[nodiscard]] auto LogLevelFromWireCode(std::int32_t code) noexcept -> std::optional<LogLevel>;
[[nodiscard]] auto StreamScopeFromWireCode(std::int32_t code) noexcept -> std::optional<StreamScope>;
[[nodiscard]] auto StreamItemKindFromWireCode(std::uint8_t code) noexcept -> std::optional<StreamItemKind>;
[[nodiscard]] auto HostErrorFromWireCode(std::int64_t code) noexcept -> HostError;
[[nodiscard]] auto PluginStatusFromWireCode(std::int32_t code) noexcept -> std::optional<PluginStatus>;

[[nodiscard]] auto ToString(LogLevel level) noexcept -> std::string_view;
[[nodiscard]] auto ToString(StreamScope scope) noexcept -> std::string_view;
[[nodiscard]] auto ToString(StreamItemKind kind) noexcept -> std::string_view;
[[nodiscard]] auto ToString(HostError error) noexcept -> std::string_view;
[[nodiscard]] auto ToString(PluginStatus status) noexcept -> std::string_view;

}  // namespace aerospike::wasm
