#include <wasm.h>
#include <wasmtime/config.h>
#include <wasmtime/error.h>
#include <wasmtime/instance.h>
#include <wasmtime/linker.h>
#include <wasmtime/trap.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <expected>
#include <filesystem>
#include <format>
#include <fstream>
#include <functional>
#include <ios>
#include <limits>
#include <memory>
#include <mutex>
#include <optional>
#include <span>
#include <stop_token>
#include <string>
#include <string_view>
#include <thread>
#include <type_traits>
#include <unordered_map>
#include <utility>
#include <variant>
#include <vector>
#include <wasmtime/config.hh>
#include <wasmtime/engine.hh>
#include <wasmtime/error.hh>
#include <wasmtime/func.hh>  // IWYU pragma: keep (provides WasmHostFunc & WasmType specializations)
#include <wasmtime/linker.hh>
#include <wasmtime/module.hh>
#include <wasmtime/trap.hh>
#include <wasmtime/wat.hh>

#include "plugin_abi.h"
#include "plugin_host.h"
#include "plugin_internal.h"
#include "sha256.h"
#include "wire_value.h"

namespace aerospike::wasm {

namespace {

constexpr std::size_t kMaxWasmStackBytes = std::size_t{512U} * 1'024U;
constexpr std::int32_t kWasiErrnoBadf = 8;
constexpr std::int32_t kWasiErrnoNosys = 52;
constexpr std::string_view kWasiPreview1Module = "wasi_snapshot_preview1";
constexpr std::uint8_t kUtf8ContinuationMin = 0x80U;
constexpr std::uint8_t kUtf8ContinuationMax = 0xBFU;
constexpr unsigned char kAsciiControlMin = 0x20U;
constexpr unsigned char kAsciiDel = 0x7FU;

template <std::int32_t wasi_errno, typename... WasmArgs>
struct WasiErrnoStub {
    auto operator()(WasmArgs... /*unused*/) const -> std::int32_t { return wasi_errno; }
};

using WasiFdCloseStub = WasiErrnoStub<kWasiErrnoBadf, std::int32_t>;
using WasiFdSeekStub = WasiErrnoStub<kWasiErrnoBadf, std::int32_t, std::int64_t, std::int32_t, std::int32_t>;
using WasiFdWriteStub = WasiErrnoStub<kWasiErrnoBadf, std::int32_t, std::int32_t, std::int32_t, std::int32_t>;
using WasiPollOneoffStub = WasiErrnoStub<kWasiErrnoNosys, std::int32_t, std::int32_t, std::int32_t, std::int32_t>;

static_assert(std::is_empty_v<WasiFdCloseStub> && std::is_nothrow_copy_constructible_v<WasiFdCloseStub>);
static_assert(std::is_empty_v<WasiFdSeekStub> && std::is_nothrow_copy_constructible_v<WasiFdSeekStub>);
static_assert(std::is_empty_v<WasiFdWriteStub> && std::is_nothrow_copy_constructible_v<WasiFdWriteStub>);
static_assert(std::is_empty_v<WasiPollOneoffStub> && std::is_nothrow_copy_constructible_v<WasiPollOneoffStub>);

[[nodiscard]] auto ValidateRuntimeOptions(const PluginRuntimeOptions& options) -> std::expected<void, HostInitError> {
    if (options.tick <= std::chrono::nanoseconds::zero()) {
        return std::unexpected(HostInitError{
            .kind = HostInitErrorKind::kInvalidOptions,
            .message = "runtime tick interval must be positive",
        });
    }
    if (options.init_timeout <= std::chrono::nanoseconds::zero()) {
        return std::unexpected(HostInitError{
            .kind = HostInitErrorKind::kInvalidOptions,
            .message = "runtime init_timeout must be positive",
        });
    }
    if (options.call_timeout <= std::chrono::nanoseconds::zero()) {
        return std::unexpected(HostInitError{
            .kind = HostInitErrorKind::kInvalidOptions,
            .message = "runtime call_timeout must be positive",
        });
    }
    if (options.ticker_idle_ticks == 0U) {
        return std::unexpected(HostInitError{
            .kind = HostInitErrorKind::kInvalidOptions,
            .message = "runtime ticker_idle_ticks must be positive",
        });
    }
    const auto max_signed_bytes = static_cast<std::size_t>(std::numeric_limits<std::int64_t>::max());
    if (options.slot_memory_limit_bytes == 0U || options.slot_memory_limit_bytes > max_signed_bytes) {
        return std::unexpected(HostInitError{
            .kind = HostInitErrorKind::kInvalidOptions,
            .message = "runtime slot_memory_limit_bytes must be in [1, INT64_MAX]",
        });
    }
    if (options.memory_guard_size_bytes > max_signed_bytes) {
        return std::unexpected(HostInitError{
            .kind = HostInitErrorKind::kInvalidOptions,
            .message = "runtime memory_guard_size_bytes must be <= INT64_MAX",
        });
    }
    if (options.max_module_bytes == 0U || options.max_module_bytes > max_signed_bytes) {
        return std::unexpected(HostInitError{
            .kind = HostInitErrorKind::kInvalidOptions,
            .message = "runtime max_module_bytes must be in [1, INT64_MAX]",
        });
    }
    if (options.max_modules == 0U) {
        return std::unexpected(HostInitError{
            .kind = HostInitErrorKind::kInvalidOptions,
            .message = "runtime max_modules must be positive",
        });
    }
    if (options.max_concurrent_probes == 0U) {
        return std::unexpected(HostInitError{
            .kind = HostInitErrorKind::kInvalidOptions,
            .message = "runtime max_concurrent_probes must be positive",
        });
    }
    return {};
}

[[nodiscard]] auto ValidateModuleName(std::string_view name) -> std::expected<void, HostInitError> {
    if (name.empty() || name.size() > kMaxModuleNameBytes) {
        return std::unexpected(HostInitError{
            .kind = HostInitErrorKind::kInvalidModuleName,
            .message = std::format("module name length {} must be in [1, {}]", name.size(), kMaxModuleNameBytes),
        });
    }
    if (name.contains('\0') || !IsValidUtf8(name)) {
        return std::unexpected(HostInitError{
            .kind = HostInitErrorKind::kInvalidModuleName,
            .message = "module name must be valid UTF-8 without embedded NUL bytes",
        });
    }
    return {};
}

[[nodiscard]] auto CreateHardenedEngine(const PluginRuntimeOptions& options) -> std::expected<wasmtime::Engine, HostInitError> {
    wasmtime::Config config;
    config.strategy(wasmtime::Strategy::Cranelift);
    config.cranelift_opt_level(wasmtime::OptLevel::Speed);
    config.parallel_compilation(true);
    config.epoch_interruption(true);
    config.max_wasm_stack(kMaxWasmStackBytes);

    // Tune per-memory virtual address reservation to slot_memory_limit_bytes + memory_guard_size_bytes
    // so multi-threaded asd workers do not multiply Wasmtime's default 6 GiB VA mappings per slot.
    wasmtime_config_memory_reservation_set(config.capi(), static_cast<std::uint64_t>(options.slot_memory_limit_bytes));
    wasmtime_config_memory_guard_size_set(config.capi(), static_cast<std::uint64_t>(options.memory_guard_size_bytes));
    wasmtime_config_memory_reservation_for_growth_set(config.capi(), 0ULL);
    wasmtime_config_memory_may_move_set(config.capi(), false);

    config.wasm_threads(false);
    config.shared_memory(false);
    config.wasm_multi_memory(false);
    config.wasm_memory64(false);
    config.wasm_tail_call(false);
    config.wasm_gc(false);
    config.wasm_function_references(false);
    config.wasm_exceptions(false);
    config.wasm_relaxed_simd(false);
    config.wasm_component_model(false);
    config.wasm_custom_page_sizes(false);
    wasmtime_config_gc_support_set(config.capi(), false);

    config.wasm_bulk_memory(true);
    config.wasm_reference_types(true);
    config.wasm_simd(true);
    config.wasm_multi_value(true);

    wasm_engine_t* raw_engine = wasm_engine_new_with_config(config.capi_release());
    if (raw_engine == nullptr) {
        return std::unexpected(HostInitError{
            .kind = HostInitErrorKind::kEngineError,
            .message = "failed to create hardened Wasmtime engine",
        });
    }
    return wasmtime::Engine{raw_engine};
}

[[nodiscard]] auto RegisterInertWasiStubs(wasmtime::Linker& linker) -> std::expected<void, HostInitError> {
    if (auto res = linker.func_wrap(kWasiPreview1Module, "fd_close", WasiFdCloseStub{}); !res) {
        return std::unexpected(HostInitError{.kind = HostInitErrorKind::kLinkError, .message = res.err().message()});
    }
    if (auto res = linker.func_wrap(kWasiPreview1Module, "fd_seek", WasiFdSeekStub{}); !res) {
        return std::unexpected(HostInitError{.kind = HostInitErrorKind::kLinkError, .message = res.err().message()});
    }
    if (auto res = linker.func_wrap(kWasiPreview1Module, "fd_write", WasiFdWriteStub{}); !res) {
        return std::unexpected(HostInitError{.kind = HostInitErrorKind::kLinkError, .message = res.err().message()});
    }
    if (auto res = linker.func_wrap(kWasiPreview1Module, "poll_oneoff", WasiPollOneoffStub{}); !res) {
        return std::unexpected(HostInitError{.kind = HostInitErrorKind::kLinkError, .message = res.err().message()});
    }
    return {};
}

[[nodiscard]] auto ShouldReplaceErrorChar(unsigned char ch) noexcept -> bool {
    return ch < kAsciiControlMin || ch == kAsciiDel || ch == ';' || ch == ',' || ch == '=';
}

struct CompiledWithHash {
    wasmtime::Module module;
    std::string sha256;
};

struct ModuleStateRecord {
    ModuleHealth state = ModuleHealth::kOk;
    bool file_stale = false;
    std::uint64_t generation = 0ULL;
    std::string serving_sha256;
    std::string error;
    std::filesystem::path source_path;
    ModuleContract contract;
    std::uint64_t mutation_seq = 0ULL;
};

struct RetryCandidate {
    std::string name;
    std::filesystem::path source_path;
    ModuleContract contract;
    std::uint64_t expected_mutation_seq = 0ULL;
};

struct RegisteredOwner {
    detail::CallGate* gate = nullptr;
    std::uint64_t last_count = 0ULL;
    detail::WorkerSweepFn sweep = nullptr;
    void* sweep_ctx = nullptr;
    bool reclaimed = false;
};

class SweepBatchGuard {
   public:
    explicit SweepBatchGuard(std::vector<RegisteredOwner>& owners) noexcept : owners_(owners) {}

