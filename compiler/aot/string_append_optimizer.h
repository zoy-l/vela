#pragma once

namespace vela::ir {
struct Program;
}

namespace vela::compiler::aot {

void ReusePrivateStringStorage(ir::Program& program);

}  // namespace vela::compiler::aot
