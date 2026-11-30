#include "compiler/aot/native_compiler.h"

#include <string>

#include <gtest/gtest.h>

#include "compiler/async_failure_source.h"
#include "compiler/frontend/diagnostic.h"
#include "compiler/test_support/preparation_test_support.h"
#include "runtime/native/native_symbols.h"

namespace vela::compiler::native {
namespace {

TEST(AsyncScheduleOptimizerTest, FoldsPrivateFailuresWithTheirFullQueuePlan) {
  const auto prepared = ir::test::Prepare(test::kAsyncFailureSource);
  ASSERT_TRUE(prepared.Succeeded()) << frontend::DiagnosticsText(prepared.diagnostics);
  const auto artifact =
      aot::Compile(prepared.program, {.exports = {"calculate"}, .preserve_ir = true});
  ASSERT_TRUE(artifact) << frontend::DiagnosticsText(artifact.error());
  EXPECT_NE(artifact->llvm_ir.find(runtime::kNativeFoldedAsyncSymbol), std::string::npos);
  EXPECT_NE(artifact->llvm_ir.find("async.schedule.plan"), std::string::npos);
}

TEST(AsyncScheduleOptimizerTest, RetainsEffectsCapturesGeneralPayloadsAndUntypedHandlers) {
  for (const auto* body : {
           "let effect = 0; export async func probe(): Future<int> { "
           "try { await forwardingStage(); return 0; } "
           "catch (error: AsyncFailure) { effect++; return 42; } }",
           "export async func probe(): Future<int> { "
           "try { await forwardingStage(); return 0; } catch { return 42; } }",
           "export async func probe(): Future<double> { "
           "try { await forwardingStage(); return 0.0; } "
           "catch (error: AsyncFailure) { return 42.0; } }",
           "export async func probe(): Future<int> { let value = 0; "
           "await Future.microtask(() => value); try { await forwardingStage(); return 0; } "
           "catch (error: AsyncFailure) { return 42; } }",
           "export async func probe(): Future<int> { const first = forwardingStage(); "
           "const second = forwardingStage(); try { await first; await second; return 0; } "
           "catch (error: AsyncFailure) { return 42; } }",
       }) {
    SCOPED_TRACE(body);
    const auto prepared = ir::test::Prepare(std::string(test::kAsyncFailureSource) + body);
    ASSERT_TRUE(prepared.Succeeded()) << frontend::DiagnosticsText(prepared.diagnostics);
    const auto artifact =
        aot::Compile(prepared.program, {.exports = {"probe"}, .preserve_ir = true});
    ASSERT_TRUE(artifact) << frontend::DiagnosticsText(artifact.error());
    EXPECT_EQ(artifact->llvm_ir.find(runtime::kNativeFoldedAsyncSymbol), std::string::npos);
  }
}

TEST(AsyncScheduleOptimizerTest, OmitsPlansForSynchronousCaughtFailures) {
  const auto prepared = ir::test::Prepare(R"(
class Failure { code: int; }
export async func caught(): Future<int> {
  try { throw Failure(code: 42); }
  catch (error: Failure) { return error.code; }
}
)");
  ASSERT_TRUE(prepared.Succeeded()) << frontend::DiagnosticsText(prepared.diagnostics);
  const auto artifact =
      aot::Compile(prepared.program, {.exports = {"caught"}, .preserve_ir = true});
  ASSERT_TRUE(artifact) << frontend::DiagnosticsText(artifact.error());
  EXPECT_EQ(artifact->llvm_ir.find("async.schedule.plan"), std::string::npos);
}

TEST(AsyncScheduleOptimizerTest, FoldsTimeoutOnlyWhenThePrivateSourceStaysPending) {
  struct Case final {
    const char* body;
    bool folded;
  };
  for (const auto& [body, folded] : {
           Case{
               .body = "return await Completer<int>().future.timeout(0, onTimeout: () => 42);",
               .folded = true,
           },
           Case{
               .body = "return await Future.value(7).timeout(0, onTimeout: () => 42);",
               .folded = false,
           },
           Case{
               .body = "const source = Completer<int>(); "
                       "const timed = source.future.timeout(0, onTimeout: () => 42); "
                       "source.complete(7); return await timed;",
               .folded = false,
           },
           Case{
               .body = "return await Completer<int>().future.timeout(1, onTimeout: () => 42);",
               .folded = false,
           },
       }) {
    SCOPED_TRACE(body);
    const auto prepared =
        ir::test::Prepare(std::string("export async func probe(): Future<int> { ") + body + " }");
    ASSERT_TRUE(prepared.Succeeded()) << frontend::DiagnosticsText(prepared.diagnostics);
    const auto artifact =
        aot::Compile(prepared.program, {.exports = {"probe"}, .preserve_ir = true});
    ASSERT_TRUE(artifact) << frontend::DiagnosticsText(artifact.error());
    EXPECT_EQ(artifact->llvm_ir.contains(runtime::kNativeFoldedTimerAsyncSymbol), folded);
  }
}

}  // namespace
}  // namespace vela::compiler::native
