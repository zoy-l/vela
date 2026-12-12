# Vela Architecture and Contracts

This document defines Vela's design, failure semantics, and module boundaries. See
[C++ Code Rules](cpp_style.md) for C++ conventions and [Development Workflow](development_workflow.md)
for execution and validation.

## Evidence and completion scope

- Inspect existing interfaces, implementations, production callers, tests, and build relationships
  first. Do not guess interfaces or domain semantics.
- Designs, roadmaps, and explicit user steps define the complete specification. Identify all
  remaining work across producers, intermediate representations, consumers, runtime, and validation.
- Prioritize architectural correctness, clear responsibilities, and long-term maintainability.
  Do not stop at a passing local test while production paths remain incomplete.
- Do not preserve compatibility layers, competing sources of truth, fallback paths, or incomplete
  migrations just to reduce the diff.

## Module boundaries

- `compiler/frontend` owns lexing, the syntax tree, and static type semantics. Its `syntax`,
  `modules`, `builtins`, `generics`, `flow`, and `typing` directories group those responsibilities.
  `compiler/ir` owns lowering from AST to Typed IR and IR optimization. `compiler/native` provides
  shared native code generation for `compiler/aot` and `compiler/jit`. JIT owns source compilation,
  native object caching and in-process linking; AOT owns offline artifacts. `runtime` owns values,
  objects, the heap, Isolate and native execution.
- `compiler/development` owns source-session and development-session lifetimes; `compiler/repl`
  owns REPL source composition; development sessions own its JIT execution. `compiler/cli` owns
  executable entry points and consoles.
  `compiler/tooling` owns editor and source tools, grouped into `lsp`, `semantic`, `format`,
  `documentation`, and `mock`. `compiler/project` owns project configuration; `compiler/testing`
  owns source-test discovery and execution. C++ test support lives in `compiler/test_support`,
  language integration tests in `compiler/language`, and module tests beside their implementations.
- `runtime/value` owns tagged values, object layout definitions, and callable contracts.
  `runtime/heap` owns allocation, storage, GC, and host roots; `runtime/isolate` owns runtime metadata
  and external-resource lifetimes. `runtime/async` owns futures, scheduling, and execution contexts.
  `runtime/native` owns native ABI, host bindings, instances, and execution. Collection, dynamic,
  string, JSON, regular-expression, library, exception, and process responsibilities live
  in their corresponding runtime directories. `runtime/testing` contains C++ tests and test-only
  support. Runtime GN targets remain centralized in
  `runtime/BUILD.gn`; distribution headers preserve these paths beneath `include/runtime`.
- Keep dependencies unidirectional: frontend does not depend on IR or runtime; IR depends on
  frontend; native compilation connects IR and runtime contracts; runtime does not depend on compiler.
- Pass facts from the same upstream producer directly or bind them during construction.
  Intermediate layers must not create metadata mirrors solely for downstream checks.
- Type inference belongs to the frontend's shared structural constraint solver and contextual
  expression checker. Intrinsic APIs project their declared payload/callback contracts into those
  mechanisms; they must not introduce independent inference engines. Specialization owns canonical
  concrete declarations, while the semantic model supplies final signatures and call targets to
  backends and editor tooling. Inference variables never reach IR or runtime.
- Block closures retain whether the source omitted its parameter list. Contextual checking owns
  their complete callable signatures; ignored inputs create no source bindings. Trailing closure
  syntax becomes the ordinary final call argument before typing. Backends use the final semantic
  signature and never infer arity from the source parameter list.
- Standard static overload candidates retain their public spelling and a stable binding name.
  The checker selects from argument types and callable signatures before contextual checking of
  the selected declaration. Specialization, retained declarations, and Typed IR use the
  selected binding name. Semantic tools present the public name and the selected signature.
- Prefer O(1), O(log n), or O(n) algorithms and data structures. Use hashing, sorting, indexing, or
  bucketing for growing datasets; avoid unindexed nested scans.
- New abstractions must serve a concrete responsibility: semantic conversion, ownership transfer,
  constraint consolidation, failure handling, caching, synchronization, or a stable module boundary.

## Failure semantics and lifetimes

- Return explicit diagnostics for untrusted source files and external input at actual boundaries
  such as the lexer, parser, checker, and file loader. Do not silently degrade or substitute defaults.
- Return recoverable failures to the owner that can handle them. Log once at the originating
  boundary or final owner; do not repeatedly rename and propagate the same failure across layers.
- Define ownership, borrowing duration, and destruction order for `Value`, heap objects, `Isolate`,
  native images, instances, and compilation results.
- Temporary contiguous native storage uses `NativeBuffer`; external blocks participate in heap
  accounting and may trigger GC during construction. Callers root borrowed managed inputs first
  and check allocation once before borrowing the buffer. The owner and its Heap cover that borrow.
- Consumers should rely on guarantees established by types, construction, and lifetimes instead of
  repeating defensive checks at every layer. When removing redundant checks, also remove their
  result enums, branches, and tests.

JIT code memory reuses pages within reservations while preserving each reservation's identity.
Adjacent free ranges may coalesce only when they belong to the same reservation: Windows
`VirtualProtect` cannot span independent `VirtualAlloc` reservations. Abandoned links return their
uninitialized ranges to that pool. Finalized allocations return only after deallocation actions
and protection reset succeed; failed initialization or reset keeps the affected ranges unavailable
until the mapper releases their reservations. Allocation actions also run for graphs without
allocated sections, and deallocation preserves reverse action and allocation order.

### Reactive observations

`Reactive.read<T>` has a distinct language and runtime type. Its declared payload is covariant.
Contextual typing retains existing handles or defers an ordinary operand at a reader boundary.
The semantic model records each implicit read at its value consumer and Typed IR uses the getter's
existing call representation. Dynamic invocation and callable contracts accept ordinary functions.
Reusable constant readers are installed with the native program's rooted constants. Call sites
load the shared reference from the current program version.

Module-level signals and computed values use the ordinary global binding and lazy initializer.
The initializer produces a signal's payload or a computed getter. Global storage publishes a
rooted reactive cell and accesses use the existing cell operations. The getter signature carries
the computed result type. Compatible publication retains the cells and their subscriptions.
Changes to reactivity or payload type require Reload.

The reactive kernel adapts alien-signals 3.2.1's ordered links, Pending/Dirty propagation, pull
validation, shallow change confirmation and last-subscriber unwatching. Attribution and the MIT
license are retained in [ALIEN_SIGNALS_LICENSE](../runtime/reactivity/ALIEN_SIGNALS_LICENSE).
The implementation does not depend on its JavaScript package.

Active caches use Clean/Pending/Dirty observer states. A changed signal or list makes immediate
consumers Dirty and descendants Pending, stopping at already invalidated regions. Pending caches
validate dependencies in read order and stop at the first confirmed change. Dirty caches execute
their bodies directly, so switching a branch does not evaluate its obsolete inputs. Direct
evaluation does not carry a graph-validation buffer; the iterative checker owns a separate native
frame so nested getter calls do not each reserve its inline validation stack. Changed computed
results shallowly upgrade Pending consumers to Dirty. Prepared, pending and executing
memberships prevent duplicate scheduling while retaining later effect waves. An explicit read in
an update permits the next write to invalidate the refreshed region again. Notification versions
remain independent of cache validation.
Active nodes use graph state for cache validity. Releasing an observer transfers that validity to
the dormant cache's validation epoch. An active member of a shared segment uses the same storage
slot to refer to the segment head.

A stable source can reuse the invalidation order of a bounded active graph region. The graph
prepares storage during subscription activation. Replay marks direct consumers Dirty and deeper
descendants Pending only when the entire region was Clean. Small regions combine the check and
mark and restore the visited prefix if the check fails. Replay queues watches after marking, in
the ordinary traversal order. Subscription and validation-segment changes expire the plan.

A private computation coallocates its first forward record. Additional records occupy managed
blocks with stable addresses. Each block scans its live source-owner references and traces the next
block. The computation traces its inline source owner and the first block. Trimming unlinks
subscribers before recycling records, and empty blocks leave the computation's chain. The read-set
head, cursor, identity index and subscriber slots borrow record addresses. Records keep full
64-bit read epochs and source versions.
An unordered lookup scans up to three records or uses the identity map. The fourth insertion
publishes the map after populating it with all four entries. A failed insertion releases its
reserved record. Ordered reads reuse the collection cursor and match the stable source record.
Reading the cursor or its predecessor consumes the version without moving the cursor. Other
out-of-order reads relocate existing records, and successful collection trims the unused suffix.
Consumer disposal, activation rollback and cycle traversal reuse the same forward chain and its
active subscriber slots.
New reverse edges are prepared from the newly read records rather than rescanning the prefix.
When every read already has an active edge, preparation does not enter an empty activation pass.
Successful-read membership is permanent for a surviving record: each new successful evaluation
deletes every record outside its read set. The cell's last-success epoch lazily classifies records
whose membership has not yet been confirmed, avoiding a normal-path snapshot scan or repeated
success-epoch copies on warm reads. Failed caches settle retained upstream versions before becoming
Clean, preserving the original exception and allowing the next source change to propagate through
those inputs.

