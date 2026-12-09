#pragma once

#include <cstddef>
#include <cstdint>
#include <limits>
#include <memory>
#include <string_view>
#include <type_traits>

#include "runtime/value/object.h"

namespace vela::runtime {

struct NativeMemoryLayout;
struct NativeImage;

class StringObject final {
 private:
  struct AllocationToken {};

 public:
  explicit StringObject([[maybe_unused]] AllocationToken token) noexcept {}
  ~StringObject() = default;
  StringObject(const StringObject&) = delete;
  StringObject& operator=(const StringObject&) = delete;
  StringObject(StringObject&&) = delete;
  StringObject& operator=(StringObject&&) = delete;

  [[nodiscard]] std::string_view value() const noexcept { return {data_, header_.length}; }
  [[nodiscard]] std::uint32_t length() const noexcept { return header_.auxiliary_length; }
  // 调用方已验证 index <= length()；允许末尾边界，用于切片。
  [[nodiscard]] std::size_t ByteOffset(std::uint32_t index) const noexcept;

 private:
  friend class Heap;
  friend struct NativeMemoryLayout;

  using ImageOwner = std::shared_ptr<const NativeImage>;

  [[nodiscard]] bool IsInline() const noexcept { return data_ == StorageAfter<char>(*this); }
  [[nodiscard]] static constexpr std::size_t ImageAllocationSize() noexcept {
    return sizeof(StringObject) + sizeof(ImageOwner);
  }
  [[nodiscard]] ImageOwner* image_owner_storage() noexcept {
    return StorageAfter<ImageOwner>(*this);
  }
  void AttachImageBytes(std::string_view bytes, const ImageOwner& owner) noexcept;
  void ReleaseImageOwner() noexcept;

  // 字节发布给脚本后不可变；位置缓存仅在 Isolate 所属线程更新，无需 GC 写屏障。
  HeapObject header_;
  // 普通字符串借用自己的尾部；映像常量借用不可变代码映像，尾部保活其共享所有者。
  const char* data_ = nullptr;
};

static_assert(std::is_standard_layout_v<StringObject>);
static_assert(std::is_trivially_destructible_v<StringObject>);

[[nodiscard]] inline bool IsEqualString(const StringObject& left,
                                        const StringObject& right) noexcept {
  return &left == &right || left.value() == right.value();
}

inline constexpr std::size_t kMaximumStringLength =
    std::numeric_limits<std::uint32_t>::max() - sizeof(StringObject);

}  // namespace vela::runtime
