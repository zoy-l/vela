#pragma once

#include "base/builtin.h"
#include "compiler/ir/ir.h"

namespace vela::compiler::aot {

void PackPrivateJsonRecords(ir::Program& program);
void BorrowPrivateJsonReads(ir::Program& program);
[[nodiscard]] bool IsJsonBuiltinCall(const ir::Program& program,
                                     const ir::Instruction& instruction,
                                     Builtin builtin);

}  // namespace vela::compiler::aot
