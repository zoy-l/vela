#include "base/declaration.h"
#include "runtime/heap/heap.h"
#include "runtime/native/native_image.h"
#include "runtime/reflection/reflection_handle.h"

#include <absl/functional/function_ref.h>

#include <algorithm>
#include <array>
#include <cassert>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <span>
#include <utility>
#include <vector>

#include <absl/container/flat_hash_set.h>

#include "runtime/isolate/isolate.h"
#include "runtime/native/native_metadata.h"
#include "runtime/native/native_program_state.h"
#include "runtime/native/native_version.h"
#include "runtime/reflection/reflection_index.h"
#include "runtime/value/object.h"
#include "runtime/value/value.h"

namespace vela::runtime {
namespace {

constexpr std::size_t kOwnedEntriesPerStep = 64;

}  // namespace

NativeProgramState::NativeProgramState(NativeHostTarget target) : host_target(target) {}

NativeProgramState::~NativeProgramState() {
  if (isolate != nullptr) {
    auto& heap = isolate->heap();
    heap.FreeNative(static_cast<void*>(imports));
    heap.FreeNative(global_states);
    heap.FreeNative(global_caches);
    heap.FreeNative(static_cast<void*>(direct_field_layouts));
    heap.ReleaseFieldCaches(field_caches, field_caches.size());
  }
}

NativeProgramState::GlobalState& NativeProgramState::global_state(
    std::size_t index) const noexcept {
  return std::span(global_states, image->global_initializers.size)[index];
}

NativeGlobalCache& NativeProgramState::global_cache(std::size_t index) const noexcept {
  return std::span(global_caches, image->global_initializers.size)[index];
}

HeapObject* Heap::AllocateNativeProgram(std::unique_ptr<NativeProgramState> state) noexcept {
  return AllocateObject(ObjectKind::NativeProgram, sizeof(HeapObject),
                        [&state](HeapObject& object) { object.SetNativePayload(state.release()); });
}

NativeProgramState& Heap::NativeProgram(HeapObject& object) noexcept {
  assert(object.kind == ObjectKind::NativeProgram);
  return *static_cast<NativeProgramState*>(object.native_payload());
}

void Heap::SetNativeProgramSlot(HeapObject& object, std::size_t index, Value value) noexcept {
  NativeProgram(object).values[index] = value;
  WriteBarrier(object, value);
}

void Heap::SetNativeEnvironment(HeapObject& callable,
                                HeapObject& state,
                                std::uint32_t function) noexcept {
  assert(callable.kind == ObjectKind::Instance && callable.layout->callable());
  callable.SetNativePayload(&state);
  // Instance 不使用容器长度；原生函数值以此保存创建时选定版本内的函数编号。
  callable.length = function;
  WriteBarrier(callable, Value::Object(&state));
}

const NativeFunctionDescription* Heap::CallableFunction(const HeapObject& callable) noexcept {
  auto* environment = NativeEnvironment(callable);
  if (environment == nullptr) {
    return nullptr;
  }
  const auto functions = NativeProgram(*environment).image->functions.values();
  const auto index = NativeFunctionIndex(callable);
  // 虚方法捕获前保存 selector；完成捕获后才有该生产版本的函数编号。
  return index < functions.size() ? &functions[index] : nullptr;
}

void Heap::MarkNativeProgram(HeapObject& object) noexcept {
  const auto& program = NativeProgram(object);
  for (const auto value : program.values) {
    MarkValue(value);
  }
  program.reflection_type_cache.TraceValues([this](Value value) { MarkValue(value); });
}

void Heap::ReleaseNativeProgram(HeapObject& object) noexcept {
  auto* state = static_cast<NativeProgramState*>(object.native_payload());
  state->retired_next = retired_programs_;
  retired_programs_ = state;
}

void Heap::ReleaseFieldCaches(std::vector<std::span<NativeFieldCache>>& caches,
                              std::size_t count) noexcept {
  std::array<void*, kOwnedEntriesPerStep> pointers{};
  while (count != 0) {
    const auto batch = std::min(count, pointers.size());
    const auto end = caches.size();
    for (std::size_t index = 0; index < batch; ++index) {
      pointers[index] = caches[end - 1 - index].data();
    }
    FreeNativeBatch(std::span(pointers).first(batch));
    caches.resize(end - batch);
    count -= batch;
  }
}

void Heap::ReleaseRetiredNativeProgramStep() noexcept {
  auto& state = *retired_programs_;
  std::size_t remaining = kOwnedEntriesPerStep;
  if (state.reflection != nullptr) {
    state.reflection->ReleaseStep(remaining);
    if (!state.reflection->IsReleased()) {
      return;
    }
    state.reflection.reset();
    if (remaining == 0) {
      return;
    }
    --remaining;
  }
  const auto release = [&remaining](auto& entries) {
    const auto count = std::min(remaining, entries.size());
    const auto retained = entries.size() - count;
    while (entries.size() > retained) {
      entries.pop_back();
    }
    remaining -= count;
  };
  if (remaining != 0 && !state.field_caches.empty()) {
    const auto count = std::min(remaining, state.field_caches.size());
    ReleaseFieldCaches(state.field_caches, count);
    remaining -= count;
  }
  release(state.call_signatures);
  release(state.import_owners);
  release(state.owned_classes);
  release(state.owned_nominals);
  release(state.owned_code_identities);
  if (remaining != 0) {
    const std::unique_ptr<NativeProgramState> owner(retired_programs_);
    retired_programs_ = state.retired_next;
  }
}

void Heap::VisitManagedObjects(absl::FunctionRef<void(HeapObject*)> visit) const {
  for (auto* first : std::array{objects_, old_objects_}) {
    for (auto* object = first; object != nullptr; object = object->next) {
      visit(object);
    }
  }
}

void Heap::AccumulateNativeLayouts(LayoutCounts& counts) const noexcept {
  VisitManagedObjects([&](HeapObject* object) {
    if (object->kind == ObjectKind::NativeProgram) {
      const auto& state = NativeProgram(*object);
      counts.classes += state.owned_classes.size();
      counts.nominal_types += state.owned_nominals.size();
      counts.code_identities += state.owned_code_identities.size();
    }
  });
}

void Heap::VisitRootTypes(absl::FunctionRef<void(TypeConstraint)> visit) const {
  for (auto* root = roots_; root != nullptr; root = root->next_) {
    if (root->kind_ == RootRange::Kind::Types) {
      for (const auto type :
           std::span(static_cast<const TypeConstraint*>(root->data_), root->count_)) {
        visit(type);
      }
    }
  }
}

void Heap::BeginNativeMetadataScan(NativeMetadataTracer& tracer) noexcept {
  native_metadata_tracer_ = &tracer;
  native_metadata_cursor_ = objects_;
  // 事务延迟的元数据清扫可在 full 提升之后发生，此时存活的类型分布在两条对象链上。
  native_metadata_old_chain_ = old_objects_;
  native_metadata_root_cursor_ = roots_;
  native_metadata_root_index_ = 0;
}

void Heap::EndNativeMetadataScan() noexcept {
  native_metadata_tracer_ = nullptr;
  native_metadata_cursor_ = nullptr;
  native_metadata_old_chain_ = nullptr;
  native_metadata_root_cursor_ = nullptr;
  native_metadata_root_index_ = 0;
}

void Heap::TraceNativeTypeRoots(std::size_t& remaining) {
  while (remaining != 0 && native_metadata_root_cursor_ != nullptr) {
    auto& root = *native_metadata_root_cursor_;
    if (root.kind_ == RootRange::Kind::Types) {
      const auto count = std::min(remaining, root.count_ - native_metadata_root_index_);
      MarkNativeTypeRoots(std::span(static_cast<const TypeConstraint*>(root.data_), root.count_)
                              .subspan(native_metadata_root_index_, count));
      native_metadata_root_index_ += count;
      remaining -= count;
      if (native_metadata_root_index_ != root.count_) {
        return;
      }
    }
    native_metadata_root_cursor_ = root.next_;
    native_metadata_root_index_ = 0;
    if (remaining != 0) {
      --remaining;
    }
  }
}

void Heap::TraceNativeMetadataStep() {
  constexpr std::size_t kObjectsPerStep = 128;
  std::size_t remaining = kObjectsPerStep;
  TraceNativeTypeRoots(remaining);
  if (native_metadata_root_cursor_ == nullptr &&
      (native_metadata_cursor_ != nullptr || native_metadata_old_chain_ != nullptr)) {
    if (native_metadata_tracer_->IsTracing()) {
      return;
    }
    const auto coverage = native_metadata_tracer_->CheckCollectibleStep(remaining);
    if (coverage != NativeMetadataTracer::Coverage::Incomplete) {
      if (coverage == NativeMetadataTracer::Coverage::Complete) {
        // 全部可回收元数据已保活，再遍历托管对象无法发现待释放布局。
        native_metadata_cursor_ = nullptr;
        native_metadata_old_chain_ = nullptr;
      }
      return;
    }
  }
  if (native_metadata_cursor_ == nullptr) {
    native_metadata_cursor_ = std::exchange(native_metadata_old_chain_, nullptr);
  }
  const ClassLayout* previous_instance_layout = nullptr;
  for (std::size_t count = 0; count < remaining && native_metadata_cursor_ != nullptr; ++count) {
    auto& object = *native_metadata_cursor_;
    native_metadata_cursor_ = object.next;
    if (object.kind == ObjectKind::Instance) {
      // 密集实例经常共用布局，本批只需为相同的布局登记一次。
      const auto* layout = object.layout;
      if (layout != previous_instance_layout) {
        native_metadata_tracer_->Mark(layout);
        previous_instance_layout = layout;
      }
      continue;
    }
    TraceObjectMetadata(object);
  }
}

void Heap::TraceObjectMetadata(HeapObject& object) {
  auto& tracer = *native_metadata_tracer_;
  switch (object.kind) {
    case ObjectKind::Instance:
    case ObjectKind::Host:
      tracer.Mark(object.layout);
      break;
    case ObjectKind::Array:
    case ObjectKind::ReactiveList:
      tracer.Mark(object.array_layout());
      break;
    case ObjectKind::Collection:
      tracer.Mark(object.collection_layout());
      break;
    case ObjectKind::Future:
    case ObjectKind::Completer:
      tracer.Mark(object.future_signature());
      break;
    case ObjectKind::NativeProgram: {
      const auto& state = NativeProgram(object);
      tracer.Mark(state.layouts);
      for (const auto& [description, type] : state.native_future_types) {
        tracer.Mark(type);
      }
      break;
    }
    case ObjectKind::Reflection:
      tracer.Mark(StorageAfter<ReflectionHandle>(object)->type.constraint);
      break;
    default:
      break;
  }
}

namespace {

template <class Append>
void VisitNativeType(TypeConstraint type,
                     std::vector<DeclarationId>& declarations,
                     const Append& append) {
  if (type.nominal != nullptr && type.nominal->declaration() != DeclarationId{}) {
    declarations.push_back(type.nominal->declaration());
  }
  if (type.interface != nullptr && type.interface->declaration != DeclarationId{}) {
    declarations.push_back(type.interface->declaration);
  }
  if (type.array != nullptr) {
    append(type.array->element);
  }
  if (type.collection != nullptr) {
    append(type.collection->keys.element);
    const auto& values = type.collection->values;
    if (values) {
      append(values->element);
    }
  }
  if (const auto* signature = type.signature) {
    if (signature->result) {
      append(*signature->result);
    }
    if (signature->narrowed_parameter) {
      append(*signature->narrowed_parameter);
    }
    if (signature->false_narrowed_parameter) {
      append(*signature->false_narrowed_parameter);
    }
    for (const auto& parameter : signature->parameters) {
      append(parameter.type);
    }
  }
}

}  // namespace

void Heap::AppendRetainedNative(std::vector<NativeRetainedFunction>& functions,
                                std::vector<DeclarationId>& declarations) const {
  absl::flat_hash_set<TypeConstraint> visited;
  std::vector<TypeConstraint> pending;
  const auto append = [&](TypeConstraint type) {
    if (visited.insert(type).second) {
      pending.push_back(type);
    }
  };
  VisitRootTypes(append);
  VisitManagedObjects([&](HeapObject* object) {
    append(TypeOf(Value::Object(object)));
    if (object->kind == ObjectKind::NativeProgram) {
      const auto& state = NativeProgram(*object);
      for (const auto& [description, type] : state.native_future_types) {
        append(type);
      }
      for (auto* root = state.function_roots; root != nullptr; root = root->next_) {
        functions.push_back({
            .image = state.image,
            .function = root->function_,
            .instruction = root->instruction_,
        });
      }
    } else if (auto* environment = NativeEnvironment(*object)) {
      const auto& state = NativeProgram(*environment);
      if (state.dispatch != nullptr) {
        functions.push_back({.image = state.image, .function = NativeFunctionIndex(*object)});
      }
    }
  });
  while (!pending.empty()) {
    const auto type = pending.back();
    pending.pop_back();
    VisitNativeType(type, declarations, append);
  }
}

}  // namespace vela::runtime
