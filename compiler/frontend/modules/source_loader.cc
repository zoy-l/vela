#include "compiler/frontend/modules/source_loader.h"
#include <array>
#include <chrono>
#include "base/reflection.h"

#include <cstddef>
#include <cstdint>
#include <expected>
#include <filesystem>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>
#include <vector>

#include <absl/container/flat_hash_map.h>
#include <absl/container/flat_hash_set.h>

#include "base/file.h"
#include "base/path.h"
#include "compiler/frontend/builtins/sdk_modules.h"
#include "compiler/frontend/builtins/standard_environment.h"
#include "compiler/frontend/diagnostic.h"
#include "compiler/frontend/modules/module_binding.h"
#include "compiler/frontend/modules/native_binding_source.h"
#include "compiler/frontend/modules/source_file.h"
#include "compiler/frontend/modules/source_progress.h"
#include "compiler/frontend/syntax/ast.h"
#include "compiler/frontend/syntax/ast_clone.h"
#include "compiler/frontend/syntax/parser.h"

namespace vela::frontend {
namespace {

using Clock = std::chrono::steady_clock;

enum class SourceOrigin : std::uint8_t { Files, Memory };
// 单次加载直接转移 AST；跨根或会话缓存保留未绑定模板，每个绑定上下文独立克隆。
enum class SyntaxRetention : std::uint8_t { Transfer, Cache, Capture };

const std::array<std::string, 1> kEditorStandardNames{std::string(reflection::kTypeInfoName)};

std::span<const std::string> RetainedStandardNames(SourceLoadMode mode) {
  return mode == SourceLoadMode::Compilation ? std::span<const std::string>{}
                                             : std::span(kEditorStandardNames);
}

ParsedSource InstantiateParsedSource(const ParsedSource& source, std::uint32_t source_id) {
  return {
      .source = source.source,
      .program = CloneProgram(source.program, {.source_id = source_id}),
      .diagnostics = source.diagnostics,
  };
}

struct ResolvedPath final {
  std::filesystem::path canonical;
  std::string requested_key;
};

using Overlays = absl::flat_hash_map<std::string, std::string_view>;
using Resolutions = absl::flat_hash_map<std::string, std::string>;

std::vector<FileResolution> FlattenResolutions(Resolutions resolutions) {
  std::vector<FileResolution> result;
  result.reserve(resolutions.size());
  for (auto& [requested, canonical] : resolutions) {
    result.push_back({.requested_path = requested, .canonical_path = std::move(canonical)});
  }
  return result;
}

template <class Normalize>
Diagnostics RegisterOverlays(std::span<const SourceInput> inputs,
                             Overlays& overlays,
                             Normalize normalize) {
  Diagnostics diagnostics;
  for (const auto& input : inputs) {
    std::string message;
    auto kind = DiagnosticKind::Source;
    if (IsStandardSourcePath(input.path) || input.path.starts_with(kSdkSourcePrefix)) {
      message = "embedded sources cannot be overridden";
    } else if (const auto path = normalize(Utf8Path(input.path)); !path) {
      message = path.error();
      kind = DiagnosticKind::Io;
    } else if (!overlays.emplace(PathText(path->canonical), input.text).second) {
      message = "duplicate module source path";
    }
    if (!message.empty()) {
      diagnostics.push_back({
          .location = {},
          .message = std::move(message),
          .source_path = std::string(input.path),
          .kind = kind,
      });
    }
  }
  return diagnostics;
}

std::expected<std::string, std::string> ReadSourceText(const std::filesystem::path& path,
                                                       std::optional<std::string_view> overlay,
                                                       SourceOrigin origin = SourceOrigin::Files) {
  if (overlay) {
    if (origin == SourceOrigin::Files) {
      if (auto result = VerifyNativeBindingSource(path, *overlay); !result) {
        return std::unexpected(result.error());
      }
    }
    return std::string(*overlay);
  }
  auto source = ReadTextFile(path);
  if (!source) {
    return std::unexpected(source.error());
  }
  if (auto result = VerifyNativeBindingSource(path, *source, BindingSourceRead::Disk); !result) {
    return std::unexpected(result.error());
  }
  return source;
}

ModulePaths::const_iterator FindImportPrefix(std::string_view imported,
                                             const ModulePaths& imports) {
  for (auto end = imported.size(); end != 0;) {
    const auto slash = imported.rfind('/', end - 1);
    if (slash == std::string_view::npos) {
      break;
    }
    if (const auto found = imports.find(imported.substr(0, slash + 1)); found != imports.end()) {
      return found;
    }
    end = slash;
  }
  return imports.end();
}

std::expected<ResolvedPath, std::string> ResolveFilePath(const std::filesystem::path& path,
                                                         ModuleCache& cache) {
  std::error_code error;
  const auto requested = std::filesystem::absolute(path, error);
  if (error) {
    return std::unexpected("cannot identify source path: " + error.message());
  }
  auto requested_key = PathText(requested.lexically_normal());
  if (const auto found = cache.resolutions.find(requested_key); found != cache.resolutions.end()) {
    return ResolvedPath{
        .canonical = Utf8Path(found->second),
        .requested_key = std::move(requested_key),
    };
  }
  auto canonical = std::filesystem::weakly_canonical(requested, error);
  if (error) {
    return std::unexpected("cannot resolve source path: " + error.message());
  }
  cache.resolutions.emplace(requested_key, PathText(canonical));
  return ResolvedPath{.canonical = std::move(canonical), .requested_key = std::move(requested_key)};
}

std::expected<std::shared_ptr<const ParsedSource>, std::string> ReadCachedSource(
    const std::filesystem::path& path,
    const std::string& key,
    std::optional<std::string_view> overlay,
    ModuleCache& cache,
    SourceOrigin origin = SourceOrigin::Files) {
  const auto cached = cache.sources.find(key);
  if (cached != cache.sources.end() && (!overlay || cached->second->source->text == *overlay)) {
    if (origin == SourceOrigin::Files) {
      if (auto result = VerifyNativeBindingSource(path, cached->second->source->text); !result) {
        return std::unexpected(result.error());
      }
    }
    return cached->second;
  }
  auto text = ReadSourceText(path, overlay, origin);
  if (!text) {
    return std::unexpected(text.error());
  }
  auto parsed = std::make_shared<const ParsedSource>(ParseSourceSnapshot(std::move(*text)));
  cache.sources.insert_or_assign(key, parsed);
  return parsed;
}

class SourceLoader final {
 public:
  SourceLoader(SourceOrigin origin,
               std::span<const SourceInput> inputs,
               ModuleCache& cache,
               SyntaxRetention retention,
               SourceLoadMode mode = SourceLoadMode::Compilation,
               std::span<const ReflectionSelection> reflection = {},
               const ModuleCache* accepted = nullptr)
      : origin_(origin),
        mode_(mode),
        retention_(retention),
        cache_(&cache),
        accepted_(accepted),
        reflection_(reflection) {
    graph_.diagnostics =
        RegisterOverlays(inputs, overlays_, [this](const auto& path) { return Normalize(path); });
  }

