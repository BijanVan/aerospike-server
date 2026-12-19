#include "wire_value.h"

#include <algorithm>
#include <array>
#include <bit>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <expected>
#include <functional>
#include <limits>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <unordered_set>
#include <utility>
#include <variant>
#include <vector>

#include "plugin_abi.h"

namespace aerospike::wasm {

namespace {

constexpr std::uint32_t kBitsPerByte = 8U;
constexpr std::uint8_t kByteMask = 0xFFU;
constexpr std::size_t kU32Bytes = sizeof(std::uint32_t);
constexpr std::size_t kU64Bytes = sizeof(std::uint64_t);

constexpr std::uint8_t kUtf8AsciiMax = 0x7FU;
constexpr std::uint8_t kUtf8ContMin = 0x80U;
constexpr std::uint8_t kUtf8ContMax = 0xBFU;
constexpr std::uint8_t kUtf8TwoMin = 0xC2U;
constexpr std::uint8_t kUtf8TwoMax = 0xDFU;
constexpr std::uint8_t kUtf8ThreeE0 = 0xE0U;
constexpr std::uint8_t kUtf8ThreeE0SecondMin = 0xA0U;
constexpr std::uint8_t kUtf8ThreeLowMin = 0xE1U;
constexpr std::uint8_t kUtf8ThreeLowMax = 0xECU;
constexpr std::uint8_t kUtf8ThreeEd = 0xEDU;
constexpr std::uint8_t kUtf8ThreeEdSecondMax = 0x9FU;
constexpr std::uint8_t kUtf8ThreeHighMin = 0xEEU;
constexpr std::uint8_t kUtf8ThreeHighMax = 0xEFU;
constexpr std::uint8_t kUtf8FourF0 = 0xF0U;
constexpr std::uint8_t kUtf8FourF0SecondMin = 0x90U;
constexpr std::uint8_t kUtf8FourMidMin = 0xF1U;
constexpr std::uint8_t kUtf8FourMidMax = 0xF3U;
constexpr std::uint8_t kUtf8FourF4 = 0xF4U;
constexpr std::uint8_t kUtf8FourF4SecondMax = 0x8FU;

[[nodiscard]] constexpr auto IsContinuationByte(std::uint8_t byte) noexcept -> bool { return byte >= kUtf8ContMin && byte <= kUtf8ContMax; }

[[nodiscard]] constexpr auto ValidateThreeByteUtf8(std::uint8_t b0, std::uint8_t b1, std::uint8_t b2) noexcept -> bool {
    if (!IsContinuationByte(b2)) {
        return false;
    }
    if (b0 == kUtf8ThreeE0) {
        return b1 >= kUtf8ThreeE0SecondMin && b1 <= kUtf8ContMax;
    }
    if (b0 == kUtf8ThreeEd) {
        return b1 >= kUtf8ContMin && b1 <= kUtf8ThreeEdSecondMax;
    }
    return IsContinuationByte(b1);
}

[[nodiscard]] constexpr auto ValidateFourByteUtf8(std::uint8_t b0, std::uint8_t b1, std::uint8_t b2, std::uint8_t b3) noexcept -> bool {
    if (!IsContinuationByte(b2) || !IsContinuationByte(b3)) {
        return false;
    }
    if (b0 == kUtf8FourF0) {
        return b1 >= kUtf8FourF0SecondMin && b1 <= kUtf8ContMax;
    }
    if (b0 == kUtf8FourF4) {
        return b1 >= kUtf8ContMin && b1 <= kUtf8FourF4SecondMax;
    }
    return IsContinuationByte(b1);
}

[[nodiscard]] constexpr auto AdvanceUtf8Sequence(std::span<const std::byte> remaining) noexcept -> std::size_t {
    const auto b0 = std::to_integer<std::uint8_t>(remaining.front());
    if (b0 <= kUtf8AsciiMax) {
        return 1U;
    }
    if (b0 >= kUtf8TwoMin && b0 <= kUtf8TwoMax) {
        if (remaining.size() < 2U) {
            return 0U;
        }
        const auto b1 = std::to_integer<std::uint8_t>(remaining.subspan(1U, 1U).front());
        return IsContinuationByte(b1) ? 2U : 0U;
    }
    const bool is_three = (b0 == kUtf8ThreeE0) || (b0 >= kUtf8ThreeLowMin && b0 <= kUtf8ThreeLowMax) || (b0 == kUtf8ThreeEd) ||
                          (b0 >= kUtf8ThreeHighMin && b0 <= kUtf8ThreeHighMax);
    if (is_three) {
        constexpr std::size_t seq_len = 3U;
        if (remaining.size() < seq_len) {
            return 0U;
        }
        const auto b1 = std::to_integer<std::uint8_t>(remaining.subspan(1U, 1U).front());
        const auto b2 = std::to_integer<std::uint8_t>(remaining.subspan(2U, 1U).front());
        return ValidateThreeByteUtf8(b0, b1, b2) ? seq_len : 0U;
    }
    const bool is_four = (b0 == kUtf8FourF0) || (b0 >= kUtf8FourMidMin && b0 <= kUtf8FourMidMax) || (b0 == kUtf8FourF4);
    if (is_four) {
        constexpr std::size_t seq_len = 4U;
        if (remaining.size() < seq_len) {
            return 0U;
        }
        const auto b1 = std::to_integer<std::uint8_t>(remaining.subspan(1U, 1U).front());
        const auto b2 = std::to_integer<std::uint8_t>(remaining.subspan(2U, 1U).front());
        const auto b3 = std::to_integer<std::uint8_t>(remaining.subspan(3U, 1U).front());
        return ValidateFourByteUtf8(b0, b1, b2, b3) ? seq_len : 0U;
    }
    return 0U;
}

[[nodiscard]] auto BytesToString(std::span<const std::byte> payload) -> std::string {
    std::string text;
    text.reserve(payload.size());
    for (const std::byte byte : payload) {
        text.push_back(std::bit_cast<char>(std::to_integer<std::uint8_t>(byte)));
    }
    return text;
}

struct EncodeFrame {
    const ValueList* list = nullptr;
    const ValueMap* map = nullptr;
    std::size_t index = 0U;
    bool reading_map_value = false;
};

class VectorRollbackGuard {
   public:
    VectorRollbackGuard(std::vector<std::byte>& target, std::size_t initial_size) noexcept : target_(target), initial_size_(initial_size) {}

    VectorRollbackGuard(const VectorRollbackGuard&) = delete;
    auto operator=(const VectorRollbackGuard&) -> VectorRollbackGuard& = delete;
    VectorRollbackGuard(VectorRollbackGuard&&) = delete;
    auto operator=(VectorRollbackGuard&&) -> VectorRollbackGuard& = delete;

    ~VectorRollbackGuard() noexcept {
        if (!committed_) {
            target_.resize(initial_size_);
        }
    }

    auto Commit() noexcept -> void { committed_ = true; }

   private:
    std::vector<std::byte>& target_;
    std::size_t initial_size_ = 0U;
    bool committed_ = false;
};

class BufferRollbackGuard {
   public:
    explicit BufferRollbackGuard(EncodedValueBuffer& target) noexcept : target_(target) {}

    BufferRollbackGuard(const BufferRollbackGuard&) = delete;
    auto operator=(const BufferRollbackGuard&) -> BufferRollbackGuard& = delete;
    BufferRollbackGuard(BufferRollbackGuard&&) = delete;
    auto operator=(BufferRollbackGuard&&) -> BufferRollbackGuard& = delete;

    ~BufferRollbackGuard() noexcept {
        if (!committed_) {
            target_.Clear();
        }
    }

    auto Commit() noexcept -> void { committed_ = true; }

   private:
    EncodedValueBuffer& target_;
    bool committed_ = false;
};

[[nodiscard]] constexpr auto CheckWireCapacity(std::size_t written, std::size_t count) noexcept -> std::expected<void, WireError> {
    if (count > kMaxWireBytes || written > kMaxWireBytes - count) {
        return std::unexpected(WireError::kSizeLimitExceeded);
    }
    return {};
}

class CountingSink {
   public:
    [[nodiscard]] auto CheckHeaderAndPayload(std::size_t total_count) const noexcept -> std::expected<void, WireError> {
        return CheckWireCapacity(written_, total_count);
    }

