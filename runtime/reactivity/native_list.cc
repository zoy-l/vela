#include "runtime/reactivity/native_list.h"

#include <array>
#include <bit>
#include <cstddef>
#include <cstdint>
#include <expected>
#include <limits>
#include <optional>
#include <span>
#include <utility>

#include "base/builtin.h"
#include "base/execution_status.h"
#include "runtime/collections/array_operations.h"
#include "runtime/collections/index_range.h"
#include "runtime/heap/heap.h"
#include "runtime/isolate/isolate.h"
#include "runtime/reactivity/list.h"
#include "runtime/value/object.h"
#include "runtime/value/value.h"

namespace vela::runtime {
namespace {

bool IsMutation(Builtin builtin) noexcept {
  switch (builtin) {
    case Builtin::ReactiveListSet:
    case Builtin::ReactiveListPush:
    case Builtin::ReactiveListPushMany:
    case Builtin::ReactiveListPop:
    case Builtin::ReactiveListShift:
    case Builtin::ReactiveListUnshift:
    case Builtin::ReactiveListSplice:
    case Builtin::ReactiveListReplaceAll:
    case Builtin::ReactiveListFill:
    case Builtin::ReactiveListReverse:
    case Builtin::ReactiveListClear:
    case Builtin::ReactiveListReserve:
    case Builtin::ReactiveListSortDefault:
    case Builtin::ReactiveListCommitReorder:
    case Builtin::ReactiveListCheckWrite:
      return true;
    default:
      return false;
  }
}

std::expected<Value, ExecutionStatus> VoidResult(std::expected<void, ExecutionStatus> result) {
  return result ? std::expected<Value, ExecutionStatus>(Value::Null())
                : std::unexpected(result.error());
}

std::expected<Value, ExecutionStatus> ReplaceRange(Isolate& isolate,
                                                   HeapObject& list,
                                                   Builtin builtin,
                                                   std::span<const Value> arguments,
                                                   std::uint32_t length) {
  const bool splice = builtin == Builtin::ReactiveListSplice;
  auto* values = arguments[splice ? 3 : 1].AsObjectOrNull();
  if (values == nullptr || Heap::KindOf(*values) != ObjectKind::Array ||
      Heap::ArrayTypeOf(*values) != Heap::TypeOf(Value::Object(&list)).array) {
    return std::unexpected(ExecutionStatus::TypeError);
  }
  SpliceRange range{.start = builtin == Builtin::ReactiveListPushMany ? length : 0, .count = 0};
  if (splice) {
    const auto position = arguments[1];
    const auto deleted = arguments[2];
    if (!position.IsInteger() || !deleted.IsInteger()) {
      return std::unexpected(ExecutionStatus::TypeError);
    }
    range = ClampSpliceRange({.position = position.AsInteger(), .deleted = deleted.AsInteger()},
                             length);
  }
  const auto [start, count] = range;
  Value removed;
  const RootRange root(isolate.heap(), &removed, 1, std::nullopt);
  if (splice) {
    const auto copied = ReactiveList::Slice(isolate, list, start, start + count);
    if (!copied) {
      return std::unexpected(copied.error());
    }
    removed = Value::Object(*copied);
    isolate.heap().WriteRootBarrier(std::span(&removed, 1));
  }
  const auto changed = ReactiveList::Splice(isolate, list, start, count, *values);
  if (!changed) {
    return std::unexpected(changed.error());
  }
  return splice ? removed : Value::Integer(*ReactiveList::Length(isolate, list));
}

std::expected<Value, ExecutionStatus> IndexAccess(Isolate& isolate,
                                                  HeapObject& list,
                                                  Builtin builtin,
                                                  std::span<const Value> arguments) {
  const auto index = arguments[1];
  if (!index.IsInteger()) {
    return std::unexpected(ExecutionStatus::TypeError);
  }
  const auto position = index.AsInteger();
  if (position < 0 || std::cmp_greater(position, std::numeric_limits<std::uint32_t>::max())) {
    return std::unexpected(ExecutionStatus::IndexOutOfBounds);
  }
  const auto offset = static_cast<std::uint32_t>(position);
  if (builtin == Builtin::ReactiveListGet) {
    return ReactiveList::Get(isolate, list, offset);
  }
  if (builtin == Builtin::ReactiveListInitialize) {
    return VoidResult(isolate.heap()
                          .InitializeReactiveListElement(list, offset, arguments[2])
                          .transform_error(ArrayExecutionStatus));
  }
  return VoidResult(ReactiveList::Set(isolate, list, offset, arguments[2]));
}

std::expected<Value, ExecutionStatus> CheckStructure(const HeapObject& list, Value expected) {
  if (!expected.IsInteger()) {
    return std::unexpected(ExecutionStatus::TypeError);
  }
  return std::bit_cast<std::uint64_t>(expected.AsInteger()) == ReactiveList::Structure(list)
             ? std::expected<Value, ExecutionStatus>(Value::Null())
             : std::unexpected(ExecutionStatus::ConcurrentModification);
}

std::expected<Value, ExecutionStatus> Reserve(Isolate& isolate, HeapObject& list, Value capacity) {
  if (!capacity.IsInteger()) {
    return std::unexpected(ExecutionStatus::TypeError);
  }
  if (capacity.AsInteger() < 0) {
    return std::unexpected(ExecutionStatus::IndexOutOfBounds);
  }
  return VoidResult(
      ReactiveList::Reserve(isolate, list, static_cast<std::size_t>(capacity.AsInteger())));
}

std::expected<Value, ExecutionStatus> Overwrite(Isolate& isolate,
                                                HeapObject& list,
                                                Builtin builtin,
                                                Value values) {
  auto* array = values.AsObjectOrNull();
  if (array == nullptr) {
    return std::unexpected(ExecutionStatus::TypeError);
  }
  return ReactiveList::ReplaceAll(isolate, list, *array).transform([&list, builtin] {
    return builtin == Builtin::ReactiveListReplaceAll ? Value::Null() : Value::Object(&list);
  });
}

std::expected<Value, ExecutionStatus> AccessRange(Isolate& isolate,
                                                  HeapObject& list,
                                                  Builtin builtin,
                                                  std::span<const Value> arguments,
                                                  std::uint32_t length) {
  const auto offset = builtin == Builtin::ReactiveListFill ? 2U : 1U;
  if (!arguments[offset].IsInteger() || !arguments[offset + 1].IsInteger()) {
    return std::unexpected(ExecutionStatus::TypeError);
  }
  const auto [start, end] =
      ClampIndexRange(arguments[offset].AsInteger(), arguments[offset + 1].AsInteger(), length);
  if (builtin == Builtin::ReactiveListSlice) {
    return ReactiveList::Slice(isolate, list, start, end).transform(Value::Object);
  }
  return ReactiveList::Fill(isolate, list, arguments[1], start, end).transform([&list] {
    return Value::Object(&list);
  });
}

std::expected<Value, ExecutionStatus> Sort(Isolate& isolate,
                                           HeapObject& list,
                                           std::uint32_t length) {
  const auto copy = ReactiveList::Slice(isolate, list, 0, length);
  if (!copy) {
    return std::unexpected(copy.error());
  }
  auto& heap = isolate.heap();
  const std::array input{Value::Object(*copy)};
  const RootRange copy_root(heap, input.data(), input.size(), std::nullopt);
  const auto sorted = ExecuteArrayBuiltin(Builtin::ArraySortDefault, input, heap);
  if (!sorted) {
    return sorted;
  }
  return ReactiveList::ReplaceAll(isolate, list, **copy).transform([&list] {
    return Value::Object(&list);
  });
}

std::expected<Value, ExecutionStatus> ExecuteSizedOperation(Isolate& isolate,
                                                            HeapObject& list,
                                                            Builtin builtin,
                                                            std::span<const Value> arguments) {
  const auto observed = ReactiveList::Length(isolate, list);
  if (!observed) {
    return std::unexpected(observed.error());
  }
  const auto length = *observed;
  switch (builtin) {
    case Builtin::ReactiveListLength:
      return Value::Integer(length);
    case Builtin::ReactiveListToArray:
      return ReactiveList::Slice(isolate, list, 0, length).transform(Value::Object);
    case Builtin::ReactiveListPushMany:
    case Builtin::ReactiveListUnshift:
    case Builtin::ReactiveListSplice:
      return ReplaceRange(isolate, list, builtin, arguments, length);
    case Builtin::ReactiveListSlice:
    case Builtin::ReactiveListFill:
      return AccessRange(isolate, list, builtin, arguments, length);
    case Builtin::ReactiveListSortDefault:
      return Sort(isolate, list, length);
    default:
      std::unreachable();
  }
}

}  // namespace

std::expected<Value, ExecutionStatus> ExecuteReactiveListBuiltin(Isolate& isolate,
                                                                 Builtin builtin,
                                                                 std::span<const Value> arguments) {
  auto& heap = isolate.heap();
  const RootRange roots(heap, arguments.data(), arguments.size(), std::nullopt);
  auto* list = arguments[0].AsObjectOrNull();
  if (list == nullptr || Heap::KindOf(*list) != ObjectKind::ReactiveList) {
    return std::unexpected(ExecutionStatus::TypeError);
  }
  if (IsMutation(builtin)) {
    const auto permission = ReactiveList::CheckWrite(isolate, *list);
    if (!permission) {
      return std::unexpected(permission.error());
    }
  }
  switch (builtin) {
    case Builtin::ReactiveListMutation:
      return Value::Integer(std::bit_cast<std::int64_t>(ReactiveList::Structure(*list)));
    case Builtin::ReactiveListCheckMutation:
      return CheckStructure(*list, arguments[1]);
    case Builtin::ReactiveListCapacity:
      return ReactiveList::Capacity(*list).transform(
          [](auto value) { return Value::Integer(value); });
    case Builtin::ReactiveListGet:
    case Builtin::ReactiveListSet:
    case Builtin::ReactiveListInitialize:
      return IndexAccess(isolate, *list, builtin, arguments);
    case Builtin::ReactiveListPush:
      return ReactiveList::Push(isolate, *list, arguments[1]).transform([](auto value) {
        return Value::Integer(value);
      });
    case Builtin::ReactiveListPop:
      return ReactiveList::Pop(isolate, *list);
    case Builtin::ReactiveListShift:
      return ReactiveList::Shift(isolate, *list);
    case Builtin::ReactiveListClear:
      return VoidResult(ReactiveList::Clear(isolate, *list));
    case Builtin::ReactiveListCheckWrite:
      return Value::Null();
    case Builtin::ReactiveListReverse:
      return ReactiveList::Reverse(isolate, *list).transform([list] {
        return Value::Object(list);
      });
    case Builtin::ReactiveListReplaceAll:
    case Builtin::ReactiveListCommitReorder:
      return Overwrite(isolate, *list, builtin, arguments[1]);
    case Builtin::ReactiveListReserve:
      return Reserve(isolate, *list, arguments[1]);
    case Builtin::ReactiveListClone:
      return ReactiveList::Clone(isolate, *list).transform(Value::Object);
    default:
      return ExecuteSizedOperation(isolate, *list, builtin, arguments);
  }
}

}  // namespace vela::runtime
