#include "mod_wasm_runtime.h"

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
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "plugin_abi.h"
#include "plugin_host.h"
#include "wire_value.h"

struct mod_wasm_runtime {
    std::uint64_t id = 0ULL;
    std::shared_ptr<aerospike::wasm::PluginRuntime> runtime;

    [[nodiscard]] auto MutableRuntime() noexcept -> aerospike::wasm::PluginRuntime* { return runtime.get(); }
    [[nodiscard]] auto ConstRuntime() const noexcept -> const aerospike::wasm::PluginRuntime* { return runtime.get(); }
};

// Lightweight 16-byte handle: top-level handles own a Value via unique_ptr; stack-allocated
// read-only views passed to C callbacks borrow via `borrowed` with zero heap allocation and zero casts.
struct mod_wasm_val {
    std::unique_ptr<aerospike::wasm::Value> owned;
    const aerospike::wasm::Value* borrowed = nullptr;

    [[nodiscard]] auto Get() const noexcept -> const aerospike::wasm::Value* {
        return (owned != nullptr) ? owned.get() : borrowed;
    }
};

namespace {

using aerospike::wasm::CallOptions;
using aerospike::wasm::CallTarget;
using aerospike::wasm::HostError;
using aerospike::wasm::HostErrorFromWireCode;
using aerospike::wasm::HostInitErrorKind;
using aerospike::wasm::HostServices;
using aerospike::wasm::kRecordDigestBytes;
using aerospike::wasm::LogLevel;
using aerospike::wasm::ModuleContract;
using aerospike::wasm::ModuleHealth;
using aerospike::wasm::PluginCallError;
using aerospike::wasm::PluginCallErrorKind;
using aerospike::wasm::PluginRuntime;
using aerospike::wasm::PluginRuntimeOptions;
using aerospike::wasm::PluginWorker;
using aerospike::wasm::RecordServices;
using aerospike::wasm::StreamItem;
using aerospike::wasm::StreamScope;
using aerospike::wasm::StreamScopeFromWireCode;
using aerospike::wasm::StreamServices;
using aerospike::wasm::ToWireCode;
using aerospike::wasm::Value;
using aerospike::wasm::ValueList;
using aerospike::wasm::ValueMap;

constexpr std::size_t kSetNameStackCapacity = 256U;

struct ThreadWorkerSlot {
    std::uint64_t runtime_id = 0ULL;
    std::optional<PluginWorker> worker;
    bool in_call = false;
    bool deferred_cleanup = false;
};

class ThreadCallGuard {
   public:
    explicit ThreadCallGuard(ThreadWorkerSlot& slot) noexcept : slot_(slot) { slot_.in_call = true; }

    ~ThreadCallGuard() noexcept {
        slot_.in_call = false;
        if (slot_.deferred_cleanup) {
            slot_.deferred_cleanup = false;
            slot_.worker.reset();
            slot_.runtime_id = 0ULL;
        }
    }

    ThreadCallGuard(const ThreadCallGuard&) = delete;
    auto operator=(const ThreadCallGuard&) -> ThreadCallGuard& = delete;
    ThreadCallGuard(ThreadCallGuard&&) = delete;
    auto operator=(ThreadCallGuard&&) -> ThreadCallGuard& = delete;

   private:
    ThreadWorkerSlot& slot_;
};

auto NextRuntimeId() noexcept -> std::uint64_t {
    static std::atomic<std::uint64_t> next_id{0ULL};
    return next_id.fetch_add(1ULL, std::memory_order::relaxed) + 1ULL;
}

auto ThreadWorker() noexcept -> ThreadWorkerSlot& {
    thread_local ThreadWorkerSlot slot;
    return slot;
}

auto SwallowCapiBoundaryException() noexcept -> void {}

auto WriteErrorBuf(char* err_buf, std::size_t err_buf_sz, std::string_view message) noexcept -> void {
    if (err_buf == nullptr || err_buf_sz == 0U) {
        return;
    }
    const std::size_t copy_len = std::min(message.size(), err_buf_sz - 1U);
    if (copy_len > 0U) {
        std::memcpy(err_buf, message.data(), copy_len);
    }
    std::span<char>{err_buf, err_buf_sz}.subspan(copy_len, 1U).front() = '\0';
}

[[nodiscard]] auto MapCStatusToHostError(std::int32_t rc) noexcept -> HostError {
    if (rc >= 0) {
        return HostError::kInternal;
    }
    const HostError err = HostErrorFromWireCode(rc);
    if (err == HostError::kRetryLimitExceeded || err == HostError::kInvalidResponse) {
        return HostError::kInternal;
    }
    return err;
}

[[nodiscard]] auto MapCallErrorToCStatus(const PluginCallError& err) noexcept -> std::int32_t {
    if (err.kind == PluginCallErrorKind::kTimeout) {
        return MOD_WASM_CALL_TIMEOUT;
    }
    if (err.kind == PluginCallErrorKind::kSlotUnavailable && err.init_error.has_value() &&
        err.init_error->kind == HostInitErrorKind::kTimeout) {
        return MOD_WASM_CALL_TIMEOUT;
    }
    return MOD_WASM_CALL_EXEC_ERROR;
}

[[nodiscard]] auto MakeValBox(Value val) noexcept -> mod_wasm_val_t* {
    try {
        auto owned = std::make_unique<Value>(std::move(val));
        return std::make_unique<mod_wasm_val>(mod_wasm_val{.owned = std::move(owned), .borrowed = nullptr}).release();
    } catch (...) {
        return nullptr;
    }
}

[[nodiscard]] auto TakeValBox(mod_wasm_val_t* raw) noexcept -> std::unique_ptr<mod_wasm_val> { return std::unique_ptr<mod_wasm_val>{raw}; }

class CRecordBridge final : public HostServices, public RecordServices {
   public:
    CRecordBridge(const mod_wasm_record_ops_t* ops, void* ctx) noexcept : ops_(ops), ctx_(ctx) {}

