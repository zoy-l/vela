#pragma once

#include <cstddef>
#include <cstdint>
#include <functional>
#include <limits>
#include <tuple>
#include <utility>
#include <vector>

#include <absl/container/flat_hash_map.h>
#include <absl/hash/hash.h>

#include "benchmarks/production/allocation.h"

namespace vela::benchmarks::production {

enum class Insertion : std::uint8_t { Inserted, Updated };
enum class Erasure : std::uint8_t { Removed, Missing };

// 连续节点与哈希索引提供 O(1) 增删查；链表索引维护首次插入顺序，空槽可重复利用。
template <class Key,
          class Value,
          bool Counted,
          class Hash = absl::Hash<Key>,
          class Equal = std::equal_to<Key>>
class OrderedCollection final {
 public:
  Insertion Insert(Key key, Value value) {
    const auto found = positions_.find(key);
    if (found != positions_.end()) {
      std::get<1>(nodes_[found->second].entry) = std::move(value);
      return Insertion::Updated;
    }
    auto index = free_;
    if (index == kNone) {
      index = nodes_.size();
      nodes_.push_back({});
    } else {
      free_ = nodes_[index].next;
    }
    auto& node = nodes_[index];
    node.entry = Entry(std::move(key), std::move(value));
    node.previous = tail_;
    node.next = kNone;
    if (tail_ == kNone) {
      head_ = index;
    } else {
      nodes_[tail_].next = index;
    }
    tail_ = index;
    positions_.emplace(std::get<0>(node.entry), index);
    return Insertion::Inserted;
  }
  [[nodiscard]] const Value* Find(const Key& key) const {
    const auto found = positions_.find(key);
    return found == positions_.end() ? nullptr : &std::get<1>(nodes_[found->second].entry);
  }
  [[nodiscard]] bool Has(const Key& key) const { return positions_.contains(key); }
  Erasure Erase(const Key& key) {
    const auto found = positions_.find(key);
    if (found == positions_.end()) {
      return Erasure::Missing;
    }
    const auto index = found->second;
    auto& node = nodes_[index];
    if (node.previous == kNone) {
      head_ = node.next;
    } else {
      nodes_[node.previous].next = node.next;
    }
    if (node.next == kNone) {
      tail_ = node.previous;
    } else {
      nodes_[node.next].previous = node.previous;
    }
    positions_.erase(found);
    node.entry = Entry{};
    node.next = free_;
    free_ = index;
    return Erasure::Removed;
  }
  void Clear() {
    positions_.clear();
    nodes_.clear();
    head_ = tail_ = free_ = kNone;
  }
  [[nodiscard]] std::size_t size() const { return positions_.size(); }
  template <class Visitor>
  void ForEach(Visitor visitor) const {
    for (auto index = head_; index != kNone; index = nodes_[index].next) {
      visitor(nodes_[index].entry);
    }
  }
  [[nodiscard]] auto Keys() const {
    std::vector<Key, Allocator<Key, Counted>> result;
    result.reserve(size());
    ForEach([&](const auto& entry) { result.push_back(std::get<0>(entry)); });
    return result;
  }
  [[nodiscard]] auto Values() const {
    std::vector<Value, Allocator<Value, Counted>> result;
    result.reserve(size());
    ForEach([&](const auto& entry) { result.push_back(std::get<1>(entry)); });
    return result;
  }

 private:
  static constexpr auto kNone = std::numeric_limits<std::size_t>::max();
  // tuple 的空基类压缩让 Set 的 monostate 不占用 Map 值槽。
  using Entry = std::tuple<Key, Value>;
  struct Node final {
    Entry entry;
    std::size_t previous = kNone;
    std::size_t next = kNone;
  };
  std::vector<Node, Allocator<Node, Counted>> nodes_;
  absl::flat_hash_map<Key,
                      std::size_t,
                      Hash,
                      Equal,
                      Allocator<std::pair<const Key, std::size_t>, Counted>>
      positions_;
  std::size_t head_ = kNone;
  std::size_t tail_ = kNone;
  std::size_t free_ = kNone;
};

}  // namespace vela::benchmarks::production
