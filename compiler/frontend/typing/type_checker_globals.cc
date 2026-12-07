#include "compiler/frontend/typing/semantic_model.h"
#include "compiler/frontend/typing/type_checker.h"

#include <string>

#include "compiler/frontend/builtins/builtins.h"
#include "compiler/frontend/syntax/ast.h"

namespace vela::frontend {

void TypeChecker::DeclareGlobals(const Program& program) {
  for (const auto& declaration : program.globals) {
    if (IsBuiltinName(declaration.name) || functions_.contains(declaration.name) ||
        types_.contains(declaration.name) || aliases_.contains(declaration.name) ||
        !globals_
             .emplace(declaration.name,
                      GlobalDescriptor{.type = Type(), .declaration = &declaration})
             .second) {
      AddDiagnostic(declaration.location,
                    "duplicate or reserved global '" + declaration.name + "'");
    }
  }
}

void TypeChecker::ResolveGlobals(const Program& program) {
  for (const auto& declaration : program.globals) {
    if (globals_.contains(declaration.name)) {
      static_cast<void>(ResolveGlobal(declaration.name));
    }
  }
}

TypeChecker::Type TypeChecker::ResolveGlobal(const std::string& name) {
  auto& global = globals_.at(name);
  const auto& declaration = *global.declaration;
  if (checked_globals_.contains(name)) {
    return global.type;
  }
  if (checking_globals_.contains(name)) {
    if (!IsValid(global.type)) {
      AddDiagnostic(declaration.location,
                    "cyclic global type inference requires an explicit type annotation");
    }
    return global.type;
  }
  checking_globals_.insert(name);
  if (declaration.type.kind != TypeName::Kind::Inferred) {
    global.type = ResolveType(declaration.type, VoidTypePolicy::Forbidden);
  }
  const auto actual =
      CheckGlobalInitializer(declaration, IsValid(global.type) ? &global.type : nullptr);
  if (declaration.type.kind == TypeName::Kind::Inferred) {
    global.type = CheckDeclarationValueType(*declaration.initializer, actual);
  } else if (IsValid(actual) && !CanAssign(global.type, actual)) {
    AddDiagnostic(declaration.location, "global initializer does not match its declared type");
  }
  checking_globals_.erase(name);
  checked_globals_.insert(name);
  return global.type;
}

TypeChecker::Type TypeChecker::CheckGlobalInitializer(const Global& declaration,
                                                      const Type* expected) {
  // 递归推导另一个全局声明时不能捕获当前 lambda 的局部变量或控制流事实。
  const FunctionContext context(*this);
  return CheckBindingInitializer(*declaration.initializer, declaration.reactivity, expected);
}

}  // namespace vela::frontend
