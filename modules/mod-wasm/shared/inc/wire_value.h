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
//
// Wire framing is little-endian: every value begins with a 1-byte `ValueTag`, followed by:
// - `kNull`:      0 bytes
// - `kInt64`:     8-byte LE two's-complement integer
// - `kFloat64`:   8-byte LE IEEE-754 double
// - `kBool`:      1 byte (`0` or `1`)
// - `kString`:    4-byte LE byte length + UTF-8 bytes
// - `kBlob`:      4-byte LE byte length + raw bytes
// - `kList`:      4-byte LE item count + `count` encoded values
// - `kMap`:       4-byte LE entry count + `count` alternating encoded (key, value) pairs
// - `kGeoJson`:   4-byte LE byte length + UTF-8 JSON bytes
// - `kTypedBlob`: 1-byte Aerospike subtype + 4-byte LE byte length + raw bytes
//
// All encode, decode, validate, cloning, and equality operations are iterative (no recursion
// proportional to nesting depth). Destruction (including overwriting via copy assignment) uses
// defaulted destructors; wire-decoded trees are depth-bounded by `kMaxWireDepth`.
namespace aerospike::wasm {

// Inline storage capacity of `EncodedValueBuffer` before spilling to heap storage.
inline constexpr std::size_t kEncodedValueInlineCapacity = 256U;

// First byte of every encoded value. Must match the alternative index of `Value::Storage`.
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

// Error codes returned by wire encoding, decoding, and frame validation functions.
enum class WireError : std::uint8_t {
    kTruncated,             // Frame ended before a complete header or payload could be read.
    kTrailingBytes,         // Unconsumed bytes remained after the root value finished decoding.
    kUnknownTag,            // Encountered a byte outside the defined `ValueTag` range.
    kInvalidBool,           // `kBool` payload byte was neither `0` nor `1`.
    kInvalidUtf8,           // String or GeoJSON payload failed strict RFC 3629 UTF-8 validation.
    kDepthExceeded,         // Container nesting depth exceeded `kMaxWireDepth`.
    kElementLimitExceeded,  // Total element count exceeded `kMaxWireElements`.
    kSizeLimitExceeded,     // Encoded or incoming frame size exceeded `kMaxWireBytes`.
    kBufferTooSmall,        // `EncodeInto` destination span could not fit the encoded frame.
};

// Error codes returned by `ValidateForAerospike()`.
enum class AerospikeValueError : std::uint8_t {
    kInvalidUtf8,          // String or GeoJSON value contains invalid UTF-8.
    kInvalidMapKeyType,    // Map key is not Int64, String, Blob, or TypedBlob(`kBytesSubtypeBlob`).
    kEmbeddedNulInMapKey,  // String map key contains `'\0'` (disallowed by `as_orderedmap`'s `strcmp`).
    kDuplicateMapKey,      // Two entries in the same map share an equal Aerospike key.
    kInvalidBlobSubtype,   // `TypedBlobValue::subtype` is not a supported Aerospike particle blob subtype.
};

// UTF-8 GeoJSON payload wrapper (wire tag `ValueTag::kGeoJson`).
struct GeoJsonValue {
    std::string json;  // Validated as UTF-8 on wire encode/decode and structurally parsed on server staging.

    // Exact string equality (not semantic GeoJSON equivalence).
    [[nodiscard]] auto operator==(const GeoJsonValue&) const -> bool = default;
};

// Subtype-tagged raw byte payload (wire tag `ValueTag::kTypedBlob`).
struct TypedBlobValue {
    std::uint8_t subtype = 0U;     // Aerospike `kBytesSubtype*` constant from `plugin_abi.h`.
    std::vector<std::byte> bytes;  // Raw subtype payload bytes.

    // Exact comparison of both `subtype` and `bytes`.
    [[nodiscard]] auto operator==(const TypedBlobValue&) const -> bool = default;
};

namespace detail {
class EncodedValueBufferSink;
}  // namespace detail

// Reusable byte buffer for wire encoding that stores small frames inline (up to `kInlineCapacity`
// bytes) and spills to a `std::vector<std::byte>` for larger frames.
// Default-constructs empty in inline storage; copy/move operations preserve active storage mode.
class EncodedValueBuffer {
   public:
    // Maximum encoded size (bytes) held inline without heap allocation.
    static constexpr std::size_t kInlineCapacity = kEncodedValueInlineCapacity;

