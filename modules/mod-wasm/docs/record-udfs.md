# Developing Record UDFs

A Record UDF operates on a single Aerospike record during a key-value `apply` transaction or a background scan/query UDF. It can read and mutate bins, inspect and modify record metadata, create or delete the record, and return any Aerospike-compatible value to the caller.

---

## Handler Signatures and Dispatch

`sdk::DispatchRecordUdf()` accepts two handler signatures:

1. **With context** (`ContextRecordUdfHandler`): `(const sdk::Context& ctx, sdk::ArgsView args) -> sdk::PluginResult`
2. **Arguments only** (`ArgsOnlyRecordUdfHandler`): `(sdk::ArgsView args) -> sdk::PluginResult`

```cpp
[[clang::export_name("my_record_udf")]]
auto MyRecordUdf(const std::byte* args_ptr, std::size_t args_len) noexcept -> std::int32_t {
    return sdk::DispatchRecordUdf(args_ptr, args_len,
        [](const sdk::Context& ctx, sdk::ArgsView args) -> sdk::PluginResult {
            const auto rec = ctx.Record();
            // ...
            return sdk::Value::Null();
        });
}
```

---

## Reading, Writing, and Removing Bins

Access the target record through `const auto rec = ctx.Record();` (`sdk::Record` / `BasicRecord<Host>`):

| Method | Return Type | Behavior |
|---|---|---|
| `rec.GetBin(name)` | `std::expected<Value, HostError>` | Reads bin `name`; returns `HostError::kNotFound` if the bin or record does not exist |
| `rec.TryGetBin(name)` | `std::expected<std::optional<Value>, HostError>` | Translates `kNotFound` into `std::nullopt`; propagates all other `HostError`s (`kTimeout`, `kInvalidArgument`, `kStorageError`) |
| `rec.SetBin(name, value)` | `std::expected<void, HostError>` | Stages `value` in the record's update cache. Passing `Value::Null()` stages bin deletion (`AS_NIL`) |
| `rec.RemoveBin(name)` | `std::expected<void, HostError>` | Stages bin deletion (`AS_NIL`) in the update cache |
| `rec.NumBins()` | `std::expected<std::uint16_t, HostError>` | Returns the count of loaded storage bins (`0` on an unopened record) |
| `rec.BinNames()` | `std::expected<std::vector<std::string>, HostError>` | Returns bin names currently in loaded storage (`kNotFound` on an unopened record) |

### Important Bin Contracts

- **Bin name bounds**: Valid UTF-8, no embedded NUL, `0..15` bytes (`kMaxBinNameBytes = 15`). Invalid bin names fail with `HostError::kInvalidArgument`.
- **Staged cache visibility**: `GetBin()` and `TryGetBin()` read staged cache edits before falling back to loaded storage, whereas `NumBins()` and `BinNames()` reflect loaded storage state until `Create()` or `Update()` applies cached edits.
- **Bin count and cache limits**: Aerospike limits UDF records to `512` bins (`UDF_BIN_LIMIT`) and `1024` cached updates (`UDF_UPDATE_LIMIT`). Exceeding the update cache returns `HostError::kTooLarge` (which, when propagated via `sdk::HostFailure()`, reports `AS_ERR_UDF_EXECUTION` to the client) and flags `too_many_bins` so any subsequent `execute_updates()` fails internally with `AS_ERR_BIN_NAME` and rolls back pending writes even if the guest ignores the error.

---

## Record Metadata

Every metadata method returns `std::expected<T, HostError>`, where `T` is the success type listed below:

