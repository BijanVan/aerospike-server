#pragma once

#include <cstddef>
#include <cstdint>

[[clang::export_name("echo")]]
auto Echo(const std::byte* args_ptr, std::size_t args_len) noexcept -> std::int32_t;

[[clang::export_name("echo_all")]]
auto EchoAll(const std::byte* args_ptr, std::size_t args_len) noexcept -> std::int32_t;

[[clang::export_name("bump_slot_counter")]]
auto BumpSlotCounter(const std::byte* args_ptr, std::size_t args_len) noexcept -> std::int32_t;

[[clang::export_name("get_slot_counter")]]
auto GetSlotCounter(const std::byte* args_ptr, std::size_t args_len) noexcept -> std::int32_t;

[[clang::export_name("increment_bin")]]
auto IncrementBin(const std::byte* args_ptr, std::size_t args_len) noexcept -> std::int32_t;

[[clang::export_name("get_bin")]]
auto GetBin(const std::byte* args_ptr, std::size_t args_len) noexcept -> std::int32_t;

[[clang::export_name("set_bin")]]
auto SetBin(const std::byte* args_ptr, std::size_t args_len) noexcept -> std::int32_t;

[[clang::export_name("remove_bin")]]
auto RemoveBin(const std::byte* args_ptr, std::size_t args_len) noexcept -> std::int32_t;

[[clang::export_name("remove_record")]]
auto RemoveRecord(const std::byte* args_ptr, std::size_t args_len) noexcept -> std::int32_t;

[[clang::export_name("record_summary")]]
auto RecordSummary(const std::byte* args_ptr, std::size_t args_len) noexcept -> std::int32_t;

[[clang::export_name("set_ttl")]]
auto SetTtl(const std::byte* args_ptr, std::size_t args_len) noexcept -> std::int32_t;

[[clang::export_name("drop_key")]]
auto DropKey(const std::byte* args_ptr, std::size_t args_len) noexcept -> std::int32_t;

[[clang::export_name("update_then_trap")]]
auto UpdateThenTrap(const std::byte* args_ptr, std::size_t args_len) noexcept -> std::int32_t;

[[clang::export_name("update_then_error")]]
auto UpdateThenError(const std::byte* args_ptr, std::size_t args_len) noexcept -> std::int32_t;

[[clang::export_name("update_then_spin")]]
auto UpdateThenSpin(const std::byte* args_ptr, std::size_t args_len) noexcept -> std::int32_t;

[[clang::export_name("update_set_result_then_spin")]]
auto UpdateSetResultThenSpin(const std::byte* args_ptr, std::size_t args_len) noexcept -> std::int32_t;

[[clang::export_name("busy_spin")]]
auto BusySpin(const std::byte* args_ptr, std::size_t args_len) noexcept -> std::int32_t;

[[clang::export_name("spin_with_clock")]]
auto SpinWithClock(const std::byte* args_ptr, std::size_t args_len) noexcept -> std::int32_t;

[[clang::export_name("trap_now")]]
auto TrapNow(const std::byte* args_ptr, std::size_t args_len) noexcept -> std::int32_t;

[[clang::export_name("grow_memory_pages")]]
auto GrowMemoryPages(const std::byte* args_ptr, std::size_t args_len) noexcept -> std::int32_t;

[[clang::export_name("alloc_or_trap")]]
auto AllocOrTrap(const std::byte* args_ptr, std::size_t args_len) noexcept -> std::int32_t;

[[clang::export_name("return_invalid_map_key")]]
auto ReturnInvalidMapKey(const std::byte* args_ptr, std::size_t args_len) noexcept -> std::int32_t;

[[clang::export_name("return_duplicate_map_key")]]
auto ReturnDuplicateMapKey(const std::byte* args_ptr, std::size_t args_len) noexcept -> std::int32_t;

[[clang::export_name("return_nul_map_key")]]
auto ReturnNulMapKey(const std::byte* args_ptr, std::size_t args_len) noexcept -> std::int32_t;

[[clang::export_name("set_invalid_geojson")]]
auto SetInvalidGeoJson(const std::byte* args_ptr, std::size_t args_len) noexcept -> std::int32_t;

[[clang::export_name("set_invalid_hll")]]
auto SetInvalidHll(const std::byte* args_ptr, std::size_t args_len) noexcept -> std::int32_t;

[[clang::export_name("set_valid_geojson")]]
auto SetValidGeoJson(const std::byte* args_ptr, std::size_t args_len) noexcept -> std::int32_t;

[[clang::export_name("copy_bin_roundtrip")]]
auto CopyBinRoundtrip(const std::byte* args_ptr, std::size_t args_len) noexcept -> std::int32_t;

[[clang::export_name("return_large_string")]]
auto ReturnLargeString(const std::byte* args_ptr, std::size_t args_len) noexcept -> std::int32_t;

[[clang::export_name("write_many_bins")]]
auto WriteManyBins(const std::byte* args_ptr, std::size_t args_len) noexcept -> std::int32_t;

[[clang::export_name("bg_append_bin")]]
auto BgAppendBin(const std::byte* args_ptr, std::size_t args_len) noexcept -> std::int32_t;

[[clang::export_name("bg_geojson_arg")]]
auto BgGeoJsonArg(const std::byte* args_ptr, std::size_t args_len) noexcept -> std::int32_t;
