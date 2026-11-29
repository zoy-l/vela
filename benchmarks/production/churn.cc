#include "benchmarks/production/churn.h"

#include <algorithm>
#include <array>
#include <charconv>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>
#include <utility>
#include <variant>
#include <vector>

#include <benchmark/benchmark.h>

#include "benchmarks/production/allocation.h"
#include "benchmarks/production/async_runtime.h"
#include "benchmarks/production/contract.h"
#include "benchmarks/production/json.h"
#include "benchmarks/production/measurement.h"
#include "benchmarks/production/ordered_collection.h"

namespace vela::benchmarks::production {

template <bool Counted>
class ChurnReference final {
 public:
  explicit ChurnReference(const Case& problem) : width_(static_cast<std::size_t>(problem.size)) {}
  std::int64_t Run() {
    const auto generation = sequence_ % kGenerationPeriod;
    Record record{generation, Text(generation), {}};
    for (std::size_t index = 0; index < width_; ++index) {
      record.values.push_back(generation + static_cast<std::int64_t>(index));
    }
    const auto slot = static_cast<std::size_t>(sequence_) % kCapacity;
    if (ring_.size() < kCapacity) {
      ring_.push_back(std::move(record));
    } else {
      ring_[slot] = std::move(record);
    }
    ++sequence_;
    for (std::size_t slot_index = 0; slot_index < ring_.size(); ++slot_index) {
      const auto& item = ring_[slot_index];
      const auto last = sequence_ - 1;
      const auto expected = last - ((last - static_cast<std::int64_t>(slot_index)) %
                                    static_cast<std::int64_t>(kCapacity));
      if (item.generation != expected % kGenerationPeriod) {
        return 0;
      }
      if (item.text != Text(item.generation) || item.values.size() != width_) {
        return 0;
      }
      for (std::size_t index = 0; index < width_; ++index) {
        if (item.values[index] != item.generation + static_cast<std::int64_t>(index)) {
          return 0;
        }
      }
    }
    return kSuccess;
  }
  void Cleanup() {
    ring_ = {};
    ring_.shrink_to_fit();
  }

 private:
  using String = std::basic_string<char, std::char_traits<char>, Allocator<char, Counted>>;
  struct Record final {
    std::int64_t generation;
    String text;
    std::vector<std::int64_t, Allocator<std::int64_t, Counted>> values;
  };
  static String Text(std::int64_t generation) {
    constexpr std::size_t kTextBuffer = 32;
    std::array<char, kTextBuffer> buffer{};
    const auto converted = std::to_chars(buffer.data(), std::to_address(buffer.end()), generation);
    String text("production-record-");
    text.append(buffer.data(), converted.ptr);
    return text;
  }
  static constexpr std::size_t kCapacity = kRingCapacity;
  std::size_t width_;
  std::int64_t sequence_ = 0;
  std::vector<Record, Allocator<Record, Counted>> ring_;
};

template <bool Counted>
class CollectionChurnReference final {
 public:
  explicit CollectionChurnReference([[maybe_unused]] const Case& problem) {}
  std::int64_t Run() {
    const auto key = sequence_ % kGenerationPeriod;
    if (std::cmp_greater_equal(sequence_, kRingCapacity)) {
      const auto old = (sequence_ - static_cast<std::int64_t>(kRingCapacity)) % kGenerationPeriod;
      if (map_.Erase(old) != Erasure::Removed || set_.Erase(old) != Erasure::Removed) {
        return 0;
      }
    }
    map_.Insert(key, key + 1);
    set_.Insert(key, std::monostate{});
    ++sequence_;
    const auto keys = map_.Keys();
    const auto values = map_.Values();
    const auto members = set_.Keys();
    const auto count = std::min(static_cast<std::size_t>(sequence_), kRingCapacity);
    if (keys.size() != count || values.size() != count || members.size() != count) {
      return 0;
    }
    for (std::size_t index = 0; index < count; ++index) {
      const auto expected =
          (sequence_ - static_cast<std::int64_t>(count - index)) % kGenerationPeriod;
      if (keys[index] != expected || members[index] != expected || values[index] != expected + 1) {
        return 0;
      }
    }
    return kSuccess;
  }
  void Cleanup() {
    map_ = Map{};
    set_ = Set{};
  }

