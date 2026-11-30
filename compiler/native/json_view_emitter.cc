#include "compiler/native/function_emitter.h"

#include <algorithm>
#include <cstddef>
#include <cstdint>

#include <llvm/IR/BasicBlock.h>
#include <llvm/IR/Constants.h>
#include <llvm/IR/DerivedTypes.h>
#include <llvm/IR/Module.h>
#include <yyjson.h>

#include "base/builtin.h"
#include "base/execution_status.h"
#include "base/json_decode.h"
#include "compiler/frontend/typing/semantic_model.h"
#include "compiler/frontend/typing/type_names.h"
#include "compiler/ir/analysis.h"
#include "compiler/ir/ir.h"
#include "compiler/native/native_values.h"
#include "runtime/native/native_abi.h"
#include "runtime/native/native_json_view.h"

namespace vela::compiler::native {
namespace {

using Kind = frontend::TypeDescriptor::Kind;
using runtime::NativeJsonView;

llvm::Value* HasTag(Builder& builder,
                    llvm::Value* tag,
                    std::uint8_t type,
                    std::uint8_t mask = YYJSON_TYPE_MASK) {
  return builder.CreateICmpEQ(builder.CreateAnd(tag, mask), builder.getInt64(type));
}

constexpr std::uint8_t kNumericMask = YYJSON_TYPE_MASK | YYJSON_SUBTYPE_REAL;

}  // namespace

std::size_t FunctionEmitter::PlanJsonViewStorage() {
  if (std::ranges::any_of(source_.instructions, [](const auto& instruction) {
        return ir::IsBuiltinCall(instruction, Builtin::JsonPrivateParse);
      })) {
    constexpr auto alignment = runtime::kNativeFrameAlignment;
    json_view_bytes_ = ((sizeof(NativeJsonView) + alignment - 1) / alignment) * alignment;
  }
  return json_view_bytes_;
}

void FunctionEmitter::InitializeJsonView() {
  if (json_view_bytes_ == 0) {
    return;
  }
  json_view_ = AllocateAuxiliary(json_view_bytes_);
  builder_.CreateStore(llvm::ConstantPointerNull::get(builder_.getPtrTy()),
                       ByteAddress(json_view_, offsetof(NativeJsonView, owner)));
  Builder cleanup(&*cleanup_->getFirstNonPHIIt());
  const auto release =
      module_.getOrInsertFunction(runtime::kNativeJsonReleaseSymbol, cleanup.getVoidTy(),
                                  cleanup.getPtrTy(), cleanup.getPtrTy());
  cleanup.CreateCall(release, {body_->getArg(0), json_view_});
}

void FunctionEmitter::CheckInlinedJsonCallDepth() {
  // JSON 常规包装和动态 Map.get 均需要调用者在已占用一帧时仍能进入被调函数。
  auto* depth = builder_.CreateAdd(entry_depth_, builder_.getInt64(1));
  Check(HasStackBudget(depth), ExecutionStatus::StackOverflow);
}

void FunctionEmitter::EmitJsonViewParse(const ir::Instruction& instruction) {
  if (instruction.immediate != 0) {
    CheckInlinedJsonCallDepth();
  }
  auto* pointer = builder_.getPtrTy();
  const auto parse = module_.getOrInsertFunction(runtime::kNativeJsonParseSymbol,
                                                 builder_.getInt8Ty(), pointer, pointer, pointer);
  CheckStatus(
      builder_.CreateCall(parse, {body_->getArg(0), Reference(instruction.lhs), json_view_}));
  auto* root =
      builder_.CreateLoad(pointer, ByteAddress(json_view_, offsetof(NativeJsonView, root)));
  Store(instruction.dst, builder_.CreatePtrToInt(root, builder_.getInt64Ty()),
        {.kind = Kind::Int, .name = frontend::kIntTypeName});
}

llvm::Value* FunctionEmitter::EmitJsonScalarEqual(llvm::Value* node,
                                                  llvm::Value* tag,
                                                  ir::RegisterId other) {
  const auto kind = source_.value_types[other].kind;
  auto* missing = HasTag(builder_, tag, YYJSON_TYPE_NULL);
  if (kind == Kind::Null) {
    return missing;
  }
  auto* expected = Payload(other);
  llvm::Value* matches = nullptr;
  llvm::Value* equal = nullptr;
  if (kind == Kind::Bool) {
    matches = HasTag(builder_, tag, YYJSON_TYPE_BOOL);
    auto* actual = HasTag(builder_, tag, YYJSON_TYPE_BOOL | YYJSON_SUBTYPE_TRUE, YYJSON_TAG_MASK);
    equal = builder_.CreateICmpEQ(actual, expected);
  } else {
    auto* bits =
        builder_.CreateLoad(builder_.getInt64Ty(), ByteAddress(node, offsetof(yyjson_val, uni)));
    if (kind == Kind::Int) {
      matches = HasTag(builder_, tag, YYJSON_TYPE_NUM, kNumericMask);
      equal = builder_.CreateICmpEQ(bits, expected);
    } else {
      matches = HasTag(builder_, tag, YYJSON_TYPE_NUM | YYJSON_SUBTYPE_REAL, YYJSON_TAG_MASK);
      auto* actual = builder_.CreateBitCast(bits, builder_.getDoubleTy());
      equal = builder_.CreateFCmpOEQ(actual, expected);
    }
  }
  Check(builder_.CreateOr(matches, missing), ExecutionStatus::TypeError);
  return builder_.CreateAnd(matches, equal);
}

void FunctionEmitter::EmitJsonViewRead(const ir::Instruction& instruction) {
  const auto operation = static_cast<JsonReadOperation>(instruction.immediate);
  const auto other = instruction.lhs + 1;
  auto* pointer = builder_.getPtrTy();
  auto* word = builder_.getInt64Ty();
  auto* input = Payload(instruction.lhs);
  auto* node = builder_.CreateIntToPtr(input, pointer);
  auto* tag = builder_.CreateLoad(word, ByteAddress(node, offsetof(yyjson_val, tag)));
  llvm::Value* result = input;
  Kind kind = Kind::Int;
  switch (operation) {
    case JsonReadOperation::CastArray:
      Check(HasTag(builder_, tag, YYJSON_TYPE_ARR), ExecutionStatus::InvalidCast);
      break;
    case JsonReadOperation::CastString:
      Check(HasTag(builder_, tag, YYJSON_TYPE_STR), ExecutionStatus::InvalidCast);
      break;
    case JsonReadOperation::RequireObject:
      Check(HasTag(builder_, tag, YYJSON_TYPE_OBJ), ExecutionStatus::TypeError);
      break;
    case JsonReadOperation::CastInteger:
      Check(HasTag(builder_, tag, YYJSON_TYPE_NUM, kNumericMask), ExecutionStatus::InvalidCast);
      result = builder_.CreateLoad(word, ByteAddress(node, offsetof(yyjson_val, uni)));
      break;
    case JsonReadOperation::Length:
      result = builder_.CreateLShr(tag, YYJSON_TAG_BIT);
      break;
    case JsonReadOperation::RootIndex:
    case JsonReadOperation::Index: {
      auto* index = Payload(other);
      auto* length = builder_.CreateLShr(tag, YYJSON_TAG_BIT);
      Check(builder_.CreateICmpULT(index, length), ExecutionStatus::IndexOutOfBounds);
      llvm::Value* value = nullptr;
      if (operation == JsonReadOperation::RootIndex) {
        auto* elements = builder_.CreateLoad(
            pointer, ByteAddress(json_view_, offsetof(NativeJsonView, elements)));
        value = builder_.CreateLoad(pointer, builder_.CreateInBoundsGEP(pointer, elements, index));
      } else {
        const auto get =
            module_.getOrInsertFunction(runtime::kNativeJsonIndexSymbol, pointer, pointer, word);
        value = builder_.CreateCall(get, {node, index});
      }
      result = builder_.CreatePtrToInt(value, word);
      break;
    }
    case JsonReadOperation::Field: {
      CheckInlinedJsonCallDepth();
      const auto get =
          module_.getOrInsertFunction(runtime::kNativeJsonFieldSymbol, pointer, pointer, pointer);
      result = builder_.CreatePtrToInt(builder_.CreateCall(get, {node, Reference(other)}), word);
      break;
    }
    case JsonReadOperation::CodePointLength: {
      const auto length =
          module_.getOrInsertFunction(runtime::kNativeJsonStringLengthSymbol, word, pointer);
      result = builder_.CreateCall(length, {node});
      break;
    }
    case JsonReadOperation::StringEqual:
    case JsonReadOperation::StringNotEqual: {
      const auto compare = module_.getOrInsertFunction(runtime::kNativeJsonStringEqualSymbol,
                                                       builder_.getInt8Ty(), pointer, pointer);
      auto* equal = builder_.CreateCall(compare, {node, Reference(other)});
      result = builder_.CreateICmpNE(equal, builder_.getInt8(0));
      if (operation == JsonReadOperation::StringNotEqual) {
        result = builder_.CreateNot(result);
      }
      kind = Kind::Bool;
      break;
    }
    case JsonReadOperation::ScalarEqual:
    case JsonReadOperation::ScalarNotEqual:
      result = EmitJsonScalarEqual(node, tag, other);
      if (operation == JsonReadOperation::ScalarNotEqual) {
        result = builder_.CreateNot(result);
      }
      kind = Kind::Bool;
      break;
  }
  Store(instruction.dst, result,
        {.kind = kind,
         .name = kind == Kind::Bool ? frontend::kBoolTypeName : frontend::kIntTypeName});
}

}  // namespace vela::compiler::native
