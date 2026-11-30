#include "compiler/native/async_schedule_optimizer.h"

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <functional>
#include <optional>
#include <span>
#include <utility>
#include <vector>

#include <absl/container/flat_hash_map.h>
#include <llvm/IR/BasicBlock.h>
#include <llvm/IR/Constants.h>
#include <llvm/IR/DerivedTypes.h>
#include <llvm/IR/Function.h>
#include <llvm/IR/GlobalValue.h>
#include <llvm/IR/GlobalVariable.h>
#include <llvm/IR/Module.h>

#include "base/async_operation.h"
#include "base/builtin.h"
#include "base/callable.h"
#include "base/declaration.h"
#include "base/integer_arithmetic.h"
#include "base/layout_description.h"
#include "base/opcode.h"
#include "compiler/frontend/typing/semantic_model.h"
#include "compiler/ir/analysis.h"
#include "compiler/ir/ir.h"
#include "compiler/native/field_access.h"
#include "compiler/native/function_declarations.h"
#include "compiler/native/native_values.h"
#include "runtime/native/native_abi.h"
#include "runtime/native/native_async.h"
#include "runtime/native/native_memory_layout.h"
#include "runtime/native/native_symbols.h"

namespace vela::compiler::native {
namespace {

using Trace = std::vector<runtime::TracePosition>;
constexpr std::size_t kMaximumFoldedInstructions = 4096;
constexpr std::size_t kMaximumFoldedArrayLength = 32;

struct ConstantObject;
struct ConstantFuture;

struct ConstantValue final {
  enum class Kind : std::uint8_t {
    Unknown,
    Null,
    Boolean,
    Integer,
    String,
    Object,
    Array,
    Future,
    Completer,
  };
  Kind kind = Kind::Unknown;
  std::int64_t scalar = 0;
  ConstantObject* object = nullptr;
  ConstantFuture* future = nullptr;
};
using ValueKind = ConstantValue::Kind;

ConstantValue Scalar(ValueKind kind, std::int64_t value = 0) {
  return {.kind = kind, .scalar = value};
}

struct ConstantObject final {
  std::uint32_t type = 0;
  std::vector<ConstantValue> fields;
};

struct ConstantCompletion final {
  ConstantValue value;
  bool failed = false;
};

enum class EvaluationStep : std::uint8_t { Advanced, Returned, Suspended, Unsupported };
using Task = std::function<EvaluationStep()>;
using Observer = std::function<EvaluationStep(const ConstantCompletion&)>;

struct AwaitSite final {
  runtime::TracePosition position;
  ConstantFuture* output;
};

struct ConstantFuture final {
  const layout::Type* payload = nullptr;
  std::optional<ConstantCompletion> completion;
  std::vector<Observer> observers;
  std::optional<AwaitSite> awaiter;
  bool observed = false;
};

struct EvaluationFrame final {
  std::uint32_t function;
  std::size_t position = 0;
  std::vector<ConstantValue> values;
  ConstantCompletion result;
  std::optional<ConstantValue> exception;
  ConstantFuture* output = nullptr;
};

struct ScheduledStep final {
  Trace trace;
  runtime::NativeFoldedQueueEffect queued;
};

struct ScheduledResult final {
  std::vector<ScheduledStep> steps;
  runtime::NativeFoldedQueueEffect initial;
  std::int64_t value;
  bool raised = false;
};

struct ConstantWait final {
  ConstantFuture* output;
  ConstantValue cleanup;
  std::vector<ConstantValue> successes;
  bool failed = false;
};

class AsyncEligibility final {
 public:
  AsyncEligibility(const ir::Program& program, const FieldTargets& fields)
      : program_(&program), fields_(&fields) {}

  [[nodiscard]] bool IsClassWithoutBase(const frontend::TypeDescriptor& type) const {
    if (type.kind != frontend::TypeDescriptor::Kind::Class || type.nullable) {
      return false;
    }
    const auto* found = fields_->FindClass(type);
    return found != nullptr && found->kind == ir::Class::Kind::Instance &&
           found->base_class == DeclarationId{};
  }

  [[nodiscard]] bool HasTypedHandlers(std::uint32_t index, const ir::Function& function) {
    if (function.handlers.empty()) {
      return true;
    }
    const auto [cached, inserted] = typed_handlers_.try_emplace(index);
    if (inserted) {
      cached->second = std::ranges::all_of(function.handlers, [&](const auto& handler) {
        const auto code = std::span(function.instructions).subspan(handler.target);
        if (code.size() < 4 || code[0].opcode != Opcode::Catch ||
            code[1].opcode != Opcode::ExceptionValue || code[2].opcode != Opcode::IsType ||
            code[3].opcode != Opcode::JumpIfFalse ||
            !IsClassWithoutBase(program_->runtime_types[code[2].index])) {
          return false;
        }
        // 仅折叠一个显式类型分支；其余异常必须沿原来的 rethrow 退出。
        return function.instructions[code[3].index].opcode == Opcode::Rethrow;
      });
    }
    return cached->second;
  }

 private:
  const ir::Program* program_;
  const FieldTargets* fields_;
  absl::flat_hash_map<std::uint32_t, bool> typed_handlers_;
};

class AsyncEvaluator final {
 public:
  AsyncEvaluator(const ir::Program& program, AsyncEligibility& eligibility)
      : program_(&program), eligibility_(&eligibility) {}

