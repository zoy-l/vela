#include "compiler/development/source_session.h"

#include <algorithm>
#include <array>
#include <cstddef>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include <gtest/gtest.h>

#include "base/callable.h"
#include "base/declaration.h"
#include "base/reflection.h"
#include "compiler/frontend/syntax/ast.h"
#include "compiler/ir/ir.h"
#include "compiler/test_support/reflection_test_support.h"

namespace vela::compiler {
namespace {

const ir::Function* Function(const ir::Program& program, std::string_view name) {
  const auto found = std::ranges::find(program.functions, name, &ir::Function::name);
  return found == program.functions.end() ? nullptr : &*found;
}

const ir::Class* Class(const ir::Program& program, std::string_view name) {
  const auto found = std::ranges::find(program.classes, name, &ir::Class::name);
  return found == program.classes.end() ? nullptr : &*found;
}

DeclarationId Field(const CompiledSourceSnapshot& snapshot,
                    const ir::Class& owner,
                    std::string_view name) {
  const auto records = snapshot.identities.records();
  const auto found = std::ranges::find_if(owner.fields, [&](const ir::Class::Field& field) {
    return records[field.declaration.value].key.name == name;
  });
  return found->declaration;
}

TEST(SourceSessionTest, ReflectionReplacementIsTransactionalAndDoesNotRetireExistingDeclarations) {
  SourceSession session("main.vela");
  const auto selection = test::SelectReflection(
      "Counter", {test::SelectMember(frontend::ReflectionMemberKind::Field, "value")});
  const auto first = session.Prepare({
      .changes = {{.path = "main.vela", .text = "class Counter { value: int = 1; }"}},
      .added_roots = {},
      .reflection = std::vector{selection},
  });
  ASSERT_TRUE(first);
  ASSERT_TRUE(session.Commit(*first));
  const auto accepted = session.snapshot();
  const auto field =
      std::ranges::find(accepted->program->reflection_members, "value", &reflection::Member::name);
  ASSERT_NE(field, accepted->program->reflection_members.end());
  const auto identity = field->declaration;
  auto invalid_selection = selection;
  invalid_selection.members.front().name = "missing";
  const auto failed = session.Prepare({
      .base_revision = 1,
      .changes = {},
      .added_roots = {},
      .reflection = std::vector{invalid_selection},
  });
  ASSERT_FALSE(failed);
  EXPECT_EQ(session.snapshot(), accepted);
  const auto withdrawn = session.Prepare({
      .base_revision = 1,
      .changes = {},
      .added_roots = {},
      .reflection = std::vector<frontend::ReflectionSelection>{},
  });
  ASSERT_TRUE(withdrawn);
  ASSERT_TRUE(session.Commit(*withdrawn));
  EXPECT_TRUE(session.snapshot()->reflection.empty());
  EXPECT_TRUE(session.snapshot()->program->reflection_members.empty());
  const auto restored = session.Prepare({
      .base_revision = 2,
      .changes = {},
      .added_roots = {},
      .reflection = std::vector{selection},
  });
  ASSERT_TRUE(restored);
  const auto& members = restored->snapshot().program->reflection_members;
  const auto current = std::ranges::find(members, "value", &reflection::Member::name);
  ASSERT_NE(current, members.end());
  EXPECT_EQ(current->declaration, identity);
  EXPECT_NE(current->flags & reflection::kRegistered, 0U);
}

TEST(SourceSessionTest, PreparingAndDroppingCandidateLeavesTheCommittedSnapshotUntouched) {
  SourceSession session("main.vela");
  const auto baseline = session.snapshot();
  {
    const auto candidate = session.Prepare({
        .changes = {{.path = "main.vela", .text = "func answer(): int { return 42; }"}},
        .added_roots = {},
    });
    ASSERT_TRUE(candidate);
    EXPECT_EQ(candidate->snapshot().revision, 1U);
    EXPECT_EQ(session.snapshot(), baseline);
  }
  EXPECT_EQ(session.snapshot(), baseline);
  EXPECT_TRUE(baseline->identities.records().empty());
}

TEST(SourceSessionTest, ExternalClassesWithoutPublicConstructorsDoNotGainGeneratedOnes) {
  SourceSession session("main.vela");
  const auto candidate = session.Prepare({
      .changes =
          {
              {
                  .path = "main.vela",
                  .text = "external class Counter = 'app.Counter' {} "
                          "export func identity(value: Counter): Counter { return value; }",
              },
          },
      .added_roots = {},
  });
  ASSERT_TRUE(candidate);
  const auto& program = *candidate->snapshot().program;
  EXPECT_NE(Class(program, "Counter"), nullptr);
  EXPECT_NE(Function(program, "identity"), nullptr);
  EXPECT_EQ(Function(program, "Counter.$constructor"), nullptr);
}

TEST(SourceSessionTest, FailedCandidateDoesNotConsumeIdentitiesOrReplaceAcceptedSources) {
  SourceSession session("main.vela");
  const auto first = session.Prepare({
      .changes = {{.path = "main.vela", .text = "func answer(): int { return 40; }"}},
      .added_roots = {},
  });
  ASSERT_TRUE(first);
  ASSERT_TRUE(session.Commit(*first));
  const auto baseline = session.snapshot();
  const auto invalid = session.Prepare({
      .base_revision = 1,
      .changes = {{.path = "main.vela", .text = "func invalid(): int { return true; }"}},
      .added_roots = {},
  });
  ASSERT_FALSE(invalid);
  EXPECT_EQ(invalid.error().status, SourceCandidateStatus::SourceError);
  EXPECT_EQ(session.snapshot(), baseline);
  const auto valid = session.Prepare({
      .base_revision = 1,
      .changes = {{.path = "main.vela", .text = "func answer(): int { return 42; }"}},
      .added_roots = {},
  });
  ASSERT_TRUE(valid);
  const auto* old_function = Function(*baseline->program, "answer");
  const auto* new_function = Function(*valid->snapshot().program, "answer");
  ASSERT_NE(old_function, nullptr);
  ASSERT_NE(new_function, nullptr);
  EXPECT_EQ(old_function->identity.declaration, new_function->identity.declaration);
  EXPECT_EQ(baseline->identities.records().size(), valid->snapshot().identities.records().size());
}

TEST(SourceSessionTest, GenericDefaultTypesParticipateInReloadContracts) {
  SourceSession session("main.vela");
  const auto initial = session.Prepare({
      .changes = {{.path = "main.vela", .text = "func read<T>(_value = 1): int { return 42; }"}},
      .added_roots = {},
  });
  ASSERT_TRUE(initial);
  ASSERT_TRUE(session.Commit(*initial));
  const auto compatible = session.Prepare({
      .base_revision = 1,
      .changes = {{.path = "main.vela", .text = "func read<T>(_value = 2): int { return 42; }"}},
      .added_roots = {},
  });
  EXPECT_TRUE(compatible);
  const auto changed = session.Prepare({
      .base_revision = 1,
      .changes = {{.path = "main.vela", .text = "func read<T>(_value = 2.0): int { return 42; }"}},
      .added_roots = {},
  });
  ASSERT_FALSE(changed);
  EXPECT_EQ(changed.error().status, SourceCandidateStatus::RequiresReload);
}

TEST(SourceSessionTest, GenericContractChangesAreReportedBeforeRetainedSpecializationRequests) {
  SourceSession session("main.vela");
  const auto first = session.Prepare({
      .changes =
          {
              {
                  .path = "main.vela",
                  .text = "class Box<T> { value: int = 42; } "
                          "func read<T>(value: T): int { return 42; } "
                          "func main(): int { return read<Box<int>>(Box<int>()); }",
              },
          },
      .added_roots = {},
  });
  ASSERT_TRUE(first);
  ASSERT_TRUE(session.Commit(*first));
  const auto* specialized = Function(*first->snapshot().program, "read<Box<int>>");
  ASSERT_NE(specialized, nullptr);
  const std::array retained{specialized->identity.declaration};
  for (const auto& source : std::array<std::string, 3>{
           "class Box<T> { value: int = 42; } func read<T,U>(value: T): int { return 42; }",
           "class Box<T,U> { value: int = 42; } func read<T>(value: T): int { return 42; }",
           "func read<T>(value: T): int { return 42; }",
       }) {
    const auto rejected = session.Prepare(
        {.base_revision = 1, .changes = {{.path = "main.vela", .text = source}}, .added_roots = {}},
        retained);
    ASSERT_FALSE(rejected);
    EXPECT_EQ(rejected.error().status, SourceCandidateStatus::RequiresReload);
    EXPECT_NE(rejected.error().declaration, DeclarationId{});
    EXPECT_EQ(session.snapshot()->revision, 1U);
  }
}

TEST(SourceSessionTest, UninstantiatedBoundsAndMethodSignaturesRequireReloadWhenTheyChange) {
  struct Scenario final {
    std::string_view before;
    std::string_view after;
  };
  for (const auto& scenario : std::array{
           Scenario{
               .before = "func read<T extends int>(value: T): T { return value; }",
               .after = "func read<T extends double>(value: T): T { return value; }",
           },
           Scenario{
               .before =
                   "type Bound = int; func read<T extends Bound>(value: T): T { return value; }",
               .after =
                   "type Bound = double; func read<T extends Bound>(value: T): T { return value; }",
           },
           Scenario{
               .before = "class Box<A> { map<T extends int>(value: T): T { return value; } }",
               .after = "class Box<A> { map<T extends double>(value: T): T { return value; } }",
           },
           Scenario{
               .before = "class Box<A> { map<T>(value: T): T { return value; } }",
               .after = "class Box<A> { map<T,U>(value: T): T { return value; } }",
           },
           Scenario{
               .before = "interface Mapper<A> { map<T>(): T[]; }",
               .after = "interface Mapper<A> { map<T>(): T?; }",
           },
           Scenario{
               .before = "interface Reader<T> { read(_count = 1): T; }",
               .after = "interface Reader<T> { read(_count = 1.0): T; }",
           },
           Scenario{
               .before = "class Box<A> { map<T>(_count = 1): int { return 42; } }",
               .after = "class Box<A> { map<T>(_count = 1.0): int { return 42; } }",
           },
           Scenario{
               .before = "interface Reader<T> { read(): T; }",
               .after = "interface Reader<T> { read(): int; }",
           },
           Scenario{
               .before = "func read<T>(value: T): T { return value; }",
               .after = "func read<T>(value: T): T[] { return [value]; }",
           },
       }) {
    SCOPED_TRACE(scenario.after);
    SourceSession session("main.vela");
    const auto first = session.Prepare({
        .changes = {{.path = "main.vela", .text = std::string(scenario.before)}},
        .added_roots = {},
    });
    ASSERT_TRUE(first);
    ASSERT_TRUE(session.Commit(*first));
    const auto changed = session.Prepare({
        .base_revision = 1,
        .changes = {{.path = "main.vela", .text = std::string(scenario.after)}},
        .added_roots = {},
    });
    ASSERT_FALSE(changed);
    EXPECT_EQ(changed.error().status, SourceCandidateStatus::RequiresReload);
    EXPECT_NE(changed.error().declaration, DeclarationId{});
  }
}

TEST(SourceSessionTest, AlphaRenamesAndTransparentBoundsPreserveMethodContractsAndApplications) {
  SourceSession session("main.vela");
  const auto first = session.Prepare({
      .changes =
          {
              {
                  .path = "main.vela",
                  .text = R"(
interface Reader<A> { read(): A; }
type View<X> = Reader<X>;
class Item implements Reader<int> { read(): int { return 42; } }
class Box<A> { map<B extends View<A>>(value: B): A { return value.read(); } }
func read<T extends View<int>>(value: T): int { return value.read(); }
func main(): int { return Box<int>().map(Item()) + read(Item()); }
)",
              },
          },
      .added_roots = {},
  });
  ASSERT_TRUE(first);
  ASSERT_TRUE(session.Commit(*first));
  const auto* method = Function(*first->snapshot().program, "Box<int>.map<Item>");
  ASSERT_NE(method, nullptr);
  const std::array retained{method->identity.declaration};
  const auto renamed = session.Prepare(
      {
          .base_revision = 1,
          .changes =
              {
                  {
                      .path = "main.vela",
                      .text = R"(
interface Reader<X> { read(): X; }
type View<Y> = Reader<Y>;
class Item implements Reader<int> { read(): int { return 42; } }
class Box<X> { map<Y extends Reader<X>>(value: Y): X { return value.read(); } }
func read<R extends Reader<int>>(value: R): int { return value.read(); }
)",
                  },
              },
          .added_roots = {},
      },
      retained);
  ASSERT_TRUE(renamed);
  const auto* current = Function(*renamed->snapshot().program, "Box<int>.map<Item>");
  ASSERT_NE(current, nullptr);
  EXPECT_EQ(current->identity.declaration, method->identity.declaration);
}

