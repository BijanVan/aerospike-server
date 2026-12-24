#pragma once

#include <array>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <expected>
#include <filesystem>
#include <functional>
#include <initializer_list>
#include <map>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "plugin_abi.h"
#include "wire_value.h"

// Host-side C++23 WebAssembly UDF runtime: Wasmtime engine/linker management, module registry,
// per-call host/record/stream service interfaces, single-slot `PluginHost`, and thread-affine
// `PluginWorker` warm slot pools.
namespace aerospike::wasm {

// Maximum byte length of a key passed to `host.state_get` / `host.state_set` (4 KiB).
inline constexpr std::size_t kMaxStateKeyBytes = 4'096U;
// Maximum UTF-8 byte length retained for guest `host.log` and `host.result_error` messages (1 KiB).
inline constexpr std::size_t kMaxGuestMessageBytes = 1'024U;
// Default maximum byte length of sanitized module errors stored in `ModuleStatusInfo::error`.
inline constexpr std::size_t kMaxModuleErrorBytes = 256U;
// Default per-slot linear memory limit and Wasmtime virtual reservation (64 MiB).
inline constexpr std::size_t kDefaultSlotMemoryLimitBytes = std::size_t{64U} * 1'024U * 1'024U;
// Default Wasmtime guard region size per linear memory (64 KiB).
inline constexpr std::size_t kDefaultMemoryGuardSizeBytes = std::size_t{64U} * 1'024U;
// Default maximum input `.wasm`, `.wat` text, or WAT-compiled `.wasm` binary size (16 MiB).
inline constexpr std::size_t kDefaultMaxModuleBytes = std::size_t{16U} * 1'024U * 1'024U;
// Default `SessionState` log record count cap (`0` disables).
inline constexpr std::size_t kDefaultMaxLogRecords = 1'024U;
// Default `SessionState` cumulative log byte cap (1 MiB; `0` disables).
inline constexpr std::size_t kDefaultMaxLogBytes = std::size_t{1U} * 1'024U * 1'024U;
// Default `SessionState` key/value entry count cap for guest `state_set` (`0` disables).
inline constexpr std::size_t kDefaultMaxStateEntries = 65'536U;
// Default `SessionState` cumulative key+value byte cap for guest `state_set` (64 MiB; `0` disables).
inline constexpr std::size_t kDefaultMaxStateBytes = std::size_t{64U} * 1'024U * 1'024U;
// Default maximum number of concurrently published modules in a `PluginRuntime`.
inline constexpr std::size_t kDefaultMaxModules = 64U;
// Default bounded LRU warm slot cache capacity per `PluginWorker` (`0` disables eviction cap).
inline constexpr std::size_t kDefaultMaxSlotsPerWorker = 16U;
// Default consecutive idle epoch ticks before the background ticker thread parks itself.
inline constexpr std::uint64_t kDefaultTickerIdleTicks = 1'000U;
// Default Wasmtime epoch increment interval (1 ms).
inline constexpr auto kDefaultTick = std::chrono::milliseconds{1};
// Default timeout for module instantiation, `_initialize`, `abi_version`, and publish probe (1 s).
inline constexpr auto kDefaultInitTimeout = std::chrono::seconds{1};
// Default per-call execution timeout when `CallOptions` specifies neither deadline nor timeout (1 s).
inline constexpr auto kDefaultCallTimeout = std::chrono::seconds{1};

// Error categories produced during runtime creation, module validation/publishing, and slot init.
enum class HostInitErrorKind : std::uint8_t {
    kInvalidOptions,  // Invalid `PluginRuntimeOptions`, `ModuleContract` (including > `kMaxModuleEntries` allowlist or duplicate names), or
                      // null runtime.
    kEngineError,     // Failed to create the hardened Wasmtime `Engine`.
    kFileReadError,   // Module file could not be opened, was empty, or failed to read.
    kModuleTooLarge,  // Input `.wasm`, `.wat` text, or WAT-compiled `.wasm` binary exceeded `max_module_bytes`.
    kInvalidModuleName,       // Module name empty, > `kMaxModuleNameBytes`, invalid UTF-8, or contains NUL.
    kRegistryFull,            // Live module count reached `PluginRuntimeOptions::max_modules`.
    kCompileError,            // Wasmtime Cranelift compilation or WAT parsing failed.
    kLinkError,               // Pre-linking failed (e.g., unsatisfied or mistyped module imports).
    kBudgetExhausted,         // Global `memory_budget_bytes` could not reserve the slot's memory ceiling.
    kInstantiateError,        // Store creation, instantiation, or probe `alloc` sanity check failed.
    kMissingExport,           // Required ABI export (`memory`, `_initialize`, `abi_version`, `alloc`, `dealloc`) or contract entry missing.
    kInvalidExportSignature,  // Export kind, signature, discovered entry name, or discovered entry count (> `kMaxModuleEntries`) invalid.
    kInitializeTrap,          // Guest `_initialize`, `abi_version`, or validation/publish probe `alloc` trapped.
    kAbiVersionMismatch,      // Guest `abi_version` returned a value other than `kPluginAbiVersion`.
    kTimeout,                 // Instantiation, `_initialize`, `abi_version`, or probe exceeded `init_timeout` / deadline.
};

// Structured initialization, validation, or publish error.
struct HostInitError {
    HostInitErrorKind kind = HostInitErrorKind::kInstantiateError;  // Failure category.
    std::string message;                                            // Human-readable diagnostic text.
};

// Error categories produced when invoking a plugin entry or guest memory helper.
enum class PluginCallErrorKind : std::uint8_t {
    kReentrantCall,      // Concurrent/reentrant call on `PluginHost`/`PluginWorker` (atomic gate) or same-thread reentrant `HostServices`.
    kModuleNotFound,     // Target module is not currently published in the runtime's live table.
    kUnsupportedEntry,   // Target entry is not exported or not authorized by the module's `ModuleContract`.
    kEncodeArgsError,    // Failed to wire-encode the positional argument `ValueList`.
    kAllocationFailed,   // Guest scratch `alloc` returned `0` during `Call()` (traps -> `kTrap`/`kTimeout`, invalid range ->
                         // `kMemoryOutOfBounds`).
    kMemoryOutOfBounds,  // Guest memory pointer/range fell outside linear memory or memory was unavailable.
    kTrap,               // Guest Wasm execution trapped (slot is evicted/destroyed).
    kTimeout,            // Call deadline or `HostServices::DeadlineExpired()` triggered (slot evicted if crossing occurred).
    kSlotUnavailable,    // Lazy slot creation failed (see `PluginCallError::init_error` for underlying cause).
    kInvalidStatusCode,  // Guest entry returned an integer outside `PluginStatus`.
    kGuestError,         // Guest entry returned a non-`kOk` `PluginStatus` (see `status` and `message`).
    kInvalidResultChannel,  // Guest returned `kOk` with no accepted result (missing or rejected `result_set`) or with a conflicting
                            // `result_error`.
    kDecodeResultError,     // Host failed to decode `result_set` wire bytes or `ValidateForAerospike()` failed (when `RecordServices` is
                            // bound).
};

// Structured execution error returned by `PluginHost` and `PluginWorker` calls.
struct PluginCallError {
    PluginCallErrorKind kind = PluginCallErrorKind::kGuestError;  // Failure category.
    std::optional<PluginStatus> status;  // Set for `kGuestError`, and for `kInvalidResultChannel`/`kDecodeResultError` when recognized.
    std::optional<HostInitError> init_error;  // Set when `kind == kSlotUnavailable`.
    std::string message;  // Diagnostic message (`ToString(status)` if guest returned `kGuestError` without a diagnostic).
};

// Single log message captured by `SessionState::Log()`.
struct HostLogRecord {
    LogLevel level = LogLevel::kInfo;  // Severity passed to `host.log` or `SessionState::Log()`.
    std::string message;  // Message text (UTF-8-validated & truncated to `kMaxGuestMessageBytes` for guest `host.log`; verbatim for direct
                          // C++ calls).
};

// Custom wall-clock provider returning milliseconds since Unix epoch for `SessionState::NowMs()`.
using ClockFn = std::function<std::int64_t()>;
// Custom 64-bit entropy provider for `SessionState::RandomU64()`.
using RandomU64Fn = std::function<std::expected<std::uint64_t, HostError>()>;
// Test/instrumentation hook overriding `host.state_get` when returning a value (raw probed result or negative `HostError`).
// `call_index` is 1-based per invocation; `key` and `dst` are borrowed only for the callback duration.
using StateGetHook = std::function<std::optional<std::int64_t>(std::string_view key, std::span<std::byte> dst, std::size_t call_index)>;
// Test/instrumentation hook intercepting `host.state_set`; returning a `HostError` aborts the write with that error.
// `key` and `payload` are borrowed only for the callback duration.
using StateSetHook = std::function<std::optional<HostError>(std::string_view key, std::span<const std::byte> payload)>;
// Test/instrumentation hook intercepting `host.result_set`; returning a `HostError` rejects delivery with that error.
// `payload` is borrowed only for the callback duration.
using ResultSetHook = std::function<std::optional<HostError>(std::span<const std::byte> payload)>;
// Test/instrumentation hook intercepting `host.result_error`; returning a `HostError` rejects diagnostic delivery.
// `message` is borrowed only for the callback duration.
using ResultErrorHook = std::function<std::optional<HostError>(std::string_view message)>;

// Optional protocol interception hooks installed on `SessionState` (primarily for testing and fault injection).
struct HostHooks {
    StateGetHook on_state_get;        // Overrides `host.state_get` (1-based `call_index`; `std::nullopt` falls through to KV store).
    StateSetHook on_state_set;        // Intercepts `host.state_set` after quota checks (`std::nullopt` commits to KV store).
    ResultSetHook on_result_set;      // Intercepts `host.result_set` after wire decoding (`std::nullopt` accepts result).
    ResultErrorHook on_result_error;  // Intercepts `host.result_error` after UTF-8 truncation (`std::nullopt` records error).
};

// Configuration for `PluginRuntime::Create()`. Invalid values fail with `HostInitErrorKind::kInvalidOptions`.
struct PluginRuntimeOptions {
    std::chrono::nanoseconds tick = kDefaultTick;  // Epoch ticker period; must be > 0.
    // Timeout for validation/publish probes and initial `PluginHost` creation; must be > 0.
    // Note: lazy `PluginHost` recreation and `PluginWorker` cache-miss slot creation use the resolved call deadline instead.
    std::chrono::nanoseconds init_timeout = kDefaultInitTimeout;
    std::chrono::nanoseconds call_timeout = kDefaultCallTimeout;         // Default per-call timeout; must be > 0.
    std::uint64_t ticker_idle_ticks = kDefaultTickerIdleTicks;           // Idle ticks before parking ticker; must be > 0.
    std::size_t slot_memory_limit_bytes = kDefaultSlotMemoryLimitBytes;  // Per-slot linear memory limit in [1, INT64_MAX].
    // Wasmtime guard region size per linear memory (paired with memory_reservation = slot_memory_limit_bytes); must be <= INT64_MAX.
    std::size_t memory_guard_size_bytes = kDefaultMemoryGuardSizeBytes;
    // Sum of reserved memory ceilings across all live slots; `0` disables the global cap.
    std::size_t memory_budget_bytes = 0U;
    std::size_t max_module_bytes = kDefaultMaxModuleBytes;  // Max `.wasm`/`.wat` input size in [1, INT64_MAX].
    std::size_t max_modules = kDefaultMaxModules;           // Max live published modules; must be > 0.
    // Bounded LRU slot retention per `PluginWorker`; `0` disables the per-worker eviction cap.
    std::size_t max_slots_per_worker = kDefaultMaxSlotsPerWorker;
    // Maximum concurrent validation/publish probe stores (bounds peak probe memory independently of serving budget); must be > 0.
    std::size_t max_concurrent_probes = 4U;
};

// Wrapper distinguishing WebAssembly text format (WAT) source strings from raw `.wasm` byte spans.
struct WatSource {
    std::string_view text;  // Non-owning view of WAT source text (validated against `max_module_bytes`).
};

// Entry authorization mode used by `ModuleContract`.
enum class ContractMode : std::uint8_t {
    kAllowlist = 0U,        // Only explicitly listed entries are authorized; required entries must be exported.
    kDiscoverExports = 1U,  // Dynamically authorize all non-reserved `(i32, i32) -> i32` function exports (up to `kMaxModuleEntries`).
};

// Single entry authorization rule in `ContractMode::kAllowlist`.
struct ModuleEntrySpec {
    std::string name;      // Export name: 1..`kMaxEntryNameBytes` valid UTF-8, no NUL, not a reserved ABI export.
    bool required = true;  // When true, missing export fails validation with `kMissingExport`; if present, optional exports must still have
                           // `(i32, i32) -> i32`.
};

// Entry-export authorization contract validated during module compilation/loading.
// Default-constructed `ModuleContract` is fail-closed (`kAllowlist` with zero authorized entries).
// Allowlist contracts permit at most `kMaxModuleEntries` unique non-reserved entry names (else
// `kInvalidOptions`); `kDiscoverExports` requires `entries` to be empty.
struct ModuleContract {
    ContractMode mode = ContractMode::kAllowlist;  // Authorization strategy (`kAllowlist` vs `kDiscoverExports`).
    std::vector<ModuleEntrySpec> entries;          // Explicit allowlist rules (must be empty when `mode == kDiscoverExports`).

