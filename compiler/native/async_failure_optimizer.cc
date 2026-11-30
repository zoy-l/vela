#include "compiler/native/async_failure_optimizer.h"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <span>
#include <utility>
#include <vector>

#include <absl/container/flat_hash_map.h>
#include <llvm/IR/BasicBlock.h>
#include <llvm/IR/Constants.h>
#include <llvm/IR/DerivedTypes.h>
#include <llvm/IR/Function.h>
#include <llvm/IR/GlobalValue.h>
#include <llvm/IR/GlobalVariable.h>
#include <llvm/IR/Module.h>

#include "base/async_operation.h"
#include "base/builtin.h"
#include "base/callable.h"
#include "base/declaration.h"
#include "base/layout_description.h"
#include "base/opcode.h"
#include "compiler/frontend/typing/semantic_model.h"
#include "compiler/ir/analysis.h"
#include "compiler/ir/ir.h"
#include "compiler/native/field_access.h"
#include "compiler/native/function_declarations.h"
#include "compiler/native/native_values.h"
#include "runtime/native/native_abi.h"
#include "runtime/native/native_async.h"
#include "runtime/native/native_memory_layout.h"
#include "runtime/native/native_symbols.h"

namespace vela::compiler::native {
namespace {

using Trace = std::vector<runtime::TracePosition>;
constexpr std::size_t kMaximumFoldedInstructions = 256;

struct ConstantObject;
struct ConstantFuture;

struct ConstantValue final {
  enum class Kind : std::uint8_t { Unknown, Null, Boolean, Integer, String, Object, Future };
  Kind kind = Kind::Unknown;
  std::int64_t scalar = 0;
  std::shared_ptr<ConstantObject> object;
  std::shared_ptr<ConstantFuture> future;
};
using ValueKind = ConstantValue::Kind;

struct ConstantObject final {
  std::uint32_t type = 0;
  std::vector<ConstantValue> fields;
};

struct ConstantCompletion final {
  ConstantValue value;
  bool failed = false;
  std::vector<Trace> steps;
};

struct ConstantFuture final {
  ConstantCompletion completion;
  bool observed = false;

  [[nodiscard]] bool IsPending() const { return !observed && !completion.steps.empty(); }
};

enum class EvaluationStep : std::uint8_t { Advanced, Returned, Unsupported };

struct EvaluationFrame final {
  std::uint32_t function;
  std::size_t position = 0;
  std::vector<ConstantValue> values;
  ConstantCompletion result;
  std::optional<ConstantValue> exception;
};

class FailureEligibility final {
 public:
  FailureEligibility(const ir::Program& program, const FieldTargets& fields)
      : program_(&program), fields_(&fields) {}

  [[nodiscard]] bool IsClassWithoutBase(const frontend::TypeDescriptor& type) const {
    if (type.kind != frontend::TypeDescriptor::Kind::Class || type.nullable) {
      return false;
    }
    const auto* found = fields_->FindClass(type);
    return found != nullptr && found->kind == ir::Class::Kind::Instance &&
           found->base_class == DeclarationId{};
  }

  [[nodiscard]] bool HasTypedHandlers(std::uint32_t index, const ir::Function& function) {
    if (function.handlers.empty()) {
      return true;
    }
    const auto [cached, inserted] = typed_handlers_.try_emplace(index);
    if (inserted) {
      cached->second = std::ranges::all_of(function.handlers, [&](const auto& handler) {
        const auto code = std::span(function.instructions).subspan(handler.target);
        if (code.size() < 4 || code[0].opcode != Opcode::Catch ||
            code[1].opcode != Opcode::ExceptionValue || code[2].opcode != Opcode::IsType ||
            code[3].opcode != Opcode::JumpIfFalse ||
            !IsClassWithoutBase(program_->runtime_types[code[2].index])) {
          return false;
        }
        // 仅折叠一个显式类型分支；其余异常必须沿原来的 rethrow 退出。
        return function.instructions[code[3].index].opcode == Opcode::Rethrow;
      });
    }
    return cached->second;
  }