TEST(SourceSessionTest, StaleAndForeignCandidatesCannotPublishIntoAnotherBaseline) {
  SourceSession session("main.vela");
  SourceSession other("main.vela");
  const SourceUpdate update{
      .changes = {{.path = "main.vela", .text = "func answer(): int { return 42; }"}},
      .added_roots = {},
  };
  const auto first = session.Prepare(update);
  const auto competing = session.Prepare(update);
  ASSERT_TRUE(first);
  ASSERT_TRUE(competing);
  const auto foreign = other.Commit(*first);
  ASSERT_FALSE(foreign);
  EXPECT_EQ(foreign.error(), SourceCommitStatus::DifferentSession);
  ASSERT_TRUE(session.Commit(*first));
  const auto stale = session.Commit(*competing);
  ASSERT_FALSE(stale);
  EXPECT_EQ(stale.error(), SourceCommitStatus::Stale);
  const auto stale_input = session.Prepare(update);
  ASSERT_FALSE(stale_input);
  EXPECT_EQ(stale_input.error().status, SourceCandidateStatus::Stale);
}

TEST(SourceSessionTest, ReorderedAndInheritedFieldsKeepTheirDeclarationIdentities) {
  SourceSession session("main.vela");
  const auto first = session.Prepare({
      .changes =
          {
              {
                  .path = "main.vela",
                  .text = "class Base { first: int = 1; } class Child extends Base { second: int = "
                          "2; }",
              },
          },
      .added_roots = {},
  });
  ASSERT_TRUE(first);
  ASSERT_TRUE(session.Commit(*first));
  const auto old_snapshot = session.snapshot();
  const auto next = session.Prepare({
      .base_revision = 1,
      .changes =
          {
              {
                  .path = "main.vela",
                  .text = "class Base { added: int = 3; first: int = 1; } "
                          "class Child extends Base { second: int = 2; }",
              },
          },
      .added_roots = {},
  });
  ASSERT_TRUE(next);
  const auto* before = Class(*old_snapshot->program, "Child");
  const auto* after = Class(*next->snapshot().program, "Child");
  ASSERT_NE(before, nullptr);
  ASSERT_NE(after, nullptr);
  EXPECT_EQ(before->declaration, after->declaration);
  EXPECT_EQ(Field(*old_snapshot, *before, "first"), Field(next->snapshot(), *after, "first"));
  EXPECT_EQ(Field(*old_snapshot, *before, "second"), Field(next->snapshot(), *after, "second"));
  const auto* base = Class(*next->snapshot().program, "Base");
  ASSERT_NE(base, nullptr);
  EXPECT_EQ(Field(next->snapshot(), *base, "added"), Field(next->snapshot(), *after, "added"));
}

