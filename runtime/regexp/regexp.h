#pragma once

#include <cstdint>
#include <expected>
#include <iosfwd>
#include <span>
#include <string>

#include "base/builtin.h"
#include "base/execution_status.h"
#include "runtime/heap/heap.h"
#include "runtime/value/object.h"
#include "runtime/value/value.h"

namespace vela::runtime {

class StringObject;

struct RegExpFailure final {
  ExecutionStatus status;
  std::string message;
};

// 调试输出只读取已保根的 RegExp/RegExpMatch，不执行模式或分配 GC 对象。
void WriteRegExp(std::ostream& output, HeapObject& object);

using RegExpCaptureResult = std::expected<StringObject*, ExecutionStatus>;

inline Value RegExpCaptureValue(StringObject* text) noexcept {
  return text == nullptr ? Value::Null() : Value::String(text);
}

// null 表示该捕获未参与匹配；失败沿用该状态的标准诊断。
[[nodiscard]] RegExpCaptureResult ReadRegExpGroup(Heap& heap,
                                                  HeapObject& match,
                                                  std::int64_t index);
[[nodiscard]] RegExpCaptureResult ReadRegExpNamedGroup(Heap& heap,
                                                       HeapObject& match,
                                                       const StringObject& name);

// 调用方保证 builtin 为 RegExp 操作、参数满足 BuiltinArity，所需输出布局已验证。
// 所有参数在操作期间保根；返回的对象由调用者在下一次分配前保根。
[[nodiscard]] std::expected<Value, RegExpFailure> ExecuteRegExpBuiltin(
    Builtin builtin,
    std::span<const Value> arguments,
    Heap& heap,
    const ArrayLayout* output_layout = nullptr);

}  // namespace vela::runtime
