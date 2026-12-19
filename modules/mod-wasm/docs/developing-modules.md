# Developing WebAssembly UDF Modules

A WebAssembly UDF module is a self-contained `wasm32-wasip1` **reactor** binary (`.wasm`) exporting one or more UDF entry functions. This guide covers toolchain setup, export rules, arguments and error handling, data types, logging, and local unit testing.

---

## Project and CMake Setup

### Toolchain (`wasi-sdk-p1.cmake`)

Guest modules target `wasm32-wasip1` using Clang from WASI SDK, configured by `modules/mod-wasm/packages/wasi-sdk/wasi-sdk-p1.cmake`:

- Sets `CMAKE_SYSTEM_NAME=WASI`, `CMAKE_SYSTEM_PROCESSOR=wasm32`, and target triple `wasm32-wasip1`.
- Compiles with C++23 (`-std=c++23`) and **`-fno-exceptions`**. Because C++ exceptions are disabled in WASI guests, fallible handler and host-operation APIs in the Guest SDK return `std::expected<T, E>` (`PluginResult`, `StreamResult`, `std::expected<..., HostError>`). Do not use `throw`, `try`, or `catch`.

### `aerospike_add_wasm_udf()`

`modules/mod-wasm/guest/CMakeLists.txt` provides `aerospike_add_wasm_udf()`:

```cmake
aerospike_add_wasm_udf(my_udf SOURCES my_udf.cc helper.cc)
```

For each target, `aerospike_add_wasm_udf()` automatically:

1. Links the static Guest SDK archive (`mod_wasm_guest_sdk`: wire codec, ABI helpers, `ArgsView`, `aerospike_udf.h`).
2. Links the Wasm `"host"` import stubs (`mod_wasm_host_abi`: `host_abi_wasm.cc`).
3. Links the required ABI exports (`mod_wasm_abi_exports`: `abi_version`, `alloc`, `dealloc`).
4. Passes `-mexec-model=reactor` to the linker so the module initializes once via `_initialize` (no `_start` / `main`) and serves repeated calls across warm linear memory.

### Building

Inside `aerospike-server`, build the host runtime and guest modules together via Pixi:

```bash
pixi run --manifest-path modules/mod-wasm/pixi.toml build
```

To configure and build the guest subproject directly with CMake (requires CMake `>= 4.4`, Ninja/LLD, and WASI SDK; pass `-DBUILD_TESTING=OFF` unless the `wasmtime` CLI and WASI-targeted Catch2 3 are also installed, and declare production `aerospike_add_wasm_udf()` targets outside `if(BUILD_TESTING)`):

```bash
cmake -S modules/mod-wasm/guest -B build-guest -G Ninja \
    -DCMAKE_TOOLCHAIN_FILE="$WASI_SDK_PREFIX/share/cmake/wasi-sdk-p1.cmake" \
    -DCMAKE_BUILD_TYPE=RelWithDebInfo \
    -DCMAKE_LINKER_TYPE=LLD \
    -DBUILD_TESTING=OFF
cmake --build build-guest
```

Each `.wasm` module is self-contained — there is no Lua-style `require()` or runtime dynamic linking between `.wasm` modules. Share common code across UDFs by compiling static C++23 libraries with the WASI toolchain and linking them into your UDF targets.

---

## Reactor Model and Export Rules

### Required Reserved ABI Exports

Every `.wasm` module validated by `mod-wasm` must export five reserved ABI symbols (all supplied automatically by `aerospike_add_wasm_udf()` and the WASI reactor linker):

| Export | Wasm Signature | Purpose |
|---|---|---|
| `memory` | `memory` (index 0) | Single 32-bit linear memory (64 KiB pages) |
| `_initialize` | `() -> ()` | Runs once per slot creation; **must not call any `"host"` import** (doing so traps immediately) |
| `abi_version` | `() -> i32` | Must return `kPluginAbiVersion` (`1`) |
| `alloc` | `(i32, i32) -> i32` | Allocates `(byte_size, alignment)` for host-to-guest argument transfer |
| `dealloc` | `(i32) -> ()` | Frees a pointer returned by `alloc` (`0` is a no-op) |

