#pragma once

#include <wasmtime/instance.h>
#include <wasmtime/store.h>

#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <expected>
#include <filesystem>
#include <functional>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <unordered_map>
#include <utility>
#include <vector>
#include <wasmtime/engine.hh>
#include <wasmtime/error.hh>
#include <wasmtime/linker.hh>
#include <wasmtime/module.hh>
#include <wasmtime/trap.hh>

#include "plugin_host.h"

namespace aerospike::wasm::detail {

using SteadyClock = std::chrono::steady_clock;

inline constexpr std::size_t kCacheLineBytes = 64U;
inline constexpr std::uint64_t kGateStateMask = 0x3ULL;
inline constexpr std::uint32_t kGateCountShift = 2U;

enum class GateState : std::uint8_t {
    kIdle = 0U,
    kInCall = 1U,
    kReclaiming = 2U,
};

[[nodiscard]] constexpr auto GateStateOf(std::uint64_t word) noexcept -> GateState { return static_cast<GateState>(word & kGateStateMask); }

[[nodiscard]] constexpr auto GateCountOf(std::uint64_t word) noexcept -> std::uint64_t { return word >> kGateCountShift; }

[[nodiscard]] constexpr auto MakeGateWord(std::uint64_t count, GateState state) noexcept -> std::uint64_t {
    return (count << kGateCountShift) | static_cast<std::uint64_t>(state);
}

class alignas(kCacheLineBytes) CallGate {
   public:
    CallGate() noexcept = default;
    ~CallGate() = default;
    CallGate(const CallGate&) = delete;
    auto operator=(const CallGate&) -> CallGate& = delete;
    CallGate(CallGate&&) = delete;
    auto operator=(CallGate&&) -> CallGate& = delete;

    [[nodiscard]] auto TryEnter() noexcept -> bool {
        std::uint64_t expected = state_.load(std::memory_order::seq_cst);
        if (GateStateOf(expected) != GateState::kIdle) {
            return false;
        }
        const std::uint64_t next_count = GateCountOf(expected) + 1ULL;
        const std::uint64_t desired = MakeGateWord(next_count, GateState::kInCall);
        return state_.compare_exchange_strong(expected, desired, std::memory_order::seq_cst, std::memory_order::seq_cst);
    }

    [[nodiscard]] auto AcquireForCall() noexcept -> bool {
        std::uint64_t expected = state_.load(std::memory_order::seq_cst);
        while (true) {
            const GateState current_state = GateStateOf(expected);
            if (current_state == GateState::kInCall) {
                return false;
            }
            if (current_state == GateState::kReclaiming) {
                state_.wait(expected, std::memory_order::seq_cst);
                expected = state_.load(std::memory_order::seq_cst);
                continue;
            }
            const std::uint64_t next_count = GateCountOf(expected) + 1ULL;
            const std::uint64_t desired = MakeGateWord(next_count, GateState::kInCall);
            if (state_.compare_exchange_weak(expected, desired, std::memory_order::seq_cst, std::memory_order::seq_cst)) {
                return true;
            }
        }
    }

    auto Leave() noexcept -> void {
        const std::uint64_t current = state_.load(std::memory_order::relaxed);
        const std::uint64_t idle_word = MakeGateWord(GateCountOf(current), GateState::kIdle);
        state_.store(idle_word, std::memory_order::seq_cst);
    }

    [[nodiscard]] auto TryEnterReclaim() noexcept -> bool {
        std::uint64_t expected = state_.load(std::memory_order::seq_cst);
        while (GateStateOf(expected) == GateState::kIdle) {
            const std::uint64_t desired = MakeGateWord(GateCountOf(expected), GateState::kReclaiming);
            if (state_.compare_exchange_weak(expected, desired, std::memory_order::seq_cst, std::memory_order::seq_cst)) {
                return true;
            }
        }
        return false;
    }

    [[nodiscard]] auto AcquireForReclaimWait() noexcept -> bool {
        std::uint64_t expected = state_.load(std::memory_order::seq_cst);
        while (true) {
            const GateState current_state = GateStateOf(expected);
            if (current_state == GateState::kInCall) {
                return false;
            }
            if (current_state == GateState::kReclaiming) {
                state_.wait(expected, std::memory_order::seq_cst);
                expected = state_.load(std::memory_order::seq_cst);
                continue;
            }
            const std::uint64_t desired = MakeGateWord(GateCountOf(expected), GateState::kReclaiming);
            if (state_.compare_exchange_weak(expected, desired, std::memory_order::seq_cst, std::memory_order::seq_cst)) {
                return true;
            }
        }
    }

