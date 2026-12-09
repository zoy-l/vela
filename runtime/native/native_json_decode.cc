#include "runtime/native/native_json.h"
#include "runtime/native/native_json_materialization.h"
#include "runtime/native/native_json_result.h"

#include <algorithm>
#include <array>
#include <bit>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <expected>
#include <limits>
#include <memory>
#include <new>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <utility>

#include <yyjson.h>

#include "base/builtin.h"
#include "base/execution_status.h"
#include "base/json_decode.h"
#include "runtime/exceptions/error.h"
#include "runtime/heap/array_storage.h"
#include "runtime/heap/element_storage.h"
#include "runtime/heap/heap.h"
#include "runtime/heap/native_buffer.h"
#include "runtime/isolate/isolate.h"
#include "runtime/isolate/program_layouts.h"
#include "runtime/json/json.h"
#include "runtime/json/json_path.h"
#include "runtime/json/parsed_json.h"
#include "runtime/native/native_abi.h"
#include "runtime/native/native_control.h"
#include "runtime/native/native_image.h"
#include "runtime/native/native_instance.h"
#include "runtime/strings/string.h"
#include "runtime/value/object.h"
#include "runtime/value/value.h"

namespace vela::runtime {
namespace {

constexpr auto kNoTask = std::numeric_limits<std::size_t>::max();
constexpr std::size_t kErrorFieldCount = 6;

JsonRuntimeError Oom() {
  return {
      .status = ExecutionStatus::OutOfMemory,
      .message = "JSON decode allocation failed",
      .expected = {},
      .actual = {},
  };
}

std::string_view Text(const yyjson_val* value) {
  return {yyjson_get_str(value), yyjson_get_len(value)};
}

template <class Word>
bool IsEqualJSONPrefix(std::string_view lhs, std::string_view rhs) {
  const auto left_prefix = std::span(lhs).first<sizeof(Word)>();
  const auto right_prefix = std::span(rhs).first<sizeof(Word)>();
  Word left_word;
  Word right_word;
  std::memcpy(&left_word, left_prefix.data(), left_prefix.size_bytes());
  std::memcpy(&right_word, right_prefix.data(), right_prefix.size_bytes());
  return left_word == right_word;
}

[[clang::always_inline]] bool IsSameFieldName(std::string_view left, std::string_view right) {
  if (left.size() != right.size()) {
    return false;
  }
  // 固定宽度复制可安全处理未对齐文本，避免短 schema 名进入通用 memcmp 调用。
  switch (left.size()) {
    case sizeof(std::uint16_t):
      return IsEqualJSONPrefix<std::uint16_t>(left, right);
    case sizeof(std::uint16_t) + 1:
      return IsEqualJSONPrefix<std::uint16_t>(left, right) && left.back() == right.back();
    case sizeof(std::uint32_t):
      return IsEqualJSONPrefix<std::uint32_t>(left, right);
    case sizeof(std::uint32_t) + 1:
      return IsEqualJSONPrefix<std::uint32_t>(left, right) && left.back() == right.back();
    case sizeof(std::uint64_t):
      return IsEqualJSONPrefix<std::uint64_t>(left, right);
    default:
      return left == right;
  }
}

std::string_view Actual(const yyjson_val* value) {
  if (value == nullptr) {
    return "missing";
  }
  if (yyjson_is_null(value)) {
    return "null";
  }
  if (yyjson_is_bool(value)) {
    return "bool";
  }
  if (yyjson_is_num(value)) {
    return ParsedJSON::Number(value).IsInteger() ? "int" : "double";
  }
  if (yyjson_is_str(value)) {
    return "string";
  }
  return yyjson_is_arr(value) ? "array" : "object";
}

struct DecodeTask final {
  yyjson_val* value{};
  std::uint32_t plan{};
  std::size_t parent{};
  std::size_t first_child{};
  std::size_t last_child{};
  std::size_t next{};
  std::string_view key;
  std::size_t position{};
  std::size_t parameters{};
  std::size_t parameter_count{};
  bool array_element{};
};

constexpr DecodeTask kEmptyTask{
    .value = nullptr,
    .plan = 0,
    .parent = kNoTask,
    .first_child = kNoTask,
    .last_child = kNoTask,
    .next = kNoTask,
    .key = {},
    .position = 0,
    .parameters = kNoTask,
    .parameter_count = 0,
    .array_element = false,
};

struct BoundObject final {
  yyjson_val* value;
  std::size_t parameters;
  std::size_t parameter_count;
};

struct DecodeStorageSizes final {
  std::size_t tasks;
  std::size_t fields;
  std::size_t objects;
};

std::size_t DecodeStorageWords(DecodeStorageSizes sizes) {
  const std::array parts{
      std::pair{sizes.tasks, sizeof(DecodeTask)},
      std::pair{sizes.tasks, sizeof(std::size_t)},
      std::pair{sizes.tasks, sizeof(Value)},
      std::pair{sizes.fields, sizeof(NativeJSONArgument)},
      std::pair{sizes.objects, sizeof(BoundObject)},
  };
  constexpr auto alignment = alignof(std::max_align_t);
  std::size_t bytes = parts.size() * (alignment - 1);
  // 节点数受输入 StringObject 的 uint32 字节长度限制，工作区大小在 size_t 内可表示。
  for (const auto& [count, stride] : parts) {
    bytes += count * stride;
  }
  return (bytes / sizeof(std::max_align_t)) +
         static_cast<std::size_t>(bytes % sizeof(std::max_align_t) != 0);
}

template <class T>
std::span<T> BorrowDecodeStorage(std::span<std::byte>& storage, std::size_t count) {
  void* pointer = storage.data();
  auto space = storage.size();
  const auto bytes = count * sizeof(T);
  std::align(alignof(T), bytes, pointer, space);
  const auto skipped = storage.size() - space;
  const auto values = ElementSlots<T>(storage.subspan(skipped, bytes));
  storage = storage.subspan(skipped + bytes);
  return values;
}

// 一次会话只申请一个连续工作区，避免五份临时存储分别推进 GC 和进入不同的分配档。
class DecodeStorage final {
 public:
  DecodeStorage(Heap& heap, DecodeStorageSizes sizes)
      : allocation_(heap, DecodeStorageWords(sizes)) {
    if (!allocation_.IsAllocated()) {
      return;
    }
    auto storage = std::as_writable_bytes(allocation_.values());
    tasks_ = BorrowDecodeStorage<DecodeTask>(storage, sizes.tasks);
    order_ = BorrowDecodeStorage<std::size_t>(storage, sizes.tasks);
    values_ = BorrowDecodeStorage<Value>(storage, sizes.tasks);
    fields_ = BorrowDecodeStorage<NativeJSONArgument>(storage, sizes.fields);
    objects_ = BorrowDecodeStorage<BoundObject>(storage, sizes.objects);
  }

