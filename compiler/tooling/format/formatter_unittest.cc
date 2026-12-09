#include <cstddef>
#include <string>
#include <string_view>
#include <vector>

#include "gtest/gtest.h"

#include "compiler/frontend/diagnostic.h"
#include "compiler/frontend/syntax/lexer.h"
#include "compiler/frontend/syntax/token.h"
#include "compiler/tooling/format/formatter.h"

namespace vela::tooling {
namespace {

void ExpectIdempotent(std::string_view formatted) {
  const auto repeated = FormatSource(formatted);
  ASSERT_TRUE(repeated) << frontend::DiagnosticsText(repeated.error());
  EXPECT_EQ(*repeated, formatted);
}

TEST(FormatterTest, NullableDefaultsRemainImplicitAndFormattingIsIdempotent) {
  const auto formatted = FormatSource(
      "class View{overlayKey:string?;surface:Drawing?;}"
      "func read(value:int?):int{return value??42;}");
  ASSERT_TRUE(formatted) << frontend::DiagnosticsText(formatted.error());
  EXPECT_TRUE(formatted->contains("overlayKey: string?;"));
  EXPECT_TRUE(formatted->contains("surface: Drawing?;"));
  EXPECT_TRUE(formatted->contains("read(value: int?)"));
  EXPECT_FALSE(formatted->contains("= null"));
  ExpectIdempotent(*formatted);
}

TEST(FormatterTest, PreservesReactiveDeclarationsAndContextualIdentifierNames) {
  const auto formatted = FormatSource(
      "class Model{signal input:int=1;computed doubled=this.input*2;"
      "computed total:int{let sum=0;for(let i=0;i<2;i++){sum+=this.input;}return sum;}}"
      "func main():int{signal input=1;computed total:int{return input*2;}"
      "const signal=40;const computed=2;return signal+computed;}");
  ASSERT_TRUE(formatted) << frontend::DiagnosticsText(formatted.error());
  EXPECT_TRUE(formatted->contains("signal input: int = 1;"));
  EXPECT_TRUE(formatted->contains("computed doubled = this.input * 2;"));
  EXPECT_TRUE(formatted->contains("computed total: int {\n"));
  EXPECT_TRUE(formatted->contains("const signal = 40;"));
  EXPECT_TRUE(formatted->contains("const computed = 2;"));
  ExpectIdempotent(*formatted);
}

TEST(FormatterTest, FormatsBracketMapsAndExpressionLambdaBodiesIdempotently) {
  const auto formatted = FormatSource(
      "func main():void{const empty:Map<string,int>=[:];"
      "const make:(int)=>Map<string,int>=x=>['key':x];"
      "const values=[true?'a':'b':['inner':[1,2]],'last':3,];"
      "print(make(42).get('key'));}");
  ASSERT_TRUE(formatted) << frontend::DiagnosticsText(formatted.error());
  EXPECT_TRUE(formatted->contains("= [:];"));
  EXPECT_TRUE(formatted->contains("x => ['key': x]"));
  EXPECT_TRUE(formatted->contains("true ? 'a' : 'b': ['inner': [1, 2]]"));
  ExpectIdempotent(*formatted);
}

TEST(FormatterTest, KeepsTrailingClosuresAttachedAndFormatsNestedCallbackBodies) {
  const auto formatted = FormatSource(
      "func main():void{ToolbarButton(menuIcon,{Reactive.update{menuOpen=!menuOpen;};});"
      "const handler:(int,string)=>int={return 42;};"
      "make(()=>{return handler;}){print('done');}/* next */{print('again');};}");
  ASSERT_TRUE(formatted) << frontend::DiagnosticsText(formatted.error());
  EXPECT_TRUE(formatted->contains("Reactive.update {\n"));
  EXPECT_TRUE(formatted->contains("menuOpen = !menuOpen;"));
  EXPECT_TRUE(formatted->contains("}) {\n"));
  EXPECT_TRUE(formatted->contains("} /* next */ {\n"));
  ExpectIdempotent(*formatted);
}

TEST(FormatterTest, KeepsAttributesOnDeclarationLinesAndArraysAsExpressions) {
  const auto formatted = FormatSource(
      "[Reflect]class Counter{[Button(label:'reset')]reset():void{[1,2][0];}}"
      "class Button extends Reflect{label:string='';}");
  ASSERT_TRUE(formatted) << frontend::DiagnosticsText(formatted.error());
  EXPECT_TRUE(formatted->contains("[Reflect]\nclass Counter"));
  EXPECT_TRUE(formatted->contains("  [Button(label: 'reset')]\n  reset(): void"));
  EXPECT_TRUE(formatted->contains("[1, 2][0];"));
  ExpectIdempotent(*formatted);
}

TEST(FormatterTest, FormatsBlocksDeclarationsAndControlFlow) {
  const auto result = FormatSource(
      "func main():int{let value=40;for(let i=0;i<2;i=i+1){value=value+1;}return value;}");
  ASSERT_TRUE(result);
  EXPECT_EQ(*result,
            "func main(): int {\n  let value = 40;\n  for (let i = 0; i < 2; i = i + 1) {\n"
            "    value = value + 1;\n  }\n  return value;\n}\n");
}

TEST(FormatterTest, FormatsPrivateNamesAndFieldFormals) {
  const auto result = FormatSource(
      "class Example{const "
      "value:int;#hidden:string;constructor(this.value,this.#hidden);}");
  ASSERT_TRUE(result) << frontend::DiagnosticsText(result.error());
  EXPECT_EQ(*result,
            "class Example {\n  const value: int;\n  #hidden: string;\n  "
            "constructor(this.value, this.#hidden);\n}\n");
  ExpectIdempotent(*result);
}

TEST(FormatterTest, SpacesRemainderExpressionsAndAssignmentsBeforeParentheses) {
  const auto result = FormatSource(
      "func remainder(value:int,modulus:int):int{value%=(modulus+1);return value%(modulus+1);}");
  ASSERT_TRUE(result) << frontend::DiagnosticsText(result.error());
  EXPECT_EQ(*result,
            "func remainder(value: int, modulus: int): int {\n"
            "  value %= (modulus + 1);\n  return value % (modulus + 1);\n}\n");
  ExpectIdempotent(*result);
}

TEST(FormatterTest, UsesParserRolesForGenericsAndPrefixOperators) {
  const auto result = FormatSource(
      "class Pair<T,U>{a:T;b:U;}func main():int{const a:Pair<int,int> ="
      "Pair<int,int>(a:-1,b:- -2);if(a.a<a.b){return -a.a;}return 0;}");
  ASSERT_TRUE(result) << result.error().front().message;
  EXPECT_TRUE(result->contains("class Pair<T, U>"));
  EXPECT_TRUE(result->contains("const a: Pair<int, int> = Pair<int, int>(a: -1, b: - -2);"));
  EXPECT_TRUE(result->contains("if (a.a < a.b)"));
  EXPECT_TRUE(result->contains("return -a.a;"));
}

TEST(FormatterTest, PreservesNestedBoundsAndGenericMethodDeclarationsAndApplications) {
  const auto result = FormatSource(
      "interface Reader<T>{read<U extends Map<string,Future<T[]>>>(value:U):T;}"
      "class Box<T extends Reader<int>>{"
      "apply<U extends Map<string,Future<T[]>>>(value:U):U{return value;}}"
      "type Values<T extends Reader<int>>=Map<string,Future<T[]>>;"
      "func use<T extends U,U extends Reader<int>>(value:T):int{return value.read<Map<"
      "string,Future<int[]>>>(Map<string,Future<int[]>>());}");
  ASSERT_TRUE(result) << result.error().front().message;
  EXPECT_TRUE(result->contains("read<U extends Map<string, Future<T[]>>>(value: U): T;"));
  EXPECT_TRUE(result->contains("class Box<T extends Reader<int>>"));
  EXPECT_TRUE(result->contains("func use<T extends U, U extends Reader<int>>"));
  EXPECT_TRUE(result->contains("read<Map<string, Future<int[]>>>(Map<string, Future<int[]>>());"));
  ExpectIdempotent(*result);
}

TEST(FormatterTest, SpacesConditionalOperatorsWithoutChangingNullableTypesOrNamedArguments) {
  const auto result = FormatSource(
      "func choose(value:int?,flag:bool):int?{return flag?(value??0):flag?null:-1;}"
      "func main():int{return choose(value:true?1:2,flag:true)??0;}");
  ASSERT_TRUE(result);
  EXPECT_EQ(*result,
            "func choose(value: int?, flag: bool): int? {\n"
            "  return flag ? (value ?? 0) : flag ? null : -1;\n}\n\n"
            "func main(): int {\n  return choose(value: true ? 1 : 2, flag: true) ?? 0;\n}\n");
  ExpectIdempotent(*result);
}

TEST(FormatterTest, ConditionalColonDoesNotEndASwitchCaseLabel) {
  const auto result =
      FormatSource("func main():int{switch(1){case true?1:2:return 42;default:return 0;}}");
  ASSERT_TRUE(result);
  EXPECT_EQ(*result,
            "func main(): int {\n  switch (1) {\n    case true ? 1 : 2:\n"
            "      return 42;\n    default:\n      return 0;\n  }\n}\n");
}

TEST(FormatterTest, RetainsCommentPlacementAndEscapeSpellings) {
  constexpr std::string_view kSource =
      "// header\r\nfunc main():void{const text=\"你好\\u0041 ${\"x\" /*inside*/}\"; // tail\r\n"
      "/* next */print(text);}";
  const auto result = FormatSource(kSource);
  ASSERT_TRUE(result) << result.error().front().message;
  EXPECT_TRUE(result->contains("'你好\\u0041 ${'x' /*inside*/}'; // tail\n"));
  EXPECT_TRUE(result->contains("\n  /* next */ print(text);"));
  EXPECT_FALSE(result->contains('\r'));
}

TEST(FormatterTest, FormatsContextualAndInferredLambdasWithoutAddingAnnotations) {
  const auto result = FormatSource(
      "func main():void{const values=[2,1];values.sort((left,right)=>left-right);"
      "values.forEach(value=>{print(value);});const twice=(value:int)=>value*2;}");
  ASSERT_TRUE(result) << result.error().front().message;
  EXPECT_TRUE(result->contains("values.sort((left, right) => left - right);"));
  EXPECT_TRUE(result->contains("values.forEach(value => {"));
  EXPECT_TRUE(result->contains("const twice = (value: int) => value * 2;"));
  ExpectIdempotent(*result);
}

TEST(FormatterTest, SpacesFunctionTypesNamedArgumentsAndOperators) {
  const auto result = FormatSource(
      "func apply(value:int,operation:(int)=>int):int{return operation(value);}"
      "func make():()=>int{const values:int[]=[1,2];"
      "return ():int=>values[0]+values[1];}");
  ASSERT_TRUE(result) << result.error().front().message;
  EXPECT_EQ(*result,
            "func apply(value: int, operation: (int) => int): int {\n"
            "  return operation(value);\n}\n\n"
            "func make(): () => int {\n  const values: int[] = [1, 2];\n"
            "  return (): int => values[0] + values[1];\n}\n");
}

TEST(FormatterTest, DefaultsToSingleQuotesWithoutChangingEscapedValues) {
  constexpr std::string_view kSource = R"(func main(): void {
    print("it's \"quoted\" \\ \n \u0041 \${literal}");
    print('already \'single\' and "double"');
    print("${"${'nested'}"}");
  })";
  const auto result = FormatSource(kSource);
  ASSERT_TRUE(result) << result.error().front().message;
  EXPECT_TRUE(result->contains(R"(print('it\'s "quoted" \\ \n \u0041 \${literal}');)"));
  EXPECT_TRUE(result->contains(R"(print('already \'single\' and "double"');)"));
  EXPECT_TRUE(result->contains(R"(print('${'${'nested'}'}');)"));
  ExpectIdempotent(*result);
}

