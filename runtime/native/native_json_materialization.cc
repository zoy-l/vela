#include "runtime/native/native_json_materialization.h"

#include <cstddef>
#include <string_view>

#include <yyjson.h>

#include "runtime/heap/heap.h"
#include "runtime/strings/string.h"
#include "runtime/value/value.h"

namespace vela::runtime {

StringObject* NativeJSONMaterialization::MaterializeString(const yyjson_val* value) {
  const std::string_view text(yyjson_get_str(value), yyjson_get_len(value));
  if (cached_string.IsString() && cached_string.AsString()->value() == text) {
    return cached_string.AsString();
  }
  auto* string = heap->AllocateString(text);
  if (string != nullptr) {
    cached_string = Value::String(string);
  }
  return string;
}

extern "C" StringObject* vela_native_v1_json_argument_string(NativeJSONMaterialization* context,
                                                             const yyjson_val* value,
                                                             std::size_t reference) {
  auto* string = context->MaterializeString(value);
  if (string != nullptr) {
    context->references[reference] = Value::String(string);
  }
  return string;
}

}  // namespace vela::runtime
