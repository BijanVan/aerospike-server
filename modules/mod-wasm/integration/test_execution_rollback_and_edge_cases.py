"""Phase 3 Milestone 3: Unmodified client apply(), rollback, warm slots, preemption, concurrency, memory limits, and data-model edge cases."""

from __future__ import annotations

from concurrent.futures import ThreadPoolExecutor
import math
import threading
import time
from typing import Any

import aerospike
from aerospike import exception as as_ex
from aerospike_helpers.operations import hll_operations
import pytest

from asd_harness import AsdNode, parse_kv_semicolon, sha256_hex, wait_for_wasm_module_state


def _ns_stat(node: AsdNode, stat_name: str, *, timeout: float = 15.0) -> int:
    stats = parse_kv_semicolon(node.info("namespace/test", timeout=timeout))
    assert stat_name in stats, f"missing namespace stat '{stat_name}'"
    return int(stats[stat_name])


def _wait_server_timeout(
    node: AsdNode,
    log_offset: int,
    prev_timeouts: int,
    expected_log_substr: str,
    *,
    timeout: float = 1.5,
) -> str:
    """Wait for server-side UDF timeout counter increment and entry-specific diagnostic in asd log."""
    deadline = time.monotonic() + timeout
    while True:
        remaining = deadline - time.monotonic()
        if remaining <= 0:
            break
        cur_timeouts = _ns_stat(node, "client_udf_timeout", timeout=max(remaining, 0.05))
        new_log = node.read_log()[log_offset:]
        if cur_timeouts > prev_timeouts and expected_log_substr in new_log and time.monotonic() <= deadline:
            return new_log
        time.sleep(min(0.02, max(deadline - time.monotonic(), 0.0)))
    raise AssertionError(
        f"server did not record timeout ({expected_log_substr!r}) within {timeout}s; "
        f"client_udf_timeout={_ns_stat(node, 'client_udf_timeout')} (prev={prev_timeouts})\n"
        f"new log:\n{node.read_log()[log_offset:]}"
    )


def _wait_scan_job(client: aerospike.Client, job_id: int, timeout: float = 15.0) -> dict[str, Any]:
    deadline = time.monotonic() + timeout
    while time.monotonic() < deadline:
        info = client.job_info(job_id, aerospike.JOB_SCAN)
        if info["status"] == aerospike.JOB_STATUS_COMPLETED:
            return info
        time.sleep(0.05)
    raise TimeoutError(f"background scan job {job_id} did not complete within {timeout}s")


