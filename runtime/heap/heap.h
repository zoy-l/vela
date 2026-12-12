#pragma once

#include <array>
#include <bitset>
#include <cassert>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <expected>
#include <limits>
#include <memory>
#include <optional>
#include <span>
#include <string_view>
#include <type_traits>
#include <utility>
#include <vector>

#include <absl/functional/function_ref.h>

#include <vela/types.h>
#include "base/declaration.h"
#include "base/execution_status.h"
#include "runtime/async/future.h"
#include "runtime/heap/field_storage.h"
#include "runtime/heap/gc_work_budget.h"
#include "runtime/heap/host_index.h"
#include "runtime/heap/host_memory.h"
#include "runtime/heap/instance_storage.h"
#include "runtime/heap/intrusive_link_internal.h"
#include "runtime/heap/local_handle_stack.h"
#include "runtime/isolate/external_resources.h"
#include "runtime/strings/string.h"
#include "runtime/value/host_object.h"
#include "runtime/value/object.h"
#include "runtime/value/value.h"

namespace vela::runtime {

class Heap;
enum class NativeBufferStorage : std::uint8_t { Native, Workspace };
class RootBuffer;
class Isolate;
class NativeMetadataTracer;
struct RegExpStorage;
struct RegExpMatchStorage;
struct NativeProgramState;
struct NativeFieldCache;
class InstanceMigration;
struct NativeRetainedFunction;
struct NativeStringDescription;
struct NativeImage;
struct LayoutCounts;
struct ReflectionHandle;
class ReactiveList;
struct ReactiveDependencyBlock;

// 同步原生根严格后进先出；生成帧的槽在发布前清空，宿主实参保留新根写屏障。
// 根链不持有独立外部资源。
struct NativeStackRoots final {
  const Value* values = nullptr;
  std::size_t count = 0;
  NativeStackRoots* previous = nullptr;
};

struct NativeFunctionDescription;

class RootRange final {
 public:
  explicit RootRange(
      std::optional<ExternalResourceKind> resource_kind = ExternalResourceKind::RootRange) noexcept
      : resource_kind_(resource_kind) {}
  RootRange(
      Heap& heap,
      const Value* values,
      std::size_t count,
      std::optional<ExternalResourceKind> resource_kind = ExternalResourceKind::RootRange) noexcept;
  RootRange(Heap& heap,
            std::span<const TypeConstraint> types,
            std::optional<ExternalResourceKind> resource_kind = std::nullopt) noexcept;
  ~RootRange();

  RootRange(const RootRange&) = delete;
  RootRange& operator=(const RootRange&) = delete;
  RootRange(RootRange&&) = delete;
  RootRange& operator=(RootRange&&) = delete;

  void Attach(Heap& heap, const Value* values, std::size_t count) noexcept;
  // 借用固定步长记录中的 Value；所有值必须在挂根前初始化，存储保持到 Detach。
  struct StridedValues final {
    const void* data;
    std::size_t count;
    std::size_t stride;
  };
  void AttachStridedValues(Heap& heap, const StridedValues& values) noexcept;
  // 借用准备中的字段块；必须先 Detach 再释放或替换该块。
  void Attach(Heap& heap, const InstanceStorage& fields) noexcept;
  void Detach() noexcept;

 private:
  friend class Heap;

  enum class Kind : std::uint8_t { Values, InstanceFields, Types, StridedValues };

  Heap* heap_ = nullptr;
  const void* data_ = nullptr;
  std::size_t count_ = 0;
  std::size_t stride_ = 0;
  RootRange* next_ = nullptr;
  RootRange** previous_link_ = nullptr;
  Kind kind_ = Kind::Values;
  std::optional<ExternalResourceKind> resource_kind_;
  std::uint64_t identity_ = 0;
};

enum class GcPhase : std::uint8_t {
  Idle,
  Mark,
  Sweep,
  Roots,
};

// 宿主驱动模式仍自动开始回收；宿主在所属线程的空闲任务中调用 Step 推进同一个回收周期。
enum class GcScheduling : std::uint8_t { kAutomatic, kHostDriven };

// 分代实验仍在 Isolate 所属线程执行，存活对象只改变年龄，不搬迁地址。
enum class GcStrategy : std::uint8_t { kIncremental, kGenerational };
enum class GcCollection : std::uint8_t { kFull, kScheduled };

inline constexpr std::uint8_t kGcMarkMask = 1;
inline constexpr std::uint8_t kGcOldMask = 2;
inline constexpr std::uint8_t kGcRememberedMask = 4;
inline constexpr std::uint8_t kGcYoungMarkMask = 8;
inline constexpr std::uint8_t kGcTraceQueuedMask = 16;

struct GcMarkColor final {
  std::uint8_t mask = kGcMarkMask;
  std::uint8_t mark = kGcMarkMask;
  std::uint8_t preserve =
      static_cast<std::uint8_t>(~static_cast<std::uint32_t>(kGcMarkMask | kGcRememberedMask));
  std::uint8_t old = 0;
  [[nodiscard]] bool IsMarked(const HeapObject& object) const noexcept {
    return (object.mark_bit & mask) == mark || (object.mark_bit & old) != 0;
  }
  void Apply(HeapObject& object, std::uint8_t age = 0) const noexcept {
    const auto preserved = static_cast<std::uint32_t>(object.mark_bit & preserve);
    object.mark_bit = static_cast<std::uint8_t>(preserved | mark | age);
  }
  [[nodiscard]] std::size_t MarkLeaf(HeapObject& object, std::uint8_t age) const noexcept {
    if (IsMarked(object)) {
      return 0;
    }
    Apply(object, age);
    return 1;
  }
};

// Heap 独占更新；原生写屏障借用同一状态，不维护单独的 GC 阶段镜像。
struct GcBarrierState final {
  GcPhase phase = GcPhase::Idle;
  std::uint8_t mark_bit = 1;
  GcStrategy strategy = GcStrategy::kIncremental;
  GcMarkColor color;
  [[nodiscard]] std::uint8_t survivor_age() const noexcept {
    return strategy == GcStrategy::kGenerational ? kGcOldMask : 0;
  }
};

// 自上次重置以来成功分配的总量和同时存活峰值，覆盖托管块及 Heap 核算的外部块。
struct HeapAllocationStatistics final {
  std::uint64_t bytes = 0;
  std::uint64_t count = 0;
  std::size_t peak_live_bytes = 0;
};

inline constexpr std::size_t kDefaultGcThreshold = 65536;
inline constexpr std::size_t kMaximumByteArrayLength =
    std::numeric_limits<std::uint32_t>::max() - sizeof(HeapObject);

enum class ArrayAccessError : std::uint8_t {
  NotArray,
  OutOfBounds,
  ElementTypeMismatch,
  OutOfMemory,
};

[[nodiscard]] ExecutionStatus ArrayExecutionStatus(ArrayAccessError error);

enum class StringJoinError : std::uint8_t { TypeMismatch, OutOfMemory };

[[nodiscard]] constexpr ExecutionStatus StringJoinStatus(StringJoinError error) noexcept {
  return error == StringJoinError::TypeMismatch ? ExecutionStatus::TypeError
                                                : ExecutionStatus::OutOfMemory;
}

enum class StringCase : std::uint8_t { Lower, Upper };

struct CollectionEntry final {
  Value key;
  Value value;
};

// 借用集合；调用者保根对象。结构变更使迭代失效，Next 先检查 mutation 再访问缓存视图。
class CollectionIterator final {
 public:
  CollectionIterator() noexcept = default;
  [[nodiscard]] std::expected<std::optional<CollectionEntry>, ExecutionStatus> Next() noexcept;

 private:
  friend class Heap;
  const HeapObject* object_ = nullptr;
  std::uint64_t mutation_ = 0;
  std::uint32_t next_ = 0;
  std::span<const std::byte> keys_;
  std::span<const std::byte> values_;
  std::span<const std::uint32_t> links_;
};
enum class SetOperation : std::uint8_t { Union, Intersection, Difference };

struct ByteViewRange final {
  std::uint32_t offset;
  std::uint32_t length;
};

class Heap final {
 public:
  [[nodiscard]] HeapObject* AllocateReflectionHandle(const ReflectionHandle& handle) noexcept;
  explicit Heap(std::size_t gc_threshold = kDefaultGcThreshold,
                GcScheduling scheduling = GcScheduling::kAutomatic,
                GcStrategy strategy = GcStrategy::kIncremental) noexcept;
  Heap(Isolate& isolate,
       std::size_t gc_threshold,
       GcScheduling scheduling,
       GcStrategy strategy = GcStrategy::kIncremental) noexcept;
  ~Heap();