TEST(SourceSessionTest, DeletedAndReintroducedDeclarationsNeverReuseTheirOldIdentity) {
  SourceSession session("main.vela");
  const auto first = session.Prepare({
      .changes = {{.path = "main.vela", .text = "func target(): int { return 1; }"}},
      .added_roots = {},
  });
  ASSERT_TRUE(first);
  const auto* target = Function(*first->snapshot().program, "target");
  ASSERT_NE(target, nullptr);
  const auto original = target->identity.declaration;
  ASSERT_TRUE(session.Commit(*first));
  const auto removed = session.Prepare({
      .base_revision = 1,
      .changes = {{.path = "main.vela", .text = ""}},
      .added_roots = {},
  });
  ASSERT_TRUE(removed);
  ASSERT_TRUE(session.Commit(*removed));
  EXPECT_TRUE(session.snapshot()
                  ->identities.records()
                  .subspan(static_cast<std::size_t>(original.value))
                  .front()
                  .retired);
  const auto restored = session.Prepare({
      .base_revision = 2,
      .changes = {{.path = "main.vela", .text = "func target(): int { return 2; }"}},
      .added_roots = {},
  });
  ASSERT_TRUE(restored);
  const auto* replacement = Function(*restored->snapshot().program, "target");
  ASSERT_NE(replacement, nullptr);
  EXPECT_NE(replacement->identity.declaration, original);
}