 private:
  const ir::Program* program_;
  const FieldTargets* fields_;
  absl::flat_hash_map<std::uint32_t, bool> typed_handlers_;
};

class FailureEvaluator final {
 public:
  FailureEvaluator(const ir::Program& program, FailureEligibility& eligibility)
      : program_(&program), eligibility_(&eligibility) {}

  std::optional<ConstantCompletion> Evaluate(std::uint32_t function) {
    const auto& source = program_->functions[function];
    if (!source.signature || !source.signature->result) {
      return std::nullopt;
    }
    const auto& type = program_->layouts.types[*source.signature->result];
    using Kind = layout::Type::Kind;
    if (type.kind != Kind::Future || type.nullable) {
      return std::nullopt;
    }
    const auto& payload = program_->layouts.signatures[type.index].result;
    if (!payload || payload->kind != Kind::Int || payload->nullable) {
      return std::nullopt;
    }
    auto result = Call(function, {}, 1);
    if (!result || result->failed || result->value.kind != ValueKind::Integer ||
        result->steps.empty() || caught_failures_ == 0 ||
        !std::ranges::all_of(futures_, [](const auto& future) { return future->observed; })) {
      return std::nullopt;
    }
    return result;
  }

  [[nodiscard]] std::size_t maximum_depth() const { return maximum_depth_; }

 private:
  [[nodiscard]] bool HasPendingFuture() const {
    return std::ranges::any_of(futures_, &ConstantFuture::IsPending);
  }

  ConstantValue FutureValue(ConstantCompletion completion) {
    auto future = std::make_shared<ConstantFuture>(std::move(completion));
    futures_.push_back(future);
    return {.kind = ValueKind::Future, .object = {}, .future = std::move(future)};
  }

  std::optional<ConstantCompletion> Microtask(const ConstantValue& callback, std::size_t depth) {
    if (callback.kind != ValueKind::Object) {
      return std::nullopt;
    }
    const auto& type = program_->classes[callback.object->type];
    if (!type.callable || type.callable->mode != CallableMode::Closure ||
        !type.field_types.empty()) {
      return std::nullopt;
    }
    const auto target = type.callable->function;
    auto completion = Call(target, std::span(&callback, 1), depth);
    if (!completion || !completion->steps.empty() || completion->value.kind == ValueKind::Future) {
      return std::nullopt;
    }
    completion->steps.push_back({{.function = target}});
    return completion;
  }

