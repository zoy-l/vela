#include <optional>
#include "base/execution_status.h"
#include "base/inline_layout.h"
#include "runtime/heap/heap.h"

#include <algorithm>
#include <array>
#include <bit>
#include <cassert>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <expected>
#include <limits>
#include <memory>
#include <span>
#include <utility>

#include "base/execution_limits.h"
#include "base/utf8.h"
#include "runtime/heap/array_storage.h"
#include "runtime/heap/element_storage.h"
#include "runtime/heap/field_storage.h"
#include "runtime/heap/gc_work_budget.h"
#include "runtime/heap/instance_storage.h"
#include "runtime/strings/string.h"
#include "runtime/value/object.h"
#include "runtime/value/value.h"

namespace vela::runtime {

ExecutionStatus ArrayExecutionStatus(ArrayAccessError error) {
  switch (error) {
    case ArrayAccessError::NotArray:
    case ArrayAccessError::ElementTypeMismatch:
      return ExecutionStatus::TypeError;
    case ArrayAccessError::OutOfBounds:
      return ExecutionStatus::IndexOutOfBounds;
    case ArrayAccessError::OutOfMemory:
      return ExecutionStatus::OutOfMemory;
  }
  std::unreachable();
}
namespace {

void UpdateIntegerRange(HeapObject& array, Value value) noexcept {
  auto& range = internal::ArrayBuffer(array).integer_range;
  // 仅无标签 int 数组能持有窄域事实，调用方已通过 ValueLayout/IsValueOfType 验证写入。
  if (range != internal::IntegerArrayRange::Unknown) {
    const auto integer = value.AsInteger();
    if (std::bit_cast<std::uint64_t>(integer) > internal::kNonnegative31Mask) {
      range = std::in_range<std::int32_t>(integer) ? internal::IntegerArrayRange::Signed32
                                                   : internal::IntegerArrayRange::Unknown;
    }
  }
}

std::uint32_t AppendIntegersBelow(std::span<const std::int64_t> input,
                                  std::span<std::int64_t> output,
                                  std::int64_t threshold) noexcept {
  constexpr std::size_t kElementsPerMask = 8;
  std::uint32_t written = 0;
  while (input.size() >= kElementsPerMask) {
    const auto block = input.first<kElementsPerMask>();
    std::uint32_t matches = 0;
    for (std::size_t lane = 0; lane < kElementsPerMask; ++lane) {
      matches |= static_cast<std::uint32_t>(block[lane] < threshold) << lane;
    }
    while (matches != 0) {
      const auto lane = static_cast<std::size_t>(std::countr_zero(matches));
      output[written++] = block[lane];
      matches &= matches - 1;
    }
    input = input.subspan(kElementsPerMask);
  }
  for (const auto value : input) {
    if (value < threshold) {
      output[written++] = value;
    }
  }
  return written;
}

}  // namespace

std::expected<const ArrayLayout*, ArrayAccessError> Heap::ElementLayout(
    const HeapObject& array,
    std::uint32_t index) noexcept {
  if (array.kind != ObjectKind::Array) {
    return std::unexpected(ArrayAccessError::NotArray);
  }
  if (index >= array.length) {
    return std::unexpected(ArrayAccessError::OutOfBounds);
  }
  return array.array_layout();
}

std::expected<const ArrayLayout*, ArrayAccessError> Heap::ValueLayout(const HeapObject& array,
                                                                      Value value) noexcept {
  if (array.kind != ObjectKind::Array) {
    return std::unexpected(ArrayAccessError::NotArray);
  }
  const auto* layout = array.array_layout();
  if (!Heap::IsValueOfType(value, layout->element)) {
    return std::unexpected(ArrayAccessError::ElementTypeMismatch);
  }
  return layout;
}

std::expected<std::uint32_t, ArrayAccessError> Heap::FilterIntegerRange(
    const HeapObject& source,
    std::size_t start,
    HeapObject& output,
    std::int64_t limit) noexcept {
  const auto* layout = ArrayTypeOf(source);
  if (layout == nullptr || !internal::HasPlainIntegerStorage(*layout) || &output == &source ||
      ArrayTypeOf(output) != layout) {
    return std::unexpected(ArrayAccessError::ElementTypeMismatch);
  }
  if (start > source.length) {
    return std::unexpected(ArrayAccessError::OutOfBounds);
  }
  const auto count = std::min<std::size_t>(source.length - start, kNativeMaximumUnpolledIterations);
  auto& buffer = internal::ArrayBuffer(output);
  if (count > buffer.capacity - output.length) {
    return std::unexpected(ArrayAccessError::OutOfBounds);
  }
  const auto range = internal::ArrayBuffer(source).integer_range;
  // 结果独占且已预留源长度。每个有界片段只发布一次逻辑长度与修改版本，保持元素次序。
  if (limit > 0 || range != internal::IntegerArrayRange::Nonnegative31) {
    const auto values =
        ElementSlots<std::int64_t>(internal::ElementBytes(source, *layout, source.length));
    const auto target = ElementSlots<std::int64_t>(internal::ArrayBytes(output, *layout));
    const auto written =
        AppendIntegersBelow(values.subspan(start, count), target.subspan(output.length), limit);
    if (written != 0) {
      buffer.integer_range = std::min(buffer.integer_range, range);
      buffer.mutation += written;
      output.length += written;
    }
  }
  return static_cast<std::uint32_t>(start + count);
}

HeapObject* Heap::AllocateArray(const ArrayLayout& layout, std::size_t length) noexcept {
  return AllocateArrayStorage(
      layout, length, length, [&](HeapObject&, std::span<std::byte> storage) {
        if (layout.record_fields != 0 || layout.value_layout != nullptr) {
          std::uninitialized_value_construct_n(storage.data(), storage.size());
        } else {
          VisitElementStorage(layout, storage, [](auto elements) {
            std::uninitialized_value_construct_n(elements.data(), elements.size());
          });
        }
      });
}

HeapObject* Heap::AllocateMapResultArray(const ArrayLayout& layout, std::size_t length) noexcept {
  if (layout.HasReferences()) {
    return AllocateArray(layout, length);
  }
  // map 的私有结果在成功返回前逐项写满。整数范围保持未知，避免使用未初始化元素的证明。
  return AllocateArrayStorage(
      layout, length, length, [&](HeapObject& object, std::span<std::byte>) {
        if (layout.element.kind == ValueKind::Integer) {
          internal::ArrayBuffer(object).integer_range = internal::IntegerArrayRange::Unknown;
        }
      });
}

HeapObject* Heap::AllocateReservedArray(const ArrayLayout& layout, std::size_t capacity) noexcept {
  return AllocateArrayStorage(layout, 0, capacity, [](HeapObject&, std::span<std::byte>) {});
}

HeapObject* Heap::AllocateCodePoints(const ArrayLayout& layout,
                                     const StringObject& string) noexcept {
  assert(internal::HasPlainIntegerStorage(layout));
  static_assert(kUnicodeMaximum <= internal::kNonnegative31Mask);
  const auto initialize = [&](HeapObject&, std::span<std::byte> storage) {
    const auto points = ElementSlots<std::int64_t>(storage);
    std::size_t index = 0;
    ForEachUtf8CodePoint(string.value(), [&](std::uint32_t point) {
      std::construct_at(&points[index++], static_cast<std::int64_t>(point));
    });
  };
  return AllocateArrayStorage(layout, string.length(), string.length(), initialize);
}

template <class Initialize>
HeapObject* Heap::AllocateArrayStorage(const ArrayLayout& layout,
                                       std::size_t length,
                                       std::size_t capacity,
                                       const Initialize& initialize) noexcept {
  const auto element_size = layout.element_size();
  if (element_size == 0 || capacity > std::numeric_limits<std::uint32_t>::max() ||
      capacity > std::numeric_limits<std::size_t>::max() / element_size) {
    return nullptr;
  }
  constexpr auto header = sizeof(HeapObject) + sizeof(internal::ArrayStorage);
  const auto pooled_reserve =
      length == 0 && capacity <= (kSizeClasses.back() - header) / element_size;
  const auto inline_capacity = capacity <= internal::kInlineArrayCapacity || pooled_reserve
                                   ? std::max<std::size_t>(capacity, internal::kInlineArrayCapacity)
                                   : 0;
  const auto header_bytes = header + (inline_capacity * element_size);
  const auto external_bytes = inline_capacity == 0 ? capacity * element_size : 0;
  if (external_bytes > std::numeric_limits<std::size_t>::max() - header_bytes) {
    return nullptr;
  }
  if (external_bytes != 0) {
    spare_array_buffer_.Protect(external_bytes);
  }
  MaybeCollect(header_bytes + external_bytes);
  auto* memory =
      external_bytes == 0 ? nullptr : static_cast<std::byte*>(AllocateExternal(external_bytes));
  if (external_bytes != 0 && memory == nullptr) {
    return nullptr;
  }
  const auto allocation = AllocateRaw(header_bytes);
  if (allocation.memory == nullptr) {
    ReleaseExternalStorage(memory, external_bytes);
    return nullptr;
  }
  auto* object = std::construct_at(static_cast<HeapObject*>(allocation.memory));
  object->kind = ObjectKind::Array;
  object->SetTypeMetadata(&layout);
  object->length = static_cast<std::uint32_t>(length);
  auto& buffer = *std::construct_at(&internal::ArrayBuffer(*object));
  buffer.capacity = static_cast<std::uint32_t>(inline_capacity == 0 ? capacity : inline_capacity);
  buffer.data = inline_capacity == 0 ? memory : internal::InlineArrayData(buffer);
  if (internal::HasPlainIntegerStorage(layout)) {
    buffer.integer_range = internal::IntegerArrayRange::Nonnegative31;
  }
  // 初始化必须完整且不分配，GC 只能观察已经填充的数组。
  initialize(*object, internal::ElementBytes(*object, layout, length));
  Publish(*object, allocation);
  return object;
}

std::expected<std::uint32_t, ArrayAccessError> Heap::ArrayCapacity(
    const HeapObject& array) noexcept {
  if (array.kind != ObjectKind::Array) {
    return std::unexpected(ArrayAccessError::NotArray);
  }
  return internal::ArrayBuffer(array).capacity;
}

std::expected<std::uint64_t, ArrayAccessError> Heap::ArrayMutation(
    const HeapObject& array) noexcept {
  if (array.kind != ObjectKind::Array) {
    return std::unexpected(ArrayAccessError::NotArray);
  }
  return internal::ArrayBuffer(array).mutation;
}

namespace {

template <class Element, class Array>
std::expected<std::span<Element>, ArrayAccessError> PlainIntegerElements(Array& array) noexcept {
  const auto* layout = Heap::ArrayTypeOf(array);
  if (layout == nullptr || !internal::HasPlainIntegerStorage(*layout)) {
    return std::unexpected(ArrayAccessError::ElementTypeMismatch);
  }
  return ElementSlots<std::int64_t>(
      internal::ElementBytes(array, *layout, *Heap::ArrayLength(array)));
}

}  // namespace

std::expected<std::span<std::int64_t>, ArrayAccessError> internal::BorrowIntegerElements(
    HeapObject& array) noexcept {
  return PlainIntegerElements<std::int64_t>(array);
}

std::expected<std::span<const std::int64_t>, ArrayAccessError> internal::BorrowIntegerElements(
    const HeapObject& array) noexcept {
  return PlainIntegerElements<const std::int64_t>(array);
}

std::expected<std::span<std::int64_t>, ArrayAccessError> Heap::IntegerElements(
    HeapObject& array) noexcept {
  const auto elements = internal::BorrowIntegerElements(array);
  if (elements) {
    internal::ArrayBuffer(array).integer_range = internal::IntegerArrayRange::Unknown;
  }
  return elements;
}

std::expected<Value, ArrayAccessError> Heap::GetElement(HeapObject& array,
                                                        std::uint32_t index) noexcept {
  const auto checked = ElementLayout(array, index);
  if (!checked) {
    return std::unexpected(checked.error());
  }
  return ReadArrayElement(array, **checked, index);
}

std::expected<Value, ArrayAccessError> Heap::ReadArrayElement(HeapObject& array,
                                                              const ArrayLayout& layout,
                                                              std::uint32_t index) noexcept {
  if (layout.value_layout != nullptr) {
    const auto& shape = layout.value_layout->value_layout();
    const auto stride = layout.element_size();
    const auto storage = internal::ArrayBytes(array, layout).subspan(index * stride, stride);
    if (layout.element.nullable && storage.front() == std::byte{}) {
      return Value::Null();
    }
    // 装箱可能触发 GC；源数组覆盖全部内联引用叶子的寿命。
    const auto source = Value::Object(&array);
    RootRange roots(*this, &source, 1, std::nullopt);
    auto* boxed = AllocateInstance(*layout.value_layout);
    if (boxed == nullptr) {
      return std::unexpected(ArrayAccessError::OutOfMemory);
    }
    const auto payload = storage.subspan(shape.PayloadOffset(layout.element.nullable));
    const auto fields = ObjectFieldStorage(*boxed);
    const auto slots = shape.slots();
    for (std::size_t field = 0; field < slots.size(); ++field) {
      const auto& slot = slots[field];
      FieldStorage::Store(fields, layout.value_layout->field_count(),
                          static_cast<std::uint32_t>(field),
                          LoadInlineSlot(slot.kind, payload.subspan(slot.offset)));
    }
    return Value::Object(boxed);
  }
  return LoadElementStorage(layout, internal::ArrayBytes(array, layout), index);
}

std::expected<void, ArrayAccessError> Heap::SetElement(HeapObject& array,
                                                       std::uint32_t index,
                                                       Value value) noexcept {
  const auto checked = ElementLayout(array, index);
  if (!checked) {
    return std::unexpected(checked.error());
  }
  const auto& layout = **checked;
  if (!IsValueOfType(value, layout.element)) {
    return std::unexpected(ArrayAccessError::ElementTypeMismatch);
  }
  StoreElementStorage(layout, internal::ArrayBytes(array, layout), index, value);
  UpdateIntegerRange(array, value);
  const auto stride = layout.element_size();
  WriteBarrier(array, layout, internal::ArrayBytes(array, layout).subspan(index * stride, stride));
  return {};
}

std::expected<void, ArrayAccessError> Heap::ReserveArray(HeapObject& array,
                                                         std::size_t capacity) noexcept {
  if (array.kind != ObjectKind::Array) {
    return std::unexpected(ArrayAccessError::NotArray);
  }
  return ReserveArrayStorage(array, capacity);
}

std::expected<void, ArrayAccessError> Heap::ReserveArrayStorage(HeapObject& array,
                                                                std::size_t capacity) noexcept {
  auto& buffer = internal::ArrayBuffer(array);
  if (capacity <= buffer.capacity) {
    return {};
  }
  const auto element_size = array.array_layout()->element_size();
  if (capacity > std::numeric_limits<std::uint32_t>::max() ||
      capacity > std::numeric_limits<std::size_t>::max() / element_size) {
    return std::unexpected(ArrayAccessError::OutOfMemory);
  }
  const auto root = Value::Object(&array);
  RootRange roots(*this, &root, 1, std::nullopt);
  const auto bytes = capacity * element_size;
  spare_array_buffer_.Protect(bytes);
  MaybeCollect(bytes);
  const auto previous_bytes =
      buffer.data == internal::InlineArrayData(buffer) ? 0 : buffer.capacity * element_size;
  auto* memory = static_cast<std::byte*>(AllocateExternal(bytes, previous_bytes));
  if (memory == nullptr) {
    return std::unexpected(ArrayAccessError::OutOfMemory);
  }
  if (array.length != 0) {
    std::memcpy(memory, buffer.data, array.length * element_size);
  }
  if (buffer.data != internal::InlineArrayData(buffer)) {
    ReleaseExternalStorage(buffer.data, previous_bytes);
  }
  buffer.data = memory;
  buffer.capacity = static_cast<std::uint32_t>(capacity);
  return {};
}

std::expected<void, ArrayAccessError> Heap::GrowArray(HeapObject& array, Value value) noexcept {
  const auto& buffer = internal::ArrayBuffer(array);
  if (array.length < buffer.capacity) {
    return {};
  }
  constexpr auto kMaximum = std::numeric_limits<std::uint32_t>::max();
  if (array.length == kMaximum) {
    return std::unexpected(ArrayAccessError::OutOfMemory);
  }
  // receiver 由 ReserveArray 保根；待插入值还没有进入数组，必须单独跨 GC 保存。
  RootRange pending(*this, &value, 1, std::nullopt);
  return ReserveArrayStorage(array, buffer.GrowthCapacity(array.length + 1));
}

std::expected<std::uint32_t, ArrayAccessError> Heap::PushArray(HeapObject& array,
                                                               Value value) noexcept {
  const auto checked = ValueLayout(array, value);
  if (!checked) {
    return std::unexpected(checked.error());
  }
  const auto& layout = **checked;
  const auto grown = GrowArray(array, value);
  if (!grown) {
    return std::unexpected(grown.error());
  }
  StoreElementStorage(layout, internal::ArrayBytes(array, layout), array.length, value);
  UpdateIntegerRange(array, value);
  ++array.length;
  ++internal::ArrayBuffer(array).mutation;
  const auto stride = layout.element_size();
  WriteBarrier(array, layout,
               internal::ArrayBytes(array, layout).subspan((array.length - 1) * stride, stride));
  return array.length;
}

std::expected<void, ArrayAccessError> Heap::PushRegExpMatch(HeapObject& array,
                                                            HeapObject& match) noexcept {
  [[maybe_unused]] const auto& layout = *array.array_layout();
  assert(array.kind == ObjectKind::Array && match.kind == ObjectKind::RegExpMatch &&
         layout.element.kind == ValueKind::Object &&
         layout.element.object_kind == ObjectKind::RegExpMatch && !layout.HasTaggedElements() &&
         layout.record_fields == 0 && layout.value_layout == nullptr);
  auto& buffer = internal::ArrayBuffer(array);
  const auto value = Value::Object(&match);
  if (const auto grown = GrowArray(array, value); !grown) {
    return grown;
  }
  auto elements = ElementSlots<HeapObject*>(
      std::span(buffer.data, static_cast<std::size_t>(buffer.capacity) * sizeof(HeapObject*)));
  elements.subspan(array.length).front() = &match;
  ++array.length;
  ++buffer.mutation;
  WriteBarrier(array, value);
  return {};
}

std::expected<std::uint32_t, ArrayAccessError> Heap::PushRecordArray(HeapObject& array,
                                                                     HeapObject& value) noexcept {
  // AOT 资格证明保证布局、完整初始化和唯一消费；扩容前保留普通构造结果的根。
  const auto grown = GrowArray(array, Value::Object(&value));
  if (!grown) {
    return std::unexpected(grown.error());
  }
  const auto& layout = *array.array_layout();
  const auto bytes = layout.element_size();
  const auto storage = internal::ArrayBytes(array, layout);
  std::memcpy(storage.subspan(static_cast<std::size_t>(array.length) * bytes).data(),
              ObjectFieldStorage(value).data(), bytes);
  ++array.length;
  ++internal::ArrayBuffer(array).mutation;
  return array.length;
}

std::expected<Value, ArrayAccessError> Heap::PopArray(HeapObject& array) noexcept {
  if (array.kind != ObjectKind::Array) {
    return std::unexpected(ArrayAccessError::NotArray);
  }
  if (array.length == 0) {
    return Value::Null();
  }
  return RemoveArrayStorage(array, array.length - 1);
}

std::expected<void, ArrayAccessError> Heap::ReplaceArrayRange(HeapObject& array,
                                                              std::uint32_t start,
                                                              std::uint32_t count,
                                                              HeapObject& items) noexcept {
  if (array.kind != ObjectKind::Array || items.kind != ObjectKind::Array) {
    return std::unexpected(ArrayAccessError::NotArray);
  }
  if (start > array.length || count > array.length - start) {
    return std::unexpected(ArrayAccessError::OutOfBounds);
  }
  assert(&array != &items);
  const auto& layout = *array.array_layout();
  if (items.array_layout() != &layout) {
    return std::unexpected(ArrayAccessError::ElementTypeMismatch);
  }
  const auto inserted = items.length;
  if (count == 0 && inserted == 0) {
    return {};
  }
  const auto values = std::to_array({Value::Object(&array), Value::Object(&items)});
  RootRange roots(*this, values.data(), values.size(), std::nullopt);
  if (const auto grown = EnsureReplacementCapacity(array, {.removed = count, .inserted = inserted});
      !grown) {
    return grown;
  }
  auto& buffer = internal::ArrayBuffer(array);
  if (inserted != 0) {
    buffer.integer_range =
        std::min(buffer.integer_range, internal::ArrayBuffer(items).integer_range);
  }
  SpliceArrayStorage(array, start, count, internal::ElementBytes(items, layout, inserted));
  ++buffer.mutation;
  return {};
}

std::expected<void, ArrayAccessError> Heap::EnsureReplacementCapacity(
    HeapObject& array,
    ArrayReplacement replacement) noexcept {
  const auto kept = array.length - replacement.removed;
  const auto inserted = replacement.inserted;
  if (inserted > std::numeric_limits<std::uint32_t>::max() - kept) {
    return std::unexpected(ArrayAccessError::OutOfMemory);
  }
  const auto next_length = kept + static_cast<std::uint32_t>(inserted);
  const auto& buffer = internal::ArrayBuffer(array);
  if (next_length > buffer.capacity) {
    return ReserveArrayStorage(array, buffer.GrowthCapacity(next_length));
  }
  return {};
}

std::expected<void, ArrayAccessError> Heap::ReplaceIntegerRange(
    HeapObject& array,
    std::uint32_t start,
    std::uint32_t count,
    std::span<const std::int64_t> items) noexcept {
  if (count == 0 && items.empty()) {
    return {};
  }
  if (const auto grown =
          EnsureReplacementCapacity(array, {.removed = count, .inserted = items.size()});
      !grown) {
    return grown;
  }
  for (const auto item : items) {
    UpdateIntegerRange(array, Value::Integer(item));
  }
  SpliceArrayStorage(array, start, count, std::as_bytes(items));
  ++internal::ArrayBuffer(array).mutation;
  return {};
}

void Heap::SpliceArrayStorage(HeapObject& array,
                              std::uint32_t start,
                              std::uint32_t removed,
                              std::span<const std::byte> inserted) noexcept {
  const auto& layout = *array.array_layout();
  const auto stride = layout.element_size();
  const auto count = static_cast<std::uint32_t>(inserted.size() / stride);
  const auto length = array.length;
  const auto storage = internal::ArrayBytes(array, layout);
  const auto tail = static_cast<std::size_t>(length - start - removed) * stride;
  if (tail != 0 && count != removed) {
    std::memmove(storage.subspan(static_cast<std::size_t>(start + count) * stride).data(),
                 storage.subspan(static_cast<std::size_t>(start + removed) * stride).data(), tail);
    const auto tail_start = start + count;
    if (count < removed && scanning_object_ == &array && object_scan_index_ > tail_start) {
      // 左移未扫描的元素时同步移动游标；新写入的引用由下面的屏障保活。
      object_scan_index_ -= std::min(removed - count, object_scan_index_ - tail_start);
    }
  }
  if (scanning_object_ == &array && start <= object_scan_index_) {
    // 元素位置变化后重新取得该元素的字段前缀，完整元素的扫描进度仍然保留。
    object_scan_field_index_ = 0;
  }
  if (!inserted.empty()) {
    const auto target = storage.subspan(static_cast<std::size_t>(start) * stride, inserted.size());
    std::memcpy(target.data(), inserted.data(), inserted.size());
    // 发布新长度后，写屏障才能在 Sweep 中同步遍历整个引用区间。
    array.length = length - removed + count;
    WriteBarrier(array, layout, target);
    return;
  }
  array.length = length - removed;
}

std::expected<Value, ArrayAccessError> Heap::ShiftArray(HeapObject& array) noexcept {
  if (array.kind != ObjectKind::Array) {
    return std::unexpected(ArrayAccessError::NotArray);
  }
  return array.length == 0 ? Value::Null() : RemoveArrayStorage(array, 0);
}

std::expected<Value, ArrayAccessError> Heap::RemoveArrayStorage(HeapObject& array,
                                                                std::uint32_t index) noexcept {
  const auto& layout = *array.array_layout();
  const auto value = ReadArrayElement(array, layout, index);
  if (!value) {
    return value;
  }
  SpliceArrayStorage(array, index, 1, {});
  ++internal::ArrayBuffer(array).mutation;
  return value;
}

std::expected<void, ArrayAccessError> Heap::ClearArray(HeapObject& array) noexcept {
  if (array.kind != ObjectKind::Array) {
    return std::unexpected(ArrayAccessError::NotArray);
  }
  if (array.length != 0) {
    array.length = 0;
    ++internal::ArrayBuffer(array).mutation;
  }
  return {};
}

void Heap::TraceArrayStep() noexcept {
  auto& array = *scanning_object_;
  const auto& layout = *array.array_layout();
  if (!layout.HasReferences()) {
    scanning_object_ = nullptr;
    return;
  }
  const auto length = array.length;
  if (object_scan_index_ < length) {
    const auto stride = layout.element_size();
    const auto limit = std::max<std::size_t>(1, internal::kGcTraceBytesPerStep / stride);
    const auto count = std::min<std::size_t>(length - object_scan_index_, limit);
    const auto storage = internal::ArrayBytes(array, layout);
    if (layout.value_layout != nullptr) {
      // 大 struct 的引用字段也必须分段；每步重新借用当前元素，写入继续由普通屏障保活。
      auto reference_budget = internal::kGcTraceBytesPerStep / sizeof(Value);
      for (std::size_t element = 0; element < count && reference_budget != 0; ++element) {
        const auto record = storage.subspan(object_scan_index_ * stride, stride);
        if (TraceElementStep(layout, record, reference_budget) == TraceProgress::Pending) {
          return;
        }
        ++object_scan_index_;
      }
    } else {
      MarkElements(layout, storage.subspan(object_scan_index_ * stride, count * stride));
      object_scan_index_ += static_cast<std::uint32_t>(count);
    }
  }
  if (object_scan_index_ >= length) {
    scanning_object_ = nullptr;
  }
}

Heap::TraceProgress Heap::TraceElementStep(const ArrayLayout& layout,
                                           std::span<const std::byte> storage,
                                           std::size_t& reference_budget) noexcept {
  if (!layout.HasReferences()) {
    return TraceProgress::Complete;
  }
  if (layout.value_layout == nullptr) {
    MarkElements(layout, storage);
    --reference_budget;
    return TraceProgress::Complete;
  }
  if (layout.element.nullable && storage.front() == std::byte{}) {
    object_scan_field_index_ = 0;
    --reference_budget;
    return TraceProgress::Complete;
  }
  const auto& shape = layout.value_layout->value_layout();
  const auto references = layout.value_layout->reference_fields();
  const auto slots = shape.slots();
  const auto payload = storage.subspan(shape.PayloadOffset(layout.element.nullable));
  const auto count = std::min(reference_budget, references.size() - object_scan_field_index_);
  ReferenceTrace previous;
  for (const auto index : references.subspan(object_scan_field_index_, count)) {
    const auto& slot = slots[index];
    const auto* data = payload.subspan(slot.offset).data();
    // 扫描描述已给出物理表示，无需先包装 Value 再重复判别引用种类。
    switch (slot.kind) {
      case InlineSlotKind::Reference: {
        HeapObject* object = nullptr;
        std::memcpy(static_cast<void*>(&object), data, sizeof(HeapObject*));
        MarkDistinctReference(object, previous.object);
        break;
      }
      case InlineSlotKind::String: {
        StringObject* string = nullptr;
        std::memcpy(static_cast<void*>(&string), data, sizeof(StringObject*));
        MarkDistinctReference(string, previous.string);
        break;
      }
      case InlineSlotKind::Dynamic: {
        Value value;
        std::memcpy(&value, data, sizeof(value));
        MarkDistinctValue(value, previous);
        break;
      }
      default:
        break;
    }
  }
  reference_budget -= count;
  object_scan_field_index_ += count;
  if (object_scan_field_index_ != references.size()) {
    return TraceProgress::Pending;
  }
  object_scan_field_index_ = 0;
  return TraceProgress::Complete;
}

void Heap::ReleasePrivateArrayBuffer(HeapObject& array) noexcept {
  auto& buffer = internal::ArrayBuffer(array);
  auto* inline_data = internal::InlineArrayData(buffer);
  if (buffer.data == inline_data) {
    return;
  }
  const auto bytes =
      static_cast<std::size_t>(buffer.capacity) * array.array_layout()->element_size();
  auto* data = std::exchange(buffer.data, inline_data);
  buffer.capacity = 0;
  array.length = 0;
  // 近期帧数组复用单独的暂存槽，上限为 1 MiB 且不能超过其余活跃数据。
  constexpr std::size_t kMaximumSpareBytes = std::size_t{1024} * 1024U;
  if (bytes > kDefaultGcThreshold && bytes <= kMaximumSpareBytes &&
      bytes <= allocated_bytes_ - bytes && spare_array_buffer_.storage.empty()) {
    CacheSpareBlock(spare_array_buffer_, {data, bytes});
  } else {
    ReleaseExternalStorage(data, bytes);
  }
}

void Heap::ReleasePrivateArrayResult(HeapObject& array) noexcept {
  if (!IsCollecting() && objects_ == &array) {
    ReleaseFrameArray(array);
  } else {
    // 活跃回收或后续分配仍拥有对象链。独占缓冲可立即归还，空头部留给普通 GC。
    ReleasePrivateArrayBuffer(array);
  }
}

void Heap::ReleaseFrameArray(HeapObject& array) noexcept {
  assert(array.kind == ObjectKind::Array && objects_ == &array);
  if (IsCollecting() && !IsMarkedForCurrentCollection(array)) {
    --unmarked_objects_;
  }
  objects_ = array.next;
  if (native_metadata_cursor_ == &array) {
    native_metadata_cursor_ = array.next;
  }
  if (sweep_link_ == &array.next) {
    sweep_link_ = &objects_;
  }
  if (objects_ == nullptr) {
    objects_tail_ = &objects_;
  }
  // 刚发布的数组位于灰链首；清扫期间发布也先恢复标记，不借用已释放的头部。
  if (gray_ == &array) {
    gray_ = array.gray_next;
  }
  if (scanning_object_ == &array) {
    scanning_object_ = nullptr;
  }
  const auto bytes = array.allocation_size;
  const auto class_index = array.size_class;
  ReleasePrivateArrayBuffer(array);
  std::destroy_at(&internal::ArrayBuffer(array));
  allocated_bytes_ -= bytes;
  void* memory = &array;
  std::destroy_at(&array);
  ReleaseBlockStorage(memory, {.bytes = bytes, .index = class_index});
  --object_count_;
}

void Heap::MarkElements(const ArrayLayout& layout, std::span<const std::byte> storage) noexcept {
  VisitReferenceStorage(layout, storage, [this](auto elements) {
    using Element = decltype(elements)::value_type;
    // 连续相同地址只追踪一次；类型化存储中的空引用也不需要读取对象颜色。
    MarkReferenceSequence<Element>(elements.size(),
                                   [&](std::size_t index) { return elements[index]; });
  });
}

void Heap::WriteBarrier(HeapObject& source,
                        const ArrayLayout& layout,
                        std::span<const std::byte> storage) noexcept {
  if (!layout.HasReferences()) {
    return;
  }
  const auto actions = PlanWriteBarrier(source);
  // 批量发布不为年龄过滤再遍历全部目标；后续 minor 有界重扫该老源。
  if (actions.remember) {
    Remember(source);
  }
  if (actions.trace) {
    if (storage.size() > internal::kGcTraceBytesPerStep) {
      QueueObjectTrace(source);
    } else {
      MarkElements(layout, storage);
    }
    ResumeMarkingIfSweeping();
  }
}

void Heap::ReleaseArray(HeapObject& array) noexcept {
  auto& buffer = internal::ArrayBuffer(array);
  if (buffer.data != internal::InlineArrayData(buffer)) {
    const auto bytes = buffer.capacity * array.array_layout()->element_size();
    ReleaseExternalStorage(buffer.data, bytes);
  }
  std::destroy_at(&buffer);
}

std::expected<HeapObject*, ArrayAccessError> Heap::SliceArray(HeapObject& array,
                                                              std::uint32_t start,
                                                              std::uint32_t end) noexcept {
  if (array.kind != ObjectKind::Array) {
    return std::unexpected(ArrayAccessError::NotArray);
  }
  if (start > end || end > array.length) {
    return std::unexpected(ArrayAccessError::OutOfBounds);
  }
  const auto source = Value::Object(&array);
  RootRange roots(*this, &source, 1, std::nullopt);
  const auto& layout = *array.array_layout();
  const auto element_size = layout.element_size();
  const auto input = internal::ElementBytes(array, layout, array.length)
                         .subspan(static_cast<std::size_t>(start) * element_size,
                                  static_cast<std::size_t>(end - start) * element_size);
  const auto initialize = [&](HeapObject& target, std::span<std::byte> storage) {
    if (!storage.empty()) {
      std::memcpy(storage.data(), input.data(), storage.size());
    }
    internal::ArrayBuffer(target).integer_range = internal::ArrayBuffer(array).integer_range;
  };
  auto* copy = AllocateArrayStorage(layout, end - start, end - start, initialize);
  if (copy == nullptr) {
    return std::unexpected(ArrayAccessError::OutOfMemory);
  }
  return copy;
}

std::expected<void, ArrayAccessError> Heap::FillArray(HeapObject& array,
                                                      Value value,
                                                      std::uint32_t start,
                                                      std::uint32_t end) noexcept {
  const auto checked = ValueLayout(array, value);
  if (!checked) {
    return std::unexpected(checked.error());
  }
  const auto& layout = **checked;
  if (start > end || end > array.length) {
    return std::unexpected(ArrayAccessError::OutOfBounds);
  }
  const auto size = layout.element_size();
  const auto storage = internal::ElementBytes(array, layout, array.length)
                           .subspan(static_cast<std::size_t>(start) * size,
                                    static_cast<std::size_t>(end - start) * size);
  if (layout.value_layout != nullptr) {
    if (!storage.empty()) {
      // 固定源值只编码一次，再复制已经初始化的完整元素。
      StoreInlineElement(layout, storage, 0, value);
      for (auto filled = size; filled < storage.size();) {
        const auto copied = std::min(filled, storage.size() - filled);
        std::memcpy(storage.subspan(filled).data(), storage.data(), copied);
        filled += copied;
      }
    }
  } else {
    VisitElementStorage(layout, storage, [value]<class T>(std::span<T> elements) -> void {
      std::ranges::fill(elements, ElementValue<T>(value));
    });
  }
  if (start != end) {
    UpdateIntegerRange(array, value);
  }
  WriteBarrier(array, layout, storage);
  return {};
}

std::expected<void, ArrayAccessError> Heap::ReverseArray(HeapObject& array) noexcept {
  if (array.kind != ObjectKind::Array) {
    return std::unexpected(ArrayAccessError::NotArray);
  }
  const auto& layout = *array.array_layout();
  if (scanning_object_ == &array) {
    object_scan_index_ = 0;
    object_scan_field_index_ = 0;
  }
  const auto storage = internal::ElementBytes(array, layout, array.length);
  if (layout.value_layout != nullptr) {
    const auto stride = layout.element_size();
    for (std::size_t index = 0; index < array.length / 2; ++index) {
      const auto first = storage.subspan(index * stride, stride);
      const auto last = storage.subspan((array.length - index - 1) * stride, stride);
      std::ranges::swap_ranges(first, last);
    }
    return {};
  }
  VisitElementStorage(layout, storage,
                      [](auto elements) -> void { std::ranges::reverse(elements); });
  return {};
}

}  // namespace vela::runtime