    ~SweepBatchGuard() noexcept {
        for (RegisteredOwner& owner : owners_) {
            if (owner.reclaimed) {
                owner.reclaimed = false;
                owner.gate->LeaveReclaim();
            }
        }
    }

    SweepBatchGuard(const SweepBatchGuard&) = delete;
    auto operator=(const SweepBatchGuard&) -> SweepBatchGuard& = delete;
    SweepBatchGuard(SweepBatchGuard&&) = delete;
    auto operator=(SweepBatchGuard&&) -> SweepBatchGuard& = delete;

   private:
    std::vector<RegisteredOwner>& owners_;
};

}  // namespace

auto SanitizeModuleError(std::string_view raw, std::size_t max_bytes) -> std::string {
    if (raw.empty() || max_bytes == 0U) {
        return {};
    }

    std::string cleaned;
    cleaned.reserve(std::min(raw.size(), max_bytes));
    const bool valid_utf8 = IsValidUtf8(raw);

    for (const char ch : raw) {
        const auto uch = static_cast<unsigned char>(ch);
        if (ShouldReplaceErrorChar(uch)) {
            cleaned.push_back(' ');
        } else if (!valid_utf8 && uch >= kUtf8ContinuationMin) {
            cleaned.push_back('?');
        } else {
            cleaned.push_back(ch);
        }
    }

    if (cleaned.size() <= max_bytes) {
        return cleaned;
    }

    std::size_t cut_len = max_bytes;
    while (cut_len > 0U) {
        const auto next_byte = static_cast<std::uint8_t>(cleaned.at(cut_len));
        if (next_byte < kUtf8ContinuationMin || next_byte > kUtf8ContinuationMax) {
            break;
        }
        --cut_len;
    }
    cleaned.resize(cut_len);
    return cleaned;
}

namespace detail {

auto MemoryBudget::TryReserve(std::size_t bytes) noexcept -> std::optional<BudgetReservation> {
    if (bytes == 0U) {
        return BudgetReservation{this, 0U};
    }
    std::size_t current = reserved_bytes_.load(std::memory_order::relaxed);
    while (true) {
        if (limit_bytes_ > 0U) {
            if (bytes > limit_bytes_ || current > limit_bytes_ - bytes) {
                return std::nullopt;
            }
        } else if (current > std::numeric_limits<std::size_t>::max() - bytes) {
            return std::nullopt;
        }
        const std::size_t next = current + bytes;
        if (reserved_bytes_.compare_exchange_weak(current, next, std::memory_order::acq_rel, std::memory_order::relaxed)) {
            return BudgetReservation{this, bytes};
        }
    }
}

auto MemoryBudget::Release(std::size_t bytes) noexcept -> void {
    if (bytes > 0U) {
        reserved_bytes_.fetch_sub(bytes, std::memory_order::acq_rel);
    }
}

auto SaturatingDeadline(SteadyClock::time_point now, std::chrono::nanoseconds timeout) noexcept -> SteadyClock::time_point {
    if (timeout <= std::chrono::nanoseconds::zero()) {
        return now;
    }
    constexpr auto max_tp = SteadyClock::time_point::max();
    const auto clamped_timeout = std::chrono::duration_cast<SteadyClock::duration>(timeout);
    if (now >= SteadyClock::time_point{}) {
        const auto max_add = max_tp - now;
        if (clamped_timeout >= max_add) {
            return max_tp;
        }
    }
    return now + clamped_timeout;
}

auto ResolveCallDeadline(SteadyClock::time_point now, std::chrono::nanoseconds default_timeout, const CallOptions& options) noexcept
    -> SteadyClock::time_point {
    if (options.deadline.has_value() && options.timeout.has_value()) {
        return std::min(*options.deadline, SaturatingDeadline(now, *options.timeout));
    }
    if (options.deadline.has_value()) {
        return *options.deadline;
    }
    if (options.timeout.has_value()) {
        return SaturatingDeadline(now, *options.timeout);
    }
    return SaturatingDeadline(now, default_timeout);
}

auto ComputeEpochTicks(SteadyClock::time_point deadline, std::chrono::nanoseconds tick) noexcept -> std::optional<std::uint64_t> {
    const auto now = SteadyClock::now();
    if (now >= deadline) {
        return std::nullopt;
    }
    const auto remaining_ns = std::chrono::duration_cast<std::chrono::nanoseconds>(deadline - now).count();
    const auto tick_ns = tick.count();
    if (remaining_ns <= 0 || tick_ns <= 0) {
        return std::nullopt;
    }
    const auto rem = static_cast<std::uint64_t>(remaining_ns);
    const auto step = static_cast<std::uint64_t>(tick_ns);
    const std::uint64_t ceil_ticks = 1ULL + ((rem - 1ULL) / step);
    constexpr auto max_epoch_delta = static_cast<std::uint64_t>(std::numeric_limits<std::int64_t>::max());
    return (ceil_ticks >= max_epoch_delta) ? max_epoch_delta : (ceil_ticks + 1ULL);
}

auto IsInterruptTrap(const wasmtime::TrapError& err) noexcept -> bool {
    const auto* trap = std::get_if<wasmtime::Trap>(&err.data);
    return trap != nullptr && trap->code() == WASMTIME_TRAP_CODE_INTERRUPT;
}

auto ReadWasmFileBytes(const std::filesystem::path& wasm_path, std::size_t max_module_bytes)
    -> std::expected<std::vector<std::byte>, HostInitError> {
    std::ifstream file(wasm_path, std::ios::binary | std::ios::ate);
    if (!file.is_open()) {
        return std::unexpected(HostInitError{
            .kind = HostInitErrorKind::kFileReadError,
            .message = std::format("failed to open WASM module '{}'", wasm_path.string()),
        });
    }

    const std::ifstream::pos_type file_size = file.tellg();
    if (file_size <= 0) {
        return std::unexpected(HostInitError{
            .kind = HostInitErrorKind::kFileReadError,
            .message = std::format("WASM module '{}' is empty or unreadable", wasm_path.string()),
        });
    }

    const auto byte_count = static_cast<std::uint64_t>(file_size);
    if (byte_count > max_module_bytes) {
        return std::unexpected(HostInitError{
            .kind = HostInitErrorKind::kModuleTooLarge,
            .message = std::format("WASM module '{}' ({} bytes) exceeds max_module_bytes limit ({} bytes)", wasm_path.string(), byte_count,
                                   max_module_bytes),
        });
    }

    file.seekg(0, std::ios::beg);
    std::string raw_chars(static_cast<std::size_t>(byte_count), '\0');
    if (!file.read(raw_chars.data(), static_cast<std::streamsize>(raw_chars.size()))) {
        return std::unexpected(HostInitError{
            .kind = HostInitErrorKind::kFileReadError,
            .message = std::format("failed to read WASM module '{}'", wasm_path.string()),
        });
    }

    std::vector<std::byte> bytes(raw_chars.size());
    std::memcpy(bytes.data(), raw_chars.data(), bytes.size());
    return bytes;
}

}  // namespace detail

class PluginRuntime::Impl {
   public:
    using StateMap = std::unordered_map<std::string, ModuleStateRecord, detail::TransparentStringHash, std::equal_to<>>;

