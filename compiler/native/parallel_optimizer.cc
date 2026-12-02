#include "compiler/native/parallel_optimizer.h"

#include <algorithm>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <expected>
#include <memory>
#include <mutex>
#include <string>
#include <utility>
#include <vector>
#include "compiler/native/compile_progress.h"

#include <absl/container/flat_hash_map.h>

#include <llvm/ADT/STLFunctionalExtras.h>
#include <llvm/ADT/SmallVector.h>
#include <llvm/ADT/StringRef.h>
#include <llvm/Bitcode/BitcodeReader.h>
#include <llvm/Bitcode/BitcodeWriter.h>
#include <llvm/IR/Attributes.h>
#include <llvm/IR/Function.h>
#include <llvm/IR/GlobalValue.h>
#include <llvm/IR/GlobalVariable.h>
#include <llvm/IR/InstIterator.h>
#include <llvm/IR/InstrTypes.h>
#include <llvm/IR/LLVMContext.h>
#include <llvm/IR/Module.h>
#include <llvm/IR/PassManager.h>
#include <llvm/Linker/Linker.h>
#include <llvm/Support/Casting.h>
#include <llvm/Support/Error.h>
#include <llvm/Support/MemoryBufferRef.h>
#include <llvm/Support/ThreadPool.h>
#include <llvm/Support/Threading.h>
#include <llvm/Support/raw_ostream.h>
#include <llvm/Transforms/IPO/GlobalDCE.h>
#include <llvm/Transforms/Utils/Cloning.h>
#include <llvm/Transforms/Utils/SplitModule.h>
#include <llvm/Transforms/Utils/ValueMapper.h>