TEST(SourceSessionTest, PrimitiveGenericArgumentsAreIndependentOfBuiltinNamespaceLoading) {
  SourceSession session("main.vela");
  const auto first = session.Prepare({
      .changes =
          {
              {
                  .path = "main.vela",
                  .text = "func same<T>(value: T): T { return value; } "
                          "func main(): int { return same<int>(42); }",
              },
          },
      .added_roots = {},
  });
  ASSERT_TRUE(first);
  ASSERT_TRUE(session.Commit(*first));
  const auto next = session.Prepare({
      .base_revision = 1,
      .changes =
          {
              {
                  .path = "main.vela",
                  .text = "func same<T>(value: T): T { return value; } "
                          "func main(): int { return same<int>(int.parse('42')); }",
              },
          },
      .added_roots = {},
  });
  ASSERT_TRUE(next);
  const auto* before = Function(*first->snapshot().program, "same<int>");
  const auto* after = Function(*next->snapshot().program, "same<int>");
  ASSERT_NE(before, nullptr);
  ASSERT_NE(after, nullptr);
  EXPECT_EQ(before->identity.declaration, after->identity.declaration);
}

TEST(SourceSessionTest, ImportAliasesAndLoadOrderDoNotChangeNominalSpecializationIdentities) {
  SourceSession session("main.vela");
  const auto first = session.Prepare({
      .changes =
          {
              {
                  .path = "main.vela",
                  .text = "import 'box.vela' as boxes; import 'other.vela' as other; "
                          "func same<T>(value: T): T { return value; } "
                          "func main(): int { return same<boxes.Box>(boxes.Box()).value + "
                          "other.zero(); }",
              },
              {.path = "box.vela", .text = "export class Box { value: int = 42; }"},
              {.path = "other.vela", .text = "export func zero(): int { return 0; }"},
          },
      .added_roots = {},
  });
  ASSERT_TRUE(first);
  ASSERT_TRUE(session.Commit(*first));
  const auto next = session.Prepare({
      .base_revision = 1,
      .changes =
          {
              {
                  .path = "main.vela",
                  .text =
                      "import 'other.vela' as unused; import './nested/../box.vela' as renamed; "
                      "func same<T>(value: T): T { return value; } "
                      "func main(): int { return same<renamed.Box>(renamed.Box()).value; }",
              },
          },
      .added_roots = {},
  });
  ASSERT_TRUE(next);
  const auto specialized = [](const ir::Function& function) {
    return function.name.starts_with("same<");
  };
  const auto& before = first->snapshot().program->functions;
  const auto& after = next->snapshot().program->functions;
  const auto old_function = std::ranges::find_if(before, specialized);
  const auto new_function = std::ranges::find_if(after, specialized);
  ASSERT_NE(old_function, before.end());
  ASSERT_NE(new_function, after.end());
  EXPECT_EQ(old_function->name, new_function->name);
  EXPECT_EQ(old_function->identity.declaration, new_function->identity.declaration);
}

