#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <expected>
#include <limits>
#include <optional>
#include <span>
#include <string_view>
#include <vector>

#include "base/execution_status.h"
#include "runtime/async/future.h"
#include "runtime/heap/heap.h"
#include "runtime/isolate/external_resources.h"
#include "runtime/native/native_context.h"
#include "runtime/native/native_stack.h"
#include "runtime/value/value.h"
#include "vela/error.h"

namespace vela::runtime {

class Isolate;
class NativeInstance;
struct NativeImage;
struct NativeFunctionDescription;
struct FutureDiagnostic;
struct FutureResult;
struct NativeCheckpoint;
struct NativeControlState;
struct CodeIdentity;
struct NativeProgramState;

enum class NativeFutureTypeIndex : std::uint32_t {};

template <class T>
struct NativeTable final {
  const T* data = nullptr;
  std::uint64_t size = 0;
  [[nodiscard]] std::span<const T> values() const noexcept { return {data, size}; }
};

inline constexpr std::uint32_t kNativeAbiVersion = 34;
inline constexpr std::size_t kNativeFrameAlignment = 16;
inline constexpr unsigned kNativeTraceInstructionBits = std::numeric_limits<std::uint32_t>::digits;

[[nodiscard]] constexpr std::uint8_t ToNativeStatus(ExecutionStatus status) noexcept {
  return static_cast<std::uint8_t>(status);
}

[[nodiscard]] constexpr std::uint8_t ToNativeStatus(
    std::expected<void, ExecutionStatus> result) noexcept {
  return ToNativeStatus(result ? ExecutionStatus::Returned : result.error());
}

// 函数与指令编号属于当前执行持有的 NativeImage；异常保存前解析成独立的源码诊断。
struct TracePosition final {
  std::uint32_t function = 0;
  std::uint32_t instruction = 0;
};

[[nodiscard]] constexpr std::uint64_t EncodeNativeTracePosition(TracePosition position) noexcept {
  return (static_cast<std::uint64_t>(position.function) << kNativeTraceInstructionBits) |
         position.instruction;
}

[[nodiscard]] constexpr TracePosition DecodeNativeTracePosition(std::uint64_t position) noexcept {
  return {
      .function = static_cast<std::uint32_t>(position >> kNativeTraceInstructionBits),
      .instruction = static_cast<std::uint32_t>(position),
  };
}

inline constexpr std::size_t kNativeHostTraceCapacity = 8;
inline constexpr std::uint8_t kNativeHostEnter = 253;
inline constexpr std::uint8_t kNativeHostObserve = 254;
inline constexpr std::uint8_t kNativeHostMiss = 255;

// 有界入口独占本次上下文；它不是 NativeExecution，也不能传给普通运行时入口。
// 只登记失败链或返回位置；读取追踪数组时以 trace_count 为准。
struct NativeHostContext final {
  NativeProgramState* program = nullptr;
  const NativeControlState* control = nullptr;
  std::uint64_t depth = 0;
  std::uintptr_t stack_limit = 0;
  std::uint32_t trace_count = 0;
  std::array<std::uint64_t, kNativeHostTraceCapacity> trace{};
};

inline constexpr std::size_t kNativeValueBytes = 16;

enum class NativeValueKind : std::uint8_t {
  Null,
  Boolean,
  Integer,
  Double,
  Object,
  String,
  // 仅命名同步 struct 方法的内部接收者；不进入 Value、GC 根或宿主参数。
  StructPlace,
};

// 仅跨宿主包装边界使用；编译单元内部的参数和局部值保持类型化。
struct NativeValue final {
  std::uint64_t payload = 0;
  NativeValueKind kind = NativeValueKind::Null;
  std::uint8_t reserved_byte = 0;
  std::uint16_t reserved_half = 0;
  std::uint32_t reserved_word = 0;
};
static_assert(sizeof(NativeValue) == kNativeValueBytes);

// 零参数入口用 Clang 的 128 位整数返回 ABI；低半部保留完整载荷，
// 高半部依次保存 kind 与 status，避免调用方提供单独的结果槽。
using NativeNullaryResult = unsigned __int128;
inline constexpr unsigned kNativeNullaryPayloadBits = std::numeric_limits<std::uint64_t>::digits;
inline constexpr unsigned kNativeNullaryKindBits = std::numeric_limits<std::uint8_t>::digits;

[[nodiscard]] constexpr NativeValue DecodeNativeNullaryValue(NativeNullaryResult result) noexcept {
  return {
      .payload = static_cast<std::uint64_t>(result),
      .kind = static_cast<NativeValueKind>(
          static_cast<std::uint8_t>(result >> kNativeNullaryPayloadBits)),
  };
}

[[nodiscard]] constexpr std::uint8_t DecodeNativeNullaryStatus(
    NativeNullaryResult result) noexcept {
  return static_cast<std::uint8_t>(result >> (kNativeNullaryPayloadBits + kNativeNullaryKindBits));
}

// 仅在本次原生访问内借用，调用者在下一次安全点前消费；对象字段迁移会使其失效。
struct NativeStructField final {
  std::byte* payloads = nullptr;
  std::byte* kinds = nullptr;
};

// 与生成代码的同步 struct 位置描述符共用布局。上下文只借用当前原生调用帧，
// 回调每次重新解析存储，不把元素或字段数据地址跨安全点保存。
struct NativeStructPlace final {
  using Access = std::uint8_t (*)(NativeExecution*, void*, std::byte*) noexcept;
  Access read;
  Access write;
  void* context;
};

struct NativeFrameSize final {
  std::size_t root_count = 0;
  std::size_t storage_bytes = 0;
};

// 仅借用当前资源帧，直到 frame_release；嵌套调用不改变外层帧的地址。
struct NativeFrameAccess final {
  Value* roots = nullptr;
  void* storage = nullptr;
};

struct NativeDebugValue final {
  NativeValue value;
  std::uint8_t available = 0;
};

// 逻辑栈由生成代码的原生栈持有；资源帧独立按需构造。
struct NativeTraceFrame final {
  TracePosition position;
  NativeTraceFrame* previous = nullptr;
  const NativeImage* image = nullptr;
  NativeCheckpoint* checkpoint = nullptr;
  const NativeDebugValue* debug_values = nullptr;
  std::uint64_t debug_count = 0;
};

class NativeFrame final {
 public:
  NativeFrame(Isolate& isolate, NativeFrameSize size) noexcept;
  ~NativeFrame();
  NativeFrame(const NativeFrame&) = delete;
  NativeFrame& operator=(const NativeFrame&) = delete;
  NativeFrame(NativeFrame&&) = delete;
  NativeFrame& operator=(NativeFrame&&) = delete;