    auto Log(LogLevel level, std::string_view message) -> void override {
        if (ops_ != nullptr && ops_->log != nullptr) {
            ops_->log(ctx_, ToWireCode(level), message.data(), message.size());
        }
    }

    [[nodiscard]] auto NowMs() -> std::int64_t override {
        if (ops_ != nullptr && ops_->now_ms != nullptr) {
            return ops_->now_ms(ctx_);
        }
        return HostServices::NowMs();
    }

    [[nodiscard]] auto Record() noexcept -> RecordServices* override { return this; }

    [[nodiscard]] auto DeadlineExpired() const noexcept -> bool override {
        if (ops_ == nullptr || ops_->is_timed_out == nullptr) {
            return false;
        }
        try {
            return ops_->is_timed_out(ctx_);
        } catch (...) {
            // Fail closed if a C++ callback throws inside a noexcept hook.
            return true;
        }
    }

    [[nodiscard]] auto GetBin(std::string_view bin_name) -> std::expected<Value, HostError> override {
        if (ops_ == nullptr || ops_->rec_get_bin == nullptr) {
            return std::unexpected(HostError::kUnsupported);
        }
        std::unique_ptr<mod_wasm_val> owned;
        const std::int32_t rc = ops_->rec_get_bin(ctx_, bin_name.data(), bin_name.size(), std::out_ptr(owned));
        if (rc != MOD_WASM_HOST_OK) {
            return std::unexpected(MapCStatusToHostError(rc));
        }
        if (owned == nullptr || owned->owned == nullptr) {
            return std::unexpected(HostError::kInternal);
        }
        return std::move(*owned->owned);
    }

    [[nodiscard]] auto SetBin(std::string_view bin_name, const Value& value) -> std::expected<void, HostError> override {
        if (ops_ == nullptr || ops_->rec_set_bin == nullptr) {
            return std::unexpected(HostError::kUnsupported);
        }
        const mod_wasm_val view{.owned = nullptr, .borrowed = &value};
        const std::int32_t rc = ops_->rec_set_bin(ctx_, bin_name.data(), bin_name.size(), &view);
        if (rc != MOD_WASM_HOST_OK) {
            return std::unexpected(MapCStatusToHostError(rc));
        }
        return {};
    }

    [[nodiscard]] auto RemoveBin(std::string_view bin_name) -> std::expected<void, HostError> override {
        if (ops_ == nullptr || ops_->rec_remove_bin == nullptr) {
            return std::unexpected(HostError::kUnsupported);
        }
        const std::int32_t rc = ops_->rec_remove_bin(ctx_, bin_name.data(), bin_name.size());
        if (rc != MOD_WASM_HOST_OK) {
            return std::unexpected(MapCStatusToHostError(rc));
        }
        return {};
    }

    [[nodiscard]] auto NumBins() -> std::expected<std::uint16_t, HostError> override {
        if (ops_ == nullptr || ops_->rec_num_bins == nullptr) {
            return std::unexpected(HostError::kUnsupported);
        }
        std::uint16_t count = 0U;
        const std::int32_t rc = ops_->rec_num_bins(ctx_, &count);
        if (rc != MOD_WASM_HOST_OK) {
            return std::unexpected(MapCStatusToHostError(rc));
        }
        return count;
    }

    [[nodiscard]] auto BinNames() -> std::expected<std::vector<std::string>, HostError> override {
        if (ops_ == nullptr || ops_->rec_bin_names == nullptr) {
            return std::unexpected(HostError::kUnsupported);
        }
        mod_wasm_val list_box{.owned = std::make_unique<Value>(Value::List(ValueList{})), .borrowed = nullptr};
        const std::int32_t rc = ops_->rec_bin_names(ctx_, &list_box);
        if (rc != MOD_WASM_HOST_OK) {
            return std::unexpected(MapCStatusToHostError(rc));
        }
        const ValueList* list = list_box.owned->AsList();
        if (list == nullptr) {
            return std::unexpected(HostError::kInternal);
        }
        std::vector<std::string> names;
        names.reserve(list->Size());
        for (const Value& item : list->Items()) {
            const std::string* text = item.AsString();
            if (text == nullptr) {
                return std::unexpected(HostError::kInternal);
            }
            names.push_back(*text);
        }
        return names;
    }

    [[nodiscard]] auto Key() -> std::expected<Value, HostError> override {
        if (ops_ == nullptr || ops_->rec_key == nullptr) {
            return std::unexpected(HostError::kUnsupported);
        }
        std::unique_ptr<mod_wasm_val> owned;
        const std::int32_t rc = ops_->rec_key(ctx_, std::out_ptr(owned));
        if (rc != MOD_WASM_HOST_OK) {
            return std::unexpected(MapCStatusToHostError(rc));
        }
        if (owned == nullptr || owned->owned == nullptr) {
            return std::unexpected(HostError::kInternal);
        }
        return std::move(*owned->owned);
    }

    [[nodiscard]] auto Digest() -> std::expected<std::array<std::byte, kRecordDigestBytes>, HostError> override {
        if (ops_ == nullptr || ops_->rec_digest == nullptr) {
            return std::unexpected(HostError::kUnsupported);
        }
        std::array<std::uint8_t, kRecordDigestBytes> raw{};
        const std::int32_t rc = ops_->rec_digest(ctx_, raw.data(), raw.size());
        if (rc != MOD_WASM_HOST_OK) {
            return std::unexpected(MapCStatusToHostError(rc));
        }
        std::array<std::byte, kRecordDigestBytes> digest{};
        std::memcpy(digest.data(), raw.data(), kRecordDigestBytes);
        return digest;
    }

