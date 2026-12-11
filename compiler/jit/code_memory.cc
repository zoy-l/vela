#include "compiler/jit/code_memory.h"

#include <cstddef>
#include <memory>
#include <mutex>
#include <ranges>
#include <utility>
#include <vector>

#include <llvm/ADT/FunctionExtras.h>
#include <llvm/ExecutionEngine/JITLink/JITLink.h>
#include <llvm/ExecutionEngine/JITLink/JITLinkDylib.h>
#include <llvm/ExecutionEngine/JITLink/JITLinkMemoryManager.h>
#include <llvm/ExecutionEngine/Orc/MemoryMapper.h>
#include <llvm/ExecutionEngine/Orc/Shared/AllocationActions.h>
#include <llvm/ExecutionEngine/Orc/Shared/ExecutorAddress.h>
#include <llvm/ExecutionEngine/Orc/Shared/WrapperFunctionUtils.h>
#include <llvm/Support/Error.h>
#include <llvm/Support/MathExtras.h>

namespace vela::compiler::jit {
namespace {

// 保留按系统页复用小对象的能力，避免每个对象独占 Windows 的 64 KiB 预留区。
constexpr std::size_t kReservationBytes = std::size_t{64} * 1024;

}  // namespace

struct CodeMemory::Allocation final {
  Range range;
  llvm::orc::ExecutorAddr initialized;
  std::vector<llvm::orc::shared::WrapperFunctionCall> dealloc_actions;
};

class CodeMemory::InFlight final : public JITLinkMemoryManager::InFlightAlloc {
 public:
  InFlight(CodeMemory& parent,
           llvm::jitlink::LinkGraph& graph,
           Range range,
           std::vector<llvm::orc::MemoryMapper::AllocInfo::SegInfo> segments)
      : parent_(parent),
        graph_(graph),
        allocation_(std::make_unique<Allocation>(
            Allocation{.range = range, .initialized = {}, .dealloc_actions = {}})),
        segments_(std::move(segments)) {}

  InFlight(const InFlight&) = delete;
  InFlight& operator=(const InFlight&) = delete;
  InFlight(InFlight&&) = delete;
  InFlight& operator=(InFlight&&) = delete;

  ~InFlight() override {
    if (allocation_) {
      parent_.Reclaim(allocation_->range);
    }
  }

  void abandon(OnAbandonedFunction on_abandoned) override {
    parent_.Reclaim(allocation_->range);
    allocation_.reset();
    on_abandoned(llvm::Error::success());
  }

  void finalize(OnFinalizedFunction on_finalized) override {
    llvm::orc::MemoryMapper::AllocInfo info;
    info.MappingBase = allocation_->range.start;
    info.Segments = std::move(segments_);
    auto on_initialized = [parent = &parent_, allocation = std::move(allocation_),
                           actions = std::move(graph_.allocActions()),
                           on_finalized = std::move(on_finalized)](
                              llvm::Expected<llvm::orc::ExecutorAddr> initialized) mutable {
      if (!initialized) {
        // initialize 失败时权限可能已部分改变，该区间只能随 reservation 最终释放。
        on_finalized(llvm::createStringError("JIT memory initialization failed: %s",
                                             llvm::toString(initialized.takeError()).c_str()));
        return;
      }
      allocation->initialized = *initialized;
      auto dealloc_actions = llvm::orc::shared::runFinalizeActions(actions);
      if (!dealloc_actions) {
        auto error = dealloc_actions.takeError();
        parent->deallocate(
            FinalizedAlloc(llvm::orc::ExecutorAddr::fromPtr(allocation.release())),
            [error = std::move(error),
             on_finalized = std::move(on_finalized)](llvm::Error cleanup_error) mutable {
              on_finalized(llvm::joinErrors(std::move(error), std::move(cleanup_error)));
            });
        return;
      }
      allocation->dealloc_actions = std::move(*dealloc_actions);
      on_finalized(FinalizedAlloc(llvm::orc::ExecutorAddr::fromPtr(allocation.release())));
    };
    if (info.Segments.empty()) {
      on_initialized(llvm::orc::ExecutorAddr());
    } else {
      parent_.mapper_->initialize(info, std::move(on_initialized));
    }
  }

