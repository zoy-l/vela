#include "compiler/native/array_analysis.h"

#include <algorithm>
#include <bit>
#include <cstddef>
#include <cstdint>
#include <numeric>
#include <optional>
#include <span>
#include <utility>
#include <vector>

#include "base/builtin.h"
#include "base/byte_access.h"
#include "base/callable.h"
#include "base/declaration.h"
#include "base/layout_description.h"
#include "base/native_program_mode.h"
#include "base/opcode.h"
#include "compiler/frontend/typing/semantic_model.h"
#include "compiler/ir/analysis.h"
#include "compiler/ir/ir.h"
#include "compiler/native/array_capacity_analysis.h"
#include "compiler/native/integer_range_analysis.h"

namespace vela::compiler::native {
namespace {

enum class ArrayCallDomain : std::uint8_t { Generic, DirectCalls };
enum class ArrayAccessUse : std::uint8_t { Both, Elements, FixedStorage };

class ArrayAliases final {
 public:
  explicit ArrayAliases(const ir::Program& program, ArrayCallDomain domain)
      : initializers_(program.functions.size(), false),
        closed_(program.native_mode == NativeProgramMode::Closed),
        calls_(domain == ArrayCallDomain::DirectCalls) {
    auto count = program.global_initializers.size();
    for (const auto& function : program.functions) {
      offsets_.push_back(count);
      count += function.register_count;
    }
    parents_.resize(count);
    ranks_.resize(count);
    std::ranges::iota(parents_, std::size_t{0});
    for (std::size_t index = 0; index < program.functions.size(); ++index) {
      for (const auto& instruction : program.functions.at(index).instructions) {
        MergeInstruction(index, instruction, program);
      }
    }
    if (closed_) {
      for (std::size_t global = 0; global < program.global_initializers.size(); ++global) {
        if (IsReactiveGlobal(program.global_flags[global])) {
          // GetGlobal 返回响应式单元，初始化器返回的数组不会成为该槽的别名。
          continue;
        }
        const auto index = program.global_initializers.at(global);
        initializers_.at(index) = true;
        for (const auto& instruction : program.functions.at(index).instructions) {
          if (instruction.opcode == Opcode::Return) {
            Unite(Node(index, instruction.dst), global);
          }
        }
      }
    }
  }

  [[nodiscard]] std::size_t size() const { return parents_.size(); }
  [[nodiscard]] std::size_t Node(std::size_t function, ir::RegisterId reg) const {
    return offsets_.at(function) + reg;
  }
  [[nodiscard]] bool IsGlobalAccess(std::size_t function, Opcode opcode) const {
    return closed_ && (opcode == Opcode::GetGlobal || opcode == Opcode::SetGlobal ||
                       (opcode == Opcode::Return && initializers_.at(function)));
  }
  [[nodiscard]] const ir::Function* FindArrayCallee(const ir::Instruction& instruction,
                                                    const ir::Program& program) const {
    if (!calls_ || instruction.opcode != Opcode::Call) {
      return nullptr;
    }
    const auto& callee = program.functions[instruction.index];
    // 异常处理不改变同步实参别名；handler 内的未知使用仍按逃逸处理。
    // 数值 CFG 分析不跨异常边，不能把它的资格谓词用于此处的别名合并。
    return callee.native_symbol.empty() && !callee.is_async ? &callee : nullptr;
  }

  std::size_t Find(std::size_t reg) {
    while (reg != parents_.at(reg)) {
      auto& parent = parents_.at(reg);
      parent = parents_.at(parent);
      reg = parent;
    }
    return reg;
  }

 private:
  void MergeInstruction(std::size_t index,
                        const ir::Instruction& instruction,
                        const ir::Program& program) {
    const auto local = [&](ir::RegisterId reg) { return Node(index, reg); };
    if (instruction.opcode == Opcode::Move) {
      Unite(local(instruction.dst), local(instruction.lhs));
    } else if (closed_ && instruction.opcode == Opcode::GetGlobal) {
      Unite(local(instruction.dst), instruction.index);
    } else if (closed_ && instruction.opcode == Opcode::SetGlobal) {
      Unite(local(instruction.lhs), instruction.index);
    } else if (const auto* callee = FindArrayCallee(instruction, program)) {
      for (ir::RegisterId parameter = 0; parameter < callee->parameter_count; ++parameter) {
        Unite(local(instruction.lhs + parameter), Node(instruction.index, parameter));
      }
    }
  }

  void Unite(std::size_t first, std::size_t second) {
    auto left = Find(first);
    auto right = Find(second);
    if (left == right) {
      return;
    }
    if (ranks_.at(left) < ranks_.at(right)) {
      std::swap(left, right);
    }
    parents_.at(right) = left;
    if (ranks_.at(left) == ranks_.at(right)) {
      ++ranks_.at(left);
    }
  }

