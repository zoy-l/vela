#pragma once

namespace llvm {
class Module;
}
namespace vela::ir {
struct Program;
}
namespace vela::compiler::native {
struct FieldTargets;
struct FunctionDeclarations;

void FoldAsyncFailureRecovery(llvm::Module& module,
                              const ir::Program& program,
                              const FieldTargets& field_targets,
                              FunctionDeclarations& functions);

}  // namespace vela::compiler::native
