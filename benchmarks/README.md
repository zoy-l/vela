# Vela benchmarks

Google Benchmark runs production JIT, AOT and shared-runtime workloads.
`//benchmarks:vela_benchmarks` contains source execution, runtime, tooling and
C++ comparisons. `//benchmarks:vela_aot_benchmarks` contains offline AOT,
reloadable JIT, generic, Map-literal and escape-analysis workloads.
`//benchmarks:vela_production_benchmarks` contains paired AOT and independent C++
containers, typed JSON, coroutines and retained-graph workloads; it does not link the JIT/compiler.
Dependencies and versions are pinned in `DEPS`.

```powershell
python -m tools.vl build release benchmarks
python -m tools.vl bench -- --benchmark_list_tests
python -m tools.vl bench -- --benchmark_filter=^jit/function_calls$ --benchmark_repetitions=5
python -m tools.vl bench --compare
python -m tools.vl bench --native-compare
python -m tools.vl bench --aot-compare
python -m tools.vl bench --jit-compare
python -m tools.vl bench --escape-compare
python -m tools.vl bench --gc-report
python -m tools.vl bench --gc-pause-report --gc-highest-priority
python -m tools.vl bench --gc-pause-report --gc-pro-audio-priority
python -m tools.vl bench -- --benchmark_filter=^gc/generational_stream/ --benchmark_repetitions=7
python -m tools.vl bench -- --benchmark_filter=^gc/root_buffer/ --benchmark_repetitions=7
python -m tools.vl bench --reflection-compare
python -m tools.vl bench --production-compare --retain
python -m tools.vl bench --production-coverage
python -m tools.vl bench --production-soak --soak-seconds=60
```

The runner builds Release by default. Arguments after `--` are passed to Google
Benchmark. Report modes default to seven repetitions, a 0.2-second minimum
measurement and random interleaving. `--report=PATH.json` selects their JSON
destination; the matching Markdown report separates time and memory.

Release C++ targets use the shared `//build/config:vela_defaults` optimization
settings: `/clang:-O3` with clang-cl on Windows and `-O3` on macOS/Linux. Benchmark
targets use the same settings as the SDK; they do not override optimization locally.

The single-threaded generational experiment uses the runtime Heap and native write barriers.
`gc/generational_stream/` measures 34 scheduled cycles, including periodic full cycles.
`gc/root_buffer/` measures complete cycles with 1,048,576 tracked root slots, both repeated and
distinct references. The legacy `gc/root_scan/` cases scan borrowed roots synchronously.

## GC pause and RSS acceptance

`--gc-pause-report` checks raw wall time for every registered GC call. The complete timing scope,
Windows priority and affinity procedure, calibration samples, and standalone RSS acceptance are
documented in the [GC pause measurement guide](../docs/en/non_moving_gc.md). The
[Simplified Chinese guide](../docs/zh-CN/non_moving_gc.md) carries the same instructions.

Use `python -m tools.vl bench --memory-report --gc-strategy=generational` for the registered
standalone RSS workloads with the experimental collector. The native production benchmark also
accepts `--gc=generational`; omit it for the default incremental strategy.

## Production AOT versus C++

`--production-compare` measures 268 workloads in [production/]: 267 AOT/C++ ratio pairs and one
unpaired control. It also collects the existing AOT/C++ suites and runs duration-based soaks. It uses
the production AOT CLI and ordinary Release C++ optimization. Compilation and warm-up are excluded.
Complete invocations, result consumption, owned result allocation, C++ destruction, Vela automatic
GC and asynchronous completion are timed. Production defaults and language semantics are unchanged.