    auto LeaveReclaim() noexcept -> void {
        const std::uint64_t current = state_.load(std::memory_order::relaxed);
        const std::uint64_t idle_word = MakeGateWord(GateCountOf(current), GateState::kIdle);
        state_.store(idle_word, std::memory_order::seq_cst);
        state_.notify_all();
    }

    [[nodiscard]] auto IsInCall() const noexcept -> bool {
        return GateStateOf(state_.load(std::memory_order::acquire)) == GateState::kInCall;
    }

    [[nodiscard]] auto LoadSeqCst() const noexcept -> std::uint64_t { return state_.load(std::memory_order::seq_cst); }

   private:
    std::atomic<std::uint64_t> state_{MakeGateWord(0ULL, GateState::kIdle)};
};

struct InstancePreDeleter {
    auto operator()(wasmtime_instance_pre_t* ptr) const noexcept -> void {
        if (ptr != nullptr) {
            wasmtime_instance_pre_delete(ptr);
        }
    }
};

class InstancePre {
   public:
    InstancePre() noexcept = default;
    explicit InstancePre(wasmtime_instance_pre_t* raw) noexcept : handle_(raw) {}
    [[nodiscard]] auto Capi() const noexcept -> const wasmtime_instance_pre_t* { return handle_.get(); }

   private:
    std::unique_ptr<wasmtime_instance_pre_t, InstancePreDeleter> handle_;
};

class MemoryBudget;

class BudgetReservation {
   public:
    BudgetReservation() noexcept = default;
    BudgetReservation(MemoryBudget* budget, std::size_t bytes) noexcept : budget_(budget), bytes_(bytes) {}
    ~BudgetReservation() { Release(); }

    BudgetReservation(const BudgetReservation&) = delete;
    auto operator=(const BudgetReservation&) -> BudgetReservation& = delete;

    BudgetReservation(BudgetReservation&& other) noexcept
        : budget_(std::exchange(other.budget_, nullptr)), bytes_(std::exchange(other.bytes_, 0U)) {}

    auto operator=(BudgetReservation&& other) noexcept -> BudgetReservation& {
        if (this != &other) {
            Release();
            budget_ = std::exchange(other.budget_, nullptr);
            bytes_ = std::exchange(other.bytes_, 0U);
        }
        return *this;
    }

    [[nodiscard]] auto Bytes() const noexcept -> std::size_t { return bytes_; }

   private:
    auto Release() noexcept -> void;

    MemoryBudget* budget_ = nullptr;
    std::size_t bytes_ = 0U;
};

class MemoryBudget {
   public:
    explicit MemoryBudget(std::size_t limit_bytes) noexcept : limit_bytes_(limit_bytes) {}

    [[nodiscard]] auto LimitBytes() const noexcept -> std::size_t { return limit_bytes_; }
    [[nodiscard]] auto ReservedBytes() const noexcept -> std::size_t { return reserved_bytes_.load(std::memory_order::acquire); }
    [[nodiscard]] auto TryReserve(std::size_t bytes) noexcept -> std::optional<BudgetReservation>;
    auto Release(std::size_t bytes) noexcept -> void;

   private:
    std::size_t limit_bytes_ = 0U;
    std::atomic<std::size_t> reserved_bytes_{0U};
};

inline auto BudgetReservation::Release() noexcept -> void {
    if (budget_ != nullptr && bytes_ > 0U) {
        budget_->Release(bytes_);
    }
    budget_ = nullptr;
    bytes_ = 0U;
}

[[nodiscard]] auto SaturatingDeadline(SteadyClock::time_point now, std::chrono::nanoseconds timeout) noexcept -> SteadyClock::time_point;

[[nodiscard]] auto ResolveCallDeadline(SteadyClock::time_point now, std::chrono::nanoseconds default_timeout,
                                       const CallOptions& options) noexcept -> SteadyClock::time_point;

[[nodiscard]] auto ComputeEpochTicks(SteadyClock::time_point deadline, std::chrono::nanoseconds tick) noexcept
    -> std::optional<std::uint64_t>;

[[nodiscard]] auto IsInterruptTrap(const wasmtime::TrapError& err) noexcept -> bool;

auto ConfigureStoreLimiter(wasmtime_store_t* raw_store, const PluginRuntimeOptions& options) noexcept -> void;

struct TransparentStringHash {
    using is_transparent = void;

