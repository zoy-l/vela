#include <algorithm>
#include <array>
#include <concepts>
#include <cstddef>
#include <cstdint>
#include <expected>
#include <memory>
#include <numeric>
#include <optional>
#include <span>
#include <string>
#include <utility>
#include <vector>

#include <benchmark/benchmark.h>

#include "base/execution_status.h"
#include "base/native_program_mode.h"
#include "benchmarks/source.h"
#include "runtime/async/future.h"
#include "runtime/heap/array_storage.h"
#include "runtime/heap/element_storage.h"
#include "runtime/heap/heap.h"
#include "runtime/isolate/isolate.h"
#include "runtime/native/native_execution.h"
#include "runtime/native/native_instance.h"
#include "runtime/reactivity/binding.h"
#include "runtime/reactivity/context.h"
#include "runtime/reactivity/list.h"
#include "runtime/reactivity/list_batch.h"
#include "runtime/reactivity/list_borrow.h"
#include "runtime/value/object.h"
#include "runtime/value/value.h"

namespace vela::benchmarks {
namespace {

constexpr std::uint32_t kAppendCount = 5000;
constexpr std::uint32_t kSmallBase = 4096;
constexpr std::uint32_t kLargeBase = 65536;
constexpr std::uint32_t kSmallEdits = 64;
constexpr std::uint32_t kSnapshotBase = 64;
constexpr std::uint32_t kIndexStride = 48271;

enum class ListWork : std::uint8_t {
  Append,
  Replace,
  HeadSplice,
  RepeatedSplice,
  SnapshotGrowth,
  Sort,
};
enum class Observation : std::uint8_t { None, Incremental };
enum class BorrowStorage : std::uint8_t { Array, List };
enum class ContentOrder : std::uint8_t { Ascending, Descending };

struct ListDimensions final {
  std::uint32_t initial;
  std::uint32_t count;
  std::uint32_t capacity;
};

struct ListWorkload final {
  runtime::Isolate isolate;
  const runtime::ArrayLayout* layout =
      isolate.CreateArrayLayout({.element = {.kind = runtime::ValueKind::Integer}});
  std::array<runtime::Value, 2> retained;
  runtime::RootRange roots{isolate.heap(), retained.data(), retained.size(), std::nullopt};
  std::optional<runtime::ReactiveListSubscription> subscription;
  std::vector<std::int64_t> expected;
  std::vector<std::int64_t> model;
  std::uint32_t base = 0;
  std::uint64_t before_seal = 0;
  std::unique_ptr<runtime::NativeInstance> sorter;
  std::optional<std::uint32_t> sort_function;
  std::string failure;

  void PrepareSorter(benchmark::State& state, ListWork work) {
    if (work != ListWork::Sort) {
      return;
    }
    sorter = CompileBenchmarkSource(state,
                                    "export func sort(values: Reactive.list<int>): int { "
                                    "values.sort(); return values.length; } "
                                    "func main(): int { return 42; }",
                                    isolate, NativeCodeTier::Optimized);
    if (sorter) {
      sort_function = sorter->FindFunction("sort");
      if (!sort_function) {
        state.SkipWithError("reactive sort entry is missing");
      }
    }
  }