def test_unmodified_client_apply_types_and_record_ops(
    asd_factory: Any, wasm_artifacts: dict[str, bytes]
) -> None:
    node: AsdNode = asd_factory()
    assert node.udf_put("sdk_mod.wasm", wasm_artifacts["integration"], "WASM") == "ok"

    client = node.connect_client()
    try:
        key = ("test", "types_set", "k_types")

        # Scalar, blob, container, and GeoJSON round-trips through unmodified client.apply().
        assert client.apply(key, "sdk_mod", "echo", []) is None
        assert client.apply(key, "sdk_mod", "echo", [None]) is None
        assert client.apply(key, "sdk_mod", "echo", [True]) is True
        assert client.apply(key, "sdk_mod", "echo", [False]) is False
        assert client.apply(key, "sdk_mod", "echo", [0]) == 0
        assert client.apply(key, "sdk_mod", "echo", [-9876543210]) == -9876543210
        assert math.isclose(client.apply(key, "sdk_mod", "echo", [3.14159265]), 3.14159265)
        assert client.apply(key, "sdk_mod", "echo", ["hello 世界 🚀"]) == "hello 世界 🚀"
        assert client.apply(key, "sdk_mod", "echo", [b"\x00\x01\xff\x7f"]) == bytearray(b"\x00\x01\xff\x7f")
        assert client.apply(key, "sdk_mod", "echo", [[1, "two", [True, None]]]) == [1, "two", [True, None]]
        assert client.apply(key, "sdk_mod", "echo", [{"a": 1, "b": {"nested": "ok"}}]) == {
            "a": 1,
            "b": {"nested": "ok"},
        }

        geo = aerospike.GeoJSON({"type": "Point", "coordinates": [-122.4194, 37.7749]})
        geo_out = client.apply(key, "sdk_mod", "echo", [geo])
        assert isinstance(geo_out, aerospike.GeoJSON)
        assert geo_out.unwrap() == geo.unwrap()

        assert client.apply(key, "sdk_mod", "echo_all", [1, "two", False]) == [1, "two", False]

        # RecordSummary on nonexistent record.
        rec_key = ("test", "ops_set", "user_42")
        absent = client.apply(rec_key, "sdk_mod", "record_summary", [])
        assert absent["exists"] is False
        assert len(absent["digest"]) == 20
        assert absent["now_ms"] > 1_700_000_000_000

        # Create + update via increment_bin.
        assert client.apply(rec_key, "sdk_mod", "increment_bin", ["score", 10]) == 10
        assert client.apply(rec_key, "sdk_mod", "increment_bin", ["score", 15]) == 25
        assert client.apply(rec_key, "sdk_mod", "set_bin", ["tag", "alpha"]) is True
        assert client.apply(rec_key, "sdk_mod", "get_bin", ["score"]) == 25
        assert client.apply(rec_key, "sdk_mod", "get_bin", ["missing"]) is None

        _, meta, bins = client.get(rec_key)
        assert bins == {"score": 25, "tag": "alpha"}
        assert meta["gen"] == 3

        # RecordSummary on existing record verifies metadata & identifiers.
        summary = client.apply(rec_key, "sdk_mod", "record_summary", [])
        assert summary["exists"] is True
        assert summary["gen"] == 3
        assert summary["num_bins"] == 2
        assert set(summary["bin_names"]) == {"score", "tag"}
        assert summary["setname"] == "ops_set"
        assert summary["key"] == "user_42"
        assert summary["size"] > 0
        assert summary["lut"] > 1_700_000_000_000
        assert len(summary["digest"]) == 20

        # SetTtl persists to storage on subsequent transaction.
        assert client.apply(rec_key, "sdk_mod", "set_ttl", [3600]) == 3600
        _, meta_ttl, _ = client.get(rec_key)
        assert 3500 <= meta_ttl["ttl"] <= 3600

        # DropKey removes stored user key while keeping bins intact.
        # Use a POLICY_KEY_DIGEST client so the apply request does not send/re-attach the user key.
        digest_client = node.connect_client(key_policy=aerospike.POLICY_KEY_DIGEST)
        try:
            summary_before_drop = digest_client.apply(rec_key, "sdk_mod", "record_summary", [])
            assert summary_before_drop["key"] == "user_42"

            assert digest_client.apply(rec_key, "sdk_mod", "drop_key", []) is True
            summary_dropped = digest_client.apply(rec_key, "sdk_mod", "record_summary", [])
            assert "key" not in summary_dropped
            scan_recs = digest_client.scan("test", "ops_set").results()
            assert len(scan_recs) == 1 and scan_recs[0][0][2] is None
        finally:
            digest_client.close()

        # RemoveBin deletes only the specified bin.
        assert client.apply(rec_key, "sdk_mod", "remove_bin", ["tag"]) is True
        _, _, bins_after_rm = client.get(rec_key)
        assert bins_after_rm == {"score": 25}

        # RemoveRecord deletes the entire record.
        assert client.apply(rec_key, "sdk_mod", "remove_record", []) is True
        _, exists_meta = client.exists(rec_key)
        assert exists_meta is None
    finally:
        client.close()