  ModuleGraph Run(std::string_view entry);
  ModuleGraph Run(std::span<const std::string> roots);
  CapturedSources Capture(std::span<const std::string> roots);
  CapturedSources CapturePrepared(std::string_view path,
                                  std::shared_ptr<const ParsedSource> source);

 private:
  enum class Role : std::uint8_t { Root, Dependency };

  [[nodiscard]] bool IsCapture() const { return retention_ == SyntaxRetention::Capture; }
  [[nodiscard]] std::expected<ResolvedPath, std::string> Normalize(
      const std::filesystem::path& path) const;
  [[nodiscard]] std::optional<ResolvedPath> Resolve(const std::filesystem::path& path,
                                                    SourceLocation location,
                                                    const std::string& importer);
  void LoadRoots(std::span<const std::string> roots);
  std::optional<std::uint32_t> Load(const std::filesystem::path& file,
                                    SourceLocation location,
                                    const std::string& importer,
                                    Role role = Role::Root);
  std::optional<std::uint32_t> LoadSdk(std::string_view identity,
                                       SourceLocation location,
                                       const std::string& importer);
  [[nodiscard]] const ParsedSource* AcceptedDependency(const std::string& key, Role role) const;
  void FollowImports();
  std::vector<std::uint32_t> LoadImports(std::size_t index,
                                         std::span<const Program::Import> imports);
  void AddCapturedSource(const std::string& key, std::shared_ptr<const ParsedSource> source);
  std::optional<std::uint32_t> AddModule(const std::string& key,
                                         ParsedSource source,
                                         Clock::time_point started);
  void AddSource(const std::string& key, const ParsedSource& source, std::uint32_t source_id);
  void Error(SourceLocation location,
             const std::string& path,
             std::string message,
             DiagnosticKind kind = DiagnosticKind::Source);
  ModuleGraph FinishGraph();
  CapturedSources FinishCapture();

