#include "runtime/reactivity/native_computed.h"

// 按需脏检查与有序依赖复用改编自 alien-signals 3.2.1；见 ALIEN_SIGNALS_LICENSE。

#include <algorithm>
#include <array>
#include <atomic>
#include <bit>
#include <cstddef>
#include <cstdint>
#include <expected>
#include <limits>
#include <memory>
#include <optional>
#include <span>
#include <type_traits>
#include <utility>

#include <absl/cleanup/cleanup.h>

#include "base/declaration.h"
#include "base/execution_limits.h"
#include "base/execution_status.h"
#include "base/reactivity.h"
#include "runtime/heap/array_storage.h"
#include "runtime/heap/element_storage.h"
#include "runtime/heap/heap.h"
#include "runtime/heap/native_buffer.h"
#include "runtime/heap/native_stack_roots.h"
#include "runtime/isolate/isolate.h"
#include "runtime/native/native_abi.h"
#include "runtime/native/native_call.h"
#include "runtime/native/native_control.h"
#include "runtime/native/native_image.h"
#include "runtime/native/native_stack.h"
#include "runtime/reactivity/binding_storage.h"
#include "runtime/reactivity/context.h"
#include "runtime/reactivity/dependency_storage.h"
#include "runtime/reactivity/graph.h"
#include "runtime/reactivity/list.h"
#include "runtime/reactivity/sources.h"
#include "runtime/reactivity/storage.h"
#include "runtime/value/object.h"
#include "runtime/value/value.h"
#include "runtime/value/value_operations.h"

namespace vela::runtime {

ReactiveComputationScope::ReactiveComputationScope(ReactiveContext& context,
                                                   HeapObject& owner) noexcept
    : context_(&context),
      owner_(&owner),
      collection_(ReactiveReadScope::Collect(context)),
      collector_(context, &owner) {
  const auto state = reactive_internal::ReadComputedState(owner);
  if (state.has_cache() && !state.has_successful_cache()) {
    reactive_internal::SetComputedFlag(context_->isolate_->heap(), owner,
                                       ComputedState::Flag::Evaluating);
  } else {
    owner_ = nullptr;
  }
}

ReactiveComputationScope::~ReactiveComputationScope() {
  if (owner_ != nullptr) {
    reactive_internal::ClearComputedFlag(context_->isolate_->heap(), *owner_,
                                         ComputedState::Flag::Evaluating);
  }
}

ReactiveReadScope ReactiveReadScope::Collect(ReactiveContext& context) noexcept {
  return {context, ReactivePhase::Collection};
}

ReactiveReadScope ReactiveReadScope::Commit(ReactiveContext& context) noexcept {
  return {context, ReactivePhase::BindingCommit};
}

ReactiveReadScope::ReactiveReadScope(ReactiveContext& context, ReactivePhase phase) noexcept
    : context_(&context), previous_(std::exchange(context.phase_, phase)) {
  if (previous_ == ReactivePhase::Execution) {
    ++context_->isolate_->native_control().state().reactive_scopes;
  }
}

ReactiveReadScope::~ReactiveReadScope() {
  context_->phase_ = previous_;
  if (previous_ == ReactivePhase::Execution) {
    --context_->isolate_->native_control().state().reactive_scopes;
  }
}

extern "C" std::uint8_t vela_native_v1_call_transient_computed(NativeExecution* execution,
                                                               const void* fields,
                                                               BorrowedComputedEntry getter,
                                                               std::uint64_t depth,
                                                               double* result) {
  // 编译器仅在没有外层响应式作用域时选择此调用；字段由调用者帧保活。
  auto& context = execution->isolate().reactivity();
  const auto read = ReactiveReadScope::Collect(context);
  context.RecordComputation();
  return getter(execution, fields, depth, result);
}

namespace {

using CellField = ComputedStorageField;
constexpr std::size_t kUnindexedDependencies = 3;
using reactive_internal::CacheComputedStatus;
using reactive_internal::ClearComputedCache;
using reactive_internal::ClearComputedFlag;
using reactive_internal::ComputationObserver;
using reactive_internal::DecodeCounter;
using reactive_internal::DecodePointer;
using reactive_internal::DependencyCursor;
using reactive_internal::DependencyEpochTracking;
using reactive_internal::DependencyHead;
using reactive_internal::EncodeCounter;
using reactive_internal::EncodePointer;
using reactive_internal::Read;
using reactive_internal::ReadComputedState;
using reactive_internal::ReadDependencyCursor;
using reactive_internal::SetComputedFlag;
using reactive_internal::Store;
using reactive_internal::StoreDependencyCursor;
using reactive_internal::ValidationSegmentHead;

bool IsEvaluationRequired(ComputedState state) noexcept {
  return !state.has_cache() || state.invalidation() == ReactiveInvalidation::Dirty;
}

constexpr std::size_t kInlineValidationFrames = 16;
enum class ValidationWork : std::uint8_t { Compare, Evaluate, SettleFailure };

struct ValidationFrame final {
  HeapObject* cell;
  ReactiveDependency* dependency;
  ValidationWork work;
};

// 活跃帧留在局部变量中；临时栈只保存等待上游完成的父帧。
// 最外层计算的已有前向依赖保活整条路径；增长失败清理所有已登记的 Computing。
class ValidationStack final {
 public:
  explicit ValidationStack(Heap& heap) noexcept
      : inline_(heap, kInlineValidationFrames), heap_(&heap), frames_(inline_.values().data()) {}
  ~ValidationStack() {
    while (!IsEmpty()) {
      ClearComputedFlag(*heap_, *Pop().cell, ComputedState::Flag::Computing);
    }
    if (frames_ != inline_.values().data()) {
      heap_->FreeNative(frames_);
    }
  }
  ValidationStack(const ValidationStack&) = delete;
  ValidationStack& operator=(const ValidationStack&) = delete;
  ValidationStack(ValidationStack&&) = delete;
  ValidationStack& operator=(ValidationStack&&) = delete;

  [[nodiscard]] bool IsEmpty() const noexcept { return size_ == 0; }
  [[nodiscard]] HeapObject* EvaluationConsumer(HeapObject* outer) const noexcept {
    if (IsEmpty()) {
      return outer;
    }
    const auto& parent = std::span(frames_, size_).back();
    // 失败读集清理会更新已消费版本；保留它的通知，不能套用普通拉取的直接确认。
    return parent.work == ValidationWork::SettleFailure ? nullptr : parent.cell;
  }

  [[nodiscard]] std::expected<void, ExecutionStatus> Push(const ValidationFrame& frame) noexcept {
    if (size_ == capacity_) {
      const auto grown = Grow();
      if (grown != ExecutionStatus::Returned) {
        return std::unexpected(grown);
      }
    }
    auto* destination = std::span(frames_, capacity_).subspan(size_).data();
    std::construct_at(destination, frame);
    ++size_;
    return {};
  }

  [[nodiscard]] ValidationFrame Pop() noexcept {
    const auto frame = std::span(frames_, size_).back();
    --size_;
    return frame;
  }

 private:
  [[clang::noinline]] ExecutionStatus Grow() noexcept {
    if (capacity_ > std::numeric_limits<std::size_t>::max() / sizeof(ValidationFrame) / 2) {
      return ExecutionStatus::OutOfMemory;
    }
    const auto capacity = capacity_ * 2;
    auto* allocated =
        static_cast<ValidationFrame*>(heap_->AllocateNative(capacity * sizeof(ValidationFrame)));
    if (allocated == nullptr) {
      return ExecutionStatus::OutOfMemory;
    }
    std::uninitialized_copy_n(frames_, size_, allocated);
    if (frames_ != inline_.values().data()) {
      heap_->FreeNative(frames_);
    }
    frames_ = allocated;
    capacity_ = capacity;
    return ExecutionStatus::Returned;
  }