    EncodedValueBuffer() noexcept = default;
    ~EncodedValueBuffer() = default;
    EncodedValueBuffer(const EncodedValueBuffer&) = default;
    auto operator=(const EncodedValueBuffer&) -> EncodedValueBuffer& = default;
    EncodedValueBuffer(EncodedValueBuffer&&) noexcept = default;
    auto operator=(EncodedValueBuffer&&) noexcept -> EncodedValueBuffer& = default;

    // Returns a non-owning view of the encoded bytes; invalidated by mutating calls or destruction.
    [[nodiscard]] auto Bytes() const noexcept -> std::span<const std::byte>;
    // Returns the number of encoded bytes currently stored.
    [[nodiscard]] auto Size() const noexcept -> std::size_t;
    // Returns true when `Size() == 0`.
    [[nodiscard]] auto Empty() const noexcept -> bool;
    // Returns true while data resides in the inline buffer rather than heap storage.
    [[nodiscard]] auto UsesInlineStorage() const noexcept -> bool;
    // Resets the length to zero and switches back to inline storage (retaining any heap capacity).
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

// Ordered sequence of `Value` items. Move-only (copy via `Value`'s iterative copy constructor);
// move operations leave the source in a valid, unspecified state, and destruction is defaulted.
class ValueList {
   public:
    // Constructs an empty list.
    ValueList() noexcept;
    // Takes ownership of an existing vector of items.
    explicit ValueList(std::vector<Value> items) noexcept;
    ValueList(const ValueList&) = delete;
    auto operator=(const ValueList&) -> ValueList& = delete;
    ValueList(ValueList&& other) noexcept;
    auto operator=(ValueList&& other) noexcept -> ValueList&;
    ~ValueList();

    // Returns mutable access to the underlying item vector.
    [[nodiscard]] auto Items() noexcept -> std::vector<Value>&;
    // Returns read-only access to the underlying item vector.
    [[nodiscard]] auto Items() const noexcept -> const std::vector<Value>&;
    // Returns the number of elements in the list.
    [[nodiscard]] auto Size() const noexcept -> std::size_t;
    // Returns true when the list has no elements.
    [[nodiscard]] auto Empty() const noexcept -> bool;
    // Appends `value` to the end of the list.
    auto PushBack(Value value) -> void;

   private:
    std::vector<Value> items_;
};

// Insertion-ordered list of `(key, value)` entries. Move-only (copy via `Value`); move operations
// leave the source in a valid, unspecified state, and destruction is defaulted.
// Does not enforce key uniqueness or Aerospike key type restrictions on insertion; call
// `ValidateForAerospike()` before crossing the host boundary when Aerospike map rules apply.
class ValueMap {
   public:
    // Constructs an empty map.
    ValueMap() noexcept;
    // Takes ownership of an existing vector of map entries.
    explicit ValueMap(std::vector<ValueMapEntry> entries) noexcept;
    ValueMap(const ValueMap&) = delete;
    auto operator=(const ValueMap&) -> ValueMap& = delete;
    ValueMap(ValueMap&& other) noexcept;
    auto operator=(ValueMap&& other) noexcept -> ValueMap&;
    ~ValueMap();

    // Returns mutable access to the insertion-ordered entry vector.
    [[nodiscard]] auto Entries() noexcept -> std::vector<ValueMapEntry>&;
    // Returns read-only access to the insertion-ordered entry vector.
    [[nodiscard]] auto Entries() const noexcept -> const std::vector<ValueMapEntry>&;
    // Returns the number of entries in the map.
    [[nodiscard]] auto Size() const noexcept -> std::size_t;
    // Returns true when the map has no entries.
    [[nodiscard]] auto Empty() const noexcept -> bool;
    // Appends a `(key, value)` entry without checking for duplicate keys.
    auto EmplaceBack(Value key, Value value) -> void;
    // Linear scan returning a non-owning pointer to the value of the first entry with a matching
    // string key, or `nullptr` if absent. Invalidated by erasing, clearing, reallocating,
    // replacing, or mutating entries via `Entries()`, or by map destruction.
    [[nodiscard]] auto FindString(std::string_view key) const noexcept -> const Value*;

