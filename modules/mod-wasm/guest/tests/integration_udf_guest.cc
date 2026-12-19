#include "integration_udf_guest.h"

#include <array>
#include <charconv>
#include <cstddef>
#include <cstdint>
#include <expected>
#include <limits>
#include <memory>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>
#include <vector>

#include "aerospike_udf.h"
#include "plugin_abi.h"
#include "wasm_abi.h"
#include "wire_value.h"

namespace {

namespace sdk = aerospike::wasm::sdk;

constexpr std::uint64_t kSpinMixConstant = 0x9E37'79B9'7F4A'7C15ULL;
constexpr std::uint64_t kPositiveI64Mask = 0x7FFF'FFFF'FFFF'FFFFULL;
constexpr std::size_t kDecimalBufSize = 24U;
constexpr std::int64_t kMaxLargeStringBytes = 8LL * 1024LL * 1024LL;
constexpr std::int64_t kMaxBatchBins = 1050LL;

// Module-instance counter used by integration tests to verify warm slot reuse vs. eviction.
auto SlotCounterRef() noexcept -> std::int64_t& {
    static std::int64_t counter = 0;
    return counter;
}

[[nodiscard]] auto CheckedAddI64(std::int64_t base, std::int64_t delta) -> std::expected<std::int64_t, sdk::PluginError> {
    if ((delta > 0 && base > std::numeric_limits<std::int64_t>::max() - delta) ||
        (delta < 0 && base < std::numeric_limits<std::int64_t>::min() - delta)) {
        return sdk::DomainError("integer overflow");
    }
    return base + delta;
}

[[nodiscard]] auto RunCpuSpin(std::int64_t iterations) noexcept -> std::int64_t {
    std::uint64_t acc = 0ULL;
    for (std::int64_t i = 0; i < iterations; ++i) {
        acc += static_cast<std::uint64_t>(i) ^ kSpinMixConstant;
    }
    return static_cast<std::int64_t>(acc & kPositiveI64Mask);
}

[[nodiscard]] auto StageAndUpsert(const sdk::Context& ctx, std::string_view bin_name, const sdk::Value& val)
    -> std::expected<void, sdk::PluginError> {
    const auto rec = ctx.Record();
    if (const auto set_ok = rec.SetBin(bin_name, val); !set_ok.has_value()) {
        return sdk::HostFailure("set_bin", set_ok.error());
    }
    if (const auto upsert_ok = rec.Upsert(); !upsert_ok.has_value()) {
        return sdk::HostFailure("upsert", upsert_ok.error());
    }
    return {};
}

[[nodiscard]] auto FormatIndexedBinName(std::string_view prefix, std::int64_t index) -> std::string {
    std::array<char, kDecimalBufSize> num_buf{};
    const auto [ptr, ec] = std::to_chars(std::to_address(num_buf.begin()), std::to_address(num_buf.end()), index);
    std::string out{prefix};
    out.push_back('_');
    if (ec == std::errc{}) {
        out.append(num_buf.data(), static_cast<std::size_t>(ptr - num_buf.data()));
    }
    return out;
}

[[nodiscard]] auto AppendRecordMetadata(const sdk::Record& rec, sdk::ValueMap& out) -> std::expected<void, sdk::PluginError> {
    const auto gen = rec.Generation();
    if (!gen.has_value()) {
        return sdk::HostFailure("gen", gen.error());
    }
    out.EmplaceBack(sdk::Value::String("gen"), sdk::Value::Int64(static_cast<std::int64_t>(*gen)));

    const auto ttl = rec.Ttl();
    if (!ttl.has_value()) {
        return sdk::HostFailure("ttl", ttl.error());
    }
    out.EmplaceBack(sdk::Value::String("ttl"), sdk::Value::Int64(static_cast<std::int64_t>(*ttl)));

    const auto size = rec.Size();
    if (!size.has_value()) {
        return sdk::HostFailure("size", size.error());
    }
    out.EmplaceBack(sdk::Value::String("size"), sdk::Value::Int64(static_cast<std::int64_t>(*size)));

    const auto lut = rec.LastUpdateTimeMs();
    if (!lut.has_value()) {
        return sdk::HostFailure("lut", lut.error());
    }
    out.EmplaceBack(sdk::Value::String("lut"), sdk::Value::Int64(static_cast<std::int64_t>(*lut)));

    const auto num_bins = rec.NumBins();
    if (!num_bins.has_value()) {
        return sdk::HostFailure("num_bins", num_bins.error());
    }
    out.EmplaceBack(sdk::Value::String("num_bins"), sdk::Value::Int64(static_cast<std::int64_t>(*num_bins)));

    return {};
}

[[nodiscard]] auto AppendRecordIdentifiers(const sdk::Record& rec, bool include_bin_names, sdk::ValueMap& out)
    -> std::expected<void, sdk::PluginError> {
    const auto digest = rec.DigestBytes();
    if (!digest.has_value()) {
        return sdk::HostFailure("digest", digest.error());
    }
    out.EmplaceBack(sdk::Value::String("digest"), sdk::Value::Blob(std::vector<std::byte>{digest->begin(), digest->end()}));

    if (include_bin_names) {
        const auto names = rec.BinNames();
        if (!names.has_value()) {
            return sdk::HostFailure("bin_names", names.error());
        }
        sdk::ValueList list;
        for (const std::string& name : *names) {
            list.PushBack(sdk::Value::String(name));
        }
        out.EmplaceBack(sdk::Value::String("bin_names"), sdk::Value::List(std::move(list)));
    }

    const auto setname = rec.TrySetName();
    if (!setname.has_value()) {
        return sdk::HostFailure("setname", setname.error());
    }
    if (setname->has_value()) {
        out.EmplaceBack(sdk::Value::String("setname"), sdk::Value::String(**setname));
    }

    auto key = rec.TryKey();
    if (!key.has_value()) {
        return sdk::HostFailure("key", key.error());
    }
    if (key->has_value()) {
        out.EmplaceBack(sdk::Value::String("key"), std::move(**key));
    }

    return {};
}

[[nodiscard]] auto ReportWireError(sdk::PluginStatus status, std::string_view message) noexcept -> std::int32_t {
    const auto err_res = sdk::WasmHost::SetError(message);
    if (!err_res.has_value()) {
        return aerospike::wasm::ToWireCode(sdk::PluginStatus::kHostError);
    }
    return aerospike::wasm::ToWireCode(status);
}

}  // namespace

