#include "benchmarks/gc_pause_profile.h"

#include <windows.h>  // IWYU pragma: keep

#include <avrt.h>
#include <basetsd.h>
#include <minwindef.h>
#include <processenv.h>
#include <processthreadsapi.h>
#include <synchapi.h>
#include <winbase.h>
#include <winerror.h>
#include <winnt.h>
#include <winternl.h>

#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <optional>
#include <print>
#include <ratio>
#include <string>

namespace vela::benchmarks {
namespace {

// ThreadBasicInformation 的固定 NT ABI；Priority 包含 MMCSS 的实际优先级。
// BasePriority 保留常规基优先级，不等于 Toolhelp32 的 tpBasePri。
struct ThreadBasicInformation final {
  NTSTATUS exit_status;
  void* teb;
  CLIENT_ID client_id;
  ULONG_PTR affinity;
  LONG priority;
  LONG base_priority;
};

ThreadBasicInformation ReadThreadInformation() noexcept {
  ThreadBasicInformation information{};
  if (NtQueryInformationThread(GetCurrentThread(), static_cast<THREADINFOCLASS>(0), &information,
                               sizeof(information), nullptr) < 0) {
    std::println(stderr, "cannot read GC benchmark thread priority");
    std::exit(EXIT_FAILURE);
  }
  return information;
}

class ProAudioPriority final {
 public:
  ProAudioPriority() noexcept {
    DWORD task = 0;
    handle_ = AvSetMmThreadCharacteristicsW(L"Pro Audio", &task);
    if (handle_ == nullptr || AvSetMmThreadPriority(handle_, AVRT_PRIORITY_CRITICAL) == 0) {
      std::println(stderr, "cannot set Pro Audio thread priority");
      std::exit(EXIT_FAILURE);
    }
    const auto priority = ReadThreadInformation().priority;
    if (priority != kGcProAudioPriority) {
      std::println(stderr, "Pro Audio thread priority is {}, expected {}", priority,
                   kGcProAudioPriority);
      std::exit(EXIT_FAILURE);
    }
    std::println(stderr, "verified GC benchmark Pro Audio thread priority: {}",
                 kGcProAudioPriority);
  }
  ~ProAudioPriority() {
    if (AvRevertMmThreadCharacteristics(handle_) == 0) {
      std::println(stderr, "cannot restore thread priority after Pro Audio measurement");
      std::exit(EXIT_FAILURE);
    }
  }
  ProAudioPriority(const ProAudioPriority&) = delete;
  ProAudioPriority& operator=(const ProAudioPriority&) = delete;
  ProAudioPriority(ProAudioPriority&&) = delete;
  ProAudioPriority& operator=(ProAudioPriority&&) = delete;

 private:
  HANDLE handle_ = nullptr;
};

}  // namespace

std::optional<std::string> GcPauseProfile::EnvironmentValue(const char* name) {
  const auto capacity = GetEnvironmentVariableA(name, nullptr, 0);
  if (capacity == 0) {
    return std::nullopt;
  }
  std::string value(capacity, '\0');
  const auto length = GetEnvironmentVariableA(name, value.data(), capacity);
  if (length == 0 || length >= capacity) {
    std::println(stderr, "cannot read GC benchmark environment variable {}", name);
    std::exit(EXIT_FAILURE);
  }
  value.resize(length);
  return value;
}

void GcPauseProfile::ConfigureHighHighestPriority() noexcept {
  // 同一测量线程只配置一次；后续 profile 不能把 MMCSS 的实际优先级重新降为 15。
  [[maybe_unused]] thread_local const auto kConfigured = [] {
    auto* const process = GetCurrentProcess();
    auto* const thread = GetCurrentThread();
    if (SetPriorityClass(process, HIGH_PRIORITY_CLASS) == 0 ||
        GetPriorityClass(process) != HIGH_PRIORITY_CLASS ||
        SetThreadPriority(thread, THREAD_PRIORITY_HIGHEST) == 0 ||
        GetThreadPriority(thread) != THREAD_PRIORITY_HIGHEST) {
      std::println(stderr, "failed to set and verify High process / Highest thread priority");
      std::exit(EXIT_FAILURE);
    }
    return true;
  }();
}

void GcPauseProfile::ConfigureProAudioPriority() noexcept {
  [[maybe_unused]] thread_local const ProAudioPriority kPriority;
}

std::int32_t GcPauseProfile::ReadCurrentPriority() noexcept {
  return ReadThreadInformation().priority;
}

void GcPauseProfile::WaitForProAudioPriority() noexcept {
  if (ReadCurrentPriority() == kGcProAudioPriority) {
    return;
  }
  ++priority_waits_;
  const auto started = std::chrono::steady_clock::now();
  while (ReadCurrentPriority() != kGcProAudioPriority) {
    Sleep(1);
  }
  scheduling_wait_ns_ +=
      std::chrono::duration<double, std::nano>(std::chrono::steady_clock::now() - started).count();
}

void GcPauseProfile::BeginThreadProfiling() noexcept {
  const auto status = EnableThreadProfiling(GetCurrentThread(), THREAD_PROFILING_FLAG_DISPATCH, 0,
                                            &thread_profile_);
  if (status != ERROR_SUCCESS) {
    std::println(stderr, "cannot enable GC thread dispatch diagnostics: {}", status);
    std::exit(EXIT_FAILURE);
  }
}

void GcPauseProfile::EndThreadProfiling() noexcept {
  if (DisableThreadProfiling(thread_profile_) != ERROR_SUCCESS) {
    std::println(stderr, "cannot disable GC thread dispatch diagnostics");
    std::exit(EXIT_FAILURE);
  }
}

GcPauseProfile::ThreadPerformance GcPauseProfile::ReadThreadPerformance() const noexcept {
  PERFORMANCE_DATA data{};
  data.Size = sizeof(PERFORMANCE_DATA);
  data.Version = PERFORMANCE_DATA_VERSION;
  const auto status =
      ReadThreadProfilingData(thread_profile_, READ_THREAD_PROFILING_FLAG_DISPATCHING, &data);
  if (status != ERROR_SUCCESS) {
    std::println(stderr, "cannot read GC thread dispatch diagnostics: {}", status);
    std::exit(EXIT_FAILURE);
  }
  return {.cycles = data.CycleTime, .context_switches = data.ContextSwitchCount};
}

}  // namespace vela::benchmarks
