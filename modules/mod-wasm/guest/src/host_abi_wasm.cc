#include <cstddef>
#include <cstdint>
#include <expected>
#include <span>
#include <string_view>

#include "host_abi.h"
#include "plugin_abi.h"

namespace aerospike::wasm {

namespace host_imports {

[[clang::import_module("host"), clang::import_name("log")]]
extern auto ImportHostLog(std::int32_t level, const char* msg_ptr, std::size_t msg_len) noexcept -> void;

[[clang::import_module("host"), clang::import_name("now_ms")]]
extern auto ImportHostNowMs() noexcept -> std::int64_t;

[[clang::import_module("host"), clang::import_name("random_u64")]]
extern auto ImportHostRandomU64(std::uint64_t* out_ptr) noexcept -> std::int32_t;

[[clang::import_module("host"), clang::import_name("state_get")]]
extern auto ImportHostStateGet(const char* key_ptr, std::size_t key_len, std::byte* dst_ptr, std::size_t dst_cap) noexcept -> std::int64_t;

[[clang::import_module("host"), clang::import_name("state_set")]]
extern auto ImportHostStateSet(const char* key_ptr, std::size_t key_len, const std::byte* val_ptr, std::size_t val_len) noexcept
    -> std::int32_t;

[[clang::import_module("host"), clang::import_name("result_set")]]
extern auto ImportHostResultSet(const std::byte* val_ptr, std::size_t val_len) noexcept -> std::int32_t;

[[clang::import_module("host"), clang::import_name("result_error")]]
extern auto ImportHostResultError(const char* msg_ptr, std::size_t msg_len) noexcept -> std::int32_t;

[[clang::import_module("host"), clang::import_name("rec_get_bin")]]
extern auto ImportRecGetBin(const char* name_ptr, std::size_t name_len, std::byte* dst_ptr, std::size_t dst_cap) noexcept -> std::int64_t;

[[clang::import_module("host"), clang::import_name("rec_set_bin")]]
extern auto ImportRecSetBin(const char* name_ptr, std::size_t name_len, const std::byte* val_ptr, std::size_t val_len) noexcept
    -> std::int32_t;

[[clang::import_module("host"), clang::import_name("rec_remove_bin")]]
extern auto ImportRecRemoveBin(const char* name_ptr, std::size_t name_len) noexcept -> std::int32_t;

[[clang::import_module("host"), clang::import_name("rec_num_bins")]]
extern auto ImportRecNumBins() noexcept -> std::int32_t;

[[clang::import_module("host"), clang::import_name("rec_bin_names")]]
extern auto ImportRecBinNames(std::byte* dst_ptr, std::size_t dst_cap) noexcept -> std::int64_t;

[[clang::import_module("host"), clang::import_name("rec_key")]]
extern auto ImportRecKey(std::byte* dst_ptr, std::size_t dst_cap) noexcept -> std::int64_t;

[[clang::import_module("host"), clang::import_name("rec_digest")]]
extern auto ImportRecDigest(std::byte* dst_ptr, std::size_t dst_cap) noexcept -> std::int64_t;

[[clang::import_module("host"), clang::import_name("rec_setname")]]
extern auto ImportRecSetName(std::byte* dst_ptr, std::size_t dst_cap) noexcept -> std::int64_t;

[[clang::import_module("host"), clang::import_name("rec_gen")]]
extern auto ImportRecGen() noexcept -> std::int32_t;

[[clang::import_module("host"), clang::import_name("rec_ttl")]]
extern auto ImportRecTtl() noexcept -> std::int64_t;

[[clang::import_module("host"), clang::import_name("rec_set_ttl")]]
extern auto ImportRecSetTtl(std::uint32_t ttl) noexcept -> std::int32_t;

[[clang::import_module("host"), clang::import_name("rec_drop_key")]]
extern auto ImportRecDropKey() noexcept -> std::int32_t;

[[clang::import_module("host"), clang::import_name("rec_last_update_time")]]
extern auto ImportRecLastUpdateTime() noexcept -> std::int64_t;

[[clang::import_module("host"), clang::import_name("rec_size")]]
extern auto ImportRecSize() noexcept -> std::int64_t;

[[clang::import_module("host"), clang::import_name("aerospike_create")]]
extern auto ImportAerospikeCreate() noexcept -> std::int32_t;

[[clang::import_module("host"), clang::import_name("aerospike_update")]]
extern auto ImportAerospikeUpdate() noexcept -> std::int32_t;

[[clang::import_module("host"), clang::import_name("aerospike_exists")]]
extern auto ImportAerospikeExists() noexcept -> std::int32_t;

[[clang::import_module("host"), clang::import_name("aerospike_remove")]]
extern auto ImportAerospikeRemove() noexcept -> std::int32_t;

[[clang::import_module("host"), clang::import_name("stream_scope")]]
extern auto ImportStreamScope() noexcept -> std::int32_t;

[[clang::import_module("host"), clang::import_name("stream_read")]]
extern auto ImportStreamRead(std::uint8_t* kind_ptr, std::byte* dst_ptr, std::size_t dst_cap) noexcept -> std::int64_t;

[[clang::import_module("host"), clang::import_name("stream_write")]]
extern auto ImportStreamWrite(const std::byte* val_ptr, std::size_t val_len) noexcept -> std::int32_t;

}  // namespace host_imports

auto WasmHost::Log(LogLevel level, std::string_view message) noexcept -> void {
    host_imports::ImportHostLog(ToWireCode(level), message.data(), message.size());
}

auto WasmHost::NowMs() noexcept -> std::expected<std::int64_t, HostError> { return ValidateNowMsResponse(host_imports::ImportHostNowMs()); }

auto WasmHost::RandomU64() noexcept -> std::expected<std::uint64_t, HostError> {
    std::uint64_t value = 0ULL;
    const auto status = ValidateHostStatus(host_imports::ImportHostRandomU64(&value));
    if (!status.has_value()) {
        return std::unexpected(status.error());
    }
    return value;
}

auto WasmHost::StateGetRaw(std::string_view key, std::span<std::byte> dst) noexcept -> std::int64_t {
    return host_imports::ImportHostStateGet(key.data(), key.size(), dst.data(), dst.size());
}

auto WasmHost::StateSetRaw(std::string_view key, std::span<const std::byte> payload) noexcept -> std::expected<void, HostError> {
    return ValidateHostStatus(host_imports::ImportHostStateSet(key.data(), key.size(), payload.data(), payload.size()));
}

auto WasmHost::SetResultRaw(std::span<const std::byte> payload) noexcept -> std::expected<void, HostError> {
    return ValidateHostStatus(host_imports::ImportHostResultSet(payload.data(), payload.size()));
}

auto WasmHost::SetError(std::string_view message) noexcept -> std::expected<void, HostError> {
    return ValidateHostStatus(host_imports::ImportHostResultError(message.data(), message.size()));
}

auto WasmHost::RecGetBinRaw(std::string_view bin_name, std::span<std::byte> dst) noexcept -> std::int64_t {
    return host_imports::ImportRecGetBin(bin_name.data(), bin_name.size(), dst.data(), dst.size());
}

auto WasmHost::RecSetBinRaw(std::string_view bin_name, std::span<const std::byte> payload) noexcept -> std::expected<void, HostError> {
    return ValidateHostStatus(host_imports::ImportRecSetBin(bin_name.data(), bin_name.size(), payload.data(), payload.size()));
}

auto WasmHost::RecRemoveBin(std::string_view bin_name) noexcept -> std::expected<void, HostError> {
    return ValidateHostStatus(host_imports::ImportRecRemoveBin(bin_name.data(), bin_name.size()));
}

auto WasmHost::RecNumBins() noexcept -> std::expected<std::uint16_t, HostError> {
    return ValidateU16Response(host_imports::ImportRecNumBins());
}

auto WasmHost::RecBinNamesRaw(std::span<std::byte> dst) noexcept -> std::int64_t {
    return host_imports::ImportRecBinNames(dst.data(), dst.size());
}

auto WasmHost::RecKeyRaw(std::span<std::byte> dst) noexcept -> std::int64_t { return host_imports::ImportRecKey(dst.data(), dst.size()); }

auto WasmHost::RecDigestRaw(std::span<std::byte> dst) noexcept -> std::int64_t {
    return host_imports::ImportRecDigest(dst.data(), dst.size());
}

auto WasmHost::RecSetNameRaw(std::span<std::byte> dst) noexcept -> std::int64_t {
    return host_imports::ImportRecSetName(dst.data(), dst.size());
}

auto WasmHost::RecGen() noexcept -> std::expected<std::uint16_t, HostError> { return ValidateU16Response(host_imports::ImportRecGen()); }

auto WasmHost::RecTtl() noexcept -> std::expected<std::uint32_t, HostError> { return ValidateU32Response(host_imports::ImportRecTtl()); }

auto WasmHost::RecSetTtl(std::uint32_t ttl) noexcept -> std::expected<void, HostError> {
    return ValidateHostStatus(host_imports::ImportRecSetTtl(ttl));
}

auto WasmHost::RecDropKey() noexcept -> std::expected<void, HostError> { return ValidateHostStatus(host_imports::ImportRecDropKey()); }

auto WasmHost::RecLastUpdateTimeMs() noexcept -> std::expected<std::uint64_t, HostError> {
    return ValidateU64Response(host_imports::ImportRecLastUpdateTime());
}

auto WasmHost::RecSize() noexcept -> std::expected<std::uint32_t, HostError> { return ValidateU32Response(host_imports::ImportRecSize()); }

auto WasmHost::AerospikeCreate() noexcept -> std::expected<void, HostError> {
    return ValidateHostStatus(host_imports::ImportAerospikeCreate());
}

auto WasmHost::AerospikeUpdate() noexcept -> std::expected<void, HostError> {
    return ValidateHostStatus(host_imports::ImportAerospikeUpdate());
}

auto WasmHost::AerospikeExists() noexcept -> std::expected<bool, HostError> {
    return ValidateBoolStatus(host_imports::ImportAerospikeExists());
}

auto WasmHost::AerospikeRemove() noexcept -> std::expected<void, HostError> {
    return ValidateHostStatus(host_imports::ImportAerospikeRemove());
}

auto WasmHost::StreamScope() noexcept -> std::expected<aerospike::wasm::StreamScope, HostError> {
    return ValidateStreamScopeResponse(host_imports::ImportStreamScope());
}

auto WasmHost::StreamReadRaw(std::uint8_t& out_kind, std::span<std::byte> dst) noexcept -> std::int64_t {
    return host_imports::ImportStreamRead(&out_kind, dst.data(), dst.size());
}

auto WasmHost::StreamWriteRaw(std::span<const std::byte> payload) noexcept -> std::expected<void, HostError> {
    return ValidateHostStatus(host_imports::ImportStreamWrite(payload.data(), payload.size()));
}

}  // namespace aerospike::wasm