    [[nodiscard]] auto SetName() -> std::expected<std::string, HostError> override {
        if (ops_ == nullptr || ops_->rec_setname == nullptr) {
            return std::unexpected(HostError::kUnsupported);
        }
        std::array<char, kSetNameStackCapacity> buf{};
        std::size_t out_len = 0U;
        const std::int32_t rc = ops_->rec_setname(ctx_, buf.data(), buf.size(), &out_len);
        if (rc != MOD_WASM_HOST_OK) {
            return std::unexpected(MapCStatusToHostError(rc));
        }
        if (out_len > buf.size()) {
            return std::unexpected(HostError::kTooLarge);
        }
        return std::string{buf.data(), out_len};
    }

    [[nodiscard]] auto Gen() -> std::expected<std::uint16_t, HostError> override {
        if (ops_ == nullptr || ops_->rec_gen == nullptr) {
            return std::unexpected(HostError::kUnsupported);
        }
        std::uint16_t gen = 0U;
        const std::int32_t rc = ops_->rec_gen(ctx_, &gen);
        if (rc != MOD_WASM_HOST_OK) {
            return std::unexpected(MapCStatusToHostError(rc));
        }
        return gen;
    }

    [[nodiscard]] auto Ttl() -> std::expected<std::uint32_t, HostError> override {
        if (ops_ == nullptr || ops_->rec_ttl == nullptr) {
            return std::unexpected(HostError::kUnsupported);
        }
        std::uint32_t ttl = 0U;
        const std::int32_t rc = ops_->rec_ttl(ctx_, &ttl);
        if (rc != MOD_WASM_HOST_OK) {
            return std::unexpected(MapCStatusToHostError(rc));
        }
        return ttl;
    }

    [[nodiscard]] auto SetTtl(std::uint32_t ttl) -> std::expected<void, HostError> override {
        if (ops_ == nullptr || ops_->rec_set_ttl == nullptr) {
            return std::unexpected(HostError::kUnsupported);
        }
        const std::int32_t rc = ops_->rec_set_ttl(ctx_, ttl);
        if (rc != MOD_WASM_HOST_OK) {
            return std::unexpected(MapCStatusToHostError(rc));
        }
        return {};
    }

    [[nodiscard]] auto DropKey() -> std::expected<void, HostError> override {
        if (ops_ == nullptr || ops_->rec_drop_key == nullptr) {
            return std::unexpected(HostError::kUnsupported);
        }
        const std::int32_t rc = ops_->rec_drop_key(ctx_);
        if (rc != MOD_WASM_HOST_OK) {
            return std::unexpected(MapCStatusToHostError(rc));
        }
        return {};
    }

    [[nodiscard]] auto LastUpdateTimeMs() -> std::expected<std::uint64_t, HostError> override {
        if (ops_ == nullptr || ops_->rec_last_update_time == nullptr) {
            return std::unexpected(HostError::kUnsupported);
        }
        std::uint64_t lut = 0ULL;
        const std::int32_t rc = ops_->rec_last_update_time(ctx_, &lut);
        if (rc != MOD_WASM_HOST_OK) {
            return std::unexpected(MapCStatusToHostError(rc));
        }
        return lut;
    }

    [[nodiscard]] auto Size() -> std::expected<std::uint32_t, HostError> override {
        if (ops_ == nullptr || ops_->rec_size == nullptr) {
            return std::unexpected(HostError::kUnsupported);
        }
        std::uint32_t sz = 0U;
        const std::int32_t rc = ops_->rec_size(ctx_, &sz);
        if (rc != MOD_WASM_HOST_OK) {
            return std::unexpected(MapCStatusToHostError(rc));
        }
        return sz;
    }

    [[nodiscard]] auto Create() -> std::expected<void, HostError> override {
        if (ops_ == nullptr || ops_->aerospike_create == nullptr) {
            return std::unexpected(HostError::kUnsupported);
        }
        const std::int32_t rc = ops_->aerospike_create(ctx_);
        if (rc != MOD_WASM_HOST_OK) {
            return std::unexpected(MapCStatusToHostError(rc));
        }
        return {};
    }

    [[nodiscard]] auto Update() -> std::expected<void, HostError> override {
        if (ops_ == nullptr || ops_->aerospike_update == nullptr) {
            return std::unexpected(HostError::kUnsupported);
        }
        const std::int32_t rc = ops_->aerospike_update(ctx_);
        if (rc != MOD_WASM_HOST_OK) {
            return std::unexpected(MapCStatusToHostError(rc));
        }
        return {};
    }

    [[nodiscard]] auto Exists() -> std::expected<bool, HostError> override {
        if (ops_ == nullptr || ops_->aerospike_exists == nullptr) {
            return std::unexpected(HostError::kUnsupported);
        }
        bool exists = false;
        const std::int32_t rc = ops_->aerospike_exists(ctx_, &exists);
        if (rc != MOD_WASM_HOST_OK) {
            return std::unexpected(MapCStatusToHostError(rc));
        }
        return exists;
    }

    [[nodiscard]] auto Remove() -> std::expected<void, HostError> override {
        if (ops_ == nullptr || ops_->aerospike_remove == nullptr) {
            return std::unexpected(HostError::kUnsupported);
        }
        const std::int32_t rc = ops_->aerospike_remove(ctx_);
        if (rc != MOD_WASM_HOST_OK) {
            return std::unexpected(MapCStatusToHostError(rc));
        }
        return {};
    }

   private:
    const mod_wasm_record_ops_t* ops_ = nullptr;
    void* ctx_ = nullptr;
};

class CStreamBridge final : public HostServices, public StreamServices {
   public:
    CStreamBridge(StreamScope scope, const mod_wasm_stream_ops_t* stream_ops, const mod_wasm_record_ops_t* record_ops, void* ctx) noexcept
        : scope_(scope), stream_ops_(stream_ops), ctx_(ctx) {
        if (record_ops != nullptr) {
            record_bridge_.emplace(record_ops, ctx);
        }
    }

    auto Log(LogLevel level, std::string_view message) -> void override {
        if (stream_ops_ != nullptr && stream_ops_->log != nullptr) {
            stream_ops_->log(ctx_, ToWireCode(level), message.data(), message.size());
        }
    }