Do not name any UDF entry function after these five reserved exports.

### Exporting UDF Entry Functions

Annotate each UDF entry with `[[clang::export_name("<udf_name>")]]` and the standard ABI signature:

```cpp
[[clang::export_name("my_entry")]]
auto MyEntry(const std::byte* args_ptr, std::size_t args_len) noexcept -> std::int32_t;
```

Under `-mexec-model=reactor`, Clang exports only symbols marked with `[[clang::export_name("...")]]` (or explicitly exported to `wasm-ld`), and the attribute prevents C++ name mangling.

### Entry Discovery and Naming Limits

During validation and registration, `mod-wasm` discovers all non-reserved exported functions whose Wasm type is `(i32, i32) -> i32`:

- **Entry name**: valid UTF-8, no embedded NUL, `1..127` bytes (`kMaxEntryNameBytes`).
- **Entries per module**: at most `256` discovered entries (`kMaxModuleEntries`).
- **Other exports**: non-function exports (except `memory`) and functions with other signatures are ignored during discovery.
- **Module filename**: server `udf-put` enforces `[A-Za-z0-9._$-]`, no leading `.`, no `..`, case-sensitive `.wasm` suffix, and `<= 127` bytes total (at most `122` bytes for the stem).
- **C client call name cap**: `aerospike-client-c`'s `as_udf_call` buffers cap module stems and function names at `63` bytes (`AS_UDF_MODULE_MAX_LEN` and `AS_UDF_FUNCTION_MAX_LEN`). Keep module stems and exported function names `<= 63` bytes for full client compatibility.

---

## Arguments and Error Handling

Include `"aerospike_udf.h"` and alias `namespace sdk = aerospike::wasm::sdk;`. It re-exports all value types, ABI enums, concepts, and dispatchers you need.

### Reading Positional Arguments (`ArgsView`)

`ArgsView` wraps the decoded positional `ValueList` passed by the client:

- **Count validation**: `Size()`, `Empty()`, `RequireCount(n)`, `RequireMinCount(n)`.
- **Untyped access**: `At(index)` (returns `std::expected<const Value*, PluginError>`), `AtOrNull(index)`, plus range iteration (`begin()`/`end()`).
- **Typed extractors**: `RequireInt64(i)`, `RequireFloat64(i)`, `RequireBool(i)`, `RequireString(i)`, `RequireBlob(i)`, `RequireGeoJson(i)`, `RequireTypedBlob(i)`, `RequireList(i)`, `RequireMap(i)`.

Every `Require*` helper fails with `PluginStatus::kInvalidArgs` and a descriptive message (e.g., `"argument 1 must be an integer"`) if the index is out of bounds or the type does not match.

> **Lifetime rule**: View/pointer extractors (`RequireString`, `RequireBlob`, `RequireGeoJson`, `RequireTypedBlob`, `RequireList`, `RequireMap`) borrow from the handler's argument list and must not outlive the invocation.

### Returning Errors (`PluginError` and `PluginStatus`)

Use the SDK error constructors to return failures directly from `PluginResult` or `StreamResult` handlers:

| Helper | `PluginStatus` | Use When |
|---|---|---|
| `sdk::InvalidArgs(msg)` | `kInvalidArgs` | Wrong argument count, type, or value range |
| `sdk::DomainError(msg)` | `kDomainError` | Business-logic failure (e.g., overflow, invalid state) |
| `sdk::HostFailure(err)` / `sdk::HostFailure(op, err)` | `kHostError` | Propagating a failed host call (`HostError`) |
| `sdk::MakeError(status, msg)` | Custom `PluginStatus` | Explicit status mapping |