    [[nodiscard]] auto WriteByte(std::byte byte) noexcept -> std::expected<void, WireError> {
        static_cast<void>(byte);
        if (const auto ok = CheckWireCapacity(written_, 1U); !ok.has_value()) {
            return ok;
        }
        ++written_;
        return {};
    }

    [[nodiscard]] auto WriteBytes(std::span<const std::byte> data) noexcept -> std::expected<void, WireError> {
        if (const auto ok = CheckWireCapacity(written_, data.size()); !ok.has_value()) {
            return ok;
        }
        written_ += data.size();
        return {};
    }

    [[nodiscard]] auto Written() const noexcept -> std::size_t { return written_; }

   private:
    std::size_t written_ = 0U;
};

class SpanSink {
   public:
    explicit SpanSink(std::span<std::byte> dst) noexcept : dst_(dst) {}

    [[nodiscard]] auto CheckHeaderAndPayload(std::size_t total_count) const noexcept -> std::expected<void, WireError> {
        if (const auto ok = CheckWireCapacity(written_, total_count); !ok.has_value()) {
            return ok;
        }
        if (total_count > dst_.size() - written_) {
            return std::unexpected(WireError::kBufferTooSmall);
        }
        return {};
    }

    [[nodiscard]] auto WriteByte(std::byte value) noexcept -> std::expected<void, WireError> {
        if (const auto ok = CheckHeaderAndPayload(1U); !ok.has_value()) {
            return ok;
        }
        dst_.subspan(written_, 1U).front() = value;
        ++written_;
        return {};
    }

    [[nodiscard]] auto WriteBytes(std::span<const std::byte> data) noexcept -> std::expected<void, WireError> {
        if (const auto ok = CheckHeaderAndPayload(data.size()); !ok.has_value()) {
            return ok;
        }
        if (!data.empty()) {
            std::memcpy(dst_.subspan(written_, data.size()).data(), data.data(), data.size());
            written_ += data.size();
        }
        return {};
    }

    [[nodiscard]] auto Written() const noexcept -> std::size_t { return written_; }

   private:
    std::span<std::byte> dst_;
    std::size_t written_ = 0U;
};

class VectorSink {
   public:
    explicit VectorSink(std::vector<std::byte>& out) noexcept : out_(out) {}

    [[nodiscard]] auto CheckHeaderAndPayload(std::size_t total_count) const noexcept -> std::expected<void, WireError> {
        return CheckWireCapacity(written_, total_count);
    }

    [[nodiscard]] auto WriteByte(std::byte value) -> std::expected<void, WireError> {
        if (const auto ok = CheckWireCapacity(written_, 1U); !ok.has_value()) {
            return ok;
        }
        out_.push_back(value);
        ++written_;
        return {};
    }

    [[nodiscard]] auto WriteBytes(std::span<const std::byte> data) -> std::expected<void, WireError> {
        if (const auto ok = CheckWireCapacity(written_, data.size()); !ok.has_value()) {
            return ok;
        }
        out_.insert(out_.end(), data.begin(), data.end());
        written_ += data.size();
        return {};
    }

    [[nodiscard]] auto Written() const noexcept -> std::size_t { return written_; }

   private:
    std::vector<std::byte>& out_;
    std::size_t written_ = 0U;
};

template <typename Sink>
class WireEncoder {
   public:
    explicit WireEncoder(Sink& sink) noexcept : sink_(sink) {}

    [[nodiscard]] auto EncodeRoot(const Value& value) -> std::expected<std::size_t, WireError> {
        if (remaining_elements_ == 0U) {
            return std::unexpected(WireError::kElementLimitExceeded);
        }
        --remaining_elements_;

        if (const auto ok = EncodeStep(value, 0U); !ok.has_value()) {
            return std::unexpected(ok.error());
        }
        if (const auto ok = DrainStack(); !ok.has_value()) {
            return std::unexpected(ok.error());
        }
        return sink_.Written();
    }

    [[nodiscard]] auto EncodeRootList(const ValueList& list) -> std::expected<std::size_t, WireError> {
        if (remaining_elements_ == 0U) {
            return std::unexpected(WireError::kElementLimitExceeded);
        }
        --remaining_elements_;

        if (const auto ok = EncodeList(list); !ok.has_value()) {
            return std::unexpected(ok.error());
        }
        if (const auto ok = DrainStack(); !ok.has_value()) {
            return std::unexpected(ok.error());
        }
        return sink_.Written();
    }

   private:
    [[nodiscard]] auto DrainStack() -> std::expected<void, WireError> {
        while (stack_size_ > 0U) {
            EncodeFrame& frame = std::span<EncodeFrame>{stack_}.subspan(stack_size_ - 1U, 1U).front();
            const Value* next = nullptr;
            if (frame.list != nullptr) {
                const std::span<const Value> items{frame.list->Items()};
                if (frame.index >= items.size()) {
                    --stack_size_;
                    continue;
                }
                next = &items.subspan(frame.index, 1U).front();
                ++frame.index;
            } else {
                const std::span<const ValueMapEntry> entries{frame.map->Entries()};
                if (frame.index >= entries.size()) {
                    --stack_size_;
                    continue;
                }
                const ValueMapEntry& entry = entries.subspan(frame.index, 1U).front();
                if (!frame.reading_map_value) {
                    next = &entry.Key();
                    frame.reading_map_value = true;
                } else {
                    next = &entry.EntryValue();
                    frame.reading_map_value = false;
                    ++frame.index;
                }
            }
            const std::size_t child_depth = stack_size_;
            if (const auto ok = EncodeStep(*next, child_depth); !ok.has_value()) {
                return std::unexpected(ok.error());
            }
        }
        return {};
    }

    [[nodiscard]] auto AppendU8(std::uint8_t value) -> std::expected<void, WireError> {
        return sink_.WriteByte(static_cast<std::byte>(value));
    }

    [[nodiscard]] auto AppendU32Le(std::uint32_t value) -> std::expected<void, WireError> {
        std::array<std::byte, kU32Bytes> encoded{};
        const std::span<std::byte> out{encoded};
        for (std::size_t idx = 0U; idx < kU32Bytes; ++idx) {
            const auto shift = static_cast<std::uint32_t>(idx) * kBitsPerByte;
            out.subspan(idx, 1U).front() = static_cast<std::byte>((value >> shift) & kByteMask);
        }
        return sink_.WriteBytes(encoded);
    }

    [[nodiscard]] auto AppendU64Le(std::uint64_t value) -> std::expected<void, WireError> {
        std::array<std::byte, kU64Bytes> encoded{};
        const std::span<std::byte> out{encoded};
        for (std::size_t idx = 0U; idx < kU64Bytes; ++idx) {
            const auto shift = static_cast<std::uint32_t>(idx) * kBitsPerByte;
            out.subspan(idx, 1U).front() = static_cast<std::byte>((value >> shift) & kByteMask);
        }
        return sink_.WriteBytes(encoded);
    }

    [[nodiscard]] auto EncodeLengthPrefixed(ValueTag tag, std::span<const std::byte> data) -> std::expected<void, WireError> {
        if (data.size() > std::numeric_limits<std::uint32_t>::max() || data.size() > kMaxWireBytes - kWireLengthPrefixedHeaderBytes) {
            return std::unexpected(WireError::kSizeLimitExceeded);
        }
        if (const auto ok = sink_.CheckHeaderAndPayload(kWireLengthPrefixedHeaderBytes + data.size()); !ok.has_value()) {
            return ok;
        }
        if (const auto ok = AppendU8(static_cast<std::uint8_t>(tag)); !ok.has_value()) {
            return ok;
        }
        if (const auto ok = AppendU32Le(static_cast<std::uint32_t>(data.size())); !ok.has_value()) {
            return ok;
        }
        return sink_.WriteBytes(data);
    }

    [[nodiscard]] auto EncodeTypedBlob(const TypedBlobValue& typed_blob) -> std::expected<void, WireError> {
        const std::span<const std::byte> data{typed_blob.bytes};
        if (data.size() > std::numeric_limits<std::uint32_t>::max() || data.size() > kMaxWireBytes - kWireTypedBlobHeaderBytes) {
            return std::unexpected(WireError::kSizeLimitExceeded);
        }
        if (const auto ok = sink_.CheckHeaderAndPayload(kWireTypedBlobHeaderBytes + data.size()); !ok.has_value()) {
            return ok;
        }
        if (const auto ok = AppendU8(static_cast<std::uint8_t>(ValueTag::kTypedBlob)); !ok.has_value()) {
            return ok;
        }
        if (const auto ok = AppendU8(typed_blob.subtype); !ok.has_value()) {
            return ok;
        }
        if (const auto ok = AppendU32Le(static_cast<std::uint32_t>(data.size())); !ok.has_value()) {
            return ok;
        }
        return sink_.WriteBytes(data);
    }