  Heap(Heap&&) = delete;
  Heap& operator=(Heap&&) = delete;
  Heap(const Heap&) = delete;
  Heap& operator=(const Heap&) = delete;

  [[nodiscard]] HeapObject* AllocateInstance(const ClassLayout& layout,
                                             std::span<const Value> initial_fields = {}) noexcept;
  // 返回弱登记中的对象；调用者在可能分配前统一保根，并按需完成一次新根追踪。
  static void AppendInstances(const NominalType& type, std::vector<Value>& instances);
  // 调用者先完成当前根的一致追踪；仅返回实际可达闭包及 C++ 版本根的函数集合。
  void AppendRetainedNative(std::vector<NativeRetainedFunction>& functions,
                            std::vector<DeclarationId>& declarations) const;
  void AccumulateNativeLayouts(LayoutCounts& counts) const noexcept;
  [[nodiscard]] std::expected<std::unique_ptr<InstanceMigration>, ExecutionStatus>
  PrepareInstanceMigration(HeapObject& object, const ClassLayout& layout) noexcept;
  [[nodiscard]] HeapObject* AllocateNativeProgram(
      std::unique_ptr<NativeProgramState> state) noexcept;
  [[nodiscard]] std::expected<HeapObject*, HostObjectError> WrapHostObject(
      const ClassLayout& layout,
      std::size_t native_size,
      HostObjectStorage storage) noexcept;
  [[nodiscard]] std::expected<HostConstruction, HostObjectError> PrepareHostConstruction(
      const ClassLayout& layout,
      std::size_t size,
      std::size_t alignment,
      HostObjectStorage::Destructor destroy) noexcept;
  [[nodiscard]] std::expected<HeapObject*, HostObjectError> PublishHostConstruction(
      HostConstruction construction) noexcept;
  [[nodiscard]] HeapObject* FindHostObject(const NominalType& type, const void* pointer) noexcept;
  [[nodiscard]] std::expected<void, ExecutionStatus> SetHostMemory(HeapObject& object,
                                                                   std::size_t bytes) noexcept;
  [[nodiscard]] static NativeProgramState& NativeProgram(HeapObject& object) noexcept;
  void SetNativeProgramSlot(HeapObject& object, std::size_t index, Value value) noexcept;
  void SetNativeEnvironment(HeapObject& callable,
                            HeapObject& state,
                            std::uint32_t function) noexcept;
  [[nodiscard]] static HeapObject* NativeEnvironment(const HeapObject& callable) noexcept {
    if (callable.kind != ObjectKind::Instance || callable.layout->callable() == nullptr) {
      return nullptr;
    }
    return static_cast<HeapObject*>(callable.native_payload());
  }
  [[nodiscard]] static const NativeFunctionDescription* CallableFunction(
      const HeapObject& callable) noexcept;
  [[nodiscard]] static std::uint32_t NativeFunctionIndex(const HeapObject& callable) noexcept {
    return callable.length;
  }
  [[nodiscard]] HeapObject* AllocateFuture(Future future) noexcept;
  // 没有 value 表示等待原生激活发布整数结果。尾部存储由该激活持根并析构。
  [[nodiscard]] HeapObject* AllocateIntegerFuture(std::optional<std::int64_t> value,
                                                  const TypeSignature* signature = nullptr,
                                                  std::size_t tail_bytes = 0) noexcept;
  [[nodiscard]] static Future* GetFuture(HeapObject& object) noexcept {
    if (object.kind != ObjectKind::Future) {
      return nullptr;
    }
    return IsCompleterView(object) ? StorageAfter<Future>(CompleterViewOwner(object))
                                   : StorageAfter<Future>(object);
  }
  // 初始化器在 GC 发布之前构造单次 await 的尾部帧及其保存值。
  template <class Initialize>
  [[nodiscard]] HeapObject* AllocateManagedFutureFrame(FutureScheduler& scheduler,
                                                       const TypeSignature& signature,
                                                       std::size_t tail_bytes,
                                                       const Initialize& initialize) noexcept;
  void ReleaseFutureFrame(HeapObject& output) noexcept;
  [[nodiscard]] HeapObject* AllocateCompleter(const TypeSignature* signature) noexcept;
  // 调用方在分配期间保活 producer；新视图拥有到 producer 的托管边。
  [[nodiscard]] HeapObject* AllocateCompleterView(HeapObject& producer) noexcept;
  [[nodiscard]] static Future* GetCompleter(HeapObject& object) noexcept {
    return object.kind == ObjectKind::Completer ? StorageAfter<Future>(object) : nullptr;
  }
  [[nodiscard]] HeapObject* AllocateTimer(Timer timer) noexcept;
  [[nodiscard]] static Timer* GetTimer(HeapObject& object) noexcept;
  [[nodiscard]] HeapObject* AllocateCancellationToken() noexcept;
  [[nodiscard]] HeapObject* AllocateCancellationToken(CancellationToken token) noexcept;
  [[nodiscard]] static CancellationToken* GetCancellationToken(HeapObject& object) noexcept;
  // 异构全局槽属于 GC 对象，不作为脚本数组或 dynamic 类型暴露。
  [[nodiscard]] HeapObject* AllocateValueSlots(std::size_t count) noexcept;
  [[nodiscard]] NativeStackRoots** native_stack_roots_head() noexcept {
    return &native_stack_roots_;
  }
  [[nodiscard]] static std::span<Value> ValueSlots(HeapObject& object) noexcept;
  [[nodiscard]] LocalHandleStack& local_handles() noexcept { return local_handles_; }
  void SetValueSlot(HeapObject& object, std::size_t index, Value value) noexcept;
  // 非空引用数组的初始空槽只供构建使用；交给脚本或宿主前必须完成所有元素初始化。
  [[nodiscard]] HeapObject* AllocateArray(const ArrayLayout& layout, std::size_t length) noexcept;
  [[nodiscard]] HeapObject* AllocateReservedArray(const ArrayLayout& layout,
                                                  std::size_t capacity) noexcept;
  [[nodiscard]] HeapObject* AllocateMapResultArray(const ArrayLayout& layout,
                                                   std::size_t length) noexcept;
  [[nodiscard]] HeapObject* AllocateReactiveList(const ArrayLayout& layout,
                                                 std::size_t length) noexcept;
  [[nodiscard]] ReactiveDependencyBlock* AllocateReactiveDependencyBlock(
      std::uint32_t capacity) noexcept;
  // 仅用于尚未发布的列表字面量填充，不授予任何脚本可调用的修改入口。
  [[nodiscard]] std::expected<void, ArrayAccessError>
  InitializeReactiveListElement(HeapObject& list, std::uint32_t index, Value value) noexcept;
  [[nodiscard]] HeapObject* AllocateByteArray(std::size_t length) noexcept;
  [[nodiscard]] HeapObject* CopyByteArray(std::span<const std::uint8_t> bytes) noexcept;
  // 调用方已验证每个元素属于字节范围，输入的所有者须跨分配保持存活。
  [[nodiscard]] HeapObject* CopyByteArray(std::span<const std::int64_t> bytes) noexcept;
  // 原生块参与堆压力核算；调用者负责配对释放，分配期间须保根所有借用对象。
  [[nodiscard]] void* AllocateNative(std::size_t size) noexcept;
  void FreeNative(void* pointer) noexcept;
  [[nodiscard]] HeapObject* AllocateRegExp(const RegExpStorage& storage) noexcept;
  // 引用在发布前初始化；调用者随后填充不含引用的 captures，完成前不得暴露给消费者。
  [[nodiscard]] HeapObject* AllocateRegExpMatch(const RegExpMatchStorage& storage,
                                                std::uint32_t start,
                                                std::uint32_t end) noexcept;
  // allMatches 的输出布局固定为 RegExpMatch[]；扩容期间保留待写入的匹配。
  [[nodiscard]] std::expected<void, ArrayAccessError> PushRegExpMatch(HeapObject& array,
                                                                      HeapObject& match) noexcept;
  [[nodiscard]] static RegExpStorage& RegExpOf(HeapObject& object) noexcept;
  [[nodiscard]] static RegExpMatchStorage& RegExpMatchOf(HeapObject& object) noexcept;
  [[nodiscard]] static std::uint32_t RegExpMatchStart(const HeapObject& object) noexcept;
  [[nodiscard]] static std::uint32_t RegExpMatchEnd(const HeapObject& object) noexcept;
  [[nodiscard]] static bool IsRegExp(const HeapObject& object) noexcept;
  [[nodiscard]] static bool IsRegExpMatch(const HeapObject& object) noexcept;
  // 调用者保证范围合法；构造过程保根 owner，发布后由视图追踪其强引用。
  [[nodiscard]] HeapObject* AllocateByteData(HeapObject& owner, ByteViewRange range) noexcept;
  void ReleasePrivateByteStorage(HeapObject& view) noexcept;
  [[nodiscard]] static bool IsByteArray(const HeapObject& object) noexcept;
  [[nodiscard]] static bool IsByteData(const HeapObject& object) noexcept;
  // 借用对象的固定原始存储；调用者先验证对象种类并在借用期间保根。
  [[nodiscard]] static std::span<std::uint8_t> ByteArrayBytes(HeapObject& object) noexcept;
  [[nodiscard]] static std::span<std::uint8_t> ByteDataBytes(HeapObject& object) noexcept;
  [[nodiscard]] HeapObject* AllocateCollection(const CollectionLayout& layout,
                                               std::uint32_t capacity = 0) noexcept;
  // 输入在整个运算期间须保根；结果独立分配并保持插入顺序。
  [[nodiscard]] std::expected<HeapObject*, ExecutionStatus>
  CombineSets(const HeapObject& left, const HeapObject& right, SetOperation operation) noexcept;
  // 扩容可能触发 GC；原生调用者须在调用期间保根 object、key 和 value。
  [[nodiscard]] std::expected<Insertion, ExecutionStatus>
  InsertCollection(HeapObject& object, Value key, Value value = Value::Null()) noexcept;
  // Typed IR 已验证 Set 及其键；目标和引用键在扩容期间须保根。
  [[nodiscard]] std::expected<Insertion, ExecutionStatus> InsertSetKey(HeapObject& object,
                                                                       Value key) noexcept;
  [[nodiscard]] std::expected<Insertion, ExecutionStatus> InsertSetKey(HeapObject& object,
                                                                       std::int64_t key) noexcept;
  [[nodiscard]] std::expected<Insertion, ExecutionStatus> InsertSetKey(HeapObject& object,
                                                                       StringObject* key) noexcept;
  [[nodiscard]] std::expected<Insertion, ExecutionStatus> InsertSetKey(HeapObject& object,
                                                                       HeapObject* key) noexcept;
  // Typed IR 已保证对象是 Map 且键和值符合其固定布局。写入仍可能因扩容失败，
  // object、key 和 value 的保根要求与 InsertCollection 相同；动态输入使用受查接口。
  [[nodiscard]] std::expected<void, ExecutionStatus> StoreMapValue(HeapObject& object,
                                                                   Value key,
                                                                   Value value) noexcept;
  [[nodiscard]] std::expected<void, ExecutionStatus> StoreMapValue(HeapObject& object,
                                                                   double key,
                                                                   Value value) noexcept;
  [[nodiscard]] static Value LoadMapValue(HeapObject& object, Value key) noexcept;
  // 标量键仍按实际 Map 布局查找；StringObject* 只接收非空字符串。
  [[nodiscard]] static Value LoadMapValue(HeapObject& object, std::int64_t key) noexcept;
  [[nodiscard]] static Value LoadMapValue(HeapObject& object, double key) noexcept;
  [[nodiscard]] static Value LoadMapValue(HeapObject& object, StringObject* key) noexcept;
  // 扁平字段按给定结构体布局借用；查询期间不分配或保留字段地址。
  [[nodiscard]] static Value LoadMapValue(HeapObject& object,
                                          const ClassLayout& type,
                                          std::span<const Value> fields) noexcept;
  // Typed IR 保证集合及键符合固定布局；查询不分配，也不改变插入顺序或迭代状态。
  // 标量重载保留实际集合表示；StringObject* 键须非空，可空键使用 Value。
  [[nodiscard]] static bool HasTypedCollectionKey(const HeapObject& object, Value key) noexcept;
  [[nodiscard]] static bool HasTypedCollectionKey(const HeapObject& object,
                                                  std::int64_t key) noexcept;
  [[nodiscard]] static bool HasTypedCollectionKey(const HeapObject& object,
                                                  StringObject* key) noexcept;
  [[nodiscard]] static bool HasTypedCollectionKey(const HeapObject& object,
                                                  HeapObject* key) noexcept;
  // 普通引用类使用对象身份。调用方的静态类型排除了结构体、枚举及反射身份键。
  [[nodiscard]] static bool HasIdentityCollectionKey(const HeapObject& object,
                                                     HeapObject* key) noexcept;
  [[nodiscard]] static bool HasTypedCollectionKey(const HeapObject& object,
                                                  const ClassLayout& type,
                                                  std::span<const Value> fields) noexcept;
  // Typed IR 已验证名义键类型，展开后只有一或两个非空整数字段。
  [[nodiscard]] static bool HasIntegerStructKey(const HeapObject& object,
                                                std::int64_t first,
                                                std::int64_t last,
                                                std::uint32_t field_count) noexcept;
  struct MapLookup final {
    std::size_t hash;
    std::uint32_t bucket;
    std::uint32_t entry;
    std::int64_t* integer_value;
  };
  // 位置只在编译器证明 map / key 未改变、期间不分配或调用用户代码的片段内借用。
  // AOT 字符串键路径已验证非空 string 键；值仍按 Map 的真实可空布局读取。
  [[nodiscard]] static Value ResolveStringMapValue(HeapObject& object,
                                                   StringObject* key,
                                                   MapLookup& lookup) noexcept;
  [[nodiscard]] std::expected<void, ExecutionStatus> StoreMapValue(HeapObject& object,
                                                                   Value key,
                                                                   Value value,
                                                                   MapLookup lookup) noexcept;
  [[nodiscard]] static std::expected<bool, ExecutionStatus> HasCollectionKey(
      const HeapObject& object,
      Value key) noexcept;
  [[nodiscard]] static std::expected<Value, ExecutionStatus> GetCollectionValue(
      const HeapObject& object,
      Value key) noexcept;
  [[nodiscard]] static std::expected<std::optional<Value>, ExecutionStatus> FindCollectionValue(
      const HeapObject& object,
      Value key) noexcept;
  [[nodiscard]] static std::expected<Removal, ExecutionStatus> RemoveCollection(HeapObject& object,
                                                                                Value key) noexcept;
  [[nodiscard]] static Removal RemoveCollection(HeapObject& object, std::int64_t key) noexcept;
  [[nodiscard]] static Removal RemoveCollection(HeapObject& object, HeapObject* key) noexcept;
  [[nodiscard]] static Removal RemoveCollection(HeapObject& object,
                                                const ClassLayout& type,
                                                std::span<const Value> fields) noexcept;
  [[nodiscard]] static std::expected<void, ExecutionStatus> ClearCollection(
      HeapObject& object) noexcept;
  [[nodiscard]] static std::expected<std::uint32_t, ExecutionStatus> CollectionLength(
      const HeapObject& object) noexcept;
  [[nodiscard]] static std::expected<CollectionIterator, ExecutionStatus> IterateCollection(
      const HeapObject& object) noexcept;
  [[nodiscard]] std::expected<void, ExecutionStatus> CopyCollection(
      const HeapObject& object,
      HeapObject& array,
      CollectionProjection projection) noexcept;
  // 输入必须是合法 UTF-8；堆字符串须由调用者保根，分配可触发 GC。
  [[nodiscard]] StringObject* AllocateString(std::string_view text) noexcept;
  // 调用者保根输入，fill 同步写满结果字节且不能触发 GC。
  [[nodiscard]] StringObject* AllocateString(
      std::size_t bytes,
      std::size_t code_points,
      absl::FunctionRef<void(std::span<char>)> fill) noexcept;
  // 内部操作已计算合法 UTF-8 的码点数；复用该事实，避免对同一结果重复扫描。
  [[nodiscard]] StringObject* AllocateString(std::string_view text,
                                             std::size_t code_points) noexcept;
  // bytes 属于不可变映像；动态映像由共享 owner 保活，静态映像传空所有者。
  [[nodiscard]] StringObject* AllocateNativeString(
      const NativeStringDescription& description,
      const std::shared_ptr<const NativeImage>& owner) noexcept;
  // 两个输入在可能触发 GC 的分配期间须保根。
  [[nodiscard]] StringObject* ConcatenateStrings(const StringObject& first,
                                                 const StringObject& second) noexcept;
  // 前缀为空或现有容量不足时分配新结果。两个输入在 GC 中须保根。
  [[nodiscard]] StringObject* GrowPrivateString(const StringObject& prefix,
                                                const StringObject& suffix) noexcept;
  // source 与 inserted 须保根；start/end 已验证为 source 的有序 UTF-8 字节边界。
  [[nodiscard]] StringObject* ReplaceStringBytes(const StringObject& source,
                                                 std::size_t start,
                                                 std::size_t end,
                                                 const StringObject& inserted) noexcept;
  // 输入为 int/double/bool；格式化器产生 ASCII，直接使用其字节数作为字符数。
  [[nodiscard]] StringObject* AllocateScalarString(Value value) noexcept;
  [[nodiscard]] StringObject* ConvertStringCase(StringObject& source,
                                                StringCase conversion) noexcept;
  // layout 必须是 int[]，分配期间由调用者保活输入字符串和布局。
  [[nodiscard]] HeapObject* AllocateCodePoints(const ArrayLayout& layout,
                                               const StringObject& string) noexcept;
  // 输入和布局须保根，布局为 string[]；分配失败不会发布部分数组。
  [[nodiscard]] HeapObject* AllocateGraphemes(const ArrayLayout& layout,
                                              const StringObject& string);
  // parts 不含空指针；所有输入及 separator 的堆存储须保根，最终结果只分配一次。
  [[nodiscard]] StringObject* JoinStrings(std::span<StringObject* const> parts,
                                          std::string_view separator = {}) noexcept;
  // 输入须保根；只格式化 string/int/double/bool/null，不分配中间 GC 字符串。
  [[nodiscard]] std::expected<StringObject*, StringJoinError> JoinValues(
      std::span<const Value> parts) noexcept;
  [[nodiscard]] std::expected<StringObject*, StringJoinError> JoinArray(
      const HeapObject& array,
      std::string_view separator) noexcept;
  // 返回视图借用连续存储；数组须可达，且视图不得跨越该数组的扩容或结构变更。
  [[nodiscard]] static std::expected<std::span<StringObject* const>, ArrayAccessError>
  StringElements(const HeapObject& array) noexcept;
  [[nodiscard]] static std::expected<std::span<std::int64_t>, ArrayAccessError> IntegerElements(
      HeapObject& array) noexcept;
  [[nodiscard]] static std::expected<std::uint32_t, ArrayAccessError> ArrayLength(
      const HeapObject& array) noexcept {
    if (array.kind != ObjectKind::Array) {
      return std::unexpected(ArrayAccessError::NotArray);
    }
    return array.length;
  }
  [[nodiscard]] static std::expected<std::uint32_t, ArrayAccessError> FilterIntegerRange(
      const HeapObject& source,
      std::size_t start,
      HeapObject& output,
      std::int64_t limit) noexcept;
  [[nodiscard]] static std::expected<std::uint32_t, ArrayAccessError> ArrayCapacity(
      const HeapObject& array) noexcept;
  [[nodiscard]] static std::expected<std::uint64_t, ArrayAccessError> ArrayMutation(
      const HeapObject& array) noexcept;
  [[nodiscard]] std::expected<void, ArrayAccessError> ReserveArray(HeapObject& array,
                                                                   std::size_t capacity) noexcept;
  [[nodiscard]] std::expected<std::uint32_t, ArrayAccessError> PushArray(HeapObject& array,
                                                                         Value value) noexcept;
  // 仅供封闭 AOT 的独占标量记录数组；对象完整构造后一次性复制并发布逻辑长度。
  [[nodiscard]] std::expected<std::uint32_t, ArrayAccessError> PushRecordArray(
      HeapObject& array,
      HeapObject& value) noexcept;
  [[nodiscard]] std::expected<Value, ArrayAccessError> PopArray(HeapObject& array) noexcept;
  // items 是独立的同类型数组；先完成全部分配，再一次性移动后缀并发布新长度。
  [[nodiscard]] std::expected<void, ArrayAccessError> ReplaceArrayRange(HeapObject& array,
                                                                        std::uint32_t start,
                                                                        std::uint32_t count,
                                                                        HeapObject& items) noexcept;
  // 已夹取边界的 int[]，插入值由原生调用帧独立持有。
  [[nodiscard]] std::expected<void, ArrayAccessError> ReplaceIntegerRange(
      HeapObject& array,
      std::uint32_t start,
      std::uint32_t count,
      std::span<const std::int64_t> items) noexcept;
  [[nodiscard]] std::expected<Value, ArrayAccessError> ShiftArray(HeapObject& array) noexcept;
  [[nodiscard]] static std::expected<void, ArrayAccessError> ClearArray(HeapObject& array) noexcept;
  // 原生帧已撤销所有根；array 不逃逸，且发布后没有成功分配、引用写入或宿主观察。
  void ReleaseFrameArray(HeapObject& array) noexcept;
  void ReleasePrivateArrayResult(HeapObject& array) noexcept;
  [[nodiscard]] std::expected<HeapObject*, ArrayAccessError> SliceArray(HeapObject& array,
                                                                        std::uint32_t start,
                                                                        std::uint32_t end) noexcept;
  [[nodiscard]] std::expected<void, ArrayAccessError> FillArray(HeapObject& array,
                                                                Value value,
                                                                std::uint32_t start,
                                                                std::uint32_t end) noexcept;
  [[nodiscard]] std::expected<void, ArrayAccessError> ReverseArray(HeapObject& array) noexcept;
  [[nodiscard]] HeapObject* AllocateMutableString() noexcept;
  [[nodiscard]] HeapObject* AllocateException(HeapObject& payload, ExecutionStatus status) noexcept;
  // builder 来自本 Heap 的 AllocateMutableString；builder 与 text 须保根，text 为合法 UTF-8。
  [[nodiscard]] std::expected<void, ExecutionStatus> AppendString(HeapObject& builder,
                                                                  std::string_view text) noexcept;
  // 追加未初始化字节，调用者须立即填充；视图不得跨越 builder 的下一次追加或扩容。
  [[nodiscard]] std::expected<std::span<char>, ExecutionStatus> AppendStringStorage(
      HeapObject& builder,
      std::size_t count) noexcept;
  // builder 必须来自本 Heap 的 AllocateMutableString，且调用期间保根。
  [[nodiscard]] StringObject* BuildString(const HeapObject& builder) noexcept;
  [[nodiscard]] static bool IsMutableString(const HeapObject& object) noexcept;