  [[nodiscard]] bool IsAllocated() const noexcept { return allocation_.IsAllocated(); }
  [[nodiscard]] std::span<DecodeTask> tasks() const noexcept { return tasks_; }
  [[nodiscard]] std::span<std::size_t> order() const noexcept { return order_; }
  [[nodiscard]] std::span<Value> values() const noexcept { return values_; }
  [[nodiscard]] std::span<NativeJSONArgument> fields() const noexcept { return fields_; }
  [[nodiscard]] std::span<BoundObject> objects() const noexcept { return objects_; }

 private:
  static constexpr std::size_t kInlineWords = 1024 / sizeof(std::max_align_t);
  NativeBuffer<std::max_align_t, kInlineWords> allocation_;
  std::span<DecodeTask> tasks_;
  std::span<std::size_t> order_;
  std::span<Value> values_;
  std::span<NativeJSONArgument> fields_;
  std::span<BoundObject> objects_;
};

std::uint32_t NonNullablePlan(std::span<const NativeJSONDecodePlan> plans, std::uint32_t plan) {
  while (plans[plan].kind == JSONDecodeKind::Nullable) {
    plan = plans[plan].element;
  }
  return plan;
}

bool IsScalarClass(std::span<const NativeJSONDecodePlan> plans, std::uint32_t plan) {
  const auto& description = plans[NonNullablePlan(plans, plan)];
  return description.scalar_parameters != 0;
}

bool IsMatchingJSONType(yyjson_val* value,
                        std::uint32_t plan,
                        std::span<const NativeJSONDecodePlan> plans) {
  if (plans[plan].kind == JSONDecodeKind::Nullable && yyjson_is_null(value)) {
    return true;
  }
  switch (plans[NonNullablePlan(plans, plan)].kind) {
    case JSONDecodeKind::Dynamic:
      return true;
    case JSONDecodeKind::Bool:
      return yyjson_is_bool(value);
    case JSONDecodeKind::Int:
      return yyjson_is_int(value);
    case JSONDecodeKind::Double:
      return yyjson_is_real(value);
    case JSONDecodeKind::String:
      return yyjson_is_str(value);
    case JSONDecodeKind::Array:
      return yyjson_is_arr(value);
    case JSONDecodeKind::Class:
    case JSONDecodeKind::Map:
      return yyjson_is_obj(value);
    case JSONDecodeKind::Nullable:
      break;
  }
  std::unreachable();
}

std::expected<Value, ExecutionStatus> MaterializeJSONScalar(
    NativeJSONMaterialization& materialization,
    yyjson_val* value) {
  if (yyjson_is_null(value)) {
    return Value::Null();
  }
  if (yyjson_is_bool(value)) {
    return Value::Boolean(yyjson_get_bool(value));
  }
  if (yyjson_is_num(value)) {
    return ParsedJSON::Number(value);
  }
  auto* string = materialization.MaterializeString(value);
  return string != nullptr ? std::expected<Value, ExecutionStatus>(Value::String(string))
                           : std::unexpected(ExecutionStatus::OutOfMemory);
}

std::size_t TaskCapacity(std::span<const NativeJSONDecodePlan> plans,
                         const ParsedJSON& document,
                         std::uint32_t plan) {
  const auto& root = plans[NonNullablePlan(plans, plan)];
  if (IsScalarClass(plans, plan)) {
    return 2;
  }
  if (root.kind == JSONDecodeKind::Array && IsScalarClass(plans, root.element)) {
    // 标量对象只复用根、当前元素和失败字段三个路径节点。
    return 3;
  }
  return document.size();
}

// 校验先生成有限值树的后序次序；物化只消费该次序，用户构造调用不递归驱动 JSON 遍历。
class DecodeSession final {
 public:
  DecodeSession(NativeExecution& execution,
                ParsedJSON& document,
                const NativeImage& image,
                std::uint32_t plan)
      : execution_(&execution),
        document_(&document),
        heap_(&execution.isolate().heap()),
        image_(&image),
        plans_(image.json_decode_plans.values()),
        root_plan_(plan),
        scalar_array_(plans_[NonNullablePlan(plans_, plan)].kind == JSONDecodeKind::Array &&
                      IsScalarClass(plans_, plans_[NonNullablePlan(plans_, plan)].element) &&
                      yyjson_is_arr(document.root())),
        storage_(*heap_,
                 {
                     .tasks = TaskCapacity(plans_, document, plan),
                     .fields = document.size() / 2,
                     .objects = scalar_array_ ? yyjson_arr_size(document.root()) : 0,
                 }),
        materialization_{.heap = heap_, .cached_string = {}, .references = {}} {}

  std::expected<void, JsonRuntimeError> Validate();
  std::expected<Value, ExecutionStatus> Materialize(
      std::span<const NativeJSONConstructor> constructors);

