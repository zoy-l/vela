#include "runtime/reactivity/native_computed.h"

// 按需脏检查与有序依赖复用改编自 alien-signals 3.2.1；见 ALIEN_SIGNALS_LICENSE。

#include <array>
#include <cstddef>
#include <cstdint>
#include <expected>
#include <limits>
#include <memory>
#include <optional>
#include <span>
#include <utility>

#include <absl/cleanup/cleanup.h>

#include "base/declaration.h"
#include "base/execution_status.h"
#include "base/reactivity.h"
#include "runtime/heap/heap.h"
#include "runtime/isolate/isolate.h"
#include "runtime/native/native_abi.h"
#include "runtime/native/native_call.h"
#include "runtime/native/native_control.h"
#include "runtime/reactivity/context.h"
#include "runtime/reactivity/dependency_storage.h"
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
using reactive_internal::ComputationSource;
using reactive_internal::DecodeCounter;
using reactive_internal::DecodePointer;
using reactive_internal::Dependency;
using reactive_internal::DependencyStorage;
using reactive_internal::EncodeCounter;
using reactive_internal::EncodePointer;
using reactive_internal::Read;
using reactive_internal::Store;

bool IsComputing(const HeapObject& cell) noexcept {
  const auto value = Read(cell, CellField::Computing);
  return value.IsBoolean() && value.AsBoolean();
}

bool IsEvaluationRequired(const HeapObject& cell) noexcept {
  if (Read(cell, CellField::Status).IsNull()) {
    return true;
  }
  const auto* observer = DecodePointer<ReactiveObserver>(Read(cell, CellField::Observer));
  return observer != nullptr && observer->invalidation == ReactiveInvalidation::Dirty;
}

bool IsUncacheableFailure(ExecutionStatus status) noexcept {
  return status == ExecutionStatus::OutOfMemory || status == ExecutionStatus::ExecutionStopped ||
         status == ExecutionStatus::ExecutionTimedOut;
}

constexpr std::size_t kInlineValidationFrames = 16;
enum class ValidationPurpose : std::uint8_t { Cache, Failure };

struct ValidationFrame final {
  HeapObject* cell = nullptr;
  HeapObject* dependency = nullptr;
  bool needs_evaluation = false;
  bool resume_dependency = false;
  bool settling_failure = false;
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

