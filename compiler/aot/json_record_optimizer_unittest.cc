#include <algorithm>
#include <string>
#include <string_view>

#include <gtest/gtest.h>

#include "base/builtin.h"
#include "base/callable.h"
#include "compiler/aot/native_compiler.h"
#include "compiler/frontend/diagnostic.h"
#include "compiler/ir/analysis.h"
#include "compiler/ir/ir.h"
#include "compiler/test_support/preparation_test_support.h"
#include "runtime/native/native_json_view.h"

namespace vela::compiler::aot {
namespace {

constexpr std::string_view kBuildRecords = R"(
  const records: Map<string, dynamic>[] = [];
  for (let index = 0; index < values.length; index++) {
    const record = Map<string, dynamic>();
    record.set('count', values[index]);
    const detail: dynamic[] = [null, '中\n😀', 1.25];
    record.set('detail', detail);
    records.push(record);
  }
)";

bool HasBuiltin(const ir::Program& program, Builtin builtin) {
  return std::ranges::any_of(program.functions, [builtin](const ir::Function& function) {
    return std::ranges::any_of(function.instructions, [builtin](const auto& instruction) {
      return ir::IsBuiltinCall(instruction, builtin);
    });
  });
}

TEST(PrivateJSONResultTest, BorrowsCompleteDiagnosticsAndKeepsConstructorReachability) {
  const auto prepared = ir::test::Prepare(R"(
let calls = 0;
class Item { value: int; constructor { calls++; } }
export func read(source: string): int {
  const result = JSON.safeParse<Item[]>(source);
  if (result.success) { return calls + result.value[0].value; }
  const error = result.error;
  return error.code == 'type_mismatch' && error.path == '$[0].value' &&
      error.expected == 'int' && error.actual == 'bool' && error.offset == 10 ? 42 : 0;
}
)");
  ASSERT_TRUE(prepared.Succeeded()) << frontend::DiagnosticsText(prepared.diagnostics);
  const auto artifact = Compile(prepared.program, {.exports = {"read"}, .preserve_ir = true});
  ASSERT_TRUE(artifact) << frontend::DiagnosticsText(artifact.error());
  EXPECT_TRUE(HasBuiltin(artifact->program, Builtin::JsonPrivateSafeParse));
  EXPECT_TRUE(HasBuiltin(artifact->program, Builtin::JsonPrivateErrorCompare));
  EXPECT_TRUE(std::ranges::any_of(artifact->program.json_decode_plans, [](const auto& plan) {
    return plan.constructor != kInvalidFunctionTarget;
  }));
}

TEST(PrivateJSONResultTest, SharesValidatedConstructorsAcrossDistinctDecodeRoots) {
  const auto prepared = ir::test::Prepare(R"(
class Item { value: int; }
class Other { count: int; }
class Box<T> { value: T; }
export func read(source: string): int {
  const result = JSON.safeParse<Box<Item[]>>(source);
  return result.success ? result.value.value[0].value : 0;
}
export func readOther(source: string): int {
  const auto_result = JSON.safeParse<Other[]>(source);
  return auto_result.success ? auto_result.value[0].count : 0;
}
)");
  ASSERT_TRUE(prepared.Succeeded()) << frontend::DiagnosticsText(prepared.diagnostics);
  const auto artifact =
      Compile(prepared.program, {.exports = {"read", "readOther"}, .preserve_ir = true});
  ASSERT_TRUE(artifact) << frontend::DiagnosticsText(artifact.error());
  EXPECT_TRUE(HasBuiltin(artifact->program, Builtin::JsonPrivateSafeParse));
  EXPECT_TRUE(artifact->llvm_ir.contains("@json.constructors ="));
  EXPECT_FALSE(artifact->llvm_ir.contains("@json.constructors."));
  EXPECT_NE(artifact->llvm_ir.find(".validated_json"), std::string::npos);
}

TEST(PrivateJSONResultTest, KeepsEscapingResultsAndRepeatedParseActivationsManaged) {
  const auto prepared = ir::test::Prepare(R"(
export func escape(source: string): dynamic { return JSON.safeParse<int>(source); }
export func repeat(source: string, count: int): int {
  let total = 0;
  for (let index = 0; index < count; index++) {
    const result = JSON.safeParse<int>(source);
    total += result.success ? result.value : 0;
  }
  return total;
}
)");
  ASSERT_TRUE(prepared.Succeeded()) << frontend::DiagnosticsText(prepared.diagnostics);
  const auto artifact = Compile(prepared.program, {.exports = {"escape", "repeat"}});
  ASSERT_TRUE(artifact) << frontend::DiagnosticsText(artifact.error());
  EXPECT_FALSE(HasBuiltin(artifact->program, Builtin::JsonPrivateSafeParse));
  EXPECT_TRUE(HasBuiltin(artifact->program, Builtin::JsonSafeParse));
}

TEST(PrivateJsonRecordsTest, CompilesIndexedReadsAndReleasesTheirFrameStorage) {
  const auto source =
      "export func read(values: int[], index: int): int {" + std::string(kBuildRecords) + R"(
  const parsed: dynamic[] = JSON.parse(JSON.stringify(records));
  const row = parsed[index];
  const detail: dynamic[] = row.get('detail');
  const text: string = detail[1];
  const count: int = row.get('count');
  return text == '中\n😀' && detail[0] == null && detail[2] == 1.25 ? count + text.length : 0;
}
)";
  const auto prepared = ir::test::Prepare(source);
  ASSERT_TRUE(prepared.Succeeded()) << frontend::DiagnosticsText(prepared.diagnostics);
  const auto artifact = Compile(prepared.program, {.exports = {"read"}, .preserve_ir = true});
  ASSERT_TRUE(artifact) << frontend::DiagnosticsText(artifact.error());
  EXPECT_TRUE(HasBuiltin(artifact->program, Builtin::JsonStringifyIntegerRecords));
  EXPECT_TRUE(HasBuiltin(artifact->program, Builtin::JsonPrivateRead));
  EXPECT_NE(artifact->llvm_ir.find(runtime::kNativeJsonReleaseSymbol), std::string::npos);
}