  std::vector<std::size_t> offsets_;
  std::vector<bool> initializers_;
  bool closed_;
  bool calls_;
  std::vector<std::size_t> parents_;
  std::vector<std::uint8_t> ranks_;
};

struct ArrayFunctionFlow final {
  std::vector<std::vector<std::size_t>> users;
  std::vector<std::size_t> definitions;
  std::vector<std::size_t> writes;
  std::vector<std::uint64_t> bits;
  std::vector<std::uint64_t> array_bits;
  std::vector<std::size_t> work;
  std::vector<std::uint8_t> queued;
};

std::span<const std::uint64_t> IntegerBits(const ir::Function& function,
                                           ArrayFunctionFlow& flow,
                                           std::span<const std::uint64_t> arrays) {
  auto& bits = flow.bits;
  bits.assign(function.register_count, 0);
  std::fill_n(bits.begin(), function.parameter_count, kUnknownArrayElementBits);
  const auto result_bits = [&](const ir::Instruction& instruction) {
    switch (instruction.opcode) {
      case Opcode::LoadInt:
        return std::bit_cast<std::uint64_t>(instruction.immediate);
      case Opcode::Move:
        return bits[instruction.lhs];
      case Opcode::GetIndex:
        return arrays[instruction.lhs];
      case Opcode::BitAndInt:
        return bits[instruction.lhs] & bits[instruction.rhs];
      case Opcode::BitOrInt:
      case Opcode::BitXorInt:
        return bits[instruction.lhs] | bits[instruction.rhs];
      default:
        return kUnknownArrayElementBits;
    }
  };
  auto& pending = flow.work;
  auto& queued = flow.queued;
  pending = flow.definitions;
  queued.assign(function.instructions.size(), 0);
  for (const auto index : pending) {
    queued[index] = 1;
  }
  // 位集合从空集单调增长；每个位最多加入一次。反向使用表避免按函数大小反复全表扫描。
  while (!pending.empty()) {
    const auto index = pending.back();
    pending.pop_back();
    queued.at(index) = 0;
    const auto& instruction = function.instructions.at(index);
    auto& current = bits.at(instruction.dst);
    const auto combined = current | result_bits(instruction);
    if (current == combined) {
      continue;
    }
    current = combined;
    for (const auto user : flow.users[instruction.dst]) {
      auto& scheduled = queued.at(user);
      if (scheduled == 0) {
        scheduled = 1;
        pending.push_back(user);
      }
    }
  }
  return bits;
}

bool IsIntegerArray(std::uint32_t type, const ir::Program& program) {
  const auto& layouts = program.layouts;
  const auto& element = layouts.arrays[layouts.array_types[type]].element;
  return element.kind == layout::Type::Kind::Int && !element.nullable;
}

bool IsPrivateArrayAllocation(Opcode opcode) {
  return opcode == Opcode::NewReservedArray || opcode == Opcode::NewMapResultArray;
}

bool IsArrayAllocationOpcode(Opcode opcode) {
  return opcode == Opcode::NewArray || opcode == Opcode::NewDynamicArray ||
         IsPrivateArrayAllocation(opcode);
}

bool HasLocalArrayDefinition(const ir::Instruction& instruction, const ir::Program& program) {
  return IsArrayAllocationOpcode(instruction.opcode) && IsIntegerArray(instruction.index, program);
}

struct ArrayAccess final {
  ir::RegisterId reg;
  ArrayAccessUse use;
  bool private_result = false;
};

std::optional<ArrayAccess> ClassifyArrayAccess(const ir::Instruction& instruction) {
  switch (instruction.opcode) {
    case Opcode::Move:
    case Opcode::GetIndex:
      return ArrayAccess{
          .reg = instruction.lhs,
          .use = ArrayAccessUse::Both,
          .private_result = true,
      };
    case Opcode::CheckRecordIndex:
    case Opcode::GetRecordField:
      return ArrayAccess{.reg = instruction.lhs, .use = ArrayAccessUse::Both};
    case Opcode::SetIndex:
      return ArrayAccess{
          .reg = instruction.dst,
          .use = ArrayAccessUse::Both,
          .private_result = instruction.dst != instruction.rhs,
      };
    case Opcode::SetRecordField:
      return ArrayAccess{.reg = instruction.dst, .use = ArrayAccessUse::Both};
    case Opcode::PushRecord:
      return ArrayAccess{.reg = instruction.lhs, .use = ArrayAccessUse::Elements};
    case Opcode::BuiltinCall:
      if (IsArrayMetadataRead(static_cast<Builtin>(instruction.index))) {
        return ArrayAccess{
            .reg = instruction.lhs,
            .use = ArrayAccessUse::Both,
            .private_result = true,
        };
      }
      switch (static_cast<Builtin>(instruction.index)) {
        case Builtin::ArrayReserve:
        case Builtin::ArrayClear:
        case Builtin::ArrayPush:
          return ArrayAccess{
              .reg = instruction.lhs,
              .use = ArrayAccessUse::Elements,
              .private_result = true,
          };
        case Builtin::ArraySlice:
        case Builtin::ArrayIncludes:
        case Builtin::ArrayFindInt:
        case Builtin::ArrayTrySumInt:
        case Builtin::ArrayIntegerDifferencesFit:
        case Builtin::ArrayPredicateCanInline:
          return ArrayAccess{.reg = instruction.lhs, .use = ArrayAccessUse::FixedStorage};
        default:
          return std::nullopt;
      }
    default:
      return std::nullopt;
  }
}

struct ArrayElementState final {
  bool local = false;
  bool escaped = false;
  std::uint64_t bits = 0;
};

struct ArrayStorageState final {
  bool local = false;
  bool escaped = false;
  std::optional<std::uint32_t> minimum_length;
};

struct ArrayStorageFacts final {
  std::vector<std::vector<std::uint8_t>> fixed;
  std::vector<std::vector<std::optional<std::uint32_t>>> minimum_lengths;
};

struct ArrayDomainFacts final {
  std::vector<std::vector<std::uint64_t>> bits;
  ArrayStorageFacts storage;
};

void RecordArrayDefinition(ArrayStorageState& array, const ir::Instruction& instruction);
ArrayStorageFacts CollectArrayStorageFacts(const ir::Program& program,
                                           ArrayAliases& aliases,
                                           std::span<const ArrayStorageState> states,
                                           ArrayCallDomain domain);

void ArrayRegisterBits(const ir::Function& function,
                       std::size_t function_index,
                       ArrayAliases& aliases,
                       std::span<const ArrayElementState> arrays,
                       std::vector<std::uint64_t>& bits) {
  const auto count = function.register_count;
  bits.assign(count, kUnknownArrayElementBits);
  for (ir::RegisterId reg = 0; reg < count; ++reg) {
    const auto& array = arrays[aliases.Find(aliases.Node(function_index, reg))];
    if (array.local && !array.escaped) {
      bits.at(reg) = array.bits;
    }
  }
}

bool IsArrayWrite(const ir::Instruction& instruction) {
  return instruction.opcode == Opcode::SetIndex ||
         ir::IsBuiltinCall(instruction, Builtin::ArrayPush);
}

std::pair<ir::RegisterId, ir::RegisterId> ArrayWriteOperands(const ir::Instruction& instruction) {
  if (instruction.opcode == Opcode::SetIndex) {
    return {instruction.dst, instruction.rhs};
  }
  return {instruction.lhs, instruction.lhs + 1};
}

struct LocalArrayValue final {
  std::size_t definition = 0;
  std::size_t identity = 0;
  std::optional<std::size_t> integer_array;
};

bool IsPlainInt(const frontend::TypeDescriptor& type) {
  return type.kind == frontend::TypeDescriptor::Kind::Int && !type.nullable;
}

bool IsIntegerArrayRead(const ir::Instruction& instruction, const ir::Program& program) {
  return instruction.opcode == Opcode::GetIndex &&
         instruction.array_type != ir::kInvalidArrayType &&
         IsIntegerArray(instruction.array_type, program);
}

template <class Lookup>
LocalArrayValue ArrayDefinition(const ir::Instruction& instruction,
                                const ir::Function& function,
                                const ir::Program& program,
                                std::size_t identity,
                                const Lookup& local) {
  const auto& types = function.value_types;
  // Move 保留值身份。其他定义建立新身份，旧元素不能替换到重新绑定的数组中。
  if (instruction.opcode == Opcode::Move &&
      types[instruction.lhs].kind == types[instruction.dst].kind) {
    return local(instruction.lhs);
  }
  LocalArrayValue result{.identity = identity, .integer_array = std::nullopt};
  if (IsIntegerArrayRead(instruction, program) && IsPlainInt(types[instruction.dst])) {
    result.integer_array = local(instruction.lhs).identity;
  }
  return result;
}

class ArrayDomainAnalysis final {
 public:
  explicit ArrayDomainAnalysis(const ir::Program& program,
                               ArrayCallDomain domain,
                               std::span<const std::vector<ir::RegisterAccess>> accesses,
                               ArrayAnalysisMode mode,
                               std::span<const std::uint8_t> roots = {},
                               std::span<const IntegerRangeFacts> ranges = {})
      : program_(&program),
        domain_(domain),
        aliases_(program, domain),
        roots_(roots),
        ranges_(ranges),
        arrays_(aliases_.size()),
        track_storage_(mode != ArrayAnalysisMode::Elements),
        storage_(track_storage_ ? aliases_.size() : 0),
        accesses_(accesses),
        readers_(aliases_.size()),
        flows_(program.functions.size()),
        queued_(program.functions.size()) {
    for (std::size_t index = 0; index < program.functions.size(); ++index) {
      InitializeFunction(index);
    }
    for (auto& readers : readers_) {
      std::ranges::sort(readers);
      const auto duplicates = std::ranges::unique(readers);
      readers.erase(duplicates.begin(), duplicates.end());
    }
  }

