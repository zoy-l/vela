#pragma once

#include <absl/container/flat_hash_set.h>
#include "compiler/frontend/diagnostic.h"
#include "compiler/frontend/flow/constructor_observation.h"
#include "compiler/frontend/syntax/ast.h"
#include "compiler/frontend/typing/semantic_model.h"

namespace vela::frontend {

struct ConstructorInitializationFacts final {
  const ClassDescriptor* owner{};
  const ClassDescriptor* base = nullptr;
  const NodeFacts* nodes{};
  bool has_explicit_super_call = false;
  const ConstructorObservation* base_observation = nullptr;
  absl::flat_hash_set<const Expression*>* initializing_signal_fields = nullptr;
};

[[nodiscard]] Diagnostics CheckConstructorInitialization(
    const Class& owner,
    const ConstructorInitializationFacts& facts);

}  // namespace vela::frontend
