# 原生嵌入与运行时诊断

[English](../en/native_embedding.md) | [**简体中文**](native_embedding.md)

需要编译源码的宿主通过 `compiler::jit` 生成原生代码，再在自己的 Isolate 中创建
`runtime::NativeInstance`。AOT 宿主把生成代码链接到同一运行时。
源码构建链接 `//compiler:jit`；独立 AOT 宿主使用发行包的运行时库和生成的公共头文件。
运行时库本身不包含源码编译器。

## 嵌入 SDK

```sh
python -m tools.vl embed debug /path/to/debug-sdk
python -m tools.vl embed release /path/to/release-sdk
```

每条命令将静态归档、头文件、编译器、bindgen 与许可证导出到新目录。
`embedding.json` v5 的产物路径均相对于该目录。搬迁时移动整个 SDK 目录，然后将宿主构建指向新的
manifest 位置。`<vela/runtime.h>` 提供 `Isolate` 和 `NativeInstance`，
`<vela/development.h>` 提供 `DevelopmentSession`。

宿主要求匹配 OS、CPU、C++ ABI、依赖版本与 Debug/Release 变体。AOT 宿主链接
`runtime_libraries`、`runtime_system_libraries` 与 `runtime_frameworks`。
JIT 和源码热重载增加对应的 `development_*` 链接输入，其中包含 LLVM 库。
归档要求见[原生目标文件链接契约](toolchain.md)。
使用 `bin/vela build --emit=obj` 构建嵌入式 AOT 对象，
使用 `python bin/vela-bindgen.py --config FILE` 同时生成 C++ 与 Vela 绑定代码。
macOS 的最低部署版本由 `tools.config.MACOS_DEPLOYMENT_TARGET` 统一提供给库构建与发行探针。
AOT 清单的 `sources` 字段提供完整导入图，供宿主构建系统生成 depfile。

更换 Vela 版本时一起重建库、宿主绑定与 AOT 对象。Windows 需要对齐 SDK 的 CRT 和 STL ABI，
包括 CRT 的静态或动态链接方式。

封闭链接映像按原生签名共享装箱实参转换，脚本函数之间的 typed 调用保持直接 ABI。
受检查的 C++ 宿主绑定也按签名共享解码与结果校验，同时保留各绑定的目标和作用域要求。
Windows 将边界入口与 typed 主体集中分段，避免未调用的包装与活跃代码共享驻留页。
映像通过编译器生成的稀疏导入索引完成绑定，不遍历全部函数描述。

Windows 的托管块页对小 size class 使用 4 KiB，对最大的 4 KiB 槽使用 8 KiB；
POSIX 保留 16 KiB 最小块页。对象不移动，只有整页无活对象时才能释放。
Heap 提交容量包括活槽、页内空隙与可复用页，区别于逻辑分配压力和进程工作集。

UI 宿主在 `jit::CompileOptions`（开发会话中为 `DevelopmentOptions::compilation`）中选择 `Materialization::Eager`、
`NativeCodeTier::Baseline` 与 `NativeOptimization::Baseline`。
候选返回前全部入口已链接，输入与绘制不会触发编译。热更新在后台线程准备候选，
就绪后由 Isolate 线程发布。`Materialization::OnDemand` 则在函数首次调用时编译，可能阻塞调用方。
两种模式均逐函数发射目标文件，临时 LLVM context 和 module 随发射释放。
Baseline 使用局部 SSA 和轻量机器码整理来限制物理栈溢出槽；
`NativeOptimization::None` 同时控制 IR 和机器码优化，`NativeOptimization::Release` 保留 O3 流水线。
这些策略与宿主的 Debug/Release 构建独立。

`jit::CompileFile`、`jit::CompileSource`、`jit::CompileModules` 和
`DevelopmentSession::Prepare` 的可选末尾回调参数接收
`frontend::SourceProgress`。`File` 事件提供文件路径、已完成数和总数；计数只覆盖依赖图
发现后逐文件的用户模块绑定，不包括内置 SDK，也不表示整次 JIT 的耗时百分比。
随后的 `Loading` 事件表示进入整体处理。回调在发起编译的线程同步执行，进程外模式也一样；
路径只在回调期间有效，回调不得重入编译。未注册回调时编译库保持静默。
CLI 的 `run`、`debug` 和 `dev` 首次加载向标准错误流显示 `[12/40 · 30%] src/player.vela`，
后续只显示 loading。终端更新同一行，完成或失败后清除；重定向时输出普通文本行。

