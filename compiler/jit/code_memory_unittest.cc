#include "compiler/jit/code_memory.h"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>
#include <system_error>
#include <utility>
#include <vector>

#include <gtest/gtest.h>
#include <llvm/ADT/BitmaskEnum.h>
#include <llvm/ExecutionEngine/JITLink/JITLink.h>
#include <llvm/ExecutionEngine/JITLink/JITLinkMemoryManager.h>
#include <llvm/ExecutionEngine/Orc/MemoryMapper.h>
#include <llvm/ExecutionEngine/Orc/Shared/AllocationActions.h>
#include <llvm/ExecutionEngine/Orc/Shared/ExecutorAddress.h>
#include <llvm/ExecutionEngine/Orc/Shared/MemoryFlags.h>
#include <llvm/ExecutionEngine/Orc/Shared/SimplePackedSerialization.h>
#include <llvm/ExecutionEngine/Orc/Shared/WrapperFunctionUtils.h>
#include <llvm/ExecutionEngine/Orc/SymbolStringPool.h>
#include <llvm/Support/Error.h>
#include <llvm/Support/Memory.h>
#include <llvm/Support/Process.h>
#include <llvm/TargetParser/SubtargetFeature.h>
#include <llvm/TargetParser/Triple.h>

namespace vela::compiler::jit {
namespace {

using llvm::operator|;

using llvm::jitlink::JITLinkMemoryManager;
using llvm::orc::ExecutorAddr;
using llvm::orc::ExecutorAddrRange;
using llvm::orc::MemProt;
using llvm::orc::shared::WrapperFunctionCall;

constexpr std::size_t kReservationBytes = std::size_t{64} * 1024;
constexpr std::size_t kBackingBytes = kReservationBytes * 8;

struct MapperState final {
  bool fail_reserve = false;
  bool fail_initialize = false;
  bool fail_deinitialize = false;
  std::size_t deinitializations = 0;
  std::vector<ExecutorAddrRange> reservations;
};

// 在一块真实存储上模拟多个相邻 reservation，稳定检测分配是否越过所属边界。
class RecordingMapper final : public llvm::orc::MemoryMapper {
 public:
  RecordingMapper(llvm::sys::MemoryBlock backing, unsigned int page_size)
      : backing_(backing), page_size_(page_size) {}

  RecordingMapper(const RecordingMapper&) = delete;
  RecordingMapper& operator=(const RecordingMapper&) = delete;
  RecordingMapper(RecordingMapper&&) = delete;
  RecordingMapper& operator=(RecordingMapper&&) = delete;

  ~RecordingMapper() override { EXPECT_FALSE(llvm::sys::Memory::releaseMappedMemory(backing_)); }

  unsigned int getPageSize() override { return page_size_; }

  MapperState& state() { return state_; }

  void reserve(std::size_t bytes, OnReservedFunction on_reserved) override {
    if (state_.fail_reserve) {
      state_.fail_reserve = false;
      on_reserved(llvm::createStringError("injected reserve failure"));
      return;
    }
    const auto start = ExecutorAddr::fromPtr(backing_.base()) + used_;
    used_ += bytes;
    if (used_ > backing_.allocatedSize()) {
      on_reserved(llvm::createStringError("test backing exhausted"));
      return;
    }
    auto& reservations = state_.reservations;
    reservations.emplace_back(start, bytes);
    on_reserved(reservations.back());
  }

  char* prepare(llvm::jitlink::LinkGraph& /*graph*/,
                ExecutorAddr address,
                std::size_t /*size*/) override {
    return address.toPtr<char*>();
  }

  void initialize(AllocInfo& info, OnInitializedFunction on_initialized) override {
    if (state_.fail_initialize) {
      state_.fail_initialize = false;
      on_initialized(llvm::createStringError("injected initialize failure"));
      return;
    }
    const auto& reservations = state_.reservations;
    const auto owner = std::ranges::find_if(reservations, [&](const auto& reservation) {
      return info.MappingBase >= reservation.Start && info.MappingBase < reservation.End;
    });
    if (owner == reservations.end()) {
      on_initialized(llvm::createStringError("allocation has no reservation"));
      return;
    }
    for (const auto& segment : info.Segments) {
      const auto end =
          info.MappingBase + segment.Offset + segment.ContentSize + segment.ZeroFillSize;
      if (end > owner->End) {
        on_initialized(llvm::createStringError("allocation crosses reservation boundary"));
        return;
      }
    }
    EXPECT_TRUE(info.Actions.empty());
    on_initialized(info.MappingBase);
  }

