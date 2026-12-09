#include "runtime/native/native_metadata_marks.h"

#include <algorithm>
#include <bit>
#include <cstddef>
#include <cstdint>
#include <iterator>
#include <memory>
#include "runtime/isolate/layout_buffer_pool.h"

namespace vela::runtime {
namespace {

constexpr auto kAddressShift = static_cast<std::size_t>(std::countr_zero(sizeof(void*)));

}  // namespace

NativeMetadataMarks::NativeMetadataMarks(LayoutBufferPool& buffers)
    : buffers_(&buffers), pages_(Pages::allocator_type(buffers)) {}

void NativeMetadataMarks::Deleter::operator()(Bitmap* bitmap) const noexcept {
  std::destroy_at(bitmap);
  buffers->Release(bitmap, sizeof(Bitmap));
}

NativeMetadataMarks::Bitmap* NativeMetadataMarks::ResolvePage(std::uintptr_t page,
                                                             PageAccess access) {
  if (access == PageAccess::Existing) {
    return ResolvePage(page);
  }
  if (cached_ != nullptr && cached_page_ == page) {
    return cached_;
  }
  auto [entry, inserted] = pages_.try_emplace(page, nullptr, Deleter{buffers_});
  if (inserted) {
    auto* memory = static_cast<Bitmap*>(buffers_->Allocate(sizeof(Bitmap)));
    entry->second.reset(std::construct_at(memory));
  }
  cached_ = entry->second.get();
  cached_page_ = page;
  return cached_;
}

NativeMetadataMarks::Bitmap* NativeMetadataMarks::ResolvePage(
    std::uintptr_t page) const noexcept {
  if (cached_ != nullptr && cached_page_ == page) {
    return cached_;
  }
  const auto entry = pages_.find(page);
  if (entry == pages_.end()) {
    return nullptr;
  }
  cached_ = entry->second.get();
  cached_page_ = page;
  return cached_;
}

NativeMetadataMarks::Insertion NativeMetadataMarks::Insert(const void* address) {
  const auto bits = std::bit_cast<std::uintptr_t>(address) >> kAddressShift;
  const auto page = bits & ~(kBitmapBits - 1U);
  auto& bitmap = *ResolvePage(page, PageAccess::Create);
  const auto offset = bits - page;
  auto& word = bitmap.words[offset / kWordBits];
  const auto mask = std::uint64_t{1} << (offset % kWordBits);
  if ((word & mask) != 0) {
    return Insertion::Present;
  }
  word |= mask;
  ++bitmap.count;
  ++size_;
  return Insertion::Inserted;
}

bool NativeMetadataMarks::Has(const void* address) const noexcept {
  const auto bits = std::bit_cast<std::uintptr_t>(address) >> kAddressShift;
  const auto page = bits & ~(kBitmapBits - 1U);
  const auto* bitmap = ResolvePage(page);
  if (bitmap == nullptr) {
    return false;
  }
  const auto offset = bits - page;
  return (bitmap->words[offset / kWordBits] & (std::uint64_t{1} << (offset % kWordBits))) != 0;
}

std::size_t NativeMetadataMarks::Erase(const void* address) {
  const auto bits = std::bit_cast<std::uintptr_t>(address) >> kAddressShift;
  const auto page = bits & ~(kBitmapBits - 1U);
  auto* bitmap = ResolvePage(page, PageAccess::Existing);
  if (bitmap == nullptr) {
    return 0;
  }
  const auto offset = bits - page;
  const auto mask = std::uint64_t{1} << (offset % kWordBits);
  auto& word = bitmap->words[offset / kWordBits];
  if ((word & mask) == 0) {
    return 0;
  }
  word &= ~mask;
  --size_;
  if (--bitmap->count == 0) {
    cached_ = nullptr;
    pages_.erase(page);
  }
  return 1;
}

std::size_t NativeMetadataMarks::NextBit(const Bitmap& bitmap, std::size_t first) noexcept {
  if (first == kBitmapBits) {
    return kBitmapBits;
  }
  auto index = first / kWordBits;
  auto word = bitmap.words[index] & (~std::uint64_t{} << (first % kWordBits));
  while (word == 0 && ++index < bitmap.words.size()) {
    word = bitmap.words[index];
  }
  return word == 0 ? kBitmapBits
                   : (index * kWordBits) + static_cast<std::size_t>(std::countr_zero(word));
}

NativeMetadataMarks::Iterator::Iterator(const NativeMetadataMarks& owner,
                                        Pages::const_iterator page,
                                        std::size_t bit) noexcept
    : owner_(&owner), page_(page), bit_(bit) {}

const void* NativeMetadataMarks::Iterator::operator*() const noexcept {
  return std::bit_cast<const void*>((page_->first + bit_) << kAddressShift);
}

NativeMetadataMarks::Iterator& NativeMetadataMarks::Iterator::operator++() {
  bit_ = NextBit(*page_->second, bit_ + 1);
  if (bit_ == kBitmapBits) {
    ++page_;
    bit_ = page_ == owner_->pages_.end() ? 0 : NextBit(*page_->second, 0);
  }
  return *this;
}

NativeMetadataMarks::Iterator NativeMetadataMarks::begin() const noexcept {
  const auto page = pages_.begin();
  return {*this, page, page == pages_.end() ? 0 : NextBit(*page->second, 0)};
}

NativeMetadataMarks::Iterator NativeMetadataMarks::end() const noexcept {
  return {*this, pages_.end(), 0};
}

NativeMetadataMarks::Iterator NativeMetadataMarks::UpperBound(const void* address) const noexcept {
  const auto bits = std::bit_cast<std::uintptr_t>(address) >> kAddressShift;
  const auto base = bits & ~(kBitmapBits - 1U);
  auto page = pages_.lower_bound(base);
  if (page == pages_.end()) {
    return end();
  }
  if (page->first == base) {
    const auto bit = NextBit(*page->second, bits - base + 1);
    if (bit != kBitmapBits) {
      return {*this, page, bit};
    }
    ++page;
  }
  return page == pages_.end() ? end() : Iterator(*this, page, NextBit(*page->second, 0));
}

void NativeMetadataMarks::ClearStep(std::size_t& work_budget) {
  auto remaining = std::min(work_budget, size_);
  work_budget -= remaining;
  size_ -= remaining;
  while (remaining != 0) {
    const auto page = std::prev(pages_.end());
    auto& bitmap = *page->second;
    if (bitmap.count <= remaining) {
      // 本片已覆盖整个范围，直接归还位图；被清除的地址仍逐个计入原预算。
      remaining -= bitmap.count;
      if (cached_ == &bitmap) {
        cached_ = nullptr;
      }
      pages_.erase(page);
      continue;
    }
    for (auto index = bitmap.words.size(); index != 0 && remaining != 0; --index) {
      auto& word = bitmap.words[index - 1];
      const auto count = static_cast<std::size_t>(std::popcount(word));
      if (count <= remaining) {
        word = 0;
        bitmap.count -= count;
        remaining -= count;
      } else {
        bitmap.count -= remaining;
        while (remaining != 0) {
          const auto high_bit = static_cast<std::uint32_t>(std::bit_width(word)) - 1U;
          word &= ~(std::uint64_t{1} << high_bit);
          --remaining;
        }
      }
    }
  }
}

NativeMetadataMarks::Coverage NativeMetadataMarks::CheckCoveredStep(
    const NativeMetadataMarks& reached,
    const void*& last,
    std::size_t& work_budget) const noexcept {
  const auto cursor = last == nullptr ? begin() : UpperBound(last);
  auto page = cursor.page_;
  auto first = cursor.bit_;
  for (; page != pages_.end(); ++page, first = 0) {
    const auto status = CheckPageCoveredStep({*this, page, first}, reached, last, work_budget);
    if (status != Coverage::Complete) {
      return status;
    }
  }
  return Coverage::Complete;
}

NativeMetadataMarks::Coverage NativeMetadataMarks::CheckPageCoveredStep(
    Iterator cursor,
    const NativeMetadataMarks& reached,
    const void*& last,
    std::size_t& work_budget) noexcept {
  const auto page = cursor.page_;
  const auto first = cursor.bit_;
  const auto live = reached.pages_.find(page->first);
  const auto* marked = live == reached.pages_.end() ? nullptr : live->second.get();
  for (auto index = first / kWordBits; index < page->second->words.size(); ++index) {
    auto required = page->second->words[index];
    if (index == first / kWordBits) {
      required &= ~std::uint64_t{} << (first % kWordBits);
    }
    if (required == 0) {
      continue;
    }
    if (work_budget == 0) {
      return Coverage::Pending;
    }
    auto count = static_cast<std::size_t>(std::popcount(required));
    if (count > work_budget) {
      auto suffix = required;
      for (std::size_t consumed = 0; consumed < work_budget; ++consumed) {
        suffix &= suffix - 1;
      }
      required ^= suffix;
      count = work_budget;
    }
    const auto covered = marked == nullptr ? 0 : marked->words[index];
    if ((required & ~covered) != 0) {
      return Coverage::Incomplete;
    }
    const auto offset =
        (index * kWordBits) + static_cast<std::size_t>(std::bit_width(required)) - 1;
    last = std::bit_cast<const void*>((page->first + offset) << kAddressShift);
    work_budget -= count;
    if (work_budget == 0) {
      return Coverage::Pending;
    }
  }
  return Coverage::Complete;
}

}  // namespace vela::runtime