  SourceOrigin origin_;
  SourceLoadMode mode_;
  SyntaxRetention retention_;
  ModuleCache* cache_;
  const ModuleCache* accepted_;
  std::span<const ReflectionSelection> reflection_;
  Overlays overlays_;
  absl::flat_hash_map<std::string, std::optional<std::uint32_t>> ids_;
  std::vector<std::shared_ptr<const ParsedSource>> captured_;
  Resolutions resolutions_;
  ModuleGraph graph_;
};

void SourceLoader::Error(SourceLocation location,
                         const std::string& path,
                         std::string message,
                         DiagnosticKind kind) {
  graph_.diagnostics.push_back(
      {.location = location, .message = std::move(message), .source_path = path, .kind = kind});
}

std::expected<ResolvedPath, std::string> SourceLoader::Normalize(
    const std::filesystem::path& path) const {
  if (origin_ == SourceOrigin::Memory) {
    return ResolvedPath{.canonical = path.lexically_normal(), .requested_key = {}};
  }
  return ResolveFilePath(path, *cache_);
}

std::optional<ResolvedPath> SourceLoader::Resolve(const std::filesystem::path& path,
                                                  SourceLocation location,
                                                  const std::string& importer) {
  auto resolved = Normalize(path);
  if (!resolved) {
    Error(location, importer, resolved.error(), DiagnosticKind::Io);
    return std::nullopt;
  }
  if (origin_ == SourceOrigin::Files) {
    resolutions_.try_emplace(std::move(resolved->requested_key), PathText(resolved->canonical));
  }
  return std::move(*resolved);
}

const ParsedSource* SourceLoader::AcceptedDependency(const std::string& key, Role role) const {
  if (role == Role::Root || accepted_ == nullptr) {
    return nullptr;
  }
  const auto known = accepted_->sources.find(key);
  return known == accepted_->sources.end() ? nullptr : known->second.get();
}

std::optional<std::uint32_t> SourceLoader::Load(const std::filesystem::path& file,
                                                SourceLocation location,
                                                const std::string& importer,
                                                Role role) {
  const auto started = Clock::now();
  if (!IsCapture()) {
    const auto supplied = PathText(file);
    if (supplied.starts_with(kSdkSourcePrefix)) {
      return LoadSdk(supplied, location, importer);
    }
  }
  const auto resolved = Resolve(file, location, importer);
  if (!resolved) {
    return std::nullopt;
  }
  const auto key = PathText(resolved->canonical);
  if (const auto found = ids_.find(key); found != ids_.end()) {
    return found->second;
  }
  const auto overlay = overlays_.find(key);
  const auto supplied =
      overlay == overlays_.end() ? std::nullopt : std::optional<std::string_view>(overlay->second);
  if (origin_ == SourceOrigin::Memory && !supplied) {
    Error(location, importer, "source module was not supplied: '" + key + "'");
    return std::nullopt;
  }
  const auto kind = origin_ == SourceOrigin::Files ? DiagnosticKind::Io : DiagnosticKind::Source;
  const auto source_id = static_cast<std::uint32_t>(graph_.modules.size());
  // 补全占位符仅用于本次入口绑定，依赖继续共享真实源码的解析缓存。
  const auto transient = role == Role::Root && mode_ == SourceLoadMode::Completion && supplied;
  if (retention_ == SyntaxRetention::Transfer || transient) {
    auto text = ReadSourceText(resolved->canonical, supplied, origin_);
    if (!text) {
      Error(location, importer, text.error(), kind);
      return std::nullopt;
    }
    return AddModule(key, ParseSourceSnapshot(std::move(*text), source_id), started);
  }

  const auto* accepted = AcceptedDependency(key, role);
  if (IsCapture()) {
    ids_.try_emplace(key, std::nullopt);
    if (accepted != nullptr && !supplied) {
      const auto cached = cache_->sources.find(key);
      // 已接纳的不可变依赖在捕获边界验证，保留原快照直到收到文件变化。
      if (cached != cache_->sources.end() && cached->second.get() == accepted) {
        return std::nullopt;
      }
    }
  }
  auto source = ReadCachedSource(resolved->canonical, key, supplied, *cache_, origin_);
  if (!source) {
    Error(location, importer, source.error(), kind);
    return std::nullopt;
  }
  if (!IsCapture()) {
    return AddModule(key, InstantiateParsedSource(**source, source_id), started);
  }
  if (source->get() != accepted) {
    AddCapturedSource(key, std::move(*source));
  }
  return std::nullopt;
}

void SourceLoader::AddSource(const std::string& key,
                             const ParsedSource& source,
                             std::uint32_t source_id) {
  const auto& snapshot = source.source;
  graph_.sources.push_back({.path = key, .text = snapshot->text, .syntax = snapshot});
  auto& diagnostics =
      mode_ == SourceLoadMode::Compilation ? graph_.diagnostics : graph_.syntax_diagnostics;
  for (auto diagnostic : source.diagnostics) {
    diagnostic.location.source_id = source_id;
    diagnostic.source_path = key;
    diagnostics.push_back(std::move(diagnostic));
  }
}

void SourceLoader::AddCapturedSource(const std::string& key,
                                     std::shared_ptr<const ParsedSource> source) {
  AddSource(key, *source, static_cast<std::uint32_t>(graph_.sources.size()));
  captured_.push_back(std::move(source));
}

std::optional<std::uint32_t> SourceLoader::AddModule(const std::string& key,
                                                     ParsedSource source,
                                                     Clock::time_point started) {
  const auto source_id = static_cast<std::uint32_t>(graph_.modules.size());
  AddSource(key, source, source_id);
  if (mode_ == SourceLoadMode::Compilation && !source.diagnostics.empty()) {
    return std::nullopt;
  }
  ids_.emplace(key, source_id);
  auto& bindings = cache_->binding_ids;
  const auto binding = bindings.try_emplace(key, static_cast<std::uint32_t>(bindings.size()));
  graph_.modules.push_back({
      .program = std::move(source.program),
      .dependencies = {},
      .binding_id = binding.first->second,
      .elapsed = Clock::now() - started,
  });
  return source_id;
}

std::vector<std::uint32_t> SourceLoader::LoadImports(std::size_t index,
                                                     std::span<const Program::Import> imports) {
  const auto path = graph_.sources.at(index).path;
  const auto importer = Utf8Path(path);
  std::vector<std::uint32_t> dependencies;
  for (const auto& imported : imports) {
    auto location = imported.location;
    location.source_id = static_cast<std::uint32_t>(index);
    if (imported.path.starts_with(kSdkSourcePrefix)) {
      if (const auto dependency = LoadSdk(imported.path, location, path)) {
        dependencies.push_back(*dependency);
      }
    } else {
      const auto imported_path = ResolveImportPath(importer, imported.path, cache_->imports);
      if (!imported_path) {
        Error(location, path, imported_path.error());
        break;
      }
      if (const auto dependency = Load(*imported_path, location, path, Role::Dependency)) {
        dependencies.push_back(*dependency);
      }
    }
    if (!graph_.diagnostics.empty()) {
      break;
    }
  }
  return dependencies;
}

void SourceLoader::FollowImports() {
  for (std::size_t index = 0; index < graph_.sources.size() && graph_.diagnostics.empty();
       ++index) {
    // 加载可能扩张模块和捕获模板向量，遍历期间由局部变量持有导入指令。
    if (IsCapture()) {
      const auto source = captured_.at(index);
      static_cast<void>(LoadImports(index, source->program.imports));
    } else {
      auto imports = std::move(graph_.modules.at(index).program.imports);
      auto dependencies = LoadImports(index, imports);
      auto& module = graph_.modules.at(index);
      module.program.imports = std::move(imports);
      module.dependencies = std::move(dependencies);
    }
  }
  graph_.file_resolutions = FlattenResolutions(std::move(resolutions_));
}

std::optional<std::uint32_t> SourceLoader::LoadSdk(std::string_view identity,
                                                   SourceLocation location,
                                                   const std::string& importer) {
  const auto started = Clock::now();
  const std::string key(identity);
  if (const auto found = ids_.find(key); found != ids_.end()) {
    return found->second;
  }
  const auto text = SdkModuleSource(identity);
  if (!text) {
    Error(location, importer, "unknown SDK module '" + key + "'");
    return std::nullopt;
  }
  if (IsCapture()) {
    return std::nullopt;
  }
  auto& sources = cache_->sources;
  auto cached = sources.find(key);
  if (cached == sources.end()) {
    auto parsed = ParseSourceSnapshot(std::string(*text));
    BindSdkDeclarations(parsed.program);
    cached = sources.emplace(key, std::make_shared<const ParsedSource>(std::move(parsed))).first;
  }
  const auto source_id = static_cast<std::uint32_t>(graph_.modules.size());
  return AddModule(key, InstantiateParsedSource(*cached->second, source_id), started);
}

void SourceLoader::LoadRoots(std::span<const std::string> roots) {
  for (const auto& root : roots) {
    static_cast<void>(Load(Utf8Path(root), {}, root));
  }
}

ModuleGraph SourceLoader::Run(std::string_view entry) {
  if (graph_.diagnostics.empty()) {
    const auto path = Utf8Path(entry);
    std::error_code error;
    if (origin_ == SourceOrigin::Files && std::filesystem::is_directory(path, error)) {
      Error({}, std::string(entry), "source path must name a file");
    } else {
      static_cast<void>(Load(path, {}, std::string(entry)));
    }
  }
  return FinishGraph();
}

ModuleGraph SourceLoader::Run(std::span<const std::string> roots) {
  LoadRoots(roots);
  return FinishGraph();
}

ModuleGraph SourceLoader::FinishGraph() {
  for (const auto& selection : reflection_) {
    if (IsStandardSourcePath(selection.module)) {
      graph_.standard_reflection.push_back(selection);
      continue;
    }
    const auto index = Load(Utf8Path(selection.module), selection.location, selection.source_path);
    if (index) {
      auto bound = selection;
      bound.module = graph_.sources.at(*index).path;
      graph_.modules.at(*index).program.reflection.push_back(std::move(bound));
    }
  }
  FollowImports();
  return std::move(graph_);
}

CapturedSources SourceLoader::Capture(std::span<const std::string> roots) {
  LoadRoots(roots);
  return FinishCapture();
}

CapturedSources SourceLoader::CapturePrepared(std::string_view path,
                                              std::shared_ptr<const ParsedSource> source) {
  if (const auto resolved = Resolve(Utf8Path(path), {}, std::string(path))) {
    const auto key = PathText(resolved->canonical);
    cache_->sources.insert_or_assign(key, source);
    ids_.try_emplace(key, std::nullopt);
    AddCapturedSource(key, std::move(source));
  }
  return FinishCapture();
}

CapturedSources SourceLoader::FinishCapture() {
  FollowImports();
  return {
      .sources = std::move(graph_.sources),
      .file_resolutions = std::move(graph_.file_resolutions),
      .diagnostics = std::move(graph_.diagnostics),
  };
}

class StandardRequirements final {
 public:
  explicit StandardRequirements(std::vector<std::string>& names)
      : names_(&names), included_(names.begin(), names.end()) {}