  std::optional<ConstantValue> EvaluateValue(const ir::Instruction& instruction,
                                             std::span<ConstantValue> values) {
    const auto& left = values[instruction.lhs];
    const auto& right = values[instruction.rhs];
    switch (instruction.opcode) {
      case Opcode::LoadNull:
        return ConstantValue{.kind = ValueKind::Null, .object = {}, .future = {}};
      case Opcode::LoadBool:
        return ConstantValue{
            .kind = ValueKind::Boolean,
            .scalar = instruction.immediate,
            .object = {},
            .future = {},
        };
      case Opcode::LoadInt:
        return ConstantValue{
            .kind = ValueKind::Integer,
            .scalar = instruction.immediate,
            .object = {},
            .future = {},
        };
      case Opcode::LoadString:
        return ConstantValue{
            .kind = ValueKind::String,
            .scalar = instruction.index,
            .object = {},
            .future = {},
        };
      case Opcode::Move:
      case Opcode::ExceptionValue:
        return left;
      case Opcode::NewInstance: {
        const auto& type = program_->classes[instruction.index];
        if (type.kind != ir::Class::Kind::Instance || type.value_layout != nullptr ||
            type.base_class != DeclarationId{}) {
          return std::nullopt;
        }
        auto object = std::make_shared<ConstantObject>(
            instruction.index, std::vector<ConstantValue>(type.field_types.size()));
        return ConstantValue{.kind = ValueKind::Object, .object = std::move(object), .future = {}};
      }
      case Opcode::GetField:
        if (left.kind == ValueKind::Object) {
          return left.object->fields[instruction.index];
        }
        return std::nullopt;
      case Opcode::IsType: {
        const auto& type = program_->runtime_types[instruction.index];
        if (left.kind == ValueKind::Object && eligibility_->IsClassWithoutBase(type)) {
          return ConstantValue{
              .kind = ValueKind::Boolean,
              .scalar =
                  static_cast<std::int64_t>(program_->classes[left.object->type].name == type.name),
              .object = {},
              .future = {},
          };
        }
        return std::nullopt;
      }
      case Opcode::EqualInt:
      case Opcode::NotEqualInt:
      case Opcode::EqualBool:
      case Opcode::NotEqualBool:
      case Opcode::EqualString:
      case Opcode::NotEqualString: {
        if (left.kind != right.kind || left.kind == ValueKind::Unknown) {
          return std::nullopt;
        }
        const auto equal = left.kind == ValueKind::String
                               ? program_->strings[static_cast<std::size_t>(left.scalar)] ==
                                     program_->strings[static_cast<std::size_t>(right.scalar)]
                               : left.scalar == right.scalar;
        const auto positive = instruction.opcode == Opcode::EqualInt ||
                              instruction.opcode == Opcode::EqualBool ||
                              instruction.opcode == Opcode::EqualString;
        return ConstantValue{
            .kind = ValueKind::Boolean,
            .scalar = static_cast<std::int64_t>(equal == positive),
            .object = {},
            .future = {},
        };
      }
      case Opcode::BuiltinCall:
        if (static_cast<Builtin>(instruction.index) == Builtin::BindRuntimeType &&
            left.kind == ValueKind::Future) {
          return left;
        }
        return std::nullopt;
      default:
        return std::nullopt;
    }
  }

  EvaluationStep Raise(EvaluationFrame& frame,
                       const ir::Instruction& instruction,
                       ConstantValue payload) {
    if (instruction.handler) {
      frame.exception = std::move(payload);
      frame.position = program_->functions[frame.function].handlers[*instruction.handler].target;
      ++caught_failures_;
      return EvaluationStep::Advanced;
    }
    frame.result.value = std::move(payload);
    frame.result.failed = true;
    return EvaluationStep::Returned;
  }

  EvaluationStep EvaluateCall(EvaluationFrame& frame,
                              const ir::Instruction& instruction,
                              std::size_t depth) {
    const auto& callee = program_->functions[instruction.index];
    if (callee.is_async && (callee.parameter_count != 0 || HasPendingFuture())) {
      return EvaluationStep::Unsupported;
    }
    auto called =
        Call(instruction.index,
             std::span(frame.values).subspan(instruction.lhs, callee.parameter_count), depth + 1);
    if (!called || (!called->steps.empty() && !callee.is_async)) {
      return EvaluationStep::Unsupported;
    }
    if (callee.is_async) {
      frame.values[instruction.dst] = FutureValue(std::move(*called));
    } else if (called->failed) {
      return Raise(frame, instruction, std::move(called->value));
    } else {
      frame.values[instruction.dst] = called->value;
    }
    return EvaluationStep::Advanced;
  }

  EvaluationStep EvaluateAwait(EvaluationFrame& frame, const ir::Instruction& instruction) {
    auto source = frame.values[instruction.lhs];
    if (std::ranges::any_of(futures_, [&](const auto& future) {
          return future != source.future && future->IsPending();
        })) {
      return EvaluationStep::Unsupported;
    }
    const runtime::TracePosition boundary{
        .function = frame.function,
        .instruction = static_cast<std::uint32_t>(frame.position - 1),
    };
    auto& steps = frame.result.steps;
    if (source.kind == ValueKind::Future) {
      auto& future = *source.future;
      if (future.observed) {
        return EvaluationStep::Unsupported;
      }
      future.observed = true;
      const auto& completion = future.completion;
      for (auto step : completion.steps) {
        step.push_back(boundary);
        steps.push_back(std::move(step));
      }
      steps.push_back({boundary});
      if (completion.failed) {
        return Raise(frame, instruction, completion.value);
      }
      source = completion.value;
    } else {
      steps.push_back({boundary});
    }
    frame.values[instruction.dst] = std::move(source);
    return EvaluationStep::Advanced;
  }

