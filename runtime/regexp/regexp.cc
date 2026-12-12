#include "runtime/regexp/regexp.h"

#include <algorithm>
#include <bit>
#include <charconv>
#include <cstddef>
#include <cstdint>
#include <expected>
#include <memory>
#include <optional>
#include <ostream>
#include <span>
#include <string>
#include <string_view>
#include <utility>

#include <pcre2.h>

#include "base/builtin.h"
#include "base/execution_status.h"
#include "base/regexp.h"
#include "base/regexp_diagnostic.h"
#include "base/utf8.h"
#include "runtime/heap/array_storage.h"
#include "runtime/heap/heap.h"
#include "runtime/heap/native_buffer.h"
#include "runtime/regexp/match_storage.h"
#include "runtime/regexp/regexp_storage.h"
#include "runtime/strings/string.h"
#include "runtime/value/object.h"
#include "runtime/value/value.h"
#include "runtime/value/value_operations.h"

namespace vela::runtime {
namespace {

using Result = std::expected<Value, RegExpFailure>;

std::unexpected<RegExpFailure> Failure(ExecutionStatus status, std::string message = {}) {
  if (message.empty()) {
    message = ExecutionStatusName(status);
  }
  return std::unexpected(RegExpFailure{.status = status, .message = std::move(message)});
}

template <class T>
Result Allocated(T* object) {
  return AllocatedValue(object).transform_error([](ExecutionStatus status) {
    return RegExpFailure{.status = status, .message = std::string(ExecutionStatusName(status))};
  });
}

Result Text(Heap& heap, std::string_view text) {
  return Allocated(heap.AllocateString(text));
}

void* AllocatePcre(std::size_t size, void* data) {
  return static_cast<Heap*>(data)->AllocateNative(size);
}

void FreePcre(void* pointer, void* data) {
  static_cast<Heap*>(data)->FreeNative(pointer);
}

template <typename T, auto Free>
using PcreOwner = std::unique_ptr<T, decltype(Free)>;

class Boundaries final {
 public:
  Boundaries(Heap& heap, const StringObject& text)
      : heap_(heap), text_(text.value()), count_(text.length()) {}
  ~Boundaries() = default;
  Boundaries(const Boundaries&) = delete;
  Boundaries& operator=(const Boundaries&) = delete;
  Boundaries(Boundaries&&) = delete;
  Boundaries& operator=(Boundaries&&) = delete;
  [[nodiscard]] std::expected<void, ExecutionStatus> Initialize() {
    if (count_ == text_.size() || !points_.empty()) {
      return {};
    }
    auto& storage = storage_.emplace(heap_, text_.size() + 1);
    if (!storage.IsAllocated()) {
      return std::unexpected(ExecutionStatus::OutOfMemory);
    }
    points_ = storage.values();
    std::uint32_t index = 0;
    // PCRE2 的偏移按码点边界返回。存每个字节之前的码点数，任意捕获可直接索引。
    for (std::size_t byte = 0; byte < text_.size(); ++byte) {
      points_[byte] = index;
      index += static_cast<std::uint32_t>(!IsContinuationByte(text_[byte]));
    }
    points_.back() = index;
    return {};
  }
  [[nodiscard]] std::uint32_t Point(std::size_t byte) const noexcept {
    if (count_ == text_.size()) {
      return static_cast<std::uint32_t>(byte);
    }
    return points_[byte];
  }

