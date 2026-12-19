"""Live Aerospike Server (`asd`) process harness and wire/info protocol helpers."""

from __future__ import annotations

import base64
from dataclasses import dataclass, field
import hashlib
import json
import os
from pathlib import Path
import platform
import signal
import socket
import struct
import subprocess
import time
from typing import Any

import aerospike


REPO_ROOT = Path(__file__).resolve().parents[3]
_DEFAULT_PLATFORM = f"{platform.system()}-{platform.machine()}"
ASD_BINARY = Path(os.environ.get("ASD_BINARY", str(REPO_ROOT / "target" / _DEFAULT_PLATFORM / "bin" / "asd")))
GUEST_BIN_DIR = REPO_ROOT / "modules" / "mod-wasm" / "build" / "default" / "guest" / "bin"


def alloc_free_ports(count: int) -> list[int]:
    """Allocate `count` distinct ephemeral localhost TCP ports."""
    sockets: list[socket.socket] = []
    ports: list[int] = []
    try:
        for _ in range(count):
            sock = socket.socket(socket.AF_INET, socket.SOCK_STREAM)
            sock.bind(("127.0.0.1", 0))
            ports.append(sock.getsockname()[1])
            sockets.append(sock)
    finally:
        for sock in sockets:
            sock.close()
    return ports


def sha256_hex(data: bytes) -> str:
    return hashlib.sha256(data).hexdigest()


def raw_info(host: str, port: int, command: str, timeout: float = 15.0) -> str:
    """Execute a single Aerospike info protocol command directly over TCP."""
    payload = (command + "\n").encode("utf-8")
    # Aerospike proto header: version=2 (8b) | type=1 INFO (8b) | length (48b)
    header = struct.pack("!Q", (2 << 56) | (1 << 48) | len(payload))
    with socket.create_connection((host, port), timeout=timeout) as sock:
        sock.settimeout(timeout)
        sock.sendall(header + payload)
        resp_hdr = _recv_exact(sock, 8)
        raw_word = struct.unpack("!Q", resp_hdr)[0]
        resp_len = raw_word & ((1 << 48) - 1)
        resp_body = _recv_exact(sock, resp_len).decode("utf-8", errors="replace")

    # Response format: "<command>\t<value>\n"
    line = resp_body.rstrip("\r\n")
    if "\t" in line:
        return line.split("\t", 1)[1]
    return line


def _recv_exact(sock: socket.socket, nbytes: int) -> bytes:
    buf = bytearray()
    while len(buf) < nbytes:
        chunk = sock.recv(nbytes - len(buf))
        if not chunk:
            raise ConnectionError(f"short read from asd info socket ({len(buf)}/{nbytes} bytes)")
        buf.extend(chunk)
    return bytes(buf)


def parse_wasm_modules(resp: str) -> dict[str, dict[str, str]]:
    """Parse `wasm-modules` info output into `{name: {field: value}}`."""
    modules: dict[str, dict[str, str]] = {}
    text = resp.strip()
    if not text:
        return modules
    for entry in text.split(";"):
        entry = entry.strip()
        if not entry:
            continue
        fields: dict[str, str] = {}
        for kv in entry.split(","):
            if "=" in kv:
                k, v = kv.split("=", 1)
                fields[k.strip()] = v.strip()
        if "name" in fields:
            modules[fields["name"]] = fields
    return modules


def parse_udf_list(resp: str) -> dict[str, dict[str, str]]:
    """Parse `udf-list` info output into `{filename: {hash, type}}`."""
    items: dict[str, dict[str, str]] = {}
    text = resp.strip()
    if not text:
        return items
    for entry in text.split(";"):
        entry = entry.strip()
        if not entry:
            continue
        fields: dict[str, str] = {}
        for kv in entry.split(","):
            if "=" in kv:
                k, v = kv.split("=", 1)
                fields[k.strip()] = v.strip()
        if "filename" in fields:
            items[fields["filename"]] = fields
    return items


def parse_kv_semicolon(resp: str) -> dict[str, str]:
    out: dict[str, str] = {}
    for part in resp.strip().split(";"):
        part = part.strip()
        if "=" in part:
            k, v = part.split("=", 1)
            out[k.strip()] = v.strip()
    return out


def make_udf_smd_item(
    filename: str,
    content_bytes: bytes,
    udf_type: str = "WASM",
    *,
    generation: int = 1,
    timestamp: int = 1_700_000_000_000,
) -> dict[str, Any]:
    encoded = base64.b64encode(content_bytes).decode("ascii")
    value_json = json.dumps({"content64": encoded, "type": udf_type, "name": filename}, separators=(",", ":"))
    return {"key": filename, "value": value_json, "generation": generation, "timestamp": timestamp}


def write_udf_smd(work_dir: Path, items: list[dict[str, Any]]) -> Path:
    smd_dir = work_dir / "smd"
    smd_dir.mkdir(parents=True, exist_ok=True)
    smd_path = smd_dir / "UDF.smd"
    payload: list[Any] = [[0, max(1, len(items))]] + items
    smd_path.write_text(json.dumps(payload), encoding="utf-8")
    return smd_path


