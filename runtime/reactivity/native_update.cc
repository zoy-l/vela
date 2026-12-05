#include "runtime/reactivity/native_update.h"

#include <cstdint>
#include <expected>
#include <span>
#include <utility>

#include "base/execution_status.h"
#include "runtime/heap/heap.h"
#include "runtime/heap/native_stack_roots.h"
#include "runtime/isolate/isolate.h"
#include "runtime/native/native_abi.h"
#include "runtime/native/native_image.h"
#include "runtime/reactivity/context.h"
#include "runtime/reactivity/list_batch.h"
#include "runtime/value/value.h"

namespace vela::runtime {

std::expected<ReactiveUpdateScope, ExecutionStatus> ReactiveUpdateScope::Enter(
    ReactiveContext& context) noexcept {
  const auto entered = context.BeginUpdate();
  if (!entered) {
    return std::unexpected(entered.error());
  }
  return ReactiveUpdateScope(context);
}

ReactiveUpdateScope::ReactiveUpdateScope(ReactiveUpdateScope&& other) noexcept
    : context_(std::exchange(other.context_, nullptr)) {}

ReactiveUpdateScope::~ReactiveUpdateScope() {
  if (context_ != nullptr) {
    context_->EndUpdate();
  }
}

std::expected<void, ExecutionStatus> ReactiveContext::BeginUpdate() noexcept {
  if (phase_ != ReactivePhase::Execution) {
    return std::unexpected(ExecutionStatus::ReactiveReadOnly);
  }
  ++update_depth_;
  ++isolate_->native_control().state().reactive_scopes;
  return {};
}

void ReactiveContext::EndUpdate() noexcept {
  --update_depth_;
  if (update_depth_ == 0 && list_journal_ != nullptr) {
    list_journal_->Seal();
  }
  --isolate_->native_control().state().reactive_scopes;
}

std::expected<void, ExecutionStatus> ReactiveContext::CheckWrite() const noexcept {
  if (phase_ != ReactivePhase::Execution) {
    return std::unexpected(ExecutionStatus::ReactiveReadOnly);
  }
  if (update_depth_ == 0) {
    return std::unexpected(ExecutionStatus::ReactiveWriteOutsideUpdate);
  }
  return {};
}

extern "C" std::uint8_t vela_native_v1_update_closure(NativeExecution* execution,
                                                      HeapObject* closure,
                                                      NativeNullaryEntry entry,
                                                      NativeValue* result) {
  const auto retained = Value::Object(closure);
  const NativeRootScope root(execution->isolate().heap(), std::span(&retained, 1));
  const auto entered = ReactiveUpdateScope::Enter(execution->isolate().reactivity());
  if (!entered) {
    return ToNativeStatus(entered.error());
  }
  const auto output = entry(execution, closure);
  const auto status = DecodeNativeNullaryStatus(output);
  if (status == ToNativeStatus(ExecutionStatus::Returned)) {
    *result = DecodeNativeNullaryValue(output);
  }
  return status;
}

}  // namespace vela::runtime
