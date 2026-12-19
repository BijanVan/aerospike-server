"""Minimal spec-compliant WebAssembly binary generator for mod-wasm integration tests."""

from __future__ import annotations

import struct


def _uleb128(value: int) -> bytes:
    assert value >= 0
    out = bytearray()
    while True:
        byte = value & 0x7F
        value >>= 7
        if value != 0:
            byte |= 0x80
        out.append(byte)
        if value == 0:
            break
    return bytes(out)


def _sleb128(value: int) -> bytes:
    out = bytearray()
    while True:
        byte = value & 0x7F
        value >>= 7
        sign_bit = byte & 0x40
        if (value == 0 and sign_bit == 0) or (value == -1 and sign_bit != 0):
            out.append(byte)
            break
        out.append(byte | 0x80)
    return bytes(out)


def _vec(items: list[bytes]) -> bytes:
    return _uleb128(len(items)) + b"".join(items)


def _name(text: str) -> bytes:
    raw = text.encode("utf-8")
    return _uleb128(len(raw)) + raw


def _section(section_id: int, payload: bytes) -> bytes:
    return bytes([section_id]) + _uleb128(len(payload)) + payload


def _func_body(locals_decl: bytes, instrs: bytes) -> bytes:
    body = locals_decl + instrs + b"\x0b"  # end
    return _uleb128(len(body)) + body


