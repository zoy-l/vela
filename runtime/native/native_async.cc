#include "runtime/native/native_async.h"
#include <optional>

#include <algorithm>
#include <array>
#include <atomic>
#include <bit>
#include <cstddef>
#include <cstdint>
#include <expected>
#include <memory>
#include <span>
#include <tuple>
#include <utility>
#include <vector>

#include "base/async_operation.h"
#include "base/execution_status.h"
#include "runtime/async/async_state.h"
#include "runtime/async/execution_context.h"
#include "runtime/async/future.h"
#include "runtime/async/future_composition.h"
#include "runtime/async/future_operations.h"
#include "runtime/dynamic/dynamic_async.h"
#include "runtime/exceptions/error.h"
#include "runtime/heap/heap.h"
#include "runtime/isolate/isolate.h"
#include "runtime/native/native_abi.h"
#include "runtime/native/native_await.h"
#include "runtime/native/native_call.h"
#include "runtime/native/native_control.h"
#include "runtime/native/native_image.h"
#include "runtime/native/native_instance.h"
#include "runtime/native/native_version.h"
#include "runtime/value/object.h"
#include "runtime/value/value.h"
#include "runtime/value/value_operations.h"

namespace vela::runtime {

using internal::StoreNativeResult;

namespace {

enum class SuspensionReference : std::uint8_t { Instance, Output, Source, Count };
constexpr auto kSuspensionReferences = static_cast<std::size_t>(SuspensionReference::Count);

FutureCall DescribeFutureCall(NativeExecution& execution,
                              AsyncOperation operation,
                              std::span<const Value> values) {
  FutureCall call{
      .operation = operation,
      .values = values,
      .retained = execution.instance().state(),
      .type_error = {},
      .timeout_error = {},
  };
  if (operation == AsyncOperation::Then || operation == AsyncOperation::CatchError ||
      operation == AsyncOperation::Timeout) {
    call.type_error = execution.Diagnostic(ExecutionStatus::TypeError,
                                           "Future callback result does not match its result type");
  }
  if (operation == AsyncOperation::Timeout) {
    call.timeout_error = execution.Diagnostic(ExecutionStatus::Thrown, "Future timed out");
  }
  return call;
}

FutureDiagnostic CompletionDiagnostic(NativeExecution& execution,
                                      AsyncOperation operation,
                                      std::span<const Value> values) {
  return operation == AsyncOperation::CompleterError
             ? execution.Diagnostic(ExecutionStatus::Thrown,
                                    ErrorMessage(values[1], execution.isolate().error_layout()))
             : FutureDiagnostic{};
}

const TypeConstraint& AsyncResultType(const NativeExecution& execution, std::uint32_t function) {
  const auto& instance = execution.instance();
  const auto type = instance.image().function(function).result_type;
  return instance.layouts().types[type];
}

std::expected<Value, ExecutionStatus> BindResult(NativeExecution& execution,
                                                 std::uint32_t function,
                                                 Value value) {
  return BindValueType(value, AsyncResultType(execution, function));
}

std::expected<Value, ExecutionStatus> AllocateSuspensionResult(NativeExecution& execution,
                                                               std::uint32_t function) {
  auto& isolate = execution.isolate();
  auto& heap = isolate.heap();
  auto future = Future::PendingInternal(isolate.scheduler());
  const auto allocated = AllocatedValue(heap.AllocateFuture(std::move(future)));
  if (!allocated) {
    return allocated;
  }
  return BindResult(execution, function, *allocated);
}

struct SuspensionPoint final {
  NativeResumeEntry entry = nullptr;
  std::uint32_t instruction = 0;
};

class SuspendedFrameRegistration final {
 public:
  SuspendedFrameRegistration(FutureScheduler& scheduler, std::size_t bytes) noexcept
      : scheduler_(&scheduler), bytes_(bytes) {
    scheduler.AddSuspendedFrame(bytes);
  }
  ~SuspendedFrameRegistration() { scheduler_->RemoveSuspendedFrame(bytes_); }
  SuspendedFrameRegistration(const SuspendedFrameRegistration&) = delete;
  SuspendedFrameRegistration& operator=(const SuspendedFrameRegistration&) = delete;
  SuspendedFrameRegistration(SuspendedFrameRegistration&&) = delete;
  SuspendedFrameRegistration& operator=(SuspendedFrameRegistration&&) = delete;

