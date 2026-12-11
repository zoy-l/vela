#include "runtime/strings/unicode_operations.h"

#include <array>
#include <cstddef>
#include <cstdint>
#include <expected>
#include <optional>
#include <span>
#include <string_view>
#include <utility>

#include <absl/hash/hash.h>
#include <utf8proc.h>

#include "base/builtin.h"
#include "base/execution_status.h"
#include "base/utf8.h"
#include "runtime/heap/array_storage.h"
#include "runtime/heap/element_storage.h"
#include "runtime/heap/heap.h"
#include "runtime/heap/native_buffer.h"
#include "runtime/strings/string.h"
#include "runtime/value/object.h"
#include "runtime/value/value.h"
#include "runtime/value/value_operations.h"

namespace vela::runtime {
namespace {

using Result = std::expected<Value, ExecutionStatus>;
enum class GraphemeStep : std::uint8_t { Continue, Stop };
struct GraphemeBoundary final {
  std::uint32_t byte;
  std::uint32_t point;
};

template <typename Visitor>
std::size_t WalkGraphemes(std::string_view text, const Visitor& visitor) {
  std::size_t offset = 0;
  std::size_t count = 0;
  std::uint32_t points = 0;
  utf8proc_int32_t previous = 0;
  utf8proc_int32_t state = 0;
  while (offset < text.size()) {
    const auto decoded = DecodeUtf8Prefix(text.substr(offset));
    const auto point = static_cast<utf8proc_int32_t>(decoded.value);
    if (offset != 0 && utf8proc_grapheme_break_stateful(previous, point, &state)) {
      const auto delivered = visitor(
          count++, GraphemeBoundary{.byte = static_cast<std::uint32_t>(offset), .point = points});
      if (delivered == GraphemeStep::Stop) {
        return count;
      }
    }
    previous = point;
    offset += decoded.width;
    ++points;
  }
  if (!text.empty()) {
    visitor(count++,
            GraphemeBoundary{.byte = static_cast<std::uint32_t>(text.size()), .point = points});
  }
  return count;
}

Result GraphemeSlice(std::string_view text, std::span<const Value> arguments, Heap& heap) {
  const auto start_value = arguments[1];
  const auto end_value = arguments[2];
  if (!start_value.IsInteger() || !end_value.IsInteger()) {
    return std::unexpected(ExecutionStatus::TypeError);
  }
  const auto start = start_value.AsInteger();
  const auto end = end_value.AsInteger();
  if (start < 0 || end < start) {
    return std::unexpected(ExecutionStatus::IndexOutOfBounds);
  }
  std::optional<std::size_t> first = start == 0 ? std::optional<std::size_t>(0) : std::nullopt;
  std::optional<std::size_t> last = end == 0 ? std::optional<std::size_t>(0) : std::nullopt;
  if (end != 0) {
    WalkGraphemes(text, [&](std::size_t index, GraphemeBoundary finish) {
      const auto boundary = index + 1;
      if (std::cmp_equal(boundary, start)) {
        first = finish.byte;
      }
      if (std::cmp_equal(boundary, end)) {
        last = finish.byte;
      }
      return last ? GraphemeStep::Stop : GraphemeStep::Continue;
    });
  }
  if (!first || !last) {
    return std::unexpected(ExecutionStatus::IndexOutOfBounds);
  }
  return AllocatedValue(heap.AllocateString(text.substr(*first, *last - *first)));
}

}  // namespace

HeapObject* Heap::AllocateGraphemes(const ArrayLayout& layout, const StringObject& string) {
  constexpr std::size_t kInlineBoundaries = 64;
  // 每个字素至少包含一个码点；一次遍历同时得到分段数、字节索引和码点索引。
  NativeBuffer<GraphemeBoundary, kInlineBoundaries> storage(*this, string.length());
  if (!storage.IsAllocated()) {
    return nullptr;
  }
  const auto bounds = storage.values();
  const auto text = string.value();
  const auto count = WalkGraphemes(text, [&](std::size_t index, GraphemeBoundary end) {
    bounds[index] = end;
    return GraphemeStep::Continue;
  });
  auto* array = AllocateArray(layout, count);
  if (array == nullptr) {
    return nullptr;
  }
  const auto output = Value::Object(array);
  const RootRange root(*this, &output, 1, std::nullopt);
  const auto slots = ElementSlots<StringObject*>(internal::ArrayBytes(*array, layout));
  // 每个借用都指向已写进结果数组的不可变字符串。冲突只替换借用，不改变已有元素。
  constexpr std::size_t kSegmentSlots = 32;
  std::array<StringObject*, kSegmentSlots> recent{};
  GraphemeBoundary begin{.byte = 0, .point = 0};
  for (std::size_t index = 0; index < count; ++index) {
    const auto end = bounds[index];
    const auto bytes = text.substr(begin.byte, end.byte - begin.byte);
    auto& segment = recent[absl::HashOf(bytes) % kSegmentSlots];
    if (segment == nullptr || segment->value() != bytes) {
      segment = AllocateString(bytes, end.point - begin.point);
      if (segment == nullptr) {
        return nullptr;
      }
    }
    slots[index] = segment;
    WriteBarrier(*array, Value::String(segment));
    begin = end;
  }
  return array;
}

Result ExecuteUnicodeBuiltin(Builtin builtin, std::span<const Value> arguments, Heap& heap) {
  const auto receiver = arguments.front();
  if (!receiver.IsString()) {
    return std::unexpected(ExecutionStatus::TypeError);
  }
  const auto text = receiver.AsString()->value();
  if (builtin == Builtin::StringGraphemeLength) {
    const auto count =
        WalkGraphemes(text, [](std::size_t, GraphemeBoundary) { return GraphemeStep::Continue; });
    return Value::Integer(static_cast<std::int64_t>(count));
  }
  return GraphemeSlice(text, arguments, heap);
}

}  // namespace vela::runtime
