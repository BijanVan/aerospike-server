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

// Re-exports of shared ABI constants/enums, wire value types, host bridge concepts, and `WasmHost`
// from `aerospike::wasm` so UDF authors need only import `aerospike::wasm::sdk`.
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

// Fixed 20-byte Aerospike record digest (RIPEMD-160).
using Digest = std::array<std::byte, kRecordDigestBytes>;
// Stream item returned by `BasicStream::Read()`.
using StreamItem = StreamReadItem;
// Return type of stream UDF handlers (`void` on success; `PluginError` on failure).
using StreamResult = std::expected<void, PluginError>;

// Error construction helpers returning `std::unexpected<PluginError>` for direct `return` from
// `PluginResult` / `StreamResult` handlers:
// - `MakeError`: custom `PluginStatus` + diagnostic message.
// - `InvalidArgs`: maps to `PluginStatus::kInvalidArgs`.
// - `DomainError`: maps to `PluginStatus::kDomainError`.
// - `HostFailure`: maps to `PluginStatus::kHostError`, formatting `ToString(error)` or
//   `"<operation>: <ToString(error)>"`.
[[nodiscard]] auto MakeError(PluginStatus status, std::string message) -> std::unexpected<PluginError>;
[[nodiscard]] auto InvalidArgs(std::string message) -> std::unexpected<PluginError>;
[[nodiscard]] auto DomainError(std::string message) -> std::unexpected<PluginError>;
[[nodiscard]] auto HostFailure(HostError error) -> std::unexpected<PluginError>;
[[nodiscard]] auto HostFailure(std::string_view operation, HostError error) -> std::unexpected<PluginError>;

// Non-owning typed view over decoded positional UDF arguments.
// Borrowed `std::string_view`, `std::span`, pointer, and iterator results remain valid only while
// the underlying `ValueList` lives unmodified (modifying, replacing, erasing, or reallocating its
// elements invalidates them; rvalue construction is deleted). During SDK dispatch, borrowed results
// must not escape the handler invocation.
class ArgsView {
   public:
    // Binds a non-owning view to lvalue `list` (caller must keep `list` alive and unmodified).
    explicit constexpr ArgsView(const ValueList& list) noexcept : list_(list) {}

    ArgsView(const ValueList&&) = delete;

    // Returns read-only reference to the underlying `ValueList`.
    [[nodiscard]] auto Raw() const noexcept -> const ValueList& { return list_; }

    // Returns the number of positional arguments.
    [[nodiscard]] auto Size() const noexcept -> std::size_t { return list_.Size(); }

    // Returns true when no positional arguments were passed (`Size() == 0`).
    [[nodiscard]] auto Empty() const noexcept -> bool { return list_.Empty(); }

    // Returns random-access iterator to the first argument `Value`.
    [[nodiscard]] auto begin() const noexcept -> std::vector<Value>::const_iterator { return list_.Items().begin(); }

    // Returns past-the-end iterator over the positional argument `Value` sequence.
    [[nodiscard]] auto end() const noexcept -> std::vector<Value>::const_iterator { return list_.Items().end(); }

    // Succeeds only when `Size() == expected`; otherwise returns `PluginStatus::kInvalidArgs`.
    [[nodiscard]] auto RequireCount(std::size_t expected) const -> std::expected<void, PluginError>;
    // Succeeds only when `Size() >= min_count`; otherwise returns `PluginStatus::kInvalidArgs`.
    [[nodiscard]] auto RequireMinCount(std::size_t min_count) const -> std::expected<void, PluginError>;

    // Returns non-owning pointer to argument `index`, or `PluginStatus::kInvalidArgs` if out of range.
    [[nodiscard]] auto At(std::size_t index) const -> std::expected<const Value*, PluginError>;
    // Returns non-owning pointer to argument `index`, or `nullptr` if `index >= Size()`.
    [[nodiscard]] auto AtOrNull(std::size_t index) const noexcept -> const Value*;

