# Native embedding and runtime diagnostics

[**English**](native_embedding.md) | [简体中文](../zh-CN/native_embedding.md)

A source-embedding host uses `compiler::jit` to compile native code, then creates
a `runtime::NativeInstance` in its Isolate. AOT hosts link emitted code with the
same runtime. Source builds link `//compiler:jit`; standalone AOT hosts use the
distribution's runtime library and generated public header. The runtime alone
does not include a source compiler.

## Embedding SDK

```sh
python -m tools.vl embed debug /path/to/debug-sdk
python -m tools.vl embed release /path/to/release-sdk
```

Each command exports static archives, headers, the compiler, bindgen and licenses to a
new directory. All artifact paths in `embedding.json` version 5 are relative to that directory.
Move the entire SDK directory and point the host build to its manifest. Use `<vela/runtime.h>` for
`Isolate` and `NativeInstance` and `<vela/development.h>` for `DevelopmentSession`.

Match the host OS, CPU, C++ ABI, dependency versions and Debug/Release variant. Link AOT hosts
with `runtime_libraries`, `runtime_system_libraries` and `runtime_frameworks`. Add the corresponding
`development_*` inputs for JIT and source reload. Development archives include LLVM as link
inputs. See the [native-object link contract](toolchain.md) for archive requirements.
Use `bin/vela build --emit=obj` for embeddable AOT objects and
`python bin/vela-bindgen.py --config FILE` to generate both C++ and Vela binding files.
The macOS deployment target is defined by `tools.config.MACOS_DEPLOYMENT_TARGET` and is shared
by library compilation and package probes. AOT library manifests expose `sources` so build
systems can track the complete imported source graph with depfiles.

For UI hosts, select `Materialization::Eager`, `NativeCodeTier::Baseline`, and
`NativeOptimization::Baseline` in `jit::CompileOptions` (or `DevelopmentOptions::compilation`). Every entry is linked before
the candidate returns, so input and drawing do not trigger compilation. Prepare hot-reload candidates
on a background thread and publish them on the Isolate thread when ready. `Materialization::OnDemand`
instead defers compilation until each function's first call and can block that caller. Both modes
emit separate function objects and retire temporary LLVM contexts and modules after emission.
The baseline policy performs local SSA simplification and
light machine-code optimization to bound stack spills. `NativeOptimization::None` controls both
IR and machine-code optimization; `NativeOptimization::Release` retains the O3 pipeline.
These choices are independent of the host's Debug/Release build.

The optional final callback argument to `jit::CompileFile`, `jit::CompileSource`,
`jit::CompileModules`, and `DevelopmentSession::Prepare` receives `frontend::SourceProgress`.
Each `File` event reports a path,
completed count, and total. Counts cover user-module binding after dependency discovery, exclude
built-in SDK modules, and do not estimate total JIT time. A subsequent `Loading` event marks whole-program
processing. Callbacks run synchronously on the requesting thread, including external compilation;
paths are borrowed for the callback, which must not reenter compilation. Without a callback, the
compiler library remains silent. Initial `run`, `debug`, and `dev` compilation writes
`[12/40 · 30%] src/player.vela` to stderr, followed only by loading. Terminals update one line and clear
it on completion or failure; redirected output uses plain text lines.

Hosts sharing a program across Isolates can own one `CreateSources` source session and compiler,
then pass the immutable candidate from `SourceSession::Prepare` to
`Compiler::CompileSource(snapshot, options, reuse)`. The snapshot must come from a source session
created by that compiler; version identity and compilation options must match the reuse cache.
Commit the source candidate after successful compilation and distribute the returned
`shared_ptr<const NativeImage>` through each Isolate's `NativeDispatch::Prepare/Publish`.
Publish on the owning thread between entry calls or at a safepoint, never on the compilation thread.
Images are complete snapshots: initial loading may join the current positive revision, and later
publication must advance strictly. Consumers may skip unpublished revisions while still validating
their own baseline, type contracts, migrations, and retained specializations. Code and read-only
descriptions are shared; globals, managed constants, and binding slots remain independent.
Reachable program states, closures, and executions retain older images. Static AOT image bytes may
be borrowed by reference if they outlive all instances, closures, and executions; no dynamic
reference-counted wrapper is required.