TEST(FormatterTest, SeparatesTopLevelDeclarationsAndPreservesAnInnerBlankLine) {
  const auto result = FormatSource(
      "import \"one.vela\";import \"two.vela\";"
      "class A{value:int;}func main():void{let value=1;\n\n\nprint(value);}");
  ASSERT_TRUE(result);
  EXPECT_EQ(*result,
            "import 'one.vela';\nimport 'two.vela';\n\nclass A {\n  value: int;\n}\n\n"
            "func main(): void {\n  let value = 1;\n\n  print(value);\n}\n");
}

void ExpectSameTokens(const frontend::LexResult& before, const frontend::LexResult& after) {
  ASSERT_TRUE(after.diagnostics.empty());
  const auto significant = [](const frontend::LexResult& lexed) {
    std::vector<const frontend::Token*> tokens;
    for (std::size_t index = 0; index < lexed.tokens.size(); ++index) {
      const auto& token = lexed.tokens[index];
      if (token.kind == frontend::TokenKind::Comma && index + 1 < lexed.tokens.size()) {
        const auto next = lexed.tokens[index + 1].kind;
        if (next == frontend::TokenKind::RightParen || next == frontend::TokenKind::RightBracket ||
            next == frontend::TokenKind::RightBrace) {
          continue;
        }
      }
      tokens.push_back(&token);
    }
    return tokens;
  };
  const auto left_tokens = significant(before);
  const auto right_tokens = significant(after);
  ASSERT_EQ(left_tokens.size(), right_tokens.size());
  for (std::size_t index = 0; index < left_tokens.size(); ++index) {
    const auto& left = *left_tokens[index];
    const auto& right = *right_tokens[index];
    EXPECT_EQ(left.kind, right.kind);
    EXPECT_EQ(left.lexeme, right.lexeme);
    EXPECT_EQ(left.string_delimiter, right.string_delimiter);
  }
}

