#pragma once

#include <chrono>
#include <cstdint>
#include <expected>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "base/declaration.h"
#include "base/execution_status.h"
#include "runtime/heap/heap.h"
#include "runtime/isolate/external_resources.h"
#include "runtime/native/native_abi.h"
#include "runtime/native/native_call.h"
#include "runtime/native/native_image.h"
#include "runtime/native/native_instance.h"
#include "runtime/native/native_program_state.h"
#include "runtime/native/native_version.h"
#include "runtime/value/object.h"
#include "runtime/value/value.h"

namespace vela::runtime {

class Isolate;
class NativeMetadataTracer;
class NativeMaterialization;
class NativeDispatch;
struct NativeFailureObserver;
struct NativeDispatchSnapshot;

struct NativeResolvedDeclaration final {
  HeapObject* state = nullptr;
  std::uint32_t function = 0;
};

enum class NativePublicationStatus : std::uint8_t {
  Stale,
  Stopped,
  InvalidImage,
  InstantiationFailed,
  Busy,
  RequiresReload,
  NeedsCompilation,
};

struct NativePublicationError final {
  NativePublicationStatus status;
  std::string message;
  DeclarationId declaration;
  std::optional<FunctionIdentity> dependency = std::nullopt;
};

struct NativePublicationTimings final {
  std::chrono::nanoseconds instantiation{};
  std::chrono::nanoseconds validation{};
  std::chrono::nanoseconds materialization{};
  std::chrono::nanoseconds state_preparation{};
  std::chrono::nanoseconds deoptimization{};
  std::chrono::nanoseconds commit{};
  std::uint64_t materialized_objects = 0;

  NativePublicationTimings& operator+=(const NativePublicationTimings& other) noexcept {
    instantiation += other.instantiation;
    validation += other.validation;
    materialization += other.materialization;
    state_preparation += other.state_preparation;
    deoptimization += other.deoptimization;
    commit += other.commit;
    materialized_objects += other.materialized_objects;
    return *this;
  }
};

// 候选始终保根但不发布；所有分派索引在 Prepare 阶段完成，Publish 只交换所有权。
// 候选借用所属 Isolate，未发布时登记为外部资源，必须在 Reload 或销毁 Isolate 前释放。
class NativePreparedPublication final {
 public:
  ~NativePreparedPublication();
  NativePreparedPublication(NativePreparedPublication&&) noexcept;
  NativePreparedPublication& operator=(NativePreparedPublication&&) noexcept;
  NativePreparedPublication(const NativePreparedPublication&) = delete;
  NativePreparedPublication& operator=(const NativePreparedPublication&) = delete;

 private:
  friend class NativeDispatch;
  NativePreparedPublication(const NativeDispatch& owner,
                            std::uint64_t base_revision,
                            std::unique_ptr<NativeDispatchSnapshot> snapshot,
                            std::chrono::nanoseconds preparation);
  const NativeDispatch* owner_;
  std::uint64_t base_revision_;
  std::unique_ptr<NativeDispatchSnapshot> snapshot_;
  std::chrono::nanoseconds preparation_;
};

// 显式版本句柄保留其程序状态及代码；Invoke 不重新查询当前声明。
// 只能在所属线程使用和释放，Isolate 必须覆盖所有副本。
class NativeVersionEntry final {
 public:
  [[nodiscard]] static std::expected<NativeVersionEntry, ExecutionStatus> Bind(
      NativeInstance& instance,
      std::uint32_t function);
  [[nodiscard]] NativeResolvedDeclaration Resolve() const noexcept;
  [[nodiscard]] FunctionIdentity identity() const noexcept;
  [[nodiscard, clang::always_inline]] std::expected<Value, ExecutionStatus> Invoke(
      std::span<const Value> arguments,
      const NativeExecution* parent = nullptr,
      const NativeFailureObserver* failure = nullptr) const {
    const auto& bound = *storage_;
    if (bound.array_entry) {
      return bound.array_entry->Invoke(arguments, parent, failure);
    }
    return InvokeNativeEntry(bound.instance, bound.version.function(), arguments, parent, failure);
  }

