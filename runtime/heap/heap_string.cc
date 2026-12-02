#include "runtime/heap/heap.h"

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <expected>
#include <memory>
#include <optional>
#include <span>
#include <string_view>

#include <absl/container/inlined_vector.h>
#include <absl/functional/function_ref.h>

#include "base/execution_status.h"
#include "base/utf8.h"
#include "runtime/heap/array_storage.h"
#include "runtime/heap/element_storage.h"
#include "runtime/heap/mutable_string_storage.h"
#include "runtime/heap/native_buffer.h"
#include "runtime/strings/string.h"
#include "runtime/strings/unicode_operations.h"
#include "runtime/value/object.h"
#include "runtime/value/value.h"
#include "runtime/value/value_io.h"

namespace vela::runtime {
namespace {

constexpr std::size_t kInitialStringCapacity = 64;
enum class TextContext : std::uint8_t { Interpolation, ArrayElement };

constexpr std::size_t kInlineFormattedParts = 8;

std::optional<std::size_t> SeparatorBytes(std::size_t count, std::string_view separator) {
  if (count < 2) {
    return 0;
  }
  const auto gaps = count - 1;
  if (separator.size() > kMaximumStringLength / gaps) {
    return std::nullopt;
  }
  return gaps * separator.size();
}

std::span<char> StringStorage(StringObject& string, std::size_t length) noexcept {
  return {StorageAfter<char>(string), length};
}

std::size_t PreferredStringCapacity(std::size_t capacity) noexcept {
  return std::max(kInitialStringCapacity,
                  capacity + std::min(capacity, kMaximumStringLength - capacity));
}

std::expected<std::string_view, StringJoinError>
StringText(Value value, std::span<char, kScalarTextCapacity> buffer, TextContext context) {
  if (value.IsObject()) {
    return std::unexpected(StringJoinError::TypeMismatch);
  }
  if (context == TextContext::ArrayElement) {
    return value.IsNull() ? "" : FormatArrayValue(value, buffer);
  }
  if (value.IsNull()) {
    return "null";
  }
  if (value.IsString()) {
    return value.AsString()->value();
  }
  return FormatScalar(value, buffer);
}

template <class Read, class Allocate>
std::expected<StringObject*, StringJoinError> JoinFormatted(std::size_t count,
                                                            std::string_view separator,
                                                            TextContext context,
                                                            const Read& read,
                                                            const Allocate& allocate) {
  const auto separators = SeparatorBytes(count, separator);
  if (!separators) {
    return std::unexpected(StringJoinError::OutOfMemory);
  }
  std::size_t length = *separators;
  std::size_t code_points = count > 1 ? (count - 1) * Utf8Length(separator) : 0;
  absl::InlinedVector<char, kInlineFormattedParts * kScalarTextCapacity> scalars;
  absl::InlinedVector<std::size_t, kInlineFormattedParts> scalar_lengths;
  std::array<char, kScalarTextCapacity> buffer{};
  for (std::size_t index = 0; index < count; ++index) {
    const auto value = read(index);
    const auto text = StringText(value, buffer, context);
    if (!text) {
      return std::unexpected(text.error());
    }
    if (text->size() > kMaximumStringLength - length) {
      return std::unexpected(StringJoinError::OutOfMemory);
    }
    length += text->size();
    code_points += value.IsString() ? value.AsString()->length() : text->size();
    if (!value.IsString() && !value.IsNull()) {
      scalars.insert(scalars.end(), text->begin(), text->end());
      scalar_lengths.push_back(text->size());
    }
  }
  auto* string = allocate({.bytes = length, .code_points = code_points});
  if (string == nullptr) {
    return std::unexpected(StringJoinError::OutOfMemory);
  }
  auto remaining = StringStorage(*string, length);
  auto cached = std::span<const char>(scalars);
  auto lengths = std::span<const std::size_t>(scalar_lengths);
  for (std::size_t index = 0; index < count; ++index) {
    if (index != 0) {
      std::ranges::copy(separator, remaining.begin());
      remaining = remaining.subspan(separator.size());
    }
    // read 只读取保根的稳定值；字符串直接借用原视图，标量使用首轮格式化的缓存。
    const auto value = read(index);
    std::string_view text;
    if (value.IsString() || value.IsNull()) {
      text = *StringText(value, buffer, context);
    } else {
      const auto size = lengths.front();
      lengths = lengths.subspan(1);
      text = {cached.data(), size};
      cached = cached.subspan(size);
    }
    std::ranges::copy(text, remaining.begin());
    remaining = remaining.subspan(text.size());
  }
  return string;
}

}  // namespace

StringObject* Heap::AllocateStringStorage(StringSize size) noexcept {
  if (size.bytes > kMaximumStringLength) {
    return nullptr;
  }
  const auto length = static_cast<std::size_t>(size.bytes);
  const auto requested_size = sizeof(StringObject) + length;
  const auto preferred_size = sizeof(StringObject) + std::max(length, size.preferred_capacity);
  MaybeCollect(preferred_size);
  // 额外容量是优化。即使拿不到预留空间，也可以尝试分配当前结果所需的大小。
  const auto allocation = AllocateRaw(requested_size, preferred_size);
  if (allocation.memory == nullptr) {
    return nullptr;
  }
  auto* string = std::construct_at(static_cast<StringObject*>(allocation.memory),
                                   StringObject::AllocationToken{});
  auto& header = string->header_;
  header.kind = ObjectKind::String;
  header.length = static_cast<std::uint32_t>(length);
  header.auxiliary_length = static_cast<std::uint32_t>(size.code_points);
  Publish(header, allocation);
  return string;
}

StringObject* Heap::AllocateString(std::string_view text) noexcept {
  return AllocateString(text, Utf8Length(text));
}

StringObject* Heap::AllocateString(std::string_view text, std::size_t code_points) noexcept {
  return AllocateString(text.size(), code_points, [text](std::span<char> output) {
    std::ranges::copy(text, output.begin());
  });
}

StringObject* Heap::AllocateString(std::size_t bytes,
                                   std::size_t code_points,
                                   absl::FunctionRef<void(std::span<char>)> fill) noexcept {
  auto* string = AllocateStringStorage({.bytes = bytes, .code_points = code_points});
  if (string != nullptr) {
    fill(StringStorage(*string, bytes));
  }
  return string;
}

StringObject* Heap::ConcatenateStrings(const StringObject& first,
                                       const StringObject& second) noexcept {
  return AllocateConcatenatedString(first.value(), second.value(),
                                    first.length() + second.length());
}

StringObject* Heap::AllocateConcatenatedString(std::string_view first,
                                               std::string_view second,
                                               std::size_t code_points,
                                               std::size_t preferred_capacity) noexcept {
  const auto first_size = first.size();
  const auto length = static_cast<std::uint64_t>(first_size) + second.size();
  auto* string = AllocateStringStorage({
      .bytes = length,
      .code_points = code_points,
      .preferred_capacity = preferred_capacity,
  });
  if (string != nullptr) {
    const auto bytes = StringStorage(*string, static_cast<std::size_t>(length));
    std::ranges::copy(first, bytes.begin());
    std::ranges::copy(second, bytes.subspan(first_size).begin());
  }
  return string;
}

StringObject* Heap::GrowPrivateString(const StringObject& prefix,
                                      const StringObject& suffix) noexcept {
  const auto prefix_text = prefix.value();
  const auto used = prefix_text.size();
  const auto text = suffix.value();
  const auto appended_bytes = text.size();
  // 小块首次分配已经按 size class 对齐。大块从片段长度开始预留，避免下次追加立即重分配。
  const auto reserve = used != 0 || appended_bytes > kSizeClasses.back() - sizeof(StringObject);
  const auto preferred_capacity =
      reserve ? PreferredStringCapacity(used == 0 ? appended_bytes : used) : std::size_t{0};
  return AllocateConcatenatedString(prefix_text, text, prefix.length() + suffix.length(),
                                    preferred_capacity);
}

StringObject* Heap::ReplaceStringBytes(const StringObject& source,
                                       std::size_t start,
                                       std::size_t end,
                                       const StringObject& inserted) noexcept {
  const auto text = source.value();
  const auto replacement = inserted.value();
  const auto inserted_bytes = replacement.size();
  const auto removed_bytes = end - start;
  const auto retained_bytes = text.size() - removed_bytes;
  if (inserted_bytes > kMaximumStringLength - retained_bytes) {
    return nullptr;
  }
  const auto first = text.substr(0, start);
  const auto last = text.substr(end);
  // 复用已有字符串的码点数；只扫描删除区间与保留片段中较短的一侧。
  const auto retained_points = removed_bytes <= retained_bytes
                                   ? source.length() - Utf8Length(text.substr(start, removed_bytes))
                                   : Utf8Length(first) + Utf8Length(last);
  const auto length = retained_bytes + inserted_bytes;
  auto* string = AllocateStringStorage({
      .bytes = length,
      .code_points = retained_points + inserted.length(),
  });
  if (string == nullptr) {
    return nullptr;
  }
  const auto bytes = StringStorage(*string, length);
  std::ranges::copy(first, bytes.begin());
  std::ranges::copy(replacement, bytes.subspan(start).begin());
  std::ranges::copy(last, bytes.subspan(start + inserted_bytes).begin());
  return string;
}

StringObject* Heap::AllocateScalarString(Value value) noexcept {
  std::array<char, kScalarTextCapacity> buffer{};
  const auto text = FormatScalar(value, buffer);
  return AllocateString(text, text.size());
}

StringObject* Heap::JoinStrings(std::span<StringObject* const> parts,
                                std::string_view separator) noexcept {
  const auto count = parts.size();
  const auto separators = SeparatorBytes(count, separator);
  if (!separators) {
    return nullptr;
  }
  std::size_t length = *separators;
  std::size_t code_points = count > 1 ? (count - 1) * Utf8Length(separator) : 0;
  for (const auto* part : parts) {
    const auto size = part->value().size();
    if (size > kMaximumStringLength - length) {
      return nullptr;
    }
    length += size;
    code_points += part->length();
  }
  auto* string = AllocateStringStorage({.bytes = length, .code_points = code_points});
  if (string == nullptr) {
    return nullptr;
  }
  auto remaining = StringStorage(*string, length);
  for (std::size_t index = 0; index < count; ++index) {
    if (index != 0) {
      std::ranges::copy(separator, remaining.begin());
      remaining = remaining.subspan(separator.size());
    }
    const auto text = parts.subspan(index).front()->value();
    std::ranges::copy(text, remaining.begin());
    remaining = remaining.subspan(text.size());
  }
  return string;
}

std::expected<std::span<StringObject* const>, ArrayAccessError> Heap::StringElements(
    const HeapObject& array) noexcept {
  if (array.kind != ObjectKind::Array) {
    return std::unexpected(ArrayAccessError::NotArray);
  }
  const auto& layout = *array.array_layout();
  if (layout.element.kind != ValueKind::String || layout.HasTaggedElements()) {
    return std::unexpected(ArrayAccessError::ElementTypeMismatch);
  }
  const void* storage = internal::ArrayBuffer(array).data;
  return std::span(static_cast<StringObject* const*>(storage), array.length);
}

std::expected<void, ExecutionStatus> Heap::FillGraphemes(HeapObject& array, std::string_view text) {
  const auto strings = StringElements(array);
  if (!strings) {
    return std::unexpected(ExecutionStatus::TypeError);
  }
  constexpr std::size_t kInlineBoundaries = 64;
  NativeBuffer<std::size_t, kInlineBoundaries> storage(*this, strings->size());
  if (!storage.IsAllocated()) {
    return std::unexpected(ExecutionStatus::OutOfMemory);
  }
  const auto boundaries = storage.values();
  if (const auto filled = FillGraphemeBoundaries(text, boundaries); !filled) {
    return filled;
  }
  auto slots = ElementSlots<StringObject*>(internal::ArrayBytes(array, *array.array_layout()));
  std::size_t begin = 0;
  for (const auto end : boundaries) {
    auto* segment = AllocateString(text.substr(begin, end - begin));
    if (segment == nullptr) {
      return std::unexpected(ExecutionStatus::OutOfMemory);
    }
    slots.front() = segment;
    WriteBarrier(array, Value::String(segment));
    slots = slots.subspan(1);
    begin = end;
  }
  return {};
}

std::expected<StringObject*, StringJoinError> Heap::JoinValues(
    std::span<const Value> parts) noexcept {
  const auto is_scalar = [](Value value) {
    return value.IsInteger() || value.IsDouble() || value.IsBoolean();
  };
  StringObject* string = nullptr;
  if (parts.size() == 1 && is_scalar(parts.front())) {
    string = AllocateScalarString(parts.front());
  } else if (parts.size() == 2 && parts[0].IsString() && parts[1].IsString()) {
    string = ConcatenateStrings(*parts[0].AsString(), *parts[1].AsString());
  } else if (parts.size() == 3 && parts[0].IsString() && is_scalar(parts[1]) &&
             parts[2].IsString()) {
    // 常见的单标量插值直接写入唯一结果，不需要通用拼接的标量缓存和第二次值分派。
    const auto& prefix = *parts[0].AsString();
    const auto& suffix = *parts[2].AsString();
    const auto first = prefix.value();
    const auto last = suffix.value();
    std::array<char, kScalarTextCapacity> buffer{};
    const auto scalar = FormatScalar(parts[1], buffer);
    const auto length = first.size() + scalar.size() + last.size();
    string = AllocateStringStorage({
        .bytes = length,
        .code_points = static_cast<std::size_t>(prefix.length()) + scalar.size() + suffix.length(),
    });
    if (string != nullptr) {
      const auto bytes = StringStorage(*string, length);
      std::ranges::copy(first, bytes.begin());
      std::ranges::copy(scalar, bytes.subspan(first.size()).begin());
      std::ranges::copy(last, bytes.subspan(first.size() + scalar.size()).begin());
    }
  } else {
    return JoinFormatted(
        parts.size(), {}, TextContext::Interpolation,
        [parts](std::size_t index) -> Value { return parts.subspan(index).front(); },
        [this](StringSize size) -> StringObject* { return AllocateStringStorage(size); });
  }
  if (string == nullptr) {
    return std::unexpected(StringJoinError::OutOfMemory);
  }
  return string;
}

std::expected<StringObject*, StringJoinError> Heap::JoinArray(const HeapObject& array,
                                                              std::string_view separator) noexcept {
  if (array.kind != ObjectKind::Array) {
    return std::unexpected(StringJoinError::TypeMismatch);
  }
  const auto& layout = *array.array_layout();
  if (layout.element.kind == ValueKind::String && !layout.element.nullable) {
    const auto parts = *StringElements(array);
    if (std::ranges::any_of(parts, [](auto* part) -> bool { return part == nullptr; })) {
      return std::unexpected(StringJoinError::TypeMismatch);
    }
    auto* string = JoinStrings(parts, separator);
    if (string == nullptr) {
      return std::unexpected(StringJoinError::OutOfMemory);
    }
    return string;
  }
  if (layout.element.nominal != nullptr ||
      (!layout.element.IsDynamic() && layout.element.kind != ValueKind::String &&
       layout.element.kind != ValueKind::Integer && layout.element.kind != ValueKind::Double &&
       layout.element.kind != ValueKind::Boolean)) {
    return std::unexpected(StringJoinError::TypeMismatch);
  }
  const auto storage = internal::ArrayBytes(array, layout);
  return JoinFormatted(
      array.length, separator, TextContext::ArrayElement,
      [&layout, storage](std::size_t index) -> Value {
        return LoadElementStorage(layout, storage, index);
      },
      [this](StringSize size) -> StringObject* { return AllocateStringStorage(size); });
}

HeapObject* Heap::AllocateMutableString() noexcept {
  const auto size = sizeof(HeapObject) + sizeof(internal::MutableStringStorage);
  return AllocateObject(ObjectKind::MutableString, size, [](HeapObject& object) {
    std::construct_at(StorageAfter<internal::MutableStringStorage>(object));
  });
}

bool Heap::IsMutableString(const HeapObject& object) noexcept {
  return object.kind == ObjectKind::MutableString;
}

std::expected<void, ExecutionStatus> Heap::AppendString(HeapObject& builder,
                                                        std::string_view text) noexcept {
  const auto output = AppendStringStorage(builder, text.size());
  if (!output) {
    return std::unexpected(output.error());
  }
  std::ranges::copy(text, output->begin());
  return {};
}

std::expected<std::span<char>, ExecutionStatus> Heap::AppendStringStorage(
    HeapObject& builder,
    std::size_t count) noexcept {
  const auto length = builder.length;
  if (count > kMaximumStringLength - length) {
    return std::unexpected(ExecutionStatus::OutOfMemory);
  }
  const auto new_length = length + count;
  auto& buffer = *StorageAfter<internal::MutableStringStorage>(builder);
  if (new_length > buffer.capacity) {
    const auto capacity = std::max(new_length, PreferredStringCapacity(buffer.capacity));
    MaybeCollect(capacity);
    auto* memory = static_cast<char*>(AllocateExternal(capacity, buffer.capacity));
    if (memory == nullptr) {
      return std::unexpected(ExecutionStatus::OutOfMemory);
    }
    std::ranges::copy(std::span(buffer.data, length), memory);
    ReleaseExternalStorage(buffer.data, buffer.capacity);
    buffer = {.data = memory, .capacity = capacity};
  }
  builder.length = static_cast<std::uint32_t>(new_length);
  return std::span(buffer.data, buffer.capacity).subspan(length, count);
}

StringObject* Heap::BuildString(const HeapObject& builder) noexcept {
  const auto& buffer = *StorageAfter<internal::MutableStringStorage>(builder);
  return AllocateString(std::string_view(buffer.data, builder.length));
}

void Heap::ReleaseMutableString(HeapObject& object) noexcept {
  auto& buffer = *StorageAfter<internal::MutableStringStorage>(object);
  ReleaseExternalStorage(buffer.data, buffer.capacity);
  std::destroy_at(&buffer);
}

}  // namespace vela::runtime