TEST(SourceSessionTest, UninstantiatedGenericDeclarationsKeepIdentitiesWithoutEmittingOldBodies) {
  SourceSession session("main.vela");
  const std::string declarations =
      "func same<T>(value: T): T { return value; } "
      "class Box<T> { value: T; count: int = 1; read(): T { return this.value; } } ";
  const std::string use = "func main(): int { return same<int>(Box<int>(value: 42).read()); }";
  const auto first = session.Prepare({
      .changes = {{.path = "main.vela", .text = declarations + use}},
      .added_roots = {},
  });
  ASSERT_TRUE(first);
  ASSERT_TRUE(session.Commit(*first));
  const auto absent = session.Prepare({
      .base_revision = 1,
      .changes = {{.path = "main.vela", .text = declarations + "func main(): int { return 0; }"}},
      .added_roots = {},
  });
  ASSERT_TRUE(absent);
  EXPECT_EQ(Function(*absent->snapshot().program, "same<int>"), nullptr);
  EXPECT_EQ(Class(*absent->snapshot().program, "Box<int>"), nullptr);
  ASSERT_TRUE(session.Commit(*absent));
  const auto restored = session.Prepare({
      .base_revision = 2,
      .changes = {{.path = "main.vela", .text = declarations + use}},
      .added_roots = {},
  });
  ASSERT_TRUE(restored);
  const auto& before = first->snapshot().identities.records();
  const auto& after = restored->snapshot().identities.records();
  ASSERT_EQ(before.size(), after.size());
  for (std::size_t index = 0; index < before.size(); ++index) {
    const auto& previous = before.subspan(index).front();
    const auto& current = after.subspan(index).front();
    EXPECT_EQ(previous.key, current.key);
    EXPECT_FALSE(current.retired);
  }
}

TEST(SourceSessionTest, RetainedGenericMembersRegenerateOnlyTheirRequiredSpecializations) {
  SourceSession session("main.vela");
  const std::string declarations = "class Box<T> { value: T; read(): T { return this.value; } } ";
  const auto first = session.Prepare({
      .changes =
          {
              {
                  .path = "main.vela",
                  .text = declarations +
                          "func main(): int { return Box<int>(value: 42).read(); } "
                          "func other(): string { return Box<string>(value: 'unused').read(); }",
              },
          },
      .added_roots = {},
  });
  ASSERT_TRUE(first);
  ASSERT_TRUE(session.Commit(*first));
  const auto* method = Function(*first->snapshot().program, "Box<int>.read");
  ASSERT_NE(method, nullptr);
  const std::array retained{method->identity.declaration};
  const auto next = session.Prepare(
      {
          .base_revision = 1,
          .changes =
              {
                  {
                      .path = "main.vela",
                      .text = declarations + "func main(): int { return 0; }",
                  },
              },
          .added_roots = {},
      },
      retained);
  ASSERT_TRUE(next);
  const auto* current = Function(*next->snapshot().program, "Box<int>.read");
  ASSERT_NE(current, nullptr);
  EXPECT_EQ(current->identity.declaration, method->identity.declaration);
  EXPECT_EQ(Class(*next->snapshot().program, "Box<string>"), nullptr);
}