  [[nodiscard]] std::expected<void, ExecutionStatus> Push(
      HeapObject& cell,
      ValidationPurpose purpose = ValidationPurpose::Cache) noexcept {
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
    const bool settling = purpose == ValidationPurpose::Failure;
    const bool evaluate = !settling && IsEvaluationRequired(cell);
    std::construct_at(destination,
                      ValidationFrame{
                          .cell = &cell,
                          .dependency = evaluate ? nullptr
                                                 : DecodePointer<HeapObject>(
                                                       Read(cell, CellField::DependencyHead)),
                          .needs_evaluation = evaluate,
                          .settling_failure = settling,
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

// 显式区分计算所有者与其记录；均为非空借用，记录由该计算的身份索引保活。
struct DependencyPosition final {
  HeapObject* computation;
  HeapObject* record;
};

void UnlinkDependencyRecord(Heap& heap, DependencyPosition position) noexcept {
  auto& cell = *position.computation;
  const auto& dependency = Dependency(*position.record);
  auto* previous = dependency.previous;
  auto* next = dependency.next;
  if (previous == nullptr) {
    Store(heap, cell, CellField::DependencyHead, EncodePointer(next));
  } else {
    Dependency(*previous).next = next;
  }
  if (next != nullptr) {
    Dependency(*next).previous = previous;
  }
}

void InsertDependencyAfterCursor(Heap& heap, DependencyPosition position) noexcept {
  auto& cell = *position.computation;
  auto& record = *position.record;
  auto& dependency = Dependency(record);
  auto* previous = DecodePointer<HeapObject>(Read(cell, CellField::DependencyCursor));
  auto* next = previous == nullptr
                   ? DecodePointer<HeapObject>(Read(cell, CellField::DependencyHead))
                   : Dependency(*previous).next;
  const auto value = EncodePointer(&record);
  dependency.previous = previous;
  dependency.next = next;
  if (next != nullptr) {
    Dependency(*next).previous = &record;
  }
  if (previous == nullptr) {
    Store(heap, cell, CellField::DependencyHead, value);
  } else {
    Dependency(*previous).next = &record;
  }
  Store(heap, cell, CellField::DependencyCursor, value);
}

void QueueDependencyPreparation(DependencyPosition position) noexcept {
  auto& record = *position.record;
  auto& dependency = Dependency(record);
  if (dependency.active_edge != nullptr) {
    return;
  }
  auto* observer =
      DecodePointer<ReactiveObserver>(Read(*position.computation, CellField::Observer));
  if (observer != nullptr) {
    dependency.pending_next = observer->pending_dependencies;
    observer->pending_dependencies = &record;
  }
}

[[clang::always_inline]] void TouchDependencyRecord(HeapObject& cell,
                                                    HeapObject& record,
                                                    std::uint64_t version) noexcept {
  auto& dependency = Dependency(record);
  const auto epoch = DecodeCounter(Read(cell, CellField::Epoch));
  const auto seen = DependencyStorage::Seen(record);
  if (seen != epoch) {
    if (!DependencyStorage::IsSuccessful(record)) {
      const auto successful = Read(cell, CellField::SuccessfulEpoch);
      if (!successful.IsNull() && seen == DecodeCounter(successful)) {
        DependencyStorage::MarkSuccessful(record);
      }
    }
    DependencyStorage::SetSeen(record, epoch);
    QueueDependencyPreparation({.computation = &cell, .record = &record});
  }
  dependency.version = version;
}

void FinishDependencies(Isolate& isolate, HeapObject& cell, ExecutionStatus status) noexcept {
  auto& heap = isolate.heap();
  auto& context = isolate.reactivity();
  auto* cursor = DecodePointer<HeapObject>(Read(cell, CellField::DependencyCursor));
  const auto map = Read(cell, CellField::Dependencies);
  auto* current = cursor == nullptr
                      ? DecodePointer<HeapObject>(Read(cell, CellField::DependencyHead))
                      : Dependency(*cursor).next;
  bool removed_active_edge = false;
  // 当前读集是游标之前的有序前缀；成功只裁剪旧后缀，失败额外保留上次成功读集。
  while (current != nullptr) {
    auto& dependency = Dependency(*current);
    auto* next = dependency.next;
    if (status == ExecutionStatus::Returned ||
        !reactive_internal::IsSuccessfulDependency(Read(cell, CellField::SuccessfulEpoch),
                                                   *current)) {
      if (auto* graph = context.graph(); graph != nullptr && dependency.active_edge != nullptr) {
        removed_active_edge = true;
        graph->ForgetDependency(*current);
      }
      UnlinkDependencyRecord(heap, {.computation = &cell, .record = current});
      dependency.previous = nullptr;
      dependency.next = nullptr;
      std::ignore = Heap::RemoveCollection(
          *map.AsObject(), EncodeCounter(DependencyStorage::Source(*current).stamp.identity));
    }
    current = next;
  }
  if (status == ExecutionStatus::Returned) {
    Store(heap, cell, CellField::SuccessfulEpoch, Read(cell, CellField::Epoch));
  }
  if (removed_active_edge) {
    context.graph()->Reconcile();
  }
}

bool HasCurrentCache(const ReactiveContext& context,
                     const HeapObject& cell,
                     Value status) noexcept {
  if (status.IsNull()) {
    return false;
  }
  if (const auto* observer = DecodePointer<ReactiveObserver>(Read(cell, CellField::Observer))) {
    // 活跃节点由反向图精确失效；休眠缓存没有反向边，仍按源版本校验。
    return observer->invalidation == ReactiveInvalidation::Clean;
  }
  return DecodeCounter(Read(cell, CellField::ValidationEpoch)) == context.validation_epoch();
}

void CompleteCacheValidation(Isolate& isolate, HeapObject& cell) noexcept {
  Store(isolate.heap(), cell, CellField::ValidationEpoch,
        EncodeCounter(isolate.reactivity().validation_epoch()));
  if (auto* observer = DecodePointer<ReactiveObserver>(Read(cell, CellField::Observer))) {
    observer->invalidation = ReactiveInvalidation::Clean;
  }
}

void ConsumeDependency(Isolate& isolate, ValidationFrame& frame) noexcept {
  auto& context = isolate.reactivity();
  context.RecordDependencyCheck();
  auto& dependency = Dependency(*frame.dependency);
  auto& owner = *dependency.owner;
  const auto version = DependencyStorage::Kind(*frame.dependency) == ReactiveDependencyKind::List
                           ? ReactiveList::Version(owner)
                           : DependencyStorage::Source(*frame.dependency).stamp.version;
  if (frame.settling_failure) {
    dependency.version = version;
  } else if (version != dependency.version) {
    frame.needs_evaluation = true;
    frame.dependency = nullptr;
    frame.resume_dependency = false;
    return;
  }
  frame.dependency = dependency.next;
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
  Store(heap, cell, CellField::DependencyCursor, Value::Null());
  if (auto* observer = DecodePointer<ReactiveObserver>(Read(cell, CellField::Observer))) {
    observer->pending_dependencies = nullptr;
  }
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
  if (IsUncacheableFailure(status)) {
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
  return CachedResult(execution, cell);
}

std::expected<void, ExecutionStatus> RefreshDependency(Isolate& isolate,
                                                       ValidationFrame& frame,
                                                       ValidationStack& stack) {
  auto& context = isolate.reactivity();
  const auto* observer = DecodePointer<ReactiveObserver>(Read(*frame.cell, CellField::Observer));
  if (!frame.settling_failure && observer != nullptr &&
      observer->invalidation == ReactiveInvalidation::Dirty) {
    frame.needs_evaluation = true;
    frame.dependency = nullptr;
    frame.resume_dependency = false;
    return {};
  }
  const auto& dependency = Dependency(*frame.dependency);
  if (!frame.resume_dependency &&
      DependencyStorage::Kind(*frame.dependency) == ReactiveDependencyKind::Computed) {
    auto& upstream = *dependency.owner;
    if (!IsComputing(upstream) &&
        !HasCurrentCache(context, upstream, Read(upstream, CellField::Status))) {
      frame.resume_dependency = true;
      return stack.Push(upstream);
    }
  }
  ConsumeDependency(isolate, frame);
  return {};
}

enum class ValidationProgress : std::uint8_t { Continue, Complete };

std::expected<ValidationProgress, ExecutionStatus> CompleteValidationFrame(
    NativeExecution& execution,
    ValidationFrame& frame) {
  auto& isolate = execution.isolate();
  if (frame.needs_evaluation) {
    const auto evaluated = EvaluateComputed(execution, *frame.cell);
    if (!evaluated) {
      if (IsUncacheableFailure(evaluated.error())) {
        return std::unexpected(evaluated.error());
      }
      // 校验上游失败不执行外层副作用；计算体真正读取时再传播缓存的原始异常。
      std::ignore = execution.TakeException();
      // 失败读集保留旧成功输入。先迭代清理这些输入的待定状态，才能安全复用失败缓存。
      frame.settling_failure = true;
      frame.needs_evaluation = false;
      frame.resume_dependency = false;
      frame.dependency = DecodePointer<HeapObject>(Read(*frame.cell, CellField::DependencyHead));
      return ValidationProgress::Continue;
    }
  }
  CompleteCacheValidation(isolate, *frame.cell);
  return ValidationProgress::Complete;
}

// 校验栈单独分帧，不能内联进每层 getter；直接求值不应携带 16 帧的校验缓冲。
[[clang::noinline]] std::expected<Value, ExecutionStatus>
ValidateComputed(NativeExecution& execution, HeapObject& cell, ValidationPurpose purpose) {
  auto& isolate = execution.isolate();
  ValidationStack stack(isolate.heap());
  const auto pushed = stack.Push(cell, purpose);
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
      const auto refreshed = RefreshDependency(isolate, frame, stack);
      if (!refreshed) {
        return std::unexpected(refreshed.error());
      }
      continue;
    }
    const auto completed = CompleteValidationFrame(execution, frame);
    if (!completed) {
      return std::unexpected(completed.error());
    }
    if (*completed == ValidationProgress::Complete) {
      stack.Pop();
    }
  }
  return CachedResult(execution, cell);
}

std::expected<Value, ExecutionStatus> EvaluateDirectComputed(NativeExecution& execution,
                                                             HeapObject& cell) {
  auto& isolate = execution.isolate();
  const auto control = isolate.native_control().Poll();
  if (control != ExecutionStatus::Returned) {
    return std::unexpected(control);
  }
  auto& heap = isolate.heap();
  Store(heap, cell, CellField::Computing, Value::Boolean(true));
  const absl::Cleanup computing = [&] {
    Store(heap, cell, CellField::Computing, Value::Boolean(false));
  };
  const auto result = EvaluateComputed(execution, cell);
  if (!result) {
    if (IsUncacheableFailure(result.error())) {
      return result;
    }
    std::ignore = execution.TakeException();
    return ValidateComputed(execution, cell, ValidationPurpose::Failure);
  }
  CompleteCacheValidation(isolate, cell);
  return result;
}

[[clang::noinline]] std::expected<Value, ExecutionStatus> RefreshComputed(
    NativeExecution& execution,
    HeapObject& cell) {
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
  if (HasCurrentCache(execution.isolate().reactivity(), cell, Read(cell, CellField::Status))) {
    return CachedResult(execution, cell);
  }
  return IsEvaluationRequired(cell) ? EvaluateDirectComputed(execution, cell)
                                    : ValidateComputed(execution, cell, ValidationPurpose::Cache);
}

}  // namespace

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
    };
    computation_layout_ = isolate_->CreateClassLayout(kComputedStorageFieldCount, references);
  }
  return *computation_layout_;
}

