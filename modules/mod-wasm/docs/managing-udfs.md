# Managing UDFs & Operations

This guide covers registering, inspecting, updating, and removing `.wasm` UDF modules on an Aerospike cluster, monitoring per-node compilation convergence, configuring server and client runtimes, and building/linking `aerospike-client-c` with WebAssembly support.

---

## Cluster Module Lifecycle

When a `.wasm` module is registered via `udf-put` (or `aerospike_udf_put()`):

1. **Pre-admission validation**: The receiving node verifies filename allowlist rules, `udf-type=WASM` <-> `.wasm` extension match, best-effort stem-conflict checks against existing `.lua` modules, size limits (`max-module-bytes` and aggregate SMD budget), and compiles + probes the `.wasm` binary (running `_initialize`, `abi_version`, and a `4096 B` probe `alloc` within `1 s`) **before** touching cluster metadata.
2. **SMD replication**: Once validated, the module JSON payload (`name`, `type: "WASM"`, base64 `content64`) is written to Aerospike's System Metadata (SMD) and replicated to all nodes.
3. **Per-node atomic write & compilation**: Each node writes the `.wasm` file atomically into `mod-lua.user-path`, compiles it with Wasmtime's Cranelift JIT outside `mod_lua_wrlock`, probes it, and publishes the compiled artifact.
4. **Per-invocation non-disruptive updates & removals**: Each individual in-flight UDF invocation continues to completion on its current artifact; subsequent invocations immediately see the updated version or fail cleanly after removal. Note that while server aggregation initialization pins engine selection (`mod-wasm` vs `mod-lua`), individual query slices reconcile module generations independently — if you change a Stream UDF's partial-result wire format, deploy a versioned module stem (e.g., `analytics_v2.wasm`) or coordinate server and client rollouts. If an upgrade fails to compile on a node, the previous serving artifact is retained while `wasm-modules` reports `state=failed` (see [Monitoring Cluster Convergence](#monitoring-cluster-compilation-convergence-wasm-modules)).

---

## Managing Modules with the C Client (`AS_UDF_TYPE_WASM`)

`aerospike-client-c` supports `.wasm` modules natively through `AS_UDF_TYPE_WASM` across all UDF management functions:

```c
// Register (.wasm bytes loaded into `as_bytes content`)
as_error err;
if (aerospike_udf_put(&as, &err, NULL, "analytics.wasm",
        AS_UDF_TYPE_WASM, &content) != AEROSPIKE_OK) {
    fprintf(stderr, "udf_put failed (%d): %s\n", err.code, err.message);
} else {
    // 50 is the polling interval in ms (0 defaults to 1000 ms); wait loops have no overall timeout.
    aerospike_udf_put_wait(&as, &err, NULL, "analytics.wasm", 50);
}

// List all registered UDF modules (parses both AS_UDF_TYPE_WASM and AS_UDF_TYPE_LUA)
as_udf_files files;
as_udf_files_init(&files, 0);
if (aerospike_udf_list(&as, &err, NULL, &files) == AEROSPIKE_OK) {
    for (uint32_t i = 0; i < files.size; i++) {
        const as_udf_file* f = &files.entries[i];
        printf("%s type=%s hash=%s\n", f->name,
            f->type == AS_UDF_TYPE_WASM ? "WASM" : "LUA", f->hash);
    }
}
as_udf_files_destroy(&files);

// Fetch raw binary .wasm bytes (NOT NUL-terminated text)
as_udf_file fetched;
as_udf_file_init(&fetched);
if (aerospike_udf_get(&as, &err, NULL, "analytics.wasm",
        AS_UDF_TYPE_WASM, &fetched) == AEROSPIKE_OK) {
    printf("downloaded %u bytes (type=%d)\n", fetched.content.size, fetched.type);
}
as_udf_file_destroy(&fetched);
```

Removing a module (keep destructive removals separate from registration flows):

```c
as_error err;
if (aerospike_udf_remove(&as, &err, NULL, "analytics.wasm") != AEROSPIKE_OK) {
    fprintf(stderr, "udf_remove failed (%d): %s\n", err.code, err.message);
} else {
    // 50 is the polling interval in ms (0 defaults to 1000 ms); wait loops have no overall timeout.
    aerospike_udf_remove_wait(&as, &err, NULL, "analytics.wasm", 50);
}
```