  std::optional<ScheduledResult> Evaluate(std::uint32_t function) {
    const auto& source = program_->functions[function];
    if (!source.signature || !source.signature->result) {
      return std::nullopt;
    }
    const auto& type = program_->layouts.types[*source.signature->result];
    using Kind = layout::Type::Kind;
    if (type.kind != Kind::Future || type.nullable) {
      return std::nullopt;
    }
    const auto& payload = program_->layouts.signatures[type.index].result;
    if (!payload || payload->kind != Kind::Int || payload->nullable) {
      return std::nullopt;
    }
    const auto result = Call(function, {}, 1);
    if (!result) {
      return std::nullopt;
    }
    auto& output = *result->value.future;
    ScheduledResult schedule{.steps = {}, .initial = QueueEffect(), .value = 0};
    while (!tasks_.empty() && remaining_ > 0 && !output.completion) {
      --remaining_;
      auto run = std::move(tasks_.front());
      tasks_.pop_front();
      const auto before = QueueEffect();
      auto& step = schedule.steps.emplace_back();
      trace_ = &step.trace;
      if (run() == EvaluationStep::Unsupported || trace_overflow_) {
        return std::nullopt;
      }
      const auto after = QueueEffect();
      step.queued = {
          .microtasks = after.microtasks - before.microtasks,
          .checkpoints = after.checkpoints - before.checkpoints,
      };
    }
    if (!tasks_.empty() || !output.completion || output.completion->failed ||
        output.completion->value.kind != ValueKind::Integer || !AllFailuresObserved() ||
        (!schedule.steps.empty() && schedule.steps.back().trace.empty())) {
      return std::nullopt;
    }
    schedule.value = output.completion->value.scalar;
    schedule.raised = raised_;
    return schedule;
  }

  [[nodiscard]] std::size_t maximum_depth() const { return maximum_depth_; }

 private:
  [[nodiscard]] bool AllFailuresObserved() const {
    return std::ranges::all_of(futures_, [](const ConstantFuture& future) {
      return future.completion && (!future.completion->failed || future.observed);
    });
  }

  [[nodiscard]] runtime::NativeFoldedQueueEffect QueueEffect() const {
    return {.microtasks = static_cast<std::uint32_t>(tasks_.size()), .checkpoints = checkpoints_};
  }

  [[nodiscard]] const layout::Array& ArrayLayout(std::uint32_t index) const {
    const auto& layouts = program_->layouts;
    return layouts.arrays[layouts.array_types[index]];
  }

  [[nodiscard]] const layout::Type* FuturePayload(const layout::Type& type) const {
    const auto& payload = program_->layouts.signatures[type.index].result;
    return payload ? &*payload : nullptr;
  }

  [[nodiscard]] static bool IsInteger(const layout::Type* type) {
    return type != nullptr && type->kind == layout::Type::Kind::Int && !type->nullable;
  }

  std::optional<ConstantValue> BindFuture(ConstantValue value, const layout::Type& type) {
    using Kind = layout::Type::Kind;
    if ((type.kind != Kind::Future || value.kind != ValueKind::Future) &&
        (type.kind != Kind::Completer || value.kind != ValueKind::Completer)) {
      return std::nullopt;
    }
    const auto* payload = FuturePayload(type);
    if (payload == nullptr) {
      return std::nullopt;
    }
    const auto& layouts = program_->layouts;
    auto& bound = value.future->payload;
    if (bound != nullptr && !layout::IsSameType(layouts, *bound, layouts, *payload)) {
      return std::nullopt;
    }
    bound = payload;
    return value;
  }

  ConstantValue Ready(ConstantCompletion completion) {
    auto& future = futures_.emplace_back();
    Settle(future, completion);
    return {.kind = ValueKind::Future, .future = &future};
  }

  void Notify(const ConstantFuture& future, Observer observer) {
    tasks_.emplace_back(
        [&future, observer = std::move(observer)] { return observer(*future.completion); });
  }

  void Observe(ConstantFuture& future, Observer observer) {
    future.observed = true;
    if (future.completion) {
      Notify(future, std::move(observer));
    } else {
      future.observers.push_back(std::move(observer));
    }
  }

  void Settle(ConstantFuture& future, ConstantCompletion completion) {
    raised_ = raised_ || completion.failed;
    future.completion = completion;
    for (auto& observer : future.observers) {
      Notify(future, std::move(observer));
    }
    future.observers.clear();
    if (completion.failed && !future.observed) {
      // 失败观察在队列清空前完成。保留随后由宿主 pump 处理的 checkpoint 槽。
      ++checkpoints_;
    }
  }

  void RecordTrace(runtime::TracePosition position, const ConstantFuture& output) {
    if (!trace_->empty()) {
      return;
    }
    trace_->push_back(position);
    auto* next = &output;
    while (next->awaiter && trace_->size() < runtime::kNativeFoldedAsyncTraceCapacity) {
      const auto& awaiter = *next->awaiter;
      trace_->push_back(awaiter.position);
      next = awaiter.output;
    }
    trace_overflow_ = next->awaiter.has_value();
  }

