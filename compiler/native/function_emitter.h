#pragma once

#include <absl/container/flat_hash_map.h>
#include <llvm/IR/BasicBlock.h>
#include <llvm/IR/Constant.h>
#include <llvm/IR/DerivedTypes.h>
#include <llvm/IR/Instructions.h>
#include <llvm/IR/Metadata.h>
#include <llvm/IR/Module.h>
#include <array>
#include <cstddef>
#include <cstdint>
#include <expected>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>
#include "base/async_operation.h"
#include "base/builtin.h"
#include "base/callable.h"
#include "base/declaration.h"
#include "base/execution_status.h"
#include "base/layout_description.h"
#include "base/native_program_mode.h"
#include "base/reflection.h"
#include "base/reflection_operation.h"
#include "compiler/ir/ir.h"
#include "compiler/native/array_analysis.h"
#include "compiler/native/array_capacity_analysis.h"
#include "compiler/native/call_targets.h"
#include "compiler/native/compile_options.h"
#include "compiler/native/escape_analysis.h"
#include "compiler/native/field_access.h"
#include "compiler/native/global_analysis.h"
#include "compiler/native/memory_regions.h"
#include "compiler/native/native_frame_plan.h"
#include "compiler/native/native_roots.h"
#include "compiler/native/native_values.h"
#include "runtime/native/host_callback.h"
#include "runtime/native/native_function.h"
#include "runtime/native/native_image.h"

namespace llvm {
class Function;
class Module;
}  // namespace llvm

