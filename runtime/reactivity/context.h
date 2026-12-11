#pragma once

#include <cstddef>
#include <cstdint>
#include <expected>
#include <optional>
#include <utility>

#include "base/declaration.h"
#include "base/execution_status.h"
#include "runtime/reactivity/sources.h"

namespace vela::runtime {

class Isolate;
class ClassLayout;
class Value;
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
  [[nodiscard]] std::uint64_t validation_epoch() const noexcept { return validation_epoch_; }
  [[nodiscard]] const ReactiveStatistics& statistics() const noexcept { return statistics_; }
  void ResetStatistics() noexcept { statistics_ = {}; }
  void RecordComputation() noexcept { ++statistics_.computed_evaluations; }
  void RecordDependencyCheck(std::size_t count = 1) noexcept { statistics_.dependency_checks += count; }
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
  [[nodiscard]] HeapObject* current_scope() const noexcept { return current_scope_; }
  [[nodiscard]] const ClassLayout& scope_entry_layout();
  [[nodiscard]] const CollectionLayout& dependency_map_layout();
  // 唯一订阅者已消费版本时，发布方只更新版本，无需浅层通知。
  void AdvanceComputedVersion(ReactiveSourceRecord* source) noexcept {
    ++validation_epoch_;
    if (source != nullptr) {
      ++source->stamp.version;
    }
  }
  void ComputedChanged(const HeapObject& owner, const HeapObject* pull_consumer) noexcept;
  [[nodiscard]] std::expected<ReactiveGraph*, ExecutionStatus> EnsureGraph();
  [[nodiscard]] ReactiveGraph* graph() const noexcept { return graph_; }
  [[nodiscard]] HeapObject* AllocateSignalCell(Value value) noexcept;
  [[nodiscard]] HeapObject* AllocateComputedCell(Value read);
  [[nodiscard]] const ClassLayout& computation_layout();
  [[nodiscard]] const ClassLayout& binding_layout();
  void BeforeSweep() noexcept;
  [[nodiscard]] std::expected<ReactiveListJournal*, ExecutionStatus> EnsureListJournal();

 private:
  friend class ReactiveReadScope;
  friend class ReactiveCollectorScope;
  friend class ReactiveComputationScope;
  friend class ReactiveScopeFrame;
  friend class ReactiveTaskScope;
  friend class ReactiveGraph;
  template <class Layout, class Create>
  static const Layout& GetOrCreateLayout(const Layout*& cached, Create create) {
    if (cached == nullptr) {
      cached = create();
    }
    return *cached;
  }
  Isolate* isolate_;
  std::uint64_t update_depth_ = 0;
  ReactivePhase phase_ = ReactivePhase::Execution;
  // 写入和计算结果发布均废弃版本快筛。
  std::uint64_t validation_epoch_ = 0;
  ReactiveStatistics statistics_;
  ReactiveSources* sources_ = nullptr;
  HeapObject* collector_ = nullptr;
  HeapObject* current_scope_ = nullptr;
  const ClassLayout* scope_entry_layout_ = nullptr;
  const CollectionLayout* dependency_map_layout_ = nullptr;
  const ClassLayout* signal_layout_ = nullptr;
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

class ReactiveCollectorScope final {
 public:
  ReactiveCollectorScope(ReactiveContext& context, HeapObject* collector) noexcept
      : context_(&context), previous_(std::exchange(context.collector_, collector)) {}
  ~ReactiveCollectorScope() { context_->collector_ = previous_; }
  ReactiveCollectorScope(const ReactiveCollectorScope&) = delete;
  ReactiveCollectorScope& operator=(const ReactiveCollectorScope&) = delete;
  ReactiveCollectorScope(ReactiveCollectorScope&&) = delete;
  ReactiveCollectorScope& operator=(ReactiveCollectorScope&&) = delete;

 private:
  ReactiveContext* context_;
  HeapObject* previous_;
};

// 同步调用切换生命周期所有者；调用方负责在此期间保根。
class ReactiveScopeFrame final {
 public:
  ReactiveScopeFrame(ReactiveContext& context, HeapObject* owner) noexcept;
  ~ReactiveScopeFrame();
  ReactiveScopeFrame(const ReactiveScopeFrame&) = delete;
  ReactiveScopeFrame& operator=(const ReactiveScopeFrame&) = delete;
  ReactiveScopeFrame(ReactiveScopeFrame&&) = delete;
  ReactiveScopeFrame& operator=(ReactiveScopeFrame&&) = delete;

 private:
  ReactiveContext* context_;
  HeapObject* previous_;
};

// 调度任务不继承外层同步片段的写权限、收集身份或生命周期所有者。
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
  ReactiveCollectorScope untrack_;
  ReactiveScopeFrame owner_;
  std::uint64_t previous_depth_;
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
  // 只有失败缓存重新求值才需要区分求值重入与失败读集校验。
  HeapObject* owner_;
  ReactiveReadScope collection_;
  ReactiveCollectorScope collector_;
};

}  // namespace vela::runtime
