# Program entry, results and lifetime

[**English**](program_lifecycle.md) | [简体中文](../zh-CN/program_lifecycle.md)

`vela run`, direct launch under `vela debug` and standalone AOT executables call
the entry module's top-level, zero-argument `main` once. The run ends when that
call returns or, if it returns a Future, when that Future settles. A successful
program exits with status 0 regardless of the value it returns.

```vela
func main(): int {
  print('calculating');
  return 6 * 7;
}
```

This prints `calculating` and `42` on separate lines. Negative integers and
values above 255 behave the same way. An imported module's `main` is not another
entry point. Imports follow the usual [module initialization rules](modules.md).

```vela
async func load(): Future<string> {
  await sleep(10);
  return 'ready';
}

async func main(): Future<string> {
  return await load();
}
```

The runner waits for the root Future and prints `ready`. Returning a Future from
a synchronous function has the same effect. A program that needs a task to
finish must await it or return a Future that adopts its result.

```vela
func main(): void {
  Future.microtask((): void => { print('background'); });
  print('main');
}
```

Only `main` is printed. The runner does not drain background work after return.

## Completion and scheduling

| Entry state | Action |
| --- | --- |
| Synchronous call still executing | Let the current stack run, including exception handlers and `finally`. |
| Ordinary result or `void` | Close the run without pumping another task. |
| Pending root Future | Pump ready work until completion or an explicit stop. |
| Successful root Future | Keep the payload alive and close the run. |
| Uncaught throw or failed root Future | Preserve the diagnostic and close the failed run. |

Completion is checked **between execution units**, even within a batch of
microtasks. If one callback completes the root, that callback returns normally,
but no further microtask, timer, callback or await continuation belonging to
this run starts. Already completed Futures still follow the normal
[await rules](async_tasks.md). While the root is pending, the scheduler runs
ready work in the usual order, including tasks outside the root's dependency
chain. The number of tasks, timers and event sources does not determine lifetime.

A pending root with no ready work can wait indefinitely. The runner sleeps until
a wakeup or external stop, even with no registered producer. There is no implicit
timeout, idle success, deadlock error or polling loop. Explicit Future timeouts
still apply. Host producers register and post completions to the owning thread
through their usual endpoints.

## Results and errors

| Final result | Standard output |
| --- | --- |
| `void` or successful `Future<void>` | No result line |
| String | Its contents followed by a newline |
| Number, boolean, explicit `null` or another value | The normal `print` representation followed by a newline |
| Execution failure | No result line. Diagnostics go to standard error. |

The entry signature or Future payload type distinguishes no result from an
explicit null. The driver uses [`WriteValue`](../../runtime/value/value_io.cc)
once, after existing output. It neither serializes objects as JSON nor invokes a
user formatter. Return a formatted string for a custom representation. Values
and metadata remain rooted through cleanup and delivery.

Successful execution, output and cleanup yield status 0. An uncaught synchronous
exception, failed root, reported unhandled background error, failed output or
required cleanup failure yields 1. Previously produced output and side effects
are not rolled back. Handled errors do not fail the process. The driver reports
the original failure once, retaining the throw site, frames and await boundaries.

A failed root is an entry failure immediately, without waiting for another
unhandled-error checkpoint. Other Futures use their existing checkpoints. An
error reported before completion fails the run. The driver does not scan all
Futures or start more work to find late errors. Discarding a task is not a throw.
External stops and debugger interrupts use their control protocols and produce
no synthetic result. Tool commands such as `check`, `build` and `test` have
their own status categories.

## Run ownership and shutdown

An unawaited function may already have run to its first suspension or resumed
while `main` was waiting. Its completed effects survive. The driver shuts down
the run in the following order.

1. Close admission to script work for this run, including periodic timer requeue.
2. Close its cross-thread completion endpoints. A late completion returns `Closed`
   and cannot enter the old run or a later one.
3. Cancel owned timers and discard pending work, continuations and waiters,
   including waiters this run attached to a Future owned by another run. Release
   their roots, program state and code references.
4. Unregister host event sources and request cancellation where the external
   operation supports it. Native owners retain resources until actual I/O ends.
5. Deliver the protected result or error and release the driver's remaining roots.

Closing an endpoint does not synchronously stop an external thread. Late
callbacks must never access a destroyed Isolate, heap or code image. Shutdown
does not make ordinary Futures cancellable or resume suspended tasks to run
`finally`. Await any required asynchronous cleanup before `main` completes.

## Drivers and embedding

[`ProcessEntry`](../../runtime/process/process_entry.cc) establishes a
`FutureRunScope` and an unhandled-error observer before the call. The
[scheduler](../../runtime/async/future_scheduler.cc) uses `WaitForCompletion`
with a predicate for root completion and stop requests. Stop wakes the same
wait. The CLI, debugger and [AOT driver](../../runtime/native/native_main.cc)
share this path and the native image's type information.

Ordinary [C++ exports](native_embedding.md) deliver typed results or errors.
The host chooses whether and how to await a Future. Returning from an export
does not exit the process, close the Isolate or remove other runs' work.
`PumpOne`, `PumpUntil` and host `Wait` retain their own batching and idle rules.
A host using the process driver gets run-scoped cleanup. A dedicated CLI may
destroy its Isolate. A shared Isolate keeps other runs intact. Development
sessions, the REPL and [source tests](testing.md) own their lifetimes. Test
registration returning from `main` does not end the suite. There is no global
`exit` or `exitCode` API.

## Verification

Compare CLI and [standalone AOT](aot.md) in Debug and Release, on cold and
cached paths. Assert output or typed values separately from exit status. Cover
integer limits, references, void versus null and their Future forms. Check
caught, uncaught, background and output errors. Exercise synchronous return
with queued work, completion within a microtask batch and idle waiting until
explicit stop. [Process entry tests](../../runtime/process/process_entry_unittest.cc)
also check late host completions, waiter release, result lifetime and isolation
between runs. Keep benchmark checksums separate from command-line formatting.