  NativeBuffer<ValidationFrame, kInlineValidationFrames> inline_;
  Heap* heap_;
  ValidationFrame* frames_;
  std::size_t capacity_ = kInlineValidationFrames;
  std::size_t size_ = 0;
};

ValidationFrame BeginValidation(Heap& heap, HeapObject& cell, ValidationWork work) noexcept {
  auto state = ReadComputedState(cell);
  if (work == ValidationWork::Compare && IsEvaluationRequired(state)) {
    work = ValidationWork::Evaluate;
  }
  state.SetFlag(ComputedState::Flag::Computing);
  reactive_internal::StoreComputedState(heap, cell, state);
  return {
      .cell = &cell,
      .dependency = work == ValidationWork::Evaluate ? nullptr : DependencyHead(cell),
      .work = work,
  };
}

std::expected<Value, ExecutionStatus> CachedResult(NativeExecution& execution,
                                                   const HeapObject& cell,
                                                   ExecutionStatus status) {
  if (status == ExecutionStatus::Returned) {
    return Read(cell, CellField::Value);
  }
  const auto error = Read(cell, CellField::Failure);
  return std::unexpected(execution.RestoreFailure(status, error));
}

// 显式区分计算所有者与其记录；计算单元拥有内联记录和溢出块。
struct DependencyPosition final {
  HeapObject* computation;
  ReactiveDependency* record;
};

void UnlinkDependencyRecord(Heap& heap, DependencyPosition position) noexcept {
  auto& cell = *position.computation;
  const auto& dependency = *position.record;
  auto* previous = dependency.previous;
  auto* next = dependency.next;
  if (previous == nullptr) {
    Store(heap, cell, CellField::DependencyHead, EncodePointer(next));
  } else {
    previous->next = next;
  }
  if (next != nullptr) {
    next->previous = previous;
  }
}

void InsertDependencyAfterCursor(Heap& heap, DependencyPosition position) noexcept {
  auto& cell = *position.computation;
  auto& record = *position.record;
  const auto cursor = ReadDependencyCursor(cell);
  auto* previous = cursor.record;
  auto* next = previous == nullptr ? DependencyHead(cell) : previous->next;
  const auto value = EncodePointer(&record);
  record.previous = previous;
  record.next = next;
  if (next != nullptr) {
    next->previous = &record;
  }
  if (previous == nullptr) {
    Store(heap, cell, CellField::DependencyHead, value);
  } else {
    previous->next = &record;
  }
  StoreDependencyCursor(heap, cell, {.record = &record, .tracking = cursor.tracking});
}

void QueueDependencyPreparation(DependencyPosition position) noexcept {
  auto& record = *position.record;
  if (record.IsLinked()) {
    return;
  }
  auto* observer = ComputationObserver(*position.computation);
  if (observer != nullptr) {
    record.pending_next = observer->pending_dependencies;
    observer->pending_dependencies = &record;
  }
}

[[clang::always_inline]] void TouchDependencyRecord(HeapObject& cell,
                                                    ReactiveDependency& record,
                                                    std::uint64_t version,
                                                    DependencyEpochTracking tracking) noexcept {
  // 成功记录的归属已永久确认；有序读取只需消费版本。无通知边准备时延后 Seen 写入。
  if (tracking == DependencyEpochTracking::Deferred && record.successful &&
      (record.IsLinked() || ComputationObserver(cell) == nullptr)) {
    record.version = version;
    return;
  }
  const auto epoch = DecodeCounter(Read(cell, CellField::Epoch));
  const auto seen = record.seen;
  if (seen != epoch) {
    if (!record.successful) {
      const auto successful = Read(cell, CellField::SuccessfulEpoch);
      if (!successful.IsNull() && seen == DecodeCounter(successful)) {
        record.successful = true;
      }
    }
    record.seen = epoch;
    QueueDependencyPreparation({.computation = &cell, .record = &record});
  }
  record.version = version;
}

void TrimDependencies(Isolate& isolate,
                      HeapObject& cell,
                      ReactiveDependency* current,
                      ExecutionStatus status) noexcept {
  auto& heap = isolate.heap();
  auto& context = isolate.reactivity();
  auto* index = Read(cell, CellField::DependencyIndex).AsObjectOrNull();
  const auto successful_epoch = Read(cell, CellField::SuccessfulEpoch);
  bool removed_active_edge = false;
  // 当前读集是游标之前的有序前缀；成功只裁剪旧后缀，失败额外保留上次成功读集。
  while (current != nullptr) {
    auto* next = current->next;
    if (status == ExecutionStatus::Returned ||
        !reactive_internal::IsSuccessfulDependency(successful_epoch, *current)) {
      if (auto* graph = context.graph(); graph != nullptr && current->IsLinked()) {
        removed_active_edge = true;
        graph->ForgetDependency(*current);
      }
      UnlinkDependencyRecord(heap, {.computation = &cell, .record = current});
      if (index != nullptr) {
        std::ignore =
            Heap::RemoveCollection(*index, EncodeCounter(current->source->stamp.identity));
      }
      reactive_internal::ReleaseDependency(heap, cell, *current);
    }
    current = next;
  }
  if (index != nullptr && DependencyHead(cell) == nullptr) {
    Store(heap, cell, CellField::DependencyIndex, Value::Null());
  }
  if (removed_active_edge) {
    context.graph()->Reconcile();
  }
}

[[clang::noinline]] std::expected<void, ExecutionStatus> FinishEvaluationDependencies(
    NativeExecution& execution,
    HeapObject& cell,
    ReactiveDependency* suffix,
    ExecutionStatus status,
    const Value& evaluated_value) {
  auto& isolate = execution.isolate();
  auto& heap = isolate.heap();
  std::optional<NativeRootScope> evaluated_root;
  if (status == ExecutionStatus::Returned && evaluated_value.IsReference()) {
    evaluated_root.emplace(heap, std::span(&evaluated_value, 1));
  }
  if (auto* observer = ComputationObserver(cell);
      observer != nullptr && observer->pending_dependencies != nullptr) {
    const auto prepared = isolate.reactivity().graph()->PrepareDependencies(*observer, status);
    if (!prepared) {
      // 新通知边准备失败时保留旧订阅及缓存载荷，下次读取必须重新执行收集。
      ClearComputedCache(heap, cell);
      std::ignore = execution.TakeException();
      return std::unexpected(prepared.error());
    }
  }
  TrimDependencies(isolate, cell, suffix, status);
  return {};
}

bool HasCurrentCache(const ReactiveContext& context,
                     const HeapObject& cell,
                     ComputedState state) noexcept {
  if (!state.has_cache()) {
    return false;
  }
  if (state.invalidation() != ReactiveInvalidation::Dormant) {
    // 活跃节点由反向图精确失效；休眠缓存没有反向边，仍按源版本校验。
    if (state.invalidation() != ReactiveInvalidation::Clean) {
      return false;
    }
    if (state.HasFlag(ComputedState::Flag::ValidationSegment)) {
      const auto& head = *ValidationSegmentHead(cell);
      return head.validation_next == nullptr ||
             !ComputationObserver(cell)->HasPendingValidation(head);
    }
    return true;
  }
  return DecodeCounter(Read(cell, CellField::ValidationData)) == context.validation_epoch();
}

bool CanRunBoundedReactiveRead(const NativeControlState& control, std::uintptr_t limit) noexcept {
  return control.requests->Load(std::memory_order_relaxed) == 0 && limit != 0 &&
         HasNativeStackBudget(limit + kNativeStackReserveBytes);
}

enum class ValidationBoundary : std::uint8_t { KeepComputing, Exit };

void CompleteCacheValidation(
    Isolate& isolate,
    HeapObject& cell,
    ValidationBoundary boundary = ValidationBoundary::KeepComputing) noexcept {
  auto& heap = isolate.heap();
  auto state = ReadComputedState(cell);
  const auto observed = state.invalidation() != ReactiveInvalidation::Dormant;
  if (observed) {
    state.SetInvalidation(ReactiveInvalidation::Clean);
  } else {
    Store(heap, cell, CellField::ValidationData,
          EncodeCounter(isolate.reactivity().validation_epoch()));
  }
  if (boundary == ValidationBoundary::Exit) {
    state.ClearFlag(ComputedState::Flag::Computing);
  }
  if (observed || boundary == ValidationBoundary::Exit) {
    reactive_internal::StoreComputedState(heap, cell, state);
  }
}

enum class FixedReadRefresh : std::uint8_t { Ready, NeedsEvaluation };

const BoundReactiveRead* FindBoundRead(const HeapObject& cell,
                                       ComputedState state,
                                       const HeapObject& environment) noexcept {
  const auto* observer = ComputationObserver(cell);
  if (observer == nullptr || !state.has_successful_cache() ||
      observer->fixed_read.kind == NativeReactiveRead::Kind::None || observer->binding != nullptr ||
      observer->evaluate.state != &environment) {
    return nullptr;
  }
  return &observer->fixed_read;
}

std::optional<double> ReadFixedSignal(const BoundReactiveRead& read,
                                      const ReactiveSourceRecord& source) noexcept {
  const auto value = Heap::LoadField(*source.owner, read.slot);
  if (!value.IsDouble()) {
    return std::nullopt;
  }
  const auto addend = value.AsDouble();
  if (read.kind == NativeReactiveRead::Kind::RepeatedSignalSum) {
    // 这个范围内的整数和每个部分和都可由 binary64 精确表示。
    constexpr auto kExactLimit = 0x1.0p53 / NativeReactiveRead::kMaxSignalSumTerms;
    if (addend >= -kExactLimit && addend <= kExactLimit &&
        static_cast<double>(static_cast<std::int64_t>(addend)) == addend) {
      return 0.0 + (addend * static_cast<double>(read.repetitions));
    }
    double total = 0.0;
    for (std::uint16_t term = 0; term < read.repetitions; ++term) {
      total += addend;
    }
    return total;
  }
  return read.kind == NativeReactiveRead::Kind::Signal ? addend : addend + read.operand;
}

enum class FixedValueChange : std::uint8_t { Unchanged, Changed };

bool CanRunBoundedComputedRead(const NativeExecution& execution, std::size_t frames) noexcept {
  return execution.frame_count() <= kMaxCallFrames - frames &&
         CanRunBoundedReactiveRead(execution.control_state(), execution.stack_limit());
}

FixedValueChange StoreFixedValue(Isolate& isolate, HeapObject& cell, double next) noexcept {
  const auto previous = Read(cell, CellField::Value);
  const auto value = Value::Double(next);
  Store(isolate.heap(), cell, CellField::Value, value);
  isolate.reactivity().RecordComputation();
  return IsSameReactiveValue(previous, value) ? FixedValueChange::Unchanged
                                              : FixedValueChange::Changed;
}

void PublishFixedValue(Isolate& isolate,
                       HeapObject& cell,
                       double next,
                       const HeapObject* pull_consumer) noexcept {
  auto& context = isolate.reactivity();
  if (StoreFixedValue(isolate, cell, next) == FixedValueChange::Changed) {
    context.ComputedChanged(cell, pull_consumer);
  }
  CompleteCacheValidation(isolate, cell);
}

void PublishFixedRead(Isolate& isolate,
                      HeapObject& cell,
                      ReactiveDependency& record,
                      double next,
                      const HeapObject* pull_consumer) noexcept {
  record.version = record.source->stamp.version;
  PublishFixedValue(isolate, cell, next, pull_consumer);
}

FixedReadRefresh RefreshGlobalSignalSum(NativeExecution& execution, HeapObject& cell) noexcept {
  const auto* array = DecodePointer<const HeapObject>(Read(cell, CellField::GlobalSignalSumArray));
  if (array == nullptr) {
    return FixedReadRefresh::NeedsEvaluation;
  }
  const auto length = *Heap::ArrayLength(*array);
  if (length == 0 || length > NativeReactiveRead::kMaxSignalSumTerms) {
    return FixedReadRefresh::NeedsEvaluation;
  }
  auto* environment = Read(cell, CellField::BorrowedGetterState).AsObjectOrNull();
  if (environment == nullptr) {
    environment = Heap::NativeEnvironment(*Read(cell, CellField::Function).AsObject());
  }
  constexpr std::uint32_t kGetterFrames = 2;
  if (environment != execution.instance().state().front().AsObject() ||
      !CanRunBoundedComputedRead(execution, kGetterFrames)) {
    return FixedReadRefresh::NeedsEvaluation;
  }
  const auto* plan =
      DecodePointer<const NativeReactiveRead>(Read(cell, CellField::GlobalSignalSumPlan));
  const auto elements = ElementSlots<HeapObject*>(
      std::span<const std::byte>(internal::ArrayBuffer(*array).data, length * sizeof(HeapObject*)));
  auto* first = DependencyHead(cell);
  auto* record = first;
  std::size_t checked = 0;
  bool changed = false;
  double total = 0.0;
  for (const auto* element : elements) {
    if (record == nullptr || record->kind != ReactiveDependencyKind::Signal ||
        record->source->owner != element || record->source->declaration != plan->declaration) {
      return FixedReadRefresh::NeedsEvaluation;
    }
    const auto value = Heap::LoadField(*element, plan->slot);
    if (!value.IsDouble()) {
      return FixedReadRefresh::NeedsEvaluation;
    }
    total += value.AsDouble();
    if (!changed) {
      ++checked;
      changed = record->version != record->source->stamp.version;
    }
    record = record->next;
  }
  if (record != nullptr) {
    return FixedReadRefresh::NeedsEvaluation;
  }
  auto& isolate = execution.isolate();
  auto& context = isolate.reactivity();
  context.RecordDependencyCheck(checked);
  if (changed) {
    // 确认完整有序读集后才提交；重排、重复输入和替换仍交由原 getter 登记依赖。
    for (auto* input = first; input != nullptr; input = input->next) {
      input->version = input->source->stamp.version;
    }
    PublishFixedValue(isolate, cell, total, context.collector());
  } else {
    CompleteCacheValidation(isolate, cell);
  }
  return FixedReadRefresh::Ready;
}

std::optional<double> ReadySumInput(ReactiveContext& context,
                                    const ReactiveDependency& record,
                                    std::uint32_t slot) noexcept {
  auto& source = *record.source->owner;
  if (slot != kNoNativeIndex) {
    const auto value = Heap::LoadField(source, slot);
    return value.IsDouble() ? std::optional(value.AsDouble()) : std::nullopt;
  }
  const auto state = ReadComputedState(source);
  if (!state.has_ready_cache() || !HasCurrentCache(context, source, state)) {
    return std::nullopt;
  }
  const auto cached = Read(source, CellField::Value);
  return cached.IsDouble() ? std::optional(cached.AsDouble()) : std::nullopt;
}

FixedReadRefresh RefreshReaderSum(NativeExecution& execution,
                                  ReactiveObserver& observer,
                                  ComputedState state,
                                  const HeapObject* pull_consumer) noexcept {
  const auto& sum = *observer.reader_sum;
  if (!state.has_successful_cache()) {
    return FixedReadRefresh::NeedsEvaluation;
  }
  auto& isolate = execution.isolate();
  auto& context = isolate.reactivity();
  // 依赖借用在摘边前撤销。先排除未就绪的输入，再检查能否绕过 getter 的调用边界。
  const auto left = ReadySumInput(context, *sum.records[0], sum.slots[0]);
  if (!left) {
    return FixedReadRefresh::NeedsEvaluation;
  }
  const auto right = ReadySumInput(context, *sum.records[1], sum.slots[1]);
  if (!right || observer.evaluate.state != execution.instance().state().front().AsObject() ||
      !CanRunBoundedComputedRead(execution, 3) ||
      Heap::ArrayLength(*sum.array) != sum.readers.size()) {
    return FixedReadRefresh::NeedsEvaluation;
  }
  auto& cell = *observer.computation;
  const auto readers = ElementSlots<HeapObject*>(
      internal::ElementBytes(*sum.array, *sum.layout, sum.readers.size()));
  if (readers[0] != sum.readers[0] || readers[1] != sum.readers[1] ||
      DependencyHead(cell) != sum.records[0] || sum.records[0]->next != sum.records[1] ||
      sum.records[1]->next != nullptr) {
    return FixedReadRefresh::NeedsEvaluation;
  }
  const auto count = Heap::LoadField(*sum.counter, sum.counter_slot);
  if (!count.IsInteger() || count.AsInteger() == std::numeric_limits<std::int64_t>::max()) {
    return FixedReadRefresh::NeedsEvaluation;
  }
  // 至此两次读取都不执行用户代码，原计数写入与有序版本消费可以一起提交。
  isolate.heap().StoreField(*sum.counter, sum.counter_slot, Value::Integer(count.AsInteger() + 1));
  for (auto* input : sum.records) {
    input->version = input->source->stamp.version;
  }
  const auto total = (0.0 + *left) + *right;
  PublishFixedValue(isolate, cell, total, pull_consumer);
  return FixedReadRefresh::Ready;
}

struct PreparedReaderInput final {
  double value = 0;
  HeapObject* cell = nullptr;
  ReactiveDependency* signal = nullptr;
};

std::optional<PreparedReaderInput> PrepareReaderInput(ReactiveContext& context,
                                                      const ReactiveDependency& dependency,
                                                      const HeapObject& environment) noexcept {
  using Kind = NativeReactiveRead::Kind;
  auto& cell = *dependency.source->owner;
  const auto state = ReadComputedState(cell);
  if (!state.has_ready_cache()) {
    return std::nullopt;
  }
  if (HasCurrentCache(context, cell, state)) {
    const auto cached = Read(cell, CellField::Value);
    if (cached.IsDouble()) {
      return PreparedReaderInput{
          .value = cached.AsDouble(),
          .cell = nullptr,
          .signal = nullptr,
      };
    }
    return std::nullopt;
  }
  const auto* read = FindBoundRead(cell, state, environment);
  if (state.invalidation() != ReactiveInvalidation::Dirty || read == nullptr ||
      (read->kind != Kind::Signal && read->kind != Kind::SignalAdd)) {
    return std::nullopt;
  }
  auto* signal = DependencyHead(cell);
  const auto value = ReadFixedSignal(*read, *signal->source);
  if (!value) {
    return std::nullopt;
  }
  return PreparedReaderInput{.value = *value, .cell = &cell, .signal = signal};
}

[[clang::noinline]] FixedReadRefresh RefreshReaderReduction(
    Isolate& isolate,
    ReactiveObserver& observer,
    ComputedState state,
    const HeapObject* pull_consumer) noexcept {
  const auto& bound = *observer.reader_reduction;
  if (!state.has_successful_cache() || Heap::ArrayLength(*bound.array) != bound.size) {
    return FixedReadRefresh::NeedsEvaluation;
  }
  const auto& layout = *Heap::ArrayTypeOf(*bound.array);
  const auto readers =
      ElementSlots<HeapObject*>(internal::ElementBytes(*bound.array, layout, bound.size));
  if (!std::ranges::equal(readers, bound.reader_span())) {
    return FixedReadRefresh::NeedsEvaluation;
  }
  auto& cell = *observer.computation;
  auto& context = isolate.reactivity();
  const auto& environment = *observer.evaluate.state;
  auto* next = DependencyHead(cell);
  const auto dependencies = std::span(bound.dependencies).first(bound.size);
  std::array<PreparedReaderInput, BoundReaderReduction::kMaxInputs> inputs;
  for (std::size_t index = 0; index < dependencies.size(); ++index) {
    auto* record = dependencies[index];
    if (record != next) {
      return FixedReadRefresh::NeedsEvaluation;
    }
    const auto prepared = PrepareReaderInput(context, *record, environment);
    if (!prepared) {
      return FixedReadRefresh::NeedsEvaluation;
    }
    inputs[index] = *prepared;
    next = record->next;
  }
  if (next != nullptr) {
    return FixedReadRefresh::NeedsEvaluation;
  }
  auto total = bound.initial;
  bool needs_evaluation = state.invalidation() != ReactiveInvalidation::Pending;
  // 所有输入均已验证，按原顺序发布各分支并消费版本。失败时没有部分提交。
  for (std::size_t index = 0; index < dependencies.size(); ++index) {
    const auto& input = inputs[index];
    if (input.cell != nullptr) {
      PublishFixedRead(isolate, *input.cell, *input.signal, input.value, &cell);
    }
    auto* record = dependencies[index];
    const auto version = record->source->stamp.version;
    if (!needs_evaluation) {
      context.RecordDependencyCheck();
      needs_evaluation = record->version != version;
    }
    record->version = version;
    total += input.value;
  }
  if (needs_evaluation) {
    PublishFixedValue(isolate, cell, total, pull_consumer);
  } else {
    CompleteCacheValidation(isolate, cell);
  }
  return FixedReadRefresh::Ready;
}

std::optional<double> ReadCachedArrayElement(const HeapObject& owner, std::uint32_t slot) noexcept {
  const auto* array = Read(owner, CellField::Value).AsObjectOrNull();
  const auto* layout = array == nullptr ? nullptr : Heap::ArrayTypeOf(*array);
  if (layout == nullptr || layout->element.kind != ValueKind::Double ||
      layout->HasTaggedElements()) {
    return std::nullopt;
  }
  const auto length = *Heap::ArrayLength(*array);
  if (slot >= length) {
    // 数组缩短时由原 getter 在索引表达式处报告越界。
    return std::nullopt;
  }
  return ElementSlots<double>(internal::ElementBytes(*array, *layout, length))[slot];
}

FixedReadRefresh RefreshFixedObserver(NativeExecution& execution,
                                      ReactiveObserver& observer,
                                      ComputedState state,
                                      const HeapObject* pull_consumer) noexcept {
  if (observer.reader_sum != nullptr) {
    return RefreshReaderSum(execution, observer, state, pull_consumer);
  }
  constexpr std::size_t kReaderFrames = 6;
  const auto& environment = *execution.instance().state().front().AsObject();
  if (observer.reader_reduction == nullptr || observer.evaluate.state != &environment ||
      !CanRunBoundedComputedRead(execution, kReaderFrames)) {
    return FixedReadRefresh::NeedsEvaluation;
  }
  return RefreshReaderReduction(execution.isolate(), observer, state, pull_consumer);
}

FixedReadRefresh RefreshFixedRead(NativeExecution& execution,
                                  HeapObject& cell,
                                  const HeapObject* pull_consumer) noexcept {
  using Kind = NativeReactiveRead::Kind;
  const auto state = ReadComputedState(cell);
  const auto& environment = *execution.instance().state().front().AsObject();
  if (auto* observer = ComputationObserver(cell);
      observer != nullptr &&
      (observer->reader_sum != nullptr || observer->reader_reduction != nullptr)) {
    return RefreshFixedObserver(execution, *observer, state, pull_consumer);
  }
  const auto* read = FindBoundRead(cell, state, environment);
  if (read == nullptr || !CanRunBoundedComputedRead(execution, read->call_frames)) {
    return FixedReadRefresh::NeedsEvaluation;
  }
  auto& record = *DependencyHead(cell);
  const auto& source = *record.source;
  auto& isolate = execution.isolate();
  auto next = read->operand;
  if (read->kind == Kind::Signal || read->kind == Kind::SignalAdd ||
      read->kind == Kind::RepeatedSignalSum) {
    const auto value = ReadFixedSignal(*read, source);
    if (!value) {
      return FixedReadRefresh::NeedsEvaluation;
    }
    next = *value;
  } else {
    const auto& owner = *source.owner;
    const auto upstream = ReadComputedState(owner);
    if (!upstream.has_ready_cache() || !HasCurrentCache(isolate.reactivity(), owner, upstream)) {
      return FixedReadRefresh::NeedsEvaluation;
    }
    if (read->kind == Kind::ComputedArrayElement) {
      const auto value = ReadCachedArrayElement(owner, read->slot);
      if (!value) {
        return FixedReadRefresh::NeedsEvaluation;
      }
      next = *value;
    } else if (read->kind == Kind::ComputedAdd) {
      const auto value = Read(owner, CellField::Value);
      if (!value.IsDouble()) {
        return FixedReadRefresh::NeedsEvaluation;
      }
      next = value.AsDouble() + read->operand;
    }
  }
  PublishFixedRead(isolate, cell, record, next, pull_consumer);
  return FixedReadRefresh::Ready;
}

FixedReadRefresh RefreshFixedPair(NativeExecution& execution,
                                  HeapObject& cell,
                                  ComputedState state,
                                  const HeapObject* pull_consumer) noexcept {
  using Flag = ComputedState::Flag;
  using Kind = NativeReactiveRead::Kind;
  if (state.invalidation() != ReactiveInvalidation::Pending || state.HasFlag(Flag::Computing) ||
      state.HasFlag(Flag::ValidationSegment)) {
    return FixedReadRefresh::NeedsEvaluation;
  }
  const auto& environment = *execution.instance().state().front().AsObject();
  const auto* second = FindBoundRead(cell, state, environment);
  if (second == nullptr || second->kind != Kind::ComputedAdd) {
    return FixedReadRefresh::NeedsEvaluation;
  }
  auto& input = *DependencyHead(cell);
  const auto& source = *input.source;
  auto& upstream = *source.owner;
  const auto upstream_state = ReadComputedState(upstream);
  if (upstream_state.invalidation() != ReactiveInvalidation::Dirty ||
      upstream_state.HasFlag(Flag::Computing) || upstream_state.HasFlag(Flag::ValidationSegment)) {
    return FixedReadRefresh::NeedsEvaluation;
  }
  const auto* first = FindBoundRead(upstream, upstream_state, environment);
  if (first == nullptr || (first->kind != Kind::Signal && first->kind != Kind::SignalAdd) ||
      !CanRunBoundedComputedRead(execution, first->call_frames + second->call_frames)) {
    return FixedReadRefresh::NeedsEvaluation;
  }
  auto& signal = *DependencyHead(upstream);
  const auto value = ReadFixedSignal(*first, *signal.source);
  if (!value) {
    return FixedReadRefresh::NeedsEvaluation;
  }
  // 两层刷新都已证明不执行用户代码；一次控制检查后按依赖顺序发布各自结果。
  auto& isolate = execution.isolate();
  PublishFixedRead(isolate, upstream, signal, *value, &cell);
  isolate.reactivity().RecordDependencyCheck();
  if (input.version != source.stamp.version) {
    PublishFixedRead(isolate, cell, input, *value + second->operand, pull_consumer);
  } else {
    CompleteCacheValidation(isolate, cell);
  }
  return FixedReadRefresh::Ready;
}

FixedReadRefresh RefreshAdditionSegment(Isolate& isolate,
                                        ReactiveObserver& head,
                                        const ReactiveObserver& requested) noexcept {
  constexpr std::size_t kPollInterval = 64;
  auto& context = isolate.reactivity();
  const auto* watch = head.validation_watch;
  const auto& control = isolate.native_control().state();
  auto* node = head.validation_next;
  while (node != watch && node->validation_distance >= requested.validation_distance) {
    if (node->validation_distance % kPollInterval == 0 &&
        control.requests->Load(std::memory_order_relaxed) != 0) {
      head.validation_next = node;
      return FixedReadRefresh::NeedsEvaluation;
    }
    auto& cell = *node->computation;
    auto& input = *DependencyHead(cell);
    const auto& upstream = *input.source;
    auto* consumer =
        reactive_internal::ComputationSource(cell).subscribers.values().front().consumer;
    auto* next = ComputationObserver(*consumer);
    context.RecordDependencyCheck();
    if (input.version != upstream.stamp.version) {
      const auto value =
          Read(*upstream.owner, CellField::Value).AsDouble() + node->fixed_read.operand;
      PublishFixedRead(isolate, cell, input, value, next == watch ? nullptr : consumer);
    }
    node = next;
  }
  head.validation_next = node == watch ? nullptr : node;
  return FixedReadRefresh::Ready;
}

FixedReadRefresh CompleteCutoffSegment(Isolate& isolate,
                                       ReactiveObserver& head,
                                       ReactiveSourceRecord& source,
                                       const ReactiveSubscriber& edge) noexcept {
  auto& cell = *head.computation;
  auto& context = isolate.reactivity();
  if (ReadComputedState(cell).invalidation() == ReactiveInvalidation::Dirty) {
    auto& record = *DependencyHead(cell);
    const auto value = ReadFixedSignal(head.fixed_read, *record.source);
    if (!value) {
      return FixedReadRefresh::NeedsEvaluation;
    }
    record.version = record.source->stamp.version;
    if (StoreFixedValue(isolate, cell, *value) == FixedValueChange::Changed) {
      context.AdvanceComputedVersion(&source);
    }
    CompleteCacheValidation(isolate, cell);
  }
  // 截断点成功缓存的字面量保持相同，只需确认它从唯一上游消费的版本。
  const auto version = source.stamp.version;
  if (edge.record->version != version) {
    edge.record->version = version;
    context.RecordComputation();
    CompleteCacheValidation(isolate, *edge.consumer);
  }
  head.validation_next = nullptr;
  return FixedReadRefresh::Ready;
}

FixedReadRefresh CompleteValidationSegment(Isolate& isolate,
                                           ReactiveObserver& head,
                                           const ReactiveObserver& requested,
                                           const HeapObject* environment) noexcept {
  if (head.validation_next == nullptr) {
    return FixedReadRefresh::Ready;
  }
  if (head.evaluate.state != environment) {
    return FixedReadRefresh::NeedsEvaluation;
  }
  auto& head_cell = *head.computation;
  auto& source = reactive_internal::ComputationSource(head_cell);
  const auto& edge = source.subscribers.values().front();
  if (!head.validation_adds_operand) {
    return CompleteCutoffSegment(isolate, head, source, edge);
  }
  auto& endpoint = *ComputationObserver(*edge.consumer);
  if (head.validation_next == &head) {
    const auto head_state = ReadComputedState(head_cell);
    if (head_state.invalidation() == ReactiveInvalidation::Dirty) {
      auto& record = *DependencyHead(head_cell);
      const auto value = ReadFixedSignal(head.fixed_read, *record.source);
      if (!value) {
        return FixedReadRefresh::NeedsEvaluation;
      }
      PublishFixedRead(isolate, head_cell, record, *value, endpoint.computation);
    }
    head.validation_next = &endpoint;
  }
  constexpr std::size_t kPairDistance = 2;
  if (head.validation_distance > kPairDistance) {
    return RefreshAdditionSegment(isolate, head, requested);
  }
  if (&requested == &head) {
    return FixedReadRefresh::Ready;
  }
  if (edge.record->version != source.stamp.version) {
    auto& cell = *endpoint.computation;
    const auto value = Read(head_cell, CellField::Value).AsDouble() + endpoint.fixed_read.operand;
    isolate.reactivity().RecordDependencyCheck();
    PublishFixedRead(isolate, cell, *edge.record, value, nullptr);
  }
  head.validation_next = nullptr;
  return FixedReadRefresh::Ready;
}

FixedReadRefresh RefreshCountedWatch(Isolate& isolate, ReactiveObserver& watch) noexcept {
  auto& cell = *watch.computation;
  auto state = ReadComputedState(cell);
  if (!state.has_ready_cache()) {
    return FixedReadRefresh::NeedsEvaluation;
  }
  const auto invalidation = state.invalidation();
  if (invalidation == ReactiveInvalidation::Clean) {
    return FixedReadRefresh::Ready;
  }
  auto& input = *DependencyHead(cell);
  const auto version = input.source->stamp.version;
  auto& context = isolate.reactivity();
  if (invalidation == ReactiveInvalidation::Dirty || input.version != version) {
    auto* counter = watch.watch_counter->AsObjectOrNull();
    if (counter == nullptr) {
      return FixedReadRefresh::NeedsEvaluation;
    }
    const auto value = Heap::LoadField(*counter, watch.watch_counter_slot);
    if (!value.IsInteger() || value.AsInteger() == std::numeric_limits<std::int64_t>::max()) {
      return FixedReadRefresh::NeedsEvaluation;
    }
    // 已确认读取成功。只有整数溢出等错误走原 getter，保留其位置及读取顺序。
    isolate.heap().StoreField(*counter, watch.watch_counter_slot,
                              Value::Integer(value.AsInteger() + 1));
    input.version = version;
    context.RecordComputation();
  }
  if (invalidation == ReactiveInvalidation::Pending) {
    context.RecordDependencyCheck();
  }
  CompleteCacheValidation(isolate, cell);
  return FixedReadRefresh::Ready;
}

// 第二层有新版本时，watch 仍须执行原 getter（包括其副作用）。
[[clang::noinline]] FixedReadRefresh RefreshValidationSegment(NativeExecution& execution,
                                                              HeapObject& cell) noexcept {
  constexpr std::uint32_t kSegmentCallFrames = 6;
  auto& member = *ComputationObserver(cell);
  auto& isolate = execution.isolate();
  if (CanRunBoundedComputedRead(execution, kSegmentCallFrames) &&
      CompleteValidationSegment(isolate, *ValidationSegmentHead(cell), member,
                                execution.instance().state().front().AsObject()) ==
          FixedReadRefresh::Ready) {
    return ReadComputedState(cell).invalidation() == ReactiveInvalidation::Clean
               ? FixedReadRefresh::Ready
               : FixedReadRefresh::NeedsEvaluation;
  }
  isolate.reactivity().graph()->ExpandValidationSegment(member);
  return FixedReadRefresh::NeedsEvaluation;
}

void RequireEvaluation(ValidationFrame& frame) noexcept {
  frame.dependency = nullptr;
  frame.work = ValidationWork::Evaluate;
}

void ConsumeDependency(ReactiveContext& context,
                       ValidationFrame& frame,
                       std::uint64_t version) noexcept {
  context.RecordDependencyCheck();
  auto& dependency = *frame.dependency;
  if (frame.work == ValidationWork::SettleFailure) {
    dependency.version = version;
  } else if (version != dependency.version) {
    RequireEvaluation(frame);
    return;
  }
  frame.dependency = dependency.next;
}

bool IsValidationDirty(const ValidationFrame& frame) noexcept {
  return frame.work == ValidationWork::Compare &&
         ReadComputedState(*frame.cell).invalidation() == ReactiveInvalidation::Dirty;
}

ExecutionStatus InvokeBorrowedComputedRead(NativeExecution& execution,
                                           const HeapObject& cell,
                                           BorrowedComputedEntry entry,
                                           Value& output) {
  auto* receiver = Read(cell, CellField::Function).AsObject();
  auto* environment = Read(cell, CellField::BorrowedGetterState).AsObject();
  const auto invoke = [&] {
    const std::array captures{static_cast<const void*>(&receiver)};
    // 借用主体沿用同单元调用的 typed 输出，仅写入 double 载荷。
    double result = 0.0;
    const auto status = static_cast<ExecutionStatus>(entry(
        &execution, static_cast<const void*>(captures.data()), execution.frame_count(), &result));
    if (status == ExecutionStatus::Returned) {
      output = Value::Double(result);
    }
    return status;
  };
  const auto& caller = execution.instance();
  if (environment == caller.state().front().AsObject()) {
    return invoke();
  }
  auto instance = NativeInstance::BorrowRooted(*environment);
  if (&instance.isolate() != &caller.isolate()) {
    return ExecutionStatus::InvalidIsolate;
  }
  const auto* dispatch = caller.dispatch();
  if (dispatch != nullptr ? instance.dispatch() != dispatch
                          : &instance.code_identity() != &caller.code_identity()) {
    return ExecutionStatus::TypeError;
  }
  const NativeInstanceScope entered(execution, instance);
  return invoke();
}

ExecutionStatus InvokeComputedRead(NativeExecution& execution, HeapObject& cell, Value& output) {
  const auto borrowed =
      reactive_internal::DecodePointer<std::remove_pointer_t<BorrowedComputedEntry>>(
          Read(cell, CellField::BorrowedGetterEntry));
  if (borrowed != nullptr) {
    return InvokeBorrowedComputedRead(execution, cell, borrowed, output);
  }
  const auto* current = ComputationObserver(cell);
  const bool same_instance =
      current != nullptr &&
      current->evaluate.state == execution.instance().state().front().AsObject();
  if (same_instance) {
    // 收集期间函数绑定不变；用户代码可释放图节点，只跨调用保留入口、接收者及函数描述。
    const auto& bound = current->evaluate;
    const auto& function = *bound.function;
    if (function.nullary_entry != nullptr) {
      auto* implicit = bound.target.implicit ? bound.target.implicit->AsObject() : nullptr;
      const auto result = internal::InvokeNativeNullaryTarget(execution, function, implicit);
      if (!result) {
        return result.error();
      }
      output = *result;
      return ExecutionStatus::Returned;
    }
    const auto target = current->evaluate;
    const auto result = InvokeResolvedNativeCallable(execution, target, {});
    if (!result) {
      return result.error();
    }
    output = *result;
    return ExecutionStatus::Returned;
  }
  const auto result = InvokeNativeGetter(execution, Read(cell, CellField::Function));
  if (!result) {
    return result.error();
  }
  output = *result;
  return ExecutionStatus::Returned;
}

// 发布是独立的状态转换阶段；内联保留热求值路径已有的寄存器与保根边界。
[[clang::always_inline]] ExecutionStatus PublishComputedResult(NativeExecution& execution,
                                                               HeapObject& cell,
                                                               ComputedState old_state,
                                                               ExecutionStatus status,
                                                               Value evaluated_value,
                                                               const HeapObject* pull_consumer) {
  auto& isolate = execution.isolate();
  auto& heap = isolate.heap();
  auto& context = isolate.reactivity();
  const bool succeeded = status == ExecutionStatus::Returned;
  Value error;
  if (!succeeded) {
    if (!execution.HasException()) {
      status = execution.HandleFailure(status);
    }
    error = execution.TakeException();
  }
  const auto previous = status == ExecutionStatus::Returned ? Read(cell, CellField::Value)
                                                            : Read(cell, CellField::Failure);
  const auto value = succeeded ? evaluated_value : error;
  const bool changed = !old_state.has_cache() || old_state.status() != status ||
                       !IsSameReactiveValue(previous, value);
  if (succeeded) {
    Store(heap, cell, CellField::Value, evaluated_value);
    if (!old_state.has_successful_cache()) {
      Store(heap, cell, CellField::Failure, Value::Null());
    }
  } else {
    if (!old_state.has_cache() || old_state.has_successful_cache()) {
      Store(heap, cell, CellField::Value, Value::Null());
    }
    Store(heap, cell, CellField::Failure, error);
  }
  if (!old_state.has_cache() || old_state.status() != status) {
    CacheComputedStatus(heap, cell, status);
  }
  if (changed) {
    context.ComputedChanged(cell, pull_consumer);
  }
  // 校验器只消费状态；真正读取缓存的边界才重建返回值或重新挂起原始异常。
  return status;
}

ExecutionStatus ObserveComputedList(NativeExecution& execution,
                                    const HeapObject& cell,
                                    ComputedState state,
                                    Value value) {
  const auto* observer = ComputationObserver(cell);
  const auto* binding = observer == nullptr ? nullptr : observer->binding;
  if (!state.HasFlag(ComputedState::Flag::ListWatch) &&
      (value.IsNull() || binding == nullptr || !binding->list_commit)) {
    return ExecutionStatus::Returned;
  }
  auto& isolate = execution.isolate();
  const NativeRootScope retained(isolate.heap(), std::span(&value, 1));
  auto* list = value.AsObjectOrNull();
  if (list == nullptr) {
    return ExecutionStatus::TypeError;
  }
  const auto observed = ReactiveList::Observe(isolate, *list);
  return observed ? ExecutionStatus::Returned : observed.error();
}

ExecutionStatus EvaluateComputed(NativeExecution& execution,
                                 HeapObject& cell,
                                 const HeapObject* pull_consumer) {
  auto& isolate = execution.isolate();
  auto& heap = isolate.heap();
  auto& context = isolate.reactivity();
  const auto old_state = ReadComputedState(cell);
  const auto old_epoch = Read(cell, CellField::Epoch);
  const auto epoch = DecodeCounter(old_epoch) + 1;
  Store(heap, cell, CellField::Epoch, EncodeCounter(epoch));
  StoreDependencyCursor(heap, cell,
                        {.record = nullptr, .tracking = DependencyEpochTracking::Deferred});
  if (auto* observer = ComputationObserver(cell)) {
    observer->pending_dependencies = nullptr;
  }
  Value evaluated_value;
  auto status = [&] {
    const ReactiveComputationScope collecting(context, cell);
    context.RecordComputation();
    const auto invoked = InvokeComputedRead(execution, cell, evaluated_value);
    return invoked == ExecutionStatus::Returned
               ? ObserveComputedList(execution, cell, old_state, evaluated_value)
               : invoked;
  }();
  if (IsUncacheableReactiveFailure(status)) {
    ClearComputedCache(heap, cell);
    return status;
  }
  const bool succeeded = status == ExecutionStatus::Returned;
  const auto* cursor = ReadDependencyCursor(cell).record;
  auto* suffix = cursor == nullptr ? DependencyHead(cell) : cursor->next;
  const auto* observer = ComputationObserver(cell);
  // 稳定读集直到发布结果都不分配；只有准备新边和裁剪旧边时需要跨调用保根。
  if (suffix != nullptr || (observer != nullptr && observer->pending_dependencies != nullptr)) {
    const auto prepared =
        FinishEvaluationDependencies(execution, cell, suffix, status, evaluated_value);
    if (!prepared) {
      return prepared.error();
    }
  }
  if (succeeded) {
    Store(heap, cell, CellField::SuccessfulEpoch, EncodeCounter(epoch));
    if (!old_state.has_successful_cache() &&
        old_state.invalidation() == ReactiveInvalidation::Dormant) {
      reactive_internal::BindGlobalSignalSum(heap, cell);
    }
  }
  return PublishComputedResult(execution, cell, old_state, status, evaluated_value, pull_consumer);
}

ExecutionStatus EvaluateDirectComputed(NativeExecution& execution, HeapObject& cell);

std::expected<HeapObject*, ExecutionStatus> ScanValidationInputs(NativeExecution& execution,
                                                                 ValidationFrame& frame) {
  auto& isolate = execution.isolate();
  auto& context = isolate.reactivity();
  while (const auto* record = frame.dependency) {
    if (const auto status = isolate.native_control().Poll(); status != ExecutionStatus::Returned) {
      return std::unexpected(status);
    }
    const auto kind = record->kind;
    const auto& source = *record->source;
    if (kind != ReactiveDependencyKind::Computed) {
      const auto version = kind == ReactiveDependencyKind::List
                               ? ReactiveList::Version(*source.owner)
                               : source.stamp.version;
      ConsumeDependency(context, frame, version);
      continue;
    }
    auto& upstream = *source.owner;
    const auto state = ReadComputedState(upstream);
    if (!state.HasFlag(ComputedState::Flag::Computing) &&
        !HasCurrentCache(context, upstream, state)) {
      if (state.HasFlag(ComputedState::Flag::ValidationSegment) && IsEvaluationRequired(state)) {
        const auto refreshed = EvaluateDirectComputed(execution, upstream);
        if (refreshed != ExecutionStatus::Returned) {
          return std::unexpected(refreshed);
        }
        if (IsValidationDirty(frame)) {
          RequireEvaluation(frame);
          return nullptr;
        }
      } else if (!state.HasFlag(ComputedState::Flag::ValidationSegment) ||
                 RefreshValidationSegment(execution, upstream) != FixedReadRefresh::Ready) {
        return &upstream;
      }
    }
    ConsumeDependency(context, frame, source.stamp.version);
  }
  return nullptr;
}

enum class ValidationProgress : std::uint8_t { SettleFailure, Complete };

std::expected<ValidationProgress, ExecutionStatus> CompleteValidationFrame(
    NativeExecution& execution,
    ValidationFrame& frame,
    const HeapObject* pull_consumer) {
  auto& isolate = execution.isolate();
  auto& cell = *frame.cell;
  if (frame.work == ValidationWork::Evaluate) {
    if (RefreshFixedRead(execution, cell, pull_consumer) == FixedReadRefresh::Ready) {
      ClearComputedFlag(isolate.heap(), cell, ComputedState::Flag::Computing);
      return ValidationProgress::Complete;
    }
    const auto evaluated = EvaluateComputed(execution, cell, pull_consumer);
    if (evaluated != ExecutionStatus::Returned) {
      if (IsUncacheableReactiveFailure(evaluated)) {
        return std::unexpected(evaluated);
      }
      // 校验上游失败不执行外层副作用；计算体真正读取时再传播缓存的原始异常。
      std::ignore = execution.TakeException();
      // 失败读集保留旧成功输入。先迭代清理这些输入的待定状态，才能安全复用失败缓存。
      frame.work = ValidationWork::SettleFailure;
      frame.dependency = DependencyHead(cell);
      return ValidationProgress::SettleFailure;
    }
  }
  CompleteCacheValidation(isolate, cell, ValidationBoundary::Exit);
  return ValidationProgress::Complete;
}

// 校验栈单独分帧，不能内联进每层 getter；直接求值不应携带 16 帧的校验缓冲。
[[clang::noinline]] ExecutionStatus ValidateComputed(NativeExecution& execution,
                                                     HeapObject& cell,
                                                     ValidationWork work) {
  auto& isolate = execution.isolate();
  auto& heap = isolate.heap();
  auto& context = isolate.reactivity();
  auto* outer = context.collector();
  ValidationStack parents(heap);
  auto active = BeginValidation(heap, cell, work);
  auto clear_active = absl::MakeCleanup(
      [&] { ClearComputedFlag(heap, *active.cell, ComputedState::Flag::Computing); });
  for (;;) {
    if (active.work != ValidationWork::Evaluate) {
      const auto next = ScanValidationInputs(execution, active);
      if (!next) {
        return next.error();
      }
      if (*next != nullptr) {
        const auto saved = parents.Push(active);
        if (!saved) {
          return saved.error();
        }
        active = BeginValidation(heap, **next, ValidationWork::Compare);
        continue;
      }
    }
    const auto control = isolate.native_control().Poll();
    if (control != ExecutionStatus::Returned) {
      return control;
    }
    const auto completed =
        CompleteValidationFrame(execution, active, parents.EvaluationConsumer(outer));
    if (!completed) {
      return completed.error();
    }
    if (*completed == ValidationProgress::SettleFailure) {
      continue;
    }
    if (parents.IsEmpty()) {
      std::move(clear_active).Cancel();
      return ExecutionStatus::Returned;
    }
    active = parents.Pop();
    if (IsValidationDirty(active)) {
      RequireEvaluation(active);
    } else {
      ConsumeDependency(context, active, active.dependency->source->stamp.version);
    }
  }
}

ExecutionStatus EvaluateDirectComputed(NativeExecution& execution, HeapObject& cell) {
  auto& isolate = execution.isolate();
  const auto control = isolate.native_control().Poll();
  if (control != ExecutionStatus::Returned) {
    return control;
  }
  auto& context = isolate.reactivity();
  const auto* pull_consumer = context.collector();
  if (RefreshFixedRead(execution, cell, pull_consumer) == FixedReadRefresh::Ready) {
    return ExecutionStatus::Returned;
  }
  // 段末的 watch 正常执行。它若改读其他依赖，边增删负责在修改前解除绑定。
  const auto state = ReadComputedState(cell);
  if (state.HasFlag(ComputedState::Flag::ValidationSegment) &&
      !state.HasFlag(ComputedState::Flag::Watch)) {
    context.graph()->ExpandValidationSegment(*ComputationObserver(cell));
  }
  auto& heap = isolate.heap();
  SetComputedFlag(heap, cell, ComputedState::Flag::Computing);
  auto computing =
      absl::MakeCleanup([&] { ClearComputedFlag(heap, cell, ComputedState::Flag::Computing); });
  const auto result = EvaluateComputed(execution, cell, pull_consumer);
  if (result != ExecutionStatus::Returned) {
    if (IsUncacheableReactiveFailure(result)) {
      return result;
    }
    std::ignore = execution.TakeException();
    return ValidateComputed(execution, cell, ValidationWork::SettleFailure);
  }
  CompleteCacheValidation(isolate, cell, ValidationBoundary::Exit);
  std::move(computing).Cancel();
  return ExecutionStatus::Returned;
}

std::optional<ExecutionStatus> ValidateSingleInput(NativeExecution& execution,
                                                   HeapObject& cell,
                                                   ComputedState state) {
  if (!state.has_successful_cache()) {
    return std::nullopt;
  }
  auto* record = DependencyHead(cell);
  if (record == nullptr || record->next != nullptr) {
    return std::nullopt;
  }
  auto& isolate = execution.isolate();
  const auto& source = *record->source;
  if (state.invalidation() == ReactiveInvalidation::Dormant) {
    if (record->kind != ReactiveDependencyKind::Signal) {
      return std::nullopt;
    }
    const auto control = isolate.native_control().Poll();
    if (control != ExecutionStatus::Returned) {
      return control;
    }
  } else if (state.invalidation() != ReactiveInvalidation::Pending ||
             record->kind != ReactiveDependencyKind::Computed ||
             RefreshFixedPair(execution, *source.owner, ReadComputedState(*source.owner), &cell) !=
                 FixedReadRefresh::Ready) {
    return std::nullopt;
  }
  isolate.reactivity().RecordDependencyCheck();
  if (record->version != source.stamp.version) {
    return EvaluateDirectComputed(execution, cell);
  }
  CompleteCacheValidation(isolate, cell);
  return ExecutionStatus::Returned;
}

}  // namespace

[[clang::noinline]] void MaterializeDependencyEpochs(Heap& heap, HeapObject& cell) noexcept {
  const auto cursor = ReadDependencyCursor(cell);
  if (cursor.tracking == DependencyEpochTracking::Precise) {
    return;
  }
  if (cursor.record != nullptr) {
    const auto epoch = DecodeCounter(Read(cell, CellField::Epoch));
    auto* record = DependencyHead(cell);
    // 游标始终位于身份索引保活的有序前缀中；补齐后重复读取仍按首次读取顺序处理。
    while (true) {
      record->seen = epoch;
      if (record == cursor.record) {
        break;
      }
      record = record->next;
    }
  }
  StoreDependencyCursor(heap, cell,
                        {.record = cursor.record, .tracking = DependencyEpochTracking::Precise});
}

[[clang::noinline]] std::expected<Value, ExecutionStatus> RefreshComputed(
    NativeExecution& execution,
    HeapObject& cell) {
  auto state = ReadComputedState(cell);
  if (state.HasFlag(ComputedState::Flag::Computing)) {
    if (state.has_cache() && !state.has_successful_cache() &&
        !state.HasFlag(ComputedState::Flag::Evaluating)) {
      // 失败读集可以形成环；版本校验期间沿用已发布失败，只有真实求值重入才新建循环异常。
      return CachedResult(execution, cell, state.status());
    }
    return std::unexpected(execution.HandleFailure(ExecutionStatus::ReactiveCycle));
  }
  auto& context = execution.isolate().reactivity();
  if (HasCurrentCache(context, cell, state)) {
    return CachedResult(execution, cell, state.status());
  }
  if (state.HasFlag(ComputedState::Flag::ValidationSegment)) {
    const auto* member = ComputationObserver(cell);
    if (!IsEvaluationRequired(state) ||
        member->HasPendingValidation(*ValidationSegmentHead(cell))) {
      if (RefreshValidationSegment(execution, cell) == FixedReadRefresh::Ready) {
        return Read(cell, CellField::Value);
      }
      state = ReadComputedState(cell);
    }
  }
  auto refreshed = ExecutionStatus::Returned;
  if (IsEvaluationRequired(state)) {
    refreshed = EvaluateDirectComputed(execution, cell);
  } else if (const auto single = ValidateSingleInput(execution, cell, state)) {
    refreshed = *single;
  } else {
    refreshed = ValidateComputed(execution, cell, ValidationWork::Compare);
  }
  return refreshed == ExecutionStatus::Returned
             ? CachedResult(execution, cell, ReadComputedState(cell).status())
             : std::unexpected(refreshed);
}

namespace {

struct OrderedDependency final {
  DependencyCursor cursor;
  bool advance;
};

// 查找不推进游标；有界读可以先确认源可直接刷新，再消费同一条记录。
template <class Matches>
[[clang::always_inline]] OrderedDependency FindOrderedDependency(const HeapObject& collector,
                                                                 const Matches& matches) noexcept {
  const auto cursor = ReadDependencyCursor(collector);
  if (cursor.record != nullptr && matches(*cursor.record)) {
    return {.cursor = cursor, .advance = false};
  }
  auto* next = cursor.record == nullptr ? DependencyHead(collector) : cursor.record->next;
  if (next != nullptr && matches(*next)) {
    return {.cursor = {.record = next, .tracking = cursor.tracking}, .advance = true};
  }
  // 游标之前的记录本轮已经收集；重复读取只消费版本，游标仍停在读集末尾。
  auto* previous = cursor.record == nullptr ? nullptr : cursor.record->previous;
  if (previous != nullptr && matches(*previous)) {
    return {.cursor = {.record = previous, .tracking = cursor.tracking}, .advance = false};
  }
  return {.cursor = {.record = nullptr, .tracking = cursor.tracking}, .advance = false};
}

[[clang::always_inline]] OrderedDependency FindOrderedSource(const HeapObject& collector,
                                                             const ReactiveSourceRecord* source) {
  return FindOrderedDependency(collector,
                               [&](const auto& record) { return record.source == source; });
}

[[clang::always_inline]] void ConsumeOrderedRead(Heap& heap,
                                                 HeapObject& collector,
                                                 OrderedDependency dependency,
                                                 std::uint64_t version) noexcept {
  auto& record = *dependency.cursor.record;
  if (!dependency.advance) {
    // 已收集前缀中的记录已经登记本轮的读取和通知边，只需消费最新版本。
    record.version = version;
    return;
  }
  StoreDependencyCursor(heap, collector, dependency.cursor);
  TouchDependencyRecord(collector, record, version, dependency.cursor.tracking);
}

[[clang::always_inline]] ReactiveDependency* RecordOrderedRead(
    Heap& heap,
    HeapObject& collector,
    const ReactiveSourceRecord* source,
    std::optional<std::uint64_t> version = std::nullopt) noexcept {
  const auto found = FindOrderedSource(collector, source);
  auto* record = found.cursor.record;
  if (record != nullptr) {
    // 首次被收集的缓存尚无源身份，不会匹配任何记录；命中后再从已保活记录消费版本。
    ConsumeOrderedRead(heap, collector, found, version ? *version : record->source->stamp.version);
  }
  return record;
}

struct SignalRead final {
  HeapObject* owner = nullptr;
  DeclarationId declaration;
};

[[clang::always_inline]] ReactiveDependency*
RecordOrderedSignalRead(Heap& heap, HeapObject& collector, const SignalRead& read) noexcept {
  const auto found = FindOrderedDependency(collector, [&](const auto& candidate) {
    const auto& source = *candidate.source;
    return source.owner == read.owner && source.declaration == read.declaration;
  });
  auto* record = found.cursor.record;
  if (record != nullptr) {
    ConsumeOrderedRead(heap, collector, found, record->source->stamp.version);
  }
  return record;
}

struct ObservedSource final {
  ReactiveSourceRecord* source;
  std::uint64_t version;
  ReactiveDependencyKind kind;
};

void InitializeDependency(HeapObject& cell,
                          ReactiveDependency& record,
                          ObservedSource read) noexcept {
  record = {
      .source = read.source,
      .block = record.block,
      .version = read.version,
      .seen = DecodeCounter(Read(cell, CellField::Epoch)),
      .kind = read.kind,
  };
}

void PublishDependencySource(Heap& heap, HeapObject& cell, ReactiveDependency& record) noexcept {
  auto& storage = record.block == nullptr ? cell : *record.block->object;
  heap.WriteBarrier(storage, Value::Object(record.source->owner));
}

// 首条记录已随单元构造，直接初始化并发布读集头和游标。
ReactiveDependency* RecordFirstRead(Heap& heap, HeapObject& collector, ObservedSource read) {
  auto& record = reactive_internal::ComputationDependencies(collector).first;
  InitializeDependency(collector, record, read);
  Store(heap, collector, CellField::DependencyHead, EncodePointer(&record));
  StoreDependencyCursor(heap, collector,
                        {.record = &record, .tracking = DependencyEpochTracking::Precise});
  QueueDependencyPreparation({.computation = &collector, .record = &record});
  PublishDependencySource(heap, collector, record);
  return &record;
}

std::expected<void, ExecutionStatus> PromoteDependencyIndex(Isolate& isolate,
                                                            HeapObject& cell,
                                                            ReactiveDependency& record,
                                                            const ReactiveSourceRecord& source) {
  auto& heap = isolate.heap();
  auto* index = heap.AllocateCollection(isolate.reactivity().dependency_map_layout());
  if (index == nullptr) {
    return std::unexpected(ExecutionStatus::OutOfMemory);
  }
  const auto map = Value::Object(index);
  const NativeRootScope root(heap, std::span(&map, 1));
  for (auto* existing = DependencyHead(cell); existing != nullptr; existing = existing->next) {
    const auto key = EncodeCounter(existing->source->stamp.identity);
    if (const auto inserted = heap.StoreMapValue(*index, key, EncodePointer(existing)); !inserted) {
      return inserted;
    }
  }
  const auto stored =
      heap.StoreMapValue(*index, EncodeCounter(source.stamp.identity), EncodePointer(&record));
  if (!stored) {
    return stored;
  }
  Store(heap, cell, CellField::DependencyIndex, map);
  return {};
}

ReactiveDependency* ReuseDependency(Heap& heap,
                                    HeapObject& collector,
                                    ReactiveDependency& existing,
                                    std::uint64_t version) noexcept {
  if (existing.seen != DecodeCounter(Read(collector, CellField::Epoch))) {
    const DependencyPosition position{.computation = &collector, .record = &existing};
    UnlinkDependencyRecord(heap, position);
    InsertDependencyAfterCursor(heap, position);
  }
  TouchDependencyRecord(collector, existing, version, DependencyEpochTracking::Precise);
  return &existing;
}

std::expected<void, ExecutionStatus> IndexNewDependency(Isolate& isolate,
                                                        DependencyPosition position,
                                                        const ReactiveSourceRecord& source,
                                                        HeapObject* index,
                                                        std::size_t unindexed_records) {
  if (index != nullptr) {
    return isolate.heap().StoreMapValue(*index, EncodeCounter(source.stamp.identity),
                                        EncodePointer(position.record));
  }
  if (unindexed_records == kUnindexedDependencies) {
    return PromoteDependencyIndex(isolate, *position.computation, *position.record, source);
  }
  return {};
}

// 调用者保活源和计算单元。只在需要溢出块或身份索引时分配。
[[clang::noinline]] std::expected<ReactiveDependency*, ExecutionStatus> RecordUnorderedRead(
    Isolate& isolate,
    ReactiveSourceRecord& source,
    std::uint64_t version,
    ReactiveDependencyKind kind) {
  auto& collector = *isolate.reactivity().collector();
  auto& heap = isolate.heap();
  const ObservedSource read{.source = &source, .version = version, .kind = kind};
  auto* head = DependencyHead(collector);
  if (head == nullptr) {
    return RecordFirstRead(heap, collector, read);
  }
  MaterializeDependencyEpochs(heap, collector);
  auto* index = Read(collector, CellField::DependencyIndex).AsObjectOrNull();
  std::size_t unindexed_records = 0;
  if (index == nullptr) {
    for (auto* current = head; current != nullptr; current = current->next) {
      if (current->source == &source) {
        return ReuseDependency(heap, collector, *current, version);
      }
      ++unindexed_records;
    }
  } else {
    const auto key = std::bit_cast<std::int64_t>(source.stamp.identity);
    if (auto* existing = DecodePointer<ReactiveDependency>(Heap::LoadMapValue(*index, key))) {
      return ReuseDependency(heap, collector, *existing, version);
    }
  }
  auto* record = reactive_internal::ReserveDependency(heap, collector);
  if (record == nullptr) {
    return std::unexpected(ExecutionStatus::OutOfMemory);
  }
  const DependencyPosition position{.computation = &collector, .record = record};
  if (const auto inserted = IndexNewDependency(isolate, position, source, index, unindexed_records);
      !inserted) {
    reactive_internal::ReleaseDependency(heap, collector, *record);
    return std::unexpected(inserted.error());
  }
  InitializeDependency(collector, *record, read);
  InsertDependencyAfterCursor(heap, position);
  QueueDependencyPreparation(position);
  PublishDependencySource(heap, collector, *record);
  return record;
}

}  // namespace

std::expected<ReactiveDependency*, ExecutionStatus>
RecordReactiveRead(Isolate& isolate, ReactiveSourceRecord& source, ReactiveDependencyKind kind) {
  auto& context = isolate.reactivity();
  auto* collector = context.collector();
  if (collector == nullptr) {
    return nullptr;
  }
  const auto version = kind == ReactiveDependencyKind::List ? ReactiveList::Version(*source.owner)
                                                            : source.stamp.version;
  if (auto* ordered = RecordOrderedRead(isolate.heap(), *collector, &source, version)) {
    return ordered;
  }
  return RecordUnorderedRead(isolate, source, version, kind);
}

std::expected<void, ExecutionStatus> RecordReactiveSignalRead(Isolate& isolate,
                                                              HeapObject& owner,
                                                              DeclarationId declaration) {
  auto& context = isolate.reactivity();
  auto* collector = context.collector();
  if (collector == nullptr) {
    return {};
  }
  if (RecordOrderedSignalRead(isolate.heap(), *collector,
                              {.owner = &owner, .declaration = declaration}) != nullptr) {
    return {};
  }
  const auto source = context.ObserveSource(owner, declaration);
  if (!source) {
    return std::unexpected(source.error());
  }
  const auto recorded = RecordUnorderedRead(isolate, **source, (*source)->stamp.version,
                                            ReactiveDependencyKind::Signal);
  return recorded ? std::expected<void, ExecutionStatus>{} : std::unexpected(recorded.error());
}

std::optional<Value> TryReadFixedSignal(NativeExecution& execution,
                                        HeapObject& owner,
                                        DeclarationId declaration,
                                        std::uint32_t slot) noexcept {
  auto& isolate = execution.isolate();
  auto* collector = isolate.reactivity().collector();
  if (collector != nullptr &&
      RecordOrderedSignalRead(isolate.heap(), *collector,
                              {.owner = &owner, .declaration = declaration}) == nullptr) {
    return std::nullopt;
  }
  return Heap::LoadField(owner, slot);
}

namespace {

std::expected<Value, ExecutionStatus> ReadObservedComputed(NativeExecution& execution,
                                                           ReactiveDependency& record) {
  const auto& source = *record.source;
  const auto result = RefreshComputed(execution, *source.owner);
  // 外层收集保活记录；刷新后消费结果版本，避免在下游留下读取前的版本。
  record.version = source.stamp.version;
  return result;
}

// 分配、重排和刷新只进入冷入口，避免每个已就绪 getter 都内联完整的根登记和 GC 屏障。
[[clang::noinline]] std::expected<Value, ExecutionStatus> ReadUncachedComputed(
    NativeExecution& execution,
    HeapObject& cell) {
  auto& isolate = execution.isolate();
  auto& context = isolate.reactivity();
  auto& heap = isolate.heap();
  auto* const collector = context.collector();
  if (collector != nullptr) {
    const auto* source = DecodePointer<ReactiveSourceRecord>(Read(cell, CellField::SourceRecord));
    if (auto* record = RecordOrderedRead(heap, *collector, source)) {
      // 已有记录是收集者到源单元的托管边；无需为同一个单元再登记临时根。
      return ReadObservedComputed(execution, *record);
    }
  }
  const auto owner = Value::Object(&cell);
  const NativeRootScope root(heap, std::span(&owner, 1));
  // 外部读取仅消费缓存；源身份属于下游依赖和订阅，不由首次求值提前分配。
  if (collector == nullptr) {
    return RefreshComputed(execution, cell);
  }
  const auto source = context.ObserveComputationSource(cell);
  if (!source) {
    return std::unexpected(source.error());
  }
  const auto observed = RecordUnorderedRead(isolate, **source, (*source)->stamp.version,
                                            ReactiveDependencyKind::Computed);
  return observed ? ReadObservedComputed(execution, **observed) : std::unexpected(observed.error());
}

}  // namespace

std::optional<Value> TryReadCachedComputed(NativeExecution& execution, HeapObject& cell) noexcept {
  auto& isolate = execution.isolate();
  auto& context = isolate.reactivity();
  const auto state = ReadComputedState(cell);
  if (state.has_ready_cache() &&
      (HasCurrentCache(context, cell, state) ||
       (state.invalidation() == ReactiveInvalidation::Dormant && context.collector() == nullptr &&
        RefreshGlobalSignalSum(execution, cell) == FixedReadRefresh::Ready))) {
    auto* collector = context.collector();
    if (collector == nullptr) {
      return Read(cell, CellField::Value);
    }
    const auto* source = DecodePointer<ReactiveSourceRecord>(Read(cell, CellField::SourceRecord));
    if (RecordOrderedRead(isolate.heap(), *collector, source) != nullptr) {
      return Read(cell, CellField::Value);
    }
  }
  return std::nullopt;
}

std::expected<Value, ExecutionStatus> ReadComputed(NativeExecution& execution, HeapObject& cell) {
  if (const auto cached = TryReadCachedComputed(execution, cell)) {
    return *cached;
  }
  return ReadUncachedComputed(execution, cell);
}

extern "C" void vela_native_v1_bind_borrowed_computed(NativeExecution* execution,
                                                      HeapObject* cell,
                                                      HeapObject* receiver,
                                                      BorrowedComputedEntry entry,
                                                      std::uint32_t function) noexcept {
  auto& heap = execution->isolate().heap();
  Store(heap, *cell, CellField::Function, Value::Object(receiver));
  Store(heap, *cell, CellField::BorrowedGetterState, execution->instance().state().front());
  Store(heap, *cell, CellField::BorrowedGetterEntry, EncodePointer(entry));
  Store(heap, *cell, CellField::BorrowedGetterFunction, EncodeCounter(function));
}

extern "C" std::uint8_t vela_native_v1_try_read_ordered_double(NativeExecution* execution,
                                                               HeapObject* cell,
                                                               double* result) noexcept {
  constexpr std::size_t kForwardedReadFrames = 4;
  if (!CanRunBoundedComputedRead(*execution, kForwardedReadFrames)) {
    return 0;
  }
  auto& isolate = execution->isolate();
  auto& context = isolate.reactivity();
  auto* collector = context.collector();
  if (collector == nullptr) {
    return 0;
  }
  const auto state = ReadComputedState(*cell);
  if (!state.has_ready_cache() || !Read(*cell, CellField::Value).IsDouble()) {
    return 0;
  }
  const auto* source = DecodePointer<ReactiveSourceRecord>(Read(*cell, CellField::SourceRecord));
  const auto ordered = FindOrderedSource(*collector, source);
  if (ordered.cursor.record == nullptr ||
      (!HasCurrentCache(context, *cell, state) &&
       (state.invalidation() != ReactiveInvalidation::Dirty ||
        RefreshFixedRead(*execution, *cell, collector) != FixedReadRefresh::Ready))) {
    return 0;
  }
  ConsumeOrderedRead(isolate.heap(), *collector, ordered, source->stamp.version);
  *result = Read(*cell, CellField::Value).AsDouble();
  return 1;
}

namespace {

FixedReadRefresh RefreshCountedWatchInput(Isolate& isolate,
                                          const ReactiveObserver& watch,
                                          HeapObject& cell,
                                          ComputedState state) noexcept {
  using Kind = NativeReactiveRead::Kind;
  auto* observer = ComputationObserver(cell);
  if (observer == nullptr || observer->evaluate.state != watch.evaluate.state) {
    return FixedReadRefresh::NeedsEvaluation;
  }
  if (observer->reader_reduction != nullptr) {
    return RefreshReaderReduction(isolate, *observer, state, watch.computation);
  }
  const auto& read = observer->fixed_read;
  if (state.invalidation() != ReactiveInvalidation::Dirty ||
      (read.kind != Kind::Signal && read.kind != Kind::SignalAdd &&
       read.kind != Kind::RepeatedSignalSum)) {
    return FixedReadRefresh::NeedsEvaluation;
  }
  auto& dependency = *DependencyHead(cell);
  const auto value = ReadFixedSignal(read, *dependency.source);
  if (!value) {
    return FixedReadRefresh::NeedsEvaluation;
  }
  PublishFixedRead(isolate, cell, dependency, *value, watch.computation);
  return FixedReadRefresh::Ready;
}

}  // namespace

bool TryRefreshWatchResult(Isolate& isolate, ReactiveObserver& watch) noexcept {
  auto& cell = *watch.computation;
  if (auto* head = ValidationSegmentHead(cell);
      head != nullptr && (!head->validation_adds_operand || !watch.reads_ready_computed)) {
    // 绑定的信号和截断点只写缓存及版本，不读取任务上下文或执行脚本帧。
    const auto& control = isolate.native_control().state();
    const auto limit = CurrentNativeStackLimit(control);
    if (!limit || !CanRunBoundedReactiveRead(control, *limit) ||
        CompleteValidationSegment(isolate, *head, watch, watch.evaluate.state) !=
            FixedReadRefresh::Ready) {
      return false;
    }
    if (head->validation_adds_operand && watch.watch_counter != nullptr) {
      return RefreshCountedWatch(isolate, watch) == FixedReadRefresh::Ready;
    }
    const auto state = ReadComputedState(cell);
    return state.invalidation() == ReactiveInvalidation::Clean && state.has_ready_cache();
  }
  const auto state = ReadComputedState(cell);
  if (!state.has_ready_cache()) {
    return false;
  }
  // 已有的前向记录保活唯一源和缓存；失败后重建读集的输入仍按完整路径处理。
  auto* const record = DependencyHead(cell);
  if (record == nullptr || record->next != nullptr ||
      record->kind != ReactiveDependencyKind::Computed) {
    return false;
  }
  const auto& source = *record->source;
  auto& input = *source.owner;
  const auto upstream = ReadComputedState(input);
  if (!upstream.has_ready_cache()) {
    return false;
  }
  const auto ready = HasCurrentCache(isolate.reactivity(), input, upstream);
  if (!ready && watch.watch_counter == nullptr) {
    return false;
  }
  const auto& control = isolate.native_control().state();
  const auto limit = CurrentNativeStackLimit(control);
  if (!limit || !CanRunBoundedReactiveRead(control, *limit)) {
    return false;
  }
  if (watch.watch_counter != nullptr) {
    return (ready ||
            RefreshCountedWatchInput(isolate, watch, input, upstream) == FixedReadRefresh::Ready) &&
           RefreshCountedWatch(isolate, watch) == FixedReadRefresh::Ready;
  }
  record->version = source.stamp.version;
  CompleteCacheValidation(isolate, cell);
  return true;
}

}  // namespace vela::runtime
