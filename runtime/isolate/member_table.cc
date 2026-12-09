#include "runtime/isolate/member_table.h"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <span>
#include <string_view>
#include <tuple>
#include <utility>
#include <vector>

#include <absl/container/flat_hash_set.h>
#include <absl/hash/hash.h>

#include "base/member.h"
#include "runtime/heap/heap.h"
#include "runtime/isolate/layout_buffer_pool.h"
#include "runtime/value/object.h"
#include "runtime/value/value.h"

namespace vela::runtime {

MemberTable::MemberTable(LayoutBufferPool& pool,
                         std::span<const TypeConstraint> types,
                         std::span<const Member> members)
    : pool_(&pool), types_(types) {
  if (members.empty()) {
    return;
  }
  // 构造期临时表只选定重复类型中的规范接收者，不进入 GC 退休路径。
  absl::flat_hash_set<ReceiverKey> receivers;
  std::vector<std::uint8_t> canonical(types.size());
  for (std::size_t index = 0; index < types.size(); ++index) {
    const auto& type = types[index];
    if (!type.nullable && !type.IsDynamic() && !type.callable) {
      canonical[index] = static_cast<std::uint8_t>(receivers.insert(Key(type)).second);
    }
  }
  std::size_t nominal_count = 0;
  std::size_t member_count = 0;
  for (const auto& member : members) {
    if (canonical[member.receiver_type] != 0) {
      ++member_count;
      nominal_count += static_cast<std::size_t>(types[member.receiver_type].nominal != nullptr);
    }
  }
  if (member_count == 0) {
    return;
  }
  members_ = {static_cast<Member*>(pool.Allocate(member_count * sizeof(Member))), member_count};
  if (nominal_count != 0) {
    nominal_members_ = {static_cast<Lookup*>(pool.Allocate(nominal_count * sizeof(Lookup))),
                        nominal_count};
  }
  member_indices_ = {static_cast<Lookup*>(pool.Allocate(member_count * sizeof(Lookup))),
                     member_count};
  nominal_count = 0;
  member_count = 0;
  for (const auto& member : members) {
    const auto receiver = member.receiver_type;
    if (canonical[receiver] == 0) {
      continue;
    }
    const auto& type = types[receiver];
    const auto compact_index = member_count++;
    const auto& entry = *std::construct_at(&members_[compact_index], member);
    const auto key = Key(type);
    const auto name = entry.name;
    member_indices_[compact_index] = {.hash = absl::HashOf(key, name), .index = compact_index};
    if (type.nominal != nullptr) {
      nominal_members_[nominal_count++] = {
          .hash = absl::HashOf(type.nominal, name),
          .index = compact_index,
      };
    }
  }
  const auto order = [](const Lookup& left, const Lookup& right) {
    return std::pair(left.hash, left.index) < std::pair(right.hash, right.index);
  };
  std::ranges::sort(nominal_members_, order);
  std::ranges::sort(member_indices_, order);
}

MemberTable::MemberTable(MemberTable&& other) noexcept {
  *this = std::move(other);
}

MemberTable& MemberTable::operator=(MemberTable&& other) noexcept {
  Release();
  pool_ = std::exchange(other.pool_, nullptr);
  types_ = std::exchange(other.types_, {});
  members_ = std::exchange(other.members_, {});
  nominal_members_ = std::exchange(other.nominal_members_, {});
  member_indices_ = std::exchange(other.member_indices_, {});
  return *this;
}

MemberTable::~MemberTable() {
  Release();
}

void MemberTable::Release() noexcept {
  if (members_.empty()) {
    return;
  }
  pool_->Release(members_.data(), members_.size_bytes());
  pool_->Release(nominal_members_.data(), nominal_members_.size_bytes());
  pool_->Release(member_indices_.data(), member_indices_.size_bytes());
}

const MemberTable::Member* MemberTable::Find(Value receiver, std::string_view name) const {
  if (receiver.IsObject()) {
    if (const auto* layout = Heap::ClassOf(*receiver.AsObject())) {
      const auto* nominal = &layout->nominal_type();
      const auto hash = absl::HashOf(nominal, name);
      auto match = std::ranges::lower_bound(nominal_members_, hash, {}, &Lookup::hash);
      for (; match != nominal_members_.end() && match->hash == hash; ++match) {
        const auto& entry = members_[match->index];
        if (types_[entry.receiver_type].nominal == nominal && entry.name == name) {
          return &entry;
        }
      }
      return nullptr;
    }
  }
  return Find(Heap::TypeOf(receiver), name);
}

const MemberTable::Member* MemberTable::Find(const TypeConstraint& receiver,
                                             std::string_view name) const {
  const auto key = Key(receiver);
  const auto hash = absl::HashOf(key, name);
  auto match = std::ranges::lower_bound(member_indices_, hash, {}, &Lookup::hash);
  for (; match != member_indices_.end() && match->hash == hash; ++match) {
    const auto& entry = members_[match->index];
    const auto& type = types_[entry.receiver_type];
    if (Key(type) == key && entry.name == name) {
      return &entry;
    }
  }
  return nullptr;
}

Value MemberTable::ReadPublicField(Value receiver, std::string_view name) const {
  const auto* member = Find(receiver, name);
  if (member == nullptr || member->kind != MemberKind::Field) {
    return Value::Null();
  }
  return Heap::LoadField(*receiver.AsObject(), member->target);
}

}  // namespace vela::runtime