| Family | Contract |
| --- | --- |
| Original containers (22 pairs, one control) | Fresh filter results with natural growth and order-sensitive checksums; late/missing find/includes; object identity, struct equality and tagged numeric values; narrowed filter; empty/small/large/duplicate/dynamic/nested Map literals; NaN and signed-zero equality. Missing searches stay inside the declared nonnegative integer range but outside the array contents. The empty Map remains visible on both backends as an entry-cost control because C++ folds its construction to a constant; it has no AOT/C++ ratio and is excluded from the geometric mean. |
| Set and mutable Map (86 pairs) | Build, duplicate insertion, hit/miss, deletion, clearing, iteration, delete/reinsert ordering, Map get/update/keys and Set union/intersection/difference. Integer sets use 64/4,096 keys; other cases use string, object-identity, struct-value and tagged dynamic keys. Set checks NaN, signed zero and distinct integer/double keys. Ordered C++ storage combines reusable contiguous nodes with an Abseil hash index; Set nodes carry no Map payload. |
| Array builtins (88 pairs) | map, reduce, forEach, some/every/findIndex/find/includes at first/middle/last/missing positions; 0%/100% filter, captured callbacks, double and struct results; default/comparator/descending sort, slice/fill/reverse, batched push/unshift, pop/shift/clear/reserve/splice. Inputs have 64/4,096 elements. The 0% filter uses values 1..N with a `< 1` predicate, forcing a full scan while producing an empty result. Default sort uses lexical text order on both sides; comparator cases use numeric order. |
| Strings and Unicode (18 pairs) | Concatenation, interpolation, join, builder, full lower/upper casing, code points, graphemes and grapheme slicing. Both consume owned outputs using a corpus with Chinese, combining marks, emoji/ZWJ sequences, expanding case mappings and contextual Greek sigma. C++ uses ordinary strings/vectors, pinned utf8proc segmentation and shared generated Unicode mapping data; it does not call Vela Heap operations. |
| Typed JSON (26 pairs) | Shared serialized bytes; scalar/object/arrays from 1 to 4,096 records; escaped Unicode text, generic depth 8/32 and schema width 8/32. Both use pinned yyjson syntax parsing. C++ creates owned structs/strings/vectors; Vela uses `JSON.safeParse<T>`. Field presence, unknown fields, types and numeric limits are checked. Errors require matching code/path/expected/actual and byte offset, including UTF-8 before failure. Constructors run only after complete batch validation; early/late failures construct nothing. Valid int64 limits, overflow/underflow and syntax errors are included. |
| Async (22 pairs) | Eager start, completed await, queued suspension/resumption, continuation chains, fanout, zero-delay and 1 ms timers at 1/100/1,000 tasks; failure propagation/recovery/finally, partial-wait cleanup, idempotent cancellation, canceled timers and timeout replacement. `then_chain/64` records every callback input on both sides and checks the callback count and checksum, preventing a pure arithmetic chain from standing in for 64 callback executions. C++ uses standard coroutines, `std::expected` with owned failure payloads, a FIFO ready queue and a deadline/sequence timer heap, independently of Vela Future/scheduler. C++ exceptions are disabled by the project. |
| Long run (5 pairs) | A 64-slot owned-record ring at two widths, bounded Set/Map turnover, 64 suspended tasks with completion/replacement, and repeated typed JSON decoding. Each invocation validates its result; retained fixtures validate their live graph and release owned state through fixture-specific cleanup. Allocation passes check a stable plateau and final cleanup; Vela permits at most 4 KiB plateau growth for generation-string lengths/allocation granularity. |

Readonly Array and collection lookup inputs are prepared before timing. Mutating Array cases copy
the input inside each invocation. Set/Map mutation, iteration and combination cases construct fresh
inputs inside each invocation and materialize ordered result snapshots; their times are complete
workload costs, not isolated operation latency. String cases include output code-point validation.
Normal compiler elimination, value storage and C++ small-string optimization remain enabled.

Nonzero timer cases also report callback count and mean/maximum lateness relative to their scheduled
deadline. A benchmark-only probe takes the target immediately before scheduling and arrival at
callback entry. These observations do not impose a real-time guarantee or change runtime policy.

The async comparison reuses an initialized scheduler on each backend. The AOT entry returns a
Future and the C++ entry returns an owning coroutine handle. The timed loop drives the ready
queue through completion and checks the result.

Throughput uses normal allocators, seven repetitions, random interleaving and a 0.2-second minimum
by default. Each latency/allocation backend, case and repetition then runs in its own fresh process.
Latency uses 2,048 invocations; allocation accounting uses 256. Long-run profiles use 100,000
invocations per process instead. Override these with `--profile-samples`, `--allocation-samples`
and `--longrun-samples`. Reports retain actual counts and durations. A full selection also measures
the existing suites and all five long-run workloads for both backends, with `--soak-seconds=60` by
default. A smaller paired selection runs only its throughput and isolated profiles:

```powershell
python -m tools.vl bench --production-compare --profile-samples=256 --allocation-samples=64 -- --benchmark_filter='^production/(cpp|aot)/json/' --benchmark_repetitions=3
```

The Markdown report separates throughput, p50/p95/p99/max latency and memory. JSON retains
per-case medians and CV. Latencies include clock cost and use nearest-rank quantiles per process;
reported quantiles are medians across repetitions. The sample buffer is allocated and initialized
before the resident baseline. No host-entry cost is subtracted. Instrumented allocation timings
never enter throughput ratios.

C++ allocation profiles use counted allocators for owned container/string storage, coroutine
frames/queues, yyjson arenas and copied input. Vela profiles count Heap-managed allocations and
Heap-accounted external buffers. Both count successful allocation requests and requested bytes,
not allocator metadata, instrumentation bookkeeping or universal process malloc calls. Their allocation scopes differ and are
labeled separately. Whole-process resident baseline/current/lifetime peak are measured in the
uninstrumented latency process. Peak RSS growth is lifetime high-water minus post-warm-up RSS;
it is not a resettable allocator peak. C++ RAII/SSO/value storage and Vela GC remain natural.

