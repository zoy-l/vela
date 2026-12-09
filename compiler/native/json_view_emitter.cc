#include "compiler/native/function_emitter.h"

#include <algorithm>
#include <cassert>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <span>
#include <utility>
#include <vector>

#include <llvm/IR/BasicBlock.h>
#include <llvm/IR/Constants.h>
#include <llvm/IR/DerivedTypes.h>
#include <llvm/IR/GlobalValue.h>
#include <llvm/IR/GlobalVariable.h>
#include <llvm/IR/Module.h>
#include <llvm/Support/Casting.h>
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
#include "runtime/native/native_image.h"
#include "runtime/native/native_json_result.h"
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

std::vector<llvm::Constant*> EmitJSONConstructorTable(llvm::Module& module,
                                                      const ir::Program& program,
                                                      const runtime::NativeImage& image,
                                                      std::span<const GeneratedFunction> generated) {
  const auto& plans = program.json_decode_plans;
  if (plans.empty()) {
    return {};
  }
  std::vector<std::uint32_t> roots;
  for (std::size_t index = 0; index < program.functions.size(); ++index) {
    if (generated[index].body == nullptr) {
      continue;
    }
    for (const auto& instruction : program.functions[index].instructions) {
      if (ir::IsBuiltinCall(instruction, Builtin::JsonPrivateSafeParse)) {
        roots.push_back(static_cast<std::uint32_t>(instruction.immediate));
      }
    }
  }
  std::ranges::sort(roots);
  const auto repeated = std::ranges::unique(roots);
  roots.erase(repeated.begin(), repeated.end());
  auto* pointer = llvm::PointerType::getUnqual(module.getContext());
  auto* absent = llvm::ConstantPointerNull::get(pointer);
  std::vector<llvm::Constant*> by_root(plans.size(), absent);
  std::vector<llvm::Constant*> constructors(plans.size(), absent);
  llvm::GlobalVariable* table = nullptr;
  const auto descriptions = image.json_decode_plans.values();
  for (const auto root : roots) {
    bool needs_table = false;
    for (const auto index : ir::JSONDecodeClosure(program, root)) {
      if (descriptions[index].scalar_parameters == 0) {
        continue;
      }
      if (constructors[index] == absent) {
        const auto& plan = plans[index];
        constructors[index] =
            EmitValidatedJSONConstructor(module, program, plan, generated[plan.constructor]);
      }
      if (table == nullptr) {
        auto* type = llvm::ArrayType::get(pointer, plans.size());
        table =
            std::make_unique<llvm::GlobalVariable>(
                module, type, true, llvm::GlobalValue::PrivateLinkage, nullptr, "json.constructors")
                .release();
        table->setUnnamedAddr(llvm::GlobalValue::UnnamedAddr::Global);
      }
      needs_table = true;
    }
    if (needs_table) {
      by_root[root] = table;
    }
  }
  if (table != nullptr) {
    // 根仍按自身的计划闭包决定是否传表，避免给无标量构造器的解析分配参数暂存区。
    auto* type = llvm::cast<llvm::ArrayType>(table->getValueType());
    table->setInitializer(llvm::ConstantArray::get(type, constructors));
  }
  return by_root;
}

std::size_t FunctionEmitter::PlanJsonViewStorage() {
  constexpr auto alignment = runtime::kNativeFrameAlignment;
  if (std::ranges::any_of(source_.instructions, [](const auto& instruction) {
        return ir::IsBuiltinCall(instruction, Builtin::JsonPrivateParse);
      })) {
    json_view_bytes_ = ((sizeof(NativeJsonView) + alignment - 1) / alignment) * alignment;
  }
  if (std::ranges::any_of(source_.instructions, [](const auto& instruction) {
        return ir::IsBuiltinCall(instruction, Builtin::JsonPrivateSafeParse);
      })) {
    json_result_bytes_ =
        ((runtime::kNativeJSONResultStorageSize + alignment - 1) / alignment) * alignment;
  }
  return json_view_bytes_ + json_result_bytes_;
}

