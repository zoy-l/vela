#pragma once

#include <cstdint>
#include <expected>
#include <type_traits>

#include <vela/collections.h>
#include <vela/error.h>
#include <vela/handles.h>
#include <vela/types.h>

#include "base/builtin.h"
#include "runtime/native/handle_access.h"
#include "runtime/native/host_collection.h"
#include "runtime/reactivity/list.h"
#include "runtime/reactivity/list_borrow.h"

namespace vela {

template <class T>
[[nodiscard]] Result<Local<ReactiveList<T>>> CreateReactiveList(HandleScope& scope) {
  return internal::CreateBuiltinContainer<ReactiveList<T>>(scope);
}

template <class T>
[[nodiscard]] Result<Local<ReactiveList<T>>> CreateReactiveList(HandleScope& scope,
                                                                const Type<ReactiveList<T>>& type) {
  return internal::CreateTypedContainer(scope, type);
}

template <class T>
template <class U>
  requires(std::is_same_v<U, T> && internal::ReactiveListType<U>::kIsList)
Result<HostValue<typename internal::ReactiveListType<U>::Element>> Local<T>::Get(
    HandleScope& scope,
    std::int64_t index) const {
  using Element = internal::ReactiveListType<U>::Element;
  return internal::CallHostContainer<Element, T, std::int64_t>(scope, Builtin::ReactiveListGet,
                                                               *this, index);
}

template <class T>
template <class U>
  requires(std::is_same_v<U, T> && internal::ReactiveListType<U>::kIsList)
Result<void> Local<T>::Set(HandleScope& scope,
                           std::int64_t index,
                           HostValue<typename internal::ReactiveListType<U>::Element> value) const {
  using Element = internal::ReactiveListType<U>::Element;
  return internal::CallHostContainer<void, T, std::int64_t, Element>(
      scope, Builtin::ReactiveListSet, *this, index, value);
}

template <class T>
Result<std::int64_t> Local<T>::Length(HandleScope& scope) const
  requires internal::ReactiveListType<T>::kIsList
{
  return internal::CallHostContainer<std::int64_t, T>(scope, Builtin::ReactiveListLength, *this);
}

template <class T>
std::int64_t Local<T>::Capacity() const noexcept
  requires internal::ReactiveListType<T>::kIsList
{
  return *runtime::ReactiveList::Capacity(*internal::HandleAccess::Read(*this).AsObject());
}

template <class T>
Result<void> Local<T>::Reserve(HandleScope& scope, std::int64_t capacity) const
  requires internal::ReactiveListType<T>::kIsList
{
  return internal::CallHostContainer<void, T, std::int64_t>(scope, Builtin::ReactiveListReserve,
                                                            *this, capacity);
}

template <class T>
Result<void> Local<T>::Clear(HandleScope& scope) const
  requires internal::ReactiveListType<T>::kIsList
{
  return internal::CallHostContainer<void, T>(scope, Builtin::ReactiveListClear, *this);
}

template <class T>
Result<void> Local<T>::Reverse(HandleScope& scope) const
  requires internal::ReactiveListType<T>::kIsList
{
  return internal::CallHostContainer<void, T>(scope, Builtin::ReactiveListReverse, *this);
}

template <class T>
Result<Local<T>> Local<T>::Clone(HandleScope& scope) const
  requires internal::ReactiveListType<T>::kIsList
{
  return internal::CallHostContainer<T, T>(scope, Builtin::ReactiveListClone, *this);
}

template <class T>
template <class U>
  requires(std::is_same_v<U, T> && internal::ReactiveListType<U>::kIsList)
Result<std::int64_t> Local<T>::Push(
    HandleScope& scope,
    HostValue<typename internal::ReactiveListType<U>::Element> value) const {
  using Element = internal::ReactiveListType<U>::Element;
  return internal::CallHostContainer<std::int64_t, T, Element>(scope, Builtin::ReactiveListPush,
                                                               *this, value);
}

template <class T>
template <class U>
  requires(std::is_same_v<U, T> && internal::ReactiveListType<U>::kIsList)
Result<HostValue<Nullable<typename internal::ReactiveListType<U>::Element>>> Local<T>::Pop(
    HandleScope& scope) const {
  using Element = internal::ReactiveListType<U>::Element;
  return internal::CallHostContainer<Nullable<Element>, T>(scope, Builtin::ReactiveListPop, *this);
}

template <class T>
template <class U>
  requires(std::is_same_v<U, T> && internal::ReactiveListType<U>::kIsList)
Result<HostValue<Nullable<typename internal::ReactiveListType<U>::Element>>> Local<T>::Shift(
    HandleScope& scope) const {
  using Element = internal::ReactiveListType<U>::Element;
  return internal::CallHostContainer<Nullable<Element>, T>(scope, Builtin::ReactiveListShift,
                                                           *this);
}

template <class T>
template <class U>
  requires(std::is_same_v<U, T> && internal::ReactiveListType<U>::kIsList)
Result<Local<Array<typename internal::ReactiveListType<U>::Element>>> Local<T>::ToArray(
    HandleScope& scope) const {
  using Array = ::vela::Array<typename internal::ReactiveListType<U>::Element>;
  return internal::CallHostContainer<Array, T>(scope, Builtin::ReactiveListToArray, *this);
}

template <class T>
template <class U>
  requires(std::is_same_v<U, T> && internal::ReactiveListType<U>::kIsList)
Result<Local<Array<typename internal::ReactiveListType<U>::Element>>>
Local<T>::Slice(HandleScope& scope, std::int64_t start, std::int64_t end) const {
  using Array = ::vela::Array<typename internal::ReactiveListType<U>::Element>;
  return internal::CallHostContainer<Array, T, std::int64_t, std::int64_t>(
      scope, Builtin::ReactiveListSlice, *this, start, end);
}

template <class T>
template <class U>
  requires(std::is_same_v<U, T> && internal::ReactiveListType<U>::kIsList)
Result<Local<Array<typename internal::ReactiveListType<U>::Element>>> Local<T>::Splice(
    HandleScope& scope,
    std::int64_t start,
    std::int64_t count,
    Local<Array<typename internal::ReactiveListType<U>::Element>> items) const {
  using Array = ::vela::Array<typename internal::ReactiveListType<U>::Element>;
  return internal::CallHostContainer<Array, T, std::int64_t, std::int64_t, Array>(
      scope, Builtin::ReactiveListSplice, *this, start, count, items);
}

template <class T>
template <class U>
  requires(std::is_same_v<U, T> && internal::ReactiveListType<U>::kIsList)
Result<void> Local<T>::ReplaceAll(
    HandleScope& scope,
    Local<Array<typename internal::ReactiveListType<U>::Element>> items) const {
  using Array = ::vela::Array<typename internal::ReactiveListType<U>::Element>;
  return internal::CallHostContainer<void, T, Array>(scope, Builtin::ReactiveListReplaceAll, *this,
                                                     items);
}

template <class T>
template <class U>
  requires(std::is_same_v<U, T> && internal::ReactiveListType<U>::kIsList)
Result<std::int64_t> Local<T>::PushMany(
    HandleScope& scope,
    Local<Array<typename internal::ReactiveListType<U>::Element>> items) const {
  using Array = ::vela::Array<typename internal::ReactiveListType<U>::Element>;
  return internal::CallHostContainer<std::int64_t, T, Array>(scope, Builtin::ReactiveListPushMany,
                                                             *this, items);
}

template <class T>
template <class U>
  requires(std::is_same_v<U, T> && internal::ReactiveListType<U>::kIsList)
Result<std::int64_t> Local<T>::Unshift(
    HandleScope& scope,
    Local<Array<typename internal::ReactiveListType<U>::Element>> items) const {
  using Array = ::vela::Array<typename internal::ReactiveListType<U>::Element>;
  return internal::CallHostContainer<std::int64_t, T, Array>(scope, Builtin::ReactiveListUnshift,
                                                             *this, items);
}

template <class T>
template <class U>
  requires(std::is_same_v<U, T> && internal::ReactiveListType<U>::kIsList)
Result<void> Local<T>::Fill(HandleScope& scope,
                            HostValue<typename internal::ReactiveListType<U>::Element> value,
                            std::int64_t start,
                            std::int64_t end) const {
  using Element = internal::ReactiveListType<U>::Element;
  return internal::CallHostContainer<void, T, Element, std::int64_t, std::int64_t>(
      scope, Builtin::ReactiveListFill, *this, value, start, end);
}

template <class T>
  requires(std::is_same_v<T, std::int64_t> || std::is_same_v<T, double>)
[[nodiscard]] Result<runtime::ReactiveListReadBorrow<T>> BorrowReactiveList(
    HandleScope& scope,
    Local<ReactiveList<T>> list) {
  const auto encoded = internal::EncodeHostValue<ReactiveList<T>>(scope, list);
  if (!encoded) {
    return std::unexpected(encoded.error());
  }
  return runtime::ReactiveListReadBorrow<T>::Enter(scope.isolate(), *encoded->AsObject())
      .transform_error(Error::FromStatus);
}

}  // namespace vela