  EvaluationStep EvaluateMicrotask(EvaluationFrame& frame,
                                   const ir::Instruction& instruction,
                                   std::size_t depth) {
    if (static_cast<AsyncOperation>(instruction.index) != AsyncOperation::Microtask ||
        HasPendingFuture()) {
      return EvaluationStep::Unsupported;
    }
    auto callback = Microtask(frame.values[instruction.lhs], depth + 1);
    if (!callback) {
      return EvaluationStep::Unsupported;
    }
    frame.values[instruction.dst] = FutureValue(std::move(*callback));
    return EvaluationStep::Advanced;
  }

  static EvaluationStep EvaluateFieldWrite(EvaluationFrame& frame,
                                           const ir::Instruction& instruction) {
    auto& receiver = frame.values[instruction.dst];
    const auto& value = frame.values[instruction.lhs];
    const auto kind = value.kind;
    if (receiver.kind != ValueKind::Object || kind == ValueKind::Future ||
        kind == ValueKind::Object || kind == ValueKind::Unknown) {
      return EvaluationStep::Unsupported;
    }
    receiver.object->fields[instruction.index] = value;
    return EvaluationStep::Advanced;
  }

  static bool CanStoreConstant(const ConstantValue& value, const frontend::TypeDescriptor& type) {
    using Kind = frontend::TypeDescriptor::Kind;
    if (value.kind == ValueKind::Unknown) {
      return false;
    }
    if (value.kind == ValueKind::Null) {
      return type.nullable || type.kind == Kind::Null || type.kind == Kind::Void ||
             type.kind == Kind::Dynamic;
    }
    switch (type.kind) {
      case Kind::Dynamic:
        return true;
      case Kind::Int:
        return value.kind == ValueKind::Integer;
      case Kind::Bool:
        return value.kind == ValueKind::Boolean;
      case Kind::String:
        return value.kind == ValueKind::String;
      case Kind::Class:
      case Kind::Function:
        return value.kind == ValueKind::Object;
      case Kind::Future:
        return value.kind == ValueKind::Future;
      default:
        return false;
    }
  }

  EvaluationStep EvaluateInstruction(EvaluationFrame& frame,
                                     const ir::Instruction& instruction,
                                     std::size_t depth) {
    auto& values = frame.values;
    switch (instruction.opcode) {
      case Opcode::Return:
        frame.result.value = values[instruction.dst];
        return frame.result.value.kind == ValueKind::Unknown ? EvaluationStep::Unsupported
                                                             : EvaluationStep::Returned;
      case Opcode::Throw:
      case Opcode::Rethrow:
        return values[instruction.lhs].kind == ValueKind::Object
                   ? Raise(frame, instruction, values[instruction.lhs])
                   : EvaluationStep::Unsupported;
      case Opcode::Catch:
        if (!frame.exception) {
          return EvaluationStep::Unsupported;
        }
        values[instruction.dst] = *frame.exception;
        frame.exception.reset();
        return EvaluationStep::Advanced;
      case Opcode::SetField:
        return EvaluateFieldWrite(frame, instruction);
      case Opcode::Call:
        return EvaluateCall(frame, instruction, depth);
      case Opcode::AsyncCall:
        return EvaluateMicrotask(frame, instruction, depth);
      case Opcode::Await:
        return EvaluateAwait(frame, instruction);
      case Opcode::NewFuture:
        if (values[instruction.lhs].kind == ValueKind::Future) {
          return EvaluationStep::Unsupported;
        }
        values[instruction.dst] = FutureValue(
            {.value = values[instruction.lhs], .failed = instruction.rhs != 0, .steps = {}});
        return EvaluationStep::Advanced;
      case Opcode::Jump:
      case Opcode::JumpIfFalse: {
        const auto& condition = values[instruction.lhs];
        const auto unconditional = instruction.opcode == Opcode::Jump;
        if (instruction.index < frame.position ||
            (!unconditional && condition.kind != ValueKind::Boolean)) {
          return EvaluationStep::Unsupported;
        }
        if (unconditional || condition.scalar == 0) {
          frame.position = instruction.index;
        }
        return EvaluationStep::Advanced;
      }
      default:
        break;
    }
    auto value = EvaluateValue(instruction, values);
    if (!value) {
      return EvaluationStep::Unsupported;
    }
    values[instruction.dst] = std::move(*value);
    return EvaluationStep::Advanced;
  }

