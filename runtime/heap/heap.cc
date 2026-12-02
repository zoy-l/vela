#include "runtime/heap/heap.h"
#include "runtime/reflection/reflection_handle.h"

#include <algorithm>
#include <array>
#include <bit>
#include <cassert>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <expected>
#include <iterator>
#include <limits>
#include <memory>
#include <new>
#include <optional>
#include <span>
#include <utility>
#include <vector>
#include "base/execution_status.h"
#include "runtime/async/future.h"
#include "runtime/exceptions/exception.h"
#include "runtime/heap/block_page_memory.h"
#include "runtime/heap/field_storage.h"
#include "runtime/heap/instance_storage.h"
#include "runtime/heap/intrusive_link_internal.h"
#include "runtime/isolate/external_resources.h"
#include "runtime/isolate/isolate.h"
#include "runtime/reactivity/dependency_storage.h"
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
  constexpr auto kUnit = internal::kHeapBlockCommitGranularity;
  return ((bytes + kUnit - 1U) / kUnit) * kUnit;
}

}  // namespace

RootRange::RootRange(Heap& heap,
                     std::span<StringObject* const> strings,
                     std::optional<ExternalResourceKind> resource_kind) noexcept
    : heap_(&heap),
      data_(static_cast<const void*>(strings.data())),
      count_(strings.size()),
      kind_(Kind::Strings),
      resource_kind_(resource_kind) {
  heap.RegisterRoot(*this);
}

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

Heap::Heap(std::size_t gc_threshold, GcScheduling scheduling) noexcept
    : gc_threshold_(std::max<std::size_t>(gc_threshold, 1)),
      minimum_gc_threshold_(gc_threshold_),
      large_block_cache_budget_(2U * std::min(minimum_gc_threshold_, kDefaultGcThreshold)),
      gc_scheduling_(scheduling),
      host_index_(*this),
      local_handles_(*this, next_root_identity_++) {}

Heap::~Heap() {
  DestroyAll();
}