    // Builds an allowlist contract requiring every listed entry name to be exported with `(i32, i32) -> i32`.
    [[nodiscard]] static auto Require(std::initializer_list<std::string_view> names) -> ModuleContract;
    // Builds an allowlist contract authorizing any of the listed entry names that are exported (none required; present ones must match
    // `(i32, i32) -> i32`).
    [[nodiscard]] static auto AllowOptional(std::initializer_list<std::string_view> names) -> ModuleContract;
    // Builds a discovery contract authorizing all non-reserved `(i32, i32) -> i32` function exports.
    [[nodiscard]] static auto DiscoverAll() -> ModuleContract;
};

// Metadata returned by `PluginRuntime::Validate*()` on successful non-publishing validation.
struct ValidatedModuleInfo {
    // Effective per-slot memory reservation (min of module max memory and `slot_memory_limit_bytes`).
    std::size_t memory_ceiling_bytes = 0U;
    std::vector<std::string> exported_entries;  // Authorized UDF entry names discovered/verified in the module.
    std::string sha256;                         // Lowercase hex SHA-256 digest of the input `.wasm` binary bytes.
};

// Recorded serving health of a tracked module stem in `PluginRuntime`.
enum class ModuleHealth : std::uint8_t {
    kOk = 0U,      // Stem is recorded healthy and actively serving (note: failed `Publish*()` leaves prior health untouched).
    kFailed = 1U,  // Recorded failed via `RegisterFile()` or `RecordFileFailed()` (a previously serving artifact may still be retained).
};

// Point-in-time status snapshot for one module stem reported by `ModuleStatus()` / `ListModuleStatus()`.
struct ModuleStatusInfo {
    std::string name;                        // Module stem (without `.wasm` extension).
    ModuleHealth state = ModuleHealth::kOk;  // Recorded module health (`kOk` or `kFailed`).
    bool file_stale = false;          // True when marked via `RecordFileFailed()`; prevents `RenewCache()` from reloading stale disk bytes.
    std::uint64_t generation = 0ULL;  // Generation of the currently serving artifact (`0` if never successfully published).
    std::string serving_sha256;       // Lowercase hex SHA-256 of the serving `.wasm` binary (empty if none is serving).
    std::string error;                // Sanitized diagnostic from the latest failure (empty when `state == kOk`).
};

// Module stem + entry export name pair passed to `PluginWorker::Call()`.
struct CallTarget {
    std::string_view module;  // Published module stem name.
    std::string_view entry;   // Exported UDF function name.
};

// Optional per-call deadline / timeout override (e.g., Aerospike transaction `tr->end_time`).
// When both `deadline` and `timeout` are set, the earlier effective deadline wins; when neither is
// set, `PluginRuntimeOptions::call_timeout` is used. Note: an explicitly supplied `timeout <= 0`
// expires immediately (unlike the C API, where `0` selects the runtime default).
struct CallOptions {
    std::optional<std::chrono::steady_clock::time_point> deadline;  // Absolute steady-clock deadline.
    std::optional<std::chrono::nanoseconds> timeout;                // Relative timeout from call start (`<= 0` expires immediately).
};

// Resource caps enforced by `SessionState` on guest-initiated `host.log` and `host.state_set` calls.
// Setting any field to `0` disables that cap. Host-side `SetStateRaw`/`SetStateValue` bypass these caps.
struct SessionQuotas {
    std::size_t max_log_records = kDefaultMaxLogRecords;      // Max buffered log records before dropping (`0` = unlimited).
    std::size_t max_log_bytes = kDefaultMaxLogBytes;          // Max cumulative buffered log bytes before dropping (`0` = unlimited).
    std::size_t max_state_entries = kDefaultMaxStateEntries;  // Max guest KV state entries (`0` = unlimited).
    std::size_t max_state_bytes = kDefaultMaxStateBytes;      // Max cumulative guest KV key+value bytes (`0` = unlimited).
};

namespace detail {
struct RuntimeAccess;
}  // namespace detail

// Thread-safe shared WebAssembly runtime owning the hardened Wasmtime `Engine`, pre-registered
// host/WASI `Linker`, background epoch ticker thread, global memory budget, and versioned module
// registry. Non-copyable and non-movable (managed via `std::shared_ptr<PluginRuntime>`). One
// `PluginRuntime` serves many thread-affine `PluginWorker`s concurrently; all public methods are
// safe to call from multiple threads.
class PluginRuntime {
   public:
    // Stops and joins the background epoch ticker thread before tearing down the engine and linker.
    ~PluginRuntime();
    PluginRuntime(const PluginRuntime&) = delete;
    auto operator=(const PluginRuntime&) -> PluginRuntime& = delete;
    PluginRuntime(PluginRuntime&&) = delete;
    auto operator=(PluginRuntime&&) -> PluginRuntime& = delete;