TEST(FormatterTest, RetainsMultilineStringSpellingWhitespaceAndDecodedValues) {
  constexpr std::string_view kSource =
      "func main():void{print(\"${'''\r\n  first\r\r\n\r\n  ${\r\n"
      "(\"nested\"\ris string) ? \"yes\" : \"no\"}\r\n'''}\");}";
  const auto result = FormatSource(kSource);
  ASSERT_TRUE(result) << frontend::DiagnosticsText(result.error());
  EXPECT_EQ(*result,
            "func main(): void {\n  print('${'''\n  first\\r\n\n  ${\n"
            "('nested' is string) ? 'yes' : 'no'}\n'''}');\n}\n");
  ExpectSameTokens(frontend::Lexer(kSource).Tokenize(), frontend::Lexer(*result).Tokenize());
  ExpectIdempotent(*result);
}

TEST(FormatterTest, KeepsPostfixAndNullSafeOperatorsTightAndSpacesAllBinaryAssignments) {
  const auto result = FormatSource(
      "func main():void{let value=1;value++;--value;value+=(2);value<<=(1);"
      "value&=(3);const bits=value&(1);const maybe:Node?=null;print(maybe?.value?"
      "?(0));}");
  ASSERT_TRUE(result) << frontend::DiagnosticsText(result.error());
  EXPECT_TRUE(result->contains("value++;"));
  EXPECT_TRUE(result->contains("--value;"));
  EXPECT_TRUE(result->contains("value += (2);"));
  EXPECT_TRUE(result->contains("value <<= (1);"));
  EXPECT_TRUE(result->contains("value &= (3);"));
  EXPECT_TRUE(result->contains("value & (1);"));
  EXPECT_TRUE(result->contains("maybe?.value ?? (0)"));
}

