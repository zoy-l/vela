#include "runtime/native/native_control.h"

#include <optional>
#include <thread>

#include <gtest/gtest.h>

#include "base/execution_status.h"
#include "runtime/native/native_debugger.h"

namespace vela::runtime {
namespace {

TEST(NativeControlTest, ObservationEpochChangesOnlyWhenHostWorkActuallyRuns) {
  NativeControl control;
  const auto initial = control.state().observation_epoch;
  EXPECT_EQ(control.ProcessSafepoint(), ExecutionStatus::Returned);
  EXPECT_EQ(control.state().observation_epoch, initial);
  ASSERT_TRUE(control.ScheduleSafepoint([] {}));
  EXPECT_EQ(control.ProcessSafepoint(), ExecutionStatus::Returned);
  EXPECT_EQ(control.state().observation_epoch, initial + 1);
  EXPECT_EQ(control.ProcessSafepoint(), ExecutionStatus::Returned);
  EXPECT_EQ(control.state().observation_epoch, initial + 1);
  ASSERT_TRUE(control.endpoint().Post([] {}));
  EXPECT_EQ(control.ProcessSafepoint(), ExecutionStatus::Returned);
  EXPECT_EQ(control.state().observation_epoch, initial + 2);
}

TEST(NativeControlTest, SafepointRequestsPreserveIndependentSourcesUntilEachIsConsumed) {
  NativeControl control;
  const auto& requests = *control.state().requests;
  EXPECT_EQ(requests.load(), 0);
  int calls = 0;
  ASSERT_TRUE(control.ScheduleSafepoint([&] { ++calls; }));
  const auto endpoint = control.endpoint();
  ASSERT_TRUE(endpoint.Post([&] { ++calls; }));
  ASSERT_TRUE(endpoint.Post([&] { ++calls; }));
  for (int expected = 1; expected <= 3; ++expected) {
    SCOPED_TRACE(expected);
    EXPECT_NE(requests.load(), 0);
    EXPECT_EQ(control.ProcessSafepoint(), ExecutionStatus::Returned);
    EXPECT_EQ(calls, expected);
  }
  EXPECT_EQ(requests.load(), 0);

  ASSERT_TRUE(control.ScheduleSafepoint([&] { ++calls; }));
  std::jthread request([&] { endpoint.RequestStop(); });
  request.join();
  control.CancelSafepoint();
  EXPECT_NE(requests.load(), 0);
  EXPECT_EQ(control.ProcessSafepoint(), ExecutionStatus::ExecutionStopped);
  EXPECT_EQ(calls, 3);
}

TEST(NativeControlTest, DetachingDebuggerDoesNotClearQueuedOrScheduledWork) {
  class Debugger final : public NativeDebugger {
   public:
    void AtSafepoint(const NativeDebugContext& /*context*/) noexcept override {}
  } debugger;
  NativeControl control;
  const auto& requests = *control.state().requests;
  control.SetDebugger(&debugger);
  EXPECT_NE(requests.load(), 0);
  EXPECT_EQ(control.ProcessSafepoint(), ExecutionStatus::Returned);
  EXPECT_NE(requests.load(), 0);
  int calls = 0;
  ASSERT_TRUE(control.endpoint().Post([&] { ++calls; }));
  ASSERT_TRUE(control.ScheduleSafepoint([&] { ++calls; }));
  control.SetDebugger(nullptr);
  EXPECT_NE(requests.load(), 0);
  control.CancelSafepoint();
  EXPECT_NE(requests.load(), 0);
  EXPECT_EQ(control.ProcessSafepoint(), ExecutionStatus::Returned);
  EXPECT_EQ(calls, 1);
  EXPECT_EQ(requests.load(), 0);
}

TEST(NativeControlTest, StopWaitsForTheOutermostHostBorrowToReturn) {
  NativeControl control;
  ++control.state().host_borrows;
  ++control.state().host_borrows;
  control.RequestStop();
  EXPECT_EQ(control.Poll(), ExecutionStatus::Returned);
  --control.state().host_borrows;
  EXPECT_EQ(control.Poll(), ExecutionStatus::Returned);
  --control.state().host_borrows;
  EXPECT_EQ(control.Poll(), ExecutionStatus::ExecutionStopped);
}

TEST(NativeControlTest, StopCanBeRequestedWithoutBorrowingTheIsolateFromAnotherThread) {
  NativeControl control;
  EXPECT_EQ(control.Poll(), ExecutionStatus::Returned);
  std::jthread request([&] { control.RequestStop(); });
  request.join();
  EXPECT_EQ(control.Poll(), ExecutionStatus::ExecutionStopped);
  EXPECT_FALSE(control.CanPublish());
}

TEST(NativeControlTest, PublicationWaitsForNestedInitializationsAndHostReentry) {
  NativeControl control;
  EXPECT_TRUE(control.CanPublish());
  int publications = 0;
  ASSERT_TRUE(control.ScheduleSafepoint([&] { ++publications; }));
  {
    const NativeInitializationScope outer(control);
    EXPECT_EQ(control.state().initializations, 1U);
    EXPECT_FALSE(control.CanPublish());
    {
      const NativeInitializationScope inner(control);
      // 模拟生成代码直接更新同一计数器，并与宿主重入的 RAII scope 交错。
      ++control.state().initializations;
      EXPECT_EQ(control.state().initializations, 3U);
      ++control.state().host_borrows;
      EXPECT_FALSE(control.CanPublish());
      EXPECT_EQ(control.ProcessSafepoint(), ExecutionStatus::Returned);
      EXPECT_EQ(publications, 0);
      --control.state().initializations;
    }
    --control.state().host_borrows;
    EXPECT_EQ(control.state().initializations, 1U);
    EXPECT_EQ(control.ProcessSafepoint(), ExecutionStatus::Returned);
    EXPECT_EQ(publications, 0);
    EXPECT_FALSE(control.CanPublish());
  }
  EXPECT_EQ(control.state().initializations, 0U);
  EXPECT_TRUE(control.CanPublish());
  EXPECT_EQ(control.ProcessSafepoint(), ExecutionStatus::Returned);
  EXPECT_EQ(publications, 1);
  EXPECT_EQ(control.ProcessSafepoint(), ExecutionStatus::Returned);
  EXPECT_EQ(publications, 1);
}

TEST(NativeControlTest, NestedSafepointsDoNotConsumeTheNextPublicationReentrantly) {
  NativeControl control;
  int calls = 0;
  ASSERT_TRUE(control.ScheduleSafepoint([&] {
    ++calls;
    ASSERT_TRUE(control.ScheduleSafepoint([&] { ++calls; }));
    EXPECT_EQ(control.ProcessSafepoint(), ExecutionStatus::Returned);
    EXPECT_EQ(calls, 1);
  }));
  EXPECT_EQ(control.ProcessSafepoint(), ExecutionStatus::Returned);
  EXPECT_EQ(calls, 1);
  EXPECT_EQ(control.ProcessSafepoint(), ExecutionStatus::Returned);
  EXPECT_EQ(calls, 2);
}

TEST(NativeControlTest, PendingPublicationCanBeCancelledAndCannotRunAfterStop) {
  NativeControl control;
  int calls = 0;
  ASSERT_TRUE(control.ScheduleSafepoint([&] { ++calls; }));
  const auto duplicate = control.ScheduleSafepoint([] {});
  ASSERT_FALSE(duplicate);
  EXPECT_EQ(duplicate.error(), NativeSafepointError::AlreadyPending);
  control.CancelSafepoint();
  EXPECT_EQ(control.ProcessSafepoint(), ExecutionStatus::Returned);
  EXPECT_EQ(calls, 0);
  ASSERT_TRUE(control.ScheduleSafepoint([&] { ++calls; }));
  control.RequestStop();
  EXPECT_EQ(control.ProcessSafepoint(), ExecutionStatus::ExecutionStopped);
  EXPECT_EQ(calls, 0);
  const auto stopped = control.ScheduleSafepoint([] {});
  ASSERT_FALSE(stopped);
  EXPECT_EQ(stopped.error(), NativeSafepointError::Stopped);
}

TEST(NativeControlTest, CrossThreadActionsWaitForOwnerSafepointsAndOldEndpointsClose) {
  std::optional<NativeSafepointEndpoint> endpoint;
  std::thread::id executed;
  const auto owner = std::this_thread::get_id();
  {
    NativeControl control;
    endpoint = control.endpoint();
    ++control.state().host_borrows;
    std::thread producer([&] {
      const auto queued = endpoint->Post([&] { executed = std::this_thread::get_id(); });
      EXPECT_TRUE(queued.has_value());
    });
    producer.join();
    EXPECT_EQ(control.ProcessSafepoint(), ExecutionStatus::Returned);
    EXPECT_EQ(executed, std::thread::id{});
    --control.state().host_borrows;
    EXPECT_EQ(control.ProcessSafepoint(), ExecutionStatus::Returned);
    EXPECT_EQ(executed, owner);
  }
  const auto closed = endpoint->Post([] {});
  ASSERT_FALSE(closed);
  EXPECT_EQ(closed.error(), NativeSafepointError::Stopped);
}

}  // namespace
}  // namespace vela::runtime
