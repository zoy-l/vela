#pragma once

#include <cstdint>

#include "runtime/native/native_image.h"

namespace vela::runtime {

class NativeExecution;
struct HeapObject;
struct NativeValue;

// 编译器已证明 closure 在本函数内创建，且具有零显式参数、void 返回的固定目标。
extern "C" std::uint8_t vela_native_v1_update_closure(NativeExecution* execution,
                                                      HeapObject* closure,
                                                      NativeNullaryEntry entry,
                                                      NativeValue* result);

}  // namespace vela::runtime
