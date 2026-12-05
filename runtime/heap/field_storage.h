#pragma once

#include <cstddef>
#include <cstdint>
#include <cstring>
#include <span>

#include "runtime/value/value.h"

namespace vela::runtime {

// 对象字段采用连续载荷和独立标签区；跨运行时边界时才重建完整 Value。
// 调用者保证字段数、索引和存储范围有效，且借用不跨字段迁移或可能迁移的安全点。
class FieldStorage final {
 public:
  static constexpr std::size_t kPayloadBytes = sizeof(Value::payload_);
  static constexpr std::size_t kKindBytes = sizeof(ValueKind);

  [[nodiscard]] static constexpr std::size_t KindOffset(std::uint32_t count,
                                                        std::uint32_t index) noexcept {
    return (static_cast<std::size_t>(count) * kPayloadBytes) +
           (static_cast<std::size_t>(index) * kKindBytes);
  }
  [[nodiscard]] static constexpr std::size_t Size(std::uint32_t count) noexcept {
    return static_cast<std::size_t>(count) * (kPayloadBytes + kKindBytes);
  }
  [[nodiscard]] static std::uint64_t LoadPayload(std::span<const std::byte> storage,
                                                 std::uint32_t index) noexcept {
    std::uint64_t payload = 0;
    std::memcpy(&payload, storage.subspan(static_cast<std::size_t>(index) * kPayloadBytes).data(),
                kPayloadBytes);
    return payload;
  }
  static void StorePayload(std::span<std::byte> storage,
                           std::uint32_t index,
                           std::uint64_t payload) noexcept {
    std::memcpy(storage.subspan(static_cast<std::size_t>(index) * kPayloadBytes).data(), &payload,
                kPayloadBytes);
  }
  [[nodiscard]] static Value Load(std::span<const std::byte> storage,
                                  std::uint32_t count,
                                  std::uint32_t index) noexcept {
    Value value;
    const auto payload = storage.subspan(static_cast<std::size_t>(index) * kPayloadBytes);
    const auto kind = storage.subspan(KindOffset(count, index));
    std::memcpy(value.payload_.data(), payload.data(), kPayloadBytes);
    std::memcpy(&value.kind_, kind.data(), kKindBytes);
    return value;
  }
  static void Store(std::span<std::byte> storage,
                    std::uint32_t count,
                    std::uint32_t index,
                    Value value) noexcept {
    const auto payload = storage.subspan(static_cast<std::size_t>(index) * kPayloadBytes);
    const auto kind = storage.subspan(KindOffset(count, index));
    std::memcpy(payload.data(), value.payload_.data(), kPayloadBytes);
    std::memcpy(kind.data(), &value.kind_, kKindBytes);
  }
};

}  // namespace vela::runtime
