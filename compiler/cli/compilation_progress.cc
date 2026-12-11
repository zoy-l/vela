#include "compiler/cli/compilation_progress.h"

#include <algorithm>
#include <chrono>
#include <filesystem>
#include <format>
#include <iostream>
#include <mutex>
#include <ostream>
#include <string>
#include <string_view>
#include <system_error>
#include <thread>

#include "base/path.h"
#include "compiler/cli/standard_streams.h"
#include "compiler/frontend/modules/source_progress.h"

namespace vela::tooling {
namespace {

constexpr auto kAnimationInterval = std::chrono::milliseconds(100);
constexpr std::string_view kAnimationFrames = "|/-\\";

}  // namespace

CompilationProgressDisplay::CompilationProgressDisplay(std::ostream& output, CompilationKind kind)
    : CompilationProgressDisplay(output,
                                 kind,
                                 &output == &std::cerr && IsInteractiveStandardError()
                                     ? CompilationProgressOutput::Interactive
                                     : CompilationProgressOutput::Plain) {}

CompilationProgressDisplay::CompilationProgressDisplay(std::ostream& output,
                                                       CompilationKind kind,
                                                       CompilationProgressOutput mode)
    : output_(output), mode_(mode), label_(kind == CompilationKind::Aot ? "AOT" : "JIT") {
  std::error_code error;
  directory_ = std::filesystem::current_path(error);
  if (mode_ == CompilationProgressOutput::Interactive) {
    WriteStatus();
    animation_ = std::jthread([this] { Animate(); });
  }
}

CompilationProgressDisplay::~CompilationProgressDisplay() {
  Finish(CompilationProgressStatus::Failed);
}

void CompilationProgressDisplay::WriteStatus() {
  const auto text = std::format("[{}/{}] {} compiling {}", completed_ + 1, total_, label_,
                                kAnimationFrames[frame_]);
  const auto width = text.size();
  output_ << '\r' << text;
  if (width_ > width) {
    output_ << std::string(width_ - width, ' ') << '\r' << text;
  }
  width_ = width;
  output_.flush();
}

void CompilationProgressDisplay::Clear() {
  if (mode_ == CompilationProgressOutput::Interactive) {
    output_ << '\r' << std::string(width_, ' ') << '\r';
    output_.flush();
    width_ = 0;
  }
}

void CompilationProgressDisplay::Report(const frontend::SourceProgress& progress) {
  const std::scoped_lock lock(mutex_);
  if (!active_) {
    return;
  }
  completed_ = progress.completed;
  total_ = progress.total + 1;
  if (progress.kind != frontend::SourceProgressKind::File) {
    return;
  }
  Clear();
  const auto source = (directory_ / Utf8Path(progress.path)).lexically_normal();
  std::filesystem::path relative;
  if (source.root_name() != directory_.root_name()) {
    relative = source.filename();
  } else {
    const auto common = std::ranges::mismatch(directory_, source);
    for (auto part = common.in2; part != source.end(); ++part) {
      relative /= *part;
    }
  }
  auto path = PathText(Utf8Path("/") / relative);
  for (auto& character : path) {
    if (static_cast<unsigned char>(character) < ' ' || character == '\x7f') {
      character = '?';
    }
  }
  output_ << std::format("[{}/{}] {} {} ({:.3f}s)\n", completed_, total_, label_, path,
                         std::chrono::duration<double>(progress.elapsed).count());
  output_.flush();
  if (mode_ == CompilationProgressOutput::Interactive) {
    WriteStatus();
  }
}

void CompilationProgressDisplay::Animate() {
  std::unique_lock lock(mutex_);
  while (active_) {
    if (changed_.wait_for(lock, kAnimationInterval, [this] { return !active_; })) {
      continue;
    }
    frame_ = (frame_ + 1) % kAnimationFrames.size();
    WriteStatus();
  }
}

void CompilationProgressDisplay::Finish(CompilationProgressStatus status) {
  {
    const std::scoped_lock lock(mutex_);
    if (!active_) {
      return;
    }
    active_ = false;
    Clear();
    if (status == CompilationProgressStatus::Succeeded) {
      const auto elapsed = std::chrono::steady_clock::now() - started_;
      output_ << std::format("[{}/{}] {} compiled ({:.3f}s)\n", total_, total_, label_,
                             std::chrono::duration<double>(elapsed).count());
      output_.flush();
    }
  }
  changed_.notify_one();
  if (animation_.joinable()) {
    animation_.join();
  }
}

}  // namespace vela::tooling