void FunctionEmitter::InitializeJsonView() {
  if (json_result_bytes_ != 0) {
    json_result_ = AllocateAuxiliary(json_result_bytes_);
    builder_.CreateStore(
        builder_.getFalse(),
        ByteAddress(json_result_, offsetof(runtime::NativeJSONResultHeader, active)));
    Builder cleanup(&*cleanup_->getFirstNonPHIIt());
    const auto release = module_.getOrInsertFunction(runtime::kNativeJSONResultReleaseSymbol,
                                                     cleanup.getVoidTy(), cleanup.getPtrTy());
    cleanup.CreateCall(release, {json_result_});
  }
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

void FunctionEmitter::EmitPrivateJSONResult(const ir::Instruction& instruction) {
  const auto builtin = static_cast<Builtin>(instruction.index);
  auto* pointer = builder_.getPtrTy();
  if (builtin == Builtin::JsonPrivateSafeParse) {
    CheckInlinedCallDepth();
    const auto plan = static_cast<std::uint32_t>(instruction.immediate);
    // 私有解析只属于建表后的 Closed 发射路径；按函数 baseline 编译不接收此指令。
    assert(plan < json_constructors_.size());
    auto* constructors = json_constructors_[plan];
    const auto parse = module_.getOrInsertFunction(runtime::kNativeJSONResultParseSymbol,
                                                   builder_.getInt8Ty(), pointer, pointer, pointer,
                                                   builder_.getInt32Ty(), pointer, pointer);
    CheckStatus(builder_.CreateCall(parse, {
                                               body_->getArg(0),
                                               image_,
                                               Reference(instruction.lhs),
                                               builder_.getInt32(plan),
                                               constructors,
                                               json_result_,
                                           }));
    Store(instruction.dst, builder_.CreatePtrToInt(json_result_, builder_.getInt64Ty()),
          {.kind = Kind::Int, .name = frontend::kIntTypeName});
    return;
  }
  auto* result = builder_.CreateIntToPtr(Payload(instruction.lhs), pointer);
  if (builtin == Builtin::JsonPrivateResultRead) {
    const auto operation = static_cast<JsonResultRead>(instruction.immediate);
    auto* success = builder_.CreateLoad(
        builder_.getInt1Ty(),
        ByteAddress(result, offsetof(runtime::NativeJSONResultHeader, success)));
    if (operation == JsonResultRead::Success) {
      Store(instruction.dst, success, {.kind = Kind::Bool, .name = frontend::kBoolTypeName});
      return;
    }
    auto* valid = operation == JsonResultRead::Value ? success : builder_.CreateNot(success);
    auto* ready = llvm::BasicBlock::Create(module_.getContext(), "json.result.ready", body_);
    auto* wrong = llvm::BasicBlock::Create(module_.getContext(), "json.result.wrong.arm", body_);
    builder_.CreateCondBr(valid, ready, wrong);
    builder_.SetInsertPoint(wrong);
    const auto fail =
        module_.getOrInsertFunction(runtime::kNativeJSONResultWrongArmSymbol, builder_.getInt8Ty(),
                                    pointer, builder_.getInt32Ty());
    CheckStatus(builder_.CreateCall(
        fail, {
                  body_->getArg(0),
                  builder_.getInt32(static_cast<std::uint32_t>(instruction.immediate)),
              }));
    builder_.CreateBr(ready);
    builder_.SetInsertPoint(ready);
    if (operation == JsonResultRead::Error) {
      Store(instruction.dst, builder_.CreatePtrToInt(result, builder_.getInt64Ty()),
            {.kind = Kind::Int, .name = frontend::kIntTypeName});
    } else {
      UnpackFrom(instruction.dst,
                 ByteAddress(result, offsetof(runtime::NativeJSONResultHeader, value)));
    }
    return;
  }
  const auto compare =
      module_.getOrInsertFunction(runtime::kNativeJSONResultCompareSymbol, builder_.getInt8Ty(),
                                  pointer, builder_.getInt32Ty(), pointer);
  const auto comparison = static_cast<std::uint64_t>(instruction.immediate);
  auto* equal = builder_.CreateICmpNE(
      builder_.CreateCall(compare,
                          {
                              result,
                              builder_.getInt32(static_cast<std::uint32_t>(comparison >> 1U)),
                              Pack(Encode(instruction.rhs), 0),
                          }),
      builder_.getInt8(0));
  Store(instruction.dst, (comparison & 1U) != 0 ? builder_.CreateNot(equal) : equal,
        {.kind = Kind::Bool, .name = frontend::kBoolTypeName});
}

void FunctionEmitter::EmitJsonViewParse(const ir::Instruction& instruction) {
  CheckInlinedCallDepth();
  auto* pointer = builder_.getPtrTy();
  const auto parse =
      module_.getOrInsertFunction(runtime::kNativeJsonParseSymbol, builder_.getInt8Ty(), pointer,
                                  pointer, pointer, builder_.getInt8Ty());
  CheckStatus(builder_.CreateCall(
      parse, {
                 body_->getArg(0),
                 Reference(instruction.lhs),
                 json_view_,
                 builder_.getInt8(static_cast<std::uint8_t>(instruction.immediate != 0)),
             }));
  auto* root =
      builder_.CreateLoad(pointer, ByteAddress(json_view_, offsetof(NativeJsonView, root)));
  Store(instruction.dst, builder_.CreatePtrToInt(root, builder_.getInt64Ty()),
        {.kind = Kind::Int, .name = frontend::kIntTypeName});
}

llvm::Value* FunctionEmitter::EmitJsonScalarEqual(JsonNode value, ir::RegisterId other) {
  const auto [node, tag] = value;
  const auto& type = source_.value_types[other];
  const auto kind = JsonComparableScalar(type.kind, type.nullable);
  auto* missing = HasTag(builder_, tag, YYJSON_TYPE_NULL);
  if (kind == JsonScalarKind::Null) {
    return missing;
  }
  auto* expected = Payload(other);
  llvm::Value* matches = nullptr;
  llvm::Value* equal = nullptr;
  if (kind == JsonScalarKind::Bool) {
    matches = HasTag(builder_, tag, YYJSON_TYPE_BOOL);
    auto* actual = HasTag(builder_, tag, YYJSON_TYPE_BOOL | YYJSON_SUBTYPE_TRUE, YYJSON_TAG_MASK);
    equal = builder_.CreateICmpEQ(actual, expected);
  } else {
    auto* bits =
        builder_.CreateLoad(builder_.getInt64Ty(), ByteAddress(node, offsetof(yyjson_val, uni)));
    switch (kind) {
      case JsonScalarKind::Int:
        matches = HasTag(builder_, tag, YYJSON_TYPE_NUM, kNumericMask);
        equal = builder_.CreateICmpEQ(bits, expected);
        break;
      case JsonScalarKind::Double: {
        matches = HasTag(builder_, tag, YYJSON_TYPE_NUM | YYJSON_SUBTYPE_REAL, YYJSON_TAG_MASK);
        auto* actual = builder_.CreateBitCast(bits, builder_.getDoubleTy());
        equal = builder_.CreateFCmpOEQ(actual, expected);
        break;
      }
      default:
        std::unreachable();
    }
  }
  Check(builder_.CreateOr(matches, missing), ExecutionStatus::TypeError);
  return builder_.CreateAnd(matches, equal);
}

llvm::Value* FunctionEmitter::EmitJsonIndex(const ir::Instruction& instruction, JsonNode value) {
  const auto [node, tag] = value;
  const auto operation = static_cast<JsonReadOperation>(instruction.immediate);
  const auto operand = instruction.rhs;
  auto* index = operation == JsonReadOperation::InlineIndex
                    ? static_cast<llvm::Value*>(builder_.getInt64(operand))
                    : Payload(operand);
  auto* length = builder_.CreateLShr(tag, YYJSON_TAG_BIT);
  Check(builder_.CreateICmpULT(index, length), ExecutionStatus::IndexOutOfBounds);
  auto* pointer = builder_.getPtrTy();
  if (operation == JsonReadOperation::RootIndex) {
    auto* elements =
        builder_.CreateLoad(pointer, ByteAddress(json_view_, offsetof(NativeJsonView, elements)));
    return builder_.CreateLoad(pointer, builder_.CreateInBoundsGEP(pointer, elements, index));
  }
  if (operation == JsonReadOperation::InlineIndex) {
    // 非平坦数组的元素用相邻节点的子树大小前进。
    auto* element = ByteAddress(node, sizeof(yyjson_val));
    auto* word = builder_.getInt64Ty();
    for (std::uint32_t position = 0; position < operand; ++position) {
      auto* element_tag =
          builder_.CreateLoad(word, ByteAddress(element, offsetof(yyjson_val, tag)));
      auto* container = builder_.CreateOr(HasTag(builder_, element_tag, YYJSON_TYPE_ARR),
                                          HasTag(builder_, element_tag, YYJSON_TYPE_OBJ));
      auto* skip = builder_.CreateLoad(word, ByteAddress(element, offsetof(yyjson_val, uni)));
      auto* step = builder_.CreateSelect(container, skip, builder_.getInt64(sizeof(yyjson_val)));
      element = builder_.CreateInBoundsGEP(builder_.getInt8Ty(), element, step);
    }
    return element;
  }
  const auto get = module_.getOrInsertFunction(runtime::kNativeJsonIndexSymbol, pointer, pointer,
                                               builder_.getInt64Ty());
  return builder_.CreateCall(get, {node, index});
}

void FunctionEmitter::EmitJsonViewRead(const ir::Instruction& instruction) {
  const auto operation = static_cast<JsonReadOperation>(instruction.immediate);
  const auto other = instruction.rhs;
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
    case JsonReadOperation::Index:
    case JsonReadOperation::InlineIndex:
      result =
          builder_.CreatePtrToInt(EmitJsonIndex(instruction, {.address = node, .tag = tag}), word);
      break;
    case JsonReadOperation::Field: {
      CheckInlinedCallDepth();
      const auto get =
          module_.getOrInsertFunction(runtime::kNativeJsonFieldSymbol, pointer, pointer, pointer);
      result = builder_.CreatePtrToInt(builder_.CreateCall(get, {node, Reference(other)}), word);
      break;
    }
    case JsonReadOperation::CodePointLength: {
      const auto length = module_.getOrInsertFunction(runtime::kNativeJsonStringLengthSymbol, word,
                                                      pointer, pointer);
      result = builder_.CreateCall(length, {json_view_, node});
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
      result = EmitJsonScalarEqual({.address = node, .tag = tag}, other);
      if (operation == JsonReadOperation::ScalarNotEqual) {
        result = builder_.CreateNot(result);
      }
      kind = Kind::Bool;
      break;
  }
  Store(instruction.dst, result,
        {
            .kind = kind,
            .name = kind == Kind::Bool ? frontend::kBoolTypeName : frontend::kIntTypeName,
        });
}

}  // namespace vela::compiler::native