| Method | Success Type (`T`) | Notes |
|---|---|---|
| `rec.Key()` / `rec.TryKey()` | `Value` / `std::optional<Value>` | User key (stored key, or client-supplied key from the transaction message); `kNotFound` / `std::nullopt` if absent |
| `rec.DigestBytes()` | `sdk::Digest` (`std::array<std::byte, 20>`) | Record's 20-byte RIPEMD-160 digest |
| `rec.SetName()` / `rec.TrySetName()` | `std::string` / `std::optional<std::string>` | Record's set name; `kNotFound` / `std::nullopt` if none |
| `rec.Generation()` | `std::uint16_t` | Generation counter (`0` on an unopened record) |
| `rec.Ttl()` | `std::uint32_t` | Remaining TTL in seconds (`0` if never-expire, already expired, or unopened) |
| `rec.SetTtl(ttl)` | `void` | Sets write-side TTL in seconds: ordinary TTLs are `0 .. 315,360,000` (`MAX_ALLOWED_TTL`, 10 years; `0` = set/namespace default), plus special values `UINT32_MAX` (never expire) and `UINT32_MAX - 1` (preserve existing TTL on update / default on create). Validation (including namespace expiration policy when `nsup-period = 0` without `allow-ttl-without-nsup`) runs at final write time (`udf_master_write()`), so `SetTtl()` itself can succeed before persistence rejects an invalid/disallowed TTL. **Returns `HostError::kUnsupported` in background UDFs (`FROM_IUDF`)** |
| `rec.DropKey()` | `void` | Clears the stored user key on the storage descriptor (`kNotFound` if unopened) |
| `rec.LastUpdateTimeMs()` | `std::uint64_t` | Last update timestamp in Unix epoch milliseconds (`0` if unset or unopened) |
| `rec.Size()` | `std::uint32_t` | Storage size in bytes (`0` if unopened) |

---

## Record Lifecycle and Rollback Semantics

| Method | Return Type | Behavior |
|---|---|---|
| `rec.Exists()` | `std::expected<bool, HostError>` | Returns `true` if the record is open and live (also `true` after `Create()` before persistence, and while `Remove()` is staged) |
| `rec.Create()` | `std::expected<void, HostError>` | Applies currently staged bin edits to create a new record (accepts an unopened record or an open record with zero bins; `kStorageError` otherwise) |
| `rec.Update()` | `std::expected<void, HostError>` | Applies currently staged bin edits to an existing record (`kStorageError` if record does not exist) |
| `rec.Upsert()` | `std::expected<void, HostError>` | Checks `Exists()`, then calls `Update()` if present or `Create()` otherwise |
| `rec.Remove()` | `std::expected<void, HostError>` | Discards prior cached bin edits and stages record deletion (`kStorageError` if unopened) |

### Staging, Commit, and Rollback Guarantees

1. **Staging is in-memory only**: `SetBin()` and `RemoveBin()` write only to `udf_record`'s in-memory update cache. `SetTtl()` and `DropKey()` do **not** trigger persistence on their own.
2. **Lifecycle calls apply edits in memory**: Calling `Create()`, `Update()`, `Upsert()`, or `Remove()` applies currently staged edits to the in-memory storage descriptor and marks the transaction as having updates. Any `SetBin()`/`RemoveBin()` calls made *after* `Update()` require another `Update()` to be included. Returning `PluginStatus::kOk` without calling a lifecycle method completes as a read without persisting changes.
3. **Zero-bin edge cases**: Removing the last remaining bin and calling `Update()` deletes the record at persistence time; calling `Create()` with zero bins can fail at final persistence.
4. **Pre-persistence rollback vs post-write ambiguity**: Final storage persistence (`udf_master_write()`) executes **only after** the UDF returns `PluginStatus::kOk` within the transaction deadline (and passes MRT checks if applicable). Any failure **before** persistence aborts the write with **zero storage persistence**:
   - Returning a non-`kOk` `PluginStatus` (`InvalidArgs`, `DomainError`, `HostFailure`, etc.)
   - A Wasm trap (out-of-bounds memory access, divide-by-zero, `unreachable`, etc.)
   - A guest execution or pre-write server timeout / cancellation (including post-call deadline checks before `udf_master_write()`)
   - Invalid final return value (`ValidateForAerospike()`, invalid GeoJSON/HLL, or wire limit exceeded) or rejected write-time TTL/storage policy

   However, once `udf_master_write()` commits on the master node, a subsequent **client timeout, network disconnect, or replication timeout** can occur after the write has already persisted. In `aerospike-client-c`, check `err.in_doubt`: when `err.in_doubt == true`, the write outcome is ambiguous and blindly retrying non-idempotent mutations (such as counter increments) can double-apply the change.