@dataclass
class AsdConfig:
    work_dir: Path
    service_port: int
    fabric_port: int
    heartbeat_port: int
    info_port: int
    node_id: str = "A1"
    service_threads: int = 2
    allow_unsafe_lua: bool = False
    max_module_bytes: int = 16 * 1024 * 1024
    slot_memory_limit: int = 64 * 1024 * 1024
    memory_budget: int = 0
    max_modules: int = 64
    tick_ms: int = 1
    nsup_period: int = 120
    default_ttl: int = 0
    heartbeat_timeout: int = 10
    mesh_peers: list[tuple[str, int]] = field(default_factory=list)
    cluster_name: str = "wasmtest"


class AsdNode:
    """Manages a single live `asd` process with isolated work-directory and ports."""

    def __init__(self, cfg: AsdConfig) -> None:
        self.cfg = cfg
        self.proc: subprocess.Popen[bytes] | None = None
        self.log_path = cfg.work_dir / "asd.log"
        self.conf_path = cfg.work_dir / "aerospike.conf"
        self.udf_dir = cfg.work_dir / "usr" / "udf" / "lua"
        self._log_file: Any = None

    def _render_config(self) -> str:
        mesh_lines = "\n".join(
            f"        mesh-seed-address-port {host} {port}" for host, port in self.cfg.mesh_peers
        )
        return f"""service {{
    cluster-name {self.cfg.cluster_name}
    node-id {self.cfg.node_id}
    work-directory {self.cfg.work_dir}
    service-threads {self.cfg.service_threads}
    proto-fd-max 1024
}}

logging {{
    console {{
        context any info
        context wasm debug
        context udf info
        context smd info
    }}
}}

mod-lua {{
    user-path {self.udf_dir}
    allow-unsafe-lua {"true" if self.cfg.allow_unsafe_lua else "false"}
}}

mod-wasm {{
    max-module-bytes {self.cfg.max_module_bytes}
    slot-memory-limit {self.cfg.slot_memory_limit}
    memory-budget {self.cfg.memory_budget}
    max-modules {self.cfg.max_modules}
    tick {self.cfg.tick_ms}
}}

network {{
    service {{
        address 127.0.0.1
        access-address 127.0.0.1
        port {self.cfg.service_port}
    }}
    heartbeat {{
        mode mesh
        address 127.0.0.1
        port {self.cfg.heartbeat_port}
{mesh_lines}
        interval 150
        timeout {self.cfg.heartbeat_timeout}
    }}
    fabric {{
        address 127.0.0.1
        port {self.cfg.fabric_port}
    }}
    info {{
        address 127.0.0.1
        port {self.cfg.info_port}
    }}
}}

namespace test {{
    replication-factor {2 if self.cfg.mesh_peers else 1}
    nsup-period {self.cfg.nsup_period}
    default-ttl {self.cfg.default_ttl}
    storage-engine memory {{
        data-size 512M
    }}
}}
"""

    def start(self, *, wait_ready: bool = True, timeout: float = 20.0) -> None:
        if self.proc is not None and self.proc.poll() is None:
            return
        self.cfg.work_dir.mkdir(parents=True, exist_ok=True)
        self.udf_dir.mkdir(parents=True, exist_ok=True)
        (self.cfg.work_dir / "smd").mkdir(parents=True, exist_ok=True)
        self.conf_path.write_text(self._render_config(), encoding="utf-8")

        self._log_file = open(self.log_path, "ab")
        self.proc = subprocess.Popen(
            [str(ASD_BINARY), "--config-file", str(self.conf_path), "--foreground"],
            stdout=self._log_file,
            stderr=subprocess.STDOUT,
        )
        if wait_ready:
            self.wait_ready(timeout=timeout)

    def wait_ready(self, timeout: float = 20.0) -> None:
        deadline = time.monotonic() + timeout
        last_err: Exception | None = None
        while time.monotonic() < deadline:
            if self.proc is not None and self.proc.poll() is not None:
                raise RuntimeError(
                    f"asd exited prematurely with code {self.proc.returncode}.\nLog:\n{self.read_log()}"
                )
            try:
                if self.info("status", timeout=2.0) == "ok":
                    pgen = int(self.info("partition-generation", timeout=2.0))
                    if pgen >= 0:
                        return
            except Exception as exc:
                last_err = exc
            time.sleep(0.05)
        raise TimeoutError(f"asd did not become ready within {timeout}s (last error: {last_err})\n{self.read_log()}")

    def stop(self, timeout: float = 10.0) -> None:
        if self.proc is None:
            return
        try:
            if self.proc.poll() is None:
                # Resume first in case a test SIGSTOP'd the node.
                try:
                    os.kill(self.proc.pid, signal.SIGCONT)
                except ProcessLookupError:
                    pass
                self.proc.terminate()
                try:
                    self.proc.wait(timeout=timeout)
                except subprocess.TimeoutExpired:
                    self.proc.kill()
                    self.proc.wait(timeout=5.0)
        finally:
            self.proc = None
            if self._log_file is not None:
                self._log_file.close()
                self._log_file = None

    def restart(self, timeout: float = 20.0) -> None:
        self.stop()
        self.start(wait_ready=True, timeout=timeout)

    def sigstop(self) -> None:
        assert self.proc is not None
        os.kill(self.proc.pid, signal.SIGSTOP)

    def sigcont(self) -> None:
        assert self.proc is not None
        os.kill(self.proc.pid, signal.SIGCONT)

    def read_log(self) -> str:
        if not self.log_path.exists():
            return ""
        return self.log_path.read_text(encoding="utf-8", errors="replace")

    def info(self, command: str, timeout: float = 15.0) -> str:
        return raw_info("127.0.0.1", self.cfg.service_port, command, timeout=timeout)

    def wasm_modules(self) -> dict[str, dict[str, str]]:
        return parse_wasm_modules(self.info("wasm-modules"))

    def udf_list(self) -> dict[str, dict[str, str]]:
        return parse_udf_list(self.info("udf-list"))

    def udf_put(
        self,
        filename: str,
        content_bytes: bytes,
        udf_type: str | None = "WASM",
        *,
        timeout: float = 15.0,
    ) -> str:
        b64 = base64.b64encode(content_bytes).decode("ascii")
        cmd = f"udf-put:filename={filename};content-len={len(b64)};"
        if udf_type is not None:
            cmd += f"udf-type={udf_type};"
        cmd += f"content={b64};"
        return self.info(cmd, timeout=timeout)

    def udf_remove(self, filename: str, *, timeout: float = 15.0) -> str:
        return self.info(f"udf-remove:filename={filename};", timeout=timeout)

    def udf_clear_cache(self, *, timeout: float = 15.0) -> str:
        return self.info("udf-clear-cache:", timeout=timeout)

    def connect_client(
        self,
        *,
        total_timeout_ms: int = 5000,
        key_policy: int = aerospike.POLICY_KEY_SEND,
    ) -> aerospike.Client:
        client_cfg = {
            "hosts": [("127.0.0.1", self.cfg.service_port)],
            "cluster_name": self.cfg.cluster_name,
            "policies": {
                "total_timeout": total_timeout_ms,
                "socket_timeout": total_timeout_ms,
                "max_retries": 0,
                "key": key_policy,
            },
        }
        return aerospike.client(client_cfg).connect()

    def __enter__(self) -> AsdNode:
        self.start()
        return self

    def __exit__(self, *_: object) -> None:
        self.stop()


