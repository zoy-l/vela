#include "compiler/aot/native_compiler.h"
#include "compiler/native/compile_options.h"

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <expected>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <absl/container/flat_hash_map.h>
#include <absl/container/flat_hash_set.h>

#include <llvm/IR/BasicBlock.h>
#include <llvm/IR/DerivedTypes.h>
#include <llvm/IR/Function.h>
#include <llvm/IR/IRBuilder.h>
#include <llvm/IR/Module.h>
#include <llvm/Support/MemoryBuffer.h>
#include <llvm/Support/raw_ostream.h>
#include <llvm/Target/TargetMachine.h>

#include "base/fingerprint.h"
#include "base/native_program_mode.h"
#include "compiler/aot/ascii_string_optimizer.h"
#include "compiler/aot/native_export_emitter.h"
#include "compiler/aot/native_reflection_optimizer.h"
#include "compiler/aot/native_type_optimizer.h"
#include "compiler/aot/reachability.h"
#include "compiler/aot/record_array_optimizer.h"
#include "compiler/aot/string_append_optimizer.h"
#include "compiler/frontend/builtins/sdk_modules.h"
#include "compiler/frontend/diagnostic.h"
#include "compiler/ir/ir.h"
#include "compiler/native/call_targets.h"
#include "compiler/native/code_generator.h"
#include "compiler/native/compile_progress.h"
#include "compiler/native/escape_analysis.h"
#include "compiler/native/field_access.h"
#include "compiler/native/json_record_optimizer.h"
#include "compiler/native/native_call_optimizer.h"
#include "compiler/native/native_roots.h"
#include "runtime/library/standard_library.h"
#include "runtime/native/native_image.h"