    [[nodiscard]] auto operator()(std::string_view text) const noexcept -> std::size_t { return std::hash<std::string_view>{}(text); }
};

class CompiledEntryCatalog {
   public:
    using IndexMap = std::unordered_map<std::string, std::size_t, TransparentStringHash, std::equal_to<>>;

    CompiledEntryCatalog() = default;

    CompiledEntryCatalog(std::vector<std::string> names, IndexMap index_by_name) noexcept
        : names_(std::move(names)), index_by_name_(std::move(index_by_name)) {}

    [[nodiscard]] auto Find(std::string_view name) const noexcept -> std::optional<std::size_t> {
        const auto it = index_by_name_.find(name);
        if (it == index_by_name_.end()) {
            return std::nullopt;
        }
        return it->second;
    }

    [[nodiscard]] auto NameAt(std::size_t index) const noexcept -> std::string_view {
        return std::span<const std::string>{names_}.subspan(index, 1U).front();
    }

    [[nodiscard]] auto Names() const noexcept -> std::span<const std::string> { return names_; }
    [[nodiscard]] auto Size() const noexcept -> std::size_t { return names_.size(); }

   private:
    std::vector<std::string> names_;
    IndexMap index_by_name_;
};

struct InspectedModule {
    std::size_t memory_ceiling_bytes = 0U;
    CompiledEntryCatalog entry_catalog;
};

struct CompiledArtifact {
    wasmtime::Module module;
    InstancePre instance_pre;
    std::size_t memory_ceiling_bytes = 0U;
    CompiledEntryCatalog entry_catalog;
};

struct PublishedModule {
    std::uint64_t generation = 0ULL;
    std::shared_ptr<const CompiledArtifact> artifact;
};

struct ModuleTable {
    using ModuleMap = std::unordered_map<std::string, std::shared_ptr<const PublishedModule>, TransparentStringHash, std::equal_to<>>;

    std::uint64_t version = 0ULL;
    ModuleMap modules;
};

using WorkerSweepFn = void (*)(void* ctx, const std::shared_ptr<const ModuleTable>& new_table) noexcept;
using WorkerClearFn = void (*)(void* ctx) noexcept;

struct WorkerRegistrationTarget {
    CallGate* gate = nullptr;
    WorkerSweepFn sweep = nullptr;
    void* sweep_ctx = nullptr;
};

[[nodiscard]] auto ReadWasmFileBytes(const std::filesystem::path& wasm_path, std::size_t max_module_bytes)
    -> std::expected<std::vector<std::byte>, HostInitError>;

[[nodiscard]] auto ValidateModuleContract(const ModuleContract& contract) -> std::expected<void, HostInitError>;

[[nodiscard]] auto InspectModuleExports(const wasmtime::Module& module, const ModuleContract& contract, std::size_t slot_memory_limit_bytes)
    -> std::expected<InspectedModule, HostInitError>;

[[nodiscard]] auto ProbeModuleForPublish(const PluginRuntime& runtime, wasmtime::Engine& engine, const InstancePre& instance_pre,
                                         const CompiledEntryCatalog& entry_catalog, SteadyClock::time_point deadline)
    -> std::expected<void, HostInitError>;

[[nodiscard]] auto RegisterHostImports(wasmtime::Linker& linker) -> std::expected<void, HostInitError>;

struct RuntimeAccess {
    [[nodiscard]] static auto CloneEngine(const PluginRuntime& runtime) -> wasmtime::Engine;
    [[nodiscard]] static auto CompileBytes(const PluginRuntime& runtime, std::span<const std::byte> wasm_bytes)
        -> std::expected<wasmtime::Module, HostInitError>;
    [[nodiscard]] static auto CompileWat(const PluginRuntime& runtime, std::string_view wat)
        -> std::expected<wasmtime::Module, HostInitError>;
    [[nodiscard]] static auto InstantiatePre(const PluginRuntime& runtime, const wasmtime::Module& module)
        -> std::expected<InstancePre, HostInitError>;
    [[nodiscard]] static auto TryReserveMemory(const PluginRuntime& runtime, std::size_t bytes) noexcept
        -> std::optional<BudgetReservation>;
    [[nodiscard]] static auto TableVersionSeqCst(const PluginRuntime& runtime) noexcept -> std::uint64_t;
    [[nodiscard]] static auto SnapshotTable(const PluginRuntime& runtime) noexcept -> std::shared_ptr<const ModuleTable>;
    static auto RegisterGate(const PluginRuntime& runtime, CallGate* gate) -> void;
    static auto DeregisterGate(const PluginRuntime& runtime, const CallGate* gate) noexcept -> void;
    static auto RegisterWorker(const PluginRuntime& runtime, WorkerRegistrationTarget target) -> void;
    static auto DeregisterWorker(const PluginRuntime& runtime, const CallGate* gate, WorkerClearFn clear_slots, void* clear_ctx) noexcept
        -> void;
    static auto OnGateEntered(const PluginRuntime& runtime) noexcept -> void;
    [[nodiscard]] static auto PeakActiveProbes(const PluginRuntime& runtime) noexcept -> std::size_t;
};

class GateRegistration {
   public:
    GateRegistration(std::shared_ptr<PluginRuntime> runtime, CallGate* gate) : runtime_(std::move(runtime)), gate_(gate) {
        RuntimeAccess::RegisterGate(*runtime_, gate_);
    }

