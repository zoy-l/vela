#include "base/native_program_mode.h"
#include "compiler/native/compile_options.h"
#include "compiler/native/function_emitter.h"
#include "compiler/native/struct_values.h"
#include "runtime/native/native_symbols.h"

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <optional>
#include <utility>

#include <llvm/ADT/APInt.h>
#include <llvm/IR/BasicBlock.h>
#include <llvm/IR/Constant.h>
#include <llvm/IR/Constants.h>
#include <llvm/IR/DataLayout.h>
#include <llvm/IR/DerivedTypes.h>
#include <llvm/IR/Instructions.h>
#include <llvm/IR/Intrinsics.h>
#include <llvm/IR/MDBuilder.h>
#include <llvm/IR/Metadata.h>
#include <llvm/IR/Module.h>

#include "base/builtin.h"
#include "base/callable.h"
#include "base/declaration.h"
#include "base/execution_status.h"
#include "base/layout_description.h"
#include "base/opcode.h"
#include "base/type_kind.h"
#include "compiler/frontend/typing/semantic_model.h"
#include "compiler/frontend/typing/type_names.h"
#include "compiler/ir/analysis.h"
#include "compiler/ir/ir.h"
#include "compiler/ir/layout_description.h"
#include "compiler/native/array_analysis.h"
#include "compiler/native/array_capacity_analysis.h"
#include "compiler/native/field_access.h"
#include "compiler/native/integer_loop_optimizer.h"
#include "compiler/native/loop_hints.h"
#include "compiler/native/memory_regions.h"
#include "compiler/native/native_values.h"
#include "runtime/heap/array_storage.h"
#include "runtime/heap/field_storage.h"
#include "runtime/heap/heap.h"
#include "runtime/heap/instance_storage.h"
#include "runtime/native/native_abi.h"
#include "runtime/native/native_memory_layout.h"
#include "runtime/native/native_program_state.h"
#include "runtime/value/object.h"
#include "runtime/value/value.h"

