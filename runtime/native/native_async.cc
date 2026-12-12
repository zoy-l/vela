#include "runtime/native/native_async.h"
#include <algorithm>
#include <array>
#include <atomic>
#include <bit>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <expected>
#include <memory>
#include <optional>
#include <span>
#include <tuple>
#include <utility>
#include <variant>
#include <vector>

#include "base/async_operation.h"
#include "base/callable.h"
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
#include "runtime/native/native_call.h"
#include "runtime/native/native_control.h"
#include "runtime/native/native_image.h"
#include "runtime/native/native_instance.h"
#include "runtime/native/native_program_state.h"
#include "runtime/native/native_stack.h"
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

struct AwaitSource final {
  Value value;
  Future* future = nullptr;
};

Value NullableObject(HeapObject* object) noexcept {
  return object == nullptr ? Value::Null() : Value::Object(object);
}

AwaitSource DecodeAwaitSource(const NativeValue& source) {
  const auto value = DecodeNativeValue(source);
  return {.value = value, .future = AsFuture(value)};
}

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
        .failure = completion.state == FutureState::Failed ? &completion : nullptr,
        .frame = this,
        .instruction = point_.instruction,
        .output = &result(),
        .value = completion.value,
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

  void Suspend(std::uint32_t instruction, AwaitSource source, std::span<const NativeValue> saved) {
    Save(instruction, source.value, saved);
    // 别名共享持有激活及其固定 vector，排队的 RootRange 始终指向同一存储。
    // 激活只保存 Future 的托管指针，不能反向持有强 Future 句柄形成 C++ 所有权环。
    std::shared_ptr<std::vector<Value>> references(shared_from_this(), &values_);
    if (!retained_) {
      result().KeepAlive(references);
      retained_ = true;
    }
    // references 已覆盖回调执行期，回调借用激活，无需重复持有同一个控制块。
    auto resume = [this](const FutureResult& completion) { Resume(completion); };
    if (const auto* future = source.future; future != nullptr) {
      // 当前激活和排队监听器覆盖源对象的借用期，无需额外创建宿主根句柄。
      future->ObserveResult(resume, std::move(references));
    } else {
      RootFutureValue(*isolate_, source.value).ObserveResult(resume, std::move(references));
    }
  }

  void SuspendUntilTimer(std::span<const NativeValue> saved) {
    Save(point_.instruction, Value::Null(), saved);
    timer_roots_.Attach(isolate_->heap(), values_.data(), values_.size());
    auto& scheduler = isolate_->scheduler();
    // 定时事件将保根激活的所有权交给负责恢复 await 的微任务。
    std::ignore = scheduler.After({}, [frame = shared_from_this()] mutable {
      auto& owner = frame->isolate_->scheduler();
      owner.PostMicrotaskOnOwner([frame = std::move(frame)] { frame->ResumeAfterTimer(); });
    });
  }

  void ResumeSavedTimer(std::span<const NativeValue> saved) {
    Save(point_.instruction, Value::Null(), saved);
    ResumeAfterTimer();
  }

  void ReleaseSaved() {
    std::ranges::fill(Saved(), Value::Null());
    Reference(SuspensionReference::Source) = Value::Null();
  }

  [[nodiscard]] Future& result() {
    return *Heap::GetFuture(*Reference(SuspensionReference::Output).AsObject());
  }

 private:
  void ResumeAfterTimer() {
    const FutureResult completion{
        .state = FutureState::Succeeded,
        .value = Value::Null(),
        .diagnostic = {},
    };
    Resume(completion);
    timer_roots_.Detach();
  }

  void Save(std::uint32_t instruction, Value source, std::span<const NativeValue> saved) {
    point_.instruction = instruction;
    version_.SetSuspended(instruction);
    const auto destination = Saved();
    for (std::size_t index = 0; index < saved.size(); ++index) {
      destination[index] = DecodeNativeValue(saved[index]);
    }
    Reference(SuspensionReference::Source) = source;
  }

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
  RootRange timer_roots_{std::nullopt};
  bool retained_ = false;
};

namespace {

class ScalarAwaitReturn final {
 public:
  ScalarAwaitReturn(Isolate& isolate,
                    SuspensionPoint point,
                    std::uint32_t function,
                    std::array<Value, 2> references,
                    Value value)
      : isolate_(&isolate),
        point_(point),
        function_(function),
        references_(references),
        value_(value),
        roots_(isolate.heap(), references_.data(), references_.size(), std::nullopt),
        registration_(isolate.scheduler(), sizeof(ScalarAwaitReturn)) {}

