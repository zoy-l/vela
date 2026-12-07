#include "compiler/development/source_session.h"
#include "compiler/development/reflection_changes.h"

#include <algorithm>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <expected>
#include <memory>
#include <mutex>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <tuple>
#include <utility>
#include <vector>

#include <absl/container/flat_hash_map.h>
#include <absl/container/flat_hash_set.h>
#include "compiler/frontend/syntax/ast.h"

#include "base/declaration.h"
#include "base/native_program_mode.h"
#include "base/path.h"
#include "compiler/frontend/builtins/sdk_modules.h"
#include "compiler/frontend/diagnostic.h"
#include "compiler/frontend/generics/specialization.h"
#include "compiler/frontend/modules/declaration_ids.h"
#include "compiler/frontend/modules/source_loader.h"
#include "compiler/frontend/modules/source_progress.h"
#include "compiler/frontend/typing/type_checker.h"
#include "compiler/ir/ir.h"
#include "compiler/ir/preparation.h"

namespace vela::compiler {
namespace {

SourceCandidateError SourceError(frontend::Diagnostics diagnostics) {
  return {
      .status = SourceCandidateStatus::SourceError,
      .diagnostics = std::move(diagnostics),
      .declaration = {},
  };
}

SourceCandidateError ContractError(DeclarationId declaration,
                                   const std::string& module,
                                   const std::string& name,
                                   const std::string& message) {
  return {
      .status = SourceCandidateStatus::RequiresReload,
      .diagnostics =
          {
              {
                  .location = {},
                  .message = name + ": " + message + "; Reload is required",
                  .source_path = module,
              },
          },
      .declaration = declaration,
  };
}

using OriginEntry = decltype(frontend::Program::origins)::value_type;

struct DeferredContract final {
  const ir::Declaration* previous;
  std::string owner;
  std::optional<std::size_t> member;
};

std::optional<SourceCandidateError> CheckSignature(const ir::Declaration& previous,
                                                   const frontend::DeclarationOrigin& origin,
                                                   std::optional<std::size_t> member) {
  if (previous.generic_signature == origin.SignatureFor(member)) {
    return std::nullopt;
  }
  return ContractError(
      previous.identity, origin.module_uri,
      member ? origin.name + '.' + origin.members[*member].name : origin.name,
      member ? "generic method signature changed" : "generic declaration signature changed");
}

std::optional<SourceCandidateError> CheckOrDeferSignature(const ir::Declaration& previous,
                                                          const OriginEntry& entry,
                                                          std::optional<std::size_t> member,
                                                          std::vector<DeferredContract>& deferred) {
  const auto& [name, origin] = entry;
  if (origin.SignatureFor(member)) {
    return CheckSignature(previous, origin, member);
  }
  // 类型检查会插入新的特化 origin；跨阶段只保留名称和成员序号。
  deferred.push_back({.previous = &previous, .owner = name, .member = member});
  return std::nullopt;
}

struct MemberContract final {
  const OriginEntry* owner;
  std::size_t index;
};
using MemberContracts =
    absl::flat_hash_map<std::tuple<DeclarationId, DeclarationKind, std::string_view>,
                        MemberContract>;

struct PreviousMemberContract final {
  const ir::Declaration* declaration;
  const frontend::DeclarationKey* key;
};

std::expected<void, SourceCandidateError> CheckMemberContracts(
    std::span<const PreviousMemberContract> previous,
    const MemberContracts& contracts,
    std::vector<DeferredContract>& deferred) {
  for (const auto& entry : previous) {
    const auto& key = *entry.key;
    const auto& declaration = *entry.declaration;
    const auto found = contracts.find({key.owner, key.kind, key.name});
    if (found == contracts.end()) {
      continue;
    }
    const auto& contract = found->second;
    const auto& origin = contract.owner->second;
    const auto& member = origin.members[contract.index];
    if (declaration.type_parameters != member.type_parameters) {
      return std::unexpected(ContractError(declaration.identity, origin.module_uri,
                                           origin.name + '.' + member.name,
                                           "generic method parameter list changed"));
    }
    if (auto error =
            CheckOrDeferSignature(declaration, *contract.owner, contract.index, deferred)) {
      return std::unexpected(std::move(*error));
    }
  }
  return {};
}

std::expected<std::vector<DeferredContract>, SourceCandidateError> CheckDeclarationContracts(
    const CompiledSourceSnapshot& previous,
    const frontend::Program& source) {
  using Key = std::tuple<std::string_view, DeclarationKind, std::string_view>;
  absl::flat_hash_map<Key, const OriginEntry*> origins;
  std::vector<DeferredContract> deferred;
  for (const auto& entry : source.origins) {
    const auto& origin = entry.second;
    if (origin.arguments.empty()) {
      origins.emplace(Key{origin.module_uri, origin.kind, origin.name}, &entry);
    }
  }
  MemberContracts members;
  std::vector<PreviousMemberContract> previous_members;
  const auto records = previous.identities.records();
  for (const auto& declaration : previous.program->declarations) {
    const auto& key = records[static_cast<std::size_t>(declaration.identity.value)].key;
    if (key.owner == DeclarationId{} || !key.arguments.empty()) {
      continue;
    }
    const auto& owner = records[static_cast<std::size_t>(key.owner.value)].key;
    if (owner.kind != DeclarationKind::Module) {
      previous_members.push_back({.declaration = &declaration, .key = &key});
      continue;
    }
    const auto found = origins.find(Key{owner.name, key.kind, key.name});
    const auto nominal = key.kind == DeclarationKind::Class ||
                         key.kind == DeclarationKind::Interface ||
                         key.kind == DeclarationKind::Enum;
    if (found == origins.end()) {
      if (nominal) {
        return std::unexpected(ContractError(declaration.identity, owner.name, key.name,
                                             "nominal type was deleted or changed kind"));
      }
      continue;
    }
    const auto& entry = *found->second;
    const auto& origin = entry.second;
    if (declaration.type_parameters !=
        frontend::DescribeTypeParameterContracts(origin.type_parameters, source.origins)) {
      return std::unexpected(ContractError(declaration.identity, owner.name, key.name,
                                           "generic parameter list changed"));
    }
    if (auto error = CheckOrDeferSignature(declaration, entry, std::nullopt, deferred)) {
      return std::unexpected(std::move(*error));
    }
    for (std::size_t index = 0; index < origin.members.size(); ++index) {
      const auto& member = origin.members[index];
      members.emplace(MemberContracts::key_type{declaration.identity, member.kind, member.name},
                      MemberContract{.owner = &entry, .index = index});
    }
  }
  if (auto checked = CheckMemberContracts(previous_members, members, deferred); !checked) {
    return std::unexpected(std::move(checked.error()));
  }
  return deferred;
}

std::expected<void, SourceCandidateError> CheckGlobalReactivity(
    const ir::Program& previous,
    const ir::Program& current,
    const frontend::DeclarationIds& identities) {
  if (std::ranges::none_of(previous.global_flags, IsReactiveGlobal) &&
      std::ranges::none_of(current.global_flags, IsReactiveGlobal)) {
    return {};
  }
  absl::flat_hash_map<DeclarationId, std::uint32_t> previous_flags;
  previous_flags.reserve(previous.global_declarations.size());
  for (std::size_t index = 0; index < previous.global_declarations.size(); ++index) {
    previous_flags.emplace(previous.global_declarations[index],
                           previous.global_flags[index] & kReactiveGlobalFlags);
  }
  const auto records = identities.records();
  for (std::size_t index = 0; index < current.global_declarations.size(); ++index) {
    const auto identity = current.global_declarations[index];
    const auto found = previous_flags.find(identity);
    if (found != previous_flags.end() &&
        found->second != (current.global_flags[index] & kReactiveGlobalFlags)) {
      const auto& key = records[static_cast<std::size_t>(identity.value)].key;
      const auto& module = records[static_cast<std::size_t>(key.owner.value)].key;
      return std::unexpected(
          ContractError(identity, module.name, key.name, "global reactivity changed"));
    }
  }
  return {};
}

std::expected<void, SourceCandidateError> ApplyChanges(CompiledSourceSnapshot& candidate,
                                                       std::vector<SourceChange>& changes) {
  absl::flat_hash_set<std::string> changed;
  for (auto& change : changes) {
    const auto path = NormalizePath(change.path);
    if (!changed.insert(path).second) {
      return std::unexpected(SourceError({
          frontend::Diagnostic{
              .location = {},
              .message = "duplicate source change",
              .source_path = path,
          },
      }));
    }
    candidate.changed_sources.push_back(path);
    const auto& syntax = change.syntax;
    if (syntax && (!syntax->source || !syntax->diagnostics.empty() || !change.text ||
                   syntax->source->text != *change.text)) {
      return std::unexpected(SourceError({
          {
              .location = {},
              .message = "prepared source does not match its text",
              .source_path = path,
          },
      }));
    }
    if (candidate.prepared_sources.erase(path) != 0 && !syntax) {
      candidate.modules.sources.erase(path);
    }
    if (change.text) {
      candidate.sources.insert_or_assign(
          path, std::make_shared<const std::string>(std::move(*change.text)));
      if (syntax) {
        candidate.modules.sources.insert_or_assign(path, syntax);
        candidate.prepared_sources.insert(path);
      }
    } else {
      candidate.sources.erase(path);
      candidate.modules.sources.erase(path);
      std::erase(candidate.roots, path);
    }
  }
  return {};
}

std::vector<std::string> RetainedRoots(const CompiledSourceSnapshot& candidate,
                                       std::span<const DeclarationId> declarations) {
  std::vector<std::string> roots = candidate.roots;
  absl::flat_hash_set<std::string> loaded(roots.begin(), roots.end());
  absl::flat_hash_set<DeclarationId> visited;
  std::vector<DeclarationId> pending(declarations.begin(), declarations.end());
  const auto records = candidate.identities.records();
  const auto append_type = [&](const auto& self, const frontend::TypeIdentity& type) -> void {
    if (type.declaration != DeclarationId{}) {
      pending.push_back(type.declaration);
    }
    for (const auto& argument : type.arguments) {
      self(self, argument);
    }
  };
  while (!pending.empty()) {
    const auto identity = pending.back();
    pending.pop_back();
    if (identity == DeclarationId{} || !visited.insert(identity).second) {
      continue;
    }
    const auto& record = records[static_cast<std::size_t>(identity.value)];
    if (record.key.kind == DeclarationKind::Module && candidate.sources.contains(record.key.name) &&
        loaded.insert(record.key.name).second) {
      roots.push_back(record.key.name);
    }
    pending.push_back(record.key.owner);
    for (const auto& argument : record.key.arguments) {
      append_type(append_type, argument);
    }
  }
  return roots;
}

}  // namespace

SourceCandidate::SourceCandidate(std::shared_ptr<const CompiledSourceSnapshot> base,
                                 std::shared_ptr<const CompiledSourceSnapshot> prepared)
    : base_(std::move(base)), prepared_(std::move(prepared)) {}

SourceSession::SourceSession(const std::string& entry)
    : SourceSession(SourceSessionConfiguration{
          .entry = entry,
          .diagnostics = {},
          .reflection = {},
          .imports = {},
      }) {}

SourceSession::SourceSession(SourceSessionConfiguration configuration)
    : identity_(std::make_shared<const SourceSessionIdentity>()),
      options_(configuration.diagnostics) {
  auto initial = std::make_shared<CompiledSourceSnapshot>();
  initial->program = std::make_shared<const ir::Program>();
  initial->session = identity_;
  initial->roots.push_back(NormalizePath(configuration.entry));
  initial->reflection = std::move(configuration.reflection);
  initial->modules.imports = std::move(configuration.imports);
  current_ = std::move(initial);
}

SourceSession::SourceSession(const std::string& entry, External /*unused*/)
    : identity_(std::make_shared<const SourceSessionIdentity>()) {
  auto initial = std::make_shared<CompiledSourceSnapshot>();
  initial->session = identity_;
  initial->roots.push_back(NormalizePath(entry));
  current_ = std::move(initial);
}

std::shared_ptr<const CompiledSourceSnapshot> SourceSession::snapshot() const noexcept {
  const std::scoped_lock lock(mutex_);
  return current_;
}

std::expected<SourceCandidate, SourceCandidateError> SourceSession::Prepare(
    SourceUpdate update,
    std::span<const DeclarationId> retained,
    const frontend::SourceProgressCallback& progress) const {
  using Clock = std::chrono::steady_clock;
  const auto started = Clock::now();
  auto base = snapshot();
  if (update.base_revision != base->revision) {
    return std::unexpected(SourceCandidateError{
        .status = SourceCandidateStatus::Stale,
        .diagnostics = {},
        .declaration = {},
    });
  }
  auto candidate = std::make_shared<CompiledSourceSnapshot>();
  candidate->session = identity_;
  candidate->revision = base->revision + 1;
  candidate->sources = base->sources;
  candidate->prepared_sources = base->prepared_sources;
  candidate->roots = base->roots;
  candidate->identities = base->identities;
  candidate->modules = base->modules;
  candidate->reflection = update.reflection ? *update.reflection : base->reflection;
  const auto changed = ApplyChanges(*candidate, update.changes);
  if (!changed) {
    return std::unexpected(changed.error());
  }
  absl::flat_hash_set<std::string> roots(candidate->roots.begin(), candidate->roots.end());
  for (const auto& root : update.added_roots) {
    const auto path = NormalizePath(root);
    if (roots.insert(path).second) {
      candidate->roots.push_back(path);
    }
  }
  // 已装入的模块持续属于开发会话；删除导入不会隐式删除其声明，显式源码删除才移除根。
  for (const auto& [path, syntax] : base->modules.sources) {
    const auto retained_sdk =
        path.starts_with(frontend::kSdkSourcePrefix) && candidate->modules.sources.contains(path);
    if ((candidate->sources.contains(path) || retained_sdk) && roots.insert(path).second) {
      candidate->roots.push_back(path);
    }
  }
  std::vector<frontend::SourceInput> inputs;
  inputs.reserve(candidate->sources.size());
  for (const auto& [path, text] : candidate->sources) {
    inputs.push_back({.path = path, .text = *text});
  }
  const auto retained_roots = RetainedRoots(*candidate, retained);
  auto parsed = frontend::LoadSources(inputs, retained_roots, candidate->modules,
                                      base->standard_names, candidate->reflection, progress);
  if (!parsed.diagnostics.empty()) {
    return std::unexpected(SourceError(std::move(parsed.diagnostics)));
  }
  candidate->standard_names = parsed.program.standard_names;
  candidate->timings.loading = Clock::now() - started;
  const auto checking = Clock::now();
  frontend::Specializer specializer(parsed.program);
  auto preparation_errors = specializer.Initialize();
  if (!preparation_errors.empty()) {
    return std::unexpected(SourceError(std::move(preparation_errors)));
  }
  const auto contracts = CheckDeclarationContracts(*base, parsed.program);
  if (!contracts) {
    return std::unexpected(contracts.error());
  }
  auto requests = frontend::RetainedSpecializations(parsed.program, base->identities, retained);
  if (!requests) {
    return std::unexpected(SourceError(std::move(requests.error())));
  }
  auto checked =
      frontend::TypeChecker(options_).CheckPrepared(parsed.program, specializer, *requests);
  if (!checked.Succeeded()) {
    return std::unexpected(SourceError(std::move(checked.diagnostics)));
  }
  for (const auto& contract : *contracts) {
    const auto& origin = parsed.program.origins.at(contract.owner);
    if (auto error = CheckSignature(*contract.previous, origin, contract.member)) {
      return std::unexpected(std::move(*error));
    }
  }
  candidate->timings.checking = Clock::now() - checking;
  const auto lowering = Clock::now();
  auto prepared = ir::PrepareProgram(parsed.program, checked.model,
                                     {
                                         .declarations = &candidate->identities,
                                         .revision = candidate->revision,
                                         .native_mode = NativeProgramMode::Reloadable,
                                     });
  if (!prepared.Succeeded()) {
    return std::unexpected(SourceError(std::move(prepared.diagnostics)));
  }
  if (auto compatible =
          CheckGlobalReactivity(*base->program, prepared.program, candidate->identities);
      !compatible) {
    return std::unexpected(std::move(compatible.error()));
  }
  candidate->program = std::make_shared<const ir::Program>(std::move(prepared.program));
  DescribeReflectionChanges(*base->program, *candidate->program, candidate->changes);
  candidate->diagnostics = std::move(checked.diagnostics);
  candidate->timings.ir = Clock::now() - lowering;
  return SourceCandidate(std::move(base), std::move(candidate));
}

std::expected<void, SourceCommitStatus> SourceSession::Commit(const SourceCandidate& candidate) {
  if (candidate.prepared_->session != identity_) {
    return std::unexpected(SourceCommitStatus::DifferentSession);
  }
  const std::scoped_lock lock(mutex_);
  if (current_ != candidate.base_) {
    return std::unexpected(SourceCommitStatus::Stale);
  }
  current_ = candidate.prepared_;
  return {};
}

}  // namespace vela::compiler
