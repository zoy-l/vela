#pragma once

#include <cstddef>
#include <cstdint>
#include <optional>
#include <string_view>

#include "runtime/heap/heap.h"
#include "runtime/json/json.h"
#include "runtime/native/native_abi.h"
#include "runtime/native/native_json_materialization.h"
#include "runtime/value/value.h"

namespace vela::runtime {

class NativeExecution;
class StringObject;
struct NativeImage;

// 私有结果保留完整诊断和成功图，根覆盖整个生成帧；退出时统一析构。
struct NativeJSONResult final {
  RootRange roots{std::nullopt};
  std::optional<JsonRuntimeError> error;
};

struct alignas(NativeJSONResult) NativeJSONResultHeader final {
  bool active = false;
  bool success = false;
  Value value;
};

inline constexpr std::size_t kNativeJSONResultStorageSize =
    sizeof(NativeJSONResultHeader) + sizeof(NativeJSONResult);

inline constexpr std::string_view kNativeJSONResultParseSymbol = "vela_native_v1_json_result_parse";
inline constexpr std::string_view kNativeJSONResultReadSymbol = "vela_native_v1_json_result_read";
inline constexpr std::string_view kNativeJSONResultCompareSymbol =
    "vela_native_v1_json_result_compare";
inline constexpr std::string_view kNativeJSONResultReleaseSymbol =
    "vela_native_v1_json_result_release";

extern "C" std::uint8_t vela_native_v1_json_result_parse(NativeExecution* execution,
                                                         const NativeImage* image,
                                                         StringObject* source,
                                                         std::uint32_t plan,
                                                         NativeJSONConstructor scalar_constructor,
                                                         NativeJSONResultHeader* storage);
extern "C" std::uint8_t vela_native_v1_json_result_read(NativeExecution* execution,
                                                        NativeJSONResultHeader* storage,
                                                        std::uint32_t operation,
                                                        NativeValue* output);
extern "C" std::uint8_t vela_native_v1_json_result_compare(NativeJSONResultHeader* storage,
                                                           std::uint32_t field,
                                                           const NativeValue* other) noexcept;
extern "C" void vela_native_v1_json_result_release(NativeJSONResultHeader* storage) noexcept;

}  // namespace vela::runtime
