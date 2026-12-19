#pragma once

#include <cstddef>
#include <cstdint>

[[clang::export_name("echo")]]
auto Echo(const std::byte* args_ptr, std::size_t args_len) noexcept -> std::int32_t;

[[clang::export_name("bump_slot_counter")]]
auto BumpSlotCounter(const std::byte* args_ptr, std::size_t args_len) noexcept -> std::int32_t;

[[clang::export_name("increment_bin")]]
auto IncrementBin(const std::byte* args_ptr, std::size_t args_len) noexcept -> std::int32_t;

[[clang::export_name("record_summary")]]
auto RecordSummary(const std::byte* args_ptr, std::size_t args_len) noexcept -> std::int32_t;

[[clang::export_name("remove_bin_and_update")]]
auto RemoveBinAndUpdate(const std::byte* args_ptr, std::size_t args_len) noexcept -> std::int32_t;

[[clang::export_name("busy_spin")]]
auto BusySpin(const std::byte* args_ptr, std::size_t args_len) noexcept -> std::int32_t;

[[clang::export_name("trap_now")]]
auto TrapNow(const std::byte* args_ptr, std::size_t args_len) noexcept -> std::int32_t;

[[clang::export_name("grow_memory_pages")]]
auto GrowMemoryPages(const std::byte* args_ptr, std::size_t args_len) noexcept -> std::int32_t;