`Compiler::CreateExternal({executable, cache})` starts the SDK's `vela compile-server` process.
Use the compiler's public `CreateFiles` API and pass the compiler to the four-argument
`DevelopmentSession::Create` overload. File watching, immutable text capture, parsing, typing,
incremental source state, Typed IR, and code generation stay in the child process.
The host receives immutable native image
descriptions, declaration identities, and relocatable objects, and owns execution, linking, GC,
publication, and state preservation. Compiler and host must use the same SDK build, target, and
runtime ABI. The final live source or code owner closes the pipes and waits for the child to exit.
`DevelopmentFiles::StartWatching(changed)` can notify the host when OS file events arrive. The
callback only signals work; capture and preparation requests run on the host's compilation thread.
The compiler channel carries both ordered request responses and file-change notifications.
Unregistering a file session waits for its current notification callback to finish. Source responses
transmit changed texts and removals; the host shares unchanged immutable text with the previous snapshot.
The file watcher lives in Vela's `base` module and uses Windows IOCP, Linux inotify,
or macOS FSEvents, selected by GN. Native events distinguish content changes from path
identity changes; rename endpoints are reported as changed paths. Idle readers block on
native events, and shutdown explicitly wakes or drains outstanding callbacks. Registration
failures are returned to the caller. Lost events and queue overflow request a complete
capture and subscription rebuild; Linux recursive directory topology changes use the same
rebuild contract. There is no directory-scanning fallback or third-party watcher dependency.
Source snapshots and delayed compilation share immutable Typed IR without retaining obsolete
frontend snapshots solely for code generation.

Link the manifest's `development_client_libraries`, `development_client_system_libraries`, and
`development_client_frameworks` for this mode. They include the object loader but exclude LLVM
machine-code backends and optimization passes. The original `development_*` inputs retain local
compilation. Closed AOT still needs only `runtime_*` inputs.

External compilation supports eager and on-demand loading with baseline runtime contracts, including
O3 object generation. Eager loading releases its remote code-generation plan once every entry is ready.
The function object cache is checked before LLVM lowering. Its identity
includes the compiler build, LLVM, runtime ABI, target CPU/features, compilation modes, function
contents, dependent call contents, and the program's code-generation environment. Cache hits still
relocate into the current process; caches never store Isolate addresses or live application state.
An external source snapshot exposes metadata and declaration identities; `snapshot.program` is
absent because the Typed IR belongs to the compiler process. Local snapshots retain their IR.

Build systems can run `vela jit-cache FILE --config=FILE --code-cache=DIR` to prepare all baseline
development objects before launching the host. The command returns JSON with `sources` and `functions`
for dependency tracking. It does not link or execute the program and does not produce a closed AOT
image. Use the same SDK, source configuration, cache directory, and baseline compilation policy in
the host. Clearing the cache or changing the compiler requires preparing it again; cache preparation
still pays the code-generation cost.

On Windows, SDK builds derive `vela_llvm_support.lib` from the pinned LLVM Support archive,
excluding its `rpmalloc` object that globally overrides CRT allocation. All other archive members
remain unchanged, and the original toolchain archive is preserved. The compiler, object loader,
runtime, and embedding host use the same CRT allocation contract; this avoids retaining compiler
allocation caches in the host or replacing the host's allocator as a side effect of linking LLVM.

Rebuild the libraries, host bindings and AOT objects together when changing Vela versions.
Windows hosts must match the SDK's CRT and STL ABI, including static or dynamic CRT linkage.

Closed linked images share boxed argument conversion by native signature; typed calls between
script functions retain their direct ABI. Checked C++ host bindings also share decoding and result
validation by signature, while keeping each binding's target and scope requirements. On Windows,
boundary entry code is grouped separately from typed bodies so unused wrappers need not share
resident pages with active code. Native images carry a sparse import index used during binding.

Windows managed block pages use 4 KiB for small size classes and 8 KiB for the largest 4 KiB slots;
POSIX block pages retain a 16 KiB minimum. Objects remain non-moving, and only completely empty
pages can be released. Heap committed capacity includes live slots, page slack and reusable pages;
it is distinct from logical allocation pressure and process working set.

## Compile and execute

This example returns `42` through a typed host binding:

```cpp
#include <cstdint>
#include <expected>
#include <string>

#include "compiler/frontend/diagnostic.h"
#include "compiler/jit/compiler.h"
#include "compiler/jit/source_compiler.h"
#include "runtime/isolate/isolate.h"
#include "runtime/native/native_execution.h"
#include "runtime/native/native_function.h"
#include "runtime/native/native_instance.h"

std::int64_t Add(std::int64_t left, std::int64_t right) noexcept {
  return left + right;
}

std::expected<std::int64_t, std::string> Run() {
  vela::runtime::Isolate isolate;
  if (!isolate.RegisterNative(vela::runtime::NativeFunction::Bind<Add>("add"))) {
    return std::unexpected("cannot register add");
  }
  auto compiler = vela::compiler::jit::Compiler::Create();
  if (!compiler) {
    return std::unexpected(vela::frontend::DiagnosticsText(compiler.error()));
  }
  const auto compiled = vela::compiler::jit::CompileSource(**compiler, R"(
external func add(left: int, right: int): int;
func main(): int { return add(40, 2); }
)");
  if (!compiled.Succeeded()) {
    return std::unexpected(vela::frontend::DiagnosticsText(compiled.diagnostics));
  }
  const auto instance =
      vela::runtime::NativeInstance::Instantiate(isolate, compiled.code.image);
  if (!instance) {
    return std::unexpected(instance.error().message);
  }
  const auto entry = (*instance)->FindFunction("main");
  if (!entry) {
    return std::unexpected("main is missing");
  }
  const auto result = vela::runtime::ExecuteNativeFunction(**instance, *entry);
  if (!result.Succeeded()) {
    return std::unexpected(result.message);
  }
  return result.value.AsInteger();
}
```

