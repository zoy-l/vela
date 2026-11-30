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
#include "runtime/heap/native_buffer.h"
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

struct JsonViewOwner final {
  JsonViewOwner(Heap& heap, JsonDocument input) noexcept
      : document(std::move(input)), elements(heap, yyjson_arr_size(document.root())) {}

  JsonDocument document;
  static constexpr std::size_t kInlineElements = 64;
  NativeBuffer<const yyjson_val*, kInlineElements> elements;
};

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
                                                       NativeJsonView* view) {
  auto& heap = execution->isolate().heap();
  // 此入口的文本来自编译器已证明只有 int64 和有限 binary64 的编码器。
  auto parsed = ReadJSONDocument(text->value(), heap, YYJSON_READ_NOFLAG);
  if (!parsed) {
    return ToNativeStatus(Failure(*execution, parsed.error()).error());
  }
  auto* storage = static_cast<JsonViewOwner*>(heap.AllocateNative(sizeof(JsonViewOwner)));
  if (storage == nullptr) {
    return ToNativeStatus(ExecutionStatus::OutOfMemory);
  }
  auto* owner = std::construct_at(storage, heap, std::move(*parsed));
  view->owner = owner;
  if (!owner->elements.IsAllocated()) {
    return ToNativeStatus(ExecutionStatus::OutOfMemory);
  }
  auto* root = owner->document.root();
  const auto elements = owner->elements.values();
  auto iterator = yyjson_arr_iter_with(root);
  for (auto& element : elements) {
    element = yyjson_arr_iter_next(&iterator);
  }
  view->root = root;
  view->elements = elements.data();
  return ToNativeStatus(ExecutionStatus::Returned);
}

extern "C" void vela_native_v1_json_view_release(NativeExecution* execution,
                                                 NativeJsonView* view) noexcept {
  auto* owner = static_cast<JsonViewOwner*>(view->owner);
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
  return yyjson_arr_get(node, static_cast<std::size_t>(index));
}

extern "C" std::uint64_t vela_native_v1_json_view_string_length(const yyjson_val* node) noexcept {
  return Utf8Length(GetJsonString(node));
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