需要多个 Isolate 共享程序的宿主可以独立拥有一套 `CreateSources` 源码会话和编译器，
对 `SourceSession::Prepare` 的不可变候选调用 `Compiler::CompileSource(snapshot, options, reuse)`。
快照须来自同一编译器创建的源码会话；版本身份和编译配置须与复用的代码缓存一致。
编译成功后提交源码候选，再把返回的 `shared_ptr<const NativeImage>` 交给各 Isolate 的
`NativeDispatch::Prepare/Publish`。宿主只在所属线程的入口调用之间或安全点发布，不在编译线程操作 Isolate。
image 是完整快照，初次加载可直接接纳当前正版本号，后续接纳须严格向前推进；可跳过未接纳版本，
但自身基线、类型契约、状态迁移与存留特化要求仍逐 Isolate 验证。代码与只读描述共享，
全局变量、常量对象和绑定槽独立。旧版本由仍存活的程序状态、闭包与执行保活。
静态 AOT image 可用引用借用，其字节须覆盖所有实例、闭包和执行的生命周期，不要求动态引用计数包装。

`Compiler::CreateExternal({executable, cache})` 启动 SDK 的 `vela compile-server` 子进程。
通过编译器的公共 `CreateFiles` API 创建文件会话，再把编译器传给四参数的 `DevelopmentSession::Create`。
文件监视、不可变文本捕获、解析、类型检查、增量源码会话、Typed IR 和代码生成由子进程拥有；
宿主只接收不可变运行描述表、声明身份和可重定位目标文件，拥有执行、加载、GC、发布与状态保留。
编译进程必须与宿主使用同一 SDK 构建、目标和 runtime ABI。
最后一个源码或代码 owner 释放后关闭管道并等待子进程退出。
`DevelopmentFiles::StartWatching(changed)` 可在系统文件事件到达时通知宿主。
回调只唤醒执行域，文件捕获与候选准备由宿主的编译线程完成。
编译通道同时传递顺序请求响应和文件变更通知；注销文件会话会等待当前通知回调结束。
源码响应只传递变更文本与删除项，宿主与前一快照共享未变的不可变文本。
文件监视由 Vela 自有 `base` 模块负责，GN 按平台选择 Windows IOCP、Linux inotify 或 macOS FSEvents。
原生事件区分内容变化和路径身份变化，改名的两个端点作为变化路径交付。
空闲读取阻塞等待原生事件，退出显式唤醒或排空在途回调；注册失败返回调用方。
事件丢失或队列溢出要求重新订阅并完整捕获输入，Linux 递归目录拓扑变化沿用同一重建契约。
不提供目录扫描回退，不依赖第三方文件监视库。
源码快照与延迟编译共享不可变 Typed IR，不为代码生成单独保留旧前端快照。

此模式链接 manifest 的 `development_client_libraries`、
`development_client_system_libraries` 和 `development_client_frameworks`，
包含对象加载器，排除 LLVM 机器码后端与优化 pass。原 `development_*` 输入保留进程内编译，
封闭 AOT 仍只链接 `runtime_*`。

外部模式支持立即加载与按需物化的 Baseline 运行契约，并支持 O3 机器码生成。
立即加载在全部入口就绪后释放服务端的代码生成计划。
按函数目标文件缓存查询发生在 LLVM lowering 之前，身份覆盖编译器构建、LLVM、runtime ABI、
CPU 特性、编译策略、函数内容、直接依赖内容及程序的代码生成环境。
命中后仍需在当前进程重定位，不保存 Isolate 地址或应用运行状态。
外部源码快照只暴露元数据和声明身份，`snapshot.program` 为空；本地快照继续拥有 Typed IR。

