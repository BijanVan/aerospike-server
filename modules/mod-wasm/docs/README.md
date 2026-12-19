# Aerospike WebAssembly UDF Development Guide

Aerospike WebAssembly User-Defined Functions (`mod-wasm`) let you run developer-written C++23 logic inside the Aerospike database server — and inside `aerospike-client-c` for stream aggregations — compiled to `wasm32-wasip1` WebAssembly reactor binaries and sandboxed by Wasmtime.

`mod-wasm` runs alongside `mod-lua` through Aerospike's shared `as_module` subsystem. Existing Lua UDFs continue to work unchanged, while `.wasm` modules bring static typing, linear-memory isolation, deterministic bounds enforcement, and JIT-compiled native execution.

## Guide Map

| Guide | Audience | Covers |
|---|---|---|
| **[Developing UDF Modules](developing-modules.md)** | UDF developers | WASI SDK & CMake setup (`aerospike_add_wasm_udf()`), reactor export rules, `ArgsView`, data types & wire limits, logging, and mock-host unit testing |
| **[Developing Record UDFs](record-udfs.md)** | UDF developers | Single-record bin/metadata/lifecycle APIs, staging & rollback guarantees, background UDFs, annotated examples, and client invocation |
| **[Developing Stream UDFs](stream-udfs.md)** | UDF & C SDK developers | Dual-scope (`kServer` / `kClient`) aggregation model, PI & SI queries, C client setup (zero Lua stubs), and annotated examples |
| **[Managing UDFs & Operations](managing-udfs.md)** | Operators & C build engineers | Registration (`AS_UDF_TYPE_WASM` & `asinfo`), cluster convergence (`wasm-modules`), `aerospike.conf`, `as_config_wasm`, and `USE_WASM` linking |
| **[Security, Sandbox, Limitations & Best Practices](security-and-best-practices.md)** | Operators & architects | Wasmtime sandbox, filename/extension rules, `allow-unsafe-lua`, stem conflicts, known limitations, and production best practices |
| **[Architecture & Design](design.md)** | Engine contributors | Runtime internals, wire codec, `CallGate`, memory/VA governance, preemption, and SMD state machine |

---

## Record UDFs vs Stream UDFs

Aerospike supports two types of WebAssembly UDFs:

| Aspect | Record UDF | Stream UDF |
|---|---|---|
| **Input** | One target Aerospike record + positional arguments | Stream of records (server stage) or partial values (client stage) + positional arguments |
| **Execution location** | Server only (`asd`) | Dual-scope: server nodes (`StreamScope::kServer`), then client SDK (`StreamScope::kClient`) |
| **Record mutation** | Mutable (`SetBin`, `RemoveBin`, `Create`, `Update`, `Upsert`, `Remove`, `SetTtl`, `DropKey`) | Read-only (`BasicReadOnlyRecord` on server; no record access on client) |
| **Invocation** | `aerospike_key_apply()` or background scan/query UDF | `as_query_apply()` + `aerospike_query_foreach()` (PI or SI query) |
| **Client support** | Any Aerospike client can invoke registered `.wasm` Record UDFs | Client-side `.wasm` reduction requires `aerospike-client-c` built with `USE_WASM=1` |

---

## When to Use UDFs vs CDT `operate()` and Expressions

Before writing a UDF, check whether Aerospike's built-in atomic [List/Map CDT operations](https://aerospike.com/docs/develop/data-types/collections/) chained via `operate()` or Aerospike Expressions already cover your requirement. Single-record `operate()` transactions avoid guest serialization and scale better than UDFs.

WebAssembly UDFs are a strong fit when you need:

- **Custom atomic multi-bin or collection invariants** that cannot be expressed cleanly with built-in CDT operations or expressions.
- **Background record maintenance** applied across records via a scan or secondary-index background UDF.
- **Custom distributed aggregations** using a dual-scope Stream UDF over a primary-index (PI) or secondary-index (SI) query.

---

## UDF Development Lifecycle

1. **Design the data model** and decide which bins, types, and invariants belong in the UDF.
2. **Write the module in C++23** against `aerospike_udf.h`, keeping handlers stateless and concept-parameterized (`BasicContext<Host>` / `BasicStreamContext<Host>`).
3. **Unit test locally** against mock `HostBridge` implementations under Wasmtime before touching a cluster.
4. **Compile to a `.wasm` reactor** via `aerospike_add_wasm_udf()` (`wasi-sdk-p1.cmake`, `-mexec-model=reactor`).
5. **Register on the cluster** via `aerospike_udf_put(..., AS_UDF_TYPE_WASM, ...)` or `asinfo -v "udf-put:..."`.
6. **Verify cluster convergence** with `asinfo -v "wasm-modules"` (`state=ok` and matching `sha256` on every node).
7. **Execute** from application clients (and stage the same `.wasm` locally for Stream UDFs).