def test_record_mutation_rollback_after_aerospike_update(
    asd_factory: Any, wasm_artifacts: dict[str, bytes]
) -> None:
    # Part 1: Trap, non-kOk PluginStatus, and epoch preemption timeout rollback after aerospike_update.
    node: AsdNode = asd_factory(tick_ms=1)
    assert node.udf_put("rb_mod.wasm", wasm_artifacts["integration"], "WASM") == "ok"

    client = node.connect_client()
    try:
        key = ("test", "rb_set", "existing")
        client.put(key, {"val": 100})
        _, meta0, bins0 = client.get(key)
        assert bins0 == {"val": 100}
        gen0 = meta0["gen"]

        # A. Trap AFTER aerospike_update -> must abort storage persistence.
        with pytest.raises(as_ex.UDFError, match="entry 'update_then_trap' trapped"):
            client.apply(key, "rb_mod", "update_then_trap", ["val", 999])
        _, meta_a, bins_a = client.get(key)
        assert bins_a == {"val": 100}
        assert meta_a["gen"] == gen0

        # B. Non-kOk PluginStatus (kDomainError) AFTER aerospike_update -> must abort storage persistence.
        with pytest.raises(as_ex.UDFError, match="deliberate post-update domain error"):
            client.apply(key, "rb_mod", "update_then_error", ["val", 888])
        _, meta_b, bins_b = client.get(key)
        assert bins_b == {"val": 100}
        assert meta_b["gen"] == gen0

        # C. Execution timeout (epoch preemption) AFTER aerospike_update -> must abort storage persistence.
        log_off_c = len(node.read_log())
        timeouts_c = _ns_stat(node, "client_udf_timeout")
        with pytest.raises(as_ex.TimeoutError):
            client.apply(
                key,
                "rb_mod",
                "update_then_spin",
                ["val", 777, 10_000_000_000],
                policy={"total_timeout": 100, "socket_timeout": 100, "max_retries": 0},
            )
        _wait_server_timeout(node, log_off_c, timeouts_c, "entry 'update_then_spin' timed out", timeout=1.5)
        _, meta_c, bins_c = client.get(key)
        assert bins_c == {"val": 100}
        assert meta_c["gen"] == gen0

        # D. Brand-new record creation followed by trap/error -> record must NOT exist.
        absent_key = ("test", "rb_set", "never_created")
        with pytest.raises(as_ex.UDFError, match="entry 'update_then_trap' trapped"):
            client.apply(absent_key, "rb_mod", "update_then_trap", ["val", 1])
        assert client.exists(absent_key)[1] is None

        with pytest.raises(as_ex.UDFError, match="deliberate post-update domain error"):
            client.apply(absent_key, "rb_mod", "update_then_error", ["val", 2])
        assert client.exists(absent_key)[1] is None
    finally:
        client.close()

    # Part 2: Epoch-overshoot post-call deadline timeout AFTER aerospike_update AND SetResultRaw.
    # Configure a coarse 500ms epoch tick and calibrate a pure CPU spin to ~180ms (> 70ms tx timeout,
    # < 500ms epoch tick) using `update_set_result_then_spin`, which delivers a valid result BEFORE
    # spinning with zero further host calls and returns PluginStatus::kOk. FinalizeEntryResult's
    # post-call deadline guard must reject with "exceeded call deadline" -> AS_ERR_TIMEOUT and
    # prevent udf_master_write() from committing to storage.
    node_coarse: AsdNode = asd_factory(tick_ms=500, service_threads=1)
    assert node_coarse.udf_put("rb_mod.wasm", wasm_artifacts["integration"], "WASM") == "ok"

    client_c = node_coarse.connect_client()
    try:
        key_os = ("test", "rb_set", "overshoot")
        client_c.put(key_os, {"val": 100})
        _, meta_os0, _ = client_c.get(key_os)
        gen_os0 = meta_os0["gen"]

        # Warm up slot & calibrate pure CPU spin iterations to ~180ms.
        client_c.apply(key_os, "rb_mod", "busy_spin", [100_000])
        probe_iters = 5_000_000
        t0 = time.monotonic()
        client_c.apply(key_os, "rb_mod", "busy_spin", [probe_iters])
        probe_ms = max((time.monotonic() - t0) * 1000.0, 1.0)
        spin_iters = max(1_000_000, int(probe_iters * (180.0 / probe_ms)))

        # Sanity check calibrated spin finishes within (110ms, 400ms) when given a generous timeout.
        t1 = time.monotonic()
        client_c.apply(key_os, "rb_mod", "busy_spin", [spin_iters])
        actual_ms = (time.monotonic() - t1) * 1000.0
        if actual_ms < 110.0 or actual_ms > 400.0:
            spin_iters = max(1_000_000, int(spin_iters * (180.0 / max(actual_ms, 1.0))))

        log_off_os = len(node_coarse.read_log())
        timeouts_os = _ns_stat(node_coarse, "client_udf_timeout")
        with pytest.raises(as_ex.TimeoutError):
            client_c.apply(
                key_os,
                "rb_mod",
                "update_set_result_then_spin",
                ["val", 666, spin_iters],
                policy={"total_timeout": 70, "socket_timeout": 70, "max_retries": 0},
            )

        # Verify the exact post-call late-kOk deadline rejection fired on the server (NOT an epoch trap).
        _wait_server_timeout(
            node_coarse,
            log_off_os,
            timeouts_os,
            "entry 'update_set_result_then_spin' exceeded call deadline",
            timeout=1.5,
        )
        _, meta_os1, bins_os1 = client_c.get(key_os)
        assert bins_os1 == {"val": 100}, f"epoch-overshoot write leaked to storage: {bins_os1}"
        assert meta_os1["gen"] == gen_os0
    finally:
        client_c.close()


