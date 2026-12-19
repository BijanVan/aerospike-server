# Security, Sandbox, Limitations & Best Practices

This page documents the `mod-wasm` security model, filename and sandbox rules, known implementation limitations, and production best practices.

---

## WebAssembly Sandbox and Capability Isolation

`mod-wasm` runs every UDF inside a capability-restricted Wasmtime (Cranelift) engine:

- **Isolated 32-bit linear memory**: Each `PluginSlot` owns a single bounded 32-bit linear memory (`slot-memory-limit`, default `64 MiB`, plus a `64 KiB` guard region), a `512 KiB` Wasm call stack (`max_wasm_stack`), `max_instances = 1`, `max_memories = 1`, `max_tables = 4`, and `max_table_elements = 65,536`. Linear memories are allocated via OS `mmap`, isolated from Aerospike's host heap (`jemalloc` on `asd`).
- **Restricted Wasm proposals**:
  - *Enabled*: bulk memory, reference types, SIMD, multi-value.
  - *Disabled*: threads, shared memory, multi-memory, memory64, tail calls, GC, function references, Wasm exceptions, relaxed SIMD, component model, custom page sizes.
- **No OS capabilities (inert WASI stubs only)**: Only 4 `wasi_snapshot_preview1` imports are linked to satisfy WASI libc startup/teardown: `fd_close`, `fd_seek`, `fd_write` (all returning `EBADF`), and `poll_oneoff` (returning `ENOSYS`). Modules importing filesystem, network, clock, random, or environment WASI calls fail pre-linking at validation/registration time.
- **Bounded preemption**: A background epoch ticker (`mod-wasm.tick`, default `1 ms`) and cancellation-aware deadline callback (`ceil(10 ms / tick) * tick` polling quantum) interrupt runaway guest loops — including inside guest `alloc`/`dealloc` — and abort transactions cleanly without persisting mutations.
- **Host wall clock & floating point**: `host.now_ms` exposes live host wall-clock time (`ctx.NowMs()`), and Cranelift NaN canonicalization is not enabled. Do not treat guest execution as bit-identical across CPU architectures when NaN payloads or wall-clock calls are involved.

---

## Filename Validation, `allow-unsafe-lua`, and Stem Conflicts

### Always-On Filename Allowlist

Server UDF admission (`udf-put`, `udf-get`, `udf-remove`, and SMD replay) enforces a strict allowlist on every filename:

- Characters restricted to ASCII `[A-Za-z0-9._$-]`.
- Non-empty, must not begin with `.`, and must not contain `..`.
- Maximum filename length is `127` bytes (at most `122` stem bytes before `.wasm`).

### Strict Type-to-Extension Binding and `allow-unsafe-lua`

- Registration requires an exact, case-sensitive match between `.wasm` and `udf-type=WASM` (`AS_UDF_TYPE_WASM`). Uppercase or mixed-case extensions (such as `.WASM`) and mismatched types (`.wasm` with `LUA`, or `.lua` with `WASM`) are rejected with `error=invalid_udf_type`.
- When Aerospike's Lua sandbox hardening is enabled (`mod-lua.allow-unsafe-lua false`), only `.lua` and `.wasm` UDFs are permitted (`is_allowed_sandbox_udf()`). Native `.so` modules and precompiled Lua bytecode remain blocked while `.wasm` modules remain allowed.

### Cross-Language Stem Conflicts and Fail-Closed Ownership

Because invocation APIs reference modules by stem (e.g., `"analytics"` rather than `"analytics.wasm"`):

- `udf-put` performs a best-effort check across local state and SMD and rejects registering `foo.wasm` when `foo.lua` already exists (or vice versa) with `error=stem_conflict`.
- If concurrent puts on different nodes or a partition merge introduce both `foo.wasm` and `foo.lua` into SMD, per-node dispatch resolves **WASM-first and fail-closed**: once a node tracks a WASM stem — even in a failed or stale state — calls for that stem route to `mod-wasm` and never silently fall back to `mod-lua`.
- On `aerospike-client-c`, whenever a `<stem>.wasm` file is discovered on disk and fails compilation — or a cached failure (`MOD_WASM_MODULE_FAILED`) is already recorded for that stem — dispatch fails closed with `AEROSPIKE_ERR_UDF` (`"WASM: ..."`) and never falls back to a sibling `<stem>.lua` file. (With `cache_enabled = true`, an already-cached `OK` module continues serving without re-reading a newly corrupted disk file; and if no `<stem>.wasm` file or cached entry exists, client dispatch falls back to Lua.)

### RBAC Privileges

On clusters with Access Control (RBAC) enabled:

- **Registering, removing, or clearing UDF caches** (`udf-put`, `udf-remove`, `udf-clear-cache`) requires `udf-admin`.
- **Executing Record or Stream UDFs** requires `read-write-udf`.
- **Inspecting metadata and status** (`udf-list`, `udf-get`, `wasm-modules`, `get-config:context=mod-wasm`) requires no special privilege (`PERM_NONE`).

