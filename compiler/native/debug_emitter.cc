#include "compiler/native/function_emitter.h"

#include <cstddef>
#include <cstdint>
#include <vector>

#include <llvm/IR/Constant.h>
#include <llvm/IR/Module.h>

#include "base/execution_status.h"
#include "base/reactivity.h"
#include "compiler/ir/ir.h"
#include "compiler/native/native_values.h"
#include "runtime/heap/field_storage.h"
#include "runtime/native/native_abi.h"

namespace vela::compiler::native {
namespace {

llvm::Value* ReadDebugCellField(Builder& builder,
                                llvm::Value* fields,
                                std::uint32_t count,
                                std::uint32_t index) {
  auto* bits = builder.CreateLoad(builder.getInt64Ty(),
                                  builder.CreateConstGEP1_64(builder.getInt64Ty(), fields, index));
  auto* kind = builder.CreateLoad(
      builder.getInt8Ty(),
      builder.CreateConstGEP1_64(builder.getInt8Ty(), fields,
                                 runtime::FieldStorage::KindOffset(count, index)));
  auto* aggregate = llvm::Constant::getNullValue(NativeRecordType(builder.getContext()));
  return builder.CreateInsertValue(builder.CreateInsertValue(aggregate, bits, 0), kind, 1);
}

}  // namespace

void FunctionEmitter::InitializeDebugValues() {
  if (debug_values_ == nullptr) {
    return;
  }
  builder_.CreateStore(
      debug_values_, ByteAddress(trace_frame_, offsetof(runtime::NativeTraceFrame, debug_values)));
  builder_.CreateStore(builder_.getInt64(source_.register_count),
                       ByteAddress(trace_frame_, offsetof(runtime::NativeTraceFrame, debug_count)));
}

void FunctionEmitter::StoreDebugValues() {
  if (debug_values_ == nullptr) {
    return;
  }
  debug_live_.assign(source_.register_count, 0);
  if (source_.native_symbol.empty()) {
    for (const auto reg : roots_.checkpoints.at(instruction_index_)) {
      debug_live_[reg] = 1;
    }
  } else {
    for (std::size_t index = 0; index < source_.parameter_count; ++index) {
      debug_live_[index] = 1;
    }
  }
  for (ir::RegisterId reg = 0; reg < source_.register_count; ++reg) {
    auto* slot = ByteAddress(debug_values_, reg * sizeof(runtime::NativeDebugValue));
    const bool available = debug_live_[reg] != 0;
    builder_.CreateStore(builder_.getInt8(available ? 1 : 0),
                         ByteAddress(slot, offsetof(runtime::NativeDebugValue, available)));
    if (available) {
      auto* value = Encode(reg);
      const auto& type = source_.value_types.at(reg);
      if (type.name == ir::kSignalCellName || type.name == ir::kComputedCellName) {
        auto* fields = LoadInlineObjectFields(builder_, Reference(reg));
        if (type.name == ir::kSignalCellName) {
          value = ReadDebugCellField(builder_, fields, 1, 0);
        } else {
          // 诊断只展示已成功缓存的逻辑结果，不求值计算体，也不暴露缓存和依赖记录。
          const auto count = kComputedStorageFieldCount;
          auto* status = ReadDebugCellField(
              builder_, fields, count, static_cast<std::uint32_t>(ComputedStorageField::Status));
          auto* ready = builder_.CreateAnd(
              builder_.CreateICmpEQ(
                  builder_.CreateExtractValue(status, 1),
                  builder_.getInt8(static_cast<std::uint8_t>(runtime::NativeValueKind::Integer))),
              builder_.CreateICmpEQ(
                  builder_.CreateExtractValue(status, 0),
                  builder_.getInt64(static_cast<std::uint64_t>(ExecutionStatus::Returned))));
          value = builder_.CreateSelect(
              ready,
              ReadDebugCellField(builder_, fields, count,
                                 static_cast<std::uint32_t>(ComputedStorageField::Value)),
              llvm::Constant::getNullValue(NativeRecordType(module_.getContext())));
          builder_.CreateStore(builder_.CreateZExt(ready, builder_.getInt8Ty()),
                               ByteAddress(slot, offsetof(runtime::NativeDebugValue, available)));
        }
      }
      builder_.CreateStore(value, ByteAddress(slot, offsetof(runtime::NativeDebugValue, value)));
    } else {
      builder_.CreateStore(llvm::Constant::getNullValue(NativeRecordType(module_.getContext())),
                           ByteAddress(slot, offsetof(runtime::NativeDebugValue, value)));
    }
  }
}

}  // namespace vela::compiler::native
