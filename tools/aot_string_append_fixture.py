"""AOT string accumulation preserves Unicode, aliases, growth failures and native roots."""

from tools.production_string_cases import concatenate_parts


SOURCE = r'''
external func freeze(): void = 'append.freeze';
func concatenate(parts: string[]): string {
  ''' + concatenate_parts('parts') + r'''
  return result;
}
func previousPrefix(parts: string[]): string {
  let result = '';
  let previous = '';
  for (const part in parts) { previous = result; result += part; }
  return previous;
}
func compareConcatenation(): int {
  const unit = 'A\u0000中😀e\u0301';
  const count = 64;
  const parts: string[] = [];
  const expected = String();
  for (let index = 0; index < count; index++) {
    parts.push(unit);
    expected.append(unit);
  }
  const result = concatenate(parts);
  return result == expected.toString() &&
         result.length == unit.length * count &&
         concatenate([]) == '' && concatenate(['', '']) == '' &&
         previousPrefix(['a', '中', '😀']) == 'a中' ? 1 : 0;
}
export func calculate(operation: int): int {
  if (operation == 10) { return compareConcatenation(); }
  if (operation == 11) {
    const parts = ['a', '中', '😀'];
    freeze();
    return concatenate(parts).length;
  }
  const builder = String();
  if (operation >= 3) {
    if (operation == 8) { builder.append(''[operation - 8]); }
    builder.append('A\u0000Z'[operation - 4]);
    const result = builder.toString();
    const expected = operation == 4 ? 'A' : (operation == 5 ? '\u0000' : 'Z');
    return result == expected ? 1 : 0;
  }
  if (operation == 1) {
    for (let index = 0; index < 64; index++) { builder.append('a'[0]); }
    freeze();
    builder.append('b'[0]);
    return builder.toString().length;
  }
  const text = 'A\u0000中😀e\u0301\u{10FFFF}Z';
  let expected = '';
  for (let round = 0; round < 32; round++) {
    for (let index = 0; index < text.length; index++) { builder.append(text[index]); }
    expected += text;
  }
  return builder.toString() == expected ? 1 : 0;
}
'''

HOST_TESTS = r'''
extern "C" const NativeImage* STRING_APPEND_IMAGE() noexcept;

class NativeStringAppendTest : public NativeImageTest<STRING_APPEND_IMAGE, 1> {
 protected:
  void RegisterNatives() override {
    ASSERT_TRUE(isolate.RegisterNative(NativeFunction::Bind<FreezeAllocations>("append.freeze")));
  }

  void ExpectReturnedOperation(std::int64_t operation) {
    const std::array input{Integer(operation)};
    NativeExecution execution(*instance);
    NativeValue output;
    ASSERT_EQ(Execute(STRING_APPEND_ENTRY, execution, input, output), ExecutionStatus::Returned);
    EXPECT_EQ(output.kind, NativeValueKind::Integer);
    EXPECT_EQ(std::bit_cast<std::int64_t>(output.payload), 1);
    EXPECT_EQ(execution.current_frame(), nullptr);
    EXPECT_EQ(*isolate.heap().native_stack_roots_head(), nullptr);
  }

  void ExpectOutOfMemoryOperation(std::int64_t operation) {
    NativeExecution execution(*instance);
    ExpectOutOfMemoryAndRetry(STRING_APPEND_ENTRY, execution, operation, 1);
  }
};

TEST_F(NativeStringAppendTest, IndexedUnicodeCrossesGrowthBoundariesUnderGc) {
  ExpectReturnedOperation(0);
}

TEST_F(NativeStringAppendTest, FailedAsciiGrowthReleasesRootsAndAllowsTheNextInvocation) {
  ExpectOutOfMemoryOperation(1);
}

TEST_F(NativeStringAppendTest, PrivateConcatenationKeepsBytesLengthsAndObservedPrefixes) {
  ExpectReturnedOperation(10);
}

TEST_F(NativeStringAppendTest, PrivateConcatenationReportsAllocationFailureAndReleasesRoots) {
  ExpectOutOfMemoryOperation(11);
}

TEST_F(NativeStringAppendTest, LiteralAsciiPreservesNullBytesAndDynamicIndexFailures) {
  for (const auto operation : {4, 5, 6}) {
    SCOPED_TRACE(operation);
    ExpectReturnedOperation(operation);
  }
  for (const auto operation : {3, 7, 8}) {
    NativeExecution execution(*instance);
    const std::array input{Integer(operation)};
    NativeValue output;
    EXPECT_EQ(Execute(STRING_APPEND_ENTRY, execution, input, output),
              ExecutionStatus::IndexOutOfBounds);
    EXPECT_EQ(execution.current_frame(), nullptr);
    EXPECT_EQ(*isolate.heap().native_stack_roots_head(), nullptr);
  }
}
'''
