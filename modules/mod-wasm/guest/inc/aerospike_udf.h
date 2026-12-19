#pragma once

#include <array>
#include <concepts>
#include <cstddef>
#include <cstdint>
#include <expected>
#include <functional>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "host_abi.h"
#include "plugin_abi.h"
#include "plugin_entry.h"
#include "wire_value.h"

// Ergonomic C++23 Guest SDK for authoring Aerospike WebAssembly record and stream UDFs.
namespace aerospike::wasm::sdk {

using aerospike::wasm::AerospikeValueError;
using aerospike::wasm::GeoJsonValue;
using aerospike::wasm::HostError;
using aerospike::wasm::kBytesSubtypeBlob;
using aerospike::wasm::kBytesSubtypeBool;
using aerospike::wasm::kBytesSubtypeCsharp;
using aerospike::wasm::kBytesSubtypeDouble;
using aerospike::wasm::kBytesSubtypeErlang;
using aerospike::wasm::kBytesSubtypeGeoJson;
using aerospike::wasm::kBytesSubtypeHll;
using aerospike::wasm::kBytesSubtypeInteger;
using aerospike::wasm::kBytesSubtypeJava;
using aerospike::wasm::kBytesSubtypeList;
using aerospike::wasm::kBytesSubtypeMap;
using aerospike::wasm::kBytesSubtypePhp;
using aerospike::wasm::kBytesSubtypePython;
using aerospike::wasm::kBytesSubtypeRuby;
using aerospike::wasm::kBytesSubtypeString;
using aerospike::wasm::kBytesSubtypeUndef;
using aerospike::wasm::kBytesSubtypeVector;
using aerospike::wasm::kMaxBinNameBytes;
using aerospike::wasm::kRecordDigestBytes;
using aerospike::wasm::LogLevel;
using aerospike::wasm::PluginError;
using aerospike::wasm::PluginResult;
using aerospike::wasm::PluginStatus;
using aerospike::wasm::ReadOnlyRecordHostBridge;
using aerospike::wasm::RecordHostBridge;
using aerospike::wasm::RecordStreamHostBridge;
using aerospike::wasm::StreamHostBridge;
using aerospike::wasm::StreamItemKind;
using aerospike::wasm::StreamReadItem;
using aerospike::wasm::StreamScope;
using aerospike::wasm::TypedBlobValue;
using aerospike::wasm::ValidateForAerospike;
using aerospike::wasm::Value;
using aerospike::wasm::ValueList;
using aerospike::wasm::ValueMap;
using aerospike::wasm::WasmHost;

using Digest = std::array<std::byte, kRecordDigestBytes>;
using StreamItem = StreamReadItem;
using StreamResult = std::expected<void, PluginError>;

[[nodiscard]] auto MakeError(PluginStatus status, std::string message) -> std::unexpected<PluginError>;
[[nodiscard]] auto InvalidArgs(std::string message) -> std::unexpected<PluginError>;
[[nodiscard]] auto DomainError(std::string message) -> std::unexpected<PluginError>;
[[nodiscard]] auto HostFailure(HostError error) -> std::unexpected<PluginError>;
[[nodiscard]] auto HostFailure(std::string_view operation, HostError error) -> std::unexpected<PluginError>;

// Non-owning typed view over decoded UDF positional arguments.
// Borrowed strings, spans, and pointers remain valid only while the underlying ValueList lives.
class ArgsView {
   public:
    explicit constexpr ArgsView(const ValueList& list) noexcept : list_(list) {}
    ArgsView(const ValueList&&) = delete;

    [[nodiscard]] auto Raw() const noexcept -> const ValueList& { return list_; }
    [[nodiscard]] auto Size() const noexcept -> std::size_t { return list_.Size(); }
    [[nodiscard]] auto Empty() const noexcept -> bool { return list_.Empty(); }

