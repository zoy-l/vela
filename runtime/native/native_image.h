#pragma once

#include <algorithm>

#include <cstddef>
#include <cstdint>
#include <limits>
#include <span>
#include <string_view>

#include "base/declaration.h"
#include "base/inline_layout.h"
#include "base/json_decode.h"
#include "base/native_program_mode.h"
#include "base/source_location.h"
#include "runtime/native/host_callback.h"
#include "runtime/native/native_abi.h"

namespace vela::runtime {

struct HeapObject;
struct NativeFoldedAsyncPlan;

inline constexpr std::uint32_t kNoNativeIndex = std::numeric_limits<std::uint32_t>::max();
inline constexpr std::uint32_t kNativeOptionalParameter = 1;
inline constexpr std::uint32_t kNativeRestParameter = 2;
inline constexpr std::uint32_t kNativeDefaultParameter = 4;
inline constexpr std::uint32_t kNativeAsyncFunction = 1;
inline constexpr std::uint32_t kNativeExportedFunction = 2;
inline constexpr std::uint32_t kNativeTypedFunction = 4;
// 内部入口返回 enum 的标量载荷；进入 runtime Value 表示时需要盒装。
inline constexpr std::uint32_t kNativeEnumResult = 8;
inline constexpr std::uint32_t kNativeGeneratedConstructor = 16;
inline constexpr std::uint32_t kNativePrivateFunction = 32;
// 反射缓存仅在接收者与该版本的规范物理布局相同时使用这个入口。
inline constexpr std::uint32_t kNativeReflectionReceiverLayout = 64;
inline constexpr std::uint32_t kNativeInlineScalarCallback = 1U << 7U;
inline constexpr std::uint32_t kNativeScalarCallbackReadsCell = 1U << 8U;
// computed 字段初始化器返回当前运行时固定形状的私有单元；载荷类型由字段契约独立校验。
inline constexpr std::uint32_t kNativeComputedStorageResult = 1U << 9U;
inline constexpr std::uint32_t kNativePrivateField = 1;
inline constexpr std::uint32_t kNativeConstantField = 2;
inline constexpr std::uint32_t kNativeSignalField = 4;
inline constexpr std::uint32_t kNativeComputedField = 8;
inline constexpr std::uint32_t kNativeFieldHasDefault = 16;
inline constexpr std::uint32_t kNativeReactiveFieldMask = kNativeSignalField | kNativeComputedField;

// 这些记录是生成代码可见的内部 ABI：仅包含固定宽度字段、重定位指针和长度。
// 描述表及所有借用字节均不可变，必须覆盖引用它们的程序状态、闭包与续延的生命周期。
struct NativeText final {
  const char* data = nullptr;
  std::uint64_t size = 0;
  [[nodiscard]] std::string_view text() const noexcept { return {data, size}; }
};

template <class T>
struct NativeTable final {
  const T* data = nullptr;
  std::uint64_t size = 0;
  [[nodiscard]] std::span<const T> values() const noexcept { return {data, size}; }
};

struct NativeTypeDescription final {
  std::uint32_t kind = 0;
  std::uint32_t nullable = 0;
  std::uint32_t index = 0;
};

struct NativeFieldDescription final {
  DeclarationId declaration;
  std::uint32_t type = 0;
  std::uint32_t flags = 0;
  std::uint32_t initializer = kNoNativeIndex;
  SourceLocation default_location;
};

struct NativeClassDescription final {
  NativeText name;
  NativeText native_key;
  NativeText native_contract;
  NativeTable<std::uint32_t> reference_fields;
  NativeTable<std::uint32_t> interfaces;
  // 保留 selector 编号，只存首尾有效目标之间的槽；范围外与 kNoNativeIndex 等价。
  NativeTable<std::uint32_t> dispatch_targets;
  std::uint32_t first_selector = 0;
  std::uint32_t field_count = 0;
  std::uint32_t kind = 0;
  std::uint32_t callable_function = kNoNativeIndex;
  std::uint32_t callable_mode = 0;
  std::uint32_t callable_type = kNoNativeIndex;
  DeclarationId declaration;
  NativeTable<NativeFieldDescription> fields;
  DeclarationId base_class;
  std::uint32_t constructor = kNoNativeIndex;
  NativeTable<NativeText> enum_members;
  NativeTable<InlineSlotKind> value_slots;
  std::uint32_t shared_reader_slot = kNoNativeIndex;

