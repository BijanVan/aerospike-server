#include "plugin_host.h"

#ifdef __linux__
#include <sys/random.h>
#include <sys/types.h>

#include <cerrno>
#elifdef __APPLE__
#include <cstdlib>
#else
#include <random>
#endif

#include <wasm.h>
#include <wasmtime/error.h>
#include <wasmtime/instance.h>
#include <wasmtime/store.h>
#include <wasmtime/trap.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <exception>
#include <expected>
#include <filesystem>
#include <format>
#include <functional>
#include <initializer_list>
#include <limits>
#include <list>
#include <map>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <tuple>
#include <type_traits>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <variant>
#include <vector>
#include <wasmtime/_func_class.hh>
#include <wasmtime/_store_class.hh>
#include <wasmtime/engine.hh>
#include <wasmtime/error.hh>
#include <wasmtime/func.hh>  // IWYU pragma: keep (provides WasmHostFunc & WasmType specializations)
#include <wasmtime/instance.hh>
#include <wasmtime/linker.hh>
#include <wasmtime/memory.hh>
#include <wasmtime/module.hh>
#include <wasmtime/span.hh>
#include <wasmtime/trap.hh>
#include <wasmtime/types/_val_class.hh>
#include <wasmtime/types/export.hh>
#include <wasmtime/types/extern.hh>
#include <wasmtime/types/func.hh>
#include <wasmtime/types/memory.hh>

#include "plugin_abi.h"
#include "plugin_internal.h"
#include "wire_value.h"

namespace aerospike::wasm {

namespace detail {

struct HostServicesAccess {
    [[nodiscard]] static auto InCall(HostServices& services) noexcept -> bool& { return services.in_call_; }

    [[nodiscard]] static auto ProtocolObserver(HostServices& services) noexcept -> CallProtocolObserver* {
        return services.ProtocolObserver();
    }
};

}  // namespace detail

namespace {

using AllocFunc = wasmtime::TypedFunc<std::tuple<std::uint32_t, std::uint32_t>, std::uint32_t>;
using DeallocFunc = wasmtime::TypedFunc<std::uint32_t, std::monostate>;
using EntryFunc = wasmtime::TypedFunc<std::tuple<std::uint32_t, std::uint32_t>, std::int32_t>;

constexpr std::uint32_t kInitialScratchBytes = 4'096U;
constexpr std::size_t kSmallHookStackBytes = 256U;
constexpr auto kCancelPollInterval = std::chrono::milliseconds{10};
constexpr std::uint8_t kUtf8ContinuationMin = 0x80U;
constexpr std::uint8_t kUtf8ContinuationMax = 0xBFU;
constexpr std::int64_t kMaxStoreTableElements = 65'536;
constexpr std::int64_t kMaxStoreInstances = 1;
constexpr std::int64_t kMaxStoreTables = 4;
constexpr std::int64_t kMaxStoreMemories = 1;

struct GuestSlice {
    std::uint32_t ptr = 0U;
    std::uint32_t len = 0U;
};

struct GuestScratch {
    std::uint32_t ptr = 0U;
    std::uint32_t capacity = 0U;
};

struct StateWriteSizes {
    std::size_t key_bytes = 0U;
    std::optional<std::size_t> existing_value_bytes;
    std::size_t new_value_bytes = 0U;
};

constexpr std::array<std::string_view, 5U> kReservedAbiExports{
    "memory",
    "_initialize",
    "abi_version",
    "alloc",
    "dealloc",
};

[[nodiscard]] auto IsReservedAbiExport(std::string_view name) noexcept -> bool {
    return std::ranges::any_of(kReservedAbiExports, [name](std::string_view reserved) noexcept -> bool { return reserved == name; });
}

[[nodiscard]] auto IsPluginEntryFuncType(wasmtime::FuncType::Ref func_type) -> bool {
    const auto params = func_type.params();
    const auto results = func_type.results();
    if (params.size() != 2U || results.size() != 1U) {
        return false;
    }
    const auto i32_type = wasmtime::ValType::i32();
    const wasmtime::ValType::Ref i32_ref{i32_type};
    const bool params_ok = std::ranges::all_of(params, [i32_ref](wasmtime::ValType::Ref ty) -> bool { return ty == i32_ref; });
    const bool results_ok = std::ranges::all_of(results, [i32_ref](wasmtime::ValType::Ref ty) -> bool { return ty == i32_ref; });
    return params_ok && results_ok;
}

[[nodiscard]] auto ComputeMemoryExportCeiling(wasmtime::MemoryType::Ref mem_type, std::size_t slot_memory_limit_bytes) noexcept
    -> std::size_t {
    const auto max_pages = mem_type.max();
    if (!max_pages.has_value()) {
        return slot_memory_limit_bytes;
    }
    const std::uint64_t page_size = mem_type.page_size();
    if (page_size == 0U || *max_pages > slot_memory_limit_bytes / page_size) {
        return slot_memory_limit_bytes;
    }
    return (*max_pages) * page_size;
}

[[nodiscard]] auto SystemNowMs() noexcept -> std::int64_t {
    const auto now = std::chrono::system_clock::now().time_since_epoch();
    return std::chrono::duration_cast<std::chrono::milliseconds>(now).count();
}

[[nodiscard]] auto SystemRandomU64() noexcept -> std::expected<std::uint64_t, HostError> {
    std::array<std::byte, sizeof(std::uint64_t)> buf{};
#ifdef __linux__
    std::size_t filled = 0U;
    while (filled < buf.size()) {
        const auto remaining = std::span<std::byte>{buf}.subspan(filled);
        const ssize_t count = ::getrandom(remaining.data(), remaining.size(), 0U);
        if (count < 0) {
            if (errno == EINTR) {
                continue;
            }
            return std::unexpected(HostError::kInternal);
        }
        if (count == 0) {
            return std::unexpected(HostError::kInternal);
        }
        filled += static_cast<std::size_t>(count);
    }
#elifdef __APPLE__
    ::arc4random_buf(buf.data(), buf.size());
#else
    try {
        std::random_device rd;
        const std::uint32_t lo = rd();
        const std::uint32_t hi = rd();
        const std::uint64_t combined = (static_cast<std::uint64_t>(hi) << 32U) | static_cast<std::uint64_t>(lo);
        std::memcpy(buf.data(), &combined, sizeof(combined));
    } catch (...) {
        return std::unexpected(HostError::kInternal);
    }
#endif
    std::uint64_t result = 0ULL;
    std::memcpy(&result, buf.data(), sizeof(result));
    return result;
}

[[nodiscard]] auto GetInstanceMemory(wasmtime::Store& store, wasmtime::Instance& instance)
    -> std::expected<wasmtime::Memory, HostInitError> {
    const auto exported = instance.get(store, "memory");
    if (!exported.has_value()) {
        return std::unexpected(HostInitError{
            .kind = HostInitErrorKind::kMissingExport,
            .message = "missing required exported linear memory 'memory'",
        });
    }
    const auto* memory = std::get_if<wasmtime::Memory>(&*exported);
    if (memory == nullptr) {
        return std::unexpected(HostInitError{
            .kind = HostInitErrorKind::kInvalidExportSignature,
            .message = "export 'memory' is not a linear memory",
        });
    }
    return *memory;
}

[[nodiscard]] auto SliceGuestMemory(wasmtime::Span<std::uint8_t> mem, GuestSlice slice) noexcept -> std::optional<std::span<std::byte>> {
    const std::uint64_t start = slice.ptr;
    const std::uint64_t end = start + static_cast<std::uint64_t>(slice.len);
    if (std::cmp_greater(end, mem.size())) {
        return std::nullopt;
    }
    const auto full_bytes = std::as_writable_bytes(std::span<std::uint8_t>{mem.data(), mem.size()});
    return full_bytes.subspan(static_cast<std::size_t>(start), static_cast<std::size_t>(slice.len));
}

[[nodiscard]] auto TruncateValidUtf8(std::span<const std::byte> valid_utf8, std::size_t max_bytes) noexcept -> std::span<const std::byte> {
    if (valid_utf8.size() <= max_bytes) {
        return valid_utf8;
    }
    std::size_t cut_len = max_bytes;
    while (cut_len > 0U) {
        const auto next_byte = std::to_integer<std::uint8_t>(valid_utf8.subspan(cut_len, 1U).front());
        if (next_byte < kUtf8ContinuationMin || next_byte > kUtf8ContinuationMax) {
            break;
        }
        --cut_len;
    }
    return valid_utf8.first(cut_len);
}

[[nodiscard]] constexpr auto SanitizeHostError(HostError error) noexcept -> HostError {
    switch (error) {
        case HostError::kInternal:
        case HostError::kNotFound:
        case HostError::kInvalidArgument:
        case HostError::kTooLarge:
        case HostError::kUnsupported:
        case HostError::kTimeout:
        case HostError::kStorageError:
            return error;
        case HostError::kRetryLimitExceeded:
        case HostError::kInvalidResponse:
            break;
    }
    return HostError::kInternal;
}

auto ClearServiceDiagnostic(HostServices& services) noexcept -> void {
    if (auto* observer = detail::HostServicesAccess::ProtocolObserver(services); observer != nullptr) {
        observer->OnClearDiagnostic();
    }
}

[[nodiscard]] auto CanCommitGuestStateWrite(const SessionState& session, const StateWriteSizes& sizes) noexcept -> bool {
    const SessionQuotas& quotas = session.Quotas();
    const std::size_t current_entries = session.StateEntryCount();
    const std::size_t current_bytes = session.StateBytes();

    if (!sizes.existing_value_bytes.has_value()) {
        if (quotas.max_state_entries > 0U && current_entries >= quotas.max_state_entries) {
            return false;
        }
        const std::size_t added_bytes = sizes.key_bytes + sizes.new_value_bytes;
        return quotas.max_state_bytes == 0U ||
               (added_bytes <= quotas.max_state_bytes && current_bytes <= quotas.max_state_bytes - added_bytes);
    }

    const std::size_t old_value_bytes = *sizes.existing_value_bytes;
    if (sizes.new_value_bytes <= old_value_bytes) {
        return true;
    }
    const std::size_t delta_bytes = sizes.new_value_bytes - old_value_bytes;
    return quotas.max_state_bytes == 0U || (delta_bytes <= quotas.max_state_bytes && current_bytes <= quotas.max_state_bytes - delta_bytes);
}

template <typename Fn>
[[nodiscard]] auto WithStackKey(std::span<const std::byte> key_bytes, const Fn& fn) {
    if (key_bytes.size() <= kSmallHookStackBytes) {
        std::array<char, kSmallHookStackBytes> buf{};
        if (!key_bytes.empty()) {
            std::memcpy(buf.data(), key_bytes.data(), key_bytes.size());
        }
        return fn(std::string_view{buf.data(), key_bytes.size()});
    }
    std::array<char, kMaxStateKeyBytes> buf{};
    std::memcpy(buf.data(), key_bytes.data(), key_bytes.size());
    return fn(std::string_view{buf.data(), key_bytes.size()});
}

[[nodiscard]] auto CopyValidatedBinName(std::span<const std::byte> bytes, std::array<char, kMaxBinNameBytes>& buf) noexcept
    -> std::optional<std::string_view> {
    if (bytes.size() > kMaxBinNameBytes || !IsValidUtf8(bytes)) {
        return std::nullopt;
    }
    if (!bytes.empty()) {
        std::memcpy(buf.data(), bytes.data(), bytes.size());
    }
    const std::string_view name{buf.data(), bytes.size()};
    if (name.contains('\0')) {
        return std::nullopt;
    }
    return name;
}

[[nodiscard]] auto WriteProbedBytes(std::span<const std::byte> src, std::span<std::byte> dst) noexcept -> std::int64_t {
    if (src.size() > kMaxWireBytes) {
        return static_cast<std::int64_t>(ToWireCode(HostError::kTooLarge));
    }
    if (src.size() <= dst.size() && !src.empty()) {
        std::memcpy(dst.data(), src.data(), src.size());
    }
    return static_cast<std::int64_t>(src.size());
}

[[nodiscard]] auto WriteProbedValue(const Value& value, std::span<std::byte> dst) -> std::int64_t {
    EncodedValueBuffer encoded;
    if (const auto enc = Encode(value, encoded); !enc.has_value()) {
        const HostError err = (enc.error() == WireError::kSizeLimitExceeded || enc.error() == WireError::kElementLimitExceeded ||
                               enc.error() == WireError::kDepthExceeded)
                                  ? HostError::kTooLarge
                                  : HostError::kInternal;
        return static_cast<std::int64_t>(ToWireCode(err));
    }
    return WriteProbedBytes(encoded.Bytes(), dst);
}

struct StoreState {
    std::optional<wasmtime::Memory> memory;
    HostServices* services = nullptr;
    const HostServices* cancel_services = nullptr;
    RecordServices* record = nullptr;
    StreamServices* stream = nullptr;
    detail::CallProtocolObserver* observer = nullptr;
    std::optional<detail::SteadyClock::time_point> call_deadline;
    std::chrono::nanoseconds epoch_tick{kDefaultTick};
    bool timed_out = false;
    bool stream_record_active = false;
    bool stream_eos = false;
    std::optional<Value> call_result;
    std::optional<WireError> result_decode_error;
    std::optional<std::string> call_error;
    std::optional<EncodedValueBuffer> pending_stream_value;
    std::size_t state_get_calls = 0U;
};

[[nodiscard]] auto CheckCallTimedOut(StoreState& state) noexcept -> bool {
    if (state.timed_out) {
        return true;
    }
    if (state.cancel_services != nullptr && state.cancel_services->DeadlineExpired()) {
        state.timed_out = true;
        return true;
    }
    if (state.call_deadline.has_value() && detail::SteadyClock::now() >= *state.call_deadline) {
        state.timed_out = true;
        return true;
    }
    return false;
}

class CancelBindGuard {
   public:
    CancelBindGuard(StoreState& store_state, const HostServices& services, detail::SteadyClock::time_point deadline) noexcept
        : store_state_(store_state) {
        store_state_.timed_out = false;
        store_state_.call_deadline = deadline;
        store_state_.cancel_services = &services;
    }

    ~CancelBindGuard() noexcept {
        store_state_.cancel_services = nullptr;
        store_state_.call_deadline.reset();
    }

    CancelBindGuard(const CancelBindGuard&) = delete;
    auto operator=(const CancelBindGuard&) -> CancelBindGuard& = delete;
    CancelBindGuard(CancelBindGuard&&) = delete;
    auto operator=(CancelBindGuard&&) -> CancelBindGuard& = delete;

   private:
    StoreState& store_state_;
};

class ServiceReentrancyGuard {
   public:
    explicit ServiceReentrancyGuard(HostServices& services) noexcept : flag_(detail::HostServicesAccess::InCall(services)) {
        flag_ = true;
    }

    ~ServiceReentrancyGuard() noexcept { flag_ = false; }

    ServiceReentrancyGuard(const ServiceReentrancyGuard&) = delete;
    auto operator=(const ServiceReentrancyGuard&) -> ServiceReentrancyGuard& = delete;
    ServiceReentrancyGuard(ServiceReentrancyGuard&&) = delete;
    auto operator=(ServiceReentrancyGuard&&) -> ServiceReentrancyGuard& = delete;

   private:
    bool& flag_;
};

class ServicesBindGuard {
   public:
    ServicesBindGuard(StoreState& store_state, HostServices& services, detail::SteadyClock::time_point deadline) noexcept
        : store_state_(store_state) {
        store_state_.call_result.reset();
        store_state_.result_decode_error.reset();
        store_state_.call_error.reset();
        store_state_.pending_stream_value.reset();
        store_state_.state_get_calls = 0U;
        store_state_.timed_out = false;
        store_state_.stream_record_active = false;
        store_state_.stream_eos = false;
        store_state_.call_deadline = deadline;
        store_state_.services = &services;
        store_state_.cancel_services = &services;
        store_state_.record = services.Record();
        store_state_.stream = services.Stream();
        store_state_.observer = detail::HostServicesAccess::ProtocolObserver(services);
    }

    ~ServicesBindGuard() noexcept {
        store_state_.services = nullptr;
        store_state_.cancel_services = nullptr;
        store_state_.record = nullptr;
        store_state_.stream = nullptr;
        store_state_.observer = nullptr;
        store_state_.stream_record_active = false;
        store_state_.stream_eos = false;
        store_state_.pending_stream_value.reset();
        store_state_.call_deadline.reset();
    }

    ServicesBindGuard(const ServicesBindGuard&) = delete;
    auto operator=(const ServicesBindGuard&) -> ServicesBindGuard& = delete;
    ServicesBindGuard(ServicesBindGuard&&) = delete;
    auto operator=(ServicesBindGuard&&) -> ServicesBindGuard& = delete;