  void Include(std::string_view name) {
    if (included_.emplace(name).second) {
      names_->emplace_back(name);
    }
  }
  void IncludeType(const TypeName& type) {
    if (IsStandardName(type.name)) {
      Include(type.name);
    }
    for (const auto& argument : type.arguments) {
      IncludeType(argument);
    }
  }

 private:
  std::vector<std::string>* names_;
  absl::flat_hash_set<std::string> included_;
};

void IncludeStandardRequirements(ParseResult& result,
                                 std::span<ReflectionSelection> selections,
                                 std::span<const std::string> retained) {
  auto& program = result.program;
  StandardRequirements names(program.standard_names);
  for (const auto& source : program.sources) {
    for (const auto& name : source.syntax->standard_names) {
      names.Include(name);
    }
  }
  for (const auto& name : retained) {
    names.Include(name);
  }
  for (auto& selection : selections) {
    const auto name = selection.module.substr(kStandardSourcePrefix.size());
    if (!IsStandardName(name)) {
      result.diagnostics.push_back({
          .location = selection.location,
          .message = "unknown standard reflection module",
          .source_path = selection.source_path,
      });
      continue;
    }
    names.Include(name);
    program.reflection.push_back(std::move(selection));
  }
  for (const auto& selection : program.reflection) {
    ForEachReflectionType(selection, [&](const TypeName& type) { names.IncludeType(type); });
  }
}

void BindReflectionSources(Program& program) {
  absl::flat_hash_map<std::string, std::uint32_t> diagnostic_sources;
  for (std::size_t index = 0; index < program.sources.size(); ++index) {
    diagnostic_sources.emplace(program.sources[index].path, static_cast<std::uint32_t>(index));
  }
  for (auto& selection : program.reflection) {
    if (selection.source_path.empty()) {
      selection.source_path = selection.module;
    }
    const auto source_id = static_cast<std::uint32_t>(program.sources.size());
    const auto [entry, inserted] = diagnostic_sources.try_emplace(selection.source_path, source_id);
    if (inserted) {
      const auto& snapshot = selection.source;
      program.sources.push_back({
          .path = selection.source_path,
          .text = snapshot->text,
          .syntax = snapshot,
          .kind = SourceFileKind::Diagnostic,
      });
    }
    const auto diagnostic_source = entry->second;
    ForEachReflectionType(selection, [&](TypeName& type) { type.SetSourceId(diagnostic_source); });
    selection.location.source_id = diagnostic_source;
    for (auto& member : selection.members) {
      member.location.source_id = diagnostic_source;
    }
  }
}

}  // namespace

bool IsFileModule(std::string_view module) {
  return !module.starts_with(kSdkSourcePrefix) && !IsStandardSourcePath(module);
}

CapturedSources CaptureSourceFiles(std::span<const std::string> roots,
                                   ModuleCache& cache,
                                   std::span<const SourceInput> overlays,
                                   const ModuleCache* accepted) {
  return SourceLoader(SourceOrigin::Files, overlays, cache, SyntaxRetention::Capture,
                      SourceLoadMode::Compilation, {}, accepted)
      .Capture(roots);
}

CapturedSources CapturePreparedSourceFiles(std::string_view path,
                                           std::shared_ptr<const ParsedSource> source,
                                           ModuleCache& cache,
                                           const ModuleCache* accepted) {
  return SourceLoader(SourceOrigin::Files, {}, cache, SyntaxRetention::Capture,
                      SourceLoadMode::Compilation, {}, accepted)
      .CapturePrepared(path, std::move(source));
}

ModuleGraph LoadModuleGraph(std::string_view path, const ModulePaths& imports) {
  ModuleCache cache;
  cache.imports = imports;
  return SourceLoader(SourceOrigin::Files, {}, cache, SyntaxRetention::Transfer).Run(path);
}

ParseResult BindModuleGraph(ModuleGraph graph,
                            std::span<const std::string> retained_standard_names,
                            const SourceProgressCallback& progress) {
  if (!graph.diagnostics.empty()) {
    Program failed;
    failed.sources = std::move(graph.sources);
    return {.program = std::move(failed), .diagnostics = std::move(graph.diagnostics)};
  }
  auto result = BindModules(std::move(graph.modules), std::move(graph.sources), progress);
  IncludeStandardRequirements(result, graph.standard_reflection, retained_standard_names);
  BindReflectionSources(result.program);
  for (auto& diagnostic : AddStandardEnvironment(result.program)) {
    result.diagnostics.push_back(std::move(diagnostic));
  }
  for (auto& diagnostic : graph.syntax_diagnostics) {
    result.diagnostics.push_back(std::move(diagnostic));
  }
  result.program.file_resolutions = std::move(graph.file_resolutions);
  return result;
}

std::expected<std::filesystem::path, std::string> ResolveImportPath(
    const std::filesystem::path& importer,
    std::string_view imported,
    const ModulePaths& imports) {
  if (const auto found = imports.find(imported);
      found != imports.end() && !imported.ends_with('/')) {
    return Utf8Path(found->second);
  }
  const auto prefix = FindImportPrefix(imported, imports);
  const bool mapped = prefix != imports.end();
  auto path = Utf8Path(mapped ? imported.substr(prefix->first.size()) : imported);
  if (mapped) {
    path = path.lexically_normal();
    if (!path.has_filename() || path.has_root_path() || *path.begin() == ".." || path == ".") {
      return std::unexpected("directory import must name a file within the mapped directory");
    }
  } else if (imported.contains(':') && !path.is_absolute()) {
    return std::unexpected("unsupported module import scheme");
  }
  if (!path.has_extension()) {
    path.replace_extension(".vela");
  }
  const auto directory = mapped ? Utf8Path(prefix->second) : importer.parent_path();
  return (directory / path).lexically_normal();
}

ParseResult LoadProgram(std::string_view path,
                        std::span<const SourceInput> overlays,
                        SourceLoadMode mode,
                        std::span<const ReflectionSelection> reflection,
                        const ModulePaths& imports,
                        const SourceProgressCallback& progress) {
  ModuleCache cache;
  cache.imports = imports;
  return BindModuleGraph(SourceLoader(SourceOrigin::Files, overlays, cache,
                                      SyntaxRetention::Transfer, mode, reflection)
                             .Run(path),
                         RetainedStandardNames(mode), progress);
}

ParseResult LoadProgram(std::string_view path,
                        ModuleCache& cache,
                        std::span<const SourceInput> overlays,
                        SourceLoadMode mode,
                        const SourceProgressCallback& progress) {
  return BindModuleGraph(
      SourceLoader(SourceOrigin::Files, overlays, cache, SyntaxRetention::Cache, mode).Run(path),
      RetainedStandardNames(mode), progress);
}

ParseResult LoadSources(std::span<const SourceInput> sources,
                        std::string_view entry,
                        std::span<const ReflectionSelection> reflection,
                        const ModulePaths& imports,
                        const SourceProgressCallback& progress) {
  ModuleCache cache;
  cache.imports = imports;
  return BindModuleGraph(
      SourceLoader(SourceOrigin::Memory, sources, cache, SyntaxRetention::Transfer,
                   SourceLoadMode::Compilation, reflection)
          .Run(entry),
      {}, progress);
}

ParseResult LoadSources(std::span<const SourceInput> sources,
                        std::span<const std::string> roots,
                        ModuleCache& cache,
                        std::span<const std::string> retained_standard_names,
                        std::span<const ReflectionSelection> reflection,
                        const SourceProgressCallback& progress) {
  return BindModuleGraph(SourceLoader(SourceOrigin::Memory, sources, cache, SyntaxRetention::Cache,
                                      SourceLoadMode::Compilation, reflection)
                             .Run(roots),
                         retained_standard_names, progress);
}

}  // namespace vela::frontend
