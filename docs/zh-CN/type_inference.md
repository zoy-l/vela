# 类型推导

[English](../en/type_inference.md) | [**简体中文**](type_inference.md)

Vela 在编译期从表达式推导类型，也可以由外层声明或操作提供预期类型。推导不引入 `any`、运行时类型探测或隐式数值转换。

## 字段初始值与参数默认值

class 和 struct 的字段可以从初始值推导静态类型。脚本参数可以从默认表达式推导类型。推导在声明所在的作用域内完成，导出的声明也遵循相同规则。

```vela
class AxisSize { static grow(): AxisSize { return AxisSize(); } }
export class Style {
  width = AxisSize.grow();
  height: double?;
}
func scale(factor = 1.0): double { return factor; }
func pad(left: int, right = left): int { return right; }
```

这里 `width` 的类型是 `AxisSize`，`factor` 是 `double`，`right` 是 `int`。省略实参时才使用默认值。若要接受显式传入的 `null`，可写成 `factor: double? = 1.0`。空集合 `[]`、`[:]` 需要元素或键值类型上下文；`null` 可独立推导为 `null`。没有初始值的字段需要标注类型。对于有预期函数类型的 lambda，参数类型优先取自该签名。external 参数和命名函数返回值需要显式标注。

命名脚本函数、方法和显式构造函数的普通参数没有默认表达式时，也必须标注类型。`this.field` 和 `super.parameter` 等构造绑定参数从目标声明继承类型。

## 泛型调用与统一约束

泛型声明可以使用单一 `extends` 上界。所有已加载模块中的泛型定义在未实例化时也接受检查；类型参数只能使用其已声明的能力。完整声明与执行契约见[泛型系统](generics.md)。

泛型函数、实例/静态方法、类构造和透明泛型构造别名允许省略全部类型实参。编译器从调用实参、外围预期类型、回调签名和声明上界收集约束，再确定具体特化。显式类型实参固定对应参数，不能被推导改写；类型标注中的 `Box<int>`、`Map<string, int>` 等仍须写完整，不从后续语句反推类型。

```typescript
func identity<T>(value: T): T { return value; }
func apply<T, U>(operation: (T) => U, value: T): U { return operation(value); }
class Box<T> { value: T; }

const id = identity(42);
const box = Box(value: id);
const operation: (int) => int = identity;
const answer = apply(value => value + 2, 40);
const scores: Map<string, int> = Map();
```

普通实参首先提供类型信息；依赖上下文的 lambda、泛型函数值和空构造在所需类型确定后检查。嵌套调用的输出类型变量若依赖后续实参提供的上下文，同样延迟求解。回调书写在提供类型的实参之前不会失去上下文。变量初始化、赋值、字段、构造参数、函数实参、return、条件表达式、`??` 和 `await` 通过同一个表达式检查入口传递预期类型。预期类型是求解线索，不能替代最终赋值关系检查。

数组 `map/reduce`、Set/Map/Completer 构造、Future 工厂和用户泛型共用类型约束求解器。Future 对载荷采用和 `wait` 结果数组的处理属于各自公开 API 的语义；声明了形参列表的普通回调严格匹配参数数量，数组回调允许末尾参数省略。裸 `{ ... }` 闭包从上下文采用完整签名并忽略所有入参，异常回调按声明的异常类型筛选。这些调用契约不改变共同的推导规则。

没有相关声明上界时，推导只合并相同类型及现有的可空关系。上界还可通过真实的 class 继承或显式接口实现提供证据，例如 `T extends Reader<E>` 可从具体 T 的 `Reader<int>` 实现推导 E 为 int。参数依赖及 F-bound 一起传播，结果必须是唯一的最具体有效解；不会猜测任意业务父类型。推导不隐式合并 int/double，不创造联合类型，已有容器的实参保持不变性。数组字面量仍按其上下文创建存储。

信息不足、约束冲突或最终实参不匹配时产生编译错误，不降级为 dynamic，也不把上界作为缺省实参。`const values = Map()`、无函数上下文的 `const operation = identity`，以及对 `empty<T extends Reader<int>>(): T[]` 的无上下文调用 `empty()`，都不能据此获得类型实参。dynamic 不能证明显式上界；只有声明、实参或操作本身具有 dynamic 类型时，无上界推导结果才可能包含 dynamic。

