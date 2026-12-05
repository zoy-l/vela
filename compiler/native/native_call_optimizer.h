#pragma once

#include <cstdint>

#include "compiler/ir/ir.h"

namespace vela::compiler::native {

enum class ClosedEntryVisibility : std::uint8_t { Exports, NamedFunctions };

void DevirtualizeNativeCalls(ir::Program& program, ClosedEntryVisibility visibility);

}  // namespace vela::compiler::native
