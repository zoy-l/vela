#include "benchmarks/production/json.h"

#include <array>
#include <charconv>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <numeric>
#include <optional>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>
#include <variant>
#include <vector>

#include <benchmark/benchmark.h>
#include <yyjson.h>

#include "base/json.h"
#include "base/utf8.h"
#include "benchmarks/production/allocation.h"
#include "benchmarks/production/contract.h"
#include "benchmarks/production/measurement.h"

namespace vela::benchmarks::production {

template <bool Counted>
class JsonReference final {
 public:
  explicit JsonReference(const Case& problem) : problem_(problem) {}

  std::int64_t Run() {
    yyjson_alc allocator{};
    if constexpr (Counted) {
      allocator = {
          .malloc = AllocateCounted,
          .realloc = ReallocateCounted,
          .free = FreeCounted,
          .ctx = ActiveAllocationLedger(),
      };
    }
    const auto flags =
        problem_.kind == Kind::JsonNumberError ? YYJSON_READ_NUMBER_AS_RAW : YYJSON_READ_NOFLAG;
    auto document = JsonDocument::Parse(problem_.json.input, flags, Counted ? &allocator : nullptr);
    if (!document) {
      const auto& error = document.error();
      if (problem_.kind == Kind::JsonSyntax && !error.out_of_memory &&
          IsExpectedError(Error{"syntax_error", String("$"), {}, {}},
                          static_cast<std::int64_t>(error.offset))) {
        return kSuccess;
      }
      return 0;
    }
    auto* root = document->root();
    if (problem_.kind == Kind::JsonNumberError) {
      return IsNumberRangeFailure(root) &&
                     IsExpectedError(Error{"number_out_of_range", String("$"), {}, {}},
                                     static_cast<std::int64_t>(document->RawOffset(*root)))
                 ? kSuccess
                 : 0;
    }
    if (problem_.kind == Kind::JsonIntBoundary) {
      return yyjson_is_int(root) && yyjson_get_sint(root) == problem_.argument ? kSuccess : 0;
    }
    if (problem_.kind == Kind::JsonWide) {
      constexpr std::size_t kSmallSchemaWidth = 8;
      constexpr std::size_t kLargeSchemaWidth = 32;
      return std::cmp_equal(problem_.argument, kSmallSchemaWidth) ? Wide<kSmallSchemaWidth>(root)
                                                                  : Wide<kLargeSchemaWidth>(root);
    }
    if (problem_.kind == Kind::JsonScalar) {
      return yyjson_is_sint(root) || yyjson_is_uint(root) ? yyjson_get_sint(root) : 0;
    }
    return DecodeItems(root, *document);
  }

 private:
  std::int64_t DecodeItems(yyjson_val* root, JsonDocument& document) const {
    String path = "$";
    if (problem_.kind == Kind::JsonNested) {
      root = GetMutableRoot(root, path);
      if (root == nullptr) {
        return 0;
      }
    }
    const bool object = problem_.kind == Kind::JsonObject;
    if (!object && !yyjson_is_arr(root)) {
      return 0;
    }
    const auto error = ValidateBatch(root, path);
    if (error) {
      return IsExpectedError(*error, document) ? kSuccess : 0;
    }
    if (!problem_.json.code.empty()) {
      return 0;
    }
    const auto items = Materialize(root);
    if (problem_.kind == Kind::JsonNested) {
      return NestedChecksum(items);
    }
    return Checksum(items);
  }

  using String = std::basic_string<char, std::char_traits<char>, Allocator<char, Counted>>;
  struct Item final {
    std::int64_t value;
    String text;
  };
  using Items = std::vector<Item, Allocator<Item, Counted>>;
  struct Box final {
    std::variant<const Box*, const Items*> value;
  };

  [[nodiscard]] std::int64_t Depth() const {
    return problem_.argument == 0 ? 2 : problem_.argument;
  }

  [[nodiscard]] std::int64_t NestedChecksum(const Items& items) const {
    const auto depth = static_cast<std::size_t>(Depth());
    std::vector<Box, Allocator<Box, Counted>> boxes;
    boxes.reserve(depth);
    boxes.push_back({.value = &items});
    for (std::size_t index = 1; index < depth; ++index) {
      const auto* child = &boxes.back();
      boxes.push_back({.value = child});
    }
    const auto* box = &boxes.back();
    while (const auto* child = std::get_if<const Box*>(&box->value)) {
      box = *child;
    }
    return Checksum(*std::get<const Items*>(box->value));
  }