 private:
  void AddChild(std::size_t parent,
                yyjson_val* value,
                std::uint32_t plan,
                std::string_view key,
                std::size_t position);
  std::expected<void, JsonRuntimeError> ValidateTask(std::size_t index);
  std::expected<void, JsonRuntimeError> ValidateObject(std::size_t index,
                                                       const NativeJSONDecodePlan& plan);
  std::expected<void, JsonRuntimeError> ValidateScalarArray(const NativeJSONDecodePlan& root);
  std::expected<void, JsonRuntimeError> PopulateChildren(std::size_t index);
  JsonRuntimeError Error(std::size_t index,
                         JsonRuntimeError::Kind kind,
                         std::optional<std::string_view> key = std::nullopt,
                         yyjson_val* token = nullptr);
  [[nodiscard]] std::string Path(std::size_t index) const;
  std::expected<Value, ExecutionStatus> MaterializeTask(std::size_t index);
  std::expected<Value, ExecutionStatus> MaterializeClass(std::size_t index,
                                                         const NativeJSONDecodePlan& plan,
                                                         NativeEntry constructor);
  std::expected<Value, ExecutionStatus> MaterializeContainer(std::size_t index);
  std::expected<Value, ExecutionStatus> MaterializeScalarArray(const NativeJSONDecodePlan& root,
                                                               NativeJSONConstructor constructor);
  std::expected<Value, ExecutionStatus> MaterializeCompiledClass(const DecodeTask& task,
                                                                 const NativeJSONDecodePlan& plan,
                                                                 NativeJSONConstructor constructor);
  std::expected<void, JsonRuntimeError> ValidateScalarFields(std::size_t index,
                                                             const NativeJSONDecodePlan& plan,
                                                             std::span<yyjson_val* const> supplied);
  std::expected<void, ExecutionStatus> EncodeScalarArguments(const DecodeTask& task,
                                                             std::span<NativeValue> input,
                                                             std::size_t count);