Without `--report`, output goes to an OS temporary directory. `--report=PATH.json` writes an aggregate
JSON and Markdown report, with raw process samples in a sibling `PATH-samples` directory.
`--retain` requires the complete paired suite, all repetitions, valid checksums, complete profile
counts and cleanup checks; only then does it atomically promote the aggregate to
[rolling_summary.json](results/rolling_summary.json). A different predecessor suite is marked
non-comparable. See [retention rules](../.agents/benchmark_results.md).

Existing async C++ cases in [aot_benchmark.cc](aot_benchmark.cc) remain shared-Vela-runtime controls.
The independent production references are explicitly named `production/cpp/async/*`.

`--production-coverage` checks the generated registry against both registered backends and the
required contract groups. The integrated report includes 83 existing AOT/C++ workload pairs
(including the shared-runtime async control), 14 native free-call pairs, 20 native class-call pairs,
eight reflection references and five saved-callback references. Qualified reflection/callback
references, shared-runtime controls and direct ABI references have separate ratio summaries.
Unpaired/alternative controls retain measurements without fabricated C++ ratios. Existing suites
retain their timing units and validators; their throughput-only records have no invented memory
or tail-latency values.

The integrated run also collects every registered `reactivity/*` signal and reactive-list case.
These optimized-JIT and shared-runtime controls appear individually in the report, with medians
and variation per benchmark iteration. JSON retains their original lifecycle and allocation
counters. They have no independent C++ reference and do not enter AOT/C++ ratio summaries.

`--production-soak` runs each selected long-run case/backend in a fresh process. A fixed 65,536-call
buffer exports every latency window to JSONL, and RSS snapshots are taken about once per second.
Reports show the last window's p95/p99 and the worst window's p99, not a pooled run-wide percentile.
Sampling, sorting and serialization are outside call latency. Google Benchmark uses accumulated
manual call time for its minimum duration, so wall time can exceed the requested seconds. Binary
hashes, exact commands, call counts, durations and complete timeline paths are retained in reports.
Use a short duration for runner verification, not as evidence of long-term stability:

```powershell
python -m tools.vl bench --production-soak --soak-seconds=60 -- --benchmark_filter='^production/(cpp|aot)/longrun/collections/'
```

## Math and UTF-8 byte APIs versus C++

The ordinary `--compare` suite includes `math_atan2`, `math_cbrt`, `math_hypot`,
`math_remainder`, `string_boundary`, `string_slice_bytes`, `string_replace_bytes`,
`string_byte_offset`, and `string_trim`, each with 256 and 2,048 operations.
Their independently compiled C++ kernels live in
[standard_api_workloads.cc](standard_api_workloads.cc), paired with identical
Vela inputs in [workloads/](workloads/). To select only these pairs:

```powershell
python -m tools.vl bench --compare -- --benchmark_filter='^compare/(cpp|jit)/(math_(atan2|cbrt|hypot|remainder)|string_(boundary|slice_bytes|replace_bytes|byte_offset|trim))/'
```

Input preparation, source compilation, and warm-up are excluded from steady timing.
Cold execution and compilation have separate existing registrations. Both backends
check the same complete-iteration checksum. Math uses matching C++ standard functions,
double conversions and rounded integer checksums; signed and varying operands prevent
constant folding of the complete workload.

Strings contain ASCII, Chinese, emoji, combining marks, and embedded NUL. The boundary
case also probes invalid positions. Slices exceed common C++ small-string storage;
replacement reserves one final result. Both backends perform byte-boundary validation
and account for output code-point length. Offset conversion retains the same position
cache and nearest-endpoint strategy. Trim mixes unchanged, padded, and all-whitespace
inputs under the same Unicode White_Space contract.

C++ results use ordinary `std::string` allocation/destruction; Vela uses its managed
heap and automatic GC. Those lifecycle differences remain timed and are stated in the
report's per-workload baseline notes. Heap counters report Vela bytes and allocation
counts per complete workload, peak live growth, and post-collection retention; they
are not C++ heap measurements or isolated GC timings. This suite is a
C++ versus closed-JIT comparison, with no AOT performance claim. Retained measurements
change only after an actual complete successful run.

The measured nine-API comparison is documented in
[Math and UTF-8 string API benchmarks](../docs/zh-CN/standard_api_benchmarks.md).

## Runtime reflection

`python -m tools.vl bench --reflection-compare` measures ordinary access, `dynamic`,
reflection and a hand-registered C++ reference across offline AOT and three JIT modes.
The generated report is `out/benchmarks/reflection_comparison.md`; raw JSON remains beside it. To select
a smaller comparison, pass a Google Benchmark filter after `--`:

```powershell
python -m tools.vl bench --reflection-compare -- --benchmark_filter=^reflection/optimized/field/
```

[reflection_benchmark.cc](reflection_benchmark.cc) uses the shared sources and case definitions in
[reflection/](reflection/), with annotations `[Reflect]` and `Button extends Reflect`.
`aot` links native objects emitted through `vela build --emit=obj`; `closed` uses closed-program JIT;
`baseline` and `optimized` use reloadable SourceSession images and published
named entries. Compilation, publication, runtime input preparation and warm-up
are excluded from steady measurements. Each sample uses a fresh Isolate and a
shared immutable image. Automatic GC remains timed.

