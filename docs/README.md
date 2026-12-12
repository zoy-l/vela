# Vela Technical Documentation / Vela 技术文档

English and Simplified Chinese editions are listed side by side below. Implementation scope and remaining acceptance work are recorded in each topic document and the roadmap. Only entries marked as pending implementation describe features that are not yet available.

下表列出各主题的中英文文档。实现范围与剩余验收工作以各主题正文和路线图为准；仅标为待实现的条目描述尚不可用的功能。

## Document Index / 文档概览

| Topic / 主题 | English | 简体中文 |
| --- | --- | --- |
| **Language Architecture** / 语言架构 | [architecture.md](en/architecture.md) | [architecture.md](zh-CN/architecture.md) |
| **Basic Language Contracts** / 基础契约 | [language_basics.md](en/language_basics.md) | [language_basics.md](zh-CN/language_basics.md) |
| **Core Language Specification** / 核心语言规范 | [core_language.md](en/core_language.md) | [core_language.md](zh-CN/core_language.md) |
| **Type Inference** / 类型推导 | [type_inference.md](en/type_inference.md) | [type_inference.md](zh-CN/type_inference.md) |
| **Generic System** / 泛型系统 | [generics.md](en/generics.md) | [generics.md](zh-CN/generics.md) |
| **Runtime Reflection** / 运行时反射 | [reflection.md](en/reflection.md) | [reflection.md](zh-CN/reflection.md) |
| **Fine-grained Reactivity** / 细粒度响应式（待实现） | — | [reactivity.md](zh-CN/reactivity.md) |
| **Map Literals** / Map 字面量 | — | [destructuring_spread.md](zh-CN/destructuring_spread.md) |
| **Modules & Namespaces** / 模块系统 | [modules.md](en/modules.md) | [modules.md](zh-CN/modules.md) |
| **Strings** / 字符串系统 | [strings.md](en/strings.md) | [strings.md](zh-CN/strings.md) |
| **Numeric Parsing** / 字符串数值解析 | [numeric_parse.md](en/numeric_parse.md) | [numeric_parse.md](zh-CN/numeric_parse.md) |
| **String Case Conversion** / 字符串大小写转换 | [string_case.md](en/string_case.md) | [string_case.md](zh-CN/string_case.md) |
| **Regular Expressions** / 正则表达式 | [regexp.md](en/regexp.md) | [regexp.md](zh-CN/regexp.md) |
| **Typed Arrays** / 强类型动态数组 | [arrays.md](en/arrays.md) | [arrays.md](zh-CN/arrays.md) |
| **Exceptions & Errors** / 异常与错误处理 | [exceptions.md](en/exceptions.md) | [exceptions.md](zh-CN/exceptions.md) |
| **Standard Library** / 标准库 | [standard_library.md](en/standard_library.md) | [standard_library.md](zh-CN/standard_library.md) |
| **Math & String API Benchmarks** / 数学与字符串 API 基准 | — | [standard_api_benchmarks.md](zh-CN/standard_api_benchmarks.md) |
| **UTC Date & Time** / UTC 日期与时间 | [time.md](en/time.md) | [time.md](zh-CN/time.md) |
| **JSON & Dynamic Values** / JSON 与动态值 | [json.md](en/json.md) | [json.md](zh-CN/json.md) |
| **Typed JSON Decoding** / JSON 强类型解码（验收中 / acceptance in progress） | [typed_json.md](en/typed_json.md) | [typed_json.md](zh-CN/typed_json.md) |
| **Byte Storage & Typed Views** / 字节存储与带类型视图 | [byte_data.md](en/byte_data.md) | [byte_data.md](zh-CN/byte_data.md) |
| **Toolchain Contracts** / 工具链契约 | [toolchain.md](en/toolchain.md) | [toolchain.md](zh-CN/toolchain.md) |
| **Native AOT Compilation** / 原生 AOT 编译 | [aot.md](en/aot.md) | [aot.md](zh-CN/aot.md) |
| **JIT & Hot Reload** / JIT 与热重载 | — | [hot_reload.md](zh-CN/hot_reload.md) |
| **Class Escape Analysis & Allocation Elimination** / Class 逃逸分析与分配消除 | — | [escape_analysis.md](zh-CN/escape_analysis.md) |
| **Native Execution Contracts** / 原生执行契约 | [native_execution.md](en/native_execution.md) | [native_execution.md](zh-CN/native_execution.md) |
| **Garbage Collection** / 垃圾回收架构 | [garbage_collection.md](en/garbage_collection.md) | [garbage_collection.md](zh-CN/garbage_collection.md) |
| **Async Functions & Futures** / 异步函数与 Future | [async_tasks.md](en/async_tasks.md) | [async_tasks.md](zh-CN/async_tasks.md) |
| **Program Entry & Lifetime** / 程序入口与生命周期 | [program_lifecycle.md](en/program_lifecycle.md) | [program_lifecycle.md](zh-CN/program_lifecycle.md) |
| **Compilation Cache** / 编译缓存 | [compilation_cache.md](en/compilation_cache.md) | [compilation_cache.md](zh-CN/compilation_cache.md) |
| **Native Embedding** / 原生嵌入与运行时诊断 | [native_embedding.md](en/native_embedding.md) | [native_embedding.md](zh-CN/native_embedding.md) |
| **C++ Class Bindings & Header Generation** / C++ 类绑定与头文件生成 | [native_class_bindings.md](en/native_class_bindings.md) | [native_class_bindings.md](zh-CN/native_class_bindings.md) |
| **Source Tools (fmt/doc/lsp)** / 源码工具链 | [source_tooling.md](en/source_tooling.md) | [source_tooling.md](zh-CN/source_tooling.md) |
| **Interactive Debugger** / 调试器 | [debugger.md](en/debugger.md) | [debugger.md](zh-CN/debugger.md) |
| **Persistent REPL** / 持久化 REPL | [repl.md](en/repl.md) | [repl.md](zh-CN/repl.md) |
| **Project Configuration, Testing & Mocks** / 项目配置、测试与 Mock | [testing.md](en/testing.md) | [testing.md](zh-CN/testing.md) |
| **Language Roadmap** / 路线图 | [roadmap.md](en/roadmap.md) | [roadmap.md](zh-CN/roadmap.md) |
