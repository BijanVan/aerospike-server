"""Phase 4B live end-to-end tests driving the forked aerospike-client-c against forked asd."""

from __future__ import annotations

import platform
import subprocess
from pathlib import Path
from typing import Any

import pytest

from asd_harness import GUEST_BIN_DIR, REPO_ROOT, AsdNode

CLIENT_C_ROOT = REPO_ROOT.parent / "aerospike-client-c"
CLIENT_PLATFORM = f"{platform.system()}-{platform.machine()}"
WASM_E2E_BIN = CLIENT_C_ROOT / "target" / CLIENT_PLATFORM / "test" / "wasm_e2e_test"
STREAM_WASM = GUEST_BIN_DIR / "stream_udf_guest.wasm"
RECORD_WASM = GUEST_BIN_DIR / "record_udf_guest.wasm"


def _require_client_c_e2e_binary() -> Path:
    if not WASM_E2E_BIN.is_file():
        pytest.skip(f"aerospike-client-c wasm_e2e_test not built at {WASM_E2E_BIN}")
    return WASM_E2E_BIN


def test_c_client_native_wasm_udf_and_dual_scope_stream_single_node(asd_factory: Any) -> None:
    binary = _require_client_c_e2e_binary()
    node: AsdNode = asd_factory()

    proc = subprocess.run(
        [
            str(binary),
            "--host",
            "127.0.0.1",
            "--port",
            str(node.cfg.service_port),
            "--stream-wasm",
            str(STREAM_WASM),
            "--record-wasm",
            str(RECORD_WASM),
        ],
        capture_output=True,
        text=True,
        timeout=60,
        check=False,
    )
    assert proc.returncode == 0, f"wasm_e2e_test failed:\nSTDOUT:\n{proc.stdout}\nSTDERR:\n{proc.stderr}"
    assert "ALL CHECKS PASSED" in proc.stdout


def test_c_client_native_wasm_udf_and_dual_scope_stream_cluster(asd_cluster_factory: Any) -> None:
    binary = _require_client_c_e2e_binary()
    node1, _node2 = asd_cluster_factory([{}, {}])

    proc = subprocess.run(
        [
            str(binary),
            "--host",
            "127.0.0.1",
            "--port",
            str(node1.cfg.service_port),
            "--stream-wasm",
            str(STREAM_WASM),
            "--record-wasm",
            str(RECORD_WASM),
            "--cluster",
        ],
        capture_output=True,
        text=True,
        timeout=90,
        check=False,
    )
    assert proc.returncode == 0, f"wasm_e2e_test --cluster failed:\nSTDOUT:\n{proc.stdout}\nSTDERR:\n{proc.stderr}"
    assert "ALL CHECKS PASSED" in proc.stdout