  [[nodiscard]] const ir::Class* Closure(const ConstantValue& callback) const {
    if (callback.kind != ValueKind::Object) {
      return nullptr;
    }
    const auto& type = program_->classes[callback.object->type];
    return type.callable && type.callable->mode == CallableMode::Closure ? &type : nullptr;
  }

  std::optional<ConstantCompletion> InvokeCallback(const ConstantValue& callback,
                                                   const ConstantFuture& output,
                                                   std::span<const ConstantValue> arguments) {
    const auto* closure = Closure(callback);
    if (closure == nullptr) {
      return std::nullopt;
    }
    const auto target = closure->callable->function;
    if (program_->functions[target].is_async) {
      return std::nullopt;
    }
    RecordTrace({.function = target}, output);
    const std::array inputs{callback, arguments.empty() ? ConstantValue{} : arguments.front()};
    return Call(target, std::span(inputs).first(arguments.size() + 1), 1);
  }

  std::optional<ConstantValue> AllocateObject(std::uint32_t type_index) {
    const auto& type = program_->classes[type_index];
    if ((type.kind != ir::Class::Kind::Instance && type.kind != ir::Class::Kind::CaptureCell) ||
        type.value_layout != nullptr || type.base_class != DeclarationId{}) {
      return std::nullopt;
    }
    auto& object =
        objects_.emplace_back(type_index, std::vector<ConstantValue>(type.field_types.size()));
    return ConstantValue{.kind = ValueKind::Object, .object = &object};
  }

  [[nodiscard]] bool IsThrowable(const ConstantValue& value) const {
    if (value.kind != ValueKind::Object) {
      return false;
    }
    const auto& type = program_->classes[value.object->type];
    return type.kind == ir::Class::Kind::Instance && !type.callable;
  }

  [[nodiscard]] bool IsInstanceOf(const ConstantValue& value,
                                  const frontend::TypeDescriptor& type) const {
    return value.kind == ValueKind::Object &&
           program_->classes[value.object->type].name == type.name;
  }

  std::optional<ConstantValue> EvaluateValue(const ir::Instruction& instruction,
                                             std::span<const ConstantValue> values) {
    switch (instruction.opcode) {
      case Opcode::LoadNull:
        return Scalar(ValueKind::Null);
      case Opcode::LoadBool:
        return Scalar(ValueKind::Boolean, instruction.immediate);
      case Opcode::LoadInt:
        return Scalar(ValueKind::Integer, instruction.immediate);
      case Opcode::LoadString:
        return Scalar(ValueKind::String, instruction.index);
      case Opcode::Move:
      case Opcode::ExceptionValue:
        return values[instruction.lhs];
      case Opcode::NewInstance:
        return AllocateObject(instruction.index);
      case Opcode::NewArray: {
        if (instruction.immediate < 0 ||
            instruction.immediate > static_cast<std::int64_t>(kMaximumFoldedArrayLength)) {
          return std::nullopt;
        }
        auto& array = objects_.emplace_back(
            instruction.index,
            std::vector<ConstantValue>(static_cast<std::size_t>(instruction.immediate)));
        return ConstantValue{.kind = ValueKind::Array, .object = &array};
      }
      case Opcode::GetField: {
        const auto& left = values[instruction.lhs];
        if (left.kind == ValueKind::Object && instruction.index < left.object->fields.size()) {
          return left.object->fields[instruction.index];
        }
        return std::nullopt;
      }
      case Opcode::IsType: {
        const auto& left = values[instruction.lhs];
        const auto& type = program_->runtime_types[instruction.index];
        if (left.kind == ValueKind::Object && eligibility_->IsClassWithoutBase(type)) {
          return Scalar(ValueKind::Boolean, static_cast<std::int64_t>(IsInstanceOf(left, type)));
        }
        return std::nullopt;
      }
      case Opcode::AddInt:
      case Opcode::LessInt: {
        const auto& left = values[instruction.lhs];
        const auto& right = values[instruction.rhs];
        if (left.kind != ValueKind::Integer || right.kind != ValueKind::Integer) {
          return std::nullopt;
        }
        if (instruction.opcode == Opcode::LessInt) {
          return Scalar(ValueKind::Boolean, static_cast<std::int64_t>(left.scalar < right.scalar));
        }
        const auto result =
            EvaluateIntegerArithmetic(instruction.opcode, left.scalar, right.scalar);
        return result ? std::optional(Scalar(ValueKind::Integer, *result)) : std::nullopt;
      }
      case Opcode::EqualInt:
      case Opcode::NotEqualInt:
      case Opcode::EqualBool:
      case Opcode::NotEqualBool:
      case Opcode::EqualString:
      case Opcode::NotEqualString: {
        const auto& left = values[instruction.lhs];
        const auto& right = values[instruction.rhs];
        if (left.kind != right.kind || left.kind == ValueKind::Unknown) {
          return std::nullopt;
        }
        const auto equal = left.kind == ValueKind::String
                               ? program_->strings[static_cast<std::size_t>(left.scalar)] ==
                                     program_->strings[static_cast<std::size_t>(right.scalar)]
                               : left.scalar == right.scalar;
        const auto positive = instruction.opcode == Opcode::EqualInt ||
                              instruction.opcode == Opcode::EqualBool ||
                              instruction.opcode == Opcode::EqualString;
        return Scalar(ValueKind::Boolean, static_cast<std::int64_t>(equal == positive));
      }
      case Opcode::BuiltinCall: {
        if (static_cast<Builtin>(instruction.index) != Builtin::BindRuntimeType) {
          return std::nullopt;
        }
        const auto& metadata = values[instruction.lhs + 1];
        const auto type = static_cast<std::uint64_t>(metadata.scalar);
        const auto& layouts = program_->layouts.types;
        if (metadata.kind == ValueKind::Integer && type < layouts.size()) {
          return BindFuture(values[instruction.lhs], layouts[static_cast<std::size_t>(type)]);
        }
        return std::nullopt;
      }
      default:
        return std::nullopt;
    }
  }

