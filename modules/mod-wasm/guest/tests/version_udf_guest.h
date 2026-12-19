#pragma once

#include <cstddef>
#include <cstdint>

[[clang::export_name("version")]]
auto Version(const std::byte* args_ptr, std::size_t args_len) noexcept -> std::int32_t;
