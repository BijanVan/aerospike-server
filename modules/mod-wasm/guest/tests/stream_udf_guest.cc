#include "stream_udf_guest.h"

#include <cstddef>
#include <cstdint>
#include <expected>
#include <functional>
#include <limits>
#include <map>
#include <optional>
#include <string>
#include <string_view>
#include <utility>

#include "aerospike_udf.h"
#include "host_abi.h"
#include "plugin_abi.h"
#include "wire_value.h"

namespace {

namespace sdk = aerospike::wasm::sdk;

using aerospike::wasm::Encode;
using aerospike::wasm::EncodedValueBuffer;
using aerospike::wasm::HostError;
using aerospike::wasm::StreamScope;
using aerospike::wasm::Value;
using aerospike::wasm::ValueList;
using aerospike::wasm::ValueMap;
using aerospike::wasm::WasmHost;

auto SlotCallCounter() noexcept -> std::int64_t& {
    static std::int64_t counter = 0;
    return counter;
}

auto SpinSink() noexcept -> volatile std::uint64_t& {
    static volatile std::uint64_t sink = 0ULL;
    return sink;
}

[[nodiscard]] auto CheckedAddI64(std::int64_t lhs, std::int64_t rhs) noexcept -> std::expected<std::int64_t, sdk::PluginError> {
    if ((rhs > 0 && lhs > std::numeric_limits<std::int64_t>::max() - rhs) ||
        (rhs < 0 && lhs < std::numeric_limits<std::int64_t>::min() - rhs)) {
        return sdk::DomainError("integer overflow");
    }
    return lhs + rhs;
}

[[nodiscard]] auto ReadRecordInt64Bin(const sdk::StreamContext& ctx, std::string_view bin_name)
    -> std::expected<std::optional<std::int64_t>, sdk::PluginError> {
    const auto bin = ctx.Record().TryGetBin(bin_name);
    if (!bin.has_value()) {
        return sdk::HostFailure("rec_get_bin", bin.error());
    }
    if (!bin->has_value()) {
        return std::optional<std::int64_t>{std::nullopt};
    }
    if (const std::int64_t* num = (*bin)->AsInt64(); num != nullptr) {
        return std::optional<std::int64_t>{*num};
    }
    return std::optional<std::int64_t>{std::nullopt};
}

[[nodiscard]] auto ExtractInt64FromStreamItem(const sdk::StreamContext& ctx, const sdk::StreamItem& item, std::string_view bin_name)
    -> std::expected<std::optional<std::int64_t>, sdk::PluginError> {
    if (item.IsRecord()) {
        return ReadRecordInt64Bin(ctx, bin_name);
    }
    if (const Value* val = item.ValuePtr(); val != nullptr) {
        if (const std::int64_t* num = val->AsInt64(); num != nullptr) {
            return std::optional<std::int64_t>{*num};
        }
    }
    return std::optional<std::int64_t>{std::nullopt};
}

[[nodiscard]] auto RunSumBin(const sdk::StreamContext& ctx, sdk::ArgsView args) -> sdk::StreamResult {
    const auto scope = ctx.Stream().Scope();
    if (!scope.has_value()) {
        return sdk::HostFailure("stream_scope", scope.error());
    }

    std::string_view bin_name;
    if (*scope == StreamScope::kServer) {
        if (const auto count_ok = args.RequireCount(1U); !count_ok.has_value()) {
            return std::unexpected(count_ok.error());
        }
        const auto name = args.RequireString(0U);
        if (!name.has_value()) {
            return std::unexpected(name.error());
        }
        bin_name = *name;
    }

    std::int64_t total = 0;
    std::int64_t count = 0;
    while (true) {
        auto item = ctx.Stream().Read();
        if (!item.has_value()) {
            return sdk::HostFailure("stream_read", item.error());
        }
        if (item->IsEnd()) {
            break;
        }
        const auto num = ExtractInt64FromStreamItem(ctx, *item, bin_name);
        if (!num.has_value()) {
            return std::unexpected(num.error());
        }
        if (num->has_value()) {
            const auto sum = CheckedAddI64(total, **num);
            if (!sum.has_value()) {
                return std::unexpected(sum.error());
            }
            total = *sum;
            ++count;
        }
    }

    if (count > 0) {
        if (const auto wr = ctx.Stream().Write(Value::Int64(total)); !wr.has_value()) {
            return sdk::HostFailure("stream_write", wr.error());
        }
    }
    return {};
}

[[nodiscard]] auto EmitFilteredRecord(const sdk::StreamContext& ctx, std::string_view bin_name, std::int64_t threshold)
    -> sdk::StreamResult {
    const auto num = ReadRecordInt64Bin(ctx, bin_name);
    if (!num.has_value()) {
        return std::unexpected(num.error());
    }
    if (num->has_value() && **num > threshold) {
        if (const auto wr = ctx.Stream().Write(Value::Int64(**num)); !wr.has_value()) {
            return sdk::HostFailure("stream_write", wr.error());
        }
    }
    return {};
}

[[nodiscard]] auto RunFilterGt(const sdk::StreamContext& ctx, sdk::ArgsView args) -> sdk::StreamResult {
    const auto scope = ctx.Stream().Scope();
    if (!scope.has_value()) {
        return sdk::HostFailure("stream_scope", scope.error());
    }

    std::string_view bin_name;
    std::int64_t threshold = 0;
    if (*scope == StreamScope::kServer) {
        if (const auto count_ok = args.RequireCount(2U); !count_ok.has_value()) {
            return std::unexpected(count_ok.error());
        }
        const auto name = args.RequireString(0U);
        const auto limit = args.RequireInt64(1U);
        if (!name.has_value()) {
            return std::unexpected(name.error());
        }
        if (!limit.has_value()) {
            return std::unexpected(limit.error());
        }
        bin_name = *name;
        threshold = *limit;
    }

    while (true) {
        auto item = ctx.Stream().Read();
        if (!item.has_value()) {
            return sdk::HostFailure("stream_read", item.error());
        }
        if (item->IsEnd()) {
            break;
        }
        if (item->IsRecord()) {
            if (const auto emit = EmitFilteredRecord(ctx, bin_name, threshold); !emit.has_value()) {
                return std::unexpected(emit.error());
            }
            continue;
        }
        if (const Value* val = item->ValuePtr(); val != nullptr) {
            if (const auto wr = ctx.Stream().Write(*val); !wr.has_value()) {
                return sdk::HostFailure("stream_write", wr.error());
            }
        }
    }
    return {};
}

using GroupTotals = std::map<std::string, std::int64_t, std::less<>>;

struct GroupBinSpec {
    std::string_view group_bin;
    std::string_view val_bin;
};

[[nodiscard]] auto AccumulateRecordGroup(const sdk::StreamContext& ctx, GroupBinSpec spec, GroupTotals& totals) -> sdk::StreamResult {
    const auto g_val = ctx.Record().TryGetBin(spec.group_bin);
    if (!g_val.has_value()) {
        return sdk::HostFailure("rec_get_bin", g_val.error());
    }
    const auto v_val = ReadRecordInt64Bin(ctx, spec.val_bin);
    if (!v_val.has_value()) {
        return std::unexpected(v_val.error());
    }
    if (g_val->has_value() && v_val->has_value()) {
        if (const std::string* key = (*g_val)->AsString(); key != nullptr) {
            std::int64_t& bucket = totals[*key];
            const auto sum = CheckedAddI64(bucket, **v_val);
            if (!sum.has_value()) {
                return std::unexpected(sum.error());
            }
            bucket = *sum;
        }
    }
    return {};
}

[[nodiscard]] auto MergePartialGroupMap(const Value& value, GroupTotals& totals) -> sdk::StreamResult {
    const ValueMap* partial = value.AsMap();
    if (partial == nullptr) {
        return {};
    }
    for (const auto& entry : partial->Entries()) {
        const std::string* key = entry.Key().AsString();
        const std::int64_t* num = entry.EntryValue().AsInt64();
        if (key != nullptr && num != nullptr) {
            std::int64_t& bucket = totals[*key];
            const auto sum = CheckedAddI64(bucket, *num);
            if (!sum.has_value()) {
                return std::unexpected(sum.error());
            }
            bucket = *sum;
        }
    }
    return {};
}

[[nodiscard]] auto ParseGroupBinSpec(StreamScope scope, sdk::ArgsView args) -> std::expected<GroupBinSpec, sdk::PluginError> {
    if (scope != StreamScope::kServer) {
        return GroupBinSpec{};
    }
    if (const auto count_ok = args.RequireCount(2U); !count_ok.has_value()) {
        return std::unexpected(count_ok.error());
    }
    const auto g = args.RequireString(0U);
    const auto v = args.RequireString(1U);
    if (!g.has_value()) {
        return std::unexpected(g.error());
    }
    if (!v.has_value()) {
        return std::unexpected(v.error());
    }
    return GroupBinSpec{.group_bin = *g, .val_bin = *v};
}

[[nodiscard]] auto RunGroupSum(const sdk::StreamContext& ctx, sdk::ArgsView args) -> sdk::StreamResult {
    const auto scope = ctx.Stream().Scope();
    if (!scope.has_value()) {
        return sdk::HostFailure("stream_scope", scope.error());
    }
    const auto spec = ParseGroupBinSpec(*scope, args);
    if (!spec.has_value()) {
        return std::unexpected(spec.error());
    }

    GroupTotals totals;
    while (true) {
        auto item = ctx.Stream().Read();
        if (!item.has_value()) {
            return sdk::HostFailure("stream_read", item.error());
        }
        if (item->IsEnd()) {
            break;
        }
        if (item->IsRecord()) {
            if (const auto acc = AccumulateRecordGroup(ctx, *spec, totals); !acc.has_value()) {
                return std::unexpected(acc.error());
            }
            continue;
        }
        if (const Value* val = item->ValuePtr(); val != nullptr) {
            if (const auto merged = MergePartialGroupMap(*val, totals); !merged.has_value()) {
                return std::unexpected(merged.error());
            }
        }
    }

    if (!totals.empty()) {
        ValueMap out_map;
        for (const auto& [k, sum] : totals) {
            out_map.EmplaceBack(Value::String(k), Value::Int64(sum));
        }
        if (const auto wr = ctx.Stream().Write(Value::Map(std::move(out_map))); !wr.has_value()) {
            return sdk::HostFailure("stream_write", wr.error());
        }
    }
    return {};
}

[[nodiscard]] auto RunRecordMetaEmit(const sdk::StreamContext& ctx) -> sdk::StreamResult {
    while (true) {
        auto item = ctx.Stream().Read();
        if (!item.has_value()) {
            return sdk::HostFailure("stream_read", item.error());
        }
        if (item->IsEnd()) {
            break;
        }
        if (const Value* val = item->ValuePtr(); val != nullptr) {
            if (const auto wr = ctx.Stream().Write(*val); !wr.has_value()) {
                return sdk::HostFailure("stream_write", wr.error());
            }
            continue;
        }

        const auto rec = ctx.Record();
        const auto num_bins = rec.NumBins();
        const auto bin_names = rec.BinNames();
        auto key = rec.TryKey();
        const auto digest = rec.DigestBytes();
        const auto set_name = rec.TrySetName();
        const auto gen = rec.Generation();
        const auto ttl = rec.Ttl();
        const auto lut = rec.LastUpdateTimeMs();
        const auto size = rec.Size();
        if (!num_bins.has_value() || !bin_names.has_value() || !key.has_value() || !digest.has_value() || !set_name.has_value() ||
            !gen.has_value() || !ttl.has_value() || !lut.has_value() || !size.has_value()) {
            return sdk::DomainError("failed to inspect stream record metadata");
        }

        ValueList names_list;
        for (const std::string& name : *bin_names) {
            names_list.PushBack(Value::String(name));
        }

        ValueMap summary;
        summary.EmplaceBack(Value::String("num_bins"), Value::Int64(static_cast<std::int64_t>(*num_bins)));
        summary.EmplaceBack(Value::String("bin_names"), Value::List(std::move(names_list)));
        summary.EmplaceBack(Value::String("key"), key->has_value() ? std::move(**key) : Value::Null());
        summary.EmplaceBack(Value::String("digest_len"), Value::Int64(static_cast<std::int64_t>(digest->size())));
        summary.EmplaceBack(Value::String("setname"), set_name->has_value() ? Value::String(**set_name) : Value::Null());
        summary.EmplaceBack(Value::String("gen"), Value::Int64(static_cast<std::int64_t>(*gen)));
        summary.EmplaceBack(Value::String("ttl"), Value::Int64(static_cast<std::int64_t>(*ttl)));
        summary.EmplaceBack(Value::String("lut"), Value::Int64(static_cast<std::int64_t>(*lut)));
        summary.EmplaceBack(Value::String("size"), Value::Int64(static_cast<std::int64_t>(*size)));

        if (const auto wr = ctx.Stream().Write(Value::Map(std::move(summary))); !wr.has_value()) {
            return sdk::HostFailure("stream_write", wr.error());
        }
    }
    return {};
}

[[nodiscard]] auto RunEchoValues(const sdk::StreamContext& ctx) -> sdk::StreamResult {
    while (true) {
        auto item = ctx.Stream().Read();
        if (!item.has_value()) {
            return sdk::HostFailure("stream_read", item.error());
        }
        if (item->IsEnd()) {
            break;
        }
        if (const Value* val = item->ValuePtr(); val != nullptr) {
            if (const auto wr = ctx.Stream().Write(*val); !wr.has_value()) {
                return sdk::HostFailure("stream_write", wr.error());
            }
        }
    }
    return {};
}

[[nodiscard]] auto RunProbeStreamGuards(const sdk::StreamContext& ctx) -> sdk::StreamResult {
    const auto scope = ctx.Stream().Scope();
    if (!scope.has_value()) {
        return sdk::HostFailure("stream_scope", scope.error());
    }
    if (*scope == StreamScope::kClient) {
        return RunEchoValues(ctx);
    }

    const auto before_read = ctx.Record().GetBin("v");
    const bool before_not_found = (!before_read.has_value() && before_read.error() == HostError::kNotFound);

    EncodedValueBuffer encoded_one;
    if (const auto enc = Encode(Value::Int64(1), encoded_one); !enc.has_value()) {
        return sdk::DomainError("failed to encode probe payload");
    }

    bool saw_record = false;
    bool set_bin_unsupported = false;
    bool remove_bin_unsupported = false;
    bool set_ttl_unsupported = false;
    bool drop_key_unsupported = false;
    bool update_unsupported = false;
    bool exists_unsupported = false;

    while (true) {
        auto item = ctx.Stream().Read();
        if (!item.has_value()) {
            return sdk::HostFailure("stream_read", item.error());
        }
        if (item->IsEnd()) {
            break;
        }
        if (item->IsRecord() && !saw_record) {
            saw_record = true;
            const auto set_res = WasmHost::RecSetBinRaw("v", encoded_one.Bytes());
            const auto rm_res = WasmHost::RecRemoveBin("v");
            const auto ttl_res = WasmHost::RecSetTtl(60U);
            const auto drop_res = WasmHost::RecDropKey();
            const auto upd_res = WasmHost::AerospikeUpdate();
            const auto ex_res = WasmHost::AerospikeExists();

            set_bin_unsupported = (!set_res.has_value() && set_res.error() == HostError::kUnsupported);
            remove_bin_unsupported = (!rm_res.has_value() && rm_res.error() == HostError::kUnsupported);
            set_ttl_unsupported = (!ttl_res.has_value() && ttl_res.error() == HostError::kUnsupported);
            drop_key_unsupported = (!drop_res.has_value() && drop_res.error() == HostError::kUnsupported);
            update_unsupported = (!upd_res.has_value() && upd_res.error() == HostError::kUnsupported);
            exists_unsupported = (!ex_res.has_value() && ex_res.error() == HostError::kUnsupported);
        }
    }

    const auto after_end = ctx.Record().GetBin("v");
    const bool after_not_found = (!after_end.has_value() && after_end.error() == HostError::kNotFound);

    ValueMap report;
    report.EmplaceBack(Value::String("before_not_found"), Value::Bool(before_not_found));
    report.EmplaceBack(Value::String("saw_record"), Value::Bool(saw_record));
    report.EmplaceBack(Value::String("set_bin_unsupported"), Value::Bool(set_bin_unsupported));
    report.EmplaceBack(Value::String("remove_bin_unsupported"), Value::Bool(remove_bin_unsupported));
    report.EmplaceBack(Value::String("set_ttl_unsupported"), Value::Bool(set_ttl_unsupported));
    report.EmplaceBack(Value::String("drop_key_unsupported"), Value::Bool(drop_key_unsupported));
    report.EmplaceBack(Value::String("update_unsupported"), Value::Bool(update_unsupported));
    report.EmplaceBack(Value::String("exists_unsupported"), Value::Bool(exists_unsupported));
    report.EmplaceBack(Value::String("after_not_found"), Value::Bool(after_not_found));

    if (const auto wr = ctx.Stream().Write(Value::Map(std::move(report))); !wr.has_value()) {
        return sdk::HostFailure("stream_write", wr.error());
    }
    return {};
}

[[nodiscard]] auto RunStreamSlotCounter(const sdk::StreamContext& ctx) -> sdk::StreamResult {
    const auto scope = ctx.Stream().Scope();
    if (!scope.has_value()) {
        return sdk::HostFailure("stream_scope", scope.error());
    }
    if (*scope == StreamScope::kClient) {
        return RunEchoValues(ctx);
    }

    const std::int64_t call_num = ++SlotCallCounter();
    std::int64_t records = 0;
    while (true) {
        auto item = ctx.Stream().Read();
        if (!item.has_value()) {
            return sdk::HostFailure("stream_read", item.error());
        }
        if (item->IsEnd()) {
            break;
        }
        ++records;
    }

    ValueMap result;
    result.EmplaceBack(Value::String("calls"), Value::Int64(call_num));
    result.EmplaceBack(Value::String("records"), Value::Int64(records));
    if (const auto wr = ctx.Stream().Write(Value::Map(std::move(result))); !wr.has_value()) {
        return sdk::HostFailure("stream_write", wr.error());
    }
    return {};
}

[[nodiscard]] auto RunStreamTrap(const sdk::StreamContext& ctx) -> sdk::StreamResult {
    if (const auto first = ctx.Stream().Read(); !first.has_value()) {
        return sdk::HostFailure("stream_read", first.error());
    }
    __builtin_trap();
}

[[nodiscard]] auto RunStreamDomainError(const sdk::StreamContext& ctx, sdk::ArgsView args) -> sdk::StreamResult {
    if (const auto first = ctx.Stream().Read(); !first.has_value()) {
        return sdk::HostFailure("stream_read", first.error());
    }
    if (args.Empty()) {
        return sdk::DomainError("stream domain failure");
    }
    const auto msg = args.RequireString(0U);
    if (!msg.has_value()) {
        return std::unexpected(msg.error());
    }
    return sdk::DomainError(std::string{*msg});
}

[[nodiscard]] auto RunStreamSpin(const sdk::StreamContext& ctx, sdk::ArgsView args) -> sdk::StreamResult {
    if (const auto count_ok = args.RequireCount(1U); !count_ok.has_value()) {
        return std::unexpected(count_ok.error());
    }
    const auto iters = args.RequireInt64(0U);
    if (!iters.has_value()) {
        return std::unexpected(iters.error());
    }
    if (*iters < 0) {
        return sdk::InvalidArgs("iterations must be non-negative");
    }
    ctx.LogInfo("stream_spin_start");
    constexpr std::uint64_t spin_multiplier = 6364136223846793005ULL;
    volatile std::uint64_t& sink = SpinSink();
    std::uint64_t acc = sink;
    for (std::int64_t i = 0; i < *iters; ++i) {
        acc = (acc * spin_multiplier) + static_cast<std::uint64_t>(i) + 1ULL;
        sink = acc;
    }
    return {};
}

[[nodiscard]] auto RunStreamOversizedWrite(const sdk::StreamContext& ctx, sdk::ArgsView args) -> sdk::StreamResult {
    const auto scope = ctx.Stream().Scope();
    if (!scope.has_value()) {
        return sdk::HostFailure("stream_scope", scope.error());
    }
    if (*scope == StreamScope::kClient) {
        return RunEchoValues(ctx);
    }
    if (const auto count_ok = args.RequireCount(1U); !count_ok.has_value()) {
        return std::unexpected(count_ok.error());
    }
    const auto byte_count = args.RequireInt64(0U);
    if (!byte_count.has_value()) {
        return std::unexpected(byte_count.error());
    }
    if (*byte_count < 0 || std::cmp_greater(*byte_count, std::numeric_limits<std::size_t>::max())) {
        return sdk::InvalidArgs("byte_count out of range");
    }

    while (true) {
        auto item = ctx.Stream().Read();
        if (!item.has_value()) {
            return sdk::HostFailure("stream_read", item.error());
        }
        if (item->IsEnd()) {
            break;
        }
    }

    std::string payload(static_cast<std::size_t>(*byte_count), 'x');
    if (const auto wr = ctx.Stream().Write(Value::String(std::move(payload))); !wr.has_value()) {
        return sdk::HostFailure("stream_write", wr.error());
    }
    return {};
}

[[nodiscard]] auto RunStreamWriteCount(const sdk::StreamContext& ctx, sdk::ArgsView args) -> sdk::StreamResult {
    if (const auto count_ok = args.RequireCount(1U); !count_ok.has_value()) {
        return std::unexpected(count_ok.error());
    }
    const auto count = args.RequireInt64(0U);
    if (!count.has_value()) {
        return std::unexpected(count.error());
    }
    if (*count < 0) {
        return sdk::InvalidArgs("count must be non-negative");
    }

    while (true) {
        auto item = ctx.Stream().Read();
        if (!item.has_value()) {
            return sdk::HostFailure("stream_read", item.error());
        }
        if (item->IsEnd()) {
            break;
        }
    }

    for (std::int64_t i = 0; i < *count; ++i) {
        if (const auto wr = ctx.Stream().Write(Value::Int64(i)); !wr.has_value()) {
            return sdk::HostFailure("stream_write", wr.error());
        }
    }
    return {};
}

}  // namespace