auto Echo(const std::byte* args_ptr, std::size_t args_len) noexcept -> std::int32_t {
    return sdk::DispatchRecordUdf(args_ptr, args_len, [](sdk::ArgsView args) -> sdk::PluginResult {
        const sdk::Value* first = args.AtOrNull(0U);
        return first == nullptr ? sdk::Value::Null() : *first;
    });
}

auto EchoAll(const std::byte* args_ptr, std::size_t args_len) noexcept -> std::int32_t {
    return sdk::DispatchRecordUdf(args_ptr, args_len, [](sdk::ArgsView args) -> sdk::PluginResult {
        sdk::ValueList out;
        for (const sdk::Value& item : args) {
            out.PushBack(item);
        }
        return sdk::Value::List(std::move(out));
    });
}

auto BumpSlotCounter(const std::byte* args_ptr, std::size_t args_len) noexcept -> std::int32_t {
    return sdk::DispatchRecordUdf(args_ptr, args_len, [](sdk::ArgsView /*args*/) -> sdk::PluginResult {
        ++SlotCounterRef();
        return sdk::Value::Int64(SlotCounterRef());
    });
}

auto GetSlotCounter(const std::byte* args_ptr, std::size_t args_len) noexcept -> std::int32_t {
    return sdk::DispatchRecordUdf(args_ptr, args_len,
                                  [](sdk::ArgsView /*args*/) -> sdk::PluginResult { return sdk::Value::Int64(SlotCounterRef()); });
}

auto IncrementBin(const std::byte* args_ptr, std::size_t args_len) noexcept -> std::int32_t {
    return sdk::DispatchRecordUdf(args_ptr, args_len, [](const sdk::Context& ctx, sdk::ArgsView args) -> sdk::PluginResult {
        if (const auto count_ok = args.RequireCount(2U); !count_ok.has_value()) {
            return std::unexpected(count_ok.error());
        }
        const auto bin_name = args.RequireString(0U);
        if (!bin_name.has_value()) {
            return std::unexpected(bin_name.error());
        }
        const auto delta = args.RequireInt64(1U);
        if (!delta.has_value()) {
            return std::unexpected(delta.error());
        }

        const auto rec = ctx.Record();
        const auto exists = rec.Exists();
        if (!exists.has_value()) {
            return sdk::HostFailure("exists", exists.error());
        }

        std::int64_t current = 0;
        if (*exists) {
            const auto existing = rec.TryGetBin(*bin_name);
            if (!existing.has_value()) {
                return sdk::HostFailure("get_bin", existing.error());
            }
            if (existing->has_value()) {
                const std::int64_t* num = (*existing)->AsInt64();
                if (num == nullptr) {
                    return sdk::DomainError("existing bin is not an integer");
                }
                current = *num;
            }
        }

        const auto updated = CheckedAddI64(current, *delta);
        if (!updated.has_value()) {
            return std::unexpected(updated.error());
        }

        if (const auto commit_ok = StageAndUpsert(ctx, *bin_name, sdk::Value::Int64(*updated)); !commit_ok.has_value()) {
            return std::unexpected(commit_ok.error());
        }
        ctx.LogInfo("incremented bin");
        return sdk::Value::Int64(*updated);
    });
}