    [[nodiscard]] auto NowMs() -> std::int64_t override {
        if (stream_ops_ != nullptr && stream_ops_->now_ms != nullptr) {
            return stream_ops_->now_ms(ctx_);
        }
        return HostServices::NowMs();
    }

    [[nodiscard]] auto Record() noexcept -> RecordServices* override { return record_bridge_.has_value() ? &*record_bridge_ : nullptr; }

    [[nodiscard]] auto Stream() noexcept -> StreamServices* override { return this; }

    [[nodiscard]] auto DeadlineExpired() const noexcept -> bool override {
        if (stream_ops_ == nullptr || stream_ops_->is_timed_out == nullptr) {
            return false;
        }
        try {
            return stream_ops_->is_timed_out(ctx_);
        } catch (...) {
            // Fail closed if a C++ callback throws inside a noexcept hook.
            return true;
        }
    }

    [[nodiscard]] auto Scope() const noexcept -> StreamScope override { return scope_; }

    [[nodiscard]] auto Read() -> std::expected<StreamItem, HostError> override {
        if (stream_ops_ == nullptr || stream_ops_->stream_read == nullptr) {
            return std::unexpected(HostError::kUnsupported);
        }
        std::int32_t raw_kind = -1;
        std::unique_ptr<mod_wasm_val> owned;
        const std::int32_t rc = stream_ops_->stream_read(ctx_, &raw_kind, std::out_ptr(owned));
        if (rc != MOD_WASM_HOST_OK) {
            return std::unexpected(MapCStatusToHostError(rc));
        }
        switch (raw_kind) {
            case MOD_WASM_STREAM_ITEM_END:
                return StreamItem::End();
            case MOD_WASM_STREAM_ITEM_RECORD:
                if (!record_bridge_.has_value()) {
                    return std::unexpected(HostError::kInternal);
                }
                return StreamItem::Record();
            case MOD_WASM_STREAM_ITEM_VALUE:
                if (owned == nullptr || owned->owned == nullptr) {
                    return std::unexpected(HostError::kInternal);
                }
                return StreamItem::FromValue(std::move(*owned->owned));
            default:
                return std::unexpected(HostError::kInternal);
        }
    }

    [[nodiscard]] auto Write(const Value& value) -> std::expected<void, HostError> override {
        if (stream_ops_ == nullptr || stream_ops_->stream_write == nullptr) {
            return std::unexpected(HostError::kUnsupported);
        }
        const mod_wasm_val view{.owned = nullptr, .borrowed = &value};
        const std::int32_t rc = stream_ops_->stream_write(ctx_, &view);
        if (rc != MOD_WASM_HOST_OK) {
            return std::unexpected(MapCStatusToHostError(rc));
        }
        return {};
    }

   private:
    StreamScope scope_ = StreamScope::kServer;
    const mod_wasm_stream_ops_t* stream_ops_ = nullptr;
    void* ctx_ = nullptr;
    std::optional<CRecordBridge> record_bridge_;
};

struct WorkerCallRequest {
    mod_wasm_runtime_t* rt = nullptr;
    const char* module_name = nullptr;
    const char* func_name = nullptr;
    const mod_wasm_val_t* args_list = nullptr;
    std::int64_t timeout_ns = 0;
    mod_wasm_val_t** out_result = nullptr;
    char* err_buf = nullptr;
    std::size_t err_buf_sz = 0U;
};

[[nodiscard]] auto ExecuteWorkerCall(const WorkerCallRequest& req, HostServices& bridge) noexcept -> std::int32_t {
    if (req.timeout_ns < 0) {
        WriteErrorBuf(req.err_buf, req.err_buf_sz, "transaction deadline already expired");
        return MOD_WASM_CALL_TIMEOUT;
    }

    try {
        const ValueList empty_args;
        const ValueList* args = &empty_args;
        if (req.args_list != nullptr) {
            const Value* v = req.args_list->Get();
            args = (v != nullptr) ? v->AsList() : nullptr;
            if (args == nullptr) {
                WriteErrorBuf(req.err_buf, req.err_buf_sz, "args_list must be a list value");
                return MOD_WASM_CALL_INVALID_ARG;
            }
        }

        auto& slot = ThreadWorker();
        if (slot.in_call) {
            WriteErrorBuf(req.err_buf, req.err_buf_sz, "reentrant call into mod_wasm on active worker thread");
            return MOD_WASM_CALL_EXEC_ERROR;
        }
        if (slot.runtime_id != req.rt->id || !slot.worker.has_value()) {
            slot.worker.reset();
            slot.runtime_id = 0ULL;
            auto created = PluginWorker::Create(req.rt->runtime);
            if (!created.has_value()) {
                WriteErrorBuf(req.err_buf, req.err_buf_sz, created.error().message);
                return MOD_WASM_CALL_EXEC_ERROR;
            }
            slot.worker.emplace(std::move(*created));
            slot.runtime_id = req.rt->id;
        }

        const ThreadCallGuard call_guard{slot};
        CallOptions call_opts{};
        if (req.timeout_ns > 0) {
            call_opts.timeout = std::chrono::nanoseconds{req.timeout_ns};
        }

        auto call_res = slot.worker->Call(CallTarget{.module = req.module_name, .entry = req.func_name}, *args, bridge, call_opts);
        if (!call_res.has_value()) {
            WriteErrorBuf(req.err_buf, req.err_buf_sz, call_res.error().message);
            return MapCallErrorToCStatus(call_res.error());
        }

        if (req.out_result != nullptr) {
            mod_wasm_val_t* boxed = MakeValBox(std::move(*call_res));
            if (boxed == nullptr) {
                WriteErrorBuf(req.err_buf, req.err_buf_sz, "failed to allocate result value");
                return MOD_WASM_CALL_EXEC_ERROR;
            }
            *req.out_result = boxed;
        }
        return MOD_WASM_CALL_OK;
    } catch (const std::exception& ex) {
        WriteErrorBuf(req.err_buf, req.err_buf_sz, ex.what());
        return MOD_WASM_CALL_EXEC_ERROR;
    } catch (...) {
        WriteErrorBuf(req.err_buf, req.err_buf_sz, "unknown error executing WASM UDF");
        return MOD_WASM_CALL_EXEC_ERROR;
    }
}

[[nodiscard]] auto ToRuntimeOptions(const mod_wasm_config_t& cfg) noexcept -> PluginRuntimeOptions {
    PluginRuntimeOptions opts{};
    opts.tick = std::chrono::nanoseconds{cfg.tick_ns};
    opts.init_timeout = std::chrono::nanoseconds{cfg.init_timeout_ns};
    opts.call_timeout = std::chrono::nanoseconds{cfg.call_timeout_ns};
    opts.ticker_idle_ticks = cfg.ticker_idle_ticks;
    opts.slot_memory_limit_bytes = cfg.slot_memory_limit_bytes;
    opts.memory_guard_size_bytes = cfg.memory_guard_size_bytes;
    opts.memory_budget_bytes = cfg.memory_budget_bytes;
    opts.max_module_bytes = cfg.max_module_bytes;
    opts.max_modules = cfg.max_modules;
    opts.max_slots_per_worker = cfg.max_slots_per_worker;
    opts.max_concurrent_probes = cfg.max_concurrent_probes;
    return opts;
}

}  // namespace

