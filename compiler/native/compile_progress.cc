#include "compiler/native/compile_progress.h"

#include <string_view>
#include <utility>

namespace vela::compiler::native {

std::string_view NativeCompilePhaseName(NativeCompilePhase phase) {
  switch (phase) {
    case NativeCompilePhase::Preparation:
      return "prepare";
    case NativeCompilePhase::Generation:
      return "generate LLVM IR";
    case NativeCompilePhase::Optimization:
      return "optimize";
    case NativeCompilePhase::Partitioning:
      return "create partitions";
    case NativeCompilePhase::Partitions:
      return "optimize partitions";
    case NativeCompilePhase::Merging:
      return "merge partitions";
    case NativeCompilePhase::Emission:
      return "emit object";
    case NativeCompilePhase::Functions:
      return "compile functions";
    case NativeCompilePhase::Linking:
      return "link";
  }
  std::unreachable();
}

}  // namespace vela::compiler::native
