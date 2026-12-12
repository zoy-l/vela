#include "compiler/aot/native_compiler.h"
#include "base/layout_description.h"
#include "base/reactivity.h"
#include "compiler/native/compile_options.h"
#include "runtime/native/native_symbols.h"

#include <algorithm>
#include <array>
#include <climits>
#include <cstddef>
#include <cstdint>
#include <expected>
#include <iterator>
#include <limits>
#include <optional>
#include <string>
#include <string_view>
#include <tuple>
#include <utility>
#include <vector>

#include <gtest/gtest.h>

#include <llvm/ADT/SmallVector.h>
#include <llvm/ADT/StringRef.h>
#include <llvm/Analysis/LoopInfo.h>
#include <llvm/Analysis/ValueTracking.h>
#include <llvm/IR/Attributes.h>
#include <llvm/IR/BasicBlock.h>
#include <llvm/IR/Constants.h>
#include <llvm/IR/DataLayout.h>
#include <llvm/IR/DerivedTypes.h>
#include <llvm/IR/Dominators.h>
#include <llvm/IR/Function.h>
#include <llvm/IR/GlobalValue.h>
#include <llvm/IR/GlobalVariable.h>
#include <llvm/IR/InstIterator.h>
#include <llvm/IR/InstrTypes.h>
#include <llvm/IR/Instructions.h>
#include <llvm/IR/IntrinsicInst.h>
#include <llvm/IR/Intrinsics.h>
#include <llvm/IR/LLVMContext.h>
#include <llvm/IR/Metadata.h>
#include <llvm/IR/Module.h>
#include <llvm/IR/Type.h>
#include <llvm/IR/Verifier.h>
#include <llvm/Support/Alignment.h>
#include <llvm/Support/Casting.h>
#include <llvm/Support/raw_ostream.h>
#include <llvm/TargetParser/Triple.h>

#include "base/builtin.h"
#include "base/native_program_mode.h"
#include "base/opcode.h"
#include "compiler/aot/native_reflection_optimizer.h"
#include "compiler/frontend/diagnostic.h"
#include "compiler/frontend/modules/source_loader.h"
#include "compiler/frontend/typing/semantic_model.h"
#include "compiler/ir/analysis.h"
#include "compiler/ir/ir.h"
#include "compiler/ir/lowerer.h"
#include "compiler/ir/preparation.h"
#include "compiler/native/call_targets.h"
#include "compiler/native/code_generator.h"
#include "compiler/native/escape_analysis.h"
#include "compiler/native/field_access.h"
#include "compiler/native/integer_loop_optimizer.h"
#include "compiler/native/memory_regions.h"
#include "compiler/native/native_call_optimizer.h"
#include "compiler/native/native_roots.h"
#include "compiler/native/runtime_helper_inliner.h"
#include "compiler/test_support/native_pass_test_support.h"
#include "compiler/test_support/preparation_test_support.h"
#include "compiler/test_support/test_sources.h"
#include "runtime/native/native_image.h"
#include "runtime/native/native_memory_layout.h"