namespace {

// 顺序依赖只借用已保活记录，不分配或执行用户代码；缓存命中可以直接复用此路径。
template <class Matches>
[[clang::always_inline]] HeapObject* FindOrderedDependency(Heap& heap,
                                                           HeapObject& collector,
                                                           const Matches& matches) noexcept {
  auto* cursor = DecodePointer<HeapObject>(Read(collector, CellField::DependencyCursor));
  if (cursor != nullptr) {
    auto& previous = *cursor;
    if (matches(previous)) {
      return &previous;
    }
  }
  auto* next = cursor == nullptr
                   ? DecodePointer<HeapObject>(Read(collector, CellField::DependencyHead))
                   : Dependency(*cursor).next;
  if (next != nullptr && matches(*next)) {
    // 身份索引已保活记录，游标只借用地址，不重复发布同一条 GC 边。
    Store(heap, collector, CellField::DependencyCursor, EncodePointer(next));
    return next;
  }
  return nullptr;
}

[[clang::always_inline]] HeapObject* RecordOrderedRead(Heap& heap,
                                                       HeapObject& collector,
                                                       const ReactiveSourceRecord& source,
                                                       std::uint64_t version) noexcept {
  auto* record = FindOrderedDependency(heap, collector, [&](const auto& dependency_record) {
    // 记录保活源 owner，源记录在此寿命内地址不变；顺序复用无需再复制或读取身份计数。
    return &DependencyStorage::Source(dependency_record) == &source;
  });
  if (record != nullptr) {
    TouchDependencyRecord(collector, *record, version);
  }
  return record;
}

// 新建或重排才需要身份索引和分配暂存区；顺序读取不为这些冷路径保留物理栈帧。
[[clang::noinline]] std::expected<HeapObject*, ExecutionStatus> RecordUnorderedRead(
    Isolate& isolate,
    HeapObject& owner,
    ReactiveSourceRecord& source,
    std::uint64_t version,
    ReactiveDependencyKind kind) {
  auto& context = isolate.reactivity();
  auto* collector = context.collector();
  auto& heap = isolate.heap();
  const auto key = EncodeCounter(source.stamp.identity);
  auto map = Read(*collector, CellField::Dependencies);
  if (map.IsNull()) {
    auto* allocated = heap.AllocateCollection(context.dependency_map_layout());
    if (allocated == nullptr) {
      return std::unexpected(ExecutionStatus::OutOfMemory);
    }
    map = Value::Object(allocated);
    Store(heap, *collector, CellField::Dependencies, map);
  }
  const auto existing = Heap::LoadMapValue(*map.AsObject(), key);
  if (!existing.IsNull()) {
    auto& record = *existing.AsObject();
    if (DependencyStorage::Seen(record) != DecodeCounter(Read(*collector, CellField::Epoch))) {
      const DependencyPosition position{.computation = collector, .record = &record};
      UnlinkDependencyRecord(heap, position);
      InsertDependencyAfterCursor(heap, position);
    }
    TouchDependencyRecord(*collector, record, version);
    return &record;
  }
  auto* object = heap.AllocateReactiveDependency(owner, source, version, kind,
                                                 DecodeCounter(Read(*collector, CellField::Epoch)));
  if (object == nullptr) {
    return std::unexpected(ExecutionStatus::OutOfMemory);
  }
  const auto record = Value::Object(object);
  const RootRange root(heap, &record, 1, std::nullopt);
  const auto inserted = heap.StoreMapValue(*map.AsObject(), key, record);
  if (!inserted) {
    return std::unexpected(inserted.error());
  }
  const DependencyPosition position{.computation = collector, .record = object};
  InsertDependencyAfterCursor(heap, position);
  QueueDependencyPreparation(position);
  return object;
}

}  // namespace

