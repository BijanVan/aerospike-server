# `mod-wasm` Architecture & Design

This document describes the architecture, ABI contracts, concurrency protocols, preemption and rollback guarantees, and module lifecycle of WebAssembly UDFs (`mod-wasm`) across `aerospike-server` and `aerospike-client-c`.

---

## 1. System Architecture & Boundaries

`mod-wasm` separates WebAssembly compilation and sandboxing (C++23 + Wasmtime v51.0.1) from Aerospike's pure-C99 server embedder (`as/src/base/mod_wasm.c`) and pure-C client embedder (`aerospike-client-c/src/main/aerospike/mod_wasm.c`) behind a narrow, exception-free C ABI (`modules/mod-wasm/c_api/inc/mod_wasm_runtime.h`).

```mermaid
flowchart TB
    subgraph Guest["Wasm Guest Artifact (wasm32-wasip1 reactor)"]
        UDF["User C++23 UDF<br/>aerospike_udf.h / plugin_entry.h"]
        GABI["host_abi_wasm.cc + plugin_abi_exports.cc"]
        GWIRE["shared/ wire_value + plugin_abi"]
        UDF --> GABI --> GWIRE
    end

    subgraph Runtime["libmod_wasm.a (C++23 static archive, -fPIC)"]
        direction TB
        CAPI["c_api/src/mod_wasm_c_api.cc<br/>Opaque C ABI + ThreadWorkerSlot"]
        HOST["host/PluginRuntime + PluginWorker + PluginSlot<br/>CallGate, MemoryBudget, Epoch Ticker"]
        HWIRE["shared/ wire_value + plugin_abi"]
        CAPI --> HOST
        HOST --> HWIRE
    end

    WT["libwasmtime.so (v51.0.1, dynamically linked)<br/>Cranelift JIT + mmap Linear Memory"]

    subgraph Server["aerospike-server (Pure-C99 Embedder)"]
        SMOD["as/src/base/mod_wasm.c<br/>as_module mod_wasm"]
        SLUA["mod_lua"]
        SDISP["udf.c / aggr.c / udf_cask.c / smd.c<br/>WASM-first dispatch + SMD"]
        SDISP --> SMOD
        SDISP --> SLUA
    end

    subgraph Client["aerospike-client-c (Pure-C Embedder)"]
        CMOD["src/main/aerospike/mod_wasm.c<br/>as_module mod_wasm + rt_box"]
        CLUA["mod_lua"]
        CQRY["aerospike_query.c<br/>Local engine dispatch"]
        CUDF["aerospike_udf.c<br/>Server info UDF mgmt"]
        CQRY --> CMOD
        CQRY --> CLUA
    end

    SMOD -- "mod_wasm_runtime.h<br/>(C ABI)" --> CAPI
    CMOD -- "mod_wasm_runtime.h<br/>(C ABI)" --> CAPI
    HOST --> WT
    WT <== "Linear memory + host.* imports<br/>(Binary wire frames)" ==> Guest
```

### 1.1 Component & Build Separation

| Layer | Implementation | Packaging & Linking |
|---|---|---|
| **Shared codec & ABI** | `modules/mod-wasm/shared/{inc,src}` (C++23) | Compiled into both host (`mod_wasm_shared_obj`) and guest (`mod_wasm_guest_sdk`) so framing, UTF-8, and numeric ABI constants cannot drift. |
| **Host runtime** | `modules/mod-wasm/host/{inc,src}` (C++23) | Owns Wasmtime `Engine`, `Linker`, `PluginRuntime`, `PluginWorker`, `PluginSlot`, and SHA-256 hashing. |
| **C ABI shim** | `modules/mod-wasm/c_api/{inc,src}` (C++23 -> `extern "C"`) | Bundled with `shared` + `host` into a single static archive `libmod_wasm.a`. Guarantees no C++ exceptions escape the `extern "C"` boundary. |
| **Server embedder** | `as/src/base/mod_wasm.c`, `as/include/base/mod_wasm.h` (C99) | Links `libmod_wasm.a` statically and `libwasmtime.so` dynamically with `$ORIGIN/../lib/aerospike/mod-wasm` `RPATH` (staging `libwasmtime.so`, `libstdc++.so.6`, `libgcc_s.so.1`). |
| **Client embedder** | `aerospike-client-c/src/main/aerospike/mod_wasm.c` (C) | With `USE_WASM=1` (`-DAS_USE_WASM`), extracts `libmod_wasm.a` objects into `libaerospike.{a,so}` and stages `libwasmtime.so` under `$ORIGIN/mod-wasm`. With `USE_WASM=0`, compiles a linkable stub (`source = NULL`): direct `mod_wasm` `validate`/`apply_stream` hooks fail closed returning `1`, while `mod_wasm_client_prepare_stream()` returns `false` so normal `aerospike_query_foreach()` bypasses WASM and selects `mod_lua`. |

### 1.2 Opaque C ABI (`mod_wasm_runtime.h`)

The C boundary enforces three structural invariants:

1. **No C++ headers or exceptions across `extern "C"`**: Server (`-std=gnu99`) and client C files include only `mod_wasm_runtime.h`. No C++ exception escapes any C ABI function; fallible entry points map exceptions to error status codes and optional `err_buf` diagnostics.
2. **Zero-copy borrowed value views**: `mod_wasm_val` is a 16-byte handle holding `{ std::unique_ptr<Value> owned; const Value* borrowed; }`. Outbound callbacks (`rec_set_bin`, `stream_write`, `list_foreach`, `map_foreach`) construct stack-allocated borrowed views with zero heap allocation; inbound returns (`rec_get_bin`, `rec_key`, `stream_read`, `out_result`) transfer owned handles freed via `mod_wasm_val_destroy()`. Mutators (`mod_wasm_val_list_push`, `mod_wasm_val_map_put`) guard against self-insertion and key/value handle aliasing before taking ownership.
3. **Strict ownership isolation across the boundary**: `mod_wasm_val_t` handles are always allocated and destroyed inside `libmod_wasm.a` (`mod_wasm_val_destroy()`), while `as_val` objects are always allocated and destroyed on the embedder side (`as_val_destroy()` / `cf_free()`). Neither side ever frees memory allocated by the other, keeping the boundary safe under arbitrary embedder allocators.

### 1.3 Shared `as_module` Coexistence with `mod_lua`

Both server and client expose `extern as_module mod_wasm` implementing `as_module_hooks` alongside `mod_lua`, plus extended internal entry points where the legacy `as_module` interface is too narrow:

| Hook / Event | Server `mod_wasm` | Client `mod_wasm` (`USE_WASM=1`) | Notes |
|---|---|---|---|
| `AS_MODULE_EVENT_CONFIGURE` | Creates/replaces global runtime (`cf_crash` on failure); records `g_config.mod_lua.user_path` | Swaps lazy refcounted `mod_wasm_rt_box`; increments `config_gen` | Server config is immutable post-boot; client supports live reconfiguration. |
| `AS_MODULE_EVENT_FILE_SCAN` | No-op (`0`) | Scans `user_path` (or `AS_CONFIG_WASM_USER_PATH` then `lua_fallback_path`) | Server modules arrive via SMD `FILE_ADD`. |
| `AS_MODULE_EVENT_FILE_ADD` | Compiles/registers `<user_path>/<file>` via `RegisterFile` | Locates `<stem>.wasm` on disk and registers via `RegisterFile` | Requires `.wasm` suffix. |
| `AS_MODULE_EVENT_FILE_REMOVE` | Unpublishes stem | Unpublishes stem | Sweeps idle worker slots. |
| `AS_MODULE_EVENT_CLEAR_CACHE` | `RenewCache()` | `RenewCache()` | Renews generations and retries non-stale failed modules. |
| `validate` | Non-publishing `Validate()` | Non-publishing `Validate()` on retained `rt_box` | Uses `ModuleContract::DiscoverAll()`. |
| `apply_record` | Delegates to `mod_wasm_apply_record_ex()` | `NULL` | Record UDFs run server-side only. |
| `apply_stream` | Delegates to `mod_wasm_apply_stream_ex()` | Prepares & runs `StreamScope::kClient` | Extended entry points carry `out_err_code`, deadlines, and abandonment callbacks. |