    [[nodiscard]] auto EncodeList(const ValueList& list) -> std::expected<void, WireError> {
        const auto& items = list.Items();
        if (items.size() > remaining_elements_) {
            return std::unexpected(WireError::kElementLimitExceeded);
        }
        remaining_elements_ -= items.size();

        if (const auto ok = AppendU8(static_cast<std::uint8_t>(ValueTag::kList)); !ok.has_value()) {
            return ok;
        }
        if (const auto ok = AppendU32Le(static_cast<std::uint32_t>(items.size())); !ok.has_value()) {
            return ok;
        }
        if (!items.empty()) {
            std::span<EncodeFrame>{stack_}.subspan(stack_size_, 1U).front() =
                EncodeFrame{.list = &list, .map = nullptr, .index = 0U, .reading_map_value = false};
            ++stack_size_;
        }
        return {};
    }

    [[nodiscard]] auto EncodeMap(const ValueMap& map) -> std::expected<void, WireError> {
        const auto& entries = map.Entries();
        if (entries.size() > remaining_elements_ / 2U) {
            return std::unexpected(WireError::kElementLimitExceeded);
        }
        remaining_elements_ -= entries.size() * 2U;

        if (const auto ok = AppendU8(static_cast<std::uint8_t>(ValueTag::kMap)); !ok.has_value()) {
            return ok;
        }
        if (const auto ok = AppendU32Le(static_cast<std::uint32_t>(entries.size())); !ok.has_value()) {
            return ok;
        }
        if (!entries.empty()) {
            std::span<EncodeFrame>{stack_}.subspan(stack_size_, 1U).front() =
                EncodeFrame{.list = nullptr, .map = &map, .index = 0U, .reading_map_value = false};
            ++stack_size_;
        }
        return {};
    }

    [[nodiscard]] auto EncodeScalar(const Value& value) -> std::expected<void, WireError> {
        if (value.IsNull()) {
            return AppendU8(static_cast<std::uint8_t>(ValueTag::kNull));
        }
        if (const auto* num = value.AsInt64(); num != nullptr) {
            if (const auto ok = AppendU8(static_cast<std::uint8_t>(ValueTag::kInt64)); !ok.has_value()) {
                return ok;
            }
            return AppendU64Le(std::bit_cast<std::uint64_t>(*num));
        }
        if (const auto* num = value.AsFloat64(); num != nullptr) {
            if (const auto ok = AppendU8(static_cast<std::uint8_t>(ValueTag::kFloat64)); !ok.has_value()) {
                return ok;
            }
            return AppendU64Le(std::bit_cast<std::uint64_t>(*num));
        }
        if (const auto* flag = value.AsBool(); flag != nullptr) {
            if (const auto ok = AppendU8(static_cast<std::uint8_t>(ValueTag::kBool)); !ok.has_value()) {
                return ok;
            }
            return AppendU8(*flag ? 1U : 0U);
        }
        return std::unexpected(WireError::kUnknownTag);
    }

    [[nodiscard]] auto EncodeStep(const Value& value, std::size_t depth) -> std::expected<void, WireError> {
        if (depth > kMaxWireDepth) {
            return std::unexpected(WireError::kDepthExceeded);
        }
        if (const auto* text = value.AsString(); text != nullptr) {
            if (!IsValidUtf8(*text)) {
                return std::unexpected(WireError::kInvalidUtf8);
            }
            return EncodeLengthPrefixed(ValueTag::kString, std::as_bytes(std::span<const char>{text->data(), text->size()}));
        }
        if (const auto* blob = value.AsBlob(); blob != nullptr) {
            return EncodeLengthPrefixed(ValueTag::kBlob, std::span<const std::byte>{*blob});
        }
        if (const auto* geojson = value.AsGeoJson(); geojson != nullptr) {
            if (!IsValidUtf8(geojson->json)) {
                return std::unexpected(WireError::kInvalidUtf8);
            }
            return EncodeLengthPrefixed(ValueTag::kGeoJson,
                                        std::as_bytes(std::span<const char>{geojson->json.data(), geojson->json.size()}));
        }
        if (const auto* typed_blob = value.AsTypedBlob(); typed_blob != nullptr) {
            return EncodeTypedBlob(*typed_blob);
        }
        if (const auto* list = value.AsList(); list != nullptr) {
            return EncodeList(*list);
        }
        if (const auto* map = value.AsMap(); map != nullptr) {
            return EncodeMap(*map);
        }
        return EncodeScalar(value);
    }

    Sink& sink_;
    std::array<EncodeFrame, kMaxWireDepth + 1U> stack_{};
    std::size_t stack_size_ = 0U;
    std::size_t remaining_elements_ = kMaxWireElements;
};

struct DecodeFrame {
    bool is_map = false;
    std::size_t remaining_items = 0U;
    std::size_t depth = 0U;
    std::vector<Value> list_items;
    std::vector<ValueMapEntry> map_entries;
    Value pending_key;
    bool expecting_map_value = false;
};

struct ContainerHeader {
    std::size_t depth = 0U;
    std::size_t count = 0U;
    std::size_t remaining_bytes = 0U;
};

class ValueBuilderVisitor {
   public:
    static constexpr bool kNoexcept = false;

    [[nodiscard]] auto Depth() const noexcept -> std::size_t { return frames_.empty() ? 0U : frames_.back().depth + 1U; }

    [[nodiscard]] auto IsComplete() const noexcept -> bool { return root_.has_value(); }

    auto CollapseCompleted() -> void {
        while (!frames_.empty() && frames_.back().remaining_items == 0U && !frames_.back().expecting_map_value) {
            DecodeFrame finished = std::move(frames_.back());
            frames_.pop_back();
            Value container = finished.is_map ? Value::Map(ValueMap{std::move(finished.map_entries)})
                                              : Value::List(ValueList{std::move(finished.list_items)});
            AttachValue(std::move(container));
        }
    }

    auto OnNull() -> void { AttachValue(Value::Null()); }

    auto OnInt64(std::int64_t value) -> void { AttachValue(Value::Int64(value)); }

    auto OnFloat64(double value) -> void { AttachValue(Value::Float64(value)); }

    auto OnBool(bool value) -> void { AttachValue(Value::Bool(value)); }

    auto OnString(std::span<const std::byte> payload) -> void { AttachValue(Value::String(BytesToString(payload))); }

    auto OnBlob(std::span<const std::byte> payload) -> void {
        AttachValue(Value::Blob(std::vector<std::byte>{payload.begin(), payload.end()}));
    }

    auto OnGeoJson(std::span<const std::byte> payload) -> void { AttachValue(Value::GeoJson(BytesToString(payload))); }

    auto OnTypedBlob(std::uint8_t subtype, std::span<const std::byte> payload) -> void {
        AttachValue(Value::TypedBlob(subtype, std::vector<std::byte>{payload.begin(), payload.end()}));
    }

    auto OnListStart(ContainerHeader header) -> void {
        DecodeFrame frame{};
        frame.is_map = false;
        frame.remaining_items = header.count;
        frame.depth = header.depth;
        frame.list_items.reserve(std::min(header.count, header.remaining_bytes));
        frames_.push_back(std::move(frame));
    }

    auto OnMapStart(ContainerHeader header) -> void {
        DecodeFrame frame{};
        frame.is_map = true;
        frame.remaining_items = header.count;
        frame.depth = header.depth;
        frame.map_entries.reserve(std::min(header.count, header.remaining_bytes / 2U));
        frames_.push_back(std::move(frame));
    }

    [[nodiscard]] auto TakeResult() noexcept -> Value { return root_.has_value() ? std::move(*root_) : Value::Null(); }

