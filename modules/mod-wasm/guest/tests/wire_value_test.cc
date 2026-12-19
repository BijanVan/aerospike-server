#include <array>
#include <catch2/catch_test_macros.hpp>
#include <cstddef>
#include <cstdint>
#include <span>
#include <string>
#include <utility>
#include <vector>

#include "plugin_abi.h"
#include "wire_value.h"

namespace {

using aerospike::wasm::AerospikeValueError;
using aerospike::wasm::Decode;
using aerospike::wasm::Encode;
using aerospike::wasm::EncodedSize;
using aerospike::wasm::EncodedValueBuffer;
using aerospike::wasm::kBytesSubtypeBlob;
using aerospike::wasm::kBytesSubtypeHll;
using aerospike::wasm::kBytesSubtypeVector;
using aerospike::wasm::ValidateForAerospike;
using aerospike::wasm::ValidateWireFrame;
using aerospike::wasm::Value;
using aerospike::wasm::ValueList;
using aerospike::wasm::ValueMap;
using aerospike::wasm::ValueTag;
using aerospike::wasm::WireError;

constexpr std::int64_t kSampleInt = -42;
constexpr double kSampleFloat = 3.25;
constexpr double kInvalidKeyFloat = 1.5;
constexpr std::int64_t kListItemInt = 10;
constexpr std::array<std::uint8_t, 4U> kSampleBlobBytes{0xDEU, 0xADU, 0xBEU, 0xEFU};
constexpr std::array<std::uint8_t, 3U> kSampleHllBytes{0x01U, 0x02U, 0x03U};
constexpr std::array<std::uint8_t, 2U> kSampleVectorBytes{0xAAU, 0xBBU};
constexpr std::array<std::uint8_t, 2U> kDuplicateBlobBytes{0x0AU, 0x0BU};

auto MakeBytes(std::span<const std::uint8_t> raw) -> std::vector<std::byte> {
    std::vector<std::byte> out;
    out.reserve(raw.size());
    for (const std::uint8_t byte : raw) {
        out.push_back(static_cast<std::byte>(byte));
    }
    return out;
}

}  // namespace

TEST_CASE("WireValue round-trips scalars, containers, GeoJSON, and typed blobs", "[wire_value]") {
    ValueMap root_map;
    root_map.EmplaceBack(Value::String("nil"), Value::Null());
    root_map.EmplaceBack(Value::String("i64"), Value::Int64(kSampleInt));
    root_map.EmplaceBack(Value::String("f64"), Value::Float64(kSampleFloat));
    root_map.EmplaceBack(Value::String("bool"), Value::Bool(true));
    root_map.EmplaceBack(Value::String("str"), Value::String("aerospike-wasm"));
    root_map.EmplaceBack(Value::String("blob"), Value::Blob(MakeBytes(kSampleBlobBytes)));
    root_map.EmplaceBack(Value::String("geo"), Value::GeoJson(R"({"type":"Point","coordinates":[-122.4,37.8]})"));
    root_map.EmplaceBack(Value::String("hll"), Value::TypedBlob(kBytesSubtypeHll, MakeBytes(kSampleHllBytes)));

    ValueList nested_list;
    nested_list.PushBack(Value::Int64(kListItemInt));
    nested_list.PushBack(Value::TypedBlob(kBytesSubtypeVector, MakeBytes(kSampleVectorBytes)));
    root_map.EmplaceBack(Value::String("list"), Value::List(std::move(nested_list)));

    const Value original = Value::Map(std::move(root_map));

    EncodedValueBuffer buf;
    const auto enc = Encode(original, buf);
    REQUIRE(enc.has_value());

    const auto measured = EncodedSize(original);
    REQUIRE(measured.has_value());
    CHECK(*measured == buf.Size());

    CHECK(ValidateWireFrame(buf.Bytes()).has_value());

    const auto decoded = Decode(buf.Bytes());
    REQUIRE(decoded.has_value());
    CHECK(*decoded == original);
    CHECK(decoded->Tag() == ValueTag::kMap);

    const Value* geo = decoded->AsMap()->FindString("geo");
    REQUIRE(geo != nullptr);
    REQUIRE(geo->AsGeoJson() != nullptr);
    CHECK(geo->AsGeoJson()->json == R"({"type":"Point","coordinates":[-122.4,37.8]})");

    const Value* hll = decoded->AsMap()->FindString("hll");
    REQUIRE(hll != nullptr);
    REQUIRE(hll->AsTypedBlob() != nullptr);
    CHECK(hll->AsTypedBlob()->subtype == kBytesSubtypeHll);
    CHECK(hll->AsTypedBlob()->bytes == MakeBytes(kSampleHllBytes));
}