  EvaluationStep Raise(EvaluationFrame& frame,
                       const ir::Instruction& instruction,
                       ConstantValue payload) {
    raised_ = true;
    if (instruction.handler) {
      frame.exception = std::move(payload);
      frame.position = program_->functions[frame.function].handlers[*instruction.handler].target;
      return EvaluationStep::Advanced;
    }
    frame.result.value = std::move(payload);
    frame.result.failed = true;
    return EvaluationStep::Returned;
  }

  EvaluationStep EvaluateCall(EvaluationFrame& frame,
                              const ir::Instruction& instruction,
                              std::size_t depth) {
    const auto& callee = program_->functions[instruction.index];
    auto called =
        Call(instruction.index,
             std::span(frame.values).subspan(instruction.lhs, callee.parameter_count), depth + 1);
    if (!called) {
      return EvaluationStep::Unsupported;
    }
    if (called->failed) {
      return Raise(frame, instruction, std::move(called->value));
    }
    frame.values[instruction.dst] = called->value;
    return EvaluationStep::Advanced;
  }

  EvaluationStep EvaluateAwait(EvaluationFrame& frame, const ir::Instruction& instruction) {
    if (frame.output == nullptr) {
      return EvaluationStep::Unsupported;
    }
    auto source = frame.values[instruction.lhs];
    if (source.kind != ValueKind::Future) {
      source = Ready({.value = source});
    }
    const runtime::TracePosition position{
        .function = frame.function,
        .instruction = static_cast<std::uint32_t>(frame.position - 1),
    };
    auto& future = *source.future;
    future.awaiter = AwaitSite{.position = position, .output = frame.output};
    Observe(future, [this, &frame, &instruction, position](const ConstantCompletion& completion) {
      RecordTrace(position, *frame.output);
      if (completion.failed) {
        if (Raise(frame, instruction, completion.value) == EvaluationStep::Returned) {
          return Finish(frame);
        }
      } else {
        auto& value = frame.values[instruction.dst];
        value = completion.value;
        const auto& type = program_->functions[frame.function].value_types[instruction.dst];
        if (!CanStoreConstant(value, type)) {
          return EvaluationStep::Unsupported;
        }
      }
      return Continue(frame, 1);
    });
    return EvaluationStep::Suspended;
  }

  std::optional<ConstantValue> Microtask(ConstantValue callback) {
    const auto* closure = Closure(callback);
    if (closure == nullptr || !closure->field_types.empty()) {
      return std::nullopt;
    }
    auto* output = &futures_.emplace_back();
    tasks_.emplace_back([this, output, callback] {
      const auto completed = InvokeCallback(callback, *output, {});
      if (!completed || completed->value.kind == ValueKind::Future) {
        return EvaluationStep::Unsupported;
      }
      Settle(*output, *completed);
      return EvaluationStep::Advanced;
    });
    return ConstantValue{.kind = ValueKind::Future, .future = output};
  }

  EvaluationStep RunContinuation(AsyncOperation operation,
                                 ConstantValue callback,
                                 const frontend::TypeDescriptor* type,
                                 ConstantFuture& output,
                                 ConstantCompletion input) {
    const auto finalize = operation == AsyncOperation::WhenComplete;
    const auto matches = operation == AsyncOperation::Then
                             ? !input.failed
                             : finalize || (input.failed && IsInstanceOf(input.value, *type));
    if (!matches) {
      Settle(output, input);
      return EvaluationStep::Advanced;
    }
    const auto invoked = InvokeCallback(
        callback, output, finalize ? std::span<ConstantValue>{} : std::span(&input.value, 1));
    if (!invoked || invoked->failed ||
        invoked->value.kind != (finalize ? ValueKind::Null : ValueKind::Integer)) {
      return EvaluationStep::Unsupported;
    }
    // 回调返回值先变成已完成 Future。结果转发或类型检查各自再入队一次。
    tasks_.emplace_back([this, &output, completion = finalize ? input : *invoked] {
      Settle(output, completion);
      return EvaluationStep::Advanced;
    });
    return EvaluationStep::Advanced;
  }