  void Resume() {
    const auto limit = CurrentNativeStackLimit(isolate_->native_control().state());
    if (limit && HasNativeStackBudget(*limit)) {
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
  RootRange roots_;
  SuspendedFrameRegistration registration_;
};

enum class FoldedAsyncStep : std::uint8_t { Continuation, TimerCallback, WaitWorker, TimerResult };

ExecutionStatus FoldedStackStatus(const NativeControlState& control) {
  const auto limit = CurrentNativeStackLimit(control);
  if (!limit) {
    return limit.error();
  }
  return HasNativeStackBudget(*limit) ? ExecutionStatus::Returned : ExecutionStatus::StackOverflow;
}

bool HasPendingFoldedObservation(const NativeControlState& control) {
  return control.requests->Load(std::memory_order_relaxed) != 0 ||
         FoldedStackStatus(control) != ExecutionStatus::Returned;
}

class FoldedTraceScope final {
 public:
  FoldedTraceScope(NativeExecution& execution,
                   ExecutionStatus stack_status,
                   std::span<const TracePosition> trace)
      : scope_(execution,
               frames_,
               stack_status == ExecutionStatus::Returned ? trace.first(1) : trace) {}

 private:
  std::array<NativeTraceFrame, kNativeFoldedAsyncTraceCapacity> frames_;
  NativeTraceScope scope_;
};

ExecutionStatus ProcessFoldedSafepoint(NativeExecution& execution, ExecutionStatus stack_status) {
  return stack_status == ExecutionStatus::Returned
             ? execution.isolate().native_control().ProcessSafepoint(&execution)
             : execution.HandleFailure(stack_status);
}

class IntegerFieldSleep final {
 public:
  IntegerFieldSleep(NativeExecution& execution,
                    NativeResumeEntry resume,
                    TracePosition position,
                    HeapObject& capture,
                    HeapObject& output)
      : isolate_(&execution.isolate()),
        resume_(resume),
        position_(position),
        references_{
            execution.instance().state().front(),
            Value::Object(&capture),
            Value::Object(&output),
        },
        roots_(isolate_->heap(), references_.data(), references_.size(), std::nullopt),
        registration_(isolate_->scheduler(), sizeof(IntegerFieldSleep)) {}

  void Start(HeapObject& output) {
    auto& scheduler = isolate_->scheduler();
    if (scheduler.IsUnscoped()) {
      scheduler.PostManagedImmediateTimer(output, &Fire, &Discard);
    } else {
      std::ignore =
          scheduler.After({}, [frame = Owner(this)] mutable { EnqueueResume(std::move(frame)); });
    }
  }

 private:
  struct Release final {
    void operator()(IntegerFieldSleep* frame) const noexcept { std::destroy_at(frame); }
  };
  using Owner = std::unique_ptr<IntegerFieldSleep, Release>;

  static IntegerFieldSleep& From(HeapObject& output) {
    return *StorageAfter<IntegerFieldSleep>(*Heap::GetFuture(output));
  }

  static void Discard(HeapObject& output) noexcept { std::destroy_at(&From(output)); }
  static void Fire(HeapObject& output) { EnqueueResume(Owner(&From(output))); }

  static void EnqueueResume(Owner frame) {
    auto& scheduler = frame->isolate_->scheduler();
    scheduler.PostMicrotaskOnOwner([frame = std::move(frame)] { frame->Resume(); });
  }

  void Resume() const {
    const auto& control = isolate_->native_control().state();
    if (HasPendingFoldedObservation(control)) [[unlikely]] {
      ResumeObserved();
      return;
    }
    // 恢复时才读取捕获字段，期间触发的事件可以更新该值。
    const auto value = Heap::LoadField(*references_[1].AsObject(), 0);
    std::ignore = Heap::GetFuture(*references_[2].AsObject())->Complete(value);
  }

  [[clang::noinline]] void ResumeObserved() const {
    NativeSuspendedFrame frame(*isolate_, {.entry = resume_, .instruction = position_.instruction},
                               1, references_[0], position_.function, references_[2]);
    const auto saved = EncodeNativeValue(references_[1]);
    frame.ResumeSavedTimer(std::span(&saved, 1));
  }

  Isolate* isolate_;
  NativeResumeEntry resume_;
  TracePosition position_;
  std::array<Value, 3> references_;
  RootRange roots_;
  SuspendedFrameRegistration registration_;
};

class FoldedAsyncFrame final {
 public:
  FoldedAsyncFrame(NativeExecution& execution,
                   const NativeFoldedAsyncPlan& plan,
                   Value output,
                   const NativeFoldedTimerAsyncPlan* timer)
      : isolate_(&execution.isolate()),
        plan_(&plan),
        timer_(timer),
        references_{execution.instance().state().front(), output},
        roots_(isolate_->heap(), references_.data(), references_.size(), std::nullopt),
        registration_(isolate_->scheduler(), sizeof(FoldedAsyncFrame)) {}

  void Start() {
    ++owners_;
    const std::unique_ptr<FoldedAsyncFrame, ReleaseStep> startup(this);
    if (timer_ != nullptr) {
      ++owners_;
      std::ignore = isolate_->scheduler().After(
          std::chrono::milliseconds::zero(),
          [frame = std::unique_ptr<FoldedAsyncFrame, ReleaseStep>(this)] { frame->Advance(); });
    } else {
      Enqueue(plan_->initial);
    }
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
    scheduler.PostObservedErrorCheckpoints(queued.checkpoints);
  }

  void Advance() {
    if (stopped_) {
      return;
    }
    const auto steps = plan_->steps.values();
    auto& scheduler = isolate_->scheduler();
    const auto& control = isolate_->native_control().state();
    const auto stack_status = FoldedStackStatus(control);
    const auto& requests = *control.requests;
    while (true) {
      const bool timer_callback = timer_ != nullptr && step_ == 0;
      const auto& step = steps[step_++];
      const auto final_step = step_ == steps.size();
      if (step.trace.size != 0 &&
          (stack_status != ExecutionStatus::Returned || (final_step && failure_) ||
           (timer_ == nullptr && requests.Load(std::memory_order_relaxed) != 0)) &&
          ObserveStep(stack_status, step.trace.values(), CurrentStep()) !=
              ExecutionStatus::Returned) {
        stopped_ = true;
        return;
      }
      if (final_step) {
        Finish(step.queued, requests);
        return;
      }
      if (timer_callback || step.queued.microtasks != 1 || step.queued.checkpoints != 0 ||
          !scheduler.CanContinueMicrotask()) {
        Enqueue(step.queued);
        return;
      }
    }
  }

  [[nodiscard]] FoldedAsyncStep CurrentStep() const {
    if (timer_ == nullptr) {
      return FoldedAsyncStep::Continuation;
    }
    if (step_ == 1) {
      return FoldedAsyncStep::TimerCallback;
    }
    return step_ == plan_->steps.size ? FoldedAsyncStep::TimerResult : FoldedAsyncStep::WaitWorker;
  }

  void Finish(NativeFoldedQueueEffect queued, const NativeSafepointRequests& requests) {
    if (timer_ != nullptr) {
      for (const auto& position : timer_->result_safepoints.values()) {
        if (requests.Load(std::memory_order_relaxed) != 0 &&
            ObserveStep(ExecutionStatus::Returned, std::span(&position, 1),
                        FoldedAsyncStep::TimerResult) != ExecutionStatus::Returned) {
          return;
        }
      }
    }
    std::ignore = future().Complete(Value::Integer(plan_->value));
    isolate_->scheduler().PostObservedErrorCheckpoints(queued.checkpoints);
  }

  [[clang::noinline]] ExecutionStatus ObserveStep(ExecutionStatus stack_status,
                                                  std::span<const TracePosition> trace,
                                                  FoldedAsyncStep kind) {
    auto instance = NativeInstance::Borrow(*references_[0].AsObject());
    NativeExecution execution(instance);
    auto& output = future();
    const ExecutionContextScope context(isolate_->scheduler(), output.creation_context());
    const FoldedTraceScope scope(execution, stack_status, trace);
    const auto status = stack_status == ExecutionStatus::Returned &&
                                kind == FoldedAsyncStep::TimerResult && failure_
                            ? execution.RestoreFutureError(failure_->result())
                            : ProcessFoldedSafepoint(execution, stack_status);
    if (kind == FoldedAsyncStep::TimerCallback && status != ExecutionStatus::Returned) {
      if (timer_->purpose == NativeFoldedTimerPurpose::Timeout) {
        // 替换回调的失败先进入 Future，再由转发任务和 await 恢复传递。
        failure_ =
            std::make_unique<Future>(Future::PendingInternal(isolate_->scheduler()).Retained());
        failure_->AttachHeap(isolate_->heap());
        CompleteFutureError(*isolate_, *failure_, execution.ExceptionPayload(),
                            execution.FailureDiagnostic(status));
        failure_->MarkObserved();
        return ExecutionStatus::Returned;
      }
      // Timer.after 的回调失败独立报告；未被完成的生产者不会唤醒等待任务。
      Future failure(&isolate_->scheduler());
      failure.AttachHeap(isolate_->heap());
      CompleteFutureError(*isolate_, failure, execution.ExceptionPayload(),
                          execution.FailureDiagnostic(status));
      return status;
    }
    if (status == ExecutionStatus::Returned && output.IsRunClosed()) {
      return ExecutionStatus::ExecutionStopped;
    }
    if (kind == FoldedAsyncStep::WaitWorker && status != ExecutionStatus::Returned &&
        status != ExecutionStatus::ExecutionStopped) {
      // Future.wait 记录首个失败，处理其余输入后才唤醒最终 await。
      if (!failure_) {
        failure_ =
            std::make_unique<Future>(Future::PendingInternal(isolate_->scheduler()).Retained());
        failure_->AttachHeap(isolate_->heap());
        failure_->MarkObserved();
        CompleteFutureError(*isolate_, *failure_, execution.ExceptionPayload(),
                            execution.FailureDiagnostic(status));
      }
      return ExecutionStatus::Returned;
    }
    if (status != ExecutionStatus::Returned) {
      PublishResumeFailure(execution, output, status);
    }
    return status;
  }

  [[nodiscard]] Future& future() const noexcept {
    return *Heap::GetFuture(*references_[1].AsObject());
  }

  Isolate* isolate_;
  const NativeFoldedAsyncPlan* plan_;
  const NativeFoldedTimerAsyncPlan* timer_;
  std::array<Value, 2> references_;
  std::size_t step_ = 0;
  std::size_t owners_ = 0;
  bool stopped_ = false;
  std::unique_ptr<Future> failure_;
  RootRange roots_;
  SuspendedFrameRegistration registration_;
};

std::expected<Value, ExecutionStatus> Suspend(NativeExecution& execution,
                                              std::uint32_t function,
                                              SuspensionPoint point,
                                              AwaitSource source,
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
  suspended->Suspend(point.instruction, source, saved);
  return output;
}

HeapObject* AllocateManagedAwait(NativeExecution& execution,
                                 FutureScheduler& scheduler,
                                 const TypeSignature& signature,
                                 std::span<const NativeValue> saved,
                                 ManagedFutureAwait::ManagedContinuation continuation) {
  auto& heap = execution.isolate().heap();
  return heap.AllocateManagedFutureFrame(
      scheduler, signature, ManagedFutureAwait::Bytes(saved.size()),
      [&](HeapObject& anchor, ManagedFutureAwait& storage) {
        if (auto* awaited = std::get_if<ManagedFutureAwait::ManagedAwaitSource>(&continuation)) {
          const std::span destination(StorageAfter<Value>(storage), saved.size());
          for (std::size_t index = 0; index < saved.size(); ++index) {
            std::construct_at(&destination[index], DecodeNativeValue(saved[index]));
          }
          awaited->saved = destination;
        }
        std::construct_at(&storage, ManagedFutureAwait{
                                        .output = &anchor,
                                        .program = execution.instance().state().front().AsObject(),
                                        .continuation = continuation,
                                    });
      });
}

bool IsIntegerPayload(const TypeConstraint& type) noexcept {
  return type.kind == ValueKind::Integer && !type.nullable &&
         type.category == TypeConstraint::Category::Value;
}

std::optional<std::expected<HeapObject*, ExecutionStatus>> TryStartIntegerThen(
    NativeExecution& execution,
    HeapObject* receiver,
    HeapObject* callable,
    const TypeConstraint& output_type) {
  auto& isolate = execution.isolate();
  auto& scheduler = isolate.scheduler();
  const auto& instance = execution.instance();
  if (!scheduler.IsUnscoped() || instance.image().IsReloadable() || receiver == nullptr ||
      callable == nullptr) {
    return std::nullopt;
  }
  auto* source = Heap::GetFuture(*receiver);
  if (source == nullptr || !source->CanObserveManagedAwait(isolate, scheduler)) {
    return std::nullopt;
  }
  const auto* signature = Heap::TypeOf(Value::Object(receiver)).signature;
  if (signature == nullptr || !signature->result || !IsIntegerPayload(*signature->result) ||
      output_type.signature != signature) {
    return std::nullopt;
  }
  // 托管帧保活当前实例及函数值；回调的 typed 入口随该实例的封闭映像存活。
  if (Heap::NativeEnvironment(*callable) != instance.state().front().AsObject()) {
    return std::nullopt;
  }
  const auto& layout = *Heap::ClassOf(*callable);
  const auto mode = layout.callable()->mode;
  if (mode != CallableMode::Plain && mode != CallableMode::Closure) {
    return std::nullopt;
  }
  const auto& target = instance.image().function(Heap::NativeFunctionIndex(*callable));
  const auto hidden = static_cast<std::uint32_t>(mode == CallableMode::Closure);
  if ((target.flags & (kNativeTypedFunction | kNativeAsyncFunction)) != kNativeTypedFunction ||
      target.hidden_parameters != hidden || target.parameter_count != hidden + 1) {
    return std::nullopt;
  }
  const auto& type = *layout.callable_type();
  if (!type.result || !IsIntegerPayload(*type.result) || type.parameters.size() != 1 ||
      !IsIntegerPayload(type.parameters.front().type) || type.parameters.front().optional ||
      type.parameters.front().rest) {
    return std::nullopt;
  }
  auto* output = AllocateManagedAwait(execution, scheduler, *signature, {},
                                      ManagedFutureAwait::IntegerThenCall{
                                          .source = receiver,
                                          .callback = callable,
                                          .target = &target,
                                      });
  if (output == nullptr) [[unlikely]] {
    return std::unexpected(ExecutionStatus::OutOfMemory);
  }
  source->ObserveManagedAwait(*StorageAfter<ManagedFutureAwait>(*Heap::GetFuture(*output)));
  return output;
}

}  // namespace

ManagedFutureAwait::Completion ManagedFutureAwait::CommitFoldedStep(Future& future,
                                                                    FutureScheduler& scheduler,
                                                                    std::uint32_t checkpoints) {
  const auto& folded = std::get<FoldedContinuation>(continuation);
  const auto final = folded.next_step == folded.plan->steps.size;
  if (final) {
    std::ignore = future.CompleteInteger(folded.plan->value);
  } else {
    scheduler.PostManagedMicrotask(*this);
  }
  // 错误观察检查点必须排在结果提交或下一步入队之后。
  scheduler.PostObservedErrorCheckpoints(checkpoints);
  return final ? Completion::Completed : Completion::Rescheduled;
}

ManagedFutureAwait::Completion ManagedFutureAwait::CompleteConstant() {
  auto& future = *Heap::GetFuture(*output);
  if (future.local_isolate_ == nullptr) {
    return Completion::NeedsResume;
  }
  if (auto* call = std::get_if<IntegerThenCall>(&continuation)) {
    return call->phase == IntegerThenCall::Phase::Forward
               ? ForwardIntegerThen(future, future.local_isolate_->scheduler(), *call)
               : Completion::NeedsResume;
  }
  const auto& control = future.local_isolate_->native_control().state();
  if (auto* folded = std::get_if<FoldedContinuation>(&continuation)) {
    auto& scheduler = future.local_isolate_->scheduler();
    const auto steps = folded->plan->steps.values();
    const auto stack_status = FoldedStackStatus(control);
    while (true) {
      const auto& step = steps[folded->next_step];
      if (step.trace.size != 0 && (stack_status != ExecutionStatus::Returned ||
                                   control.requests->Load(std::memory_order_relaxed) != 0)) {
        return Completion::NeedsResume;
      }
      if (++folded->next_step == steps.size() || step.queued.checkpoints != 0 ||
          !scheduler.CanContinueMicrotask()) {
        return CommitFoldedStep(future, scheduler, step.queued.checkpoints);
      }
    }
  }
  const auto& awaited = *awaited_source();
  const auto& plan = *awaited.plan;
  if (plan.completion != NativeAwaitCompletion::ConstantInteger ||
      !awaited.input->succeeded_value()) {
    return Completion::NeedsResume;
  }
  const auto limit = CachedNativeStackLimit(control);
  if (control.requests->Load(std::memory_order_relaxed) != 0 ||
      limit == NativeControlState::kUnknownStackLimit ||
      !HasNativeStackBudget(limit + plan.stack_reservation)) {
    return Completion::NeedsResume;
  }
  std::ignore = future.CompleteInteger(plan.integer);
  return Completion::Completed;
}

ManagedFutureAwait::Completion ManagedFutureAwait::ForwardIntegerThen(Future& future,
                                                                      FutureScheduler& scheduler,
                                                                      IntegerThenCall& call) {
  if (--call.remaining == 0) {
    if (call.phase == IntegerThenCall::Phase::Propagate) {
      std::ignore = future.Settle(Heap::GetFuture(*call.source)->result());
    } else {
      std::ignore = future.CompleteInteger(call.value);
    }
    return Completion::Completed;
  }
  if (call.phase == IntegerThenCall::Phase::Forward) {
    call.phase = IntegerThenCall::Phase::Invoke;
  }
  scheduler.PostManagedMicrotask(*this);
  return Completion::Rescheduled;
}

ManagedFutureAwait::Completion ManagedFutureAwait::RunIntegerThen(NativeExecution& execution,
                                                                  Future& future,
                                                                  IntegerThenCall& call) {
  using Phase = IntegerThenCall::Phase;
  auto& isolate = execution.isolate();
  auto& scheduler = isolate.scheduler();
  if (call.phase == Phase::Input) {
    const auto input = Heap::GetFuture(*call.source)->succeeded_value();
    if (!input) {
      call.phase = Phase::Propagate;
      return ForwardIntegerThen(future, scheduler, call);
    }
    call.value = input->AsInteger();
    call.phase = Phase::Invoke;
  }
  const auto& target = *call.target;
  while (true) {
    const std::array arguments{
        EncodeNativeValue(Value::Object(call.callback)),
        EncodeNativeValue(Value::Integer(call.value)),
    };
    const auto invoked =
        InvokeNativeTarget(execution, target, std::span(arguments).last(target.parameter_count));
    if (!invoked) {
      auto failure = CaptureNativeFutureCallbackFailure(execution, invoked.error());
      auto& heap = isolate.heap();
      auto* object = heap.AllocateFuture(failure);
      if (object == nullptr) {
        CompleteFutureStatus(isolate, future, ExecutionStatus::OutOfMemory);
        return Completion::Completed;
      }
      call.source = object;
      call.phase = Phase::Propagate;
      heap.WriteBarrier(*output, Value::Object(object));
      failure.MarkObserved();
      break;
    }
    call.phase = Phase::Forward;
    call.value = invoked->AsInteger();
    // 回调可自行排入微任务，须在它返回后再判断下一 FIFO 位置是否可直接消费。
    if ((call.remaining == 1 && future.local_isolate_ == nullptr) || !scheduler.IsUnscoped() ||
        !scheduler.CanContinueMicrotask()) {
      break;
    }
    if (--call.remaining == 0) {
      std::ignore = future.CompleteInteger(call.value);
      return Completion::Completed;
    }
    // 继续通过函数入口执行下次调用，保留原有栈检查、控制轮询和错误位置。
    call.phase = Phase::Invoke;
    execution.ResetInvocation();
  }
  scheduler.PostManagedMicrotask(*this);
  return Completion::Rescheduled;
}

ManagedFutureAwait::Completion ManagedFutureAwait::Resume() {
  auto& future = *Heap::GetFuture(*output);
  auto instance = NativeInstance::BorrowRooted(*program);
  auto* then = std::get_if<IntegerThenCall>(&continuation);
  if (then != nullptr && (then->phase == IntegerThenCall::Phase::Propagate ||
                          then->phase == IntegerThenCall::Phase::Forward)) {
    return ForwardIntegerThen(future, instance.isolate().scheduler(), *then);
  }
  auto execution = NativeExecution::ResumeInScheduler(instance);
  if (then != nullptr) {
    return RunIntegerThen(execution, future, *then);
  }
  if (auto* folded = std::get_if<FoldedContinuation>(&continuation)) {
    const auto& plan = *folded->plan;
    auto& isolate = instance.isolate();
    const auto& step = plan.steps.values()[folded->next_step++];
    if (step.trace.size != 0) {
      const auto stack_status = FoldedStackStatus(isolate.native_control().state());
      const FoldedTraceScope scope(execution, stack_status, step.trace.values());
      if (const auto status = ProcessFoldedSafepoint(execution, stack_status);
          status != ExecutionStatus::Returned) {
        std::ignore = PublishResumeFailure(execution, future, status);
        return Completion::Completed;
      }
      if (future.IsRunClosed()) {
        return Completion::Completed;
      }
    }
    auto& scheduler = isolate.scheduler();
    return CommitFoldedStep(future, scheduler, step.queued.checkpoints);
  }
  const auto& awaited = *awaited_source();
  const auto& plan = *awaited.plan;
  const auto value = awaited.input->succeeded_value();
  NativeResumeState state{
      .saved = awaited.saved.data(),
      .failure = value ? nullptr : &awaited.input->result(),
      .instruction = DecodeNativeTracePosition(plan.position).instruction,
      .output = &future,
      .value = value.value_or(Value::Null()),
  };
  const auto status = static_cast<ExecutionStatus>(plan.resume(&execution, &state));
  if (status != ExecutionStatus::Returned) [[unlikely]] {
    std::ignore = PublishResumeFailure(execution, future, status);
  }
  return Completion::Completed;
}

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

extern "C" std::uint8_t vela_native_v1_bind_future_type(NativeExecution* execution,
                                                        HeapObject* object,
                                                        std::uint64_t type) noexcept {
  const auto& expected = execution->instance().layouts().types.at(type);
  const auto bound = BindValueType(NullableObject(object), expected);
  return ToNativeStatus(bound ? ExecutionStatus::Returned : bound.error());
}

extern "C" HeapObject* vela_native_v1_new_completer(NativeExecution* execution,
                                                    std::uint32_t type) {
  const auto* signature = execution->instance().layouts().types[type].signature;
  return execution->isolate().heap().AllocateCompleter(signature);
}

extern "C" HeapObject* vela_native_v1_completer_future(NativeExecution* execution,
                                                       HeapObject* producer) {
  return execution->isolate().heap().AllocateCompleterView(*producer);
}

extern "C" HeapObject* vela_native_v1_new_cancellation_token(NativeExecution* execution) {
  return execution->isolate().heap().AllocateCancellationToken();
}

extern "C" void vela_native_v1_cancel_token(HeapObject* object) noexcept {
  Heap::GetCancellationToken(*object)->Cancel();
}

extern "C" std::uint8_t vela_native_v1_token_is_cancelled(HeapObject* object) noexcept {
  return static_cast<std::uint8_t>(Heap::GetCancellationToken(*object)->IsCancelled());
}

extern "C" std::uint8_t vela_native_v1_complete_integer(HeapObject* producer, std::int64_t value) {
  const auto status = Heap::GetCompleter(*producer)->CompleteInteger(value);
  return ToNativeStatus(status ? ExecutionStatus::Returned
                               : FutureCompletionStatus(status.error()));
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

[[clang::noinline]] static std::expected<Value, ExecutionStatus> ExecuteNativeFutureCall(
    NativeExecution& execution,
    AsyncOperation operation,
    std::span<const Value> arguments,
    std::optional<std::uint32_t> error_type) {
  const auto& instance = execution.instance();
  const auto& layouts = instance.layouts();
  auto call = DescribeFutureCall(execution, operation, arguments);
  if (error_type) {
    call.runtime_type = layouts.types[*error_type];
  }
  if (operation == AsyncOperation::Wait) {
    const auto index = arguments.back().AsInteger();
    if (index >= 0) {
      call.wait_layout = layouts.arrays[static_cast<std::size_t>(index)];
    }
  }
  return ExecuteFutureOperation(execution.isolate(), std::move(call),
                                NativeFutureCallbacks(instance));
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
  if (state == AsyncOperation::TimerAfter || state == AsyncOperation::TimerPeriodic) {
    const auto delay = decoded.front();
    if (!delay.IsInteger()) {
      return ToNativeStatus(ExecutionStatus::TypeError);
    }
    const auto publication =
        result == nullptr ? TimerHandlePublication::Discard : TimerHandlePublication::Publish;
    const auto timer =
        ScheduleNativeTimer(execution->instance(), state,
                            std::chrono::milliseconds(delay.AsInteger()), decoded[1], publication);
    if (publication == TimerHandlePublication::Discard) {
      return ToNativeStatus(timer ? ExecutionStatus::Returned : timer.error());
    }
    return StoreNativeResult(result, timer);
  }
  const auto diagnostic = CompletionDiagnostic(*execution, state, decoded);
  if (IsAsyncStateOperation(state)) {
    return StoreNativeResult(result,
                             ExecuteAsyncState(state, decoded, execution->isolate(), diagnostic));
  }
  std::optional<std::uint32_t> error_type;
  if (state == AsyncOperation::CatchError || state == AsyncOperation::Timeout) {
    error_type = static_cast<std::uint32_t>(decoded.back().AsInteger());
  }
  return StoreNativeResult(result, ExecuteNativeFutureCall(*execution, state, decoded, error_type));
}

extern "C" std::uint8_t vela_native_v1_future_then(NativeExecution* execution,
                                                   HeapObject* receiver,
                                                   HeapObject* callback,
                                                   HeapObject* on_error,
                                                   std::uint32_t error_type,
                                                   NativeFutureTypeIndex output_type,
                                                   HeapObject** result) {
  const auto& type = execution->instance().layouts().types[static_cast<std::uint32_t>(output_type)];
  if (on_error == nullptr) {
    if (const auto started = TryStartIntegerThen(*execution, receiver, callback, type)) {
      if (!*started) [[unlikely]] {
        return ToNativeStatus(started->error());
      }
      *result = **started;
      return ToNativeStatus(ExecutionStatus::Returned);
    }
  }
  const std::array arguments{
      NullableObject(receiver),
      NullableObject(callback),
      NullableObject(on_error),
  };
  const auto output =
      ExecuteNativeFutureCall(*execution, AsyncOperation::Then, arguments, error_type)
          .and_then([&](Value value) { return BindValueType(value, type); });
  if (!output) [[unlikely]] {
    return ToNativeStatus(output.error());
  }
  *result = output->AsObject();
  return ToNativeStatus(ExecutionStatus::Returned);
}

extern "C" std::uint8_t vela_native_v1_chain_then(NativeExecution* execution,
                                                  HeapObject* receiver,
                                                  HeapObject* callback,
                                                  std::uint32_t error_type,
                                                  NativeFutureTypeIndex output_type,
                                                  HeapObject** result) {
  if (execution->isolate().scheduler().IsUnscoped() &&
      Heap::GetFuture(*receiver)->TryAppendPrivateThen(*callback)) {
    *result = receiver;
    return ToNativeStatus(ExecutionStatus::Returned);
  }
  return vela_native_v1_future_then(execution, receiver, callback, nullptr, error_type, output_type,
                                    result);
}

extern "C" std::uint8_t vela_native_v1_schedule_cancelled_timer(NativeExecution* execution,
                                                                const NativeValue* arguments) {
  const auto input = std::span(arguments, AsyncArity(AsyncOperation::TimerAfter));
  const auto delay = DecodeNativeValue(input.front());
  if (!delay.IsInteger()) {
    return ToNativeStatus(ExecutionStatus::TypeError);
  }
  const auto timer =
      ScheduleNativeTimer(execution->instance(), AsyncOperation::TimerAfter,
                          std::chrono::milliseconds(delay.AsInteger()), DecodeNativeValue(input[1]),
                          TimerHandlePublication::CancelImmediately);
  return ToNativeStatus(timer ? ExecutionStatus::Returned : timer.error());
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
                                               const NativeValue* awaited_value,
                                               const NativeValue* saved_values,
                                               std::uint64_t count,
                                               std::uint64_t capacity,
                                               NativeValue* result) {
  return StoreNativeResult(
      result, Suspend(*execution, function, {.entry = entry, .instruction = instruction},
                      DecodeAwaitSource(*awaited_value), std::span(saved_values, count), capacity));
}

extern "C" std::uint8_t vela_native_v1_suspend_managed(NativeExecution* execution,
                                                       const NativeManagedAwaitPlan* plan,
                                                       HeapObject* source,
                                                       const NativeValue* saved,
                                                       HeapObject** result) {
  auto& isolate = execution->isolate();
  auto& scheduler = isolate.scheduler();
  const auto position = DecodeNativeTracePosition(plan->position);
  Future* future = nullptr;
  if (source != nullptr) {
    future = Heap::GetFuture(*source);
    if (future == nullptr) {
      future = Heap::GetCompleter(*source);
    }
  }
  if (!scheduler.IsUnscoped() || future == nullptr ||
      !future->CanObserveManagedAwait(isolate, scheduler)) [[unlikely]] {
    const SuspensionPoint point{.entry = plan->resume, .instruction = position.instruction};
    const auto input = NullableObject(source);
    const auto output =
        Suspend(*execution, position.function, point, {.value = input, .future = future},
                std::span(saved, plan->saved), plan->saved);
    if (!output) {
      return ToNativeStatus(output.error());
    }
    *result = output->AsObject();
    return ToNativeStatus(ExecutionStatus::Returned);
  }
  const auto* signature = AsyncResultType(*execution, position.function).signature;
  auto* output = AllocateManagedAwait(*execution, scheduler, *signature, {saved, plan->saved},
                                      ManagedFutureAwait::ManagedAwaitSource{
                                          .source = source,
                                          .input = future,
                                          .plan = plan,
                                          .saved = {},
                                      });
  if (output == nullptr) [[unlikely]] {
    return ToNativeStatus(ExecutionStatus::OutOfMemory);
  }
  future->ObserveManagedAwait(*StorageAfter<ManagedFutureAwait>(*Heap::GetFuture(*output)));
  *result = output;
  return ToNativeStatus(ExecutionStatus::Returned);
}

extern "C" std::uint8_t vela_native_v1_suspend_sleep(NativeExecution* execution,
                                                     std::uint32_t function,
                                                     NativeResumeEntry entry,
                                                     std::uint32_t instruction,
                                                     const NativeValue* saved,
                                                     std::uint64_t count,
                                                     NativeValue* result,
                                                     std::uint64_t capacity) {
  auto& isolate = execution->isolate();
  const auto& type = AsyncResultType(*execution, function);
  const auto* signature = type.signature;
  const auto& payload = signature->result;
  // 定时事件拥有续延及其根，整数结果在首次共享之前可留在 Future 对象内。
  const auto output =
      payload && payload->kind == ValueKind::Integer && !payload->nullable
          ? AllocatedValue(isolate.heap().AllocateIntegerFuture(std::nullopt, signature))
          : AllocateSuspensionResult(*execution, function);
  if (!output) {
    return ToNativeStatus(output.error());
  }
  const auto frame = std::make_shared<NativeSuspendedFrame>(
      isolate, SuspensionPoint{.entry = entry, .instruction = instruction}, capacity,
      execution->instance().state().front(), function, *output);
  frame->SuspendUntilTimer(std::span(saved, count));
  return StoreNativeResult(result, *output);
}

extern "C" std::uint8_t vela_native_v1_suspend_sleep_integer_field(NativeExecution* execution,
                                                                   std::uint32_t function,
                                                                   NativeResumeEntry entry,
                                                                   std::uint32_t instruction,
                                                                   HeapObject* capture,
                                                                   NativeValue* result) {
  auto& isolate = execution->isolate();
  const auto* signature = AsyncResultType(*execution, function).signature;
  auto* output =
      isolate.heap().AllocateIntegerFuture(std::nullopt, signature, sizeof(IntegerFieldSleep));
  if (output == nullptr) [[unlikely]] {
    return ToNativeStatus(ExecutionStatus::OutOfMemory);
  }
  auto* frame = std::construct_at(
      StorageAfter<IntegerFieldSleep>(*Heap::GetFuture(*output)), *execution, entry,
      TracePosition{.function = function, .instruction = instruction}, *capture, *output);
  frame->Start(*output);
  return StoreNativeResult(result, Value::Object(output));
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
      std::array{execution->instance().state().front(), output}, DecodeNativeValue(*source));
  // 标量尾 await 仍经过一个相同的微任务边界；队列独占续延并持有其两个精确根。
  isolate.scheduler().PostMicrotask([frame = std::move(frame)] { frame->Resume(); });
  return StoreNativeResult(result, output);
}

static std::uint8_t StartFoldedAsync(NativeExecution& execution,
                                     const NativeFoldedAsyncPlan& plan,
                                     const NativeFoldedTimerAsyncPlan* timer,
                                     HeapObject*& result) {
  auto& isolate = execution.isolate();
  auto& scheduler = isolate.scheduler();
  const auto* signature = AsyncResultType(execution, plan.function).signature;
  const auto steps = plan.steps.values();
  if (timer == nullptr && scheduler.IsUnscoped() && plan.has_linear_microtasks) {
    auto* output = AllocateManagedAwait(execution, scheduler, *signature, {},
                                        ManagedFutureAwait::FoldedContinuation{.plan = &plan});
    if (output == nullptr) {
      return ToNativeStatus(execution.HandleLeafFailure(steps.back().trace.values().front(),
                                                        ExecutionStatus::OutOfMemory, {}));
    }
    scheduler.PostManagedMicrotask(*StorageAfter<ManagedFutureAwait>(*Heap::GetFuture(*output)));
    scheduler.PostObservedErrorCheckpoints(plan.initial.checkpoints);
    result = output;
    return ToNativeStatus(ExecutionStatus::Returned);
  }
  auto* object =
      isolate.heap().AllocateIntegerFuture(std::nullopt, signature, sizeof(FoldedAsyncFrame));
  if (object == nullptr) {
    const auto trace = plan.steps.values().back().trace.values();
    return ToNativeStatus(
        execution.HandleLeafFailure(trace.front(), ExecutionStatus::OutOfMemory, {}));
  }
  const auto output = Value::Object(object);
  auto* state = Heap::GetFuture(*object);
  // 队列销毁激活；激活持有结果对象和镜像根，根覆盖尾部存储的借用期。
  auto* frame =
      std::construct_at(StorageAfter<FoldedAsyncFrame>(*state), execution, plan, output, timer);
  frame->Start();
  result = object;
  return ToNativeStatus(ExecutionStatus::Returned);
}

extern "C" std::uint8_t vela_native_v1_folded_async(NativeExecution* execution,
                                                    const NativeFoldedAsyncPlan* plan,
                                                    HeapObject** result) {
  return StartFoldedAsync(*execution, *plan, nullptr, *result);
}

extern "C" std::uint8_t vela_native_v1_folded_timer_async(NativeExecution* execution,
                                                          const NativeFoldedTimerAsyncPlan* plan,
                                                          HeapObject** result) {
  return StartFoldedAsync(*execution, *plan->schedule, plan, *result);
}

extern "C" void vela_native_v1_resuspend(NativeResumeState* state,
                                         std::uint32_t instruction,
                                         const NativeValue* awaited_value,
                                         const NativeValue* saved_values,
                                         std::uint64_t count) {
  state->frame->Suspend(instruction, DecodeAwaitSource(*awaited_value),
                        std::span(saved_values, count));
}

extern "C" std::uint8_t vela_native_v1_resume_return(NativeExecution* execution,
                                                     NativeResumeState* state,
                                                     std::uint32_t function,
                                                     const NativeValue* payload) {
  const auto value = DecodeNativeValue(*payload);
  auto& result = *state->output;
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
  if (state->frame != nullptr) {
    state->frame->ReleaseSaved();
  }
  return state->failure == nullptr ? StoreNativeResult(result, state->value)
                                   : ToNativeStatus(execution->RestoreFutureError(*state->failure));
}

extern "C" void vela_native_v1_resume_integer(NativeResumeState* state, std::int64_t value) {
  std::ignore = state->output->CompleteInteger(value);
}

}  // namespace vela::runtime
