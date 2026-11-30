#pragma once

#include <cstdint>
#include <optional>

#include "base/builtin.h"

namespace vela {

enum class Reactivity : std::uint8_t { None, Signal, Computed };

[[nodiscard]] constexpr bool IsReactiveListBuiltin(Builtin builtin) noexcept {
  return builtin >= Builtin::ReactiveListLength && builtin <= Builtin::ReactiveListCheckWrite;
}

[[nodiscard]] constexpr std::optional<Builtin> ReactiveListBuiltin(Builtin builtin) noexcept {
  switch (builtin) {
    case Builtin::ArrayLength:
      return Builtin::ReactiveListLength;
    case Builtin::ArrayCapacity:
      return Builtin::ReactiveListCapacity;
    case Builtin::ArrayPush:
      return Builtin::ReactiveListPush;
    case Builtin::ArrayPushMany:
      return Builtin::ReactiveListPushMany;
    case Builtin::ArrayPop:
      return Builtin::ReactiveListPop;
    case Builtin::ArrayShift:
      return Builtin::ReactiveListShift;
    case Builtin::ArrayUnshift:
      return Builtin::ReactiveListUnshift;
    case Builtin::ArraySplice:
      return Builtin::ReactiveListSplice;
    case Builtin::ArraySlice:
      return Builtin::ReactiveListSlice;
    case Builtin::ArrayFill:
      return Builtin::ReactiveListFill;
    case Builtin::ArrayReverse:
      return Builtin::ReactiveListReverse;
    case Builtin::ArrayClear:
      return Builtin::ReactiveListClear;
    case Builtin::ArrayReserve:
      return Builtin::ReactiveListReserve;
    case Builtin::ArrayMutation:
      return Builtin::ReactiveListMutation;
    case Builtin::ArrayCheckMutation:
      return Builtin::ReactiveListCheckMutation;
    case Builtin::ArraySortDefault:
      return Builtin::ReactiveListSortDefault;
    default:
      return std::nullopt;
  }
}

// 编译器分配的私有计算单元与运行时共用布局；所有缓存和前向依赖均由 GC 管理。
enum class ComputedStorageField : std::uint8_t {
  Function,
  Value,
  Failure,
  Dependencies,
  DependencyHead,
  ValidationEpoch,
  Status,
  Epoch,
  Computing,
  Evaluating,
  Observer,
  DependencyCursor,
  SuccessfulEpoch,
  SourceRecord,
  Count,
};

inline constexpr auto kComputedStorageFieldCount =
    static_cast<std::uint32_t>(ComputedStorageField::Count);

enum class WatchStorageField : std::uint8_t {
  Computation,
  Callback,
  Baseline,
  Candidate,
  Failure,
  Count,
};

}  // namespace vela
