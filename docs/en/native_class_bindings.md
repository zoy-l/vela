# C++ class bindings and header generation

[**English**](native_class_bindings.md) | [简体中文](../zh-CN/native_class_bindings.md)

Mark a C++ class with `VELA_CLASS` and generate both sides of the binding
from its header. The host compiles the generated C++ adapters and calls the
module registration function before instantiation. Scripts import the generated
Vela module and use ordinary constructors, methods and properties.

## 1. Binding a class

Declare the public API in `host/counter.h`.

```cpp
#pragma once
#include <cstdint>
#include <vela/bindings.h>

namespace app {

class VELA_CLASS("app.Counter") Counter final {
 public:
  explicit Counter(std::int64_t initial) noexcept;

  VELA_NAME("add")
  std::int64_t Add(std::int64_t delta) noexcept;

  VELA_GETTER("value")
  std::int64_t value() const noexcept;

  VELA_IGNORE
  void DumpDebugInfo() const noexcept;
};

}  // namespace app
```

The generated `generated/app.vela` exposes this interface.

```vela
export external class Counter = 'app.Counter' {
  constructor(initial: int);
  get value(): int;
  add(delta: int): int;
}
```

Call the class from `scripts/main.vela` after the host registers the module.

```vela
import '../generated/app';

func main(): int {
  const counter = Counter(initial: 0);
  counter.add(3);
  return counter.value;
}
```

Implement the C++ methods in the host. The declarations determine the binding
contract. Names are case-sensitive. Without the explicit annotations `Add`
keeps its capitalization and `value` remains a method.

## 2. Header annotations

[`<vela/bindings.h>`](../../include/vela/bindings.h) is a standalone macro
header. The generator defines `VELA_BINDGEN` to enable Clang annotations.
During normal compilation the markers expand to nothing. Keep the class
declaration and implementation independent of that macro.

| Marker | Placement and effect |
| --- | --- |
| `VELA_CLASS("app.Counter")` | Class definition. The key identifies the host type and the last segment names the export. |
| `VELA_NAME("add")` | Method or parameter. Set its script name. |
| `VELA_GETTER("value")` | Instance method with no visible arguments and a non-void return. |
| `VELA_SETTER("value")` | Instance method with one visible argument and a void return. |
| `VELA_IGNORE` | Exclude a constructor, method or data member. |

A key consists of dot-separated, non-reserved Vela identifiers in valid UTF-8.
Different native types require distinct keys. The generator collects public
members declared directly on the marked class. It leaves inherited, protected
and private members out. Native inheritance and virtual dispatch retain their
C++ meaning. Scripts see only the declared host type.

Only one explicitly declared public constructor may remain after exclusions.
An explicit `= default` counts. Implicit constructors, copy and move operations,
assignment and destruction create no script entries. Rename overloads to
distinct script names or exclude them. Provide unique script parameter names.
Getter and setter types must agree. A getter alone gives read-only access.
The first explicit parameter may be `NativeContext&`, hidden from script and
borrowed for one call. C++ `const` applies to that call.

Exported constructors and methods require `noexcept`. Construction needs an
accessible nonthrowing destruction path. Unsupported declarations include
default arguments, variadic APIs, template classes and dependent nested types,
pure virtual members, `consteval` functions, explicit object parameters,
operator mappings and direct data-field bindings. Use `VELA_IGNORE` or expose
a supported wrapper. The class path also excludes arbitrary by-value objects,
script subclasses and host objects subject to independent destruction.

## 3. Generator inputs

Place `bindings.json` at the project root. All paths in it resolve relative to
the file. The translation unit must include the target headers and have one
matching command in the compilation database.

```json
{
  "module": "app",
  "headers": ["host/counter.h"],
  "translation_unit": "host/bindings_input.cc",
  "compilation_database": "out/debug/compile_commands.json",
  "output": "generated",
  "dependencies": []
}
```

```powershell
python -m tools.vl build debug default
python -m tools.vl bindgen --config bindings.json
python -m tools.vl bindgen --config bindings.json --check
python -m tools.vl bindgen --verify-manifest generated/app.bindings.json
```