**Dispatch invariants**:
- **WASM-first resolution**: On server, `udf_master_apply()` and `aggr_query_init()` check `mod_wasm_has(stem)` before `mod_lua`. Because `mod_wasm_has()` returns `true` for both published and failed/stale stems, a broken WASM module never falls through to Lua.
- **Per-query engine pinning**: `aggr_query_init()` records `aggr_call.is_wasm = mod_wasm_has(call->def.filename)` once at job start so mid-flight registrations or removals cannot split slices of one query across engines.
- **Record handle refcounting**: In `udf_master_apply()`, `as_val_reserve(urec)` is skipped when `is_wasm == true` because WASM borrows `as_rec*` synchronously for the call duration rather than handing ownership to Lua userdata GC.
- **Error-string preservation**: `mod_wasm_apply_record_ex()` always returns `0` (putting failure details in `res->is_success = false` and Aerospike status in `*out_err_code`), preventing `udf_master_apply()` from clobbering the diagnostic with `as_module_err_string()`.

---

## 2. Guest Reactor ABI & Wire Codec

### 2.1 Reactor Model & Hardened Wasmtime Engine

Guest modules target `wasm32-wasip1` linked with `-mexec-model=reactor` (configured by `wasi-sdk-p1.cmake` and `aerospike_add_wasm_udf()`). Unlike WASI commands (`_start`), a reactor executes `_initialize` once per slot instantiation and then services repeated UDF invocations on warm linear memory.

`CreateHardenedEngine()` configures a capability-restricted Cranelift engine (`OptLevel::Speed`, parallel compilation, `max_wasm_stack = 512 KiB`, `epoch_interruption = true`; Cranelift NaN canonicalization is not enabled, and `host.now_ms` exposes live host wall-clock time):
- **Enabled Wasm proposals**: bulk memory, reference types, SIMD, multi-value.
- **Disabled proposals**: threads, shared memory, multi-memory, memory64, tail calls, GC (`wasm_gc` and `gc_support`), function references, exceptions, relaxed SIMD, component model, custom page sizes.
- **Inert WASI stubs**: Only 4 `wasi_snapshot_preview1` imports are linked to satisfy WASI libc startup/teardown without granting OS access: `fd_close`, `fd_seek`, `fd_write` (returning `EBADF = 8`) and `poll_oneoff` (returning `ENOSYS = 52`). Any module importing filesystem, clock, random, or environment WASI calls fails pre-linking (`HostInitErrorKind::kLinkError`).

### 2.2 Required Reactor Exports & Entry Discovery

Every reactor must export 5 reserved ABI symbols:

| Export | Wasm Signature | Contract |
|---|---|---|
| `memory` | `memory` (index 0) | Single 32-bit linear memory; 64 KiB pages. |
| `_initialize` | `() -> ()` | Invoked once on slot creation; calling any `"host"` import traps immediately (`state->services == nullptr`). |
| `abi_version` | `() -> i32` | Must return `kPluginAbiVersion` (`1`); mismatch fails with `kAbiVersionMismatch`. |
| `alloc` | `(i32, i32) -> i32` | Allocates `(byte_size, alignment)` with power-of-2 alignment `<= __STDCPP_DEFAULT_NEW_ALIGNMENT__`; `byte_size == 0` returns `0`. |
| `dealloc` | `(i32) -> ()` | Releases a pointer returned by `alloc` (`0` is a no-op). |

UDF entry functions are governed by `ModuleContract`:
- Default-constructed `ModuleContract` is fail-closed (`ContractMode::kAllowlist` with 0 entries).
- The C API uses `ModuleContract::DiscoverAll()` (`ContractMode::kDiscoverExports`), which authorizes all non-reserved exported functions with signature `(args_ptr: i32, args_len: i32) -> i32` subject to: valid UTF-8, no embedded NUL, `1..127` bytes (`kMaxEntryNameBytes`), and at most `256` entries per module (`kMaxModuleEntries`). Runtime module stems are bounded to `1..127` bytes (`kMaxModuleNameBytes`), while server `udf-put` enforces a `127`-byte total **filename** cap (`MAX_FILE_NAME_SZ - 1`, leaving at most `122` bytes before `.wasm`).

When invoking an entry:
- Empty `args` skip scratch allocation and pass `(0, 0)`.
- Non-empty `args` are encoded as a `ValueTag::kList` root frame into a reusable per-slot `GuestScratch` buffer (`kInitialScratchBytes = 4096 B`, grown on demand via guest `dealloc`/`alloc`); guest `RunEntry()` rejects any non-list root with `PluginStatus::kInvalidArgs`.
- The entry returns a `PluginStatus` wire code (`kOk=0`, `kAbiError=1`, `kDecodeError=2`, `kEncodeError=3`, `kInvalidArgs=4`, `kDomainError=5`, `kHostError=6`).
- On completion, `FinalizeEntryResult()` prioritizes any recorded `host.result_set` wire-decode failure (`kDecodeResultError`) before checking status codes. Returning `kOk` requires an accepted `host.result_set` payload **and** no accepted `host.result_error` diagnostic; violating either fails with `kInvalidResultChannel`.

### 2.3 `"host"` Module Imports

All 27 host imports live in module `"host"`. Non-negative returns carry success (`0`), booleans (`0`/`1`), counts, or required byte lengths; negative returns carry `HostError` codes (`kInternal=-1`, `kNotFound=-2`, `kInvalidArgument=-3`, `kTooLarge=-4`, `kUnsupported=-7`, `kTimeout=-8`, `kStorageError=-9`; guest-only `kRetryLimitExceeded=-5` and `kInvalidResponse=-6` are sanitized to `kInternal` if ever returned by a host implementation).

