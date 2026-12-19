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

namespace aerospike::wasm {

inline constexpr std::size_t kMaxStateKeyBytes = 4'096U;
inline constexpr std::size_t kMaxGuestMessageBytes = 1'024U;
inline constexpr std::size_t kMaxModuleErrorBytes = 256U;
inline constexpr std::size_t kDefaultSlotMemoryLimitBytes = std::size_t{64U} * 1'024U * 1'024U;
inline constexpr std::size_t kDefaultMemoryGuardSizeBytes = std::size_t{64U} * 1'024U;
inline constexpr std::size_t kDefaultMaxModuleBytes = std::size_t{16U} * 1'024U * 1'024U;
inline constexpr std::size_t kDefaultMaxLogRecords = 1'024U;
inline constexpr std::size_t kDefaultMaxLogBytes = std::size_t{1U} * 1'024U * 1'024U;
inline constexpr std::size_t kDefaultMaxStateEntries = 65'536U;
inline constexpr std::size_t kDefaultMaxStateBytes = std::size_t{64U} * 1'024U * 1'024U;
inline constexpr std::size_t kDefaultMaxModules = 64U;
inline constexpr std::size_t kDefaultMaxSlotsPerWorker = 16U;
inline constexpr std::uint64_t kDefaultTickerIdleTicks = 1'000U;
inline constexpr auto kDefaultTick = std::chrono::milliseconds{1};
inline constexpr auto kDefaultInitTimeout = std::chrono::seconds{1};
inline constexpr auto kDefaultCallTimeout = std::chrono::seconds{1};

enum class HostInitErrorKind : std::uint8_t {
    kInvalidOptions,
    kEngineError,
    kFileReadError,
    kModuleTooLarge,
    kInvalidModuleName,
    kRegistryFull,
    kCompileError,
    kLinkError,
    kBudgetExhausted,
    kInstantiateError,
    kMissingExport,
    kInvalidExportSignature,
    kInitializeTrap,
    kAbiVersionMismatch,
    kTimeout,
};

struct HostInitError {
    HostInitErrorKind kind = HostInitErrorKind::kInstantiateError;
    std::string message;
};

enum class PluginCallErrorKind : std::uint8_t {
    kReentrantCall,
    kModuleNotFound,
    kUnsupportedEntry,
    kEncodeArgsError,
    kAllocationFailed,
    kMemoryOutOfBounds,
    kTrap,
    kTimeout,
    kSlotUnavailable,
    kInvalidStatusCode,
    kGuestError,
    kInvalidResultChannel,
    kDecodeResultError,
};

struct PluginCallError {
    PluginCallErrorKind kind = PluginCallErrorKind::kGuestError;
    std::optional<PluginStatus> status;
    std::optional<HostInitError> init_error;
    std::string message;
};

struct HostLogRecord {
    LogLevel level = LogLevel::kInfo;
    std::string message;
};

using ClockFn = std::function<std::int64_t()>;
using StateGetHook = std::function<std::optional<std::int64_t>(std::string_view key, std::span<std::byte> dst, std::size_t call_index)>;
using StateSetHook = std::function<std::optional<HostError>(std::string_view key, std::span<const std::byte> payload)>;
using ResultSetHook = std::function<std::optional<HostError>(std::span<const std::byte> payload)>;
using ResultErrorHook = std::function<std::optional<HostError>(std::string_view message)>;

struct HostHooks {
    StateGetHook on_state_get;
    StateSetHook on_state_set;
    ResultSetHook on_result_set;
    ResultErrorHook on_result_error;
};

struct PluginRuntimeOptions {
    std::chrono::nanoseconds tick = kDefaultTick;
    std::chrono::nanoseconds init_timeout = kDefaultInitTimeout;
    std::chrono::nanoseconds call_timeout = kDefaultCallTimeout;
    std::uint64_t ticker_idle_ticks = kDefaultTickerIdleTicks;
    std::size_t slot_memory_limit_bytes = kDefaultSlotMemoryLimitBytes;
    // Wasmtime guard region size per linear memory (paired with memory_reservation = slot_memory_limit_bytes).
    std::size_t memory_guard_size_bytes = kDefaultMemoryGuardSizeBytes;
    // Sum of reserved ceilings across all live slots; 0 disables the cap.
    std::size_t memory_budget_bytes = 0U;
    std::size_t max_module_bytes = kDefaultMaxModuleBytes;
    std::size_t max_modules = kDefaultMaxModules;
    // Bounded LRU slot retention per PluginWorker; 0 disables the per-worker cap.
    std::size_t max_slots_per_worker = kDefaultMaxSlotsPerWorker;
    // Maximum concurrent validation/publish probe stores (bounds peak probe memory independently of serving budget).
    std::size_t max_concurrent_probes = 4U;
};

struct WatSource {
    std::string_view text;
};

enum class ContractMode : std::uint8_t {
    kAllowlist = 0U,
    kDiscoverExports = 1U,
};

struct ModuleEntrySpec {
    std::string name;
    bool required = true;
};

// Default-constructed ModuleContract is fail-closed (kAllowlist with zero authorized entries).
// Call ModuleContract::DiscoverAll() to opt into dynamic discovery of exported (i32, i32) -> i32 functions.
struct ModuleContract {
    ContractMode mode = ContractMode::kAllowlist;
    std::vector<ModuleEntrySpec> entries;

