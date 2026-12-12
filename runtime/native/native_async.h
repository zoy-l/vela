#pragma once

#include <cstddef>
#include <cstdint>
#include <expected>
#include <span>

#include "base/execution_status.h"
#include "runtime/async/future.h"
#include "runtime/native/native_abi.h"
#include "runtime/native/native_image.h"
#include "runtime/value/value.h"

namespace vela::runtime {

class NativeSuspendedFrame;
// 固定 ABI 视图；存储由整次 async 激活持有，恢复调用只借用完成结果。
struct NativeResumeState final {
  Value* saved = nullptr;
  const FutureResult* failure = nullptr;
  NativeSuspendedFrame* frame = nullptr;
  std::uint32_t instruction = 0;
  Future* output = nullptr;
  Value value;
};
using NativeResumeEntry = std::uint8_t (*)(NativeExecution*, NativeResumeState*) noexcept;

// completion 保持 32 位，与生成的 LLVM await.plan 的 i32 字段一致。
enum class NativeAwaitCompletion : std::uint32_t { Resume, ConstantInteger };

struct NativeManagedAwaitPlan final {
  NativeResumeEntry resume = nullptr;
  std::uint64_t position = 0;
  std::uint32_t saved = 0;
  NativeAwaitCompletion completion = NativeAwaitCompletion::Resume;
  std::int64_t integer = 0;
  std::uint64_t stack_reservation = 0;
};

extern "C" HeapObject* vela_native_v1_new_completer(NativeExecution* execution, std::uint32_t type);
extern "C" HeapObject* vela_native_v1_new_cancellation_token(NativeExecution* execution);
extern "C" void vela_native_v1_cancel_token(HeapObject* object) noexcept;
extern "C" std::uint8_t vela_native_v1_token_is_cancelled(HeapObject* object) noexcept;
extern "C" HeapObject* vela_native_v1_completer_future(NativeExecution* execution,
                                                       HeapObject* producer);
extern "C" std::uint8_t vela_native_v1_complete_integer(HeapObject* producer, std::int64_t value);

inline constexpr std::size_t kNativeFoldedAsyncTraceCapacity = 16;

struct NativeFoldedQueueEffect final {
  std::uint32_t microtasks = 0;
  std::uint32_t checkpoints = 0;
};

struct NativeFoldedAsyncStep final {
  NativeTable<TracePosition> trace;
  NativeFoldedQueueEffect queued;
};

struct NativeFoldedAsyncPlan final {
  NativeTable<NativeFoldedAsyncStep> steps;
  std::int64_t value = 0;
  std::uint32_t function = 0;
  NativeFoldedQueueEffect initial;
  std::uint32_t maximum_depth = 0;
  bool has_linear_microtasks = false;
};

enum class NativeFoldedTimerPurpose : std::uint8_t { Wait, Timeout };

struct NativeFoldedTimerAsyncPlan final {
  const NativeFoldedAsyncPlan* schedule = nullptr;
  NativeTable<TracePosition> result_safepoints;
  NativeFoldedTimerPurpose purpose = NativeFoldedTimerPurpose::Wait;
};

extern "C" std::uint8_t vela_native_v1_folded_async(NativeExecution* execution,
                                                    const NativeFoldedAsyncPlan* plan,
                                                    HeapObject** result);
extern "C" std::uint8_t vela_native_v1_folded_timer_async(NativeExecution* execution,
                                                          const NativeFoldedTimerAsyncPlan* plan,
                                                          HeapObject** result);

[[nodiscard]] std::expected<Value, ExecutionStatus> ExecuteNativeDynamicAsync(
    NativeExecution& execution,
    std::span<const Value> arguments);

extern "C" std::uint8_t vela_native_v1_bind_future_type(NativeExecution* execution,
                                                        HeapObject* object,
                                                        std::uint64_t type) noexcept;

extern "C" std::uint8_t vela_native_v1_new_future(NativeExecution* execution,
                                                  const NativeValue* payload,
                                                  std::uint8_t error,
                                                  NativeValue* result);
extern "C" std::uint8_t vela_native_v1_sleep(NativeExecution* execution,
                                             std::int64_t milliseconds,
                                             NativeValue* result);
extern "C" std::uint8_t vela_native_v1_async_call(NativeExecution* execution,
                                                  std::uint32_t operation,
                                                  const NativeValue* arguments,
                                                  NativeValue* result);
extern "C" std::uint8_t vela_native_v1_future_then(NativeExecution* execution,
                                                   HeapObject* receiver,
                                                   HeapObject* callback,
                                                   HeapObject* on_error,
                                                   std::uint32_t error_type,
                                                   NativeFutureTypeIndex output_type,
                                                   HeapObject** result);
extern "C" std::uint8_t vela_native_v1_chain_then(NativeExecution* execution,
                                                  HeapObject* receiver,
                                                  HeapObject* callback,
                                                  std::uint32_t error_type,
                                                  NativeFutureTypeIndex output_type,
                                                  HeapObject** result);
extern "C" std::uint8_t vela_native_v1_schedule_cancelled_timer(NativeExecution* execution,
                                                                const NativeValue* arguments);
extern "C" std::uint8_t vela_native_v1_async_return(NativeExecution* execution,
                                                    std::uint32_t function,
                                                    const NativeValue* payload,
                                                    NativeValue* result);
extern "C" std::uint8_t vela_native_v1_async_error(NativeExecution* execution,
                                                   std::uint32_t function,
                                                   NativeValue* result);
extern "C" std::uint8_t vela_native_v1_suspend(NativeExecution* execution,
                                               std::uint32_t function,
                                               NativeResumeEntry entry,
                                               std::uint32_t instruction,
                                               const NativeValue* awaited_value,
                                               const NativeValue* saved_values,
                                               std::uint64_t count,
                                               std::uint64_t capacity,
                                               NativeValue* result);
extern "C" std::uint8_t vela_native_v1_suspend_managed(NativeExecution* execution,
                                                       const NativeManagedAwaitPlan* plan,
                                                       HeapObject* source,
                                                       const NativeValue* saved,
                                                       HeapObject** result);
extern "C" std::uint8_t vela_native_v1_suspend_sleep(NativeExecution* execution,
                                                     std::uint32_t function,
                                                     NativeResumeEntry entry,
                                                     std::uint32_t instruction,
                                                     const NativeValue* saved,
                                                     std::uint64_t count,
                                                     NativeValue* result,
                                                     std::uint64_t capacity);
extern "C" std::uint8_t vela_native_v1_suspend_sleep_integer_field(NativeExecution* execution,
                                                                   std::uint32_t function,
                                                                   NativeResumeEntry entry,
                                                                   std::uint32_t instruction,
                                                                   HeapObject* capture,
                                                                   NativeValue* result);
extern "C" void vela_native_v1_resuspend(NativeResumeState* state,
                                         std::uint32_t instruction,
                                         const NativeValue* awaited_value,
                                         const NativeValue* saved_values,
                                         std::uint64_t count);
extern "C" std::uint8_t vela_native_v1_scalar_await_return(NativeExecution* execution,
                                                           std::uint32_t function,
                                                           NativeResumeEntry entry,
                                                           std::uint32_t instruction,
                                                           const NativeValue* source,
                                                           NativeValue* result);
extern "C" std::uint8_t vela_native_v1_resume_return(NativeExecution* execution,
                                                     NativeResumeState* state,
                                                     std::uint32_t function,
                                                     const NativeValue* payload);
extern "C" void vela_native_v1_resume_integer(NativeResumeState* state, std::int64_t value);
extern "C" std::uint8_t vela_native_v1_resume_outcome(NativeExecution* execution,
                                                      NativeResumeState* state,
                                                      NativeValue* result);

}  // namespace vela::runtime
