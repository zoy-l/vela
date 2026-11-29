#pragma once

#include <expected>
#include <span>

#include "base/builtin.h"
#include "base/execution_status.h"
#include "runtime/value/value.h"

namespace vela::runtime {

class Isolate;

[[nodiscard]] std::expected<Value, ExecutionStatus>
ExecuteReactiveListBuiltin(Isolate& isolate, Builtin builtin, std::span<const Value> arguments);

}  // namespace vela::runtime
