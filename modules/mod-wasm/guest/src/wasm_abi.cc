#include "wasm_abi.h"

#include <bit>
#include <cstddef>
#include <cstdint>
#include <expected>
#include <functional>
#include <memory>
#include <new>
#include <span>
#include <string_view>

namespace aerospike::wasm {

namespace {

[[nodiscard]] constexpr auto IsSupportedAlignment(std::align_val_t alignment) noexcept -> bool {
    const auto raw = static_cast<std::size_t>(alignment);
    return std::has_single_bit(raw) && raw <= kMaxAllocationAlignment;
}

}  // namespace

auto ToString(AbiError error) noexcept -> std::string_view {
    switch (error) {
        case AbiError::kNullPointer:
            return "null pointer";
        case AbiError::kMisalignedPointer:
            return "misaligned pointer";
        case AbiError::kSizeOverflow:
            return "buffer size overflow";
        case AbiError::kOutOfBounds:
            return "buffer out of linear memory bounds";
        case AbiError::kInvalidAlignment:
            return "invalid alignment";
        case AbiError::kAllocationFailed:
            return "allocation failed";
    }
    return "unknown ABI error";
}

auto LinearMemorySizeBytes() noexcept -> std::uint64_t {
    return static_cast<std::uint64_t>(__builtin_wasm_memory_size(0)) * kWasmPageSizeBytes;
}

auto AllocateBytes(std::size_t byte_size, std::align_val_t alignment) noexcept -> std::expected<void*, AbiError> {
    if (!IsSupportedAlignment(alignment)) {
        return std::unexpected(AbiError::kInvalidAlignment);
    }
    if (byte_size == 0) {
        return nullptr;
    }

    // Standard operator new guarantees alignment up to kMaxAllocationAlignment, enabling unsized operator delete.
    void* ptr = ::operator new(byte_size, std::nothrow);
    if (ptr == nullptr) {
        return std::unexpected(AbiError::kAllocationFailed);
    }
    return ptr;
}

auto DeallocateBytes(void* ptr) noexcept -> void { ::operator delete(ptr); }

auto BuffersOverlap(std::span<const std::byte> lhs, std::span<const std::byte> rhs) noexcept -> bool {
    if (lhs.empty() || rhs.empty()) {
        return false;
    }

    const void* lhs_begin = lhs.data();
    const void* lhs_end = std::to_address(lhs.end());
    const void* rhs_begin = rhs.data();
    const void* rhs_end = std::to_address(rhs.end());

    const std::less<const void*> less{};
    return less(lhs_begin, rhs_end) && less(rhs_begin, lhs_end);
}

}  // namespace aerospike::wasm