  NativeExecution* execution_;
  ParsedJSON* document_;
  Heap* heap_;
  const NativeImage* image_;
  std::span<const NativeJSONDecodePlan> plans_;
  std::uint32_t root_plan_;
  bool scalar_array_;
  DecodeStorage storage_;
  // 物化借用该次调用的一份参数存储；校验只记录已出现构造契约的最大宽度。
  std::span<NativeValue> arguments_;
  std::span<NativeJSONArgument> mapped_arguments_;
  NativeJSONMaterialization materialization_;
  std::span<const NativeJSONConstructor> constructors_;
  std::size_t parameter_capacity_ = 0;
  std::size_t reference_capacity_ = 0;
  RootRange roots_{std::nullopt};
  RootRange string_root_{std::nullopt};
  std::size_t count_ = 1;
  std::size_t completed_ = 0;
  std::size_t field_count_ = 0;
};

void DecodeSession::AddChild(std::size_t parent,
                             yyjson_val* value,
                             std::uint32_t plan,
                             std::string_view key,
                             std::size_t position) {
  const auto index = count_++;
  const auto tasks = storage_.tasks();
  auto& owner = tasks[parent];
  auto& child = tasks[index];
  child = kEmptyTask;
  child.value = value;
  child.plan = plan;
  child.parent = parent;
  child.key = key;
  child.position = position;
  child.array_element = yyjson_is_arr(owner.value);
  if (owner.last_child == kNoTask) {
    owner.first_child = index;
  } else {
    tasks[owner.last_child].next = index;
  }
  owner.last_child = index;
}

std::string DecodeSession::Path(std::size_t index) const {
  const auto tasks = storage_.tasks();
  const auto order = storage_.order();
  std::size_t count = 0;
  while (tasks[index].parent != kNoTask) {
    order[count++] = index;
    index = tasks[index].parent;
  }
  std::string path = "$";
  while (count != 0) {
    const auto& task = tasks[order[--count]];
    if (task.array_element) {
      path += '[' + std::to_string(task.position) + ']';
    } else {
      AppendJSONKey(path, task.key);
    }
  }
  return path;
}

JsonRuntimeError DecodeSession::Error(std::size_t index,
                                      JsonRuntimeError::Kind kind,
                                      std::optional<std::string_view> key,
                                      yyjson_val* token) {
  const auto& task = storage_.tasks()[index];
  const auto& plan = plans_[NonNullablePlan(plans_, task.plan)];
  auto path = Path(index);
  if (key) {
    AppendJSONKey(path, *key);
  }
  const auto* value = key ? token : task.value;
  const auto* actual_value = value;
  if (kind == JsonRuntimeError::Kind::UnknownField && key) {
    auto iterator = yyjson_obj_iter_with(task.value);
    while (auto* field = yyjson_obj_iter_next(&iterator)) {
      if (Text(field) == *key) {
        actual_value = yyjson_obj_iter_get_val(field);
      }
    }
  }
  std::optional<std::string_view> expected;
  if (kind == JsonRuntimeError::Kind::TypeMismatch) {
    expected = plans_[task.plan].name.text();
  } else if (kind == JsonRuntimeError::Kind::MissingField && key) {
    for (const auto& parameter : plan.parameters.values()) {
      if (parameter.name.text() == *key) {
        expected = plans_[parameter.node].name.text();
        break;
      }
    }
  }
  return {
      .offset = value == nullptr ? 0 : document_->Offset(value),
      .message = {},
      .kind = kind,
      .path = std::move(path),
      .expected = expected,
      .actual = Actual(actual_value),
      .has_offset = value != nullptr,
  };
}

std::expected<void, JsonRuntimeError> DecodeSession::ValidateObject(
    std::size_t index,
    const NativeJSONDecodePlan& plan) {
  const auto& task = storage_.tasks()[index];
  const auto parameters = plan.parameters.values();
  parameter_capacity_ = std::max(parameter_capacity_, parameters.size());
  reference_capacity_ =
      std::max(reference_capacity_, static_cast<std::size_t>(plan.reference_parameters));
  constexpr std::size_t kInlineFields = 64;
  NativeBuffer<yyjson_val*, kInlineFields> fields(*heap_, parameters.size());
  if (!fields.IsAllocated()) {
    return std::unexpected(Oom());
  }
  const auto supplied = fields.values();
  std::uninitialized_value_construct_n(supplied.data(), supplied.size());
  const auto lookup = plan.parameter_lookup.values();
  const auto mask = lookup.size() - 1;
  yyjson_val* unknown = nullptr;
  std::size_t ordinal = 0;
  bool parameters_in_order = true;
  auto iterator = yyjson_obj_iter_with(task.value);
  while (auto* key = yyjson_obj_iter_next(&iterator)) {
    const auto name = Text(key);
    // 参数顺序是常见输入的候选；任意重排、重复及未知键仍由同一查找表确定位置。
    if (ordinal < parameters.size() && IsSameFieldName(parameters[ordinal].name.text(), name)) {
      supplied[ordinal++] = yyjson_obj_iter_get_val(key);
      continue;
    }
    parameters_in_order = false;
    ++ordinal;
    auto slot = JSONFieldHash(name) & mask;
    while (lookup[slot] != 0 && !IsSameFieldName(parameters[lookup[slot] - 1].name.text(), name)) {
      slot = (slot + 1) & mask;
    }
    const auto position = lookup[slot];
    if (position != 0) {
      supplied[position - 1] = yyjson_obj_iter_get_val(key);
    } else if (unknown == nullptr) {
      unknown = key;
    }
  }
  // 完整的顺序映射已经证明每个参数均出现一次；其他映射仍按 schema 顺序报告首个缺项。
  if (!parameters_in_order || ordinal != parameters.size()) {
    for (std::size_t position = 0; position < parameters.size(); ++position) {
      const auto& parameter = parameters[position];
      if (supplied[position] == nullptr && parameter.optional == 0) {
        return std::unexpected(
            Error(index, JsonRuntimeError::Kind::MissingField, parameter.name.text()));
      }
    }
  }
  if (unknown != nullptr) {
    return std::unexpected(
        Error(index, JsonRuntimeError::Kind::UnknownField, Text(unknown), unknown));
  }
  if (plan.scalar_parameters != 0) {
    return ValidateScalarFields(index, plan, supplied);
  }
  std::size_t position = 0;
  for (const auto& parameter : parameters) {
    if (auto* child = supplied[position]) {
      AddChild(index, child, parameter.node, parameter.name.text(), position);
    }
    ++position;
  }
  return {};
}

std::expected<void, JsonRuntimeError> DecodeSession::ValidateScalarFields(
    std::size_t index,
    const NativeJSONDecodePlan& plan,
    std::span<yyjson_val* const> supplied) {
  auto& owner = storage_.tasks()[index];
  owner.parameters = field_count_;
  const auto parameters = plan.parameters.values();
  const auto bound_fields = storage_.fields();
  for (std::size_t position = 0; position < parameters.size(); ++position) {
    auto* value = supplied[position];
    if (value == nullptr) {
      continue;
    }
    const auto& parameter = parameters[position];
    if ((value->tag & parameter.validation_mask) != parameter.validation_tag &&
        (parameter.nullable == 0 || !yyjson_is_null(value))) {
      AddChild(index, value, parameter.node, parameter.name.text(), position);
      return std::unexpected(Error(count_ - 1, JsonRuntimeError::Kind::TypeMismatch));
    }
    bound_fields[field_count_++] = {.value = value, .position = position};
  }
  owner.parameter_count = field_count_ - owner.parameters;
  return {};
}

std::expected<void, JsonRuntimeError> DecodeSession::PopulateChildren(std::size_t index) {
  const auto& task = storage_.tasks()[index];
  const auto plan_index = NonNullablePlan(plans_, task.plan);
  const auto& plan = plans_[plan_index];
  const auto child_plan = plan.kind == JSONDecodeKind::Dynamic ? plan_index : plan.element;
  if (plan.kind == JSONDecodeKind::Class) {
    return ValidateObject(index, plan);
  }
  std::size_t position = 0;
  if (yyjson_is_arr(task.value)) {
    auto iterator = yyjson_arr_iter_with(task.value);
    while (auto* child = yyjson_arr_iter_next(&iterator)) {
      AddChild(index, child, child_plan, {}, position++);
    }
  } else if (yyjson_is_obj(task.value)) {
    if (auto indexed = document_->IndexFields(); !indexed) {
      return indexed;
    }
    auto iterator = yyjson_obj_iter_with(task.value);
    while (auto* key = yyjson_obj_iter_next(&iterator)) {
      if (document_->IsFirstKey(task.value, key)) {
        AddChild(index, document_->Field(task.value, Text(key)), child_plan, Text(key), position++);
      }
    }
  }
  return {};
}

std::expected<void, JsonRuntimeError> DecodeSession::ValidateTask(std::size_t index) {
  const auto& task = storage_.tasks()[index];
  if (!IsMatchingJSONType(task.value, task.plan, plans_)) {
    return std::unexpected(Error(index, JsonRuntimeError::Kind::TypeMismatch));
  }
  if (yyjson_is_null(task.value)) {
    return {};
  }
  return PopulateChildren(index);
}

std::expected<void, JsonRuntimeError> DecodeSession::Validate() {
  if (!storage_.IsAllocated()) {
    return std::unexpected(Oom());
  }
  const auto tasks = storage_.tasks();
  tasks.front() = kEmptyTask;
  tasks.front().value = document_->root();
  tasks.front().plan = root_plan_;
  const auto& root = plans_[NonNullablePlan(plans_, root_plan_)];
  if (scalar_array_) {
    return ValidateScalarArray(root);
  }
  std::size_t index = 0;
  for (;;) {
    const auto status = execution_->isolate().native_control().Poll();
    if (status != ExecutionStatus::Returned) {
      return std::unexpected(JsonRuntimeError{
          .status = status,
          .message = "JSON decoding stopped",
          .expected = {},
          .actual = {},
      });
    }
    if (auto validated = ValidateTask(index); !validated) {
      return validated;
    }
    if (tasks[index].first_child != kNoTask) {
      index = tasks[index].first_child;
      continue;
    }
    for (;;) {
      storage_.order()[completed_++] = index;
      if (tasks[index].next != kNoTask) {
        index = tasks[index].next;
        break;
      }
      index = tasks[index].parent;
      if (index == kNoTask) {
        return {};
      }
    }
  }
}

std::expected<void, JsonRuntimeError> DecodeSession::ValidateScalarArray(
    const NativeJSONDecodePlan& root) {
  const auto& element = plans_[NonNullablePlan(plans_, root.element)];
  const auto tasks = storage_.tasks();
  const auto objects = storage_.objects();
  constexpr std::size_t kElementTask = 1;
  const auto index = kElementTask;
  count_ = kElementTask + 1;
  auto& task = tasks[index];
  task = kEmptyTask;
  task.plan = root.element;
  task.parent = 0;
  task.array_element = true;
  std::size_t position = 0;
  auto iterator = yyjson_arr_iter_with(document_->root());
  while (auto* value = yyjson_arr_iter_next(&iterator)) {
    const auto status = execution_->isolate().native_control().Poll();
    if (status != ExecutionStatus::Returned) {
      return std::unexpected(JsonRuntimeError{
          .status = status,
          .message = "JSON decoding stopped",
          .expected = {},
          .actual = {},
      });
    }
    // 成功的标量校验不添加子任务；失败时立即返回，路径链接无须逐元素重置。
    task.value = value;
    task.position = position;
    task.parameters = kNoTask;
    task.parameter_count = 0;
    if (!IsMatchingJSONType(value, root.element, plans_)) {
      return std::unexpected(Error(index, JsonRuntimeError::Kind::TypeMismatch));
    }
    if (!yyjson_is_null(value)) {
      if (auto validated = ValidateObject(index, element); !validated) {
        return validated;
      }
    }
    objects[position++] = {
        .value = value,
        .parameters = task.parameters,
        .parameter_count = task.parameter_count,
    };
  }
  return {};
}

std::expected<void, ExecutionStatus> DecodeSession::EncodeScalarArguments(
    const DecodeTask& task,
    std::span<NativeValue> input,
    std::size_t count) {
  const auto values = materialization_.references;
  std::ranges::fill(values, Value::Null());
  const auto supplied = storage_.fields().subspan(task.parameters, task.parameter_count);
  std::size_t reference = 0;
  for (const auto& field : supplied) {
    const auto* token = field.value;
    NativeValue value;
    switch (yyjson_get_type(token)) {
      case YYJSON_TYPE_NULL:
        break;
      case YYJSON_TYPE_BOOL:
        value = {
            .payload = static_cast<std::uint64_t>(yyjson_get_bool(token)),
            .kind = NativeValueKind::Boolean,
        };
        break;
      case YYJSON_TYPE_NUM: {
        const auto integer = yyjson_is_int(token);
        value = {
            .payload = integer ? yyjson_get_uint(token)
                               : std::bit_cast<std::uint64_t>(yyjson_get_real(token)),
            .kind = integer ? NativeValueKind::Integer : NativeValueKind::Double,
        };
        break;
      }
      case YYJSON_TYPE_STR: {
        auto* string = materialization_.MaterializeString(token);
        if (string == nullptr) {
          return std::unexpected(ExecutionStatus::OutOfMemory);
        }
        const auto rooted = Value::String(string);
        values[reference++] = rooted;
        value = EncodeNativeValue(rooted);
        break;
      }
      default:
        std::unreachable();
    }
    input[field.position] = value;
    input[count + field.position] = {.payload = 1, .kind = NativeValueKind::Boolean};
  }
  return {};
}

std::expected<Value, ExecutionStatus> DecodeSession::MaterializeClass(
    std::size_t index,
    const NativeJSONDecodePlan& plan,
    NativeEntry constructor) {
  const auto& task = storage_.tasks()[index];
  const auto count = plan.parameters.size;
  const auto input = arguments_.first(count * 2);
  if (task.parameter_count != count || task.parameters == kNoTask) {
    for (std::size_t parameter = 0; parameter < count; ++parameter) {
      input[parameter] = {};
      input[count + parameter] = {.kind = NativeValueKind::Boolean};
    }
  }
  if (task.parameters != kNoTask) {
    if (auto encoded = EncodeScalarArguments(task, input, count); !encoded) {
      return std::unexpected(encoded.error());
    }
  } else {
    for (auto child = task.first_child; child != kNoTask; child = storage_.tasks()[child].next) {
      const auto parameter = storage_.tasks()[child].position;
      input[parameter] = EncodeNativeValue(storage_.values()[child]);
      input[count + parameter] = EncodeNativeValue(Value::Boolean(true));
    }
  }
  NativeValue output;
  const auto status =
      static_cast<ExecutionStatus>(constructor(execution_, input.data(), input.size(), &output));
  return status == ExecutionStatus::Returned
             ? std::expected<Value, ExecutionStatus>(DecodeNativeValue(output))
             : std::unexpected(status);
}

std::expected<Value, ExecutionStatus> DecodeSession::MaterializeTask(std::size_t index) {
  const auto& task = storage_.tasks()[index];
  const auto plan_index = NonNullablePlan(plans_, task.plan);
  const auto& plan = plans_[plan_index];
  if (!yyjson_is_ctn(task.value)) {
    return MaterializeJSONScalar(materialization_, task.value);
  }
  if (plan.kind == JSONDecodeKind::Class) {
    const auto constructor = constructors_.empty() ? nullptr : constructors_[plan_index];
    if (constructor != nullptr) {
      return MaterializeCompiledClass(task, plan, constructor);
    }
    return MaterializeClass(index, plan, image_->function(plan.constructor).entry);
  }
  return MaterializeContainer(index);
}

std::expected<Value, ExecutionStatus> DecodeSession::MaterializeContainer(std::size_t index) {
  const auto& task = storage_.tasks()[index];
  const auto& plan = plans_[NonNullablePlan(plans_, task.plan)];
  auto& isolate = execution_->isolate();
  const auto& layouts = execution_->instance().layouts();
  HeapObject* object = nullptr;
  if (yyjson_is_arr(task.value)) {
    const auto* layout = plan.kind == JSONDecodeKind::Dynamic ? &isolate.dynamic_array_layout()
                                                              : layouts.types.at(plan.type).array;
    object = heap_->AllocateArray(*layout, yyjson_get_len(task.value));
  } else {
    const auto* layout = plan.kind == JSONDecodeKind::Dynamic
                             ? &isolate.dynamic_map_layout()
                             : layouts.types.at(plan.type).collection;
    object = heap_->AllocateCollection(*layout);
  }
  if (object == nullptr) {
    return std::unexpected(ExecutionStatus::OutOfMemory);
  }
  auto container = Value::Object(object);
  RootRange root(*heap_, &container, 1, std::nullopt);
  for (auto child = task.first_child; child != kNoTask; child = storage_.tasks()[child].next) {
    const auto& entry = storage_.tasks()[child];
    const auto value = storage_.values()[child];
    if (entry.array_element) {
      if (plan.kind == JSONDecodeKind::Array &&
          plans_[NonNullablePlan(plans_, plan.element)].kind == JSONDecodeKind::Class) {
        // 计划验证及构造器返回契约已证明元素类型；位置由本数组的遍历产生。
        const auto& layout = *layouts.types[plan.type].array;
        StoreElementStorage(layout, internal::ArrayBytes(*object, layout), entry.position, value);
        heap_->WriteBarrier(*object, value);
        continue;
      }
      if (auto stored =
              heap_->SetElement(*object, static_cast<std::uint32_t>(entry.position), value);
          !stored) {
        return std::unexpected(ArrayExecutionStatus(stored.error()));
      }
    } else {
      auto* string = heap_->AllocateString(entry.key);
      if (string == nullptr) {
        return std::unexpected(ExecutionStatus::OutOfMemory);
      }
      auto key = Value::String(string);
      RootRange key_root(*heap_, &key, 1, std::nullopt);
      if (auto stored = heap_->InsertCollection(*object, key, value); !stored) {
        return std::unexpected(stored.error());
      }
    }
  }
  return container;
}

std::expected<Value, ExecutionStatus> DecodeSession::Materialize(
    std::span<const NativeJSONConstructor> constructors) {
  constructors_ = constructors;
  const auto& root = plans_[NonNullablePlan(plans_, root_plan_)];
  const auto scalar_constructor = scalar_array_ && !constructors.empty()
                                      ? constructors[NonNullablePlan(plans_, root.element)]
                                      : nullptr;
  constexpr std::size_t kInlineArguments = 128;
  constexpr std::size_t kInlineReferences = 8;
  NativeBuffer<NativeValue, kInlineArguments> arguments(
      *heap_, scalar_constructor == nullptr ? parameter_capacity_ * 2 : 0);
  NativeBuffer<NativeJSONArgument, kInlineArguments / 2> mapped_arguments(
      *heap_, constructors.empty() ? 0 : parameter_capacity_);
  NativeBuffer<Value, kInlineReferences> reference_storage(*heap_, reference_capacity_);
  if (!arguments.IsAllocated() || !mapped_arguments.IsAllocated() ||
      !reference_storage.IsAllocated()) {
    return std::unexpected(ExecutionStatus::OutOfMemory);
  }
  arguments_ = arguments.values();
  mapped_arguments_ = mapped_arguments.values();
  materialization_.references = reference_storage.values();
  const auto values = storage_.values().first(scalar_array_ ? 1 : count_);
  std::uninitialized_value_construct_n(values.data(), values.size());
  roots_.Attach(*heap_, values.data(), values.size());
  string_root_.Attach(*heap_, &materialization_.cached_string, 1);
  const auto references = materialization_.references;
  std::uninitialized_value_construct_n(references.data(), references.size());
  const RootRange reference_roots(*heap_, references.data(), references.size(), std::nullopt);
  if (scalar_array_) {
    return MaterializeScalarArray(root, scalar_constructor);
  }
  for (const auto index : storage_.order().first(completed_)) {
    const auto status = execution_->isolate().native_control().Poll();
    if (status != ExecutionStatus::Returned) {
      return std::unexpected(status);
    }
    auto value = MaterializeTask(index);
    if (!value) {
      return value;
    }
    storage_.values()[index] = *value;
  }
  return storage_.values().front();
}

std::expected<Value, ExecutionStatus> DecodeSession::MaterializeScalarArray(
    const NativeJSONDecodePlan& root,
    NativeJSONConstructor constructor) {
  const auto& layout = *execution_->instance().layouts().types[root.type].array;
  const auto objects = storage_.objects();
  auto* array = heap_->AllocateArray(layout, objects.size());
  if (array == nullptr) {
    return std::unexpected(ExecutionStatus::OutOfMemory);
  }
  const auto output = Value::Object(array);
  storage_.values().front() = output;
  const auto& plan = plans_[NonNullablePlan(plans_, root.element)];
  auto& task = storage_.tasks()[1];
  for (std::size_t position = 0; position < objects.size(); ++position) {
    const auto status = execution_->isolate().native_control().Poll();
    if (status != ExecutionStatus::Returned) {
      return std::unexpected(status);
    }
    const auto& object = objects[position];
    if (yyjson_is_null(object.value)) {
      continue;
    }
    task.parameters = object.parameters;
    task.parameter_count = object.parameter_count;
    auto value = constructor != nullptr
                     ? MaterializeCompiledClass(task, plan, constructor)
                     : MaterializeClass(1, plan, image_->function(plan.constructor).entry);
    if (!value) {
      return value;
    }
    StoreElementStorage(layout, internal::ArrayBytes(*array, layout), position, *value);
    heap_->WriteBarrier(*array, *value);
  }
  return output;
}

std::expected<Value, ExecutionStatus> DecodeSession::MaterializeCompiledClass(
    const DecodeTask& task,
    const NativeJSONDecodePlan& plan,
    NativeJSONConstructor constructor) {
  auto supplied = storage_.fields().subspan(task.parameters, task.parameter_count);
  if (supplied.size() != plan.parameters.size) {
    const auto mapped = mapped_arguments_.first(plan.parameters.size);
    std::uninitialized_value_construct_n(mapped.data(), mapped.size());
    for (const auto& field : supplied) {
      mapped[field.position] = field;
    }
    supplied = mapped;
  }
  std::ranges::fill(materialization_.references, Value::Null());
  NativeValue output;
  const auto status = static_cast<ExecutionStatus>(
      constructor(execution_, &materialization_, supplied.data(), &output));
  return status == ExecutionStatus::Returned
             ? std::expected<Value, ExecutionStatus>(DecodeNativeValue(output))
             : std::unexpected(status);
}

std::expected<Value, JsonRuntimeError> MaterializedJSON(
    std::expected<Value, ExecutionStatus> result) {
  if (result) {
    return *result;
  }
  return std::unexpected(JsonRuntimeError{
      .status = result.error(),
      .message = {},
      .expected = {},
      .actual = {},
  });
}

[[clang::noinline]] std::expected<Value, JsonRuntimeError> DecodeJSONTree(
    NativeExecution& execution,
    ParsedJSON& document,
    const NativeImage& image,
    std::uint32_t plan,
    std::span<const NativeJSONConstructor> constructors) {
  DecodeSession session(execution, document, image, plan);
  if (auto validated = session.Validate(); !validated) {
    return std::unexpected(std::move(validated.error()));
  }
  return MaterializedJSON(session.Materialize(constructors));
}

std::expected<Value, JsonRuntimeError> DecodeJSONDocument(
    NativeExecution& execution,
    ParsedJSON& document,
    const NativeImage& image,
    std::uint32_t plan,
    const NativeJSONConstructor* constructors) {
  auto* value = document.root();
  // 解析已验证全部数字。标量根不需要树任务、后序列表或构造参数工作区。
  if (!yyjson_is_ctn(value) && IsMatchingJSONType(value, plan, image.json_decode_plans.values())) {
    NativeJSONMaterialization materialization{
        .heap = &execution.isolate().heap(),
        .cached_string = {},
        .references = {},
    };
    return MaterializedJSON(MaterializeJSONScalar(materialization, value));
  }
  const auto table = constructors == nullptr
                         ? std::span<const NativeJSONConstructor>{}
                         : std::span(constructors, image.json_decode_plans.size);
  return DecodeJSONTree(execution, document, image, plan, table);
}

std::string_view ErrorCode(JsonRuntimeError::Kind kind) {
  switch (kind) {
    case JsonRuntimeError::Kind::Syntax:
      return "syntax_error";
    case JsonRuntimeError::Kind::NumberOutOfRange:
      return "number_out_of_range";
    case JsonRuntimeError::Kind::TypeMismatch:
      return "type_mismatch";
    case JsonRuntimeError::Kind::MissingField:
      return "missing_field";
    case JsonRuntimeError::Kind::UnknownField:
      return "unknown_field";
  }
  std::unreachable();
}

std::string_view DecodeErrorMessage(const JsonRuntimeError& error) {
  switch (error.kind) {
    case JsonRuntimeError::Kind::TypeMismatch:
      return "JSON value has the wrong type";
    case JsonRuntimeError::Kind::MissingField:
      return "required JSON field is missing";
    case JsonRuntimeError::Kind::UnknownField:
      return "unknown JSON field";
    default:
      return error.message;
  }
}

std::expected<Value, ExecutionStatus> Record(NativeExecution& execution,
                                             std::uint32_t type,
                                             std::span<Value> fields) {
  auto& heap = execution.isolate().heap();
  RootRange roots(heap, fields.data(), fields.size(), std::nullopt);
  auto* object = heap.AllocateInstance(*execution.instance().layouts().classes.at(type), fields);
  if (object == nullptr) {
    return std::unexpected(ExecutionStatus::OutOfMemory);
  }
  return Value::Object(object);
}

std::expected<Value, ExecutionStatus> InputError(NativeExecution& execution,
                                                 std::uint32_t type,
                                                 const JsonRuntimeError& error) {
  auto& heap = execution.isolate().heap();
  std::array<Value, kErrorFieldCount> fields;
  RootRange roots(heap, fields.data(), fields.size(), std::nullopt);
  const std::array<std::optional<std::string_view>, kErrorFieldCount> texts{
      ErrorCode(error.kind), error.path,   error.expected,
      error.actual,          std::nullopt, DecodeErrorMessage(error),
  };
  for (std::size_t index = 0; index < texts.size(); ++index) {
    const auto& text = texts[index];
    if (text) {
      auto* string = heap.AllocateString(*text);
      if (string == nullptr) {
        return std::unexpected(ExecutionStatus::OutOfMemory);
      }
      fields[index] = Value::String(string);
    }
  }
  if (error.has_offset) {
    fields[4] = Value::Integer(static_cast<std::int64_t>(error.offset));
  }
  return Record(execution, type, fields);
}

std::expected<Value, ExecutionStatus> Failure(NativeExecution& execution,
                                              Builtin builtin,
                                              std::span<const Value> arguments,
                                              const JsonRuntimeError& error) {
  if (error.status != ExecutionStatus::JsonDecodeError) {
    return std::unexpected(error.status);
  }
  auto payload = InputError(execution, static_cast<std::uint32_t>(arguments[2].AsInteger()), error);
  if (!payload) {
    return payload;
  }
  if (builtin == Builtin::JsonTypedParse) {
    return std::unexpected(execution.Throw(*payload));
  }
  std::array fields{Value::Boolean(false), *payload};
  return Record(execution, static_cast<std::uint32_t>(arguments[3].AsInteger()), fields);
}

}  // namespace

extern "C" std::uint8_t vela_native_v1_json_result_parse(NativeExecution* execution,
                                                         const NativeImage* image,
                                                         StringObject* source,
                                                         std::uint32_t plan,
                                                         const NativeJSONConstructor* constructors,
                                                         NativeJSONResultHeader* storage) {
  auto& heap = execution->isolate().heap();
  storage->value = Value::Null();
  storage->success = false;
  auto* result = std::construct_at(StorageAfter<NativeJSONResult>(*storage));
  storage->active = true;
  const auto status = execution->isolate().native_control().Poll();
  if (status != ExecutionStatus::Returned) {
    return ToNativeStatus(status);
  }
  const auto input = Value::String(source);
  const RootRange root(heap, &input, 1, std::nullopt);
  ParsedJSONStorage parse_storage(heap, source->value().size());
  auto document = ParsedJSON::Parse(source->value(), parse_storage);
  if (!document) {
    result->error = std::move(document.error());
  } else {
    auto value = DecodeJSONDocument(*execution, *document, *image, plan, constructors);
    if (!value) {
      result->error = std::move(value.error());
    } else {
      storage->value = *value;
      result->roots.Attach(heap, &storage->value, 1);
      storage->success = true;
    }
  }
  if (result->error && result->error->status != ExecutionStatus::JsonDecodeError) {
    return ToNativeStatus(result->error->status);
  }
  return ToNativeStatus(ExecutionStatus::Returned);
}

extern "C" std::uint8_t vela_native_v1_json_result_wrong_arm(NativeExecution* execution,
                                                             std::uint32_t operation) {
  const auto read = static_cast<JsonResultRead>(operation);
  auto& isolate = execution->isolate();
  auto error =
      CreateError(isolate.heap(), isolate.error_layout(),
                  {
                      .message = read == JsonResultRead::Value ? "JSON result has no success value"
                                                               : "JSON result has no input error",
                      .code = "TypeError",
                  });
  return ToNativeStatus(error ? execution->Throw(*error) : error.error());
}

extern "C" std::uint8_t vela_native_v1_json_result_compare(NativeJSONResultHeader* storage,
                                                           std::uint32_t field,
                                                           const NativeValue* other) noexcept {
  const auto& result = *std::launder(StorageAfter<NativeJSONResult>(*storage));
  // 生成代码只有读取错误支路成功后才能产生比较使用的借用句柄。
  if (!result.error) {
    std::unreachable();
  }
  const auto& error = *result.error;
  const auto value = DecodeNativeValue(*other);
  const auto read = static_cast<JsonResultRead>(field);
  if (read == JsonResultRead::Offset) {
    return static_cast<std::uint8_t>(
        error.has_offset ? value.IsInteger() && std::cmp_equal(value.AsInteger(), error.offset)
                         : value.IsNull());
  }
  std::optional<std::string_view> text;
  switch (read) {
    case JsonResultRead::Code:
      text = ErrorCode(error.kind);
      break;
    case JsonResultRead::Path:
      text = error.path;
      break;
    case JsonResultRead::Expected:
      if (error.expected) {
        text = *error.expected;
      }
      break;
    case JsonResultRead::Actual:
      if (error.actual) {
        text = *error.actual;
      }
      break;
    case JsonResultRead::Message:
      text = DecodeErrorMessage(error);
      break;
    default:
      std::unreachable();
  }
  return static_cast<std::uint8_t>(text ? value.IsString() && value.AsString()->value() == *text
                                        : value.IsNull());
}

extern "C" void vela_native_v1_json_result_release(NativeJSONResultHeader* storage) noexcept {
  if (storage->active) {
    std::destroy_at(std::launder(StorageAfter<NativeJSONResult>(*storage)));
    storage->active = false;
  }
}

std::expected<Value, ExecutionStatus> ExecuteNativeTypedJSON(NativeExecution& execution,
                                                             Builtin builtin,
                                                             std::span<const Value> arguments) {
  const auto status = execution.isolate().native_control().Poll();
  if (status != ExecutionStatus::Returned) {
    return std::unexpected(status);
  }
  auto source = arguments.front();
  RootRange root(execution.isolate().heap(), &source, 1, std::nullopt);
  const auto text = source.AsString()->value();
  ParsedJSONStorage parse_storage(execution.isolate().heap(), text.size());
  auto document = ParsedJSON::Parse(text, parse_storage);
  if (!document) {
    return Failure(execution, builtin, arguments, document.error());
  }
  const auto value =
      DecodeJSONDocument(execution, *document, execution.instance().image(),
                         static_cast<std::uint32_t>(arguments[1].AsInteger()), nullptr);
  if (!value) {
    return Failure(execution, builtin, arguments, value.error());
  }
  if (builtin == Builtin::JsonTypedParse) {
    return *value;
  }
  std::array fields{Value::Boolean(true), *value};
  return Record(execution, static_cast<std::uint32_t>(arguments[3].AsInteger()), fields);
}

}  // namespace vela::runtime