构建系统可运行 `vela jit-cache FILE --config=FILE --code-cache=DIR`，在宿主启动前准备全部
Baseline 开发代码。命令返回带有 `sources` 和 `functions` 的 JSON，供构建图跟踪依赖。
它不链接或执行脚本，也不生成封闭 AOT image。宿主需使用相同的 SDK、源码配置、缓存目录与
Baseline 编译策略。清空缓存或更换编译器后需要重新准备，首次代码生成成本仍然存在。

Windows SDK 从锁定的 LLVM Support 归档生成 `vela_llvm_support.lib`，
排除会全局覆写 CRT 分配函数的 `rpmalloc` 对象；其余成员和原始工具链归档保持不变。
编译器、对象加载器、runtime 与宿主共用同一 CRT 分配契约，
链接 LLVM 不会替换宿主分配器，也不把编译器的分配缓存留在宿主中。

## 编译与执行

下面的示例通过带类型的宿主绑定返回 `42`：

```cpp
#include <cstdint>
#include <expected>
#include <string>

#include "compiler/frontend/diagnostic.h"
#include "compiler/jit/compiler.h"
#include "compiler/jit/source_compiler.h"
#include "runtime/isolate/isolate.h"
#include "runtime/native/native_execution.h"
#include "runtime/native/native_function.h"
#include "runtime/native/native_instance.h"

std::int64_t Add(std::int64_t left, std::int64_t right) noexcept {
  return left + right;
}

std::expected<std::int64_t, std::string> Run() {
  vela::runtime::Isolate isolate;
  if (!isolate.RegisterNative(vela::runtime::NativeFunction::Bind<Add>("add"))) {
    return std::unexpected("cannot register add");
  }
  auto compiler = vela::compiler::jit::Compiler::Create();
  if (!compiler) {
    return std::unexpected(vela::frontend::DiagnosticsText(compiler.error()));
  }
  const auto compiled = vela::compiler::jit::CompileSource(**compiler, R"(
external func add(left: int, right: int): int;
func main(): int { return add(40, 2); }
)");
  if (!compiled.Succeeded()) {
    return std::unexpected(vela::frontend::DiagnosticsText(compiled.diagnostics));
  }
  const auto instance =
      vela::runtime::NativeInstance::Instantiate(isolate, compiled.code.image);
  if (!instance) {
    return std::unexpected(instance.error().message);
  }
  const auto entry = (*instance)->FindFunction("main");
  if (!entry) {
    return std::unexpected("main is missing");
  }
  const auto result = vela::runtime::ExecuteNativeFunction(**instance, *entry);
  if (!result.Succeeded()) {
    return std::unexpected(result.message);
  }
  return result.value.AsInteger();
}
```

映像不依赖 AST 或编译器继续存活。其共享所有者保活已链接代码与元数据，
原生实例及保留的原生程序状态继续持有该所有者。不同实例拥有独立全局状态。
保留状态的更新使用 `DevelopmentSession` 和 `DevelopmentRepl`，
不直接替换封闭实例中的代码。详见[热重载](hot_reload.md)。

## 回收调度

`Isolate` 默认使用 `GcScheduling::kAutomatic`，在分配过程中增量推进 GC。
需要优先完成交互帧的宿主可显式选择 `GcScheduling::kHostDriven`：

```cpp
vela::runtime::Isolate isolate(vela::runtime::kDefaultGcThreshold,
                               vela::runtime::GcScheduling::kHostDriven);
// 在所属线程的空闲任务中推进；存在未完成周期时继续安排任务。
isolate.heap().Step(work_budget);
```

宿主驱动模式保留原有阈值、回收器、写屏障和分配限额。达到阈值仍自动开始回收，
分配不再消耗自动清扫预算；宿主负责及时调用 `Step`，通过 `IsCollecting()` 决定是否继续安排任务。
预算按现有标记与清扫工作项计数，不是微秒上限；根扫描、引用发布屏障和周期收尾仍可能同步执行。
宿主不推进时内存可以增长，达到既有限额后分配明确失败，不自动切换回同步完整回收。
`DevelopmentOptions.gc_scheduling` 将同一选择用于初始 Isolate 与完整 Reload 的替换 Isolate。

## 带类型的宿主绑定