  [[nodiscard]] std::uint32_t VirtualTarget(std::uint32_t selector) const noexcept {
    if (selector < first_selector) {
      return kNoNativeIndex;
    }
    const auto slot = selector - first_selector;
    const auto targets = dispatch_targets.values();
    return slot < targets.size() ? targets[slot] : kNoNativeIndex;
  }
};

struct NativeArrayDescription final {
  NativeText name;
  NativeTypeDescription element;
  std::uint32_t record_fields = 0;
};

struct NativeCollectionDescription final {
  NativeText name;
  NativeTypeDescription key;
  NativeTypeDescription value;
  std::uint32_t has_value = 0;
};

struct NativeSignatureParameter final {
  NativeTypeDescription type;
  std::uint32_t flags = 0;
};

struct NativeSignatureDescription final {
  NativeText name;
  NativeTable<NativeSignatureParameter> parameters;
  NativeTypeDescription result;
  std::uint32_t has_result = 0;
  NativeTypeDescription narrowed_parameter;
  std::uint32_t has_narrowed_parameter = 0;
  NativeTypeDescription false_narrowed_parameter;
  std::uint32_t has_false_narrowed_parameter = 0;
};

struct NativeCallParameter final {
  NativeText name;
  std::uint32_t type = 0;
  std::uint32_t flags = 0;
  [[nodiscard]] bool IsOptional() const noexcept { return (flags & kNativeOptionalParameter) != 0; }
  [[nodiscard]] bool IsRest() const noexcept { return (flags & kNativeRestParameter) != 0; }
  [[nodiscard]] bool HasDefault() const noexcept { return (flags & kNativeDefaultParameter) != 0; }
};

using NativeEntry = std::uint8_t (*)(NativeExecution*,
                                     const NativeValue*,
                                     std::uint64_t,
                                     NativeValue*) noexcept;

// 仅由已解析的零显式实参 callable 调用；对象接收者由 callable 保活并保证类型。
using NativeNullaryEntry = NativeNullaryResult (*)(NativeExecution*, HeapObject*) noexcept;
// 编译映像提供完整的零参数目标表；运行时在分派前验证代码域并切换捕获实例。
using NativeNullaryDispatch = NativeNullaryResult (*)(NativeExecution*,
                                                      HeapObject*,
                                                      std::uint32_t) noexcept;

// items 与 interleaved value/name 快照二选一；不匹配时尚未进入用户代码。
inline constexpr std::uint8_t kNativeReflectionCallMiss = 255;
using NativeReflectionEntry = std::uint8_t (*)(NativeExecution*,
                                               HeapObject*,
                                               const HeapObject*,
                                               const NativeValue*,
                                               NativeValue*) noexcept;

// 仅保存 typed ABI 地址，生成代码按静态签名调用；C++ 不通过擦除后的类型调用。
using NativeTypedEntry = void (*)() noexcept;

// 只由已验证数量与规范数组布局的绑定调用。Miss/Enter 尚无副作用；
// Observe 已完成计算，必须处理返回边界而不能重放函数。
using NativeHostEntry = std::uint8_t (*)(NativeHostContext*, HeapObject*, NativeValue*) noexcept;

enum class NativeHostTarget : std::uint8_t { Generic, X86_64V4 };
// 在绑定时选择一次；CPU 与操作系统均支持该目标后，才可传入对应枚举。
using NativeHostEntrySelector = NativeHostEntry (*)(NativeHostTarget) noexcept;

struct NativeConstructionDescription final {
  DeclarationId type;
  NativeTable<DeclarationId> supplied;
};

struct NativeBindingDependency final {
  DeclarationId target;
  DeclarationId receiver;
};

struct NativeDependencyBlock final {
  std::uint32_t begin = 0;
  std::uint32_t end = 0;
  NativeTable<std::uint32_t> successors;
};

struct NativeFunctionDependencies final {
  NativeTable<DeclarationId> fields;
  NativeTable<DeclarationId> globals;
  NativeTable<std::uint32_t> versions;
  NativeTable<NativeConstructionDescription> constructions;
  DeclarationId lexical_class;
  NativeTable<NativeBindingDependency> bindings;
  NativeTable<DeclarationId> types;
  // 按 fields、globals、versions、constructions、bindings 的顺序对应每条依赖的原 IR 位置。
  NativeTable<std::uint32_t> positions;
  NativeTable<NativeDependencyBlock> blocks;
};

// 封闭映像的有界响应式读形状，记录运行时绑定接收者与操作数所需的信息。
struct NativeReactiveRead final {
  enum class Kind : std::uint8_t {
    None,
    ComputedField,
    ConstantAfterCall,
    ForwardedField,
    SignalAdd,
    ComputedAdd,
    Signal,
    Cutoff,
    CountedReaderSum,
    CountedWatchRead,
    GlobalReaderSum,
    ReaderAdd,
    RepeatedSignalSum,
    GlobalSignalSum,
  };
  enum class OperandKind : std::uint8_t { Literal, Capture };
  static constexpr std::uint64_t kMaxSignalSumTerms = 64;