namespace vela::compiler::aot {
namespace {

using ir::test::Prepare;
using native::test::ParseModule;
using native::test::WithFunctionLoops;

constexpr unsigned kWideIntegerLanes = 512 / std::numeric_limits<std::uint64_t>::digits;

const llvm::Function* DirectCallee(const llvm::Instruction& instruction) {
  const auto* call = llvm::dyn_cast<llvm::CallBase>(&instruction);
  return call == nullptr ? nullptr : call->getCalledFunction();
}

template <std::size_t Count>
std::array<std::size_t, Count> CountDirectCalls(
    const llvm::Function& function,
    const std::array<const llvm::Function*, Count>& targets) {
  std::array<std::size_t, Count> counts{};
  for (const auto& instruction : llvm::instructions(function)) {
    if (const auto* callee = DirectCallee(instruction)) {
      for (std::size_t index = 0; index < Count; ++index) {
        counts[index] += static_cast<std::size_t>(callee == targets[index]);
      }
    }
  }
  return counts;
}

bool IsVectorIntegerAddition(const llvm::Instruction& instruction,
                             std::optional<unsigned> lanes = std::nullopt) {
  const auto* type = instruction.getType();
  if (instruction.getOpcode() != llvm::Instruction::Add || !type->isVectorTy() ||
      !type->getScalarType()->isIntegerTy(std::numeric_limits<std::uint64_t>::digits)) {
    return false;
  }
  if (!lanes) {
    return true;
  }
  const auto* fixed = llvm::dyn_cast<llvm::FixedVectorType>(type);
  return fixed != nullptr && fixed->getNumElements() == *lanes;
}

bool HasVectorIntegerAddition(const llvm::Function& function,
                              std::optional<unsigned> lanes = std::nullopt) {
  return std::ranges::any_of(llvm::instructions(function), [&](const auto& instruction) {
    return IsVectorIntegerAddition(instruction, lanes);
  });
}

void ExpectWideProfile(const llvm::Function& function) {
  EXPECT_EQ(function.getFnAttribute("target-cpu").getValueAsString(), "x86-64-v4");
  EXPECT_TRUE(function.getFnAttribute("target-features").getValueAsString().empty());
  EXPECT_EQ(function.getFnAttribute("prefer-vector-width").getValueAsString(), "512");
}

TEST(NativeCompilerTest, BindsOnlyImmutableClosedReflectionDescriptorSources) {
  auto prepared = Prepare(R"(
[Reflect]
export class Counter {
  value: int = 0;
  add(value: int): int { this.value = value; return value; }
  twice(value: int): int { return value * 2; }
}
export class Derived extends Counter {}
const info = Reflect.typeInfo<Counter>();
const cached = info.findMethod('add');
const module = info.module;
let selected = cached;
let selectedField = info.findField('value');
export func replace(): void {
  selected = info.findMethod('twice');
  selectedField = info.findField('missing');
}
export func known(object: Counter, value: int): dynamic {
  const method = cached;
  if (method == null) { return null; }
  return method.invoke(object, CallArguments(items: [CallArgument(value: value)]));
}
export func queried(object: Counter, value: int): dynamic {
  const qualifier = module;
  if (qualifier == null) { return null; }
  const selectedType = Reflect.findType(qualifier, 'Counter');
  if (selectedType == null) { return null; }
  const method = selectedType.findMethod('add');
  if (method == null) { return null; }
  return method.invoke(object, CallArguments(items: [CallArgument(value: value)]));
}
export func mutableGlobal(object: Counter, value: int): dynamic {
  const method = selected;
  if (method == null) { return null; }
  return method.invoke(object, CallArguments(items: [CallArgument(value: value)]));
}
func parameter(method: MethodInfo<Counter>, object: Counter): dynamic {
  return method.invoke(object, CallArguments());
}
export func knownField(object: Counter, value: int): dynamic {
  const field = info.findField('value');
  if (field == null) { return null; }
  field.setValue(object, value);
  return field.getValue(object);
}
export func mutableField(object: Counter, value: int): dynamic {
  const field = selectedField;
  if (field == null) { return null; }
  field.setValue(object, value);
  return field.getValue(object);
}
func parameterField(field: FieldInfo<Counter>, object: Counter): dynamic {
  return field.getValue(object);
}
export func inherited(object: Derived): dynamic {
  const method = Reflect.typeInfo<Derived>().findMethod('add');
  if (method == null) { return null; }
  return method.invoke(object, CallArguments(items: [CallArgument(value: 4)]));
}
)");
  ASSERT_TRUE(prepared.Succeeded()) << frontend::DiagnosticsText(prepared.diagnostics);
  auto& program = prepared.program;
  BindNativeReflectedMembers(program);
  for (const auto& [name, expected] : std::array{
           std::pair{"known", 1},
           std::pair{"queried", 1},
           std::pair{"mutableGlobal", 0},
           std::pair{"parameter", 0},
           std::pair{"knownField", 2},
           std::pair{"mutableField", 0},
           std::pair{"parameterField", 0},
           std::pair{"inherited", 0},
       }) {
    const auto found = std::ranges::find(program.functions, name, &ir::Function::name);
    ASSERT_NE(found, program.functions.end());
    const auto bound = std::ranges::count_if(found->instructions, [](const auto& instruction) {
      return (ir::IsBuiltinCall(instruction, Builtin::Reflection) ||
              ir::IsBuiltinCall(instruction, Builtin::ReflectionInvoke)) &&
             instruction.reflection_member;
    });
    EXPECT_EQ(bound, expected) << name;
  }
  const auto compiled = Compile(program, {
                                             .exports =
                                                 {
                                                     "known",
                                                     "queried",
                                                     "mutableGlobal",
                                                     "knownField",
                                                     "mutableField",
                                                     "inherited",
                                                     "replace",
                                                 },
                                         });
  ASSERT_TRUE(compiled) << frontend::DiagnosticsText(compiled.error());
}

ir::LoweringResult PrepareReloadable(std::string_view source) {
  auto prepared = Prepare(source);
  prepared.program.native_mode = NativeProgramMode::Reloadable;
  return prepared;
}

std::expected<native::NativeModule, frontend::Diagnostics> GenerateForTest(
    const ir::Program& program,
    const std::string& name,
    NativeCodePlacement placement,
    NativeCodeTier tier = NativeCodeTier::Optimized,
    native::NativeDebugging debugging = native::NativeDebugging::Safepoints) {
  const auto calls = native::PlanNativeCalls(program, tier, debugging);
  const auto fields = native::FindFieldTargets(program);
  return native::Generate(program, calls, fields, name, debugging, tier,
                          native::EscapeOptimization::Enabled, placement);
}

struct RangeSpecializationCase final {
  std::string_view source;
  std::string_view module_name;
  std::string_view function_name;
};

template <typename Verify>
void WithGeneratedRangeFunctions(const RangeSpecializationCase& scenario, Verify verify) {
  const auto prepared = Prepare(scenario.source);
  ASSERT_TRUE(prepared.Succeeded()) << frontend::DiagnosticsText(prepared.diagnostics);
  const auto& functions = prepared.program.functions;
  const auto found = std::ranges::find(functions, scenario.function_name, &ir::Function::name);
  ASSERT_NE(found, functions.end());
  const auto name =
      std::string(scenario.module_name) + "_body_" + std::to_string(found - functions.begin());
  const auto generated = GenerateForTest(prepared.program, std::string(scenario.module_name),
                                         NativeCodePlacement::Linked);
  ASSERT_TRUE(generated) << frontend::DiagnosticsText(generated.error());
  const auto& module = *generated->module;
  const auto* generic = module.getFunction(name);
  const auto* specialized = module.getFunction(name + "_range");
  ASSERT_NE(generic, nullptr);
  ASSERT_NE(specialized, nullptr);
  verify(prepared.program, *generic, *specialized, name);
}

TEST(NativeCompilerTest, GenericTypeRefinementsVerifyBeforeDeadBranchesAreOptimizedAway) {
  for (const auto mode : {NativeProgramMode::Closed, NativeProgramMode::Reloadable}) {
    const auto lowered =
        ir::test::LowerBeforeOptimization(ir::test::kGenericTypeRefinementSource, mode);
    ASSERT_TRUE(lowered.Succeeded()) << frontend::DiagnosticsText(lowered.diagnostics);
    for (const auto placement : {NativeCodePlacement::Linked, NativeCodePlacement::Dynamic}) {
      for (const auto tier : {NativeCodeTier::Baseline, NativeCodeTier::Optimized}) {
        const auto generated =
            GenerateForTest(lowered.program, "generic_type_tests", placement, tier);
        ASSERT_TRUE(generated) << frontend::DiagnosticsText(generated.error());
        EXPECT_FALSE(llvm::verifyModule(*generated->module, &llvm::errs()));
      }
    }
  }
}

TEST(NativeCompilerTest, CheckpointTierIsInitializedBeforePollingAndNeverResetOnPublication) {
  const auto prepared = PrepareReloadable(R"(
external func observe(): void;
class Box { value: int = 0; }
export func fields(count: int): int {
  const box = Box();
  for (let index = 0; index < count; index++) { box.value += 1; }
  observe();
  return box.value;
}
export async func resumed(count: int): Future<int> {
  await sleep(1);
  return fields(count);
}
)");
  ASSERT_TRUE(prepared.Succeeded()) << frontend::DiagnosticsText(prepared.diagnostics);
  const auto generated =
      GenerateForTest(prepared.program, "checkpoint_tier", NativeCodePlacement::Dynamic);
  ASSERT_TRUE(generated) << frontend::DiagnosticsText(generated.error());
  auto& module = *generated->module;
  const auto& layout = module.getDataLayout();
  std::size_t checked_functions = 0;
  std::size_t checked_resumptions = 0;
  for (auto& function : module) {
    if (function.isDeclaration()) {
      continue;
    }
    const llvm::DominatorTree dominators(function);
    bool checked = false;
    for (const auto& instruction : llvm::instructions(function)) {
      const auto* load = llvm::dyn_cast<llvm::LoadInst>(&instruction);
      const auto* ready = instruction.getMetadata(native::kNativePollReadyStateMetadata);
      if (load == nullptr || ready == nullptr ||
          llvm::mdconst::extract<llvm::ConstantInt>(ready->getOperand(0))->isZero()) {
        continue;
      }
      SCOPED_TRACE(function.getName().str());
      std::int64_t load_offset = 0;
      const auto* load_base =
          llvm::GetPointerBaseWithConstantOffset(load->getPointerOperand(), load_offset, layout);
      std::size_t initializations = 0;
      for (const auto& candidate : llvm::instructions(function)) {
        const auto* store = llvm::dyn_cast<llvm::StoreInst>(&candidate);
        if (store == nullptr) {
          continue;
        }
        std::int64_t store_offset = 0;
        const auto* store_base = llvm::GetPointerBaseWithConstantOffset(store->getPointerOperand(),
                                                                        store_offset, layout);
        if (store_base != load_base || store_offset != load_offset) {
          continue;
        }
        const auto* tier = llvm::dyn_cast<llvm::ConstantInt>(store->getValueOperand());
        ASSERT_NE(tier, nullptr);
        EXPECT_EQ(tier->getZExtValue(), static_cast<std::uint8_t>(NativeCodeTier::Optimized));
        EXPECT_TRUE(dominators.dominates(store, load));
        ++initializations;
      }
      EXPECT_EQ(initializations, 1U);
      checked = true;
    }
    checked_functions += static_cast<std::size_t>(checked);
    checked_resumptions +=
        static_cast<std::size_t>(checked && function.getName().ends_with("_optimized_resume"));
  }
  EXPECT_GE(checked_functions, 2U);
  EXPECT_GE(checked_resumptions, 1U);
}

TEST(NativeCompilerTest, ConvertsCachedStringConstantsToDynamicFieldRegisters) {
  const auto prepared = Prepare(R"(
class Box { value: dynamic = null; }
export func read(): dynamic {
  const box = Box();
  box.value = 'cached';
  return box.value;
}
)");
  ASSERT_TRUE(prepared.Succeeded());
  const auto result = Compile(prepared.program, {.exports = {"read"}});
  ASSERT_TRUE(result) << frontend::DiagnosticsText(result.error());
}

TEST(NativeCompilerTest, ReservesLeafResultsOnlyForCallsThatUseTheLeafEntry) {
  auto prepared = PrepareReloadable(R"(
func step(value: int): int { return value + 1; }
export func cold(value: int): int { return step(value); }
export func repeated(value: int): int {
  let sum = 0;
  for (let index = 0; index < 4; index++) { sum += step(value + index); }
  return sum;
}
)");
  ASSERT_TRUE(prepared.Succeeded());
  auto& program = prepared.program;
  const auto& functions = program.functions;
  const auto cold = std::ranges::find(functions, "cold", &ir::Function::name);
  const auto repeated = std::ranges::find(functions, "repeated", &ir::Function::name);
  ASSERT_NE(cold, functions.end());
  ASSERT_NE(repeated, functions.end());
  const auto step = std::ranges::find(functions, "step", &ir::Function::name);
  ASSERT_NE(step, functions.end());
  EXPECT_EQ(native::PlanNonrecursiveLeaf(*step, native::NativeDebugging::Safepoints),
            native::LeafKind::Bounded);
  const auto calls = native::PlanNativeCalls(program, NativeCodeTier::Optimized);
  const auto repeated_function = static_cast<std::size_t>(repeated - functions.begin());
  const native::CallEdge repeated_edge{
      .caller = repeated_function,
      .callee = static_cast<std::size_t>(step - functions.begin()),
  };
  EXPECT_FALSE(calls.IsEntrySlotRequired(repeated_edge));
  const auto& dependencies = calls.dependencies.at(repeated_edge.caller);
  EXPECT_NE(std::ranges::find(dependencies, repeated_edge.callee), dependencies.end());
  const auto generated = GenerateForTest(program, "leaf_frames", NativeCodePlacement::Dynamic);
  ASSERT_TRUE(generated) << frontend::DiagnosticsText(generated.error());
  const auto cold_index = std::to_string(cold - functions.begin());
  const auto repeated_index = std::to_string(repeated_function);
  const auto& module = *generated->module;
  for (const auto& [name, expected] : std::array{
           std::pair{"leaf_frames_body_" + repeated_index, false},
           std::pair{"leaf_frames_" + cold_index + "_optimized", false},
           std::pair{"leaf_frames_" + repeated_index + "_optimized", true},
       }) {
    const auto* body = module.getFunction(name);
    ASSERT_NE(body, nullptr) << name;
    EXPECT_EQ(std::ranges::any_of(
                  llvm::instructions(body),
                  [](const auto& instruction) { return instruction.getName() == "leaf.result"; }),
              expected)
        << name;
  }
}

TEST(NativeCompilerTest, BorrowedReceiversKeepTheirEntryWhenScalarFieldLeavesExist) {
  auto prepared = Prepare(R"(
class Counter {
  value: int;
  next(): int { this.value++; return this.value; }
}
export func calculate(initial: int): int {
  const counter = Counter(value: initial);
  return counter.next() + counter.value;
}
)");
  ASSERT_TRUE(prepared.Succeeded()) << frontend::DiagnosticsText(prepared.diagnostics);
  native::DevirtualizeNativeCalls(prepared.program, native::ClosedEntryVisibility::Exports);
  const auto& program = prepared.program;
  const auto& functions = program.functions;
  const auto caller = std::ranges::find(functions, "calculate", &ir::Function::name);
  ASSERT_NE(caller, functions.end());
  const auto method = std::ranges::find_if(caller->instructions, [&](const auto& instruction) {
    return instruction.opcode == Opcode::Call &&
           functions.at(instruction.index).return_type.kind == frontend::TypeDescriptor::Kind::Int;
  });
  ASSERT_NE(method, caller->instructions.end());
  const auto generated = GenerateForTest(program, "borrowed_leaf", NativeCodePlacement::Linked,
                                         NativeCodeTier::Baseline);
  ASSERT_TRUE(generated) << frontend::DiagnosticsText(generated.error());
  const auto& module = *generated->module;
  const auto ordinal = std::to_string(method->index);
  const auto* borrowed = module.getFunction("borrowed_leaf_borrowed_" + ordinal);
  const auto* borrowed_leaf = module.getFunction("borrowed_leaf_borrowed_" + ordinal + "_leaf");
  const auto* leaf = module.getFunction("borrowed_leaf_" + ordinal + "_leaf");
  ASSERT_NE(borrowed, nullptr);
  ASSERT_NE(borrowed_leaf, nullptr);
  ASSERT_NE(leaf, nullptr);
  const auto* body =
      module.getFunction("borrowed_leaf_body_" + std::to_string(caller - functions.begin()));
  ASSERT_NE(body, nullptr);
  const auto instructions = llvm::instructions(body);
  EXPECT_TRUE(std::ranges::any_of(instructions, [&](const auto& instruction) {
    const auto* call = llvm::dyn_cast<llvm::CallBase>(&instruction);
    return call != nullptr && call->getCalledFunction() == borrowed;
  }));
  EXPECT_FALSE(std::ranges::any_of(instructions, [&](const auto& instruction) {
    const auto* call = llvm::dyn_cast<llvm::CallBase>(&instruction);
    return call != nullptr && call->getCalledFunction() == leaf;
  }));
  EXPECT_TRUE(std::ranges::any_of(instructions, [&](const auto& instruction) {
    const auto* call = llvm::dyn_cast<llvm::CallBase>(&instruction);
    return call != nullptr && call->getCalledFunction() == borrowed_leaf;
  }));
  EXPECT_TRUE(std::ranges::any_of(instructions, [](const auto& instruction) {
    return instruction.getName() == "leaf.result";
  }));
}

TEST(NativeCompilerTest, BorrowedCaptureLeavesUseTheWrittenValueTypeAndKeepObservationSeparate) {
  auto prepared = Prepare(R"(
struct Pair { first: int; second: int; }
struct Named { first: int; label: string; }
export func selectPairs(values: Pair[]): int {
  return values.filter(value => value.first % 2 == 0).length;
}
export func selectNamed(values: Named[]): int {
  return values.filter(value => value.first % 2 == 0).length;
}
export func accumulate(values: int[]): int {
  let total = 0;
  values.forEach(value => { total += value; });
  return total;
}
export func replace(values: string[]): string {
  let current = '';
  values.forEach(value => { current = value; });
  return current;
}
)");
  ASSERT_TRUE(prepared.Succeeded()) << frontend::DiagnosticsText(prepared.diagnostics);
  native::DevirtualizeNativeCalls(prepared.program, native::ClosedEntryVisibility::Exports);
  const auto generated = GenerateForTest(prepared.program, "captured_stores",
                                         NativeCodePlacement::Linked, NativeCodeTier::Baseline);
  ASSERT_TRUE(generated) << frontend::DiagnosticsText(generated.error());
  const auto& module = *generated->module;
  const auto& functions = prepared.program.functions;
  for (const auto& [name, scalar] : std::array{
           std::pair{"accumulate", true},
           std::pair{"replace", false},
           std::pair{"selectPairs", true},
           std::pair{"selectNamed", false},
       }) {
    SCOPED_TRACE(name);
    const auto source = std::ranges::find(functions, name, &ir::Function::name);
    ASSERT_NE(source, functions.end());
    const auto* body =
        module.getFunction("captured_stores_body_" + std::to_string(source - functions.begin()));
    ASSERT_NE(body, nullptr);
    bool has_leaf = false;
    bool has_observable = false;
    for (const auto& instruction : llvm::instructions(body)) {
      const auto* call = llvm::dyn_cast<llvm::CallBase>(&instruction);
      const auto* target = call == nullptr ? nullptr : call->getCalledFunction();
      if (target == nullptr || !target->getName().starts_with("captured_stores_borrowed_")) {
        continue;
      }
      if (target->getName().ends_with("_leaf")) {
        has_leaf = true;
      } else {
        has_observable = true;
        if (scalar) {
          EXPECT_TRUE(call->hasFnAttr(llvm::Attribute::NoInline));
          EXPECT_NE(call->getMetadata(native::kNativeGuardFailureMetadata), nullptr);
        }
      }
    }
    EXPECT_EQ(has_leaf, scalar);
    EXPECT_TRUE(has_observable);
  }
}

TEST(NativeCompilerTest, DevirtualizesPrivateDynamicCallsWithOrderedArgumentSnapshots) {
  auto prepared = Prepare(R"(
class Counter {
  sum(left: int, right: int): int { return left * 10 + right; }
}
let current = 1;
func advance(): int { current++; return current; }
export func run(): int {
  const receiver: dynamic = Counter();
  return receiver.sum(current, advance()) as int;
}
)");
  ASSERT_TRUE(prepared.Succeeded()) << frontend::DiagnosticsText(prepared.diagnostics);
  auto& program = prepared.program;
  native::DevirtualizeNativeCalls(program, native::ClosedEntryVisibility::Exports);
  const auto& functions = program.functions;
  const auto caller = std::ranges::find(functions, "run", &ir::Function::name);
  ASSERT_NE(caller, functions.end());
  const auto& code = caller->instructions;
  EXPECT_FALSE(std::ranges::any_of(code, [](const auto& instruction) {
    return instruction.opcode == Opcode::NewArray ||
           ir::IsBuiltinCall(instruction, Builtin::DynamicResolveCall) ||
           ir::IsBuiltinCall(instruction, Builtin::DynamicMethodCall);
  }));
  const auto method = std::ranges::find_if(code, [&](const auto& instruction) {
    return instruction.opcode == Opcode::Call && functions[instruction.index].parameter_count == 3;
  });
  const auto advance = std::ranges::find_if(code, [&](const auto& instruction) {
    return instruction.opcode == Opcode::Call && functions[instruction.index].name == "advance";
  });
  ASSERT_NE(method, code.end());
  ASSERT_NE(advance, code.end());
  const auto flow = ir::AnalyzeFunctionFlow(*caller, functions);
  const auto first = flow.values.OriginDefinition(method->lhs + 1);
  ASSERT_TRUE(first);
  EXPECT_EQ(code[*first].opcode, Opcode::GetGlobal);
  EXPECT_LT(*first, static_cast<std::size_t>(advance - code.begin()));
  EXPECT_LT(advance, method);
}

TEST(NativeCompilerTest, RetainsDynamicBindingForUnknownReceiversNamesAndValueContracts) {
  auto prepared = Prepare(R"(
class Counter { next(value: int): int { return value; } }
export func unknown(receiver: dynamic): dynamic { return receiver.next(1); }
export func named(): dynamic {
  const receiver: dynamic = Counter(); return receiver.next(value: 1);
}
export func wrongType(): dynamic {
  const receiver: dynamic = Counter(); return receiver.next('wrong');
}
)");
  ASSERT_TRUE(prepared.Succeeded()) << frontend::DiagnosticsText(prepared.diagnostics);
  auto& program = prepared.program;
  native::DevirtualizeNativeCalls(program, native::ClosedEntryVisibility::Exports);
  const auto& functions = program.functions;
  for (const auto* const name : {"unknown", "named", "wrongType"}) {
    const auto caller = std::ranges::find(functions, name, &ir::Function::name);
    ASSERT_NE(caller, functions.end());
    EXPECT_TRUE(std::ranges::any_of(caller->instructions, [](const auto& instruction) {
      return ir::IsBuiltinCall(instruction, Builtin::DynamicMethodCall);
    })) << name;
  }
}

TEST(NativeCompilerTest, ReservesDistinctLeafResultsForBoundReflectedCalls) {
  auto prepared = Prepare(R"(
[Reflect]
class Counter {
  value: int = 0;
  add(value: int): int { this.value = value; return value; }
}
const info = Reflect.typeInfo<Counter>();
export func bound(object: Counter, value: int): dynamic {
  const method = info.findMethod('add');
  if (method == null) { return null; }
  return method.invoke(object, CallArguments(items: [CallArgument(value: value)]));
}
export func unbound(method: MethodInfo<Counter>, object: Counter, value: int): dynamic {
  return method.invoke(object, CallArguments(items: [CallArgument(value: value)]));
}
)");
  ASSERT_TRUE(prepared.Succeeded()) << frontend::DiagnosticsText(prepared.diagnostics);
  auto& program = prepared.program;
  native::DevirtualizeNativeCalls(program, native::ClosedEntryVisibility::Exports);
  BindNativeReflectedMembers(program);
  const auto generated = GenerateForTest(program, "reflected_results", NativeCodePlacement::Linked);
  ASSERT_TRUE(generated) << frontend::DiagnosticsText(generated.error());
  const auto& functions = program.functions;
  for (const auto& [name, expected] :
       std::array{std::pair{"bound", true}, std::pair{"unbound", false}}) {
    const auto found = std::ranges::find(functions, name, &ir::Function::name);
    ASSERT_NE(found, functions.end());
    const auto* body = generated->module->getFunction("reflected_results_body_" +
                                                      std::to_string(found - functions.begin()));
    ASSERT_NE(body, nullptr) << name;
    EXPECT_EQ(std::ranges::any_of(
                  llvm::instructions(body),
                  [](const auto& instruction) { return instruction.getName() == "leaf.result"; }),
              expected)
        << name;
  }
}

TEST(NativeCompilerTest, LeafEntriesConsumeCallerDepthAndPreserveRecursivePrepayment) {
  const auto prepared = Prepare(R"(
func increment(value: int): int { return value + 1; }
func read(values: int[], index: int): int { return values[index]; }
func recurse(value: int): int {
  if (value <= 0) { return 0; }
  return value + recurse(value - 1);
}
export func calculate(values: int[]): int {
  let sum = 0;
  for (let index = 0; index < 4; index++) {
    sum += increment(read(values, index)) + recurse(index);
  }
  return sum;
}
)");
  ASSERT_TRUE(prepared.Succeeded()) << frontend::DiagnosticsText(prepared.diagnostics);
  const auto generated =
      GenerateForTest(prepared.program, "leaf_depth", NativeCodePlacement::Linked);
  ASSERT_TRUE(generated) << frontend::DiagnosticsText(generated.error());
  const auto& module = *generated->module;
  const auto& functions = prepared.program.functions;
  for (const auto* name : {"increment", "recurse"}) {
    const auto source = std::ranges::find(functions, name, &ir::Function::name);
    ASSERT_NE(source, functions.end());
    const auto* leaf =
        module.getFunction("leaf_depth_" + std::to_string(source - functions.begin()) + "_leaf");
    ASSERT_NE(leaf, nullptr) << name;
    const auto depth_index = static_cast<unsigned>(source->parameter_count + 1);
    const auto* depth = leaf->getArg(depth_index);
    EXPECT_TRUE(depth->getType()->isIntegerTy(std::numeric_limits<std::uint64_t>::digits));
    EXPECT_FALSE(depth->use_empty());
    for (const auto& instruction : llvm::instructions(leaf)) {
      const auto* load = llvm::dyn_cast<llvm::LoadInst>(&instruction);
      if (load == nullptr) {
        continue;
      }
      std::int64_t offset = 0;
      const auto* base = llvm::GetPointerBaseWithConstantOffset(load->getPointerOperand(), offset,
                                                                module.getDataLayout());
      EXPECT_FALSE(base == leaf->getArg(0) &&
                   std::cmp_equal(offset, runtime::NativeMemoryLayout::kExecutionDepth));
    }
    std::size_t calls = 0;
    for (const auto* user : leaf->users()) {
      const auto* call = llvm::dyn_cast<llvm::CallBase>(user);
      if (call == nullptr || call->getCalledFunction() != leaf) {
        continue;
      }
      ++calls;
      const auto* passed = call->getArgOperand(depth_index);
      if (call->getFunction() == leaf) {
        EXPECT_EQ(passed, depth);
      } else {
        const auto* next = llvm::dyn_cast<llvm::BinaryOperator>(passed);
        ASSERT_NE(next, nullptr);
        EXPECT_EQ(next->getOpcode(), llvm::Instruction::Add);
        const auto* one = llvm::dyn_cast<llvm::ConstantInt>(next->getOperand(1));
        ASSERT_NE(one, nullptr);
        EXPECT_TRUE(one->isOne());
      }
    }
    EXPECT_GT(calls, 0U) << name;
  }
}

class ReadonlyLeafInliningTest
    : public testing::TestWithParam<std::tuple<bool, NativeCodeTier, native::NativeDebugging>> {};

TEST_P(ReadonlyLeafInliningTest, KeepsGuardedBodiesSeparateAndRespectsTierAndDebugging) {
  const auto [large, tier, debugging] = GetParam();
  auto prepared =
      PrepareReloadable("func kernel(values: int[], index: int): int { return values[index]; }");
  ASSERT_TRUE(prepared.Succeeded());
  auto& program = prepared.program;
  auto& functions = program.functions;
  const auto kernel = std::ranges::find(functions, "kernel", &ir::Function::name);
  ASSERT_NE(kernel, functions.end());
  auto& instructions = kernel->instructions;
  ASSERT_LE(instructions.size(), native::kMaximumInlineInstructions);
  if (large) {
    const auto read = std::ranges::find(instructions, Opcode::GetIndex, &ir::Instruction::opcode);
    ASSERT_NE(read, instructions.end());
    instructions.insert(read, native::kMaximumInlineInstructions + 1 - instructions.size(), *read);
  }
  const auto index = std::to_string(kernel - functions.begin());
  const auto generated =
      GenerateForTest(program, "readonly_inlining", NativeCodePlacement::Dynamic, tier, debugging);
  ASSERT_TRUE(generated) << frontend::DiagnosticsText(generated.error());
  const auto& module = *generated->module;
  const auto guarded =
      tier == NativeCodeTier::Optimized && debugging == native::NativeDebugging::Safepoints;
  const auto* body = module.getFunction("readonly_inlining_body_" + index);
  ASSERT_NE(body, nullptr);
  EXPECT_EQ(body->hasFnAttribute(llvm::Attribute::AlwaysInline), !large && !guarded);
  const auto* leaf = module.getFunction("readonly_inlining_" + index + "_leaf");
  EXPECT_EQ(leaf != nullptr, guarded);
  if (leaf != nullptr) {
    EXPECT_TRUE(leaf->hasFnAttribute(llvm::Attribute::AlwaysInline));
  }
}

INSTANTIATE_TEST_SUITE_P(EntryModes,
                         ReadonlyLeafInliningTest,
                         testing::Combine(testing::Bool(),
                                          testing::Values(NativeCodeTier::Baseline,
                                                          NativeCodeTier::Optimized),
                                          testing::Values(native::NativeDebugging::Safepoints,
                                                          native::NativeDebugging::SourceLines,
                                                          native::NativeDebugging::Instructions)));

TEST(NativeCompilerTest, ReadonlyManagedLoadsCannotCollectBeforeReturningToTheirCaller) {
  auto prepared = PrepareReloadable(R"(
func nested(values: int[][], index: int): int { return values[index][0]; }
func discarded(values: string[], index: int): int { const unused = values[index]; return 42; }
)");
  ASSERT_TRUE(prepared.Succeeded()) << frontend::DiagnosticsText(prepared.diagnostics);
  auto& program = prepared.program;
  const auto generated = GenerateForTest(program, "managed_read", NativeCodePlacement::Dynamic);
  ASSERT_TRUE(generated) << frontend::DiagnosticsText(generated.error());
  const auto& functions = program.functions;
  for (const auto* name : {"nested", "discarded"}) {
    const auto found = std::ranges::find(functions, name, &ir::Function::name);
    ASSERT_NE(found, functions.end());
    EXPECT_EQ(native::PlanNonrecursiveLeaf(*found, native::NativeDebugging::Safepoints),
              native::LeafKind::Guarded);
    EXPECT_TRUE(std::ranges::any_of(found->instructions, [&](const auto& instruction) {
      using Kind = frontend::TypeDescriptor::Kind;
      const auto kind = found->value_types.at(instruction.dst).kind;
      return instruction.opcode == Opcode::GetIndex &&
             (kind == Kind::Array || kind == Kind::String);
    }));
    const auto* leaf = generated->module->getFunction(
        "managed_read_" + std::to_string(found - functions.begin()) + "_leaf");
    ASSERT_NE(leaf, nullptr);
    for (const auto& instruction : llvm::instructions(leaf)) {
      if (const auto* call = llvm::dyn_cast<llvm::CallBase>(&instruction)) {
        const auto* target = call->getCalledFunction();
        ASSERT_NE(target, nullptr);
        EXPECT_TRUE(target->isIntrinsic()) << target->getName().str();
      }
    }
  }
}

TEST(NativeCompilerTest, StackRootCleanupRestoresTheHeadLoadedOnEntry) {
  auto prepared = PrepareReloadable("func length(values: int[]): int { return values.length; }");
  ASSERT_TRUE(prepared.Succeeded());
  auto& program = prepared.program;
  const auto& functions = program.functions;
  const auto found = std::ranges::find(functions, "length", &ir::Function::name);
  ASSERT_NE(found, functions.end());
  const auto generated = GenerateForTest(program, "root_restore", NativeCodePlacement::Dynamic,
                                         NativeCodeTier::Baseline);
  ASSERT_TRUE(generated) << frontend::DiagnosticsText(generated.error());
  const auto* body = generated->module->getFunction("root_restore_body_" +
                                                    std::to_string(found - functions.begin()));
  ASSERT_NE(body, nullptr);
  const auto cleanup = std::ranges::find_if(
      *body, [](const auto& block) { return block.getName() == "frame.restored"; });
  ASSERT_NE(cleanup, body->end());
  const auto restore = std::ranges::find_if(
      *cleanup, [](const auto& instruction) { return llvm::isa<llvm::StoreInst>(instruction); });
  ASSERT_NE(restore, cleanup->end());
  const auto& store = llvm::cast<llvm::StoreInst>(*restore);
  const auto* previous = llvm::dyn_cast<llvm::LoadInst>(store.getValueOperand());
  ASSERT_NE(previous, nullptr);
  EXPECT_EQ(previous->getPointerOperand(), store.getPointerOperand());
  EXPECT_NE(previous->getParent(), &*cleanup);
}

TEST(NativeCompilerTest, DelayedStackRootCleanupRestoresTheHeadOnlyAfterRegistration) {
  auto prepared = PrepareReloadable("func length(values: int[]): int { return values.length; }");
  ASSERT_TRUE(prepared.Succeeded());
  const auto& program = prepared.program;
  const auto& functions = program.functions;
  const auto found = std::ranges::find(functions, "length", &ir::Function::name);
  ASSERT_NE(found, functions.end());
  const auto generated = GenerateForTest(program, "delayed_roots", NativeCodePlacement::Dynamic);
  ASSERT_TRUE(generated) << frontend::DiagnosticsText(generated.error());
  const auto& module = *generated->module;
  const auto* body =
      module.getFunction("delayed_roots_body_" + std::to_string(found - functions.begin()));
  ASSERT_NE(body, nullptr);
  const auto initialize =
      std::ranges::find(*body, llvm::StringRef("frame.initialize"), &llvm::BasicBlock::getName);
  const auto restore =
      std::ranges::find(*body, llvm::StringRef("frame.restore"), &llvm::BasicBlock::getName);
  const auto restored =
      std::ranges::find(*body, llvm::StringRef("frame.restored"), &llvm::BasicBlock::getName);
  ASSERT_NE(initialize, body->end());
  ASSERT_NE(restore, body->end());
  ASSERT_NE(restored, body->end());
  const auto link = std::ranges::find_if(*initialize, [&](const auto& instruction) {
    const auto* store = llvm::dyn_cast<llvm::StoreInst>(&instruction);
    const auto* head =
        store != nullptr ? llvm::dyn_cast<llvm::LoadInst>(store->getPointerOperand()) : nullptr;
    if (head == nullptr) {
      return false;
    }
    std::int64_t offset = 0;
    const auto* base = llvm::GetPointerBaseWithConstantOffset(head->getPointerOperand(), offset,
                                                              module.getDataLayout());
    return base == body->getArg(0) &&
           std::cmp_equal(offset, runtime::NativeMemoryLayout::kExecutionStackRoots);
  });
  ASSERT_NE(link, initialize->end());
  const auto* head = llvm::cast<llvm::StoreInst>(*link).getPointerOperand();
  const auto save = std::ranges::find_if(*initialize, [&](const auto& instruction) {
    const auto* store = llvm::dyn_cast<llvm::StoreInst>(&instruction);
    const auto* previous =
        store != nullptr ? llvm::dyn_cast<llvm::LoadInst>(store->getValueOperand()) : nullptr;
    return previous != nullptr && previous->getPointerOperand() == head;
  });
  ASSERT_NE(save, initialize->end());
  const auto cleanup = std::ranges::find_if(*restore, [&](const auto& instruction) {
    const auto* store = llvm::dyn_cast<llvm::StoreInst>(&instruction);
    return store != nullptr && store->getPointerOperand() == head;
  });
  ASSERT_NE(cleanup, restore->end());
  const auto* previous =
      llvm::dyn_cast<llvm::LoadInst>(llvm::cast<llvm::StoreInst>(*cleanup).getValueOperand());
  ASSERT_NE(previous, nullptr);
  std::int64_t loaded_offset = 0;
  std::int64_t stored_offset = 0;
  const auto* loaded_base = llvm::GetPointerBaseWithConstantOffset(
      previous->getPointerOperand(), loaded_offset, module.getDataLayout());
  const auto* stored_base =
      llvm::GetPointerBaseWithConstantOffset(llvm::cast<llvm::StoreInst>(*save).getPointerOperand(),
                                             stored_offset, module.getDataLayout());
  EXPECT_EQ(loaded_base, stored_base);
  EXPECT_EQ(loaded_offset, stored_offset);
  const auto* predecessor = restore->getSinglePredecessor();
  ASSERT_NE(predecessor, nullptr);
  const auto* guard = llvm::dyn_cast<llvm::CondBrInst>(predecessor->getTerminator());
  ASSERT_NE(guard, nullptr);
  EXPECT_EQ(guard->getSuccessor(0), &*restore);
  EXPECT_EQ(guard->getSuccessor(1), &*restored);
}

TEST(NativeCompilerTest, RejectsDevelopmentModulesBeforePruningUnusedFunctions) {
  for (const auto* const module : {"sdk:test", "sdk:mock"}) {
    const auto prepared =
        Prepare("import '" + std::string(module) + "'; export func main(): int { return 42; }");
    ASSERT_TRUE(prepared.Succeeded()) << frontend::DiagnosticsText(prepared.diagnostics);
    for (const auto mode : {NativeEntryMode::Library, NativeEntryMode::Executable}) {
      const auto result = Compile(prepared.program, {.exports = {"main"}, .entry_mode = mode});
      ASSERT_FALSE(result) << module;
      ASSERT_EQ(result.error().size(), 1U);
      EXPECT_NE(result.error().front().message.find("cannot import development module"),
                std::string::npos);
      EXPECT_NE(result.error().front().message.find(module), std::string::npos);
    }
  }
}

TEST(NativeCompilerTest, EmitsOfflineObjectWithScalarCallsAndControlFlow) {
  const auto prepared = Prepare(R"(
func twice(value: int): int { return value * 2; }
export func main(): int {
  let sum = 0;
  for (let index = 0; index < 10; index++) { sum += twice(index); }
  return sum;
}
)");
  ASSERT_TRUE(prepared.Succeeded());
  const auto result = Compile(prepared.program, {.exports = {"main"}, .preserve_ir = true});
  ASSERT_TRUE(result.has_value()) << result.error().front().message;
  EXPECT_FALSE(result->object.empty());
  EXPECT_EQ(result->target, runtime::NativeTargetIdentity());
  EXPECT_NE(result->llvm_ir.find("vela_aot_entry_"), std::string::npos);
  ASSERT_EQ(result->exports.size(), 1U);
  EXPECT_EQ(result->exports.front().symbol, "vela_aot_export_1");
  EXPECT_NE(result->header.find("VelaAotStatus vela_aot_export_1"), std::string::npos);
  EXPECT_NE(result->header.find("Call_main"), std::string::npos);
  EXPECT_EQ(result->instantiate_symbol, "vela_aot_instantiate");
}

TEST(NativeCompilerTest, RestrictsRangeSpecializationsToLinkedAotBodies) {
  WithGeneratedRangeFunctions(
      {
          .source = R"(
func read(values: int[], index: int): int { return values[index] + 1; }
export func run(): int { return read([1, 2, 3], 2); }
)",
          .module_name = "ranges",
          .function_name = "read",
      },
      [](const auto& program, const auto& generic, const auto& specialized, const auto& name) {
        const auto checked_adds = [](const llvm::Function& function) {
          return std::ranges::count_if(llvm::instructions(function), [](const auto& instruction) {
            const auto* call = llvm::dyn_cast<llvm::CallBase>(&instruction);
            const auto* callee = call == nullptr ? nullptr : call->getCalledFunction();
            return callee != nullptr && callee->getName().starts_with("llvm.sadd.with.overflow");
          });
        };
        EXPECT_EQ(checked_adds(generic), 1);
        EXPECT_EQ(checked_adds(specialized), 0);
        EXPECT_FALSE(generic.hasParamAttribute(2, llvm::Attribute::Range));
        ASSERT_TRUE(specialized.hasParamAttribute(2, llvm::Attribute::Range));
        const auto& range =
            specialized.getAttributes().getParamAttr(2, llvm::Attribute::Range).getRange();
        EXPECT_EQ(range.getLower().getSExtValue(), 2);
        EXPECT_EQ(range.getUpper().getSExtValue(), 3);
        const auto dynamic = GenerateForTest(program, "ranges", NativeCodePlacement::Dynamic);
        ASSERT_TRUE(dynamic) << frontend::DiagnosticsText(dynamic.error());
        EXPECT_EQ(dynamic->module->getFunction(name + "_range"), nullptr);
      });
}

TEST(NativeCompilerTest, BorrowsTheEntryProgramOnceWithoutMarkingExecutionImmutable) {
  const auto prepared = Prepare(R"(
[Reflect]
export class Counter { value: int = 0; }
let count = 0;
export func run(): int {
  const selectedType = Reflect.findType('main.vela', 'Counter');
  if (selectedType == null) { return -1; }
  const field = selectedType.findField('value');
  if (field == null) { return -1; }
  count++;
  return count;
}
)");
  ASSERT_TRUE(prepared.Succeeded()) << frontend::DiagnosticsText(prepared.diagnostics);
  const auto& functions = prepared.program.functions;
  const auto source = std::ranges::find(functions, "run", &ir::Function::name);
  ASSERT_NE(source, functions.end());
  const auto generated =
      GenerateForTest(prepared.program, "program_borrow", NativeCodePlacement::Linked);
  ASSERT_TRUE(generated) << frontend::DiagnosticsText(generated.error());
  const auto& module = *generated->module;
  const auto* body =
      module.getFunction("program_borrow_body_" + std::to_string(source - functions.begin()));
  ASSERT_NE(body, nullptr);
  std::size_t program_loads = 0;
  for (const auto& instruction : llvm::instructions(body)) {
    const auto* load = llvm::dyn_cast<llvm::LoadInst>(&instruction);
    if (load == nullptr) {
      continue;
    }
    std::int64_t offset = 0;
    const auto* base = llvm::GetPointerBaseWithConstantOffset(load->getPointerOperand(), offset,
                                                              module.getDataLayout());
    if (base == body->getArg(0) &&
        std::cmp_equal(offset, runtime::NativeMemoryLayout::kExecutionProgram)) {
      ++program_loads;
      EXPECT_EQ(load->getMetadata(llvm::LLVMContext::MD_invariant_load), nullptr);
    }
  }
  EXPECT_EQ(program_loads, 1U);
}

TEST(NativeCompilerTest, ProvenMutableGlobalAccessesDoNotAllocateReadinessSlots) {
  const auto prepared = Prepare(R"(
let value = 0;
export func run(input: int): int { value = input; return value; }
)");
  ASSERT_TRUE(prepared.Succeeded()) << frontend::DiagnosticsText(prepared.diagnostics);
  const auto generated = GenerateForTest(prepared.program, "globals", NativeCodePlacement::Linked);
  ASSERT_TRUE(generated) << frontend::DiagnosticsText(generated.error());
  for (const auto& function : *generated->module) {
    for (const auto& instruction : llvm::instructions(function)) {
      EXPECT_FALSE(instruction.getName().starts_with("global.is_ready"));
    }
  }
}

TEST(NativeCompilerTest, FixedArrayLengthsKeepBoundsProofsOutsideTheGenericEntry) {
  WithGeneratedRangeFunctions(
      {
          .source = R"(
func read(values: int[]): int { return values[0]; }
export func run(): int { return read([-9223372036854775808, 9223372036854775807]); }
)",
          .module_name = "lengths",
          .function_name = "read",
      },
      [](const auto&, const auto& generic, const auto& specialized, const auto&) {
        const auto bounds_checks = [](const llvm::Function& function) {
          return std::ranges::count_if(llvm::instructions(function), [](const auto& instruction) {
            const auto* comparison = llvm::dyn_cast<llvm::ICmpInst>(&instruction);
            if (comparison == nullptr || comparison->getPredicate() != llvm::CmpInst::ICMP_ULT) {
              return false;
            }
            const auto* length = llvm::dyn_cast<llvm::ZExtInst>(comparison->getOperand(1));
            return length != nullptr &&
                   length->getSrcTy()->isIntegerTy(std::numeric_limits<std::uint32_t>::digits);
          });
        };
        EXPECT_EQ(bounds_checks(generic), 1);
        EXPECT_EQ(bounds_checks(specialized), 0);
        const auto null_checks = [](const llvm::Function& function) {
          return std::ranges::count_if(llvm::instructions(function), [](const auto& instruction) {
            const auto* comparison = llvm::dyn_cast<llvm::ICmpInst>(&instruction);
            return comparison != nullptr && comparison->getPredicate() == llvm::CmpInst::ICMP_NE &&
                   comparison->getOperand(0)->getType()->isPointerTy() &&
                   llvm::isa<llvm::ConstantPointerNull>(comparison->getOperand(1));
          });
        };
        EXPECT_EQ(null_checks(generic), 0);
        EXPECT_EQ(null_checks(specialized), 0);
      });
}

