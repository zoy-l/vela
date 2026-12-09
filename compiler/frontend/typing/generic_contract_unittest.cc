#include <string_view>
#include <tuple>

#include "gtest/gtest.h"

#include "compiler/frontend/diagnostic.h"
#include "compiler/frontend/generics/specialization.h"
#include "compiler/frontend/syntax/ast.h"
#include "compiler/test_support/checker_test_support.h"

namespace vela::frontend {
namespace {

TEST(GenericTypeTestClassificationTest, SpecializationsRemainUnclassifiedUntilDefinitionsFinish) {
  auto parsed = ParseTestSource(R"(
func matches<T>(value: T): bool { return value is int; }
)");
  ASSERT_TRUE(parsed.diagnostics.empty());
  Specializer specializer(parsed.program);
  ASSERT_TRUE(specializer.Initialize().empty());
  const auto name = specializer.Specialize(
      "matches", {{.name = "int", .location = {}, .arguments = {}, .parameter = {}}}, {},
      Specializer::ApplicationKind::Concrete);
  ASSERT_FALSE(name.empty());
  ASSERT_EQ(specializer.function_count(), 1U);
  const auto& expression = *specializer.function(0).body->statements.front()->expression;
  EXPECT_FALSE(specializer.IsSpecializedTypeTest(expression));
  specializer.MarkGenericTypeTest(expression);
  specializer.FinishTypeTestClassification();
  EXPECT_TRUE(specializer.IsSpecializedTypeTest(expression));
}

class GenericDefinitionTest : public testing::TestWithParam<std::string_view> {};

TEST_P(GenericDefinitionTest, ChecksUnusedDefinitionsByTheirDeclaredCapabilities) {
  const auto result = CheckTestSource(GetParam());
  EXPECT_TRUE(result.diagnostics.empty()) << DiagnosticsText(result.diagnostics);
}

INSTANTIATE_TEST_SUITE_P(
    StaticContracts,
    GenericDefinitionTest,
    testing::Values(
        R"(
class Base {}
class First extends Base {}
class Second extends Base {}
func select(values: dynamic[], flag: bool): Base[] {
  return values.filter(value => {
    if (flag && value is First) { return true; }
    if (value is Second) { return true; }
    if (value is First) { return true; }
    return false;
  });
}
func futures(values: dynamic[], flag: bool): Future<Base>[] {
  return values.filter(value => {
    if (flag && value is Future<Base>) { return true; }
    if (value is Future<First>) { return true; }
    return false;
  });
}
)",
        "import 'sdk:test'; import 'sdk:mock'; "
        "func main(): void { const method = MockFunction1<int, int>(MockSession()); "
        "const result: int = method.function(42); expect(result, 42); }",
        "class User { name: string; } "
        "func decode<T>(source: string): T { return JSON.parse<T>(source); } "
        "func main(): string { const parse = JSON.safeParse<User>; "
        "return parse('{\"name\":\"Vela\"}').value.name; }",
        "func identity<T>(value:T):T{return value;}",
        "interface Reader<E>{read():E;} "
        "func read<T extends Reader<E>,E>(value:T):E{return value.read();}",
        "interface Comparable<T>{compareTo(other:T):int;} "
        "func compare<T extends Comparable<T>>(a:T,b:T):int{return a.compareTo(b);}",
        "func increment<T extends int>(value:T):int{return value+1;}",
        "func size<T extends string>(value:T):int{return value.length;}",
        "func get<T extends int[]>(value:T):int{return value[0];}",
        "func apply<F extends (int)=>int>(operation:F):int{return operation(1);}",
        "func forward<U extends T,T>(value:U):T{return value;}",
        "func same<T extends int>(left:T,right:T):bool{return left==right;}",
        "func same<T>(left:T,right:T?):bool{return left==right;}",
        "func different<T>(left:T,right:T):bool{return left!=right;}",
        "func format<T extends int>(value:T):string{return '${value}';}",
        "func joined<T extends string>(values:T[]):string{return values.join(',');}",
        "func sorted<T extends string>(values:T[]):void{values.sort();}",
        "func absent<T>(value:T):bool{return value==null;}",
        "func length<K>(key:K):int{if(key is string){return key.length;}return 0;}",
        "func absent<K>(key:K):bool{return key is null;}",
        "func matches<K>(value:int):bool{return value is K;}",
        "func matches<K,U>(value:K):bool{return value is U;}",
        "func matches<U extends K,K>(value:U):bool{return value is string;}",
        "class Base{} class Derived extends Base{} "
        "func matches<K extends Base>(value:K):bool{return value is Derived;}",
        "class Base{} class Derived extends Base{} "
        "func matches<U extends K,K extends Base>(value:U):bool{return value is Derived;}",
        "func matches<K extends string?>(value:K):bool{return value is string;}",
        "func text<K extends string>(value:K):string{return value as string;}",
        "class Base{} func narrow<T extends Base>(value:T):T{"
        "if(value is Base){return value;} return value;}",
        "interface Comparable<T>{compareTo(other:T):int;} "
        "class Ordered<T extends Comparable<T>>{value:T;}",
        "interface Reader<T>{read():T;} type Bound<T extends Reader<int>> = T[]; "
        "type Forward<T extends Reader<int>> = Bound<T>;",
        "interface Reader<T>{read():T;} "
        "func read<T extends Reader<int>?>(value:T):int{"
        "if(value!=null){return value.read();} return 0;}",
        "interface Mapper{map<T extends int>(value:T):T;} "
        "class Service implements Mapper{map<U extends int>(value:U):U{return value;}}",
        "type Values<T> = T[]; "
        "interface Mapper{map<T>(value:Values<T>):Values<T>;} "
        "class Service implements Mapper{map<U>(value:U[]):U[]{return value;}}",
        "type Callback<T> = (T?) => T[]; "
        "interface Mapper{map<T>(operation:Callback<T>):Callback<T>;} "
        "class Service implements Mapper{map<U>(operation:(U?)=>U[]):(U?)=>U[]{return operation;}}",
        "class Base{map<T extends int>(value:T):T{return value;}} "
        "class Derived extends Base{override map<U extends int>(value:U):U{return value;}}"));

using InvalidContract = std::tuple<std::string_view, std::string_view>;
class GenericContractErrorTest : public testing::TestWithParam<InvalidContract> {};

TEST_P(GenericContractErrorTest, DiagnosesTheDeclarationOrApplicationBoundary) {
  const auto& [source, message] = GetParam();
  const auto result = CheckTestSource(source);
  EXPECT_FALSE(result.Succeeded());
  bool found = false;
  for (const auto& diagnostic : result.diagnostics) {
    if (diagnostic.message.contains(message)) {
      found = true;
      EXPECT_GT(diagnostic.location.line, 0U);
      EXPECT_GT(diagnostic.location.column, 0U);
    }
  }
  EXPECT_TRUE(found) << "missing diagnostic: " << message;
}

INSTANTIATE_TEST_SUITE_P(
    StaticContracts,
    GenericContractErrorTest,
    testing::Values(
        InvalidContract{"func bad<T>(value:T):int{return value.length;}", "needs an 'extends'"},
        InvalidContract{"func bad<K extends int>(value:K):bool{return value is string;}",
                        "require related types"},
        InvalidContract{"func bad<U extends K,K extends int>(value:U):bool{"
                        "return value is string;}",
                        "require related types"},
        InvalidContract{"func bad<K extends int>():bool{return 'text' is K;}",
                        "require related types"},
        InvalidContract{"func bad<K>(value:K):string{return value as string;}",
                        "require related types"},
        InvalidContract{"func bad<K>(value:K):string{return value as string;} "
                        "func main():string{return bad('vela');}",
                        "require related types"},
        InvalidContract{"func bad<K>(value:int):K{return value as K;}", "require related types"},
        InvalidContract{"func bad<K>(_value:K):bool{return 123 is string;}",
                        "require related types"},
        InvalidContract{"func bad():bool{return 123 is string;}", "require related types"},
        InvalidContract{"func bad<K>(value:K[]):bool{return value is string[];}",
                        "require related types"},
        InvalidContract{"func side():void{} func bad<K>():bool{return side() is K;}",
                        "void is not a value type"},
        InvalidContract{"func bad<K>(value:K):bool{return value is void;}",
                        "void is not a value type"},
        InvalidContract{"func bad<K>(value:K):K{if(false){return value;}return value;}",
                        "unreachable statement"},
        InvalidContract{"type A = B; type B = A;", "cyclic or expanding type alias"},
        InvalidContract{"type A<T> = A<T[]>; func main(value: A<int>): void {}",
                        "type nesting exceeds"},
        InvalidContract{"func bad<T,U>(a:T,b:U):bool{return a==b;}", "needs an 'extends'"},
        InvalidContract{"func bad<T extends int,U extends int>(value:T):U{return value;}",
                        "cannot return"},
        InvalidContract{"class Base{} func bad<T extends Base>():T{return T();}", "is not a value"},
        InvalidContract{"func bad<T extends int>(value:T):T{return 1;}", "cannot return"},
        InvalidContract{"func bad<T extends T>(value:T):T{return value;}", "cyclic bound"},
        InvalidContract{"func bad<T extends U,U extends T>(value:T):T{return value;}",
                        "cyclic bound"},
        InvalidContract{"type Id<T> = T; func bad<T extends Id<T>>(value:T):T{return value;}",
                        "cyclic bound"},
        InvalidContract{"type Maybe<T> = T?; "
                        "func bad<T extends Maybe<U>,U extends T>():void{}",
                        "cyclic bound"},
        InvalidContract{"func bad<T extends dynamic>(value:T):T{return value;}",
                        "dynamic cannot be a generic bound"},
        InvalidContract{"func bad<T extends void>():void{}", "generic bound must be a value type"},
        InvalidContract{"class Bad<T>{value:T; constructor(value:T){}}", "must be initialized"},
        InvalidContract{"interface Reader<T>{read():T;} "
                        "type Bound<T extends Reader<int>> = T[]; type Bad<T> = Bound<T>;",
                        "does not satisfy the bound"},
        InvalidContract{"interface Reader<T>{read():T;} "
                        "func bad<T extends Reader<int>?>(value:T):int{return value.read();}",
                        "nullable receiver"},
        InvalidContract{"func bounded<T extends int>(value:T):T{return value;} "
                        "func use(value:dynamic):void{bounded<dynamic>(value);}",
                        "does not satisfy the bound"},
        InvalidContract{"func bounded<T extends int>(value:T):T{return value;} "
                        "func use(value:int?):void{bounded<int?>(value);}",
                        "does not satisfy the bound"},
        InvalidContract{"interface Reader<T>{read():T;} "
                        "class A implements Reader<int>{read():int{return 1;}} "
                        "class B extends A implements Reader<string>{read():string{return '';}}",
                        "conflicting applications"},
        InvalidContract{"interface Mapper{map<T>(value:T):T;} class Bad implements Mapper{}",
                        "missing generic interface method"},
        InvalidContract{"interface Mapper{map<T>(value:T):T;} "
                        "class Bad implements Mapper{ #map<T>(value:T):T{return value;}}",
                        "missing generic interface method"},
        InvalidContract{"interface Mapper{map<T>(value:T):T;} "
                        "class Bad implements Mapper{map<T extends int>(value:T):T{return value;}}",
                        "generic interface method implementation does not match"},
        InvalidContract{"interface Mapper{map<T>(value:T,step=1):T;} "
                        "class Bad implements Mapper{map<U>(value:U,step:int):U{return value;}}",
                        "generic interface method implementation does not match"},
        InvalidContract{
            "class Base{map<T>(value:T):T{return value;}} "
            "class Bad extends Base{override map<T extends int>(value:T):T{return value;}}",
            "generic override signature or bounds do not match"}));

}  // namespace
}  // namespace vela::frontend
