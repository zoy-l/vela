#include "compiler/native/native_values.h"
#include "base/callable.h"
#include "compiler/native/call_targets.h"
#include "compiler/native/compile_options.h"
#include "compiler/native/function_emitter.h"
#include "compiler/native/struct_values.h"
#include "runtime/native/native_symbols.h"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include <llvm/ADT/ArrayRef.h>
#include <llvm/IR/Attributes.h>
#include <llvm/IR/BasicBlock.h>
#include <llvm/IR/Constants.h>
#include <llvm/IR/DerivedTypes.h>
#include <llvm/IR/Function.h>
#include <llvm/IR/GlobalValue.h>
#include <llvm/IR/GlobalVariable.h>
#include <llvm/IR/InstrTypes.h>
#include <llvm/IR/Instructions.h>
#include <llvm/IR/Intrinsics.h>
#include <llvm/IR/LLVMContext.h>
#include <llvm/IR/MDBuilder.h>
#include <llvm/IR/Metadata.h>
#include <llvm/IR/Module.h>
#include <llvm/IR/Type.h>
#include <llvm/Support/AtomicOrdering.h>
#include <llvm/Support/Casting.h>
#include <llvm/Support/ModRef.h>
#include <yyjson.h>

#include "base/builtin.h"
#include "base/execution_limits.h"
#include "base/execution_status.h"
#include "base/native_program_mode.h"
#include "base/opcode.h"
#include "base/reflection.h"
#include "compiler/frontend/typing/semantic_model.h"
#include "compiler/ir/analysis.h"
#include "compiler/ir/ir.h"
#include "compiler/native/integer_loop_optimizer.h"
#include "compiler/native/memory_regions.h"
#include "runtime/heap/array_storage.h"
#include "runtime/heap/field_storage.h"
#include "runtime/heap/instance_storage.h"
#include "runtime/native/native_abi.h"
#include "runtime/native/native_control.h"
#include "runtime/native/native_function.h"
#include "runtime/native/native_image.h"
#include "runtime/native/native_json_materialization.h"
#include "runtime/native/native_memory_layout.h"
#include "runtime/value/object.h"
#include "runtime/value/value.h"

