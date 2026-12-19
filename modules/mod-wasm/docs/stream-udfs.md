# Developing Stream UDFs

A Stream UDF executes an aggregation or filtering pipeline over a stream of records produced by an Aerospike primary-index (PI) or secondary-index (SI) query.

---

## Dual-Scope Execution Model

Like `mod-lua` stream aggregations, a WebAssembly Stream UDF executes the **same module and entry function** in two stages:

1. **Server stage (`StreamScope::kServer`)**: Runs in parallel across cluster nodes (and slices within each node). `ctx.Stream().Read()` yields read-only record items (`item.IsRecord()`), which the UDF inspects through `ctx.Record()` (`BasicReadOnlyRecord`) and reduces into per-slice partial results written via `ctx.Stream().Write(...)`.
2. **Client stage (`StreamScope::kClient`)**: Runs inside `aerospike-client-c` (built with `USE_WASM=1`) on a dedicated aggregation thread. `ctx.Stream().Read()` yields the wire-encoded partial values streamed from every cluster node (`item.IsValue()`), which the UDF merges into final results written via `ctx.Stream().Write(...)` to the application callback.

```mermaid
flowchart LR
    subgraph Cluster["Aerospike Cluster (StreamScope::kServer)"]
        N1["Node 1 Slices<br/>Stream::Read() -> IsRecord()<br/>BasicReadOnlyRecord -> partial Write()"]
        N2["Node N Slices<br/>Stream::Read() -> IsRecord()<br/>BasicReadOnlyRecord -> partial Write()"]
    end

    subgraph Client["aerospike-client-c (StreamScope::kClient)"]
        AGG["Dedicated Aggregation Thread<br/>Stream::Read() -> IsValue()<br/>Merge partials -> final Write()"]
        CB["Application Callback<br/>aerospike_query_foreach()"]
    end

    N1 -- "Partial Values" --> AGG
    N2 -- "Partial Values" --> AGG
    AGG -- "Final Values + NULL (EOS)" --> CB
```

Both stages receive the same positional `arglist` supplied to `as_query_apply()`.

---

## Stream API and Cursor Contracts

`sdk::DispatchStreamUdf()` accepts handlers with signature:

- `(const sdk::StreamContext& ctx, sdk::ArgsView args) -> sdk::StreamResult`
- `(const sdk::StreamContext& ctx) -> sdk::StreamResult`

On success (`return {};`), `DispatchStreamUdf()` automatically delivers `Value::Null()` as the entry return value; stream outputs are emitted exclusively through `ctx.Stream().Write(value)`.

| Method | Return Type | Behavior |
|---|---|---|
| `ctx.Stream().Scope()` | `std::expected<StreamScope, HostError>` | Returns `StreamScope::kServer` or `StreamScope::kClient` |
| `ctx.Stream().Read()` | `std::expected<StreamItem, HostError>` | Pulls next item: `IsEnd()`, `IsRecord()`, or `IsValue()` (`ValuePtr()`) |
| `ctx.Stream().Write(value)` | `std::expected<void, HostError>` | Wire-encodes, validates (`ValidateForAerospike()`), and emits `value` downstream |
| `ctx.Record()` | `sdk::ReadOnlyRecord` (`BasicReadOnlyRecord`) | Read-only facade (`GetBin`, `TryGetBin`, `NumBins`, `BinNames`, `Key`/`TryKey`, `DigestBytes`, `SetName`/`TrySetName`, `Generation`, `Ttl`, `LastUpdateTimeMs`, `Size`) |

### Cursor Validity and Read-Only Rules

- **Server record cursor**: `ctx.Record()` addresses the record yielded by the most recent `ctx.Stream().Read()` that returned `item.IsRecord()`. Before the first record, after an `IsValue()` item, or after `IsEnd()`, record reads fail with `HostError::kNotFound` (`TryGetBin`, `TryKey`, and `TrySetName` translate `kNotFound` into `std::nullopt`).
- **Client scope**: In `StreamScope::kClient`, `RecordServices` is unbound; calling record methods returns `HostError::kUnsupported`.
- **No mutations in stream scope**: All record mutation and lifecycle imports (`SetBin`, `RemoveBin`, `SetTtl`, `DropKey`, `Create`, `Update`, `Exists`, `Remove`) are unbound in stream scope and return `HostError::kUnsupported`.
- **Empty stream handling**: When a query matches zero records, `Stream().Read()` returns `IsEnd()` immediately. Avoid emitting artificial zero aggregates unless your query semantics expect them (for example, `sum_bin` emits nothing when `count == 0`).