    // Typed positional argument extractors. Each fails with `PluginStatus::kInvalidArgs` if `index`
    // is out of range or the argument's `ValueTag` does not match.
    // Scalar extractors (`RequireInt64`, `RequireFloat64`, `RequireBool`) return by value;
    // view/pointer extractors (`RequireString`, `RequireBlob`, `RequireGeoJson`, `RequireTypedBlob`,
    // `RequireList`, `RequireMap`) borrow from the underlying `ValueList` and follow `ArgsView`'s
    // invalidation rules.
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

// Read-only Aerospike record facade used directly for server-side stream UDF records and as the
// base class of mutable `BasicRecord`.
//
// Stream cursor validity: in stream UDFs, this facade addresses the record yielded by the most
// recent `BasicStream::Read()` that returned `StreamItem::IsRecord()`. Before the first record,
// after a `Value` item, or after end-of-stream, record methods fail with `HostError::kNotFound`
// (which `TryGetBin`, `TryKey`, and `TrySetName` translate into `std::nullopt`). When no
// `RecordServices` is bound by the host, record methods return `HostError::kUnsupported`. Record
// mutation imports are unbound in stream scope and return `HostError::kUnsupported`.
template <ReadOnlyRecordHostBridge Host>
class BasicReadOnlyRecord {
   public:
    // Binds the read-only record facade to `host` (valid only while `host` lives).
    explicit constexpr BasicReadOnlyRecord(Host& host) noexcept : host_(host) {}

    // Reads bin `bin_name`; returns `HostError::kNotFound` if the bin or active record is absent.
    [[nodiscard]] auto GetBin(std::string_view bin_name) const noexcept -> std::expected<Value, HostError> {
        return RecGetBin(host_, bin_name);
    }

    // Reads bin `bin_name`, translating `HostError::kNotFound` into `std::nullopt` while
    // propagating all other `HostError` codes (e.g., `kInvalidArgument`, `kTimeout`, `kStorageError`).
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

    // Returns the number of loaded storage bins on the record (`0` on an unopened server record).
    // Unlike `GetBin()` (which checks staged cache edits first), `NumBins()` reflects loaded
    // storage state until `Create()`/`Update()` applies cached edits.
    [[nodiscard]] auto NumBins() const noexcept -> std::expected<std::uint16_t, HostError> { return host_.RecNumBins(); }

    // Returns bin names currently present in loaded storage (does not include unapplied staged
    // cache edits; returns `HostError::kNotFound` on an unopened server record).
    [[nodiscard]] auto BinNames() const noexcept -> std::expected<std::vector<std::string>, HostError> { return RecBinNames(host_); }

    // Returns the user key on the record (stored key, or client-supplied key populated from the
    // transaction message on open), or `HostError::kNotFound` if absent.
    [[nodiscard]] auto Key() const noexcept -> std::expected<Value, HostError> { return RecKey(host_); }

    // Like `Key()`, translating `HostError::kNotFound` into `std::nullopt`.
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

    // Returns the record's 20-byte RIPEMD-160 digest.
    [[nodiscard]] auto DigestBytes() const noexcept -> std::expected<Digest, HostError> { return RecDigest(host_); }

    // Returns the record's set name, or `HostError::kNotFound` if the record belongs to no set.
    [[nodiscard]] auto SetName() const noexcept -> std::expected<std::string, HostError> { return RecSetName(host_); }

    // Like `SetName()`, translating `HostError::kNotFound` into `std::nullopt`.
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

    // Returns the record generation counter (`0` on an unopened server record; `kNotFound` when no
    // stream record cursor is active).
    [[nodiscard]] auto Generation() const noexcept -> std::expected<std::uint16_t, HostError> { return host_.RecGen(); }

    // Returns remaining TTL in seconds (`0` if the record never expires, is already expired, or is
    // an unopened server record; `kNotFound` when no stream record cursor is active).
    [[nodiscard]] auto Ttl() const noexcept -> std::expected<std::uint32_t, HostError> { return host_.RecTtl(); }

    // Returns the record's last-update timestamp in Unix epoch milliseconds (`0` if unset or
    // unopened server record; `kNotFound` when no stream record cursor is active).
    [[nodiscard]] auto LastUpdateTimeMs() const noexcept -> std::expected<std::uint64_t, HostError> { return host_.RecLastUpdateTimeMs(); }