5. **Propagate `SetBin` errors**: A rejected `SetBin()` call (for example, invalid map key, bad GeoJSON, or invalid HLL) returns a negative `HostError` to the guest without aborting the invocation by itself. Always check the return value and return `sdk::HostFailure(...)` so earlier staged updates roll back cleanly.

### Background Record UDFs (`FROM_IUDF`)

Record UDFs can also run as background scan or secondary-index query UDFs. Keep these transaction rules in mind:

- **Existing records only**: Internal background transactions cannot create missing records (`AS_ERR_NOT_FOUND` is raised before the UDF executes if the record is absent or not live).
- **No per-record client return value**: Background UDFs do not return individual UDF return values to the submitting client.
- **No `SetTtl()`**: `rec.SetTtl()` returns `HostError::kUnsupported` (background transactions share the origin request message across concurrent records).
- **Shared arguments**: Shared argument containers passed across records are traversed read-only safely by `mod-wasm`.

---

## Example 1: Record Create or Update

This example creates or updates a user profile record (`name` and `email` bins), increments a `visits` counter with overflow checks, optionally sets a validated TTL, and returns a map with `created` and `visits`.

```cpp
#include <cstddef>
#include <cstdint>
#include <limits>
#include <string>
#include <utility>

#include "aerospike_udf.h"

namespace sdk = aerospike::wasm::sdk;

namespace {

constexpr std::uint32_t kMaxAllowedTtlSec = 315'360'000U;  // 10 years (MAX_ALLOWED_TTL)
constexpr std::uint32_t kTtlNeverExpire = std::numeric_limits<std::uint32_t>::max();
constexpr std::uint32_t kTtlDontUpdate = std::numeric_limits<std::uint32_t>::max() - 1U;

[[nodiscard]] constexpr auto IsValidAerospikeTtl(std::uint32_t ttl) noexcept -> bool {
    return ttl <= kMaxAllowedTtlSec || ttl == kTtlNeverExpire || ttl == kTtlDontUpdate;
}

}  // namespace

[[clang::export_name("upsert_profile")]]
auto UpsertProfile(const std::byte* args_ptr, std::size_t args_len) noexcept -> std::int32_t {
    return sdk::DispatchRecordUdf(args_ptr, args_len,
        [](const sdk::Context& ctx, sdk::ArgsView args) -> sdk::PluginResult {
            if (const auto ok = args.RequireMinCount(2U); !ok.has_value()) {
                return std::unexpected(ok.error());
            }
            const auto name = args.RequireString(0U);
            const auto email = args.RequireString(1U);
            if (!name.has_value()) {
                return std::unexpected(name.error());
            }
            if (!email.has_value()) {
                return std::unexpected(email.error());
            }
            if (name->empty()) {
                return sdk::DomainError("name must not be empty");
            }

            const auto rec = ctx.Record();
            const auto exists = rec.Exists();
            if (!exists.has_value()) {
                return sdk::HostFailure("exists", exists.error());
            }

            std::int64_t visits = 1;
            if (*exists) {
                const auto cur = rec.TryGetBin("visits");
                if (!cur.has_value()) {
                    return sdk::HostFailure("get_bin", cur.error());
                }
                if (cur->has_value()) {
                    const std::int64_t* count = (*cur)->AsInt64();
                    if (count == nullptr) {
                        return sdk::DomainError("bin 'visits' is not an integer");
                    }
                    if (*count < 0 || *count == std::numeric_limits<std::int64_t>::max()) {
                        return sdk::DomainError("bin 'visits' out of range");
                    }
                    visits = *count + 1;
                }
            }

            if (args.Size() >= 3U) {
                const auto ttl = args.RequireInt64(2U);
                if (!ttl.has_value()) {
                    return std::unexpected(ttl.error());
                }
                if (*ttl < 0 || *ttl > static_cast<std::int64_t>(kTtlNeverExpire) ||
                    !IsValidAerospikeTtl(static_cast<std::uint32_t>(*ttl))) {
                    return sdk::InvalidArgs("ttl must be in [0, 315360000], UINT32_MAX, or UINT32_MAX - 1");
                }
                if (const auto st = rec.SetTtl(static_cast<std::uint32_t>(*ttl)); !st.has_value()) {
                    return sdk::HostFailure("set_ttl", st.error());
                }
            }

            if (const auto st = rec.SetBin("name", sdk::Value::String(std::string{*name})); !st.has_value()) {
                return sdk::HostFailure("set_bin(name)", st.error());
            }
            if (const auto st = rec.SetBin("email", sdk::Value::String(std::string{*email})); !st.has_value()) {
                return sdk::HostFailure("set_bin(email)", st.error());
            }
            if (const auto st = rec.SetBin("visits", sdk::Value::Int64(visits)); !st.has_value()) {
                return sdk::HostFailure("set_bin(visits)", st.error());
            }

            const auto commit = *exists ? rec.Update() : rec.Create();
            if (!commit.has_value()) {
                return sdk::HostFailure(*exists ? "update" : "create", commit.error());
            }

            sdk::ValueMap reply;
            reply.EmplaceBack(sdk::Value::String("created"), sdk::Value::Bool(!*exists));
            reply.EmplaceBack(sdk::Value::String("visits"), sdk::Value::Int64(visits));
            return sdk::Value::Map(std::move(reply));
        });
}
```

