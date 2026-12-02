#pragma once

#include <absl/container/flat_hash_map.h>
#include <cstdint>
#include <filesystem>
#include <memory>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "compiler/frontend/diagnostic.h"
#include "compiler/frontend/modules/module_binding.h"
#include "compiler/frontend/modules/source_file.h"
#include "compiler/frontend/modules/source_progress.h"
#include "compiler/frontend/syntax/ast.h"
#include "compiler/frontend/syntax/parser.h"

namespace vela::frontend {

[[nodiscard]] bool IsFileModule(std::string_view module);

struct SourceInput final {
  std::string_view path;
  std::string_view text;
};

// 编辑器消费生产 parser 保留的完整声明，同时保留诊断；编译入口始终拒绝语法错误。
enum class SourceLoadMode : std::uint8_t { Compilation, Editor, Completion };

using ModulePaths = absl::flat_hash_map<std::string, std::string>;

// 会话拥有的已接纳模块快照；调用方在编译成功后才提交工作副本。
struct ModuleCache final {
  ModulePaths imports;
  absl::flat_hash_map<std::string, std::shared_ptr<const ParsedSource>> sources;
  absl::flat_hash_map<std::string, std::string> resolutions;
  absl::flat_hash_map<std::string, std::uint32_t> binding_ids;
};

// 解析阶段拥有未绑定的模块树；消费后转移给绑定阶段，不复制节点。
struct ModuleGraph final {
  std::vector<SourceModule> modules;
  std::vector<SourceFile> sources;
  std::vector<FileResolution> file_resolutions;
  Diagnostics diagnostics;
  Diagnostics syntax_diagnostics;
  std::vector<ReflectionSelection> standard_reflection;
};

struct CapturedSources final {
  std::vector<SourceFile> sources;
  std::vector<FileResolution> file_resolutions;
  Diagnostics diagnostics;
};

// 文件捕获保留不可变文本与解析模板，不克隆或绑定 AST。已接纳的依赖构成增量边界；
// accepted 为空时完整遍历文件依赖，供初次加载、显式重新捕获和事件溢出后的同步使用。
[[nodiscard]] CapturedSources CaptureSourceFiles(std::span<const std::string> roots,
                                                 ModuleCache& cache,
                                                 std::span<const SourceInput> overlays,
                                                 const ModuleCache* accepted = nullptr);

// 已解析的根来自内存；路径只定义模块身份和相对导入基址，磁盘依赖仍通过文件边界验证。
[[nodiscard]] CapturedSources CapturePreparedSourceFiles(std::string_view path,
                                                         std::shared_ptr<const ParsedSource> source,
                                                         ModuleCache& cache,
                                                         const ModuleCache* accepted = nullptr);

[[nodiscard]] ModuleGraph LoadModuleGraph(std::string_view path, const ModulePaths& imports = {});
[[nodiscard]] ParseResult BindModuleGraph(ModuleGraph graph,
                                          std::span<const std::string> retained_standard_names = {},
                                          const SourceProgressCallback& progress = {});

// 无扩展名的导入直接映射到 .vela 文件，不探测无后缀文件或目录入口。
[[nodiscard]] std::filesystem::path ResolveImportPath(const std::filesystem::path& importer,
                                                      std::filesystem::path imported,
                                                      const ModulePaths& imports = {});

// 路径使用 UTF-8；覆盖内容只在加载期间借用，可用于编辑器未保存的模块。
[[nodiscard]] ParseResult LoadProgram(std::string_view path,
                                      std::span<const SourceInput> overlays = {},
                                      SourceLoadMode mode = SourceLoadMode::Compilation,
                                      std::span<const ReflectionSelection> reflection = {},
                                      const ModulePaths& imports = {},
                                      const SourceProgressCallback& progress = {});
// 一批根模块共享不可变解析快照；编辑变化由新的 cache 批次隔离。
[[nodiscard]] ParseResult LoadProgram(std::string_view path,
                                      ModuleCache& cache,
                                      std::span<const SourceInput> overlays,
                                      SourceLoadMode mode = SourceLoadMode::Compilation,
                                      const SourceProgressCallback& progress = {});
// 内存模块只从给定输入解析依赖，不隐式读取磁盘；entry 的模块编号为零。
[[nodiscard]] ParseResult LoadSources(std::span<const SourceInput> sources,
                                      std::string_view entry,
                                      std::span<const ReflectionSelection> reflection = {},
                                      const ModulePaths& imports = {},
                                      const SourceProgressCallback& progress = {});
[[nodiscard]] ParseResult LoadSources(std::span<const SourceInput> sources,
                                      std::span<const std::string> roots,
                                      ModuleCache& cache,
                                      std::span<const std::string> retained_standard_names = {},
                                      std::span<const ReflectionSelection> reflection = {},
                                      const SourceProgressCallback& progress = {});

}  // namespace vela::frontend
