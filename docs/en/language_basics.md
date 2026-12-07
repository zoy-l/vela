# Basic language contracts

[**English**](language_basics.md) | [简体中文](../zh-CN/language_basics.md)


This document defines the P0 control-flow, nullability, scope, and diagnostic
contracts. Numeric conversions remain explicit; `int` and `double` do not mix.

## Switch statements

```typescript
switch (value) {
  case 0:
  case 1:
    print("small");
    break;
  default:
    print("other");
}
```

The selector is evaluated exactly once. Its type must be non-nullable `int`,
`bool`, `string`, or an enum. Case labels must have that exact type and be
compile-time constants. Supported constants include literals, explicitly
qualified enum members, earlier `const` bindings with constant initializers,
and supported unary/binary constant expressions. Calls, mutable bindings,
overflow, and division by zero cannot produce case constants. Duplicate case
values and multiple defaults are errors.

Empty labels share the following statements. A non-empty branch with a path
into the next label is a compile-time error; use `break`, `continue`, `return`,
`throw`, or control flow that exits on every path. The final branch may finish
normally. A default may appear anywhere and follows the same rule; it is entered
only when no case matches. An empty switch still evaluates its selector.

`break` exits the nearest loop or switch. `continue` targets the nearest loop,
passing through enclosing switches; in a `for` loop it executes the increment.
Each case body has a separate lexical scope, so entering a later case cannot
observe uninitialized declarations from an earlier case. Use an outer binding
to share state between branches.