  ArrayDomainFacts Run() {
    // 数组之间的复制共用同一单调位集合；未知输入先污染别名组，再经读取依赖传播。
    // 只有发生增长的组才唤醒其读者，避免逐轮扫描整个程序。
    while (!pending_.empty()) {
      const auto index = pending_.back();
      pending_.pop_back();
      queued_[index] = 0;
      PropagateFunction(index);
    }
    std::vector<std::vector<std::uint64_t>> result;
    result.reserve(program_->functions.size());
    for (std::size_t index = 0; index < program_->functions.size(); ++index) {
      ArrayRegisterBits(program_->functions[index], index, aliases_, arrays_,
                        result.emplace_back());
    }
    return {
        .bits = std::move(result),
        .storage = track_storage_ ? CollectArrayStorageFacts(*program_, aliases_, storage_, domain_)
                                  : ArrayStorageFacts{},
    };
  }

 private:
  std::size_t Group(std::size_t function, ir::RegisterId reg) {
    return aliases_.Find(aliases_.Node(function, reg));
  }

  void InitializeDefinition(std::size_t index, const ir::Instruction& instruction) {
    const auto group = Group(index, instruction.dst);
    if (track_storage_) {
      RecordArrayDefinition(storage_[group], instruction);
    }
    if (instruction.opcode != Opcode::Move && !aliases_.IsGlobalAccess(index, instruction.opcode)) {
      auto& array = arrays_[group];
      const auto local = HasLocalArrayDefinition(instruction, *program_);
      array.local |= local;
      array.escaped |= !local && instruction.opcode != Opcode::LoadNull;
    }
  }

