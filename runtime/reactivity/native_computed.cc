#include "runtime/reactivity/native_computed.h"

#include <array>
#include <cstddef>
#include <cstdint>
#include <expected>
#include <limits>
#include <memory>
#include <optional>
#include <span>
#include <utility>

#include "base/declaration.h"
#include "base/execution_status.h"
#include "base/reactivity.h"
#include "runtime/heap/heap.h"
#include "runtime/isolate/isolate.h"
#include "runtime/native/native_abi.h"
#include "runtime/native/native_call.h"
#include "runtime/native/native_control.h"
#include "runtime/reactivity/context.h"
#include "runtime/reactivity/graph.h"
#include "runtime/reactivity/list.h"
#include "runtime/reactivity/sources.h"
#include "runtime/reactivity/storage.h"
#include "runtime/reactivity/value_comparison.h"
#include "runtime/value/object.h"
#include "runtime/value/value.h"

namespace vela::runtime {
namespace {

using CellField = ComputedStorageField;
using reactive_internal::DecodeCounter;
using reactive_internal::DependencyField;
using reactive_internal::EncodeCounter;
using reactive_internal::Read;
using reactive_internal::Store;

bool IsComputing(const HeapObject& cell) noexcept {
  const auto value = Read(cell, CellField::Computing);
  return value.IsBoolean() && value.AsBoolean();
}

constexpr std::size_t kInlineValidationFrames = 16;

struct ValidationFrame final {
  HeapObject* cell = nullptr;
  HeapObject* dependency = nullptr;
  bool needs_evaluation = false;
  bool resume_dependency = false;
};

// 活跃路径由最外层计算的前向依赖保根；临时栈只借用节点，增长失败不改变缓存。
class ValidationStack final {
 public:
  explicit ValidationStack(Heap& heap) noexcept : heap_(&heap), frames_(inline_.data()) {}
  ~ValidationStack() {
    while (!IsEmpty()) {
      Pop();
    }
    if (frames_ != inline_.data()) {
      heap_->FreeNative(frames_);
    }
  }
  ValidationStack(const ValidationStack&) = delete;
  ValidationStack& operator=(const ValidationStack&) = delete;
  ValidationStack(ValidationStack&&) = delete;
  ValidationStack& operator=(ValidationStack&&) = delete;

  [[nodiscard]] bool IsEmpty() const noexcept { return size_ == 0; }
  [[nodiscard]] ValidationFrame& back() noexcept { return std::span(frames_, size_).back(); }

  [[nodiscard]] std::expected<void, ExecutionStatus> Push(HeapObject& cell) noexcept {
    if (size_ == capacity_) {
      if (capacity_ > std::numeric_limits<std::size_t>::max() / 2) {
        return std::unexpected(ExecutionStatus::OutOfMemory);
      }
      const auto capacity = capacity_ * 2;
      if (capacity > std::numeric_limits<std::size_t>::max() / sizeof(ValidationFrame)) {
        return std::unexpected(ExecutionStatus::OutOfMemory);
      }
      auto* allocated =
          static_cast<ValidationFrame*>(heap_->AllocateNative(capacity * sizeof(ValidationFrame)));
      if (allocated == nullptr) {
        return std::unexpected(ExecutionStatus::OutOfMemory);
      }
      std::uninitialized_copy_n(frames_, size_, allocated);
      if (frames_ != inline_.data()) {
        heap_->FreeNative(frames_);
      }
      frames_ = allocated;
      capacity_ = capacity;
    }
    auto* destination = std::span(frames_, capacity_).subspan(size_).data();
    std::construct_at(destination,
                      ValidationFrame{
                          .cell = &cell,
                          .dependency = Read(cell, CellField::DependencyHead).AsObjectOrNull(),
                          .needs_evaluation = Read(cell, CellField::Status).IsNull(),
                      });
    ++size_;
    Store(*heap_, cell, CellField::Computing, Value::Boolean(true));
    return {};
  }

  void Pop() noexcept {
    Store(*heap_, *back().cell, CellField::Computing, Value::Boolean(false));
    --size_;
  }