Error messages are sent to the host best-effort, validated as UTF-8, and truncated on a UTF-8 code-point boundary to `1024` bytes. Returning any non-`kOk` status from a Record UDF aborts staged writes (see [Record UDF Rollback Semantics](record-udfs.md#staging-commit-and-rollback-guarantees)).

---

## Supported Aerospike Data Types and Limits

### Type Mapping

| Aerospike Type | `ValueTag` | Factory | Accessor |
|---|---|---|---|
| `AS_NIL` | `kNull` | `Value::Null()` | `IsNull()` |
| `AS_INTEGER` | `kInt64` | `Value::Int64(int64_t)` | `AsInt64()` |
| `AS_DOUBLE` | `kFloat64` | `Value::Float64(double)` | `AsFloat64()` |
| `AS_BOOLEAN` | `kBool` | `Value::Bool(bool)` | `AsBool()` |
| `AS_STRING` | `kString` | `Value::String(std::string)` | `AsString()` |
| `AS_BYTES` (`BLOB`/`UNDEF`) | `kBlob` | `Value::Blob(std::vector<std::byte>)` | `AsBlob()` |
| `AS_BYTES` (typed subtypes) | `kTypedBlob` | `Value::TypedBlob(subtype, bytes)` | `AsTypedBlob()` |
| `AS_LIST` | `kList` | `Value::List(ValueList)` | `AsList()` / `AsListMutable()` |
| `AS_MAP` | `kMap` | `Value::Map(ValueMap)` | `AsMap()` / `AsMapMutable()` |
| `AS_GEOJSON` | `kGeoJson` | `Value::GeoJson(std::string)` | `AsGeoJson()` |

`ValueList` and `ValueMap` are move-only containers (copying works via `Value`'s iterative copy constructor). `ValueMap` preserves insertion order and provides `EmplaceBack(key, value)` and `FindString(key)`.

### Wire Frame Bounds

Every value crossing the host/guest boundary (arguments, bin reads/writes, stream items, return values) is framed with the binary wire codec and must satisfy:

| Constant | Limit | Notes |
|---|---|---|
| `kMaxWireBytes` | `4 MiB` | Maximum encoded size of a single wire frame |
| `kMaxWireDepth` | `32` | Maximum container nesting depth (root is depth `0`; child depth `> 32` fails) |
| `kMaxWireElements` | `65,536` | Total elements in one frame (root = `1`, each list item = `1`, each map entry = `2`) |
| UTF-8 | Strict RFC 3629 | Strings and GeoJSON reject overlong encodings, UTF-16 surrogates, and `> U+10FFFF` |

### Aerospike Data-Model Constraints (`ValidateForAerospike`)

Values sent from guest to host (`SetBin`, `Stream().Write`, and Record/Server-Stream return values) undergo `ValidateForAerospike()` plus server-side structural checks:

- **Map keys**: Only `Int64`, `String`, `Blob`, or `TypedBlob(kBytesSubtypeBlob)` are allowed.
  - String map keys **must not contain embedded NUL bytes (`'\0'`)**, because Aerospike's `as_orderedmap` compares string keys with `strcmp`.
  - Duplicate map keys within the same map are rejected (`Blob` and `TypedBlob(kBytesSubtypeBlob)` with identical bytes compare equal).
- **Typed blob subtypes**: `TypedBlobValue::subtype` must be one of the 9 Aerospike particle blob subtypes: `kBytesSubtypeBlob` (4), `Java` (7), `Csharp` (8), `Python` (9), `Ruby` (10), `Php` (11), `Erlang` (12), `Vector` (16), or `Hll` (18).
- **GeoJSON & HLL validation**: When staging or returning values on the server, GeoJSON payloads are parsed and region-covered (`as_geojson_parse` + `geo_region_cover`), and HLL blobs are validated (`as_hll_is_valid`); malformed geometry or HLL bytes are rejected.
- **Map ordering note**: Maps sent from guest to host reconstruct as key-ordered `as_orderedmap`. Original Aerospike map policy flags (such as KV-ordered or unordered) are not preserved across the wire codec.

---

## Logging and Host Clock

Both `BasicContext` (Record UDFs) and `BasicStreamContext` (Stream UDFs) expose leveled logging and host wall-clock time:

```cpp
ctx.LogError("failed to parse payload");
ctx.LogWarn("missing optional bin, using default");
ctx.LogInfo("updated user stats");
ctx.LogDebug("entering aggregation loop");

const auto now_ms = ctx.NowMs();  // std::expected<std::int64_t, HostError> (Unix epoch ms)
```

### Log Routing

| Guest Method | `LogLevel` | Aerospike Server (`wasm` context) | `aerospike-client-c` |
|---|---|---|---|
| `ctx.LogError(msg)` | `kError` | `WARNING` (`AS_WASM`) | `as_log_error("[wasm] ...")` |
| `ctx.LogWarn(msg)` | `kWarn` | `WARNING` (`AS_WASM`) | `as_log_warn("[wasm] ...")` |
| `ctx.LogInfo(msg)` | `kInfo` | `INFO` (`AS_WASM`) | `as_log_info("[wasm] ...")` |
| `ctx.LogDebug(msg)` | `kDebug` | `DEBUG` (`AS_WASM`) | `as_log_debug("[wasm] ...")` |

Messages are validated as UTF-8 and truncated on a UTF-8 code-point boundary to `1024` bytes (invalid UTF-8 messages are dropped). Enable server-side verbosity in `aerospike.conf` with `context wasm info` or `context wasm debug` under `logging` (see [Managing UDFs](managing-udfs.md#server-logging-configuration)).

> **Note on `state_get`/`state_set`**: Low-level session scratch state imports exist for standalone `PluginHost` test harnesses (`SessionState`), not production deployments. Both server and client C embedders return `HostError::kUnsupported` for `state_get` and `state_set`.

---

## Unit Testing Against Mock `HostBridge`s

Because `BasicContext<Host>` and `BasicStreamContext<Host>` are templated on the C++23 concepts `RecordHostBridge` and `RecordStreamHostBridge`, you can write your UDF handler once as a function template and test it directly under Wasmtime (with Catch2) without running `asd`:

```cpp
template <sdk::RecordHostBridge Host>
auto AddCounterImpl(const sdk::BasicContext<Host>& ctx, sdk::ArgsView args) -> sdk::PluginResult {
    if (const auto ok = args.RequireCount(2U); !ok.has_value()) {
        return std::unexpected(ok.error());
    }
    const auto bin = args.RequireString(0U);
    const auto delta = args.RequireInt64(1U);
    if (!bin.has_value()) {
        return std::unexpected(bin.error());
    }
    if (!delta.has_value()) {
        return std::unexpected(delta.error());
    }

    const auto rec = ctx.Record();
    const auto cur = rec.TryGetBin(*bin);
    if (!cur.has_value()) {
        return sdk::HostFailure("get_bin", cur.error());
    }
    std::int64_t base = 0;
    if (cur->has_value()) {
        const std::int64_t* existing = (*cur)->AsInt64();
        if (existing == nullptr) {
            return sdk::DomainError("existing bin is not an integer");
        }
        base = *existing;
    }
    if ((*delta > 0 && base > std::numeric_limits<std::int64_t>::max() - *delta) ||
        (*delta < 0 && base < std::numeric_limits<std::int64_t>::min() - *delta)) {
        return sdk::DomainError("integer overflow");
    }
    const std::int64_t next = base + *delta;

    if (const auto set_ok = rec.SetBin(*bin, sdk::Value::Int64(next)); !set_ok.has_value()) {
        return sdk::HostFailure("set_bin", set_ok.error());
    }
    if (const auto upsert_ok = rec.Upsert(); !upsert_ok.has_value()) {
        return sdk::HostFailure("upsert", upsert_ok.error());
    }
    return sdk::Value::Int64(next);
}

// Production export bound to WasmHost:
[[clang::export_name("add_counter")]]
auto AddCounter(const std::byte* args_ptr, std::size_t args_len) noexcept -> std::int32_t {
    return sdk::DispatchRecordUdf(args_ptr, args_len, AddCounterImpl<sdk::WasmHost>);
}
```

In a Catch2 guest unit test, encode arguments with `aerospike::wasm::Encode()` and invoke `sdk::DispatchRecordUdf(mock_host, encoded_args.Bytes(), AddCounterImpl<MockRecordHost>)` (see `modules/mod-wasm/guest/tests/aerospike_udf_test.cc` for complete `MockRecordHost` and `MockStreamHost` reference implementations).

Run the built-in host, C API, and Wasmtime-executed guest unit tests with:

```bash
pixi run --manifest-path modules/mod-wasm/pixi.toml test
```