TEST(NativeCompilerTest, EmitsConcreteGenericMethodsAndInterfaceSelectors) {
  for (const auto source : {
           ::vela::compiler::test::kGenericMethodsSource,
           ::vela::compiler::test::kMapLiteralSource,
           ::vela::compiler::test::kBlockClosureSource,
           ::vela::compiler::test::kMapLiteralAsyncSource,
           ::vela::compiler::test::kWrappedGenericMethodValuesSource,
       }) {
    const auto prepared = Prepare(source);
    ASSERT_TRUE(prepared.Succeeded()) << frontend::DiagnosticsText(prepared.diagnostics);
    const auto result = Compile(prepared.program, {.exports = {"main"}, .preserve_ir = true});
    ASSERT_TRUE(result) << frontend::DiagnosticsText(result.error());
    EXPECT_FALSE(result->object.empty());
    EXPECT_EQ(result->exports.size(), 1U);
  }
}

TEST(NativeCompilerTest, KnownUpdateClosuresRetainTheWrapperAndItsStackGrowthTargets) {
  auto prepared = Prepare(R"(
class Model { signal value: int = 0; }
const model = Model();
export func known(value: int): void {
  Reactive.update(() => { model.value = value; });
}
export func unknown(callback: () => void): void { Reactive.update(callback); }
export func replaced(select: bool): void {
  let action = () => { model.value = 1; };
  if (select) { action = () => { model.value = 2; }; }
  Reactive.update(action);
}
)");
  ASSERT_TRUE(prepared.Succeeded()) << frontend::DiagnosticsText(prepared.diagnostics);
  auto& program = prepared.program;
  native::DevirtualizeNativeCalls(program, native::ClosedEntryVisibility::Exports);
  const auto calls = native::PlanNativeCalls(program, NativeCodeTier::Baseline);
  std::optional<std::size_t> wrapper_index;
  std::optional<std::size_t> callback_index;
  for (const auto& [name, expected] : std::array{
           std::pair{"known", true},
           std::pair{"unknown", false},
           std::pair{"replaced", false},
       }) {
    const auto function = std::ranges::find(program.functions, name, &ir::Function::name);
    ASSERT_NE(function, program.functions.end());
    const auto index = static_cast<std::size_t>(function - program.functions.begin());
    const auto& targets = calls.direct_calls[index];
    std::size_t specialized = 0;
    for (std::size_t position = 0; position < function->instructions.size(); ++position) {
      const auto& instruction = function->instructions[position];
      if (instruction.opcode != Opcode::Call) {
        continue;
      }
      const auto& callee = program.functions[instruction.index];
      if (callee.instructions.size() != 2 ||
          !ir::IsBuiltinCall(callee.instructions.front(), Builtin::ReactiveUpdate)) {
        continue;
      }
      if (!targets.empty() && targets[position]) {
        ++specialized;
        wrapper_index = instruction.index;
        callback_index = targets[position]->function;
        const auto& dependencies = calls.dependencies[index];
        EXPECT_NE(std::ranges::find(dependencies, *wrapper_index), dependencies.end());
        EXPECT_NE(std::ranges::find(dependencies, *callback_index), dependencies.end());
      }
    }
    EXPECT_EQ(specialized, expected ? 1U : 0U) << name;
  }
  ASSERT_TRUE(wrapper_index);
  ASSERT_TRUE(callback_index);
  auto generated = GenerateForTest(program, "update_closures", NativeCodePlacement::Linked,
                                   NativeCodeTier::Baseline);
  ASSERT_TRUE(generated) << frontend::DiagnosticsText(generated.error());
  const auto original = "update_closures_body_" + std::to_string(*wrapper_index);
  const auto specialized = original + ".borrowed.update." + std::to_string(*callback_index);
  auto& module = *generated->module;
  const auto* body = module.getFunction(specialized);
  const auto* grow = module.getFunction(specialized + ".grow");
  const auto* entry = module.getFunction(specialized + ".grow.entry");
  ASSERT_NE(body, nullptr);
  ASSERT_NE(grow, nullptr);
  ASSERT_NE(entry, nullptr);
  EXPECT_TRUE(std::ranges::any_of(llvm::instructions(body), [&](const auto& instruction) {
    const auto* call = llvm::dyn_cast<llvm::CallBase>(&instruction);
    const auto* target = call == nullptr ? nullptr : call->getCalledFunction();
    return target != nullptr &&
           target->getName() == llvm::StringRef(runtime::kNativeUpdateBorrowedSymbol);
  }));
  EXPECT_TRUE(std::ranges::any_of(llvm::instructions(entry), [&](const auto& instruction) {
    const auto* call = llvm::dyn_cast<llvm::CallBase>(&instruction);
    return call != nullptr && call->getCalledFunction() == body;
  }));
  const auto finalized = native::Finalize(*generated);
  ASSERT_TRUE(finalized) << finalized.error();
}

TEST(NativeCompilerTest, ReactiveFieldsWatchReadersAndDefaultLocationsSurviveLinkedAotEmission) {
  const auto prepared = Prepare(R"(
export class Model { signal value: int = 1; computed doubled: int = this.value * 2; }
export func main(): int {
  const model = Model();
  const subscription = Reactive.watch(model.doubled, (current, previous) => {});
  Reactive.update(() => { model.value = 21; });
  subscription.dispose();
  return model.doubled;
}
)");
  ASSERT_TRUE(prepared.Succeeded()) << frontend::DiagnosticsText(prepared.diagnostics);
  const auto result = Compile(prepared.program, {.exports = {"main"}, .preserve_ir = true});
  ASSERT_TRUE(result) << frontend::DiagnosticsText(result.error());
  EXPECT_FALSE(result->object.empty());
  const auto model = std::ranges::find(result->program.classes, "Model", &ir::Class::name);
  ASSERT_NE(model, result->program.classes.end());
  ASSERT_EQ(model->fields.size(), 2U);
  EXPECT_EQ(model->fields[0].reactivity, Reactivity::Signal);
  EXPECT_EQ(model->fields[1].reactivity, Reactivity::Computed);
  const auto location = model->fields[0].default_location;
  ASSERT_TRUE(location);
  EXPECT_EQ(location->line, 2U);
  EXPECT_TRUE(result->llvm_ir.contains(runtime::kNativeBuiltinSymbol));
}

TEST(NativeCompilerTest, ImmediateWatchBlockUsesTheLambdaAsTheReaderBody) {
  const auto prepared = Prepare(R"(
export func observe(read: () => double): WatchSubscription {
  return Reactive.watch((() => { read(); return 0.0; })(), (current, previous) => {});
}
)");
  ASSERT_TRUE(prepared.Succeeded()) << frontend::DiagnosticsText(prepared.diagnostics);
  const auto& program = prepared.program;
  const auto reader =
      std::ranges::find(program.classes, ir::Class::Kind::ReactiveRead, &ir::Class::kind);
  ASSERT_NE(reader, program.classes.end());
  ASSERT_TRUE(reader->callable);
  const auto& body = program.functions.at(reader->callable->function).instructions;
  EXPECT_EQ(std::ranges::count(body, Opcode::NewInstance, &ir::Instruction::opcode), 0);
  EXPECT_EQ(std::ranges::count(body, Opcode::CallIndirect, &ir::Instruction::opcode), 1);
}

TEST(NativeCompilerTest, ListWatchPayloadLayoutsSurviveLinkedAotReachability) {
  const auto prepared = Prepare(R"(
signal rows = [1, 2];
export func main(): WatchSubscription {
  const watch: (Reactive.read<Reactive.list<int>>, (ListBatch<int>) => void) => WatchSubscription =
      Reactive.watch<int>;
  return watch(rows, batch => { print(batch.operation(0).get(0)); });
}
)");
  ASSERT_TRUE(prepared.Succeeded()) << frontend::DiagnosticsText(prepared.diagnostics);
  const auto result = Compile(prepared.program, {.exports = {"main"}, .preserve_ir = true});
  ASSERT_TRUE(result) << frontend::DiagnosticsText(result.error());
  EXPECT_FALSE(result->object.empty());
  EXPECT_TRUE(std::ranges::any_of(result->program.classes,
                                  [](const auto& type) { return type.name == "ListBatch<int>"; }));
  EXPECT_TRUE(std::ranges::any_of(
      result->program.classes, [](const auto& type) { return type.name == "ListOperation<int>"; }));
}

TEST(NativeCompilerTest, ReactiveReadsUseTypedEntriesAndClosedComputedFieldsLoadTheirOwnCell) {
  const auto prepared = Prepare(R"(
struct Padding { first: int; second: int; }
class Base { padding: Padding = Padding(first: 1, second: 2); }
class Model extends Base {
  signal input: int = 21;
  computed doubled: int = this.input * 2;
}
export func main(): int {
  signal input = 1;
  computed value = input + 1;
  Reactive.update(() => { input = 2; });
  return Model().doubled + value;
}
)");
  ASSERT_TRUE(prepared.Succeeded()) << frontend::DiagnosticsText(prepared.diagnostics);
  const auto result = Compile(prepared.program, {.exports = {"main"}, .preserve_ir = true});
  ASSERT_TRUE(result) << frontend::DiagnosticsText(result.error());
  EXPECT_TRUE(result->llvm_ir.contains(runtime::kNativeReadComputedSymbol));
  EXPECT_TRUE(result->llvm_ir.contains(runtime::kNativeReadSignalFieldSymbol));
  EXPECT_TRUE(result->llvm_ir.contains(runtime::kNativeWriteSignalFieldSymbol));
  EXPECT_FALSE(result->llvm_ir.contains(runtime::kNativeReadComputedFieldSymbol));
  // 最终优化会内联并删除快速入口；在发射阶段验证调用契约。
  const auto generated =
      GenerateForTest(prepared.program, "fixed_signal_reads", NativeCodePlacement::Linked);
  ASSERT_TRUE(generated) << frontend::DiagnosticsText(generated.error());
  const auto* fast =
      generated->module->getFunction(std::string(runtime::kNativeTryReadSignalFieldSymbol));
  ASSERT_NE(fast, nullptr);
  EXPECT_FALSE(fast->use_empty());
}

TEST(NativeCompilerTest, PureForwardingMappersUseTheOrderedComputedReadEntryOnlyInLinkedAot) {
  auto prepared = Prepare(R"(
class Source { signal value: double = 13.0; }
class Node {
  const evaluate: () => double;
  computed value: double = this.evaluate();
}
export func main(): double {
  const source = Source();
  const node = Node(evaluate: () => source.value + 1.0);
  const readers: (() => double)[] = [() => node.value];
  return readers.map(reader => reader()).reduce((sum, value) => sum + value, 0.0);
}
)");
  ASSERT_TRUE(prepared.Succeeded()) << frontend::DiagnosticsText(prepared.diagnostics);
  native::DevirtualizeNativeCalls(prepared.program, native::ClosedEntryVisibility::Exports);
  for (const auto placement : {NativeCodePlacement::Linked, NativeCodePlacement::Dynamic}) {
    const auto generated = GenerateForTest(prepared.program, "forwarded_reads", placement);
    ASSERT_TRUE(generated) << frontend::DiagnosticsText(generated.error());
    const auto* read =
        generated->module->getFunction(std::string(runtime::kNativeTryReadOrderedDoubleSymbol));
    if (placement == NativeCodePlacement::Linked) {
      ASSERT_NE(read, nullptr);
      EXPECT_FALSE(read->use_empty());
      const auto* bind =
          generated->module->getFunction(std::string(runtime::kNativeBindBorrowedComputedSymbol));
      ASSERT_NE(bind, nullptr);
      EXPECT_TRUE(bind->getFunctionType()->getParamType(4)->isIntegerTy(32));
    } else {
      EXPECT_EQ(read, nullptr);
    }
  }
  const auto compiled = Compile(prepared.program, {.exports = {"main"}, .preserve_ir = true});
  ASSERT_TRUE(compiled) << frontend::DiagnosticsText(compiled.error());
  EXPECT_FALSE(compiled->llvm_ir.contains("declare void @vela_native_v1_bind_borrowed_computed"));
}

TEST(NativeCompilerTest, LargeClosedNullaryCallsUseTypedArgumentsWithoutSparseTables) {
  std::string source = "const readers: (() => double)[] = [";
  constexpr std::size_t kTargets = 12;
  for (std::size_t index = 0; index < kTargets; ++index) {
    if (index != 0) {
      source += ", ";
    }
    source += "() => " + std::to_string(index) + ".0";
  }
  source += "]; export func main(index: int): double { return readers[index](); }";
  const auto prepared = Prepare(source);
  ASSERT_TRUE(prepared.Succeeded()) << frontend::DiagnosticsText(prepared.diagnostics);
  const auto generated =
      GenerateForTest(prepared.program, "large_nullary", NativeCodePlacement::Linked);
  ASSERT_TRUE(generated) << frontend::DiagnosticsText(generated.error());
  EXPECT_FALSE(llvm::verifyModule(*generated->module));
  EXPECT_EQ(generated->module->getNamedGlobal("closure.typed.entries"), nullptr);
  std::size_t selected = 0;
  for (const auto& function : *generated->module) {
    selected += static_cast<std::size_t>(std::ranges::count_if(
        function, [](const auto& block) { return block.getName().starts_with("closure.select"); }));
  }
  EXPECT_GE(selected, kTargets);
}

TEST(NativeCompilerTest, ClosureParameterOriginsRequireOneInternalImmutableSource) {
  for (const auto& [source, expected_indirect] : std::array{
           std::pair{R"(
func wrap(reader: () => int): () => int { return () => reader(); }
export func main(): int { return wrap(() => 42)(); }
)",
                     0U},
           std::pair{R"(
func wrap(reader: () => int): () => int { return () => reader(); }
export func main(reader: () => int): int { return wrap(reader)(); }
)",
                     1U},
           std::pair{R"(
func wrap(reader: () => int): () => int { return () => reader(); }
export func main(): int {
  const first = wrap(() => 20);
  const second = wrap(() => 22);
  return first() + second();
}
)",
                     1U},
           std::pair{R"(
func wrap(reader: () => int): () => int {
  const read = () => reader();
  reader = () => 42;
  return read;
}
export func main(): int { return wrap(() => 1)(); }
)",
                     1U},
       }) {
    SCOPED_TRACE(source);
    const auto prepared = Prepare(source);
    ASSERT_TRUE(prepared.Succeeded()) << frontend::DiagnosticsText(prepared.diagnostics);
    const auto compiled = Compile(prepared.program, {.exports = {"main"}});
    ASSERT_TRUE(compiled) << frontend::DiagnosticsText(compiled.error());
    std::size_t indirect = 0;
    for (const auto& function : compiled->program.functions) {
      indirect += static_cast<std::size_t>(std::ranges::count(
          function.instructions, Opcode::CallIndirect, &ir::Instruction::opcode));
    }
    EXPECT_EQ(indirect, expected_indirect);
  }
}

TEST(NativeCompilerTest, InlineSignalSnapshotsKeepTheirAllocatingReadBoundary) {
  const auto prepared = Prepare(R"(
struct Point { x: int; y: int; }
class Model { signal point: Point = Point(x: 20, y: 22); }
export func main(): int {
  const model = Model();
  const snapshot = model.point;
  return snapshot.x + snapshot.y;
}
)");
  ASSERT_TRUE(prepared.Succeeded()) << frontend::DiagnosticsText(prepared.diagnostics);
  const auto result = Compile(prepared.program, {.exports = {"main"}, .preserve_ir = true});
  ASSERT_TRUE(result) << frontend::DiagnosticsText(result.error());
  EXPECT_TRUE(result->llvm_ir.contains(runtime::kNativeReadSignalFieldSymbol));
  const auto generated =
      GenerateForTest(prepared.program, "inline_signal_reads", NativeCodePlacement::Linked);
  ASSERT_TRUE(generated) << frontend::DiagnosticsText(generated.error());
  EXPECT_EQ(generated->module->getFunction(std::string(runtime::kNativeTryReadSignalFieldSymbol)),
            nullptr);
}

TEST(NativeCompilerTest, ReactiveListsKeepTheirIndependentLayoutsAndControlledAotCalls) {
  const auto prepared = Prepare(R"(
struct Point { value: int; advance(): void { this.value++; } }
export func main(): int {
  signal points = [Point(value: 39)];
  computed total = points[0].value;
  const erased: dynamic = points;
  Reactive.update(() => { erased[0].advance(); erased.push(Point(value: 2)); });
  const values: int[] = points.map(point => point.value);
  return total + values[1];
}
)");
  ASSERT_TRUE(prepared.Succeeded()) << frontend::DiagnosticsText(prepared.diagnostics);
  const auto result = Compile(prepared.program, {.exports = {"main"}, .preserve_ir = true});
  ASSERT_TRUE(result) << frontend::DiagnosticsText(result.error());
  EXPECT_FALSE(result->object.empty());
  EXPECT_TRUE(result->llvm_ir.contains(runtime::kNativeNewReactiveListSymbol));
  EXPECT_TRUE(std::ranges::any_of(result->program.array_types, [](const auto& type) {
    return type.kind == frontend::TypeDescriptor::Kind::ReactiveList;
  }));
  EXPECT_TRUE(std::ranges::any_of(result->program.layouts.types, [](const auto& type) {
    return type.kind == layout::Type::Kind::ReactiveList;
  }));
}

