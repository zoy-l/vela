#include <optional>
#include "runtime/heap/heap.h"

#include <algorithm>
#include <cassert>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <span>

#include "runtime/value/object.h"
#include "runtime/value/value.h"

namespace vela::runtime {
namespace {

struct ByteView final {
  HeapObject* owner;
};

}  // namespace

bool Heap::IsByteArray(const HeapObject& object) noexcept {
  return object.kind == ObjectKind::ByteArray;
}

bool Heap::IsByteData(const HeapObject& object) noexcept {
  return object.kind == ObjectKind::ByteData;
}

std::span<std::uint8_t> Heap::ByteArrayBytes(HeapObject& object) noexcept {
  assert(IsByteArray(object));
  return {StorageAfter<std::uint8_t>(object), object.length};
}

std::span<std::uint8_t> Heap::ByteDataBytes(HeapObject& object) noexcept {
  assert(IsByteData(object));
  return {static_cast<std::uint8_t*>(object.native_payload()), object.length};
}

template <class Initialize>
HeapObject* Heap::AllocateByteArrayStorage(std::size_t length,
                                           const Initialize& initialize) noexcept {
  if (length > kMaximumByteArrayLength) {
    return nullptr;
  }
  const auto size = sizeof(HeapObject) + length;
  return AllocateObject(ObjectKind::ByteArray, size, [&](HeapObject& object) {
    object.length = static_cast<std::uint32_t>(length);
    initialize(ByteArrayBytes(object));
  });
}

HeapObject* Heap::AllocateByteArray(std::size_t length) noexcept {
  return AllocateByteArrayStorage(
      length, [](std::span<std::uint8_t> output) { std::ranges::fill(output, 0); });
}

HeapObject* Heap::CopyByteArray(std::span<const std::uint8_t> bytes) noexcept {
  return AllocateByteArrayStorage(bytes.size(), [bytes](std::span<std::uint8_t> output) {
    std::ranges::copy(bytes, output.begin());
  });
}

HeapObject* Heap::CopyByteArray(std::span<const std::int64_t> bytes) noexcept {
  return AllocateByteArrayStorage(bytes.size(), [bytes](std::span<std::uint8_t> output) {
    std::ranges::transform(bytes, output.begin(),
                           [](std::int64_t byte) { return static_cast<std::uint8_t>(byte); });
  });
}

HeapObject* Heap::AllocateByteData(HeapObject& owner, ByteViewRange range) noexcept {
  const auto input = Value::Object(&owner);
  RootRange root(*this, &input, 1, std::nullopt);
  const auto size = sizeof(HeapObject) + sizeof(ByteView);
  return AllocateObject(ObjectKind::ByteData, size, [&owner, range](HeapObject& object) {
    object.length = range.length;
    // ByteArray 不可调整长度，且 Heap 不移动对象；视图保根 owner 后可借用固定字节地址。
    object.SetNativePayload(ByteArrayBytes(owner).subspan(range.offset).data());
    std::construct_at(StorageAfter<ByteView>(object), &owner);
  });
}

void Heap::MarkByteData(HeapObject& object) noexcept {
  MarkObject(*StorageAfter<ByteView>(object)->owner);
}

void Heap::ReleasePrivateByteStorage(HeapObject& view) noexcept {
  assert(IsByteData(view));
  auto* owner = StorageAfter<ByteView>(view)->owner;
  if (IsCollecting() || objects_ != &view || view.next != owner) {
    return;
  }
  // 两个对象都由当前帧独占且连续位于链首；释放视图后才释放其 backing buffer。
  objects_ = owner->next;
  if (native_metadata_cursor_ == &view || native_metadata_cursor_ == owner) {
    native_metadata_cursor_ = objects_;
  }
  if (objects_ == nullptr) {
    objects_tail_ = &objects_;
  }
  ReleaseRaw(view);
  ReleaseRaw(*owner);
  object_count_ -= 2;
}

}  // namespace vela::runtime
