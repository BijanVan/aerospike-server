"""Integration tests for mod-wasm registration, SMD replay, guardrails, reconciliation, slow-compile, and stream UDFs."""

from __future__ import annotations

import base64
from concurrent.futures import ThreadPoolExecutor
import threading
import time
from typing import Any

import aerospike
from aerospike import exception as as_ex
from aerospike import predicates as as_pred
import pytest

from asd_harness import (
    AsdNode,
    make_udf_smd_item,
    parse_kv_semicolon,
    sha256_hex,
    wait_for_wasm_module_state,
    write_udf_smd,
)
from wasm_gen import build_minimal_reactor


def test_config_and_registration_lifecycle(asd_factory: Any, wasm_artifacts: dict[str, bytes]) -> None:
    node: AsdNode = asd_factory(
        max_module_bytes=16 * 1024 * 1024,
        slot_memory_limit=32 * 1024 * 1024,
        memory_budget=256 * 1024 * 1024,
        max_modules=16,
        tick_ms=2,
    )

    cfg = parse_kv_semicolon(node.info("get-config:context=mod-wasm"))
    assert int(cfg["max-module-bytes"]) == 16 * 1024 * 1024
    assert int(cfg["slot-memory-limit"]) == 32 * 1024 * 1024
    assert int(cfg["memory-budget"]) == 256 * 1024 * 1024
    assert int(cfg["max-modules"]) == 16
    assert int(cfg["tick"]) == 2

    wasm_bytes = wasm_artifacts["integration"]
    expected_sha = sha256_hex(wasm_bytes)
    assert node.udf_put("sample.wasm", wasm_bytes, "WASM") == "ok"

    mods = node.wasm_modules()
    assert "sample" in mods
    assert mods["sample"]["state"] == "ok"
    assert int(mods["sample"]["gen"]) >= 1
    assert mods["sample"]["sha256"] == expected_sha

    udf_items = node.udf_list()
    assert "sample.wasm" in udf_items
    assert udf_items["sample.wasm"]["type"] == "WASM"

    get_resp = parse_kv_semicolon(node.info("udf-get:filename=sample.wasm"))
    assert get_resp["type"] == "WASM"
    assert base64.b64decode(get_resp["content"]) == wasm_bytes

    assert node.udf_remove("sample.wasm") == "ok"
    assert "sample" not in node.wasm_modules()
    assert "sample.wasm" not in node.udf_list()


def test_two_node_cluster_sha256_convergence(asd_cluster_factory: Any, wasm_artifacts: dict[str, bytes]) -> None:
    node1, node2 = asd_cluster_factory([{}, {}])
    v1_bytes = wasm_artifacts["v1"]
    expected_sha = sha256_hex(v1_bytes)

    assert node1.udf_put("conv.wasm", v1_bytes, "WASM") == "ok"

    m1 = wait_for_wasm_module_state(node1, "conv", "ok", expected_sha256=expected_sha)
    m2 = wait_for_wasm_module_state(node2, "conv", "ok", expected_sha256=expected_sha)
    assert m1["sha256"] == m2["sha256"] == expected_sha

    # Verify unmodified client invokes the converged module across keys owned by both nodes.
    client = node1.connect_client()
    try:
        for i in range(16):
            key = ("test", "conv_set", f"k_{i}")
            assert client.apply(key, "conv", "version", []) == 1
    finally:
        client.close()


