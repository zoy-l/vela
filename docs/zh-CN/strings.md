# Vela 字符串系统

[English](../en/strings.md) | [**简体中文**](strings.md)

## 编码与类型

`string` 是不可变且合法的 UTF-8 字节序列。源文件、运行时存储及控制台输出统一采用 UTF-8 编码。字符串中允许包含内嵌的 NUL 字节（`\0`），且不会因此截断字符串。`length`、索引、`slice` 边界和检索结果以 Unicode 标量值（码点，code point）为单位进行计算，而非字节数或字素簇。语言中不设立独立的 `char` 类型。

对于字符串 `"A中😀e\u0301"`，其 `length` 为 5，而 `byteLength` 为 11。末尾的 `e` 与组合重音符号各自作为独立码点计数。Vela 不进行 Unicode 规范化归一化处理；相等性比较精确比对编码后的实际字节序列。

`length` 缓存码点数，复杂度为 O(1)。ASCII 字符串按码点索引也是 O(1)。非 ASCII 字符串缓存最近访问的位置，连续正序或倒序索引的单次开销均摊为 O(1)，因此 `for (let i = 0; i < text.length; i++) { text[i]; }` 的总时间为 O(n)。任意跳读的最坏开销仍为 O(n)。需要反复随机访问时，可调用 `codePoints()` 在线性时间内生成原生 `int[]`，随后以 O(1) 访问数组。字素簇 API（`graphemes()`、`graphemeLength`、`graphemeSlice(start, end)`）遵循扩展字素簇规范；详见 [P1 Unicode 契约](core_language.md#unicode-code-points-and-graphemes)。

## 字面量、转义与插值

`'`、`"`、`'''` 和 `"""` 定界的字面量均生成 `string`，支持 `${...}` 插值和转义。跨行文本使用成对的三引号。

```vela
const name = 'Vela';
const message = '''
  Hello, ${name}!
  Ready.
''';
// message 等于 '\n  Hello, Vela!\n  Ready.\n'。
```

三引号保留正文的缩进、空白行及紧邻定界符的首尾换行。源码中的 LF 和 CRLF 都生成 `\n`，独立的回车字符原样保留。正文可以直接包含与定界符相同的单个或连续两个引号。若引号序列会闭合字面量，可以转义其中一个。

四种写法均支持 `\"`、`\'`、`\\`、`\n`、`\r`、`\t`、`\b`、`\f`、`\v`、`\0` 和 `\$`。`\xHH` 将标量 U+00HH 编码为合法的 UTF-8 字节。Unicode 转义支持 `\uXXXX` 或带花括号的一到六位十六进制数 `\u{H...}`。固定宽度的 UTF-16 高半区代用项转义后必须紧跟固定宽度的低半区代用项转义，二者共同编码为一个 Unicode 标量值。孤立的代用项、花括号中的代用项数值、超出 U+10FFFF 的值、缺失十六进制位、未知转义符、非法源文件 UTF-8 字节及未闭合的字符串或插值均会产生编译报错。普通单引号与双引号字面量的正文遇到未转义的源码换行也会报错。

```typescript
const name = 'Vela';
const greeting = 'Hello, ${name}! Count: ${42}';
const literal = '\${this is literal text}';
const emoji = '\u{1F600}';
```

`${expression}` 允许插值 `string`、`int`、`double`、`bool`、`null` 以及这些基本类型的可空变体。Null 会被格式化为 `"null"`。支持嵌套字符串与多层插值。每个插值表达式按源码书写顺序精确求值一次，且其计算结果在下一个表达式求值前完成保存。当加号 `+` 的至少一个操作数是字符串类型（包括可空字符串）时，采用完全相同的自动格式化规则。例如，`'count=' + 42` 生成 `'count=42'`。`+` 保持左结合性：`1 + 2 + '3'` 计算为 `'33'`；`'1' + 2 + 3` 计算为 `'123'`。对象和数组必须显式转换或提供表示；系统不提供自动的对象占位符或用户方法调用。赋值、函数调用实参、数值算术运算、相等性比较及条件分支严格保留原有的静态类型约束。解码为 `$` 的 Unicode 转义符不会触发字符串插值。模块导入路径支持解析转义符，但禁止使用插值和 NUL 字节。文件类型检查与编译流程共享同一个依赖加载器，确保带转义的路径和 Unicode 文件名解析结果完全一致。导入模块在依赖拓扑中仅解析一次，重复引入的文件只加载一份，并严格遵循模块导出规则。

`int.toString()`、`double.toString()` 和 `bool.toString()` 显式分配字符串。整数输出为十进制；布尔值输出为 `'true'` 或 `'false'`。双精度浮点数使用与控制台输出完全一致的最短往返 `std::to_chars` 格式化器，准确表达带符号零、正负无穷大与各类 NaN。格式化完全独立于宿主流语言环境（locale）及数字格式化标志。

## API 方法规范

| 表达式 | 返回类型 | 规范契约 |
| --- | --- | --- |
| `text.length` | `int` | 缓存的 Unicode 码点数量，时间复杂度 O(1) |
| `text.byteLength` | `int` | 编码字节数量，时间复杂度 O(1) |
| `text[index]` | `string` | 单个码点；ASCII 为 O(1)，连续正序或倒序访问均摊 O(1)，任意跳读最坏 O(n)；分配 1–4 字节内容的子字符串 |
| `text.slice(start: int, end: int)` | `string` | 左闭右开码点范围切片；使用位置缓存定位边界并复制结果 |
| `text.indexOf(text: string)` | `int` | 首次匹配的码点偏移位置，未找到返回 -1；空模式在位置 0 处命中 |
| `text.includes(text: string)` | `bool` | 是否包含子串；任何文本均包含空模式 |
| `text.startsWith(prefix: string)` | `bool` | 是否以指定前缀开头，空前缀始终返回 true |
| `text.endsWith(suffix: string)` | `bool` | 是否以指定后缀结尾，空后缀始终返回 true |
| `left + right` | `string` | 至少一个操作数为字符串；将基本类型/null 操作数一次性格式化并拼接为最终字符串 |
| `parts.join(separator?: string)` | `string` | 分隔符默认为逗号；null 元素贡献空文本；支持基本类型数组（含可空元素）；空数组生成空字符串 |
| `String()` | `String` | 创建一个由 GC 管理的空可变字符串构建器（builder） |
| `builder.append(text: string)` | `void` | 将文本追加复制到其内部缓冲区中，采用几何扩容策略 |
| `builder.toString()` | `string` | 创建一个独立的不可变字符串快照 |

大写的 `String` 是用于构建的可变类型；全小写的 `string` 是不可变的 UTF-8 基本值类型。调用 `toString()` 可创建不可变的快照。

上述方法中的参数均为必填项。传参支持位置实参或命名实参，且即使命名实参颠倒了参数顺序，表达式也始终严格按源码书写顺序求值。索引必须满足 `0 <= index < length`；切片范围必须满足 `0 <= start <= end <= length`。超出范围将返回运行时可恢复的 `IndexOutOfBounds` 状态。语言不支持负数索引、自动截断纠正或隐式数值转换。字符串的索引访问结果和 `length` 属性不可被赋值修改。`String` 是保留的内置类名。语言不设立全局的 `join` 函数；用户代码可以自由声明同名符号。数组操作数在分隔符之前完成求值，各自仅求值一次。数组元素类型必须同构：`[1, 2].join(',')` 合法；`[name, 42, true]` 非法。混合类型建议直接使用插值 `'${name} / ${42} / ${true}'`，无需创建临时数组。

`indexOf` 和 `includes` 对多字节模式采用 KMP 算法，保证在重复前缀输入下仍具有线性 O(n) 搜索时间。短模式跳转表使用栈内存；超过 64 字节的模式将分配临时原生前缀跳转表并在分配失败时显式报错。前缀与后缀检查直接比对字节序列；UTF-8 的自同步特性确保这些字节比对严格落在合法的 Unicode 码点边界上。

## UTF-8 字节范围接口

以下都是内置 `string` 的实例方法；现有索引、`slice` 和搜索结果仍以码点为单位。

```vela
const value: string = 'A中😀';
const offset: int? = value.byteOffsetAt(2); // 4
const part: string = value.sliceBytes(1, 8); // 中😀
const changed: string = value.replaceBytes(1, 4, '好'); // A好😀
```

| 方法 | 返回类型 | 契约 |
| --- | --- | --- |
| `isCodePointBoundary(byteOffset: int)` | `bool` | O(1) 判断字节偏移是否为码点边界；0 和 byteLength 有效，负数、越界和续字节位置返回 false |
| `sliceBytes(start: int, end: int)` | `string` | 复制半开字节范围 `[start, end)` |
| `replaceBytes(start: int, end: int, inserted: string)` | `string` | 一次分配构造前缀、插入内容和后缀，不分配中间字符串 |
| `byteOffsetAt(codePointIndex: int)` | `int?` | 码点下标转字节偏移；length 映射到 byteLength，负数或超出 length 返回 null，不分配字符串 |
| `trim()` | `string` | 去除两端 Unicode White_Space，保留内部空白、NUL、BOM 和零宽空格 |

`sliceBytes` 和 `replaceBytes` 要求 `0 <= start <= end <= byteLength` 且两端均为码点边界；
非法范围抛出 `IndexOutOfBounds`，不截断或修复。空范围允许切片或插入；码点边界不要求是字素簇边界。
输入和结果始终为合法 UTF-8，保留末尾与内嵌 NUL。
`byteOffsetAt` 复用字符串现有的位置缓存，连续正序或倒序访问均摊 O(1)，任意跳读最坏 O(n)。
`trim` 采用 Unicode White_Space 属性，包含 U+0085，不把 U+FEFF 或 U+200B 当作空白；
全部为空白时返回空字符串，内容不变时可复用原字符串。五个方法均支持命名实参、绑定方法值和普通空安全调用。

公共宿主 API 位于 `<vela/strings.h>`：`StringIsCodePointBoundary`、`StringSliceBytes`、
`StringReplaceBytes`、`StringByteOffsetAt`、`StringTrim`，复用相同 builtin 与错误契约。
输入借用及结果保根沿用 HandleScope 规则，别名输入也在结果分配期间保持有效。

## 编译、内存分配与垃圾回收

所有字符串创建路径都会初始化码点数。拼接、插值和 join 在已有计数时直接复用；原始 UTF-8 输入在创建时计数。码点数利用对象头中既有的对齐空间，位置缓存复用字符串闲置的元数据槽，两者均不增加对象头大小。字符串字节不可变，但运行时可在 Isolate 所属线程更新整数位置缓存。JIT 和 AOT 必须遵守这一契约，不能把整个对象视为只读存储。缓存不含托管引用，不需要 GC 写屏障。

词法分析器输出解码后的字面量分段与表达式标记，语法分析器构建插值 AST 节点。
类型检查器验证表达式与 builtin 绑定，Typed IR 保留插值操作和已选定的 builtin ID，
原生 lowering 将其接到共享运行时。调用返回明确区分的类型、越界或分配错误。

插值运算将各个片段保存在连续且被保根的栈帧槽位中。它剔除空的字面量片段，预先计算最终所需的总字节数，单次完成最终字符串的堆分配，并将各个分段直接复制入内。基本类型的格式化使用原生临时暂存区，绝不分配任何中间垃圾回收字符串。`parts.join(separator)` 借用数组原生存储并走相同的分配路径，分隔符所需空间预先计入溢出检查。两种运算均不构造任何中间拼接字符串。插值表达式内部自身执行的内存分配（例如显式的 `toString()` 调用）与最终字符串的合并分配彼此独立。

构建器（builder）是非移动式垃圾收集器中的叶子对象。其底层的原生缓冲区采用几何扩容策略，因此连续的追加操作整体具有 O(total bytes) 的拷贝复杂度。缓冲区容量同时计入 `allocated_bytes` 与 `committed_bytes`，直接影响 GC 触发阈值，并在构建器被清除（sweep）或其所属 Isolate 销毁时得到释放。生成快照会拷贝其字节数据；快照生成后与后续的追加操作均不会阻止旧缓冲区的回收。位于类字段和强类型/嵌套数组中的构建器复用现有的引用屏障与对象图追踪机制。

由 GC 堆支持的分配输入必须保持保根，直至分配结束。
生成代码通过精确根保留接收者、参数、插值片段、数组元素和分隔符；
成功分配后才发布结果，保持输入别名语义。宿主在下一次分配或回收前保根返回的托管值。
底层字符串与 builder 接口接收合法 UTF-8；不可信原生输入先通过 `InvalidUtf8Offset` 检查。
源码词法分析器负责外部文本验证。

## 大小写转换与正则匹配

`text.toLowerCase(): string` 与 `text.toUpperCase(): string` 实现 Unicode 18.0.0 默认完整大小写转换，包括展开映射及 Final_Sigma，不依赖 locale，也不做规范化。详见[字符串大小写转换](string_case.md)。Dart 风格 RegExp 与 RegExpMatch 提供 PCRE2 Unicode 匹配，位置使用 Vela 码点索引。详见[正则表达式](regexp.md)。

## 示例

运行 `examples/strings.vela` 可查看转义、插值、数值转换、字符串内置操作、`join` 以及已导入模块辅助函数的演示。`examples/string_builder.vela` 演示了循环追加构建与不可变快照生成。