TEST(SourceSessionTest, RetainedGenericTypeTestsKeepDefinitionOriginsWhenCallersDisappear) {
  SourceSession session("main.vela");
  const std::string declarations =
      "func length<K>(key:K):int{return key is string ? key.length : 0;} ";
  const auto first = session.Prepare({
      .changes =
          {
              {
                  .path = "main.vela",
                  .text = declarations + "func main():int{return length(42);}",
              },
          },
      .added_roots = {},
  });
  ASSERT_TRUE(first);
  ASSERT_TRUE(session.Commit(*first));
  const auto* function = Function(*first->snapshot().program, "length<int>");
  ASSERT_NE(function, nullptr);
  const std::array retained{function->identity.declaration};
  const auto next = session.Prepare(
      {
          .base_revision = 1,
          .changes = {{.path = "main.vela", .text = declarations + "func main():int{return 42;}"}},
          .added_roots = {},
      },
      retained);
  ASSERT_TRUE(next);
  const auto* current = Function(*next->snapshot().program, "length<int>");
  ASSERT_NE(current, nullptr);
  EXPECT_EQ(current->identity.declaration, function->identity.declaration);
  EXPECT_EQ(current->identity.revision, 2U);
}

TEST(SourceSessionTest, RetainedNestedTypeArgumentsRebindAcrossAliasesAndRemovedImports) {
  SourceSession session("main.vela");
  const auto first = session.Prepare({
      .changes =
          {
              {
                  .path = "main.vela",
                  .text = "import 'types.vela' as old; import 'generic.vela' as generic; "
                          "func main(): int { return generic.count<old.Box<old.Item?>[]>([]); }",
              },
              {
                  .path = "types.vela",
                  .text = "export class Item {} export class Box<T> { value: T; }",
              },
              {.path = "generic.vela", .text = "export func count<T>(value: T): int { return 1; }"},
          },
      .added_roots = {},
  });
  ASSERT_TRUE(first);
  ASSERT_TRUE(session.Commit(*first));
  const auto& functions = first->snapshot().program->functions;
  const auto target = std::ranges::find_if(functions, [](const auto& function) {
    return function.name.find(".count<") != std::string::npos;
  });
  ASSERT_NE(target, functions.end());
  const std::array retained{target->identity.declaration};
  const auto next = session.Prepare(
      {
          .base_revision = 1,
          .changes =
              {
                  {
                      .path = "main.vela",
                      .text = "import 'types.vela' as renamed; func main(): int { return 0; }",
                  },
              },
          .added_roots = {},
      },
      retained);
  ASSERT_TRUE(next);
  const auto& updated = next->snapshot().program->functions;
  const auto current = std::ranges::find_if(updated, [&](const auto& function) {
    return function.identity.declaration == target->identity.declaration;
  });
  ASSERT_NE(current, updated.end());
  EXPECT_EQ(current->identity.revision, 2U);
}

TEST(SourceSessionTest, RetainedMethodApplicationsKeepOwnerAndMethodArgumentsSeparate) {
  SourceSession session("main.vela");
  const std::string declarations = R"(
class Box<T> {
  identity<U>(value: U): U { return value; }
  static copy<U>(value: U): U { return value; }
}
)";
  const auto first = session.Prepare({
      .changes =
          {
              {
                  .path = "main.vela",
                  .text = declarations + R"(
func main(): int { return Box<string>().identity(20) + Box<string>.copy(22); }
func unused(): string { return Box<int>().identity('unused'); }
)",
              },
          },
      .added_roots = {},
  });
  ASSERT_TRUE(first);
  ASSERT_TRUE(session.Commit(*first));
  const auto* identity = Function(*first->snapshot().program, "Box<string>.identity<int>");
  const auto* copy = Function(*first->snapshot().program, "Box<string>.copy<int>");
  ASSERT_NE(identity, nullptr);
  ASSERT_NE(copy, nullptr);
  const std::array retained{identity->identity.declaration, copy->identity.declaration};
  const auto next = session.Prepare(
      {
          .base_revision = 1,
          .changes = {{.path = "main.vela", .text = declarations}},
          .added_roots = {},
      },
      retained);
  ASSERT_TRUE(next);
  const auto* current = Function(*next->snapshot().program, "Box<string>.identity<int>");
  const auto* static_current = Function(*next->snapshot().program, "Box<string>.copy<int>");
  ASSERT_NE(current, nullptr);
  ASSERT_NE(static_current, nullptr);
  EXPECT_EQ(current->identity.declaration, identity->identity.declaration);
  EXPECT_EQ(static_current->identity.declaration, copy->identity.declaration);
  EXPECT_EQ(Class(*next->snapshot().program, "Box<int>"), nullptr);
}

