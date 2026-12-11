#include "runtime/reactivity/graph.h"

// 状态传播、浅层确认和最后订阅者退订移植自 alien-signals 3.2.1；见 ALIEN_SIGNALS_LICENSE。

#include <algorithm>
#include <bit>
#include <cstddef>
#include <cstdint>
#include <expected>
#include <memory>
#include <optional>
#include <span>
#include <utility>

#include "base/callable.h"
#include "base/execution_status.h"
#include "base/reactivity.h"
#include "runtime/async/execution_context.h"
#include "runtime/async/future.h"
#include "runtime/heap/array_storage.h"
#include "runtime/heap/element_storage.h"
#include "runtime/heap/intrusive_link_internal.h"
#include "runtime/isolate/isolate.h"
#include "runtime/native/native_call.h"
#include "runtime/native/native_image.h"
#include "runtime/native/native_program_state.h"
#include "runtime/reactivity/binding.h"
#include "runtime/reactivity/binding_storage.h"
#include "runtime/reactivity/context.h"
#include "runtime/reactivity/dependency_storage.h"
#include "runtime/reactivity/native_computed.h"
#include "runtime/reactivity/native_scope.h"
#include "runtime/reactivity/sources.h"
#include "runtime/reactivity/storage.h"
#include "runtime/value/object.h"
#include "runtime/value/value.h"

