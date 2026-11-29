#pragma once

#include <concepts>
#include <cstdint>
#include <expected>
#include <span>

#include "base/execution_status.h"
#include "runtime/heap/heap.h"
#include "runtime/value/value.h"

namespace vela::runtime {

class Isolate;
struct HeapObject;

// 仅提供规范布局的 const 视图；根和借用计数随作用域移动，任何别名写入都被拒绝。
template <class T>
  requires(std::same_as<T, std::int64_t> || std::same_as<T, double>)
class ReactiveListReadBorrow final {
 public:
  [[nodiscard]] static std::expected<ReactiveListReadBorrow, ExecutionStatus> Enter(
      Isolate& isolate,
      HeapObject& list);
  ~ReactiveListReadBorrow();
  ReactiveListReadBorrow(ReactiveListReadBorrow&& other) noexcept;
  ReactiveListReadBorrow(const ReactiveListReadBorrow&) = delete;
  ReactiveListReadBorrow& operator=(const ReactiveListReadBorrow&) = delete;
  ReactiveListReadBorrow& operator=(ReactiveListReadBorrow&&) = delete;
  [[nodiscard]] std::span<const T> values() const noexcept { return values_; }

 private:
  ReactiveListReadBorrow(Isolate& isolate, HeapObject& list, std::span<const T> values) noexcept;
  Isolate* isolate_;
  Value owner_;
  RootRange root_;
  std::span<const T> values_;
};

extern template class ReactiveListReadBorrow<std::int64_t>;
extern template class ReactiveListReadBorrow<double>;

}  // namespace vela::runtime