TEST(NativeCompilerTest, ExceptionRootCleanupGeneratesLinearCodeSize) {
  constexpr std::array<std::size_t, 2> kCallCounts{16, 64};
  std::array<std::size_t, 2> sizes{};
  for (std::size_t sample = 0; sample < kCallCounts.size(); ++sample) {
    std::string source = R"(
class Box { value: int; }
func identity(value: Box): Box { return value; }
export func main(): int { let total = 0; try {
)";
    for (std::size_t call = 0; call < kCallCounts.at(sample); ++call) {
      source += "total += identity(Box(value: 1)).value;";
    }
    source += "} catch (error: Error) { return -1; } return total; }";
    const auto prepared = Prepare(source);
    ASSERT_TRUE(prepared.Succeeded()) << frontend::DiagnosticsText(prepared.diagnostics);
    const auto calls = native::PlanNativeCalls(prepared.program, NativeCodeTier::Baseline);
    const auto fields = native::FindFieldTargets(prepared.program);
    const auto generated = native::Generate(
        prepared.program, calls, fields, "root_cleanup", native::NativeDebugging::Safepoints,
        NativeCodeTier::Baseline, native::EscapeOptimization::Disabled);
    ASSERT_TRUE(generated) << frontend::DiagnosticsText(generated.error());
    for (const auto& function : *generated->module) {
      sizes.at(sample) += function.getInstructionCount();
    }
  }
  // 调用数扩大四倍时，异常根清理不能随失败点数与根槽数的乘积增长。
  ASSERT_GT(sizes.front(), 0U);
  EXPECT_LT(sizes.back(), sizes.front() * 5);
}

TEST(NativeCompilerTest, EmitsAsyncGenericMethodsWithConcreteExceptionLayouts) {
  const auto prepared = Prepare(::vela::compiler::test::kGenericAsyncMethodsSource);
  ASSERT_TRUE(prepared.Succeeded()) << frontend::DiagnosticsText(prepared.diagnostics);
  const auto result = Compile(prepared.program, {.exports = {"main"}});
  ASSERT_TRUE(result) << frontend::DiagnosticsText(result.error());
  EXPECT_FALSE(result->object.empty());
}

TEST(NativeCompilerTest, VerifiesBooleanNegationAndEmptyVoidBodies) {
  const auto prepared = Prepare(R"(
export func empty(): void {}
export func negate(value: bool): bool { return !value; }
)");
  ASSERT_TRUE(prepared.Succeeded());
  const auto result = Compile(prepared.program, {.exports = {"empty", "negate"}});
  ASSERT_TRUE(result.has_value()) << result.error().front().message;
  EXPECT_FALSE(result->object.empty());
  EXPECT_TRUE(result->llvm_ir.empty());
}

TEST(NativeCompilerTest, DenseIntegerSwitchAndMatchUseConstantTableDispatch) {
  const auto prepared = Prepare(R"(
export func choose(value: int): int {
  switch (value) {
    case 0: return 13; case 1: return 37; case 2: return 9; case 3: return 81;
    case 4: return 16; case 5: return 62; case 6: return 11; case 7: return 25;
    default: return 0;
  }
}
export func select(value: int): int {
  return match (value) {
    0 => 13, 1 => 37, 2 => 9, 3 => 81, 4 => 16, 5 => 62, 6 => 11, 7 => 25, _ => 0,
  };
}
)");
  ASSERT_TRUE(prepared.Succeeded());
  const auto result =
      Compile(prepared.program, {.exports = {"choose", "select"}, .preserve_ir = true});
  ASSERT_TRUE(result.has_value()) << result.error().front().message;
  llvm::LLVMContext context;
  const auto module = ParseModule(result->llvm_ir, context);
  ASSERT_NE(module, nullptr);
  for (const auto* name : {"vela_aot_body_0", "vela_aot_body_1"}) {
    const auto* function = module->getFunction(name);
    ASSERT_NE(function, nullptr);
    // 装箱入口共享实参转换，查表优化属于 typed 主体；LLVM 可合并两种语法的常量表。
    EXPECT_TRUE(std::ranges::any_of(llvm::instructions(*function), [](const auto& instruction) {
      const auto* load = llvm::dyn_cast<llvm::LoadInst>(&instruction);
      if (load == nullptr) {
        return false;
      }
      const auto* element = llvm::dyn_cast<llvm::GetElementPtrInst>(load->getPointerOperand());
      if (element == nullptr) {
        return false;
      }
      const auto* table = llvm::dyn_cast<llvm::GlobalVariable>(element->getPointerOperand());
      if (table == nullptr || !table->isConstant() || !table->hasInitializer()) {
        return false;
      }
      const auto* values = llvm::dyn_cast<llvm::ConstantDataArray>(table->getInitializer());
      constexpr unsigned kCaseCount = 8;
      return values != nullptr && values->getNumElements() == kCaseCount;
    }));
  }
}

TEST(NativeCompilerTest, ReferenceLeafFunctionsRegisterRootsOnlyAtFailure) {
  const auto prepared = Prepare(R"(
export func read(values: int[], index: int): int { return values[index]; }
)");
  ASSERT_TRUE(prepared.Succeeded());
  const auto result = Compile(prepared.program, {.exports = {"read"}, .preserve_ir = true});
  ASSERT_TRUE(result.has_value()) << result.error().front().message;
  const auto& text = result->llvm_ir;
  EXPECT_EQ(text.find("@vela_native_v1_frame_storage"), std::string::npos);
  EXPECT_EQ(text.find("@vela_native_v1_frame_release"), std::string::npos);
  EXPECT_NE(text.find("@vela_native_v2_leaf_failure"), std::string::npos);
  EXPECT_EQ(text.find("source.position"), std::string::npos);
}

TEST(NativeCompilerTest, InlineStructFieldWritesRetainBarriersWithoutErasedRoots) {
  const auto prepared = Prepare(R"(
export struct Pair { text: string; value: int; }
export class Holder { pair: Pair; }
export func write(holder: Holder, text: string, value: int): void {
  holder.pair = Pair(text: text, value: value);
}
)");
  ASSERT_TRUE(prepared.Succeeded());
  const auto result = Compile(prepared.program, {
                                                    .optimization = NativeOptimization::None,
                                                    .exports = {"write"},
                                                    .preserve_ir = true,
                                                });
  ASSERT_TRUE(result) << result.error().front().message;
  llvm::LLVMContext context;
  const auto module = ParseModule(result->llvm_ir, context);
  ASSERT_NE(module, nullptr);
  ASSERT_EQ(result->exports.size(), 1U);
  const auto* body =
      module->getFunction("vela_aot_body_" + std::to_string(result->exports.front().function));
  ASSERT_NE(body, nullptr);
  const auto has_call = [&](std::string_view symbol) {
    const auto* target = module->getFunction(symbol);
    return target != nullptr &&
           std::ranges::any_of(llvm::instructions(body), [&](const auto& instruction) {
             const auto* call = llvm::dyn_cast<llvm::CallBase>(&instruction);
             return call != nullptr && call->getCalledFunction() == target;
           });
  };
  EXPECT_FALSE(has_call(runtime::kNativeRootsAttachSymbol));
  EXPECT_FALSE(has_call(runtime::kNativeRootsExitSymbol));
  EXPECT_TRUE(has_call(runtime::kNativeWriteBarrierSymbol));
}

TEST(NativeCompilerTest, CompilesGuardedStructMethodsCalledOnArrayElements) {
  const auto prepared = Prepare(R"(
struct Cell {
  value: int;
  total(bound: int): int {
    let sum = 0;
    for (let i = 0; i < bound; i++) { sum += i; }
    return sum;
  }
}
export func run(bound: int): int {
  const cells = [Cell(value: 1)];
  return cells[0].total(bound);
}
)");
  ASSERT_TRUE(prepared.Succeeded()) << frontend::DiagnosticsText(prepared.diagnostics);
  const auto result = Compile(prepared.program, {.exports = {"run"}});
  ASSERT_TRUE(result) << frontend::DiagnosticsText(result.error());
}

std::vector<const llvm::Value*> EscapedRuntimeResults(const llvm::Function& function) {
  std::vector<const llvm::Value*> escaped;
  for (const auto& instruction : llvm::instructions(function)) {
    const auto* call = llvm::dyn_cast<llvm::CallBase>(&instruction);
    if (call != nullptr && call->isIndirectCall() &&
        call->getType()->isIntegerTy(std::numeric_limits<std::uint8_t>::digits)) {
      const auto* output = call->getArgOperand(call->arg_size() - 1);
      escaped.push_back(llvm::getUnderlyingObject(output));
    }
  }
  return escaped;
}

TEST(NativeCompilerTest, KeepsInlinedScalarResultsOutOfEscapedRuntimeScratch) {
  const auto prepared = Prepare(R"(
external func text(): string;
func mix(value: int): int { return (value ^ 42) & 65535; }
export func run(values: int[]): int {
  const retained = text();
  let result = 0;
  for (let index = 0; index < 64; index++) {
    result ^= mix(values[index]) ^ mix(index);
  }
  return result + retained.length;
}
)");
  ASSERT_TRUE(prepared.Succeeded());
  const auto result = Compile(prepared.program, {.exports = {"run"}, .preserve_ir = true});
  ASSERT_TRUE(result) << result.error().front().message;
  llvm::LLVMContext context;
  const auto module = ParseModule(result->llvm_ir, context);
  ASSERT_NE(module, nullptr);
  std::size_t checked_calls = 0;
  std::size_t loops_seen = 0;
  WithFunctionLoops(*module, [&](llvm::Function& function, const llvm::LoopInfo& loops) {
    const auto escaped = EscapedRuntimeResults(function);
    checked_calls += escaped.size();
    for (const auto* loop : loops.getLoopsInPreorder()) {
      ++loops_seen;
      for (const auto* block : loop->blocks()) {
        for (const auto& instruction : *block) {
          const auto* store = llvm::dyn_cast<llvm::StoreInst>(&instruction);
          if (store != nullptr && store->getValueOperand()->getType()->isIntegerTy(
                                      std::numeric_limits<std::int64_t>::digits + 1)) {
            const auto* owner = llvm::getUnderlyingObject(store->getPointerOperand());
            EXPECT_EQ(std::ranges::find(escaped, owner), escaped.end()) << result->llvm_ir;
          }
        }
      }
    }
  });
  EXPECT_GT(checked_calls, 0U);
  EXPECT_GT(loops_seen, 0U);
}

struct LoopOperations final {
  bool has_array_load = false;
  bool has_overflow_check = false;
  bool has_rotation = false;
  bool observable = false;
};

LoopOperations AnalyzeLoopOperations(const llvm::Loop& loop) {
  LoopOperations operations;
  for (const auto* block : loop.blocks()) {
    for (const auto& instruction : *block) {
      if (const auto* load = llvm::dyn_cast<llvm::LoadInst>(&instruction)) {
        operations.observable |= load->isAtomic();
        operations.has_array_load |=
            load->getType()->isIntegerTy(std::numeric_limits<std::uint64_t>::digits);
      }
      if (const auto* call = llvm::dyn_cast<llvm::CallBase>(&instruction)) {
        const auto* callee = call->getCalledFunction();
        operations.observable |= callee == nullptr || !callee->isIntrinsic();
        if (callee != nullptr) {
          const auto name = callee->getName();
          operations.has_overflow_check |= name.starts_with("llvm.sadd.with.overflow");
          operations.has_rotation |= name.starts_with("llvm.fsh");
        }
      }
    }
  }
  return operations;
}

TEST(NativeCompilerTest, BoundsPureInlinedCallsInArrayLoops) {
  const auto prepared = Prepare(R"(
func step(value: int): int { return value + 1; }
export func run(values: int[]): int {
  const count = values.length;
  let result = 0;
  for (let index = 0; index < count; index++) { result += step(values[index]); }
  return result;
}
)");
  ASSERT_TRUE(prepared.Succeeded());
  const auto result = Compile(prepared.program, {.exports = {"run"}, .preserve_ir = true});
  ASSERT_TRUE(result) << frontend::DiagnosticsText(result.error());
  llvm::LLVMContext context;
  const auto module = ParseModule(result->llvm_ir, context);
  ASSERT_NE(module, nullptr);
  std::size_t bounded_loops = 0;
  WithFunctionLoops(*module, [&](llvm::Function&, const llvm::LoopInfo& loops) {
    for (const auto* loop : loops.getLoopsInPreorder()) {
      if (!loop->getSubLoops().empty()) {
        continue;
      }
      const auto operations = AnalyzeLoopOperations(*loop);
      if (operations.has_array_load && operations.has_overflow_check && !operations.observable) {
        ++bounded_loops;
      }
    }
  });
  EXPECT_GT(bounded_loops, 0U) << result->llvm_ir;
}

TEST(NativeCompilerTest, ReadsOneAtomicRequestBytePerSafepoint) {
  const auto prepared = Prepare(R"(
export func scan(values: int[], stop: int): int {
  let index = 0;
  while (values[index] < stop) { index++; }
  return index;
}
)");
  ASSERT_TRUE(prepared.Succeeded()) << frontend::DiagnosticsText(prepared.diagnostics);
  const auto result =
      Compile(prepared.program,
              {.optimization = NativeOptimization::None, .exports = {"scan"}, .preserve_ir = true});
  ASSERT_TRUE(result) << frontend::DiagnosticsText(result.error());
  llvm::LLVMContext context;
  const auto module = ParseModule(result->llvm_ir, context);
  ASSERT_NE(module, nullptr);
  const auto& entry = result->exports.front();
  const auto* function = module->getFunction("vela_aot_body_" + std::to_string(entry.function));
  ASSERT_NE(function, nullptr);
  const auto loads =
      std::ranges::count_if(llvm::instructions(*function), [](const auto& instruction) {
        const auto* load = llvm::dyn_cast<llvm::LoadInst>(&instruction);
        return load != nullptr && load->isAtomic() &&
               load->getMetadata(native::kNativePollRequestMetadata) != nullptr;
      });
  const auto polls = std::ranges::count_if(*function, [](const auto& block) {
    return block.getTerminator()->getMetadata(native::kNativeBoundedPollMetadata) != nullptr;
  });
  EXPECT_GT(polls, 0);
  EXPECT_EQ(loads, polls);
}

TEST(NativeCompilerTest, ChunksArrayScansInBothDirections) {
  const auto prepared = Prepare(R"(
export func left(values: int[], index: int, pivot: int): int {
  while (values[index] < pivot) { index++; }
  return index;
}
export func right(values: int[], index: int, pivot: int): int {
  while (values[index] > pivot) { index--; }
  return index;
}
)");
  ASSERT_TRUE(prepared.Succeeded()) << frontend::DiagnosticsText(prepared.diagnostics);
  const auto result =
      Compile(prepared.program, {.exports = {"left", "right"}, .preserve_ir = true});
  ASSERT_TRUE(result) << frontend::DiagnosticsText(result.error());
  llvm::LLVMContext context;
  const auto module = ParseModule(result->llvm_ir, context);
  ASSERT_NE(module, nullptr);
  for (const auto& entry : result->exports) {
    SCOPED_TRACE(entry.name);
    auto* body = module->getFunction("vela_aot_body_" + std::to_string(entry.function));
    ASSERT_NE(body, nullptr);
    WithFunctionLoops(*body, [&](const auto&, const auto& loops) {
      const auto candidates = loops.getLoopsInPreorder();
      EXPECT_TRUE(std::ranges::any_of(candidates, [](const auto* loop) {
        const auto operations = AnalyzeLoopOperations(*loop);
        return loop->getSubLoops().empty() && operations.has_array_load && !operations.observable;
      }));
    });
  }
}

TEST(NativeCompilerTest, BoundsIndexAdditionBeforeTheArrayValidationLoop) {
  const auto prepared = Prepare(R"(
export class Row { base: int; values: int[]; }
export func firstMismatch(row: Row): int {
  const values = row.values;
  for (let index = 0; index < values.length; index++) {
    if (values[index] != row.base + index) { return index; }
  }
  return -1;
}
)");
  ASSERT_TRUE(prepared.Succeeded()) << frontend::DiagnosticsText(prepared.diagnostics);
  const auto result =
      Compile(prepared.program, {.exports = {"firstMismatch"}, .preserve_ir = true});
  ASSERT_TRUE(result) << frontend::DiagnosticsText(result.error());
  llvm::LLVMContext context;
  const auto module = ParseModule(result->llvm_ir, context);
  ASSERT_NE(module, nullptr);
  const auto name = "vela_aot_body_" + std::to_string(result->exports.front().function);
  auto* body = module->getFunction(name);
  ASSERT_NE(body, nullptr);
  EXPECT_TRUE(std::ranges::any_of(llvm::instructions(*body), [](const auto& instruction) {
    const auto* intrinsic = llvm::dyn_cast<llvm::IntrinsicInst>(&instruction);
    return intrinsic != nullptr &&
           intrinsic->getIntrinsicID() == llvm::Intrinsic::sadd_with_overflow &&
           !intrinsic->use_empty();
  }));
  WithFunctionLoops(*body, [&](const auto&, const auto& loops) {
    const auto candidates = loops.getLoopsInPreorder();
    EXPECT_TRUE(std::ranges::any_of(candidates, [](const auto* loop) {
      const auto operations = AnalyzeLoopOperations(*loop);
      const auto reads_element = std::ranges::any_of(loop->blocks(), [](const auto* block) {
        return std::ranges::any_of(*block, [](const auto& instruction) {
          return llvm::isa<llvm::LoadInst>(instruction) &&
                 native::HasStorageTag(instruction, native::MemoryRegion::Elements);
        });
      });
      return loop->getSubLoops().empty() && reads_element && !operations.observable &&
             !operations.has_overflow_check;
    }));
  });
}

TEST(NativeCompilerTest, UsesWordRotationsForProvenLoopValues) {
  const auto prepared = Prepare(R"(
func rotate(value: int, bits: int): int {
  return ((value >>> bits) | (value << (32 - bits))) & 4294967295;
}
export func iterate(seed: int, count: int): int {
  let value = seed & 4294967295;
  for (let i = 0; i < count; i++) {
    value = (rotate(value, 7) + 42) & 4294967295;
  }
  return value;
}
)");
  ASSERT_TRUE(prepared.Succeeded());
  const auto result = Compile(prepared.program, {.exports = {"iterate"}, .preserve_ir = true});
  ASSERT_TRUE(result) << result.error().front().message;
  EXPECT_TRUE(result->llvm_ir.contains("@llvm.fshr.i32") ||
              result->llvm_ir.contains("@llvm.fshl.i32"))
      << result->llvm_ir;
}

TEST(NativeCompilerTest, VersionsLazyGlobalGuardsBeforeBoundingInlinedScalarCalls) {
  const auto prepared = Prepare(R"(
const terms = [3, 5, 7, 11];
func rotate(value: int): int { return ((value >>> 7) | (value << 25)) & 4294967295; }
export func calculate(seed: int): int {
  let value = seed & 4294967295;
  for (let block = 0; block < 3; block++) {
    for (let index = 0; index < 64; index++) {
      value = (rotate(value) + terms[index & 3]) & 4294967295;
    }
  }
  return value;
}
)");
  ASSERT_TRUE(prepared.Succeeded()) << frontend::DiagnosticsText(prepared.diagnostics);
  const auto result = Compile(prepared.program, {.exports = {"calculate"}, .preserve_ir = true});
  ASSERT_TRUE(result) << frontend::DiagnosticsText(result.error());
  llvm::LLVMContext context;
  const auto module = ParseModule(result->llvm_ir, context);
  ASSERT_NE(module, nullptr);
  std::size_t clean_loops = 0;
  WithFunctionLoops(*module, [&](llvm::Function&, const llvm::LoopInfo& loops) {
    for (const auto* loop : loops.getLoopsInPreorder()) {
      const auto operations = AnalyzeLoopOperations(*loop);
      clean_loops += static_cast<std::size_t>(operations.has_rotation && !operations.observable);
    }
  });
  EXPECT_GT(clean_loops, 0U) << result->llvm_ir;
}

TEST(NativeCompilerTest, VectorizesIndependentObjectFieldUpdates) {
  const auto prepared = Prepare(R"(
export class Particle { x: double; y: double; z: double; vx: double; vy: double; vz: double; }
export func update(points: Particle[]): void {
  for (const point in points) {
    point.x += point.vx;
    point.y += point.vy;
    point.z += point.vz;
  }
}
)");
  ASSERT_TRUE(prepared.Succeeded());
  const auto result = Compile(prepared.program, {.exports = {"update"}, .preserve_ir = true});
  ASSERT_TRUE(result) << result.error().front().message;
  EXPECT_TRUE(result->llvm_ir.contains("fadd <2 x double>")) << result->llvm_ir;
}

struct LoopHostCalls {
  std::vector<const llvm::CallBase*> direct;
  std::vector<const llvm::StoreInst*> frame_stores;
  bool has_checked = false;
};

constexpr std::string_view kHostCallLoop = R"(
external func step(value: int): int;
export func calculate(count: int): int {
  let result = 0;
  for (let index = 0; index < count; index++) { result = step(result); }
  return result;
}
)";

TEST(NativeCompilerTest, ExecutionFrameAndDepthStoresShareAliasMetadataAcrossHostCalls) {
  const auto prepared = Prepare(kHostCallLoop);
  ASSERT_TRUE(prepared.Succeeded()) << frontend::DiagnosticsText(prepared.diagnostics);
  const auto generated = GenerateForTest(prepared.program, "frames", NativeCodePlacement::Linked);
  ASSERT_TRUE(generated) << frontend::DiagnosticsText(generated.error());
  const auto& module = *generated->module;
  std::size_t frame_stores = 0;
  std::size_t depth_stores = 0;
  for (const auto& function : module) {
    if (function.isDeclaration() || function.arg_empty()) {
      continue;
    }
    for (const auto& instruction : llvm::instructions(function)) {
      const auto* store = llvm::dyn_cast<llvm::StoreInst>(&instruction);
      if (store == nullptr) {
        continue;
      }
      std::int64_t offset = 0;
      const auto* base = llvm::GetPointerBaseWithConstantOffset(store->getPointerOperand(), offset,
                                                                module.getDataLayout());
      if (base != function.getArg(0)) {
        continue;
      }
      using runtime::NativeMemoryLayout;
      if (std::cmp_equal(offset, NativeMemoryLayout::kExecutionFrame)) {
        ++frame_stores;
      } else if (std::cmp_equal(offset, NativeMemoryLayout::kExecutionDepth)) {
        ++depth_stores;
      } else {
        continue;
      }
      EXPECT_NE(store->getMetadata(llvm::LLVMContext::MD_tbaa), nullptr)
          << function.getName().str();
    }
  }
  EXPECT_GE(frame_stores, 4U);
  EXPECT_EQ(frame_stores, depth_stores);
}

LoopHostCalls CollectHostCalls(const llvm::Loop& loop) {
  LoopHostCalls calls;
  for (const auto* block : loop.blocks()) {
    for (const auto& instruction : *block) {
      const auto* call = llvm::dyn_cast<llvm::CallBase>(&instruction);
      if (call != nullptr && call->isIndirectCall()) {
        if (call->getType()->isIntegerTy(std::numeric_limits<std::int64_t>::digits + 1)) {
          calls.direct.push_back(call);
        } else {
          calls.has_checked = true;
        }
      }
      const auto* store = llvm::dyn_cast<llvm::StoreInst>(&instruction);
      if (store != nullptr && llvm::getUnderlyingObject(store->getPointerOperand())
                                  ->getName()
                                  .starts_with("import.frame")) {
        calls.frame_stores.push_back(store);
      }
    }
  }
  return calls;
}

TEST(NativeCompilerTest, SelectsDirectOrCheckedHostAbiOutsideTheLoop) {
  const auto prepared = Prepare(kHostCallLoop);
  ASSERT_TRUE(prepared.Succeeded());
  const auto result = Compile(prepared.program, {.exports = {"calculate"}, .preserve_ir = true});
  ASSERT_TRUE(result.has_value()) << result.error().front().message;
  llvm::LLVMContext context;
  const auto module = ParseModule(result->llvm_ir, context);
  ASSERT_NE(module, nullptr);
  std::size_t direct_loops = 0;
  WithFunctionLoops(*module, [&](llvm::Function&, const llvm::LoopInfo& loops) {
    for (const auto* loop : loops.getLoopsInPreorder()) {
      const auto calls = CollectHostCalls(*loop);
      if (calls.direct.empty()) {
        continue;
      }
      ++direct_loops;
      EXPECT_FALSE(calls.has_checked) << result->llvm_ir;
      for (const auto* call : calls.direct) {
        const auto argument_count = call->arg_size();
        EXPECT_TRUE(argument_count == 1U || argument_count == 2U);
        for (const auto* user : call->users()) {
          if (const auto* store = llvm::dyn_cast<llvm::StoreInst>(user)) {
            EXPECT_FALSE(loop->contains(store->getParent())) << result->llvm_ir;
          }
        }
      }
      for (const auto* store : calls.frame_stores) {
        // 循环内只重置函数与指令位置；优化器可将相邻的整数常量写入合成向量。
        const auto* value = store->getValueOperand();
        EXPECT_TRUE(llvm::isa<llvm::Constant>(value)) << result->llvm_ir;
        EXPECT_TRUE(value->getType()->isIntOrIntVectorTy()) << result->llvm_ir;
      }
      const auto frame_store_count = calls.frame_stores.size();
      EXPECT_GE(frame_store_count, 1U) << result->llvm_ir;
      // 展开后每个静态调用仍保留自己的逻辑位置；约束每次调用的写入，避免依赖展开倍数。
      EXPECT_LE(frame_store_count, calls.direct.size() * 2U) << result->llvm_ir;
    }
  });
  EXPECT_GT(direct_loops, 0U) << result->llvm_ir;
}