All four modes use identical generated sources, inputs and result checks. Module filters use the
actual module name from type metadata, including absolute AOT source paths. Offline object sizes
are reported separately from JIT image/executable memory and managed allocation counters. Cases
sharing one source program share its object; their reported object sizes must not be summed.

| Strategy | Work inside each operation |
| --- | --- |
| `field/direct`, `field/dynamic` | Write and read one int field |
| `call/direct`, `call/dynamic` | Call one method with an int and consume its int result |
| `cached` | Reuse the member descriptor; calls also reuse `CallArguments` |
| `call/packed` | Reuse the descriptor; create arguments for each call |
| `member_lookup` | Find the member, then access it; calls create arguments |
| `type_member_lookup` | Find the type and member, then access it; calls create arguments |
| `query/*` | Run `Reflect.findMethods<Button>()` and consume the result count |
| `unused/registered_direct` | Add only `[Reflect]` to the ordinary source; record metadata and index retention |

Lookup, metadata enumeration and construction have separate cases. Queries
hold eight matches constant while varying background registered methods from
64 to 1,024; they then hold 1,024 background methods constant while varying
matches from zero to 256. Module and missing-module filters are also measured.
An untimed verifier checks result order, method invocation and independent
attribute data copies. Timed queries include result materialization.

Reported ns/op includes loop work, result checks and one Vela host entry per
128 operations (eight for queries). It is an amortized workload cost. Managed
B/op counts Vela Heap allocations, including accounted external blocks. No host
overhead is subtracted. Direct controls retain normal compiler optimization.
Registered images prepare their reflection index during instantiation; this
setup is outside steady timing and remains visible in heap counters. Unregistered
controls must contain neither a runtime reflection index nor a member directory.

[reflection_cpp_benchmark.cc](reflection_cpp_benchmark.cc) uses hash tables,
accessor/invoke function pointers, tagged ints and success/error checks. Its
fixed `Counter&` receiver and single positional int signature omit Vela's GC,
reload lifecycle, named/default arguments and general type checks. Its ratios
are qualified reference comparisons. Vela's C++ host reflection API is outside the steady suite.

The resource case times 16 source publications, old-handle invocation and forced
collection per sample, checking that only one image remains. Its first submission
repeats the initial source. It includes compilation and
publication; compare it separately from steady operations. Verified aggregates
follow the [result retention rules](../.agents/benchmark_results.md).

## Source execution and runtime workloads

[execution_benchmark.cc](execution_benchmark.cc) supplies `compile/<workload>`,
`first_execute/*` and `jit/*` cases for integer/double loops, calls, closures,
fields, arrays, collections, exceptions, strings and the standard library.

- Compilation includes source preparation, a fresh JIT engine, LLVM optimization
  and linking, but excludes source-file I/O.
- First execution uses a fresh native instance. Compilation, instantiation and
  destruction are excluded from the measured invocation.
- Steady execution compiles once, checks a warm-up, and invokes the same instance.
  Normal allocation and incremental GC remain timed.

Each execution checks its result. Heap counters distinguish live allocation,
committed storage, post-collection retention and object counts.
`register_bytes` is not a native-runtime metric.

[native_analysis_benchmark.cc](native_analysis_benchmark.cc) supplies the shared
compiler microbenchmarks `compile/native/repeated_leaf/*`,
`compile/native/mixed_component`, `compile/native/nonrecursive` and
`compile/native/recursive_over_budget`. They measure call planning or recursive
inlining analysis over prepared IR and check the resulting plan or unchanged
function. Repeated-leaf arguments select calls per caller and the number of
callers sharing one callee. Source preparation, code generation and linking are excluded. Run them
with `python -m tools.vl bench -- --benchmark_filter=^compile/native/`.
These standalone compiler measurements have no language comparison report.

[jit_policy_benchmark.cc](jit_policy_benchmark.cc) compares the existing LLVM O3, lightweight
Baseline, and O0 policies through the local development-session API. It registers
`jit_policy/startup/*` and `jit_policy/steady/*` for the standard-library example, sieve,
particles, and a generated project with 128 exported page modules plus one entry module.
The generated entry calls two pages; eager compilation prepares every entry before publication.
All cases keep the Baseline code tier, source-line debugging, and eager materialization fixed,
with object caching disabled.

Startup timing includes fresh compiler/session creation, file capture, parsing, type checking,
Typed IR, native generation, optimization, object emission, linking, and initial publication.
It excludes fixture creation, the instruction-selector probe, process startup, first script
execution, verification, and destruction. The probe warms global LLVM target initialization
before timing and records `fast_isel_enabled` from the target machine after object emission.
The flag reports enablement, not the fraction of instructions selected by FastISel.
Steady timing measures the public `InvokeEntry` call after main/input initialization and a heap
baseline; normal allocation and GC remain timed. Every startup sample and steady invocation
checks its expected result. Startup counters separate source preparation and native stages.

