#include "aerospike_udf.h"

#include <array>
#include <charconv>
#include <cstddef>
#include <cstdint>
#include <expected>
#include <memory>
#include <span>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>

#include "plugin_abi.h"
#include "plugin_entry.h"
#include "wire_value.h"

namespace aerospike::wasm::sdk {

namespace {

constexpr std::size_t kDecimalBufferSize = 24U;

auto AppendDecimal(std::string& out, std::size_t number) -> void {
    std::array<char, kDecimalBufferSize> buf{};
    const auto [ptr, ec] = std::to_chars(std::to_address(buf.begin()), std::to_address(buf.end()), number);
    if (ec == std::errc{}) {
        out.append(buf.data(), static_cast<std::size_t>(ptr - buf.data()));
    }
}

[[nodiscard]] auto FormatTypeMismatch(std::size_t index, std::string_view expected_type) -> PluginError {
    std::string msg = "argument ";
    AppendDecimal(msg, index);
    msg.append(" must be ");
    msg.append(expected_type);
    return PluginError{.status = PluginStatus::kInvalidArgs, .message = std::move(msg)};
}

}  // namespace

auto MakeError(PluginStatus status, std::string message) -> std::unexpected<PluginError> {
    return std::unexpected(PluginError{.status = status, .message = std::move(message)});
}

auto InvalidArgs(std::string message) -> std::unexpected<PluginError> {
    return MakeError(PluginStatus::kInvalidArgs, std::move(message));
}

auto DomainError(std::string message) -> std::unexpected<PluginError> {
    return MakeError(PluginStatus::kDomainError, std::move(message));
}

auto HostFailure(HostError error) -> std::unexpected<PluginError> {
    return MakeError(PluginStatus::kHostError, std::string{ToString(error)});
}

auto HostFailure(std::string_view operation, HostError error) -> std::unexpected<PluginError> {
    return MakeError(PluginStatus::kHostError, detail::FormatDiagnostic(operation, error));
}

auto ArgsView::RequireCount(std::size_t expected) const -> std::expected<void, PluginError> {
    if (list_.Size() != expected) {
        std::string msg = "expected ";
        AppendDecimal(msg, expected);
        msg.append(" argument(s), got ");
        AppendDecimal(msg, list_.Size());
        return InvalidArgs(std::move(msg));
    }
    return {};
}

auto ArgsView::RequireMinCount(std::size_t min_count) const -> std::expected<void, PluginError> {
    if (list_.Size() < min_count) {
        std::string msg = "expected at least ";
        AppendDecimal(msg, min_count);
        msg.append(" argument(s), got ");
        AppendDecimal(msg, list_.Size());
        return InvalidArgs(std::move(msg));
    }
    return {};
}

auto ArgsView::At(std::size_t index) const -> std::expected<const Value*, PluginError> {
    if (index >= list_.Size()) {
        std::string msg = "missing argument ";
        AppendDecimal(msg, index);
        return InvalidArgs(std::move(msg));
    }
    return &list_.Items().at(index);
}

auto ArgsView::AtOrNull(std::size_t index) const noexcept -> const Value* {
    if (index >= list_.Size()) {
        return nullptr;
    }
    return &list_.Items().at(index);
}

auto ArgsView::RequireInt64(std::size_t index) const -> std::expected<std::int64_t, PluginError> {
    const auto elem = At(index);
    if (!elem.has_value()) {
        return std::unexpected(elem.error());
    }
    const std::int64_t* value = (*elem)->AsInt64();
    if (value == nullptr) {
        return std::unexpected(FormatTypeMismatch(index, "an integer"));
    }
    return *value;
}

auto ArgsView::RequireFloat64(std::size_t index) const -> std::expected<double, PluginError> {
    const auto elem = At(index);
    if (!elem.has_value()) {
        return std::unexpected(elem.error());
    }
    const double* value = (*elem)->AsFloat64();
    if (value == nullptr) {
        return std::unexpected(FormatTypeMismatch(index, "a float"));
    }
    return *value;
}

auto ArgsView::RequireBool(std::size_t index) const -> std::expected<bool, PluginError> {
    const auto elem = At(index);
    if (!elem.has_value()) {
        return std::unexpected(elem.error());
    }
    const bool* value = (*elem)->AsBool();
    if (value == nullptr) {
        return std::unexpected(FormatTypeMismatch(index, "a boolean"));
    }
    return *value;
}

auto ArgsView::RequireString(std::size_t index) const -> std::expected<std::string_view, PluginError> {
    const auto elem = At(index);
    if (!elem.has_value()) {
        return std::unexpected(elem.error());
    }
    const std::string* value = (*elem)->AsString();
    if (value == nullptr) {
        return std::unexpected(FormatTypeMismatch(index, "a string"));
    }
    return std::string_view{*value};
}

auto ArgsView::RequireBlob(std::size_t index) const -> std::expected<std::span<const std::byte>, PluginError> {
    const auto elem = At(index);
    if (!elem.has_value()) {
        return std::unexpected(elem.error());
    }
    const auto* value = (*elem)->AsBlob();
    if (value == nullptr) {
        return std::unexpected(FormatTypeMismatch(index, "a blob"));
    }
    return std::span<const std::byte>{*value};
}

auto ArgsView::RequireGeoJson(std::size_t index) const -> std::expected<std::string_view, PluginError> {
    const auto elem = At(index);
    if (!elem.has_value()) {
        return std::unexpected(elem.error());
    }
    const GeoJsonValue* value = (*elem)->AsGeoJson();
    if (value == nullptr) {
        return std::unexpected(FormatTypeMismatch(index, "GeoJSON"));
    }
    return std::string_view{value->json};
}

auto ArgsView::RequireTypedBlob(std::size_t index) const -> std::expected<const TypedBlobValue*, PluginError> {
    const auto elem = At(index);
    if (!elem.has_value()) {
        return std::unexpected(elem.error());
    }
    const TypedBlobValue* value = (*elem)->AsTypedBlob();
    if (value == nullptr) {
        return std::unexpected(FormatTypeMismatch(index, "a typed blob"));
    }
    return value;
}

auto ArgsView::RequireList(std::size_t index) const -> std::expected<const ValueList*, PluginError> {
    const auto elem = At(index);
    if (!elem.has_value()) {
        return std::unexpected(elem.error());
    }
    const ValueList* value = (*elem)->AsList();
    if (value == nullptr) {
        return std::unexpected(FormatTypeMismatch(index, "a list"));
    }
    return value;
}

auto ArgsView::RequireMap(std::size_t index) const -> std::expected<const ValueMap*, PluginError> {
    const auto elem = At(index);
    if (!elem.has_value()) {
        return std::unexpected(elem.error());
    }
    const ValueMap* value = (*elem)->AsMap();
    if (value == nullptr) {
        return std::unexpected(FormatTypeMismatch(index, "a map"));
    }
    return value;
}

}  // namespace aerospike::wasm::sdk