TEST(NativeCompilerTest, BorrowsStringConstantsDirectlyInsideHostCallLoops) {
  const auto prepared = Prepare(R"(
external func length(text: string): int;
export func calculate(count: int): int {
  let result = 0;
  for (let index = 0; index < count; index++) { result += length('borrowed'); }
  return result;
}
)");
  ASSERT_TRUE(prepared.Succeeded());
  const auto result = Compile(prepared.program, {.exports = {"calculate"}, .preserve_ir = true});
  ASSERT_TRUE(result.has_value()) << result.error().front().message;
  llvm::LLVMContext context;
  const auto module = ParseModule(result->llvm_ir, context);
  ASSERT_NE(module, nullptr);
  std::size_t direct_loops = 0;
  WithFunctionLoops(*module, [&](llvm::Function&, const llvm::LoopInfo& loops) {
    for (const auto* loop : loops.getLoopsInPreorder()) {
      const auto calls = CollectHostCalls(*loop);
      if (calls.direct.empty()) {
        continue;
      }
      ++direct_loops;
      EXPECT_FALSE(calls.has_checked);
      for (const auto* call : calls.direct) {
        ASSERT_EQ(call->arg_size(), 2U);
        const auto* argument = llvm::dyn_cast<llvm::Instruction>(call->getArgOperand(1));
        ASSERT_NE(argument, nullptr);
        EXPECT_FALSE(loop->contains(argument->getParent())) << result->llvm_ir;
      }
    }
  });
  EXPECT_GT(direct_loops, 0U) << result->llvm_ir;
}

TEST(NativeCompilerTest, ArrayClearUsesLogicalLengthWithoutCallingTheRuntime) {
  const auto prepared = Prepare(R"(
export func clear(values: string?[]): int {
  const capacity = values.capacity;
  values.clear();
  return values.length + capacity;
}
)");
  ASSERT_TRUE(prepared.Succeeded());
  for (const auto optimization : {NativeOptimization::None, NativeOptimization::Release}) {
    const auto result =
        Compile(prepared.program,
                {.optimization = optimization, .exports = {"clear"}, .preserve_ir = true});
    ASSERT_TRUE(result.has_value()) << result.error().front().message;
    EXPECT_EQ(result->llvm_ir.find("@vela_native_v1_builtin"), std::string::npos);
    EXPECT_NE(result->llvm_ir.find("store i32 0"), std::string::npos);
  }
}

TEST(NativeCompilerTest, ArraySliceUsesTypedArgumentsAndKeepsItsAllocationBoundary) {
  const auto prepared = Prepare(R"(
export func copy(values: string?[], first: int, last: int): string?[] {
  return values.slice(first, last);
}
)");
  ASSERT_TRUE(prepared.Succeeded());
  const auto result =
      Compile(prepared.program,
              {.optimization = NativeOptimization::None, .exports = {"copy"}, .preserve_ir = true});
  ASSERT_TRUE(result.has_value()) << result.error().front().message;
  EXPECT_EQ(result->llvm_ir.find("@vela_native_v1_builtin"), std::string::npos);
  EXPECT_NE(result->llvm_ir.find("@vela_native_v1_slice_array"), std::string::npos);
  EXPECT_NE(result->llvm_ir.find("noalias"), std::string::npos);
}

TEST(NativeCompilerTest, IntegerSubtractionSortUsesTypedRangeAndOrderingCalls) {
  const auto prepared = ir::test::PrepareWithOptions(
      R"(
export func order(values: int[]): int[] {
  return values.sort((left, right) => left - right);
}
)",
      {.array_reductions = ir::ArrayReductionOptimization::Enabled});
  ASSERT_TRUE(prepared.Succeeded()) << frontend::DiagnosticsText(prepared.diagnostics);
  const auto generated = GenerateForTest(prepared.program, "sort", NativeCodePlacement::Linked);
  ASSERT_TRUE(generated) << frontend::DiagnosticsText(generated.error());
  const auto* helper = generated->module->getFunction(runtime::kNativeIntegerArrayOrderSymbol);
  ASSERT_NE(helper, nullptr);
  for (const auto operation :
       {Builtin::ArrayIntegerDifferencesFit, Builtin::ArraySortIntAscending}) {
    EXPECT_TRUE(std::ranges::any_of(helper->users(), [operation](const auto* user) {
      const auto* call = llvm::dyn_cast<llvm::CallBase>(user);
      if (call == nullptr) {
        return false;
      }
      const auto* code = llvm::dyn_cast<llvm::ConstantInt>(call->getArgOperand(1));
      return code != nullptr && code->equalsInt(static_cast<std::uint32_t>(operation));
    }));
  }
}

TEST(NativeCompilerTest, IntegerBatchesUseFrameArgumentsAndKeepNullableArraysTagged) {
  const auto prepared = Prepare(R"(
export func batch(values: int[], value: int): int[] {
  values.push(value, 1);
  values.unshift(value);
  return values.splice(0, 1, value, 2, 3);
}
export func tagged(values: int?[]): int { return values.push(null, 1); }
)");
  ASSERT_TRUE(prepared.Succeeded()) << frontend::DiagnosticsText(prepared.diagnostics);
  const auto generated = GenerateForTest(prepared.program, "batch", NativeCodePlacement::Linked);
  ASSERT_TRUE(generated) << frontend::DiagnosticsText(generated.error());
  const auto& module = *generated->module;
  const auto& functions = prepared.program.functions;
  const auto* batch = module.getFunction(runtime::kNativeIntegerArrayBatchSymbol);
  const auto* allocate = module.getFunction(runtime::kNativeNewArraySymbol);
  ASSERT_NE(batch, nullptr);
  ASSERT_NE(allocate, nullptr);
  for (const std::string_view name : {"batch", "tagged"}) {
    const auto found = std::ranges::find(functions, name, &ir::Function::name);
    ASSERT_NE(found, functions.end());
    const auto* body =
        module.getFunction("batch_body_" + std::to_string(found - functions.begin()));
    ASSERT_NE(body, nullptr);
    const auto [batches, allocations] = CountDirectCalls(*body, std::array{batch, allocate});
    EXPECT_EQ(batches, name == "batch" ? 3U : 0U);
    EXPECT_EQ(allocations, name == "batch" ? 0U : 1U);
  }
}

TEST(NativeCompilerTest, CollectionIdentityUsesPointerComparisonsWithoutRuntimeCalls) {
  const auto prepared = Prepare(R"(
export func map(left: Map<int, int>, right: Map<int, int>): bool { return left == right; }
export func set(left: Set<int>, right: Set<int>): bool { return left != right; }
export func optionalMap(left: Map<int, int>?, right: Map<int, int>?): bool {
  return left == right;
}
export func optionalSet(left: Set<int>?, right: Set<int>?): bool { return left != right; }
)");
  ASSERT_TRUE(prepared.Succeeded());
  for (const auto optimization : {NativeOptimization::None, NativeOptimization::Release}) {
    const auto result =
        Compile(prepared.program, {
                                      .optimization = optimization,
                                      .exports = {"map", "set", "optionalMap", "optionalSet"},
                                      .preserve_ir = true,
                                  });
    ASSERT_TRUE(result.has_value()) << result.error().front().message;
    EXPECT_EQ(result->llvm_ir.find("@vela_native_v1_equal"), std::string::npos);
    EXPECT_NE(result->llvm_ir.find("icmp eq ptr"), std::string::npos);
    EXPECT_NE(result->llvm_ir.find("icmp ne ptr"), std::string::npos);
  }
}

TEST(NativeCompilerTest, NullComparisonsUsePresenceForReferencesScalarsAndDynamicValues) {
  const auto prepared = Prepare(R"(
export class Box { value: int = 0; }
export func object(value: Box?): bool { return value == null; }
export func text(value: string?): bool { return null == value; }
export func integer(value: int?): bool { return value != null; }
export func erased(value: dynamic): bool { return value == null; }
)");
  ASSERT_TRUE(prepared.Succeeded());
  const auto result = Compile(
      prepared.program, {.exports = {"object", "text", "integer", "erased"}, .preserve_ir = true});
  ASSERT_TRUE(result.has_value()) << result.error().front().message;
  EXPECT_EQ(result->llvm_ir.find("@vela_native_v1_equal"), std::string::npos);
}

TEST(NativeCompilerTest, KnownLocalClosuresCallTheirTypedBodiesDirectlyInsideSort) {
  const auto prepared = Prepare(R"(
export func order(values: int[], direction: int): void {
  values.sort((left, right): int => left > right ? direction : (left < right ? -direction : 0));
}
)");
  ASSERT_TRUE(prepared.Succeeded());
  const auto result = Compile(prepared.program, {.exports = {"order"}, .preserve_ir = true});
  ASSERT_TRUE(result.has_value()) << result.error().front().message;
  EXPECT_EQ(result->llvm_ir.find("@vela_native_v1_call_indirect"), std::string::npos);
  bool direct_comparator = false;
  for (const auto& function : result->program.functions) {
    for (const auto& instruction : function.instructions) {
      if (instruction.opcode == Opcode::Call) {
        const auto& target = result->program.functions.at(instruction.index);
        direct_comparator = direct_comparator || target.parameter_count == 3;
      }
    }
  }
  EXPECT_TRUE(direct_comparator);
}

TEST(NativeCompilerTest, NumericConversionsUseTypedInstructionsWithoutRuntimeDispatch) {
  const auto prepared = Prepare(R"(
export func widen(value: int): double { return value.toDouble(); }
export func truncate(value: double): int { return value.toInt(); }
export func integer(value: int): int { return value.toInt(); }
export func decimal(value: double): double { return value.toDouble(); }
export func sum(values: double[]): double {
  let sum = 0.0;
  for (let index = 0; index < 500; index++) { sum += values[index] / (index + 1).toDouble(); }
  return sum;
}
)");
  ASSERT_TRUE(prepared.Succeeded());
  const auto result =
      Compile(prepared.program,
              {.exports = {"widen", "truncate", "integer", "decimal", "sum"}, .preserve_ir = true});
  ASSERT_TRUE(result.has_value()) << result.error().front().message;
  const auto& text = result->llvm_ir;
  EXPECT_EQ(text.find("@vela_native_v1_builtin"), std::string::npos);
  EXPECT_EQ(text.find("@llvm.sadd.with.overflow"), std::string::npos);
  EXPECT_NE(text.find("sitofp i64"), std::string::npos);
  EXPECT_NE(text.find("fptosi double"), std::string::npos);
  EXPECT_EQ(text.find("@llvm.trunc"), std::string::npos);
  EXPECT_NE(text.find("@vela_native_v2_leaf_failure"), std::string::npos);
  llvm::LLVMContext context;
  const auto module = ParseModule(text, context);
  ASSERT_NE(module, nullptr);
  // 数值转换仍为 typed 指令；普通循环新增控制慢路径，可登记根和处理宿主请求。
  EXPECT_GT(native::test::CountLoopsCalling(*module, runtime::kNativeSafepointSymbol), 0U);
}

TEST(NativeCompilerTest, PrunesVirtualOverridesAfterCallsBecomeDirect) {
  const auto prepared = Prepare(R"(
class Base { read(): int { return 42; } }
class Child extends Base { override read(): int { return 0; } }
export func main(): int {
  const unused = Child();
  return Base().read();
}
)");
  ASSERT_TRUE(prepared.Succeeded());
  const auto result = Compile(prepared.program, {.exports = {"main"}});
  ASSERT_TRUE(result) << frontend::DiagnosticsText(result.error());
  const auto& functions = result->program.functions;
  EXPECT_FALSE(std::ranges::any_of(
      functions, [](const auto& function) { return function.name == "Child.read"; }));
  EXPECT_TRUE(std::ranges::any_of(
      functions, [](const auto& function) { return function.name == "Base.read"; }));
}

TEST(NativeCompilerTest, StringByteOperationsUseTypedEntriesAndLiteralLengths) {
  const auto prepared = Prepare(R"(
export func boundary(text: string, index: int): bool { return text.isCodePointBoundary(index); }
export func offset(text: string, index: int): int? { return text.byteOffsetAt(index); }
export func slice(text: string, start: int, end: int): string { return text.sliceBytes(start, end); }
export func trim(text: string): string { return text.trim(); }
export func lengths(): int { const text = 'A中😀\0'; return text.byteLength; }
)");
  ASSERT_TRUE(prepared.Succeeded()) << frontend::DiagnosticsText(prepared.diagnostics);
  const auto result =
      Compile(prepared.program, {
                                    .optimization = NativeOptimization::None,
                                    .exports = {"boundary", "offset", "slice", "trim", "lengths"},
                                    .preserve_ir = true,
                                });
  ASSERT_TRUE(result) << frontend::DiagnosticsText(result.error());
  const auto& text = result->llvm_ir;
  EXPECT_EQ(text.find("@vela_native_v1_builtin"), std::string::npos);
  EXPECT_NE(text.find("@vela_native_v1_string_byte_offset"), std::string::npos);
  EXPECT_NE(text.find("@vela_native_v1_string_slice_bytes"), std::string::npos);
  EXPECT_NE(text.find("@vela_native_v1_string_trim"), std::string::npos);
  llvm::LLVMContext context;
  const auto module = ParseModule(text, context);
  ASSERT_NE(module, nullptr);
  const auto length = std::ranges::find(result->program.functions, "lengths", &ir::Function::name);
  ASSERT_NE(length, result->program.functions.end());
  const auto index = static_cast<std::size_t>(length - result->program.functions.begin());
  const auto* body = module->getFunction("vela_aot_body_" + std::to_string(index));
  ASSERT_NE(body, nullptr);
  EXPECT_TRUE(std::ranges::any_of(llvm::instructions(body), [](const auto& instruction) {
    const auto* store = llvm::dyn_cast<llvm::StoreInst>(&instruction);
    const auto* value =
        store == nullptr ? nullptr : llvm::dyn_cast<llvm::ConstantInt>(store->getValueOperand());
    return value != nullptr && value->getBitWidth() == 64 && value->equalsInt(9);
  }));
}

TEST(NativeCompilerTest, StringCodePointQueriesUseTypedArgumentsAndResults) {
  const auto prepared = Prepare(R"(
export func slice(text: string, start: int, end: int): string { return text.slice(start, end); }
export func find(text: string, part: string): int { return text.indexOf(part); }
)");
  ASSERT_TRUE(prepared.Succeeded()) << frontend::DiagnosticsText(prepared.diagnostics);
  const auto result =
      Compile(prepared.program, {.exports = {"slice", "find"}, .preserve_ir = true});
  ASSERT_TRUE(result) << frontend::DiagnosticsText(result.error());
  EXPECT_NE(result->llvm_ir.find(runtime::kNativeStringSliceSymbol), std::string::npos);
  EXPECT_NE(result->llvm_ir.find(runtime::kNativeStringIndexOfSymbol), std::string::npos);
  EXPECT_EQ(result->llvm_ir.find(runtime::kNativeBuiltinSymbol), std::string::npos);
}

TEST(NativeCompilerTest, ShortUtf8LiteralAppendsUseAnInPlaceCopyWithGrowthOnDemand) {
  const auto prepared = Prepare(R"(
export func appendLiteral(output: String): void { output.append('中\0😀'); }
export func appendDynamic(output: String, text: string): void { output.append(text); }
)");
  ASSERT_TRUE(prepared.Succeeded()) << frontend::DiagnosticsText(prepared.diagnostics);
  const auto result = Compile(prepared.program, {
                                                    .optimization = NativeOptimization::None,
                                                    .exports = {"appendLiteral", "appendDynamic"},
                                                    .preserve_ir = true,
                                                });
  ASSERT_TRUE(result) << frontend::DiagnosticsText(result.error());
  llvm::LLVMContext context;
  const auto module = ParseModule(result->llvm_ir, context);
  ASSERT_NE(module, nullptr);
  const auto* builtin = module->getFunction(runtime::kNativeBuiltinSymbol);
  ASSERT_NE(builtin, nullptr);
  for (const auto& entry : result->exports) {
    SCOPED_TRACE(entry.name);
    const auto* body = module->getFunction("vela_aot_body_" + std::to_string(entry.function));
    ASSERT_NE(body, nullptr);
    bool inline_copy = false;
    bool calls_builtin = false;
    for (const auto& item : llvm::instructions(body)) {
      if (const auto* copy = llvm::dyn_cast<llvm::MemCpyInst>(&item)) {
        const auto* count = llvm::dyn_cast<llvm::ConstantInt>(copy->getLength());
        inline_copy |= count != nullptr && count->equalsInt(sizeof(u8"中\0😀") - 1) &&
                       native::HasStorageTag(item, native::MemoryRegion::Elements);
      } else {
        calls_builtin |= DirectCallee(item) == builtin;
      }
    }
    EXPECT_EQ(inline_copy, entry.name == "appendLiteral");
    EXPECT_TRUE(calls_builtin);
  }
}

TEST(NativeCompilerTest, LiteralAsciiCodePointsCarryTheirRangeAndKeepUnicodeDispatch) {
  const auto prepared = Prepare(R"(
export func ascii(index: int): int {
  const output = String();
  output.append('A\0Z'[index]);
  return output.toString().length;
}
export func unicode(index: int): int {
  const output = String();
  output.append('A中😀'[index]);
  return output.toString().length;
}
)");
  ASSERT_TRUE(prepared.Succeeded()) << frontend::DiagnosticsText(prepared.diagnostics);
  const auto result = Compile(prepared.program, {
                                                    .optimization = NativeOptimization::None,
                                                    .exports = {"ascii", "unicode"},
                                                    .preserve_ir = true,
                                                });
  ASSERT_TRUE(result) << frontend::DiagnosticsText(result.error());
  llvm::LLVMContext context;
  const auto module = ParseModule(result->llvm_ir, context);
  ASSERT_NE(module, nullptr);
  for (const auto& entry : result->exports) {
    const auto* body = module->getFunction("vela_aot_body_" + std::to_string(entry.function));
    ASSERT_NE(body, nullptr);
    const auto is_unicode = entry.name == "unicode";
    EXPECT_EQ(std::ranges::any_of(*body,
                                  [](const auto& block) {
                                    return block.getName().starts_with("string.index.unicode");
                                  }),
              is_unicode);
    const auto has_ascii_range =
        std::ranges::any_of(llvm::instructions(body), [](const auto& item) {
          const auto* load = llvm::dyn_cast<llvm::LoadInst>(&item);
          return load != nullptr && load->getType()->isIntegerTy(CHAR_BIT) &&
                 load->getMetadata(llvm::LLVMContext::MD_range) != nullptr;
        });
    EXPECT_EQ(has_ascii_range, !is_unicode);
  }
}

TEST(NativeCompilerTest, NumericParsingUsesTheSharedParserWithoutGenericBuiltinDispatch) {
  const auto prepared = Prepare(R"(
export func integer(text: string, radix: int?): int { return int.parse(text, radix: radix); }
export func tryInteger(text: string): int? { return int.tryParse(text); }
export func decimal(text: string): double { return double.parse(text); }
export func tryDecimal(text: string): double? { return double.tryParse(text); }
)");
  ASSERT_TRUE(prepared.Succeeded()) << frontend::DiagnosticsText(prepared.diagnostics);
  const auto result =
      Compile(prepared.program,
              {.exports = {"integer", "tryInteger", "decimal", "tryDecimal"}, .preserve_ir = true});
  ASSERT_TRUE(result.has_value()) << frontend::DiagnosticsText(result.error());
  const auto& text = result->llvm_ir;
  EXPECT_EQ(text.find("@vela_native_v1_builtin"), std::string::npos);
  EXPECT_NE(text.find("@vela_native_v1_numeric_parse"), std::string::npos);
}

TEST(NativeCompilerTest, ReadsReadyGlobalsDirectlyAndInitializesOnlyOnTheOtherBranch) {
  const auto prepared = Prepare(R"(
let count = 42;
export func read(): int { return count; }
)");
  ASSERT_TRUE(prepared.Succeeded());
  const auto result =
      Compile(prepared.program,
              {.optimization = NativeOptimization::None, .exports = {"read"}, .preserve_ir = true});
  ASSERT_TRUE(result.has_value()) << result.error().front().message;
  llvm::LLVMContext context;
  const auto module = ParseModule(result->llvm_ir, context);
  ASSERT_NE(module, nullptr);
  ASSERT_EQ(result->exports.size(), 1U);
  const auto* body =
      module->getFunction("vela_aot_body_" + std::to_string(result->exports.front().function));
  ASSERT_NE(body, nullptr);
  std::size_t ready_blocks = 0;
  std::size_t initializer_calls = 0;
  for (const auto& block : *body) {
    if (block.getName() == "global.ready") {
      ++ready_blocks;
      for (const auto& instruction : block) {
        EXPECT_FALSE(llvm::isa<llvm::CallBase>(instruction));
      }
    }
    for (const auto& instruction : block) {
      const auto* call = llvm::dyn_cast<llvm::CallBase>(&instruction);
      if (call == nullptr) {
        continue;
      }
      const auto* callee = call->getCalledFunction();
      if (callee != nullptr && callee->getName() == "vela_native_v2_initialize_global") {
        ++initializer_calls;
        EXPECT_EQ(block.getName(), "global.initialize");
      }
    }
  }
  EXPECT_EQ(ready_blocks, 1U);
  EXPECT_EQ(initializer_calls, 1U);
}

TEST(NativeCompilerTest, KeepsDynamicIntegerReductionsInterruptible) {
  const auto sources = std::to_array<std::string_view>({
      "let sum = initial; for (let index = 0; index < bound; index++) { sum += index; }",
      "let sum = initial; for (let index = 0; index > bound; index--) { sum += index; }",
      "let sum = initial; for (let index = 0; index < bound; index++) { sum -= index; }",
      "let sum = initial; for (let index = 0; index < bound; index++) { sum += term; }",
      "let sum = initial; for (let index = 0; index < bound; index++) { sum -= term; }",
      "let sum = initial; for (let index = start; index < bound; index++) { sum += term; }",
      "let sum = initial; for (let index = start; index < 0; index++) { sum += index; }",
      "let sum = initial; for (let index = start; index > 0; index--) { sum += index; }",
      "let sum = initial; for (let index = 0; bound > index; index++) { sum += index; }",
      "let sum = initial; for (let index = start; index < bound; index++) { sum += index; }",
      "let sum = initial; for (let index = start; index > bound; index--) { sum += index; }",
      "let sum = initial; for (let index = start; index < bound; index++) { sum -= index; }",
      "let sum = initial; for (let index = start; index > bound; index--) { sum -= index; }",
  });
  for (const auto source : sources) {
    SCOPED_TRACE(source);
    const auto prepared =
        Prepare("export func sum(bound: int, initial: int, term: int, start: int): int { " +
                std::string(source) + " return sum; }");
    ASSERT_TRUE(prepared.Succeeded());
    const auto result = Compile(prepared.program, {.exports = {"sum"}, .preserve_ir = true});
    ASSERT_TRUE(result.has_value()) << result.error().front().message;
    llvm::LLVMContext context;
    const auto module = ParseModule(result->llvm_ir, context);
    ASSERT_NE(module, nullptr);
    EXPECT_GT(native::test::CountLoopsCalling(*module, runtime::kNativeSafepointSymbol), 0U);
  }
}

