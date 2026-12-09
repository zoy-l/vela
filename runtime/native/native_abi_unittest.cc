#include "runtime/native/native_abi.h"

#include <array>
#include <bit>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <limits>
#include <memory>
#include <optional>
#include <span>
#include <thread>

#include <gtest/gtest.h>

#include "base/execution_status.h"
#include "base/source_location.h"
#include "runtime/heap/heap.h"
#include "runtime/heap/native_stack_roots.h"
#include "runtime/isolate/isolate.h"
#include "runtime/native/native_api.h"
#include "runtime/native/native_call.h"
#include "runtime/native/native_image.h"
#include "runtime/native/native_image_test_support.h"
#include "runtime/native/native_instance.h"
#include "runtime/native/native_stack.h"
#include "runtime/strings/string.h"
#include "runtime/value/object.h"
#include "runtime/value/value.h"

namespace vela::runtime {
namespace {

using test::EmptyImage;
using test::Table;

TEST(NativeAbiTest, NestedInstanceScopesRestoreTheMatchingFunctionTable) {
  Isolate isolate;
  std::array<NativeFunctionDescription, 1> first_functions{};
  std::array<NativeFunctionDescription, 1> second_functions{};
  first_functions.front().name = test::Text("first");
  second_functions.front().name = test::Text("second");
  auto first_image = EmptyImage();
  auto second_image = EmptyImage();
  first_image.functions = Table(first_functions);
  second_image.functions = Table(second_functions);
  const auto first = NativeInstance::Instantiate(isolate, first_image);
  const auto second = NativeInstance::Instantiate(isolate, second_image);
  ASSERT_TRUE(first);
  ASSERT_TRUE(second);
  NativeExecution execution(**first);
  const auto expect_bound = [&](NativeInstance& instance) {
    EXPECT_EQ(&execution.instance(), &instance);
    const auto& functions = execution.bound_functions();
    EXPECT_EQ(functions.data, instance.image().functions.data);
    EXPECT_EQ(functions.size, instance.image().functions.size);
  };
  expect_bound(**first);
  {
    const NativeInstanceScope outer(execution, **second);
    expect_bound(**second);
    {
      const NativeInstanceScope inner(execution, **first);
      expect_bound(**first);
    }
    expect_bound(**second);
  }
  expect_bound(**first);
}

TEST(NativeAbiTest, StackBoundsAreStableWithinEachThreadAndContainItsCurrentFrame) {
  const auto main_bounds = CurrentNativeStackBounds();
  ASSERT_TRUE(main_bounds);
  const auto main_address = std::bit_cast<std::uintptr_t>(&main_bounds);
  EXPECT_GE(main_address, main_bounds->lower);
  EXPECT_LT(main_address, main_bounds->upper);
  const auto repeated = CurrentNativeStackBounds();
  ASSERT_TRUE(repeated);
  EXPECT_EQ(repeated->lower, main_bounds->lower);
  EXPECT_EQ(repeated->upper, main_bounds->upper);

  const std::jthread worker([&] {
    const auto bounds = CurrentNativeStackBounds();
    ASSERT_TRUE(bounds);
    const auto address = std::bit_cast<std::uintptr_t>(&bounds);
    EXPECT_GE(address, bounds->lower);
    EXPECT_LT(address, bounds->upper);
    EXPECT_NE(bounds->lower, main_bounds->lower);
    EXPECT_NE(bounds->upper, main_bounds->upper);
    const auto next = CurrentNativeStackBounds();
    ASSERT_TRUE(next);
    EXPECT_EQ(next->lower, bounds->lower);
    EXPECT_EQ(next->upper, bounds->upper);
  });
}

TEST(NativeAbiTest, ValueCodecsPreservePayloadBitsAndClearReservedFields) {
  Isolate isolate;
  auto* object = isolate.heap().AllocateValueSlots(1);
  auto* string = isolate.heap().AllocateString("payload");
  ASSERT_NE(object, nullptr);
  ASSERT_NE(string, nullptr);
  const auto nan = std::bit_cast<double>(std::uint64_t{0x7ff8000000000042});
  const auto values = std::to_array<Value>({
      Value::Null(),
      Value::Boolean(false),
      Value::Boolean(true),
      Value::Integer(std::numeric_limits<std::int64_t>::min()),
      Value::Integer(std::numeric_limits<std::int64_t>::max()),
      Value::Double(-0.0),
      Value::Double(nan),
      Value::Double(std::numeric_limits<double>::infinity()),
      Value::Object(object),
      Value::String(string),
  });
  for (const auto value : values) {
    auto encoded = EncodeNativeValue(value);
    EXPECT_EQ(encoded.reserved_byte, 0U);
    EXPECT_EQ(encoded.reserved_half, 0U);
    EXPECT_EQ(encoded.reserved_word, 0U);
    const auto expected = encoded;
    // ABI 保留字段不属于 Value；解码不得将其作为载荷或标签消费。
    encoded.reserved_byte = std::numeric_limits<std::uint8_t>::max();
    encoded.reserved_half = std::numeric_limits<std::uint16_t>::max();
    encoded.reserved_word = std::numeric_limits<std::uint32_t>::max();
    const auto decoded = DecodeNativeValue(encoded);
    EXPECT_EQ(decoded.kind(), value.kind());
    const auto roundtrip = EncodeNativeValue(decoded);
    EXPECT_EQ(roundtrip.kind, expected.kind);
    EXPECT_EQ(roundtrip.payload, expected.payload);
    EXPECT_EQ(roundtrip.reserved_byte, 0U);
    EXPECT_EQ(roundtrip.reserved_half, 0U);
    EXPECT_EQ(roundtrip.reserved_word, 0U);
  }
}

TEST(NativeAbiTest, AttachedStridedValuesSurviveIncrementalGcAndReleaseRegistration) {
  Isolate isolate(1);
  const auto image = EmptyImage();
  const auto instance = NativeInstance::Instantiate(isolate, image);
  ASSERT_TRUE(instance);
  NativeExecution execution(**instance);
  auto& heap = isolate.heap();
  const auto baseline = heap.object_count();
  std::array<NativeDebugValue, 2> snapshots{};
  alignas(RootRange) std::array<std::byte, sizeof(RootRange)> storage{};
  void* range_storage = storage.data();
  auto* range = static_cast<RootRange*>(range_storage);
  {
    vela_native_v1_roots_attach(&execution, snapshots.data(), snapshots.size(),
                                sizeof(NativeDebugValue), range);
    const std::unique_ptr<RootRange, decltype(&vela_native_v1_roots_exit)> registration(
        range, &vela_native_v1_roots_exit);
    for (auto& snapshot : snapshots) {
      auto* text = heap.AllocateString("boxed snapshot");
      ASSERT_NE(text, nullptr);
      snapshot.value = EncodeNativeValue(Value::String(text));
      heap.StartCollection();
      heap.Step(1);
      heap.FinishCollection();
    }
    for (const auto& snapshot : snapshots) {
      EXPECT_EQ(DecodeNativeValue(snapshot.value).AsString()->value(), "boxed snapshot");
    }
    EXPECT_EQ(heap.object_count(), baseline + snapshots.size());
  }
  heap.Collect();
  EXPECT_EQ(heap.object_count(), baseline);
}

TEST(NativeAbiTest, NativeStackRootsKeepNestedFramesAndReleasePoppedValues) {
  Isolate isolate(1);
  auto& heap = isolate.heap();
  const auto baseline = heap.object_count();
  auto** head = heap.native_stack_roots_head();
  const auto pop = [head](NativeStackRoots* frame) { *head = frame->previous; };
  {
    std::array<Value, 1> outer_values;
    NativeStackRoots outer{.values = outer_values.data(), .count = outer_values.size()};
    *head = &outer;
    const std::unique_ptr<NativeStackRoots, decltype(pop)> outer_registration(&outer, pop);
    outer_values.front() = Value::String(heap.AllocateString("outer"));
    ASSERT_NE(outer_values.front().AsString(), nullptr);
    {
      std::array<Value, 1> inner_values;
      NativeStackRoots inner{
          .values = inner_values.data(),
          .count = inner_values.size(),
          .previous = *head,
      };
      *head = &inner;
      const std::unique_ptr<NativeStackRoots, decltype(pop)> inner_registration(&inner, pop);
      inner_values.front() = Value::String(heap.AllocateString("inner"));
      ASSERT_NE(inner_values.front().AsString(), nullptr);
      heap.Collect();
      EXPECT_EQ(outer_values.front().AsString()->value(), "outer");
      EXPECT_EQ(inner_values.front().AsString()->value(), "inner");
      EXPECT_EQ(heap.object_count(), baseline + 2);
    }
    heap.Collect();
    EXPECT_EQ(outer_values.front().AsString()->value(), "outer");
    EXPECT_EQ(heap.object_count(), baseline + 1);
  }
  EXPECT_EQ(*head, nullptr);
  heap.Collect();
  EXPECT_EQ(heap.object_count(), baseline);
}

TEST(NativeAbiTest, ScopedRootsPublishDuringMarkAndSweepAndRestoreTheGeneratedChain) {
  for (const auto phase : {GcPhase::Idle, GcPhase::Mark, GcPhase::Sweep}) {
    Isolate isolate;
    auto& heap = isolate.heap();
    heap.Collect();
    const auto baseline = heap.object_count();
    const auto retained = Value::String(heap.AllocateString("scoped root"));
    ASSERT_NE(retained.AsString(), nullptr);
    // 清扫的第一步只退休哨兵，尚未保根的字符串仍可由发布屏障标记。
    ASSERT_NE(heap.AllocateValueSlots(0), nullptr);
    if (phase != GcPhase::Idle) {
      heap.StartCollection();
      while (phase == GcPhase::Sweep && heap.phase() == GcPhase::Mark) {
        heap.Step(1);
      }
    }
    ASSERT_EQ(heap.phase(), phase);
    auto** head = heap.native_stack_roots_head();
    NativeStackRoots parent{.previous = *head};
    *head = &parent;
    const auto pop = [head](NativeStackRoots* frame) { *head = frame->previous; };
    const std::unique_ptr<NativeStackRoots, decltype(pop)> parent_registration(&parent, pop);
    {
      const NativeRootScope roots(heap, std::span(&retained, 1));
      EXPECT_EQ((*head)->previous, &parent);
      heap.Collect();
      EXPECT_EQ(retained.AsString()->value(), "scoped root");
      EXPECT_EQ(heap.object_count(), baseline + 1);
    }
    EXPECT_EQ(*head, &parent);
    heap.Collect();
    EXPECT_EQ(heap.object_count(), baseline);
  }
}

TEST(NativeAbiTest, ArrayEntryArgumentsPublishNestedReferencesDuringMarkAndSweep) {
  const std::array functions{
      NativeFunctionDescription{
          .name = {},
          .native_symbol = {},
          .parameters = {},
          .locations = {},
          .entry = [](NativeExecution* current, const NativeValue* arguments,
                      std::uint64_t /*unused*/, NativeValue* output) noexcept -> std::uint8_t {
            auto& current_heap = current->isolate().heap();
            current_heap.Collect();
            const auto outer = DecodeNativeValue(*arguments);
            const auto inner = current_heap.GetElement(*outer.AsObject(), 0);
            if (!inner) {
              return ToNativeStatus(ExecutionStatus::NativeFailure);
            }
            const auto value = current_heap.GetElement(*inner->AsObject(), 0);
            if (!value) {
              return ToNativeStatus(ExecutionStatus::NativeFailure);
            }
            *output = EncodeNativeValue(*value);
            return ToNativeStatus(ExecutionStatus::Returned);
          },
          .parameter_count = 1,
          .identity = {},
      },
  };
  for (const auto phase : {GcPhase::Idle, GcPhase::Mark, GcPhase::Sweep}) {
    Isolate isolate;
    auto& heap = isolate.heap();
    auto image = EmptyImage();
    image.functions = Table(functions);
    const auto instance = NativeInstance::Instantiate(isolate, image);
    ASSERT_TRUE(instance);
    heap.Collect();
    const auto baseline = heap.object_count();
    const auto* integers = isolate.CreateArrayLayout({.element = {.kind = ValueKind::Integer}});
    const auto* nested = isolate.CreateArrayLayout({
        .element =
            {
                .kind = ValueKind::Object,
                .object_kind = ObjectKind::Array,
                .array = integers,
            },
    });
    Value input = Value::Object(heap.AllocateArray(*nested, 1));
    ASSERT_NE(input.AsObject(), nullptr);
    RootRange setup(heap, &input, 1, std::nullopt);
    auto* child = heap.AllocateArray(*integers, 1);
    ASSERT_NE(child, nullptr);
    ASSERT_TRUE(heap.SetElement(*child, 0, Value::Integer(42)));
    ASSERT_TRUE(heap.SetElement(*input.AsObject(), 0, Value::Object(child)));
    setup.Detach();
    // 首个 sweep 步骤只退休最后分配的哨兵，实参图在发布根之前仍存活且未被标记。
    ASSERT_NE(heap.AllocateValueSlots(0), nullptr);
    if (phase != GcPhase::Idle) {
      heap.StartCollection();
      while (phase == GcPhase::Sweep && heap.phase() == GcPhase::Mark) {
        heap.Step(1);
      }
    }
    ASSERT_EQ(heap.phase(), phase);
    auto** head = heap.native_stack_roots_head();
    NativeStackRoots parent{.previous = *head};
    *head = &parent;
    const auto pop = [head](NativeStackRoots* frame) { *head = frame->previous; };
    const std::unique_ptr<NativeStackRoots, decltype(pop)> parent_registration(&parent, pop);
    const std::array arguments{input};
    const NativeArrayEntry entry(**instance, 0, *nested, nullptr);
    const auto result = entry.Invoke(arguments);
    ASSERT_TRUE(result);
    EXPECT_EQ(result->AsInteger(), 42);
    EXPECT_EQ(*head, &parent);
    heap.Collect();
    EXPECT_EQ(heap.object_count(), baseline);
  }
}

TEST(NativeAbiTest, FrameAllocationRejectsOversizedRootsAndStorage) {
  Isolate isolate;
  NativeFrame roots(isolate, {.root_count = std::numeric_limits<std::size_t>::max()});
  NativeFrame storage(isolate, {.storage_bytes = std::numeric_limits<std::size_t>::max()});
  NativeFrame combined(isolate, {
                                    .root_count = 1,
                                    .storage_bytes = std::numeric_limits<std::size_t>::max(),
                                });
  EXPECT_FALSE(roots.IsAllocated());
  EXPECT_FALSE(storage.IsAllocated());
  EXPECT_FALSE(combined.IsAllocated());
}

TEST(NativeAbiTest, ReusedFramesKeepOuterPositionsAndReleasePreviousRoots) {
  constexpr std::uint32_t kOuterInstruction = 42;
  constexpr std::uint32_t kInnerInstruction = 7;
  Isolate isolate;
  const auto image = EmptyImage();
  const auto instance = NativeInstance::Instantiate(isolate, image);
  ASSERT_TRUE(instance.has_value());
  NativeExecution execution(**instance);
  NativeTraceFrame outer;
  NativeTraceFrame inner;
  execution.MaterializeFrame(outer, 0);
  auto* outer_position = execution.current_instruction();
  *outer_position = kOuterInstruction;
  auto& heap = isolate.heap();
  const auto baseline = heap.object_count();
  execution.MaterializeFrame(inner, 1);
  {
    NativeFrame resources(isolate, {.root_count = 1});
    auto* text = heap.AllocateString("temporary");
    ASSERT_NE(text, nullptr);
    resources.roots().front() = Value::String(text);
    *execution.current_instruction() = kInnerInstruction;
    heap.Collect();
    EXPECT_EQ(heap.object_count(), baseline + 1);
    EXPECT_EQ(*outer_position, kOuterInstruction);
    execution.Exit();
  }
  heap.Collect();
  EXPECT_EQ(heap.object_count(), baseline);
  execution.MaterializeFrame(inner, 2);
  EXPECT_EQ(*execution.current_instruction(), 0U);
  execution.Exit();
  EXPECT_EQ(execution.current_instruction(), outer_position);
  EXPECT_EQ(*outer_position, kOuterInstruction);
  execution.Exit();
  EXPECT_EQ(execution.current_frame(), nullptr);
}

TEST(NativeAbiTest, ResourceEntryOwnsRootsAndReleasesStorage) {
  constexpr std::uint64_t kStorageBytes = 128;
  Isolate isolate;
  const auto image = EmptyImage();
  const auto instance = NativeInstance::Instantiate(isolate, image);
  ASSERT_TRUE(instance.has_value());
  NativeExecution execution(**instance);
  alignas(NativeFrame) std::array<std::byte, sizeof(NativeFrame)> storage{};
  void* frame_storage = storage.data();
  auto* frame = static_cast<NativeFrame*>(frame_storage);
  NativeFrameAccess access;
  ASSERT_EQ(vela_native_v1_frame_storage(&execution, 1, kStorageBytes, frame, &access),
            static_cast<std::uint8_t>(ExecutionStatus::Returned));
  std::unique_ptr<NativeFrame, decltype(&vela_native_v1_frame_release)> registration(
      frame, &vela_native_v1_frame_release);
  ASSERT_NE(access.roots, nullptr);
  EXPECT_TRUE(access.roots->IsNull());
  ASSERT_NE(access.storage, nullptr);
  EXPECT_EQ(access.storage, frame->storage());
  EXPECT_EQ(std::bit_cast<std::uintptr_t>(access.storage) % alignof(std::max_align_t), 0);
  auto& heap = isolate.heap();
  heap.Collect();
  const auto baseline = heap.object_count();
  auto* text = heap.AllocateString("rooted");
  ASSERT_NE(text, nullptr);
  *access.roots = Value::String(text);
  constexpr unsigned char kStoragePattern = 0xff;
  std::memset(access.storage, kStoragePattern, kStorageBytes);
  heap.Collect();
  ASSERT_EQ(heap.object_count(), baseline + 1);
  EXPECT_EQ(access.roots->AsString()->value(), "rooted");
  registration.reset();
  heap.Collect();
  EXPECT_EQ(heap.object_count(), baseline);
}

TEST(NativeAbiTest, StoppedExecutionHasPublicNativeDiagnostic) {
  EXPECT_STREQ(
      vela_aot_v2_status_code(static_cast<VelaAotStatus>(ExecutionStatus::ExecutionStopped)),
      "ExecutionStopped");
}

TEST(NativeAbiTest, LeafFailureRetainsBorrowedRootsDuringExceptionAllocationAndReleasesThem) {
  Isolate isolate(1);
  auto image = EmptyImage();
  std::array<NativeFunctionDescription, 2> functions;
  const std::array<SourceLocation, 8> locations;
  functions.back().locations = Table(locations);
  const std::array<NativeText, 1> paths;
  image.source_paths = Table(paths);
  image.functions = Table(functions);
  const auto instance = NativeInstance::Instantiate(isolate, image);
  ASSERT_TRUE(instance.has_value());
  NativeExecution execution(**instance);
  auto& heap = isolate.heap();
  heap.Collect();
  const auto baseline = heap.object_count();
  auto* string = heap.AllocateString("retained only by the cold leaf root range");
  ASSERT_NE(string, nullptr);
  const std::array roots{Value::String(string)};
  const TracePosition position{.function = 1, .instruction = 7};
  EXPECT_EQ(static_cast<ExecutionStatus>(vela_native_v2_leaf_failure(
                &execution, EncodeNativeTracePosition(position),
                static_cast<std::uint8_t>(ExecutionStatus::IndexOutOfBounds), roots.data(),
                roots.size())),
            ExecutionStatus::IndexOutOfBounds);
  EXPECT_EQ(string->value(), "retained only by the cold leaf root range");
  EXPECT_EQ(execution.current_frame(), nullptr);
  ASSERT_TRUE(execution.HasException());
  const auto diagnostic = execution.ExceptionDiagnostic();
  ASSERT_EQ(diagnostic.stack_trace.size(), 1U);
  EXPECT_EQ(diagnostic.stack_trace.front().instruction, position.instruction);
  static_cast<void>(execution.TakeException());
  heap.Collect();
  EXPECT_EQ(heap.object_count(), baseline);
}

TEST(NativeAbiTest, DeferredFailureRootsRetainOnlyTheFrameCreatingTheException) {
  Isolate isolate(1);
  auto& heap = isolate.heap();
  const auto image = EmptyImage();
  const auto instance = NativeInstance::Instantiate(isolate, image);
  ASSERT_TRUE(instance);
  NativeExecution execution(**instance);
  heap.Collect();
  const auto baseline = heap.object_count();
  auto* stopped = heap.AllocateString("stopping execution does not retain abandoned locals");
  ASSERT_NE(stopped, nullptr);
  const std::array stopped_roots{Value::String(stopped)};
  heap.StartCollection();
  EXPECT_EQ(execution.HandleFailure(ExecutionStatus::ExecutionStopped, {}, stopped_roots),
            ExecutionStatus::ExecutionStopped);
  heap.FinishCollection();
  EXPECT_EQ(heap.object_count(), baseline);
  EXPECT_FALSE(execution.HasException());
  auto* text = heap.AllocateString("retained until the first failure returns");
  ASSERT_NE(text, nullptr);
  const std::array roots{Value::String(text)};
  heap.StartCollection();
  EXPECT_EQ(execution.HandleFailure(ExecutionStatus::IntegerOverflow, {}, roots),
            ExecutionStatus::IntegerOverflow);
  EXPECT_EQ(text->value(), "retained until the first failure returns");
  heap.Collect();
  ASSERT_TRUE(execution.HasException());
  const auto with_exception = heap.object_count();
  auto* unwound = heap.AllocateString("an unwinding ancestor no longer retains its locals");
  ASSERT_NE(unwound, nullptr);
  const std::array unwound_roots{Value::String(unwound)};
  heap.StartCollection();
  EXPECT_EQ(execution.HandleFailure(ExecutionStatus::IntegerOverflow, {}, unwound_roots),
            ExecutionStatus::IntegerOverflow);
  heap.FinishCollection();
  EXPECT_EQ(heap.object_count(), with_exception);
  execution.AbortWithOutOfMemory();
  heap.Collect();
  EXPECT_EQ(heap.object_count(), baseline);
  auto* failed = heap.AllocateString("failed exception allocation also releases ancestors");
  ASSERT_NE(failed, nullptr);
  const std::array failed_roots{Value::String(failed)};
  heap.StartCollection();
  EXPECT_EQ(execution.HandleFailure(ExecutionStatus::IntegerOverflow, {}, failed_roots),
            ExecutionStatus::OutOfMemory);
  heap.FinishCollection();
  EXPECT_EQ(heap.object_count(), baseline);
}

TEST(NativeAbiTest, ExceptionRootsFollowPublicationTransferAndRethrow) {
  Isolate isolate(1);
  auto& heap = isolate.heap();
  const auto image = EmptyImage();
  const auto instance = NativeInstance::Instantiate(isolate, image);
  ASSERT_TRUE(instance);
  NativeExecution execution(**instance);
  heap.Collect();
  const auto baseline = heap.object_count();
  ASSERT_EQ(execution.HandleFailure(ExecutionStatus::DivisionByZero),
            ExecutionStatus::DivisionByZero);
  heap.Collect();
  ASSERT_TRUE(execution.HasException());
  EXPECT_EQ(execution.ExceptionDiagnostic().status, ExecutionStatus::DivisionByZero);
  const auto exception = execution.TakeException();
  {
    const RootRange retained(heap, &exception, 1, std::nullopt);
    heap.Collect();
    EXPECT_FALSE(execution.HasException());
    EXPECT_EQ(execution.Rethrow(exception), ExecutionStatus::DivisionByZero);
  }
  heap.Collect();
  ASSERT_TRUE(execution.HasException());
  EXPECT_EQ(execution.ExceptionDiagnostic().status, ExecutionStatus::DivisionByZero);
  execution.AbortWithOutOfMemory();
  heap.Collect();
  EXPECT_FALSE(execution.HasException());
  EXPECT_EQ(heap.object_count(), baseline);
}

}  // namespace
}  // namespace vela::runtime
