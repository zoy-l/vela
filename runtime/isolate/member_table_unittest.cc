#include "runtime/isolate/member_table.h"

#include <array>
#include <cstddef>
#include <cstdint>
#include <string>
#include <utility>
#include <vector>

#include "base/member.h"
#include "gtest/gtest.h"
#include "runtime/heap/heap.h"
#include "runtime/isolate/isolate.h"
#include "runtime/isolate/layout_buffer_pool.h"
#include "runtime/value/object.h"
#include "runtime/value/value.h"

namespace vela::runtime {
namespace {

constexpr std::uint32_t kFirstTarget = 17;
constexpr std::uint32_t kDuplicateTarget = 29;
constexpr std::uint32_t kOtherTarget = 33;

TEST(MemberTableTest, CanonicalReceiverWinsAcrossNominalLayoutsAndMoves) {
  Isolate isolate;
  auto* nominal = isolate.CreateNominalType({.interfaces = {}, .declaration = {}});
  const ClassLayoutOptions options{
      .callable = {},
      .interfaces = {},
      .nominal = nominal,
      .field_declarations = {},
      .value_slots = {},
  };
  const auto* first = isolate.CreateClassLayout(0, {}, options);
  const auto* second = isolate.CreateClassLayout(0, {}, options);
  const auto type = TypeConstraint{.kind = ValueKind::Object, .nominal = nominal};
  const std::array types{type, type, TypeConstraint{.kind = ValueKind::Integer}};
  const std::array members{
      MemberTable::Member{.name = "value", .type = {}, .setter = {}},
      MemberTable::Member{.receiver_type = 1, .name = "duplicate", .type = {}, .setter = {}},
      MemberTable::Member{
          .receiver_type = 2,
          .name = "scalar",
          .kind = MemberKind::Method,
          .type = {},
          .setter = {},
      },
  };
  MemberTable table(isolate.layout_buffers(), types, members);
  const auto* member = table.Find(type, "value");
  ASSERT_NE(member, nullptr);
  auto moved = std::move(table);
  const std::array receivers{
      Value::Object(isolate.heap().AllocateInstance(*first)),
      Value::Object(isolate.heap().AllocateInstance(*second)),
  };
  const RootRange roots(isolate.heap(), receivers.data(), receivers.size());
  for (const auto receiver : receivers) {
    EXPECT_EQ(moved.Find(receiver, "value"), member);
    EXPECT_EQ(moved.Find(receiver, "duplicate"), nullptr);
    EXPECT_EQ(moved.Find(receiver, "missing"), nullptr);
  }
  EXPECT_NE(moved.Find(Value::Integer(0), "scalar"), nullptr);
}

TEST(MemberTableTest, SortedIndexKeepsReceiverAndFirstDuplicateThroughMoveAssignment) {
  constexpr std::size_t kMembers = 4096;
  Isolate isolate;
  const std::array types{
      TypeConstraint{.kind = ValueKind::Integer},
      TypeConstraint{.kind = ValueKind::String},
  };
  std::vector<std::string> names(kMembers);
  std::vector<MemberTable::Member> members;
  for (std::size_t index = 0; index < kMembers; ++index) {
    names[index] = "member_name_" + std::to_string(index);
    members.push_back({.name = names[index], .type = {}, .setter = {}});
  }
  members.push_back({.name = "shared", .target = kFirstTarget, .type = {}, .setter = {}});
  members.push_back({.name = "shared", .target = kDuplicateTarget, .type = {}, .setter = {}});
  members.push_back(
      {.receiver_type = 1, .name = "shared", .target = kOtherTarget, .type = {}, .setter = {}});
  MemberTable table(isolate.layout_buffers(), types, members);
  const auto* first = table.Find(types.front(), "shared");
  ASSERT_NE(first, nullptr);
  EXPECT_EQ(first->target, kFirstTarget);
  MemberTable moved;
  moved = std::exchange(table, MemberTable{});
  EXPECT_EQ(moved.Find(types.front(), "shared"), first);
  const auto* other = moved.Find(types.back(), "shared");
  ASSERT_NE(other, nullptr);
  EXPECT_EQ(other->target, kOtherTarget);
  EXPECT_NE(moved.Find(types.front(), "member_name_4095"), nullptr);
  EXPECT_EQ(moved.Find(types.front(), "member_name_4095")->name.data(), names.back().data());
  EXPECT_EQ(moved.Find(types.back(), "member_name_4095"), nullptr);
  EXPECT_EQ(table.Find(types.front(), "shared"), nullptr);
}

TEST(MemberTableTest, ExcludedReceiversDoNotAllocateMemberStorage) {
  LayoutBufferPool pool;
  const std::array types{
      TypeConstraint{.kind = ValueKind::Integer},
      TypeConstraint{.kind = ValueKind::Integer},
      TypeConstraint{.kind = ValueKind::String, .nullable = true},
      TypeConstraint{.category = TypeConstraint::Category::Dynamic},
      TypeConstraint{.callable = true},
  };
  const std::array members{
      MemberTable::Member{.receiver_type = 1, .name = "duplicate", .type = {}, .setter = {}},
      MemberTable::Member{.receiver_type = 2, .name = "nullable", .type = {}, .setter = {}},
      MemberTable::Member{.receiver_type = 3, .name = "dynamic", .type = {}, .setter = {}},
      MemberTable::Member{.receiver_type = 4, .name = "callable", .type = {}, .setter = {}},
  };
  {
    MemberTable table(pool, types, members);
    auto moved = std::move(table);
    EXPECT_EQ(moved.Find(types.front(), "duplicate"), nullptr);
    EXPECT_EQ(moved.Find(types[2], "nullable"), nullptr);
    EXPECT_EQ(moved.Find(types[3], "dynamic"), nullptr);
    EXPECT_EQ(moved.Find(types.back(), "callable"), nullptr);
  }
  EXPECT_FALSE(pool.HasRetiredBuffers());
}

}  // namespace
}  // namespace vela::runtime