   private:
    auto AttachValue(Value value) -> void {
        if (frames_.empty()) {
            root_ = std::move(value);
            return;
        }
        DecodeFrame& parent = frames_.back();
        if (!parent.is_map) {
            parent.list_items.push_back(std::move(value));
            --parent.remaining_items;
        } else if (!parent.expecting_map_value) {
            parent.pending_key = std::move(value);
            parent.expecting_map_value = true;
        } else {
            parent.map_entries.emplace_back(std::move(parent.pending_key), std::move(value));
            parent.expecting_map_value = false;
            --parent.remaining_items;
        }
    }

    std::vector<DecodeFrame> frames_;
    std::optional<Value> root_;
};

struct ValidateFrame {
    bool is_map = false;
    bool expecting_map_value = false;
    std::size_t remaining_items = 0U;
    std::size_t depth = 0U;
};

class ValidationVisitor {
   public:
    static constexpr bool kNoexcept = true;

    [[nodiscard]] auto Depth() const noexcept -> std::size_t { return frame_count_ == 0U ? 0U : Top().depth + 1U; }

    [[nodiscard]] auto IsComplete() const noexcept -> bool { return complete_; }

    auto CollapseCompleted() noexcept -> void {
        while (frame_count_ > 0U && Top().remaining_items == 0U && !Top().expecting_map_value) {
            --frame_count_;
            AttachLeaf();
        }
    }

    auto OnNull() noexcept -> void { AttachLeaf(); }

    auto OnInt64(std::int64_t /*value*/) noexcept -> void { AttachLeaf(); }

    auto OnFloat64(double /*value*/) noexcept -> void { AttachLeaf(); }

    auto OnBool(bool /*value*/) noexcept -> void { AttachLeaf(); }

    auto OnString(std::span<const std::byte> /*payload*/) noexcept -> void { AttachLeaf(); }

    auto OnBlob(std::span<const std::byte> /*payload*/) noexcept -> void { AttachLeaf(); }

    auto OnGeoJson(std::span<const std::byte> /*payload*/) noexcept -> void { AttachLeaf(); }

    auto OnTypedBlob(std::uint8_t /*subtype*/, std::span<const std::byte> /*payload*/) noexcept -> void { AttachLeaf(); }

    auto OnListStart(ContainerHeader header) noexcept -> void {
        PushFrame(ValidateFrame{.is_map = false, .expecting_map_value = false, .remaining_items = header.count, .depth = header.depth});
    }

    auto OnMapStart(ContainerHeader header) noexcept -> void {
        PushFrame(ValidateFrame{.is_map = true, .expecting_map_value = false, .remaining_items = header.count, .depth = header.depth});
    }

   private:
    [[nodiscard]] auto Top() noexcept -> ValidateFrame& { return std::span<ValidateFrame>{frames_}.subspan(frame_count_ - 1U, 1U).front(); }

    [[nodiscard]] auto Top() const noexcept -> const ValidateFrame& {
        return std::span<const ValidateFrame>{frames_}.subspan(frame_count_ - 1U, 1U).front();
    }

    auto PushFrame(ValidateFrame frame) noexcept -> void {
        std::span<ValidateFrame>{frames_}.subspan(frame_count_, 1U).front() = frame;
        ++frame_count_;
    }

    auto AttachLeaf() noexcept -> void {
        if (frame_count_ == 0U) {
            complete_ = true;
            return;
        }
        ValidateFrame& parent = Top();
        if (!parent.is_map) {
            --parent.remaining_items;
        } else if (!parent.expecting_map_value) {
            parent.expecting_map_value = true;
        } else {
            parent.expecting_map_value = false;
            --parent.remaining_items;
        }
    }

    std::array<ValidateFrame, kMaxWireDepth + 1U> frames_{};
    std::size_t frame_count_ = 0U;
    bool complete_ = false;
};

template <typename Visitor>
class WireDecoder {
   public:
    WireDecoder(std::span<const std::byte> input, Visitor& visitor) noexcept : remaining_(input), visitor_(visitor) {}

    [[nodiscard]] auto Run() noexcept(Visitor::kNoexcept) -> std::expected<void, WireError> {
        if (remaining_.size() > kMaxWireBytes) {
            return std::unexpected(WireError::kSizeLimitExceeded);
        }
        if (remaining_.empty()) {
            return std::unexpected(WireError::kTruncated);
        }
        if (remaining_elements_ == 0U) {
            return std::unexpected(WireError::kElementLimitExceeded);
        }
        --remaining_elements_;

        while (true) {
            visitor_.CollapseCompleted();
            if (visitor_.IsComplete()) {
                if (!remaining_.empty()) {
                    return std::unexpected(WireError::kTrailingBytes);
                }
                return {};
            }

            if (const auto step = DecodeStep(visitor_.Depth()); !step.has_value()) {
                return std::unexpected(step.error());
            }
            if (visitor_.IsComplete()) {
                if (!remaining_.empty()) {
                    return std::unexpected(WireError::kTrailingBytes);
                }
                return {};
            }
        }
    }

   private:
    [[nodiscard]] auto ReadBytes(std::size_t count) noexcept -> std::expected<std::span<const std::byte>, WireError> {
        if (remaining_.size() < count) {
            return std::unexpected(WireError::kTruncated);
        }
        const auto chunk = remaining_.first(count);
        remaining_ = remaining_.subspan(count);
        return chunk;
    }

    [[nodiscard]] auto ReadU8() noexcept -> std::expected<std::uint8_t, WireError> {
        const auto chunk = ReadBytes(1U);
        if (!chunk.has_value()) {
            return std::unexpected(chunk.error());
        }
        return std::to_integer<std::uint8_t>(chunk->front());
    }

    [[nodiscard]] auto ReadU32Le() noexcept -> std::expected<std::uint32_t, WireError> {
        const auto chunk = ReadBytes(kU32Bytes);
        if (!chunk.has_value()) {
            return std::unexpected(chunk.error());
        }
        std::uint32_t result = 0U;
        std::uint32_t shift = 0U;
        for (const std::byte byte : *chunk) {
            result |= static_cast<std::uint32_t>(std::to_integer<std::uint8_t>(byte)) << shift;
            shift += kBitsPerByte;
        }
        return result;
    }

    [[nodiscard]] auto ReadU64Le() noexcept -> std::expected<std::uint64_t, WireError> {
        const auto chunk = ReadBytes(kU64Bytes);
        if (!chunk.has_value()) {
            return std::unexpected(chunk.error());
        }
        std::uint64_t result = 0ULL;
        std::uint32_t shift = 0U;
        for (const std::byte byte : *chunk) {
            result |= static_cast<std::uint64_t>(std::to_integer<std::uint8_t>(byte)) << shift;
            shift += kBitsPerByte;
        }
        return result;
    }

    [[nodiscard]] auto DecodeUtf8Payload() noexcept -> std::expected<std::span<const std::byte>, WireError> {
        const auto length = ReadU32Le();
        if (!length.has_value()) {
            return std::unexpected(length.error());
        }
        const auto payload = ReadBytes(*length);
        if (!payload.has_value()) {
            return std::unexpected(payload.error());
        }
        if (!IsValidUtf8(*payload)) {
            return std::unexpected(WireError::kInvalidUtf8);
        }
        return *payload;
    }

    [[nodiscard]] auto DecodeString() noexcept(Visitor::kNoexcept) -> std::expected<void, WireError> {
        const auto payload = DecodeUtf8Payload();
        if (!payload.has_value()) {
            return std::unexpected(payload.error());
        }
        visitor_.OnString(*payload);
        return {};
    }

    [[nodiscard]] auto DecodeGeoJson() noexcept(Visitor::kNoexcept) -> std::expected<void, WireError> {
        const auto payload = DecodeUtf8Payload();
        if (!payload.has_value()) {
            return std::unexpected(payload.error());
        }
        visitor_.OnGeoJson(*payload);
        return {};
    }

    [[nodiscard]] auto DecodeBlob() noexcept(Visitor::kNoexcept) -> std::expected<void, WireError> {
        const auto length = ReadU32Le();
        if (!length.has_value()) {
            return std::unexpected(length.error());
        }
        const auto payload = ReadBytes(*length);
        if (!payload.has_value()) {
            return std::unexpected(payload.error());
        }
        visitor_.OnBlob(*payload);
        return {};
    }

    [[nodiscard]] auto DecodeTypedBlob() noexcept(Visitor::kNoexcept) -> std::expected<void, WireError> {
        const auto subtype = ReadU8();
        if (!subtype.has_value()) {
            return std::unexpected(subtype.error());
        }
        const auto length = ReadU32Le();
        if (!length.has_value()) {
            return std::unexpected(length.error());
        }
        const auto payload = ReadBytes(*length);
        if (!payload.has_value()) {
            return std::unexpected(payload.error());
        }
        visitor_.OnTypedBlob(*subtype, *payload);
        return {};
    }