    [[nodiscard]] static auto Require(std::initializer_list<std::string_view> names) -> ModuleContract;
    [[nodiscard]] static auto AllowOptional(std::initializer_list<std::string_view> names) -> ModuleContract;
    [[nodiscard]] static auto DiscoverAll() -> ModuleContract;
};

struct ValidatedModuleInfo {
    std::size_t memory_ceiling_bytes = 0U;
    std::vector<std::string> exported_entries;
    std::string sha256;
};

enum class ModuleHealth : std::uint8_t {
    kOk = 0U,
    kFailed = 1U,
};

struct ModuleStatusInfo {
    std::string name;
    ModuleHealth state = ModuleHealth::kOk;
    bool file_stale = false;
    std::uint64_t generation = 0ULL;
    std::string serving_sha256;
    std::string error;
};

struct CallTarget {
    std::string_view module;
    std::string_view entry;
};

// Optional per-call deadline / timeout override (e.g., Aerospike transaction tr->end_time).
// When both are specified, the earlier effective deadline wins.
struct CallOptions {
    std::optional<std::chrono::steady_clock::time_point> deadline;
    std::optional<std::chrono::nanoseconds> timeout;
};

struct SessionQuotas {
    std::size_t max_log_records = kDefaultMaxLogRecords;
    std::size_t max_log_bytes = kDefaultMaxLogBytes;
    std::size_t max_state_entries = kDefaultMaxStateEntries;
    std::size_t max_state_bytes = kDefaultMaxStateBytes;
};

namespace detail {
struct RuntimeAccess;
}  // namespace detail

class PluginRuntime {
   public:
    ~PluginRuntime();
    PluginRuntime(const PluginRuntime&) = delete;
    auto operator=(const PluginRuntime&) -> PluginRuntime& = delete;
    PluginRuntime(PluginRuntime&&) = delete;
    auto operator=(PluginRuntime&&) -> PluginRuntime& = delete;

    [[nodiscard]] static auto Create(PluginRuntimeOptions options = {}) -> std::expected<std::shared_ptr<PluginRuntime>, HostInitError>;

    // Non-publishing validation: compiles, pre-links, inspects exports, and runs the init/alloc probe
    // within `init_timeout` without mutating the live table or node health state.
    [[nodiscard]] auto Validate(std::span<const std::byte> wasm_bytes, const ModuleContract& contract = {}) const
        -> std::expected<ValidatedModuleInfo, HostInitError>;
    [[nodiscard]] auto ValidateFile(const std::filesystem::path& wasm_path, const ModuleContract& contract = {}) const
        -> std::expected<ValidatedModuleInfo, HostInitError>;
    [[nodiscard]] auto ValidateWat(WatSource wat, const ModuleContract& contract = {}) const
        -> std::expected<ValidatedModuleInfo, HostInitError>;