| Capability | Imports | Access & Enforcement Rules |
|---|---|---|
| **Core (6)** | `log`, `now_ms`, `state_get`, `state_set`, `result_set`, `result_error` | `log` and `result_error` validate UTF-8 and truncate on a UTF-8 code-point boundary to `1024 B` (`kMaxGuestMessageBytes`). `state_*` keys must be `1..4096 B` valid UTF-8; `state_set` validates incoming payloads with `ValidateWireFrame()` (while `state_get` checks payload size and copies stored bytes without re-validating framing). **Production vs `SessionState`**: `state_get`/`state_set` and `SessionQuotas` (default: 1024 logs / 1 MiB logs, 65,536 entries / 64 MiB state) are implemented by `SessionState` (`PluginHost` / tests); production C bridges (`CRecordBridge`, `CStreamBridge`) inherit `HostError::kUnsupported` for `StateGet`/`StateSet` and forward `host.log` directly to server (`AS_WASM`) or client (`as_log_*`) logging. `result_set` decodes wire bytes eagerly and records `result_decode_error` on failure. |
| **Record Read & Metadata (10)** | `rec_get_bin`, `rec_num_bins`, `rec_bin_names`, `rec_key`, `rec_digest`, `rec_setname`, `rec_gen`, `rec_ttl`, `rec_last_update_time`, `rec_size` | Returns `kUnsupported` when `RecordServices` is unbound (e.g., client stream scope). When `RecordServices` is bound in stream scope, fails with `kNotFound` unless the cursor holds an active `kRecord` (`stream_record_active == true`). Bin names validated as UTF-8, no NUL, `<= 15 B` (`kMaxBinNameBytes`). `rec_last_update_time` adds `CITRUSLEAF_EPOCH_MS` to return Unix epoch ms (`0` if unset). |
| **Record Mutation & Lifecycle (8)** | `rec_set_bin`, `rec_remove_bin`, `rec_set_ttl`, `rec_drop_key`, `aerospike_create`, `aerospike_update`, `aerospike_exists`, `aerospike_remove` | Rejected with `kUnsupported` whenever `StreamServices` is bound (`CheckRecordMutationOpReady`). `rec_set_bin` runs `Decode()` + `ValidateForAerospike()` before invoking `RecordServices::SetBin()`. On server `FROM_IUDF` background transactions, `rec_set_ttl` returns `kUnsupported` because `tr->msgp` is shared across concurrent records. |
| **Stream (3)** | `stream_scope`, `stream_read`, `stream_write` | Requires bound `StreamServices`. `stream_write` runs `Decode()` + `ValidateForAerospike()`. `stream_scope` returns `1` (`kServer`) or `2` (`kClient`). |

All imports trap via `HostImportTrapFactory` if called outside active entry execution (`state->services == nullptr`, e.g., during `_initialize`) or if a C++ callback throws.

### 2.4 Binary Wire Codec

`shared/inc/wire_value.h` and `shared/src/wire_value.cc` define a compact little-endian framing format with 1-byte `ValueTag` discriminators:

| `ValueTag` | Code | Payload Layout (Little-Endian) |
|---|---|---|
| `kNull` | `0` | *(0 bytes)* |
| `kInt64` | `1` | 8-byte two's-complement `int64` |
| `kFloat64` | `2` | 8-byte IEEE-754 `double` |
| `kBool` | `3` | 1 byte (`0` or `1`; any other byte -> `kInvalidBool`) |
| `kString` | `4` | 4-byte byte length + RFC 3629 UTF-8 bytes |
| `kBlob` | `5` | 4-byte byte length + raw bytes |
| `kList` | `6` | 4-byte item count + `count` encoded values |
| `kMap` | `7` | 4-byte entry count + `count` alternating `(key, value)` encoded values |
| `kGeoJson` | `8` | 4-byte byte length + RFC 3629 UTF-8 JSON bytes |
| `kTypedBlob` | `9` | 1-byte Aerospike subtype + 4-byte byte length + raw bytes |

**Bounds & algorithmic invariants**:
- Enforced identically by `EncodedSize`, `EncodeInto`, `Encode`, `Decode`, `ValidateWireFrame`, and C-side `wasm_conv_budget`:
  - `kMaxWireDepth = 32` (root at depth `0`; child depth `> 32` fails).
  - `kMaxWireElements = 65,536` (root counts as `1`, each list element `1`, each map entry `2`).
  - `kMaxWireBytes = 4 MiB`.
- **Fully iterative**: `WireEncoder`, `WireDecoder`, `ValidateWireFrame`, `ValidateForAerospike`, `CloneValueIterative`, and `ValuesEqualIterative` use explicit heap/stack worklists so adversarial nesting up to the limit cannot overflow the 512 KiB Wasm stack or host thread stacks.
- **Small-frame optimization & error cleanup**: `EncodedValueBuffer` stores frames up to `256 B` inline before spilling to `std::vector<std::byte>`. On encode error, `Encode(..., EncodedValueBuffer&)` clears `out`, `Encode(..., std::vector<std::byte>&)` restores `out` to its previous size, and `EncodeInto()` may leave partial bytes in the caller span.
- **Strict UTF-8**: `IsValidUtf8()` rejects overlong encodings, UTF-16 surrogates (`U+D800..U+DFFF`), and code points `> U+10FFFF`.

### 2.5 Probed-Read Retry Protocol (`pending_stream_value`)

Variable-length host reads (`state_get`, `rec_get_bin`, `rec_bin_names`, `rec_key`, `rec_setname`, `stream_read`) avoid host-initiated guest allocations by letting the guest supply a stack buffer (`kStackProbeCapacity = 256 B`) first and grow on demand (up to `kMaxProbeRetries = 4` heap retries).

For `host.stream_read`, `StreamServices::Read()` consumes from an advancing stream, so re-reading on a short buffer would drop an item. `StoreState::pending_stream_value` buffers the encoded `kValue` across retries:

```mermaid
sequenceDiagram
    participant G as Guest (StreamReadNext)
    participant H as Host (HandleStreamRead)
    participant S as StreamServices

    G->>H: stream_read(&kind, stack_buf[256], 256)
    Note over H: Validate non-overlapping kind_ptr & dst
    H->>S: StreamServices::Read()
    S-->>H: StreamItem::FromValue(val)
    Note over H: Encode(val) -> 1024 bytes (> 256)<br/>Store in pending_stream_value
    H-->>G: kind = kValue, return 1024

    Note over G: Allocate heap_buf[1024] (retry 1/4)
    G->>H: stream_read(&kind, heap_buf[1024], 1024)
    Note over H: pending_stream_value present<br/>(do NOT call StreamServices::Read)<br/>memcpy 1024 bytes & reset cache
    H-->>G: kind = kValue, return 1024
    Note over G: Decode(heap_buf) -> StreamReadItem
```

Additional `HandleStreamRead` invariants:
- Rejects overlap between `kind_ptr` and `[dst_ptr, dst_ptr + dst_len)` (`kInvalidArgument`).
- `stream_eos` is sticky: once `kEnd` is returned, subsequent reads immediately return `kEnd` without re-invoking `StreamServices::Read()`.
- Returning `kRecord` sets `stream_record_active = true` until the next `stream_read` or call exit; on server `op_stream_read` borrows the `as_rec*`, whereas on client `op_stream_read` takes ownership of the popped `as_val*` and destroys it immediately after converting to `mod_wasm_val_t*`.

### 2.6 Multi-Layer Aerospike Data-Model Validation

Values crossing guest -> host pass through three validation layers:

1. **Wire layer (`Decode`)**: Tag validity, `kMaxWire*` limits, strict RFC 3629 UTF-8, `kBool` in `{0, 1}`, no trailing bytes.
2. **Aerospike data-model layer (`ValidateForAerospike`)**: Invoked on `rec_set_bin`, `stream_write`, and on entry return values in `FinalizeEntryResult()` whenever `RecordServices` is bound (record UDFs and server-side stream UDFs):
   - **Map key constraints**: Only `Int64`, `String`, `Blob`, or `TypedBlob(kBytesSubtypeBlob)` are accepted. String keys with embedded `'\0'` are rejected (`kEmbeddedNulInMapKey`) because `as_orderedmap` delegates string key comparison to `strcmp`, which would silently alias prefixes.
   - **Duplicate map keys**: Rejected (`kDuplicateMapKey`); `Blob` and `TypedBlob(kBytesSubtypeBlob)` with identical bytes compare equal.
   - **Blob subtypes**: `TypedBlobValue::subtype` must be one of the 9 Aerospike particle blob subtypes (`Blob=4`, `Java=7`, `Csharp=8`, `Python=9`, `Ruby=10`, `Php=11`, `Erlang=12`, `Vector=16`, `Hll=18`).