TEST(FormatterTest, NormalizesEmptyBlocksAndListTrailingCommas) {
  const auto result = FormatSource(
      "enum Color{red,green,blue}class Empty{}func main():void{"
      "const values=[1,2,];print(values,);}");
  ASSERT_TRUE(result) << frontend::DiagnosticsText(result.error());
  EXPECT_EQ(*result,
            "enum Color {\n  red,\n  green,\n  blue,\n}\n\nclass Empty {}\n\n"
            "func main(): void {\n  const values = [1, 2];\n  print(values);\n}\n");
}

TEST(FormatterTest, NestedGenericClosingsLeaveSubsequentDeclarationsAtTopLevel) {
  const auto result =
      FormatSource("type Nested=Map<string,Future<int[]>>;func first():void{}func second():void{}");
  ASSERT_TRUE(result) << frontend::DiagnosticsText(result.error());
  EXPECT_EQ(*result,
            "type Nested = Map<string, Future<int[]>>;\n\n"
            "func first(): void {}\n\nfunc second(): void {}\n");
}

TEST(FormatterTest, BreaksCommentedArgumentsAndPlacesTrailingCommasBeforeComments) {
  const auto result = FormatSource(
      "func main():void{call(\n1,// first\n2/* last */\n);"
      "const values=[\n1 // item\n];}");
  ASSERT_TRUE(result) << frontend::DiagnosticsText(result.error());
  EXPECT_EQ(*result,
            "func main(): void {\n  call(\n    1, // first\n    2, /* last */\n  );\n"
            "  const values = [\n    1, // item\n  ];\n}\n");
  ExpectIdempotent(*result);
}

