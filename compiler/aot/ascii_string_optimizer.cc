#include "compiler/aot/ascii_string_optimizer.h"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>
#include <string>
#include <vector>

#include "base/builtin.h"
#include "base/opcode.h"
#include "base/utf8.h"
#include "compiler/frontend/typing/semantic_model.h"
#include "compiler/frontend/typing/type_names.h"
#include "compiler/ir/analysis.h"
#include "compiler/ir/ir.h"
#include "runtime/native/native_ascii_string.h"

namespace vela::compiler::aot {
namespace {

using Kind = frontend::TypeDescriptor::Kind;
using Reg = ir::RegisterId;

struct Interpolation final {
  Reg scalar;
  std::uint32_t literal;
  runtime::NativeAsciiAffix affix;
};

struct StringSite final {
  enum class State : std::uint8_t { Candidate, Rejected, Selected };
  std::optional<Opcode> replacement;
  std::optional<Interpolation> interpolation;
  std::vector<std::size_t> related;
  State state = State::Candidate;
};

bool IsCaseConversion(const ir::Instruction& instruction) {
  return ir::IsBuiltinCall(instruction, Builtin::StringToLowerCase) ||
         ir::IsBuiltinCall(instruction, Builtin::StringToUpperCase);
}

bool IsStringLength(const ir::Instruction& instruction) {
  return ir::IsBuiltinCall(instruction, Builtin::StringLength) ||
         ir::IsBuiltinCall(instruction, Builtin::StringByteLength);
}

class PrivateAsciiStrings final {
 public:
  PrivateAsciiStrings(ir::Function& function,
                      std::span<const ir::Function> functions,
                      std::span<const std::string> strings)
      : function_(&function),
        functions_(functions),
        strings_(strings),
        flow_(ir::AnalyzeFunctionFlow(function, functions)),
        sites_(function.instructions.size()) {}

  void Rewrite() {
    if (!FindSites()) {
      return;
    }
    CheckLifetimes();
    for (std::size_t position = 0; position < sites_.size(); ++position) {
      const auto& instruction = function_->instructions[position];
      ir::ForEachUse(instruction, flow_.accesses[position], [&](Reg reg) {
        if (const auto site = Site(reg)) {
          CheckUse(*site, position, reg);
        }
      });
    }
    // 相连的格式化、映射和比较必须采用同一表示。一个逃逸值会拒绝整个相连集合。
    std::size_t rejected_index = 0;
    while (rejected_index < rejected_.size()) {
      const auto position = rejected_[rejected_index++];
      for (const auto other : sites_[position].related) {
        Reject(other);
      }
    }
    if (SelectCaseComponents()) {
      RewriteAccepted();
    }
  }

 private:
  [[nodiscard]] std::optional<std::size_t> Site(Reg reg) const {
    const auto origin = flow_.values.OriginDefinition(reg);
    return origin && sites_[*origin].replacement ? origin : std::nullopt;
  }

  [[nodiscard]] std::optional<Interpolation> DescribeInterpolation(
      const ir::Instruction& instruction) const {
    if (instruction.rhs != 2) {
      return std::nullopt;
    }
    const auto first = instruction.lhs;
    const auto second = first + 1;
    const auto integer_first = function_->value_types[first].kind == Kind::Int;
    const auto scalar = integer_first ? first : second;
    const auto& scalar_type = function_->value_types[scalar];
    const auto literal = flow_.values.OriginDefinition(integer_first ? second : first);
    if (scalar_type.kind != Kind::Int || scalar_type.nullable || !literal) {
      return std::nullopt;
    }
    const auto& source = function_->instructions[*literal];
    if (source.opcode != Opcode::LoadString) {
      return std::nullopt;
    }
    const auto& text = strings_[source.index];
    if (text.size() >
            runtime::NativeAsciiString::kCapacity - runtime::NativeAsciiString::kIntegerBytes ||
        !std::ranges::all_of(
            text, [](char byte) { return static_cast<std::uint8_t>(byte) < kContinuationTag; })) {
      return std::nullopt;
    }
    return Interpolation{
        .scalar = scalar,
        .literal = source.index,
        .affix =
            integer_first ? runtime::NativeAsciiAffix::Suffix : runtime::NativeAsciiAffix::Prefix,
    };
  }

  bool FindSites() {
    bool case_conversion = false;
    for (std::size_t position = 0; position < sites_.size(); ++position) {
      const auto& instruction = function_->instructions[position];
      const auto& access = flow_.accesses[position];
      if (!access.defines_value || flow_.values.OriginDefinition(instruction.dst) != position) {
        continue;
      }
      auto& site = sites_[position];
      if (instruction.opcode == Opcode::StringInterpolate) {
        site.interpolation = DescribeInterpolation(instruction);
        if (site.interpolation) {
          site.replacement = Opcode::FormatPrivateAscii;
        }
      } else if (IsCaseConversion(instruction) && Site(instruction.lhs)) {
        site.replacement = ir::IsBuiltinCall(instruction, Builtin::StringToLowerCase)
                               ? Opcode::LowerPrivateAscii
                               : Opcode::UpperPrivateAscii;
        case_conversion = true;
      }
    }
    return case_conversion;
  }