 private:
  FutureScheduler* scheduler_;
  std::size_t bytes_;
};

enum class ResumeFailure : std::uint8_t { Stopped, Published };

ResumeFailure PublishResumeFailure(NativeExecution& execution,
                                   Future& output,
                                   ExecutionStatus status) {
  if (status == ExecutionStatus::ExecutionStopped) {
    return ResumeFailure::Stopped;
  }
  CompleteFutureError(execution.isolate(), output, execution.ExceptionPayload(),
                      execution.FailureDiagnostic(status));
  return ResumeFailure::Published;
}

}  // namespace

class NativeSuspendedFrame final : public std::enable_shared_from_this<NativeSuspendedFrame> {
 public:
  NativeSuspendedFrame(Isolate& isolate,
                       SuspensionPoint point,
                       std::size_t capacity,
                       Value instance,
                       std::uint32_t function,
                       Value output)
      : isolate_(&isolate),
        point_(point),
        values_(capacity + kSuspensionReferences),
        version_(*instance.AsObject(), function, std::nullopt, point.instruction),
        registration_(isolate.scheduler(),
                      sizeof(NativeSuspendedFrame) + (values_.capacity() * sizeof(Value))) {
    Reference(SuspensionReference::Instance) = instance;
    Reference(SuspensionReference::Output) = output;
  }

  void Resume(const FutureResult& completion) {
    version_.SetExecuting();
    auto instance = NativeInstance::Borrow(*Reference(SuspensionReference::Instance).AsObject());
    NativeExecution execution(instance);
    NativeResumeState state{
        .saved = Saved().data(),
        .completion = &completion,
        .frame = this,
        .instruction = point_.instruction,
    };
    const auto status = static_cast<ExecutionStatus>(point_.entry(&execution, &state));
    if (status == ExecutionStatus::Returned) {
      return;
    }
    auto& output = result();
    if (PublishResumeFailure(execution, output, status) == ResumeFailure::Stopped) {
      output.KeepAlive({});
      std::ranges::fill(values_, Value::Null());
    }
  }

  void Start(std::uint32_t instruction, Value source, std::span<const NativeValue> saved) {
    // 结果只需发布一次激活所有权；每次重新挂起的写屏障由 ObserveResult 负责。
    result().KeepAlive(std::shared_ptr<std::vector<Value>>(shared_from_this(), &values_));
    Suspend(instruction, source, saved);
  }

  void Suspend(std::uint32_t instruction, Value source, std::span<const NativeValue> saved) {
    point_.instruction = instruction;
    version_.SetSuspended(instruction);
    const auto destination = Saved();
    for (std::size_t index = 0; index < saved.size(); ++index) {
      destination[index] = DecodeNativeValue(saved[index]);
    }
    Reference(SuspensionReference::Source) = source;
    // 别名共享持有激活及其固定 vector，排队的 RootRange 始终指向同一存储。
    // 激活只保存 Future 的托管指针，不能反向持有强 Future 句柄形成 C++ 所有权环。
    std::shared_ptr<std::vector<Value>> references(shared_from_this(), &values_);
    // references 已覆盖回调执行期，回调借用激活，无需重复持有同一个控制块。
    auto resume = [this](const FutureResult& completion) { Resume(completion); };
    if (const auto* future = AsFuture(source); future != nullptr) {
      // 当前激活和排队监听器覆盖源对象的借用期，无需额外创建宿主根句柄。
      future->ObserveResult(resume, std::move(references));
    } else {
      RootFutureValue(*isolate_, source).ObserveResult(resume, std::move(references));
    }
  }

  void ReleaseSaved() {
    std::ranges::fill(Saved(), Value::Null());
    Reference(SuspensionReference::Source) = Value::Null();
  }

  [[nodiscard]] Future& result() {
    return *Heap::GetFuture(*Reference(SuspensionReference::Output).AsObject());
  }