    // Direct publishing without altering failure state on error.
    [[nodiscard]] auto Publish(std::string_view name, std::span<const std::byte> wasm_bytes, const ModuleContract& contract = {})
        -> std::expected<std::uint64_t, HostInitError>;
    [[nodiscard]] auto PublishFile(std::string_view name, const std::filesystem::path& wasm_path, const ModuleContract& contract = {})
        -> std::expected<std::uint64_t, HostInitError>;
    [[nodiscard]] auto PublishWat(std::string_view name, WatSource wat, const ModuleContract& contract = {})
        -> std::expected<std::uint64_t, HostInitError>;

    // SMD-aligned file registration: validates caller preconditions (`name`, `contract`) without
    // mutating state; for valid preconditions, on read/compile/link/probe/capacity failure, records
    // the stem as failed (file_stale = false) while retaining any previously serving artifact and
    // its serving SHA-256.
    [[nodiscard]] auto RegisterFile(std::string_view name, const std::filesystem::path& wasm_path, const ModuleContract& contract = {})
        -> std::expected<std::uint64_t, HostInitError>;

    // Records an SMD delivery/write failure for `name` (state = kFailed, file_stale = true) while
    // preserving fail-closed ownership and any previously serving artifact.
    [[nodiscard]] auto RecordFileFailed(std::string_view name, std::string_view message) -> std::expected<void, HostInitError>;

    auto Unpublish(std::string_view name) -> bool;
    auto UnpublishAll() -> void;

    // Renews generations of live modules and retries only failed modules whose backing file is not stale.
    auto RenewCache() -> std::uint64_t;

    [[nodiscard]] auto Options() const noexcept -> const PluginRuntimeOptions&;
    [[nodiscard]] auto TickerParked() const noexcept -> bool;
    [[nodiscard]] auto EpochTicks() const noexcept -> std::uint64_t;
    [[nodiscard]] auto MemoryBudgetBytes() const noexcept -> std::size_t;
    [[nodiscard]] auto ReservedMemoryBytes() const noexcept -> std::size_t;
    [[nodiscard]] auto TableVersion() const noexcept -> std::uint64_t;
    [[nodiscard]] auto ModuleCount() const -> std::size_t;
    [[nodiscard]] auto ModuleGeneration(std::string_view name) const -> std::optional<std::uint64_t>;
    // True if `name` is held by this runtime (published OR failed/stale — fail-closed ownership).
    [[nodiscard]] auto HasModule(std::string_view name) const -> bool;
    [[nodiscard]] auto ModuleStatus(std::string_view name) const -> std::optional<ModuleStatusInfo>;
    [[nodiscard]] auto ListModuleStatus() const -> std::vector<ModuleStatusInfo>;

   private:
    class Impl;

    struct PrivateTag {};
    friend struct detail::RuntimeAccess;

   public:
    PluginRuntime(PrivateTag tag, std::unique_ptr<Impl> impl) noexcept;

   private:
    std::unique_ptr<Impl> impl_;
};

struct PluginHostOptions {
    ClockFn clock;
    std::map<std::string, std::vector<std::byte>, std::less<>> initial_state;
    HostHooks hooks;
    std::shared_ptr<PluginRuntime> runtime;
    PluginRuntimeOptions runtime_options;
    SessionQuotas quotas;
    ModuleContract entry_contract;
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

// Per-call Aerospike record and server operations bound to a slot during a record UDF call.
class RecordServices {
   public:
    virtual ~RecordServices() = default;
    RecordServices(const RecordServices&) = delete;
    auto operator=(const RecordServices&) -> RecordServices& = delete;
    RecordServices(RecordServices&&) = delete;
    auto operator=(RecordServices&&) -> RecordServices& = delete;

