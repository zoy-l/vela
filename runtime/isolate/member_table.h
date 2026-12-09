#pragma once

#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>
#include <string_view>
#include <tuple>
#include <type_traits>

#include "base/member.h"
#include "runtime/isolate/layout_buffer_pool.h"
#include "runtime/value/object.h"
#include "runtime/value/value.h"

namespace vela::runtime {

// 接收者类型和名称借用所属程序的固定类型表及不可变映像；所有者覆盖全部查询。
// 成员地址在移动期间保持稳定，表和索引由 Isolate 分段归还底层存储。
class MemberTable final {
 public:
  using Member = BorrowedMemberDefinition;
  static_assert(std::is_trivially_destructible_v<Member>);

  MemberTable() = default;
  MemberTable(LayoutBufferPool& pool,
              std::span<const TypeConstraint> types,
              std::span<const Member> members);
  ~MemberTable();
  MemberTable(const MemberTable&) = delete;
  MemberTable& operator=(const MemberTable&) = delete;
  MemberTable(MemberTable&& other) noexcept;
  MemberTable& operator=(MemberTable&& other) noexcept;

  [[nodiscard]] const Member* Find(Value receiver, std::string_view name) const;
  [[nodiscard]] const Member* Find(const TypeConstraint& receiver, std::string_view name) const;
  // 诊断只读取已存储字段，不调用 getter 或运行初始化器。
  [[nodiscard]] Value ReadPublicField(Value receiver, std::string_view name) const;

 private:
  void Release() noexcept;
  using ReceiverKey = std::tuple<ValueKind,
                                 ObjectKind,
                                 const NominalType*,
                                 const ArrayLayout*,
                                 const CollectionLayout*,
                                 const TypeSignature*,
                                 const InterfaceType*>;
  [[nodiscard]] static auto Key(const TypeConstraint& type) {
    return std::tie(type.kind, type.object_kind, type.nominal, type.array, type.collection,
                    type.signature, type.interface);
  }
  struct Lookup final {
    std::size_t hash;
    std::size_t index;
  };
  LayoutBufferPool* pool_ = nullptr;
  std::span<const TypeConstraint> types_;
  std::span<Member> members_;
  std::span<Lookup> nominal_members_;
  std::span<Lookup> member_indices_;
};

}  // namespace vela::runtime