  void deinitialize(llvm::ArrayRef<ExecutorAddr> /*allocations*/,
                    OnDeinitializedFunction on_deinitialized) override {
    ++state_.deinitializations;
    if (state_.fail_deinitialize) {
      state_.fail_deinitialize = false;
      on_deinitialized(llvm::createStringError("injected deinitialize failure"));
    } else {
      on_deinitialized(llvm::Error::success());
    }
  }

  void release(llvm::ArrayRef<ExecutorAddr> /*reservations*/,
               OnReleasedFunction on_released) override {
    on_released(llvm::Error::success());
  }

 private:
  MapperState state_;
  llvm::sys::MemoryBlock backing_;
  unsigned int page_size_;
  std::size_t used_ = 0;
};

std::unique_ptr<llvm::jitlink::LinkGraph> MakeGraph(std::size_t bytes) {
  auto graph = std::make_unique<llvm::jitlink::LinkGraph>(
      "code-memory-test", std::make_shared<llvm::orc::SymbolStringPool>(),
      llvm::Triple("x86_64-pc-windows-msvc"), llvm::SubtargetFeatures(),
      [](llvm::jitlink::Edge::Kind) { return "unused"; });
  if (bytes != 0) {
    auto& text = graph->createSection(".text", MemProt::Read | MemProt::Exec);
    graph->createZeroFillBlock(text, bytes, ExecutorAddr(), 1, 0);
  }
  return graph;
}

ExecutorAddr GraphAddress(llvm::jitlink::LinkGraph& graph) {
  return (*graph.blocks().begin())->getAddress();
}

class JitCodeMemoryTest : public testing::Test {
 protected:
  void SetUp() override {
    auto page_size = llvm::sys::Process::getPageSize();
    ASSERT_TRUE(static_cast<bool>(page_size)) << llvm::toString(page_size.takeError());
    page_size_ = *page_size;
    std::error_code error;
    constexpr auto kReadWrite = static_cast<unsigned int>(llvm::sys::Memory::MF_READ) |
                                static_cast<unsigned int>(llvm::sys::Memory::MF_WRITE);
    auto backing =
        llvm::sys::Memory::allocateMappedMemory(kBackingBytes, nullptr, kReadWrite, error);
    ASSERT_FALSE(static_cast<bool>(error)) << error.message();
    auto mapper = std::make_unique<RecordingMapper>(backing, page_size_);
    mapper_ = mapper.get();
    memory_ = std::make_unique<CodeMemory>(std::move(mapper));
  }

  CodeMemory& memory() { return *memory_; }
  MapperState& mapper() { return mapper_->state(); }
  [[nodiscard]] unsigned int page_size() const { return page_size_; }