  [[nodiscard]] static std::optional<Value> GetField(const HeapObject& object,
                                                     std::uint32_t index) noexcept;
  // 调用者的布局契约保证字段存在；返回值借用对象所属的堆。
  [[nodiscard]] static Value LoadField(const HeapObject& object, std::uint32_t index) noexcept {
    return FieldStorage::Load(ObjectFieldStorage(object), object.layout->field_count(), index);
  }
  // struct 使用逻辑字段编号，class 使用成员解析后的首物理槽。
  // 内嵌值的读取返回独立副本，分配失败可恢复；普通字段直接返回其值。
  [[nodiscard]] std::expected<Value, ExecutionStatus> ReadValueField(HeapObject& object,
                                                                     std::uint32_t index) noexcept;
  // 调用方已验证字段编号和字段类型；写入展开叶子并执行引用写屏障。
  void WriteValueField(HeapObject& object, std::uint32_t index, Value value) noexcept;
  [[nodiscard]] static const ClassLayout* ClassOf(const HeapObject& object) noexcept {
    return object.kind == ObjectKind::Instance || object.kind == ObjectKind::Host ? object.layout
                                                                                  : nullptr;
  }
  [[nodiscard]] static HeapObject* FindNominalObject(Value value, NominalKind kind) noexcept {
    auto* object = value.AsObjectOrNull();
    const auto* layout = object == nullptr ? nullptr : ClassOf(*object);
    return layout != nullptr && layout->nominal_type().kind_ == kind ? object : nullptr;
  }
  [[nodiscard]] static ObjectKind KindOf(const HeapObject& object) noexcept { return object.kind; }
  [[nodiscard]] static TypeConstraint TypeOf(Value value) noexcept;
  [[nodiscard]] static const ArrayLayout* ArrayTypeOf(const HeapObject& object) noexcept {
    return object.kind == ObjectKind::Array ? object.array_layout() : nullptr;
  }
  [[nodiscard]] static const CollectionLayout* CollectionTypeOf(const HeapObject& object) noexcept {
    return object.kind == ObjectKind::Collection ? object.collection_layout() : nullptr;
  }
  [[nodiscard]] static bool IsValueOfType(Value value, const TypeConstraint& type) noexcept;
  [[nodiscard]] static bool IsThrowable(Value value) noexcept;
  // Future/Completer 的类型身份由生产者绑定；签名由 Isolate 持有，禁止重标已有身份。
  [[nodiscard]] static std::expected<void, ExecutionStatus> BindRuntimeType(
      HeapObject& object,
      const TypeConstraint& type) noexcept;
  [[nodiscard]] std::expected<void, ExecutionStatus> SetField(HeapObject& object,
                                                              std::uint32_t index,
                                                              Value value) noexcept;
  // 与 LoadField 共用已验证的布局契约；仍发布初始化状态和增量 GC 写屏障。
  void StoreField(HeapObject& object, std::uint32_t index, Value value) noexcept {
    const auto& layout = *object.layout;
    FieldStorage::Store(ObjectFieldStorage(object), layout.field_count(), index, value);
    if (layout.storage() == ClassStorage::Reloadable) {
      InstanceFields(object).SetFieldState(index, FieldState::Ready);
    }
    if (value.IsReference()) {
      WriteBarrier(object, value);
    }
  }
  // 原生代码已完成类型化存储；引用写入仍须经过同一个增量 GC 屏障。
  void WriteBarrier(HeapObject& source, Value value) noexcept {
    const auto actions = PlanWriteBarrier(source);
    if (!actions.remember && !actions.trace) {
      return;
    }
    auto* string = value.IsString() ? value.AsString() : nullptr;
    auto* target = string != nullptr ? &string->header_ : value.AsObjectOrNull();
    if (target == nullptr) {
      return;
    }
    if (actions.remember && (target->mark_bit & kGcOldMask) == 0) {
      Remember(source);
    }
    if (actions.trace) {
      // 已标记对象不产生新的灰节点；游标等重复引用无须进入标记慢路径。
      if (IsMarkedForCurrentCollection(*target)) {
        return;
      }
      WriteBarrierSlow(value);
    }
  }
  // 所属线程发布的根没有 source 颜色；新灰节点会暂停清扫并恢复增量标记。
  void WriteRootBarrier(std::span<const Value> values) noexcept;
  void WriteRootBarrier(const Future& future) noexcept;
  [[nodiscard]] std::expected<Value, ArrayAccessError> GetElement(HeapObject& array,
                                                                  std::uint32_t index) noexcept;
  [[nodiscard]] std::expected<void, ArrayAccessError> SetElement(HeapObject& array,
                                                                 std::uint32_t index,
                                                                 Value value) noexcept;