    Impl(PluginRuntimeOptions options, wasmtime::Engine engine, wasmtime::Linker linker)
        : options_(options),
          budget_(options.memory_budget_bytes),
          engine_(std::move(engine)),
          linker_(std::move(linker)),
          current_table_(std::make_shared<const detail::ModuleTable>()),
          owners_{RegisteredOwner{.gate = &publish_gate_, .last_count = 0ULL}},
          ticker_thread_([this](std::stop_token stop_token) -> void { RunTickerLoop(std::move(stop_token)); }) {}

    ~Impl() = default;
    Impl(const Impl&) = delete;
    auto operator=(const Impl&) -> Impl& = delete;
    Impl(Impl&&) = delete;
    auto operator=(Impl&&) -> Impl& = delete;

    [[nodiscard]] auto Options() const noexcept -> const PluginRuntimeOptions& { return options_; }
    [[nodiscard]] auto TickerParked() const noexcept -> bool { return ticker_parked_.load(std::memory_order::acquire); }
    [[nodiscard]] auto EpochTicks() const noexcept -> std::uint64_t { return epoch_ticks_.load(std::memory_order::relaxed); }
    [[nodiscard]] auto Budget() noexcept -> detail::MemoryBudget& { return budget_; }
    [[nodiscard]] auto Budget() const noexcept -> const detail::MemoryBudget& { return budget_; }
    [[nodiscard]] auto TableVersionSeqCst() const noexcept -> std::uint64_t { return table_version_.load(std::memory_order::seq_cst); }

    [[nodiscard]] auto SnapshotTable() const noexcept -> std::shared_ptr<const detail::ModuleTable> {
        const std::scoped_lock lock(owners_mutex_);
        return current_table_;
    }

    [[nodiscard]] auto ModuleCount() const -> std::size_t {
        const std::scoped_lock lock(owners_mutex_);
        return current_table_->modules.size();
    }

    [[nodiscard]] auto ModuleGeneration(std::string_view name) const -> std::optional<std::uint64_t> {
        const std::scoped_lock lock(owners_mutex_);
        const auto it = current_table_->modules.find(name);
        if (it == current_table_->modules.end()) {
            return std::nullopt;
        }
        return it->second->generation;
    }

    [[nodiscard]] auto HasModule(std::string_view name) const -> bool {
        const std::scoped_lock lock(owners_mutex_);
        return current_table_->modules.contains(name) || module_states_.contains(name);
    }

    [[nodiscard]] auto ModuleStatus(std::string_view name) const -> std::optional<ModuleStatusInfo> {
        const std::scoped_lock lock(owners_mutex_);
        const auto it = module_states_.find(name);
        if (it == module_states_.end()) {
            return std::nullopt;
        }
        return ToStatusInfo(it->first, it->second);
    }

    [[nodiscard]] auto ListModuleStatus() const -> std::vector<ModuleStatusInfo> {
        std::vector<ModuleStatusInfo> out;
        {
            const std::scoped_lock lock(owners_mutex_);
            out.reserve(module_states_.size());
            for (const auto& [name, rec] : module_states_) {
                out.push_back(ToStatusInfo(name, rec));
            }
        }
        std::ranges::sort(out, [](const ModuleStatusInfo& lhs, const ModuleStatusInfo& rhs) -> bool { return lhs.name < rhs.name; });
        return out;
    }

    [[nodiscard]] auto Validate(const PluginRuntime& runtime, std::span<const std::byte> wasm_bytes, const ModuleContract& contract) const
        -> std::expected<ValidatedModuleInfo, HostInitError> {
        if (const auto contract_ok = detail::ValidateModuleContract(contract); !contract_ok.has_value()) {
            return std::unexpected(contract_ok.error());
        }
        auto compiled = CompileBytesWithHash(wasm_bytes);
        if (!compiled.has_value()) {
            return std::unexpected(compiled.error());
        }
        return ValidateCompiled(runtime, compiled->module, compiled->sha256, contract);
    }

