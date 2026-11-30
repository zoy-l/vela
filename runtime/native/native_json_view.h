#pragma once

#include <cstdint>
#include <string_view>

struct yyjson_val;

namespace vela::runtime {

class NativeExecution;
class StringObject;

// 编译器仅在封闭同步帧中借用节点。所有节点及根数组索引随帧一同销毁。
struct NativeJsonView final {
  void* owner = nullptr;
  const yyjson_val* root = nullptr;
  const yyjson_val* const* elements = nullptr;
  // 解析 arena 内的字符串在本帧中不可变。
  const yyjson_val* measured_string = nullptr;
  std::uint64_t code_points = 0;
};

inline constexpr std::string_view kNativeJsonParseSymbol = "vela_native_v1_json_view_parse";
inline constexpr std::string_view kNativeJsonReleaseSymbol = "vela_native_v1_json_view_release";
inline constexpr std::string_view kNativeJsonFieldSymbol = "vela_native_v1_json_view_field";
inline constexpr std::string_view kNativeJsonIndexSymbol = "vela_native_v1_json_view_index";
inline constexpr std::string_view kNativeJsonStringLengthSymbol =
    "vela_native_v1_json_view_string_length";
inline constexpr std::string_view kNativeJsonStringEqualSymbol =
    "vela_native_v1_json_view_string_equal";

extern "C" std::uint8_t vela_native_v1_json_view_parse(NativeExecution* execution,
                                                       const StringObject* text,
                                                       NativeJsonView* view,
                                                       std::uint8_t index_root);
extern "C" void vela_native_v1_json_view_release(NativeExecution* execution,
                                                 NativeJsonView* view) noexcept;
extern "C" const yyjson_val* vela_native_v1_json_view_field(const yyjson_val* node,
                                                            const StringObject* key) noexcept;
// 生成代码已验证数组标签和索引边界。
extern "C" const yyjson_val* vela_native_v1_json_view_index(const yyjson_val* node,
                                                            std::uint64_t index) noexcept;
extern "C" std::uint64_t vela_native_v1_json_view_string_length(NativeJsonView* view,
                                                                const yyjson_val* node) noexcept;
extern "C" std::uint8_t vela_native_v1_json_view_string_equal(const yyjson_val* node,
                                                              const StringObject* text) noexcept;

}  // namespace vela::runtime
