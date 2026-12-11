#include "compiler/cli/repl_console.h"

#include <cstdint>
#include <expected>
#include <filesystem>
#include <istream>
#include <ostream>
#include <string>
#include <string_view>
#include <utility>

#include <absl/functional/function_ref.h>

#include "base/path.h"
#include "base/process_exit.h"
#include "base/streams.h"
#include "compiler/cli/compilation_progress.h"
#include "compiler/cli/development_diagnostics.h"
#include "compiler/development/development_repl.h"
#include "compiler/development/development_session.h"
#include "compiler/development/source_session.h"
#include "compiler/frontend/diagnostic.h"
#include "compiler/frontend/modules/source_progress.h"
#include "compiler/project/project_config.h"
#include "compiler/repl/repl_source.h"
#include "runtime/heap/heap.h"
#include "runtime/process/process_entry.h"

namespace vela::tooling {
namespace {

enum class CommandResult : std::uint8_t { Continue, Quit };

CommandResult Command(std::string_view line,
                      compiler::DevelopmentSession& session,
                      compiler::DevelopmentRepl& repl,
                      Streams streams) {
  auto& errors = streams.errors.get();
  if (line == ".quit") {
    return CommandResult::Quit;
  }
  if (line == ".help") {
    errors << ".help  commands\n.source  accepted input\n.reset  discard session\n.quit  exit\n"
           << "Expressions echo their result; a trailing semicolon suppresses it.\n";
  } else if (line == ".source") {
    streams.output.get() << repl.source();
  } else if (line == ".reset") {
    const auto reset = repl.Reset({
        .base_revision = session.snapshot()->revision,
        .changes = {},
        .added_roots = {},
    });
    if (reset.status == compiler::DevelopmentStatus::Accepted) {
      session.isolate().SetOutput(streams.output.get());
    } else {
      errors << "vela: cannot reset REPL: " << reset.message << '\n';
      WriteExternalResources(errors, reset.blockers);
    }
  } else {
    errors << "vela: unknown REPL command; use .help\n";
  }
  return CommandResult::Continue;
}

int ReadSubmissions(compiler::DevelopmentSession& session,
                    compiler::DevelopmentRepl& repl,
                    Streams streams) {
  auto& input = streams.input.get();
  auto& errors = streams.errors.get();
  errors << "Vela REPL (.help for commands)\n";
  std::string line;
  for (;;) {
    const auto pending = repl.HasPendingInput();
    errors << (pending ? "... " : "> ") << std::flush;
    if (!std::getline(input, line)) {
      if (pending) {
        errors << "vela: incomplete submission at end of input\n";
        return kSourceErrorExitCode;
      }
      return input.bad() ? kIoErrorExitCode : 0;
    }
    if (!pending && line.starts_with('.')) {
      if (Command(line, session, repl, streams) == CommandResult::Quit) {
        return 0;
      }
      continue;
    }
    const auto result = repl.SubmitLine(line);
    if (result.status == compiler::SubmissionStatus::Incomplete) {
      continue;
    }
    WriteReplSubmission(errors, result, "vela: ", [&](const auto& update) {
      WriteDiagnostics(errors, update.diagnostics);
      if (update.diagnostics.empty()) {
        errors << "vela: " << update.message << '\n';
      }
    });
  }
}

}  // namespace

std::expected<compiler::DevelopmentResult, compiler::DevelopmentResult> LoadReplSession(
    compiler::DevelopmentSession& session,
    compiler::SourceUpdate update,
    CompilationProgressDisplay* progress) {
  frontend::SourceProgressCallback report;
  if (progress != nullptr) {
    report = [progress](const frontend::SourceProgress& event) { progress->Report(event); };
  }
  auto candidate = session.Prepare(std::move(update), compiler::DevelopmentOperation::Load, report);
  if (progress != nullptr) {
    progress->Finish(candidate ? CompilationProgressStatus::Succeeded
                               : CompilationProgressStatus::Failed);
  }
  if (!candidate) {
    return std::unexpected(std::move(candidate.error()));
  }
  (void)session.Submit(std::move(*candidate));
  return session.Pump();
}

void WriteReplSubmission(std::ostream& output,
                         const compiler::DevelopmentSubmission& result,
                         std::string_view execution_prefix,
                         absl::FunctionRef<void(const compiler::DevelopmentResult&)> write_update) {
  WriteDiagnostics(output, result.diagnostics);
  if (result.update && result.status == compiler::SubmissionStatus::Rejected) {
    write_update(*result.update);
  }
  WriteExecutionFailure(output, result.runtime_diagnostic, result.execution, execution_prefix);
}

int RunRepl(const std::filesystem::path& directory, Streams streams) {
  auto& errors = streams.errors.get();
  const auto repl_path = directory / "__vela_repl__.vela";
  const auto options = compiler::ReadSourceConfiguration(repl_path, errors);
  if (!options) {
    return options.error().exit_code;
  }
  compiler::DevelopmentOptions development;
  development.diagnostics = options->diagnostics;
  development.imports = options->imports;
  const auto entry = PathText(directory / "__vela_repl_host__.vela");
  auto created = compiler::DevelopmentSession::Create(entry, {}, std::move(development));
  if (!created) {
    WriteDiagnostics(errors, created.error());
    return kSourceErrorExitCode;
  }
  auto& session = **created;
  session.isolate().SetOutput(streams.output.get());
  compiler::SourceUpdate update{
      .changes = {{.path = entry, .text = "func main(): void {}"}},
      .added_roots = {},
  };
  const auto loaded = LoadReplSession(session, std::move(update));
  if (!loaded || loaded->status != compiler::DevelopmentStatus::Accepted) {
    const auto& failure = loaded ? *loaded : loaded.error();
    errors << "vela: cannot initialize REPL: " << failure.message << '\n';
    return kSourceErrorExitCode;
  }
  compiler::DevelopmentRepl repl(session, PathText(repl_path));
  return ReadSubmissions(session, repl, streams);
}

}  // namespace vela::tooling
