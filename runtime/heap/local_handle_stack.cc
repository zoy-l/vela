#include "runtime/heap/local_handle_stack.h"

#include <cstddef>
#include <expected>
#include <memory>
#include <optional>
#include <span>
#include <vector>

#include "base/execution_status.h"
#include "runtime/heap/heap.h"
#include "runtime/isolate/external_resources.h"
#include "runtime/value/value.h"

namespace vela::runtime {

std::expected<void, ExecutionStatus> LocalHandleStack::Grow(Value value) noexcept {
  auto* next = current_->next;
  if (next == nullptr) {
    // 扩容可以收集；调用者交来的值尚未写入句柄栈，先独立保根。
    const RootRange source(*heap_, &value, 1, std::nullopt);
    auto* memory = heap_->AllocateNative(sizeof(Page));
    if (memory == nullptr) {
      return std::unexpected(ExecutionStatus::OutOfMemory);
    }
    next = std::construct_at(static_cast<Page*>(memory));
    next->previous = current_;
    current_->next = next;
  }
  current_->top = top_;
  current_ = next;
  top_ = next->top;
  return {};
}

void LocalHandleStack::RewindPages() noexcept {
  while (top_ == current_->segments.data() && current_->previous != nullptr) {
    current_->top = top_;
    current_ = current_->previous;
    top_ = TrimEmptySegments(current_->segments.data(), current_->top);
  }
}

void LocalHandleStack::ReleasePages() noexcept {
  // 最后一个作用域已释放；中止借用页的扫描游标，再归还所有溢出页。
  tracing_page_ = nullptr;
  auto* page = inline_page_.next;
  inline_page_.next = nullptr;
  current_ = &inline_page_;
  top_ = inline_page_.segments.data();
  while (page != nullptr) {
    auto* next = page->next;
    std::destroy_at(page);
    heap_->FreeNative(page);
    page = next;
  }
}

void LocalHandleStack::TraceStep() noexcept {
  // 页地址稳定，已发布槽只读；新增值和目标槽写入继续经过根写屏障。
  // 空页和空段也计入预算，非 LIFO 释放留下的空洞不会形成同步长遍历。
  constexpr std::size_t kSegmentsPerStep = 16;
  for (std::size_t work = 0; work < kSegmentsPerStep && tracing_page_ != nullptr; ++work) {
    auto& page = *tracing_page_;
    const auto* top = &page == current_ ? top_ : page.top;
    const auto segments = std::span(page.segments.data(), top);
    if (tracing_segment_ >= segments.size()) {
      tracing_page_ = page.next;
      tracing_segment_ = 0;
      continue;
    }
    const auto& segment = segments[tracing_segment_++];
    for (const auto value : std::span(segment.values).first(segment.count)) {
      heap_->MarkValue(value);
    }
  }
}

void LocalHandleStack::AppendExternalRoots(std::vector<ExternalResourceInfo>& result) const {
  if (scopes_ != 0) {
    // 同一个 Isolate 句柄栈只有一个资源身份，references 只统计持有段的作用域。
    result.push_back(
        {.kind = ExternalResourceKind::RootRange, .identity = identity_, .references = scopes_});
  }
}

}  // namespace vela::runtime
