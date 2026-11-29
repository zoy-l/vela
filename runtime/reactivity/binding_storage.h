#pragma once

#include <cstddef>
#include <memory>
#include <optional>

#include "base/execution_status.h"
#include "runtime/async/execution_context.h"
#include "runtime/heap/heap.h"
#include "runtime/reactivity/binding.h"
#include "runtime/reactivity/list_batch.h"
#include "runtime/value/value.h"

namespace vela::runtime {

class Isolate;
struct FutureTaskRun;

// 宿主句柄与图节点各持有一个原生引用；撤销后图将最后的清理工作移交副作用阶段。
struct ReactiveBindingState final {
  ReactiveBindingState(Isolate& owner,
                       Value retained,
                       ReactiveBindingCallbacks actions,
                       ReactiveBindingKind kind,
                       ReactiveListCommit apply_list);
  void Retain() noexcept;
  void Release() noexcept;
  Isolate* isolate;
  Value subscription;
  RootRange root;
  ReactiveBindingCallbacks callbacks;
  ReactiveBindingKind kind;
  ReactiveListCommit list_commit;
  std::optional<ReactiveListSubscription> list_subscription;
  HeapObject* list_owner = nullptr;
  ReactiveBindingState* retired_next = nullptr;
  std::size_t references = 1;
  std::optional<ExecutionContext> context;
  std::weak_ptr<FutureTaskRun> run;
  bool active = true;
  bool initialized = false;
  bool effect_pending = false;
  bool dirty = true;
  ExecutionStatus blocked_status = ExecutionStatus::Returned;
};

}  // namespace vela::runtime