The image is independent of the AST and compiler lifetime. Its shared owner retains
linked code and metadata; native instances and retained native program state keep
that owner alive. Separate instances have independent globals. Use
`DevelopmentSession` and `DevelopmentRepl` for state-preserving updates, rather
than replacing a closed instance's code. See [Hot Reload](native_execution.md#load-hot-reload-and-reload).

## Collection scheduling

`Isolate` defaults to `GcScheduling::kAutomatic`, which advances incremental GC during allocation.
Hosts that prioritize completing an interactive frame can select `GcScheduling::kHostDriven`:

```cpp
vela::runtime::Isolate isolate(vela::runtime::kDefaultGcThreshold,
                               vela::runtime::GcScheduling::kHostDriven);
// Advance on the owning thread during idle tasks; reschedule while collection remains active.
isolate.heap().Step(work_budget);
```

Host-driven scheduling retains the collector, threshold, write barriers and allocation limits.
Crossing the threshold still starts collection, but allocation does not consume automatic sweep
work. The host must advance `Step` and use `IsCollecting()` to decide whether to schedule more work.
Its budget counts existing mark and sweep work items, not microseconds; root scanning, publication
barriers and cycle finalization may still run synchronously. Without host progress memory can grow
until allocation explicitly fails at its existing limit; there is no implicit switch to a full
synchronous collection. `DevelopmentOptions.gc_scheduling` applies to both the initial Isolate and
the replacement Isolate created by a full Reload.

## Typed host bindings

Register bindings before instance creation. `NativeFunction::Bind<Function>`
derives the signature from a `noexcept` C++ function. `NativeContext&` may be the
first parameter when the function needs its Isolate, allocation or asynchronous
operations; it is omitted from the script signature.

Supported parameters include `std::int64_t`, `double`, `bool`,
`std::string_view`, and typed references from `<vela/host.h>`, including
`Local<String>`, `Local<Array<T>>`, `Local<Function<R(Args...)>>` and
`Local<Future<T>>`. Template arguments are logical types, such as `Array<String>`.
Nullable values use `std::optional` around the corresponding boundary value.
Results also support `void`, owned `std::string`, and `vela::Result<T>`
(`std::expected<T, vela::Error>`). Persistent handles are host storage and cannot
appear in binding signatures. A direct entry requires every conversion in the
adapter to satisfy the direct-call contract; other paths use checked codecs.
There is no implicit int/float narrowing.
Host arithmetic and resource failures remain the host's responsibility.

An external declaration has no body or generic parameters. An explicit symbol may
name a registry entry, for example
`external func label(): string? = "app.label";`.
Instantiation checks the declaration against the receiving Isolate's immutable
binding. Missing bindings, mismatched signatures and duplicate registrations are
errors. Source checking does not require registration or execute host code.

Generated calls retain logical frames and precise roots while the host runs.
Borrowed strings are valid only for the call; persistent values need host roots.
Returned strings and error messages are checked for UTF-8. Future results retain
their declared payload checks through pending completion. Nested script entry
uses independent native execution state and preserves the outer call's roots.

Allocation elimination may remove unobservable object storage. Heap limits apply
to actual storage requests, so source constructors are not allocation counters.
Objects that cross the host ABI have heap identity and follow the same rooting
rules as other managed objects.

## Values, futures and shutdown

`HandleScope scope(isolate)` owns local roots. Every copy of a `Local<T>` expires
with its owning scope. Creation, reads and calls receive the destination scope;
managed results are rooted before return. Host imports access their call scope
through `context.handles()`. `local.Persist()` returns
`Result<Persistent<T>>` for storage across calls. Copies share a root, released
by its final owner. `persistent.ToLocal(scope)` gives the local its own rooted lifetime,
allowing the persistent handle to be reset. The Isolate must outlive its
scopes, persistent handles, error payloads, instances and executions.

New local values use stable slots in the Isolate's segmented handle storage. Scopes support
transferring a local to an outer scope and independent scope destruction. `ReloadBlockers()` reports
their shared `RootRange` resource once, with `references` equal to the number of scopes holding
segments. Borrowed immutable roots remain reported as `Persistent` resources. Empty C++ scopes
do not register roots. C-created scopes separately register their heap-allocated lifetime as
`NativeHandle` and block shutdown even when empty. Growing the storage respects the heap budget
and can return `OutOfMemory`.
The first localization of a Persistent or error payload shares its immutable root slot without
allocating another slot. A localized scalar callback also borrows the root's bound descriptor;
mutable captures keep their current values. Later values use the segmented storage. Resetting the
source Persistent does not invalidate either kind of local; both expire with their destination scope.