    // Returns the record's storage size in bytes (`0` on an unopened server record; `kNotFound`
    // when no stream record cursor is active).
    [[nodiscard]] auto Size() const noexcept -> std::expected<std::uint32_t, HostError> { return host_.RecSize(); }

   protected:
    // Returns the borrowed `Host` bridge for subclass (`BasicRecord`) mutation helpers.
    [[nodiscard]] constexpr auto HostRef() const noexcept -> Host& { return host_; }

   private:
    Host& host_;
};

// High-level mutable Aerospike record facade backed by any `RecordHostBridge` (`WasmHost` or mock).
//
// Staging, lifecycle, and rollback semantics:
// - `SetBin()` and `RemoveBin()` stage bin edits into `udf_record`'s in-memory update cache.
// - `SetTtl()` updates the transaction message directly and `DropKey()` modifies the storage
//   descriptor directly, but neither triggers persistence on its own (without a subsequent
//   lifecycle call setting `has_updates`, the transaction completes as a read).
// - `Create()` and `Update()` immediately apply the currently staged bin edits against the
//   in-memory storage descriptor (`has_updates`); any further `SetBin()`/`RemoveBin()` calls made
//   afterward require another `Update()` to be included. Returning `PluginStatus::kOk` without
//   calling `Create()`, `Update()`, `Upsert()`, or `Remove()` does not persist changes.
// - Removing the last remaining bin and calling `Update()` deletes the record at persistence time;
//   calling `Create()` with zero bins can likewise fail at final persistence.
// - Final storage persistence (`udf_master_write()`) runs only after the UDF returns
//   `PluginStatus::kOk` without trapping or timing out; any non-`kOk` status, trap, or timeout
//   aborts the write without persisting changes.
template <RecordHostBridge Host>
class BasicRecord : public BasicReadOnlyRecord<Host> {
   public:
    // Inherits `BasicReadOnlyRecord(Host&)` borrowing `host` (valid only while `host` lives).
    using BasicReadOnlyRecord<Host>::BasicReadOnlyRecord;

    // Stages `value` into bin `bin_name` (0..`kMaxBinNameBytes` valid UTF-8 bytes, no embedded NUL).
    // Passing `Value::Null()` stages bin deletion (`AS_NIL`), equivalent to `RemoveBin()`.
    // Fails with `kInvalidArgument` on invalid bin name or Aerospike value rules, or `kTooLarge` on
    // wire/update-cache limits (exceeding storage record bin limits can instead fail with
    // `kStorageError` during `Create()`/`Update()`).
    [[nodiscard]] auto SetBin(std::string_view bin_name, const Value& value) const noexcept -> std::expected<void, HostError> {
        return RecSetBin(this->HostRef(), bin_name, value);
    }

    // Stages removal of bin `bin_name` (by staging `AS_NIL` in the update cache).
    [[nodiscard]] auto RemoveBin(std::string_view bin_name) const noexcept -> std::expected<void, HostError> {
        return this->HostRef().RecRemoveBin(bin_name);
    }

    // Updates the transaction's write-side TTL in seconds (`0` uses effective set-level default
    // falling back to namespace default; `UINT32_MAX` = never expire; `UINT32_MAX - 1` = preserve
    // existing TTL on update or use effective default on create). Policy/TTL validation runs at
    // write time (`udf_master_write()`). Returns `HostError::kUnsupported` in background UDFs (`FROM_IUDF`).
    [[nodiscard]] auto SetTtl(std::uint32_t ttl) const noexcept -> std::expected<void, HostError> { return this->HostRef().RecSetTtl(ttl); }

    // Clears the stored user key on the storage descriptor (`HostError::kNotFound` if unopened,
    // `HostError::kStorageError` on failure).
    [[nodiscard]] auto DropKey() const noexcept -> std::expected<void, HostError> { return this->HostRef().RecDropKey(); }

    // Returns true if the transaction record is currently open and live (may return `true` after
    // `Create()` before persistence, and while `Remove()` is staged).
    [[nodiscard]] auto Exists() const noexcept -> std::expected<bool, HostError> { return this->HostRef().AerospikeExists(); }

