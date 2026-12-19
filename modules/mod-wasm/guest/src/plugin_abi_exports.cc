#include "plugin_abi_exports.h"

#include <cstddef>
#include <cstdint>
#include <new>

#include "plugin_abi.h"
#include "wasm_abi.h"

auto AbiVersion() noexcept -> std::int32_t { return aerospike::wasm::kPluginAbiVersion; }

auto Alloc(std::size_t byte_size, std::align_val_t alignment) noexcept -> void* {
    return aerospike::wasm::AllocateBytes(byte_size, alignment).value_or(nullptr);
}

auto Dealloc(void* ptr) noexcept -> void { aerospike::wasm::DeallocateBytes(ptr); }