 private:
  CodeMemory& parent_;
  llvm::jitlink::LinkGraph& graph_;
  std::unique_ptr<Allocation> allocation_;
  std::vector<llvm::orc::MemoryMapper::AllocInfo::SegInfo> segments_;
};

CodeMemory::CodeMemory(std::unique_ptr<llvm::orc::MemoryMapper> mapper)
    : free_(free_allocator_), mapper_(std::move(mapper)) {}

CodeMemory::~CodeMemory() = default;

llvm::Expected<std::unique_ptr<CodeMemory>> CodeMemory::Create() {
  auto mapper = llvm::orc::InProcessMemoryMapper::Create();
  if (!mapper) {
    return mapper.takeError();
  }
  return std::make_unique<CodeMemory>(std::move(*mapper));
}

void CodeMemory::Acquire(std::size_t size,
                         llvm::unique_function<void(llvm::Expected<Range>)> on_acquired) {
  if (size == 0) {
    on_acquired(Range{});
    return;
  }
  Range selected;
  {
    const std::scoped_lock lock(mutex_);
    for (auto available = free_.begin(); available != free_.end(); ++available) {
      const auto start = available.start();
      const auto end = available.stop() + 1;
      if (end - start < size) {
        continue;
      }
      selected = {.start = start, .reservation = available.value(), .size = size};
      available.erase();
      if (start + size < end) {
        free_.insert(start + size, end - 1, selected.reservation);
      }
      break;
    }
  }
  if (selected.size != 0) {
    on_acquired(selected);
    return;
  }
  const auto bytes = llvm::alignTo(size, kReservationBytes);
  mapper_->reserve(bytes, [this, size, on_acquired = std::move(on_acquired)](
                              llvm::Expected<llvm::orc::ExecutorAddrRange> reserved) mutable {
    if (!reserved) {
      on_acquired(llvm::createStringError("JIT memory reservation failed: %s",
                                          llvm::toString(reserved.takeError()).c_str()));
      return;
    }
    const auto start = reserved->Start;
    if (start + size < reserved->End) {
      const std::scoped_lock lock(mutex_);
      free_.insert(start + size, reserved->End - 1, start);
    }
    on_acquired(Range{.start = start, .reservation = start, .size = size});
  });
}

void CodeMemory::Reclaim(const Range& range) {
  if (range.size == 0) {
    return;
  }
  const std::scoped_lock lock(mutex_);
  // IntervalMap 仅合并值相同的相邻区间，reservation 基址就是不可跨越的身份边界。
  free_.insert(range.start, range.start + range.size - 1, range.reservation);
}

void CodeMemory::allocate(const llvm::jitlink::JITLinkDylib* /*library*/,
                          llvm::jitlink::LinkGraph& graph,
                          OnAllocatedFunction on_allocated) {
  llvm::jitlink::BasicLayout layout(graph);
  const auto page_size = mapper_->getPageSize();
  auto sizes = layout.getContiguousPageBasedLayoutSizes(page_size);
  if (!sizes) {
    on_allocated(sizes.takeError());
    return;
  }
  Acquire(sizes->total(),
          [this, &graph, page_size, layout = std::move(layout),
           on_allocated = std::move(on_allocated)](llvm::Expected<Range> range) mutable {
            if (!range) {
              on_allocated(range.takeError());
              return;
            }
            auto next = range->start;
            std::vector<llvm::orc::MemoryMapper::AllocInfo::SegInfo> segments;
            for (auto& [group, segment] : layout.segments()) {
              const auto size = segment.ContentSize + segment.ZeroFillSize;
              segment.Addr = next;
              segment.WorkingMem = mapper_->prepare(graph, next, size);
              segments.push_back({
                  .Offset = next - range->start,
                  .WorkingMem = segment.WorkingMem,
                  .ContentSize = segment.ContentSize,
                  .ZeroFillSize = segment.ZeroFillSize,
                  .AG = group,
              });
              next += llvm::alignTo(size, page_size);
            }
            if (auto error = layout.apply()) {
              Reclaim(*range);
              on_allocated(std::move(error));
              return;
            }
            on_allocated(std::make_unique<InFlight>(*this, graph, *range, std::move(segments)));
          });
}

void CodeMemory::deallocate(std::vector<FinalizedAlloc> allocations,
                            OnDeallocatedFunction on_deallocated) {
  std::vector<std::unique_ptr<Allocation>> owned;
  std::vector<llvm::orc::ExecutorAddr> initialized;
  owned.reserve(allocations.size());
  initialized.reserve(allocations.size());
  for (auto& allocation : allocations) {
    auto record = std::unique_ptr<Allocation>(allocation.release().toPtr<Allocation*>());
    if (record->range.size != 0) {
      initialized.push_back(record->initialized);
    }
    owned.push_back(std::move(record));
  }
  llvm::Error error = llvm::Error::success();
  for (const auto& allocation : std::views::reverse(owned)) {
    error = llvm::joinErrors(std::move(error),
                             llvm::orc::shared::runDeallocActions(allocation->dealloc_actions));
  }
  auto on_deinitialized = [this, owned = std::move(owned), error = std::move(error),
                           on_deallocated =
                               std::move(on_deallocated)](llvm::Error cleanup_error) mutable {
    error = llvm::joinErrors(std::move(error), std::move(cleanup_error));
    if (!error) {
      for (const auto& allocation : owned) {
        Reclaim(allocation->range);
      }
    }
    on_deallocated(std::move(error));
  };
  if (initialized.empty()) {
    on_deinitialized(llvm::Error::success());
  } else {
    mapper_->deinitialize(initialized, std::move(on_deinitialized));
  }
}

}  // namespace vela::compiler::jit