    // Applies currently staged bin edits to create the in-memory record (accepts an unopened record
    // or an open record with zero bins; fails with `HostError::kStorageError` otherwise).
    [[nodiscard]] auto Create() const noexcept -> std::expected<void, HostError> { return this->HostRef().AerospikeCreate(); }

    // Applies currently staged bin edits to update the in-memory record (`HostError::kStorageError`
    // if the record does not exist or applying edits fails).
    [[nodiscard]] auto Update() const noexcept -> std::expected<void, HostError> { return this->HostRef().AerospikeUpdate(); }

    // Discards previously cached bin edits and stages deletion of the existing record
    // (`HostError::kStorageError` if the record is unopened or removal staging fails).
    [[nodiscard]] auto Remove() const noexcept -> std::expected<void, HostError> { return this->HostRef().AerospikeRemove(); }

    // Convenience helper: checks `Exists()` and calls `Update()` if present or `Create()` otherwise.
    [[nodiscard]] auto Upsert() const noexcept -> std::expected<void, HostError> {
        const auto exists = Exists();
        if (!exists.has_value()) {
            return std::unexpected(exists.error());
        }
        return *exists ? Update() : Create();
    }
};

// Per-invocation record UDF execution context providing mutable record access, leveled logging,
// and host wall-clock time. Borrows `host` without owning it; valid only while `host` lives.
template <RecordHostBridge Host>
class BasicContext {
   public:
    // Binds the execution context to `host` (typically stack-allocated by `DispatchRecordUdf()`).
    explicit constexpr BasicContext(Host& host) noexcept : host_(host) {}

    // Returns a lightweight mutable record facade bound to the same `Host&` (valid while `host` lives).
    [[nodiscard]] auto Record() const noexcept -> BasicRecord<Host> { return BasicRecord<Host>{host_}; }

    // Returns a direct reference to the underlying `Host` bridge for low-level ABI or mock access.
    [[nodiscard]] auto HostRef() const noexcept -> Host& { return host_; }

    // Emits a log message at `level` via `Host::Log()` (see `WasmHost::Log()` for UTF-8/1024 B truncation and drop rules).
    auto Log(LogLevel level, std::string_view message) const noexcept -> void { host_.Log(level, message); }

    // Emits a `LogLevel::kError` message via `Log()`.
    auto LogError(std::string_view message) const noexcept -> void { Log(LogLevel::kError, message); }

    // Emits a `LogLevel::kWarn` message via `Log()`.
    auto LogWarn(std::string_view message) const noexcept -> void { Log(LogLevel::kWarn, message); }

    // Emits a `LogLevel::kInfo` message via `Log()`.
    auto LogInfo(std::string_view message) const noexcept -> void { Log(LogLevel::kInfo, message); }

    // Emits a `LogLevel::kDebug` message via `Log()`.
    auto LogDebug(std::string_view message) const noexcept -> void { Log(LogLevel::kDebug, message); }

    // Queries host wall-clock Unix epoch milliseconds via `ReadNowMs()` (see `WasmHost::NowMs()`).
    [[nodiscard]] auto NowMs() const noexcept -> std::expected<std::int64_t, HostError> { return ReadNowMs(host_); }

    // Queries 64 bits of host OS CSPRNG entropy (see `WasmHost::RandomU64()`).
    [[nodiscard]] auto RandomU64() const noexcept -> std::expected<std::uint64_t, HostError> { return host_.RandomU64(); }