```powershell
python -m tools.vl bench -- --benchmark_filter=^jit_policy/ --benchmark_min_time=0.15s --benchmark_repetitions=9 --benchmark_enable_random_interleaving=true
```

[repeated_field_benchmark.cc](repeated_field_benchmark.cc) supplies
`compile/aot/repeated_fields/*` in `vela_aot_benchmarks`. It measures Release AOT
compilation from prepared Typed IR, including native preparation, generation,
optimization and object emission. The `optimization_ns` counter isolates the
compiler's optimization stage. Cases cover dynamic and over-limit trip counts,
and one or eight foldable traversals. Source loading and frontend preparation
are excluded. After building Release benchmarks, run
`out/release/vela_aot_benchmarks --benchmark_filter=^compile/aot/repeated_fields/`.

[standard_value_benchmark.cc](standard_value_benchmark.cc) supplies the shared
native harness for string case conversion, numeric parsing, date/time and other
standard APIs. Byte data, JSON/dynamic calls and regular expressions add workloads
in their corresponding benchmark sources. Persistent globals may be established
during warm-up; temporary retained bytes are checked against that baseline.
Direct runtime kernels exclude source compilation and generated-call overhead.

[async_benchmark.cc](async_benchmark.cc) measures no-await calls, completed awaits,
suspend/resume, concurrent tasks and timers. It reports suspended frames and saved
state separately from the GC heap and checks that completed tasks release them.
[gc_strategy_benchmark.cc](gc_strategy_benchmark.cc) measures collection phases and
step distributions, reported separately through `--gc-report` below.

## Collector performance

`python -m tools.vl bench --memory-report` builds one standalone AOT executable per production
long-run workload and runs seven fresh processes per case, with 100,000 checked calls by default.
Use `--longrun-samples=N`, `--report=PATH.json` and `-- --benchmark_repetitions=N` to select sample
counts and output. `--retain` promotes a complete report to the rolling summary. Each process
includes Isolate initialization, the usual warm-up, live-memory plateau verification, fixture
cleanup and Isolate destruction. The report uses the maximum observed lifetime RSS for the
5 MiB acceptance gate, including OS shared pages; it subtracts no baseline. These executables
exclude Google Benchmark and its latency arrays, so their results remain separate from the full
production comparison. They execute the same generated case bodies and checksums. Build only
these executables with `python -m tools.vl build release memory_benchmarks`.

`python -m tools.vl bench --gc-report` writes `out/benchmarks/gc_report.json` and
`gc_report.md`. It selects `gc/cohort/*` runtime workloads without a C++ reference
or AOT/JIT ratios. Each cycle allocates 4,096 new strings, retains either 64 or all
4,096, and optionally preserves an 8,192-object graph. The heap caps each Step at 16 work units.
The harness checks the surviving object count after every cycle.

Automatic collection is disabled during setup. Manual cycle time begins at
`StartCollection` and ends after the last `Step`, excluding graph construction,
percentile calculation and Isolate destruction. Per-step clock reads and sample
recording remain in the cycle measurement. The report shows median cycle time
and CV, collection-start time, steps per cycle, mean per-cycle p95 step time and
the maximum observed step across all repetitions. The maximum includes operating
system scheduling noise; incremental budgets do not imply hard real-time bounds.

Memory columns show the final cycle's pre-collection heap, live and committed
bytes, reclaimed bytes and reclaimed object count, summarized by median across
repetitions. They are not process RSS or peak heap measurements. The step p95 is
calculated per cycle, averaged within each repetition, then reported as the median
of those averages; it is not a pooled percentile of every step in the run.

`gc/root_scan/*` measures `StartCollection` with 4,096, 65,536 or 1,048,576 root slots.
`gc/wide_array/*` measures the first `Step(1)` for arrays of those sizes, with `cycle_wall_ns`
reporting the complete cycle through the final incremental Step. Every Step is also recorded by
`GcPauseProfile`. The array registrations use 100 cycles
per repetition because their remaining scan is deliberately outside the first-step timing.
Both workloads check surviving objects. Run them directly after building Release benchmarks:

```powershell
out/release/vela_benchmarks --benchmark_filter='^gc/(root_scan|wide_array)/' --benchmark_repetitions=7
```

The non-moving GC measurement guides explain the collector contracts and the reproducible Windows
measurement procedure in [English](../docs/en/non_moving_gc.md) and
[Simplified Chinese](../docs/zh-CN/non_moving_gc.md).

## Representative C++ comparisons

`--compare` runs representative workloads at two sizes with closed Vela JIT,
ordinary optimized C++. The steady execution labels are `compare/jit/*` and
`compare/cpp/*`.

Steady time excludes source loading, compilation, input preparation and warm-up.
Normal GC remains timed. `first/jit/*` uses fresh state and includes lazy work
during that invocation.
`compile/representative/*` measures the native source pipeline with a reusable
JIT engine. The report separates compilation, first invocation and steady time.

