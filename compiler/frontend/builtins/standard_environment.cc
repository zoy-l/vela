#include "compiler/frontend/builtins/standard_environment.h"

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <mutex>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>
#include "base/builtin.h"
#include "base/declaration.h"
#include "compiler/frontend/builtins/reflection_builtins.h"

#include <absl/container/flat_hash_map.h>
#include <absl/container/flat_hash_set.h>

#include "compiler/frontend/diagnostic.h"
#include "compiler/frontend/modules/module_binding.h"
#include "compiler/frontend/syntax/ast.h"
#include "compiler/frontend/syntax/ast_clone.h"
#include "compiler/frontend/syntax/parser.h"
#include "compiler/frontend/syntax/token.h"
#include "compiler/frontend/typing/type_names.h"

namespace vela::frontend {
namespace {
struct StandardDeclaration final {
  std::string_view name;
  std::string_view source;
};

constexpr std::string_view kReflectionModuleName = "reflection";

constexpr auto kAsyncNames = std::to_array<std::string_view>(
    {kFutureTypeName, kCompleterTypeName, kTimerTypeName, kTimeoutExceptionTypeName});

constexpr auto kDeclarations = std::to_array<StandardDeclaration>({
    {
        .name = kReactiveTypeName,
        .source = R"(class Reactive {
  #constructor() {}
  static external func update(work: () => void): void;
  /// Observes changes to the value returned by read.
  static external func watch<T>(read: Reactive.read<T>, onChanged: (T, T) => void): WatchSubscription;
  /// Delivers the initial list snapshot and subsequent batches of list operations.
  static external func watch<T>(read: Reactive.read<Reactive.list<T>>,
                                onChanged: (ListBatch<T>) => void): WatchSubscription = 'watch$list';
  static external func scope<T>(fn: () => T): Reactive.scope<T>;
  static external func onDispose(action: () => void): void;
  static external func untrack<T>(fn: () => T): T;
}
)",
    },
    {
        .name = kWatchSubscriptionTypeName,
        .source = R"(export class WatchSubscription {
  #computation: dynamic = null;
  #callback: dynamic = null;
  #baseline: dynamic = null;
  #scopeEntry: dynamic = null;
  #listProgram: dynamic = null;
  #listBatches: dynamic = null;
  #constructor() {}
  dispose(): void;
}
)",
    },
    {
        .name = kListOperationKindTypeName,
        .source = "export enum ListOperationKind { splice, replaceAll }",
    },
    {
        .name = kListOperationTypeName,
        .source = R"(export class ListOperation<T> {
  #replaceAll: bool = false;
  #index: int = 0;
  #removed: int = 0;
  #values: T[] = [];
  #constructor() {}
  get kind(): ListOperationKind {
    return this.#replaceAll ? ListOperationKind.replaceAll : ListOperationKind.splice;
  }
  get index(): int { return this.#index; }
  get removed(): int { return this.#removed; }
  get length(): int { return this.#values.length; }
  get(index: int): T { return this.#values[index]; }
}
)",
    },
    {
        .name = kListBatchTypeName,
        .source = R"(export class ListBatch<T> {
  #batch: int = 0;
  #startVersion: int = 0;
  #endVersion: int = 0;
  #startLength: int = 0;
  #endLength: int = 0;
  #initial: bool = false;
  #operations: ListOperation<T>[] = [];
  #constructor() {}
  get batch(): int { return this.#batch; }
  get startVersion(): int { return this.#startVersion; }
  get endVersion(): int { return this.#endVersion; }
  get startLength(): int { return this.#startLength; }
  get endLength(): int { return this.#endLength; }
  get isInitial(): bool { return this.#initial; }
  get operationCount(): int { return this.#operations.length; }
  operation(index: int): ListOperation<T> { return this.#operations[index]; }
}
)",
    },
    {
        .name = kReactiveScopeTypeName,
        .source = R"(class Reactive.scope<T> {
  #value: dynamic = null;
  #firstEntry: dynamic = null;
  #parentEntry: dynamic = null;
  #closed: dynamic = null;
  #constructor() {}
  get value(): T;
  onDispose(action: () => void): void;
  dispose(): void;
}
)",
    },
    {.name = kReflectionModuleName, .source = kReflectionStandardSource},
    {
        .name = kMathTypeName,
        .source = R"(/// Mathematical constants and functions.
/// Numeric parameters use double without implicit int/double conversion.
/// All methods are static. Math cannot be constructed.
class Math {

  #constructor() {}

  /// Pi, approximately 3.141592653589793. A read-only double constant.
  static PI: double = 3.141592653589793;
  /// Euler's number e, approximately 2.718281828459045. A read-only double constant.
  static E: double = 2.718281828459045;
  /// Returns a pseudorandom double in [0.0, 1.0) using 53 random bits.
  /// Uses the current isolate's random state, resettable with Random.seed(value).
  static external func random(): double = 'Math.random';
  /// Returns the square root of value as double.
  /// value must be nonnegative; negative values throw a catchable Error.
  /// Example: Math.sqrt(9.0) returns 3.0.
  static external func sqrt(value: double): double = 'Math.sqrt';
  /// Returns the natural logarithm of value as double.
  /// value must be positive or an Error is thrown.
  static external func log(value: double): double = 'Math.log';
  /// Returns e raised to value as double. Overflow may produce Infinity.
  static external func exp(value: double): double = 'Math.exp';
  /// Returns the sine of value, measured in radians, as double.
  static external func sin(value: double): double = 'Math.sin';
  /// Returns the cosine of value, measured in radians, as double.
  static external func cos(value: double): double = 'Math.cos';
  /// Returns the tangent of value, measured in radians, as double.
  static external func tan(value: double): double = 'Math.tan';
  /// Returns the angle in radians for (x, y), preserving quadrants and signed zero.
  static external func atan2(y: double, x: double): double = 'Math.atan2';
  /// Returns the real cube root, including negative values and signed zero.
  static external func cbrt(value: double): double = 'Math.cbrt';
  /// Returns sqrt(x*x + y*y) without unnecessary intermediate overflow or underflow.
  static external func hypot(x: double, y: double): double = 'Math.hypot';
  /// Returns value - divisor*n, with n rounded to the nearest integer, ties to even.
  /// Zero divisor or infinite value produces NaN. This is not the % operation.
  static external func remainder(value: double, divisor: double): double = 'Math.remainder';
  /// Rounds towards negative infinity and returns double. Example: Math.floor(-1.2) is -2.0.
  static external func floor(value: double): double = 'Math.floor';
  /// Rounds towards positive infinity and returns double. Example: Math.ceil(-1.2) is -1.0.
  static external func ceil(value: double): double = 'Math.ceil';
  /// Rounds to the nearest integer, with halfway cases away from zero. Returns double.
  /// Example: Math.round(-1.5) is -2.0.
  static external func round(value: double): double = 'Math.round';
  /// Truncates towards zero and returns double. Does not convert to int.
  static external func trunc(value: double): double = 'Math.trunc';
  /// Returns the absolute value of value as double.
  static external func abs(value: double): double = 'Math.abs';
  /// Returns the absolute value as int. The minimum int throws IntegerOverflow.
  static external func abs(value: int): int = 'Math.abs$int';
  /// Returns left raised to the power right as double.
  static external func pow(left: double, right: double): double = 'Math.pow';
  /// Returns the smaller double. If exactly one argument is NaN, returns the other argument.
  static external func min(left: double, right: double): double = 'Math.min';
  /// Returns the smaller int.
  static external func min(left: int, right: int): int = 'Math.min$int';
  /// Returns the larger double. If exactly one argument is NaN, returns the other argument.
  static external func max(left: double, right: double): double = 'Math.max';
  /// Returns the larger int.
  static external func max(left: int, right: int): int = 'Math.max$int';
  /// Restricts value to the closed interval [lower, upper] and returns double.
  /// Bounds must not be NaN and must satisfy lower <= upper; otherwise throws Error.
  static external func clamp(value: double, lower: double, upper: double): double = 'Math.clamp';
  /// Restricts value to the closed integer interval. Unordered bounds throw Error.
  static external func clamp(value: int, lower: int, upper: int): int = 'Math.clamp$int';
  /// Returns whether value is a finite double. NaN and positive or negative Infinity return false.
  static external func isFinite(value: double): bool = 'Math.isFinite';
  /// Returns whether value is NaN. Use this predicate instead of equality to detect NaN.
  static external func isNaN(value: double): bool = 'Math.isNaN';
}
)",
    },
    {
        .name = kJsonTypeName,
        .source =
            R"(/// Strict in-memory JSON using native values, dynamic arrays, and ordered maps.
class JSON {

  #constructor() {}

  /// Parses one complete JSON value. Invalid input throws JsonDecodeError with a byte offset.
  static external func parse(source: string): dynamic;
  /// Decodes the complete input through the target type's public constructor contract.
  static external func parse<T>(source: string): T = 'parse$typed';
  /// Returns an immutable success or input-error result. User exceptions still propagate.
  static external func safeParse<T>(source: string): JSONParseResult<T>;
  /// Encodes compact JSON; objects use public toJson(). Cycles throw JsonEncodeError.
  static external func stringify(value: dynamic): string;
}
)",
    },
    {
        .name = kJsonParseResultTypeName,
        .source = R"(/// An immutable parse state created by JSON.safeParse<T>.
class JSONParseResult<T> {

  #successValue: bool = false;
  #payload: dynamic = null;
  #constructor() {}

  get success(): bool { return this.#successValue; }
  get value(): T {
    if (!this.#successValue) {
      throw Error(message: 'JSON result has no success value', code: 'TypeError');
    }
    return this.#payload as T;
  }
  get error(): JSONParseError {
    if (this.#successValue) {
      throw Error(message: 'JSON result has no input error', code: 'TypeError');
    }
    return this.#payload as JSONParseError;
  }
}
)",
    },
    {
        .name = kJsonParseErrorTypeName,
        .source = R"(/// A structured input error created by typed JSON decoding.
class JSONParseError {

  #codeValue: string = '';
  #pathValue: string = '$';
  #expectedValue: string? = null;
  #actualValue: string? = null;
  #offsetValue: int? = null;
  #messageValue: string = '';
  #constructor() {}

  get code(): string { return this.#codeValue; }
  get path(): string { return this.#pathValue; }
  get expected(): string? { return this.#expectedValue; }
  get actual(): string? { return this.#actualValue; }
  get offset(): int? { return this.#offsetValue; }
  get message(): string { return this.#messageValue; }
}
)",
    },
    {
        .name = kRandomTypeName,
        .source =
            R"(/// An isolate-local, reproducible pseudorandom generator, initially seeded with 0.
/// The same seed and call sequence produce the same results. Not cryptographically secure.
class Random {

  #constructor() {}

  /// Resets the random state using all 64 bits of the int seed value.
  /// Returns void. Affects subsequent nextInt() and Math.random() results.
  static external func seed(value: int): void = 'Random.seed';
  /// Returns a uniformly distributed random int in [0, bound).
  /// bound must be positive; otherwise throws a catchable Error.
  static external func nextInt(bound: int): int = 'Random.nextInt';
}
)",
    },
    {
        .name = kPerformanceTypeName,
        .source =
            R"(/// A monotonic clock for measuring elapsed time in milliseconds, including fractions.
/// Subtract two now() readings to measure a duration. Its origin is not Unix time.
class performance {

  #constructor() {}

  /// Returns the current monotonic clock reading in milliseconds as double.
  /// Consecutive readings may be equal. System clock adjustments do not move it backwards.
  /// Example: const start = performance.now();
  static external func now(): double = 'performance.now';
}
)",
    },
    {
        .name = kDateTypeName,
        .source =
            R"(/// Provides Unix wall-clock time, which may jump when the system clock is adjusted.
class Date {

  #constructor() {}

  /// Returns integer milliseconds since 1970-01-01T00:00:00Z as int.
  /// Use performance.now() to measure elapsed time.
  static external func now(): int = 'Date.now';
  /// Parses strict ISO date-time text with an explicit offset; returns Unix milliseconds.
  static external func parse(source: string): int;
  /// Formats a supported Unix millisecond timestamp as YYYY-MM-DDTHH:mm:ss.SSSZ.
  static external func toISOString(timestamp: int): string;
  /// Validates UTC components and returns Unix milliseconds; omitted time fields are zero.
  static external func fromUTC(year: int, month: int, day: int, hour: int,
                              minute: int, second: int, millisecond: int): int;
  /// Returns a new immutable UTC calendar snapshot for a supported timestamp.
  static external func toUTC(timestamp: int): DateParts;
}
)",
    },
    {
        .name = kDatePartsTypeName,
        .source = R"(/// An immutable UTC calendar snapshot, created by Date.toUTC.
class DateParts {

  #yearValue: int = 0;
  #monthValue: int = 0;
  #dayValue: int = 0;
  #hourValue: int = 0;
  #minuteValue: int = 0;
  #secondValue: int = 0;
  #millisecondValue: int = 0;
  #constructor() {}

  get year(): int { return this.#yearValue; }
  get month(): int { return this.#monthValue; }
  get day(): int { return this.#dayValue; }
  get hour(): int { return this.#hourValue; }
  get minute(): int { return this.#minuteValue; }
  get second(): int { return this.#secondValue; }
  get millisecond(): int { return this.#millisecondValue; }
}
)",
    },
    {
        .name = kByteArrayTypeName,
        .source =
            R"(/// Fixed-length, zero-initialized raw byte storage. Construct with ByteArray(length: int).
class ByteArray {

  #constructor() {}

  /// Validates and copies int[] elements in 0..255 into independently owned byte storage.
  static external func from(values: int[]): ByteArray;
}
)",
    },
    {
        .name = kByteDataTypeName,
        .source =
            R"(/// A typed byte view that retains its ByteArray owner. Construct with ByteData.view.
class ByteData {

  #constructor() {}

  /// Creates a shared view; offset defaults to zero, length to the remaining bytes.
  static external func view(bytes: ByteArray, offset: int, length: int): ByteData;
}
)",
    },
    {
        .name = kRegExpTypeName,
        .source =
            R"(/// PCRE2 Unicode regular expression with code-point coordinates; no shared cursor.
class RegExp {

  #constructor() {}

  /// Escapes literal text, including whitespace and extended-mode metacharacters.
  static external func escape(text: string): string;
}
)",
    },
    {
        .name = kRegExpMatchTypeName,
        .source =
            R"(/// Immutable match retaining its input and pattern. Created by RegExp searches.
class RegExpMatch {

  #constructor() {}
}
)",
    },
    {
        .name = kEndianTypeName,
        .source =
            R"(/// Byte order; multi-byte ByteData access defaults to big. host uses execution-platform order.
enum Endian { big, little, host }
)",
    },
    {
        .name = kIntTypeName,
        .source = R"(/// Signed 64-bit integers and explicit string parsing.
class int {

  #constructor() {}

  /// Parses the complete string as int64. radix is 2..36; omitted or null recognizes 0x.
  static external func parse(source: string, radix: int?): int;
  /// Returns null for invalid or overflowing text; an invalid radix still throws InvalidRadix.
  static external func tryParse(source: string, radix: int?): int?;
}
)",
    },
    {
        .name = kDoubleTypeName,
        .source = R"(/// IEEE 754 binary64 numbers and explicit string parsing.
class double {

  #constructor() {}

  /// Parses a complete decimal, NaN or Infinity, independently of locale.
  static external func parse(source: string): double;
  /// Returns null when the complete string is not a supported floating-point literal.
  static external func tryParse(source: string): double?;
}
)",
    },
    {
        .name = kErrorTypeName,
        .source =
            R"(/// A standard error that can be thrown and caught. Constructing an instance does not throw it.
/// message describes the failure; code is a program-readable identifier, defaulting to 'Error'.
class Error {
  /// A human-readable description of the failure.
  message: string;
  /// A program-readable error identifier, defaulting to 'Error'.
  code: string = 'Error';
}
)",
    },
    {
        .name = kTimeoutExceptionTypeName,
        .source = R"(/// The source Future did not complete before its timeout.
class TimeoutException {
  message: string = 'Future timed out';
  code: string = 'Timeout';
}
)",
    },
});

struct IntrinsicBinding final {
  Builtin builtin;
  bool requires_explicit_type_arguments = false;
};

void BindIntrinsic(std::string_view owner, Function& method) {
  static const absl::flat_hash_map<std::pair<std::string_view, std::string_view>, IntrinsicBinding>
      kIntrinsics = {
          {{kReactiveTypeName, "update"}, {.builtin = Builtin::ReactiveUpdate}},
          {{kReactiveTypeName, "watch"}, {.builtin = Builtin::ReactiveWatch}},
          {{kReactiveTypeName, "watch$list"}, {.builtin = Builtin::ReactiveWatchList}},
          {{kReactiveTypeName, "scope"}, {.builtin = Builtin::ReactiveScope}},
          {{kReactiveTypeName, "onDispose"}, {.builtin = Builtin::ReactiveOnDispose}},
          {{kReactiveTypeName, "untrack"}, {.builtin = Builtin::ReactiveUntrack}},
          {{kWatchSubscriptionTypeName, "dispose"}, {.builtin = Builtin::ReactiveDispose}},
          {{kReactiveScopeTypeName, "value"}, {.builtin = Builtin::ReactiveScopeValue}},
          {{kReactiveScopeTypeName, "onDispose"}, {.builtin = Builtin::ReactiveScopeOnDispose}},
          {{kReactiveScopeTypeName, "dispose"}, {.builtin = Builtin::ReactiveScopeDispose}},
          {{kJsonTypeName, "parse"}, {.builtin = Builtin::JsonParse}},
          {
              {kJsonTypeName, "parse$typed"},
              {
                  .builtin = Builtin::JsonTypedParse,
                  .requires_explicit_type_arguments = true,
              },
          },
          {
              {kJsonTypeName, "safeParse"},
              {
                  .builtin = Builtin::JsonSafeParse,
                  .requires_explicit_type_arguments = true,
              },
          },
          {{kJsonTypeName, "stringify"}, {.builtin = Builtin::JsonStringify}},
          {{kRegExpTypeName, "escape"}, {.builtin = Builtin::RegExpEscape}},
          {{kByteArrayTypeName, "from"}, {.builtin = Builtin::ByteArrayFrom}},
          {{kByteDataTypeName, "view"}, {.builtin = Builtin::ByteDataView}},
          {{kIntTypeName, "parse"}, {.builtin = Builtin::IntParse}},
          {{kIntTypeName, "tryParse"}, {.builtin = Builtin::IntTryParse}},
          {{kDoubleTypeName, "parse"}, {.builtin = Builtin::DoubleParse}},
          {{kDoubleTypeName, "tryParse"}, {.builtin = Builtin::DoubleTryParse}},
          {{kDateTypeName, "parse"}, {.builtin = Builtin::DateParse}},
          {{kDateTypeName, "toISOString"}, {.builtin = Builtin::DateToISOString}},
          {{kDateTypeName, "fromUTC"}, {.builtin = Builtin::DateFromUTC}},
          {{kDateTypeName, "toUTC"}, {.builtin = Builtin::DateToUTC}},
  };
  const auto& key = method.native_symbol.empty() ? method.name : method.native_symbol;
  if (const auto found = kIntrinsics.find({owner, key}); found != kIntrinsics.end()) {
    method.intrinsic = found->second.builtin;
    method.requires_explicit_type_arguments = found->second.requires_explicit_type_arguments;
  }
}

void BindStandardClass(Class& declaration) {
  if (declaration.name == kMathTypeName) {
    for (auto& field : declaration.fields) {
      if (field.name == "PI" || field.name == "E") {
        field.binding = BindingKind::Constant;
      }
    }
  }
  absl::flat_hash_map<std::string, std::size_t> static_bindings;
  for (const auto& method : declaration.methods) {
    if (method.storage == MemberStorage::Static && !method.native_symbol.empty()) {
      ++static_bindings[method.name];
    }
  }
  for (auto& method : declaration.methods) {
    if (!method.intrinsic) {
      BindIntrinsic(declaration.name, method);
    }
    if (const auto count = static_bindings.find(method.name);
        method.storage == MemberStorage::Static && !method.native_symbol.empty() &&
        count != static_bindings.end() && count->second > 1) {
      // 绑定名随声明固定，源码排列和本次编译中的地址不参与身份。
      method.overload_name = method.name;
      method.name = '$' + method.native_symbol;
    }
    if (method.intrinsic) {
      method.native_symbol.clear();
    }
  }
}

std::shared_ptr<const ParsedSource> StandardSyntax(std::size_t index) {
  struct Entry final {
    std::once_flag once;
    std::shared_ptr<const ParsedSource> syntax;
  };
  static std::array<Entry, kDeclarations.size()> entries;
  auto& entry = entries.at(index);
  std::call_once(entry.once, [&] {
    const auto& standard = kDeclarations.at(index);
    const auto path = std::string(kStandardSourcePrefix) + std::string(standard.name);
    auto syntax = std::make_shared<ParsedSource>(
        ParseSourceSnapshot(std::string(standard.source), 0, SyntaxContext::Standard));
    if (standard.name == kReflectionModuleName && syntax->diagnostics.empty()) {
      syntax->diagnostics = BindReflectionDeclarations(syntax->program);
    }
    for (auto& declaration : syntax->program.classes) {
      BindStandardClass(declaration);
    }
    if (syntax->diagnostics.empty()) {
      syntax->diagnostics =
          BindStandardDeclarations(syntax->program, {
                                                        .path = path,
                                                        .text = syntax->source->text,
                                                        .syntax = syntax->source,
                                                    });
    } else {
      for (auto& diagnostic : syntax->diagnostics) {
        diagnostic.source_path = path;
      }
    }
    entry.syntax = std::move(syntax);
  });
  return entry.syntax;
}

}

