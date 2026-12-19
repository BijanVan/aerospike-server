#pragma once

#include <cstddef>
#include <cstdint>
#include <new>

// Standard ABI exports required by the plugin host for every wasm32-wasip1 UDF reactor.
// Linked automatically into UDF modules built with `aerospike_add_wasm_udf()`.

// Wasm export `abi_version`: `() -> i32`.
// Returns `kPluginAbiVersion`. Host module validation invokes this after `_initialize` and
// rejects any module returning a mismatched ABI version.
[[clang::export_name("abi_version")]]
auto AbiVersion() noexcept -> std::int32_t;

// Wasm export `alloc`: `(byte_size: i32, alignment: i32) -> i32`.
// Allocates `byte_size` bytes in guest linear memory for host->guest data transfer (e.g., encoded
// argument frames). `alignment` must be a power of two `<= kMaxAllocationAlignment`. Returns
// `nullptr` (0) on `byte_size == 0`, invalid alignment, or allocation failure.
[[clang::export_name("alloc")]]
auto Alloc(std::size_t byte_size, std::align_val_t alignment) noexcept -> void*;

// Wasm export `dealloc`: `(ptr: i32) -> ()`.
// Frees a guest linear-memory pointer previously returned by `alloc` (no-op on `nullptr`).
[[clang::export_name("dealloc")]]
auto Dealloc(void* ptr) noexcept -> void;
