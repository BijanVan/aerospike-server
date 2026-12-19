#include "record_udf_guest.h"

#include <cstddef>
#include <cstdint>
#include <expected>
#include <limits>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "host_abi.h"
#include "plugin_abi.h"
#include "plugin_entry.h"
#include "wire_value.h"

namespace {

using aerospike::wasm::HostError;
using aerospike::wasm::LogLevel;
using aerospike::wasm::PluginError;
using aerospike::wasm::PluginResult;
using aerospike::wasm::PluginStatus;
using aerospike::wasm::RecBinNames;
using aerospike::wasm::RecDigest;
using aerospike::wasm::RecGetBin;
using aerospike::wasm::RecKey;
using aerospike::wasm::RecSetBin;
using aerospike::wasm::RecSetName;
using aerospike::wasm::RunEntryRaw;
using aerospike::wasm::ToString;
using aerospike::wasm::ToWireCode;
using aerospike::wasm::Value;
using aerospike::wasm::ValueList;
using aerospike::wasm::ValueMap;
using aerospike::wasm::WasmHost;

constexpr std::uint64_t kSpinMixConstant = 0x9E37'79B9'7F4A'7C15ULL;
constexpr std::uint64_t kPositiveI64Mask = 0x7FFF'FFFF'FFFF'FFFFULL;

[[nodiscard]] auto MakeHostPluginError(HostError err) -> PluginError {
    return PluginError{.status = PluginStatus::kHostError, .message = std::string{ToString(err)}};
}

[[nodiscard]] auto ReadCurrentIntBin(WasmHost& host, std::string_view bin_name, bool exists) -> std::expected<std::int64_t, PluginError> {
    if (!exists) {
        return std::int64_t{0};
    }
    const auto existing = RecGetBin(host, bin_name);
    if (!existing.has_value()) {
        if (existing.error() == HostError::kNotFound) {
            return std::int64_t{0};
        }
        return std::unexpected(MakeHostPluginError(existing.error()));
    }
    const std::int64_t* num = existing->AsInt64();
    if (num == nullptr) {
        return std::unexpected(PluginError{.status = PluginStatus::kDomainError, .message = "existing bin is not an integer"});
    }
    return *num;
}

[[nodiscard]] auto CheckedAddI64(std::int64_t base, std::int64_t delta) -> std::expected<std::int64_t, PluginError> {
    if ((delta > 0 && base > std::numeric_limits<std::int64_t>::max() - delta) ||
        (delta < 0 && base < std::numeric_limits<std::int64_t>::min() - delta)) {
        return std::unexpected(PluginError{.status = PluginStatus::kDomainError, .message = "integer overflow"});
    }
    return base + delta;
}

}  // namespace

auto Echo(const std::byte* args_ptr, std::size_t args_len) noexcept -> std::int32_t {
    WasmHost host;
    return ToWireCode(RunEntryRaw(host, args_ptr, args_len, [](const ValueList& args) -> PluginResult {
        if (args.Empty()) {
            return Value::Null();
        }
        return args.Items().front();
    }));
}

auto BumpSlotCounter(const std::byte* args_ptr, std::size_t args_len) noexcept -> std::int32_t {
    WasmHost host;
    static std::int64_t slot_counter = 0;
    return ToWireCode(RunEntryRaw(host, args_ptr, args_len, [](const ValueList& /*args*/) -> PluginResult {
        ++slot_counter;
        return Value::Int64(slot_counter);
    }));
}

auto IncrementBin(const std::byte* args_ptr, std::size_t args_len) noexcept -> std::int32_t {
    WasmHost host;
    return ToWireCode(RunEntryRaw(host, args_ptr, args_len, [&host](const ValueList& args) -> PluginResult {
        if (args.Size() != 2U) {
            return std::unexpected(PluginError{.status = PluginStatus::kInvalidArgs, .message = "expected (bin_name, delta)"});
        }
        const std::string* bin_name = args.Items().at(0U).AsString();
        const std::int64_t* delta = args.Items().at(1U).AsInt64();
        if (bin_name == nullptr || delta == nullptr) {
            return std::unexpected(PluginError{.status = PluginStatus::kInvalidArgs, .message = "invalid argument types"});
        }

        const auto exists = WasmHost::AerospikeExists();
        if (!exists.has_value()) {
            return std::unexpected(MakeHostPluginError(exists.error()));
        }

        const auto current = ReadCurrentIntBin(host, *bin_name, *exists);
        if (!current.has_value()) {
            return std::unexpected(current.error());
        }
        const auto updated = CheckedAddI64(*current, *delta);
        if (!updated.has_value()) {
            return std::unexpected(updated.error());
        }

        if (const auto set_ok = RecSetBin(host, *bin_name, Value::Int64(*updated)); !set_ok.has_value()) {
            return std::unexpected(MakeHostPluginError(set_ok.error()));
        }

        const auto commit_ok = *exists ? WasmHost::AerospikeUpdate() : WasmHost::AerospikeCreate();
        if (!commit_ok.has_value()) {
            return std::unexpected(MakeHostPluginError(commit_ok.error()));
        }
        WasmHost::Log(LogLevel::kInfo, "incremented bin");
        return Value::Int64(*updated);
    }));
}