```vela
interface Reader<E> { read(): E; }
class IntReader implements Reader<int> { read(): int { return 42; } }
func read<T extends Reader<E>, E>(source: T): E { return source.read(); }
func main(): int { return read(IntReader()); }
```

每个泛型调用使用独立的推导变量域，求解完成后按规范类型实参请求特化。显式和推断得到的同一组类型实参复用同一个具体声明；后端不持有推导变量。延迟检查保留表达式所在源码位置的流分析事实，并在源码位置应用潜在赋值或调用效果；它不改变运行时实参的从左到右、精确一次求值顺序。

## 控制流收窄

空值检查和类型测试在有证明的分支中收窄局部变量。`never` 调用终止当前路径，因此 `if (value == null) fail();` 之后可以把 value 视为非空。条件表达式和短路表达式只合并能够正常完成的路径。

不可变 bool 局部变量保留初始化表达式的条件事实，包括组合条件。bool 函数可以根据每条正常返回路径，分别推导第一个参数在真、假分支的约束。真分支约束不自动取补集作为假分支约束：`value != null && value > 0` 只在为真时证明非空。否定类型测试只收窄到类型系统能够表达的剩余类型。

没有类型标注的局部变量从初始化器推导类型。访问更具体的名义类型的成员需要类型测试或显式转换。重新赋值会使依赖该变量的条件别名失效。lambda 捕获从未重新赋值的普通局部变量或参数时，会继承其收窄事实。响应式绑定在 lambda 体内重新判断。虚调用使用方法声明的契约。赋值、调用和挂起对控制流事实的影响见[可空类型](language_basics.md#可空类型)。

## Map 字面量上下文

`Map<K, V>` 的预期类型分别传入每个键和值，支持别名、可空容器、嵌套空集合、lambda 与泛型函数值。空 `[:]` 依赖 Map 上下文，可像空数组一样等待泛型调用的其它实参提供类型，例如 `apply([:], 42)` 中 `apply<T>(values: Map<string, T>, value: T): T` 的 `T` 为 int。`[]` 始终是数组，`{}` 始终是闭包，不依据 Map 上下文改判。

无上下文的非空字面量独立推导键和值，不自动合并 int/double，不以 dynamic 兜底；null 条目可以推导出 `null` 类型。`const m = [:]` 和 `const m: dynamic = [:]` 都报告 `empty map requires an expected map type`。异构条目需要明确的 dynamic 键值类型。容器实参保持不变性，字面量上下文只对条目提供检查与转换，不转换已有容器。

Lambda 直接返回 Map 时使用 `value => ['answer': value]`；块体使用 `{ return ['answer': 42]; }` 或 `value => { return ['answer': value]; }`。Map 的条目与嵌套表达式使用共同的约束求解和流事实机制，检查顺序不改变运行时的键、值和条目顺序。

## Lambda 参数推导

裸 `{ ... }` 省略整个形参列表。有函数上下文时，最终签名包含该上下文的所有参数，函数体不绑定这些参数；因此调用方仍按完整签名传参，也不会为被忽略的入参产生未使用参数诊断。没有上下文时推导为零参数闭包，不能事后通过赋值改变其参数数量。显式 `() => { ... }` 仍是零参数声明。

```vela
const handler: (int, string) => int = { return 42; };
func apply<T>(callback: (T) => T, value: T): T { return callback(value); }
const result = apply({ return 42; }, 7);
```

省略的入参不为泛型提供类型证据。其它实参、返回值上下文和闭包的显式 `return` 通过同一求解器确定类型，完成后发布完整签名。重载选择使用实际可得的参数与类型证据；没有唯一候选时报告歧义。

块体和尾随闭包实参的语法见[函数、函数值与闭包](core_language.md#函数函数值与闭包)。

当上下文存在预期的函数类型时，Lambda 表达式可按参数位置省略其参数类型标注。该规则统一适用于带类型标注的局部/全局变量、赋值语句、return 语句、类字段与构造函数实参、函数调用实参、回调函数数组、接口方法实现以及完成约束求解的泛型调用。类型别名与可空函数类型同样传递相同的上下文。显式书写参数类型标注依然有效，且必须满足预期的函数签名。

```typescript
func apply(value: int, operation: (int) => int): int {
  return operation(value);
}

func makeAdder(): (int) => (int) => int {
  return left => right => left + right;
}

func main(): void {
  const add: (int, int) => int = (left, right) => left + right;
  print(apply(21, value => value * 2));

  const values = [3, 1, 2];
  values.sort((left, right) => left - right);
  values.forEach(value => { print(value); });
  print(values.reduce((sum, value) => sum + value, 0));
}
```

单个参数可以写成 `value => ...`。多个参数、带类型标注或默认值的参数须放在括号内。没有预期函数类型时，可以写 `const twice = (value: int) => value * 2`，也可以写 `const twice = (value = 1) => value * 2`。单独写 `const twice = value => value * 2` 会因缺少参数类型信息而报错。
检查器不会从函数体内的运算符或后续调用反推参数类型。

## Lambda 返回值推导

显式的返回值类型标注具有最高优先级。未标注时，若外围提供了预期的函数类型，则以此作为目标返回值类型，并对函数体内的每个 return 语句进行校验。该预期类型同时为返回的回调函数及空数组字面量提供推导上下文。

在缺少外围返回值上下文时，类型检查器根据表达式体或代码块内的 return 语句合成返回值类型。相同类型直接合并；`T` 与 `null` 合并为 `T?`，`T` 与 `T?` 同样合并为 `T?`。不同的基本类型（包括 int 与 double）绝不隐式合并。裸 `return;` 与带值的 `return expr;` 不得混用。没有 return 且可以正常结束时推导为 `void`；没有正常完成路径时推导为 `never`。`never` 与另一返回类型合并时保留后者。仅返回 null 的函数推导为 `null`。非 void 的代码块必须在每条分支路径上返回或不正常结束；推导机制不会绕过控制流完整性检查。嵌套 lambda 的返回值各自独立收集，闭包捕获规则保持不变。

异步闭包用返回的普通值或 Future 的完成值推导结果，再生成 `Future<T>` 签名。详见[异步函数与 Future 语义](async_tasks.md#语法与类型)。

## 数组回调上下文

数组高阶方法向同一个类型检查器提供普通函数签名；`sort` 或 `some` 并不享有特殊的专属 lambda 类型推导特权。`map` 提供其输入元素类型，并根据回调函数的实际返回值推导结果数组的元素类型。对于 `reduce`，`initialValue` 提供累加器类型，该类型可与数组元素类型不同。即使回调函数书写在 `initialValue` 之前，直接传递的 lambda 函数体依然在此完整签名下进行类型检查。初始累加值是必填项，省略将导致编译报错。运行时的实参求值顺序依然严格遵循源码书写顺序。

这遵循了 TypeScript 上下文相关的回调类型推导行为。TypeScript 6.0.3 的 `lib.es5.d.ts` 为 `reduce<U>(callbackfn: (previousValue: U, currentValue: T, ...) => U, initialValue: U): U` 声明了独立的累加器类型 `U`。严格模式下，在同一个 `number[]` 上进行数值累加推导出 number/number 参数，而进行字符串累加则推导出 string/number 参数。Vela 采用回调参数在前的传参顺序。数组回调允许省略未使用的末尾参数；编译器会检查其声明的前缀参数，并在调用时精确传入该数量的实参。普通函数调用则保持严格的参数数量契约。更多与 JavaScript 的有意设计差异详见[动态可增长数组](arrays.md)。

## Typed IR 与编辑器契约

语义分析模型持有每个推导完成后的 lambda 签名。Lowering 阶段使用该最终签名来分配参数寄存器、确定返回类型、构建捕获环境以及生成可调用对象布局。源码中可以省略类型标注，但后端绝不会从 AST 标注文本中去二次推导或恢复类型。回归测试验证了等价的显式标注回调与推导回调生成完全一致的指令序列与寄存器分配。

语言服务器（LSP）复用相同的已检查签名，为省略标注的参数提供悬停类型提示（Hover）、成员补全和跳转到定义。未完成的表达式保留已注册签名与已确定的局部类型，诊断不会清空已知的语义事实。代码格式化工具保留省略标注的语法形态，并同时支持带圆括号与单参数无括号形式。

## 实现契约

等价的显式标注与推导回调生成等价的 Typed IR 与参数契约。类型推导严格在编译期静态完成，不引入任何运行时动态类型探测、装箱或回调转换开销。
