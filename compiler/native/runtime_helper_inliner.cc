#include "compiler/native/runtime_helper_inliner.h"

#include <algorithm>
#include <cstddef>
#include <expected>
#include <string>
#include <utility>

#include <llvm/ADT/DenseMap.h>
#include <llvm/ADT/SmallPtrSet.h>
#include <llvm/ADT/StringRef.h>
#include <llvm/ADT/StringSet.h>
#include <llvm/Analysis/LoopInfo.h>
#include <llvm/Bitcode/BitcodeReader.h>
#include <llvm/IR/Attributes.h>
#include <llvm/IR/Dominators.h>
#include <llvm/IR/Function.h>
#include <llvm/IR/GlobalValue.h>
#include <llvm/IR/InstIterator.h>
#include <llvm/IR/InstrTypes.h>
#include <llvm/IR/Intrinsics.h>
#include <llvm/IR/Module.h>
#include <llvm/Linker/Linker.h>
#include <llvm/Support/Casting.h>
#include <llvm/Support/Error.h>
#include <llvm/Support/MemoryBufferRef.h>
#include <llvm/TargetParser/Triple.h>
#include <llvm/Transforms/IPO/Internalize.h>

#include "runtime/native_build_identity.h"
#include "runtime/native_runtime_helpers.h"

