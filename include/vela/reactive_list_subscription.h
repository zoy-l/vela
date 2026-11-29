#pragma once

#include <cstddef>
#include <cstdint>
#include <expected>
#include <optional>
#include <utility>

#include <vela/error.h>
#include <vela/handles.h>
#include <vela/types.h>

#include "base/execution_status.h"
#include "runtime/isolate/isolate.h"
#include "runtime/native/host_value.h"
#include "runtime/reactivity/list_batch.h"
#include "runtime/value/value.h"

namespace vela {

using runtime::ReactiveListOperationKind;

template <class T>
class ReactiveListDelivery;
template <class T>
class ReactiveListSubscription;
template <class T>
class ReactiveListBinding;

// 视图借用订阅的保根载荷；仅在对应交付被确认或订阅销毁之前使用。
template <class T>
class ReactiveListOperation final {
 public:
  [[nodiscard]] ReactiveListOperationKind kind() const noexcept { return operation_.kind(); }
  [[nodiscard]] std::uint32_t index() const noexcept { return operation_.index(); }
  [[nodiscard]] std::uint32_t removed() const noexcept { return operation_.removed(); }
  [[nodiscard]] std::uint32_t length() const noexcept { return operation_.length(); }
  [[nodiscard]] Result<HostValue<T>> Get(HandleScope& scope, std::uint32_t index) const {
    if (&scope.isolate() != isolate_) {
      return std::unexpected(Error::FromStatus(ExecutionStatus::InvalidIsolate));
    }
    return internal::ReceiveHostValue<T>(scope, [&](runtime::Value& output) -> Result<void> {
      const auto value = operation_.Get(index);
      if (!value) {
        return std::unexpected(Error::FromStatus(value.error()));
      }
      internal::StoreHostResult(scope.isolate().heap(), output, *value);
      return {};
    });
  }

 private:
  friend class ReactiveListDelivery<T>;
  ReactiveListOperation(runtime::Isolate& isolate, runtime::ReactiveListOperationView operation)
      : isolate_(&isolate), operation_(operation) {}
  runtime::Isolate* isolate_;
  runtime::ReactiveListOperationView operation_;
};

template <class T>
class ReactiveListDelivery final {
 public:
  [[nodiscard]] std::uint64_t batch() const noexcept { return delivery_.batch(); }
  [[nodiscard]] std::uint64_t start_version() const noexcept { return delivery_.start_version(); }
  [[nodiscard]] std::uint64_t end_version() const noexcept { return delivery_.end_version(); }
  [[nodiscard]] std::uint32_t start_length() const noexcept { return delivery_.start_length(); }
  [[nodiscard]] std::uint32_t end_length() const noexcept { return delivery_.end_length(); }
  [[nodiscard]] std::size_t operation_count() const noexcept { return delivery_.operation_count(); }
  [[nodiscard]] bool IsInitial() const noexcept { return delivery_.IsInitial(); }
  [[nodiscard]] Result<ReactiveListOperation<T>> Operation(std::size_t index) const {
    const auto operation = delivery_.Operation(index);
    if (!operation) {
      return std::unexpected(Error::FromStatus(operation.error()));
    }
    return ReactiveListOperation<T>(*isolate_, *operation);
  }

 private:
  friend class ReactiveListSubscription<T>;
  friend class ReactiveListBinding<T>;
  ReactiveListDelivery(runtime::Isolate& isolate, runtime::ReactiveListDelivery delivery)
      : isolate_(&isolate), delivery_(delivery) {}
  runtime::Isolate* isolate_;
  runtime::ReactiveListDelivery delivery_;
};

template <class T>
class ReactiveListSubscription final {
 public:
  [[nodiscard]] static Result<ReactiveListSubscription> Subscribe(HandleScope& scope,
                                                                  Local<ReactiveList<T>> list) {
    const auto encoded = internal::EncodeHostValue<ReactiveList<T>>(scope, list);
    if (!encoded) {
      return std::unexpected(encoded.error());
    }
    auto subscribed =
        runtime::ReactiveListSubscription::Subscribe(scope.isolate(), *encoded->AsObject());
    if (!subscribed) {
      return std::unexpected(Error::FromStatus(subscribed.error()));
    }
    return ReactiveListSubscription(scope.isolate(), std::move(*subscribed));
  }
  ~ReactiveListSubscription() = default;
  ReactiveListSubscription(ReactiveListSubscription&&) noexcept = default;
  ReactiveListSubscription(const ReactiveListSubscription&) = delete;
  ReactiveListSubscription& operator=(const ReactiveListSubscription&) = delete;
  ReactiveListSubscription& operator=(ReactiveListSubscription&&) = delete;
  [[nodiscard]] Result<std::optional<ReactiveListDelivery<T>>> Next() {
    const auto delivery = subscription_.Next();
    if (!delivery) {
      return std::unexpected(Error::FromStatus(delivery.error()));
    }
    if (!*delivery) {
      return std::nullopt;
    }
    return std::optional(ReactiveListDelivery<T>(*isolate_, **delivery));
  }
  [[nodiscard]] Result<void> Acknowledge(std::uint64_t version) noexcept {
    return subscription_.Acknowledge(version).transform_error(Error::FromStatus);
  }
  void Dispose() noexcept { subscription_.Dispose(); }

 private:
  ReactiveListSubscription(runtime::Isolate& isolate,
                           runtime::ReactiveListSubscription subscription)
      : isolate_(&isolate), subscription_(std::move(subscription)) {}
  runtime::Isolate* isolate_;
  runtime::ReactiveListSubscription subscription_;
};

}  // namespace vela
