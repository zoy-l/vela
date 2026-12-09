#pragma once

#include <array>
#include <cstddef>
#include <variant>
#include <vector>

#include "runtime/isolate/layout_buffer_pool.h"
#include "runtime/native/native_metadata_marks.h"
#include "runtime/value/object.h"

namespace vela::runtime {

struct ProgramLayouts;

// 动态程序与宿主类型按可达性回收；内建及静态映像缓存的元数据保持 Isolate 寿命。
struct NativeMetadataSet final {
  static constexpr std::size_t kCategoryCount = 7;
  explicit NativeMetadataSet(LayoutBufferPool& buffers);
  // 集合按类别隔离固定地址，成员和访问标记共用有界的位图索引。
  using Entries = NativeMetadataMarks;
  Entries classes;
  Entries nominals;
  Entries arrays;
  Entries collections;
  Entries signatures;
  Entries interfaces;
  Entries code_identities;
  [[nodiscard]] auto groups(this auto& self) noexcept {
    return std::array<decltype(&self.classes), kCategoryCount>{
        &self.classes,    &self.nominals,   &self.arrays,          &self.collections,
        &self.signatures, &self.interfaces, &self.code_identities,
    };
  }
  [[nodiscard]] bool IsEmpty() const noexcept;
};

// 对堆清扫后仍存活的布局图做一次闭包遍历，不保活版本代码，不改变字段或名义身份。
class NativeMetadataTracer final {
 public:
  using Coverage = NativeMetadataMarks::Coverage;
  NativeMetadataTracer(LayoutBufferPool& buffers, const NativeMetadataSet& collectible);
  void Mark(const ClassLayout* layout);
  void Mark(const NominalType* nominal);
  void Mark(const ArrayLayout* layout);
  void Mark(const CollectionLayout* layout);
  void Mark(const TypeSignature* signature);
  void Mark(const InterfaceType* interface);
  void Mark(const CodeIdentity* identity);
  void Mark(TypeConstraint type);
  void Mark(const ProgramLayouts& layouts);
  [[nodiscard]] bool IsTracing() const noexcept { return !pending_.empty(); }
  // 根闭包完成后，按预算验证可回收集合是否全部保活；不增加每个图节点的查询次数。
  [[nodiscard]] Coverage CheckCollectibleStep(std::size_t work_budget);
  void TraceStep(std::size_t work_budget);
  // 清扫结束后按元素预算归还已访问集合，避免析构整张图的索引。
  void ClearStep(std::size_t work_budget);
  void Finish();
  [[nodiscard]] const NativeMetadataSet& reached() const noexcept { return reached_; }

 private:
  using Node = std::variant<const ClassLayout*,
                            const NominalType*,
                            const ArrayLayout*,
                            const CollectionLayout*,
                            const TypeSignature*,
                            const ProgramLayouts*>;
  struct Pending final {
    Node node;
    std::size_t index = 0;
  };
  void Trace(const ClassLayout* layout, std::size_t index);
  void Trace(const NominalType* nominal, std::size_t index);
  void Trace(const ArrayLayout* layout, std::size_t index);
  void Trace(const CollectionLayout* layout, std::size_t index);
  void Trace(const TypeSignature* signature, std::size_t index, std::size_t& work_budget);
  void Trace(const ProgramLayouts* layouts, std::size_t index, std::size_t& work_budget);
  const NativeMetadataSet* collectible_;
  std::size_t coverage_category_ = 0;
  const void* coverage_last_ = nullptr;
  Coverage coverage_ = Coverage::Pending;
  NativeMetadataSet reached_;
  std::vector<Pending> pending_;
};

}  // namespace vela::runtime
