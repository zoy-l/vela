#include "runtime/native/native_metadata.h"

#include <algorithm>
#include <cstddef>
#include <span>
#include <type_traits>
#include <variant>

#include "runtime/isolate/layout_buffer_pool.h"
#include "runtime/isolate/program_layouts.h"
#include "runtime/native/native_metadata_marks.h"
#include "runtime/value/object.h"

namespace vela::runtime {
namespace {

constexpr std::size_t kSynchronousTraceBudget = 128;
static_assert(alignof(ClassLayout) >= alignof(void*));
static_assert(alignof(NominalType) >= alignof(void*));
static_assert(alignof(ArrayLayout) >= alignof(void*));
static_assert(alignof(CollectionLayout) >= alignof(void*));
static_assert(alignof(TypeSignature) >= alignof(void*));
static_assert(alignof(InterfaceType) >= alignof(void*));
static_assert(alignof(CodeIdentity) >= alignof(void*));

}  // namespace

NativeMetadataSet::NativeMetadataSet(LayoutBufferPool& buffers)
    : classes(buffers),
      nominals(buffers),
      arrays(buffers),
      collections(buffers),
      signatures(buffers),
      interfaces(buffers),
      code_identities(buffers) {}

bool NativeMetadataSet::IsEmpty() const noexcept {
  return std::ranges::all_of(groups(), [](const auto* entries) { return entries->IsEmpty(); });
}

NativeMetadataTracer::NativeMetadataTracer(LayoutBufferPool& buffers,
                                           const NativeMetadataSet& collectible)
    : collectible_(&collectible), reached_(buffers) {}

void NativeMetadataTracer::Mark(const ClassLayout* layout) {
  if (layout == nullptr ||
      reached_.classes.Insert(layout) == NativeMetadataMarks::Insertion::Present) {
    return;
  }
  pending_.push_back({.node = layout});
}

void NativeMetadataTracer::Mark(const NominalType* nominal) {
  if (nominal == nullptr ||
      reached_.nominals.Insert(nominal) == NativeMetadataMarks::Insertion::Present) {
    return;
  }
  pending_.push_back({.node = nominal});
}

void NativeMetadataTracer::Mark(const ArrayLayout* layout) {
  if (layout != nullptr &&
      reached_.arrays.Insert(layout) == NativeMetadataMarks::Insertion::Inserted) {
    pending_.push_back({.node = layout});
  }
}

void NativeMetadataTracer::Mark(const CollectionLayout* layout) {
  if (layout != nullptr &&
      reached_.collections.Insert(layout) == NativeMetadataMarks::Insertion::Inserted) {
    pending_.push_back({.node = layout});
  }
}

void NativeMetadataTracer::Mark(const TypeSignature* signature) {
  if (signature == nullptr ||
      reached_.signatures.Insert(signature) == NativeMetadataMarks::Insertion::Present) {
    return;
  }
  pending_.push_back({.node = signature});
}

void NativeMetadataTracer::Mark(const InterfaceType* interface) {
  if (interface != nullptr) {
    reached_.interfaces.Insert(interface);
  }
}

void NativeMetadataTracer::Mark(const CodeIdentity* identity) {
  if (identity != nullptr) {
    reached_.code_identities.Insert(identity);
  }
}

void NativeMetadataTracer::Mark(TypeConstraint type) {
  Mark(type.nominal);
  Mark(type.array);
  Mark(type.collection);
  Mark(type.signature);
  Mark(type.interface);
}

void NativeMetadataTracer::Mark(const ProgramLayouts& layouts) {
  pending_.push_back({.node = &layouts});
}

void NativeMetadataTracer::TraceStep(std::size_t work_budget) {
  while (work_budget != 0 && !pending_.empty()) {
    const auto item = pending_.back();
    pending_.pop_back();
    std::visit(
        [&](const auto* node) {
          if constexpr (std::is_same_v<decltype(node), const TypeSignature*> ||
                        std::is_same_v<decltype(node), const ProgramLayouts*>) {
            Trace(node, item.index, work_budget);
          } else {
            Trace(node, item.index);
            --work_budget;
          }
        },
        item.node);
  }
}

void NativeMetadataTracer::ClearStep(std::size_t work_budget) {
  coverage_ = Coverage::Pending;
  coverage_category_ = 0;
  coverage_last_ = nullptr;
  for (auto* entries : reached_.groups()) {
    entries->ClearStep(work_budget);
  }
}

NativeMetadataTracer::Coverage NativeMetadataTracer::CheckCollectibleStep(std::size_t work_budget) {
  if (coverage_ == Coverage::Complete) {
    return coverage_;
  }
  coverage_ = Coverage::Pending;
  const auto collectible = collectible_->groups();
  const auto reached = reached_.groups();
  while (work_budget != 0 && coverage_category_ < collectible.size()) {
    const auto& entries = *collectible[coverage_category_];
    const auto& live = *reached[coverage_category_];
    // 同类集合共用地址粒度，按位验证覆盖关系；每个可回收地址仍消耗一个预算。
    // 永久提升可以移除成员，跨片只保存逻辑地址，不能保存失效的范围迭代器。
    const auto status = entries.CheckCoveredStep(live, coverage_last_, work_budget);
    if (status != Coverage::Complete) {
      coverage_ = status;
      return coverage_;
    }
    ++coverage_category_;
    coverage_last_ = nullptr;
  }
  if (coverage_category_ == collectible.size()) {
    coverage_ = Coverage::Complete;
  }
  return coverage_;
}

void NativeMetadataTracer::Finish() {
  while (IsTracing()) {
    TraceStep(kSynchronousTraceBudget);
  }
}

void NativeMetadataTracer::Trace(const ClassLayout* layout, std::size_t index) {
  const auto fields = layout->value_fields();
  if (index == 0) {
    if (!fields.empty()) {
      pending_.push_back({.node = layout, .index = 1});
    }
    Mark(&layout->nominal_type());
    Mark(layout->callable_type());
    Mark(layout->code_identity());
    return;
  }
  if (index < fields.size()) {
    pending_.push_back({.node = layout, .index = index + 1});
  }
  Mark(fields[index - 1].layout);
}

void NativeMetadataTracer::Trace(const NominalType* nominal, std::size_t index) {
  const auto interfaces = nominal->interfaces();
  if (index == 0) {
    if (!interfaces.empty()) {
      pending_.push_back({.node = nominal, .index = 1});
    }
    Mark(nominal->fixed_layout());
    Mark(nominal->base());
    return;
  }
  if (index < interfaces.size()) {
    pending_.push_back({.node = nominal, .index = index + 1});
  }
  Mark(interfaces[index - 1]);
}

void NativeMetadataTracer::Trace(const ArrayLayout* layout, [[maybe_unused]] std::size_t index) {
  Mark(layout->element);
  Mark(layout->value_layout);
}

void NativeMetadataTracer::Trace(const CollectionLayout* layout,
                                 [[maybe_unused]] std::size_t index) {
  Mark(layout->keys.element);
  Mark(layout->keys.value_layout);
  if (const auto& values = layout->values) {
    Mark(values->element);
    Mark(values->value_layout);
  }
}

void NativeMetadataTracer::Trace(const TypeSignature* signature,
                                 std::size_t index,
                                 std::size_t& work_budget) {
  while (index == 0 && signature->parameters.empty() && !signature->narrowed_parameter &&
         !signature->false_narrowed_parameter && signature->result) {
    const auto& result = *signature->result;
    const auto* next = result.signature;
    if (next == nullptr || result.nominal != nullptr || result.array != nullptr ||
        result.collection != nullptr || result.interface != nullptr) {
      break;
    }
    // 单出边签名链在当前预算内直接前进；每个节点仍消耗一个单元。
    // 到片尾才登记待续节点，避免反复写入同一个队列槽并分派 variant。
    --work_budget;
    if (reached_.signatures.Insert(next) == NativeMetadataMarks::Insertion::Present) {
      return;
    }
    signature = next;
    if (work_budget == 0) {
      pending_.push_back({.node = signature});
      return;
    }
  }
  const auto& parameters = signature->parameters;
  if (index == 0) {
    --work_budget;
    if (!parameters.empty()) {
      pending_.push_back({.node = signature, .index = 1});
    }
    if (signature->result) {
      Mark(*signature->result);
    }
    if (signature->narrowed_parameter) {
      Mark(*signature->narrowed_parameter);
    }
    if (signature->false_narrowed_parameter) {
      Mark(*signature->false_narrowed_parameter);
    }
    return;
  }
  const auto first = index - 1;
  const auto count = std::min(work_budget, parameters.size() - first);
  const auto next = first + count;
  if (next < parameters.size()) {
    pending_.push_back({.node = signature, .index = next + 1});
  }
  // 每条参数边仍消耗一个预算，只把重复的 variant 分派和续扫入队合并到批次边界。
  for (const auto& parameter : std::span(parameters).subspan(first, count)) {
    Mark(parameter.type);
  }
  work_budget -= count;
}

void NativeMetadataTracer::Trace(const ProgramLayouts* layouts,
                                 std::size_t index,
                                 std::size_t& work_budget) {
  const auto count = layouts->classes.size() + layouts->arrays.size() +
                     layouts->collections.size() + layouts->interfaces.size() +
                     layouts->types.size();
  const auto end = index + std::min(work_budget, count - index);
  if (index == end) {
    return;
  }
  if (end < count) {
    pending_.push_back({.node = layouts, .index = end});
  }
  std::size_t base = 0;
  const auto mark_range = [&](const auto& entries) {
    const auto first = index > base ? index - base : 0;
    const auto last = end > base ? std::min(entries.size(), end - base) : 0;
    for (auto position = first; position < last; ++position) {
      Mark(entries[position]);
    }
    base += entries.size();
  };
  mark_range(layouts->classes);
  mark_range(layouts->arrays);
  mark_range(layouts->collections);
  mark_range(layouts->interfaces);
  mark_range(layouts->types);
  work_budget -= end - index;
}

}  // namespace vela::runtime
