#include "runtime/reactivity/list.h"

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <expected>
#include <limits>
#include <optional>
#include <span>
#include <tuple>

#include "base/execution_status.h"

#include "runtime/heap/array_storage.h"
#include "runtime/heap/element_storage.h"
#include "runtime/heap/heap.h"
#include "runtime/heap/native_buffer.h"
#include "runtime/isolate/isolate.h"
#include "runtime/reactivity/context.h"
#include "runtime/reactivity/list_batch.h"
#include "runtime/reactivity/list_storage.h"
#include "runtime/reactivity/native_computed.h"
#include "runtime/reactivity/value_comparison.h"
#include "runtime/value/object.h"
#include "runtime/value/value.h"

namespace vela::runtime {
namespace {

using reactive_internal::List;
constexpr std::size_t kInlineEncodedElementBytes = 64;

std::expected<void, ExecutionStatus> PrepareCapacity(Heap& heap,
                                                     HeapObject& backing,
                                                     std::uint64_t required) {
  constexpr auto kMaximum = std::numeric_limits<std::uint32_t>::max();
  if (required > kMaximum) {
    return std::unexpected(ExecutionStatus::OutOfMemory);
  }
  const auto capacity = *Heap::ArrayCapacity(backing);
  if (required <= capacity) {
    return {};
  }
  const auto next =
      std::max(required, std::min<std::uint64_t>(kMaximum, std::uint64_t{capacity} * 2));
  const auto reserved = heap.ReserveArray(backing, next);
  return reserved ? std::expected<void, ExecutionStatus>{}
                  : std::unexpected(ArrayExecutionStatus(reserved.error()));
}

std::expected<void, ExecutionStatus> PrepareSplice(Isolate& isolate,
                                                   HeapObject& list,
                                                   std::uint32_t index,
                                                   std::uint32_t removed,
                                                   std::span<const std::byte> inserted,
                                                   std::uint32_t result_length) {
  if (List(list).consumers == 0) {
    return {};
  }
  const auto journal = isolate.reactivity().EnsureListJournal();
  return journal ? (*journal)->PrepareSplice(list, index, removed, inserted, result_length)
                 : std::unexpected(journal.error());
}

std::expected<void, ExecutionStatus> PrepareSnapshot(Isolate& isolate,
                                                     HeapObject& list,
                                                     std::uint32_t result_length) {
  if (List(list).consumers == 0) {
    return {};
  }
  const auto journal = isolate.reactivity().EnsureListJournal();
  return journal ? (*journal)->PrepareSnapshot(list, result_length)
                 : std::unexpected(journal.error());
}

}  // namespace

std::expected<HeapObject*, ExecutionStatus> ReactiveList::Create(Isolate& isolate,
                                                                 const ArrayLayout& layout,
                                                                 std::span<const Value> values) {
  for (const auto value : values) {
    if (!Heap::IsValueOfType(value, layout.element)) {
      return std::unexpected(ExecutionStatus::TypeError);
    }
  }
  auto& heap = isolate.heap();
  const RootRange roots(heap, values.data(), values.size(), std::nullopt);
  auto* list = heap.AllocateReactiveList(layout, values.size());
  if (list == nullptr) {
    return std::unexpected(ExecutionStatus::OutOfMemory);
  }
  auto& backing = *List(*list).backing;
  for (std::size_t index = 0; index < values.size(); ++index) {
    std::ignore = heap.SetElement(backing, static_cast<std::uint32_t>(index), values[index]);
  }
  return list;
}

std::expected<void, ExecutionStatus> ReactiveList::Observe(Isolate& isolate, HeapObject& list) {
  if (list.kind != ObjectKind::ReactiveList) {
    return std::unexpected(ExecutionStatus::TypeError);
  }
  auto& context = isolate.reactivity();
  if (context.collector() == nullptr) {
    return {};
  }
  const auto retained = Value::Object(&list);
  const RootRange root(isolate.heap(), &retained, 1, std::nullopt);
  const auto stamp = context.ObserveSource(list, {});
  if (!stamp) {
    return std::unexpected(stamp.error());
  }
  const auto recorded = RecordReactiveRead(isolate, list, **stamp, ReactiveDependencyKind::List);
  return recorded ? std::expected<void, ExecutionStatus>{} : std::unexpected(recorded.error());
}

std::expected<std::uint32_t, ExecutionStatus> ReactiveList::Length(Isolate& isolate,
                                                                   HeapObject& list) {
  const auto observed = Observe(isolate, list);
  return observed ? std::expected<std::uint32_t, ExecutionStatus>(List(list).backing->length)
                  : std::unexpected(observed.error());
}

std::expected<std::uint32_t, ExecutionStatus> ReactiveList::Capacity(
    const HeapObject& list) noexcept {
  if (list.kind != ObjectKind::ReactiveList) {
    return std::unexpected(ExecutionStatus::TypeError);
  }
  return *Heap::ArrayCapacity(*List(list).backing);
}

std::uint64_t ReactiveList::Version(const HeapObject& list) noexcept {
  return List(list).version;
}

std::uint64_t ReactiveList::Structure(const HeapObject& list) noexcept {
  return List(list).structure;
}

std::expected<Value, ExecutionStatus> ReactiveList::Get(Isolate& isolate,
                                                        HeapObject& list,
                                                        std::uint32_t index) {
  const auto retained = Value::Object(&list);
  const RootRange root(isolate.heap(), &retained, 1, std::nullopt);
  const auto observed = Observe(isolate, list);
  if (!observed) {
    return std::unexpected(observed.error());
  }
  const auto value = isolate.heap().GetElement(*List(list).backing, index);
  return value ? std::expected<Value, ExecutionStatus>(*value)
               : std::unexpected(ArrayExecutionStatus(value.error()));
}

std::expected<void, ExecutionStatus> ReactiveList::CheckWrite(Isolate& isolate, HeapObject& list) {
  if (list.kind != ObjectKind::ReactiveList) {
    return std::unexpected(ExecutionStatus::TypeError);
  }
  const auto permission = isolate.reactivity().CheckWrite();
  if (!permission) {
    return permission;
  }
  return List(list).readers == 0 ? std::expected<void, ExecutionStatus>{}
                                 : std::unexpected(ExecutionStatus::ReactiveBorrowConflict);
}

void ReactiveList::Changed(Isolate& isolate, HeapObject& list) noexcept {
  ++List(list).version;
  isolate.reactivity().SourceChanged(list, {});
}

void ReactiveList::ReplacePrepared(Isolate& isolate,
                                   HeapObject& list,
                                   std::uint32_t index,
                                   std::uint32_t removed,
                                   std::span<const std::byte> inserted) noexcept {
  auto& storage = List(list);
  auto& backing = *storage.backing;
  const auto& layout = *list.array_layout();
  const auto stride = layout.element_size();
  const auto count = static_cast<std::uint32_t>(inserted.size() / stride);
  const auto bytes = internal::ArrayBytes(backing, layout);
  const auto tail = static_cast<std::size_t>(backing.length - index - removed) * stride;
  if (tail != 0 && count != removed) {
    std::memmove(bytes.subspan(static_cast<std::size_t>(index + count) * stride).data(),
                 bytes.subspan(static_cast<std::size_t>(index + removed) * stride).data(), tail);
  }
  const auto target = bytes.subspan(static_cast<std::size_t>(index) * stride, inserted.size());
  if (!inserted.empty()) {
    std::memcpy(target.data(), inserted.data(), inserted.size());
  }
  backing.length = backing.length - removed + count;
  internal::ArrayBuffer(backing).integer_range = internal::IntegerArrayRange::Unknown;
  isolate.heap().WriteBarrier(backing, layout, target);
  Changed(isolate, list);
}

std::expected<void, ExecutionStatus> ReactiveList::EditValue(Isolate& isolate,
                                                             HeapObject& list,
                                                             std::uint32_t index,
                                                             std::uint32_t removed,
                                                             Value value) {
  auto& heap = isolate.heap();
  const std::array retained{Value::Object(&list), value};
  const RootRange roots(heap, retained.data(), retained.size(), std::nullopt);
  auto& backing = *List(list).backing;
  const auto& layout = *list.array_layout();
  if (!Heap::IsValueOfType(value, layout.element)) {
    return std::unexpected(ExecutionStatus::TypeError);
  }
  const auto length = std::uint64_t{backing.length} + 1 - removed;
  const auto capacity = PrepareCapacity(heap, backing, length);
  if (!capacity) {
    return capacity;
  }
  NativeBuffer<std::byte, kInlineEncodedElementBytes> encoded(heap, layout.element_size());
  if (!encoded.IsAllocated()) {
    return std::unexpected(ExecutionStatus::OutOfMemory);
  }
  StoreElementStorage(layout, encoded.values(), 0, value);
  const auto prepared = PrepareSplice(isolate, list, index, removed, encoded.values(),
                                      static_cast<std::uint32_t>(length));
  if (!prepared) {
    return prepared;
  }
  ReplacePrepared(isolate, list, index, removed, encoded.values());
  return {};
}

std::expected<void, ExecutionStatus> ReactiveList::Set(Isolate& isolate,
                                                       HeapObject& list,
                                                       std::uint32_t index,
                                                       Value value) {
  const auto permission = CheckWrite(isolate, list);
  if (!permission) {
    return permission;
  }
  const std::array retained{Value::Object(&list), value};
  const RootRange roots(isolate.heap(), retained.data(), retained.size(), std::nullopt);
  const auto previous = isolate.heap().GetElement(*List(list).backing, index);
  if (!previous) {
    return std::unexpected(ArrayExecutionStatus(previous.error()));
  }
  if (!Heap::IsValueOfType(value, list.array_layout()->element)) {
    return std::unexpected(ExecutionStatus::TypeError);
  }
  return IsSameReactiveValue(*previous, value) ? std::expected<void, ExecutionStatus>{}
                                               : EditValue(isolate, list, index, 1, value);
}

std::expected<std::uint32_t, ExecutionStatus> ReactiveList::Push(Isolate& isolate,
                                                                 HeapObject& list,
                                                                 Value value) {
  const auto permission = CheckWrite(isolate, list);
  if (!permission) {
    return std::unexpected(permission.error());
  }
  const auto edited = EditValue(isolate, list, List(list).backing->length, 0, value);
  if (!edited) {
    return std::unexpected(edited.error());
  }
  ++List(list).structure;
  return List(list).backing->length;
}

std::expected<Value, ExecutionStatus> ReactiveList::Pop(Isolate& isolate, HeapObject& list) {
  const auto permission = CheckWrite(isolate, list);
  if (!permission) {
    return std::unexpected(permission.error());
  }
  const auto length = List(list).backing->length;
  if (length == 0) {
    return Value::Null();
  }
  const auto retained = Value::Object(&list);
  const RootRange roots(isolate.heap(), &retained, 1, std::nullopt);
  const auto previous = isolate.heap().GetElement(*List(list).backing, length - 1);
  if (!previous) {
    return std::unexpected(ArrayExecutionStatus(previous.error()));
  }
  const RootRange value_root(isolate.heap(), &*previous, 1, std::nullopt);
  const auto prepared = PrepareSplice(isolate, list, length - 1, 1, {}, length - 1);
  if (!prepared) {
    return std::unexpected(prepared.error());
  }
  ReplacePrepared(isolate, list, length - 1, 1, {});
  ++List(list).structure;
  return *previous;
}

std::expected<Value, ExecutionStatus> ReactiveList::Shift(Isolate& isolate, HeapObject& list) {
  const auto permission = CheckWrite(isolate, list);
  if (!permission) {
    return std::unexpected(permission.error());
  }
  const auto length = List(list).backing->length;
  if (length == 0) {
    return Value::Null();
  }
  const auto retained = Value::Object(&list);
  const RootRange roots(isolate.heap(), &retained, 1, std::nullopt);
  const auto previous = isolate.heap().GetElement(*List(list).backing, 0);
  if (!previous) {
    return std::unexpected(ArrayExecutionStatus(previous.error()));
  }
  const RootRange value_root(isolate.heap(), &*previous, 1, std::nullopt);
  const auto prepared = PrepareSplice(isolate, list, 0, 1, {}, length - 1);
  if (!prepared) {
    return std::unexpected(prepared.error());
  }
  ReplacePrepared(isolate, list, 0, 1, {});
  ++List(list).structure;
  return *previous;
}

std::expected<void, ExecutionStatus> ReactiveList::Splice(Isolate& isolate,
                                                          HeapObject& list,
                                                          std::uint32_t index,
                                                          std::uint32_t removed,
                                                          HeapObject& inserted) {
  const auto permission = CheckWrite(isolate, list);
  if (!permission) {
    return permission;
  }
  const auto& layout = *list.array_layout();
  if (inserted.kind != ObjectKind::Array || inserted.array_layout() != &layout) {
    return std::unexpected(ExecutionStatus::TypeError);
  }
  auto& backing = *List(list).backing;
  if (index > backing.length || removed > backing.length - index) {
    return std::unexpected(ExecutionStatus::IndexOutOfBounds);
  }
  if (removed == 0 && inserted.length == 0) {
    return {};
  }
  const std::array retained{Value::Object(&list), Value::Object(&inserted)};
  const RootRange roots(isolate.heap(), retained.data(), retained.size(), std::nullopt);
  const auto length = std::uint64_t{backing.length} - removed + inserted.length;
  const auto capacity = PrepareCapacity(isolate.heap(), backing, length);
  if (!capacity) {
    return capacity;
  }
  const auto bytes = internal::ElementBytes(inserted, layout, inserted.length);
  const auto prepared =
      PrepareSplice(isolate, list, index, removed, bytes, static_cast<std::uint32_t>(length));
  if (!prepared) {
    return prepared;
  }
  ReplacePrepared(isolate, list, index, removed, bytes);
  ++List(list).structure;
  return {};
}

std::expected<void, ExecutionStatus> ReactiveList::ReplaceAll(Isolate& isolate,
                                                              HeapObject& list,
                                                              HeapObject& values) {
  const auto permission = CheckWrite(isolate, list);
  if (!permission) {
    return permission;
  }
  const auto& layout = *list.array_layout();
  if (values.kind != ObjectKind::Array || values.array_layout() != &layout) {
    return std::unexpected(ExecutionStatus::TypeError);
  }
  const std::array retained{Value::Object(&list), Value::Object(&values)};
  const RootRange roots(isolate.heap(), retained.data(), retained.size(), std::nullopt);
  auto& backing = *List(list).backing;
  const auto capacity = PrepareCapacity(isolate.heap(), backing, values.length);
  if (!capacity) {
    return capacity;
  }
  const auto prepared = PrepareSnapshot(isolate, list, values.length);
  if (!prepared) {
    return prepared;
  }
  ReplacePrepared(isolate, list, 0, backing.length,
                  internal::ElementBytes(values, layout, values.length));
  ++List(list).structure;
  return {};
}

std::expected<void, ExecutionStatus> ReactiveList::Fill(Isolate& isolate,
                                                        HeapObject& list,
                                                        Value value,
                                                        std::uint32_t start,
                                                        std::uint32_t end) {
  const auto permission = CheckWrite(isolate, list);
  if (!permission) {
    return permission;
  }
  auto& heap = isolate.heap();
  const auto& layout = *list.array_layout();
  if (!Heap::IsValueOfType(value, layout.element)) {
    return std::unexpected(ExecutionStatus::TypeError);
  }
  auto& backing = *List(list).backing;
  if (start > end || end > backing.length) {
    return std::unexpected(ExecutionStatus::IndexOutOfBounds);
  }
  if (start == end) {
    return {};
  }
  const std::array retained{Value::Object(&list), value};
  const RootRange roots(heap, retained.data(), retained.size(), std::nullopt);
  std::uint32_t index = start;
  for (; index < end; ++index) {
    const auto previous = heap.GetElement(backing, index);
    if (!previous) {
      return std::unexpected(ArrayExecutionStatus(previous.error()));
    }
    if (!IsSameReactiveValue(*previous, value)) {
      break;
    }
  }
  if (index == end) {
    return {};
  }
  if (List(list).consumers != 0) {
    const auto length = end - start;
    const auto bytes = static_cast<std::size_t>(length) * layout.element_size();
    NativeBuffer<std::byte, kInlineEncodedElementBytes> encoded(heap, bytes);
    if (!encoded.IsAllocated()) {
      return std::unexpected(ExecutionStatus::OutOfMemory);
    }
    for (std::uint32_t item = 0; item < length; ++item) {
      StoreElementStorage(layout, encoded.values(), item, value);
    }
    const auto prepared =
        PrepareSplice(isolate, list, start, length, encoded.values(), backing.length);
    if (!prepared) {
      return prepared;
    }
  }
  std::ignore = heap.FillArray(backing, value, start, end);
  Changed(isolate, list);
  return {};
}

std::expected<void, ExecutionStatus> ReactiveList::Reverse(Isolate& isolate, HeapObject& list) {
  const auto permission = CheckWrite(isolate, list);
  if (!permission) {
    return permission;
  }
  auto& backing = *List(list).backing;
  if (backing.length < 2) {
    return {};
  }
  const auto retained = Value::Object(&list);
  const RootRange roots(isolate.heap(), &retained, 1, std::nullopt);
  const auto prepared = PrepareSnapshot(isolate, list, backing.length);
  if (!prepared) {
    return prepared;
  }
  std::ignore = Heap::ReverseArray(backing);
  ++List(list).structure;
  Changed(isolate, list);
  return {};
}

std::expected<void, ExecutionStatus> ReactiveList::Clear(Isolate& isolate, HeapObject& list) {
  const auto permission = CheckWrite(isolate, list);
  if (!permission) {
    return permission;
  }
  const auto length = List(list).backing->length;
  if (length == 0) {
    return {};
  }
  const auto retained = Value::Object(&list);
  const RootRange roots(isolate.heap(), &retained, 1, std::nullopt);
  const auto prepared = PrepareSplice(isolate, list, 0, length, {}, 0);
  if (!prepared) {
    return prepared;
  }
  ReplacePrepared(isolate, list, 0, length, {});
  ++List(list).structure;
  return {};
}

std::expected<void, ExecutionStatus> ReactiveList::Reserve(Isolate& isolate,
                                                           HeapObject& list,
                                                           std::size_t capacity) {
  const auto permission = CheckWrite(isolate, list);
  if (!permission) {
    return permission;
  }
  const auto retained = Value::Object(&list);
  const RootRange roots(isolate.heap(), &retained, 1, std::nullopt);
  const auto reserved = isolate.heap().ReserveArray(*List(list).backing, capacity);
  return reserved ? std::expected<void, ExecutionStatus>{}
                  : std::unexpected(ArrayExecutionStatus(reserved.error()));
}

std::expected<HeapObject*, ExecutionStatus> ReactiveList::Slice(Isolate& isolate,
                                                                HeapObject& list,
                                                                std::uint32_t start,
                                                                std::uint32_t end) {
  const auto retained = Value::Object(&list);
  const RootRange roots(isolate.heap(), &retained, 1, std::nullopt);
  const auto observed = Observe(isolate, list);
  if (!observed) {
    return std::unexpected(observed.error());
  }
  const auto array = isolate.heap().SliceArray(*List(list).backing, start, end);
  return array ? std::expected<HeapObject*, ExecutionStatus>(*array)
               : std::unexpected(ArrayExecutionStatus(array.error()));
}

std::expected<HeapObject*, ExecutionStatus> ReactiveList::Clone(Isolate& isolate,
                                                                HeapObject& list) {
  const auto length = Length(isolate, list);
  if (!length) {
    return std::unexpected(length.error());
  }
  const auto retained = Value::Object(&list);
  const RootRange roots(isolate.heap(), &retained, 1, std::nullopt);
  auto* copy = isolate.heap().AllocateReactiveList(*list.array_layout(), *length);
  if (copy == nullptr) {
    return std::unexpected(ExecutionStatus::OutOfMemory);
  }
  auto& backing = *List(*copy).backing;
  const auto& layout = *list.array_layout();
  const auto input = internal::ElementBytes(*List(list).backing, layout, *length);
  const auto target = internal::ElementBytes(backing, layout, *length);
  if (!input.empty()) {
    std::memcpy(target.data(), input.data(), input.size());
  }
  isolate.heap().WriteBarrier(backing, layout, target);
  return copy;
}

}  // namespace vela::runtime
