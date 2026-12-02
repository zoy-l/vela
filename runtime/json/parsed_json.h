#pragma once

#include <cstddef>
#include <expected>
#include <memory>
#include <string_view>

#include <yyjson.h>

#include "base/json.h"
#include "runtime/heap/heap.h"
#include "runtime/heap/native_buffer.h"
#include "runtime/json/json.h"
#include "runtime/value/value.h"

namespace vela::runtime {

[[nodiscard]] std::expected<JsonDocument, JsonRuntimeError> ReadJSONDocument(
    std::string_view source,
    Heap& heap,
    yyjson_read_flag flags = YYJSON_READ_NUMBER_AS_RAW);
[[nodiscard]] std::expected<JsonDocument, JsonRuntimeError>
ReadJSONDocument(std::string_view source, const yyjson_alc& allocator, yyjson_read_flag flags);
[[nodiscard]] std::expected<Value, JsonRuntimeError> ReadJSONNumber(std::string_view token);

// 输入副本与 DOM 共用一次会话 arena；小输入放在栈上，大输入仍由 Heap 完整核算。
// 不可移动：yyjson allocator 的上下文和节点均借用 storage，必须先销毁解析文档。
class ParsedJSONStorage final {
 public:
  ParsedJSONStorage(Heap& heap, std::size_t source_size);
  [[nodiscard]] bool IsAllocated() const noexcept { return allocator_.malloc != nullptr; }
  [[nodiscard]] Heap& heap() const noexcept { return *heap_; }
  [[nodiscard]] const yyjson_alc& allocator() const noexcept { return allocator_; }

 private:
  static constexpr std::size_t kInlineWords = 1024 / sizeof(std::max_align_t);
  Heap* heap_;
  NativeBuffer<std::max_align_t, kInlineWords> storage_;
  yyjson_alc allocator_{};
};

// 会话独占解析 arena 和索引；所有 view 借用本对象，结束时一起释放，不进入托管结果图。
class ParsedJSON final {
 public:
  [[nodiscard]] static std::expected<ParsedJSON, JsonRuntimeError> Parse(
      std::string_view source,
      ParsedJSONStorage& storage);
  [[nodiscard]] yyjson_val* root() const noexcept { return root_; }
  [[nodiscard]] std::size_t size() const noexcept { return document_.value_count(); }
  [[nodiscard]] std::size_t Offset(const yyjson_val* value) const noexcept;
  [[nodiscard]] static Value Number(const yyjson_val* value) noexcept;
  [[nodiscard]] std::expected<void, JsonRuntimeError> IndexFields();
  // Field 和 IsFirstKey 只消费成功建立的索引；类解码直接使用映像的 schema 索引。
  [[nodiscard]] yyjson_val* Field(const yyjson_val* object, std::string_view key) const noexcept;
  [[nodiscard]] bool IsFirstKey(const yyjson_val* object, const yyjson_val* key) const noexcept;

 private:
  struct Member final {
    const yyjson_val* object = nullptr;
    const yyjson_val* key = nullptr;
    yyjson_val* value = nullptr;
  };
  static constexpr std::size_t kInlineMembers = 16;
  using MemberIndex = NativeBuffer<Member, kInlineMembers>;
  ParsedJSON(JsonDocument document, std::string_view source, Heap& heap);
  [[nodiscard]] std::expected<void, JsonRuntimeError> ValidateNumbers() const;
  [[nodiscard]] std::size_t Slot(const yyjson_val* object, std::string_view key) const noexcept;

  JsonDocument document_;
  yyjson_val* root_;
  std::string_view source_;
  Heap* heap_;
  std::unique_ptr<MemberIndex> members_;
};

}  // namespace vela::runtime