[`vela_bindgen`](../../compiler/bindgen/BUILD.gn) uses Clang LibTooling with
the command's working directory, include paths, macros, language standard,
target and SDK. It removes driver output and cache options and adds syntax
checking and generator annotations. Select separate databases for ambiguous
targets. Unsupported flags and target settings produce diagnostics.
The [pinned LLVM installation](../../tools/llvm.py) supplies the
[Clang SDK](../../tools/clang_sdk.py) for this development tool.

`headers` limits the root declarations. Clang resolves transitive includes
and deduplicates canonical declarations. List other generated modules'
manifests under `dependencies` for referenced host types. The generator emits
relative imports and rejects missing dependencies and target mismatches.
`cpp_shards` defaults to one. Larger values partition whole types across
translation units by member count.

Use [`vela_native_bindings`](../../build/native_bindings.gni) with `config`,
all `outputs`, the `depfile` and dependencies for configuration and other
bindings. Match the output directory and shard count to the config. The
host target depends on generation and `//runtime` and compiles every shard.

## 4. Products and registration

The Clang AST supplies canonical keys, export names, member kinds, arguments,
logical types, nullability, context, ownership, call targets, comments and
source locations. Both emitters consume that model. The Vela side uses the
production AST, checker and formatter.

| Product | Purpose |
| --- | --- |
| `app.vela` | Generated public interface for checking, JIT, AOT and source tools |
| `app_bindings.h` | Registration declaration and `NativeClassTraits<T>` for typed host functions |
| `app_bindings.cc`, `app_bindings_1.cc`, … | Adapters, ownership conversions and descriptions. The first shard implements registration. |
| `app.bindings.json` | Build-time manifest with target, contracts, registration name, inputs, generation and product hashes |
| `app.d` | Incremental build dependencies |

Use the manifest's `registration` symbol. For this module,
`vela::bindings::module_app::Register(isolate)` returns
`std::expected<void, vela::runtime::NativeRegistrationError>`.
Check it before creating the instance. The group publishes atomically.
`FreezeBindings()` captures immutable descriptions for later use.

[Generation](../../tools/bindgen.py) orders declarations deterministically.
The public contract digest covers the script API. The generation digest also
covers inputs, dependencies and toolchain. Parsing uses immutable buffers and
checks fingerprints before publication. Generation stages the files, rechecks
inputs and publishes the manifest last. Header and source generation tokens
must agree at compile time. Consumers reject mixed products after an interrupted
update. Captured source snapshots stay immutable. `--check` compares outputs
without publishing. `--verify-manifest` checks inputs, products and dependency
manifests recursively.

## 5. Type mapping