    [[nodiscard]] auto ValidateFile(const PluginRuntime& runtime, const std::filesystem::path& wasm_path,
                                    const ModuleContract& contract) const -> std::expected<ValidatedModuleInfo, HostInitError> {
        if (const auto contract_ok = detail::ValidateModuleContract(contract); !contract_ok.has_value()) {
            return std::unexpected(contract_ok.error());
        }
        auto bytes = detail::ReadWasmFileBytes(wasm_path, options_.max_module_bytes);
        if (!bytes.has_value()) {
            return std::unexpected(bytes.error());
        }
        return Validate(runtime, *bytes, contract);
    }

    [[nodiscard]] auto ValidateWat(const PluginRuntime& runtime, WatSource wat, const ModuleContract& contract) const
        -> std::expected<ValidatedModuleInfo, HostInitError> {
        if (const auto contract_ok = detail::ValidateModuleContract(contract); !contract_ok.has_value()) {
            return std::unexpected(contract_ok.error());
        }
        auto compiled = CompileWatWithHash(wat.text);
        if (!compiled.has_value()) {
            return std::unexpected(compiled.error());
        }
        return ValidateCompiled(runtime, compiled->module, compiled->sha256, contract);
    }

    [[nodiscard]] auto Publish(const PluginRuntime& runtime, std::string_view name, std::span<const std::byte> wasm_bytes,
                               const ModuleContract& contract) -> std::expected<std::uint64_t, HostInitError> {
        if (const auto valid = ValidateModuleName(name); !valid.has_value()) {
            return std::unexpected(valid.error());
        }
        if (const auto contract_ok = detail::ValidateModuleContract(contract); !contract_ok.has_value()) {
            return std::unexpected(contract_ok.error());
        }
        return PublishValidatedBytes(runtime, name, wasm_bytes, contract, {});
    }

    [[nodiscard]] auto PublishFile(const PluginRuntime& runtime, std::string_view name, const std::filesystem::path& wasm_path,
                                   const ModuleContract& contract) -> std::expected<std::uint64_t, HostInitError> {
        if (const auto valid = ValidateModuleName(name); !valid.has_value()) {
            return std::unexpected(valid.error());
        }
        if (const auto contract_ok = detail::ValidateModuleContract(contract); !contract_ok.has_value()) {
            return std::unexpected(contract_ok.error());
        }
        auto bytes = detail::ReadWasmFileBytes(wasm_path, options_.max_module_bytes);
        if (!bytes.has_value()) {
            return std::unexpected(bytes.error());
        }
        return PublishValidatedBytes(runtime, name, *bytes, contract, wasm_path);
    }

    [[nodiscard]] auto PublishWat(const PluginRuntime& runtime, std::string_view name, WatSource wat, const ModuleContract& contract)
        -> std::expected<std::uint64_t, HostInitError> {
        if (const auto valid = ValidateModuleName(name); !valid.has_value()) {
            return std::unexpected(valid.error());
        }
        if (const auto contract_ok = detail::ValidateModuleContract(contract); !contract_ok.has_value()) {
            return std::unexpected(contract_ok.error());
        }
        const std::scoped_lock writer_lock(writer_mutex_);
        if (const auto cap_ok = CheckPublishCapacityLocked(name); !cap_ok.has_value()) {
            return std::unexpected(cap_ok.error());
        }
        auto compiled = CompileWatWithHash(wat.text);
        if (!compiled.has_value()) {
            return std::unexpected(compiled.error());
        }
        return PublishCompiledLocked(runtime, name, std::move(*compiled), contract, {});
    }

    [[nodiscard]] auto RegisterFile(const PluginRuntime& runtime, std::string_view name, const std::filesystem::path& wasm_path,
                                    const ModuleContract& contract) -> std::expected<std::uint64_t, HostInitError> {
        if (const auto valid = ValidateModuleName(name); !valid.has_value()) {
            return std::unexpected(valid.error());
        }
        if (const auto contract_ok = detail::ValidateModuleContract(contract); !contract_ok.has_value()) {
            return std::unexpected(contract_ok.error());
        }
        const std::scoped_lock writer_lock(writer_mutex_);
        return RegisterFileLocked(runtime, name, wasm_path, contract);
    }

    [[nodiscard]] auto RecordFileFailed(std::string_view name, std::string_view message) -> std::expected<void, HostInitError> {
        if (const auto valid = ValidateModuleName(name); !valid.has_value()) {
            return std::unexpected(valid.error());
        }
        std::string key{name};
        std::string sanitized = SanitizeModuleError(message);
        const std::scoped_lock writer_lock(writer_mutex_);
        const std::uint64_t seq = ++next_mutation_seq_;
        const std::scoped_lock owners_lock(owners_mutex_);
        auto [it, inserted] = module_states_.try_emplace(std::move(key));
        static_cast<void>(inserted);
        it->second.state = ModuleHealth::kFailed;
        it->second.file_stale = true;
        it->second.error = std::move(sanitized);
        it->second.mutation_seq = seq;
        return {};
    }

    auto Unpublish(std::string_view name) -> bool {
        const std::scoped_lock writer_lock(writer_mutex_);
        const bool in_table = current_table_->modules.contains(name);
        if (!in_table) {
            const std::scoped_lock owners_lock(owners_mutex_);
            const auto state_it = module_states_.find(name);
            if (state_it == module_states_.end()) {
                return false;
            }
            module_states_.erase(state_it);
            return true;
        }
        auto new_table = std::make_shared<detail::ModuleTable>(*current_table_);
        new_table->version = current_table_->version + 1ULL;
        if (const auto it = new_table->modules.find(name); it != new_table->modules.end()) {
            new_table->modules.erase(it);
        }
        CommitAndSweepLocked(std::move(new_table), [name](StateMap& states) -> void {
            if (const auto state_it = states.find(name); state_it != states.end()) {
                states.erase(state_it);
            }
        });
        return true;
    }

    auto UnpublishAll() -> void {
        const std::scoped_lock writer_lock(writer_mutex_);
        auto new_table = std::make_shared<detail::ModuleTable>();
        new_table->version = current_table_->version + 1ULL;
        CommitAndSweepLocked(std::move(new_table), [](StateMap& states) -> void { states.clear(); });
    }