   private:
    StoreState& store_state_;
};

[[nodiscard]] auto MakeReentrantError(std::string_view caller = "PluginHost") -> PluginCallError {
    return PluginCallError{
        .kind = PluginCallErrorKind::kReentrantCall,
        .status = std::nullopt,
        .init_error = std::nullopt,
        .message = std::format("reentrant call into {} during active guest execution", caller),
    };
}

[[nodiscard]] auto MakeEncodeArgsError(WireError error) -> PluginCallError {
    return PluginCallError{
        .kind = PluginCallErrorKind::kEncodeArgsError,
        .status = std::nullopt,
        .init_error = std::nullopt,
        .message = std::format("failed to encode arguments: {}", ToString(error)),
    };
}

enum class HostImportId : std::uint8_t {
    kLog,
    kNowMs,
    kRandomU64,
    kStateGet,
    kStateSet,
    kResultSet,
    kResultError,
    kRecGetBin,
    kRecSetBin,
    kRecRemoveBin,
    kRecNumBins,
    kRecBinNames,
    kRecKey,
    kRecDigest,
    kRecSetName,
    kRecGen,
    kRecTtl,
    kRecSetTtl,
    kRecDropKey,
    kRecLastUpdateTime,
    kRecSize,
    kAerospikeCreate,
    kAerospikeUpdate,
    kAerospikeExists,
    kAerospikeRemove,
    kStreamScope,
    kStreamRead,
    kStreamWrite,
};

[[nodiscard]] constexpr auto ImportName(HostImportId import_id) noexcept -> std::string_view {
    switch (import_id) {
        case HostImportId::kLog:
            return "log";
        case HostImportId::kNowMs:
            return "now_ms";
        case HostImportId::kRandomU64:
            return "random_u64";
        case HostImportId::kStateGet:
            return "state_get";
        case HostImportId::kStateSet:
            return "state_set";
        case HostImportId::kResultSet:
            return "result_set";
        case HostImportId::kResultError:
            return "result_error";
        case HostImportId::kRecGetBin:
            return "rec_get_bin";
        case HostImportId::kRecSetBin:
            return "rec_set_bin";
        case HostImportId::kRecRemoveBin:
            return "rec_remove_bin";
        case HostImportId::kRecNumBins:
            return "rec_num_bins";
        case HostImportId::kRecBinNames:
            return "rec_bin_names";
        case HostImportId::kRecKey:
            return "rec_key";
        case HostImportId::kRecDigest:
            return "rec_digest";
        case HostImportId::kRecSetName:
            return "rec_setname";
        case HostImportId::kRecGen:
            return "rec_gen";
        case HostImportId::kRecTtl:
            return "rec_ttl";
        case HostImportId::kRecSetTtl:
            return "rec_set_ttl";
        case HostImportId::kRecDropKey:
            return "rec_drop_key";
        case HostImportId::kRecLastUpdateTime:
            return "rec_last_update_time";
        case HostImportId::kRecSize:
            return "rec_size";
        case HostImportId::kAerospikeCreate:
            return "aerospike_create";
        case HostImportId::kAerospikeUpdate:
            return "aerospike_update";
        case HostImportId::kAerospikeExists:
            return "aerospike_exists";
        case HostImportId::kAerospikeRemove:
            return "aerospike_remove";
        case HostImportId::kStreamScope:
            return "stream_scope";
        case HostImportId::kStreamRead:
            return "stream_read";
        case HostImportId::kStreamWrite:
            return "stream_write";
    }
    return "unknown";
}

struct HostImportTrapFactory {
    [[nodiscard]] static auto PhaseTrap(std::string_view func_name) noexcept -> wasmtime::Trap {
        try {
            return wasmtime::Trap{std::format("host import '{}' called outside active entry execution", func_name)};
        } catch (...) {
            return wasmtime::Trap{"host import called outside active entry execution"};
        }
    }

