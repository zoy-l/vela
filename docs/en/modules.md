# Modules

[**English**](modules.md) | [简体中文](../zh-CN/modules.md)


Every source file has a separate top-level scope. Functions, classes, enums,
interfaces, aliases, and module-level `let`, `const`, `signal`, and `computed` bindings
are private to that file unless marked `export`. Class members are public by default, with `#name`
restricting access to the declaring class lexical scope, independently of whether the class is exported.

```typescript
// counters.vela
let current: int = 40;
export const step: int = 1;
export func next(): int {
  current = current + step;
  return current;
}
```

```typescript
// main.vela
import 'counters' as counter;
func main(): int {
  counter.next();
  return counter.next();
}
```

An import without `as` brings the dependency's exports into the importing
module's top-level scope. An import with `as` requires qualified access, such
as `counter.next()`. Classes, enum types, generic applications, and type aliases
also support qualification. Conflicting imports or top-level declarations
produce diagnostics; use prefixes to distinguish imports. Local variables and
parameters can shadow imported names or prefixes.

Imports are not implicit re-exports. A dependency cannot use the entry module's
private symbols, and importing a module does not expose its own dependencies.
Import prefixes are compile-time bindings, not runtime objects or values.
There is no `namespace` declaration block.

Files are loaded once by canonical path using a work queue. Cyclic imports can
link function declarations without recursively evaluating module bodies. Module
bindings and type names are resolved before generic specialization; calls and
field offsets use resolved native targets and layout metadata without module-name lookup at runtime.

Module globals reuse the program's rooted lazy initializer slots. They initialize
on demand and persist across executions and copies of the same program. A new
compilation gets separate state. A mutable exported `let` can be assigned through
an import, while assigning to a `const` is a compile error. Const prevents rebinding,
not mutation of the referenced object. Initializers use the defining module's
scope and cannot capture the local variables of a caller or another initializer's
lambda. Inference follows global dependencies; cyclic inference requires explicit
types, and a cycle during actual lazy initialization reports `CyclicInitialization`.

All importers share the same exported `signal` or `computed` binding. A module
signal initializes on first access. Later writes require a synchronous
`Reactive.update` scope. Writes take effect immediately and the outermost
update closes the batch, including when it throws. A computed binding is
read-only. It caches its result and tracks the sources read during evaluation.
Watchers establish their baseline synchronously and deliver changes at a
scheduler checkpoint. See the [reactive examples](../../examples/README.md#other-examples).

`CompileModules` and `CheckModules` accept named `SourceInput` entries and an
entry path. Imports resolve only among the supplied inputs. `CheckFile` accepts
content overlays for unsaved editor buffers while retaining the file-backed dependency graph.

Use source files as compiler entry points. Relative imports use the importing
file's directory unless a project alias applies. An extensionless specifier
such as `import 'math';` resolves directly to `math.vela`. An explicit extension
is also valid. To import an `index.vela` file, include `index` in the specifier.
The loader, compilation cache, editor navigation and import links share the same resolution.
Standard objects such as `Math` and `Error` are available without imports.
The `std:` prefix has been removed.

Declare project-wide aliases in the `imports` object of `vela.json`.

```json
{
  "imports": {
    "ui/": "engine/ui/",
    "ui/native": "generated/native_ui.vela"
  }
}
```

A key ending in `/` maps a prefix to a directory. `import 'ui/base/button';`
loads `engine/ui/base/button.vela` relative to `vela.json`. An exact alias names a
source file and takes precedence over directory prefixes, so `import 'ui/native';`
loads `generated/native_ui.vela`. When multiple prefixes match, the longest one
selects the directory. The remaining path must name a file within that directory.
The compiler resolves imports as it follows the dependency graph. Adding a file
under a mapped directory requires only an import where the file is used.

`import 'sdk:test';` loads the testing library from immutable source embedded in
the distribution. SDK modules follow ordinary export, privacy and prefix rules.
File and memory compilation, native object caches and language services share the
`sdk:test` identity; memory inputs cannot override it. Unknown `sdk:` modules
are errors and are never resolved as files. `builtin:` remains an internal
standard-environment identity. See the [testing contract](testing.md).