 private:
  std::array<ValidationFrame, kInlineValidationFrames> inline_;
  Heap* heap_;
  ValidationFrame* frames_;
  std::size_t capacity_ = kInlineValidationFrames;
  std::size_t size_ = 0;
};

std::expected<Value, ExecutionStatus> CachedResult(NativeExecution& execution,
                                                   const HeapObject& cell) {
  const auto status = static_cast<ExecutionStatus>(Read(cell, CellField::Status).AsInteger());
  if (status == ExecutionStatus::Returned) {
    return Read(cell, CellField::Value);
  }
  const auto error = Read(cell, CellField::Failure);
  return std::unexpected(error.IsNull() ? status : execution.Rethrow(error));
}

void FinishDependencies(Isolate& isolate, HeapObject& cell, ExecutionStatus status) noexcept {
  auto& heap = isolate.heap();
  auto& context = isolate.reactivity();
  const auto epoch = Read(cell, CellField::Epoch);
  const auto map = Read(cell, CellField::Dependencies);
  auto* current = Read(cell, CellField::DependencyHead).AsObjectOrNull();
  HeapObject* previous = nullptr;
  bool removed_active_edge = false;
  while (current != nullptr) {
    const auto next = Read(*current, DependencyField::Next);
    const bool seen = Read(*current, DependencyField::Seen).AsInteger() == epoch.AsInteger();
    const bool successful = Read(*current, DependencyField::Successful).AsBoolean();
    if (!seen && (status == ExecutionStatus::Returned || !successful)) {
      if (auto* graph = context.graph();
          graph != nullptr && !Read(*current, DependencyField::ActiveEdge).IsNull()) {
        removed_active_edge = true;
        graph->ForgetDependency(*current);
      }
      if (previous == nullptr) {
        Store(heap, cell, CellField::DependencyHead, next);
      } else {
        Store(heap, *previous, DependencyField::Next, next);
      }
      std::ignore =
          Heap::RemoveCollection(*map.AsObject(), Read(*current, DependencyField::Identity));
    } else {
      if (status == ExecutionStatus::Returned) {
        Store(heap, *current, DependencyField::Successful, Value::Boolean(true));
      }
      const auto owner = Read(*current, DependencyField::Owner);
      const DeclarationId declaration{
          .value = DecodeCounter(Read(*current, DependencyField::Declaration)),
      };
      const auto version = context.SourceVersion(*owner.AsObject(), declaration);
      if (!version) {
        std::unreachable();
      }
      Store(heap, *current, DependencyField::Version, EncodeCounter(version->version));
      previous = current;
    }
    current = next.AsObjectOrNull();
  }
  if (removed_active_edge) {
    context.graph()->Reconcile();
  }
}

bool HasCurrentCache(const ReactiveContext& context, const HeapObject& cell) noexcept {
  return !Read(cell, CellField::Status).IsNull() &&
         DecodeCounter(Read(cell, CellField::ValidationEpoch)) == context.validation_epoch();
}

void ConsumeDependency(ReactiveContext& context, ValidationFrame& frame) noexcept {
  context.RecordDependencyCheck();
  const auto& record = *frame.dependency;
  const auto owner = Read(record, DependencyField::Owner);
  const DeclarationId declaration{
      .value = DecodeCounter(Read(record, DependencyField::Declaration)),
  };
  const auto version = context.SourceVersion(*owner.AsObject(), declaration);
  if (!version) {
    std::unreachable();
  }
  frame.needs_evaluation =
      frame.needs_evaluation ||
      version->version != DecodeCounter(Read(record, DependencyField::Version));
  frame.dependency = Read(record, DependencyField::Next).AsObjectOrNull();
  frame.resume_dependency = false;
}

std::expected<Value, ExecutionStatus> EvaluateComputed(NativeExecution& execution,
                                                       HeapObject& cell) {
  auto& isolate = execution.isolate();
  auto& heap = isolate.heap();
  auto& context = isolate.reactivity();
  const auto old_status = Read(cell, CellField::Status);
  const auto old_epoch = Read(cell, CellField::Epoch);
  const auto epoch = old_epoch.IsNull() ? 1U : DecodeCounter(old_epoch) + 1;
  Store(heap, cell, CellField::Epoch, EncodeCounter(epoch));
  auto result = [&] {
    const ReactiveComputationScope collecting(context, cell);
    context.RecordComputation();
    const auto value = InvokeNativeCallable(execution, Read(cell, CellField::Function));
    if (value && !value->IsNull() && context.graph() != nullptr &&
        ReactiveGraph::ObservesList(cell)) {
      const RootRange retained(heap, &*value, 1, std::nullopt);
      auto* list = value->AsObjectOrNull();
      if (list == nullptr) {
        return std::expected<Value, ExecutionStatus>(std::unexpected(ExecutionStatus::TypeError));
      }
      const auto observed = ReactiveList::Observe(isolate, *list);
      if (!observed) {
        return std::expected<Value, ExecutionStatus>(std::unexpected(observed.error()));
      }
    }
    return value;
  }();
  auto status = result ? ExecutionStatus::Returned : result.error();
  if (status == ExecutionStatus::OutOfMemory || status == ExecutionStatus::ExecutionStopped ||
      status == ExecutionStatus::ExecutionTimedOut) {
    Store(heap, cell, CellField::Status, Value::Null());
    return std::unexpected(status);
  }
  const auto evaluated_value = result ? *result : Value::Null();
  const RootRange evaluated_root(heap, &evaluated_value, 1, std::nullopt);
  if (auto* graph = context.graph()) {
    const auto prepared = graph->PrepareDependencies(cell, status);
    if (!prepared) {
      // 新通知边准备失败时保留旧订阅及缓存载荷，下次读取必须重新执行收集。
      Store(heap, cell, CellField::Status, Value::Null());
      std::ignore = execution.TakeException();
      return std::unexpected(prepared.error());
    }
  }
  FinishDependencies(isolate, cell, status);
  Value error;
  if (!result) {
    if (!execution.HasException()) {
      status = execution.HandleFailure(status);
    }
    error = execution.TakeException();
  }
  const auto previous = status == ExecutionStatus::Returned ? Read(cell, CellField::Value)
                                                            : Read(cell, CellField::Failure);
  const auto value = result ? *result : error;
  const bool changed = old_status.IsNull() ||
                       old_status.AsInteger() != static_cast<std::int64_t>(status) ||
                       !IsSameReactiveValue(previous, value);
  Store(heap, cell, CellField::Value, result ? *result : Value::Null());
  Store(heap, cell, CellField::Failure, error);
  Store(heap, cell, CellField::Status, Value::Integer(static_cast<std::int64_t>(status)));
  if (changed) {
    context.ComputedChanged(cell);
  }
  Store(heap, cell, CellField::ValidationEpoch, EncodeCounter(context.validation_epoch()));
  return CachedResult(execution, cell);
}

std::expected<void, ExecutionStatus> RefreshDependency(ReactiveContext& context,
                                                       ValidationFrame& frame,
                                                       ValidationStack& stack) {
  const auto& dependency = *frame.dependency;
  const auto kind =
      static_cast<ReactiveDependencyKind>(Read(dependency, DependencyField::Kind).AsInteger());
  if (!frame.resume_dependency && kind == ReactiveDependencyKind::Computed) {
    auto& upstream = *Read(dependency, DependencyField::Owner).AsObject();
    if (!IsComputing(upstream) && !HasCurrentCache(context, upstream)) {
      frame.resume_dependency = true;
      return stack.Push(upstream);
    }
  }
  ConsumeDependency(context, frame);
  return {};
}

std::expected<void, ExecutionStatus> CompleteValidationFrame(NativeExecution& execution,
                                                             ValidationFrame& frame) {
  auto& isolate = execution.isolate();
  auto& heap = isolate.heap();
  auto& context = isolate.reactivity();
  if (frame.needs_evaluation) {
    const auto evaluated = EvaluateComputed(execution, *frame.cell);
    if (!evaluated) {
      if (evaluated.error() == ExecutionStatus::OutOfMemory ||
          evaluated.error() == ExecutionStatus::ExecutionStopped ||
          evaluated.error() == ExecutionStatus::ExecutionTimedOut) {
        return std::unexpected(evaluated.error());
      }
      // 校验上游失败不执行外层副作用；计算体真正读取时再传播缓存的原始异常。
      std::ignore = execution.TakeException();
    }
  } else {
    Store(heap, *frame.cell, CellField::ValidationEpoch, EncodeCounter(context.validation_epoch()));
  }
  return {};
}

std::expected<Value, ExecutionStatus> RefreshComputed(NativeExecution& execution,
                                                      HeapObject& cell) {
  auto& isolate = execution.isolate();
  auto& heap = isolate.heap();
  auto& context = isolate.reactivity();
  if (IsComputing(cell)) {
    const auto status = Read(cell, CellField::Status);
    const auto evaluating = Read(cell, CellField::Evaluating);
    if (!status.IsNull() &&
        status.AsInteger() != static_cast<std::int64_t>(ExecutionStatus::Returned) &&
        (!evaluating.IsBoolean() || !evaluating.AsBoolean())) {
      // 失败读集可以形成环；版本校验期间沿用已发布失败，只有真实求值重入才新建循环异常。
      return CachedResult(execution, cell);
    }
    return std::unexpected(execution.HandleFailure(ExecutionStatus::ReactiveCycle));
  }
  if (HasCurrentCache(context, cell)) {
    return CachedResult(execution, cell);
  }
  ValidationStack stack(heap);
  const auto pushed = stack.Push(cell);
  if (!pushed) {
    return std::unexpected(pushed.error());
  }
  while (!stack.IsEmpty()) {
    const auto control = isolate.native_control().Poll();
    if (control != ExecutionStatus::Returned) {
      return std::unexpected(control);
    }
    auto& frame = stack.back();
    if (frame.dependency != nullptr) {
      const auto refreshed = RefreshDependency(context, frame, stack);
      if (!refreshed) {
        return std::unexpected(refreshed.error());
      }
      continue;
    }
    const auto completed = CompleteValidationFrame(execution, frame);
    if (!completed) {
      return std::unexpected(completed.error());
    }
    stack.Pop();
  }
  return CachedResult(execution, cell);
}

}  // namespace

const ClassLayout& ReactiveContext::dependency_record_layout() {
  if (dependency_record_layout_ == nullptr) {
    constexpr std::array references{
        static_cast<std::uint32_t>(DependencyField::Owner),
        static_cast<std::uint32_t>(DependencyField::Next),
    };
    dependency_record_layout_ =
        isolate_->CreateClassLayout(static_cast<std::uint32_t>(DependencyField::Count), references);
  }
  return *dependency_record_layout_;
}

const CollectionLayout& ReactiveContext::dependency_map_layout() {
  if (dependency_map_layout_ == nullptr) {
    dependency_map_layout_ = isolate_->CreateCollectionLayout({
        .keys = {.element = {.kind = ValueKind::Integer}},
        .values = ArrayLayout{.element = {.category = TypeConstraint::Category::Dynamic}},
    });
  }
  return *dependency_map_layout_;
}

const ClassLayout& ReactiveContext::computation_layout() {
  if (computation_layout_ == nullptr) {
    constexpr std::array references{
        static_cast<std::uint32_t>(CellField::Function),
        static_cast<std::uint32_t>(CellField::Value),
        static_cast<std::uint32_t>(CellField::Failure),
        static_cast<std::uint32_t>(CellField::Dependencies),
        static_cast<std::uint32_t>(CellField::DependencyHead),
    };
    computation_layout_ = isolate_->CreateClassLayout(kComputedStorageFieldCount, references);
  }
  return *computation_layout_;
}

std::expected<void, ExecutionStatus> RecordReactiveRead(Isolate& isolate,
                                                        HeapObject& source,
                                                        DeclarationId declaration,
                                                        ReactiveVersion stamp,
                                                        ReactiveDependencyKind kind) {
  auto& context = isolate.reactivity();
  auto* collector = context.collector();
  if (collector == nullptr) {
    return {};
  }
  auto& heap = isolate.heap();
  auto map = Read(*collector, CellField::Dependencies);
  if (map.IsNull()) {
    auto* allocated = heap.AllocateCollection(context.dependency_map_layout());
    if (allocated == nullptr) {
      return std::unexpected(ExecutionStatus::OutOfMemory);
    }
    map = Value::Object(allocated);
    Store(heap, *collector, CellField::Dependencies, map);
  }
  const auto key = EncodeCounter(stamp.identity);
  const auto existing = Heap::LoadMapValue(*map.AsObject(), key);
  if (!existing.IsNull()) {
    auto& record = *existing.AsObject();
    Store(heap, record, DependencyField::Seen, Read(*collector, CellField::Epoch));
    return {};
  }
  const std::array fields{
      Value::Object(&source),
      EncodeCounter(declaration.value),
      key,
      EncodeCounter(stamp.version),
      Value::Integer(static_cast<std::int64_t>(kind)),
      Read(*collector, CellField::Epoch),
      Value::Boolean(false),
      Value::Null(),
      Read(*collector, CellField::DependencyHead),
  };
  auto* object = heap.AllocateInstance(context.dependency_record_layout(), fields);
  if (object == nullptr) {
    return std::unexpected(ExecutionStatus::OutOfMemory);
  }
  const auto record = Value::Object(object);
  const RootRange root(heap, &record, 1, std::nullopt);
  const auto inserted = heap.StoreMapValue(*map.AsObject(), key, record);
  if (!inserted) {
    return std::unexpected(inserted.error());
  }
  Store(heap, *collector, CellField::DependencyHead, record);
  return {};
}

std::expected<Value, ExecutionStatus> ReadComputed(NativeExecution& execution, HeapObject& cell) {
  auto& isolate = execution.isolate();
  auto& context = isolate.reactivity();
  const auto owner = Value::Object(&cell);
  const RootRange root(isolate.heap(), &owner, 1, std::nullopt);
  const auto source = context.ObserveSource(cell, {});
  if (!source) {
    return std::unexpected(source.error());
  }
  const auto observed =
      RecordReactiveRead(isolate, cell, {}, *source, ReactiveDependencyKind::Computed);
  if (!observed) {
    return std::unexpected(observed.error());
  }
  const auto result = RefreshComputed(execution, cell);
  // 子缓存刷新后消费其结果版本，不能把读取前的版本留给外层计算。
  const auto version = context.SourceVersion(cell, {});
  if (!version) {
    std::unreachable();
  }
  const auto refreshed =
      RecordReactiveRead(isolate, cell, {}, *version, ReactiveDependencyKind::Computed);
  if (!refreshed) {
    return std::unexpected(refreshed.error());
  }
  return result;
}

}  // namespace vela::runtime