TEST(FormatterTest, IncludesCallPrefixAndIndentationWhenBreakingAtOneHundredColumns) {
  const auto result = FormatSource(
      "func main():void{const result=longFunctionName(firstLongArgumentName,"
      "secondLongArgumentName,thirdLongArgumentName);}");
  ASSERT_TRUE(result) << frontend::DiagnosticsText(result.error());
  EXPECT_EQ(*result,
            "func main(): void {\n  const result = longFunctionName(\n"
            "    firstLongArgumentName,\n    secondLongArgumentName,\n"
            "    thirdLongArgumentName,\n  );\n}\n");
  ExpectIdempotent(*result);
}

TEST(FormatterTest, KeepsSingleBlockLambdaAttachedToCall) {
  const auto result = FormatSource(R"(func render(): Node {
  return uiNode(
    (context, parent) => {
      const widget = mountWidget(context, parent);
      bindWidget(widget, currentRenderSettings);
      return widget;
    },
  );
}
)");
  ASSERT_TRUE(result) << frontend::DiagnosticsText(result.error());
  EXPECT_EQ(*result, R"(func render(): Node {
  return uiNode((context, parent) => {
    const widget = mountWidget(context, parent);
    bindWidget(widget, currentRenderSettings);
    return widget;
  });
}
)");
  ExpectIdempotent(*result);
}

TEST(FormatterTest, KeepsTheTestDescriptionAndCallbackOnOneLine) {
  constexpr std::string_view kSource = R"(func main(): void {
  test(
    'Oklch mix preserves hue, alpha, and achromatic rules',
    () => {
      expect(mixed.hue, closeTo(expectedHue, tolerance));
      expect(mixed.alpha, closeTo(expectedAlpha, tolerance));
    },
  );
}
)";
  const auto result = FormatSource(kSource);
  ASSERT_TRUE(result) << frontend::DiagnosticsText(result.error());
  EXPECT_EQ(*result, R"(func main(): void {
  test('Oklch mix preserves hue, alpha, and achromatic rules', () => {
    expect(mixed.hue, closeTo(expectedHue, tolerance));
    expect(mixed.alpha, closeTo(expectedAlpha, tolerance));
  });
}
)");
  ExpectSameTokens(frontend::Lexer(kSource).Tokenize(), frontend::Lexer(*result).Tokenize());
  ExpectIdempotent(*result);
}

TEST(FormatterTest, WrapsMultipleCallbacksAndKeepsASingleEdgeCallbackAttached) {
  const auto result = FormatSource(
      "func main():void{prepare(()=>{start();},mode);"
      "register(mode,flag,callback:async()=>{await start();},);"
      "compose(()=>{},()=>0);"
      "registry.add(test('sample',()=>{check();}));}");
  ASSERT_TRUE(result) << frontend::DiagnosticsText(result.error());
  EXPECT_EQ(*result, R"(func main(): void {
  prepare(() => {
    start();
  }, mode);
  register(mode, flag, callback: async () => {
    await start();
  });
  compose(
    () => {},
    () => 0,
  );
  registry.add(
    test('sample', () => {
      check();
    }),
  );
}
)");
  ExpectIdempotent(*result);
}

TEST(FormatterTest, ExpandsTrailingCollectionArgumentsWithinTheCall) {
  const auto result = FormatSource(
      "func main():void{configure(mode,[selectedForegroundForCurrentTheme:currentColor,"
      "selectedBackgroundForCurrentTheme:currentBackground,"
      "availableWidthForCurrentViewport:width]);"
      "configure(mode,[selectedForegroundForCurrentTheme,selectedBackgroundForCurrentTheme,"
      "availableWidthForCurrentViewport]);"
      "MixExample(first:0xff0000ff,second:0x0000ffff,amount:0.5,"
      "expected:[0.38857290,-0.38857284,0.38857285,1.0]);}");
  ASSERT_TRUE(result) << frontend::DiagnosticsText(result.error());
  EXPECT_EQ(*result, R"(func main(): void {
  configure(mode, [
    selectedForegroundForCurrentTheme: currentColor,
    selectedBackgroundForCurrentTheme: currentBackground,
    availableWidthForCurrentViewport: width,
  ]);
  configure(mode, [
    selectedForegroundForCurrentTheme,
    selectedBackgroundForCurrentTheme,
    availableWidthForCurrentViewport,
  ]);
  MixExample(
    first: 0xff0000ff,
    second: 0x0000ffff,
    amount: 0.5,
    expected: [0.38857290, -0.38857284, 0.38857285, 1.0],
  );
}
)");
  ExpectIdempotent(*result);
}