```powershell
python -m tools.vl bench --compare -- --benchmark_filter='^compare/(cpp|jit)/sieve/'
```

Workloads include algorithms, arrays, closures, dynamic dispatch, JSON, byte views,
regular expressions, numeric parsing, casing and UTC conversion.
C++ uses its ordinary containers and ownership; it may inline or vectorize code.
Differences in checked arithmetic, dynamic dispatch, object representation and
GC are part of each complete workload, not isolated ABI overhead.
See [representative_benchmark.cc](representative_benchmark.cc) for checksums and
measurement boundaries.

All 27 representative workloads also have offline AOT/C++ registrations at both sizes, generated
from [representative_workloads.json](representative_workloads.json). Their names are
`aot/native/representative/<name>/<size>` and `aot/cpp/representative/<name>/<size>`;
[representative_aot_benchmark.cc](representative_aot_benchmark.cc) shares the existing C++ kernels
and workload sources. This namespace distinguishes representative ports from algorithm suites
with the same short name.

## Offline AOT and reloadable JIT

`--aot-compare` compares offline native execution with C++ and separates
`aot/first_native/*` from `aot/native/*` steady time.
The build emits source through the production `vela build` interface.
Generated `out/release/gen/benchmarks/*_native/build_metrics.json` records
compilation/publication time, object size, target and build identities.

The basic arithmetic workload sums squares from a runtime-prepared `int64`
array at 1,000, 4,096 and 65,536 elements. C++ and Vela prepare the same bounded
sequence from seed 42 before timing. Each invocation reads the array; the input
cannot be replaced by a closed-form sum over loop indices. `calls` reduces the
same input through an increment function. Both compilers may inline that function
normally, so this case measures optimized script calls, not forced call latency.
The `fields/1000` C++ reference uses a local `Box` and consumes its field result;
it does not inject a heap allocation or expose the object address as an optimization
barrier. The host-call case retains the shared, non-inlined C++ host function on both paths.

`temporaryObjects` constructs a temporary `Box`, formats an integer and consumes
the text length. C++ uses a local value without an object-pointer optimization
barrier. Both languages may eliminate objects and strings. Reports include Vela
Heap allocation counts and bytes per complete timed invocation, including
Heap-accounted external blocks. These counters exclude warm-up and the final
forced collection; end-of-run heap snapshots describe live storage instead.
Automatic GC during execution remains timed. This is a language workload, not a
collector-speed comparison; use `--gc-report` for collector performance.

Synchronous cases have a dedicated runner with scalar result consumption and
checksum validation. Future completion and scheduler work are compiled only into
the async runner. Benchmark-only `Sample` records and string error results are
not part of steady timing. Runtime status/type checks and Vela's generated entry,
overflow and GC contracts remain timed. Each iteration has a compiler memory
barrier on both sides so read-only input work cannot be reused across iterations.
There is no repeated-operation loop added solely to divide away entry overhead,
and no subtraction of independently timed wrappers.

The `aot_workload_contract=runtime-inputs/specialized-completion/v3` context marks
this boundary. The common AOT/reloadable comparison has 29 workload/size pairs:
13 cases from [aot_cases.json](aot_cases.json) and 16 algorithm ports. Another 54
representative AOT/C++ pairs bring the AOT/C++ total to 83. Aggregate ratios weight
each selected size separately. Earlier arithmetic
results used a closed-form sum and an asymmetric result wrapper, and earlier
`calls` results forced C++ calls to remain out of line. Those timings are not a
performance baseline for the revised workload contract.
The earlier `gc` workload forced C++ heap allocation while Vela could eliminate
the temporary objects and strings. Its ratios are not a baseline for
`temporaryObjects` or evidence of collector performance.

The [16 algorithm workloads](algorithms/README.md) use the same Vela source for AOT
and JIT. Input preparation is excluded from steady timing, every invocation checks
its result, and stateful particles advance between calls. No daScript installation
is required.

`--jit-compare` pairs C++, closed AOT and reloadable baseline/optimized JIT.
Both JIT tiers use LLVM Release optimization, checked operations, precise roots,
native dispatch and normal GC. The optimized tier also retains recovery state.
The report requires all four backends for each selected steady workload.
Its default filter selects these steady workloads. Reload lifecycle and scaling
measurements use `--benchmark_filter='^hot/(baseline|optimized|scaling)/'`.
Use `--benchmark_filter='^(aot/(native|cpp)/[^/]+/[0-9]+/real_time$|hot/)'` to include both groups.
Representative AOT workloads have no reloadable-tier counterparts and are selected through
`--aot-compare` or `--production-compare` instead.

Each selected source suite/tier compiles once before any calibration or sampling.
Registrations, calibration attempts and repetitions share the immutable linked
image. Every sample still creates a fresh Isolate, publishes the image, prepares
its own input, checks a warm-up and collects the heap baseline. Globals, bindings,
GC state and suspended tasks belong to that Isolate. Timed calls resolve the
current declaration through native dispatch and invoke the production native
target; development-session source lookup and reload coordination are excluded.
Normal allocation, GC, checksum checks and the default repetition/interleaving
settings remain enabled.

