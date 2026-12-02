#include "compiler/jit/platform_support.h"

#include <windows.h>  // IWYU pragma: keep

#include <minwindef.h>
#include <winnt.h>

#include <algorithm>
#include <cstdint>
#include <cstring>
#include <limits>
#include <memory>
#include <span>
#include <utility>
#include <vector>

#include <llvm/ExecutionEngine/JITLink/JITLink.h>
#include <llvm/ExecutionEngine/Orc/Core.h>
#include <llvm/ExecutionEngine/Orc/ObjectLinkingLayer.h>
#include <llvm/ExecutionEngine/Orc/Shared/ExecutorAddress.h>
#include <llvm/Support/Error.h>
#include "compiler/jit/engine.h"
#include "compiler/jit/link_resources.h"

namespace vela::compiler::jit {
namespace {

struct Registration final {
  std::uint64_t base = 0;
  std::vector<RUNTIME_FUNCTION> frames;
};

using PendingRegistration = std::unique_ptr<Registration>;
using Registrations = std::vector<PendingRegistration>;

class CoffRegistrationPlugin final : public LinkResources<PendingRegistration, Registrations> {
 public:
  CoffRegistrationPlugin() = default;
  CoffRegistrationPlugin(const CoffRegistrationPlugin&) = delete;
  CoffRegistrationPlugin& operator=(const CoffRegistrationPlugin&) = delete;
  CoffRegistrationPlugin(CoffRegistrationPlugin&&) = delete;
  CoffRegistrationPlugin& operator=(CoffRegistrationPlugin&&) = delete;
  ~CoffRegistrationPlugin() override { ReleaseAll(); }

  void modifyPassConfig(llvm::orc::MaterializationResponsibility& responsibility,
                        llvm::jitlink::LinkGraph& /*G*/,
                        llvm::jitlink::PassConfiguration& config) override {
    config.PostAllocationPasses.emplace_back(ResolveImageBase);
    config.PostFixupPasses.emplace_back([this, &responsibility](llvm::jitlink::LinkGraph& linked) {
      return PrepareRegistration(responsibility, linked);
    });
  }

  static llvm::Error ResolveImageBase(llvm::jitlink::LinkGraph& allocated) {
    auto base = std::numeric_limits<std::uint64_t>::max();
    for (const auto* block : allocated.blocks()) {
      base = std::min(base, block->getAddress().getValue());
    }
    // COFF ADDR32NB 与 .pdata 使用同一批次的基址，不能解析成宿主 EXE 的 __ImageBase。
    llvm::jitlink::Symbol* image_base = nullptr;
    for (auto* symbol : allocated.external_symbols()) {
      if (*symbol->getName() == "__ImageBase") {
        image_base = symbol;
        break;
      }
    }
    if (image_base != nullptr) {
      allocated.makeAbsolute(*image_base, llvm::orc::ExecutorAddr(base));
    }
    return llvm::Error::success();
  }

  llvm::Error PrepareRegistration(llvm::orc::MaterializationResponsibility& responsibility,
                                  llvm::jitlink::LinkGraph& linked) {
    auto registration = std::make_unique<Registration>();
    auto base = std::numeric_limits<std::uint64_t>::max();
    std::uint64_t end = 0;
    for (const auto* block : linked.blocks()) {
      const auto address = block->getAddress().getValue();
      base = std::min(base, address);
      end = std::max(end, address + block->getSize());
    }
    if (end - base > std::numeric_limits<std::uint32_t>::max()) {
      return llvm::make_error<llvm::StringError>("COFF JIT image exceeds the 32-bit RVA range",
                                                 llvm::inconvertibleErrorCode());
    }
    registration->base = base;
    if (const auto* frames = linked.findSectionByName(".pdata")) {
      for (const auto* block : frames->blocks()) {
        const auto contents = block->getContent();
        if (contents.size() % sizeof(RUNTIME_FUNCTION) != 0) {
          return llvm::make_error<llvm::StringError>("invalid COFF JIT unwind table",
                                                     llvm::inconvertibleErrorCode());
        }
        const auto count = contents.size() / sizeof(RUNTIME_FUNCTION);
        const auto previous = registration->frames.size();
        registration->frames.resize(previous + count);
        std::memcpy(std::span(registration->frames).subspan(previous).data(), contents.data(),
                    contents.size());
      }
      std::ranges::sort(registration->frames, {}, &RUNTIME_FUNCTION::BeginAddress);
    }
    Prepare(responsibility, std::move(registration));
    return llvm::Error::success();
  }

 private:
  llvm::Error Register(Registrations& registered, PendingRegistration& pending) override {
    auto& registration = *pending;
    if (!registration.frames.empty() &&
        (RtlAddFunctionTable(registration.frames.data(),
                             static_cast<DWORD>(registration.frames.size()),
                             registration.base) == 0U)) {
      auto error = llvm::make_error<llvm::StringError>(
          "RtlAddFunctionTable rejected the JIT unwind table", llvm::inconvertibleErrorCode());
      return error;
    }
    registered.push_back(std::move(pending));
    return llvm::Error::success();
  }

  void Release(Registrations& registrations) noexcept override {
    for (const auto& registration : registrations) {
      if (!registration->frames.empty()) {
        RtlDeleteFunctionTable(registration->frames.data());
      }
    }
  }

  void Merge(Registrations& target, Registrations source) override {
    for (auto& registration : source) {
      target.push_back(std::move(registration));
    }
  }
};

}  // namespace

llvm::Error InstallPlatformSupport(CodeLinker& jit) {
  auto plugin = std::make_shared<CoffRegistrationPlugin>();
  jit.getObjLinkingLayer().addPlugin(std::move(plugin));
  return llvm::Error::success();
}

}  // namespace vela::compiler::jit