  void InitializeFunction(std::size_t index) {
    const auto& function = program_->functions[index];
    auto& flow = flows_[index];
    for (std::size_t position = 0; position < function.instructions.size(); ++position) {
      if (IsArrayWrite(function.instructions[position])) {
        flow.writes.push_back(position);
      }
    }
    const auto writes = !flow.writes.empty();
    if (writes) {
      flow.users.resize(function.register_count);
      pending_.push_back(index);
      queued_[index] = 1;
    }
    if (roots_.empty() || roots_[index] != 0) {
      for (ir::RegisterId reg = 0; reg < function.parameter_count; ++reg) {
        const auto group = Group(index, reg);
        arrays_[group].escaped = true;
        if (track_storage_) {
          storage_[group].escaped = true;
        }
      }
    }
    for (std::size_t position = 0; position < function.instructions.size(); ++position) {
      InitializeInstruction(index, position);
    }
  }

  void InitializeInstruction(std::size_t index, std::size_t position) {
    const auto& instruction = program_->functions[index].instructions[position];
    const auto& access = accesses_[index][position];
    auto& flow = flows_[index];
    const auto writes = !flow.writes.empty();
    if (writes && instruction.opcode == Opcode::GetIndex) {
      readers_[Group(index, instruction.lhs)].push_back(index);
    }
    const auto global_access = aliases_.IsGlobalAccess(index, instruction.opcode);
    const auto call_access = aliases_.FindArrayCallee(instruction, *program_) != nullptr;
    if (access.defines_value) {
      InitializeDefinition(index, instruction);
      if (writes) {
        flow.definitions.push_back(position);
      }
    }
    const auto array_access = ClassifyArrayAccess(instruction);
    ir::ForEachUse(instruction, access, [&](ir::RegisterId reg) {
      if (writes && access.defines_value) {
        flow.users[reg].push_back(position);
      }
      const auto group = Group(index, reg);
      const auto array_use = array_access && array_access->reg == reg
                                 ? array_access->use
                                 : std::optional<ArrayAccessUse>{};
      if ((domain_ == ArrayCallDomain::DirectCalls && global_access) ||
          (!global_access && !call_access &&
           (!array_use || *array_use == ArrayAccessUse::FixedStorage))) {
        arrays_[group].escaped = true;
      }
      if (track_storage_ && !call_access &&
          (!array_use || *array_use == ArrayAccessUse::Elements)) {
        storage_[group].escaped = true;
      }
    });
  }

  void MergeBits(ArrayElementState& array,
                 std::uint64_t added,
                 std::span<const std::size_t> readers) {
    auto& bits = array.bits;
    const auto combined = bits | added;
    if (bits == combined) {
      return;
    }
    bits = combined;
    for (const auto reader : readers) {
      if (queued_[reader] == 0) {
        queued_[reader] = 1;
        pending_.push_back(reader);
      }
    }
  }

  void PropagateFunction(std::size_t index) {
    const auto& function = program_->functions[index];
    auto& flow = flows_[index];
    ArrayRegisterBits(function, index, aliases_, arrays_, flow.array_bits);
    const auto values = IntegerBits(function, flow, flow.array_bits);
    for (const auto position : flow.writes) {
      const auto& instruction = function.instructions[position];
      const auto [array, value] = ArrayWriteOperands(instruction);
      const auto group = Group(index, array);
      auto bits = values[value];
      if (!ranges_.empty() && instruction.opcode == Opcode::SetIndex) {
        const auto& range = ranges_[index].writes[position];
        if (!range.isEmptySet() && range.getSignedMin().isNonNegative()) {
          const auto maximum = range.getUnsignedMax().getZExtValue();
          const auto mask = maximum == 0 ? 0
                                         : kUnknownArrayElementBits >>
                                               static_cast<unsigned>(std::countl_zero(maximum));
          bits &= mask;
        }
      }
      MergeBits(arrays_[group], bits, readers_[group]);
    }
  }