std::vector<std::string> CollectStandardNames(std::span<const Token> tokens) {
  absl::flat_hash_set<std::string> used;
  for (std::size_t index = 0; index < tokens.size(); ++index) {
    const auto& token = tokens[index];
    if (token.kind != TokenKind::Identifier) {
      continue;
    }
    if ((token.lexeme == kIntTypeName || token.lexeme == kDoubleTypeName) &&
        (index + 1 == tokens.size() || tokens[index + 1].kind != TokenKind::Dot)) {
      continue;
    }
    if (IsStandardName(token.lexeme) ||
        std::ranges::find(kAsyncNames, token.lexeme) != kAsyncNames.end()) {
      used.insert(token.lexeme);
    }
  }
  return {used.begin(), used.end()};
}

bool IsStandardName(std::string_view name) noexcept {
  static const auto kNames = [] {
    absl::flat_hash_set<std::string_view> names;
    for (const auto& declaration : kDeclarations) {
      names.insert(declaration.name);
    }
    return names;
  }();
  return kNames.contains(name) || IsReflectionStandardName(name);
}

bool IsStandardTypeNamespace(const Program& program, const Class& declaration) {
  const auto& name = declaration.name;
  if (name != kIntTypeName && name != kDoubleTypeName && name != kByteArrayTypeName &&
      name != kByteDataTypeName && name != kRegExpTypeName && name != kRegExpMatchTypeName) {
    return false;
  }
  const std::string_view path = program.sources[declaration.location.source_id].path;
  return IsStandardSourcePath(path) && path.substr(kStandardSourcePrefix.size()) == name;
}