auto SumBin(const std::byte* args_ptr, std::size_t args_len) noexcept -> std::int32_t {
    return sdk::DispatchStreamUdf(args_ptr, args_len, RunSumBin);
}

auto FilterGt(const std::byte* args_ptr, std::size_t args_len) noexcept -> std::int32_t {
    return sdk::DispatchStreamUdf(args_ptr, args_len, RunFilterGt);
}

auto GroupSum(const std::byte* args_ptr, std::size_t args_len) noexcept -> std::int32_t {
    return sdk::DispatchStreamUdf(args_ptr, args_len, RunGroupSum);
}

auto RecordMetaEmit(const std::byte* args_ptr, std::size_t args_len) noexcept -> std::int32_t {
    return sdk::DispatchStreamUdf(args_ptr, args_len, RunRecordMetaEmit);
}

auto EchoValues(const std::byte* args_ptr, std::size_t args_len) noexcept -> std::int32_t {
    return sdk::DispatchStreamUdf(args_ptr, args_len, RunEchoValues);
}

auto ProbeStreamGuards(const std::byte* args_ptr, std::size_t args_len) noexcept -> std::int32_t {
    return sdk::DispatchStreamUdf(args_ptr, args_len, RunProbeStreamGuards);
}

auto StreamSlotCounter(const std::byte* args_ptr, std::size_t args_len) noexcept -> std::int32_t {
    return sdk::DispatchStreamUdf(args_ptr, args_len, RunStreamSlotCounter);
}

auto StreamTrap(const std::byte* args_ptr, std::size_t args_len) noexcept -> std::int32_t {
    return sdk::DispatchStreamUdf(args_ptr, args_len, RunStreamTrap);
}

auto StreamDomainError(const std::byte* args_ptr, std::size_t args_len) noexcept -> std::int32_t {
    return sdk::DispatchStreamUdf(args_ptr, args_len, RunStreamDomainError);
}

auto StreamSpin(const std::byte* args_ptr, std::size_t args_len) noexcept -> std::int32_t {
    return sdk::DispatchStreamUdf(args_ptr, args_len, RunStreamSpin);
}

auto StreamOversizedWrite(const std::byte* args_ptr, std::size_t args_len) noexcept -> std::int32_t {
    return sdk::DispatchStreamUdf(args_ptr, args_len, RunStreamOversizedWrite);
}

auto StreamWriteCount(const std::byte* args_ptr, std::size_t args_len) noexcept -> std::int32_t {
    return sdk::DispatchStreamUdf(args_ptr, args_len, RunStreamWriteCount);
}