TEST(FormatterTest, PreservesCallbackCommentsAtTheirArgumentAndBody) {
  const auto result = FormatSource(
      "func main():void{test('one',/* callback */()=>{ /* setup */ check(); });"
      "test('two', // title\n()=>{check();});}");
  ASSERT_TRUE(result) << frontend::DiagnosticsText(result.error());
  EXPECT_EQ(*result, R"(func main(): void {
  test(
    'one',
    /* callback */ () => {
      /* setup */ check();
    },
  );
  test(
    'two', // title
    () => {
      check();
    },
  );
}
)");
  ExpectIdempotent(*result);
}

TEST(FormatterTest, MeasuresTheFormattedCallHeaderAtOneHundredColumns) {
  const std::string fitting(100 - std::string_view("  register('', () => {").size(), 'a');
  const auto result =
      FormatSource("func main():void{register('" + fitting + "',()=>{check();},);register('" +
                   fitting + "b',()=>{check();},);}");
  ASSERT_TRUE(result) << frontend::DiagnosticsText(result.error());
  const auto compact = "  register('" + fitting + "', () => {\n    check();\n  });\n";
  const auto expanded =
      "  register(\n    '" + fitting + "b',\n    () => {\n      check();\n    },\n  );\n";
  EXPECT_EQ(*result, "func main(): void {\n" + compact + expanded + "}\n");
  ExpectIdempotent(*result);
}

TEST(FormatterTest, BreaksCallWhenItsLambdaHeaderExceedsThePrintWidth) {
  const auto result = FormatSource(
      "func render():Node{return renderWidgetWithApplicationSettingsAndDefaultConfiguration("
      "(renderingContext,currentParent)=>{return mount(renderingContext,currentParent);});}");
  ASSERT_TRUE(result) << frontend::DiagnosticsText(result.error());
  EXPECT_EQ(*result, R"(func render(): Node {
  return renderWidgetWithApplicationSettingsAndDefaultConfiguration(
    (renderingContext, currentParent) => {
      return mount(renderingContext, currentParent);
    },
  );
}
)");
  ExpectIdempotent(*result);
}

TEST(FormatterTest, BreaksLongIfConditionsAfterLogicalOperators) {
  constexpr std::string_view kSource =
      "func drawing():Drawing?{if(this.background==null&&this.backdrop==null&&"
      "this.borderWidth.horizontal==0.0&&this.borderWidth.vertical==0.0&&"
      "this.ringWidth==0.0&&this.shadows.length==0){return null;}return Drawing();}";
  const auto result = FormatSource(kSource);
  ASSERT_TRUE(result) << frontend::DiagnosticsText(result.error());
  EXPECT_EQ(*result, R"(func drawing(): Drawing? {
  if (
    this.background == null &&
    this.backdrop == null &&
    this.borderWidth.horizontal == 0.0 &&
    this.borderWidth.vertical == 0.0 &&
    this.ringWidth == 0.0 &&
    this.shadows.length == 0
  ) {
    return null;
  }
  return Drawing();
}
)");
  ExpectSameTokens(frontend::Lexer(kSource).Tokenize(), frontend::Lexer(*result).Tokenize());
  ExpectIdempotent(*result);
}

TEST(FormatterTest, WrapsLogicalInitializersAndReturnsWithContinuationIndentation) {
  constexpr std::string_view kSource =
      "func shouldDraw():bool{"
      "const visible=hasBackgroundForCurrentTheme()||hasBackdropForCurrentTheme()||"
      "(showOutline&&outlineHasNonZeroWidth())||hasVisibleShadowsInCurrentTheme();"
      "return visible&&opacityExceedsDrawingThreshold()&&hasRoomInCurrentViewport()&&"
      "shouldPaintInCurrentRenderPass();}";
  const auto result = FormatSource(kSource);
  ASSERT_TRUE(result) << frontend::DiagnosticsText(result.error());
  EXPECT_EQ(*result, R"(func shouldDraw(): bool {
  const visible =
    hasBackgroundForCurrentTheme() ||
    hasBackdropForCurrentTheme() ||
    (showOutline && outlineHasNonZeroWidth()) ||
    hasVisibleShadowsInCurrentTheme();
  return visible &&
    opacityExceedsDrawingThreshold() &&
    hasRoomInCurrentViewport() &&
    shouldPaintInCurrentRenderPass();
}
)");
  ExpectSameTokens(frontend::Lexer(kSource).Tokenize(), frontend::Lexer(*result).Tokenize());
  ExpectIdempotent(*result);
}

