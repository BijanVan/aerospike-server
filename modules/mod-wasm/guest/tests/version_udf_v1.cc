#include <cstddef>
#include <cstdint>

#include "aerospike_udf.h"
#include "version_udf_guest.h"

auto Version(const std::byte* args_ptr, std::size_t args_len) noexcept -> std::int32_t {
    return aerospike::wasm::sdk::DispatchRecordUdf(
        args_ptr, args_len, [](aerospike::wasm::sdk::ArgsView /*args*/) -> aerospike::wasm::sdk::PluginResult {
            return aerospike::wasm::sdk::Value::Int64(1);
        });
}
