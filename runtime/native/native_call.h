#pragma once

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <expected>
#include <optional>
#include <span>

#include "base/async_operation.h"
#include "base/callable.h"
#include "base/execution_status.h"
#include "runtime/async/future_composition.h"
#include "runtime/heap/heap.h"
#include "runtime/native/native_abi.h"
#include "runtime/native/native_control.h"
#include "runtime/native/native_image.h"
#include "runtime/native/native_instance.h"
#include "runtime/value/callable.h"
#include "runtime/value/object.h"
#include "runtime/value/value.h"

namespace vela::runtime {

struct BoundArguments;
enum class NativeArgumentPresence : std::uint8_t { Absent, Included };

// 同步借用捕获方；失败必须在本次独立执行仍持有异常根时完成所有权转移。
struct NativeFailureObserver final {
  void* context;
  void (*capture)(void*, NativeExecution&, ExecutionStatus);
};

namespace internal {
[[nodiscard]] inline HeapObject* MatchNativeArrayArgument(Value value,
                                                          const ArrayLayout& layout) noexcept {
  auto* object = value.AsObjectOrNull();
  return object != nullptr && Heap::ArrayTypeOf(*object) == &layout ? object : nullptr;
}
}  // namespace internal

// 捕获的实例保活函数描述和数组布局，并覆盖本适配器的寿命。
class NativeArrayEntry final {
 public:
  NativeArrayEntry(NativeInstance& instance,
                   std::uint32_t function,
                   const ArrayLayout& array,
                   NativeHostEntry selected_host) noexcept;

  // 有界入口成功时只构造小型上下文。普通执行和错误资源由冷路径拥有。
  [[nodiscard, clang::always_inline]] std::expected<Value, ExecutionStatus> Invoke(
      std::span<const Value> input,
      const NativeExecution* parent = nullptr,
      const NativeFailureObserver* failure = nullptr) const {
    if (input.size() != 1) [[unlikely]] {
      return Reject(input, parent, failure, ExecutionStatus::InvalidEntry);
    }
    auto* object = internal::MatchNativeArrayArgument(input.front(), *array_);
    if (object == nullptr) [[unlikely]] {
      return Reject(input, parent, failure, ExecutionStatus::InvalidCast);
    }
    if (host_ == nullptr || barrier_->phase != GcPhase::Idle) [[unlikely]] {
      return Execute(input, parent, failure, nullptr, kNativeHostMiss, nullptr);
    }
    const auto limit = CachedNativeStackLimit(*control_);
    if (limit == NativeControlState::kUnknownStackLimit) [[unlikely]] {
      return InvokeWithCurrentStack(*object, input, parent, failure);
    }
    return InvokeHost(*object, input, parent, failure, limit);
  }

 private:
  [[nodiscard, clang::always_inline]] std::expected<Value, ExecutionStatus> InvokeHost(
      HeapObject& object,
      std::span<const Value> input,
      const NativeExecution* parent,
      const NativeFailureObserver* failure,
      std::uintptr_t limit) const {
    NativeHostContext context{
        .program = &instance_->program(),
        .control = control_,
        .depth = parent == nullptr ? 0 : parent->frame_count(),
        .stack_limit = limit,
    };
    NativeValue output;
    const auto status = host_(&context, &object, &output);
    if (status == ToNativeStatus(ExecutionStatus::Returned)) [[likely]] {
      return DecodeNativeValue(output);
    }
    return Execute(input, parent, failure, &context, status, &output);
  }
  [[nodiscard]] std::expected<Value, ExecutionStatus> InvokeWithCurrentStack(
      HeapObject& object,
      std::span<const Value> input,
      const NativeExecution* parent,
      const NativeFailureObserver* failure) const;
  [[nodiscard]] std::expected<Value, ExecutionStatus> Reject(std::span<const Value> input,
                                                             const NativeExecution* parent,
                                                             const NativeFailureObserver* failure,
                                                             ExecutionStatus status) const;
  [[nodiscard]] std::expected<Value, ExecutionStatus> Execute(std::span<const Value> input,
                                                              const NativeExecution* parent,
                                                              const NativeFailureObserver* failure,
                                                              NativeHostContext* context,
                                                              std::uint8_t status,
                                                              const NativeValue* output) const;