TEST(FormatterTest, KeepsCommentsWithLogicalOperatorsAndWrapsBeforeTheNextOperand) {
  constexpr std::string_view kSource =
      "func drawing():bool{return allowsPaintingInCurrentViewport()&& /* reason */ "
      "hasVisibleShadowsForCurrentTheme()&& // ready\nbackground!=null;}";
  const auto result = FormatSource(kSource);
  ASSERT_TRUE(result) << frontend::DiagnosticsText(result.error());
  EXPECT_EQ(*result, R"(func drawing(): bool {
  return allowsPaintingInCurrentViewport() && /* reason */
    hasVisibleShadowsForCurrentTheme() && // ready
    background != null;
}
)");
  ExpectIdempotent(*result);
}

TEST(FormatterTest, WrapsFirstLogicalOperandWhenItOverflowsAfterReturn) {
  const std::string operand(95, 'a');
  const auto result = FormatSource("func drawing():bool{return " + operand + "&&visible;}");
  ASSERT_TRUE(result) << frontend::DiagnosticsText(result.error());
  EXPECT_EQ(*result, "func drawing(): bool {\n  return\n    " + operand + " &&\n    visible;\n}\n");
  ExpectIdempotent(*result);
}

class FormattingInvariantTest : public testing::TestWithParam<std::string_view> {};

TEST_P(FormattingInvariantTest, PreservesTokensAndFormatsIdempotently) {
  const auto source = GetParam();
  const auto formatted = FormatSource(source);
  ASSERT_TRUE(formatted) << frontend::DiagnosticsText(formatted.error());
  ExpectSameTokens(frontend::Lexer(source).Tokenize(), frontend::Lexer(*formatted).Tokenize());
  ExpectIdempotent(*formatted);
}

INSTANTIATE_TEST_SUITE_P(
    ProductionSyntax,
    FormattingInvariantTest,
    testing::Values(
        "",
        "// comment only",
        "/* block only */",
        "func main():int{const a=[0x2a,0XFF,0b1010,0B01,0o52,0O07,-0x8000000000000000];"
        "return a[0]+0x2a.toString().length;}",
        "enum Mode{light,dark,}",
        "import \"math.vela\" as math; export func root(value:double):double{return "
        "math.sqrt(value);}",
        "class Counter{value:int; #step:int=1;  "
        "constructor{this.value=this.value+step;}"
        "next():int{this.value=this.value+1;return this.value;}}",
        "func main():int{const op:(int,int)=>int=(x:int,y:int):int=>{return x+y;};return "
        "op(40,2);}",
        "func main():int{switch(2){case 1:case 2:return 42;default:return 0;}}",
        "class E{message:string;}func main():void{try{throw "
        "E(message:\"x\");}catch(e:E){print(e.message);}"
        "catch{print(\"other\");}finally{print(\"done\");}}",
        "func main():int{const x:Map<int,string> =Map<int,string>();return match(x.size){"
        "42=>42,_=>0,};}",
        "func main():void{const x:int?[][]=[[40,null],[2]];print(\"${(\"${\"nested\"}\")}\");}",
        R"(func main():void{print("apostrophe ' and escaped \"quotes\"");print('${'${"nested"}'}');})",
        R"(func main():void{print('\\\'\\\\\"\u{1F600}\${notInterpolation}');})",
        "func sum(a:int,b:int,c:int,d:int,e:int,f:int,g:int,h:int,i:int,j:int):int{return "
        "a+b+c+d+e+f+g+h+i+j;}"
        "func main():int{return sum(1,2,3,4,5,6,7,8,9,10);}"));

TEST(FormatterTest, RejectsMalformedInputWithoutProducingAReplacement) {
  EXPECT_FALSE(FormatSource("func main():void{const value=;}"));
  EXPECT_FALSE(FormatSource("func main():void{print(\"bad\\q\");}"));
  EXPECT_FALSE(FormatSource("func main():void{ /* missing close"));
}

}  // namespace
}  // namespace vela::tooling
