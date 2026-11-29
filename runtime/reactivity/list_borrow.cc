#include "runtime/reactivity/list_borrow.h"

#include <concepts>
#include <cstdint>
#include <expected>
#include <span>

#include "base/execution_status.h"
#include "runtime/heap/array_storage.h"
#include "runtime/heap/element_storage.h"
#include "runtime/heap/heap.h"
#include "runtime/isolate/isolate.h"
#include "runtime/reactivity/list.h"
#include "runtime/reactivity/list_storage.h"
#include "runtime/value/object.h"
#include "runtime/value/value.h"

namespace vela::runtime {

template <class T>
  requires(std::same_as<T, std::int64_t> || std::same_as<T, double>)
std::expected<ReactiveListReadBorrow<T>, ExecutionStatus> ReactiveListReadBorrow<T>::Enter(
    Isolate& isolate,
    HeapObject& list) {
  if (Heap::KindOf(list) != ObjectKind::ReactiveList) {
    return std::unexpected(ExecutionStatus::TypeError);
  }
  const auto* layout = Heap::TypeOf(Value::Object(&list)).array;
  constexpr auto kKind = std::same_as<T, std::int64_t> ? ValueKind::Integer : ValueKind::Double;
  if (layout->element.kind != kKind || layout->HasTaggedElements()) {
    return std::unexpected(ExecutionStatus::TypeError);
  }
  const auto observed = ReactiveList::Observe(isolate, list);
  if (!observed) {
    return std::unexpected(observed.error());
  }
  auto& storage = reactive_internal::List(list);
  ++storage.readers;
  const auto bytes =
      internal::ElementBytes(*storage.backing, *layout, *Heap::ArrayLength(*storage.backing));
  return ReactiveListReadBorrow(isolate, list, ElementSlots<T>(bytes));
}

template <class T>
  requires(std::same_as<T, std::int64_t> || std::same_as<T, double>)
ReactiveListReadBorrow<T>::ReactiveListReadBorrow(Isolate& isolate,
                                                  HeapObject& list,
                                                  std::span<const T> values) noexcept
    : isolate_(&isolate), owner_(Value::Object(&list)), values_(values) {
  root_.Attach(isolate.heap(), &owner_, 1);
}

template <class T>
  requires(std::same_as<T, std::int64_t> || std::same_as<T, double>)
ReactiveListReadBorrow<T>::ReactiveListReadBorrow(ReactiveListReadBorrow&& other) noexcept
    : isolate_(other.isolate_), owner_(other.owner_), values_(other.values_) {
  root_.Attach(isolate_->heap(), &owner_, 1);
  other.owner_ = Value::Null();
  other.values_ = {};
  other.root_.Detach();
}

template <class T>
  requires(std::same_as<T, std::int64_t> || std::same_as<T, double>)
ReactiveListReadBorrow<T>::~ReactiveListReadBorrow() {
  if (!owner_.IsNull()) {
    --reactive_internal::List(*owner_.AsObject()).readers;
  }
}

template class ReactiveListReadBorrow<std::int64_t>;
template class ReactiveListReadBorrow<double>;

}  // namespace vela::runtime