    [[nodiscard]] static auto CallbackTrap(std::string_view func_name, const std::exception* ex) noexcept -> wasmtime::Trap {
        try {
            if (ex != nullptr) {
                return wasmtime::Trap{std::format("host import '{}' threw exception: {}", func_name, ex->what())};
            }
            return wasmtime::Trap{std::format("host import '{}' threw unknown exception", func_name)};
        } catch (...) {
            return wasmtime::Trap{"host import threw exception"};
        }
    }
};

auto HandleHostLog(StoreState& state, wasmtime::Caller& caller, std::tuple<std::int32_t, std::uint32_t, std::uint32_t> args)
    -> wasmtime::Result<std::monostate, wasmtime::Trap> {
    const auto [level_code, msg_ptr, msg_len] = args;
    const auto level = LogLevelFromWireCode(level_code);
    if (!level.has_value() || msg_len > kMaxWireBytes || !state.memory.has_value()) {
        return std::monostate{};
    }
    const auto bytes = SliceGuestMemory(state.memory->data(caller), GuestSlice{.ptr = msg_ptr, .len = msg_len});
    if (!bytes.has_value() || !IsValidUtf8(*bytes)) {
        return std::monostate{};
    }
    const std::span<const std::byte> truncated = TruncateValidUtf8(*bytes, kMaxGuestMessageBytes);
    std::array<char, kMaxGuestMessageBytes> msg_buf{};
    if (!truncated.empty()) {
        std::memcpy(msg_buf.data(), truncated.data(), truncated.size());
    }
    state.services->Log(*level, std::string_view{msg_buf.data(), truncated.size()});
    return std::monostate{};
}

auto HandleHostNowMs(StoreState& state, const wasmtime::Caller& caller, std::tuple<> args) -> wasmtime::Result<std::int64_t, wasmtime::Trap> {
    static_cast<void>(caller);
    static_cast<void>(args);
    if (CheckCallTimedOut(state)) {
        return static_cast<std::int64_t>(ToWireCode(HostError::kTimeout));
    }
    return state.services->NowMs();
}

auto HandleHostRandomU64(StoreState& state, wasmtime::Caller& caller, std::tuple<std::uint32_t> args)
    -> wasmtime::Result<std::int32_t, wasmtime::Trap> {
    if (!state.memory.has_value()) {
        return ToWireCode(HostError::kInternal);
    }
    if (CheckCallTimedOut(state)) {
        return ToWireCode(HostError::kTimeout);
    }
    const auto [out_ptr] = args;
    const auto dst_slice = SliceGuestMemory(state.memory->data(caller), GuestSlice{.ptr = out_ptr, .len = sizeof(std::uint64_t)});
    if (!dst_slice.has_value()) {
        return ToWireCode(HostError::kInvalidArgument);
    }
    const auto value = state.services->RandomU64();
    if (!value.has_value()) {
        if (value.error() == HostError::kTimeout) {
            state.timed_out = true;
        }
        return ToWireCode(SanitizeHostError(value.error()));
    }
    if (CheckCallTimedOut(state)) {
        return ToWireCode(HostError::kTimeout);
    }
    std::memcpy(dst_slice->data(), &(*value), sizeof(std::uint64_t));
    return std::int32_t{0};
}

auto HandleHostStateGet(StoreState& state, wasmtime::Caller& caller,
                        std::tuple<std::uint32_t, std::uint32_t, std::uint32_t, std::uint32_t> args)
    -> wasmtime::Result<std::int64_t, wasmtime::Trap> {
    if (!state.memory.has_value()) {
        return static_cast<std::int64_t>(ToWireCode(HostError::kInternal));
    }
    if (CheckCallTimedOut(state)) {
        return static_cast<std::int64_t>(ToWireCode(HostError::kTimeout));
    }

    const auto [key_ptr, key_len, dst_ptr, dst_len] = args;
    const auto mem_span = state.memory->data(caller);
    const auto key_slice = SliceGuestMemory(mem_span, GuestSlice{.ptr = key_ptr, .len = key_len});
    const auto dst_slice = SliceGuestMemory(mem_span, GuestSlice{.ptr = dst_ptr, .len = dst_len});
    if (!key_slice.has_value() || !dst_slice.has_value() || key_len == 0U) {
        return static_cast<std::int64_t>(ToWireCode(HostError::kInvalidArgument));
    }
    if (key_len > kMaxStateKeyBytes) {
        return static_cast<std::int64_t>(ToWireCode(HostError::kTooLarge));
    }
    const std::span<const std::byte> key_bytes{*key_slice};
    if (!IsValidUtf8(key_bytes)) {
        return static_cast<std::int64_t>(ToWireCode(HostError::kInvalidArgument));
    }

    ++state.state_get_calls;
    const std::size_t call_index = state.state_get_calls;
    const std::span<std::byte> dst = *dst_slice;
    return WithStackKey(key_bytes, [&](std::string_view stable_key) -> std::int64_t {
        if (state.observer != nullptr) {
            if (const auto overridden = state.observer->OnStateGetRaw(stable_key, dst, call_index); overridden.has_value()) {
                return *overridden;
            }
        }
        const auto result = state.services->StateGet(stable_key, dst);
        if (!result.has_value()) {
            if (result.error() == HostError::kTimeout) {
                state.timed_out = true;
            }
            return static_cast<std::int64_t>(ToWireCode(SanitizeHostError(result.error())));
        }
        if (*result > kMaxWireBytes) {
            return static_cast<std::int64_t>(ToWireCode(HostError::kTooLarge));
        }
        return static_cast<std::int64_t>(*result);
    });
}

auto HandleHostStateSet(StoreState& state, wasmtime::Caller& caller,
                        std::tuple<std::uint32_t, std::uint32_t, std::uint32_t, std::uint32_t> args)
    -> wasmtime::Result<std::int32_t, wasmtime::Trap> {
    if (!state.memory.has_value()) {
        return ToWireCode(HostError::kInternal);
    }
    if (CheckCallTimedOut(state)) {
        return ToWireCode(HostError::kTimeout);
    }

    const auto [key_ptr, key_len, val_ptr, val_len] = args;
    const auto mem_span = state.memory->data(caller);
    const auto key_slice = SliceGuestMemory(mem_span, GuestSlice{.ptr = key_ptr, .len = key_len});
    const auto val_slice = SliceGuestMemory(mem_span, GuestSlice{.ptr = val_ptr, .len = val_len});
    if (!key_slice.has_value() || !val_slice.has_value() || key_len == 0U) {
        return ToWireCode(HostError::kInvalidArgument);
    }
    if (key_len > kMaxStateKeyBytes || val_len > kMaxWireBytes) {
        return ToWireCode(HostError::kTooLarge);
    }
    const std::span<const std::byte> key_bytes{*key_slice};
    if (!IsValidUtf8(key_bytes)) {
        return ToWireCode(HostError::kInvalidArgument);
    }

    const std::span<const std::byte> val_view{*val_slice};
    if (const auto valid = ValidateWireFrame(val_view); !valid.has_value()) {
        return ToWireCode(HostError::kInvalidArgument);
    }

    return WithStackKey(key_bytes, [&](std::string_view stable_key) -> std::int32_t {
        const auto result = state.services->StateSet(stable_key, val_view);
        if (!result.has_value() && result.error() == HostError::kTimeout) {
            state.timed_out = true;
        }
        return result.has_value() ? std::int32_t{0} : ToWireCode(SanitizeHostError(result.error()));
    });
}

auto HandleHostResultSet(StoreState& state, wasmtime::Caller& caller, std::tuple<std::uint32_t, std::uint32_t> args)
    -> wasmtime::Result<std::int32_t, wasmtime::Trap> {
    state.call_result.reset();
    state.result_decode_error.reset();

    if (!state.memory.has_value()) {
        return ToWireCode(HostError::kInternal);
    }
    if (CheckCallTimedOut(state)) {
        return ToWireCode(HostError::kTimeout);
    }

    const auto [val_ptr, val_len] = args;
    const auto val_slice = SliceGuestMemory(state.memory->data(caller), GuestSlice{.ptr = val_ptr, .len = val_len});
    if (!val_slice.has_value()) {
        return ToWireCode(HostError::kInvalidArgument);
    }
    if (val_len > kMaxWireBytes) {
        return ToWireCode(HostError::kTooLarge);
    }

    const std::span<const std::byte> val_view{*val_slice};
    auto decoded = Decode(val_view);
    if (!decoded.has_value()) {
        state.result_decode_error = decoded.error();
        return ToWireCode(HostError::kInvalidArgument);
    }

    if (state.observer != nullptr) {
        if (const auto err = state.observer->OnResultSet(val_view); err.has_value()) {
            return ToWireCode(SanitizeHostError(*err));
        }
    }

    state.call_result = std::move(*decoded);
    return std::int32_t{0};
}

auto HandleHostResultError(StoreState& state, wasmtime::Caller& caller, std::tuple<std::uint32_t, std::uint32_t> args)
    -> wasmtime::Result<std::int32_t, wasmtime::Trap> {
    if (!state.memory.has_value()) {
        return ToWireCode(HostError::kInternal);
    }

    const auto [msg_ptr, msg_len] = args;
    const auto msg_slice = SliceGuestMemory(state.memory->data(caller), GuestSlice{.ptr = msg_ptr, .len = msg_len});
    if (!msg_slice.has_value()) {
        return ToWireCode(HostError::kInvalidArgument);
    }
    if (msg_len > kMaxWireBytes) {
        return ToWireCode(HostError::kTooLarge);
    }
    const std::span<const std::byte> msg_bytes{*msg_slice};
    if (!IsValidUtf8(msg_bytes)) {
        return ToWireCode(HostError::kInvalidArgument);
    }
    const std::span<const std::byte> truncated = TruncateValidUtf8(msg_bytes, kMaxGuestMessageBytes);
    std::array<char, kMaxGuestMessageBytes> msg_buf{};
    if (!truncated.empty()) {
        std::memcpy(msg_buf.data(), truncated.data(), truncated.size());
    }
    const std::string_view msg_view{msg_buf.data(), truncated.size()};

    if (state.observer != nullptr) {
        if (const auto err = state.observer->OnResultError(msg_view); err.has_value()) {
            return ToWireCode(SanitizeHostError(*err));
        }
    }

    state.call_error = std::string{msg_view};
    return std::int32_t{0};
}

[[nodiscard]] auto MapRecordHostError(StoreState& state, HostError err) noexcept -> std::int32_t {
    if (err == HostError::kTimeout) {
        state.timed_out = true;
    }
    return ToWireCode(SanitizeHostError(err));
}

[[nodiscard]] auto CheckRecordReadOpReady(StoreState& state) noexcept -> std::optional<HostError> {
    if (CheckCallTimedOut(state)) {
        return HostError::kTimeout;
    }
    if (state.record == nullptr) {
        return HostError::kUnsupported;
    }
    if (state.stream != nullptr && !state.stream_record_active) {
        return HostError::kNotFound;
    }
    return std::nullopt;
}

[[nodiscard]] auto CheckRecordMutationOpReady(StoreState& state) noexcept -> std::optional<HostError> {
    if (CheckCallTimedOut(state)) {
        return HostError::kTimeout;
    }
    if (state.stream != nullptr || state.record == nullptr) {
        return HostError::kUnsupported;
    }
    return std::nullopt;
}

[[nodiscard]] auto PrepareRecordReadMemoryOp(StoreState& state) noexcept -> std::expected<wasmtime::Memory, HostError> {
    if (!state.memory.has_value()) {
        return std::unexpected(HostError::kInternal);
    }
    if (const auto err = CheckRecordReadOpReady(state); err.has_value()) {
        return std::unexpected(*err);
    }
    return *state.memory;
}

[[nodiscard]] auto PrepareRecordMutationMemoryOp(StoreState& state) noexcept -> std::expected<wasmtime::Memory, HostError> {
    if (!state.memory.has_value()) {
        return std::unexpected(HostError::kInternal);
    }
    if (const auto err = CheckRecordMutationOpReady(state); err.has_value()) {
        return std::unexpected(*err);
    }
    return *state.memory;
}

auto HandleRecGetBin(StoreState& state, wasmtime::Caller& caller,
                     std::tuple<std::uint32_t, std::uint32_t, std::uint32_t, std::uint32_t> args)
    -> wasmtime::Result<std::int64_t, wasmtime::Trap> {
    const auto mem = PrepareRecordReadMemoryOp(state);
    if (!mem.has_value()) {
        return static_cast<std::int64_t>(ToWireCode(mem.error()));
    }
    const auto [name_ptr, name_len, dst_ptr, dst_len] = args;
    const auto mem_span = mem->data(caller);
    const auto name_slice = SliceGuestMemory(mem_span, GuestSlice{.ptr = name_ptr, .len = name_len});
    const auto dst_slice = SliceGuestMemory(mem_span, GuestSlice{.ptr = dst_ptr, .len = dst_len});
    if (!name_slice.has_value() || !dst_slice.has_value()) {
        return static_cast<std::int64_t>(ToWireCode(HostError::kInvalidArgument));
    }
    std::array<char, kMaxBinNameBytes> name_buf{};
    const auto bin_name = CopyValidatedBinName(*name_slice, name_buf);
    if (!bin_name.has_value()) {
        return static_cast<std::int64_t>(ToWireCode(HostError::kInvalidArgument));
    }
    const auto val = state.record->GetBin(*bin_name);
    if (!val.has_value()) {
        return static_cast<std::int64_t>(MapRecordHostError(state, val.error()));
    }
    if (CheckCallTimedOut(state)) {
        return static_cast<std::int64_t>(ToWireCode(HostError::kTimeout));
    }
    return WriteProbedValue(*val, *dst_slice);
}

auto HandleRecSetBin(StoreState& state, wasmtime::Caller& caller,
                     std::tuple<std::uint32_t, std::uint32_t, std::uint32_t, std::uint32_t> args)
    -> wasmtime::Result<std::int32_t, wasmtime::Trap> {
    const auto mem = PrepareRecordMutationMemoryOp(state);
    if (!mem.has_value()) {
        return ToWireCode(mem.error());
    }
    const auto [name_ptr, name_len, val_ptr, val_len] = args;
    const auto mem_span = mem->data(caller);
    const auto name_slice = SliceGuestMemory(mem_span, GuestSlice{.ptr = name_ptr, .len = name_len});
    const auto val_slice = SliceGuestMemory(mem_span, GuestSlice{.ptr = val_ptr, .len = val_len});
    if (!name_slice.has_value() || !val_slice.has_value()) {
        return ToWireCode(HostError::kInvalidArgument);
    }
    if (val_len > kMaxWireBytes) {
        return ToWireCode(HostError::kTooLarge);
    }
    std::array<char, kMaxBinNameBytes> name_buf{};
    const auto bin_name = CopyValidatedBinName(*name_slice, name_buf);
    if (!bin_name.has_value()) {
        return ToWireCode(HostError::kInvalidArgument);
    }
    const auto decoded = Decode(*val_slice);
    if (!decoded.has_value()) {
        return ToWireCode(HostError::kInvalidArgument);
    }
    if (const auto valid = ValidateForAerospike(*decoded); !valid.has_value()) {
        return ToWireCode(HostError::kInvalidArgument);
    }
    if (CheckCallTimedOut(state)) {
        return ToWireCode(HostError::kTimeout);
    }
    const auto res = state.record->SetBin(*bin_name, *decoded);
    if (!res.has_value()) {
        return MapRecordHostError(state, res.error());
    }
    return CheckCallTimedOut(state) ? ToWireCode(HostError::kTimeout) : std::int32_t{0};
}

auto HandleRecRemoveBin(StoreState& state, wasmtime::Caller& caller, std::tuple<std::uint32_t, std::uint32_t> args)
    -> wasmtime::Result<std::int32_t, wasmtime::Trap> {
    const auto mem = PrepareRecordMutationMemoryOp(state);
    if (!mem.has_value()) {
        return ToWireCode(mem.error());
    }
    const auto [name_ptr, name_len] = args;
    const auto name_slice = SliceGuestMemory(mem->data(caller), GuestSlice{.ptr = name_ptr, .len = name_len});
    if (!name_slice.has_value()) {
        return ToWireCode(HostError::kInvalidArgument);
    }
    std::array<char, kMaxBinNameBytes> name_buf{};
    const auto bin_name = CopyValidatedBinName(*name_slice, name_buf);
    if (!bin_name.has_value()) {
        return ToWireCode(HostError::kInvalidArgument);
    }
    const auto res = state.record->RemoveBin(*bin_name);
    if (!res.has_value()) {
        return MapRecordHostError(state, res.error());
    }
    return CheckCallTimedOut(state) ? ToWireCode(HostError::kTimeout) : std::int32_t{0};
}

auto HandleRecNumBins(StoreState& state, const wasmtime::Caller& /*caller*/, std::tuple<> /*args*/)
    -> wasmtime::Result<std::int32_t, wasmtime::Trap> {
    if (const auto err = CheckRecordReadOpReady(state); err.has_value()) {
        return ToWireCode(*err);
    }
    const auto res = state.record->NumBins();
    if (!res.has_value()) {
        return MapRecordHostError(state, res.error());
    }
    return CheckCallTimedOut(state) ? ToWireCode(HostError::kTimeout) : static_cast<std::int32_t>(*res);
}

auto HandleRecBinNames(StoreState& state, wasmtime::Caller& caller, std::tuple<std::uint32_t, std::uint32_t> args)
    -> wasmtime::Result<std::int64_t, wasmtime::Trap> {
    const auto mem = PrepareRecordReadMemoryOp(state);
    if (!mem.has_value()) {
        return static_cast<std::int64_t>(ToWireCode(mem.error()));
    }
    const auto [dst_ptr, dst_len] = args;
    const auto dst_slice = SliceGuestMemory(mem->data(caller), GuestSlice{.ptr = dst_ptr, .len = dst_len});
    if (!dst_slice.has_value()) {
        return static_cast<std::int64_t>(ToWireCode(HostError::kInvalidArgument));
    }
    auto names = state.record->BinNames();
    if (!names.has_value()) {
        return static_cast<std::int64_t>(MapRecordHostError(state, names.error()));
    }
    if (CheckCallTimedOut(state)) {
        return static_cast<std::int64_t>(ToWireCode(HostError::kTimeout));
    }
    ValueList list;
    for (std::string& name : *names) {
        list.PushBack(Value::String(std::move(name)));
    }
    return WriteProbedValue(Value::List(std::move(list)), *dst_slice);
}

auto HandleRecKey(StoreState& state, wasmtime::Caller& caller, std::tuple<std::uint32_t, std::uint32_t> args)
    -> wasmtime::Result<std::int64_t, wasmtime::Trap> {
    const auto mem = PrepareRecordReadMemoryOp(state);
    if (!mem.has_value()) {
        return static_cast<std::int64_t>(ToWireCode(mem.error()));
    }
    const auto [dst_ptr, dst_len] = args;
    const auto dst_slice = SliceGuestMemory(mem->data(caller), GuestSlice{.ptr = dst_ptr, .len = dst_len});
    if (!dst_slice.has_value()) {
        return static_cast<std::int64_t>(ToWireCode(HostError::kInvalidArgument));
    }
    const auto key = state.record->Key();
    if (!key.has_value()) {
        return static_cast<std::int64_t>(MapRecordHostError(state, key.error()));
    }
    if (CheckCallTimedOut(state)) {
        return static_cast<std::int64_t>(ToWireCode(HostError::kTimeout));
    }
    return WriteProbedValue(*key, *dst_slice);
}

auto HandleRecDigest(StoreState& state, wasmtime::Caller& caller, std::tuple<std::uint32_t, std::uint32_t> args)
    -> wasmtime::Result<std::int64_t, wasmtime::Trap> {
    const auto mem = PrepareRecordReadMemoryOp(state);
    if (!mem.has_value()) {
        return static_cast<std::int64_t>(ToWireCode(mem.error()));
    }
    const auto [dst_ptr, dst_len] = args;
    const auto dst_slice = SliceGuestMemory(mem->data(caller), GuestSlice{.ptr = dst_ptr, .len = dst_len});
    if (!dst_slice.has_value()) {
        return static_cast<std::int64_t>(ToWireCode(HostError::kInvalidArgument));
    }
    const auto digest = state.record->Digest();
    if (!digest.has_value()) {
        return static_cast<std::int64_t>(MapRecordHostError(state, digest.error()));
    }
    if (CheckCallTimedOut(state)) {
        return static_cast<std::int64_t>(ToWireCode(HostError::kTimeout));
    }
    return WriteProbedBytes(std::span<const std::byte>{*digest}, *dst_slice);
}

auto HandleRecSetName(StoreState& state, wasmtime::Caller& caller, std::tuple<std::uint32_t, std::uint32_t> args)
    -> wasmtime::Result<std::int64_t, wasmtime::Trap> {
    const auto mem = PrepareRecordReadMemoryOp(state);
    if (!mem.has_value()) {
        return static_cast<std::int64_t>(ToWireCode(mem.error()));
    }
    const auto [dst_ptr, dst_len] = args;
    const auto dst_slice = SliceGuestMemory(mem->data(caller), GuestSlice{.ptr = dst_ptr, .len = dst_len});
    if (!dst_slice.has_value()) {
        return static_cast<std::int64_t>(ToWireCode(HostError::kInvalidArgument));
    }
    const auto set_name = state.record->SetName();
    if (!set_name.has_value()) {
        return static_cast<std::int64_t>(MapRecordHostError(state, set_name.error()));
    }
    if (CheckCallTimedOut(state)) {
        return static_cast<std::int64_t>(ToWireCode(HostError::kTimeout));
    }
    return WriteProbedBytes(std::as_bytes(std::span<const char>{set_name->data(), set_name->size()}), *dst_slice);
}

auto HandleRecGen(StoreState& state, const wasmtime::Caller& /*caller*/, std::tuple<> /*args*/)
    -> wasmtime::Result<std::int32_t, wasmtime::Trap> {
    if (const auto err = CheckRecordReadOpReady(state); err.has_value()) {
        return ToWireCode(*err);
    }
    const auto res = state.record->Gen();
    if (!res.has_value()) {
        return MapRecordHostError(state, res.error());
    }
    return CheckCallTimedOut(state) ? ToWireCode(HostError::kTimeout) : static_cast<std::int32_t>(*res);
}

auto HandleRecTtl(StoreState& state, const wasmtime::Caller& /*caller*/, std::tuple<> /*args*/)
    -> wasmtime::Result<std::int64_t, wasmtime::Trap> {
    if (const auto err = CheckRecordReadOpReady(state); err.has_value()) {
        return static_cast<std::int64_t>(ToWireCode(*err));
    }
    const auto res = state.record->Ttl();
    if (!res.has_value()) {
        return static_cast<std::int64_t>(MapRecordHostError(state, res.error()));
    }
    return CheckCallTimedOut(state) ? static_cast<std::int64_t>(ToWireCode(HostError::kTimeout)) : static_cast<std::int64_t>(*res);
}

auto HandleRecSetTtl(StoreState& state, const wasmtime::Caller& /*caller*/, std::tuple<std::uint32_t> args)
    -> wasmtime::Result<std::int32_t, wasmtime::Trap> {
    if (const auto err = CheckRecordMutationOpReady(state); err.has_value()) {
        return ToWireCode(*err);
    }
    const auto [ttl] = args;
    const auto res = state.record->SetTtl(ttl);
    if (!res.has_value()) {
        return MapRecordHostError(state, res.error());
    }
    return CheckCallTimedOut(state) ? ToWireCode(HostError::kTimeout) : std::int32_t{0};
}

auto HandleRecDropKey(StoreState& state, const wasmtime::Caller& /*caller*/, std::tuple<> /*args*/)
    -> wasmtime::Result<std::int32_t, wasmtime::Trap> {
    if (const auto err = CheckRecordMutationOpReady(state); err.has_value()) {
        return ToWireCode(*err);
    }
    const auto res = state.record->DropKey();
    if (!res.has_value()) {
        return MapRecordHostError(state, res.error());
    }
    return CheckCallTimedOut(state) ? ToWireCode(HostError::kTimeout) : std::int32_t{0};
}

auto HandleRecLastUpdateTime(StoreState& state, const wasmtime::Caller& /*caller*/, std::tuple<> /*args*/)
    -> wasmtime::Result<std::int64_t, wasmtime::Trap> {
    if (const auto err = CheckRecordReadOpReady(state); err.has_value()) {
        return static_cast<std::int64_t>(ToWireCode(*err));
    }
    const auto res = state.record->LastUpdateTimeMs();
    if (!res.has_value()) {
        return static_cast<std::int64_t>(MapRecordHostError(state, res.error()));
    }
    if (CheckCallTimedOut(state)) {
        return static_cast<std::int64_t>(ToWireCode(HostError::kTimeout));
    }
    if (std::cmp_greater(*res, std::numeric_limits<std::int64_t>::max())) {
        return static_cast<std::int64_t>(ToWireCode(HostError::kInternal));
    }
    return static_cast<std::int64_t>(*res);
}

auto HandleRecSize(StoreState& state, const wasmtime::Caller& /*caller*/, std::tuple<> /*args*/)
    -> wasmtime::Result<std::int64_t, wasmtime::Trap> {
    if (const auto err = CheckRecordReadOpReady(state); err.has_value()) {
        return static_cast<std::int64_t>(ToWireCode(*err));
    }
    const auto res = state.record->Size();
    if (!res.has_value()) {
        return static_cast<std::int64_t>(MapRecordHostError(state, res.error()));
    }
    return CheckCallTimedOut(state) ? static_cast<std::int64_t>(ToWireCode(HostError::kTimeout)) : static_cast<std::int64_t>(*res);
}

auto HandleAerospikeCreate(StoreState& state, const wasmtime::Caller& /*caller*/, std::tuple<> /*args*/)
    -> wasmtime::Result<std::int32_t, wasmtime::Trap> {
    if (const auto err = CheckRecordMutationOpReady(state); err.has_value()) {
        return ToWireCode(*err);
    }
    const auto res = state.record->Create();
    if (!res.has_value()) {
        return MapRecordHostError(state, res.error());
    }
    return CheckCallTimedOut(state) ? ToWireCode(HostError::kTimeout) : std::int32_t{0};
}

auto HandleAerospikeUpdate(StoreState& state, const wasmtime::Caller& /*caller*/, std::tuple<> /*args*/)
    -> wasmtime::Result<std::int32_t, wasmtime::Trap> {
    if (const auto err = CheckRecordMutationOpReady(state); err.has_value()) {
        return ToWireCode(*err);
    }
    const auto res = state.record->Update();
    if (!res.has_value()) {
        return MapRecordHostError(state, res.error());
    }
    return CheckCallTimedOut(state) ? ToWireCode(HostError::kTimeout) : std::int32_t{0};
}

auto HandleAerospikeExists(StoreState& state, const wasmtime::Caller& /*caller*/, std::tuple<> /*args*/)
    -> wasmtime::Result<std::int32_t, wasmtime::Trap> {
    if (const auto err = CheckRecordMutationOpReady(state); err.has_value()) {
        return ToWireCode(*err);
    }
    const auto res = state.record->Exists();
    if (!res.has_value()) {
        return MapRecordHostError(state, res.error());
    }
    if (CheckCallTimedOut(state)) {
        return ToWireCode(HostError::kTimeout);
    }
    return *res ? std::int32_t{1} : std::int32_t{0};
}

auto HandleAerospikeRemove(StoreState& state, const wasmtime::Caller& /*caller*/, std::tuple<> /*args*/)
    -> wasmtime::Result<std::int32_t, wasmtime::Trap> {
    if (const auto err = CheckRecordMutationOpReady(state); err.has_value()) {
        return ToWireCode(*err);
    }
    const auto res = state.record->Remove();
    if (!res.has_value()) {
        return MapRecordHostError(state, res.error());
    }
    return CheckCallTimedOut(state) ? ToWireCode(HostError::kTimeout) : std::int32_t{0};
}

[[nodiscard]] auto PrepareStreamMemoryOp(StoreState& state) noexcept -> std::expected<wasmtime::Memory, HostError> {
    if (!state.memory.has_value()) {
        return std::unexpected(HostError::kInternal);
    }
    if (CheckCallTimedOut(state)) {
        return std::unexpected(HostError::kTimeout);
    }
    if (state.stream == nullptr) {
        return std::unexpected(HostError::kUnsupported);
    }
    return *state.memory;
}

[[nodiscard]] auto MapStreamEncodeError(WireError err) noexcept -> HostError {
    if (err == WireError::kSizeLimitExceeded || err == WireError::kElementLimitExceeded || err == WireError::kDepthExceeded) {
        return HostError::kTooLarge;
    }
    return HostError::kInternal;
}

auto HandleStreamScope(StoreState& state, const wasmtime::Caller& /*caller*/, std::tuple<> /*args*/)
    -> wasmtime::Result<std::int32_t, wasmtime::Trap> {
    if (CheckCallTimedOut(state)) {
        return ToWireCode(HostError::kTimeout);
    }
    if (state.stream == nullptr) {
        return ToWireCode(HostError::kUnsupported);
    }
    return ToWireCode(state.stream->Scope());
}

[[nodiscard]] auto DeliverPendingStreamValue(StoreState& state, std::byte& kind_out, std::span<std::byte> dst) noexcept -> std::int64_t {
    if (!state.pending_stream_value.has_value()) {
        return static_cast<std::int64_t>(ToWireCode(HostError::kInternal));
    }
    const std::span<const std::byte> bytes = state.pending_stream_value->Bytes();
    kind_out = std::byte{ToWireCode(StreamItemKind::kValue)};
    const std::size_t size = bytes.size();
    if (size <= dst.size()) {
        if (!bytes.empty()) {
            std::memcpy(dst.data(), bytes.data(), size);
        }
        state.pending_stream_value.reset();
    }
    return static_cast<std::int64_t>(size);
}

[[nodiscard]] auto DeliverStreamValueItem(StoreState& state, const StreamItem& item, std::byte& kind_out, std::span<std::byte> dst)
    -> std::int64_t {
    if (!item.value.has_value()) {
        return static_cast<std::int64_t>(ToWireCode(HostError::kInternal));
    }
    EncodedValueBuffer encoded;
    if (const auto enc = Encode(*item.value, encoded); !enc.has_value()) {
        return static_cast<std::int64_t>(ToWireCode(MapStreamEncodeError(enc.error())));
    }
    const std::span<const std::byte> bytes = encoded.Bytes();
    if (bytes.empty() || bytes.size() > kMaxWireBytes) {
        return static_cast<std::int64_t>(ToWireCode(HostError::kTooLarge));
    }
    kind_out = std::byte{ToWireCode(StreamItemKind::kValue)};
    const std::size_t size = bytes.size();
    if (size <= dst.size()) {
        std::memcpy(dst.data(), bytes.data(), size);
    } else {
        state.pending_stream_value = std::move(encoded);
    }
    return static_cast<std::int64_t>(size);
}

auto HandleStreamRead(StoreState& state, wasmtime::Caller& caller, std::tuple<std::uint32_t, std::uint32_t, std::uint32_t> args)
    -> wasmtime::Result<std::int64_t, wasmtime::Trap> {
    const auto mem = PrepareStreamMemoryOp(state);
    if (!mem.has_value()) {
        return static_cast<std::int64_t>(ToWireCode(mem.error()));
    }
    const auto [kind_ptr, dst_ptr, dst_len] = args;
    const auto mem_span = mem->data(caller);
    const auto kind_slice = SliceGuestMemory(mem_span, GuestSlice{.ptr = kind_ptr, .len = 1U});
    const auto dst_slice = SliceGuestMemory(mem_span, GuestSlice{.ptr = dst_ptr, .len = dst_len});
    if (!kind_slice.has_value() || !dst_slice.has_value()) {
        return static_cast<std::int64_t>(ToWireCode(HostError::kInvalidArgument));
    }
    if (dst_len > 0U && dst_ptr <= kind_ptr &&
        static_cast<std::uint64_t>(kind_ptr) < static_cast<std::uint64_t>(dst_ptr) + static_cast<std::uint64_t>(dst_len)) {
        return static_cast<std::int64_t>(ToWireCode(HostError::kInvalidArgument));
    }

    if (state.pending_stream_value.has_value()) {
        return DeliverPendingStreamValue(state, kind_slice->front(), *dst_slice);
    }
    if (state.stream_eos) {
        state.stream_record_active = false;
        kind_slice->front() = std::byte{ToWireCode(StreamItemKind::kEnd)};
        return std::int64_t{0};
    }

    state.stream_record_active = false;
    auto item = state.stream->Read();
    if (!item.has_value()) {
        return static_cast<std::int64_t>(MapRecordHostError(state, item.error()));
    }
    if (CheckCallTimedOut(state)) {
        return static_cast<std::int64_t>(ToWireCode(HostError::kTimeout));
    }

    switch (item->kind) {
        case StreamItemKind::kEnd:
            state.stream_eos = true;
            kind_slice->front() = std::byte{ToWireCode(StreamItemKind::kEnd)};
            return std::int64_t{0};
        case StreamItemKind::kRecord:
            if (state.record == nullptr) {
                return static_cast<std::int64_t>(ToWireCode(HostError::kInternal));
            }
            state.stream_record_active = true;
            kind_slice->front() = std::byte{ToWireCode(StreamItemKind::kRecord)};
            return std::int64_t{0};
        case StreamItemKind::kValue:
            return DeliverStreamValueItem(state, *item, kind_slice->front(), *dst_slice);
    }
    return static_cast<std::int64_t>(ToWireCode(HostError::kInternal));
}

auto HandleStreamWrite(StoreState& state, wasmtime::Caller& caller, std::tuple<std::uint32_t, std::uint32_t> args)
    -> wasmtime::Result<std::int32_t, wasmtime::Trap> {
    const auto mem = PrepareStreamMemoryOp(state);
    if (!mem.has_value()) {
        return ToWireCode(mem.error());
    }
    const auto [val_ptr, val_len] = args;
    const auto val_slice = SliceGuestMemory(mem->data(caller), GuestSlice{.ptr = val_ptr, .len = val_len});
    if (!val_slice.has_value()) {
        return ToWireCode(HostError::kInvalidArgument);
    }
    if (val_len > kMaxWireBytes) {
        return ToWireCode(HostError::kTooLarge);
    }
    const auto decoded = Decode(*val_slice);
    if (!decoded.has_value()) {
        return ToWireCode(HostError::kInvalidArgument);
    }
    if (const auto valid = ValidateForAerospike(*decoded); !valid.has_value()) {
        return ToWireCode(HostError::kInvalidArgument);
    }
    if (CheckCallTimedOut(state)) {
        return ToWireCode(HostError::kTimeout);
    }
    const auto res = state.stream->Write(*decoded);
    if (!res.has_value()) {
        return MapRecordHostError(state, res.error());
    }
    return CheckCallTimedOut(state) ? ToWireCode(HostError::kTimeout) : std::int32_t{0};
}

template <auto handler, HostImportId import_id, typename Signature = decltype(handler)>
struct HostImportThunk;

template <auto handler, HostImportId import_id, typename R, typename StateRef, typename CallerRef, typename... WasmArgs>
struct HostImportThunk<handler, import_id, wasmtime::Result<R, wasmtime::Trap> (*)(StateRef, CallerRef, std::tuple<WasmArgs...>)> {
    auto operator()(wasmtime::Caller caller, WasmArgs... args) const -> wasmtime::Result<R, wasmtime::Trap> {
        using StatePtr = std::conditional_t<std::is_const_v<std::remove_reference_t<StateRef>>, const StoreState*, StoreState*>;
        try {
            const auto state = static_cast<StatePtr>(wasmtime_context_get_data(caller.context().capi()));
            if (state == nullptr || state->services == nullptr) {
                return HostImportTrapFactory::PhaseTrap(ImportName(import_id));
            }
            return handler(*state, caller, std::tuple<WasmArgs...>{args...});
        } catch (const std::exception& ex) {
            return HostImportTrapFactory::CallbackTrap(ImportName(import_id), &ex);
        } catch (...) {
            return HostImportTrapFactory::CallbackTrap(ImportName(import_id), nullptr);
        }
    }
};

template <auto handler, HostImportId import_id>
[[nodiscard]] auto RegisterHostImport(wasmtime::Linker& linker) -> std::expected<void, HostInitError> {
    using Thunk = HostImportThunk<handler, import_id>;
    static_assert(std::is_empty_v<Thunk>);
    static_assert(std::is_nothrow_copy_constructible_v<Thunk>);
    if (auto res = linker.func_wrap("host", ImportName(import_id), Thunk{}); !res) {
        return std::unexpected(HostInitError{.kind = HostInitErrorKind::kLinkError, .message = res.err().message()});
    }
    return {};
}

[[nodiscard]] auto RegisterRecordImports(wasmtime::Linker& linker) -> std::expected<void, HostInitError> {
    using RegFn = auto (*)(wasmtime::Linker&) -> std::expected<void, HostInitError>;
    constexpr std::array<RegFn, 18U> registrations{
        &RegisterHostImport<&HandleRecGetBin, HostImportId::kRecGetBin>,
        &RegisterHostImport<&HandleRecSetBin, HostImportId::kRecSetBin>,
        &RegisterHostImport<&HandleRecRemoveBin, HostImportId::kRecRemoveBin>,
        &RegisterHostImport<&HandleRecNumBins, HostImportId::kRecNumBins>,
        &RegisterHostImport<&HandleRecBinNames, HostImportId::kRecBinNames>,
        &RegisterHostImport<&HandleRecKey, HostImportId::kRecKey>,
        &RegisterHostImport<&HandleRecDigest, HostImportId::kRecDigest>,
        &RegisterHostImport<&HandleRecSetName, HostImportId::kRecSetName>,
        &RegisterHostImport<&HandleRecGen, HostImportId::kRecGen>,
        &RegisterHostImport<&HandleRecTtl, HostImportId::kRecTtl>,
        &RegisterHostImport<&HandleRecSetTtl, HostImportId::kRecSetTtl>,
        &RegisterHostImport<&HandleRecDropKey, HostImportId::kRecDropKey>,
        &RegisterHostImport<&HandleRecLastUpdateTime, HostImportId::kRecLastUpdateTime>,
        &RegisterHostImport<&HandleRecSize, HostImportId::kRecSize>,
        &RegisterHostImport<&HandleAerospikeCreate, HostImportId::kAerospikeCreate>,
        &RegisterHostImport<&HandleAerospikeUpdate, HostImportId::kAerospikeUpdate>,
        &RegisterHostImport<&HandleAerospikeExists, HostImportId::kAerospikeExists>,
        &RegisterHostImport<&HandleAerospikeRemove, HostImportId::kAerospikeRemove>,
    };
    for (const RegFn reg : registrations) {
        if (const auto res = reg(linker); !res.has_value()) {
            return res;
        }
    }
    return {};
}

[[nodiscard]] auto RegisterStreamImports(wasmtime::Linker& linker) -> std::expected<void, HostInitError> {
    using RegFn = auto (*)(wasmtime::Linker&) -> std::expected<void, HostInitError>;
    constexpr std::array<RegFn, 3U> registrations{
        &RegisterHostImport<&HandleStreamScope, HostImportId::kStreamScope>,
        &RegisterHostImport<&HandleStreamRead, HostImportId::kStreamRead>,
        &RegisterHostImport<&HandleStreamWrite, HostImportId::kStreamWrite>,
    };
    for (const RegFn reg : registrations) {
        if (const auto res = reg(linker); !res.has_value()) {
            return res;
        }
    }
    return {};
}

template <typename Params, typename Results>
[[nodiscard]] auto GetTypedExport(wasmtime::Store& store, wasmtime::Instance& instance, std::string_view name)
    -> std::expected<wasmtime::TypedFunc<Params, Results>, HostInitError> {
    const auto exported = instance.get(store, name);
    if (!exported.has_value()) {
        return std::unexpected(HostInitError{
            .kind = HostInitErrorKind::kMissingExport,
            .message = std::format("missing required export '{}'", name),
        });
    }
    const auto* func = std::get_if<wasmtime::Func>(&*exported);
    if (func == nullptr) {
        return std::unexpected(HostInitError{
            .kind = HostInitErrorKind::kInvalidExportSignature,
            .message = std::format("export '{}' is not a function", name),
        });
    }
    auto typed = func->typed<Params, Results>(store);
    if (!typed) {
        return std::unexpected(HostInitError{
            .kind = HostInitErrorKind::kInvalidExportSignature,
            .message = std::format("export '{}' signature mismatch: {}", name, typed.err().message()),
        });
    }
    return typed.ok();
}

[[nodiscard]] auto ComputeCancelPollTicks(std::chrono::nanoseconds tick) noexcept -> std::uint64_t {
    const std::int64_t tick_ns = tick.count();
    if (tick_ns <= 0) {
        return 1ULL;
    }
    const std::int64_t poll_ns = std::chrono::duration_cast<std::chrono::nanoseconds>(kCancelPollInterval).count();
    const std::uint64_t ticks = (static_cast<std::uint64_t>(poll_ns) + static_cast<std::uint64_t>(tick_ns) - 1ULL) /
                                static_cast<std::uint64_t>(tick_ns);
    return std::max<std::uint64_t>(1ULL, ticks);
}

[[nodiscard]] auto ArmStoreDeadline(wasmtime::Store& store, detail::SteadyClock::time_point deadline,
                                    std::chrono::nanoseconds tick) noexcept -> bool {
    const auto ticks = detail::ComputeEpochTicks(deadline, tick);
    if (!ticks.has_value()) {
        return false;
    }
    store.context().set_epoch_deadline(*ticks);
    return true;
}

[[nodiscard]] auto ArmStoreCallDeadline(wasmtime::Store& store, detail::SteadyClock::time_point deadline,
                                        std::chrono::nanoseconds tick) noexcept -> bool {
    const auto ticks = detail::ComputeEpochTicks(deadline, tick);
    if (!ticks.has_value()) {
        return false;
    }
    store.context().set_epoch_deadline(std::min(*ticks, ComputeCancelPollTicks(tick)));
    return true;
}

auto EpochDeadlineCallback(const wasmtime_context_t* /*context*/, void* data, std::uint64_t* epoch_deadline_delta,
                           wasmtime_update_deadline_kind_t* update_kind) noexcept -> wasmtime_error_t* {
    auto* state = static_cast<StoreState*>(data);
    if (state == nullptr || !state->call_deadline.has_value() || CheckCallTimedOut(*state)) {
        if (state != nullptr) {
            state->timed_out = true;
        }
        return wasmtime_error_new("epoch deadline interrupted");
    }
    const auto remaining_ticks = detail::ComputeEpochTicks(*state->call_deadline, state->epoch_tick);
    if (!remaining_ticks.has_value()) {
        state->timed_out = true;
        return wasmtime_error_new("epoch deadline expired");
    }
    *epoch_deadline_delta = std::min(*remaining_ticks, ComputeCancelPollTicks(state->epoch_tick));
    *update_kind = WASMTIME_UPDATE_DEADLINE_CONTINUE;
    return nullptr;
}

[[nodiscard]] auto InstantiatePreWithDeadline(wasmtime::Store& store, const detail::InstancePre& instance_pre,
                                              detail::SteadyClock::time_point deadline, std::chrono::nanoseconds tick)
    -> std::expected<wasmtime::Instance, HostInitError> {
    if (!ArmStoreDeadline(store, deadline, tick)) {
        return std::unexpected(HostInitError{
            .kind = HostInitErrorKind::kTimeout,
            .message = "deadline expired before module instantiation",
        });
    }
    wasmtime_instance_t raw_instance{};
    wasm_trap_t* raw_trap = nullptr;
    wasmtime_error_t* raw_err = wasmtime_instance_pre_instantiate(instance_pre.Capi(), store.context().capi(), &raw_instance, &raw_trap);
    if (raw_err != nullptr) {
        const wasmtime::Error error{raw_err};
        return std::unexpected(HostInitError{
            .kind = HostInitErrorKind::kInstantiateError,
            .message = error.message(),
        });
    }
    if (raw_trap != nullptr) {
        const wasmtime::Trap trap{raw_trap};
        if (trap.code() == WASMTIME_TRAP_CODE_INTERRUPT) {
            return std::unexpected(HostInitError{
                .kind = HostInitErrorKind::kTimeout,
                .message = "module instantiation timed out",
            });
        }
        return std::unexpected(HostInitError{
            .kind = HostInitErrorKind::kInstantiateError,
            .message = trap.message(),
        });
    }
    return wasmtime::Instance{raw_instance};
}

struct InitializedSlotExports {
    wasmtime::Memory memory;
    AllocFunc alloc_fn;
    DeallocFunc dealloc_fn;
    std::vector<EntryFunc> entries;
    std::int32_t abi_version = 0;
};

[[nodiscard]] auto InitializeSlotExports(wasmtime::Store& store, wasmtime::Instance& instance, StoreState& state,
                                         const detail::CompiledEntryCatalog& entry_catalog, detail::SteadyClock::time_point deadline,
                                         std::chrono::nanoseconds tick) -> std::expected<InitializedSlotExports, HostInitError> {
    const auto memory = GetInstanceMemory(store, instance);
    if (!memory.has_value()) {
        return std::unexpected(memory.error());
    }
    state.memory = *memory;

    auto init_fn = GetTypedExport<std::monostate, std::monostate>(store, instance, "_initialize");
    if (!init_fn.has_value()) {
        return std::unexpected(init_fn.error());
    }
    auto abi_fn = GetTypedExport<std::monostate, std::int32_t>(store, instance, "abi_version");
    if (!abi_fn.has_value()) {
        return std::unexpected(abi_fn.error());
    }
    auto alloc = GetTypedExport<std::tuple<std::uint32_t, std::uint32_t>, std::uint32_t>(store, instance, "alloc");
    if (!alloc.has_value()) {
        return std::unexpected(alloc.error());
    }
    auto dealloc = GetTypedExport<std::uint32_t, std::monostate>(store, instance, "dealloc");
    if (!dealloc.has_value()) {
        return std::unexpected(dealloc.error());
    }

    std::vector<EntryFunc> entries;
    entries.reserve(entry_catalog.Size());
    for (const std::string& entry_name : entry_catalog.Names()) {
        auto resolved = GetTypedExport<std::tuple<std::uint32_t, std::uint32_t>, std::int32_t>(store, instance, entry_name);
        if (!resolved.has_value()) {
            return std::unexpected(resolved.error());
        }
        entries.push_back(*resolved);
    }

    if (!ArmStoreDeadline(store, deadline, tick)) {
        return std::unexpected(HostInitError{
            .kind = HostInitErrorKind::kTimeout,
            .message = "deadline expired before reactor _initialize",
        });
    }
    if (auto init_call = init_fn->call(store, std::monostate{}); !init_call) {
        if (detail::IsInterruptTrap(init_call.err())) {
            return std::unexpected(HostInitError{
                .kind = HostInitErrorKind::kTimeout,
                .message = "reactor _initialize timed out",
            });
        }
        return std::unexpected(HostInitError{
            .kind = HostInitErrorKind::kInitializeTrap,
            .message = init_call.err().message(),
        });
    }

    if (!ArmStoreDeadline(store, deadline, tick)) {
        return std::unexpected(HostInitError{
            .kind = HostInitErrorKind::kTimeout,
            .message = "deadline expired before abi_version",
        });
    }
    auto abi_call = abi_fn->call(store, std::monostate{});
    if (!abi_call) {
        if (detail::IsInterruptTrap(abi_call.err())) {
            return std::unexpected(HostInitError{
                .kind = HostInitErrorKind::kTimeout,
                .message = "abi_version call timed out",
            });
        }
        return std::unexpected(HostInitError{
            .kind = HostInitErrorKind::kInitializeTrap,
            .message = abi_call.err().message(),
        });
    }

    const std::int32_t abi_version = abi_call.ok();
    if (detail::SteadyClock::now() >= deadline) {
        return std::unexpected(HostInitError{
            .kind = HostInitErrorKind::kTimeout,
            .message = "abi_version exceeded initialization deadline",
        });
    }
    if (abi_version != kPluginAbiVersion) {
        return std::unexpected(HostInitError{
            .kind = HostInitErrorKind::kAbiVersionMismatch,
            .message = std::format("ABI version mismatch: expected {}, got {}", kPluginAbiVersion, abi_version),
        });
    }

    return InitializedSlotExports{
        .memory = *memory,
        .alloc_fn = *alloc,
        .dealloc_fn = *dealloc,
        .entries = std::move(entries),
        .abi_version = abi_version,
    };
}

template <typename T>
struct SlotOutcome {
    std::expected<T, PluginCallError> result;
    bool slot_broken = false;
};

template <typename T>
[[nodiscard]] auto MakeExpiredTimeoutOutcome(std::string_view context) -> SlotOutcome<T> {
    return SlotOutcome<T>{
        .result = std::unexpected(PluginCallError{
            .kind = PluginCallErrorKind::kTimeout,
            .status = std::nullopt,
            .init_error = std::nullopt,
            .message = std::format("deadline expired before {}", context),
        }),
        .slot_broken = false,
    };
}

template <typename T>
[[nodiscard]] auto MakeCrossingTrapOutcome(std::string_view context, const wasmtime::TrapError& err,
                                           bool interrupted_by_timeout = false) -> SlotOutcome<T> {
    if (interrupted_by_timeout || detail::IsInterruptTrap(err)) {
        return SlotOutcome<T>{
            .result = std::unexpected(PluginCallError{
                .kind = PluginCallErrorKind::kTimeout,
                .status = std::nullopt,
                .init_error = std::nullopt,
                .message = std::format("{} timed out", context),
            }),
            .slot_broken = true,
        };
    }
    return SlotOutcome<T>{
        .result = std::unexpected(PluginCallError{
            .kind = PluginCallErrorKind::kTrap,
            .status = std::nullopt,
            .init_error = std::nullopt,
            .message = std::format("{} trapped: {}", context, err.message()),
        }),
        .slot_broken = true,
    };
}

template <typename T>
[[nodiscard]] auto MakePostCrossingTimeout(std::string_view context) -> SlotOutcome<T> {
    return SlotOutcome<T>{
        .result = std::unexpected(PluginCallError{
            .kind = PluginCallErrorKind::kTimeout,
            .status = std::nullopt,
            .init_error = std::nullopt,
            .message = std::format("{} exceeded call deadline", context),
        }),
        .slot_broken = true,
    };
}

[[nodiscard]] auto MakePostCrossingTimeoutOutcome(std::string_view entry) -> SlotOutcome<Value> {
    return MakePostCrossingTimeout<Value>(std::format("entry '{}'", entry));
}

[[nodiscard]] auto FinalizeEntryResult(StoreState& state, std::string_view entry, std::int32_t raw_status, const HostServices& services,
                                       bool has_record_services, detail::SteadyClock::time_point deadline) -> SlotOutcome<Value> {
    // Post-call deadline check catches epoch overshoot and timed-out blocking native callbacks
    // before the caller can accept WASM success or enter the storage write path. Because guest
    // execution already occurred, evict the slot (only pre-crossing timeouts preserve warm slots).
    if (state.timed_out || services.DeadlineExpired() || detail::SteadyClock::now() >= deadline) {
        return MakePostCrossingTimeoutOutcome(entry);
    }

    const auto status = PluginStatusFromWireCode(raw_status);
    if (state.result_decode_error.has_value()) {
        return SlotOutcome<Value>{
            .result = std::unexpected(PluginCallError{
                .kind = PluginCallErrorKind::kDecodeResultError,
                .status = status,
                .init_error = std::nullopt,
                .message = std::format("failed to decode guest result: {}", ToString(*state.result_decode_error)),
            }),
            .slot_broken = false,
        };
    }

    if (!status.has_value()) {
        return SlotOutcome<Value>{
            .result = std::unexpected(PluginCallError{
                .kind = PluginCallErrorKind::kInvalidStatusCode,
                .status = std::nullopt,
                .init_error = std::nullopt,
                .message = std::format("entry '{}' returned unrecognized PluginStatus code {}", entry, raw_status),
            }),
            .slot_broken = false,
        };
    }

    if (*status != PluginStatus::kOk) {
        std::string diagnostic = state.call_error.has_value() ? std::move(*state.call_error) : std::string{ToString(*status)};
        return SlotOutcome<Value>{
            .result = std::unexpected(PluginCallError{
                .kind = PluginCallErrorKind::kGuestError,
                .status = status,
                .init_error = std::nullopt,
                .message = std::move(diagnostic),
            }),
            .slot_broken = false,
        };
    }

    if (!state.call_result.has_value()) {
        return SlotOutcome<Value>{
            .result = std::unexpected(PluginCallError{
                .kind = PluginCallErrorKind::kInvalidResultChannel,
                .status = PluginStatus::kOk,
                .init_error = std::nullopt,
                .message = std::format("entry '{}' returned kOk without setting result payload", entry),
            }),
            .slot_broken = false,
        };
    }

    if (state.call_error.has_value()) {
        return SlotOutcome<Value>{
            .result = std::unexpected(PluginCallError{
                .kind = PluginCallErrorKind::kInvalidResultChannel,
                .status = PluginStatus::kOk,
                .init_error = std::nullopt,
                .message = std::format("entry '{}' returned kOk with conflicting error diagnostic: {}", entry, *state.call_error),
            }),
            .slot_broken = false,
        };
    }

    if (has_record_services) {
        if (const auto valid = ValidateForAerospike(*state.call_result); !valid.has_value()) {
            return SlotOutcome<Value>{
                .result = std::unexpected(PluginCallError{
                    .kind = PluginCallErrorKind::kDecodeResultError,
                    .status = PluginStatus::kOk,
                    .init_error = std::nullopt,
                    .message = std::format("entry '{}' returned non-Aerospike value: {}", entry, ToString(valid.error())),
                }),
                .slot_broken = false,
            };
        }
    }

    // Final deadline check after post-call validation so success is never accepted past deadline.
    if (services.DeadlineExpired() || detail::SteadyClock::now() >= deadline) {
        return MakePostCrossingTimeoutOutcome(entry);
    }

    return SlotOutcome<Value>{.result = std::move(*state.call_result), .slot_broken = false};
}

class PluginSlot {
   public:
    PluginSlot(detail::BudgetReservation budget_reservation, std::unique_ptr<StoreState> state, wasmtime::Store store, AllocFunc alloc_fn,
               DeallocFunc dealloc_fn, std::vector<EntryFunc> entries, std::int32_t abi_version, std::chrono::nanoseconds tick) noexcept
        : budget_reservation_(std::move(budget_reservation)),
          state_(std::move(state)),
          store_(std::move(store)),
          alloc_fn_(alloc_fn),
          dealloc_fn_(dealloc_fn),
          entries_(std::move(entries)),
          tick_(tick),
          abi_version_(abi_version) {}