namespace vela::runtime {
namespace {

using reactive_internal::ComputationObserver;
using reactive_internal::ComputationSource;
using reactive_internal::DecodeCounter;
using reactive_internal::DecodePointer;
using reactive_internal::DependencyHead;
using reactive_internal::EncodePointer;
using reactive_internal::Read;
using reactive_internal::Store;
using reactive_internal::ValidationSegmentHead;
using CellField = ComputedStorageField;

constexpr std::size_t kMinInvalidationPlanSize = 8;
constexpr std::size_t kMaxInvalidationPlanSize = 4096;
constexpr std::size_t kSmallInvalidationPlanSize = 64;

enum class GetterStorage : std::uint8_t { Closure, CapturedReceiver };

const NativeFunctionDescription& BorrowedGetter(const HeapObject& computation,
                                                HeapObject& environment) noexcept {
  const auto function = DecodeCounter(Read(computation, CellField::BorrowedGetterFunction));
  return Heap::NativeProgram(environment).image->function(static_cast<std::uint32_t>(function));
}

const HeapObject* BoundReadClosure(const Value value, const HeapObject& environment) noexcept {
  const auto* closure = value.AsObjectOrNull();
  if (closure == nullptr || Heap::NativeEnvironment(*closure) != &environment ||
      Heap::ClassOf(*closure)->callable()->mode != CallableMode::Closure) {
    return nullptr;
  }
  return closure;
}

struct ReactiveReadTarget final {
  const HeapObject* reader;
  const NativeReactiveRead* plan;
};

std::optional<ReactiveReadTarget> ResolveReadPlan(const HeapObject& closure,
                                                  const NativeReactiveRead* plan,
                                                  const HeapObject* environment,
                                                  GetterStorage storage) noexcept {
  if (plan == nullptr || environment == nullptr ||
      (storage == GetterStorage::Closure &&
       Heap::ClassOf(closure)->callable()->mode != CallableMode::Closure)) {
    return std::nullopt;
  }
  if (plan->kind != NativeReactiveRead::Kind::ForwardedField) {
    return ReactiveReadTarget{.reader = &closure, .plan = plan};
  }
  const auto* owner =
      storage == GetterStorage::Closure ? Heap::LoadField(closure, 0).AsObjectOrNull() : &closure;
  const auto* target = owner == nullptr
                           ? nullptr
                           : BoundReadClosure(Heap::LoadField(*owner, plan->slot), *environment);
  const auto* read = target == nullptr ? nullptr : Heap::CallableFunction(*target)->reactive_read;
  return read == nullptr ? std::nullopt
                         : std::optional(ReactiveReadTarget{.reader = target, .plan = read});
}

const Value* ReadyGlobal(HeapObject& environment, std::uint32_t slot) noexcept {
  const auto& state = Heap::NativeProgram(environment);
  if (state.global_state(slot) != NativeProgramState::GlobalState::Ready) {
    return nullptr;
  }
  const auto globals = Heap::ValueSlots(*state.values[NativeProgramState::kGlobals].AsObject());
  return &globals[slot];
}

bool IsObjectArray(const ArrayLayout& layout) noexcept {
  return layout.element.kind == ValueKind::Object && !layout.HasTaggedElements() &&
         layout.value_layout == nullptr && layout.record_fields == 0;
}

bool IsRetainedDependency(const HeapObject& cell,
                          const ReactiveDependency& record,
                          ExecutionStatus status) noexcept {
  return record.seen == reactive_internal::DecodeCounter(Read(cell, CellField::Epoch)) ||
         (status != ExecutionStatus::Returned &&
          reactive_internal::IsSuccessfulDependency(Read(cell, CellField::SuccessfulEpoch),
                                                    record));
}

bool IsFixedReadSource(const HeapObject& receiver,
                       const ReactiveSourceRecord& source,
                       ReactiveDependencyKind kind,
                       const NativeReactiveRead& plan) noexcept {
  const auto* const layout = Heap::ClassOf(receiver);
  if (layout->storage() != ClassStorage::Inline || plan.slot >= layout->field_count()) {
    return false;
  }
  if (plan.IsSignalRead()) {
    return kind == ReactiveDependencyKind::Signal && source.owner == &receiver &&
           source.declaration == plan.declaration;
  }
  return kind == ReactiveDependencyKind::Computed &&
         Heap::LoadField(receiver, plan.slot).AsObjectOrNull() == source.owner;
}

const NativeReactiveRead* MatchFixedReader(const HeapObject* reader,
                                           const ReactiveDependency& record) noexcept {
  if (reader == nullptr) {
    return nullptr;
  }
  using Kind = NativeReactiveRead::Kind;
  const auto* read = Heap::CallableFunction(*reader)->reactive_read;
  if (read == nullptr || (read->kind != Kind::Signal && read->kind != Kind::ComputedField)) {
    return nullptr;
  }
  const auto* owner = Heap::LoadField(*reader, 0).AsObjectOrNull();
  return owner != nullptr && IsFixedReadSource(*owner, *record.source, record.kind, *read)
             ? read
             : nullptr;
}

std::optional<BoundReaderReduction> BindReaderReduction(const HeapObject& cell,
                                                        HeapObject& environment,
                                                        const NativeReactiveRead& plan) noexcept {
  const auto* global = ReadyGlobal(environment, plan.slot);
  auto* array = global == nullptr ? nullptr : global->AsObjectOrNull();
  if (array == nullptr) {
    return std::nullopt;
  }
  const auto size = Heap::ArrayLength(*array);
  if (!size || *size == 0 || *size > BoundReaderReduction::kMaxInputs) {
    return std::nullopt;
  }
  const auto& layout = *Heap::ArrayTypeOf(*array);
  if (!IsObjectArray(layout)) {
    return std::nullopt;
  }
  BoundReaderReduction result{
      .array = array,
      .initial = std::bit_cast<double>(plan.operand),
      .size = *size,
      .readers = {},
      .dependencies = {},
  };
  auto* record = DependencyHead(cell);
  const auto readers = ElementSlots<HeapObject*>(internal::ElementBytes(*array, layout, *size));
  for (std::size_t index = 0; index < readers.size(); ++index) {
    const auto* reader = BoundReadClosure(Value::Object(readers[index]), environment);
    if (reader == nullptr || record == nullptr) {
      return std::nullopt;
    }
    const auto* read = MatchFixedReader(reader, *record);
    if (read == nullptr || read->kind != NativeReactiveRead::Kind::ComputedField) {
      return std::nullopt;
    }
    result.readers[index] = reader;
    result.dependencies[index] = record;
    record = record->next;
  }
  return record == nullptr ? std::optional(result) : std::nullopt;
}

BoundReactiveRead BindReaderAddition(const HeapObject& addition,
                                     const HeapObject& environment,
                                     const NativeReactiveRead& plan,
                                     const ReactiveDependency& record) noexcept {
  using Kind = NativeReactiveRead::Kind;
  const auto* reader = BoundReadClosure(Heap::LoadField(addition, 0), environment);
  const auto* read = MatchFixedReader(reader, record);
  if (read == nullptr) {
    return {};
  }
  // 除了 getter 与计算闭包，原路径还会进入被捕获的 reader。
  return {
      .kind = read->kind == Kind::Signal ? Kind::SignalAdd : Kind::ComputedAdd,
      .call_frames = 3,
      .slot = read->slot,
      .operand = std::bit_cast<double>(plan.operand),
  };
}

BoundReactiveRead BindFixedRead(const HeapObject& closure,
                                const NativeReactiveRead& plan,
                                const ReactiveObserver& observer,
                                GetterStorage storage = GetterStorage::Closure) noexcept {
  const auto& computation = *observer.computation;
  auto* const record = DependencyHead(computation);
  if (record == nullptr || record->next != nullptr) {
    return {};
  }
  const auto resolved = ResolveReadPlan(closure, &plan, observer.evaluate.state, storage);
  if (!resolved) {
    return {};
  }
  const auto* reader = resolved->reader;
  const auto* target = resolved->plan;
  if (target->kind == NativeReactiveRead::Kind::ReaderAdd) {
    return BindReaderAddition(*reader, *observer.evaluate.state, *target, *record);
  }
  if (!target->IsFixedRead()) {
    return {};
  }
  const auto* receiver = Heap::LoadField(*reader, 0).AsObjectOrNull();
  if (receiver == nullptr ||
      !IsFixedReadSource(*receiver, *record->source, record->kind, *target)) {
    return {};
  }
  if (target->kind == NativeReactiveRead::Kind::RepeatedSignalSum) {
    return {
        .kind = target->kind,
        .repetitions = static_cast<std::uint16_t>(target->operand),
        .slot = target->slot,
    };
  }
  if (target->kind == NativeReactiveRead::Kind::ComputedArrayElement) {
    const auto capture_slot = static_cast<std::uint32_t>(target->operand);
    const auto index = Heap::LoadField(*reader, capture_slot).AsInteger();
    if (!std::in_range<std::uint32_t>(index)) {
      return {};
    }
    return {.kind = target->kind, .slot = static_cast<std::uint32_t>(index)};
  }
  const auto operand =
      target->operand_kind == NativeReactiveRead::OperandKind::Capture
          ? Heap::LoadField(*reader, static_cast<std::uint32_t>(target->operand)).AsDouble()
          : std::bit_cast<double>(target->operand);
  return {.kind = target->kind, .slot = target->slot, .operand = operand};
}

bool IsReadyComputedReader(Value read,
                           const HeapObject& environment,
                           const ReactiveDependency* record) noexcept {
  if (record == nullptr || record->kind != ReactiveDependencyKind::Computed ||
      record->next != nullptr) {
    return false;
  }
  const auto* reader = BoundReadClosure(read, environment);
  const auto* plan = MatchFixedReader(reader, *record);
  return plan != nullptr && plan->kind == NativeReactiveRead::Kind::ComputedField;
}

void BindWatchCounter(ReactiveObserver& watch,
                      const HeapObject& closure,
                      const NativeReactiveRead& plan) noexcept {
  auto& environment = *watch.evaluate.state;
  const auto* reader = BoundReadClosure(Heap::LoadField(closure, 0), environment);
  if (reader == nullptr ||
      (plan.slot != kNoNativeIndex && Heap::NativeFunctionIndex(*reader) != plan.slot)) {
    return;
  }
  const auto* record = DependencyHead(*watch.computation);
  if (record == nullptr || record->next != nullptr) {
    return;
  }
  const auto* read = MatchFixedReader(reader, *record);
  if (read == nullptr || read->kind != NativeReactiveRead::Kind::ComputedField) {
    return;
  }
  const auto slots = std::bit_cast<NativeReactiveRead::CounterSlots>(plan.operand);
  watch.watch_counter = ReadyGlobal(environment, slots.object);
  watch.watch_counter_slot = slots.value;
}

std::optional<BoundReaderSum> BindReaderSum(const HeapObject& closure,
                                            const NativeReactiveRead& plan,
                                            const ReactiveObserver& observer) noexcept {
  auto* receiver = Heap::LoadField(closure, 0).AsObjectOrNull();
  if (receiver == nullptr) {
    return std::nullopt;
  }
  auto* array = Heap::LoadField(*receiver, plan.slot).AsObjectOrNull();
  const auto counter_slots = std::bit_cast<NativeReactiveRead::CounterSlots>(plan.operand);
  auto* counter = Heap::LoadField(*receiver, counter_slots.object).AsObjectOrNull();
  if (array == nullptr || counter == nullptr || Heap::ArrayLength(*array) != 2) {
    return std::nullopt;
  }
  const auto& layout = *Heap::ArrayTypeOf(*array);
  if (!IsObjectArray(layout)) {
    return std::nullopt;
  }
  const auto readers = ElementSlots<HeapObject*>(internal::ElementBytes(*array, layout, 2));
  BoundReaderSum sum{
      .array = array,
      .layout = &layout,
      .counter = counter,
      .counter_slot = counter_slots.value,
      .readers = {},
      .records = {},
      .slots = {},
  };
  auto* record = DependencyHead(*observer.computation);
  for (std::size_t i = 0; i < readers.size(); ++i) {
    const auto* reader = BoundReadClosure(Value::Object(readers[i]), *observer.evaluate.state);
    if (record == nullptr) {
      return std::nullopt;
    }
    const auto* read = MatchFixedReader(reader, *record);
    if (read == nullptr) {
      return std::nullopt;
    }
    sum.readers[i] = reader;
    sum.records[i] = record;
    sum.slots[i] = read->IsSignalRead() ? read->slot : kNoNativeIndex;
    record = record->next;
  }
  return record == nullptr ? std::optional(sum) : std::nullopt;
}

bool CanJoinValidationSegment(const ReactiveObserver& observer) noexcept {
  const auto state = reactive_internal::ReadComputedState(*observer.computation);
  return !state.HasFlag(ComputedState::Flag::ValidationSegment) &&
         !state.HasFlag(ComputedState::Flag::ListWatch) && observer.dependency_count == 1 &&
         state.has_successful_cache() && state.invalidation() == ReactiveInvalidation::Clean &&
         !state.HasFlag(ComputedState::Flag::Computing);
}

bool CanBindValidationRead(const ReactiveObserver& observer,
                           const ReactiveObserver& watch) noexcept {
  return observer.evaluate.state == watch.evaluate.state && observer.binding == nullptr &&
         CanJoinValidationSegment(observer);
}

ReactiveObserver* SingleComputedInput(const ReactiveObserver& observer) noexcept {
  const auto* record = DependencyHead(*observer.computation);
  const auto& input = *record;
  if (record->kind != ReactiveDependencyKind::Computed || input.next != nullptr ||
      !input.IsLinked()) {
    return nullptr;
  }
  const auto& source = *record->source;
  return source.subscribers.values().size() == 1 ? ComputationObserver(*source.owner) : nullptr;
}

}  // namespace

void reactive_internal::BindGlobalSignalSum(Heap& heap, HeapObject& computation) noexcept {
  const auto& getter = *Read(computation, CellField::Function).AsObject();
  auto* borrowed_state = Read(computation, CellField::BorrowedGetterState).AsObjectOrNull();
  const auto* function = borrowed_state == nullptr ? Heap::CallableFunction(getter)
                                                   : &BorrowedGetter(computation, *borrowed_state);
  if (function == nullptr || function->reactive_read == nullptr) {
    return;
  }
  const auto storage =
      borrowed_state == nullptr ? GetterStorage::Closure : GetterStorage::CapturedReceiver;
  auto* environment = borrowed_state == nullptr ? Heap::NativeEnvironment(getter) : borrowed_state;
  const auto target = ResolveReadPlan(getter, function->reactive_read, environment, storage);
  if (!target || target->plan->kind != NativeReactiveRead::Kind::GlobalSignalSum) {
    return;
  }
  const auto* plan = target->plan;
  const auto* global = ReadyGlobal(*environment, static_cast<std::uint32_t>(plan->operand));
  auto* array = global == nullptr ? nullptr : global->AsObjectOrNull();
  const auto* layout = array == nullptr ? nullptr : Heap::ArrayTypeOf(*array);
  if (layout != nullptr && IsObjectArray(*layout)) {
    // getter 保活程序状态；不可变全局槽保活数组，元素及其缓冲区仍可变化。
    Store(heap, computation, CellField::GlobalSignalSumArray, EncodePointer(array));
    Store(heap, computation, CellField::GlobalSignalSumPlan, EncodePointer(plan));
  }
}

ReactiveWatchDelivery::ReactiveWatchDelivery(const std::optional<ExecutionContext>& context,
                                             std::weak_ptr<FutureTaskRun> run) noexcept
    : context(context), run(std::move(run)) {}

ReactiveObserver::ReactiveObserver(HeapObject& computation, HeapObject* subscription) noexcept
    : computation(&computation), subscription(subscription) {}

void ReactiveObserver::BindRead() noexcept {
  evaluate = {};
  reads_ready_computed = false;
  fixed_read = {};
  watch_counter = nullptr;
  reader_sum = nullptr;
  reader_reduction = nullptr;
  const auto read = Read(*computation, CellField::Function);
  if (auto* state = Read(*computation, CellField::BorrowedGetterState).AsObjectOrNull()) {
    const auto& function = BorrowedGetter(*computation, *state);
    evaluate = {.state = state, .target = {}, .function = &function};
    fixed_read = BindFixedRead(*read.AsObject(), *function.reactive_read, *this,
                               GetterStorage::CapturedReceiver);
    return;
  }
  auto* getter = read.AsObject();
  auto* environment = Heap::NativeEnvironment(*getter);
  if (environment == nullptr) {
    return;
  }
  auto origin = NativeInstance::BorrowRooted(*environment);
  const auto resolved = ResolveNativeInvocation(origin, getter);
  if (!resolved) {
    return;
  }
  evaluate = *resolved;
  // 列表观察每波均须经过完整读取与批次准备。
  if (reactive_internal::ReadComputedState(*computation).HasFlag(ComputedState::Flag::ListWatch)) {
    return;
  }
  const auto* plan = evaluate.function->reactive_read;
  const auto* closure = BoundReadClosure(read, *environment);
  if (plan == nullptr || closure == nullptr) {
    return;
  }
  if (plan->IsFixedRead() || plan->kind == NativeReactiveRead::Kind::ForwardedField ||
      plan->kind == NativeReactiveRead::Kind::ReaderAdd) {
    fixed_read = BindFixedRead(*closure, *plan, *this);
  } else if (subscription != nullptr && plan->kind == NativeReactiveRead::Kind::ConstantAfterCall) {
    reads_ready_computed = IsReadyComputedReader(Heap::LoadField(*closure, 0), *environment,
                                                 DependencyHead(*computation));
  } else if (subscription != nullptr && plan->kind == NativeReactiveRead::Kind::CountedWatchRead) {
    BindWatchCounter(*this, *closure, *plan);
  }
}

ReactiveGraph::~ReactiveGraph() {
  Shutdown();
  isolate_->heap().FreeNative(static_cast<void*>(invalidation_storage_));
}

std::expected<ReactiveObserver*, ExecutionStatus> ReactiveGraph::CreateObserver(
    HeapObject& computation,
    HeapObject* subscription,
    std::optional<ReactiveListWatchLayouts> list) {
  auto& heap = isolate_->heap();
  const auto* closure = Read(computation, CellField::Function).AsObject();
  ReactiveObserver prepared(computation, subscription);
  prepared.BindRead();
  const auto* function = subscription == nullptr ? prepared.evaluate.function : nullptr;
  const auto* read = function == nullptr ? nullptr : function->reactive_read;
  auto* environment = prepared.evaluate.state;
  const auto bound_sum = read != nullptr && read->kind == NativeReactiveRead::Kind::CountedReaderSum
                             ? BindReaderSum(*closure, *read, prepared)
                             : std::nullopt;
  const auto storage = Read(computation, CellField::BorrowedGetterState).IsNull()
                           ? GetterStorage::Closure
                           : GetterStorage::CapturedReceiver;
  const auto reduction = ResolveReadPlan(*closure, read, environment, storage);
  const auto bound = reduction && reduction->plan->kind == NativeReactiveRead::Kind::GlobalReaderSum
                         ? BindReaderReduction(computation, *environment, *reduction->plan)
                         : std::nullopt;
  const auto sum_bytes = bound_sum ? sizeof(BoundReaderSum) : 0;
  const auto computed_bytes = bound ? sizeof(BoundReaderReduction) : sum_bytes;
  const auto list_bytes = list ? sizeof(ReactiveListWatch) : 0;
  const auto extra =
      subscription != nullptr ? sizeof(ReactiveWatchDelivery) + list_bytes : computed_bytes;
  auto* memory = heap.AllocateNative(sizeof(ReactiveObserver) + extra);
  if (memory == nullptr) {
    return std::unexpected(ExecutionStatus::OutOfMemory);
  }
  auto* node = std::construct_at(static_cast<ReactiveObserver*>(memory), prepared);
  if (subscription != nullptr) {
    static_assert(alignof(ReactiveObserver) >= alignof(ReactiveWatchDelivery));
    auto& scheduler = isolate_->scheduler();
    auto* delivery = std::construct_at(StorageAfter<ReactiveWatchDelivery>(*node),
                                       scheduler.context(), scheduler.run_);
    if (list) {
      static_assert(alignof(ReactiveWatchDelivery) >= alignof(ReactiveListWatch));
      delivery->list = std::construct_at(StorageAfter<ReactiveListWatch>(*delivery), *list);
    }
    ++watch_count_;
  }
  if (bound_sum) {
    static_assert(alignof(ReactiveObserver) >= alignof(BoundReaderSum));
    node->reader_sum = std::construct_at(StorageAfter<BoundReaderSum>(*node), *bound_sum);
  }
  if (bound) {
    // 分配期间常量数组和当前计算分别保活 reader 与依赖记录。
    static_assert(alignof(ReactiveObserver) >= alignof(BoundReaderReduction));
    node->reader_reduction = std::construct_at(StorageAfter<BoundReaderReduction>(*node), *bound);
  }
  node->activation = activation_;
  Store(heap, computation, CellField::ValidationData, Value::Null());
  Store(heap, computation, CellField::Observer, EncodePointer(node));
  auto state = reactive_internal::ReadComputedState(computation);
  state.SetInvalidation(ReactiveInvalidation::Clean);
  if (subscription != nullptr) {
    state.SetFlag(ComputedState::Flag::Watch);
  }
  reactive_internal::StoreComputedState(heap, computation, state);
  internal::PrependIntrusive(*node, observers_, &ReactiveObserver::next,
                             &ReactiveObserver::previous);
  ++observer_count_;
  return node;
}

std::expected<void, ExecutionStatus> ReactiveGraph::AddEdge(ReactiveObserver& node,
                                                            ReactiveDependency& record,
                                                            ReactiveObserver*& work) {
  auto& source = *record.source->owner;
  const bool computed = record.kind == ReactiveDependencyKind::Computed;
  auto* upstream = computed ? ComputationObserver(source) : nullptr;
  const bool new_upstream = computed && upstream == nullptr;
  if (new_upstream) {
    const auto created = CreateObserver(source, nullptr);
    if (!created) {
      return std::unexpected(created.error());
    }
    upstream = *created;
    upstream->work_next = work;
    work = upstream;
  }
  if (ValidationSegmentHead(*node.computation) != nullptr) {
    ExpandValidationSegment(node);
  }
  if (upstream != nullptr && ValidationSegmentHead(source) != nullptr) {
    ExpandValidationSegment(*upstream);
  }
  const auto linked = ReactiveSources::Link(isolate_->heap(), *node.computation, record);
  if (!linked) {
    return linked;
  }
  record.activation = activation_;
  ++node.dependency_count;
  ++edge_count_;
  ++topology_revision_;
  if (new_upstream) {
    upstream->observation_edge = &record;
  }
  return {};
}

std::expected<void, ExecutionStatus> ReactiveGraph::PrepareEdges(
    ReactiveObserver& root,
    ExecutionStatus status,
    DependencyPreparation preparation) {
  MaterializeDependencyEpochs(isolate_->heap(), *root.computation);
  ReactiveObserver* work = &root;
  while (work != nullptr) {
    auto& node = *work;
    work = node.work_next;
    node.work_next = nullptr;
    const bool incremental = &node == &root && preparation == DependencyPreparation::New;
    for (auto* record = incremental ? std::exchange(node.pending_dependencies, nullptr)
                                    : DependencyHead(*node.computation);
         record != nullptr;) {
      const auto& dependency = *record;
      auto* next = incremental ? dependency.pending_next : dependency.next;
      if (dependency.IsLinked() ||
          (&node == &root && !IsRetainedDependency(*node.computation, *record, status))) {
        record = next;
        continue;
      }
      const auto added = AddEdge(node, *record, work);
      if (!added) {
        return added;
      }
      record = next;
    }
  }
  return {};
}

std::expected<void, ExecutionStatus> ReactiveGraph::ActivateWatch(
    HeapObject& computation,
    HeapObject& subscription,
    std::optional<ReactiveListWatchLayouts> list) {
  ++active_preparations_;
  ++activation_;
  const auto created = CreateObserver(computation, &subscription, list);
  if (!created) {
    --active_preparations_;
    Reconcile();
    return std::unexpected(created.error());
  }
  const auto prepared =
      PrepareEdges(**created, ExecutionStatus::Returned, DependencyPreparation::All);
  if (!prepared) {
    RollbackActivation();
  } else {
    ReserveInvalidationPlans();
  }
  --active_preparations_;
  Reconcile();
  if (prepared) {
    BindValidationSegment(**created);
    const auto owned = AttachReactiveSubscription(*isolate_, subscription);
    if (!owned) {
      Dispose(subscription);
      return owned;
    }
    if (list) {
      Queue(**created);
    }
  }
  return prepared;
}

std::expected<void, ExecutionStatus> ReactiveGraph::ActivateBinding(HeapObject& computation,
                                                                    HeapObject& subscription,
                                                                    ReactiveBindingState& state) {
  const auto activated = ActivateWatch(computation, subscription);
  if (!activated) {
    return activated;
  }
  auto& node = *ComputationObserver(computation);
  node.binding = &state;
  ++topology_revision_;
  reactive_internal::SetComputedFlag(isolate_->heap(), computation, ComputedState::Flag::Binding);
  state.Retain();
  const auto& delivery = node.delivery();
  state.context = delivery.context;
  state.run = delivery.run;
  Queue(node);
  return {};
}

std::expected<void, ExecutionStatus> ReactiveGraph::PrepareDependencies(ReactiveObserver& node,
                                                                        ExecutionStatus status) {
  if (node.subscription == nullptr &&
      reactive_internal::ReadComputedState(*node.computation).HasFlag(ComputedState::Flag::Watch)) {
    return {};
  }
  ++active_preparations_;
  ++activation_;
  const auto prepared = PrepareEdges(node, status, DependencyPreparation::New);
  if (!prepared) {
    RollbackActivation();
  } else {
    ReserveInvalidationPlans();
  }
  --active_preparations_;
  Reconcile();
  return prepared;
}

void ReactiveGraph::RemoveEdge(ReactiveDependency& record) noexcept {
  auto& consumer = *ComputationObserver(ReactiveSources::Consumer(record));
  consumer.reads_ready_computed = false;
  consumer.watch_counter = nullptr;
  consumer.reader_sum = nullptr;
  consumer.reader_reduction = nullptr;
  const bool computed = record.kind == ReactiveDependencyKind::Computed;
  auto* upstream = computed ? ComputationObserver(*record.source->owner) : nullptr;
  if (ValidationSegmentHead(*consumer.computation) != nullptr) {
    ExpandValidationSegment(consumer);
  }
  if (upstream != nullptr && ValidationSegmentHead(*upstream->computation) != nullptr) {
    ExpandValidationSegment(*upstream);
  }
  ReactiveSources::Unlink(isolate_->heap(), record);
  --consumer.dependency_count;
  --edge_count_;
  ++topology_revision_;
  if (upstream != nullptr &&
      (upstream->observation_edge == nullptr || upstream->observation_edge == &record)) {
    upstream->observation_edge = nullptr;
    ScheduleReconciliation(*upstream);
  }
}

void ReactiveGraph::RemoveDependencies(ReactiveObserver& node) noexcept {
  auto* record = DependencyHead(*node.computation);
  while (record != nullptr) {
    auto& dependency = *record;
    auto* current = record;
    record = dependency.next;
    if (dependency.IsLinked()) {
      RemoveEdge(*current);
    }
  }
}

void ReactiveGraph::ReleaseObserver(ReactiveObserver& node) noexcept {
  RemoveDependencies(node);
  internal::UnlinkIntrusive(node, &ReactiveObserver::reconcile_next,
                            &ReactiveObserver::reconcile_previous);
  if (node.pending_previous != nullptr && node.pending_next == nullptr) {
    pending_tail_ = node.pending_previous;
  }
  internal::UnlinkIntrusive(node, &ReactiveObserver::pending_next,
                            &ReactiveObserver::pending_previous);
  if (node.prepared_previous != nullptr && node.prepared_next == nullptr) {
    prepared_tail_ = node.prepared_previous;
  }
  internal::UnlinkIntrusive(node, &ReactiveObserver::prepared_next,
                            &ReactiveObserver::prepared_previous);
  internal::UnlinkIntrusive(node, &ReactiveObserver::next, &ReactiveObserver::previous);
  auto& heap = isolate_->heap();
  auto& cell = *node.computation;
  auto state = reactive_internal::ReadComputedState(cell);
  const auto epoch = isolate_->reactivity().validation_epoch();
  const auto dormant_epoch =
      state.invalidation() == ReactiveInvalidation::Clean ? epoch : epoch - 1;
  // 活跃期间只依靠图状态，断开订阅后将该状态交给休眠缓存的世代检查。
  Store(heap, cell, CellField::ValidationData, reactive_internal::EncodeCounter(dormant_epoch));
  const bool is_watch = state.HasFlag(ComputedState::Flag::Watch);
  state.SetInvalidation(ReactiveInvalidation::Dormant);
  state.ClearFlag(ComputedState::Flag::Binding);
  state.ClearFlag(ComputedState::Flag::Watch);
  state.ClearFlag(ComputedState::Flag::ListWatch);
  reactive_internal::StoreComputedState(heap, cell, state);
  Store(heap, cell, CellField::Observer, Value::Null());
  if (node.binding != nullptr) {
    RetireBinding(*node.binding);
  }
  if (is_watch) {
    auto& delivery = node.delivery();
    if (delivery.list != nullptr) {
      std::destroy_at(delivery.list);
    }
    std::destroy_at(&delivery);
    --watch_count_;
  }
  std::destroy_at(&node);
  heap.FreeNative(&node);
  --observer_count_;
}

void ReactiveGraph::RollbackActivation() noexcept {
  for (auto* node = observers_; node != nullptr; node = node->next) {
    auto* record = DependencyHead(*node->computation);
    while (record != nullptr) {
      auto& dependency = *record;
      auto* current = record;
      record = dependency.next;
      if (dependency.IsLinked() && dependency.activation == activation_) {
        RemoveEdge(*current);
      }
    }
  }
  auto* node = observers_;
  while (node != nullptr) {
    auto* next = node->next;
    if (node->activation == activation_) {
      ReleaseObserver(*node);
    }
    node = next;
  }
}

void ReactiveGraph::ScheduleReconciliation(ReactiveObserver& node) noexcept {
  if (node.reconcile_previous == nullptr) {
    internal::PrependIntrusive(node, reconcile_, &ReactiveObserver::reconcile_next,
                               &ReactiveObserver::reconcile_previous);
  }
}

void ReactiveGraph::CollectUnobservedRegion(ReactiveObserver& root) noexcept {
  const auto epoch = ++traversal_;
  root.traversal = epoch;
  root.component_next = nullptr;
  root.work_next = nullptr;
  root.reconciliation_input = nullptr;
  auto* component = &root;
  auto* work = &root;
  bool observed = false;
  while (work != nullptr) {
    auto& current = *work;
    work = current.work_next;
    current.work_next = nullptr;
    if (current.subscription != nullptr || current.executing) {
      // 从真实订阅沿查找路径重新接回失联的节点。以后切断这条路径上的边仍会触发回收。
      auto* reachable = &current;
      while (auto* edge = reachable->reconciliation_input) {
        reachable = ComputationObserver(*edge->source->owner);
        reachable->observation_edge = edge;
      }
      observed = true;
      break;
    }
    for (const auto entry : ComputationSource(*current.computation).subscribers.live_values()) {
      auto& consumer = *ComputationObserver(*entry.consumer);
      if (consumer.traversal != epoch) {
        consumer.traversal = epoch;
        consumer.reconciliation_input = entry.record;
        consumer.work_next = work;
        work = &consumer;
        consumer.component_next = component;
        component = &consumer;
      }
    }
  }
  while (component != nullptr) {
    auto& current = *component;
    component = current.component_next;
    current.component_next = nullptr;
    current.work_next = nullptr;
    current.reconciliation_input = nullptr;
    if (!observed) {
      ReleaseObserver(current);
    }
  }
}

void ReactiveGraph::Reconcile() noexcept {
  // GC 可以在摘边/激活尚未完成时移除旧根；最外层准备退出后立即消费延后退订。
  if (active_preparations_ != 0) {
    return;
  }
  while (reconcile_ != nullptr) {
    auto* root = reconcile_;
    internal::UnlinkIntrusive(*root, &ReactiveObserver::reconcile_next,
                              &ReactiveObserver::reconcile_previous);
    if (root->subscription != nullptr || root->executing) {
      continue;
    }
    if (ComputationSource(*root->computation).subscribers.IsEmpty()) {
      ReleaseObserver(*root);
      continue;
    }
    CollectUnobservedRegion(*root);
  }
}

template <class Enqueue>
void ReactiveGraph::EnqueueWork(Enqueue enqueue) noexcept {
  // 同一轮失效可能加入大量候选，只向调度器发布首次入队；调度器统一处理排空期间的通知。
  const bool needs_wakeup = !HasQueuedWork();
  enqueue();
  if (needs_wakeup) {
    isolate_->scheduler().NotifyHostOnOwner(FutureScheduler::WakeupReason::Microtask);
  }
}

void ReactiveGraph::Queue(ReactiveObserver& node) noexcept {
  if (node.subscription == nullptr || node.pending_previous != nullptr) {
    return;
  }
  EnqueueWork([&] {
    node.pending_previous = pending_tail_;
    *pending_tail_ = &node;
    pending_tail_ = &node.pending_next;
    auto& delivery = node.delivery();
    if (delivery.retained.front().IsNull()) {
      // dispose 会清空订阅字段；执行中的计算仍须独立保根到回调与安全点完全退出。
      delivery.retained = {Value::Object(node.subscription), Value::Object(node.computation)};
      auto& heap = isolate_->heap();
      if (heap.IsCollecting()) {
        heap.WriteRootBarrier(delivery.retained);
      }
    }
  });
}

void ReactiveGraph::BindValidationSegment(ReactiveObserver& watch) noexcept {
  watch.reconsider_validation_segment = false;
  if (!CanJoinValidationSegment(watch)) {
    return;
  }
  using Kind = NativeReactiveRead::Kind;
  auto* const tail = SingleComputedInput(watch);
  auto* head = tail;
  while (head != nullptr && head->fixed_read.kind == Kind::ComputedAdd &&
         CanBindValidationRead(*head, watch)) {
    head = SingleComputedInput(*head);
  }
  const bool additions =
      head != nullptr && head != tail && CanBindValidationRead(*head, watch) &&
      (head->fixed_read.kind == Kind::Signal || head->fixed_read.kind == Kind::SignalAdd);
  if (!additions) {
    auto* endpoint = tail;
    while (endpoint != nullptr && CanJoinValidationSegment(*endpoint) &&
           endpoint->fixed_read.kind != Kind::Cutoff) {
      endpoint = SingleComputedInput(*endpoint);
    }
    if (endpoint == nullptr || endpoint == tail || !CanBindValidationRead(*endpoint, watch)) {
      return;
    }
    head = SingleComputedInput(*endpoint);
    if (head == nullptr || !CanBindValidationRead(*head, watch) ||
        head->fixed_read.kind != Kind::Signal) {
      return;
    }
  }
  // 固定加法链逐层发布版本；常量截断链只确认共享缓存。两者沿原订阅顺序排队。
  head->validation_watch = &watch;
  ++topology_revision_;
  head->validation_adds_operand = additions;
  auto& heap = isolate_->heap();
  std::size_t distance = 0;
  for (auto* node = &watch;; node = SingleComputedInput(*node)) {
    node->validation_distance = distance++;
    auto& cell = *node->computation;
    Store(heap, cell, CellField::ValidationData, EncodePointer(head));
    reactive_internal::SetComputedFlag(heap, cell, ComputedState::Flag::ValidationSegment);
    if (node == head) {
      break;
    }
  }
}

void ReactiveGraph::ExpandValidationSegment(ReactiveObserver& member) noexcept {
  ++topology_revision_;
  auto& head = *ValidationSegmentHead(*member.computation);
  auto& watch = *head.validation_watch;
  auto& heap = isolate_->heap();
  for (auto* node = &head;;) {
    const bool pending = node->HasPendingValidation(head);
    auto& cell = *node->computation;
    Store(heap, cell, CellField::ValidationData, Value::Null());
    auto state = reactive_internal::ReadComputedState(cell);
    state.ClearFlag(ComputedState::Flag::ValidationSegment);
    if (node != &head && pending && state.invalidation() == ReactiveInvalidation::Clean) {
      state.SetInvalidation(ReactiveInvalidation::Pending);
    }
    reactive_internal::StoreComputedState(heap, cell, state);
    if (node == &watch) {
      break;
    }
    auto& consumer = *ComputationSource(cell).subscribers.values().front().consumer;
    node = ComputationObserver(consumer);
  }
  head.validation_watch = nullptr;
  head.validation_next = nullptr;
  head.validation_adds_operand = false;
  watch.reconsider_validation_segment = true;
}

void ReactiveGraph::ReserveInvalidationPlans() noexcept {
  if (observer_count_ < kMinInvalidationPlanSize || observer_count_ > kMaxInvalidationPlanSize ||
      (observer_count_ <= invalidation_capacity_ && watch_count_ <= invalidation_watch_capacity_)) {
    return;
  }
  const auto capacity = std::bit_ceil(observer_count_);
  auto& heap = isolate_->heap();
  // 只在允许分配的订阅准备阶段取得工作区。信号写入期间只借用，不触发 GC。
  const auto watch_capacity = std::bit_ceil(std::max<std::size_t>(watch_count_, 1));
  const auto stride = capacity + watch_capacity;
  auto* storage = static_cast<HeapObject**>(
      heap.AllocateNative(stride * kInvalidationPlans * sizeof(HeapObject*)));
  if (storage != nullptr) {
    heap.FreeNative(static_cast<void*>(invalidation_storage_));
    invalidation_storage_ = storage;
    invalidation_capacity_ = capacity;
    invalidation_watch_capacity_ = watch_capacity;
    invalidation_plans_ = {};
  }
}

void ReactiveGraph::BuildInvalidationPlan(const ReactiveSourceRecord& source,
                                          InvalidationPlan& plan,
                                          InvalidationPlanStorage storage) noexcept {
  const auto traversal = ++traversal_;
  ReactiveObserver* work = nullptr;
  bool eligible = true;
  const auto append = [&](const ReactiveSubscribers& subscribers) {
    for (const auto& edge : subscribers.live_values()) {
      auto* cell = edge.consumer;
      auto& consumer = *ComputationObserver(*cell);
      if (consumer.traversal == traversal) {
        continue;
      }
      consumer.traversal = traversal;
      std::construct_at(&storage.cells[plan.size++], cell);
      if (ValidationSegmentHead(*cell) != nullptr || consumer.binding != nullptr) {
        eligible = false;
      }
      if (consumer.subscription != nullptr) {
        std::construct_at(&storage.watches[plan.watch_count++], cell);
      } else {
        consumer.work_next = work;
        work = &consumer;
      }
    }
  };
  append(source.subscribers);
  plan.direct_count = plan.size;
  while (work != nullptr) {
    auto& node = *work;
    work = std::exchange(node.work_next, nullptr);
    append(ComputationSource(*node.computation).subscribers);
  }
  if (!eligible || plan.size < kMinInvalidationPlanSize) {
    plan.size = 0;
  }
  plan.initialized = true;
}

ReactiveGraph::InvalidationReplay ReactiveGraph::ReplayInvalidation(
    const ReactiveSourceRecord& source) noexcept {
  constexpr auto kMiss = InvalidationReplay::NeedsTraversal;
  if (observer_count_ > invalidation_capacity_ || watch_count_ > invalidation_watch_capacity_ ||
      active_preparations_ != 0 || HasQueuedWork() || prepared_ != nullptr || delivering_) {
    return kMiss;
  }
  const auto identity = source.stamp.identity;
  const auto slot = identity % kInvalidationPlans;
  auto& plan = invalidation_plans_[slot];
  if (plan.source != identity || plan.revision != topology_revision_) {
    plan = {.source = identity, .revision = topology_revision_};
    // 只为同一结构中重复写入的源建表。
    return kMiss;
  }
  const auto stride = invalidation_capacity_ + invalidation_watch_capacity_;
  const auto storage = std::span(invalidation_storage_, stride * kInvalidationPlans);
  const auto slots = storage.subspan(slot * stride, stride);
  const auto cells = slots.first(invalidation_capacity_);
  const auto watches = slots.last(invalidation_watch_capacity_);
  if (!plan.initialized) {
    BuildInvalidationPlan(source, plan, {.cells = cells, .watches = watches});
  }
  if (plan.size == 0) {
    return kMiss;
  }
  const auto targets = cells.first(plan.size);
  if (targets.size() <= kSmallInvalidationPlanSize) {
    return ReplaySmallInvalidation(plan,
                                   {.cells = targets, .watches = watches.first(plan.watch_count)});
  }
  auto& heap = isolate_->heap();
  if (std::ranges::any_of(targets, [](const HeapObject* cell) {
        return reactive_internal::ReadComputedState(*cell).invalidation() !=
               ReactiveInvalidation::Clean;
      })) {
    return kMiss;
  }
  const auto mark = [&](std::span<HeapObject* const> destinations,
                        ReactiveInvalidation invalidation) {
    for (auto* cell : destinations) {
      auto state = reactive_internal::ReadComputedState(*cell);
      state.SetInvalidation(invalidation);
      reactive_internal::StoreComputedState(heap, *cell, state);
    }
  };
  mark(targets.first(plan.direct_count), ReactiveInvalidation::Dirty);
  mark(targets.subspan(plan.direct_count), ReactiveInvalidation::Pending);
  for (auto* cell : watches.first(plan.watch_count)) {
    Queue(*ComputationObserver(*cell));
  }
  return InvalidationReplay::Applied;
}

ReactiveGraph::InvalidationReplay ReactiveGraph::ReplaySmallInvalidation(
    const InvalidationPlan& plan,
    InvalidationPlanStorage storage) noexcept {
  auto& heap = isolate_->heap();
  std::size_t index = 0;
  for (; index < storage.cells.size(); ++index) {
    auto& cell = *storage.cells[index];
    auto state = reactive_internal::ReadComputedState(cell);
    if (state.invalidation() != ReactiveInvalidation::Clean) {
      break;
    }
    state.SetInvalidation(index < plan.direct_count ? ReactiveInvalidation::Dirty
                                                    : ReactiveInvalidation::Pending);
    reactive_internal::StoreComputedState(heap, cell, state);
  }
  if (index != storage.cells.size()) {
    // 排队与保根尚未开始，回放只改写了原本干净的前缀。
    for (auto* cell : storage.cells.first(index)) {
      auto state = reactive_internal::ReadComputedState(*cell);
      state.SetInvalidation(ReactiveInvalidation::Clean);
      reactive_internal::StoreComputedState(heap, *cell, state);
    }
    return InvalidationReplay::NeedsTraversal;
  }
  for (auto* cell : storage.watches) {
    Queue(*ComputationObserver(*cell));
  }
  return InvalidationReplay::Applied;
}

[[clang::always_inline]] void ReactiveGraph::InvalidateSubscribers(
    const ReactiveSubscribers& subscribers,
    ReactiveInvalidation invalidation,
    ReactiveObserver*& work) noexcept {
  auto& heap = isolate_->heap();
  for (const auto entry : subscribers.live_values()) {
    auto& cell = *entry.consumer;
    auto state = reactive_internal::ReadComputedState(cell);
    const auto previous = state.invalidation();
    if (state.HasFlag(ComputedState::Flag::Binding)) {
      ComputationObserver(cell)->binding->dirty = true;
    }
    if (previous == ReactiveInvalidation::Clean) {
      state.SetInvalidation(invalidation);
      reactive_internal::StoreComputedState(heap, cell, state);
      auto* consumer = ComputationObserver(cell);
      if (state.HasFlag(ComputedState::Flag::Watch)) {
        // 订阅私有的计算单元没有下游。
        Queue(*consumer);
      } else {
        consumer->work_next = work;
        work = consumer;
      }
    } else if (invalidation == ReactiveInvalidation::Dirty &&
               previous != ReactiveInvalidation::Dirty) {
      state.SetInvalidation(ReactiveInvalidation::Dirty);
      reactive_internal::StoreComputedState(heap, cell, state);
    }
  }
}

void ReactiveGraph::Invalidate(const ReactiveSourceRecord& source) noexcept {
  if (source.subscribers.IsEmpty() || (invalidation_storage_ != nullptr &&
                                       ReplayInvalidation(source) == InvalidationReplay::Applied)) {
    return;
  }
  ReactiveObserver* work = nullptr;
  auto& heap = isolate_->heap();
  InvalidateSubscribers(source.subscribers, ReactiveInvalidation::Dirty, work);
  while (work != nullptr) {
    auto& current = *work;
    work = current.work_next;
    current.work_next = nullptr;
    if (auto* watch = current.validation_watch) {
      current.validation_next = &current;
      if (current.validation_adds_operand) {
        auto& cell = *watch->computation;
        auto state = reactive_internal::ReadComputedState(cell);
        if (state.invalidation() == ReactiveInvalidation::Clean) {
          state.SetInvalidation(ReactiveInvalidation::Pending);
          reactive_internal::StoreComputedState(heap, cell, state);
        }
      }
      if (watch->binding != nullptr) {
        watch->binding->dirty = true;
      }
      Queue(*watch);
    } else {
      InvalidateSubscribers(ComputationSource(*current.computation).subscribers,
                            ReactiveInvalidation::Pending, work);
    }
  }
}

void ReactiveGraph::ConfirmChange(const ReactiveSourceRecord& source,
                                  const HeapObject* pull_consumer) noexcept {
  const auto subscribers = source.subscribers.values();
  auto& heap = isolate_->heap();
  // 唯一消费者正沿本次拉取边消费版本，或正在执行读取它的主体，无需再标脏及排队。
  if (pull_consumer != nullptr && subscribers.size() == 1 &&
      subscribers.front().consumer == pull_consumer) {
    return;
  }
  for (const auto entry : source.subscribers.live_values()) {
    auto& cell = *entry.consumer;
    auto state = reactive_internal::ReadComputedState(cell);
    if (state.invalidation() == ReactiveInvalidation::Pending) {
      state.SetInvalidation(ReactiveInvalidation::Dirty);
      reactive_internal::StoreComputedState(heap, cell, state);
      // 已固定到本波的观察者不能再次插入候选链表；源失效已负责本波排队。
      if (state.HasFlag(ComputedState::Flag::Watch)) {
        auto& consumer = *ComputationObserver(cell);
        if (consumer.prepared_previous == nullptr && !consumer.executing) {
          Queue(consumer);
        }
      }
    }
  }
}

void ReactiveGraph::BeforeSweep() noexcept {
  auto& heap = isolate_->heap();
  auto* node = observers_;
  while (node != nullptr) {
    auto* next = node->next;
    if (!heap.IsMarkedForCurrentCollection(*node->computation) ||
        (node->subscription != nullptr &&
         !heap.IsMarkedForCurrentCollection(*node->subscription))) {
      ReleaseObserver(*node);
    } else {
      if (const auto* sum = node->reader_sum;
          sum != nullptr && (!heap.IsMarkedForCurrentCollection(*sum->readers[0]) ||
                             !heap.IsMarkedForCurrentCollection(*sum->readers[1]))) {
        node->reader_sum = nullptr;
      }
      if (const auto* reduction = node->reader_reduction;
          reduction != nullptr &&
          std::ranges::any_of(reduction->reader_span(), [&heap](const auto* reader) {
            return !heap.IsMarkedForCurrentCollection(*reader);
          })) {
        node->reader_reduction = nullptr;
      }
    }
    node = next;
  }
  Reconcile();
}

void ReactiveGraph::ReleaseRetained(ReactiveObserver& node) noexcept {
  if (node.pending_previous == nullptr && node.prepared_previous == nullptr && !node.executing) {
    node.delivery().retained = {};
  }
}

void ReactiveGraph::TraceQueuedRoots(Heap& heap) const noexcept {
  const auto trace = [&heap](ReactiveObserver& node) {
    for (const auto value : node.delivery().retained) {
      heap.MarkValue(value);
    }
  };
  for (auto* node = pending_; node != nullptr; node = node->pending_next) {
    trace(*node);
  }
  for (auto* node = prepared_; node != nullptr; node = node->prepared_next) {
    trace(*node);
  }
  if (delivering_watch_ != nullptr) {
    trace(*delivering_watch_);
  }
}

void ReactiveGraph::Dispose(HeapObject& subscription) noexcept {
  const auto cell = Read(subscription, WatchStorageField::Computation);
  if (cell.IsNull()) {
    return;
  }
  auto* node = ComputationObserver(*cell.AsObject());
  DetachSubscription(*node);
  Reconcile();
}

void ReactiveGraph::Rebind(HeapObject& subscription, Value read) noexcept {
  auto& computation = *Read(subscription, WatchStorageField::Computation).AsObject();
  auto& node = *ComputationObserver(computation);
  auto& context = isolate_->reactivity();
  if (ValidationSegmentHead(computation) != nullptr) {
    ExpandValidationSegment(node);
  }
  Store(isolate_->heap(), computation, CellField::Function, read);
  reactive_internal::ClearComputedCache(isolate_->heap(), computation);
  node.BindRead();
  ++context.validation_epoch_;
  node.binding->dirty = true;
  Queue(node);
}

void ReactiveGraph::DetachSubscription(ReactiveObserver& node) noexcept {
  auto& subscription = *node.subscription;
  node.subscription = nullptr;
  ScheduleReconciliation(node);
  if (auto* list = node.delivery().list; list != nullptr) {
    list->subscription.reset();
  }
  if (node.binding != nullptr) {
    node.binding->active = false;
    node.binding->effect_pending = false;
  }
  RemoveDependencies(node);
  auto& heap = isolate_->heap();
  UnlinkReactiveSubscription(heap, subscription);
  for (std::uint32_t index = 0; index < static_cast<std::uint32_t>(WatchStorageField::Count);
       ++index) {
    Store(heap, subscription, index, Value::Null());
  }
}

void ReactiveGraph::CloseRun(const FutureTaskRun& run) noexcept {
  for (auto* node = observers_; node != nullptr; node = node->next) {
    if (node->subscription != nullptr && node->delivery().run.lock().get() == &run) {
      DetachSubscription(*node);
    }
  }
  Reconcile();
}

void ReactiveGraph::Shutdown() noexcept {
  shutting_down_ = true;
  while (observers_ != nullptr) {
    if (observers_->subscription != nullptr) {
      DetachSubscription(*observers_);
    }
    ReleaseObserver(*observers_);
  }
  while (retired_ != nullptr) {
    auto* state = retired_;
    retired_ = state->retired_next;
    state->Release();
  }
  retired_tail_ = &retired_;
}

void ReactiveGraph::RetireBinding(ReactiveBindingState& state) noexcept {
  state.active = false;
  state.subscription = Value::Null();
  // 自动取消只释放托管输入；宿主句柄仍阻止销毁所属 Isolate，直到显式 Dispose/析构。
  state.list_subscription.reset();
  if (shutting_down_ || !state.callbacks.cleanup) {
    state.Release();
    return;
  }
  EnqueueWork([&] {
    *retired_tail_ = &state;
    retired_tail_ = &state.retired_next;
  });
}

}  // namespace vela::runtime