namespace vela::compiler::native {
namespace {

using Bitcode = llvm::SmallVector<char, 0>;

struct SymbolLinkage final {
  llvm::GlobalValue::LinkageTypes linkage;
  llvm::GlobalValue::VisibilityTypes visibility;
  bool dso_local;
};

std::uint32_t PartitionCount(const llvm::Module& module, std::uint32_t jobs) {
  std::size_t functions = 0;
  std::size_t instructions = 0;
  for (const auto& function : module) {
    if (!function.isDeclaration()) {
      ++functions;
      instructions += function.getInstructionCount();
    }
  }
  if (jobs == 0) {
    // 位码复制与独立分析需要固定开销；自动并行按 IR 工作量和物理核心数限流。
    constexpr std::size_t kInstructionsPerPartition = 4096;
    const auto hardware = llvm::heavyweight_hardware_concurrency().compute_thread_count();
    jobs = static_cast<std::uint32_t>(std::min<std::size_t>(
        hardware, std::max<std::size_t>(1, instructions / kInstructionsPerPartition)));
  }
  return static_cast<std::uint32_t>(
      std::max<std::size_t>(1, std::min<std::size_t>(jobs, functions)));
}

Bitcode WriteBitcode(const llvm::Module& module) {
  Bitcode bytes;
  llvm::raw_svector_ostream stream(bytes);
  llvm::WriteBitcodeToFile(module, stream);
  return bytes;
}

void ImportDefinitions(llvm::Module& source, llvm::Module* partition) {
  llvm::ValueToValueMapTy values;
  for (auto& value : source.global_values()) {
    values[&value] = partition->getNamedValue(value.getName());
  }
  // 只读描述允许各分区独立常量折叠；实际存储只由其原属分区发射。
  for (auto& global : source.globals()) {
    auto* imported = partition->getGlobalVariable(global.getName(), true);
    if (global.isConstant() && global.hasInitializer() && imported->isDeclaration()) {
      imported->setInitializer(llvm::MapValue(global.getInitializer(), values));
      imported->setLinkage(llvm::GlobalValue::AvailableExternallyLinkage);
      imported->setComdat(nullptr);
    }
  }
  // 从当前引用出发导入传递依赖，避免定义顺序决定内联和属性推导能否看见函数体。
  constexpr std::size_t kInlinePendingFunctions = 32;
  llvm::SmallVector<llvm::Function*, kInlinePendingFunctions> pending;
  for (auto& function : source) {
    const auto* imported = partition->getFunction(function.getName());
    if (!imported->use_empty()) {
      pending.push_back(&function);
    }
  }
  constexpr std::size_t kImportedFunctionInstructions = 256;
  while (!pending.empty()) {
    auto& function = *pending.pop_back_val();
    auto* imported = partition->getFunction(function.getName());
    if (function.isDeclaration() || !imported->isDeclaration() ||
        function.hasFnAttribute(llvm::Attribute::NoInline) ||
        (function.getInstructionCount() > kImportedFunctionInstructions &&
         !function.hasFnAttribute(llvm::Attribute::AlwaysInline))) {
      continue;
    }
    for (std::size_t index = 0; index < function.arg_size(); ++index) {
      values[function.getArg(static_cast<unsigned>(index))] =
          imported->getArg(static_cast<unsigned>(index));
    }
    llvm::SmallVector<llvm::ReturnInst*, 4> returns;
    llvm::CloneFunctionInto(imported, &function, values,
                            llvm::CloneFunctionChangeType::ClonedModule, returns);
    imported->setLinkage(llvm::GlobalValue::AvailableExternallyLinkage);
    imported->setComdat(nullptr);
    for (const auto& instruction : llvm::instructions(function)) {
      const auto* call = llvm::dyn_cast<llvm::CallBase>(&instruction);
      auto* callee = call == nullptr ? nullptr : call->getCalledFunction();
      if (callee != nullptr) {
        pending.push_back(callee);
      }
    }
  }
}

std::expected<Bitcode, std::string> OptimizePartition(
    const Bitcode& bytes,
    llvm::function_ref<std::expected<void, std::string>(llvm::Module&)> optimize) {
  llvm::LLVMContext context;
  const llvm::MemoryBufferRef buffer(llvm::StringRef(bytes.data(), bytes.size()), "vela.partition");
  auto parsed = llvm::parseBitcodeFile(buffer, context);
  if (!parsed) {
    return std::unexpected("cannot read native partition: " + llvm::toString(parsed.takeError()));
  }
  auto& module = **parsed;
  if (const auto optimized = optimize(module); !optimized) {
    return std::unexpected(optimized.error());
  }
  return WriteBitcode(module);
}

std::expected<void, std::string> LinkPartitions(
    llvm::Module& combined,
    std::vector<std::expected<Bitcode, std::string>>& outputs) {
  for (auto& output : outputs) {
    if (!output) {
      return std::unexpected(std::move(output.error()));
    }
    const auto& bytes = *output;
    const llvm::MemoryBufferRef buffer(llvm::StringRef(bytes.data(), bytes.size()),
                                       "vela.partition");
    auto parsed = llvm::parseBitcodeFile(buffer, combined.getContext());
    if (!parsed) {
      return std::unexpected("cannot read optimized native partition: " +
                             llvm::toString(parsed.takeError()));
    }
    if (llvm::Linker::linkModules(combined, std::move(*parsed))) {
      return std::unexpected("cannot merge optimized native partitions");
    }
  }
  return {};
}

}  // namespace

std::expected<void, std::string> OptimizeModulePartitions(
    std::unique_ptr<llvm::Module>& module,
    std::uint32_t jobs,
    llvm::function_ref<std::expected<void, std::string>(llvm::Module&)> optimize,
    const NativeCompileProgressCallback& progress) {
  const auto count = PartitionCount(*module, jobs);
  using Clock = std::chrono::steady_clock;
  const auto partitioning = Clock::now();
  if (progress) {
    progress({.phase = NativeCompilePhase::Partitioning, .total = count});
  }
  if (count == 1) {
    if (progress) {
      progress({
          .phase = NativeCompilePhase::Partitioning,
          .completed = 1,
          .elapsed = Clock::now() - partitioning,
      });
    }
    return optimize(*module);
  }
  absl::flat_hash_map<std::string, SymbolLinkage> symbols;
  std::size_t unnamed = 0;
  for (auto& value : module->global_values()) {
    if (!value.isDeclaration()) {
      if (!value.hasName()) {
        value.setName("vela.partition.local." + std::to_string(unnamed++));
      }
      symbols.emplace(std::string(value.getName()), SymbolLinkage{
                                                        .linkage = value.getLinkage(),
                                                        .visibility = value.getVisibility(),
                                                        .dso_local = value.isDSOLocal(),
                                                    });
    }
  }
  std::vector<Bitcode> inputs;
  inputs.reserve(count);
  llvm::SplitModule(
      *module, count,
      [&](std::unique_ptr<llvm::Module> partition) {
        ImportDefinitions(*module, partition.get());
        inputs.push_back(WriteBitcode(*partition));
      },
      false, true);
  std::vector<std::expected<Bitcode, std::string>> outputs(count);
  if (progress) {
    progress({
        .phase = NativeCompilePhase::Partitioning,
        .completed = count,
        .total = count,
        .elapsed = Clock::now() - partitioning,
    });
    progress({.phase = NativeCompilePhase::Partitions, .total = count});
  }
  const auto optimizing = Clock::now();
  std::mutex reporting;
  std::uint32_t completed = 0;
  llvm::StdThreadPool workers(llvm::hardware_concurrency(count));
  for (std::size_t index = 0; index < inputs.size(); ++index) {
    workers.async([&, index] {
      outputs[index] = OptimizePartition(inputs[index], optimize);
      if (progress && outputs[index]) {
        const std::scoped_lock lock(reporting);
        progress({
            .phase = NativeCompilePhase::Partitions,
            .completed = ++completed,
            .total = count,
            .elapsed = Clock::now() - optimizing,
        });
      }
    });
  }
  workers.wait();
  const auto merging = Clock::now();
  if (progress) {
    progress({.phase = NativeCompilePhase::Merging});
  }
  auto combined =
      std::make_unique<llvm::Module>(module->getModuleIdentifier(), module->getContext());
  combined->setTargetTriple(module->getTargetTriple());
  combined->setDataLayout(module->getDataLayout());
  if (auto linked = LinkPartitions(*combined, outputs); !linked) {
    return linked;
  }
  for (auto& value : combined->global_values()) {
    const auto found = symbols.find(value.getName());
    if (found != symbols.end() && !value.isDeclaration()) {
      const auto& original = found->second;
      value.setLinkage(original.linkage);
      value.setVisibility(original.visibility);
      value.setDSOLocal(original.dso_local);
    }
  }
  llvm::ModuleAnalysisManager analyses;
  llvm::GlobalDCEPass().run(*combined, analyses);
  module = std::move(combined);
  if (progress) {
    progress(
        {.phase = NativeCompilePhase::Merging, .completed = 1, .elapsed = Clock::now() - merging});
  }
  return {};
}

}  // namespace vela::compiler::native
