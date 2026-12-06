#pragma once

#include <expected>
#include <optional>
#include <type_traits>
#include <utility>

#include <absl/functional/any_invocable.h>

#include <vela/error.h>
#include <vela/handles.h>
#include <vela/reactive_list_subscription.h>
#include <vela/types.h>

#include "base/execution_status.h"
#include "runtime/isolate/isolate.h"
#include "runtime/native/host_value.h"
#include "runtime/reactivity/binding.h"
#include "runtime/reactivity/list_batch.h"
#include "runtime/value/value.h"

namespace vela {

using runtime::ReactiveCommit;

template <class T>
struct ReactiveBindingCallbacks final {
  absl::AnyInvocable<Result<ReactiveCommit>(HandleScope&, HostValue<T>)> commit;
  absl::AnyInvocable<void()> effect;
  absl::AnyInvocable<void()> cleanup;
};

// commit 中建立宿主模型，effect 才执行挂载等动作；局部句柄仅在本次 commit 内有效。
template <class T>
class ReactiveReadBinding final {
 public:
  [[nodiscard]] static Result<ReactiveReadBinding> Subscribe(
      HandleScope& scope,
      Local<ReactiveRead<T>> read,
      ReactiveBindingCallbacks<T> callbacks) {
    const auto encoded = internal::EncodeHostValue<ReactiveRead<T>>(scope, read);
    if (!encoded) {
      return std::unexpected(encoded.error());
    }
    if (!callbacks.commit) {
      return std::unexpected(Error::FromStatus(ExecutionStatus::TypeError));
    }
    auto& isolate = scope.isolate();
    auto binding = runtime::ReactiveReadBinding::Subscribe(
        isolate, *encoded,
        {
            .commit = [&isolate, action = std::move(callbacks.commit)](
                          runtime::NativeExecution& execution, runtime::Value value) mutable
                -> std::expected<ReactiveCommit, ExecutionStatus> {
              HandleScope handles(isolate);
              auto decoded = internal::ReceiveHostValue<T>(
                  handles, [&](runtime::Value& output) -> Result<void> {
                    internal::StoreHostResult(isolate.heap(), output, value);
                    return {};
                  });
              if (!decoded) {
                return std::unexpected(
                    internal::RestoreHostError(execution, std::move(decoded.error())));
              }
              return action(handles, *decoded).transform_error([&](Error error) {
                return internal::RestoreHostError(execution, std::move(error));
              });
            },
            .effect = std::move(callbacks.effect),
            .cleanup = std::move(callbacks.cleanup),
        });
    if (!binding) {
      return std::unexpected(Error::FromStatus(binding.error()));
    }
    return ReactiveReadBinding(isolate, std::move(*binding));
  }
  ~ReactiveReadBinding() = default;
  ReactiveReadBinding(ReactiveReadBinding&&) noexcept = default;
  ReactiveReadBinding(const ReactiveReadBinding&) = delete;
  ReactiveReadBinding& operator=(const ReactiveReadBinding&) = delete;
  ReactiveReadBinding& operator=(ReactiveReadBinding&&) = delete;
  [[nodiscard]] Result<void> Rebind(HandleScope& scope, Local<ReactiveRead<T>> read) {
    if (&scope.isolate() != isolate_) {
      return std::unexpected(Error::FromStatus(ExecutionStatus::InvalidIsolate));
    }
    const auto encoded = internal::EncodeHostValue<ReactiveRead<T>>(scope, read);
    if (!encoded) {
      return std::unexpected(encoded.error());
    }
    return binding_.Rebind(*encoded).transform_error(Error::FromStatus);
  }
  [[nodiscard]] bool IsDisposed() const noexcept { return binding_.IsDisposed(); }
  void Dispose() noexcept { binding_.Dispose(); }