   private:
    std::vector<ValueMapEntry> entries_;
};

// Tagged union representing any wire-serializable Aerospike/Wasm value.
// Default-constructs to `Null()`. Copy construction and copy assignment clone nested containers
// iteratively; move operations and destruction are defaulted (wire-decoded trees are depth-bounded
// by `kMaxWireDepth`).
class Value {
   public:
    // Underlying variant whose alternative indices match `ValueTag` enumerator values.
    using Storage = std::variant<std::monostate, std::int64_t, double, bool, std::string, std::vector<std::byte>, ValueList, ValueMap,
                                 GeoJsonValue, TypedBlobValue>;

    Value() noexcept = default;
    ~Value() = default;
    // Iteratively deep-clones `other` (including nested `ValueList` and `ValueMap` containers).
    Value(const Value& other);
    Value(Value&&) noexcept = default;
    // Iteratively clones `other` and assigns; the overwritten previous value is destroyed normally.
    auto operator=(const Value& other) -> Value&;
    auto operator=(Value&&) noexcept -> Value& = default;

    // Value factories (`Null`, `Int64`, `Float64`, `Bool`, `String`, `Blob`, `List`, `Map`,
    // `GeoJson`, `TypedBlob`). Move-owning inputs (`std::string`, byte vector, `ValueList`,
    // `ValueMap`) take ownership directly. None perform validation: wire encoding enforces UTF-8
    // and wire limits, while Aerospike data-model rules require `ValidateForAerospike()`.
    // `TypedBlob`'s `subtype` takes a `kBytesSubtype*` constant from `plugin_abi.h`.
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

    // Returns the active `ValueTag` corresponding to the held variant alternative.
    [[nodiscard]] auto Tag() const noexcept -> ValueTag;
    // Returns true when `Tag() == ValueTag::kNull`.
    [[nodiscard]] auto IsNull() const noexcept -> bool;
    // Typed non-owning accessors (`AsInt64`, `AsFloat64`, `AsBool`, `AsString`, `AsBlob`, `AsList`,
    // `AsMap`, `AsListMutable`, `AsMapMutable`, `AsGeoJson`, `AsTypedBlob`): each returns a pointer
    // into the held variant alternative when `Tag()` matches, or `nullptr` otherwise. Pointers stay
    // valid until this `Value` is modified or destroyed. Note: `AsString()` / `AsGeoJson()` do not
    // guarantee UTF-8 validity unless the `Value` came from `Decode()` or passed validation.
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
    // Returns read-only reference to the underlying `Storage` variant.
    [[nodiscard]] auto Data() const noexcept -> const Storage&;

   private:
    explicit Value(Storage storage) noexcept;

    Storage storage_;
};

// Single `(key, value)` pair owned by a `ValueMap`. Move-only; move operations and destruction are
// defaulted.
class ValueMapEntry {
   public:
    // Constructs a map entry taking ownership of `key` and `value`.
    ValueMapEntry(Value key, Value value) noexcept;
    ValueMapEntry(const ValueMapEntry&) = delete;
    auto operator=(const ValueMapEntry&) -> ValueMapEntry& = delete;
    ValueMapEntry(ValueMapEntry&&) noexcept = default;
    auto operator=(ValueMapEntry&&) noexcept -> ValueMapEntry& = default;
    ~ValueMapEntry() = default;

    // Returns mutable reference to the entry key.
    [[nodiscard]] auto Key() noexcept -> Value&;
    // Returns read-only reference to the entry key.
    [[nodiscard]] auto Key() const noexcept -> const Value&;
    // Returns mutable reference to the entry value.
    [[nodiscard]] auto EntryValue() noexcept -> Value&;
    // Returns read-only reference to the entry value.
    [[nodiscard]] auto EntryValue() const noexcept -> const Value&;

