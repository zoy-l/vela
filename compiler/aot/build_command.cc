#include "compiler/aot/build_command.h"

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <expected>
#include <filesystem>
#include <format>
#include <optional>
#include <ostream>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "base/binary.h"
#include "base/command_line.h"
#include "base/diagnostic.h"
#include "base/file.h"
#include "base/fingerprint.h"
#include "base/integer_parse.h"
#include "base/path.h"
#include "base/process_exit.h"
#include "base/source_location.h"
#include "compiler/aot/artifact_publication.h"
#include "compiler/aot/native_compiler.h"
#include "compiler/aot/target_support.h"
#include "compiler/frontend/diagnostic.h"
#include "compiler/frontend/modules/source_loader.h"
#include "compiler/frontend/modules/source_progress.h"
#include "compiler/ir/lowerer.h"
#include "compiler/ir/preparation.h"
#include "compiler/native/compile_progress.h"
#include "compiler/project/project_config.h"

namespace vela::compiler::aot {
namespace {

constexpr std::string_view kEmitOption = "--emit=";
constexpr std::string_view kExportOption = "--export=";
constexpr std::string_view kTargetSupportOption = "--target-support=";
constexpr std::string_view kExecutableFormat = "exe";

struct BuildArguments final {
  NativeOptions options;
  std::string_view source;
  std::string_view output;
  NativeOutputKind kind = NativeOutputKind::Executable;
  std::optional<std::filesystem::path> configuration;
  std::filesystem::path support_path = DefaultTargetSupportPath();
};

void WriteBuildProgress(std::ostream& output,
                        std::string_view phase,
                        std::uint32_t completed = 0,
                        std::uint32_t total = 1,
                        std::chrono::nanoseconds elapsed = {}) {
  output << std::format("[aot] {} {}/{}", phase, completed, total);
  if (completed != 0) {
    output << std::format(" ({:.3f}s)", std::chrono::duration<double>(elapsed).count());
  }
  output << '\n';
  output.flush();
}

std::expected<BuildArguments, std::string> ParseArguments(std::span<char*> arguments) {
  BuildArguments result;
  std::string_view emit = kExecutableFormat;
  for (std::size_t index = 0; index < arguments.size(); ++index) {
    const std::string_view argument = arguments[index];
    if (argument == "-o" && index + 1 < arguments.size()) {
      result.output = arguments[++index];
    } else if (argument.starts_with(kEmitOption)) {
      emit = argument.substr(kEmitOption.size());
    } else if (argument.starts_with(kExportOption)) {
      result.options.exports.emplace_back(argument.substr(kExportOption.size()));
    } else if (argument.starts_with("--jobs=")) {
      const auto value = argument.substr(std::string_view("--jobs=").size());
      const auto jobs = ParseUint32(value);
      if (!jobs || *jobs == 0) {
        return std::unexpected("--jobs requires a positive integer");
      }
      result.options.jobs = *jobs;
    } else if (auto support_path = ReadPathOption(argument, kTargetSupportOption)) {
      result.support_path = std::move(*support_path);
    } else if (auto configuration = ReadPathOption(argument, kConfigurationOption)) {
      result.configuration = std::move(configuration);
    } else if (!argument.starts_with('-') && result.source.empty()) {
      result.source = argument;
    } else {
      return std::unexpected("invalid build argument: " + std::string(argument));
    }
  }
  if (result.source.empty() || result.output.empty()) {
    return std::unexpected("build requires a source file and -o OUTPUT");
  }
  if (emit == "obj") {
    result.kind = NativeOutputKind::Object;
  } else if (emit == "staticlib") {
    result.kind = NativeOutputKind::StaticLibrary;
  } else if (emit != kExecutableFormat) {
    return std::unexpected("unsupported AOT output kind: " + std::string(emit));
  }
  result.options.entry_mode = result.kind == NativeOutputKind::Executable
                                  ? NativeEntryMode::Executable
                                  : NativeEntryMode::Library;
  return result;
}

std::expected<void, std::string> PublishBuild(const BuildArguments& arguments,
                                              const NativeArtifact& artifact,
                                              std::span<const std::byte> binary,
                                              const TargetSupport* support) {
  const auto output = Utf8Path(arguments.output);
  if (arguments.kind == NativeOutputKind::Executable) {
    return WriteFileAtomically(output, binary, FileMode::kExecutable);
  }
  const auto kind = arguments.kind == NativeOutputKind::Object ? LibraryArtifactKind::Object
                                                               : LibraryArtifactKind::StaticLibrary;
  return PublishNativeLibrary(output, artifact, binary, kind, support);
}

int ExecuteBuild(BuildArguments arguments, std::ostream& errors) {
  using Clock = std::chrono::steady_clock;
  const auto started = Clock::now();
  const auto kind = arguments.kind;
  std::optional<TargetSupport> support;
  const TargetSupport* target_support = nullptr;
  if (kind != NativeOutputKind::Object) {
    WriteBuildProgress(errors, "target support");
    const auto supporting = Clock::now();
    auto loaded = LoadTargetSupport(arguments.support_path, kind);
    if (!loaded) {
      errors << "vela: " << loaded.error() << '\n';
      return kIoErrorExitCode;
    }
    target_support = &support.emplace(std::move(*loaded));
    WriteBuildProgress(errors, "target support", 1, 1, Clock::now() - supporting);
  }
  const auto configuration =
      ReadSourceConfiguration(Utf8Path(arguments.source), errors, arguments.configuration);
  if (!configuration) {
    return configuration.error().exit_code;
  }
  WriteBuildProgress(errors, "frontend");
  const auto checking = Clock::now();
  auto parsed =
      frontend::LoadProgram(arguments.source, {}, frontend::SourceLoadMode::Compilation, {},
                            configuration->imports, [&](const frontend::SourceProgress& progress) {
                              if (progress.kind == frontend::SourceProgressKind::File) {
                                errors << "[aot] source " << progress.completed << '/'
                                       << progress.total << ' ' << progress.path << '\n';
                                errors.flush();
                              }
                            });
  BinaryWriter identity;
  for (const auto& file : parsed.program.sources) {
    identity.Write(file.path);
    identity.Write(file.text);
  }
  auto& options = arguments.options;
  options.module_name += '_' + ContentFingerprint(identity.bytes()).Hex();
  auto prepared = ir::PrepareParsed(std::move(parsed), configuration->diagnostics,
                                    {.array_reductions = ir::ArrayReductionOptimization::Enabled});
  frontend::WriteDiagnostics(errors, prepared.diagnostics);
  if (!prepared.Succeeded()) {
    return kSourceErrorExitCode;
  }
  WriteBuildProgress(errors, "frontend", 1, 1, Clock::now() - checking);
  options.progress = [&](const native::NativeCompileProgress& progress) {
    WriteBuildProgress(errors, native::NativeCompilePhaseName(progress.phase), progress.completed,
                       progress.total, progress.elapsed);
  };
  auto artifact = Compile(std::move(prepared.program), options);
  if (!artifact) {
    frontend::WriteDiagnostics(errors, artifact.error());
    return kSourceErrorExitCode;
  }
  const auto linking = Clock::now();
  if (kind != NativeOutputKind::Object) {
    WriteBuildProgress(errors, "link");
  }
  auto binary =
      kind == NativeOutputKind::Object
          ? std::expected<std::vector<std::byte>, std::string>(std::move(artifact->object))
          : LinkNativeArtifact(*target_support, artifact->object, kind);
  if (!binary) {
    errors << "vela: " << binary.error() << '\n';
    return kIoErrorExitCode;
  }
  if (kind != NativeOutputKind::Object) {
    WriteBuildProgress(errors, "link", 1, 1, Clock::now() - linking);
  }
  WriteBuildProgress(errors, "publish");
  const auto publishing = Clock::now();
  const auto written = PublishBuild(arguments, *artifact, *binary, target_support);
  if (!written) {
    WriteError(errors, arguments.output, SourceLocation(), written.error());
    return kIoErrorExitCode;
  }
  WriteBuildProgress(errors, "publish", 1, 1, Clock::now() - publishing);
  WriteBuildProgress(errors, "build complete", 1, 1, Clock::now() - started);
  return 0;
}

}  // namespace

int BuildCommand(std::span<char*> arguments, std::ostream& errors) {
  constexpr std::string_view kVerify = "--verify-manifest=";
  if (arguments.size() == 1) {
    if (auto path = ReadPathOption(arguments.front(), kVerify)) {
      const auto verified = VerifyNativeLibrary(*path);
      if (!verified) {
        errors << "vela: " << verified.error() << '\n';
        return kSourceErrorExitCode;
      }
      return 0;
    }
  }
  auto parsed = ParseArguments(arguments);
  if (!parsed) {
    errors << "vela: " << parsed.error() << '\n';
    return kUsageExitCode;
  }
  return ExecuteBuild(std::move(*parsed), errors);
}

}  // namespace vela::compiler::aot