    [[nodiscard]] auto begin() const noexcept -> std::vector<Value>::const_iterator { return list_.Items().begin(); }
    [[nodiscard]] auto end() const noexcept -> std::vector<Value>::const_iterator { return list_.Items().end(); }

    [[nodiscard]] auto RequireCount(std::size_t expected) const -> std::expected<void, PluginError>;
    [[nodiscard]] auto RequireMinCount(std::size_t min_count) const -> std::expected<void, PluginError>;

    [[nodiscard]] auto At(std::size_t index) const -> std::expected<const Value*, PluginError>;
    [[nodiscard]] auto AtOrNull(std::size_t index) const noexcept -> const Value*;

    [[nodiscard]] auto RequireInt64(std::size_t index) const -> std::expected<std::int64_t, PluginError>;
    [[nodiscard]] auto RequireFloat64(std::size_t index) const -> std::expected<double, PluginError>;
    [[nodiscard]] auto RequireBool(std::size_t index) const -> std::expected<bool, PluginError>;
    [[nodiscard]] auto RequireString(std::size_t index) const -> std::expected<std::string_view, PluginError>;
    [[nodiscard]] auto RequireBlob(std::size_t index) const -> std::expected<std::span<const std::byte>, PluginError>;
    [[nodiscard]] auto RequireGeoJson(std::size_t index) const -> std::expected<std::string_view, PluginError>;
    [[nodiscard]] auto RequireTypedBlob(std::size_t index) const -> std::expected<const TypedBlobValue*, PluginError>;
    [[nodiscard]] auto RequireList(std::size_t index) const -> std::expected<const ValueList*, PluginError>;
    [[nodiscard]] auto RequireMap(std::size_t index) const -> std::expected<const ValueMap*, PluginError>;

   private:
    const ValueList& list_;
};

// Read-only Aerospike record facade used while iterating server-side stream UDF records.
template <ReadOnlyRecordHostBridge Host>
class BasicReadOnlyRecord {
   public:
    explicit constexpr BasicReadOnlyRecord(Host& host) noexcept : host_(host) {}

    [[nodiscard]] auto GetBin(std::string_view bin_name) const noexcept -> std::expected<Value, HostError> {
        return RecGetBin(host_, bin_name);
    }

    [[nodiscard]] auto TryGetBin(std::string_view bin_name) const noexcept -> std::expected<std::optional<Value>, HostError> {
        auto result = RecGetBin(host_, bin_name);
        if (!result.has_value()) {
            if (result.error() == HostError::kNotFound) {
                return std::optional<Value>{std::nullopt};
            }
            return std::unexpected(result.error());
        }
        return std::optional<Value>{std::move(*result)};
    }

    [[nodiscard]] auto NumBins() const noexcept -> std::expected<std::uint16_t, HostError> { return host_.RecNumBins(); }
    [[nodiscard]] auto BinNames() const noexcept -> std::expected<std::vector<std::string>, HostError> { return RecBinNames(host_); }
    [[nodiscard]] auto Key() const noexcept -> std::expected<Value, HostError> { return RecKey(host_); }

    [[nodiscard]] auto TryKey() const noexcept -> std::expected<std::optional<Value>, HostError> {
        auto result = RecKey(host_);
        if (!result.has_value()) {
            if (result.error() == HostError::kNotFound) {
                return std::optional<Value>{std::nullopt};
            }
            return std::unexpected(result.error());
        }
        return std::optional<Value>{std::move(*result)};
    }

    [[nodiscard]] auto DigestBytes() const noexcept -> std::expected<Digest, HostError> { return RecDigest(host_); }
    [[nodiscard]] auto SetName() const noexcept -> std::expected<std::string, HostError> { return RecSetName(host_); }

    [[nodiscard]] auto TrySetName() const noexcept -> std::expected<std::optional<std::string>, HostError> {
        auto result = RecSetName(host_);
        if (!result.has_value()) {
            if (result.error() == HostError::kNotFound) {
                return std::optional<std::string>{std::nullopt};
            }
            return std::unexpected(result.error());
        }
        return std::optional<std::string>{std::move(*result)};
    }