def test_warm_slot_reuse_eviction_and_pre_crossing_preservation(
    asd_factory: Any, wasm_artifacts: dict[str, bytes]
) -> None:
    # Single service thread ensures every apply hits the same thread-local PluginWorker.
    node: AsdNode = asd_factory(service_threads=1, tick_ms=1)
    assert node.udf_put("slot_mod.wasm", wasm_artifacts["integration"], "WASM") == "ok"

    client = node.connect_client()
    try:
        key = ("test", "slot_set", "k1")

        # 1. Healthy calls reuse the warm slot (static counter persists).
        assert client.apply(key, "slot_mod", "bump_slot_counter", []) == 1
        assert client.apply(key, "slot_mod", "bump_slot_counter", []) == 2
        assert client.apply(key, "slot_mod", "bump_slot_counter", []) == 3

        # 2. Crossing trap evicts the slot -> counter resets to 1.
        with pytest.raises(as_ex.UDFError):
            client.apply(key, "slot_mod", "trap_now", [])
        assert client.apply(key, "slot_mod", "bump_slot_counter", []) == 1
        assert client.apply(key, "slot_mod", "bump_slot_counter", []) == 2

        # 3. Crossing timeout evicts the slot -> counter resets to 1.
        with pytest.raises(as_ex.TimeoutError):
            client.apply(
                key,
                "slot_mod",
                "busy_spin",
                [10_000_000_000],
                policy={"total_timeout": 80, "socket_timeout": 80, "max_retries": 0},
            )
        time.sleep(0.1)
        assert client.apply(key, "slot_mod", "bump_slot_counter", []) == 1
        assert client.apply(key, "slot_mod", "bump_slot_counter", []) == 2

        # 4. CLEAR_CACHE renews module generation and evicts cached warm slots -> resets to 1.
        assert node.udf_clear_cache() == "ok"
        assert client.apply(key, "slot_mod", "bump_slot_counter", []) == 1
        assert client.apply(key, "slot_mod", "bump_slot_counter", []) == 2

        # 5. Pre-crossing timeout preserves the healthy warm slot:
        # Send an in-budget large arglist (strictly <= 65,536 elements) with a 1ms deadline to
        # `get_slot_counter` so msgpack unpack + as_val_to_wasm_root pushes `now >= tr->end_time`
        # before `compute_call_timeout_ns()`, hitting mod_wasm_c_api's pre-crossing guard
        # ("transaction deadline already expired") without entering WASM.
        # Verify the slot was NEVER evicted (counter still 2 -> next bump == 3).
        probe_sizes = [30_000, 40_000, 50_000]
        hit_pre_crossing = False
        for elem_count in probe_sizes:
            assert client.apply(key, "slot_mod", "get_slot_counter", []) == 2
            log_off = len(node.read_log())
            prev_timeouts = _ns_stat(node, "client_udf_timeout")
            big_list = list(range(elem_count))
            with pytest.raises(as_ex.TimeoutError):
                client.apply(
                    ("test", "slot_set", "k_expired"),
                    "slot_mod",
                    "get_slot_counter",
                    [big_list],
                    policy={"total_timeout": 1, "socket_timeout": 1, "max_retries": 0},
                )
            deadline = time.monotonic() + 1.0
            while time.monotonic() < deadline:
                new_log = node.read_log()[log_off:]
                if (
                    _ns_stat(node, "client_udf_timeout", timeout=1.0) > prev_timeouts
                    and "transaction deadline already expired" in new_log
                ):
                    hit_pre_crossing = True
                    break
                time.sleep(0.02)
            if hit_pre_crossing:
                break

        assert hit_pre_crossing, f"did not trigger pre-crossing timeout in mod_wasm:\n{node.read_log()[-1500:]}"

        # Warm slot must still be intact (next count == 3, NOT reset to 1).
        assert client.apply(key, "slot_mod", "bump_slot_counter", []) == 3
    finally:
        client.close()