  std::expected<void, ExecutionStatus> Prepare(ListDimensions dimensions,
                                               Observation observation,
                                               ContentOrder order = ContentOrder::Ascending) {
    const auto initial = dimensions.initial;
    const auto capacity = dimensions.capacity;
    subscription.reset();
    retained.fill(runtime::Value::Null());
    auto& heap = isolate.heap();
    heap.Collect();
    base = initial;
    std::vector<runtime::Value> input(initial);
    expected.resize(initial);
    std::ranges::iota(expected, std::int64_t{0});
    if (order == ContentOrder::Descending) {
      std::ranges::reverse(expected);
    }
    for (std::size_t index = 0; index < input.size(); ++index) {
      input[index] = runtime::Value::Integer(expected[index]);
    }
    const auto created = runtime::ReactiveList::Create(isolate, *layout, input);
    if (!created) {
      return std::unexpected(created.error());
    }
    retained[0] = runtime::Value::Object(*created);
    heap.WriteRootBarrier(retained);
    {
      const auto update = runtime::ReactiveUpdateScope::Enter(isolate.reactivity());
      if (!update) {
        return std::unexpected(update.error());
      }
      const auto reserved = runtime::ReactiveList::Reserve(isolate, **created, capacity);
      if (!reserved) {
        return reserved;
      }
    }
    auto* inserted = heap.AllocateArray(*layout, 1);
    if (inserted == nullptr) {
      return std::unexpected(ExecutionStatus::OutOfMemory);
    }
    retained[1] = runtime::Value::Object(inserted);
    heap.WriteRootBarrier(retained);
    const auto initialized = heap.SetElement(*inserted, 0, runtime::Value::Integer(-1));
    if (!initialized) {
      return std::unexpected(runtime::ArrayExecutionStatus(initialized.error()));
    }
    if (observation == Observation::Incremental) {
      auto attached = runtime::ReactiveListSubscription::Subscribe(isolate, **created);
      if (!attached) {
        return std::unexpected(attached.error());
      }
      subscription.emplace(std::move(*attached));
      const auto initial_delivery = subscription->Next();
      if (!initial_delivery) {
        return std::unexpected(initial_delivery.error());
      }
      if (!*initial_delivery) {
        return std::unexpected(ExecutionStatus::NativeFailure);
      }
      const auto acknowledged = subscription->Acknowledge((**initial_delivery).end_version());
      if (!acknowledged) {
        return acknowledged;
      }
      const auto journal = isolate.reactivity().EnsureListJournal();
      if (!journal) {
        return std::unexpected(journal.error());
      }
    }
    expected.reserve(capacity);
    model = expected;
    model.reserve(capacity);
    heap.Collect();
    return {};
  }

  void PrepareExpected(ListWork work, std::uint32_t count) {
    switch (work) {
      case ListWork::Append:
        expected.resize(count);
        std::ranges::iota(expected, std::int64_t{0});
        return;
      case ListWork::Replace:
        for (std::uint32_t index = 0; index < count; ++index) {
          expected[(index * kIndexStride) % base] = static_cast<std::int64_t>(base) + index;
        }
        return;
      case ListWork::HeadSplice:
        expected.insert(expected.begin(), -1);
        return;
      case ListWork::SnapshotGrowth:
        std::ranges::reverse(expected);
        for (std::uint32_t index = 0; index < count; ++index) {
          expected.push_back(static_cast<std::int64_t>(base) + index);
        }
        return;
      case ListWork::RepeatedSplice:
        return;
      case ListWork::Sort:
        // 默认排序复用数组的 UTF-16 字典序；本负载只有 ASCII 十进制整数。
        std::ranges::sort(expected, {}, [](std::int64_t value) { return std::to_string(value); });
        return;
    }
  }

  std::expected<void, ExecutionStatus> SortPrepared() {
    if (!sorter || !sort_function) {
      return std::unexpected(ExecutionStatus::NativeFailure);
    }
    const auto result =
        runtime::ExecuteNativeFunction(*sorter, *sort_function, std::span(retained).first(1));
    failure = result.message;
    return result.Succeeded() ? std::expected<void, ExecutionStatus>{}
                              : std::unexpected(result.status);
  }

  std::expected<void, ExecutionStatus> RepeatHeadSplice(std::uint32_t count) {
    auto& list = *retained[0].AsObject();
    for (std::uint32_t index = 0; index < count; ++index) {
      const auto inserted =
          runtime::ReactiveList::Splice(isolate, list, 0, 0, *retained[1].AsObject());
      if (!inserted) {
        return inserted;
      }
      const auto shifted = runtime::ReactiveList::Shift(isolate, list);
      if (!shifted) {
        return std::unexpected(shifted.error());
      }
    }
    return {};
  }

