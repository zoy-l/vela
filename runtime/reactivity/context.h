#pragma once

#include <cstddef>
#include <cstdint>
#include <expected>
#include <optional>

#include "base/declaration.h"
#include "base/execution_status.h"
#include "runtime/reactivity/sources.h"

namespace vela::runtime {

class Isolate;
class ClassLayout;
struct CollectionLayout;
class ReactiveGraph;
class ReactiveListJournal;

enum class ReactivePhase : std::uint8_t { Execution, Collection, BindingCommit };

struct ReactiveStatistics final {
  std::uint64_t computed_evaluations = 0;
  std::uint64_t dependency_checks = 0;
  std::uint64_t watch_callback_attempts = 0;
  std::uint64_t snapshot_seal_bytes = 0;
  std::uint64_t initial_snapshot_bytes = 0;
};

// 每个 Isolate 独占同步上下文；异步续延不保存或恢复写权限。
class ReactiveContext final {
 public:
  explicit ReactiveContext(Isolate& isolate) noexcept : isolate_(&isolate) {}

  [[nodiscard]] std::expected<void, ExecutionStatus> BeginUpdate() noexcept;
  void EndUpdate() noexcept;
  [[nodiscard]] std::expected<void, ExecutionStatus> CheckWrite() const noexcept;
  [[nodiscard]] std::uint64_t update_depth() const noexcept { return update_depth_; }
  [[nodiscard]] ReactivePhase phase() const noexcept { return phase_; }
  [[nodiscard]] std::uint64_t generation() const noexcept { return generation_; }
  [[nodiscard]] std::uint64_t validation_epoch() const noexcept { return validation_epoch_; }
  [[nodiscard]] const ReactiveStatistics& statistics() const noexcept { return statistics_; }
  void ResetStatistics() noexcept { statistics_ = {}; }
  void RecordComputation() noexcept { ++statistics_.computed_evaluations; }
  void RecordDependencyCheck() noexcept { ++statistics_.dependency_checks; }
  void RecordWatchCallback() noexcept { ++statistics_.watch_callback_attempts; }
  void RecordSnapshotSeal(std::size_t bytes) noexcept { statistics_.snapshot_seal_bytes += bytes; }
  void RecordInitialSnapshot(std::size_t bytes) noexcept {
    statistics_.initial_snapshot_bytes += bytes;
  }
  [[nodiscard]] std::expected<ReactiveSourceRecord*, ExecutionStatus> ObserveSource(
      HeapObject& owner,
      DeclarationId declaration) noexcept;
  [[nodiscard]] std::expected<ReactiveSourceRecord*, ExecutionStatus> ObserveComputationSource(
      HeapObject& computation) noexcept;
  [[nodiscard]] std::optional<ReactiveVersion> SourceVersion(
      const HeapObject& owner,
      DeclarationId declaration) const noexcept;
  void SourceChanged(const HeapObject& owner, DeclarationId declaration) noexcept;
  void ForgetSources(const HeapObject& owner) noexcept;
  void Shutdown() noexcept;
  [[nodiscard]] std::size_t source_owner_count() const noexcept;
  [[nodiscard]] HeapObject* collector() const noexcept { return collector_; }
  [[nodiscard]] const CollectionLayout& dependency_map_layout();
  void ComputedChanged(const HeapObject& owner) noexcept;
  [[nodiscard]] std::expected<ReactiveGraph*, ExecutionStatus> EnsureGraph();
  [[nodiscard]] ReactiveGraph* graph() const noexcept { return graph_; }
  [[nodiscard]] const ClassLayout& computation_layout();
  [[nodiscard]] const ClassLayout& binding_layout();
  void BeforeSweep() noexcept;
  [[nodiscard]] std::expected<ReactiveListJournal*, ExecutionStatus> EnsureListJournal();

 private:
  friend class ReactiveReadScope;
  friend class ReactiveComputationScope;
  friend class ReactiveTaskScope;
  friend class ReactiveGraph;
  Isolate* isolate_;
  std::uint64_t update_depth_ = 0;
  ReactivePhase phase_ = ReactivePhase::Execution;
  std::uint64_t generation_ = 0;
  // 结果发布只废弃版本快筛，不伪装成 signal/list 的写入世代。
  std::uint64_t validation_epoch_ = 0;
  ReactiveStatistics statistics_;
  ReactiveSources* sources_ = nullptr;
  HeapObject* collector_ = nullptr;
  const CollectionLayout* dependency_map_layout_ = nullptr;
  const ClassLayout* computation_layout_ = nullptr;
  const ClassLayout* binding_layout_ = nullptr;
  ReactiveGraph* graph_ = nullptr;
  ReactiveListJournal* list_journal_ = nullptr;
};

class ReactiveUpdateScope final {
 public:
  [[nodiscard]] static std::expected<ReactiveUpdateScope, ExecutionStatus> Enter(
      ReactiveContext& context) noexcept;
  ~ReactiveUpdateScope();
  ReactiveUpdateScope(ReactiveUpdateScope&& other) noexcept;
  ReactiveUpdateScope(const ReactiveUpdateScope&) = delete;
  ReactiveUpdateScope& operator=(const ReactiveUpdateScope&) = delete;
  ReactiveUpdateScope& operator=(ReactiveUpdateScope&&) = delete;

 private:
  explicit ReactiveUpdateScope(ReactiveContext& context) noexcept : context_(&context) {}
  ReactiveContext* context_;
};

// 调度任务不继承外层同步片段的写权限或收集身份；仍尊重调用栈中尚未退出的只读边界。
class ReactiveTaskScope final {
 public:
  explicit ReactiveTaskScope(ReactiveContext& context) noexcept;
  ~ReactiveTaskScope();
  ReactiveTaskScope(const ReactiveTaskScope&) = delete;
  ReactiveTaskScope& operator=(const ReactiveTaskScope&) = delete;
  ReactiveTaskScope(ReactiveTaskScope&&) = delete;
  ReactiveTaskScope& operator=(ReactiveTaskScope&&) = delete;

 private:
  ReactiveContext* context_;
  std::uint64_t previous_depth_;
  HeapObject* previous_collector_;
};

// 收集和只读提交共享禁止修改的契约；嵌套退出恢复原阶段。
class ReactiveReadScope final {
 public:
  [[nodiscard]] static ReactiveReadScope Collect(ReactiveContext& context) noexcept;
  [[nodiscard]] static ReactiveReadScope Commit(ReactiveContext& context) noexcept;
  ~ReactiveReadScope();
  ReactiveReadScope(const ReactiveReadScope&) = delete;
  ReactiveReadScope& operator=(const ReactiveReadScope&) = delete;
  ReactiveReadScope(ReactiveReadScope&&) = delete;
  ReactiveReadScope& operator=(ReactiveReadScope&&) = delete;

 private:
  ReactiveReadScope(ReactiveContext& context, ReactivePhase phase) noexcept;
  ReactiveContext* context_;
  ReactivePhase previous_;
};

class ReactiveComputationScope final {
 public:
  ReactiveComputationScope(ReactiveContext& context, HeapObject& owner) noexcept;
  ~ReactiveComputationScope();
  ReactiveComputationScope(const ReactiveComputationScope&) = delete;
  ReactiveComputationScope& operator=(const ReactiveComputationScope&) = delete;
  ReactiveComputationScope(ReactiveComputationScope&&) = delete;
  ReactiveComputationScope& operator=(ReactiveComputationScope&&) = delete;

 private:
  ReactiveContext* context_;
  HeapObject* owner_;
  HeapObject* previous_;
  ReactiveReadScope collection_;
};

}  // namespace vela::runtime