    ~GateRegistration() {
        if (runtime_ != nullptr && gate_ != nullptr) {
            RuntimeAccess::DeregisterGate(*runtime_, gate_);
        }
    }

    GateRegistration(const GateRegistration&) = delete;
    auto operator=(const GateRegistration&) -> GateRegistration& = delete;
    GateRegistration(GateRegistration&&) = delete;
    auto operator=(GateRegistration&&) -> GateRegistration& = delete;

   private:
    std::shared_ptr<PluginRuntime> runtime_;
    CallGate* gate_ = nullptr;
};

class ScopedRuntimeGate {
   public:
    ScopedRuntimeGate(const PluginRuntime& runtime, CallGate& gate) : runtime_(runtime), gate_(gate) {
        RuntimeAccess::RegisterGate(runtime_, &gate_);
    }

    ~ScopedRuntimeGate() noexcept { RuntimeAccess::DeregisterGate(runtime_, &gate_); }

    ScopedRuntimeGate(const ScopedRuntimeGate&) = delete;
    auto operator=(const ScopedRuntimeGate&) -> ScopedRuntimeGate& = delete;
    ScopedRuntimeGate(ScopedRuntimeGate&&) = delete;
    auto operator=(ScopedRuntimeGate&&) -> ScopedRuntimeGate& = delete;

   private:
    const PluginRuntime& runtime_;
    CallGate& gate_;
};

class GateGuard {
   public:
    GateGuard(CallGate& gate, const PluginRuntime& runtime) noexcept : gate_(gate), entered_(gate_.TryEnter()) {
        if (entered_) {
            RuntimeAccess::OnGateEntered(runtime);
        }
    }

    ~GateGuard() {
        if (entered_) {
            gate_.Leave();
        }
    }

    GateGuard(const GateGuard&) = delete;
    auto operator=(const GateGuard&) -> GateGuard& = delete;
    GateGuard(GateGuard&&) = delete;
    auto operator=(GateGuard&&) -> GateGuard& = delete;

    [[nodiscard]] auto Entered() const noexcept -> bool { return entered_; }

   private:
    CallGate& gate_;
    bool entered_ = false;
};

class ReclaimGuard {
   public:
    explicit ReclaimGuard(CallGate& gate) noexcept : gate_(gate) {}
    ~ReclaimGuard() noexcept { gate_.LeaveReclaim(); }

    ReclaimGuard(const ReclaimGuard&) = delete;
    auto operator=(const ReclaimGuard&) -> ReclaimGuard& = delete;
    ReclaimGuard(ReclaimGuard&&) = delete;
    auto operator=(ReclaimGuard&&) -> ReclaimGuard& = delete;

   private:
    CallGate& gate_;
};

}  // namespace aerospike::wasm::detail
