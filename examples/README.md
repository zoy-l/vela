# Vela examples

The examples use syntax supported by the current compiler. Use `print` to display
values. The CLI also displays a non-void `main` result using the same formatting,
and automatically awaits a returned Future. Successful execution exits `0`;
unhandled execution errors exit `1`. Entry completion stops its background tasks.
The examples in the table below all exit with code `0`.

## Operators, iteration, classes, and async

Each file runs independently. Comments next to the expressions show their expected
output and where evaluation stops.

| Example | Features | Expected output (one value per line) |
| --- | --- | --- |
| [compound_assignment.vela](compound_assignment.vela) | All eleven compound assignments, prefix/postfix `++` and `--`, and an index evaluated once | `9`, `9`, `11`, `11`, `9`, `15`, `1` |
| [collection_iteration.vela](collection_iteration.vela) | Read-only `const` bindings for arrays, Sets and Map keys; Map values read with `get()` | `60`, `Vela`, `Dart`, `Vela: 42`, `Dart: 7` |
| [bitwise.vela](bitwise.vela) | 64-bit `~`, `&`, `\|`, `^`, `<<`, `>>`, and `>>>` | `-6`, `1`, `7`, `6`, `20`, `-2`, `4611686018427387902`, `1099511627776` |
| [conditional.vela](conditional.vela) | Right-associative `? :` and evaluation of only the selected branch | `high`, `pass`, `retry`, `selected`, `42` |
| [null_safe.vela](null_safe.vela) | `?.`, `?.[]`, and `??`; skipped method calls, index expressions, and default expressions | `fallback`, `empty`, `Vela`, `no label`, `label: Vela`, `7`, `index evaluated`, `42` |
| [null.vela](null.vela) | Explicit `null` parameter and return types, literal inference, and `null[]` | `null`, `2` |
| [never.vela](never.vela) | Non-returning functions, null narrowing after a guard, and catching the thrown error | `42`, `missing value` |
| [inheritance.vela](inheritance.vela) | Single inheritance, implicit and explicit `super(...)`, two interfaces, inherited fields, and `override` | `2`, `40`, `2`, `42`, `42`, `bonus counter` |
| [struct.vela](struct.vela) | Named construction, value copying, and in-place updates to struct array elements | `original: 1, 2`, `copy: 4, 6`, `array element: 6, 8` |
| [accessors.vela](accessors.vela) | Getter/setter property access and a computed read-only property | `10`, `21`, `42` |
| [async_tasks.vela](async_tasks.vela) | Async main, `await`, `sleep`, `Future.wait`, `Future.value`, and `Future.microtask` | `42`, `7`, `8`, `0` |
| [numeric_parse.vela](numeric_parse.vela) | Decimal/hexadecimal integers, nullable tryParse, and decimal exponents | `42`, `255`, `0`, `125`, `0` |
| [string_case.vela](string_case.vela) | Unicode full mappings, expansion, and contextual lowercasing | `vela`, `VELA`, `STRASSE`, `ος`, `i̇` |
| [time.vela](time.vela) | Explicit-offset parsing, canonical UTC output, readonly calendar parts, and reconstruction | `2026-10-26T04:30:45.123Z`, `true`, `1970-01-01T00:00:00.000Z`, `0` |
| [byte_data.vela](byte_data.vela) | Fixed byte storage, unaligned shared views, integer/float access, byte order, and explicit copies | `42`, `1.25`, `42`, `3`, `0` |

For example:

```powershell
.\out\release\vela.exe run examples\compound_assignment.vela
.\out\release\vela.exe run examples\collection_iteration.vela
.\out\release\vela.exe run examples\bitwise.vela
.\out\release\vela.exe run examples\conditional.vela
.\out\release\vela.exe run examples\null_safe.vela
.\out\release\vela.exe run examples\null.vela
.\out\release\vela.exe run examples\never.vela
.\out\release\vela.exe run examples\inheritance.vela
.\out\release\vela.exe run examples\struct.vela
.\out\release\vela.exe run examples\accessors.vela
.\out\release\vela.exe run examples\async_tasks.vela
```

## Other examples

### Reactive state and lists

[reactivity.vela](reactivity.vela) demonstrates local signals, expression and block
computed declarations, instance fields, watch subscriptions and explicit disposal.
Its counters start at one computation, one watch read and zero callbacks. Updating
both dimensions in one `Reactive.update` produces one `area: 200 -> 1200` callback;
the computation and read counts each become two. Nested updates share a batch,
and restoring the original result suppresses the callback.

[reactive_list.vela](reactive_list.vela) demonstrates inferred `Reactive.list<int>`,
index writes, push and splice in one batch, independent array snapshots,
identity-preserving `replaceAll`, and signal reference reassignment. After
reassignment, changes to the old list no longer notify the observer.

