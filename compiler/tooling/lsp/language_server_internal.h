#pragma once

#include <cstddef>
#include <cstdint>
#include <expected>
#include <iosfwd>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include <absl/container/flat_hash_map.h>
#include <absl/container/flat_hash_set.h>
#include <yyjson.h>

#include "base/json.h"
#include "base/streams.h"
#include "compiler/frontend/diagnostic.h"
#include "compiler/frontend/modules/source_loader.h"
#include "compiler/project/project_config.h"
#include "compiler/tooling/semantic/semantic_index.h"
#include "compiler/tooling/semantic/semantic_references.h"
#include "compiler/tooling/source_text.h"

namespace vela::tooling::internal {

namespace protocol {
inline constexpr std::int64_t kParseError = -32700;
inline constexpr std::int64_t kInvalidRequest = -32600;
inline constexpr std::int64_t kMethodNotFound = -32601;
inline constexpr std::int64_t kInvalidParams = -32602;
inline constexpr std::int64_t kNotInitialized = -32002;
inline constexpr std::int64_t kRequestFailed = -32803;
inline constexpr std::string_view kJsonRpc = "jsonrpc";
inline constexpr std::string_view kId = "id";
inline constexpr std::string_view kMethod = "method";
inline constexpr std::string_view kParams = "params";
inline constexpr std::string_view kResult = "result";
inline constexpr std::string_view kTextDocument = "textDocument";
inline constexpr std::string_view kUri = "uri";
inline constexpr std::string_view kVersion = "version";
inline constexpr std::string_view kText = "text";
inline constexpr std::string_view kRange = "range";
inline constexpr std::string_view kStart = "start";
inline constexpr std::string_view kEnd = "end";
inline constexpr std::string_view kLine = "line";
inline constexpr std::string_view kCharacter = "character";
inline constexpr std::string_view kDiagnostics = "diagnostics";
inline constexpr std::string_view kPosition = "position";
inline constexpr std::string_view kNewName = "newName";
inline constexpr std::string_view kNewText = "newText";
inline constexpr std::string_view kContentChanges = "contentChanges";
inline constexpr std::string_view kSeverity = "severity";
inline constexpr std::string_view kCode = "code";
inline constexpr std::string_view kTags = "tags";
inline constexpr std::string_view kSource = "source";
inline constexpr std::string_view kMessage = "message";
inline constexpr std::string_view kSdkSource = "vela/sdkSource";
}  // namespace protocol

[[nodiscard]] std::optional<std::string_view> JsonText(const yyjson_val* value);
[[nodiscard]] std::optional<std::int64_t> JsonInteger(const yyjson_val* value);
[[nodiscard]] std::expected<TextPosition, std::string> ReadTextPosition(const yyjson_val* value);
[[nodiscard]] yyjson_mut_val* JsonPosition(yyjson_mut_doc* document, TextPosition position);
[[nodiscard]] yyjson_mut_val* JsonLocation(yyjson_mut_doc* document, const Definition& location);
[[nodiscard]] yyjson_mut_val* JsonRange(yyjson_mut_doc* document, TextRange range);
[[nodiscard]] JsonOutput RpcMessage();

struct ServerDocument final {
  std::string path;
  SourceText source;
  std::int64_t version = 0;
};

struct RpcCall final {
  const yyjson_val* identity = nullptr;
  const yyjson_val* params = nullptr;
};

struct EditorDiagnostic final {
  TextRange range;
  std::string message;
  frontend::DiagnosticSeverity severity;
  frontend::DiagnosticCode code;
  bool operator==(const EditorDiagnostic&) const = default;
};

struct PublishedDiagnostics final {
  std::optional<std::int64_t> version;
  std::vector<EditorDiagnostic> diagnostics;
  bool operator==(const PublishedDiagnostics&) const = default;
};

using SemanticIndices = absl::flat_hash_map<std::string, SemanticIndex>;

template <typename ReadOverlays>
[[nodiscard]] SemanticIndex& GetOrCreateSemanticIndex(
    SemanticIndices& indices,
    std::string_view uri,
    std::string_view path,
    frontend::ModuleCache& modules,
    ReadOverlays read_overlays,
    compiler::SourceConfigurationCache& configurations,
    frontend::SourceLoadMode mode = frontend::SourceLoadMode::Editor) {
  const auto found = indices.find(uri);
  if (found != indices.end()) {
    return found->second;
  }
  const auto overlays = read_overlays();
  return indices.try_emplace(std::string(uri), path, modules, overlays, &configurations, mode)
      .first->second;
}

class LanguageServer final {
 public:
  explicit LanguageServer(Streams streams)
      : input_(&streams.input.get()),
        output_(&streams.output.get()),
        errors_(&streams.errors.get()) {}
  int Run();

