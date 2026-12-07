#include "base/reactivity.h"
#include "compiler/ir/lowerer.h"

#include <cstddef>
#include "base/builtin.h"
#include "base/byte_access.h"
#include "base/regexp.h"
#include "compiler/frontend/builtins/builtins.h"
#include "compiler/frontend/typing/semantic_model.h"
#include "compiler/frontend/typing/type_name.h"
#include "compiler/frontend/typing/type_names.h"
#include "compiler/ir/ir.h"

namespace vela::ir {

void Lowerer::ResolveCallValueTypes() {
  for (const auto& call : call_value_types_) {
    current_function_ = &program_.functions.at(call.function);
    RecordValueType(call.result, program_.functions.at(call.target).return_type);
  }
  current_function_ = nullptr;
}

void Lowerer::RecordBuiltinValueType(const Instruction& instruction) {
  using Kind = frontend::TypeDescriptor::Kind;
  const auto& types = current_function_->value_types;
  // 具有已检查签名的调用已声明结果类型，指令推导只负责未声明的结果。
  if (instruction.dst < types.size() && types[instruction.dst].kind != Kind::Invalid) {
    return;
  }
  const auto builtin = static_cast<Builtin>(instruction.index);
  if (IsReactiveListBuiltin(builtin)) {
    const auto receiver = current_function_->value_types.at(instruction.lhs);
    const auto& element = model_.array_elements.at(frontend::NonNullableTypeName(receiver));
    switch (builtin) {
      case Builtin::ReactiveListLength:
      case Builtin::ReactiveListCapacity:
      case Builtin::ReactiveListPush:
      case Builtin::ReactiveListPushMany:
      case Builtin::ReactiveListUnshift:
      case Builtin::ReactiveListMutation:
        RecordValueType(instruction.dst, {.kind = Kind::Int, .name = frontend::kIntTypeName});
        break;
      case Builtin::ReactiveListGet:
        RecordValueType(instruction.dst, element);
        break;
      case Builtin::ReactiveListPop:
      case Builtin::ReactiveListShift:
        RecordValueType(instruction.dst, frontend::MakeNullableType(element));
        break;
      case Builtin::ReactiveListSlice:
      case Builtin::ReactiveListSplice:
      case Builtin::ReactiveListToArray:
        RecordValueType(instruction.dst, frontend::MakeArrayType(element));
        break;
      case Builtin::ReactiveListFill:
      case Builtin::ReactiveListReverse:
      case Builtin::ReactiveListClone:
      case Builtin::ReactiveListSortDefault:
      case Builtin::ReactiveListCommitReorder:
        RecordValueType(instruction.dst, receiver);
        break;
      default:
        RecordValueType(instruction.dst, {.kind = Kind::Void, .name = frontend::kVoidTypeName});
        break;
    }
    return;
  }
  if (builtin <= Builtin::CollectionSize || builtin == Builtin::ArrayCapacity ||
      builtin == Builtin::StringToLowerCase || builtin == Builtin::StringToUpperCase ||
      IsByteBuiltin(builtin) || IsRegExpBuiltin(builtin)) {
    RecordValueType(instruction.dst, frontend::BuiltinSignature(builtin).return_type);
  } else if (builtin == Builtin::ArrayTrySumInt) {
    RecordValueType(instruction.dst, frontend::MakeNullableType(
                                         {.kind = Kind::Int, .name = frontend::kIntTypeName}));
  } else if (builtin == Builtin::ArrayFindInt || builtin == Builtin::ArrayFilterIntLess ||
             builtin == Builtin::ArrayMutation || builtin == Builtin::ArrayPush ||
             builtin == Builtin::ArrayPushMany || builtin == Builtin::ArrayUnshift) {
    RecordValueType(instruction.dst, {.kind = Kind::Int, .name = frontend::kIntTypeName});
  } else if (builtin == Builtin::ArrayCheckMutation || builtin == Builtin::ArrayReserve ||
             builtin == Builtin::ArrayClear || builtin == Builtin::ReactiveWriteField ||
             builtin == Builtin::ReactiveInitializeField || builtin == Builtin::ReactiveDispose) {
    RecordValueType(instruction.dst, {.kind = Kind::Void, .name = frontend::kVoidTypeName});
  } else if (builtin == Builtin::ArrayIncludes || builtin == Builtin::ArrayIntegerDifferencesFit ||
             builtin == Builtin::ArrayPredicateCanInline) {
    RecordValueType(instruction.dst, {.kind = Kind::Bool, .name = frontend::kBoolTypeName});
  } else if (builtin == Builtin::CollectionKeys || builtin == Builtin::CollectionValues) {
    // 投影填充调用窗口中的目标数组，并返回同一个数组。
    const auto type = current_function_->value_types.at(instruction.lhs + 1);
    RecordValueType(instruction.dst, type);
  } else if (builtin != Builtin::ReactiveReadField && builtin != Builtin::ReactiveReadComputed &&
             builtin != Builtin::ReactiveReadComputedField &&
             builtin != Builtin::ReactiveReadStorageField &&
             !HasReactiveHandleLayoutArgument(builtin) && builtin >= Builtin::DynamicBinary &&
             builtin < Builtin::Count) {
    RecordValueType(instruction.dst, {.kind = Kind::Dynamic, .name = frontend::kDynamicTypeName});
  }
}

void Lowerer::RecordInstructionValueType(const Instruction& instruction) {
  using Kind = frontend::TypeDescriptor::Kind;
  switch (instruction.opcode) {
    case Opcode::Call:
      // 前向调用的 IR 函数体尚未生成，按目标身份延迟补充返回值类型。
      call_value_types_.push_back({
          .function = function_ids_.at(current_function_->name),
          .result = instruction.dst,
          .target = instruction.index,
      });
      break;
    case Opcode::Return:
      if (!current_function_->is_async) {
        RecordValueType(instruction.dst, current_function_->return_type);
      }
      break;
    case Opcode::LoadInt:
    case Opcode::AddInt:
    case Opcode::SubInt:
    case Opcode::MulInt:
    case Opcode::DivInt:
    case Opcode::ModInt:
    case Opcode::NegInt:
    case Opcode::BitNotInt:
    case Opcode::BitAndInt:
    case Opcode::BitOrInt:
    case Opcode::BitXorInt:
    case Opcode::ShiftLeftInt:
    case Opcode::ShiftRightInt:
    case Opcode::ShiftUnsignedRightInt:
      RecordValueType(instruction.dst, {.kind = Kind::Int, .name = frontend::kIntTypeName});
      break;
    case Opcode::LoadDouble:
    case Opcode::AddDouble:
    case Opcode::SubDouble:
    case Opcode::MulDouble:
    case Opcode::DivDouble:
    case Opcode::NegDouble:
      RecordValueType(instruction.dst, {.kind = Kind::Double, .name = frontend::kDoubleTypeName});
      break;
    case Opcode::LoadBool:
    case Opcode::NotBool:
    case Opcode::EqualInt:
    case Opcode::NotEqualInt:
    case Opcode::LessInt:
    case Opcode::LessEqualInt:
    case Opcode::GreaterInt:
    case Opcode::GreaterEqualInt:
    case Opcode::EqualDouble:
    case Opcode::NotEqualDouble:
    case Opcode::LessDouble:
    case Opcode::LessEqualDouble:
    case Opcode::GreaterDouble:
    case Opcode::GreaterEqualDouble:
    case Opcode::EqualBool:
    case Opcode::NotEqualBool:
    case Opcode::EqualString:
    case Opcode::NotEqualString:
    case Opcode::EqualValue:
    case Opcode::NotEqualValue:
    case Opcode::IsType:
      RecordValueType(instruction.dst, {.kind = Kind::Bool, .name = frontend::kBoolTypeName});
      break;
    case Opcode::LoadString:
    case Opcode::StringConcat:
    case Opcode::StringInterpolate:
      RecordValueType(instruction.dst, {.kind = Kind::String, .name = frontend::kStringTypeName});
      break;
    case Opcode::LoadNull:
      RecordValueType(instruction.dst, {.kind = Kind::Null, .name = frontend::kNullTypeName});
      break;
    case Opcode::NewInstance: {
      const auto& owner = program_.classes.at(instruction.index);
      RecordValueType(instruction.dst, {
                                           .kind = Kind::Class,
                                           .name = frontend::InternTypeName(owner.name),
                                           .value_layout = owner.value_layout,
                                       });
      break;
    }
    case Opcode::NewArray:
    case Opcode::NewDynamicArray:
    case Opcode::NewReservedArray:
    case Opcode::NewMapResultArray:
      RecordValueType(instruction.dst, program_.array_types.at(instruction.index));
      break;
    case Opcode::NewCollection:
      RecordValueType(instruction.dst, program_.collection_types.at(instruction.index));
      break;
    case Opcode::CheckedCast:
      if (const auto& type = program_.runtime_types.at(instruction.index);
          type.kind == Kind::Enum) {
        // enum 的受查转换先产生盒装对象；序号由独立 GetField 定义。
        RecordValueType(instruction.dst,
                        {.kind = Kind::Dynamic, .name = frontend::kDynamicTypeName});
      } else {
        RecordValueType(instruction.dst, type);
      }
      break;
    case Opcode::Catch:
    case Opcode::ExceptionValue:
      RecordValueType(instruction.dst, {.kind = Kind::Dynamic, .name = frontend::kDynamicTypeName});
      break;
    case Opcode::BuiltinCall:
      RecordBuiltinValueType(instruction);
      break;
    case Opcode::Move: {
      const auto& types = current_function_->value_types;
      if (instruction.lhs < types.size()) {
        const auto type = types.at(instruction.lhs);
        RecordValueType(instruction.dst, type);
      }
      break;
    }
    default:
      break;
  }
}

void Lowerer::RecordValueType(RegisterId reg,
                              const frontend::TypeDescriptor& type,
                              ValueTypeRecording recording) {
  auto& types = current_function_->value_types;
  if (types.size() <= reg) {
    types.resize(static_cast<std::size_t>(reg) + 1);
  }
  auto& recorded = types.at(reg);
  using Kind = frontend::TypeDescriptor::Kind;
  if (recording == ValueTypeRecording::Declare || recorded.kind == Kind::Invalid ||
      recorded.kind == Kind::Null) {
    recorded = type;
  }
}

}  // namespace vela::ir
