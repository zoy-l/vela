#pragma once

#include <cstdint>

#include "runtime/native/native_image.h"

namespace vela::runtime {

class NativeExecution;
struct HeapObject;
struct NativeValue;

// 字段地址由同步调用者保根；借用体接收真实逻辑深度，不得保留记录或发布其身份。
using NativeBorrowedUpdateEntry = std::uint8_t (*)(NativeExecution*, const void*, std::uint64_t,
                                                  void*);
extern "C" std::uint8_t vela_native_v1_update_borrowed(NativeExecution* execution,
                                                       const void* fields,
                                                       NativeBorrowedUpdateEntry entry,
                                                       std::uint64_t depth,
                                                       NativeValue* result);

// 编译器已证明 closure 在本函数内创建，且具有零显式参数、void 返回的固定目标。
extern "C" std::uint8_t vela_native_v1_update_closure(NativeExecution* execution,
                                                      HeapObject* closure,
                                                      NativeNullaryEntry entry,
                                                      NativeValue* result);

}  // namespace vela::runtime