The report separates one-time suite preparation from fresh-Isolate publication
and first workload execution. Suite preparation values are single observations,
not repeated cold-start samples. `load_ns` measures Isolate creation and initial
publication from an already prepared image. The `jit_steady_setup` context marks
this measurement contract; older fresh-session results include a different host
entry boundary and must be identified separately when comparing small workloads.
Listing benchmarks does not compile suites, and filters prepare only matching
suite/tier pairs. Process memory includes every prepared image in the process.

The `entry/` component benchmarks in `vela_aot_benchmarks` measure native stack-bound
queries, execution construction/destruction, and instance borrow/release separately.
Those components use a closed image and exclude instance preparation. The
`entry/generated/scalar` and `entry/target/scalar` measure a scalar increment at
the generated AOT entry and the production target adapter. `entry/baseline_scalar`
and `entry/optimized_scalar` measure retained reloadable entries. They encode a
runtime scalar argument, check status/type and consume the result on every call,
while excluding the development-session lookup and activation lifetime.
`entry/cpp_direct/scalar` and `entry/cpp_indirect/scalar` call a non-inlined C++
scalar function with the same runtime value and checksum. C++ returns an integer
in a register; Vela uses its status/output ABI and runtime checks, so these
component times describe different entry contracts and are not algorithm ratios.
Run them after building
Release benchmarks with `out/release/vela_aot_benchmarks --benchmark_filter='^entry/'`.
These independent measurements help locate fixed costs; their times are not additive
and do not replace the complete reloadable invocation measured by `hot/steady/`.

```powershell
python -m tools.vl bench --jit-compare
```

The `hot/` lifecycle cases measure edits, retained closures/instances,
continuations, rebuilds, active frames and virtual-object materialization.
They separate compilation stages, safepoint waiting, preparation, publication,
deoptimization, refresh and maximum runtime pause. Release checks require old code
batches and suspended frames to retire after deliberately retained values are
dropped. See [reload_benchmark.cc](reload_benchmark.cc).

`maps/` compares Map literals with explicit construction for empty, small, large,
duplicate-key, dynamic and nested-reference inputs. AOT and both JIT tiers run the
same cases; `maps/compile/` excludes reusable JIT-engine creation.
`generics/` separates frontend definitions/applications from baseline/optimized
execution and reports generated-code size. `--escape-compare` compares heap,
scalar-replacement and borrowed-storage modes, including virtual-frame reload.
All modes check results and the intended allocation/materialization evidence.

## Native host-call boundaries

`--native-compare` uses `vela_aot_benchmarks` to measure direct C++, opaque C++
function pointers, `native/baseline/*`, `native/optimized/*` and `native/aot/*`
host calls, and the corresponding `native/baseline_control/*`,
`native/optimized_control/*` and `native/aot_control/*` script loop controls.
Cases cover empty, integer, double and borrowed-string signatures at two batch sizes.
Both JIT tiers explicitly select Baseline or Optimized in closed-program mode;
both use Release/O3. JIT and AOT compile the same generated source and use the same
complete runtime entry. The host kernels are shared and compilation/registration/warm-up
are excluded. Every selected signature/batch pair requires all eight backends in the
report: 64 cases cover the four signatures and two batch sizes.

Per-call time divides complete batch time by its call count.
“Native minus control” subtracts independent medians, not paired samples; generated
loop and checksum differences remain part of that estimate. It is not a pure ABI
latency measurement. Heap snapshots are live counts, not cumulative allocation or
host malloc counts. See [native_call_benchmark.cc](native_call_benchmark.cc).

## Cache, tooling, tests and mocks

`cache/native_instantiate` measures fresh-Isolate instantiation from an existing
compiled image. Content-hit cases rerun the source pipeline with a reusable JIT
engine, verify an object-cache hit and skip LLVM optimization/object emission.
Uncached file cases use the same source pipeline without a cache.
See [native cache contracts](../docs/en/compilation_cache.md).

Symbol-table, liveness, generic specialization and completion cases measure their
named compiler stages. Symbol declaration count is independent of executed work.
`repl/submission` measures a native development submission after preparing the
requested history; it reports accepted source, function and heap state.

`testing/` measures native suite startup, registration, assertions, deep/overlap
matchers, cache batches and independent concurrent Isolates.
`mock/` separates generation, compilation, cache hits and selected SDK
interaction workloads. Both check test results and suspended-state cleanup.
Mock execution additionally checks matcher counts and retained heap state.
See [testing_benchmark.cc](testing_benchmark.cc) and [mock_benchmark.cc](mock_benchmark.cc).

## Reactive dependency graphs

