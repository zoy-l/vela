# Core language specification

[**English**](core_language.md) | [简体中文](../zh-CN/core_language.md)


This document defines the core language features, object model, and runtime contracts for Vela.
Function type annotations contain only parameter types, followed by `=>` and
the return type; parameter names remain in function declarations and lambdas.
Runnable versions are in [`examples/`](../../examples/).
`func`, postfix annotations, strict types, explicit
enum qualification, and `T?` remain established rules. Switch labels may share
an empty branch; a non-empty branch must not fall through to another label.

Explicit `dynamic` values retain their actual language type, including null.
Operations and conversions to concrete types are checked at runtime. Containers
keep their declared type arguments when erased to dynamic; `int[]` does not become
`dynamic[]`. See [JSON and dynamic values](json.md) for the complete contract and
[`examples/json.vela`](../../examples/json.vela) for parsing and model serialization.

## `never` and `null`

`never` is the bottom type: evaluation cannot complete normally with a value.
A function returning `never` must throw, loop forever, or reach another
non-returning operation on every path; a normal return or fallthrough is an error.
`void` instead permits normal completion without a value.

```vela
func fail(message: string): never { throw Error(message: message); }
func require(value: int?): int {
  if (value == null) fail('missing value');
  return value;
}
```

A `never` expression is assignable to any type, but no normally produced value,
including dynamic, can be assigned to `never`. Branch result inference ignores
branches that cannot complete normally: `value ?? fail('missing value')` has
the non-null value type. Non-returning calls still propagate exceptions and run
enclosing `catch` and `finally` clauses.

The lowercase type `null` contains only the null value. `never?` normalizes to
`null`, which is assignable to nullable types. `null?` is rejected as already
nullable. The type can be named in annotations and generic arguments; a
context-free null initializer infers `null`, including in collection literals.
A variable inferred as `null` cannot later hold a non-null value; declare a
nullable type when both are needed. A lambda with no normally completing path
infers `never` when no return context is supplied.

## Integer literals

Integer literals use decimal digits by default. The prefixes `0x` / `0X`,
`0b` / `0B`, and `0o` / `0O` select hexadecimal, binary, and octal respectively:
`0x2a`, `0b101010`, and `0o52` all have type `int` and value 42. Hexadecimal
digits are case-insensitive. A leading zero alone does not select octal: `052`
is decimal 52.

Every prefix requires at least one digit valid for its radix. Digit separators,
suffixes, and non-decimal floating-point literals are not supported. All forms
use the same signed 64-bit range, `[-2^63, 2^63 - 1]`; for example,
`-0x8000000000000000` is valid, while positive `0x8000000000000000` is out of
range. Non-decimal literals do not reinterpret an unsigned bit pattern as a
negative integer. Formatting preserves the original prefix and digit spelling;
ordinary integer string output remains decimal.

## Functions, function values, and closures