def test_live_republish_removal_preemption_and_jemalloc_concurrency(
    asd_factory: Any, wasm_artifacts: dict[str, bytes]
) -> None:
    node: AsdNode = asd_factory(service_threads=8, tick_ms=1)

    # 1. Live republish v1 -> v2 and removal.
    v1_bytes = wasm_artifacts["v1"]
    v2_bytes = wasm_artifacts["v2"]
    assert node.udf_put("live.wasm", v1_bytes, "WASM") == "ok"
    m1 = wait_for_wasm_module_state(node, "live", "ok", expected_sha256=sha256_hex(v1_bytes))
    gen1 = int(m1["gen"])

    client = node.connect_client()
    try:
        key = ("test", "live_set", "k1")
        assert client.apply(key, "live", "version", []) == 1

        assert node.udf_put("live.wasm", v2_bytes, "WASM") == "ok"
        m2 = wait_for_wasm_module_state(node, "live", "ok", expected_sha256=sha256_hex(v2_bytes))
        assert int(m2["gen"]) > gen1
        assert client.apply(key, "live", "version", []) == 2

        assert node.udf_remove("live.wasm") == "ok"
        with pytest.raises(as_ex.UDFError):
            client.apply(key, "live", "version", [])

        # 2. Infinite-loop preemption (CPU loop AND host-callback loop) bounded tightly by tr->end_time.
        # Verify SERVER-SIDE interruption via namespace `client_udf_timeout` + entry-specific log
        # within a tight wall-clock bound, not just client socket timeout.
        assert node.udf_put("stress.wasm", wasm_artifacts["integration"], "WASM") == "ok"

        log_off_cpu = len(node.read_log())
        timeouts_cpu = _ns_stat(node, "client_udf_timeout")
        t0 = time.monotonic()
        with pytest.raises(as_ex.TimeoutError):
            client.apply(
                key,
                "stress",
                "busy_spin",
                [100_000_000_000],
                policy={"total_timeout": 120, "socket_timeout": 120, "max_retries": 0},
            )
        _wait_server_timeout(node, log_off_cpu, timeouts_cpu, "entry 'busy_spin' timed out", timeout=1.5)
        assert (time.monotonic() - t0) < 1.5

        log_off_clk = len(node.read_log())
        timeouts_clk = _ns_stat(node, "client_udf_timeout")
        t1 = time.monotonic()
        with pytest.raises(as_ex.TimeoutError):
            client.apply(
                key,
                "stress",
                "spin_with_clock",
                [5000],
                policy={"total_timeout": 120, "socket_timeout": 120, "max_retries": 0},
            )
        _wait_server_timeout(node, log_off_clk, timeouts_clk, "entry 'spin_with_clock' exceeded call deadline", timeout=1.5)
        assert (time.monotonic() - t1) < 1.5

        # Server remains completely healthy after preemption.
        assert client.apply(key, "stress", "echo", ["post_preempt_ok"]) == "post_preempt_ok"

        # 3. Multi-thread contention under jemalloc: 16 worker threads executing concurrent
        # increments, echoes, verified traps, and synchronized overlapping udf-clear-cache churn.
        num_keys = 16
        min_ops_per_thread = 50
        max_ops_per_thread = 1000
        num_threads = 16
        lock = threading.Lock()
        expected_sums = [0] * num_keys
        unexpected_errors: list[Exception] = []
        traps_verified = 0
        clears_during_work = 0
        gen_before = int(node.wasm_modules()["stress"]["gen"])

        workers_started = threading.Event()
        three_clears_done = threading.Event()
        stop_clear = threading.Event()

        def worker(tid: int) -> None:
            nonlocal traps_verified
            workers_started.set()
            step = 0
            while step < max_ops_per_thread and (step < min_ops_per_thread or not three_clears_done.is_set()):
                k_idx = (tid + step) % num_keys
                rec_key = ("test", "mt_set", f"mt_{k_idx}")
                try:
                    if step % 9 == 0:
                        # Deliberate trap on an isolated trap key to force concurrent slot eviction/recreation.
                        try:
                            client.apply(("test", "mt_set", f"trap_{tid}"), "stress", "trap_now", [])
                        except as_ex.UDFError as trap_exc:
                            if "entry 'trap_now' trapped" not in str(trap_exc):
                                raise
                            with lock:
                                traps_verified += 1
                        else:
                            raise AssertionError("trap_now unexpectedly succeeded")
                    elif step % 7 == 0:
                        res = client.apply(rec_key, "stress", "echo", [f"t{tid}_{step}"])
                        assert res == f"t{tid}_{step}"
                    else:
                        client.apply(rec_key, "stress", "increment_bin", ["cnt", 1])
                        with lock:
                            expected_sums[k_idx] += 1
                except Exception as exc:
                    with lock:
                        unexpected_errors.append(exc)
                    return
                step += 1

        def clear_cache_churn() -> None:
            nonlocal clears_during_work
            if not workers_started.wait(timeout=5.0):
                return
            while not stop_clear.is_set():
                try:
                    assert node.udf_clear_cache() == "ok"
                    with lock:
                        clears_during_work += 1
                        if clears_during_work >= 3:
                            three_clears_done.set()
                except Exception as exc:
                    with lock:
                        unexpected_errors.append(exc)
                    three_clears_done.set()
                    return
                stop_clear.wait(0.015)

        churn_thread = threading.Thread(target=clear_cache_churn)
        churn_thread.start()
        try:
            with ThreadPoolExecutor(max_workers=num_threads) as pool:
                futures = [pool.submit(worker, tid) for tid in range(num_threads)]
                for fut in futures:
                    fut.result()
        finally:
            stop_clear.set()
            churn_thread.join(timeout=5.0)

        assert not churn_thread.is_alive(), "clear_cache_churn thread did not terminate cleanly"
        assert not unexpected_errors, f"multi-thread contention errors: {unexpected_errors[:5]}"
        assert traps_verified >= num_threads * len([s for s in range(min_ops_per_thread) if s % 9 == 0])
        assert clears_during_work >= 3, f"expected >= 3 overlapping clear-cache cycles, got {clears_during_work}"
        gen_after = int(node.wasm_modules()["stress"]["gen"])
        assert gen_after >= gen_before + clears_during_work

        # Verify exact atomic increment accounting across all 16 keys.
        for k_idx in range(num_keys):
            _, _, bins = client.get(("test", "mt_set", f"mt_{k_idx}"))
            assert bins["cnt"] == expected_sums[k_idx]

        # Confirm jemalloc heap stats are active and process is healthy.
        stats = node.info("statistics")
        assert "heap_allocated_kbytes" in stats
    finally:
        client.close()