def test_validation_does_not_publish_on_failed_validation_or_smd_commit(
    asd_cluster_factory: Any, wasm_artifacts: dict[str, bytes]
) -> None:
    # Use heartbeat_timeout=25 (3.75s > SMD 2.0s set timeout) so pausing node2 forces
    # as_smd_set_blocking_ex to fail with error=timeout before cluster eviction happens.
    node1, node2 = asd_cluster_factory([{"heartbeat_timeout": 25}, {"heartbeat_timeout": 25}])

    # 1. Invalid WASM bytes fail validation and do not publish.
    bad_resp = node1.udf_put("corrupt.wasm", b"not-a-wasm-binary", "WASM")
    assert bad_resp.startswith("error=compile_error")
    assert "corrupt" not in node1.wasm_modules()
    assert "corrupt.wasm" not in node1.udf_list()

    # 2. Wrong ABI version fails validation and does not publish.
    bad_abi = build_minimal_reactor(abi_version=99)
    bad_abi_resp = node1.udf_put("wrong_abi.wasm", bad_abi, "WASM")
    assert bad_abi_resp.startswith("error=compile_error")
    assert "wrong_abi" not in node1.wasm_modules()

    # 3. Infinite loop in _initialize fails init_timeout probe during validation and does not publish.
    hang_init = build_minimal_reactor(infinite_init=True)
    hang_resp = node1.udf_put("hang_init.wasm", hang_init, "WASM", timeout=15.0)
    assert hang_resp.startswith("error=compile_error")
    assert "hang_init" not in node1.wasm_modules()

    # 4. Valid WASM passes as_module_validate, then SMD commit times out when the SMD principal
    # is paused. Identify the actual principal explicitly, send udf-put to the non-principal,
    # assert error=timeout, and verify non-publication on the originating node BEFORE resuming
    # the principal (since resuming could deliver buffered messages).
    stats1 = parse_kv_semicolon(node1.info("statistics"))
    principal_id = stats1["paxos_principal"].upper()
    n1_id = node1.info("node").strip().upper()
    if n1_id == principal_id:
        principal, origin = node1, node2
    else:
        principal, origin = node2, node1

    valid_bytes = wasm_artifacts["v1"]
    principal.sigstop()
    try:
        put_resp = origin.udf_put("uncommitted.wasm", valid_bytes, "WASM", timeout=15.0)
        assert put_resp == "error=timeout", f"expected SMD timeout while principal paused, got: {put_resp}"
        assert "uncommitted" not in origin.wasm_modules()
        assert "uncommitted.wasm" not in origin.udf_list()
    finally:
        principal.sigcont()


def test_startup_replay_from_udf_smd(asd_factory: Any, wasm_artifacts: dict[str, bytes]) -> None:
    node: AsdNode = asd_factory()
    wasm_bytes = wasm_artifacts["integration"]
    expected_sha = sha256_hex(wasm_bytes)

    assert node.udf_put("replay.wasm", wasm_bytes, "WASM") == "ok"
    disk_file = node.udf_dir / "replay.wasm"
    assert disk_file.is_file()

    # Stop asd, delete the local .wasm file on disk, and restart to prove UDF.smd replays it cleanly.
    node.stop()
    disk_file.unlink()
    assert not disk_file.exists()

    node.start()
    assert disk_file.is_file()
    mods = wait_for_wasm_module_state(node, "replay", "ok", expected_sha256=expected_sha)
    assert mods["sha256"] == expected_sha

    client = node.connect_client()
    try:
        assert client.apply(("test", "replay_set", "k1"), "replay", "echo", ["replayed"]) == "replayed"
    finally:
        client.close()


def test_guardrails_unsafe_lua_type_mismatch_and_stem_conflict(
    asd_factory: Any, wasm_artifacts: dict[str, bytes]
) -> None:
    node: AsdNode = asd_factory(allow_unsafe_lua=False)
    v1_bytes = wasm_artifacts["v1"]
    lua_src = b"function hello(rec) return 'from_lua' end\n"

    # allow-unsafe-lua false still permits .wasm and .lua, but blocks .so and invalid extensions.
    assert node.udf_put("safe_wasm.wasm", v1_bytes, "WASM") == "ok"
    assert node.udf_put("safe_lua.lua", lua_src, "LUA") == "ok"
    assert node.udf_put("evil.so", b"\x7fELF", "LUA") == "error=unsafe_lua_disabled"
    assert node.udf_put("upper.WASM", v1_bytes, "WASM") == "error=invalid_udf_type"

    # Mismatched udf-type vs extension.
    assert node.udf_put("mismatch1.wasm", v1_bytes, "LUA") == "error=invalid_udf_type"
    assert node.udf_put("mismatch2.wasm", v1_bytes, None) == "error=invalid_udf_type"
    assert node.udf_put("mismatch3.lua", lua_src, "WASM") == "error=invalid_udf_type"
    assert node.udf_put("mismatch4.wasm", v1_bytes, "PYTHON") == "error=invalid_udf_type"

    # Stem conflicts in both directions.
    assert node.udf_put("safe_wasm.lua", lua_src, "LUA") == "error=stem_conflict"
    assert node.udf_put("safe_lua.wasm", v1_bytes, "WASM") == "error=stem_conflict"


