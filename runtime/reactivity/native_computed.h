#pragma once

#include <cstdint>
#include <expected>
#include <optional>

#include "base/declaration.h"
#include "base/execution_status.h"
#include "runtime/reactivity/dependency_storage.h"
#include "runtime/reactivity/sources.h"
#include "runtime/value/value.h"

namespace vela::runtime {

class Isolate;
class Heap;
class NativeExecution;
struct HeapObject;
struct ReactiveObserver;
using BorrowedComputedEntry = std::uint8_t (*)(NativeExecution*,
                                               const void*,
                                               std::uint64_t,
                                               double*);

extern "C" std::uint8_t vela_native_v1_call_transient_computed(NativeExecution* execution,
                                                               const void* fields,
                                                               BorrowedComputedEntry getter,
                                                               std::uint64_t depth,
                                                               double* result);

extern "C" void vela_native_v1_bind_borrowed_computed(NativeExecution* execution,
                                                      HeapObject* cell,
                                                      HeapObject* receiver,
                                                      BorrowedComputedEntry entry,
                                                      std::uint32_t function) noexcept;

namespace reactive_internal {
// 借用不可变全局槽持有的数组和 getter 所属映像中的读取计划。
void BindGlobalSignalSum(Heap& heap, HeapObject& computation) noexcept;
}  // namespace reactive_internal

// 身份查找和通知边准备前补齐当前有序前缀；不分配或执行用户代码，每轮至多一次。
void MaterializeDependencyEpochs(Heap& heap, HeapObject& cell) noexcept;

[[nodiscard]] constexpr bool IsUncacheableReactiveFailure(ExecutionStatus status) noexcept {
  return status == ExecutionStatus::OutOfMemory || status == ExecutionStatus::ExecutionStopped ||
         status == ExecutionStatus::ExecutionTimedOut;
}

// 返回本次收集保活的依赖记录；无收集者时为空，刷新源后可直接确认该记录的版本。
[[nodiscard]] std::expected<ReactiveDependency*, ExecutionStatus>
RecordReactiveRead(Isolate& isolate, ReactiveSourceRecord& source, ReactiveDependencyKind kind);
[[nodiscard]] std::expected<void, ExecutionStatus>
RecordReactiveSignalRead(Isolate& isolate, HeapObject& owner, DeclarationId declaration);
// 编译器已证明固定脚本实例和非内联值字段；只复用已有有序依赖，不分配或进入安全点。
[[nodiscard]] std::optional<Value> TryReadFixedSignal(NativeExecution& execution,
                                                      HeapObject& owner,
                                                      DeclarationId declaration,
                                                      std::uint32_t slot) noexcept;
// 只复用成功缓存及已有的有序依赖；不分配、不调用用户代码，也不进入安全点。
[[nodiscard]] std::optional<Value> TryReadCachedComputed(NativeExecution& execution,
                                                         HeapObject& cell) noexcept;
[[nodiscard]] std::expected<Value, ExecutionStatus> ReadComputed(NativeExecution& execution,
                                                                 HeapObject& cell);
// 调用方已保根并完成所需的外层依赖登记；复用刷新，不重复登记根或收集外层读取。
[[nodiscard]] std::expected<Value, ExecutionStatus> RefreshComputed(NativeExecution& execution,
                                                                    HeapObject& cell);
// 只确认成功且本次不会发布新结果的普通 watch，可消费已绑定读取并执行计数更新。
[[nodiscard]] bool TryRefreshWatchResult(Isolate& isolate, ReactiveObserver& watch) noexcept;

extern "C" std::uint8_t vela_native_v1_try_read_ordered_double(NativeExecution* execution,
                                                               HeapObject* cell,
                                                               double* result) noexcept;

}  // namespace vela::runtime