---

## Client-Side Execution in `aerospike-client-c`

Native WebAssembly stream aggregations run end-to-end with **zero Lua stubs** when `aerospike-client-c` is built with `USE_WASM=1`:

1. Register `<module>.wasm` on the cluster (`AS_UDF_TYPE_WASM` / `udf-put`).
2. Place the same `<module>.wasm` in the client's WASM UDF directory (configured via `as_config_wasm::user_path`, or in the default `AS_CONFIG_WASM_USER_PATH` `/opt/aerospike/client/usr/udf/wasm`).
3. Call `aerospike_init_wasm(&wasm_cfg)` (optional if using defaults, since `aerospike_connect()` lazily initializes defaults once unless built with `USE_XDR`).
4. Execute the query with `as_query_apply()` and `aerospike_query_foreach()`.

### Deadlines, Threading, and Early Stop

- **Single end-to-end deadline**: `aerospike_query_foreach()` captures the start timestamp before compiling/preparing the client `.wasm` module and applies `as_policy_query.base.total_timeout` (falling back to `as_config_wasm.call_timeout_ms`, default `30,000 ms`, when `total_timeout == 0`) across module prep, node queries, and client-side reduction.
- **No thread-pool deadlock**: WASM stream aggregations run the client reducer on a dedicated joinable pthread and node producers inline (single-node) or on dedicated joinable pthreads (multi-node), never competing for `cluster->thread_pool`.
- **Early-stop callbacks**: Returning `false` from your `aerospike_query_foreach()` callback cleanly terminates the stream (subsequent `Stream().Read()` calls see `IsEnd()`), cancels node producers, and returns `AEROSPIKE_OK` without a UDF error.

> **Client support note**: Unmodified Aerospike clients that only embed `mod-lua` cannot execute the `StreamScope::kClient` stage of a `.wasm` Stream UDF. Native WASM stream aggregations require a client with `mod-wasm` support (`aerospike-client-c` with `USE_WASM=1`).

---

## Example 1: Filtered Aggregation and Simple Statistics (`sum_bin` & `filter_gt`)

This module mirrors Aerospike's Stream UDF statistics guide. `sum_bin` sums an integer bin across all matching records (server nodes emit per-slice partial sums; the client merges partial sums into a single total). `filter_gt` streams values strictly greater than a threshold.

```cpp
#include <cstddef>
#include <cstdint>
#include <expected>
#include <limits>
#include <optional>
#include <string_view>

#include "aerospike_udf.h"

namespace sdk = aerospike::wasm::sdk;

namespace {

auto CheckedAdd(std::int64_t a, std::int64_t b) noexcept -> std::expected<std::int64_t, sdk::PluginError> {
    if ((b > 0 && a > std::numeric_limits<std::int64_t>::max() - b) ||
        (b < 0 && a < std::numeric_limits<std::int64_t>::min() - b)) {
        return sdk::DomainError("integer overflow");
    }
    return a + b;
}

auto ReadInt64Bin(const sdk::StreamContext& ctx, std::string_view bin_name)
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

auto RunSumBin(const sdk::StreamContext& ctx, sdk::ArgsView args) -> sdk::StreamResult {
    const auto scope = ctx.Stream().Scope();
    if (!scope.has_value()) {
        return sdk::HostFailure("stream_scope", scope.error());
    }

    std::string_view bin_name;
    if (*scope == sdk::StreamScope::kServer) {
        if (const auto ok = args.RequireCount(1U); !ok.has_value()) {
            return std::unexpected(ok.error());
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

        std::optional<std::int64_t> value;
        if (item->IsRecord()) {
            const auto bin = ReadInt64Bin(ctx, bin_name);
            if (!bin.has_value()) {
                return std::unexpected(bin.error());
            }
            value = *bin;
        } else if (const sdk::Value* val = item->ValuePtr(); val != nullptr) {
            if (const std::int64_t* num = val->AsInt64(); num != nullptr) {
                value = *num;
            }
        }

        if (value.has_value()) {
            const auto next = CheckedAdd(total, *value);
            if (!next.has_value()) {
                return std::unexpected(next.error());
            }
            total = *next;
            ++count;
        }
    }

    if (count > 0) {
        if (const auto wr = ctx.Stream().Write(sdk::Value::Int64(total)); !wr.has_value()) {
            return sdk::HostFailure("stream_write", wr.error());
        }
    }
    return {};
}

auto RunFilterGt(const sdk::StreamContext& ctx, sdk::ArgsView args) -> sdk::StreamResult {
    const auto scope = ctx.Stream().Scope();
    if (!scope.has_value()) {
        return sdk::HostFailure("stream_scope", scope.error());
    }

    std::string_view bin_name;
    std::int64_t threshold = 0;
    if (*scope == sdk::StreamScope::kServer) {
        if (const auto ok = args.RequireCount(2U); !ok.has_value()) {
            return std::unexpected(ok.error());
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
            const auto num = ReadInt64Bin(ctx, bin_name);
            if (!num.has_value()) {
                return std::unexpected(num.error());
            }
            if (num->has_value() && **num > threshold) {
                if (const auto wr = ctx.Stream().Write(sdk::Value::Int64(**num)); !wr.has_value()) {
                    return sdk::HostFailure("stream_write", wr.error());
                }
            }
        } else if (const sdk::Value* val = item->ValuePtr(); val != nullptr) {
            if (const auto wr = ctx.Stream().Write(*val); !wr.has_value()) {
                return sdk::HostFailure("stream_write", wr.error());
            }
        }
    }
    return {};
}

}  // namespace

[[clang::export_name("sum_bin")]]
auto SumBin(const std::byte* args_ptr, std::size_t args_len) noexcept -> std::int32_t {
    return sdk::DispatchStreamUdf(args_ptr, args_len, RunSumBin);
}

[[clang::export_name("filter_gt")]]
auto FilterGt(const std::byte* args_ptr, std::size_t args_len) noexcept -> std::int32_t {
    return sdk::DispatchStreamUdf(args_ptr, args_len, RunFilterGt);
}
```