Return analysis composes fallthrough branches from last to first, consumes
switch breaks, and preserves loop continues. Without a default, an unmatched
selector remains a fallthrough path. Exhaustive `match` expressions are a
separate construct; see [P1 matching contracts](core_language.md#normal-enums-and-exhaustive-match-expressions).

Lowering retains typed comparisons and jumps for dispatch; native optimization
selects the final machine representation, including table-based forms where
applicable. Labels have no runtime evaluation or allocation. Native frame and
argument budgets are defined in [execution contracts](native_execution.md).

## Nullable types

`T?` contains exactly the values of `T` plus `null`. `T` may be assigned to
`T?` without changing its representation or value. This is type widening;
it does not allow numeric conversion or a different underlying type.
`null` cannot initialize or be returned as a non-nullable type.
The `?` suffix describes the type, not whether a variable, field, or argument
may be omitted. Local declarations still require initializers.

```typescript
func read(value: int?): int {
  if (value == null) return 0;
  return value + 1;
}
```

Nullable parameters, locals, returns, class fields, and array elements are
supported. `void?` and repeated `?` suffixes are errors. A bare null initializer
requires an explicit nullable annotation. Array suffixes bind in source order:

| Type | Meaning |
| --- | --- |
| `int?[]` | Non-nullable array of nullable integers |
| `int[]?` | Nullable array of non-nullable integers |
| `int?[]?` | Nullable array of nullable integers |

Array element types remain invariant: an existing `int[]` is not an `int?[]`.
An array literal may use its expected element type, including null elements.

Non-null checks promote local variables and parameters on applicable paths.
The analysis understands `== null`, `!= null`, operand reversal, logical
negation, short-circuit `&&`/`||`, and guard returns. A statically non-null
initializer or assignment establishes a flow fact, and each assignment
replaces the previous fact. The declared type stays the same, so an `int?`
local still accepts null and supports `??`.

Facts for captured locals survive calls and suspension when the binding has no
assignments. Assignments anywhere in the lexical scope invalidate the facts at
those boundaries. Mutable captures share storage, so an assignment in the owning
function can affect an asynchronous closure before it resumes.
Branches intersect facts at joins. Loops and switches conservatively discard
facts for locals they may write. Loop backedges and continue paths cannot
reuse a fact that a previous iteration could invalidate.

```typescript
func main(): void {
  let value: int? = 3;
  print(value + 1); // 4: the initializer proves value is non-null.
  value = null;
  // print(value + 1); // Error: value may be null.
}
```

Using an operand that may be null in numeric arithmetic, ordering, bitwise
operations, or boolean conditions reports the operand and requests a null check.
String concatenation and interpolation still format nullable primitive values
under the [string-context rules](strings.md).

Conditional expressions check each arm with its condition's facts and merge
only facts shared by both arms. A write in one arm does not affect checking
the other arm; for example, `value != null ? value.length : 0` is valid.
A `T` arm and a `null` arm infer `T?`. An expected type can also provide a common
supertype for both arms, such as `Widget?` for `null` and a `Text` widget.

Fields and indexed elements are not promoted because another operation may
change their contents. For a non-null value, copy the value to a local and check
it, or use `?.` for a member and `?.[index]` for an indexed element. A null
receiver skips the rest of the continuous chain, including call arguments
and indices, and yields `null`. For example, `node?.committed.label` works
when `committed` is a non-nullable field. If the field itself is nullable,
use `node?.committed?.label`. Parentheses end the chain, so the result of
`(node?.committed)` needs a null check before ordinary member access.
When a chain ends in an assignment or an increment, a null receiver skips
the write and any right-hand operand.

`left ?? right` evaluates the left operand once and evaluates the right operand
only when the left result is null. It returns the selected value without
assigning to the left variable, field, or array element. `??=` is not supported;
writing the result back requires explicit assignment.

```typescript
let value: int? = null;
const result: int = value ?? 42; // result is 42; value remains null.
```

Null comparisons are allowed for value types. Null equals only null. Equality
allows matching underlying types, plus class and interface types where one is a
subtype of the other. Non-null strings compare by contents, primitives by their
typed equality, and structs by their fields. Class instances, collections,
function values of the same type, and string builders compare by identity.
For example, `const callback = work` saves one function value, so
`callback == callback` is true. Evaluating a named function as a value twice
creates two function objects.
Non-null `Reactive.read<T>` operands read their payloads in value comparisons.
When comparing two handles of the same reader type and either is nullable,
`==` and `!=` compare handle identity.

Statically typed array, Map, and Set `==` and `!=` require matching collection kinds and type arguments;
either operand may be nullable. Separately created collections remain unequal
even when their contents match. Mutating a collection does not change its identity.
JIT and AOT compare statically typed collection pointers directly, including
nullable references, without traversal or allocation, in O(1) time.
Comparisons through `dynamic` use the same identity semantics through the existing
dynamic operation's value-kind checks.

Registers and fields already store tagged `Value` slots, so nullable values
need no wrapper object. Nullable primitive arrays use contiguous `Value`
slots. Nullable reference arrays retain pointer-sized elements, using a null
pointer for null. Non-nullable primitive arrays retain compact native storage.
GC scans reference arrays and applies their existing write barriers.

## Scope and declaration order

Top-level types, function signatures, fields, and method signatures are
collected before function bodies. They may refer to later declarations,
including mutually recursive functions. Type/function name collisions are
errors. Field and method names cannot collide within a class.

Local bindings become visible after their initializer is checked. Initializers
may refer to an existing outer binding of the same name; self-reference without
an outer binding is an unknown-name error. Locals must be declared before use.
Duplicates in one scope are errors. Function parameters and the outer function
body share a scope, so the body cannot redeclare a parameter.

Nested blocks may shadow outer bindings. Locals also take precedence over
global function, constructor, and enum names; a local value cannot be called
as a function. `this` is reserved for the constant method receiver and cannot
be declared or shadowed explicitly. `const` prevents rebinding, not mutation
through object or array references.

An `if` branch or loop body has a local scope even without braces. A `for`
initializer is visible to its condition, body, and increment, but not after
the loop. Each case has its own scope as described above.

## Diagnostic locations

Lexer tokens, AST nodes, and IR instructions carry a compact source ID and
one-based line/column. Columns count UTF-8 bytes; tabs count as one byte, and
LF advances the line. CRLF source also advances once per LF. Filenames are
stored once in the program rather than copied into every AST node.

Diagnostics own their source path, so results survive destruction of the parsed
program. File checking and compilation report the actual imported file for
syntax and type errors. Import resolution failures point to the importing
string literal. In-memory multi-source compilation uses `<source:1>`,
`<source:2>`, etc. Single unnamed sources retain line/column without a path.
The CLI renders `path:line:column: error: message`.

An argument type error points to its value, including for named arguments, and
reports its actual type, parameter name, and required type. A failed call does
not produce further type errors from expressions that depend on its result.

Duplicate declarations point to the repeated declaration token; duplicate
enum members retain their individual location. Unterminated block comments
point to their opening delimiter. Parser recovery preserves closing braces
and the following top-level declaration after an incomplete function body.
