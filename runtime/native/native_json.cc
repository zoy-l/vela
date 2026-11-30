#include "runtime/native/native_json.h"

#include <cstddef>
#include <cstdint>
#include <expected>
#include <memory>
#include <span>
#include <string_view>
#include <utility>

#include <yyjson.h>

#include "base/builtin.h"
#include "base/execution_status.h"
#include "base/json.h"
#include "base/member.h"
#include "base/utf8.h"
#include "runtime/dynamic/dynamic_call.h"
#include "runtime/heap/heap.h"
#include "runtime/isolate/isolate.h"
#include "runtime/json/json.h"
#include "runtime/json/parsed_json.h"
#include "runtime/native/native_abi.h"
#include "runtime/native/native_call.h"
#include "runtime/native/native_image.h"
#include "runtime/native/native_instance.h"
#include "runtime/native/native_json_view.h"
#include "runtime/strings/string.h"
#include "runtime/value/object.h"
#include "runtime/value/value.h"

namespace vela::runtime {
namespace {

std::unexpected<ExecutionStatus> Failure(NativeExecution& execution,
                                         const JsonRuntimeError& error) {
  const auto payload = CreateJsonError(execution.isolate(), error);
  return std::unexpected(payload ? execution.Throw(*payload) : payload.error());
}

std::expected<Value, ExecutionStatus> Convert(NativeExecution& execution,
                                              JsonEncoder& encoder,
                                              Value receiver) {
  const auto& instance = execution.instance();
  const auto invalid = [&] {
    return Failure(execution,
                   encoder.ConversionError(
                       "JSON object requires a public zero-argument toJson() returning a value"));
  };
  const auto* member = instance.members().Find(receiver, "toJson");
  if (member == nullptr || member->kind != MemberKind::Method) {
    return invalid();
  }
  const auto* const callable = instance.layouts().classes.at(member->target)->callable();
  if (callable == nullptr) {
    return invalid();
  }
  const auto selected = ResolveNativeMethod(instance, *callable, receiver);
  if (!selected) {
    return std::unexpected(selected.error());
  }
  auto origin = NativeInstance::Borrow(*selected->state);
  const NativeInstanceScope scope(execution, origin);
  const auto& function = *selected->function;
  if ((function.flags & kNativeTypedFunction) == 0 || function.result_type == kNoNativeIndex) {
    return invalid();
  }
  const auto& signature = origin.call_signature(selected->target.function);
  const auto bound = BindDynamicArguments(signature, std::span<const std::string_view>{},
                                          DynamicCallStyle::Method);
  if (!bound) {
    return invalid();
  }
  return InvokeBoundNativeTarget(execution, selected->target.function, signature, *bound,
                                 std::span<const Value>{}, receiver,
                                 NativeArgumentPresence::Absent);
}

}  // namespace

extern "C" std::uint8_t vela_native_v1_json_view_parse(NativeExecution* execution,
                                                       const StringObject* text,
                                                       NativeJsonView* view,
                                                       std::uint8_t index_root) {
  auto& heap = execution->isolate().heap();
  // 此入口的文本来自编译器已证明只有 int64 和有限 binary64 的编码器。
  auto parsed = ReadJSONDocument(text->value(), heap, YYJSON_READ_NOFLAG);
  if (!parsed) {
    return ToNativeStatus(Failure(*execution, parsed.error()).error());
  }
  // 非平坦根数组在 yyjson 中按子树偏移串联。动态索引才需要构建常数时间访问表。
  const auto count = index_root == 0 ? 0 : yyjson_arr_size(parsed->root());
  auto* storage = static_cast<JsonDocument*>(
      heap.AllocateNative(sizeof(JsonDocument) + (count * sizeof(const yyjson_val*))));
  if (storage == nullptr) {
    return ToNativeStatus(ExecutionStatus::OutOfMemory);
  }
  auto* owner = std::construct_at(storage, std::move(*parsed));
  const auto* root = owner->root();
  const auto elements = std::span(StorageAfter<const yyjson_val*>(*owner), count);
  auto iterator = yyjson_arr_iter_with(root);
  for (auto& element : elements) {
    element = yyjson_arr_iter_next(&iterator);
  }
  *view = {.owner = owner, .root = root, .elements = elements.data()};
  return ToNativeStatus(ExecutionStatus::Returned);
}

extern "C" void vela_native_v1_json_view_release(NativeExecution* execution,
                                                 NativeJsonView* view) noexcept {
  auto* owner = static_cast<JsonDocument*>(view->owner);
  if (owner != nullptr) {
    std::destroy_at(owner);
    execution->isolate().heap().FreeNative(owner);
  }
}

extern "C" const yyjson_val* vela_native_v1_json_view_field(const yyjson_val* node,
                                                            const StringObject* key) noexcept {
  static constexpr yyjson_val kNull{.tag = YYJSON_TYPE_NULL, .uni = {.u64 = 0}};
  const auto* value = GetJsonField(node, key->value());
  return value == nullptr ? &kNull : value;
}

extern "C" const yyjson_val* vela_native_v1_json_view_index(const yyjson_val* node,
                                                            std::uint64_t index) noexcept {
  const auto* element = unsafe_yyjson_get_first(node);
  if (unsafe_yyjson_arr_is_flat(node)) {
    return &std::span(element, unsafe_yyjson_get_len(node))[static_cast<std::size_t>(index)];
  }
  for (std::uint64_t current = 0; current < index; ++current) {
    element = unsafe_yyjson_get_next(element);
  }
  return element;
}

extern "C" std::uint64_t vela_native_v1_json_view_string_length(NativeJsonView* view,
                                                                const yyjson_val* node) noexcept {
  if (view->measured_string != node) {
    view->code_points = Utf8Length(GetJsonString(node));
    view->measured_string = node;
  }
  return view->code_points;
}

extern "C" std::uint8_t vela_native_v1_json_view_string_equal(const yyjson_val* node,
                                                              const StringObject* text) noexcept {
  return static_cast<std::uint8_t>(GetJsonString(node) == text->value());
}

std::expected<Value, ExecutionStatus> ExecuteNativeJson(NativeExecution& execution,
                                                        Builtin builtin,
                                                        Value input) {
  auto& isolate = execution.isolate();
  if (builtin == Builtin::JsonParse) {
    const auto parsed = ParseJson(input.AsString()->value(), isolate);
    if (!parsed) {
      return Failure(execution, parsed.error());
    }
    return *parsed;
  }
  JsonEncoder encoder(isolate, input);
  for (;;) {
    const auto step = encoder.Advance();
    if (!step) {
      return Failure(execution, step.error());
    }
    if (step->IsString()) {
      return *step;
    }
    const auto converted = Convert(execution, encoder, *step);
    if (!converted) {
      return std::unexpected(converted.error());
    }
    // ResumeConversion 在下一次分配前接管转换结果的根。
    encoder.ResumeConversion(*converted);
  }
}

}  // namespace vela::runtime