  std::optional<ConstantValue> Compose(AsyncOperation operation,
                                       std::span<const ConstantValue> arguments) {
    const auto& receiver = arguments.front();
    const auto callback = arguments[1];
    if (receiver.kind != ValueKind::Future || !IsInteger(receiver.future->payload) ||
        Closure(callback) == nullptr) {
      return std::nullopt;
    }
    if (operation == AsyncOperation::Then && arguments[2].kind != ValueKind::Null) {
      return std::nullopt;
    }
    const frontend::TypeDescriptor* type = nullptr;
    if (operation == AsyncOperation::CatchError) {
      const auto& index = arguments.back();
      if (index.kind != ValueKind::Integer ||
          static_cast<std::uint64_t>(index.scalar) >= program_->runtime_types.size()) {
        return std::nullopt;
      }
      type = &program_->runtime_types[static_cast<std::size_t>(index.scalar)];
      if (!eligibility_->IsClassWithoutBase(*type)) {
        return std::nullopt;
      }
    }
    auto* output = &futures_.emplace_back();
    output->payload = receiver.future->payload;
    Observe(*receiver.future, [this, operation, callback, type, output](const auto& input) {
      return RunContinuation(operation, callback, type, *output, input);
    });
    return ConstantValue{.kind = ValueKind::Future, .future = output};
  }

  [[nodiscard]] bool CanCleanWait(const ConstantWait& wait, ConstantValue value) {
    if (value.kind == ValueKind::Null) {
      return true;
    }
    const auto cleaned = InvokeCallback(wait.cleanup, *wait.output, std::span(&value, 1));
    return cleaned && !cleaned->failed && cleaned->value.kind == ValueKind::Null;
  }

  EvaluationStep ProcessWaitInput(ConstantWait& wait,
                                  std::size_t index,
                                  const ConstantCompletion& completion) {
    if (wait.failed) {
      return completion.failed || CanCleanWait(wait, completion.value)
                 ? EvaluationStep::Advanced
                 : EvaluationStep::Unsupported;
    }
    if (!completion.failed) {
      wait.successes[index] = completion.value;
      return EvaluationStep::Advanced;
    }
    if (!std::ranges::all_of(wait.successes,
                             [&](ConstantValue value) { return CanCleanWait(wait, value); })) {
      return EvaluationStep::Unsupported;
    }
    wait.failed = true;
    Settle(*wait.output, completion);
    return EvaluationStep::Advanced;
  }

  std::optional<ConstantValue> Wait(std::span<const ConstantValue> arguments) {
    const auto& source = arguments.front();
    const auto& eager = arguments[1];
    const auto& cleanup = arguments[2];
    const auto& layout = arguments[3];
    if (source.kind != ValueKind::Array || eager.kind != ValueKind::Boolean || eager.scalar == 0 ||
        layout.kind != ValueKind::Integer || layout.scalar < 0 || Closure(cleanup) == nullptr) {
      return std::nullopt;
    }
    const auto& inputs = source.object->fields;
    if (!std::ranges::all_of(inputs, [](const auto& value) {
          return value.kind == ValueKind::Future && IsInteger(value.future->payload);
        })) {
      return std::nullopt;
    }
    auto* output = &futures_.emplace_back();
    // 只折叠急切失败。全成功路径需要物化结果数组，保持由普通 Future.wait 处理。
    auto& wait = waits_.emplace_back(
        output, cleanup, std::vector<ConstantValue>(inputs.size(), Scalar(ValueKind::Null)));
    for (std::size_t index = 0; index < inputs.size(); ++index) {
      Observe(*inputs[index].future, [this, &wait, index](const auto& input) {
        return ProcessWaitInput(wait, index, input);
      });
    }
    return ConstantValue{.kind = ValueKind::Future, .future = output};
  }

  std::optional<ConstantValue> EvaluateAsync(AsyncOperation operation,
                                             std::span<const ConstantValue> arguments) {
    switch (operation) {
      case AsyncOperation::Microtask:
        return Microtask(arguments.front());
      case AsyncOperation::Then:
      case AsyncOperation::CatchError:
      case AsyncOperation::WhenComplete:
        return Compose(operation, arguments);
      case AsyncOperation::Wait:
        return Wait(arguments);
      case AsyncOperation::NewCompleter:
        return ConstantValue{.kind = ValueKind::Completer, .future = &futures_.emplace_back()};
      case AsyncOperation::CompleterFuture: {
        const auto& source = arguments.front();
        if (source.kind == ValueKind::Completer) {
          return ConstantValue{.kind = ValueKind::Future, .future = source.future};
        }
        return std::nullopt;
      }
      case AsyncOperation::CompleterComplete: {
        const auto& source = arguments.front();
        const auto& payload = arguments[1];
        if (source.kind != ValueKind::Completer || !IsInteger(source.future->payload) ||
            source.future->completion || payload.kind != ValueKind::Integer) {
          return std::nullopt;
        }
        Settle(*source.future, {.value = payload});
        return Scalar(ValueKind::Null);
      }
      default:
        return std::nullopt;
    }
  }

  EvaluationStep EvaluateFieldWrite(EvaluationFrame& frame, const ir::Instruction& instruction) {
    auto& receiver = frame.values[instruction.dst];
    const auto& value = frame.values[instruction.lhs];
    if (receiver.kind != ValueKind::Object || instruction.index >= receiver.object->fields.size()) {
      return EvaluationStep::Unsupported;
    }
    const auto& type = program_->classes[receiver.object->type];
    const auto mutable_capture =
        value.kind == ValueKind::Object && type.callable &&
        program_->classes[value.object->type].kind == ir::Class::Kind::CaptureCell;
    if (!mutable_capture && (value.kind == ValueKind::Object || value.kind == ValueKind::Future ||
                             value.kind == ValueKind::Completer || value.kind == ValueKind::Array ||
                             value.kind == ValueKind::Unknown)) {
      return EvaluationStep::Unsupported;
    }
    receiver.object->fields[instruction.index] = value;
    return EvaluationStep::Advanced;
  }