namespace vela::compiler::native {

inline constexpr std::uint32_t kRecursiveLeafDepth = 8;
inline constexpr std::uint8_t kNativeLeafRetry = 255;

struct ComputedReaderGroup final {
  std::uint32_t slot;
  std::vector<std::uint32_t> functions;
};

struct GeneratedFunction final {
  llvm::Function* body = nullptr;
  llvm::Function* entry = nullptr;
  llvm::Function* nullary_entry = nullptr;
  llvm::Function* reflection_entry = nullptr;
  llvm::Function* scalar_field_body = nullptr;
  llvm::Function* integer_callback = nullptr;
  llvm::Function* resume = nullptr;
  llvm::Function* baseline_body = nullptr;
  llvm::Function* baseline_resume = nullptr;
  llvm::Function* recovery = nullptr;
  llvm::Function* resume_recovery = nullptr;
  llvm::Function* borrowed = nullptr;
  llvm::Function* borrowed_leaf = nullptr;
  llvm::Function* leaf = nullptr;
  llvm::Function* leaf_guard = nullptr;
  llvm::Function* host_leaf = nullptr;
  llvm::Function* host_guard = nullptr;
  llvm::Function* host_entry = nullptr;
  llvm::Function* host_wide_entry = nullptr;
  llvm::Function* host_entry_selector = nullptr;
  llvm::Constant* folded_async_plan = nullptr;
  // 未挂起的结果只供直接等待的宿主调用使用，无需改写普通 Future 入口。
  std::size_t folded_async_depth = 0;
  bool folded_async_starts_with_timer = false;
  bool has_linear_async_plan = false;
  bool budgeted_recursion = false;
  bool can_inline_forwarded_computed_read = false;
  std::span<const ComputedReaderGroup> computed_readers;
  runtime::NativeFunction::Intrinsic math_intrinsic = runtime::NativeFunction::Intrinsic::None;
  std::optional<runtime::NativeInlineScalarOperand> inline_scalar;
  std::optional<std::uint64_t> leaf_forwarding_position = std::nullopt;
  [[nodiscard]] bool HasRecovery(NativeCodeTier tier) const noexcept {
    return tier == NativeCodeTier::Optimized && recovery != nullptr;
  }
};

enum class NativeEntryKind : std::uint8_t {
  Initial,
  ScalarField,
  IntegerCallback,
  Resume,
  RecoverInitial,
  RecoverResume,
  Borrowed,
  BorrowedLeaf,
  Leaf,
  HostLeaf,
  Count,
};

using GeneratedEntry = llvm::Function* GeneratedFunction::*;

struct NativeEntryProperties final {
  GeneratedEntry body;
  bool resumes = false;
  bool recovers = false;
  bool borrows = false;
  bool leaf_fragment = false;
  bool measures_frame = false;
  bool typed_call = false;
};

inline constexpr auto kNativeEntryProperties = std::to_array<NativeEntryProperties>({
    {.body = &GeneratedFunction::body, .typed_call = true},
    {.body = &GeneratedFunction::scalar_field_body, .measures_frame = true, .typed_call = true},
    {.body = &GeneratedFunction::integer_callback},
    {.body = &GeneratedFunction::resume, .resumes = true, .measures_frame = true},
    {.body = &GeneratedFunction::recovery, .recovers = true},
    {.body = &GeneratedFunction::resume_recovery, .resumes = true, .recovers = true},
    {.body = &GeneratedFunction::borrowed, .borrows = true, .typed_call = true},
    {
        .body = &GeneratedFunction::borrowed_leaf,
        .borrows = true,
        .leaf_fragment = true,
        .typed_call = true,
    },
    {.body = &GeneratedFunction::leaf, .leaf_fragment = true, .typed_call = true},
    {.body = &GeneratedFunction::host_leaf, .measures_frame = true},
});

static_assert(kNativeEntryProperties.size() == static_cast<std::size_t>(NativeEntryKind::Count));

constexpr const NativeEntryProperties& EntryProperties(NativeEntryKind kind) {
  return kNativeEntryProperties[static_cast<std::size_t>(kind)];
}

enum class GeneratedEntryUse : std::uint8_t { Baseline, Optimized, Specialized, TargetVersion };

template <typename Visit>
void VisitGeneratedEntries(const GeneratedFunction& function,
                           GeneratedEntryUse use,
                           const Visit& visit) {
  using Entry = GeneratedFunction;
  struct EntryUses final {
    GeneratedEntry member;
    std::array<bool, 4> selected;
  };
  static constexpr auto kEntries = std::to_array<EntryUses>({
      {&Entry::body, {true, true, true, true}},
      {&Entry::entry, {true, false, false, true}},
      {&Entry::nullary_entry, {true, false, false, true}},
      {&Entry::reflection_entry, {true, false, false, false}},
      {&Entry::scalar_field_body, {false, true, false, false}},
      {&Entry::resume, {true, true, false, true}},
      {&Entry::recovery, {true, false, false, true}},
      {&Entry::resume_recovery, {true, false, false, true}},
      {&Entry::borrowed, {true, false, false, true}},
      {&Entry::borrowed_leaf, {true, false, false, false}},
      {&Entry::leaf, {false, true, true, true}},
      {&Entry::leaf_guard, {false, true, true, true}},
      {&Entry::host_leaf, {false, true, false, false}},
      {&Entry::host_guard, {false, true, false, false}},
      {&Entry::host_entry, {false, true, false, false}},
      {&Entry::host_wide_entry, {false, true, false, false}},
      {&Entry::host_entry_selector, {false, true, false, false}},
      {&Entry::integer_callback, {false, true, false, false}},
      {&Entry::baseline_body, {false, false, false, true}},
      {&Entry::baseline_resume, {false, false, false, true}},
  });
  for (const auto& entry : kEntries) {
    if (entry.selected[static_cast<std::size_t>(use)]) {
      if (auto* body = function.*entry.member) {
        visit(*body);
      }
    }
  }
}

// 同一分流的 initial、resume、leaf 和恢复入口共享不可变分析结果。
struct CollectionStoragePlan final {
  std::vector<std::optional<std::size_t>> lookups;
  std::size_t bytes = 0;
  bool has_result = false;
};

using NullaryCallTargets = absl::flat_hash_map<std::size_t, std::vector<CallableTarget>>;

CollectionStoragePlan PlanCollectionStorage(const ir::Function& function,
                                            std::span<const ir::Function> functions);

enum class AsyncAction : std::uint8_t {
  Ordinary,
  DiscardTimer,
  PostImmediateTimer,
  CancelTimer,
  SkipTimer,
  BorrowFuture,
  ChainThen,
  SkipSleep,
  SuspendSleep,
};

struct AsyncEmissionPlan final {
  std::vector<AsyncAction> actions;
  std::optional<std::size_t> managed_await;
};

[[nodiscard]] AsyncEmissionPlan PlanAsyncOperations(const ir::Program& program,
                                                    const ir::Function& function,
                                                    std::span<const std::uint8_t> safepoints);

struct FunctionEmissionFacts final {
  NativeCodePlacement placement;
  const FieldTargets* field_targets = nullptr;
  std::size_t temporary_count = 0;
  std::size_t suspension_capacity = 0;
  std::vector<std::optional<std::uint32_t>> field_accesses;
  std::vector<FieldKindWrite> field_kind_writes;
  std::vector<std::optional<CallableTarget>> direct_calls;
  NullaryCallTargets closed_nullary_targets;
  std::vector<std::optional<std::uint32_t>> string_constants;
  std::vector<std::optional<reflection::Operation>> reflection_operations;
  CollectionStoragePlan collections;
  AsyncEmissionPlan async;
  ArrayEmissionFacts arrays;
  std::vector<WeightedArraySum> rewritten_weighted_sums;
  std::vector<std::uint8_t> range_preserving_array_writes;
  std::optional<FrameLocalStorage> frame_storage;
  const GlobalAccessFacts* global_access = nullptr;
};

class FunctionEmitter final {
 public:
  FunctionEmitter(llvm::Module& module,
                  const ir::Program& program,
                  const NativeCallPlan& calls,
                  llvm::Constant* image,
                  std::span<llvm::Constant* const> json_constructors,
                  std::size_t function_index,
                  const EscapePlan& escape,
                  std::span<const GeneratedFunction> generated,
                  const NativeRootPlan& roots,
                  const FunctionEmissionFacts& facts,
                  NativeEntryKind kind,
                  NativeCodeTier tier)
      : module_(module),
        program_(program),
        calls_(calls),
        image_(image),
        json_constructors_(json_constructors),
        escape_(escape),
        source_(escape.function.get()),
        origins_(escape.origins),
        function_index_(function_index),
        placement_(facts.placement),
        field_targets_(*facts.field_targets),
        temporary_count_(facts.temporary_count),
        suspension_capacity_(facts.suspension_capacity),
        field_accesses_(facts.field_accesses),
        field_kind_writes_(facts.field_kind_writes),
        direct_calls_(facts.direct_calls),
        closed_nullary_targets_(facts.closed_nullary_targets),
        generated_(generated),
        body_(generated[function_index].*EntryProperties(kind).body),
        kind_(kind),
        tier_(tier),
        builder_(module.getContext()),
        string_constant_registers_(facts.string_constants),
        collection_storage_(facts.collections),
        async_(facts.async),
        array_access_(facts.arrays),
        weighted_sums_(&source_ == &program_.functions[function_index_]
                           ? facts.arrays.weighted_sums
                           : std::span<const WeightedArraySum>(facts.rewritten_weighted_sums)),
        range_preserving_array_writes_(facts.range_preserving_array_writes),
        frame_storage_plan_(kind == NativeEntryKind::Initial ? facts.frame_storage : std::nullopt),
        global_access_(*facts.global_access),
        roots_(roots),
        reflection_operations_(facts.reflection_operations),
        closed_field_declarations_(source_.instructions.size()) {}

  std::expected<void, std::string> Emit();
  const NativeFrameLayout& PlanFrame();
  [[nodiscard]] std::uint64_t frame_bytes() const noexcept { return frame_bytes_; }

