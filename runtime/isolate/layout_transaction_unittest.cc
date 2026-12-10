#include <array>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <memory>
#include <span>
#include <utility>
#include <vector>

#include "gtest/gtest.h"

#include "runtime/heap/heap.h"
#include "runtime/heap/root_buffer.h"
#include "runtime/isolate/isolate.h"
#include "runtime/isolate/layout_buffer_pool.h"
#include "runtime/isolate/layout_transaction.h"
#include "runtime/isolate/program_layouts.h"
#include "runtime/native/native_metadata.h"
#include "runtime/value/object.h"
#include "runtime/value/value.h"

namespace vela::runtime {
namespace {

struct NativeMetadataTracerFixture final {
  NativeMetadataTracerFixture() : collectible(buffers), tracer(buffers, collectible) {}

  LayoutBufferPool buffers;
  NativeMetadataSet collectible;
  NativeMetadataTracer tracer;
};

TEST(LayoutTransactionTest, RollbackReleasesOnlyNewMetadataAndPreservesExistingObjects) {
  Isolate isolate(1);
  auto* original = isolate.CreateClassLayout(1, {});
  auto* object = isolate.heap().AllocateInstance(*original);
  ASSERT_NE(object, nullptr);
  Value value = Value::Object(object);
  RootRange root(isolate.heap(), &value, 1);
  const auto initial = isolate.layout_counts();
  {
    LayoutTransaction transaction(isolate);
    static_cast<void>(isolate.CreateCodeIdentity());
    auto* added = isolate.CreateClassLayout(1, {});
    const auto* array = isolate.CreateArrayLayout(
        {.element = {.kind = ValueKind::Object, .nominal = &added->nominal_type()}});
    const auto* collection = isolate.CreateCollectionLayout({
        .keys =
            {
                .element =
                    {
                        .kind = ValueKind::Object,
                        .object_kind = ObjectKind::Array,
                        .array = array,
                    },
            },
    });
    ASSERT_NE(collection, nullptr);
    const auto* signature = isolate.CreateTypeSignature({
        .parameters = {{.type = {.kind = ValueKind::Object, .nominal = &added->nominal_type()}}},
        .result = runtime::TypeConstraint{.kind = ValueKind::Integer},
    });
    EXPECT_EQ(isolate.CreateTypeSignature(*signature), signature);
    EXPECT_GT(isolate.layout_counts().classes, initial.classes);
  }
  EXPECT_EQ(isolate.layout_counts(), initial);
  isolate.heap().Collect();
  EXPECT_EQ(Heap::ClassOf(*value.AsObject()), original);
}

TEST(LayoutTransactionTest, CommittedMetadataCanOwnInstancesAfterTheTransactionEnds) {
  Isolate isolate;
  const auto initial = isolate.layout_counts();
  ClassLayout* layout = nullptr;
  {
    LayoutTransaction transaction(isolate);
    layout = isolate.CreateClassLayout(1, {});
    transaction.Commit();
  }
  EXPECT_EQ(isolate.layout_counts().classes, initial.classes + 1);
  auto* object = isolate.heap().AllocateInstance(*layout);
  ASSERT_NE(object, nullptr);
  EXPECT_EQ(Heap::ClassOf(*object), layout);
}

TEST(LayoutTransactionTest, RollbackClearsFixedLayoutOnAnExistingNominal) {
  Isolate isolate;
  auto* nominal = isolate.CreateNominalType({.interfaces = {}, .declaration = {}});
  ClassLayoutOptions options;
  options.nominal = nominal;
  const auto initial = isolate.layout_counts();
  {
    LayoutTransaction transaction(isolate);
    const auto* layout = isolate.CreateClassLayout(1, {}, options);
    EXPECT_EQ(nominal->fixed_layout(), layout);
  }
  EXPECT_EQ(isolate.layout_counts(), initial);
  EXPECT_EQ(nominal->fixed_layout(), nullptr);
  const auto* replacement = isolate.CreateClassLayout(2, {}, options);
  EXPECT_EQ(nominal->fixed_layout(), replacement);
  EXPECT_EQ(replacement->field_count(), 2U);
}

TEST(LayoutTransactionTest, RolledBackLayoutIdentitiesAreNotReusedByLaterTransactions) {
  constexpr int kTransactions = 8;
  Isolate isolate;
  std::uint64_t previous = 0;
  for (int iteration = 0; iteration < kTransactions; ++iteration) {
    LayoutTransaction transaction(isolate);
    const auto* layout = isolate.CreateClassLayout(1, {});
    EXPECT_GT(layout->id(), previous);
    previous = layout->id();
  }
  const auto* retained = isolate.CreateClassLayout(1, {});
  EXPECT_GT(retained->id(), previous);
}

TEST(LayoutTransactionTest, LiveLayoutAddressesSurvivePageReuseAndRollback) {
  constexpr std::size_t kBatch = 1024;
  Isolate isolate(std::numeric_limits<std::size_t>::max(), GcScheduling::kHostDriven);
  auto& heap = isolate.heap();
  const auto initial = isolate.layout_counts();
  std::array<Value, 2> keep;
  const RootRange roots(heap, keep.data(), keep.size());
  std::array<const ClassLayout*, 2> layouts{};
  std::array<const NominalType*, 2> nominals{};
  {
    LayoutTransaction transaction(isolate, LayoutLifetime::Collectible);
    for (std::size_t index = 0; index < kBatch; ++index) {
      const auto* layout = isolate.CreateClassLayout(0, {});
      if (index == 0 || index == kBatch - 1) {
        const auto position = index == 0 ? 0U : 1U;
        layouts[position] = layout;
        nominals[position] = &layout->nominal_type();
        keep[position] = Value::Object(heap.AllocateInstance(*layout));
        ASSERT_NE(keep[position].AsObject(), nullptr);
      }
    }
    transaction.CommitImage();
  }
  heap.Collect();
  EXPECT_EQ(isolate.layout_counts().classes, initial.classes + keep.size());
  {
    LayoutTransaction rollback(isolate);
    for (std::size_t index = 0; index < kBatch; ++index) {
      ASSERT_NE(isolate.CreateClassLayout(0, {}), nullptr);
    }
  }
  for (std::size_t index = 0; index < keep.size(); ++index) {
    ASSERT_EQ(Heap::ClassOf(*keep[index].AsObject()), layouts[index]);
    EXPECT_EQ(&layouts[index]->nominal_type(), nominals[index]);
    EXPECT_EQ(nominals[index]->fixed_layout(), layouts[index]);
  }
  keep.fill(Value::Null());
  heap.Collect();
  EXPECT_EQ(isolate.layout_counts(), initial);
}

TEST(LayoutTransactionTest, DeferredMetadataCollectionVisitsPromotedAndNewObjects) {
  Isolate isolate(std::numeric_limits<std::size_t>::max(), GcScheduling::kHostDriven,
                  GcStrategy::kGenerational);
  auto& heap = isolate.heap();
  const auto initial = isolate.layout_counts();
  const TypeSignature* first = nullptr;
  const TypeSignature* second = nullptr;
  {
    LayoutTransaction creation(isolate, LayoutLifetime::Collectible);
    first = isolate.CreateTypeSignature(
        {.parameters = {}, .result = TypeConstraint{.kind = ValueKind::Integer}});
    second = isolate.CreateTypeSignature(
        {.parameters = {}, .result = TypeConstraint{.kind = ValueKind::Double}});
    creation.CommitStructural();
  }
  std::array<Value, 2> keep;
  const RootRange roots(heap, keep.data(), keep.size());
  keep[0] = Value::Object(heap.AllocateIntegerFuture(1, first));
  ASSERT_NE(keep[0].AsObject(), nullptr);
  {
    LayoutTransaction transaction(isolate);
    heap.Collect();
    keep[1] = Value::Object(heap.AllocateIntegerFuture(2, second));
    ASSERT_NE(keep[1].AsObject(), nullptr);
    transaction.Commit();
  }
  // 收尾延迟到事务退出。两份签名此时分别由老对象链和新对象链保活。
  EXPECT_EQ(isolate.layout_counts().signatures, initial.signatures + keep.size());
  keep.fill(Value::Null());
  heap.Collect();
  EXPECT_EQ(isolate.layout_counts(), initial);
}

TEST(LayoutTransactionTest, SignatureIndexSurvivesOwnerSwapAndRollback) {
  Isolate isolate(std::numeric_limits<std::size_t>::max(), GcScheduling::kHostDriven);
  auto& heap = isolate.heap();
  const auto initial = isolate.layout_counts();
  TypeSignature discarded{.parameters = {}, .result = TypeConstraint{.kind = ValueKind::Integer}};
  TypeSignature retained{.parameters = {}, .result = TypeConstraint{.kind = ValueKind::Double}};
  const TypeSignature* signature = nullptr;
  {
    LayoutTransaction transaction(isolate, LayoutLifetime::Collectible);
    static_cast<void>(isolate.CreateTypeSignature(discarded));
    signature = isolate.CreateTypeSignature(retained);
    transaction.CommitStructural();
  }
  const TypeConstraint type{.kind = ValueKind::Object, .signature = signature};
  const RootRange root(heap, std::span(&type, 1));
  heap.Collect();
  EXPECT_EQ(isolate.layout_counts().signatures, initial.signatures + 1);
  EXPECT_EQ(isolate.CreateTypeSignature(retained), signature);

  {
    LayoutTransaction rollback(isolate);
    ASSERT_NE(isolate.CreateTypeSignature(discarded), nullptr);
  }
  EXPECT_EQ(isolate.layout_counts().signatures, initial.signatures + 1);
  const auto* restored = isolate.CreateTypeSignature(discarded);
  ASSERT_NE(restored, nullptr);
  EXPECT_EQ(*restored, discarded);
  EXPECT_EQ(isolate.CreateTypeSignature(retained), signature);
}

TEST(LayoutTransactionTest, SignatureInterningUsesParametersAcrossStoragePlacements) {
  constexpr std::size_t kReservedParameters = 8;
  Isolate isolate;
  TypeSignature inline_signature{
      .parameters = {{.type = {.kind = ValueKind::Integer}, .optional = true}},
      .result = TypeConstraint{.kind = ValueKind::String},
  };
  auto allocated_signature = inline_signature;
  allocated_signature.parameters.reserve(kReservedParameters);
  const auto* original = isolate.CreateTypeSignature(inline_signature);
  EXPECT_EQ(isolate.CreateTypeSignature(allocated_signature), original);
  allocated_signature.parameters.push_back({.type = {.kind = ValueKind::Double}, .rest = true});
  const auto* extended = isolate.CreateTypeSignature(allocated_signature);
  EXPECT_NE(extended, original);
  EXPECT_EQ(isolate.CreateTypeSignature(*extended), extended);
  allocated_signature.parameters.pop_back();
  EXPECT_EQ(isolate.CreateTypeSignature(allocated_signature), original);
}

TEST(LayoutTransactionTest, WideSignatureBuffersDrainBeforeCollectionCompletes) {
  constexpr std::size_t kParameters = 262144;
  Isolate isolate(std::numeric_limits<std::size_t>::max(), GcScheduling::kHostDriven);
  auto& heap = isolate.heap();
  const auto initial = isolate.layout_counts();
  {
    LayoutTransaction transaction(isolate, LayoutLifetime::Collectible);
    static_cast<void>(isolate.CreateTypeSignature({
        .parameters = TypeSignature::Parameters(
            kParameters, TypeSignature::Parameter{.type = {.kind = ValueKind::Integer}}),
    }));
    transaction.CommitStructural();
  }
  heap.StartCollection();
  std::size_t after_signature_retirement = 0;
  while (heap.IsCollecting()) {
    heap.Step(1);
    if (isolate.layout_counts().signatures == initial.signatures) {
      ++after_signature_retirement;
    }
  }
#ifdef _WIN32
  EXPECT_GT(after_signature_retirement, 16);
#else
  EXPECT_GT(after_signature_retirement, 1);
#endif
  EXPECT_EQ(isolate.layout_counts(), initial);
}

TEST(LayoutTransactionTest, MetadataScanRetainsLateObjectsAndRestartsAcrossRollback) {
  constexpr std::size_t kObjects = 8192;
  constexpr std::size_t kStepsBeforeLatePublication = 24;
  Isolate isolate(std::numeric_limits<std::size_t>::max(), GcScheduling::kHostDriven);
  auto& heap = isolate.heap();
  const auto initial = isolate.layout_counts();
  const auto* object_layout = isolate.CreateClassLayout(0, {});
  const ArrayLayout* retained = nullptr;
  const ArrayLayout* late = nullptr;
  {
    LayoutTransaction transaction(isolate, LayoutLifetime::Collectible);
    retained = isolate.CreateArrayLayout({.element = {.kind = ValueKind::String}});
    late = isolate.CreateArrayLayout({.element = {.kind = ValueKind::Integer, .nullable = true}});
    transaction.CommitStructural();
  }
  const TypeConstraint type{
      .kind = ValueKind::Object,
      .object_kind = ObjectKind::Array,
      .array = retained,
  };
  const RootRange root(heap, std::span(&type, 1));
  RootBuffer objects(heap, kObjects + 1);
  ASSERT_TRUE(objects.IsAllocated());
  for (std::size_t index = 0; index < kObjects; ++index) {
    auto* object = heap.AllocateInstance(*object_layout);
    ASSERT_NE(object, nullptr);
    objects.Set(index, Value::Object(object));
  }
  heap.StartCollection();
  while (heap.phase() == GcPhase::Roots) {
    heap.Step(1);
  }
  // 全部对象存活，直接进入元数据扫描。推进到已扫描部分存活实例后再发布新对象。
  for (std::size_t index = 0; index < kStepsBeforeLatePublication; ++index) {
    heap.Step(1);
  }
  ASSERT_EQ(heap.phase(), GcPhase::Sweep);
  EXPECT_EQ(isolate.layout_counts().arrays, initial.arrays + 2);
  auto* added = heap.AllocateArray(*late, 0);
  ASSERT_NE(added, nullptr);
  objects.Set(kObjects, Value::Object(added));
  {
    // 回滚取消扫描快照；它不能再持有或遍历已被回滚释放的布局。
    LayoutTransaction transaction(isolate);
    const auto* temporary = isolate.CreateClassLayout(3, {});
    ASSERT_NE(temporary, nullptr);
  }
  heap.FinishCollection();
  EXPECT_EQ(heap.object_count(), kObjects + 1);
  EXPECT_EQ(isolate.layout_counts().arrays, initial.arrays + 2);
  EXPECT_EQ(isolate.layout_counts().classes, initial.classes + 1);
  objects.Set(kObjects, Value::Null());
  heap.Collect();
  EXPECT_EQ(isolate.layout_counts().arrays, initial.arrays + 1);
  EXPECT_EQ(heap.object_count(), kObjects);
}

TEST(NativeMetadataTracerTest, SplitsWideSignaturesAndCompletesDeepTypeGraphsIteratively) {
  constexpr std::size_t kParameters = 512;
  constexpr std::size_t kDepth = 4096;
  constexpr std::size_t kTraceBudget = 16;
  Isolate isolate;
  const auto* layout = isolate.CreateClassLayout(0, {});
  const auto* signature = isolate.CreateTypeSignature({
      .parameters = TypeSignature::Parameters(
          kParameters,
          TypeSignature::Parameter{
              .type = {.kind = ValueKind::Object, .nominal = &layout->nominal_type()},
          }),
  });
  NativeMetadataTracerFixture fixture;
  auto& tracer = fixture.tracer;
  tracer.Mark(signature);
  EXPECT_TRUE(tracer.IsTracing());
  EXPECT_FALSE(tracer.reached().nominals.Has(&layout->nominal_type()));
  tracer.TraceStep(1);
  EXPECT_FALSE(tracer.reached().nominals.Has(&layout->nominal_type()));
  tracer.Finish();
  EXPECT_TRUE(tracer.reached().nominals.Has(&layout->nominal_type()));
  EXPECT_TRUE(tracer.reached().classes.Has(layout));
  EXPECT_FALSE(tracer.IsTracing());

  TypeConstraint element{.kind = ValueKind::Integer};
  for (std::size_t depth = 0; depth < kDepth; ++depth) {
    element = {
        .kind = ValueKind::Object,
        .object_kind = ObjectKind::Array,
        .array = isolate.CreateArrayLayout({.element = element}),
    };
  }
  tracer.Mark(element);
  tracer.TraceStep(kTraceBudget);
  EXPECT_TRUE(tracer.IsTracing());
  tracer.Finish();
  EXPECT_EQ(tracer.reached().arrays.size(), kDepth);
  constexpr std::size_t kClearBudget = 32;
  tracer.ClearStep(kClearBudget);
  EXPECT_EQ(tracer.reached().arrays.size(), kDepth - kClearBudget + 2);
  while (!tracer.reached().IsEmpty()) {
    tracer.ClearStep(kClearBudget);
  }
  tracer.Mark(element);
  tracer.Finish();
  EXPECT_EQ(tracer.reached().arrays.size(), kDepth);
}

TEST(LayoutTransactionTest, MetadataTypeRootCursorHandlesRemovalAndLatePublication) {
  constexpr std::size_t kRootCount = 65536;
  Isolate isolate(std::numeric_limits<std::size_t>::max(), GcScheduling::kHostDriven);
  auto& heap = isolate.heap();
  const auto initial = isolate.layout_counts();
  TypeConstraint first;
  TypeConstraint second;
  {
    LayoutTransaction transaction(isolate, LayoutLifetime::Collectible);
    first = {
        .kind = ValueKind::Object,
        .object_kind = ObjectKind::Array,
        .array = isolate.CreateArrayLayout({.element = {.kind = ValueKind::String}}),
    };
    second = {
        .kind = ValueKind::Object,
        .object_kind = ObjectKind::Array,
        .array = isolate.CreateArrayLayout({.element = {.kind = ValueKind::Integer}}),
    };
    transaction.CommitStructural();
  }
  std::vector<TypeConstraint> types(kRootCount, first);
  auto roots = std::make_unique<RootRange>(heap, std::span<const TypeConstraint>(types));
  heap.StartCollection();
  constexpr std::size_t kEarlySteps = 4;
  for (std::size_t index = 0; index < kEarlySteps; ++index) {
    heap.Step(1);
  }
  ASSERT_TRUE(heap.IsCollecting());
  const RootRange late(heap, std::span(&second, 1));
  roots.reset();
  types.clear();
  heap.Collect();
  EXPECT_EQ(isolate.layout_counts().arrays, initial.arrays + 1);
  EXPECT_EQ(second.array->element.kind, ValueKind::Integer);
}

TEST(NativeMetadataTracerTest, ParameterBatchKeepsTheUnscannedSuffixForTheNextStep) {
  constexpr std::size_t kBatch = 64;
  Isolate isolate;
  const auto* first = isolate.CreateClassLayout(0, {});
  const auto* last = isolate.CreateClassLayout(0, {});
  TypeSignature::Parameters parameters;
  for (std::size_t index = 0; index < 2 * kBatch; ++index) {
    parameters.push_back({
        .type =
            {
                .kind = ValueKind::Object,
                .nominal = index < kBatch ? &first->nominal_type() : &last->nominal_type(),
            },
    });
  }
  const auto* signature = isolate.CreateTypeSignature({.parameters = std::move(parameters)});
  NativeMetadataTracerFixture fixture;
  auto& tracer = fixture.tracer;
  tracer.Mark(signature);
  tracer.TraceStep(1);
  EXPECT_FALSE(tracer.reached().nominals.Has(&first->nominal_type()));
  tracer.TraceStep(kBatch);
  EXPECT_TRUE(tracer.reached().nominals.Has(&first->nominal_type()));
  EXPECT_FALSE(tracer.reached().nominals.Has(&last->nominal_type()));
  EXPECT_TRUE(tracer.IsTracing());
  tracer.Finish();
  EXPECT_TRUE(tracer.reached().nominals.Has(&last->nominal_type()));
  EXPECT_FALSE(tracer.IsTracing());
}

TEST(NativeMetadataTracerTest, ProgramLayoutRootsShareTheTraceBudget) {
  Isolate isolate;
  const auto* first = isolate.CreateArrayLayout({.element = {.kind = ValueKind::Integer}});
  const auto* second = isolate.CreateArrayLayout({.element = {.kind = ValueKind::String}});
  const ProgramLayouts layouts{
      .classes = {},
      .arrays = {first, second},
      .collections = {},
      .interfaces = {},
      .types = {},
  };
  NativeMetadataTracerFixture fixture;
  auto& tracer = fixture.tracer;
  tracer.Mark(layouts);

  tracer.TraceStep(2);
  EXPECT_TRUE(tracer.reached().arrays.Has(first));
  EXPECT_TRUE(tracer.reached().arrays.Has(second));
  EXPECT_TRUE(tracer.IsTracing());
  tracer.Finish();
  EXPECT_FALSE(tracer.IsTracing());
}

TEST(NativeMetadataTracerTest, SignatureChainResumesAtItsBudgetAndPreservesTerminalBranches) {
  constexpr std::size_t kBudget = 64;
  std::array<TypeSignature, (2 * kBudget) + 1> chain;
  for (std::size_t index = 0; index + 1 < chain.size(); ++index) {
    chain[index].result = TypeConstraint{.signature = &chain[index + 1]};
  }
  const ArrayLayout parameter{.element = {.kind = ValueKind::String}};
  const ArrayLayout result{.element = {.kind = ValueKind::Boolean}};
  const ArrayLayout narrowed{.element = {.kind = ValueKind::Integer}};
  const ArrayLayout false_narrowed{.element = {.kind = ValueKind::Double}};
  const TypeSignature shared;
  auto& terminal = chain.back();
  terminal.parameters.push_back({.type = {.array = &parameter}});
  terminal.result = TypeConstraint{.array = &result, .signature = &shared};
  terminal.narrowed_parameter = TypeConstraint{.array = &narrowed};
  terminal.false_narrowed_parameter = TypeConstraint{.array = &false_narrowed};
  NativeMetadataTracerFixture fixture;
  auto& tracer = fixture.tracer;
  tracer.Mark(&chain.front());
  tracer.TraceStep(0);
  EXPECT_EQ(tracer.reached().signatures.size(), 1U);
  tracer.TraceStep(kBudget);
  EXPECT_EQ(tracer.reached().signatures.size(), kBudget + 1);
  EXPECT_FALSE(tracer.reached().signatures.Has(&chain[kBudget + 1]));
  tracer.TraceStep(kBudget);
  EXPECT_EQ(tracer.reached().signatures.size(), chain.size());
  EXPECT_TRUE(tracer.reached().arrays.IsEmpty());
  EXPECT_TRUE(tracer.IsTracing());
  tracer.TraceStep(1);
  EXPECT_TRUE(tracer.reached().signatures.Has(&shared));
  EXPECT_TRUE(tracer.reached().arrays.Has(&result));
  EXPECT_TRUE(tracer.reached().arrays.Has(&narrowed));
  EXPECT_TRUE(tracer.reached().arrays.Has(&false_narrowed));
  EXPECT_FALSE(tracer.reached().arrays.Has(&parameter));
  tracer.Finish();
  EXPECT_TRUE(tracer.reached().arrays.Has(&parameter));
  EXPECT_FALSE(tracer.IsTracing());
}

TEST(NativeMetadataTracerTest, SignatureChainStopsAtAnAlreadyReachedCycle) {
  constexpr std::size_t kBudget = 64;
  std::array<TypeSignature, kBudget + 1> chain;
  for (std::size_t index = 0; index < chain.size(); ++index) {
    chain[index].result = TypeConstraint{.signature = &chain[(index + 1) % chain.size()]};
  }
  NativeMetadataTracerFixture fixture;
  auto& tracer = fixture.tracer;
  tracer.Mark(&chain.front());
  tracer.TraceStep(kBudget);
  EXPECT_EQ(tracer.reached().signatures.size(), chain.size());
  EXPECT_TRUE(tracer.IsTracing());
  tracer.TraceStep(1);
  EXPECT_FALSE(tracer.IsTracing());
  tracer.Mark(&chain.front());
  EXPECT_FALSE(tracer.IsTracing());
  tracer.ClearStep(chain.size());
  EXPECT_TRUE(tracer.reached().IsEmpty());
  tracer.Mark(&chain.front());
  tracer.TraceStep(chain.size());
  EXPECT_EQ(tracer.reached().signatures.size(), chain.size());
  EXPECT_FALSE(tracer.IsTracing());
}

TEST(LayoutTransactionTest, MetadataCompletionPreservesHeapOnlyTypesAndReclaimsUnreachableTypes) {
  Isolate isolate(std::numeric_limits<std::size_t>::max(), GcScheduling::kHostDriven);
  auto& heap = isolate.heap();
  const auto initial = isolate.layout_counts();
  const ArrayLayout* rooted = nullptr;
  const ArrayLayout* heap_only = nullptr;
  {
    LayoutTransaction transaction(isolate, LayoutLifetime::Collectible);
    rooted = isolate.CreateArrayLayout({.element = {.kind = ValueKind::String}});
    heap_only = isolate.CreateArrayLayout({.element = {.kind = ValueKind::Integer}});
    static_cast<void>(isolate.CreateArrayLayout({.element = {.kind = ValueKind::Boolean}}));
    transaction.CommitStructural();
  }
  const TypeConstraint type{
      .kind = ValueKind::Object,
      .object_kind = ObjectKind::Array,
      .array = rooted,
  };
  const RootRange type_root(heap, std::span(&type, 1));
  auto array = Value::Object(heap.AllocateArray(*heap_only, 0));
  ASSERT_NE(array.AsObject(), nullptr);
  const RootRange array_root(heap, &array, 1);
  heap.Collect();
  EXPECT_EQ(isolate.layout_counts().arrays, initial.arrays + 2);
  EXPECT_EQ(Heap::TypeOf(array).array, heap_only);
  array = Value::Null();
  heap.Collect();
  EXPECT_EQ(isolate.layout_counts().arrays, initial.arrays + 1);
  EXPECT_EQ(rooted->element.kind, ValueKind::String);
}

TEST(LayoutTransactionTest, PermanentSignatureSeedsItsCollectibleChildAfterOtherTypesRetire) {
  Isolate isolate(std::numeric_limits<std::size_t>::max(), GcScheduling::kHostDriven);
  auto& heap = isolate.heap();
  const auto initial = isolate.layout_counts();
  const ArrayLayout* retained = nullptr;
  {
    LayoutTransaction transaction(isolate, LayoutLifetime::Collectible);
    retained = isolate.CreateArrayLayout({.element = {.kind = ValueKind::String}});
    static_cast<void>(isolate.CreateArrayLayout({.element = {.kind = ValueKind::Boolean}}));
    transaction.CommitStructural();
  }
  const TypeConstraint result{
      .kind = ValueKind::Object,
      .object_kind = ObjectKind::Array,
      .array = retained,
  };
  const auto* signature = isolate.CreateTypeSignature({.parameters = {}, .result = result});
  ASSERT_TRUE(signature->result.has_value());
  for (std::size_t cycle = 0; cycle < 2; ++cycle) {
    heap.Collect();
    EXPECT_EQ(isolate.layout_counts().arrays, initial.arrays + 1);
    EXPECT_EQ(signature->result->array, retained);
    EXPECT_EQ(retained->element.kind, ValueKind::String);
  }
}

TEST(NativeMetadataTracerTest, CoverageYieldsAcrossDistinctEntriesAndRestartsAfterClearing) {
  Isolate isolate;
  const auto* first = isolate.CreateArrayLayout({.element = {.kind = ValueKind::Integer}});
  const auto* second = isolate.CreateArrayLayout({.element = {.kind = ValueKind::String}});
  const auto* permanent = isolate.CreateClassLayout(0, {});
  NativeMetadataTracerFixture fixture;
  auto& collectible = fixture.collectible;
  collectible.arrays.Insert(first);
  collectible.arrays.Insert(second);
  auto& tracer = fixture.tracer;
  tracer.Mark(permanent);
  tracer.Mark(first);
  tracer.Mark(first);
  tracer.Mark(second);
  tracer.Finish();
  using Coverage = NativeMetadataTracer::Coverage;
  EXPECT_EQ(tracer.CheckCollectibleStep(1), Coverage::Pending);
  EXPECT_EQ(tracer.CheckCollectibleStep(8), Coverage::Complete);
  while (!tracer.reached().IsEmpty()) {
    tracer.ClearStep(1);
  }
  EXPECT_EQ(tracer.CheckCollectibleStep(8), Coverage::Incomplete);
}

TEST(NativeMetadataTracerTest, CoverageBudgetsCollectibleEntriesAndFindsAnUnmarkedGap) {
  const std::array<ArrayLayout, 7> layouts{};
  constexpr auto kUnmarkedIndex = 5U;
  NativeMetadataTracerFixture fixture;
  auto& collectible = fixture.collectible;
  for (const auto index : {1U, 3U, kUnmarkedIndex}) {
    collectible.arrays.Insert(&layouts[index]);
  }
  auto& tracer = fixture.tracer;
  for (const auto index : {0U, 1U, 2U, 3U, 4U, 6U}) {
    tracer.Mark(&layouts[index]);
  }
  tracer.Finish();
  using Coverage = NativeMetadataTracer::Coverage;
  EXPECT_EQ(tracer.CheckCollectibleStep(1), Coverage::Pending);
  EXPECT_EQ(tracer.CheckCollectibleStep(1), Coverage::Pending);
  // 已访问的可回收项提升为永久项，不会使下一片的逻辑地址游标失效。
  collectible.arrays.Erase(&layouts[1]);
  EXPECT_EQ(tracer.CheckCollectibleStep(1), Coverage::Incomplete);
  tracer.Mark(&layouts[kUnmarkedIndex]);
  tracer.Finish();
  EXPECT_EQ(tracer.CheckCollectibleStep(8), Coverage::Complete);
}

}  // namespace
}  // namespace vela::runtime