  void StartCollection(GcCollection collection = GcCollection::kFull) noexcept;
  void Step(std::size_t work_budget) noexcept;
  void FinishCollection() noexcept;
  void Collect() noexcept;

  [[nodiscard]] GcPhase phase() const noexcept { return barrier_state_.phase; }
  [[nodiscard]] bool IsCollecting() const noexcept { return phase() != GcPhase::Idle; }
  // 使用当前 full/minor 颜色判断标记；调用者保证对象尚未释放。
  [[nodiscard]] bool IsMarkedForCurrentCollection(const HeapObject& object) const noexcept {
    return barrier_state_.color.IsMarked(object);
  }
  [[nodiscard]] std::size_t minor_collections() const noexcept { return minor_collections_; }
  [[nodiscard]] std::size_t full_collections() const noexcept { return full_collections_; }
  [[nodiscard]] std::size_t remembered_objects() const noexcept { return remembered_.size(); }
  [[nodiscard]] const GcBarrierState& barrier_state() const noexcept { return barrier_state_; }
  [[nodiscard]] std::size_t object_count() const noexcept { return object_count_; }
  [[nodiscard]] std::size_t allocated_bytes() const noexcept { return allocated_bytes_; }
  [[nodiscard]] std::size_t committed_bytes() const noexcept { return committed_bytes_; }
  [[nodiscard]] HeapAllocationStatistics allocation_statistics() const noexcept {
    return allocation_statistics_;
  }
  void ResetAllocationStatistics() noexcept {
    allocation_statistics_ = {.peak_live_bytes = allocated_bytes_};
  }
  // 外部字段块载荷，包含已准备的迁移块，不含分配器头部。
  [[nodiscard]] std::size_t instance_field_bytes() const noexcept { return instance_field_bytes_; }
  [[nodiscard]] std::size_t instance_type_count() const noexcept { return instance_type_count_; }
  // 限制 Heap 核算的托管及外部块活跃字节；降低限额不改变已分配状态，后续申请显式失败。
  void SetAllocationLimit(std::size_t bytes) noexcept { allocation_limit_ = bytes; }
  // 限制自上次统计重置以来的成功分配次数，覆盖外部暂存块，用于逐分配点验证失败清理。
  void SetAllocationCountLimit(std::uint64_t count) noexcept { allocation_count_limit_ = count; }
  void AppendExternalRoots(std::vector<ExternalResourceInfo>& result) const;