    [[nodiscard]] auto Generation() const noexcept -> std::expected<std::uint16_t, HostError> { return host_.RecGen(); }
    [[nodiscard]] auto Ttl() const noexcept -> std::expected<std::uint32_t, HostError> { return host_.RecTtl(); }
    [[nodiscard]] auto LastUpdateTimeMs() const noexcept -> std::expected<std::uint64_t, HostError> { return host_.RecLastUpdateTimeMs(); }
    [[nodiscard]] auto Size() const noexcept -> std::expected<std::uint32_t, HostError> { return host_.RecSize(); }

   protected:
    [[nodiscard]] constexpr auto HostRef() const noexcept -> Host& { return host_; }

   private:
    Host& host_;
};

// High-level mutable Aerospike record facade backed by any RecordHostBridge (WasmHost or unit-test mock).
template <RecordHostBridge Host>
class BasicRecord : public BasicReadOnlyRecord<Host> {
   public:
    using BasicReadOnlyRecord<Host>::BasicReadOnlyRecord;

    [[nodiscard]] auto SetBin(std::string_view bin_name, const Value& value) const noexcept -> std::expected<void, HostError> {
        return RecSetBin(this->HostRef(), bin_name, value);
    }

    [[nodiscard]] auto RemoveBin(std::string_view bin_name) const noexcept -> std::expected<void, HostError> {
        return this->HostRef().RecRemoveBin(bin_name);
    }

    [[nodiscard]] auto SetTtl(std::uint32_t ttl) const noexcept -> std::expected<void, HostError> {
        return this->HostRef().RecSetTtl(ttl);
    }

    [[nodiscard]] auto DropKey() const noexcept -> std::expected<void, HostError> { return this->HostRef().RecDropKey(); }
    [[nodiscard]] auto Exists() const noexcept -> std::expected<bool, HostError> { return this->HostRef().AerospikeExists(); }
    [[nodiscard]] auto Create() const noexcept -> std::expected<void, HostError> { return this->HostRef().AerospikeCreate(); }
    [[nodiscard]] auto Update() const noexcept -> std::expected<void, HostError> { return this->HostRef().AerospikeUpdate(); }
    [[nodiscard]] auto Remove() const noexcept -> std::expected<void, HostError> { return this->HostRef().AerospikeRemove(); }

    [[nodiscard]] auto Upsert() const noexcept -> std::expected<void, HostError> {
        const auto exists = Exists();
        if (!exists.has_value()) {
            return std::unexpected(exists.error());
        }
        return *exists ? Update() : Create();
    }
};

// Per-invocation UDF execution context providing record access, logging, and host clock.
template <RecordHostBridge Host>
class BasicContext {
   public:
    explicit constexpr BasicContext(Host& host) noexcept : host_(host) {}

    [[nodiscard]] auto Record() const noexcept -> BasicRecord<Host> { return BasicRecord<Host>{host_}; }
    [[nodiscard]] auto HostRef() const noexcept -> Host& { return host_; }

    auto Log(LogLevel level, std::string_view message) const noexcept -> void { host_.Log(level, message); }
    auto LogError(std::string_view message) const noexcept -> void { Log(LogLevel::kError, message); }
    auto LogWarn(std::string_view message) const noexcept -> void { Log(LogLevel::kWarn, message); }
    auto LogInfo(std::string_view message) const noexcept -> void { Log(LogLevel::kInfo, message); }
    auto LogDebug(std::string_view message) const noexcept -> void { Log(LogLevel::kDebug, message); }

    [[nodiscard]] auto NowMs() const noexcept -> std::expected<std::int64_t, HostError> { return ReadNowMs(host_); }