TEST_CASE("WireValue rejects invalid UTF-8 in GeoJSON and truncated TypedBlob", "[wire_value]") {
    const Value bad_geo = Value::GeoJson(std::string{"\xFF\xFE", 2U});
    EncodedValueBuffer buf;
    const auto enc = Encode(bad_geo, buf);
    REQUIRE(!enc.has_value());
    CHECK(enc.error() == WireError::kInvalidUtf8);

    const std::array<std::uint8_t, 2U> raw_truncated{static_cast<std::uint8_t>(ValueTag::kTypedBlob), kBytesSubtypeHll};
    const std::vector<std::byte> truncated_typed_blob = MakeBytes(raw_truncated);
    const auto dec = Decode(truncated_typed_blob);
    REQUIRE(!dec.has_value());
    CHECK(dec.error() == WireError::kTruncated);
    CHECK(!ValidateWireFrame(truncated_typed_blob).has_value());
}

TEST_CASE("ValidateForAerospike enforces orderedmap key types and uniqueness", "[wire_value][aerospike]") {
    SECTION("accepts int64, string, blob, and blob-typed-blob keys") {
        const std::array<std::uint8_t, 1U> key_one{0x01U};
        const std::array<std::uint8_t, 1U> key_two{0x02U};
        ValueMap valid;
        valid.EmplaceBack(Value::Int64(1), Value::String("one"));
        valid.EmplaceBack(Value::String("k"), Value::Int64(2));
        valid.EmplaceBack(Value::Blob(MakeBytes(key_one)), Value::Bool(true));
        valid.EmplaceBack(Value::TypedBlob(kBytesSubtypeBlob, MakeBytes(key_two)), Value::Null());
        const Value map_val = Value::Map(std::move(valid));
        CHECK(ValidateForAerospike(map_val).has_value());
    }

    SECTION("rejects float, bool, null, list, map, geojson, and non-blob typed-blob keys") {
        const auto check_invalid_key = [](Value key) -> void {
            ValueMap map;
            map.EmplaceBack(std::move(key), Value::Int64(1));
            const Value wrapped = Value::Map(std::move(map));
            const auto res = ValidateForAerospike(wrapped);
            REQUIRE(!res.has_value());
            CHECK(res.error() == AerospikeValueError::kInvalidMapKeyType);
        };

        const std::array<std::uint8_t, 1U> hll_key{0x01U};
        check_invalid_key(Value::Null());
        check_invalid_key(Value::Float64(kInvalidKeyFloat));
        check_invalid_key(Value::Bool(true));
        check_invalid_key(Value::List(ValueList{}));
        check_invalid_key(Value::Map(ValueMap{}));
        check_invalid_key(Value::GeoJson(R"({"type":"Point","coordinates":[0,0]})"));
        check_invalid_key(Value::TypedBlob(kBytesSubtypeHll, MakeBytes(hll_key)));
    }

    SECTION("rejects embedded NUL in string map keys") {
        constexpr std::size_t nul_key_len = 10U;
        ValueMap map;
        map.EmplaceBack(Value::String(std::string{"key\0suffix", nul_key_len}), Value::Int64(1));
        const Value wrapped = Value::Map(std::move(map));
        const auto res = ValidateForAerospike(wrapped);
        REQUIRE(!res.has_value());
        CHECK(res.error() == AerospikeValueError::kEmbeddedNulInMapKey);
    }

    SECTION("accepts all nine supported Aerospike typed-blob subtypes") {
        const std::array<std::uint8_t, 9U> supported_subtypes{
            aerospike::wasm::kBytesSubtypeBlob,   aerospike::wasm::kBytesSubtypeJava,   aerospike::wasm::kBytesSubtypeCsharp,
            aerospike::wasm::kBytesSubtypePython, aerospike::wasm::kBytesSubtypeRuby,   aerospike::wasm::kBytesSubtypePhp,
            aerospike::wasm::kBytesSubtypeErlang, aerospike::wasm::kBytesSubtypeVector, aerospike::wasm::kBytesSubtypeHll,
        };
        const std::array<std::uint8_t, 1U> payload{0x01U};
        for (const std::uint8_t subtype : supported_subtypes) {
            const Value val = Value::TypedBlob(subtype, MakeBytes(payload));
            CHECK(ValidateForAerospike(val).has_value());
        }
    }

    SECTION("rejects unsupported typed-blob subtypes") {
        const std::array<std::uint8_t, 1U> payload{0x01U};
        const Value bad_str_blob = Value::TypedBlob(aerospike::wasm::kBytesSubtypeString, MakeBytes(payload));
        const auto res_str_blob = ValidateForAerospike(bad_str_blob);
        REQUIRE(!res_str_blob.has_value());
        CHECK(res_str_blob.error() == AerospikeValueError::kInvalidBlobSubtype);

        const Value bad_geo_blob = Value::TypedBlob(aerospike::wasm::kBytesSubtypeGeoJson, MakeBytes(payload));
        const auto res_geo_blob = ValidateForAerospike(bad_geo_blob);
        REQUIRE(!res_geo_blob.has_value());
        CHECK(res_geo_blob.error() == AerospikeValueError::kInvalidBlobSubtype);

        constexpr std::uint8_t unknown_subtype = 250U;
        const Value bad_unknown = Value::TypedBlob(unknown_subtype, MakeBytes(payload));
        const auto res_unknown = ValidateForAerospike(bad_unknown);
        REQUIRE(!res_unknown.has_value());
        CHECK(res_unknown.error() == AerospikeValueError::kInvalidBlobSubtype);
    }

    SECTION("rejects duplicate keys including int64, nested maps, and Blob vs TypedBlob(kBytesSubtypeBlob)") {
        ValueMap dup_int;
        dup_int.EmplaceBack(Value::Int64(kSampleInt), Value::Int64(1));
        dup_int.EmplaceBack(Value::Int64(kSampleInt), Value::Int64(2));
        const Value dup_int_val = Value::Map(std::move(dup_int));
        const auto res_int = ValidateForAerospike(dup_int_val);
        REQUIRE(!res_int.has_value());
        CHECK(res_int.error() == AerospikeValueError::kDuplicateMapKey);

        ValueMap dup_str;
        dup_str.EmplaceBack(Value::String("dup"), Value::Int64(1));
        dup_str.EmplaceBack(Value::String("dup"), Value::Int64(2));
        const Value dup_str_val = Value::Map(std::move(dup_str));
        const auto res_str = ValidateForAerospike(dup_str_val);
        REQUIRE(!res_str.has_value());
        CHECK(res_str.error() == AerospikeValueError::kDuplicateMapKey);

        ValueMap dup_blob;
        dup_blob.EmplaceBack(Value::Blob(MakeBytes(kDuplicateBlobBytes)), Value::Int64(1));
        dup_blob.EmplaceBack(Value::TypedBlob(kBytesSubtypeBlob, MakeBytes(kDuplicateBlobBytes)), Value::Int64(2));
        const Value dup_blob_val = Value::Map(std::move(dup_blob));
        const auto res_blob = ValidateForAerospike(dup_blob_val);
        REQUIRE(!res_blob.has_value());
        CHECK(res_blob.error() == AerospikeValueError::kDuplicateMapKey);

        ValueMap nested_bad;
        nested_bad.EmplaceBack(Value::Bool(false), Value::Null());
        ValueList outer_list;
        outer_list.PushBack(Value::Map(std::move(nested_bad)));
        const Value nested_val = Value::List(std::move(outer_list));
        const auto res_nested = ValidateForAerospike(nested_val);
        REQUIRE(!res_nested.has_value());
        CHECK(res_nested.error() == AerospikeValueError::kInvalidMapKeyType);
    }
}