 private:
  llvm::MDNode* MemoryTag(MemoryRegion region);
  llvm::LoadInst* LoadMemory(llvm::Type* type, llvm::Value* address, MemoryRegion region);
  llvm::StoreInst* StoreMemory(llvm::Value* value, llvm::Value* address, MemoryRegion region);
  llvm::Value* Load(ir::RegisterId reg);
  bool HasRangeProof(std::span<const std::uint8_t> proofs) const;
  const ir::Instruction& CanonicalInstruction(std::size_t origin) const;
  llvm::Value* Payload(ir::RegisterId reg);
  llvm::Value* Reference(ir::RegisterId reg);
  llvm::Value* CheckedReference(ir::RegisterId reg);
  const std::string* StringConstant(ir::RegisterId reg) const;
  llvm::Value* StringData(llvm::Value* string);
  void Store(ir::RegisterId reg, llvm::Value* value, const SourceType& type);
  void Check(llvm::Value* condition, ExecutionStatus failure);
  void CheckReference(llvm::Value* reference);
  void CheckReference(llvm::Value* reference, ir::RegisterId reg);
  llvm::Value* EmitFailure(llvm::Value* status);
  void CheckStatus(llvm::Value* status);
  void Fail(llvm::Value* status);
  void RecordHostFailure(Builder& builder, llvm::Value* count, std::uint64_t position);
  void EmitHostLeafCall(const ir::Instruction& instruction, CallableTarget selected);
  void StoreHostReturnPosition();
  void PrepareTraceFrame();
  void InitializeTraceFrame(llvm::Value* frame);
  void PrepareInlineRuntimeCall();
  llvm::Value* CallRuntimeBuiltin(const ir::Instruction& instruction);
  void CacheGlobals();
  void CacheInitializedGlobals(std::size_t callee);
  bool IsGlobalInitialized(std::size_t index) const;
  bool IsGlobalInitialized() const { return IsGlobalInitialized(instruction_index_); }
  void MarkGlobalInitialized(std::uint32_t slot);
  llvm::Value* IsGlobalReady(llvm::Value* address);
  void StoreGlobalReady(llvm::Value* address);
  llvm::Value* GlobalValueAddress(std::uint32_t slot);
  std::size_t PlanFixedArrayStorage();
  void CacheFixedArrayStorage();
  void StoreFixedArrayStorage(ir::RegisterId reg, llvm::Value* value);
  enum class ArrayStorageField : std::uint8_t { Data, Length, Mutation };
  std::array<llvm::Type*, 3> ArrayStorageTypes();
  llvm::Value* LoadArrayStorageField(llvm::Value* array, ArrayStorageField field);
  llvm::Value* ReadArrayStorage(llvm::Value* array, ir::RegisterId reg, ArrayStorageField field);
  void SetPosition();
  void PrepareRuntimeCall();
  enum class CallEntry : std::uint8_t { Body, Borrowed, BorrowedLeaf, Leaf, ScalarField, Slot };
  struct CallSelection final {
    CallSelection(CallEntry selected, const BorrowedCall* record)
        : entry(selected), borrowed(record) {}
    CallEntry entry;
    // 描述借用同一 EscapePlan；调用存储仍由当前指令索引定位。
    const BorrowedCall* borrowed;
  };
  CallSelection SelectCallEntry(CallableTarget target, std::size_t instruction) const;
  llvm::Value* EmitBodyCall(const ir::Instruction& instruction,
                            CallableTarget selected,
                            const CallSelection& selection,
                            std::span<llvm::Value* const> arguments);
  llvm::Value* EmitScalarFieldCall(const ir::Instruction& instruction,
                                   CallableTarget selected,
                                   std::span<llvm::Value* const> arguments);
  void PrepareObservableCall();
  void PrepareCallCheckpoint();
  void CheckInlinedCallDepth();
  void MarkClosedInvariantCall(llvm::CondBrInst& branch) const;
  llvm::Value* ControlState();
  llvm::Value* ProgramData();
  llvm::Value* LoadSafepointRequests();
  enum class HostBorrow : std::uint8_t { Enter, Exit };
  void EmitHostBoundary(HostBorrow change);
  void EnterHostFrame();
  void LinkHostFrame();
  void SetBorrowedCallerPosition();
  void RestoreHostFrame();
  void StoreExecutionState(Builder& builder, llvm::Value* frame, llvm::Value* depth);
  llvm::Value* ReleaseBorrowedHostFrame();
  void ResumeBorrowedHostFrame(llvm::Value* was_active);
  llvm::Value* EmitHostPointer(llvm::Value* wrapper, const SourceType& type);
  llvm::Value* EmitDirectHostCall(const ir::Function& callee,
                                  llvm::Value* entries,
                                  std::span<llvm::Value* const> arguments);
  llvm::CallInst* EmitCheckedHostCall(llvm::Value* target,
                                      std::uint32_t function,
                                      std::span<llvm::Value* const> parameters,
                                      llvm::Value* output);
  llvm::Value* EmitHostFunctionCall(const SourceType& result_type,
                                    llvm::Value* target,
                                    std::span<llvm::Value* const> arguments);
  void ReleaseHostHandles(llvm::Value* context);
  void InitializeNativeStringView(llvm::Value* string, llvm::Value* storage);
  llvm::Value* EmitNativeStringArgument(llvm::Value* string,
                                        std::size_t parameter,
                                        llvm::Value* kind);
  void ConvertNativeStringArguments(const ir::Function& callee,
                                    std::vector<llvm::Value*>& parameters,
                                    llvm::Value* kind);
  bool CanInlineImportCall(const ir::Function& callee) const;
  llvm::BasicBlock* EmitInlineImportCall(const ir::Instruction& instruction,
                                         CallableTarget selected,
                                         std::span<llvm::Value* const> arguments);
  std::uint64_t TracePosition() const;
  llvm::Value* Poll();
  bool IsBoundaryPollRequired(std::size_t index) const;
  bool HasInlineRuntimePath(std::size_t index) const;
  bool CanInlineReactiveRead(const ir::Instruction& instruction) const;
  bool IsSynchronousTypedReturn(const ir::Instruction& instruction) const;
  void CacheRuntimeCalls();
  void PollAfterRuntimeCall();
  void PollAtNextInstruction();
  [[nodiscard]] bool IsRecovering() const noexcept;
  [[nodiscard]] bool IsBorrowedEntry() const noexcept;
  [[nodiscard]] bool IsLeafFragment() const noexcept;
  [[nodiscard]] bool IsResuming() const noexcept;
  llvm::Value* ResumeState();
  void InitializeCheckpoint();
  llvm::Value* LoadCheckpointTier();
  void PrepareCheckpoint();
  void StoreRecoveryDescription();
  bool HasRecovery() const;
  void StoreCheckpoint();
  void InitializeDebugValues();
  void StoreDebugValues();
  void InitializeErasedRoots();
  void ClearErasedArguments();
  void PrepareErasedArguments(const ir::Instruction& instruction);
  bool HasErasedArguments(const ir::Instruction& instruction) const;
  std::vector<std::uint8_t> debug_live_;
  llvm::Constant* VirtualGraph(std::size_t instruction);
  void Recover();
  void RecoverGuardFailure();
  void RecoverIfInvalidated();
  void EmitRecoveryDispatch();
  void GuardResume();
  void BeginConstruction();
  llvm::Value* InitializationsAddress(Builder& builder);
  void ExitInitializations(Builder& builder, llvm::Value* count);
  void EndConstruction();
  void AbortConstructions();
  void Finish(llvm::Value* status);
  llvm::SwitchInst* ResumeDispatch(llvm::Value* instruction);
  void EmitInteger(const ir::Instruction& instruction);
  void EmitDouble(const ir::Instruction& instruction);
  void EmitNumericConversion(const ir::Instruction& instruction, Builtin builtin);
  std::expected<void, std::string> EmitScalarToString(const ir::Instruction& instruction);
  void EmitScalarTextLength(const ir::Instruction& instruction);
  llvm::Value* IntrinsicCondition(llvm::Value& entries,
                                  llvm::Value* operand,
                                  runtime::NativeFunction::Intrinsic expected);
  llvm::Value* EmitMathIntrinsic(runtime::NativeFunction::Intrinsic intrinsic,
                                 std::span<llvm::Value* const> operands);
  void EmitIntrinsicImport();
  void EmitComparison(const ir::Instruction& instruction);
  void EmitValueEquality(const ir::Instruction& instruction);
  llvm::Value* ComparePackedValues(llvm::Value* left, llvm::Value* right);
  enum class ValueEquality : std::uint8_t { Language, SameValueZero };
  llvm::Value* CompareInlineValues(llvm::Value* left,
                                   llvm::Value* right,
                                   const SourceType& type,
                                   ValueEquality equality = ValueEquality::Language);
  void EmitArrayIncludes(const ir::Instruction& instruction);
  void EmitIntegerArraySearch(const ir::Instruction& instruction, Builtin builtin);
  void EmitGuardedArrayScan(const ir::Instruction& instruction, Builtin builtin);
  struct ArraySumRange final {
    llvm::Value* initial;
    llvm::Value* first;
    llvm::Value* limit;
  };
  llvm::Value* EmitNonnegativeArraySum(llvm::Value* array, const ArraySumRange& range);
  void EmitIntegerArraySum(const IntegerArraySum& sum, llvm::BasicBlock* header);
  void EmitWeightedArraySum(const WeightedArraySum& sum, llvm::BasicBlock* header);
  struct ArrayLoopChunk final {
    llvm::Value* first;
    llvm::Value* end;
  };
  ArrayLoopChunk BeginArrayLoopChunk(ir::RegisterId counter,
                                     ir::RegisterId limit,
                                     llvm::BasicBlock* header);
  void CommitArrayLoopChunk(ir::RegisterId counter, llvm::Value* end, std::size_t backedge);
  struct ReceiverLayout final {
    llvm::Value* object;
    llvm::Value* expected;
  };
  llvm::Value* GuardReadyFields(ReceiverLayout receiver, llvm::BasicBlock* mismatch = nullptr);
  llvm::Value* ByteAddress(llvm::Value* object, std::uint64_t offset);
  struct StoredValueAddress final {
    llvm::Value* payload;
    llvm::Value* kind;
    MemoryRegion payload_region;
    MemoryRegion kind_region;
  };
  struct StoredValue final {
    const SourceType* type;
    llvm::Value* value;
    llvm::Value* encoded;
  };
  StoredValue LoadStoredValue(ir::RegisterId reg);
  void StoreRootValue(ir::RegisterId reg, llvm::Value* address);
  llvm::Value* EncodeStoredValue(StoredValue& value);
  StoredValueAddress RecordAddress(llvm::Value* address, MemoryRegion region);
  StoredValueAddress FieldAddress(llvm::Value* storage,
                                  llvm::Value& index,
                                  llvm::Value* kind_offset);
  StoredValueAddress ObjectFieldAddress(llvm::Value* object, std::uint32_t index);
  StoredValueAddress DirectFieldAddress(llvm::Value* storage,
                                        std::uint32_t slot,
                                        std::uint32_t count);
  llvm::Value* ReadStoredValue(StoredValueAddress address, const SourceType& type);
  void WriteStoredValue(StoredValueAddress address,
                        StoredValue& stored,
                        FieldKindWrite kind_write = FieldKindWrite::Required);
  llvm::Value* ReadHeapValue(llvm::Value* address, const SourceType& type);
  void EmitWriteBarrier(llvm::Value* object, StoredValue& stored);
  void EmitFieldAccess(const ir::Instruction& instruction,
                       llvm::Value* object,
                       const StoredValueAddress& address,
                       FieldStorage storage);
  void EmitStructFieldAccess(const ir::Instruction& instruction,
                             llvm::Value* object,
                             const StoredValueAddress& address,
                             const SourceType& storage_type,
                             const SourceType& register_type);
  llvm::BasicBlock* EmitFieldReadiness(llvm::Value* storage,
                                       const ir::Instruction& instruction,
                                       llvm::Value* slot,
                                       const SourceType& field_type,
                                       llvm::BasicBlock* unavailable);
  void EmitField(const ir::Instruction& instruction);
  void EmitReloadableField(const ir::Instruction& instruction, llvm::Value* object);
  void EmitOptimizedField(const ir::Instruction& instruction, llvm::Value* object);
  void EmitGlobal(const ir::Instruction& instruction);
  void EmitGlobalLoad(const ir::Instruction& instruction);
  void EmitReloadableGlobal(const ir::Instruction& instruction);
  void EmitGlobalStore(const ir::Instruction& instruction);
  const layout::Type& ArrayElement(const ir::Instruction& instruction) const;
  bool CanInlineArrayPop(const ir::Instruction& instruction) const;
  llvm::Type* ElementStorage(const SourceType& type);
  void WriteElement(llvm::Value* array,
                    ir::RegisterId array_reg,
                    llvm::Value* address,
                    const SourceType& element_type,
                    llvm::Type* storage,
                    StoredValue& stored);
  void UpdateArrayIntegerRange(llvm::Value* array, ir::RegisterId reg, llvm::Value* value);
  void EmitIndex(const ir::Instruction& instruction);
  void EmitIndexRead(const ir::Instruction& instruction,
                     llvm::Value* address,
                     const SourceType& element_type,
                     llvm::Type* storage);
  void EmitRecordField(const ir::Instruction& instruction);
  void EmitArrayBuiltin(const ir::Instruction& instruction, Builtin builtin);
  void EmitReservedArrayCopy(const ReservedArrayCopy& copy, llvm::BasicBlock* header);
  void EmitArraySlice(const ir::Instruction& instruction);
  void RecordFrameAllocation(llvm::Value* object);
  void EmitJump(const ir::Instruction& instruction);
  void EmitDirectCall(const ir::Instruction& instruction);
  void EmitRegExpMatch(const ir::Instruction& instruction, Builtin builtin);
  void EmitByteBuiltin(const ir::Instruction& instruction, Builtin builtin);
  void EmitByteAllocation(const ir::Instruction& instruction, Builtin builtin);
  llvm::Value* ByteOrderSwap(ir::RegisterId order);
  void EmitStringCodePointAt(const ir::Instruction& instruction);
  void EmitStringLength(const ir::Instruction& instruction, Builtin builtin);
  void EmitStringArray(const ir::Instruction& instruction, Builtin builtin);
  void EmitNumericParse(const ir::Instruction& instruction, Builtin builtin);
  void EmitStringBoundary(const ir::Instruction& instruction);
  struct StringAppendPlan final {
    const std::string* text;
  };
  std::optional<StringAppendPlan> PlanStringAppend(const ir::Instruction& instruction) const;
  void EmitMutableStringAppend(const ir::Instruction& instruction, StringAppendPlan plan);
  void EmitCollectionBuiltin(const ir::Instruction& instruction, Builtin builtin);
  void EmitTypedCollectionBuiltin(const ir::Instruction& instruction,
                                  Builtin builtin,
                                  llvm::Value* map);
  void EmitMapValueRead(const ir::Instruction& instruction,
                        llvm::Value* map,
                        llvm::Value* key,
                        std::string_view symbol);
  llvm::Value* BorrowStructKey(ir::RegisterId reg);
  void StoreBoolean(ir::RegisterId target, llvm::Value* byte);
  void EmitBorrowedCollectionBuiltin(const ir::Instruction& instruction,
                                     Builtin builtin,
                                     llvm::Value* collection);
  void EmitPrivateStringAppend(const ir::Instruction& instruction);
  void EmitLocatedMapBuiltin(const ir::Instruction& instruction, Builtin builtin, llvm::Value* map);
  std::expected<void, std::string> EmitBuiltin(const ir::Instruction& instruction);
  void EmitReactiveFieldRead(const ir::Instruction& instruction, Builtin builtin);
  void EmitReactiveFieldWrite(const ir::Instruction& instruction);
  struct ReactiveFieldOperands final {
    llvm::Value* owner;
    llvm::Value* declaration;
    llvm::Value* slot;
  };
  ReactiveFieldOperands LoadReactiveFieldOperands(const ir::Instruction& instruction);
  void EmitComputedRead(const ir::Instruction& instruction, llvm::Value* cell);
  void EmitTransientComputedCall(const ir::Instruction& instruction);
  void EmitTransientComputedCallback(const ir::Instruction& instruction, std::uint32_t callback);
  llvm::Value* CheckedCallableIndex(llvm::Value* callable, llvm::BasicBlock* general);
  void EmitClosedNullaryCall(const ir::Instruction& instruction,
                             std::span<const CallableTarget> targets);
  std::span<const CallableTarget> ClosedNullaryTargets(std::size_t index) const;
  struct ReactiveReadEntries final {
    llvm::FunctionCallee read;
    llvm::FunctionCallee cached;
  };
  void EmitCachedReactiveRead(const ir::Instruction& instruction,
                              ReactiveReadEntries entries,
                              std::span<llvm::Value* const> arguments);
  std::expected<void, std::string> EmitReference(const ir::Instruction& instruction);
  void EmitNewInstance(const ir::Instruction& instruction);
  void EmitNewArray(const ir::Instruction& instruction);
  llvm::Value* Encode(ir::RegisterId reg);
  llvm::Value* EncodeChecked(llvm::Value* value, const SourceType& type);
  llvm::Value* ConvertValue(llvm::Value* value, const SourceType& source, const SourceType& target);
  llvm::Value* Pack(llvm::Value* encoded, std::size_t index);
  enum class ArgumentPrefix : std::uint8_t { None, Implicit };
  void PackArguments(ir::RegisterId first,
                     std::size_t count,
                     ArgumentPrefix prefix = ArgumentPrefix::None);
  void Unpack(ir::RegisterId reg);
  void UnpackFrom(ir::RegisterId reg, llvm::Value* address);
  void CompleteCall(llvm::Value* status, ir::RegisterId result);
  void CompleteCall(llvm::Value* status, ir::RegisterId result, const SourceType& type);
  void EmitRuntimeBuiltin(const ir::Instruction& instruction);
  llvm::Value* EmitTypeTest(const ir::Instruction& instruction);
  void EmitReflectedField(const ir::Instruction& instruction, reflection::Operation operation);
  void EmitReflectedCall(const ir::Instruction& instruction, reflection::Operation operation);
  const reflection::Member* BoundReflectedMember(const ir::Instruction& instruction,
                                                 reflection::Operation operation) const;
  llvm::Value* EmitReflectedCallTarget(const ir::Instruction& instruction,
                                       reflection::Operation operation,
                                       llvm::Value* entry,
                                       std::span<llvm::Value* const> arguments);
  void EmitReflectedLookup(const ir::Instruction& instruction, reflection::Operation operation);
  void CacheReflectionMembers();
  llvm::Value* ReflectionCacheAddress(std::size_t offset);
  llvm::Value* LoadReflectionCache(llvm::Type* type, llvm::Value* cache, std::size_t offset);
  struct ReflectionEpochOffsets final {
    std::size_t epoch;
    std::size_t observed;
  };
  enum class ReflectionPoll : std::uint8_t { Ordinary, Bounded };
  llvm::Value* GuardReflectionEpoch(llvm::Value* cache,
                                    ReflectionEpochOffsets offsets,
                                    llvm::BasicBlock& slow,
                                    llvm::Value* eligible,
                                    ReflectionPoll poll = ReflectionPoll::Ordinary);
  llvm::Value* IsReflectionReceiver(ir::RegisterId receiver);
  void GuardReflectionLayout(llvm::Value& receiver,
                             llvm::Value* receiver_layout_id,
                             llvm::BasicBlock& slow);
  void StoreRoots(std::size_t index);
  void ClearRoots(std::size_t index);
  llvm::Value* RootAddress(std::size_t slot);
  void ClearRoot(std::size_t slot);
  std::expected<void, std::string> EmitInstruction(const ir::Instruction& instruction);
  std::optional<CallableTarget> CallTarget(std::size_t index) const;
  bool IsLeafCall(std::optional<CallableTarget> target, std::size_t instruction) const;
  void StoreCallResult(ir::RegisterId reg, const SourceType& type, llvm::Value* address);
  void EmitCall(const ir::Instruction& instruction, CallableTarget selected);
  bool CanInlineForwardedComputedRead(const ir::Instruction& instruction) const;
  void EmitForwardedComputedRead(const ir::Instruction& instruction);
  llvm::CallInst* EmitNamedBaselineCall(const ir::Instruction& instruction,
                                        CallableTarget selected);
  llvm::BasicBlock* GuardBaselineCall(const ir::Instruction& instruction, CallableTarget selected);
  void EmitLeafCall(const ir::Instruction& instruction,
                    CallableTarget selected,
                    std::span<llvm::Value*> arguments,
                    const ir::StructReceiver* array_receiver);
  void EmitForwardedLeafCall(const ir::Instruction& instruction, CallableTarget selected);
  llvm::BasicBlock* EmitIntrinsicCall(const ir::Instruction& instruction, std::uint32_t target);
  llvm::Value* BoundCallReceiver(ir::RegisterId callable, const ir::Function& callee);
  std::vector<llvm::Value*> CallArguments(const ir::Instruction& instruction,
                                          CallableTarget selected,
                                          const BorrowedCall* borrowed,
                                          const ir::StructReceiver* array_receiver = nullptr);
  llvm::CallInst* CreateDirectCall(const ir::Instruction& instruction,
                                   llvm::Function& target,
                                   std::span<llvm::Value* const> arguments);
  void BindArguments();
  llvm::Value* StructCallReceiver(const ir::Instruction& instruction,
                                  ir::RegisterId reg,
                                  const SourceType& type);
  llvm::Value* StructReceiverPlace(const ir::StructReceiver& place);
  void InitializeRecords();
  void EmitConstant(const ir::Instruction& instruction);
  std::expected<void, std::string> EmitInstructionBlock(std::size_t index);
  std::expected<void, std::string> EmitIntegerCallback();
  void ReturnIntegerCallback(llvm::Value* value, llvm::Value* status);
  void PrepareFrame();
  template <typename Address>
  void BindFrameSlots(const Address& address);
  std::size_t PlanAuxiliaryStorage();
  std::size_t PlanPrivateAsciiStorage() const;
  llvm::Value* PrivateAsciiAddress(ir::RegisterId reg);
  void EmitPrivateAsciiFormat(const ir::Instruction& instruction, llvm::Value* output);
  void EmitPrivateAscii(const ir::Instruction& instruction);
  std::size_t PlanJsonViewStorage();
  void InitializeJsonView();
  void EmitJsonViewParse(const ir::Instruction& instruction);
  void EmitJsonViewRead(const ir::Instruction& instruction);
  void EmitPrivateJSONResult(const ir::Instruction& instruction);
  struct JsonNode final {
    llvm::Value* address;
    llvm::Value* tag;
  };
  llvm::Value* EmitJsonScalarEqual(JsonNode value, ir::RegisterId other);
  llvm::Value* EmitJsonIndex(const ir::Instruction& instruction, JsonNode value);
  [[nodiscard]] bool CanUseLeafEntry() const;
  [[nodiscard]] bool CanUseSynchronousStackFrame() const;
  [[nodiscard]] bool CanDeferRoots() const;
  [[nodiscard]] bool CanDelayRootRegistration() const;
  [[nodiscard]] bool CanExecuteWithoutCollection(std::size_t index) const;
  void BindFrameStorage();
  llvm::Value* HasStackCapacity(std::uint64_t reserved_bytes);
  llvm::Value* HasStackBudget(llvm::Value* depth, std::uint64_t reserved_bytes = 0);
  llvm::PHINode* EmitFrameBudget();
  void EmitFrameEntry();
  void EmitTraceFrame(llvm::Value* frame, Builder& cleanup, llvm::Value* depth);
  void EmitReflection(const ir::Instruction& instruction);
  llvm::Value* LinkStackRoots();
  void CacheImports();
  void BorrowHostExecution();
  void CacheConstants();
  [[nodiscard]] std::size_t ConstantSlot(const ir::Instruction& instruction) const;
  void CacheNativeStringViews();
  void CacheCollectionStorage();
  std::size_t PlanStringViewStorage();
  llvm::Value* AllocateAuxiliary(std::size_t bytes);
  void CacheFields();
  void PlanCallableReceiverCaptures();
  void PlanRepeatedReactiveLoop();
  void CaptureReactiveLoopEpoch();
  struct RepeatedReactiveLoop;
  void EmitReactiveLoopBackedge(const RepeatedReactiveLoop& plan);
  void EmitImport();
  llvm::Value* Output();
  void EmitAsyncFailure(llvm::Value* status);
  void EmitAsyncReturn(const ir::Instruction& instruction);
  void EmitAsyncInstruction(const ir::Instruction& instruction);
  void EmitTypedCompleter(const ir::Instruction& instruction, AsyncOperation operation);
  void EmitTypedCancellationToken(const ir::Instruction& instruction, AsyncOperation operation);
  [[nodiscard]] AsyncAction async_action() const {
    return async_.actions.empty() ? AsyncAction::Ordinary : async_.actions[instruction_index_];
  }
  void EmitAwait(const ir::Instruction& instruction);
  void EmitManagedAwait(const ir::Instruction& instruction, std::size_t saved);
  [[nodiscard]] bool TryEmitSleepIntegerField(llvm::Value* function, llvm::Value* origin);
  void EmitResumeDispatch();
  void EmitResumeValue(const ir::Instruction& instruction, llvm::Value* state);
  void StoreAsyncResult();