    ~PluginSlot() = default;
    PluginSlot(const PluginSlot&) = delete;
    auto operator=(const PluginSlot&) -> PluginSlot& = delete;
    PluginSlot(PluginSlot&&) noexcept = default;
    auto operator=(PluginSlot&&) -> PluginSlot& = delete;

    [[nodiscard]] static auto Create(const PluginRuntime& runtime, wasmtime::Engine& engine, const detail::InstancePre& instance_pre,
                                     std::size_t memory_ceiling_bytes, const detail::CompiledEntryCatalog& entry_catalog,
                                     detail::SteadyClock::time_point deadline) -> std::expected<PluginSlot, HostInitError> {
        auto reservation = detail::RuntimeAccess::TryReserveMemory(runtime, memory_ceiling_bytes);
        if (!reservation.has_value()) {
            return std::unexpected(HostInitError{
                .kind = HostInitErrorKind::kBudgetExhausted,
                .message = std::format("memory budget exhausted requesting {} bytes", memory_ceiling_bytes),
            });
        }

        auto state = std::make_unique<StoreState>();
        wasmtime_store_t* const raw_store = wasmtime_store_new(engine.capi(), state.get(), nullptr);
        if (raw_store == nullptr) {
            return std::unexpected(HostInitError{
                .kind = HostInitErrorKind::kInstantiateError,
                .message = "failed to allocate Wasmtime store",
            });
        }
        wasmtime::Store store(raw_store);

        const PluginRuntimeOptions& options = runtime.Options();
        detail::ConfigureStoreLimiter(raw_store, options);

        auto instance = InstantiatePreWithDeadline(store, instance_pre, deadline, options.tick);
        if (!instance.has_value()) {
            return std::unexpected(instance.error());
        }

        auto exports = InitializeSlotExports(store, *instance, *state, entry_catalog, deadline, options.tick);
        if (!exports.has_value()) {
            return std::unexpected(exports.error());
        }

        state->epoch_tick = options.tick;
        wasmtime_store_epoch_deadline_callback(store.capi(), &EpochDeadlineCallback, state.get(), nullptr);

        return PluginSlot{std::move(*reservation), std::move(state),            std::move(store),   exports->alloc_fn,
                          exports->dealloc_fn,     std::move(exports->entries), exports->abi_version, options.tick};
    }