    // Validates `options`, creates the hardened Wasmtime engine and linker, starts the epoch ticker,
    // and returns a shared runtime handle (`HostInitErrorKind::kInvalidOptions`/`kEngineError`/`kLinkError`).
    [[nodiscard]] static auto Create(PluginRuntimeOptions options = {}) -> std::expected<std::shared_ptr<PluginRuntime>, HostInitError>;

    // Non-publishing validation of raw `.wasm` bytes: compiles, pre-links, inspects exports against
    // `contract`, and runs an instantiation/`_initialize`/`abi_version`/`alloc` probe within
    // `init_timeout` (bounded by `max_concurrent_probes`) without mutating the live table or status.
    [[nodiscard]] auto Validate(std::span<const std::byte> wasm_bytes, const ModuleContract& contract = {}) const
        -> std::expected<ValidatedModuleInfo, HostInitError>;
    // Reads `wasm_path` (up to `max_module_bytes`) and validates it without publishing.
    [[nodiscard]] auto ValidateFile(const std::filesystem::path& wasm_path, const ModuleContract& contract = {}) const
        -> std::expected<ValidatedModuleInfo, HostInitError>;
    // Compiles WAT source and validates it without publishing.
    [[nodiscard]] auto ValidateWat(WatSource wat, const ModuleContract& contract = {}) const
        -> std::expected<ValidatedModuleInfo, HostInitError>;

