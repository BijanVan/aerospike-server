#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <expected>
#include <span>
#include <string>
#include <string_view>
#include <variant>
#include <vector>

// Value model and binary wire codec compiled into both host and wasm32-wasip1 guests.
// All encode, decode, validate, copy, and comparison operations are iterative.
namespace aerospike::wasm {

inline constexpr std::size_t kEncodedValueInlineCapacity = 256U;

// First byte of every encoded value. Matches the alternative index of `Value::Storage`.
enum class ValueTag : std::uint8_t {
    kNull = 0U,
    kInt64 = 1U,
    kFloat64 = 2U,
    kBool = 3U,
    kString = 4U,
    kBlob = 5U,
    kList = 6U,
    kMap = 7U,
    kGeoJson = 8U,
    kTypedBlob = 9U,
};

enum class WireError : std::uint8_t {
    kTruncated,
    kTrailingBytes,
    kUnknownTag,
    kInvalidBool,
    kInvalidUtf8,
    kDepthExceeded,
    kElementLimitExceeded,
    kSizeLimitExceeded,
    kBufferTooSmall,
};

enum class AerospikeValueError : std::uint8_t {
    kInvalidUtf8,
    kInvalidMapKeyType,
    kEmbeddedNulInMapKey,
    kDuplicateMapKey,
    kInvalidBlobSubtype,
};

struct GeoJsonValue {
    std::string json;

    [[nodiscard]] auto operator==(const GeoJsonValue&) const -> bool = default;
};

struct TypedBlobValue {
    std::uint8_t subtype = 0U;
    std::vector<std::byte> bytes;

    [[nodiscard]] auto operator==(const TypedBlobValue&) const -> bool = default;
};

namespace detail {
class EncodedValueBufferSink;
}  // namespace detail

class EncodedValueBuffer {
   public:
    static constexpr std::size_t kInlineCapacity = kEncodedValueInlineCapacity;

    EncodedValueBuffer() noexcept = default;
    ~EncodedValueBuffer() = default;
    EncodedValueBuffer(const EncodedValueBuffer&) = default;
    auto operator=(const EncodedValueBuffer&) -> EncodedValueBuffer& = default;
    EncodedValueBuffer(EncodedValueBuffer&&) noexcept = default;
    auto operator=(EncodedValueBuffer&&) noexcept -> EncodedValueBuffer& = default;

    [[nodiscard]] auto Bytes() const noexcept -> std::span<const std::byte>;
    [[nodiscard]] auto Size() const noexcept -> std::size_t;
    [[nodiscard]] auto Empty() const noexcept -> bool;
    [[nodiscard]] auto UsesInlineStorage() const noexcept -> bool;
    auto Clear() noexcept -> void;

   private:
    friend class detail::EncodedValueBufferSink;

    auto AppendBytes(std::span<const std::byte> data) -> void;

    std::array<std::byte, kInlineCapacity> inline_storage_{};
    std::size_t inline_size_ = 0U;
    std::vector<std::byte> heap_storage_;
    bool using_heap_ = false;
};

class Value;
class ValueMapEntry;

class ValueList {
   public:
    ValueList() noexcept;
    explicit ValueList(std::vector<Value> items) noexcept;
    ValueList(const ValueList&) = delete;
    auto operator=(const ValueList&) -> ValueList& = delete;
    ValueList(ValueList&& other) noexcept;
    auto operator=(ValueList&& other) noexcept -> ValueList&;
    ~ValueList();

    [[nodiscard]] auto Items() noexcept -> std::vector<Value>&;
    [[nodiscard]] auto Items() const noexcept -> const std::vector<Value>&;
    [[nodiscard]] auto Size() const noexcept -> std::size_t;
    [[nodiscard]] auto Empty() const noexcept -> bool;
    auto PushBack(Value value) -> void;

   private:
    std::vector<Value> items_;
};

class ValueMap {
   public:
    ValueMap() noexcept;
    explicit ValueMap(std::vector<ValueMapEntry> entries) noexcept;
    ValueMap(const ValueMap&) = delete;
    auto operator=(const ValueMap&) -> ValueMap& = delete;
    ValueMap(ValueMap&& other) noexcept;
    auto operator=(ValueMap&& other) noexcept -> ValueMap&;
    ~ValueMap();

    [[nodiscard]] auto Entries() noexcept -> std::vector<ValueMapEntry>&;
    [[nodiscard]] auto Entries() const noexcept -> const std::vector<ValueMapEntry>&;
    [[nodiscard]] auto Size() const noexcept -> std::size_t;
    [[nodiscard]] auto Empty() const noexcept -> bool;
    auto EmplaceBack(Value key, Value value) -> void;
    [[nodiscard]] auto FindString(std::string_view key) const noexcept -> const Value*;

   private:
    std::vector<ValueMapEntry> entries_;
};

class Value {
   public:
    using Storage = std::variant<std::monostate, std::int64_t, double, bool, std::string, std::vector<std::byte>, ValueList, ValueMap,
                                 GeoJsonValue, TypedBlobValue>;

    Value() noexcept = default;
    ~Value() = default;
    Value(const Value& other);
    Value(Value&&) noexcept = default;
    auto operator=(const Value& other) -> Value&;
    auto operator=(Value&&) noexcept -> Value& = default;