def test_memory_limit_modes_grow_scratch_and_allocator_trap(
    asd_factory: Any, wasm_artifacts: dict[str, bytes]
) -> None:
    # Single service thread + 4 MiB slot_memory_limit so all three memory-limit behaviors are distinct & deterministic.
    node: AsdNode = asd_factory(service_threads=1, slot_memory_limit=4 * 1024 * 1024)
    assert node.udf_put("mem_mod.wasm", wasm_artifacts["integration"], "WASM") == "ok"

    client = node.connect_client()
    try:
        key = ("test", "mem_set", "k1")

        # Establish warm slot counter at 2.
        assert client.apply(key, "mem_mod", "bump_slot_counter", []) == 1
        assert client.apply(key, "mem_mod", "bump_slot_counter", []) == 2

        # 1. Non-trapping memory.grow failure: returns clean guest domain error and KEEPS the warm slot.
        with pytest.raises(as_ex.UDFError, match="memory.grow failed"):
            client.apply(key, "mem_mod", "grow_memory_pages", [256])
        assert client.apply(key, "mem_mod", "bump_slot_counter", []) == 3

        # 2. Host scratch allocation failure (kAllocationFailed):
        # First consume ~2.5 MiB (40 pages) of the 4 MiB linear-memory cap, then pass a 2.0 MiB
        # argument payload (< 4 MiB kMaxWireBytes so wire encoding succeeds, > remaining linear
        # memory so guest `alloc()` returns nullptr). Host fails with kAllocationFailed and EVICTS the slot.
        prev_pages = client.apply(key, "mem_mod", "grow_memory_pages", [40])
        assert prev_pages >= 1
        with pytest.raises(as_ex.UDFError, match="guest alloc.*returned null pointer"):
            client.apply(key, "mem_mod", "echo", ["x" * (2_000_000)])
        assert client.apply(key, "mem_mod", "bump_slot_counter", []) == 1
        assert client.apply(key, "mem_mod", "bump_slot_counter", []) == 2

        # 3. Guest allocator abort/trap (std::vector exceeding 4 MiB slot_memory_limit):
        # Aborts via WASM unreachable trap and EVICTS the warm slot.
        with pytest.raises(as_ex.UDFError, match="entry 'alloc_or_trap' trapped"):
            client.apply(key, "mem_mod", "alloc_or_trap", [8 * 1024 * 1024])
        assert client.apply(key, "mem_mod", "bump_slot_counter", []) == 1
    finally:
        client.close()


