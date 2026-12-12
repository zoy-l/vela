#include "runtime/native/native_call.h"
#include <optional>

#include <algorithm>
#include <array>
#include <atomic>
#include <bit>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <expected>
#include <memory>
#include <span>
#include <string>
#include <utility>
#include <vector>

#include "base/async_operation.h"
#include "base/callable.h"
#include "base/execution_limits.h"
#include "base/execution_status.h"
#include "runtime/async/future.h"
#include "runtime/async/future_composition.h"
#include "runtime/async/future_operations.h"
#include "runtime/dynamic/dynamic_call.h"
#include "runtime/heap/heap.h"
#include "runtime/heap/native_buffer.h"
#include "runtime/heap/native_stack_roots.h"
#include "runtime/isolate/isolate.h"
#include "runtime/native/native_abi.h"
#include "runtime/native/native_control.h"
#include "runtime/native/native_dispatch.h"
#include "runtime/native/native_image.h"
#include "runtime/native/native_instance.h"
#include "runtime/native/native_program_state.h"
#include "runtime/native/native_stack.h"
#include "runtime/value/callable.h"
#include "runtime/value/object.h"
#include "runtime/value/value.h"
#include "runtime/value/value_operations.h"

namespace vela::runtime {
namespace {

template <class Arguments>
std::expected<Value, ExecutionStatus> InvokeBoundTarget(NativeExecution& execution,
                                                        std::uint32_t function,
                                                        const CallSignature& signature,
                                                        const BoundArguments& bound,
                                                        Arguments& input,
                                                        std::optional<Value> receiver,
                                                        NativeArgumentPresence presence,
                                                        const NativeStructPlace* place) {
  auto& heap = execution.isolate().heap();
  const auto count = bound.source_indices.size();
  const auto hidden = receiver ? 1U : 0U;
  const auto append_presence =
      presence == NativeArgumentPresence::Included || signature.HasDefaults();
  constexpr std::size_t kInlineArguments = 8;
  NativeBuffer<Value, kInlineArguments> storage(heap,
                                                hidden + count + (append_presence ? count : 0));
  if (!storage.IsAllocated()) {
    return std::unexpected(ExecutionStatus::OutOfMemory);
  }
  const auto values = storage.values();
  std::uninitialized_value_construct_n(values.data(), values.size());
  const RootRange roots(heap, values.data(), values.size(), std::nullopt);
  if (receiver) {
    values.front() = *receiver;
  }
  const auto& types = execution.instance().layouts().types;
  for (std::size_t index = 0; index < count; ++index) {
    const auto value = ReadDynamicArgument(heap, signature, types, input, bound, index);
    if (!value) {
      return std::unexpected(value.error());
    }
    values[hidden + index] = *value;
    if (append_presence) {
      values[hidden + count + index] =
          Value::Boolean(bound.source_indices[index] != BoundArguments::kUnassigned);
    }
  }
  NativeBuffer<NativeValue, kInlineArguments> encoded(heap, values.size());
  if (!encoded.IsAllocated()) {
    return std::unexpected(ExecutionStatus::OutOfMemory);
  }
  std::ranges::transform(values, encoded.values().begin(), EncodeNativeValue);
  if (place != nullptr) {
    encoded.values().front() = {
        .payload = std::bit_cast<std::uintptr_t>(place),
        .kind = NativeValueKind::StructPlace,
    };
  }
  return InvokeNativeTarget(execution, function, encoded.values());
}

struct NativeCallDomain final {
  Isolate* isolate;
  const CodeIdentity* identity;
  const NativeDispatch* dispatch;
};

NativeCallDomain Domain(const NativeInstance& instance) {
  return {
      .isolate = &instance.isolate(),
      .identity = &instance.code_identity(),
      .dispatch = instance.dispatch(),
  };
}

std::expected<std::uint32_t, ExecutionStatus>
ResolveClosedVirtualTarget(const NativeInstance& instance, std::uint32_t selector, Value receiver) {
  const auto* layout = receiver.IsObject() ? Heap::ClassOf(*receiver.AsObject()) : nullptr;
  if (layout == nullptr) {
    return std::unexpected(ExecutionStatus::TypeError);
  }
  // DateParts 等固定布局跨程序共享；函数编号只属于当前映像，不能存入对象布局。
  const auto& state = instance.program();
  const auto found = state.class_indices.find(&layout->nominal_type());
  if (found == state.class_indices.end()) {
    return std::unexpected(ExecutionStatus::TypeError);
  }
  const auto target = instance.image().classes.values()[found->second].VirtualTarget(selector);
  if (target == kInvalidFunctionTarget) {
    return std::unexpected(ExecutionStatus::TypeError);
  }
  return target;
}

std::uint8_t InvokeResolvedDeclaration(NativeExecution* execution,
                                       const NativeResolvedDeclaration& target,
                                       const NativeValue* arguments,
                                       std::uint64_t count,
                                       NativeValue* result) {
  const auto& instance = execution->instance();
  if (target.state == instance.state().front().AsObject()) {
    return instance.image().function(target.function).entry(execution, arguments, count, result);
  }
  auto origin = NativeInstance::Borrow(*target.state);
  const NativeInstanceScope scope(*execution, origin);
  return origin.image().function(target.function).entry(execution, arguments, count, result);
}

std::optional<Value> NativeCallableReceiver(HeapObject& object) {
  switch (Heap::ClassOf(object)->callable()->mode) {
    case CallableMode::Plain:
      return std::nullopt;
    case CallableMode::Closure:
      return Value::Object(&object);
    case CallableMode::BoundMethod:
    case CallableMode::VirtualMethod:
      return Heap::LoadField(object, 0);
  }
  std::unreachable();
}

[[clang::always_inline]] void BindNativeCallable(HeapObject& object,
                                                 const NativeProgramState& state,
                                                 HeapObject& environment,
                                                 NativeResolvedCallable& resolved) {
  const auto functions = state.image->functions.values();
  resolved.state = &environment;
  auto& target = resolved.target;
  target.function = Heap::NativeFunctionIndex(object);
  resolved.function = &functions[target.function];
  target.implicit = NativeCallableReceiver(object);
}

[[clang::always_inline]] std::expected<HeapObject*, ExecutionStatus> FindCallableEnvironment(
    const NativeCallDomain& domain,
    HeapObject* object) {
  auto* environment = object != nullptr ? Heap::NativeEnvironment(*object) : nullptr;
  if (environment == nullptr) {
    return std::unexpected(ExecutionStatus::TypeError);
  }
  const auto& state = Heap::NativeProgram(*environment);
  if (state.isolate != domain.isolate) {
    return std::unexpected(ExecutionStatus::InvalidIsolate);
  }
  if (domain.dispatch != nullptr ? state.dispatch != domain.dispatch
                                 : state.code_identity != domain.identity) {
    return std::unexpected(ExecutionStatus::TypeError);
  }
  return environment;
}

struct SameInstanceNullary final {
  const NativeFunctionDescription* function;
  HeapObject* implicit;
  std::uint32_t index;
};

// 已属于当前实例的零参调用不构造完整参数解析记录；捕获环境继续由 callable 保活。
[[clang::always_inline]] std::optional<SameInstanceNullary> FindSameInstanceNullary(
    const NativeInstance& instance,
    HeapObject* callable) {
  auto* environment = callable != nullptr ? Heap::NativeEnvironment(*callable) : nullptr;
  if (environment != instance.state().front().AsObject()) {
    return std::nullopt;
  }
  const auto index = Heap::NativeFunctionIndex(*callable);
  const auto& function = instance.image().function(index);
  if (function.nullary_entry == nullptr) {
    return std::nullopt;
  }
  const auto implicit = NativeCallableReceiver(*callable);
  return SameInstanceNullary{
      .function = &function,
      .implicit = implicit ? implicit->AsObject() : nullptr,
      .index = index,
  };
}

[[clang::always_inline]] std::expected<NativeResolvedCallable, ExecutionStatus>
ResolveCallableInDomain(const NativeCallDomain& domain, HeapObject* object) {
  const auto environment = FindCallableEnvironment(domain, object);
  if (!environment) {
    return std::unexpected(environment.error());
  }
  auto& state = **environment;
  // 直接构造返回存储，避免 optional<Value> 经中间聚合复制未使用的尾部字节。
  std::expected<NativeResolvedCallable, ExecutionStatus> resolved(std::in_place);
  BindNativeCallable(*object, Heap::NativeProgram(state), state, *resolved);
  return resolved;
}

Future FailedCallback(Isolate& isolate,
                      ExecutionStatus status,
                      Value payload = Value::Null(),
                      FutureDiagnostic diagnostic = {}) {
  Future result(&isolate.scheduler());
  result.AttachHeap(isolate.heap());
  diagnostic.status = status;
  CompleteFutureError(isolate, result, payload, diagnostic);
  return result;
}

[[clang::always_inline]] std::expected<void, ExecutionStatus> EncodeCallbackArgument(
    const NativeInstance& instance,
    const NativeFunctionDescription& function,
    std::size_t position,
    const Value& value,
    NativeValue& output) {
  if ((function.flags & kNativeTypedFunction) == 0) {
    output = EncodeNativeValue(value);
    return {};
  }
  const auto& parameter = function.parameters.values()[position - function.hidden_parameters];
  const auto& type = instance.layouts().types.at(parameter.type);
  const auto optional = parameter.IsOptional() && !parameter.HasDefault();
  // 省略参数只放宽 null；非空输入直接复用不可变类型，避免每个标量复制完整约束。
  if (optional && value.IsNull() && !type.IsNever()) {
    output = EncodeNativeValue(value);
    return {};
  }
  // 元素布局同时服务 T[] 和 Reactive.list；普通数组的参数快路径不能接收列表。
  if (const auto* array = type.array; array != nullptr && type.object_kind == ObjectKind::Array) {
    // 规范数组布局完整表达容器约束；无需 nominal、enum 或 callable 转换。
    if (value.IsNull() && type.nullable) {
      output = EncodeNativeValue(value);
      return {};
    }
    if (internal::MatchNativeArrayArgument(value, *array) == nullptr) {
      return std::unexpected(ExecutionStatus::InvalidCast);
    }
    output = EncodeNativeValue(value);
    return {};
  }
  if (!Heap::IsValueOfType(value, type)) {
    return std::unexpected(ExecutionStatus::InvalidCast);
  }
  if (!value.IsObject()) {
    output = EncodeNativeValue(value);
    return {};
  }
  const auto* layout = Heap::ClassOf(*value.AsObject());
  if (layout != nullptr && layout->callable() != nullptr) {
    // 函数与 reader 已通过各自的语言类型检查，此处验证被捕获的程序域。
    if (const auto domain = FindCallableEnvironment(Domain(instance), value.AsObject()); !domain) {
      return std::unexpected(domain.error());
    }
  }
  output = EncodeNativeValue(UnboxDynamicValue(value, type));
  return {};
}

void EncodePresence(std::span<NativeValue> output, std::size_t supplied) {
  for (std::size_t index = 0; index < output.size(); ++index) {
    output[index] = EncodeNativeValue(Value::Boolean(index < supplied));
  }
}

std::expected<Value, ExecutionStatus> MakeOmittedCallbackArgument(
    Heap& heap,
    const NativeInstance& instance,
    const NativeCallParameter& parameter) {
  if ((parameter.flags & kNativeRestParameter) != 0) {
    auto* empty = heap.AllocateArray(*instance.layouts().types.at(parameter.type).array, 0);
    if (empty == nullptr) {
      return std::unexpected(ExecutionStatus::OutOfMemory);
    }
    return Value::Object(empty);
  }
  return Value::Null();
}

struct CallableArguments final {
  std::size_t supplied;
  std::size_t logical;
  bool has_defaults;
};

std::expected<CallableArguments, ExecutionStatus> PlanCallableArguments(
    const NativeFunctionDescription& function,
    std::size_t explicit_count,
    std::size_t hidden) {
  const auto parameters = function.parameters.values();
  const auto has_defaults = function.HasDefaults();
  const auto logical = function.parameter_count - (has_defaults ? parameters.size() : 0);
  const auto supplied = explicit_count + hidden;
  if (supplied > logical ||
      ((function.flags & kNativeTypedFunction) == 0 && supplied != function.parameter_count)) {
    return std::unexpected(ExecutionStatus::TypeError);
  }
  for (auto index = supplied; index < logical; ++index) {
    const auto& parameter = parameters[index - function.hidden_parameters];
    if (!parameter.IsOptional() && !parameter.IsRest()) {
      return std::unexpected(ExecutionStatus::TypeError);
    }
  }
  return CallableArguments{.supplied = supplied, .logical = logical, .has_defaults = has_defaults};
}

std::expected<void, ExecutionStatus> CompleteCallableArguments(
    Heap& heap,
    const NativeInstance& instance,
    const NativeFunctionDescription& function,
    const CallableArguments& plan,
    std::span<NativeValue> encoded,
    std::span<Value> omitted_roots) {
  const auto parameters = function.parameters.values();
  for (auto index = plan.supplied; index < plan.logical; ++index) {
    const auto omitted =
        MakeOmittedCallbackArgument(heap, instance, parameters[index - function.hidden_parameters]);
    if (!omitted) {
      return std::unexpected(omitted.error());
    }
    auto& value = omitted_roots[index - plan.supplied];
    value = *omitted;
    encoded[index] = EncodeNativeValue(value);
  }
  if (plan.has_defaults) {
    // 绑定接收者也可能是签名中的普通参数，必须计入已提供的参数。
    EncodePresence(encoded.subspan(plan.logical), plan.supplied - function.hidden_parameters);
  }
  return {};
}

[[clang::noinline]] std::uint8_t CompleteEncodedCallable(NativeExecution& execution,
                                                         const NativeFunctionDescription& function,
                                                         std::span<const NativeValue> supplied,
                                                         std::uint64_t count,
                                                         std::size_t hidden,
                                                         NativeValue* result) {
  const auto plan = PlanCallableArguments(function, count, hidden);
  if (!plan) {
    return ToNativeStatus(plan.error());
  }
  constexpr std::size_t kInlineArguments = 8;
  auto& heap = execution.isolate().heap();
  NativeBuffer<Value, kInlineArguments> omitted(heap, plan->logical - plan->supplied);
  if (!omitted.IsAllocated()) {
    return ToNativeStatus(ExecutionStatus::OutOfMemory);
  }
  const auto omitted_values = omitted.values();
  std::uninitialized_value_construct_n(omitted_values.data(), omitted_values.size());
  const RootRange roots(heap, omitted_values.data(), omitted_values.size(), std::nullopt);
  NativeBuffer<NativeValue, kInlineArguments> completed(heap, function.parameter_count);
  if (!completed.IsAllocated()) {
    return ToNativeStatus(ExecutionStatus::OutOfMemory);
  }
  const auto values = completed.values();
  std::ranges::copy(supplied, values.begin());
  if (const auto filled = CompleteCallableArguments(heap, execution.instance(), function, *plan,
                                                    values, omitted_values);
      !filled) {
    return ToNativeStatus(filled.error());
  }
  return function.entry(&execution, values.data(), values.size(), result);
}

[[clang::always_inline]] std::uint8_t InvokeEncodedCallable(
    NativeExecution& execution,
    const NativeResolvedCallable& resolved,
    NativeValue* arguments,
    std::uint64_t count,
    NativeValue* result,
    NativeNullaryDispatch dispatch = nullptr) {
  const auto& target = resolved.target;
  const auto& function = *resolved.function;
  if (count == 0 && function.nullary_entry != nullptr) {
    auto* implicit = target.implicit ? target.implicit->AsObject() : nullptr;
    const auto output = dispatch == nullptr ? function.nullary_entry(&execution, implicit)
                                            : dispatch(&execution, implicit, target.function);
    return internal::StoreNativeResult(result, output);
  }
  const auto input = std::span(arguments, count + 1);
  const auto hidden = target.implicit ? 1U : 0U;
  if (target.implicit) {
    input.front() = EncodeNativeValue(*target.implicit);
  }
  const auto supplied = input.subspan(1 - hidden);
  // 已提供完整参数时不进入缺省值计划；typed 入口仍验证原来的实参和返回契约。
  if (supplied.size() == function.parameter_count && !function.HasDefaults()) {
    return function.entry(&execution, supplied.data(), supplied.size(), result);
  }
  return CompleteEncodedCallable(execution, function, supplied, count, hidden, result);
}

[[clang::noinline]] std::uint8_t InvokeCapturedEncodedCallable(
    NativeExecution& execution,
    const NativeResolvedCallable& resolved,
    NativeValue* arguments,
    std::uint64_t count,
    NativeValue* result,
    NativeNullaryDispatch dispatch = nullptr) {
  auto origin = NativeInstance::Borrow(*resolved.state);
  const NativeInstanceScope scope(execution, origin);
  return InvokeEncodedCallable(execution, resolved, arguments, count, result, dispatch);
}

// 缺省、引用和长参数列表独占通用暂存区，普通 getter 与短标量回调不承担其栈帧。
[[clang::noinline]] std::expected<Value, ExecutionStatus> InvokeBufferedCallable(
    NativeExecution& execution,
    const NativeResolvedCallable& callback,
    std::span<const Value> arguments,
    const CallableArguments& plan) {
  const auto& function = *callback.function;
  const auto& target = callback.target;
  const auto hidden = target.implicit ? 1U : 0U;
  const auto& instance = execution.instance();
  auto& heap = execution.isolate().heap();
  const NativeRootScope arguments_root(heap, arguments);
  constexpr std::size_t kInlineArguments = 8;
  // 显式实参已保根；没有隐式实参或缺省值时不构造额外存储和空根区间。
  const auto owned_count = function.parameter_count - arguments.size();
  std::optional<NativeBuffer<Value, kInlineArguments>> storage;
  std::span<Value> values;
  RootRange roots(std::nullopt);
  if (owned_count != 0) {
    storage.emplace(heap, owned_count);
    if (!storage->IsAllocated()) {
      return std::unexpected(ExecutionStatus::OutOfMemory);
    }
    values = storage->values();
    std::uninitialized_value_construct_n(values.data(), values.size());
    roots.Attach(heap, values.data(), values.size());
  }
  if (target.implicit) {
    values.front() = *target.implicit;
  }
  NativeBuffer<NativeValue, kInlineArguments> input(heap, function.parameter_count);
  if (!input.IsAllocated()) {
    return std::unexpected(ExecutionStatus::OutOfMemory);
  }
  const auto encoded = input.values();
  if (target.implicit) {
    encoded.front() = EncodeNativeValue(*target.implicit);
  }
  for (std::size_t index = 0; index < arguments.size(); ++index) {
    const auto argument = EncodeCallbackArgument(instance, function, index + hidden,
                                                 arguments[index], encoded[index + hidden]);
    if (!argument) {
      return std::unexpected(argument.error());
    }
  }
  const auto omitted = values.subspan(hidden, plan.logical - plan.supplied);
  if (const auto completed =
          CompleteCallableArguments(heap, instance, function, plan, encoded, omitted);
      !completed) {
    return std::unexpected(completed.error());
  }
  return InvokeNativeTarget(execution, function, encoded);
}

[[clang::noinline]] std::expected<Value, ExecutionStatus> InvokeCapturedCallable(
    NativeExecution& execution,
    const NativeResolvedCallable& callback,
    std::span<const Value> arguments) {
  auto origin = NativeInstance::Borrow(*callback.state);
  const NativeInstanceScope scope(execution, origin);
  return InvokeResolvedNativeCallable(execution, callback, arguments);
}

}  // namespace

std::expected<Value, ExecutionStatus> InvokeResolvedNativeCallable(
    NativeExecution& execution,
    const NativeResolvedCallable& callback,
    std::span<const Value> arguments) {
  const auto& function = *callback.function;
  const auto& target = callback.target;
  const auto hidden = target.implicit ? 1U : 0U;
  const auto& instance = execution.instance();
  if (arguments.empty() && function.nullary_entry != nullptr) {
    // 此入口只为零显式实参签名生成，解析 callable 后无需再制定缺省参数计划。
    return internal::InvokeNativeNullaryTarget(
        execution, function, target.implicit ? target.implicit->AsObject() : nullptr);
  }
  const auto plan = PlanCallableArguments(function, arguments.size(), hidden);
  if (!plan) {
    return std::unexpected(plan.error());
  }
  if (function.parameter_count == 0) {
    // 数量检查已排除实参和隐式接收者；没有需要编码、补缺省或保根的输入。
    return InvokeNativeTarget(execution, function, {});
  }
  if (arguments.empty() && target.implicit && function.parameter_count == 1) {
    const auto input = EncodeNativeValue(*target.implicit);
    return InvokeNativeTarget(execution, function, std::span(&input, 1));
  }
  constexpr std::size_t kInlineScalarArguments = 2;
  if (!arguments.empty() && arguments.size() <= kInlineScalarArguments &&
      function.parameter_count == hidden + arguments.size() &&
      std::ranges::none_of(arguments, &Value::IsReference)) {
    // 短标量回调不需要根槽；隐式接收者由调用方的 callable 保活。
    std::array<NativeValue, kInlineScalarArguments + 1> input;
    const auto encoded = std::span(input).first(function.parameter_count);
    if (target.implicit) {
      encoded.front() = EncodeNativeValue(*target.implicit);
    }
    for (std::size_t index = 0; index < arguments.size(); ++index) {
      const auto argument = EncodeCallbackArgument(instance, function, index + hidden,
                                                   arguments[index], encoded[index + hidden]);
      if (!argument) {
        return std::unexpected(argument.error());
      }
    }
    return InvokeNativeTarget(execution, function, encoded);
  }
  return InvokeBufferedCallable(execution, callback, arguments, *plan);
}

namespace {
ExecutionStatus MaterializeHostContext(NativeExecution& execution,
                                       NativeHostContext& context,
                                       std::uint8_t status);

ExecutionStatus HandleSafepointResult(NativeExecution& execution, ExecutionStatus status) {
  return status == ExecutionStatus::Returned ? status : execution.HandleFailure(status);
}

void ReportFailedTimer(NativeExecution& execution, ExecutionStatus status) {
  static_cast<void>(CaptureNativeFutureCallbackFailure(execution, status));
}

[[clang::noinline]] void InvokeRootedTimer(const NativeResolvedCallable& callback,
                                           NativeHostContext* context = nullptr,
                                           std::uint8_t host_status = kNativeHostMiss) {
  auto instance = NativeInstance::BorrowRooted(*callback.state);
  NativeExecution execution(instance);
  if (host_status != kNativeHostMiss && host_status != kNativeHostEnter) {
    const auto status = MaterializeHostContext(execution, *context, host_status);
    ReportFailedTimer(execution, status);
    return;
  }
  if (const auto entry = callback.function->nullary_entry; entry != nullptr) {
    const auto& implicit = callback.target.implicit;
    const auto result = entry(&execution, implicit ? implicit->AsObject() : nullptr);
    const auto status = static_cast<ExecutionStatus>(DecodeNativeNullaryStatus(result));
    if (status != ExecutionStatus::Returned) [[unlikely]] {
      ReportFailedTimer(execution, status);
    }
    return;
  }
  if (const auto invoked = InvokeResolvedNativeCallable(execution, callback, {}); !invoked) {
    ReportFailedTimer(execution, invoked.error());
  }
}

Future InvokeFutureCallback(Isolate& isolate,
                            const NativeResolvedCallable& callback,
                            Value callable,
                            std::span<const Value> arguments) {
  const RootRange root(isolate.heap(), &callable, 1, std::nullopt);
  auto instance = NativeInstance::Borrow(*callback.state);
  NativeExecution execution(instance);
  const auto invoked = InvokeResolvedNativeCallable(execution, callback, arguments);
  if (invoked) {
    return RootFutureValue(isolate, *invoked);
  }
  return CaptureNativeFutureCallbackFailure(execution, invoked.error());
}

class NativeTimerCallback final {
 public:
  NativeTimerCallback(Heap& heap, Value callable, NativeResolvedCallable target)
      : callable_(callable), target_(target), root_(heap, &callable_, 1, std::nullopt) {}