  llvm::Module& module_;
  const ir::Program& program_;
  const NativeCallPlan& calls_;
  llvm::Value* image_;
  std::span<llvm::Constant* const> json_constructors_;
  const EscapePlan& escape_;
  const ir::Function& source_;
  std::span<const std::size_t> origins_;
  std::size_t function_index_;
  NativeCodePlacement placement_;
  std::size_t instruction_index_ = 0;
  const FieldTargets& field_targets_;
  std::size_t temporary_count_;
  std::size_t suspension_capacity_;
  std::size_t erased_root_count_ = 0;
  bool erased_arguments_ = false;
  std::vector<std::uint8_t> runtime_calls_;
  std::vector<std::uint8_t> callable_receiver_captures_;
  const std::vector<std::optional<std::uint32_t>>& field_accesses_;
  const std::vector<FieldKindWrite>& field_kind_writes_;
  const std::vector<std::optional<CallableTarget>>& direct_calls_;
  const NullaryCallTargets& closed_nullary_targets_;
  std::span<const GeneratedFunction> generated_;
  llvm::Function* body_;
  NativeEntryKind kind_;
  NativeCodeTier tier_;
  Builder builder_;
  std::vector<llvm::Value*> slots_;
  std::vector<llvm::Value*> records_;
  std::vector<llvm::BasicBlock*> blocks_;
  struct RepeatedReactiveLoop final {
    std::size_t exit_test;
    std::size_t backedge;
    ir::RegisterId index;
    ir::RegisterId sum;
    ir::RegisterId term;
    std::uint32_t iterations;
  };
  std::optional<RepeatedReactiveLoop> repeated_reactive_loop_;
  llvm::Value* reactive_loop_epoch_ = nullptr;
  llvm::BasicBlock* cleanup_ = nullptr;
  llvm::PHINode* status_ = nullptr;
  llvm::PHINode* released_storage_ = nullptr;
  llvm::PHINode* released_storage_epoch_ = nullptr;
  llvm::Value* frame_result_ = nullptr;
  llvm::Value* frame_storage_epoch_ = nullptr;
  llvm::Value* arguments_ = nullptr;
  llvm::Value* struct_receiver_ = nullptr;
  llvm::Value* struct_receiver_value_ = nullptr;
  bool accessing_struct_receiver_ = false;
  llvm::Value* host_parent_ = nullptr;
  llvm::Value* host_trace_active_ = nullptr;
  llvm::Value* borrowed_caller_position_ = nullptr;
  llvm::Value* entry_depth_ = nullptr;
  llvm::Value* entry_stack_limit_ = nullptr;
  llvm::Value* entry_stack_position_ = nullptr;
  llvm::Value* global_owner_ = nullptr;
  llvm::Value* global_values_ = nullptr;
  llvm::Value* global_states_ = nullptr;
  llvm::Value* global_caches_ = nullptr;
  absl::flat_hash_map<std::uint32_t, llvm::Value*> global_ready_;
  absl::flat_hash_map<std::uint32_t, llvm::Value*> global_cached_values_;
  llvm::Value* result_ = nullptr;
  llvm::Value* leaf_result_ = nullptr;
  llvm::Value* instruction_slot_ = nullptr;
  llvm::Value* root_slots_ = nullptr;
  llvm::Value* stack_roots_frame_ = nullptr;
  llvm::Value* stack_roots_head_ = nullptr;
  llvm::Value* control_state_ = nullptr;
  llvm::Value* program_data_ = nullptr;
  llvm::Value* boundary_ready_ = nullptr;
  llvm::Value* frame_storage_ = nullptr;
  llvm::Value* construction_depth_ = nullptr;
  llvm::Value* checkpoint_ = nullptr;
  llvm::Constant* checkpoint_layout_ = nullptr;
  llvm::Value* checkpoint_initialized_ = nullptr;
  llvm::Value* checkpoint_values_ = nullptr;
  llvm::Value* recovery_storage_ = nullptr;
  llvm::Value* virtual_references_ = nullptr;
  llvm::Value* virtual_state_ = nullptr;
  llvm::Value* trace_frame_ = nullptr;
  llvm::Value* trace_initialized_ = nullptr;
  llvm::Value* import_frame_ = nullptr;
  llvm::Value* debug_values_ = nullptr;
  llvm::Value* field_caches_ = nullptr;
  struct DirectField final {
    llvm::Value* layout;
    ir::FieldId slot;
    std::uint32_t count;
  };
  absl::flat_hash_map<DeclarationId, DirectField> field_layouts_;
  bool leaf_entry_ = false;
  bool deferred_roots_ = false;
  bool delayed_root_registration_ = false;
  llvm::StructType* frame_type_ = nullptr;
  std::vector<std::optional<unsigned>> frame_locals_;
  unsigned temporary_field_ = 0;
  std::optional<unsigned> leaf_result_field_;
  std::optional<unsigned> auxiliary_field_;
  llvm::Value* auxiliary_storage_ = nullptr;
  llvm::Value* json_view_ = nullptr;
  std::size_t json_view_bytes_ = 0;
  llvm::Value* json_result_ = nullptr;
  std::size_t json_result_bytes_ = 0;
  std::size_t auxiliary_offset_ = 0;
  std::optional<std::size_t> auxiliary_bytes_;
  std::uint64_t frame_bytes_ = 0;
  std::uint64_t storage_bytes_ = 0;
  std::optional<NativeFrameLayout> frame_plan_;
  absl::flat_hash_map<std::uint32_t, llvm::Value*> imports_;
  absl::flat_hash_map<std::size_t, llvm::Value*> constants_;
  std::span<const std::optional<std::uint32_t>> string_constant_registers_;
  std::vector<std::uint32_t> native_view_constants_;
  absl::flat_hash_map<std::uint32_t, llvm::Value*> constant_string_views_;
  std::vector<llvm::Value*> map_lookups_;
  llvm::Value* collection_result_ = nullptr;
  std::vector<llvm::Value*> fixed_arrays_;
  llvm::StructType* fixed_array_cache_type_ = nullptr;
  std::size_t fixed_array_cache_bytes_ = 0;
  const CollectionStoragePlan& collection_storage_;
  const AsyncEmissionPlan& async_;
  ArrayEmissionFacts array_access_;
  std::span<const WeightedArraySum> weighted_sums_;
  std::span<const std::uint8_t> range_preserving_array_writes_;
  std::optional<FrameLocalStorage> frame_storage_plan_;
  const GlobalAccessFacts& global_access_;
  const NativeRootPlan& roots_;
  std::span<const std::optional<reflection::Operation>> reflection_operations_;
  std::vector<const reflection::Member*> reflection_members_;
  std::array<llvm::MDNode*, static_cast<std::size_t>(MemoryRegion::Count)> memory_tags_{};
  absl::flat_hash_map<std::uint64_t, llvm::MDNode*> field_payload_tags_;
  absl::flat_hash_map<std::uint64_t, llvm::MDNode*> field_kind_tags_;
  std::vector<std::optional<DeclarationId>> closed_field_declarations_;
};

struct NativeFunctionAnalysis final {
  EscapePlan escape;
  NativeRootPlan roots;
  std::optional<FrameLocalStorage> frame_storage;
};

std::vector<llvm::Constant*> EmitJSONConstructorTable(llvm::Module& module,
                                                      const ir::Program& program,
                                                      const runtime::NativeImage& image,
                                                      std::span<const GeneratedFunction> generated);

[[nodiscard]] NativeFunctionAnalysis PlanFunctionAnalysis(
    const ir::Program& program,
    const FieldTargets& field_targets,
    std::size_t function_index,
    NativeDebugging debugging,
    NativeCodeTier tier,
    EscapeOptimization optimization,
    std::span<const std::uint8_t> readonly_globals,
    std::span<const std::optional<BorrowedLayout>> borrowable,
    NativeCodePlacement placement);

std::expected<NativeFunctionMetrics, std::string> EmitFunction(
    llvm::Module& module,
    const ir::Program& program,
    const NativeCallPlan& calls,
    const FieldTargets& field_targets,
    ArrayEmissionFacts array_access,
    const GlobalAccessFacts& global_access,
    llvm::Constant* image,
    std::span<llvm::Constant* const> json_constructors,
    std::size_t function_index,
    const NativeFunctionAnalysis& analysis,
    std::span<const GeneratedFunction> generated,
    std::vector<std::size_t>& body_dependencies,
    NativeDebugging debugging,
    NativeCodePlacement placement,
    NativeCodeTier tier);

std::expected<NativeFunctionMetrics, std::string> EmitBorrowedFunction(
    llvm::Module& module,
    const ir::Program& program,
    const NativeCallPlan& calls,
    const FieldTargets& field_targets,
    ArrayEmissionFacts array_access,
    const GlobalAccessFacts& global_access,
    llvm::Constant* image,
    std::span<llvm::Constant* const> json_constructors,
    std::size_t function_index,
    const EscapePlan& plan,
    std::span<const GeneratedFunction> generated,
    NativeDebugging debugging,
    NativeCodePlacement placement);

}  // namespace vela::compiler::native