def build_minimal_reactor(
    *,
    initial_pages: int = 1,
    return_value: int = 1,
    abi_version: int = 1,
    extra_dummy_funcs: int = 0,
    infinite_init: bool = False,
) -> bytes:
    """Build a valid wasm32 mod-wasm reactor binary without external tools.

    Exports:
      - memory (initial_pages * 64 KiB)
      - abi_version() -> i32
      - alloc(i32, i32) -> i32
      - dealloc(i32) -> ()
      - version(i32, i32) -> i32 (writes wire-encoded Int64 return_value via host.result_set)
      - optionally _initialize() -> () with an infinite loop when infinite_init=True
    """
    # Wire encoding for Value::Int64(return_value): tag=1 (1 byte) + little-endian int64 (8 bytes).
    wire_payload = bytes([1]) + struct.pack("<q", return_value)
    data_offset = 64
    scratch_offset = 1024

    # Type section (id=1):
    #   0: (i32, i32) -> i32   [host.result_set, alloc, version]
    #   1: () -> i32           [abi_version]
    #   2: (i32) -> ()         [dealloc]
    #   3: () -> ()            [_initialize]
    #   4: (i32) -> i32        [dummy compute functions]
    t_ii_i = b"\x60\x02\x7f\x7f\x01\x7f"
    t_v_i = b"\x60\x00\x01\x7f"
    t_i_v = b"\x60\x01\x7f\x00"
    t_v_v = b"\x60\x00\x00"
    t_i_i = b"\x60\x01\x7f\x01\x7f"
    types = [t_ii_i, t_v_i, t_i_v, t_v_v, t_i_i]
    type_sec = _section(1, _vec(types))

    # Import section (id=2):
    #   func 0: host.result_set : type 0 ((i32, i32) -> i32)
    imp_result_set = _name("host") + _name("result_set") + b"\x00" + _uleb128(0)
    import_sec = _section(2, _vec([imp_result_set]))

    # Function section (id=3): defined functions start at index 1.
    #   func 1: abi_version   (type 1)
    #   func 2: alloc         (type 0)
    #   func 3: dealloc       (type 2)
    #   func 4: version       (type 0)
    #   func 5: _initialize   (type 3)
    #   optional dummy funcs: (type 4)
    func_types: list[bytes] = [_uleb128(1), _uleb128(0), _uleb128(2), _uleb128(0), _uleb128(3)]
    first_dummy_idx = 1 + len(func_types)
    for _ in range(extra_dummy_funcs):
        func_types.append(_uleb128(4))
    func_sec = _section(3, _vec(func_types))

    # Memory section (id=5): min = initial_pages, no max.
    mem_sec = _section(5, _vec([b"\x00" + _uleb128(initial_pages)]))

    # Export section (id=7):
    exports = [
        _name("memory") + b"\x02" + _uleb128(0),
        _name("abi_version") + b"\x00" + _uleb128(1),
        _name("alloc") + b"\x00" + _uleb128(2),
        _name("dealloc") + b"\x00" + _uleb128(3),
        _name("version") + b"\x00" + _uleb128(4),
        _name("_initialize") + b"\x00" + _uleb128(5),
    ]
    export_sec = _section(7, _vec(exports))

    # Code section (id=10):
    # func 1: abi_version -> i32.const abi_version
    body_abi = _func_body(b"\x00", b"\x41" + _sleb128(abi_version))

    # func 2: alloc(size, align) -> if (scratch_offset + size <= memory.size * 65536) return scratch_offset else 0
    # local.get 0; i32.const scratch_offset; i32.add; memory.size 0; i32.const 16; i32.shl; i32.le_u;
    # if (i32) i32.const scratch_offset else i32.const 0 end
    alloc_instrs = (
        b"\x20\x00"
        + b"\x41" + _sleb128(scratch_offset)
        + b"\x6a"  # i32.add
        + b"\x3f\x00"  # memory.size 0
        + b"\x41" + _sleb128(16)
        + b"\x74"  # i32.shl
        + b"\x4d"  # i32.le_u
        + b"\x04\x7f"  # if -> i32
        + b"\x41" + _sleb128(scratch_offset)
        + b"\x05"  # else
        + b"\x41\x00"
        + b"\x0b"  # end if
    )
    body_alloc = _func_body(b"\x00", alloc_instrs)

    # func 3: dealloc(ptr) -> nop
    body_dealloc = _func_body(b"\x00", b"")

    # func 4: version(ptr, len) -> call host.result_set(data_offset, len(wire_payload)); drop; i32.const 0
    version_instrs = (
        b"\x41" + _sleb128(data_offset)
        + b"\x41" + _sleb128(len(wire_payload))
        + b"\x10" + _uleb128(0)  # call func 0 (host.result_set)
        + b"\x1a"  # drop
        + b"\x41\x00"  # i32.const 0 (PluginStatus::kOk)
    )
    body_version = _func_body(b"\x00", version_instrs)

    # func 5: _initialize -> infinite loop when requested, otherwise nop
    body_init = _func_body(b"\x00", b"\x03\x40\x0c\x00\x0b" if infinite_init else b"")

    bodies = [body_abi, body_alloc, body_dealloc, body_version, body_init]

    if extra_dummy_funcs > 0:
        # Give each dummy function a distinct non-trivial arithmetic + branch body so
        # Cranelift compilation takes measurable wall-clock time without blowing module size.
        for i in range(extra_dummy_funcs):
            instrs = bytearray()
            instrs += b"\x20\x00"  # local.get 0
            for step in range(24):
                c = ((i + 1) * 31 + step * 17) & 0x7FFF
                instrs += b"\x41" + _sleb128(c) + b"\x6a"  # i32.add
                instrs += b"\x41" + _sleb128((step % 7) + 1) + b"\x77"  # i32.rotl
                instrs += b"\x41" + _sleb128(c ^ 0x5A5A) + b"\x73"  # i32.xor
            if i > 0 and (i % 16) == 0:
                instrs += b"\x10" + _uleb128(first_dummy_idx + i - 1)
            bodies.append(_func_body(b"\x00", bytes(instrs)))

    code_sec = _section(10, _vec(bodies))

    # Data section (id=11): active segment at memory 0, offset data_offset.
    data_seg = (
        b"\x00"  # active, memidx 0
        + b"\x41" + _sleb128(data_offset) + b"\x0b"  # offset expr
        + _uleb128(len(wire_payload))
        + wire_payload
    )
    data_sec = _section(11, _vec([data_seg]))

    return b"\x00asm\x01\x00\x00\x00" + type_sec + import_sec + func_sec + mem_sec + export_sec + code_sec + data_sec
