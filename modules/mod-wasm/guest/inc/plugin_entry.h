#pragma once

#include <concepts>
#include <cstddef>
#include <expected>
#include <functional>
#include <span>
#include <string>
#include <string_view>
#include <type_traits>
#include <utility>

#include "host_abi.h"
#include "plugin_abi.h"
#include "wasm_abi.h"
#include "wire_value.h"

namespace aerospike::wasm {

struct PluginError {
    PluginStatus status = PluginStatus::kDomainError;
    std::string message;
};

using PluginResult = std::expected<Value, PluginError>;

namespace detail {

[[nodiscard]] auto FormatDiagnostic(std::string_view operation, AbiError error) noexcept -> std::string;
[[nodiscard]] auto FormatDiagnostic(std::string_view operation, WireError error) noexcept -> std::string;
[[nodiscard]] auto FormatDiagnostic(std::string_view operation, HostError error) noexcept -> std::string;

template <HostBridge Host>
[[nodiscard]] auto ReportPluginError(Host& host, PluginStatus status, std::string_view message) noexcept -> PluginStatus {
    static_cast<void>(host.SetError(message));
    return status;
}

}  // namespace detail

template <HostBridge Host, typename Fn>
    requires std::invocable<Fn, const ValueList&> && std::same_as<std::invoke_result_t<Fn, const ValueList&>, PluginResult>
[[nodiscard]] auto RunEntry(Host& host, std::span<const std::byte> raw_args, Fn&& fn) noexcept -> PluginStatus {
    Value decoded_root;
    const ValueList empty_args;
    const ValueList* args = &empty_args;

    if (!raw_args.empty()) {
        auto decoded = Decode(raw_args);
        if (!decoded.has_value()) {
            return detail::ReportPluginError(host, PluginStatus::kDecodeError,
                                             detail::FormatDiagnostic("decode arguments", decoded.error()));
        }
        decoded_root = std::move(*decoded);
        args = decoded_root.AsList();
        if (args == nullptr) {
            return detail::ReportPluginError(host, PluginStatus::kInvalidArgs, "arguments root must be a list");
        }
    }

    auto result = std::invoke(std::forward<Fn>(fn), *args);
    if (!result.has_value()) {
        const PluginStatus error_status = result.error().status == PluginStatus::kOk ? PluginStatus::kDomainError : result.error().status;
        return detail::ReportPluginError(host, error_status, result.error().message);
    }

    EncodedValueBuffer encoded;
    if (const auto encode_status = Encode(*result, encoded); !encode_status.has_value()) {
        return detail::ReportPluginError(host, PluginStatus::kEncodeError,
                                         detail::FormatDiagnostic("encode result", encode_status.error()));
    }

    if (const auto set_status = host.SetResultRaw(encoded.Bytes()); !set_status.has_value()) {
        return detail::ReportPluginError(host, PluginStatus::kHostError, detail::FormatDiagnostic("deliver result", set_status.error()));
    }

    return PluginStatus::kOk;
}

template <HostBridge Host, typename Fn>
    requires std::invocable<Fn, const ValueList&> && std::same_as<std::invoke_result_t<Fn, const ValueList&>, PluginResult>
[[nodiscard]] auto RunEntryRaw(Host& host, const std::byte* args_ptr, std::size_t args_len, Fn&& fn) noexcept -> PluginStatus {
    const auto raw_args = MakeSpan(args_ptr, args_len);
    if (!raw_args.has_value()) {
        return detail::ReportPluginError(host, PluginStatus::kAbiError,
                                         detail::FormatDiagnostic("invalid argument buffer", raw_args.error()));
    }
    return RunEntry(host, *raw_args, std::forward<Fn>(fn));
}

}  // namespace aerospike::wasm