    // Compiles, probes, and atomically publishes raw `.wasm` bytes under `name`, sweeping idle
    // workers' stale slots and returning the new monotonic module generation. On error, leaves
    // existing live state and failure status untouched.
    [[nodiscard]] auto Publish(std::string_view name, std::span<const std::byte> wasm_bytes, const ModuleContract& contract = {})
        -> std::expected<std::uint64_t, HostInitError>;
    // Reads `wasm_path` and publishes under `name` without altering failure state on error.
    [[nodiscard]] auto PublishFile(std::string_view name, const std::filesystem::path& wasm_path, const ModuleContract& contract = {})
        -> std::expected<std::uint64_t, HostInitError>;
    // Compiles WAT source and publishes under `name` without altering failure state on error.
    [[nodiscard]] auto PublishWat(std::string_view name, WatSource wat, const ModuleContract& contract = {})
        -> std::expected<std::uint64_t, HostInitError>;

    // SMD-aligned file registration: validates caller preconditions (`name`, `contract`) without
    // mutating state; for valid preconditions, on read/compile/link/probe/capacity failure, records
    // `name` as failed (`state = kFailed`, `file_stale = false`) so fail-closed ownership is
    // retained while preserving any previously serving artifact and its `serving_sha256`.
    [[nodiscard]] auto RegisterFile(std::string_view name, const std::filesystem::path& wasm_path, const ModuleContract& contract = {})
        -> std::expected<std::uint64_t, HostInitError>;

    // Records an SMD delivery/file-write failure for `name` (`state = kFailed`, `file_stale = true`,
    // sanitized `message`) while preserving fail-closed ownership and any previously serving artifact.
    // Fails with `HostInitErrorKind::kInvalidModuleName` if `name` is invalid.
    [[nodiscard]] auto RecordFileFailed(std::string_view name, std::string_view message) -> std::expected<void, HostInitError>;

    // Removes `name` from both the live table and module status map, sweeping idle workers' cached
    // slots. Returns true if `name` existed (published or failed/stale), false if absent.
    auto Unpublish(std::string_view name) -> bool;
    // Removes all modules and status entries and sweeps idle workers' cached slots.
    auto UnpublishAll() -> void;

    // Assigns fresh monotonic generations to all live modules (forcing warm slots to recycle) and
    // retries `RegisterFile()` for failed modules whose `file_stale` is false and whose stored
    // source path is non-empty (rechecked under `mutation_seq` against ABA races). Returns the
    // resulting `TableVersion()`.
    auto RenewCache() -> std::uint64_t;

    // Returns the immutable options snapshot this runtime was created with.
    [[nodiscard]] auto Options() const noexcept -> const PluginRuntimeOptions&;
    // Returns true while the background epoch ticker thread is parked due to inactivity.
    [[nodiscard]] auto TickerParked() const noexcept -> bool;
    // Returns the cumulative number of Wasmtime epoch increments performed since creation.
    [[nodiscard]] auto EpochTicks() const noexcept -> std::uint64_t;
    // Returns the configured global memory budget in bytes (`0` = unlimited).
    [[nodiscard]] auto MemoryBudgetBytes() const noexcept -> std::size_t;
    // Returns total bytes currently reserved across all live `PluginSlot`s.
    [[nodiscard]] auto ReservedMemoryBytes() const noexcept -> std::size_t;
    // Returns the monotonically increasing module-table version number.
    [[nodiscard]] auto TableVersion() const noexcept -> std::uint64_t;
    // Returns the number of currently live published modules in the active table.
    [[nodiscard]] auto ModuleCount() const -> std::size_t;
    // Returns the live generation of `name`, or `std::nullopt` if `name` is not currently serving.
    [[nodiscard]] auto ModuleGeneration(std::string_view name) const -> std::optional<std::uint64_t>;
    // Returns true if `name` is held by this runtime (published OR failed/stale — fail-closed ownership).
    [[nodiscard]] auto HasModule(std::string_view name) const -> bool;
    // Returns the status record for `name` in O(1), or `std::nullopt` if `name` is unknown.
    [[nodiscard]] auto ModuleStatus(std::string_view name) const -> std::optional<ModuleStatusInfo>;
    // Returns status snapshots for all tracked modules sorted lexicographically by `name`.
    [[nodiscard]] auto ListModuleStatus() const -> std::vector<ModuleStatusInfo>;

   private:
    class Impl;

    struct PrivateTag {};
    friend struct detail::RuntimeAccess;

   public:
    // Internal constructor gated by `PrivateTag`; callers must use `PluginRuntime::Create()`.
    PluginRuntime(PrivateTag tag, std::unique_ptr<Impl> impl) noexcept;

   private:
    std::unique_ptr<Impl> impl_;
};

// Configuration passed to `PluginHost::FromFile()` / `FromBytes()` / `FromWat()` and `SessionState`.
struct PluginHostOptions {
    ClockFn clock;                                                             // Optional custom clock for `SessionState::NowMs()`.
    RandomU64Fn random_u64;                                                    // Optional custom entropy provider for `SessionState::RandomU64()`.
    std::map<std::string, std::vector<std::byte>, std::less<>> initial_state;  // Initial raw KV entries merged into `SessionState`.
    HostHooks hooks;                                                           // Optional protocol interception hooks.
    std::shared_ptr<PluginRuntime> runtime;  // Shared runtime to reuse; if null, creates one from `runtime_options`.
    PluginRuntimeOptions runtime_options;    // Used only when `runtime == nullptr`.
    SessionQuotas quotas;                    // Guest log/state quotas enforced by `SessionState`.
    ModuleContract entry_contract;           // Entry authorization contract (fail-closed by default).
};

namespace detail {

class CallProtocolObserver {
   public:
    virtual ~CallProtocolObserver() = default;
    CallProtocolObserver(const CallProtocolObserver&) = delete;
    auto operator=(const CallProtocolObserver&) -> CallProtocolObserver& = delete;
    CallProtocolObserver(CallProtocolObserver&&) = delete;
    auto operator=(CallProtocolObserver&&) -> CallProtocolObserver& = delete;