---

## Example 2: Basic Statistics Management

This example mirrors Aerospike's statistics Record UDF: given a new numeric sample, it atomically updates `min`, `max`, `sum`, `count`, and `avg` bins on the record, emits a debug log to the `wasm` log context, and returns the updated summary map.

```cpp
#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <expected>
#include <limits>
#include <string>
#include <string_view>
#include <utility>

#include "aerospike_udf.h"

namespace sdk = aerospike::wasm::sdk;

namespace {

auto ReadIntBinOr(const sdk::Record& rec, std::string_view bin, std::int64_t fallback)
    -> std::expected<std::int64_t, sdk::PluginError> {
    const auto val = rec.TryGetBin(bin);
    if (!val.has_value()) {
        return sdk::HostFailure("get_bin", val.error());
    }
    if (!val->has_value()) {
        return fallback;
    }
    const std::int64_t* num = (*val)->AsInt64();
    if (num == nullptr) {
        return sdk::DomainError("expected integer bin: " + std::string{bin});
    }
    return *num;
}

}  // namespace

[[clang::export_name("record_sample")]]
auto RecordSample(const std::byte* args_ptr, std::size_t args_len) noexcept -> std::int32_t {
    return sdk::DispatchRecordUdf(args_ptr, args_len,
        [](const sdk::Context& ctx, sdk::ArgsView args) -> sdk::PluginResult {
            if (const auto ok = args.RequireCount(1U); !ok.has_value()) {
                return std::unexpected(ok.error());
            }
            const auto sample = args.RequireInt64(0U);
            if (!sample.has_value()) {
                return std::unexpected(sample.error());
            }

            const auto rec = ctx.Record();
            const auto count = ReadIntBinOr(rec, "count", 0);
            const auto sum = ReadIntBinOr(rec, "sum", 0);
            const auto min_val = ReadIntBinOr(rec, "min", *sample);
            const auto max_val = ReadIntBinOr(rec, "max", *sample);
            if (!count.has_value()) {
                return std::unexpected(count.error());
            }
            if (!sum.has_value()) {
                return std::unexpected(sum.error());
            }
            if (!min_val.has_value()) {
                return std::unexpected(min_val.error());
            }
            if (!max_val.has_value()) {
                return std::unexpected(max_val.error());
            }

            if (*count < 0 || *count == std::numeric_limits<std::int64_t>::max()) {
                return sdk::DomainError("count out of range");
            }
            if ((*sample > 0 && *sum > std::numeric_limits<std::int64_t>::max() - *sample) ||
                (*sample < 0 && *sum < std::numeric_limits<std::int64_t>::min() - *sample)) {
                return sdk::DomainError("sum overflow");
            }

            const std::int64_t next_count = *count + 1;
            const std::int64_t next_sum = *sum + *sample;
            const std::int64_t next_min = (*count == 0) ? *sample : std::min(*min_val, *sample);
            const std::int64_t next_max = (*count == 0) ? *sample : std::max(*max_val, *sample);
            const double next_avg = static_cast<double>(next_sum) / static_cast<double>(next_count);

            if (const auto st = rec.SetBin("count", sdk::Value::Int64(next_count)); !st.has_value()) {
                return sdk::HostFailure("set_bin(count)", st.error());
            }
            if (const auto st = rec.SetBin("sum", sdk::Value::Int64(next_sum)); !st.has_value()) {
                return sdk::HostFailure("set_bin(sum)", st.error());
            }
            if (const auto st = rec.SetBin("min", sdk::Value::Int64(next_min)); !st.has_value()) {
                return sdk::HostFailure("set_bin(min)", st.error());
            }
            if (const auto st = rec.SetBin("max", sdk::Value::Int64(next_max)); !st.has_value()) {
                return sdk::HostFailure("set_bin(max)", st.error());
            }
            if (const auto st = rec.SetBin("avg", sdk::Value::Float64(next_avg)); !st.has_value()) {
                return sdk::HostFailure("set_bin(avg)", st.error());
            }
            if (const auto st = rec.Upsert(); !st.has_value()) {
                return sdk::HostFailure("upsert", st.error());
            }

            ctx.LogDebug("updated record statistics");

            sdk::ValueMap out;
            out.EmplaceBack(sdk::Value::String("count"), sdk::Value::Int64(next_count));
            out.EmplaceBack(sdk::Value::String("sum"), sdk::Value::Int64(next_sum));
            out.EmplaceBack(sdk::Value::String("min"), sdk::Value::Int64(next_min));
            out.EmplaceBack(sdk::Value::String("max"), sdk::Value::Int64(next_max));
            out.EmplaceBack(sdk::Value::String("avg"), sdk::Value::Float64(next_avg));
            return sdk::Value::Map(std::move(out));
        });
}
```

