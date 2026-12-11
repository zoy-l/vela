#pragma once

#include <array>
#include <cstddef>
#include <expected>
#include <memory>
#include <span>
#include <string_view>

#include <yyjson.h>

#include "base/json.h"
#include "runtime/heap/heap.h"
#include "runtime/heap/host_memory.h"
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

// 解析和解码的临时空间随同步调用释放，大块由原生分配器复用；Heap 核算整个借用期。
class JSONWorkspace final {
 public:
  JSONWorkspace(Heap& heap, std::size_t bytes);
  ~JSONWorkspace() = default;
  JSONWorkspace(const JSONWorkspace&) = delete;
  JSONWorkspace& operator=(const JSONWorkspace&) = delete;
  JSONWorkspace(JSONWorkspace&&) = delete;
  JSONWorkspace& operator=(JSONWorkspace&&) = delete;
  [[nodiscard]] std::span<std::byte> bytes() const noexcept { return bytes_; }

 private:
  struct StorageDeleter final {
    void operator()(std::byte* memory) const noexcept;
  };
  static constexpr std::size_t kInlineBytes = 1024;
  alignas(std::max_align_t) std::array<std::byte, kInlineBytes> inline_{};
  HostMemory budget_;
  std::unique_ptr<std::byte, StorageDeleter> external_;
  std::span<std::byte> bytes_;
};

// 输入副本与 DOM 共用一次会话 arena。
// 不可移动：yyjson allocator 的上下文和节点均借用 storage，必须先销毁解析文档。
class ParsedJSONStorage final {
 public:
  ParsedJSONStorage(Heap& heap, std::size_t source_size);
  [[nodiscard]] bool IsAllocated() const noexcept { return allocator_.malloc != nullptr; }
  [[nodiscard]] Heap& heap() const noexcept { return *heap_; }
  [[nodiscard]] const yyjson_alc& allocator() const noexcept { return allocator_; }

 private:
  Heap* heap_;
  JSONWorkspace storage_;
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