    auto RenewCache(const PluginRuntime& runtime) -> std::uint64_t {
        std::vector<RetryCandidate> retries;
        {
            const std::scoped_lock writer_lock(writer_mutex_);
            auto new_table = std::make_shared<detail::ModuleTable>();
            new_table->version = current_table_->version + 1ULL;
            new_table->modules.reserve(current_table_->modules.size());
            for (const auto& [name, old_pub] : current_table_->modules) {
                const std::uint64_t new_generation = ++next_generation_;
                auto renewed = std::make_shared<const detail::PublishedModule>(detail::PublishedModule{
                    .generation = new_generation,
                    .artifact = old_pub->artifact,
                });
                new_table->modules.emplace(name, std::move(renewed));
            }
            CommitAndSweepLocked(new_table, [&](StateMap& states) -> void {
                // Collect retry candidates first so any allocation failure leaves states and current_table_ untouched.
                for (const auto& [name, rec] : states) {
                    if (rec.state == ModuleHealth::kFailed && !rec.file_stale && !rec.source_path.empty()) {
                        retries.push_back(RetryCandidate{
                            .name = name,
                            .source_path = rec.source_path,
                            .contract = rec.contract,
                            .expected_mutation_seq = rec.mutation_seq,
                        });
                    }
                }
                for (const auto& [name, renewed] : new_table->modules) {
                    if (const auto state_it = states.find(name); state_it != states.end()) {
                        state_it->second.generation = renewed->generation;
                    }
                }
            });
        }

        // Recheck eligibility under writer_mutex_ using the runtime-wide monotonic mutation_seq so
        // interleaved SMD removals or replacements (even reusing the same stem) cannot ABA-match.
        for (const RetryCandidate& candidate : retries) {
            const std::scoped_lock writer_lock(writer_mutex_);
            bool eligible = false;
            {
                const std::scoped_lock owners_lock(owners_mutex_);
                const auto it = module_states_.find(candidate.name);
                eligible = (it != module_states_.end() && it->second.state == ModuleHealth::kFailed && !it->second.file_stale &&
                            it->second.mutation_seq == candidate.expected_mutation_seq);
            }
            if (eligible) {
                const auto retry_result = RegisterFileLocked(runtime, candidate.name, candidate.source_path, candidate.contract);
                static_cast<void>(retry_result);
            }
        }

        return TableVersionSeqCst();
    }

    [[nodiscard]] auto CloneEngine() const -> wasmtime::Engine { return engine_; }

    [[nodiscard]] auto CompileBytes(std::span<const std::byte> wasm_bytes) const -> std::expected<wasmtime::Module, HostInitError> {
        auto res = CompileBytesWithHash(wasm_bytes);
        if (!res.has_value()) {
            return std::unexpected(res.error());
        }
        return std::move(res->module);
    }

    [[nodiscard]] auto CompileWat(std::string_view wat) const -> std::expected<wasmtime::Module, HostInitError> {
        auto res = CompileWatWithHash(wat);
        if (!res.has_value()) {
            return std::unexpected(res.error());
        }
        return std::move(res->module);
    }

    [[nodiscard]] auto InstantiatePre(const wasmtime::Module& module) const -> std::expected<detail::InstancePre, HostInitError> {
        // Lock order invariant: writer_mutex_ -> linker_mutex_.
        const std::scoped_lock lock(linker_mutex_);
        wasmtime_instance_pre_t* raw_pre = nullptr;
        wasmtime_error_t* raw_err = wasmtime_linker_instantiate_pre(linker_.capi(), module.capi(), &raw_pre);
        if (raw_err != nullptr) {
            const wasmtime::Error error{raw_err};
            return std::unexpected(HostInitError{
                .kind = HostInitErrorKind::kLinkError,
                .message = error.message(),
            });
        }
        return detail::InstancePre{raw_pre};
    }

    [[nodiscard]] auto PeakActiveProbes() const noexcept -> std::size_t {
        const std::scoped_lock lock(probe_limiter_.mu);
        return probe_limiter_.peak;
    }

    auto RegisterGate(detail::CallGate* gate) -> void {
        const std::scoped_lock lock(owners_mutex_);
        owners_.push_back(RegisteredOwner{
            .gate = gate,
            .last_count = detail::GateCountOf(gate->LoadSeqCst()),
        });
    }

    auto DeregisterOwner(const detail::CallGate* gate, detail::WorkerClearFn clear_slots = nullptr, void* clear_ctx = nullptr) noexcept
        -> void {
        const std::scoped_lock lock(owners_mutex_);
        const auto it = std::ranges::find_if(owners_, [gate](const RegisteredOwner& entry) -> bool { return entry.gate == gate; });
        if (it != owners_.end()) {
            *it = owners_.back();
            owners_.pop_back();
        }
        if (clear_slots != nullptr) {
            clear_slots(clear_ctx);
        }
    }

    auto RegisterWorker(detail::WorkerRegistrationTarget target) -> void {
        const std::scoped_lock lock(owners_mutex_);
        owners_.push_back(RegisteredOwner{
            .gate = target.gate,
            .last_count = detail::GateCountOf(target.gate->LoadSeqCst()),
            .sweep = target.sweep,
            .sweep_ctx = target.sweep_ctx,
            .reclaimed = false,
        });
        target.sweep(target.sweep_ctx, current_table_);
    }

    auto OnGateEntered() noexcept -> void {
        if (!ticker_parked_.load(std::memory_order::seq_cst)) {
            return;
        }
        {
            const std::scoped_lock lock(ticker_mutex_);
            ticker_parked_.store(false, std::memory_order::seq_cst);
        }
        ticker_cv_.notify_one();
    }

   private:
    [[nodiscard]] static auto ToStatusInfo(const std::string& name, const ModuleStateRecord& rec) -> ModuleStatusInfo {
        return ModuleStatusInfo{
            .name = name,
            .state = rec.state,
            .file_stale = rec.file_stale,
            .generation = rec.generation,
            .serving_sha256 = rec.serving_sha256,
            .error = rec.error,
        };
    }

    [[nodiscard]] auto CompileBytesWithHash(std::span<const std::byte> wasm_bytes) const -> std::expected<CompiledWithHash, HostInitError> {
        if (wasm_bytes.size() > options_.max_module_bytes) {
            return std::unexpected(HostInitError{
                .kind = HostInitErrorKind::kModuleTooLarge,
                .message = "wasm module exceeds max_module_bytes limit",
            });
        }
        std::vector<std::uint8_t> bytes(wasm_bytes.size());
        if (!wasm_bytes.empty()) {
            std::memcpy(bytes.data(), wasm_bytes.data(), wasm_bytes.size());
        }
        auto engine = CloneEngine();
        auto module_res = wasmtime::Module::compile(engine, bytes);
        if (!module_res) {
            return std::unexpected(HostInitError{
                .kind = HostInitErrorKind::kCompileError,
                .message = module_res.err().message(),
            });
        }
        return CompiledWithHash{
            .module = module_res.unwrap(),
            .sha256 = detail::Sha256Hex(wasm_bytes),
        };
    }

    [[nodiscard]] auto CompileWatWithHash(std::string_view wat) const -> std::expected<CompiledWithHash, HostInitError> {
        if (wat.size() > options_.max_module_bytes) {
            return std::unexpected(HostInitError{
                .kind = HostInitErrorKind::kModuleTooLarge,
                .message = "WAT module text exceeds max_module_bytes limit",
            });
        }
        auto wasm_res = wasmtime::wat2wasm(wat);
        if (!wasm_res) {
            return std::unexpected(HostInitError{
                .kind = HostInitErrorKind::kCompileError,
                .message = wasm_res.err().message(),
            });
        }
        auto wasm_bytes = wasm_res.unwrap();
        if (wasm_bytes.size() > options_.max_module_bytes) {
            return std::unexpected(HostInitError{
                .kind = HostInitErrorKind::kModuleTooLarge,
                .message = "compiled WAT module exceeds max_module_bytes limit",
            });
        }
        auto engine = CloneEngine();
        auto module_res = wasmtime::Module::compile(engine, wasm_bytes);
        if (!module_res) {
            return std::unexpected(HostInitError{
                .kind = HostInitErrorKind::kCompileError,
                .message = module_res.err().message(),
            });
        }
        const auto byte_span = std::as_bytes(std::span<const std::uint8_t>{wasm_bytes});
        return CompiledWithHash{
            .module = module_res.unwrap(),
            .sha256 = detail::Sha256Hex(byte_span),
        };
    }