Script functions, methods, lambdas, and explicit constructors can declare parameter defaults.
See [type inference](type_inference.md#field-initializers-and-parameter-defaults)
for annotation requirements and default-based parameter inference.

```vela
func update(action: (() => void)?): void {
  if (action != null) { action(); }
}
func updateDemo(): void {
  update();
  update((): void => { print('updated'); });
}
```

Nullable parameters without an explicit default implicitly default to `null`:
`value: T?` and `value: T? = null` are equivalent and may both be omitted.
An explicit default expression takes precedence. Non-nullable parameters without defaults remain
required. This applies to functions, methods, lambdas, explicit constructors, and nullable type aliases.

Defaults run only for omitted arguments; passing `null` explicitly does not select a default.
Supplied arguments run in source order first, followed by omitted defaults in parameter order.
Defaults may reference earlier parameters and their lexical environment. Instance-method defaults
may use `this`; constructor defaults cannot access the object being built. Omitted nullable external
parameters also receive `null`, but external declarations cannot use other script default expressions.
Property setters always receive the value supplied by the assignment. Interface implementations and
overrides preserve which parameters may be omitted; virtual calls use the selected implementation's
default expressions.

```typescript
func add(left: int, right: int): int {
  return left + right;
}

func apply(value: int, operation: (int) => int): int {
  return operation(value);
}

func makeCounter(start: int): () => int {
  let current: int = start;
  return (): int => {
    current = current + 1;
    return current;
  };
}

func functionDemo(): void {
  const operation: (int, int) => int = add;
  print(operation(20, 22));             // 42

  const twice: (int) => int = value => value * 2;
  print(apply(21, twice));              // 42

  const counter: () => int = makeCounter(40);
  print(counter());                     // 41
  print(counter());                     // 42
}
```

Function types list parameter types in order without parameter names, such as
`(int, int) => int`. Calls through these types use positional arguments.
Function declarations and arrow lambdas declare named parameters. Lambda
annotations can be inferred from their expected function type, such as
`const twice: (int) => int = value => value * 2`. Without parameter context,
`(value: int) => value * 2` infers its return type from the body. See
[type inference](type_inference.md) for the shared rules and diagnostics.
Lambdas use `=>`; both expression and
block bodies are supported. Parameters and return types remain explicit in
function declarations. Captures use lexical bindings: mutation of a captured `let` is
shared, and its lifetime extends beyond the defining call. Capturing a `const`
does not make its referenced object immutable.

`{ ... }` is a closure expression that omits its entire parameter list. The
[lambda parameter rules](type_inference.md#lambda-parameters) define its signature.
Block statements require semicolons
and returned values require `return`; the last expression is never returned
implicitly. A standalone `{ ... };` creates a closure without invoking it.
Standalone immediate scope blocks are removed; function, control-flow, constructor,
computed and exception-handler bodies retain their statement blocks.

```vela
const handler: (int, string) => void = { print('clicked'); };
const answer = { return 42; };
const makeMap = { return ['answer': 42]; };
Reactive.update { menuOpen = !menuOpen; };
ToolbarButton(menuIcon, { Reactive.update { menuOpen = !menuOpen; }; });
```

`f(args) { ... }` appends the closure as the last argument, equivalent to
`f(args, { ... })`; `f { ... }` means `f({ ... })`. The opening `{` must be on
the same line as the preceding call syntax; the body may span multiple lines.
Ordinary argument binding, evaluation order and captures apply.

Use inference or an alias to avoid repeating a long function type:

```typescript
type BinaryOperation = (int, int) => int;

func aliasDemo(): void {
  const operation: BinaryOperation = add;
  const inferred = add;
  print(operation(20, 22));             // 42
  print(inferred(20, 22));              // 42
}
```

Instance method values retain their receiver, evaluated once when the value is
created. This includes primitive, string, builder, array, and collection
builtins, inherited methods, and interface/super bindings. A null-safe method
access returns null for a null receiver; a live binding keeps its receiver alive.

```vela
func builtinValues(): void {
  const values = [20, 22];
  const copy: () => int[] = values.slice;
  const append: (int) => int = values.push;
  const map: ((int) => string) => string[] = values.map;
  append(42);
  print(copy().length); // 3
  print(map(value => value.toString()).join(',')); // 20,22,42
}
```

A function value has a fixed positional signature. A contextual function type
can omit trailing defaulted script parameters, selects a legal argument count for
optional/variadic builtin methods, and fixes
callback/result types for higher-order methods. Without such context, an ordinary
fixed-parameter builtin value uses its complete parameter list; variadic and
callback algorithm values require a function type context. For example, inferred
`values.slice` takes two indices, while the annotated copy above takes none.
Defaults are evaluated by the underlying method at invocation, not at binding.

A class name can be used as a constructor function value. Its contextual function type selects
the arguments supplied to the ordinary constructor. Generated field constructors map positional
function arguments to their declared parameter names; omitted arguments retain their defaults.
Access checks and generic inference follow direct construction. Without a function type context,
the value uses the constructor's complete parameter list.

```vela
class Counter { value: int = 42; }
func create(factory: () => Counter): Counter { return factory(); }
func constructorDemo(): void {
  const counter = create(Counter);
  const withValue: (int) => Counter = Counter;
  print(counter.value + withValue(0).value); // 42
}
```

## Generic functions, classes, interfaces, methods, and aliases

```typescript
type UserId = int;
type IntOperation = (int) => int;

func identity<T>(value: T): T {
  return value;
}

class Box<T> {
  value: T;

  get(): T {
    return this.value;
  }
}

func genericDemo(): void {
  const id: UserId = identity<int>(42);
  const box: Box<int> = Box<int>(value: id);
  print(box.get());                     // 42
}
```

Aliases are transparent names, not distinct nominal types. Calls, construction,
and function values with a function type context may infer type arguments under
the [shared inference rules](type_inference.md); type annotations remain complete.
The compiler specializes static generic uses,
preserving primitive storage instead of boxing every `T` as a heap object.
Equivalent transparent aliases and equal explicit/inferred applications reuse
the same specialization. Functions, classes, interfaces, aliases, and instance/static
methods can declare parameters; owner and method parameters have distinct identities.

Each parameter may have one `extends` bound. Bounds can reference other parameters,
including later ones, and support recursive constraints such as
`T extends Comparable<T>`. Every loaded definition must be valid even when unused.
Unbounded T has no arbitrary members, and a bound does not authorize `T()` construction.
Dynamic and nullable values cannot prove a non-null bound. Generic implementations
and overrides must have equivalent parameter counts, normalized bounds, and
signatures after parameter renaming. See [generics](generics.md) for the complete rules.

Independent specializations have
no fixed count limit. Generic dependency expansion and type nesting are each
bounded to 128 levels; exceeding either produces a diagnostic. Dependencies are
expanded depth first so branching recursive templates reach that boundary
without first generating an exponentially wide work queue.

## Interfaces and explicit implementation

```typescript
interface Measurable {
  measure(): int;
}

class Rectangle implements Measurable {
  width: int;
  height: int;

  measure(): int {
    return this.width * this.height;
  }
}

func area(value: Measurable): int {
  return value.measure();
}

func interfaceDemo(): void {
  const rectangle: Rectangle = Rectangle(width: 6, height: 7);
  print(area(rectangle));               // 42

  const measure: () => int = rectangle.measure;
  print(measure());                     // 42
}
```

`implements` must be declared; matching method names alone do not implement an
interface. Signatures must agree without numeric conversion. Using an object
as an interface preserves its identity and numeric representation. Ordinary public
instance methods dispatch to the most specific implementation for the actual receiver,
whether the receiver's static type is a class or an interface. The static type controls
member visibility and signature checking. Calls through `this` inside a base method,
generic instance methods, and explicit getters/setters follow the same rule. Overrides
require `override` and must preserve the signature contract. `super.method()` explicitly
selects an implementation along the lexical parent chain while retaining the current
receiver. Private methods, static methods, constructors, and top-level functions do not
participate in instance virtual dispatch. An `is` test refines static type information
without changing dispatch. Extracted method values bind their receiver and the
implementation selected when the value is created.

```typescript
class Component {
  build(): int { return 0; }
  render(): int { return this.build(); }
}
class Button extends Component {
  override build(): int { return 42; }
}
func renderComponent(value: Component): int { return value.render(); }
// renderComponent(Button()) returns 42: the base method calls Button.build().
```

## Normal enums and exhaustive match expressions

```typescript
enum Brightness {
  light,
  dark,
}

func brightnessName(value: Brightness): string {
  return match (value) {
    Brightness.light => "light",
    Brightness.dark => "dark",
  };
}

func nullableValue(value: int?): int {
  return match (value) {
    null => 0,
    let present => present,
  };
}

func enumDemo(): void {
  print(brightnessName(Brightness.light)); // light
}
```

Match evaluates its selector once and chooses one arm, without fallthrough.
Every possible value must be covered; missing enum variants are compile errors.
`let` binds the selected value; `_` is a wildcard. Arms must produce the same type, apart
from the existing permitted nullable widening. A selector covering all non-null
values followed by a null arm, or vice versa, supports nullable narrowing.
The catch-all `let present` above excludes null after the preceding null arm.
Matching does not add conversions; string formatting follows the
[string context rules](strings.md). Traditional `switch`
allows shared empty labels and rejects reachable fallthrough from non-empty branches.
Constant patterns support integers, booleans, strings, and explicitly qualified
enum members. Double literal patterns, destructuring, and guards are not
supported; wildcard and binding arms can handle other selector types.

## Type tests and checked casts

```typescript
func rectangleArea(value: Measurable): int {
  if (value is Rectangle) {
    return value.width * value.height;
  }
  return value.measure();
}

func requireRectangle(value: Measurable): Rectangle {
  return value as Rectangle;
}
```

`is` tests runtime type and narrows stable bindings on the matching branch.
`as` checks the type and reports a runtime cast failure on mismatch. Neither
performs a numeric conversion. Numeric conversions remain explicit
`toInt()`/`toDouble()` operations.

When the operand or target itself is a type parameter, the upper bound determines
which tests are valid. See [generic type tests](generics.md#generic-type-tests).

In `value is T ? a : b`, the expression after `?` starts the true branch.
`value is T?` tests a nullable target, and `value is T? ? a : b` uses that
test as a condition. The same rule applies after `as`. For an empty array,
`value is T?[]` tests an array of nullable elements, while
`value is T ? [] : other` selects an empty array on a match.

## Struct values and inline layout

`struct` declares a composite type with value copying. It supports generics, fields, methods,
properties and interfaces, with the same construction syntax and field defaults as classes:

```vela
struct Vec2 { x: double; y: double; }
struct Body {
  position: Vec2;
  velocity: Vec2;
  step(dt: double): void {
    this.position.x += this.velocity.x * dt;
    this.position.y += this.velocity.y * dt;
  }
}
func update(bodies: Body[], dt: double): void {
  for (let i = 0; i < bodies.length; i++) { bodies[i].step(dt); }
}
```

Assignment, ordinary parameters and returns copy every struct field, including nested structs.
Reference fields copy their references and can still share their referenced objects; copying does
not clone an object graph. `let copy = bodies[0]` creates an independent value, so changing
`copy.position.x` does not change the array element. Classes retain reference semantics.

Struct fields embed inline in containing structs and classes. `Body[]` stores whole values
contiguously at a fixed stride, without separate nested objects. `Body?` has an independent presence
bit: null differs from a present Body whose fields contain default values. Structs containing
strings, classes, arrays, interfaces or dynamic fields still require GC tracing of those references.
Arrays of scalar-only structs require no element reference tracing. Value types do not promise
stack allocation or allocation-free behavior in every context.

Direct field writes and synchronous instance methods, getters and setters update a writable
receiver location. Locations include mutable bindings, writable class fields and array elements,
including writable struct fields nested within them. Receivers and indices evaluate exactly once.
Each write is immediately visible to callbacks and remains visible if a later operation throws.
Later writes preserve sibling fields changed by reentry. Array growth retains the original array
and index; removing that element or clearing a nullable location makes subsequent access fail
under the existing bounds or cast rules.

Const struct bindings and const struct fields reject direct field writes. Calling a method or
getter on them uses an independent copy, as do temporary values and ordinary property results.
A const array or class binding fixes its reference and still allows writes to mutable elements or
fields. Async struct methods receive a value copy and do not borrow the original location across
suspension.

Interface and dynamic conversions, extracted bound methods, and host or reflection boundaries use
boxes holding value snapshots. Methods mutate the boxed value, leaving the original struct
unchanged. Copying an interface or dynamic reference can share that box. Converting back to the
concrete struct produces a value copy. A bound method retains its own boxed state between calls.

Equality compares fields of the same struct type, recursively for nested structs; reference fields
follow their own type's equality. Map and Set keys hash fields and use collection equality,
including matching NaNs and equal signed zeros. Insertion and retrieval copy values, so mutating a
retrieved value cannot change a stored key. Array iteration bindings also receive copies; use
indices to update elements in place.

Structs cannot inherit, be inherited, declare abstract or override members, or contain recursive
fields requiring infinite inline storage. Recursion through class or array references is allowed.
Hot reload can replace methods; changing a published struct's fields, type parameters or inline
layout requires Reload. Host handles expose neither the compiler's internal aggregate ABI nor a
promise of C++ binary layout compatibility.

## Class construction from fields

Class members are public by default. Private names start with `#` in declarations and
accesses, such as `#count` and `this.#count`. Visibility modifiers and access sections
are not supported.
When a class has no explicit constructor parameter list, each public instance
field declares a same-name named constructor parameter. No field modifier is needed:

```typescript
class Counter {
  value: int;
  step: int = 1;

  #count: int = 0;

  constructor {
    // Fields corresponding to public parameters are initialized before this body executes.
  }

  next(): int {
    this.value = this.value + this.step;
    this.#count = this.#count + 1;
    return this.value;
  }
}

func main(): void {
  functionDemo();
  genericDemo();
  interfaceDemo();
  enumDemo();

  const counter: Counter = Counter(value: 40);
  print(counter.next());               // 41
}
```

Generated constructor arguments are named: a non-nullable public instance field without an
initializer is required, and one with an initializer supplies the default when omitted.
Nullable fields without initializers implicitly initialize to `null`: `text: string?;` and
`text: string? = null;` are equivalent, and their generated constructor arguments may be omitted.
This also applies to private, static, and `const` fields. Explicit initializers take precedence.
Private and static fields do not create constructor parameters. Private fields
of non-nullable types need an initializer, a field-formal parameter, or constructor-body assignment;
non-nullable static fields need an initializer. Calls retain `ClassName(...)` syntax without `new`.

Implicit `null` follows the same initialization order and readonly rules as an explicit initializer.
A nullable `const` field without an initializer is already initialized to `null` and cannot be assigned
again in the constructor body. Use a field-formal parameter such as `constructor(this.field)` to
initialize it from a parameter.

`constructor { ... }` is an optional body for the generated constructor, not
a zero-argument parameter declaration. Fields corresponding to public parameters initialize before that
body runs. Explicit arguments evaluate once in source order. Omitted defaults
then evaluate in field declaration order, followed by the constructor body.
A supplied argument skips its field's default. Defaults cannot access `this`
or caller locals. Each omitted default is evaluated for each construction;
an array default such as `values: int[] = []` creates an independent array for
each instance. Construction keeps its newly allocated receiver rooted. Pure field constructors store
arguments directly into fields; forwarding ordinary parameters to an explicit base
constructor uses a parameter window resolved at compile time.

Classes requiring hand-written parameters can instead declare
`constructor(name: Type, ...) { ... }`. That list defines the complete constructor
signature; fields do not add parameters. `constructor()` therefore declares a
zero-argument constructor. Defaults still run before the body, which must assign
any fields left uninitialized:

```typescript
class Box {
  value: int;
  text: string = '';

  #adjustment: int = 2;

  constructor(initial: int) {
    this.value = initial + this.#adjustment;
  }
}

const box = Box(initial: 40); // value = 42; no value/text constructor arguments
```

Parameter binding and field offsets are resolved at compile time. There is
no runtime annotation execution, reflection, or argument-name dictionary.

For explicit constructors, defaults run before the body; definite initialization
analysis requires every field to be initialized on every returning path. Reading
an uninitialized field, calling an instance method, or exposing `this` before
initialization is rejected. `#name` is available only in the declaring class lexical
scope, including its closures. Base and derived declarations of the same private name
have independent field slots and methods. Public `name` and private `#name` are distinct
members. Private members do not override and cannot be accessed through `super.#name`.
Static private members require the declaring class. Access through a dynamic receiver
inside that scope checks the declaring class at runtime; outside code cannot bypass privacy.

Changing `name` to `#name` deletes the old member and creates a private member. Retained version
handles or closures that still reference the deleted member block an Update until those references
are released or a Reload occurs. With the same private name, class closures keep their lexical
declaring class while accessing the current field.

Vela provides the `#constructor(...)` extension, callable only from its declaring class,
for example through a public static factory. `constructor(this.#value)` binds the private
field to the visible parameter name `value`, so callers write `ClassName(value: ...)`.

An instance `const` field is initialized once during construction. Defaults, field-formal
parameters and body assignments all count as initialization. Branches, loops and exception
paths must establish exactly one initialization on every normal exit. Later assignments,
compound writes and increments are rejected, including dynamic and reflected writes.
This is a shallow binding restriction: array and object contents remain mutable, and the
value need not be a compile-time constant. Static const fields are readonly after lazy initialization.

Inheritance follows four constructor rules. An absent base class or a base with no
parameters contributes an empty parameter list.

| Derived declaration | Constructor parameters | Base call |
| --- | --- | --- |
| No `constructor` | Base parameters followed by own public instance fields | Automatically forward base arguments |
| `constructor { ... }` without `super(...)` | Base parameters followed by own public instance fields | Automatically call the base, then execute the body |
| `constructor { ... super(...); ... }` | Own public instance fields only | Execute the written base call |
| `constructor(...)` | Exactly the explicit parameter list | Execute a written `super(...)`, or forward `super.param` parameters automatically |

The first three forms require named arguments, including when the base declares an
explicit parameter list. Explicit parameter constructors accept positional and named
arguments.
Merged signatures preserve base parameter names, types, requiredness and defaults, then
append own public fields in declaration order. Duplicate parameter names are compile
errors; use an explicit parameter list to resolve the conflict.
Private and static fields contribute no parameters. A private base constructor cannot be
automatically inherited or called.

```typescript
class Component<P> {
  props: P;
}

class ProgressBar extends Component<int> {
  width: int = 100;
  constructor { this.width += 1; }
}

const bar = ProgressBar(props: 42); // props = 42, width = 101
const create: (int, int) => ProgressBar = ProgressBar;
```

Explicit lists support field-binding parameters `this.field` and base-forwarding
parameters `super.param`. Each inherits its target's type, requiredness and default; a
forwarding declaration cannot repeat the type or override the default.
`this.field` binds an own instance field, including a private field. `super.param` names a
parameter in the direct base constructor signature. Neither creates a body-local variable;
read fields through `this.field`.
An ordinary `name: Type` parameter remains a local variable. Matching names do not
implicitly assign fields or forward arguments.

```typescript
class Counter { value: int = 40; }

class BonusCounter extends Counter {
  bonus: int = 2;
  constructor(super.value, this.bonus);
}

const counter = BonusCounter(); // value = 40, bonus = 2
const other = BonusCounter(41, 1);
```

`constructor(...);` is equivalent to the same list with an empty body. A constructor
cannot combine `super.param` with a written `super(...)`.
Without a written base call, forwarding parameters must supply every required base
parameter. Ordinary parameters do not forward automatically.
Compute base arguments with an explicit call:

```typescript
class ComputedCounter extends Counter {
  bonus: int;
  constructor { super(value: this.bonus * 20); }
}

const computed = ComputedCounter(bonus: 2); // value = 40, bonus = 2
```

An automatic base call runs before the derived constructor body. A written `super(...)`
executes at its source position, exactly once on every normal construction path.
Public instance fields must be initialized before entering the base. Private fields may
be assigned afterward when base construction cannot observe them. The analysis follows
virtual dispatch and transitive calls, field reads and writes, receiver escapes and closure
captures. New derived overrides revalidate ancestor initialization proofs. Every instance
field must be initialized before construction returns normally. Field defaults, generated
field parameters and `this.field` bindings take effect before the constructor body.

```typescript
class Panel { const title: string; const closable: bool = true; }
class TitledPanel extends Panel {
  const prefix: string;
  const #fullHeader: string;
  constructor(this.prefix, rawTitle: string, closable: bool = true) {
    super(title: '${this.prefix}: ${rawTitle}', closable: closable);
    this.#fullHeader = '[${this.title}]';
  }
  get header(): string { return this.#fullHeader; }
}
```

Omitted base defaults are evaluated once in the base declaration environment. Omission
remains distinct from explicit null.
These rules apply through generic substitution, multiple inheritance levels, constructor
values, Typed JSON and all execution modes.

## Static members

```typescript
class Counts {

  static #count: int = 0;

  static next(): int {
    Counts.#count = Counts.#count + 1;
    return Counts.#count;
  }
}
```

Non-nullable static fields require explicit initializers; nullable static fields default to null.
Each field initializes lazily on first
access and then persists across executions of the same compiled program.
Program copies share this state; separate compilations do not. Initializer
cycles report `CyclicInitialization`; failed initialization resets the active
initializer state for a later attempt. Static slots remain GC roots as long
as the program is alive. Static methods have no `this` and resolve directly.

## Explicit numeric conversions

```typescript
const whole: int = 42.9.toInt();
const fraction: double = whole.toDouble();
```

`int` and `double` expose `toInt()` / `toDouble()`. Double-to-int truncates
toward zero; non-finite values and values outside `[-2^63, 2^63)` report
`InvalidNumericConversion`. Int-to-double rounds according to binary64 and
can lose precision beyond 53 significant bits. Same-type conversions preserve
the value, including signed zero. These operations allocate no GC objects.
Arithmetic, assignment, arguments, and results still forbid implicit numeric
conversion. `is` and `as` do not perform numeric conversion.

`int.parse` / `int.tryParse` and `double.parse` / `double.tryParse` explicitly
convert complete strings to numbers. Integer parsing checks signed int64 bounds;
tryParse returns null for invalid text. See [numeric parsing](numeric_parse.md)
for radix selection, floating-point grammar, and errors.

## Fixed byte storage

`ByteArray(length: int)` owns zero-initialized, fixed-length raw bytes. Indexed
reads return int; writes require int values in 0..255. `ByteArray.from(int[])` and
`slice()` copy storage. `ByteData.view(bytes, ...)` shares and retains the owner
and provides checked unaligned integer/float access with Endian enum arguments.
Neither byte type implicitly converts to int[] or string. See
[byte storage and typed views](byte_data.md).

## Regular expressions

`RegExp` and `RegExpMatch` are built-in reference types with identity equality.
They support nullable annotations, fields, closures, invariant containers and
async payloads. RegExpMatch is created by searches; all properties and match
indexing are read-only. Coordinates count Unicode code points. See
[regular expressions](regexp.md) and the [example](../../examples/regexp.vela).

## Ordered Set and Map

```typescript
const names: Set<string> = Set<string>();
names.add("Vela");                  // bool: true when inserted
names.has("Vela");                  // bool
names.delete("Vela");               // bool: true when removed
names.clear();                       // void
const count: int = names.size;
const items: string[] = names.values();

const scores: Map<string, int> = ['Vela': 42];
scores.set('Dart', 40);              // void
const score: int? = scores.get("Vela");
const keys: string[] = scores.keys();
const values: int[] = scores.values();

for (const key in scores) {
  const value = scores.get(key);
  if (value != null) { print('${key}: ${value}'); }
}
```

An annotated destination also permits `Set()` or `Map()` with contextual type
arguments. Types are invariant; null keys/values require nullable parameters.
`get()` returns null for a missing key; `has()` distinguishes missing entries
from a stored null. Maps also expose `has`, `delete`, `clear`, and `size`.
Snapshot arrays preserve insertion order. Updating an existing key retains its
position; removal and reinsertion place it last. Strings compare by contents,
reference values by identity, all NaNs are the same key, and +0/-0 are the same
key. Ordinary numeric equality keeps its existing IEEE semantics.

Collection loops bind one read-only name. A Map loop iterates a snapshot of its
keys in insertion order; `get(key)` reads the current value and returns null if
the key has been removed. Use `for (const value in scores.values())` to iterate
a value snapshot. Loop bindings do not support destructuring.

Keys and values use typed contiguous storage with an open-addressed hash index
and insertion-order links. Lookup/update is expected amortized O(1); snapshots,
clearing and live-entry tracing are O(size). String-key hashing additionally
costs O(key byte length). Capacity growth and compaction
occasionally cost O(size). Backing allocations count toward heap pressure and
are released by GC. Arrays are growable `T[]`; no duplicate `List<T>` container
is introduced. See [growable arrays](arrays.md).

### Map literals

`[key: value]` creates an ordinary `Map<K, V>`, with trailing commas and nested
arrays or maps. Both sides are expressions: `key` reads a variable, while `'key'`
is a string. A `Map<K, V>` context checks each entry; otherwise key and value
types are inferred independently without merging int/double or heterogeneous
types. Empty Maps use `[:]` and require a Map context; `[]` always denotes an
array. Dynamic alone does not determine an empty Map's arguments. Null can infer
the `null` type independently and must satisfy any established nullable or dynamic
entry context; void is invalid.

```vela
const names = ['language': 'Vela'];
const empty: Map<string, int> = [:];
const payload: Map<string, dynamic> = ['name': 'Vela', 'age': 7];
const make: (int) => Map<string, int> = value => ['answer': value];
```

Each evaluation creates a fresh Map, then evaluates each key, checks its
conversion, evaluates its value, checks that conversion, and inserts the entry.
Expressions run once in source order. Duplicate keys replace values while
retaining first insertion order, and still evaluate every expression. Failure
stops later entries and preserves external effects. Reference values are shared
as with `set`; const does not freeze the collection.

Map expression statements and arrow lambda expression bodies use brackets directly,
without extra parentheses. `() => [:]` returns an empty Map with a Map result
context. Bare `{ ... }` denotes a closure. Old brace Map literals, leading literal
type arguments, field shorthand, Set literals, destructuring and
collection spread are unsupported.

Keys and values may suspend with `await`. The partially built Map and evaluated
keys remain rooted across suspension, allocation and calls. Resumption and
deoptimization preserve completed entries without repeating expressions.
Errors stop construction without publishing a partial result. Existing global
initializers follow [module lifetime rules](modules.md). Editor tools resolve
symbols inside each expression and treat string keys as data. Formatting
preserves the distinction between Maps, arrays and closures.

## Unicode code points and graphemes

```typescript
const text: string = "e\u0301🇨🇳";
const points: int[] = text.codePoints();
const clusters: string[] = text.graphemes();
const count: int = text.graphemeLength;
const first: string = text.graphemeSlice(0, 1);
```

Strings remain validated UTF-8. Existing `length`, indexing, `slice`, and
search offsets use Unicode code points. Grapheme APIs use extended grapheme
clusters, with an inclusive start and exclusive end. Invalid slice bounds
report `IndexOutOfBounds`. No normalization or locale-specific tailoring is
performed. Segmentation uses pinned utf8proc 2.12.0 / Unicode 18.0.0.
`codePoints()` and `graphemes()` materialize exact-sized arrays through linear
passes; they do not rescan a string once per indexed element. Grapheme length
and slicing scan linearly; they do not promise constant-time random access.

## Execution and ownership

Calls, including recursion and closures, use native entries with logical trace
frames and physical-stack protection. Call-depth or stack exhaustion reports
`StackOverflow`; ordinary caught/returned errors allow another call.
Mutable captures use shared GC cells, constant captures use values, and method
values keep their receiver alive. Bound functions and closures currently
allocate GC objects. Class and interface virtual calls share precomputed selector
tables. Selector identities distinguish declaring members and getter/setter kinds;
each receiver type maps them to its implementations. Closed AOT retains implementations
needed by reachable selectors and receivers. A proven unique target or exact receiver
type allows a direct-call optimization without changing polymorphic behavior.

Program metadata is validated at compilation/loading, then shared immutably.
Layout tables are shared across functions. The owning Isolate must outlive
programs, function handles, and their borrowed layouts. Exact roots and write
barriers cover captures, static slots, and collections.
Large-object tracing is not subdivided into per-entry work budgets, so the
incremental collector does not guarantee a hard maximum pause time.
