#pragma once

#include <cstddef>

#include "runtime/heap/gc_work_budget.h"
#include "runtime/heap/heap.h"

namespace vela::runtime::test {

// 回归测试用这些公开行为边界证明暂停预算，而不是从当前实现反推预期值。
inline constexpr auto kTraceBytesPerWorkUnit = internal::kGcTraceBytesPerStep;
inline constexpr auto kWorkUnitsPerStep = internal::kGcWorkUnitsPerStep;

inline void FinishMarking(Heap& heap) {
  while (heap.phase() == GcPhase::Roots || heap.phase() == GcPhase::Mark) {
    heap.Step(1);
  }
}

}  // namespace vela::runtime::test
