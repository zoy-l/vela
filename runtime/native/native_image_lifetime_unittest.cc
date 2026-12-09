#include "runtime/isolate/member_table.h"
#include "runtime/native/native_instance.h"

#include <array>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <memory>
#include <span>
#include <string>
#include <utility>
#include <vector>

#include <gtest/gtest.h>

#include "base/execution_status.h"
#include "base/layout_description.h"
#include "runtime/async/future.h"
#include "runtime/heap/heap.h"
#include "runtime/isolate/isolate.h"
#include "runtime/isolate/layout_transaction.h"
#include "runtime/native/native_abi.h"
#include "runtime/native/native_async.h"
#include "runtime/native/native_image.h"
#include "runtime/native/native_image_test_support.h"
#include "runtime/native/native_program_state.h"
#include "runtime/reflection/reflection_index.h"
#include "runtime/strings/string.h"
#include "runtime/testing/gc_test_support.h"
#include "runtime/value/object.h"
#include "runtime/value/value.h"

namespace vela::runtime {
namespace {

using test::Table;
using test::Text;

NativeFieldCache* AllocateFieldCaches(Heap& heap, std::size_t count) {
  // 此处构造人工退休负载，计数独立于映像字段依赖；元素与生产者共用 NativeFieldCache。
  auto* caches =
      static_cast<NativeFieldCache*>(heap.AllocateNative(count * sizeof(NativeFieldCache)));
  if (caches != nullptr) {
    std::uninitialized_value_construct_n(caches, count);
  }
  return caches;
}

template <class Image>
void ExpectIncrementalImageRetirement(Heap& heap, const std::weak_ptr<Image>& lifetime) {
  heap.StartCollection();
  test::FinishMarking(heap);
  heap.Step(1);
  ASSERT_EQ(heap.object_count(), 0U);
  ASSERT_EQ(heap.phase(), GcPhase::Sweep);
  EXPECT_FALSE(lifetime.expired());
  heap.Step(1);
  EXPECT_FALSE(lifetime.expired());
  EXPECT_TRUE(heap.IsCollecting());
  heap.FinishCollection();
  EXPECT_TRUE(lifetime.expired());
}

TEST(NativeImageLifetimeTest, RetiredProgramRetainsImageUntilAllCacheBatchesFinish) {
  constexpr std::size_t kCaches = 1024;
  Isolate isolate(std::numeric_limits<std::size_t>::max(), GcScheduling::kHostDriven);
  auto& heap = isolate.heap();
  const auto initial = isolate.layout_counts();
  auto image = std::make_shared<NativeImage>(test::EmptyImage());
  const std::weak_ptr<NativeImage> lifetime = image;
  auto state = std::make_unique<NativeProgramState>(NativeHostTarget::Generic);
  state->isolate = &isolate;
  state->image = image.get();
  state->image_owner = std::move(image);
  state->field_caches.resize(kCaches);
  state->call_signatures.resize(kCaches);
  std::vector<std::string> names(kCaches);
  std::vector<MemberTable::Member> members(kCaches);
  for (std::size_t index = 0; index < kCaches; ++index) {
    constexpr std::size_t kFields = 8;
    auto* caches = AllocateFieldCaches(heap, kFields);
    ASSERT_NE(caches, nullptr);
    state->field_caches[index] = std::span(caches, kFields);
    state->call_signatures[index] = state->call_signature_pool.Create();
    names[index] = "retired_member_with_borrowed_name_" + std::to_string(index);
    members[index].name = names[index];
  }
  const std::array types{TypeConstraint{.kind = ValueKind::String}};
  state->members = MemberTable(isolate.layout_buffers(), types, members);
  ASSERT_NE(heap.AllocateNativeProgram(std::move(state)), nullptr);
  ExpectIncrementalImageRetirement(heap, lifetime);
  EXPECT_EQ(isolate.layout_counts(), initial);
}

TEST(NativeImageLifetimeTest, FailedProgramConstructionReleasesPartiallyPreparedFieldCaches) {
  constexpr std::size_t kFields = 8;
  constexpr std::size_t kBytes = sizeof(NativeFieldCache) * kFields;
  Isolate isolate(std::numeric_limits<std::size_t>::max(), GcScheduling::kHostDriven);
  auto& heap = isolate.heap();
  const auto baseline = heap.allocated_bytes();
  auto state = std::make_unique<NativeProgramState>(NativeHostTarget::Generic);
  state->isolate = &isolate;
  auto* caches = AllocateFieldCaches(heap, kFields);
  ASSERT_NE(caches, nullptr);
  state->field_caches.emplace_back(caches, kFields);
  heap.SetAllocationCountLimit(heap.allocation_statistics().count);
  EXPECT_EQ(heap.AllocateNative(kBytes), nullptr);
  state.reset();
  EXPECT_EQ(heap.allocated_bytes(), baseline);
}

TEST(NativeImageLifetimeTest, RetiredCacheBatchesPreserveNeighborBuffersAndTheirAccounting) {
  constexpr std::size_t kCaches = 2048;
  constexpr std::size_t kRetainedFields = 3;
  constexpr std::uint64_t kFirstLayout = 17;
  constexpr std::uint64_t kLastLayout = 31;
  constexpr std::size_t kEmptyCacheStride = 11;
  constexpr std::array<std::size_t, 5> kFieldCounts{1, 2, 8, 32, 256};
  Isolate isolate(std::numeric_limits<std::size_t>::max(), GcScheduling::kHostDriven);
  auto& heap = isolate.heap();
  auto* retained = AllocateFieldCaches(heap, kRetainedFields);
  ASSERT_NE(retained, nullptr);
  const auto retained_fields = std::span(retained, kRetainedFields);
  retained_fields.front().layout_id = kFirstLayout;
  retained_fields.back().layout_id = kLastLayout;
  const auto retained_bytes = heap.allocated_bytes();
  const auto image = test::EmptyImage();
  for (std::size_t cycle = 0; cycle < 2; ++cycle) {
    auto state = std::make_unique<NativeProgramState>(NativeHostTarget::Generic);
    state->isolate = &isolate;
    state->image = &image;
    state->field_caches.resize(kCaches);
    for (std::size_t index = 0; index < kCaches; ++index) {
      if (index % kEmptyCacheStride == 0) {
        continue;
      }
      const auto count = kFieldCounts[index % kFieldCounts.size()];
      auto* cache = AllocateFieldCaches(heap, count);
      ASSERT_NE(cache, nullptr);
      state->field_caches[index] = std::span(cache, count);
    }
    ASSERT_NE(heap.AllocateNativeProgram(std::move(state)), nullptr);
    heap.Collect();
    EXPECT_EQ(heap.object_count(), 0U);
    EXPECT_EQ(heap.allocated_bytes(), retained_bytes);
    EXPECT_EQ(retained_fields.front().layout_id, kFirstLayout);
    EXPECT_EQ(retained_fields.back().layout_id, kLastLayout);
  }
  heap.FreeNative(retained);
  EXPECT_EQ(heap.allocated_bytes(), 0U);
}

TEST(NativeImageLifetimeTest, RetiredReflectionRetainsImageAndDrainsAllNativeStorage) {
  constexpr std::size_t kMembers = 1024;
  Isolate isolate(std::numeric_limits<std::size_t>::max(), GcScheduling::kHostDriven);
  auto& heap = isolate.heap();
  const auto baseline = heap.allocated_bytes();
  std::vector<NativeReflectionMember> members(kMembers);
  for (std::size_t index = 0; index < kMembers; ++index) {
    members[index].declaration = DeclarationId{index + 1};
  }
  const std::array<NativeReflectionType, 1> descriptions{};
  const std::array<TypeConstraint, 1> types{TypeConstraint{.kind = ValueKind::String}};
  auto image = std::make_shared<NativeImage>(test::EmptyImage());
  image->reflection_types = test::Table(descriptions);
  image->reflection_members = {.data = members.data(), .size = members.size()};
  const std::weak_ptr<NativeImage> lifetime = image;
  auto state = std::make_unique<NativeProgramState>(NativeHostTarget::Generic);
  state->isolate = &isolate;
  state->image = image.get();
  state->image_owner = std::move(image);
  auto reflection = ReflectionIndex::Create(heap, *state->image, types);
  ASSERT_TRUE(reflection);
  state->reflection = std::move(*reflection);
  for (const auto& member : members) {
    ASSERT_TRUE(state->reflection->Signature(member));
  }
  ASSERT_NE(heap.AllocateNativeProgram(std::move(state)), nullptr);
  ExpectIncrementalImageRetirement(heap, lifetime);
  EXPECT_EQ(heap.allocated_bytes(), baseline);
}

// 动态代码所有者同时提供映像及其全部借用表；别名 shared_ptr 不能只保活映像头。
struct AsyncImage final {
  AsyncImage() {
    types.front().kind = static_cast<std::uint32_t>(layout::Type::Kind::Future);
    signatures.front().name = Text("Future<int>");
    signatures.front().result.kind = static_cast<std::uint32_t>(layout::Type::Kind::Int);
    signatures.front().has_result = 1;
    functions.front().name = Text("previousAsync");
    functions.front().result_type = 0;
    functions.front().flags = kNativeAsyncFunction;
    strings.front() = test::String("old");
    image.types = Table(types);
    image.signatures = Table(signatures);
    image.functions = Table(functions);
    image.strings = Table(strings);
  }

