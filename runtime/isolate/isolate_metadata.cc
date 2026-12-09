#include "runtime/isolate/isolate.h"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <type_traits>
#include <utility>
#include <vector>

#include <absl/functional/function_ref.h>

#include "runtime/heap/heap.h"
#include "runtime/native/native_dispatch.h"
#include "runtime/native/native_metadata.h"
#include "runtime/native/native_metadata_marks.h"
#include "runtime/value/object.h"

namespace vela::runtime {
namespace {

constexpr std::size_t kMetadataEntriesPerStep = 64;

template <class T, class Deleter>
void MarkPersistentStep(const std::vector<std::unique_ptr<T, Deleter>>& storage,
                        const NativeMetadataSet::Entries& reclaimable,
                        NativeMetadataTracer& tracer,
                        std::size_t& index) {
  // 可回收集合是同类持有表的子集；数量相等时没有永久项需要作为种子登记。
  if (reclaimable.size() == storage.size()) {
    index = storage.size();
    return;
  }
  const auto end = index + std::min(kMetadataEntriesPerStep, storage.size() - index);
  for (; index < end; ++index) {
    const auto* item = storage[index].get();
    if (!reclaimable.Has(item)) {
      tracer.Mark(item);
    }
  }
}

template <class T, class Deleter>
void SweepMetadataStep(
    std::vector<std::unique_ptr<T, Deleter>>& storage,
    NativeMetadataSet::Entries& reclaimable,
    const NativeMetadataMarks& reached,
    std::size_t& index,
    absl::FunctionRef<void(const T&)> remove = [](const T&) {}) {
  if (reclaimable.IsEmpty()) {
    index = storage.size();
    return;
  }
  for (std::size_t work = 0; work < kMetadataEntriesPerStep && index < storage.size(); ++work) {
    const auto* item = storage[index].get();
    if (reached.Has(item) || reclaimable.Erase(item) == 0) {
      ++index;
      continue;
    }
    remove(*item);
    // 事务期间不清扫。元数据以地址为身份，所有者表的末项交换不改变任何对象地址。
    if (index != storage.size() - 1) {
      storage[index] = std::move(storage.back());
    }
    storage.pop_back();
  }
}

}  // namespace

void Isolate::InvalidateNativeMetadataScan() noexcept {
  if (metadata_tracer_) {
    heap_.EndNativeMetadataScan();
    metadata_tracer_.reset();
    metadata_collection_pending_ = true;
  }
}

void Isolate::AdvanceMetadataStage() noexcept {
  metadata_stage_ = static_cast<MetadataStage>(static_cast<std::uint8_t>(metadata_stage_) + 1);
  metadata_scan_index_ = 0;
}

void Isolate::TraceNativeImagesStep(NativeMetadataTracer& tracer) {
  for (std::size_t work = 0;
       work < kMetadataEntriesPerStep && metadata_image_cursor_ != native_images_.end(); ++work) {
    const auto entry = metadata_image_cursor_++;
    const auto& cache = entry->second;
    if (cache.static_lifetime) {
      continue;
    }
    if (cache.owner.expired()) {
      native_images_.erase(entry);
    } else {
      tracer.Mark(cache.layouts);
      tracer.Mark(cache.code_identity);
    }
  }
  if (metadata_image_cursor_ == native_images_.end()) {
    if (native_metadata_.IsEmpty()) {
      metadata_stage_ = MetadataStage::Complete;
    } else {
      AdvanceMetadataStage();
    }
  }
}

Isolate::MetadataProgress Isolate::CollectNativeMetadata() {
  // 正在实例化的事务仍使用所有者表边界做回滚，事务结束后重新捕获当前图。
  if (layout_transactions_ != 0) {
    metadata_collection_pending_ = true;
    return MetadataProgress::Complete;
  }
  metadata_collection_pending_ = false;
  if (layout_buffer_pool_.HasRetiredBuffers()) {
    layout_buffer_pool_.ReleaseStep();
    return MetadataProgress::Pending;
  }
  if (!metadata_tracer_) {
    if (native_metadata_.IsEmpty() && native_images_.empty()) {
      return MetadataProgress::Complete;
    }
    metadata_tracer_.emplace(layout_buffer_pool_, native_metadata_);
    metadata_stage_ = MetadataStage::Images;
    metadata_scan_index_ = 0;
    metadata_image_cursor_ = native_images_.begin();
  }
  auto& tracer = *metadata_tracer_;
  if (tracer.IsTracing()) {
    tracer.TraceStep(kMetadataEntriesPerStep);
    return MetadataProgress::Pending;
  }
  const auto& reached = tracer.reached();
  const auto seed = [&](const auto& storage, const auto& reclaimable) {
    MarkPersistentStep(storage, reclaimable, tracer, metadata_scan_index_);
    if (metadata_scan_index_ == storage.size()) {
      AdvanceMetadataStage();
    }
  };
  const auto sweep =
      [&]<class T, class Deleter>(
          std::vector<std::unique_ptr<T, Deleter>>& storage, auto& reclaimable, const auto& live,
          std::type_identity_t<absl::FunctionRef<void(const T&)>> remove = [](const T&) {}) {
        SweepMetadataStep(storage, reclaimable, live, metadata_scan_index_, remove);
        if (metadata_scan_index_ == storage.size()) {
          AdvanceMetadataStage();
        }
      };
  switch (metadata_stage_) {
    case MetadataStage::Images:
      TraceNativeImagesStep(tracer);
      break;
    case MetadataStage::Classes:
      seed(class_layouts_, native_metadata_.classes);
      break;
    case MetadataStage::Nominals:
      seed(nominal_types_, native_metadata_.nominals);
      break;
    case MetadataStage::Arrays:
      seed(array_layouts_, native_metadata_.arrays);
      break;
    case MetadataStage::Collections:
      seed(collection_layouts_, native_metadata_.collections);
      break;
    case MetadataStage::Signatures:
      seed(type_signatures_, native_metadata_.signatures);
      break;
    case MetadataStage::Interfaces:
      seed(interface_types_, native_metadata_.interfaces);
      break;
    case MetadataStage::CodeIdentities:
      seed(code_identities_, native_metadata_.code_identities);
      break;
    case MetadataStage::Dispatch:
      native_dispatch_.TraceMetadata(tracer);
      heap_.BeginNativeMetadataScan(tracer);
      AdvanceMetadataStage();
      break;
    case MetadataStage::Heap:
      if (heap_.IsTracingNativeMetadata()) {
        heap_.TraceNativeMetadataStep();
      } else {
        const auto coverage = tracer.CheckCollectibleStep(kMetadataEntriesPerStep);
        if (coverage == NativeMetadataTracer::Coverage::Complete) {
          // 根闭包已覆盖全部可回收元数据，不再逐项查找和清扫所有者表。
          metadata_stage_ = MetadataStage::Complete;
        } else if (coverage == NativeMetadataTracer::Coverage::Incomplete) {
          AdvanceMetadataStage();
        }
      }
      break;
    case MetadataStage::SweepArrays:
      sweep(array_layouts_, native_metadata_.arrays, reached.arrays,
            [&](const ArrayLayout& layout) { array_layout_index_.erase(layout); });
      break;
    case MetadataStage::SweepCollections:
      sweep(collection_layouts_, native_metadata_.collections, reached.collections,
            [&](const CollectionLayout& layout) { collection_layout_index_.erase(layout); });
      break;
    case MetadataStage::SweepSignatures:
      sweep(type_signatures_, native_metadata_.signatures, reached.signatures,
            [&](const TypeSignature& type) {
              type_signature_index_.erase(
                  TypeSignatureEntry{.hash = type.interned_hash, .signature = &type});
            });
      break;
    case MetadataStage::SweepClasses:
      sweep(class_layouts_, native_metadata_.classes, reached.classes);
      break;
    case MetadataStage::SweepNominals:
      sweep(nominal_types_, native_metadata_.nominals, reached.nominals);
      break;
    case MetadataStage::SweepInterfaces:
      sweep(interface_types_, native_metadata_.interfaces, reached.interfaces);
      break;
    case MetadataStage::SweepCodeIdentities:
      sweep(code_identities_, native_metadata_.code_identities, reached.code_identities);
      break;
    case MetadataStage::Complete:
      heap_.EndNativeMetadataScan();
      tracer.ClearStep(kMetadataEntriesPerStep);
      if (!reached.IsEmpty()) {
        return MetadataProgress::Pending;
      }
      metadata_tracer_.reset();
      return MetadataProgress::Complete;
  }
  return MetadataProgress::Pending;
}

}  // namespace vela::runtime
