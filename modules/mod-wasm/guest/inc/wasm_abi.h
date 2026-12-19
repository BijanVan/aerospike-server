#pragma once

#include <bit>
#include <cstddef>
#include <cstdint>
#include <expected>
#include <limits>
#include <memory>
#include <new>
#include <span>
#include <string_view>
#include <type_traits>
#include <utility>

namespace aerospike::wasm {

static_assert(sizeof(void*) == sizeof(std::uint32_t), "WASM ABI assumes 32-bit linear memory addresses");
static_assert(sizeof(std::size_t) == sizeof(std::uint32_t), "WASM ABI assumes 32-bit size_t");
static_assert(sizeof(std::uintptr_t) == sizeof(std::uint32_t), "WASM ABI assumes 32-bit uintptr_t");

inline constexpr std::size_t kMaxAllocationAlignment = __STDCPP_DEFAULT_NEW_ALIGNMENT__;
inline constexpr std::uint64_t kWasmPageSizeBytes = 65'536ULL;

template <typename T>
concept WasmElement = std::is_implicit_lifetime_v<T> && std::is_trivially_copyable_v<T> && std::is_standard_layout_v<T> &&
                      !std::is_pointer_v<T> && !std::is_const_v<T> && !std::is_volatile_v<T> && (alignof(T) <= kMaxAllocationAlignment);

enum class AbiError : std::uint8_t {
    kNullPointer,
    kMisalignedPointer,
    kSizeOverflow,
    kOutOfBounds,
    kInvalidAlignment,
    kAllocationFailed,
};

struct RawSlice {
    std::uint32_t ptr = 0;
    std::uint32_t count = 0;
};

[[nodiscard]] constexpr auto PackSlice(RawSlice slice) noexcept -> std::uint64_t {
    constexpr std::uint32_t shift_bits = 32U;
    return (static_cast<std::uint64_t>(slice.count) << shift_bits) | static_cast<std::uint64_t>(slice.ptr);
}

[[nodiscard]] constexpr auto UnpackSlice(std::uint64_t packed) noexcept -> RawSlice {
    constexpr std::uint32_t shift_bits = 32U;
    constexpr std::uint64_t low_mask = 0xFFFF'FFFFULL;
    return RawSlice{
        .ptr = static_cast<std::uint32_t>(packed & low_mask),
        .count = static_cast<std::uint32_t>(packed >> shift_bits),
    };
}

[[nodiscard]] auto ToString(AbiError error) noexcept -> std::string_view;
[[nodiscard]] auto LinearMemorySizeBytes() noexcept -> std::uint64_t;
[[nodiscard]] auto AllocateBytes(std::size_t byte_size, std::align_val_t alignment) noexcept -> std::expected<void*, AbiError>;
auto DeallocateBytes(void* ptr) noexcept -> void;
[[nodiscard]] auto BuffersOverlap(std::span<const std::byte> lhs, std::span<const std::byte> rhs) noexcept -> bool;

template <typename T>
    requires WasmElement<std::remove_const_t<T>>
[[nodiscard]] auto MakeSpan(T* data, std::size_t count) noexcept -> std::expected<std::span<T>, AbiError> {
    if (count == 0) {
        return std::span<T>{};
    }
    if (data == nullptr) {
        return std::unexpected(AbiError::kNullPointer);
    }

    const auto address = std::bit_cast<std::uintptr_t>(static_cast<const void*>(data));
    if ((address % alignof(T)) != 0U) {
        return std::unexpected(AbiError::kMisalignedPointer);
    }

    constexpr std::size_t max_count = std::numeric_limits<std::size_t>::max() / sizeof(T);
    if (count > max_count) {
        return std::unexpected(AbiError::kSizeOverflow);
    }

    const std::size_t byte_size = count * sizeof(T);
    if (std::numeric_limits<std::uintptr_t>::max() - address < byte_size) {
        return std::unexpected(AbiError::kSizeOverflow);
    }

    const std::uint64_t end_offset = static_cast<std::uint64_t>(address) + static_cast<std::uint64_t>(byte_size);
    if (end_offset > LinearMemorySizeBytes()) {
        return std::unexpected(AbiError::kOutOfBounds);
    }

    return std::span<T>{data, count};
}

struct WasmDeleter {
    auto operator()(void* ptr) const noexcept -> void { DeallocateBytes(ptr); }
};

template <WasmElement T>
class WasmBuffer;

template <WasmElement T>
[[nodiscard]] auto AllocateBuffer(std::size_t count) noexcept -> std::expected<WasmBuffer<T>, AbiError>;

template <WasmElement T>
class WasmBuffer {
   public:
    WasmBuffer() noexcept = default;
    ~WasmBuffer() noexcept = default;

    WasmBuffer(const WasmBuffer&) = delete;
    auto operator=(const WasmBuffer&) -> WasmBuffer& = delete;

    WasmBuffer(WasmBuffer&& other) noexcept : storage_(std::move(other.storage_)), count_(std::exchange(other.count_, 0)) {}

    auto operator=(WasmBuffer&& other) noexcept -> WasmBuffer& {
        if (this != &other) {
            storage_ = std::move(other.storage_);
            count_ = std::exchange(other.count_, 0);
        }
        return *this;
    }

    [[nodiscard]] auto Span() noexcept -> std::span<T> { return count_ == 0 ? std::span<T>{} : std::span<T>{storage_.get(), count_}; }

    [[nodiscard]] auto Span() const noexcept -> std::span<const T> {
        return count_ == 0 ? std::span<const T>{} : std::span<const T>{storage_.get(), count_};
    }

    [[nodiscard]] auto Size() const noexcept -> std::size_t { return count_; }
    [[nodiscard]] auto Empty() const noexcept -> bool { return count_ == 0; }

    [[nodiscard]] auto ReleaseToHost() && noexcept -> RawSlice {
        const std::size_t count = std::exchange(count_, 0);
        const T* raw = storage_.release();
        if (raw == nullptr || count == 0) {
            return RawSlice{.ptr = 0, .count = 0};
        }

        return RawSlice{
            .ptr = static_cast<std::uint32_t>(std::bit_cast<std::uintptr_t>(static_cast<const void*>(raw))),
            .count = static_cast<std::uint32_t>(count),
        };
    }

   private:
    friend auto AllocateBuffer<T>(std::size_t count) noexcept -> std::expected<WasmBuffer<T>, AbiError>;

    WasmBuffer(T* data, std::size_t count) noexcept : storage_(data), count_(count) {}

    std::unique_ptr<T, WasmDeleter> storage_;
    std::size_t count_ = 0;
};

template <WasmElement T>
[[nodiscard]] auto AllocateBuffer(std::size_t count) noexcept -> std::expected<WasmBuffer<T>, AbiError> {
    if (count == 0) {
        return WasmBuffer<T>{};
    }

    constexpr std::size_t max_count = std::numeric_limits<std::size_t>::max() / sizeof(T);
    if (count > max_count) {
        return std::unexpected(AbiError::kSizeOverflow);
    }

    const auto raw = AllocateBytes(count * sizeof(T), std::align_val_t{alignof(T)});
    if (!raw.has_value()) {
        return std::unexpected(raw.error());
    }

    return WasmBuffer<T>{static_cast<T*>(*raw), count};
}

}  // namespace aerospike::wasm