  [[nodiscard]] std::span<Value> roots() noexcept { return roots_; }
  [[nodiscard]] bool IsAllocated() const noexcept {
    return allocation_ != nullptr || allocation_bytes_ == 0;
  }
  [[nodiscard]] void* storage() const noexcept { return storage_; }

 private:
  std::span<Value> roots_;
  RootRange root_range_{std::nullopt};
  std::size_t allocation_bytes_ = 0;
  void* allocation_ = nullptr;
  void* storage_ = nullptr;
};

// 仅消费由编译器或运行时按 NativeValue 契约构造的值，不验证任意外部位模式。
[[nodiscard]] inline NativeValue EncodeNativeValue(Value value) noexcept {
  NativeValue result;
  // NativeMemoryLayout 断言两种表示的载荷和标签布局一致；不复制 Value 的尾部 padding。
  std::memcpy(&result, &value, offsetof(NativeValue, kind) + sizeof(NativeValueKind));
  return result;
}

[[nodiscard]] inline Value DecodeNativeValue(const NativeValue& value) noexcept {
  Value result;
  std::memcpy(&result, &value, offsetof(NativeValue, kind) + sizeof(NativeValueKind));
  return result;
}

namespace internal {

inline std::uint8_t StoreNativeResult(NativeValue* output, NativeNullaryResult result) noexcept {
  const auto status = DecodeNativeNullaryStatus(result);
  if (status == ToNativeStatus(ExecutionStatus::Returned)) {
    *output = DecodeNativeNullaryValue(result);
  }
  return status;
}

// 只在成功时写入 ABI 输出；失败保留原错误类别及调用方的输出槽。
inline std::uint8_t StoreNativeResult(NativeValue* output,
                                      std::expected<Value, ExecutionStatus> result) {
  if (!result) {
    return ToNativeStatus(result.error());
  }
  *output = EncodeNativeValue(*result);
  return ToNativeStatus(ExecutionStatus::Returned);
}

}  // namespace internal

// 每次执行独占；宿主 NativeContext 与执行共用 Isolate 和生命周期。
// Isolate 必须晚于此对象销毁，所有操作发生在 Isolate 所属线程。
class NativeExecution final {
 public:
  explicit NativeExecution(NativeInstance& instance) noexcept;
  // parent 只借用同步重入的外层执行；其逻辑帧必须覆盖此对象的整个生命周期。
  NativeExecution(NativeInstance& instance, const NativeExecution* parent) noexcept;
  // 调度器 pump 的 Execution 登记覆盖整个恢复调用。
  [[nodiscard]] static NativeExecution ResumeInScheduler(NativeInstance& instance) noexcept;
  ~NativeExecution();
  NativeExecution(const NativeExecution&) = delete;
  NativeExecution& operator=(const NativeExecution&) = delete;
  NativeExecution(NativeExecution&&) = delete;
  NativeExecution& operator=(NativeExecution&&) = delete;

