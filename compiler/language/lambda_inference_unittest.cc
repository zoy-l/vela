#include <array>
#include <string_view>

#include "gtest/gtest.h"

#include "compiler/frontend/modules/source_loader.h"
#include "compiler/test_support/execution_expectations.h"
#include "compiler/test_support/preparation_test_support.h"
#include "compiler/test_support/program_test_support.h"
#include "compiler/test_support/test_sources.h"
#include "runtime/isolate/isolate.h"

namespace vela::compiler {
namespace {

TEST(BlockClosureTest, PreservesSignaturesCapturesAndDeferredEvaluationWithBracketMaps) {
  test::ExpectRunAnswer(test::kBlockClosureSource);
}

class LambdaInferenceTest : public testing::TestWithParam<std::string_view> {};

TEST_P(LambdaInferenceTest, ChecksAndExecutesWithPreciseTypesUnderCollectionPressure) {
  test::ExpectRunAnswer(GetParam());
}

INSTANTIATE_TEST_SUITE_P(
    ExpectedTypesAndBodies,
    LambdaInferenceTest,
    testing::Values(
        R"(func identity<T>(value: T): T { return value; }
           func main(): int { return identity({ return 42; })(); })",
        R"(func identity<T>(value: T): T { return value; }
           func main(): int {
             const callbacks = identity([{ return 42; }]); return callbacks[0]();
           })",
        R"(func apply<T>(callbacks: ((int) => T)[]): T { return callbacks[0](7); }
           func main(): int { return apply([{ return 42; }]); })",
        R"(func apply<T>(callbacks: Map<string, (T) => T>): (T) => T {
             const callback = callbacks.get('answer');
             if (callback != null) { return callback; }
             throw Error(message: 'missing callback');
           }
           func main(): int {
             const callback = apply(['answer': { return 42; }]); return callback(7);
           })",
        R"(func make<T>(callback: () => T): T { return callback(); }
           func main(): int { return make<int> { return 42; }; })",
        R"(func make<T>(callback: () => T): T { return callback(); }
           func apply<T>(value: T, callback: (T) => int): int { return callback(value); }
           func main(): int { return apply(make { return 7; }, _value => 42); })",
        R"(func make<T>(callback: ((T) => T)?): ((T) => T)? { return callback; }
           func main(): int {
             const result = make { return 42; };
             return result != null ? result(7) : 0;
           })",
        R"(func main(): int {
             const value = 42;
             const callback: (int) => int = { return value; };
             return callback(7);
           })",
        R"(func apply<T>(callback: (T) => T, value: T): T { return callback(value); }
           func main(): int { return apply({ return 42; }, 7); })",
        R"(func make<T>(callback: (T) => T): (T) => T { return callback; }
           func main(): int { const result = make { return 42; }; return result(7); })",
        R"(func apply<T>(callbacks: ((T) => int)[], value: T): int {
             return callbacks[0](value);
           }
           func main(): int { return apply([{ return 42; }], 'ignored'); })",
        R"(func main(): int { const f = { return 42; }; return f(); })",
        R"(func main(): int {
             const f: (int, string) => int = { return 42; };
             return f(1, 'ignored');
           })",
        R"(func apply(value: int, callback: (int) => int): int { return callback(value); }
           func main(): int { return apply(7) { return 42; }; })",
        R"(func apply(callback: (int, string) => int): int { return callback(7, 'ignored'); }
           func main(): int { return apply { return 42; }; })",
        R"(func main(): int {
             let count = 0;
             const callbacks: ((int) => void)[] = [{ count += 20; }, { count += 22; }];
             callbacks[0](1); callbacks[1](2); return count;
           })",
        R"(class Handler { callback: (int) => int; }
           func main(): int { return Handler(callback: { return 42; }).callback(7); })",
        R"(func make(): (int) => int { return { return 42; }; }
           func main(): int { return make()(7); })",
        R"(func main(): int {
             let total = 0; [1, 2].forEach { total += 21; }; return total;
           })",
        R"(func main(): int {
             const values = [1, 2].map { return 21; };
             return values[0] + values[1];
           })",
        R"(func main(): int { const add: (int, int) => int = (a, b) => a + b; return add(20, 22); })",
        R"(func apply(value: int, operation: (int) => int): int { return operation(value); }
           func main(): int { return apply(operation: x => x * 2, value: 21); })",
        R"(func make(): (int) => (int) => int { return x => y => x + y; }
           func main(): int { return make()(20)(22); })",
        R"(func main(): int { const twice = (x: int) => x * 2; return twice(21); })",
        R"(func main(): int {
             const twice = (x: int) => { if (x > 0) { return x * 2; } return 0; };
             return twice(21);
           })",
        R"(func main(): int {
             let value = 40; const advance = () => { value = value + 2; };
             advance(); const empty = () => {}; empty(); return value;
           })",
        R"(func main(): int {
             let f: (int) => int = x => x;
             f = (x) => x * 2; return f(21);
           })",
        R"(const twice: (int) => int = x => x * 2;
           func main(): int { return twice(21); })",
        R"(class Callback { operation: (int) => int = x => x * 2; }
           func main(): int { return Callback().operation(21); })",
        R"(class Callback { operation: (int) => int; }
           func main(): int { return Callback(operation: x => x * 2).operation(21); })",
        R"(func main(): int {
             const f: ((int) => int)? = x => x * 2;
             if (f != null) { return f(21); } return 0;
           })",
        R"(func main(): int {
             const callbacks: ((int) => int)[] = [x => x + 1, x => x * 2];
             return callbacks[0](20) + callbacks[1](10) + 1;
           })",
        R"(func apply<T>(value: T, operation: (T) => T): T { return operation(value); }
           func main(): int { return apply<int>(21, x => x * 2); })",
        R"(interface Apply { apply(operation: (int) => int): int; }
           class Runner implements Apply {
             apply(operation: (int) => int): int { return operation(21); }
           }
           func main(): int { const runner: Apply = Runner(); return runner.apply(x => x * 2); })",
        R"(func main(): int {
             const optional = (present: bool) => { if (present) { return 42; } return null; };
             const value = optional(true); if (value != null) { return value; } return 0;
           })",
        R"(func main(): int {
             const optional = (present: bool) => { if (!present) { return null; } return 42; };
             const value = optional(true); if (value != null) { return value; } return 0;
           })",
        R"(func main(): int {
             const f: (bool) => int? = flag => { if (flag) { return 42; } return null; };
             const value = f(true); if (value != null) { return value; } return 0;
           })",
        R"(func main(): int {
             const values = [3, 1, 2]; values.sort((left, right) => left - right);
             let total = 0; values.forEach(value => { total = total + value; });
             if (!values.some(value => value == 2) || !values.every(value => value > 0) ||
                 values.findIndex(value => value == 3) != 2) { return 0; }
             const mapped = values.map(value => value * 2);
             return mapped.reduce((sum, value) => sum + value, 24) + total;
           })",
        R"(func main(): int {
             const values = [1, 2, 3];
             const text = values.reduce(callbackFn: (text, value) => text + value, initialValue: '');
             if (text == '123') { return 42; } return 0;
           })",
        R"(func main(): int {
             const values = [1, 2];
             const f = values.reduce((operation, _value) => operation, () => 42);
             return f();
           })",
        R"(func main(): int {
             const callbacks: ((int) => int)[] = [];
             const f: () => ((int) => int)[] = () => [x => x * 2];
             return f()[0](21) + callbacks.length;
           })",
        R"(class Box<T> { value: T; } func main(): int {
             const result: Box<(int) => int> = Box<(int) => int>(value: x => x * 2);
             return result.value(21);
           })"));