TEST(SourceSessionTest, RetainedGenericSelectorsRebuildEveryRetainedImplementation) {
  SourceSession session("main.vela");
  const std::string declarations = R"(
interface Mapper<T> { map<U>(value: U, operation: (U) => T): T; }
class Implementation<T> implements Mapper<T> {
  map<U>(value: U, operation: (U) => T): T { return operation(value); }
}
)";
  const auto first = session.Prepare({
      .changes =
          {
              {
                  .path = "main.vela",
                  .text = declarations + R"(
func main(): int {
  const mapper: Mapper<int> = Implementation<int>();
  return mapper.map('42', value => int.parse(value));
}
)",
              },
          },
      .added_roots = {},
  });
  ASSERT_TRUE(first);
  ASSERT_TRUE(session.Commit(*first));
  const auto& before = *first->snapshot().program;
  ASSERT_FALSE(before.selector_declarations.empty());
  const auto selector = before.selector_declarations.front();
  const auto* owner = Class(before, "Implementation<int>");
  ASSERT_NE(owner, nullptr);
  const std::array retained{selector, owner->declaration};
  const auto next = session.Prepare(
      {
          .base_revision = 1,
          .changes = {{.path = "main.vela", .text = declarations}},
          .added_roots = {},
      },
      retained);
  ASSERT_TRUE(next);
  const auto& after = *next->snapshot().program;
  ASSERT_EQ(after.selector_declarations.size(), before.selector_declarations.size());
  const auto* implementation = Function(after, "Implementation<int>.map<string>");
  ASSERT_NE(implementation, nullptr);
  const auto* current_owner = Class(after, "Implementation<int>");
  ASSERT_NE(current_owner, nullptr);
  ASSERT_EQ(current_owner->dispatch_targets.size(), after.selector_declarations.size());
  for (const auto identity : before.selector_declarations) {
    const auto found = std::ranges::find(after.selector_declarations, identity);
    ASSERT_NE(found, after.selector_declarations.end());
    const auto index = static_cast<std::size_t>(found - after.selector_declarations.begin());
    EXPECT_NE(current_owner->dispatch_targets[index], kInvalidFunctionTarget);
  }
}

TEST(SourceSessionTest, AcceptedSyntaxIsReusedAndDeletedModulesCannotBeLoadedFromTheCache) {
  SourceSession session("main.vela");
  const auto first = session.Prepare({
      .changes =
          {
              {
                  .path = "main.vela",
                  .text = "import 'library.vela' as lib; func main(): int { return lib.answer(); }",
              },
              {.path = "library.vela", .text = "export func answer(): int { return 42; }"},
          },
      .added_roots = {},
  });
  ASSERT_TRUE(first);
  ASSERT_TRUE(session.Commit(*first));
  const auto syntax = first->snapshot().modules.sources.at("library.vela");
  const auto edited = session.Prepare({
      .base_revision = 1,
      .changes =
          {
              {
                  .path = "main.vela",
                  .text =
                      "import 'library.vela' as lib; func main(): int { return lib.answer() + 1; }",
              },
          },
      .added_roots = {},
  });
  ASSERT_TRUE(edited);
  EXPECT_EQ(edited->snapshot().modules.sources.at("library.vela"), syntax);
  const auto deleted = session.Prepare({
      .base_revision = 1,
      .changes = {{.path = "library.vela", .text = std::nullopt}},
      .added_roots = {},
  });
  ASSERT_FALSE(deleted);
  EXPECT_EQ(session.snapshot()->modules.sources.at("library.vela"), syntax);
}

TEST(SourceSessionTest, DeletingUninstantiatedTemplateMembersRetiresTheirConcreteIdentities) {
  SourceSession session("main.vela");
  const std::string use = "func main(): int { return Box<int>(value: 42).read(); }";
  const std::string initial =
      "class Box<T> { value: T; count: int = 1; read(): T { return this.value; } } ";
  const auto first = session.Prepare({
      .changes = {{.path = "main.vela", .text = initial + use}},
      .added_roots = {},
  });
  ASSERT_TRUE(first);
  ASSERT_TRUE(session.Commit(*first));
  const auto* old_class = Class(*first->snapshot().program, "Box<int>");
  const auto* old_method = Function(*first->snapshot().program, "Box<int>.read");
  ASSERT_NE(old_class, nullptr);
  ASSERT_NE(old_method, nullptr);
  const auto removed_field = Field(first->snapshot(), *old_class, "count");
  const auto removed_method = old_method->identity.declaration;
  const auto removed = session.Prepare({
      .base_revision = 1,
      .changes =
          {
              {
                  .path = "main.vela",
                  .text = "class Box<T> { value: T; } func main(): int { return 0; }",
              },
          },
      .added_roots = {},
  });
  ASSERT_TRUE(removed);
  ASSERT_TRUE(session.Commit(*removed));
  const auto restored = session.Prepare({
      .base_revision = 2,
      .changes = {{.path = "main.vela", .text = initial + use}},
      .added_roots = {},
  });
  ASSERT_TRUE(restored);
  const auto* new_class = Class(*restored->snapshot().program, "Box<int>");
  const auto* new_method = Function(*restored->snapshot().program, "Box<int>.read");
  ASSERT_NE(new_class, nullptr);
  ASSERT_NE(new_method, nullptr);
  EXPECT_EQ(new_class->declaration, old_class->declaration);
  EXPECT_EQ(Field(restored->snapshot(), *new_class, "value"),
            Field(first->snapshot(), *old_class, "value"));
  EXPECT_NE(Field(restored->snapshot(), *new_class, "count"), removed_field);
  EXPECT_NE(new_method->identity.declaration, removed_method);
}