    [[nodiscard]] auto PushListFrame(std::size_t depth) noexcept(Visitor::kNoexcept) -> std::expected<void, WireError> {
        const auto raw_count = ReadU32Le();
        if (!raw_count.has_value()) {
            return std::unexpected(raw_count.error());
        }
        const std::size_t count = *raw_count;
        if (count > remaining_elements_) {
            return std::unexpected(WireError::kElementLimitExceeded);
        }
        remaining_elements_ -= count;
        visitor_.OnListStart(ContainerHeader{.depth = depth, .count = count, .remaining_bytes = remaining_.size()});
        return {};
    }

    [[nodiscard]] auto PushMapFrame(std::size_t depth) noexcept(Visitor::kNoexcept) -> std::expected<void, WireError> {
        const auto raw_count = ReadU32Le();
        if (!raw_count.has_value()) {
            return std::unexpected(raw_count.error());
        }
        const std::size_t count = *raw_count;
        if (count > remaining_elements_ / 2U) {
            return std::unexpected(WireError::kElementLimitExceeded);
        }
        remaining_elements_ -= count * 2U;
        visitor_.OnMapStart(ContainerHeader{.depth = depth, .count = count, .remaining_bytes = remaining_.size()});
        return {};
    }

    [[nodiscard]] auto DecodeScalarOrLeaf(std::uint8_t raw_tag) noexcept(Visitor::kNoexcept) -> std::expected<void, WireError> {
        switch (raw_tag) {
            case static_cast<std::uint8_t>(ValueTag::kNull):
                visitor_.OnNull();
                return {};
            case static_cast<std::uint8_t>(ValueTag::kInt64): {
                const auto bits = ReadU64Le();
                if (!bits.has_value()) {
                    return std::unexpected(bits.error());
                }
                visitor_.OnInt64(std::bit_cast<std::int64_t>(*bits));
                return {};
            }
            case static_cast<std::uint8_t>(ValueTag::kFloat64): {
                const auto bits = ReadU64Le();
                if (!bits.has_value()) {
                    return std::unexpected(bits.error());
                }
                visitor_.OnFloat64(std::bit_cast<double>(*bits));
                return {};
            }
            case static_cast<std::uint8_t>(ValueTag::kBool): {
                const auto flag = ReadU8();
                if (!flag.has_value()) {
                    return std::unexpected(flag.error());
                }
                if (*flag != 0U && *flag != 1U) {
                    return std::unexpected(WireError::kInvalidBool);
                }
                visitor_.OnBool(*flag == 1U);
                return {};
            }
            case static_cast<std::uint8_t>(ValueTag::kString):
                return DecodeString();
            case static_cast<std::uint8_t>(ValueTag::kBlob):
                return DecodeBlob();
            case static_cast<std::uint8_t>(ValueTag::kGeoJson):
                return DecodeGeoJson();
            case static_cast<std::uint8_t>(ValueTag::kTypedBlob):
                return DecodeTypedBlob();
            default:
                return std::unexpected(WireError::kUnknownTag);
        }
    }

    [[nodiscard]] auto DecodeStep(std::size_t depth) noexcept(Visitor::kNoexcept) -> std::expected<void, WireError> {
        if (depth > kMaxWireDepth) {
            return std::unexpected(WireError::kDepthExceeded);
        }
        const auto raw_tag = ReadU8();
        if (!raw_tag.has_value()) {
            return std::unexpected(raw_tag.error());
        }
        if (*raw_tag == static_cast<std::uint8_t>(ValueTag::kList)) {
            return PushListFrame(depth);
        }
        if (*raw_tag == static_cast<std::uint8_t>(ValueTag::kMap)) {
            return PushMapFrame(depth);
        }
        return DecodeScalarOrLeaf(*raw_tag);
    }

    std::span<const std::byte> remaining_;
    Visitor& visitor_;
    std::size_t remaining_elements_ = kMaxWireElements;
};

[[nodiscard]] auto IsContainer(const Value& value) noexcept -> bool {
    const ValueTag tag = value.Tag();
    return tag == ValueTag::kList || tag == ValueTag::kMap;
}

[[nodiscard]] auto CloneLeaf(const Value& value) -> Value {
    if (const auto* num = value.AsInt64(); num != nullptr) {
        return Value::Int64(*num);
    }
    if (const auto* num = value.AsFloat64(); num != nullptr) {
        return Value::Float64(*num);
    }
    if (const auto* flag = value.AsBool(); flag != nullptr) {
        return Value::Bool(*flag);
    }
    if (const auto* text = value.AsString(); text != nullptr) {
        return Value::String(*text);
    }
    if (const auto* blob = value.AsBlob(); blob != nullptr) {
        return Value::Blob(*blob);
    }
    if (const auto* geojson = value.AsGeoJson(); geojson != nullptr) {
        return Value::GeoJson(geojson->json);
    }
    if (const auto* typed_blob = value.AsTypedBlob(); typed_blob != nullptr) {
        return Value::TypedBlob(typed_blob->subtype, typed_blob->bytes);
    }
    return Value::Null();
}

struct CloneFrame {
    const Value* source = nullptr;
    std::size_t next_index = 0U;
    std::vector<Value> list_items;
    std::vector<ValueMapEntry> map_entries;
    Value pending_key;
    bool reading_map_value = false;
};

auto MakeCloneFrame(const Value& container) -> CloneFrame {
    CloneFrame frame{};
    frame.source = &container;
    if (const ValueList* list = container.AsList(); list != nullptr) {
        frame.list_items.reserve(list->Size());
    } else if (const ValueMap* map = container.AsMap(); map != nullptr) {
        frame.map_entries.reserve(map->Size());
    }
    return frame;
}

auto AttachClonedToParent(CloneFrame& parent, Value value) -> void {
    if (parent.source->Tag() == ValueTag::kList) {
        parent.list_items.push_back(std::move(value));
    } else if (!parent.reading_map_value) {
        parent.pending_key = std::move(value);
        parent.reading_map_value = true;
    } else {
        parent.map_entries.emplace_back(std::move(parent.pending_key), std::move(value));
        parent.reading_map_value = false;
        ++parent.next_index;
    }
}

[[nodiscard]] auto NextChildToClone(CloneFrame& frame) noexcept -> const Value* {
    if (const ValueList* list = frame.source->AsList(); list != nullptr) {
        const auto& items = list->Items();
        if (frame.next_index >= items.size()) {
            return nullptr;
        }
        const Value* child = &items.at(frame.next_index);
        ++frame.next_index;
        return child;
    }
    if (const ValueMap* map = frame.source->AsMap(); map != nullptr) {
        const auto& entries = map->Entries();
        if (frame.next_index >= entries.size()) {
            return nullptr;
        }
        const ValueMapEntry& entry = entries.at(frame.next_index);
        return frame.reading_map_value ? &entry.EntryValue() : &entry.Key();
    }
    return nullptr;
}

[[nodiscard]] auto CloneValueIterative(const Value& root) -> Value {
    if (!IsContainer(root)) {
        return CloneLeaf(root);
    }

    std::vector<CloneFrame> frames;
    frames.push_back(MakeCloneFrame(root));

    while (!frames.empty()) {
        const Value* child = NextChildToClone(frames.back());
        if (child != nullptr) {
            if (IsContainer(*child)) {
                frames.push_back(MakeCloneFrame(*child));
            } else {
                AttachClonedToParent(frames.back(), CloneLeaf(*child));
            }
            continue;
        }

        CloneFrame finished = std::move(frames.back());
        frames.pop_back();
        Value built = finished.source->Tag() == ValueTag::kMap ? Value::Map(ValueMap{std::move(finished.map_entries)})
                                                               : Value::List(ValueList{std::move(finished.list_items)});
        if (frames.empty()) {
            return built;
        }
        AttachClonedToParent(frames.back(), std::move(built));
    }
    return Value::Null();
}

[[nodiscard]] auto CompareLeafValues(const Value& lhs, const Value& rhs) noexcept -> bool {
    if (lhs.IsNull()) {
        return rhs.IsNull();
    }
    if (const auto* left = lhs.AsInt64(); left != nullptr) {
        const auto* right = rhs.AsInt64();
        return right != nullptr && *left == *right;
    }
    if (const auto* left = lhs.AsFloat64(); left != nullptr) {
        const auto* right = rhs.AsFloat64();
        return right != nullptr && *left == *right;
    }
    if (const auto* left = lhs.AsBool(); left != nullptr) {
        const auto* right = rhs.AsBool();
        return right != nullptr && *left == *right;
    }
    if (const auto* left = lhs.AsString(); left != nullptr) {
        const auto* right = rhs.AsString();
        return right != nullptr && *left == *right;
    }
    if (const auto* left = lhs.AsBlob(); left != nullptr) {
        const auto* right = rhs.AsBlob();
        return right != nullptr && *left == *right;
    }
    if (const auto* left = lhs.AsGeoJson(); left != nullptr) {
        const auto* right = rhs.AsGeoJson();
        return right != nullptr && *left == *right;
    }
    if (const auto* left = lhs.AsTypedBlob(); left != nullptr) {
        const auto* right = rhs.AsTypedBlob();
        return right != nullptr && *left == *right;
    }
    return false;
}

[[nodiscard]] auto ValuesEqualIterative(const Value& lhs, const Value& rhs) -> bool {
    std::vector<std::pair<const Value*, const Value*>> pending;
    pending.emplace_back(&lhs, &rhs);

    while (!pending.empty()) {
        const auto [left, right] = pending.back();
        pending.pop_back();

        if (left->Tag() != right->Tag()) {
            return false;
        }
        if (const ValueList* left_list = left->AsList(); left_list != nullptr) {
            const ValueList* right_list = right->AsList();
            if (right_list == nullptr || left_list->Size() != right_list->Size()) {
                return false;
            }
            const auto& left_items = left_list->Items();
            const auto& right_items = right_list->Items();
            for (std::size_t idx = 0U; idx < left_items.size(); ++idx) {
                pending.emplace_back(&left_items.at(idx), &right_items.at(idx));
            }
            continue;
        }
        if (const ValueMap* left_map = left->AsMap(); left_map != nullptr) {
            const ValueMap* right_map = right->AsMap();
            if (right_map == nullptr || left_map->Size() != right_map->Size()) {
                return false;
            }
            const auto& left_entries = left_map->Entries();
            const auto& right_entries = right_map->Entries();
            for (std::size_t idx = 0U; idx < left_entries.size(); ++idx) {
                pending.emplace_back(&left_entries.at(idx).Key(), &right_entries.at(idx).Key());
                pending.emplace_back(&left_entries.at(idx).EntryValue(), &right_entries.at(idx).EntryValue());
            }
            continue;
        }
        if (!CompareLeafValues(*left, *right)) {
            return false;
        }
    }
    return true;
}

enum class AerospikeKeyKind : std::uint8_t {
    kInt64 = 0U,
    kString = 1U,
    kBlob = 2U,
};

struct AerospikeKeyView {
    AerospikeKeyKind kind = AerospikeKeyKind::kInt64;
    std::int64_t int_val = 0;
    std::string_view text_val;
    std::span<const std::byte> blob_val;