 private:
  enum class State : std::uint8_t { New, Initialized, Shutdown };
  enum class SymbolQuery : std::uint8_t {
    Completion,
    Definition,
    Hover,
    PrepareRename,
    Rename,
    References,
  };
  void Dispatch(const yyjson_val* request);
  void Initialize(RpcCall call);
  [[nodiscard]] std::expected<void, std::string> InitializeWorkspace(const yyjson_val* params);
  void Request(std::string_view method, RpcCall call);
  void Notification(std::string_view method, const yyjson_val* params);
  [[nodiscard]] static JsonOutput Response(const yyjson_val* request_id);
  void Error(const yyjson_val* request_id, std::int64_t code, std::string_view message);
  void Log(std::string_view message);
  void Send(const JsonOutput& message);
  void SendResult(const JsonOutput& response, yyjson_mut_val* result);
  [[nodiscard]] std::expected<void, std::string> Open(const yyjson_val* params);
  [[nodiscard]] std::expected<void, std::string> Change(const yyjson_val* params);
  [[nodiscard]] std::expected<void, std::string> Close(const yyjson_val* params);
  struct OpenedDocument final {
    std::string_view uri;
    const ServerDocument* document;
  };
  [[nodiscard]] std::optional<OpenedDocument> RequireDocument(RpcCall call);
  [[nodiscard]] std::vector<frontend::SourceInput> OverlaysFor(
      std::string_view uri,
      std::optional<std::string_view> text = std::nullopt) const;
  void Format(RpcCall call);
  void Query(RpcCall call, SymbolQuery query);
  void References(RpcCall call, const SemanticIndex& index, std::size_t offset);
  [[nodiscard]] std::expected<ReferenceIndex*, std::string> WorkspaceReferences();
  void Rename(RpcCall call, SemanticIndex& index, std::size_t offset);
  [[nodiscard]] std::vector<Completion> CompletionsFor(std::string_view uri,
                                                       const ServerDocument& opened,
                                                       std::size_t offset);
  void DocumentLinks(RpcCall call);
  void SdkSource(RpcCall call);
  void SemanticTokens(RpcCall call);
  SemanticIndex& IndexFor(std::string_view uri, const ServerDocument& opened);
  void PublishDiagnostics(std::optional<std::string_view> changed_path = std::nullopt);
  void ClearDiagnostics(std::string_view uri);

  std::istream* input_;
  std::ostream* output_;
  std::ostream* errors_;
  State state_ = State::New;
  PositionEncoding encoding_ = PositionEncoding::Utf16;
  absl::flat_hash_map<std::string, ServerDocument> documents_;
  absl::flat_hash_map<std::string, PublishedDiagnostics> published_;
  absl::flat_hash_map<std::string, SemanticIndex> semantic_indices_;
  std::vector<std::string> workspace_roots_;
  std::optional<ReferenceIndex> reference_index_;
  std::optional<absl::flat_hash_set<std::string>> workspace_sources_;
  compiler::SourceConfigurationCache configurations_;
  struct CompletionIndex final {
    std::string text;
    SemanticIndex index;
  };
  absl::flat_hash_map<std::string, CompletionIndex> completion_indices_;
  frontend::ModuleCache modules_;
  std::optional<int> exit_code_;
  std::optional<std::string> output_error_;
};

}  // namespace vela::tooling::internal