  Items Materialize(yyjson_val* root) const {
    const bool object = problem_.kind == Kind::JsonObject;
    Items items;
    items.reserve(object ? 1 : yyjson_arr_size(root));
    std::int64_t calls = 0;
    const auto materialize = [&](yyjson_val* item) {
      auto value = yyjson_get_sint(GetJsonField(item, "value"));
      const auto text = GetJsonString(item, "text");
      if (problem_.kind == Kind::JsonConstruct) {
        ++calls;
        value += static_cast<std::int64_t>(Utf8Length(text));
      }
      items.push_back({value, String(text)});
    };
    if (object) {
      materialize(root);
    } else {
      auto iterator = yyjson_arr_iter_with(root);
      while (auto* item = yyjson_arr_iter_next(&iterator)) {
        materialize(item);
      }
    }
    if (problem_.kind == Kind::JsonConstruct && calls != problem_.size) {
      items.clear();
    }
    return items;
  }
  [[nodiscard]] std::int64_t Checksum(const Items& items) const {
    std::int64_t total = 0;
    std::int64_t rank = 0;
    for (const auto& item : items) {
      if (item.text != problem_.json.expected_text) {
        return 0;
      }
      total += ++rank * (item.value + static_cast<std::int64_t>(Utf8Length(item.text)));
    }
    return total;
  }

  struct Error final {
    std::string_view code;
    String path;
    std::string_view expected;
    std::string_view actual;
    const yyjson_val* node{};
  };
  yyjson_val* GetMutableRoot(yyjson_val* root, String& path) const {
    const auto count = Depth();
    for (std::int64_t depth = 0; depth < count; ++depth) {
      if (!yyjson_is_obj(root) || yyjson_obj_size(root) != 1) {
        return nullptr;
      }
      root = yyjson_obj_get(root, "value");
      path += ".value";
    }
    return root;
  }
  static std::string_view Type(const yyjson_val* value) {
    if (yyjson_is_bool(value)) {
      return "bool";
    }
    if (yyjson_is_str(value)) {
      return "string";
    }
    if (yyjson_is_int(value)) {
      return "int";
    }
    if (yyjson_is_real(value)) {
      return "double";
    }
    if (yyjson_is_arr(value)) {
      return "array";
    }
    if (yyjson_is_obj(value)) {
      return "object";
    }
    return "null";
  }
  static std::optional<Error> Validate(yyjson_val* item) {
    if (!yyjson_is_obj(item)) {
      return Error{"type_mismatch", String{}, "JsonItem", Type(item), item};
    }
    for (const auto key : {std::string_view("value"), std::string_view("text")}) {
      if (GetJsonField(item, key) == nullptr) {
        return Error{
            "missing_field",
            String(".") + String(key),
            key == "value" ? "int" : "string",
            "missing",
            nullptr,
        };
      }
    }
    auto iterator = yyjson_obj_iter_with(item);
    while (auto* key = yyjson_obj_iter_next(&iterator)) {
      const auto name = GetJsonString(key);
      if (name != "value" && name != "text") {
        return Error{
            "unknown_field",
            String(".") + String(name),
            "",
            Type(yyjson_obj_iter_get_val(key)),
            key,
        };
      }
    }
    const auto* number = GetJsonField(item, "value");
    if (!yyjson_is_int(number)) {
      return Error{"type_mismatch", String(".value"), "int", Type(number), number};
    }
    const auto* text = GetJsonField(item, "text");
    if (!yyjson_is_str(text)) {
      return Error{"type_mismatch", String(".text"), "string", Type(text), text};
    }
    return std::nullopt;
  }
  std::optional<Error> ValidateBatch(yyjson_val* root, const String& path) const {
    if (problem_.kind == Kind::JsonObject) {
      auto error = Validate(root);
      if (error) {
        error->path = path + error->path;
      }
      return error;
    }
    auto iterator = yyjson_arr_iter_with(root);
    std::size_t index = 0;
    while (auto* item = yyjson_arr_iter_next(&iterator)) {
      auto error = Validate(item);
      if (error) {
        error->path = path + "[" + String(std::to_string(index)) + "]" + error->path;
        return error;
      }
      ++index;
    }
    return std::nullopt;
  }

  bool IsExpectedError(const Error& error, JsonDocument& document) const {
    const auto offset =
        error.node == nullptr
            ? -1
            : static_cast<std::int64_t>(Offset(problem_.json.input, document, error.node));
    return IsExpectedError(error, offset);
  }
  [[nodiscard]] bool IsExpectedError(const Error& error, std::int64_t offset) const {
    const auto& contract = problem_.json;
    return error.code == contract.code && error.path == contract.path &&
           error.expected == contract.expected && error.actual == contract.actual &&
           offset == contract.offset;
  }

