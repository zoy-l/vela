#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <expected>
#include <optional>
#include <span>
#include <string_view>
#include <tuple>
#include <type_traits>
#include <utility>

#include <vela/error.h>
#include <vela/handles.h>
#include <vela/types.h>

#include "base/execution_status.h"
#include "runtime/async/future.h"
#include "runtime/heap/heap.h"
#include "runtime/heap/host_root.h"
#include "runtime/native/handle_access.h"
#include "runtime/native/host_callback.h"
#include "runtime/strings/string.h"
#include "runtime/value/object.h"
#include "runtime/value/value.h"

namespace vela::runtime {
class NativeExecution;
}

namespace vela::internal {

enum class HostPresence : std::uint8_t { Missing, Present };

[[nodiscard]] Error CaptureHostError(runtime::Isolate& isolate,
                                     ExecutionStatus status,
                                     runtime::Value payload,
                                     runtime::FutureDiagnostic diagnostic);
[[nodiscard]] Error CaptureHostError(runtime::NativeExecution& execution, ExecutionStatus status);
[[nodiscard]] ExecutionStatus RestoreHostError(runtime::NativeExecution& execution, Error error);

void StoreHostResult(runtime::Heap& heap, runtime::Value& output, runtime::Value value) noexcept;

[[nodiscard]] inline std::string_view HostStringUtf8(runtime::Value value) noexcept {
  return value.AsString()->value();
}
[[nodiscard]] Result<void> CreateHostString(HandleScope& scope,
                                            std::string_view text,
                                            runtime::Value& output);
[[nodiscard]] Result<void> CastHostValue(HandleScope& scope,
                                         runtime::Value value,
                                         runtime::TypeConstraint type,
                                         runtime::Value& output);
[[nodiscard]] Result<void> InvokeHostCallable(runtime::Isolate& isolate,
                                              runtime::Value callable,
                                              std::span<const runtime::Value> arguments,
                                              runtime::Value& output);

template <class T>
HostValue<T> DecodeHostScalar(runtime::Value value) {
  if constexpr (requires { typename HostValueType<T>::Payload; }) {
    if (value.IsNull()) {
      return std::nullopt;
    }
    return DecodeHostScalar<typename HostValueType<T>::Payload>(value);
  } else if constexpr (std::is_same_v<T, Null> || std::is_same_v<T, Nullable<Never>> ||
                       std::is_same_v<T, Nullable<Null>>) {
    return nullptr;
  } else if constexpr (std::is_same_v<T, bool>) {
    return value.AsBoolean();
  } else if constexpr (std::is_same_v<T, std::int64_t>) {
    return value.AsInteger();
  } else {
    static_assert(std::is_same_v<T, double>);
    return value.AsDouble();
  }
}

template <class T>
HostValue<T> DecodeHostLocal(Local<Value> value) {
  if constexpr (requires { typename HostValueType<T>::Payload; }) {
    if (HandleAccess::Read(value).IsNull()) {
      return std::nullopt;
    }
    return DecodeHostLocal<typename HostValueType<T>::Payload>(value);
  } else {
    return HandleAccess::Rebind<T>(value);
  }
}

template <class T>
runtime::Value EncodeHostScalar(const HostValue<T>& value) {
  if constexpr (requires { typename HostValueType<T>::Payload; }) {
    return value ? EncodeHostScalar<typename HostValueType<T>::Payload>(*value)
                 : runtime::Value::Null();
  } else if constexpr (std::is_same_v<T, Null> || std::is_same_v<T, Nullable<Never>> ||
                       std::is_same_v<T, Nullable<Null>>) {
    return runtime::Value::Null();
  } else if constexpr (std::is_same_v<T, bool>) {
    return runtime::Value::Boolean(value);
  } else if constexpr (std::is_same_v<T, std::int64_t>) {
    return runtime::Value::Integer(value);
  } else {
    static_assert(std::is_same_v<T, double>);
    return runtime::Value::Double(value);
  }
}

template <class T>
Result<runtime::Value> EncodeHostValue(HandleScope& scope, const HostValue<T>& value) {
  if constexpr (requires { typename HostValueType<T>::Payload; }) {
    return value ? EncodeHostValue<typename HostValueType<T>::Payload>(scope, *value)
                 : Result<runtime::Value>(runtime::Value::Null());
  } else if constexpr (!HostValueType<T>::kManaged) {
    return EncodeHostScalar<T>(value);
  } else {
    if (&scope.isolate() != &value.isolate()) {
      return std::unexpected(Error::FromStatus(ExecutionStatus::InvalidIsolate));
    }
    return HandleAccess::Read(value);
  }
}

template <class... Args>
Result<std::array<runtime::Value, sizeof...(Args)>> EncodeHostArguments(
    HandleScope& scope,
    const HostValue<Args>&... arguments) {
  std::array<runtime::Value, sizeof...(Args)> values{};
  if constexpr (sizeof...(Args) != 0) {
    std::size_t index = 0;
    Result<void> status;
    const auto encode = [&]<class T>(const HostValue<T>& value) -> Result<void> {
      auto encoded = EncodeHostValue<T>(scope, value);
      if (!encoded) {
        return std::unexpected(std::move(encoded.error()));
      }
      values[index++] = *encoded;
      return {};
    };
    const bool succeeded =
        (static_cast<bool>(status = encode.template operator()<Args>(arguments)) && ...);
    if (!succeeded) {
      return std::unexpected(std::move(status.error()));
    }
  }
  return values;
}

template <class T, class Operation>
using HostReceivedValue = std::conditional_t<
    std::is_same_v<typename std::invoke_result_t<Operation, runtime::Value&>::value_type,
                   HostPresence>,
    std::optional<HostValue<T>>,
    HostValue<T>>;

// 托管结果直接写入目标作用域；HostPresence 使缺失与存在的 null 各占一层。
template <class T, class Operation>
Result<HostReceivedValue<T, Operation>> ReceiveHostValue(HandleScope& scope,
                                                         Operation&& operation) {
  using Output = HostReceivedValue<T, Operation>;
  const auto receive = [&](runtime::Value& value, const auto& decode) -> Result<Output> {
    auto result = std::forward<Operation>(operation)(value);
    if (!result) {
      return std::unexpected(std::move(result.error()));
    }
    if constexpr (std::is_same_v<typename decltype(result)::value_type, HostPresence>) {
      if (*result == HostPresence::Missing) {
        return std::nullopt;
      }
      return Output(std::in_place, decode());
    } else if constexpr (std::is_void_v<T>) {
      return {};
    } else {
      return decode();
    }
  };
  if constexpr (HostValueType<T>::kManaged) {
    auto destination = HandleAccess::Root<Value>(scope, runtime::Value::Null());
    if (!destination) {
      return std::unexpected(std::move(destination.error()));
    }
    return receive(HandleAccess::Slot(*destination),
                   [&] { return DecodeHostLocal<T>(*destination); });
  } else {
    runtime::Value value;
    return receive(value, [&] -> HostValue<T> {
      if constexpr (!std::is_void_v<T>) {
        return DecodeHostScalar<T>(value);
      }
    });
  }
}

template <class R, class... Args>
struct HostFunctionCall<Function<R(Args...)>> final {
  template <class... Actual>
  [[clang::always_inline]] static Result<HostValue<R>>
  Call(HandleScope& scope, const Local<Function<R(Args...)>>& callable, Actual&&... arguments) {
    static_assert(
        std::is_same_v<std::tuple<std::remove_cvref_t<Actual>...>, std::tuple<HostValue<Args>...>>,
        "callback arguments must match the declared Vela types exactly");
    if (&scope.isolate() != &callable.isolate()) {
      return std::unexpected(Error::FromStatus(ExecutionStatus::InvalidIsolate));
    }
    if constexpr (kIsScalarCallback<Function<R(Args...)>>) {
      const auto& cached = callable.callback_;
      if (cached != nullptr) {
        if (const auto result = cached->Try(arguments...)) {
          return *result;
        }
      }
      const auto value = HandleAccess::Read(callable);
      if (cached == nullptr) {
        if (const auto result =
                BoundScalarCallback::Bind(scope.isolate(), value).Try(arguments...)) {
          return *result;
        }
      }
      return InvokeScalar(scope.isolate(), value, arguments...);
    } else {
      return Invoke(scope, HandleAccess::Read(callable), std::forward<Actual>(arguments)...);
    }
  }

