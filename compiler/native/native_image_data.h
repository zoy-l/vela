#pragma once

#include <cstddef>
#include <expected>
#include <memory>
#include <span>
#include <string>
#include <vector>

#include <llvm/Support/Allocator.h>

#include "compiler/ir/ir.h"
#include "runtime/native/host_callback.h"
#include "runtime/native/native_image.h"

namespace vela::compiler::native {

class NativeImageBuilder;
class NativeImageDecoder;
struct FieldTargets;

// AOT 和 JIT 共用描述生产者。描述表不依赖 LLVM 常量或机器码批次，所有借用字节
// 由本对象拥有；JIT 只在发布前填写链接完成的入口，AOT 将同一描述序列化到目标文件。
class NativeImageData final {
 public:
  [[nodiscard]] const runtime::NativeImage* image() const noexcept { return &image_; }
  [[nodiscard]] std::size_t bytes() const noexcept {
    return sizeof(image_) + storage_.getTotalMemory() +
           (functions_.size() * sizeof(runtime::NativeFunctionDescription));
  }
  void BindEntries(std::span<const runtime::NativeEntry> entries,
                   std::span<const runtime::NativeNullaryEntry> nullary_entries,
                   std::span<const runtime::NativeReflectionEntry> reflection_entries,
                   std::span<const runtime::NativeTypedEntry> typed_entries,
                   std::span<const runtime::NativeIntegerCallback> callbacks);
  void RequireReflectionReceiverLayout(std::size_t function);
  void BindInlineScalarCallback(std::size_t function, runtime::NativeInlineScalarOperand operand);

 private:
  friend class NativeImageBuilder;
  friend class NativeImageDecoder;
  llvm::BumpPtrAllocator storage_;
  std::vector<runtime::NativeFunctionDescription> functions_;
  runtime::NativeImage image_;
};

[[nodiscard]] std::shared_ptr<NativeImageData> DescribeNativeImage(const ir::Program& program);
[[nodiscard]] bool IsForwardedComputedGetter(const ir::Program& program,
                                             const FieldTargets& fields,
                                             std::size_t function);
[[nodiscard]] std::vector<std::byte> EncodeNativeImage(const runtime::NativeImage& image);
[[nodiscard]] std::expected<std::shared_ptr<NativeImageData>, std::string> DecodeNativeImage(
    std::span<const std::byte> bytes);

}  // namespace vela::compiler::native
