#pragma once

#include <cstdint>

#include "runtime/heap/heap.h"
#include "runtime/native/native_abi.h"
#include "runtime/value/object.h"
#include "runtime/value/value.h"

namespace vela::runtime {

class StringObject;
struct NativeProgramState;

extern "C" std::uint8_t vela_native_v1_regexp_group(NativeExecution* execution,
                                                    HeapObject* match,
                                                    std::int64_t index,
                                                    NativeValue* result);
extern "C" std::uint8_t vela_native_v1_regexp_named_group(NativeExecution* execution,
                                                          HeapObject* match,
                                                          const StringObject* name,
                                                          NativeValue* result);

// 全部指针与编号来自已实例化的映像；借用参数在整个 helper 调用期间由调用帧保根。
extern "C" std::uint8_t vela_native_v1_type_test(NativeExecution* execution,
                                                 std::uint32_t type,
                                                 const NativeValue* value) noexcept;
enum class NativeGlobalFrame : std::uint8_t { Current, Leaf };
enum class NativeGlobalIndex : std::uint32_t {};
enum class NativeArrayLayoutIndex : std::uint32_t {};
extern "C" HeapObject* vela_native_v1_new_byte_array(NativeExecution* execution,
                                                     std::uint64_t length) noexcept;
extern "C" HeapObject* vela_native_v1_new_byte_view(NativeExecution* execution,
                                                    HeapObject* bytes,
                                                    std::uint32_t offset,
                                                    std::uint32_t length) noexcept;

// Ready 槽由生成代码读取；叶函数调用者需要在初始化期间临时登记逻辑帧。
extern "C" std::uint8_t vela_native_v2_initialize_global(NativeExecution* execution,
                                                         NativeGlobalIndex index,
                                                         std::uint64_t position,
                                                         NativeGlobalFrame frame_kind,
                                                         NativeValue* result);
extern "C" HeapObject* vela_native_v10_new_object(NativeExecution* execution,
                                                  std::uint32_t index) noexcept;
extern "C" std::uint8_t vela_native_v10_new_callable(NativeExecution* execution,
                                                     std::uint32_t index,
                                                     NativeValue* result) noexcept;
extern "C" HeapObject* vela_native_v10_new_array(NativeExecution* execution,
                                                 NativeArrayLayoutIndex index,
                                                 std::uint64_t length) noexcept;
extern "C" HeapObject* vela_native_v1_new_reserved_array(NativeExecution* execution,
                                                         NativeArrayLayoutIndex index,
                                                         std::uint64_t capacity) noexcept;
extern "C" HeapObject* vela_native_v1_new_map_result_array(NativeExecution* execution,
                                                           NativeArrayLayoutIndex index,
                                                           std::uint64_t length) noexcept;
extern "C" std::uint8_t vela_native_v1_filter_integer_range(const HeapObject* source,
                                                            HeapObject* output,
                                                            std::int64_t limit,
                                                            std::uint64_t start,
                                                            std::uint32_t* next) noexcept;
extern "C" HeapObject* vela_native_v1_slice_array(NativeExecution* execution,
                                                  HeapObject* array,
                                                  std::int64_t first,
                                                  std::int64_t last) noexcept;
extern "C" std::uint8_t vela_native_v1_integer_array_order(HeapObject* array,
                                                           std::uint32_t operation,
                                                           NativeValue* result) noexcept;
extern "C" std::uint8_t vela_native_v1_integer_array_batch(NativeExecution* execution,
                                                           HeapObject* array,
                                                           std::uint32_t operation,
                                                           const std::int64_t* arguments,
                                                           std::uint32_t count,
                                                           NativeValue* result) noexcept;
extern "C" void vela_native_v1_release_frame_array(NativeExecution* execution,
                                                   HeapObject* array,
                                                   std::uint64_t observation_epoch) noexcept;
extern "C" void vela_native_v1_release_array_result(NativeExecution* execution,
                                                    HeapObject* array,
                                                    std::uint64_t observation_epoch) noexcept;
extern "C" void vela_native_v1_release_frame_bytes(NativeExecution* execution,
                                                   HeapObject* view,
                                                   std::uint64_t observation_epoch) noexcept;
extern "C" HeapObject* vela_native_v1_new_reactive_list(NativeExecution* execution,
                                                        NativeArrayLayoutIndex index,
                                                        std::uint64_t length) noexcept;
extern "C" std::uint8_t vela_native_v1_push_record(NativeExecution* execution,
                                                   HeapObject* array,
                                                   HeapObject* value,
                                                   NativeValue* result) noexcept;
extern "C" std::uint8_t vela_native_v2_new_collection(NativeExecution* execution,
                                                      std::uint32_t index,
                                                      NativeValue* result,
                                                      std::uint32_t capacity) noexcept;
extern "C" void vela_native_v1_write_barrier(NativeExecution* execution,
                                             HeapObject* object,
                                             const NativeValue* value) noexcept;
extern "C" std::uint8_t vela_native_v1_builtin(NativeExecution* execution,
                                               std::uint32_t operation,
                                               const NativeValue* arguments,
                                               NativeValue* result);
extern "C" std::uint8_t vela_native_v1_numeric_parse(std::uint32_t operation,
                                                     StringObject* source,
                                                     const NativeValue* radix,
                                                     NativeValue* result);
// type 是封闭映像中已证明的 Future 类型，integer 是其静态 int 载荷；分配失败返回 null。
extern "C" HeapObject* vela_native_v1_integer_future(NativeExecution* execution,
                                                     NativeFutureTypeIndex type,
                                                     std::int64_t integer) noexcept;
extern "C" HeapObject* vela_native_v1_string_code_points(NativeExecution* execution,
                                                         const StringObject* string,
                                                         NativeArrayLayoutIndex index) noexcept;
extern "C" HeapObject* vela_native_v1_string_graphemes(NativeExecution* execution,
                                                       const StringObject* string,
                                                       NativeArrayLayoutIndex index);
// 生成代码已验证 index <= length；结果始终为合法字节边界，不分配或触发 GC。
extern "C" std::int64_t vela_native_v1_string_byte_offset(StringObject* string,
                                                          std::uint32_t index) noexcept;
extern "C" std::uint8_t vela_native_v1_string_slice_bytes(NativeExecution* execution,
                                                          StringObject* string,
                                                          std::int64_t start,
                                                          std::int64_t end,
                                                          StringObject** result);
extern "C" std::uint8_t vela_native_v1_string_slice(NativeExecution* execution,
                                                    StringObject* string,
                                                    std::int64_t start,
                                                    std::int64_t end,
                                                    StringObject** result);
extern "C" std::uint8_t vela_native_v1_string_index_of(NativeExecution* execution,
                                                       StringObject* string,
                                                       StringObject* part,
                                                       std::int64_t* result);
extern "C" StringObject* vela_native_v1_string_trim(NativeExecution* execution,
                                                    StringObject* string);
enum class NativeStringAffix : std::uint8_t { Prefix, Suffix };
extern "C" std::uint8_t vela_native_v1_string_affix(StringObject* string,
                                                    StringObject* affix,
                                                    NativeStringAffix kind) noexcept;
extern "C" std::uint8_t vela_native_v12_reflection_invoke(NativeExecution* execution,
                                                          const NativeValue* arguments,
                                                          std::uint64_t count,
                                                          NativeValue* result);
extern "C" std::uint64_t vela_native_v1_integer_text_length(std::int64_t value);
extern "C" std::uint64_t vela_native_v1_double_text_length(double value);
extern "C" StringObject* vela_native_v10_scalar_to_string(NativeExecution* execution,
                                                          const NativeValue* value) noexcept;
// 类型检查与绑定保证 Map/Set 及键/值的固定布局；动态调用在通用 builtin 边界校验。
extern "C" void vela_native_v11_map_get(HeapObject* map,
                                        const NativeValue* key,
                                        NativeValue* result) noexcept;
extern "C" void vela_native_v1_integer_map_get(HeapObject* map,
                                               std::int64_t key,
                                               NativeValue* result) noexcept;
extern "C" void vela_native_v1_double_map_get(HeapObject* map,
                                              double key,
                                              NativeValue* result) noexcept;
extern "C" std::uint8_t vela_native_v1_double_map_set(NativeExecution* execution,
                                                      HeapObject* map,
                                                      double key,
                                                      const NativeValue* value) noexcept;
extern "C" void vela_native_v1_string_map_get(HeapObject* map,
                                              StringObject* key,
                                              NativeValue* result) noexcept;
// fields 是生成代码按 Value 布局写入的扁平记录；nullptr 表示缺失的可空结构体。
// program 保留当前代码版本的布局；字段仅在同步查询期间借用，查询不触发 GC。
extern "C" void vela_native_v1_struct_map_get(const NativeProgramState* program,
                                              HeapObject* map,
                                              std::uint32_t type,
                                              const Value* fields,
                                              std::uint32_t field_count,
                                              NativeValue* result) noexcept;
extern "C" std::uint8_t vela_native_v11_map_set(NativeExecution* execution,
                                                HeapObject* map,
                                                const NativeValue* key,
                                                const NativeValue* value) noexcept;
extern "C" std::uint8_t vela_native_v1_set_add(NativeExecution* execution,
                                               HeapObject* set,
                                               const NativeValue* key,
                                               std::uint8_t* inserted) noexcept;
extern "C" std::uint8_t vela_native_v1_integer_set_add(NativeExecution* execution,
                                                       HeapObject* set,
                                                       std::int64_t key,
                                                       std::uint8_t* inserted) noexcept;
extern "C" std::uint8_t vela_native_v1_string_set_add(NativeExecution* execution,
                                                      HeapObject* set,
                                                      StringObject* key,
                                                      std::uint8_t* inserted) noexcept;
extern "C" std::uint8_t vela_native_v1_collection_has(const HeapObject* collection,
                                                      const NativeValue* key) noexcept;
// Typed IR 保证非空集合；只读取长度，不分配或修改集合。
extern "C" std::uint32_t vela_native_v1_collection_size(const HeapObject* collection) noexcept;
extern "C" std::uint8_t vela_native_v1_integer_collection_has(const HeapObject* collection,
                                                              std::int64_t key) noexcept;
extern "C" std::uint8_t vela_native_v1_string_collection_has(const HeapObject* collection,
                                                             StringObject* key) noexcept;
extern "C" std::uint8_t vela_native_v1_object_collection_has(const HeapObject* collection,
                                                             HeapObject* key) noexcept;
extern "C" std::uint8_t vela_native_v1_identity_collection_has(const HeapObject* collection,
                                                               HeapObject* key) noexcept;
extern "C" std::uint8_t vela_native_v1_object_collection_delete(HeapObject* collection,
                                                                HeapObject* key) noexcept;
extern "C" std::uint8_t vela_native_v1_integer_collection_delete(HeapObject* collection,
                                                                 std::int64_t key) noexcept;
extern "C" std::uint8_t vela_native_v1_object_set_add(NativeExecution* execution,
                                                      HeapObject* collection,
                                                      HeapObject* key,
                                                      std::uint8_t* inserted) noexcept;
extern "C" std::uint8_t vela_native_v1_struct_collection_has(const NativeProgramState* program,
                                                             const HeapObject* collection,
                                                             std::uint32_t type,
                                                             const Value* fields,
                                                             std::uint32_t field_count) noexcept;
extern "C" std::uint8_t vela_native_v1_integer_struct_has(const HeapObject* collection,
                                                          std::int64_t first,
                                                          std::int64_t last,
                                                          std::uint32_t field_count) noexcept;
extern "C" std::uint8_t vela_native_v1_struct_collection_delete(const NativeProgramState* program,
                                                                HeapObject* collection,
                                                                std::uint32_t type,
                                                                const Value* fields,
                                                                std::uint32_t field_count) noexcept;
extern "C" std::uint8_t vela_native_v1_string_int_map_get(HeapObject* map,
                                                          StringObject* key,
                                                          std::int64_t* result,
                                                          Heap::MapLookup* lookup) noexcept;
extern "C" std::uint8_t vela_native_v1_string_int_map_set(NativeExecution* execution,
                                                          HeapObject* map,
                                                          StringObject* key,
                                                          std::int64_t value,
                                                          const Heap::MapLookup* lookup) noexcept;
extern "C" std::uint8_t vela_native_v1_concat(NativeExecution* execution,
                                              const NativeValue* left,
                                              const NativeValue* right,
                                              NativeValue* result);
extern "C" StringObject* vela_native_v1_grow_private_string(NativeExecution* execution,
                                                            const StringObject* prefix,
                                                            const StringObject* suffix) noexcept;
extern "C" std::uint8_t vela_native_v1_interpolate(NativeExecution* execution,
                                                   const NativeValue* arguments,
                                                   std::uint64_t count,
                                                   NativeValue* result);
extern "C" std::uint8_t vela_native_v2_compare_strings(const NativeValue* left,
                                                       const NativeValue* right) noexcept;
extern "C" std::uint8_t vela_native_v1_equal(const NativeValue* left,
                                             const NativeValue* right) noexcept;
extern "C" void vela_native_v1_print(NativeExecution* execution, const NativeValue* value);

}  // namespace vela::runtime