    [[nodiscard]] auto AbiVersion() const noexcept -> std::int32_t { return abi_version_; }

    [[nodiscard]] auto MemorySize() -> std::size_t {
        if (!state_->memory.has_value()) {
            return 0U;
        }
        return state_->memory->data(store_).size();
    }

    [[nodiscard]] auto GuestAlloc(std::uint32_t byte_size, std::uint32_t alignment, detail::SteadyClock::time_point deadline)
        -> SlotOutcome<std::uint32_t> {
        state_->timed_out = false;
        if (!ArmStoreDeadline(store_, deadline, tick_)) {
            return MakeExpiredTimeoutOutcome<std::uint32_t>("alloc");
        }
        auto alloc_res = alloc_fn_.call(store_, std::tuple{byte_size, alignment});
        if (!alloc_res) {
            return MakeCrossingTrapOutcome<std::uint32_t>("alloc", alloc_res.err(), state_->timed_out);
        }
        if (detail::SteadyClock::now() >= deadline) {
            return MakePostCrossingTimeout<std::uint32_t>("alloc");
        }
        return SlotOutcome<std::uint32_t>{.result = alloc_res.ok(), .slot_broken = false};
    }

    [[nodiscard]] auto GuestDealloc(std::uint32_t ptr, detail::SteadyClock::time_point deadline) -> SlotOutcome<void> {
        state_->timed_out = false;
        if (!ArmStoreDeadline(store_, deadline, tick_)) {
            return MakeExpiredTimeoutOutcome<void>("dealloc");
        }
        if (auto dealloc_res = dealloc_fn_.call(store_, ptr); !dealloc_res) {
            return MakeCrossingTrapOutcome<void>("dealloc", dealloc_res.err(), state_->timed_out);
        }
        if (detail::SteadyClock::now() >= deadline) {
            return MakePostCrossingTimeout<void>("dealloc");
        }
        return SlotOutcome<void>{.result = {}, .slot_broken = false};
    }

    [[nodiscard]] auto WriteGuestMemory(std::uint32_t ptr, std::span<const std::byte> bytes) -> std::expected<void, PluginCallError> {
        if (bytes.size() > std::numeric_limits<std::uint32_t>::max()) {
            return std::unexpected(PluginCallError{
                .kind = PluginCallErrorKind::kMemoryOutOfBounds,
                .status = std::nullopt,
                .init_error = std::nullopt,
                .message = "write length exceeds 32-bit guest linear memory address space",
            });
        }
        if (!state_->memory.has_value()) {
            return std::unexpected(PluginCallError{
                .kind = PluginCallErrorKind::kMemoryOutOfBounds,
                .status = std::nullopt,
                .init_error = std::nullopt,
                .message = "guest exported memory unavailable",
            });
        }

        const auto dst =
            SliceGuestMemory(state_->memory->data(store_), GuestSlice{.ptr = ptr, .len = static_cast<std::uint32_t>(bytes.size())});
        if (!dst.has_value()) {
            return std::unexpected(PluginCallError{
                .kind = PluginCallErrorKind::kMemoryOutOfBounds,
                .status = std::nullopt,
                .init_error = std::nullopt,
                .message = std::format("guest memory write [{}, {}) out of bounds", ptr, static_cast<std::size_t>(ptr) + bytes.size()),
            });
        }

        if (!bytes.empty()) {
            std::memcpy(dst->data(), bytes.data(), bytes.size());
        }
        return {};
    }

    [[nodiscard]] auto Call(std::size_t entry_index, std::string_view entry, const ValueList& args, HostServices& services,
                            detail::SteadyClock::time_point deadline) -> SlotOutcome<Value> {
        const EntryFunc& entry_fn = std::span<const EntryFunc>{entries_}.subspan(entry_index, 1U).front();
        if (args.Empty()) {
            return InvokeEntry(entry_fn, entry, GuestSlice{.ptr = 0U, .len = 0U}, services, deadline);
        }

        const auto scratch_slice = PrepareArgsScratch(args, services, deadline);
        if (!scratch_slice.result.has_value()) {
            return SlotOutcome<Value>{.result = std::unexpected(scratch_slice.result.error()), .slot_broken = scratch_slice.slot_broken};
        }

        return InvokeEntry(entry_fn, entry, *scratch_slice.result, services, deadline);
    }

    [[nodiscard]] auto CallRaw(std::size_t entry_index, std::string_view entry, GuestSlice args_slice, HostServices& services,
                               detail::SteadyClock::time_point deadline) -> SlotOutcome<Value> {
        const EntryFunc& entry_fn = std::span<const EntryFunc>{entries_}.subspan(entry_index, 1U).front();
        return InvokeEntry(entry_fn, entry, args_slice, services, deadline);
    }

   private:
    [[nodiscard]] auto TryEncodeIntoExistingScratch(wasmtime::Memory memory, const ValueList& args)
        -> std::optional<SlotOutcome<GuestSlice>> {
        if (scratch_.capacity == 0U) {
            return std::nullopt;
        }
        const auto scratch_span = SliceGuestMemory(memory.data(store_), GuestSlice{.ptr = scratch_.ptr, .len = scratch_.capacity});
        if (!scratch_span.has_value()) {
            return SlotOutcome<GuestSlice>{
                .result = std::unexpected(PluginCallError{
                    .kind = PluginCallErrorKind::kMemoryOutOfBounds,
                    .status = std::nullopt,
                    .init_error = std::nullopt,
                    .message = "guest scratch buffer out of linear memory bounds",
                }),
                .slot_broken = true,
            };
        }

        const auto encoded_len = EncodeInto(args, *scratch_span);
        if (encoded_len.has_value()) {
            return SlotOutcome<GuestSlice>{
                .result = GuestSlice{.ptr = scratch_.ptr, .len = static_cast<std::uint32_t>(*encoded_len)},
                .slot_broken = false,
            };
        }
        if (encoded_len.error() != WireError::kBufferTooSmall) {
            return SlotOutcome<GuestSlice>{.result = std::unexpected(MakeEncodeArgsError(encoded_len.error())), .slot_broken = false};
        }
        return std::nullopt;
    }

    [[nodiscard]] auto PrepareArgsScratch(const ValueList& args, const HostServices& services, detail::SteadyClock::time_point deadline)
        -> SlotOutcome<GuestSlice> {
        if (!state_->memory.has_value()) {
            return SlotOutcome<GuestSlice>{
                .result = std::unexpected(PluginCallError{
                    .kind = PluginCallErrorKind::kMemoryOutOfBounds,
                    .status = std::nullopt,
                    .init_error = std::nullopt,
                    .message = "guest exported memory unavailable",
                }),
                .slot_broken = true,
            };
        }

        if (auto reused = TryEncodeIntoExistingScratch(*state_->memory, args); reused.has_value()) {
            return std::move(*reused);
        }

        const auto needed = EncodedSize(args);
        if (!needed.has_value()) {
            return SlotOutcome<GuestSlice>{.result = std::unexpected(MakeEncodeArgsError(needed.error())), .slot_broken = false};
        }

        if (scratch_.ptr != 0U) {
            if (services.DeadlineExpired() || !ArmStoreCallDeadline(store_, deadline, tick_)) {
                return MakeExpiredTimeoutOutcome<GuestSlice>("dealloc");
            }
            const std::uint32_t old_ptr = scratch_.ptr;
            scratch_ = GuestScratch{};
            auto dealloc_res = [&] -> wasmtime::TrapResult<std::monostate> {
                const CancelBindGuard cancel_guard{*state_, services, deadline};
                return dealloc_fn_.call(store_, old_ptr);
            }();
            if (!dealloc_res) {
                return MakeCrossingTrapOutcome<GuestSlice>("dealloc", dealloc_res.err(), state_->timed_out);
            }
            if (services.DeadlineExpired() || detail::SteadyClock::now() >= deadline) {
                return MakePostCrossingTimeout<GuestSlice>("dealloc");
            }
        }

        if (services.DeadlineExpired() || !ArmStoreCallDeadline(store_, deadline, tick_)) {
            return MakeExpiredTimeoutOutcome<GuestSlice>("alloc");
        }
        const auto new_capacity = std::max(static_cast<std::uint32_t>(*needed), kInitialScratchBytes);
        auto alloc_res = [&] -> wasmtime::TrapResult<std::uint32_t> {
            const CancelBindGuard cancel_guard{*state_, services, deadline};
            return alloc_fn_.call(store_, std::tuple{new_capacity, std::uint32_t{1U}});
        }();
        if (!alloc_res) {
            return MakeCrossingTrapOutcome<GuestSlice>("alloc", alloc_res.err(), state_->timed_out);
        }
        if (services.DeadlineExpired() || detail::SteadyClock::now() >= deadline) {
            return MakePostCrossingTimeout<GuestSlice>("alloc");
        }

        const std::uint32_t new_ptr = alloc_res.ok();
        if (new_ptr == 0U) {
            return SlotOutcome<GuestSlice>{
                .result = std::unexpected(PluginCallError{
                    .kind = PluginCallErrorKind::kAllocationFailed,
                    .status = std::nullopt,
                    .init_error = std::nullopt,
                    .message = std::format("guest alloc({}, 1) returned null pointer", new_capacity),
                }),
                .slot_broken = true,
            };
        }

        const auto new_span = SliceGuestMemory(state_->memory->data(store_), GuestSlice{.ptr = new_ptr, .len = new_capacity});
        if (!new_span.has_value()) {
            return SlotOutcome<GuestSlice>{
                .result = std::unexpected(PluginCallError{
                    .kind = PluginCallErrorKind::kMemoryOutOfBounds,
                    .status = std::nullopt,
                    .init_error = std::nullopt,
                    .message = std::format("guest alloc returned out-of-bounds slice [{}, {})", new_ptr,
                                           static_cast<std::size_t>(new_ptr) + new_capacity),
                }),
                .slot_broken = true,
            };
        }

        scratch_ = GuestScratch{.ptr = new_ptr, .capacity = new_capacity};
        const auto encoded_len = EncodeInto(args, *new_span);
        if (!encoded_len.has_value()) {
            return SlotOutcome<GuestSlice>{.result = std::unexpected(MakeEncodeArgsError(encoded_len.error())), .slot_broken = false};
        }

        return SlotOutcome<GuestSlice>{
            .result = GuestSlice{.ptr = scratch_.ptr, .len = static_cast<std::uint32_t>(*encoded_len)},
            .slot_broken = false,
        };
    }

    [[nodiscard]] auto InvokeEntry(const EntryFunc& entry_fn, std::string_view entry, GuestSlice args_slice, HostServices& services,
                                   detail::SteadyClock::time_point deadline) -> SlotOutcome<Value> {
        if (services.DeadlineExpired() || !ArmStoreCallDeadline(store_, deadline, tick_)) {
            return MakeExpiredTimeoutOutcome<Value>(std::format("entry '{}'", entry));
        }
        auto call_res = [&] -> wasmtime::TrapResult<std::int32_t> {
            const ServicesBindGuard bind_guard{*state_, services, deadline};
            return entry_fn.call(store_, std::tuple{args_slice.ptr, args_slice.len});
        }();

        if (!call_res) {
            return MakeCrossingTrapOutcome<Value>(std::format("entry '{}'", entry), call_res.err(), state_->timed_out);
        }

        return FinalizeEntryResult(*state_, entry, call_res.ok(), services, services.Record() != nullptr, deadline);
    }