std::expected<HeapObject*, ExecutionStatus> RecordReactiveRead(Isolate& isolate,
                                                               HeapObject& owner,
                                                               ReactiveSourceRecord& source,
                                                               ReactiveDependencyKind kind) {
  auto& context = isolate.reactivity();
  auto* collector = context.collector();
  if (collector == nullptr) {
    return nullptr;
  }
  const auto version =
      kind == ReactiveDependencyKind::List ? ReactiveList::Version(owner) : source.stamp.version;
  if (auto* ordered = RecordOrderedRead(isolate.heap(), *collector, source, version)) {
    return ordered;
  }
  return RecordUnorderedRead(isolate, owner, source, version, kind);
}

std::expected<void, ExecutionStatus> RecordReactiveSignalRead(Isolate& isolate,
                                                              HeapObject& owner,
                                                              DeclarationId declaration) {
  auto& context = isolate.reactivity();
  auto* collector = context.collector();
  if (collector == nullptr) {
    return {};
  }
  if (auto* record = FindOrderedDependency(isolate.heap(), *collector, [&](const auto& record) {
        return Dependency(record).owner == &owner &&
               DependencyStorage::Source(record).declaration == declaration;
      })) {
    TouchDependencyRecord(*collector, *record, DependencyStorage::Source(*record).stamp.version);
    return {};
  }
  const auto source = context.ObserveSource(owner, declaration);
  if (!source) {
    return std::unexpected(source.error());
  }
  const auto recorded = RecordUnorderedRead(isolate, owner, **source, (*source)->stamp.version,
                                            ReactiveDependencyKind::Signal);
  return recorded ? std::expected<void, ExecutionStatus>{} : std::unexpected(recorded.error());
}