auto GetBin(const std::byte* args_ptr, std::size_t args_len) noexcept -> std::int32_t {
    return sdk::DispatchRecordUdf(args_ptr, args_len, [](const sdk::Context& ctx, sdk::ArgsView args) -> sdk::PluginResult {
        if (const auto count_ok = args.RequireCount(1U); !count_ok.has_value()) {
            return std::unexpected(count_ok.error());
        }
        const auto bin_name = args.RequireString(0U);
        if (!bin_name.has_value()) {
            return std::unexpected(bin_name.error());
        }

        auto val = ctx.Record().TryGetBin(*bin_name);
        if (!val.has_value()) {
            return sdk::HostFailure("get_bin", val.error());
        }
        if (!val->has_value()) {
            return sdk::Value::Null();
        }
        return std::move(**val);
    });
}

auto SetBin(const std::byte* args_ptr, std::size_t args_len) noexcept -> std::int32_t {
    return sdk::DispatchRecordUdf(args_ptr, args_len, [](const sdk::Context& ctx, sdk::ArgsView args) -> sdk::PluginResult {
        if (const auto count_ok = args.RequireCount(2U); !count_ok.has_value()) {
            return std::unexpected(count_ok.error());
        }
        const auto bin_name = args.RequireString(0U);
        if (!bin_name.has_value()) {
            return std::unexpected(bin_name.error());
        }
        const auto val = args.At(1U);
        if (!val.has_value()) {
            return std::unexpected(val.error());
        }

        if (const auto commit_ok = StageAndUpsert(ctx, *bin_name, **val); !commit_ok.has_value()) {
            return std::unexpected(commit_ok.error());
        }
        return sdk::Value::Bool(true);
    });
}

auto RemoveBin(const std::byte* args_ptr, std::size_t args_len) noexcept -> std::int32_t {
    return sdk::DispatchRecordUdf(args_ptr, args_len, [](const sdk::Context& ctx, sdk::ArgsView args) -> sdk::PluginResult {
        if (const auto count_ok = args.RequireCount(1U); !count_ok.has_value()) {
            return std::unexpected(count_ok.error());
        }
        const auto bin_name = args.RequireString(0U);
        if (!bin_name.has_value()) {
            return std::unexpected(bin_name.error());
        }

        const auto rec = ctx.Record();
        if (const auto rm_ok = rec.RemoveBin(*bin_name); !rm_ok.has_value()) {
            return sdk::HostFailure("remove_bin", rm_ok.error());
        }
        if (const auto upd_ok = rec.Update(); !upd_ok.has_value()) {
            return sdk::HostFailure("update", upd_ok.error());
        }
        return sdk::Value::Bool(true);
    });
}

auto RemoveRecord(const std::byte* args_ptr, std::size_t args_len) noexcept -> std::int32_t {
    return sdk::DispatchRecordUdf(args_ptr, args_len, [](const sdk::Context& ctx, sdk::ArgsView /*args*/) -> sdk::PluginResult {
        if (const auto rm_ok = ctx.Record().Remove(); !rm_ok.has_value()) {
            return sdk::HostFailure("remove", rm_ok.error());
        }
        return sdk::Value::Bool(true);
    });
}

auto RecordSummary(const std::byte* args_ptr, std::size_t args_len) noexcept -> std::int32_t {
    return sdk::DispatchRecordUdf(args_ptr, args_len, [](const sdk::Context& ctx, sdk::ArgsView /*args*/) -> sdk::PluginResult {
        const auto rec = ctx.Record();
        const auto exists = rec.Exists();
        if (!exists.has_value()) {
            return sdk::HostFailure("exists", exists.error());
        }

        sdk::ValueMap out;
        out.EmplaceBack(sdk::Value::String("exists"), sdk::Value::Bool(*exists));

        if (*exists) {
            if (const auto meta_ok = AppendRecordMetadata(rec, out); !meta_ok.has_value()) {
                return std::unexpected(meta_ok.error());
            }
        }
        if (const auto ids_ok = AppendRecordIdentifiers(rec, *exists, out); !ids_ok.has_value()) {
            return std::unexpected(ids_ok.error());
        }

        const auto now_ms = ctx.NowMs();
        if (!now_ms.has_value()) {
            return sdk::HostFailure("now_ms", now_ms.error());
        }
        out.EmplaceBack(sdk::Value::String("now_ms"), sdk::Value::Int64(*now_ms));
        return sdk::Value::Map(std::move(out));
    });
}