auto RecordSummary(const std::byte* args_ptr, std::size_t args_len) noexcept -> std::int32_t {
    WasmHost host;
    return ToWireCode(RunEntryRaw(host, args_ptr, args_len, [&host](const ValueList& /*args*/) -> PluginResult {
        const auto gen = WasmHost::RecGen();
        if (!gen.has_value()) {
            return std::unexpected(MakeHostPluginError(gen.error()));
        }
        const auto ttl = WasmHost::RecTtl();
        if (!ttl.has_value()) {
            return std::unexpected(MakeHostPluginError(ttl.error()));
        }
        const auto size = WasmHost::RecSize();
        if (!size.has_value()) {
            return std::unexpected(MakeHostPluginError(size.error()));
        }
        const auto lut = WasmHost::RecLastUpdateTimeMs();
        if (!lut.has_value()) {
            return std::unexpected(MakeHostPluginError(lut.error()));
        }
        const auto num_bins = WasmHost::RecNumBins();
        if (!num_bins.has_value()) {
            return std::unexpected(MakeHostPluginError(num_bins.error()));
        }
        const auto digest = RecDigest(host);
        if (!digest.has_value()) {
            return std::unexpected(MakeHostPluginError(digest.error()));
        }
        const auto names = RecBinNames(host);
        if (!names.has_value()) {
            return std::unexpected(MakeHostPluginError(names.error()));
        }

        ValueMap out;
        out.EmplaceBack(Value::String("gen"), Value::Int64(static_cast<std::int64_t>(*gen)));
        out.EmplaceBack(Value::String("ttl"), Value::Int64(static_cast<std::int64_t>(*ttl)));
        out.EmplaceBack(Value::String("size"), Value::Int64(static_cast<std::int64_t>(*size)));
        out.EmplaceBack(Value::String("lut"), Value::Int64(static_cast<std::int64_t>(*lut)));
        out.EmplaceBack(Value::String("num_bins"), Value::Int64(static_cast<std::int64_t>(*num_bins)));
        out.EmplaceBack(Value::String("digest"), Value::Blob(std::vector<std::byte>{digest->begin(), digest->end()}));

        ValueList list;
        for (const std::string& name : *names) {
            list.PushBack(Value::String(name));
        }
        out.EmplaceBack(Value::String("bin_names"), Value::List(std::move(list)));

        if (const auto setname = RecSetName(host); setname.has_value()) {
            out.EmplaceBack(Value::String("setname"), Value::String(*setname));
        } else if (setname.error() != HostError::kNotFound) {
            return std::unexpected(MakeHostPluginError(setname.error()));
        }

        if (auto key = RecKey(host); key.has_value()) {
            out.EmplaceBack(Value::String("key"), std::move(*key));
        } else if (key.error() != HostError::kNotFound) {
            return std::unexpected(MakeHostPluginError(key.error()));
        }

        return Value::Map(std::move(out));
    }));
}

auto RemoveBinAndUpdate(const std::byte* args_ptr, std::size_t args_len) noexcept -> std::int32_t {
    WasmHost host;
    return ToWireCode(RunEntryRaw(host, args_ptr, args_len, [](const ValueList& args) -> PluginResult {
        if (args.Size() != 1U) {
            return std::unexpected(PluginError{.status = PluginStatus::kInvalidArgs, .message = "expected (bin_name)"});
        }
        const std::string* bin_name = args.Items().at(0U).AsString();
        if (bin_name == nullptr) {
            return std::unexpected(PluginError{.status = PluginStatus::kInvalidArgs, .message = "bin_name must be string"});
        }
        if (const auto rm_ok = WasmHost::RecRemoveBin(*bin_name); !rm_ok.has_value()) {
            return std::unexpected(MakeHostPluginError(rm_ok.error()));
        }
        if (const auto upd_ok = WasmHost::AerospikeUpdate(); !upd_ok.has_value()) {
            return std::unexpected(MakeHostPluginError(upd_ok.error()));
        }
        return Value::Bool(true);
    }));
}

auto BusySpin(const std::byte* args_ptr, std::size_t args_len) noexcept -> std::int32_t {
    WasmHost host;
    return ToWireCode(RunEntryRaw(host, args_ptr, args_len, [](const ValueList& args) -> PluginResult {
        if (args.Size() != 1U) {
            return std::unexpected(PluginError{.status = PluginStatus::kInvalidArgs, .message = "expected (iterations)"});
        }
        const std::int64_t* iterations = args.Items().at(0U).AsInt64();
        if (iterations == nullptr || *iterations < 0) {
            return std::unexpected(PluginError{.status = PluginStatus::kInvalidArgs, .message = "iterations must be >= 0"});
        }
        std::uint64_t acc = 0ULL;
        for (std::int64_t i = 0; i < *iterations; ++i) {
            acc += static_cast<std::uint64_t>(i) ^ kSpinMixConstant;
        }
        return Value::Int64(static_cast<std::int64_t>(acc & kPositiveI64Mask));
    }));
}

auto TrapNow(const std::byte* /*args_ptr*/, std::size_t /*args_len*/) noexcept -> std::int32_t { __builtin_trap(); }

auto GrowMemoryPages(const std::byte* args_ptr, std::size_t args_len) noexcept -> std::int32_t {
    WasmHost host;
    return ToWireCode(RunEntryRaw(host, args_ptr, args_len, [](const ValueList& args) -> PluginResult {
        if (args.Size() != 1U) {
            return std::unexpected(PluginError{.status = PluginStatus::kInvalidArgs, .message = "expected (pages)"});
        }
        const std::int64_t* pages = args.Items().at(0U).AsInt64();
        if (pages == nullptr || *pages < 0 || std::cmp_greater(*pages, std::numeric_limits<std::size_t>::max())) {
            return std::unexpected(PluginError{.status = PluginStatus::kInvalidArgs, .message = "pages out of range"});
        }
        const std::size_t prev_pages = __builtin_wasm_memory_grow(0, static_cast<std::size_t>(*pages));
        if (prev_pages == std::numeric_limits<std::size_t>::max()) {
            return std::unexpected(PluginError{.status = PluginStatus::kDomainError, .message = "memory.grow failed"});
        }
        return Value::Int64(static_cast<std::int64_t>(prev_pages));
    }));
}
