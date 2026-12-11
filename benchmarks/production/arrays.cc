#include "benchmarks/production/arrays.h"

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <numeric>
#include <string>
#include <utility>
#include <vector>

#include <benchmark/benchmark.h>

#include "benchmarks/production/allocation.h"
#include "benchmarks/production/contract.h"
#include "benchmarks/production/measurement.h"

namespace vela::benchmarks::production {

template <bool Counted>
class ArrayReference final {
 public:
  explicit ArrayReference(const Case& problem) : problem_(problem) {
    input_.resize(static_cast<std::size_t>(problem.size));
    std::iota(input_.begin(), input_.end(), std::int64_t{0});
    if (problem.array_operation == ArrayOperation::Filter && problem.argument == 1) {
      std::ranges::transform(input_, input_.begin(), [](std::int64_t value) { return value + 1; });
    }
    if (IsSort()) {
      constexpr std::int64_t kShuffleMultiplier = 197;
      constexpr std::int64_t kShuffleOffset = 17;
      for (auto& value : input_) {
        value = ((value * kShuffleMultiplier) + kShuffleOffset) % problem.size;
      }
    }
    const auto operation = problem_.array_operation;
    if (operation == ArrayOperation::MapDoubles || operation == ArrayOperation::FilterDoubles) {
      doubles_.assign(input_.begin(), input_.end());
    }
    if (operation == ArrayOperation::MapStructs || operation == ArrayOperation::FilterStructs) {
      for (const auto value : input_) {
        pairs_.push_back({.first = value, .second = value + 1});
      }
    }
  }
  std::int64_t Run() {
    const auto operation = problem_.array_operation;
    if (operation >= ArrayOperation::Some && operation <= ArrayOperation::Includes) {
      return Search();
    }
    if (operation == ArrayOperation::Reduce || operation == ArrayOperation::ForEach) {
      return std::accumulate(input_.begin(), input_.end(), std::int64_t{0});
    }
    if (operation == ArrayOperation::MapDoubles || operation == ArrayOperation::FilterDoubles) {
      return Doubles();
    }
    if (operation == ArrayOperation::MapStructs || operation == ArrayOperation::FilterStructs) {
      return Structs();
    }
    if (operation == ArrayOperation::Map || operation == ArrayOperation::MapCaptured ||
        operation == ArrayOperation::Filter || operation == ArrayOperation::FilterCaptured) {
      return Callbacks();
    }
    if (operation == ArrayOperation::Slice) {
      const auto count = input_.size();
      const Integers result(input_.begin() + static_cast<std::ptrdiff_t>(count / 4),
                            input_.begin() + static_cast<std::ptrdiff_t>(count * 3 / 4));
      return Checksum(result);
    }
    auto result = input_;
    if (IsSort()) {
      if (operation == ArrayOperation::SortDefault) {
        DefaultSort(result);
      } else if (operation == ArrayOperation::SortDescending) {
        std::ranges::sort(result, std::greater<>{});
      } else {
        std::ranges::sort(result);
      }
    } else {
      if (Mutate(result) != Mutation::Succeeded) {
        return -1;
      }
    }
    return Checksum(result);
  }

