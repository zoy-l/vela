#pragma once

#include <cstddef>
#include <memory>
#include <mutex>
#include <vector>

#include <llvm/ADT/FunctionExtras.h>
#include <llvm/ADT/IntervalMap.h>
#include <llvm/ExecutionEngine/JITLink/JITLinkDylib.h>
#include <llvm/ExecutionEngine/JITLink/JITLinkMemoryManager.h>
#include <llvm/ExecutionEngine/Orc/MemoryMapper.h>
#include <llvm/ExecutionEngine/Orc/Shared/ExecutorAddress.h>
#include <llvm/Support/Error.h>

namespace vela::compiler::jit {

// 在单个 reservation 内按页复用代码，保留 Windows VirtualProtect 所需的预留边界。
class CodeMemory final : public llvm::jitlink::JITLinkMemoryManager {
 public:
  explicit CodeMemory(std::unique_ptr<llvm::orc::MemoryMapper> mapper);
  CodeMemory(const CodeMemory&) = delete;
  CodeMemory& operator=(const CodeMemory&) = delete;
  CodeMemory(CodeMemory&&) = delete;
  CodeMemory& operator=(CodeMemory&&) = delete;
  ~CodeMemory() override;

  static llvm::Expected<std::unique_ptr<CodeMemory>> Create();

  using JITLinkMemoryManager::allocate;
  void allocate(const llvm::jitlink::JITLinkDylib* library,
                llvm::jitlink::LinkGraph& graph,
                OnAllocatedFunction on_allocated) override;

  using JITLinkMemoryManager::deallocate;
  void deallocate(std::vector<FinalizedAlloc> allocations,
                  OnDeallocatedFunction on_deallocated) override;

 private:
  struct Range final {
    llvm::orc::ExecutorAddr start;
    llvm::orc::ExecutorAddr reservation;
    std::size_t size = 0;
  };

  struct Allocation;
  class InFlight;

  void Acquire(std::size_t size, llvm::unique_function<void(llvm::Expected<Range>)> on_acquired);
  void Reclaim(const Range& range);

  using FreeRanges = llvm::IntervalMap<llvm::orc::ExecutorAddr, llvm::orc::ExecutorAddr>;
  std::mutex mutex_;
  FreeRanges::Allocator free_allocator_;
  FreeRanges free_;
  std::unique_ptr<llvm::orc::MemoryMapper> mapper_;
};

}  // namespace vela::compiler::jit
