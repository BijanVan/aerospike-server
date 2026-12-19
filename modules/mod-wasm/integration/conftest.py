"""Pytest fixtures for live `asd` mod-wasm integration tests."""

from __future__ import annotations

from collections.abc import Callable, Generator
from pathlib import Path
from typing import Any

import pytest

from asd_harness import (
    ASD_BINARY,
    GUEST_BIN_DIR,
    AsdConfig,
    AsdNode,
    alloc_free_ports,
    wait_cluster_stable,
)


@pytest.fixture(scope="session")
def wasm_artifacts() -> dict[str, bytes]:
    assert ASD_BINARY.is_file(), f"asd binary not built at {ASD_BINARY}"
    names = {
        "integration": GUEST_BIN_DIR / "integration_udf_guest.wasm",
        "record": GUEST_BIN_DIR / "record_udf_guest.wasm",
        "stream": GUEST_BIN_DIR / "stream_udf_guest.wasm",
        "v1": GUEST_BIN_DIR / "version_udf_v1.wasm",
        "v2": GUEST_BIN_DIR / "version_udf_v2.wasm",
    }
    artifacts: dict[str, bytes] = {}
    for key, path in names.items():
        assert path.is_file(), f"missing compiled guest wasm artifact: {path}"
        artifacts[key] = path.read_bytes()
    return artifacts


@pytest.fixture()
def asd_factory(tmp_path: Path) -> Generator[Callable[..., AsdNode], None, None]:
    """Create isolated single-node `asd` instances cleaned up automatically after each test."""
    nodes: list[AsdNode] = []
    counter = 0

    def _create(*, start: bool = True, **overrides: Any) -> AsdNode:
        nonlocal counter
        counter += 1
        ports = alloc_free_ports(4)
        work_dir = overrides.pop("work_dir", tmp_path / f"node_{counter}")
        cfg = AsdConfig(
            work_dir=work_dir,
            service_port=ports[0],
            fabric_port=ports[1],
            heartbeat_port=ports[2],
            info_port=ports[3],
            node_id=overrides.pop("node_id", f"A{counter}"),
            **overrides,
        )
        node = AsdNode(cfg)
        nodes.append(node)
        if start:
            node.start()
        return node

    try:
        yield _create
    finally:
        for node in reversed(nodes):
            node.stop()


@pytest.fixture()
def asd_cluster_factory(tmp_path: Path) -> Generator[Callable[..., list[AsdNode]], None, None]:
    """Create isolated 2-node mesh `asd` clusters with optional per-node config overrides."""
    all_nodes: list[AsdNode] = []
    cluster_idx = 0

    def _create(
        node_overrides: list[dict[str, Any]] | None = None,
        *,
        wait_stable: bool = True,
    ) -> list[AsdNode]:
        nonlocal cluster_idx
        cluster_idx += 1
        overrides_list = node_overrides or [{}, {}]
        count = len(overrides_list)
        ports = alloc_free_ports(4 * count)
        hb_ports = [ports[4 * i + 2] for i in range(count)]
        cluster_name = f"wasmcl{cluster_idx}"

        cluster: list[AsdNode] = []
        for i, ov in enumerate(overrides_list):
            ov_copy = dict(ov)
            peers = [("127.0.0.1", hb_ports[j]) for j in range(count) if j != i]
            cfg = AsdConfig(
                work_dir=ov_copy.pop("work_dir", tmp_path / f"c{cluster_idx}_n{i + 1}"),
                service_port=ports[4 * i],
                fabric_port=ports[4 * i + 1],
                heartbeat_port=ports[4 * i + 2],
                info_port=ports[4 * i + 3],
                node_id=ov_copy.pop("node_id", f"C{cluster_idx:X}0{i + 1:X}"),
                mesh_peers=peers,
                cluster_name=cluster_name,
                **ov_copy,
            )
            node = AsdNode(cfg)
            cluster.append(node)
            all_nodes.append(node)

        for node in cluster:
            node.start(wait_ready=False)
        for node in cluster:
            node.wait_ready(timeout=25.0)
        if wait_stable:
            wait_cluster_stable(cluster, timeout=25.0)
        return cluster

    try:
        yield _create
    finally:
        for node in reversed(all_nodes):
            node.stop()
