#pragma once

#include <expected>
#include <utility>

#include <vela/error.h>
#include <vela/handles.h>
#include <vela/reactive_binding.h>            // IWYU pragma: export
#include <vela/reactive_list.h>               // IWYU pragma: export
#include <vela/reactive_list_subscription.h>  // IWYU pragma: export

#include "runtime/heap/heap.h"
#include "runtime/isolate/isolate.h"
#include "runtime/reactivity/context.h"
#include "runtime/value/value.h"

namespace vela {

// 借用 HandleScope 所属 Isolate，必须在 Isolate 销毁前退出；失败不授予任何写权限。
class ReactiveUpdateScope final {
 public:
  [[nodiscard]] static Result<ReactiveUpdateScope> Enter(HandleScope& scope) noexcept {
    auto entered = runtime::ReactiveUpdateScope::Enter(scope.isolate().reactivity());
    if (!entered) {
      return std::unexpected(Error::FromStatus(entered.error()));
    }
    return ReactiveUpdateScope(scope.isolate(), std::move(*entered));
  }
  ~ReactiveUpdateScope() = default;
  ReactiveUpdateScope(ReactiveUpdateScope&& other) noexcept
      : isolate_(other.isolate_), scope_(std::move(other.scope_)) {
    other.root_.Detach();
    root_.Attach(isolate_->heap(), &lifetime_, 1);
  }
  ReactiveUpdateScope(const ReactiveUpdateScope&) = delete;
  ReactiveUpdateScope& operator=(const ReactiveUpdateScope&) = delete;
  ReactiveUpdateScope& operator=(ReactiveUpdateScope&&) = delete;

 private:
  ReactiveUpdateScope(runtime::Isolate& isolate, runtime::ReactiveUpdateScope scope) noexcept
      : isolate_(&isolate), scope_(std::move(scope)) {
    root_.Attach(isolate.heap(), &lifetime_, 1);
  }
  runtime::Isolate* isolate_;
  runtime::Value lifetime_;
  runtime::RootRange root_;
  runtime::ReactiveUpdateScope scope_;
};

}  // namespace vela