 private:
  Heap& heap_;
  std::string_view text_;
  std::size_t count_;
  std::optional<NativeBuffer<std::uint32_t>> storage_;
  std::span<std::uint32_t> points_;
};

Result Compile(std::span<const Value> arguments, Heap& heap) {
  const auto source = arguments.front();
  const auto multi_line = arguments.subspan(1).front();
  const auto case_sensitive = arguments.subspan(2).front();
  const auto dot_all = arguments.subspan(3).front();
  if (!source.IsString() || !multi_line.IsBoolean() || !case_sensitive.IsBoolean() ||
      !dot_all.IsBoolean()) {
    return Failure(ExecutionStatus::TypeError);
  }
  const RegExpOptions options{
      .multi_line = multi_line.AsBoolean(),
      .case_sensitive = case_sensitive.AsBoolean(),
      .dot_all = dot_all.AsBoolean(),
  };
  const PcreOwner<pcre2_general_context, pcre2_general_context_free> general(
      pcre2_general_context_create(AllocatePcre, FreePcre, &heap), pcre2_general_context_free);
  if (!general) {
    return Failure(ExecutionStatus::OutOfMemory);
  }
  const PcreOwner<pcre2_compile_context, pcre2_compile_context_free> context(
      pcre2_compile_context_create(general.get()), pcre2_compile_context_free);
  if (!context) {
    return Failure(ExecutionStatus::OutOfMemory);
  }
  pcre2_set_newline(context.get(), PCRE2_NEWLINE_ANY);
  pcre2_set_bsr(context.get(), PCRE2_BSR_UNICODE);
  std::uint32_t flags = PCRE2_UTF | PCRE2_UCP | PCRE2_NEVER_BACKSLASH_C;
  flags |= options.multi_line ? PCRE2_MULTILINE : 0;
  flags |= options.case_sensitive ? 0 : PCRE2_CASELESS;
  flags |= options.dot_all ? PCRE2_DOTALL : 0;
  int error = 0;
  PCRE2_SIZE offset = 0;
  const auto text = source.AsString()->value();
  const void* pattern_bytes = text.data();
  PcreOwner<pcre2_code, pcre2_code_free> code(
      pcre2_compile(static_cast<PCRE2_SPTR>(pattern_bytes), text.size(), flags, &error, &offset,
                    context.get()),
      pcre2_code_free);
  if (!code) {
    if (error == PCRE2_ERROR_HEAP_FAILED) {
      return Failure(ExecutionStatus::OutOfMemory);
    }
    return Failure(ExecutionStatus::RegExpSyntaxError,
                   RegExpErrorMessage(error) + " at offset " +
                       std::to_string(Utf8Length(text.substr(0, offset))));
  }
  std::uint32_t name_count = 0;
  std::uint32_t name_width = 0;
  PCRE2_SPTR names = nullptr;
  pcre2_pattern_info(code.get(), PCRE2_INFO_NAMECOUNT, &name_count);
  pcre2_pattern_info(code.get(), PCRE2_INFO_NAMEENTRYSIZE, &name_width);
  pcre2_pattern_info(code.get(), PCRE2_INFO_NAMETABLE, static_cast<void*>(&names));
  auto result = Allocated(heap.AllocateRegExp({
      .source = source.AsString(),
      .code = code.get(),
      .options = options,
      .names = {names, static_cast<std::size_t>(name_count) * name_width},
      .name_width = name_width,
  }));
  if (result) {
    Heap::RegExpOf(*result->AsObject()).code = code.release();
  }
  return result;
}

bool IsLiteralAscii(std::uint32_t point) {
  return (point >= 'a' && point <= 'z') || (point >= 'A' && point <= 'Z') ||
         (point >= '0' && point <= '9') || point == '_';
}

Result Escape(Value input, Heap& heap) {
  if (!input.IsString()) {
    return Failure(ExecutionStatus::TypeError);
  }
  auto text = input.AsString()->value();
  std::size_t capacity = 0;
  bool escaped = false;
  for (auto remaining = text; !remaining.empty();) {
    const auto decoded = DecodeUtf8Prefix(remaining);
    const auto literal = IsLiteralAscii(decoded.value);
    const auto width =
        literal ? 1U
                : 4U + static_cast<unsigned>(std::max(1, (std::bit_width(decoded.value) + 3) / 4));
    if (width > kMaximumStringLength - capacity) {
      return Failure(ExecutionStatus::OutOfMemory);
    }
    capacity += width;
    escaped = escaped || !literal;
    remaining.remove_prefix(decoded.width);
  }
  if (!escaped) {
    return input;
  }
  NativeBuffer<char> storage(heap, capacity);
  if (!storage.IsAllocated()) {
    return Failure(ExecutionStatus::OutOfMemory);
  }
  auto buffer = storage.values();
  std::size_t size = 0;
  while (!text.empty()) {
    const auto decoded = DecodeUtf8Prefix(text);
    if (IsLiteralAscii(decoded.value)) {
      buffer.subspan(size++).front() = static_cast<char>(decoded.value);
      text.remove_prefix(decoded.width);
      continue;
    }
    buffer.subspan(size++).front() = '\\';
    buffer.subspan(size++).front() = 'x';
    buffer.subspan(size++).front() = '{';
    const auto converted = std::to_chars(buffer.subspan(size).data(), std::to_address(buffer.end()),
                                         decoded.value, 16);
    size = static_cast<std::size_t>(converted.ptr - buffer.data());
    buffer.subspan(size++).front() = '}';
    text.remove_prefix(decoded.width);
  }
  return Text(heap, {buffer.data(), size});
}

std::unexpected<RegExpFailure> MatchFailure(int error) {
  if (error == PCRE2_ERROR_NOMEMORY) {
    return Failure(ExecutionStatus::OutOfMemory);
  }
  if (error == PCRE2_ERROR_MATCHLIMIT || error == PCRE2_ERROR_DEPTHLIMIT ||
      error == PCRE2_ERROR_HEAPLIMIT) {
    return Failure(ExecutionStatus::RegExpLimitError, RegExpErrorMessage(error));
  }
  return Failure(ExecutionStatus::RegExpExecutionError, RegExpErrorMessage(error));
}

Result Materialize(Heap& heap,
                   HeapObject& pattern,
                   StringObject& input,
                   pcre2_match_data& data,
                   Boundaries& boundaries) {
  if (const auto initialized = boundaries.Initialize(); !initialized) {
    return Failure(initialized.error());
  }
  const auto count = pcre2_get_ovector_count(&data);
  const auto offsets =
      std::span(pcre2_get_ovector_pointer(&data), static_cast<std::size_t>(count) * 2);
  auto* object = heap.AllocateRegExpMatch(
      {.pattern = &pattern, .input = &input, .capture_count = count},
      boundaries.Point(offsets.front()), boundaries.Point(offsets.subspan(1).front()));
  if (object == nullptr) {
    return Failure(ExecutionStatus::OutOfMemory);
  }
  const auto captures = Heap::RegExpMatchOf(*object).captures();
  for (std::size_t index = 0; index < count; ++index) {
    const auto begin = offsets.subspan(index * 2).front();
    const auto end = offsets.subspan((index * 2) + 1).front();
    captures.subspan(index).front() = {
        .byte_start = static_cast<std::uint32_t>(begin),
        .byte_end = static_cast<std::uint32_t>(end),
    };
  }
  return Value::Object(object);
}

struct SearchState final {
  Heap* heap;
  HeapObject* pattern;
  StringObject* input;
  pcre2_match_data* data;
  Boundaries* boundaries;
};

Result MatchedValue(Builtin builtin, const SearchState& search) {
  if (builtin == Builtin::RegExpHasMatch) {
    return Value::Boolean(true);
  }
  if (builtin == Builtin::RegExpStringMatch) {
    const auto offsets = std::span(pcre2_get_ovector_pointer(search.data), 2);
    const auto begin = offsets.front();
    const auto end = offsets.subspan(1).front();
    const auto text = search.input->value();
    return begin == 0 && end == text.size() ? Result(Value::String(search.input))
                                            : Text(*search.heap, text.substr(begin, end - begin));
  }
  return Materialize(*search.heap, *search.pattern, *search.input, *search.data,
                     *search.boundaries);
}

Result Enumerate(Builtin builtin,
                 const SearchState& search,
                 std::size_t start,
                 const ArrayLayout* layout) {
  Value output = Value::Null();
  RootRange root(*search.heap, &output, 1, std::nullopt);
  if (builtin == Builtin::RegExpAllMatches) {
    const auto allocated = Allocated(search.heap->AllocateArray(*layout, 0));
    if (!allocated) {
      return allocated;
    }
    output = *allocated;
  }
  const auto text = search.input->value();
  const auto* code = Heap::RegExpOf(*search.pattern).code;
  const std::uint32_t flags =
      PCRE2_NO_UTF_CHECK | (builtin == Builtin::RegExpMatchAsPrefix ? PCRE2_ANCHORED : 0);
  const void* bytes = text.data();
  while (true) {
    const auto matched = pcre2_match(code, static_cast<PCRE2_SPTR>(bytes), text.size(), start,
                                     flags, search.data, nullptr);
    if (matched == PCRE2_ERROR_NOMATCH) {
      return builtin == Builtin::RegExpHasMatch ? Result(Value::Boolean(false)) : Result(output);
    }
    if (matched < 0) {
      return MatchFailure(matched);
    }
    const auto result = MatchedValue(builtin, search);
    if (!result || builtin != Builtin::RegExpAllMatches) {
      return result;
    }
    if (const auto added = search.heap->PushRegExpMatch(*output.AsObject(), *result->AsObject());
        !added) {
      return Failure(ArrayExecutionStatus(added.error()));
    }
    const auto offsets = std::span(pcre2_get_ovector_pointer(search.data), 2);
    const auto begin = offsets.front();
    const auto end = offsets.subspan(1).front();
    if (begin == end) {
      if (end == text.size()) {
        return output;
      }
      start = end + DecodeUtf8Prefix(text.substr(end)).width;
    } else {
      start = end;
    }
  }
}

std::expected<std::size_t, RegExpFailure> SearchStart(Builtin builtin,
                                                      std::span<const Value> arguments,
                                                      std::string_view text) {
  if (builtin != Builtin::RegExpAllMatches && builtin != Builtin::RegExpMatchAsPrefix) {
    return 0;
  }
  const auto position = arguments.subspan(2).front();
  if (!position.IsInteger()) {
    return Failure(ExecutionStatus::TypeError);
  }
  const auto index = position.AsInteger();
  if (index < 0) {
    return Failure(ExecutionStatus::IndexOutOfBounds);
  }
  const auto offset = Utf8Offset(text, static_cast<std::size_t>(index));
  if (!offset) {
    return Failure(ExecutionStatus::IndexOutOfBounds);
  }
  return *offset;
}

Result Search(Builtin builtin,
              std::span<const Value> arguments,
              Heap& heap,
              const ArrayLayout* layout) {
  const auto subject = arguments.subspan(1).front();
  if (!subject.IsString()) {
    return Failure(ExecutionStatus::TypeError);
  }
  auto& pattern = *arguments.front().AsObject();
  auto& input = *subject.AsString();
  Boundaries boundaries(heap, input);
  const auto start = SearchStart(builtin, arguments, input.value());
  if (!start) {
    return std::unexpected(start.error());
  }
  const PcreOwner<pcre2_match_data, pcre2_match_data_free> data(
      pcre2_match_data_create_from_pattern(Heap::RegExpOf(pattern).code, nullptr),
      pcre2_match_data_free);
  // match_data 从编译程序继承已核算的分配器，工作帧也由同一分配器释放。
  if (!data) {
    return Failure(ExecutionStatus::OutOfMemory);
  }
  return Enumerate(builtin,
                   {
                       .heap = &heap,
                       .pattern = &pattern,
                       .input = &input,
                       .data = data.get(),
                       .boundaries = &boundaries,
                   },
                   *start, layout);
}

Result CaptureValue(RegExpCaptureResult capture) {
  if (!capture) {
    return Failure(capture.error());
  }
  return RegExpCaptureValue(*capture);
}

RegExpCaptureResult Group(RegExpMatchStorage& match, std::int64_t index, Heap& heap) {
  if (index < 0 || std::cmp_greater_equal(index, match.capture_count)) {
    return std::unexpected(ExecutionStatus::IndexOutOfBounds);
  }
  const auto& capture = match.captures().subspan(static_cast<std::size_t>(index)).front();
  if (capture.byte_start == RegExpCapture::kAbsent) {
    return nullptr;
  }
  const auto input = match.input->value();
  if (capture.byte_start == 0 && capture.byte_end == input.size()) {
    return match.input;
  }
  const auto bytes = input.substr(capture.byte_start, capture.byte_end - capture.byte_start);
  auto& pattern = *match.pattern;
  StringObject** cache = nullptr;
  if (bytes.size() <= RegExpStorage::kCachedCaptureBytes) {
    auto& cached =
        Heap::RegExpOf(pattern)
            .recent_captures[static_cast<std::size_t>(index) % RegExpStorage::kCaptureSlots];
    if (cached != nullptr && cached->value() == bytes) {
      return cached;
    }
    cache = &cached;
  }
  auto* string = heap.AllocateString(bytes);
  if (string == nullptr) {
    return std::unexpected(ExecutionStatus::OutOfMemory);
  }
  if (cache != nullptr) {
    *cache = string;
    heap.WriteBarrier(pattern, Value::String(string));
  }
  return string;
}

struct Names final {
  std::span<const PCRE2_UCHAR> table;
  std::uint32_t width{};