    struct ProbeLimiter {
        std::mutex mu;
        std::condition_variable cv;
        std::size_t active = 0U;
        std::size_t peak = 0U;
    };

    class ProbeSlotGuard {
       public:
        ProbeSlotGuard(ProbeLimiter& limiter, std::size_t limit) : limiter_(limiter) {
            std::unique_lock lock(limiter_.mu);
            limiter_.cv.wait(lock, [&] -> bool { return limiter_.active < limit; });
            ++limiter_.active;
            limiter_.peak = std::max(limiter_.peak, limiter_.active);
        }

        ~ProbeSlotGuard() noexcept {
            {
                const std::scoped_lock lock(limiter_.mu);
                --limiter_.active;
            }
            limiter_.cv.notify_one();
        }

        ProbeSlotGuard(const ProbeSlotGuard&) = delete;
        auto operator=(const ProbeSlotGuard&) -> ProbeSlotGuard& = delete;
        ProbeSlotGuard(ProbeSlotGuard&&) = delete;
        auto operator=(ProbeSlotGuard&&) -> ProbeSlotGuard& = delete;

       private:
        ProbeLimiter& limiter_;
    };

    [[nodiscard]] auto ValidateCompiled(const PluginRuntime& runtime, const wasmtime::Module& module, const std::string& sha256,
                                        const ModuleContract& contract) const -> std::expected<ValidatedModuleInfo, HostInitError> {
        auto instance_pre = InstantiatePre(module);
        if (!instance_pre.has_value()) {
            return std::unexpected(instance_pre.error());
        }

        auto inspected = detail::InspectModuleExports(module, contract, options_.slot_memory_limit_bytes);
        if (!inspected.has_value()) {
            return std::unexpected(inspected.error());
        }

        const ProbeSlotGuard probe_slot{probe_limiter_, options_.max_concurrent_probes};
        auto probe_engine = CloneEngine();
        const auto deadline = detail::SaturatingDeadline(detail::SteadyClock::now(), options_.init_timeout);
        detail::CallGate validation_gate;
        const detail::ScopedRuntimeGate gate_reg{runtime, validation_gate};
        const detail::GateGuard gate_guard{validation_gate, runtime};
        const auto probe_ok = detail::ProbeModuleForPublish(runtime, probe_engine, *instance_pre, inspected->entry_catalog, deadline);
        if (!probe_ok.has_value()) {
            return std::unexpected(probe_ok.error());
        }

        std::vector<std::string> entries(inspected->entry_catalog.Names().begin(), inspected->entry_catalog.Names().end());
        return ValidatedModuleInfo{
            .memory_ceiling_bytes = inspected->memory_ceiling_bytes,
            .exported_entries = std::move(entries),
            .sha256 = sha256,
        };
    }

    [[nodiscard]] auto PublishValidatedBytes(const PluginRuntime& runtime, std::string_view name, std::span<const std::byte> wasm_bytes,
                                             const ModuleContract& contract, const std::filesystem::path& source_path)
        -> std::expected<std::uint64_t, HostInitError> {
        const std::scoped_lock writer_lock(writer_mutex_);
        if (const auto cap_ok = CheckPublishCapacityLocked(name); !cap_ok.has_value()) {
            return std::unexpected(cap_ok.error());
        }
        auto compiled = CompileBytesWithHash(wasm_bytes);
        if (!compiled.has_value()) {
            return std::unexpected(compiled.error());
        }
        return PublishCompiledLocked(runtime, name, std::move(*compiled), contract, source_path);
    }

    [[nodiscard]] auto RegisterFileLocked(const PluginRuntime& runtime, std::string_view name, const std::filesystem::path& wasm_path,
                                          const ModuleContract& contract) -> std::expected<std::uint64_t, HostInitError> {
        // Check compiled-module admission first, but still record fail-closed ownership in module_states_
        // on failure so HasModule(name) remains true and never falls through to mod_lua.
        if (auto cap_ok = CheckPublishCapacityLocked(name); !cap_ok.has_value()) {
            RecordCompileFailureLocked(name, cap_ok.error().message, wasm_path, contract);
            return std::unexpected(std::move(cap_ok.error()));
        }
        auto bytes = detail::ReadWasmFileBytes(wasm_path, options_.max_module_bytes);
        if (!bytes.has_value()) {
            RecordCompileFailureLocked(name, bytes.error().message, wasm_path, contract);
            return std::unexpected(std::move(bytes.error()));
        }
        auto compiled = CompileBytesWithHash(*bytes);
        if (!compiled.has_value()) {
            RecordCompileFailureLocked(name, compiled.error().message, wasm_path, contract);
            return std::unexpected(std::move(compiled.error()));
        }
        auto published = PublishCompiledLocked(runtime, name, std::move(*compiled), contract, wasm_path);
        if (!published.has_value()) {
            RecordCompileFailureLocked(name, published.error().message, wasm_path, contract);
            return std::unexpected(std::move(published.error()));
        }
        return published;
    }

    auto RecordCompileFailureLocked(std::string_view name, std::string_view message, const std::filesystem::path& source_path,
                                    const ModuleContract& contract) -> void {
        // Stage all potentially throwing copies before acquiring owners_mutex_ and mutating live state.
        std::string key{name};
        std::string sanitized = SanitizeModuleError(message);
        std::filesystem::path staged_path{source_path};
        ModuleContract staged_contract{contract};
        const std::uint64_t seq = ++next_mutation_seq_;
        const std::scoped_lock owners_lock(owners_mutex_);
        auto [it, inserted] = module_states_.try_emplace(std::move(key));
        static_cast<void>(inserted);
        it->second.state = ModuleHealth::kFailed;
        it->second.file_stale = false;
        it->second.error = std::move(sanitized);
        it->second.source_path = std::move(staged_path);
        it->second.contract = std::move(staged_contract);
        it->second.mutation_seq = seq;
    }

    [[nodiscard]] auto CheckPublishCapacityLocked(std::string_view name) const -> std::expected<void, HostInitError> {
        if (!current_table_->modules.contains(name) && current_table_->modules.size() >= options_.max_modules) {
            return std::unexpected(HostInitError{
                .kind = HostInitErrorKind::kRegistryFull,
                .message = std::format("module registry is full (max_modules={})", options_.max_modules),
            });
        }
        return {};
    }