    [[nodiscard]] auto operator==(const AerospikeKeyView& other) const noexcept -> bool {
        if (kind != other.kind) {
            return false;
        }
        switch (kind) {
            case AerospikeKeyKind::kInt64:
                return int_val == other.int_val;
            case AerospikeKeyKind::kString:
                return text_val == other.text_val;
            case AerospikeKeyKind::kBlob:
                return blob_val.size() == other.blob_val.size() &&
                       (blob_val.empty() || std::memcmp(blob_val.data(), other.blob_val.data(), blob_val.size()) == 0);
        }
        return false;
    }
};

struct AerospikeKeyViewHash {
    [[nodiscard]] auto operator()(const AerospikeKeyView& key) const noexcept -> std::size_t {
        constexpr std::size_t hash_shift = 6U;
        const std::size_t tag_hash = std::hash<std::uint8_t>{}(static_cast<std::uint8_t>(key.kind));
        std::size_t payload_hash = 0U;
        switch (key.kind) {
            case AerospikeKeyKind::kInt64:
                payload_hash = std::hash<std::int64_t>{}(key.int_val);
                break;
            case AerospikeKeyKind::kString:
                payload_hash = std::hash<std::string_view>{}(key.text_val);
                break;
            case AerospikeKeyKind::kBlob: {
                constexpr std::uint64_t fnv_offset = 14'695'981'039'346'656'037ULL;
                constexpr std::uint64_t fnv_prime = 1'099'511'628'211ULL;
                std::uint64_t acc = fnv_offset;
                for (const std::byte byte : key.blob_val) {
                    acc ^= static_cast<std::uint64_t>(std::to_integer<std::uint8_t>(byte));
                    acc *= fnv_prime;
                }
                payload_hash = static_cast<std::size_t>(acc);
                break;
            }
        }
        return tag_hash ^ (payload_hash + (tag_hash << hash_shift) + (tag_hash >> 2U));
    }
};

[[nodiscard]] constexpr auto IsValidAerospikeBlobSubtype(std::uint8_t subtype) noexcept -> bool {
    switch (subtype) {
        case kBytesSubtypeBlob:
        case kBytesSubtypeJava:
        case kBytesSubtypeCsharp:
        case kBytesSubtypePython:
        case kBytesSubtypeRuby:
        case kBytesSubtypePhp:
        case kBytesSubtypeErlang:
        case kBytesSubtypeVector:
        case kBytesSubtypeHll:
            return true;
        default:
            return false;
    }
}

[[nodiscard]] auto ExtractAerospikeMapKey(const Value& key) noexcept -> std::expected<AerospikeKeyView, AerospikeValueError> {
    if (const auto* num = key.AsInt64(); num != nullptr) {
        return AerospikeKeyView{.kind = AerospikeKeyKind::kInt64, .int_val = *num, .text_val = {}, .blob_val = {}};
    }
    if (const auto* text = key.AsString(); text != nullptr) {
        if (!IsValidUtf8(*text)) {
            return std::unexpected(AerospikeValueError::kInvalidUtf8);
        }
        // as_orderedmap delegates string key comparisons to strcmp (as_msgpack.c), so embedded NULs would alias prefixes.
        if (text->contains('\0')) {
            return std::unexpected(AerospikeValueError::kEmbeddedNulInMapKey);
        }
        return AerospikeKeyView{.kind = AerospikeKeyKind::kString, .int_val = 0, .text_val = *text, .blob_val = {}};
    }
    if (const auto* blob = key.AsBlob(); blob != nullptr) {
        return AerospikeKeyView{
            .kind = AerospikeKeyKind::kBlob,
            .int_val = 0,
            .text_val = {},
            .blob_val = std::span<const std::byte>{*blob},
        };
    }
    if (const auto* typed_blob = key.AsTypedBlob(); typed_blob != nullptr && typed_blob->subtype == kBytesSubtypeBlob) {
        return AerospikeKeyView{
            .kind = AerospikeKeyKind::kBlob,
            .int_val = 0,
            .text_val = {},
            .blob_val = std::span<const std::byte>{typed_blob->bytes},
        };
    }
    return std::unexpected(AerospikeValueError::kInvalidMapKeyType);
}

[[nodiscard]] auto ValidateAerospikeMap(const ValueMap& map, std::vector<const Value*>& pending) -> std::expected<void, AerospikeValueError> {
    std::unordered_set<AerospikeKeyView, AerospikeKeyViewHash> seen;
    seen.reserve(map.Size());
    for (const ValueMapEntry& entry : map.Entries()) {
        const auto key_view = ExtractAerospikeMapKey(entry.Key());
        if (!key_view.has_value()) {
            return std::unexpected(key_view.error());
        }
        if (!seen.insert(*key_view).second) {
            return std::unexpected(AerospikeValueError::kDuplicateMapKey);
        }
        pending.push_back(&entry.EntryValue());
    }
    return {};
}

[[nodiscard]] auto ValidateAerospikeNode(const Value& current, std::vector<const Value*>& pending)
    -> std::expected<void, AerospikeValueError> {
    if (const auto* text = current.AsString(); text != nullptr) {
        return IsValidUtf8(*text) ? std::expected<void, AerospikeValueError>{} : std::unexpected(AerospikeValueError::kInvalidUtf8);
    }
    if (const auto* geojson = current.AsGeoJson(); geojson != nullptr) {
        return IsValidUtf8(geojson->json) ? std::expected<void, AerospikeValueError>{} : std::unexpected(AerospikeValueError::kInvalidUtf8);
    }
    if (const auto* typed_blob = current.AsTypedBlob(); typed_blob != nullptr) {
        return IsValidAerospikeBlobSubtype(typed_blob->subtype) ? std::expected<void, AerospikeValueError>{}
                                                                : std::unexpected(AerospikeValueError::kInvalidBlobSubtype);
    }
    if (const auto* list = current.AsList(); list != nullptr) {
        for (const Value& item : list->Items()) {
            pending.push_back(&item);
        }
        return {};
    }
    if (const auto* map = current.AsMap(); map != nullptr) {
        return ValidateAerospikeMap(*map, pending);
    }
    return {};
}

}  // namespace

ValueList::ValueList() noexcept = default;
ValueList::ValueList(std::vector<Value> items) noexcept : items_(std::move(items)) {}
ValueList::ValueList(ValueList&& other) noexcept = default;
auto ValueList::operator=(ValueList&& other) noexcept -> ValueList& = default;
ValueList::~ValueList() = default;

auto ValueList::Items() noexcept -> std::vector<Value>& { return items_; }
auto ValueList::Items() const noexcept -> const std::vector<Value>& { return items_; }
auto ValueList::Size() const noexcept -> std::size_t { return items_.size(); }
auto ValueList::Empty() const noexcept -> bool { return items_.empty(); }
auto ValueList::PushBack(Value value) -> void { items_.push_back(std::move(value)); }

ValueMap::ValueMap() noexcept = default;
ValueMap::ValueMap(std::vector<ValueMapEntry> entries) noexcept : entries_(std::move(entries)) {}
ValueMap::ValueMap(ValueMap&& other) noexcept = default;
auto ValueMap::operator=(ValueMap&& other) noexcept -> ValueMap& = default;
ValueMap::~ValueMap() = default;

auto ValueMap::Entries() noexcept -> std::vector<ValueMapEntry>& { return entries_; }
auto ValueMap::Entries() const noexcept -> const std::vector<ValueMapEntry>& { return entries_; }
auto ValueMap::Size() const noexcept -> std::size_t { return entries_.size(); }
auto ValueMap::Empty() const noexcept -> bool { return entries_.empty(); }
auto ValueMap::EmplaceBack(Value key, Value value) -> void { entries_.emplace_back(std::move(key), std::move(value)); }

auto ValueMap::FindString(std::string_view key) const noexcept -> const Value* {
    for (const ValueMapEntry& entry : entries_) {
        const std::string* candidate = entry.Key().AsString();
        if (candidate != nullptr && *candidate == key) {
            return &entry.EntryValue();
        }
    }
    return nullptr;
}

Value::Value(Storage storage) noexcept : storage_(std::move(storage)) {}
Value::Value(const Value& other) : storage_(CloneValueIterative(other).storage_) {}

auto Value::operator=(const Value& other) -> Value& {
    if (this != &other) {
        Value copy{other};
        storage_ = std::move(copy.storage_);
    }
    return *this;
}

auto Value::Null() noexcept -> Value { return Value{Storage{std::monostate{}}}; }
auto Value::Int64(std::int64_t value) noexcept -> Value { return Value{Storage{value}}; }
auto Value::Float64(double value) noexcept -> Value { return Value{Storage{value}}; }
auto Value::Bool(bool value) noexcept -> Value { return Value{Storage{value}}; }
auto Value::String(std::string value) noexcept -> Value { return Value{Storage{std::move(value)}}; }
auto Value::Blob(std::vector<std::byte> value) noexcept -> Value { return Value{Storage{std::move(value)}}; }
auto Value::List(ValueList value) noexcept -> Value { return Value{Storage{std::move(value)}}; }
auto Value::Map(ValueMap value) noexcept -> Value { return Value{Storage{std::move(value)}}; }
auto Value::GeoJson(std::string json) noexcept -> Value { return Value{Storage{GeoJsonValue{.json = std::move(json)}}}; }

auto Value::TypedBlob(std::uint8_t subtype, std::vector<std::byte> bytes) noexcept -> Value {
    return Value{Storage{TypedBlobValue{.subtype = subtype, .bytes = std::move(bytes)}}};
}

auto Value::Tag() const noexcept -> ValueTag { return static_cast<ValueTag>(storage_.index()); }
auto Value::IsNull() const noexcept -> bool { return std::holds_alternative<std::monostate>(storage_); }
auto Value::AsInt64() const noexcept -> const std::int64_t* { return std::get_if<std::int64_t>(&storage_); }
auto Value::AsFloat64() const noexcept -> const double* { return std::get_if<double>(&storage_); }
auto Value::AsBool() const noexcept -> const bool* { return std::get_if<bool>(&storage_); }
auto Value::AsString() const noexcept -> const std::string* { return std::get_if<std::string>(&storage_); }
auto Value::AsBlob() const noexcept -> const std::vector<std::byte>* { return std::get_if<std::vector<std::byte>>(&storage_); }
auto Value::AsList() const noexcept -> const ValueList* { return std::get_if<ValueList>(&storage_); }
auto Value::AsMap() const noexcept -> const ValueMap* { return std::get_if<ValueMap>(&storage_); }
auto Value::AsListMutable() noexcept -> ValueList* { return std::get_if<ValueList>(&storage_); }
auto Value::AsMapMutable() noexcept -> ValueMap* { return std::get_if<ValueMap>(&storage_); }
auto Value::AsGeoJson() const noexcept -> const GeoJsonValue* { return std::get_if<GeoJsonValue>(&storage_); }
auto Value::AsTypedBlob() const noexcept -> const TypedBlobValue* { return std::get_if<TypedBlobValue>(&storage_); }
auto Value::Data() const noexcept -> const Storage& { return storage_; }

ValueMapEntry::ValueMapEntry(Value key, Value value) noexcept : key_(std::move(key)), value_(std::move(value)) {}
auto ValueMapEntry::Key() noexcept -> Value& { return key_; }
auto ValueMapEntry::Key() const noexcept -> const Value& { return key_; }
auto ValueMapEntry::EntryValue() noexcept -> Value& { return value_; }
auto ValueMapEntry::EntryValue() const noexcept -> const Value& { return value_; }

auto operator==(const Value& lhs, const Value& rhs) -> bool { return ValuesEqualIterative(lhs, rhs); }

auto operator==(const ValueList& lhs, const ValueList& rhs) -> bool {
    const auto& left_items = lhs.Items();
    const auto& right_items = rhs.Items();
    if (left_items.size() != right_items.size()) {
        return false;
    }
    for (std::size_t idx = 0U; idx < left_items.size(); ++idx) {
        if (!ValuesEqualIterative(left_items.at(idx), right_items.at(idx))) {
            return false;
        }
    }
    return true;
}

auto operator==(const ValueMap& lhs, const ValueMap& rhs) -> bool {
    const auto& left_entries = lhs.Entries();
    const auto& right_entries = rhs.Entries();
    if (left_entries.size() != right_entries.size()) {
        return false;
    }
    for (std::size_t idx = 0U; idx < left_entries.size(); ++idx) {
        if (!ValuesEqualIterative(left_entries.at(idx).Key(), right_entries.at(idx).Key()) ||
            !ValuesEqualIterative(left_entries.at(idx).EntryValue(), right_entries.at(idx).EntryValue())) {
            return false;
        }
    }
    return true;
}

auto operator==(const ValueMapEntry& lhs, const ValueMapEntry& rhs) -> bool {
    return ValuesEqualIterative(lhs.Key(), rhs.Key()) && ValuesEqualIterative(lhs.EntryValue(), rhs.EntryValue());
}

auto IsValidUtf8(std::span<const std::byte> bytes) noexcept -> bool {
    auto remaining = bytes;
    while (!remaining.empty()) {
        const std::size_t consumed = AdvanceUtf8Sequence(remaining);
        if (consumed == 0U) {
            return false;
        }
        remaining = remaining.subspan(consumed);
    }
    return true;
}

auto IsValidUtf8(std::string_view text) noexcept -> bool {
    return IsValidUtf8(std::as_bytes(std::span<const char>{text.data(), text.size()}));
}

auto ValidateForAerospike(const Value& value) -> std::expected<void, AerospikeValueError> {
    std::vector<const Value*> pending;
    pending.push_back(&value);

    while (!pending.empty()) {
        const Value* current = pending.back();
        pending.pop_back();
        if (const auto ok = ValidateAerospikeNode(*current, pending); !ok.has_value()) {
            return std::unexpected(ok.error());
        }
    }
    return {};
}

namespace detail {

class EncodedValueBufferSink {
   public:
    explicit EncodedValueBufferSink(EncodedValueBuffer& out) noexcept : out_(out) {}