Bind public script entries with `Entry<Signature>::Bind(instance, name)` and call
them with `entry.Call(scope, args...)`. Development-session entries select the
current publication; `entry.Capture()` retains a specific version. Script-supplied
`Local<Function<Signature>>` values use `callback.Call(scope, args...)` and retain
their closure, receiver and captured code. `Error` owns diagnostics, resolved
frames and an optional rooted script payload; propagating it preserves exception
identity.

Low-level `ExecutionResult::value` remains borrowed, including error payloads.
Internal callers use the fallible `runtime::HostRoot::Create(isolate, value)`
before allocating or collecting. Public hosts should use typed entries to receive
rooted success values and error payloads through the same boundary.

Command-line applications use `ProcessEntry` to wait for the root result, display
it and close that run's background tasks. A pending root waits until completion
or explicit stop, even without a producer. Ordinary embedded calls return typed
results without printing, exiting the host or clearing other tasks. An embedded
host controls its own event loop and chooses whether to wait for returned Futures.
See [program entry and lifetime](program_lifecycle.md).

Public `Local<Future<T>>` values provide `Read(scope)` and
`Wait(scope, WaitMode::WaitForHost)`. `CreateCompletion<T>(scope)` returns a Future
and a completion endpoint that can be retained across threads. Ordinary Local and
Persistent operations remain confined to the Isolate thread. Closed endpoints
report Closed and no longer retain the Isolate.

To connect Vela to an existing event loop, call
`isolate.scheduler().SetWakeupCallback(callback)` on the Isolate thread. The scheduler
signals queued microtasks, cross-thread completions, reactive waves and timer changes.
Installing the callback also signals any work already queued. The `noexcept` callback
runs synchronously on the publishing thread and can run concurrently on multiple threads.
It should post a wakeup to the host loop. During a microtask drain, the Isolate thread
coalesces its own notifications and signals at the end if queued microtask work remains
or a timer changed. The host can also coalesce wakeups.

When handling a wakeup, clear the host's coalescing flag before calling
`PumpOne(FuturePumpMode::ReadyWork)` on the Isolate thread until it returns
`FuturePumpStep::Idle`. Use `NextTimerDeadline()` to update a
one-shot host timer and pump again when it fires. The deadline uses
`std::chrono::steady_clock`. An empty result disarms the host timer.
`SetWakeupCallback({})` clears the callback. Clearing, replacing or shutting down
the scheduler waits for all in-flight callbacks to return, so the callback must
avoid reentering Vela or waiting for the Isolate thread.
Register the callback on the replacement Isolate after a full Reload.

A script callable retains its native program state. Invocation must use the same
Isolate and compatible code identity or reloadable dispatch domain. Keeping the
callable rooted keeps the needed code reachable. Host operations are confined to
the Isolate thread except APIs that
explicitly expose cross-thread completion or safepoint endpoints.

Before replacing an Isolate, release external borrows. `ReloadBlockers()` reports
root ranges, rooted values, native instances/handles/entries/candidates, Futures,
active executions and host access in progress. `TryStop()` preserves the current
run when blockers remain. On success it closes completion endpoints, discards
queued work and collects unreachable state; the owner still destroys the Isolate.
`FreezeBindings()` prevents later registration and supplies immutable bindings
for a fresh Isolate. Runtime-owned roots do not remove host rooting obligations.

Generate script public types and member wrappers with
`vela host-header api.vela --namespace=app -o api.h`; generation does not execute
module initializers. `Type<T>` containing nominal types binds an instance or
development session explicitly; builtin types may bind an Isolate. Generated AOT
headers use the same logical types and destination scopes. C local references and
persistent handles have separate ownership types. For C++ classes exposed
to script, see [type mapping](native_class_bindings.md#5-type-mapping) and
[wrapper ownership](native_class_bindings.md#7-identity-ownership-and-gc).

## Diagnostics

Native frames retain source locations from the code version actually executing.
Caller locations identify calls; asynchronous errors preserve throw and await
boundaries. Error results own resolved function names, paths and text so they
survive code retirement. Successful execution does not capture a trace.

Compiler and runtime errors use `path:line:column: error: message`; runtime
diagnostics append `at function (path:line:column)`. Missing source metadata is
reported through instruction positions. C++ exceptions and nonlocal jumps are
not part of this boundary: failures propagate as explicit results while preserving
host RAII. See [debugging](debugger.md) and [execution contracts](native_execution.md).
