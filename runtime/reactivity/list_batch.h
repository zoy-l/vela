#pragma once

#include <cstddef>
#include <cstdint>
#include <expected>
#include <optional>
#include <span>

#include "base/execution_status.h"
#include "runtime/value/value.h"

namespace vela::runtime {

class Heap;
class Isolate;
struct HeapObject;
namespace reactive_internal {
struct ListBatch;
struct ListConsumer;
struct ListOperation;
struct ListStorage;
}

enum class ReactiveListOperationKind : std::uint8_t { Splice, ReplaceAll };

// 只读包装借用载荷到订阅确认或销毁；struct 读取仍返回独立值副本。
class ReactiveListOperationView final {
 public:
  [[nodiscard]] ReactiveListOperationKind kind() const noexcept;
  [[nodiscard]] std::uint32_t index() const noexcept;
  [[nodiscard]] std::uint32_t removed() const noexcept;
  [[nodiscard]] std::uint32_t length() const noexcept;
  [[nodiscard]] Value payload() const noexcept;
  [[nodiscard]] std::expected<Value, ExecutionStatus> Get(std::uint32_t index) const;

 private:
  friend class ReactiveListDelivery;
  ReactiveListOperationView(Heap& heap, const reactive_internal::ListOperation& operation)
      : heap_(&heap), operation_(&operation) {}
  Heap* heap_;
  const reactive_internal::ListOperation* operation_;
};

class ReactiveListDelivery final {
 public:
  [[nodiscard]] std::uint64_t batch() const noexcept { return batch_; }
  [[nodiscard]] std::uint64_t start_version() const noexcept { return start_version_; }
  [[nodiscard]] std::uint64_t end_version() const noexcept { return end_version_; }
  [[nodiscard]] std::uint32_t start_length() const noexcept { return start_length_; }
  [[nodiscard]] std::uint32_t end_length() const noexcept { return end_length_; }
  [[nodiscard]] std::size_t operation_count() const noexcept { return count_; }
  [[nodiscard]] bool IsInitial() const noexcept { return initial_; }
  [[nodiscard]] std::expected<ReactiveListOperationView, ExecutionStatus> Operation(
      std::size_t index) const noexcept;

 private:
  friend class ReactiveListSubscription;
  Heap* heap_ = nullptr;
  const reactive_internal::ListOperation* operations_ = nullptr;
  std::uint64_t batch_ = 0;
  std::uint64_t start_version_ = 0;
  std::uint64_t end_version_ = 0;
  std::uint32_t start_length_ = 0;
  std::uint32_t end_length_ = 0;
  std::size_t count_ = 0;
  bool initial_ = false;
};

// 宿主按挂载寿命持有；只在 Isolate 线程使用并在 Isolate 之前销毁。
// Next 先保根载荷，Acknowledge 在消费者成功提交后推进游标，失败可原样重试。
class ReactiveListSubscription final {
 public:
  [[nodiscard]] static std::expected<ReactiveListSubscription, ExecutionStatus> Subscribe(
      Isolate& isolate,
      HeapObject& list);
  ~ReactiveListSubscription();
  ReactiveListSubscription(ReactiveListSubscription&& other) noexcept;
  ReactiveListSubscription(const ReactiveListSubscription&) = delete;
  ReactiveListSubscription& operator=(const ReactiveListSubscription&) = delete;
  ReactiveListSubscription& operator=(ReactiveListSubscription&&) = delete;
  [[nodiscard]] bool IsObserving(const HeapObject& list) const noexcept;
  [[nodiscard]] std::expected<std::optional<ReactiveListDelivery>, ExecutionStatus> Next();
  [[nodiscard]] std::expected<void, ExecutionStatus> Acknowledge(std::uint64_t version) noexcept;
  void Dispose() noexcept;

 private:
  friend class ReactiveGraph;
  // 托管观察者由自身字段保活源；列表负责追踪历史载荷，宿主根可在挂载前撤去。
  void ReleaseRoots() noexcept;
  ReactiveListSubscription(Isolate& isolate, reactive_internal::ListConsumer& consumer)
      : isolate_(&isolate), consumer_(&consumer) {}
  Isolate* isolate_;
  reactive_internal::ListConsumer* consumer_;
};

// 当前批次只有准备入口能分配；Seal 在正常和异常退出时均不分配。
class ReactiveListJournal final {
 public:
  explicit ReactiveListJournal(Isolate& isolate) noexcept : isolate_(&isolate) {}
  ~ReactiveListJournal();
  ReactiveListJournal(const ReactiveListJournal&) = delete;
  ReactiveListJournal& operator=(const ReactiveListJournal&) = delete;
  ReactiveListJournal(ReactiveListJournal&&) = delete;
  ReactiveListJournal& operator=(ReactiveListJournal&&) = delete;
  [[nodiscard]] std::expected<void, ExecutionStatus> PrepareSplice(
      HeapObject& list,
      std::uint32_t index,
      std::uint32_t removed,
      std::span<const std::byte> inserted,
      std::uint32_t result_length);
  [[nodiscard]] std::expected<void, ExecutionStatus> PrepareSnapshot(HeapObject& list,
                                                                     std::uint32_t result_length);
  void Seal() noexcept;
  static void Trace(Heap& heap, const reactive_internal::ListStorage& storage) noexcept;

 private:
  [[nodiscard]] std::expected<reactive_internal::ListBatch*, ExecutionStatus> Current(
      HeapObject& list);
  [[nodiscard]] static std::expected<void, ExecutionStatus> ReservePayload(Heap& heap,
                                                                           HeapObject& array,
                                                                           std::uint32_t required);
  static void CopyPayload(Heap& heap,
                          HeapObject& array,
                          std::uint32_t offset,
                          std::span<const std::byte> bytes) noexcept;
  Isolate* isolate_;
  reactive_internal::ListBatch* dirty_ = nullptr;
  std::uint64_t batch_ = 0;
};

}  // namespace vela::runtime