3. **Server C staging layer (`as/src/base/mod_wasm.c`)**:
   - **GeoJSON**: Runs `as_geojson_parse()` plus `geo_region_cover(..., MAX_REGION_CELLS, ...)` before staging so `geojson_from_asval()` never receives malformed geometry.
   - **HLL**: Calls `as_hll_is_valid()` (factored out of `hll_from_wire()` in `as/src/base/particle_hll.c`) before staging, closing the gap where `blob_from_asval()` bypasses wire HLL checks.
   - **Concurrency-safe `FROM_IUDF` conversion**: `as_val_to_wasm()` avoids mutating `as_string::len`/`as_geojson::len` when initialized to `SIZE_MAX` and traverses `as_orderedmap` via `orderedmap_foreach_readonly()` (iterating `table` + `hold_table` without `as_orderedmap_merge()`), preventing data races when background UDF threads share an argument list.
   - **Known semantic limitation**: Maps reconstructed by `wasm_to_as_val()` default to `as_orderedmap` (key-ordered); original Aerospike map policy flags (e.g., KV-ordered, unordered) are not preserved across the wire codec.

---

## 3. Execution Model, Isolation & Memory Scaling

### 3.1 Runtime, Workers, Slots & `CallGate` Synchronization

Each `PluginRuntime` instance owns one hardened Wasmtime engine, one pre-registered linker, one background epoch ticker, and one versioned `ModuleTable` (a single shared instance on server; potentially multiple overlapping instances on client during live reconfiguration via `mod_wasm_rt_box` refcounting). Execution is thread-affine: `mod_wasm_c_api.cc` binds one `thread_local ThreadWorkerSlot` containing a `PluginWorker` keyed by monotonic `runtime_id`. Invoking `mod_wasm_thread_cleanup()` reentrantly inside a callback defers worker teardown until unwind; reentrant `mod_wasm_runtime_destroy()` frees the C `mod_wasm_runtime_t` handle immediately while deferring only that thread's worker teardown (callers must externally synchronize `mod_wasm_runtime_destroy()` against all concurrent calls on `rt`).

Each `PluginWorker` caches warm `PluginSlot`s keyed by module stem. To keep steady-state calls free of mutex acquisitions while reclaiming retired modules and memory reservations promptly on republish/unpublish/cache-clear, `PluginRuntime` and `PluginWorker` coordinate through a cache-line-aligned (`alignas(64)`) atomic `CallGate` packing a 2-bit state (`kIdle=0`, `kInCall=1`, `kReclaiming=2`) and a 62-bit call counter:

```mermaid
stateDiagram-v2
    [*] --> kIdle
    kIdle --> kInCall : Worker AcquireForCall()<br/>(CAS, call_count++; waits during kReclaiming)
    kInCall --> kIdle : Worker CallExitScope destructor<br/>(CallGate::Leave() seq_cst store)
    kIdle --> kReclaiming : Publisher CommitAndSweepLocked() via TryEnterReclaim() to sweep idle slots
    kIdle --> kReclaiming : Worker ReconcileAfterLeaveNoexcept()<br/>(AcquireForReclaimWait() if table_version changed)
    kReclaiming --> kIdle : LeaveReclaim()<br/>(seq_cst store + notify_all)
```

- **Steady-state hot path**: `PluginWorker::Call()` calls `AcquireForCall()` (CAS `kIdle -> kInCall`, blocking via C++20 `atomic::wait` only if a publisher sweep currently holds `kReclaiming`), compares `snapshot_->version` against `TableVersionSeqCst()`, splices the slot to MRU, and executes with zero mutex acquisitions.
- **Reentrancy rejection**: `AcquireForCall()` returns `false` immediately if the gate is already `kInCall` (and `HostServices::in_call_` independently catches same-thread reentrant reuse of a services object).
- **Publish/unpublish sweep**: `CommitAndSweepLocked()` (holding `writer_mutex_` -> `owners_mutex_`) swaps `current_table_`, publishes `table_version_` (`seq_cst`), and runs `TryEnterReclaim()` on every registered worker. Idle workers have stale slots evicted immediately; busy (`kInCall`) workers are skipped without blocking and reconcile themselves in `CallExitScope::~CallExitScope()` (`CallGate::Leave()` followed by `ReconcileAfterLeaveNoexcept()`) as soon as the call unwinds.
- **Lock order invariant**: `writer_mutex_` -> `linker_mutex_` (during `InstantiatePre`); `writer_mutex_` -> `owners_mutex_` (during table/status commits). `owners_mutex_` is never acquired across compilation or Wasm execution.

### 3.2 Warm `PluginSlot` Reuse vs Eviction Policy

Reusing initialized reactor slots avoids per-call `mmap`, store setup, and `_initialize` overhead, at the cost of requiring UDFs to be stateless across calls (linear memory persists while a slot stays warm, and may be discarded at any time).

| Event | Warm Slot Disposition | Rationale |
|---|---|---|
| Normal `kOk` return | **Preserved** (moved to MRU) | Amortizes instantiation and scratch allocation. |
| Guest returns non-`kOk` `PluginStatus`, `kInvalidResultChannel`, or `kDecodeResultError` (`ValidateForAerospike` failure) | **Preserved** | Guest unwound cleanly through normal Wasm return; linear memory and allocator invariants remain intact. |
| `kEncodeArgsError` | **Preserved** | Host-side argument encoding failed before guest entry execution (even if `EncodeInto()` partially wrote scratch bytes), without invalidating the warm slot. |
| **Pre-crossing** timeout (`DeadlineExpired()` or `now >= deadline` before LRU/slot/scratch/entry) | **Preserved** | Checked before LRU eviction, slot creation, or scratch allocation so an already-expired request never evicts a healthy slot. |
| Wasm trap (OOB, unreachable, divide-by-zero, host phase trap, C++ callback exception) | **Evicted** (`slot_broken = true`) | Linear memory and guest allocator state may be corrupted after an abnormal unwind. |
| **Crossing or post-crossing** timeout (epoch interrupt during `alloc`/`dealloc`/entry, or epoch overshoot detected post-call) | **Evicted** (`slot_broken = true`) | Interrupted guest execution leaves linear memory and C++ destructors in an indeterminate state. |
| Guest `alloc` returns `0` or OOB slice | **Evicted** (`slot_broken = true`) | Allocator exhausted or corrupted. |
| Module republish, unpublish, or `CLEAR_CACHE` (`RenewCache`) | **Evicted** (new `PublishedModule` / generation) | Forces fresh slots on the new artifact or clean linear memory. |
| Per-worker cache reaches `max_slots_per_worker` | **LRU victim evicted** | Bounds per-thread resident and virtual memory. |

### 3.3 Memory & Virtual Address Governance

Wasmtime's default static linear memory configuration reserves ~6 GiB of virtual address space per store (4 GiB memory + 2 GiB guard). Across `asd`'s many transaction/query threads and modules, uncurbed defaults create both excessive virtual address consumption (per-slot reservation size) and `vm.max_map_count` pressure (total VMA count from concurrent slots and probe stores). `mod-wasm` governs both dimensions at five layers:

| Control | Default | Server Bounds (`aerospike.conf`) | Mechanism |
|---|---|---|---|
| `slot_memory_limit_bytes` | `64 MiB` | `64 KiB` .. `4 GiB` (`slot-memory-limit`) | Sets `wasmtime_config_memory_reservation_set`, `memory_reservation_for_growth = 0`, `memory_may_move = false`, and `wasmtime_store_limiter` (`max_memory_size`, `max_table_elements = 65536`, `max_instances = 1`, `max_tables = 4`, `max_memories = 1`). |
| `memory_guard_size_bytes` | `64 KiB` | Fixed at `64 KiB` (runtime option) | Sets `wasmtime_config_memory_guard_size_set` so VA per slot is `slot_memory_limit_bytes + 64 KiB` rather than 6 GiB. |
| `memory_budget_bytes` | `0` (unlimited) | `0` .. `1 TiB` (`memory-budget`) | Global lock-free CAS `MemoryBudget` reserving `min(module_max_memory, slot_memory_limit_bytes)` per live `PluginSlot`. Member order in `PluginSlot` destroys `store_` (unmapping linear memory) before releasing `BudgetReservation`. |
| `max_slots_per_worker` | `16` | Fixed at `16` (`0` disables) | Per-worker LRU eviction cap bounding `active_threads × slots_per_thread` memory and VMA count (`vm.max_map_count`). |
| `max_concurrent_probes` | `4` | Fixed at `4` | Condvar-guarded `ProbeLimiter` capping concurrent temporary probe stores (and their VMAs) during `Validate*`/`Publish*` independently of serving `MemoryBudget`. |

### 3.4 `jemalloc` Coexistence

`aerospike-server` builds and statically links `libjemalloc.a` with `--with-jemalloc-prefix=jem_` (`make_in/Makefile.vars`), and `cf/src/alloc.c` explicitly exports Aerospike's unprefixed `malloc()`, `free()`, and `malloc_usable_size()` symbols implemented over `jem_mallocx()` / `jem_dallocx()` (with startup arena 149 and debug/poison hooks). As a result:
- Inside `asd`, heap allocations from `libmod_wasm.a` (C++23 `operator new` / `libstdc++`) and `libwasmtime.so` (Rust system allocator) route through Aerospike's jemalloc-backed `malloc`/`free` arenas rather than glibc's heap, and are verified under multi-threaded concurrent execution.
- Wasmtime linear memories bypass `malloc` entirely via OS `mmap`, keeping large guest memory regions out of jemalloc arenas and under `mod-wasm`'s explicit reservation and budget controls.
- Across `mod_wasm_runtime.h`, ownership isolation (Section 1.2) guarantees that neither side frees pointers allocated by the other, preserving safety both inside `asd` and in C client applications that use custom or glibc allocators.

---

## 4. Preemption, Cancellation & Rollback Guarantees

### 4.1 Epoch Ticker & Cancellation-Aware Preemption

Wasmtime epoch interruption provides bounded preemption of arbitrary Wasm loops without per-instruction fuel overhead:

- **Background ticker (`std::jthread`)**: Increments `engine_.increment_epoch()` every `tick` (default `1 ms`; server range `1..1000 ms`). `RunTickerLoop()` always sleeps at least `options_.tick` between increments so `ComputeEpochTicks(deadline, tick) = ceil(rem / tick) + 1` can never interrupt before `deadline`.
- **Idle parking**: Every tick, `SampleGatesActive()` (`try_to_lock` on `owners_mutex_`) inspects all registered `CallGate` states and monotonic call counts. After `ticker_idle_ticks` (default `1000`) consecutive idle ticks, it sets `ticker_parked_ = true` (`seq_cst`), re-samples gates to close the lost-wakeup race, and blocks on `ticker_cv_`. `OnGateEntered()` wakes the ticker when the next call enters.
- **Tick-rounded cooperative cancellation quantum**: `PluginSlot::Create()` installs `EpochDeadlineCallback` on each serving `PluginSlot` store after initialization (temporary validation/publish probe stores use `ArmStoreDeadline()` without installing the callback). `ArmStoreCallDeadline()` sets the initial epoch deadline to `min(remaining_ticks, ComputeCancelPollTicks(tick))`, where `ComputeCancelPollTicks(tick) = max(1, ceil(10 ms / tick))` (`kCancelPollInterval = 10 ms`). With the default `1 ms` tick, polling occurs roughly every `10 ms`; with coarser ticks (e.g., `tick = 1000 ms`), the effective polling interval rounds up to `ceil(10 ms / tick) * tick` (`~1000 ms`). On each callback:
  - If `CheckCallTimedOut(*state)` is true (polling `HostServices::DeadlineExpired()` and `SteadyClock::now() >= deadline`) or `ComputeEpochTicks()` returns `std::nullopt`, the callback sets `state->timed_out = true` and returns `wasmtime_error_new(...)` to interrupt guest execution. `MakeCrossingTrapOutcome()` classifies the failure as `PluginCallErrorKind::kTimeout` (with `slot_broken = true`) whenever either `state->timed_out` is set **or** `IsInterruptTrap(err)` (`WASMTIME_TRAP_CODE_INTERRUPT`) holds.
  - Otherwise it returns `WASMTIME_UPDATE_DEADLINE_CONTINUE` with the next `min(remaining_ticks, poll_ticks)` delta.
- **Allocator preemption**: `PrepareArgsScratch()` wraps guest `dealloc` and `alloc` in `CancelBindGuard` and `ArmStoreCallDeadline()`, preventing a hostile or buggy guest allocator from hanging past the transaction deadline.

```mermaid
flowchart LR
    PRE["1. Pre-call check<br/>DeadlineExpired() / now >= deadline<br/>(slot preserved on expire)"]
    ARM["2. ArmStoreCallDeadline<br/>min(rem_ticks, ceil(10 ms / tick))"]
    EXEC["3. Guest execution<br/>(alloc / dealloc / entry)"]
    ECB["EpochDeadlineCallback<br/>(every ceil(10 ms / tick) ticks)<br/>CheckCallTimedOut()"]
    HCB["4. Host import callbacks<br/>(record/stream/state/now_ms/result_set<br/>check deadline, set timed_out & return kTimeout;<br/>log/result_error omit)"]
    FINRT["5a. FinalizeEntryResult (C++ runtime)<br/>Post-call deadline check<br/>(timeout evicts slot)"]
    FINC["5b. mod_wasm_apply_record_ex (C embedder)<br/>Post-call & post-conversion deadline checks<br/>(timeout aborts tx; slot already returned)"]
    RESCHK{"urecord.result_code<br/>== AS_OK?"}
    CHK{"urecord.has_updates<br/>& MRT checks pass?"}
    WRITE["6a. udf_master_write()<br/>-> udf_master_done()<br/>-> conditional as_xdr_submit()"]
    READDONE["6b. udf_master_done()<br/>Read-only completion"]
    ABORT["Abort -> udf_master_failed()<br/>Zero storage persistence"]

    PRE -- "expired" --> ABORT
    PRE -- "live" --> ARM --> EXEC
    EXEC -- "epoch reached" --> ECB
    ECB -- "live: CONTINUE" --> EXEC
    ECB -- "expired: timed_out + error" --> ABORT
    EXEC <--> HCB
    EXEC -- "returned" --> FINRT
    FINRT -- "timed out / error / invalid" --> ABORT
    FINRT -- "kOk & within deadline" --> FINC
    FINC -- "timed out / conv error" --> ABORT
    FINC -- "ok" --> RESCHK
    RESCHK -- "error" --> ABORT
    RESCHK -- "AS_OK" --> CHK
    CHK -- "yes (has_updates & MRT ok)" --> WRITE
    CHK -- "no updates" --> READDONE
    CHK -- "MRT rejected" --> ABORT
```

