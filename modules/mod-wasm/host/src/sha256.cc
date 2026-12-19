#include "sha256.h"

#include <array>
#include <bit>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <span>
#include <string>

namespace aerospike::wasm::detail {

namespace {

constexpr std::size_t kBlockBytes = 64U;
constexpr std::size_t kScheduleWords = 64U;
constexpr std::size_t kStateWords = 8U;
constexpr std::size_t kLengthFieldBytes = 8U;
constexpr std::uint32_t kBitsPerByte = 8U;
constexpr std::uint8_t kPadLeadByte = 0x80U;

constexpr std::array<std::uint32_t, kStateWords> kInitialHash{
    0x6A09E667U, 0xBB67AE85U, 0x3C6EF372U, 0xA54FF53AU, 0x510E527FU, 0x9B05688CU, 0x1F83D9ABU, 0x5BE0CD19U,
};

constexpr std::array<std::uint32_t, kScheduleWords> kRoundConstants{
    0x428A2F98U, 0x71374491U, 0xB5C0FBCFU, 0xE9B5DBA5U, 0x3956C25BU, 0x59F111F1U, 0x923F82A4U, 0xAB1C5ED5U,
    0xD807AA98U, 0x12835B01U, 0x243185BEU, 0x550C7DC3U, 0x72BE5D74U, 0x80DEB1FEU, 0x9BDC06A7U, 0xC19BF174U,
    0xE49B69C1U, 0xEFBE4786U, 0x0FC19DC6U, 0x240CA1CCU, 0x2DE92C6FU, 0x4A7484AAU, 0x5CB0A9DCU, 0x76F988DAU,
    0x983E5152U, 0xA831C66DU, 0xB00327C8U, 0xBF597FC7U, 0xC6E00BF3U, 0xD5A79147U, 0x06CA6351U, 0x14292967U,
    0x27B70A85U, 0x2E1B2138U, 0x4D2C6DFCU, 0x53380D13U, 0x650A7354U, 0x766A0ABBU, 0x81C2C92EU, 0x92722C85U,
    0xA2BFE8A1U, 0xA81A664BU, 0xC24B8B70U, 0xC76C51A3U, 0xD192E819U, 0xD6990624U, 0xF40E3585U, 0x106AA070U,
    0x19A4C116U, 0x1E376C08U, 0x2748774CU, 0x34B0BCB5U, 0x391C0CB3U, 0x4ED8AA4AU, 0x5B9CCA4FU, 0x682E6FF3U,
    0x748F82EEU, 0x78A5636FU, 0x84C87814U, 0x8CC70208U, 0x90BEFFFAU, 0xA4506CEBU, 0xBEF9A3F7U, 0xC67178F2U,
};

[[nodiscard]] constexpr auto LoadBe32(std::span<const std::byte, 4U> bytes) noexcept -> std::uint32_t {
    std::uint32_t word = 0U;
    for (const std::byte byte : bytes) {
        word = (word << kBitsPerByte) | static_cast<std::uint32_t>(std::to_integer<std::uint8_t>(byte));
    }
    return word;
}

auto CompressBlock(std::array<std::uint32_t, kStateWords>& state, std::span<const std::byte, kBlockBytes> block) noexcept -> void {
    std::array<std::uint32_t, kScheduleWords> schedule{};
    for (std::size_t idx = 0U; idx < 16U; ++idx) {
        schedule.at(idx) = LoadBe32(block.subspan(idx * 4U, 4U).first<4U>());
    }
    constexpr int s0_rot_a = 7;
    constexpr int s0_rot_b = 18;
    constexpr unsigned s0_shift = 3U;
    constexpr int s1_rot_a = 17;
    constexpr int s1_rot_b = 19;
    constexpr unsigned s1_shift = 10U;
    constexpr std::size_t lag_15 = 15U;
    constexpr std::size_t lag_7 = 7U;
    for (std::size_t idx = 16U; idx < kScheduleWords; ++idx) {
        const std::uint32_t w15 = schedule.at(idx - lag_15);
        const std::uint32_t w2 = schedule.at(idx - 2U);
        const std::uint32_t s0 = std::rotr(w15, s0_rot_a) ^ std::rotr(w15, s0_rot_b) ^ (w15 >> s0_shift);
        const std::uint32_t s1 = std::rotr(w2, s1_rot_a) ^ std::rotr(w2, s1_rot_b) ^ (w2 >> s1_shift);
        schedule.at(idx) = schedule.at(idx - 16U) + s0 + schedule.at(idx - lag_7) + s1;
    }

    auto [a, b, c, d, e, f, g, h] = state;
    constexpr int sum1_r1 = 6;
    constexpr int sum1_r2 = 11;
    constexpr int sum1_r3 = 25;
    constexpr int sum0_r1 = 2;
    constexpr int sum0_r2 = 13;
    constexpr int sum0_r3 = 22;

    for (std::size_t idx = 0U; idx < kScheduleWords; ++idx) {
        const std::uint32_t s1 = std::rotr(e, sum1_r1) ^ std::rotr(e, sum1_r2) ^ std::rotr(e, sum1_r3);
        const std::uint32_t ch = (e & f) ^ ((~e) & g);
        const std::uint32_t temp1 = h + s1 + ch + kRoundConstants.at(idx) + schedule.at(idx);
        const std::uint32_t s0 = std::rotr(a, sum0_r1) ^ std::rotr(a, sum0_r2) ^ std::rotr(a, sum0_r3);
        const std::uint32_t maj = (a & b) ^ (a & c) ^ (b & c);
        const std::uint32_t temp2 = s0 + maj;

        h = g;
        g = f;
        f = e;
        e = d + temp1;
        d = c;
        c = b;
        b = a;
        a = temp1 + temp2;
    }

    const std::array<std::uint32_t, kStateWords> delta{a, b, c, d, e, f, g, h};
    for (std::size_t idx = 0U; idx < kStateWords; ++idx) {
        state.at(idx) += delta.at(idx);
    }
}

[[nodiscard]] auto FormatDigestHex(const std::array<std::uint32_t, kStateWords>& state) -> std::string {
    constexpr std::array<char, 16U> hex_digits{'0', '1', '2', '3', '4', '5', '6', '7', '8', '9', 'a', 'b', 'c', 'd', 'e', 'f'};
    constexpr std::uint32_t nibble_mask = 0xFU;
    constexpr std::uint32_t nibbles_per_word = 8U;
    constexpr std::uint32_t bits_per_nibble = 4U;

    std::string out;
    out.reserve(kSha256HexLength);
    for (const std::uint32_t word : state) {
        for (std::uint32_t nibble = nibbles_per_word; nibble > 0U; --nibble) {
            const std::uint32_t shift = (nibble - 1U) * bits_per_nibble;
            out.push_back(hex_digits.at((word >> shift) & nibble_mask));
        }
    }
    return out;
}

}  // namespace

auto Sha256Hex(std::span<const std::byte> data) -> std::string {
    std::array<std::uint32_t, kStateWords> state = kInitialHash;

    std::size_t offset = 0U;
    while (data.size() - offset >= kBlockBytes) {
        CompressBlock(state, data.subspan(offset, kBlockBytes).first<kBlockBytes>());
        offset += kBlockBytes;
    }

    std::array<std::byte, kBlockBytes> tail{};
    const std::size_t remaining = data.size() - offset;
    if (remaining > 0U) {
        std::memcpy(tail.data(), data.subspan(offset, remaining).data(), remaining);
    }
    tail.at(remaining) = static_cast<std::byte>(kPadLeadByte);

    if (remaining >= kBlockBytes - kLengthFieldBytes) {
        CompressBlock(state, std::span<const std::byte, kBlockBytes>{tail});
        tail.fill(std::byte{0});
    }

    const std::uint64_t bit_len = std::uint64_t{data.size()} * kBitsPerByte;
    constexpr std::uint64_t byte_mask = 0xFFULL;
    for (std::size_t idx = 0U; idx < kLengthFieldBytes; ++idx) {
        const auto shift = static_cast<std::uint32_t>((kLengthFieldBytes - 1U - idx) * kBitsPerByte);
        tail.at(kBlockBytes - kLengthFieldBytes + idx) = static_cast<std::byte>((bit_len >> shift) & byte_mask);
    }
    CompressBlock(state, std::span<const std::byte, kBlockBytes>{tail});

    return FormatDigestHex(state);
}

}  // namespace aerospike::wasm::detail
