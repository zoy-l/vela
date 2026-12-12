#include "runtime/heap/heap.h"
#include "runtime/reflection/reflection_handle.h"

#include <algorithm>
#include <array>
#include <bit>
#include <cassert>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <expected>
#include <iterator>
#include <limits>
#include <memory>
#include <optional>
#include <span>
#include <utility>
#include <variant>
#include <vector>
#include "base/execution_status.h"
#include "base/inline_layout.h"
#include "runtime/async/future.h"
#include "runtime/exceptions/exception.h"
#include "runtime/heap/array_storage.h"
#include "runtime/heap/block_page_memory.h"
#include "runtime/heap/field_storage.h"
#include "runtime/heap/gc_work_budget.h"
#include "runtime/heap/instance_storage.h"
#include "runtime/heap/intrusive_link_internal.h"
#include "runtime/isolate/external_resources.h"
#include "runtime/isolate/isolate.h"
#include "runtime/reactivity/dependency_storage.h"
#include "runtime/reactivity/graph.h"
#include "runtime/reactivity/list_batch.h"
#include "runtime/reactivity/list_storage.h"
#include "runtime/strings/string.h"
#include "runtime/value/object.h"
#include "runtime/value/value.h"

namespace vela::runtime {
namespace {

// PCRE2 和 yyjson 的释放回调不携带长度，大小必须随分配块保存。
struct alignas(std::max_align_t) NativeHeader final {
  std::size_t size;
};

constexpr std::size_t CommittedHeapPageBytes(std::size_t bytes) noexcept {
  return AlignInline(bytes, internal::kHeapBlockCommitGranularity);
}

// 工作单元限制控制吞吐；时间限额给宿主析构、缺页和慢存储访问留出独立的让出边界。
// 25 us 为 1 ms 停顿目标预留余量；单个原子操作仍须在所属路径拆分。
constexpr auto kStepTimeBudget = std::chrono::microseconds(25);
constexpr std::size_t kObjectsPerSweep = 64;

}  // namespace

RootRange::RootRange(Heap& heap,
                     std::span<const TypeConstraint> types,
                     std::optional<ExternalResourceKind> resource_kind) noexcept
    : heap_(&heap),
      data_(types.data()),
      count_(types.size()),
      kind_(Kind::Types),
      resource_kind_(resource_kind) {
  heap.RegisterRoot(*this);
}

void RootRange::Attach(Heap& heap, const Value* values, std::size_t count) noexcept {
  Detach();
  heap_ = &heap;
  data_ = values;
  count_ = count;
  kind_ = Kind::Values;
  heap_->RegisterRoot(*this);
}

void RootRange::Attach(Heap& heap, const InstanceStorage& fields) noexcept {
  Detach();
  heap_ = &heap;
  data_ = &fields;
  count_ = fields.count;
  kind_ = Kind::InstanceFields;
  heap_->RegisterRoot(*this);
}

void RootRange::AttachStridedValues(Heap& heap, const StridedValues& values) noexcept {
  Detach();
  heap_ = &heap;
  data_ = values.data;
  count_ = values.count;
  stride_ = values.stride;
  kind_ = values.stride == sizeof(Value) ? Kind::Values : Kind::StridedValues;
  heap_->RegisterRoot(*this);
}

Heap::Heap(std::size_t gc_threshold, GcScheduling scheduling, GcStrategy strategy) noexcept
    : major_gc_threshold_(std::max<std::size_t>(gc_threshold, 1)),
      gc_threshold_(major_gc_threshold_),
      minimum_gc_threshold_(gc_threshold_),
      largest_cached_block_(minimum_gc_threshold_ < kDefaultGcThreshold ? kDefaultGcThreshold
                                                                        : kLargestCachedBlock),
      large_block_cache_budget_(2U * (minimum_gc_threshold_ < kDefaultGcThreshold
                                          ? minimum_gc_threshold_
                                          : kLargestCachedBlock)),
      gc_scheduling_(scheduling),
      barrier_state_{.strategy = strategy, .color = {}},
      host_index_(*this),
      local_handles_(*this, next_root_identity_++) {}

Heap::~Heap() {
  DestroyAll();
}

Heap::Heap(Isolate& isolate,
           std::size_t gc_threshold,
           GcScheduling scheduling,
           GcStrategy strategy) noexcept
    : Heap(gc_threshold, scheduling, strategy) {
  isolate_ = &isolate;
}

void* Heap::AllocateExternal(std::size_t bytes, std::size_t replaced_bytes) noexcept {
  if (!CanAllocate(bytes - replaced_bytes)) {
    return nullptr;
  }
  auto* memory = AcquireBlockStorage(SelectBlockClass(bytes));
  if (memory != nullptr) {
    RecordAllocation(bytes);
  }
  return memory;
}

void Heap::RecordExternalAllocation(std::size_t bytes) noexcept {
  committed_bytes_ += bytes;
  RecordAllocation(bytes);
}

void Heap::RecordAllocation(std::size_t bytes) noexcept {
  allocated_bytes_ += bytes;
  allocation_statistics_.bytes += bytes;
  ++allocation_statistics_.count;
  allocation_statistics_.peak_live_bytes =
      std::max(allocation_statistics_.peak_live_bytes, allocated_bytes_);
}

std::expected<void, ExecutionStatus> Heap::ReserveHostMemory(std::size_t bytes) noexcept {
  MaybeCollect(bytes);
  if (!CanAllocate(bytes) || bytes > std::numeric_limits<std::size_t>::max() - committed_bytes_) {
    return std::unexpected(ExecutionStatus::OutOfMemory);
  }
  RecordExternalAllocation(bytes);
  return {};
}

void Heap::ReleaseHostMemory(std::size_t bytes) noexcept {
  allocated_bytes_ -= bytes;
  committed_bytes_ -= bytes;
}

std::byte* Heap::AllocateWorkspace(std::size_t bytes) noexcept {
  spare_workspace_.Protect(bytes);
  MaybeCollect(bytes);
  if (spare_workspace_.storage.size() != bytes) {
    return static_cast<std::byte*>(AllocateExternal(bytes));
  }
  if (!CanAllocate(bytes)) {
    return nullptr;
  }
  RecordAllocation(bytes);
  return spare_workspace_.Take();
}

void Heap::ReleaseWorkspace(std::span<std::byte> storage) noexcept {
  const auto bytes = storage.size();
  if (minimum_gc_threshold_ >= kDefaultGcThreshold && bytes > largest_cached_block_ &&
      bytes <= kLargestCachedWorkspace && bytes >= spare_workspace_.storage.size()) {
    CacheSpareBlock(spare_workspace_, storage);
    return;
  }
  ReleaseExternalStorage(storage.data(), bytes);
}

void* Heap::AllocateNative(std::size_t size) noexcept {
  if (size > std::numeric_limits<std::size_t>::max() - sizeof(NativeHeader)) {
    return nullptr;
  }
  const auto total = size + sizeof(NativeHeader);
  MaybeCollect(total);
  auto* memory = AllocateExternal(total);
  if (memory == nullptr) {
    return nullptr;
  }
  auto* header = std::construct_at(static_cast<NativeHeader*>(memory), total);
  return StorageAfter<std::byte>(*header);
}

void Heap::FreeNative(void* pointer) noexcept {
  if (pointer == nullptr) {
    return;
  }
  auto* header = std::prev(static_cast<NativeHeader*>(pointer));
  const auto bytes = header->size;
  std::destroy_at(header);
  ReleaseExternalStorage(header, bytes);
}

void Heap::FreeNativeBatch(std::span<void* const> pointers) noexcept {
  while (!pointers.empty()) {
    if (pointers.front() == nullptr) {
      pointers = pointers.subspan(1);
      continue;
    }
    auto* first = std::prev(static_cast<NativeHeader*>(pointers.front()));
    const auto block = SelectBlockClass(first->size);
    if (block.index == kSizeClasses.size()) {
      FreeNative(pointers.front());
      pointers = pointers.subspan(1);
      continue;
    }
    const auto address = std::bit_cast<std::uintptr_t>(first) & internal::kHeapBlockPageMask;
    auto& page = *std::bit_cast<BlockPage*>(address);
    auto* free = page.free_blocks;
    std::size_t count = 0;
    std::size_t bytes = 0;
    auto* header = first;
    while (true) {
      bytes += header->size;
      void* storage = header;
      std::destroy_at(header);
      free = std::construct_at(static_cast<FreeBlock*>(storage), free);
      ++count;
      if (count == pointers.size() || pointers[count] == nullptr) {
        break;
      }
      header = std::prev(static_cast<NativeHeader*>(pointers[count]));
      if ((std::bit_cast<std::uintptr_t>(header) & internal::kHeapBlockPageMask) != address) {
        break;
      }
    }
    // 同页的原生缓存只更新一次计数与空闲链；请求字节和池化槽字节保持各自核算。
    allocated_bytes_ -= bytes;
    ReleasePooledSlots(page, block, count, free);
    pointers = pointers.subspan(count);
  }
}

void Heap::ReleaseExternalStorage(void* storage, std::size_t bytes) noexcept {
  if (storage == nullptr) {
    return;
  }
  allocated_bytes_ -= bytes;
  ReleaseBlockStorage(storage, SelectBlockClass(bytes));
}

HeapObject* Heap::AllocateFuture(Future future) noexcept {
  future.AttachHeap(*this);
  constexpr auto bytes = sizeof(HeapObject) + sizeof(Future);
  return AllocateObject(ObjectKind::Future, bytes, [&future](HeapObject& object) {
    std::construct_at(StorageAfter<Future>(object), std::move(future).Internal());
  });
}

HeapObject* Heap::AllocateIntegerFuture(std::optional<std::int64_t> value,
                                        const TypeSignature* signature,
                                        std::size_t tail_bytes) noexcept {
  assert(isolate_ != nullptr);
  const auto bytes = sizeof(HeapObject) + sizeof(Future) + tail_bytes;
  auto& isolate = *isolate_;
  return AllocateObject(ObjectKind::Future, bytes, [&](HeapObject& object) {
    ::new (StorageAfter<Future>(object)) Future(isolate, isolate.scheduler(), value);
    object.SetTypeMetadata(signature);
  });
}

void Heap::ReleaseFutureFrame(HeapObject& output) noexcept {
  auto& future = *StorageAfter<Future>(output);
  auto& frame = *StorageAfter<ManagedFutureAwait>(future);
  output.auxiliary_length = static_cast<std::uint32_t>(FutureStorage::Plain);
  future.ClearFrameOwner();
  const auto* awaited = frame.awaited_source();
  isolate_->scheduler().RemoveSuspendedFrame(
      ManagedFutureAwait::Bytes(awaited == nullptr ? 0 : awaited->saved.size()));
  std::destroy_at(&frame);
}

HeapObject* Heap::AllocateCompleter(const TypeSignature* signature) noexcept {
  assert(isolate_ != nullptr);
  auto& isolate = *isolate_;
  return AllocateObject(
      ObjectKind::Completer, sizeof(HeapObject) + sizeof(Future), [&](HeapObject& object) {
        ::new (StorageAfter<Future>(object)) Future(isolate, isolate.scheduler(), std::nullopt);
        object.SetTypeMetadata(signature);
      });
}

HeapObject* Heap::AllocateCompleterView(HeapObject& producer) noexcept {
  return AllocateObject(
      ObjectKind::Future, sizeof(HeapObject) + sizeof(HeapObject*), [&](HeapObject& object) {
        std::construct_at(StorageAfter<HeapObject*>(object), &producer);
        object.SetTypeMetadata(producer.future_signature());
        object.auxiliary_length = static_cast<std::uint32_t>(FutureStorage::CompleterView);
      });
}

HeapObject* Heap::AllocateTimer(Timer timer) noexcept {
  return AllocateObject(ObjectKind::Timer, sizeof(HeapObject) + sizeof(Timer),
                        [&timer](HeapObject& object) {
                          std::construct_at(StorageAfter<Timer>(object), std::move(timer));
                        });
}

Timer* Heap::GetTimer(HeapObject& object) noexcept {
  return object.kind == ObjectKind::Timer ? StorageAfter<Timer>(object) : nullptr;
}

HeapObject* Heap::AllocateCancellationToken() noexcept {
  return AllocateCancellationToken(CancellationToken(CancellationToken::Storage::Managed));
}

HeapObject* Heap::AllocateCancellationToken(CancellationToken token) noexcept {
  return AllocateObject(
      ObjectKind::CancellationToken, sizeof(HeapObject) + sizeof(CancellationToken),
      [&token](HeapObject& object) {
        std::construct_at(StorageAfter<CancellationToken>(object), std::move(token));
      });
}

CancellationToken* Heap::GetCancellationToken(HeapObject& object) noexcept {
  return object.kind == ObjectKind::CancellationToken ? StorageAfter<CancellationToken>(object)
                                                      : nullptr;
}

HeapObject* Heap::AllocateInstance(const ClassLayout& layout,
                                   std::span<const Value> initial_fields) noexcept {
  if (initial_fields.size() > layout.field_count()) {
    return nullptr;
  }

  if (layout.storage() == ClassStorage::Reloadable) {
    auto* storage = AllocateInstanceStorage(layout.field_count());
    if (storage == nullptr) {
      return nullptr;
    }
    // AllocateRaw 不触发 GC；先前传入的 initial_fields 不会在块准备后失根。
    const auto allocation = AllocateRaw(sizeof(HeapObject));
    if (allocation.memory == nullptr) {
      ReleaseInstanceStorage(*storage);
      return nullptr;
    }
    auto* object = std::construct_at(static_cast<HeapObject*>(allocation.memory));
    object->layout = &layout;
    object->SetNativePayload(storage);
    const auto fields = storage->fields();
    for (std::uint32_t index = 0; index < initial_fields.size(); ++index) {
      FieldStorage::Store(fields, storage->count, index, initial_fields.subspan(index).front());
    }
    std::ranges::fill(storage->states().first(initial_fields.size()), FieldState::Ready);
    storage->unready -= static_cast<std::uint32_t>(initial_fields.size());
    RegisterInstance(*object, *storage);
    Publish(*object, allocation);
    return object;
  }
  const auto field_offset =
      layout.callable() != nullptr ? sizeof(HeapObject) : offsetof(HeapObject, type_metadata);
  const auto field_count = layout.field_count();
  const auto field_bytes = FieldStorage::Size(field_count);
  const auto computed = layout.storage() == ClassStorage::ReactiveComputation;
  const auto requested_size = computed ? reactive_internal::ComputationStorageSize()
                                       : std::max(sizeof(HeapObject), field_offset + field_bytes);
  if (requested_size > std::numeric_limits<std::uint32_t>::max()) {
    return nullptr;
  }
  return AllocateObject(ObjectKind::Instance, requested_size, [&](HeapObject& object) {
    object.layout = &layout;
    object.inline_field_offset = static_cast<std::uint8_t>(field_offset);
    object.auxiliary_length = field_count;
    const auto fields = InlineObjectFieldStorage(object);
    static_assert(static_cast<std::uint8_t>(ValueKind::Null) == 0);
    std::uninitialized_fill_n(fields.data(), fields.size(), std::byte{0});
    for (std::uint32_t index = 0; index < initial_fields.size(); ++index) {
      FieldStorage::Store(fields, field_count, index, initial_fields.subspan(index).front());
    }
    if (computed) {
      std::construct_at(&reactive_internal::ComputationDependencies(object));
    }
  });
}

void Heap::Publish(HeapObject& object, const Allocation& allocation) noexcept {
  object.mark_bit = barrier_state_.mark_bit | young_mark_bit_;
  object.allocation_size = allocation.size;
  object.size_class = allocation.size_class;
  if (native_metadata_tracer_ != nullptr) {
    // 元数据扫描期间新对象插在链首，不经过已有游标；发布时直接登记其类型边。
    TraceObjectMetadata(object);
  }
  object.next = objects_;
  if (objects_ == nullptr) {
    objects_tail_ = &object.next;
  }
  if (barrier_state_.strategy == GcStrategy::kGenerational && IsCollecting()) {
    // 本轮新对象已着色并保活，晋升与引用追踪一起完成。
    PromoteObject(object);
  }
  if (IsCollecting()) {
    TraceMarkedObject(object);
    ResumeMarkingIfSweeping();
  }
  objects_ = &object;
  ++object_count_;
}

void Heap::StartCollection(GcCollection collection) noexcept {
  if (IsCollecting()) {
    return;
  }

  collection_ = collection;
  PrepareGenerationalCollection(collection);
  if (minor_collection_) {
    young_mark_bit_ ^= kGcYoungMarkMask;
  } else {
    barrier_state_.mark_bit ^= kGcMarkMask;
  }
  const auto mask = minor_collection_ ? kGcYoungMarkMask : kGcMarkMask;
  barrier_state_.color = {
      .mask = mask,
      .mark = minor_collection_ ? young_mark_bit_ : barrier_state_.mark_bit,
      .preserve = static_cast<std::uint8_t>(
          ~static_cast<std::uint32_t>(minor_collection_ ? mask : mask | kGcRememberedMask)),
      .old = static_cast<std::uint8_t>(minor_collection_ ? kGcOldMask : 0),
  };
  gray_ = nullptr;
  sweep_link_ = nullptr;
  unmarked_objects_ = object_count_ - old_chain_object_count_;
  host_index_.BeginCollection();
  barrier_state_.phase = GcPhase::Mark;
  BeginRootBufferScan();
  local_handles_.BeginTrace();
  MarkRoots();
  if (pending_root_buffers_ != nullptr || local_handles_.IsTracing()) {
    barrier_state_.phase = GcPhase::Roots;
  }
}

void Heap::Step(std::size_t work_budget) noexcept {
  if (work_budget == 0 || !IsCollecting()) {
    return;
  }
  work_budget = std::min(work_budget, internal::kGcWorkUnitsPerStep);
  const auto deadline = std::chrono::steady_clock::now() + kStepTimeBudget;
  while (true) {
    if (phase() == GcPhase::Roots) {
      if (local_handles_.IsTracing()) {
        local_handles_.TraceStep();
      } else if (pending_root_buffers_ != nullptr) {
        TraceRootBufferStep();
      }
      --work_budget;
      // 根片与对象片共用预算；结束本轮根扫描后让出，不在最后一片追加对象追踪。
      if (pending_root_buffers_ == nullptr && !local_handles_.IsTracing()) {
        barrier_state_.phase = GcPhase::Mark;
        return;
      }
    } else {
      if (phase() == GcPhase::Mark) {
        StepMark(work_budget);
      } else {
        StepSweep(work_budget, deadline);
      }
    }
    if (work_budget == 0 || !IsCollecting()) {
      return;
    }
    if (std::chrono::steady_clock::now() >= deadline) {
      return;
    }
  }
}

void Heap::StepMark(std::size_t& work_budget) noexcept {
  if (scanning_object_ != nullptr || gray_ != nullptr) {
    TraceGrayStep();
    --work_budget;
    return;
  }
  if (minor_collection_ && remembered_scan_index_ < remembered_.size()) {
    // 此处只登记待重扫源，不遍历载荷；小批入灰后由普通对象扫描预算追踪出边。
    const auto end = remembered_scan_index_ + std::min(kRememberedSourcesPerStep,
                                                       remembered_.size() - remembered_scan_index_);
    while (remembered_scan_index_ < end) {
      TraceMarkedObject(*remembered_[remembered_scan_index_++]);
    }
    --work_budget;
    return;
  }
  // 执行可在增量步骤之间改写借用根槽位；进入清扫前重新捕获这些根。
  MarkRoots();
  if (gray_ != nullptr) {
    return;
  }
  if (isolate_ != nullptr) {
    isolate_->reactivity().BeforeSweep();
  }
  barrier_state_.phase = GcPhase::Sweep;
  // 阶段切换本身消耗一个单元；单单元调用在释放对象前将控制权交还宿主。
  --work_budget;
  if (sweep_link_ == nullptr) {
    sweep_link_ = &objects_;
    SkipMarkedSweepTail();
  }
}

void Heap::StepSweepCleanup(std::size_t& work_budget) noexcept {
  for (auto* spare : {&spare_array_buffer_, &spare_workspace_}) {
    if (!spare->used) {
      ReleaseSpareBlock(*spare);
    }
  }
  if (retired_blocks_ != nullptr) {
    ReleaseRetiredBlockStep();
    // 页表操作本身有固定系统调用开销；一次调用只归还一片大块，不叠加其他工作。
    work_budget = 0;
    return;
  }
  if (retired_programs_ != nullptr) {
    // 死亡对象已清扫，再分批释放它们曾借用的版本元数据。
    ReleaseRetiredNativeProgramStep();
    --work_budget;
    return;
  }
  std::size_t cleanup_budget = 1;
  if (!allocated_cacheable_block_) {
    cleanup_budget = ReleaseCachedLargeBlocks(cleanup_budget);
  }
  cleanup_budget = ReleaseExcessCachedPages(cleanup_budget);
  CompactRememberedStep(cleanup_budget);
  if (cleanup_budget != 0) {
    if (!minor_collection_ && host_index_.CompactStep() == HostIndex::Compaction::Pending) {
      --work_budget;
      return;
    }
    if (isolate_ != nullptr && !minor_collection_ &&
        isolate_->CollectNativeMetadata() == Isolate::MetadataProgress::Pending) {
      --work_budget;
      return;
    }
    FinishSweep();
  } else {
    --work_budget;
  }
}

void Heap::StepSweep(std::size_t& work_budget,
                     std::chrono::steady_clock::time_point deadline) noexcept {
  HeapObject* object = *sweep_link_;
  if (object == nullptr) {
    StepSweepCleanup(work_budget);
    return;
  }
  --work_budget;
  if (object->kind == ObjectKind::Host && !IsMarkedForCurrentCollection(*object)) {
    SweepHostObjects(*object, work_budget, deadline);
    return;
  }
  // 拥有型载荷仍独占单元；普通池化批次在下一个宿主析构之前让出。
  for (std::size_t count = 0; count < kObjectsPerSweep; ++count) {
    object = *sweep_link_;
    if (object == nullptr) {
      return;
    }
    const auto marked = IsMarkedForCurrentCollection(*object);
    const auto trivial = !marked && IsTrivialPooledObject(*object);
    const auto batchable = marked || trivial;
    if (count != 0 && !batchable) {
      return;
    }
    if (trivial) {
      count += ReleaseTrivialPooledObjects(kObjectsPerSweep - count) - 1;
      continue;
    }
    if (!marked) {
      ReleaseSweptObject(*object);
    } else {
      sweep_link_ = &object->next;
    }
    if (!batchable) {
      return;
    }
  }
}

void Heap::ReleaseSweptObject(HeapObject& object) noexcept {
  AdvanceSweepAfterRelease(object.next, 1);
  ReleaseRaw(object);
  --object_count_;
}

void Heap::SweepHostObjects(HeapObject& first,
                            std::size_t& work_budget,
                            std::chrono::steady_clock::time_point deadline) noexcept {
  auto* object = &first;
  // 宿主批次逐个检查同一个截止时间；普通池化批次不承担这些分支的逐对象开销。
  for (std::size_t count = 0; count < kObjectsPerSweep; ++count) {
    ReleaseSweptObject(*object);
    if (phase() != GcPhase::Sweep || std::chrono::steady_clock::now() >= deadline) {
      work_budget = 0;
      return;
    }
    object = *sweep_link_;
    if (object == nullptr || object->kind != ObjectKind::Host ||
        IsMarkedForCurrentCollection(*object)) {
      return;
    }
  }
}

std::size_t Heap::TraceGrayInstances() noexcept {
  // 小实例共用一个引用预算，最多合批 64 个对象；长链不再为每两个引用读取一次时钟。
  // 大对象和带独立图遍历的载荷仍各自消耗一个工作单元。
  constexpr std::size_t kObjectsPerTrace = 64;
  std::size_t references_remaining = internal::kGcTraceBytesPerStep / sizeof(Value);
  const ClassLayout* previous_layout = nullptr;
  std::span<const std::uint32_t> references;
  std::uint32_t field_count = 0;
  bool callable = false;
  bool batchable_layout = false;
  HeapObject* next = nullptr;
  std::size_t count = 0;
  while (count < kObjectsPerTrace && references_remaining != 0 &&
         (next != nullptr || gray_ != nullptr)) {
    auto* object = next != nullptr ? next : gray_;
    const auto* layout = object->kind == ObjectKind::Instance ? object->layout : nullptr;
    const auto changed_layout = layout != previous_layout;
    if (changed_layout) {
      previous_layout = layout;
      batchable_layout =
          layout != nullptr && layout->storage() != ClassStorage::ReactiveComputation;
      if (batchable_layout) {
        references = layout->reference_fields();
        field_count = layout->field_count();
        callable = layout->callable() != nullptr;
      }
    }
    const auto reference_count = references.size();
    const auto batchable = batchable_layout && reference_count <= references_remaining;
    if (!batchable) {
      break;
    }
    if (next == nullptr) {
      object = PopGrayObject();
    }
    if (changed_layout) {
      MarkReference(layout->program_owner_);
    }
    if (callable) {
      MarkInstanceEnvironment(*object);
    }
    next = MarkInstanceReferences(*object, field_count, references, layout);
    references_remaining -= reference_count;
    ++count;
  }
  if (next != nullptr) {
    QueueObjectTrace(*next);
  }
  return count;
}

void Heap::TraceGrayStep() noexcept {
  if (scanning_object_ != nullptr) {
    TraceObjectStep();
    return;
  }
  if (gray_->kind == ObjectKind::RegExpMatch) {
    // 每个 Match 只有输入和模式两条边；使用与实例批次相同的固定引用预算。
    constexpr auto kMatchesPerTrace = internal::kGcTraceBytesPerStep / (2 * sizeof(Value));
    for (std::size_t count = 0; count < kMatchesPerTrace; ++count) {
      MarkRegExp(*PopGrayObject());
      if (gray_ == nullptr || gray_->kind != ObjectKind::RegExpMatch) {
        break;
      }
    }
    return;
  }
  if (TraceGrayInstances() != 0) {
    return;
  }
  auto* object = PopGrayObject();
  scanning_object_ = object;
  object_scan_index_ = 0;
  object_scan_field_index_ = 0;
  switch (object->kind) {
    case ObjectKind::Array:
      break;
    case ObjectKind::Collection:
      BeginCollectionScan();
      break;
    case ObjectKind::ValueSlots:
      break;
    case ObjectKind::Instance:
      if (object->layout->storage() == ClassStorage::ReactiveComputation) {
        TraceReactiveComputation(*object);
      }
      MarkInstanceEnvironment(*object);
      object_scan_layout_ = object->layout;
      MarkReference(object_scan_layout_->program_owner_);
      break;
    default:
      scanning_object_ = nullptr;
      ProcessGrayObject(*object);
      return;
  }
  TraceObjectStep();
}

HeapObject* Heap::PopGrayObject() noexcept {
  auto* object = gray_;
  gray_ = object->gray_next;
  object->gray_next = nullptr;
  object->mark_bit &= static_cast<std::uint8_t>(~kGcTraceQueuedMask);
  return object;
}

void Heap::QueueObjectTrace(HeapObject& object) noexcept {
  if (scanning_object_ == &object) {
    object_scan_index_ = 0;
    object_scan_field_index_ = 0;
    if (object.kind == ObjectKind::Collection) {
      BeginCollectionScan();
    }
    return;
  }
  if ((object.mark_bit & kGcTraceQueuedMask) != 0) {
    return;
  }
  object.mark_bit |= kGcTraceQueuedMask;
  object.gray_next = gray_;
  gray_ = &object;
}

void Heap::TraceObjectStep() noexcept {
  switch (scanning_object_->kind) {
    case ObjectKind::Array:
      TraceArrayStep();
      break;
    case ObjectKind::Collection:
      TraceCollectionStep();
      break;
    case ObjectKind::ValueSlots:
      TraceValueSlotsStep();
      break;
    case ObjectKind::Instance:
      TraceInstanceStep();
      break;
    default:
      std::unreachable();
  }
}

void Heap::TraceInstanceStep() noexcept {
  auto& object = *scanning_object_;
  const auto& layout = *object.layout;
  if (object_scan_layout_ != &layout) {
    // 热重载可在两个步骤之间更换字段块及布局；重新捕获当前布局与所有引用字段。
    object_scan_layout_ = &layout;
    object_scan_index_ = 0;
    MarkReference(layout.program_owner_);
  }
  const auto references = layout.reference_fields();
  constexpr auto kFieldsPerStep = internal::kGcTraceBytesPerStep / sizeof(Value);
  const auto count = std::min(kFieldsPerStep, references.size() - object_scan_index_);
  MarkInstanceReferences(object, layout.field_count(),
                         references.subspan(object_scan_index_, count), nullptr);
  object_scan_index_ += static_cast<std::uint32_t>(count);
  if (object_scan_index_ == references.size()) {
    scanning_object_ = nullptr;
  }
}

void Heap::MarkInstanceEnvironment(const HeapObject& object) noexcept {
  MarkReference(NativeEnvironment(object));
}

[[clang::always_inline]] HeapObject* Heap::MarkInstanceReferences(
    const HeapObject& object,
    std::uint32_t field_count,
    std::span<const std::uint32_t> references,
    const ClassLayout* chain_layout) noexcept {
  const auto fields = ObjectFieldStorage(object);
  ReferenceTrace previous;
  HeapObject* next = nullptr;
  for (const auto index : references) {
    const auto value = FieldStorage::Load(fields, field_count, index);
    if (chain_layout != nullptr && next == nullptr) {
      auto* child = value.AsObjectOrNull();
      if (child != nullptr && child->kind == ObjectKind::Instance &&
          child->layout == chain_layout && !IsMarkedForCurrentCollection(*child)) {
        // 同布局的白色子实例由当前批次直接追踪；预算用尽时由调用者发布到灰队列。
        ColorWhiteObject(*child);
        next = child;
        previous.object = child;
        continue;
      }
    }
    MarkDistinctValue(value, previous);
  }
  return next;
}

void Heap::TraceValueSlotsStep() noexcept {
  const auto values = ValueSlots(*scanning_object_);
  constexpr auto kValuesPerStep = internal::kGcTraceBytesPerStep / sizeof(Value);
  const auto count = std::min(kValuesPerStep, values.size() - object_scan_index_);
  ReferenceTrace previous;
  for (const auto value : values.subspan(object_scan_index_, count)) {
    MarkDistinctValue(value, previous);
  }
  object_scan_index_ += static_cast<std::uint32_t>(count);
  if (object_scan_index_ == values.size()) {
    scanning_object_ = nullptr;
  }
}

void Heap::FinishCollection() noexcept {
  while (IsCollecting()) {
    Step(std::numeric_limits<std::size_t>::max());
  }
}

void Heap::Collect() noexcept {
  // 显式 full 必须观察调用时的根；先前开始的增量周期可能已标记后来释放的根，
  // 或只覆盖 young。完成旧周期后重新开始 full，不能把它当成本次回收。
  FinishCollection();
  StartCollection();
  FinishCollection();
}

void Heap::AppendExternalRoots(std::vector<ExternalResourceInfo>& result) const {
  local_handles_.AppendExternalRoots(result);
  AppendRootResources(result);
}

void Heap::MarkRoots() noexcept {
  if (isolate_ != nullptr) {
    const auto& scheduler = isolate_->scheduler();
    scheduler.TraceManagedTimers(*this);
    scheduler.TraceManagedMicrotasks(*this);
    if (const auto* graph = isolate_->reactivity().graph()) {
      graph->TraceQueuedRoots(*this);
    }
  }
  for (auto* frame = native_stack_roots_; frame != nullptr; frame = frame->previous) {
    MarkRootValues(std::span(frame->values, frame->count));
  }
  for (auto* root = future_roots_; root != nullptr; root = root->next_) {
    root->Trace(*this);
  }
  for (RootRange* root = roots_; root != nullptr; root = root->next_) {
    MarkRoot(*root);
  }
}

void Heap::MarkRoot(const RootRange& root) noexcept {
  if (root.kind_ == RootRange::Kind::Values) {
    MarkRootValues(std::span(static_cast<const Value*>(root.data_), root.count_));
  } else if (root.kind_ == RootRange::Kind::StridedValues) {
    const std::span bytes(static_cast<const std::byte*>(root.data_), root.count_ * root.stride_);
    for (std::size_t index = 0; index < root.count_; ++index) {
      Value value;
      std::memcpy(&value, bytes.subspan(index * root.stride_).data(), sizeof(value));
      MarkValue(value);
    }
  } else if (root.kind_ == RootRange::Kind::InstanceFields) {
    const auto& storage = *static_cast<const InstanceStorage*>(root.data_);
    const auto fields = storage.fields();
    for (std::uint32_t index = 0; index < storage.count; ++index) {
      MarkValue(FieldStorage::Load(fields, storage.count, index));
    }
  } else if (root.kind_ == RootRange::Kind::Types && native_metadata_tracer_ != nullptr) {
    MarkNativeTypeRoots(std::span(static_cast<const TypeConstraint*>(root.data_), root.count_));
  }
}

void Heap::MarkNativeTypeRoots(std::span<const TypeConstraint> types) noexcept {
  for (const auto type : types) {
    native_metadata_tracer_->Mark(type);
  }
}

void Heap::ColorWhiteObject(HeapObject& object) noexcept {
  --unmarked_objects_;
  barrier_state_.color.Apply(object);
  if (barrier_state_.strategy == GcStrategy::kGenerational) {
    PromoteObject(object);
  }
}

void Heap::MarkWhiteObject(HeapObject& object) noexcept {
  ColorWhiteObject(object);
  TraceMarkedObject(object);
}

void Heap::TraceMarkedObject(HeapObject& object) noexcept {
  if (object.kind == ObjectKind::Instance) {
    const auto& layout = *object.layout;
    if (IsInlineScalarInstance(layout)) {
      // 固定布局无字段引用或调用环境时，只需保活布局的所属程序。
      MarkReference(layout.program_owner_);
      return;
    }
  } else if (IsLeafObject(object.kind) ||
             (object.kind == ObjectKind::Future && object.auxiliary_length == 0 &&
              StorageAfter<Future>(object)->local_isolate_ != nullptr &&
              StorageAfter<Future>(object)->local_awaiter_ == nullptr)) {
    // 只含标量状态的 Future 无需进入灰队列。
    return;
  }
  QueueObjectTrace(object);
}

void Heap::ProcessGrayObject(HeapObject& object) noexcept {
  if (object.layout != nullptr) {
    MarkReference(object.layout->program_owner_);
  }
  switch (object.kind) {
    case ObjectKind::RegExp:
      MarkRegExp(object);
      return;
    case ObjectKind::ByteData:
      MarkByteData(object);
      return;
    case ObjectKind::NativeProgram:
      MarkNativeProgram(object);
      return;
    case ObjectKind::Reflection: {
      const auto& handle = *StorageAfter<ReflectionHandle>(object);
      MarkValue(handle.anchor);
      handle.lookup_cache.TraceValues([this](Value value) { MarkValue(value); });
      return;
    }
    case ObjectKind::Future:
    case ObjectKind::Completer: {
      if (IsCompleterView(object)) {
        MarkObject(CompleterViewOwner(object));
        return;
      }
      const auto& future = *StorageAfter<Future>(object);
      future.Trace(*this);
      if (object.auxiliary_length == static_cast<std::uint32_t>(FutureStorage::Frame)) {
        TraceFutureFrame(*StorageAfter<ManagedFutureAwait>(future));
      }
      return;
    }
    case ObjectKind::Exception:
      MarkObject(*ExceptionData::From(object).payload);
      return;
    case ObjectKind::ReactiveList: {
      const auto& storage = reactive_internal::List(object);
      MarkObject(*storage.backing);
      ReactiveListJournal::Trace(*this, storage);
      return;
    }
    case ObjectKind::ReactiveDependencyBlock:
      TraceReactiveDependencyBlock(object);
      return;
    default:
      return;
  }
}

void Heap::TraceFutureFrame(const ManagedFutureAwait& frame) noexcept {
  MarkObject(*frame.program);
  if (const auto* awaited = frame.awaited_source()) {
    MarkObject(*awaited->source);
    for (const auto value : awaited->saved) {
      MarkValue(value);
    }
  } else if (const auto* then =
                 std::get_if<ManagedFutureAwait::IntegerThenCall>(&frame.continuation)) {
    MarkObject(*then->source);
    MarkObject(*then->callback);
  }
}

[[clang::noinline]] void Heap::ResumeMarkingIfSweeping() noexcept {
  if (phase() == GcPhase::Sweep && gray_ != nullptr) {
    // 清扫游标保持原位；只有新灰节点全部扫描完成后才继续释放对象。
    // 发布根和写屏障不再同步遍历其整个可达图。
    barrier_state_.phase = GcPhase::Mark;
  }
}

void Heap::WriteBarrierSlow(Value value) noexcept {
  MarkValue(value);
  ResumeMarkingIfSweeping();
}

void Heap::WriteRootBarrier(std::span<const Value> values) noexcept {
  if (!IsCollecting()) {
    return;
  }
  MarkRootValues(values);
  ResumeMarkingIfSweeping();
}

void Heap::WriteRootBarrier(const Future& future) noexcept {
  if (!IsCollecting()) {
    return;
  }
  future.Trace(*this);
  ResumeMarkingIfSweeping();
}

Heap::Allocation Heap::AllocateRaw(std::size_t requested_size,
                                   std::size_t preferred_size) noexcept {
  const auto block = SelectBlockClass(requested_size);
  if (preferred_size > block.bytes) {
    const auto preferred = AllocateBlock(SelectBlockClass(preferred_size));
    if (preferred.memory != nullptr) {
      return preferred;
    }
  }
  return AllocateBlock(block);
}

Heap::Allocation Heap::AllocateBlock(BlockClass block) noexcept {
  if (!CanAllocate(block.bytes)) {
    return {};
  }
  auto* memory = AcquireBlockStorage(block);
  if (memory == nullptr) {
    return {};
  }

  RecordAllocation(block.bytes);
  return {
      .memory = memory,
      .size = static_cast<std::uint32_t>(block.bytes),
      .size_class = static_cast<std::uint8_t>(block.index),
  };
}

void* Heap::AcquireBlockStorage(BlockClass block) noexcept {
  return block.index < kSizeClasses.size() ? AllocatePooledBlock(block)
                                           : AllocateLargeBlock(block.bytes);
}

void Heap::ReleaseBlockStorage(void* storage, BlockClass block) noexcept {
  if (block.index < kSizeClasses.size()) {
    ReleasePooledBlock(storage, block);
  } else {
    ReleaseLargeBlock(storage, block.bytes);
  }
}

void Heap::CacheSpareBlock(SpareBlock& spare, std::span<std::byte> storage) noexcept {
  ReleaseSpareBlock(spare);
  allocated_bytes_ -= storage.size();
  spare = {.storage = storage, .used = true};
}

void Heap::ReleaseSpareBlock(SpareBlock& spare) noexcept {
  const auto bytes = spare.storage.size();
  if (bytes != 0) {
    ReleaseLargeBlock(spare.Take(), bytes);
  }
}

// 独立大块的缓存和虚拟内存处理保持独立，使池化槽分配可直接内联到调用处。
[[clang::noinline]] void* Heap::AllocateLargeBlock(std::size_t bytes) noexcept {
  if (spare_array_buffer_.storage.size() == bytes) {
    return spare_array_buffer_.Take();
  }
  const auto cacheable = bytes <= std::min(largest_cached_block_, large_block_cache_budget_);
  if (cacheable) {
    auto** link = &cached_large_blocks_[LargeBlockBin(bytes)];
    while (*link != nullptr && (*link)->bytes != bytes) {
      link = &(*link)->next;
    }
    if (auto* block = *link) {
      *link = block->next;
      cached_large_bytes_ -= bytes;
      allocated_cacheable_block_ = true;
      std::destroy_at(block);
      return block;
    }
  }
  auto* memory = internal::AllocateHeapLargeBlock(bytes);
  if (memory != nullptr) {
    committed_bytes_ += internal::HeapLargeBlockCommittedBytes(bytes);
    allocated_cacheable_block_ |= cacheable;
  }
  return memory;
}

void Heap::ReleaseLargeBlock(void* memory, std::size_t bytes) noexcept {
  // 按 Heap 的固定预算保留空闲块，避免缓存随历史峰值增长。
  if (bytes <= largest_cached_block_ && bytes <= large_block_cache_budget_ - cached_large_bytes_) {
    auto& head = cached_large_blocks_[LargeBlockBin(bytes)];
    head = std::construct_at(static_cast<CachedLargeBlock*>(memory),
                             CachedLargeBlock{.next = head, .bytes = bytes});
    cached_large_bytes_ += bytes;
    return;
  }
  if (IsCollecting()) {
    retired_blocks_ =
        std::construct_at(static_cast<RetiredBlock*>(memory),
                          RetiredBlock{
                              .next = retired_blocks_,
                              .committed_bytes = internal::HeapLargeBlockCommittedBytes(bytes),
                          });
    return;
  }
  committed_bytes_ -= internal::HeapLargeBlockCommittedBytes(bytes);
  internal::ReleaseHeapLargeBlock(memory, bytes);
}

void Heap::ReleaseRetiredBlockStep() noexcept {
  auto* block = retired_blocks_;
  const auto committed = block->committed_bytes;
  auto* next = block->next;
  const auto remaining = internal::ReleaseHeapLargeBlockStep(block, committed);
  committed_bytes_ -= committed - remaining;
  if (remaining == 0) {
    retired_blocks_ = next;
  } else {
    block->committed_bytes = remaining;
  }
}

std::size_t Heap::BlockCapacity(std::size_t class_index) noexcept {
  // 真实池化槽都能装进一个固定页；大块走独立分配，不扩大池化保留区。
  static_assert(sizeof(BlockPage) + kSizeClasses.back() <= internal::kHeapBlockPageBytes);
  static constexpr auto kCapacities = [] {
    std::array<std::size_t, kSizeClasses.size()> sizes{};
    for (std::size_t index = 0; index < sizes.size(); ++index) {
      const auto block_size = kSizeClasses[index];
      constexpr auto bytes = internal::kHeapBlockPageBytes;
      sizes[index] = (bytes - sizeof(BlockPage)) / block_size;
    }
    return sizes;
  }();
  return kCapacities[class_index];
}

[[clang::noinline]] Heap::BlockPage* Heap::OpenBlockPage(BlockClass block) noexcept {
  const auto initial_bytes = CommittedHeapPageBytes(sizeof(BlockPage) + block.bytes);
  auto* page = empty_pages_[block.index];
  if (page != nullptr) {
    internal::UnlinkIntrusive(*page, &BlockPage::next, &BlockPage::previous_link);
    empty_page_bytes_ -= page->committed;
    // 空页不含活槽；复用已经提交的容量，避免稳定周转反复撤销和重新提交同一尾部。
    // 空页总量仍由清扫的缓存预算限制，工作集收缩时按页退休。
    page->free_blocks = nullptr;
    page->initialized = 0;
  } else {
    auto* memory = internal::ReserveHeapBlockPage();
    if (memory == nullptr) {
      return nullptr;
    }
    if (internal::CommitHeapBlockPage(memory, initial_bytes) !=
        internal::HeapPageCommit::Committed) {
      internal::ReleaseHeapBlockPage(memory);
      return nullptr;
    }
    page = std::construct_at(static_cast<BlockPage*>(memory));
    page->committed = initial_bytes;
    committed_bytes_ += initial_bytes;
  }
  internal::PrependIntrusive(*page, available_pages_[block.index], &BlockPage::next,
                             &BlockPage::previous_link);
  opened_page_classes_[block.index] = true;
  return page;
}

[[clang::noinline]] void* Heap::ExtendBlockPage(BlockPage& page,
                                                std::size_t offset,
                                                std::size_t size) noexcept {
  // 批量增长提交前缀，避免密集分配逐个触发同一池页的系统调用。
  constexpr auto page_bytes = internal::kHeapBlockPageBytes;
  const auto growth = std::min(page.committed * 2U, page_bytes);
  const auto committed = std::max(CommittedHeapPageBytes(offset + size), growth);
  const auto extra_bytes = committed - page.committed;
  const auto storage = std::span(std::as_writable_bytes(std::span(&page, 1)).data(), page_bytes);
  const auto tail = storage.subspan(page.committed, extra_bytes);
  if (internal::CommitHeapBlockPage(tail.data(), tail.size()) !=
      internal::HeapPageCommit::Committed) {
    return nullptr;
  }
  page.committed = committed;
  committed_bytes_ += extra_bytes;
  return storage.subspan(offset).data();
}

void* Heap::AllocatePooledBlock(BlockClass block) noexcept {
  auto* page = available_pages_[block.index];
  if (page == nullptr) [[unlikely]] {
    page = OpenBlockPage(block);
    if (page == nullptr) {
      return nullptr;
    }
  }
  const auto block_size = block.bytes;
  void* memory = nullptr;
  if (auto* free = page->free_blocks) {
    page->free_blocks = free->next;
    memory = free;
    std::destroy_at(free);
  } else {
    const auto offset = sizeof(BlockPage) + (page->initialized * block_size);
    const auto committed = page->committed;
    if (offset + block_size > committed) [[unlikely]] {
      memory = ExtendBlockPage(*page, offset, block_size);
      if (memory == nullptr) {
        return nullptr;
      }
    } else {
      const auto storage = std::span(std::as_writable_bytes(std::span(page, 1)).data(), committed);
      memory = storage.subspan(offset).data();
    }
    ++page->initialized;
  }
  ++page->used;
  pooled_live_bytes_ += block_size;
  if (page->used == BlockCapacity(block.index)) [[unlikely]] {
    internal::UnlinkIntrusive(*page, &BlockPage::next, &BlockPage::previous_link);
  }
  return memory;
}

void Heap::ReleasePooledBlock(void* memory, BlockClass block) noexcept {
  constexpr auto page_bytes = internal::kHeapBlockPageBytes;
  const auto address = std::bit_cast<std::uintptr_t>(memory) & ~(page_bytes - 1U);
  auto* page = std::bit_cast<BlockPage*>(address);
  auto* free = std::construct_at(static_cast<FreeBlock*>(memory), page->free_blocks);
  ReleasePooledSlots(*page, block, 1, free);
}

void Heap::ReleasePooledSlots(BlockPage& page,
                              BlockClass block,
                              std::size_t count,
                              FreeBlock* free) noexcept {
  pooled_live_bytes_ -= count * block.bytes;
  const auto class_index = block.index;
  const auto capacity = BlockCapacity(class_index);
  if (page.used == capacity) [[unlikely]] {
    internal::PrependIntrusive(page, available_pages_[class_index], &BlockPage::next,
                               &BlockPage::previous_link);
  }
  page.free_blocks = free;
  page.used -= count;
  if (page.used == 0U) [[unlikely]] {
    internal::UnlinkIntrusive(page, &BlockPage::next, &BlockPage::previous_link);
    internal::PrependIntrusive(page, empty_pages_[class_index], &BlockPage::next,
                               &BlockPage::previous_link);
    empty_page_bytes_ += page.committed;
  }
}

bool Heap::IsTrivialPooledObject(const HeapObject& object) noexcept {
  if (object.size_class >= kSizeClasses.size()) {
    return false;
  }
  switch (object.kind) {
    case ObjectKind::String: {
      const void* storage = &object;
      return static_cast<const StringObject*>(storage)->IsInline();
    }
    case ObjectKind::ByteArray:
    case ObjectKind::RegExpMatch:
      return true;
    case ObjectKind::Array: {
      // 扩容可将内联数组迁移到独立缓冲区。只有仍在同一池化块内的元素无需单独释放。
      const auto& buffer = internal::ArrayBuffer(object);
      return buffer.data == internal::InlineArrayData(buffer);
    }
    case ObjectKind::Future:
    case ObjectKind::Completer:
      // 视图只持有到生产者的托管边。本地状态没有共享所有权，挂起帧仍需单独注销。
      return IsCompleterView(object) ||
             (object.auxiliary_length == static_cast<std::uint32_t>(FutureStorage::Plain) &&
              StorageAfter<Future>(object)->local_isolate_ != nullptr);
    case ObjectKind::Instance:
      return object.layout->storage() == ClassStorage::Inline && object.length == 0;
    default:
      return false;
  }
}

std::size_t Heap::ReleaseTrivialPooledObjects(std::size_t count) noexcept {
  auto* object = *sweep_link_;
  const auto class_index = object->size_class;
  const auto page_address = std::bit_cast<std::uintptr_t>(object) & internal::kHeapBlockPageMask;
  auto& page = *std::bit_cast<BlockPage*>(page_address);
  auto* free = page.free_blocks;
  std::size_t released = 0;
  while (true) {
    auto* next = object->next;
    void* storage = object;
    std::destroy_at(object);
    free = std::construct_at(static_cast<FreeBlock*>(storage), free);
    ++released;
    object = next;
    if (released == count || object == nullptr ||
        (std::bit_cast<std::uintptr_t>(object) & internal::kHeapBlockPageMask) != page_address ||
        IsMarkedForCurrentCollection(*object) || !IsTrivialPooledObject(*object)) {
      break;
    }
  }
  AdvanceSweepAfterRelease(object, released);
  object_count_ -= released;
  const auto bytes = released * kSizeClasses[class_index];
  allocated_bytes_ -= bytes;
  ReleasePooledSlots(page, {.bytes = kSizeClasses[class_index], .index = class_index}, released,
                     free);
  return released;
}

void Heap::AdvanceSweepAfterRelease(HeapObject* next, std::size_t count) noexcept {
  *sweep_link_ = next;
  if (next == nullptr) {
    objects_tail_ = sweep_link_;
  }
  unmarked_objects_ -= count;
  SkipMarkedSweepTail();
}

void Heap::SkipMarkedSweepTail() noexcept {
  if (unmarked_objects_ == 0 && object_count_ > internal::kGcWorkUnitsPerStep) {
    // 最后一个死亡对象已摘链，剩余活对象无需再次访问。
    sweep_link_ = objects_tail_;
  }
}

void Heap::ReleaseRaw(HeapObject& object) noexcept {
  void* memory = &object;
  if ((object.kind == ObjectKind::Instance || object.kind == ObjectKind::ReactiveList) &&
      object.length != 0 && isolate_ != nullptr) {
    isolate_->reactivity().ForgetSources(object);
  }
  const auto block_size = object.allocation_size;
  const auto class_index = object.size_class;
  allocated_bytes_ -= block_size;

  switch (object.kind) {
    case ObjectKind::Instance:
      if (object.layout->storage() == ClassStorage::Reloadable) {
        ReleaseReloadableInstance(object);
      }
      break;
    case ObjectKind::Host:
      ReleaseHostObject(object);
      break;
    case ObjectKind::RegExp:
      ReleaseRegExp(object);
      break;
    case ObjectKind::NativeProgram:
      ReleaseNativeProgram(object);
      break;
    case ObjectKind::MutableString:
      ReleaseMutableString(object);
      break;
    case ObjectKind::Collection:
      ReleaseCollection(object);
      break;
    case ObjectKind::Array:
      ReleaseArray(object);
      break;
    case ObjectKind::Future:
    case ObjectKind::Completer: {
      if (object.auxiliary_length == static_cast<std::uint32_t>(FutureStorage::Frame)) {
        ReleaseFutureFrame(object);
      }
      if (!IsCompleterView(object)) {
        std::destroy_at(StorageAfter<Future>(object));
      }
      break;
    }
    case ObjectKind::Exception: {
      std::destroy_at(&ExceptionData::From(object));
      break;
    }
    case ObjectKind::Timer: {
      std::destroy_at(StorageAfter<Timer>(object));
      break;
    }
    case ObjectKind::CancellationToken: {
      std::destroy_at(StorageAfter<CancellationToken>(object));
      break;
    }
    case ObjectKind::String: {
      auto* string = static_cast<StringObject*>(memory);
      string->ReleaseImageOwner();
      break;
    }
    case ObjectKind::ValueSlots:
      ReleaseExternalStorage(object.native_payload(), object.length * sizeof(Value));
      break;
    default:
      break;
  }
  // StringObject 及其借用指针可平凡析构；复用或释放存储即结束其生命周期。
  std::destroy_at(&object);
  ReleaseBlockStorage(memory, {.bytes = block_size, .index = class_index});
}

Heap::BlockClass Heap::SelectBlockClass(std::size_t requested_size) noexcept {
  if (requested_size <= kSizeClasses[1]) {
    const auto index = static_cast<std::size_t>(requested_size > kSizeClasses.front());
    return {.bytes = kSizeClasses[index], .index = index};
  }
  if (requested_size > kSizeClasses.back()) {
    return {.bytes = requested_size, .index = kSizeClasses.size()};
  }
  const auto block_size = std::bit_ceil(requested_size);
  auto class_index =
      static_cast<std::size_t>(std::bit_width(block_size) - std::bit_width(kSizeClasses.front())) *
      2U;
  if (requested_size <= kSizeClasses[class_index - 1U]) {
    --class_index;
  }
  return {.bytes = kSizeClasses[class_index], .index = class_index};
}

bool Heap::CanAllocate(std::size_t bytes) const noexcept {
  return allocation_statistics_.count < allocation_count_limit_ && bytes <= allocation_limit_ &&
         allocated_bytes_ <= allocation_limit_ - bytes;
}

// 收集推进保持独立调用，避免链接期把完整的标记和扫尾循环复制到每个池化分配点。
[[clang::noinline]] void Heap::AdvanceAllocationCollection() noexcept {
  if (!IsCollecting()) {
    StartCollection(GcCollection::kScheduled);
  }
  if (gc_scheduling_ == GcScheduling::kAutomatic) {
    Step(internal::kGcWorkUnitsPerStep);
  }
}

void Heap::ReleasePage(BlockPage& page) noexcept {
  const auto committed = page.committed;
  internal::UnlinkIntrusive(page, &BlockPage::next, &BlockPage::previous_link);
  std::destroy_at(&page);
  internal::ReleaseHeapBlockPage(&page);
  empty_page_bytes_ -= committed;
  committed_bytes_ -= committed;
}

std::size_t Heap::ReleaseExcessCachedPages(std::size_t work_budget) noexcept {
  // 仅计入可以整页回收的提交字节，活页内的空槽不占用空页预算。
  auto cache_budget = std::max(minimum_gc_threshold_, pooled_live_bytes_);
  if (empty_page_bytes_ <= cache_budget || work_budget == 0) {
    return work_budget;
  }
  if (collection_ == GcCollection::kScheduled) {
    // 两次清扫之间曾补充分配页的尺寸档仍有分配需求。每档至多计入一张空页的额度，
    // 总余量受 GC 阈值限制。主动完整回收和整轮无分配需求时使用常规预算。
    std::size_t recent_bytes = 0;
    for (std::size_t index = 0; index < empty_pages_.size(); ++index) {
      const auto* page = empty_pages_[index];
      if (page != nullptr && opened_page_classes_[index]) {
        recent_bytes += page->committed;
      }
    }
    cache_budget += std::min({
        recent_bytes,
        minimum_gc_threshold_,
        kDefaultGcThreshold,
        empty_page_bytes_ - cache_budget,
    });
  }
  for (auto index = empty_pages_.size();
       index != 0 && empty_page_bytes_ > cache_budget && work_budget != 0; --index) {
    auto& head = empty_pages_[index - 1];
    while (head != nullptr && empty_page_bytes_ > cache_budget && work_budget != 0) {
      ReleasePage(*head);
      --work_budget;
    }
  }
  return work_budget;
}

std::size_t Heap::ReleaseCachedLargeBlocks(std::size_t work_budget) noexcept {
  for (auto& head : cached_large_blocks_) {
    while (head != nullptr && work_budget != 0) {
      auto* block = head;
      head = block->next;
      const auto bytes = block->bytes;
      std::destroy_at(block);
      internal::ReleaseHeapLargeBlock(block, bytes);
      committed_bytes_ -= internal::HeapLargeBlockCommittedBytes(bytes);
      cached_large_bytes_ -= bytes;
      --work_budget;
    }
    if (work_budget == 0) {
      break;
    }
  }
  return work_budget;
}

void Heap::FinishSweep() noexcept {
  opened_page_classes_.reset();
  allocated_cacheable_block_ = false;
  for (auto* spare : {&spare_array_buffer_, &spare_workspace_}) {
    spare->used = false;
  }
  if (barrier_state_.strategy == GcStrategy::kGenerational) {
    PromoteSurvivors();
  }
  barrier_state_.phase = GcPhase::Idle;
  sweep_link_ = nullptr;
  // 缩表已分段完成，按最终存量确定下一轮回收阈值。
  const auto headroom = std::max(minimum_gc_threshold_, allocated_bytes_ / 5);
  const auto threshold = [this](std::size_t allowance) {
    const auto remaining = std::numeric_limits<std::size_t>::max() - allocated_bytes_;
    return std::max(minimum_gc_threshold_, allocated_bytes_ + std::min(allowance, remaining));
  };
  if (barrier_state_.strategy == GcStrategy::kGenerational) {
    // 晋升后释放的对象只能由 major 回收。用上次完整回收的活集限制多轮晋升的累计增长。
    if (!minor_collection_) {
      major_gc_threshold_ = threshold(headroom / 2);
    }
    gc_threshold_ =
        std::min(major_gc_threshold_, threshold(std::max<std::size_t>(1, headroom / 4)));
  } else {
    gc_threshold_ = threshold(headroom);
  }
}

void Heap::DestroyAll() noexcept {
  EndNativeMetadataScan();
  barrier_state_.phase = GcPhase::Idle;
  for (auto* spare : {&spare_array_buffer_, &spare_workspace_}) {
    ReleaseSpareBlock(*spare);
  }
  if (old_objects_ != nullptr) {
    *objects_tail_ = old_objects_;
    old_objects_ = nullptr;
  }
  while (objects_ != nullptr) {
    HeapObject* object = objects_;
    objects_ = object->next;
    ReleaseRaw(*object);
  }
  object_count_ = 0;
  while (retired_programs_ != nullptr) {
    ReleaseRetiredNativeProgramStep();
  }
  while (retired_blocks_ != nullptr) {
    ReleaseRetiredBlockStep();
  }
  ReleaseCachedLargeBlocks(std::numeric_limits<std::size_t>::max());

  for (auto& page : empty_pages_) {
    while (page != nullptr) {
      ReleasePage(*page);
    }
  }
  assert(allocated_bytes_ == 0);
  assert(committed_bytes_ == 0);
}

}  // namespace vela::runtime