### 4.2 Server Record Staging & Rollback

Record UDF mutations are strictly staged until the UDF invocation completes cleanly within deadline:

1. **Staging & per-mutation errors**: `op_rec_set_bin()` and `op_rec_remove_bin()` (which stages `&as_nil`) mutate only `urecord->updates[]` (`UDF_UPDATE_LIMIT`; when `urecord->too_many_bins` trips, reads free uncached `as_val*` returns and writes destroy the rejected value and return `MOD_WASM_HOST_ERR_TOO_LARGE`). `aerospike_create/update/remove` invoke `udf_aerospike_rec_*`, applying staged edits only to the in-memory `as_storage_rd` and setting `urecord->has_updates`. Rejecting an individual `rec_set_bin` call for value validation (`ValidateForAerospike()` failure in `HandleRecSetBin()` -> `HostError::kInvalidArgument`, or GeoJSON/HLL rejection in `op_rec_set_bin()`) returns a negative `HostError` to the guest without aborting the invocation; a guest that handles that error and returns `PluginStatus::kOk` can still commit earlier valid staged updates. By contrast, once `too_many_bins` is set, a subsequent `execute_updates()` fails with `urecord.result_code = AS_ERR_BIN_NAME` and rolls back pending updates even if the guest returns `PluginStatus::kOk`.
2. **Defense-in-depth post-call gates**: After `mod_wasm_apply_record()` returns `MOD_WASM_CALL_OK`, `mod_wasm_apply_record_ex()` rechecks `ctx_is_timed_out()` **both** immediately after the call and again after `wasm_to_as_val()` conversion. Note the slot-eviction boundary: a timeout detected inside `FinalizeEntryResult()` evicts the `PluginSlot`, whereas a timeout first observed in `mod_wasm_apply_record_ex()` (after the C++ call already returned cleanly) aborts the transaction without evicting the already-returned warm slot.
3. **Commit vs rollback in `udf_master_apply()`**:
   - Only when `apply_rv == 0`, `result.is_success == true`, and `urecord.result_code == AS_OK` does the server inspect `urecord.has_updates`. Read-only calls (`!urecord.has_updates`) finish via `udf_master_done()`; mutating calls pass `mrt_allow_udf_write()` and `set_mrt_id_from_msg()` before executing `udf_master_write()`, `udf_master_done()`, and (when `!write_is_full_drop(tr)`) `as_xdr_submit()`.
   - When the **invocation itself fails** — Wasm trap, non-`kOk` `PluginStatus`, `kInvalidResultChannel`, `kDecodeResultError` (including `ValidateForAerospike()` failure on the final return value), C-side return-value conversion failure (including invalid GeoJSON/HLL in the final result), `urecord.result_code != AS_OK` (e.g., `AS_ERR_BIN_NAME`, `AS_ERR_OUT_OF_SPACE`, `AS_ERR_FORBIDDEN`), MRT rejection, or timeout (including epoch overshoot) — execution transitions directly to `udf_master_failed()`, which closes `rd`, calls `write_delete_record()` if a brand-new uncommitted record was opened (`n_old_bins == 0`), frees `particle_llb` and `udf_record_cache`, and sets `tr->result_code` to the failure status (`AS_ERR_TIMEOUT`, `AS_ERR_UDF_EXECUTION`, `urecord.result_code`, or the MRT error) without persisting anything. `send_udf_response()` also skips inserting `AS_ERR_TIMEOUT` into `udf_hist` / `batch_sub_udf_hist`.

### 4.3 Server Stream Aggregation Abandonment & Deadline-Aware Sockets

Server-side stream aggregations (`as/src/query/query.c`, `query_manager.c`, `aggr.c`, `cf/src/socket.c`, `proto.c`) coordinate multi-slice cancellation and backpressured client sockets:

- **Job deadline**: `aggr_query_job_start()` computes `job->end_ns = tr->start_time + transaction_ttl * 1 ms` (`0` if unset).
- **Atomic first-winner abandonment**: `as_query_manager_try_abandon_job()` atomically CASes `_job->abandoned` from `0` to `reason` (`__ATOMIC_ACQ_REL`). For non-timeout failures (`ret != 0 && ret != AS_AGGR_TIMEOUT` or `slice.ostream_failed`), only the winning slice constructs and sends the error value frame (`CONN_SEND_AGGR_FAILURE`); `AS_AGGR_TIMEOUT` abandons with `AS_ERR_TIMEOUT` without building an error value frame (closing via FIN). Other slices observe `as_query_job_get_abandoned()` (`__ATOMIC_ACQUIRE`) and exit without sending duplicate errors or overwriting the originating reason.
- **Per-slice error isolation**: `aggr_query_slice::ostream_failed` replaces the former job-wide `job->ostream_failed` boolean race.
- **Stream hooks**: `pi_query_aggr_hooks` / `si_query_aggr_hooks` pass `aggr_query_is_abandoned` and `aggr_query_deadline_ns` into `mod_wasm_apply_stream_ex()`. Timeout maps `MOD_WASM_CALL_TIMEOUT` -> `AS_AGGR_TIMEOUT (-101)` -> `AS_ERR_TIMEOUT` abandonment (reported as `abandoned-timeout` in query job info).
- **Deadline & cancel-aware sends**: `cf_socket_send_all_ex()` and `as_msg_send_fin_ex()` clamp waits to `deadline_ns` and, when a non-NULL `is_cancelled` callback is supplied (used for `CONN_SEND_AGGR_SUCCESS` and non-abandoned FINs; omitted for `CONN_SEND_AGGR_FAILURE` and already-abandoned FINs), poll non-TLS sockets in `CF_SOCKET_CANCEL_POLL_MS = 10 ms` intervals checking `conn_query_job_is_abandoned_cb`. On cancellation or deadline expiry they return failure (`< 0` for `cf_socket_send_all_ex`, `0` bytes for `as_msg_send_fin_ex`) with `errno = ECANCELED` or `ETIMEDOUT`. Bounded completion still requires a finite `deadline_ns` or socket `timeout` (TLS sockets clamp `tls_socket_send()` to remaining deadline ms).

### 4.4 Client-Side Stream Aggregation Pipeline (`aerospike-client-c`)

Client-side stream aggregation (`aerospike_query.c` + client `mod_wasm.c`) eliminates thread-pool deadlocks, deadline drift, and error-code races:

```mermaid
flowchart LR
    CALLER["aerospike_query_foreach_internal()<br/>1. Capture query_start_ns<br/>2. Prepare WASM + compute deadline_ns"]
    subgraph Producers["Node Producers (inline if 1 node; dedicated joinable pthreads if >1)"]
        P1["Node 1 worker<br/>local_cmd with refreshed transaction_ttl"]
        P2["Node N worker<br/>local_cmd with refreshed transaction_ttl"]
    end
    RING["as_query_input_stream<br/>Mutex/CV growing ring buffer (init 64)<br/>50 ms timedwait vs deadline_ns<br/>Out-of-band AS_STREAM_END"]
    AGGR["Dedicated joinable pthread<br/>as_query_aggregate_pthread()<br/>StreamScope::kClient"]
    CB["User callback (output_stream)"]

    CALLER --> Producers
    CALLER --> AGGR
    P1 -- "as_stream_write()" --> RING
    P2 -- "as_stream_write()" --> RING
    RING -- "as_stream_read()" --> AGGR
    AGGR -- "as_stream_write()" --> CB
```