---

## Quick Start: "Hello World" Record UDF

### 1. Write the UDF (`hello.cc`)

Every exported UDF entry is a `noexcept` function with signature `(const std::byte*, std::size_t) -> std::int32_t` annotated with `[[clang::export_name("...")]]`. `sdk::DispatchRecordUdf()` handles linear-memory bounds checks, argument decoding, result encoding, and error reporting.

```cpp
#include <cstddef>
#include <cstdint>
#include <string>

#include "aerospike_udf.h"

namespace sdk = aerospike::wasm::sdk;

[[clang::export_name("hello_world")]]
auto HelloWorld(const std::byte* args_ptr, std::size_t args_len) noexcept -> std::int32_t {
    return sdk::DispatchRecordUdf(args_ptr, args_len, [](sdk::ArgsView args) -> sdk::PluginResult {
        if (args.Empty()) {
            return sdk::Value::String("Hello World!");
        }
        const auto name = args.RequireString(0U);
        if (!name.has_value()) {
            return std::unexpected(name.error());
        }
        return sdk::Value::String("Hello, " + std::string{*name} + "!");
    });
}
```

### 2. Build `hello.wasm` with CMake

In your guest `CMakeLists.txt` (using the WASI SDK toolchain `wasi-sdk-p1.cmake` and `aerospike_add_wasm_udf()` from `modules/mod-wasm/guest/CMakeLists.txt`):

```cmake
aerospike_add_wasm_udf(hello SOURCES hello.cc)
```

With the repository's Pixi toolchain:

```bash
pixi run --manifest-path modules/mod-wasm/pixi.toml build
```

This produces `hello.wasm` under the guest `bin/` directory (`modules/mod-wasm/build/default/guest/bin/` for targets declared in `modules/mod-wasm/guest/CMakeLists.txt`). See [Developing UDF Modules](developing-modules.md#project-and-cmake-setup) for standalone CMake configuration.

### 3. Register on the Cluster

Register `hello.wasm` via the C client (`AS_UDF_TYPE_WASM`), which works for any module size up to server limits:

```c
// `wasm_bytes` and `wasm_size` hold the raw contents of `hello.wasm` read in binary mode.
as_bytes content;
as_bytes_init_wrap(&content, wasm_bytes, wasm_size, false);

as_error err;
if (aerospike_udf_put(&as, &err, NULL, "hello.wasm", AS_UDF_TYPE_WASM, &content) != AEROSPIKE_OK) {
    fprintf(stderr, "udf_put failed (%d): %s\n", err.code, err.message);
} else {
    aerospike_udf_put_wait(&as, &err, NULL, "hello.wasm", 50);
}
as_bytes_destroy(&content);
```

For small modules (`< ~96 KiB` raw binary — larger binaries such as unstripped `RelWithDebInfo` builds exceed Linux's ~128 KiB per-argument shell limit), you can also register directly via `asinfo`:

```bash
B64=$(base64 -w0 hello.wasm)
asinfo -v "udf-put:filename=hello.wasm;content-len=${#B64};udf-type=WASM;content=${B64}"
```

Verify that every node compiled and published the module:

```bash
asinfo -v "wasm-modules"
# Example output:
# name=hello,state=ok,gen=1,sha256=<64-hex-chars>;
```

### 4. Execute from the C Client

```c
as_key key;
as_key_init(&key, "test", "demo", "k1");

as_arraylist args;
as_arraylist_init(&args, 1, 0);
as_arraylist_append_str(&args, "Aerospike");

as_error err;
as_val* result = NULL;
if (aerospike_key_apply(&as, &err, NULL, &key, "hello", "hello_world",
        (as_list*)&args, &result) != AEROSPIKE_OK) {
    fprintf(stderr, "apply failed (%d): %s\n", err.code, err.message);
} else if (result != NULL && as_val_type(result) == AS_STRING) {
    printf("Result: %s\n", as_string_get(as_string_fromval(result)));
}

as_val_destroy(result);
as_arraylist_destroy(&args);
as_key_destroy(&key);
```

Notice that the module name passed to `aerospike_key_apply()` is the filename stem (`"hello"`, without `.wasm`), matching `mod-lua` conventions.
