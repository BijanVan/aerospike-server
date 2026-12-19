#pragma once

#include <cstddef>
#include <span>
#include <string>

namespace aerospike::wasm::detail {

inline constexpr std::size_t kSha256HexLength = 64U;

// Computes the FIPS 180-4 SHA-256 digest of `data` as 64 lowercase hexadecimal characters.
[[nodiscard]] auto Sha256Hex(std::span<const std::byte> data) -> std::string;

}  // namespace aerospike::wasm::detail
