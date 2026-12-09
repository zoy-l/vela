#pragma once

#include <cstddef>
#include <span>
#include <string_view>
#include <tuple>

#include <gtest/gtest.h>

#include "base/native_program_mode.h"
#include "compiler/frontend/diagnostic.h"
#include "compiler/frontend/modules/source_loader.h"
#include "compiler/ir/ir.h"
#include "compiler/ir/lowerer.h"
#include "compiler/ir/preparation.h"

namespace vela::ir::test {

inline LoweringResult PrepareWithOptions(std::string_view source,
                                         const PreparationOptions& options) {
  const frontend::SourceInput input{.path = "main.vela", .text = source};
  return PrepareParsed(frontend::LoadSources(std::span(&input, 1), input.path), {}, options);
}

// 所有后端测试经由同一生产加载和准备路径，返回结果拥有后续编译所需的数据。
inline LoweringResult Prepare(std::string_view source) {
  return PrepareWithOptions(source, {});
}

inline LoweringResult LowerBeforeOptimization(std::string_view source, NativeProgramMode mode) {
  return PrepareWithOptions(
      source, {.native_mode = mode, .optimization = PreparationOptimization::Disabled});
}

inline constexpr std::string_view kGenericTypeRefinementSource = R"(
struct Packet { value: int; bump(): void { this.value += 1; } }
class Item {}
enum Choice { first }
func measure<K>(key: K): int {
  const text = key is string;
  if (text) { return key.length; }
  const packet = key is Packet;
  if (packet) { key.value += 1; key.bump(); return key.value; }
  return 0;
}
export func main(): int {
  return measure(42) + measure(true) + measure(42.0) + measure('vela') +
         measure(Choice.first) + measure(Packet(value: 1)) + measure(Item()) + measure<null>(null);
}
)";

// 比较推断与显式标注的降级结果时忽略源码位置，保留执行操作与类型/异常边。
inline auto InstructionOperands(const Instruction& instruction) {
  return std::tie(instruction.opcode, instruction.dst, instruction.lhs, instruction.rhs,
                  instruction.immediate, instruction.index, instruction.handler,
                  instruction.array_type, instruction.field_declaration,
                  instruction.binding_receiver, instruction.completes_construction,
                  instruction.no_normal_return);
}

inline void ExpectEquivalentFunctions(const LoweringResult& expected,
                                      const LoweringResult& actual) {
  ASSERT_TRUE(expected.Succeeded()) << frontend::DiagnosticsText(expected.diagnostics);
  ASSERT_TRUE(actual.Succeeded()) << frontend::DiagnosticsText(actual.diagnostics);
  const auto& expected_functions = expected.program.functions;
  const auto& actual_functions = actual.program.functions;
  ASSERT_EQ(expected_functions.size(), actual_functions.size());
  for (std::size_t index = 0; index < expected_functions.size(); ++index) {
    const auto& left = expected_functions[index];
    const auto& right = actual_functions[index];
    SCOPED_TRACE(left.name);
    EXPECT_EQ(left.name, right.name);
    EXPECT_EQ(std::tie(left.register_count, left.parameter_count),
              std::tie(right.register_count, right.parameter_count));
    ASSERT_EQ(left.instructions.size(), right.instructions.size());
    for (std::size_t position = 0; position < left.instructions.size(); ++position) {
      EXPECT_EQ(InstructionOperands(left.instructions[position]),
                InstructionOperands(right.instructions[position]))
          << position;
    }
  }
}

}  // namespace vela::ir::test
