#include "compiler/frontend/typing/unused_parameters.h"

#include <algorithm>
#include <cstdint>
#include <string>
#include <tuple>

#include <absl/container/flat_hash_set.h>

#include "compiler/frontend/diagnostic.h"
#include "compiler/frontend/syntax/ast.h"

namespace vela::frontend {

void ParameterUsage::Declare(const Parameter& parameter, std::uint32_t binding) {
  parameters_.emplace(binding, ParameterReads{
                                   .name = parameter.name,
                                   .location = parameter.location,
                                   .reads = {},
                               });
}

void ParameterUsage::Read(const Expression& expression, std::uint32_t binding) {
  if (const auto found = parameters_.find(binding); found != parameters_.end()) {
    found->second.reads.insert(&expression);
  }
}

void ParameterUsage::Write(const Expression& expression, std::uint32_t binding) {
  if (const auto found = parameters_.find(binding); found != parameters_.end()) {
    found->second.reads.erase(&expression);
  }
}

Diagnostics ParameterUsage::DiagnosticsFor(const Program& program) const {
  // 默认值检查和泛型特化可以产生多个绑定；诊断归属于同一个源码形参。
  absl::flat_hash_set<SourceLocation> excluded;
  for (const auto& [binding, parameter] : parameters_) {
    if (!parameter.reads.empty()) {
      excluded.insert(parameter.location);
    }
  }
  Diagnostics diagnostics;
  for (const auto& [binding, parameter] : parameters_) {
    const auto location = parameter.location;
    if (parameter.name.starts_with('_') || !excluded.insert(location).second) {
      continue;
    }
    diagnostics.push_back({
        .location = location,
        .message = "parameter '" + parameter.name + "' is never read",
        .source_path = program.sources[location.source_id].path,
        .severity = DiagnosticSeverity::Warning,
        .code = DiagnosticCode::UnusedParameter,
        .length = parameter.name.size(),
    });
  }
  std::ranges::sort(diagnostics, {}, [](const Diagnostic& diagnostic) {
    const auto& location = diagnostic.location;
    return std::tie(location.source_id, location.line, location.column);
  });
  return diagnostics;
}

}  // namespace vela::frontend