def test_dual_extension_wasm_first_reconciliation(asd_factory: Any, wasm_artifacts: dict[str, bytes]) -> None:
    node: AsdNode = asd_factory(start=False)
    lua_src = b"function version(rec) return 'lua_fallback' end\n"

    # Seed UDF.smd with:
    # 1. Both valid dual.wasm (returns 1) and dual.lua (returns 'lua_fallback') -> WASM must win.
    # 2. Failed/stale broken_dual.wasm (corrupt base64 -> file_stale=true, NO .wasm file on disk)
    #    plus valid broken_dual.lua -> mod_wasm must stay fail-closed and never fall through to Lua.
    items = [
        make_udf_smd_item("dual.lua", lua_src, "LUA", generation=1),
        make_udf_smd_item("dual.wasm", wasm_artifacts["v1"], "WASM", generation=1),
        make_udf_smd_item("broken_dual.lua", lua_src, "LUA", generation=1),
        {
            "key": "broken_dual.wasm",
            "value": '{"content64":"!!!invalid-base64!!!","type":"WASM","name":"broken_dual.wasm"}',
            "generation": 1,
            "timestamp": 1_700_000_000_001,
        },
    ]
    write_udf_smd(node.cfg.work_dir, items)
    node.start()

    mods = node.wasm_modules()
    assert mods["dual"]["state"] == "ok"
    assert mods["broken_dual"]["state"] == "failed"
    assert not (node.udf_dir / "broken_dual.wasm").exists()

    # Stem conflict guardrail still recognizes failed/stale WASM stems.
    assert node.udf_put("broken_dual.lua", lua_src, "LUA") == "error=stem_conflict"

    client = node.connect_client()
    try:
        assert client.apply(("test", "dual_set", "k1"), "dual", "version", []) == 1

        with pytest.raises(as_ex.UDFError):
            client.apply(("test", "dual_set", "k2"), "broken_dual", "version", [])
    finally:
        client.close()


def test_failed_node_local_upgrade_retains_previous_version_and_sha256(asd_cluster_factory: Any) -> None:
    # Node 1 permits 16 MiB guest memory; Node 2 caps slot memory at 512 KiB (8 pages).
    node1, node2 = asd_cluster_factory(
        [
            {"slot_memory_limit": 16 * 1024 * 1024},
            {"slot_memory_limit": 512 * 1024},
        ]
    )

    v1_small = build_minimal_reactor(initial_pages=1, return_value=1)
    v2_oversized_mem = build_minimal_reactor(initial_pages=64, return_value=2)  # 4 MiB initial memory
    v2_small = build_minimal_reactor(initial_pages=1, return_value=2)

    sha_v1 = sha256_hex(v1_small)
    sha_v2_big = sha256_hex(v2_oversized_mem)
    sha_v2_small = sha256_hex(v2_small)

    # Publish v1 on Node 1 -> both nodes compile and serve version 1.
    assert node1.udf_put("upg.wasm", v1_small, "WASM") == "ok"
    wait_for_wasm_module_state(node1, "upg", "ok", expected_sha256=sha_v1)
    wait_for_wasm_module_state(node2, "upg", "ok", expected_sha256=sha_v1)

    # Publish v2_oversized_mem on Node 1: valid on Node 1 (16 MiB limit), fails instantiation probe on Node 2 (512 KiB limit).
    assert node1.udf_put("upg.wasm", v2_oversized_mem, "WASM") == "ok"
    wait_for_wasm_module_state(node1, "upg", "ok", expected_sha256=sha_v2_big)
    n2_failed = wait_for_wasm_module_state(node2, "upg", "failed", expected_sha256=sha_v1)
    assert n2_failed["sha256"] == sha_v1
    assert "error" in n2_failed and len(n2_failed["error"]) > 0

    # Keys mastered on Node 1 execute v2 (returns 2); keys mastered on Node 2 MUST still execute v1 (returns 1).
    client = node1.connect_client()
    try:
        observed = {client.apply(("test", "upg_set", f"key_{i}"), "upg", "version", []) for i in range(32)}
        assert observed == {1, 2}, f"expected Node 1 to serve v2 (2) and Node 2 to retain v1 (1), got {observed}"

        # Publish a fixed small v2 -> both nodes converge to state=ok, sha_v2_small, and serve 2.
        assert node1.udf_put("upg.wasm", v2_small, "WASM") == "ok"
        wait_for_wasm_module_state(node1, "upg", "ok", expected_sha256=sha_v2_small)
        wait_for_wasm_module_state(node2, "upg", "ok", expected_sha256=sha_v2_small)

        observed_after = {client.apply(("test", "upg_set", f"key_{i}"), "upg", "version", []) for i in range(32)}
        assert observed_after == {2}
    finally:
        client.close()


