#pragma once

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <string_view>
#include <type_traits>

#include "runtime/heap/array_storage.h"
#include "runtime/heap/heap.h"
#include "runtime/heap/instance_storage.h"
#include "runtime/heap/mutable_string_storage.h"
#include "runtime/native/native_abi.h"
#include "runtime/native/native_context.h"
#include "runtime/native/native_control.h"
#include "runtime/native/native_image.h"
#include "runtime/native/native_instance.h"
#include "runtime/native/native_program_state.h"
#include "runtime/strings/string.h"
#include "runtime/value/object.h"
#include "runtime/value/value.h"

namespace vela::runtime {

// 编译器和运行时使用同一组 C++ 布局事实；生成代码不得复制对象头或猜标准库布局。
// NativeRuntimeAbiIdentity 已包含这些构建输入，旧产物不能与改变布局的运行时混用。
struct NativeMemoryLayout final {
  static constexpr auto kValuePayload = offsetof(Value, payload_);
  static constexpr auto kValueKind = offsetof(Value, kind_);
  static constexpr auto kObjectLength = offsetof(HeapObject, length);
  static constexpr auto kObjectAllocationSize = offsetof(HeapObject, allocation_size);
  static constexpr auto kStringLength = offsetof(HeapObject, auxiliary_length);
  static constexpr auto kStringData = offsetof(StringObject, data_);
  static constexpr auto kRegExpMatchStart = offsetof(HeapObject, length);
  static constexpr auto kRegExpMatchEnd = offsetof(HeapObject, auxiliary_length);
  static constexpr auto kObjectFieldCount = offsetof(HeapObject, auxiliary_length);
  static constexpr auto kObjectNativePayload = offsetof(HeapObject, type_metadata);
  static constexpr auto kInlineObjectFields = kObjectNativePayload;
  static constexpr auto kObjectInlineFieldOffset = offsetof(HeapObject, inline_field_offset);
  static constexpr auto kObjectLayout = offsetof(HeapObject, layout);
  static constexpr auto kObjectMarkBit = offsetof(HeapObject, mark_bit);
  static constexpr auto kClassId = offsetof(ClassLayout, id_);
  static constexpr auto kArrayData = sizeof(HeapObject) + offsetof(internal::ArrayStorage, data);
  static constexpr auto kArrayCapacity =
      sizeof(HeapObject) + offsetof(internal::ArrayStorage, capacity);
  static constexpr auto kArrayMutation =
      sizeof(HeapObject) + offsetof(internal::ArrayStorage, mutation);
  static constexpr auto kArrayIntegerRange =
      sizeof(HeapObject) + offsetof(internal::ArrayStorage, integer_range);
  static constexpr unsigned kArrayIntegerRangeBits =
      std::numeric_limits<std::underlying_type_t<internal::IntegerArrayRange>>::digits;
  static constexpr auto kExecutionFrame = offsetof(NativeExecution, current_frame_);
  static constexpr auto kExecutionDepth = offsetof(NativeExecution, frame_count_);
  static constexpr auto kExecutionBaseDepth = offsetof(NativeExecution, base_frame_count_);
  static constexpr auto kExecutionStackLimit = offsetof(NativeExecution, stack_limit_);
  static constexpr auto kExecutionStackStatus = offsetof(NativeExecution, stack_status_);
  static constexpr auto kExecutionInstance =
      offsetof(NativeExecution, binding_) + offsetof(NativeExecution::Binding, instance);
  static constexpr auto kExecutionProgram =
      offsetof(NativeExecution, binding_) + offsetof(NativeExecution::Binding, program);
  static constexpr auto kExecutionContext = offsetof(NativeExecution, context_);
  static constexpr auto kHostProgram = offsetof(NativeHostContext, program);
  static constexpr auto kHostControl = offsetof(NativeHostContext, control);
  static constexpr auto kHostDepth = offsetof(NativeHostContext, depth);
  static constexpr auto kHostStackLimit = offsetof(NativeHostContext, stack_limit);
  static constexpr auto kHostTraceCount = offsetof(NativeHostContext, trace_count);
  static constexpr auto kHostTrace = offsetof(NativeHostContext, trace);
  static constexpr auto kContextHandles = offsetof(NativeContext, handles_);
  static constexpr auto kBorrowedStringViewBytes = sizeof(std::string_view);
  static constexpr auto kMutableStringData =
      sizeof(HeapObject) + offsetof(internal::MutableStringStorage, data);
  static constexpr auto kMutableStringCapacity =
      sizeof(HeapObject) + offsetof(internal::MutableStringStorage, capacity);
  static constexpr auto kMapLookupBytes = sizeof(Heap::MapLookup);
  static constexpr auto kMapLookupIntegerValue = offsetof(Heap::MapLookup, integer_value);
  static constexpr auto kExecutionControlState = offsetof(NativeExecution, control_state_);
  static constexpr auto kExecutionBarrierState = offsetof(NativeExecution, barrier_state_);
  static constexpr auto kExecutionStackRoots = offsetof(NativeExecution, stack_roots_);
  static constexpr auto kExecutionException = offsetof(NativeExecution, pending_exception_);
  static constexpr auto kExecutionExceptionAllocationFailed =
      offsetof(NativeExecution, exception_allocation_failed_);
  static constexpr auto kProgramImage = offsetof(NativeProgramState, image);
  static constexpr auto kProgramCurrentPublication =
      offsetof(NativeProgramState, is_current_publication);
  static constexpr auto kProgramImports = offsetof(NativeProgramState, imports);
  static constexpr auto kProgramHostTarget = offsetof(NativeProgramState, host_target);
  static constexpr unsigned kHostTargetBits =
      std::numeric_limits<std::underlying_type_t<NativeHostTarget>>::digits;
  static constexpr auto kProgramReflectionTypeCache =
      offsetof(NativeProgramState, reflection_type_cache);
  static constexpr auto kProgramDirectFieldLayouts =
      offsetof(NativeProgramState, direct_field_layouts);
  static constexpr auto kInstanceAnchor = offsetof(NativeInstance, anchor_);
  static constexpr auto kProgramGlobalStates = offsetof(NativeProgramState, global_states);
  static constexpr auto kProgramGlobalValues = offsetof(NativeProgramState, global_values);
  static constexpr auto kProgramGlobalCaches = offsetof(NativeProgramState, global_caches);
  static constexpr auto kProgramGlobals =
      offsetof(NativeProgramState, values) + (sizeof(Value) * NativeProgramState::kGlobals);
  static constexpr auto kProgramConstants =
      offsetof(NativeProgramState, values) + (sizeof(Value) * NativeProgramState::kConstants);
  static constexpr auto kFrameRoots = offsetof(NativeFrameAccess, roots);
  static constexpr auto kFrameStorage = offsetof(NativeFrameAccess, storage);
};

static_assert(std::is_standard_layout_v<HeapObject>);
static_assert(std::is_standard_layout_v<ClassLayout>);
static_assert(std::is_standard_layout_v<InstanceStorage>);
static_assert(std::is_standard_layout_v<NativeFieldCache>);
static_assert(std::is_standard_layout_v<NativeGlobalCache>);
static_assert(std::is_standard_layout_v<NativeControlState>);
static_assert(std::is_standard_layout_v<NativeSafepointRequests>);
static_assert(std::is_standard_layout_v<GcBarrierState>);
static_assert(std::atomic<std::uint8_t>::is_always_lock_free);
static_assert(sizeof(std::atomic<std::uint8_t>) == sizeof(std::uint8_t));
static_assert(std::is_standard_layout_v<internal::ArrayStorage>);
static_assert(std::is_standard_layout_v<internal::MutableStringStorage>);
static_assert(std::is_standard_layout_v<NativeFrameAccess>);
static_assert(std::is_standard_layout_v<NativeTraceFrame>);
static_assert(std::is_standard_layout_v<NativeStackRoots>);
static_assert(std::is_standard_layout_v<NativeExecution>);
static_assert(std::is_standard_layout_v<NativeHostContext>);
static_assert(std::is_standard_layout_v<NativeInstance>);
static_assert(std::is_standard_layout_v<NativeProgramState>);
static_assert(NativeMemoryLayout::kValuePayload == offsetof(NativeValue, payload));
static_assert(NativeMemoryLayout::kValueKind == offsetof(NativeValue, kind));
static_assert(sizeof(Value) == sizeof(NativeValue));
static_assert(static_cast<std::uint8_t>(ValueKind::Null) ==
              static_cast<std::uint8_t>(NativeValueKind::Null));
static_assert(static_cast<std::uint8_t>(ValueKind::Boolean) ==
              static_cast<std::uint8_t>(NativeValueKind::Boolean));
static_assert(static_cast<std::uint8_t>(ValueKind::Integer) ==
              static_cast<std::uint8_t>(NativeValueKind::Integer));
static_assert(static_cast<std::uint8_t>(ValueKind::Double) ==
              static_cast<std::uint8_t>(NativeValueKind::Double));
static_assert(static_cast<std::uint8_t>(ValueKind::Object) ==
              static_cast<std::uint8_t>(NativeValueKind::Object));
static_assert(static_cast<std::uint8_t>(ValueKind::String) ==
              static_cast<std::uint8_t>(NativeValueKind::String));

}  // namespace vela::runtime
