#include "plugin_abi.h"

#include <cstdint>
#include <optional>
#include <string_view>

namespace aerospike::wasm {

auto LogLevelFromWireCode(std::int32_t code) noexcept -> std::optional<LogLevel> {
    switch (code) {
        case ToWireCode(LogLevel::kError):
            return LogLevel::kError;
        case ToWireCode(LogLevel::kWarn):
            return LogLevel::kWarn;
        case ToWireCode(LogLevel::kInfo):
            return LogLevel::kInfo;
        case ToWireCode(LogLevel::kDebug):
            return LogLevel::kDebug;
        default:
            return std::nullopt;
    }
}

auto StreamScopeFromWireCode(std::int32_t code) noexcept -> std::optional<StreamScope> {
    switch (code) {
        case ToWireCode(StreamScope::kServer):
            return StreamScope::kServer;
        case ToWireCode(StreamScope::kClient):
            return StreamScope::kClient;
        default:
            return std::nullopt;
    }
}

auto StreamItemKindFromWireCode(std::uint8_t code) noexcept -> std::optional<StreamItemKind> {
    switch (code) {
        case ToWireCode(StreamItemKind::kEnd):
            return StreamItemKind::kEnd;
        case ToWireCode(StreamItemKind::kRecord):
            return StreamItemKind::kRecord;
        case ToWireCode(StreamItemKind::kValue):
            return StreamItemKind::kValue;
        default:
            return std::nullopt;
    }
}

auto HostErrorFromWireCode(std::int64_t code) noexcept -> HostError {
    switch (code) {
        case ToWireCode(HostError::kInternal):
            return HostError::kInternal;
        case ToWireCode(HostError::kNotFound):
            return HostError::kNotFound;
        case ToWireCode(HostError::kInvalidArgument):
            return HostError::kInvalidArgument;
        case ToWireCode(HostError::kTooLarge):
            return HostError::kTooLarge;
        case ToWireCode(HostError::kRetryLimitExceeded):
            return HostError::kRetryLimitExceeded;
        case ToWireCode(HostError::kUnsupported):
            return HostError::kUnsupported;
        case ToWireCode(HostError::kTimeout):
            return HostError::kTimeout;
        case ToWireCode(HostError::kStorageError):
            return HostError::kStorageError;
        case ToWireCode(HostError::kInvalidResponse):
        default:
            return HostError::kInvalidResponse;
    }
}

auto PluginStatusFromWireCode(std::int32_t code) noexcept -> std::optional<PluginStatus> {
    switch (code) {
        case ToWireCode(PluginStatus::kOk):
            return PluginStatus::kOk;
        case ToWireCode(PluginStatus::kAbiError):
            return PluginStatus::kAbiError;
        case ToWireCode(PluginStatus::kDecodeError):
            return PluginStatus::kDecodeError;
        case ToWireCode(PluginStatus::kEncodeError):
            return PluginStatus::kEncodeError;
        case ToWireCode(PluginStatus::kInvalidArgs):
            return PluginStatus::kInvalidArgs;
        case ToWireCode(PluginStatus::kDomainError):
            return PluginStatus::kDomainError;
        case ToWireCode(PluginStatus::kHostError):
            return PluginStatus::kHostError;
        default:
            return std::nullopt;
    }
}

auto ToString(LogLevel level) noexcept -> std::string_view {
    switch (level) {
        case LogLevel::kError:
            return "error";
        case LogLevel::kWarn:
            return "warn";
        case LogLevel::kInfo:
            return "info";
        case LogLevel::kDebug:
            return "debug";
    }
    return "unknown log level";
}

auto ToString(StreamScope scope) noexcept -> std::string_view {
    switch (scope) {
        case StreamScope::kServer:
            return "server";
        case StreamScope::kClient:
            return "client";
    }
    return "unknown stream scope";
}

auto ToString(StreamItemKind kind) noexcept -> std::string_view {
    switch (kind) {
        case StreamItemKind::kEnd:
            return "end";
        case StreamItemKind::kRecord:
            return "record";
        case StreamItemKind::kValue:
            return "value";
    }
    return "unknown stream item kind";
}

auto ToString(HostError error) noexcept -> std::string_view {
    switch (error) {
        case HostError::kInternal:
            return "host internal error";
        case HostError::kNotFound:
            return "not found";
        case HostError::kInvalidArgument:
            return "invalid host argument";
        case HostError::kTooLarge:
            return "payload too large";
        case HostError::kRetryLimitExceeded:
            return "host read retry limit exceeded";
        case HostError::kInvalidResponse:
            return "invalid host response";
        case HostError::kUnsupported:
            return "unsupported host operation";
        case HostError::kTimeout:
            return "host operation timed out";
        case HostError::kStorageError:
            return "storage operation failed";
    }
    return "unknown host error";
}

auto ToString(PluginStatus status) noexcept -> std::string_view {
    switch (status) {
        case PluginStatus::kOk:
            return "ok";
        case PluginStatus::kAbiError:
            return "ABI error";
        case PluginStatus::kDecodeError:
            return "wire decode error";
        case PluginStatus::kEncodeError:
            return "wire encode error";
        case PluginStatus::kInvalidArgs:
            return "invalid arguments";
        case PluginStatus::kDomainError:
            return "domain error";
        case PluginStatus::kHostError:
            return "host error";
    }
    return "unknown plugin status";
}

}  // namespace aerospike::wasm