 private:
  friend class NativeNamedEntry;
  friend class HostEntry;
  [[nodiscard]] NativeInstance& BoundInstance() const noexcept;
  struct Storage final {
    Storage(Value source, std::uint32_t target);
    mutable NativeInstance instance;
    NativeFunctionRoot version;
    std::optional<NativeArrayEntry> array_entry;
  };
  explicit NativeVersionEntry(std::shared_ptr<const Storage> storage);
  std::shared_ptr<const Storage> storage_;
};

// 命名入口只保存会话及声明，不保留任何历史映像。每次进入都选择当前已发布版本。
class NativeNamedEntry final {
 public:
  [[nodiscard]] std::expected<NativeResolvedDeclaration, ExecutionStatus> Resolve() const noexcept;
  [[nodiscard]] DeclarationId declaration() const noexcept;
  [[nodiscard]] std::expected<NativeVersionEntry, ExecutionStatus> Capture() const;
  [[nodiscard]] std::expected<Value, ExecutionStatus> Invoke(
      std::span<const Value> arguments) const;

 private:
  friend class NativeDispatch;
  struct Storage final {
    Storage(NativeDispatch& source, DeclarationId target);
    NativeDispatch* dispatch;
    DeclarationId declaration;
    ExternalResource resource;
  };
  explicit NativeNamedEntry(std::shared_ptr<const Storage> storage);
  std::shared_ptr<const Storage> storage_;
};

// Isolate 拥有唯一发布入口。程序状态借用它；发布快照的根不会与 GC 状态形成共享所有权环。
// 所有操作及代码退休发生在 Isolate 所属线程。这里只负责分派发布机制；结构验证由事务完成。
class NativeDispatch final {
 public:
  explicit NativeDispatch(Isolate& isolate) noexcept;
  ~NativeDispatch();
  NativeDispatch(const NativeDispatch&) = delete;
  NativeDispatch& operator=(const NativeDispatch&) = delete;
  NativeDispatch(NativeDispatch&&) = delete;
  NativeDispatch& operator=(NativeDispatch&&) = delete;
  [[nodiscard]] std::uint64_t revision() const noexcept;
  // 发布与 Close 都使弱执行缓存失效；地址在本 Isolate 的整个寿命内稳定。
  [[nodiscard]] const std::uint64_t& publication_epoch() const noexcept { return global_epoch_; }
  [[nodiscard]] bool HasExecutions() const noexcept { return executions_ != nullptr; }
  [[nodiscard]] std::uint64_t deoptimized_frames() const noexcept { return deoptimized_frames_; }
  [[nodiscard]] Isolate& isolate() const noexcept { return *isolate_; }
  // 只借用当前快照；使用者在可能分配前建立 NativeInstance 借用根。
  [[nodiscard]] HeapObject& current_state() const noexcept;
  [[nodiscard]] std::expected<HeapObject*, ExecutionStatus> BorrowCurrentState() const noexcept;
  [[nodiscard]] std::expected<NativePreparedPublication, NativePublicationError> Prepare(
      std::uint64_t base_revision,
      std::shared_ptr<const NativeImage> image);
  [[nodiscard]] std::expected<NativePublicationTimings, NativePublicationError> Publish(
      NativePreparedPublication&& candidate) noexcept;
  [[nodiscard]] std::expected<NativeNamedEntry, ExecutionStatus> FindEntry(
      std::string_view module_uri,
      std::string_view name);
  // 返回的目标只借用当前快照；调用方必须在下一个可提交边界之前保根其 state。
  [[nodiscard]] std::expected<NativeResolvedDeclaration, ExecutionStatus> Resolve(
      DeclarationId declaration) const noexcept;
  [[nodiscard]] std::expected<NativeResolvedDeclaration, ExecutionStatus> ResolveVirtual(
      const NominalType& receiver,
      DeclarationId selector) const noexcept;
  [[nodiscard]] std::expected<Value, ExecutionStatus> LoadGlobal(NativeExecution& execution,
                                                                 DeclarationId declaration,
                                                                 NativeGlobalCache& cache);
  [[nodiscard]] std::expected<void, ExecutionStatus> StoreGlobal(DeclarationId declaration,
                                                                 Value value,
                                                                 NativeGlobalCache& cache) noexcept;
  [[nodiscard]] const ClassLayout& CurrentLayout(const NominalType& type) const noexcept;
  // 只在拥有精确根的 Isolate 线程边界调用。返回稳定身份供隔离的前端编译使用。
  [[nodiscard]] std::vector<DeclarationId> RetainedDeclarations();
  [[nodiscard]] std::expected<Value, ExecutionStatus> LoadField(NativeExecution& execution,
                                                                HeapObject& object,
                                                                DeclarationId field);
  [[nodiscard]] static std::expected<NativeStructField, ExecutionStatus> BorrowStructField(
      HeapObject& object,
      DeclarationId field) noexcept;
  [[nodiscard]] std::expected<void, ExecutionStatus> StoreField(HeapObject& object,
                                                                DeclarationId field,
                                                                Value value) noexcept;
  [[nodiscard]] std::expected<Value, ExecutionStatus> LoadField(NativeExecution& execution,
                                                                HeapObject& object,
                                                                DeclarationId field,
                                                                NativeFieldCache& cache);
  [[nodiscard]] std::expected<void, ExecutionStatus> StoreField(HeapObject& object,
                                                                DeclarationId field,
                                                                Value value,
                                                                NativeFieldCache& cache) noexcept;
  void Close() noexcept;