 private:
  unsigned int page_size_ = 0;
  RecordingMapper* mapper_ = nullptr;
  std::unique_ptr<CodeMemory> memory_;
};

TEST_F(JitCodeMemoryTest, DoesNotMergeAdjacentIndependentReservations) {
  std::vector<JITLinkMemoryManager::FinalizedAlloc> allocations;
  for (std::size_t index = 0; index < 2; ++index) {
    auto graph = MakeGraph(kReservationBytes);
    auto flight = memory().allocate(nullptr, *graph);
    ASSERT_TRUE(static_cast<bool>(flight)) << llvm::toString(flight.takeError());
    auto finalized = (*flight)->finalize();
    ASSERT_TRUE(static_cast<bool>(finalized)) << llvm::toString(finalized.takeError());
    allocations.push_back(std::move(*finalized));
  }
  auto error = memory().deallocate(std::move(allocations));
  ASSERT_FALSE(static_cast<bool>(error)) << llvm::toString(std::move(error));
  ASSERT_EQ(mapper().reservations.size(), 2U);
  EXPECT_EQ(mapper().reservations[0].End, mapper().reservations[1].Start);

  auto graph = MakeGraph(kReservationBytes * 2);
  auto flight = memory().allocate(nullptr, *graph);
  ASSERT_TRUE(static_cast<bool>(flight)) << llvm::toString(flight.takeError());
  auto finalized = (*flight)->finalize();
  ASSERT_TRUE(static_cast<bool>(finalized)) << llvm::toString(finalized.takeError());
  EXPECT_EQ(mapper().reservations.size(), 3U);
  EXPECT_EQ(GraphAddress(*graph), mapper().reservations[2].Start);
  error = memory().deallocate(std::move(*finalized));
  EXPECT_FALSE(static_cast<bool>(error)) << llvm::toString(std::move(error));
}

TEST_F(JitCodeMemoryTest, ReusesAndCoalescesPagesWithinTheSameReservationAfterAbandon) {
  auto first = MakeGraph(page_size());
  auto second = MakeGraph(page_size());
  auto first_flight = memory().allocate(nullptr, *first);
  ASSERT_TRUE(static_cast<bool>(first_flight)) << llvm::toString(first_flight.takeError());
  auto second_flight = memory().allocate(nullptr, *second);
  ASSERT_TRUE(static_cast<bool>(second_flight)) << llvm::toString(second_flight.takeError());
  EXPECT_EQ(GraphAddress(*second), GraphAddress(*first) + page_size());
  auto finalized = (*first_flight)->finalize();
  ASSERT_TRUE(static_cast<bool>(finalized)) << llvm::toString(finalized.takeError());
  (*second_flight)->abandon([](llvm::Error error) {
    EXPECT_FALSE(static_cast<bool>(error)) << llvm::toString(std::move(error));
  });
  auto error = memory().deallocate(std::move(*finalized));
  ASSERT_FALSE(static_cast<bool>(error)) << llvm::toString(std::move(error));

  auto combined = MakeGraph(kReservationBytes);
  auto flight = memory().allocate(nullptr, *combined);
  ASSERT_TRUE(static_cast<bool>(flight)) << llvm::toString(flight.takeError());
  EXPECT_EQ(GraphAddress(*combined), GraphAddress(*first));
  EXPECT_EQ(mapper().reservations.size(), 1U);
}

TEST_F(JitCodeMemoryTest, ReturnsReservationErrorsAndRemainsUsable) {
  mapper().fail_reserve = true;
  auto failed_graph = MakeGraph(page_size());
  auto failed = memory().allocate(nullptr, *failed_graph);
  ASSERT_FALSE(static_cast<bool>(failed));
  EXPECT_NE(llvm::toString(failed.takeError()).find("injected reserve failure"), std::string::npos);

  auto graph = MakeGraph(page_size());
  auto flight = memory().allocate(nullptr, *graph);
  ASSERT_TRUE(static_cast<bool>(flight)) << llvm::toString(flight.takeError());
  EXPECT_EQ(mapper().reservations.size(), 1U);
}

TEST_F(JitCodeMemoryTest, DoesNotReuseMemoryAfterInitializationFails) {
  auto graph = MakeGraph(kReservationBytes);
  auto flight = memory().allocate(nullptr, *graph);
  ASSERT_TRUE(static_cast<bool>(flight)) << llvm::toString(flight.takeError());
  mapper().fail_initialize = true;
  auto finalized = (*flight)->finalize();
  ASSERT_FALSE(static_cast<bool>(finalized));
  EXPECT_NE(llvm::toString(finalized.takeError()).find("injected initialize failure"),
            std::string::npos);

  auto next_graph = MakeGraph(kReservationBytes);
  auto next = memory().allocate(nullptr, *next_graph);
  ASSERT_TRUE(static_cast<bool>(next)) << llvm::toString(next.takeError());
  EXPECT_NE(GraphAddress(*next_graph), GraphAddress(*graph));
  EXPECT_EQ(mapper().reservations.size(), 2U);
}

TEST_F(JitCodeMemoryTest, DoesNotReuseMemoryAfterDeinitializationFails) {
  auto graph = MakeGraph(kReservationBytes);
  auto flight = memory().allocate(nullptr, *graph);
  ASSERT_TRUE(static_cast<bool>(flight)) << llvm::toString(flight.takeError());
  auto finalized = (*flight)->finalize();
  ASSERT_TRUE(static_cast<bool>(finalized)) << llvm::toString(finalized.takeError());
  mapper().fail_deinitialize = true;
  auto error = memory().deallocate(std::move(*finalized));
  ASSERT_TRUE(static_cast<bool>(error));
  EXPECT_NE(llvm::toString(std::move(error)).find("injected deinitialize failure"),
            std::string::npos);

  auto next_graph = MakeGraph(kReservationBytes);
  auto next = memory().allocate(nullptr, *next_graph);
  ASSERT_TRUE(static_cast<bool>(next)) << llvm::toString(next.takeError());
  EXPECT_NE(GraphAddress(*next_graph), GraphAddress(*graph));
  EXPECT_EQ(mapper().reservations.size(), 2U);
}

using ActionArguments =
    llvm::orc::shared::SPSArgList<llvm::orc::shared::SPSExecutorAddr, std::int32_t>;

llvm::orc::shared::CWrapperFunctionBuffer RecordAction(const char* data, std::size_t size) {
  return llvm::orc::shared::WrapperFunction<llvm::orc::shared::SPSError(
      llvm::orc::shared::SPSExecutorAddr,
      std::int32_t)>::handle(data, size,
                             [](ExecutorAddr target, std::int32_t value) {
                               target.toPtr<std::vector<std::int32_t>*>()->push_back(value);
                               return value == 0 ? llvm::createStringError(
                                                       "injected finalize action failure")
                                                 : llvm::Error::success();
                             })
      .release();
}

WrapperFunctionCall MakeAction(std::vector<std::int32_t>& events, std::int32_t value) {
  return llvm::cantFail(WrapperFunctionCall::Create<ActionArguments>(
      ExecutorAddr::fromPtr(&RecordAction), ExecutorAddr::fromPtr(&events), value));
}

TEST_F(JitCodeMemoryTest,
       RunsAllocationActionsOnceAndDeallocatesInReverseOrderIncludingEmptyGraphs) {
  std::vector<std::int32_t> events;
  std::vector<JITLinkMemoryManager::FinalizedAlloc> allocations;
  for (std::int32_t index = 1; index <= 3; ++index) {
    auto graph = MakeGraph(index == 2 ? 0 : page_size());
    graph->allocActions().push_back({
        .Finalize = MakeAction(events, index),
        .Dealloc = MakeAction(events, -index),
    });
    auto flight = memory().allocate(nullptr, *graph);
    ASSERT_TRUE(static_cast<bool>(flight)) << llvm::toString(flight.takeError());
    auto finalized = (*flight)->finalize();
    ASSERT_TRUE(static_cast<bool>(finalized)) << llvm::toString(finalized.takeError());
    allocations.push_back(std::move(*finalized));
  }
  EXPECT_EQ(events, (std::vector<std::int32_t>{1, 2, 3}));
  auto error = memory().deallocate(std::move(allocations));
  EXPECT_FALSE(static_cast<bool>(error)) << llvm::toString(std::move(error));
  EXPECT_EQ(events, (std::vector<std::int32_t>{1, 2, 3, -3, -2, -1}));
}

TEST_F(JitCodeMemoryTest, ReclaimsProtectedMemoryWhenAFinalizeActionFails) {
  std::vector<std::int32_t> events;
  auto graph = MakeGraph(kReservationBytes);
  graph->allocActions().push_back({
      .Finalize = MakeAction(events, 1),
      .Dealloc = MakeAction(events, -1),
  });
  graph->allocActions().push_back({
      .Finalize = MakeAction(events, 0),
      .Dealloc = MakeAction(events, -2),
  });
  auto flight = memory().allocate(nullptr, *graph);
  ASSERT_TRUE(static_cast<bool>(flight)) << llvm::toString(flight.takeError());
  auto finalized = (*flight)->finalize();
  ASSERT_FALSE(static_cast<bool>(finalized));
  EXPECT_NE(llvm::toString(finalized.takeError()).find("injected finalize action failure"),
            std::string::npos);
  EXPECT_EQ(events, (std::vector<std::int32_t>{1, 0, -1}));
  EXPECT_EQ(mapper().deinitializations, 1U);

  auto next_graph = MakeGraph(kReservationBytes);
  auto next = memory().allocate(nullptr, *next_graph);
  ASSERT_TRUE(static_cast<bool>(next)) << llvm::toString(next.takeError());
  EXPECT_EQ(GraphAddress(*next_graph), GraphAddress(*graph));
  EXPECT_EQ(mapper().reservations.size(), 1U);
}

TEST_F(JitCodeMemoryTest, EmptyGraphsDoNotReserveOrDeinitializeMemory) {
  auto graph = MakeGraph(0);
  auto flight = memory().allocate(nullptr, *graph);
  ASSERT_TRUE(static_cast<bool>(flight)) << llvm::toString(flight.takeError());
  auto finalized = (*flight)->finalize();
  ASSERT_TRUE(static_cast<bool>(finalized)) << llvm::toString(finalized.takeError());
  auto error = memory().deallocate(std::move(*finalized));
  EXPECT_FALSE(static_cast<bool>(error)) << llvm::toString(std::move(error));
  EXPECT_TRUE(mapper().reservations.empty());
  EXPECT_EQ(mapper().deinitializations, 0U);
}

}  // namespace
}  // namespace vela::compiler::jit