    virtual auto OnClearDiagnostic() noexcept -> void = 0;
    [[nodiscard]] virtual auto OnStateGetRaw(std::string_view key, std::span<std::byte> dst, std::size_t call_index)
        -> std::optional<std::int64_t> = 0;
    [[nodiscard]] virtual auto OnResultSet(std::span<const std::byte> payload) -> std::optional<HostError> = 0;
    [[nodiscard]] virtual auto OnResultError(std::string_view message) -> std::optional<HostError> = 0;

   protected:
    CallProtocolObserver() = default;
};

struct HostServicesAccess;

}  // namespace detail

// Per-call Aerospike record and storage lifecycle interface bound to a slot while a record or
// server-side stream UDF executes. Non-copyable and non-movable; implementations are invoked
// synchronously on the calling thread, and returning `HostError::kTimeout` marks the active call
// timed out.
class RecordServices {
   public:
    virtual ~RecordServices() = default;
    RecordServices(const RecordServices&) = delete;
    auto operator=(const RecordServices&) -> RecordServices& = delete;
    RecordServices(RecordServices&&) = delete;
    auto operator=(RecordServices&&) -> RecordServices& = delete;

    // Reads bin `bin_name` (validated UTF-8, `<= kMaxBinNameBytes`, no NUL); `kNotFound` if absent.
    [[nodiscard]] virtual auto GetBin(std::string_view bin_name) -> std::expected<Value, HostError> = 0;
    // Stages Aerospike-validated `value` into bin `bin_name` (record UDFs only).
    [[nodiscard]] virtual auto SetBin(std::string_view bin_name, const Value& value) -> std::expected<void, HostError> = 0;
    // Stages deletion of bin `bin_name` (record UDFs only).
    [[nodiscard]] virtual auto RemoveBin(std::string_view bin_name) -> std::expected<void, HostError> = 0;
    // Returns the number of bins on the active record.
    [[nodiscard]] virtual auto NumBins() -> std::expected<std::uint16_t, HostError> = 0;
    // Returns all bin names on the active record.
    [[nodiscard]] virtual auto BinNames() -> std::expected<std::vector<std::string>, HostError> = 0;

    // Returns the record's stored user key (`kNotFound` if absent).
    [[nodiscard]] virtual auto Key() -> std::expected<Value, HostError> = 0;
    // Returns the record's fixed 20-byte RIPEMD-160 digest.
    [[nodiscard]] virtual auto Digest() -> std::expected<std::array<std::byte, kRecordDigestBytes>, HostError> = 0;
    // Returns the record's set name (`kNotFound` if absent).
    [[nodiscard]] virtual auto SetName() -> std::expected<std::string, HostError> = 0;
    // Returns the record generation counter.
    [[nodiscard]] virtual auto Gen() -> std::expected<std::uint16_t, HostError> = 0;
    // Returns the record's remaining TTL in seconds (`0` if no expiration).
    [[nodiscard]] virtual auto Ttl() -> std::expected<std::uint32_t, HostError> = 0;
    // Stages a new write-side TTL in seconds (record UDFs only).
    [[nodiscard]] virtual auto SetTtl(std::uint32_t ttl) -> std::expected<void, HostError> = 0;
    // Drops the stored user key from the record (record UDFs only).
    [[nodiscard]] virtual auto DropKey() -> std::expected<void, HostError> = 0;
    // Returns the record's last-update timestamp in Unix epoch milliseconds (`0` if unset).
    [[nodiscard]] virtual auto LastUpdateTimeMs() -> std::expected<std::uint64_t, HostError> = 0;
    // Returns the record's storage size in bytes.
    [[nodiscard]] virtual auto Size() -> std::expected<std::uint32_t, HostError> = 0;

    // Marks staged record edits for creation (record UDFs only).
    [[nodiscard]] virtual auto Create() -> std::expected<void, HostError> = 0;
    // Marks staged record edits for update (record UDFs only).
    [[nodiscard]] virtual auto Update() -> std::expected<void, HostError> = 0;
    // Returns true if the target record exists in storage (record UDFs only).
    [[nodiscard]] virtual auto Exists() -> std::expected<bool, HostError> = 0;
    // Marks the target record for deletion (record UDFs only).
    [[nodiscard]] virtual auto Remove() -> std::expected<void, HostError> = 0;

   protected:
    RecordServices() = default;
};

// Host-side item returned by `StreamServices::Read()`.
struct StreamItem {
    StreamItemKind kind = StreamItemKind::kEnd;  // Active item kind (`kEnd`, `kRecord`, or `kValue`).
    std::optional<Value> value;                  // Required when `kind == StreamItemKind::kValue`.

    // Constructs an end-of-stream marker.
    [[nodiscard]] static auto End() noexcept -> StreamItem { return StreamItem{.kind = StreamItemKind::kEnd, .value = std::nullopt}; }

    // Constructs a record item (caller must bind `RecordServices` to the newly active record).
    [[nodiscard]] static auto Record() noexcept -> StreamItem { return StreamItem{.kind = StreamItemKind::kRecord, .value = std::nullopt}; }

    // Constructs a value item carrying `val`.
    [[nodiscard]] static auto FromValue(Value val) noexcept -> StreamItem {
        return StreamItem{.kind = StreamItemKind::kValue, .value = std::move(val)};
    }
};

// Per-call Aerospike stream interface bound to a slot while a stream UDF executes. Non-copyable and
// non-movable; invoked synchronously on the calling thread.
class StreamServices {
   public:
    virtual ~StreamServices() = default;
    StreamServices(const StreamServices&) = delete;
    auto operator=(const StreamServices&) -> StreamServices& = delete;
    StreamServices(StreamServices&&) = delete;
    auto operator=(StreamServices&&) -> StreamServices& = delete;

    // Returns `StreamScope::kServer` or `StreamScope::kClient` for this invocation.
    [[nodiscard]] virtual auto Scope() const noexcept -> StreamScope = 0;
    // Advances and returns the next stream item; on `StreamItemKind::kRecord`, the paired
    // `RecordServices` must remain bound to that record until the next `Read()` or call end.
    [[nodiscard]] virtual auto Read() -> std::expected<StreamItem, HostError> = 0;
    // Emits an Aerospike-validated output `value` to the downstream stream.
    [[nodiscard]] virtual auto Write(const Value& value) -> std::expected<void, HostError> = 0;