    [[nodiscard]] virtual auto GetBin(std::string_view bin_name) -> std::expected<Value, HostError> = 0;
    [[nodiscard]] virtual auto SetBin(std::string_view bin_name, const Value& value) -> std::expected<void, HostError> = 0;
    [[nodiscard]] virtual auto RemoveBin(std::string_view bin_name) -> std::expected<void, HostError> = 0;
    [[nodiscard]] virtual auto NumBins() -> std::expected<std::uint16_t, HostError> = 0;
    [[nodiscard]] virtual auto BinNames() -> std::expected<std::vector<std::string>, HostError> = 0;

    [[nodiscard]] virtual auto Key() -> std::expected<Value, HostError> = 0;
    [[nodiscard]] virtual auto Digest() -> std::expected<std::array<std::byte, kRecordDigestBytes>, HostError> = 0;
    [[nodiscard]] virtual auto SetName() -> std::expected<std::string, HostError> = 0;
    [[nodiscard]] virtual auto Gen() -> std::expected<std::uint16_t, HostError> = 0;
    [[nodiscard]] virtual auto Ttl() -> std::expected<std::uint32_t, HostError> = 0;
    [[nodiscard]] virtual auto SetTtl(std::uint32_t ttl) -> std::expected<void, HostError> = 0;
    [[nodiscard]] virtual auto DropKey() -> std::expected<void, HostError> = 0;
    [[nodiscard]] virtual auto LastUpdateTimeMs() -> std::expected<std::uint64_t, HostError> = 0;
    [[nodiscard]] virtual auto Size() -> std::expected<std::uint32_t, HostError> = 0;

    [[nodiscard]] virtual auto Create() -> std::expected<void, HostError> = 0;
    [[nodiscard]] virtual auto Update() -> std::expected<void, HostError> = 0;
    [[nodiscard]] virtual auto Exists() -> std::expected<bool, HostError> = 0;
    [[nodiscard]] virtual auto Remove() -> std::expected<void, HostError> = 0;

   protected:
    RecordServices() = default;
};

struct StreamItem {
    StreamItemKind kind = StreamItemKind::kEnd;
    std::optional<Value> value;

    [[nodiscard]] static auto End() noexcept -> StreamItem { return StreamItem{.kind = StreamItemKind::kEnd, .value = std::nullopt}; }
    [[nodiscard]] static auto Record() noexcept -> StreamItem { return StreamItem{.kind = StreamItemKind::kRecord, .value = std::nullopt}; }
    [[nodiscard]] static auto FromValue(Value val) noexcept -> StreamItem {
        return StreamItem{.kind = StreamItemKind::kValue, .value = std::move(val)};
    }
};

// Per-call Aerospike stream operations bound to a slot during a stream UDF call.
class StreamServices {
   public:
    virtual ~StreamServices() = default;
    StreamServices(const StreamServices&) = delete;
    auto operator=(const StreamServices&) -> StreamServices& = delete;
    StreamServices(StreamServices&&) = delete;
    auto operator=(StreamServices&&) -> StreamServices& = delete;

    [[nodiscard]] virtual auto Scope() const noexcept -> StreamScope = 0;
    [[nodiscard]] virtual auto Read() -> std::expected<StreamItem, HostError> = 0;
    [[nodiscard]] virtual auto Write(const Value& value) -> std::expected<void, HostError> = 0;

   protected:
    StreamServices() = default;
};

// Per-call application services bound to a slot only while a plugin entry executes.
class HostServices {
   public:
    virtual ~HostServices() = default;
    HostServices(const HostServices&) = delete;
    auto operator=(const HostServices&) -> HostServices& = delete;
    HostServices(HostServices&&) = delete;
    auto operator=(HostServices&&) -> HostServices& = delete;

    [[nodiscard]] virtual auto StateGet(std::string_view key, std::span<std::byte> dst) -> std::expected<std::size_t, HostError>;
    [[nodiscard]] virtual auto StateSet(std::string_view key, std::span<const std::byte> payload) -> std::expected<void, HostError>;

    virtual auto Log(LogLevel level, std::string_view message) -> void;
    [[nodiscard]] virtual auto NowMs() -> std::int64_t;
    [[nodiscard]] virtual auto Record() noexcept -> RecordServices*;
    [[nodiscard]] virtual auto Stream() noexcept -> StreamServices*;
    [[nodiscard]] virtual auto DeadlineExpired() const noexcept -> bool;

