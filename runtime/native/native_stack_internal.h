#pragma once

#include <cstdint>

#include "runtime/native/native_stack.h"

namespace vela::runtime {

#ifndef _WIN32
// 仅 POSIX 查询端使用；线程栈查询不覆盖当前正在运行的独立栈段。
[[nodiscard]] const NativeStackBounds* ActiveNativeStackBounds() noexcept;

extern "C" std::uint8_t vela_native_call_on_stack(NativeStackEntry entry,
                                                  void* argument,
                                                  void* stack_top) noexcept;
#endif

}  // namespace vela::runtime