auto SetTtl(const std::byte* args_ptr, std::size_t args_len) noexcept -> std::int32_t {
    return sdk::DispatchRecordUdf(args_ptr, args_len, [](const sdk::Context& ctx, sdk::ArgsView args) -> sdk::PluginResult {
        if (const auto count_ok = args.RequireCount(1U); !count_ok.has_value()) {
            return std::unexpected(count_ok.error());
        }
        const auto ttl_arg = args.RequireInt64(0U);
        if (!ttl_arg.has_value()) {
            return std::unexpected(ttl_arg.error());
        }
        if (*ttl_arg < 0 || std::cmp_greater(*ttl_arg, std::numeric_limits<std::uint32_t>::max())) {
            return sdk::InvalidArgs("ttl out of uint32 range");
        }

        const auto rec = ctx.Record();
        if (const auto set_ok = rec.SetTtl(static_cast<std::uint32_t>(*ttl_arg)); !set_ok.has_value()) {
            return sdk::HostFailure("set_ttl", set_ok.error());
        }
        if (const auto upd_ok = rec.Upsert(); !upd_ok.has_value()) {
            return sdk::HostFailure("upsert", upd_ok.error());
        }
        return sdk::Value::Int64(*ttl_arg);
    });
}

auto DropKey(const std::byte* args_ptr, std::size_t args_len) noexcept -> std::int32_t {
    return sdk::DispatchRecordUdf(args_ptr, args_len, [](const sdk::Context& ctx, sdk::ArgsView /*args*/) -> sdk::PluginResult {
        const auto rec = ctx.Record();
        if (const auto drop_ok = rec.DropKey(); !drop_ok.has_value()) {
            return sdk::HostFailure("drop_key", drop_ok.error());
        }
        if (const auto upd_ok = rec.Update(); !upd_ok.has_value()) {
            return sdk::HostFailure("update", upd_ok.error());
        }
        return sdk::Value::Bool(true);
    });
}

auto UpdateThenTrap(const std::byte* args_ptr, std::size_t args_len) noexcept -> std::int32_t {
    return sdk::DispatchRecordUdf(args_ptr, args_len, [](const sdk::Context& ctx, sdk::ArgsView args) -> sdk::PluginResult {
        if (const auto count_ok = args.RequireCount(2U); !count_ok.has_value()) {
            return std::unexpected(count_ok.error());
        }
        const auto bin_name = args.RequireString(0U);
        if (!bin_name.has_value()) {
            return std::unexpected(bin_name.error());
        }
        const auto val = args.At(1U);
        if (!val.has_value()) {
            return std::unexpected(val.error());
        }

        if (const auto commit_ok = StageAndUpsert(ctx, *bin_name, **val); !commit_ok.has_value()) {
            return std::unexpected(commit_ok.error());
        }
        __builtin_trap();
    });
}

auto UpdateThenError(const std::byte* args_ptr, std::size_t args_len) noexcept -> std::int32_t {
    return sdk::DispatchRecordUdf(args_ptr, args_len, [](const sdk::Context& ctx, sdk::ArgsView args) -> sdk::PluginResult {
        if (const auto count_ok = args.RequireCount(2U); !count_ok.has_value()) {
            return std::unexpected(count_ok.error());
        }
        const auto bin_name = args.RequireString(0U);
        if (!bin_name.has_value()) {
            return std::unexpected(bin_name.error());
        }
        const auto val = args.At(1U);
        if (!val.has_value()) {
            return std::unexpected(val.error());
        }

        if (const auto commit_ok = StageAndUpsert(ctx, *bin_name, **val); !commit_ok.has_value()) {
            return std::unexpected(commit_ok.error());
        }
        return sdk::DomainError("deliberate post-update domain error");
    });
}