Heap::Heap(Isolate& isolate, std::size_t gc_threshold, GcScheduling scheduling) noexcept
    : Heap(gc_threshold, scheduling) {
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

void Heap::ReleaseExternalStorage(void* storage, std::size_t bytes) noexcept {
  if (storage == nullptr) {
    return;
  }
  allocated_bytes_ -= bytes;
  ReleaseBlockStorage(storage, SelectBlockClass(bytes));
}

HeapObject* Heap::AllocateFuture(Future future) noexcept {
  return AllocateFutureObject(ObjectKind::Future, std::move(future));
}

HeapObject* Heap::AllocateIntegerFuture(std::optional<std::int64_t> value,
                                        const TypeSignature* signature,
                                        std::size_t tail_bytes) noexcept {
  assert(isolate_ != nullptr);
  const auto bytes = sizeof(HeapObject) + sizeof(Future) + tail_bytes;
  MaybeCollect(bytes);
  const auto block = SelectBlockClass(bytes);
  Allocation allocation;
  [[clang::always_inline]] allocation = AllocateBlock(block);
  if (allocation.memory == nullptr) [[unlikely]] {
    return nullptr;
  }
  auto* object = std::construct_at(static_cast<HeapObject*>(allocation.memory));
  object->kind = ObjectKind::Future;
  auto& isolate = *isolate_;
  ::new (StorageAfter<Future>(*object)) Future(isolate, isolate.scheduler(), value);
  object->SetTypeMetadata(signature);
  [[clang::always_inline]] Publish(*object, allocation);
  return object;
}

HeapObject* Heap::AllocateFutureObject(ObjectKind kind, Future&& future) noexcept {
  future.AttachHeap(*this);
  constexpr auto bytes = sizeof(HeapObject) + sizeof(Future);
  return AllocateObject(kind, bytes, [&future](HeapObject& object) {
    std::construct_at(StorageAfter<Future>(object), std::move(future).Internal());
  });
}

void Heap::ReleaseFutureFrame(HeapObject& output) noexcept {
  auto& future = *StorageAfter<Future>(output);
  auto& frame = *StorageAfter<ManagedFutureAwait>(future);
  output.auxiliary_length = static_cast<std::uint32_t>(FutureStorage::Plain);
  future.SetFrameOwner(nullptr);
  isolate_->scheduler().RemoveSuspendedFrame(ManagedFutureAwait::Bytes(frame.saved.size()));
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

HeapObject* Heap::AllocateCancellationToken(CancellationToken token) noexcept {
  return AllocateNativeObject(ObjectKind::CancellationToken, std::move(token));
}

CancellationToken* Heap::GetCancellationToken(const HeapObject& object) noexcept {
  return NativeOf<ObjectKind::CancellationToken, CancellationToken>(object);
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
  const auto requested_size = std::max(sizeof(HeapObject), field_offset + field_bytes);
  if (requested_size > std::numeric_limits<std::uint32_t>::max()) {
    return nullptr;
  }
  return AllocateObject(ObjectKind::Instance, requested_size, [&](HeapObject& object) {
    object.layout = &layout;
    object.inline_field_offset = static_cast<std::uint8_t>(field_offset);
    object.auxiliary_length = field_count;
    const auto header = std::as_writable_bytes(std::span(&object, 1));
    const std::span fields(header.subspan(field_offset).data(), field_bytes);
    static_assert(static_cast<std::uint8_t>(ValueKind::Null) == 0);
    std::uninitialized_fill_n(fields.data(), fields.size(), std::byte{0});
    for (std::uint32_t index = 0; index < initial_fields.size(); ++index) {
      FieldStorage::Store(fields, field_count, index, initial_fields.subspan(index).front());
    }
  });
}

void Heap::Publish(HeapObject& object, const Allocation& allocation) noexcept {
  object.mark_bit = barrier_state_.mark_bit;
  object.allocation_size = allocation.size;
  object.size_class = allocation.size_class;
  object.next = objects_;
  if (IsCollecting()) {
    TraceMarkedObject(object);
    DrainGrayIfSweeping();
  }
  objects_ = &object;
  ++object_count_;
}

void Heap::StartCollection() noexcept {
  if (IsCollecting()) {
    return;
  }

  barrier_state_.mark_bit ^= 1U;
  gray_ = nullptr;
  sweep_link_ = nullptr;
  barrier_state_.phase = GcPhase::Mark;
  MarkRoots();
}

void Heap::Step(std::size_t work_budget) noexcept {
  if (work_budget == 0) {
    return;
  }

  while (work_budget != 0 && IsCollecting()) {
    if (phase() == GcPhase::Mark) {
      if (gray_ != nullptr) {
        HeapObject* object = gray_;
        gray_ = object->gray_next;
        object->gray_next = nullptr;
        ProcessGrayObject(*object);
        --work_budget;
        continue;
      }
      // 执行可在增量步骤之间改写根槽位；进入清扫前重新捕获当前根。
      MarkRoots();
      if (gray_ != nullptr) {
        continue;
      }
      if (isolate_ != nullptr) {
        isolate_->reactivity().BeforeSweep();
      }
      barrier_state_.phase = GcPhase::Sweep;
      sweep_link_ = &objects_;
      continue;
    }

    HeapObject* object = *sweep_link_;
    if (object == nullptr) {
      if (!allocated_cacheable_block_) {
        work_budget = ReleaseCachedLargeBlocks(work_budget);
      }
      work_budget = ReleaseExcessCachedPages(work_budget);
      if (work_budget == 0) {
        return;
      }
      FinishSweep();
      continue;
    }

    if (object->mark_bit != barrier_state_.mark_bit) {
      *sweep_link_ = object->next;
      ReleaseRaw(*object);
      --object_count_;
    } else {
      sweep_link_ = &object->next;
    }
    --work_budget;
  }
}

void Heap::FinishCollection() noexcept {
  Step(std::numeric_limits<std::size_t>::max());
}

void Heap::Collect() noexcept {
  StartCollection();
  FinishCollection();
}

void Heap::AppendExternalRoots(std::vector<ExternalResourceInfo>& result) const {
  local_handles_.AppendExternalRoots(result);
  for (auto* root = roots_; root != nullptr; root = root->next_) {
    const auto kind = root->resource_kind_;
    if (!kind) {
      continue;
    }
    result.push_back({.kind = *kind, .identity = root->identity_, .references = 1});
  }
}

void Heap::MarkRoots() noexcept {
  local_handles_.Trace();
  if (isolate_ != nullptr) {
    const auto& scheduler = isolate_->scheduler();
    scheduler.TraceManagedTimers(*this);
    scheduler.TraceManagedMicrotasks(*this);
  }
  for (auto* frame = native_stack_roots_; frame != nullptr; frame = frame->previous) {
    for (const Value value : std::span(frame->values, frame->count)) {
      MarkValue(value);
    }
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
    for (const Value value : std::span(static_cast<const Value*>(root.data_), root.count_)) {
      MarkValue(value);
    }
  } else if (root.kind_ == RootRange::Kind::StridedValues) {
    const std::span bytes(static_cast<const std::byte*>(root.data_), root.count_ * root.stride_);
    for (std::size_t index = 0; index < root.count_; ++index) {
      Value value;
      std::memcpy(&value, bytes.subspan(index * root.stride_).data(), sizeof(value));
      MarkValue(value);
    }
  } else if (root.kind_ == RootRange::Kind::Strings) {
    for (auto* string : std::span(static_cast<StringObject* const*>(root.data_), root.count_)) {
      MarkReference(string);
    }
  } else if (root.kind_ == RootRange::Kind::InstanceFields) {
    const auto& storage = *static_cast<const InstanceStorage*>(root.data_);
    const auto fields = storage.fields();
    for (std::uint32_t index = 0; index < storage.count; ++index) {
      MarkValue(FieldStorage::Load(fields, storage.count, index));
    }
  }
}

void Heap::MarkReference(HeapObject* object) noexcept {
  if (object != nullptr) {
    MarkObject(*object);
  }
}

void Heap::MarkReference(StringObject* string) noexcept {
  if (string != nullptr) {
    MarkObject(string->header_);
  }
}

void Heap::MarkValue(Value value) noexcept {
  if (value.IsObject() && value.AsObject() != nullptr) {
    MarkObject(*value.AsObject());
  } else if (value.IsString() && value.AsString() != nullptr) {
    MarkObject(value.AsString()->header_);
  }
}

void Heap::MarkObject(HeapObject& object) noexcept {
  if (object.mark_bit == barrier_state_.mark_bit) {
    return;
  }
  object.mark_bit = barrier_state_.mark_bit;
  TraceMarkedObject(object);
}

void Heap::TraceMarkedObject(HeapObject& object) noexcept {
  if (object.kind == ObjectKind::Instance) {
    const auto& layout = *object.layout;
    if (object.inline_field_offset != 0 && layout.reference_fields_.empty() && !layout.callable_) {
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
  object.gray_next = gray_;
  gray_ = &object;
}

void Heap::ProcessGrayObject(HeapObject& object) noexcept {
  if (object.layout != nullptr) {
    MarkReference(object.layout->program_owner_);
  }
  switch (object.kind) {
    case ObjectKind::Instance:
      break;
    case ObjectKind::RegExp:
    case ObjectKind::RegExpMatch:
      MarkRegExp(object);
      return;
    case ObjectKind::ByteData:
      MarkByteData(object);
      return;
    case ObjectKind::ValueSlots:
      for (const auto value : ValueSlots(object)) {
        MarkValue(value);
      }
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
        const auto& frame = *StorageAfter<ManagedFutureAwait>(future);
        MarkObject(*frame.program);
        MarkObject(*frame.source);
        for (const auto value : frame.saved) {
          MarkValue(value);
        }
      }
      return;
    }
    case ObjectKind::Exception:
      MarkObject(*ExceptionData::From(object).payload);
      return;
    case ObjectKind::Collection:
      MarkCollection(object);
      return;
    case ObjectKind::Array:
      MarkArray(object);
      return;
    case ObjectKind::ReactiveList:
      MarkObject(*reactive_internal::List(object).backing);
      return;
    case ObjectKind::ReactiveDependency:
      MarkObject(*reactive_internal::Dependency(object).owner);
      return;
    default:
      return;
  }
  if (auto* environment = NativeEnvironment(object)) {
    MarkObject(*environment);
  }
  const auto fields = ObjectFieldStorage(object);
  const auto count = object.layout->field_count();
  for (std::uint32_t index : object.layout->reference_fields()) {
    MarkValue(FieldStorage::Load(fields, count, index));
  }
}

void Heap::DrainGray() noexcept {
  while (gray_ != nullptr) {
    HeapObject* object = gray_;
    gray_ = object->gray_next;
    object->gray_next = nullptr;
    ProcessGrayObject(*object);
  }
}

[[clang::noinline]] void Heap::DrainGrayIfSweeping() noexcept {
  if (phase() == GcPhase::Sweep) {
    DrainGray();
  }
}

void Heap::WriteBarrierSlow(Value value) noexcept {
  MarkValue(value);
  DrainGrayIfSweeping();
}

void Heap::WriteRootBarrier(std::span<const Value> values) noexcept {
  if (!IsCollecting()) {
    return;
  }
  for (const auto value : values) {
    MarkValue(value);
  }
  DrainGrayIfSweeping();
}

void Heap::WriteRootBarrier(const Future& future) noexcept {
  if (!IsCollecting()) {
    return;
  }
  future.Trace(*this);
  DrainGrayIfSweeping();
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

void* Heap::AllocateLargeBlock(std::size_t bytes) noexcept {
  const auto cacheable = bytes <= kLargestCachedBlock;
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
  auto* memory = ::operator new(bytes, std::nothrow);
  if (memory != nullptr) {
    committed_bytes_ += bytes;
    allocated_cacheable_block_ |= cacheable;
  }
  return memory;
}

void Heap::ReleaseLargeBlock(void* memory, std::size_t bytes) noexcept {
  // 保留至多两个默认 GC 阈值的空闲大块，较小的 Heap 按自己的阈值缩减。
  // 上限同时限制每档查找的长度，避免一次回收留下与历史峰值成比例的链。
  if (bytes <= kLargestCachedBlock && bytes <= large_block_cache_budget_ - cached_large_bytes_) {
    auto& head = cached_large_blocks_[LargeBlockBin(bytes)];
    head = std::construct_at(static_cast<CachedLargeBlock*>(memory),
                             CachedLargeBlock{.next = head, .bytes = bytes});
    cached_large_bytes_ += bytes;
    return;
  }
  committed_bytes_ -= bytes;
  ::operator delete(memory);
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
    // 空页不含活槽；重新开放已提交前缀，按新工作集逐步提交尾部。
    page->free_blocks = nullptr;
    page->initialized = 0;
    if (page->committed > initial_bytes) {
      const auto unused = page->committed - initial_bytes;
      const auto storage =
          std::span(std::as_writable_bytes(std::span(page, 1)).data(), page->committed);
      internal::DecommitHeapBlockPage(storage.subspan(initial_bytes).data(), unused);
      page->committed = initial_bytes;
      committed_bytes_ -= unused;
    }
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
  pooled_live_bytes_ -= block.bytes;
  const auto class_index = block.index;
  const auto address = std::bit_cast<std::uintptr_t>(memory) & ~(page_bytes - 1U);
  auto* page = std::bit_cast<BlockPage*>(address);
  const auto capacity = BlockCapacity(class_index);
  if (page->used == capacity) [[unlikely]] {
    internal::PrependIntrusive(*page, available_pages_[class_index], &BlockPage::next,
                               &BlockPage::previous_link);
  }
  page->free_blocks = std::construct_at(static_cast<FreeBlock*>(memory), page->free_blocks);
  --page->used;
  if (page->used == 0U) [[unlikely]] {
    internal::UnlinkIntrusive(*page, &BlockPage::next, &BlockPage::previous_link);
    internal::PrependIntrusive(*page, empty_pages_[class_index], &BlockPage::next,
                               &BlockPage::previous_link);
  }
}

void Heap::ReleaseRaw(HeapObject& object) noexcept {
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
      const std::unique_ptr<CancellationToken> owned(
          static_cast<CancellationToken*>(object.native_payload()));
      break;
    }
    case ObjectKind::ValueSlots:
      ReleaseExternalStorage(object.native_payload(), object.length * sizeof(Value));
      break;
    default:
      break;
  }
  void* memory = &object;
  // StringObject 仅含可平凡析构的对象头；复用或释放存储即结束其生命周期。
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
    StartCollection();
  }
  if (gc_scheduling_ == GcScheduling::kAutomatic) {
    Step(kAutomaticWork);
  }
}

