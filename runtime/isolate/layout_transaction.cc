#include "runtime/isolate/layout_transaction.h"
#include <cstddef>
#include <memory>
#include <utility>
#include <vector>

#include "base/declaration.h"
#include "runtime/heap/heap.h"
#include "runtime/isolate/isolate.h"
#include "runtime/native/native_metadata.h"
#include "runtime/native/native_program_state.h"
#include "runtime/value/object.h"

namespace vela::runtime {
namespace {

template <class Target, class Storage>
void RetainNew(Target& target, const Storage& storage, std::size_t first) {
  for (auto index = first; index < storage.size(); ++index) {
    target.Insert(storage[index].get());
  }
}

template <class Metadata>
void MakePersistent(Metadata& collectible, const Metadata& reached) {
  for (const auto* item : reached) {
    collectible.Erase(item);
  }
}

template <class Owner, class Retain>
void TransferNew(std::vector<Owner>& storage,
                 std::size_t first,
                 std::vector<Owner>& owned,
                 const Retain& retain) {
  auto retained = first;
  for (auto index = first; index < storage.size(); ++index) {
    auto& item = storage[index];
    if (retain(*item)) {
      if (retained != index) {
        storage[retained] = std::move(item);
      }
      ++retained;
    } else {
      owned.push_back(std::move(item));
    }
  }
  storage.resize(retained);
}

}  // namespace

LayoutTransaction::LayoutTransaction(Isolate& isolate, LayoutLifetime lifetime) noexcept
    : isolate_(&isolate), initial_(isolate.PersistentLayoutCounts()), lifetime_(lifetime) {
  // 事务可能回滚并释放刚被 tracer 访问的类型，取消快照后在事务退出时重新捕获。
  isolate.InvalidateNativeMetadataScan();
  ++isolate.layout_transactions_;
  if (lifetime == LayoutLifetime::Collectible) {
    ++isolate.native_layout_transactions_;
  }
}

void LayoutTransaction::RetainStructuralMetadata() {
  auto& metadata = isolate_->native_metadata_;
  RetainNew(metadata.arrays, isolate_->array_layouts_, initial_.arrays);
  RetainNew(metadata.collections, isolate_->collection_layouts_, initial_.collections);
  RetainNew(metadata.signatures, isolate_->type_signatures_, initial_.signatures);
  RetainNew(metadata.interfaces, isolate_->interface_types_, initial_.interfaces);
}

void LayoutTransaction::CommitImage() {
  RetainStructuralMetadata();
  auto& metadata = isolate_->native_metadata_;
  RetainNew(metadata.classes, isolate_->class_layouts_, initial_.classes);
  RetainNew(metadata.nominals, isolate_->nominal_types_, initial_.nominal_types);
  RetainNew(metadata.code_identities, isolate_->code_identities_, initial_.code_identities);
  committed_ = true;
}

void LayoutTransaction::CommitStaticImage(HeapObject& owner) {
  const auto& state = Heap::NativeProgram(owner);
  NativeMetadataTracer tracer(isolate_->layout_buffer_pool_, isolate_->native_metadata_);
  tracer.Mark(state.layouts);
  tracer.Mark(state.code_identity);
  tracer.Finish();
  // 未被映像引用的构造中间产物仍可回收，已 intern 的可达布局也统一提升。
  CommitImage();
  auto& metadata = isolate_->native_metadata_;
  const auto collectible = metadata.groups();
  const auto reached = tracer.reached().groups();
  for (std::size_t index = 0; index < collectible.size(); ++index) {
    MakePersistent(*collectible[index], *reached[index]);
  }
}

void LayoutTransaction::CommitStructural() {
  RetainStructuralMetadata();
  committed_ = true;
}

void LayoutTransaction::CommitNative(HeapObject& owner) {
  auto& state = Heap::NativeProgram(owner);
  auto& metadata = isolate_->native_metadata_;
  RetainStructuralMetadata();
  TransferNew(isolate_->class_layouts_, initial_.classes, state.owned_classes,
              [&](ClassLayout& layout) {
                if (layout.IsEnum() || layout.IsStruct() || layout.IsMetadata()) {
                  metadata.classes.Insert(&layout);
                  return true;
                }
                layout.program_owner_ = &owner;
                return false;
              });
  TransferNew(isolate_->nominal_types_, initial_.nominal_types, state.owned_nominals,
              [&](const NominalType& nominal) {
                if (nominal.declaration() == DeclarationId{}) {
                  return false;
                }
                metadata.nominals.Insert(&nominal);
                return true;
              });
  auto& identities = isolate_->code_identities_;
  for (auto index = initial_.code_identities; index < identities.size(); ++index) {
    state.owned_code_identities.push_back(std::move(identities[index]));
  }
  identities.resize(initial_.code_identities);
  committed_ = true;
}

LayoutTransaction::~LayoutTransaction() {
  if (!committed_) {
    for (std::size_t index = initial_.signatures; index < isolate_->type_signatures_.size();
         ++index) {
      const auto* signature = isolate_->type_signatures_[index].get();
      isolate_->type_signature_index_.erase(
          Isolate::TypeSignatureEntry{.hash = signature->interned_hash, .signature = signature});
    }
    for (std::size_t index = initial_.collections; index < isolate_->collection_layouts_.size();
         ++index) {
      isolate_->collection_layout_index_.erase(*isolate_->collection_layouts_[index]);
    }
    for (std::size_t index = initial_.arrays; index < isolate_->array_layouts_.size(); ++index) {
      isolate_->array_layout_index_.erase(*isolate_->array_layouts_[index]);
    }
    isolate_->collection_layouts_.resize(initial_.collections);
    isolate_->array_layouts_.resize(initial_.arrays);
    auto& layouts = isolate_->class_layouts_;
    for (auto index = initial_.classes; index < layouts.size(); ++index) {
      auto* layout = layouts[index].get();
      auto* nominal = layout->nominal_;
      if (nominal->fixed_layout_ == layout) {
        nominal->fixed_layout_ = nullptr;
      }
    }
    layouts.resize(initial_.classes);
    isolate_->nominal_types_.resize(initial_.nominal_types);
    isolate_->type_signatures_.resize(initial_.signatures);
    isolate_->interface_types_.resize(initial_.interfaces);
    isolate_->code_identities_.resize(initial_.code_identities);
  }
  --isolate_->layout_transactions_;
  if (lifetime_ == LayoutLifetime::Collectible) {
    --isolate_->native_layout_transactions_;
  }
  if (isolate_->layout_transactions_ == 0 && isolate_->metadata_collection_pending_) {
    isolate_->heap().FinishCollection();
    if (isolate_->metadata_collection_pending_) {
      while (isolate_->CollectNativeMetadata() == Isolate::MetadataProgress::Pending) {
      }
    }
  }
}

}  // namespace vela::runtime