TEST_CASE("WireValue enforces exact depth boundary", "[wire_value]") {
    const auto build_nested = [](std::size_t depth) -> Value {
        Value cur = Value::Null();
        for (std::size_t i = 0U; i < depth; ++i) {
            ValueList wrapper;
            wrapper.PushBack(std::move(cur));
            cur = Value::List(std::move(wrapper));
        }
        return cur;
    };

    const Value at_limit = build_nested(aerospike::wasm::kMaxWireDepth);
    EncodedValueBuffer buf;
    REQUIRE(Encode(at_limit, buf).has_value());
    REQUIRE(ValidateWireFrame(buf.Bytes()).has_value());
    const auto decoded = Decode(buf.Bytes());
    REQUIRE(decoded.has_value());
    CHECK(*decoded == at_limit);

    const Value over_limit = build_nested(aerospike::wasm::kMaxWireDepth + 1U);
    const auto enc_over = Encode(over_limit, buf);
    REQUIRE(!enc_over.has_value());
    CHECK(enc_over.error() == WireError::kDepthExceeded);

    // Manually construct a frame nested kMaxWireDepth + 1 levels deep to verify Decode & ValidateWireFrame rejection.
    std::vector<std::byte> over_depth_frame;
    for (std::size_t i = 0U; i <= aerospike::wasm::kMaxWireDepth; ++i) {
        over_depth_frame.push_back(static_cast<std::byte>(ValueTag::kList));
        over_depth_frame.push_back(std::byte{1});
        over_depth_frame.push_back(std::byte{0});
        over_depth_frame.push_back(std::byte{0});
        over_depth_frame.push_back(std::byte{0});
    }
    over_depth_frame.push_back(static_cast<std::byte>(ValueTag::kNull));
    const auto val_over = ValidateWireFrame(over_depth_frame);
    REQUIRE(!val_over.has_value());
    CHECK(val_over.error() == WireError::kDepthExceeded);
    const auto dec_over = Decode(over_depth_frame);
    REQUIRE(!dec_over.has_value());
    CHECK(dec_over.error() == WireError::kDepthExceeded);
}