    // Destruction order: store_ frees linear memory while *state_ is alive, then budget_reservation_ releases bytes.
    detail::BudgetReservation budget_reservation_;
    std::unique_ptr<StoreState> state_;
    wasmtime::Store store_;
    AllocFunc alloc_fn_;
    DeallocFunc dealloc_fn_;
    std::vector<EntryFunc> entries_;
    GuestScratch scratch_{};
    std::chrono::nanoseconds tick_ = kDefaultTick;
    std::int32_t abi_version_ = 0;
};

[[nodiscard]] auto ResolveRuntime(PluginHostOptions& options) -> std::expected<std::shared_ptr<PluginRuntime>, HostInitError> {
    if (options.runtime != nullptr) {
        return std::move(options.runtime);
    }
    return PluginRuntime::Create(options.runtime_options);
}

[[nodiscard]] auto ValidateDiscoveredEntryName(std::string_view name) -> std::expected<void, HostInitError> {
    if (name.empty() || name.size() > kMaxEntryNameBytes) {
        return std::unexpected(HostInitError{
            .kind = HostInitErrorKind::kInvalidExportSignature,
            .message = std::format("discovered entry name length {} must be in [1, {}]", name.size(), kMaxEntryNameBytes),
        });
    }
    if (name.contains('\0') || !IsValidUtf8(name)) {
        return std::unexpected(HostInitError{
            .kind = HostInitErrorKind::kInvalidExportSignature,
            .message = "discovered entry name must be valid UTF-8 without embedded NUL bytes",
        });
    }
    return {};
}

[[nodiscard]] auto InspectExportsDiscover(const wasmtime::Module& module, std::size_t slot_memory_limit_bytes)
    -> std::expected<detail::InspectedModule, HostInitError> {
    std::size_t memory_ceiling = slot_memory_limit_bytes;
    std::vector<std::string> present_names;
    detail::CompiledEntryCatalog::IndexMap index_by_name;

    const auto exports = module.exports();
    for (const auto& exp : exports) {
        const std::string_view exp_name = exp.name();
        if (exp_name == "memory") {
            const auto ext_type = wasmtime::ExternType::from_export(exp);
            if (const auto* mem_type = std::get_if<wasmtime::MemoryType::Ref>(&ext_type); mem_type != nullptr) {
                memory_ceiling = ComputeMemoryExportCeiling(*mem_type, slot_memory_limit_bytes);
            }
            continue;
        }
        if (IsReservedAbiExport(exp_name)) {
            continue;
        }
        const auto ext_type = wasmtime::ExternType::from_export(exp);
        const auto* func_type = std::get_if<wasmtime::FuncType::Ref>(&ext_type);
        if (func_type == nullptr || !IsPluginEntryFuncType(*func_type)) {
            continue;
        }
        if (const auto name_ok = ValidateDiscoveredEntryName(exp_name); !name_ok.has_value()) {
            return std::unexpected(name_ok.error());
        }
        if (present_names.size() >= kMaxModuleEntries) {
            return std::unexpected(HostInitError{
                .kind = HostInitErrorKind::kInvalidExportSignature,
                .message = std::format("module exports exceed kMaxModuleEntries ({})", kMaxModuleEntries),
            });
        }
        const std::size_t index = present_names.size();
        present_names.emplace_back(exp_name);
        index_by_name.emplace(present_names.back(), index);
    }

    return detail::InspectedModule{
        .memory_ceiling_bytes = memory_ceiling,
        .entry_catalog = detail::CompiledEntryCatalog{std::move(present_names), std::move(index_by_name)},
    };
}

[[nodiscard]] auto InspectExportsAllowlist(const wasmtime::Module& module, const ModuleContract& contract,
                                           std::size_t slot_memory_limit_bytes) -> std::expected<detail::InspectedModule, HostInitError> {
    std::unordered_set<std::string_view> authorized;
    authorized.reserve(contract.entries.size());
    for (const ModuleEntrySpec& spec : contract.entries) {
        authorized.insert(spec.name);
    }

    std::size_t memory_ceiling = slot_memory_limit_bytes;
    std::vector<std::string> present_names;
    present_names.reserve(contract.entries.size());
    detail::CompiledEntryCatalog::IndexMap index_by_name;
    index_by_name.reserve(contract.entries.size());

    const auto exports = module.exports();
    for (const auto& exp : exports) {
        const std::string_view exp_name = exp.name();
        if (exp_name == "memory") {
            const auto ext_type = wasmtime::ExternType::from_export(exp);
            if (const auto* mem_type = std::get_if<wasmtime::MemoryType::Ref>(&ext_type); mem_type != nullptr) {
                memory_ceiling = ComputeMemoryExportCeiling(*mem_type, slot_memory_limit_bytes);
            }
            continue;
        }
        if (!authorized.contains(exp_name)) {
            continue;
        }
        const auto ext_type = wasmtime::ExternType::from_export(exp);
        const auto* func_type = std::get_if<wasmtime::FuncType::Ref>(&ext_type);
        if (func_type == nullptr) {
            return std::unexpected(HostInitError{
                .kind = HostInitErrorKind::kInvalidExportSignature,
                .message = std::format("authorized entry '{}' is not a function", exp_name),
            });
        }
        if (!IsPluginEntryFuncType(*func_type)) {
            return std::unexpected(HostInitError{
                .kind = HostInitErrorKind::kInvalidExportSignature,
                .message = std::format("authorized entry '{}' must have signature (i32, i32) -> i32", exp_name),
            });
        }
        const std::size_t index = present_names.size();
        present_names.emplace_back(exp_name);
        index_by_name.emplace(present_names.back(), index);
    }

    for (const ModuleEntrySpec& spec : contract.entries) {
        if (spec.required && !index_by_name.contains(spec.name)) {
            return std::unexpected(HostInitError{
                .kind = HostInitErrorKind::kMissingExport,
                .message = std::format("missing required entry export '{}'", spec.name),
            });
        }
    }

    return detail::InspectedModule{
        .memory_ceiling_bytes = memory_ceiling,
        .entry_catalog = detail::CompiledEntryCatalog{std::move(present_names), std::move(index_by_name)},
    };
}

}  // namespace

namespace detail {

auto ValidateModuleContract(const ModuleContract& contract) -> std::expected<void, HostInitError> {
    if (contract.mode == ContractMode::kDiscoverExports) {
        if (!contract.entries.empty()) {
            return std::unexpected(HostInitError{
                .kind = HostInitErrorKind::kInvalidOptions,
                .message = "discover-exports contract must not also specify explicit allowlist entries",
            });
        }
        return {};
    }
    if (contract.entries.size() > kMaxModuleEntries) {
        return std::unexpected(HostInitError{
            .kind = HostInitErrorKind::kInvalidOptions,
            .message = std::format("module contract entry count {} exceeds limit {}", contract.entries.size(), kMaxModuleEntries),
        });
    }
    std::unordered_set<std::string_view> seen;
    seen.reserve(contract.entries.size());
    for (const ModuleEntrySpec& spec : contract.entries) {
        if (spec.name.empty() || spec.name.size() > kMaxEntryNameBytes) {
            return std::unexpected(HostInitError{
                .kind = HostInitErrorKind::kInvalidOptions,
                .message = std::format("entry name length {} must be in [1, {}]", spec.name.size(), kMaxEntryNameBytes),
            });
        }
        if (spec.name.contains('\0') || !IsValidUtf8(spec.name)) {
            return std::unexpected(HostInitError{
                .kind = HostInitErrorKind::kInvalidOptions,
                .message = "entry name in module contract must be valid UTF-8 without embedded NUL bytes",
            });
        }
        if (IsReservedAbiExport(spec.name)) {
            return std::unexpected(HostInitError{
                .kind = HostInitErrorKind::kInvalidOptions,
                .message = std::format("entry '{}' is a reserved ABI export and cannot be authorized", spec.name),
            });
        }
        if (!seen.insert(spec.name).second) {
            return std::unexpected(HostInitError{
                .kind = HostInitErrorKind::kInvalidOptions,
                .message = std::format("duplicate entry '{}' in module contract", spec.name),
            });
        }
    }
    return {};
}

auto InspectModuleExports(const wasmtime::Module& module, const ModuleContract& contract, std::size_t slot_memory_limit_bytes)
    -> std::expected<InspectedModule, HostInitError> {
    if (contract.mode == ContractMode::kDiscoverExports) {
        return InspectExportsDiscover(module, slot_memory_limit_bytes);
    }
    return InspectExportsAllowlist(module, contract, slot_memory_limit_bytes);
}

auto ConfigureStoreLimiter(wasmtime_store_t* raw_store, const PluginRuntimeOptions& options) noexcept -> void {
    wasmtime_store_limiter(raw_store, static_cast<std::int64_t>(options.slot_memory_limit_bytes), kMaxStoreTableElements,
                           kMaxStoreInstances, kMaxStoreTables, kMaxStoreMemories);
}

auto ProbeModuleForPublish(const PluginRuntime& runtime, wasmtime::Engine& engine, const InstancePre& instance_pre,
                           const CompiledEntryCatalog& entry_catalog, SteadyClock::time_point deadline)
    -> std::expected<void, HostInitError> {
    auto state = std::make_unique<StoreState>();
    wasmtime_store_t* const raw_store = wasmtime_store_new(engine.capi(), state.get(), nullptr);
    if (raw_store == nullptr) {
        return std::unexpected(HostInitError{
            .kind = HostInitErrorKind::kInstantiateError,
            .message = "failed to allocate Wasmtime store for publish probe",
        });
    }
    wasmtime::Store store(raw_store);

    const PluginRuntimeOptions& options = runtime.Options();
    ConfigureStoreLimiter(raw_store, options);

    auto instance = InstantiatePreWithDeadline(store, instance_pre, deadline, options.tick);
    if (!instance.has_value()) {
        return std::unexpected(instance.error());
    }

    auto exports = InitializeSlotExports(store, *instance, *state, entry_catalog, deadline, options.tick);
    if (!exports.has_value()) {
        return std::unexpected(exports.error());
    }

    if (!ArmStoreDeadline(store, deadline, options.tick)) {
        return std::unexpected(HostInitError{
            .kind = HostInitErrorKind::kTimeout,
            .message = "deadline expired before probe alloc",
        });
    }
    auto alloc_res = exports->alloc_fn.call(store, std::tuple{kInitialScratchBytes, std::uint32_t{1U}});
    if (!alloc_res) {
        if (IsInterruptTrap(alloc_res.err())) {
            return std::unexpected(HostInitError{
                .kind = HostInitErrorKind::kTimeout,
                .message = "probe alloc timed out",
            });
        }
        return std::unexpected(HostInitError{
            .kind = HostInitErrorKind::kInitializeTrap,
            .message = std::format("probe alloc trapped: {}", alloc_res.err().message()),
        });
    }

    const std::uint32_t ptr = alloc_res.ok();
    if (ptr == 0U) {
        return std::unexpected(HostInitError{
            .kind = HostInitErrorKind::kInstantiateError,
            .message = std::format("probe alloc({}, 1) returned null pointer", kInitialScratchBytes),
        });
    }
    const auto slice = SliceGuestMemory(exports->memory.data(store), GuestSlice{.ptr = ptr, .len = kInitialScratchBytes});
    if (!slice.has_value()) {
        return std::unexpected(HostInitError{
            .kind = HostInitErrorKind::kInstantiateError,
            .message =
                std::format("probe alloc returned out-of-bounds slice [{}, {})", ptr, static_cast<std::size_t>(ptr) + kInitialScratchBytes),
        });
    }

    if (SteadyClock::now() >= deadline) {
        return std::unexpected(HostInitError{
            .kind = HostInitErrorKind::kTimeout,
            .message = "module validation probe exceeded init_timeout",
        });
    }

    return {};
}

auto RegisterHostImports(wasmtime::Linker& linker) -> std::expected<void, HostInitError> {
    if (const auto res = RegisterHostImport<&HandleHostLog, HostImportId::kLog>(linker); !res.has_value()) {
        return res;
    }
    if (const auto res = RegisterHostImport<&HandleHostNowMs, HostImportId::kNowMs>(linker); !res.has_value()) {
        return res;
    }
    if (const auto res = RegisterHostImport<&HandleHostRandomU64, HostImportId::kRandomU64>(linker); !res.has_value()) {
        return res;
    }
    if (const auto res = RegisterHostImport<&HandleHostStateGet, HostImportId::kStateGet>(linker); !res.has_value()) {
        return res;
    }
    if (const auto res = RegisterHostImport<&HandleHostStateSet, HostImportId::kStateSet>(linker); !res.has_value()) {
        return res;
    }
    if (const auto res = RegisterHostImport<&HandleHostResultSet, HostImportId::kResultSet>(linker); !res.has_value()) {
        return res;
    }
    if (const auto res = RegisterHostImport<&HandleHostResultError, HostImportId::kResultError>(linker); !res.has_value()) {
        return res;
    }
    if (const auto res = RegisterRecordImports(linker); !res.has_value()) {
        return res;
    }
    return RegisterStreamImports(linker);
}

}  // namespace detail

auto ModuleContract::Require(std::initializer_list<std::string_view> names) -> ModuleContract {
    ModuleContract contract;
    contract.mode = ContractMode::kAllowlist;
    contract.entries.reserve(names.size());
    for (const std::string_view name : names) {
        contract.entries.push_back(ModuleEntrySpec{.name = std::string{name}, .required = true});
    }
    return contract;
}

auto ModuleContract::AllowOptional(std::initializer_list<std::string_view> names) -> ModuleContract {
    ModuleContract contract;
    contract.mode = ContractMode::kAllowlist;
    contract.entries.reserve(names.size());
    for (const std::string_view name : names) {
        contract.entries.push_back(ModuleEntrySpec{.name = std::string{name}, .required = false});
    }
    return contract;
}

auto ModuleContract::DiscoverAll() -> ModuleContract {
    ModuleContract contract;
    contract.mode = ContractMode::kDiscoverExports;
    return contract;
}

auto HostServices::StateGet(std::string_view /*key*/, std::span<std::byte> /*dst*/) -> std::expected<std::size_t, HostError> {
    return std::unexpected(HostError::kUnsupported);
}

auto HostServices::StateSet(std::string_view /*key*/, std::span<const std::byte> /*payload*/) -> std::expected<void, HostError> {
    return std::unexpected(HostError::kUnsupported);
}

auto HostServices::Log(LogLevel /*level*/, std::string_view /*message*/) -> void {}

auto HostServices::NowMs() -> std::int64_t { return SystemNowMs(); }

auto HostServices::RandomU64() -> std::expected<std::uint64_t, HostError> { return SystemRandomU64(); }

auto HostServices::Record() noexcept -> RecordServices* { return nullptr; }

auto HostServices::Stream() noexcept -> StreamServices* { return nullptr; }

auto HostServices::DeadlineExpired() const noexcept -> bool { return false; }

SessionState::SessionState(PluginHostOptions options)
    : hooks_(std::move(options.hooks)),
      clock_(std::move(options.clock)),
      random_u64_(std::move(options.random_u64)),
      quotas_(options.quotas) {
    kv_store_.merge(options.initial_state);
    for (const auto& [key, payload] : kv_store_) {
        state_bytes_ += key.size() + payload.size();
    }
}

auto SessionState::StateGet(std::string_view key, std::span<std::byte> dst) -> std::expected<std::size_t, HostError> {
    const auto found = kv_store_.find(key);
    if (found == kv_store_.end()) {
        return std::unexpected(HostError::kNotFound);
    }

    const auto& payload = found->second;
    if (payload.size() > kMaxWireBytes) {
        return std::unexpected(HostError::kTooLarge);
    }
    if (payload.size() <= dst.size() && !payload.empty()) {
        std::memcpy(dst.data(), payload.data(), payload.size());
    }
    return payload.size();
}

auto SessionState::StateSet(std::string_view key, std::span<const std::byte> payload) -> std::expected<void, HostError> {
    if (hooks_.on_state_set) {
        const auto found = kv_store_.find(key);
        const StateWriteSizes sizes{
            .key_bytes = key.size(),
            .existing_value_bytes = (found != kv_store_.end()) ? std::optional<std::size_t>{found->second.size()} : std::nullopt,
            .new_value_bytes = payload.size(),
        };
        if (!CanCommitGuestStateWrite(*this, sizes)) {
            return std::unexpected(HostError::kTooLarge);
        }
        std::array<char, kSmallHookStackBytes> stack_key{};
        std::string heap_key;
        std::string_view stable_key;
        if (key.size() <= stack_key.size()) {
            if (!key.empty()) {
                std::memcpy(stack_key.data(), key.data(), key.size());
            }
            stable_key = std::string_view{stack_key.data(), key.size()};
        } else {
            heap_key.assign(key);
            stable_key = heap_key;
        }

        std::array<std::byte, kSmallHookStackBytes> stack_payload{};
        std::vector<std::byte> heap_payload;
        std::span<const std::byte> stable_payload;
        if (payload.size() <= stack_payload.size()) {
            if (!payload.empty()) {
                std::memcpy(stack_payload.data(), payload.data(), payload.size());
            }
            stable_payload = std::span<const std::byte>{stack_payload}.first(payload.size());
        } else {
            heap_payload.assign(payload.begin(), payload.end());
            stable_payload = heap_payload;
        }
        if (const auto hook_err = hooks_.on_state_set(stable_key, stable_payload); hook_err.has_value()) {
            return std::unexpected(*hook_err);
        }
        if (!TryCommitGuestStateWrite(stable_key, stable_payload)) {
            return std::unexpected(HostError::kTooLarge);
        }
        return {};
    }
    if (!TryCommitGuestStateWrite(key, payload)) {
        return std::unexpected(HostError::kTooLarge);
    }
    return {};
}

auto SessionState::Log(LogLevel level, std::string_view message) -> void {
    if (quotas_.max_log_records > 0U && logs_.size() >= quotas_.max_log_records) {
        ++dropped_log_count_;
        return;
    }
    if (quotas_.max_log_bytes > 0U && (message.size() > quotas_.max_log_bytes || log_bytes_ > quotas_.max_log_bytes - message.size())) {
        ++dropped_log_count_;
        return;
    }
    logs_.push_back(HostLogRecord{.level = level, .message = std::string{message}});
    log_bytes_ += message.size();
}

auto SessionState::NowMs() -> std::int64_t { return clock_ ? clock_() : SystemNowMs(); }

auto SessionState::RandomU64() -> std::expected<std::uint64_t, HostError> { return random_u64_ ? random_u64_() : SystemRandomU64(); }

auto SessionState::OnClearDiagnostic() noexcept -> void { last_error_.reset(); }

auto SessionState::OnStateGetRaw(std::string_view key, std::span<std::byte> dst, std::size_t call_index) -> std::optional<std::int64_t> {
    if (!hooks_.on_state_get) {
        return std::nullopt;
    }
    return hooks_.on_state_get(key, dst, call_index);
}

auto SessionState::OnResultSet(std::span<const std::byte> payload) -> std::optional<HostError> {
    if (!hooks_.on_result_set) {
        return std::nullopt;
    }
    return hooks_.on_result_set(payload);
}

auto SessionState::OnResultError(std::string_view message) -> std::optional<HostError> {
    if (hooks_.on_result_error) {
        if (const auto err = hooks_.on_result_error(message); err.has_value()) {
            return err;
        }
    }
    last_error_ = std::string{message};
    return std::nullopt;
}

auto SessionState::TryCommitGuestStateWrite(std::string_view key, std::span<const std::byte> val_view) -> bool {
    const auto found = kv_store_.find(key);
    const StateWriteSizes sizes{
        .key_bytes = key.size(),
        .existing_value_bytes = (found != kv_store_.end()) ? std::optional<std::size_t>{found->second.size()} : std::nullopt,
        .new_value_bytes = val_view.size(),
    };
    if (!CanCommitGuestStateWrite(*this, sizes)) {
        return false;
    }
    if (found != kv_store_.end()) {
        auto& existing = found->second;
        const std::size_t old_size = existing.size();
        const bool aliases_existing = !val_view.empty() && !existing.empty() &&
                                      !std::less<const std::byte*>{}(val_view.data(), existing.data()) &&
                                      std::less<const std::byte*>{}(val_view.data(), std::to_address(std::span<const std::byte>{existing}.end()));
        if (aliases_existing) {
            std::vector<std::byte> copy{val_view.begin(), val_view.end()};
            existing = std::move(copy);
        } else {
            existing.assign(val_view.begin(), val_view.end());
        }
        state_bytes_ = (state_bytes_ - old_size) + val_view.size();
        return true;
    }
    kv_store_.emplace(std::string{key}, std::vector<std::byte>{val_view.begin(), val_view.end()});
    state_bytes_ += key.size() + val_view.size();
    return true;
}

auto SessionState::Logs() const noexcept -> std::span<const HostLogRecord> { return logs_; }
auto SessionState::LogBytes() const noexcept -> std::size_t { return log_bytes_; }
auto SessionState::DroppedLogCount() const noexcept -> std::size_t { return dropped_log_count_; }

auto SessionState::ClearLogs() noexcept -> void {
    logs_.clear();
    log_bytes_ = 0U;
}

auto SessionState::Quotas() const noexcept -> const SessionQuotas& { return quotas_; }
auto SessionState::StateEntryCount() const noexcept -> std::size_t { return kv_store_.size(); }
auto SessionState::StateBytes() const noexcept -> std::size_t { return state_bytes_; }
auto SessionState::SetClock(ClockFn clock) -> void { clock_ = std::move(clock); }
auto SessionState::Clock() const noexcept -> const ClockFn& { return clock_; }
auto SessionState::SetRandomU64(RandomU64Fn random_u64) -> void { random_u64_ = std::move(random_u64); }
auto SessionState::RandomU64Provider() const noexcept -> const RandomU64Fn& { return random_u64_; }
auto SessionState::SetHooks(HostHooks hooks) -> void { hooks_ = std::move(hooks); }
auto SessionState::ClearHooks() noexcept -> void { hooks_ = HostHooks{}; }
auto SessionState::Hooks() const noexcept -> const HostHooks& { return hooks_; }

auto SessionState::SetStateRaw(std::string key, std::vector<std::byte> payload) -> void {
    const std::size_t key_size = key.size();
    const std::size_t new_payload_size = payload.size();
    if (const auto found = kv_store_.find(key); found != kv_store_.end()) {
        const std::size_t old_payload_size = found->second.size();
        found->second = std::move(payload);
        state_bytes_ = (state_bytes_ - old_payload_size) + new_payload_size;
        return;
    }
    kv_store_.emplace(std::move(key), std::move(payload));
    state_bytes_ += key_size + new_payload_size;
}

auto SessionState::SetStateValue(std::string key, const Value& value) -> std::expected<void, WireError> {
    std::vector<std::byte> encoded;
    if (const auto status = Encode(value, encoded); !status.has_value()) {
        return std::unexpected(status.error());
    }
    SetStateRaw(std::move(key), std::move(encoded));
    return {};
}

auto SessionState::GetStateRaw(std::string_view key) const -> std::optional<std::span<const std::byte>> {
    const auto found = kv_store_.find(key);
    if (found == kv_store_.end()) {
        return std::nullopt;
    }
    return std::span<const std::byte>{found->second};
}

auto SessionState::GetStateValue(std::string_view key) const -> std::expected<std::optional<Value>, WireError> {
    const auto raw = GetStateRaw(key);
    if (!raw.has_value()) {
        return std::optional<Value>{std::nullopt};
    }
    auto decoded = Decode(*raw);
    if (!decoded.has_value()) {
        return std::unexpected(decoded.error());
    }
    return std::optional<Value>{std::move(*decoded)};
}

auto SessionState::LastErrorDiagnostic() const noexcept -> const std::optional<std::string>& { return last_error_; }

class PluginHost::Impl {
   public:
    Impl(std::shared_ptr<PluginRuntime> runtime, wasmtime::Engine engine, detail::InstancePre instance_pre,
         std::size_t memory_ceiling_bytes, detail::CompiledEntryCatalog entry_catalog, PluginHostOptions options)
        : runtime_(std::move(runtime)),
          engine_(std::move(engine)),
          instance_pre_(std::move(instance_pre)),
          memory_ceiling_bytes_(memory_ceiling_bytes),
          entry_catalog_(std::move(entry_catalog)),
          gate_registration_(runtime_, &gate_),
          session_(std::move(options)) {}