 private:
  friend class ReactiveList;
  friend class ReactiveListJournal;
  friend class Isolate;
  friend class HostIndex;
  friend class HostMemory;
  friend class HostConstruction;
  template <class T, std::size_t InlineCapacity, NativeBufferStorage Storage>
  friend class NativeBuffer;
  [[nodiscard]] std::expected<void, ExecutionStatus> ReserveHostMemory(std::size_t bytes) noexcept;
  void ReleaseHostMemory(std::size_t bytes) noexcept;
  [[nodiscard]] std::byte* AllocateWorkspace(std::size_t bytes) noexcept;
  void ReleaseWorkspace(std::span<std::byte> storage) noexcept;
  void RecordExternalAllocation(std::size_t bytes) noexcept;
  void ReleaseHostObject(HeapObject& object) noexcept;
  void BeginNativeMetadataScan(NativeMetadataTracer& tracer) noexcept;
  void TraceNativeMetadataStep();
  void TraceNativeTypeRoots(std::size_t& remaining);
  [[nodiscard]] bool IsTracingNativeMetadata() const noexcept {
    return native_metadata_cursor_ != nullptr || native_metadata_old_chain_ != nullptr ||
           native_metadata_root_cursor_ != nullptr;
  }
  void EndNativeMetadataScan() noexcept;
  void TraceObjectMetadata(HeapObject& object);
  Isolate* isolate_ = nullptr;
  void MarkByteData(HeapObject& object) noexcept;
  void MarkNativeProgram(HeapObject& object) noexcept;
  void ReleaseNativeProgram(HeapObject& object) noexcept;
  void ReleaseRetiredNativeProgramStep() noexcept;
  void MarkRegExp(HeapObject& object) noexcept;
  static void ReleaseRegExp(HeapObject& object) noexcept;
  friend class RootRange;
  friend class RootBuffer;
  friend class FutureScheduler;
  friend class ReactiveGraph;
  friend class LocalHandleStack;
  friend class NativeMaterialization;
  friend class Future;
  friend class InstanceMigration;
  friend class NativeDispatch;
  friend struct NativeProgramState;
  [[nodiscard]] static InstanceStorage& InstanceFields(HeapObject& object) noexcept;
  [[nodiscard]] static std::expected<const ArrayLayout*, ArrayAccessError> ElementLayout(
      const HeapObject& array,
      std::uint32_t index) noexcept;
  [[nodiscard]] static std::expected<const ArrayLayout*, ArrayAccessError> ValueLayout(
      const HeapObject& array,
      Value value) noexcept;