  // 实际入口已经检查深度；延迟登记不得清理被调用方刚产生的异常。
  void MaterializeFrame(NativeTraceFrame& frame, std::uint32_t function) noexcept;
  void Exit() noexcept;
  // 替换当前逻辑帧；物理返回路径继续持有其根。
  [[nodiscard]] std::uint8_t Recover(NativeCheckpoint& checkpoint, void* result) noexcept;
  [[nodiscard]] NativeInstance& instance() const noexcept { return *binding_.instance; }
  [[nodiscard]] const NativeTable<NativeFunctionDescription>& bound_functions() const noexcept {
    return binding_.functions;
  }
  [[nodiscard]] Isolate& isolate() const noexcept { return context_.isolate(); }
  [[nodiscard]] NativeContext& context() noexcept { return context_; }
  [[nodiscard]] std::uintptr_t stack_limit() const noexcept { return stack_limit_; }
  [[nodiscard]] std::uint8_t GrowStack(NativeStackContinuation entry, void* argument) noexcept;
  [[nodiscard]] const NativeControlState& control_state() const noexcept { return *control_state_; }
  [[nodiscard]] const NativeTraceFrame* current_frame() const noexcept { return current_frame_; }
  [[nodiscard]] std::size_t frame_count() const noexcept { return frame_count_; }
  [[nodiscard]] std::uint32_t* current_instruction() noexcept {
    return &current_frame_->position.instruction;
  }
  [[nodiscard]] ExecutionStatus HandleFailure(ExecutionStatus status,
                                              std::string_view message = {},
                                              std::span<const Value> roots = {});
  [[nodiscard]] ExecutionStatus HandleLeafFailure(TracePosition position,
                                                  ExecutionStatus status,
                                                  std::span<const Value> roots);
  [[nodiscard]] FutureDiagnostic Diagnostic(ExecutionStatus status, std::string_view message) const;
  [[nodiscard]] std::vector<FutureTraceFrame> CaptureTrace() const;
  [[nodiscard]] const FutureDiagnostic& ExceptionDiagnostic() const;
  // 未发布异常时返回空载荷与给定状态；不捕获第二份原生栈。
  [[nodiscard]] Value ExceptionPayload() const noexcept;
  [[nodiscard]] FutureDiagnostic FailureDiagnostic(ExecutionStatus status) const;
  [[nodiscard]] ExecutionStatus RestoreFutureError(const FutureResult& completion);
  [[nodiscard]] ExecutionStatus RestoreHostError(vela::Error error);
  void AbortWithOutOfMemory() noexcept;
  [[nodiscard]] ExecutionStatus Throw(Value payload);
  [[nodiscard]] ExecutionStatus Rethrow(Value exception) noexcept;
  [[nodiscard]] ExecutionStatus RestoreFailure(ExecutionStatus status, Value exception) noexcept;
  [[nodiscard]] Value TakeException() noexcept;
  // 仅在所有脚本帧退出后开始独立调用；物理栈预算和实例注册仍覆盖本次借用。
  void ResetInvocation() noexcept {
    if (!pending_exception_.IsNull()) {
      static_cast<void>(TakeException());
    }
    exception_allocation_failed_ = false;
  }
  [[nodiscard]] bool HasException() const noexcept {
    return !exception_allocation_failed_ && !pending_exception_.IsNull();
  }

 private:
  friend class NativeInstanceScope;
  friend class NativeDispatch;
  friend struct NativeMemoryLayout;
  enum class Registration : std::uint8_t { Own, Scheduler };
  NativeExecution(NativeInstance& instance,
                  const NativeExecution* parent,
                  Registration registration) noexcept;
  // 一个执行可以临时进入另一闭包所属的实例。程序状态和函数表随实例一起绑定和恢复。
  struct Binding final {
    explicit Binding(NativeInstance& owner) noexcept;
    NativeInstance* instance;
    NativeProgramState* program;
    NativeTable<NativeFunctionDescription> functions;
  };
  Binding binding_;
  NativeContext context_;
  NativeControlState* control_state_;
  const GcBarrierState* barrier_state_;
  NativeStackRoots** stack_roots_;
  // 入栈和出栈成对写入帧指针与深度；对齐后生成的成对存储不会跨越对齐边界。
  alignas(kNativeFrameAlignment) NativeTraceFrame* current_frame_ = nullptr;
  std::size_t frame_count_ = 0;
  std::size_t base_frame_count_ = 0;
  std::uintptr_t stack_limit_ = 0;
  ExecutionStatus stack_status_ = ExecutionStatus::NativeFailure;
  Value pending_exception_;
  // 成功执行没有异常根；仅在异常封套发布后登记，到移交或执行结束时释放。
  RootRange exception_root_{std::nullopt};
  bool exception_allocation_failed_ = false;
  ExternalResource execution_resource_;
  NativeExecution* version_next_ = nullptr;
  NativeExecution** version_previous_link_ = nullptr;

