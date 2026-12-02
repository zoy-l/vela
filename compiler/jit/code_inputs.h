#pragma once

#include <cstddef>
#include <vector>

#include "base/fingerprint.h"
#include "compiler/ir/ir.h"
#include "compiler/native/field_access.h"

namespace vela::compiler::native {
struct NativeCallPlan;
}

namespace vela::compiler::jit {

struct CompileOptions;

struct FunctionCodeInputs final {
  Fingerprint fingerprint;
  std::vector<std::size_t> dependencies;
};

std::vector<FunctionCodeInputs> DescribeCodeInputs(const ir::Program& program,
                                                   const native::NativeCallPlan& calls,
                                                   const native::FieldTargets& fields,
                                                   const CompileOptions& options);

}  // namespace vela::compiler::jit