def test_clear_cache_skips_file_stale_and_retries_non_stale_failed(
    asd_factory: Any, asd_cluster_factory: Any, wasm_artifacts: dict[str, bytes]
) -> None:
    v1_small = build_minimal_reactor(initial_pages=1, return_value=1)
    v2_small = build_minimal_reactor(initial_pages=1, return_value=2)
    sha_v1_small = sha256_hex(v1_small)
    sha_v2_small = sha256_hex(v2_small)

    # Part A: True file_stale=true test with a NON-EMPTY source_path.
    # 1. Publish v1_small on a 2-node cluster where Node 2 has max_module_bytes=4096 ->
    #    Node 2 populates source_path=<udf_dir>/stale_mod.wasm and serves v1_small.
    # 2. Publish oversized v2 (version_udf_v2.wasm, > 4096 B) via Node 1 ->
    #    Node 2 rejects SMD delivery in udf_cask_smd_accept_cb -> mod_wasm_file_failed sets
    #    file_stale=true while keeping source_path non-empty and v1_small serving.
    # 3. Overwrite Node 2's backing file with valid v2_small and call udf-clear-cache:
    #    if file_stale were ignored, RenewCache() would read source_path and publish v2_small.
    #    Because file_stale=true, CLEAR_CACHE must skip it (state stays failed, sha stays v1_small).
    node1, node2 = asd_cluster_factory(
        [
            {"max_module_bytes": 16 * 1024 * 1024},
            {"max_module_bytes": 4096},
        ]
    )
    assert node1.udf_put("stale_mod.wasm", v1_small, "WASM") == "ok"
    wait_for_wasm_module_state(node1, "stale_mod", "ok", expected_sha256=sha_v1_small)
    wait_for_wasm_module_state(node2, "stale_mod", "ok", expected_sha256=sha_v1_small)
    assert (node2.udf_dir / "stale_mod.wasm").is_file()

    assert node1.udf_put("stale_mod.wasm", wasm_artifacts["v2"], "WASM") == "ok"
    n2_stale = wait_for_wasm_module_state(node2, "stale_mod", "failed", expected_sha256=sha_v1_small)
    assert n2_stale["sha256"] == sha_v1_small

    # Replace disk file at the populated source_path with a small valid module; CLEAR_CACHE must NOT publish it.
    (node2.udf_dir / "stale_mod.wasm").write_bytes(v2_small)
    assert node2.udf_clear_cache() == "ok"
    n2_after_clear = node2.wasm_modules()["stale_mod"]
    assert n2_after_clear["state"] == "failed"
    assert n2_after_clear["sha256"] == sha_v1_small

    # Real SMD delivery clears file_stale and upgrades both nodes cleanly to v2_small.
    assert node1.udf_put("stale_mod.wasm", v2_small, "WASM") == "ok"
    wait_for_wasm_module_state(node1, "stale_mod", "ok", expected_sha256=sha_v2_small)
    wait_for_wasm_module_state(node2, "stale_mod", "ok", expected_sha256=sha_v2_small)

    # Part B: file_stale=false failed entry (failed max_modules cap with valid backing file on disk)
    # IS retried and published by CLEAR_CACHE once capacity is freed.
    v1_bytes = wasm_artifacts["v1"]
    node_cap: AsdNode = asd_factory(start=False, max_modules=1)
    write_udf_smd(
        node_cap.cfg.work_dir,
        [
            make_udf_smd_item("cap_a.wasm", v1_bytes, "WASM", generation=1),
            make_udf_smd_item("cap_b.wasm", wasm_artifacts["v2"], "WASM", generation=1),
        ],
    )
    node_cap.start()

    mods = node_cap.wasm_modules()
    ok_stems = [name for name, info in mods.items() if info["state"] == "ok"]
    failed_stems = [name for name, info in mods.items() if info["state"] == "failed"]
    assert len(ok_stems) == 1 and len(failed_stems) == 1
    ok_stem, failed_stem = ok_stems[0], failed_stems[0]
    assert (node_cap.udf_dir / f"{failed_stem}.wasm").is_file()

    # Free the single module slot and trigger CLEAR_CACHE -> non-stale failed module must recover.
    assert node_cap.udf_remove(f"{ok_stem}.wasm") == "ok"
    assert node_cap.udf_clear_cache() == "ok"

    expected_failed_sha = sha256_hex(wasm_artifacts["v2"] if failed_stem == "cap_b" else v1_bytes)
    wait_for_wasm_module_state(node_cap, failed_stem, "ok", expected_sha256=expected_failed_sha)

    client = node_cap.connect_client()
    try:
        expected_ver = 2 if failed_stem == "cap_b" else 1
        assert client.apply(("test", "cap_set", "k1"), failed_stem, "version", []) == expected_ver
    finally:
        client.close()