在创建实例前注册绑定。`NativeFunction::Bind<Function>` 从 `noexcept` C++ 函数推导签名。
需要 Isolate、分配或异步操作的函数可将 `NativeContext&` 放在第一个参数；
该参数不出现在脚本签名中。

公共值 API 由 `<vela/host.h>` 提供。标量使用 `std::int64_t`、`double`、`bool`；
脚本引用使用 `Local<String>`、`Local<Array<T>>`、`Local<Function<R(Args...)>>`、
`Local<Future<T>>` 等类型化句柄。泛型实参使用逻辑类型，例如 `Array<String>`。
可空值使用对应边界值的 `std::optional`。字符串还支持 `std::string_view` 参数和
`std::string` 结果，分别显式借用和复制。可失败结果使用 `vela::Result<T>`，即
`std::expected<T, vela::Error>`。Persistent 只用于宿主存储，不能出现在绑定签名中。
只有整条适配路径满足直接调用契约时才使用直接入口；托管或可失败转换经过受查 codec。
不会隐式缩窄 int/float；宿主算术和资源失败由宿主负责。

external 声明没有函数体或泛型参数。显式符号可以指定注册表名称，例如
`external func label(): string? = "app.label";`。
实例化将声明与接收方 Isolate 的不可变绑定比对；缺失绑定、签名不匹配及重复注册均报错。
纯源码检查不要求注册，也不执行宿主函数。

生成的调用在宿主执行期间维持逻辑栈帧和精确 GC 根。借用字符串只在调用期间有效，
持久引用必须另行保根。返回字符串和错误消息检查 UTF-8。
Future 返回值在尚未完成时也持续保留声明的载荷检查。
重入脚本使用独立原生执行状态，保留外层调用的根。

分配消除可能移除不可观察的对象存储。堆上限作用于实际存储请求，因此不能用源码构造次数
推算堆分配次数。跨越宿主 ABI 的对象拥有堆身份，并遵循普通托管值的保根规则。

## 值、Future 与关闭

`HandleScope scope(isolate)` 拥有局部根，`Local<T>` 的所有副本在所属作用域退出时失效。
创建、读取和调用显式接收目标作用域，托管返回值在返回前已经保根。宿主导入内通过
`context.handles()` 取得本次调用的作用域。`local.Persist()` 返回
`Result<Persistent<T>>`，用于跨调用保存；副本共享一个根，最后一个所有者释放它。
作用域首次本地化 Persistent 或错误载荷时共享其不可变根槽的所有权，无需再分配值槽；
标量回调同时借用根持有的调用描述，可变捕获仍读取调用时的当前值。后续值使用分段句柄存储。
两种局部句柄都能在源 Persistent 重置后继续使用，并在目标作用域退出时失效。
`persistent.ToLocal(scope)` 在目标作用域建立独立的保活寿命，随后可以重置 Persistent。
Isolate 必须晚于所属作用域、持久句柄、错误载荷、实例和执行资源销毁。

新局部值使用 Isolate 分段句柄存储中的稳定槽位；作用域支持向外层转存 Local 和独立销毁。
`ReloadBlockers()` 将持有句柄段的作用域报告为一个共享的 `RootRange` 资源，`references`
等于持有段的作用域数。仅借用不可变根槽时，该根仍报告为 `Persistent` 资源。
空 C++ 作用域不登记根；C 接口创建的作用域另以 `NativeHandle` 登记其堆分配寿命，
即使为空也会阻止关闭。存储扩容遵循堆预算，失败时返回 `OutOfMemory`。

宿主调用公开脚本入口使用 `Entry<Signature>::Bind(instance, name)`，随后
`entry.Call(scope, args...)` 返回 `Result`。开发会话中的命名入口每次调用当前版本；
`entry.Capture()` 捕获具体版本。脚本交付的 `Local<Function<Signature>>` 使用
`callback.Call(scope, args...)`，保留闭包、接收者和代码版本。脚本异常通过 `Error`
保留原始载荷、诊断及栈帧，宿主原样传播时不丢失异常身份。

