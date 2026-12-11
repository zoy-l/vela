#include "compiler/jit/code_memory.h"

#include <windows.h>  // IWYU pragma: keep

#include <errhandlingapi.h>
#include <memoryapi.h>
#include <winnt.h>

#include <array>
#include <cstddef>
#include <memory>
#include <utility>
#include <vector>

#include <gtest/gtest.h>
#include <llvm/ADT/BitmaskEnum.h>
#include <llvm/ExecutionEngine/JITLink/JITLink.h>
#include <llvm/ExecutionEngine/JITLink/JITLinkMemoryManager.h>
#include <llvm/ExecutionEngine/Orc/MemoryMapper.h>
#include <llvm/ExecutionEngine/Orc/Shared/ExecutorAddress.h>
#include <llvm/ExecutionEngine/Orc/Shared/MemoryFlags.h>
#include <llvm/ExecutionEngine/Orc/SymbolStringPool.h>
#include <llvm/Support/Error.h>
#include <llvm/Support/Memory.h>
#include <llvm/Support/Process.h>
#include <llvm/Support/WindowsError.h>
#include <llvm/TargetParser/SubtargetFeature.h>
#include <llvm/TargetParser/Triple.h>

namespace vela::compiler::jit {
namespace {

using llvm::operator|;

constexpr std::size_t kReservationBytes = std::size_t{64} * 1024;

struct AdjacentReservations final {
  AdjacentReservations() = default;
  AdjacentReservations(const AdjacentReservations&) = delete;
  AdjacentReservations& operator=(const AdjacentReservations&) = delete;
  AdjacentReservations(AdjacentReservations&&) = delete;
  AdjacentReservations& operator=(AdjacentReservations&&) = delete;

  ~AdjacentReservations() {
    for (auto& block : blocks) {
      EXPECT_FALSE(llvm::sys::Memory::releaseMappedMemory(block));
    }
  }

  std::array<llvm::sys::MemoryBlock, 2> blocks;
};

llvm::Expected<std::unique_ptr<AdjacentReservations>> ReserveAdjacentMemory() {
  auto* const span = VirtualAlloc(nullptr, kReservationBytes * 2, MEM_RESERVE, PAGE_NOACCESS);
  if (span == nullptr) {
    return llvm::errorCodeToError(llvm::mapWindowsError(GetLastError()));
  }
  const auto start = llvm::orc::ExecutorAddr::fromPtr(span);
  if (VirtualFree(span, 0, MEM_RELEASE) == 0) {
    return llvm::errorCodeToError(llvm::mapWindowsError(GetLastError()));
  }
  auto reservations = std::make_unique<AdjacentReservations>();
  for (std::size_t index = 0; index < reservations->blocks.size(); ++index) {
    auto* const address = (start + index * kReservationBytes).toPtr<void*>();
    auto* const block =
        VirtualAlloc(address, kReservationBytes, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
    if (block == nullptr) {
      return llvm::errorCodeToError(llvm::mapWindowsError(GetLastError()));
    }
    reservations->blocks[index] = llvm::sys::MemoryBlock(block, kReservationBytes);
  }
  return reservations;
}

class AdjacentMapper final : public llvm::orc::InProcessMemoryMapper {
 public:
  AdjacentMapper(unsigned int page_size, AdjacentReservations& reservations)
      : InProcessMemoryMapper(page_size), reservations_(reservations) {}

  void reserve(std::size_t bytes, OnReservedFunction on_reserved) override {
    const auto index = reserve_count_++;
    if (index < reservations_.blocks.size()) {
      const auto& block = reservations_.blocks[index];
      EXPECT_EQ(bytes, block.allocatedSize());
      on_reserved(llvm::orc::ExecutorAddrRange(llvm::orc::ExecutorAddr::fromPtr(block.base()),
                                               block.allocatedSize()));
    } else {
      InProcessMemoryMapper::reserve(bytes, std::move(on_reserved));
    }
  }

  [[nodiscard]] std::size_t reserve_count() const { return reserve_count_; }

 private:
  AdjacentReservations& reservations_;
  std::size_t reserve_count_ = 0;
};

TEST(JitCodeMemoryWindowsTest, FinalizesLargerCodeAfterAdjacentReservationsAreFreed) {
  auto reservations = ReserveAdjacentMemory();
  ASSERT_TRUE(static_cast<bool>(reservations)) << llvm::toString(reservations.takeError());
  auto page_size = llvm::sys::Process::getPageSize();
  ASSERT_TRUE(static_cast<bool>(page_size)) << llvm::toString(page_size.takeError());
  auto mapper = std::make_unique<AdjacentMapper>(*page_size, **reservations);
  const auto* const observed = mapper.get();
  CodeMemory memory(std::move(mapper));

  llvm::jitlink::LinkGraph graph("adjacent-windows-reservations",
                                 std::make_shared<llvm::orc::SymbolStringPool>(),
                                 llvm::Triple("x86_64-pc-windows-msvc"), llvm::SubtargetFeatures(),
                                 [](llvm::jitlink::Edge::Kind) { return "unused"; });
  auto& text = graph.createSection(".text", llvm::orc::MemProt::Read | llvm::orc::MemProt::Exec);
  auto& block = graph.createZeroFillBlock(text, kReservationBytes, {}, 1, 0);
  std::vector<llvm::jitlink::JITLinkMemoryManager::FinalizedAlloc> allocations;
  for (std::size_t index = 0; index < 2; ++index) {
    auto flight = memory.allocate(nullptr, graph);
    ASSERT_TRUE(static_cast<bool>(flight)) << llvm::toString(flight.takeError());
    auto finalized = (*flight)->finalize();
    ASSERT_TRUE(static_cast<bool>(finalized)) << llvm::toString(finalized.takeError());
    allocations.push_back(std::move(*finalized));
  }
  auto error = memory.deallocate(std::move(allocations));
  ASSERT_FALSE(static_cast<bool>(error)) << llvm::toString(std::move(error));
  block.setZeroFillSize(kReservationBytes * 2);
  auto flight = memory.allocate(nullptr, graph);
  ASSERT_TRUE(static_cast<bool>(flight)) << llvm::toString(flight.takeError());
  auto finalized = (*flight)->finalize();
  ASSERT_TRUE(static_cast<bool>(finalized)) << llvm::toString(finalized.takeError());
  EXPECT_EQ(observed->reserve_count(), 3U);
  error = memory.deallocate(std::move(*finalized));
  EXPECT_FALSE(static_cast<bool>(error)) << llvm::toString(std::move(error));
}

}  // namespace
}  // namespace vela::compiler::jit
