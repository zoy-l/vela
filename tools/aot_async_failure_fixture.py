"""Closed async failure recovery, queue ordering and observation boundaries."""

from tools.config import ROOT


SOURCE = (ROOT / 'compiler/test_support/async_failure.vela').read_text(encoding='utf-8')

HOST_TESTS = r'''
extern "C" const NativeImage* ASYNC_FAILURE_IMAGE() noexcept;

TEST(NativeHostTest, FoldedAsyncFailurePreservesEveryQueueBoundaryUnderGc) {
  Isolate isolate(1);
  auto& heap = isolate.heap();
  auto& scheduler = isolate.scheduler();
  Value value;
  RootRange root(heap, &value, 1);
  ASSERT_NO_FATAL_FAILURE(StartReleasedTask(isolate, *ASYNC_FAILURE_IMAGE(),
                                           ASYNC_FAILURE_ENTRY, {}, value));
  auto* future = Heap::GetFuture(*value.AsObject());
  ASSERT_NE(future, nullptr);
  EXPECT_TRUE(future->is_pending());
  for (int step = 0; step < 4; ++step) {
    SCOPED_TRACE(step);
    int checks = 0;
    ASSERT_EQ(scheduler.PumpOne(FuturePumpMode::AvailableWork,
                               [&checks] { return ++checks <= 2; }),
              FuturePumpStep::Executed);
    heap.Collect();
    EXPECT_EQ(future->is_pending(), step != 3);
  }
  ExpectFutureAnswer(isolate, *future);
}

TEST(NativeHostTest, FoldedAsyncFailureKeepsFifoAndProcessesPendingControl) {
  for (const auto mode : kAsyncControlProbes) {
    SCOPED_TRACE(mode);
    Isolate isolate(1);
    auto& heap = isolate.heap();
    auto& scheduler = isolate.scheduler();
    Value value;
    RootRange root(heap, &value, 1);
    ASSERT_NO_FATAL_FAILURE(StartReleasedTask(isolate, *ASYNC_FAILURE_IMAGE(),
                                             ASYNC_FAILURE_ENTRY, {}, value));
    auto* future = Heap::GetFuture(*value.AsObject());
    ASSERT_NE(future, nullptr);
    std::int64_t order = 0;
    future->ObserveResult([&order](const FutureResult&) { order = order * 10 + 5; });
    PostAsyncOrder(scheduler, order, 1, 4);
    bool collected = false;
    ASSERT_NO_FATAL_FAILURE(ScheduleAsyncControl(isolate, mode, collected));
    ASSERT_EQ(scheduler.PumpOne(), FuturePumpStep::Executed);
    if (mode == AsyncControlProbe::Stop) {
      EXPECT_TRUE(future->is_pending());
      EXPECT_EQ(order, 1234);
      ExpectNoSuspendedFrames(scheduler);
    } else {
      ExpectFutureAnswer(isolate, *future);
      EXPECT_EQ(order, 12345);
      EXPECT_EQ(collected, mode == AsyncControlProbe::Collect);
    }
  }
}

TEST(NativeHostTest, FoldedAsyncFailureRetainsOrdinaryEntryRequestsAndDepthErrors) {
  Isolate isolate(1);
  auto& heap = isolate.heap();
  auto& scheduler = isolate.scheduler();
  auto& control = isolate.native_control();
  const auto instance = NativeInstance::Instantiate(isolate, *ASYNC_FAILURE_IMAGE());
  ASSERT_TRUE(instance.has_value());
  NativeExecution execution(**instance);
  bool collected = false;
  ASSERT_TRUE(control.ScheduleSafepoint([&] {
    collected = true;
    heap.Collect();
  }));
  NativeValue output;
  ASSERT_EQ(Execute(ASYNC_FAILURE_ENTRY, execution, {}, output), ExecutionStatus::Returned);
  auto value = DecodeNativeValue(output);
  RootRange root(heap, &value, 1);
  auto* future = Heap::GetFuture(*value.AsObject());
  ASSERT_NE(future, nullptr);
  EXPECT_GT(scheduler.suspended_frame_count(), 1U);
  EXPECT_TRUE(control.HasReadySafepoint());
  ASSERT_EQ(control.ProcessSafepoint(&execution), ExecutionStatus::Returned);
  EXPECT_TRUE(collected);
  ASSERT_EQ(scheduler.PumpUntil(*future), FuturePumpResult::Completed);
  ExpectFutureAnswer(isolate, *future);
  std::array<NativeTraceFrame, vela::kMaxCallFrames - 2> frames;
  for (auto& frame : frames) { execution.MaterializeFrame(frame, 0); }
  const auto status = Execute(ASYNC_FAILURE_ENTRY, execution, {}, output);
  for (std::size_t index = 0; index < frames.size(); ++index) { execution.Exit(); }
  ASSERT_EQ(status, ExecutionStatus::Returned);
  value = DecodeNativeValue(output);
  future = Heap::GetFuture(*value.AsObject());
  ASSERT_NE(future, nullptr);
  ASSERT_EQ(scheduler.PumpUntil(*future), FuturePumpResult::Completed);
  EXPECT_EQ(future->state(), FutureState::Failed);
  EXPECT_EQ(future->result().diagnostic.status, ExecutionStatus::StackOverflow);
  EXPECT_EQ(execution.frame_count(), 0U);
}

TEST(NativeHostTest, ClosingFoldedAsyncRunReleasesInlineActivationAndProgramRoots) {
  Isolate isolate;
  auto& heap = isolate.heap();
  auto& scheduler = isolate.scheduler();
  const auto baseline = heap.object_count();
  FutureRunScope run(scheduler);
  Value value;
  RootRange root(heap, &value, 1);
  ASSERT_NO_FATAL_FAILURE(StartReleasedTask(isolate, *ASYNC_FAILURE_IMAGE(),
                                           ASYNC_FAILURE_ENTRY, {}, value));
  EXPECT_EQ(scheduler.suspended_frame_count(), 1U);
  run.Close();
  value = Value::Null();
  ExpectAsyncCleanup(isolate, baseline);
}
'''