  std::optional<ConstantCompletion> Call(std::uint32_t index,
                                         std::span<const ConstantValue> arguments,
                                         std::size_t depth) {
    const auto& function = program_->functions[index];
    if (depth > runtime::kNativeFoldedAsyncTraceCapacity || !function.native_symbol.empty() ||
        arguments.size() != function.parameter_count ||
        !eligibility_->HasTypedHandlers(index, function)) {
      return std::nullopt;
    }
    maximum_depth_ = std::max(maximum_depth_, depth);
    EvaluationFrame frame{
        .function = index,
        .values = std::vector<ConstantValue>(function.register_count),
        .result = {},
        .exception = {},
    };
    std::ranges::copy(arguments, frame.values.begin());
    while (frame.position < function.instructions.size() && remaining_ > 0) {
      --remaining_;
      const auto& instruction = function.instructions[frame.position++];
      const auto next = frame.position;
      const auto step = EvaluateInstruction(frame, instruction, depth);
      if (step == EvaluationStep::Unsupported) {
        return std::nullopt;
      }
      if (step == EvaluationStep::Returned) {
        return std::move(frame.result);
      }
      if (frame.position == next &&
          ir::AnalyzeRegisters(instruction, program_->functions).defines_value &&
          !CanStoreConstant(frame.values[instruction.dst], function.value_types[instruction.dst])) {
        return std::nullopt;
      }
    }
    return std::nullopt;
  }