TEST(NativeCompilerTest, VectorizesBoundedClosedGlobalArrayReductionsAfterInlining) {
  const auto prepared = Prepare(R"(
let values: int[] = [];
export func prepare(count: int, seed: int): void {
  values.clear();
  values.reserve(count);
  for (let index = 0; index < count; index++) { values.push((seed ^ index) & 1023); }
}
func increment(value: int): int { return value + 1; }
export func sum(): int {
  const data = values;
  const count = data.length;
  let total = 0;
  for (let index = 0; index < count; index++) { total += increment(data[index]); }
  return total;
}
)");
  ASSERT_TRUE(prepared.Succeeded()) << frontend::DiagnosticsText(prepared.diagnostics);
  const auto result =
      Compile(prepared.program, {.exports = {"prepare", "sum"}, .preserve_ir = true});
  ASSERT_TRUE(result.has_value()) << frontend::DiagnosticsText(result.error());
  llvm::LLVMContext context;
  const auto module = ParseModule(result->llvm_ir, context);
  ASSERT_NE(module, nullptr);
  const auto entry = std::ranges::find(result->exports, "sum", &NativeExport::name);
  ASSERT_NE(entry, result->exports.end());
  const auto* function = module->getFunction("vela_aot_body_" + std::to_string(entry->function));
  ASSERT_NE(function, nullptr);
  EXPECT_TRUE(HasVectorIntegerAddition(*function)) << result->llvm_ir;
}

TEST(NativeCompilerTest, ChunksScalarSearchRegardlessOfTheResultConsumer) {
  const auto prepared = Prepare(R"(
export func locate(values: int[]): int {
  return values.findIndex(value => value == 7);
}
export func compared(values: int[]): bool {
  return values.findIndex(value => value == 7) == 7;
}
)");
  ASSERT_TRUE(prepared.Succeeded()) << frontend::DiagnosticsText(prepared.diagnostics);
  const auto result =
      Compile(prepared.program, {.exports = {"locate", "compared"}, .preserve_ir = true});
  ASSERT_TRUE(result) << frontend::DiagnosticsText(result.error());
  llvm::LLVMContext context;
  const auto module = ParseModule(result->llvm_ir, context);
  ASSERT_NE(module, nullptr);
  for (const auto& entry : result->exports) {
    SCOPED_TRACE(entry.name);
    const auto* function = module->getFunction("vela_aot_body_" + std::to_string(entry.function));
    ASSERT_NE(function, nullptr);
    EXPECT_TRUE(std::ranges::any_of(*function, [](const auto& block) {
      return block.getName().starts_with("poll.chunk");
    })) << result->llvm_ir;
  }
}

TEST(NativeCompilerTest, VectorizesBorrowedScalarCaptureReductions) {
  const auto prepared = Prepare(R"(
export func sum(values: int[]): int {
  let total = 0;
  values.forEach(value => { total += value; });
  return total;
}
)");
  ASSERT_TRUE(prepared.Succeeded()) << frontend::DiagnosticsText(prepared.diagnostics);
  const auto result = Compile(prepared.program, {.exports = {"sum"}, .preserve_ir = true});
  ASSERT_TRUE(result) << frontend::DiagnosticsText(result.error());
  llvm::LLVMContext context;
  const auto module = ParseModule(result->llvm_ir, context);
  ASSERT_NE(module, nullptr);
  const auto* function =
      module->getFunction("vela_aot_body_" + std::to_string(result->exports.front().function));
  ASSERT_NE(function, nullptr);
  EXPECT_TRUE(HasVectorIntegerAddition(*function)) << result->llvm_ir;
}

TEST(NativeCompilerTest, NullaryIntegerReductionsInlineTheirVectorLoop) {
  const auto prepared = ir::test::PrepareWithOptions(
      R"(
let values: int[] = [];
export func reset(count: int): void {
  values = [];
  for (let index = 0; index < count; index++) { values.push(index); }
}
export func reduce(): int { return values.reduce((sum, value) => sum + value, 0); }
export func forEach(): int {
  let total = 0;
  values.forEach(value => { total += value; });
  return total;
}
)",
      {.array_reductions = ir::ArrayReductionOptimization::Enabled});
  ASSERT_TRUE(prepared.Succeeded()) << frontend::DiagnosticsText(prepared.diagnostics);
  const auto artifact =
      Compile(prepared.program, {.exports = {"reset", "reduce", "forEach"}, .preserve_ir = true});
  ASSERT_TRUE(artifact) << frontend::DiagnosticsText(artifact.error());
  llvm::LLVMContext context;
  const auto module = ParseModule(artifact->llvm_ir, context);
  ASSERT_NE(module, nullptr);
  const auto wide = module->getTargetTriple().getArch() == llvm::Triple::x86_64;
  for (const auto& exported : artifact->exports) {
    if (exported.name == "reset") {
      continue;
    }
    SCOPED_TRACE(exported.name);
    const auto index = std::to_string(exported.function);
    const auto entry_name = "vela_aot_nullary_" + index;
    const auto body_name = "vela_aot_body_" + index;
    const auto check = [&](const std::string& entry, const std::string& body) {
      const auto* function = module->getFunction(entry);
      ASSERT_NE(function, nullptr) << entry;
      bool vector_add = false;
      bool calls_body = false;
      for (const auto& operation : llvm::instructions(*function)) {
        vector_add |= IsVectorIntegerAddition(operation);
        if (const auto* callee = DirectCallee(operation)) {
          calls_body |= callee->getName() == body;
        }
      }
      EXPECT_TRUE(vector_add) << entry;
      EXPECT_FALSE(calls_body) << entry;
    };
    check(wide ? entry_name + "_generic" : entry_name, body_name);
    if (wide) {
      check(entry_name + "_v4", body_name + "_v4");
    }
  }
}

TEST(NativeCompilerTest, VectorizesBoundedStridedByteReductions) {
  for (const auto* order : {"little", "big"}) {
    SCOPED_TRACE(order);
    const auto prepared = Prepare(std::string(R"(
export func sum(values: int[]): int {
  const count = values.length;
  const bytes = ByteArray(count * 8 + 1);
  const view = ByteData.view(bytes, offset: 1);
  for (let index = 0; index < count; index++) {
    view.setInt64(index * 8, values[index], endian: Endian.)") +
                                  order + R"();
  }
  let total = 0;
  for (let index = 0; index < count; index++) {
    total += view.getInt64(index * 8, endian: Endian.)" +
                                  order + R"();
  }
  return total + bytes[1 + (count - 1) * 8];
}
)");
    ASSERT_TRUE(prepared.Succeeded()) << frontend::DiagnosticsText(prepared.diagnostics);
    const auto result = Compile(prepared.program, {.exports = {"sum"}, .preserve_ir = true});
    ASSERT_TRUE(result) << frontend::DiagnosticsText(result.error());
    llvm::LLVMContext context;
    const auto module = ParseModule(result->llvm_ir, context);
    ASSERT_NE(module, nullptr);
    const auto* function =
        module->getFunction("vela_aot_body_" + std::to_string(result->exports.front().function));
    ASSERT_NE(function, nullptr);
    EXPECT_TRUE(HasVectorIntegerAddition(*function)) << result->llvm_ir;
  }
}

TEST(NativeCompilerTest, VectorizesArrayCopyIntoUnalignedByteData) {
  const std::array sources{
      frontend::SourceInput{
          .path = "input.vela",
          .text = R"(
export let values: int[] = [];
export func prepare(input: int[]): void { values = input; }
)",
      },
      frontend::SourceInput{
          .path = "main.vela",
          .text = R"(
import 'input' as data;
export func prepare(input: int[]): void { data.prepare(input); }
export func copy(): int {
  const count = data.values.length;
  const bytes = ByteArray(count * 8 + 1);
  const view = ByteData.view(bytes, offset: 1);
  for (let index = 0; index < count; index++) {
    view.setInt64(index * 8, data.values[index], endian: Endian.host);
  }
  let total = 0;
  for (let index = 0; index < count; index++) {
    total += view.getInt64(index * 8, endian: Endian.host);
  }
  return total + bytes[1 + (count - 1) * 8];
}
)",
      },
  };
  const auto prepared = ir::PrepareParsed(frontend::LoadSources(sources, "main.vela"), {});
  ASSERT_TRUE(prepared.Succeeded()) << frontend::DiagnosticsText(prepared.diagnostics);
  const auto result =
      Compile(prepared.program, {.exports = {"prepare", "copy"}, .preserve_ir = true});
  ASSERT_TRUE(result) << frontend::DiagnosticsText(result.error());
  llvm::LLVMContext context;
  const auto module = ParseModule(result->llvm_ir, context);
  ASSERT_NE(module, nullptr);
  const auto entry = std::ranges::find(result->exports, "copy", &NativeExport::name);
  ASSERT_NE(entry, result->exports.end());
  const auto* function = module->getFunction("vela_aot_body_" + std::to_string(entry->function));
  ASSERT_NE(function, nullptr);
  const auto view =
      std::ranges::find(result->program.functions, "ByteData.view", &ir::Function::name);
  ASSERT_NE(view, result->program.functions.end());
  const auto view_index = std::distance(result->program.functions.begin(), view);
  const auto view_body = "vela_aot_body_" + std::to_string(view_index);
  bool vector_store = false;
  bool calls_view = false;
  for (const auto& instruction : llvm::instructions(*function)) {
    if (const auto* store = llvm::dyn_cast<llvm::StoreInst>(&instruction)) {
      vector_store |= store->getValueOperand()->getType()->isVectorTy() &&
                      store->getAlign() == llvm::Align(1) &&
                      native::HasStorageTag(*store, native::MemoryRegion::Elements);
    } else if (const auto* callee = DirectCallee(instruction)) {
      calls_view |= callee->getName() == view_body;
    }
  }
  EXPECT_TRUE(vector_store) << result->llvm_ir;
  EXPECT_FALSE(calls_view) << result->llvm_ir;
}

TEST(NativeCompilerTest, UsesReadonlyTypedQueriesForMapsAndSets) {
  const auto prepared = Prepare(R"(
export func mapHas(map: Map<int, int>, key: int): bool { return map.has(key); }
export func setHas(set: Set<int>, key: int): bool { return set.has(key); }
export func stringHas(set: Set<string>, key: string): bool { return set.has(key); }
export func nullableHas(set: Set<int?>, key: int?): bool { return set.has(key); }
export func dynamicHas(set: Set<dynamic>, key: dynamic): bool { return set.has(key); }
export func mapSize(map: Map<int, int>): int { return map.size; }
export func setSize(set: Set<int>): int { return set.size; }
)");
  ASSERT_TRUE(prepared.Succeeded()) << frontend::DiagnosticsText(prepared.diagnostics);
  const auto result = Compile(prepared.program, {
                                                    .optimization = NativeOptimization::None,
                                                    .exports =
                                                        {
                                                            "mapHas",
                                                            "setHas",
                                                            "stringHas",
                                                            "nullableHas",
                                                            "dynamicHas",
                                                            "mapSize",
                                                            "setSize",
                                                        },
                                                    .preserve_ir = true,
                                                });
  ASSERT_TRUE(result) << frontend::DiagnosticsText(result.error());
  llvm::LLVMContext context;
  const auto module = ParseModule(result->llvm_ir, context);
  ASSERT_NE(module, nullptr);
  for (const auto symbol : {
           runtime::kNativeCollectionHasSymbol,
           runtime::kNativeIntegerCollectionHasSymbol,
           runtime::kNativeStringCollectionHasSymbol,
           runtime::kNativeCollectionSizeSymbol,
       }) {
    const auto* helper = module->getFunction(symbol);
    ASSERT_NE(helper, nullptr) << symbol;
    EXPECT_FALSE(helper->use_empty()) << symbol;
    EXPECT_TRUE(helper->onlyReadsMemory()) << symbol;
  }
  const auto* integers = module->getFunction(runtime::kNativeIntegerCollectionHasSymbol);
  EXPECT_TRUE(
      integers->getArg(1)->getType()->isIntegerTy(std::numeric_limits<std::uint64_t>::digits));
  const auto* generic = module->getFunction(runtime::kNativeBuiltinSymbol);
  EXPECT_TRUE(generic == nullptr || generic->use_empty());
}

TEST(NativeCompilerTest, BorrowsReadonlyStructKeysWithoutAllocatingBoxes) {
  const auto prepared = Prepare(R"(
export struct Key { id: int; label: string; }
export struct Empty {}
export func has(set: Set<Key>, id: int, label: string): bool {
  return set.has(Key(id: id, label: label));
}
export func get(map: Map<Key, int>, id: int, label: string): int? {
  return map.get(Key(id: id, label: label));
}
export func optional(set: Set<Key?>, key: Key?): bool { return set.has(key); }
export func empty(set: Set<Empty>): bool { return set.has(Empty()); }
)");
  ASSERT_TRUE(prepared.Succeeded()) << frontend::DiagnosticsText(prepared.diagnostics);
  const auto result = Compile(prepared.program, {
                                                    .exports = {"has", "get", "optional", "empty"},
                                                    .preserve_ir = true,
                                                    .placement = NativeCodePlacement::Dynamic,
                                                });
  ASSERT_TRUE(result) << frontend::DiagnosticsText(result.error());
  llvm::LLVMContext context;
  const auto module = ParseModule(result->llvm_ir, context);
  ASSERT_NE(module, nullptr);
  const auto* has = module->getFunction(runtime::kNativeStructCollectionHasSymbol);
  ASSERT_NE(has, nullptr);
  EXPECT_FALSE(has->use_empty());
  EXPECT_TRUE(has->onlyReadsMemory());
  const auto* get = module->getFunction(runtime::kNativeStructMapGetSymbol);
  ASSERT_NE(get, nullptr);
  EXPECT_FALSE(get->use_empty());
  EXPECT_TRUE(get->getReturnType()->isVoidTy());
  EXPECT_TRUE(get->hasParamAttribute(3, llvm::Attribute::ReadOnly));
  EXPECT_TRUE(get->hasParamAttribute(5, llvm::Attribute::WriteOnly));
  EXPECT_TRUE(get->hasParamAttribute(5, llvm::Attribute::NoAlias));
  for (const auto& entry : result->exports) {
    const auto* body = module->getFunction(entry.symbol);
    ASSERT_NE(body, nullptr);
    for (const auto& instruction : llvm::instructions(body)) {
      const auto* call = llvm::dyn_cast<llvm::CallBase>(&instruction);
      const auto* target = call == nullptr ? nullptr : call->getCalledFunction();
      if (target != nullptr) {
        const auto name = target->getName();
        EXPECT_FALSE(name.starts_with("vela.struct.box.")) << name.str();
        EXPECT_NE(name.str(), runtime::kNativeNewObjectSymbol);
      }
    }
  }
}

TEST(NativeCompilerTest, UsesScalarMapKeysWithoutChangingTheResultAbi) {
  const auto prepared = Prepare(R"(
export func integerGet(map: Map<int, int>, key: int): int? { return map.get(key); }
export func stringGet(map: Map<string, string>, key: string): string? { return map.get(key); }
export func dynamicGet(map: Map<dynamic, int>, key: dynamic): int? { return map.get(key); }
export func integerDelete(set: Set<int?>, key: int): bool { return set.delete(key); }
)");
  ASSERT_TRUE(prepared.Succeeded()) << frontend::DiagnosticsText(prepared.diagnostics);
  const auto result = Compile(
      prepared.program, {
                            .optimization = NativeOptimization::None,
                            .exports = {"integerGet", "stringGet", "dynamicGet", "integerDelete"},
                            .preserve_ir = true,
                        });
  ASSERT_TRUE(result) << frontend::DiagnosticsText(result.error());
  llvm::LLVMContext context;
  const auto module = ParseModule(result->llvm_ir, context);
  ASSERT_NE(module, nullptr);
  for (const auto symbol : {
           runtime::kNativeMapGetSymbol,
           runtime::kNativeIntegerMapGetSymbol,
           runtime::kNativeStringMapGetSymbol,
       }) {
    const auto* helper = module->getFunction(symbol);
    ASSERT_NE(helper, nullptr) << symbol;
    EXPECT_FALSE(helper->use_empty()) << symbol;
    EXPECT_TRUE(helper->getReturnType()->isVoidTy());
    EXPECT_TRUE(helper->hasParamAttribute(2, llvm::Attribute::NoAlias));
    EXPECT_TRUE(helper->hasParamAttribute(2, llvm::Attribute::WriteOnly));
  }
  const auto* integers = module->getFunction(runtime::kNativeIntegerMapGetSymbol);
  EXPECT_TRUE(
      integers->getArg(1)->getType()->isIntegerTy(std::numeric_limits<std::uint64_t>::digits));
  EXPECT_FALSE(integers->hasParamAttribute(1, llvm::Attribute::ReadOnly));
  const auto* remove = module->getFunction(runtime::kNativeIntegerCollectionDeleteSymbol);
  ASSERT_NE(remove, nullptr);
  EXPECT_FALSE(remove->use_empty());
  EXPECT_TRUE(
      remove->getArg(1)->getType()->isIntegerTy(std::numeric_limits<std::uint64_t>::digits));
  EXPECT_FALSE(remove->onlyReadsMemory());
}

TEST(NativeCompilerTest, TypedArraySearchKeepsSameValueZeroSeparateFromLanguageEquality) {
  const auto prepared = Prepare(R"(
struct Pair { first: int; second: double?; }
export func integers(values: int[], key: int, from: int): bool {
  return values.includes(key, from);
}
export func doubles(values: double?[], key: double?, from: int): bool {
  return values.includes(key, from);
}
export func pairs(values: Pair[], key: Pair): bool { return values.includes(key); }
export func language(left: Pair, right: Pair): bool { return left == right; }
export func erased(values: dynamic[], key: dynamic): bool { return values.includes(key); }
)");
  ASSERT_TRUE(prepared.Succeeded()) << frontend::DiagnosticsText(prepared.diagnostics);
  const auto generated =
      GenerateForTest(prepared.program, "array_search", NativeCodePlacement::Linked);
  ASSERT_TRUE(generated) << frontend::DiagnosticsText(generated.error());
  const auto& functions = prepared.program.functions;
  for (const auto* const name : {"integers", "doubles", "pairs", "language", "erased"}) {
    const auto source = std::ranges::find(functions, name, &ir::Function::name);
    ASSERT_NE(source, functions.end());
    const auto ordinal = std::to_string(source - functions.begin());
    const auto* body = generated->module->getFunction("array_search_body_" + ordinal);
    ASSERT_NE(body, nullptr);
    const auto code = llvm::instructions(body);
    EXPECT_EQ(std::ranges::any_of(code,
                                  [](const auto& instruction) {
                                    const auto* call = llvm::dyn_cast<llvm::CallBase>(&instruction);
                                    const auto* target =
                                        call == nullptr ? nullptr : call->getCalledFunction();
                                    return target != nullptr &&
                                           target->getName().str() == runtime::kNativeBuiltinSymbol;
                                  }),
              std::string_view(name) == "erased")
        << name;
    EXPECT_EQ(std::ranges::any_of(code,
                                  [](const auto& instruction) {
                                    const auto* comparison =
                                        llvm::dyn_cast<llvm::FCmpInst>(&instruction);
                                    return comparison != nullptr &&
                                           comparison->getPredicate() == llvm::CmpInst::FCMP_UNO;
                                  }),
              std::string_view(name) == "doubles" || std::string_view(name) == "pairs")
        << name;
  }
}

TEST(NativeCompilerTest, IntegerArraySearchFindsTheFirstSetBitInTheComparisonMask) {
  const auto prepared = ir::test::PrepareWithOptions(
      R"(
export func find(values: int[], input: int): int {
  const key = input;
  return values.findIndex(value => value == key);
}
)",
      {.array_reductions = ir::ArrayReductionOptimization::Enabled});
  ASSERT_TRUE(prepared.Succeeded()) << frontend::DiagnosticsText(prepared.diagnostics);
  const auto artifact = Compile(prepared.program, {.exports = {"find"}, .preserve_ir = true});
  ASSERT_TRUE(artifact) << frontend::DiagnosticsText(artifact.error());
  llvm::LLVMContext context;
  const auto module = ParseModule(artifact->llvm_ir, context);
  ASSERT_NE(module, nullptr);
  const auto count =
      module->getDataLayout().isLittleEndian() ? llvm::Intrinsic::cttz : llvm::Intrinsic::ctlz;
  EXPECT_TRUE(std::ranges::any_of(*module, [count](const llvm::Function& function) {
    return function.getIntrinsicID() == count && !function.use_empty() &&
           function.getReturnType()->isIntegerTy(kWideIntegerLanes);
  }));
}

TEST(NativeCompilerTest, IntegerFilterCallsTheTypedRangeOperation) {
  const auto prepared = ir::test::PrepareWithOptions(
      R"(
export func filter(values: int[], input: int): int[] {
  const limit = input;
  return values.filter(value => value < limit);
}
)",
      {.array_reductions = ir::ArrayReductionOptimization::Enabled});
  ASSERT_TRUE(prepared.Succeeded()) << frontend::DiagnosticsText(prepared.diagnostics);
  const auto artifact = Compile(prepared.program, {
                                                      .optimization = NativeOptimization::None,
                                                      .exports = {"filter"},
                                                      .preserve_ir = true,
                                                  });
  ASSERT_TRUE(artifact) << frontend::DiagnosticsText(artifact.error());
  llvm::LLVMContext context;
  const auto module = ParseModule(artifact->llvm_ir, context);
  ASSERT_NE(module, nullptr);
  const auto* typed = module->getFunction(runtime::kNativeFilterIntegerRangeSymbol);
  ASSERT_NE(typed, nullptr);
  EXPECT_FALSE(typed->use_empty());
  EXPECT_TRUE(typed->getArg(2)->getType()->isIntegerTy(std::numeric_limits<std::uint64_t>::digits));
}

TEST(NativeCompilerTest, ArrayAppendElidesGrowthOnlyWhileReservedOutputIsPrivate) {
  const auto prepared = Prepare(R"(
external func select(value: double): bool;
external func publish(values: double[]): void;
export func filter(values: double[]): double[] {
  return values.filter(value => select(value));
}
export func append(bound: int): int {
  const output: double[] = [];
  output.reserve(bound);
  for (let index = 0; index < bound; index++) {
    publish(output);
    output.push(5.0);
  }
  return output.length;
}
)");
  ASSERT_TRUE(prepared.Succeeded()) << frontend::DiagnosticsText(prepared.diagnostics);
  const auto generated =
      GenerateForTest(prepared.program, "array_append", NativeCodePlacement::Linked);
  ASSERT_TRUE(generated) << frontend::DiagnosticsText(generated.error());
  const auto& functions = prepared.program.functions;
  for (const std::string_view name : {"filter", "append"}) {
    const auto source = std::ranges::find(functions, name, &ir::Function::name);
    ASSERT_NE(source, functions.end());
    const auto ordinal = std::to_string(source - functions.begin());
    const auto* body = generated->module->getFunction("array_append_body_" + ordinal);
    ASSERT_NE(body, nullptr);
    EXPECT_EQ(std::ranges::any_of(*body,
                                  [](const llvm::BasicBlock& block) {
                                    return block.getName().starts_with("array.grow");
                                  }),
              name == "append")
        << name;
  }
}