namespace vela::compiler::aot {
namespace {

std::expected<void, std::string> SelectExports(ir::Program& program,
                                               std::span<const std::string> names) {
  absl::flat_hash_map<std::string_view, bool> functions;
  for (const auto& function : program.functions) {
    functions.emplace(function.name, function.is_exported);
  }
  absl::flat_hash_set<std::string_view> selected;
  for (const auto& name : names) {
    const auto found = functions.find(name);
    if (found == functions.end() || !found->second) {
      return std::unexpected("AOT export must name a public entry-module function: " + name);
    }
    selected.insert(name);
  }
  for (auto& function : program.functions) {
    function.is_exported = selected.contains(function.name);
  }
  return {};
}

std::expected<std::uint32_t, std::string> SelectMain(const ir::Program& program) {
  std::optional<std::uint32_t> main;
  for (std::size_t index = 0; index < program.functions.size(); ++index) {
    const auto& function = program.functions.at(index);
    if (function.name == "main") {
      if (function.parameter_count != 0) {
        return std::unexpected("build does not accept main function parameters yet");
      }
      main = static_cast<std::uint32_t>(index);
    }
  }
  if (!main) {
    return std::unexpected("build requires a zero-argument main function");
  }
  return *main;
}

std::expected<void, std::string> CheckStandaloneImports(const ir::Program& program) {
  for (const auto& function : program.functions) {
    if (function.native_symbol.empty()) {
      continue;
    }
    const auto binding = runtime::FindStandardNative(function.native_symbol);
    if (binding == nullptr) {
      return std::unexpected("standalone executable cannot use custom host binding '" +
                             function.native_symbol + "'; emit a library for host embedding");
    }
    const auto& signature = function.signature;
    if (!signature) {
      std::unreachable();
    }
    if (!binding->IsSignatureCompatible(*signature, program.layouts)) {
      return std::unexpected("external declaration does not match standard native signature for '" +
                             function.native_symbol + "'");
    }
  }
  return {};
}

void EmitMain(llvm::Module& module, llvm::Function& image, std::uint32_t function) {
  auto& context = module.getContext();
  auto* integer = llvm::Type::getInt32Ty(context);
  const auto invoke = module.getOrInsertFunction(
      "vela_native_v1_main",
      llvm::FunctionType::get(integer, {llvm::PointerType::getUnqual(context), integer}, false));
  auto* entry = llvm::Function::Create(llvm::FunctionType::get(integer, false),
                                       llvm::GlobalValue::ExternalLinkage, "main", module);
  llvm::IRBuilder<> builder(llvm::BasicBlock::Create(context, "entry", entry));
  auto* descriptor = builder.CreateCall(&image);
  builder.CreateRet(builder.CreateCall(invoke, {descriptor, builder.getInt32(function)}));
}

std::expected<std::optional<std::uint32_t>, std::string> PrepareNativeProgram(
    ir::Program& program,
    const NativeOptions& options) {
  std::optional<std::uint32_t> main;
  if (options.entry_mode == NativeEntryMode::Executable) {
    const auto entry = SelectMain(program);
    if (!entry) {
      return std::unexpected(entry.error());
    }
    main = *entry;
  }
  PruneNativeProgram(program, main);
  ElideNativeResultBindings(program);
  native::DevirtualizeNativeCalls(program, native::ClosedEntryVisibility::Exports);
  BindNativeReflectedMembers(program);
  const auto optimize_private_values = options.optimization == NativeOptimization::Release &&
                                       options.placement == NativeCodePlacement::Linked &&
                                       options.escape == native::EscapeOptimization::Enabled;
  if (optimize_private_values) {
    native::PackPrivateJsonRecords(program);
    native::BorrowPrivateJsonReads(program);
    native::BorrowPrivateJSONResults(program);
  }
  // 按改写后的调用边重新裁剪，去掉失去调用者的 selector、JSON 内建包装和原生入口。
  PruneNativeProgram(program, main);
  if (optimize_private_values) {
    StorePrivateAsciiStringsInFrame(program);
    PackPrivateRecordArrays(program);
    ReusePrivateStringStorage(program);
  }
  if (main) {
    if (const auto imports = CheckStandaloneImports(program); !imports) {
      return std::unexpected(imports.error());
    }
  }
  return main;
}

}  // namespace

std::string NativeToolchainBuildIdentity(NativeOptimization optimization) {
  std::string identity(runtime::NativeRuntimeAbiIdentity());
  identity += '/';
  identity += NativeOptimizationName(optimization);
  return ContentFingerprint(identity).Hex();
}

std::expected<NativeArtifact, frontend::Diagnostics> Compile(ir::Program program,
                                                             const NativeOptions& options) {
  const auto diagnostic = [](std::string message) {
    return std::unexpected(frontend::Diagnostics{
        frontend::Diagnostic{.location = {}, .message = std::move(message), .source_path = {}},
    });
  };
  if (program.native_mode != NativeProgramMode::Closed) {
    return diagnostic("AOT requires a closed native program");
  }
  for (const auto& source : program.source_paths) {
    if (source == frontend::kTestModuleName || source == frontend::kMockModuleName) {
      return diagnostic("AOT deployment cannot import development module '" + source +
                        "'; use vela test for script tests");
    }
  }
  const auto selected = SelectExports(program, options.exports);
  if (!selected) {
    return diagnostic(selected.error());
  }
  using Clock = std::chrono::steady_clock;
  NativeCompileTimings timings;
  const auto report = [&](native::NativeCompilePhase phase, std::uint32_t completed = 0,
                          std::chrono::nanoseconds elapsed = {}) {
    if (options.progress) {
      options.progress({.phase = phase, .completed = completed, .elapsed = elapsed});
    }
  };
  report(native::NativeCompilePhase::Preparation);
  const auto preparing = Clock::now();
  const auto prepared = PrepareNativeProgram(program, options);
  timings.preparation = Clock::now() - preparing;
  if (!prepared) {
    return diagnostic(prepared.error());
  }
  report(native::NativeCompilePhase::Preparation, 1, timings.preparation);
  const auto main = *prepared;
  std::vector<NativeExport> exports;
  for (std::size_t index = 0; index < program.functions.size(); ++index) {
    const auto& function = program.functions.at(index);
    if (function.is_exported) {
      exports.push_back({
          .name = function.name,
          .symbol = options.module_name + "_export_" + std::to_string(index),
          .function = static_cast<std::uint32_t>(index),
      });
    }
  }
  report(native::NativeCompilePhase::Generation);
  const auto generating = Clock::now();
  const auto calls = native::PlanNativeCalls(program, NativeCodeTier::Baseline);
  const auto fields = native::FindFieldTargets(program);
  auto generated = native::Generate(program, calls, fields, options.module_name,
                                    native::NativeDebugging::Safepoints, NativeCodeTier::Baseline,
                                    options.escape, options.placement, options.optimization);
  if (!generated) {
    return std::unexpected(std::move(generated.error()));
  }
  timings.generation = Clock::now() - generating;
  report(native::NativeCompilePhase::Generation, 1, timings.generation);
  auto& initial_module = *generated->module;
  auto& machine = *generated->machine;
  auto export_interface =
      EmitNativeExports(initial_module, program, exports,
                        *initial_module.getFunction(generated->image_symbol), options.module_name);
  if (!export_interface) {
    return diagnostic(export_interface.error());
  }
  if (main) {
    EmitMain(initial_module, *initial_module.getFunction(generated->image_symbol), *main);
  }
  report(native::NativeCompilePhase::Optimization);
  const auto optimizing = Clock::now();
  if (const auto finalized = native::Finalize(*generated, options.jobs, options.progress);
      !finalized) {
    return diagnostic(finalized.error());
  }
  timings.optimization = Clock::now() - optimizing;
  report(native::NativeCompilePhase::Optimization, 1, timings.optimization);
  std::string llvm_ir;
  auto& module = *generated->module;
  if (options.preserve_ir) {
    llvm::raw_string_ostream ir_output(llvm_ir);
    module.print(ir_output, nullptr);
  }
  report(native::NativeCompilePhase::Emission);
  const auto emitting = Clock::now();
  auto object = native::EmitObject(*generated);
  timings.emission = Clock::now() - emitting;
  if (!object) {
    return diagnostic(object.error());
  }
  report(native::NativeCompilePhase::Emission, 1, timings.emission);
  const auto buffer = (*object)->getBuffer();
  const auto bytes = std::as_bytes(std::span(buffer.data(), buffer.size()));
  return NativeArtifact{
      .object = std::vector<std::byte>(bytes.begin(), bytes.end()),
      .llvm_ir = std::move(llvm_ir),
      .target = machine.getTargetTriple().str(),
      .exports = std::move(exports),
      .image_symbol = generated->image_symbol,
      .header = std::move(export_interface->header),
      .instantiate_symbol = std::move(export_interface->instantiate_symbol),
      .optimization = options.optimization,
      .program = std::move(program),
      .function_metrics = std::move(generated->function_metrics),
      .timings = timings,
  };
}

}  // namespace vela::compiler::aot