  // 在相邻二次幂之间加入中点，避免常见的节点和原生包装为少数字节多占一倍槽位。
  static constexpr auto kSizeClasses = std::to_array<std::size_t>(
      {64, 96, 128, 192, 256, 384, 512, 768, 1024, 1536, 2048, 3072, 4096});
  static_assert(sizeof(HeapObject) <= kSizeClasses.front());
  void RegisterRoot(RootRange& root) noexcept;
  static void UnregisterRoot(RootRange& root) noexcept;
  void MarkRoots() noexcept;
  void BeginRootBufferScan() noexcept;
  void TraceRootBufferStep() noexcept;
  void MarkRootValues(std::span<const Value> values) noexcept;
  void AppendRootResources(std::vector<ExternalResourceInfo>& result) const;
  void VisitRootTypes(absl::FunctionRef<void(TypeConstraint)> visit) const;
  void VisitManagedObjects(absl::FunctionRef<void(HeapObject*)> visit) const;
  void MarkRoot(const RootRange& root) noexcept;
  void MarkNativeTypeRoots(std::span<const TypeConstraint> types) noexcept;
  void MarkValue(Value value) noexcept {
    if (value.IsObject()) {
      MarkReference(value.AsObject());
    } else if (value.IsString()) {
      MarkReference(value.AsString());
    }
  }
  void MarkReference(HeapObject* object) noexcept {
    if (object != nullptr) {
      MarkObject(*object);
    }
  }
  void MarkReference(StringObject* string) noexcept {
    if (string != nullptr) {
      unmarked_objects_ -=
          barrier_state_.color.MarkLeaf(string->header_, barrier_state_.survivor_age());
    }
  }
  template <class T>
  void MarkDistinctReference(T* value, T*& previous) noexcept {
    if (value != previous) {
      MarkReference(value);
      previous = value;
    }
  }
  template <class Element, class Read>
  void MarkReferenceSequence(std::size_t count, Read read) noexcept {
    // 数组和按槽索引的集合项使用同一套引用去重规则。
    if constexpr (std::is_pointer_v<Element>) {
      Element previous = nullptr;
      for (std::size_t index = 0; index < count; ++index) {
        MarkDistinctReference(read(index), previous);
      }
    } else {
      for (std::size_t index = 0; index < count; ++index) {
        MarkValue(read(index));
      }
    }
  }
  struct ReferenceTrace final {
    HeapObject* object = nullptr;
    StringObject* string = nullptr;
  };
  [[clang::always_inline]] void MarkDistinctValue(Value value, ReferenceTrace& previous) noexcept {
    if (value.IsObject()) {
      MarkDistinctReference(value.AsObject(), previous.object);
    } else if (value.IsString()) {
      MarkDistinctReference(value.AsString(), previous.string);
    }
  }
  void MarkObject(HeapObject& object) noexcept {
    if (!IsMarkedForCurrentCollection(object)) {
      MarkWhiteObject(object);
    }
  }
  void ColorWhiteObject(HeapObject& object) noexcept;
  void MarkWhiteObject(HeapObject& object) noexcept;
  [[nodiscard]] static bool IsInlineScalarInstance(const ClassLayout& layout) noexcept {
    return layout.storage_ == ClassStorage::Inline && layout.reference_fields_.empty() &&
           !layout.callable_;
  }
  [[nodiscard]] HeapObject* PopGrayObject() noexcept;
  void AdvanceSweepAfterRelease(HeapObject* next, std::size_t count) noexcept;
  void SkipMarkedSweepTail() noexcept;
  static constexpr std::size_t kRememberedSourcesPerStep = 16;
  void Remember(HeapObject& object) noexcept;
  struct WriteBarrierActions final {
    bool remember;
    bool trace;
  };
  [[nodiscard]] WriteBarrierActions PlanWriteBarrier(const HeapObject& source) const noexcept {
    return {
        .remember = barrier_state_.strategy == GcStrategy::kGenerational &&
                    (source.mark_bit & kGcOldMask) != 0,
        .trace = IsCollecting() && IsMarkedForCurrentCollection(source),
    };
  }
  void PrepareGenerationalCollection(GcCollection collection) noexcept;
  void CompactRememberedStep(std::size_t& work_budget) noexcept;
  void PromoteSurvivors() noexcept;
  void PromoteObject(HeapObject& object) noexcept;
  [[nodiscard]] static bool NeedsMinorRescan(const HeapObject& object) noexcept;
  void TraceMarkedObject(HeapObject& object) noexcept;
  void TraceFutureFrame(const ManagedFutureAwait& frame) noexcept;
  void ProcessGrayObject(HeapObject& object) noexcept;
  void TraceGrayStep() noexcept;
  std::size_t TraceGrayInstances() noexcept;
  void TraceObjectStep() noexcept;
  void QueueObjectTrace(HeapObject& object) noexcept;
  void TraceInstanceStep() noexcept;
  HeapObject* MarkInstanceReferences(const HeapObject& object,
                                     std::uint32_t field_count,
                                     std::span<const std::uint32_t> references,
                                     const ClassLayout* chain_layout) noexcept;
  void MarkInstanceEnvironment(const HeapObject& object) noexcept;
  void TraceValueSlotsStep() noexcept;
  void StepMark(std::size_t& work_budget) noexcept;
  void StepSweep(std::size_t& work_budget, std::chrono::steady_clock::time_point deadline) noexcept;
  void StepSweepCleanup(std::size_t& work_budget) noexcept;
  void SweepHostObjects(HeapObject& first,
                        std::size_t& work_budget,
                        std::chrono::steady_clock::time_point deadline) noexcept;
  void ReleaseSweptObject(HeapObject& object) noexcept;
  void TraceReactiveComputation(const HeapObject& object) noexcept;
  void TraceReactiveDependencyBlock(const HeapObject& object) noexcept;
  void ResumeMarkingIfSweeping() noexcept;
  void WriteBarrierSlow(Value value) noexcept;
  void WriteBarrier(HeapObject& source,
                    const ArrayLayout& layout,
                    std::span<const std::byte> storage) noexcept;
  void MarkElements(const ArrayLayout& layout, std::span<const std::byte> storage) noexcept;
  [[nodiscard]] static std::size_t CollectionTraceLimit(const CollectionLayout& layout) noexcept;
  enum class TraceProgress : std::uint8_t { Pending, Complete };
  TraceProgress TraceElementStep(const ArrayLayout& layout,
                                 std::span<const std::byte> storage,
                                 std::size_t& reference_budget) noexcept;

  struct Allocation final {
    void* memory = nullptr;
    std::uint32_t size = 0;
    std::uint8_t size_class = 0;
  };
  struct BlockClass final {
    std::size_t bytes = 0;
    std::size_t index = 0;
  };

  template <class Initialize>
  [[nodiscard]] HeapObject* AllocateObject(ObjectKind kind,
                                           std::size_t size,
                                           const Initialize& initialize) noexcept;
  template <class Initialize>
  [[nodiscard]] HeapObject* AllocateByteArrayStorage(std::size_t length,
                                                     const Initialize& initialize) noexcept;
  enum class FutureStorage : std::uint8_t { Plain, Frame, CompleterView };
  [[nodiscard]] static bool IsCompleterView(const HeapObject& object) noexcept {
    return object.auxiliary_length == static_cast<std::uint32_t>(FutureStorage::CompleterView);
  }
  [[nodiscard]] static HeapObject& CompleterViewOwner(HeapObject& object) noexcept {
    return **StorageAfter<HeapObject*>(object);
  }