    [[nodiscard]] static auto Null() noexcept -> Value;
    [[nodiscard]] static auto Int64(std::int64_t value) noexcept -> Value;
    [[nodiscard]] static auto Float64(double value) noexcept -> Value;
    [[nodiscard]] static auto Bool(bool value) noexcept -> Value;
    [[nodiscard]] static auto String(std::string value) noexcept -> Value;
    [[nodiscard]] static auto Blob(std::vector<std::byte> value) noexcept -> Value;
    [[nodiscard]] static auto List(ValueList value) noexcept -> Value;
    [[nodiscard]] static auto Map(ValueMap value) noexcept -> Value;
    [[nodiscard]] static auto GeoJson(std::string json) noexcept -> Value;
    [[nodiscard]] static auto TypedBlob(std::uint8_t subtype, std::vector<std::byte> bytes) noexcept -> Value;

    [[nodiscard]] auto Tag() const noexcept -> ValueTag;
    [[nodiscard]] auto IsNull() const noexcept -> bool;
    [[nodiscard]] auto AsInt64() const noexcept -> const std::int64_t*;
    [[nodiscard]] auto AsFloat64() const noexcept -> const double*;
    [[nodiscard]] auto AsBool() const noexcept -> const bool*;
    [[nodiscard]] auto AsString() const noexcept -> const std::string*;
    [[nodiscard]] auto AsBlob() const noexcept -> const std::vector<std::byte>*;
    [[nodiscard]] auto AsList() const noexcept -> const ValueList*;
    [[nodiscard]] auto AsMap() const noexcept -> const ValueMap*;
    [[nodiscard]] auto AsListMutable() noexcept -> ValueList*;
    [[nodiscard]] auto AsMapMutable() noexcept -> ValueMap*;
    [[nodiscard]] auto AsGeoJson() const noexcept -> const GeoJsonValue*;
    [[nodiscard]] auto AsTypedBlob() const noexcept -> const TypedBlobValue*;
    [[nodiscard]] auto Data() const noexcept -> const Storage&;

   private:
    explicit Value(Storage storage) noexcept;

    Storage storage_;
};

class ValueMapEntry {
   public:
    ValueMapEntry(Value key, Value value) noexcept;
    ValueMapEntry(const ValueMapEntry&) = delete;
    auto operator=(const ValueMapEntry&) -> ValueMapEntry& = delete;
    ValueMapEntry(ValueMapEntry&&) noexcept = default;
    auto operator=(ValueMapEntry&&) noexcept -> ValueMapEntry& = default;
    ~ValueMapEntry() = default;

    [[nodiscard]] auto Key() noexcept -> Value&;
    [[nodiscard]] auto Key() const noexcept -> const Value&;
    [[nodiscard]] auto EntryValue() noexcept -> Value&;
    [[nodiscard]] auto EntryValue() const noexcept -> const Value&;

   private:
    Value key_;
    Value value_;
};

[[nodiscard]] auto operator==(const Value& lhs, const Value& rhs) -> bool;
[[nodiscard]] auto operator==(const ValueList& lhs, const ValueList& rhs) -> bool;
[[nodiscard]] auto operator==(const ValueMap& lhs, const ValueMap& rhs) -> bool;
[[nodiscard]] auto operator==(const ValueMapEntry& lhs, const ValueMapEntry& rhs) -> bool;

// Strict RFC 3629 UTF-8 validation.
[[nodiscard]] auto IsValidUtf8(std::span<const std::byte> bytes) noexcept -> bool;
[[nodiscard]] auto IsValidUtf8(std::string_view text) noexcept -> bool;

// Validates that a value tree obeys Aerospike's data-model constraints on guest->host conversion:
// - all strings and GeoJSON payloads are valid UTF-8
// - every map key is Int64, String (without embedded NULs, matching as_orderedmap's strcmp),
//   Blob, or TypedBlob(kBytesSubtypeBlob)
// - no map contains duplicate keys
// - every TypedBlob uses a supported Aerospike particle blob subtype
[[nodiscard]] auto ValidateForAerospike(const Value& value) -> std::expected<void, AerospikeValueError>;

[[nodiscard]] auto EncodedSize(const Value& value) noexcept -> std::expected<std::size_t, WireError>;
[[nodiscard]] auto EncodedSize(const ValueList& list) noexcept -> std::expected<std::size_t, WireError>;

[[nodiscard]] auto EncodeInto(const Value& value, std::span<std::byte> out) noexcept -> std::expected<std::size_t, WireError>;
[[nodiscard]] auto EncodeInto(const ValueList& list, std::span<std::byte> out) noexcept -> std::expected<std::size_t, WireError>;

// Replaces `out` with the encoded frame; clears `out` on error.
[[nodiscard]] auto Encode(const Value& value, EncodedValueBuffer& out) -> std::expected<void, WireError>;
[[nodiscard]] auto Encode(const ValueList& list, EncodedValueBuffer& out) -> std::expected<void, WireError>;

// Appends the encoded frame to `out`; restores `out` to its previous size on error.
[[nodiscard]] auto Encode(const Value& value, std::vector<std::byte>& out) -> std::expected<void, WireError>;
[[nodiscard]] auto Encode(const ValueList& list, std::vector<std::byte>& out) -> std::expected<void, WireError>;

[[nodiscard]] auto Decode(std::span<const std::byte> bytes) -> std::expected<Value, WireError>;
[[nodiscard]] auto ValidateWireFrame(std::span<const std::byte> bytes) noexcept -> std::expected<void, WireError>;

[[nodiscard]] auto ToString(ValueTag tag) noexcept -> std::string_view;
[[nodiscard]] auto ToString(WireError error) noexcept -> std::string_view;
[[nodiscard]] auto ToString(AerospikeValueError error) noexcept -> std::string_view;

}  // namespace aerospike::wasm