namespace vela::compiler::native {

void MarkHeapAllocation(llvm::Function& function) {
  function.addRetAttr(llvm::Attribute::NoAlias);
  function.addRetAttr(llvm::Attribute::getWithDereferenceableOrNullBytes(
      function.getContext(), sizeof(runtime::HeapObject)));
}

void SetTypedArguments(llvm::Function& entry, const ir::Function& source) {
  // 类型化内部调用的结果独占调用者暂存槽，地址仅在同步 ABI 调用内借用。
  const auto result = static_cast<unsigned>(entry.arg_size() - 1);
  entry.addParamAttr(result, llvm::Attribute::NoAlias);
  entry.addParamAttr(
      result, llvm::Attribute::getWithCaptureInfo(entry.getContext(), llvm::CaptureInfo::none()));
  for (std::size_t parameter = 0; parameter < source.parameter_count; ++parameter) {
    const auto& type = source.value_types[parameter];
    if (IsRequiredReference(type)) {
      entry.addParamAttr(static_cast<unsigned>(parameter + 1), llvm::Attribute::NonNull);
    }
  }
}

llvm::Value* HasNativeStackBudget(Builder& builder,
                                  NativeStackState stack,
                                  NativeStackReservation reservation) {
  auto* word = builder.getInt64Ty();
  auto* limit = builder.CreateLoad(word, stack.limit_address);
  MarkInvariant(*limit);
  auto* position = builder.CreateIntrinsic(llvm::Intrinsic::frameaddress, {builder.getPtrTy()},
                                           {builder.getInt32(0)});
  auto* stack_available =
      builder.CreateICmpUGT(builder.CreatePtrToInt(position, word),
                            builder.CreateAdd(limit, builder.getInt64(reservation.bytes)));
  auto* depth_available = builder.CreateICmpULT(
      stack.depth, builder.getInt64(kMaxCallFrames - reservation.additional_frames));
  return builder.CreateAnd(depth_available, stack_available);
}

llvm::Value* NativeRequestAddress(Builder& builder, llvm::Value* control) {
  auto* address = builder.CreateConstGEP1_64(builder.getInt8Ty(), control,
                                             offsetof(runtime::NativeControlState, requests));
  auto* requests_address = builder.CreateLoad(builder.getPtrTy(), address);
  // Isolate 在线程执行期间持有固定请求字地址；每次探测仍需原子读取其值。
  MarkInvariant(*requests_address);
  return requests_address;
}

llvm::Value* LoadNativeRequestBits(Builder& builder, llvm::Value* requests_address) {
  auto& context = builder.getContext();
  auto* byte = builder.getInt8Ty();
  auto* external = builder.CreateConstGEP1_64(byte, requests_address,
                                              offsetof(runtime::NativeSafepointRequests, external));
  auto* requests = builder.CreateLoad(byte, external);
  auto* request_tag = llvm::MDNode::get(context, {});
  auto* ready_tag = llvm::MDNode::get(context, llvm::ConstantAsMetadata::get(builder.getInt8(0)));
  requests->setMetadata(kNativePollRequestMetadata, request_tag);
  requests->setMetadata(kNativePollReadyStateMetadata, ready_tag);
  // 慢路径用 acquire 消费请求；零值探测不读取跨线程发布的数据。
  requests->setAtomic(llvm::AtomicOrdering::Monotonic);
  auto* local_address = builder.CreateConstGEP1_64(
      byte, requests_address, offsetof(runtime::NativeSafepointRequests, owner));
  auto* local = builder.CreateLoad(byte, local_address);
  local->setAtomic(llvm::AtomicOrdering::Monotonic);
  local->setMetadata(kNativePollRequestMetadata, request_tag);
  local->setMetadata(kNativePollReadyStateMetadata, ready_tag);
  return builder.CreateOr(requests, local);
}

llvm::Value* LoadNativeRequests(Builder& builder, llvm::Value* control) {
  return LoadNativeRequestBits(builder, NativeRequestAddress(builder, control));
}

llvm::Value* LoadArrayIntegerRange(Builder& builder, llvm::Value* array) {
  auto* address = builder.CreateConstGEP1_64(builder.getInt8Ty(), array,
                                             runtime::NativeMemoryLayout::kArrayIntegerRange);
  auto* range = builder.CreateLoad(
      builder.getIntNTy(runtime::NativeMemoryLayout::kArrayIntegerRangeBits), address);
  range->setMetadata(llvm::LLVMContext::MD_tbaa,
                     NativeMemoryTag(builder.getContext(), MemoryRegion::ArrayIntegerRange));
  return range;
}

llvm::ConstantInt* IntegerArrayRangeConstant(llvm::Value* range,
                                             runtime::internal::IntegerArrayRange value) {
  return llvm::ConstantInt::get(llvm::cast<llvm::IntegerType>(range->getType()),
                                static_cast<unsigned>(value));
}

llvm::Value* IsNonnegative31Range(Builder& builder, llvm::Value* range) {
  return builder.CreateICmpEQ(
      range, IntegerArrayRangeConstant(range, runtime::internal::IntegerArrayRange::Nonnegative31));
}

llvm::Value* HasNonnegative31ArrayRange(Builder& builder, llvm::Value* array) {
  return IsNonnegative31Range(builder, LoadArrayIntegerRange(builder, array));
}

llvm::Value* CanSumNonnegative31Array(llvm::Value* array, Builder& builder, llvm::Value* initial) {
  auto* narrow = HasNonnegative31ArrayRange(builder, array);
  auto* safe_initial =
      builder.CreateICmpULE(initial, builder.getInt64(runtime::internal::kNonnegative31Mask));
  // uint32 长度加一个同域初值的所有非负前缀均落在 int64 范围内。
  return builder.CreateAnd(narrow, safe_initial);
}

std::optional<llvm::CmpInst::Predicate> IntegerComparison(Opcode opcode) {
  switch (opcode) {
    case Opcode::EqualInt:
      return llvm::CmpInst::ICMP_EQ;
    case Opcode::NotEqualInt:
      return llvm::CmpInst::ICMP_NE;
    case Opcode::LessInt:
      return llvm::CmpInst::ICMP_SLT;
    case Opcode::LessEqualInt:
      return llvm::CmpInst::ICMP_SLE;
    case Opcode::GreaterInt:
      return llvm::CmpInst::ICMP_SGT;
    case Opcode::GreaterEqualInt:
      return llvm::CmpInst::ICMP_SGE;
    default:
      return std::nullopt;
  }
}

void AssumeNonNull(Builder& builder, llvm::Value* value, const SourceType& type) {
  if (IsRequiredReference(type)) {
    // 已验证入口、成功返回和已初始化全局共享非空契约。字节对象头在借用期内
    // 固定可读；明确大小和对齐，允许将不可变长度读取移出逐元素检查分支。
    if (type.kind == Kind::ByteArray || type.kind == Kind::ByteData) {
      builder.CreateAssumption({
          llvm::OperandBundleDef(
              "dereferenceable",
              llvm::ArrayRef<llvm::Value*>{value, builder.getInt64(sizeof(runtime::HeapObject))}),
          llvm::OperandBundleDef(
              "align",
              llvm::ArrayRef<llvm::Value*>{value, builder.getInt64(alignof(runtime::HeapObject))}),
      });
    } else {
      builder.CreateAssumption(builder.CreateIsNotNull(value));
    }
  }
}

llvm::Value* LoadProgramData(Builder& builder, llvm::Value* execution) {
  using runtime::NativeMemoryLayout;
  auto* data_address = builder.CreateConstGEP1_64(builder.getInt8Ty(), execution,
                                                  NativeMemoryLayout::kExecutionProgram);
  auto* data = builder.CreateLoad(builder.getPtrTy(), data_address);
  data->setMetadata(llvm::LLVMContext::MD_tbaa,
                    NativeMemoryTag(builder.getContext(), MemoryRegion::Execution));
  return data;
}

llvm::Value* LoadProgramImage(Builder& builder, llvm::Value* execution) {
  auto* data = LoadProgramData(builder, execution);
  auto* address = builder.CreateConstGEP1_64(builder.getInt8Ty(), data,
                                             runtime::NativeMemoryLayout::kProgramImage);
  return builder.CreateLoad(builder.getPtrTy(), address);
}

llvm::LoadInst* LoadInstanceStorage(Builder& builder, llvm::Value* object) {
  auto* address = builder.CreateConstInBoundsGEP1_64(
      builder.getInt8Ty(), object, runtime::NativeMemoryLayout::kObjectNativePayload);
  auto* storage = builder.CreateLoad(builder.getPtrTy(), address);
  storage->setMetadata(llvm::LLVMContext::MD_tbaa,
                       NativeMemoryTag(builder.getContext(), MemoryRegion::HeapHeader));
  return storage;
}

llvm::LoadInst* LoadInstanceUnready(Builder& builder, llvm::Value* storage) {
  auto* address = builder.CreateConstInBoundsGEP1_64(builder.getInt8Ty(), storage,
                                                     offsetof(runtime::InstanceStorage, unready));
  auto* unready = builder.CreateLoad(builder.getInt32Ty(), address);
  unready->setMetadata(llvm::LLVMContext::MD_tbaa,
                       NativeMemoryTag(builder.getContext(), MemoryRegion::InstanceHeader));
  return unready;
}

llvm::LoadInst* LoadObjectFieldOffset(Builder& builder, llvm::Value* object) {
  auto* address = builder.CreateConstGEP1_64(builder.getInt8Ty(), object,
                                             runtime::NativeMemoryLayout::kObjectInlineFieldOffset);
  auto* offset = builder.CreateLoad(builder.getInt8Ty(), address);
  offset->setMetadata(llvm::LLVMContext::MD_tbaa,
                      NativeMemoryTag(builder.getContext(), MemoryRegion::HeapHeader));
  MarkInvariant(*offset);
  return offset;
}

llvm::Value* LoadInlineObjectFields(Builder& builder, llvm::Value* object) {
  auto* offset = LoadObjectFieldOffset(builder, object);
  return builder.CreateInBoundsGEP(builder.getInt8Ty(), object,
                                   builder.CreateZExt(offset, builder.getInt64Ty()));
}

namespace {

llvm::Value* ObjectFieldKinds(Builder& builder, llvm::Value* fields, llvm::LoadInst& count) {
  auto* offset = builder.CreateMul(builder.CreateZExt(&count, builder.getInt64Ty()),
                                   builder.getInt64(runtime::FieldStorage::kPayloadBytes));
  return builder.CreateGEP(builder.getInt8Ty(), fields, offset);
}

}  // namespace

llvm::LoadInst* LoadInlineObjectFieldCount(Builder& builder, llvm::Value* object) {
  auto* address = builder.CreateConstGEP1_64(builder.getInt8Ty(), object,
                                             runtime::NativeMemoryLayout::kObjectFieldCount);
  auto* count = builder.CreateLoad(builder.getInt32Ty(), address);
  count->setMetadata(llvm::LLVMContext::MD_tbaa,
                     NativeMemoryTag(builder.getContext(), MemoryRegion::HeapHeader));
  MarkInvariant(*count);
  return count;
}

NativeObjectFields LoadInlineObjectFieldStorage(Builder& builder, llvm::Value* object) {
  auto* fields = LoadInlineObjectFields(builder, object);
  auto* count = LoadInlineObjectFieldCount(builder, object);
  return {.payloads = fields, .kinds = ObjectFieldKinds(builder, fields, *count)};
}

NativeObjectFields LoadObjectFields(Builder& builder, llvm::Value* object, NativeProgramMode mode) {
  using runtime::NativeMemoryLayout;
  const auto address = [&](llvm::Value* base, std::size_t offset) {
    return builder.CreateConstGEP1_64(builder.getInt8Ty(), base, offset);
  };
  auto* inline_count = address(object, NativeMemoryLayout::kObjectFieldCount);
  llvm::Value* fields = address(object, NativeMemoryLayout::kInlineObjectFields);
  llvm::LoadInst* count = nullptr;
  if (mode == NativeProgramMode::Closed) {
    count = LoadInlineObjectFieldCount(builder, object);
  } else {
    auto* field_offset = LoadObjectFieldOffset(builder, object);
    // 混合表示的选择尚未确认 reloadable；内联首字段与该载荷槽重叠，不能添加 header TBAA。
    auto* payload = builder.CreateLoad(builder.getPtrTy(), fields);
    // 调用方已建立普通脚本实例契约，不含宿主对象或 callable 环境。
    // 此时 native_payload 仅在可重载实例中持有字段块；从物理存储读取字段数也支持派生类。
    auto* indirect = builder.CreateICmpEQ(field_offset, builder.getInt8(0));
    fields =
        builder.CreateSelect(indirect, address(payload, sizeof(runtime::InstanceStorage)), fields);
    auto* count_address = builder.CreateSelect(
        indirect, address(payload, offsetof(runtime::InstanceStorage, count)), inline_count);
    // 选择后的地址可属于任一区域，不能附加互斥的 header 标签。
    count = builder.CreateLoad(builder.getInt32Ty(), count_address);
  }
  return {.payloads = fields, .kinds = ObjectFieldKinds(builder, fields, *count)};
}

llvm::Constant* EmitConstantTable(llvm::Module& module,
                                  llvm::StructType* table,
                                  llvm::Type* element,
                                  llvm::ArrayRef<llvm::Constant*> values,
                                  const std::string& name) {
  auto& context = module.getContext();
  llvm::Constant* data = llvm::ConstantPointerNull::get(llvm::PointerType::getUnqual(context));
  if (!values.empty()) {
    auto* type = llvm::ArrayType::get(element, values.size());
    auto* contents = llvm::ConstantArray::get(type, values);
    auto* global = new llvm::GlobalVariable(module, type, true, llvm::GlobalValue::PrivateLinkage,
                                            contents, name);
    // 描述表按值消费，没有地址身份；允许 LLVM 合并泛型实例产生的相同不可变表。
    global->setUnnamedAddr(llvm::GlobalValue::UnnamedAddr::Global);
    data = global;
  }
  return llvm::ConstantStruct::get(
      table, {data, llvm::ConstantInt::get(llvm::Type::getInt64Ty(context), values.size())});
}

bool IsScalar(const SourceType& type) {
  return type.kind == Kind::Int || type.kind == Kind::Enum || type.kind == Kind::Double ||
         type.kind == Kind::Bool || type.kind == Kind::Null || type.kind == Kind::Void ||
         type.kind == Kind::Never;
}

bool IsReferenceKind(Kind kind) {
  return kind != Kind::Invalid && kind != Kind::Dynamic && !IsScalar({.kind = kind, .name = {}});
}

bool IsRequiredReference(const SourceType& type) {
  return type.value_layout == nullptr && IsReferenceKind(type.kind) && !type.nullable;
}

bool HasValidity(const SourceType& type) {
  return type.nullable && (IsScalar(type) || type.value_layout != nullptr) &&
         type.kind != Kind::Null && type.kind != Kind::Void;
}

llvm::StructType* NativeRecordType(llvm::LLVMContext& context) {
  return llvm::StructType::get(llvm::Type::getInt64Ty(context), llvm::Type::getInt8Ty(context),
                               llvm::Type::getInt8Ty(context), llvm::Type::getInt16Ty(context),
                               llvm::Type::getInt32Ty(context));
}

llvm::StructType* NativeImportType(llvm::LLVMContext& context) {
  return llvm::StructType::get(llvm::PointerType::getUnqual(context),
                               llvm::Type::getInt8Ty(context), llvm::Type::getInt8Ty(context));
}

llvm::Value* LoadImport(Builder& builder,
                        llvm::Value* execution,
                        std::uint32_t function,
                        NativeCodePlacement placement) {
  using runtime::NativeFunction;
  auto* data = LoadProgramData(builder, execution);
  auto* imports = builder.CreateLoad(
      builder.getPtrTy(), builder.CreateConstGEP1_64(builder.getInt8Ty(), data,
                                                     runtime::NativeMemoryLayout::kProgramImports));
  MarkInvariant(*imports);
  auto* entry = builder.CreateLoad(
      builder.getPtrTy(), builder.CreateConstGEP1_64(builder.getPtrTy(), imports, function));
  MarkInvariant(*entry);
  auto address = [&](std::size_t offset) {
    return builder.CreateConstGEP1_64(builder.getInt8Ty(), entry, offset);
  };
  const auto slot_offset = placement == NativeCodePlacement::Linked
                               ? offsetof(NativeFunction::AotEntry, unscoped_slot)
                               : offsetof(NativeFunction::AotEntry, slot);
  const auto kind_offset = placement == NativeCodePlacement::Linked
                               ? offsetof(NativeFunction::AotEntry, unscoped_kind)
                               : offsetof(NativeFunction::AotEntry, kind);
  auto* slot = builder.CreateLoad(builder.getPtrTy(), address(slot_offset));
  auto* kind = builder.CreateLoad(builder.getInt8Ty(), address(kind_offset));
  auto* intrinsic = builder.CreateLoad(builder.getInt8Ty(),
                                       address(offsetof(NativeFunction::AotEntry, intrinsic)));
  // 槽类型只在此擦除，循环内只传实际入口和由 C++ 签名确定的调用约定。
  auto* target = builder.CreateLoad(builder.getPtrTy(), slot);
  llvm::Value* result = llvm::PoisonValue::get(NativeImportType(builder.getContext()));
  result = builder.CreateInsertValue(result, target, 0);
  result = builder.CreateInsertValue(result, kind, 1);
  return builder.CreateInsertValue(result, intrinsic, 2);
}

llvm::Type* PayloadType(llvm::LLVMContext& context, Kind kind) {
  if (kind == Kind::Double) {
    return llvm::Type::getDoubleTy(context);
  }
  if (kind == Kind::Dynamic) {
    return NativeRecordType(context);
  }
  if (IsReferenceKind(kind)) {
    return llvm::PointerType::getUnqual(context);
  }
  return kind == Kind::Bool || kind == Kind::Null || kind == Kind::Void
             ? llvm::Type::getInt1Ty(context)
             : llvm::Type::getInt64Ty(context);
}

llvm::Type* ValueType(llvm::LLVMContext& context, const SourceType& type) {
  auto* payload = PayloadType(context, type.kind);
  if (type.value_layout != nullptr) {
    std::vector<llvm::Type*> slots;
    slots.reserve(type.value_layout->slots.size());
    for (const auto& slot : type.value_layout->slots) {
      slots.push_back(ValueType(context, slot));
    }
    payload = llvm::StructType::get(context, slots);
  }
  return HasValidity(type) ? llvm::StructType::get(llvm::Type::getInt1Ty(context), payload)
                           : payload;
}

llvm::ConstantInt* Status(Builder& builder, ExecutionStatus status) {
  return builder.getInt8(static_cast<std::uint8_t>(status));
}

llvm::Type* NativeWideResultType(const llvm::Module& module) {
  auto& context = module.getContext();
  const auto& target = module.getTargetTriple();
  if (target.isOSWindows() && target.getArch() == llvm::Triple::x86_64) {
    return llvm::FixedVectorType::get(llvm::Type::getInt64Ty(context), 2);
  }
  return llvm::Type::getInt128Ty(context);
}

llvm::Value* EncodeNullaryResult(Builder& builder, llvm::Value* record, llvm::Value* status) {
  auto* metadata = builder.CreateOr(
      builder.CreateZExt(builder.CreateExtractValue(record, 1), builder.getInt64Ty()),
      builder.CreateShl(builder.CreateZExt(status, builder.getInt64Ty()),
                        runtime::kNativeNullaryKindBits));
  auto* packed = builder.CreateOr(
      builder.CreateZExt(builder.CreateExtractValue(record, 0), builder.getInt128Ty()),
      builder.CreateShl(builder.CreateZExt(metadata, builder.getInt128Ty()),
                        runtime::kNativeNullaryPayloadBits));
  return builder.CreateBitCast(packed,
                               NativeWideResultType(*builder.GetInsertBlock()->getModule()));
}

namespace {
void ReturnWrapperFailure(Builder& builder, llvm::Function& function, llvm::Value* status) {
  builder.CreateRet(function.getReturnType() == builder.getInt8Ty()
                        ? status
                        : EncodeNullaryResult(
                              builder,
                              llvm::Constant::getNullValue(NativeRecordType(builder.getContext())),
                              status));
}
}  // namespace

void ReturnOnFailure(Builder& builder, llvm::Function& function, llvm::Value* status) {
  auto& context = function.getContext();
  auto* returned = llvm::BasicBlock::Create(context, "returned", &function);
  auto* failed = llvm::BasicBlock::Create(context, "failed", &function);
  builder.CreateCondBr(builder.CreateICmpEQ(status, Status(builder, ExecutionStatus::Returned)),
                       returned, failed);
  Builder failure(failed);
  ReturnWrapperFailure(failure, function, status);
  builder.SetInsertPoint(returned);
}

std::uint8_t NativeKind(Kind kind) {
  using runtime::NativeValueKind;
  switch (kind) {
    case Kind::Bool:
      return static_cast<std::uint8_t>(NativeValueKind::Boolean);
    case Kind::Int:
    case Kind::Enum:
      return static_cast<std::uint8_t>(NativeValueKind::Integer);
    case Kind::Double:
      return static_cast<std::uint8_t>(NativeValueKind::Double);
    case Kind::String:
      return static_cast<std::uint8_t>(NativeValueKind::String);
    default:
      return static_cast<std::uint8_t>(IsReferenceKind(kind) ? NativeValueKind::Object
                                                             : NativeValueKind::Null);
  }
}

llvm::Value* IsPresent(Builder& builder, llvm::Value* value, const SourceType& type) {
  if (HasValidity(type)) {
    return builder.CreateExtractValue(value, 0);
  }
  if (type.kind == Kind::Dynamic) {
    return builder.CreateICmpNE(builder.CreateExtractValue(value, 1),
                                builder.getInt8(NativeKind(Kind::Null)));
  }
  if (IsReferenceKind(type.kind)) {
    return type.nullable ? builder.CreateIsNotNull(value) : builder.getTrue();
  }
  return builder.getInt1(type.kind != Kind::Null && type.kind != Kind::Void);
}

llvm::Value* PayloadOf(Builder& builder, llvm::Value* value, const SourceType& type) {
  return HasValidity(type) ? builder.CreateExtractValue(value, 1) : value;
}

llvm::Value* MakeOptional(Builder& builder,
                          llvm::Value* present,
                          llvm::Value* payload,
                          const SourceType& type) {
  auto* result = builder.CreateInsertValue(
      llvm::PoisonValue::get(ValueType(builder.getContext(), type)), present, 0);
  return builder.CreateInsertValue(result, payload, 1);
}

void MarkInvariant(llvm::LoadInst& load) {
  load.setMetadata(llvm::LLVMContext::MD_invariant_load, llvm::MDNode::get(load.getContext(), {}));
}

llvm::Value* EncodeValue(Builder& builder, llvm::Value* value, const SourceType& type) {
  auto* representation = NativeRecordType(builder.getContext());
  llvm::Value* record = llvm::Constant::getNullValue(representation);
  if (type.kind == Kind::Null || type.kind == Kind::Void) {
    return record;
  }
  llvm::Value* bits = nullptr;
  llvm::Value* kind = nullptr;
  if (type.kind == Kind::Dynamic) {
    bits = builder.CreateExtractValue(value, 0);
    kind = builder.CreateExtractValue(value, 1);
  } else {
    auto* payload = PayloadOf(builder, value, type);
    if (IsReferenceKind(type.kind)) {
      bits = builder.CreatePtrToInt(payload, builder.getInt64Ty());
    } else if (type.kind == Kind::Double) {
      bits = builder.CreateBitCast(payload, builder.getInt64Ty());
    } else if (type.kind == Kind::Bool) {
      bits = builder.CreateZExt(payload, builder.getInt64Ty());
    } else {
      bits = payload;
    }
    auto* present = IsPresent(builder, value, type);
    bits = builder.CreateSelect(present, bits, builder.getInt64(0));
    kind = builder.CreateSelect(present, builder.getInt8(NativeKind(type.kind)),
                                builder.getInt8(NativeKind(Kind::Null)));
  }
  record = builder.CreateInsertValue(record, bits, 0);
  return builder.CreateInsertValue(record, kind, 1);
}

llvm::Value* DecodeValue(Builder& builder, llvm::Value* record, const SourceType& type) {
  if (type.value_layout != nullptr) {
    return UnboxStructValue(builder, record, type);
  }
  if (type.kind == Kind::Dynamic) {
    return record;
  }
  if (type.kind == Kind::Null || type.kind == Kind::Void) {
    return builder.getFalse();
  }
  auto* bits = builder.CreateExtractValue(record, 0);
  auto* present = builder.CreateICmpNE(builder.CreateExtractValue(record, 1),
                                       builder.getInt8(NativeKind(Kind::Null)));
  llvm::Value* payload = bits;
  if (IsReferenceKind(type.kind)) {
    payload = builder.CreateIntToPtr(bits, builder.getPtrTy());
    return builder.CreateSelect(present, payload,
                                llvm::ConstantPointerNull::get(builder.getPtrTy()));
  }
  if (type.kind == Kind::Double) {
    payload = builder.CreateBitCast(bits, builder.getDoubleTy());
  } else if (type.kind == Kind::Bool) {
    payload = builder.CreateICmpNE(bits, builder.getInt64(0));
  }
  if (!HasValidity(type)) {
    return payload;
  }
  return MakeOptional(builder, present, payload, type);
}

llvm::Value* Convert(Builder& builder,
                     llvm::Value* value,
                     const SourceType& source,
                     const SourceType& target) {
  if (target.kind == Kind::Dynamic) {
    return EncodeValue(builder, value, source);
  }
  if (source.kind == Kind::Dynamic) {
    return DecodeValue(builder, value, target);
  }
  if (source.kind == Kind::Null || source.kind == Kind::Void) {
    return llvm::Constant::getNullValue(ValueType(builder.getContext(), target));
  }
  auto* payload = PayloadOf(builder, value, source);
  if (!HasValidity(target)) {
    return payload;
  }
  auto* present = IsPresent(builder, value, source);
  return MakeOptional(builder, present, payload, target);
}

void EmitExecutionBoundary(Builder& builder) {
  using runtime::NativeMemoryLayout;
  auto& context = builder.getContext();
  auto* function = builder.GetInsertBlock()->getParent();
  auto* execution = function->getArg(0);
  auto* valid = llvm::BasicBlock::Create(context, "execution.valid", function);
  auto* invalid = llvm::BasicBlock::Create(context, "execution.invalid", function);
  builder.CreateCondBr(builder.CreateIsNotNull(execution), valid, invalid,
                       llvm::MDBuilder(context).createLikelyBranchWeights());
  builder.SetInsertPoint(invalid);
  ReturnWrapperFailure(builder, *function, Status(builder, ExecutionStatus::InvalidIsolate));
  builder.SetInsertPoint(valid);
  auto address = [&](std::size_t offset) {
    return builder.CreateConstGEP1_64(builder.getInt8Ty(), execution, offset);
  };
  // 构造时确定的线程栈状态只在真实入口验证，内部 typed 调用复用此契约。
  auto* stack_status =
      builder.CreateLoad(builder.getInt8Ty(), address(NativeMemoryLayout::kExecutionStackStatus));
  MarkInvariant(*stack_status);
  ReturnOnFailure(builder, *function, stack_status);
  auto* first = llvm::BasicBlock::Create(context, "execution.first", function);
  auto* ready = llvm::BasicBlock::Create(context, "execution.ready", function);
  auto* depth =
      builder.CreateLoad(builder.getInt64Ty(), address(NativeMemoryLayout::kExecutionDepth));
  auto* base_depth =
      builder.CreateLoad(builder.getInt64Ty(), address(NativeMemoryLayout::kExecutionBaseDepth));
  builder.CreateCondBr(builder.CreateICmpEQ(depth, base_depth), first, ready);
  builder.SetInsertPoint(first);
  // 宿主重入借用当前执行时必须保留外层 catch 的异常状态。
  builder.CreateStore(llvm::Constant::getNullValue(NativeRecordType(context)),
                      address(NativeMemoryLayout::kExecutionException));
  builder.CreateStore(builder.getInt8(0),
                      address(NativeMemoryLayout::kExecutionExceptionAllocationFailed));
  builder.CreateBr(ready);
  builder.SetInsertPoint(ready);
}

llvm::Value* EmitLeafFailure(Builder& builder, LeafFailure failure) {
  auto* body = builder.GetInsertBlock()->getParent();
  auto helper = body->getParent()->getOrInsertFunction(
      runtime::kNativeLeafFailureSymbol, builder.getInt8Ty(), builder.getPtrTy(),
      builder.getInt64Ty(), builder.getInt8Ty(), builder.getPtrTy(), builder.getInt64Ty());
  return builder.CreateCall(helper, {
                                        body->getArg(0),
                                        failure.position,
                                        failure.status,
                                        failure.roots,
                                        builder.getInt64(failure.count),
                                    });
}

namespace {

using ReflectionRecord = std::pair<llvm::Value*, llvm::Value*>;

std::vector<ReflectionRecord> ReflectionRecords(Builder& builder,
                                                const ir::Program& program,
                                                ReflectionCallInputs inputs,
                                                std::size_t count) {
  using runtime::NativeMemoryLayout;
  auto& context = builder.getContext();
  auto* function = builder.GetInsertBlock()->getParent();
  auto* objects = llvm::BasicBlock::Create(context, "arguments.objects", function);
  auto* snapshots = llvm::BasicBlock::Create(context, "arguments.snapshots", function);
  auto* merged = llvm::BasicBlock::Create(context, "arguments.records", function);
  builder.CreateCondBr(builder.CreateIsNotNull(inputs.snapshots), snapshots, objects);
  builder.SetInsertPoint(objects);
  auto* data_address =
      builder.CreateConstGEP1_64(builder.getInt8Ty(), inputs.items, NativeMemoryLayout::kArrayData);
  auto* data = builder.CreateLoad(builder.getPtrTy(), data_address);
  data->setMetadata(llvm::LLVMContext::MD_tbaa, NativeMemoryTag(context, MemoryRegion::HeapHeader));
  const auto value_field = ClosedFieldDeclaration(program, reflection::kCallArgumentName, 0);
  const auto name_field = ClosedFieldDeclaration(program, reflection::kCallArgumentName, 1);
  std::vector<ReflectionRecord> object_records;
  object_records.reserve(count);
  for (std::size_t index = 0; index < count; ++index) {
    auto* slot = builder.CreateConstGEP1_64(builder.getPtrTy(), data, index);
    auto* argument = builder.CreateLoad(builder.getPtrTy(), slot);
    argument->setMetadata(llvm::LLVMContext::MD_tbaa,
                          NativeMemoryTag(context, MemoryRegion::Elements));
    const auto fields = LoadObjectFields(builder, argument, program.native_mode);
    auto* kind = builder.CreateLoad(builder.getInt8Ty(), fields.kinds);
    kind->setMetadata(llvm::LLVMContext::MD_tbaa,
                      NativeMemoryTag(context, MemoryRegion::FieldKinds, value_field));
    auto* name_address =
        builder.CreateConstGEP1_64(builder.getInt8Ty(), fields.kinds, sizeof(runtime::ValueKind));
    auto* name = builder.CreateLoad(builder.getInt8Ty(), name_address);
    name->setMetadata(llvm::LLVMContext::MD_tbaa,
                      NativeMemoryTag(context, MemoryRegion::FieldKinds, name_field));
    auto* payload = builder.CreateLoad(builder.getInt64Ty(), fields.payloads);
    payload->setMetadata(llvm::LLVMContext::MD_tbaa,
                         NativeMemoryTag(context, MemoryRegion::FieldPayloads, value_field));
    auto* record = builder.CreateInsertValue(
        builder.CreateInsertValue(llvm::Constant::getNullValue(NativeRecordType(context)), payload,
                                  0),
        kind, 1);
    object_records.emplace_back(record, name);
  }
  builder.CreateBr(merged);
  builder.SetInsertPoint(snapshots);
  std::vector<ReflectionRecord> records;
  records.reserve(count);
  for (std::size_t index = 0; index < count; ++index) {
    auto* address = builder.CreateConstGEP1_64(builder.getInt8Ty(), inputs.snapshots,
                                               index * 2 * sizeof(runtime::NativeValue));
    auto* record = builder.CreateLoad(NativeRecordType(context), address);
    record->setMetadata(llvm::LLVMContext::MD_tbaa, NativeMemoryTag(context, MemoryRegion::Values));
    auto* name_address =
        builder.CreateConstGEP1_64(builder.getInt8Ty(), address, sizeof(runtime::NativeValue));
    auto* name_kind_address = builder.CreateConstGEP1_64(builder.getInt8Ty(), name_address,
                                                         NativeMemoryLayout::kValueKind);
    auto* name = builder.CreateLoad(builder.getInt8Ty(), name_kind_address);
    name->setMetadata(llvm::LLVMContext::MD_tbaa, NativeMemoryTag(context, MemoryRegion::Values));
    records.emplace_back(record, name);
  }
  builder.CreateBr(merged);
  builder.SetInsertPoint(merged);
  for (std::size_t index = 0; index < count; ++index) {
    auto& [record, name] = records[index];
    const auto& [object_record, object_name] = object_records[index];
    auto* value = builder.CreatePHI(NativeRecordType(context), 2);
    value->addIncoming(record, snapshots);
    value->addIncoming(object_record, objects);
    auto* name_kind = builder.CreatePHI(builder.getInt8Ty(), 2);
    name_kind->addIncoming(name, snapshots);
    name_kind->addIncoming(object_name, objects);
    record = value;
    name = name_kind;
  }
  return records;
}

std::vector<llvm::Value*> ReflectionArguments(Builder& builder,
                                              llvm::Function& entry,
                                              const ir::Program& program,
                                              const ir::Function& source) {
  auto* miss = llvm::BasicBlock::Create(builder.getContext(), "arguments.unmatched", &entry);
  Builder unmatched(miss);
  unmatched.CreateRet(unmatched.getInt8(runtime::kNativeReflectionCallMiss));
  return UnpackReflectionArguments(builder, program, source,
                                   {
                                       .execution = entry.getArg(0),
                                       .receiver = entry.getArg(1),
                                       .items = entry.getArg(2),
                                       .snapshots = entry.getArg(3),
                                   },
                                   *miss);
}

}  // namespace

std::vector<llvm::Value*> UnpackReflectionArguments(Builder& builder,
                                                    const ir::Program& program,
                                                    const ir::Function& source,
                                                    ReflectionCallInputs inputs,
                                                    llvm::BasicBlock& unmatched) {
  auto& context = builder.getContext();
  if (!source.signature) {
    std::unreachable();
  }
  const auto hidden = source.signature->hidden_parameters;
  const auto presence = source.signature->HasDefaults() ? source.signature->parameters.size() : 0;
  const auto count = source.parameter_count - presence;
  const auto records = ReflectionRecords(builder, program, inputs, count - hidden);
  auto* function = builder.GetInsertBlock()->getParent();
  std::vector<llvm::Value*> arguments{inputs.execution};
  for (std::size_t index = 0; index < count; ++index) {
    const auto& type = source.value_types[index];
    if (index < hidden) {
      if (index == 0 && source.struct_receiver) {
        arguments.push_back(BoxedStructPlace(builder, inputs.receiver, type));
        continue;
      }
      auto* receiver = EncodeValue(builder, inputs.receiver, {.kind = Kind::Class, .name = {}});
      arguments.push_back(DecodeValue(builder, receiver, type));
      continue;
    }
    const auto& [record, name] = records[index - hidden];
    auto* kind = builder.CreateExtractValue(record, 1);
    llvm::Value* matches = type.kind == Kind::Dynamic
                               ? builder.getTrue()
                               : builder.CreateICmpEQ(kind, builder.getInt8(NativeKind(type.kind)));
    if (type.nullable) {
      matches = builder.CreateOr(
          matches, builder.CreateICmpEQ(kind, builder.getInt8(NativeKind(Kind::Null))));
    }
    matches = builder.CreateAnd(
        matches, builder.CreateICmpEQ(name, builder.getInt8(NativeKind(Kind::Null))));
    auto* next = llvm::BasicBlock::Create(context, "argument", function);
    builder.CreateCondBr(matches, next, &unmatched);
    builder.SetInsertPoint(next);
    arguments.push_back(DecodeValue(builder, record, type));
  }
  arguments.insert(arguments.end(), presence, builder.getTrue());
  return arguments;
}

namespace {

std::vector<llvm::Value*> ExternalArguments(Builder& builder,
                                            llvm::Function& entry,
                                            const ir::Function& source) {
  auto& context = builder.getContext();
  auto* invalid = llvm::BasicBlock::Create(context, "invalid", &entry);
  auto* unpack = llvm::BasicBlock::Create(context, "unpack", &entry);
  auto* count_matches =
      builder.CreateICmpEQ(entry.getArg(2), builder.getInt64(source.parameter_count));
  auto* valid = builder.CreateAnd(count_matches, builder.CreateIsNotNull(entry.getArg(3)));
  if (source.parameter_count != 0) {
    valid = builder.CreateAnd(valid, builder.CreateIsNotNull(entry.getArg(1)));
  }
  builder.CreateCondBr(valid, unpack, invalid);
  Builder invalid_builder(invalid);
  invalid_builder.CreateRet(Status(invalid_builder, ExecutionStatus::InvalidEntry));
  builder.SetInsertPoint(unpack);
  EmitExecutionBoundary(builder);
  std::vector<llvm::Value*> arguments{entry.getArg(0)};
  for (std::size_t index = 0; index < source.parameter_count; ++index) {
    const auto& type = source.value_types.at(index);
    auto* address = builder.CreateConstGEP1_64(builder.getInt8Ty(), entry.getArg(1),
                                               index * sizeof(runtime::NativeValue));
    auto* record = builder.CreateLoad(NativeRecordType(context), address);
    auto* kind = builder.CreateExtractValue(record, 1);
    auto* bits = builder.CreateExtractValue(record, 0);
    llvm::Value* matches =
        type.kind == Kind::Dynamic
            ? builder.CreateICmpULE(
                  kind,
                  builder.getInt8(static_cast<std::uint8_t>(runtime::NativeValueKind::String)))
            : builder.CreateICmpEQ(kind, builder.getInt8(NativeKind(type.kind)));
    llvm::Value* is_null = nullptr;
    if (type.nullable) {
      is_null = builder.CreateICmpEQ(kind, builder.getInt8(NativeKind(Kind::Null)));
      matches = builder.CreateOr(matches, is_null);
    }
    if (IsReferenceKind(type.kind)) {
      auto* has_pointer = builder.CreateICmpNE(bits, builder.getInt64(0));
      matches = builder.CreateAnd(
          matches, type.nullable ? builder.CreateOr(is_null, has_pointer) : has_pointer);
    }
    if (type.kind == Kind::Bool || type.kind == Kind::Dynamic) {
      auto* is_boolean = builder.CreateICmpEQ(kind, builder.getInt8(NativeKind(Kind::Bool)));
      auto* canonical = builder.CreateOr(builder.CreateNot(is_boolean),
                                         builder.CreateICmpULE(bits, builder.getInt64(1)));
      matches = builder.CreateAnd(matches, canonical);
    }
    llvm::Value* is_place = nullptr;
    if (index == 0 && source.struct_receiver) {
      is_place = builder.CreateICmpEQ(
          kind, builder.getInt8(static_cast<std::uint8_t>(runtime::NativeValueKind::StructPlace)));
      matches = builder.CreateOr(
          matches, builder.CreateAnd(is_place, builder.CreateICmpNE(bits, builder.getInt64(0))));
    }
    auto* next = llvm::BasicBlock::Create(context, "argument", &entry);
    auto* wrong_type = llvm::BasicBlock::Create(context, "type.error", &entry);
    builder.CreateCondBr(matches, next, wrong_type);
    Builder wrong(wrong_type);
    wrong.CreateRet(Status(wrong, ExecutionStatus::TypeError));
    builder.SetInsertPoint(next);
    if (is_place != nullptr) {
      auto* object = DecodeValue(builder, record, {.kind = Kind::Class, .name = {}});
      auto* boxed_place = BoxedStructPlace(builder, object, type);
      arguments.push_back(builder.CreateSelect(
          is_place, builder.CreateIntToPtr(bits, builder.getPtrTy()), boxed_place));
    } else {
      arguments.push_back(DecodeValue(builder, record, type));
    }
  }
  return arguments;
}

struct WrapperResult final {
  llvm::Value* result;
  llvm::Value* status;
  llvm::Value* destination;
};

void ReturnWrapperResult(Builder& builder,
                         llvm::Function& entry,
                         const ir::Program& program,
                         const SourceType& type,
                         WrapperResult output) {
  const auto [result, status, destination] = output;
  ReturnOnFailure(builder, entry, status);
  llvm::Value* value = builder.getFalse();
  if (type.kind != Kind::Void) {
    value = builder.CreateLoad(ValueType(builder.getContext(), type), result);
  }
  llvm::Value* encoded = nullptr;
  if (type.value_layout != nullptr) {
    auto* boxed = BoxStructValue(builder, program, entry.getArg(0), value, type, destination);
    ReturnOnFailure(builder, entry, boxed);
    encoded = builder.CreateLoad(NativeRecordType(builder.getContext()), destination);
  } else {
    encoded = EncodeValue(builder, value, type);
  }
  if (entry.getReturnType() != builder.getInt8Ty()) {
    builder.CreateRet(EncodeNullaryResult(builder, encoded, status));
    return;
  }
  if (type.value_layout == nullptr) {
    builder.CreateStore(encoded, destination);
  }
  builder.CreateRet(status);
}

llvm::Function* ExternalAdapter(llvm::Module& module,
                                const ir::Program& program,
                                const ir::Function& source,
                                const GeneratedFunction& function) {
  auto name = std::string("vela.external.adapter");
  if (source.struct_receiver) {
    name += "_struct_receiver";
  }
  const auto append_type = [&](const SourceType& type) {
    name += '_' + std::to_string(std::to_underlying(type.kind));
    name += type.nullable ? 'n' : 'v';
    if (type.value_layout != nullptr) {
      name += '_' + std::string(type.name);
    }
  };
  for (std::size_t index = 0; index < source.parameter_count; ++index) {
    append_type(source.value_types[index]);
  }
  name += "_result";
  append_type(source.return_type);
  if (auto* existing = module.getFunction(name)) {
    return existing;
  }
  auto& context = module.getContext();
  const auto parameters = function.entry->getFunctionType()->params();
  std::vector<llvm::Type*> signature(parameters.begin(), parameters.end());
  signature.push_back(llvm::PointerType::getUnqual(context));
  auto* adapter = llvm::Function::Create(
      llvm::FunctionType::get(llvm::Type::getInt8Ty(context), signature, false),
      llvm::GlobalValue::InternalLinkage, name, module);
  adapter->setSection(function.entry->getSection());
  // 封闭映像的装箱边界共享实参检查与转换；函数体地址在调用时传入，避免按函数
  // 重复验证代码或把整个 typed 主体再次内联进宿主入口。内部 typed 调用保持原样。
  adapter->addFnAttr(llvm::Attribute::NoInline);
  Builder builder(llvm::BasicBlock::Create(context, "entry", adapter));
  auto arguments = ExternalArguments(builder, *adapter, source);
  auto* result_type = ValueType(context, source.return_type);
  Builder allocation(&adapter->getEntryBlock(), adapter->getEntryBlock().begin());
  auto* result = allocation.CreateAlloca(result_type);
  arguments.push_back(result);
  auto* status =
      builder.CreateCall(function.body->getFunctionType(), adapter->getArg(4), arguments);
  ReturnWrapperResult(builder, *adapter, program, source.return_type,
                      {.result = result, .status = status, .destination = adapter->getArg(3)});
  return adapter;
}

}  // namespace

bool CanUseNullaryEntry(const ir::Function& function) {
  if (function.struct_receiver || function.parameter_count > 1 ||
      (function.signature && !function.signature->parameters.empty())) {
    return false;
  }
  if (function.parameter_count == 0) {
    return true;
  }
  if (!function.signature) {
    return false;
  }
  const auto& type = function.value_types.front();
  return type.value_layout == nullptr && !type.nullable && IsReferenceKind(type.kind) &&
         type.kind != Kind::String;
}

namespace {

llvm::Value* JSONScalarArgument(Builder& builder,
                                llvm::Value* token,
                                llvm::Value* materialization,
                                const SourceType& type,
                                std::size_t reference) {
  const auto address = [&](std::size_t offset) {
    return builder.CreateConstGEP1_64(builder.getInt8Ty(), token, offset);
  };
  llvm::Value* value = nullptr;
  switch (type.kind) {
    case Kind::Int:
      value = builder.CreateLoad(builder.getInt64Ty(), address(offsetof(yyjson_val, uni)));
      break;
    case Kind::Double:
      value = builder.CreateLoad(builder.getDoubleTy(), address(offsetof(yyjson_val, uni)));
      break;
    case Kind::Bool: {
      auto* tag = builder.CreateLoad(builder.getInt64Ty(), address(offsetof(yyjson_val, tag)));
      value = builder.CreateICmpNE(builder.CreateAnd(tag, builder.getInt64(YYJSON_SUBTYPE_TRUE)),
                                   builder.getInt64(0));
      break;
    }
    case Kind::String: {
      auto* function = builder.GetInsertBlock()->getParent();
      auto* module = function->getParent();
      const auto helper =
          module->getOrInsertFunction(runtime::kNativeJSONArgumentStringSymbol, builder.getPtrTy(),
                                      builder.getPtrTy(), builder.getPtrTy(), builder.getInt64Ty());
      value = builder.CreateCall(helper, {materialization, token, builder.getInt64(reference)});
      auto* status = builder.CreateSelect(builder.CreateIsNotNull(value),
                                          Status(builder, ExecutionStatus::Returned),
                                          Status(builder, ExecutionStatus::OutOfMemory));
      ReturnOnFailure(builder, *function, status);
      break;
    }
    default:
      std::unreachable();
  }
  return HasValidity(type) ? MakeOptional(builder, builder.getTrue(), value, type) : value;
}

llvm::Value* JSONConstructorArgument(Builder& builder,
                                     llvm::Value* token,
                                     llvm::Value* materialization,
                                     const ir::JSONDecodeParameter& parameter,
                                     const SourceType& type,
                                     std::size_t reference) {
  if (!type.nullable) {
    return JSONScalarArgument(builder, token, materialization, type, reference);
  }
  auto* function = builder.GetInsertBlock()->getParent();
  auto& context = builder.getContext();
  auto* empty = llvm::BasicBlock::Create(context, "json.argument.null", function);
  auto* present = llvm::BasicBlock::Create(context, "json.argument.present", function);
  auto* merge = llvm::BasicBlock::Create(context, "json.argument.ready", function);
  if (parameter.optional) {
    auto* supplied = llvm::BasicBlock::Create(context, "json.argument.supplied", function);
    builder.CreateCondBr(builder.CreateIsNotNull(token), supplied, empty);
    builder.SetInsertPoint(supplied);
  }
  auto* tag = builder.CreateLoad(
      builder.getInt64Ty(),
      builder.CreateConstGEP1_64(builder.getInt8Ty(), token, offsetof(yyjson_val, tag)));
  auto* is_null = builder.CreateICmpEQ(builder.CreateAnd(tag, builder.getInt64(YYJSON_TYPE_MASK)),
                                       builder.getInt64(YYJSON_TYPE_NULL));
  builder.CreateCondBr(is_null, empty, present);
  builder.SetInsertPoint(empty);
  builder.CreateBr(merge);
  builder.SetInsertPoint(present);
  auto* decoded = JSONScalarArgument(builder, token, materialization, type, reference);
  auto* decoded_block = builder.GetInsertBlock();
  builder.CreateBr(merge);
  builder.SetInsertPoint(merge);
  auto* result = builder.CreatePHI(ValueType(context, type), 2);
  result->addIncoming(llvm::Constant::getNullValue(result->getType()), empty);
  result->addIncoming(decoded, decoded_block);
  return result;
}

}  // namespace

llvm::Function* EmitValidatedJSONConstructor(llvm::Module& module,
                                             const ir::Program& program,
                                             const ir::JSONDecodePlan& plan,
                                             const GeneratedFunction& function) {
  const auto name = function.entry->getName().str() + ".validated_json";
  if (auto* existing = module.getFunction(name)) {
    return existing;
  }
  auto* pointer = llvm::PointerType::getUnqual(module.getContext());
  auto* signature = llvm::FunctionType::get(llvm::Type::getInt8Ty(module.getContext()),
                                            {pointer, pointer, pointer, pointer}, false);
  auto* entry = llvm::Function::Create(signature, llvm::GlobalValue::InternalLinkage, name, module);
  entry->addFnAttr(llvm::Attribute::AlwaysInline);
  const auto& source = program.functions[plan.constructor];
  Builder builder(llvm::BasicBlock::Create(module.getContext(), "entry", entry));
  // 固定结果槽必须位于入口；内联到对象循环后不能变成逐元素扩张的动态栈分配。
  auto* result = builder.CreateAlloca(ValueType(module.getContext(), source.return_type));
  std::vector<llvm::Value*> arguments{entry->getArg(0)};
  std::vector<llvm::Value*> presence;
  std::size_t reference = 0;
  for (std::size_t index = 0; index < plan.parameters.size(); ++index) {
    const auto& parameter = plan.parameters[index];
    const auto& type = source.value_types[index];
    auto* address = builder.CreateConstGEP1_64(builder.getInt8Ty(), entry->getArg(2),
                                               (index * sizeof(runtime::NativeJSONArgument)) +
                                                   offsetof(runtime::NativeJSONArgument, value));
    auto* token = builder.CreateLoad(pointer, address);
    presence.push_back(parameter.optional ? builder.CreateIsNotNull(token) : builder.getTrue());
    arguments.push_back(
        JSONConstructorArgument(builder, token, entry->getArg(1), parameter, type, reference));
    reference += static_cast<std::size_t>(type.kind == Kind::String);
  }
  arguments.insert(arguments.end(), presence.begin(), presence.end());
  arguments.push_back(result);
  auto* status = builder.CreateCall(function.body, arguments);
  ReturnWrapperResult(builder, *entry, program, source.return_type,
                      {.result = result, .status = status, .destination = entry->getArg(3)});
  return entry;
}

namespace {

bool IsSmallJSONInitializer(const ir::Function& source,
                            const ir::Program& program,
                            std::uint32_t function_index) {
  return ir::CanAnalyzeSynchronousFunction(source) &&
         source.instructions.size() <= kMaximumInlineInstructions &&
         std::ranges::none_of(source.instructions,
                              [](const auto& instruction) {
                                return instruction.opcode == Opcode::Call ||
                                       instruction.opcode == Opcode::CallIndirect ||
                                       instruction.opcode == Opcode::CallVirtual ||
                                       instruction.opcode == Opcode::AsyncCall;
                              }) &&
         std::ranges::any_of(program.json_decode_plans, [&](const auto& plan) {
           return plan.constructor != kInvalidFunctionTarget &&
                  std::ranges::any_of(program.functions[plan.constructor].instructions,
                                      [&](const auto& instruction) {
                                        return instruction.opcode == Opcode::Call &&
                                               instruction.index == function_index;
                                      });
         });
}

bool IsShortArraySearch(const ir::Function& source) {
  return source.instructions.size() <= kMaximumInlineInstructions &&
         std::ranges::any_of(source.instructions, [](const ir::Instruction& operation) {
           return ir::IsBuiltinCall(operation, Builtin::ArrayFindInt) ||
                  ir::IsBuiltinCall(operation, Builtin::ArrayIncludes);
         });
}

void EmitExternalAdapterCall(llvm::Module& module,
                             const ir::Program& program,
                             const ir::Function& source,
                             const GeneratedFunction& function) {
  auto* adapter = ExternalAdapter(module, program, source, function);
  auto* entry = function.entry;
  Builder builder(llvm::BasicBlock::Create(module.getContext(), "entry", entry));
  std::vector<llvm::Value*> arguments;
  for (auto& argument : entry->args()) {
    arguments.push_back(&argument);
  }
  arguments.push_back(function.body);
  auto* status = builder.CreateCall(adapter, arguments);
  status->setTailCallKind(llvm::CallInst::TCK_Tail);
  builder.CreateRet(status);
}

llvm::Function* EntryForContract(const GeneratedFunction& function, NativeEntryContract contract) {
  switch (contract) {
    case NativeEntryContract::External:
      return function.entry;
    case NativeEntryContract::Reflection:
      return function.reflection_entry;
    case NativeEntryContract::Nullary:
      return function.nullary_entry;
  }
  std::unreachable();
}

std::vector<llvm::Value*> WrapperArguments(Builder& builder,
                                           llvm::Function& entry,
                                           const ir::Program& program,
                                           const ir::Function& source,
                                           NativeEntryContract contract) {
  switch (contract) {
    case NativeEntryContract::External:
      return ExternalArguments(builder, entry, source);
    case NativeEntryContract::Reflection:
      return ReflectionArguments(builder, entry, program, source);
    case NativeEntryContract::Nullary: {
      EmitExecutionBoundary(builder);
      std::vector<llvm::Value*> arguments{entry.getArg(0)};
      if (source.parameter_count != 0) {
        arguments.push_back(entry.getArg(1));
      }
      return arguments;
    }
  }
  std::unreachable();
}

}  // namespace

void EmitWrapper(llvm::Module& module,
                 const ir::Program& program,
                 std::uint32_t function_index,
                 const GeneratedFunction& function,
                 NativeCodePlacement placement,
                 NativeEntryContract contract) {
  const auto& source = program.functions[function_index];
  const auto nullary = contract == NativeEntryContract::Nullary;
  const auto external = contract != NativeEntryContract::Reflection;
  const auto json_constructor =
      std::ranges::any_of(program.json_decode_plans,
                          [&](const auto& plan) { return plan.constructor == function_index; });
  const auto linked = IsClosedLinkedProgram(program.native_mode, placement);
  if (linked && (json_constructor || IsSmallJSONInitializer(source, program, function_index))) {
    // 构造工厂和有界初始化体内联后仍保留惰性初始化、错误前缀和栈预算的检查。
    function.body->removeFnAttr(llvm::Attribute::NoInline);
    function.body->addFnAttr(llvm::Attribute::AlwaysInline);
  }
  if (contract == NativeEntryContract::External && linked && source.native_symbol.empty() &&
      !json_constructor) {
    EmitExternalAdapterCall(module, program, source, function);
    return;
  }
  const auto bounded = !external && function.scalar_field_body != nullptr;
  auto* body = bounded ? function.scalar_field_body : function.body;
  auto* entry = EntryForContract(function, contract);
  auto& context = module.getContext();
  Builder builder(llvm::BasicBlock::Create(context, "entry", entry));
  if (bounded) {
    auto* miss = llvm::BasicBlock::Create(context, "bounded.unready", entry);
    Builder unmatched(miss);
    unmatched.CreateRet(unmatched.getInt8(runtime::kNativeReflectionCallMiss));
    // 调用点已验证本次边界没有请求并保存观察状态；有界体中没有成功的发布边界。
    // 初始化未完成时必须在任何副作用之前交还完整入口，不能执行后再重放。
    auto* depth = builder.CreateLoad(
        builder.getInt64Ty(),
        builder.CreateConstGEP1_64(builder.getInt8Ty(), entry->getArg(0),
                                   runtime::NativeMemoryLayout::kExecutionDepth));
    auto* limit = builder.CreateConstGEP1_64(builder.getInt8Ty(), entry->getArg(0),
                                             runtime::NativeMemoryLayout::kExecutionStackLimit);
    auto* budgeted = llvm::BasicBlock::Create(context, "bounded.budgeted", entry);
    builder.CreateCondBr(HasNativeStackBudget(builder, {.depth = depth, .limit_address = limit},
                                              {.bytes = kMaximumNativeStackBytes}),
                         budgeted, miss, llvm::MDBuilder(context).createLikelyBranchWeights());
    builder.SetInsertPoint(budgeted);
    auto* storage = LoadInstanceStorage(builder, entry->getArg(1));
    auto* unready = LoadInstanceUnready(builder, storage);
    auto* initialized = llvm::BasicBlock::Create(context, "bounded.initialized", entry);
    builder.CreateCondBr(builder.CreateICmpEQ(unready, builder.getInt32(0)), initialized, miss,
                         llvm::MDBuilder(context).createLikelyBranchWeights());
    builder.SetInsertPoint(initialized);
  }
  auto arguments = WrapperArguments(builder, *entry, program, source, contract);
  auto* result_type = ValueType(context, source.return_type);
  // 实参检查会创建多个块；结果槽仍放在真实入口，供内联后的 SROA/SSA 提升，
  // 避免把固定大小结果误生成为每次调用都调整 SP 的动态栈分配。
  Builder allocation(&entry->getEntryBlock(), entry->getEntryBlock().begin());
  // 有界入口失败时复用结果槽写入 64 位源位置，bool/void 也必须保留足够空间。
  auto* result_storage =
      bounded ? static_cast<llvm::Type*>(NativeRecordType(context)) : result_type;
  auto* result = allocation.CreateAlloca(result_storage);
  if (!source.native_symbol.empty()) {
    arguments.push_back(LoadImport(builder, entry->getArg(0), function_index, placement));
  }
  arguments.push_back(result);
  llvm::Value* status = nullptr;
  if (external && function.baseline_body != nullptr) {
    auto* current_image = LoadProgramImage(builder, entry->getArg(0));
    auto helper = module.getOrInsertFunction(runtime::kNativeCanOptimizeSymbol, builder.getInt8Ty(),
                                             builder.getPtrTy(), builder.getPtrTy());
    auto* optimized = llvm::BasicBlock::Create(context, "optimized", entry);
    auto* baseline = llvm::BasicBlock::Create(context, "baseline", entry);
    auto* merge = llvm::BasicBlock::Create(context, "called", entry);
    auto* current = builder.CreateCall(helper, {entry->getArg(0), current_image});
    builder.CreateCondBr(builder.CreateICmpNE(current, builder.getInt8(0)), optimized, baseline);
    builder.SetInsertPoint(optimized);
    auto* fast = builder.CreateCall(body, arguments);
    builder.CreateBr(merge);
    builder.SetInsertPoint(baseline);
    auto* stable = builder.CreateCall(function.baseline_body, arguments);
    builder.CreateBr(merge);
    builder.SetInsertPoint(merge);
    auto* outcome = builder.CreatePHI(builder.getInt8Ty(), 2);
    outcome->addIncoming(fast, optimized);
    outcome->addIncoming(stable, baseline);
    status = outcome;
  } else {
    auto* call = builder.CreateCall(body, arguments);
    // 零参短数组读取的循环本身很小。把包装的结果槽与函数体合并，冷异常路径仍可调用运行时。
    if (nullary && linked && IsShortArraySearch(source)) {
      call->addFnAttr(llvm::Attribute::AlwaysInline);
    }
    status = call;
  }
  if (bounded) {
    auto* failed = llvm::BasicBlock::Create(context, "bounded.failed", entry);
    auto* returned = llvm::BasicBlock::Create(context, "bounded.returned", entry);
    builder.CreateCondBr(builder.CreateICmpEQ(status, Status(builder, ExecutionStatus::Returned)),
                         returned, failed, llvm::MDBuilder(context).createLikelyBranchWeights());
    builder.SetInsertPoint(failed);
    // 反射调用点已经保存根和观察状态；失败位置来自片段，不能重放已有字段写入。
    auto* position = builder.CreateLoad(builder.getInt64Ty(), result);
    builder.CreateRet(
        EmitLeafFailure(builder, {
                                     .status = status,
                                     .position = position,
                                     .roots = llvm::ConstantPointerNull::get(builder.getPtrTy()),
                                     .count = 0,
                                 }));
    builder.SetInsertPoint(returned);
  }
  llvm::Value* destination = nullptr;
  if (!nullary) {
    destination = entry->getArg(external ? 3 : 4);
  } else if (source.return_type.value_layout != nullptr) {
    destination = allocation.CreateAlloca(NativeRecordType(context));
  }
  ReturnWrapperResult(builder, *entry, program, source.return_type,
                      {.result = result, .status = status, .destination = destination});
}

}  // namespace vela::compiler::native