auto UpdateThenSpin(const std::byte* args_ptr, std::size_t args_len) noexcept -> std::int32_t {
    return sdk::DispatchRecordUdf(args_ptr, args_len, [](const sdk::Context& ctx, sdk::ArgsView args) -> sdk::PluginResult {
        constexpr std::size_t expected_args = 3U;
        if (const auto count_ok = args.RequireCount(expected_args); !count_ok.has_value()) {
            return std::unexpected(count_ok.error());
        }
        const auto bin_name = args.RequireString(0U);
        if (!bin_name.has_value()) {
            return std::unexpected(bin_name.error());
        }
        const auto val = args.At(1U);
        if (!val.has_value()) {
            return std::unexpected(val.error());
        }
        const auto iterations = args.RequireInt64(2U);
        if (!iterations.has_value()) {
            return std::unexpected(iterations.error());
        }
        if (*iterations < 0) {
            return sdk::InvalidArgs("iterations must be >= 0");
        }

        if (const auto commit_ok = StageAndUpsert(ctx, *bin_name, **val); !commit_ok.has_value()) {
            return std::unexpected(commit_ok.error());
        }
        return sdk::Value::Int64(RunCpuSpin(*iterations));
    });
}

auto UpdateSetResultThenSpin(const std::byte* args_ptr, std::size_t args_len) noexcept -> std::int32_t {
    // Low-level export for testing epoch-overshoot post-call deadline rejection:
    // stages the update and delivers a valid result BEFORE spinning with zero further host calls,
    // then returns PluginStatus::kOk so FinalizeEntryResult's post-call deadline guard must fire.
    constexpr std::size_t expected_args = 3U;
    const auto raw_args = aerospike::wasm::MakeSpan(args_ptr, args_len);
    if (!raw_args.has_value()) {
        return ReportWireError(sdk::PluginStatus::kAbiError, "invalid argument span");
    }
    const auto decoded = aerospike::wasm::Decode(*raw_args);
    if (!decoded.has_value() || decoded->AsList() == nullptr) {
        return ReportWireError(sdk::PluginStatus::kDecodeError, "invalid encoded arguments");
    }

    const sdk::ArgsView args{*decoded->AsList()};
    if (const auto count_ok = args.RequireCount(expected_args); !count_ok.has_value()) {
        return ReportWireError(sdk::PluginStatus::kInvalidArgs, count_ok.error().message);
    }
    const auto bin_name = args.RequireString(0U);
    const auto val = args.At(1U);
    const auto iterations = args.RequireInt64(2U);
    if (!bin_name.has_value() || !val.has_value() || !iterations.has_value() || *iterations < 0) {
        return ReportWireError(sdk::PluginStatus::kInvalidArgs, "expected (bin_name, value, non-negative iterations)");
    }

    sdk::WasmHost host;
    const sdk::Context ctx{host};
    if (const auto commit_ok = StageAndUpsert(ctx, *bin_name, **val); !commit_ok.has_value()) {
        return ReportWireError(commit_ok.error().status, commit_ok.error().message);
    }

    aerospike::wasm::EncodedValueBuffer encoded_ok;
    if (!aerospike::wasm::Encode(sdk::Value::Bool(true), encoded_ok).has_value() ||
        !sdk::WasmHost::SetResultRaw(encoded_ok.Bytes()).has_value()) {
        return ReportWireError(sdk::PluginStatus::kHostError, "failed to pre-deliver result");
    }

    // volatile prevents Clang from eliding the CPU spin loop when its checksum is only checked post-loop.
    const volatile std::int64_t spin_checksum = RunCpuSpin(*iterations);
    return spin_checksum >= 0 ? aerospike::wasm::ToWireCode(sdk::PluginStatus::kOk)
                              : aerospike::wasm::ToWireCode(sdk::PluginStatus::kDomainError);
}

auto BusySpin(const std::byte* args_ptr, std::size_t args_len) noexcept -> std::int32_t {
    return sdk::DispatchRecordUdf(args_ptr, args_len, [](sdk::ArgsView args) -> sdk::PluginResult {
        if (const auto count_ok = args.RequireCount(1U); !count_ok.has_value()) {
            return std::unexpected(count_ok.error());
        }
        const auto iterations = args.RequireInt64(0U);
        if (!iterations.has_value()) {
            return std::unexpected(iterations.error());
        }
        if (*iterations < 0) {
            return sdk::InvalidArgs("iterations must be >= 0");
        }
        return sdk::Value::Int64(RunCpuSpin(*iterations));
    });
}