def test_slow_compile_contention_under_smd_lock(asd_factory: Any) -> None:
    node: AsdNode = asd_factory(service_threads=4)
    fast_bytes = build_minimal_reactor(return_value=11)
    peer_bytes = build_minimal_reactor(return_value=22)
    slow_bytes = build_minimal_reactor(return_value=33, extra_dummy_funcs=6000)

    assert node.udf_put("fast.wasm", fast_bytes, "WASM") == "ok"

    client = node.connect_client()
    try:
        assert client.apply(("test", "slow_set", "k0"), "fast", "version", []) == 11

        in_accept_phase = threading.Event()
        stop_event = threading.Event()
        accept_window_latencies_ms: list[float] = []
        apply_errors: list[Exception] = []

        def run_fast_applies() -> None:
            idx = 0
            while not stop_event.is_set():
                started_in_accept = in_accept_phase.is_set()
                t0 = time.monotonic()
                try:
                    res = client.apply(("test", "slow_set", f"k_{idx % 8}"), "fast", "version", [])
                    assert res == 11
                    elapsed_ms = (time.monotonic() - t0) * 1000.0
                    if started_in_accept or in_accept_phase.is_set():
                        accept_window_latencies_ms.append(elapsed_ms)
                except Exception as exc:
                    apply_errors.append(exc)
                idx += 1
                stop_event.wait(0.005)

        slow_disk_path = node.udf_dir / "slow.wasm"
        with ThreadPoolExecutor(max_workers=4) as pool:
            bg_future = pool.submit(run_fast_applies)
            try:
                def timed_slow() -> tuple[str, float]:
                    resp = node.udf_put("slow.wasm", slow_bytes, "WASM", timeout=20.0)
                    return resp, time.monotonic()

                slow_future = pool.submit(timed_slow)

                # Wait until udf_cask_smd_accept_cb has written slow.wasm to disk (immediately
                # before compiling slow.wasm under smd_lock()) so concurrent SMD calls genuinely
                # contend with the acceptance compilation rather than pre-SMD validation.
                accept_wait_deadline = time.monotonic() + 10.0
                while not slow_disk_path.is_file() and not slow_future.done():
                    assert time.monotonic() < accept_wait_deadline, "slow.wasm never reached SMD acceptance phase"
                    time.sleep(0.002)

                in_accept_phase.set()
                accept_t0 = time.monotonic()

                def timed_list() -> tuple[float, dict[str, dict[str, str]]]:
                    start_t = time.monotonic()
                    return start_t, node.udf_list()

                def timed_peer() -> tuple[float, str]:
                    start_t = time.monotonic()
                    return start_t, node.udf_put("peer.wasm", peer_bytes, "WASM", timeout=20.0)

                list_future = pool.submit(timed_list)
                peer_future = pool.submit(timed_peer)

                slow_resp, accept_end_t = slow_future.result()
                accept_elapsed_ms = (accept_end_t - accept_t0) * 1000.0
                in_accept_phase.clear()

                list_start_t, list_resp = list_future.result()
                peer_start_t, peer_resp = peer_future.result()
            finally:
                in_accept_phase.clear()
                stop_event.set()
                bg_future.result()

        assert not apply_errors, f"fast.wasm apply failed during slow compile: {apply_errors}"
        assert accept_elapsed_ms > 20.0, f"expected measurable SMD accept compile duration, got {accept_elapsed_ms:.1f}ms"
        assert list_start_t < accept_end_t, "udf-list did not start during slow SMD acceptance window"
        assert peer_start_t < accept_end_t, "peer.wasm udf-put did not start during slow SMD acceptance window"
        assert len(accept_window_latencies_ms) >= 3, (
            f"expected concurrent fast applies to complete during SMD accept compile window ({accept_elapsed_ms:.1f}ms)"
        )
        assert max(accept_window_latencies_ms) < 500.0, (
            f"fast apply blocked unexpectedly during slow compile: max={max(accept_window_latencies_ms):.1f}ms"
        )
        assert slow_resp == "ok", f"slow.wasm registration failed: {slow_resp}"
        assert peer_resp == "ok", f"peer.wasm registration failed: {peer_resp}"
        assert "fast.wasm" in list_resp and list_resp["fast.wasm"]["type"] == "WASM"
        assert "slow.wasm" in list_resp and list_resp["slow.wasm"]["type"] == "WASM"

        wait_for_wasm_module_state(node, "slow", "ok", expected_sha256=sha256_hex(slow_bytes))
        wait_for_wasm_module_state(node, "peer", "ok", expected_sha256=sha256_hex(peer_bytes))
        assert client.apply(("test", "slow_set", "k_slow"), "slow", "version", []) == 33
        assert client.apply(("test", "slow_set", "k_peer"), "peer", "version", []) == 22
    finally:
        client.close()