  void operator()() const { InvokeRootedTimer(target_); }

 private:
  Value callable_;
  NativeResolvedCallable target_;
  RootRange root_;
};

void InvokeImmediateTimer(HeapObject& callable) {
  auto& environment = *Heap::NativeEnvironment(callable);
  auto& program = Heap::NativeProgram(environment);
  const auto& function = program.image->function(Heap::NativeFunctionIndex(callable));
  const auto selector = function.host_entry_selector;
  auto& isolate = *program.isolate;
  if (selector != nullptr && !isolate.heap().IsCollecting()) {
    const auto& control = isolate.native_control().state();
    const auto limit = CachedNativeStackLimit(control);
    if (limit != NativeControlState::kUnknownStackLimit) {
      NativeHostContext context{.program = &program, .control = &control, .stack_limit = limit};
      NativeValue ignored;
      const auto status = selector(program.host_target)(&context, &callable, &ignored);
      if (status == ToNativeStatus(ExecutionStatus::Returned) || status == kNativeHostObserve) {
        // 直线闭包没有返回安全点；执行期间到达的请求留给原有边界。
        return;
      }
      NativeResolvedCallable target;
      BindNativeCallable(callable, program, environment, target);
      InvokeRootedTimer(target, &context, status);
      return;
    }
  }
  NativeResolvedCallable target;
  BindNativeCallable(callable, program, environment, target);
  InvokeRootedTimer(target);
}

std::expected<void, ExecutionStatus> CaptureNativeReceiver(NativeExecution& execution,
                                                           HeapObject& callable) {
  const auto target = *Heap::ClassOf(callable)->callable();
  if (target.mode != CallableMode::VirtualMethod) {
    return {};
  }
  const auto receiver = Heap::LoadField(callable, 0);
  const auto origin = NativeInstance::Borrow(*Heap::NativeEnvironment(callable));
  const auto selected = ResolveNativeMethod(origin, target, receiver);
  if (!selected) {
    return std::unexpected(selected.error());
  }
  execution.isolate().heap().SetNativeEnvironment(callable, *selected->state,
                                                  selected->target.function);
  return {};
}

}  // namespace

std::expected<Value, ExecutionStatus> InvokeBoundNativeTarget(NativeExecution& execution,
                                                              std::uint32_t function,
                                                              const CallSignature& signature,
                                                              const BoundArguments& bound,
                                                              HeapObject& arguments,
                                                              std::optional<Value> receiver,
                                                              const NativeStructPlace* place) {
  return InvokeBoundTarget(execution, function, signature, bound, arguments, receiver,
                           NativeArgumentPresence::Absent, place);
}

std::expected<Value, ExecutionStatus> InvokeBoundNativeTarget(NativeExecution& execution,
                                                              std::uint32_t function,
                                                              const CallSignature& signature,
                                                              const BoundArguments& bound,
                                                              std::span<const Value> arguments,
                                                              std::optional<Value> receiver,
                                                              NativeArgumentPresence presence) {
  return InvokeBoundTarget(execution, function, signature, bound, arguments, receiver, presence,
                           nullptr);
}

std::expected<HeapObject*, ExecutionStatus> AllocateNativeCallable(
    NativeExecution& execution,
    const ClassLayout& layout,
    std::span<const Value> captures) {
  const auto target = *layout.callable();
  NativeResolvedDeclaration selected{
      .state = execution.instance().state().front().AsObject(),
      .function = target.function,
  };
  const auto& state = Heap::NativeProgram(*selected.state);
  if (state.dispatch != nullptr && target.mode != CallableMode::Closure &&
      target.mode != CallableMode::VirtualMethod) {
    const auto identity = state.image->function(target.function).identity;
    if (identity.local == 0) {
      const auto current = state.dispatch->Resolve(identity.declaration);
      if (!current) {
        return std::unexpected(current.error());
      }
      selected = *current;
    }
  }
  auto& heap = execution.isolate().heap();
  auto* object = heap.AllocateInstance(layout, captures);
  if (object == nullptr) {
    return std::unexpected(ExecutionStatus::OutOfMemory);
  }
  heap.SetNativeEnvironment(*object, *selected.state, selected.function);
  if (target.mode == CallableMode::VirtualMethod && !captures.empty()) {
    const auto captured = CaptureNativeReceiver(execution, *object);
    if (!captured) {
      return std::unexpected(captured.error());
    }
  }
  return object;
}

extern "C" std::uint8_t vela_native_v3_capture_receiver(NativeExecution* execution,
                                                        HeapObject* callable) {
  const auto captured = CaptureNativeReceiver(*execution, *callable);
  return ToNativeStatus(captured);
}

std::expected<NativeResolvedCallable, ExecutionStatus>
ResolveNativeMethod(const NativeInstance& caller, CallableTarget method, Value receiver) {
  NativeResolvedDeclaration selected{
      .state = caller.state().front().AsObject(),
      .function = method.function,
  };
  if (method.mode == CallableMode::VirtualMethod) {
    if (const auto* dispatch = caller.dispatch()) {
      const auto* layout = receiver.IsObject() ? Heap::ClassOf(*receiver.AsObject()) : nullptr;
      if (layout == nullptr) {
        return std::unexpected(ExecutionStatus::TypeError);
      }
      const auto selector = caller.image().selector_declarations.values()[method.function];
      const auto target = dispatch->ResolveVirtual(layout->nominal_type(), selector);
      if (!target) {
        return std::unexpected(target.error());
      }
      selected = *target;
    } else {
      const auto target = ResolveClosedVirtualTarget(caller, method.function, receiver);
      if (!target) {
        return std::unexpected(target.error());
      }
      selected.function = *target;
    }
  }
  return NativeResolvedCallable{
      .state = selected.state,
      .target = {.function = selected.function, .implicit = receiver},
      .function = &Heap::NativeProgram(*selected.state).image->function(selected.function),
  };
}

[[clang::always_inline]] std::expected<NativeResolvedCallable, ExecutionStatus>
ResolveNativeInvocation(const NativeInstance& caller, HeapObject* object) {
  auto* environment = object != nullptr ? Heap::NativeEnvironment(*object) : nullptr;
  if (environment == caller.state().front().AsObject()) {
    // 同一 managed 程序状态已经确定 isolate、映像和分派域；直接消费当前实例的元数据。
    // 不缓存此借用，跨版本和跨实例调用仍在各自的域边界验证后进入捕获实例。
    std::expected<NativeResolvedCallable, ExecutionStatus> resolved(std::in_place);
    BindNativeCallable(*object, caller.program(), *environment, *resolved);
    return resolved;
  }
  return ResolveCallableInDomain(Domain(caller), object);
}

std::expected<NativeResolvedCallable, ExecutionStatus> ResolveNativeCallable(
    const NativeInstance& caller,
    Value callable) {
  return ResolveNativeInvocation(caller, Heap::FindNominalObject(callable, NominalKind::Callable));
}

std::expected<NativeCallableContract, ExecutionStatus> InspectNativeCallable(
    const NativeInstance& caller,
    Value callable) {
  const auto resolved = ResolveNativeCallable(caller, callable);
  if (!resolved) {
    return std::unexpected(resolved.error());
  }
  auto instance = NativeInstance::Borrow(*resolved->state);
  const auto& state = instance.program();
  const auto index = resolved->target.function;
  const auto& function = state.image->function(index);
  if ((function.flags & kNativeTypedFunction) == 0) {
    return std::unexpected(ExecutionStatus::TypeError);
  }
  const auto& signature = instance.call_signature(index);
  const auto skipped = (resolved->target.implicit ? 1U : 0U) - signature.hidden_parameters;
  return NativeCallableContract{
      .signature = &signature,
      .parameters = std::span(signature.parameters).subspan(skipped),
      .types = state.layouts.types,
      .is_async = (function.flags & kNativeAsyncFunction) != 0,
  };
}

[[clang::always_inline]] std::expected<Value, ExecutionStatus> InvokeNativeEntry(
    NativeExecution& execution,
    std::uint32_t function,
    std::span<const Value> input) {
  auto& instance = execution.instance();
  const auto functions = instance.image().functions.values();
  if (function >= functions.size()) {
    return std::unexpected(ExecutionStatus::InvalidEntry);
  }
  const auto& target = functions.subspan(function).front();
  const auto& parameters = instance.call_signature(function).parameters;
  if ((target.flags & kNativeExportedFunction) == 0 || target.hidden_parameters != 0 ||
      parameters.size() < input.size()) {
    return std::unexpected(ExecutionStatus::InvalidEntry);
  }
  return InvokeResolvedNativeCallable(
      execution, {.target = {.function = function}, .function = &target}, input);
}

namespace {

ExecutionStatus MaterializeHostContext(NativeExecution& execution,
                                       NativeHostContext& context,
                                       std::uint8_t status) {
  if (status == kNativeHostEnter && context.depth >= kMaxCallFrames) {
    return ExecutionStatus::StackOverflow;
  }
  if (context.trace_count == 0) {
    return static_cast<ExecutionStatus>(status);
  }
  std::array<TracePosition, kNativeHostTraceCapacity> positions;
  const auto trace = std::span(positions).first(context.trace_count);
  std::ranges::transform(std::span(context.trace).first(context.trace_count), trace.begin(),
                         DecodeNativeTracePosition);
  std::array<NativeTraceFrame, kNativeHostTraceCapacity> frames;
  const NativeTraceScope scope(execution, frames, trace);
  const auto observe = status == kNativeHostObserve || status == kNativeHostEnter;
  const auto result = observe ? static_cast<ExecutionStatus>(vela_native_v3_safepoint(&execution))
                              : static_cast<ExecutionStatus>(status);
  return HandleSafepointResult(execution, result);
}

ExecutionStatus ProcessEntrySafepoint(NativeExecution& execution, std::uint32_t function) {
  const TracePosition position{.function = function, .instruction = 0};
  NativeTraceFrame frame;
  const NativeTraceScope scope(execution, std::span(&frame, 1), std::span(&position, 1));
  const auto result = execution.isolate().native_control().ProcessSafepoint(&execution);
  return HandleSafepointResult(execution, result);
}

std::expected<Value, ExecutionStatus> CompleteInvocation(
    NativeExecution& execution,
    std::expected<Value, ExecutionStatus> result,
    const NativeFailureObserver* failure) {
  if (!result && failure != nullptr) {
    failure->capture(failure->context, execution, result.error());
  }
  return result;
}

}  // namespace

NativeArrayEntry::NativeArrayEntry(NativeInstance& instance,
                                   std::uint32_t function,
                                   const ArrayLayout& array,
                                   NativeHostEntry selected_host) noexcept
    : instance_(&instance),
      function_(function),
      array_(&array),
      host_(selected_host),
      barrier_(&instance.isolate().heap().barrier_state()),
      control_(&instance.isolate().native_control().state()) {
  const auto& image = instance.image();
  if (image.IsReloadable() || (image.function(function).flags & kNativeEnumResult) != 0) {
    host_ = nullptr;
  }
}

[[clang::noinline]] std::expected<Value, ExecutionStatus> NativeArrayEntry::Reject(
    std::span<const Value> input,
    const NativeExecution* parent,
    const NativeFailureObserver* failure,
    ExecutionStatus status) const {
  if (failure == nullptr) {
    return std::unexpected(status);
  }
  auto& instance = *instance_;
  const NativeRootScope roots(instance.isolate().heap(), input);
  NativeExecution execution(instance, parent);
  return CompleteInvocation(execution, std::unexpected(status), failure);
}

[[clang::noinline]] std::expected<Value, ExecutionStatus> NativeArrayEntry::InvokeWithCurrentStack(
    HeapObject& object,
    std::span<const Value> input,
    const NativeExecution* parent,
    const NativeFailureObserver* failure) const {
  const auto limit = CurrentNativeStackLimit();
  if (!limit) {
    return Reject(input, parent, failure, limit.error());
  }
  return InvokeHost(object, input, parent, failure, *limit);
}

// 真正执行资源只存在于此冷路径；观察完成后的输出直接返回，不能重放已完成的字段写入。
[[clang::noinline]] std::expected<Value, ExecutionStatus> NativeArrayEntry::Execute(
    std::span<const Value> input,
    const NativeExecution* parent,
    const NativeFailureObserver* failure,
    NativeHostContext* context,
    std::uint8_t status,
    const NativeValue* output) const {
  auto& instance = *instance_;
  const NativeRootScope roots(instance.isolate().heap(), input);
  NativeExecution execution(instance, parent);
  if (status != kNativeHostMiss) {
    const auto completed = MaterializeHostContext(execution, *context, status);
    if (completed != ExecutionStatus::Returned) {
      return CompleteInvocation(execution, std::unexpected(completed), failure);
    }
    if (status != kNativeHostEnter) {
      return DecodeNativeValue(*output);
    }
  } else if (control_->requests->Load(std::memory_order_relaxed) != 0) {
    // 活跃 GC 等入口守卫可直接选择普通执行；此时也必须先处理入口请求，禁止先执行首轮写入。
    const auto completed = ProcessEntrySafepoint(execution, function_);
    if (completed != ExecutionStatus::Returned) {
      return CompleteInvocation(execution, std::unexpected(completed), failure);
    }
  }
  const std::array arguments{EncodeNativeValue(input.front())};
  return CompleteInvocation(execution, InvokeNativeTarget(execution, function_, arguments),
                            failure);
}

[[clang::noinline]] std::expected<Value, ExecutionStatus> InvokeNativeEntry(
    NativeInstance& instance,
    std::uint32_t function,
    std::span<const Value> input,
    const NativeExecution* parent,
    const NativeFailureObserver* failure) {
  NativeExecution execution(instance, parent);
  return CompleteInvocation(execution, InvokeNativeEntry(execution, function, input), failure);
}

namespace {

std::expected<Value, ExecutionStatus> InvokeNativeValue(NativeExecution& execution,
                                                        HeapObject* callable,
                                                        std::span<const Value> arguments) {
  if (callable == nullptr) {
    return std::unexpected(ExecutionStatus::TypeError);
  }
  auto& heap = execution.isolate().heap();
  const auto value = Value::Object(callable);
  const NativeRootScope callable_root(heap, std::span(&value, 1));
  const auto& instance = execution.instance();
  if (arguments.empty()) {
    if (const auto target = FindSameInstanceNullary(instance, callable)) {
      return internal::InvokeNativeNullaryTarget(execution, *target->function, target->implicit);
    }
  }
  const auto callback = ResolveNativeInvocation(instance, callable);
  if (!callback) {
    return std::unexpected(callback.error());
  }
  if (callback->state == instance.state().front().AsObject()) {
    return InvokeResolvedNativeCallable(execution, *callback, arguments);
  }
  return InvokeCapturedCallable(execution, *callback, arguments);
}

}  // namespace

std::expected<Value, ExecutionStatus> InvokeNativeCallable(NativeExecution& execution,
                                                           Value callable,
                                                           std::span<const Value> arguments) {
  return InvokeNativeValue(execution, Heap::FindNominalObject(callable, NominalKind::Callable),
                           arguments);
}

std::expected<Value, ExecutionStatus> InvokeNativeGetter(NativeExecution& execution, Value getter) {
  return InvokeNativeValue(execution, getter.AsObjectOrNull(), {});
}

std::expected<Value, ExecutionStatus> internal::BoxNativeEnumResult(const NativeInstance& instance,
                                                                    std::uint32_t type,
                                                                    Value value) {
  return BoxDynamicValue(instance.isolate().heap(), value, instance.layouts().types[type]);
}

bool NativeCallableContract::HasRequiredParameters(std::size_t skipped) const {
  return std::ranges::any_of(parameters.subspan(skipped), [](const auto& parameter) {
    return !parameter.optional && !parameter.rest;
  });
}

FutureCallbacks NativeFutureCallbacks(const NativeInstance& instance) {
  const auto domain = Domain(instance);
  return {
      .resolve = [domain](Value callable) -> std::expected<FutureCallback, ExecutionStatus> {
        auto* function = Heap::FindNominalObject(callable, NominalKind::Callable);
        const auto callback = ResolveCallableInDomain(domain, function);
        if (!callback) {
          return std::unexpected(callback.error());
        }
        return FutureCallback{
            .arity = static_cast<std::uint32_t>(
                Heap::ClassOf(*function)->callable_type()->parameters.size()),
            .invoke =
                [isolate = domain.isolate, resolved = *callback,
                 callable](std::span<const Value> arguments) {
                  return InvokeFutureCallback(*isolate, resolved, callable, arguments);
                },
        };
      },
  };
}

Future CaptureNativeFutureCallbackFailure(NativeExecution& execution, ExecutionStatus status) {
  const auto failure = execution.HandleFailure(status);
  return FailedCallback(execution.isolate(), failure, execution.ExceptionPayload(),
                        execution.FailureDiagnostic(failure));
}

std::expected<Value, ExecutionStatus> ScheduleNativeTimer(const NativeInstance& instance,
                                                          AsyncOperation operation,
                                                          std::chrono::milliseconds duration,
                                                          Value callable,
                                                          TimerHandlePublication publication) {
  const auto periodic = operation == AsyncOperation::TimerPeriodic;
  if (!FutureScheduler::CanSchedule(duration) || (periodic && duration.count() == 0)) {
    return std::unexpected(ExecutionStatus::TypeError);
  }
  auto callback = ResolveNativeCallable(instance, callable);
  if (!callback) {
    return std::unexpected(callback.error());
  }
  if (!Heap::ClassOf(*callable.AsObject())->callable_type()->parameters.empty()) {
    return std::unexpected(ExecutionStatus::TypeError);
  }
  auto& isolate = instance.isolate();
  auto& scheduler = isolate.scheduler();
  if (publication == TimerHandlePublication::CancelImmediately) {
    // 这段连续操作不能进入事件泵，不需要为无法执行的回调建立异步根。
    scheduler.After(duration, {}).Cancel();
    return Value::Null();
  }
  auto& heap = isolate.heap();
  const auto interval = periodic ? duration : std::chrono::milliseconds::zero();
  if (publication == TimerHandlePublication::Discard) {
    if (duration.count() == 0 && scheduler.IsUnscoped()) {
      scheduler.PostManagedImmediateTimer(*callable.AsObject(), &InvokeImmediateTimer);
    } else {
      scheduler.PostOwnedTimer<NativeTimerCallback>(duration, interval, heap, callable, *callback);
    }
    return Value::Null();
  }
  const RootRange root(heap, &callable, 1, std::nullopt);
  auto* object = heap.AllocateTimer(Timer{});
  if (object == nullptr) {
    return std::unexpected(ExecutionStatus::OutOfMemory);
  }
  *Heap::GetTimer(*object) = scheduler.ScheduleOwnedTimer<NativeTimerCallback>(
      duration, interval, heap, callable, *callback);
  return Value::Object(object);
}

extern "C" std::uint8_t vela_native_v1_post_immediate_timer(NativeExecution* execution,
                                                            HeapObject* callable) {
  const auto& instance = execution->instance();
  auto& isolate = instance.isolate();
  const auto environment = FindCallableEnvironment(Domain(instance), callable);
  if (!environment) [[unlikely]] {
    return ToNativeStatus(environment.error());
  }
  if (!Heap::ClassOf(*callable)->callable_type()->parameters.empty()) [[unlikely]] {
    return ToNativeStatus(ExecutionStatus::TypeError);
  }
  auto& scheduler = isolate.scheduler();
  if (scheduler.IsUnscoped()) [[likely]] {
    scheduler.PostManagedImmediateTimer(*callable, &InvokeImmediateTimer);
  } else {
    NativeResolvedCallable callback;
    auto& state = **environment;
    BindNativeCallable(*callable, Heap::NativeProgram(state), state, callback);
    scheduler.PostOwnedTimer<NativeTimerCallback>({}, {}, isolate.heap(), Value::Object(callable),
                                                  callback);
  }
  return ToNativeStatus(ExecutionStatus::Returned);
}

extern "C" std::uint8_t vela_native_v1_call_indirect(NativeExecution* execution,
                                                     const NativeValue* callable,
                                                     NativeValue* arguments,
                                                     std::uint64_t count,
                                                     NativeValue* result) {
  const auto& instance = execution->instance();
  auto* object = DecodeNativeValue(*callable).AsObjectOrNull();
  const auto resolved = ResolveNativeInvocation(instance, object);
  if (!resolved) {
    return static_cast<std::uint8_t>(resolved.error());
  }
  // 闭包的 managed 环境已由调用方保根；同一实例不需要再登记程序根或切换上下文。
  if (resolved->state == instance.state().front().AsObject()) {
    return InvokeEncodedCallable(*execution, *resolved, arguments, count, result);
  }
  return InvokeCapturedEncodedCallable(*execution, *resolved, arguments, count, result);
}

namespace {

[[clang::noinline]] std::uint8_t InvokeGeneralNullary(NativeExecution* execution,
                                                      HeapObject* callable,
                                                      NativeNullaryDispatch dispatch,
                                                      NativeValue* result) {
  const auto& instance = execution->instance();
  const auto resolved = ResolveNativeInvocation(instance, callable);
  if (!resolved) {
    return ToNativeStatus(resolved.error());
  }
  NativeValue implicit;
  if (resolved->state == instance.state().front().AsObject()) {
    return InvokeEncodedCallable(*execution, *resolved, &implicit, 0, result, dispatch);
  }
  return InvokeCapturedEncodedCallable(*execution, *resolved, &implicit, 0, result, dispatch);
}

[[clang::always_inline]] std::uint8_t InvokeNullary(NativeExecution* execution,
                                                    HeapObject* callable,
                                                    NativeNullaryDispatch dispatch,
                                                    NativeValue* result) {
  if (const auto target = FindSameInstanceNullary(execution->instance(), callable)) {
    const auto output = dispatch == nullptr
                            ? target->function->nullary_entry(execution, target->implicit)
                            : dispatch(execution, target->implicit, target->index);
    return internal::StoreNativeResult(result, output);
  }
  return InvokeGeneralNullary(execution, callable, dispatch, result);
}

}  // namespace

extern "C" std::uint8_t vela_native_v1_call_nullary(NativeExecution* execution,
                                                    HeapObject* callable,
                                                    NativeValue* result) {
  return InvokeNullary(execution, callable, nullptr, result);
}

extern "C" std::uint8_t vela_native_v1_call_dispatched_nullary(NativeExecution* execution,
                                                               HeapObject* callable,
                                                               NativeNullaryDispatch dispatch,
                                                               NativeValue* result) {
  return InvokeNullary(execution, callable, dispatch, result);
}

extern "C" std::uint8_t vela_native_v1_call_virtual(NativeExecution* execution,
                                                    std::uint32_t selector,
                                                    const NativeValue* arguments,
                                                    std::uint64_t count,
                                                    NativeValue* result) {
  const auto& instance = execution->instance();
  const auto target = ResolveClosedVirtualTarget(instance, selector, DecodeNativeValue(*arguments));
  if (!target) {
    return static_cast<std::uint8_t>(target.error());
  }
  return instance.image().function(*target).entry(execution, arguments, count, result);
}

extern "C" std::uint8_t vela_native_v3_call_declaration(NativeExecution* execution,
                                                        std::uint64_t declaration,
                                                        const NativeValue* arguments,
                                                        std::uint64_t count,
                                                        NativeValue* result) {
  const auto& instance = execution->instance();
  auto& dispatch = *instance.dispatch();
  const auto target = dispatch.Resolve(DeclarationId{declaration});
  if (!target) {
    const auto status = target.error();
    return static_cast<std::uint8_t>(
        status == ExecutionStatus::TargetDeleted
            ? execution->HandleFailure(status, "declaration " + std::to_string(declaration) +
                                                   " was deleted in revision " +
                                                   std::to_string(dispatch.revision()))
            : status);
  }
  return InvokeResolvedDeclaration(execution, *target, arguments, count, result);
}

extern "C" std::uint8_t vela_native_v3_call_virtual(NativeExecution* execution,
                                                    std::uint64_t selector,
                                                    const NativeValue* arguments,
                                                    std::uint64_t count,
                                                    NativeValue* result) {
  const auto receiver = DecodeNativeValue(*arguments);
  const auto* layout = receiver.IsObject() ? Heap::ClassOf(*receiver.AsObject()) : nullptr;
  if (layout == nullptr) {
    return static_cast<std::uint8_t>(ExecutionStatus::TypeError);
  }
  auto& dispatch = *execution->instance().dispatch();
  const auto target = dispatch.ResolveVirtual(layout->nominal_type(), DeclarationId{selector});
  if (!target) {
    const auto status = target.error();
    return static_cast<std::uint8_t>(
        status == ExecutionStatus::TargetDeleted
            ? execution->HandleFailure(status, "virtual selector " + std::to_string(selector) +
                                                   " was deleted in revision " +
                                                   std::to_string(dispatch.revision()))
            : status);
  }
  return InvokeResolvedDeclaration(execution, *target, arguments, count, result);
}

}  // namespace vela::runtime