---

## Known Limitations

- **Warm-slot linear memory persistence (stateless UDF requirement)**: To avoid per-call `mmap` and `_initialize` overhead, each worker thread reuses warm `PluginSlot`s (up to `16` per worker thread via LRU). Slots are preserved after normal returns and non-`kOk` guest errors, and evicted on traps, crossing timeouts, republish/unpublish, `udf-clear-cache`, or LRU pressure. **Linear memory persists while a slot stays warm and disappears on eviction** — never rely on global or `static` state persisting across calls, and never assume globals are zeroed on each call.
- **Wire frame and record limits**: Every individual wire frame (arguments, bin value, stream item, return value) is capped at `4 MiB` encoded bytes, container depth `32`, and `65,536` elements. Record UDFs also inherit Aerospike's `512`-bin record limit (`UDF_BIN_LIMIT`) and `1024`-entry update cache limit (`UDF_UPDATE_LIMIT`).
- **Map policy flags are not preserved**: Maps returned from WebAssembly reconstruct on the host as key-ordered `as_orderedmap`. Original Aerospike map policy flags (such as KV-ordered or unordered) are not preserved across the wire codec.
- **Map key constraints**: Only `Int64`, `String` (without embedded `'\0'` bytes), `Blob`, and `TypedBlob(kBytesSubtypeBlob)` are valid map keys, and duplicate keys within a map are rejected.
- **Background Record UDF (`FROM_IUDF`) restrictions**: Calling `rec.SetTtl()` inside a background scan/query UDF returns `HostError::kUnsupported`.
- **Runtime compilation under `smd_lock()`**: During runtime SMD delivery (not startup replay), `udf_cask_smd_accept_cb()` runs `RegisterFile()` — including Wasmtime Cranelift compilation and the `1 s` probe store — on the SMD thread while holding `smd_lock()`. Very large `.wasm` binaries can delay concurrent SMD metadata operations while compiling. (Lua UDF execution is unaffected because compilation runs outside `mod_lua_wrlock`.)
- **No dynamic cross-module linking**: There is no runtime `require()` between `.wasm` modules; shared helper code must be linked statically at build time.
- **Client stream UDF SDK requirement and 63-byte call names**: Native `.wasm` Stream UDFs require `aerospike-client-c` built with `USE_WASM=1`. In `aerospike-client-c`, `as_udf_call` caps module stems and function names at `63` bytes (`AS_UDF_MODULE_MAX_LEN`, `AS_UDF_FUNCTION_MAX_LEN`).
- **No production `state_get`/`state_set`**: Host session scratch state is available only in standalone `PluginHost` test harnesses; server and client bridges return `HostError::kUnsupported`.
- **Static server configuration**: Changing any setting in `aerospike.conf`'s `mod-wasm` block requires restarting `asd`.

---

## Best Practices

1. **Keep UDF handlers strictly stateless**: Avoid mutable globals and function-local `static` variables. Store all persistent state in Aerospike record bins, and keep temporary buffers scoped to the invocation so warm slots do not accumulate heap fragmentation across calls.
2. **Validate inputs and check arithmetic early**: Use `ArgsView::RequireCount()` / `Require*()` at the top of every handler, guard integer additions/multiplications against signed overflow, and validate domain invariants before staging mutations.
3. **Propagate every `HostError` to preserve rollback**: Never ignore a failed `SetBin()`, `RemoveBin()`, `Create()`, `Update()`, or `Stream().Write()`. Returning `sdk::HostFailure(...)` guarantees staged record mutations are aborted without persistence.
4. **Right-size binary footprint and memory**: Build production `.wasm` artifacts with `RelWithDebInfo` or `Release`, link only what you need, and avoid large static arrays. Smaller binaries reduce SMD replication overhead, compile faster under `smd_lock()`, and keep linear memory well inside `slot-memory-limit`.
5. **Prefer CDT `operate()` and Expressions for simple record logic**: Use WebAssembly UDFs when you need multi-bin atomic invariants, custom collection logic, background scans/queries, or dual-scope stream aggregations.
6. **Test in three stages before production**:
   - *Unit tests*: Test concept-parameterized handlers (`BasicContext<Host>` / `BasicStreamContext<Host>`) against mock bridges under `wasmtime run`.
   - *Deployment verification*: Register on a staging cluster and confirm `asinfo -v "wasm-modules"` reports `state=ok` with matching `sha256` on every node.
   - *Failure-path verification*: Exercise invalid arguments, traps, and timeouts to verify clean rollback and error propagation.
7. **Set `memory-budget` on memory-constrained nodes**: Estimate `active_worker_threads × active_modules × slot-memory-limit` (bounded by `16` warm slots per worker thread) and configure `mod-wasm.memory-budget` explicitly when hosting many modules alongside memory-sensitive namespaces.

For low-level internals (wire framing, `CallGate` concurrency, preemption mechanics, and the full SMD state machine), see the [Architecture & Design Document](design.md).