TEST(NativeCompilerTest, ShortScalarEntryCanInlineItsTypedBodyWithoutTheSharedAdapter) {
  const auto prepared = Prepare("export func step(value: int): int { return value + 1; }");
  ASSERT_TRUE(prepared.Succeeded()) << frontend::DiagnosticsText(prepared.diagnostics);
  const auto generated =
      GenerateForTest(prepared.program, "scalar_entry", NativeCodePlacement::Linked);
  ASSERT_TRUE(generated) << frontend::DiagnosticsText(generated.error());
  const auto& functions = prepared.program.functions;
  const auto scalar = std::ranges::find(functions, "step", &ir::Function::name);
  ASSERT_NE(scalar, functions.end());
  const auto ordinal = std::to_string(scalar - functions.begin());
  const auto* entry = generated->module->getFunction("scalar_entry_entry_" + ordinal);
  ASSERT_NE(entry, nullptr);
  const auto* body = generated->module->getFunction("scalar_entry_body_" + ordinal);
  ASSERT_NE(body, nullptr);
  EXPECT_TRUE(std::ranges::any_of(llvm::instructions(entry), [body](const auto& instruction) {
    const auto* call = llvm::dyn_cast<llvm::CallBase>(&instruction);
    return call != nullptr && call->getCalledFunction() == body &&
           call->hasFnAttr(llvm::Attribute::AlwaysInline);
  }));
}

TEST(NativeCompilerTest, TypedThenBindsTheResultInsideItsNativeEntry) {
  const auto prepared = Prepare(R"(
export func compose(input: Future<int>): Future<int> {
  return input.then(value => value + 1);
}
export func captured(input: Future<int>, delta: int): Future<int> {
  return input.then(value => value + delta);
}
export func expose(): (int) => int { return value => value + 1; }
export func wrap(value: int): Future<int> { return Future.value(value); }
)");
  ASSERT_TRUE(prepared.Succeeded()) << frontend::DiagnosticsText(prepared.diagnostics);
  const auto artifact =
      Compile(prepared.program, {
                                    .optimization = NativeOptimization::None,
                                    .exports = {"compose", "captured", "expose", "wrap"},
                                    .preserve_ir = true,
                                });
  ASSERT_TRUE(artifact) << frontend::DiagnosticsText(artifact.error());
  llvm::LLVMContext context;
  const auto module = ParseModule(artifact->llvm_ir, context);
  ASSERT_NE(module, nullptr);
  const auto* binding = module->getFunction(runtime::kNativeBindFutureTypeSymbol);
  ASSERT_NE(binding, nullptr);
  const auto* then = module->getFunction(runtime::kNativeFutureThenSymbol);
  ASSERT_NE(then, nullptr);
  const auto* allocate = module->getFunction(runtime::kNativeNewCallableSymbol);
  ASSERT_NE(allocate, nullptr);
  constexpr unsigned kBindingArity = 3;
  EXPECT_EQ(binding->arg_size(), kBindingArity);
  constexpr unsigned kThenArity = 7;
  EXPECT_EQ(then->arg_size(), kThenArity);
  for (const auto& entry : artifact->exports) {
    SCOPED_TRACE(entry.name);
    const auto* body = module->getFunction("vela_aot_body_" + std::to_string(entry.function));
    ASSERT_NE(body, nullptr);
    const auto [compositions, allocations, bindings] =
        CountDirectCalls(*body, std::array{then, allocate, binding});
    EXPECT_EQ(compositions, entry.name == "compose" || entry.name == "captured" ? 1U : 0U);
    EXPECT_EQ(allocations, entry.name == "captured" || entry.name == "expose" ? 1U : 0U);
    EXPECT_EQ(bindings, entry.name == "wrap" ? 1U : 0U);
  }
}

TEST(NativeCompilerTest, OnlyPrivateRepeatedThenResultsCanShareAnActivation) {
  const auto prepared = Prepare(R"(
let values: int[] = [];
let saved: Future<int>[] = [];
export async func chain(count: int): Future<int> {
  let task = Future.value(0);
  for (let i = 0; i < count; i++) {
    task = task.then(x => { values.push(x); return x + 1; });
  }
  return await task;
}
export async func escaped(count: int): Future<int> {
  let task = Future.value(0);
  for (let i = 0; i < count; i++) {
    task = task.then(x => x + 1);
    saved.push(task);
  }
  return await task;
}
export async func captured(count: int): Future<int> {
  let task = Future.value(0);
  for (let i = 0; i < count; i++) { task = task.then(x => x + count); }
  return await task;
}
)");
  ASSERT_TRUE(prepared.Succeeded()) << frontend::DiagnosticsText(prepared.diagnostics);
  const auto& program = prepared.program;
  for (const auto placement : {NativeCodePlacement::Linked, NativeCodePlacement::Dynamic}) {
    const auto generated =
        GenerateForTest(program, "then_loop", placement, NativeCodeTier::Optimized,
                        native::NativeDebugging::Safepoints);
    ASSERT_TRUE(generated) << frontend::DiagnosticsText(generated.error());
    const auto& module = *generated->module;
    for (const std::string_view name : {"chain", "escaped", "captured"}) {
      SCOPED_TRACE(name);
      const auto found = std::ranges::find(program.functions, name, &ir::Function::name);
      ASSERT_NE(found, program.functions.end());
      const auto* body =
          module.getFunction("then_loop_body_" + std::to_string(found - program.functions.begin()));
      ASSERT_NE(body, nullptr);
      const auto shared = name == "chain" && placement == NativeCodePlacement::Linked;
      const auto symbol =
          shared ? runtime::kNativeChainThenSymbol : runtime::kNativeFutureThenSymbol;
      EXPECT_TRUE(std::ranges::any_of(llvm::instructions(body), [&](const auto& instruction) {
        const auto* call = llvm::dyn_cast<llvm::CallBase>(&instruction);
        return call != nullptr && call->getCalledFunction() != nullptr &&
               call->getCalledFunction()->getName() == llvm::StringRef(symbol);
      }));
    }
  }
}

TEST(NativeCompilerTest, ImportsRuntimeCollectionHelpersOnlyIntoLinkedReleaseCode) {
  const auto prepared = Prepare(R"(
export class ObjectKey { value: int; }
export struct ValueKey { value: int; }
export struct OptionalValueKey { value: int?; }
export func hasInt(set: Set<int>, key: int): bool { return set.has(key); }
export func hasString(set: Set<string>, key: string): bool { return set.has(key); }
export func hasObject(set: Set<ObjectKey>, key: ObjectKey): bool { return set.has(key); }
export func hasStruct(set: Set<ValueKey>, key: ValueKey): bool { return set.has(key); }
export func hasOptionalField(set: Set<OptionalValueKey>, key: OptionalValueKey): bool {
  return set.has(key);
}
export func hasDynamic(set: Set<dynamic>, key: dynamic): bool { return set.has(key); }
export func addInt(set: Set<int>, key: int): bool { return set.add(key); }
export func addString(set: Set<string>, key: string): bool { return set.add(key); }
export func addDynamic(set: Set<dynamic>, key: dynamic): bool { return set.add(key); }
export func getInt(map: Map<int, int>, key: int): int? { return map.get(key); }
export func getDouble(map: Map<double, int>, key: double): int? { return map.get(key); }
export func getString(map: Map<string, string>, key: string): string? { return map.get(key); }
export func setInt(map: Map<int, int>, key: int, value: int): void { map.set(key, value); }
export func setDouble(map: Map<double, int>, key: double, value: int): void { map.set(key, value); }
export func setString(map: Map<string, string>, key: string, value: string): void { map.set(key, value); }
export func size(set: Set<int>): int { return set.size; }
)");
  ASSERT_TRUE(prepared.Succeeded()) << frontend::DiagnosticsText(prepared.diagnostics);
  for (const auto placement : {NativeCodePlacement::Linked, NativeCodePlacement::Dynamic}) {
    const auto result = Compile(prepared.program, {
                                                      .exports =
                                                          {
                                                              "hasInt",
                                                              "hasString",
                                                              "hasObject",
                                                              "hasStruct",
                                                              "hasOptionalField",
                                                              "hasDynamic",
                                                              "addInt",
                                                              "addString",
                                                              "addDynamic",
                                                              "getInt",
                                                              "getDouble",
                                                              "getString",
                                                              "setInt",
                                                              "setDouble",
                                                              "setString",
                                                              "size",
                                                          },
                                                      .preserve_ir = true,
                                                      .placement = placement,
                                                  });
    ASSERT_TRUE(result) << frontend::DiagnosticsText(result.error());
    llvm::LLVMContext context;
    const auto module = ParseModule(result->llvm_ir, context);
    ASSERT_NE(module, nullptr);
    for (const auto name : {
             runtime::kNativeCollectionHasSymbol,
             runtime::kNativeIntegerCollectionHasSymbol,
             runtime::kNativeStringCollectionHasSymbol,
             runtime::kNativeIdentityCollectionHasSymbol,
             runtime::kNativeStructCollectionHasSymbol,
             runtime::kNativeIntegerStructHasSymbol,
             runtime::kNativeIntegerSetAddSymbol,
             runtime::kNativeStringSetAddSymbol,
             runtime::kNativeSetAddSymbol,
             runtime::kNativeIntegerMapGetSymbol,
             runtime::kNativeDoubleMapGetSymbol,
             runtime::kNativeDoubleMapSetSymbol,
             runtime::kNativeStringMapGetSymbol,
             runtime::kNativeMapSetSymbol,
             runtime::kNativeCollectionSizeSymbol,
         }) {
      const auto* helper = module->getFunction(name);
      if (placement == NativeCodePlacement::Linked) {
        EXPECT_TRUE(helper == nullptr || helper->hasLocalLinkage()) << name;
      } else {
        ASSERT_NE(helper, nullptr) << name;
        EXPECT_TRUE(helper->isDeclaration()) << name;
        EXPECT_FALSE(helper->use_empty()) << name;
      }
    }
  }
}

TEST(NativeCompilerTest, OnlyClosedBoundedEagerAsyncBodiesInlineWithTheirFullFrames) {
  const auto prepared = Prepare(R"(
let calls = 0;
export async func complete(value: int): Future<int> { return value + 1; }
export async func suspended(value: Future<int>): Future<int> { return await value; }
export async func handled(value: int): Future<int> {
  try { return 42 / value; } catch (error: Error) { return 0; }
}
export async func effect(): Future<int> { calls++; return calls; }
)");
  ASSERT_TRUE(prepared.Succeeded()) << frontend::DiagnosticsText(prepared.diagnostics);
  const auto& program = prepared.program;
  for (const auto placement : {NativeCodePlacement::Linked, NativeCodePlacement::Dynamic}) {
    for (const auto debugging :
         {native::NativeDebugging::Safepoints, native::NativeDebugging::Instructions}) {
      const auto generated =
          GenerateForTest(program, "eager_async", placement, NativeCodeTier::Optimized, debugging);
      ASSERT_TRUE(generated) << frontend::DiagnosticsText(generated.error());
      const auto& module = *generated->module;
      for (const auto* const name : {"complete", "suspended", "handled", "effect"}) {
        const auto found = std::ranges::find(program.functions, name, &ir::Function::name);
        ASSERT_NE(found, program.functions.end());
        const auto index = std::to_string(found - program.functions.begin());
        const auto* body = module.getFunction("eager_async_body_" + index);
        ASSERT_NE(body, nullptr);
        EXPECT_EQ(body->hasFnAttribute(llvm::Attribute::AlwaysInline),
                  std::string_view(name) == "complete" &&
                      placement == NativeCodePlacement::Linked &&
                      debugging == native::NativeDebugging::Safepoints);
        EXPECT_EQ(module.getFunction("eager_async_" + index + "_leaf"), nullptr);
        // 内联只合并 ABI 包装；异步分配及错误仍由完整逻辑帧覆盖。
        EXPECT_FALSE(body->empty());
        const auto frame_stores =
            std::ranges::count_if(llvm::instructions(body), [&](const auto& instruction) {
              const auto* store = llvm::dyn_cast<llvm::StoreInst>(&instruction);
              if (store == nullptr) {
                return false;
              }
              std::int64_t offset = 0;
              const auto* base = llvm::GetPointerBaseWithConstantOffset(
                  store->getPointerOperand(), offset, module.getDataLayout());
              return base == body->getArg(0) &&
                     std::cmp_equal(offset, runtime::NativeMemoryLayout::kExecutionFrame);
            });
        EXPECT_GE(frame_stores, 2);
      }
    }
  }
}

TEST(NativeCompilerTest, ClosedIntegerAsyncReturnsUseCanonicalResultTypesAndPointerResults) {
  const auto prepared = Prepare(R"(
export async func complete(value: int): Future<int> { return value; }
)");
  ASSERT_TRUE(prepared.Succeeded()) << frontend::DiagnosticsText(prepared.diagnostics);
  for (const auto placement : {NativeCodePlacement::Linked, NativeCodePlacement::Dynamic}) {
    const auto result = Compile(
        prepared.program, {.exports = {"complete"}, .preserve_ir = true, .placement = placement});
    ASSERT_TRUE(result) << frontend::DiagnosticsText(result.error());
    llvm::LLVMContext context;
    const auto module = ParseModule(result->llvm_ir, context);
    ASSERT_NE(module, nullptr);
    const auto* generic = module->getFunction(runtime::kNativeAsyncReturnSymbol);
    const auto* integer = module->getFunction(runtime::kNativeIntegerFutureSymbol);
    if (placement == NativeCodePlacement::Linked) {
      EXPECT_EQ(generic, nullptr);
      EXPECT_TRUE(integer == nullptr || integer->hasLocalLinkage());
    } else {
      EXPECT_EQ(integer, nullptr);
      ASSERT_NE(generic, nullptr);
      EXPECT_TRUE(generic->isDeclaration());
      EXPECT_FALSE(generic->use_empty());
    }
  }
}

TEST(NativeCompilerTest, CallsTypedCancellationEntriesForStaticTokenContracts) {
  const auto prepared = Prepare(R"(
export func cancel(token: CancellationToken): bool {
  token.cancel(); token.cancel(); return token.isCancelled;
}
)");
  ASSERT_TRUE(prepared.Succeeded()) << frontend::DiagnosticsText(prepared.diagnostics);
  const auto result = Compile(prepared.program, {.exports = {"cancel"}, .preserve_ir = true});
  ASSERT_TRUE(result) << frontend::DiagnosticsText(result.error());
  EXPECT_NE(result->llvm_ir.find(runtime::kNativeCancelTokenSymbol), std::string::npos);
  EXPECT_NE(result->llvm_ir.find(runtime::kNativeTokenIsCancelledSymbol), std::string::npos);
}

TEST(NativeCompilerTest, InlinesFixedInterpolationWindowsOnlyIntoLinkedReleaseCode) {
  const auto prepared = Prepare(R"(
export func decorate(value: int): string { return '前${value}后'; }
)");
  ASSERT_TRUE(prepared.Succeeded()) << frontend::DiagnosticsText(prepared.diagnostics);
  for (const auto placement : {NativeCodePlacement::Linked, NativeCodePlacement::Dynamic}) {
    const auto result = Compile(
        prepared.program, {.exports = {"decorate"}, .preserve_ir = true, .placement = placement});
    ASSERT_TRUE(result) << frontend::DiagnosticsText(result.error());
    llvm::LLVMContext context;
    const auto module = ParseModule(result->llvm_ir, context);
    ASSERT_NE(module, nullptr);
    const auto* helper = module->getFunction(runtime::kNativeInterpolateSymbol);
    if (placement == NativeCodePlacement::Dynamic) {
      ASSERT_NE(helper, nullptr);
      EXPECT_TRUE(helper->isDeclaration());
      EXPECT_FALSE(helper->use_empty());
      continue;
    }
    EXPECT_TRUE(helper == nullptr || helper->hasLocalLinkage());
    const auto& functions = result->program.functions;
    const auto found = std::ranges::find(functions, "decorate", &ir::Function::name);
    ASSERT_NE(found, functions.end());
    const auto* body =
        module->getFunction("vela_aot_body_" + std::to_string(found - functions.begin()));
    ASSERT_NE(body, nullptr);
    for (const auto& instruction : llvm::instructions(body)) {
      const auto* call = llvm::dyn_cast<llvm::CallBase>(&instruction);
      const auto* callee = call == nullptr ? nullptr : call->getCalledFunction();
      if (callee != nullptr) {
        EXPECT_FALSE(callee->getName().contains("ValueBuffer"));
        EXPECT_FALSE(callee->hasFnAttribute(llvm::Attribute::AllocSize));
      }
    }
  }
}

TEST(NativeCompilerTest, InlinesPooledStorageAndKeepsLargeAllocationOutOfLine) {
  const auto prepared = Prepare(R"(
export func clone(values: int[], last: int): int[] { return values.slice(0, last); }
)");
  ASSERT_TRUE(prepared.Succeeded()) << frontend::DiagnosticsText(prepared.diagnostics);
  const auto result = Compile(prepared.program, {.exports = {"clone"}, .preserve_ir = true});
  ASSERT_TRUE(result) << frontend::DiagnosticsText(result.error());
  llvm::LLVMContext context;
  const auto module = ParseModule(result->llvm_ir, context);
  ASSERT_NE(module, nullptr);
  const auto* body =
      module->getFunction("vela_aot_body_" + std::to_string(result->exports.front().function));
  ASSERT_NE(body, nullptr);

  bool opens_pool_page = false;
  bool calls_large_allocator = false;
  for (const auto& instruction : llvm::instructions(*body)) {
    const auto* call = llvm::dyn_cast<llvm::CallBase>(&instruction);
    const auto* callee = call == nullptr ? nullptr : call->getCalledFunction();
    if (callee == nullptr) {
      continue;
    }
    const auto name = callee->getName();
    opens_pool_page |= name.contains("OpenBlockPage");
    calls_large_allocator |= name.contains("AllocateLargeBlock");
    EXPECT_FALSE(name.contains("AcquireBlockStorage") || name.contains("AllocatePooledBlock") ||
                 name.contains("AllocateHeapLargeBlock"))
        << name.str();
  }
  EXPECT_TRUE(opens_pool_page);
  EXPECT_TRUE(calls_large_allocator);
}

TEST(NativeCompilerTest, RejectsIncompatibleRuntimeQuerySignatures) {
  const auto layout = native::TargetDataLayout();
  ASSERT_TRUE(layout) << layout.error();
  llvm::LLVMContext context;
  llvm::Module module("invalid_query", context);
  module.setDataLayout(*layout);
  module.setTargetTriple(llvm::Triple(std::string(runtime::NativeTargetIdentity())));
  auto* pointer = llvm::PointerType::getUnqual(context);
  auto* signature = llvm::FunctionType::get(llvm::Type::getVoidTy(context),
                                            {pointer, llvm::Type::getInt64Ty(context)}, false);
  auto* query = llvm::Function::Create(signature, llvm::GlobalValue::ExternalLinkage,
                                       runtime::kNativeIntegerCollectionHasSymbol, module);
  new llvm::GlobalVariable(module, pointer, true, llvm::GlobalValue::PrivateLinkage, query,
                           "query_reference");
  const auto imported = native::ImportRuntimeHelpers(module);
  ASSERT_FALSE(imported);
  EXPECT_NE(imported.error().find("signature mismatch"), std::string::npos);
}

TEST(NativeCompilerTest, UsesContiguousLoadsForClosedGlobalSumOfSquares) {
  const auto prepared = Prepare(R"(
let values: int[] = [];
export func prepare(count: int, seed: int): void {
  values.clear(); values.reserve(count);
  let state = seed;
  for (let index = 0; index < count; index++) {
    state = (state * 1664525 + 1013904223) & 0x7fffffff;
    values.push(state & 1023);
  }
}
export func sum(): int {
  const data = values;
  const count = data.length;
  let total = 0;
  for (let index = 0; index < count; index++) {
    const value = data[index]; total += value * value;
  }
  return total;
}
)");
  ASSERT_TRUE(prepared.Succeeded());
  const auto result =
      Compile(prepared.program, {.exports = {"prepare", "sum"}, .preserve_ir = true});
  ASSERT_TRUE(result) << frontend::DiagnosticsText(result.error());
  llvm::LLVMContext context;
  const auto module = ParseModule(result->llvm_ir, context);
  ASSERT_NE(module, nullptr);
  const auto* gather = module->getFunction("llvm.masked.gather.v8i64.v8p0");
  EXPECT_TRUE(gather == nullptr || gather->use_empty()) << result->llvm_ir;
}

TEST(NativeCompilerTest, RetainsGenerationOptionsAndSkipsUnoptimizedTargetPlanning) {
  const auto prepared = Prepare(R"(
export func sum(values: int[]): int {
  let total = 0;
  for (let index = 0; index < values.length; index++) { total += values[index]; }
  return total;
}
)");
  ASSERT_TRUE(prepared.Succeeded());
  const auto& program = prepared.program;
  const auto calls = native::PlanNativeCalls(program, NativeCodeTier::Baseline);
  const auto fields = native::FindFieldTargets(program);
  for (const auto optimization : {NativeOptimization::None, NativeOptimization::Release}) {
    auto generated =
        native::Generate(program, calls, fields, "options", native::NativeDebugging::Safepoints,
                         NativeCodeTier::Baseline, native::EscapeOptimization::Enabled,
                         NativeCodePlacement::Linked, optimization);
    ASSERT_TRUE(generated);
    EXPECT_EQ(generated->mode, program.native_mode);
    EXPECT_EQ(generated->placement, NativeCodePlacement::Linked);
    EXPECT_EQ(generated->optimization, optimization);
    const auto has_versions =
        optimization == NativeOptimization::Release &&
        generated->module->getTargetTriple().getArch() == llvm::Triple::x86_64;
    EXPECT_EQ(!generated->target_functions.empty(), has_versions);
    const auto finalized = native::Finalize(*generated);
    ASSERT_TRUE(finalized) << finalized.error();
    EXPECT_TRUE(generated->target_functions.empty());
  }
}

TEST(NativeCompilerTest, SelectsIntegerArrayTargetVersionsWithoutChangingThePortableEntry) {
  const auto prepared = Prepare(R"(
func sum(values: int[]): int {
  let total = 0;
  for (let index = 0; index < values.length; index++) { total += values[index]; }
  return total;
}
export func integer(values: int[]): int { return sum(values); }
let sharedValues: int[] = [1, 2, 3];
export func nullary(): int { return sum(sharedValues); }
export func decimal(values: double[]): double {
  let total = 0.0;
  for (let index = 0; index < values.length; index++) { total += values[index]; }
  return total;
}
export func unrelated(values: int[], count: int): int {
  const first = values[0];
  let total = 0;
  for (let index = 0; index < count; index++) { total += index; }
  return first + total;
}
export func formatted(values: int[]): string {
  let total = 0;
  for (let index = 0; index < values.length; index++) { total += values[index]; }
  return '${total}';
}
export func formattedCaller(values: int[]): string { return '${sum(values)}'; }
)");
  ASSERT_TRUE(prepared.Succeeded());
  for (const auto optimization : {NativeOptimization::None, NativeOptimization::Release}) {
    const auto result = Compile(prepared.program, {
                                                      .optimization = optimization,
                                                      .exports =
                                                          {
                                                              "integer",
                                                              "nullary",
                                                              "decimal",
                                                              "unrelated",
                                                              "formatted",
                                                              "formattedCaller",
                                                          },
                                                      .preserve_ir = true,
                                                  });
    ASSERT_TRUE(result) << frontend::DiagnosticsText(result.error());
    llvm::LLVMContext context;
    const auto module = ParseModule(result->llvm_ir, context);
    ASSERT_NE(module, nullptr);
    for (const auto& exported : result->exports) {
      const auto expected = (exported.name == "integer" || exported.name == "formattedCaller" ||
                             exported.name == "nullary") &&
                            optimization == NativeOptimization::Release &&
                            module->getTargetTriple().getArch() == llvm::Triple::x86_64;
      const auto expect_family = [&](const std::string& name) {
        SCOPED_TRACE(name);
        const auto* entry = module->getFunction(name);
        ASSERT_NE(entry, nullptr);
        const auto* wide = module->getFunction(name + "_v4");
        if (expected) {
          ASSERT_NE(wide, nullptr) << result->llvm_ir;
          EXPECT_EQ(entry->getFnAttribute("target-cpu").getValueAsString(), "generic");
          ExpectWideProfile(*wide);
        } else {
          EXPECT_EQ(wide, nullptr);
        }
      };
      const auto function = std::to_string(exported.function);
      expect_family("vela_aot_entry_" + function);
      if (exported.name == "nullary") {
        expect_family("vela_aot_nullary_" + function);
      }
    }
  }
}