    [[nodiscard]] auto CheckHeaderAndPayload(std::size_t total_count) const noexcept -> std::expected<void, WireError> {
        return CheckWireCapacity(written_, total_count);
    }

    [[nodiscard]] auto WriteByte(std::byte value) -> std::expected<void, WireError> {
        return WriteBytes(std::span<const std::byte>{&value, 1U});
    }

    [[nodiscard]] auto WriteBytes(std::span<const std::byte> data) -> std::expected<void, WireError> {
        if (const auto ok = CheckWireCapacity(written_, data.size()); !ok.has_value()) {
            return ok;
        }
        if (!data.empty()) {
            out_.AppendBytes(data);
            written_ += data.size();
        }
        return {};
    }

    [[nodiscard]] auto Written() const noexcept -> std::size_t { return written_; }

   private:
    EncodedValueBuffer& out_;
    std::size_t written_ = 0U;
};

}  // namespace detail

auto EncodedValueBuffer::Bytes() const noexcept -> std::span<const std::byte> {
    if (using_heap_) {
        return std::span<const std::byte>{heap_storage_};
    }
    return std::span<const std::byte>{inline_storage_}.first(inline_size_);
}

auto EncodedValueBuffer::Size() const noexcept -> std::size_t { return using_heap_ ? heap_storage_.size() : inline_size_; }

auto EncodedValueBuffer::Empty() const noexcept -> bool { return Size() == 0U; }

auto EncodedValueBuffer::UsesInlineStorage() const noexcept -> bool { return !using_heap_; }

auto EncodedValueBuffer::Clear() noexcept -> void {
    inline_size_ = 0U;
    heap_storage_.clear();
    using_heap_ = false;
}

auto EncodedValueBuffer::AppendBytes(std::span<const std::byte> data) -> void {
    if (data.empty()) {
        return;
    }
    if (!using_heap_) {
        if (data.size() <= kInlineCapacity - inline_size_) {
            std::memcpy(std::span<std::byte>{inline_storage_}.subspan(inline_size_, data.size()).data(), data.data(), data.size());
            inline_size_ += data.size();
            return;
        }
        const std::size_t needed = inline_size_ + data.size();
        heap_storage_.reserve(std::max(needed, kInlineCapacity * 2U));
        const auto existing = std::span<const std::byte>{inline_storage_}.first(inline_size_);
        heap_storage_.assign(existing.begin(), existing.end());
        using_heap_ = true;
    }
    heap_storage_.insert(heap_storage_.end(), data.begin(), data.end());
}

auto EncodedSize(const Value& value) noexcept -> std::expected<std::size_t, WireError> {
    CountingSink sink;
    WireEncoder encoder{sink};
    return encoder.EncodeRoot(value);
}

auto EncodedSize(const ValueList& list) noexcept -> std::expected<std::size_t, WireError> {
    CountingSink sink;
    WireEncoder encoder{sink};
    return encoder.EncodeRootList(list);
}

auto EncodeInto(const Value& value, std::span<std::byte> out) noexcept -> std::expected<std::size_t, WireError> {
    SpanSink sink{out};
    WireEncoder encoder{sink};
    return encoder.EncodeRoot(value);
}

auto EncodeInto(const ValueList& list, std::span<std::byte> out) noexcept -> std::expected<std::size_t, WireError> {
    SpanSink sink{out};
    WireEncoder encoder{sink};
    return encoder.EncodeRootList(list);
}

auto Encode(const Value& value, EncodedValueBuffer& out) -> std::expected<void, WireError> {
    out.Clear();
    BufferRollbackGuard rollback{out};
    detail::EncodedValueBufferSink sink{out};
    WireEncoder encoder{sink};
    if (const auto res = encoder.EncodeRoot(value); !res.has_value()) {
        return std::unexpected(res.error());
    }
    rollback.Commit();
    return {};
}

auto Encode(const ValueList& list, EncodedValueBuffer& out) -> std::expected<void, WireError> {
    out.Clear();
    BufferRollbackGuard rollback{out};
    detail::EncodedValueBufferSink sink{out};
    WireEncoder encoder{sink};
    if (const auto res = encoder.EncodeRootList(list); !res.has_value()) {
        return std::unexpected(res.error());
    }
    rollback.Commit();
    return {};
}

auto Encode(const Value& value, std::vector<std::byte>& out) -> std::expected<void, WireError> {
    VectorRollbackGuard rollback{out, out.size()};
    VectorSink sink{out};
    WireEncoder encoder{sink};
    if (const auto res = encoder.EncodeRoot(value); !res.has_value()) {
        return std::unexpected(res.error());
    }
    rollback.Commit();
    return {};
}

auto Encode(const ValueList& list, std::vector<std::byte>& out) -> std::expected<void, WireError> {
    VectorRollbackGuard rollback{out, out.size()};
    VectorSink sink{out};
    WireEncoder encoder{sink};
    if (const auto res = encoder.EncodeRootList(list); !res.has_value()) {
        return std::unexpected(res.error());
    }
    rollback.Commit();
    return {};
}

auto Decode(std::span<const std::byte> bytes) -> std::expected<Value, WireError> {
    ValueBuilderVisitor visitor;
    WireDecoder decoder{bytes, visitor};
    if (const auto res = decoder.Run(); !res.has_value()) {
        return std::unexpected(res.error());
    }
    return visitor.TakeResult();
}

auto ValidateWireFrame(std::span<const std::byte> bytes) noexcept -> std::expected<void, WireError> {
    ValidationVisitor visitor;
    WireDecoder decoder{bytes, visitor};
    return decoder.Run();
}

auto ToString(ValueTag tag) noexcept -> std::string_view {
    switch (tag) {
        case ValueTag::kNull:
            return "null";
        case ValueTag::kInt64:
            return "int64";
        case ValueTag::kFloat64:
            return "float64";
        case ValueTag::kBool:
            return "bool";
        case ValueTag::kString:
            return "string";
        case ValueTag::kBlob:
            return "blob";
        case ValueTag::kList:
            return "list";
        case ValueTag::kMap:
            return "map";
        case ValueTag::kGeoJson:
            return "geojson";
        case ValueTag::kTypedBlob:
            return "typed_blob";
    }
    return "unknown value tag";
}

auto ToString(WireError error) noexcept -> std::string_view {
    switch (error) {
        case WireError::kTruncated:
            return "truncated wire frame";
        case WireError::kTrailingBytes:
            return "trailing bytes after wire frame";
        case WireError::kUnknownTag:
            return "unknown wire value tag";
        case WireError::kInvalidBool:
            return "invalid wire bool value";
        case WireError::kInvalidUtf8:
            return "invalid UTF-8 string";
        case WireError::kDepthExceeded:
            return "wire nesting depth limit exceeded";
        case WireError::kElementLimitExceeded:
            return "wire element count limit exceeded";
        case WireError::kSizeLimitExceeded:
            return "wire byte size limit exceeded";
        case WireError::kBufferTooSmall:
            return "destination buffer too small";
    }
    return "unknown wire error";
}

auto ToString(AerospikeValueError error) noexcept -> std::string_view {
    switch (error) {
        case AerospikeValueError::kInvalidUtf8:
            return "invalid UTF-8 string";
        case AerospikeValueError::kInvalidMapKeyType:
            return "unsupported Aerospike map key type (only int64, string, and blob are allowed)";
        case AerospikeValueError::kEmbeddedNulInMapKey:
            return "Aerospike string map key must not contain embedded NUL bytes";
        case AerospikeValueError::kDuplicateMapKey:
            return "duplicate key in Aerospike map";
        case AerospikeValueError::kInvalidBlobSubtype:
            return "unsupported Aerospike typed blob subtype";
    }
    return "unknown Aerospike value error";
}

}  // namespace aerospike::wasm