   protected:
    HostServices() = default;

   private:
    friend struct detail::HostServicesAccess;

    [[nodiscard]] virtual auto ProtocolObserver() noexcept -> detail::CallProtocolObserver* { return nullptr; }

    bool in_call_ = false;
};

class SessionState : public HostServices, private detail::CallProtocolObserver {
   public:
    SessionState() = default;
    explicit SessionState(SessionQuotas quotas) noexcept : quotas_(quotas) {}
    explicit SessionState(PluginHostOptions options);
    ~SessionState() override = default;
    SessionState(const SessionState&) = delete;
    auto operator=(const SessionState&) -> SessionState& = delete;
    SessionState(SessionState&&) = delete;
    auto operator=(SessionState&&) -> SessionState& = delete;

    [[nodiscard]] auto StateGet(std::string_view key, std::span<std::byte> dst) -> std::expected<std::size_t, HostError> override;
    [[nodiscard]] auto StateSet(std::string_view key, std::span<const std::byte> payload) -> std::expected<void, HostError> override;
    auto Log(LogLevel level, std::string_view message) -> void override;
    [[nodiscard]] auto NowMs() -> std::int64_t override;

    [[nodiscard]] auto Logs() const noexcept -> std::span<const HostLogRecord>;
    [[nodiscard]] auto LogBytes() const noexcept -> std::size_t;
    [[nodiscard]] auto DroppedLogCount() const noexcept -> std::size_t;
    auto ClearLogs() noexcept -> void;

    [[nodiscard]] auto Quotas() const noexcept -> const SessionQuotas&;
    [[nodiscard]] auto StateEntryCount() const noexcept -> std::size_t;
    [[nodiscard]] auto StateBytes() const noexcept -> std::size_t;

    auto SetClock(ClockFn clock) -> void;
    [[nodiscard]] auto Clock() const noexcept -> const ClockFn&;

    auto SetHooks(HostHooks hooks) -> void;
    auto ClearHooks() noexcept -> void;
    [[nodiscard]] auto Hooks() const noexcept -> const HostHooks&;

    auto SetStateRaw(std::string key, std::vector<std::byte> payload) -> void;
    [[nodiscard]] auto SetStateValue(std::string key, const Value& value) -> std::expected<void, WireError>;
    [[nodiscard]] auto GetStateRaw(std::string_view key) const -> std::optional<std::span<const std::byte>>;
    [[nodiscard]] auto GetStateValue(std::string_view key) const -> std::expected<std::optional<Value>, WireError>;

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
    SessionQuotas quotas_;
    std::optional<std::string> last_error_;
    std::size_t log_bytes_ = 0U;
    std::size_t dropped_log_count_ = 0U;
    std::size_t state_bytes_ = 0U;
};

class PluginHost {
   public:
    ~PluginHost();
    PluginHost(const PluginHost&) = delete;
    auto operator=(const PluginHost&) -> PluginHost& = delete;
    PluginHost(PluginHost&&) noexcept;
    auto operator=(PluginHost&&) noexcept -> PluginHost&;

    [[nodiscard]] static auto FromFile(const std::filesystem::path& wasm_path, PluginHostOptions options = {})
        -> std::expected<PluginHost, HostInitError>;
    [[nodiscard]] static auto FromBytes(std::span<const std::byte> wasm_bytes, PluginHostOptions options = {})
        -> std::expected<PluginHost, HostInitError>;
    [[nodiscard]] static auto FromWat(std::string_view wat, PluginHostOptions options = {}) -> std::expected<PluginHost, HostInitError>;

    [[nodiscard]] auto AbiVersion() const noexcept -> std::int32_t;

    [[nodiscard]] auto Call(std::string_view entry, const ValueList& args, CallOptions options = {}) -> std::expected<Value, PluginCallError>;
    [[nodiscard]] auto Call(std::string_view entry, const ValueList& args, HostServices& services, CallOptions options = {})
        -> std::expected<Value, PluginCallError>;