   protected:
    StreamServices() = default;
};

// Per-call application services bound to a slot only while a plugin entry executes. Non-copyable
// and non-movable. Not thread-safe: its reentrancy guard is a plain `bool` that rejects
// same-thread reentrant calls with `PluginCallErrorKind::kReentrantCall`; sharing one instance
// concurrently across threads is unsupported.
class HostServices {
   public:
    virtual ~HostServices() = default;
    HostServices(const HostServices&) = delete;
    auto operator=(const HostServices&) -> HostServices& = delete;
    HostServices(HostServices&&) = delete;
    auto operator=(HostServices&&) -> HostServices& = delete;

    // Reads state for `key` into `dst` (probed-read contract: returns total byte size, copying into
    // `dst` when size <= `dst.size()`). Default implementation returns `HostError::kUnsupported`.
    [[nodiscard]] virtual auto StateGet(std::string_view key, std::span<std::byte> dst) -> std::expected<std::size_t, HostError>;
    // Stores validated wire frame `payload` under `key`. Default implementation returns `HostError::kUnsupported`.
    [[nodiscard]] virtual auto StateSet(std::string_view key, std::span<const std::byte> payload) -> std::expected<void, HostError>;

    // Handles a validated, truncated UTF-8 guest log message. Default implementation is a no-op.
    virtual auto Log(LogLevel level, std::string_view message) -> void;
    // Returns current wall-clock time in Unix epoch milliseconds. Default uses `std::chrono::system_clock`.
    [[nodiscard]] virtual auto NowMs() -> std::int64_t;
    // Returns 64 bits of cryptographically secure random entropy. Default uses OS CSPRNG.
    [[nodiscard]] virtual auto RandomU64() -> std::expected<std::uint64_t, HostError>;
    // Returns non-owning pointer to `RecordServices` for this call, or `nullptr` if record ops are unsupported.
    [[nodiscard]] virtual auto Record() noexcept -> RecordServices*;
    // Returns non-owning pointer to `StreamServices` for this call, or `nullptr` if stream ops are unsupported.
    [[nodiscard]] virtual auto Stream() noexcept -> StreamServices*;
    // Polled before calls, in host callbacks, and from the epoch deadline callback to detect
    // external cancellation/abandonment (e.g., query abandonment). Default returns `false`.
    [[nodiscard]] virtual auto DeadlineExpired() const noexcept -> bool;

   protected:
    HostServices() = default;

   private:
    friend struct detail::HostServicesAccess;

    [[nodiscard]] virtual auto ProtocolObserver() noexcept -> detail::CallProtocolObserver* { return nullptr; }

    bool in_call_ = false;
};

// In-memory `HostServices` implementation with quota-enforced log capture, scratch KV state,
// pluggable clock, and protocol interception hooks. Non-copyable and non-movable; used internally
// by `PluginHost` and in tests.
class SessionState : public HostServices, private detail::CallProtocolObserver {
   public:
    // Constructs a session with default `SessionQuotas`, system clock, and no hooks or initial state.
    SessionState() = default;

    // Constructs a session with custom `quotas`.
    explicit SessionState(SessionQuotas quotas) noexcept : quotas_(quotas) {}

    // Constructs a session from `options` (`clock`, `hooks`, `quotas`, and `initial_state`).
    explicit SessionState(PluginHostOptions options);
    ~SessionState() override = default;
    SessionState(const SessionState&) = delete;
    auto operator=(const SessionState&) -> SessionState& = delete;
    SessionState(SessionState&&) = delete;
    auto operator=(SessionState&&) -> SessionState& = delete;

    // Looks up `key` in the in-memory KV store (`kNotFound` if absent, `kTooLarge` if > `kMaxWireBytes`).
    [[nodiscard]] auto StateGet(std::string_view key, std::span<std::byte> dst) -> std::expected<std::size_t, HostError> override;
    // Stores `payload` under `key`, enforcing `SessionQuotas` (`kTooLarge`) and invoking `hooks_.on_state_set` if set.
    [[nodiscard]] auto StateSet(std::string_view key, std::span<const std::byte> payload) -> std::expected<void, HostError> override;
    // Appends `(level, message)` to the captured log buffer, or drops and increments `DroppedLogCount()` if quotas are exceeded.
    auto Log(LogLevel level, std::string_view message) -> void override;
    // Returns `clock_()` if installed, otherwise `std::chrono::system_clock` Unix epoch milliseconds.
    [[nodiscard]] auto NowMs() -> std::int64_t override;
    // Returns `random_u64_()` if installed, otherwise OS CSPRNG entropy.
    [[nodiscard]] auto RandomU64() -> std::expected<std::uint64_t, HostError> override;

    // Returns a non-owning view of captured log records (invalidated by subsequent `Log()` or `ClearLogs()`).
    [[nodiscard]] auto Logs() const noexcept -> std::span<const HostLogRecord>;
    // Returns total bytes across all currently buffered log messages.
    [[nodiscard]] auto LogBytes() const noexcept -> std::size_t;
    // Returns the cumulative number of log messages dropped due to `SessionQuotas` (not reset by `ClearLogs()`).
    [[nodiscard]] auto DroppedLogCount() const noexcept -> std::size_t;
    // Empties buffered log records and resets `LogBytes()` to 0 (preserves `DroppedLogCount()`).
    auto ClearLogs() noexcept -> void;

    // Returns the configured `SessionQuotas`.
    [[nodiscard]] auto Quotas() const noexcept -> const SessionQuotas&;
    // Returns the number of entries currently in the KV state store.
    [[nodiscard]] auto StateEntryCount() const noexcept -> std::size_t;
    // Returns cumulative key + payload bytes currently stored in the KV state store.
    [[nodiscard]] auto StateBytes() const noexcept -> std::size_t;

    // Installs or clears (`nullptr`) the custom wall-clock function.
    auto SetClock(ClockFn clock) -> void;
    // Returns read-only reference to the installed clock function.
    [[nodiscard]] auto Clock() const noexcept -> const ClockFn&;

    // Installs or clears (`nullptr`) the custom entropy provider.
    auto SetRandomU64(RandomU64Fn random_u64) -> void;
    // Returns read-only reference to the installed entropy provider.
    [[nodiscard]] auto RandomU64Provider() const noexcept -> const RandomU64Fn&;

