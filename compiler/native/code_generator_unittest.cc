#include "compiler/native/code_generator.h"

#include <array>
#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>

#include <gtest/gtest.h>

#include <llvm/IR/Function.h>
#include <llvm/IR/InstIterator.h>
#include <llvm/IR/InstrTypes.h>
#include <llvm/IR/Module.h>
#include <llvm/Support/Casting.h>
#include <llvm/Support/CodeGen.h>
#include <llvm/Support/MemoryBuffer.h>
#include <llvm/Target/TargetMachine.h>

#include "base/builtin.h"
#include "base/native_program_mode.h"
#include "base/opcode.h"
#include "compiler/frontend/diagnostic.h"
#include "compiler/native/call_targets.h"
#include "compiler/native/compile_options.h"
#include "compiler/native/escape_analysis.h"
#include "compiler/native/field_access.h"
#include "compiler/native/native_image_data.h"
#include "compiler/native/native_roots.h"
#include "compiler/test_support/preparation_test_support.h"
#include "runtime/native/native_image.h"

namespace vela::compiler::native {
namespace {

TEST(NativeCodeGeneratorTest, OptimizationControlsBothIrAndMachineCodeForEveryPlacement) {
  const auto prepared = ir::test::Prepare("export func answer(): int { return 42; }");
  ASSERT_TRUE(prepared.Succeeded());
  const auto& program = prepared.program;
  const auto calls = PlanNativeCalls(program, NativeCodeTier::Baseline);
  const auto fields = FindFieldTargets(program);
  for (const auto placement : {NativeCodePlacement::Linked, NativeCodePlacement::Dynamic}) {
    for (const auto optimization :
         {NativeOptimization::None, NativeOptimization::Baseline, NativeOptimization::Release}) {
      auto generated =
          Generate(program, calls, fields, "codegen_options", NativeDebugging::Safepoints,
                   NativeCodeTier::Baseline, EscapeOptimization::Enabled, placement, optimization);
      ASSERT_TRUE(generated) << frontend::DiagnosticsText(generated.error());
      auto expected = llvm::CodeGenOptLevel::Default;
      if (optimization == NativeOptimization::None) {
        expected = llvm::CodeGenOptLevel::None;
      } else if (optimization == NativeOptimization::Baseline) {
        expected = llvm::CodeGenOptLevel::Less;
      }
      EXPECT_EQ(generated->machine->getOptLevel(), expected);
      const auto finalized = Finalize(*generated);
      ASSERT_TRUE(finalized) << finalized.error();
      if (optimization == NativeOptimization::Release) {
        expected = llvm::CodeGenOptLevel::Aggressive;
      }
      EXPECT_EQ(generated->machine->getOptLevel(), expected);
      const auto object = EmitObject(*generated);
      ASSERT_TRUE(object) << object.error();
      EXPECT_GT((*object)->getBufferSize(), 0U);
    }
  }
}

TEST(NativeCodeGeneratorTest, BaselinePlanNamesMatchRealDefinitions) {
  auto prepared = ir::test::Prepare(R"(
struct Point { x: int; read(): int { return this.x; } }
class Counter { value: int = 42; read(): int { return this.value; } }
func identity(value: int): int { return value; }
export func reader(): () => int { const counter = Counter(); return () => counter.read(); }
export func answer(): int { const point = Point(x: 42); return identity(point.read()); }
export func decode(source: string): int {
  const result = JSON.safeParse<Counter>(source);
  return result.success ? result.value.value : 0;
}
)");
  ASSERT_TRUE(prepared.Succeeded());
  auto& program = prepared.program;
  program.native_mode = NativeProgramMode::Reloadable;
  const auto plan = PlanBaselineCompilation(program, NativeDebugging::Safepoints,
                                            EscapeOptimization::Enabled, NativeOptimization::None);
  ASSERT_TRUE(plan) << frontend::DiagnosticsText(plan.error());
  for (std::size_t index = 0; index < program.functions.size(); ++index) {
    const auto generated = GenerateBaselineFunction(program, *plan, index);
    ASSERT_TRUE(generated) << frontend::DiagnosticsText(generated.error());
    for (const auto& name : plan->symbols[index].implementations) {
      const auto* function = generated->module->getFunction(name);
      ASSERT_NE(function, nullptr) << name;
      EXPECT_FALSE(function->isDeclaration()) << name;
    }
  }
}

TEST(NativeCodeGeneratorTest, BaselineFunctionRejectsPrivateJSONInstructions) {
  auto prepared = ir::test::Prepare("export func answer(): int { return 42; }");
  ASSERT_TRUE(prepared.Succeeded()) << frontend::DiagnosticsText(prepared.diagnostics);
  auto& program = prepared.program;
  program.native_mode = NativeProgramMode::Reloadable;
  program.functions.front().instructions.push_back({
      .opcode = Opcode::BuiltinCall,
      .index = static_cast<std::uint32_t>(Builtin::JsonPrivateSafeParse),
      .location = {},
  });
  const auto plan = PlanBaselineCompilation(program, NativeDebugging::Safepoints,
                                            EscapeOptimization::Enabled, NativeOptimization::None);
  ASSERT_FALSE(plan);
  EXPECT_NE(frontend::DiagnosticsText(plan.error()).find("Private JSON"), std::string::npos);
}

TEST(NativeCodeGeneratorTest, ScalarFieldFragmentsDoNotCallRuntimeOrClearRecoverySnapshots) {
  const auto prepared =
      ir::test::PrepareWithOptions(R"(
struct Pair { x: double; y: double; }
class Base { position: Pair; }
class Body extends Base {
  velocity: Pair;
  step(dt: double): void {
    this.position.x += this.velocity.x * dt;
    this.position.y += this.velocity.y * dt;
  }
}
export func run(bodies: Body[]): void {
  for (let index = 0; index < bodies.length; index++) { bodies[index].step(0.5); }
}
)",
                                   {.native_mode = NativeProgramMode::Reloadable});
  ASSERT_TRUE(prepared.Succeeded()) << frontend::DiagnosticsText(prepared.diagnostics);
  const auto& program = prepared.program;
  const auto calls = PlanNativeCalls(program, NativeCodeTier::Optimized);
  const auto fields = FindFieldTargets(program);
  const auto generated =
      Generate(program, calls, fields, "scalar_fields", NativeDebugging::Safepoints,
               NativeCodeTier::Optimized, EscapeOptimization::Enabled, NativeCodePlacement::Dynamic,
               NativeOptimization::None);
  ASSERT_TRUE(generated) << frontend::DiagnosticsText(generated.error());
  std::size_t fragments = 0;
  for (const auto& function : *generated->module) {
    if (!function.getName().ends_with("_scalar_field_body")) {
      continue;
    }
    ++fragments;
    ASSERT_FALSE(function.isDeclaration());
    for (const auto& instruction : llvm::instructions(function)) {
      const auto* call = llvm::dyn_cast<llvm::CallBase>(&instruction);
      if (call == nullptr) {
        continue;
      }
      const auto* callee = call->getCalledFunction();
      ASSERT_NE(callee, nullptr);
      EXPECT_TRUE(callee->isIntrinsic()) << callee->getName().str();
      EXPECT_FALSE(callee->getName().starts_with("llvm.memset"));
    }
  }
  EXPECT_EQ(fragments, 1U);
}

TEST(NativeImageCodecTest, RoundTripsEmptyAndLengthDelimitedTextWithEmbeddedNullBytes) {
  const std::string embedded("a\0b", 3);
  const std::string boundary(4095, 'x');
  const std::array strings{
      runtime::NativeStringDescription{
          .bytes = {.data = embedded.data(), .size = embedded.size()},
          .code_points = 3,
      },
      runtime::NativeStringDescription{
          .bytes = {.data = boundary.data(), .size = boundary.size()},
          .code_points = 4095,
      },
      runtime::NativeStringDescription{},
  };
  runtime::NativeImage image;
  image.strings = {.data = strings.data(), .size = strings.size()};
  const auto encoded = EncodeNativeImage(image);
  const auto decoded = DecodeNativeImage(encoded);
  ASSERT_TRUE(decoded) << decoded.error();
  const auto values = (*decoded)->image()->strings.values();
  ASSERT_EQ(values.size(), strings.size());
  for (std::size_t index = 0; index < values.size(); ++index) {
    EXPECT_EQ(values[index].bytes.text(), strings[index].bytes.text());
    EXPECT_EQ(values[index].code_points, strings[index].code_points);
  }
  EXPECT_EQ(EncodeNativeImage(*(*decoded)->image()), encoded);
  for (std::size_t size = 0; size < encoded.size(); ++size) {
    EXPECT_FALSE(DecodeNativeImage(std::span(encoded).first(size)));
  }
}

TEST(NativeImageCodecTest, RejectsIncorrectStringCodePointsAndMalformedUtf8) {
  const std::string malformed(1, static_cast<char>(0x80));
  struct InvalidString final {
    runtime::NativeStringDescription description;
    std::string_view message;
  };
  const std::array descriptions{
      InvalidString{
          .description = {.bytes = {.data = "text", .size = 4}, .code_points = 3},
          .message = "invalid native string",
      },
      InvalidString{
          .description = {.bytes = {.data = malformed.data(), .size = 1}, .code_points = 1},
          .message = "UTF-8",
      },
  };
  for (const auto& [description, message] : descriptions) {
    runtime::NativeImage image;
    image.strings = {.data = &description, .size = 1};
    const auto decoded = DecodeNativeImage(EncodeNativeImage(image));
    ASSERT_FALSE(decoded);
    EXPECT_TRUE(decoded.error().contains(message)) << decoded.error();
  }
}

TEST(NativeImageCodecTest, RetainsPhysicalRecordArrayLayouts) {
  const std::array arrays{
      runtime::NativeArrayDescription{.name = {}, .element = {}, .record_fields = 6},
      runtime::NativeArrayDescription{},
  };
  runtime::NativeImage image;
  image.arrays = {.data = arrays.data(), .size = arrays.size()};
  const auto decoded = DecodeNativeImage(EncodeNativeImage(image));
  ASSERT_TRUE(decoded) << decoded.error();
  const auto restored = (*decoded)->image()->arrays.values();
  ASSERT_EQ(restored.size(), arrays.size());
  EXPECT_EQ(restored[0].record_fields, 6U);
  EXPECT_EQ(restored[1].record_fields, 0U);
}

}  // namespace
}  // namespace vela::compiler::native
