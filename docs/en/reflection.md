# Runtime reflection

[**English**](reflection.md) | [简体中文](../zh-CN/reflection.md)

Use `[Reflect]` to register declarations at compile time. The global `Reflect`
API describes types, discovers registered members and locates methods by
attribute. Descriptors perform checked reads, writes, calls and construction.
Script and C++ use the same runtime metadata in JIT and AOT. No import is
required.

```vela
[Reflect]
class Counter {
  value: int = 10;
  static total: int = 0;

  add(amount: int): int {
    this.value += amount;
    return this.value;
  }
}

func main(): void {
  const counter = Counter();
  const info = Reflect.typeInfo<Counter>();
  const field = info.findField('value');
  if (field != null) {
    field.setValue(counter, 20);
  }

  const method = info.findMethod('add');
  if (method != null) {
    const arguments = CallArguments(items: [
      CallArgument(value: 5, name: 'amount'),
    ]);
    print(method.invoke(counter, arguments)); // 25
  }
}
```

The [runnable example](../../examples/reflection/main.vela) also covers
construction, properties, enums and [Hot Reload](../../examples/README.md#runtime-reflection).

## 1. Scope

Discovery describes the current compiled program. A metadata query never loads
modules, runs initializers or getters, constructs business objects or generates
code. Top-level functions, global variables, persisted identities, serialization,
open generic specialization at runtime and editor UI are outside this API.
See the [standard declarations](../../compiler/frontend/builtins/reflection_builtins.h)
for the script types.

## 2. Registration and visibility

Type structure, reflection registration and public access are independent.
`Reflect.typeInfo<T>()` and `Reflect.typeOf(value)` can describe an unregistered
type. Querying the member catalog of an unregistered nominal type fails with
`ReflectionUnavailable`. A registered type can have an empty catalog.
Signatures, ordinary public visibility, exports and dynamic dispatch grant no
additional registration. Selecting private metadata never grants access, even
inside the declaring class.

Source attributes and explicit compiler selections bind to canonical declarations
and concrete type arguments. Repeated selections merge. Invalid declarations,
member kinds or specializations fail compilation. Inherited queries use the
registration of the actual declaring type. Structural types with no members of
a requested kind return empty results for valid queries. Internal capture cells,
bound-method wrappers and suspended frame storage stay hidden.

## 3. Static queries

| Call | Result | Meaning |
| --- | --- | --- |
| `Reflect.typeInfo<T>()` | `TypeInfo<T>` | Describe a concrete static type without creating a value. |
| `Reflect.typeOf(value)` | `TypeInfo<dynamic>` | Describe the runtime value, retaining declared collection element types. |
| `Reflect.getTypes(module)` | `TypeInfo<dynamic>[]` | List registered concrete nominal types in a module. |
| `Reflect.findType(module, name, typeArguments: ...)` | `TypeInfo<dynamic>?` | Match the declaration name and complete list of `TypeDescriptor` arguments, empty by default. |
| `Reflect.voidType()` | `TypeInfo<dynamic>` | Describe the absence of a result. |
| `Reflect.revision()` | `int` | Read the current publication revision. |
| `Reflect.findMethods<T>()` | `MethodAttributeMatch<T>[]` | Find public methods by attribute, optionally filtered by `module`. |

Use the canonical module URI and unqualified declaration name. An unknown module
yields an empty list or null. Import prefixes and generated specialization
names have no role in identity. Transparent aliases resolve to their underlying
types. Enumeration sorts by declaration name and canonical type argument key.
Only registered, compiled applications appear. `Reflect.typeOf(null)` describes
Null. A specialized generic function can forward `Reflect.typeInfo<T>()`.

## 4. Type descriptors

A `TypeInfo<T>` is a read-only runtime handle extending `TypeDescriptor`.
`T` constrains the receiver of instance fields, properties and methods.
`TypeInfo<dynamic>` checks the receiver at runtime. Member values, arguments
and results cross a checked `dynamic` boundary in both cases.

```vela
func inspect(component: dynamic): void {
  for (const field in Reflect.typeOf(component).getFields()) {
    print(field.name);
    print(field.type.name);
    print(field.getValue(component));
  }
}
```

| Property | Meaning |
| --- | --- |
| `id: TypeId` | Canonical identity within the Isolate |
| `name: string`, `module: string?` | Display name and canonical declaring URI where applicable |
| `kind: TypeKind` | Primitive, nominal, collection, callable, async or other standard kind |
| `isNullable: bool`, `isRegistered: bool` | Explicit nullability and current nominal registration |
| `typeArguments: TypeInfo<dynamic>[]` | Concrete arguments in declaration order |
| `baseType: TypeInfo<dynamic>?`, `interfaces: TypeInfo<dynamic>[]` | Direct base and deterministic interface list |
| `signature: SignatureInfo?` | Function parameters and return type, null for other types |

`TypeKind` includes `Void`, `Null`, `Dynamic`, `Never`, `Bool`, `Int`, `Double`,
`String`, `MutableString`, `Array`, `Set`, `Map`, `Function`, `Class`, `Struct`,
`Interface`, `Enum`, `Future`, `Completer`, `Timer`, `CancellationToken`,
`ByteArray`, `ByteData`, `RegExp`, `RegExpMatch`, `ReactiveList` and `ReactiveRead`.
External classes have kind `Class`. Structural signature parameters expose
`type`, `isOptional` and `isRest`. Only declaration parameters have names and
default information.

`isInstance(value)` checks runtime constraints. `target.isAssignableFrom(source)`
checks assignment in that direction, preserving nominal identity, invariant
containers, callable signatures, nullability and Future payloads. No numeric
conversion occurs. Nullable forms share declaration relationships and
registration with the underlying type. `dynamic` has its own null rules.
Void accepts no instance and either side of a Void assignment query raises
`TypeError`. `TypeId` and `MemberId` support equality and hashing. They are
opaque, Isolate-local identities with no conversion from raw addresses or
persisted integers.

## 5. Member queries

`MemberInfo` exposes `id`, `name`, `declaringType`, `kind`, `visibility` and
`isStatic`. The member kind distinguishes fields, properties, ordinary methods,
getters, setters, constructors and enum members.

| Enumeration | Lookup | Element |
| --- | --- | --- |
| `getFields()` | `findField(name)` | `FieldInfo<T>` |
| `getProperties()` | `findProperty(name)` | `PropertyInfo<T>` |
| `getMethods()` | `findMethod(name)` | `MethodInfo<T>` |
| `getStaticFields()` | `findStaticField(name)` | `StaticFieldInfo` |
| `getStaticProperties()` | `findStaticProperty(name)` | `StaticPropertyInfo` |
| `getStaticMethods()` | `findStaticMethod(name)` | `StaticMethodInfo` |
| `getEnumMembers()` | `findEnumMember(name)` | `EnumMemberInfo` |

Field, property and method operations accept an optional `MemberQuery`.
`scope` defaults to `MemberScope.IncludeInherited`. Choose `MemberScope.Declared`
for local declarations. `visibility` defaults to `MemberVisibilityFilter.Public`
and also accepts `Private` and `All`. These filters only narrow the catalog.
Method lookup also accepts `typeArguments`, defaulting to an empty array.
An incomplete generic match returns null.

Lookup is case-sensitive. Absent or filtered entries return null. The effective
declaration is selected before filtering, so an unregistered override hides the
base entry. A descriptor reports the actual declaring type. Interface calls
dispatch by selector. Ordinary calls follow the language's dispatch rules.
Enumerations return independent arrays in name and concrete argument order.
Enum entries use original declaration order. `ordinal` never changes when some
members are omitted, and `value` retains its enum type. Querying enum members on
another kind fails with `TypeError`.

### Fields and properties

Both expose `type`, `getValue(receiver)` and `setValue(receiver, value)`.
Instance operations require a non-null compatible receiver. Static operations
omit the receiver and use the normal global slots. Descriptors retain no
business object. Reads perform ordinary initialization, including lazy fields
introduced by Hot Reload. Writes check types, mutability and GC barriers.

A property groups its accessors by logical name. `getter` and `setter` expose
registered method handles or null. They have distinct identities, visibility
and permissions and stay out of ordinary method lists. A registered public
accessor makes the property public. `canRead` and `canWrite` report currently
available public operations. Each access checks again at execution.

### Calls and construction

Methods expose `parameters`, `returnType`, `typeArguments` and `isAsync`.
The last reflects the declaration. A synchronous function may return a Future.
`invoke(receiver, arguments)` uses the supplied instance. Static methods and
constructors use `invoke(arguments)`. `getConstructor()` returns the single
registered `ConstructorInfo` or null. Generated and explicit constructors
follow [normal initialization](core_language.md#class-construction-from-fields).

Each `ParameterInfo` describes a script parameter with `name`, zero-based
`position`, `type`, `isOptional`, `isRest` and `hasDefault`. The last flag
does not evaluate or expose the expression. Hidden receiver and ABI arguments
are excluded. A void call returns null at the dynamic boundary. A Future passes
through without implicit waiting or cancellation.

## 6. Arguments and execution

`CallArguments()` starts with an empty `items: CallArgument[]`.
`CallArgument(value: v)` is positional. Supply a nonempty `name` for a named
argument. The array retains order and duplicate names. Expressions evaluate
once before `invoke`. Binding uses a stable snapshot, including across reentry.

1. Keep the receiver and arguments rooted. Select one current publication,
   resolve the stable target, then check registration and access.
2. Validate the member kind, instance or static form and receiver.
3. Bind all arguments. Reject positional arguments after named ones, duplicate
   bindings, unknown names, missing requirements and invalid rest arguments.
   Constructors use named arguments. Validate full types before user code.
4. Execute the ordinary operation with its GC, stack, host and execution limits.
   Evaluate defaults only for omitted arguments. Explicit null is a value.
5. Return the original result or propagate the original failure and release
   temporary storage.

There is no numeric coercion, conversion by container copy or guessing enum
identities. Invalid inputs cannot enter user code or evaluate defaults. Once
execution starts, the usual rules for side effects apply.

## 7. Failure categories

Scripts use the [exception model](exceptions.md). C++ uses `Result<T>`.
Branch on the [status](../../base/execution_status.h) rather than message text.

| Result | Meaning |
| --- | --- |
| Null or empty array | Valid lookup with no match |
| `TargetDeleted` | The original declaration was deleted, even if its name was reused. |
| `ReflectionUnavailable` | The nominal type is unregistered, registration was withdrawn or an existing accessor was omitted. |
| `ReflectionAccessDenied` | The selected access path is private. |
| `TypeError` | Wrong member kind, missing accessor, illegal Void assignment check or invalid binding form |
| `InvalidCast` | Incompatible receiver, argument or stored value |
| `InvalidIsolate` | C++ mixed contexts, handles or values across Isolates. |
| `ExecutionStopped` | The owning execution has stopped. |

Allocation, depth, initialization and user failures retain their existing
codes, payloads and source stacks. Deletion takes precedence over registration
and argument errors.

## 8. C++ API

Include `<vela/host.h>`. [`vela/reflection.h`](../../include/vela/reflection.h)
defines the complete signatures. `Reflection::Bind` selects a closed
`NativeInstance` or development dispatch. `TypeOf`, `GetTypes`, `FindType` and
`Revision` use that context. `Type<T>::Describe` returns `TypeInfo<T>`.
`TypeDescriptor` exposes `id`, `Describe`, `IsInstance` and `IsAssignableFrom`.
Isolate-bound structural types can be described without a program. Nominal
catalogs require a program or session.

`GetFields`, `FindField` and the corresponding property, method, static,
constructor and enum queries follow the script filters and lookup rules.
`MemberInfo::Describe` and `TypeDescriptor::Describe` return copied
`MemberDescription` and `TypeDescription` records with rooted related types.
Optional fields use `std::optional`, lists use `std::vector`, and record fields
use snake_case. `ReflectionMemberKind` distinguishes member kinds.
`GetType` describes a field or property value, method result, or owning type
for constructors and enum entries.

Use `GetValue`, `SetValue` and `Invoke` with `HostValue<T>` receivers.
`TypeInfo<Value>` uses `Local<Value>`. Static operations omit receivers.
Properties offer `CanRead`, `CanWrite`, `GetGetter` and `GetSetter`.
Enum descriptors supply `Ordinal` and `GetValue`. Supply a destination
`HandleScope` for rooted results. `CreateValue<T>(scope, value)` encodes a
`Result<Local<Value>>`. Type arguments use `std::span<const TypeDescriptor>`.
`CallArguments` is `std::span<const CallArgument>`. For example,
`std::array{CallArgument(value, "amount")}` binds a named parameter.
Names and handles are borrowed for the call. Successful values and error
payloads are rooted on return.

Operate, copy and release descriptors on the Isolate thread. Only copied
display data can cross threads. [External classes](native_class_bindings.md)
expose registered operations without revealing C++ addresses or data fields.

## 9. Publication, ownership and Hot Reload

Each operation holds one publication containing layouts, metadata, registrations
and code. A reloadable handle resolves its stable identity on each operation.
Enumeration snapshots membership. A copied parameter or attribute retains the
data seen at query time. Compare revisions around multiple metadata reads if
they must agree. Never repeat a side-effecting operation automatically.

- Updated method bodies apply to later calls. Active frames keep their version.
- Field reordering preserves handles. Newly registered fields initialize on
  ordinary access. Changed defaults leave existing values intact.
- Withdrawal hides new lookups. Deletion retires the identity. Reusing the
  name creates a new identity. Registration itself does not affect equality.
- Incompatible ABI or enum changes require Reload. Development change
  notifications carry generation and revision for cache invalidation.

Closed descriptors retain their program. Session handles retain type identities
without pinning every historical image. Managed descriptors participate in
ordinary GC, including cycles through globals. Independent host handles are
external roots. Release them before full Reload and rebind in the new Isolate.
See the [reload tests](../../compiler/jit/reflection_reload_unittest.cc).

## 10. Compilation and AOT

The frontend binds owners, accessors, logical properties, signatures, attribute
data and explicit selections. The semantic model, Typed IR, native layouts,
JIT and AOT carry the same facts. Cache fingerprints include registration,
target and attribute changes. Editor tools and the REPL use the standard
declarations.

AOT retains the reachable registered entries, including accessors, constructors,
initializers, host imports and interface implementations, and remaps image-local
indices. Structural queries alone need no blanket retention of functions.
Executables, objects and static libraries support reflection without source,
LLVM or a JIT. Private metadata grants no executable permission.

## 11. Resources and cost

Registration increases metadata and reachable code. The first query builds
indexes and first invocation materializes the required signature. Index
preparation deduplicates recursive type graphs. Name and identity lookups
target amortized constant or logarithmic cost. Enumeration scales with the
result size. Caches follow publication changes and never retain field addresses
across safepoints.

## 12. Verification

[Runtime tests](../../compiler/jit/runtime_reflection_unittest.cc) exercise
receivers, named and positional snapshots, defaults, errors, GC and reentry.
[Artifact tests](../../tools/reflection_unittest.py) compare JIT with source-free
AOT and both bindings. Recorded Windows x64 acceptance includes Debug and
Release C++ tests and Release CLI and distribution checks. Linux and macOS
acceptance remains open. The [benchmarks](../../benchmarks/README.md) separate
registration, lookup, access, invocation, construction, attribute discovery and
retention across reloads. See the [measurements](../../benchmarks/results/rolling_summary.json).

## 13. Compiler selections for embedding

`frontend::ReflectionSelection` selects a type or particular members in the
module's lexical scope. `frontend::ParseTypeSource` parses type text. Supply
all concrete type and method arguments. Select inherited declarations on their
owner and select each accessor separately. A type-only selection registers
only the type.

`jit::SourceOptions.reflection` and `DevelopmentOptions.reflection` hold
selections. Omitting `SourceUpdate.reflection` keeps the committed set. Supplying
it replaces the entire compiler selection, with an empty list withdrawing it.
Source attributes remain independent. Failed candidates leave the current
publication intact. Full Reload uses the selected inputs in the new environment.

## 14. Source attributes

Place `[Name]` or `[Name(...)]` before a declaration. An attribute class extends
`Attribute`. `Reflect` and its subclasses also register their targets. An
ordinary `Attribute` subclass adds metadata without granting registration.
Attributes do not propagate to subclasses or overrides.

| Target of `[Reflect]` or a derived attribute | Registration |
| --- | --- |
| Class, including `external class` | The type and its own public fields, accessors, concrete methods, static members and available public constructor |
| Field, accessor, method or constructor | That member and its owner |
| Interface or enum | The type alone |
| Interface method or enum member | The member and its owner |

Marking just `Counter.value` leaves other fields and the constructor out of
the catalog unless selected elsewhere. A public getter never authorizes a
private setter. Top-level functions, globals, aliases and imports are invalid
targets. Generic attributes on declarations follow concrete specializations
already compiled or explicitly retained.

Use named generated-constructor arguments. Values and field defaults support
direct booleans, integers, doubles, strings, enum values and null, including
unary minus on numbers. Nullable and dynamic fields without initializers still
require arguments. Use `= null` for an optional null default. User constructor
code, function calls, interpolations and containers are invalid. The compiler
checks target, type, missing or duplicate arguments and repetition.

```vela
[AttributeUsage(allowMultiple: true)]
class Button extends Reflect {
  label: string = '';
}

class Counter {
  value: int = 0;

  [Button(label: 'Reset')]
  reset(): void {
    this.value = 0;
  }
}

func main(): void {
  for (const selected in Reflect.findMethods<Button>()) {
    print(selected.attribute.label); // Reset
  }
}
```

Repetition is disabled by default for each concrete attribute type.
`AttributeUsage` itself is single-use on attribute classes. Permitted repeated
applications preserve source order, including identical data. Here `Button`
registers `reset` and `Counter`. The field and constructor remain unselected.

## 15. Method discovery by attribute

`Reflect.findMethods<T extends Attribute>(module: string? = null)` returns
`MethodAttributeMatch<T>[]`. Supply a concrete attribute type. Omit `module`
or pass null for the current program. A canonical URI restricts results to the
method's declaring module. Unknown modules and unmatched queries return an
empty array.

Only registered public instance and static ordinary methods directly annotated
with `T` or a derived type match. Constructors, accessors and private members
are excluded. A class annotation never manufactures method annotations.
Inherited declarations count once. Each matching annotation yields a record
ordered by module, declaring type and arguments, method name and arguments,
then annotation position.

Each record has read-only `method: MemberInfo`, `attribute: T`,
`instanceMethod: MethodInfo<dynamic>?` and `staticMethod: StaticMethodInfo?`.
One operation is non-null. Supply a receiver to the instance operation and
the normal argument pack to either. Discovery invokes no user code. Every
query creates independent attribute copies with the actual derived type.
Editing a copy leaves the catalog intact. After Hot Reload a saved copy keeps
its data while the method handle resolves the current target.

The runtime indexes attribute types and their ancestry. Work scales with
matching records and copied data. AOT retains the concrete attribute layouts,
data and method dependencies. Cache identity includes annotation order and
owner. This query does not supply a general API for reading arbitrary target
attributes.

## 16. References

The descriptor model draws on [.NET Type](https://learn.microsoft.com/en-us/dotnet/api/system.type)
and the declared and inherited queries in [Java Class](https://docs.oracle.com/en/java/javase/25/docs/api/java.base/java/lang/Class.html).
Vela's [type rules](core_language.md), [generics](generics.md) and
[host lifetime rules](native_embedding.md) govern execution.
