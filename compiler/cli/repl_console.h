#pragma once

#include <expected>
#include <filesystem>
#include <iosfwd>
#include <string_view>

#include <absl/functional/function_ref.h>

#include "base/streams.h"
#include "compiler/development/development_repl.h"
#include "compiler/development/development_session.h"
#include "compiler/development/source_session.h"

namespace vela::tooling {

class CompilationProgressDisplay;

[[nodiscard]] std::expected<compiler::DevelopmentResult, compiler::DevelopmentResult>
LoadReplSession(compiler::DevelopmentSession& session,
                compiler::SourceUpdate update,
                CompilationProgressDisplay* progress = nullptr);
void WriteReplSubmission(std::ostream& output,
                         const compiler::DevelopmentSubmission& result,
                         std::string_view execution_prefix,
                         absl::FunctionRef<void(const compiler::DevelopmentResult&)> write_update);
[[nodiscard]] int RunRepl(const std::filesystem::path& directory, Streams streams);

}  // namespace vela::tooling