低层 `ExecutionResult::value` 仍借用堆，包括错误载荷。内部调用者在下一次分配或 GC 前
使用可失败的 `runtime::HostRoot::Create(isolate, value)` 保根；公共宿主优先使用上述
类型化入口，以完成成功值与异常载荷的统一交接。

公共 `Local<Future<T>>` 提供 `Read(scope)` 和 `Wait(scope, WaitMode::WaitForHost)`。
`CreateCompletion<T>(scope)` 返回 Future 与可跨线程保存的完成端点；普通 Local 和
Persistent 只能在 Isolate 所属线程操作。端点关闭后报告 Closed，不再保活 Isolate。
命令行应用通过 `ProcessEntry` 等待并显示根结果，完成后关闭本次运行的后台任务。
根 Future 未完成时持续等待完成或显式停止，即使没有生产者也不自动退出。
嵌入式普通调用返回类型化值，不自动打印、不退出宿主进程，也不清理其它任务。
宿主自行管理事件循环并选择是否等待返回的 Future。详见[程序入口与生命周期](program_lifecycle.md)。

宿主可以在 Isolate 所属线程调用 `isolate.scheduler().SetWakeupCallback(callback)`，将 Vela
接入已有的事件循环。微任务、跨线程完成、响应式波次入队和定时器变更会发出通知。安装回调时
也会通知已排队的工作。回调是 `noexcept`，在发布工作的线程同步调用，多个线程可以并发调用
同一个回调。回调只需向宿主事件循环投递唤醒事件。Isolate 所属线程在排空微任务期间合并自身
的通知，排空结束时若仍有微任务工作待处理，或定时器发生了变更，则发出通知。宿主也可以合并
唤醒事件。

处理唤醒事件时，先清除宿主的唤醒合并标记，再在 Isolate 所属线程重复调用
`PumpOne(FuturePumpMode::ReadyWork)`，直到返回
`FuturePumpStep::Idle`。然后用 `NextTimerDeadline()` 更新宿主的一次性定时器，到期后重新
推进调度器。截止时间使用 `std::chrono::steady_clock`，返回空值时取消宿主定时器。
调用 `SetWakeupCallback({})` 可以清除回调。清除、替换或关闭调度器时会等待所有在途回调返回，
因此回调不得重入 Vela 或等待 Isolate 所属线程。
完整 Reload 替换 Isolate 后，宿主在新 Isolate 上重新注册回调。

脚本可调用值保留其原生程序状态。调用必须属于相同 Isolate，并具有兼容代码身份或相同
可重载分派域。对可调用值保根即可使其所需代码保持可达。
除明确提供跨线程完成或安全点端点的 API 外，宿主操作必须在 Isolate 所属线程执行。

替换 Isolate 前先释放外部借用。`ReloadBlockers()` 返回根区间、保根值、原生实例、
句柄、入口、候选发布、Future、活动执行及正在进行的宿主访问。
存在阻塞资源时，`TryStop()` 保留当前运行；成功时关闭完成端点、丢弃排队工作并回收不可达状态，
Isolate 仍由所有者销毁。`FreezeBindings()` 禁止后续注册，并为新 Isolate 提供不可变绑定快照。
运行时内部根不免除宿主的保根责任。

脚本公共类型和成员包装可通过
`vela host-header api.vela --namespace=app -o api.h` 生成；生成不执行模块初始化。
包含名义类型的 `Type<T>` 显式绑定实例或开发会话，内建类型可以绑定 Isolate。
AOT 生成头文件提供相同的逻辑类型与作用域参数，C 局部引用和持久句柄分别释放。
完整类型映射、成员操作与生命周期约定见 [C++ 互操作](cpp_interop.md)。

## 诊断

原生栈帧使用实际执行版本的源码位置。调用方指向调用指令，异步错误保留抛出与 await 边界。
错误结果拥有解析后的函数名、路径和文本，可以晚于代码退休继续存活；
成功执行不捕获调用轨迹。

编译与运行时诊断使用 `path:line:column: error: message`，运行时错误追加
`at function (path:line:column)`。缺少源码元数据时报告指令位置。
该边界不使用 C++ 异常或非局部跳转，而是显式返回失败并保持宿主 RAII。
另见[调试器](debugger.md)与[执行契约](native_execution.md)。
