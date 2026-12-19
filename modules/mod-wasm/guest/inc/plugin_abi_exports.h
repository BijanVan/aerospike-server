#pragma once

#include <cstddef>
#include <cstdint>
#include <new>

// Standard ABI exports required by the plugin host for every wasm32-wasip1 UDF reactor.
[[clang::export_name("abi_version")]]
auto AbiVersion() noexcept -> std::int32_t;

[[clang::export_name("alloc")]]
auto Alloc(std::size_t byte_size, std::align_val_t alignment) noexcept -> void*;

[[clang::export_name("dealloc")]]
auto Dealloc(void* ptr) noexcept -> void;