Both examples await `sleep(1)` to let the scheduler deliver pending notifications
before inspecting their effects. The update callbacks themselves execute
synchronously. Comments show the expected output, and both programs exit `0`.
See the [reactivity contract](../docs/zh-CN/reactivity.md) for notification timing
and lifecycle rules.

```powershell
.\out\release\vela.exe run examples\reactivity.vela
.\out\release\vela.exe run examples\reactive_list.vela
```

### Runtime reflection

Copy [reflection/main.vela](reflection/main.vela). The template uses `[Reflect]`
to register the counter's public members and a selected enum member. Its custom
`Button extends Reflect` attribute registers `add` and supplies data for
`Reflect.findMethods<Button>()`. No project configuration is required.

```powershell
.\out\release\vela.exe check examples\reflection\main.vela
.\out\release\vela.exe run examples\reflection\main.vela
```

The example discovers types, constructs a counter, reads and writes a field,
reads a computed property, invokes a method with a named argument, and reads a
registered enum member. It prints `Counter`, `20`, `40`, `42`, `true`, `true`,
`2`, `1`, `true`, and the discovered button label `Add`, each on its own line.

To reuse the saved method descriptor across Hot Reload:

```powershell
.\out\release\vela.exe dev examples\reflection\main.vela
```

Enter `.call next` to get `43`. Replace `this.value += amount;` with
`this.value += amount * 10;` and save. After `accepted`, `.call next` returns
`53`: the existing descriptor calls the current method and preserves the counter.
See the [reflection contract](../docs/zh-CN/reflection.md) for the full API.

### Stateful Hot Reload

Run [hot_reload.vela](hot_reload.vela) in the JIT development console:

```powershell
.\out\release\vela.exe dev .\examples\hot_reload.vela
```

Enter `.call next` to get `1`. Change `count += 1` to `count += 10` and save.
After the console reports `accepted`, `.call next` returns `11`: Hot Reload
preserves the counter. Enter `.reload`, wait for `accepted`, then `.call next`
returns `10`: Reload rebuilds script state and reruns `main()`. Use `.quit` to exit.

### Standalone programs

```powershell
.\out\debug\vela.exe run examples\hello.vela
.\out\debug\vela.exe run examples\loop.vela
.\out\debug\vela.exe run examples\class_construction.vela
.\out\debug\vela.exe run examples\language_features.vela
.\out\debug\vela.exe run examples\typed_arrays.vela
.\out\debug\vela.exe run examples\dynamic_arrays.vela
.\out\debug\vela.exe run examples\double.vela
.\out\debug\vela.exe run examples\string_gc.vela
.\out\debug\vela.exe run examples\strings.vela
.\out\debug\vela.exe run examples\string_builder.vela
.\out\debug\vela.exe run examples\switch.vela
.\out\debug\vela.exe run examples\nullable.vela
.\out\debug\vela.exe run examples\imports\main.vela
```

`language_features.vela` covers loops, strict comparisons and logic, strings,
arrays, class methods, `this`, and console output. The imports example compiles
relative source files as one program.

`typed_arrays.vela` demonstrates integer, boolean, string, enum, class, and
nested arrays, contextual empty literals, array parameters and returns, and
shared storage on assignment. It prints `second`, `true`, `42`, then the returned
result `42`, and exits `0`. Element types match exactly; implicit conversions
are not supported.

`double.vela` uses decimal and exponent literals, double parameters and returns,
class fields and methods, and native double arrays. It prints `25`, `true`,
and `14.5`. Integer and double operands cannot be mixed implicitly.

`string_gc.vela` keeps strings in an object and array while creating temporary
concatenations. It prints `Vela`, `Vela GC` and `true`.

`strings.vela` exercises escapes, interpolation, explicit conversions, Unicode
APIs, array `.join(separator)`, primitive formatting, and imports. `string_builder.vela` builds text in a loop and keeps
an immutable snapshot. See [string contracts](../docs/en/strings.md).

`switch.vela` demonstrates enum cases, explicit branch exits, and loop control; it prints
`close` and returns `121`. `nullable.vela` demonstrates `T?`, guard checks,
nullable fields and array elements; it prints `label: Vela`, `empty`, and returns
`42`. See [basic language contracts](../docs/en/language_basics.md).

`array_algorithms.vela` demonstrates array callbacks and ordered Set operations
without standard-module imports. `standard_library.vela` uses default `Math`,
`Random`, `performance` and `Date` objects.

Use `check` when validating source without executing it:

```powershell
.\out\debug\vela.exe check examples\function_call.vela
```
