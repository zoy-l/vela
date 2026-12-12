# Native execution contracts

[**English**](native_execution.md) | [简体中文](../zh-CN/native_execution.md)

Vela executes native code generated from shared Typed IR. JIT provides in-process
compilation; AOT emits linked artifacts. Both use the same values, Isolate, heap,
host bindings, error propagation and asynchronous scheduler.

```text
source -> checked AST -> Typed IR -> shared native generation
                                  -> JIT object linking -> NativeInstance
                                  -> AOT object/linking -> native application
```

## Compilation and tiers

IR optimization propagates constants, removes unreachable blocks and discarded
pure values, and preserves observable failures and side effects. Native lowering
uses the resulting types and liveness to select machine representations and
precise roots. LLVM performs machine-level optimization and register allocation.

`run`, source tests and the standalone debugger compile closed snapshots.
`dev` and the REPL use reloadable development sessions. Baseline and optimized
JIT are native code tiers, with the same language semantics. The optimized
reloadable tier retains baseline recovery entries and state needed for
deoptimization. `NativeOptimization::Release` selects LLVM optimization
independently of the tier; baseline does not mean unoptimized machine code.

`jit::CompileOptions::jobs` controls compiler concurrency. Its default `0` selects
workers from the IR workload and physical core count. `1` selects one worker.
Whole-module Release compilation optimizes LLVM partitions in independent
contexts, merges them and emits one object. External eager compilation sends a
function batch to the compiler process, which optimizes and emits independent
objects concurrently. Code publication follows successful compilation and linking.
The `progress` callback receives serialized stage timings and partition or function
completion counts. `run`, `debug` and `dev` print these events to stderr by default.

Compilation failures remain explicit failures of that request. Shared runtime
objects do not provide an alternative execution backend.

## Load, Hot Reload and Reload

Load adds modules to the development session without running user functions.
Globals initialize on demand. Hot Reload updates the current program while
preserving live objects, initialized values, closures and asynchronous work.
Reload starts a new script Isolate with the same host bindings and runs the
entry again. For example, changing the initializer of a global from 10 to 100
after its value reached 42 leaves it at 42 after Hot Reload. Reload starts
with 100.

Hot Reload checks a complete candidate and publishes code, metadata and
state changes together at a safepoint. Failed preparation leaves the current
program running. A rejected change never triggers an automatic Reload. Active
frames, captured functions and suspended continuations keep their code.
Subsequent ordinary calls resolve current declarations. Calling a deleted
target through an old declaration reports `TargetDeleted`.