Diagnostics AddStandardEnvironment(Program& program) {
  absl::flat_hash_set<std::string> used(program.standard_names.begin(),
                                        program.standard_names.end());
  if (std::ranges::any_of(used, IsReflectionStandardName)) {
    used.insert(std::string(kReflectionModuleName));
  }
  for (const auto& alias : program.aliases) {
    if (alias.target.name == kIntTypeName || alias.target.name == kDoubleTypeName) {
      used.insert(alias.target.name);
    }
  }
  if (std::ranges::any_of(kAsyncNames,
                          [&](std::string_view name) { return used.contains(name); })) {
    used.insert(std::string(kErrorTypeName));
    used.insert(std::string(kTimeoutExceptionTypeName));
  }
  if (used.contains(kDateTypeName)) {
    used.insert(std::string(kDatePartsTypeName));
  }
  if (used.contains(kReactiveTypeName)) {
    used.insert(std::string(kWatchSubscriptionTypeName));
    used.insert(std::string(kReactiveScopeTypeName));
    used.insert(std::string(kListBatchTypeName));
  }
  if (used.contains(kListBatchTypeName)) {
    used.insert(std::string(kListOperationTypeName));
  }
  if (used.contains(kListOperationTypeName)) {
    used.insert(std::string(kListOperationKindTypeName));
  }
  if (used.contains(kJsonTypeName) || used.contains(kJsonParseResultTypeName)) {
    used.insert(std::string(kJsonParseResultTypeName));
    used.insert(std::string(kJsonParseErrorTypeName));
    used.insert(std::string(kErrorTypeName));
  }
  if (used.contains(kRegExpMatchTypeName)) {
    used.insert(std::string(kRegExpTypeName));
  }
  if (used.contains(kByteDataTypeName) || used.contains(kByteArrayTypeName)) {
    used.insert(std::string(kByteArrayTypeName));
    used.insert(std::string(kEndianTypeName));
  }
  for (std::size_t index = 0; index < kDeclarations.size(); ++index) {
    const auto& name = kDeclarations.at(index).name;
    if (!used.contains(name)) {
      continue;
    }
    const auto source_id = static_cast<std::uint32_t>(program.sources.size());
    const auto syntax = StandardSyntax(index);
    if (!syntax->diagnostics.empty()) {
      return syntax->diagnostics;
    }
    auto parsed = CloneProgram(syntax->program, {.source_id = source_id});
    const auto module_uri = std::string(kStandardSourcePrefix) + std::string(name);
    const auto register_origins = [&](const auto& declarations, DeclarationKind kind) {
      for (const auto& declaration : declarations) {
        parsed.origins.emplace(declaration.name, DeclarationOrigin{
                                                     .module_uri = module_uri,
                                                     .name = declaration.name,
                                                     .kind = kind,
                                                     .arguments = {},
                                                     .type_parameters = {},
                                                     .members = {},
                                                     .generic_signature = std::string(),
                                                 });
      }
    };
    register_origins(parsed.classes, DeclarationKind::Class);
    register_origins(parsed.enums, DeclarationKind::Enum);
    AppendProgram(program, std::move(parsed));
    program.sources.push_back({
        .path = module_uri,
        .text = syntax->source->text,
        .syntax = syntax->source,
    });
  }
  return {};
}

}  // namespace vela::frontend