    ~Impl() = default;
    Impl(const Impl&) = delete;
    auto operator=(const Impl&) -> Impl& = delete;
    Impl(Impl&&) = delete;
    auto operator=(Impl&&) -> Impl& = delete;

    [[nodiscard]] static auto Create(std::shared_ptr<PluginRuntime> runtime, const wasmtime::Module& module, PluginHostOptions options)
        -> std::expected<std::unique_ptr<Impl>, HostInitError> {
        auto instance_pre = detail::RuntimeAccess::InstantiatePre(*runtime, module);
        if (!instance_pre.has_value()) {
            return std::unexpected(instance_pre.error());
        }

        auto inspected = detail::InspectModuleExports(module, options.entry_contract, runtime->Options().slot_memory_limit_bytes);
        if (!inspected.has_value()) {
            return std::unexpected(inspected.error());
        }

        auto engine = detail::RuntimeAccess::CloneEngine(*runtime);
        auto impl = std::make_unique<Impl>(std::move(runtime), std::move(engine), std::move(*instance_pre),
                                           inspected->memory_ceiling_bytes, std::move(inspected->entry_catalog), std::move(options));

        const auto deadline = detail::SaturatingDeadline(detail::SteadyClock::now(), impl->runtime_->Options().init_timeout);
        if (const auto init_res = impl->InitializeFirstSlot(deadline); !init_res.has_value()) {
            return std::unexpected(init_res.error());
        }
        return impl;
    }

    [[nodiscard]] auto AbiVersion() const noexcept -> std::int32_t { return abi_version_; }
    [[nodiscard]] auto Session() noexcept -> SessionState& { return session_; }
    [[nodiscard]] auto Session() const noexcept -> const SessionState& { return session_; }
    [[nodiscard]] auto Runtime() const noexcept -> const PluginRuntime& { return *runtime_; }
    [[nodiscard]] auto GuestMemorySize() -> std::size_t { return slot_.has_value() ? slot_->MemorySize() : 0U; }

    [[nodiscard]] auto WriteGuestMemory(std::uint32_t ptr, std::span<const std::byte> bytes) -> std::expected<void, PluginCallError> {
        if (gate_.IsInCall() || detail::HostServicesAccess::InCall(session_)) {
            return std::unexpected(MakeReentrantError());
        }
        if (!slot_.has_value()) {
            return std::unexpected(PluginCallError{
                .kind = PluginCallErrorKind::kMemoryOutOfBounds,
                .status = std::nullopt,
                .init_error = std::nullopt,
                .message = "guest exported memory unavailable",
            });
        }
        return slot_->WriteGuestMemory(ptr, bytes);
    }

    [[nodiscard]] auto GuestAlloc(std::uint32_t byte_size, std::uint32_t alignment) -> std::expected<std::uint32_t, PluginCallError> {
        const detail::GateGuard gate_guard{gate_, *runtime_};
        if (!gate_guard.Entered() || detail::HostServicesAccess::InCall(session_)) {
            return std::unexpected(MakeReentrantError());
        }
        const auto deadline = detail::SaturatingDeadline(detail::SteadyClock::now(), runtime_->Options().call_timeout);
        SlotOutcome<std::uint32_t> outcome{.result = 0U, .slot_broken = false};
        {
            const ServiceReentrancyGuard reentrancy_guard{session_};
            const auto slot = EnsureSlot(deadline);
            if (!slot.has_value()) {
                return std::unexpected(slot.error());
            }
            outcome = (*slot)->GuestAlloc(byte_size, alignment, deadline);
        }
        if (outcome.slot_broken) {
            slot_.reset();
        }
        return outcome.result;
    }

    [[nodiscard]] auto GuestDealloc(std::uint32_t ptr) -> std::expected<void, PluginCallError> {
        const detail::GateGuard gate_guard{gate_, *runtime_};
        if (!gate_guard.Entered() || detail::HostServicesAccess::InCall(session_)) {
            return std::unexpected(MakeReentrantError());
        }
        const auto deadline = detail::SaturatingDeadline(detail::SteadyClock::now(), runtime_->Options().call_timeout);
        SlotOutcome<void> outcome{.result = {}, .slot_broken = false};
        {
            const ServiceReentrancyGuard reentrancy_guard{session_};
            const auto slot = EnsureSlot(deadline);
            if (!slot.has_value()) {
                return std::unexpected(slot.error());
            }
            outcome = (*slot)->GuestDealloc(ptr, deadline);
        }
        if (outcome.slot_broken) {
            slot_.reset();
        }
        return outcome.result;
    }

    [[nodiscard]] auto Call(std::string_view entry, const ValueList& args, HostServices& services, const CallOptions& options)
        -> std::expected<Value, PluginCallError> {
        const detail::GateGuard gate_guard{gate_, *runtime_};
        if (!gate_guard.Entered() || detail::HostServicesAccess::InCall(services)) {
            return std::unexpected(MakeReentrantError());
        }
        const auto deadline = detail::ResolveCallDeadline(detail::SteadyClock::now(), runtime_->Options().call_timeout, options);
        SlotOutcome<Value> outcome{.result = Value::Null(), .slot_broken = false};
        {
            const ServiceReentrancyGuard reentrancy_guard{services};
            const auto entry_index = entry_catalog_.Find(entry);
            if (!entry_index.has_value()) {
                std::string message = std::format("entry '{}' is not authorized or exported by this module", entry);
                ClearServiceDiagnostic(services);
                return std::unexpected(PluginCallError{
                    .kind = PluginCallErrorKind::kUnsupportedEntry,
                    .status = std::nullopt,
                    .init_error = std::nullopt,
                    .message = std::move(message),
                });
            }
            const std::string_view canonical_entry = entry_catalog_.NameAt(*entry_index);
            ClearServiceDiagnostic(services);
            if (services.DeadlineExpired() || detail::SteadyClock::now() >= deadline) {
                return std::unexpected(PluginCallError{
                    .kind = PluginCallErrorKind::kTimeout,
                    .status = std::nullopt,
                    .init_error = std::nullopt,
                    .message = std::format("deadline expired before entry '{}'", canonical_entry),
                });
            }

            const auto slot = EnsureSlot(deadline);
            if (!slot.has_value()) {
                return std::unexpected(slot.error());
            }
            outcome = (*slot)->Call(*entry_index, canonical_entry, args, services, deadline);
        }
        if (outcome.slot_broken) {
            slot_.reset();
        }
        return std::move(outcome.result);
    }

    [[nodiscard]] auto CallRaw(std::string_view entry, GuestSlice args_slice, HostServices& services, const CallOptions& options)
        -> std::expected<Value, PluginCallError> {
        const detail::GateGuard gate_guard{gate_, *runtime_};
        if (!gate_guard.Entered() || detail::HostServicesAccess::InCall(services)) {
            return std::unexpected(MakeReentrantError());
        }
        const auto deadline = detail::ResolveCallDeadline(detail::SteadyClock::now(), runtime_->Options().call_timeout, options);
        SlotOutcome<Value> outcome{.result = Value::Null(), .slot_broken = false};
        {
            const ServiceReentrancyGuard reentrancy_guard{services};
            const auto entry_index = entry_catalog_.Find(entry);
            if (!entry_index.has_value()) {
                std::string message = std::format("entry '{}' is not authorized or exported by this module", entry);
                ClearServiceDiagnostic(services);
                return std::unexpected(PluginCallError{
                    .kind = PluginCallErrorKind::kUnsupportedEntry,
                    .status = std::nullopt,
                    .init_error = std::nullopt,
                    .message = std::move(message),
                });
            }
            const std::string_view canonical_entry = entry_catalog_.NameAt(*entry_index);
            ClearServiceDiagnostic(services);
            if (services.DeadlineExpired() || detail::SteadyClock::now() >= deadline) {
                return std::unexpected(PluginCallError{
                    .kind = PluginCallErrorKind::kTimeout,
                    .status = std::nullopt,
                    .init_error = std::nullopt,
                    .message = std::format("deadline expired before entry '{}'", canonical_entry),
                });
            }

            const auto slot = EnsureSlot(deadline);
            if (!slot.has_value()) {
                return std::unexpected(slot.error());
            }
            outcome = (*slot)->CallRaw(*entry_index, canonical_entry, args_slice, services, deadline);
        }
        if (outcome.slot_broken) {
            slot_.reset();
        }
        return std::move(outcome.result);
    }

   private:
    [[nodiscard]] auto InitializeFirstSlot(detail::SteadyClock::time_point deadline) -> std::expected<void, HostInitError> {
        const detail::GateGuard gate_guard{gate_, *runtime_};
        auto initial_slot = PluginSlot::Create(*runtime_, engine_, instance_pre_, memory_ceiling_bytes_, entry_catalog_, deadline);
        if (!initial_slot.has_value()) {
            return std::unexpected(initial_slot.error());
        }
        abi_version_ = initial_slot->AbiVersion();
        slot_.emplace(std::move(*initial_slot));
        return {};
    }

    [[nodiscard]] auto EnsureSlot(detail::SteadyClock::time_point deadline) -> std::expected<PluginSlot*, PluginCallError> {
        if (slot_.has_value()) {
            return &*slot_;
        }
        auto created = PluginSlot::Create(*runtime_, engine_, instance_pre_, memory_ceiling_bytes_, entry_catalog_, deadline);
        if (!created.has_value()) {
            HostInitError init_err = std::move(created.error());
            std::string message = std::format("plugin slot unavailable: {}", init_err.message);
            return std::unexpected(PluginCallError{
                .kind = PluginCallErrorKind::kSlotUnavailable,
                .status = std::nullopt,
                .init_error = std::move(init_err),
                .message = std::move(message),
            });
        }
        return &slot_.emplace(std::move(*created));
    }