  [[nodiscard]] Allocation AllocateRaw(std::size_t requested_size,
                                       std::size_t preferred_size = 0) noexcept;
  [[nodiscard]] Allocation AllocateBlock(BlockClass block) noexcept;
  [[nodiscard]] void* AcquireBlockStorage(BlockClass block) noexcept;
  void ReleaseBlockStorage(void* storage, BlockClass block) noexcept;
  [[nodiscard]] static std::size_t BlockCapacity(std::size_t class_index) noexcept;
  struct BlockPage;
  struct FreeBlock;
  [[nodiscard]] BlockPage* OpenBlockPage(BlockClass block) noexcept;
  [[nodiscard]] void* ExtendBlockPage(BlockPage& page,
                                      std::size_t offset,
                                      std::size_t size) noexcept;
  [[nodiscard]] void* AllocatePooledBlock(BlockClass block) noexcept;
  [[nodiscard]] void* AllocateLargeBlock(std::size_t bytes) noexcept;
  void ReleasePooledBlock(void* memory, BlockClass block) noexcept;
  void ReleasePooledSlots(BlockPage& page,
                          BlockClass block,
                          std::size_t count,
                          FreeBlock* free) noexcept;
  void FreeNativeBatch(std::span<void* const> pointers) noexcept;
  void ReleaseFieldCaches(std::vector<std::span<NativeFieldCache>>& caches,
                          std::size_t count) noexcept;
  void ReleaseLargeBlock(void* memory, std::size_t bytes) noexcept;
  struct SpareBlock final {
    // 分配前的 GC 可能结束清扫，先标记即将复用的块。
    void Protect(std::size_t bytes) noexcept { used |= storage.size() == bytes; }
    [[nodiscard]] std::byte* Take() noexcept { return std::exchange(storage, {}).data(); }

    std::span<std::byte> storage;
    bool used = false;
  };
  void CacheSpareBlock(SpareBlock& spare, std::span<std::byte> storage) noexcept;
  void ReleaseSpareBlock(SpareBlock& spare) noexcept;
  void Publish(HeapObject& object, const Allocation& allocation) noexcept;
  void ReleaseRaw(HeapObject& object) noexcept;
  [[nodiscard]] static bool IsTrivialPooledObject(const HeapObject& object) noexcept;
  std::size_t ReleaseTrivialPooledObjects(std::size_t count) noexcept;
  void DiscardHostConstruction(HeapObject& object) noexcept;
  void RecordAllocation(std::size_t bytes) noexcept;
  // 调用者在分配边界推进 GC；replaced_bytes 只抵扣本次即将替换的已计费存储。
  [[nodiscard]] void* AllocateExternal(std::size_t bytes, std::size_t replaced_bytes = 0) noexcept;
  void ReleaseExternalStorage(void* storage, std::size_t bytes) noexcept;
  [[nodiscard]] static BlockClass SelectBlockClass(std::size_t requested_size) noexcept;
  [[nodiscard]] bool CanAllocate(std::size_t bytes) const noexcept;
  void AdvanceAllocationCollection() noexcept;
  void MaybeCollect(std::size_t next_size) noexcept {
    const auto threshold = gc_threshold_;
    if (IsCollecting() || next_size > threshold || allocated_bytes_ > threshold - next_size)
        [[unlikely]] {
      AdvanceAllocationCollection();
    }
  }
  void FinishSweep() noexcept;
  std::size_t ReleaseExcessCachedPages(std::size_t work_budget) noexcept;
  std::size_t ReleaseCachedLargeBlocks(std::size_t work_budget) noexcept;
  void ReleaseRetiredBlockStep() noexcept;
  void DestroyAll() noexcept;
  [[nodiscard]] InstanceStorage* AllocateInstanceStorage(std::uint32_t count) noexcept;
  void ReleaseInstanceStorage(InstanceStorage& storage) noexcept;
  void RegisterInstance(HeapObject& object, InstanceStorage& storage) noexcept;
  void UnregisterInstance(HeapObject& object, InstanceStorage& storage) noexcept;
  void ReleaseReloadableInstance(HeapObject& object) noexcept;
  struct StringSize final {
    std::uint64_t bytes = 0;
    std::size_t code_points = 0;
    std::size_t preferred_capacity = 0;
  };
  [[nodiscard]] StringObject* AllocateConcatenatedString(
      std::string_view first,
      std::string_view second,
      std::size_t code_points,
      std::size_t preferred_capacity = 0) noexcept;
  [[nodiscard]] StringObject* AllocateStringStorage(StringSize size) noexcept;
  template <class Initialize>
  [[nodiscard]] StringObject* AllocateStringObject(std::size_t requested_size,
                                                   std::size_t preferred_size,
                                                   StringSize size,
                                                   const Initialize& initialize) noexcept;
  // receiver 为本 Heap 的数组，value 已按元素类型验证；两者在可能扩容的 GC 中保根。
  [[nodiscard]] std::expected<void, ArrayAccessError> GrowArray(HeapObject& array,
                                                                Value value) noexcept;
  void ReleaseMutableString(HeapObject& object) noexcept;
  void TraceArrayStep() noexcept;
  void ReleaseArray(HeapObject& array) noexcept;
  void ReleasePrivateArrayBuffer(HeapObject& array) noexcept;
  template <class Initialize>
  [[nodiscard]] HeapObject* AllocateArrayStorage(const ArrayLayout& layout,
                                                 std::size_t length,
                                                 std::size_t capacity,
                                                 const Initialize& initialize) noexcept;
  [[nodiscard]] std::expected<void, ArrayAccessError> ReserveArrayStorage(
      HeapObject& array,
      std::size_t capacity) noexcept;
  [[nodiscard]] std::expected<Value, ArrayAccessError> RemoveArrayStorage(
      HeapObject& array,
      std::uint32_t index) noexcept;
  struct ArrayReplacement final {
    std::uint32_t removed;
    std::size_t inserted;
  };
  [[nodiscard]] std::expected<void, ArrayAccessError> EnsureReplacementCapacity(
      HeapObject& array,
      ArrayReplacement replacement) noexcept;
  void SpliceArrayStorage(HeapObject& array,
                          std::uint32_t start,
                          std::uint32_t removed,
                          std::span<const std::byte> inserted) noexcept;
  [[nodiscard]] std::expected<Value, ArrayAccessError>
  ReadArrayElement(HeapObject& array, const ArrayLayout& layout, std::uint32_t index) noexcept;
  void BeginCollectionScan() noexcept;
  void TraceCollectionStep() noexcept;
  void TraceInlineCollectionStep() noexcept;
  void ReleaseCollection(HeapObject& object) noexcept;
  std::expected<void, ExecutionStatus> ResizeCollection(HeapObject& object,
                                                        std::uint32_t capacity) noexcept;
  void StoreCollectionEntry(HeapObject& object, std::uint32_t entry, Value value) noexcept;
  template <class Key>
  std::expected<void, ExecutionStatus> StoreTypedMapValue(HeapObject& object,
                                                          Key key,
                                                          Value value) noexcept;
  template <class Key>
  std::expected<Insertion, ExecutionStatus> InsertTypedSetKey(HeapObject& object,
                                                              Key key,
                                                              Value stored) noexcept;
  std::expected<Insertion, ExecutionStatus> InsertCollectionHashed(HeapObject& object,
                                                                   Value key,
                                                                   std::size_t hash,
                                                                   Value value) noexcept;
  std::expected<Insertion, ExecutionStatus> InsertCollectionLocated(HeapObject& object,
                                                                    Value key,
                                                                    Value value,
                                                                    MapLookup lookup) noexcept;