  const ir::Program* program_;
  FailureEligibility* eligibility_;
  std::size_t remaining_ = kMaximumFoldedInstructions;
  std::size_t maximum_depth_ = 0;
  std::size_t caught_failures_ = 0;
  std::vector<std::shared_ptr<ConstantFuture>> futures_;
};

llvm::Constant* EmitPlan(llvm::Module& module,
                         std::uint32_t function,
                         const ConstantCompletion& completion) {
  auto& context = module.getContext();
  auto* word = llvm::Type::getInt32Ty(context);
  auto* integer = llvm::Type::getInt64Ty(context);
  auto* pointer = llvm::PointerType::getUnqual(context);
  auto* position_type = llvm::StructType::get(context, {word, word});
  auto* table_type = llvm::StructType::get(context, {pointer, integer});
  std::vector<llvm::Constant*> steps;
  for (const auto& trace : completion.steps) {
    std::vector<llvm::Constant*> positions;
    for (const auto& position : trace) {
      positions.push_back(llvm::ConstantStruct::get(
          position_type, {
                             llvm::ConstantInt::get(word, position.function),
                             llvm::ConstantInt::get(word, position.instruction),
                         }));
    }
    steps.push_back(
        EmitConstantTable(module, table_type, position_type, positions, "async.failure.trace"));
  }
  auto* plan_type = llvm::StructType::get(context, {table_type, integer, word});
  auto* initializer = llvm::ConstantStruct::get(
      plan_type,
      {
          EmitConstantTable(module, table_type, table_type, steps, "async.failure.steps"),
          llvm::ConstantInt::getSigned(integer, completion.value.scalar),
          llvm::ConstantInt::get(word, function),
      });
  auto* constant =
      new llvm::GlobalVariable(module, plan_type, true, llvm::GlobalValue::PrivateLinkage,
                               initializer, "async.failure.plan");
  constant->setUnnamedAddr(llvm::GlobalValue::UnnamedAddr::Global);
  return constant;
}

llvm::Function* EmitFoldedEntry(llvm::Module& module,
                                llvm::Function& original,
                                llvm::Constant* plan,
                                std::size_t maximum_depth) {
  const auto name = original.getName().str();
  original.setName(name + ".full");
  auto* entry =
      llvm::Function::Create(original.getFunctionType(), original.getLinkage(), name, module);
  entry->setCallingConv(original.getCallingConv());
  original.replaceAllUsesWith(entry);
  Builder builder(llvm::BasicBlock::Create(module.getContext(), "entry", entry));
  auto* ordinary = llvm::BasicBlock::Create(module.getContext(), "observed", entry);
  auto* folded = llvm::BasicBlock::Create(module.getContext(), "folded", entry);
  auto* execution = entry->getArg(0);
  const auto address = [&](std::size_t offset) {
    return builder.CreateConstGEP1_64(builder.getInt8Ty(), execution, offset);
  };
  using runtime::NativeMemoryLayout;
  auto* depth =
      builder.CreateLoad(builder.getInt64Ty(), address(NativeMemoryLayout::kExecutionDepth));
  auto* control =
      builder.CreateLoad(builder.getPtrTy(), address(NativeMemoryLayout::kExecutionControlState));
  MarkInvariant(*control);
  auto* pending = LoadNativeRequests(builder, control);
  auto* available = HasNativeStackBudget(
      builder, {.depth = depth, .limit_address = address(NativeMemoryLayout::kExecutionStackLimit)},
      {.additional_frames = maximum_depth - 1});
  builder.CreateCondBr(
      builder.CreateAnd(available, builder.CreateICmpEQ(pending, builder.getInt8(0))), folded,
      ordinary);
  builder.SetInsertPoint(folded);
  auto* result = builder.CreateAlloca(builder.getPtrTy());
  auto helper =
      module.getOrInsertFunction(runtime::kNativeFoldedAsyncSymbol, builder.getInt8Ty(),
                                 builder.getPtrTy(), builder.getPtrTy(), builder.getPtrTy());
  auto* status = builder.CreateCall(helper, {execution, plan, result});
  ReturnOnFailure(builder, *entry, status);
  builder.CreateStore(builder.CreateLoad(builder.getPtrTy(), result), entry->getArg(1));
  builder.CreateRet(status);
  builder.SetInsertPoint(ordinary);
  builder.CreateRet(builder.CreateCall(&original, {execution, entry->getArg(1)}));
  return entry;
}

}  // namespace

void FoldAsyncFailureRecovery(llvm::Module& module,
                              const ir::Program& program,
                              const FieldTargets& field_targets,
                              FunctionDeclarations& functions) {
  FailureEligibility eligibility(program, field_targets);
  for (std::size_t index = 0; index < program.functions.size(); ++index) {
    const auto& function = program.functions[index];
    if (!function.is_async || function.parameter_count != 0 || function.handlers.empty()) {
      continue;
    }
    FailureEvaluator evaluator(program, eligibility);
    const auto completion = evaluator.Evaluate(static_cast<std::uint32_t>(index));
    if (completion) {
      auto* entry =
          EmitFoldedEntry(module, *functions.baseline[index].body,
                          EmitPlan(module, static_cast<std::uint32_t>(index), *completion),
                          evaluator.maximum_depth());
      functions.baseline[index].body = entry;
      functions.optimized[index].body = entry;
    }
  }
}

}  // namespace vela::compiler::native