namespace vela::compiler::native {
namespace {

SourceType ElementValueType(const ir::Program& program, const layout::Type& element) {
  SourceType type{.kind = Kind::Class, .name = {}, .nullable = element.nullable};
  using ElementKind = layout::Type::Kind;
  switch (element.kind) {
    case ElementKind::Class: {
      const auto& owner = program.classes.at(element.index);
      type.name = owner.name;
      type.value_layout = owner.value_layout;
      break;
    }
    case ElementKind::Dynamic:
      type.kind = Kind::Dynamic;
      break;
    case ElementKind::Bool:
      type.kind = Kind::Bool;
      break;
    case ElementKind::Int:
      type.kind = Kind::Int;
      break;
    case ElementKind::Enum:
      type.kind = Kind::Enum;
      break;
    case ElementKind::Double:
      type.kind = Kind::Double;
      break;
    case ElementKind::String:
      type.kind = Kind::String;
      break;
    default:
      break;
  }
  return type;
}

}  // namespace

llvm::Value* FunctionEmitter::ByteAddress(llvm::Value* object, std::uint64_t offset) {
  return builder_.CreateConstInBoundsGEP1_64(builder_.getInt8Ty(), object, offset);
}

llvm::MDNode* FunctionEmitter::MemoryTag(MemoryRegion region) {
  DeclarationId field;
  if ((region == MemoryRegion::FieldPayloads || region == MemoryRegion::FieldKinds) &&
      IsClosedLinkedProgram(program_.native_mode, placement_)) {
    const auto& instruction = source_.instructions[instruction_index_];
    if (!instruction.field_declaration &&
        (instruction.opcode == Opcode::GetField || instruction.opcode == Opcode::SetField)) {
      const auto receiver =
          instruction.opcode == Opcode::GetField ? instruction.lhs : instruction.dst;
      auto& cached = closed_field_declarations_.at(instruction_index_);
      if (!cached) {
        cached =
            ClosedFieldDeclaration(program_, source_.value_types[receiver].name, instruction.index);
      }
      field = *cached;
    }
  }
  if (field == DeclarationId{}) {
    auto*& tag = memory_tags_.at(static_cast<std::size_t>(region));
    if (tag == nullptr) {
      tag = NativeMemoryTag(module_.getContext(), region);
    }
    return tag;
  }
  auto& tags = region == MemoryRegion::FieldPayloads ? field_payload_tags_ : field_kind_tags_;
  auto [entry, inserted] = tags.try_emplace(field.value, nullptr);
  if (inserted) {
    entry->second = NativeMemoryTag(module_.getContext(), region, field);
  }
  return entry->second;
}

llvm::LoadInst* FunctionEmitter::LoadMemory(llvm::Type* type,
                                            llvm::Value* address,
                                            MemoryRegion region) {
  auto* load = builder_.CreateLoad(type, address);
  load->setMetadata(llvm::LLVMContext::MD_tbaa, MemoryTag(region));
  return load;
}

llvm::StoreInst* FunctionEmitter::StoreMemory(llvm::Value* value,
                                              llvm::Value* address,
                                              MemoryRegion region) {
  auto* store = builder_.CreateStore(value, address);
  store->setMetadata(llvm::LLVMContext::MD_tbaa, MemoryTag(region));
  return store;
}

FunctionEmitter::StoredValueAddress FunctionEmitter::RecordAddress(llvm::Value* address,
                                                                   MemoryRegion region) {
  using runtime::NativeMemoryLayout;
  return {
      .payload = ByteAddress(address, NativeMemoryLayout::kValuePayload),
      .kind = ByteAddress(address, NativeMemoryLayout::kValueKind),
      .payload_region = region,
      .kind_region = region,
  };
}

FunctionEmitter::StoredValueAddress FunctionEmitter::FieldAddress(llvm::Value* storage,
                                                                  llvm::Value& index,
                                                                  llvm::Value* kind_offset) {
  using runtime::FieldStorage;
  auto* wide_index = builder_.CreateZExtOrTrunc(&index, builder_.getInt64Ty());
  auto* payload_offset =
      builder_.CreateMul(wide_index, builder_.getInt64(FieldStorage::kPayloadBytes));
  return {
      .payload = builder_.CreateGEP(builder_.getInt8Ty(), storage, payload_offset),
      .kind = builder_.CreateGEP(builder_.getInt8Ty(), storage, kind_offset),
      .payload_region = MemoryRegion::FieldPayloads,
      .kind_region = MemoryRegion::FieldKinds,
  };
}

FunctionEmitter::StoredValueAddress FunctionEmitter::ObjectFieldAddress(llvm::Value* object,
                                                                        std::uint32_t index) {
  const auto fields = LoadObjectFields(builder_, object, program_.native_mode);
  return {
      .payload = ByteAddress(fields.payloads, index * runtime::FieldStorage::kPayloadBytes),
      .kind = ByteAddress(fields.kinds, index * sizeof(runtime::ValueKind)),
      .payload_region = MemoryRegion::FieldPayloads,
      .kind_region = MemoryRegion::FieldKinds,
  };
}

FunctionEmitter::StoredValueAddress FunctionEmitter::DirectFieldAddress(llvm::Value* storage,
                                                                        std::uint32_t slot,
                                                                        std::uint32_t count) {
  using runtime::InstanceStorage;
  return FieldAddress(ByteAddress(storage, sizeof(InstanceStorage)), *builder_.getInt32(slot),
                      builder_.getInt64(runtime::FieldStorage::KindOffset(count, slot)));
}

llvm::Value* FunctionEmitter::ReadHeapValue(llvm::Value* address, const SourceType& type) {
  return ReadStoredValue(RecordAddress(address, MemoryRegion::Values), type);
}

llvm::Value* FunctionEmitter::ReadStoredValue(StoredValueAddress address, const SourceType& type) {
  if (type.kind == Kind::Dynamic || type.value_layout != nullptr) {
    llvm::Value* record = llvm::Constant::getNullValue(NativeRecordType(module_.getContext()));
    record = builder_.CreateInsertValue(
        record, LoadMemory(builder_.getInt64Ty(), address.payload, address.payload_region), 0);
    auto* kind_value = LoadMemory(builder_.getInt8Ty(), address.kind, address.kind_region);
    record = builder_.CreateInsertValue(record, kind_value, 1);
    return type.value_layout != nullptr ? DecodeValue(builder_, record, type) : record;
  }
  if (type.kind == Kind::Null || type.kind == Kind::Void) {
    return builder_.getFalse();
  }
  auto* storage_type =
      type.kind == Kind::Bool ? builder_.getInt8Ty() : PayloadType(module_.getContext(), type.kind);
  auto* loaded = LoadMemory(storage_type, address.payload, address.payload_region);
  if (IsReferenceKind(type.kind) && !type.nullable) {
    loaded->setMetadata(llvm::LLVMContext::MD_nonnull, llvm::MDNode::get(module_.getContext(), {}));
  }
  llvm::Value* value = loaded;
  if (type.kind == Kind::Bool) {
    value = builder_.CreateICmpNE(value, builder_.getInt8(0));
  }
  if (!HasValidity(type)) {
    return value;
  }
  auto* tag = LoadMemory(builder_.getInt8Ty(), address.kind, address.kind_region);
  auto* present = builder_.CreateICmpNE(tag, builder_.getInt8(NativeKind(Kind::Null)));
  return MakeOptional(builder_, present, value, type);
}

FunctionEmitter::StoredValue FunctionEmitter::LoadStoredValue(ir::RegisterId reg) {
  return {.type = &source_.value_types.at(reg), .value = Load(reg), .encoded = nullptr};
}

llvm::Value* FunctionEmitter::EncodeStoredValue(StoredValue& value) {
  if (value.encoded == nullptr) {
    value.encoded = EncodeChecked(value.value, *value.type);
  }
  return value.encoded;
}

void FunctionEmitter::WriteStoredValue(StoredValueAddress address,
                                       StoredValue& stored,
                                       FieldKindWrite kind_write) {
  const auto& type = *stored.type;
  auto* value = stored.value;
  auto* encoded = EncodeStoredValue(stored);
  if (IsReferenceKind(type.kind)) {
    // 用指针类型保留别名信息；不能将托管指针经整数运算后再写入对象。
    auto* reference = type.value_layout == nullptr
                          ? value
                          : DecodeValue(builder_, encoded, {.kind = Kind::Class, .name = {}});
    StoreMemory(reference, address.payload, address.payload_region);
  } else {
    StoreMemory(builder_.CreateExtractValue(encoded, 0), address.payload, address.payload_region);
  }
  if (kind_write == FieldKindWrite::Required) {
    StoreMemory(builder_.CreateExtractValue(encoded, 1), address.kind, address.kind_region);
  }
}

void FunctionEmitter::EmitWriteBarrier(llvm::Value* object, StoredValue& stored) {
  using runtime::NativeMemoryLayout;
  const auto& type = *stored.type;
  if (type.value_layout != nullptr && stored.encoded == nullptr) {
    ForEachStructReference(builder_, stored.value, type, [&](const auto& slot, auto* encoded) {
      StoredValue reference{
          .type = &slot,
          .value = DecodeValue(builder_, encoded, slot),
          .encoded = encoded,
      };
      EmitWriteBarrier(object, reference);
    });
    return;
  }
  const auto kind = type.kind;
  if (kind != Kind::Dynamic && !IsReferenceKind(kind)) {
    return;
  }
  auto* value = stored.value;
  auto* encoded = EncodeStoredValue(stored);
  llvm::Value* reference = nullptr;
  if (type.value_layout != nullptr) {
    value = DecodeValue(builder_, encoded, {.kind = Kind::Class, .name = {}});
    reference = builder_.CreateIsNotNull(value);
  } else if (kind == Kind::Dynamic) {
    auto* tag = builder_.CreateExtractValue(encoded, 1);
    auto* reference_kind =
        builder_.CreateOr(builder_.CreateICmpEQ(tag, builder_.getInt8(NativeKind(Kind::Class))),
                          builder_.CreateICmpEQ(tag, builder_.getInt8(NativeKind(Kind::String))));
    value = DecodeValue(builder_, encoded, {.kind = Kind::Class, .name = {}});
    reference = builder_.CreateAnd(reference_kind, builder_.CreateIsNotNull(value));
  } else {
    reference = builder_.CreateIsNotNull(value);
  }
  // 同线程内联记忆集与着色谓词；只有新 old->young 边或已标记源新增白目标才调用运行时。
  auto* check_state = llvm::BasicBlock::Create(module_.getContext(), "write.state", body_);
  auto* written = llvm::BasicBlock::Create(module_.getContext(), "write.done", body_);
  builder_.CreateCondBr(reference, check_state, written);
  builder_.SetInsertPoint(check_state);
  auto* state = builder_.CreateLoad(
      builder_.getPtrTy(),
      ByteAddress(body_->getArg(0), NativeMemoryLayout::kExecutionBarrierState));
  MarkInvariant(*state);
  auto* phase =
      LoadMemory(builder_.getInt8Ty(), ByteAddress(state, offsetof(runtime::GcBarrierState, phase)),
                 MemoryRegion::GcState);
  auto* active = builder_.CreateICmpNE(
      phase, builder_.getInt8(static_cast<std::uint8_t>(runtime::GcPhase::Idle)));
  auto* strategy = LoadMemory(builder_.getInt8Ty(),
                              ByteAddress(state, offsetof(runtime::GcBarrierState, strategy)),
                              MemoryRegion::GcState);
  auto* generational = builder_.CreateICmpEQ(
      strategy, builder_.getInt8(static_cast<std::uint8_t>(runtime::GcStrategy::kGenerational)));
  auto* inspect = llvm::BasicBlock::Create(module_.getContext(), "write.inspect", body_);
  auto* barrier = llvm::BasicBlock::Create(module_.getContext(), "write.barrier", body_);
  builder_.CreateCondBr(builder_.CreateOr(active, generational), inspect, written,
                        llvm::MDBuilder(module_.getContext()).createUnlikelyBranchWeights());
  builder_.SetInsertPoint(inspect);
  auto* source_bits =
      LoadMemory(builder_.getInt8Ty(), ByteAddress(object, NativeMemoryLayout::kObjectMarkBit),
                 MemoryRegion::HeapHeader);
  auto* target_bits =
      LoadMemory(builder_.getInt8Ty(), ByteAddress(value, NativeMemoryLayout::kObjectMarkBit),
                 MemoryRegion::HeapHeader);
  auto* source_needs_remembering = builder_.CreateICmpEQ(
      builder_.CreateAnd(source_bits,
                         builder_.getInt8(runtime::kGcOldMask | runtime::kGcRememberedMask)),
      builder_.getInt8(runtime::kGcOldMask));
  auto* target_young = builder_.CreateICmpEQ(
      builder_.CreateAnd(target_bits, builder_.getInt8(runtime::kGcOldMask)), builder_.getInt8(0));
  auto* remember =
      builder_.CreateAnd(generational, builder_.CreateAnd(source_needs_remembering, target_young));
  auto* check_color = llvm::BasicBlock::Create(module_.getContext(), "write.check_color", body_);
  auto* colors = llvm::BasicBlock::Create(module_.getContext(), "write.colors", body_);
  builder_.CreateCondBr(remember, barrier, check_color,
                        llvm::MDBuilder(module_.getContext()).createUnlikelyBranchWeights());
  builder_.SetInsertPoint(check_color);
  builder_.CreateCondBr(active, colors, written,
                        llvm::MDBuilder(module_.getContext()).createUnlikelyBranchWeights());
  builder_.SetInsertPoint(colors);
  // full/minor 共用 Heap 预计算的颜色，不在原生代码维护另一套收集模式状态。
  const auto load_color = [&](std::size_t offset) {
    return LoadMemory(builder_.getInt8Ty(),
                      ByteAddress(state, offsetof(runtime::GcBarrierState, color) + offset),
                      MemoryRegion::GcState);
  };
  auto* mask = load_color(offsetof(runtime::GcMarkColor, mask));
  auto* mark = load_color(offsetof(runtime::GcMarkColor, mark));
  auto* old = load_color(offsetof(runtime::GcMarkColor, old));
  const auto marked = [&](llvm::Value* bits) {
    return builder_.CreateOr(
        builder_.CreateICmpEQ(builder_.CreateAnd(bits, mask), mark),
        builder_.CreateICmpNE(builder_.CreateAnd(bits, old), builder_.getInt8(0)));
  };
  auto* needs_marking =
      builder_.CreateAnd(marked(source_bits), builder_.CreateNot(marked(target_bits)));
  builder_.CreateCondBr(needs_marking, barrier, written,
                        llvm::MDBuilder(module_.getContext()).createUnlikelyBranchWeights());
  builder_.SetInsertPoint(barrier);
  auto helper =
      module_.getOrInsertFunction(runtime::kNativeWriteBarrierSymbol, builder_.getVoidTy(),
                                  builder_.getPtrTy(), builder_.getPtrTy(), builder_.getPtrTy());
  builder_.CreateCall(helper, {body_->getArg(0), object, Pack(encoded, 0)});
  builder_.CreateBr(written);
  builder_.SetInsertPoint(written);
}

void FunctionEmitter::EmitFieldAccess(const ir::Instruction& instruction,
                                      llvm::Value* object,
                                      const StoredValueAddress& address,
                                      FieldStorage storage) {
  const auto reading = instruction.opcode == Opcode::GetField;
  const auto reg = reading ? instruction.dst : instruction.lhs;
  const auto& type = source_.value_types.at(reg);
  if (storage.HasInlineValue()) {
    EmitStructFieldAccess(instruction, object, address, *storage.type, type);
    return;
  }
  if (reading) {
    Store(instruction.dst, ReadStoredValue(address, type), type);
  } else {
    auto value = LoadStoredValue(instruction.lhs);
    WriteStoredValue(address, value, field_kind_writes_.at(instruction_index_));
    EmitWriteBarrier(object, value);
  }
}

void FunctionEmitter::EmitStructFieldAccess(const ir::Instruction& instruction,
                                            llvm::Value* object,
                                            const StoredValueAddress& address,
                                            const SourceType& storage_type,
                                            const SourceType& register_type) {
  const auto reading = instruction.opcode == Opcode::GetField;
  const auto reg = reading ? instruction.dst : instruction.lhs;
  auto required = storage_type;
  required.nullable = false;
  const auto kind_write = field_kind_writes_.at(instruction_index_);
  llvm::Value* payload = llvm::Constant::getNullValue(ValueType(module_.getContext(), required));
  // 可空字段的存在位和物理宽度属于声明布局，不能由本次写入的非空值推断。
  auto* value = reading ? nullptr : ConvertValue(Load(reg), register_type, storage_type);
  auto* present = reading ? builder_.getTrue() : IsPresent(builder_, value, storage_type);
  const auto slot_address = [&](unsigned slot) {
    auto leaf = address;
    leaf.payload = ByteAddress(address.payload, slot * runtime::FieldStorage::kPayloadBytes);
    leaf.kind = ByteAddress(address.kind, slot * sizeof(runtime::ValueKind));
    return leaf;
  };
  unsigned offset = 0;
  if (storage_type.nullable || storage_type.value_layout->slots.empty()) {
    const SourceType flag{.kind = Kind::Bool, .name = {}};
    if (reading) {
      present = ReadStoredValue(slot_address(offset++), flag);
    } else {
      StoredValue stored{.type = &flag, .value = present, .encoded = nullptr};
      WriteStoredValue(slot_address(offset++), stored, kind_write);
    }
  }
  auto* source = reading ? nullptr : PayloadOf(builder_, value, storage_type);
  if (!reading && storage_type.nullable) {
    source =
        builder_.CreateSelect(present, source, llvm::Constant::getNullValue(source->getType()));
  }
  const auto& slots = storage_type.value_layout->slots;
  for (unsigned slot = 0; slot < slots.size(); ++slot) {
    auto leaf_type = slots[slot];
    // 可空父字段的引用叶子允许规范的空载荷。
    if (IsReferenceKind(leaf_type.kind)) {
      leaf_type.nullable = true;
    }
    const auto leaf_address = slot_address(offset + slot);
    if (reading) {
      auto* leaf = ReadStoredValue(leaf_address, leaf_type);
      payload = builder_.CreateInsertValue(payload, leaf, slot);
    } else {
      auto* leaf = builder_.CreateExtractValue(source, slot);
      StoredValue stored{
          .type = &leaf_type,
          .value = leaf,
          .encoded = EncodeStructSlot(builder_, leaf, leaf_type),
      };
      WriteStoredValue(leaf_address, stored, kind_write);
    }
  }
  if (reading) {
    auto* loaded =
        storage_type.nullable ? MakeOptional(builder_, present, payload, storage_type) : payload;
    Store(reg, ConvertValue(loaded, storage_type, register_type), register_type);
  } else {
    StoredValue stored{.type = &storage_type, .value = value, .encoded = nullptr};
    EmitWriteBarrier(object, stored);
  }
}

void FunctionEmitter::PlanCallableReceiverCaptures() {
  const auto& code = source_.instructions;
  const auto writes_receiver = [&](const ir::Instruction& instruction) {
    return instruction.opcode == Opcode::SetField && instruction.index == 0 &&
           source_.value_types[instruction.dst].kind == Kind::Function;
  };
  if (std::ranges::none_of(code, writes_receiver)) {
    return;
  }
  const auto accesses = ir::AnalyzeRegisterAccesses(source_, program_.functions);
  const auto flow = ir::AnalyzeRegisterFlow(source_, accesses);
  callable_receiver_captures_.resize(source_.register_count, 1);
  for (const auto& instruction : code) {
    if (!writes_receiver(instruction)) {
      continue;
    }
    const auto origin = flow.OriginDefinition(instruction.dst);
    if (!origin || code[*origin].opcode != Opcode::NewInstance) {
      continue;
    }
    const auto& target = program_.classes[code[*origin].index].callable;
    if (target && target->mode != CallableMode::VirtualMethod) {
      callable_receiver_captures_[instruction.dst] = 0;
    }
  }
}

void FunctionEmitter::EmitField(const ir::Instruction& instruction) {
  const auto reading = instruction.opcode == Opcode::GetField;
  if (instruction.inline_value) {
    const auto reg = reading ? instruction.lhs : instruction.dst;
    const auto& owner = source_.value_types.at(reg);
    auto* value = Load(reg);
    if (reading) {
      Store(instruction.dst, ExtractStructField(builder_, value, owner, instruction.index),
            owner.value_layout->fields.at(instruction.index));
    } else {
      const auto& field = owner.value_layout->fields.at(instruction.index);
      auto* replacement =
          ConvertValue(Load(instruction.lhs), source_.value_types.at(instruction.lhs), field);
      Store(reg, InsertStructField(builder_, value, owner, instruction.index, replacement), owner);
    }
    return;
  }
  const auto receiver_reg = reading ? instruction.lhs : instruction.dst;
  auto* object = CheckedReference(receiver_reg);
  if (instruction.field_declaration) {
    EmitReloadableField(instruction, object);
    return;
  }
  // 字段编号由静态成员解析确定，实际对象布局在入口边界验证；无需逐次查找布局。
  using runtime::NativeMemoryLayout;
  const auto& receiver = source_.value_types.at(receiver_reg);
  const auto storage = field_targets_.Describe(source_, instruction);
  const auto* owner = storage.owner;
  const auto slot =
      owner == nullptr ? instruction.index : ir::PhysicalFieldOffset(*owner, instruction.index);
  auto* count =
      LoadMemory(builder_.getInt32Ty(), ByteAddress(object, NativeMemoryLayout::kObjectFieldCount),
                 MemoryRegion::HeapHeader);
  MarkInvariant(*count);
  auto* kind_offset = builder_.CreateAdd(
      builder_.CreateMul(builder_.CreateZExt(count, builder_.getInt64Ty()),
                         builder_.getInt64(runtime::FieldStorage::kPayloadBytes)),
      builder_.getInt64(runtime::FieldStorage::KindOffset(0, slot)));
  llvm::Value* fields = nullptr;
  if (UsesCallableLayout(receiver.kind) || (owner != nullptr && owner->callable)) {
    fields = ByteAddress(object, sizeof(runtime::HeapObject));
  } else if (owner != nullptr) {
    fields = ByteAddress(object, NativeMemoryLayout::kInlineObjectFields);
  } else {
    fields = LoadInlineObjectFields(builder_, object);
  }
  auto address = FieldAddress(fields, *builder_.getInt32(slot), kind_offset);
  if (IsClosedLinkedProgram(program_.native_mode, placement_)) {
    if (UsesCallableLayout(receiver.kind)) {
      address.payload_region = MemoryRegion::CallableCaptures;
    } else if (owner != nullptr && owner->kind == ir::Class::Kind::CaptureCell) {
      address.payload_region = MemoryRegion::CaptureCellPayloads;
    }
  }
  EmitFieldAccess(instruction, object, address, storage);
  if (!reading && instruction.index == 0 && receiver.kind == Kind::Function &&
      callable_receiver_captures_[instruction.dst] != 0) {
    auto helper =
        module_.getOrInsertFunction(runtime::kNativeCaptureReceiverSymbol, builder_.getInt8Ty(),
                                    builder_.getPtrTy(), builder_.getPtrTy());
    CheckStatus(builder_.CreateCall(helper, {body_->getArg(0), object}));
  }
}

llvm::BasicBlock* FunctionEmitter::EmitFieldReadiness(llvm::Value* storage,
                                                      const ir::Instruction& instruction,
                                                      llvm::Value* slot,
                                                      const SourceType& field_type,
                                                      llvm::BasicBlock* unavailable) {
  using runtime::FieldState;
  using runtime::InstanceStorage;
  auto& context = module_.getContext();
  auto* ready = llvm::BasicBlock::Create(context, "field.ready", body_);
  auto* inspect = llvm::BasicBlock::Create(context, "field.inspect", body_);
  auto* unready = LoadInstanceUnready(builder_, storage);
  builder_.CreateCondBr(builder_.CreateICmpEQ(unready, builder_.getInt32(0)), ready, inspect,
                        llvm::MDBuilder(context).createLikelyBranchWeights());
  builder_.SetInsertPoint(inspect);
  auto* physical_count =
      LoadMemory(builder_.getInt32Ty(), ByteAddress(storage, offsetof(InstanceStorage, count)),
                 MemoryRegion::InstanceHeader);
  auto* state_offset = builder_.CreateMul(
      builder_.CreateZExt(physical_count, builder_.getInt64Ty()),
      builder_.getInt64(runtime::FieldStorage::kPayloadBytes + runtime::FieldStorage::kKindBytes));
  auto* states = builder_.CreateGEP(builder_.getInt8Ty(),
                                    ByteAddress(storage, sizeof(InstanceStorage)), state_offset);
  auto* state_address = builder_.CreateGEP(builder_.getInt8Ty(), states,
                                           builder_.CreateZExt(slot, builder_.getInt64Ty()));
  auto* state = LoadMemory(builder_.getInt8Ty(), state_address, MemoryRegion::FieldStates);
  const auto reading = instruction.opcode == Opcode::GetField;
  auto* initialize =
      reading ? unavailable : llvm::BasicBlock::Create(context, "field.initialize", body_);
  builder_.CreateCondBr(
      builder_.CreateICmpEQ(state, builder_.getInt8(static_cast<std::uint8_t>(FieldState::Ready))),
      ready, initialize, llvm::MDBuilder(context).createLikelyBranchWeights());
  if (!reading) {
    builder_.SetInsertPoint(initialize);
    auto* available = llvm::BasicBlock::Create(context, "field.available", body_);
    builder_.CreateCondBr(
        builder_.CreateICmpEQ(
            state, builder_.getInt8(static_cast<std::uint8_t>(FieldState::Uninitialized))),
        available, unavailable, llvm::MDBuilder(context).createLikelyBranchWeights());
    builder_.SetInsertPoint(available);
    const auto width = ir::FieldSlotCount(field_type);
    StoreMemory(builder_.CreateNUWSub(unready, builder_.getInt32(width)),
                unready->getPointerOperand(), MemoryRegion::InstanceHeader);
    for (std::uint32_t leaf = 0; leaf < width; ++leaf) {
      StoreMemory(builder_.getInt8(static_cast<std::uint8_t>(FieldState::Ready)),
                  ByteAddress(state_address, leaf), MemoryRegion::FieldStates);
    }
    builder_.CreateBr(ready);
  }
  return ready;
}

void FunctionEmitter::EmitReloadableField(const ir::Instruction& instruction, llvm::Value* object) {
  using runtime::InstanceStorage;
  using runtime::NativeFieldCache;
  using runtime::NativeMemoryLayout;
  const auto reading = instruction.opcode == Opcode::GetField;
  const auto declaration = instruction.field_declaration;
  if (!declaration) {
    std::unreachable();
  }
  const auto field = *declaration;
  const auto origin = origins_[instruction_index_];
  const auto& canonical = CanonicalInstruction(origin);
  if (!reading &&
      (canonical.opcode != instruction.opcode || canonical.field_declaration != field)) {
    auto helper = module_.getOrInsertFunction(
        runtime::kNativeStoreMaterializedFieldSymbol, builder_.getInt8Ty(), builder_.getPtrTy(),
        builder_.getPtrTy(), builder_.getInt64Ty(), builder_.getPtrTy());
    CheckStatus(builder_.CreateCall(helper, {
                                                body_->getArg(0),
                                                object,
                                                builder_.getInt64(field.value),
                                                Pack(Encode(instruction.lhs), 0),
                                            }));
    return;
  }
  if (tier_ == NativeCodeTier::Optimized) {
    EmitOptimizedField(instruction, object);
    return;
  }
  auto* cached_access_block =
      llvm::BasicBlock::Create(module_.getContext(), "field.dynamic", body_);
  auto* direct_done = llvm::BasicBlock::Create(module_.getContext(), "field.direct.done", body_);
  const auto& direct = field_layouts_.at(field);
  auto* direct_storage =
      GuardReadyFields({.object = object, .expected = direct.layout}, cached_access_block);
  const auto direct_address = DirectFieldAddress(direct_storage, direct.slot, direct.count);
  EmitFieldAccess(instruction, object, direct_address,
                  field_targets_.Describe(source_, instruction));
  builder_.CreateBr(direct_done);
  builder_.SetInsertPoint(cached_access_block);
  const auto cached_access = field_accesses_.at(origin);
  if (!cached_access) {
    std::unreachable();
  }
  const auto access_index = *cached_access;
  auto* cache = ByteAddress(field_caches_, access_index * sizeof(NativeFieldCache));
  auto* layout =
      LoadMemory(builder_.getPtrTy(), ByteAddress(object, NativeMemoryLayout::kObjectLayout),
                 MemoryRegion::HeapHeader);
  auto* layout_id =
      LoadMemory(builder_.getInt64Ty(), ByteAddress(layout, NativeMemoryLayout::kClassId),
                 MemoryRegion::ClassLayout);
  MarkInvariant(*layout_id);
  auto* cached_id =
      LoadMemory(builder_.getInt64Ty(), ByteAddress(cache, offsetof(NativeFieldCache, layout_id)),
                 MemoryRegion::FieldCache);
  auto* matches = builder_.CreateICmpEQ(layout_id, cached_id);
  auto& context = module_.getContext();
  auto* cached = llvm::BasicBlock::Create(context, "field.cached", body_);
  auto* resolve = llvm::BasicBlock::Create(context, "field.resolve", body_);
  auto* done = llvm::BasicBlock::Create(context, "field.done", body_);
  builder_.CreateCondBr(matches, cached, resolve,
                        llvm::MDBuilder(context).createLikelyBranchWeights());
  builder_.SetInsertPoint(cached);
  auto* slot =
      LoadMemory(builder_.getInt32Ty(), ByteAddress(cache, offsetof(NativeFieldCache, slot)),
                 MemoryRegion::FieldCache);
  auto* kind_offset =
      LoadMemory(builder_.getInt64Ty(), ByteAddress(cache, offsetof(NativeFieldCache, kind_offset)),
                 MemoryRegion::FieldCache);
  // 字段块可在提交时迁移；只在本安全点之后读取，地址不跨任何运行时调用保留。
  auto* storage = LoadInstanceStorage(builder_, object);
  auto* values = ByteAddress(storage, sizeof(InstanceStorage));
  const auto field_storage = field_targets_.Describe(source_, instruction);
  builder_.SetInsertPoint(
      EmitFieldReadiness(storage, instruction, slot, *field_storage.type, resolve));
  // 全部字段就绪后不再读取或写入逐字段状态，直到发布替换整个字段块。
  const auto address = FieldAddress(values, *slot, kind_offset);
  EmitFieldAccess(instruction, object, address, field_storage);
  builder_.CreateBr(done);
  builder_.SetInsertPoint(resolve);
  if (reading) {
    PrepareInlineRuntimeCall();
  }
  auto helper = module_.getOrInsertFunction(
      reading ? runtime::kNativeLoadFieldSymbol : runtime::kNativeStoreFieldSymbol,
      builder_.getInt8Ty(), builder_.getPtrTy(), builder_.getPtrTy(), builder_.getInt64Ty(),
      builder_.getInt64Ty(), builder_.getPtrTy());
  const auto access = runtime::EncodeNativeTracePosition(
      {.function = static_cast<std::uint32_t>(function_index_), .instruction = access_index});
  auto* value = reading ? result_ : Pack(Encode(instruction.lhs), 0);
  CheckStatus(builder_.CreateCall(helper, {
                                              body_->getArg(0),
                                              object,
                                              builder_.getInt64(field.value),
                                              builder_.getInt64(access),
                                              value,
                                          }));
  if (reading) {
    Unpack(instruction.dst);
    PollAfterRuntimeCall();
  }
  builder_.CreateBr(done);
  builder_.SetInsertPoint(done);
  // 布局失配留在原逐次解析路径；有界循环只在精确布局守卫成立时复用直接访问。
  MarkGuardFailure(*cached_access_block->getTerminator());
  builder_.CreateBr(direct_done);
  builder_.SetInsertPoint(direct_done);
}

llvm::Value* FunctionEmitter::GuardReadyFields(ReceiverLayout receiver,
                                               llvm::BasicBlock* mismatch) {
  using runtime::NativeMemoryLayout;
  auto* object = receiver.object;
  auto& context = module_.getContext();
  auto* matched = llvm::BasicBlock::Create(context, "field.matched", body_);
  auto* recover =
      mismatch == nullptr ? llvm::BasicBlock::Create(context, "field.recover", body_) : mismatch;
  auto* ready = llvm::BasicBlock::Create(context, "field.ready", body_);
  auto* layout =
      LoadMemory(builder_.getPtrTy(), ByteAddress(object, NativeMemoryLayout::kObjectLayout),
                 MemoryRegion::HeapHeader);
  builder_.CreateCondBr(builder_.CreateICmpEQ(layout, receiver.expected), matched, recover,
                        llvm::MDBuilder(context).createLikelyBranchWeights());
  builder_.SetInsertPoint(matched);
  auto* storage = LoadInstanceStorage(builder_, object);
  auto* unready = LoadInstanceUnready(builder_, storage);
  builder_.CreateCondBr(builder_.CreateICmpEQ(unready, builder_.getInt32(0)), ready, recover,
                        llvm::MDBuilder(context).createLikelyBranchWeights());
  if (mismatch == nullptr) {
    builder_.SetInsertPoint(recover);
    RecoverGuardFailure();
  }
  builder_.SetInsertPoint(ready);
  return storage;
}

void FunctionEmitter::EmitOptimizedField(const ir::Instruction& instruction, llvm::Value* object) {
  if (kind_ == NativeEntryKind::ScalarField) {
    const auto& signature = source_.signature;
    if (!signature || !signature->receiver) {
      std::unreachable();
    }
    const auto owner = program_.layouts.types[*signature->receiver].index;
    const auto& receiver = program_.classes[owner];
    // 入口验证的是接收者的完整布局；继承字段也按该布局计算标签区偏移。
    auto* storage = LoadInstanceStorage(builder_, object);
    const auto address =
        DirectFieldAddress(storage, ir::PhysicalFieldOffset(receiver, instruction.index),
                           program_.layouts.classes[owner].field_count);
    EmitFieldAccess(instruction, object, address, field_targets_.Describe(source_, instruction));
    return;
  }
  const auto declaration = instruction.field_declaration;
  if (!declaration) {
    std::unreachable();
  }
  const auto& direct = field_layouts_.at(*declaration);
  auto* storage = GuardReadyFields({.object = object, .expected = direct.layout});
  const auto address = DirectFieldAddress(storage, direct.slot, direct.count);
  EmitFieldAccess(instruction, object, address, field_targets_.Describe(source_, instruction));
}

const layout::Type& FunctionEmitter::ArrayElement(const ir::Instruction& instruction) const {
  const auto array = program_.layouts.array_types.at(instruction.array_type);
  return program_.layouts.arrays.at(array).element;
}

bool FunctionEmitter::CanInlineArrayPop(const ir::Instruction& instruction) const {
  if (instruction.array_type == ir::kInvalidArrayType) {
    return false;
  }
  const auto& element = ArrayElement(instruction);
  return element.kind != layout::Type::Kind::Class ||
         program_.classes.at(element.index).value_layout == nullptr;
}

llvm::Type* FunctionEmitter::ElementStorage(const SourceType& type) {
  if (type.value_layout != nullptr) {
    auto* storage = ValueType(module_.getContext(), type);
    if (type.value_layout->slots.empty() && !type.nullable) {
      return builder_.getInt8Ty();
    }
    return storage;
  }
  if (type.kind == Kind::Dynamic ||
      (type.nullable && (type.kind == Kind::Bool || type.kind == Kind::Int ||
                         type.kind == Kind::Enum || type.kind == Kind::Double))) {
    return NativeRecordType(module_.getContext());
  }
  switch (type.kind) {
    case Kind::Bool:
      return builder_.getInt8Ty();
    case Kind::Int:
    case Kind::Enum:
      return builder_.getInt64Ty();
    case Kind::Double:
      return builder_.getDoubleTy();
    default:
      return builder_.getPtrTy();
  }
}

std::size_t FunctionEmitter::PlanFixedArrayStorage() {
  const auto count = static_cast<std::size_t>(std::ranges::count(array_access_.fixed_storage, 1));
  if (count == 0) {
    return 0;
  }
  const auto types = ArrayStorageTypes();
  fixed_array_cache_type_ = llvm::StructType::get(module_.getContext(), types);
  fixed_array_cache_bytes_ =
      module_.getDataLayout().getTypeAllocSize(fixed_array_cache_type_).getFixedValue();
  fixed_arrays_.resize(array_access_.fixed_storage.size());
  const auto alignment = runtime::kNativeFrameAlignment;
  return count * ((fixed_array_cache_bytes_ + alignment - 1) / alignment) * alignment;
}

void FunctionEmitter::CacheFixedArrayStorage() {
  for (std::size_t reg = 0; reg < array_access_.fixed_storage.size(); ++reg) {
    if (array_access_.fixed_storage[reg] != 0) {
      fixed_arrays_[reg] = AllocateAuxiliary(fixed_array_cache_bytes_);
    }
  }
}

void FunctionEmitter::StoreFixedArrayStorage(ir::RegisterId reg, llvm::Value* value) {
  // facts 按规范寄存器编号；逃逸改写可增加寄存器，动态入口也可以没有固定存储事实。
  if (reg >= fixed_arrays_.size() || fixed_arrays_[reg] == nullptr) {
    return;
  }
  auto* type = fixed_array_cache_type_;
  const auto& instruction = source_.instructions[instruction_index_];
  llvm::Value* record = nullptr;
  if (instruction.opcode == Opcode::Move) {
    // 固定组只含规范数组分配及 Move。逃逸改写新增的字段寄存器来自 GetField，
    // 该未知定义会使整个别名组失去 fixed_storage，不能成为这里的来源。
    record = builder_.CreateLoad(type, fixed_arrays_[instruction.lhs]);
  } else {
    // 只有新数组和 Move 能定义此别名组；数组不逃逸且不改变结构，GC 不移动其缓冲。
    record = llvm::PoisonValue::get(type);
    for (unsigned index = 0; index < type->getNumElements(); ++index) {
      record = builder_.CreateInsertValue(
          record, LoadArrayStorageField(value, static_cast<ArrayStorageField>(index)), index);
    }
  }
  builder_.CreateStore(record, fixed_arrays_[reg]);
}

llvm::Value* FunctionEmitter::ReadArrayStorage(llvm::Value* array,
                                               ir::RegisterId reg,
                                               ArrayStorageField field) {
  auto* type = fixed_array_cache_type_;
  const auto index = static_cast<unsigned>(field);
  if (reg < fixed_arrays_.size() && fixed_arrays_[reg] != nullptr) {
    return builder_.CreateLoad(type->getElementType(index),
                               builder_.CreateStructGEP(type, fixed_arrays_[reg], index));
  }
  return LoadArrayStorageField(array, field);
}

std::array<llvm::Type*, 3> FunctionEmitter::ArrayStorageTypes() {
  return {builder_.getPtrTy(), builder_.getInt32Ty(), builder_.getInt64Ty()};
}

llvm::Value* FunctionEmitter::LoadArrayStorageField(llvm::Value* array, ArrayStorageField field) {
  using runtime::NativeMemoryLayout;
  constexpr std::array kOffsets{
      NativeMemoryLayout::kArrayData,
      NativeMemoryLayout::kObjectLength,
      NativeMemoryLayout::kArrayMutation,
  };
  const auto types = ArrayStorageTypes();
  const auto index = static_cast<unsigned>(field);
  return LoadMemory(types[index], ByteAddress(array, kOffsets.at(index)), MemoryRegion::HeapHeader);
}

void FunctionEmitter::EmitIndex(const ir::Instruction& instruction) {
  const auto reading = instruction.opcode != Opcode::SetIndex;
  const auto array_reg = reading ? instruction.lhs : instruction.dst;
  auto* array = Reference(array_reg);
  auto* index = Payload(reading ? instruction.rhs : instruction.lhs);
  if (!HasRangeProof(array_access_.in_bounds)) {
    CheckReference(array, array_reg);
    auto* length = ReadArrayStorage(array, array_reg, ArrayStorageField::Length);
    // 无符号比较同时拒绝负数与超过 uint32 长度域的索引，保留精确失败位置。
    Check(builder_.CreateICmpULT(index, builder_.CreateZExt(length, builder_.getInt64Ty())),
          ExecutionStatus::IndexOutOfBounds);
  }
  if (instruction.opcode == Opcode::CheckRecordIndex) {
    Store(instruction.dst, index, {.kind = Kind::Int, .name = frontend::kIntTypeName});
    return;
  }
  auto* data = ReadArrayStorage(array, array_reg, ArrayStorageField::Data);
  const auto& element = ArrayElement(instruction);
  const auto element_type = ElementValueType(program_, element);
  auto* storage = ElementStorage(element_type);
  // 越界检查或上游范围证明已保证访问在实际分配内，地址运算不会回绕。
  auto* address = builder_.CreateInBoundsGEP(storage, data, index);
  if (reading) {
    EmitIndexRead(instruction, address, element_type, storage);
  } else {
    auto value = LoadStoredValue(instruction.rhs);
    WriteElement(array, array_reg, address, element_type, storage, value);
    EmitWriteBarrier(array, value);
  }
}

void FunctionEmitter::EmitIndexRead(const ir::Instruction& instruction,
                                    llvm::Value* address,
                                    const SourceType& element_type,
                                    llvm::Type* storage) {
  const auto array_reg = instruction.lhs;
  const auto tagged = storage == NativeRecordType(module_.getContext());
  const auto& type = source_.value_types.at(instruction.dst);
  if (element_type.value_layout != nullptr && element_type.value_layout->slots.empty() &&
      !element_type.nullable) {
    Store(instruction.dst,
          llvm::Constant::getNullValue(ValueType(module_.getContext(), element_type)),
          element_type);
    return;
  }
  llvm::Value* value = nullptr;
  if (tagged) {
    value = ReadHeapValue(address, type);
  } else {
    auto* loaded = LoadMemory(storage, address, MemoryRegion::Elements);
    if (storage->isPointerTy() && !element_type.nullable) {
      // 构建中的引用槽只供初始化和 GC 使用；已交给脚本的数组满足元素的非空契约。
      // 使用实际元素布局，不能根据可能已擦除为 dynamic 的目标寄存器猜测空值形状。
      loaded->setMetadata(llvm::LLVMContext::MD_nonnull,
                          llvm::MDNode::get(module_.getContext(), {}));
    }
    if (storage == builder_.getInt64Ty() && array_reg < array_access_.element_bits.size()) {
      const auto bits = array_access_.element_bits[array_reg];
      if (bits != kUnknownArrayElementBits) {
        loaded->setMetadata(
            llvm::LLVMContext::MD_range,
            llvm::MDBuilder(module_.getContext())
                .createRange(llvm::APInt(std::numeric_limits<std::uint64_t>::digits, 0),
                             llvm::APInt(std::numeric_limits<std::uint64_t>::digits, bits + 1)));
      }
    }
    value = loaded;
    if (storage == builder_.getInt8Ty()) {
      value = builder_.CreateICmpNE(value, builder_.getInt8(0));
    }
  }
  Store(instruction.dst, value, tagged ? type : element_type);
}

void FunctionEmitter::EmitRecordField(const ir::Instruction& instruction) {
  const auto reading = instruction.opcode == Opcode::GetRecordField;
  const auto array_reg = reading ? instruction.lhs : instruction.dst;
  auto* array = Reference(array_reg);
  const auto record_reg = reading ? instruction.rhs : instruction.lhs;
  auto* record = Payload(record_reg);
  const auto& layout =
      program_.layouts.arrays.at(program_.layouts.array_types.at(instruction.array_type));
  auto* data = ReadArrayStorage(array, array_reg, ArrayStorageField::Data);
  // CheckRecordIndex 保存求值时的逻辑索引。资格证明保证借用期间没有结构修改或重入。
  auto* slot =
      builder_.CreateAdd(builder_.CreateMul(record, builder_.getInt64(layout.record_fields)),
                         builder_.getInt64(instruction.index));
  auto* address = builder_.CreateInBoundsGEP(builder_.getInt64Ty(), data, slot);
  const auto reg = reading ? instruction.dst : instruction.rhs;
  const auto& type = source_.value_types.at(reg);
  if (reading) {
    auto* storage = type.kind == Kind::Double ? builder_.getDoubleTy() : builder_.getInt64Ty();
    Store(reg, LoadMemory(storage, address, MemoryRegion::Elements), type);
  } else {
    auto* store = StoreMemory(Payload(reg), address, MemoryRegion::Elements);
    store->setMetadata(kNativeRecordFieldMetadata, llvm::MDNode::get(module_.getContext(), {}));
  }
}

void FunctionEmitter::UpdateArrayIntegerRange(llvm::Value* array,
                                              ir::RegisterId reg,
                                              llvm::Value* value) {
  // 范围证明只能减弱。同一数组读出的整数不会扩大当前范围。
  if (!range_preserving_array_writes_.empty() && !IsBorrowedEntry() &&
      range_preserving_array_writes_[instruction_index_] != 0) {
    return;
  }
  if (reg < array_access_.element_bits.size() &&
      array_access_.element_bits[reg] <= runtime::internal::kNonnegative31Mask) {
    return;
  }
  auto& context = module_.getContext();
  auto* invalidate = llvm::BasicBlock::Create(context, "array.range.invalidate", body_);
  auto* ready = llvm::BasicBlock::Create(context, "array.range.ready", body_);
  // 与 Heap 的写入契约一致。只由实际越界的值撤销证明，绝不把 Unknown 写回已知状态。
  auto* wide =
      builder_.CreateICmpUGT(value, builder_.getInt64(runtime::internal::kNonnegative31Mask));
  builder_.CreateCondBr(wide, invalidate, ready,
                        llvm::MDBuilder(context).createUnlikelyBranchWeights());
  builder_.SetInsertPoint(invalidate);
  auto* previous = LoadArrayIntegerRange(builder_, array);
  auto* signed_range =
      IntegerArrayRangeConstant(previous, runtime::internal::IntegerArrayRange::Signed32);
  auto* narrowed = builder_.CreateSExt(builder_.CreateTrunc(value, builder_.getInt32Ty()),
                                       builder_.getInt64Ty());
  auto* range = builder_.CreateSelect(
      builder_.CreateICmpEQ(narrowed, value),
      builder_.CreateBinaryIntrinsic(llvm::Intrinsic::umin, previous, signed_range),
      IntegerArrayRangeConstant(previous, runtime::internal::IntegerArrayRange::Unknown));
  StoreMemory(range, ByteAddress(array, runtime::NativeMemoryLayout::kArrayIntegerRange),
              MemoryRegion::ArrayIntegerRange);
  builder_.CreateBr(ready);
  builder_.SetInsertPoint(ready);
}

void FunctionEmitter::WriteElement(llvm::Value* array,
                                   ir::RegisterId array_reg,
                                   llvm::Value* address,
                                   const SourceType& element_type,
                                   llvm::Type* storage,
                                   StoredValue& stored) {
  if (element_type.value_layout != nullptr && element_type.value_layout->slots.empty() &&
      !element_type.nullable) {
    return;
  }
  if (storage == NativeRecordType(module_.getContext())) {
    WriteStoredValue(RecordAddress(address, MemoryRegion::Values), stored);
    return;
  }
  auto* value = ConvertValue(stored.value, *stored.type, element_type);
  if (storage == builder_.getInt8Ty()) {
    value = builder_.CreateZExt(value, storage);
  }
  StoreMemory(value, address, MemoryRegion::Elements);
  if (element_type.kind == Kind::Int && !element_type.nullable) {
    UpdateArrayIntegerRange(array, array_reg, value);
  }
}

void FunctionEmitter::EmitArrayBuiltin(const ir::Instruction& instruction, Builtin builtin) {
  using runtime::NativeMemoryLayout;
  auto* array = CheckedReference(instruction.lhs);
  if (builtin == Builtin::ArrayPop) {
    auto* length_address = ByteAddress(array, NativeMemoryLayout::kObjectLength);
    auto* length = LoadMemory(builder_.getInt32Ty(), length_address, MemoryRegion::HeapHeader);
    auto* pop = llvm::BasicBlock::Create(module_.getContext(), "array.pop", body_);
    auto* empty = llvm::BasicBlock::Create(module_.getContext(), "array.empty", body_);
    auto* done = llvm::BasicBlock::Create(module_.getContext(), "array.popped", body_);
    builder_.CreateCondBr(builder_.CreateICmpNE(length, builder_.getInt32(0)), pop, empty);

    builder_.SetInsertPoint(empty);
    Store(instruction.dst, builder_.getFalse(),
          {.kind = Kind::Null, .name = frontend::kNullTypeName});
    builder_.CreateBr(done);

    builder_.SetInsertPoint(pop);
    auto* last = builder_.CreateNUWSub(length, builder_.getInt32(1));
    auto* data = LoadArrayStorageField(array, ArrayStorageField::Data);
    const auto element = ElementValueType(program_, ArrayElement(instruction));
    auto* storage = ElementStorage(element);
    auto* address =
        builder_.CreateInBoundsGEP(storage, data, builder_.CreateZExt(last, builder_.getInt64Ty()));
    EmitIndexRead(instruction, address, element, storage);
    StoreMemory(last, length_address, MemoryRegion::HeapHeader);
    auto* mutation_address = ByteAddress(array, NativeMemoryLayout::kArrayMutation);
    auto* mutation = LoadMemory(builder_.getInt64Ty(), mutation_address, MemoryRegion::HeapHeader);
    StoreMemory(builder_.CreateAdd(mutation, builder_.getInt64(1)), mutation_address,
                MemoryRegion::HeapHeader);
    builder_.CreateBr(done);
    builder_.SetInsertPoint(done);
    return;
  }
  if (builtin == Builtin::ArrayClear) {
    auto* length_address = ByteAddress(array, NativeMemoryLayout::kObjectLength);
    auto* length = LoadMemory(builder_.getInt32Ty(), length_address, MemoryRegion::HeapHeader);
    auto* mutation_address = ByteAddress(array, NativeMemoryLayout::kArrayMutation);
    auto* mutation = LoadMemory(builder_.getInt64Ty(), mutation_address, MemoryRegion::HeapHeader);
    auto* changed = builder_.CreateZExt(builder_.CreateICmpNE(length, builder_.getInt32(0)),
                                        builder_.getInt64Ty());
    // GC 只扫描逻辑长度内的引用；清空保留缓冲区和整数域事实，仅非空数组使迭代失效。
    StoreMemory(builder_.getInt32(0), length_address, MemoryRegion::HeapHeader);
    StoreMemory(builder_.CreateAdd(mutation, changed), mutation_address, MemoryRegion::HeapHeader);
    Store(instruction.dst, builder_.getFalse(),
          {.kind = Kind::Null, .name = frontend::kNullTypeName});
    return;
  }
  if (builtin == Builtin::ArrayCheckMutation) {
    auto* mutation = ReadArrayStorage(array, instruction.lhs, ArrayStorageField::Mutation);
    Check(builder_.CreateICmpEQ(mutation, Payload(instruction.lhs + 1)),
          ExecutionStatus::ConcurrentModification);
    Store(instruction.dst, builder_.getFalse(),
          {.kind = Kind::Null, .name = frontend::kNullTypeName});
    return;
  }
  if (builtin != Builtin::ArrayPush) {
    llvm::Value* value = nullptr;
    if (builtin == Builtin::ArrayCapacity) {
      value =
          LoadMemory(builder_.getInt32Ty(), ByteAddress(array, NativeMemoryLayout::kArrayCapacity),
                     MemoryRegion::HeapHeader);
    } else {
      value = ReadArrayStorage(array, instruction.lhs,
                               builtin == Builtin::ArrayMutation ? ArrayStorageField::Mutation
                                                                 : ArrayStorageField::Length);
    }
    Store(instruction.dst, builder_.CreateZExtOrTrunc(value, builder_.getInt64Ty()),
          {.kind = Kind::Int, .name = frontend::kIntTypeName});
    return;
  }
  auto* length_address = ByteAddress(array, NativeMemoryLayout::kObjectLength);
  auto* length = LoadMemory(builder_.getInt32Ty(), length_address, MemoryRegion::HeapHeader);
  const auto reserved = HasRangeProof(array_access_.reserved_pushes);
  auto* append = llvm::BasicBlock::Create(module_.getContext(), "array.append", body_);
  auto* done = llvm::BasicBlock::Create(module_.getContext(), "array.done", body_);
  const auto reg = instruction.lhs + 1;
  if (reserved) {
    builder_.CreateBr(append);
  } else {
    auto* capacity =
        LoadMemory(builder_.getInt32Ty(), ByteAddress(array, NativeMemoryLayout::kArrayCapacity),
                   MemoryRegion::HeapHeader);
    auto* grow = llvm::BasicBlock::Create(module_.getContext(), "array.grow", body_);
    builder_.CreateCondBr(builder_.CreateICmpULT(length, capacity), append, grow);
    builder_.SetInsertPoint(grow);
    // 只有扩容路径进入运行时；轮询可能改变数组，完整 push 必须重新读取当前长度。
    PrepareErasedArguments(instruction);
    PrepareInlineRuntimeCall();
    EmitRuntimeBuiltin(instruction);
    PollAfterRuntimeCall();
    builder_.CreateBr(done);
  }
  builder_.SetInsertPoint(append);
  // 容量充足的分支没有运行时调用，元素缓冲区只在当前执行片段内借用。
  auto* data = LoadMemory(builder_.getPtrTy(), ByteAddress(array, NativeMemoryLayout::kArrayData),
                          MemoryRegion::HeapHeader);
  const auto& element = ArrayElement(instruction);
  const auto element_type = ElementValueType(program_, element);
  auto* storage = ElementStorage(element_type);
  auto* address = builder_.CreateGEP(
      storage, data, builder_.CreateZExt(length, builder_.getInt64Ty()), "array.element");
  auto value = LoadStoredValue(reg);
  WriteElement(array, instruction.lhs, address, element_type, storage, value);
  auto* next_length = builder_.CreateNUWAdd(length, builder_.getInt32(1));
  StoreMemory(next_length, length_address, MemoryRegion::HeapHeader);
  auto* mutation_address = ByteAddress(array, NativeMemoryLayout::kArrayMutation);
  auto* mutation = LoadMemory(builder_.getInt64Ty(), mutation_address, MemoryRegion::HeapHeader);
  StoreMemory(builder_.CreateAdd(mutation, builder_.getInt64(1)), mutation_address,
              MemoryRegion::HeapHeader);
  EmitWriteBarrier(array, value);
  Store(instruction.dst, builder_.CreateZExt(next_length, builder_.getInt64Ty()),
        {.kind = Kind::Int, .name = frontend::kIntTypeName});
  builder_.CreateBr(done);
  builder_.SetInsertPoint(done);
}

void FunctionEmitter::EmitReservedArrayCopy(const ReservedArrayCopy& copy,
                                            llvm::BasicBlock* header) {
  using runtime::NativeMemoryLayout;
  const auto chunk = BeginArrayLoopChunk(copy.counter, copy.bound, header);
  auto* index = chunk.first;
  auto* end = chunk.end;
  auto* transfer = llvm::BasicBlock::Create(module_.getContext(), "array.copy.transfer", body_);
  auto* source = copy.source_global ? ReadHeapValue(GlobalValueAddress(*copy.source_global),
                                                    source_.value_types[copy.source])
                                    : Payload(copy.source);
  auto* destination = Payload(copy.destination);
  auto* length = LoadArrayStorageField(source, ArrayStorageField::Length);
  auto* source_ready =
      builder_.CreateICmpULE(end, builder_.CreateZExt(length, builder_.getInt64Ty()));
  builder_.CreateCondBr(source_ready, transfer, header);
  builder_.SetInsertPoint(transfer);
  auto* count = builder_.CreateSub(end, index);
  auto* destination_length = LoadArrayStorageField(destination, ArrayStorageField::Length);
  auto* destination_data = LoadArrayStorageField(destination, ArrayStorageField::Data);
  auto* source_data = LoadArrayStorageField(source, ArrayStorageField::Data);
  auto* output = builder_.CreateGEP(builder_.getInt64Ty(), destination_data,
                                    builder_.CreateZExt(destination_length, builder_.getInt64Ty()));
  auto* input = builder_.CreateGEP(builder_.getInt64Ty(), source_data, index);
  constexpr auto kIntegerSize = sizeof(std::int64_t);
  builder_.CreateMemCpy(output, llvm::Align(kIntegerSize), input, llvm::Align(kIntegerSize),
                        builder_.CreateMul(count, builder_.getInt64(kIntegerSize)));
  auto* length_address = ByteAddress(destination, NativeMemoryLayout::kObjectLength);
  StoreMemory(
      builder_.CreateNUWAdd(destination_length, builder_.CreateTrunc(count, builder_.getInt32Ty())),
      length_address, MemoryRegion::HeapHeader);
  auto* mutation = LoadArrayStorageField(destination, ArrayStorageField::Mutation);
  StoreMemory(builder_.CreateAdd(mutation, count),
              ByteAddress(destination, NativeMemoryLayout::kArrayMutation),
              MemoryRegion::HeapHeader);
  auto* range = builder_.CreateBinaryIntrinsic(llvm::Intrinsic::umin,
                                               LoadArrayIntegerRange(builder_, destination),
                                               LoadArrayIntegerRange(builder_, source));
  StoreMemory(range, ByteAddress(destination, NativeMemoryLayout::kArrayIntegerRange),
              MemoryRegion::ArrayIntegerRange);
  CommitArrayLoopChunk(copy.counter, end, copy.backedge);
}

}  // namespace vela::compiler::native