  void CheckLifetimes() {
    const auto& graph = flow_.graph;
    const auto live = ir::AnalyzeBlockLiveness(*function_, graph, flow_.accesses);
    for (Reg reg = 0; reg < function_->register_count; ++reg) {
      const auto producer = Site(reg);
      if (!producer) {
        continue;
      }
      const auto& type = function_->value_types[reg];
      const auto block = graph.instruction_blocks[*producer];
      // 同一指令在下一轮循环中重用同一槽。旧值及其别名必须在重新进入该块前死亡。
      if (type.kind != Kind::String || type.nullable || live[block].live_in.Has(reg)) {
        Reject(*producer);
      }
    }
  }

  void CheckUse(std::size_t producer, std::size_t position, Reg reg) {
    const auto& use = function_->instructions[position];
    if (use.opcode == Opcode::Move && Site(use.dst) == producer) {
      return;
    }
    if (IsStringLength(use) && use.lhs == reg) {
      return;
    }
    if (IsCaseConversion(use) && use.lhs == reg && sites_[position].replacement) {
      Join(producer, position);
      return;
    }
    if (use.opcode == Opcode::EqualString || use.opcode == Opcode::NotEqualString) {
      const auto other = Site(use.lhs == reg ? use.rhs : use.lhs);
      if (other) {
        if (*other != producer) {
          Join(producer, *other);
        }
        return;
      }
    }
    Reject(producer);
  }

  void Join(std::size_t first, std::size_t second) {
    sites_[first].related.push_back(second);
    sites_[second].related.push_back(first);
  }

  void Reject(std::size_t index) {
    auto& site = sites_[index];
    if (site.state != StringSite::State::Rejected) {
      site.state = StringSite::State::Rejected;
      rejected_.push_back(index);
    }
  }

  bool SelectCaseComponents() {
    using State = StringSite::State;
    std::vector<std::size_t> selected;
    const auto select = [&](std::size_t position) {
      auto& site = sites_[position];
      if (site.state == State::Candidate) {
        site.state = State::Selected;
        selected.push_back(position);
      }
    };
    for (std::size_t position = 0; position < sites_.size(); ++position) {
      const auto replacement = sites_[position].replacement;
      if (replacement == Opcode::UpperPrivateAscii || replacement == Opcode::LowerPrivateAscii) {
        select(position);
      }
    }
    std::size_t selected_index = 0;
    while (selected_index < selected.size()) {
      const auto position = selected[selected_index++];
      for (const auto other : sites_[position].related) {
        select(other);
      }
    }
    // 每个位置需要一份固定字节存储。限制本优化占用的帧空间。
    constexpr std::size_t kMaxFrameStrings = 8;
    return !selected.empty() && selected.size() <= kMaxFrameStrings;
  }

  [[nodiscard]] bool IsPrivate(Reg reg) const {
    const auto site = Site(reg);
    return site && sites_[*site].state == StringSite::State::Selected;
  }

  void RewriteAccepted() {
    for (Reg reg = 0; reg < function_->register_count; ++reg) {
      if (IsPrivate(reg)) {
        // 只保留帧地址。借用值不会进入根计划、脚本调用或托管值。
        function_->value_types[reg] = {.kind = Kind::Int, .name = frontend::kIntTypeName};
      }
    }
    for (std::size_t position = 0; position < sites_.size(); ++position) {
      const auto& site = sites_[position];
      auto& instruction = function_->instructions[position];
      if (const auto replacement = site.replacement;
          site.state == StringSite::State::Selected && replacement) {
        instruction.opcode = *replacement;
        if (site.interpolation) {
          const auto& format = *site.interpolation;
          instruction.lhs = format.scalar;
          instruction.index = format.literal;
          instruction.immediate = static_cast<std::int64_t>(format.affix);
        }
      } else if (IsStringLength(instruction) && IsPrivate(instruction.lhs)) {
        instruction.opcode = Opcode::PrivateAsciiLength;
      } else if (instruction.opcode == Opcode::EqualString && IsPrivate(instruction.lhs)) {
        instruction.opcode = Opcode::EqualPrivateAscii;
      } else if (instruction.opcode == Opcode::NotEqualString && IsPrivate(instruction.lhs)) {
        instruction.opcode = Opcode::NotEqualPrivateAscii;
      }
    }
  }

  ir::Function* function_;
  std::span<const ir::Function> functions_;
  std::span<const std::string> strings_;
  ir::FunctionFlow flow_;
  std::vector<StringSite> sites_;
  std::vector<std::size_t> rejected_;
};

}  // namespace

void StorePrivateAsciiStringsInFrame(ir::Program& program) {
  for (auto& function : program.functions) {
    if (ir::CanAnalyzeSynchronousFunction(function) &&
        std::ranges::any_of(function.instructions, IsCaseConversion)) {
      PrivateAsciiStrings(function, program.functions, program.strings).Rewrite();
    }
  }
}

}  // namespace vela::compiler::aot
