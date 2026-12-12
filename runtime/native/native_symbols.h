#pragma once

#include <string_view>

namespace vela::runtime {

// 原生 ABI 的外部符号名由代码生成器和 JIT 绑定共同消费。
inline constexpr std::string_view kNativeFieldCachesSymbol = "vela_native_v10_field_caches";
inline constexpr std::string_view kNativeLoadGlobalSymbol = "vela_native_v33_load_global";
inline constexpr std::string_view kNativeNewArraySymbol = "vela_native_v10_new_array";
inline constexpr std::string_view kNativeNewByteArraySymbol = "vela_native_v1_new_byte_array";
inline constexpr std::string_view kNativeNewByteViewSymbol = "vela_native_v1_new_byte_view";
inline constexpr std::string_view kNativeNewReservedArraySymbol =
    "vela_native_v1_new_reserved_array";
inline constexpr std::string_view kNativeNewMapResultArraySymbol =
    "vela_native_v1_new_map_result_array";
inline constexpr std::string_view kNativeSliceArraySymbol = "vela_native_v1_slice_array";
inline constexpr std::string_view kNativeIntegerArrayOrderSymbol =
    "vela_native_v1_integer_array_order";
inline constexpr std::string_view kNativeIntegerArrayBatchSymbol =
    "vela_native_v1_integer_array_batch";
inline constexpr std::string_view kNativeFilterIntegerRangeSymbol =
    "vela_native_v1_filter_integer_range";
inline constexpr std::string_view kNativeReleaseFrameArraySymbol =
    "vela_native_v1_release_frame_array";
inline constexpr std::string_view kNativeReleaseArrayResultSymbol =
    "vela_native_v1_release_array_result";
inline constexpr std::string_view kNativeReleaseFrameBytesSymbol =
    "vela_native_v1_release_frame_bytes";
inline constexpr std::string_view kNativeNewReactiveListSymbol = "vela_native_v1_new_reactive_list";
inline constexpr std::string_view kNativeReadComputedSymbol = "vela_native_v1_read_computed";
inline constexpr std::string_view kNativeCallTransientComputedSymbol =
    "vela_native_v1_call_transient_computed";
inline constexpr std::string_view kNativeBindBorrowedComputedSymbol =
    "vela_native_v1_bind_borrowed_computed";
inline constexpr std::string_view kNativeTryReadComputedSymbol = "vela_native_v1_try_read_computed";
inline constexpr std::string_view kNativeTryReadOrderedDoubleSymbol =
    "vela_native_v1_try_read_ordered_double";
inline constexpr std::string_view kNativeReadComputedFieldSymbol =
    "vela_native_v1_read_computed_field";
inline constexpr std::string_view kNativeReadSignalFieldSymbol = "vela_native_v1_read_signal_field";
inline constexpr std::string_view kNativeTryReadSignalFieldSymbol =
    "vela_native_v1_try_read_signal_field";
inline constexpr std::string_view kNativeWriteSignalFieldSymbol =
    "vela_native_v1_write_signal_field";
inline constexpr std::string_view kNativeWriteInlineDoubleSignalSymbol =
    "vela_native_v1_write_inline_double_signal";
inline constexpr std::string_view kNativeUpdateClosureSymbol = "vela_native_v1_update_closure";
inline constexpr std::string_view kNativeUpdateBorrowedSymbol = "vela_native_v1_update_borrowed";
inline constexpr std::string_view kNativePushRecordSymbol = "vela_native_v1_push_record";
inline constexpr std::string_view kNativeNewCallableSymbol = "vela_native_v10_new_callable";
inline constexpr std::string_view kNativeNewObjectSymbol = "vela_native_v10_new_object";
inline constexpr std::string_view kNativeScalarToStringSymbol = "vela_native_v10_scalar_to_string";
inline constexpr std::string_view kNativeStoreGlobalSymbol = "vela_native_v10_store_global";
inline constexpr std::string_view kNativeMapGetSymbol = "vela_native_v11_map_get";
inline constexpr std::string_view kNativeIntegerMapGetSymbol = "vela_native_v1_integer_map_get";
inline constexpr std::string_view kNativeDoubleMapGetSymbol = "vela_native_v1_double_map_get";
inline constexpr std::string_view kNativeDoubleMapSetSymbol = "vela_native_v1_double_map_set";
inline constexpr std::string_view kNativeStringMapGetSymbol = "vela_native_v1_string_map_get";
inline constexpr std::string_view kNativeStructMapGetSymbol = "vela_native_v1_struct_map_get";
inline constexpr std::string_view kNativeMapSetSymbol = "vela_native_v11_map_set";
inline constexpr std::string_view kNativeSetAddSymbol = "vela_native_v1_set_add";
inline constexpr std::string_view kNativeIntegerSetAddSymbol = "vela_native_v1_integer_set_add";
inline constexpr std::string_view kNativeStringSetAddSymbol = "vela_native_v1_string_set_add";
inline constexpr std::string_view kNativeObjectSetAddSymbol = "vela_native_v1_object_set_add";
inline constexpr std::string_view kNativeObjectCollectionDeleteSymbol =
    "vela_native_v1_object_collection_delete";
inline constexpr std::string_view kNativeIntegerCollectionDeleteSymbol =
    "vela_native_v1_integer_collection_delete";
inline constexpr std::string_view kNativeCollectionHasSymbol = "vela_native_v1_collection_has";
inline constexpr std::string_view kNativeCollectionSizeSymbol = "vela_native_v1_collection_size";
inline constexpr std::string_view kNativeIntegerCollectionHasSymbol =
    "vela_native_v1_integer_collection_has";
inline constexpr std::string_view kNativeStringCollectionHasSymbol =
    "vela_native_v1_string_collection_has";
inline constexpr std::string_view kNativeObjectCollectionHasSymbol =
    "vela_native_v1_object_collection_has";
inline constexpr std::string_view kNativeIdentityCollectionHasSymbol =
    "vela_native_v1_identity_collection_has";
inline constexpr std::string_view kNativeStructCollectionHasSymbol =
    "vela_native_v1_struct_collection_has";
inline constexpr std::string_view kNativeIntegerStructHasSymbol =
    "vela_native_v1_integer_struct_has";
inline constexpr std::string_view kNativeStructCollectionDeleteSymbol =
    "vela_native_v1_struct_collection_delete";
inline constexpr std::string_view kNativeStringIntMapGetSymbol =
    "vela_native_v1_string_int_map_get";
inline constexpr std::string_view kNativeStringIntMapSetSymbol =
    "vela_native_v1_string_int_map_set";
inline constexpr std::string_view kNativeAsyncCallSymbol = "vela_native_v1_async_call";
inline constexpr std::string_view kNativeFutureThenSymbol = "vela_native_v1_future_then";
inline constexpr std::string_view kNativeChainThenSymbol = "vela_native_v1_chain_then";
inline constexpr std::string_view kNativeAsyncErrorSymbol = "vela_native_v1_async_error";
inline constexpr std::string_view kNativeAsyncReturnSymbol = "vela_native_v1_async_return";
inline constexpr std::string_view kNativeBuiltinSymbol = "vela_native_v1_builtin";
inline constexpr std::string_view kNativeBindFutureTypeSymbol = "vela_native_v1_bind_future_type";
inline constexpr std::string_view kNativeNumericParseSymbol = "vela_native_v1_numeric_parse";
inline constexpr std::string_view kNativeIntegerFutureSymbol = "vela_native_v1_integer_future";
inline constexpr std::string_view kNativeStringCodePointsSymbol =
    "vela_native_v1_string_code_points";
inline constexpr std::string_view kNativeStringGraphemesSymbol = "vela_native_v1_string_graphemes";
inline constexpr std::string_view kNativeStringByteOffsetSymbol =
    "vela_native_v1_string_byte_offset";
inline constexpr std::string_view kNativeStringSliceBytesSymbol =
    "vela_native_v1_string_slice_bytes";
inline constexpr std::string_view kNativeStringSliceSymbol = "vela_native_v1_string_slice";
inline constexpr std::string_view kNativeStringIndexOfSymbol = "vela_native_v1_string_index_of";
inline constexpr std::string_view kNativeRegExpGroupSymbol = "vela_native_v1_regexp_group";
inline constexpr std::string_view kNativeRegExpNamedGroupSymbol =
    "vela_native_v1_regexp_named_group";
inline constexpr std::string_view kNativeStringTrimSymbol = "vela_native_v1_string_trim";
inline constexpr std::string_view kNativeStringAffixSymbol = "vela_native_v1_string_affix";
inline constexpr std::string_view kNativeReflectionInvokeSymbol =
    "vela_native_v12_reflection_invoke";
inline constexpr std::string_view kNativeCallIndirectSymbol = "vela_native_v1_call_indirect";
inline constexpr std::string_view kNativeCallNullarySymbol = "vela_native_v1_call_nullary";
inline constexpr std::string_view kNativeCallDispatchedNullarySymbol =
    "vela_native_v1_call_dispatched_nullary";
inline constexpr std::string_view kNativeCallVirtualV1Symbol = "vela_native_v1_call_virtual";
inline constexpr std::string_view kNativeCatchSymbol = "vela_native_v1_catch";
inline constexpr std::string_view kNativeCompareStringsSymbol = "vela_native_v2_compare_strings";
inline constexpr std::string_view kNativeConcatSymbol = "vela_native_v1_concat";
inline constexpr std::string_view kNativeGrowPrivateStringSymbol =
    "vela_native_v1_grow_private_string";
inline constexpr std::string_view kNativeEqualSymbol = "vela_native_v1_equal";
inline constexpr std::string_view kNativeExceptionValueSymbol = "vela_native_v1_exception_value";
inline constexpr std::string_view kNativeFailureSymbol = "vela_native_v1_failure";
inline constexpr std::string_view kNativeUnrootedFailureSymbol = "vela_native_v1_unrooted_failure";
inline constexpr std::string_view kNativeFrameReleaseSymbol = "vela_native_v1_frame_release";
inline constexpr std::string_view kNativeFrameStorageSymbol = "vela_native_v1_frame_storage";
inline constexpr std::string_view kNativeGrowStackSymbol = "vela_native_v1_grow_stack";
inline constexpr std::string_view kNativeGrowHostStackSymbol = "vela_native_v1_grow_host_stack";
inline constexpr std::string_view kNativeGrowCallbackStackSymbol =
    "vela_native_v1_grow_callback_stack";
inline constexpr std::string_view kNativeHasExceptionSymbol = "vela_native_v1_has_exception";
inline constexpr std::string_view kNativeInterpolateSymbol = "vela_native_v1_interpolate";
inline constexpr std::string_view kNativeNewCollectionSymbol = "vela_native_v2_new_collection";
inline constexpr std::string_view kNativeNewFutureSymbol = "vela_native_v1_new_future";
inline constexpr std::string_view kNativePrintSymbol = "vela_native_v1_print";
inline constexpr std::string_view kNativeResumeOutcomeSymbol = "vela_native_v1_resume_outcome";
inline constexpr std::string_view kNativeResumeReturnSymbol = "vela_native_v1_resume_return";
inline constexpr std::string_view kNativeResuspendSymbol = "vela_native_v1_resuspend";
inline constexpr std::string_view kNativeRethrowSymbol = "vela_native_v1_rethrow";
inline constexpr std::string_view kNativeRootsAttachSymbol = "vela_native_v1_roots_attach";
inline constexpr std::string_view kNativeRootsExitSymbol = "vela_native_v1_roots_exit";
inline constexpr std::string_view kNativeReleaseHostHandlesSymbol =
    "vela_native_v1_release_host_handles";
inline constexpr std::string_view kNativeBorrowStringViewSymbol =
    "vela_native_v1_borrow_string_view";
inline constexpr std::string_view kNativeSleepSymbol = "vela_native_v1_sleep";
inline constexpr std::string_view kNativePostImmediateTimerSymbol =
    "vela_native_v1_post_immediate_timer";
inline constexpr std::string_view kNativeScheduleCancelledTimerSymbol =
    "vela_native_v1_schedule_cancelled_timer";
inline constexpr std::string_view kNativeSuspendSymbol = "vela_native_v1_suspend";
inline constexpr std::string_view kNativeSuspendSleepSymbol = "vela_native_v1_suspend_sleep";
inline constexpr std::string_view kNativeSuspendManagedSymbol = "vela_native_v1_suspend_managed";
inline constexpr std::string_view kNativeNewCompleterSymbol = "vela_native_v1_new_completer";
inline constexpr std::string_view kNativeNewCancellationTokenSymbol =
    "vela_native_v1_new_cancellation_token";
inline constexpr std::string_view kNativeCancelTokenSymbol = "vela_native_v1_cancel_token";
inline constexpr std::string_view kNativeTokenIsCancelledSymbol =
    "vela_native_v1_token_is_cancelled";
inline constexpr std::string_view kNativeCompleterFutureSymbol = "vela_native_v1_completer_future";
inline constexpr std::string_view kNativeCompleteIntegerSymbol = "vela_native_v1_complete_integer";
inline constexpr std::string_view kNativeResumeIntegerSymbol = "vela_native_v1_resume_integer";
inline constexpr std::string_view kNativeSuspendSleepIntegerFieldSymbol =
    "vela_native_v1_suspend_sleep_integer_field";
inline constexpr std::string_view kNativeScalarAwaitReturnSymbol =
    "vela_native_v1_scalar_await_return";
inline constexpr std::string_view kNativeFoldedAsyncSymbol = "vela_native_v1_folded_async";
inline constexpr std::string_view kNativeFoldedTimerAsyncSymbol =
    "vela_native_v1_folded_timer_async";
inline constexpr std::string_view kNativeThrowSymbol = "vela_native_v1_throw";
inline constexpr std::string_view kNativeTypeTestSymbol = "vela_native_v1_type_test";
inline constexpr std::string_view kNativeWriteBarrierSymbol = "vela_native_v1_write_barrier";
inline constexpr std::string_view kNativeInitializeGlobalSymbol =
    "vela_native_v2_initialize_global";
inline constexpr std::string_view kNativeLeafFailureSymbol = "vela_native_v2_leaf_failure";
inline constexpr std::string_view kNativeForwardedLeafFailureSymbol =
    "vela_native_v1_forwarded_leaf_failure";
inline constexpr std::string_view kNativeCallDeclarationSymbol = "vela_native_v3_call_declaration";
inline constexpr std::string_view kNativeCallVirtualV3Symbol = "vela_native_v3_call_virtual";
inline constexpr std::string_view kNativeCaptureReceiverSymbol = "vela_native_v3_capture_receiver";
inline constexpr std::string_view kNativeLoadFieldSymbol = "vela_native_v3_load_field";
inline constexpr std::string_view kNativeBorrowStructFieldSymbol =
    "vela_native_v33_borrow_struct_field";
inline constexpr std::string_view kNativeSafepointSymbol = "vela_native_v3_safepoint";
inline constexpr std::string_view kNativeStoreFieldSymbol = "vela_native_v3_store_field";
inline constexpr std::string_view kNativeCanOptimizeSymbol = "vela_native_v4_can_optimize";
inline constexpr std::string_view kNativeRecoverSymbol = "vela_native_v4_recover";
inline constexpr std::string_view kNativeStoreMaterializedFieldSymbol =
    "vela_native_v7_store_materialized_field";
inline constexpr std::string_view kNativeIntegerTextLengthSymbol =
    "vela_native_v1_integer_text_length";
inline constexpr std::string_view kNativeDoubleTextLengthSymbol =
    "vela_native_v1_double_text_length";

}  // namespace vela::runtime
