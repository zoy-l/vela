#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <utility>

#include "base/builtin.h"
#include "base/execution_status.h"

namespace vela {

enum class Reactivity : std::uint8_t { None, Signal, Computed };
enum class ReactiveInvalidation : std::uint8_t { Dormant, Clean, Pending, Dirty };

// 私有计算单元的一个标量槽保存缓存状态和重入标记；零载荷表示尚无缓存。
// 标记在发布结果时保留，求值和迭代校验分别管理自己的生命周期。
class ComputedState final {
 public:
  enum class Flag : std::uint16_t {
    Computing = 1U << 8U,
    Evaluating = 1U << 9U,
    ValidationSegment = 1U << 12U,
    Binding = 1U << 13U,
    Watch = 1U << 14U,
    ListWatch = 1U << 15U,
  };
  static constexpr std::uint64_t kStatusMask = 0xFF;
  static constexpr std::uint64_t kReturned =
      static_cast<std::uint64_t>(ExecutionStatus::Returned) + 1;

  explicit constexpr ComputedState(std::uint64_t bits = 0) noexcept : bits_(bits) {}
  [[nodiscard]] constexpr std::uint64_t bits() const noexcept { return bits_; }
  [[nodiscard]] constexpr bool has_cache() const noexcept { return (bits_ & kStatusMask) != 0; }
  [[nodiscard]] constexpr bool has_successful_cache() const noexcept {
    return (bits_ & kStatusMask) == kReturned;
  }
  [[nodiscard]] constexpr bool has_ready_cache() const noexcept {
    return has_successful_cache() && !HasFlag(Flag::Computing);
  }
  // 仅已缓存状态可解码；空状态不伪装为 Returned。
  [[nodiscard]] constexpr ExecutionStatus status() const noexcept {
    return static_cast<ExecutionStatus>((bits_ & kStatusMask) - 1);
  }
  [[nodiscard]] constexpr bool HasFlag(Flag flag) const noexcept {
    return (bits_ & static_cast<std::uint64_t>(flag)) != 0;
  }
  constexpr void SetFlag(Flag flag) noexcept { bits_ |= static_cast<std::uint64_t>(flag); }
  constexpr void ClearFlag(Flag flag) noexcept { bits_ &= ~static_cast<std::uint64_t>(flag); }
  constexpr void Cache(ExecutionStatus status) noexcept {
    bits_ = (bits_ & ~kStatusMask) | (static_cast<std::uint64_t>(status) + 1);
  }
  constexpr void ClearCache() noexcept { bits_ &= ~kStatusMask; }
  [[nodiscard]] constexpr ReactiveInvalidation invalidation() const noexcept {
    return static_cast<ReactiveInvalidation>((bits_ & kInvalidationMask) >> kInvalidationShift);
  }
  constexpr void SetInvalidation(ReactiveInvalidation invalidation) noexcept {
    bits_ = (bits_ & ~kInvalidationMask) |
            (static_cast<std::uint64_t>(invalidation) << kInvalidationShift);
  }

 private:
  static constexpr unsigned kInvalidationShift = 10;
  static constexpr std::uint64_t kInvalidationMask = std::uint64_t{3} << kInvalidationShift;
  std::uint64_t bits_;
};

[[nodiscard]] constexpr bool IsReactiveListBuiltin(Builtin builtin) noexcept {
  return builtin >= Builtin::ReactiveListLength && builtin <= Builtin::ReactiveListCheckWrite;
}

[[nodiscard]] constexpr bool HasReactiveHandleLayoutArgument(Builtin builtin) noexcept {
  return builtin == Builtin::ReactiveWatch || builtin == Builtin::ReactiveWatchList ||
         builtin == Builtin::ReactiveScope;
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
  State,
  Value,
  Observer,
  SourceRecord,
  DependencyCursor,
  Epoch,
  DependencyHead,
  SuccessfulEpoch,
  Function,
  DependencyIndex,
  // 休眠缓存的校验世代，或活跃单元所属的共享校验段头。
  ValidationData,
  Failure,
  BorrowedGetterEntry,
  BorrowedGetterFunction,
  BorrowedGetterState,
  GlobalSignalSumArray,
  GlobalSignalSumPlan,
  Count,
};

inline constexpr auto kComputedStorageFieldCount =
    static_cast<std::uint32_t>(ComputedStorageField::Count);

enum class ComputedStorageKind : std::uint8_t { Payload, Scalar, Reference };

[[nodiscard]] constexpr ComputedStorageKind ComputedFieldKind(ComputedStorageField field) noexcept {
  switch (field) {
    case ComputedStorageField::State:
    case ComputedStorageField::Observer:
    case ComputedStorageField::SourceRecord:
    case ComputedStorageField::DependencyCursor:
    case ComputedStorageField::Epoch:
    case ComputedStorageField::DependencyHead:
    case ComputedStorageField::ValidationData:
    case ComputedStorageField::BorrowedGetterEntry:
    case ComputedStorageField::BorrowedGetterFunction:
    case ComputedStorageField::GlobalSignalSumArray:
    case ComputedStorageField::GlobalSignalSumPlan:
      return ComputedStorageKind::Payload;
    case ComputedStorageField::SuccessfulEpoch:
      // 成功世代的 Null 区分尚无成功读集，不能与首次成功的世代零混同。
      return ComputedStorageKind::Scalar;
    case ComputedStorageField::Function:
    case ComputedStorageField::Value:
    case ComputedStorageField::Failure:
    case ComputedStorageField::DependencyIndex:
    case ComputedStorageField::BorrowedGetterState:
      return ComputedStorageKind::Reference;
    case ComputedStorageField::Count:
      std::unreachable();
  }
  std::unreachable();
}

[[nodiscard]] constexpr bool IsComputedPayloadField(ComputedStorageField field) noexcept {
  return ComputedFieldKind(field) == ComputedStorageKind::Payload;
}

inline constexpr auto kComputedReferenceFields = [] {
  constexpr auto count = [] {
    std::size_t references = 0;
    for (std::uint32_t slot = 0; slot < kComputedStorageFieldCount; ++slot) {
      references += ComputedFieldKind(static_cast<ComputedStorageField>(slot)) ==
                    ComputedStorageKind::Reference;
    }
    return references;
  }();
  std::array<std::uint32_t, count> fields{};
  std::size_t index = 0;
  for (std::uint32_t slot = 0; slot < kComputedStorageFieldCount; ++slot) {
    if (ComputedFieldKind(static_cast<ComputedStorageField>(slot)) ==
        ComputedStorageKind::Reference) {
      fields[index++] = slot;
    }
  }
  return fields;
}();

enum class WatchStorageField : std::uint8_t {
  Computation,
  Callback,
  Baseline,
  ScopeEntry,
  ListProgram,
  ListBatches,
  Count,
};

struct ReactiveListWatchLayouts final {
  std::uint32_t batch;
  std::uint32_t operation;
};

enum class ListBatchField : std::uint8_t {
  Batch,
  StartVersion,
  EndVersion,
  StartLength,
  EndLength,
  Initial,
  Operations,
};

enum class ListOperationField : std::uint8_t { ReplaceAll, Index, Removed, Values };

enum class ReactiveScopeField : std::uint8_t { Value, FirstEntry, ParentEntry, Closed };

}  // namespace vela