  NativeInstance* instance_;
  std::uint32_t function_;
  const ArrayLayout* array_;
  NativeHostEntry host_;
  const GcBarrierState* barrier_;
  const NativeControlState* control_;
};

[[nodiscard]] std::expected<Value, ExecutionStatus> InvokeNativeEntry(
    NativeInstance& instance,
    std::uint32_t function,
    std::span<const Value> input,
    const NativeExecution* parent,
    const NativeFailureObserver* failure);

// 源实参与隐式接收者由调用方保根；适配器拥有缺省/rest 值、根槽和 ABI 缓冲，直到调用返回。
[[nodiscard]] std::expected<Value, ExecutionStatus> InvokeBoundNativeTarget(
    NativeExecution& execution,
    std::uint32_t function,
    const CallSignature& signature,
    const BoundArguments& bound,
    HeapObject& arguments,
    std::optional<Value> receiver,
    const NativeStructPlace* place = nullptr);
[[nodiscard]] std::expected<Value, ExecutionStatus> InvokeBoundNativeTarget(
    NativeExecution& execution,
    std::uint32_t function,
    const CallSignature& signature,
    const BoundArguments& bound,
    std::span<const Value> arguments,
    std::optional<Value> receiver,
    NativeArgumentPresence presence);

[[nodiscard]] std::expected<HeapObject*, ExecutionStatus> AllocateNativeCallable(
    NativeExecution& execution,
    const ClassLayout& layout,
    std::span<const Value> captures = {});
extern "C" std::uint8_t vela_native_v3_capture_receiver(NativeExecution* execution,
                                                        HeapObject* callable);

// 仅捕获 Isolate 与代码身份；回调的实例状态由 callable 的 managed 边保留。
[[nodiscard]] FutureCallbacks NativeFutureCallbacks(const NativeInstance& instance);
[[nodiscard]] Future CaptureNativeFutureCallbackFailure(NativeExecution& execution,
                                                        ExecutionStatus status);
enum class TimerHandlePublication : std::uint8_t { Publish, Discard, CancelImmediately };
extern "C" std::uint8_t vela_native_v1_post_immediate_timer(NativeExecution* execution,
                                                            HeapObject* callable);
[[nodiscard]] std::expected<Value, ExecutionStatus> ScheduleNativeTimer(
    const NativeInstance& instance,
    AsyncOperation operation,
    std::chrono::milliseconds duration,
    Value callable,
    TimerHandlePublication publication);

struct NativeResolvedCallable final {
  HeapObject* state = nullptr;
  ResolvedCallable target;
  const NativeFunctionDescription* function = nullptr;
};

[[nodiscard]] std::expected<NativeResolvedCallable, ExecutionStatus>
ResolveNativeMethod(const NativeInstance& caller, CallableTarget method, Value receiver);

[[nodiscard]] std::expected<NativeResolvedCallable, ExecutionStatus> ResolveNativeCallable(
    const NativeInstance& caller,
    Value callable);
// 供静态调用指令及响应式计算解析内部 getter；用户动态调用使用 ResolveNativeCallable。
[[nodiscard]] std::expected<NativeResolvedCallable, ExecutionStatus> ResolveNativeInvocation(
    const NativeInstance& caller,
    HeapObject* object);

// 调用者已保根函数值并进入其捕获版本。
[[nodiscard]] std::expected<Value, ExecutionStatus> InvokeResolvedNativeCallable(
    NativeExecution& execution,
    const NativeResolvedCallable& callback,
    std::span<const Value> arguments);

// 借用 callable 所保活版本的签名；调用者必须在使用期间保根 callable。
struct NativeCallableContract final {
  const CallSignature* signature = nullptr;
  std::span<const CallSignature::Parameter> parameters;
  std::span<const TypeConstraint> types;
  bool is_async = false;
  [[nodiscard]] bool HasRequiredParameters(std::size_t skipped = 0) const;
};

[[nodiscard]] std::expected<NativeCallableContract, ExecutionStatus> InspectNativeCallable(
    const NativeInstance& caller,
    Value callable);

[[nodiscard]] std::expected<Value, ExecutionStatus> InvokeNativeCallable(
    NativeExecution& execution,
    Value callable,
    std::span<const Value> arguments = {});

[[nodiscard]] std::expected<Value, ExecutionStatus> InvokeNativeGetter(NativeExecution& execution,
                                                                       Value getter);

// 公开命名/版本入口与 AOT 宿主包装共用参数检查；Value 参数在执行期间保根。
[[nodiscard]] std::expected<Value, ExecutionStatus> InvokeNativeEntry(NativeExecution& execution,
                                                                      std::uint32_t function,
                                                                      std::span<const Value> input);

namespace internal {

[[nodiscard]] std::expected<Value, ExecutionStatus>
BoxNativeEnumResult(const NativeInstance& instance, std::uint32_t type, Value value);

[[nodiscard]] inline std::expected<Value, ExecutionStatus> DecodeNativeCallResult(
    const NativeInstance& instance,
    const NativeFunctionDescription& target,
    const NativeValue& output,
    ExecutionStatus status) {
  if (status != ExecutionStatus::Returned) {
    return std::unexpected(status);
  }
  const auto value = DecodeNativeValue(output);
  return (target.flags & kNativeEnumResult) != 0
             ? BoxNativeEnumResult(instance, target.result_type, value)
             : std::expected<Value, ExecutionStatus>(value);
}

[[nodiscard]] inline std::expected<Value, ExecutionStatus> InvokeNativeNullaryTarget(
    NativeExecution& execution,
    const NativeFunctionDescription& target,
    HeapObject* implicit) {
  const auto output = target.nullary_entry(&execution, implicit);
  return DecodeNativeCallResult(execution.instance(), target, DecodeNativeNullaryValue(output),
                                static_cast<ExecutionStatus>(DecodeNativeNullaryStatus(output)));
}

}  // namespace internal

// 参数已经过调用点绑定与验证；返回 runtime 表示，enum 结果在此完成盒装。
// 小型适配层在调用点内联，消除中间 expected/Value 返回槽的封装与拷贝。
[[nodiscard, clang::always_inline]] inline std::expected<Value, ExecutionStatus> InvokeNativeTarget(
    NativeExecution& execution,
    const NativeFunctionDescription& target,
    std::span<const NativeValue> arguments) {
  const auto& instance = execution.instance();
  if (arguments.empty() && target.parameter_count == 0 && target.nullary_entry != nullptr) {
    // 零参数目标已有相同执行边界的宽结果入口，无需通用参数窗口及独立返回槽。
    return internal::InvokeNativeNullaryTarget(execution, target, nullptr);
  }
  NativeValue output;
  const auto status = static_cast<ExecutionStatus>(
      target.entry(&execution, arguments.data(), arguments.size(), &output));
  return internal::DecodeNativeCallResult(instance, target, output, status);
}

[[nodiscard, clang::always_inline]] inline std::expected<Value, ExecutionStatus> InvokeNativeTarget(
    NativeExecution& execution,
    std::uint32_t function,
    std::span<const NativeValue> arguments) {
  return InvokeNativeTarget(execution, execution.bound_functions().values()[function], arguments);
}

namespace internal {

[[nodiscard]] inline const NativeFunctionDescription* FindNamedNativeFunction(
    const NativeInstance& instance,
    std::uint32_t function) {
  const auto functions = instance.image().functions.values();
  if (function >= functions.size()) {
    return nullptr;
  }
  const auto& description = functions[function];
  return description.hidden_parameters == 0 ? &description : nullptr;
}

[[nodiscard]] inline std::expected<Value, ExecutionStatus> InvokeNamedNativeFunction(
    NativeExecution& execution,
    std::uint32_t function,
    const NativeFunctionDescription& description,
    std::span<const Value> arguments) {
  if (description.parameter_count == 0 && arguments.empty()) {
    // 无参数的命名入口已验证目标，无需构造闭包调用描述。
    return InvokeNativeTarget(execution, description, {});
  }
  return InvokeResolvedNativeCallable(
      execution, {.target = {.function = function}, .function = &description}, arguments);
}

}  // namespace internal

// 受信任的脚本驱动可调用内部声明；参数仍按真实签名校验并填充省略的可选实参。
[[nodiscard]] inline std::expected<Value, ExecutionStatus> InvokeNativeFunction(
    NativeExecution& execution,
    std::uint32_t function,
    std::span<const Value> arguments = {}) {
  const auto* description = internal::FindNamedNativeFunction(execution.instance(), function);
  if (description == nullptr) {
    return std::unexpected(ExecutionStatus::InvalidEntry);
  }
  return internal::InvokeNamedNativeFunction(execution, function, *description, arguments);
}

// 静态函数值的零参数调用直接借用 callable；调用点保持生成帧中的根与安全点。
extern "C" std::uint8_t vela_native_v1_call_nullary(NativeExecution* execution,
                                                    HeapObject* callable,
                                                    NativeValue* result);
extern "C" std::uint8_t vela_native_v1_call_dispatched_nullary(NativeExecution* execution,
                                                               HeapObject* callable,
                                                               NativeNullaryDispatch dispatch,
                                                               NativeValue* result);

// indirect 参数区首槽预留给闭包环境或绑定接收者；显式实参从第二槽开始。
extern "C" std::uint8_t vela_native_v1_call_indirect(NativeExecution* execution,
                                                     const NativeValue* callable,
                                                     NativeValue* arguments,
                                                     std::uint64_t count,
                                                     NativeValue* result);
extern "C" std::uint8_t vela_native_v1_call_virtual(NativeExecution* execution,
                                                    std::uint32_t selector,
                                                    const NativeValue* arguments,
                                                    std::uint64_t count,
                                                    NativeValue* result);
extern "C" std::uint8_t vela_native_v3_call_declaration(NativeExecution* execution,
                                                        std::uint64_t declaration,
                                                        const NativeValue* arguments,
                                                        std::uint64_t count,
                                                        NativeValue* result);
extern "C" std::uint8_t vela_native_v3_call_virtual(NativeExecution* execution,
                                                    std::uint64_t selector,
                                                    const NativeValue* arguments,
                                                    std::uint64_t count,
                                                    NativeValue* result);

}  // namespace vela::runtime