  EvaluationStep EvaluateIndexWrite(EvaluationFrame& frame, const ir::Instruction& instruction) {
    const auto& array = frame.values[instruction.dst];
    const auto& index = frame.values[instruction.lhs];
    const auto& value = frame.values[instruction.rhs];
    if (array.kind != ValueKind::Array || index.kind != ValueKind::Integer ||
        static_cast<std::uint64_t>(index.scalar) >= array.object->fields.size() ||
        value.kind != ValueKind::Future || !IsInteger(value.future->payload)) {
      return EvaluationStep::Unsupported;
    }
    const auto& element = ArrayLayout(array.object->type).element;
    if (element.kind != layout::Type::Kind::Future || !IsInteger(FuturePayload(element))) {
      return EvaluationStep::Unsupported;
    }
    array.object->fields[static_cast<std::size_t>(index.scalar)] = value;
    return EvaluationStep::Advanced;
  }

  static bool CanStoreConstant(const ConstantValue& value, const frontend::TypeDescriptor& type) {
    using Kind = frontend::TypeDescriptor::Kind;
    if (value.kind == ValueKind::Unknown) {
      return false;
    }
    if (value.kind == ValueKind::Null) {
      return type.nullable || type.kind == Kind::Null || type.kind == Kind::Void ||
             type.kind == Kind::Dynamic;
    }
    switch (type.kind) {
      case Kind::Dynamic:
        return true;
      case Kind::Int:
        return value.kind == ValueKind::Integer;
      case Kind::Bool:
        return value.kind == ValueKind::Boolean;
      case Kind::String:
        return value.kind == ValueKind::String;
      case Kind::Class:
      case Kind::Function:
        return value.kind == ValueKind::Object;
      case Kind::Future:
        return value.kind == ValueKind::Future;
      case Kind::Completer:
        return value.kind == ValueKind::Completer;
      case Kind::Array:
        return value.kind == ValueKind::Array;
      default:
        return false;
    }
  }

  EvaluationStep EvaluateInstruction(EvaluationFrame& frame,
                                     const ir::Instruction& instruction,
                                     std::size_t depth) {
    auto& values = frame.values;
    switch (instruction.opcode) {
      case Opcode::Return:
        frame.result.value = values[instruction.dst];
        return frame.result.value.kind == ValueKind::Unknown ? EvaluationStep::Unsupported
                                                             : EvaluationStep::Returned;
      case Opcode::Throw:
      case Opcode::Rethrow:
        if (const auto& payload = values[instruction.lhs]; IsThrowable(payload)) {
          return Raise(frame, instruction, payload);
        }
        return EvaluationStep::Unsupported;
      case Opcode::Catch:
        if (!frame.exception) {
          return EvaluationStep::Unsupported;
        }
        values[instruction.dst] = *frame.exception;
        frame.exception.reset();
        return EvaluationStep::Advanced;
      case Opcode::SetField:
        return EvaluateFieldWrite(frame, instruction);
      case Opcode::SetIndex:
        return EvaluateIndexWrite(frame, instruction);
      case Opcode::Call:
        return EvaluateCall(frame, instruction, depth);
      case Opcode::AsyncCall: {
        const auto operation = static_cast<AsyncOperation>(instruction.index);
        const auto arguments = std::span(values).subspan(instruction.lhs, AsyncArity(operation));
        const auto result = EvaluateAsync(operation, arguments);
        if (!result) {
          return EvaluationStep::Unsupported;
        }
        values[instruction.dst] = *result;
        return EvaluationStep::Advanced;
      }
      case Opcode::Await:
        return EvaluateAwait(frame, instruction);
      case Opcode::NewFuture: {
        const auto& payload = values[instruction.lhs];
        const auto failed = instruction.rhs != 0;
        if (failed ? !IsThrowable(payload) : !IsScalarResult(payload)) {
          return EvaluationStep::Unsupported;
        }
        values[instruction.dst] = Ready({.value = payload, .failed = failed});
        return EvaluationStep::Advanced;
      }
      case Opcode::Jump:
      case Opcode::JumpIfFalse:
      case Opcode::JumpIfNull: {
        const auto& condition = values[instruction.lhs];
        if ((instruction.opcode == Opcode::JumpIfFalse && condition.kind != ValueKind::Boolean) ||
            (instruction.opcode == Opcode::JumpIfNull && condition.kind == ValueKind::Unknown)) {
          return EvaluationStep::Unsupported;
        }
        if (instruction.opcode == Opcode::Jump ||
            (instruction.opcode == Opcode::JumpIfFalse && condition.scalar == 0) ||
            (instruction.opcode == Opcode::JumpIfNull && condition.kind == ValueKind::Null)) {
          frame.position = instruction.index;
        }
        return EvaluationStep::Advanced;
      }
      default:
        break;
    }
    auto value = EvaluateValue(instruction, values);
    if (!value) {
      return EvaluationStep::Unsupported;
    }
    values[instruction.dst] = std::move(*value);
    return EvaluationStep::Advanced;
  }