 private:
  [[nodiscard]] std::span<Value> Saved() noexcept {
    return std::span(values_).first(values_.size() - kSuspensionReferences);
  }
  [[nodiscard]] Value& Reference(SuspensionReference slot) noexcept {
    return std::span(values_).last<kSuspensionReferences>()[static_cast<std::size_t>(slot)];
  }
  Isolate* isolate_;
  SuspensionPoint point_;
  std::vector<Value> values_;
  NativeFunctionRoot version_;
  SuspendedFrameRegistration registration_;
};

namespace {

bool HasScalarAwaitStackBudget(std::uintptr_t stack_limit) {
  return std::bit_cast<std::uintptr_t>(&stack_limit) > stack_limit;
}

class ScalarAwaitReturn final {
 public:
  ScalarAwaitReturn(Isolate& isolate,
                    SuspensionPoint point,
                    std::uint32_t function,
                    std::array<Value, 2> references,
                    Value value,
                    std::uintptr_t stack_limit)
      : isolate_(&isolate),
        point_(point),
        function_(function),
        references_(references),
        value_(value),
        stack_limit_(stack_limit),
        roots_(isolate.heap(), references_.data(), references_.size(), std::nullopt),
        registration_(isolate.scheduler(), sizeof(ScalarAwaitReturn)) {}

  void Resume() {
    if (HasScalarAwaitStackBudget(stack_limit_)) {
      std::ignore = Heap::GetFuture(*references_[1].AsObject())->Complete(value_);
      return;
    }
    // 栈预算不足时由真实恢复入口建立原来的失败位置和诊断。
    const auto frame = std::make_shared<NativeSuspendedFrame>(*isolate_, point_, 0, references_[0],
                                                              function_, references_[1]);
    frame->Resume({.state = FutureState::Succeeded, .value = value_, .diagnostic = {}});
  }

 private:
  Isolate* isolate_;
  SuspensionPoint point_;
  std::uint32_t function_;
  std::array<Value, 2> references_;
  Value value_;
  std::uintptr_t stack_limit_;
  RootRange roots_;
  SuspendedFrameRegistration registration_;
};

class FoldedAsyncFrame final {
 public:
  FoldedAsyncFrame(NativeExecution& execution,
                   const NativeFoldedAsyncPlan& plan,
                   Value output,
                   std::size_t next_step)
      : isolate_(&execution.isolate()),
        plan_(&plan),
        references_{execution.instance().state().front(), output},
        step_(next_step),
        roots_(isolate_->heap(), references_.data(), references_.size(), std::nullopt),
        registration_(isolate_->scheduler(), sizeof(FoldedAsyncFrame)) {}

  void Start() {
    ++owners_;
    const std::unique_ptr<FoldedAsyncFrame, ReleaseStep> startup(this);
    Enqueue(step_ == 0 ? plan_->initial : plan_->steps.values()[step_ - 1].queued);
  }

 private:
  struct ReleaseStep final {
    void operator()(FoldedAsyncFrame* frame) const noexcept {
      if (--frame->owners_ == 0) {
        std::destroy_at(frame);
      }
    }
  };

  void Enqueue(NativeFoldedQueueEffect queued) {
    auto& scheduler = isolate_->scheduler();
    for (std::uint32_t count = 0; count < queued.microtasks; ++count) {
      ++owners_;
      scheduler.PostMicrotaskOnOwner(
          [frame = std::unique_ptr<FoldedAsyncFrame, ReleaseStep>(this)] { frame->Advance(); });
    }
    if (queued.checkpoints != 0) {
      scheduler.PostObservedErrorCheckpoints(queued.checkpoints);
    }
  }

  void Advance() {
    const auto steps = plan_->steps.values();
    if (step_ == steps.size()) {
      return;
    }
    auto& scheduler = isolate_->scheduler();
    const auto& control = isolate_->native_control().state();
    const auto limit = CurrentNativeStackLimit(control);
    ExecutionStatus stack_status = ExecutionStatus::StackOverflow;
    if (!limit) {
      stack_status = limit.error();
    } else if (HasScalarAwaitStackBudget(*limit)) {
      stack_status = ExecutionStatus::Returned;
    }
    const auto* requests = control.requests;
    while (true) {
      const auto& step = steps[step_++];
      const auto final_step = step_ == steps.size();
      if (step.trace.size != 0 &&
          (requests->load(std::memory_order_relaxed) != 0 ||
           stack_status != ExecutionStatus::Returned) &&
          ObserveStep(stack_status, step.trace.values()) != ExecutionStatus::Returned) {
        step_ = steps.size();
        return;
      }
      if (final_step) {
        std::ignore = future().CompleteIntegerOnOwner(plan_->value);
        if (step.queued.checkpoints != 0) {
          scheduler.PostObservedErrorCheckpoints(step.queued.checkpoints);
        }
        return;
      }
      if (step.queued.microtasks != 1 || step.queued.checkpoints != 0 ||
          !scheduler.CanContinueMicrotask()) {
        Enqueue(step.queued);
        return;
      }
    }
  }