---

## Example 2: Grouped Aggregation and Word Count (`group_sum` & `word_count`)

This example mirrors Aerospike's grouped aggregation and word-count Stream UDFs. On `StreamScope::kServer`, each nonempty query slice builds a partial `std::map<std::string, std::int64_t>` and emits a `ValueMap` (a single node can emit multiple partial maps across slices). On `StreamScope::kClient`, the client merges all partial `ValueMap`s into one final map.

Because a single wire frame is bounded to `kMaxWireElements = 65,536` (at most `32,767` scalar `(key, value)` entries in one root map) and `kMaxWireBytes = 4 MiB`, the example enforces explicit group-cardinality and key-byte limits (`kMaxGroups` and `kMaxTotalKeyBytes`) rather than allocating unbounded maps.

```cpp
#include <cctype>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <limits>
#include <map>
#include <string>
#include <string_view>
#include <utility>

#include "aerospike_udf.h"

namespace sdk = aerospike::wasm::sdk;

namespace {

// Stay well below kMaxWireElements (32,767 scalar map pairs) and kMaxWireBytes (4 MiB).
constexpr std::size_t kMaxGroups = 16'384U;
constexpr std::size_t kMaxKeyBytes = 256U;
constexpr std::size_t kMaxTotalKeyBytes = 1024U * 1024U;

struct BoundedTotals {
    std::map<std::string, std::int64_t, std::less<>> buckets;
    std::size_t total_key_bytes = 0U;
};

auto AddBucket(BoundedTotals& totals, std::string_view key, std::int64_t delta) -> sdk::StreamResult {
    auto it = totals.buckets.find(key);
    if (it != totals.buckets.end()) {
        const std::int64_t current = it->second;
        if ((delta > 0 && current > std::numeric_limits<std::int64_t>::max() - delta) ||
            (delta < 0 && current < std::numeric_limits<std::int64_t>::min() - delta)) {
            return sdk::DomainError("bucket overflow");
        }
        it->second = current + delta;
        return {};
    }
    if (key.size() > kMaxKeyBytes || totals.buckets.size() >= kMaxGroups ||
        key.size() > kMaxTotalKeyBytes - totals.total_key_bytes) {
        return sdk::DomainError("group cardinality or key-size limit exceeded");
    }
    totals.buckets.emplace(std::string{key}, delta);
    totals.total_key_bytes += key.size();
    return {};
}

auto MergePartialMap(const sdk::Value& val, BoundedTotals& totals) -> sdk::StreamResult {
    const sdk::ValueMap* partial = val.AsMap();
    if (partial == nullptr) {
        return {};
    }
    for (const auto& entry : partial->Entries()) {
        const std::string* key = entry.Key().AsString();
        const std::int64_t* count = entry.EntryValue().AsInt64();
        if (key != nullptr && count != nullptr) {
            if (const auto st = AddBucket(totals, *key, *count); !st.has_value()) {
                return std::unexpected(st.error());
            }
        }
    }
    return {};
}

auto EmitTotals(const sdk::StreamContext& ctx, const BoundedTotals& totals) -> sdk::StreamResult {
    if (totals.buckets.empty()) {
        return {};
    }
    sdk::ValueMap out;
    for (const auto& [k, v] : totals.buckets) {
        out.EmplaceBack(sdk::Value::String(k), sdk::Value::Int64(v));
    }
    if (const auto wr = ctx.Stream().Write(sdk::Value::Map(std::move(out))); !wr.has_value()) {
        return sdk::HostFailure("stream_write", wr.error());
    }
    return {};
}

// Sums integer `val_bin` grouped by string `group_bin`.
auto RunGroupSum(const sdk::StreamContext& ctx, sdk::ArgsView args) -> sdk::StreamResult {
    const auto scope = ctx.Stream().Scope();
    if (!scope.has_value()) {
        return sdk::HostFailure("stream_scope", scope.error());
    }

    std::string_view group_bin;
    std::string_view val_bin;
    if (*scope == sdk::StreamScope::kServer) {
        if (const auto ok = args.RequireCount(2U); !ok.has_value()) {
            return std::unexpected(ok.error());
        }
        const auto g = args.RequireString(0U);
        const auto v = args.RequireString(1U);
        if (!g.has_value()) {
            return std::unexpected(g.error());
        }
        if (!v.has_value()) {
            return std::unexpected(v.error());
        }
        group_bin = *g;
        val_bin = *v;
    }

    BoundedTotals totals;
    while (true) {
        auto item = ctx.Stream().Read();
        if (!item.has_value()) {
            return sdk::HostFailure("stream_read", item.error());
        }
        if (item->IsEnd()) {
            break;
        }
        if (item->IsRecord()) {
            const auto g_bin = ctx.Record().TryGetBin(group_bin);
            const auto v_bin = ctx.Record().TryGetBin(val_bin);
            if (!g_bin.has_value()) {
                return sdk::HostFailure("rec_get_bin", g_bin.error());
            }
            if (!v_bin.has_value()) {
                return sdk::HostFailure("rec_get_bin", v_bin.error());
            }
            if (g_bin->has_value() && v_bin->has_value()) {
                const std::string* key = (*g_bin)->AsString();
                const std::int64_t* num = (*v_bin)->AsInt64();
                if (key != nullptr && num != nullptr) {
                    if (const auto st = AddBucket(totals, *key, *num); !st.has_value()) {
                        return std::unexpected(st.error());
                    }
                }
            }
        } else if (const sdk::Value* val = item->ValuePtr(); val != nullptr) {
            if (const auto st = MergePartialMap(*val, totals); !st.has_value()) {
                return std::unexpected(st.error());
            }
        }
    }
    return EmitTotals(ctx, totals);
}

// Counts lowercased ASCII alphanumeric tokens in string `text_bin`.
auto RunWordCount(const sdk::StreamContext& ctx, sdk::ArgsView args) -> sdk::StreamResult {
    const auto scope = ctx.Stream().Scope();
    if (!scope.has_value()) {
        return sdk::HostFailure("stream_scope", scope.error());
    }

    std::string_view text_bin;
    if (*scope == sdk::StreamScope::kServer) {
        if (const auto ok = args.RequireCount(1U); !ok.has_value()) {
            return std::unexpected(ok.error());
        }
        const auto bin = args.RequireString(0U);
        if (!bin.has_value()) {
            return std::unexpected(bin.error());
        }
        text_bin = *bin;
    }

    BoundedTotals counts;
    while (true) {
        auto item = ctx.Stream().Read();
        if (!item.has_value()) {
            return sdk::HostFailure("stream_read", item.error());
        }
        if (item->IsEnd()) {
            break;
        }
        if (item->IsRecord()) {
            const auto bin = ctx.Record().TryGetBin(text_bin);
            if (!bin.has_value()) {
                return sdk::HostFailure("rec_get_bin", bin.error());
            }
            if (bin->has_value()) {
                if (const std::string* text = (*bin)->AsString(); text != nullptr) {
                    std::string word;
                    for (const char raw_ch : *text) {
                        const auto ch = static_cast<unsigned char>(raw_ch);
                        if (std::isalnum(static_cast<int>(ch)) != 0) {
                            if (word.size() >= kMaxKeyBytes) {
                                return sdk::DomainError("word exceeds maximum token length");
                            }
                            word.push_back(static_cast<char>(std::tolower(static_cast<int>(ch))));
                        } else if (!word.empty()) {
                            if (const auto st = AddBucket(counts, word, 1); !st.has_value()) {
                                return std::unexpected(st.error());
                            }
                            word.clear();
                        }
                    }
                    if (!word.empty()) {
                        if (const auto st = AddBucket(counts, word, 1); !st.has_value()) {
                            return std::unexpected(st.error());
                        }
                    }
                }
            }
        } else if (const sdk::Value* val = item->ValuePtr(); val != nullptr) {
            if (const auto st = MergePartialMap(*val, counts); !st.has_value()) {
                return std::unexpected(st.error());
            }
        }
    }
    return EmitTotals(ctx, counts);
}

}  // namespace

[[clang::export_name("group_sum")]]
auto GroupSum(const std::byte* args_ptr, std::size_t args_len) noexcept -> std::int32_t {
    return sdk::DispatchStreamUdf(args_ptr, args_len, RunGroupSum);
}

[[clang::export_name("word_count")]]
auto WordCount(const std::byte* args_ptr, std::size_t args_len) noexcept -> std::int32_t {
    return sdk::DispatchStreamUdf(args_ptr, args_len, RunWordCount);
}
```