 private:
  ReactiveReadBinding(runtime::Isolate& isolate, runtime::ReactiveReadBinding binding)
      : isolate_(&isolate), binding_(std::move(binding)) {}
  runtime::Isolate* isolate_;
  runtime::ReactiveReadBinding binding_;
};

template <class T>
struct ReactiveListBindingCallbacks final {
  absl::AnyInvocable<Result<ReactiveCommit>(HandleScope&,
                                            const std::optional<ReactiveListDelivery<T>>&)>
      commit;
  absl::AnyInvocable<void()> effect;
  absl::AnyInvocable<void()> cleanup;
};

// 每个成功 commit 消费一个完整批次；失败必须保留原模型，游标只在成功后推进。
// null 表示解除列表输入。回放阶段只修改私有模型，最终 effect 再协调节点。
template <class T>
class ReactiveListBinding final {
 public:
  template <class R>
    requires(std::is_same_v<R, ReactiveList<T>> || std::is_same_v<R, Nullable<ReactiveList<T>>>)
  [[nodiscard]] static Result<ReactiveListBinding> Subscribe(
      HandleScope& scope,
      Local<ReactiveRead<R>> read,
      ReactiveListBindingCallbacks<T> callbacks) {
    const auto encoded = internal::EncodeHostValue<ReactiveRead<R>>(scope, read);
    if (!encoded) {
      return std::unexpected(encoded.error());
    }
    if (!callbacks.commit) {
      return std::unexpected(Error::FromStatus(ExecutionStatus::TypeError));
    }
    auto& isolate = scope.isolate();
    auto binding = runtime::ReactiveReadBinding::SubscribeList(
        isolate, *encoded,
        {
            .commit = [&isolate, action = std::move(callbacks.commit)](
                          runtime::NativeExecution& execution,
                          const std::optional<runtime::ReactiveListDelivery>& delivery) mutable
                -> std::expected<ReactiveCommit, ExecutionStatus> {
              HandleScope handles(isolate);
              std::optional<ReactiveListDelivery<T>> typed;
              if (delivery) {
                typed = ReactiveListDelivery<T>(isolate, *delivery);
              }
              return action(handles, typed).transform_error([&](Error error) {
                return internal::RestoreHostError(execution, std::move(error));
              });
            },
            .effect = std::move(callbacks.effect),
            .cleanup = std::move(callbacks.cleanup),
        });
    if (!binding) {
      return std::unexpected(Error::FromStatus(binding.error()));
    }
    return ReactiveListBinding(isolate, std::move(*binding));
  }
  ~ReactiveListBinding() = default;
  ReactiveListBinding(ReactiveListBinding&&) noexcept = default;
  ReactiveListBinding(const ReactiveListBinding&) = delete;
  ReactiveListBinding& operator=(const ReactiveListBinding&) = delete;
  ReactiveListBinding& operator=(ReactiveListBinding&&) = delete;
  template <class R>
    requires(std::is_same_v<R, ReactiveList<T>> || std::is_same_v<R, Nullable<ReactiveList<T>>>)
  [[nodiscard]] Result<void> Rebind(HandleScope& scope, Local<ReactiveRead<R>> read) {
    if (&scope.isolate() != isolate_) {
      return std::unexpected(Error::FromStatus(ExecutionStatus::InvalidIsolate));
    }
    const auto encoded = internal::EncodeHostValue<ReactiveRead<R>>(scope, read);
    if (!encoded) {
      return std::unexpected(encoded.error());
    }
    return binding_.Rebind(*encoded).transform_error(Error::FromStatus);
  }
  [[nodiscard]] bool IsDisposed() const noexcept { return binding_.IsDisposed(); }
  void Dispose() noexcept { binding_.Dispose(); }

 private:
  ReactiveListBinding(runtime::Isolate& isolate, runtime::ReactiveReadBinding binding)
      : isolate_(&isolate), binding_(std::move(binding)) {}
  runtime::Isolate* isolate_;
  runtime::ReactiveReadBinding binding_;
};

}  // namespace vela
