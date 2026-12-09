#include "runtime/heap/heap.h"

#include <algorithm>
#include <cstddef>
#include <cstdint>

#include "runtime/value/object.h"

namespace vela::runtime {

namespace {

// 与 Lua 式非移动分代相同，minor 存活者直接提升；大回收保持现有增量路径。
// 即使活集存量稳定，老对象之间也可能持续替换；按次数上限定期回收老年代。
constexpr std::size_t kMinorsBeforeFullCollection = 16;

}  // namespace

void Heap::Remember(HeapObject& object) noexcept {
  if ((object.mark_bit & kGcRememberedMask) != 0) {
    return;
  }
  object.mark_bit |= kGcRememberedMask;
  remembered_.push_back(&object);
}

bool Heap::NeedsMinorRescan(const HeapObject& object) noexcept {
  // 这些对象的引用载荷可通过独立状态或元数据缓存修改，不经过 source 写屏障。
  // 将它们固定纳入记忆集，确保每次 minor 都读取当前出边。
  switch (object.kind) {
    case ObjectKind::Future:
    case ObjectKind::Completer:
    case ObjectKind::NativeProgram:
    case ObjectKind::Reflection:
    case ObjectKind::ReactiveList:
    case ObjectKind::ReactiveDependencyBlock:
      return true;
    case ObjectKind::Instance:
      return object.layout->storage() == ClassStorage::ReactiveComputation;
    default:
      return false;
  }
}

void Heap::PrepareGenerationalCollection(GcCollection collection) noexcept {
  remembered_scan_index_ = 0;
  remembered_compact_index_ = 0;
  remembered_retained_ = 0;
  minor_collection_ = barrier_state_.strategy == GcStrategy::kGenerational &&
                      collection == GcCollection::kScheduled &&
                      allocated_bytes_ < major_gc_threshold_ &&
                      minors_since_full_ < kMinorsBeforeFullCollection;
  if (minor_collection_) {
    ++minor_collections_;
    ++minors_since_full_;
    return;
  }
  ++full_collections_;
  if (barrier_state_.strategy != GcStrategy::kGenerational) {
    return;
  }
  minors_since_full_ = 0;
  remembered_.clear();
  *objects_tail_ = old_objects_;
  if (old_objects_ != nullptr) {
    objects_tail_ = old_objects_tail_;
  }
  old_objects_ = nullptr;
  old_objects_tail_ = &old_objects_;
  old_chain_object_count_ = 0;
}

void Heap::PromoteObject(HeapObject& object) noexcept {
  // 引用追踪保留了本轮的灰队列；原地提升不改变颜色或扫描进度。
  object.mark_bit |= kGcOldMask;
  if (NeedsMinorRescan(object)) {
    Remember(object);
  }
}

void Heap::CompactRememberedStep(std::size_t& work_budget) noexcept {
  // 每工作单元最多整理 16 个固定地址的源，只修改标记和指针，不运行析构或载荷扫描。
  while (work_budget != 0 && remembered_compact_index_ < remembered_.size()) {
    const auto end =
        remembered_compact_index_ +
        std::min(kRememberedSourcesPerStep, remembered_.size() - remembered_compact_index_);
    while (remembered_compact_index_ < end) {
      auto* object = remembered_[remembered_compact_index_++];
      object->mark_bit &= static_cast<std::uint8_t>(~static_cast<std::uint32_t>(kGcRememberedMask));
      if (NeedsMinorRescan(*object)) {
        object->mark_bit |= kGcRememberedMask;
        remembered_[remembered_retained_++] = object;
      }
    }
    --work_budget;
  }
}

void Heap::PromoteSurvivors() noexcept {
  remembered_.resize(remembered_retained_);
  *objects_tail_ = old_objects_;
  if (old_objects_ == nullptr && objects_ != nullptr) {
    old_objects_tail_ = objects_tail_;
  }
  old_objects_ = objects_;
  old_chain_object_count_ = object_count_;
  objects_ = nullptr;
  objects_tail_ = &objects_;
}

}  // namespace vela::runtime
