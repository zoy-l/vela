#pragma once

#include <string_view>

namespace vela::ir {
struct Program;
}

namespace vela::compiler::native {

struct EscapePlan;
struct FieldTargets;

inline constexpr std::string_view kTransientComputedTargetMetadata = "vela.computed.transient";

void LowerTransientComputedReads(EscapePlan& plan,
                                 const ir::Program& program,
                                 const FieldTargets& fields);

}  // namespace vela::compiler::native