  std::optional<ConstantCompletion> Call(std::uint32_t index,
                                         std::span<const ConstantValue> arguments,
                                         std::size_t depth) {
    const auto& function = program_->functions[index];
    if (depth > runtime::kNativeFoldedAsyncTraceCapacity || !function.native_symbol.empty() ||
        arguments.size() != function.parameter_count ||
        !eligibility_->HasTypedHandlers(index, function)) {
      return std::nullopt;
    }
    maximum_depth_ = std::max(maximum_depth_, depth);
    EvaluationFrame initial{
        .function = index,
        .values = std::vector<ConstantValue>(function.register_count),
        .result = {},
        .exception = {},
    };
    std::ranges::copy(arguments, initial.values.begin());
    if (!function.is_async) {
      return Continue(initial, depth) == EvaluationStep::Returned ? std::optional(initial.result)
                                                                  : std::nullopt;
    }
    initial.output = &futures_.emplace_back();
    if (!function.signature || !function.signature->result) {
      return std::nullopt;
    }
    const auto& type = program_->layouts.types[*function.signature->result];
    const auto result = BindFuture({.kind = ValueKind::Future, .future = initial.output}, type);
    if (!result) {
      return std::nullopt;
    }
    auto& frame = frames_.emplace_back(std::move(initial));
    if (Continue(frame, depth) == EvaluationStep::Unsupported) {
      return std::nullopt;
    }
    return ConstantCompletion{.value = *result};
  }

  static bool IsScalarResult(const ConstantValue& value) {
    return value.kind == ValueKind::Null || value.kind == ValueKind::Boolean ||
           value.kind == ValueKind::Integer || value.kind == ValueKind::String;
  }

  EvaluationStep Finish(const EvaluationFrame& frame) {
    if (frame.output != nullptr) {
      if (!frame.result.failed && !IsScalarResult(frame.result.value)) {
        return EvaluationStep::Unsupported;
      }
      Settle(*frame.output, frame.result);
    }
    return EvaluationStep::Returned;
  }

  EvaluationStep Continue(EvaluationFrame& frame, std::size_t depth) {
    const auto& function = program_->functions[frame.function];
    while (frame.position < function.instructions.size() && remaining_ > 0) {
      --remaining_;
      const auto& instruction = function.instructions[frame.position++];
      const auto next = frame.position;
      const auto step = EvaluateInstruction(frame, instruction, depth);
      if (step == EvaluationStep::Returned) {
        return Finish(frame);
      }
      if (step != EvaluationStep::Advanced) {
        return step;
      }
      if (frame.position == next &&
          ir::AnalyzeRegisters(instruction, program_->functions).defines_value &&
          !CanStoreConstant(frame.values[instruction.dst], function.value_types[instruction.dst])) {
        return EvaluationStep::Unsupported;
      }
    }
    return EvaluationStep::Unsupported;
  }

