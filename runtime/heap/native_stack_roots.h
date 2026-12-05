#pragma once

#include <span>

#include "runtime/heap/heap.h"
#include "runtime/value/value.h"

namespace vela::runtime {

// 同步借用的根严格按栈序退出，共用生成代码的根链；不拥有独立外部资源或稳定句柄。
// values 在作用域内保持有效，发布时保留增量标记和清扫阶段的新根写屏障。
class NativeRootScope final {
 public:
  NativeRootScope(Heap& heap, std::span<const Value> values) noexcept
      : head_(heap.native_stack_roots_head()),
        frame_{.values = values.data(), .count = values.size(), .previous = *head_} {
    *head_ = &frame_;
    if (heap.IsCollecting()) {
      heap.WriteRootBarrier(values);
    }
  }
  ~NativeRootScope() { *head_ = frame_.previous; }
  NativeRootScope(const NativeRootScope&) = delete;
  NativeRootScope& operator=(const NativeRootScope&) = delete;
  NativeRootScope(NativeRootScope&&) = delete;
  NativeRootScope& operator=(NativeRootScope&&) = delete;

 private:
  NativeStackRoots** head_;
  NativeStackRoots frame_;
};

}  // namespace vela::runtime