def wait_cluster_stable(nodes: list[AsdNode], timeout: float = 20.0) -> None:
    """Wait until all nodes agree on cluster-stable cluster_key and have zero pending migrations."""
    expected = len(nodes)
    deadline = time.monotonic() + timeout
    while time.monotonic() < deadline:
        ready = True
        cluster_keys: set[str] = set()
        for node in nodes:
            try:
                key_resp = node.info(f"cluster-stable:size={expected}", timeout=2.0).strip()
                if not key_resp or key_resp.upper().startswith("ERROR"):
                    ready = False
                    break
                cluster_keys.add(key_resp)

                ns_stats = parse_kv_semicolon(node.info("namespace/test", timeout=2.0))
                if (
                    "migrate_tx_partitions_remaining" not in ns_stats
                    or "migrate_rx_partitions_remaining" not in ns_stats
                ):
                    ready = False
                    break
                if (
                    int(ns_stats["migrate_tx_partitions_remaining"]) != 0
                    or int(ns_stats["migrate_rx_partitions_remaining"]) != 0
                ):
                    ready = False
                    break
            except Exception:
                ready = False
                break
        if ready and len(cluster_keys) == 1:
            return
        time.sleep(0.1)
    logs = "\n---\n".join(f"Node {n.cfg.node_id}:\n{n.read_log()[-1500:]}" for n in nodes)
    raise TimeoutError(f"cluster of {expected} nodes did not stabilize within {timeout}s\n{logs}")


def wait_for_wasm_module_state(
    node: AsdNode,
    stem: str,
    expected_state: str,
    *,
    expected_sha256: str | None = None,
    timeout: float = 10.0,
) -> dict[str, str]:
    """Poll `wasm-modules` on `node` until `stem` reaches `expected_state` (and optional sha256)."""
    deadline = time.monotonic() + timeout
    last: dict[str, dict[str, str]] = {}
    while time.monotonic() < deadline:
        last = node.wasm_modules()
        entry = last.get(stem)
        if entry is not None and entry.get("state") == expected_state:
            if expected_sha256 is None or entry.get("sha256") == expected_sha256:
                return entry
        time.sleep(0.05)
    raise AssertionError(
        f"module '{stem}' on node {node.cfg.node_id} did not reach state={expected_state} "
        f"(sha256={expected_sha256}); last wasm-modules={last}"
    )