auto SpinWithClock(const std::byte* args_ptr, std::size_t args_len) noexcept -> std::int32_t {
    return sdk::DispatchRecordUdf(args_ptr, args_len, [](const sdk::Context& ctx, sdk::ArgsView args) -> sdk::PluginResult {
        if (const auto count_ok = args.RequireCount(1U); !count_ok.has_value()) {
            return std::unexpected(count_ok.error());
        }
        const auto duration_ms = args.RequireInt64(0U);
        if (!duration_ms.has_value()) {
            return std::unexpected(duration_ms.error());
        }
        if (*duration_ms < 0) {
            return sdk::InvalidArgs("duration_ms must be >= 0");
        }

        const auto start = ctx.NowMs();
        if (!start.has_value()) {
            return sdk::HostFailure("now_ms", start.error());
        }
        std::int64_t polls = 0;
        while (true) {
            const auto now = ctx.NowMs();
            if (!now.has_value()) {
                return sdk::HostFailure("now_ms", now.error());
            }
            ++polls;
            if (*now - *start >= *duration_ms) {
                return sdk::Value::Int64(polls);
            }
        }
    });
}

auto TrapNow(const std::byte* /*args_ptr*/, std::size_t /*args_len*/) noexcept -> std::int32_t { __builtin_trap(); }

auto GrowMemoryPages(const std::byte* args_ptr, std::size_t args_len) noexcept -> std::int32_t {
    return sdk::DispatchRecordUdf(args_ptr, args_len, [](sdk::ArgsView args) -> sdk::PluginResult {
        if (const auto count_ok = args.RequireCount(1U); !count_ok.has_value()) {
            return std::unexpected(count_ok.error());
        }
        const auto pages = args.RequireInt64(0U);
        if (!pages.has_value()) {
            return std::unexpected(pages.error());
        }
        if (*pages < 0 || std::cmp_greater(*pages, std::numeric_limits<std::size_t>::max())) {
            return sdk::InvalidArgs("pages out of range");
        }

        const std::size_t prev_pages = __builtin_wasm_memory_grow(0, static_cast<std::size_t>(*pages));
        if (prev_pages == std::numeric_limits<std::size_t>::max()) {
            return sdk::DomainError("memory.grow failed");
        }
        return sdk::Value::Int64(static_cast<std::int64_t>(prev_pages));
    });
}

auto AllocOrTrap(const std::byte* args_ptr, std::size_t args_len) noexcept -> std::int32_t {
    return sdk::DispatchRecordUdf(args_ptr, args_len, [](sdk::ArgsView args) -> sdk::PluginResult {
        if (const auto count_ok = args.RequireCount(1U); !count_ok.has_value()) {
            return std::unexpected(count_ok.error());
        }
        const auto byte_size = args.RequireInt64(0U);
        if (!byte_size.has_value()) {
            return std::unexpected(byte_size.error());
        }
        if (*byte_size <= 0 || std::cmp_greater(*byte_size, std::numeric_limits<std::size_t>::max())) {
            return sdk::InvalidArgs("byte_size out of range");
        }

        // Standard throwing/aborting operator new under wasi-sdk (-fno-exceptions) aborts with a WASM trap on OOM.
        constexpr std::byte fill_byte{0x5A};
        std::vector<std::byte> buf(static_cast<std::size_t>(*byte_size), fill_byte);
        const auto checksum = std::to_integer<std::int64_t>(buf.front()) + std::to_integer<std::int64_t>(buf.back());
        return sdk::Value::Int64(static_cast<std::int64_t>(buf.size()) + checksum);
    });
}

auto ReturnInvalidMapKey(const std::byte* args_ptr, std::size_t args_len) noexcept -> std::int32_t {
    return sdk::DispatchRecordUdf(args_ptr, args_len, [](sdk::ArgsView /*args*/) -> sdk::PluginResult {
        sdk::ValueList bad_key;
        bad_key.PushBack(sdk::Value::Int64(1));
        sdk::ValueMap out;
        out.EmplaceBack(sdk::Value::List(std::move(bad_key)), sdk::Value::Int64(2));
        return sdk::Value::Map(std::move(out));
    });
}

auto ReturnDuplicateMapKey(const std::byte* args_ptr, std::size_t args_len) noexcept -> std::int32_t {
    return sdk::DispatchRecordUdf(args_ptr, args_len, [](sdk::ArgsView /*args*/) -> sdk::PluginResult {
        sdk::ValueMap out;
        out.EmplaceBack(sdk::Value::String("dup"), sdk::Value::Int64(1));
        out.EmplaceBack(sdk::Value::String("dup"), sdk::Value::Int64(2));
        return sdk::Value::Map(std::move(out));
    });
}