    // Replaces all protocol interception hooks.
    auto SetHooks(HostHooks hooks) -> void;
    // Clears all protocol interception hooks.
    auto ClearHooks() noexcept -> void;
    // Returns read-only reference to the active `HostHooks`.
    [[nodiscard]] auto Hooks() const noexcept -> const HostHooks&;

    // Host-side state insert/overwrite bypassing guest `SessionQuotas` (updates `StateBytes()`).
    auto SetStateRaw(std::string key, std::vector<std::byte> payload) -> void;
    // Wire-encodes `value` and stores it under `key` via `SetStateRaw()` (bypasses guest quotas).
    [[nodiscard]] auto SetStateValue(std::string key, const Value& value) -> std::expected<void, WireError>;
    // Returns a non-owning view of the raw bytes for `key`, or `std::nullopt` if absent.
    // Invalidated if `key`'s payload is overwritten or this `SessionState` is destroyed.
    [[nodiscard]] auto GetStateRaw(std::string_view key) const -> std::optional<std::span<const std::byte>>;
    // Looks up and wire-decodes `key` (`std::nullopt` if absent; `WireError` if stored bytes are invalid).
    [[nodiscard]] auto GetStateValue(std::string_view key) const -> std::expected<std::optional<Value>, WireError>;

    // Returns the most recent diagnostic delivered via `host.result_error` during the last call, or `std::nullopt`.
    [[nodiscard]] auto LastErrorDiagnostic() const noexcept -> const std::optional<std::string>&;

   private:
    [[nodiscard]] auto ProtocolObserver() noexcept -> detail::CallProtocolObserver* override { return this; }

    auto OnClearDiagnostic() noexcept -> void override;
    [[nodiscard]] auto OnStateGetRaw(std::string_view key, std::span<std::byte> dst, std::size_t call_index)
        -> std::optional<std::int64_t> override;
    [[nodiscard]] auto OnResultSet(std::span<const std::byte> payload) -> std::optional<HostError> override;
    [[nodiscard]] auto OnResultError(std::string_view message) -> std::optional<HostError> override;

    [[nodiscard]] auto TryCommitGuestStateWrite(std::string_view key, std::span<const std::byte> val_view) -> bool;

    std::map<std::string, std::vector<std::byte>, std::less<>> kv_store_;
    std::vector<HostLogRecord> logs_;
    HostHooks hooks_;
    ClockFn clock_;
    RandomU64Fn random_u64_;
    SessionQuotas quotas_;
    std::optional<std::string> last_error_;
    std::size_t log_bytes_ = 0U;
    std::size_t dropped_log_count_ = 0U;
    std::size_t state_bytes_ = 0U;
};

// Move-only single-module host wrapper managing one warm `PluginSlot` and an embedded
// `SessionState`. Automatically recreates the slot after a trap or crossing timeout (using the next
// call's resolved deadline). Non-copyable; move operations transfer ownership and leave the
// moved-from object valid only for destruction or reassignment. Not thread-safe; concurrent or
// reentrant calls fail with `PluginCallErrorKind::kReentrantCall`.
class PluginHost {
   public:
    // Deregisters from the runtime and tears down any active `PluginSlot` and embedded session.
    ~PluginHost();
    PluginHost(const PluginHost&) = delete;
    auto operator=(const PluginHost&) -> PluginHost& = delete;
    // Transfers ownership of the slot, session, and runtime handle (moved-from host must not be used).
    PluginHost(PluginHost&&) noexcept;
    // Replaces any owned slot/session with `other`'s (moved-from host must not be used).
    auto operator=(PluginHost&&) noexcept -> PluginHost&;

    // Compiles, validates against `options.entry_contract`, and initializes a slot from `wasm_path`.
    [[nodiscard]] static auto FromFile(const std::filesystem::path& wasm_path, PluginHostOptions options = {})
        -> std::expected<PluginHost, HostInitError>;
    // Compiles, validates against `options.entry_contract`, and initializes a slot from raw `.wasm` bytes.
    [[nodiscard]] static auto FromBytes(std::span<const std::byte> wasm_bytes, PluginHostOptions options = {})
        -> std::expected<PluginHost, HostInitError>;
    // Compiles WAT source, validates against `options.entry_contract`, and initializes a slot.
    [[nodiscard]] static auto FromWat(std::string_view wat, PluginHostOptions options = {}) -> std::expected<PluginHost, HostInitError>;

    // Returns the verified ABI version returned by the module's `abi_version` export.
    [[nodiscard]] auto AbiVersion() const noexcept -> std::int32_t;

    // Invokes authorized entry `entry` using the embedded `SessionState`, encoding non-empty `args`
    // into guest memory (empty `args` skips encoding and invokes the entry with `(0, 0)`).
    [[nodiscard]] auto Call(std::string_view entry, const ValueList& args, CallOptions options = {})
        -> std::expected<Value, PluginCallError>;
    // Same as `Call()` above, using caller-supplied `services` instead of the embedded session.
    [[nodiscard]] auto Call(std::string_view entry, const ValueList& args, HostServices& services, CallOptions options = {})
        -> std::expected<Value, PluginCallError>;

    // Invokes authorized entry `entry` directly with raw guest slice `(args_ptr, args_len)` (no
    // host-side wire validation) using the embedded `SessionState`. `args_ptr` belongs to the
    // active slot and is invalidated if the slot is evicted/recreated (e.g., on trap, crossing
    // timeout, scratch allocation failure, or out-of-bounds scratch range).
    [[nodiscard]] auto CallRaw(std::string_view entry, std::uint32_t args_ptr, std::uint32_t args_len, CallOptions options = {})
        -> std::expected<Value, PluginCallError>;
    // Same as `CallRaw()` above, using caller-supplied `services` instead of the embedded session.
    [[nodiscard]] auto CallRaw(std::string_view entry, std::uint32_t args_ptr, std::uint32_t args_len, HostServices& services,
                               CallOptions options = {}) -> std::expected<Value, PluginCallError>;