 private:
  using Map = OrderedCollection<std::int64_t, std::int64_t, Counted>;
  using Set = OrderedCollection<std::int64_t, std::monostate, Counted>;
  Map map_;
  Set set_;
  std::int64_t sequence_ = 0;
};

template <bool Counted>
class SuspendedChurnReference final {
 public:
  explicit SuspendedChurnReference([[maybe_unused]] const Case& problem) {
    if constexpr (Counted) {
      empty_bytes_ = ActiveAllocationLedger()->statistics().live_bytes;
    }
    slots_.reserve(kRingCapacity);
  }
  std::int64_t Run() {
    const auto index = static_cast<std::size_t>(sequence_) % kRingCapacity;
    if (slots_.size() == kRingCapacity) {
      auto& slot = slots_[index];
      slot.event->Signal(&scheduler_);
      scheduler_.Drain();
      if (!slot.task.IsDone() || slot.task.value() != kSuccess) {
        return 0;
      }
    }
    auto event = std::allocate_shared<Event<Counted>>(Allocator<Event<Counted>, Counted>{});
    auto task = Retain(&scheduler_, event.get(), sequence_ % kGenerationPeriod);
    if (slots_.size() == kRingCapacity) {
      auto& slot = slots_[index];
      slot.task = std::move(task);
      slot.event = std::move(event);
    } else {
      slots_.push_back({.event = std::move(event), .task = std::move(task)});
    }
    ++sequence_;
    return kSuccess;
  }
  void Cleanup() {
    for (auto& slot : slots_) {
      slot.event->Signal(&scheduler_);
    }
    scheduler_.Drain();
    for (const auto& slot : slots_) {
      if (!slot.task.IsDone() || slot.task.value() != kSuccess) {
        valid_ = false;
      }
    }
    decltype(slots_) empty;
    slots_.swap(empty);
    scheduler_.ReleaseIdleStorage();
  }
  [[nodiscard]] bool IsValid() const { return valid_; }
  [[nodiscard]] std::uint64_t ExpectedRetainedBytes() const { return empty_bytes_; }

 private:
  static Task<Counted> Retain([[maybe_unused]] Scheduler<Counted>* scheduler,
                              Event<Counted>* event,
                              std::int64_t generation) {
    const std::vector<std::int64_t, Allocator<std::int64_t, Counted>> live{generation, kSuccess};
    co_await *event;
    co_return live[0] - generation + live[1];
  }
  struct Slot final {
    std::shared_ptr<Event<Counted>> event;
    Task<Counted> task;
  };
  Scheduler<Counted> scheduler_;
  std::vector<Slot, Allocator<Slot, Counted>> slots_;
  std::int64_t sequence_ = 0;
  bool valid_ = true;
  std::uint64_t empty_bytes_ = 0;
};

template <template <bool> class Reference>
static void MeasureChurn(benchmark::State& state, const Case& problem, const Options& options) {
  if (options.measurement == Measurement::Allocations) {
    AllocationLedger ledger;
    const AllocationScope scope(ledger);
    Reference<true> reference(problem);
    RunReference<Measurement::Allocations>(state, problem, reference, options);
  } else {
    Reference<false> reference(problem);
    if (options.measurement == Measurement::Latency) {
      RunReference<Measurement::Latency>(state, problem, reference, options);
    } else if (options.measurement == Measurement::Soak) {
      RunReference<Measurement::Soak>(state, problem, reference, options);
    } else {
      RunReference<Measurement::Throughput>(state, problem, reference, options);
    }
  }
}

void RunChurn(benchmark::State& state, const Case& problem, const Options& options) {
  switch (problem.kind) {
    case Kind::JsonArray:
      RunJson(state, problem, options);
      break;
    case Kind::ChurnCollections:
      MeasureChurn<CollectionChurnReference>(state, problem, options);
      break;
    case Kind::ChurnSuspended:
      MeasureChurn<SuspendedChurnReference>(state, problem, options);
      break;
    case Kind::Churn:
      MeasureChurn<ChurnReference>(state, problem, options);
      break;
    default:
      state.SkipWithError("Non-churn case routed to churn reference");
      break;
  }
}

}  // namespace vela::benchmarks::production