Key guarantees:
1. **Single absolute deadline**: `query_start_ns = cf_getns()` is captured *before* `mod_wasm_client_prepare_stream()`, so cold module compilation and argument conversion count against `policy->base.total_timeout` (falling back to `as_config_wasm.call_timeout_ms`, default `30,000 ms`, when `total_timeout == 0`).
2. **Worker-private wire `transaction_ttl`**: Before each node send, `as_query_command_execute_old()` computes remaining ms from `deadline_ns`, clamps `info_timeout`/`socket_timeout`/`total_timeout`, copies the shared command into a worker-private `local_cmd`, and overwrites `m.transaction_ttl` in big-endian immediately before transmission. Per-node validation delays never restart server-side budgets or race on shared buffers.
3. **Thread-pool isolation**: WASM aggregations never run consumer or deadline-bounded node producers on `cluster->thread_pool` (dedicated joinable `pthread` for `as_query_aggregate_pthread`; inline for 1 node or dedicated joinable pthreads for `> 1` nodes), preventing pool saturation from deadlocking producers against the consumer.
4. **Failure-safe ring buffer (`as_query_input_stream`)**: Replaces `cf_queue` for aggregations. `AS_STREAM_END` sets `closed = true` out-of-band without allocating (cannot fail). On resize OOM, `failed = true; closed = true;` preserves already-buffered items and broadcasts on `cv` so the consumer wakes cleanly without corruption or hangs. `as_input_stream_read()` bounds `pthread_cond_timedwait` to `<= 50 ms` slices against `deadline_ns`.
5. **Error vs cancellation separation**: `error_mutex` (`as_fas_uint32` first-winner) carries real errors (`AEROSPIKE_ERR_UDF`, `AEROSPIKE_ERR_TIMEOUT`, socket/OOM failures), while `cancel_flag` (`aborted`) signals intentional user callback `false` or post-error shutdown. When the user callback returns `false`, `op_stream_write()` sets `ostream_aborted = true` and `aborted = 1` (causing subsequent `op_stream_read()` calls to yield `AS_STREAM_END` cleanly without a UDF error, matching `mod_lua`). On WASM failure, `as_query_aggregate()` claims `error_mutex` **before** publishing `aborted = 1` so stopping producers (`AEROSPIKE_ERR_CLIENT_ABORT`) cannot steal the reported error.

---

## 5. Registry, SMD & Fail-Closed Lifecycle

### 5.1 Server Validation, Admission & SMD Delivery

`udf-put` (`as/src/base/udf_cask.c`) enforces strict admission before committing to cluster metadata:

1. **Type & sandbox checks**: `udf-type` defaults to `LUA` when omitted and accepts `LUA` or `WASM`. Registration enforces `is_wasm_type == is_wasm_ext` (case-sensitive `.wasm` requires `WASM`, and `WASM` requires `.wasm`; Lua defaults to `.lua`, and when `allow-unsafe-lua = true` Lua may also register non-`.wasm` extensions). Under `allow-unsafe-lua = false`, `is_allowed_sandbox_udf()` permits only `.lua` and `.wasm`.
2. **Best-effort stem-conflict refusal & deterministic per-node reconciliation**: Before SMD write, `udf_cask_info_put()` performs a best-effort check against `mod_wasm_has(stem)` (for non-WASM puts) and scans SMD via `udf_cask_put_check_cb()` to refuse registering `foo.lua` alongside `foo.wasm` (or vice versa) with `error=stem_conflict`. Because this check is not atomic with SMD admission across concurrent puts on distinct nodes or partition merges, both `<stem>.wasm` and `<stem>.lua` can still coexist in SMD after a race. `mod_wasm_has(stem)` consults each node's local registry, providing deterministic WASM-first resolution per node: once a node has processed the WASM registration, it deterministically routes the stem to `mod_wasm` (never falling through to Lua), though during SMD propagation or partition reconciliation nodes that have not yet applied the WASM item can temporarily resolve differently.
3. **Non-publishing validation**: Decoded `.wasm` bytes (bounded by `g_config.mod_wasm.max_module_bytes`, default 16 MiB, max 256 MiB) are validated via `as_module_validate(&mod_wasm, ...)` -> `PluginRuntime::Validate()`. Validation compiles, pre-links, inspects exports under `ModuleContract::DiscoverAll()`, and runs a bounded probe store (`_initialize`, `abi_version`, `alloc(4096, 1)`) within `init_timeout` (1 s) **without** touching `current_table_` or `module_states_`.
4. **Aggregate SMD byte caps (`as/src/base/smd.c`)**:
   - Principal admission (`op_set_to_pr`) enforces `AS_SMD_UDF_MAX_TOTAL_VALUE_BYTES = 512 MiB` across `AS_SMD_MODULE_UDF`, replying with wire opcode `SMD_OP_SET_REJECT` (`AS_SMD_SET_REJECTED`) so the caller fails immediately instead of retrying NACKs until timeout. Non-growing replacements (`old_len > 0 && new_len <= old_len`) are exempted so operators can shrink or repair oversized modules.
   - Multi-partition cluster merges (`op_full_to_pr`) compute the order-independent final aggregate value size before mutating `module->db`; exceeding `AS_SMD_UDF_MAX_PACK_VALUE_BYTES = 1536 MiB` (headroom below `INT32_MAX` in `cf/src/msg.c`) halts merge into `STATE_RECONCILE_BLOCKED` (rejecting sets until operators remove oversized UDFs on diverging nodes and trigger a new cluster reconciliation). `module_restore_from_disk()` sums the lengths of non-NULL UDF SMD **values** and crashes if the aggregate exceeds 1536 MiB.
5. **Atomic file writes & locking trade-offs (`udf_cask_smd_accept_cb`)**:
   - `file_write()` writes to `mkstemp("<user_path>/.udf.tmp.XXXXXX")` (leading dot cannot collide with valid UDF names), checks `fwrite`/`fclose`, and atomically `rename()`s into place.
   - `file_write()`/`file_remove()` run under `mod_lua_wrlock(&mod_lua)`, while `as_module_update(&mod_wasm, &e)` (Cranelift compilation + probe) runs **outside** `mod_lua_wrlock` so Lua UDF execution is not stalled by WASM compilation.
   - **Trade-off**: Runtime SMD deliveries execute `udf_cask_smd_accept_cb()` on the SMD thread under `smd_lock()`, whereas startup replay (`as_smd_module_load()` -> `module_accept_startup()`) invokes the callback synchronously before `as_smd_start()` launches the SMD thread. During runtime deliveries, `smd_lock()` is held across the entire `RegisterFile()` call — including Cranelift compilation, pre-linking, export inspection, waiting on `ProbeLimiter`, and the probe store (`init_timeout` bounds only the post-compilation probe store, while `max_module_bytes` bounds input size rather than compile wall time).
   - `g_udf_type_cache` (`cf_shash` accessed under `smd_lock()`) caches validated SMD JSON `"type"` fields so `udf-list` reports `type=WASM` accurately without re-parsing JSON blobs.

### 5.2 Fail-Closed Module State Machine