    // Invokes guest `alloc(byte_size, alignment)` within `call_timeout` and returns the raw guest
    // pointer (a `0` return from guest `alloc` succeeds with value `0`; traps/timeouts fail).
    // Pointers belong to the current slot and are invalidated if the slot is evicted/recreated.
    [[nodiscard]] auto GuestAlloc(std::uint32_t byte_size, std::uint32_t alignment) -> std::expected<std::uint32_t, PluginCallError>;
    // Invokes guest `dealloc(ptr)` within `call_timeout` on the active slot (note: if a prior call
    // evicted the slot, `GuestDealloc()` lazily instantiates a fresh slot rather than freeing in
    // the evicted one).
    [[nodiscard]] auto GuestDealloc(std::uint32_t ptr) -> std::expected<void, PluginCallError>;
    // Copies `bytes` into the active slot's guest linear memory at `ptr` (`kMemoryOutOfBounds` if
    // out of range or if the slot was evicted; `kReentrantCall` if invoked during an active call).
    [[nodiscard]] auto WriteGuestMemory(std::uint32_t ptr, std::span<const std::byte> bytes) -> std::expected<void, PluginCallError>;
    // Returns the active slot's current linear memory size in bytes (`0` if the slot was evicted).
    [[nodiscard]] auto GuestMemorySize() const -> std::size_t;

    // Convenience forwarders delegating directly to the embedded `SessionState` (see `SessionState`
    // for quota, view-invalidation, and ownership contracts: `Logs()`, `GetStateRaw()`, and
    // `LastErrorDiagnostic()` return non-owning views invalidated by subsequent session mutation or
    // destruction; `SetStateRaw()`/`SetStateValue()` bypass guest quotas).
    [[nodiscard]] auto Logs() const noexcept -> std::span<const HostLogRecord>;
    [[nodiscard]] auto LogBytes() const noexcept -> std::size_t;
    [[nodiscard]] auto DroppedLogCount() const noexcept -> std::size_t;
    auto ClearLogs() noexcept -> void;

    [[nodiscard]] auto StateEntryCount() const noexcept -> std::size_t;
    [[nodiscard]] auto StateBytes() const noexcept -> std::size_t;

    auto SetClock(ClockFn clock) -> void;
    auto SetRandomU64(RandomU64Fn random_u64) -> void;
    auto SetHooks(HostHooks hooks) -> void;
    auto ClearHooks() noexcept -> void;

    auto SetStateRaw(std::string key, std::vector<std::byte> payload) -> void;
    [[nodiscard]] auto SetStateValue(std::string key, const Value& value) -> std::expected<void, WireError>;
    [[nodiscard]] auto GetStateRaw(std::string_view key) const -> std::optional<std::span<const std::byte>>;
    [[nodiscard]] auto GetStateValue(std::string_view key) const -> std::expected<std::optional<Value>, WireError>;

    [[nodiscard]] auto LastErrorDiagnostic() const noexcept -> const std::optional<std::string>&;
    // Returns mutable reference to the embedded `SessionState` (invalidated by move assignment or destruction).
    [[nodiscard]] auto Session() noexcept -> SessionState&;
    // Returns read-only reference to the embedded `SessionState` (invalidated by move assignment or destruction).
    [[nodiscard]] auto Session() const noexcept -> const SessionState&;
    // Returns read-only reference to the bound `PluginRuntime` (invalidated by move assignment or destruction).
    [[nodiscard]] auto Runtime() const noexcept -> const PluginRuntime&;

   private:
    class Impl;

    explicit PluginHost(std::unique_ptr<Impl> impl) noexcept;

    std::unique_ptr<Impl> impl_;
};

// Thread-affine, move-only execution worker maintaining a bounded LRU cache of warm `PluginSlot`s
// synchronized against a shared `PluginRuntime`'s versioned module table.
// - Intended for one worker per OS thread (not thread-safe for concurrent `Call()` invocations;
//   concurrent or reentrant calls fail with `PluginCallErrorKind::kReentrantCall`).
// - Stale slots are swept automatically when modules are republished, unpublished, or cache-renewed;
//   broken slots (trap, crossing timeout, scratch allocation failure, or out-of-bounds scratch
//   range) are evicted immediately, while pre-crossing timeouts preserve healthy cached slots.
class PluginWorker {
   public:
    // Deregisters from the runtime and releases all cached warm slots and their memory reservations.
    ~PluginWorker();
    PluginWorker(const PluginWorker&) = delete;
    auto operator=(const PluginWorker&) -> PluginWorker& = delete;
    // Transfers ownership of the worker registration and cached slots (moved-from worker must not be used).
    PluginWorker(PluginWorker&&) noexcept;
    // Shuts down any previously owned worker registration before taking ownership of `other`.
    auto operator=(PluginWorker&& other) noexcept -> PluginWorker&;

    // Registers a new worker against `runtime` (`HostInitErrorKind::kInvalidOptions` if `runtime == nullptr`).
    [[nodiscard]] static auto Create(std::shared_ptr<PluginRuntime> runtime) -> std::expected<PluginWorker, HostInitError>;

    // Executes `target.module`::`target.entry` with positional `args`, per-call `services`, and
    // optional `options` deadline/timeout. Lazily instantiates a warm slot on cache miss (evicting
    // LRU if `max_slots_per_worker` is reached) and reconciles module-table updates before and after
    // the call.
    [[nodiscard]] auto Call(CallTarget target, const ValueList& args, HostServices& services, CallOptions options = {})
        -> std::expected<Value, PluginCallError>;

    // Returns the number of warm `PluginSlot`s currently cached in this worker (atomic acquire load).
    [[nodiscard]] auto CachedSlotCount() const noexcept -> std::size_t;
    // Returns read-only reference to the bound `PluginRuntime` (invalidated by move assignment or destruction).
    [[nodiscard]] auto Runtime() const noexcept -> const PluginRuntime&;

   private:
    class Impl;

    explicit PluginWorker(std::unique_ptr<Impl> impl) noexcept;

    std::unique_ptr<Impl> impl_;
};

// Returns static, non-owning human-readable labels for logging and diagnostics.
[[nodiscard]] auto ToString(HostInitErrorKind kind) noexcept -> std::string_view;
[[nodiscard]] auto ToString(PluginCallErrorKind kind) noexcept -> std::string_view;
[[nodiscard]] auto ToString(ModuleHealth health) noexcept -> std::string_view;

// Sanitizes a module error string for safe embedding in Aerospike info responses (`wasm-modules`):
// replaces ASCII control chars (`< 0x20`, `0x7F`) and info delimiters (`;`, `,`, `=`) with spaces,
// replaces non-ASCII bytes with `'?'` if `raw` is not valid UTF-8, and truncates on a UTF-8
// codepoint boundary to at most `max_bytes`.
[[nodiscard]] auto SanitizeModuleError(std::string_view raw, std::size_t max_bytes = kMaxModuleErrorBytes) -> std::string;

}  // namespace aerospike::wasm