 private:
  friend class Isolate;
  [[nodiscard]] std::expected<void, NativePublicationError> CheckPublication(
      std::uint64_t base_revision) const;
  [[nodiscard]] std::expected<void, ExecutionStatus> CheckCurrent() const noexcept;
  void TraceMetadata(NativeMetadataTracer& tracer) const;
  friend class NativeExecution;
  void RegisterExecution(NativeExecution& execution) noexcept;
  static void UnregisterExecution(NativeExecution& execution) noexcept;
  void AppendExecutionFunctions(std::vector<NativeRetainedFunction>& functions) const;
  void CollectRetainedContracts(std::vector<NativeRetainedFunction>& functions,
                                std::vector<DeclarationId>& declarations) const;
  void DeoptimizeExecutions() noexcept;
  std::expected<std::vector<std::unique_ptr<NativeMaterialization>>, ExecutionStatus>
  PrepareMaterializations();
  std::expected<std::vector<std::unique_ptr<InstanceMigration>>, NativePublicationError>
  PrepareMigrations(const NativeDispatchSnapshot& candidate);
  std::expected<Value, ExecutionStatus> LoadFieldAt(NativeExecution& execution,
                                                    HeapObject& object,
                                                    DeclarationId field,
                                                    std::uint32_t slot);
  std::expected<void, ExecutionStatus> StoreFieldAt(HeapObject& object,
                                                    std::uint32_t slot,
                                                    Value value) noexcept;
  Isolate* isolate_;
  bool closed_ = false;
  std::uint64_t global_epoch_ = 0;
  std::unique_ptr<NativeDispatchSnapshot> current_;
  NativeExecution* executions_ = nullptr;
  std::uint64_t deoptimized_frames_ = 0;
};

extern "C" std::uint8_t vela_native_v33_load_global(NativeExecution* execution,
                                                    NativeProgramState* origin,
                                                    std::uint32_t index,
                                                    NativeValue* result);
extern "C" std::uint8_t vela_native_v33_borrow_struct_field(NativeExecution* execution,
                                                            HeapObject* object,
                                                            std::uint64_t field,
                                                            NativeStructField* result);
// 缓存数组由当前函数版本持有，借用期覆盖本次调用及恢复；提交只更新缓存内容。
extern "C" NativeFieldCache* vela_native_v10_field_caches(NativeExecution* execution,
                                                          std::uint32_t function) noexcept;
extern "C" std::uint8_t vela_native_v10_store_global(NativeExecution* execution,
                                                     std::uint32_t index,
                                                     const NativeValue* value) noexcept;
extern "C" std::uint8_t vela_native_v3_load_field(NativeExecution* execution,
                                                  HeapObject* object,
                                                  std::uint64_t field,
                                                  std::uint64_t access,
                                                  NativeValue* result);
extern "C" std::uint8_t vela_native_v3_store_field(NativeExecution* execution,
                                                   HeapObject* object,
                                                   std::uint64_t field,
                                                   std::uint64_t access,
                                                   const NativeValue* value) noexcept;
extern "C" std::uint8_t vela_native_v7_store_materialized_field(NativeExecution* execution,
                                                                HeapObject* object,
                                                                std::uint64_t field,
                                                                const NativeValue* value) noexcept;

}  // namespace vela::runtime