Every module stem tracked by `PluginRuntime` occupies one of five observable states across `current_table_` (live serving artifacts) and `module_states_` (status + retry metadata). `HasModule(stem)` checks both maps and fails closed (`true` on internal C API exception), guaranteeing failed or stale WASM stems never fall through to `mod_lua`.

```mermaid
stateDiagram-v2
    [*] --> Absent
    Absent --> Serving : RegisterFile() / Publish*()<br/>state=kOk, gen>0, file_stale=false
    Absent --> FailedNoServing : RegisterFile() fails<br/>state=kFailed, gen=0, file_stale=false
    Absent --> FailedStaleNoServing : RecordFileFailed()<br/>state=kFailed, gen=0, file_stale=true

    Serving --> Serving : RegisterFile() / Publish*() succeeds<br/>(gen++, sweep idle slots)
    Serving --> Serving : RenewCache() (CLEAR_CACHE)<br/>(gen++, sweep idle slots)
    Serving --> FailedRetained : RegisterFile() upgrade fails<br/>(old artifact kept serving, file_stale=false)
    Serving --> FailedStaleRetained : RecordFileFailed()<br/>(old artifact kept serving, file_stale=true)

    FailedNoServing --> Serving : RegisterFile() or RenewCache() retry succeeds
    FailedRetained --> Serving : RegisterFile() or RenewCache() retry succeeds
    FailedNoServing --> FailedStaleNoServing : RecordFileFailed()
    FailedRetained --> FailedStaleRetained : RecordFileFailed()

    FailedStaleNoServing --> FailedNoServing : New file written then RegisterFile() fails<br/>(resets file_stale=false)
    FailedStaleRetained --> FailedRetained : New file written then RegisterFile() fails<br/>(resets file_stale=false, old artifact kept)
    FailedStaleNoServing --> FailedStaleNoServing : RenewCache() skips disk reload
    FailedStaleRetained --> FailedStaleRetained : RenewCache() renews serving gen<br/>but skips disk reload
    FailedStaleNoServing --> Serving : New SMD delivery then RegisterFile() succeeds
    FailedStaleRetained --> Serving : New SMD delivery then RegisterFile() succeeds

    Serving --> Absent : Unpublish()
    FailedNoServing --> Absent : Unpublish()
    FailedRetained --> Absent : Unpublish()
    FailedStaleNoServing --> Absent : Unpublish()
    FailedStaleRetained --> Absent : Unpublish()
```

Subtle lifecycle guarantees:
- **Failed-upgrade serving-artifact retention**: When `RegisterFile()` fails on an already-serving stem (read error, compile/link error, export/probe failure), `module_states_[stem]` transitions to `kFailed` (`file_stale = false`) with a sanitized error (`<= 256 B`, control chars and `;,=` replaced with spaces for info-protocol safety) while preserving its recorded `generation` and `serving_sha256`; meanwhile, the prior `PublishedModule` (`generation` + `artifact`) remains active in `current_table_`. (`CheckPublishCapacityLocked()` enforces `max_modules` only for stems absent from `current_table_`, so replacing an already-serving stem never fails with `kRegistryFull`.)
- **`file_stale` under `CLEAR_CACHE`**: SMD JSON/base64/disk-write failures invoke `mod_wasm_file_failed()` -> `RecordFileFailed()` (`file_stale = true`). On `udf-clear-cache`, `RenewCache()` renews generations for all live serving modules and retries `RegisterFile()` **only** for failed modules where `!file_stale` and `source_path` is non-empty — preventing stale bytes on disk from resurrecting an outdated version. If a later SMD delivery writes fresh bytes to disk and `RegisterFile()` fails compilation/probe, `RecordCompileFailureLocked()` resets `file_stale = false`, restoring `CLEAR_CACHE` retry eligibility.
- **ABA-safe retries**: Each retry candidate snapshots a runtime-wide monotonic `mutation_seq` and rechecks `state == kFailed && !file_stale && mutation_seq == expected_mutation_seq` under `writer_mutex_` before recompiling, so interleaved SMD removals or replacements reusing the same stem cannot match a stale retry.
- **Cluster observability**: `asinfo -v "wasm-modules"` (`PERM_NONE`) emits lexicographically sorted `name=...,state=ok|failed,gen=...,sha256=...[,error=...];` entries via `mod_wasm_list_modules()`.

### 5.3 Client-Side Lifecycle & ABI Preservation

`aerospike-client-c/src/main/aerospike/mod_wasm.c` adapts the same `PluginRuntime` to multi-threaded client applications with dynamic reconfiguration:

- **Lazy refcounted `mod_wasm_rt_box`**: `g_state_lock` protects `g_wasm_state` (`cfg`, `rt_box`, `config_gen`, `lua_fallback_path`), module registration (`mod_wasm_register_file()`), and cache clears (`mod_wasm_clear_cache()`). It is **never** held during stream entry execution (`mod_wasm_apply_stream`), byte validation (`mod_wasm_validate_bytes()` — `hook_validate()` acquires `g_state_lock` briefly only to initialize and retain `rt_box`), directory traversal, or application callbacks (note: `mod_wasm_register_file()` and `mod_wasm_clear_cache()` do run guest registration probes — `_initialize`, `abi_version`, probe `alloc` — while holding `g_state_lock`). `AS_MODULE_EVENT_CONFIGURE` swaps `state->rt_box = NULL`, increments `config_gen`, and releases `old_box` outside `g_state_lock` via atomic refcount (`__ATOMIC_ACQ_REL`), so in-flight queries finish safely on the retained runtime without deadlocking reentrant reconfiguration.
- **Generation-guarded scanning (`config_gen`)**: `AS_MODULE_EVENT_FILE_SCAN` snapshots `config_gen` and search paths, walks directories unlocked (`scan_dir_unlocked`), and verifies `state->config_gen == scan_gen` under `g_state_lock` before registering each file so concurrent `aerospike_init_wasm()` calls never mix modules across directories. When `cfg.user_path` is empty, `AS_CONFIG_WASM_USER_PATH` takes precedence over `lua_fallback_path` via a `primary_stems` skip set.
- **O(1) status lookup & cache modes**: In `mod_wasm_client_prepare_stream()`, when `cache_enabled == true && g_wasm_state.rt_box != NULL`, a single O(1) `mod_wasm_get_module_status()` call takes one of three paths: `MOD_WASM_MODULE_OK` pins `rt_box` immediately; `MOD_WASM_MODULE_FAILED` / `MOD_WASM_MODULE_LOOKUP_ERROR` fails closed and fast (`AEROSPIKE_ERR_UDF`); and `MOD_WASM_MODULE_ABSENT` falls through to disk lookup (returning `false` to permit Lua fallback if no `<stem>.wasm` file exists on disk). On cold initialization (`rt_box == NULL`), lookup proceeds directly to disk resolution. When `cache_enabled == false`, every query checks disk, unpublishing removed stems and propagating compilation errors explicitly (never falling back to an older serving artifact or to Lua when a `.wasm` file exists on disk).
- **Binary ABI preservation**: Neither `struct as_config_s` nor `struct aerospike_s` changes layout or size. Client WebAssembly settings live in standalone `as_config_wasm` passed to `aerospike_init_wasm(as_config_wasm*)` (mirroring `aerospike_init_lua()`), with `aerospike_connect()` lazily applying defaults on first connect under `init_lock` (excluded in `USE_XDR` builds) and a GCC/Clang `__attribute__((destructor))` cleaning up on process exit.