    [[nodiscard]] auto CallRaw(std::string_view entry, std::uint32_t args_ptr, std::uint32_t args_len, CallOptions options = {})
        -> std::expected<Value, PluginCallError>;
    [[nodiscard]] auto CallRaw(std::string_view entry, std::uint32_t args_ptr, std::uint32_t args_len, HostServices& services,
                               CallOptions options = {}) -> std::expected<Value, PluginCallError>;

    [[nodiscard]] auto GuestAlloc(std::uint32_t byte_size, std::uint32_t alignment) -> std::expected<std::uint32_t, PluginCallError>;
    [[nodiscard]] auto GuestDealloc(std::uint32_t ptr) -> std::expected<void, PluginCallError>;
    [[nodiscard]] auto WriteGuestMemory(std::uint32_t ptr, std::span<const std::byte> bytes) -> std::expected<void, PluginCallError>;
    [[nodiscard]] auto GuestMemorySize() const -> std::size_t;

    [[nodiscard]] auto Logs() const noexcept -> std::span<const HostLogRecord>;
    [[nodiscard]] auto LogBytes() const noexcept -> std::size_t;
    [[nodiscard]] auto DroppedLogCount() const noexcept -> std::size_t;
    auto ClearLogs() noexcept -> void;

    [[nodiscard]] auto StateEntryCount() const noexcept -> std::size_t;
    [[nodiscard]] auto StateBytes() const noexcept -> std::size_t;

    auto SetClock(ClockFn clock) -> void;
    auto SetHooks(HostHooks hooks) -> void;
    auto ClearHooks() noexcept -> void;

    auto SetStateRaw(std::string key, std::vector<std::byte> payload) -> void;
    [[nodiscard]] auto SetStateValue(std::string key, const Value& value) -> std::expected<void, WireError>;
    [[nodiscard]] auto GetStateRaw(std::string_view key) const -> std::optional<std::span<const std::byte>>;
    [[nodiscard]] auto GetStateValue(std::string_view key) const -> std::expected<std::optional<Value>, WireError>;

    [[nodiscard]] auto LastErrorDiagnostic() const noexcept -> const std::optional<std::string>&;
    [[nodiscard]] auto Session() noexcept -> SessionState&;
    [[nodiscard]] auto Session() const noexcept -> const SessionState&;
    [[nodiscard]] auto Runtime() const noexcept -> const PluginRuntime&;

   private:
    class Impl;

    explicit PluginHost(std::unique_ptr<Impl> impl) noexcept;

    std::unique_ptr<Impl> impl_;
};

class PluginWorker {
   public:
    ~PluginWorker();
    PluginWorker(const PluginWorker&) = delete;
    auto operator=(const PluginWorker&) -> PluginWorker& = delete;
    PluginWorker(PluginWorker&&) noexcept;
    auto operator=(PluginWorker&& other) noexcept -> PluginWorker&;

    [[nodiscard]] static auto Create(std::shared_ptr<PluginRuntime> runtime) -> std::expected<PluginWorker, HostInitError>;

    [[nodiscard]] auto Call(CallTarget target, const ValueList& args, HostServices& services, CallOptions options = {})
        -> std::expected<Value, PluginCallError>;

    [[nodiscard]] auto CachedSlotCount() const noexcept -> std::size_t;
    [[nodiscard]] auto Runtime() const noexcept -> const PluginRuntime&;

   private:
    class Impl;

    explicit PluginWorker(std::unique_ptr<Impl> impl) noexcept;

    std::unique_ptr<Impl> impl_;
};

[[nodiscard]] auto ToString(HostInitErrorKind kind) noexcept -> std::string_view;
[[nodiscard]] auto ToString(PluginCallErrorKind kind) noexcept -> std::string_view;
[[nodiscard]] auto ToString(ModuleHealth health) noexcept -> std::string_view;
[[nodiscard]] auto SanitizeModuleError(std::string_view raw, std::size_t max_bytes = kMaxModuleErrorBytes) -> std::string;

}  // namespace aerospike::wasm