   private:
    Host& host_;
};

// Production aliases bound to `WasmHost` for use inside `wasm32-wasip1` UDF modules.
using Record = BasicRecord<WasmHost>;
using Context = BasicContext<WasmHost>;

// Handler accepting `(const BasicContext<Host>&, ArgsView) -> PluginResult`.
template <typename Fn, typename Host>
concept ContextRecordUdfHandler = RecordHostBridge<Host> && std::invocable<Fn, const BasicContext<Host>&, ArgsView> &&
                                  std::same_as<std::invoke_result_t<Fn, const BasicContext<Host>&, ArgsView>, PluginResult>;

// Handler accepting `(ArgsView) -> PluginResult` without accessing the host context.
template <typename Fn>
concept ArgsOnlyRecordUdfHandler = std::invocable<Fn, ArgsView> && std::same_as<std::invoke_result_t<Fn, ArgsView>, PluginResult>;

// Accepted callable signature for `DispatchRecordUdf()`.
template <typename Fn, typename Host>
concept RecordUdfHandler = RecordHostBridge<Host> && (ContextRecordUdfHandler<Fn, Host> || ArgsOnlyRecordUdfHandler<Fn>);

// Dispatches a wire-encoded argument span against any `RecordHostBridge` (e.g., guest unit tests
// using a mock host under Wasmtime, or host-generic logic). Decodes and validates `raw_args` via
// `RunEntry()`.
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

// Dispatches a raw wasm32-wasip1 `(args_ptr, args_len) -> i32` reactor export against `WasmHost`.
// Validates linear-memory bounds, decodes arguments, invokes `fn`, and delivers the result or
// error via `"host"` imports, returning `ToWireCode(PluginStatus)`.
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

// High-level Aerospike stream facade backed by any `StreamHostBridge` (`WasmHost` or mock).
// Borrows `host` without owning it; valid only while `host` lives.
template <StreamHostBridge Host>
class BasicStream {
   public:
    // Binds the stream facade to `host`.
    explicit constexpr BasicStream(Host& host) noexcept : host_(host) {}

    // Returns whether this invocation runs in `StreamScope::kServer` or `StreamScope::kClient`
    // (`HostError::kUnsupported` outside stream calls, `HostError::kTimeout` on deadline expiry).
    [[nodiscard]] auto Scope() const noexcept -> std::expected<StreamScope, HostError> { return host_.StreamScope(); }

    // Pulls the next item (`IsEnd()`, `IsRecord()`, or `IsValue()`). When `IsRecord()` is returned,
    // `BasicStreamContext::Record()` addresses that record until the next `Read()`.
    [[nodiscard]] auto Read() const noexcept -> std::expected<StreamItem, HostError> { return StreamReadNext(host_); }

    // Wire-encodes `value` and emits it to the downstream output stream. Fails with
    // `HostError::kUnsupported` (outside stream calls or unwritable stream), `kInvalidArgument`
    // (`ValidateForAerospike()` failure), `kTooLarge` (wire limit or failed server output write),
    // `kTimeout`, or bridge-specific `kStorageError`.
    [[nodiscard]] auto Write(const Value& value) const noexcept -> std::expected<void, HostError> { return StreamWrite(host_, value); }

   private:
    Host& host_;
};

// Per-invocation stream UDF execution context providing stream I/O, a read-only record cursor,
// leveled logging, and host wall-clock time. Borrows `host`; valid only while `host` lives.
template <RecordStreamHostBridge Host>
class BasicStreamContext {
   public:
    // Binds the stream execution context to `host` (typically stack-allocated by `DispatchStreamUdf()`).
    explicit constexpr BasicStreamContext(Host& host) noexcept : host_(host) {}

    // Returns a lightweight stream facade bound to the same `Host&`.
    [[nodiscard]] auto Stream() const noexcept -> BasicStream<Host> { return BasicStream<Host>{host_}; }

    // Returns a read-only facade bound to the current stream record (valid only while the most
    // recent `Stream().Read()` yielded `StreamItem::IsRecord()`).
    [[nodiscard]] auto Record() const noexcept -> BasicReadOnlyRecord<Host> { return BasicReadOnlyRecord<Host>{host_}; }

    // Returns a direct reference to the underlying `Host` bridge for low-level ABI or mock access.
    [[nodiscard]] auto HostRef() const noexcept -> Host& { return host_; }

    // Emits a log message at `level` via `Host::Log()` (see `WasmHost::Log()` for UTF-8/1024 B truncation and drop rules).
    auto Log(LogLevel level, std::string_view message) const noexcept -> void { host_.Log(level, message); }

    // Emits a `LogLevel::kError` message via `Log()`.
    auto LogError(std::string_view message) const noexcept -> void { Log(LogLevel::kError, message); }

