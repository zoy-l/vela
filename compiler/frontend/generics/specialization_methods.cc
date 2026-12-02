#include "compiler/frontend/generics/specialization.h"

#include <cstddef>
#include <expected>
#include <string_view>
#include <utility>

#include "base/declaration.h"
#include "compiler/frontend/diagnostic.h"
#include "compiler/frontend/syntax/ast.h"
#include "compiler/frontend/typing/type_limits.h"

namespace vela::frontend {

std::expected<std::size_t, Diagnostic> Specializer::SpecializeMethod(MethodRequest request) {
  NormalizeArguments(request.arguments);
  const auto& source = *request.declaration;
  const auto name = SpecializationName(source.name, request.arguments);
  const auto key = std::pair(request.owner, name);
  if (const auto found = method_indices_.find(key); found != method_indices_.end()) {
    return found->second;
  }
  if (expansion_depth_ >= kMaxGenericExpansionDepth) {
    return std::unexpected(Diagnostic{
        .location = request.location,
        .message = ExpansionLimitMessage(),
        .source_path = {},
    });
  }
  methods_.push_back({
      .owner = request.owner,
      .kind = request.kind,
      .function = MakeFunctionApplication(source, name, request.arguments, request.location),
  });
  const auto index = methods_.size() - 1;
  method_indices_.emplace(key, index);
  expansion_depths_.emplace(request.owner + '.' + name, expansion_depth_ + 1);
  work_.push_back({.kind = Work::Kind::Method, .index = index});
  Expand();
  return index;
}

const Function& Specializer::method(std::size_t index) const {
  return methods_.at(index).function.declaration;
}

std::string_view Specializer::method_owner(std::size_t index) const {
  return methods_.at(index).owner;
}

DeclarationKind Specializer::method_owner_kind(std::size_t index) const {
  return methods_.at(index).kind;
}

const Function* Specializer::method_source(std::size_t index) const {
  return methods_.at(index).function.source;
}

}  // namespace vela::frontend