The class adapter uses the [typed host codecs](native_embedding.md#typed-host-bindings).
Here `T` denotes a marked host class and `L` a logical script type. Aliases
resolve through their canonical Clang types.

| C++ | Direction | Vela contract |
| --- | --- | --- |
| `bool` | Both | `bool` with native bool in direct calls and a byte in checked calls |
| Canonical `std::int64_t` | Both | Signed 64-bit `int` |
| `double` | Both | Binary64 `double` |
| `void` | Result | No value |
| `std::string_view` | Argument | Borrow UTF-8 `string` for the call |
| `std::string`, `std::optional<std::string>` | Result | Validate UTF-8 and create `string` or `string?` |
| `CancellationToken` | Both | Shared cancellation state |
| `T&`, `const T&` | Argument | Borrow a non-null `T` |
| `T*`, `const T*` | Argument | Borrow a nullable `T?` |
| `std::unique_ptr<T>` | Result | `T?` transferring unique ownership with the standard deleter |
| `std::shared_ptr<T>` | Result | `T?` retaining shared ownership |
| `Local<L>`, `std::optional<Local<L>>` | Both | Typed local handle or nullable script reference |
| `std::expected<R, vela::Error>` | Result | The mapping for `R` or a preserved script error and diagnostic |

A successful public constructor returns a non-null object. A fallible factory
can return `std::expected<std::unique_ptr<T>, vela::Error>`. Class bindings
reject raw reference and pointer results, arbitrary `T` by value, ownership
transfer through parameters and smart pointer arguments. Native `int`,
`float`, unsigned integers, `char*`, arbitrary STL containers and unmarked
classes have no implicit mapping on this path.

Use `Local<Future<T>>` and `Local<Function<R(Args...)>>` for precise payload
and callable types. Preserve a callback beyond the call with `Persist()`.
The generator does not scan C++ fields for script references.

## 6. External declarations

`export external class Counter = 'app.Counter'` declares a nominal host type.
The body contains signatures only. No script fields, initializers, generic
parameters, base class or method bodies are allowed. An absent constructor
prevents construction from script. Constructors use named arguments. Methods
support ordinary argument binding and evaluation order. Call static methods
through the type. [Module rules](modules.md) govern visibility and aliases.

| Member | Public binding key |
| --- | --- |
| Constructor | `app.Counter::constructor` |
| Instance method | `app.Counter::method:add` |
| Static method | `app.Counter::static:Create` |
| Accessors | `app.Counter::get:value` and `app.Counter::set:value` |

The frontend resolves nominal keys and symbols before lowering. Calls consume
the bound import slot. These keys are independent of C++ linker names. Import
the same generated module from all consumers. Conflicting declarations fail
static checks.

Nullable forms, `is`, `as`, aliases, containers and concrete generics use normal
type rules. Dynamic calls check the nominal type and Isolate. A bound method
such as `counter.add` retains its receiver. Both static and dynamic access
respect read-only properties. [Reflection](reflection.md) can expose selected
operations. Native fields remain private to C++. Automatic field-based JSON
decoding and [interface mock generation](testing.md#12-mocks) do not apply.

## 7. Identity, ownership and GC

An `ObjectKind::Host` wrapper has a stable native address, an Isolate-local
nominal identity and an ownership record. The boxed Value remains 16 bytes.
The wrapper is a GC leaf. Keep the native address valid until release.
A unique wrapper owns the typed deleter and a shared wrapper owns one shared
reference. Method argument borrows do not increment its reference count.

A weak per-Isolate index reuses the wrapper for the same live type and object,
preserving identity and Map and Set keys. Repeated shared results must have
the same control block. Conflicting ownership fails. GC removes the weak entry
before releasing ownership, so address reuse cannot revive an old wrapper.
The index shrinks to its live size after collection. A failed shrink leaves the
index valid until a later collection.

`NativeContext::Construct<T>` reserves the native budget before construction.
Managed arguments stay rooted. RAII holds the object until `NativeContext::Own`
publishes its wrapper. Allocation or validation failure releases candidate
storage and reports the error. Host side effects already performed remain.
Use a checked factory for custom allocation. The heap accounts for native size,
ownership records and external buffers. Report additional storage with
`NativeContext::ReportExternalMemory(object, bytes)`. Shared objects are
charged in each owning Isolate.

GC releases ownership on the Isolate thread. A shared object's last host owner
can release it on another thread. Destruction must be `noexcept`, avoid script
reentry and Vela allocation, and be independent of other destructors' order.
Arrange thread-specific disposal in C++. Offer an explicit close method for
resources needing deterministic release. Break cycles involving `Persistent<T>`
roots and shared owners before shutdown.

## 8. Calling convention

Generated adapters call typed member pointers through the C++ compiler,
preserving constness, virtual dispatch and pointer adjustments. For example,
the native operation for `add` is equivalent to the following.

```cpp
std::int64_t CounterAdd(app::Counter* self, std::int64_t delta) noexcept {
  return self->Add(delta);
}
```

Each invocation or async resumption reuses resolved imports. A static call
borrows the receiver pointer from the rooted wrapper. Eligible scalar and void
signatures use the direct ABI with a leading context. Construction, string and
smart pointer results and `std::expected` use checked completion. Both paths
share `NativeFunction::Bind` contracts and preserve frames, depth, source
positions, GC and reentry. Even a `const noexcept` method can allocate or
reenter. Host construction and calls retain external effects. The optimizer
cannot treat native storage as an ordinary script field record.

## 9. Validation and failures

| Boundary | Checks |
| --- | --- |
| Generation | Annotations, names, C++ declaration support, lifetime and dependencies |
| Host compilation | Exact method types, constructor availability, `noexcept`, target layout and ABI |
| Registration | Duplicate keys and symbols, complete descriptions and frozen state |
| Instantiation | Required types and members, parameters including names, results, ABI and target |
| Dynamic access and result encoding | Isolate, nominal identity, nullability, ownership, control blocks, budget and UTF-8 |

The [public contract digest](../../base/native_binding.h) covers unused
members too. Images contain address-free keys, signatures and imports.
Instantiation creates local bindings. Rebuild incompatible images. Generation
errors identify the original C++ source location. Runtime errors use ordinary
native failures and catchable script exceptions. C++ exceptions cannot cross
the execution stack.

## 10. Caches, Hot Reload and tools

Script cache identity includes generated declarations and dependencies.
Native builds also track full generator inputs and compilation flags.
Compatible Hot Reload preserves wrappers and retained code. Changing native
keys, signatures, accessors or ownership requires regeneration, rebuilding
the host and starting a matching session. Script Reload cannot replace C++
implementations or migrate native memory.

Binding snapshots share immutable descriptions. Every Isolate creates its own
wrappers and identities. Bound methods, suspended frames and exported handles
retain wrappers and code. Release external borrows before shutdown.

LSP, formatting, documentation, highlighting and the REPL use the generated
module. Definitions navigate there. The manifest retains C++ locations for
build diagnostics. Regenerate from the header after changes. Editor queries
never run bindgen. Static checks work before registration.

## 11. Distribution and AOT

The packaged tool includes the generator, resource headers, formatter and
`share/vela/bindgen.json`. With Python 3.11 or later and a host compilation
database, run `python <package>/bin/vela-bindgen.py --config bindings.json`.
The compiled runtime has no Clang dependency.

For [AOT](aot.md), link the generated object or static library and runtime
into the embedding host and register the module explicitly. Standalone
executable import restrictions still apply. Exports use rooted typed handles.
Native pointers are borrowed only inside binding calls.

## 12. Performance checks

```powershell
python -m tools.vl bench --native-class-compare --report "$env:TEMP/vela-native-class.json" -- --benchmark_min_time=0.1s --benchmark_repetitions=7
```

Separate cold instantiation, construction, first execution, warm calls and
reclamation. Compare generated methods with equivalent Vela free-function
bindings using identical tracing, GC and reentry rules. Report direct C++
function pointers and handwritten adapters separately. The suite pairs
19 workloads across five modes and includes 20 native baselines.

Check scalar and void results, alternating receivers, properties, statics,
bound values, dynamic dispatch, failures, GC and reentry. Hot calls and repeated
shared wrapping should allocate nothing. Verify owner and destructor counts
after full collection and include weak-index capacity in memory figures.
Measure timing variation per mode. `VELA_NATIVE_CLASS_CODE_CACHE` selects a
temporary directory for JIT IR, object and root inspection.

## 13. Acceptance

M0–M4 cover annotations, generation, ownership, execution, tools and distribution.
Windows x64 validation covers Debug and Release, C++ and tooling regression,
static analysis, packaged generation and source-free embedded AOT. See the
[generator tests](../../tools/bindgen_unittest.py). Linux x64 and macOS arm64
require independent acceptance. M5 requires a complete Release comparison for
the corresponding source and configuration. See the [benchmark rules](../../.agents/benchmark_results.md)
and [retained measurements](../../benchmarks/results/rolling_summary.json).

## 14. Related contracts

See [native embedding](native_embedding.md) for roots and shutdown,
[native execution](native_execution.md) for the shared call boundary and
[the marker header](../../include/vela/bindings.h) for annotation spellings.
