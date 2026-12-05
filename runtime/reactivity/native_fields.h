#pragma once

#include <cstdint>
#include <expected>
#include <span>

#include "base/builtin.h"
#include "base/execution_status.h"
#include "runtime/value/value.h"

namespace vela::runtime {

class NativeExecution;
struct NativeValue;
enum class InlineSignalSlot : std::uint32_t {};

[[nodiscard]] std::expected<Value, ExecutionStatus> ExecuteReactiveField(
    NativeExecution& execution,
    Builtin operation,
    std::span<const Value> arguments);

extern "C" std::uint8_t vela_native_v1_try_read_computed(NativeExecution* execution,
                                                         HeapObject* cell,
                                                         NativeValue* result) noexcept;
extern "C" std::uint8_t vela_native_v1_read_computed(NativeExecution* execution,
                                                     HeapObject* cell,
                                                     NativeValue* result);
extern "C" std::uint8_t vela_native_v1_read_computed_field(NativeExecution* execution,
                                                           HeapObject* owner,
                                                           std::uint64_t declaration,
                                                           std::uint32_t slot,
                                                           NativeValue* result);
extern "C" std::uint8_t vela_native_v1_read_signal_field(NativeExecution* execution,
                                                         HeapObject* owner,
                                                         std::uint64_t declaration,
                                                         std::uint32_t slot,
                                                         NativeValue* result);
extern "C" std::uint8_t vela_native_v1_try_read_signal_field(NativeExecution* execution,
                                                             HeapObject* owner,
                                                             std::uint64_t declaration,
                                                             std::uint32_t slot,
                                                             NativeValue* result) noexcept;
extern "C" std::uint8_t vela_native_v1_write_signal_field(NativeExecution* execution,
                                                          HeapObject* owner,
                                                          std::uint64_t declaration,
                                                          std::uint32_t slot,
                                                          const NativeValue* value);
extern "C" std::uint8_t vela_native_v1_write_inline_double_signal(NativeExecution* execution,
                                                                  HeapObject* owner,
                                                                  std::uint64_t declaration,
                                                                  InlineSignalSlot physical_slot,
                                                                  double input);

}  // namespace vela::runtime