  NativeImage image = test::EmptyImage();
  std::array<NativeTypeDescription, 1> types;
  std::array<NativeSignatureDescription, 1> signatures;
  std::array<NativeFunctionDescription, 1> functions;
  std::array<NativeStringDescription, 1> strings;
};

std::uint8_t ResumePreviousVersion(NativeExecution* execution, NativeResumeState* state) noexcept {
  NativeValue completion;
  const auto status = vela_native_v1_resume_outcome(execution, state, &completion);
  if (static_cast<ExecutionStatus>(status) != ExecutionStatus::Returned) {
    return status;
  }
  const auto constants = test::InstanceConstants(execution->instance());
  const auto constant = constants.front().AsString()->value();
  const auto value =
      DecodeNativeValue(completion).AsInteger() + static_cast<std::int64_t>(constant.size());
  const auto result = EncodeNativeValue(Value::Integer(value));
  return vela_native_v1_resume_return(execution, state, 0, &result);
}

TEST(NativeImageLifetimeTest, SuspendedVersionRetainsItsImageUntilResumptionAndCollection) {
  Isolate isolate(1);
  auto& heap = isolate.heap();
  auto resource = std::make_shared<AsyncImage>();
  const std::weak_ptr<AsyncImage> lifetime = resource;
  std::shared_ptr<const NativeImage> image(resource, &resource->image);
  auto completer = isolate.scheduler().CreateHostCompleter();
  Value output;
  const RootRange output_root(heap, &output, 1);
  {
    const auto created = NativeInstance::Instantiate(isolate, image);
    ASSERT_TRUE(created);
    NativeExecution execution(**created);
    auto* source = heap.AllocateFuture(completer.future());
    ASSERT_NE(source, nullptr);
    const auto source_value = Value::Object(source);
    const RootRange source_root(heap, &source_value, 1);
    const auto input = EncodeNativeValue(source_value);
    NativeValue result;
    ASSERT_EQ(static_cast<ExecutionStatus>(vela_native_v1_suspend(
                  &execution, 0, ResumePreviousVersion, 0, &input, nullptr, 0, 0, &result)),
              ExecutionStatus::Returned);
    output = DecodeNativeValue(result);
  }
  image.reset();
  resource.reset();
  heap.Collect();
  EXPECT_FALSE(lifetime.expired());
  auto* future = Heap::GetFuture(*output.AsObject());
  ASSERT_NE(future, nullptr);
  constexpr std::int64_t kInput = 39;
  ASSERT_TRUE(completer.Complete(Value::Integer(kInput)));
  ASSERT_EQ(isolate.scheduler().PumpUntil(*future), FuturePumpResult::Completed);
  ASSERT_EQ(future->state(), FutureState::Succeeded);
  EXPECT_EQ(future->result().value.AsInteger(), 42);
  heap.Collect();
  EXPECT_TRUE(lifetime.expired());
  EXPECT_EQ(isolate.scheduler().suspended_frame_count(), 0U);
}

TEST(NativeImageLifetimeTest, FailedInstantiationReleasesUnpublishedCodeOwner) {
  Isolate isolate;
  const auto before = isolate.layout_counts();
  auto resource = std::make_shared<AsyncImage>();
  const std::weak_ptr<AsyncImage> lifetime = resource;
  resource->functions.front().native_symbol = Text("host.missing");
  const std::array<std::uint32_t, 1> imports{0};
  resource->image.imported_functions = Table(imports);
  {
    const std::shared_ptr<const NativeImage> image(resource, &resource->image);
    const auto created = NativeInstance::Instantiate(isolate, image);
    ASSERT_FALSE(created);
    EXPECT_EQ(created.error().status, NativeInstantiationStatus::MissingImport);
  }
  resource.reset();
  EXPECT_TRUE(lifetime.expired());
  EXPECT_EQ(isolate.layout_counts(), before);
}

TEST(NativeImageLifetimeTest, RetiredProgramKeepsImageUntilOwnedLayoutsAreReclaimed) {
  constexpr std::size_t kLayouts = 1024;
  Isolate isolate(std::numeric_limits<std::size_t>::max(), GcScheduling::kHostDriven);
  auto& heap = isolate.heap();
  const auto before = isolate.layout_counts();
  std::weak_ptr<const NativeImage> lifetime;
  {
    LayoutTransaction transaction(isolate, LayoutLifetime::Collectible);
    auto state = std::make_unique<NativeProgramState>(NativeHostTarget::Generic);
    state->isolate = &isolate;
    state->image_owner = std::make_shared<NativeImage>();
    state->image = state->image_owner.get();
    lifetime = state->image_owner;
    for (std::size_t index = 0; index < kLayouts; ++index) {
      state->layouts.classes.push_back(isolate.CreateClassLayout(0, {}));
    }
    auto* program = heap.AllocateNativeProgram(std::move(state));
    ASSERT_NE(program, nullptr);
    transaction.CommitNative(*program);
  }

  ExpectIncrementalImageRetirement(heap, lifetime);
  EXPECT_EQ(isolate.layout_counts(), before);
}

TEST(NativeImageLifetimeTest, SharedClosedImagePreservesCacheIdentityUntilItsLastOwnerRetires) {
  Isolate isolate(1);
  const auto before = isolate.layout_counts();
  auto resource = std::make_shared<AsyncImage>();
  std::shared_ptr<const NativeImage> image(resource, &resource->image);
  const std::weak_ptr<const NativeImage> lifetime = image;
  const CodeIdentity* identity = nullptr;
  const TypeSignature* signature = nullptr;
  {
    auto first = NativeInstance::Instantiate(isolate, image);
    auto second = NativeInstance::Instantiate(isolate, image);
    ASSERT_TRUE(first);
    ASSERT_TRUE(second);
    identity = &(*first)->code_identity();
    signature = (*first)->layouts().types.front().signature;
    EXPECT_EQ(identity, &(*second)->code_identity());
    EXPECT_EQ(signature, (*second)->layouts().types.front().signature);
  }
  const auto cached = isolate.layout_counts();
  isolate.heap().Collect();
  EXPECT_EQ(isolate.layout_counts(), cached);
  {
    const auto next = NativeInstance::Instantiate(isolate, image);
    ASSERT_TRUE(next);
    EXPECT_EQ(identity, &(*next)->code_identity());
    EXPECT_EQ(signature, (*next)->layouts().types.front().signature);
  }
  image.reset();
  resource.reset();
  isolate.heap().Collect();
  EXPECT_TRUE(lifetime.expired());
  EXPECT_EQ(isolate.heap().object_count(), 0U);
  EXPECT_EQ(isolate.layout_counts(), before);
}

TEST(NativeImageLifetimeTest, StaticClosedCachePromotesSharedLayoutsAndKeepsTheirIdentity) {
  AsyncImage static_image;
  Isolate isolate(1);
  auto resource = std::make_shared<AsyncImage>();
  std::shared_ptr<const NativeImage> owned_image(resource, &resource->image);
  const std::weak_ptr<AsyncImage> owner_lifetime = resource;
  auto created = NativeInstance::Instantiate(isolate, owned_image);
  ASSERT_TRUE(created);
  auto owned = std::move(*created);
  const auto* signature = owned->layouts().types.front().signature;
  const CodeIdentity* static_identity = nullptr;
  {
    const auto instance = NativeInstance::Instantiate(isolate, static_image.image);
    ASSERT_TRUE(instance);
    EXPECT_EQ(signature, (*instance)->layouts().types.front().signature);
    static_identity = &(*instance)->code_identity();
    EXPECT_NE(static_identity, &owned->code_identity());
  }
  auto expected = isolate.layout_counts();
  --expected.code_identities;
  owned.reset();
  owned_image.reset();
  resource.reset();
  isolate.heap().Collect();
  EXPECT_TRUE(owner_lifetime.expired());
  EXPECT_EQ(isolate.layout_counts(), expected);
  EXPECT_EQ(isolate.heap().object_count(), 0U);
  {
    const auto instance = NativeInstance::Instantiate(isolate, static_image.image);
    ASSERT_TRUE(instance);
    EXPECT_EQ(signature, (*instance)->layouts().types.front().signature);
    EXPECT_EQ(static_identity, &(*instance)->code_identity());
  }
  isolate.heap().Collect();
  EXPECT_EQ(isolate.layout_counts(), expected);
}

TEST(NativeImageLifetimeTest, FailedStaticInstantiationDoesNotPromoteCollectibleSharedLayouts) {
  AsyncImage static_image;
  Isolate isolate(1);
  const auto before = isolate.layout_counts();
  auto resource = std::make_shared<AsyncImage>();
  std::shared_ptr<const NativeImage> owned_image(resource, &resource->image);
  auto created = NativeInstance::Instantiate(isolate, owned_image);
  ASSERT_TRUE(created);
  auto owned = std::move(*created);
  auto& heap = isolate.heap();
  heap.Collect();
  const auto live = isolate.layout_counts();
  // 允许 imports 存储，然后在布局已经构造好的锚点发布阶段失败。
  heap.SetAllocationCountLimit(heap.allocation_statistics().count + 1);
  const auto failed = NativeInstance::Instantiate(isolate, static_image.image);
  ASSERT_FALSE(failed);
  EXPECT_EQ(failed.error().status, NativeInstantiationStatus::OutOfMemory);
  EXPECT_EQ(failed.error().message, "out of memory publishing native program state");
  EXPECT_EQ(isolate.layout_counts(), live);
  heap.SetAllocationCountLimit(std::numeric_limits<std::uint64_t>::max());
  owned.reset();
  owned_image.reset();
  resource.reset();
  heap.Collect();
  EXPECT_EQ(isolate.layout_counts(), before);
}

}  // namespace
}  // namespace vela::runtime
