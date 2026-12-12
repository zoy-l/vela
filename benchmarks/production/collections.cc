#include "benchmarks/production/collections.h"

#include <bit>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <string>
#include <string_view>
#include <type_traits>
#include <utility>
#include <variant>
#include <vector>

#include <absl/hash/hash.h>
#include <benchmark/benchmark.h>

#include "benchmarks/production/allocation.h"
#include "benchmarks/production/contract.h"
#include "benchmarks/production/measurement.h"
#include "benchmarks/production/ordered_collection.h"

namespace vela::benchmarks::production {

inline constexpr std::int64_t kCollectionTag = 7;

struct CollectionPair final {
  std::int64_t id = 0;
  std::int64_t tag = kCollectionTag;
  bool operator==(const CollectionPair&) const = default;
  template <class Hash>
  friend Hash AbslHashValue(Hash hash, const CollectionPair& value) {
    return Hash::combine(std::move(hash), value.id, value.tag);
  }
};

template <class Key>
struct CollectionHash final {
  std::size_t operator()(const Key& key) const {
    if constexpr (std::is_same_v<Key, double>) {
      auto canonical = key == 0.0 ? 0.0 : key;
      if (std::isnan(key)) {
        canonical = std::numeric_limits<double>::quiet_NaN();
      }
      return absl::HashOf(std::bit_cast<std::uint64_t>(canonical));
    } else {
      return absl::Hash<Key>{}(key);
    }
  }
};

template <class Key>
struct CollectionEqual final {
  bool operator()(const Key& left, const Key& right) const {
    if constexpr (std::is_same_v<Key, double>) {
      return left == right || (std::isnan(left) && std::isnan(right));
    } else {
      return left == right;
    }
  }
};

template <class Key, bool Counted, CollectionType Type>
class CollectionReference final {
 public:
  explicit CollectionReference(const Case& problem)
      : problem_(problem), count_(static_cast<std::size_t>(problem.size)) {
    const auto keys = (count_ * 2) + 1;
    if constexpr (std::is_same_v<Key, std::string_view>) {
      strings_.reserve(keys);
      for (std::size_t index = 0; index < keys; ++index) {
        strings_.push_back("key" + std::to_string(index));
      }
    } else if constexpr (std::is_same_v<Key, const CollectionPair*> ||
                         std::is_same_v<Key, CollectionPair>) {
      // 两种键都在计时前准备。结构体按值读取，对象按身份读取。
      objects_.reserve(keys);
      for (std::size_t index = 0; index < keys; ++index) {
        objects_.push_back({.id = static_cast<std::int64_t>(index)});
      }
    }
    if (IsRead()) {
      Fill(prepared_, 0, count_);
    }
  }
  std::int64_t Run() {
    const auto operation = problem_.operation;
    if (operation == CollectionOperation::NaN || operation == CollectionOperation::NumericKinds) {
      return Special();
    }
    if (IsRead()) {
      return Lookup();
    }
    Map values;
    Fill(values, 0, count_);
    switch (operation) {
      case CollectionOperation::Duplicates:
        Fill(values, 0, count_);
        break;
      case CollectionOperation::Delete:
      case CollectionOperation::Reinsert:
        for (std::size_t index = 0; index < count_; index += 2) {
          if (values.Erase(MakeKey(index)) != Erasure::Removed) {
            return 0;
          }
        }
        if (operation == CollectionOperation::Reinsert) {
          for (std::size_t index = 0; index < count_; index += 2) {
            values.Insert(MakeKey(index), Value(index));
          }
        }
        break;
      case CollectionOperation::Clear:
        values.Clear();
        break;
      case CollectionOperation::Update:
        for (std::size_t index = 0; index < count_; ++index) {
          values.Insert(MakeKey(index), UpdatedValue(index));
        }
        break;
      case CollectionOperation::Union:
      case CollectionOperation::Intersection:
      case CollectionOperation::Difference:
        return Combine(values);
      default:
        break;
    }
    return Consume(values);
  }