    [[nodiscard]] auto PublishCompiledLocked(const PluginRuntime& runtime, std::string_view name, CompiledWithHash compiled,
                                             const ModuleContract& contract, const std::filesystem::path& source_path)
        -> std::expected<std::uint64_t, HostInitError> {
        auto instance_pre = InstantiatePre(compiled.module);
        if (!instance_pre.has_value()) {
            return std::unexpected(instance_pre.error());
        }

        auto inspected = detail::InspectModuleExports(compiled.module, contract, options_.slot_memory_limit_bytes);
        if (!inspected.has_value()) {
            return std::unexpected(inspected.error());
        }

        const auto probe_ok = [&] -> std::expected<void, HostInitError> {
            const ProbeSlotGuard probe_slot{probe_limiter_, options_.max_concurrent_probes};
            auto probe_engine = CloneEngine();
            const auto deadline = detail::SaturatingDeadline(detail::SteadyClock::now(), options_.init_timeout);
            const detail::GateGuard publish_guard{publish_gate_, runtime};
            return detail::ProbeModuleForPublish(runtime, probe_engine, *instance_pre, inspected->entry_catalog, deadline);
        }();
        if (!probe_ok.has_value()) {
            return std::unexpected(probe_ok.error());
        }

        // Stage all potentially throwing allocations before CommitAndSweepLocked so live state and
        // current_table_ are updated together with noexcept moves.
        const std::uint64_t new_generation = ++next_generation_;
        const std::uint64_t seq = ++next_mutation_seq_;
        std::string state_key{name};
        std::string serving_sha256 = std::move(compiled.sha256);
        std::filesystem::path staged_path{source_path};
        ModuleContract staged_contract{contract};
        auto artifact = std::make_shared<const detail::CompiledArtifact>(detail::CompiledArtifact{
            .module = std::move(compiled.module),
            .instance_pre = std::move(*instance_pre),
            .memory_ceiling_bytes = inspected->memory_ceiling_bytes,
            .entry_catalog = std::move(inspected->entry_catalog),
        });
        auto published = std::make_shared<const detail::PublishedModule>(detail::PublishedModule{
            .generation = new_generation,
            .artifact = std::move(artifact),
        });

        const auto new_table = std::make_shared<detail::ModuleTable>(*current_table_);
        new_table->version = current_table_->version + 1ULL;
        new_table->modules.insert_or_assign(std::string{name}, std::move(published));

        CommitAndSweepLocked(new_table, [&](StateMap& states) -> void {
            auto [it, inserted] = states.try_emplace(std::move(state_key));
            static_cast<void>(inserted);
            it->second.state = ModuleHealth::kOk;
            it->second.file_stale = false;
            it->second.generation = new_generation;
            it->second.serving_sha256 = std::move(serving_sha256);
            it->second.error.clear();
            it->second.source_path = std::move(staged_path);
            it->second.contract = std::move(staged_contract);
            it->second.mutation_seq = seq;
        });
        return new_generation;
    }

    template <typename StateUpdater>
    auto CommitAndSweepLocked(const std::shared_ptr<const detail::ModuleTable>& new_table, StateUpdater&& update_state) -> void {
        std::shared_ptr<const detail::ModuleTable> old_table;
        {
            const std::scoped_lock owners_lock(owners_mutex_);
            std::forward<StateUpdater>(update_state)(module_states_);
            old_table = std::exchange(current_table_, new_table);
            table_version_.store(new_table->version, std::memory_order::seq_cst);
            const SweepBatchGuard batch_guard{owners_};
            for (RegisteredOwner& owner : owners_) {
                if (owner.sweep != nullptr && owner.gate->TryEnterReclaim()) {
                    owner.reclaimed = true;
                    owner.sweep(owner.sweep_ctx, new_table);
                }
            }
        }
    }

    [[nodiscard]] auto SampleGatesActive() noexcept -> bool {
        const std::unique_lock owners_lock(owners_mutex_, std::try_to_lock);
        if (!owners_lock.owns_lock()) {
            return true;
        }
        bool active = false;
        for (RegisteredOwner& entry : owners_) {
            const std::uint64_t word = entry.gate->LoadSeqCst();
            const std::uint64_t count = detail::GateCountOf(word);
            if (detail::GateStateOf(word) != detail::GateState::kIdle || count != entry.last_count) {
                entry.last_count = count;
                active = true;
            }
        }
        return active;
    }

    [[nodiscard]] auto WaitUntilTarget(std::stop_token& stop_token, detail::SteadyClock::time_point wake_at) noexcept -> bool {
        constexpr std::chrono::hours max_cv_wait_hours{24};
        constexpr auto max_cv_wait_step = std::chrono::duration_cast<std::chrono::nanoseconds>(max_cv_wait_hours);
        std::unique_lock lock(ticker_mutex_);
        while (!stop_token.stop_requested()) {
            const auto now = detail::SteadyClock::now();
            if (now >= wake_at) {
                return false;
            }
            const auto step_target = (wake_at - max_cv_wait_step > now) ? (now + max_cv_wait_step) : wake_at;
            if (ticker_cv_.wait_until(lock, stop_token, step_target, [&] -> bool { return stop_token.stop_requested(); })) {
                return true;
            }
        }
        return true;
    }

    auto RunTickerLoop(std::stop_token stop_token) noexcept -> void {
        std::uint64_t idle_ticks = 0ULL;
        while (!stop_token.stop_requested()) {
            // Always sleep at least options_.tick between consecutive epoch increments so that
            // ComputeEpochTicks (ceil(rem / tick) + 1) can never trigger premature interruption.
            const auto wake_at = detail::SaturatingDeadline(detail::SteadyClock::now(), options_.tick);
            if (WaitUntilTarget(stop_token, wake_at)) {
                break;
            }

            engine_.increment_epoch();
            epoch_ticks_.fetch_add(1ULL, std::memory_order::relaxed);

            if (SampleGatesActive()) {
                idle_ticks = 0ULL;
                continue;
            }
            ++idle_ticks;
            if (idle_ticks < options_.ticker_idle_ticks) {
                continue;
            }

            std::unique_lock lock(ticker_mutex_);
            if (stop_token.stop_requested()) {
                break;
            }
            ticker_parked_.store(true, std::memory_order::seq_cst);
            if (SampleGatesActive()) {
                ticker_parked_.store(false, std::memory_order::seq_cst);
                idle_ticks = 0ULL;
                continue;
            }
            ticker_cv_.wait(lock, stop_token, [this] -> bool { return !ticker_parked_.load(std::memory_order::seq_cst); });
            idle_ticks = 0ULL;
        }
    }

    PluginRuntimeOptions options_;
    detail::MemoryBudget budget_;
    wasmtime::Engine engine_;
    mutable std::mutex linker_mutex_;
    wasmtime::Linker linker_;

    mutable ProbeLimiter probe_limiter_;

    std::mutex writer_mutex_;
    std::uint64_t next_generation_ = 0ULL;
    std::uint64_t next_mutation_seq_ = 0ULL;
    detail::CallGate publish_gate_;

    mutable std::mutex owners_mutex_;
    std::shared_ptr<const detail::ModuleTable> current_table_;
    StateMap module_states_;
    std::atomic<std::uint64_t> table_version_{0ULL};
    std::vector<RegisteredOwner> owners_;

    std::mutex ticker_mutex_;
    std::condition_variable_any ticker_cv_;
    std::atomic<bool> ticker_parked_{false};
    std::atomic<std::uint64_t> epoch_ticks_{0ULL};

