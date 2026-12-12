#include "runtime/native/native_operations.h"
#include "base/reactivity.h"
#include "runtime/reactivity/context.h"
#include "runtime/reflection/script_reflection.h"

#include <array>
#include <cstddef>
#include <cstdint>
#include <expected>
#include <optional>
#include <span>
#include <utility>

#include "base/builtin.h"
#include "base/byte_access.h"
#include "base/execution_status.h"
#include "base/regexp.h"
#include "runtime/collections/array_operations.h"
#include "runtime/collections/byte_operations.h"
#include "runtime/collections/index_range.h"
#include "runtime/dynamic/dynamic_value.h"
#include "runtime/heap/heap.h"
#include "runtime/isolate/isolate.h"
#include "runtime/json/json.h"
#include "runtime/library/builtins.h"
#include "runtime/library/date.h"
#include "runtime/library/numeric_parse.h"
#include "runtime/native/native_abi.h"
#include "runtime/native/native_ascii_string.h"
#include "runtime/native/native_async.h"
#include "runtime/native/native_call.h"
#include "runtime/native/native_dispatch.h"
#include "runtime/native/native_dynamic.h"
#include "runtime/native/native_instance.h"
#include "runtime/native/native_json.h"
#include "runtime/native/native_program_state.h"
#include "runtime/reactivity/native_fields.h"
#include "runtime/reactivity/native_list.h"
#include "runtime/reactivity/native_scope.h"
#include "runtime/reactivity/native_watch.h"
#include "runtime/regexp/regexp.h"
#include "runtime/strings/string.h"
#include "runtime/strings/string_byte_operations.h"
#include "runtime/value/object.h"
#include "runtime/value/value.h"
#include "runtime/value/value_buffer.h"
#include "runtime/value/value_io.h"
#include "runtime/value/value_operations.h"
#include "vela/types.h"