TEST(SourceSessionTest, CompactGlobalAndSelectorIndexesMapToStableDeclarationsAfterReordering) {
  SourceSession session("main.vela");
  const auto first = session.Prepare({
      .changes =
          {
              {
                  .path = "main.vela",
                  .text =
                      "let first = 40; let second = 2; "
                      "interface Reader { first(): int; second(): int; } "
                      "func read(value: Reader): int { return value.first() + value.second(); }",
              },
          },
      .added_roots = {},
  });
  ASSERT_TRUE(first);
  ASSERT_TRUE(session.Commit(*first));
  const auto next = session.Prepare({
      .base_revision = 1,
      .changes =
          {
              {
                  .path = "main.vela",
                  .text =
                      "let second = 2; let added = 0; let first = 40; "
                      "interface Reader { second(): int; first(): int; } "
                      "func read(value: Reader): int { return value.second() + value.first(); }",
              },
          },
      .added_roots = {},
  });
  ASSERT_TRUE(next);
  const auto& before = *first->snapshot().program;
  const auto& after = *next->snapshot().program;
  ASSERT_EQ(before.global_declarations.size(), 2U);
  ASSERT_EQ(after.global_declarations.size(), 3U);
  EXPECT_EQ(before.global_declarations.front(), after.global_declarations.at(2));
  EXPECT_EQ(before.global_declarations.at(1), after.global_declarations.front());
  ASSERT_EQ(before.selector_declarations.size(), 2U);
  ASSERT_EQ(after.selector_declarations.size(), 2U);
  EXPECT_EQ(before.selector_declarations.front(), after.selector_declarations.at(1));
  EXPECT_EQ(before.selector_declarations.at(1), after.selector_declarations.front());
}

TEST(SourceSessionTest, NewRootsAreCheckedEvenWhenNoPreviousModuleImportsThem) {
  SourceSession session("main.vela");
  const auto rejected = session.Prepare({
      .changes =
          {
              {.path = "main.vela", .text = ""},
              {.path = "added.vela", .text = "export func value(): int { return true; }"},
          },
      .added_roots = {"added.vela"},
  });
  ASSERT_FALSE(rejected);
  EXPECT_EQ(rejected.error().status, SourceCandidateStatus::SourceError);
  EXPECT_EQ(session.snapshot()->revision, 0U);
}

TEST(SourceSessionTest, LambdasBelongToTheirOuterVersionAndKeepOldSourceSnapshots) {
  SourceSession session("main.vela");
  const auto first = session.Prepare({
      .changes =
          {
              {
                  .path = "main.vela",
                  .text = "func make(): () => int { return (): int => 40; }",
              },
          },
      .added_roots = {},
  });
  ASSERT_TRUE(first);
  ASSERT_TRUE(session.Commit(*first));
  const auto previous = session.snapshot();
  const auto next = session.Prepare({
      .base_revision = 1,
      .changes =
          {
              {
                  .path = "main.vela",
                  .text = "\nfunc make(): () => int { const captured = 42; return (): int => "
                          "captured; }",
              },
          },
      .added_roots = {},
  });
  ASSERT_TRUE(next);
  ASSERT_TRUE(session.Commit(*next));
  const auto& old_functions = previous->program->functions;
  const auto& new_functions = next->snapshot().program->functions;
  const auto local = [](const ir::Function& function) { return function.identity.local; };
  const auto old_lambda = std::ranges::find(old_functions, 1U, local);
  const auto new_lambda = std::ranges::find(new_functions, 1U, local);
  ASSERT_NE(old_lambda, old_functions.end());
  ASSERT_NE(new_lambda, new_functions.end());
  EXPECT_EQ(old_lambda->identity.declaration, new_lambda->identity.declaration);
  EXPECT_NE(old_lambda->identity.revision, new_lambda->identity.revision);
  EXPECT_NE(previous->sources.at("main.vela"), session.snapshot()->sources.at("main.vela"));
  EXPECT_TRUE(previous->sources.at("main.vela")->contains("=> 40"));
}

}  // namespace
}  // namespace vela::compiler
