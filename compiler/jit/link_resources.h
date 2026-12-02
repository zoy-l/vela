#pragma once

#include <mutex>
#include <utility>

#include <absl/container/flat_hash_map.h>
#include <llvm/ExecutionEngine/Orc/Core.h>
#include <llvm/ExecutionEngine/Orc/LinkGraphLinkingLayer.h>
#include <llvm/Support/Error.h>

namespace vela::compiler::jit {

template <typename Pending, typename Registered>
class LinkResources : public llvm::orc::LinkGraphLinkingLayer::Plugin {
 public:
  llvm::Error notifyEmitted(llvm::orc::MaterializationResponsibility& responsibility) final {
    llvm::Error result = llvm::Error::success();
    if (auto error = responsibility.withResourceKeyDo([&](llvm::orc::ResourceKey key) {
          const std::scoped_lock lock(mutex_);
          const auto pending = pending_.find(&responsibility);
          const auto [registered, inserted] = registered_.try_emplace(key);
          result = Register(registered->second, pending->second);
          if (result) {
            if (inserted) {
              registered_.erase(registered);
            }
          } else {
            pending_.erase(pending);
          }
        })) {
      llvm::consumeError(std::move(result));
      return error;
    }
    return result;
  }

  llvm::Error notifyFailed(llvm::orc::MaterializationResponsibility& responsibility) final {
    const std::scoped_lock lock(mutex_);
    pending_.erase(&responsibility);
    return llvm::Error::success();
  }

  llvm::Error notifyRemovingResources(llvm::orc::JITDylib& /*library*/,
                                      llvm::orc::ResourceKey key) final {
    const std::scoped_lock lock(mutex_);
    const auto found = registered_.find(key);
    if (found != registered_.end()) {
      Release(found->second);
      registered_.erase(found);
    }
    return llvm::Error::success();
  }

  void notifyTransferringResources(llvm::orc::JITDylib& /*library*/,
                                   llvm::orc::ResourceKey destination,
                                   llvm::orc::ResourceKey source) final {
    if (destination == source) {
      return;
    }
    const std::scoped_lock lock(mutex_);
    const auto found = registered_.find(source);
    if (found != registered_.end()) {
      auto resources = std::move(found->second);
      registered_.erase(found);
      Merge(registered_.try_emplace(destination).first->second, std::move(resources));
    }
  }

 protected:
  void Prepare(llvm::orc::MaterializationResponsibility& responsibility, Pending data) {
    const std::scoped_lock lock(mutex_);
    pending_.emplace(&responsibility, std::move(data));
  }

  // 派生析构先释放已注册的资源，此时平台状态和计数器仍有效。
  void ReleaseAll() {
    const std::scoped_lock lock(mutex_);
    for (auto& [key, resources] : registered_) {
      Release(resources);
    }
    registered_.clear();
  }

 private:
  virtual llvm::Error Register(Registered& registered, Pending& pending) = 0;
  virtual void Release(Registered& resources) noexcept = 0;
  virtual void Merge(Registered& target, Registered source) = 0;

  std::mutex mutex_;
  absl::flat_hash_map<const llvm::orc::MaterializationResponsibility*, Pending> pending_;
  absl::flat_hash_map<llvm::orc::ResourceKey, Registered> registered_;
};

}  // namespace vela::compiler::jit