  Kind kind = Kind::None;
  OperandKind operand_kind = OperandKind::Literal;
  std::uint32_t slot = kNoNativeIndex;
  DeclarationId declaration;
  std::uint64_t operand = 0;

  struct CounterSlots final {
    std::uint32_t object;
    std::uint32_t value;
  };

  [[nodiscard]] bool IsSignalRead() const noexcept {
    return kind == Kind::Signal || kind == Kind::SignalAdd || kind == Kind::RepeatedSignalSum;
  }
  [[nodiscard]] bool IsFixedRead() const noexcept {
    return IsSignalRead() || kind == Kind::ComputedAdd || kind == Kind::Cutoff;
  }
};

struct NativeFunctionDescription final {
  NativeText name;
  NativeText native_symbol;
  NativeTable<NativeCallParameter> parameters;
  NativeTable<SourceLocation> locations;
  NativeEntry entry = nullptr;
  NativeNullaryEntry nullary_entry = nullptr;
  // 调用者保存根/检查点并确认本次安全点未处理请求，再验证 epoch、接收者和执行实例。
  // 入口按具体签名拆包；有界入口复用该安全点并在副作用前检查字段就绪。
  NativeReflectionEntry reflection_entry = nullptr;
  // 可重载 JIT 在发布前绑定；仅优化层的当前版本跨分量调用读取此槽。
  NativeTypedEntry typed_entry = nullptr;
  NativeHostEntrySelector host_entry_selector = nullptr;
  NativeIntegerCallback integer_callback = nullptr;
  std::uint64_t scalar_operand = 0;
  std::uint32_t parameter_count = 0;
  std::uint32_t result_type = kNoNativeIndex;
  std::uint32_t hidden_parameters = 0;
  std::uint32_t receiver_type = kNoNativeIndex;
  std::uint32_t flags = 0;
  std::uint32_t scalar_capture = kNoNativeIndex;
  FunctionIdentity identity;
  const NativeFunctionDependencies* dependencies = nullptr;
  // 仅供直接消费完成值的调用者使用；普通入口仍交付独立 Future。
  const NativeFoldedAsyncPlan* awaited = nullptr;
  const NativeReactiveRead* reactive_read = nullptr;

