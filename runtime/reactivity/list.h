#pragma once

#include <cstddef>
#include <cstdint>
#include <expected>
#include <span>

#include "base/execution_status.h"
#include "runtime/value/object.h"
#include "runtime/value/value.h"

namespace vela::runtime {

class Isolate;

// 所有公开修改在同一入口检查权限、借用、类型和日志准备；普通数组路径不参与分流。
class ReactiveList final {
 public:
  [[nodiscard]] static std::expected<HeapObject*, ExecutionStatus>
  Create(Isolate& isolate, const ArrayLayout& layout, std::span<const Value> values);
  [[nodiscard]] static std::expected<void, ExecutionStatus> Observe(Isolate& isolate,
                                                                    HeapObject& list);
  [[nodiscard]] static std::expected<std::uint32_t, ExecutionStatus> Length(Isolate& isolate,
                                                                            HeapObject& list);
  [[nodiscard]] static std::expected<std::uint32_t, ExecutionStatus> Capacity(
      const HeapObject& list) noexcept;
  [[nodiscard]] static std::uint64_t Version(const HeapObject& list) noexcept;
  [[nodiscard]] static std::uint64_t Structure(const HeapObject& list) noexcept;
  [[nodiscard]] static std::expected<Value, ExecutionStatus> Get(Isolate& isolate,
                                                                 HeapObject& list,
                                                                 std::uint32_t index);
  [[nodiscard]] static std::expected<void, ExecutionStatus> Set(Isolate& isolate,
                                                                HeapObject& list,
                                                                std::uint32_t index,
                                                                Value value);
  [[nodiscard]] static std::expected<std::uint32_t, ExecutionStatus> Push(Isolate& isolate,
                                                                          HeapObject& list,
                                                                          Value value);
  [[nodiscard]] static std::expected<Value, ExecutionStatus> Pop(Isolate& isolate,
                                                                 HeapObject& list);
  [[nodiscard]] static std::expected<Value, ExecutionStatus> Shift(Isolate& isolate,
                                                                   HeapObject& list);
  [[nodiscard]] static std::expected<void, ExecutionStatus> Splice(Isolate& isolate,
                                                                   HeapObject& list,
                                                                   std::uint32_t index,
                                                                   std::uint32_t removed,
                                                                   HeapObject& inserted);
  [[nodiscard]] static std::expected<void, ExecutionStatus> ReplaceAll(Isolate& isolate,
                                                                       HeapObject& list,
                                                                       HeapObject& values);
  [[nodiscard]] static std::expected<void, ExecutionStatus> Fill(Isolate& isolate,
                                                                 HeapObject& list,
                                                                 Value value,
                                                                 std::uint32_t start,
                                                                 std::uint32_t end);
  [[nodiscard]] static std::expected<void, ExecutionStatus> Reverse(Isolate& isolate,
                                                                    HeapObject& list);
  [[nodiscard]] static std::expected<void, ExecutionStatus> Clear(Isolate& isolate,
                                                                  HeapObject& list);
  [[nodiscard]] static std::expected<void, ExecutionStatus> Reserve(Isolate& isolate,
                                                                    HeapObject& list,
                                                                    std::size_t capacity);
  [[nodiscard]] static std::expected<HeapObject*, ExecutionStatus> Slice(Isolate& isolate,
                                                                         HeapObject& list,
                                                                         std::uint32_t start,
                                                                         std::uint32_t end);
  [[nodiscard]] static std::expected<HeapObject*, ExecutionStatus> Clone(Isolate& isolate,
                                                                         HeapObject& list);
  [[nodiscard]] static std::expected<void, ExecutionStatus> CheckWrite(Isolate& isolate,
                                                                       HeapObject& list);

 private:
  enum class End : std::uint8_t { Front, Back };
  [[nodiscard]] static std::expected<Value, ExecutionStatus> RemoveEnd(Isolate& isolate,
                                                                       HeapObject& list,
                                                                       End end);
  [[nodiscard]] static std::expected<void, ExecutionStatus> EditValue(Isolate& isolate,
                                                                      HeapObject& list,
                                                                      std::uint32_t index,
                                                                      std::uint32_t removed,
                                                                      Value value);
  static void ReplacePrepared(Isolate& isolate,
                              HeapObject& list,
                              std::uint32_t index,
                              std::uint32_t removed,
                              std::span<const std::byte> inserted) noexcept;
  static void Changed(Isolate& isolate, HeapObject& list) noexcept;
};

}  // namespace vela::runtime