   private:
    Value key_;
    Value value_;
};

// Iterative structural equality comparisons. `ValueMap` equality is order-sensitive (entries are
// compared positionally), and `Float64` uses standard IEEE-754 `==` (`NaN != NaN`).
[[nodiscard]] auto operator==(const Value& lhs, const Value& rhs) -> bool;
[[nodiscard]] auto operator==(const ValueList& lhs, const ValueList& rhs) -> bool;
[[nodiscard]] auto operator==(const ValueMap& lhs, const ValueMap& rhs) -> bool;
[[nodiscard]] auto operator==(const ValueMapEntry& lhs, const ValueMapEntry& rhs) -> bool;

// Strict RFC 3629 UTF-8 validation (rejects overlong encodings, UTF-16 surrogates, and > U+10FFFF).
[[nodiscard]] auto IsValidUtf8(std::span<const std::byte> bytes) noexcept -> bool;
[[nodiscard]] auto IsValidUtf8(std::string_view text) noexcept -> bool;

// Iteratively validates that a value tree obeys Aerospike's data-model constraints on guest->host
// conversion:
// - all strings and GeoJSON payloads are valid UTF-8
// - every map key is Int64, String (without embedded NULs, matching `as_orderedmap`'s `strcmp`),
//   Blob, or TypedBlob(`kBytesSubtypeBlob`)
// - no map contains duplicate keys (`Blob` and `TypedBlob(kBytesSubtypeBlob)` with identical bytes
//   are treated as equal keys)
// - every TypedBlob uses a supported Aerospike particle blob subtype (`Blob`, `Java`, `Csharp`,
//   `Python`, `Ruby`, `Php`, `Erlang`, `Vector`, or `Hll`)
//
// Scope limitation: does NOT validate GeoJSON syntax/geometry, HLL binary layout, or wire
// depth/element/byte limits; the server performs additional GeoJSON and HLL structural validation
// during staging/conversion.
[[nodiscard]] auto ValidateForAerospike(const Value& value) -> std::expected<void, AerospikeValueError>;

// Computes the exact encoded byte size without allocating while enforcing wire depth, element,
// size, and UTF-8 rules. The `ValueList` overload measures a root `ValueTag::kList` frame.
[[nodiscard]] auto EncodedSize(const Value& value) noexcept -> std::expected<std::size_t, WireError>;
[[nodiscard]] auto EncodedSize(const ValueList& list) noexcept -> std::expected<std::size_t, WireError>;

// Encodes into caller-owned storage `out` and returns the number of bytes written.
// `out` must not overlap any source payload storage inside `value`/`list`.
// Returns `WireError::kBufferTooSmall` if `out` cannot hold the frame; `out` may contain partial
// bytes on error.
[[nodiscard]] auto EncodeInto(const Value& value, std::span<std::byte> out) noexcept -> std::expected<std::size_t, WireError>;
[[nodiscard]] auto EncodeInto(const ValueList& list, std::span<std::byte> out) noexcept -> std::expected<std::size_t, WireError>;

// Replaces `out` with the encoded frame; clears `out` on error.
[[nodiscard]] auto Encode(const Value& value, EncodedValueBuffer& out) -> std::expected<void, WireError>;
[[nodiscard]] auto Encode(const ValueList& list, EncodedValueBuffer& out) -> std::expected<void, WireError>;

// Appends the encoded frame to `out`; restores `out` to its previous size on error.
[[nodiscard]] auto Encode(const Value& value, std::vector<std::byte>& out) -> std::expected<void, WireError>;
[[nodiscard]] auto Encode(const ValueList& list, std::vector<std::byte>& out) -> std::expected<void, WireError>;

// Iteratively decodes a single complete wire frame into a `Value`, enforcing UTF-8 validity and
// `kMaxWire*` bounds. Rejects trailing bytes with `WireError::kTrailingBytes`.
[[nodiscard]] auto Decode(std::span<const std::byte> bytes) -> std::expected<Value, WireError>;
// Allocation-free validation of a single complete wire frame with the same rules as `Decode()`.
[[nodiscard]] auto ValidateWireFrame(std::span<const std::byte> bytes) noexcept -> std::expected<void, WireError>;

// Returns static, non-owning human-readable labels for logging and diagnostics.
[[nodiscard]] auto ToString(ValueTag tag) noexcept -> std::string_view;
[[nodiscard]] auto ToString(WireError error) noexcept -> std::string_view;
[[nodiscard]] auto ToString(AerospikeValueError error) noexcept -> std::string_view;

}  // namespace aerospike::wasm
