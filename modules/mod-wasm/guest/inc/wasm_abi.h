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

// Low-level 32-bit WebAssembly linear-memory ABI primitives (bounds/alignment validation,
// allocation, and RAII-to-host ownership transfer).
namespace aerospike::wasm {

static_assert(sizeof(void*) == sizeof(std::uint32_t), "WASM ABI assumes 32-bit linear memory addresses");
static_assert(sizeof(std::size_t) == sizeof(std::uint32_t), "WASM ABI assumes 32-bit size_t");
static_assert(sizeof(std::uintptr_t) == sizeof(std::uint32_t), "WASM ABI assumes 32-bit uintptr_t");

// Maximum alignment accepted by `AllocateBytes()`, matching standard unsized `operator delete`.
inline constexpr std::size_t kMaxAllocationAlignment = __STDCPP_DEFAULT_NEW_ALIGNMENT__;
// WebAssembly linear memory page size (64 KiB).
inline constexpr std::uint64_t kWasmPageSizeBytes = 65'536ULL;

// Restricts `WasmBuffer<T>` and linear-memory spans to implicit-lifetime, trivially-copyable,
// standard-layout, cv-unqualified, non-pointer types whose alignment does not exceed
// `kMaxAllocationAlignment`. (`MakeSpan<T>` accepts `const T*` by checking
// `WasmElement<std::remove_const_t<T>>`.)
template <typename T>
concept WasmElement = std::is_implicit_lifetime_v<T> && std::is_trivially_copyable_v<T> && std::is_standard_layout_v<T> &&
                      !std::is_pointer_v<T> && !std::is_const_v<T> && !std::is_volatile_v<T> && (alignof(T) <= kMaxAllocationAlignment);

// Failure codes for linear-memory pointer validation and guest allocation helpers.
enum class AbiError : std::uint8_t {
    kNullPointer,        // Non-zero element count paired with a null pointer.
    kMisalignedPointer,  // Address is not a multiple of `alignof(T)`.
    kSizeOverflow,       // `count * sizeof(T)` or `address + byte_size` overflows 32-bit address space.
    kOutOfBounds,        // `[address, address + byte_size)` exceeds current linear memory size.
    kInvalidAlignment,   // Requested alignment is not a power of two or exceeds `kMaxAllocationAlignment`.
    kAllocationFailed,   // Underlying `::operator new(size, std::nothrow)` returned `nullptr`.
};

// 32-bit `(ptr, count)` descriptor for a contiguous linear-memory region crossing the Wasm ABI.
// `ReleaseToHost()` produces `{0, 0}` for empty buffers; `PackSlice()`/`UnpackSlice()` preserve
// arbitrary `ptr` values even when `count == 0`, and `MakeSpan()` accepts non-null zero-count pointers.
struct RawSlice {
    std::uint32_t ptr = 0;    // Byte offset in linear memory 0.
    std::uint32_t count = 0;  // Element count (bytes when representing raw byte slices).
};

// Packs `slice` into a single 64-bit ABI value (low 32 bits = `ptr`, high 32 bits = `count`).
[[nodiscard]] constexpr auto PackSlice(RawSlice slice) noexcept -> std::uint64_t {
    constexpr std::uint32_t shift_bits = 32U;
    return (static_cast<std::uint64_t>(slice.count) << shift_bits) | static_cast<std::uint64_t>(slice.ptr);
}

// Inverse of `PackSlice()`.
[[nodiscard]] constexpr auto UnpackSlice(std::uint64_t packed) noexcept -> RawSlice {
    constexpr std::uint32_t shift_bits = 32U;
    constexpr std::uint64_t low_mask = 0xFFFF'FFFFULL;
    return RawSlice{
        .ptr = static_cast<std::uint32_t>(packed & low_mask),
        .count = static_cast<std::uint32_t>(packed >> shift_bits),
    };
}

// Returns a static, non-owning human-readable label for `error`.
[[nodiscard]] auto ToString(AbiError error) noexcept -> std::string_view;
// Returns the current byte size of Wasm linear memory 0 (`__builtin_wasm_memory_size(0) * 65536`).
[[nodiscard]] auto LinearMemorySizeBytes() noexcept -> std::uint64_t;
// Allocates `byte_size` bytes via `::operator new(byte_size, std::nothrow)`.
// Validates `alignment` (power of two `<= kMaxAllocationAlignment`) before checking `byte_size == 0`,
// so `AllocateBytes(0, invalid_alignment)` fails with `kInvalidAlignment`; for valid alignment and
// `byte_size == 0`, returns `nullptr` (not an error). Free non-null results via `DeallocateBytes()`.
[[nodiscard]] auto AllocateBytes(std::size_t byte_size, std::align_val_t alignment) noexcept -> std::expected<void*, AbiError>;
// Releases a pointer previously returned by `AllocateBytes()` (no-op on `nullptr`).
auto DeallocateBytes(void* ptr) noexcept -> void;
// Returns true if two non-empty byte spans overlap in linear memory; false if either span is empty.
[[nodiscard]] auto BuffersOverlap(std::span<const std::byte> lhs, std::span<const std::byte> rhs) noexcept -> bool;

// Constructs a bounds- and alignment-checked span over guest linear memory.
// Returns an empty span when `count == 0` (even if `data == nullptr`). Otherwise verifies non-null,
// `alignof(T)` alignment, absence of 32-bit size/address overflow, and linear-memory bounds.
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

// Custom deleter releasing `AllocateBytes()` storage via `DeallocateBytes()`.
struct WasmDeleter {
    // Frees `ptr` via `DeallocateBytes(ptr)` (no-op on `nullptr`).
    auto operator()(void* ptr) const noexcept -> void { DeallocateBytes(ptr); }
};

template <WasmElement T>
class WasmBuffer;

// Allocates an uninitialized `WasmBuffer<T>` for `count` elements (`count == 0` returns an empty
// buffer without allocating). Fails with `kSizeOverflow` or `kAllocationFailed` on error.
template <WasmElement T>
[[nodiscard]] auto AllocateBuffer(std::size_t count) noexcept -> std::expected<WasmBuffer<T>, AbiError>;

// Move-only RAII buffer in guest linear memory allocated via `AllocateBytes()`.
// Default-constructs empty; move construction/assignment transfer ownership and leave the source
// empty; destruction frees any owned allocation via `WasmDeleter`.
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

    // Returns a non-owning mutable span over the allocated elements (empty when `Empty()`).
    // Must not outlive the backing allocation (invalidated on destruction or reassignment; moving
    // transfers ownership while `ReleaseToHost()` transfers deallocation responsibility).
    [[nodiscard]] auto Span() noexcept -> std::span<T> { return count_ == 0 ? std::span<T>{} : std::span<T>{storage_.get(), count_}; }

    // Returns a non-owning read-only span over the allocated elements (same lifetime as mutable `Span()`).
    [[nodiscard]] auto Span() const noexcept -> std::span<const T> {
        return count_ == 0 ? std::span<const T>{} : std::span<const T>{storage_.get(), count_};
    }

    // Returns the number of elements in the buffer.
    [[nodiscard]] auto Size() const noexcept -> std::size_t { return count_; }

    // Returns true when `Size() == 0`.
    [[nodiscard]] auto Empty() const noexcept -> bool { return count_ == 0; }

    // Transfers ownership of the backing allocation to the caller/host and leaves this buffer empty.
    // Returns `{0, 0}` if empty; otherwise the recipient must free `slice.ptr` via `Dealloc`/`dealloc`.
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