---

## Executing Stream UDFs from `aerospike-client-c`

Configure `as_config_wasm` to point at the local directory holding `analytics.wasm` (no Lua files needed), then run either a Primary Index (PI) or Secondary Index (SI) query:

```c
static bool on_sum_result(const as_val* val, void* udata) {
    if (val == NULL) {
        return true;  // End of stream
    }
    int64_t* out = (int64_t*)udata;
    if (as_val_type(val) == AS_INTEGER) {
        *out = as_integer_get(as_integer_fromval(val));
    }
    return true;  // Return false to stop early without error
}

// 1. Configure client-side WASM runtime (once, or dynamically reconfigurable)
as_config_wasm wasm_cfg;
as_config_wasm_init(&wasm_cfg);
snprintf(wasm_cfg.user_path, sizeof(wasm_cfg.user_path), "/opt/app/wasm");
wasm_cfg.call_timeout_ms = 10000;
aerospike_init_wasm(&wasm_cfg);

// 2a. Primary Index (PI) aggregation: sum bin "amount" across set "orders"
as_query pi_query;
as_query_init(&pi_query, "test", "orders");
as_arraylist pi_args;
as_arraylist_init(&pi_args, 1, 0);
as_arraylist_append_str(&pi_args, "amount");
as_query_apply(&pi_query, "analytics", "sum_bin", (as_list*)&pi_args);

int64_t total = 0;
as_error err;
if (aerospike_query_foreach(&as, &err, NULL, &pi_query, on_sum_result, &total) != AEROSPIKE_OK) {
    fprintf(stderr, "PI aggregation failed (%d): %s\n", err.code, err.message);
}
as_query_destroy(&pi_query);  // Also destroys pi_args

// 2b. Secondary Index (SI) aggregation: sum bin "amount" where region_id == 2
// Prerequisite: a readable numeric secondary index exists on test.orders.region_id
// (e.g., created with aerospike_index_create(..., AS_INDEX_INTEGER) + aerospike_index_create_wait()).
as_query si_query;
as_query_init(&si_query, "test", "orders");
as_query_where_inita(&si_query, 1);
as_query_where(&si_query, "region_id", as_integer_equals(2));
as_arraylist si_args;
as_arraylist_init(&si_args, 1, 0);
as_arraylist_append_str(&si_args, "amount");
as_query_apply(&si_query, "analytics", "sum_bin", (as_list*)&si_args);

int64_t region_total = 0;
if (aerospike_query_foreach(&as, &err, NULL, &si_query, on_sum_result, &region_total) != AEROSPIKE_OK) {
    fprintf(stderr, "SI aggregation failed (%d): %s\n", err.code, err.message);
}
as_query_destroy(&si_query);
```

Notes:

- `as_query_apply()` takes ownership of the argument list (`as_query_destroy()` frees it), whereas `aerospike_key_apply()` borrows its argument list.
- Aggregation queries reject short-query mode (`AS_ERR_PARAMETER`), filter expressions (`as_policy_query.base.filter_exp` and legacy `predexp`, `AS_ERR_UNSUPPORTED_FEATURE`), and combining aggregations with query operations or Top-K/orderBy.
