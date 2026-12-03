#include "runtime/json/json.h"

#include <algorithm>
#include <array>
#include <cassert>
#include <charconv>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <expected>
#include <memory>
#include <optional>
#include <ranges>
#include <span>
#include <string>
#include <string_view>
#include <tuple>
#include <vector>

#include "base/execution_status.h"
#include "base/json.h"
#include "base/utf8.h"
#include "runtime/heap/array_storage.h"
#include "runtime/heap/element_storage.h"
#include "runtime/heap/heap.h"
#include "runtime/isolate/isolate.h"
#include "runtime/json/json_path.h"
#include "runtime/strings/string.h"
#include "runtime/value/object.h"
#include "runtime/value/value.h"
#include "runtime/value/value_io.h"
#include "vela/types.h"

namespace vela::runtime {

std::expected<Value, ExecutionStatus> EncodeJsonIntegerRecords(Heap& heap,
                                                               const HeapObject& integers,
                                                               std::string_view prefix,
                                                               std::string_view suffix) {
  const auto& layout = *Heap::ArrayTypeOf(integers);
  const auto items = ElementSlots<std::int64_t>(
      internal::ElementBytes(integers, layout, *Heap::ArrayLength(integers)));
  const auto separators = items.empty() ? 2 : items.size() + 1;
  const auto fragment_bytes = prefix.size() + suffix.size();
  if (separators > kMaximumStringLength ||
      (!items.empty() && fragment_bytes > (kMaximumStringLength - separators) / items.size())) {
    return std::unexpected(ExecutionStatus::OutOfMemory);
  }
  std::size_t number_bytes = 0;
  for (const auto integer : items) {
    number_bytes += ScalarTextLength(integer);
  }
  const auto length = separators + number_bytes + (fragment_bytes * items.size());
  const auto fragment_points = Utf8Length(prefix) + Utf8Length(suffix);
  const auto points = separators + number_bytes + (fragment_points * items.size());
  auto* output = heap.AllocateString(length, points, [&](std::span<char> remaining) {
    const auto copy = [&remaining](std::string_view part) {
      std::ranges::copy(part, remaining.begin());
      remaining = remaining.subspan(part.size());
    };
    char delimiter = '[';
    for (const auto integer : items) {
      remaining.front() = delimiter;
      remaining = remaining.subspan(1);
      delimiter = ',';
      copy(prefix);
      const auto formatted =
          std::to_chars(remaining.data(), std::to_address(remaining.end()), integer);
      remaining = remaining.subspan(static_cast<std::size_t>(formatted.ptr - remaining.data()));
      copy(suffix);
    }
    if (items.empty()) {
      remaining.front() = '[';
    }
    remaining.back() = ']';
  });
  if (output == nullptr) {
    return std::unexpected(ExecutionStatus::OutOfMemory);
  }
  return Value::String(output);
}

enum class JsonFrameKind : std::uint8_t { Array, Map, Conversion };

struct JsonEncodeFrame final {
  JsonEncodeFrame(Heap& heap, JsonEncodeFrame* parent, Value value, JsonFrameKind kind) {
    Reset(parent, value, kind);
    Attach(heap);
  }
  void Attach(Heap& heap) noexcept { roots.Attach(heap, values.data(), values.size()); }
  void Detach() noexcept {
    roots.Detach();
    values.fill(Value::Null());
    iterator = {};
  }
  void Reset(JsonEncodeFrame* next_parent, Value value, JsonFrameKind next_kind) {
    parent = next_parent;
    values.front() = value;
    kind = next_kind;
    index = 0;
  }
  JsonEncodeFrame* parent = nullptr;
  std::array<Value, 2> values{};
  RootRange roots{std::nullopt};
  JsonFrameKind kind = JsonFrameKind::Conversion;
  bool enum_elements = false;
  CollectionIterator iterator;
  std::uint64_t mutation = 0;
  std::uint32_t index = 0;
};

JsonEncoder::JsonEncoder(Isolate& isolate, Value input)
    : heap_(&isolate.heap()),
      active_type_(isolate.CreateCollectionLayout(
          {.keys = {.element = {.category = TypeConstraint::Category::Dynamic}}})),
      values_{input, Value::Null(), Value::Null()},
      roots_(*heap_, values_.data(), values_.size(), std::nullopt),
      frames_(*heap_) {}

JsonEncoder::~JsonEncoder() {
  while (frame_ != nullptr) {
    Pop();
  }
}

JsonRuntimeError JsonEncoder::Error(ExecutionStatus status, std::string_view message) const {
  std::vector<const JsonEncodeFrame*> frames;
  for (auto* frame = frame_; frame != nullptr; frame = frame->parent) {
    frames.push_back(frame);
  }
  std::string path = "$";
  for (const auto* frame : std::views::reverse(frames)) {
    if (frame->kind == JsonFrameKind::Array && frame->index != 0) {
      path += '[';
      path += std::to_string(frame->index - 1);
      path += ']';
    } else if (frame->kind == JsonFrameKind::Map) {
      const auto key = frame->values.at(1);
      if (key.IsString()) {
        AppendJSONKey(path, key.AsString()->value());
      }
    }
  }
  return {
      .status = status,
      .message = std::string(message) + " at " + path,
      .expected = {},
      .actual = {},
  };
}

JsonRuntimeError JsonEncoder::ConversionError(std::string_view message) const {
  return Error(ExecutionStatus::JsonEncodeError, message);
}

JsonRuntimeError JsonEncoder::OomError(Allocation kind) const {
  return Error(ExecutionStatus::OutOfMemory, kind == Allocation::Output
                                                 ? "JSON output allocation failed"
                                                 : "JSON traversal allocation failed");
}

std::expected<void, JsonRuntimeError> JsonEncoder::Append(std::string_view text) {
  if (!heap_->AppendString(*values_.at(kOutput).AsObject(), text)) {
    return std::unexpected(OomError(Allocation::Output));
  }
  return {};
}

std::expected<void, JsonRuntimeError> JsonEncoder::Quote(std::string_view text) {
  std::size_t length = 2;
  for (const auto character : text) {
    length += JSONEscapedByteLength(character);
  }
  const auto storage = heap_->AppendStringStorage(*values_.at(kOutput).AsObject(), length);
  if (!storage) {
    return std::unexpected(OomError(Allocation::Output));
  }
  auto output = *storage;
  WriteQuotedJSON(text, [&output](std::string_view part) {
    if (!part.empty()) {
      std::memcpy(output.data(), part.data(), part.size());
      output = output.subspan(part.size());
    }
  });
  return {};
}

std::expected<void, JsonRuntimeError> JsonEncoder::Push(Value value,
                                                        JsonFrameKind kind,
                                                        const ArrayLayout* elements) {
  auto& active = values_.at(kActive);
  if (active.IsNull()) {
    auto* collection = heap_->AllocateCollection(*active_type_);
    if (collection == nullptr) {
      return std::unexpected(OomError(Allocation::Traversal));
    }
    active = Value::Object(collection);
  }
  const auto inserted = heap_->InsertCollection(*active.AsObject(), value);
  if (!inserted) {
    return std::unexpected(OomError(Allocation::Traversal));
  }
  if (*inserted == Insertion::Existing) {
    return std::unexpected(Error(ExecutionStatus::JsonEncodeError, "cyclic JSON value"));
  }
  const auto frame = frames_.Acquire(frame_, value, kind);
  if (!frame) {
    return std::unexpected(OomError(Allocation::Traversal));
  }
  frame_ = *frame;
  const auto* nominal = elements == nullptr ? nullptr : elements->element.nominal;
  frame_->enum_elements = nominal != nullptr && nominal->IsEnum();
  auto& object = *value.AsObject();
  if (kind == JsonFrameKind::Array) {
    frame_->mutation = *Heap::ArrayMutation(object);
  } else if (kind == JsonFrameKind::Map) {
    frame_->iterator = *Heap::IterateCollection(object);
  }
  return {};
}

void JsonEncoder::Pop() {
  auto* frame = frame_;
  frame_ = frame->parent;
  std::ignore = Heap::RemoveCollection(*values_.at(kActive).AsObject(), frame->values.at(0));
  frames_.Release(*frame);
}

void JsonEncoder::ResumeConversion(Value result) {
  assert(frame_ != nullptr && frame_->kind == JsonFrameKind::Conversion && !pending_);
  values_.at(kPending) = result;
  pending_ = true;
}

std::expected<void, JsonRuntimeError> JsonEncoder::Initialize() {
  auto* builder = heap_->AllocateMutableString();
  if (builder == nullptr) {
    return std::unexpected(OomError(Allocation::Output));
  }
  values_.at(kOutput) = Value::Object(builder);
  return {};
}

std::expected<void, JsonRuntimeError> JsonEncoder::EncodeScalar(Value value) {
  if (value.IsNull()) {
    return Append("null");
  }
  if (value.IsString()) {
    return Quote(value.AsString()->value());
  }
  if (value.IsDouble() && !std::isfinite(value.AsDouble())) {
    return std::unexpected(Error(ExecutionStatus::JsonEncodeError, "non-finite JSON number"));
  }
  std::array<char, kScalarTextCapacity> buffer{};
  return Append(FormatJsonScalar(value, buffer));
}

std::expected<std::optional<Value>, JsonRuntimeError> JsonEncoder::EnterObject(Value value) {
  auto& object = *value.AsObject();
  const auto kind = Heap::KindOf(object);
  const ArrayLayout* elements = nullptr;
  auto frame_kind = JsonFrameKind::Conversion;
  switch (kind) {
    case ObjectKind::Array:
      frame_kind = JsonFrameKind::Array;
      elements = Heap::ArrayTypeOf(object);
      break;
    case ObjectKind::Collection: {
      const auto& values = Heap::CollectionTypeOf(object)->values;
      if (!values) {
        return std::unexpected(
            Error(ExecutionStatus::JsonEncodeError, "Set is not JSON encodable"));
      }
      frame_kind = JsonFrameKind::Map;
      elements = &*values;
      break;
    }
    case ObjectKind::Instance:
      if (Heap::ClassOf(object)->IsEnum()) {
        return std::unexpected(
            Error(ExecutionStatus::JsonEncodeError, "enum is not JSON encodable"));
      }
      break;
    default:
      return std::unexpected(Error(ExecutionStatus::JsonEncodeError, "unsupported JSON value"));
  }
  if (auto pushed = Push(value, frame_kind, elements); !pushed) {
    return std::unexpected(pushed.error());
  }
  if (kind == ObjectKind::Instance) {
    return value;
  }
  if (auto written = Append(kind == ObjectKind::Array ? "[" : "{"); !written) {
    return std::unexpected(written.error());
  }
  return std::nullopt;
}

std::expected<std::optional<Value>, JsonRuntimeError> JsonEncoder::EncodeValue() {
  const auto value = values_.at(kPending);
  if (value.IsObject()) {
    return EnterObject(value);
  }
  if (auto written = EncodeScalar(value); !written) {
    return std::unexpected(written.error());
  }
  return std::nullopt;
}

std::expected<void, JsonRuntimeError> JsonEncoder::CheckElement() const {
  if (frame_->enum_elements && !values_.at(kPending).IsNull()) {
    return std::unexpected(Error(ExecutionStatus::JsonEncodeError, "enum is not JSON encodable"));
  }
  return {};
}

std::expected<void, JsonRuntimeError> JsonEncoder::AdvanceArray() {
  auto& frame = *frame_;
  auto& object = *frame.values.front().AsObject();
  if (frame.mutation != *Heap::ArrayMutation(object)) {
    return std::unexpected(
        Error(ExecutionStatus::ConcurrentModification, "array changed during JSON conversion"));
  }
  if (frame.index == *Heap::ArrayLength(object)) {
    if (auto written = Append("]"); !written) {
      return written;
    }
    Pop();
    return {};
  }
  if (frame.index != 0) {
    if (auto written = Append(","); !written) {
      return written;
    }
  }
  const auto element = heap_->GetElement(object, frame.index++);
  if (!element) {
    return std::unexpected(Error(ExecutionStatus::OutOfMemory, "array value allocation failed"));
  }
  values_.at(kPending) = *element;
  pending_ = true;
  return CheckElement();
}

std::expected<void, JsonRuntimeError> JsonEncoder::AdvanceMap() {
  auto& frame = *frame_;
  const auto entry = frame.iterator.Next();
  if (!entry) {
    return std::unexpected(Error(entry.error(), "map changed during JSON conversion"));
  }
  if (!*entry) {
    if (auto written = Append("}"); !written) {
      return written;
    }
    Pop();
    return {};
  }
  frame.values.at(1) = (**entry).key;
  values_.at(kPending) = (**entry).value;
  if (auto checked = CheckElement(); !checked) {
    return checked;
  }
  if (!frame.values.at(1).IsString()) {
    return std::unexpected(
        Error(ExecutionStatus::JsonEncodeError, "JSON object key must be string"));
  }
  if (frame.index++ != 0) {
    if (auto written = Append(","); !written) {
      return written;
    }
  }
  if (auto written = Quote(frame.values.at(1).AsString()->value()); !written) {
    return written;
  }
  pending_ = true;
  return Append(":");
}

std::expected<Value, JsonRuntimeError> JsonEncoder::Advance() {
  if (values_.at(kOutput).IsNull()) {
    if (auto initialized = Initialize(); !initialized) {
      return std::unexpected(initialized.error());
    }
  }
  for (;;) {
    if (pending_) {
      pending_ = false;
      const auto step = EncodeValue();
      if (!step) {
        return std::unexpected(step.error());
      }
      if (*step) {
        return **step;
      }
      continue;
    }
    if (frame_ == nullptr) {
      auto* output = heap_->BuildString(*values_.at(kOutput).AsObject());
      if (output == nullptr) {
        return std::unexpected(OomError(Allocation::Output));
      }
      return Value::String(output);
    }
    if (frame_->kind == JsonFrameKind::Conversion) {
      Pop();
      continue;
    }
    const auto advanced = frame_->kind == JsonFrameKind::Array ? AdvanceArray() : AdvanceMap();
    if (!advanced) {
      return std::unexpected(advanced.error());
    }
  }
}

}  // namespace vela::runtime