auto ReturnNulMapKey(const std::byte* args_ptr, std::size_t args_len) noexcept -> std::int32_t {
    return sdk::DispatchRecordUdf(args_ptr, args_len, [](sdk::ArgsView /*args*/) -> sdk::PluginResult {
        constexpr std::size_t nul_key_len = 3U;
        sdk::ValueMap out;
        out.EmplaceBack(sdk::Value::String(std::string{"a\0b", nul_key_len}), sdk::Value::Int64(1));
        return sdk::Value::Map(std::move(out));
    });
}

auto SetInvalidGeoJson(const std::byte* args_ptr, std::size_t args_len) noexcept -> std::int32_t {
    return sdk::DispatchRecordUdf(args_ptr, args_len, [](const sdk::Context& ctx, sdk::ArgsView args) -> sdk::PluginResult {
        if (const auto count_ok = args.RequireCount(1U); !count_ok.has_value()) {
            return std::unexpected(count_ok.error());
        }
        const auto bin_name = args.RequireString(0U);
        if (!bin_name.has_value()) {
            return std::unexpected(bin_name.error());
        }
        if (const auto set_ok = ctx.Record().SetBin(*bin_name, sdk::Value::GeoJson("{not valid geojson")); !set_ok.has_value()) {
            return sdk::HostFailure("set_bin", set_ok.error());
        }
        return sdk::Value::Bool(true);
    });
}

auto SetInvalidHll(const std::byte* args_ptr, std::size_t args_len) noexcept -> std::int32_t {
    return sdk::DispatchRecordUdf(args_ptr, args_len, [](const sdk::Context& ctx, sdk::ArgsView args) -> sdk::PluginResult {
        if (const auto count_ok = args.RequireCount(1U); !count_ok.has_value()) {
            return std::unexpected(count_ok.error());
        }
        const auto bin_name = args.RequireString(0U);
        if (!bin_name.has_value()) {
            return std::unexpected(bin_name.error());
        }
        const std::vector<std::byte> corrupt_hll{std::byte{0xFF}, std::byte{0x00}, std::byte{0x01}};
        if (const auto set_ok = ctx.Record().SetBin(*bin_name, sdk::Value::TypedBlob(sdk::kBytesSubtypeHll, corrupt_hll));
            !set_ok.has_value()) {
            return sdk::HostFailure("set_bin", set_ok.error());
        }
        return sdk::Value::Bool(true);
    });
}

auto SetValidGeoJson(const std::byte* args_ptr, std::size_t args_len) noexcept -> std::int32_t {
    return sdk::DispatchRecordUdf(args_ptr, args_len, [](const sdk::Context& ctx, sdk::ArgsView args) -> sdk::PluginResult {
        if (const auto count_ok = args.RequireCount(2U); !count_ok.has_value()) {
            return std::unexpected(count_ok.error());
        }
        const auto bin_name = args.RequireString(0U);
        if (!bin_name.has_value()) {
            return std::unexpected(bin_name.error());
        }
        const auto json = args.RequireString(1U);
        if (!json.has_value()) {
            return std::unexpected(json.error());
        }

        if (const auto commit_ok = StageAndUpsert(ctx, *bin_name, sdk::Value::GeoJson(std::string{*json})); !commit_ok.has_value()) {
            return std::unexpected(commit_ok.error());
        }
        auto loaded = ctx.Record().GetBin(*bin_name);
        if (!loaded.has_value()) {
            return sdk::HostFailure("get_bin", loaded.error());
        }
        return std::move(*loaded);
    });
}

auto CopyBinRoundtrip(const std::byte* args_ptr, std::size_t args_len) noexcept -> std::int32_t {
    return sdk::DispatchRecordUdf(args_ptr, args_len, [](const sdk::Context& ctx, sdk::ArgsView args) -> sdk::PluginResult {
        if (const auto count_ok = args.RequireCount(2U); !count_ok.has_value()) {
            return std::unexpected(count_ok.error());
        }
        const auto src_bin = args.RequireString(0U);
        if (!src_bin.has_value()) {
            return std::unexpected(src_bin.error());
        }
        const auto dst_bin = args.RequireString(1U);
        if (!dst_bin.has_value()) {
            return std::unexpected(dst_bin.error());
        }

        const auto rec = ctx.Record();
        auto val = rec.GetBin(*src_bin);
        if (!val.has_value()) {
            return sdk::HostFailure("get_bin", val.error());
        }
        if (const auto commit_ok = StageAndUpsert(ctx, *dst_bin, *val); !commit_ok.has_value()) {
            return std::unexpected(commit_ok.error());
        }
        return std::move(*val);
    });
}