   private:
    Host& host_;
};

using Record = BasicRecord<WasmHost>;
using Context = BasicContext<WasmHost>;

template <typename Fn, typename Host>
concept ContextRecordUdfHandler = RecordHostBridge<Host> && std::invocable<Fn, const BasicContext<Host>&, ArgsView> &&
                                  std::same_as<std::invoke_result_t<Fn, const BasicContext<Host>&, ArgsView>, PluginResult>;

template <typename Fn>
concept ArgsOnlyRecordUdfHandler =
    std::invocable<Fn, ArgsView> && std::same_as<std::invoke_result_t<Fn, ArgsView>, PluginResult>;

template <typename Fn, typename Host>
concept RecordUdfHandler = RecordHostBridge<Host> && (ContextRecordUdfHandler<Fn, Host> || ArgsOnlyRecordUdfHandler<Fn>);

// Dispatches a decoded UDF invocation against any RecordHostBridge (for unit testing or host-generic logic).
template <RecordHostBridge Host, typename Fn>
    requires RecordUdfHandler<Fn, Host>
[[nodiscard]] auto DispatchRecordUdf(Host& host, std::span<const std::byte> raw_args, Fn&& fn) noexcept -> PluginStatus {
    if constexpr (ContextRecordUdfHandler<Fn, Host>) {
        return RunEntry(host, raw_args, [&host, &fn](const ValueList& args) -> PluginResult {
            const BasicContext<Host> ctx{host};
            return std::invoke(std::forward<Fn>(fn), ctx, ArgsView{args});
        });
    } else {
        return RunEntry(host, raw_args,
                        [&fn](const ValueList& args) -> PluginResult { return std::invoke(std::forward<Fn>(fn), ArgsView{args}); });
    }
}

// Dispatches a raw wasm32-wasip1 `(args_ptr, args_len) -> i32` reactor export against WasmHost.
template <typename Fn>
    requires RecordUdfHandler<Fn, WasmHost>
[[nodiscard]] auto DispatchRecordUdf(const std::byte* args_ptr, std::size_t args_len, Fn&& fn) noexcept -> std::int32_t {
    WasmHost host;
    if constexpr (ContextRecordUdfHandler<Fn, WasmHost>) {
        return ToWireCode(RunEntryRaw(host, args_ptr, args_len, [&host, &fn](const ValueList& args) -> PluginResult {
            const Context ctx{host};
            return std::invoke(std::forward<Fn>(fn), ctx, ArgsView{args});
        }));
    } else {
        return ToWireCode(RunEntryRaw(host, args_ptr, args_len, [&fn](const ValueList& args) -> PluginResult {
            return std::invoke(std::forward<Fn>(fn), ArgsView{args});
        }));
    }
}

// High-level Aerospike stream facade backed by any StreamHostBridge (WasmHost or unit-test mock).
template <StreamHostBridge Host>
class BasicStream {
   public:
    explicit constexpr BasicStream(Host& host) noexcept : host_(host) {}

    [[nodiscard]] auto Scope() const noexcept -> std::expected<StreamScope, HostError> { return host_.StreamScope(); }
    [[nodiscard]] auto Read() const noexcept -> std::expected<StreamItem, HostError> { return StreamReadNext(host_); }
    [[nodiscard]] auto Write(const Value& value) const noexcept -> std::expected<void, HostError> { return StreamWrite(host_, value); }

   private:
    Host& host_;
};

// Per-invocation stream UDF execution context providing stream I/O, read-only record cursor, logging, and clock.
template <RecordStreamHostBridge Host>
class BasicStreamContext {
   public:
    explicit constexpr BasicStreamContext(Host& host) noexcept : host_(host) {}

    [[nodiscard]] auto Stream() const noexcept -> BasicStream<Host> { return BasicStream<Host>{host_}; }
    [[nodiscard]] auto Record() const noexcept -> BasicReadOnlyRecord<Host> { return BasicReadOnlyRecord<Host>{host_}; }
    [[nodiscard]] auto HostRef() const noexcept -> Host& { return host_; }