  [[nodiscard]] bool HasDefaults() const noexcept {
    return std::ranges::any_of(parameters.values(), &NativeCallParameter::HasDefault);
  }
};

struct NativeMemberDescription final {
  NativeText name;
  std::uint32_t receiver_type = 0;
  std::uint32_t target = 0;
  std::uint32_t type = kNoNativeIndex;
  std::uint32_t setter = kNoNativeIndex;
  std::uint32_t kind = 0;
  std::uint32_t read_only = 0;
};

struct NativeDeclarationDescription final {
  DeclarationId identity;
  DeclarationId owner;
  std::uint32_t kind = 0;
  NativeText name;
  NativeTable<NativeText> type_parameters;
  NativeTable<NativeText> enum_members;
  NativeText generic_signature;
  DeclarationId definition;
};

struct NativeJSONDecodeParameter final {
  NativeText name;
  std::uint32_t node = 0;
  std::uint8_t optional = 0;
  // 标量契约直接匹配 yyjson tag，校验热循环无须再遍历 schema 节点。
  std::uint8_t validation_mask = 0;
  std::uint8_t validation_tag = 0;
  std::uint8_t nullable = 0;
};

struct NativeJSONDecodePlan final {
  NativeText name;
  NativeTable<NativeJSONDecodeParameter> parameters;
  NativeTable<std::uint32_t> parameter_lookup;
  JSONDecodeKind kind = JSONDecodeKind::Dynamic;
  std::uint32_t type = 0;
  std::uint32_t element = 0;
  std::uint32_t constructor = kNoNativeIndex;
  std::uint32_t scalar_parameters = 0;
  std::uint32_t reference_parameters = 0;
};

struct NativeReflectionType final {
  std::uint32_t type = 0;
  NativeText module;
  NativeText name;
  NativeTable<std::uint32_t> arguments;
  std::uint32_t base = kNoNativeIndex;
  NativeTable<std::uint32_t> interfaces;
  std::uint32_t flags = 0;
};

struct NativeReflectionMember final {
  DeclarationId declaration;
  std::uint32_t declaring_type = 0;
  NativeText name;
  std::uint32_t kind = 0;
  std::uint32_t flags = 0;
  std::uint32_t type = kNoNativeIndex;
  std::uint32_t target = kNoNativeIndex;
  DeclarationId getter;
  DeclarationId setter;
  NativeTable<NativeCallParameter> parameters;
  NativeTable<std::uint32_t> type_arguments;
};

enum class NativeAttributeValueKind : std::uint8_t {
  Null,
  Integer,
  Double,
  Boolean,
  String,
};

struct NativeAttributeValue final {
  std::uint32_t type = 0;
  std::uint32_t kind = static_cast<std::uint32_t>(NativeAttributeValueKind::Null);
  std::uint64_t payload = 0;
  NativeText text;
};

struct NativeAttribute final {
  DeclarationId target;
  std::uint32_t type = 0;
  NativeTable<NativeAttributeValue> fields;
};

struct NativeImage final {
  std::uint32_t abi_version = kNativeAbiVersion;
  std::uint32_t record_bytes = sizeof(NativeImage);
  NativeText abi_identity;
  NativeText target;
  NativeTable<NativeText> interfaces;
  NativeTable<NativeClassDescription> classes;
  NativeTable<NativeArrayDescription> arrays;
  NativeTable<NativeCollectionDescription> collections;
  NativeTable<NativeSignatureDescription> signatures;
  NativeTable<NativeTypeDescription> types;
  NativeTable<std::uint32_t> array_types;
  NativeTable<std::uint32_t> collection_types;
  NativeTable<NativeText> strings;
  NativeTable<NativeText> source_paths;
  NativeTable<NativeFunctionDescription> functions;
  NativeTable<NativeMemberDescription> members;
  NativeTable<std::uint32_t> global_initializers;
  std::uint64_t revision = 0;
  NativeTable<NativeText> source_texts;
  NativeTable<NativeDeclarationDescription> declarations;
  NativeTable<DeclarationId> interface_declarations;
  NativeTable<DeclarationId> global_declarations;
  NativeTable<DeclarationId> selector_declarations;
  std::uint32_t native_mode = static_cast<std::uint32_t>(NativeProgramMode::Closed);
  NativeTable<std::uint32_t> global_flags;
  NativeTable<NativeJSONDecodePlan> json_decode_plans;
  NativeTable<NativeReflectionType> reflection_types;
  NativeTable<NativeReflectionMember> reflection_members;
  NativeTable<NativeAttribute> attributes;
  // 编译器按函数索引生成绑定计划，实例化不扫描并触及全部函数的冷描述页。
  NativeTable<std::uint32_t> imported_functions;

  [[nodiscard]] bool IsReloadable() const noexcept {
    return native_mode == static_cast<std::uint32_t>(NativeProgramMode::Reloadable);
  }
  [[nodiscard]] const NativeFunctionDescription& function(std::size_t index) const noexcept {
    return functions.values()[index];
  }
};

[[nodiscard]] std::string_view NativeRuntimeAbiIdentity() noexcept;
[[nodiscard]] std::string_view NativeTargetIdentity() noexcept;

}  // namespace vela::runtime