`reactivity/jit/active_batch_chain` measures 1,024 writes through an observed
computed chain and delivery of its final value. `reactivity/jit/active_unrelated`
measures cached reads interleaved with writes to an unrelated signal; the user
computation and dependency-check counters must remain zero. Both use optimized
JIT code and cover two chain depths.

`reactivity/jit/dispose_many` measures disposal of 1,024 or 4,096 independent
subscriptions. Registration is outside the timed interval. Allocation counters
include that registration, and the final active-node and reverse-edge counts
must be zero. Every case checks its result and subscription lifecycle.

`reactivity/jit/dispose_shared` uses the same timed disposal boundary with a
separate row computation for each subscription and one shared upstream computation.
It exposes consumer scans that independent subscriptions do not exercise.
`stable_dependencies` and `reorder_dependencies` each perform 1,024 updates and
explicit reads of a 64-input computed value, followed by one delivery. The latter
reverses read order on every update. `obsolete_branch` changes both a 64-node chain's
input and its selector; the unused chain must execute zero bodies. Its setup and
final disposal checks are outside timing. Dependency/evaluation/allocation counters
include preparation in these cases and must not be interpreted as timed work only.
`direct_dirty_chain` makes all 64 or 512 chain nodes depend directly on one signal
and performs 1,024 writes with immediate reads; exactly 65,536 or 524,288 user
computations and one callback must run. It exercises actual nested Dirty getters,
separately from the iterative Pending validation in `active_batch_chain`. The
512-node case repeatedly crosses the growth boundary and reuses cached stack
segments. `native_stack_segments` reports retained segment capacity after warmup,
not the number of growth calls or managed-heap allocations.

```powershell
python -m tools.vl bench -- --benchmark_filter="^reactivity/jit/" --benchmark_repetitions=7 --benchmark_min_time=0.2s
```

The native AOT workload validation adapts the 34 default workloads from
`js-reactivity-benchmark` using Vela's `signal`, `computed` and observation APIs.
It preserves the workload methods and checksums rather than porting JavaScript
reactive frameworks. The `deep` workload has 500 layers of width five: five input
signals and 2,495 computed nodes, with each computed reading three nodes from the
preceding layer. This is a different shape from `direct_dirty_chain/512`.
The [native driver](reactivity_upstream/run.py) retains the default 1 MiB host stack.
Each timed sample enters one complete Vela workload; update and read loops run in Vela.
Observed transactions request a normal native safepoint and consume it on a bounded
script backedge after the host callback returns. This preserves delivery between batches
without bypassing the runtime's prohibition on delivery inside a host callback. These
bridge costs remain timed. Unobserved update/read cases require no delivery bridge.
The watch read executes the reference effect body and returns a fixed value, so it
does not add an empty change callback on every result change. Dynamic workloads retain
all graph rows through the run and include graph construction in their timed scope.
Kairo result assertions remain inside timing; other result checks and explicit GC stay
outside. Times are milliseconds per original workload, separate from the nanosecond
iteration units of the Google Benchmark cases above.
The retained summary records source hashes, complete coverage, medians and
variation. Generated fixtures and raw samples remain outside the repository.
To reproduce the reference chart's aggregate, take the minimum of each workload's
three samples, then the arithmetic mean of those 34 minima. This aggregate remains
separate from the retained per-workload medians and CV. A supplied reference score
is a comparison value; no reference-engine rerun is needed to compute Vela's score.
Results from the earlier driver that repeatedly entered public write/read exports are
not comparable as runtime speedups against this corrected driver.

```powershell
python benchmarks/reactivity_upstream/run.py --upstream-root C:/path/to/js-reactivity-benchmark --output-dir $env:TEMP/vela-reactivity-measurement
```

The driver currently uses the Windows project toolchain. `--case "simple component"`
selects a single workload. Generated sources, build logs, executable and all three raw
samples are written to the output directory. A 34-case aggregate is emitted only when
the complete suite passes. The local upstream checkout is read for provenance; no
JavaScript framework code is imported or executed.

## Metrics and retained evidence

Native frame bytes are the declared LLVM frame aggregate before optimization;
shadow-slot and root-store counters describe the compiler plan. They do not
measure the final machine stack or executed store count.
Linked code counters distinguish executable, read-only and writable contents.
Constant/debug payload counters overlap image storage and exclude allocator
padding. Process resident snapshots include the executable, LLVM and earlier work
in the same process; use separate backend processes when comparing footprints.
Compilation peak is the process lifetime high-water mark.

Checksums, missing cases, duplicate/incomplete repetitions, invalid counters and
retained temporary state are failures. `SkipWithError` is not a passing sample.
The console's Time column is wall time; CPU is CPU time.
A single-iteration smoke check verifies behavior, not performance.

Keep aggregate evidence only in [rolling_summary.json](results/rolling_summary.json)
under the [retention rules](../.agents/benchmark_results.md).
Promote only a complete intended suite, retaining exact source/worktree identity,
host, toolchain, command, repetitions, medians and variation.
Older backend measurements remain historical evidence and are not comparable to
native migration results without matching scope and measurement boundaries.
