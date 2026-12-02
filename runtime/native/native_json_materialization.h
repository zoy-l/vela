#pragma once

#include <cstddef>
#include <cstdint>
#include <span>
#include <string_view>

#include <yyjson.h>

#include "runtime/value/value.h"

namespace vela::runtime {

class Heap;
class NativeExecution;
class StringObject;
struct NativeValue;

struct NativeJSONArgument final {
  yyjson_val* value;
  std::size_t position;
};

// 生成的构造入口只借用完整验证后的参数；缓存和所有字符串实参由会话保根。
struct NativeJSONMaterialization final {
  Heap* heap{};
  Value cached_string;
  std::span<Value> references;

  [[nodiscard]] StringObject* MaterializeString(const yyjson_val* value);
};

using NativeJSONConstructor = std::uint8_t (*)(NativeExecution*,
                                               NativeJSONMaterialization*,
                                               const NativeJSONArgument*,
                                               NativeValue*);

inline constexpr std::string_view kNativeJSONArgumentStringSymbol =
    "vela_native_v1_json_argument_string";

extern "C" StringObject* vela_native_v1_json_argument_string(NativeJSONMaterialization* context,
                                                             const yyjson_val* value,
                                                             std::size_t reference);

}  // namespace vela::runtime