namespace vela::runtime {
using internal::StoreNativeResult;

namespace {

std::uint8_t StoreObject(NativeValue* destination, HeapObject* object) noexcept {
  if (object == nullptr) {
    return ToNativeStatus(ExecutionStatus::OutOfMemory);
  }
  *destination = EncodeNativeValue(Value::Object(object));
  return ToNativeStatus(ExecutionStatus::Returned);
}

template <class Key>
std::uint8_t AddSetKey(NativeExecution& execution,
                       HeapObject& set,
                       Key key,
                       std::uint8_t& inserted) noexcept {
  const auto result = execution.isolate().heap().InsertSetKey(set, key);
  if (!result) {
    return ToNativeStatus(result.error());
  }
  inserted = static_cast<std::uint8_t>(*result == Insertion::Inserted);
  return ToNativeStatus(ExecutionStatus::Returned);
}

template <class Failure>
std::expected<Value, ExecutionStatus> NativeLibraryResult(NativeExecution& execution,
                                                          std::expected<Value, Failure> result) {
  return std::move(result).transform_error([&execution](const Failure& error) {
    return execution.HandleFailure(error.status, error.message);
  });
}

std::expected<Value, ExecutionStatus> ExecuteNativeDate(NativeExecution& execution,
                                                        Builtin builtin,
                                                        std::span<const Value> arguments) {
  const ClassLayout* layout = nullptr;
  if (builtin == Builtin::DateToUTC) {
    const auto index = static_cast<std::size_t>(arguments.subspan(1).front().AsInteger());
    layout = execution.instance().layouts().classes.at(index);
  }
  return NativeLibraryResult(
      execution, ExecuteDateBuiltin(builtin, arguments, execution.isolate().heap(), layout));
}

std::expected<Value, ExecutionStatus> ExecuteNativeRegExp(NativeExecution& execution,
                                                          Builtin builtin,
                                                          std::span<const Value> arguments) {
  const ArrayLayout* layout = nullptr;
  if (HasBuiltinResultArrayLayout(builtin)) {
    const auto index = static_cast<std::size_t>(arguments.back().AsInteger());
    layout = execution.instance().layouts().arrays.at(index);
  }
  return NativeLibraryResult(
      execution, ExecuteRegExpBuiltin(builtin, arguments, execution.isolate().heap(), layout));
}

std::optional<std::expected<Value, ExecutionStatus>> ExecuteReactiveBuiltin(
    NativeExecution& execution,
    Builtin builtin,
    std::span<const Value> decoded) {
  if (IsReactiveListBuiltin(builtin)) {
    return ExecuteReactiveListBuiltin(execution.isolate(), builtin, decoded);
  }
  switch (builtin) {
    case Builtin::ReactiveWatch:
    case Builtin::ReactiveWatchList: {
      std::optional<ReactiveListWatchLayouts> layouts;
      if (builtin == Builtin::ReactiveWatchList) {
        layouts = ReactiveListWatchLayouts{
            .batch = static_cast<std::uint32_t>(decoded[3].AsInteger()),
            .operation = static_cast<std::uint32_t>(decoded[4].AsInteger()),
        };
      }
      return CreateReactiveWatch(execution, decoded[0], decoded[1],
                                 static_cast<std::uint32_t>(decoded[2].AsInteger()), layouts);
    }
    case Builtin::ReactiveDispose:
      DisposeReactiveWatch(execution, *decoded[0].AsObject());
      return Value::Null();
    case Builtin::ReactiveReadField:
    case Builtin::ReactiveReadComputed:
    case Builtin::ReactiveReadComputedField:
    case Builtin::ReactiveReadStorageField:
    case Builtin::ReactiveWriteField:
    case Builtin::ReactiveInitializeField:
      return ExecuteReactiveField(execution, builtin, decoded);
    case Builtin::ReactiveUpdate: {
      const auto entered = ReactiveUpdateScope::Enter(execution.isolate().reactivity());
      if (!entered) {
        return std::unexpected(entered.error());
      }
      return InvokeNativeCallable(execution, decoded.front());
    }
    case Builtin::ReactiveScope:
      return CreateReactiveScope(execution, decoded[0],
                                 static_cast<std::uint32_t>(decoded[1].AsInteger()));
    case Builtin::ReactiveScopeValue:
      return ReactiveScopeValue(*decoded[0].AsObject());
    case Builtin::ReactiveScopeDispose:
      return DisposeReactiveScope(execution, *decoded[0].AsObject());
    case Builtin::ReactiveOnDispose: {
      auto& isolate = execution.isolate();
      return RegisterReactiveDisposal(isolate, isolate.reactivity().current_scope(),
                                      decoded.front());
    }
    case Builtin::ReactiveScopeOnDispose:
      return RegisterReactiveDisposal(execution.isolate(), decoded[0].AsObject(), decoded[1]);
    case Builtin::ReactiveUntrack: {
      const ReactiveCollectorScope untrack(execution.isolate().reactivity(), nullptr);
      return InvokeNativeCallable(execution, decoded.front());
    }
    default:
      return std::nullopt;
  }
}

}  // namespace

extern "C" std::uint8_t vela_native_v1_type_test(NativeExecution* execution,
                                                 std::uint32_t type,
                                                 const NativeValue* value) noexcept {
  return Heap::IsValueOfType(DecodeNativeValue(*value),
                             execution->instance().layouts().types.at(type))
             ? 1
             : 0;
}

extern "C" std::uint8_t vela_native_v2_initialize_global(NativeExecution* execution,
                                                         NativeGlobalIndex index,
                                                         std::uint64_t position,
                                                         NativeGlobalFrame frame_kind,
                                                         NativeValue* result) {
  NativeTraceFrame frame;
  if (frame_kind == NativeGlobalFrame::Leaf) {
    const auto decoded = DecodeNativeTracePosition(position);
    execution->MaterializeFrame(frame, decoded.function);
    *execution->current_instruction() = decoded.instruction;
  }
  const auto status = StoreNativeResult(result, execution->instance().InitializeGlobal(
                                                    *execution, static_cast<std::uint32_t>(index)));
  if (frame_kind == NativeGlobalFrame::Leaf) {
    execution->Exit();
  }
  return status;
}

namespace {

const ClassLayout& AllocationLayout(NativeExecution& execution, std::uint32_t index) noexcept {
  const auto* type = execution.instance().layouts().classes.at(index);
  if (type->storage() == ClassStorage::Reloadable) {
    auto* dispatch = execution.instance().dispatch();
    type = &dispatch->CurrentLayout(type->nominal_type());
  }
  return *type;
}

const ArrayLayout& AllocationLayout(NativeExecution& execution,
                                    NativeArrayLayoutIndex index) noexcept {
  return *execution.instance().layouts().arrays.at(static_cast<std::uint32_t>(index));
}

void ReleaseUnobservedStorage(NativeExecution& execution,
                              HeapObject* object,
                              std::uint64_t epoch,
                              void (Heap::*release)(HeapObject&) noexcept) noexcept {
  auto& isolate = execution.isolate();
  if (object != nullptr && isolate.native_control().state().observation_epoch == epoch) {
    (isolate.heap().*release)(*object);
  }
}

}  // namespace

extern "C" HeapObject* vela_native_v10_new_object(NativeExecution* execution,
                                                  std::uint32_t index) noexcept {
  return execution->isolate().heap().AllocateInstance(AllocationLayout(*execution, index));
}

extern "C" std::uint8_t vela_native_v10_new_callable(NativeExecution* execution,
                                                     std::uint32_t index,
                                                     NativeValue* result) noexcept {
  const auto object = AllocateNativeCallable(*execution, AllocationLayout(*execution, index));
  return object ? StoreObject(result, *object) : ToNativeStatus(object.error());
}

extern "C" HeapObject* vela_native_v10_new_array(NativeExecution* execution,
                                                 NativeArrayLayoutIndex index,
                                                 std::uint64_t length) noexcept {
  return execution->isolate().heap().AllocateArray(AllocationLayout(*execution, index),
                                                   static_cast<std::size_t>(length));
}

extern "C" HeapObject* vela_native_v1_new_byte_array(NativeExecution* execution,
                                                     std::uint64_t length) noexcept {
  return execution->isolate().heap().AllocateByteArray(length);
}

extern "C" HeapObject* vela_native_v1_new_byte_view(NativeExecution* execution,
                                                    HeapObject* bytes,
                                                    std::uint32_t offset,
                                                    std::uint32_t length) noexcept {
  return execution->isolate().heap().AllocateByteData(*bytes, {.offset = offset, .length = length});
}

extern "C" HeapObject* vela_native_v1_new_reserved_array(NativeExecution* execution,
                                                         NativeArrayLayoutIndex index,
                                                         std::uint64_t capacity) noexcept {
  return execution->isolate().heap().AllocateReservedArray(AllocationLayout(*execution, index),
                                                           static_cast<std::size_t>(capacity));
}

extern "C" HeapObject* vela_native_v1_new_map_result_array(NativeExecution* execution,
                                                           NativeArrayLayoutIndex index,
                                                           std::uint64_t length) noexcept {
  return execution->isolate().heap().AllocateMapResultArray(AllocationLayout(*execution, index),
                                                            static_cast<std::size_t>(length));
}

extern "C" std::uint8_t vela_native_v1_filter_integer_range(const HeapObject* source,
                                                            HeapObject* output,
                                                            std::int64_t limit,
                                                            std::uint64_t start,
                                                            std::uint32_t* next) noexcept {
  const auto filtered = Heap::FilterIntegerRange(*source, start, *output, limit);
  if (!filtered) {
    return ToNativeStatus(ArrayExecutionStatus(filtered.error()));
  }
  *next = *filtered;
  return ToNativeStatus(ExecutionStatus::Returned);
}

extern "C" HeapObject* vela_native_v1_slice_array(NativeExecution* execution,
                                                  HeapObject* array,
                                                  std::int64_t first,
                                                  std::int64_t last) noexcept {
  // 生成代码已验证非空数组类型；夹取后的范围有效，唯一剩余失败是分配失败。
  const auto [start, end] = ClampIndexRange(first, last, *Heap::ArrayLength(*array));
  return execution->isolate().heap().SliceArray(*array, start, end).value_or(nullptr);
}

extern "C" std::uint8_t vela_native_v1_integer_array_order(HeapObject* array,
                                                           std::uint32_t operation,
                                                           NativeValue* result) noexcept {
  return StoreNativeResult(result,
                           ExecuteIntegerArrayOrder(static_cast<Builtin>(operation), *array));
}

extern "C" std::uint8_t vela_native_v1_integer_array_batch(NativeExecution* execution,
                                                           HeapObject* array,
                                                           std::uint32_t operation,
                                                           const std::int64_t* arguments,
                                                           std::uint32_t count,
                                                           NativeValue* result) noexcept {
  return StoreNativeResult(
      result, ExecuteIntegerArrayBatch(static_cast<Builtin>(operation), *array, {arguments, count},
                                       execution->isolate().heap()));
}

extern "C" HeapObject* vela_native_v1_new_reactive_list(NativeExecution* execution,
                                                        NativeArrayLayoutIndex index,
                                                        std::uint64_t length) noexcept {
  return execution->isolate().heap().AllocateReactiveList(AllocationLayout(*execution, index),
                                                          static_cast<std::size_t>(length));
}

extern "C" void vela_native_v1_release_frame_array(NativeExecution* execution,
                                                   HeapObject* array,
                                                   std::uint64_t observation_epoch) noexcept {
  ReleaseUnobservedStorage(*execution, array, observation_epoch, &Heap::ReleaseFrameArray);
}

extern "C" void vela_native_v1_release_array_result(NativeExecution* execution,
                                                    HeapObject* array,
                                                    std::uint64_t observation_epoch) noexcept {
  ReleaseUnobservedStorage(*execution, array, observation_epoch, &Heap::ReleasePrivateArrayResult);
}

extern "C" void vela_native_v1_release_frame_bytes(NativeExecution* execution,
                                                   HeapObject* view,
                                                   std::uint64_t observation_epoch) noexcept {
  ReleaseUnobservedStorage(*execution, view, observation_epoch, &Heap::ReleasePrivateByteStorage);
}

extern "C" std::uint8_t vela_native_v2_new_collection(NativeExecution* execution,
                                                      std::uint32_t index,
                                                      NativeValue* result,
                                                      std::uint32_t capacity) noexcept {
  const auto* type = execution->instance().layouts().collections.at(index);
  return StoreObject(result, execution->isolate().heap().AllocateCollection(*type, capacity));
}

extern "C" std::uint8_t vela_native_v1_push_record(NativeExecution* execution,
                                                   HeapObject* array,
                                                   HeapObject* value,
                                                   NativeValue* result) noexcept {
  return StoreNativeResult(
      result, execution->isolate()
                  .heap()
                  .PushRecordArray(*array, *value)
                  .transform([](std::uint32_t length) { return Value::Integer(length); })
                  .transform_error(ArrayExecutionStatus));
}

extern "C" void vela_native_v1_write_barrier(NativeExecution* execution,
                                             HeapObject* object,
                                             const NativeValue* value) noexcept {
  const auto decoded = DecodeNativeValue(*value);
  if (decoded.IsReference()) {
    execution->isolate().heap().WriteBarrier(*object, decoded);
  }
}

extern "C" std::uint64_t vela_native_v1_integer_text_length(std::int64_t value) {
  return ScalarTextLength(value);
}

extern "C" std::uint64_t vela_native_v1_double_text_length(double value) {
  return ScalarTextLength(value);
}

extern "C" StringObject* vela_native_v10_scalar_to_string(NativeExecution* execution,
                                                          const NativeValue* value) noexcept {
  return execution->isolate().heap().AllocateScalarString(DecodeNativeValue(*value));
}

extern "C" void vela_native_v11_map_get(HeapObject* map,
                                        const NativeValue* key,
                                        NativeValue* result) noexcept {
  *result = EncodeNativeValue(Heap::LoadMapValue(*map, DecodeNativeValue(*key)));
}

extern "C" void vela_native_v1_integer_map_get(HeapObject* map,
                                               std::int64_t key,
                                               NativeValue* result) noexcept {
  *result = EncodeNativeValue(Heap::LoadMapValue(*map, key));
}

extern "C" void vela_native_v1_double_map_get(HeapObject* map,
                                              double key,
                                              NativeValue* result) noexcept {
  *result = EncodeNativeValue(Heap::LoadMapValue(*map, key));
}

extern "C" std::uint8_t vela_native_v1_double_map_set(NativeExecution* execution,
                                                      HeapObject* map,
                                                      double key,
                                                      const NativeValue* value) noexcept {
  const auto written =
      execution->isolate().heap().StoreMapValue(*map, key, DecodeNativeValue(*value));
  return ToNativeStatus(written);
}

extern "C" void vela_native_v1_string_map_get(HeapObject* map,
                                              StringObject* key,
                                              NativeValue* result) noexcept {
  *result = EncodeNativeValue(Heap::LoadMapValue(*map, key));
}

extern "C" void vela_native_v1_struct_map_get(const NativeProgramState* program,
                                              HeapObject* map,
                                              std::uint32_t type,
                                              const Value* fields,
                                              std::uint32_t field_count,
                                              NativeValue* result) noexcept {
  if (fields == nullptr) {
    *result = EncodeNativeValue(Heap::LoadMapValue(*map, Value::Null()));
    return;
  }
  const auto& layout = *program->layouts.classes.at(type);
  *result = EncodeNativeValue(Heap::LoadMapValue(*map, layout, {fields, field_count}));
}

extern "C" std::uint8_t vela_native_v11_map_set(NativeExecution* execution,
                                                HeapObject* map,
                                                const NativeValue* key,
                                                const NativeValue* value) noexcept {
  const auto inserted = execution->isolate().heap().StoreMapValue(*map, DecodeNativeValue(*key),
                                                                  DecodeNativeValue(*value));
  return ToNativeStatus(inserted);
}

extern "C" std::uint8_t vela_native_v1_set_add(NativeExecution* execution,
                                               HeapObject* set,
                                               const NativeValue* key,
                                               std::uint8_t* inserted) noexcept {
  return AddSetKey(*execution, *set, DecodeNativeValue(*key), *inserted);
}

extern "C" std::uint8_t vela_native_v1_integer_set_add(NativeExecution* execution,
                                                       HeapObject* set,
                                                       std::int64_t key,
                                                       std::uint8_t* inserted) noexcept {
  return AddSetKey(*execution, *set, key, *inserted);
}

extern "C" std::uint8_t vela_native_v1_string_set_add(NativeExecution* execution,
                                                      HeapObject* set,
                                                      StringObject* key,
                                                      std::uint8_t* inserted) noexcept {
  return AddSetKey(*execution, *set, key, *inserted);
}

extern "C" std::uint8_t vela_native_v1_collection_has(const HeapObject* collection,
                                                      const NativeValue* key) noexcept {
  return Heap::HasTypedCollectionKey(*collection, DecodeNativeValue(*key)) ? 1 : 0;
}

extern "C" std::uint32_t vela_native_v1_collection_size(const HeapObject* collection) noexcept {
  return *Heap::CollectionLength(*collection);
}

extern "C" std::uint8_t vela_native_v1_integer_collection_has(const HeapObject* collection,
                                                              std::int64_t key) noexcept {
  return Heap::HasTypedCollectionKey(*collection, key) ? 1 : 0;
}

extern "C" std::uint8_t vela_native_v1_string_collection_has(const HeapObject* collection,
                                                             StringObject* key) noexcept {
  return Heap::HasTypedCollectionKey(*collection, key) ? 1 : 0;
}

extern "C" std::uint8_t vela_native_v1_object_collection_has(const HeapObject* collection,
                                                             HeapObject* key) noexcept {
  return Heap::HasTypedCollectionKey(*collection, key) ? 1 : 0;
}

extern "C" std::uint8_t vela_native_v1_identity_collection_has(const HeapObject* collection,
                                                               HeapObject* key) noexcept {
  return static_cast<std::uint8_t>(Heap::HasIdentityCollectionKey(*collection, key));
}

extern "C" std::uint8_t vela_native_v1_object_collection_delete(HeapObject* collection,
                                                                HeapObject* key) noexcept {
  return static_cast<std::uint8_t>(Heap::RemoveCollection(*collection, key) == Removal::Removed);
}

extern "C" std::uint8_t vela_native_v1_integer_collection_delete(HeapObject* collection,
                                                                 std::int64_t key) noexcept {
  return static_cast<std::uint8_t>(Heap::RemoveCollection(*collection, key) == Removal::Removed);
}

extern "C" std::uint8_t vela_native_v1_object_set_add(NativeExecution* execution,
                                                      HeapObject* collection,
                                                      HeapObject* key,
                                                      std::uint8_t* inserted) noexcept {
  return AddSetKey(*execution, *collection, key, *inserted);
}

extern "C" std::uint8_t vela_native_v1_struct_collection_has(const NativeProgramState* program,
                                                             const HeapObject* collection,
                                                             std::uint32_t type,
                                                             const Value* fields,
                                                             std::uint32_t field_count) noexcept {
  if (fields == nullptr) {
    return Heap::HasTypedCollectionKey(*collection, Value::Null()) ? 1 : 0;
  }
  const auto& layout = *program->layouts.classes.at(type);
  return Heap::HasTypedCollectionKey(*collection, layout, {fields, field_count}) ? 1 : 0;
}

extern "C" std::uint8_t vela_native_v1_integer_struct_has(const HeapObject* collection,
                                                          std::int64_t first,
                                                          std::int64_t last,
                                                          std::uint32_t field_count) noexcept {
  return Heap::HasIntegerStructKey(*collection, first, last, field_count) ? 1 : 0;
}

extern "C" std::uint8_t vela_native_v1_struct_collection_delete(
    const NativeProgramState* program,
    HeapObject* collection,
    std::uint32_t type,
    const Value* fields,
    std::uint32_t field_count) noexcept {
  const auto& layout = *program->layouts.classes.at(type);
  return Heap::RemoveCollection(*collection, layout, {fields, field_count}) == Removal::Removed ? 1
                                                                                                : 0;
}

extern "C" std::uint8_t vela_native_v1_string_int_map_get(HeapObject* map,
                                                          StringObject* key,
                                                          std::int64_t* result,
                                                          Heap::MapLookup* lookup) noexcept {
  const auto value = Heap::ResolveStringMapValue(*map, key, *lookup);
  const auto present = !value.IsNull();
  *result = present ? value.AsInteger() : 0;
  return present ? 1 : 0;
}

extern "C" std::uint8_t vela_native_v1_string_int_map_set(NativeExecution* execution,
                                                          HeapObject* map,
                                                          StringObject* key,
                                                          std::int64_t value,
                                                          const Heap::MapLookup* lookup) noexcept {
  return ToNativeStatus(execution->isolate().heap().StoreMapValue(*map, Value::String(key),
                                                                  Value::Integer(value), *lookup));
}

extern "C" std::uint8_t vela_native_v12_reflection_invoke(NativeExecution* execution,
                                                          const NativeValue* arguments,
                                                          std::uint64_t count,
                                                          NativeValue* result) {
  return StoreNativeResult(result,
                           ExecuteReflectedInvocation(*execution, std::span(arguments, count)));
}

extern "C" std::int64_t vela_native_v1_string_byte_offset(StringObject* string,
                                                          std::uint32_t index) noexcept {
  return static_cast<std::int64_t>(string->ByteOffset(index));
}

extern "C" HeapObject* vela_native_v1_string_code_points(NativeExecution* execution,
                                                         const StringObject* string,
                                                         NativeArrayLayoutIndex index) noexcept {
  const auto* layout = execution->instance().layouts().arrays.at(static_cast<std::uint32_t>(index));
  return execution->isolate().heap().AllocateCodePoints(*layout, *string);
}

extern "C" HeapObject* vela_native_v1_string_graphemes(NativeExecution* execution,
                                                       const StringObject* string,
                                                       NativeArrayLayoutIndex index) {
  const auto* layout = execution->instance().layouts().arrays.at(static_cast<std::uint32_t>(index));
  return execution->isolate().heap().AllocateGraphemes(*layout, *string);
}

static std::uint8_t StoreRegExpCapture(NativeExecution& execution,
                                       NativeValue* result,
                                       RegExpCaptureResult capture) {
  if (!capture) [[unlikely]] {
    return ToNativeStatus(execution.HandleFailure(capture.error()));
  }
  *result = EncodeNativeValue(RegExpCaptureValue(*capture));
  return ToNativeStatus(ExecutionStatus::Returned);
}

extern "C" std::uint8_t vela_native_v1_regexp_group(NativeExecution* execution,
                                                    HeapObject* match,
                                                    std::int64_t index,
                                                    NativeValue* result) {
  auto& heap = execution->isolate().heap();
  return StoreRegExpCapture(*execution, result, ReadRegExpGroup(heap, *match, index));
}

extern "C" std::uint8_t vela_native_v1_regexp_named_group(NativeExecution* execution,
                                                          HeapObject* match,
                                                          const StringObject* name,
                                                          NativeValue* result) {
  auto& heap = execution->isolate().heap();
  return StoreRegExpCapture(*execution, result, ReadRegExpNamedGroup(heap, *match, *name));
}

extern "C" std::uint8_t vela_native_v1_string_slice_bytes(NativeExecution* execution,
                                                          StringObject* string,
                                                          std::int64_t start,
                                                          std::int64_t end,
                                                          StringObject** result) {
  const auto sliced = SliceStringBytes(execution->isolate().heap(), *string, start, end);
  if (!sliced) {
    return ToNativeStatus(sliced.error());
  }
  *result = *sliced;
  return ToNativeStatus(ExecutionStatus::Returned);
}

extern "C" StringObject* vela_native_v1_string_trim(NativeExecution* execution,
                                                    StringObject* string) {
  return TrimString(execution->isolate().heap(), *string);
}

extern "C" std::uint8_t vela_native_v1_string_slice(NativeExecution* execution,
                                                    StringObject* string,
                                                    std::int64_t start,
                                                    std::int64_t end,
                                                    StringObject** result) {
  const std::array arguments{Value::String(string), Value::Integer(start), Value::Integer(end)};
  const auto sliced = ExecuteBuiltin(Builtin::StringSlice, arguments, execution->isolate().heap());
  if (!sliced) {
    return ToNativeStatus(sliced.error());
  }
  *result = sliced->AsString();
  return ToNativeStatus(ExecutionStatus::Returned);
}

extern "C" std::uint8_t vela_native_v1_string_index_of(NativeExecution* execution,
                                                       StringObject* string,
                                                       StringObject* part,
                                                       std::int64_t* result) {
  const std::array arguments{Value::String(string), Value::String(part)};
  const auto found = ExecuteBuiltin(Builtin::StringIndexOf, arguments, execution->isolate().heap());
  if (!found) {
    return ToNativeStatus(found.error());
  }
  *result = found->AsInteger();
  return ToNativeStatus(ExecutionStatus::Returned);
}

extern "C" std::uint8_t vela_native_v1_string_affix(StringObject* string,
                                                    StringObject* affix,
                                                    NativeStringAffix kind) noexcept {
  return static_cast<std::uint8_t>(kind == NativeStringAffix::Prefix
                                       ? string->value().starts_with(affix->value())
                                       : string->value().ends_with(affix->value()));
}

extern "C" std::uint8_t vela_native_v1_numeric_parse(std::uint32_t operation,
                                                     StringObject* source,
                                                     const NativeValue* radix,
                                                     NativeValue* result) {
  const auto builtin = static_cast<Builtin>(operation);
  // 生成代码已建立非空字符串契约；解析不分配，沿用语言库的语法、范围与 tryParse 规则。
  return StoreNativeResult(
      result, ExecuteNumericParse(builtin, source->value(),
                                  radix == nullptr ? Value::Null() : DecodeNativeValue(*radix)));
}

extern "C" std::uint8_t vela_native_v1_ascii_parse(std::uint32_t operation,
                                                   const NativeAsciiString* source,
                                                   const NativeValue* radix,
                                                   NativeValue* result) {
  return StoreNativeResult(
      result, ExecuteNumericParse(static_cast<Builtin>(operation), source->value(),
                                  radix == nullptr ? Value::Null() : DecodeNativeValue(*radix)));
}

extern "C" std::int64_t vela_native_v1_ascii_find_byte(const NativeAsciiString* source,
                                                       char needle) noexcept {
  const auto found = source->value().find(needle);
  return found == std::string_view::npos ? -1 : static_cast<std::int64_t>(found);
}

extern "C" StringObject* vela_native_v1_ascii_copy(NativeExecution* execution,
                                                   const char* source,
                                                   std::uint32_t length) noexcept {
  return execution->isolate().heap().AllocateString({source, length}, length);
}

extern "C" HeapObject* vela_native_v1_integer_future(NativeExecution* execution,
                                                     NativeFutureTypeIndex type,
                                                     std::int64_t integer) noexcept {
  const auto index = static_cast<std::uint32_t>(type);
  const auto* signature = execution->instance().layouts().types[index].signature;
  return execution->isolate().heap().AllocateIntegerFuture(integer, signature);
}

extern "C" std::uint8_t vela_native_v1_builtin(NativeExecution* execution,
                                               std::uint32_t operation,
                                               const NativeValue* arguments,
                                               NativeValue* result) {
  const auto builtin = static_cast<Builtin>(operation);
  const auto count = BuiltinArity(builtin);
  const auto input = std::span(arguments, count);
  std::array<Value, kMaximumBuiltinArity> values;
  const auto decoded = std::span(values).first(count);
  for (std::size_t index = 0; index < count; ++index) {
    decoded.subspan(index).front() = DecodeNativeValue(input.subspan(index).front());
  }
  auto& heap = execution->isolate().heap();
  if (const auto reactive = ExecuteReactiveBuiltin(*execution, builtin, decoded)) {
    return StoreNativeResult(result, *reactive);
  }
  if (builtin == Builtin::Reflection || builtin == Builtin::ReflectionTypeInfo) {
    return StoreNativeResult(result, ExecuteNativeReflection(*execution, builtin, decoded));
  }
  if (builtin >= Builtin::DynamicBinary && builtin <= Builtin::DynamicIndexWrite) {
    return StoreNativeResult(result, ExecuteDynamicValue(builtin, decoded, execution->isolate()));
  }
  if (builtin == Builtin::DynamicAsync) {
    return StoreNativeResult(result, ExecuteNativeDynamicAsync(*execution, decoded));
  }
  if (builtin >= Builtin::DynamicCall && builtin <= Builtin::DynamicArrayAppend) {
    return StoreNativeResult(result, ExecuteNativeDynamicCall(*execution, builtin, decoded));
  }
  if (builtin == Builtin::JsonParse || builtin == Builtin::JsonStringify) {
    return StoreNativeResult(result, ExecuteNativeJson(*execution, builtin, decoded.front()));
  }
  if (builtin == Builtin::JsonStringifyIntegerRecords) {
    return StoreNativeResult(result, EncodeJsonIntegerRecords(heap, *decoded.front().AsObject(),
                                                              decoded[1].AsString()->value(),
                                                              decoded[2].AsString()->value()));
  }
  if (builtin == Builtin::JsonTypedParse || builtin == Builtin::JsonSafeParse) {
    return StoreNativeResult(result, ExecuteNativeTypedJSON(*execution, builtin, decoded));
  }
  if (builtin >= Builtin::DateParse && builtin <= Builtin::DateToUTC) {
    return StoreNativeResult(result, ExecuteNativeDate(*execution, builtin, decoded));
  }
  if (IsRegExpBuiltin(builtin)) {
    return StoreNativeResult(result, ExecuteNativeRegExp(*execution, builtin, decoded));
  }
  if (builtin == Builtin::CheckFuturePayload) {
    const auto value = decoded.front();
    const auto type_index = static_cast<std::size_t>(decoded.subspan(1).front().AsInteger());
    const auto& type = execution->instance().layouts().types.at(type_index);
    return StoreNativeResult(result, CheckFuturePayload(value, type));
  }
  return StoreNativeResult(result, IsByteBuiltin(builtin)
                                       ? ExecuteByteBuiltin(builtin, decoded, heap)
                                       : ExecuteBuiltin(builtin, decoded, heap));
}

extern "C" std::uint8_t vela_native_v1_concat(NativeExecution* execution,
                                              const NativeValue* left,
                                              const NativeValue* right,
                                              NativeValue* result) {
  return StoreNativeResult(result,
                           ConcatenateValues(execution->isolate().heap(), DecodeNativeValue(*left),
                                             DecodeNativeValue(*right)));
}

extern "C" StringObject* vela_native_v1_grow_private_string(NativeExecution* execution,
                                                            const StringObject* prefix,
                                                            const StringObject* suffix) noexcept {
  return execution->isolate().heap().GrowPrivateString(*prefix, *suffix);
}

extern "C" std::uint8_t vela_native_v1_interpolate(NativeExecution* execution,
                                                   const NativeValue* arguments,
                                                   std::uint64_t count,
                                                   NativeValue* result) {
  ValueBuffer storage(count);
  if (!storage.IsAllocated()) {
    return ToNativeStatus(ExecutionStatus::OutOfMemory);
  }
  const auto values = storage.values();
  const auto input = std::span(arguments, count);
  for (std::size_t index = 0; index < values.size(); ++index) {
    values.subspan(index).front() = DecodeNativeValue(input.subspan(index).front());
  }
  const auto string = execution->isolate().heap().JoinValues(values);
  if (!string) {
    return ToNativeStatus(StringJoinStatus(string.error()));
  }
  *result = EncodeNativeValue(Value::String(*string));
  return ToNativeStatus(ExecutionStatus::Returned);
}

extern "C" std::uint8_t vela_native_v2_compare_strings(const NativeValue* left,
                                                       const NativeValue* right) noexcept {
  return DecodeNativeValue(*left).AsString()->value() ==
                 DecodeNativeValue(*right).AsString()->value()
             ? 1
             : 0;
}

extern "C" std::uint8_t vela_native_v1_equal(const NativeValue* left,
                                             const NativeValue* right) noexcept {
  return IsEqualValue(DecodeNativeValue(*left), DecodeNativeValue(*right)) ? 1 : 0;
}

extern "C" void vela_native_v1_print(NativeExecution* execution, const NativeValue* value) {
  auto& output = execution->isolate().output();
  WriteValue(output, DecodeNativeValue(*value));
  output << '\n';
}

}  // namespace vela::runtime