def test_data_model_hll_geojson_wire_budget_map_keys_and_from_iudf(
    asd_factory: Any, wasm_artifacts: dict[str, bytes]
) -> None:
    node: AsdNode = asd_factory(service_threads=4)
    assert node.udf_put("edge_mod.wasm", wasm_artifacts["integration"], "WASM") == "ok"

    client = node.connect_client()
    try:
        key = ("test", "edge_set", "k1")

        # 1. HLL structural validation & real HLL bin round-trip.
        client.operate(key, [hll_operations.hll_add("hll_src", ["alice", "bob", "charlie"], 4)])
        _, _, hll_res = client.operate(key, [hll_operations.hll_get_count("hll_src")])
        orig_count = hll_res["hll_src"]
        assert orig_count == 3

        client.apply(key, "edge_mod", "copy_bin_roundtrip", ["hll_src", "hll_dst"])
        _, _, hll_dst_res = client.operate(key, [hll_operations.hll_get_count("hll_dst")])
        assert hll_dst_res["hll_dst"] == orig_count

        with pytest.raises(as_ex.UDFError):
            client.apply(key, "edge_mod", "set_invalid_hll", ["hll_bad"])
        _, _, bins_hll = client.get(key)
        assert "hll_bad" not in bins_hll

        # 2. GeoJSON structural validation & round-trip.
        valid_json = '{"type":"Point","coordinates":[-73.9857,40.7484]}'
        geo_val = client.apply(key, "edge_mod", "set_valid_geojson", ["geo_ok", valid_json])
        assert isinstance(geo_val, aerospike.GeoJSON)
        assert geo_val.unwrap()["type"] == "Point"

        with pytest.raises(as_ex.UDFError):
            client.apply(key, "edge_mod", "set_invalid_geojson", ["geo_bad"])
        _, _, bins_geo = client.get(key)
        assert "geo_bad" not in bins_geo

        # 3. Map key constraints (unsupported key type, duplicate key, embedded NUL key).
        with pytest.raises(as_ex.UDFError, match="unsupported Aerospike map key type"):
            client.apply(key, "edge_mod", "return_invalid_map_key", [])
        with pytest.raises(as_ex.UDFError, match="duplicate key in Aerospike map"):
            client.apply(key, "edge_mod", "return_duplicate_map_key", [])
        with pytest.raises(as_ex.UDFError, match="embedded NUL bytes"):
            client.apply(key, "edge_mod", "return_nul_map_key", [])

        # 4. Wire-budget enforcement (4 MiB frame cap) on BOTH guest-return and host-input conversion.
        ok_large = client.apply(key, "edge_mod", "return_large_string", [512 * 1024])
        assert len(ok_large) == 512 * 1024

        with pytest.raises(as_ex.UDFError, match="wire byte size limit exceeded"):
            client.apply(key, "edge_mod", "return_large_string", [4 * 1024 * 1024])

        # Host C-adapter input wire-budget: near-boundary string succeeds; >4 MiB string is rejected.
        near_limit_in = "z" * (3_900_000)
        assert len(client.apply(key, "edge_mod", "echo", [near_limit_in])) == len(near_limit_in)

        with pytest.raises(as_ex.UDFError, match="failed to convert UDF argument list for WASM"):
            client.apply(key, "edge_mod", "echo", ["z" * (4 * 1024 * 1024)])

        # 4b. Multi-bin write & UDF_UPDATE_LIMIT (too_many_bins) guard.
        bins_key = ("test", "edge_set", "many_bins")
        assert client.apply(bins_key, "edge_mod", "write_many_bins", ["b", 12]) == 12
        _, _, multi_bins = client.get(bins_key)
        assert len(multi_bins) == 12 and multi_bins["b_11"] == 11

        overflow_key = ("test", "edge_set", "too_many_bins")
        with pytest.raises(as_ex.UDFError, match="set_bin:.*too large"):
            client.apply(overflow_key, "edge_mod", "write_many_bins", ["x", 1030])
        assert client.exists(overflow_key)[1] is None

        # 5. Background scan (FROM_IUDF): exercises read-only shared argument conversion
        # (lazy-length as_string and as_geojson with len == SIZE_MAX) and FROM_IUDF set_ttl guard.
        bg_keys = [("test", "bg_set", f"bg_{i}") for i in range(12)]
        for i, bg_key in enumerate(bg_keys):
            client.put(bg_key, {"msg": f"rec{i}_", "n": i})

        scan_str_id = client.scan_apply("test", "bg_set", "edge_mod", "bg_append_bin", ["msg", "wasm_bg"])
        _wait_scan_job(client, scan_str_id)
        for i, bg_key in enumerate(bg_keys):
            _, _, bg_bins = client.get(bg_key)
            assert bg_bins["msg"] == f"rec{i}_wasm_bg"

        bg_geo = aerospike.GeoJSON({"type": "Point", "coordinates": [10.0, 20.0]})
        scan_geo_id = client.scan_apply("test", "bg_set", "edge_mod", "bg_geojson_arg", ["geo", bg_geo])
        _wait_scan_job(client, scan_geo_id)
        for bg_key in bg_keys:
            _, _, bg_bins = client.get(bg_key)
            assert isinstance(bg_bins["geo"], aerospike.GeoJSON)
            assert bg_bins["geo"].unwrap() == bg_geo.unwrap()

        # FROM_IUDF set_ttl guard: op_rec_set_ttl must refuse background UDF TTL mutation on all records.
        before_ttls = [client.get(k)[1]["ttl"] for k in bg_keys]
        log_off_ttl = len(node.read_log())
        lang_errors_before = _ns_stat(node, "udf_sub_lang_error")

        scan_ttl_id = client.scan_apply("test", "bg_set", "edge_mod", "set_ttl", [7200])
        _wait_scan_job(client, scan_ttl_id)

        after_ttls = [client.get(k)[1]["ttl"] for k in bg_keys]
        assert after_ttls == before_ttls
        assert _ns_stat(node, "udf_sub_lang_error") == lang_errors_before + len(bg_keys)
        new_ttl_log = node.read_log()[log_off_ttl:]
        assert "set_ttl: unsupported host operation" in new_ttl_log
    finally:
        client.close()
