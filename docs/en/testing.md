# Project configuration, testing and mocks

[**English**](testing.md) | [简体中文](../zh-CN/testing.md)

Use `vela test` to discover and run Vela suites. Each source file explicitly
imports `sdk:test`. Its `main` registers a test tree before the runner executes
selected tests. The same `test` function accepts synchronous and asynchronous
bodies. See [Mocks](#12-mocks) for interface adapters and interaction checks.

```json
{
  "test": {
    "paths": ["tests/unit", "tests/integration"],
    "filename": "*_test.vela",
    "timeout": "30s",
    "concurrency": 4
  }
}
```

```vela
import 'sdk:test';

func main(): void {
  group('arithmetic', () => {
    test('addition', () => {
      expect(20 + 22, equals(42));
    });

    test('async result', async (): Future<void> => {
      const value = await Future.value(42);
      expect(value, equals(42));
    });
  });
}
```

## 1. Scope

The native runner supports unit and integration tests, hooks, matchers,
asynchronous expectations, timeouts, filtering, concurrent suites and structured
reports. It follows Dart's [package:test](https://pub.dev/packages/test) model
with explicit paths, JSON configuration and Vela's own callable types. There is
no public Zone API or separate `testAsync`. Browser targets, platform selectors,
test annotations, snapshots, coverage, sharding, retries and random ordering
are outside this contract. `python -m tools.vl test` runs Vela's own developer
tests separately.

## 2. Project configuration

`vela test` searches upward from the working directory for the nearest
`vela.json`. Its directory is the project root. `--config FILE` selects a file
relative to the working directory and skips the search. Parent files are never
merged. The command requires a configuration and a `test` object. Supply
`test.paths` or explicit command-line paths. No directory is implicit.

The [project layer](../../compiler/project) reads one immutable snapshot per
command. Use strict UTF-8 JSON with one root object. Comments, duplicate keys,
trailing commas, unknown fields, malformed selectors and invalid field types
are errors. Diagnostics identify the file, position, field path and cause.
The root accepts `test`, `diagnostics` and `imports`. See [modules](modules.md)
for import configuration and [source tools](source_tooling.md) for diagnostics.

| Field under `test` | Value and default |
| --- | --- |
| `paths` | Nonempty array of concrete files or directories. Use `/` relative to the configuration directory. No globs. |
| `filename` | Nonempty basename glob for directory discovery. Defaults to `*_test.vela`. |
| `timeout` | Inactivity duration, factor or `none`. Defaults to `30s`. |
| `suite_load_timeout` | Absolute limit for compilation and registration, or `none` (default). |
| `concurrency` | Positive integer. Defaults to half the logical processors rounded down, at least one. |
| `reporter` | `compact`, `expanded` or `json`. Defaults to `expanded` on Windows and `compact` elsewhere. |
| `include_tags`, `exclude_tags` | Optional nonempty boolean selectors. Exclusion wins. |
| `tags` | Object mapping selectors to settings objects with optional `timeout` and `skip`. Empty settings are valid. |

Command-line options override project defaults. Matching tag settings apply in
JSON source order, followed by outer groups, inner groups and the test itself.
`--timeout` replaces the project default. Local scopes can still change it.
An absolute duration replaces the inherited value. A factor scales it, so
project `2x` gives 60 seconds and a nested `Timeout.factor(2.0)` doubles its
parent duration. `none` disables the timer while error observation and
cancellation stay active. Concurrency and reporter are runner settings.

Filtering, concurrency and reporting leave compilation cache identity intact.
SDK sources, signatures and host imports participate in dependency fingerprints.
A subsequent command takes a fresh configuration snapshot.

## 3. Discovery and commands

```sh
vela test
vela test tests/unit tests/integration
vela test tests/unit/math_test.vela
vela test --config path/to/vela.json
vela test --name "arithmetic.*addition"
vela test --plain-name "arithmetic"
vela test --tags "unit && !slow" --exclude-tags "network"
vela test --timeout 1m --concurrency 2
vela test --reporter json
vela test --list
```

Positional paths replace the entire configured set. They use the caller's
working directory and native path syntax. Direct files may have a nonmatching
basename. Directories select matching `.vela` files recursively without following
directory symlinks. Explicit symlinks resolve to their targets. Missing or
unreadable inputs fail. Discovery deduplicates by canonical module identity and
sorts the fixed set by project-relative path, using absolute paths across
volumes. Registration order determines order within a file.

`--name` matches a regular expression against the full test name.
`--plain-name` matches a literal substring. All supplied name filters must
match. Tags inherit from groups and support `!`, `&&`, `||` and parentheses.
Filters apply after compilation and registration. An empty discovery, empty
tree or empty selection fails. All skipped tests count as skipped and succeed.

`--list` runs registration, including its side effects, and shows names, tags,
skip reasons and source locations. It skips hooks and bodies. Listing at least
one test succeeds. Static editor queries never need to execute registration.

## 4. Imports and registration

`import 'sdk:test';` resolves the bundled [SDK source](../../compiler/sdk/test.vela).
SDK modules share normal prefix, collision, privacy and cache rules. Missing
SDK names fail resolution. Project files cannot override them. Internal
`builtin:` identities and the obsolete `std:` scheme are unavailable as public
imports. File and in-memory compilation, checking, JIT and LSP use the same
declarations. In-memory inputs require no implicit disk reads.

`main(): void` or `main(): Future<void>` may register tests. The runner waits for
asynchronous registration and then seals the tree. Later static registration
fails. A suite, group, test or hook has a stable session ID and a registration
stack. Full names combine ancestor descriptions with the leaf. Duplicate names
remain distinct.

| API | Contract |
| --- | --- |
| `test(description, body, ...)` | Register a leaf. |
| `group(description, body, ...)` | Run a synchronous, zero-argument-compatible `void` registration callback in a nested scope. |
| `setUp`, `tearDown` | Register callbacks around each test in the group. |
| `setUpAll`, `tearDownAll` | Register callbacks around the selected group. |
| `addTearDown` | Push cleanup onto the current execution scope. |
| `Timeout(milliseconds)`, `Timeout.factor(value)`, `Timeout.none()` | Set a nonnegative duration, positive finite multiplier or disable the timeout. |

Descriptions are strings. Tests and groups accept `skip` (boolean or reason
string), `tags` (string or string array) and `timeout` (`Timeout?`). Omitted
settings inherit. Undeclared tags warn but still participate in selection.

Registration checks the actual signature of each `dynamic` callback without
invoking it. Bodies and hooks must be non-null and callable without arguments.
Optional arguments use their defaults. Ordinary results are ignored. For any
`Future<T>` the runner waits and ignores only the success value. Throws and
failed Futures share the failure channel. Specialize a generic function value
first or assign it a concrete function type for inference. Async group bodies
fail registration.

## 5. Lifecycle and failure

Each suite owns its Isolate, native instance, globals, event loop and tree.
Tests execute serially within a suite. For each selected, unskipped test the
runner follows this order.

1. Enter new groups from outer to inner, running `setUpAll` once.
2. Run `setUp` from outer to inner in registration order.
3. Await the body and all tracked expectations.
4. Drain dynamic test cleanup, then `tearDown` from inner to outer in reverse
   registration order.
5. After the last selected test in a group, run group cleanup and `tearDownAll`
   from inner to outer.

Each callback finishes before the next begins. Dynamic cleanup is a stack,
including cleanup added while draining it. `addTearDown` in `setUpAll` belongs
to the group. Calls in `setUp` or the body belong to the test. Calls outside an
execution scope fail.

Setup or body failure still cleans entered scopes. A failed `setUpAll` blocks
descendant bodies and retains group cleanup. Unselected groups run no hooks.
Skipped tests report a reason and skip per-test hooks. Each failure keeps its
own phase and stack, including additional cleanup failures. Configuration,
compilation and registration errors belong to the suite.

## 6. Assertions and matchers

`expect(actual, matcher, reason: null)` checks a value, wrapping a plain
expectation with `equals`. `expectLater` also returns a `Future<void>` to await.
Both register asynchronous matches with the test even when the caller ignores
the returned Future. `fail(message)` throws `TestFailure` in every build.

| Match | API |
| --- | --- |
| Value or identity | `equals`, `same`, `isNull`, `isNotNull`, `isTrue`, `isFalse` |
| Number | `greaterThan`, `lessThan`, `closeTo(value, delta)` |
| Strings and collections | `contains`, `hasLength`, `isEmpty`, `isNotEmpty`, `orderedEquals`, `unorderedEquals` |
| Composition | `isNot`, `allOf` and `anyOf` with arrays of matchers for the latter two, `predicate(callback, description)` |
| Synchronous error | `throwsA(matcher)` on a zero-argument function |
| Future | `completes`, `completion(matcher)`, `throwsA(matcher)` |

`same` uses identity. `equals` compares arrays in order, Maps by key and value
regardless of insertion order, and Sets without order. Ordinary classes retain
their equality rules. Paired visits distinguish cyclic structures from shared
references. The matcher uses an explicit work stack and visit table. Ordered
comparisons follow array or Set iteration order. Unordered comparisons require
one-to-one assignment even when several matchers accept the same element.
Numeric comparisons require matching `int` or `double` kinds. `closeTo` takes
doubles with a finite, nonnegative tolerance.

Implement `Matcher.match(actual: dynamic): MatchResult` or
`AsyncMatcher.matchAsync(actual: dynamic): Future<MatchResult>`. The result
contains success, the expectation and an optional `MatchDifference` with path,
actual description and children. Failures retain the first meaningful mismatch
(such as `items[3].name`), reason and original stack. Display limits affect only
formatting. Diagnostics avoid arbitrary getters and conversions. Exception
matchers receive the original throwable, including custom classes.

`expectAsync0(callback, count: ..., max: ...)` and `expectAsync1<T>` wrap zero-
and one-argument callbacks. Specify `T` explicitly. Too few calls keep the test
pending until timeout. Excess calls fail immediately. Callback errors keep the
original test context.

## 7. Async work, timeouts and cleanup

The runner tracks the suite, test or hook, run and reporting session through
microtasks, timers, async frames and host completions. A listener captures its
registration context even if another test completes the Future. Forwarded
errors retain the originating stack. Handled errors are observed once.
Unhandled errors use scheduler checkpoints. A late failure can change the
original test's result while its suite is alive.

The runner waits for returned Futures and tracked expectations. Manage other
work explicitly through `await` and cleanup. The monotonic inactivity clock
resets on test or hook entry, completed expectations and valid callback
progress. Polling, logging and unrelated timers do not extend the deadline.
Use `30s`, `1m 30s`, `2x` or `none`. Zero expires at the next check. Invalid
units, negative durations, overflow and nonfinite factors are errors.

`TestTimeout` ends the wait and starts cleanup with a separate inactivity
budget. A timeout leaves the original Future and completed effects intact.
Synchronous loops and blocking host calls require an external deadline for
hard termination. The suite load limit covers compilation and registration
independently of test activity. The runner rejects late load results and
requests stops at supported boundaries.

Callbacks, matchers, pending frames, cleanup stacks and errors use precise GC
roots and write barriers. At suite shutdown the runner closes endpoints and
queued work, releases handles, then destroys program state and the Isolate.
Late host completions return `Closed`.

## 8. Scheduling and exit status

`vela test` uses closed JIT execution. Workers share only immutable inputs,
eligible compiled artifacts and copied report data. No script values or
mutable globals cross Isolates. Cancellation prevents new suites and requests
safe stops and cleanup for running suites. Independent suites continue after a
failure. The first applicable row determines the [exit code](../../base/process_exit.h).

| Code | Outcome |
| --- | --- |
| 70 | Internal failure or unrecoverable resource error |
| 74 | Configuration or explicit entry I/O error |
| 64 | Invalid arguments or configuration |
| 65 | Suite syntax or type error |
| 1 | Failed assertion, throw, timeout, hook or registration failure, or no tests selected |
| 0 | Nonempty successful list, or all selected tests passed or skipped with no suite errors |

## 9. Reporting and tools

`compact` displays progress and `expanded` reports each result. Redirected
output avoids cursor controls. Names include groups. Failures retain file,
line and column. `json` emits one complete object per stdout line. Script
`print` becomes an event and startup diagnostics go to stderr.

The `vela.test` protocol uses version 1. `sequence` starts at 1 and `time` is
monotonic milliseconds since session start. `start`, `suite`, `group`, `test`,
`testStart`, `print`, `error`, `testDone` and `done` describe the run. Definitions
carry hierarchy, tags, skip reasons and registration stacks. Listing adds
`listed: true` without body events. Execution uses `suiteID`, `testID`,
`scopeID` and, for hook failures, `hookID`. Errors include phase, category,
message, source, stack and available differences. Suite streams may interleave.
`testDone` closes execution while `done` gives final counts after late errors.

`vela run FILE` executes a single test file after registration without project
discovery, configuration or parallel suites. It uses the same assertions and
async failure handling. [Source tools](source_tooling.md) use actual SDK
declarations. Dynamic discovery requires registration. Dedicated VS Code test
panel integration remains open.

## 10. Implementation boundaries

[Project configuration](../../compiler/project) owns discovery of the config
file and its typed snapshot. The frontend loads SDK modules. The test SDK
provides wrappers and matchers. [Suite execution](../../compiler/testing) owns
registration, hooks, native calls, asynchronous expectations and structured
results. The runtime carries optional execution context independently of runner
settings. The CLI parses options and selects a reporter. Production AOT rejects
imports of `sdk:test` and `sdk:mock` before pruning, even when unused.

## 11. Validation

T0–T5 cover configuration and SDK identity, registration, assertions, async work,
project execution and delivery verification. Windows x64 coverage includes
Debug and Release, actual CLI processes, static checks and Release measurements.
[Runner tests](../../tools/testing_unittest.py) cover configuration, fixed
discovery, cache reuse, list side effects, concurrent isolation and final JSON
counts. [Suite tests](../../compiler/testing/suite_unittest.cc) exercise nested
cleanup, multiple failures, timeouts, late listeners and GC. Matcher checks
include deep cyclic values, overlapping candidates and original exception
identity. Measure startup, cached batches, registration, assertion throughput,
matching memory, concurrency and ordinary Future overhead separately.

## 12. Mocks

The [mock SDK](../../compiler/sdk/mock.vela) provides interface substitutes,
stub responses, argument matching, capture, interaction verification and async
observation. Start with an exported interface.

```vela
// lib/user_repository.vela
export interface UserRepository {
  load(id: int): Future<string>;
  save(id: int, name: string): void;
}
```

Generate the adapter explicitly.

```sh
vela mock lib/user_repository.vela --interface UserRepository -o tests/user_repository.mocks.vela
```

Use it in `tests/user_repository_test.vela`.

```vela
import 'sdk:test';
import 'sdk:mock' as mock;
import './user_repository.mocks.vela' as generated;

func main(): void {
  test('load and save a user', async (): Future<void> => {
    const session = mock.MockSession();
    const repository = generated.MockUserRepository(session: session);
    mock.when(repository.calls.load(42)).thenAnswer(
      async (invocation: mock.MockInvocation): Future<string> => {
        expect(invocation.argument('id'), 42);
        return 'Alice';
      }
    );
    mock.when(repository.calls.save(42, 'Alice')).thenDo(
      (invocation: mock.MockInvocation): void => {
        expect(invocation.argument('name'), 'Alice');
      }
    );

    const name = await repository.object.load(42);
    repository.object.save(id: 42, name: name);
    expect(name, equals('Alice'));
    mock.verifyInOrder([
      repository.calls.load(42),
      repository.calls.save(42, 'Alice'),
    ]);
    mock.verifyNoMoreInteractions(repository.control);
  });
}
```

### Adapters and types

Pass `.object` to the service as the original interface. Use `.calls` to build
patterns and `.control` to manage history. These names belong to the wrapper,
so an interface method can have the same name. Like Mockito and Mocktail, Vela
uses the latest matching stub and consumes verified interactions. Building a
pattern needs no placeholder values, call interception or execution of the
business method.

Generation covers exported non-generic interfaces with ordinary methods of any
fixed arity. Named arguments, defaults, nullable types, concrete generic types,
public aliases, containers, function values, ordinary returns, `void` and
`Future<T>` are supported. Open generic interfaces and generic methods are
outside this generator's scope. Inject interfaces or functions for dependencies.
Classes, constructors, static and top-level functions and builtins cannot be
replaced at runtime.

For callbacks use `MockFunction0<R>`, `MockFunction1<A, R>`,
`MockFunction2<A, B, R>` or the corresponding `MockVoidFunction0`,
`MockVoidFunction1<A>` and `MockVoidFunction2<A, B>`. Supply explicit type
arguments or a complete expected type. The session alone cannot infer them.
Use the void variants for no result. Each exposes `function`, `query(...)`
and `control`. Use an interface for larger signatures.

### Sessions, patterns and records

Create a `MockSession` in a test or its `setUp`. Each session belongs to one
real test scope. Registration and `setUpAll` cannot create a shared session.
One test may own several sessions. Use one session to order multiple mocks.
Access from another test fails in the caller's scope. Late calls retain their
original scope.

Real methods keep the original signature. Pattern methods take `dynamic` values
or matchers in the original parameter positions and return an immutable
`MockCall`. Named and positional arguments normalize to declaration order.
`load(42)` and `load(id: 42)` therefore match the same call. Creating a pattern
does not run matchers, record calls or execute a response.

Each real invocation gets a strictly increasing session sequence before stub
selection. Failed matches, throws and invalid response values still leave a
record. Future settlement adds no record. `MockInvocation` exposes
`mockSessionID`, `mockID`, `methodName`, `sequence`, `registrationLocation`,
`callLocation`, `argumentAt(index)`, `argument(name)` and a shallow copy through
`arguments`. Later verification sees mutations to referenced arguments.
Snapshot a field in a response if its call-time value matters.

### Stubbing

`when(call)` starts a `MockStub`. Commit exactly one response. Only a completed
builder publishes a rule. The newest matching rule wins regardless of
specificity. Every method, including a void method, needs a matching stub.

| Response | Behavior |
| --- | --- |
| `thenReturn(value)` | Reuse a fixed non-void, non-Future value or reference. |
| `thenReturnInOrder(values)` | Consume a nonempty finite sequence of such values. Exhaustion fails immediately. |
| `thenThrow(error)` | Throw the original valid exception synchronously, even on a Future method. |
| `thenAnswer(callback)` | Pass one `MockInvocation` and compute a value or the required Future in the calling context. |
| `thenDo(callback)` | Invoke a synchronous `void` callback with one `MockInvocation` for a void method. |

Configuration checks the actual method and callback contracts without trial
execution. Generated adapters check computed results. Invalid response kinds,
arguments and empty sequences fail. Unfinished builders fail at session close.
An exhausted rule cannot reuse its last response or an older rule. Use a
stateful `thenAnswer` to interleave returns and throws. Responses may call
other mocks or the same mock recursively.

For `Future<T>`, including `Future<void>`, use `thenAnswer` to create or obtain
the Future at invocation. Fixed Future values are invalid. To fail asynchronously
return a failed Future. Verification leaves observing that Future to the caller.

### Matching and capture

Plain expectations use `equals`. Synchronous test matchers work directly.
`mock.any` includes null. Use `same(matcher)` for a matcher passed as data.
Arguments match in declaration order up to the first mismatch. Each argument
matcher runs at most once per pattern and candidate per operation. Diagnostics
reuse that result. Matcher exceptions propagate. During matching, calling mocks
or changing configuration, history or verification state in the same session
is invalid.

After configured calls `save(1, 'Alice')` and `save(2, 'Bob')`, capture both
arguments with a successful verification.

```vela
const result = mock.verify(
  repository.calls.save(mock.captureAny, mock.captureThat(isNotEmpty))
).called(2);
expect(result.captured, equals([1, 'Alice', 2, 'Bob']));
```

Captures follow call sequence then parameter order. Arrays stay intact.
Results also expose matched invocations. A failed verification publishes no
captures. Capture patterns are invalid in `when` and `untilCalled`.

### Verification and history

| Operation | Effect |
| --- | --- |
| `verify(call).called(count)` | Match an exact nonnegative integer or apply a synchronous matcher to the integer count. |
| `verifyNever(call)` | Require zero unverified matches, like `called(0)`. |
| `verifyInOrder(calls)` | Match a nonempty sequence of distinct unverified records in the same session. |
| `verifyZeroInteractions(control)` | Require empty history, including verified calls. |
| `verifyNoMoreInteractions(control)` | Require no unverified calls. |
| `clearInteractions(control)` | Clear history while retaining rules, sequence positions and pending observers. |
| `reset(control)` | Clear history, rules and response sequences and invalidate pending operations on this mock. |

`verify` snapshots currently unverified matches. Later calls stay outside that
snapshot. Only successful `called` consumes it. A zero count consumes nothing.
Reusing a builder, committing consumed records or committing after a clear
fails. Failed verifications preserve history.

Ordered verification chooses the earliest eligible record after each previous
match. Intervening calls remain unverified. Repeated patterns need distinct
records. The entire verification commits together. Clear and reset never reuse
session sequence numbers. Ordering tracks invocation time independently of
Future completion.

### Waiting for calls

`untilCalled(call)` returns `Future<MockInvocation>` for the earliest recorded
match, including verified calls, or the first later match. History lookup and
registration occur together. A record can wake several observers before its
response completes. Waiting never consumes a record. A throwing matcher fails
only its observation with the original exception and registration context.
Future listeners run through the normal microtask queue.

The test tracks even an unawaited observation. A matching call advances the
inactivity clock. Unrelated calls and repeated queries do not. Reset fails
pending observations with `MockReset`. Session close fails them with
`MockSessionClosed`. Timeout and cancellation preserve completed responses.

### Cleanup and diagnostics

The suite finalizes sessions after dynamic cleanup and `tearDown`, before
`testDone`. It checks unfinished builders, closes waits, processes ready
notifications and releases roots. Automatic cleanup failures belong to
`tearDown`. Explicit `session.close()` is idempotent. New operations on a
closed session fail.

`MockUsageError`, `MockMissingStub`, `MockStubExhausted`,
`MockVerificationFailure`, `MockReset` and `MockSessionClosed` are
`TestFailure` categories identified by SDK declaration. Exceptions from user
callbacks preserve their original object and stack. Missing-stub diagnostics
show the actual call, candidate rules and mismatch. Verification failures
show expected order or count, actual count, relevant history and source sites.

The optional `mock` field in a version 1 error carries session and mock IDs,
method name, expectation, count and bounded call data with sequences, rendered
arguments and stacks. Reporters use copied data. Consumers ignore unknown
optional fields. Display budgets never limit matching or stored history.

### Generation and tools

```text
vela mock API_FILE --interface NAME [--interface OTHER] -o OUTPUT
vela mock API_FILE --interface NAME -o OUTPUT --check
```

Paths resolve from the working directory. The [generator](../../compiler/tooling/mock/mock_generator.cc)
selects explicitly exported declarations from the bound API graph, deduplicates
by identity and orders output by module and declaration position. It never
executes initializers, constructors or registration. Public aliases can name
private underlying types. Unnameable signatures fail with a diagnostic.
Generated helpers avoid name collisions.

The output is a formatted, type-checked `.vela` module with explicit imports,
declaration fingerprints and generator and SDK contract versions. It cannot
overwrite an input or dependency. Publication replaces one changed file
atomically. Failure preserves the old file. `--check` writes nothing and returns
0 for an exact match, 1 for stale or missing output, or 64, 65, 70 or 74 for
the corresponding tool errors. CI can check before compiling. Tests, compilation
and LSP never generate implicitly. Navigation resolves actual generated and
read-only SDK declarations. Cache identity includes API, adapter and SDK
sources. Stub settings exist only at runtime.

### Implementation and verification

M0–M5 cover adapter contracts, the SDK, verification, generation, async
integration and delivery. The SDK indexes history per controller and method.
Lookup examines the current method's rules. Ordered matching uses session
sequences. The [native bridge](../../compiler/testing/native_mock.cc) supplies
signature and scope operations. [Reports](../../compiler/testing/mock_report.cc)
use copied source frames without retaining native code. History and responses
retain referenced values until cleared, reset or closed.

[CLI tests](../../tools/mock_unittest.py) cover generation stability, signature
changes, input protection, cache reuse, late calls, matcher errors, wait
timeouts and session isolation. Check capture rollback, repeated patterns,
cross-mock order, exhausted rules, reentry and GC throughout cleanup. Release
measurements separate generation, checking, compilation, cache hits, invocation
against handwritten implementations, rule count, verification, capture,
observation and retained memory. Compare ordinary method and Future paths and
check that full collection restores the warmed baseline with no suspended
frames. See the [benchmark definitions](../../benchmarks/README.md) and
[recorded measurements](../../benchmarks/results/rolling_summary.json).

## 13. References

- Dart [configuration](https://github.com/dart-lang/test/blob/master/pkgs/test/doc/configuration.md),
  [registration](https://github.com/dart-lang/test/blob/master/pkgs/test_core/lib/src/scaffolding.dart)
  and [JSON reporting](https://github.com/dart-lang/test/blob/master/pkgs/test/doc/json_reporter.md).
- [Mockito](https://github.com/dart-lang/mockito/blob/master/README.md) and
  [Mocktail](https://github.com/felangel/mocktail/blob/main/packages/mocktail/README.md).
- Vela [generics](generics.md), [async execution](async_tasks.md),
  [exceptions](exceptions.md) and [dynamic values](json.md).
