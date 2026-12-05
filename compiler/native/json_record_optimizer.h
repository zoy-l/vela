#pragma once

#include "base/builtin.h"
#include "compiler/ir/ir.h"

namespace vela::compiler::native {

void PackPrivateJsonRecords(ir::Program& program);
void BorrowPrivateJsonReads(ir::Program& program);
void BorrowPrivateJSONResults(ir::Program& program);
[[nodiscard]] bool IsJsonWrapperCall(const ir::Program& program,
                                     const ir::Instruction& instruction,
                                     Builtin builtin);

}  // namespace vela::compiler::native