Every observed source has a stable record for its owner's lifetime. The first field occupies a
slot in a weak owner page. Additional fields have separate records, and the sorted index only moves
pointers. GC retires these records before reclaiming the owner. Forward dependencies borrow their
record while tracing that owner; ordered signal reads, version checks and reverse-edge removal
use the borrowed record directly. Lists continue to read versions from their private list storage.
An externally read computed cache does not allocate its own source record until another computation
collects it or a subscription observes it. First collection consumes the current cache version;
watch and binding activation establish the source before publishing their graph nodes.
Non-callable instances and reactive lists store one-based 32-bit owner handles in an otherwise
unused object metadata word. Handles identify a page and slot. A directory tracks available page
indices, and retiring the last owner frees its page. GC clears each handle before reusing its
slot. The separate 64-bit source identity increases on every registration. Registration reports
allocation failure before publishing an incomplete owner,
including exhaustion of the handle space. Callable target indices and array/string lengths retain
their own metadata roles; object headers and ordinary field offsets do not grow.
Each private computation caches its source record after registration. Computed subscriber
traversal uses that record directly. A computed read registers its outer
dependency once, then updates the retained record's version after refreshing the source.
Private fixed-layout stores bypass user-field validation while retaining managed-reference
write barriers. Their field access uses the proven inline-storage contract; user objects continue
to select inline or reloadable storage at their normal boundary. These borrowed pointers and
counters are not GC references. Runtime reference stores skip the marking slow path when an
object target is already marked, as generated stores do. Collection and sweep resumption follow
the [object-field and GC contracts](#object-fields).

Private computed layouts share their reference slots between compiler-generated and runtime
allocation. Counter and borrowed-address slots use raw payload access; the successful-epoch slot
retains its nullable tag to distinguish an absent successful read set. Dependency validation
constructs only the active prefix of its inline stack and grows through heap-accounted native
storage. Its private completion boundaries return `ExecutionStatus` directly; cached values and
failures retain the ordinary public result contract.

Closed native code can store the receiver and program of a getter that only forwards to an
immutable callable field and returns a double. Its borrowed entry executes the original getter
with its original frame and failure positions. The computation owns both references and receives
the entry's typed double payload through the same evaluation and cache publication paths.

Closed linked AOT can directly evaluate a fresh computed field when its generated constructor,
forwarding getter and borrowed callback have a single local use. Execution outside a reactive
read scope uses the original constructor and getter frames with captured values rooted in the
caller. The getter runs under the reactive read-only scope and reports failures at the original
instructions. Inside a reactive read scope the ordinary computed read collects its own identity
and versions for the enclosing computation.

A successful, current cache can return without temporary roots when no computation is active or
its dependency already matches the collection cursor. This path only updates existing dependency
records and executes neither allocation nor user code. New or reordered dependencies enter the
rooted collection path before allocation; invalidation, recursive reads and cached failures retain
their normal validation and exception boundaries.

Generated signal reads, signal writes and computed reads use typed runtime entries with the same
collection, write-permission, failure and rooting contracts as dynamic access. Closed, statically
resolved computed fields load the private cell directly from their physical slot; reloadable fields still resolve by
declaration. Callable invocation reuses the current instance when its captured state matches;
cross-version calls borrow and enter their captured instance. Complete argument lists skip
default-argument storage, while omitted/default arguments retain their validation and roots.
Zero-argument callable entries return their payload, kind and status together through Clang's
128-bit integer ABI. Windows x64 uses the corresponding two-lane integer-vector LLVM return
type; other targets use an integer. Closed dispatch, JIT entry binding and captured-instance calls
share this representation. Failures retain the original status without writing a caller's output
slot; enum and struct results keep their existing boxing boundaries.
Synchronous updates import both ordinary and borrowed callback transaction entries from canonical
runtime bitcode. The generated wrapper and callback retain their logical frames while native
inlining can combine their write checks and balanced update scopes.

A reactive delivery wave reuses an idle native execution while consecutive reads, binding commits
or callbacks share the same captured program state. Each independent invocation starts without
pending exceptions or a retained out-of-memory flag; script entries still own their logical frames.
Changing captured state destroys the old execution before releasing its instance root and borrowing
the next instance. Scheduler context and run ownership remain scoped to each observer. The wave
releases the execution before leaving its publication barrier.

Closed native images describe bounded reactive reads whose closure bodies have a fixed receiver and
perform a single reactive read. Observed computations can refresh a successful cache directly for a
nonnullable double signal or for adding a double literal or by-value capture to a nonnullable double
signal or ready computed value. A forwarding getter can use the plan when its constant field holds
the matching closure in the same program state. Binding resolves the operand. Refresh consumes the
existing dependency record's source version and publishes a change to the graph when the result
changes. Both Dirty evaluation and Pending validation can use this path.
Closed AOT can also resolve a forwarded reader's computed slot from its function number after
checking the callable's owning instance. Each array element is loaded at its original position
and consumes its own dependency version.
An ordinary watch that discards one fixed computed read and returns a scalar literal may consume
the source version and keep its result when that source already has a clean successful cache.
The compiler proves the operation and capture shape. Activation checks the actual closure and
source identity. The runtime checks for control requests, stack headroom and a valid cache before
reusing a result. When every pending watch meets those conditions and has no undelivered change,
the runtime confirms their versions directly in queue order. Cold reads and failure recovery
use the existing evaluator. A wave containing only ordinary watches can omit the binding commit
traversal after checking for a stop request.

An active single-input chain can share validation when a fixed signal read feeds a computed getter
that reads the source and returns a fixed double. The graph binds the segment from successful caches
with one subscriber per link. Signal changes invalidate the head and queue the segment's watch. A
read of the head refreshes that node. A downstream read confirms the head and the fixed result, then
reuses the downstream caches in one step. Before changing a link or executing a head or cutoff with
the general evaluator, the runtime restores each member's pending state and releases the borrowed
segment links. Each computation keeps its own result version.
A fixed chain of ordered additions can share the same invalidation traversal. The head also
accepts additions through a captured fixed reader whose binding matches the observed dependency.
Each intermediate read advances the shared validation position only as far as the requested
member. The segment publishes each changed value and its version in source order. A later write
restarts validation at the head. The watch consumes the final version through its ordinary
evaluation or a bounded preparation path. A watch that reads the fixed endpoint, increments an
ordinary integer field and returns a constant can consume the version and perform the checked
increment during preparation. The watch reads the current object from the global slot each time.
Integer overflow and control requests retain the original getter and its failure position.

A bounded, counted double sum over one signal on a captured receiver can reuse that source's
existing dependency. Refresh reads the payload once, then executes the original sequence of
floating-point additions or multiplies an integer whose partial sums are all exactly representable.
A closed native loop whose term depends on stable signal reads and at most one computed read on
each path executes its first iteration normally. With a clear observation boundary and unchanged
control epoch, it reuses that term for the remaining ordered additions.

A counted sum of two fixed readers can reuse the ordered dependencies when both inputs are ready.
The getter's immutable fields retain its array and counter. The graph borrows the reader identities
until collection and the dependency records until unlinking. Refresh checks the current array
elements, performs the checked integer increment and adds the inputs in source order. Changed
readers, stale inputs and overflow enter the original getter before any fast-path effects.

Fusion of a forwarding map and scalar sum can bind a small array from a constant global slot
to the computed getter's existing ordered dependency records. Refresh verifies the array's
current reader identities and the input caches before publishing any result. It then publishes
fixed signal reads and consumes the resulting versions in source order. Collection clears weak
reader identities before reuse and unlinking the inputs cancels the binding. An unsupported
input uses the original fused loop, including its mutation checks and failure positions.
An ordinary counted watch can consume a bound signal or reduction result in the readonly wave
before a script execution context is needed. The counter increment retains its overflow check.

An unbounded ReadyWork pump can deliver the first ready reactive wave directly when the
higher-priority microtask queues are empty. Tasks queued during the wave enter the normal
microtask selection order before later reactive work. Only watch observers allocate delivery state.
GC scans pending and prepared watches and the watch executing its effects. Queueing a new watch
and publishing a candidate value retain the incremental root barriers.

Each computed node records a reverse edge on its path to an observer. Losing that edge queues
reconciliation. If no subscribers remain, unwatching cascades iteratively. Otherwise, traversal
repairs the path to a reachable subscription or executing observer, or releases the region.
This handles cycles retained by failed or caught computations. The graph is weak and GC removes
unmarked observers before sweeping their borrowed managed records.
If collection removes a root while reverse edges are being prepared, unwatching waits for the
outermost preparation to finish and is drained on both success and rollback before returning.

Vela's adapters follow its language contract: writes publish immediately, collection/commit reject
inner writes, failed caches retain the last successful and current failed read sets, dormant
caches retain forward versions without reverse edges, and read/model preparation precedes effects.
Consequently alien-signals' inner-write Recursed/isValidLink path is replaced by the shared write
boundary; Computing/Evaluating still detect actual getter recursion and distinguish cached failure
cycles. Watch and binding lifetimes use explicit subscriptions and run ownership rather than nested
effect scopes. Graph validation is iterative; synchronous Dirty getter calls borrow nonmoving
stack segments through the shared native entry when physical capacity is exhausted, while the
logical call-depth limit remains enforced. See [reactivity](../docs/reactivity.md) for observable contracts and
[graph regression tests](../compiler/language/reactivity_graph_unittest.cc) for the adapter cases.

Computed storage layout is shared by IR, native code, debugger and runtime. The build identity
hashes base/compiler/runtime sources and headers, invalidates JIT object keys and AOT ABI identities,
and rejects older images before instantiation; changing private cell layout requires no separate
product version. Baseline/optimized reload and standalone AOT use the same kernel and GC ownership.

### Object fields

Object fields store eight-byte payloads in one contiguous region and `ValueKind` tags in a separate
region. Ordinary inline instances begin their fields in the header's otherwise unused metadata
tail; callable instances preserve that tail for their native environment and place fields after
the complete header. Reloadable instances own an `InstanceStorage` block whose initialization
states follow the tags. Inline object headers and
reloadable field blocks record their physical field counts. Native code addresses payloads
directly and reads tags when the value representation requires them. Boxed `Value` and `NativeValue`
records retain their sixteen-byte ABI; array storage follows its element layout.

`Heap::GetField` probes for a field and returns a copied value, or no value for an object without a
class layout or an out-of-range field. `Heap::LoadField` reads a field whose existence is guaranteed
by the caller's layout contract. `Heap::SetField` reports `InvalidField` when that field is absent.
Managed references in a copied field borrow the heap and require a root before the
next allocation. `ObjectFieldStorage` borrows the owner's storage; callers keep the owner rooted and
do not retain the view across migration or a safepoint that can publish a migration. Prepared
migrations register their field blocks as roots until commit or discard. Commit replaces the layout
and complete field block before releasing the previous storage.

Each Heap owns a segmented local-handle stack with stable slot addresses. Scopes own their segments,
so storing into an outer scope and releasing scopes out of creation order remain valid. GC scans
only active segments' published values; new references retain the ordinary root barrier, including
resuming incremental marking during sweep. External-root diagnostics report one stack resource per Heap,
with a stable identity and a reference count equal to the number of scopes holding segments.
Empty C++ scopes do not register roots; the Isolate must still outlive every scope. C-created scopes
register their heap-allocated lifetime separately as `NativeHandle`, including when empty.
Overflow pages participate in native-memory accounting and retire when the last scope holding
segments exits. Each scope can share ownership of its first localized immutable host root slot, from a
Persistent or error payload; further values use the segmented storage. This avoids another value
copy while retaining the root after the source Persistent is reset. One scope holds a borrow flag;
additional scopes each hold a counted reference, supporting independent destruction. These roots
remain reported as `Persistent` resources. Shared slots remain read-only; output destinations use fresh
mutable slots. `Local` borrows its Isolate directly and expires with its owning scope. Internal
localization returns an execution status, with public `Error` construction at the API boundary.
Roots for callbacks with one parameter and a matching scalar result place their bound descriptor
in the same allocation. Other roots retain their existing size. The first localization borrows that descriptor through its shared root
ownership. Other locals bind from their rooted callable. Descriptors retain addresses of mutable
captures and observe their current values on every call.
Scalar callback slow calls borrow the Isolate without retaining the caller's scope address; managed
results still use the destination scope. The public callable slow entry processes pending control
requests before executing, including closed AOT callbacks without an internal safepoint.

Pooled object pages reserve an aligned power-of-two address range and commit writable prefixes as
slots are initialized. Heap statistics count committed bytes separately from the reserved address
range. Reusing an empty page discards its obsolete free-slot chain and retains its committed
capacity. The base sweep budget for empty pages is the larger of the minimum GC threshold and the
bytes occupied by live pooled slots. A scheduled collection adds up to one empty page's committed
bytes for each size class that opened a page since the preceding sweep. The total additional budget
is capped by the configured minimum and the default GC threshold. An explicit full collection uses
the base budget.
Live slots never move or lose their backing storage. Page growth reports allocation failure before
publishing a slot, and incremental collection continues to budget complete page retirement.

Managed objects and external buffers share an exact-size cache for blocks above the pooled size
range. With a minimum GC threshold of at least 64 KiB, the cache can retain blocks up to 256 KiB
each and 512 KiB in total. A lower threshold limits each block to 64 KiB and the total to twice the
configured minimum. Cached blocks remain committed and their requested bytes leave the live
allocation budget. A collection cycle without an eligible allocation retires cached blocks
incrementally. Heap destruction releases the remaining storage.

After collection the next allocation threshold is the live size plus the larger of the configured
minimum threshold and one fifth of the live size, with saturating arithmetic. Explicit low
thresholds continue to control stress tests and embedding workloads.

Marking uses resumable scans for arrays, Map/Set entries, ValueSlots and instance reference fields.
Each work unit reads at most 2 KiB of element storage or 128 Value/reference-field slots. Inline
struct elements also resume between reference fields. Inline and reloadable instances whose
complete reference set fits that budget are scanned directly in batches of at most 64 objects.
Consecutive instances with the same layout reuse the field description and callable classification.
The batch marks the layout's program owner and can visit a newly marked child of the same layout
directly. It queues any pending child before yielding at the object or reference limit. The next
work unit reacquires the current layout.
Inline struct reference slots use the physical layout's object, string or tagged-value
representation directly within that budget.
Typed array and collection scans avoid repeated marking of equal consecutive pointers within
their current slice. ValueSlots retain the last object and string independently within a slice;
wide instance and inline-struct slices apply the same local reuse to repeated physical references.
Later slices and all writes still use the ordinary barriers.
Reactive computations and larger objects retain their resumable
payload scans. Sweeping batches at most 64 live, trivially destructible pooled or Host objects.
Every Host destructor checks the same Step deadline and yields immediately after exceeding it or
publishing a new gray reference. Other objects with external ownership get a separate work unit.
Remembered-source
registration and compaction batch at most 16 entries per work unit.
Trivial objects retired from one pool page update that page's counters and free-list head once
per batch. The batch stops at a live object, a different page or an owned payload. Reference
dispatch and the already-marked check are inline; only a newly reached object enters the marking
body. This preserves the write barriers and avoids repeated calls for shared references.

The Heap retains object identity and logical cursor state and reacquires current storage each
step. Collection mutation restarts the affected scan. Array appends preserve the scanned prefix,
and a splice that moves elements left adjusts the cursor by the displaced portion of that prefix.
A splice affecting the current inline element resets its partial field cursor. Array reversal
restarts traversal without changing the script iteration version. Instance layout replacement
restarts field traversal. Early private-array release cancels its pending
scan. New gray references during Sweep pause reclamation and resume Mark at the saved sweep
cursor. Large array writes requeue their marked owner without duplicating a gray entry.
The transition from marking to sweeping consumes a work unit, so a single-unit call yields
before reclaiming any object and lets the host publish new roots at that phase boundary.
Borrowed root enumeration, Future shared-state graphs and reactive weak-graph cleanup still have
synchronous paths. Step accepts at most 16 work units and checks a 25-microsecond deadline after every
unit. A single indivisible operation and OS scheduling can exceed this
deadline; it is a yielding policy, not a wall-clock guarantee.

Owned root sets use `RootBuffer`: values have fixed addresses and are exposed read-only;
all writes use `Set` and the Heap root barrier. Each root work unit visits at most 256 slots or
16 root buffers. A single-slot buffer stores its Value inline and visits it directly within the
same slot and registration budgets. Its fixed address covers the complete registration lifetime.
A prefix verified by `Set` to have the same root referent needs one visit. Later
writes use the root barrier and invalidate the affected prefix. String roots and fixed inline
instances with no reference fields, callable or program owner have no outgoing edges; a root slice
shares its mark-color calculation and aggregates the newly marked count. Other object roots retain
ordinary tracing. Registration-list traversal is
incremental. Destruction advances a cursor before releasing the current buffer. The local handle
stack resumes through fixed-address pages and
published segment prefixes under the same root barrier. Native materialization uses this contract for its temporary
object graph. Borrowed `RootRange` and native stack slots permit direct writes, so they retain
their synchronous start/remark scans. Contiguous root values share the same leaf marking and
promotion rules during scanning and publication. Tagged string references use this leaf rule
when tracing object fields as well. `FinishCollection` remains a synchronous lifecycle operation.
Explicit `Collect` first completes any active cycle and then starts a fresh full collection using
the current root set.

When every remaining object in a large heap is marked, the collector skips the live tail and
proceeds to cleanup. Generational survivors are promoted while marking.
Cleanup releases a retired native program's owned classes, nominals and code identities in bounded
batches after the death of all objects borrowing them. Field caches, lazily owned call signatures
and imported native-function owners share this retirement budget. Consecutive field-cache buffers
from the same pool page update the free list and page accounting together within that budget.
Reflection signature parameters,
signature slots and inherited views also consume that budget. The retired state
keeps the image owner until those batches finish. MemberTable borrows its program's fixed type table
and immutable image bytes for member names; its trivially destructible records need no name copies.
Its immutable lookup arrays are sorted by hash and source position, and queries compare the actual
receiver and name within the matching hash range. Members retain their addresses across moves.
Its arrays use the Isolate layout-buffer pool and retire in bounded slices. One cached block
is released per work unit. Layout-buffer allocation and metadata-pass completion follow the
allocator contract below.
Windows large Heap allocations reserve one contiguous address range, split it into independent
reservations of at most 512 KiB with `VirtualAlloc2` placeholders, and replace each reservation with
private committed pages. Object addresses remain stable across the range. This requires the
Windows 10 placeholder APIs. The runtime's Windows object records its `onecore.lib` dependency for
standalone static linking, and the embedding link contract exports that library.
Requested bytes stay in the allocation budget, while committed bytes include page rounding.
Direct virtual-memory ownership avoids retaining a second layer of CRT heap segments for buffers.
Retirement releases one complete reservation of at most 512 KiB per unit. It needs no separate
decommit pass over the same pages. The retirement header stays in the first
reservation until it is released. Direct release uses the original allocation size and returns
every reservation. An interrupted allocation also returns all prepared private regions and
remaining placeholders. Empty small-buffer pool pages release their complete reservation in one
unit. Heap yields after each large-block retirement unit. Pending committed bytes remain accounted
until their backing is released.
Host weak-index compaction initializes and copies bounded slot ranges; mutation cancels that
compaction and retains the current index for the next cycle. A published Host wrapper stores its
immutable key hash in the otherwise unused length word. Deletion compares object identity;
rehashing and compaction reuse the cached hash without changing the wrapper or native address.
Host-index entries use one pointer-width word: zero is empty, one is a tombstone and aligned
object addresses are live. Only live entries are decoded and dereferenced.

Native metadata collection resumes owner-table enumeration, heap/type-root enumeration, graph
closure and owner-table sweeping separately. A deferred metadata pass visits both the young and old
object chains. New managed objects and new type roots publish
metadata edges while a scan is active. A layout transaction invalidates the scan before it can
roll back borrowed metadata. Closure traversal uses an explicit queue, including wide signatures
and nested types; metadata addresses remain stable when owner-table entries are exchanged.
Signature parameter edges share a traversal dispatch and continuation within the existing edge
budget. A signature with only a signature result follows that edge directly within the same budget,
queuing its continuation at the slice boundary. Visited marks terminate cycles; parameters,
narrowing edges and mixed result types retain the general traversal. A fully collectible owner table
has no permanent seeds to scan, and a table with no
collectible entries has no owners to sweep.
After tracing type roots, a bounded membership check can prove that every collectible layout is
already reached and omit the remaining managed-object metadata scan. The check resumes by category
and logical address and compares the sets' bitmap words. Each collectible address consumes one
budget unit; marks for permanent entries require no separate scan. Permanent promotion can remove
the previous range without invalidating the logical cursor. An unreached
layout retains the ordinary heap scan; metadata graph marking performs no additional lookup.
Once closure covers every collectible entry, owner-table sweeping is skipped as well.
Collectible and visited membership group fixed addresses in 2,048-bit bitmaps indexed by a smaller
B-tree. All descriptors and code identities use one bit per pointer-aligned address.
Adjacent discoveries reuse the same bitmap without another
tree lookup. Cached bitmaps have fixed addresses even when the index moves its ownership records.
Graph discovery never rehashes the complete visited set. After sweeping, visited bitmaps release
at most 64 marked addresses from their ordered tails per work unit before the metadata pass
completes. A bitmap fully covered by that budget is returned directly without scanning its words;
its marked-address count still consumes the original budget. Empty bitmaps and index nodes use the
Isolate layout-buffer allocator and retain its
bounded backing retirement. Buffers from 32 through 4,096 bytes occupy
fixed-address size-class pages committed as needed. Returning the last buffer retires that page;
metadata collection drains its backing in bounded slices before completing. The allocator outlives
the metadata sets, graph tracer and layouts that borrow it.
Classes, nominal types and callable signatures use fixed-address layout pools. A signature stores
its first parameter inline; larger parameter arrays use the Isolate's layout-buffer allocator.
Arrays of at least 64 KiB use the same allocator's bounded virtual-memory retirement.
Temporary signature builders own their storage
independently; interned signatures and copies borrowing their allocator cannot outlive the Isolate.
Each interned signature retains its structural hash for the index, sweeping and transaction
rollback, so those paths do not hash the parameter array again. The cached hash does not
participate in signature equality or hashing.

`GcStrategy::kGenerational` is an explicit, single-threaded experiment; the default strategy is
incremental full-heap collection. Scheduled minor cycles trace young objects and remembered old
sources and promote survivors without moving them. The last full collection's live bytes set the
growth budget for the next full collection, with at most 16 intervening minor cycles. Separate
minor/full mark colors preserve full-cycle reachability after any number of minor cycles.
Unchanged RootBuffers contain only promoted references and skip minor root traversal; their
referents' young edges remain covered by the remembered set. Writes invalidate that shortcut.
Remembered-source scanning and compaction consume Step work units instead of running at once
inside collection startup or completion.
Mutable out-of-line Future, reactive and reflection state remains in the remembered set; ordinary
old-to-young stores publish through runtime and generated native write barriers. Explicit full
collection preserves the publication, weak-index and shutdown freshness contracts.

Native string descriptions carry immutable UTF-8 bytes and their compiler-computed code-point
count. Instance constants allocate only a string header and image-owner storage, borrowing the
description's bytes. Dynamic constants share ownership of the immutable image independently of
the program's managed globals; an escaped string keeps its bytes valid after the instance retires.
Static images borrow their process-lifetime storage. Ordinary strings own inline bytes, and native
code reads the representation's data pointer. Private append requires inline, unshared storage.

### Struct values and receiver locations

The frontend distinguishes structs from reference classes and resolves each concrete struct to
logical fields, flattened scalar/reference slots and field offsets. Recursive inline layouts are
rejected. Typed IR retains those layouts for aggregate registers, nested fields and contiguous
array elements. Ordinary copies, parameters and returns preserve value semantics; references
inside a value remain shared. Nullable values have a separate presence bit. Runtime boxed
snapshots preserve the same logical field contract for erased values, reflection and host handles.
GC traces managed leaves in inline fields, arrays and boxes; writes publish the required barriers.

Synchronous struct methods receive a borrowed native location descriptor with read/write callbacks
and a context owned by the caller frame. Typed IR records the root location and nested field path.
The root can be a local, captured mutable binding, global, class field or array element. Reads
resolve current storage; projected writes reread parents to preserve sibling changes after reentry.
Array descriptors retain the array and index, never a buffer pointer across calls. Reloadable
field descriptors resolve stable declarations on every access. Nullable adapters check presence
before accessing the nonnullable method receiver. Receiver register zero and addressed locals
must not participate in copy propagation; writes through them are observable state effects.

Concrete struct method calls bind directly because structs have no inheritance. Baseline calls
target the current publication through stable declarations and publication-guarded bounded bodies.
Interfaces, dynamic calls and bound methods operate on boxes. Internal synchronous declaration
arguments may transport a StructPlace marker in a separate unscanned argument record; it never
enters language Value, GC roots, async state or host arguments. Checkpoints retain the borrowed
descriptor while the original caller frame is alive. Const receivers and rvalues use defensive
copies; async receivers are value copies. Struct layout changes require Reload; method replacement uses ordinary code
version and recovery lifetimes.

Dynamic member access retains both the receiver value evaluated at that source position and its
writeback location. Null-safe access reuses that snapshot, so getters execute once and mutation
during argument evaluation cannot replace the selected receiver. Struct writes resolve the retained
location to preserve sibling changes.

### Instance dispatch

Frontend inheritance resolution supplies virtual implementation bindings for public script
instance methods and each accessor. Generic method applications materialize every applicable
override through the same worklist used for interface implementations. Class and interface
calls share selector-indexed Typed IR, callable metadata, and runtime target tables; lexical
`super`, struct, private, static, constructor, intrinsic, and immutable host entries remain direct.
Reflection uses the same selector contract. Closed AOT traces reachable selector/receiver pairs
and devirtualizes only proven targets. After pruning, it compacts image-local selector indices
across dispatch tables, virtual calls, captured method layouts and reflection targets while retaining
their declaration identities. Reloadable calls resolve stable selectors against the
current publication, while extracted method values retain the selected implementation version.
Function indices belong to the program image, including dispatch for Isolate-shared fixed layouts
such as `DateParts`. Object layouts do not duplicate those tables. Getter and setter visibility and
implementation ownership remain independent when accessors are inherited or merged.

Closed JIT and AOT share the proof of a unique selector implementation; AOT can narrow the receiver
set through reachability before applying it. Release closed JIT and AOT also bind dynamic calls
on a proven concrete receiver with exact positional arguments and rewrite proven closure calls.
The receiver and arguments retain their original evaluation order. JIT entry points callable by
name keep unrestricted parameters, including private functions available to trusted hosts.
Optimized reloadable loops may select a receiver-field body from the static class's selector
table when its fields are scalars or inline structs with scalar leaves. Its canonical-layout and initialization
guards recover at the original virtual call before any method effects. The selected body participates
in code lifetime, invalidation dependencies and reuse fingerprints, including after escape rewriting;
baseline recovery retains the original selector lookup against the current publication.

Closed linked images publish reflection-call entries only for described callable targets, including
every live implementation of a reflected virtual selector. Ordinary host entries keep their own
argument-validation ABI. Direct compiler-bound reflection calls retain their wrappers through their
code references; reloadable images retain the complete entry set.

Script parameter defaults use a trailing presence window in the ordinary native call contract.
Constructor signatures merge base parameters and own public instance fields unless a body supplies
its own super call or an explicit parameter list defines the signature. The semantic class descriptor
records field bindings and base-parameter forwarding independently of signature ownership. Field
bindings borrow resolved descriptors after inheritance merging; class nodes and completed field
tables retain stable addresses for the semantic model's lifetime. Field and super forwarding
parameters inherit their target's type and omission contract without creating body
locals. Pure field constructors retain direct field arguments and presence masks; constructors that
forward ordinary values use the same parameter/presence ABI as ordinary functions. Base defaults
remain evaluated by the base declaration. Public own fields initialize before the base call. Private
fields may initialize afterward only when transitive construction observation, including final-receiver
virtual dispatch, cannot reach them. Derived overrides revalidate ancestor proofs. All normal exits
require complete initialization. Const fields track both definite initialization and possible writes
to reject duplicate initialization through branches, loops and exception paths. Private names use
lexical declaring-class identity; inherited private slots remain physically distinct, and dynamic
private access checks that class instead of entering name-based dispatch. Changing a public name to
a private name deletes one declaration and creates another; retained references enforce the ordinary
deleted-field or deleted-global publication boundary. Constructor values, typed
JSON, reflection and editor signatures consume the resolved constructor contract.
Logical signatures distinguish defaulted parameters from their types, preserving the difference
between omission and explicit null. The callee evaluates defaults in declaration order before its
body. Static, virtual, dynamic, reflected, host, and captured-function calls supply the same presence
information. Contextual function values retain fixed visible arity and the selected code version.
Constructor values lower through ordinary construction, preserving access, inference, field
initialization, and reloadable construction barriers.

### Native host bindings

`NativeFunction::Bind<Function>` derives the host signature and AOT calling convention from the
C++ function. Native instantiation validates that signature against the external declaration before
publishing the instance. Each program state owns a fixed function-indexed descriptor table and retains
the imported bindings for its lifetime. The table uses Heap-accounted native storage and is released
with the state. Bindings remain immutable; generated functions load each used descriptor once per
invocation, including resumed invocations, without a runtime lookup call.
Host functions may take `NativeContext&` as their first argument or omit it; scripts see the same
external signature. Direct entries use one context-first ABI, and the generated C++ adapter decides
at compile time whether the host function consumes that context.

Functions use a direct AOT entry with register results only when their argument codecs, return
conversion and call cannot fail. Direct host-class arguments borrow native pointers from rooted
wrappers; checked arguments retain the managed wrapper representation.
Direct booleans follow the C++ `bool` ABI, including LLVM zero-extension attributes; checked
entries continue to encode booleans as bytes.
Context-dependent managed decoding, `std::expected` results and managed return values use a checked
entry that propagates errors and validates results, including complete Future payload contracts.
Every binding publishes complete scoped and unscoped entry descriptions. Checked bindings use the
same adapter for both; that adapter owns its handle scope. The native backend selects the description
for its code placement without testing the binding kind again to choose an address slot.
Both entries preserve logical frames, call-depth limits and GC roots during host execution.
Dynamic callable boundaries validate their arguments before entering typed native code.

`include/vela/host.h` exposes logical types, `Local`, `Persistent`, `Type`, `Entry` and `Result`.
Canonical host descriptions use the shared layout graph, resolved against an explicit instance or
development session for script nominals. Type roots retain structural metadata; captured callables
retain code versions. Named session entries resolve the current publication. Local scopes and
persistent roots share the heap root mechanism, and both success values and `Error` payloads cross
the boundary while rooted. Their native storage participates in heap accounting and external
resources obey the existing shutdown protocol. Ordinary handles remain confined to the Isolate
thread; typed completion endpoints use the scheduler's explicit cross-thread delivery contract.

Closed native images share cached layout identities. Static linked images retain their reachable
layout graph for the Isolate lifetime; successful instantiation promotes that graph once, while
failed transactions preserve the previous collection lifetime. For images with a shared owner,
the cache holds that owner weakly and traces its layout graph during metadata collection. After
the last image owner retires, only live objects and type roots retain those layouts; even an empty
nominal container must keep its element metadata valid. Host type resolution never promotes
collectible structural metadata into a permanent Isolate cache.

Generated `external class` bindings use this same signature and calling convention. Clang tooling
belongs to the independent binding generator; runtime code consumes immutable class descriptions,
logical host keys and typed entries. Registration publishes a whole module atomically. Instantiation
checks the complete public class contract, including unused members and parameter names, before
publishing any imports. JIT reuse keys include the class key, contract and hidden receiver.

Each Isolate owns its canonical host class layouts and a weak wrapper index. `ObjectKind::Host`
stores a stable native pointer outside the script field layout and remains a GC leaf. A wrapper
owns either a typed unique deleter or one shared owner; duplicate shared results reuse the wrapper
only when their control blocks match. GC removes the weak entry before releasing ownership. Host
storage, ownership records and reported external memory participate in heap accounting; construction
reserves its budget before entering the C++ constructor and retains RAII ownership until publication.
Typed method arguments borrow the pointer while the wrapper is rooted, without shared-owner copies.
After collection, the weak index shrinks to the capacity needed by its live entries. If allocating
the smaller table fails, the live index remains valid and a later collection can reclaim its excess
capacity. The next GC threshold uses the actual heap size after compaction.

Binding snapshots share descriptions, never another Isolate's wrappers or nominal pointers. A
development session freezes those bindings; script reload may retain wrappers but cannot change a
host key or public contract, replace native implementations, or migrate native storage. Bound
methods, asynchronous frames and typed AOT export handles retain the wrapper through the existing
root contracts. Host destructors must be `noexcept` and must not allocate Vela objects or reenter
script. See [native class bindings](../docs/zh-CN/native_class_bindings.md) for ownership and generator
contracts.

Each `NativeExecution` owns its `NativeContext`; it borrows the same Isolate for the execution's
lifetime. Host calls borrow that context and their managed arguments for the duration of the call.
The context constructs its handle scope on first use and releases it after each host call. Linked
AOT direct calls perform that cleanup in generated code; dynamic entries retain scoped adapters.
On Windows x64, bindings whose C++ signature accepts borrowed string views and unchanged scalar
arguments can expose the native view ABI. C++ constructs each opaque view, and generated calls copy
it for each value parameter. The compiler never assumes the standard library's member layout.
Closed synchronous AOT functions whose only successful observable operations are host calls may
borrow `host_execution` for the whole function. Reentrant executions retain their own contexts,
restore the outer execution, and preserve the caller's logical frames. Repeated direct calls can
share the linked import frame. With one host call site, linking the frame also publishes the
caller's position. A requested safepoint exposes the script frame for observation and restores the
borrowed frame and its caller position on success. Checked calls publish the caller position
before entering the ordinary import frame.

Native callbacks root explicit arguments throughout conversion and execution. Only implicit
arguments and omitted argument values need owned temporary storage; that storage and its root
registration are created together when nonempty, before encoding or allocating further inputs.
Synchronous explicit arguments share the Heap's LIFO native root chain. Publishing their populated
span uses the existing root write barrier, including immediate tracing during mark and sweep; the
previous head is restored after result conversion on every return path.

Resolved callables without explicit parameters may publish a nullary native entry. Its optional
object receiver is retained by the callable; string, nullable and value-layout receivers use the
ordinary argument ABI. The entry shares execution validation, result boxing and optimized-version
selection with other wrappers. Eager JIT, lazy compilation, code reuse and linked AOT bind the same
entry contract. Up to two scalar callback arguments use local encoded slots; references and omitted
arguments retain their rooted conversion and default-value storage. General argument buffers and
captured-version instance scopes occupy separate call frames.

Closed linked Release calls to `Reactive.update` may specialize the SDK wrapper when register
flow proves a locally created, fixed nullary closure returning void. The wrapper retains its
logical frame, call-depth check and failure position; its stack-growth bridge and continuation
enter the same specialized copy. The callback remains a code dependency, and its captured
environment stays rooted through scope exit. Unknown or reassigned callbacks use ordinary callable
binding. Nested updates, readonly rejection and unwinding share `ReactiveUpdateScope`.

Closed Release AOT emits a nullary dispatch table over its generated entries so ordinary LLVM
inlining can see small getter bodies. The runtime validates the callable's code domain and enters
its captured instance before using that table. Calls that require omitted arguments retain the
complete argument binder. Dispatch-table size participates in normal inlining costs.

Closed linked exports with one required non-null array may also publish a bounded host entry.
Its acyclic call graph contains no allocation, imports, handlers, reference-graph writes or unknown
runtime calls. The entry checks initialized globals and an input-derived instruction/iteration
budget before effects; integer-array specialization also consumes the heap's conservative range
certificate. Unsupported graphs and unprovable budgets publish no host entry. Active GC uses the
ordinary execution path.

Closed linked x86-64 images retain a portable host kernel and may publish an x86-64-v4 kernel
with a 512-bit vector-width preference. An immutable selector chooses the kernel once when the
entry is bound. Runtime detection requires the complete v2/v3/v4 CPU feature set and OS-enabled
XMM, YMM, opmask and ZMM state. The portable kernel retains the generic offline target.
Each kernel preserves the same work budget, error and observation contracts;
an entry whose complete graph cannot be inlined is removed before publication.

Release closed linked x86-64 code also versions ordinary synchronous functions without handlers
when they return a non-null integer and scan a typed array or traverse integer, double or inline
struct elements inside a loop, together with their synchronous handler-free callers.
Every version retains the complete `NativeExecution` ABI, roots, error positions, logical
frames and existing safepoints. The ordinary and nullary entries both select the function family
using the program state's immutable target, detected during instantiation. The wide family uses
direct internal calls. Every offline image includes the portable entry.

This entry receives a distinct `NativeHostContext`, never a borrowed or simulated `NativeExecution`.
Successful unobserved execution cannot collect; its unchanged input/global reference graphs retain
all borrowed references. Ordinary execution, errors and control observations enter an out-of-line
owner that publishes the complete input span and creates its own real execution. Successful
unobserved calls reserve no execution-object storage or ordinary ABI argument buffer. Deferred
source positions reconstruct the nested logical frames. A pending entry request is processed before ordinary
execution; a request observed after completed effects is processed at the recorded return position
without replay. Both captured runtime entries and public typed entries use this execution owner,
including parent depth and physical stack limits. A synchronous failure observer transfers public
errors into their rooted host representation before the owning execution is destroyed.

Captured native entries retain one instance view for their version's lifetime. A binding with one
required non-null array parameter prebinds its canonical layout and uses the shared fixed-argument
adapter; other signatures retain the complete general argument binding. Runtime and public captured
entries use this same adapter. Ordinary and observed invocations own their executions and preserve
reentrant parent frames, stack bounds, argument roots, result conversion and error capture. Explicit
host version handles root closed as well as reloadable programs and block stopping until released;
internal closed async activations continue to rely on their managed object graph.

Release closed linked code may fold bounded async computation whose intermediate Futures,
exception payloads and mutable captures remain private. The compiler evaluates typed
continuations, recovery, completion callbacks and eager wait failure in FIFO order. It records when
each callback, resume and observed-error checkpoint enters the queue, including cleanup for a success arriving
after the first failure. The ordinary entry handles pending entry requests and insufficient logical
depth. Folded continuations retain their instance and result through exact roots, preserve source
positions for control requests and honor the pump caller's per-task stopping condition. A heap
Future for an integer result stores simple owner-thread state inline when it has no run or
execution context. A shared handle,
observer or full completion record promotes that state without changing the Future's identity or
observation status. Shared Future state and its ownership control block share one allocation.
Final host-thread release transfers
state destruction to the scheduler owner before releasing that allocation. Folded activations
occupy tail storage in their managed result object. Queued work owns their destruction on execution
or cancellation. The activation's roots keep the result allocation and program live until then.
A Future first registers as an external resource when the owner publishes it as a host handle.
When a private zero-delay timer releases workers whose integer results feed a single `Future.wait`
without cleanup, the plan preserves the timer event, each worker resume, each aggregate input and
the final await. The caller receives a pending Future as soon as the timer is registered.

The scheduler merges zero-delay queues in registration order and compares their next event with the
deadline heap. Published Timer handles retain immediate owner-thread cancellation and synchronize
host cancellation with shutdown. Unpublished zero-delay callbacks without a run or execution context
use a contiguous queue. GC traces their anchors there until dequeue transfers the root to the active
stack. Scoped events retain their creation context and run ownership. A proven private registration
followed immediately by cancellation uses the scheduler without publishing a managed Timer handle.

A directly awaited private `sleep(0)` registers a timer and enqueues the continuation as a microtask
when it fires. The result remains a pending Future until that continuation runs. A continuation that
only returns an integer capture can use the result object's tail storage and reads the field at
resumption. Stack or control observation enters the generated resume entry. Unpublished zero-delay
timers can invoke bounded synchronous closures through the host leaf entry when its guard succeeds.
Failures keep their original diagnostics and the scheduler's unhandled error boundary.

An entry caller that consumes only completion may collapse an error-free linear async schedule
after checking the logical and physical stack budget. Schedules that enqueue work require an empty
microtask and checkpoint queue. A single control-request read gates the whole private schedule.
Pending requests and observable queue boundaries use the ordinary Future entry and FIFO pump.
Ordinary calls publish distinct Future objects with their canonical payload types.

A folded schedule with one constant completion can publish its continuation in the result
Future's managed tail when it starts without a run or execution context. The ordinary managed
microtask queue traces the result and program, preserves the completion boundary, and releases
the frame on execution or queue disposal. Pending requests, shared Future state and stack limits
use the same observed continuation path as other managed awaits.

Typed cancellation-token creation, cancellation and state reads call their signature-specific
runtime entries. The token retains the shared cancellation state, callback order and idempotent
cancellation contract. Dynamic operations retain their runtime type boundary.

The execution registers its exception root when it publishes an exception envelope, and releases
that root when ownership transfers to a catch handler, execution aborts, or the execution ends.

Native entry budgets separate logical depth from physical capacity. Before user instructions run,
an entry can tail-call a cold bridge that forwards its exact typed arguments onto a 1 MiB segment
on the same thread. Short calls allocate no growth argument storage. The bridge preserves the
original result ABI, errors and call position without replaying user instructions. Bounded host
graphs remain fully inlineable and contain no growth calls; their outer wrapper reserves the
whole graph's stack budget and owns growth before any effects. Each grown segment uses a child
execution context that inherits the logical frame chain and transfers exception ownership for
the duration of the call. Each execution's stack limit remains immutable, preserving invariant
loads and loop optimization. Reload traversal visits only the frames owned by each execution;
inherited frames remain owned by their original context. Bounded host contexts similarly retain
their original limits and return the child context's observed trace. Only the shared callback
limit changes during a borrowed segment and is restored on return; it is not an invariant load.
Each physical function activation snapshots its entry budget in SSA and prepays bounded leaf
capacity. Specialized leaf bodies do not read the physical budget or own a growth bridge; their
caller reserves capacity or enters the complete body before effects.

`NativeControlState` owns the stack pool, with idle segments reused by nesting depth. Closing
`NativeControl` releases its segments even if external endpoints retain the closed queue. Windows
uses reusable Fibers without permanently converting the host thread; Linux x64 and macOS arm64
use guarded mappings and ABI-preserving stack-call bridges. POSIX bounds queries observe the
active segment, and cached callback limits are checked against the current stack address.
Existing frames, checkpoints, root links and active code owners never move. The 1,024-frame
logical limit and initial safety budget remain separate from allocation failure; segment
allocation failure reports `OutOfMemory`. External C++ recursion has no generated growth checks.

Synchronous native stack roots form a LIFO chain owned by the Heap, including reloadable frames
and their synchronous recovery calls. Async frames retain independent root registration. Frames
containing loops initialize their root slots and link them on entry so loop optimizations see a fixed
root chain. Bounded, acyclic optimized synchronous frames may initialize and link their roots with
the logical trace at the first observable boundary. Linked frames restore the previous head on every
exit; a frame that never links neither clears root slots nor restores a root-chain head. Closed synchronous
frames may defer roots when their complete successful path only performs inline scalar or field
operations, initialized global access, and direct self-recursion using stack storage. These frames
retain logical trace and depth bookkeeping. The first failure temporarily roots only its initialized
live prefix while constructing the exception. Ancestors propagating an existing exception or an
exception-allocation failure must not trace their abandoned locals; an outer handler retains its
own observable values through the ordinary root plan. Instance string
constants remain rooted by program state and need no duplicate synchronous frame roots. Native
string views and collection lookup locations participate in the existing frame-size budget;
large frames use the same recoverable native storage, with sixteen-byte alignment.

AOT may execute small pure recursive calculations through a bounded leaf entry after reserving
logical depth and physical stack space. Exhausting the bound or encountering an arithmetic failure
returns to the full entry to construct the original error and trace. Eligibility excludes state
access, side effects and loops, so that this execution cannot repeat observable work. Managed
recursive bodies use complete inlined frames and retain their root and error contracts.
Closed linked AOT may unroll short recursive loops only with a proven constant iteration bound and
an expanded instruction budget that includes bounded nested loops and their remainder copies.
Nested scans retain LLVM's ordinary unrolling policy; unknown nested bounds prevent the enclosing
forced expansion. Surviving calls retain separate frames. The transformation copies iterations
without removing their checks or failure exits.
After general optimization, innermost counted loops with an invariant indirect call target may
partially unroll within a constant iteration bound and an instruction budget that includes remainder
copies. Each call retains its argument, error, frame and observation contracts.

Closed Release code may specialize direct-call bodies using integer ranges, array aliases and all
element writes. Control-flow constraints and source-constant widening establish a fixed point across
loops and recursive calls before code generation removes proven redundant bounds or overflow checks.
Exported, callable, interface, constructor and property entries contribute unrestricted parameters.
Closed JIT also treats each host-callable named entry as unrestricted. Arrays published through
globals or unknown uses retain their ordinary element domain.
Specialized bodies remain outside the NativeImage entry table. Trusted host calls to internal
functions retain the generic body and its full type-domain checks. Range proofs preserve access and
failure order, logical frames, roots and physical stack budgets. Parameter-array caches use the
generic frame budget. Closed code also reuses global-initialization facts across known calls and
loads mutable slot values from their owning instance.

Release closed linked AOT may pack an unexposed global object array into contiguous scalar records
after proving that array and element identities never escape. Each record retains its logical
uint32 element count; checked indices are saved before field addressing, preserving negative and
large-index failures. Eligibility requires complete scalar initialization, one insertion per object,
and field-only element uses within one basic block without an intervening safepoint. Unknown calls,
structural writes in readers, reflected static fields, shared insertions and observable identities
prevent packing. Ordinary
construction, logical frames, stops, arithmetic failures and GC remain in place. Appending reserves
capacity before copying the complete record and publishing length and mutation together. Image and
runtime layout descriptions carry the physical field count; record payloads contain no GC references.
Innermost record loops may partially unroll within the existing instruction budget, retaining each
check and the bounded-poll observation contract.

Closed-program lowering may replace a pure non-null integer ordering lambda with a native integer
array sort. The proof interprets only parameter comparisons, conditional selection and integer
constants over all three ordering relations, covering the complete int64 domain. Nontrivial arrays
retain an ordinary comparator entry to check logical call depth and control requests before sorting;
empty and single-element arrays do not invoke the comparator. Equal integers have no distinct
identity, so their in-place reordering preserves the stable-sort contract. Other comparators retain
the snapshot, mutation-detection and failure behavior of the general sorting path.
For a comparator that subtracts its two integer parameters, closed code with safepoint observation
checks the private snapshot's range. A certified nonnegative 31-bit domain or an actual maximum
minus minimum within signed 64-bit range permits native ordering. Wider ranges run the original
checked comparisons. The result is published only after the snapshot sort succeeds.

Reloadable baseline JIT may inline bounded scalar functions, scalar-only struct methods and scalar
receiver-field bodies called inside loops. Named inline edges check that their program state is
still the current publication before executing the body. Publication replacement and Close clear
that state. Old frames and captured callers resolve the current declaration or virtual selector.
Receiver-field bodies also require the exact canonical layout and fully initialized field storage.
The embedded bodies participate in code lifetime, caller invalidation and object-cache fingerprints for eager and
on-demand compilation. Bounded baseline callers register their logical frame at entry, allowing
stable guards to move outside loop chunks while retaining call-depth accounting. Recovery entries
generated for optimized frames retain their original full-call storage and dispatch contract.

Reloadable optimized JIT may inline small pure scalar functions, readonly array kernels and bounded
scalar receiver-field methods called inside loops. Scalar leaves are statically bounded; readonly
kernels use the shared dynamic work guard and retain ordinary safepoints when that guard does not
hold. Empty generated constructors also retain a direct leaf edge with their full stack and
observation contracts.
These direct edges retain body dependencies for code lifetime and invalidate their callers when a
callee changes; other cross-component calls retain typed entry slots. Slot selection participates in
the caller's code-reuse fingerprint. Leaf execution checks pending control requests and preserves
stack budgets; requested observation enters the complete function, while arithmetic failure
materializes its original source frame. Active callers retain baseline recovery and resume after
completed calls without replaying their effects.

Direct calls and reflection share the scalar receiver-field body. Both validate the canonical receiver
layout and fully initialized field storage before effects. Optimized direct-call guard failures
restore the caller's Instruction checkpoint before invoking the method; the baseline then resolves
the current publication and establishes the observable callee frame. Callers retain roots and
recovery state for arithmetic failures inside the shared body. Recovery descriptors and trace-frame
writes use the execution-memory alias region, distinct from script globals, field payloads and array
elements.
Global cache misses retain their original binding and initialization flow. Bounded chunks project
non-header PHIs only when their successful predecessors provide one value, retaining every original
slow path and rechecking the epoch and storage guards at each chunk boundary. Persistent observation
uses the complete method body without forcing an otherwise valid caller out of its optimized tier.
Checkpoints borrow the original frame's construction counter. Baseline recovery continues that same
counter, and every exit drains and clears it once; recovery during field initialization must not
underflow the Isolate's publication-blocking initialization count.

Script reflection caches borrow code from one publication and validate its epoch, execution program
and unique receiver layout id before calling a signature-specific entry. Caches retain neither the
receiver nor old layouts or code owners. Positional argument values are fully decoded before entering
the callee, preserving snapshots when the callee changes the argument objects or collects garbage.
Named, default and rest arguments retain the complete binding contract.

Closed linked AOT binds reflected member identity only from single-definition descriptors, immutable
global initializers and consistent no-argument return summaries. Public instance fields with primitive
or dynamic values and a statically matching non-null receiver use ordinary field storage directly;
writes retain value checks and GC barriers, including derived receivers with larger layouts. Small
scalar methods may use the existing leaf entry after full positional argument validation. Mutable
descriptors, unresolved inheritance queries and other value contracts retain general reflection.

Counted loops may share request checks and stable reflection argument guards across bounded chunks.
Both the iteration limit and successful-path instruction budget bound the observation delay.
An exact normal exit count at the latch allows chunking after loop rotation, with the original
values preserved on early exits and the final iteration. A proven symbolic maximum backedge count
allows versioning when it fits the budget. Closed linked AOT fully unrolls small field loops before
poll chunking when the iteration bound and code-size budget hold and the successful path has no
runtime calls. Unrolling retains the original slow edges and host-binding dispatch.
Guard loads must remain valid under every successful-path write; repeated writes of an already-checked
kind tag preserve that fact. Guard checks retain their short-circuit order, and a failed guard enters
the ordinary current iteration before any chunk effects. Each chunk reloads mutable arguments;
user calls, allocation and other unproven mutations retain per-iteration observation and validation.
Monotone array scans include the first or last element in the bounded chunk. If the scan
continues past the array, the original access reports the out-of-bounds index.

Default type and member lookups reuse a single descriptor-cache slot keyed by operation, name,
qualifier, result contract, execution program and publication epoch. Only lookups within the same
program populate the slot, so generic descriptor contracts never cross program-local type indices.
The cache traces its names and result through its owning program or handle, including null results;
publication invalidates both positive and negative entries. Mutable query and type-argument objects
do not participate in this cache.

An immediately consumed standard `CallArguments` construction containing an array literal of
standard `CallArgument` constructions lowers to an ordered value/name register window. These
records have no escaping identity or user constructor effects. Expression evaluation order,
conversions, GC roots, suspension and canonical recovery values remain in the ordinary IR pipeline.
Existing argument objects are snapshotted at invocation. Both representations finish decoding before
entering user code and share the same named, default, rest and constructor binding. Deleted or
withdrawn targets are resolved before argument-binding errors.

Reloadable optimized reflection may use a bounded entry for small synchronous scalar methods that
access only their receiver's scalar fields and contain no loops, allocation or user calls. The caller
checks requests and saves roots and observation state before probing the cache. The cache reuses the
caller's no-request result; a boundary that processes requests enters the complete execution path,
including persistent debugger observation. Cache construction requires the function version's
canonical receiver layout, and the entry checks that all fields are ready before performing any
effects. This bounded fragment reuses the caller's safety boundary;
ordinary entries keep their full safepoints. Successful scalar-field fragments register neither
roots nor recovery snapshots. Direct callers save their observation state on the complete-call,
guard-recovery and failure paths. Reflection callers retain their existing observation boundary.
Both callers reserve physical stack space before entering the fragment, which still checks logical
depth. Insufficient physical space enters the complete body before effects. Arithmetic failures return
their source position in the result slot; the caller materializes the original frame without replaying
completed writes. Unready fields and noncanonical layouts enter
the ordinary binding and execution path before any bounded-body effects occur.

String constants are borrowed from the current execution instance's immutable constant pool.
Publication retains old pools with their instances, and host reentry restores the caller's instance.
Generated bodies borrow their entry program state once per invocation. Active calls retain that
state; nested instance scopes restore the caller before returning, so repeated loads do not require
an invariant-memory claim about the mutable execution instance field.
Synchronous frames need no duplicate root for values derived solely from that pool and null through
copies. Closed linked AOT with safepoint-only observation also applies this ownership proof to global
slots proven readonly by the shared global analysis. Every derivation must reach a known instance
root or null; an unknown definition invalidates its entire copy chain. Parameters, mutable-global
loads, field reads and recovery materialization do not acquire this proof, and async frames retain
their ordinary roots.

Closed linked AOT can append into a string accumulator whose intermediate values stay private
throughout the loop. The first nonempty append allocates owned storage. Generated code updates the
bytes and lengths in place when that storage has room. Growth retains both operands across GC and
reports allocation failure at the original append instruction.

Linked code can append a short UTF-8 literal to a mutable string with a fixed-width copy when
its current buffer has room. The runtime owns growth and allocation failure.

The same AOT frame plan can keep bounded ASCII interpolation bytes private. Producers have a
proven maximum size and each value dies before its slot can be reused. A supported consumer reads
the bytes in place for comparison, length, a constant ASCII byte search or a numeric parse. Slicing
checks the original indices and allocates only its result. Numeric parsing uses the shared language
parser and preserves the standard wrapper's stack budget and failure frame. Closed Release JIT and
AOT can also pack private JSON records and borrow the parsed document or the result and its
diagnostics in frame-owned storage. The generated frame releases that storage on exit.

Typed JSON parsing handles scalar roots through the shared type check and scalar materializer
after the parser has validated all numeric tokens. Container roots validate their complete value
tree before invoking constructors. Their tasks, postorder, values, mapped fields and scalar-array
bindings share one Heap-accounted aligned workspace. External workspaces borrow their storage
exclusively and charge the requested bytes during the borrow. At the default GC threshold and
above, the Heap can retain one workspace above the normal large-block cache limit and up to
2 MiB. Returned storage stays committed until reuse, replacement, or retirement during an idle
collection cycle. Nested decodes have independent borrows. Private result parsing binds validated
scalar constructors for every reachable class plan, including scalar leaves beneath nested classes.

Initialization depth is owned by `NativeControlState`; generated construction boundaries and runtime
scopes update that same counter, including failure cleanup, so publication cannot expose partial
construction.

Repeated field traversals may be folded only when every object receives identical independent
updates, the increment fields remain immutable, and no failure can observe an enlarged update
prefix. Initialization is preserved as a separate first iteration. Floating additions retain their
original order. An AOT Map get/set pair may reuse its lookup only when the get dominates the set,
the map and key have unchanged single-definition origins, and every intervening path avoids state
access, allocation and user calls. Existing untagged integer entries can then be written directly;
insertions retain the normal allocation, GC, iteration-order and failure behavior.

Ordered collections append entries at increasing physical indices and keep only live entries in
their insertion-order chain. Growth and snapshots copy matching element representations directly;
snapshots publish reference leaves through the array write barrier and invalidate uncertified
integer-range facts. Capacity-preserving compaction reuses the existing buffer without allocation,
copies entries toward its beginning before rebuilding links and buckets, and retains the structural
mutation contract. Snapshot arrays own independent storage; different destination layouts retain
their element conversion and validation.

Typed Set insertion reuses the ordered table insertion and failure paths. Integer and string keys
can enter with their native representation. Typed membership compares ordinary object keys by
identity and uses value semantics for structs, enums and reflection handles. Borrowed struct
queries and non-null struct deletion inspect the stored field buffer without materializing a key.
Membership in a collection with a matching nominal key can pass one or two required integer
fields in registers. Boxed and borrowed keys use the same hash and equality rules. Pure numeric
Map literals can reserve their count of distinct constant keys before inserting in source order.
Snapshots of matching non-null structs containing only full-width integer or double leaves copy
the consecutive boxed payloads into the independent inline array.

Membership for a fixed inline integer struct compares its consecutive payload bytes and integer
tags directly. Reference-class Set insertion and collection deletion retain typed object keys
through hashing and lookup. Ordinary objects use identity, while structs, enums and reflection
identities continue to use their value-key contracts.

Membership whose static class has ordinary instance identity reads the typed pointer directly
without classifying its runtime layout on every query. Double Map keys likewise keep their native
representation through lookup and insertion. Their hash canonicalizes NaNs and signed zero, and
tagged maps retain the distinction between integer and double keys.

Linked Release AOT imports selected integer/string Map reads, typed Map and Set writes, collection sizes,
Map/Set membership queries, nullary callable dispatch, array slices, frame-owned array release,
reactive reads, signal writes and fixed update closures from the same runtime C++ sources.
`runtime:runtime_helpers_bitcode` derives their bitcode from the
runtime compilation database and tracks compiler and header dependencies. `compiler/native`
validates the build identity, target layout and helper signatures before importing the definitions;
an incompatible resource is a compilation error. Imported definitions belong to that AOT module,
while external state such as the hash seed remains owned by the runtime. Only bodies without
target-specific intrinsics or inline assembly shed Clang CPU attributes for legalization under the
AOT target. The import preserves source `noinline` and `optnone` constraints and does not add global
initialization. The shared runtime ABI remains the entry for dynamic code and lower optimization
levels.

Native array clear writes the logical length and increments the mutation version only for a
nonempty array. Capacity and the conservative integer-range certificate stay unchanged; GC traces
only the logical prefix, including nullable references and inline struct leaves. Typed slices keep
relative-index clamping, the rooted source, complete initialization before publication, ordinary
allocation limits and Heap statistics. The slice copies its initialized byte range into independent
storage before publication.

Closed linked synchronous frames may own an entry-block slice or private map/filter result whose
single-definition aliases never escape. A slice that stays at the head of the allocation chain
can release its header and buffer together at successful frame exit. When later allocations or
callbacks can collect, the frame keeps the result rooted through its last successful return.
It can release the external buffer at that point even when GC owns the header or later allocations
precede it. An observed frame or failed call leaves the complete array under ordinary GC ownership.
Debug-register snapshots, async frames and reloadable code use the ordinary lifetime.

Closed linked code with safepoint-only observation gives scalar Map queries without a located
get/set cache a separate frame-planned result span. Decoding copies the result into its typed local
before subsequent collecting operations. This temporary follows the ordinary auxiliary storage
budget and heap-frame path; it is not shared with lazy initialization or failure envelopes.

Untagged integer arrays track nonnegative 31-bit, signed 32-bit or unknown element ranges.
Zero-initialized arrays and `codePoints()` snapshots establish the nonnegative range. Native
code and the host API decode code points directly into a new array before publishing it. Slices and
splices transfer only facts already held by their sources. Exposing a mutable
`Heap::IntegerElements` view permanently makes that array's fact unknown, including after clearing
or later narrow writes. Generated writes and inline pushes widen the range when needed. A static
proof of the entire alias group's range elides that check. An integer equality search can reject a
needle outside a certified range before scanning elements.

Bounded integer reductions validate `0 <= start < bound <= length` against the same array's current
length. A certified array sum uses the initial value's range to prove that every prefix fits.
A certified sum weighted by the one-based index checks the remaining accumulator capacity against
the maximum weight and the chunk length. Signed 32-bit elements use the distance to the nearer
signed endpoint to prove every prefix fits, including prefixes before later cancellation.
The original checked loop handles unproven weighted sums.
Unweighted sums may try a bounded scan when the certified path is unavailable. Later passes cannot
repeat a scan within the same polling budget. Proven-safe reductions commit final field writes and
invariant root or execution descriptors after validation. The checked paths preserve completed
field-write prefixes and report overflow at the original instruction.

Closed code can sum a nonnegative integer array in bounded segments when a `forEach` callback
only adds its element to an ordinary captured integer. Each segment validates the mutation
version, call depth, native stack, pending requests and accumulator range before committing the
new total. If a guard fails, ordinary callbacks resume at the segment's first element and
preserve the accumulator at the first failing add.

Closed linked AOT may stage scalar double field writes within an innermost loop that has one normal
iteration path and no successful calls, collection or observation. Runtime disjointness guards cover
every uncertain alias between written and readonly locations. A required first traversal executes
with its original checks before its stable array-element pointers are reused. Field updates are
carried in SSA and committed at the latch. Ordinarily, an early exit commits the completed write
prefix before entering the error or recovery path. The optimizer can combine double zero guards
when they account for all non-latch exits, every write is staged and each speculated field load
uses an address that was accessed on the executed entry path and remains valid. A single
reduction checks for zero before writing to memory. A failed reduction discards the staged
updates and runs the original iteration from its entry values, so the original failure edge
observes exactly the writes completed before the first failing guard. Polling boundaries and
floating-point operation order within each result are preserved. Code-size budgets cover peeling,
cloning, alias checks and exit commits.

After SIMD packing, scalar nonzero comparisons in floating-field loops can test the binary64 bits
with the sign bit shifted out, or use an unordered greater-than comparison for known nonnegative
values. Both signed zeros fail the division guard. Subnormals, NaNs and infinities follow the
original comparison.

Development-session entry lookup caches a borrowed target from the current publication and validates
its revision before reuse. Publication and stopping clear that cache before old state can retire;
the cache owns no GC root or code version. Public exported calls and trusted internal entry calls
retain distinct access checks. An omitted internal-entry module selects the session's entry module.

### Source-test mocks

`sdk:mock` owns interaction history, matching, responses, verification and call observations in
ordinary script objects. Generated adapters retain the original interface signatures and provide
separate call-pattern methods. The generator reads the production bound module graph, checks its
output before atomic publication, and never evaluates source initializers or test registration.

The core runtime exposes ordinary callable inspection and resolved source traces.
`compiler/testing` owns test registration, mock-specific inspection, test trace serialization and
the test-context bridge. JIT installs their separate development-only native entry; the production
runtime archive and its header dependency graph exclude this support. Production AOT rejects
`sdk:test` and `sdk:mock` before pruning, including imports whose testing functions are unused.
Test drivers attach their borrowed bridge with scoped, typed `runtime::HostData`; nested attachments
restore the previous value, remain Isolate-local and do not replace GC roots.
Matchers and responses execute in normal script frames. Each mock session belongs to one real test
scope; the suite invokes its internal finalizers after all user cleanup and teardown callbacks,
before `testDone`. Call observations reuse tracked asynchronous expectations and retain their
registration context when errors are forwarded. Reporters receive copied strings, numbers and
resolved frames; interaction records do not retain machine-code owners. See
[the testing contract](../docs/zh-CN/testing.md#12-mock-扩展) for the public API and failure
categories.

## Array predicate contracts

Boolean function bodies infer independent true and false first-parameter refinements from all
successful return paths through the shared flow checker. Assignment to that parameter, including
writes from a closure, invalidates the proof. Immutable condition aliases store branch facts by
binding identity in the transactional refinement state; writes invalidate dependent aliases.
Calls and suspension invalidate facts for captured bindings assigned anywhere in their lexical
scope, including owner writes during an asynchronous closure's suspension. Captures without
assignments retain refinements across calls and suspension; mutable captures still share storage
so owner assignments remain visible.
Function values retain both contracts through layout descriptions, native images,
serialization, AOT reachability and runtime signature interning. Erasing a refinement to an
ordinary boolean function type is allowed; it cannot manufacture a stronger predicate.
Virtual dispatch cannot acquire a refinement solely from a base implementation's body.
Array filter and find consume the same proof. Filter allocates storage for the refined element
type, including dynamic dispatch; find retains the element read before the callback and returns
its nullable refined type. Both check structural mutation after every callback and before any
short-circuit return. Includes scans the existing element representation without allocation,
using language equality with NaN matching NaN.

For closed code with safepoint-only observation, non-null integer equality predicates may scan for
a literal or a captured immutable integer. A pure less-than predicate may compact matching integers
into a fresh reserved result. Each bounded segment checks logical depth, physical stack space,
control requests and the source mutation version. A failed guard enters the original callback
with the element already read and checks structural mutation after its return. Empty inputs call
no predicate. Filter reserves the input length and publishes only initialized elements.

String grapheme snapshots segment the rooted input once and retain both byte and code-point
boundaries until the result array is populated. Each segment is an owned immutable string.
Unicode lowercase checks the adjacent cased context only for capital sigma, skipping ignorable
code points in both directions. Regular expression captures use a temporary byte-to-code-point
index for non-ASCII input and reuse capture lengths when allocating group strings.

## Assertion boundaries and cleanup

- Syntax, type, file, and runtime data errors that users can trigger must not cause fatal assertions.
  Return diagnostics or an explicit execution status.
- Assertions are only for development contracts established by code structure and internal
  lifetimes. They do not replace input validation or runtime error handling.
- After every change, clean up obsolete fields, APIs without production callers, temporary output,
  stale comments, and caches along the compiler -> IR -> native code -> runtime call chain.