void Heap::ReleasePage(BlockPage& page) noexcept {
  const auto committed = page.committed;
  internal::UnlinkIntrusive(page, &BlockPage::next, &BlockPage::previous_link);
  std::destroy_at(&page);
  internal::ReleaseHeapBlockPage(&page);
  committed_bytes_ -= committed;
}

std::size_t Heap::ReleaseExcessCachedPages(std::size_t work_budget) noexcept {
  // 复用预算只跟随池中活槽；原生资源压力和独立大块不会复用小对象页，不能放大缓存。
  // 释放也消耗增量工作预算，页面卸载不会把历史高峰变成一次同步清理停顿。
  const auto cache_budget = std::max(minimum_gc_threshold_, pooled_live_bytes_);
  for (std::size_t index = empty_pages_.size(); index != 0 && work_budget != 0; --index) {
    const auto class_index = index - 1U;
    auto& head = empty_pages_[class_index];
    while (head != nullptr &&
           committed_bytes_ - allocated_bytes_ - cached_large_bytes_ > cache_budget &&
           work_budget != 0) {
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
      ::operator delete(block);
      committed_bytes_ -= bytes;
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
  allocated_cacheable_block_ = false;
  ReleaseRetiredNativePrograms();
  if (isolate_ != nullptr) {
    isolate_->CollectNativeMetadata();
  }
  barrier_state_.phase = GcPhase::Idle;
  sweep_link_ = nullptr;
  const auto threshold = [&] {
    const auto doubled_live_size = allocated_bytes_ > std::numeric_limits<std::size_t>::max() / 2
                                       ? std::numeric_limits<std::size_t>::max()
                                       : allocated_bytes_ * 2;
    return std::max(minimum_gc_threshold_, doubled_live_size);
  };
  // 先允许缩表分配，再按缩表后的实际存量确定下一轮回收阈值。
  gc_threshold_ = threshold();
  host_index_.CompactAfterCollection();
  gc_threshold_ = threshold();
}

void Heap::DestroyAll() noexcept {
  while (objects_ != nullptr) {
    HeapObject* object = objects_;
    objects_ = object->next;
    ReleaseRaw(*object);
  }
  object_count_ = 0;
  ReleaseRetiredNativePrograms();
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