_CLIENT_STREAM_LUA_STUBS = """
local function add_vals(a, b)
    return a + b
end

local function merge_maps(a, b)
    return map.merge(a, b, add_vals)
end

function sum_bin(stream, bin_name)
    return stream : reduce(add_vals)
end

function filter_gt(stream, bin_name, threshold)
    return stream
end

function group_sum(stream, group_bin, val_bin)
    return stream : reduce(merge_maps)
end

function record_meta_emit(stream)
    return stream
end

function probe_stream_guards(stream)
    return stream
end

function stream_slot_counter(stream)
    return stream
end

function stream_trap(stream)
    return stream
end

function stream_domain_error(stream, msg)
    return stream
end

function stream_spin(stream, iters)
    return stream
end

function stream_oversized_write(stream, byte_count)
    return stream
end
"""


def test_stream_udf_pi_si_aggregation_metadata_and_guards(
    asd_factory: Any, wasm_artifacts: dict[str, bytes], tmp_path: Any, monkeypatch: pytest.MonkeyPatch
) -> None:
    node: AsdNode = asd_factory()
    assert node.udf_put("stream_mod.wasm", wasm_artifacts["stream"], "WASM") == "ok"
    lua_stream = b"function passthrough(stream)\n  local function m(r) return r['v'] end\n  return stream : map(m)\nend\n"
    assert node.udf_put("lua_stream.lua", lua_stream, "LUA") == "ok"

    # Unmodified Python 19.3.0 client uses Lua for client-side reduce/passthrough while `asd`
    # executes `stream_mod.wasm` server-side on every partition slice via mod_wasm.
    client_lua_dir = tmp_path / "client_lua"
    client_lua_dir.mkdir()
    (client_lua_dir / "stream_mod.lua").write_text(_CLIENT_STREAM_LUA_STUBS, encoding="utf-8")
    (client_lua_dir / "lua_stream.lua").write_text("function passthrough(stream) return stream end\n", encoding="utf-8")
    monkeypatch.chdir(client_lua_dir)

    client = node.connect_client()
    try:
        # 1. Unknown set and drained set return empty results cleanly.
        q_empty = client.query("test", "empty_stream_set")
        q_empty.apply("stream_mod", "sum_bin", ["v"])
        assert q_empty.results() == []

        temp_key = ("test", "drained_stream_set", "tmp")
        client.put(temp_key, {"v": 1})
        client.remove(temp_key)
        q_drained = client.query("test", "drained_stream_set")
        q_drained.apply("stream_mod", "sum_bin", ["v"])
        assert q_drained.results() == []

        # 2. Populate 50 records across groups and tags; verify PI sum, filter, and group_sum.
        groups = ["alpha", "beta", "gamma"]
        expected_total = 0
        expected_groups = {g: 0 for g in groups}
        expected_tag2_sum = 0
        for i in range(1, 51):
            grp = groups[i % len(groups)]
            tag = i % 3
            client.put(
                ("test", "stream_data", f"k_{i}"),
                {"v": i, "grp": grp, "tag": tag},
                meta={"ttl": 3600},
                policy={"key": aerospike.POLICY_KEY_SEND},
            )
            expected_total += i
            expected_groups[grp] += i
            if tag == 2:
                expected_tag2_sum += i

        # 3. Missing secondary index on existing set fails cleanly with IndexNotFound.
        with pytest.raises(as_ex.IndexNotFound):
            q_bad_si = client.query("test", "stream_data")
            q_bad_si.where(as_pred.equals("no_such_bin", 1))
            q_bad_si.apply("stream_mod", "sum_bin", ["v"])
            q_bad_si.results()

        q_sum = client.query("test", "stream_data")
        q_sum.apply("stream_mod", "sum_bin", ["v"])
        assert q_sum.results() == [expected_total]

        q_filt = client.query("test", "stream_data")
        q_filt.apply("stream_mod", "filter_gt", ["v", 45])
        assert sorted(q_filt.results()) == [46, 47, 48, 49, 50]

        q_grp = client.query("test", "stream_data")
        q_grp.apply("stream_mod", "group_sum", ["grp", "v"])
        assert q_grp.results() == [expected_groups]

        # 4. Secondary index query exercises si_query_aggr_hooks.pre_check + WASM aggregation.
        client.index_integer_create("test", "stream_data", "tag", "idx_stream_tag")
        q_si = client.query("test", "stream_data")
        q_si.where(as_pred.equals("tag", 2))
        q_si.apply("stream_mod", "sum_bin", ["v"])
        assert q_si.results() == [expected_tag2_sum]

        # 5. Record metadata inspection inside server-side stream UDFs.
        q_meta = client.query("test", "stream_data")
        q_meta.where(as_pred.equals("tag", 2))
        q_meta.apply("stream_mod", "record_meta_emit", [])
        meta_rows = q_meta.results()
        assert len(meta_rows) == sum(1 for i in range(1, 51) if i % 3 == 2)
        for row in meta_rows:
            assert row["num_bins"] == 3
            assert sorted(row["bin_names"]) == ["grp", "tag", "v"]
            assert isinstance(row["key"], str) and row["key"].startswith("k_")
            assert row["digest_len"] == 20
            assert row["setname"] == "stream_data"
            assert row["gen"] >= 1
            assert row["ttl"] > 0
            assert row["lut"] > 0
            assert row["size"] > 0

        # 6. Server-side stream record guardrails: no record before read / after EOS; mutations rejected.
        q_guard = client.query("test", "stream_data")
        q_guard.apply("stream_mod", "probe_stream_guards", [])
        guard_rows = q_guard.results()
        assert len(guard_rows) >= 1
        for rep in guard_rows:
            assert rep == {
                "before_not_found": True,
                "saw_record": True,
                "set_bin_unsupported": True,
                "remove_bin_unsupported": True,
                "set_ttl_unsupported": True,
                "drop_key_unsupported": True,
                "update_unsupported": True,
                "exists_unsupported": True,
                "after_not_found": True,
            }

        # 7. Warm slot reuse across partition slices on a query worker thread (single-query-threads=1),
        # plus clean thread-local worker teardown when each ephemeral query thread exits.
        node.info("set-config:context=namespace;id=test;single-query-threads=1")
        q_slot1 = client.query("test", "stream_data")
        q_slot1.apply("stream_mod", "stream_slot_counter", [])
        r1 = q_slot1.results()
        assert len(r1) >= 2
        assert sum(x["records"] for x in r1) == 50
        assert sorted(x["calls"] for x in r1) == list(range(1, len(r1) + 1))

        q_slot2 = client.query("test", "stream_data")
        q_slot2.apply("stream_mod", "stream_slot_counter", [])
        r2 = q_slot2.results()
        assert sum(x["records"] for x in r2) == 50
        assert sorted(x["calls"] for x in r2) == list(range(1, len(r2) + 1))

        # 8. Regression control: Lua stream UDF still executes cleanly alongside WASM.
        q_lua = client.query("test", "stream_data")
        q_lua.where(as_pred.equals("tag", 2))
        q_lua.apply("lua_stream", "passthrough", [])
        assert sum(q_lua.results()) == expected_tag2_sum
    finally:
        client.close()