namespace vela::compiler::native {
namespace {

constexpr auto kRuntimeHelperAttribute = "vela.runtime.helper";
constexpr std::size_t kRuntimeInlineInstructionBudget = 8192;
constexpr std::size_t kInlineVisitedHelpers = 32;

std::size_t ExpandedHelperInstructions(const llvm::Function& function,
                                       llvm::DenseMap<const llvm::Function*, std::size_t>& costs,
                                       llvm::SmallPtrSetImpl<const llvm::Function*>& visiting) {
  if (const auto found = costs.find(&function); found != costs.end()) {
    return found->second;
  }
  if (!visiting.insert(&function).second) {
    return kRuntimeInlineInstructionBudget + 1;
  }
  auto instructions = static_cast<std::size_t>(function.getInstructionCount());
  for (const auto& instruction : llvm::instructions(function)) {
    const auto* call = llvm::dyn_cast<llvm::CallBase>(&instruction);
    const auto* callee = call == nullptr ? nullptr : call->getCalledFunction();
    if (callee != nullptr && !callee->isDeclaration() &&
        callee->hasFnAttribute(llvm::Attribute::AlwaysInline)) {
      instructions += ExpandedHelperInstructions(*callee, costs, visiting);
      if (instructions > kRuntimeInlineInstructionBudget) {
        instructions = kRuntimeInlineInstructionBudget + 1;
        break;
      }
    }
  }
  visiting.erase(&function);
  costs[&function] = instructions;
  return instructions;
}

static_assert(helper_resource::kBuildIdentity == runtime::kNativeBuildIdentity);

bool HasPortableBody(const llvm::Function& function) {
  return std::ranges::none_of(llvm::instructions(function), [](const auto& instruction) {
    const auto* call = llvm::dyn_cast<llvm::CallBase>(&instruction);
    if (call == nullptr) {
      return false;
    }
    const auto* target = call->getCalledFunction();
    return call->isInlineAsm() || (target != nullptr && target->isIntrinsic() &&
                                   llvm::Intrinsic::isTargetIntrinsic(target->getIntrinsicID()));
  });
}

void PrepareHelpers(llvm::Module& library, llvm::StringSet<>& definitions) {
  for (const auto& value : library.global_values()) {
    if (!value.isDeclaration()) {
      definitions.insert(value.getName());
    }
  }
  for (auto& function : library) {
    if (function.isDeclaration()) {
      continue;
    }
    function.addFnAttr(kRuntimeHelperAttribute);
    // Clang 的构建 CPU 属性也覆盖纯标量函数。没有目标专用操作的 IR 可由
    // AOT 的通用目标重新合法化；实际 ISA 操作继续保留自己的目标契约。
    if (HasPortableBody(function)) {
      function.removeFnAttr("target-cpu");
      function.removeFnAttr("target-features");
      function.removeFnAttr("tune-cpu");
    }
    if (!function.hasFnAttribute(llvm::Attribute::NoInline) &&
        !function.hasFnAttribute(llvm::Attribute::OptimizeNone)) {
      function.addFnAttr(llvm::Attribute::AlwaysInline);
    }
  }
}

}  // namespace

void BoundRuntimeHelperInlining(llvm::Module& module) {
  llvm::DenseMap<const llvm::Function*, std::size_t> costs;
  llvm::SmallPtrSet<const llvm::Function*, kInlineVisitedHelpers> visiting;
  for (auto& function : module) {
    if (function.isDeclaration() || function.hasFnAttribute(kRuntimeHelperAttribute)) {
      continue;
    }
    llvm::DominatorTree dominators(function);
    const llvm::LoopInfo loops(dominators);
    std::size_t inlined = 0;
    for (auto& instruction : llvm::instructions(function)) {
      auto* call = llvm::dyn_cast<llvm::CallBase>(&instruction);
      auto* callee = call == nullptr ? nullptr : call->getCalledFunction();
      if (callee == nullptr || !callee->hasFnAttribute(kRuntimeHelperAttribute) ||
          !callee->hasFnAttribute(llvm::Attribute::AlwaysInline) ||
          loops.getLoopFor(call->getParent()) != nullptr) {
        continue;
      }
      const auto instructions = ExpandedHelperInstructions(*callee, costs, visiting);
      // 顺序展开的批量构造共享运行时主体；循环中的热调用继续参与内联。
      if (instructions > kRuntimeInlineInstructionBudget - inlined) {
        call->addFnAttr(llvm::Attribute::NoInline);
      } else {
        inlined += instructions;
      }
    }
  }
}

std::expected<void, std::string> ImportRuntimeHelpers(llvm::Module& module) {
  const auto needed = std::ranges::any_of(helper_resource::kRoots, [&](const auto name) {
    const auto* function = module.getFunction(name);
    return function != nullptr && function->isDeclaration() && !function->use_empty();
  });
  if (!needed) {
    return {};
  }
  const llvm::StringRef bytes(helper_resource::kBitcode.data(), helper_resource::kBitcode.size());
  auto parsed = llvm::parseBitcodeFile(llvm::MemoryBufferRef(bytes, "vela.runtime.helpers"),
                                       module.getContext());
  if (!parsed) {
    return std::unexpected("cannot read runtime helper IR: " + llvm::toString(parsed.takeError()));
  }
  auto library = std::move(*parsed);
  const auto& source_target = library->getTargetTriple();
  const auto& target = module.getTargetTriple();
  if (library->getDataLayout() != module.getDataLayout() ||
      source_target.getArch() != target.getArch() || source_target.getOS() != target.getOS() ||
      source_target.getEnvironment() != target.getEnvironment()) {
    return std::unexpected("runtime helper IR does not match the native target ABI");
  }
  if (library->getGlobalVariable("llvm.global_ctors") != nullptr ||
      library->getGlobalVariable("llvm.global_dtors") != nullptr) {
    return std::unexpected("runtime helper IR must not introduce global initialization");
  }
  for (const auto name : helper_resource::kRoots) {
    const auto* implementation = library->getFunction(name);
    if (implementation == nullptr || implementation->isDeclaration()) {
      return std::unexpected("missing runtime helper implementation: " + std::string(name));
    }
    const auto* declaration = module.getFunction(name);
    if (declaration != nullptr &&
        (declaration->getFunctionType() != implementation->getFunctionType() ||
         declaration->getCallingConv() != implementation->getCallingConv())) {
      return std::unexpected("runtime helper signature mismatch: " + std::string(name));
    }
  }
  library->setTargetTriple(target);
  llvm::StringSet<> definitions;
  PrepareHelpers(*library, definitions);
  if (llvm::Linker::linkModules(module, std::move(library), llvm::Linker::LinkOnlyNeeded)) {
    return std::unexpected("cannot link runtime helper IR");
  }
  // 导入的实现只服务本模块；共享种子等外部声明仍由原运行时拥有。
  llvm::internalizeModule(module, [&](const llvm::GlobalValue& value) {
    return !definitions.contains(value.getName());
  });
  return {};
}

}  // namespace vela::compiler::native