  std::expected<void, ExecutionStatus> MutateValues(ListWork work, std::uint32_t count) {
    auto& list = *retained[0].AsObject();
    if (work == ListWork::Sort) {
      return SortPrepared();
    }
    if (work == ListWork::RepeatedSplice) {
      return RepeatHeadSplice(count);
    }
    if (work == ListWork::SnapshotGrowth) {
      const auto reversed = runtime::ReactiveList::Reverse(isolate, list);
      if (!reversed) {
        return reversed;
      }
    }
    if (work == ListWork::HeadSplice) {
      const auto inserted =
          runtime::ReactiveList::Splice(isolate, list, 0, 0, *retained[1].AsObject());
      if (!inserted) {
        return inserted;
      }
    } else {
      for (std::uint32_t index = 0; index < count; ++index) {
        const auto value = runtime::Value::Integer(static_cast<std::int64_t>(base) + index);
        if (work == ListWork::Replace) {
          const auto replaced =
              runtime::ReactiveList::Set(isolate, list, (index * kIndexStride) % base, value);
          if (!replaced) {
            return replaced;
          }
        } else {
          const auto pushed = runtime::ReactiveList::Push(isolate, list, value);
          if (!pushed) {
            return std::unexpected(pushed.error());
          }
        }
      }
    }
    return {};
  }

  std::expected<void, ExecutionStatus> Mutate(ListWork work, std::uint32_t count) {
    const auto update = runtime::ReactiveUpdateScope::Enter(isolate.reactivity());
    if (!update) {
      return std::unexpected(update.error());
    }
    const auto result = MutateValues(work, count);
    before_seal = isolate.heap().allocation_statistics().count;
    return result;
  }

  std::expected<void, ExecutionStatus> Apply(const runtime::ReactiveListDelivery& delivery) {
    for (std::size_t index = 0; index < delivery.operation_count(); ++index) {
      const auto operation = delivery.Operation(index);
      if (!operation) {
        return std::unexpected(operation.error());
      }
      const auto inserted = operation->length();
      const auto removed = operation->removed();
      const auto start = static_cast<std::ptrdiff_t>(operation->index());
      if (operation->kind() == runtime::ReactiveListOperationKind::ReplaceAll) {
        model.resize(inserted);
      } else if (inserted > removed) {
        const auto previous = static_cast<std::ptrdiff_t>(model.size());
        model.resize(model.size() - removed + inserted);
        std::move_backward(model.begin() + start + removed, model.begin() + previous, model.end());
      } else if (inserted < removed) {
        std::move(model.begin() + start + removed, model.end(), model.begin() + start + inserted);
        model.resize(model.size() - removed + inserted);
      }
      for (std::uint32_t element = 0; element < inserted; ++element) {
        const auto value = operation->Get(element);
        if (!value) {
          return std::unexpected(value.error());
        }
        model[static_cast<std::size_t>(start) + element] = value->AsInteger();
      }
    }
    return {};
  }

  std::expected<void, ExecutionStatus> Consume(benchmark::State& state, std::uint64_t baseline) {
    if (!subscription) {
      return {};
    }
    auto& heap = isolate.heap();
    const auto next = subscription->Next();
    if (!next || !*next) {
      return std::unexpected(ExecutionStatus::NativeFailure);
    }
    const auto& delivery = **next;
    state.counters["records"] = static_cast<double>(delivery.operation_count());
    std::uint64_t payload = 0;
    for (std::size_t index = 0; index < delivery.operation_count(); ++index) {
      const auto operation = delivery.Operation(index);
      if (!operation) {
        return std::unexpected(operation.error());
      }
      payload += static_cast<std::uint64_t>(operation->length()) * sizeof(std::int64_t);
    }
    state.counters["payload_bytes"] = static_cast<double>(payload);
    state.counters["versions"] =
        static_cast<double>(delivery.end_version() - delivery.start_version());
    heap.Collect();
    state.counters["live_before_ack_delta"] =
        static_cast<double>(heap.allocated_bytes()) - static_cast<double>(baseline);
    const auto acknowledged = subscription->Acknowledge(delivery.end_version());
    if (!acknowledged) {
      return std::unexpected(acknowledged.error());
    }
    return {};
  }

