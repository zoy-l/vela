#include "compiler/jit/code_resources.h"
#include "compiler/jit/code_batch.h"

#include <atomic>
#include <cstddef>
#include <memory>
#include <string_view>
#include <utility>

#include <llvm/ADT/BitmaskEnum.h>
#include <llvm/ExecutionEngine/JITLink/JITLink.h>
#include <llvm/ExecutionEngine/Orc/Core.h>
#include <llvm/ExecutionEngine/Orc/ObjectLinkingLayer.h>
#include <llvm/ExecutionEngine/Orc/Shared/MemoryFlags.h>
#include <llvm/ExecutionEngine/Orc/SymbolStringPool.h>
#include <llvm/Support/Error.h>
#include "compiler/jit/engine.h"
#include "compiler/jit/link_resources.h"

namespace vela::compiler::jit {
namespace {

struct CodeMemory final {
  std::size_t executable = 0;
  std::size_t read_only = 0;
  std::size_t writable = 0;

  void Add(CodeMemory memory) noexcept {
    executable += memory.executable;
    read_only += memory.read_only;
    writable += memory.writable;
  }
};

CodeMemory Measure(const llvm::jitlink::LinkGraph& graph) {
  using llvm::orc::MemProt;
  CodeMemory memory;
  for (const auto& section : graph.sections()) {
    if (section.getMemLifetime() != llvm::orc::MemLifetime::Standard) {
      continue;
    }
    std::size_t bytes = 0;
    for (const auto* block : section.blocks()) {
      bytes += block->getSize();
    }
    const auto protection = section.getMemProt();
    if (llvm::operator&(protection, MemProt::Exec) != MemProt::None) {
      memory.executable += bytes;
    } else if (llvm::operator&(protection, MemProt::Write) != MemProt::None) {
      memory.writable += bytes;
    } else {
      memory.read_only += bytes;
    }
  }
  return memory;
}

class ResourceAccounting final : public LinkResources<CodeMemory, CodeMemory> {
 public:
  explicit ResourceAccounting(std::shared_ptr<CodeResourceCounters> counters)
      : counters_(std::move(counters)) {}
  ~ResourceAccounting() override { ReleaseAll(); }
  ResourceAccounting(const ResourceAccounting&) = delete;
  ResourceAccounting& operator=(const ResourceAccounting&) = delete;
  ResourceAccounting(ResourceAccounting&&) = delete;
  ResourceAccounting& operator=(ResourceAccounting&&) = delete;

  void modifyPassConfig(llvm::orc::MaterializationResponsibility& responsibility,
                        [[maybe_unused]] llvm::jitlink::LinkGraph& graph,
                        llvm::jitlink::PassConfiguration& config) override {
    config.PostFixupPasses.emplace_back([this, &responsibility](llvm::jitlink::LinkGraph& graph) {
      Prepare(responsibility, Measure(graph));
      return llvm::Error::success();
    });
  }

 private:
  llvm::Error Register(CodeMemory& registered, CodeMemory& memory) override {
    registered.Add(memory);
    counters_->executable_bytes.fetch_add(memory.executable, std::memory_order_relaxed);
    counters_->read_only_bytes.fetch_add(memory.read_only, std::memory_order_relaxed);
    counters_->writable_bytes.fetch_add(memory.writable, std::memory_order_relaxed);
    return llvm::Error::success();
  }

  void Release(CodeMemory& memory) noexcept override {
    counters_->executable_bytes.fetch_sub(memory.executable, std::memory_order_relaxed);
    counters_->read_only_bytes.fetch_sub(memory.read_only, std::memory_order_relaxed);
    counters_->writable_bytes.fetch_sub(memory.writable, std::memory_order_relaxed);
  }
  void Merge(CodeMemory& target, CodeMemory source) override { target.Add(source); }
  std::shared_ptr<CodeResourceCounters> counters_;
};

}  // namespace

void InstallResourceAccounting(CodeLinker& jit, std::shared_ptr<CodeResourceCounters> counters) {
  jit.getObjLinkingLayer().addPlugin(std::make_shared<ResourceAccounting>(std::move(counters)));
}

CodeResourceCounts CodeResourceCounters::Snapshot() const noexcept {
  return {
      .batches = batches.load(std::memory_order_relaxed),
      .functions = functions.load(std::memory_order_relaxed),
      .images = images.load(std::memory_order_relaxed),
      .image_data_bytes = image_data_bytes.load(std::memory_order_relaxed),
      .executable_bytes = executable_bytes.load(std::memory_order_relaxed),
      .read_only_bytes = read_only_bytes.load(std::memory_order_relaxed),
      .writable_bytes = writable_bytes.load(std::memory_order_relaxed),
      .constant_payload_bytes = constant_payload_bytes.load(std::memory_order_relaxed),
      .debug_payload_bytes = debug_payload_bytes.load(std::memory_order_relaxed),
  };
}

CodeBatch::CodeBatch(std::shared_ptr<CodeLinker> source,
                     llvm::orc::JITDylib& library,
                     std::shared_ptr<CodeResourceCounters> counts,
                     std::size_t count)
    : jit(std::move(source)),
      dylib(library),
      tracker(library.createResourceTracker()),
      counters(std::move(counts)),
      functions(count) {
  counters->batches.fetch_add(1, std::memory_order_relaxed);
  counters->functions.fetch_add(count, std::memory_order_relaxed);
}

CodeBatch::~CodeBatch() {
  auto& session = jit->getExecutionSession();
  if (!tracker->isDefunct()) {
    if (auto error = tracker->remove()) {
      session.reportError(std::move(error));
    }
  }
  if (auto error = session.removeJITDylib(dylib)) {
    session.reportError(std::move(error));
  }
  counters->functions.fetch_sub(functions.load(std::memory_order_relaxed),
                                std::memory_order_relaxed);
  counters->batches.fetch_sub(1, std::memory_order_relaxed);
}

llvm::orc::SymbolStringPtr BatchSymbols::Get(std::string_view name) {
  const auto [found, inserted] = symbols_.try_emplace(name);
  if (inserted) {
    found->second = jit_->mangleAndIntern(llvm::StringRef(name.data(), name.size()));
  }
  return found->second;
}

}  // namespace vela::compiler::jit
