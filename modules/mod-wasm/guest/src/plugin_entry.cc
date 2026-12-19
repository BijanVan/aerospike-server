#include "plugin_entry.h"

#include <string>
#include <string_view>

#include "plugin_abi.h"
#include "wasm_abi.h"
#include "wire_value.h"

namespace aerospike::wasm::detail {

namespace {

[[nodiscard]] auto JoinDiagnostic(std::string_view operation, std::string_view detail_text) noexcept -> std::string {
    constexpr std::string_view separator = ": ";
    std::string formatted;
    formatted.reserve(operation.size() + separator.size() + detail_text.size());
    formatted.append(operation);
    formatted.append(separator);
    formatted.append(detail_text);
    return formatted;
}

}  // namespace

auto FormatDiagnostic(std::string_view operation, AbiError error) noexcept -> std::string {
    return JoinDiagnostic(operation, ToString(error));
}

auto FormatDiagnostic(std::string_view operation, WireError error) noexcept -> std::string {
    return JoinDiagnostic(operation, ToString(error));
}

auto FormatDiagnostic(std::string_view operation, HostError error) noexcept -> std::string {
    return JoinDiagnostic(operation, ToString(error));
}

}  // namespace aerospike::wasm::detail