extern "C" {

void mod_wasm_config_default(mod_wasm_config_t* out) {
    if (out == nullptr) {
        return;
    }
    const PluginRuntimeOptions defaults{};
    out->tick_ns = static_cast<std::uint64_t>(defaults.tick.count());
    out->init_timeout_ns = static_cast<std::uint64_t>(defaults.init_timeout.count());
    out->call_timeout_ns = static_cast<std::uint64_t>(defaults.call_timeout.count());
    out->ticker_idle_ticks = defaults.ticker_idle_ticks;
    out->slot_memory_limit_bytes = defaults.slot_memory_limit_bytes;
    out->memory_guard_size_bytes = defaults.memory_guard_size_bytes;
    out->memory_budget_bytes = defaults.memory_budget_bytes;
    out->max_module_bytes = defaults.max_module_bytes;
    out->max_modules = defaults.max_modules;
    out->max_slots_per_worker = defaults.max_slots_per_worker;
    out->max_concurrent_probes = defaults.max_concurrent_probes;
}

mod_wasm_runtime_t* mod_wasm_runtime_create(const mod_wasm_config_t* config, char* err_buf, size_t err_buf_sz) {
    WriteErrorBuf(err_buf, err_buf_sz, {});
    try {
        const PluginRuntimeOptions opts = (config != nullptr) ? ToRuntimeOptions(*config) : PluginRuntimeOptions{};
        auto created = PluginRuntime::Create(opts);
        if (!created.has_value()) {
            WriteErrorBuf(err_buf, err_buf_sz, created.error().message);
            return nullptr;
        }
        auto handle = std::make_unique<mod_wasm_runtime>(mod_wasm_runtime{.id = NextRuntimeId(), .runtime = std::move(*created)});
        return handle.release();
    } catch (const std::exception& ex) {
        WriteErrorBuf(err_buf, err_buf_sz, ex.what());
        return nullptr;
    } catch (...) {
        WriteErrorBuf(err_buf, err_buf_sz, "unknown error creating mod_wasm runtime");
        return nullptr;
    }
}

void mod_wasm_runtime_destroy(mod_wasm_runtime_t* rt) {
    if (rt == nullptr) {
        return;
    }
    try {
        const std::unique_ptr<mod_wasm_runtime> owned{rt};
        if (owned->runtime != nullptr) {
            owned->runtime->UnpublishAll();
        }
        auto& slot = ThreadWorker();
        if (slot.runtime_id == owned->id) {
            if (slot.in_call) {
                slot.deferred_cleanup = true;
            } else {
                slot.worker.reset();
                slot.runtime_id = 0ULL;
            }
        }
    } catch (...) {
        SwallowCapiBoundaryException();
    }
}

void mod_wasm_thread_cleanup(void) {
    auto& slot = ThreadWorker();
    if (slot.in_call) {
        slot.deferred_cleanup = true;
        return;
    }
    slot.worker.reset();
    slot.runtime_id = 0ULL;
}

int32_t mod_wasm_validate_bytes(const mod_wasm_runtime_t* rt, const uint8_t* bytes, size_t len, char* err_buf, size_t err_buf_sz) {
    WriteErrorBuf(err_buf, err_buf_sz, {});
    if (rt == nullptr || rt->ConstRuntime() == nullptr || (bytes == nullptr && len > 0U)) {
        WriteErrorBuf(err_buf, err_buf_sz, "invalid arguments to mod_wasm_validate_bytes");
        return -1;
    }
    try {
        const auto span = (len == 0U) ? std::span<const std::byte>{} : std::as_bytes(std::span<const std::uint8_t>{bytes, len});
        const auto res = rt->ConstRuntime()->Validate(span, ModuleContract::DiscoverAll());
        if (!res.has_value()) {
            WriteErrorBuf(err_buf, err_buf_sz, res.error().message);
            return -1;
        }
        return 0;
    } catch (const std::exception& ex) {
        WriteErrorBuf(err_buf, err_buf_sz, ex.what());
        return -1;
    } catch (...) {
        WriteErrorBuf(err_buf, err_buf_sz, "unknown error validating WASM module");
        return -1;
    }
}

int32_t mod_wasm_register_file(mod_wasm_runtime_t* rt, const char* stem, const char* file_path, char* err_buf, size_t err_buf_sz) {
    WriteErrorBuf(err_buf, err_buf_sz, {});
    if (rt == nullptr || rt->MutableRuntime() == nullptr || stem == nullptr || file_path == nullptr) {
        WriteErrorBuf(err_buf, err_buf_sz, "invalid arguments to mod_wasm_register_file");
        return -1;
    }
    try {
        const auto res = rt->MutableRuntime()->RegisterFile(stem, std::filesystem::path{file_path}, ModuleContract::DiscoverAll());
        if (!res.has_value()) {
            WriteErrorBuf(err_buf, err_buf_sz, res.error().message);
            return -1;
        }
        return 0;
    } catch (const std::exception& ex) {
        WriteErrorBuf(err_buf, err_buf_sz, ex.what());
        return -1;
    } catch (...) {
        WriteErrorBuf(err_buf, err_buf_sz, "unknown error registering WASM module");
        return -1;
    }
}

int32_t mod_wasm_record_file_failed(mod_wasm_runtime_t* rt, const char* stem, const char* message) {
    if (rt == nullptr || rt->MutableRuntime() == nullptr || stem == nullptr) {
        return -1;
    }
    try {
        const std::string_view msg = (message != nullptr) ? std::string_view{message} : std::string_view{"file failure"};
        return rt->MutableRuntime()->RecordFileFailed(stem, msg).has_value() ? 0 : -1;
    } catch (...) {
        return -1;
    }
}

bool mod_wasm_unpublish(mod_wasm_runtime_t* rt, const char* stem) {
    if (rt == nullptr || rt->MutableRuntime() == nullptr || stem == nullptr) {
        return false;
    }
    try {
        return rt->MutableRuntime()->Unpublish(stem);
    } catch (...) {
        return false;
    }
}

uint64_t mod_wasm_clear_cache(mod_wasm_runtime_t* rt) {
    if (rt == nullptr || rt->MutableRuntime() == nullptr) {
        return 0ULL;
    }
    try {
        return rt->MutableRuntime()->RenewCache();
    } catch (...) {
        return 0ULL;
    }
}

bool mod_wasm_has_module(const mod_wasm_runtime_t* rt, const char* stem) {
    if (rt == nullptr || rt->ConstRuntime() == nullptr || stem == nullptr) {
        return false;
    }
    try {
        return rt->ConstRuntime()->HasModule(stem);
    } catch (...) {
        // Fail closed so an internal lookup failure never falls through to mod_lua.
        return true;
    }
}

int32_t mod_wasm_get_module_status(const mod_wasm_runtime_t* rt, const char* stem, char* err_buf, size_t err_buf_sz) {
    WriteErrorBuf(err_buf, err_buf_sz, {});
    if (rt == nullptr || rt->ConstRuntime() == nullptr || stem == nullptr) {
        WriteErrorBuf(err_buf, err_buf_sz, "invalid arguments to mod_wasm_get_module_status");
        return MOD_WASM_MODULE_LOOKUP_ERROR;
    }
    try {
        const auto status = rt->ConstRuntime()->ModuleStatus(stem);
        if (!status.has_value()) {
            return MOD_WASM_MODULE_ABSENT;
        }
        if (status->state == ModuleHealth::kOk) {
            return MOD_WASM_MODULE_OK;
        }
        WriteErrorBuf(err_buf, err_buf_sz, status->error);
        return MOD_WASM_MODULE_FAILED;
    } catch (const std::exception& ex) {
        WriteErrorBuf(err_buf, err_buf_sz, ex.what());
        return MOD_WASM_MODULE_LOOKUP_ERROR;
    } catch (...) {
        WriteErrorBuf(err_buf, err_buf_sz, "unknown error looking up WASM module status");
        return MOD_WASM_MODULE_LOOKUP_ERROR;
    }
}

void mod_wasm_list_modules(const mod_wasm_runtime_t* rt, mod_wasm_module_status_cb cb, void* udata) {
    if (rt == nullptr || rt->ConstRuntime() == nullptr || cb == nullptr) {
        return;
    }
    try {
        const auto statuses = rt->ConstRuntime()->ListModuleStatus();
        for (const auto& st : statuses) {
            const mod_wasm_module_status_t c_status{
                .name = st.name.c_str(),
                .is_ok = (st.state == ModuleHealth::kOk),
                .file_stale = st.file_stale,
                .generation = st.generation,
                .serving_sha256 = st.serving_sha256.c_str(),
                .error = st.error.c_str(),
            };
            cb(&c_status, udata);
        }
    } catch (...) {
        SwallowCapiBoundaryException();
    }
}

int32_t mod_wasm_apply_record(mod_wasm_runtime_t* rt, const char* module_name, const char* func_name, const mod_wasm_val_t* args_list,
                              const mod_wasm_record_ops_t* ops, void* ops_ctx, int64_t timeout_ns, mod_wasm_val_t** out_result,
                              char* err_buf, size_t err_buf_sz) {
    WriteErrorBuf(err_buf, err_buf_sz, {});
    if (out_result != nullptr) {
        *out_result = nullptr;
    }
    if (rt == nullptr || rt->MutableRuntime() == nullptr || module_name == nullptr || func_name == nullptr || ops == nullptr) {
        WriteErrorBuf(err_buf, err_buf_sz, "invalid arguments to mod_wasm_apply_record");
        return MOD_WASM_CALL_INVALID_ARG;
    }
    CRecordBridge bridge{ops, ops_ctx};
    return ExecuteWorkerCall(
        WorkerCallRequest{
            .rt = rt,
            .module_name = module_name,
            .func_name = func_name,
            .args_list = args_list,
            .timeout_ns = timeout_ns,
            .out_result = out_result,
            .err_buf = err_buf,
            .err_buf_sz = err_buf_sz,
        },
        bridge);
}

int32_t mod_wasm_apply_stream(mod_wasm_runtime_t* rt, const char* module_name, const char* func_name, const mod_wasm_val_t* args_list,
                              int32_t scope, const mod_wasm_stream_ops_t* stream_ops, const mod_wasm_record_ops_t* record_ops,
                              void* ops_ctx, int64_t timeout_ns, char* err_buf, size_t err_buf_sz) {
    WriteErrorBuf(err_buf, err_buf_sz, {});
    if (rt == nullptr || rt->MutableRuntime() == nullptr || module_name == nullptr || func_name == nullptr || stream_ops == nullptr) {
        WriteErrorBuf(err_buf, err_buf_sz, "invalid arguments to mod_wasm_apply_stream");
        return MOD_WASM_CALL_INVALID_ARG;
    }
    const auto parsed_scope = StreamScopeFromWireCode(scope);
    if (!parsed_scope.has_value()) {
        WriteErrorBuf(err_buf, err_buf_sz, "invalid stream scope");
        return MOD_WASM_CALL_INVALID_ARG;
    }
    CStreamBridge bridge{*parsed_scope, stream_ops, record_ops, ops_ctx};
    return ExecuteWorkerCall(
        WorkerCallRequest{
            .rt = rt,
            .module_name = module_name,
            .func_name = func_name,
            .args_list = args_list,
            .timeout_ns = timeout_ns,
            .out_result = nullptr,
            .err_buf = err_buf,
            .err_buf_sz = err_buf_sz,
        },
        bridge);
}

void mod_wasm_val_destroy(mod_wasm_val_t* val) { static_cast<void>(TakeValBox(val)); }

mod_wasm_val_t* mod_wasm_val_new_null(void) { return MakeValBox(Value::Null()); }

mod_wasm_val_t* mod_wasm_val_new_int64(int64_t v) { return MakeValBox(Value::Int64(v)); }

mod_wasm_val_t* mod_wasm_val_new_float64(double v) { return MakeValBox(Value::Float64(v)); }

mod_wasm_val_t* mod_wasm_val_new_bool(bool v) { return MakeValBox(Value::Bool(v)); }

mod_wasm_val_t* mod_wasm_val_new_string(const char* s, size_t len) {
    if (s == nullptr && len > 0U) {
        return nullptr;
    }
    try {
        return MakeValBox(Value::String((len == 0U) ? std::string{} : std::string{s, len}));
    } catch (...) {
        return nullptr;
    }
}

mod_wasm_val_t* mod_wasm_val_new_blob(const void* data, size_t len) {
    if (data == nullptr && len > 0U) {
        return nullptr;
    }
    try {
        std::vector<std::byte> bytes(len);
        if (len > 0U) {
            std::memcpy(bytes.data(), data, len);
        }
        return MakeValBox(Value::Blob(std::move(bytes)));
    } catch (...) {
        return nullptr;
    }
}

mod_wasm_val_t* mod_wasm_val_new_geojson(const char* json, size_t len) {
    if (json == nullptr && len > 0U) {
        return nullptr;
    }
    try {
        return MakeValBox(Value::GeoJson((len == 0U) ? std::string{} : std::string{json, len}));
    } catch (...) {
        return nullptr;
    }
}

mod_wasm_val_t* mod_wasm_val_new_typed_blob(uint8_t subtype, const void* data, size_t len) {
    if (data == nullptr && len > 0U) {
        return nullptr;
    }
    try {
        std::vector<std::byte> bytes(len);
        if (len > 0U) {
            std::memcpy(bytes.data(), data, len);
        }
        return MakeValBox(Value::TypedBlob(subtype, std::move(bytes)));
    } catch (...) {
        return nullptr;
    }
}

mod_wasm_val_t* mod_wasm_val_new_list(size_t reserve_cap) {
    try {
        ValueList list;
        if (reserve_cap > 0U) {
            list.Items().reserve(reserve_cap);
        }
        return MakeValBox(Value::List(std::move(list)));
    } catch (...) {
        return nullptr;
    }
}

bool mod_wasm_val_list_push(mod_wasm_val_t* list, mod_wasm_val_t* value) {
    if (value != nullptr && value == list) {
        return false;
    }
    auto owned_elem = TakeValBox(value);
    if (list == nullptr || owned_elem == nullptr || owned_elem->owned == nullptr) {
        return false;
    }
    try {
        ValueList* list_ptr = (list->owned != nullptr) ? list->owned->AsListMutable() : nullptr;
        if (list_ptr == nullptr) {
            return false;
        }
        list_ptr->PushBack(std::move(*owned_elem->owned));
        return true;
    } catch (...) {
        return false;
    }
}

mod_wasm_val_t* mod_wasm_val_new_map(size_t reserve_cap) {
    try {
        ValueMap map;
        if (reserve_cap > 0U) {
            map.Entries().reserve(reserve_cap);
        }
        return MakeValBox(Value::Map(std::move(map)));
    } catch (...) {
        return nullptr;
    }
}

bool mod_wasm_val_map_put(mod_wasm_val_t* map, mod_wasm_map_entry_t entry) {
    // Handle self-insertion and key/value aliasing before constructing owning unique_ptrs
    // so we never double-free or destroy the target map.
    if (entry.key != nullptr && entry.key == entry.value) {
        if (entry.key != map) {
            static_cast<void>(TakeValBox(entry.key));
        }
        return false;
    }
    auto owned_key = (entry.key != map) ? TakeValBox(entry.key) : nullptr;
    auto owned_val = (entry.value != map) ? TakeValBox(entry.value) : nullptr;
    if (map == nullptr || entry.key == map || entry.value == map || owned_key == nullptr || owned_key->owned == nullptr ||
        owned_val == nullptr || owned_val->owned == nullptr) {
        return false;
    }
    try {
        ValueMap* map_ptr = (map->owned != nullptr) ? map->owned->AsMapMutable() : nullptr;
        if (map_ptr == nullptr) {
            return false;
        }
        map_ptr->EmplaceBack(std::move(*owned_key->owned), std::move(*owned_val->owned));
        return true;
    } catch (...) {
        return false;
    }
}

int32_t mod_wasm_val_type(const mod_wasm_val_t* val) {
    const Value* inner = (val != nullptr) ? val->Get() : nullptr;
    if (inner == nullptr) {
        return -1;
    }
    return static_cast<std::int32_t>(inner->Tag());
}

bool mod_wasm_val_as_int64(const mod_wasm_val_t* val, int64_t* out) {
    const Value* inner = (val != nullptr) ? val->Get() : nullptr;
    if (inner == nullptr || out == nullptr) {
        return false;
    }
    const auto* ptr = inner->AsInt64();
    if (ptr == nullptr) {
        return false;
    }
    *out = *ptr;
    return true;
}

bool mod_wasm_val_as_float64(const mod_wasm_val_t* val, double* out) {
    const Value* inner = (val != nullptr) ? val->Get() : nullptr;
    if (inner == nullptr || out == nullptr) {
        return false;
    }
    const auto* ptr = inner->AsFloat64();
    if (ptr == nullptr) {
        return false;
    }
    *out = *ptr;
    return true;
}

bool mod_wasm_val_as_bool(const mod_wasm_val_t* val, bool* out) {
    const Value* inner = (val != nullptr) ? val->Get() : nullptr;
    if (inner == nullptr || out == nullptr) {
        return false;
    }
    const auto* ptr = inner->AsBool();
    if (ptr == nullptr) {
        return false;
    }
    *out = *ptr;
    return true;
}

bool mod_wasm_val_as_string(const mod_wasm_val_t* val, const char** out_ptr, size_t* out_len) {
    const Value* inner = (val != nullptr) ? val->Get() : nullptr;
    if (inner == nullptr || out_ptr == nullptr || out_len == nullptr) {
        return false;
    }
    const auto* ptr = inner->AsString();
    if (ptr == nullptr) {
        return false;
    }
    *out_ptr = ptr->data();
    *out_len = ptr->size();
    return true;
}

bool mod_wasm_val_as_blob(const mod_wasm_val_t* val, const void** out_ptr, size_t* out_len) {
    const Value* inner = (val != nullptr) ? val->Get() : nullptr;
    if (inner == nullptr || out_ptr == nullptr || out_len == nullptr) {
        return false;
    }
    const auto* ptr = inner->AsBlob();
    if (ptr == nullptr) {
        return false;
    }
    *out_ptr = ptr->empty() ? nullptr : ptr->data();
    *out_len = ptr->size();
    return true;
}

bool mod_wasm_val_as_geojson(const mod_wasm_val_t* val, const char** out_ptr, size_t* out_len) {
    const Value* inner = (val != nullptr) ? val->Get() : nullptr;
    if (inner == nullptr || out_ptr == nullptr || out_len == nullptr) {
        return false;
    }
    const auto* ptr = inner->AsGeoJson();
    if (ptr == nullptr) {
        return false;
    }
    *out_ptr = ptr->json.data();
    *out_len = ptr->json.size();
    return true;
}

bool mod_wasm_val_as_typed_blob(const mod_wasm_val_t* val, uint8_t* out_subtype, const void** out_ptr, size_t* out_len) {
    const Value* inner = (val != nullptr) ? val->Get() : nullptr;
    if (inner == nullptr || out_subtype == nullptr || out_ptr == nullptr || out_len == nullptr) {
        return false;
    }
    const auto* ptr = inner->AsTypedBlob();
    if (ptr == nullptr) {
        return false;
    }
    *out_subtype = ptr->subtype;
    *out_ptr = ptr->bytes.empty() ? nullptr : ptr->bytes.data();
    *out_len = ptr->bytes.size();
    return true;
}

size_t mod_wasm_val_list_size(const mod_wasm_val_t* val) {
    const Value* inner = (val != nullptr) ? val->Get() : nullptr;
    const auto* ptr = (inner != nullptr) ? inner->AsList() : nullptr;
    return (ptr != nullptr) ? ptr->Size() : 0U;
}

bool mod_wasm_val_list_foreach(const mod_wasm_val_t* val, mod_wasm_list_elem_cb cb, void* udata) {
    const Value* inner = (val != nullptr) ? val->Get() : nullptr;
    const auto* ptr = (inner != nullptr) ? inner->AsList() : nullptr;
    if (ptr == nullptr || cb == nullptr) {
        return false;
    }
    try {
        const auto& items = ptr->Items();
        for (std::size_t idx = 0U; idx < items.size(); ++idx) {
            const mod_wasm_val elem_view{.owned = nullptr, .borrowed = &items.at(idx)};
            if (!cb(idx, &elem_view, udata)) {
                return false;
            }
        }
        return true;
    } catch (...) {
        return false;
    }
}

size_t mod_wasm_val_map_size(const mod_wasm_val_t* val) {
    const Value* inner = (val != nullptr) ? val->Get() : nullptr;
    const auto* ptr = (inner != nullptr) ? inner->AsMap() : nullptr;
    return (ptr != nullptr) ? ptr->Size() : 0U;
}

bool mod_wasm_val_map_foreach(const mod_wasm_val_t* val, mod_wasm_map_entry_cb cb, void* udata) {
    const Value* inner = (val != nullptr) ? val->Get() : nullptr;
    const auto* ptr = (inner != nullptr) ? inner->AsMap() : nullptr;
    if (ptr == nullptr || cb == nullptr) {
        return false;
    }
    try {
        const auto& entries = ptr->Entries();
        for (std::size_t idx = 0U; idx < entries.size(); ++idx) {
            const auto& entry = entries.at(idx);
            const mod_wasm_val key_view{.owned = nullptr, .borrowed = &entry.Key()};
            const mod_wasm_val val_view{.owned = nullptr, .borrowed = &entry.EntryValue()};
            if (!cb(idx, &key_view, &val_view, udata)) {
                return false;
            }
        }
        return true;
    } catch (...) {
        return false;
    }
}

}  // extern "C"