  // 仅错误路径恢复字节位置；DOM 节点与源 token（包含对象键）顺序相同。
  static std::size_t Offset(std::string_view source,
                            JsonDocument& document,
                            const yyjson_val* node) {
    const auto ordinal = static_cast<std::size_t>(node - document.root());
    std::size_t cursor = 0;
    for (std::size_t index = 0; index <= ordinal; ++index) {
      cursor = source.find_first_not_of(" \t\r\n,:]}", cursor);
      if (index == ordinal) {
        return cursor;
      }
      const auto first = source[cursor++];
      if (first == '"') {
        while (source[cursor] != '"') {
          if (source[cursor++] == '\\') {
            ++cursor;
          }
        }
        ++cursor;
      } else if (first != '{' && first != '[') {
        cursor = source.find_first_of(" \t\r\n,]}", cursor);
      }
    }
    std::unreachable();
  }
  static bool IsNumberRangeFailure(const yyjson_val* root) {
    if (!yyjson_is_raw(root)) {
      return false;
    }
    const std::string_view token(yyjson_get_raw(root), yyjson_get_len(root));
    if (token.find_first_of(".eE") == std::string_view::npos) {
      std::int64_t value = 0;
      return std::from_chars(std::to_address(token.begin()), std::to_address(token.end()), value)
                 .ec == std::errc::result_out_of_range;
    }
    double value = 0;
    return std::from_chars(std::to_address(token.begin()), std::to_address(token.end()), value)
               .ec == std::errc::result_out_of_range;
  }
  template <std::size_t Width>
  static std::size_t WideFieldIndex(std::string_view key) {
    if (!key.starts_with('f')) {
      return Width;
    }
    const auto suffix = key.substr(1);
    std::size_t index = 0;
    const auto* end = std::to_address(suffix.end());
    const auto parsed = std::from_chars(std::to_address(suffix.begin()), end, index);
    return parsed.ec == std::errc{} && parsed.ptr == end && index < Width ? index : Width;
  }
  template <std::size_t Width>
  static bool IsWideItem(yyjson_val* item) {
    if (!yyjson_is_obj(item)) {
      return false;
    }
    std::uint64_t fields = 0;
    bool has_text = false;
    auto iterator = yyjson_obj_iter_with(item);
    while (auto* key = yyjson_obj_iter_next(&iterator)) {
      const auto name = GetJsonString(key);
      const auto* value = yyjson_obj_iter_get_val(key);
      if (name == "text") {
        if (!yyjson_is_str(value)) {
          return false;
        }
        has_text = true;
      } else {
        const auto index = WideFieldIndex<Width>(name);
        if (index == Width || !yyjson_is_int(value)) {
          return false;
        }
        fields |= std::uint64_t{1} << index;
      }
    }
    return has_text && fields == (std::uint64_t{1} << Width) - 1;
  }
  template <std::size_t Width>
  std::int64_t Wide(yyjson_val* root) const {
    if (!yyjson_is_arr(root)) {
      return 0;
    }
    auto validation = yyjson_arr_iter_with(root);
    while (auto* item = yyjson_arr_iter_next(&validation)) {
      if (!IsWideItem<Width>(item)) {
        return 0;
      }
    }
    struct Model final {
      std::array<std::int64_t, Width> fields{};
      String text;
    };
    std::vector<Model, Allocator<Model, Counted>> models;
    models.reserve(yyjson_arr_size(root));
    auto iterator = yyjson_arr_iter_with(root);
    while (auto* item = yyjson_arr_iter_next(&iterator)) {
      Model model;
      auto fields = yyjson_obj_iter_with(item);
      while (auto* key = yyjson_obj_iter_next(&fields)) {
        const auto name = GetJsonString(key);
        const auto* value = yyjson_obj_iter_get_val(key);
        if (name == "text") {
          model.text = String(GetJsonString(value));
        } else {
          model.fields[WideFieldIndex<Width>(name)] = yyjson_get_sint(value);
        }
      }
      models.push_back(std::move(model));
    }
    std::int64_t total = 0;
    std::int64_t rank = 0;
    for (const auto& model : models) {
      if (model.text != problem_.json.expected_text) {
        return 0;
      }
      const auto sum = std::accumulate(model.fields.begin(), model.fields.end(), std::int64_t{0});
      total += ++rank * (sum + static_cast<std::int64_t>(Utf8Length(model.text)));
    }
    return total;
  }
  Case problem_;
};

void RunJson(benchmark::State& state, const Case& problem, const Options& options) {
  if (options.measurement == Measurement::Allocations) {
    AllocationLedger ledger;
    const AllocationScope scope(ledger);
    JsonReference<true> reference(problem);
    RunReference<Measurement::Allocations>(state, problem, reference, options);
  } else {
    JsonReference<false> reference(problem);
    if (options.measurement == Measurement::Latency) {
      RunReference<Measurement::Latency>(state, problem, reference, options);
    } else if (options.measurement == Measurement::Soak) {
      RunReference<Measurement::Soak>(state, problem, reference, options);
    } else {
      RunReference<Measurement::Throughput>(state, problem, reference, options);
    }
  }
}

}  // namespace vela::benchmarks::production
