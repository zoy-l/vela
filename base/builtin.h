#pragma once

#include <cstddef>
#include <cstdint>

#include "base/arity.h"

namespace vela {

inline constexpr std::size_t kUtcComponentCount = 7;
inline constexpr std::size_t kDynamicOperationArity = 5;
inline constexpr std::size_t kReflectionOperationArity = 6;
inline constexpr std::size_t kReflectionInvokeHeaderArity = 3;
inline constexpr std::size_t kReactiveListWatchArity = 5;
inline constexpr std::size_t kTestRegistrationArity = 8;

// 编译器与运行时共享的内建调用编号，不携带前端或运行时对象。
enum class Builtin : std::uint8_t {
  ScalarToString,
  ArrayJoin,
  NewMutableString,
  MutableStringAppend,
  MutableStringToString,
  StringLength,
  StringByteLength,
  StringSlice,
  StringIsCodePointBoundary,
  StringSliceBytes,
  StringReplaceBytes,
  StringByteOffsetAt,
  StringTrim,
  StringIndexOf,
  StringIncludes,
  StringStartsWith,
  StringEndsWith,
  StringIndex,
  NumericToInt,
  NumericToDouble,
  ArrayLength,
  StringCodePoints,
  StringGraphemes,
  StringGraphemeLength,
  StringGraphemeSlice,
  CollectionSize,
  SetAdd,
  CollectionHas,
  CollectionDelete,
  CollectionClear,
  MapGet,
  MapSet,
  CollectionKeys,
  CollectionValues,
  ArraySlice,
  ArrayIncludes,
  ArrayFill,
  ArrayReverse,
  SetUnion,
  SetIntersection,
  SetDifference,
  ArrayCapacity,
  ArrayPush,
  ArrayPop,
  ArrayPushMany,
  ArrayShift,
  ArrayUnshift,
  ArraySplice,
  ArraySortDefault,
  ArraySortIntAscending,
  ArraySortIntDescending,
  ArrayClear,
  ArrayReserve,
  ArrayMutation,
  ArrayCheckMutation,
  StringToLowerCase,
  StringToUpperCase,
  IntParse,
  IntTryParse,
  DoubleParse,
  DoubleTryParse,
  DateParse,
  DateToISOString,
  DateFromUTC,
  DateToUTC,
  NewByteArray,
  ByteArrayFrom,
  ByteArrayLength,
  ByteArraySlice,
  ByteArrayGetIndex,
  ByteArraySetIndex,
  ByteDataView,
  ByteDataLength,
  ByteDataGetInt8,
  ByteDataSetInt8,
  ByteDataGetUint8,
  ByteDataSetUint8,
  ByteDataGetInt16,
  ByteDataSetInt16,
  ByteDataGetUint16,
  ByteDataSetUint16,
  ByteDataGetInt32,
  ByteDataSetInt32,
  ByteDataGetUint32,
  ByteDataSetUint32,
  ByteDataGetInt64,
  ByteDataSetInt64,
  ByteDataGetFloat32,
  ByteDataSetFloat32,
  ByteDataGetFloat64,
  ByteDataSetFloat64,
  NewRegExp,
  RegExpEscape,
  RegExpPattern,
  RegExpIsMultiLine,
  RegExpIsCaseSensitive,
  RegExpIsDotAll,
  RegExpIsUnicode,
  RegExpHasMatch,
  RegExpFirstMatch,
  RegExpAllMatches,
  RegExpMatchAsPrefix,
  RegExpStringMatch,
  RegExpMatchStart,
  RegExpMatchEnd,
  RegExpMatchInput,
  RegExpMatchPattern,
  RegExpMatchGroupCount,
  RegExpMatchGroupNames,
  RegExpMatchGroup,
  RegExpMatchGroups,
  RegExpMatchNamedGroup,
  JsonParse,
  JsonTypedParse,
  JsonSafeParse,
  JsonStringify,
  // 参数为 [整数族 Opcode 选择子, left, right]；选择子只表示运算，实际类型由 Value 决定。
  DynamicBinary,
  DynamicNegate,
  DynamicIndexRead,
  DynamicIndexWrite,
  BindRuntimeType,
  DynamicCall,
  DynamicMemberGet,
  DynamicMemberSet,
  DynamicResolveCall,
  DynamicMethodCall,
  DynamicIndexPlace,
  DynamicMemberPlace,
  DynamicProjectPlace,
  DynamicPlaceRead,
  DynamicPlaceWrite,
  DynamicPlaceMemberGet,
  DynamicPlaceResolveCall,
  DynamicArrayPrepare,
  DynamicArrayCallback,
  DynamicArrayOutput,
  DynamicArrayInvoke,
  DynamicArrayValidate,
  DynamicArrayAppend,
  DynamicAsync,
  CheckFuturePayload,
  TestRegister,
  TestInspect,
  TestSame,
  TestControl,
  MockInspect,
  Reflection,
  ReflectionTypeInfo,
  // 可变调用窗口：[operation, descriptor, receiver, value, name, ...]。
  ReflectionInvoke,
  ScalarTextLength,
  StringCodePointAt,
  MutableStringAppendCodePoint,
  ReactiveUpdate,
  ReactiveReadField,
  ReactiveReadComputed,
  ReactiveReadComputedField,
  ReactiveReadStorageField,
  ReactiveWriteField,
  ReactiveInitializeField,
  ReactiveWatch,
  ReactiveWatchList,
  ReactiveDispose,
  ReactiveListLength,
  ReactiveListCapacity,
  ReactiveListGet,
  ReactiveListSet,
  ReactiveListInitialize,
  ReactiveListPush,
  ReactiveListPushMany,
  ReactiveListPop,
  ReactiveListShift,
  ReactiveListUnshift,
  ReactiveListSplice,
  ReactiveListReplaceAll,
  ReactiveListSlice,
  ReactiveListFill,
  ReactiveListReverse,
  ReactiveListClear,
  ReactiveListReserve,
  ReactiveListMutation,
  ReactiveListCheckMutation,
  ReactiveListClone,
  ReactiveListToArray,
  ReactiveListSortDefault,
  ReactiveListCommitReorder,
  ReactiveListCheckWrite,
  JsonStringifyIntegerRecords,
  JsonPrivateParse,
  JsonPrivateRead,
  JsonPrivateSafeParse,
  JsonPrivateResultRead,
  JsonPrivateErrorCompare,
  ArrayFindInt,
  ReactiveScope,
  ReactiveScopeValue,
  ReactiveScopeDispose,
  ReactiveOnDispose,
  ReactiveScopeOnDispose,
  ReactiveUntrack,
  ArrayIntegerDifferencesFit,
  ArrayPredicateCanInline,
  ArrayFilterIntLess,
  ArrayTrySumInt,
  Count,
};

[[nodiscard]] constexpr bool IsGuardedArrayScan(Builtin builtin) noexcept {
  return builtin == Builtin::ArrayPredicateCanInline || builtin == Builtin::ArrayTrySumInt;
}

[[nodiscard]] constexpr bool IsArrayMetadataRead(Builtin builtin) noexcept {
  switch (builtin) {
    case Builtin::ArrayLength:
    case Builtin::ArrayCapacity:
    case Builtin::ArrayMutation:
    case Builtin::ArrayCheckMutation:
      return true;
    default:
      return false;
  }
}

[[nodiscard]] constexpr bool HasBuiltinResultArrayLayout(Builtin builtin) noexcept {
  return builtin == Builtin::StringCodePoints || builtin == Builtin::StringGraphemes ||
         builtin == Builtin::RegExpAllMatches || builtin == Builtin::RegExpMatchGroupNames ||
         builtin == Builtin::RegExpMatchGroups;
}

[[nodiscard]] constexpr std::size_t BuiltinArity(Builtin builtin) noexcept {
  switch (builtin) {
    case Builtin::NewMutableString:
    case Builtin::JsonPrivateRead:
    case Builtin::JsonPrivateResultRead:
    case Builtin::JsonPrivateErrorCompare:
      return 0;
    case Builtin::ScalarToString:
    case Builtin::ReactiveUpdate:
    case Builtin::ReactiveDispose:
    case Builtin::ReactiveScopeValue:
    case Builtin::ReactiveScopeDispose:
    case Builtin::ReactiveOnDispose:
    case Builtin::ReactiveUntrack:
    case Builtin::ScalarTextLength:
    case Builtin::DynamicArrayCallback:
    case Builtin::DynamicArrayOutput:
    case Builtin::JsonParse:
    case Builtin::JsonPrivateParse:
    case Builtin::JsonPrivateSafeParse:
    case Builtin::JsonStringify:
    case Builtin::DynamicNegate:
    case Builtin::DynamicPlaceRead:
    case Builtin::RegExpEscape:
    case Builtin::RegExpPattern:
    case Builtin::RegExpIsMultiLine:
    case Builtin::RegExpIsCaseSensitive:
    case Builtin::RegExpIsDotAll:
    case Builtin::RegExpIsUnicode:
    case Builtin::RegExpMatchStart:
    case Builtin::RegExpMatchEnd:
    case Builtin::RegExpMatchInput:
    case Builtin::RegExpMatchPattern:
    case Builtin::RegExpMatchGroupCount:
    case Builtin::NewByteArray:
    case Builtin::ByteArrayFrom:
    case Builtin::ByteArrayLength:
    case Builtin::ByteDataLength:
    case Builtin::StringToLowerCase:
    case Builtin::StringToUpperCase:
    case Builtin::DoubleParse:
    case Builtin::DoubleTryParse:
    case Builtin::DateParse:
    case Builtin::DateToISOString:
    case Builtin::MutableStringToString:
    case Builtin::StringLength:
    case Builtin::StringByteLength:
    case Builtin::StringTrim:
    case Builtin::NumericToInt:
    case Builtin::NumericToDouble:
    case Builtin::ArrayLength:
    case Builtin::StringGraphemeLength:
    case Builtin::CollectionSize:
    case Builtin::CollectionClear:
    case Builtin::ArrayReverse:
    case Builtin::ArrayCapacity:
    case Builtin::ArrayPop:
    case Builtin::ArrayShift:
    case Builtin::ArrayClear:
    case Builtin::ArrayMutation:
    case Builtin::ArraySortDefault:
    case Builtin::ArraySortIntAscending:
    case Builtin::ArraySortIntDescending:
    case Builtin::ArrayIntegerDifferencesFit:
    case Builtin::ReactiveListLength:
    case Builtin::ReactiveListCapacity:
    case Builtin::ReactiveListPop:
    case Builtin::ReactiveListShift:
    case Builtin::ReactiveListReverse:
    case Builtin::ReactiveListClear:
    case Builtin::ReactiveListMutation:
    case Builtin::ReactiveListClone:
    case Builtin::ReactiveListToArray:
    case Builtin::ReactiveListSortDefault:
    case Builtin::ReactiveListCheckWrite:
      return 1;
    case Builtin::ReflectionTypeInfo:
    case Builtin::ArrayJoin:
    case Builtin::DynamicIndexRead:
    case Builtin::DynamicMemberGet:
    case Builtin::DynamicIndexPlace:
    case Builtin::DynamicMemberPlace:
    case Builtin::DynamicPlaceWrite:
    case Builtin::DynamicArrayValidate:
    case Builtin::DynamicArrayAppend:
    case Builtin::DynamicResolveCall:
    case Builtin::BindRuntimeType:
    case Builtin::CheckFuturePayload:
    case Builtin::TestInspect:
    case Builtin::TestSame:
    case Builtin::RegExpHasMatch:
    case Builtin::RegExpFirstMatch:
    case Builtin::RegExpStringMatch:
    case Builtin::RegExpMatchGroupNames:
    case Builtin::RegExpMatchGroup:
    case Builtin::RegExpMatchNamedGroup:
    case Builtin::ByteArrayGetIndex:
    case Builtin::ByteDataGetInt8:
    case Builtin::ByteDataGetUint8:
    case Builtin::IntParse:
    case Builtin::IntTryParse:
    case Builtin::DateToUTC:
    case Builtin::MutableStringAppend:
    case Builtin::MutableStringAppendCodePoint:
    case Builtin::StringCodePointAt:
    case Builtin::StringIsCodePointBoundary:
    case Builtin::StringByteOffsetAt:
    case Builtin::StringIndexOf:
    case Builtin::StringIncludes:
    case Builtin::StringStartsWith:
    case Builtin::StringEndsWith:
    case Builtin::StringIndex:
    case Builtin::StringCodePoints:
    case Builtin::StringGraphemes:
    case Builtin::SetAdd:
    case Builtin::CollectionHas:
    case Builtin::CollectionDelete:
    case Builtin::MapGet:
    case Builtin::CollectionKeys:
    case Builtin::CollectionValues:
    case Builtin::SetUnion:
    case Builtin::SetIntersection:
    case Builtin::SetDifference:
    case Builtin::ArrayPush:
    case Builtin::ArrayPushMany:
    case Builtin::ArrayUnshift:
    case Builtin::ArrayPredicateCanInline:
    case Builtin::ArrayReserve:
    case Builtin::ArrayCheckMutation:
    case Builtin::ReactiveListGet:
    case Builtin::ReactiveListPush:
    case Builtin::ReactiveListPushMany:
    case Builtin::ReactiveListUnshift:
    case Builtin::ReactiveListReplaceAll:
    case Builtin::ReactiveListReserve:
    case Builtin::ReactiveListCheckMutation:
    case Builtin::ReactiveListCommitReorder:
    case Builtin::ReactiveScope:
    case Builtin::ReactiveScopeOnDispose:
      return 2;
    case Builtin::StringSlice:
    case Builtin::ReactiveReadField:
    case Builtin::ReactiveReadComputed:
    case Builtin::ReactiveReadComputedField:
    case Builtin::ReactiveReadStorageField:
    case Builtin::ReactiveWatch:
    case Builtin::StringSliceBytes:
    case Builtin::JsonTypedParse:
    case Builtin::JsonStringifyIntegerRecords:
    case Builtin::DynamicBinary:
    case Builtin::DynamicCall:
    case Builtin::DynamicMemberSet:
    case Builtin::DynamicPlaceMemberGet:
    case Builtin::DynamicProjectPlace:
    case Builtin::DynamicPlaceResolveCall:
    case Builtin::DynamicMethodCall:
    case Builtin::DynamicIndexWrite:
    case Builtin::RegExpMatchAsPrefix:
    case Builtin::RegExpMatchGroups:
    case Builtin::ByteArraySlice:
    case Builtin::ByteArraySetIndex:
    case Builtin::ByteDataView:
    case Builtin::ByteDataSetInt8:
    case Builtin::ByteDataSetUint8:
    case Builtin::ByteDataGetInt16:
    case Builtin::ByteDataGetUint16:
    case Builtin::ByteDataGetInt32:
    case Builtin::ByteDataGetUint32:
    case Builtin::ByteDataGetInt64:
    case Builtin::ByteDataGetFloat32:
    case Builtin::ByteDataGetFloat64:
    case Builtin::StringGraphemeSlice:
    case Builtin::MapSet:
    case Builtin::ArraySlice:
    case Builtin::ArrayIncludes:
    case Builtin::MockInspect:
    case Builtin::ReactiveListSet:
    case Builtin::ReactiveListInitialize:
    case Builtin::ReactiveListSlice:
      return 3;
    case Builtin::ArrayFill:
    case Builtin::ArrayFindInt:
    case Builtin::ArrayTrySumInt:
    case Builtin::ArrayFilterIntLess:
    case Builtin::ReactiveWriteField:
    case Builtin::ReactiveInitializeField:
    case Builtin::StringReplaceBytes:
    case Builtin::JsonSafeParse:
    case Builtin::NewRegExp:
    case Builtin::RegExpAllMatches:
    case Builtin::ByteDataSetInt16:
    case Builtin::ByteDataSetUint16:
    case Builtin::ByteDataSetInt32:
    case Builtin::ByteDataSetUint32:
    case Builtin::ByteDataSetInt64:
    case Builtin::ByteDataSetFloat32:
    case Builtin::ByteDataSetFloat64:
    case Builtin::ArraySplice:
    case Builtin::ReactiveListSplice:
    case Builtin::ReactiveListFill:
      return 4;
    case Builtin::ReactiveWatchList:
      return kReactiveListWatchArity;
    case Builtin::DateFromUTC:
      return kUtcComponentCount;
    case Builtin::TestRegister:
      return kTestRegistrationArity;
    case Builtin::DynamicArrayPrepare:
    case Builtin::DynamicArrayInvoke:
    case Builtin::DynamicAsync:
    case Builtin::TestControl:
      return kDynamicOperationArity;
    case Builtin::Reflection:
      return kReflectionOperationArity;
    case Builtin::ReflectionInvoke:
      return kReflectionInvokeHeaderArity;
    case Builtin::Count:
      return 0;
  }
  return 0;
}

inline constexpr std::size_t kMaximumBuiltinArity =
    MaximumOperationArity(Builtin::Count, BuiltinArity);

}  // namespace vela