class LambdaInferenceErrorTest : public testing::TestWithParam<std::string_view> {};

TEST_P(LambdaInferenceErrorTest, RejectsMissingContextAndInconsistentConstraints) {
  test::ExpectRejectedSource(GetParam());
}

INSTANTIATE_TEST_SUITE_P(
    StaticConstraints,
    LambdaInferenceErrorTest,
    testing::Values(
        "func main(): void { const f: (int) => int = () => 42; }",
        "func main(): void { const f: (int) => int = { print(1); }; }",
        "func main(): void { const f: (int) => int = { return true; }; }",
        "func main(): void { const f: (int) => int = { return value; }; }",
        "func main(): void { const f = {}; f(1); }",
        "func main(): void { const f = x => x; }",
        "func main(): void { const f = (x, y: int) => y; }",
        "func main(): void { const f: (int) => int = (x: string) => x.length; }",
        "func main(): void { const f: (int) => int = x => true; }",
        "func main(): void { const f: (int, int) => int = x => x; }",
        "func main(): void { const f: (int) => int = (x, y) => x; }",
        "func main(): void { const f = (x: int) => { if (x > 0) { return x; } }; }",
        "func main(): void { const f = (x: int) => { if (x > 0) { return 1; } return 1.5; }; }",
        "func main(): void { const f = (x: int) => { if (x > 0) { return; } return 1; }; }",
        "func main(): void { const f: () => int = () => null; }",
        "func main(): void { [1, 2].sort((a, b) => a < b); }",
        "func main(): void { [1, 2].map(x => {}); }",
        "func main(): void { const f = ("));