  template <class... Actual>
  [[clang::noinline]] static Result<HostValue<R>> InvokePersistent(const runtime::HostRoot& root,
                                                                   Actual... arguments) {
    if (root.IsEmpty()) {
      return std::unexpected(Error::FromStatus(ExecutionStatus::InvalidEntry));
    }
    // 重入宿主期间原 Persistent 可以被重置；持有同一根直至完整调用返回。
    const auto retained = runtime::HostRoot(root);
    HandleScope scope(retained.isolate());
    if constexpr (kIsScalarCallback<Function<R(Args...)>>) {
      return InvokeScalar(scope.isolate(), retained.value(), std::move(arguments)...);
    } else {
      return Invoke(scope, retained.value(), std::move(arguments)...);
    }
  }

  // 该签名的实参和结果均为标量；慢调用也不借用调用方的作用域对象。
  template <class... Actual>
    requires kIsScalarCallback<Function<R(Args...)>>
  [[clang::noinline]] static Result<HostValue<R>> InvokeScalar(runtime::Isolate& isolate,
                                                               runtime::Value callable,
                                                               Actual... arguments) {
    const std::array values{EncodeHostScalar<Args>(arguments)...};
    runtime::Value output;
    auto invoked = InvokeHostCallable(isolate, callable, values, output);
    if (!invoked) {
      return std::unexpected(std::move(invoked.error()));
    }
    return DecodeHostScalar<R>(output);
  }

  template <class... Actual>
  [[clang::noinline]] static Result<HostValue<R>> Invoke(HandleScope& scope,
                                                         runtime::Value callable,
                                                         Actual&&... arguments) {
    static_assert(
        std::is_same_v<std::tuple<std::remove_cvref_t<Actual>...>, std::tuple<HostValue<Args>...>>,
        "callback arguments must match the declared Vela types exactly");
    auto values = EncodeHostArguments<Args...>(scope, std::forward<Actual>(arguments)...);
    if (!values) {
      return std::unexpected(std::move(values.error()));
    }
    return ReceiveHostValue<R>(scope, [&](runtime::Value& output) {
      return InvokeHostCallable(scope.isolate(), callable, *values, output);
    });
  }
};

}  // namespace vela::internal
