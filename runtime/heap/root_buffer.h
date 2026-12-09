#pragma once

#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>

#include "runtime/isolate/external_resources.h"
#include "runtime/value/value.h"

namespace vela::runtime {

class Heap;

// 大根集合拥有固定地址存储，写入必须经过 Set；GC 可跨 Step 借用扫描游标。
// 与借用任意可变 C++ 栈内存的 RootRange 不同，这个接口能建立完整的根写屏障。
class RootBuffer final {
 public:
  RootBuffer(
      Heap& heap,
      std::size_t count,
      std::optional<ExternalResourceKind> resource_kind = ExternalResourceKind::RootRange) noexcept;
  ~RootBuffer();
  RootBuffer(const RootBuffer&) = delete;
  RootBuffer& operator=(const RootBuffer&) = delete;
  RootBuffer(RootBuffer&&) = delete;
  RootBuffer& operator=(RootBuffer&&) = delete;

  [[nodiscard]] bool IsAllocated() const noexcept { return count_ == 0 || values_ != nullptr; }
  [[nodiscard]] std::span<const Value> values() const noexcept { return {values_, count_}; }
  // index 必须在 values() 范围内；Set 不分配，新灰节点在后续标记步骤保活。
  void Set(std::size_t index, Value value) noexcept;

 private:
  friend class Heap;
  Heap* heap_;
  Value* values_ = nullptr;
  std::size_t count_;
  // 已验证的前缀指向同一对象，或全为非引用值。Set 只根据实际写入扩展前缀。
  std::size_t equal_root_prefix_;
  RootBuffer* next_ = nullptr;
  bool changed_since_scan_ = false;
  // 单槽根与扫描状态放在同一对象中，注册表遍历无需追踪独立的原生分配。
  Value inline_value_;
  std::uint64_t identity_ = 0;
  std::optional<ExternalResourceKind> resource_kind_;
  RootBuffer** previous_ = nullptr;
};

}  // namespace vela::runtime