  HeapObject* objects_ = nullptr;
  HeapObject** objects_tail_ = &objects_;
  HeapObject* old_objects_ = nullptr;
  HeapObject** old_objects_tail_ = &old_objects_;
  std::size_t old_chain_object_count_ = 0;
  std::vector<HeapObject*> remembered_;
  std::size_t remembered_scan_index_ = 0;
  std::size_t remembered_compact_index_ = 0;
  std::size_t remembered_retained_ = 0;
  bool minor_collection_ = false;
  std::uint8_t young_mark_bit_ = 0;
  std::size_t minors_since_full_ = 0;
  std::size_t major_gc_threshold_;
  std::size_t minor_collections_ = 0;
  std::size_t full_collections_ = 0;
  HeapObject* gray_ = nullptr;
  // 分段追踪只保留对象身份及逻辑位置，不跨 Step 借用可扩容或可迁移的存储地址。
  std::array<std::uint32_t, internal::kGcTraceBytesPerStep / sizeof(Value)> trace_indices_{};
  HeapObject* scanning_object_ = nullptr;
  std::uint32_t object_scan_index_ = 0;
  std::size_t object_scan_field_index_ = 0;
  CollectionProjection object_scan_projection_ = CollectionProjection::Keys;
  std::uint64_t object_scan_mutation_ = 0;
  const ClassLayout* object_scan_layout_ = nullptr;
  HeapObject** sweep_link_ = nullptr;
  std::size_t unmarked_objects_ = 0;
  RootRange* roots_ = nullptr;
  RootBuffer* root_buffers_ = nullptr;
  RootBuffer* pending_root_buffers_ = nullptr;
  std::size_t root_scan_index_ = 0;
  bool root_scan_started_ = false;
  NativeStackRoots* native_stack_roots_ = nullptr;
  std::uint64_t next_root_identity_ = 0;
  Future::Root* future_roots_ = nullptr;
  std::size_t instance_type_count_ = 0;
  NativeProgramState* retired_programs_ = nullptr;
  NativeMetadataTracer* native_metadata_tracer_ = nullptr;
  HeapObject* native_metadata_cursor_ = nullptr;
  HeapObject* native_metadata_old_chain_ = nullptr;
  RootRange* native_metadata_root_cursor_ = nullptr;
  std::size_t native_metadata_root_index_ = 0;
  struct FreeBlock final {
    FreeBlock* next;
  };
  static constexpr std::size_t kBlockPageAlignment = 64;
  struct alignas(kBlockPageAlignment) BlockPage final {
    FreeBlock* free_blocks = nullptr;
    BlockPage* next = nullptr;
    BlockPage** previous_link = nullptr;
    std::size_t used = 0;
    std::size_t initialized = 0;
    std::size_t committed = 0;
  };
  void ReleasePage(BlockPage& page) noexcept;
  // 满页不在分配链中；最后一个对象归还后从可用链移至空页链，增量释放无需扫描活页。
  std::array<BlockPage*, kSizeClasses.size()> available_pages_{};
  std::array<BlockPage*, kSizeClasses.size()> empty_pages_{};
  std::bitset<kSizeClasses.size()> opened_page_classes_;
  std::size_t empty_page_bytes_ = 0;
  std::size_t pooled_live_bytes_ = 0;
  GcCollection collection_ = GcCollection::kFull;

  // 独立分配的中型块按原请求大小复用，避免改变活跃字节及分配限额的口径。
  static constexpr auto kLargestCachedBlock = 4U * kDefaultGcThreshold;
  static constexpr auto kLargeBlockBinBytes = kSizeClasses.back();
  static constexpr std::size_t LargeBlockBin(std::size_t bytes) noexcept {
    return ((bytes - 1U) / kLargeBlockBinBytes) - 1U;
  }
  struct CachedLargeBlock final {
    CachedLargeBlock* next;
    std::size_t bytes;
  };
  std::array<CachedLargeBlock*, (kLargestCachedBlock / kLargeBlockBinBytes) - 1U>
      cached_large_blocks_{};
  std::size_t cached_large_bytes_ = 0;
  bool allocated_cacheable_block_ = false;
  // 急切归还的帧数组可立即复用同尺寸存储。只留一块，并在整轮空闲后退休。
  SpareBlock spare_array_buffer_;
  // 同步解析和解码可复用一块超出常规缓存上限的临时存储。
  static constexpr auto kLargestCachedWorkspace = std::size_t{2} * 1024U * 1024U;
  SpareBlock spare_workspace_;
  struct RetiredBlock final {
    RetiredBlock* next;
    std::size_t committed_bytes;
  };
  RetiredBlock* retired_blocks_ = nullptr;

  std::size_t object_count_ = 0;
  std::size_t allocated_bytes_ = 0;
  HeapAllocationStatistics allocation_statistics_;
  std::size_t committed_bytes_ = 0;
  std::size_t instance_field_bytes_ = 0;
  std::size_t allocation_limit_ = std::numeric_limits<std::size_t>::max();
  std::uint64_t allocation_count_limit_ = std::numeric_limits<std::uint64_t>::max();
  std::size_t gc_threshold_ = 0;
  const std::size_t minimum_gc_threshold_;
  const std::size_t largest_cached_block_;
  const std::size_t large_block_cache_budget_;
  const GcScheduling gc_scheduling_;
  GcBarrierState barrier_state_;
  // Heap 析构体先释放所有包装，弱索引随后释放其自身预算。
  HostIndex host_index_;
  LocalHandleStack local_handles_;
};

// 准备中的块和被迁移对象分别保根；销毁候选只释放新块，Commit 不分配也不执行用户代码。
class InstanceMigration final {
 public:
  ~InstanceMigration();
  InstanceMigration(const InstanceMigration&) = delete;
  InstanceMigration& operator=(const InstanceMigration&) = delete;
  InstanceMigration(InstanceMigration&&) = delete;
  InstanceMigration& operator=(InstanceMigration&&) = delete;
  void Commit() noexcept;

 private:
  friend class Heap;
  InstanceMigration(Heap& heap, HeapObject& object, const ClassLayout& layout) noexcept;
  Heap* heap_;
  Value object_;
  const ClassLayout* layout_;
  InstanceStorage* storage_ = nullptr;
  RootRange object_root_;
  RootRange field_roots_;
};

// 初始化不得触发 GC 或失败；对象的引用及有效长度全部就绪后才发布给 GC。
template <class Initialize>
HeapObject* Heap::AllocateObject(ObjectKind kind,
                                 std::size_t size,
                                 const Initialize& initialize) noexcept {
  MaybeCollect(size);
  const auto allocation = AllocateRaw(size);
  if (allocation.memory == nullptr) {
    return nullptr;
  }
  auto* object = std::construct_at(static_cast<HeapObject*>(allocation.memory));
  object->kind = kind;
  initialize(*object);
  Publish(*object, allocation);
  return object;
}

template <class Initialize>
HeapObject* Heap::AllocateManagedFutureFrame(FutureScheduler& scheduler,
                                             const TypeSignature& signature,
                                             std::size_t tail_bytes,
                                             const Initialize& initialize) noexcept {
  return AllocateObject(ObjectKind::Future, sizeof(HeapObject) + sizeof(Future) + tail_bytes,
                        [&](HeapObject& output) {
                          auto& future = *::new (StorageAfter<Future>(output))
                                             Future(*isolate_, scheduler, std::nullopt);
                          output.SetTypeMetadata(&signature);
                          output.auxiliary_length =
                              static_cast<std::uint32_t>(FutureStorage::Frame);
                          future.has_frame_ = true;
                          initialize(output, *StorageAfter<ManagedFutureAwait>(future));
                          scheduler.AddSuspendedFrame(tail_bytes);
                        });
}

inline RootRange::RootRange(Heap& heap,
                            const Value* values,
                            std::size_t count,
                            std::optional<ExternalResourceKind> resource_kind) noexcept
    : heap_(&heap), data_(values), count_(count), resource_kind_(resource_kind) {
  heap.RegisterRoot(*this);
}

inline RootRange::~RootRange() {
  Detach();
}

inline void RootRange::Detach() noexcept {
  if (heap_ == nullptr) {
    return;
  }
  vela::runtime::Heap::UnregisterRoot(*this);
  heap_ = nullptr;
}

inline void Heap::RegisterRoot(RootRange& root) noexcept {
  if (root.resource_kind_) {
    root.identity_ = next_root_identity_++;
  }
  internal::PrependIntrusive(root, roots_, &RootRange::next_, &RootRange::previous_link_);
  if (root.count_ != 0 && IsCollecting()) {
    MarkRoot(root);
    ResumeMarkingIfSweeping();
  }
}

inline void Heap::UnregisterRoot(RootRange& root) noexcept {
  auto& heap = *root.heap_;
  if (heap.native_metadata_root_cursor_ == &root) {
    heap.native_metadata_root_cursor_ = root.next_;
    heap.native_metadata_root_index_ = 0;
  }
  internal::UnlinkIntrusive(root, &RootRange::next_, &RootRange::previous_link_);
}

}  // namespace vela::runtime