 private:
  using StoredValue = std::conditional_t<Type == CollectionType::Set, std::monostate, std::int64_t>;
  using Map =
      OrderedCollection<Key, StoredValue, Counted, CollectionHash<Key>, CollectionEqual<Key>>;
  [[nodiscard]] bool IsRead() const {
    const auto operation = problem_.operation;
    return operation == CollectionOperation::HasHit || operation == CollectionOperation::HasMiss ||
           operation == CollectionOperation::Get;
  }
  [[nodiscard]] Key MakeKey(std::size_t index) const {
    if constexpr (std::is_same_v<Key, std::string_view>) {
      return strings_[index];
    } else if constexpr (std::is_same_v<Key, const CollectionPair*>) {
      return &objects_[index];
    } else if constexpr (std::is_same_v<Key, CollectionPair>) {
      return objects_[index];
    } else if constexpr (std::is_same_v<Key, std::variant<std::int64_t, double>>) {
      return index % 2 == 0 ? Key{static_cast<std::int64_t>(index)}
                            : Key{static_cast<double>(index)};
    } else {
      return static_cast<Key>(index);
    }
  }
  static StoredValue Value(std::size_t index) {
    if constexpr (Type == CollectionType::Set) {
      return {};
    } else {
      return (static_cast<std::int64_t>(index) * 3) + 1;
    }
  }
  static StoredValue UpdatedValue(std::size_t index) {
    if constexpr (Type == CollectionType::Set) {
      return {};
    } else {
      constexpr std::int64_t kUpdateOffset = 7;
      return (static_cast<std::int64_t>(index) * 2) + kUpdateOffset;
    }
  }
  void Fill(Map& values, std::size_t start, std::size_t end) {
    for (auto index = start; index < end; ++index) {
      values.Insert(MakeKey(index), Value(index));
    }
  }
  [[nodiscard]] std::int64_t Lookup() const {
    for (std::size_t index = 0; index < count_; ++index) {
      const auto key =
          MakeKey(problem_.operation == CollectionOperation::HasMiss ? index + count_ : index);
      if (problem_.operation == CollectionOperation::Get) {
        const auto* value = prepared_.Find(key);
        if (value == nullptr || *value != Value(index)) {
          return 0;
        }
      } else if (prepared_.Has(key) != (problem_.operation == CollectionOperation::HasHit)) {
        return 0;
      }
    }
    return kSuccess;
  }
  std::int64_t Combine(const Map& left) {
    Map right;
    const auto half = count_ / 2;
    Fill(right, half, count_ + half);
    Map combined;
    left.ForEach([&](const auto& entry) {
      const auto& [key, value] = entry;
      const bool included = right.Has(key);
      if (problem_.operation == CollectionOperation::Union ||
          (problem_.operation == CollectionOperation::Intersection && included) ||
          (problem_.operation == CollectionOperation::Difference && !included)) {
        combined.Insert(key, value);
      }
    });
    if (problem_.operation == CollectionOperation::Union) {
      right.ForEach([&](const auto& entry) {
        const auto& [key, value] = entry;
        combined.Insert(key, value);
      });
    }
    return Consume(combined);
  }
  [[nodiscard]] std::size_t ExpectedIndex(std::size_t rank) const {
    const auto half = count_ / 2;
    if (problem_.operation == CollectionOperation::Delete ||
        problem_.operation == CollectionOperation::Reinsert) {
      return rank < half ? (rank * 2) + 1 : (rank - half) * 2;
    }
    return problem_.operation == CollectionOperation::Intersection ? rank + half : rank;
  }
  [[nodiscard]] std::int64_t Consume(const Map& values) const {
    auto total = static_cast<std::int64_t>(values.size());
    if (Type == CollectionType::Set || problem_.operation == CollectionOperation::Keys) {
      const auto output = values.Keys();
      for (std::size_t rank = 0; rank < output.size(); ++rank) {
        const auto index = ExpectedIndex(rank);
        if (!CollectionEqual<Key>{}(output[rank], MakeKey(index))) {
          return 0;
        }
        total += static_cast<std::int64_t>((rank + 1) * (index + 1));
      }
    } else {
      const auto output = values.Values();
      for (std::size_t rank = 0; rank < output.size(); ++rank) {
        const auto index = ExpectedIndex(rank);
        const auto expected =
            problem_.operation == CollectionOperation::Update ? UpdatedValue(index) : Value(index);
        if (output[rank] != expected) {
          return 0;
        }
        total += static_cast<std::int64_t>((rank + 1) * (index + 1));
      }
    }
    return total;
  }
  std::int64_t Special() {
    Map values;
    if constexpr (std::is_same_v<Key, double>) {
      const auto nan = std::pow(-1.0, 0.5);
      if (values.Insert(nan, Value(0)) != Insertion::Inserted ||
          values.Insert(nan, Value(0)) != Insertion::Updated ||
          values.Insert(0.0, Value(0)) != Insertion::Inserted ||
          values.Insert(-0.0, Value(0)) != Insertion::Updated ||
          values.Insert(1.0, Value(0)) != Insertion::Inserted) {
        return 0;
      }
      const auto keys = values.Keys();
      return keys.size() == 3 && std::isnan(keys[0]) && keys[1] == 0.0 && keys[2] == 1.0 &&
                     values.Has(nan) && values.Has(-0.0)
                 ? kSuccess
                 : 0;
    } else if constexpr (std::is_same_v<Key, std::variant<std::int64_t, double>>) {
      values.Insert(Key{std::int64_t{1}}, Value(0));
      values.Insert(Key{1.0}, Value(0));
      values.Insert(Key{std::int64_t{0}}, Value(0));
      values.Insert(Key{-0.0}, Value(0));
      return values.size() == 4 && values.Has(Key{std::int64_t{1}}) && values.Has(Key{1.0}) &&
                     values.Has(Key{std::int64_t{0}}) && values.Has(Key{0.0})
                 ? kSuccess
                 : 0;
    } else {
      return 0;
    }
  }
  Case problem_;
  std::size_t count_;
  std::vector<std::string, Allocator<std::string, Counted>> strings_;
  std::vector<CollectionPair, Allocator<CollectionPair, Counted>> objects_;
  Map prepared_;
};

template <class Key, CollectionType Type>
static void MeasureCollection(benchmark::State& state,
                              const Case& problem,
                              const Options& options) {
  if (options.measurement == Measurement::Allocations) {
    AllocationLedger ledger;
    const AllocationScope scope(ledger);
    CollectionReference<Key, true, Type> reference(problem);
    RunReference<Measurement::Allocations>(state, problem, reference, options);
  } else {
    CollectionReference<Key, false, Type> reference(problem);
    if (options.measurement == Measurement::Latency) {
      RunReference<Measurement::Latency>(state, problem, reference, options);
    } else {
      RunReference<Measurement::Throughput>(state, problem, reference, options);
    }
  }
}

template <class Key>
static void SelectCollection(benchmark::State& state, const Case& problem, const Options& options) {
  if (problem.collection_type == CollectionType::Set) {
    MeasureCollection<Key, CollectionType::Set>(state, problem, options);
  } else {
    MeasureCollection<Key, CollectionType::Map>(state, problem, options);
  }
}

void RunCollections(benchmark::State& state, const Case& problem, const Options& options) {
  switch (problem.key_shape) {
    case KeyShape::Integer:
      SelectCollection<std::int64_t>(state, problem, options);
      break;
    case KeyShape::Double:
      SelectCollection<double>(state, problem, options);
      break;
    case KeyShape::Dynamic:
      SelectCollection<std::variant<std::int64_t, double>>(state, problem, options);
      break;
    case KeyShape::String:
      SelectCollection<std::string_view>(state, problem, options);
      break;
    case KeyShape::Object:
      SelectCollection<const CollectionPair*>(state, problem, options);
      break;
    case KeyShape::Struct:
      SelectCollection<CollectionPair>(state, problem, options);
      break;
  }
}

}  // namespace vela::benchmarks::production
