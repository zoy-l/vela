#include "compiler/native/function_emitter.h"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <span>
#include <string_view>
#include <vector>

#include <llvm/IR/Attributes.h>
#include <llvm/IR/BasicBlock.h>
#include <llvm/IR/Constants.h>
#include <llvm/IR/DerivedTypes.h>
#include <llvm/IR/Function.h>
#include <llvm/IR/Instructions.h>
#include <llvm/IR/Type.h>
#include <llvm/Support/Casting.h>
#include <llvm/Support/ModRef.h>

#include "base/builtin.h"
#include "base/layout_description.h"
#include "base/native_program_mode.h"
#include "compiler/frontend/typing/semantic_model.h"
#include "compiler/frontend/typing/type_names.h"
#include "compiler/ir/analysis.h"
#include "compiler/ir/ir.h"
#include "compiler/native/compile_options.h"
#include "compiler/native/map_analysis.h"
#include "compiler/native/native_values.h"
#include "compiler/native/struct_values.h"
#include "runtime/native/native_abi.h"
#include "runtime/native/native_memory_layout.h"
#include "runtime/native/native_symbols.h"

namespace vela::compiler::native {
namespace {

struct CollectionKeySymbols final {
  std::string_view generic;
  std::string_view integer;
  std::string_view string;
};

constexpr CollectionKeySymbols TypedKeySymbols(Builtin builtin) {
  switch (builtin) {
    case Builtin::SetAdd:
      return {
          .generic = runtime::kNativeSetAddSymbol,
          .integer = runtime::kNativeIntegerSetAddSymbol,
          .string = runtime::kNativeStringSetAddSymbol,
      };
    case Builtin::CollectionHas:
      return {
          .generic = runtime::kNativeCollectionHasSymbol,
          .integer = runtime::kNativeIntegerCollectionHasSymbol,
          .string = runtime::kNativeStringCollectionHasSymbol,
      };
    default:
      return {
          .generic = runtime::kNativeMapGetSymbol,
          .integer = runtime::kNativeIntegerMapGetSymbol,
          .string = runtime::kNativeStringMapGetSymbol,
      };
  }
}

bool IsTypedObjectKey(const SourceType& type) {
  return !type.nullable && type.kind == Kind::Class && type.value_layout == nullptr;
}

bool IsScalarCollectionKey(const SourceType& type) {
  return !type.nullable && (type.kind == Kind::Int || type.kind == Kind::String);
}

std::string_view ObjectMembershipSymbol(const ir::Program& program, const SourceType& type) {
  const auto name = frontend::NonNullableTypeName(type);
  const auto found = std::ranges::find(program.classes, name, &ir::Class::name);
  return found->kind == ir::Class::Kind::Instance ? runtime::kNativeIdentityCollectionHasSymbol
                                                  : runtime::kNativeObjectCollectionHasSymbol;
}

}  // namespace

CollectionStoragePlan PlanCollectionStorage(const ir::Function& function,
                                            std::span<const ir::Function> functions) {
  CollectionStoragePlan plan{.lookups = FindMapLookups(function, functions)};
  const auto& instructions = function.instructions;
  const auto& types = function.value_types;
  std::vector<bool> allocated(instructions.size());
  const auto alignment = runtime::kNativeFrameAlignment;
  const auto lookup_bytes =
      ((runtime::NativeMemoryLayout::kMapLookupBytes + alignment - 1) / alignment) * alignment;
  for (std::size_t index = 0; index < plan.lookups.size(); ++index) {
    auto& get = plan.lookups[index];
    if (!get) {
      continue;
    }
    const auto& instruction = instructions[*get];
    const auto& key = types[instruction.lhs + 1];
    const auto& value = types[instruction.dst];
    const auto& stored = types[instructions[index].lhs + 2];
    if (key.kind != Kind::String || key.nullable || value.kind != Kind::Int || !value.nullable ||
        stored.kind != Kind::Int || stored.nullable) {
      get.reset();
      continue;
    }
    if (!allocated[*get]) {
      allocated[*get] = true;
      plan.bytes += lookup_bytes;
    }
  }
  for (std::size_t index = 0; index < instructions.size(); ++index) {
    const auto& instruction = instructions[index];
    if (allocated[index] || !ir::IsBuiltinCall(instruction, Builtin::MapGet)) {
      continue;
    }
    const auto& key = types[instruction.lhs + 1];
    if (IsScalarCollectionKey(key)) {
      plan.has_result = true;
      plan.bytes += sizeof(runtime::NativeValue);
      break;
    }
  }
  return plan;
}

void FunctionEmitter::CacheCollectionStorage() {
  if (placement_ != NativeCodePlacement::Linked ||
      program_.native_mode != NativeProgramMode::Closed || !roots_.bounded_polls) {
    return;
  }
  if (collection_storage_.has_result) {
    // 查询输出独占帧中的暂存地址，不向惰性初始化或失败封套暴露；内联后可提升为 SSA。
    collection_result_ = AllocateAuxiliary(sizeof(runtime::NativeValue));
  }
  const auto& lookups = collection_storage_.lookups;
  map_lookups_.resize(source_.instructions.size());
  for (std::size_t index = 0; index < lookups.size(); ++index) {
    const auto& source = lookups[index];
    if (!source) {
      continue;
    }
    const auto get = *source;
    auto*& lookup = map_lookups_[get];
    if (lookup == nullptr) {
      lookup = AllocateAuxiliary(runtime::NativeMemoryLayout::kMapLookupBytes);
    }
    map_lookups_[index] = lookup;
  }
}

void FunctionEmitter::EmitLocatedMapBuiltin(const ir::Instruction& instruction,
                                            Builtin builtin,
                                            llvm::Value* map) {
  const auto& value_type =
      source_.value_types[builtin == Builtin::MapGet ? instruction.dst : instruction.lhs + 2];
  auto* pointer = builder_.getPtrTy();
  auto* key = Reference(instruction.lhs + 1);
  if (builtin == Builtin::MapGet) {
    auto get =
        module_.getOrInsertFunction(runtime::kNativeStringIntMapGetSymbol, builder_.getInt8Ty(),
                                    pointer, pointer, pointer, pointer);
    auto& function = *llvm::cast<llvm::Function>(get.getCallee());
    function.setMemoryEffects(llvm::MemoryEffects::readOnly().getWithModRef(
        llvm::MemoryEffects::Location::ArgMem, llvm::ModRefInfo::ModRef));
    function.addParamAttr(1, llvm::Attribute::ReadOnly);
    function.addParamAttr(2, llvm::Attribute::WriteOnly);
    function.addParamAttr(2, llvm::Attribute::NoAlias);
    function.addParamAttr(3, llvm::Attribute::WriteOnly);
    function.addParamAttr(3, llvm::Attribute::NoAlias);
    auto* present = builder_.CreateICmpNE(
        builder_.CreateCall(get, {map, key, result_, map_lookups_[instruction_index_]}),
        builder_.getInt8(0));
    auto* value = builder_.CreateLoad(builder_.getInt64Ty(), result_);
    Store(instruction.dst, MakeOptional(builder_, present, value, value_type), value_type);
  } else {
    auto* location = map_lookups_[instruction_index_];
    auto* value_slot = builder_.CreateLoad(
        pointer, ByteAddress(location, runtime::NativeMemoryLayout::kMapLookupIntegerValue));
    auto& context = module_.getContext();
    auto* update = llvm::BasicBlock::Create(context, "map.update", body_);
    auto* insert = llvm::BasicBlock::Create(context, "map.insert", body_);
    auto* done = llvm::BasicBlock::Create(context, "map.stored", body_);
    builder_.CreateCondBr(builder_.CreateIsNotNull(value_slot), update, insert);
    builder_.SetInsertPoint(update);
    builder_.CreateStore(Payload(instruction.lhs + 2), value_slot);
    builder_.CreateBr(done);
    builder_.SetInsertPoint(insert);
    PrepareInlineRuntimeCall();
    auto set =
        module_.getOrInsertFunction(runtime::kNativeStringIntMapSetSymbol, builder_.getInt8Ty(),
                                    pointer, pointer, pointer, builder_.getInt64Ty(), pointer);
    CheckStatus(builder_.CreateCall(set, {
                                             body_->getArg(0),
                                             map,
                                             key,
                                             Payload(instruction.lhs + 2),
                                             location,
                                         }));
    builder_.CreateBr(done);
    builder_.SetInsertPoint(done);
    Store(instruction.dst, builder_.getFalse(),
          {.kind = Kind::Null, .name = frontend::kNullTypeName});
  }
}

llvm::Value* FunctionEmitter::BorrowStructKey(ir::RegisterId reg) {
  const auto& type = source_.value_types.at(reg);
  auto* value = Load(reg);
  auto* absent = builder_.GetInsertBlock();
  llvm::BasicBlock* done = nullptr;
  if (type.nullable) {
    auto& context = module_.getContext();
    auto* present = llvm::BasicBlock::Create(context, "key.present", body_);
    done = llvm::BasicBlock::Create(context, "key.borrowed", body_);
    builder_.CreateCondBr(IsPresent(builder_, value, type), present, done);
    builder_.SetInsertPoint(present);
  }
  // 直接按 Value-record 契约写入帧暂存区；helper 同步借用且不分配、不保留地址。
  auto* payload = PayloadOf(builder_, value, type);
  const auto& slots = type.value_layout->slots;
  for (unsigned index = 0; index < slots.size(); ++index) {
    Pack(EncodeStructSlot(builder_, builder_.CreateExtractValue(payload, index), slots[index]),
         index);
  }
  if (done == nullptr) {
    return arguments_;
  }
  auto* present = builder_.GetInsertBlock();
  builder_.CreateBr(done);
  builder_.SetInsertPoint(done);
  auto* fields = builder_.CreatePHI(builder_.getPtrTy(), 2);
  fields->addIncoming(llvm::ConstantPointerNull::get(builder_.getPtrTy()), absent);
  fields->addIncoming(arguments_, present);
  return fields;
}

void FunctionEmitter::EmitBorrowedCollectionBuiltin(const ir::Instruction& instruction,
                                                    Builtin builtin,
                                                    llvm::Value* collection) {
  const auto key_reg = instruction.lhs + 1;
  const auto& type = source_.value_types.at(key_reg);
  const auto owner =
      std::ranges::find(program_.classes, frontend::NonNullableTypeName(type), &ir::Class::name);
  const auto owner_index = static_cast<std::uint32_t>(owner - program_.classes.begin());
  auto* index = builder_.getInt32(owner_index);
  const auto& slots = type.value_layout->slots;
  auto* count = builder_.getInt32(static_cast<std::uint32_t>(slots.size()));
  auto* pointer = builder_.getPtrTy();
  if (builtin == Builtin::CollectionHas) {
    const auto& collections = program_.layouts.collections;
    const auto receiver = frontend::NonNullableTypeName(source_.value_types[instruction.lhs]);
    const auto layout = std::ranges::find(collections, receiver, &layout::Collection::name);
    const auto integers = layout != collections.end() && layout->key.kind == Kind::Class &&
                          layout->key.index == owner_index && !type.nullable && !slots.empty() &&
                          slots.size() <= 2 && std::ranges::all_of(slots, [](const auto& field) {
                            return field.kind == Kind::Int && !field.nullable;
                          });
    llvm::CallInst* membership = nullptr;
    if (integers) {
      auto* value = Load(key_reg);
      auto* first = builder_.CreateExtractValue(value, 0);
      auto* last = slots.size() == 1 ? first : builder_.CreateExtractValue(value, 1);
      auto* integer = builder_.getInt64Ty();
      auto has =
          module_.getOrInsertFunction(runtime::kNativeIntegerStructHasSymbol, builder_.getInt8Ty(),
                                      pointer, integer, integer, builder_.getInt32Ty());
      membership = builder_.CreateCall(has, {collection, first, last, count});
    } else {
      auto* fields = BorrowStructKey(key_reg);
      auto has = module_.getOrInsertFunction(runtime::kNativeStructCollectionHasSymbol,
                                             builder_.getInt8Ty(), pointer, pointer,
                                             builder_.getInt32Ty(), pointer, builder_.getInt32Ty());
      membership = builder_.CreateCall(has, {ProgramData(), collection, index, fields, count});
    }
    membership->getCalledFunction()->setMemoryEffects(llvm::MemoryEffects::readOnly());
    StoreBoolean(instruction.dst, membership);
    return;
  }
  auto* fields = BorrowStructKey(key_reg);
  if (builtin == Builtin::CollectionDelete) {
    auto remove = module_.getOrInsertFunction(
        runtime::kNativeStructCollectionDeleteSymbol, builder_.getInt8Ty(), pointer, pointer,
        builder_.getInt32Ty(), pointer, builder_.getInt32Ty());
    auto* removed = builder_.CreateCall(remove, {ProgramData(), collection, index, fields, count});
    StoreBoolean(instruction.dst, removed);
    return;
  }
  auto get = module_.getOrInsertFunction(runtime::kNativeStructMapGetSymbol, builder_.getVoidTy(),
                                         pointer, pointer, builder_.getInt32Ty(), pointer,
                                         builder_.getInt32Ty(), pointer);
  auto& function = *llvm::cast<llvm::Function>(get.getCallee());
  function.setMemoryEffects(llvm::MemoryEffects::readOnly().getWithModRef(
      llvm::MemoryEffects::Location::ArgMem, llvm::ModRefInfo::ModRef));
  function.addParamAttr(0, llvm::Attribute::ReadOnly);
  function.addParamAttr(3, llvm::Attribute::ReadOnly);
  constexpr auto kResultParameter = 5U;
  function.addParamAttr(kResultParameter, llvm::Attribute::WriteOnly);
  function.addParamAttr(kResultParameter, llvm::Attribute::NoAlias);
  builder_.CreateCall(get, {ProgramData(), collection, index, fields, count, result_});
  Unpack(instruction.dst);
}

void FunctionEmitter::EmitCollectionBuiltin(const ir::Instruction& instruction, Builtin builtin) {
  const auto borrowed = ir::HasBorrowedCollectionKey(source_, instruction);
  if (builtin == Builtin::CollectionDelete && !borrowed) {
    const auto key_reg = instruction.lhs + 1;
    const auto& type = source_.value_types[key_reg];
    const auto integer = type.kind == Kind::Int && !type.nullable;
    if (!integer && !IsTypedObjectKey(type)) {
      EmitRuntimeBuiltin(instruction);
      return;
    }
    auto* collection = CheckedReference(instruction.lhs);
    auto* key = integer ? Payload(key_reg) : CheckedReference(key_reg);
    const auto symbol = integer ? runtime::kNativeIntegerCollectionDeleteSymbol
                                : runtime::kNativeObjectCollectionDeleteSymbol;
    auto remove = module_.getOrInsertFunction(symbol, builder_.getInt8Ty(), builder_.getPtrTy(),
                                               key->getType());
    StoreBoolean(instruction.dst, builder_.CreateCall(remove, {collection, key}));
    return;
  }
  auto* map = CheckedReference(instruction.lhs);
  if (builtin == Builtin::CollectionSize) {
    auto size = module_.getOrInsertFunction(runtime::kNativeCollectionSizeSymbol,
                                            builder_.getInt32Ty(), builder_.getPtrTy());
    llvm::cast<llvm::Function>(size.getCallee())->setMemoryEffects(llvm::MemoryEffects::readOnly());
    auto* length = builder_.CreateZExt(builder_.CreateCall(size, {map}), builder_.getInt64Ty());
    Store(instruction.dst, length, {.kind = Kind::Int, .name = frontend::kIntTypeName});
    return;
  }
  if (borrowed) {
    EmitBorrowedCollectionBuiltin(instruction, builtin, map);
    return;
  }
  if ((builtin == Builtin::MapSet || builtin == Builtin::MapGet) && !map_lookups_.empty() &&
      map_lookups_[instruction_index_] != nullptr) {
    EmitLocatedMapBuiltin(instruction, builtin, map);
    return;
  }
  EmitTypedCollectionBuiltin(instruction, builtin, map);
}

void FunctionEmitter::EmitTypedCollectionBuiltin(const ir::Instruction& instruction,
                                                 Builtin builtin,
                                                 llvm::Value* map) {
  const auto key_reg = instruction.lhs + 1;
  const auto& type = source_.value_types[key_reg];
  const bool double_key = type.kind == Kind::Double && !type.nullable;
  auto* pointer = builder_.getPtrTy();
  if (builtin == Builtin::MapSet) {
    auto* key = double_key ? Payload(key_reg) : Pack(Encode(key_reg), 0);
    const auto symbol =
        double_key ? runtime::kNativeDoubleMapSetSymbol : runtime::kNativeMapSetSymbol;
    const auto set = module_.getOrInsertFunction(symbol, builder_.getInt8Ty(), pointer, pointer,
                                                 key->getType(), pointer);
    auto* value = Pack(Encode(instruction.lhs + 2), double_key ? 0 : 1);
    CheckStatus(builder_.CreateCall(set, {body_->getArg(0), map, key, value}));
    Store(instruction.dst, builder_.getFalse(),
          {.kind = Kind::Null, .name = frontend::kNullTypeName});
    return;
  }
  if (builtin == Builtin::MapGet && double_key) {
    EmitMapValueRead(instruction, map, Payload(key_reg), runtime::kNativeDoubleMapGetSymbol);
    return;
  }
  const auto membership = builtin == Builtin::CollectionHas;
  const auto insertion = builtin == Builtin::SetAdd;
  const auto symbols = TypedKeySymbols(builtin);
  auto symbol = symbols.generic;
  llvm::Type* key_storage = pointer;
  llvm::Value* key = nullptr;
  if (type.kind == Kind::Int && !type.nullable) {
    symbol = symbols.integer;
    key_storage = builder_.getInt64Ty();
    key = Payload(key_reg);
  } else if (type.kind == Kind::String && !type.nullable) {
    symbol = symbols.string;
    key = Reference(key_reg);
  } else if ((membership || insertion) && IsTypedObjectKey(type)) {
    symbol =
        insertion ? runtime::kNativeObjectSetAddSymbol : ObjectMembershipSymbol(program_, type);
    key = Reference(key_reg);
  } else {
    key = Pack(Encode(key_reg), 0);
  }
  if (insertion) {
    const auto add = module_.getOrInsertFunction(symbol, builder_.getInt8Ty(), pointer, pointer,
                                                 key_storage, pointer);
    CheckStatus(builder_.CreateCall(add, {body_->getArg(0), map, key, result_}));
    auto* inserted = builder_.CreateLoad(builder_.getInt8Ty(), result_);
    StoreBoolean(instruction.dst, inserted);
    return;
  }
  if (membership) {
    auto has = module_.getOrInsertFunction(symbol, builder_.getInt8Ty(), pointer, key_storage);
    auto& function = *llvm::cast<llvm::Function>(has.getCallee());
    function.setMemoryEffects(llvm::MemoryEffects::readOnly());
    StoreBoolean(instruction.dst, builder_.CreateCall(has, {map, key}));
    return;
  }
  EmitMapValueRead(instruction, map, key, symbol);
}

void FunctionEmitter::EmitMapValueRead(const ir::Instruction& instruction,
                                       llvm::Value* map,
                                       llvm::Value* key,
                                       std::string_view symbol) {
  const auto& type = source_.value_types[instruction.lhs + 1];
  const auto scalar_key = IsScalarCollectionKey(type);
  auto* key_storage = key->getType();
  auto* pointer = builder_.getPtrTy();
  auto get =
      module_.getOrInsertFunction(symbol, builder_.getVoidTy(), pointer, key_storage, pointer);
  auto& function = *llvm::cast<llvm::Function>(get.getCallee());
  function.setMemoryEffects(llvm::MemoryEffects::readOnly().getWithModRef(
      llvm::MemoryEffects::Location::ArgMem, llvm::ModRefInfo::ModRef));
  if (key_storage->isPointerTy()) {
    function.addParamAttr(1, llvm::Attribute::ReadOnly);
  }
  function.addParamAttr(2, llvm::Attribute::WriteOnly);
  function.addParamAttr(2, llvm::Attribute::NoAlias);
  auto* output = collection_result_ != nullptr && scalar_key ? collection_result_ : result_;
  builder_.CreateCall(get, {map, key, output});
  UnpackFrom(instruction.dst, output);
}

}  // namespace vela::compiler::native
