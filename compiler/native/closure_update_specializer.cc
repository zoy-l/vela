#include "compiler/native/closure_update_specializer.h"

#include <cstdint>
#include <expected>
#include <string>
#include <utility>
#include <vector>

#include <absl/container/flat_hash_map.h>

#include <llvm/ADT/StringRef.h>
#include <llvm/IR/Constants.h>
#include <llvm/IR/Function.h>
#include <llvm/IR/IRBuilder.h>
#include <llvm/IR/InstIterator.h>
#include <llvm/IR/Instructions.h>
#include <llvm/IR/Metadata.h>
#include <llvm/IR/Module.h>
#include <llvm/Support/Casting.h>

#include "base/builtin.h"
#include "compiler/native/stack_emitter.h"
#include "runtime/native/native_symbols.h"

namespace vela::compiler::native {
namespace {

std::expected<llvm::Function*, std::string> Specialize(llvm::Function& wrapper,
                                                       llvm::Function& callback) {
  auto& module = *wrapper.getParent();
  auto* body = CloneStackEntry(wrapper, ".update." + callback.getName().str());
  llvm::CallInst* update = nullptr;
  for (auto& instruction : llvm::instructions(*body)) {
    auto* call = llvm::dyn_cast<llvm::CallInst>(&instruction);
    if (call == nullptr || call->getCalledFunction() == nullptr ||
        call->getCalledFunction()->getName() != llvm::StringRef(runtime::kNativeBuiltinSymbol)) {
      continue;
    }
    const auto* operation = llvm::dyn_cast<llvm::ConstantInt>(call->getArgOperand(1));
    if (operation != nullptr &&
        operation->getZExtValue() == static_cast<std::uint32_t>(Builtin::ReactiveUpdate)) {
      update = call;
      break;
    }
  }
  if (update == nullptr || body->arg_size() != 3) {
    return std::unexpected("invalid Reactive.update wrapper specialization: " +
                           wrapper.getName().str());
  }
  llvm::IRBuilder<> builder(update);
  auto entry = module.getOrInsertFunction(runtime::kNativeUpdateClosureSymbol, builder.getInt8Ty(),
                                          builder.getPtrTy(), builder.getPtrTy(),
                                          builder.getPtrTy(), builder.getPtrTy());
  auto* direct = builder.CreateCall(
      entry, {body->getArg(0), body->getArg(1), &callback, update->getArgOperand(3)});
  update->replaceAllUsesWith(direct);
  update->eraseFromParent();
  return body;
}

}  // namespace

std::expected<void, std::string> SpecializeClosureUpdates(llvm::Module& module) {
  std::vector<std::pair<llvm::CallInst*, llvm::Function*>> calls;
  for (auto& function : module) {
    for (auto& instruction : llvm::instructions(function)) {
      auto* call = llvm::dyn_cast<llvm::CallInst>(&instruction);
      const auto* metadata =
          call == nullptr ? nullptr : call->getMetadata(kClosureUpdateTargetMetadata);
      if (metadata == nullptr) {
        continue;
      }
      const auto* value = llvm::cast<llvm::ValueAsMetadata>(metadata->getOperand(0));
      calls.emplace_back(call, llvm::cast<llvm::Function>(value->getValue()));
    }
  }
  absl::flat_hash_map<std::pair<llvm::Function*, llvm::Function*>, llvm::Function*> bodies;
  for (const auto& [call, callback] : calls) {
    const auto key = std::pair(call->getCalledFunction(), callback);
    auto found = bodies.find(key);
    if (found == bodies.end()) {
      const auto generated = Specialize(*key.first, *callback);
      if (!generated) {
        return std::unexpected(generated.error());
      }
      found = bodies.emplace(key, *generated).first;
    }
    call->setCalledFunction(found->second);
    call->setMetadata(kClosureUpdateTargetMetadata, nullptr);
  }
  return {};
}

}  // namespace vela::compiler::native