  const ir::Program* program_;
  ArrayCallDomain domain_;
  ArrayAliases aliases_;
  std::span<const std::uint8_t> roots_;
  std::span<const IntegerRangeFacts> ranges_;
  std::vector<ArrayElementState> arrays_;
  bool track_storage_;
  std::vector<ArrayStorageState> storage_;
  std::span<const std::vector<ir::RegisterAccess>> accesses_;
  std::vector<std::vector<std::size_t>> readers_;
  std::vector<ArrayFunctionFlow> flows_;
  std::vector<std::size_t> pending_;
  std::vector<std::uint8_t> queued_;
};

void RecordArrayDefinition(ArrayStorageState& array, const ir::Instruction& instruction) {
  // slice 创建独立固定存储，但会读取来源元素；元素位分析不能把它当作已知 int[] 构造。
  const auto allocation = IsArrayAllocationOpcode(instruction.opcode) ||
                          ir::IsBuiltinCall(instruction, Builtin::ArraySlice);
  if (!allocation) {
    array.escaped |= instruction.opcode != Opcode::Move;
    return;
  }
  const auto length = instruction.opcode == Opcode::NewArray
                          ? std::optional(static_cast<std::uint32_t>(instruction.immediate))
                          : std::nullopt;
  if (!array.local) {
    array.minimum_length = length;
  } else if (array.minimum_length && length) {
    array.minimum_length = std::min(*array.minimum_length, *length);
  } else {
    array.minimum_length.reset();
  }
  array.local = true;
}

ArrayStorageFacts CollectArrayStorageFacts(const ir::Program& program,
                                           ArrayAliases& aliases,
                                           std::span<const ArrayStorageState> states,
                                           ArrayCallDomain domain) {
  const auto track_lengths = domain == ArrayCallDomain::DirectCalls;
  ArrayStorageFacts result{
      .fixed = std::vector<std::vector<std::uint8_t>>(program.functions.size()),
      .minimum_lengths = std::vector<std::vector<std::optional<std::uint32_t>>>(
          track_lengths ? program.functions.size() : 0),
  };
  for (std::size_t index = 0; index < program.functions.size(); ++index) {
    const auto& function = program.functions[index];
    auto& fixed = result.fixed[index];
    fixed.resize(function.register_count);
    std::span<std::optional<std::uint32_t>> lengths;
    if (track_lengths) {
      auto& function_lengths = result.minimum_lengths[index];
      function_lengths.resize(function.register_count);
      lengths = function_lengths;
    }
    for (ir::RegisterId reg = 0; reg < function.register_count; ++reg) {
      const auto& array = states[aliases.Find(aliases.Node(index, reg))];
      const auto fixed_storage =
          function.value_types[reg].kind == frontend::TypeDescriptor::Kind::Array && array.local &&
          !array.escaped;
      fixed[reg] = static_cast<std::uint8_t>(fixed_storage);
      if (track_lengths && fixed_storage) {
        lengths[reg] = array.minimum_length;
      }
    }
  }
  return result;
}

std::vector<ArrayAccessFacts> PackArrayAccessFacts(ArrayDomainFacts domain) {
  auto& bits = domain.bits;
  auto& fixed = domain.storage.fixed;
  const auto has_fixed_storage = !fixed.empty();
  std::vector<ArrayAccessFacts> facts;
  facts.reserve(bits.size());
  for (std::size_t index = 0; index < bits.size(); ++index) {
    facts.push_back({
        .element_bits = std::move(bits[index]),
        .fixed_storage = has_fixed_storage ? std::move(fixed[index]) : std::vector<std::uint8_t>{},
        .no_overflow = {},
        .in_bounds = {},
        .reserved_pushes = {},
        .reserved_copies = {},
        .integer_sums = {},
        .weighted_sums = {},
    });
  }
  return facts;
}

std::vector<std::uint8_t> FindClosedRangeRoots(const ir::Program& program, ArrayAnalysisMode mode) {
  std::vector<std::uint8_t> roots(program.functions.size());
  for (std::size_t index = 0; index < roots.size(); ++index) {
    const auto& function = program.functions[index];
    const auto named_entry = mode == ArrayAnalysisMode::NamedEntryRanges &&
                             (!function.signature || function.signature->hidden_parameters == 0);
    roots[index] = static_cast<std::uint8_t>(named_entry || function.is_exported ||
                                             function.parameter_count == 0 ||
                                             !ir::CanAnalyzeSynchronousFunction(function));
  }
  const auto expose = [&](std::uint32_t target) { roots[target] = 1; };
  // callable、接口、构造器及属性入口可绕开直接调用边，因此参数必须保留完整类型域。
  for (const auto& type : program.classes) {
    ir::ForEachClassFunction(
        type, [&](std::uint32_t target, ir::ClassFunctionKind /*kind*/) { expose(target); });
  }
  for (const auto& member : program.members) {
    ir::ForEachPropertyFunction(member, expose);
  }
  for (const auto& plan : program.json_decode_plans) {
    if (plan.constructor != kInvalidFunctionTarget) {
      expose(plan.constructor);
    }
  }
  return roots;
}

std::vector<std::uint8_t> ProveArrayAccessBounds(
    const ir::Function& function,
    const IntegerRangeFacts& integers,
    std::span<const std::optional<std::uint32_t>> lengths) {
  std::vector<std::uint8_t> in_bounds(function.instructions.size());
  for (std::size_t position = 0; position < function.instructions.size(); ++position) {
    const auto& instruction = function.instructions[position];
    if (instruction.opcode != Opcode::GetIndex && instruction.opcode != Opcode::SetIndex &&
        instruction.opcode != Opcode::CheckRecordIndex) {
      continue;
    }
    const auto reg = instruction.opcode != Opcode::SetIndex ? instruction.lhs : instruction.dst;
    const auto length = lengths[reg];
    const auto& range = integers.indices[position];
    if (length && !range.isEmptySet() && range.getUnsignedMax().ult(*length)) {
      in_bounds[position] = 1;
    }
  }
  return in_bounds;
}

}  // namespace

ProgramArrayAccessFacts AnalyzeArrayAccess(
    const ir::Program& program,
    ArrayAnalysisMode mode,
    std::span<const std::vector<std::uint8_t>> initialized_globals) {
  const auto track_storage = mode != ArrayAnalysisMode::Elements;
  if (!track_storage) {
    const auto has_integer_array =
        std::ranges::any_of(program.functions, [&](const auto& function) {
          return std::ranges::any_of(function.instructions, [&](const auto& instruction) {
            return HasLocalArrayDefinition(instruction, program);
          });
        });
    if (!has_integer_array) {
      return {.generic = std::vector<ArrayAccessFacts>(program.functions.size()), .closed = {}};
    }
  }
  std::vector<std::vector<ir::RegisterAccess>> accesses(program.functions.size());
  for (std::size_t index = 0; index < program.functions.size(); ++index) {
    accesses[index] = ir::AnalyzeRegisterAccesses(program.functions[index], program.functions);
  }
  auto generic = PackArrayAccessFacts(
      ArrayDomainAnalysis(program, ArrayCallDomain::Generic, accesses, mode).Run());
  ProgramArrayAccessFacts result{.generic = std::move(generic), .closed = {}};
  if (track_storage) {
    for (std::size_t index = 0; index < program.functions.size(); ++index) {
      const std::span<const std::uint8_t> ready = initialized_globals.empty()
                                                      ? std::span<const std::uint8_t>{}
                                                      : initialized_globals[index];
      auto& facts = result.generic[index];
      const auto& function = program.functions[index];
      facts.reserved_pushes = FindReservedArrayPushes(function, accesses[index], ready,
                                                      &facts.reserved_copies, &facts.integer_sums);
      if (mode == ArrayAnalysisMode::Ranges) {
        facts.weighted_sums = FindWeightedArraySums(function, program);
      }
      const auto has_non_integer_storage = [&](const auto& loop) {
        const auto& layouts = program.layouts;
        const auto& array = layouts.arrays[layouts.array_types[loop.array_type]];
        return array.record_fields != 0 || array.element.kind != layout::Type::Kind::Int ||
               array.element.nullable;
      };
      std::erase_if(facts.reserved_copies, has_non_integer_storage);
      std::erase_if(facts.integer_sums, has_non_integer_storage);
    }
  }
  if (mode != ArrayAnalysisMode::Ranges && mode != ArrayAnalysisMode::NamedEntryRanges) {
    return result;
  }
  auto roots = FindClosedRangeRoots(program, mode);
  IntegerRangeAnalysis range_analysis(program, roots, accesses);
  auto integers = range_analysis.Run();
  auto direct =
      ArrayDomainAnalysis(program, ArrayCallDomain::DirectCalls, accesses, mode, roots, integers)
          .Run();
  integers = range_analysis.Run(direct.bits);
  auto& closed = result.closed;
  closed.roots = std::move(roots);
  closed.reachable.reserve(program.functions.size());
  closed.parameters.reserve(program.functions.size());
  const auto lengths = std::move(direct.storage.minimum_lengths);
  closed.functions = PackArrayAccessFacts(std::move(direct));
  for (std::size_t index = 0; index < program.functions.size(); ++index) {
    auto& access = closed.functions[index];
    auto& integer = integers[index];
    access.in_bounds = ProveArrayAccessBounds(program.functions[index], integer, lengths[index]);
    access.no_overflow = std::move(integer.no_overflow);
    closed.reachable.push_back(static_cast<std::uint8_t>(integer.reachable));
    closed.parameters.push_back(std::move(integer.parameters));
    const auto& generic_bits = result.generic[index].element_bits;
    for (std::size_t reg = 0; reg < generic_bits.size(); ++reg) {
      access.element_bits[reg] &= generic_bits[reg];
    }
  }
  return result;
}

std::vector<std::uint8_t> FindRangePreservingArrayWrites(const ir::Function& function,
                                                         const ir::Program& program) {
  const auto& code = function.instructions;
  // 同一基本块中必须先有整数读取再有写入，纯构造函数无需建立控制流图。
  const auto first_read = std::ranges::find_if(
      code, [&](const auto& instruction) { return IsIntegerArrayRead(instruction, program); });
  if (std::ranges::none_of(first_read, code.end(), IsArrayWrite)) {
    return {};
  }
  const auto graph = ir::BuildFlowGraph(function);
  const auto accesses = ir::AnalyzeRegisterAccesses(function, program.functions);
  std::vector<LocalArrayValue> values(function.register_count);
  std::vector<std::uint8_t> preserves(code.size());
  std::size_t next_identity = function.register_count;
  for (const auto& block : graph.blocks) {
    const auto local = [&](ir::RegisterId reg) {
      const auto& value = values[reg];
      return value.definition > block.begin
                 ? value
                 : LocalArrayValue{.identity = reg, .integer_array = std::nullopt};
    };
    for (auto index = block.begin; index < block.end; ++index) {
      const auto& instruction = code[index];
      if (IsArrayWrite(instruction)) {
        const auto [array, input] = ArrayWriteOperands(instruction);
        preserves[index] =
            static_cast<std::uint8_t>(IsPlainInt(function.value_types[input]) &&
                                      local(input).integer_array == local(array).identity);
      }
      const auto& access = accesses[index];
      ir::ForEachDefinition(instruction, access, [&](ir::RegisterId reg) {
        auto& value = values[reg];
        value = reg == instruction.dst && access.defines_value
                    ? ArrayDefinition(instruction, function, program, next_identity, local)
                    : LocalArrayValue{.identity = next_identity, .integer_array = std::nullopt};
        value.definition = index + 1;
        ++next_identity;
      });
    }
  }
  return preserves;
}

namespace {

std::optional<ir::RegisterId> PrivateArrayOperand(const ir::Instruction& instruction,
                                                  const ir::RegisterFlow& flow,
                                                  FrameStorageLifetime lifetime) {
  if (instruction.opcode == Opcode::Move && flow.definitions[instruction.dst].count != 1) {
    return std::nullopt;
  }
  const auto access = ClassifyArrayAccess(instruction);
  if (access && (lifetime == FrameStorageLifetime::LastAllocation || access->private_result)) {
    return access->reg;
  }
  if (lifetime == FrameStorageLifetime::RootedResult && instruction.opcode == Opcode::BuiltinCall) {
    switch (static_cast<Builtin>(instruction.index)) {
      case Builtin::ArrayFilterIntLess:
        return instruction.lhs + 1;
      case Builtin::ArrayPushMany:
      case Builtin::ArrayUnshift:
      case Builtin::ArraySplice:
        return instruction.lhs;
      default:
        break;
    }
  }
  return std::nullopt;
}

bool IsFrameArrayUse(const ir::Instruction& instruction,
                     const ir::RegisterFlow& flow,
                     std::size_t candidate,
                     const ir::RegisterAccess& access,
                     FrameStorageLifetime lifetime) {
  const auto operand = PrivateArrayOperand(instruction, flow, lifetime);
  bool escapes = false;
  ir::ForEachUse(instruction, access, [&](ir::RegisterId reg) {
    if (operand != reg && flow.OriginDefinition(reg) == candidate) {
      escapes = true;
    }
  });
  return !escapes;
}

bool HasFrameArrayEffects(const ir::Function& function, const ir::Instruction& instruction) {
  if (instruction.opcode == Opcode::Return) {
    // 同步 typed return 只写结果；擦除结构体返回仍会装箱。
    return function.value_types[instruction.dst].value_layout == nullptr ||
           function.return_type.value_layout != nullptr;
  }
  const auto effects = ir::AnalyzeEffects(function, instruction);
  return !effects.MayCollectOnSuccess() &&
         (!effects.writes_state || ir::IsBuiltinCall(instruction, Builtin::ArrayClear));
}

std::optional<std::size_t> FindEntryArray(std::span<const ir::Instruction> code) {
  std::optional<std::size_t> candidate;
  for (std::size_t index = 0; index < code.size(); ++index) {
    const auto& instruction = code[index];
    if (IsJumpOpcode(instruction.opcode) || instruction.opcode == Opcode::Return) {
      break;
    }
    if (ir::IsBuiltinCall(instruction, Builtin::ArraySlice) ||
        IsPrivateArrayAllocation(instruction.opcode) ||
        (instruction.opcode == Opcode::NewArray && instruction.immediate == 0)) {
      candidate = index;
    }
  }
  return candidate;
}

bool IsPrivateSliceMutation(const ir::Function& function,
                            const ir::Instruction& instruction,
                            std::span<const ir::RegisterUse> uses) {
  using Kind = frontend::TypeDescriptor::Kind;
  const auto builtin = static_cast<Builtin>(instruction.index);
  const auto& result = function.value_types[instruction.dst];
  // pop/shift 的标量结果不装箱。reverse 返回 receiver，只有结果未被使用才能直接消费所有权。
  return ((builtin == Builtin::ArrayPop || builtin == Builtin::ArrayShift) &&
          (result.kind == Kind::Int || result.kind == Kind::Double || result.kind == Kind::Bool)) ||
         (builtin == Builtin::ArrayReverse && uses[instruction.dst].count == 0);
}

bool IsByteViewCreation(const ir::Instruction& instruction,
                        std::span<const ir::Function> functions) {
  if (ir::IsBuiltinCall(instruction, Builtin::ByteDataView)) {
    return true;
  }
  if (instruction.opcode != Opcode::Call) {
    return false;
  }
  return ir::IsBuiltinForwardingWrapper(functions[instruction.index], Builtin::ByteDataView);
}

std::optional<FrameLocalStorage> FindFrameLocalBytes(const ir::Function& function,
                                                     std::span<const ir::Function> functions) {
  const auto& code = function.instructions;
  const auto entry_end = std::ranges::find_if(code, [](const auto& instruction) {
    return IsJumpOpcode(instruction.opcode) || instruction.opcode == Opcode::Return;
  });
  const auto allocation =
      std::ranges::find_if(code.begin(), entry_end, [](const auto& instruction) {
        return ir::IsBuiltinCall(instruction, Builtin::NewByteArray);
      });
  if (allocation == entry_end) {
    return std::nullopt;
  }
  const auto accesses = ir::AnalyzeRegisterAccesses(function, functions);
  const auto flow = ir::AnalyzeRegisterFlow(function, accesses);
  if (flow.definitions[allocation->dst].count != 1) {
    return std::nullopt;
  }
  const auto owner = static_cast<std::size_t>(allocation - code.begin());
  const auto paired_view =
      std::ranges::find_if(allocation + 1, entry_end, [&](const auto& instruction) {
        return IsByteViewCreation(instruction, functions) &&
               flow.OriginDefinition(instruction.lhs) == owner &&
               flow.definitions[instruction.dst].count == 1;
      });
  if (paired_view == entry_end) {
    return std::nullopt;
  }
  const auto view = static_cast<std::size_t>(paired_view - code.begin());
  for (auto index = owner + 1; index < code.size(); ++index) {
    const auto& instruction = code[index];
    if (IsJumpOpcode(instruction.opcode) && instruction.index <= view) {
      return std::nullopt;
    }
    const auto builtin = static_cast<Builtin>(instruction.index);
    const auto local_move =
        instruction.opcode == Opcode::Move && flow.definitions[instruction.dst].count == 1 &&
        function.value_types[instruction.dst].kind == function.value_types[instruction.lhs].kind;
    const auto local_access = instruction.opcode == Opcode::BuiltinCall &&
                              IsByteStorageAccess(builtin) &&
                              builtin != Builtin::ByteDataSetFloat32;
    bool escapes = false;
    ir::ForEachUse(instruction, accesses[index], [&](ir::RegisterId reg) {
      const auto definition = flow.OriginDefinition(reg);
      if (definition == owner || definition == view) {
        escapes |= reg != instruction.lhs || (!local_move && !local_access && index != view);
      }
    });
    if (escapes) {
      return std::nullopt;
    }
  }
  return FrameLocalStorage{
      .instruction = owner,
      .lifetime = FrameStorageLifetime::ByteStorage,
      .byte_view = view,
  };
}

}  // namespace

std::optional<FrameLocalStorage> FindFrameLocalStorage(const ir::Function& function,
                                                       std::span<const ir::Function> functions) {
  if (!ir::CanAnalyzeSynchronousFunction(function) || function.struct_receiver) {
    return std::nullopt;
  }
  const auto& code = function.instructions;
  const auto candidate = FindEntryArray(code);
  if (!candidate) {
    return FindFrameLocalBytes(function, functions);
  }
  const auto accesses = ir::AnalyzeRegisterAccesses(function, functions);
  const auto values = ir::AnalyzeRegisterFlow(function, accesses);
  const auto reference = code[*candidate].dst;
  if (values.definitions[reference].count != 1) {
    return std::nullopt;
  }
  const auto uses = ir::FindRegisterUses(function, accesses);
  auto lifetime = code[*candidate].opcode == Opcode::BuiltinCall
                      ? FrameStorageLifetime::LastAllocation
                      : FrameStorageLifetime::RootedResult;
  for (std::size_t index = *candidate + 1; index < code.size(); ++index) {
    const auto& instruction = code[index];
    if (IsJumpOpcode(instruction.opcode) && instruction.index <= *candidate) {
      return std::nullopt;
    }
    if (instruction.opcode == Opcode::BuiltinCall &&
        values.OriginDefinition(instruction.lhs) == candidate &&
        IsPrivateSliceMutation(function, instruction, uses)) {
      continue;
    }
    if (lifetime == FrameStorageLifetime::LastAllocation &&
        HasFrameArrayEffects(function, instruction) &&
        IsFrameArrayUse(instruction, values, *candidate, accesses[index], lifetime)) {
      continue;
    }
    lifetime = FrameStorageLifetime::RootedResult;
    if (!IsFrameArrayUse(instruction, values, *candidate, accesses[index], lifetime)) {
      return std::nullopt;
    }
  }
  return FrameLocalStorage{.instruction = *candidate, .lifetime = lifetime, .byte_view = {}};
}

}  // namespace vela::compiler::native