TEST(NativeCompilerTest, SelectsWideTargetsForNumericArraysButNotStructArrays) {
  const auto prepared = Prepare(R"(
export struct Vec2 { x: double; y: double; }
export struct Body {
  position: Vec2;
  velocity: Vec2;
  step(dt: double): void {
    this.position.x += this.velocity.x * dt;
    this.position.y += this.velocity.y * dt;
  }
}
export func update(values: Body[]): int {
  const length = values.length;
  for (let index = 0; index < length; index++) { values[index].step(0.5); }
  return 42;
}
export func sum(values: int[]): int {
  let total = 0;
  for (let index = 0; index < values.length; index++) { total += values[index]; }
  return total;
}
)");
  ASSERT_TRUE(prepared.Succeeded()) << frontend::DiagnosticsText(prepared.diagnostics);
  const auto result = Compile(prepared.program, {
                                                    .exports = {"update", "sum"},
                                                    .preserve_ir = true,
                                                });
  ASSERT_TRUE(result) << frontend::DiagnosticsText(result.error());
  llvm::LLVMContext context;
  const auto module = ParseModule(result->llvm_ir, context);
  ASSERT_NE(module, nullptr);
  if (module->getTargetTriple().getArch() != llvm::Triple::x86_64) {
    GTEST_SKIP() << "wide target versions are x86-64 only";
  }
  for (const auto& exported : result->exports) {
    SCOPED_TRACE(exported.name);
    const auto entry = "vela_aot_entry_" + std::to_string(exported.function);
    const auto* wide = module->getFunction(entry + "_v4");
    if (exported.name == "sum") {
      ASSERT_NE(wide, nullptr) << result->llvm_ir;
      ExpectWideProfile(*wide);
    } else {
      EXPECT_EQ(wide, nullptr) << result->llvm_ir;
    }
  }
}

TEST(NativeCompilerTest, VectorizesOnlyCheckedReadOnlyWeightedArrayProjections) {
  const auto prepared = Prepare(R"(
export struct Pair { x: int; y: int; }
export func pairs(values: Pair[]): int {
  let total = values.length;
  for (let i = 0; i < values.length; i++) {
    const value = values[i];
    total += (i + 1) * (value.x + value.y);
  }
  return total;
}
export func scaled(values: double[]): int {
  let total = values.length;
  for (let i = 0; i < values.length; i++) { total += (i + 1) * (values[i] * 1.25).toInt(); }
  return total;
}
export func observed(values: double[], seed: int): int {
  let total = values.length;
  for (let i = 0; i < values.length; i++) {
    const checked = seed + i;
    total += (i + 1) * (values[i] * 1.25).toInt();
  }
  return total;
}
)");
  ASSERT_TRUE(prepared.Succeeded()) << frontend::DiagnosticsText(prepared.diagnostics);
  const auto result = Compile(prepared.program, {
                                                    .exports = {"pairs", "scaled", "observed"},
                                                    .preserve_ir = true,
                                                });
  ASSERT_TRUE(result) << frontend::DiagnosticsText(result.error());
  llvm::LLVMContext context;
  const auto module = ParseModule(result->llvm_ir, context);
  ASSERT_NE(module, nullptr);
  for (const auto& entry : result->exports) {
    SCOPED_TRACE(entry.name);
    const auto* function = module->getFunction("vela_aot_body_" + std::to_string(entry.function));
    ASSERT_NE(function, nullptr);
    const auto weighted =
        std::ranges::any_of(llvm::instructions(*function), [](const auto& instruction) {
          return instruction.getOpcode() == llvm::Instruction::Mul &&
                 instruction.getType()->isVectorTy();
        });
    EXPECT_EQ(weighted, entry.name != "observed");
  }
  EXPECT_GT(native::test::CountLoopsCalling(*module, runtime::kNativeSafepointSymbol), 0U);
  EXPECT_NE(result->llvm_ir.find("@llvm.smul.with.overflow"), std::string::npos);
}

TEST(NativeCompilerTest, KeepsCheckedParameterArraySumsInterruptible) {
  for (const auto* const expression : {
           "counter.value = values[index]; total += counter.value;",
           "total += counter.accept(values[index]);",
       }) {
    SCOPED_TRACE(expression);
    const auto prepared = Prepare(std::string(R"(
class Counter {
  value: int = 0;
  accept(value: int): int { this.value = value; return value; }
}
const counter = Counter();
export func sum(values: int[]): int {
  let total = 0;
  for (let index = 0; index < values.length; index++) {
)") + expression + R"(
  }
  return total;
}
)");
    ASSERT_TRUE(prepared.Succeeded()) << frontend::DiagnosticsText(prepared.diagnostics);
    const auto result = Compile(prepared.program, {.exports = {"sum"}, .preserve_ir = true});
    ASSERT_TRUE(result.has_value()) << frontend::DiagnosticsText(result.error());
    llvm::LLVMContext context;
    const auto module = ParseModule(result->llvm_ir, context);
    ASSERT_NE(module, nullptr);
    EXPECT_GT(native::test::CountLoopsCalling(*module, runtime::kNativeSafepointSymbol), 0U);
    EXPECT_NE(result->llvm_ir.find("@llvm.sadd.with.overflow"), std::string::npos);
  }
}

TEST(NativeCompilerTest, SelectsHostKernelProfilesWithoutChangingPortableEntries) {
  const auto prepared = Prepare(R"(
class Counter {
  value: int = 0;
}
const counter = Counter();
export func sum(values: int[]): int {
  let total = 0;
  for (let index = 0; index < values.length; index++) {
    counter.value = values[index];
    total += counter.value;
  }
  return total;
}
)");
  ASSERT_TRUE(prepared.Succeeded()) << frontend::DiagnosticsText(prepared.diagnostics);
  const auto result = Compile(prepared.program, {.exports = {"sum"}, .preserve_ir = true});
  ASSERT_TRUE(result.has_value()) << frontend::DiagnosticsText(result.error());
  llvm::LLVMContext context;
  const auto module = ParseModule(result->llvm_ir, context);
  ASSERT_NE(module, nullptr);
  const auto entry = std::ranges::find(result->exports, "sum", &NativeExport::name);
  ASSERT_NE(entry, result->exports.end());
  const auto name = "vela_aot_entry_" + std::to_string(entry->function) + "_host";
  const auto* generic = module->getFunction(name);
  ASSERT_NE(generic, nullptr);
  EXPECT_EQ(generic->getFnAttribute("target-cpu").getValueAsString(), "generic");
  EXPECT_TRUE(generic->getFnAttribute("target-features").getValueAsString().empty());
  const auto* selector = module->getFunction(name + "_select");
  ASSERT_NE(selector, nullptr);
  EXPECT_TRUE(
      selector->getArg(0)->getType()->isIntegerTy(runtime::NativeMemoryLayout::kHostTargetBits));
  EXPECT_TRUE(selector->hasParamAttribute(0, llvm::Attribute::ZExt));
  if (module->getTargetTriple().getArch() != llvm::Triple::x86_64) {
    EXPECT_EQ(module->getFunction(name + "_v4"), nullptr);
    return;
  }
  const auto* wide = module->getFunction(name + "_v4");
  ASSERT_NE(wide, nullptr);
  ExpectWideProfile(*wide);
  EXPECT_TRUE(HasVectorIntegerAddition(*wide, kWideIntegerLanes)) << result->llvm_ir;
  EXPECT_FALSE(HasVectorIntegerAddition(*generic, kWideIntegerLanes)) << result->llvm_ir;
}

TEST(NativeCompilerTest, UpdatesIntegerArrayRangesOnlyWhenWritesCanWidenThem) {
  const auto prepared = Prepare(R"(
export func write(values: int[], value: int): void { values[0] = value; }
export func append(values: int[], value: int): void { values.push(value); }
export func swap(values: int[], left: int, right: int): void {
  const alias = values;
  const first = alias[left];
  alias[left] = values[right];
  values[right] = first;
}
export func appendExisting(values: int[]): void { values.push(values[0]); }
export func copy(source: int[], target: int[]): void { target[0] = source[0]; }
export func rebind(source: int[], target: int[]): void {
  let alias = source;
  const first = alias[0];
  alias = target;
  alias[0] = first;
}
)");
  ASSERT_TRUE(prepared.Succeeded()) << frontend::DiagnosticsText(prepared.diagnostics);
  const auto result =
      Compile(prepared.program,
              {
                  .exports = {"write", "append", "swap", "appendExisting", "copy", "rebind"},
                  .preserve_ir = true,
              });
  ASSERT_TRUE(result) << frontend::DiagnosticsText(result.error());
  llvm::LLVMContext context;
  const auto module = ParseModule(result->llvm_ir, context);
  ASSERT_NE(module, nullptr);
  for (const auto& entry : result->exports) {
    SCOPED_TRACE(entry.name);
    const auto ordinal = std::to_string(entry.function);
    const auto* function = module->getFunction("vela_aot_body_" + ordinal);
    if (function == nullptr) {
      // 小函数可完全内联，检查仍存活的实际发射体。
      function = module->getFunction("vela_aot_entry_" + ordinal);
    }
    ASSERT_NE(function, nullptr);
    const auto invalidates =
        std::ranges::any_of(llvm::instructions(function), [&](const auto& instruction) {
          const auto* store = llvm::dyn_cast<llvm::StoreInst>(&instruction);
          if (store == nullptr ||
              !store->getValueOperand()->getType()->isIntegerTy(
                  runtime::NativeMemoryLayout::kArrayIntegerRangeBits) ||
              store->getMetadata(llvm::LLVMContext::MD_tbaa) !=
                  native::NativeMemoryTag(context, native::MemoryRegion::ArrayIntegerRange)) {
            return false;
          }
          std::int64_t offset = 0;
          llvm::GetPointerBaseWithConstantOffset(store->getPointerOperand(), offset,
                                                 module->getDataLayout());
          return std::cmp_equal(offset, runtime::NativeMemoryLayout::kArrayIntegerRange);
        });
    EXPECT_EQ(invalidates, entry.name != "swap" && entry.name != "appendExisting")
        << result->llvm_ir;
  }
}

TEST(NativeCompilerTest, RetainsFloatingFieldControlBoundariesAndFailurePrefixes) {
  const auto prepared = Prepare(R"(
export class Point { x: double; y: double; }
export func update(values: Point[], initial: double): double {
  if (values.length != 5) { return -99.0; }
  let divisor = initial;
  let total = 0.0;
  for (let round = 0; round < 64; round++) {
    for (let index = 0; index < 4; index++) {
      const first = values[index];
      const second = values[index + 1];
      first.x += 1.0;
      second.x += first.x;
      first.y += second.x * 0.25;
      second.y += first.y;
      total += 1.0 / divisor;
      first.x += 3.0;
      second.x += 4.0;
      divisor -= 0.25;
    }
  }
  return total;
}
)");
  ASSERT_TRUE(prepared.Succeeded()) << frontend::DiagnosticsText(prepared.diagnostics);
  const auto result = Compile(prepared.program, {.exports = {"update"}, .preserve_ir = true});
  ASSERT_TRUE(result.has_value()) << frontend::DiagnosticsText(result.error());
  llvm::LLVMContext context;
  const auto module = ParseModule(result->llvm_ir, context);
  ASSERT_NE(module, nullptr);
  EXPECT_GT(native::test::CountLoopsCalling(*module, runtime::kNativeSafepointSymbol), 0U);
  EXPECT_EQ(result->llvm_ir.find("field.shadow = alloca"), std::string::npos);
}

bool HasPackedFieldChunk(const llvm::Loop& loop) {
  if (loop.getLoopDepth() != 2 || !loop.getSubLoops().empty()) {
    return false;
  }
  // 分块计数和整轮除零检查是向量循环的两个出口。
  llvm::SmallVector<llvm::BasicBlock*> exits;
  loop.getExitingBlocks(exits);
  if (exits.size() != 2) {
    return false;
  }
  bool square_root = false;
  bool divide = false;
  for (const auto* block : loop.blocks()) {
    for (const auto& instruction : *block) {
      if (const auto* load = llvm::dyn_cast<llvm::LoadInst>(&instruction);
          load != nullptr && load->isAtomic()) {
        return false;
      }
      if (!instruction.getType()->isVectorTy()) {
        continue;
      }
      if (const auto* intrinsic = llvm::dyn_cast<llvm::IntrinsicInst>(&instruction)) {
        square_root |= intrinsic->getIntrinsicID() == llvm::Intrinsic::sqrt;
      }
      divide |= instruction.getOpcode() == llvm::Instruction::FDiv;
    }
  }
  return square_root && divide;
}

TEST(NativeCompilerTest, UnrollsFixedFieldLoopsBeforePollingTheEnclosingLoop) {
  const auto prepared = Prepare(R"(
class Point { x: double; y: double; vx: double; vy: double; }
export func update(scale: double): double {
  const values = [Point(x: 1.0, y: 2.0, vx: 0.0, vy: 0.0),
                  Point(x: 3.0, y: 4.0, vx: 0.0, vy: 0.0),
                  Point(x: 5.0, y: 6.0, vx: 0.0, vy: 0.0),
                  Point(x: 7.0, y: 8.0, vx: 0.0, vy: 0.0),
                  Point(x: 9.0, y: 10.0, vx: 0.0, vy: 0.0)];
  for (let round = 0; round < 2051; round++) {
    for (let i = 0; i < 5; i++) {
      const first = values[i];
      for (let j = i + 1; j < 5; j++) {
        const second = values[j];
        const dx = first.x - second.x;
        const dy = first.y - second.y;
        const squared = dx * dx + dy * dy;
        const magnitude = scale / (squared * Math.sqrt(squared));
        first.vx += dx * magnitude; first.vy += dy * magnitude;
        second.vx -= dx * magnitude; second.vy -= dy * magnitude;
      }
    }
    for (const point in values) { point.x += 0.01 * point.vx; point.y += 0.01 * point.vy; }
  }
  return values[0].vx + values[4].vy;
}
)");
  ASSERT_TRUE(prepared.Succeeded()) << frontend::DiagnosticsText(prepared.diagnostics);
  const auto result = Compile(prepared.program, {.exports = {"update"}, .preserve_ir = true});
  ASSERT_TRUE(result.has_value()) << frontend::DiagnosticsText(result.error());
  EXPECT_NE(result->llvm_ir.find("@llvm.sqrt"), std::string::npos);
  EXPECT_EQ(result->llvm_ir.find(" reassoc "), std::string::npos);
  EXPECT_EQ(result->llvm_ir.find(" fast "), std::string::npos);
  llvm::LLVMContext context;
  const auto module = ParseModule(result->llvm_ir, context);
  ASSERT_NE(module, nullptr);
  EXPECT_GT(native::test::CountLoopsCalling(*module, runtime::kNativeSafepointSymbol), 0U);
  if (module->getTargetTriple().getArch() == llvm::Triple::x86_64) {
    bool has_packed_chunk = false;
    WithFunctionLoops(*module, [&](auto&, const auto& loops) {
      has_packed_chunk |= std::ranges::any_of(
          loops.getLoopsInPreorder(), [](const auto* loop) { return HasPackedFieldChunk(*loop); });
    });
    EXPECT_TRUE(has_packed_chunk);
  }
}

TEST(NativeCompilerTest, KeepsUnitFieldUpdatesObservableAtControlBoundaries) {
  const auto prepared = Prepare(R"(
class Box { value: int; }
export func fields(bound: int): int {
  const box = Box(value: 0);
  for (let index = 0; index < bound; index++) { box.value += 1; }
  return box.value;
}
)");
  ASSERT_TRUE(prepared.Succeeded());
  const auto result = Compile(prepared.program, {.exports = {"fields"}, .preserve_ir = true});
  ASSERT_TRUE(result.has_value()) << result.error().front().message;
  llvm::LLVMContext context;
  const auto module = ParseModule(result->llvm_ir, context);
  ASSERT_NE(module, nullptr);
  EXPECT_GT(native::test::CountLoopsCalling(*module, runtime::kNativeSafepointSymbol), 0U);
}

TEST(NativeCompilerTest, PreservesArrayStorageWhenTemporaryValuesAreErasedToDynamic) {
  const auto prepared = Prepare(R"(
export func value(): dynamic { return [1, 2, 3] as dynamic; }
)");
  ASSERT_TRUE(prepared.Succeeded());
  const auto result = Compile(prepared.program, {.exports = {"value"}});
  ASSERT_TRUE(result.has_value()) << result.error().front().message;
  EXPECT_FALSE(result->object.empty());
}

TEST(NativeCompilerTest, ArrayAppendZeroExtendsLengthsBeforeAddressingElements) {
  const auto prepared = Prepare(R"(
export func append(values: int[], value: int): int { return values.push(value); }
)");
  ASSERT_TRUE(prepared.Succeeded());
  const auto result = Compile(
      prepared.program,
      {.optimization = NativeOptimization::None, .exports = {"append"}, .preserve_ir = true});
  ASSERT_TRUE(result.has_value()) << result.error().front().message;
  // uint32 长度的最高位不是符号位；i32 GEP 会将 2 Gi 元素以上的位置符号扩展。
  const auto& text = result->llvm_ir;
  const auto address = text.find("array.element = getelementptr i64,");
  ASSERT_NE(address, std::string::npos);
  const auto line = std::string_view(text).substr(address, text.find('\n', address) - address);
  EXPECT_NE(line.find(", i64 "), std::string_view::npos);
  EXPECT_EQ(line.find(", i32 "), std::string_view::npos);
}

TEST(NativeCompilerTest, CopiesAndSumsReservedIntegerArraysInBoundedSegments) {
  const auto prepared = Prepare(R"(
export func copy(source: int[], size: int): int {
  const values: int[] = [];
  values.reserve(size);
  for (let index = 0; index < size; index++) { values.push(source[index]); }
  let total = 0;
  for (let index = 0; index < size; index++) { total += values[index]; }
  return total;
}
)");
  ASSERT_TRUE(prepared.Succeeded()) << frontend::DiagnosticsText(prepared.diagnostics);
  const auto generated =
      GenerateForTest(prepared.program, "reserved_copy", NativeCodePlacement::Linked);
  ASSERT_TRUE(generated) << frontend::DiagnosticsText(generated.error());
  auto& module = *generated->module;
  EXPECT_FALSE(llvm::verifyModule(module));
  EXPECT_NE(module.getFunction("llvm.memcpy.p0.p0.i64"), nullptr);
  EXPECT_TRUE(std::ranges::any_of(module, [](const llvm::Function& function) {
    return std::ranges::any_of(function, [](const llvm::BasicBlock& block) {
      return block.getName() == "array.sum.ready";
    });
  }));
  EXPECT_NE(module.getFunction(std::string(runtime::kNativeReleaseArrayResultSymbol)), nullptr);
  EXPECT_GT(native::test::CountLoopsCalling(module, runtime::kNativeSafepointSymbol), 0U);
}

TEST(NativeCompilerTest, ExportsOnlyPublicFunctionsFromTheEntryModule) {
  const auto sources = std::to_array<frontend::SourceInput>({
      {.path = "main.vela", .text = "import 'library'; func hidden(): int { return 1; }"},
      {.path = "library.vela", .text = "export func imported(): int { return 2; }"},
  });
  const auto prepared = ir::PrepareParsed(frontend::LoadSources(sources, "main.vela"));
  ASSERT_TRUE(prepared.Succeeded());
  const auto private_export = Compile(prepared.program, {.exports = {"hidden"}});
  ASSERT_FALSE(private_export.has_value());
  EXPECT_NE(private_export.error().front().message.find("public entry-module"), std::string::npos);
  const auto imported_export = Compile(prepared.program, {.exports = {"imported"}});
  ASSERT_FALSE(imported_export.has_value());
}

TEST(NativeCompilerTest, RejectsModuleNamesThatCannotProduceValidCHeaders) {
  const auto prepared = Prepare("export func value(): int { return 42; }");
  ASSERT_TRUE(prepared.Succeeded());
  const auto result =
      Compile(prepared.program, {.module_name = "invalid-module", .exports = {"value"}});
  ASSERT_FALSE(result.has_value());
  EXPECT_NE(result.error().front().message.find("C identifier"), std::string::npos);
}

TEST(NativeCompilerTest, EmitsPrivateAsyncMainAndRejectsCustomHostImports) {
  const auto prepared = Prepare("async func main(): Future<int> { return await 42; }");
  ASSERT_TRUE(prepared.Succeeded());
  const auto result =
      Compile(prepared.program,
              {.exports = {}, .entry_mode = NativeEntryMode::Executable, .preserve_ir = true});
  ASSERT_TRUE(result.has_value()) << result.error().front().message;
  EXPECT_NE(result->llvm_ir.find("define i32 @main()"), std::string::npos);
  EXPECT_NE(result->llvm_ir.find("@vela_native_v1_main"), std::string::npos);
  EXPECT_TRUE(result->exports.empty());

  const auto custom = Prepare("external func host(): int; func main(): int { return host(); }");
  ASSERT_TRUE(custom.Succeeded());
  const auto rejected =
      Compile(custom.program, {.exports = {}, .entry_mode = NativeEntryMode::Executable});
  ASSERT_FALSE(rejected.has_value());
  EXPECT_NE(rejected.error().front().message.find("custom host binding"), std::string::npos);
  EXPECT_TRUE(Compile(custom.program).has_value());
}

TEST(NativeCompilerTest, RemovesUnusedImportsAndRetainsOnlySelectedEntryCode) {
  const auto prepared = Prepare(R"(
external func unused(): int;
func removed(): int { return unused(); }
export func answer(): int { return 42; }
)");
  ASSERT_TRUE(prepared.Succeeded());
  const auto result = Compile(prepared.program, {.exports = {"answer"}, .preserve_ir = true});
  ASSERT_TRUE(result.has_value()) << result.error().front().message;
  ASSERT_EQ(result->program.functions.size(), 1U);
  EXPECT_EQ(result->program.functions.front().name, "answer");
  EXPECT_EQ(result->exports.front().function, 0U);
  llvm::LLVMContext context;
  const auto module = ParseModule(result->llvm_ir, context);
  ASSERT_NE(module, nullptr);
}

}  // namespace
}  // namespace vela::compiler::aot
