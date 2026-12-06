# 响应式状态与列表

Vela 使用 `signal` 声明可写的响应式存储，使用 `computed` 声明按需求值的派生值。
读取保留原类型和普通名称、字段语法；`Reactive.update` 提供同步写入及合批边界，
`Reactive.watch` 分开依赖收集与变化后的副作用。
完整声明、初始化、集合日志和失败契约见 [响应式状态与集合增量更新设计](../reactivity.md)。

```vela
class Counter {
  signal value: int = 0;
  computed doubled: int = this.value * 2;
}

func observe(counter: Counter): WatchSubscription {
  return Reactive.watch(
    counter.doubled,
    (current, previous) => print('${previous} -> ${current}')
  );
}

func increment(counter: Counter): void {
  Reactive.update(() => { counter.value++; });
}
```

调用方持有 `observe` 返回的订阅，在所属功能结束时调用 `dispose()`。
注册时同步读取并建立基准；变化回调在外层同步执行片段退出后的调度检查点交付。

## 声明、初始化与值语义

模块顶层、函数局部和脚本 class 实例字段支持 `signal` 和 `computed`。模块级声明可用
`export` 导出，所有导入共享同一绑定。`signal` 在首次访问时初始化，赋值使用
`Reactive.update`。`computed` 是只读绑定，读取时按需计算并缓存结果。
[模块绑定](modules.md)

`computed name = expression;` 可以推导结果类型；块体形式 `computed name: T { ... }`
要求显式结果类型，并使用共享的返回路径检查。每个声明实例拥有独立的存储或计算身份，闭包保留该身份。