auto ReturnLargeString(const std::byte* args_ptr, std::size_t args_len) noexcept -> std::int32_t {
    return sdk::DispatchRecordUdf(args_ptr, args_len, [](sdk::ArgsView args) -> sdk::PluginResult {
        if (const auto count_ok = args.RequireCount(1U); !count_ok.has_value()) {
            return std::unexpected(count_ok.error());
        }
        const auto size = args.RequireInt64(0U);
        if (!size.has_value()) {
            return std::unexpected(size.error());
        }
        if (*size < 0 || *size > kMaxLargeStringBytes) {
            return sdk::InvalidArgs("size out of allowed range");
        }
        return sdk::Value::String(std::string(static_cast<std::size_t>(*size), 'a'));
    });
}

auto WriteManyBins(const std::byte* args_ptr, std::size_t args_len) noexcept -> std::int32_t {
    return sdk::DispatchRecordUdf(args_ptr, args_len, [](const sdk::Context& ctx, sdk::ArgsView args) -> sdk::PluginResult {
        if (const auto count_ok = args.RequireCount(2U); !count_ok.has_value()) {
            return std::unexpected(count_ok.error());
        }
        const auto prefix = args.RequireString(0U);
        if (!prefix.has_value()) {
            return std::unexpected(prefix.error());
        }
        const auto count = args.RequireInt64(1U);
        if (!count.has_value()) {
            return std::unexpected(count.error());
        }
        if (*count < 0 || *count > kMaxBatchBins) {
            return sdk::InvalidArgs("count out of allowed range");
        }

        const auto rec = ctx.Record();
        for (std::int64_t i = 0; i < *count; ++i) {
            const std::string bin_name = FormatIndexedBinName(*prefix, i);
            if (const auto set_ok = rec.SetBin(bin_name, sdk::Value::Int64(i)); !set_ok.has_value()) {
                return sdk::HostFailure("set_bin", set_ok.error());
            }
        }
        if (const auto upsert_ok = rec.Upsert(); !upsert_ok.has_value()) {
            return sdk::HostFailure("upsert", upsert_ok.error());
        }
        return sdk::Value::Int64(*count);
    });
}

auto BgAppendBin(const std::byte* args_ptr, std::size_t args_len) noexcept -> std::int32_t {
    return sdk::DispatchRecordUdf(args_ptr, args_len, [](const sdk::Context& ctx, sdk::ArgsView args) -> sdk::PluginResult {
        if (const auto count_ok = args.RequireCount(2U); !count_ok.has_value()) {
            return std::unexpected(count_ok.error());
        }
        const auto bin_name = args.RequireString(0U);
        if (!bin_name.has_value()) {
            return std::unexpected(bin_name.error());
        }
        const auto suffix = args.RequireString(1U);
        if (!suffix.has_value()) {
            return std::unexpected(suffix.error());
        }

        const auto rec = ctx.Record();
        const auto existing = rec.TryGetBin(*bin_name);
        if (!existing.has_value()) {
            return sdk::HostFailure("get_bin", existing.error());
        }

        std::string next;
        if (existing->has_value()) {
            const std::string* prev = (*existing)->AsString();
            if (prev == nullptr) {
                return sdk::DomainError("existing bin is not a string");
            }
            next = *prev;
        }
        next.append(*suffix);

        if (const auto commit_ok = StageAndUpsert(ctx, *bin_name, sdk::Value::String(next)); !commit_ok.has_value()) {
            return std::unexpected(commit_ok.error());
        }
        return sdk::Value::String(std::move(next));
    });
}

auto BgGeoJsonArg(const std::byte* args_ptr, std::size_t args_len) noexcept -> std::int32_t {
    return sdk::DispatchRecordUdf(args_ptr, args_len, [](const sdk::Context& ctx, sdk::ArgsView args) -> sdk::PluginResult {
        if (const auto count_ok = args.RequireCount(2U); !count_ok.has_value()) {
            return std::unexpected(count_ok.error());
        }
        const auto bin_name = args.RequireString(0U);
        if (!bin_name.has_value()) {
            return std::unexpected(bin_name.error());
        }
        const auto geo = args.RequireGeoJson(1U);
        if (!geo.has_value()) {
            return std::unexpected(geo.error());
        }

        if (const auto commit_ok = StageAndUpsert(ctx, *bin_name, sdk::Value::GeoJson(std::string{*geo})); !commit_ok.has_value()) {
            return std::unexpected(commit_ok.error());
        }
        return sdk::Value::GeoJson(std::string{*geo});
    });
}