---

## Invoking Record UDFs from Clients

### C Client (`aerospike_key_apply`)

```c
as_key key;
as_key_init(&key, "test", "metrics", "sensor-42");

as_arraylist args;
as_arraylist_init(&args, 1, 0);
as_arraylist_append_int64(&args, 75);

as_error err;
as_val* result = NULL;
as_status st = aerospike_key_apply(&as, &err, NULL, &key,
    "stats", "record_sample", (as_list*)&args, &result);

if (st != AEROSPIKE_OK) {
    fprintf(stderr, "UDF error (%d): %s\n", err.code, err.message);
} else if (result != NULL && as_val_type(result) == AS_MAP) {
    as_map* m = as_map_fromval(result);
    as_string k_avg;
    as_string_init(&k_avg, "avg", false);
    as_val* avg = as_map_get(m, (as_val*)&k_avg);
    if (avg != NULL && as_val_type(avg) == AS_DOUBLE) {
        printf("avg = %.2f\n", as_double_get(as_double_fromval(avg)));
    }
}

as_val_destroy(result);
as_arraylist_destroy(&args);
as_key_destroy(&key);
```

### Interoperability with Unmodified Clients

Because the Aerospike Record UDF apply wire protocol sends only `(module_stem, function_name, args_list)`, **any existing Aerospike client** (Java, Python, Go, Node.js, C#, or older C clients) can execute already-registered `.wasm` Record UDFs without client changes. On the server, `udf_master_apply()` checks `mod-wasm` before `mod-lua` and routes the call automatically.

> **Registration note**: Unmodified clients whose UDF registration helpers hardcode `udf-type=LUA` cannot register `.wasm` modules directly (the server requires `udf-type=WASM` for `.wasm` files). Register `.wasm` modules using `aerospike-client-c` (`AS_UDF_TYPE_WASM`) or `asinfo` (`udf-put:...;udf-type=WASM;...`), then invoke them from any client.
