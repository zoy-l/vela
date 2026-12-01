#include "compiler/native/stack_emitter.h"

#include <array>
#include <cstddef>
#include <string>
#include <string_view>
#include <vector>

#include <llvm/ADT/SmallVector.h>
#include <llvm/IR/Attributes.h>
#include <llvm/IR/BasicBlock.h>
#include <llvm/IR/DerivedTypes.h>
#include <llvm/IR/Function.h>
#include <llvm/IR/GlobalValue.h>
#include <llvm/IR/Instructions.h>
#include <llvm/IR/Module.h>
#include <llvm/Transforms/Utils/Cloning.h>
#include <llvm/Transforms/Utils/ValueMapper.h>

#include "base/execution_status.h"
#include "compiler/native/native_values.h"
#include "runtime/native/host_callback.h"
#include "runtime/native/native_symbols.h"

namespace vela::compiler::native {

llvm::Function* CloneStackEntry(llvm::Function& body, std::string_view suffix) {
  auto& module = *body.getParent();
  constexpr std::array<std::string_view, 3> kParts{"", ".grow", ".grow.entry"};
  const auto name = body.getName().str();
  const auto selected = name + std::string(suffix);
  std::array<llvm::Function*, kParts.size()> originals{};
  std::array<llvm::Function*, kParts.size()> copies{};
  llvm::ValueToValueMapTy values;
  for (std::size_t index = 0; index < kParts.size(); ++index) {
    auto* original = module.getFunction(name + std::string(kParts[index]));
    originals[index] = original;
    if (original == nullptr) {
      continue;
    }
    auto* copy =
        llvm::Function::Create(original->getFunctionType(), llvm::GlobalValue::InternalLinkage,
                               selected + std::string(kParts[index]), module);
    copy->copyAttributesFrom(original);
    copies[index] = copy;
    values[original] = copy;
  }
  for (std::size_t index = 0; index < originals.size(); ++index) {
    auto* original = originals[index];
    if (original == nullptr) {
      continue;
    }
    auto* copy = copies[index];
    for (auto& argument : original->args()) {
      values[&argument] = copy->getArg(argument.getArgNo());
    }
    llvm::SmallVector<llvm::ReturnInst*> returns;
    llvm::CloneFunctionInto(copy, original, values, llvm::CloneFunctionChangeType::LocalChangesOnly,
                            returns);
  }
  return copies.front();
}

void EmitStackGrowth(llvm::Module& module,
                     llvm::Function& body,
                     Builder& builder,
                     NativeStackContext owner) {
  auto& context = module.getContext();
  auto* signature = body.getFunctionType();
  auto* bridge = llvm::Function::Create(signature, llvm::GlobalValue::InternalLinkage,
                                        body.getName() + ".grow", module);
  bridge->setCallingConv(body.getCallingConv());
  bridge->setAttributes(body.getAttributes().removeFnAttributes(context));
  bridge->addFnAttr(llvm::Attribute::NoInline);
  bridge->addFnAttr(llvm::Attribute::Cold);
  std::vector<llvm::Type*> fields(signature->param_begin(), signature->param_end());
  fields.push_back(signature->getReturnType());
  auto* storage_type = llvm::StructType::get(context, fields);
  auto* pointer = builder.getPtrTy();
  const bool callback = owner == NativeStackContext::Callback;
  const std::vector<llvm::Type*> thunk_parameters =
      callback ? std::vector<llvm::Type*>{pointer} : std::vector<llvm::Type*>{pointer, pointer};
  auto* thunk_type = llvm::FunctionType::get(builder.getInt8Ty(), thunk_parameters, false);
  auto* thunk = llvm::Function::Create(thunk_type, llvm::GlobalValue::InternalLinkage,
                                       body.getName() + ".grow.entry", module);
  thunk->addFnAttr(llvm::Attribute::NoInline);
  Builder invoke(llvm::BasicBlock::Create(context, "entry", thunk));
  std::vector<llvm::Value*> forwarded;
  for (unsigned index = 0; index < signature->getNumParams(); ++index) {
    if (!callback && index == 0) {
      forwarded.push_back(thunk->getArg(1));
      continue;
    }
    auto* address = invoke.CreateStructGEP(storage_type, thunk->getArg(0), index);
    forwarded.push_back(invoke.CreateLoad(signature->getParamType(index), address));
  }
  auto* called = invoke.CreateCall(&body, forwarded);
  called->setCallingConv(body.getCallingConv());
  // 冷桥不展开原函数体，避免 AlwaysInline 的小函数把增长分支复制进每个桥。
  called->addFnAttr(llvm::Attribute::NoInline);
  invoke.CreateStore(
      called, invoke.CreateStructGEP(storage_type, thunk->getArg(0), signature->getNumParams()));
  invoke.CreateRet(Status(invoke, ExecutionStatus::Returned));

  Builder grow(llvm::BasicBlock::Create(context, "entry", bridge));
  auto* storage = grow.CreateAlloca(storage_type);
  for (auto& argument : bridge->args()) {
    grow.CreateStore(&argument, grow.CreateStructGEP(storage_type, storage, argument.getArgNo()));
  }
  auto symbol = runtime::kNativeGrowStackSymbol;
  if (callback) {
    symbol = runtime::kNativeGrowCallbackStackSymbol;
  } else if (owner == NativeStackContext::Host) {
    symbol = runtime::kNativeGrowHostStackSymbol;
  }
  auto entry = module.getOrInsertFunction(symbol, grow.getInt8Ty(), pointer, pointer, pointer);
  auto* status = grow.CreateCall(entry, {bridge->getArg(callback ? 1 : 0), thunk, storage});
  auto* returned = llvm::BasicBlock::Create(context, "returned", bridge);
  auto* failed = llvm::BasicBlock::Create(context, "failed", bridge);
  grow.CreateCondBr(grow.CreateICmpEQ(status, Status(grow, ExecutionStatus::Returned)), returned,
                    failed);
  grow.SetInsertPoint(returned);
  grow.CreateRet(
      grow.CreateLoad(signature->getReturnType(),
                      grow.CreateStructGEP(storage_type, storage, signature->getNumParams())));
  grow.SetInsertPoint(failed);
  if (callback) {
    auto* wide = grow.CreateZExt(status, grow.getInt128Ty());
    wide = grow.CreateShl(wide, runtime::kIntegerCallbackResultBits);
    grow.CreateRet(grow.CreateBitCast(wide, signature->getReturnType()));
  } else {
    grow.CreateRet(status);
  }
  // 参数包只占用冷桥的物理帧；普通入口不为扩栈增加逐调用的暂存区。
  std::vector<llvm::Value*> arguments;
  for (auto& argument : body.args()) {
    arguments.push_back(&argument);
  }
  auto* result = builder.CreateCall(bridge, arguments);
  result->setCallingConv(body.getCallingConv());
  result->setTailCallKind(llvm::CallInst::TCK_MustTail);
  builder.CreateRet(result);
}

}  // namespace vela::compiler::native