Field reordering preserves values by declaration identity. Added fields on
live instances initialize on demand from their defaults. Adding a required
field needs Reload when a live instance or retained constructor call cannot
supply it. Removal requires that retained code no longer depend on the slot.
Renaming removes one declaration and adds another. Changes to existing slot
types, call signatures, generic bounds, class ancestry or enum layout require
Reload. Rebuild the host and start a new session to change native bindings.
See [host lifetime](native_embedding.md#values-futures-and-shutdown) and
[reflection handles](reflection.md#9-publication-ownership-and-hot-reload).

## Class allocation and escape analysis

The native optimizer analyzes each allocation independently. It can replace
an unobservable local instance with its field values and keep managed fields
rooted individually. Closed AOT may use bounded frame storage for private,
non-escaping calls. Baseline reloadable JIT uses ordinary heap instances.
General runtime and host calls require real heap identities.

When a path requires a heap object, materialization uses the field values at
that point and preserves aliases and cycles. Construction, default evaluation,
exceptions and other observable effects occur once. Recovery in optimized JIT
frames preserves those effects and identities through publication. No frame
address escapes into a suspended continuation. Storage limits apply to actual
requests, so `OutOfMemory` can occur at materialization and allocation counts
can differ across tiers. See [GC](garbage_collection.md#write-barriers-and-field-stores).

## Instances and calls

`jit::CompileSource/Modules/File` returns a compiled image without creating an
Isolate. The image owns code and immutable layout/source metadata. A
`NativeInstance` creates its receiving Isolate's constants, globals and host
import bindings. Instantiation verifies target/ABI and host signatures before
publishing the instance. Separate instances start with independent global state.

`ExecuteNativeFunction` and `ExecuteNativeCallable` return a value or explicit
execution status with owned diagnostic text and resolved trace frames. The
returned `Value` is borrowed; managed results require a host root before another
allocation. Exported entry invocation additionally enforces the public export
and argument contract. Instance operations use the owning Isolate thread.

Native images are compiler artifacts with native pointers and target-specific
code. They are not an arbitrary-input instruction format or a sandbox. See
[native embedding](native_embedding.md) and [AOT](aot.md).

## Frames, roots and limits

Logical frames preserve source call sites, error propagation and the 1,024-frame
call-depth limit. Native entries check physical capacity before executing user
instructions and reserve 64 KiB for growth, failure reporting and unwinding.
Short calls use the ordinary native stack. When more capacity is needed, a cold
entry bridge borrows a nonmoving 1 MiB stack segment on the same thread and returns
to the original stack after the call. It neither restarts a running function nor
moves its frames, checkpoints or managed roots.

The new segment uses its own execution context with an immutable stack boundary.
It inherits the logical frame chain and takes ownership of any pending exception,
returning that ownership before leaving the segment. This preserves exception traces
and allows ordinary stack checks to remain invariant during loop optimization.
Reload processing visits each context's own frames once, excluding inherited frames.

Idle segments are reused by nesting depth and released when native control closes,
including when external safepoint endpoints outlive the execution owner. JIT and
AOT share this mechanism. The logical frame limit remains enforced across segments;
exceeding it, or entering without a safe initial stack budget, reports `StackOverflow`.
Segment allocation failure reports `OutOfMemory`. Growth occurs at Vela's native
entry boundaries; arbitrary recursion inside external C++ functions is not instrumented.

The compiler uses typed frame storage and precise shadow roots for managed values.
For synchronous closed linked code, the collector and callees only read the frame's non-moving
root values. Native optimization removes a repeated payload or tag store only when the same
SSA value is already present on every incoming path. Clears, overlapping or unknown writes,
explicit root-address escapes and unproven loop backedges invalidate that fact. This does not
remove collection boundaries or apply to reloadable or suspended frames.
Native frame aggregates larger than 4 KiB use fallible runtime storage; this
threshold is not a limit on script local variables. Typed argument storage has
a separate 4 KiB budget checked by code generation. All of these limits are
distinct from source-level integer and array semantics.

There is no 256-register or 256-specialization limit. IR value and metadata
indices use 32-bit identities. Large argument lists, live-value sets and branch
distances are tested through native generation rather than narrowed to byte-sized
operands.

Suspension retains required live values in heap-owned activations and releases
the physical call stack. Completion retires those activations; ordinary calls do
not retain an interpreter register cache. GC remains non-moving and incremental.
Its work budget does not establish a hard real-time latency bound.

## Diagnostics and verification

Runtime errors use immutable source metadata from the executing code version.
Caller positions identify the call instruction. Resolved diagnostic strings
survive code retirement. Stop requests return `ExecutionStopped` without
becoming catchable script errors; normal exceptions follow catch/finally semantics.
Closed AOT also checks control requests at script loop backedges. A loop without allocations
must still observe stop requests and host safepoint actions. These boundaries retain full
logical frames and precise roots without requiring source-line debugging or reload metadata.
Optimizations may combine checks within proven bounded regions. Observable loops preserve
the completed prefix of field writes instead of folding entire traversals as unobserved work.

Language regression tests cover full int64 and IEEE binary64 behavior, evaluation
order, GC roots, recursion, closures, interfaces, native calls and async completion.
JIT tests additionally cover both tiers, reload publication and retirement.
AOT acceptance compares source programs against JIT and exercises standalone hosts.
Benchmark frame/root metrics describe compiler plans, not measured physical stack
usage or total process memory.