def test_stream_udf_errors_timeout_and_two_node_cluster(
    asd_cluster_factory: Any, wasm_artifacts: dict[str, bytes], tmp_path: Any, monkeypatch: pytest.MonkeyPatch
) -> None:
    cluster: list[AsdNode] = asd_cluster_factory()
    n1, n2 = cluster
    assert n1.udf_put("stream_mod.wasm", wasm_artifacts["stream"], "WASM") == "ok"
    expected_sha = sha256_hex(wasm_artifacts["stream"])
    wait_for_wasm_module_state(n1, "stream_mod", "ok", expected_sha256=expected_sha)
    wait_for_wasm_module_state(n2, "stream_mod", "ok", expected_sha256=expected_sha)

    client_lua_dir = tmp_path / "client_lua_cluster"
    client_lua_dir.mkdir()
    (client_lua_dir / "stream_mod.lua").write_text(_CLIENT_STREAM_LUA_STUBS, encoding="utf-8")
    monkeypatch.chdir(client_lua_dir)

    client = n1.connect_client()
    try:
        groups = ["north", "south", "east", "west"]
        expected_total = 0
        expected_groups = {g: 0 for g in groups}
        for i in range(1, 81):
            grp = groups[i % len(groups)]
            client.put(("test", "cl_stream", f"ck_{i}"), {"v": i, "grp": grp})
            expected_total += i
            expected_groups[grp] += i

        # 1. Two-node cluster distributed PI aggregation (sum_bin + group_sum).
        q_sum = client.query("test", "cl_stream")
        q_sum.apply("stream_mod", "sum_bin", ["v"])
        assert q_sum.results() == [expected_total]

        q_grp = client.query("test", "cl_stream")
        q_grp.apply("stream_mod", "group_sum", ["grp", "v"])
        assert q_grp.results() == [expected_groups]

        # 2. Guest domain error propagates diagnostic cleanly via FAILURE bin.
        with pytest.raises((as_ex.ClientError, as_ex.UDFError)) as exc_dom:
            q_dom = client.query("test", "cl_stream")
            q_dom.apply("stream_mod", "stream_domain_error", ["custom stream boom"])
            q_dom.results()
        assert "custom stream boom" in str(exc_dom.value)

        # 3. Guest trap fails cleanly and evicts broken slot without harming subsequent queries.
        with pytest.raises((as_ex.ClientError, as_ex.UDFError)) as exc_trap:
            q_trap = client.query("test", "cl_stream")
            q_trap.apply("stream_mod", "stream_trap", [])
            q_trap.results()
        assert "trap" in str(exc_trap.value).lower()

        # 4. Oversized stream output (> 4 MiB wire budget) fails cleanly without crashing nodes.
        with pytest.raises((as_ex.ClientError, as_ex.UDFError)) as exc_big:
            q_big = client.query("test", "cl_stream")
            q_big.apply("stream_mod", "stream_oversized_write", [5 * 1024 * 1024])
            q_big.results()
        assert "too large" in str(exc_big.value).lower()

        # 5. Infinite/long spin is preempted server-side (client total_timeout=0, socket_timeout=5000)
        # by mod_wasm's 1s default call_timeout, returning server AS_ERR_TIMEOUT well before 5s and
        # incrementing namespace `pi_query_aggr_error`.
        def _aggr_error_total() -> int:
            total = 0
            for nd in cluster:
                stats = parse_kv_semicolon(nd.info("namespace/test"))
                total += int(stats.get("pi_query_aggr_error", "0"))
            return total

        err_before = _aggr_error_total()
        t0 = time.monotonic()
        with pytest.raises(as_ex.TimeoutError):
            q_spin = client.query("test", "cl_stream")
            q_spin.apply("stream_mod", "stream_spin", [5_000_000_000])
            q_spin.results(policy={"total_timeout": 0, "socket_timeout": 5000})
        elapsed = time.monotonic() - t0
        assert elapsed < 3.5

        deadline = time.monotonic() + 3.0
        while _aggr_error_total() <= err_before and time.monotonic() < deadline:
            time.sleep(0.05)
        assert _aggr_error_total() > err_before

        # 6. Cluster recovers immediately after errors, traps, oversized writes, and timeouts.
        q_recover = client.query("test", "cl_stream")
        q_recover.apply("stream_mod", "sum_bin", ["v"])
        assert q_recover.results() == [expected_total]
    finally:
        client.close()
