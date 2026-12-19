#pragma once

#include <cstddef>
#include <cstdint>

[[clang::export_name("sum_bin")]]
auto SumBin(const std::byte* args_ptr, std::size_t args_len) noexcept -> std::int32_t;

[[clang::export_name("filter_gt")]]
auto FilterGt(const std::byte* args_ptr, std::size_t args_len) noexcept -> std::int32_t;

[[clang::export_name("group_sum")]]
auto GroupSum(const std::byte* args_ptr, std::size_t args_len) noexcept -> std::int32_t;

[[clang::export_name("record_meta_emit")]]
auto RecordMetaEmit(const std::byte* args_ptr, std::size_t args_len) noexcept -> std::int32_t;

[[clang::export_name("echo_values")]]
auto EchoValues(const std::byte* args_ptr, std::size_t args_len) noexcept -> std::int32_t;

[[clang::export_name("probe_stream_guards")]]
auto ProbeStreamGuards(const std::byte* args_ptr, std::size_t args_len) noexcept -> std::int32_t;

[[clang::export_name("stream_slot_counter")]]
auto StreamSlotCounter(const std::byte* args_ptr, std::size_t args_len) noexcept -> std::int32_t;

[[clang::export_name("stream_trap")]]
auto StreamTrap(const std::byte* args_ptr, std::size_t args_len) noexcept -> std::int32_t;

[[clang::export_name("stream_domain_error")]]
auto StreamDomainError(const std::byte* args_ptr, std::size_t args_len) noexcept -> std::int32_t;

[[clang::export_name("stream_spin")]]
auto StreamSpin(const std::byte* args_ptr, std::size_t args_len) noexcept -> std::int32_t;

[[clang::export_name("stream_oversized_write")]]
auto StreamOversizedWrite(const std::byte* args_ptr, std::size_t args_len) noexcept -> std::int32_t;

[[clang::export_name("stream_write_count")]]
auto StreamWriteCount(const std::byte* args_ptr, std::size_t args_len) noexcept -> std::int32_t;