  const ir::Program* program_;
  AsyncEligibility* eligibility_;
  std::size_t remaining_ = kMaximumFoldedInstructions;
  std::size_t maximum_depth_ = 0;
  std::deque<ConstantObject> objects_;
  std::deque<ConstantFuture> futures_;
  std::deque<EvaluationFrame> frames_;
  std::deque<ConstantWait> waits_;
  std::deque<Task> tasks_;
  Trace* trace_ = nullptr;
  bool trace_overflow_ = false;
  bool raised_ = false;
  std::uint32_t checkpoints_ = 0;
};

llvm::Constant* EmitPlan(llvm::Module& module,
                         std::uint32_t function,
                         const ScheduledResult& schedule,
                         std::size_t maximum_depth) {
  auto& context = module.getContext();
  auto* word = llvm::Type::getInt32Ty(context);
  auto* integer = llvm::Type::getInt64Ty(context);
  auto* pointer = llvm::PointerType::getUnqual(context);
  auto* position_type = llvm::StructType::get(context, {word, word});
  auto* table_type = llvm::StructType::get(context, {pointer, integer});
  auto* queue_type = llvm::StructType::get(context, {word, word});
  auto* step_type = llvm::StructType::get(context, {table_type, queue_type});
  const auto queue = [queue_type, word](runtime::NativeFoldedQueueEffect effect) {
    return llvm::ConstantStruct::get(queue_type,
                                     {llvm::ConstantInt::get(word, effect.microtasks),
                                      llvm::ConstantInt::get(word, effect.checkpoints)});
  };
  std::vector<llvm::Constant*> steps;
  for (const auto& step : schedule.steps) {
    std::vector<llvm::Constant*> positions;
    for (const auto& position : step.trace) {
      positions.push_back(llvm::ConstantStruct::get(
          position_type, {
                             llvm::ConstantInt::get(word, position.function),
                             llvm::ConstantInt::get(word, position.instruction),
                         }));
    }
    auto* trace =
        EmitConstantTable(module, table_type, position_type, positions, "async.schedule.trace");
    steps.push_back(llvm::ConstantStruct::get(step_type, {trace, queue(step.queued)}));
  }
  auto* plan_type = llvm::StructType::get(context, {table_type, integer, word, queue_type, word});
  auto* initializer = llvm::ConstantStruct::get(
      plan_type,
      {
          EmitConstantTable(module, table_type, step_type, steps, "async.schedule.steps"),
          llvm::ConstantInt::getSigned(integer, schedule.value),
          llvm::ConstantInt::get(word, function),
          queue(schedule.initial),
          llvm::ConstantInt::get(word, maximum_depth),
      });
  auto* constant =
      new llvm::GlobalVariable(module, plan_type, true, llvm::GlobalValue::PrivateLinkage,
                               initializer, "async.schedule.plan");
  constant->setUnnamedAddr(llvm::GlobalValue::UnnamedAddr::Global);
  return constant;
}

llvm::Function* EmitFoldedEntry(llvm::Module& module,
                                llvm::Function& original,
                                llvm::Constant* plan,
                                std::size_t maximum_depth) {
  const auto name = original.getName().str();
  original.setName(name + ".full");
  auto* entry =
      llvm::Function::Create(original.getFunctionType(), original.getLinkage(), name, module);
  entry->setCallingConv(original.getCallingConv());
  original.replaceAllUsesWith(entry);
  Builder builder(llvm::BasicBlock::Create(module.getContext(), "entry", entry));
  auto* ordinary = llvm::BasicBlock::Create(module.getContext(), "observed", entry);
  auto* folded = llvm::BasicBlock::Create(module.getContext(), "folded", entry);
  auto* execution = entry->getArg(0);
  const auto address = [&](std::size_t offset) {
    return builder.CreateConstGEP1_64(builder.getInt8Ty(), execution, offset);
  };
  using runtime::NativeMemoryLayout;
  auto* depth =
      builder.CreateLoad(builder.getInt64Ty(), address(NativeMemoryLayout::kExecutionDepth));
  auto* control =
      builder.CreateLoad(builder.getPtrTy(), address(NativeMemoryLayout::kExecutionControlState));
  MarkInvariant(*control);
  auto* pending = LoadNativeRequests(builder, control);
  auto* available = HasNativeStackBudget(
      builder, {.depth = depth, .limit_address = address(NativeMemoryLayout::kExecutionStackLimit)},
      {.additional_frames = maximum_depth - 1});
  builder.CreateCondBr(
      builder.CreateAnd(available, builder.CreateICmpEQ(pending, builder.getInt8(0))), folded,
      ordinary);
  builder.SetInsertPoint(folded);
  auto* result = builder.CreateAlloca(builder.getPtrTy());
  auto helper =
      module.getOrInsertFunction(runtime::kNativeFoldedAsyncSymbol, builder.getInt8Ty(),
                                 builder.getPtrTy(), builder.getPtrTy(), builder.getPtrTy());
  auto* status = builder.CreateCall(helper, {execution, plan, result});
  ReturnOnFailure(builder, *entry, status);
  builder.CreateStore(builder.CreateLoad(builder.getPtrTy(), result), entry->getArg(1));
  builder.CreateRet(status);
  builder.SetInsertPoint(ordinary);
  builder.CreateRet(builder.CreateCall(&original, {execution, entry->getArg(1)}));
  return entry;
}

}  // namespace

void PlanFoldedAsync(llvm::Module& module,
                     const ir::Program& program,
                     const FieldTargets& field_targets,
                     FunctionDeclarations& functions) {
  AsyncEligibility eligibility(program, field_targets);
  for (std::size_t index = 0; index < program.functions.size(); ++index) {
    const auto& function = program.functions[index];
    if (!function.is_async || function.parameter_count != 0) {
      continue;
    }
    AsyncEvaluator evaluator(program, eligibility);
    const auto completion = evaluator.Evaluate(static_cast<std::uint32_t>(index));
    if (!completion) {
      continue;
    }
    const auto& steps = completion->steps;
    const auto& initial = completion->initial;
    const auto has_queue = !steps.empty();
    auto& entry = functions.baseline[index];
    entry.has_linear_async_plan =
        !completion->raised && initial.checkpoints == 0 &&
        initial.microtasks == static_cast<std::uint32_t>(has_queue) &&
        (!has_queue ||
         (steps.back().queued.checkpoints == 0 && steps.back().queued.microtasks == 0 &&
          std::ranges::all_of(std::span(steps).first(steps.size() - 1), [](const auto& step) {
            return step.queued.checkpoints == 0 && step.queued.microtasks == 1;
          })));
    const auto maximum_depth = evaluator.maximum_depth();
    entry.folded_async_plan =
        EmitPlan(module, static_cast<std::uint32_t>(index), *completion, maximum_depth);
    entry.folded_async_depth = has_queue ? maximum_depth : 0;
  }
}

void EmitFoldedAsyncEntries(llvm::Module& module, FunctionDeclarations& functions) {
  for (std::size_t index = 0; index < functions.baseline.size(); ++index) {
    auto& function = functions.baseline[index];
    if (function.folded_async_depth != 0) {
      auto* entry = EmitFoldedEntry(module, *function.body, function.folded_async_plan,
                                    function.folded_async_depth);
      function.body = entry;
      functions.optimized[index].body = entry;
    }
  }
}

}  // namespace vela::compiler::native