TEST(LambdaInferenceCodegenTest, ProducesTheSameTypedIRAsExplicitAnnotations) {
  constexpr std::string_view kExplicit = R"(
func main(): int {
  const values = [3, 1, 2]; let total = 0;
  values.sort((left: int, right: int): int => left - right);
  values.forEach((value: int): void => { total = total + value; });
  return values.reduce((sum: int, value: int): int => sum + value, 36);
})";
  constexpr std::string_view kInferred = R"(
func main(): int {
  const values = [3, 1, 2]; let total = 0;
  values.sort((left, right) => left - right);
  values.forEach(value => { total = total + value; });
  return values.reduce((sum, value) => sum + value, 36);
})";
  const auto annotated = ir::test::Prepare(kExplicit);
  const auto inferred = ir::test::Prepare(kInferred);
  ir::test::ExpectEquivalentFunctions(annotated, inferred);
}

TEST(LambdaInferenceTest, GenericTypeTestsRefineInferredCallbackReturnBranches) {
  test::ExpectRunAnswer(R"(
func repeated<K>(key: K): int {
  const omitted = [1, 2].map { return key is string ? key.length : 0; };
  const explicit = [1, 2].map((_value: int) => key is string ? key.length : 0);
  return omitted.reduce((sum, value) => sum + value, 0) +
         explicit.reduce((sum, value) => sum + value, 0);
}
func main(): int { return repeated('vela') + repeated(42) + repeated<null>(null) + 26; }
)");
}

TEST(LambdaInferenceTest, InfersOmittedCallbackReturnsInsideCollectionBranches) {
  test::ExpectRunAnswer(R"(
func run<T>(actions: ((int) => T)[]): T { return actions[0](0); }
func selected(text: string?): int {
  const length = run([text != null ? { return text.length; } : { return 0; }]);
  return length;
}
func main(): int {
  const matched = run([match ('vela') { let value => { return value.length; }, }]);
  const coalesced = run([null ?? { return 34; }]);
  return selected('vela') + matched + coalesced;
}
)");
}

TEST(LambdaInferenceTest, AsyncBlockClosuresIgnoreInputsAndRetainCapturesAcrossSuspension) {
  test::ExpectFutureAnswer(R"(
async func main(): Future<int> {
  let value = 20;
  const callback: (string) => Future<int> = async {
    await sleep(1);
    value += 22;
    return value;
  };
  return await callback('ignored');
}
)",
                           test::kExpectedAnswer);
}

TEST(LambdaInferenceCodegenTest, OmittedInputsHaveTheSameParameterWindowAsExplicitUnusedInputs) {
  const auto explicit_parameters = ir::test::Prepare(R"(
func main(): int {
  const callback: (int, string) => int = (_value: int, _name: string) => { return 42; };
  return callback(7, 'ignored');
}
)");
  const auto omitted_parameters = ir::test::Prepare(R"(
func main(): int {
  const callback: (int, string) => int = { return 42; };
  return callback(7, 'ignored');
}
)");
  ir::test::ExpectEquivalentFunctions(explicit_parameters, omitted_parameters);
}

TEST(LambdaInferenceTest, PropagatesImportedGenericSignaturesIntoCallbacks) {
  const auto sources = std::to_array<frontend::SourceInput>({
      {
          .path = "main.vela",
          .text = R"(import 'library';
        func main(): int { return apply<int>(21, value => value * 2); })",
      },
      {
          .path = "library.vela",
          .text = R"(export func apply<T>(value: T, callback: (T) => T): T {
        return callback(value);
      })",
      },
  });
  runtime::Isolate isolate(1);
  const auto compiled = test::CompileCleanModules(sources, "main.vela", isolate);
  ASSERT_TRUE(compiled) << compiled.error();
  const auto result = test::ExecuteInteger(**compiled);
  ASSERT_TRUE(result) << result.error();
  EXPECT_EQ(*result, 42);
}

}  // namespace
}  // namespace vela::compiler
