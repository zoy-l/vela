#pragma once

#include <cstdint>
#include <expected>
#include <optional>

#include <absl/functional/any_invocable.h>

#include "base/execution_status.h"
#include "runtime/reactivity/list_batch.h"
#include "runtime/value/value.h"

namespace vela::runtime {

class Isolate;
class NativeExecution;
struct HeapObject;
struct ReactiveBindingState;

enum class ReactiveBindingKind : std::uint8_t { Value, List };
enum class ReactiveCommit : std::uint8_t { Unchanged, Changed };

struct ReactiveBindingCallbacks final {
  absl::AnyInvocable<std::expected<ReactiveCommit, ExecutionStatus>(NativeExecution&, Value)>
      commit;
  absl::AnyInvocable<void()> effect;
  absl::AnyInvocable<void()> cleanup;
};

using ReactiveListCommit = absl::AnyInvocable<std::expected<ReactiveCommit, ExecutionStatus>(
    NativeExecution&,
    const std::optional<ReactiveListDelivery>&)>;

struct ReactiveListBindingCallbacks final {
  ReactiveListCommit commit;
  absl::AnyInvocable<void()> effect;
  absl::AnyInvocable<void()> cleanup;
};

// read 使用真实 Vela callable 的捕获版本；提交与副作用分别进入调度波次的两个阶段。
// 句柄属于 Isolate 线程，并在 Isolate 销毁前释放；停止会撤销其所有排队工作。
class ReactiveReadBinding final {
 public:
  [[nodiscard]] static std::expected<ReactiveReadBinding, ExecutionStatus> Subscribe(
      Isolate& isolate,
      Value read,
      ReactiveBindingCallbacks callbacks,
      ReactiveBindingKind kind = ReactiveBindingKind::Value);
  [[nodiscard]] static std::expected<ReactiveReadBinding, ExecutionStatus>
  SubscribeList(Isolate& isolate, Value read, ReactiveListBindingCallbacks callbacks);
  ~ReactiveReadBinding();
  ReactiveReadBinding(ReactiveReadBinding&& other) noexcept;
  ReactiveReadBinding(const ReactiveReadBinding&) = delete;
  ReactiveReadBinding& operator=(const ReactiveReadBinding&) = delete;
  ReactiveReadBinding& operator=(ReactiveReadBinding&&) = delete;
  [[nodiscard]] bool IsDisposed() const noexcept;
  [[nodiscard]] std::expected<void, ExecutionStatus> Rebind(Value read);
  void Dispose() noexcept;

 private:
  [[nodiscard]] static std::expected<ReactiveReadBinding, ExecutionStatus> Create(
      Isolate& isolate,
      Value read,
      ReactiveBindingCallbacks callbacks,
      ReactiveBindingKind kind,
      ReactiveListCommit list_commit);
  explicit ReactiveReadBinding(ReactiveBindingState& state) noexcept : state_(&state) {}
  ReactiveBindingState* state_;
};

}  // namespace vela::runtime