TEST(PrivateJsonRecordsTest, KeepsEscapingDocumentsAndRecordsInManagedStorage) {
  const auto source = "export func parse(values: int[]): dynamic {" + std::string(kBuildRecords) +
                      R"(
  return JSON.parse(JSON.stringify(records));
}
export func observe(values: int[]): string {
)" + std::string(kBuildRecords) +
                      R"(
  records[0].set('count', 42);
  return JSON.stringify(records);
}
)";
  const auto prepared = ir::test::Prepare(source);
  ASSERT_TRUE(prepared.Succeeded()) << frontend::DiagnosticsText(prepared.diagnostics);
  const auto artifact = Compile(prepared.program, {.exports = {"parse", "observe"}});
  ASSERT_TRUE(artifact) << frontend::DiagnosticsText(artifact.error());
  EXPECT_FALSE(HasBuiltin(artifact->program, Builtin::JsonPrivateParse));
  const auto& functions = artifact->program.functions;
  const auto observed = std::ranges::find(functions, "observe", &ir::Function::name);
  ASSERT_NE(observed, functions.end());
  EXPECT_FALSE(std::ranges::any_of(observed->instructions, [](const auto& instruction) {
    return ir::IsBuiltinCall(instruction, Builtin::JsonStringifyIntegerRecords);
  }));
}

TEST(PrivateJsonRecordsTest, RegistersIntegerStorageForFixedReadsWithNoInputArray) {
  const auto prepared = ir::test::Prepare(R"(
export func read(count: int): int {
  const records: Map<string, dynamic>[] = [];
  for (let index = 0; index < count; index++) {
    const record = Map<string, dynamic>();
    const value = count - index;
    record.set('id', value);
    records.push(record);
  }
  const parsed: dynamic[] = JSON.parse(JSON.stringify(records));
  return parsed[0].get('id') as int;
}
)");
  ASSERT_TRUE(prepared.Succeeded()) << frontend::DiagnosticsText(prepared.diagnostics);
  const auto artifact = Compile(prepared.program, {.exports = {"read"}, .preserve_ir = true});
  ASSERT_TRUE(artifact) << frontend::DiagnosticsText(artifact.error());
  EXPECT_TRUE(HasBuiltin(artifact->program, Builtin::JsonStringifyIntegerRecords));
  EXPECT_TRUE(HasBuiltin(artifact->program, Builtin::JsonPrivateParse));
  EXPECT_FALSE(HasBuiltin(artifact->program, Builtin::DynamicIndexPlace));
  EXPECT_FALSE(HasBuiltin(artifact->program, Builtin::DynamicPlaceResolveCall));
  EXPECT_EQ(artifact->llvm_ir.find(runtime::kNativeJsonIndexSymbol), std::string::npos);
}

TEST(PrivateJsonRecordsTest, KeepsMutableIndexedReceiversInManagedStorage) {
  const auto source = "export func mutate(values: int[]): int {" + std::string(kBuildRecords) + R"(
  const parsed: dynamic[] = JSON.parse(JSON.stringify(records));
  parsed[0].set('count', 42);
  return parsed[0].get('count') as int;
}
)";
  const auto prepared = ir::test::Prepare(source);
  ASSERT_TRUE(prepared.Succeeded()) << frontend::DiagnosticsText(prepared.diagnostics);
  const auto artifact = Compile(prepared.program, {.exports = {"mutate"}});
  ASSERT_TRUE(artifact) << frontend::DiagnosticsText(artifact.error());
  EXPECT_TRUE(HasBuiltin(artifact->program, Builtin::JsonStringifyIntegerRecords));
  EXPECT_FALSE(HasBuiltin(artifact->program, Builtin::JsonPrivateParse));
}

}  // namespace
}  // namespace vela::compiler::aot