    // Declared last so it stops and joins before engine_, owners_, publish_gate_, and sync primitives are destroyed.
    std::jthread ticker_thread_;
};

PluginRuntime::PluginRuntime(PrivateTag /*tag*/, std::unique_ptr<Impl> impl) noexcept : impl_(std::move(impl)) {}

PluginRuntime::~PluginRuntime() = default;

auto PluginRuntime::Create(PluginRuntimeOptions options) -> std::expected<std::shared_ptr<PluginRuntime>, HostInitError> {
    if (const auto valid = ValidateRuntimeOptions(options); !valid.has_value()) {
        return std::unexpected(valid.error());
    }
    auto engine = CreateHardenedEngine(options);
    if (!engine.has_value()) {
        return std::unexpected(engine.error());
    }
    wasmtime::Linker linker{*engine};
    if (const auto wasi_ok = RegisterInertWasiStubs(linker); !wasi_ok.has_value()) {
        return std::unexpected(wasi_ok.error());
    }
    if (const auto host_ok = detail::RegisterHostImports(linker); !host_ok.has_value()) {
        return std::unexpected(host_ok.error());
    }

    auto impl = std::make_unique<Impl>(options, std::move(*engine), std::move(linker));
    return std::make_shared<PluginRuntime>(PrivateTag{}, std::move(impl));
}

auto PluginRuntime::Validate(std::span<const std::byte> wasm_bytes, const ModuleContract& contract) const
    -> std::expected<ValidatedModuleInfo, HostInitError> {
    return impl_->Validate(*this, wasm_bytes, contract);
}

auto PluginRuntime::ValidateFile(const std::filesystem::path& wasm_path, const ModuleContract& contract) const
    -> std::expected<ValidatedModuleInfo, HostInitError> {
    return impl_->ValidateFile(*this, wasm_path, contract);
}

auto PluginRuntime::ValidateWat(WatSource wat, const ModuleContract& contract) const -> std::expected<ValidatedModuleInfo, HostInitError> {
    return impl_->ValidateWat(*this, wat, contract);
}

auto PluginRuntime::Publish(std::string_view name, std::span<const std::byte> wasm_bytes, const ModuleContract& contract)
    -> std::expected<std::uint64_t, HostInitError> {
    return impl_->Publish(*this, name, wasm_bytes, contract);
}

auto PluginRuntime::PublishFile(std::string_view name, const std::filesystem::path& wasm_path, const ModuleContract& contract)
    -> std::expected<std::uint64_t, HostInitError> {
    return impl_->PublishFile(*this, name, wasm_path, contract);
}

auto PluginRuntime::PublishWat(std::string_view name, WatSource wat, const ModuleContract& contract)
    -> std::expected<std::uint64_t, HostInitError> {
    return impl_->PublishWat(*this, name, wat, contract);
}

auto PluginRuntime::RegisterFile(std::string_view name, const std::filesystem::path& wasm_path, const ModuleContract& contract)
    -> std::expected<std::uint64_t, HostInitError> {
    return impl_->RegisterFile(*this, name, wasm_path, contract);
}

auto PluginRuntime::RecordFileFailed(std::string_view name, std::string_view message) -> std::expected<void, HostInitError> {
    return impl_->RecordFileFailed(name, message);
}

auto PluginRuntime::Unpublish(std::string_view name) -> bool { return impl_->Unpublish(name); }
auto PluginRuntime::UnpublishAll() -> void { impl_->UnpublishAll(); }
auto PluginRuntime::RenewCache() -> std::uint64_t { return impl_->RenewCache(*this); }

auto PluginRuntime::Options() const noexcept -> const PluginRuntimeOptions& { return impl_->Options(); }
auto PluginRuntime::TickerParked() const noexcept -> bool { return impl_->TickerParked(); }
auto PluginRuntime::EpochTicks() const noexcept -> std::uint64_t { return impl_->EpochTicks(); }
auto PluginRuntime::MemoryBudgetBytes() const noexcept -> std::size_t { return impl_->Budget().LimitBytes(); }
auto PluginRuntime::ReservedMemoryBytes() const noexcept -> std::size_t { return impl_->Budget().ReservedBytes(); }
auto PluginRuntime::TableVersion() const noexcept -> std::uint64_t { return impl_->TableVersionSeqCst(); }
auto PluginRuntime::ModuleCount() const -> std::size_t { return impl_->ModuleCount(); }
auto PluginRuntime::ModuleGeneration(std::string_view name) const -> std::optional<std::uint64_t> { return impl_->ModuleGeneration(name); }
auto PluginRuntime::HasModule(std::string_view name) const -> bool { return impl_->HasModule(name); }
auto PluginRuntime::ModuleStatus(std::string_view name) const -> std::optional<ModuleStatusInfo> { return impl_->ModuleStatus(name); }
auto PluginRuntime::ListModuleStatus() const -> std::vector<ModuleStatusInfo> { return impl_->ListModuleStatus(); }

namespace detail {

auto RuntimeAccess::CloneEngine(const PluginRuntime& runtime) -> wasmtime::Engine { return runtime.impl_->CloneEngine(); }

auto RuntimeAccess::CompileBytes(const PluginRuntime& runtime, std::span<const std::byte> wasm_bytes)
    -> std::expected<wasmtime::Module, HostInitError> {
    return runtime.impl_->CompileBytes(wasm_bytes);
}

auto RuntimeAccess::CompileWat(const PluginRuntime& runtime, std::string_view wat) -> std::expected<wasmtime::Module, HostInitError> {
    return runtime.impl_->CompileWat(wat);
}

auto RuntimeAccess::InstantiatePre(const PluginRuntime& runtime, const wasmtime::Module& module)
    -> std::expected<InstancePre, HostInitError> {
    return runtime.impl_->InstantiatePre(module);
}

auto RuntimeAccess::TryReserveMemory(const PluginRuntime& runtime, std::size_t bytes) noexcept -> std::optional<BudgetReservation> {
    return runtime.impl_->Budget().TryReserve(bytes);
}

auto RuntimeAccess::TableVersionSeqCst(const PluginRuntime& runtime) noexcept -> std::uint64_t {
    return runtime.impl_->TableVersionSeqCst();
}

auto RuntimeAccess::SnapshotTable(const PluginRuntime& runtime) noexcept -> std::shared_ptr<const ModuleTable> {
    return runtime.impl_->SnapshotTable();
}

auto RuntimeAccess::RegisterGate(const PluginRuntime& runtime, CallGate* gate) -> void { runtime.impl_->RegisterGate(gate); }

auto RuntimeAccess::DeregisterGate(const PluginRuntime& runtime, const CallGate* gate) noexcept -> void {
    runtime.impl_->DeregisterOwner(gate);
}

auto RuntimeAccess::RegisterWorker(const PluginRuntime& runtime, WorkerRegistrationTarget target) -> void {
    runtime.impl_->RegisterWorker(target);
}

auto RuntimeAccess::DeregisterWorker(const PluginRuntime& runtime, const CallGate* gate, WorkerClearFn clear_slots,
                                     void* clear_ctx) noexcept -> void {
    runtime.impl_->DeregisterOwner(gate, clear_slots, clear_ctx);
}

auto RuntimeAccess::OnGateEntered(const PluginRuntime& runtime) noexcept -> void { runtime.impl_->OnGateEntered(); }

auto RuntimeAccess::PeakActiveProbes(const PluginRuntime& runtime) noexcept -> std::size_t { return runtime.impl_->PeakActiveProbes(); }

}  // namespace detail

}  // namespace aerospike::wasm