    // Emits a `LogLevel::kWarn` message via `Log()`.
    auto LogWarn(std::string_view message) const noexcept -> void { Log(LogLevel::kWarn, message); }

    // Emits a `LogLevel::kInfo` message via `Log()`.
    auto LogInfo(std::string_view message) const noexcept -> void { Log(LogLevel::kInfo, message); }

    // Emits a `LogLevel::kDebug` message via `Log()`.
    auto LogDebug(std::string_view message) const noexcept -> void { Log(LogLevel::kDebug, message); }

    // Queries host wall-clock Unix epoch milliseconds via `ReadNowMs()` (see `WasmHost::NowMs()`).
    [[nodiscard]] auto NowMs() const noexcept -> std::expected<std::int64_t, HostError> { return ReadNowMs(host_); }

    // Queries 64 bits of host OS CSPRNG entropy (see `WasmHost::RandomU64()`).
    [[nodiscard]] auto RandomU64() const noexcept -> std::expected<std::uint64_t, HostError> { return host_.RandomU64(); }

   private:
    Host& host_;
};

// Production stream aliases bound to `WasmHost` for use inside `wasm32-wasip1` UDF modules.
using ReadOnlyRecord = BasicReadOnlyRecord<WasmHost>;
using Stream = BasicStream<WasmHost>;
using StreamContext = BasicStreamContext<WasmHost>;

// Stream handler accepting `(const BasicStreamContext<Host>&, ArgsView) -> StreamResult`.
template <typename Fn, typename Host>
concept ContextArgsStreamUdfHandler = RecordStreamHostBridge<Host> && std::invocable<Fn, const BasicStreamContext<Host>&, ArgsView> &&
                                      std::same_as<std::invoke_result_t<Fn, const BasicStreamContext<Host>&, ArgsView>, StreamResult>;

// Stream handler accepting `(const BasicStreamContext<Host>&) -> StreamResult` (ignoring arguments).
template <typename Fn, typename Host>
concept ContextOnlyStreamUdfHandler = RecordStreamHostBridge<Host> && std::invocable<Fn, const BasicStreamContext<Host>&> &&
                                      std::same_as<std::invoke_result_t<Fn, const BasicStreamContext<Host>&>, StreamResult>;

// Accepted callable signature for `DispatchStreamUdf()`.
template <typename Fn, typename Host>
concept StreamUdfHandler = RecordStreamHostBridge<Host> && (ContextArgsStreamUdfHandler<Fn, Host> || ContextOnlyStreamUdfHandler<Fn, Host>);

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

// Dispatches a wire-encoded argument span for a stream UDF against any `RecordStreamHostBridge`
// (e.g., guest unit tests using a mock host). Decodes and validates `raw_args` via `RunEntry()`,
// delivering `Value::Null()` on success.
template <RecordStreamHostBridge Host, typename Fn>
    requires StreamUdfHandler<Fn, Host>
[[nodiscard]] auto DispatchStreamUdf(Host& host, std::span<const std::byte> raw_args, Fn&& fn) noexcept -> PluginStatus {
    return RunEntry(host, raw_args, [&host, &fn](const ValueList& args) -> PluginResult {
        return sdk_detail::InvokeStreamHandler(host, args, std::forward<Fn>(fn));
    });
}

// Dispatches a raw wasm32-wasip1 `(args_ptr, args_len) -> i32` stream UDF reactor export against
// `WasmHost`. Delivers `Value::Null()` as the entry return value on success and returns
// `ToWireCode(PluginStatus)`.
template <typename Fn>
    requires StreamUdfHandler<Fn, WasmHost>
[[nodiscard]] auto DispatchStreamUdf(const std::byte* args_ptr, std::size_t args_len, Fn&& fn) noexcept -> std::int32_t {
    WasmHost host;
    return ToWireCode(RunEntryRaw(host, args_ptr, args_len, [&host, &fn](const ValueList& args) -> PluginResult {
        return sdk_detail::InvokeStreamHandler(host, args, std::forward<Fn>(fn));
    }));
}

}  // namespace aerospike::wasm::sdk