  [[nodiscard]] std::string_view name(std::size_t entry) const {
    const auto bytes = table.subspan(entry * width, width).subspan(2);
    const auto end = std::ranges::find(bytes, 0);
    const void* name_bytes = bytes.data();
    return {static_cast<const char*>(name_bytes), static_cast<std::size_t>(end - bytes.begin())};
  }
  [[nodiscard]] std::uint32_t group(std::size_t entry) const {
    constexpr unsigned kBitsPerByte = 8;
    const auto bytes = table.subspan(entry * width, width);
    return (static_cast<std::uint32_t>(bytes.subspan(0).front()) << kBitsPerByte) |
           bytes.subspan(1).front();
  }
  [[nodiscard]] std::size_t count() const { return width == 0 ? 0 : table.size() / width; }
};

Names NameTable(RegExpMatchStorage& match) {
  const auto& pattern = Heap::RegExpOf(*match.pattern);
  return {.table = pattern.names, .width = pattern.name_width};
}

RegExpCaptureResult NamedGroup(RegExpMatchStorage& match, std::string_view name, Heap& heap) {
  const auto names = NameTable(match);
  // 单项名字表的固定宽度就是组号、名字及终止字节的总长度。
  if (names.width != 0 && names.width == names.table.size()) {
    const auto bytes = names.table.subspan(2);
    const void* data = bytes.data();
    const std::string_view only_name(static_cast<const char*>(data), bytes.size() - 1);
    if (only_name != name) {
      return std::unexpected(ExecutionStatus::RegExpGroupError);
    }
    return Group(match, names.group(0), heap);
  }
  std::size_t low = 0;
  auto high = names.count();
  while (low < high) {
    const auto middle = low + ((high - low) / 2);
    if (names.name(middle) < name) {
      low = middle + 1;
    } else {
      high = middle;
    }
  }
  if (low == names.count() || names.name(low) != name) {
    return std::unexpected(ExecutionStatus::RegExpGroupError);
  }
  for (auto entry = low; entry < names.count() && names.name(entry) == name; ++entry) {
    const auto group = names.group(entry);
    if (match.captures().subspan(group).front().byte_start != RegExpCapture::kAbsent) {
      return Group(match, group, heap);
    }
  }
  return nullptr;
}

std::expected<std::span<const std::int64_t>, RegExpFailure> ReadCaptureIndices(
    Value input,
    std::uint32_t count) {
  const auto* array = input.AsObjectOrNull();
  if (array == nullptr) {
    return Failure(ExecutionStatus::TypeError);
  }
  const auto values = internal::BorrowIntegerElements(*array);
  if (!values) {
    return Failure(ExecutionStatus::TypeError);
  }
  for (const auto index : *values) {
    if (index < 0 || std::cmp_greater_equal(index, count)) {
      return Failure(ExecutionStatus::IndexOutOfBounds);
    }
  }
  return *values;
}

Result Snapshot(Builtin builtin,
                RegExpMatchStorage& match,
                std::span<const Value> arguments,
                Heap& heap,
                const ArrayLayout& layout) {
  std::span<const std::int64_t> indices;
  if (builtin == Builtin::RegExpMatchGroups) {
    const auto values = ReadCaptureIndices(arguments[1], match.capture_count);
    if (!values) {
      return std::unexpected(values.error());
    }
    indices = *values;
  }
  auto output = Allocated(heap.AllocateArray(layout, 0));
  if (!output) {
    return output;
  }
  RootRange root(heap, &*output, 1, std::nullopt);
  const auto names = NameTable(match);
  const auto count = builtin == Builtin::RegExpMatchGroups ? indices.size() : names.count();
  if (const auto reserved = heap.ReserveArray(*output->AsObject(), count); !reserved) {
    return Failure(ArrayExecutionStatus(reserved.error()));
  }
  std::string_view previous;
  for (std::size_t index = 0; index < count; ++index) {
    Result value = Value::Null();
    if (builtin == Builtin::RegExpMatchGroups) {
      value = CaptureValue(Group(match, indices[index], heap));
    } else {
      const auto name = names.name(index);
      if (index != 0 && previous == name) {
        continue;
      }
      previous = name;
      value = Text(heap, name);
    }
    if (!value) {
      return value;
    }
    RootRange value_root(heap, &*value, 1, std::nullopt);
    if (const auto added = heap.PushArray(*output->AsObject(), *value); !added) {
      return Failure(ArrayExecutionStatus(added.error()));
    }
  }
  return output;
}

Result PatternProperty(Builtin builtin, RegExpStorage& pattern) {
  switch (builtin) {
    case Builtin::RegExpPattern:
      return Value::String(pattern.source);
    case Builtin::RegExpIsMultiLine:
      return Value::Boolean(pattern.options.multi_line);
    case Builtin::RegExpIsCaseSensitive:
      return Value::Boolean(pattern.options.case_sensitive);
    case Builtin::RegExpIsDotAll:
      return Value::Boolean(pattern.options.dot_all);
    case Builtin::RegExpIsUnicode:
      return Value::Boolean(true);
    default:
      std::unreachable();
  }
}

Result MatchOperation(Builtin builtin,
                      std::span<const Value> arguments,
                      Heap& heap,
                      const ArrayLayout* layout) {
  auto& object = *arguments.front().AsObject();
  auto& match = Heap::RegExpMatchOf(object);
  switch (builtin) {
    case Builtin::RegExpMatchStart:
      return Value::Integer(Heap::RegExpMatchStart(object));
    case Builtin::RegExpMatchEnd:
      return Value::Integer(Heap::RegExpMatchEnd(object));
    case Builtin::RegExpMatchInput:
      return Value::String(match.input);
    case Builtin::RegExpMatchPattern:
      return Value::Object(match.pattern);
    case Builtin::RegExpMatchGroupCount:
      return Value::Integer(match.capture_count - 1);
    case Builtin::RegExpMatchGroupNames:
    case Builtin::RegExpMatchGroups:
      return Snapshot(builtin, match, arguments, heap, *layout);
    case Builtin::RegExpMatchNamedGroup: {
      const auto name = arguments[1];
      return name.IsString() ? CaptureValue(NamedGroup(match, name.AsString()->value(), heap))
                             : Failure(ExecutionStatus::TypeError);
    }
    case Builtin::RegExpMatchGroup: {
      const auto index = arguments.subspan(1).front();
      return index.IsInteger() ? CaptureValue(Group(match, index.AsInteger(), heap))
                               : Failure(ExecutionStatus::TypeError);
    }
    default:
      std::unreachable();
  }
}

}  // namespace

RegExpCaptureResult ReadRegExpGroup(Heap& heap, HeapObject& match, std::int64_t index) {
  const auto receiver = Value::Object(&match);
  const RootRange root(heap, &receiver, 1, std::nullopt);
  return Group(Heap::RegExpMatchOf(match), index, heap);
}

RegExpCaptureResult ReadRegExpNamedGroup(Heap& heap, HeapObject& match, const StringObject& name) {
  const auto receiver = Value::Object(&match);
  const RootRange root(heap, &receiver, 1, std::nullopt);
  return NamedGroup(Heap::RegExpMatchOf(match), name.value(), heap);
}

void WriteRegExp(std::ostream& output, HeapObject& object) {
  if (Heap::IsRegExp(object)) {
    output << "RegExp(pattern=" << Heap::RegExpOf(object).source->value() << ')';
    return;
  }
  const auto& match = Heap::RegExpMatchOf(object);
  output << "RegExpMatch(start=" << Heap::RegExpMatchStart(object)
         << ", end=" << Heap::RegExpMatchEnd(object) << ", groupCount=" << match.capture_count - 1
         << ')';
}

Result ExecuteRegExpBuiltin(Builtin builtin,
                            std::span<const Value> arguments,
                            Heap& heap,
                            const ArrayLayout* output_layout) {
  const auto property =
      (builtin >= Builtin::RegExpPattern && builtin <= Builtin::RegExpIsUnicode) ||
      (builtin >= Builtin::RegExpMatchStart && builtin <= Builtin::RegExpMatchGroupCount);
  RootRange roots(std::nullopt);
  if (!property) {
    roots.Attach(heap, arguments.data(), arguments.size());
  }
  if (builtin == Builtin::NewRegExp) {
    return Compile(arguments, heap);
  }
  if (builtin == Builtin::RegExpEscape) {
    return Escape(arguments.front(), heap);
  }
  const auto receiver = arguments.front();
  auto* object = receiver.AsObjectOrNull();
  if (object == nullptr) {
    return Failure(ExecutionStatus::TypeError);
  }
  if (builtin >= Builtin::RegExpMatchStart) {
    return Heap::IsRegExpMatch(*object) ? MatchOperation(builtin, arguments, heap, output_layout)
                                        : Failure(ExecutionStatus::TypeError);
  }
  if (!Heap::IsRegExp(*object)) {
    return Failure(ExecutionStatus::TypeError);
  }
  if (builtin <= Builtin::RegExpIsUnicode) {
    return PatternProperty(builtin, Heap::RegExpOf(*object));
  }
  return Search(builtin, arguments, heap, output_layout);
}

}  // namespace vela::runtime