  bool IsExpected() {
    auto& list = *retained[0].AsObject();
    const auto length = runtime::ReactiveList::Length(isolate, list);
    if (!length || *length != expected.size()) {
      return false;
    }
    for (std::uint32_t index = 0; index < *length; ++index) {
      const auto value = runtime::ReactiveList::Get(isolate, list, index);
      if (!value || value->AsInteger() != expected[index]) {
        return false;
      }
    }
    return true;
  }
};

ListDimensions Dimensions(benchmark::State& state, ListWork work) {
  if (work == ListWork::Append) {
    return {.initial = 0, .count = kAppendCount, .capacity = kAppendCount};
  }
  if (work == ListWork::SnapshotGrowth) {
    return {
        .initial = kSnapshotBase,
        .count = kAppendCount,
        .capacity = kSnapshotBase + kAppendCount,
    };
  }
  const auto size = static_cast<std::uint32_t>(state.range(0));
  auto count = kSmallEdits;
  if (work == ListWork::HeadSplice) {
    count = 1;
  } else if (work == ListWork::Sort) {
    count = size;
  }
  return {.initial = size, .count = count, .capacity = size + 1};
}

void Produce(benchmark::State& state, ListWork work, Observation observation) {
  ListWorkload workload;
  workload.PrepareSorter(state, work);
  if (state.skipped()) {
    return;
  }
  const auto dimensions = Dimensions(state, work);
  for (auto iteration : state) {
    benchmark::DoNotOptimize(iteration);
    state.PauseTiming();
    const auto prepared = workload.Prepare(
        dimensions, observation,
        work == ListWork::Sort ? ContentOrder::Descending : ContentOrder::Ascending);
    if (!prepared) {
      state.SkipWithError("cannot prepare reactive list workload");
      return;
    }
    workload.PrepareExpected(work, dimensions.count);
    auto& heap = workload.isolate.heap();
    const auto baseline = heap.allocated_bytes();
    heap.ResetAllocationStatistics();
    workload.isolate.reactivity().ResetStatistics();
    state.ResumeTiming();
    const auto mutated = workload.Mutate(work, dimensions.count);
    state.PauseTiming();
    if (!mutated) {
      state.SkipWithError(workload.failure.empty()
                              ? std::string(ExecutionStatusName(mutated.error()))
                              : workload.failure);
      return;
    }
    const auto allocations = heap.allocation_statistics();
    if (allocations.count != workload.before_seal) {
      state.SkipWithError("list sealing allocated storage");
      return;
    }
    state.counters["allocations"] = static_cast<double>(allocations.count);
    state.counters["allocation_bytes"] = static_cast<double>(allocations.bytes);
    state.counters["heap_peak_bytes"] = static_cast<double>(allocations.peak_live_bytes - baseline);
    state.counters["seal_copy_bytes"] =
        static_cast<double>(workload.isolate.reactivity().statistics().snapshot_seal_bytes);
    state.counters["logical_insertions"] =
        work == ListWork::Append || work == ListWork::SnapshotGrowth ||
                work == ListWork::RepeatedSplice || work == ListWork::HeadSplice
            ? dimensions.count
            : 0;
    state.counters["logical_removals"] = work == ListWork::RepeatedSplice ? dimensions.count : 0;
    state.counters["records"] = 0;
    state.counters["payload_bytes"] = 0;
    const auto consumed = workload.Consume(state, baseline);
    if (!consumed) {
      state.SkipWithError("reactive list delivery or cursor failed");
      return;
    }
    if (!workload.IsExpected()) {
      state.SkipWithError("reactive list contents failed validation");
      return;
    }
    heap.Collect();
    state.counters["live_after_ack_delta"] =
        static_cast<double>(heap.allocated_bytes()) - static_cast<double>(baseline);
    state.ResumeTiming();
  }
  state.SetItemsProcessed(state.iterations() * dimensions.count);
}

void Replay(benchmark::State& state, ListWork work) {
  ListWorkload workload;
  workload.PrepareSorter(state, work);
  if (state.skipped()) {
    return;
  }
  const auto dimensions = Dimensions(state, work);
  for (auto iteration : state) {
    benchmark::DoNotOptimize(iteration);
    state.PauseTiming();
    const auto prepared = workload.Prepare(
        dimensions, Observation::Incremental,
        work == ListWork::Sort ? ContentOrder::Descending : ContentOrder::Ascending);
    if (!prepared) {
      state.SkipWithError("cannot prepare replay workload");
      return;
    }
    workload.PrepareExpected(work, dimensions.count);
    const auto mutated = workload.Mutate(work, dimensions.count);
    if (!mutated || !workload.subscription) {
      state.SkipWithError("cannot produce replay batch");
      return;
    }
    auto& subscription = *workload.subscription;
    const auto next = subscription.Next();
    if (!next || !*next) {
      state.SkipWithError("replay batch is missing");
      return;
    }
    workload.isolate.heap().Collect();
    state.ResumeTiming();
    const auto applied = workload.Apply(**next);
    state.PauseTiming();
    if (!applied || workload.model != workload.expected) {
      state.SkipWithError("list replay model failed validation");
      return;
    }
    state.counters["records"] = static_cast<double>((**next).operation_count());
    state.counters["model_bytes"] =
        static_cast<double>(workload.model.capacity() * sizeof(std::int64_t));
    const auto acknowledged = subscription.Acknowledge((**next).end_version());
    if (!acknowledged || !workload.IsExpected()) {
      state.SkipWithError("list replay cursor failed validation");
      return;
    }
    state.ResumeTiming();
  }
  state.SetItemsProcessed(state.iterations() * dimensions.count);
}

void BoundModel(benchmark::State& state, ListWork work) {
  ListWorkload workload;
  workload.PrepareSorter(state, work);
  const auto reader = CompileBenchmarkSource(state,
                                             "export func read(values: Reactive.list<int>): "
                                             "Reactive.read<Reactive.list<int>> { return values; } "
                                             "func main(): int { return 42; }",
                                             workload.isolate, NativeCodeTier::Optimized);
  if (!reader || state.skipped()) {
    return;
  }
  const auto factory = reader->FindFunction("read");
  if (!factory) {
    state.SkipWithError("bound model read factory is missing");
    return;
  }
  const auto dimensions = Dimensions(state, work);
  for (auto iteration : state) {
    benchmark::DoNotOptimize(iteration);
    state.PauseTiming();
    const auto prepared = workload.Prepare(
        dimensions, Observation::None,
        work == ListWork::Sort ? ContentOrder::Descending : ContentOrder::Ascending);
    if (!prepared) {
      state.SkipWithError("cannot prepare bound model");
      return;
    }
    const auto read =
        runtime::ExecuteNativeFunction(*reader, *factory, std::span(workload.retained).first(1));
    if (!read.Succeeded()) {
      state.SkipWithError(read.message);
      return;
    }
    std::uint32_t commits = 0;
    std::uint32_t effects = 0;
    std::size_t records = 0;
    auto binding = runtime::ReactiveReadBinding::SubscribeList(
        workload.isolate, read.value,
        {
            .commit = [&](runtime::NativeExecution&,
                          const std::optional<runtime::ReactiveListDelivery>& batch)
                -> std::expected<runtime::ReactiveCommit, ExecutionStatus> {
              ++commits;
              if (!batch) {
                return std::unexpected(ExecutionStatus::TypeError);
              }
              records += batch->operation_count();
              return workload.Apply(*batch).transform(
                  [] { return runtime::ReactiveCommit::Changed; });
            },
            .effect = [&] { ++effects; },
            .cleanup = {},
        });
    if (!binding || workload.isolate.scheduler().PumpOne() != runtime::FuturePumpStep::Executed ||
        workload.model != workload.expected) {
      state.SkipWithError("cannot mount bound model");
      return;
    }
    workload.PrepareExpected(work, dimensions.count);
    const auto mutated = workload.Mutate(work, dimensions.count);
    if (!mutated) {
      state.SkipWithError("cannot mutate bound model");
      return;
    }
    commits = 0;
    effects = 0;
    records = 0;
    auto& isolate = workload.isolate;
    isolate.heap().Collect();
    isolate.heap().ResetAllocationStatistics();
    isolate.reactivity().ResetStatistics();
    state.ResumeTiming();
    const auto delivered = isolate.scheduler().PumpOne();
    state.PauseTiming();
    if (delivered != runtime::FuturePumpStep::Executed || workload.model != workload.expected ||
        commits != 1 || effects != 1) {
      state.SkipWithError("bound model checkpoint failed validation");
      return;
    }
    state.counters["commits"] = commits;
    state.counters["effects"] = effects;
    state.counters["records"] = static_cast<double>(records);
    state.counters["model_bytes"] =
        static_cast<double>(workload.model.capacity() * sizeof(std::int64_t));
    state.counters["allocations"] =
        static_cast<double>(isolate.heap().allocation_statistics().count);
    state.counters["node_evaluations_per_batch"] =
        static_cast<double>(isolate.reactivity().statistics().computed_evaluations);
    binding->Dispose();
    state.ResumeTiming();
  }
  state.SetItemsProcessed(state.iterations() * dimensions.count);
}

void Mount(benchmark::State& state) {
  ListWorkload workload;
  const auto size = static_cast<std::uint32_t>(state.range(0));
  for (auto iteration : state) {
    benchmark::DoNotOptimize(iteration);
    state.PauseTiming();
    const auto prepared =
        workload.Prepare({.initial = size, .count = 0, .capacity = size}, Observation::None);
    if (!prepared) {
      state.SkipWithError("cannot prepare list mount");
      return;
    }
    auto& heap = workload.isolate.heap();
    heap.ResetAllocationStatistics();
    workload.isolate.reactivity().ResetStatistics();
    state.ResumeTiming();
    auto subscription = runtime::ReactiveListSubscription::Subscribe(
        workload.isolate, *workload.retained[0].AsObject());
    if (!subscription) {
      state.SkipWithError("cannot mount reactive list");
      return;
    }
    const auto initial = subscription->Next();
    state.PauseTiming();
    if (!initial || !*initial || !(**initial).IsInitial() || (**initial).end_length() != size) {
      state.SkipWithError("initial list cursor failed");
      return;
    }
    const auto statistics = heap.allocation_statistics();
    state.counters["allocations"] = static_cast<double>(statistics.count);
    state.counters["copy_bytes"] =
        static_cast<double>(workload.isolate.reactivity().statistics().initial_snapshot_bytes);
    const auto acknowledged = subscription->Acknowledge((**initial).end_version());
    if (!acknowledged) {
      state.SkipWithError("cannot acknowledge initial list cursor");
      return;
    }
    subscription->Dispose();
    state.ResumeTiming();
  }
  state.SetItemsProcessed(state.iterations() * size);
}

std::expected<runtime::HeapObject*, ExecutionStatus> CreateBorrowedStorage(
    runtime::Isolate& isolate,
    const runtime::ArrayLayout& layout,
    std::span<const runtime::Value> input,
    BorrowStorage storage) {
  auto& heap = isolate.heap();
  if (storage == BorrowStorage::List) {
    const auto created = runtime::ReactiveList::Create(isolate, layout, input);
    if (!created) {
      return std::unexpected(created.error());
    }
    return *created;
  }
  auto* array = heap.AllocateArray(layout, input.size());
  if (array == nullptr) {
    return std::unexpected(ExecutionStatus::OutOfMemory);
  }
  const auto owner = runtime::Value::Object(array);
  const runtime::RootRange root(heap, &owner, 1, std::nullopt);
  for (std::uint32_t index = 0; index < input.size(); ++index) {
    const auto stored = heap.SetElement(*array, index, input[index]);
    if (!stored) {
      return std::unexpected(runtime::ArrayExecutionStatus(stored.error()));
    }
  }
  return array;
}

template <class T>
void Borrow(benchmark::State& state, BorrowStorage storage) {
  runtime::Isolate isolate;
  auto& heap = isolate.heap();
  constexpr auto kKind =
      std::same_as<T, double> ? runtime::ValueKind::Double : runtime::ValueKind::Integer;
  const auto* layout = isolate.CreateArrayLayout({.element = {.kind = kKind}});
  const auto count = static_cast<std::size_t>(state.range(0));
  std::vector<runtime::Value> input(count);
  for (std::size_t index = 0; index < count; ++index) {
    if constexpr (std::same_as<T, double>) {
      input[index] = runtime::Value::Double(static_cast<double>(index));
    } else {
      input[index] = runtime::Value::Integer(static_cast<std::int64_t>(index));
    }
  }
  runtime::Value owner;
  const runtime::RootRange root(heap, &owner, 1, std::nullopt);
  const auto created = CreateBorrowedStorage(isolate, *layout, input, storage);
  if (!created) {
    state.SkipWithError("cannot create borrowed storage");
    return;
  }
  owner = runtime::Value::Object(*created);
  heap.WriteRootBarrier(std::span(&owner, 1));
  const auto integer_checksum = count * (count - 1) / 2;
  const auto expected = static_cast<T>(integer_checksum);
  heap.ResetAllocationStatistics();
  for (auto iteration : state) {
    benchmark::DoNotOptimize(iteration);
    T sum{};
    if (storage == BorrowStorage::List) {
      const auto borrowed = runtime::ReactiveListReadBorrow<T>::Enter(isolate, *owner.AsObject());
      if (!borrowed) {
        state.SkipWithError("reactive list borrow failed");
        return;
      }
      for (const auto value : borrowed->values()) {
        sum += value;
      }
    } else {
      // 普通数组基线只在无调用、无扩容的当前原生片段借用已保根的连续存储。
      const auto bytes = runtime::internal::ElementBytes(*owner.AsObject(), *layout, count);
      for (const auto value : runtime::ElementSlots<T>(bytes)) {
        sum += value;
      }
    }
    benchmark::DoNotOptimize(sum);
    if (sum != expected) {
      state.SkipWithError("borrowed traversal checksum failed");
      return;
    }
  }
  state.counters["allocations"] = static_cast<double>(heap.allocation_statistics().count);
  state.SetItemsProcessed(state.iterations() * static_cast<std::int64_t>(count));
}

BENCHMARK_CAPTURE(Produce, AppendIdle, ListWork::Append, Observation::None)
    ->Name("reactivity/list/push_unobserved")
    ->UseRealTime();
BENCHMARK_CAPTURE(Produce, AppendObserved, ListWork::Append, Observation::Incremental)
    ->Name("reactivity/list/push_journal")
    ->UseRealTime();
BENCHMARK_CAPTURE(Produce, ReplaceIdle, ListWork::Replace, Observation::None)
    ->Name("reactivity/list/set_unobserved")
    ->UseRealTime()
    ->Arg(kSmallBase)
    ->Arg(kLargeBase);
BENCHMARK_CAPTURE(Produce, ReplaceObserved, ListWork::Replace, Observation::Incremental)
    ->Name("reactivity/list/set_journal")
    ->UseRealTime()
    ->Arg(kSmallBase)
    ->Arg(kLargeBase);
BENCHMARK_CAPTURE(Produce, SpliceIdle, ListWork::HeadSplice, Observation::None)
    ->Name("reactivity/list/splice_unobserved")
    ->UseRealTime()
    ->Arg(kSmallBase)
    ->Arg(kLargeBase);
BENCHMARK_CAPTURE(Produce, SpliceObserved, ListWork::HeadSplice, Observation::Incremental)
    ->Name("reactivity/list/splice_journal")
    ->UseRealTime()
    ->Arg(kSmallBase)
    ->Arg(kLargeBase);
BENCHMARK_CAPTURE(Produce, SnapshotIdle, ListWork::SnapshotGrowth, Observation::None)
    ->Name("reactivity/list/snapshot_unobserved")
    ->UseRealTime();
BENCHMARK_CAPTURE(Produce, SnapshotObserved, ListWork::SnapshotGrowth, Observation::Incremental)
    ->Name("reactivity/list/snapshot_journal")
    ->UseRealTime();
BENCHMARK_CAPTURE(Produce, RepeatedSpliceIdle, ListWork::RepeatedSplice, Observation::None)
    ->Name("reactivity/list/repeated_splice_unobserved")
    ->UseRealTime()
    ->Arg(kSmallBase)
    ->Arg(kLargeBase);
BENCHMARK_CAPTURE(Produce,
                  RepeatedSpliceObserved,
                  ListWork::RepeatedSplice,
                  Observation::Incremental)
    ->Name("reactivity/list/repeated_splice_journal")
    ->UseRealTime()
    ->Arg(kSmallBase)
    ->Arg(kLargeBase);
BENCHMARK_CAPTURE(Produce, SortIdle, ListWork::Sort, Observation::None)
    ->Name("reactivity/list/sort_unobserved")
    ->UseRealTime()
    ->Arg(kSmallBase);
BENCHMARK_CAPTURE(Produce, SortObserved, ListWork::Sort, Observation::Incremental)
    ->Name("reactivity/list/sort_journal")
    ->UseRealTime()
    ->Arg(kSmallBase);
BENCHMARK_CAPTURE(Replay, Append, ListWork::Append)
    ->Name("reactivity/list/replay_push")
    ->UseRealTime();
BENCHMARK_CAPTURE(Replay, Replace, ListWork::Replace)
    ->Name("reactivity/list/replay_set")
    ->UseRealTime()
    ->Arg(kSmallBase)
    ->Arg(kLargeBase);
BENCHMARK_CAPTURE(Replay, Splice, ListWork::HeadSplice)
    ->Name("reactivity/list/replay_splice")
    ->UseRealTime()
    ->Arg(kSmallBase)
    ->Arg(kLargeBase);
BENCHMARK_CAPTURE(Replay, Snapshot, ListWork::SnapshotGrowth)
    ->Name("reactivity/list/replay_snapshot")
    ->UseRealTime();
BENCHMARK_CAPTURE(Replay, RepeatedSplice, ListWork::RepeatedSplice)
    ->Name("reactivity/list/replay_repeated_splice")
    ->UseRealTime()
    ->Arg(kSmallBase)
    ->Arg(kLargeBase);
BENCHMARK_CAPTURE(Replay, Sort, ListWork::Sort)
    ->Name("reactivity/list/replay_sort")
    ->UseRealTime()
    ->Arg(kSmallBase);
BENCHMARK_CAPTURE(BoundModel, Append, ListWork::Append)
    ->Name("reactivity/list/bind_push")
    ->UseRealTime();
BENCHMARK_CAPTURE(BoundModel, RepeatedSplice, ListWork::RepeatedSplice)
    ->Name("reactivity/list/bind_repeated_splice")
    ->UseRealTime()
    ->Arg(kSmallBase);
BENCHMARK_CAPTURE(BoundModel, Snapshot, ListWork::SnapshotGrowth)
    ->Name("reactivity/list/bind_snapshot")
    ->UseRealTime();
BENCHMARK_CAPTURE(BoundModel, Sort, ListWork::Sort)
    ->Name("reactivity/list/bind_sort")
    ->UseRealTime()
    ->Arg(kSmallBase);
BENCHMARK(Mount)->Name("reactivity/list/mount")->UseRealTime()->Arg(kSmallBase)->Arg(kLargeBase);
BENCHMARK_CAPTURE(Borrow<std::int64_t>, ListInt, BorrowStorage::List)
    ->Name("reactivity/list/borrow_int")
    ->UseRealTime()
    ->Arg(kSmallBase);
BENCHMARK_CAPTURE(Borrow<double>, ListDouble, BorrowStorage::List)
    ->Name("reactivity/list/borrow_double")
    ->UseRealTime()
    ->Arg(kSmallBase);
BENCHMARK_CAPTURE(Borrow<std::int64_t>, ArrayInt, BorrowStorage::Array)
    ->Name("reactivity/list/array_span_int")
    ->UseRealTime()
    ->Arg(kSmallBase);
BENCHMARK_CAPTURE(Borrow<double>, ArrayDouble, BorrowStorage::Array)
    ->Name("reactivity/list/array_span_double")
    ->UseRealTime()
    ->Arg(kSmallBase);

}  // namespace
}  // namespace vela::benchmarks
