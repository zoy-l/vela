#include "runtime/json/parsed_json.h"
#include "runtime/heap/host_memory.h"

#include <bit>
#include <cstddef>
#include <cstdint>
#include <expected>
#include <limits>
#include <memory>
#include <new>
#include <span>
#include <string_view>
#include <utility>

#include <absl/hash/hash.h>
#include <yyjson.h>

#include "base/execution_status.h"
#include "base/json.h"
#include "runtime/heap/heap.h"
#include "runtime/heap/native_buffer.h"
#include "runtime/json/json.h"
#include "runtime/json/json_path.h"
#include "runtime/value/value.h"

namespace vela::runtime {
namespace {

std::size_t ParseStorageBytes(std::size_t source_size) {
  const auto bytes = yyjson_read_max_memory_usage(source_size, YYJSON_READ_NOFLAG);
  if (bytes == 0 || bytes > std::numeric_limits<std::size_t>::max() - YYJSON_PADDING_SIZE) {
    return 0;
  }
  return bytes + YYJSON_PADDING_SIZE;
}

std::size_t TokenEnd(std::string_view source, std::size_t cursor) {
  const auto first = source[cursor++];
  if (first == '{' || first == '[') {
    return cursor;
  }
  if (first == '"') {
    while (source[cursor] != '"') {
      if (source[cursor++] == '\\') {
        ++cursor;
      }
    }
    return cursor + 1;
  }
  while (cursor < source.size() && !std::string_view(" \t\n\r,]}").contains(source[cursor])) {
    ++cursor;
  }
  return cursor;
}

JsonRuntimeError WithErrorPath(JsonRuntimeError error, std::string_view source, Heap& heap) {
  auto path = JSONPathAtOffset(source, error.offset, heap);
  if (!path) {
    error.status = path.error();
  } else {
    error.path = std::move(*path);
  }
  return error;
}

}  // namespace

void JSONWorkspace::StorageDeleter::operator()(std::byte* memory) const noexcept {
  ::operator delete(memory);
}

JSONWorkspace::JSONWorkspace(Heap& heap, std::size_t bytes) {
  if (bytes <= inline_.size()) {
    bytes_ = std::span(inline_).first(bytes);
    return;
  }
  HostMemory budget(heap, bytes);
  if (budget.IsReserved()) {
    external_.reset(static_cast<std::byte*>(::operator new(bytes, std::nothrow)));
    if (external_ != nullptr) {
      bytes_ = {external_.get(), bytes};
      budget_ = std::move(budget);
    }
  }
}

ParsedJSONStorage::ParsedJSONStorage(Heap& heap, std::size_t source_size)
    : heap_(&heap), storage_(heap, ParseStorageBytes(source_size)) {
  const auto bytes = storage_.bytes();
  if (!bytes.empty()) {
    yyjson_alc_pool_init(&allocator_, bytes.data(), bytes.size());
  }
}

ParsedJSON::ParsedJSON(JsonDocument document, std::string_view source, Heap& heap)
    : document_(std::move(document)), root_(document_.root()), source_(source), heap_(&heap) {}

std::expected<ParsedJSON, JsonRuntimeError> ParsedJSON::Parse(std::string_view source,
                                                              ParsedJSONStorage& storage) {
  auto& heap = storage.heap();
  if (!storage.IsAllocated()) {
    return std::unexpected(JsonRuntimeError{
        .status = ExecutionStatus::OutOfMemory,
        .message = "JSON parse storage allocation failed",
        .expected = {},
        .actual = {},
    });
  }
  auto document = ReadJSONDocument(source, storage.allocator(), YYJSON_READ_BIGNUM_AS_RAW);
  if (!document) {
    auto error = document.error();
    if (error.status == ExecutionStatus::JsonDecodeError) {
      error = WithErrorPath(std::move(error), source, heap);
    }
    return std::unexpected(std::move(error));
  }
  ParsedJSON parsed(std::move(*document), source, heap);
  if (auto indexed = parsed.ValidateNumbers(); !indexed) {
    return std::unexpected(WithErrorPath(std::move(indexed.error()), source, heap));
  }
  return parsed;
}

std::size_t ParsedJSON::Offset(const yyjson_val* value) const noexcept {
  const auto ordinal = static_cast<std::size_t>(value - root_);
  std::size_t cursor = 0;
  for (std::size_t index = 0; index <= ordinal; ++index) {
    cursor = source_.find_first_not_of(" \t\n\r,:]}", cursor);
    if (index == ordinal) {
      return cursor;
    }
    cursor = TokenEnd(source_, cursor);
  }
  std::unreachable();
}

Value ParsedJSON::Number(const yyjson_val* value) noexcept {
  return yyjson_is_int(value) ? Value::Integer(yyjson_get_sint(value))
                              : Value::Double(yyjson_get_real(value));
}

std::size_t ParsedJSON::Slot(const yyjson_val* object, std::string_view key) const noexcept {
  const auto members = members_->values();
  const auto mask = members.size() - 1;
  auto slot = absl::HashOf(object, key) & mask;
  while (members[slot].object != nullptr &&
         (members[slot].object != object ||
          std::string_view(yyjson_get_str(members[slot].key), yyjson_get_len(members[slot].key)) !=
              key)) {
    slot = (slot + 1) & mask;
  }
  return slot;
}

yyjson_val* ParsedJSON::Field(const yyjson_val* object, std::string_view key) const noexcept {
  return members_->values()[Slot(object, key)].value;
}

bool ParsedJSON::IsFirstKey(const yyjson_val* object, const yyjson_val* key) const noexcept {
  return members_->values()[Slot(object, {yyjson_get_str(key), yyjson_get_len(key)})].key == key;
}

std::expected<void, JsonRuntimeError> ParsedJSON::ValidateNumbers() const {
  for (auto& token : std::span(root_, size())) {
    auto* value = &token;
    if (yyjson_is_raw(value) ||
        (yyjson_is_uint(value) &&
         yyjson_get_uint(value) >
             static_cast<std::uint64_t>(std::numeric_limits<std::int64_t>::max()))) {
      const auto integer =
          !yyjson_is_raw(value) ||
          std::string_view(yyjson_get_raw(value), yyjson_get_len(value)).find_first_of(".eE") ==
              std::string_view::npos;
      return std::unexpected(JsonRuntimeError{
          .offset = Offset(value),
          .message = integer ? "JSON integer exceeds signed 64-bit range"
                             : "JSON number exceeds finite double range",
          .kind = JsonRuntimeError::Kind::NumberOutOfRange,
          .expected = {},
          .actual = {},
      });
    }
  }
  return {};
}

std::expected<void, JsonRuntimeError> ParsedJSON::IndexFields() {
  if (members_ != nullptr) {
    return {};
  }
  auto storage =
      std::unique_ptr<MemberIndex>(new (std::nothrow) MemberIndex(*heap_, std::bit_ceil(size())));
  if (storage == nullptr || !storage->IsAllocated()) {
    return std::unexpected(JsonRuntimeError{
        .status = ExecutionStatus::OutOfMemory,
        .message = "JSON field index allocation failed",
        .expected = {},
        .actual = {},
    });
  }
  members_ = std::move(storage);
  const auto members = members_->values();
  std::uninitialized_value_construct_n(members.data(), members.size());
  for (auto& token : std::span(root_, size())) {
    auto* value = &token;
    if (yyjson_is_obj(value)) {
      auto iterator = yyjson_obj_iter_with(value);
      while (auto* key = yyjson_obj_iter_next(&iterator)) {
        auto& member = members[Slot(value, {yyjson_get_str(key), yyjson_get_len(key)})];
        if (member.object == nullptr) {
          member.object = value;
          member.key = key;
        }
        member.value = yyjson_obj_iter_get_val(key);
      }
    }
  }
  return {};
}

}  // namespace vela::runtime