Passing an invalid `as_udf_type` value to `aerospike_udf_put()` fails client-side with `AEROSPIKE_ERR_PARAM`.

---

## Managing Modules with `asinfo`

| Operation | `asinfo` Command | Required RBAC Privilege |
|---|---|---|
| Register / update | `udf-put:filename=<name>.wasm;content-len=<b64_len>;udf-type=WASM;content=<base64>` | `udf-admin` |
| List modules | `udf-list` | None (`PERM_NONE`) |
| Fetch module | `udf-get:filename=<name>.wasm` | None (`PERM_NONE`) |
| Remove module | `udf-remove:filename=<name>.wasm` | `udf-admin` |
| Clear cache / retry | `udf-clear-cache:` | `udf-admin` |
| Check WASM compile state | `wasm-modules` | None (`PERM_NONE`) |
| Inspect `mod-wasm` config | `get-config:context=mod-wasm` | None (`PERM_NONE`) |

### Example Shell Commands

```bash
# Register a small .wasm module (< ~96 KiB raw binary; larger modules exceed
# Linux's ~128 KiB per-argument shell limit — use aerospike_udf_put() instead)
B64=$(base64 -w0 analytics.wasm)
asinfo -v "udf-put:filename=analytics.wasm;content-len=${#B64};udf-type=WASM;content=${B64}"

# List registered modules (includes type=WASM or type=LUA)
asinfo -v "udf-list"

# Fetch raw base64 module content
asinfo -v "udf-get:filename=analytics.wasm"
```

Destructive removal and cache maintenance commands (run separately):

```bash
# Remove a module
asinfo -v "udf-remove:filename=analytics.wasm"

# Clear Lua and WASM slot caches on a node (renews slot generations and retries non-stale failed modules)
asinfo -v "udf-clear-cache:"
```

Common `udf-put` error replies:

- `error=invalid_filename` — fails `[A-Za-z0-9._$-]`, leading `.`, `..`, missing extension, or length `> 127` bytes.
- `error=invalid_udf_type` — `udf-type=WASM` paired with non-`.wasm` filename, `.wasm` filename paired with `udf-type=LUA` (or omitted `udf-type`), or unrecognized type.
- `error=stem_conflict` — a `.lua` module with the same stem already exists when registering `.wasm` (or vice versa).
- `error=invalid_udf_content_len` — exceeds `mod-wasm.max-module-bytes` or the aggregate `512 MiB` SMD UDF cap.
- `error=compile_error;file=...;line=...;message=<base64>` — Wasmtime compilation, pre-linking, export inspection, or probe (`_initialize`/`abi_version`/`alloc`) failed.

### `udf-clear-cache:` Behavior for WASM

On a node, `udf-clear-cache:` increments the generation of every live serving WASM module (evicting warm linear-memory slots) and retries compilation from disk **only** for failed modules whose backing file is valid (`!file_stale`). Modules marked `file_stale` (from a prior SMD JSON/base64/disk-write failure) are skipped so stale disk bytes are never resurrected.

---

## Monitoring Cluster Compilation Convergence (`wasm-modules`)

`udf-list` (and `aerospike_udf_put_wait()`) confirms that the filename is present in SMD metadata — **not** that every node has finished compiling the Wasm binary cleanly. Always check `asinfo -v "wasm-modules"` across all cluster nodes after registering or upgrading a `.wasm` module:

```bash
asinfo -v "wasm-modules"
```

Output format (semicolon-delimited, lexicographically sorted by module stem):

```text
name=analytics,state=ok,gen=2,sha256=e3b0c44298fc1c149afbf4c8996fb92427ae41e4649b934ca495991b7852b855;
name=broken_mod,state=failed,gen=1,sha256=<prev-sha256>,error=<sanitized diagnostic>;
```

| Field | Meaning |
|---|---|
| `name` | Module stem (without `.wasm`) |
| `state` | `ok` (compiled and serving) or `failed` (latest registration/reload failed) |
| `gen` | Monotonic serving generation (`0` if never compiled successfully; `> 0` if currently serving or retaining a prior artifact after a failed upgrade) |
| `sha256` | Hex SHA-256 of the currently **serving** `.wasm` bytes (empty when `gen=0`) |
| `error` | Present only when `state=failed`; sanitized diagnostic (`<= 256` bytes) |