声明初值、字段绑定构造参数及确定初始化分析证明的字段首次赋值建立初始值。
已初始化 signal 的后续修改要求活跃 update，构造体和同步辅助方法使用相同边界。
可空字段的隐式 null 也属于初始化。[构造与初始化](core_language.md#按字段生成的类构造模型)

class 的 signal 字段分别追踪，struct 按整个值追踪。
struct 的投影和同步方法通过根位置写回；普通副本及 getter 返回的临时值保持值语义。
引用槽只观察引用替换，对象内独立声明的 signal 字段各自追踪。

变化比较按字符串内容、引用身份及 struct 的值进行；所有 NaN 视为同一变化值，正负零可区分。
比较规则保留存储数据及普通数值相等语义。

## 更新、派生与通知

`Reactive.update` 同步执行，可以嵌套；最外层退出时封口批次。写入即时可读，异常退出保留已经完成的修改。
更新边界之外，以及 computed、watch 读函数或只读绑定提交期间的响应式写入，在修改前报告可捕获错误。

computed 首次读取时求值并缓存，动态分支决定实际依赖。
活跃下游释放后立即级联退订；休眠计算在再次读取时校验实际源版本，输入未变时复用结果。
失败缓存、循环诊断和成功结果版本独立维护，批内显式读取不消费其他下游的进度。

每个通知波次先完成候选读取，再提交只读宿主绑定和列表模型，最后执行用户副作用。
watch 的变化回调接收新值和上次基准值；成功值相等时跳过回调。
回调中的读取不扩展其依赖，回调产生的新 update 进入下一波。
失败交给调度拥有者，独立订阅继续交付；`dispose()` 取消尚未执行的通知。

## 只读响应式输入

`Reactive.read<T>` 是独立的只读句柄。形参、字段、返回类型或显式声明要求句柄时，已有句柄按原身份传递，
载荷允许协变。例如 `Reactive.read<Theme>` 可以传给 `Reactive.read<Theme?>`。普通载荷表达式进入
句柄位置时延迟到读取时求值。

```vela
class Text {
  value: Reactive.read<string>;
  render(): string { return this.value; }
}

class Button {
  label: Reactive.read<string>;
  render(): Text { return Text(value: this.label); }
}

func makeText(counter: Counter): Text {
  return Button(label: 'Clicks: ${counter.value}').render();
}
```

创建 `Button` 时保留表达式及其捕获，传给 `Text` 时保留同一个句柄。`Text.render()` 的返回类型为
`string`，因此该处读取 `counter.value`。成员访问、运算、插值和普通值形参同样在实际消费处读取。
若在 computed、watch 或宿主绑定的收集作用域内读取，访问的响应式源成为当前消费者的依赖。
`Reactive.watch` 的首参接收句柄，变化通知仍使用普通函数。

`const input = getInput()` 按调用的返回类型推导。若返回句柄，调用立即执行一次，绑定保存该句柄。
用 `const snapshot: string = input` 可以在此处读取并保存值，后续沿用普通值或引用语义。

`Reactive.read<T?>` 的空值比较读取载荷，可空收窄应作用于保存该结果的快照局部变量。
`Reactive.read<T>?` 的空值比较检查句柄是否存在。直接调用句柄属于类型错误。读取函数载荷时先用
`const callback: () => void = input` 取出回调，再用 `callback()` 执行。

可共享的编译期常量使用程序实例的常量 reader。重复经过同一个调用点只加载已安装的句柄。

## 独立的 Reactive.list

`Reactive.list<T>` 独立观察集合内容，引用赋值共享列表身份；signal 列表槽另外观察引用替换。
无容器类型上下文的 signal 列表字面量默认构造 Reactive.list，显式预期类型优先。
普通字面量默认构造 T[]，已有数组值沿用原类型。

```vela
func makeItems(): Reactive.list<int> {
  const items: Reactive.list<int> = [1, 2];
  Reactive.update(() => {
    items.push(3);
    items[0] = 10;
    items.splice(1, 1, [20, 30]);
  });
  return items;
}
```

const 绑定限制引用重赋，列表内容仍通过 update 修改。
列表提供索引、迭代、增删、批量覆盖、排序及显式复制；完整 API 见设计第 5 节。
`filter`、`map`、`slice` 和 `toArray` 返回普通数组；`clone` 创建独立列表。
复制保留元素原有的值或引用语义，`replaceAll` 保持目标列表身份。

列表的内容版本服务派生值和观察者，结构版本服务迭代安全。
有增量消费者时，修改还生成具有历史载荷的不可变 Splice 或 ReplaceAll 批次；连续追加合并记录。
复合操作在目标写入前准备 Snapshot，正常和异常封口均不额外分配。
未观察列表维护版本而不累计历史载荷。[普通数组契约](arrays.md)

### 订阅列表操作

`Reactive.watch(rows, batch => …)` 订阅列表操作。读句柄类型为 `Reactive.read<Reactive.list<T>>`，
回调接收 `ListBatch<T>`，元素类型由输入推导。已有读句柄可以直接传入。
`Reactive.watch(rows, (current, previous) => …)` 观察同一个输入的引用换绑。零参数回调报签名不匹配。

```vela
signal rows = [1, 2];
const subscription = Reactive.watch(rows, batch => {
  for (let index = 0; index < batch.operationCount; index++) {
    const operation = batch.operation(index);
    print('${operation.kind} at ${operation.index}, removed ${operation.removed}');
    for (let item = 0; item < operation.length; item++) {
      print(operation.get(item));
    }
  }
});
```

注册时同步读取，初次挂载在调度检查点交付 `isInitial` 为 true 的完整序列。
初始批次含一条 `ListOperationKind.replaceAll` 操作。后续每个封口批次按顺序交付，
`ListOperationKind.splice` 操作从 `index` 删除 `removed` 项，再插入 `get(0)` 到 `get(length - 1)` 的值。
`replaceAll` 操作的载荷给出完整新序列。

批次提供 `batch`、`startVersion`、`endVersion`、`startLength`、`endLength` 和 `operationCount`，
通过 `operation(index)` 取得只读操作。脚本可以保存批次和操作，历史载荷在后续修改和 GC 后仍有效。
struct 元素按值返回，引用元素保留引用语义。

列表引用换绑时，以新列表的初始全量批次建立基准。回调中的 update 在下一波交付。
`dispose()` 和所属作用域关闭取消尚未开始的回调，回调抛错交给调度拥有者，已执行批次消费一次。
[列表订阅契约](../reactivity.md#74-列表批次)

## 宿主与生命周期

### 脚本作用域

`Reactive.scope(fn)` 同步执行初始化并返回 `Reactive.scope<T>`。句柄的 `.value` 是初始化结果，
`.dispose()` 结束该作用域。当前作用域内创建的子作用域、`Reactive.watch` 及宿主读取和列表绑定
由当前作用域拥有。订阅的副作用回调也在其所属作用域内执行，可以为后来挂载的分支创建子作用域。

```vela
func main(): void {
  const view: Reactive.scope<int> = Reactive.scope(() => {
    Reactive.onDispose(() => print('unmount'));
    return 42;
  });
  print('${view.value}');
  view.onDispose(() => print('dispose'));
  view.dispose();
}
```

用 `Reactive.onDispose` 向当前作用域登记清理，或用 `scope.onDispose` 指定所有者，例如登记外部事件监听的注销动作。
脚本通过 `dispose()` 显式结束根作用域。清理顺序、错误传播和调度边界见设计文档。
[脚本作用域契约](../reactivity.md#81-脚本作用域)

`Reactive.untrack(fn)` 同步执行 `fn` 并返回原结果，期间暂停外层依赖收集。
[收集作用域契约](../reactivity.md#31-收集作用域)

### C++ 宿主

公共 C++ 入口由 [vela/reactivity.h](../../include/vela/reactivity.h) 导出：

- `ReactiveUpdateScope` 建立与脚本相同的同步更新作用域。
- `Local<ReactiveRead<T>>` 承载脚本的读取句柄。 `ReactiveReadBinding<T>` 分开只读模型提交、effect 和 cleanup，支持显式 Rebind。
- `ReactiveListBinding<T>` 处理列表内容、引用换绑和可空输入，成功提交后才确认消费进度。
- `ReactiveListSubscription<T>` 提供初始快照、逐批只读交付和显式 Acknowledge。
- 列表句柄提供受查修改与 int/double 作用域只读借用；借用期间拒绝任何别名修改或扩容。

宿主在 Isolate 所属线程使用这些能力，按挂载寿命 dispose，并在销毁 Isolate 前释放句柄、借用和更新作用域。
批次载荷视图只借用到确认或注销；持有期间的输入、代码版本和历史引用由 GC 根保活。
宿主 commit 返回的脚本错误保留原始载荷和诊断，随后在副作用阶段交给调度拥有者。
节点、业务 key、布局、绘制和视口管理由宿主实现。
[句柄、根与借用](cpp_interop.md) · [GC](garbage_collection.md)

## 执行、热重载与性能

JIT 基线、优化 JIT、AOT、动态/反射及宿主入口共享响应式资格、受控写入与集合名义类型。
热重载保留兼容的实例、槽、列表及消费游标，并等待活跃批次退出。
旧闭包、computed 表达式和 watch 回调保留捕获版本；宿主通过显式 Rebind 采用新入口并重新收集依赖。
响应式资格、载荷或已发布 struct 布局的不兼容修改要求 Reload。[热重载](hot_reload.md)

增量日志省去发现已知差异的全量 Diff，实际数据移动、载荷保留、计算、消费者处理及 UI 成本分别核算。
头部 splice 仍可随列表长度增长，默认排序保留数组的字符串比较规则，struct 复制成本随值大小增长。
Release 基准分别覆盖普通字段/数组、响应式写入、扇出、休眠链、日志生产、回放、初始挂载与宿主模型提交。
具体完成条件和测量边界见设计第 10、11 节。