    auto Log(LogLevel level, std::string_view message) const noexcept -> void { host_.Log(level, message); }
    auto LogError(std::string_view message) const noexcept -> void { Log(LogLevel::kError, message); }
    auto LogWarn(std::string_view message) const noexcept -> void { Log(LogLevel::kWarn, message); }
    auto LogInfo(std::string_view message) const noexcept -> void { Log(LogLevel::kInfo, message); }
    auto LogDebug(std::string_view message) const noexcept -> void { Log(LogLevel::kDebug, message); }

    [[nodiscard]] auto NowMs() const noexcept -> std::expected<std::int64_t, HostError> { return ReadNowMs(host_); }

   private:
    Host& host_;
};

using ReadOnlyRecord = BasicReadOnlyRecord<WasmHost>;
using Stream = BasicStream<WasmHost>;
using StreamContext = BasicStreamContext<WasmHost>;

template <typename Fn, typename Host>
concept ContextArgsStreamUdfHandler =
    RecordStreamHostBridge<Host> && std::invocable<Fn, const BasicStreamContext<Host>&, ArgsView> &&
    std::same_as<std::invoke_result_t<Fn, const BasicStreamContext<Host>&, ArgsView>, StreamResult>;

template <typename Fn, typename Host>
concept ContextOnlyStreamUdfHandler = RecordStreamHostBridge<Host> && std::invocable<Fn, const BasicStreamContext<Host>&> &&
                                      std::same_as<std::invoke_result_t<Fn, const BasicStreamContext<Host>&>, StreamResult>;

template <typename Fn, typename Host>
concept StreamUdfHandler =
    RecordStreamHostBridge<Host> && (ContextArgsStreamUdfHandler<Fn, Host> || ContextOnlyStreamUdfHandler<Fn, Host>);

namespace sdk_detail {

template <RecordStreamHostBridge Host, typename Fn>
    requires StreamUdfHandler<Fn, Host>
[[nodiscard]] auto InvokeStreamHandler(Host& host, const ValueList& args, Fn&& fn) -> PluginResult {
    const BasicStreamContext<Host> ctx{host};
    StreamResult res;
    if constexpr (ContextArgsStreamUdfHandler<Fn, Host>) {
        res = std::invoke(std::forward<Fn>(fn), ctx, ArgsView{args});
    } else {
        res = std::invoke(std::forward<Fn>(fn), ctx);
    }
    if (!res.has_value()) {
        return std::unexpected(std::move(res.error()));
    }
    return Value::Null();
}

}  // namespace sdk_detail

// Dispatches a decoded stream UDF invocation against any RecordStreamHostBridge.
template <RecordStreamHostBridge Host, typename Fn>
    requires StreamUdfHandler<Fn, Host>
[[nodiscard]] auto DispatchStreamUdf(Host& host, std::span<const std::byte> raw_args, Fn&& fn) noexcept -> PluginStatus {
    return RunEntry(host, raw_args, [&host, &fn](const ValueList& args) -> PluginResult {
        return sdk_detail::InvokeStreamHandler(host, args, std::forward<Fn>(fn));
    });
}

// Dispatches a raw wasm32-wasip1 `(args_ptr, args_len) -> i32` stream reactor export against WasmHost.
template <typename Fn>
    requires StreamUdfHandler<Fn, WasmHost>
[[nodiscard]] auto DispatchStreamUdf(const std::byte* args_ptr, std::size_t args_len, Fn&& fn) noexcept -> std::int32_t {
    WasmHost host;
    return ToWireCode(RunEntryRaw(host, args_ptr, args_len, [&host, &fn](const ValueList& args) -> PluginResult {
        return sdk_detail::InvokeStreamHandler(host, args, std::forward<Fn>(fn));
    }));
}

}  // namespace aerospike::wasm::sdk