Cluster convergence is complete when every node reports `state=ok` and the identical expected `sha256` for the module.

---

## Server Configuration (`aerospike.conf`)

### `mod-wasm` Context

All `mod-wasm` parameters are **static** (changes require restarting `asd`). Query active settings at runtime with `asinfo -v "get-config:context=mod-wasm"`.

```aerospike-conf
mod-wasm {
    max-module-bytes 16M      # default: 16 MiB | range: 1 B .. 256 MiB
    slot-memory-limit 64M     # default: 64 MiB | range: 64 KiB .. 4 GiB
    memory-budget 0           # default: 0 (unlimited) | range: 0 .. 1 TiB
    max-modules 64            # default: 64 | range: 1 .. 65536
    tick 1                    # default: 1 ms | range: 1 .. 1000 ms
}
```

| Parameter | Default | Range | Description |
|---|---|---|---|
| `max-module-bytes` | `16 MiB` | `1 B` .. `256 MiB` | Maximum decoded `.wasm` module size accepted by `udf-put` and runtime loading (note: the server's `128 MiB` `PROTO_SIZE_MAX` transport frame cap limits any single `udf-put` request to slightly under `96 MiB` raw binary after base64 expansion) |
| `slot-memory-limit` | `64 MiB` | `64 KiB` .. `4 GiB` | Maximum linear memory per warm `PluginSlot` (virtual address reservation per slot is `slot-memory-limit + 64 KiB` guard) |
| `memory-budget` | `0` (unlimited) | `0` .. `1 TiB` | Global reserved linear-memory ceiling across all live slots on the node (`0` disables the cap) |
| `max-modules` | `64` | `1` .. `65536` | Maximum concurrently published WASM modules (upgrading an existing serving module does not consume an extra slot) |
| `tick` | `1` (ms) | `1` .. `1000` (ms) | Wasmtime epoch preemption ticker period (cancellation polling interval rounds up to `ceil(10 ms / tick) * tick`) |

- **Storage directory warning (`mod-lua.user-path`)**: Backing `.wasm` files are persisted under `mod-lua.user-path` (default `/opt/aerospike/usr/udf/lua`). On startup, `udf_cask_init()` **deletes every existing file in `mod-lua.user-path`** before replaying SMD metadata. Dedicate this directory exclusively to Aerospike UDFs — never place unrelated files or manually staged server modules there.
- **Aggregate SMD UDF limits**: Principal admission enforces a `512 MiB` aggregate byte cap across all UDF SMD entries (non-growing replacements are exempted so operators can shrink or repair modules); multi-partition cluster merges and startup restore enforce a `1536 MiB` aggregate pack ceiling.

### Server Logging Configuration

Guest logs emitted via `ctx.LogError`/`LogWarn`/`LogInfo`/`LogDebug` and runtime lifecycle messages route to the `wasm` logging context:

```aerospike-conf
logging {
    file /var/log/aerospike/aerospike.log {
        context any info
        context wasm info     # set to `debug` to see ctx.LogDebug() output
    }
}
```

---

## Client Configuration (`as_config_wasm`)

In `aerospike-client-c`, WebAssembly settings live in the standalone `as_config_wasm` struct (preserving binary ABI compatibility of `as_config` and `aerospike`) and are applied process-wide with `aerospike_init_wasm(&wasm_cfg)`:

| Field | Default (`as_config_wasm_init`) | Meaning |
|---|---|---|
| `cache_enabled` | `true` | Cache compiled `.wasm` modules and compilation failures (`false` reloads from disk on every query and unpublishes deleted files) |
| `user_path` | `""` (empty) | Explicit directory for `.wasm` files; if non-empty, **only** this directory is searched |
| `max_module_bytes` | `0` (-> `16 MiB`) | Maximum `.wasm` file size |
| `slot_memory_limit` | `0` (-> `64 MiB`) | Per-slot linear memory limit |
| `memory_budget` | `0` (unlimited) | Global reserved linear-memory ceiling |
| `max_modules` | `0` (-> `64`) | Maximum concurrently published modules |
| `tick_ms` | `0` (-> `1 ms`) | Epoch ticker period in milliseconds |
| `call_timeout_ms` | `0` (-> `30,000 ms`) | Fallback aggregation timeout when `as_policy_query.base.total_timeout == 0` |

### Client Directory Resolution, Caching, and Upgrading Modules

- When `as_config_wasm::user_path` is **non-empty**, only `user_path` is searched.
- When `user_path` is **empty**, the client searches `AS_CONFIG_WASM_USER_PATH` (`/opt/aerospike/client/usr/udf/wasm` on Linux, `/usr/local/aerospike/client/usr/udf/wasm` on macOS/FreeBSD, `C:/aerospike/client/usr/udf/wasm` on Windows) first, then falls back to `lua.user_path` (registered via `aerospike_init_lua()`). It never searches the current working directory (`.`) implicitly.
- **Cache refresh semantics (`cache_enabled = true`)**: By default, the client caches both successful compilations (`MOD_WASM_MODULE_OK`) and compilation failures (`MOD_WASM_MODULE_FAILED`) without re-checking disk on subsequent queries. Replacing, repairing, or deleting a local `.wasm` file does **not** invalidate a cached entry, which can leave clients reducing updated server partial values with stale client code. To roll out client `.wasm` updates cleanly, either:
  1. Call `aerospike_init_wasm(&wasm_cfg)` again to swap in a fresh runtime (thread-safe while queries are in flight — active queries finish on their retained refcounted runtime),
  2. Set `cache_enabled = false` (reloads from disk on every query and unpublishes deleted files), or
  3. Deploy versioned module stems (e.g., `analytics_v2.wasm`) on both server and client.

---

## Building and Linking `aerospike-client-c`

### `USE_WASM=1` vs `USE_WASM=0`

In `aerospike-client-c`'s `Makefile`:

- `MOD_WASM` defaults to `$(abspath ../aerospike-server/modules/mod-wasm)`.
- `USE_WASM` defaults to `1` on Linux when `$(MOD_WASM)/c_api/inc/mod_wasm_runtime.h` exists, and `0` otherwise.

```bash
# Build with WebAssembly support enabled
make -C ../aerospike-client-c USE_WASM=1 MOD_WASM=/path/to/aerospike-server/modules/mod-wasm

# Build with WebAssembly disabled (linkable stub; stream queries bypass WASM and select Lua)
make -C ../aerospike-client-c USE_WASM=0
```

In `USE_WASM=0` builds, `aerospike_init_wasm()` remains linkable as a no-op, `AS_UDF_TYPE_WASM` registration/list/get/remove continues to work against the server, and client-side `aerospike_query_foreach()` bypasses WASM and selects `mod-lua`.

### Runtime Library Staging and Static vs Dynamic Linking

When `USE_WASM=1`, the client build extracts `libmod_wasm.a` object files into both `libaerospike.a` and `libaerospike.so`, and stages the shared runtime libraries under `target/<platform>/lib/mod-wasm/`:

- `libwasmtime.so`
- `libstdc++.so.6` (plus `libstdc++.so` symlink)
- `libgcc_s.so.1` (plus `libgcc_s.so`)

How your application links depends on whether you use the shared or static client library:

- **Dynamic linking (`libaerospike.so`)**: `libaerospike.so` embeds `-Wl,--disable-new-dtags,-rpath,'$ORIGIN/mod-wasm' -lwasmtime -lstdc++`. Keep the `mod-wasm/` directory adjacent to `libaerospike.so` when deploying; no extra WASM link flags are needed on the application binary.
- **Static linking (`libaerospike.a`)**: Because `libmod_wasm.a` objects are archived inside `libaerospike.a`, link the application binary against the staged shared libraries and RPATH (run from the `aerospike-client-c` repository root):

```bash
mkdir -p target/Linux-x86_64/bin
gcc app.c target/Linux-x86_64/lib/libaerospike.a \
    -o target/Linux-x86_64/bin/app \
    -Itarget/Linux-x86_64/include \
    -Ltarget/Linux-x86_64/lib/mod-wasm \
    -Wl,--disable-new-dtags,-rpath,'$ORIGIN/../lib/mod-wasm' \
    -lwasmtime -lstdc++ -lssl -lcrypto -lpthread -lyaml -lm -lz -lrt -ldl
```

Adjust the relative `$ORIGIN` RPATH (or install location) to match where you deploy the staged `mod-wasm/` directory alongside your executable. (On the server side, `asd` stages the same runtime libraries under `$ORIGIN/../lib/aerospike/mod-wasm`.)