  [[nodiscard]] ExecutionStatus CreateException(Value payload,
                                                ExecutionStatus status,
                                                std::string_view message);
  void SetException(Value exception) noexcept;
};

// positions 按栈顶到栈底排列；调用者的 frames 存储必须覆盖整个作用域。
class NativeTraceScope final {
 public:
  NativeTraceScope(NativeExecution& execution,
                   std::span<NativeTraceFrame> frames,
                   std::span<const TracePosition> positions) noexcept;
  ~NativeTraceScope();
  NativeTraceScope(const NativeTraceScope&) = delete;
  NativeTraceScope& operator=(const NativeTraceScope&) = delete;
  NativeTraceScope(NativeTraceScope&&) = delete;
  NativeTraceScope& operator=(NativeTraceScope&&) = delete;

 private:
  NativeExecution* execution_;
  std::size_t count_;
};

[[nodiscard]] bool CanReenterNativeProgram(const NativeExecution* parent,
                                           const CodeIdentity& identity) noexcept;

// 切换到闭包创建时的实例；调用深度、根和异常仍属于同一次逻辑执行。
class NativeInstanceScope final {
 public:
  NativeInstanceScope(NativeExecution& execution, NativeInstance& instance) noexcept;
  ~NativeInstanceScope();
  NativeInstanceScope(const NativeInstanceScope&) = delete;
  NativeInstanceScope& operator=(const NativeInstanceScope&) = delete;
  NativeInstanceScope(NativeInstanceScope&&) = delete;
  NativeInstanceScope& operator=(NativeInstanceScope&&) = delete;

 private:
  NativeExecution* execution_;
  NativeInstance* previous_;
};

// 版本化符号使错误 ABI 的静态产物在链接时即被拒绝。
extern "C" std::uint8_t vela_native_v1_frame_storage(NativeExecution* execution,
                                                     std::uint64_t root_count,
                                                     std::uint64_t storage_bytes,
                                                     NativeFrame* frame,
                                                     NativeFrameAccess* access) noexcept;
extern "C" void vela_native_v1_frame_release(NativeFrame* frame) noexcept;
extern "C" void vela_native_v1_roots_exit(RootRange* range) noexcept;
extern "C" void vela_native_v1_roots_attach(NativeExecution* execution,
                                            const void* values,
                                            std::uint64_t count,
                                            std::uint64_t stride,
                                            RootRange* range) noexcept;
// 无成功路径安全点的叶函数在失败时临时登记活动根和逻辑帧。
// position 的高 32 位是函数编号，低 32 位是指令编号，与宿主字节序无关。
extern "C" std::uint8_t vela_native_v2_leaf_failure(NativeExecution* execution,
                                                    std::uint64_t position,
                                                    std::uint8_t status,
                                                    const Value* roots,
                                                    std::uint64_t root_count);
extern "C" std::uint8_t vela_native_v1_forwarded_leaf_failure(NativeExecution* execution,
                                                              ExecutionStatus status,
                                                              std::uint64_t failure,
                                                              std::uint64_t call);
extern "C" std::uint8_t vela_native_v1_failure(NativeExecution* execution, std::uint8_t status);
extern "C" std::uint8_t vela_native_v1_unrooted_failure(NativeExecution* execution,
                                                        std::uint8_t status,
                                                        const Value* roots,
                                                        std::uint64_t root_count);
extern "C" std::uint8_t vela_native_v1_has_exception(NativeExecution* execution) noexcept;
extern "C" void vela_native_v1_catch(NativeExecution* execution, NativeValue* result) noexcept;
extern "C" void vela_native_v1_exception_value(const NativeValue* exception,
                                               NativeValue* result) noexcept;
extern "C" std::uint8_t vela_native_v1_throw(NativeExecution* execution,
                                             const NativeValue* payload);
extern "C" std::uint8_t vela_native_v1_rethrow(NativeExecution* execution,
                                               const NativeValue* exception) noexcept;

}  // namespace vela::runtime
