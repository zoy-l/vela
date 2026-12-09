#include "runtime/heap/root_buffer.h"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <memory>
#include <optional>
#include <span>
#include <vector>

#include "runtime/heap/heap.h"
#include "runtime/heap/intrusive_link_internal.h"
#include "runtime/isolate/external_resources.h"
#include "runtime/value/object.h"
#include "runtime/value/value.h"

namespace vela::runtime {
namespace {

bool HasSameRoot(Value first, Value value) noexcept {
  if (first.IsObject()) {
    return value.IsObject() && value.AsObject() == first.AsObject();
  }
  if (first.IsString()) {
    return value.IsString() && value.AsString() == first.AsString();
  }
  return !value.IsReference();
}

}  // namespace

RootBuffer::RootBuffer(Heap& heap,
                       std::size_t count,
                       std::optional<ExternalResourceKind> resource_kind) noexcept
    : heap_(&heap),
      count_(count),
      equal_root_prefix_(std::min<std::size_t>(count, 1)),
      resource_kind_(resource_kind) {
  if (count > std::numeric_limits<std::size_t>::max() / sizeof(Value)) {
    return;
  }
  if (count == 1) {
    values_ = &inline_value_;
  } else if (count != 0) {
    values_ = static_cast<Value*>(heap.AllocateNative(count * sizeof(Value)));
    if (values_ == nullptr) {
      return;
    }
    std::uninitialized_value_construct_n(values_, count);
  }
  if (resource_kind_) {
    identity_ = heap.next_root_identity_++;
  }
  internal::PrependIntrusive(*this, heap.root_buffers_, &RootBuffer::next_, &RootBuffer::previous_);
  // 新槽全部为 null；本轮无需把新建缓冲加入扫描队列，后续 Set 执行根写屏障。
}

RootBuffer::~RootBuffer() {
  if (heap_->pending_root_buffers_ == this) {
    heap_->pending_root_buffers_ = next_;
    heap_->root_scan_index_ = 0;
    heap_->root_scan_started_ = false;
  }
  internal::UnlinkIntrusive(*this, &RootBuffer::next_, &RootBuffer::previous_);
  if (count_ != 1) {
    heap_->FreeNative(values_);
  }
}

void RootBuffer::Set(std::size_t index, Value value) noexcept {
  const auto values = std::span(values_, count_);
  if (index <= equal_root_prefix_) {
    if (!HasSameRoot(values.front(), value)) {
      equal_root_prefix_ = std::max<std::size_t>(1, index);
    } else if (index == equal_root_prefix_) {
      ++equal_root_prefix_;
    }
  }
  const auto slot = values.subspan(index, 1);
  slot.front() = value;
  changed_since_scan_ = true;
  heap_->WriteRootBarrier(slot);
}

void Heap::BeginRootBufferScan() noexcept {
  // 直接借用注册链；注册表本身也必须分段，不能在开始回收时遍历所有缓冲。
  pending_root_buffers_ = root_buffers_;
  root_scan_index_ = 0;
  root_scan_started_ = false;
}

void Heap::MarkRootValues(std::span<const Value> values) noexcept {
  if (values.size() == 1) {
    // 片尾只剩一个槽时直接标记，无需建立批次颜色和计数。
    MarkValue(values.front());
  } else {
    const auto color = barrier_state_.color;
    const auto age = static_cast<std::uint8_t>(
        barrier_state_.strategy == GcStrategy::kGenerational ? kGcOldMask : 0);
    std::size_t leaf_roots = 0;
    const auto mark_leaf = [&](HeapObject& object) {
      if (!color.IsMarked(object)) {
        // 无出边根共用本片颜色与计数更新；重复根只计数一次。
        color.Apply(object, age);
        ++leaf_roots;
      }
    };
    for (const auto value : values) {
      if (auto* string = value.IsString() ? value.AsString() : nullptr) {
        mark_leaf(string->header_);
        continue;
      }
      if (auto* object = value.IsObject() ? value.AsObject() : nullptr) {
        const auto* layout = object->kind == ObjectKind::Instance ? object->layout : nullptr;
        if (layout != nullptr && IsInlineScalarInstance(*layout) &&
            layout->program_owner_ == nullptr) {
          mark_leaf(*object);
        } else {
          MarkObject(*object);
        }
      }
    }
    unmarked_objects_ -= leaf_roots;
  }
}

void Heap::TraceRootBufferStep() noexcept {
  // 总槽数和根登记项都有限额；小缓冲合批，避免一个槽就消耗一次宿主调用。
  constexpr std::size_t kRootSlotsPerStep = 256;
  constexpr std::size_t kRootBuffersPerStep = 16;
  std::size_t remaining = kRootSlotsPerStep;
  for (std::size_t visited = 0;
       visited < kRootBuffersPerStep && remaining != 0 && pending_root_buffers_ != nullptr;
       ++visited) {
    auto& buffer = *pending_root_buffers_;
    if (buffer.count_ == 1) {
      // 单槽根没有跨片游标，避免在每个登记项上建立和清空同一组扫描状态。
      if (!minor_collection_ || buffer.changed_since_scan_) {
        buffer.changed_since_scan_ = false;
        MarkValue(*buffer.values_);
        --remaining;
      }
      pending_root_buffers_ = buffer.next_;
      continue;
    }
    if (!root_scan_started_) {
      // 上轮存活者已全部提升；干净缓冲只含老对象，minor 由记忆集追踪其出边。
      if (buffer.count_ == 0 || (minor_collection_ && !buffer.changed_since_scan_)) {
        pending_root_buffers_ = buffer.next_;
        continue;
      }
      buffer.changed_since_scan_ = false;
      root_scan_started_ = true;
      // 读前缀中的最后一槽即可保活整个前缀；跨步改写经过 Set 的根写屏障。
      root_scan_index_ = buffer.equal_root_prefix_ - 1;
    }
    const auto count = std::min(remaining, buffer.count_ - root_scan_index_);
    const auto values = buffer.values().subspan(root_scan_index_, count);
    MarkRootValues(values);
    remaining -= count;
    root_scan_index_ += count;
    if (root_scan_index_ == buffer.count_) {
      pending_root_buffers_ = buffer.next_;
      root_scan_index_ = 0;
      root_scan_started_ = false;
    }
  }
}

void Heap::AppendRootResources(std::vector<ExternalResourceInfo>& result) const {
  const auto append = [&result](auto* root) {
    for (; root != nullptr; root = root->next_) {
      const auto kind = root->resource_kind_;
      if (kind) {
        result.push_back({.kind = *kind, .identity = root->identity_, .references = 1});
      }
    }
  };
  append(root_buffers_);
  append(roots_);
}

}  // namespace vela::runtime