std::expected<Value, ExecutionStatus> ReadComputed(NativeExecution& execution, HeapObject& cell) {
  auto& isolate = execution.isolate();
  auto& context = isolate.reactivity();
  const auto status = Read(cell, CellField::Status);
  if (status.IsInteger() &&
      status.AsInteger() == static_cast<std::int64_t>(ExecutionStatus::Returned) &&
      HasCurrentCache(context, cell, status) && !IsComputing(cell)) {
    auto* collector = context.collector();
    if (collector == nullptr) {
      return Read(cell, CellField::Value);
    }
    const auto& source = ComputationSource(cell);
    if (RecordOrderedRead(isolate.heap(), *collector, source, source.stamp.version) != nullptr) {
      return Read(cell, CellField::Value);
    }
  }
  const auto owner = Value::Object(&cell);
  const RootRange root(isolate.heap(), &owner, 1, std::nullopt);
  // 已发布缓存必已登记源身份；外部读取不收集依赖，无需重查身份索引。
  if (context.collector() == nullptr && !Read(cell, CellField::Status).IsNull()) {
    return RefreshComputed(execution, cell);
  }
  const auto source = context.ObserveComputationSource(cell);
  if (!source) {
    return std::unexpected(source.error());
  }
  const auto observed =
      RecordReactiveRead(isolate, cell, **source, ReactiveDependencyKind::Computed);
  if (!observed) {
    return std::unexpected(observed.error());
  }
  const auto result = RefreshComputed(execution, cell);
  if (*observed == nullptr) {
    return result;
  }
  // 子缓存刷新后消费其结果版本，不能把读取前的版本留给外层计算。
  const auto version = (*source)->stamp.version;
  // 外层收集在整个同步刷新期间保活记录；同一次读取不再次搜索、触碰游标或准备边。
  Dependency(**observed).version = version;
  return result;
}

}  // namespace vela::runtime