  [[clang::noinline]] ExecutionStatus ObserveStep(ExecutionStatus stack_status,
                                                  std::span<const TracePosition> trace) {
    auto instance = NativeInstance::Borrow(*references_[0].AsObject());
    NativeExecution execution(instance);
    auto& output = future();
    const ExecutionContextScope context(isolate_->scheduler(), output.creation_context());
    const bool stack_available = stack_status == ExecutionStatus::Returned;
    std::array<NativeTraceFrame, kNativeFoldedAsyncTraceCapacity> frames;
    const NativeTraceScope scope(execution, frames, stack_available ? trace.first(1) : trace);
    const auto status = stack_available ? isolate_->native_control().ProcessSafepoint(&execution)
                                        : execution.HandleFailure(stack_status);
    if (status != ExecutionStatus::Returned) {
      PublishResumeFailure(execution, output, status);
    }
    return status == ExecutionStatus::Returned && output.IsRunClosed()
               ? ExecutionStatus::ExecutionStopped
               : status;
  }

  [[nodiscard]] Future& future() const noexcept {
    return *Heap::GetFuture(*references_[1].AsObject());
  }

  Isolate* isolate_;
  const NativeFoldedAsyncPlan* plan_;
  std::array<Value, 2> references_;
  std::size_t step_ = 0;
  std::size_t owners_ = 0;
  RootRange roots_;
  SuspendedFrameRegistration registration_;
};

std::expected<Value, ExecutionStatus> Suspend(NativeExecution& execution,
                                              std::uint32_t function,
                                              SuspensionPoint point,
                                              Value source,
                                              std::span<const NativeValue> saved,
                                              std::size_t capacity) {
  auto& isolate = execution.isolate();
  const auto allocated = AllocateSuspensionResult(execution, function);
  if (!allocated) {
    return allocated;
  }
  const auto output = *allocated;
  const RootRange root(isolate.heap(), &output, 1, std::nullopt);
  auto suspended = std::make_shared<NativeSuspendedFrame>(
      isolate, point, capacity, execution.instance().state().front(), function, output);
  suspended->Start(point.instruction, source, saved);
  return output;
}

}  // namespace

std::expected<Value, ExecutionStatus> ExecuteNativeDynamicAsync(NativeExecution& execution,
                                                                std::span<const Value> arguments) {
  const auto selector = arguments[3];
  if (!selector.IsInteger() || selector.AsInteger() < 0 ||
      selector.AsInteger() >= static_cast<std::int64_t>(AsyncOperation::Count)) {
    return std::unexpected(ExecutionStatus::TypeError);
  }
  const auto operation = static_cast<AsyncOperation>(selector.AsInteger());
  const auto diagnostic = CompletionDiagnostic(execution, operation, arguments);
  const auto& instance = execution.instance();
  return ExecuteDynamicAsyncOperation(
      execution.isolate(), DescribeFutureCall(execution, operation, arguments),
      instance.layouts().types, NativeFutureCallbacks(instance), diagnostic);
}

extern "C" std::uint8_t vela_native_v1_new_future(NativeExecution* execution,
                                                  const NativeValue* payload,
                                                  std::uint8_t error,
                                                  NativeValue* result) {
  const auto value = DecodeNativeValue(*payload);
  auto& isolate = execution->isolate();
  return StoreNativeResult(
      result, error != 0 ? AllocateFutureError(
                               isolate, value,
                               execution->Diagnostic(ExecutionStatus::Thrown,
                                                     ErrorMessage(value, isolate.error_layout())))
                         : AllocateFutureValue(isolate, value));
}

extern "C" std::uint8_t vela_native_v1_sleep(NativeExecution* execution,
                                             std::int64_t milliseconds,
                                             NativeValue* result) {
  return StoreNativeResult(result, AllocateSleepFuture(execution->isolate(), milliseconds));
}

[[clang::noinline]] static std::uint8_t ReturnAsyncValue(NativeExecution& execution,
                                                        const TypeConstraint& type,
                                                        const NativeValue& payload,
                                                        NativeValue* result) {
  const auto value = DecodeNativeValue(payload);
  auto* nested = AsFuture(value);
  const auto future = nested != nullptr ? std::expected<Value, ExecutionStatus>(value)
                                        : AllocateFutureValue(execution.isolate(), value);
  return StoreNativeResult(result, future ? BindValueType(*future, type) : future);
}

extern "C" std::uint8_t vela_native_v1_async_return(NativeExecution* execution,
                                                    std::uint32_t function,
                                                    const NativeValue* payload,
                                                    NativeValue* result) {
  const auto& type = AsyncResultType(*execution, function);
  if (payload->kind != NativeValueKind::Integer || type.signature == nullptr ||
      type.kind != ValueKind::Object || type.object_kind != ObjectKind::Future) [[unlikely]] {
    return ReturnAsyncValue(*execution, type, *payload, result);
  }
  auto* object = execution->isolate().heap().AllocateIntegerFuture(
      std::bit_cast<std::int64_t>(payload->payload), type.signature);
  if (object == nullptr) [[unlikely]] {
    return ToNativeStatus(ExecutionStatus::OutOfMemory);
  }
  *result = EncodeNativeValue(Value::Object(object));
  return ToNativeStatus(ExecutionStatus::Returned);
}

extern "C" std::uint8_t vela_native_v1_async_call(NativeExecution* execution,
                                                  std::uint32_t operation,
                                                  const NativeValue* arguments,
                                                  NativeValue* result) {
  const auto state = static_cast<AsyncOperation>(operation);
  std::array<Value, kMaximumAsyncArity> storage;
  const auto decoded = std::span(storage).first(AsyncArity(state));
  const auto input = std::span(arguments, decoded.size());
  for (std::size_t index = 0; index < decoded.size(); ++index) {
    decoded[index] = DecodeNativeValue(input[index]);
  }
  const auto diagnostic = CompletionDiagnostic(*execution, state, decoded);
  if (IsAsyncStateOperation(state)) {
    return StoreNativeResult(result,
                             ExecuteAsyncState(state, decoded, execution->isolate(), diagnostic));
  }
  const auto& instance = execution->instance();
  const auto& layouts = instance.layouts();
  auto call = DescribeFutureCall(*execution, state, decoded);
  if (state == AsyncOperation::Then || state == AsyncOperation::CatchError ||
      state == AsyncOperation::Timeout) {
    call.runtime_type = layouts.types[static_cast<std::size_t>(decoded.back().AsInteger())];
  }
  if (state == AsyncOperation::Wait) {
    const auto index = decoded.back().AsInteger();
    if (index >= 0) {
      call.wait_layout = layouts.arrays[static_cast<std::size_t>(index)];
    }
  }
  return StoreNativeResult(result, ExecuteFutureOperation(execution->isolate(), std::move(call),
                                                          NativeFutureCallbacks(instance)));
}

extern "C" std::uint8_t vela_native_v1_async_error(NativeExecution* execution,
                                                   std::uint32_t function,
                                                   NativeValue* result) {
  const auto future = AllocateFutureError(execution->isolate(), execution->ExceptionPayload(),
                                          execution->ExceptionDiagnostic());
  if (!future) {
    execution->AbortWithOutOfMemory();
    return ToNativeStatus(ExecutionStatus::OutOfMemory);
  }
  const auto bound = BindResult(*execution, function, *future);
  if (!bound) {
    return ToNativeStatus(bound.error());
  }
  std::ignore = execution->TakeException();
  return StoreNativeResult(result, bound);
}

extern "C" std::uint8_t vela_native_v1_suspend(NativeExecution* execution,
                                               std::uint32_t function,
                                               NativeResumeEntry entry,
                                               std::uint32_t instruction,
                                               const NativeValue* source,
                                               const NativeValue* saved,
                                               std::uint64_t count,
                                               std::uint64_t capacity,
                                               NativeValue* result) {
  return StoreNativeResult(
      result, Suspend(*execution, function, {.entry = entry, .instruction = instruction},
                      DecodeNativeValue(*source), std::span(saved, count), capacity));
}

extern "C" std::uint8_t vela_native_v1_scalar_await_return(NativeExecution* execution,
                                                           std::uint32_t function,
                                                           NativeResumeEntry entry,
                                                           std::uint32_t instruction,
                                                           const NativeValue* source,
                                                           NativeValue* result) {
  auto& isolate = execution->isolate();
  const auto allocated = AllocateSuspensionResult(*execution, function);
  if (!allocated) {
    return ToNativeStatus(allocated.error());
  }
  const auto output = *allocated;
  auto frame = std::make_unique<ScalarAwaitReturn>(
      isolate, SuspensionPoint{.entry = entry, .instruction = instruction}, function,
      std::array{execution->instance().state().front(), output}, DecodeNativeValue(*source),
      execution->stack_limit());
  // 标量尾 await 仍经过一个相同的微任务边界；队列独占续延并持有其两个精确根。
  isolate.scheduler().PostMicrotask([frame = std::move(frame)] { frame->Resume(); });
  return StoreNativeResult(result, output);
}

std::expected<Value, ExecutionStatus> MaterializeFoldedAsync(NativeExecution& execution,
                                                             const NativeFoldedAsyncPlan& plan,
                                                             std::size_t next_step) {
  auto& isolate = execution.isolate();
  const auto* signature = AsyncResultType(execution, plan.function).signature;
  auto* object =
      isolate.heap().AllocateIntegerFuture(std::nullopt, signature, sizeof(FoldedAsyncFrame));
  if (object == nullptr) {
    const auto trace = plan.steps.values().back().trace.values();
    return std::unexpected(execution.HandleLeafFailure(trace.front(), ExecutionStatus::OutOfMemory,
                                                        {}));
  }
  const auto output = Value::Object(object);
  auto* state = Heap::GetFuture(*object);
  // 队列销毁激活；激活持有结果对象和镜像根，根覆盖尾部存储的借用期。
  auto* frame =
      std::construct_at(StorageAfter<FoldedAsyncFrame>(*state), execution, plan, output, next_step);
  frame->Start();
  return output;
}

std::expected<Value, ExecutionStatus> internal::FinishNativeFuture(NativeExecution& execution,
                                                                   Value value,
                                                                   Future& future) {
  auto& isolate = execution.isolate();
  const RootRange root(isolate.heap(), &value, 1, std::nullopt);
  future.MarkObserved();
  if (isolate.scheduler().PumpUntil(future) == FuturePumpResult::Idle) {
    return std::unexpected(ExecutionStatus::AsyncIdle);
  }
  if (const auto completed = future.succeeded_value()) {
    return *completed;
  }
  return std::unexpected(execution.RestoreFutureError(future.result()));
}

extern "C" std::uint8_t vela_native_v1_folded_async(NativeExecution* execution,
                                                    const NativeFoldedAsyncPlan* plan,
                                                    HeapObject** result) {
  const auto pending = MaterializeFoldedAsync(*execution, *plan, 0);
  if (!pending) {
    return ToNativeStatus(pending.error());
  }
  *result = pending->AsObject();
  return ToNativeStatus(ExecutionStatus::Returned);
}

extern "C" void vela_native_v1_resuspend(NativeResumeState* state,
                                         std::uint32_t instruction,
                                         const NativeValue* source,
                                         const NativeValue* saved,
                                         std::uint64_t count) {
  state->frame->Suspend(instruction, DecodeNativeValue(*source), std::span(saved, count));
}

extern "C" std::uint8_t vela_native_v1_resume_return(NativeExecution* execution,
                                                     NativeResumeState* state,
                                                     std::uint32_t function,
                                                     const NativeValue* payload) {
  const auto value = DecodeNativeValue(*payload);
  auto& result = state->frame->result();
  auto* nested = AsFuture(value);
  // 直接返回 Future 时仍验证绑定，并保留语言规定的 adoption 边界。
  if (nested != nullptr) {
    const auto bound = BindResult(*execution, function, value);
    if (!bound) {
      return ToNativeStatus(bound.error());
    }
    CompleteFuture(execution->isolate(), result, *nested);
  } else {
    std::ignore = result.Complete(value);
  }
  return ToNativeStatus(ExecutionStatus::Returned);
}

extern "C" std::uint8_t vela_native_v1_resume_outcome(NativeExecution* execution,
                                                      NativeResumeState* state,
                                                      NativeValue* result) {
  const auto& completion = *state->completion;
  state->frame->ReleaseSaved();
  return completion.state == FutureState::Succeeded
             ? StoreNativeResult(result, completion.value)
             : ToNativeStatus(execution->RestoreFutureError(completion));
}

}  // namespace vela::runtime