    std::shared_ptr<PluginRuntime> runtime_;
    wasmtime::Engine engine_;
    detail::InstancePre instance_pre_;
    std::size_t memory_ceiling_bytes_ = 0U;
    detail::CompiledEntryCatalog entry_catalog_;
    detail::CallGate gate_;
    detail::GateRegistration gate_registration_;
    SessionState session_;
    std::optional<PluginSlot> slot_;
    std::int32_t abi_version_ = 0;
};

PluginHost::PluginHost(std::unique_ptr<Impl> impl) noexcept : impl_(std::move(impl)) {}
PluginHost::~PluginHost() = default;
PluginHost::PluginHost(PluginHost&&) noexcept = default;
auto PluginHost::operator=(PluginHost&&) noexcept -> PluginHost& = default;

auto PluginHost::FromFile(const std::filesystem::path& wasm_path, PluginHostOptions options) -> std::expected<PluginHost, HostInitError> {
    if (const auto contract_ok = detail::ValidateModuleContract(options.entry_contract); !contract_ok.has_value()) {
        return std::unexpected(contract_ok.error());
    }
    auto runtime = ResolveRuntime(options);
    if (!runtime.has_value()) {
        return std::unexpected(runtime.error());
    }
    auto bytes = detail::ReadWasmFileBytes(wasm_path, (*runtime)->Options().max_module_bytes);
    if (!bytes.has_value()) {
        return std::unexpected(bytes.error());
    }
    auto compiled = detail::RuntimeAccess::CompileBytes(**runtime, *bytes);
    if (!compiled.has_value()) {
        return std::unexpected(compiled.error());
    }
    auto impl = Impl::Create(std::move(*runtime), *compiled, std::move(options));
    if (!impl.has_value()) {
        return std::unexpected(impl.error());
    }
    return PluginHost{std::move(*impl)};
}

auto PluginHost::FromBytes(std::span<const std::byte> wasm_bytes, PluginHostOptions options) -> std::expected<PluginHost, HostInitError> {
    if (const auto contract_ok = detail::ValidateModuleContract(options.entry_contract); !contract_ok.has_value()) {
        return std::unexpected(contract_ok.error());
    }
    auto runtime = ResolveRuntime(options);
    if (!runtime.has_value()) {
        return std::unexpected(runtime.error());
    }
    auto compiled = detail::RuntimeAccess::CompileBytes(**runtime, wasm_bytes);
    if (!compiled.has_value()) {
        return std::unexpected(compiled.error());
    }
    auto impl = Impl::Create(std::move(*runtime), *compiled, std::move(options));
    if (!impl.has_value()) {
        return std::unexpected(impl.error());
    }
    return PluginHost{std::move(*impl)};
}

auto PluginHost::FromWat(std::string_view wat, PluginHostOptions options) -> std::expected<PluginHost, HostInitError> {
    if (const auto contract_ok = detail::ValidateModuleContract(options.entry_contract); !contract_ok.has_value()) {
        return std::unexpected(contract_ok.error());
    }
    auto runtime = ResolveRuntime(options);
    if (!runtime.has_value()) {
        return std::unexpected(runtime.error());
    }
    auto compiled = detail::RuntimeAccess::CompileWat(**runtime, wat);
    if (!compiled.has_value()) {
        return std::unexpected(compiled.error());
    }
    auto impl = Impl::Create(std::move(*runtime), *compiled, std::move(options));
    if (!impl.has_value()) {
        return std::unexpected(impl.error());
    }
    return PluginHost{std::move(*impl)};
}

auto PluginHost::AbiVersion() const noexcept -> std::int32_t { return impl_->AbiVersion(); }

auto PluginHost::GuestAlloc(std::uint32_t byte_size, std::uint32_t alignment) -> std::expected<std::uint32_t, PluginCallError> {
    return impl_->GuestAlloc(byte_size, alignment);
}

auto PluginHost::GuestDealloc(std::uint32_t ptr) -> std::expected<void, PluginCallError> { return impl_->GuestDealloc(ptr); }

auto PluginHost::WriteGuestMemory(std::uint32_t ptr, std::span<const std::byte> bytes) -> std::expected<void, PluginCallError> {
    return impl_->WriteGuestMemory(ptr, bytes);
}

auto PluginHost::GuestMemorySize() const -> std::size_t { return impl_->GuestMemorySize(); }

auto PluginHost::Call(std::string_view entry, const ValueList& args, CallOptions options) -> std::expected<Value, PluginCallError> {
    return impl_->Call(entry, args, impl_->Session(), options);
}

auto PluginHost::Call(std::string_view entry, const ValueList& args, HostServices& services, CallOptions options)
    -> std::expected<Value, PluginCallError> {
    return impl_->Call(entry, args, services, options);
}

auto PluginHost::CallRaw(std::string_view entry, std::uint32_t args_ptr, std::uint32_t args_len, CallOptions options)
    -> std::expected<Value, PluginCallError> {
    return impl_->CallRaw(entry, GuestSlice{.ptr = args_ptr, .len = args_len}, impl_->Session(), options);
}

auto PluginHost::CallRaw(std::string_view entry, std::uint32_t args_ptr, std::uint32_t args_len, HostServices& services,
                         CallOptions options) -> std::expected<Value, PluginCallError> {
    return impl_->CallRaw(entry, GuestSlice{.ptr = args_ptr, .len = args_len}, services, options);
}

auto PluginHost::Logs() const noexcept -> std::span<const HostLogRecord> { return impl_->Session().Logs(); }
auto PluginHost::LogBytes() const noexcept -> std::size_t { return impl_->Session().LogBytes(); }
auto PluginHost::DroppedLogCount() const noexcept -> std::size_t { return impl_->Session().DroppedLogCount(); }
auto PluginHost::ClearLogs() noexcept -> void { impl_->Session().ClearLogs(); }
auto PluginHost::StateEntryCount() const noexcept -> std::size_t { return impl_->Session().StateEntryCount(); }
auto PluginHost::StateBytes() const noexcept -> std::size_t { return impl_->Session().StateBytes(); }
auto PluginHost::SetClock(ClockFn clock) -> void { impl_->Session().SetClock(std::move(clock)); }
auto PluginHost::SetRandomU64(RandomU64Fn random_u64) -> void { impl_->Session().SetRandomU64(std::move(random_u64)); }
auto PluginHost::SetHooks(HostHooks hooks) -> void { impl_->Session().SetHooks(std::move(hooks)); }
auto PluginHost::ClearHooks() noexcept -> void { impl_->Session().ClearHooks(); }

auto PluginHost::SetStateRaw(std::string key, std::vector<std::byte> payload) -> void {
    impl_->Session().SetStateRaw(std::move(key), std::move(payload));
}

auto PluginHost::SetStateValue(std::string key, const Value& value) -> std::expected<void, WireError> {
    return impl_->Session().SetStateValue(std::move(key), value);
}

auto PluginHost::GetStateRaw(std::string_view key) const -> std::optional<std::span<const std::byte>> {
    return impl_->Session().GetStateRaw(key);
}

auto PluginHost::GetStateValue(std::string_view key) const -> std::expected<std::optional<Value>, WireError> {
    return impl_->Session().GetStateValue(key);
}

auto PluginHost::LastErrorDiagnostic() const noexcept -> const std::optional<std::string>& {
    return impl_->Session().LastErrorDiagnostic();
}

auto PluginHost::Session() noexcept -> SessionState& { return impl_->Session(); }
auto PluginHost::Session() const noexcept -> const SessionState& { return impl_->Session(); }
auto PluginHost::Runtime() const noexcept -> const PluginRuntime& { return impl_->Runtime(); }

class PluginWorker::Impl final {
   public:
    explicit Impl(std::shared_ptr<PluginRuntime> runtime)
        : runtime_(std::move(runtime)), engine_(detail::RuntimeAccess::CloneEngine(*runtime_)), registered_(RegisterSelf()) {}

    ~Impl() { Shutdown(); }

    Impl(const Impl&) = delete;
    auto operator=(const Impl&) -> Impl& = delete;
    Impl(Impl&&) = delete;
    auto operator=(Impl&&) -> Impl& = delete;

    auto Shutdown() noexcept -> void {
        if (registered_) {
            detail::RuntimeAccess::DeregisterWorker(*runtime_, &gate_, &ClearSlotsTrampoline, this);
            registered_ = false;
        }
    }

    [[nodiscard]] auto CachedSlotCount() const noexcept -> std::size_t { return cached_slot_count_.load(std::memory_order::acquire); }
    [[nodiscard]] auto Runtime() const noexcept -> const PluginRuntime& { return *runtime_; }

    [[nodiscard]] auto Call(CallTarget target, const ValueList& args, HostServices& services, const CallOptions& options)
        -> std::expected<Value, PluginCallError> {
        if (!gate_.AcquireForCall()) {
            return std::unexpected(MakeReentrantError("PluginWorker"));
        }
        detail::RuntimeAccess::OnGateEntered(*runtime_);

        CallExitScope exit_scope{*this, gate_, (snapshot_ != nullptr) ? snapshot_->version : 0ULL};
        if (detail::HostServicesAccess::InCall(services)) {
            return std::unexpected(MakeReentrantError("PluginWorker"));
        }

        const ServiceReentrancyGuard reentrancy_guard{services};
        exit_scope.SetSyncedVersion(ReconcileSnapshotLocked());
        return ExecuteCallLocked(target, args, services, options);
    }

   private:
    using LruList = std::list<std::string>;

    struct CachedSlot {
        std::shared_ptr<const detail::PublishedModule> module;
        PluginSlot slot;
        LruList::iterator lru_it;
    };

    class CallExitScope {
       public:
        CallExitScope(Impl& worker, detail::CallGate& gate, std::uint64_t initial_version) noexcept
            : worker_(worker), gate_(gate), synced_version_(initial_version) {}

        ~CallExitScope() noexcept {
            gate_.Leave();
            worker_.ReconcileAfterLeaveNoexcept(synced_version_);
        }

        auto SetSyncedVersion(std::uint64_t version) noexcept -> void { synced_version_ = version; }

        CallExitScope(const CallExitScope&) = delete;
        auto operator=(const CallExitScope&) -> CallExitScope& = delete;
        CallExitScope(CallExitScope&&) = delete;
        auto operator=(CallExitScope&&) -> CallExitScope& = delete;

       private:
        Impl& worker_;
        detail::CallGate& gate_;
        std::uint64_t synced_version_ = 0ULL;
    };

    using SlotMap = std::unordered_map<std::string, CachedSlot, detail::TransparentStringHash, std::equal_to<>>;

    [[nodiscard]] auto RegisterSelf() -> bool {
        detail::RuntimeAccess::RegisterWorker(*runtime_, detail::WorkerRegistrationTarget{
                                                             .gate = &gate_,
                                                             .sweep = &SweepTrampoline,
                                                             .sweep_ctx = this,
                                                         });
        return true;
    }

    static auto SweepTrampoline(void* ctx, const std::shared_ptr<const detail::ModuleTable>& new_table) noexcept -> void {
        static_cast<Impl*>(ctx)->SweepLocked(new_table);
    }

    static auto ClearSlotsTrampoline(void* ctx) noexcept -> void {
        auto* self = static_cast<Impl*>(ctx);
        self->slots_.clear();
        self->lru_order_.clear();
        self->cached_slot_count_.store(0U, std::memory_order::release);
    }

    auto EraseSlotLocked(SlotMap::iterator it) noexcept -> SlotMap::iterator {
        lru_order_.erase(it->second.lru_it);
        auto next = slots_.erase(it);
        cached_slot_count_.store(slots_.size(), std::memory_order::release);
        return next;
    }

    auto EvictLruIfFullLocked() noexcept -> void {
        const std::size_t cap = runtime_->Options().max_slots_per_worker;
        if (cap == 0U) {
            return;
        }
        while (slots_.size() >= cap && !lru_order_.empty()) {
            const std::string& victim = lru_order_.back();
            if (const auto it = slots_.find(victim); it != slots_.end()) {
                EraseSlotLocked(it);
            } else {
                lru_order_.pop_back();
            }
        }
    }

    auto SweepLocked(std::shared_ptr<const detail::ModuleTable> new_table) noexcept -> void {
        for (auto it = slots_.begin(); it != slots_.end();) {
            const auto found = new_table->modules.find(it->first);
            if (found == new_table->modules.end() || found->second != it->second.module) {
                it = EraseSlotLocked(it);
            } else {
                ++it;
            }
        }
        snapshot_ = std::move(new_table);
    }

    [[nodiscard]] auto ReconcileSnapshotLocked() noexcept -> std::uint64_t {
        const std::uint64_t current_version = detail::RuntimeAccess::TableVersionSeqCst(*runtime_);
        if (snapshot_ != nullptr && snapshot_->version == current_version) {
            return current_version;
        }
        auto latest = detail::RuntimeAccess::SnapshotTable(*runtime_);
        SweepLocked(std::move(latest));
        return snapshot_->version;
    }

    auto ReconcileAfterLeaveNoexcept(std::uint64_t synced_version) noexcept -> void {
        while (detail::RuntimeAccess::TableVersionSeqCst(*runtime_) != synced_version) {
            if (!gate_.AcquireForReclaimWait()) {
                return;
            }
            const detail::ReclaimGuard reclaim_guard{gate_};
            synced_version = ReconcileSnapshotLocked();
        }
    }

    [[nodiscard]] auto ExecuteCallLocked(CallTarget target, const ValueList& args, HostServices& services, const CallOptions& options)
        -> std::expected<Value, PluginCallError> {
        auto slot_it = slots_.find(target.module);
        const auto mod_it = (slot_it == slots_.end()) ? snapshot_->modules.find(target.module) : snapshot_->modules.end();
        if (slot_it == slots_.end() && mod_it == snapshot_->modules.end()) {
            std::string message = std::format("module '{}' is not published in runtime", target.module);
            ClearServiceDiagnostic(services);
            return std::unexpected(PluginCallError{
                .kind = PluginCallErrorKind::kModuleNotFound,
                .status = std::nullopt,
                .init_error = std::nullopt,
                .message = std::move(message),
            });
        }

        const auto& published = (slot_it != slots_.end()) ? slot_it->second.module : mod_it->second;
        const auto& artifact = *published->artifact;
        const auto entry_index = artifact.entry_catalog.Find(target.entry);
        if (!entry_index.has_value()) {
            std::string message = std::format("entry '{}' is not authorized or exported by module '{}'", target.entry, target.module);
            ClearServiceDiagnostic(services);
            return std::unexpected(PluginCallError{
                .kind = PluginCallErrorKind::kUnsupportedEntry,
                .status = std::nullopt,
                .init_error = std::nullopt,
                .message = std::move(message),
            });
        }

        const std::string_view canonical_entry = artifact.entry_catalog.NameAt(*entry_index);
        ClearServiceDiagnostic(services);
        const auto deadline = detail::ResolveCallDeadline(detail::SteadyClock::now(), runtime_->Options().call_timeout, options);

        // Pre-crossing deadline check runs before LRU eviction, slot creation, or scratch allocation
        // so an already-expired request never evicts a healthy cached slot.
        if (services.DeadlineExpired() || detail::SteadyClock::now() >= deadline) {
            return std::unexpected(PluginCallError{
                .kind = PluginCallErrorKind::kTimeout,
                .status = std::nullopt,
                .init_error = std::nullopt,
                .message = std::format("deadline expired before entry '{}'", canonical_entry),
            });
        }

        if (slot_it == slots_.end()) {
            EvictLruIfFullLocked();
            auto created = PluginSlot::Create(*runtime_, engine_, artifact.instance_pre, artifact.memory_ceiling_bytes,
                                              artifact.entry_catalog, deadline);
            if (!created.has_value()) {
                HostInitError init_err = std::move(created.error());
                std::string message = std::format("plugin slot unavailable: {}", init_err.message);
                return std::unexpected(PluginCallError{
                    .kind = PluginCallErrorKind::kSlotUnavailable,
                    .status = std::nullopt,
                    .init_error = std::move(init_err),
                    .message = std::move(message),
                });
            }
            lru_order_.push_front(mod_it->first);
            auto [inserted_it, inserted] = slots_.emplace(
                mod_it->first, CachedSlot{.module = published, .slot = std::move(*created), .lru_it = lru_order_.begin()});
            static_cast<void>(inserted);
            cached_slot_count_.store(slots_.size(), std::memory_order::release);
            slot_it = inserted_it;
        } else {
            lru_order_.splice(lru_order_.begin(), lru_order_, slot_it->second.lru_it);
        }

        auto outcome = slot_it->second.slot.Call(*entry_index, canonical_entry, args, services, deadline);
        if (outcome.slot_broken) {
            EraseSlotLocked(slot_it);
        }
        return std::move(outcome.result);
    }

    std::shared_ptr<PluginRuntime> runtime_;
    wasmtime::Engine engine_;
    std::shared_ptr<const detail::ModuleTable> snapshot_;
    SlotMap slots_;
    LruList lru_order_;
    std::atomic<std::size_t> cached_slot_count_{0U};
    detail::CallGate gate_;
    bool registered_ = false;
};

PluginWorker::PluginWorker(std::unique_ptr<Impl> impl) noexcept : impl_(std::move(impl)) {}

PluginWorker::~PluginWorker() {
    if (impl_ != nullptr) {
        impl_->Shutdown();
    }
}

PluginWorker::PluginWorker(PluginWorker&&) noexcept = default;

auto PluginWorker::operator=(PluginWorker&& other) noexcept -> PluginWorker& {
    if (this != &other) {
        if (impl_ != nullptr) {
            impl_->Shutdown();
        }
        impl_ = std::move(other.impl_);
    }
    return *this;
}

auto PluginWorker::Create(std::shared_ptr<PluginRuntime> runtime) -> std::expected<PluginWorker, HostInitError> {
    if (runtime == nullptr) {
        return std::unexpected(HostInitError{
            .kind = HostInitErrorKind::kInvalidOptions,
            .message = "PluginWorker requires a non-null PluginRuntime",
        });
    }
    return PluginWorker{std::make_unique<Impl>(std::move(runtime))};
}

auto PluginWorker::Call(CallTarget target, const ValueList& args, HostServices& services, CallOptions options)
    -> std::expected<Value, PluginCallError> {
    return impl_->Call(target, args, services, options);
}

auto PluginWorker::CachedSlotCount() const noexcept -> std::size_t { return impl_->CachedSlotCount(); }
auto PluginWorker::Runtime() const noexcept -> const PluginRuntime& { return impl_->Runtime(); }

auto ToString(HostInitErrorKind kind) noexcept -> std::string_view {
    switch (kind) {
        case HostInitErrorKind::kInvalidOptions:
            return "invalid options";
        case HostInitErrorKind::kEngineError:
            return "engine creation error";
        case HostInitErrorKind::kFileReadError:
            return "file read error";
        case HostInitErrorKind::kModuleTooLarge:
            return "module exceeds size limit";
        case HostInitErrorKind::kInvalidModuleName:
            return "invalid module name";
        case HostInitErrorKind::kRegistryFull:
            return "module registry full";
        case HostInitErrorKind::kCompileError:
            return "module compile error";
        case HostInitErrorKind::kLinkError:
            return "linker error";
        case HostInitErrorKind::kBudgetExhausted:
            return "memory budget exhausted";
        case HostInitErrorKind::kInstantiateError:
            return "instantiation error";
        case HostInitErrorKind::kMissingExport:
            return "missing required export";
        case HostInitErrorKind::kInvalidExportSignature:
            return "invalid export signature";
        case HostInitErrorKind::kInitializeTrap:
            return "initialization trap";
        case HostInitErrorKind::kAbiVersionMismatch:
            return "ABI version mismatch";
        case HostInitErrorKind::kTimeout:
            return "initialization timeout";
    }
    return "unknown host init error";
}

auto ToString(PluginCallErrorKind kind) noexcept -> std::string_view {
    switch (kind) {
        case PluginCallErrorKind::kReentrantCall:
            return "reentrant guest call";
        case PluginCallErrorKind::kModuleNotFound:
            return "module not found";
        case PluginCallErrorKind::kUnsupportedEntry:
            return "unsupported entry";
        case PluginCallErrorKind::kEncodeArgsError:
            return "argument encode error";
        case PluginCallErrorKind::kAllocationFailed:
            return "guest allocation failed";
        case PluginCallErrorKind::kMemoryOutOfBounds:
            return "guest memory out of bounds";
        case PluginCallErrorKind::kTrap:
            return "WASM trap";
        case PluginCallErrorKind::kTimeout:
            return "execution timeout";
        case PluginCallErrorKind::kSlotUnavailable:
            return "plugin slot unavailable";
        case PluginCallErrorKind::kInvalidStatusCode:
            return "invalid plugin status code";
        case PluginCallErrorKind::kGuestError:
            return "guest error";
        case PluginCallErrorKind::kInvalidResultChannel:
            return "invalid result channel";
        case PluginCallErrorKind::kDecodeResultError:
            return "result decode error";
    }
    return "unknown plugin call error";
}

auto ToString(ModuleHealth health) noexcept -> std::string_view {
    switch (health) {
        case ModuleHealth::kOk:
            return "ok";
        case ModuleHealth::kFailed:
            return "failed";
    }
    return "unknown";
}

}  // namespace aerospike::wasm
