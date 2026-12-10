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
#include <llvm/ADT/SetVector.h>
#include <llvm/ADT/SmallVector.h>
#include <llvm/ADT/StringRef.h>
#include <llvm/Analysis/ValueTracking.h>
#include <llvm/Bitcode/BitcodeReader.h>
#include <llvm/Bitcode/BitcodeWriter.h>
#include <llvm/IR/Attributes.h>
#include <llvm/IR/Function.h>
#include <llvm/IR/GlobalValue.h>
#include <llvm/IR/GlobalVariable.h>
#include <llvm/IR/InstIterator.h>
#include <llvm/IR/InstrTypes.h>
#include <llvm/IR/Instructions.h>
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

constexpr std::size_t kInlineOptimizationInputs = 32;

void FindOptimizationInputs(
    const llvm::Function& function,
    llvm::SmallSetVector<const llvm::Function*, kInlineOptimizationInputs>& callees,
    llvm::SmallSetVector<const llvm::GlobalVariable*, kInlineOptimizationInputs>& constants) {
  for (const auto& instruction : llvm::instructions(function)) {
    if (const auto* call = llvm::dyn_cast<llvm::CallBase>(&instruction)) {
      const auto* callee =
          llvm::dyn_cast<llvm::Function>(call->getCalledOperand()->stripPointerCastsAndAliases());
      if (callee != nullptr && !callee->isDeclaration() &&
          !call->hasFnAttr(llvm::Attribute::NoInline)) {
        callees.insert(callee);
      }
    } else if (const auto* load = llvm::dyn_cast<llvm::LoadInst>(&instruction)) {
      const auto* global = llvm::dyn_cast<llvm::GlobalVariable>(
          llvm::getUnderlyingObject(load->getPointerOperand()));
      if (global != nullptr && global->isConstant() && global->hasDefinitiveInitializer()) {
        constants.insert(global);
      }
    } else if (const auto* store = llvm::dyn_cast<llvm::StoreInst>(&instruction)) {
      // 局部位置描述符携带访问器地址；内联调用者后可解除间接调用，分区必须带上定义。
      // 映像表中的地址由链接器解析，不沿全局地址表导入无关函数。
      const auto* callee =
          llvm::dyn_cast<llvm::Function>(store->getValueOperand()->stripPointerCastsAndAliases());
      if (callee != nullptr && !callee->isDeclaration() &&
          llvm::isa<llvm::AllocaInst>(llvm::getUnderlyingObject(store->getPointerOperand()))) {
        callees.insert(callee);
      }
    }
  }
}

void ImportDefinitions(llvm::Module& source, llvm::Module* partition) {
  llvm::ValueToValueMapTy values;
  for (auto& value : source.global_values()) {
    values[&value] = partition->getNamedValue(value.getName());
  }
  // 镜像描述中的函数地址和表地址由最终链接解析。优化只需当前代码能调用或读取的定义。
  llvm::SmallSetVector<const llvm::Function*, kInlineOptimizationInputs> callees;
  llvm::SmallSetVector<const llvm::GlobalVariable*, kInlineOptimizationInputs> constants;
  for (const auto& function : source) {
    if (!partition->getFunction(function.getName())->isDeclaration()) {
      FindOptimizationInputs(function, callees, constants);
    }
  }
  constexpr std::size_t kImportedFunctionInstructions = 256;
  for (std::size_t callee_index = 0; callee_index < callees.size(); ++callee_index) {
    const auto& function = *callees[callee_index];
    auto* imported = partition->getFunction(function.getName());
    if (!imported->isDeclaration() || function.hasFnAttribute(llvm::Attribute::NoInline) ||
        (function.getInstructionCount() > kImportedFunctionInstructions &&
         !function.hasFnAttribute(llvm::Attribute::AlwaysInline))) {
      continue;
    }
    for (std::size_t argument = 0; argument < function.arg_size(); ++argument) {
      const auto argument_index = static_cast<unsigned>(argument);
      values[function.getArg(argument_index)] = imported->getArg(argument_index);
    }
    llvm::SmallVector<llvm::ReturnInst*, 4> returns;
    llvm::CloneFunctionInto(imported, &function, values,
                            llvm::CloneFunctionChangeType::ClonedModule, returns);
    imported->setLinkage(llvm::GlobalValue::AvailableExternallyLinkage);
    imported->setComdat(nullptr);
    FindOptimizationInputs(function, callees, constants);
  }
  for (const auto* global : constants) {
    auto* imported = partition->getGlobalVariable(global->getName(), true);
    if (imported->isDeclaration()) {
      imported->setInitializer(llvm::MapValue(global->getInitializer(), values));
      imported->setLinkage(llvm::GlobalValue::AvailableExternallyLinkage);
      imported->setComdat(nullptr);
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
  RemoveDeadGlobals(*combined);
  module = std::move(combined);
  if (progress) {
    progress(
        {.phase = NativeCompilePhase::Merging, .completed = 1, .elapsed = Clock::now() - merging});
  }
  return {};
}

void RemoveDeadGlobals(llvm::Module& module) {
  llvm::ModuleAnalysisManager analyses;
  llvm::GlobalDCEPass().run(module, analyses);
}

}  // namespace vela::compiler::native