 private:
  void DefaultSort(std::vector<std::int64_t, Allocator<std::int64_t, Counted>>& values) const {
    using String = std::basic_string<char, std::char_traits<char>, Allocator<char, Counted>>;
    using Entry = std::pair<String, std::int64_t>;
    std::vector<Entry, Allocator<Entry, Counted>> entries;
    entries.reserve(values.size());
    for (const auto value : values) {
      entries.emplace_back(String(std::to_string(value)), value);
    }
    std::ranges::sort(entries, {}, &Entry::first);
    for (std::size_t index = 0; index < values.size(); ++index) {
      values[index] = entries[index].second;
    }
  }
  struct Pair final {
    std::int64_t first;
    std::int64_t second;
  };
  using Integers = std::vector<std::int64_t, Allocator<std::int64_t, Counted>>;
  template <class Range>
  static std::int64_t Checksum(const Range& values) {
    auto total = static_cast<std::int64_t>(values.size());
    for (std::size_t index = 0; index < values.size(); ++index) {
      total += static_cast<std::int64_t>(index + 1) * values[index];
    }
    return total;
  }
  [[nodiscard]] bool IsSort() const {
    const auto operation = problem_.array_operation;
    return operation == ArrayOperation::SortDefault ||
           operation == ArrayOperation::SortComparator ||
           operation == ArrayOperation::SortDescending;
  }
  [[nodiscard]] std::int64_t Search() const {
    const auto target = problem_.argument;
    const auto operation = problem_.array_operation;
    const auto found = std::ranges::find(input_, target);
    const bool present = found != input_.end();
    if (operation == ArrayOperation::FindIndex) {
      const auto result = present ? static_cast<std::int64_t>(found - input_.begin()) : -1;
      return result == (target < problem_.size ? target : -1) ? kSuccess : 0;
    }
    if (operation == ArrayOperation::Find && present && *found != target) {
      return 0;
    }
    const auto result = operation == ArrayOperation::Every ? !present : present;
    return result == (operation == ArrayOperation::Every ? target >= problem_.size
                                                         : target < problem_.size)
               ? kSuccess
               : 0;
  }
  [[nodiscard]] std::int64_t Callbacks() const {
    Integers result;
    const auto operation = problem_.array_operation;
    if (operation == ArrayOperation::Map || operation == ArrayOperation::MapCaptured) {
      result.resize(input_.size());
    }
    std::int64_t visits = 0;
    for (std::size_t index = 0; index < input_.size(); ++index) {
      const auto value = input_[index];
      ++visits;
      if (operation == ArrayOperation::Map || operation == ArrayOperation::MapCaptured) {
        result[index] = value + (operation == ArrayOperation::Map ? 3 : visits);
      } else if ((operation == ArrayOperation::Filter && value < problem_.argument) ||
                 (operation == ArrayOperation::FilterCaptured && value % 2 == 0)) {
        result.push_back(value);
      }
    }
    return visits == problem_.size ? Checksum(result) : 0;
  }
  [[nodiscard]] std::int64_t Doubles() const {
    constexpr double kMapScale = 1.5;
    constexpr double kChecksumScale = 2.0;
    std::vector<double, Allocator<double, Counted>> result;
    if (problem_.array_operation == ArrayOperation::MapDoubles) {
      result.resize(doubles_.size());
      std::ranges::transform(doubles_, result.begin(),
                             [](double value) { return value * kMapScale; });
    } else {
      for (const auto value : doubles_) {
        if (static_cast<std::int64_t>(value) % 2 == 0) {
          result.push_back(value);
        }
      }
    }
    auto total = static_cast<std::int64_t>(result.size());
    for (std::size_t index = 0; index < result.size(); ++index) {
      total += static_cast<std::int64_t>(index + 1) *
               static_cast<std::int64_t>(result[index] * kChecksumScale);
    }
    return total;
  }
  [[nodiscard]] std::int64_t Structs() const {
    std::vector<Pair, Allocator<Pair, Counted>> result;
    if (problem_.array_operation == ArrayOperation::MapStructs) {
      result.resize(pairs_.size());
      std::ranges::transform(pairs_, result.begin(), [](const Pair& value) {
        return Pair{.first = value.first + 1, .second = value.second + 1};
      });
    } else {
      for (const auto& value : pairs_) {
        if (value.first % 2 == 0) {
          result.push_back(value);
        }
      }
    }
    auto total = static_cast<std::int64_t>(result.size());
    for (std::size_t index = 0; index < result.size(); ++index) {
      total += static_cast<std::int64_t>(index + 1) * (result[index].first + result[index].second);
    }
    return total;
  }
  enum class Mutation : std::uint8_t { Succeeded, Mismatched };
  Mutation Mutate(Integers& values) const {
    const auto count = static_cast<std::size_t>(problem_.size);
    switch (problem_.array_operation) {
      case ArrayOperation::Fill: {
        constexpr std::int64_t kFillValue = 7;
        std::ranges::fill(values, kFillValue);
        break;
      }
      case ArrayOperation::Reverse:
        std::ranges::reverse(values);
        break;
      case ArrayOperation::Push:
        for (std::size_t index = count; index < count + 4; ++index) {
          values.push_back(static_cast<std::int64_t>(index));
        }
        break;
      case ArrayOperation::Unshift: {
        const std::array<std::int64_t, 4> prefix{-4, -3, -2, -1};
        values.insert(values.begin(), prefix.begin(), prefix.end());
        break;
      }
      case ArrayOperation::Pop:
        if (values.back() != problem_.size - 1) {
          return Mutation::Mismatched;
        }
        values.pop_back();
        break;
      case ArrayOperation::Shift:
        if (values.front() != 0) {
          return Mutation::Mismatched;
        }
        values.erase(values.begin());
        break;
      case ArrayOperation::Clear:
        values.clear();
        break;
      case ArrayOperation::Reserve:
        values.reserve(count * 2);
        break;
      case ArrayOperation::Splice: {
        const auto middle = problem_.size / 2;
        const auto first = values.begin() + static_cast<std::ptrdiff_t>(middle);
        const auto last = first + 2;
        const Integers removed(first, last);
        if (removed[0] != middle || removed[1] != middle + 1) {
          return Mutation::Mismatched;
        }
        const auto position = values.erase(first, last);
        const std::array<std::int64_t, 3> inserted{-1, -2, -3};
        values.insert(position, inserted.begin(), inserted.end());
        benchmark::DoNotOptimize(removed.data());
        break;
      }
      default:
        std::unreachable();
    }
    return Mutation::Succeeded;
  }
  Case problem_;
  Integers input_;
  std::vector<double, Allocator<double, Counted>> doubles_;
  std::vector<Pair, Allocator<Pair, Counted>> pairs_;
};

void RunArrays(benchmark::State& state, const Case& problem, const Options& options) {
  if (options.measurement == Measurement::Allocations) {
    AllocationLedger ledger;
    const AllocationScope scope(ledger);
    ArrayReference<true> reference(problem);
    RunReference<Measurement::Allocations>(state, problem, reference, options);
  } else {
    ArrayReference<false> reference(problem);
    if (options.measurement == Measurement::Latency) {
      RunReference<Measurement::Latency>(state, problem, reference, options);
    } else {
      RunReference<Measurement::Throughput>(state, problem, reference, options);
    }
  }
}
}
