#include "compiler/ir/analysis.h"

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <memory>
#include <numeric>
#include <vector>

#include <gtest/gtest.h>

#include "base/builtin.h"
#include "base/byte_access.h"
#include "compiler/frontend/typing/semantic_model.h"
#include "compiler/ir/ir.h"
#include "compiler/ir/optimizer.h"

namespace vela::ir {
namespace {

TEST(AnalysisTest, BuiltinForwardingWrappersDistinguishReturnedAndDiscardedValues) {
  using Kind = frontend::TypeDescriptor::Kind;
  Function function;
  function.parameter_count = 1;
  function.return_type = {.kind = Kind::String, .name = "string"};
  function.instructions = {
      {
          .opcode = Opcode::BuiltinCall,
          .dst = 1,
          .lhs = 0,
          .index = static_cast<std::uint32_t>(Builtin::JsonStringify),
          .location = {},
      },
      {.opcode = Opcode::Return, .dst = 1, .location = {}},
  };
  EXPECT_TRUE(IsBuiltinForwardingWrapper(function, Builtin::JsonStringify));
  function.return_type = {.kind = Kind::Void, .name = "void"};
  function.instructions.back().dst = 0;
  EXPECT_FALSE(IsBuiltinForwardingWrapper(function, Builtin::JsonStringify));
  function.instructions.front().index = static_cast<std::uint32_t>(Builtin::ReactiveUpdate);
  EXPECT_TRUE(IsBuiltinForwardingWrapper(function, Builtin::ReactiveUpdate));
  function.is_async = true;
  EXPECT_FALSE(IsBuiltinForwardingWrapper(function, Builtin::ReactiveUpdate));
}

TEST(AnalysisTest, NullaryDoubleForwardersTrackMoveSnapshotsAcrossParameterWrites) {
  using Kind = frontend::TypeDescriptor::Kind;
  Function function;
  function.parameter_count = 2;
  function.return_type = {.kind = Kind::Double, .name = "double"};
  function.signature.emplace().hidden_parameters = 1;
  function.value_types = {
      {.kind = Kind::Function, .name = "() => double"},
      {.kind = Kind::Function, .name = "() => double"},
      {.kind = Kind::Function, .name = "() => double"},
      function.return_type,
      function.return_type,
  };
  function.register_count = static_cast<RegisterId>(function.value_types.size());
  function.instructions = {
      {.opcode = Opcode::Move, .dst = 2, .lhs = 1, .location = {}},
      {.opcode = Opcode::Move, .dst = 1, .lhs = 0, .location = {}},
      {.opcode = Opcode::CallIndirect, .dst = 3, .rhs = 2, .location = {}},
      {.opcode = Opcode::Move, .dst = 4, .lhs = 3, .location = {}},
      {.opcode = Opcode::Return, .dst = 4, .location = {}},
  };
  EXPECT_TRUE(IsNullaryDoubleParameterForwarder(function));
  function.instructions.front().lhs = 0;
  EXPECT_FALSE(IsNullaryDoubleParameterForwarder(function));
  function.instructions.front().lhs = 1;
  function.instructions[3] = function.instructions[2];
  EXPECT_FALSE(IsNullaryDoubleParameterForwarder(function));
}

TEST(AnalysisTest, ArrayClearMutatesWithoutCollectingOnSuccess) {
  const Function function;
  const Instruction instruction{
      .opcode = Opcode::BuiltinCall,
      .dst = 1,
      .lhs = 0,
      .index = static_cast<std::uint32_t>(Builtin::ArrayClear),
      .location = {},
  };
  const auto effects = AnalyzeEffects(function, instruction);
  EXPECT_TRUE(effects.may_fail);
  EXPECT_TRUE(effects.reads_state);
  EXPECT_TRUE(effects.writes_state);
  EXPECT_FALSE(effects.MayCollectOnSuccess());
  EXPECT_FALSE(effects.may_suspend);
}

TEST(AnalysisTest, ByteStorageAccessKeepsFailureAndMutationWithoutSuccessfulCollection) {
  Function function;
  constexpr RegisterId kResult = 4;
  function.register_count = kResult + 1;
  function.value_types.resize(function.register_count);
  for (auto index = static_cast<std::uint32_t>(Builtin::NewByteArray);
       index <= static_cast<std::uint32_t>(Builtin::ByteDataSetFloat64); ++index) {
    const auto builtin = static_cast<Builtin>(index);
    if (!IsByteStorageAccess(builtin)) {
      continue;
    }
    const Instruction instruction{
        .opcode = Opcode::BuiltinCall,
        .dst = kResult,
        .lhs = 0,
        .index = index,
        .location = {},
    };
    const auto effects = AnalyzeEffects(function, instruction);
    const auto* access = FindByteAccess(builtin);
    EXPECT_TRUE(effects.may_fail);
    EXPECT_TRUE(effects.reads_state);
    EXPECT_FALSE(effects.MayCollectOnSuccess());
    EXPECT_FALSE(effects.may_suspend);
    EXPECT_EQ(effects.writes_state, builtin == Builtin::ByteArraySetIndex ||
                                        (access != nullptr && builtin == access->set));
  }
  const Instruction allocate{
      .opcode = Opcode::BuiltinCall,
      .dst = kResult,
      .lhs = 0,
      .index = static_cast<std::uint32_t>(Builtin::NewByteArray),
      .location = {},
  };
  EXPECT_TRUE(AnalyzeEffects(function, allocate).MayCollectOnSuccess());
}

TEST(AnalysisTest, StructCollectionQueriesAndDeletionBorrowFieldsWhileInsertionBoxes) {
  Function function;
  function.register_count = 4;
  function.value_types.resize(function.register_count);
  function.value_types[1].value_layout = std::make_shared<frontend::StructLayout>();
  for (const auto builtin :
       {Builtin::CollectionHas, Builtin::MapGet, Builtin::CollectionDelete, Builtin::MapSet}) {
    const Instruction instruction{
        .opcode = Opcode::BuiltinCall,
        .dst = 3,
        .lhs = 0,
        .index = static_cast<std::uint32_t>(builtin),
        .location = {},
    };
    const auto borrowed = builtin != Builtin::MapSet;
    EXPECT_EQ(HasBorrowedCollectionKey(function, instruction), borrowed);
    const auto effects = AnalyzeEffects(function, instruction);
    EXPECT_EQ(effects.MayCollectOnSuccess(), !borrowed);
    EXPECT_TRUE(effects.may_fail);
    EXPECT_TRUE(effects.reads_state);
    if (builtin == Builtin::CollectionDelete) {
      EXPECT_TRUE(effects.writes_state);
      function.value_types[1].nullable = true;
      EXPECT_FALSE(HasBorrowedCollectionKey(function, instruction));
      function.value_types[1].nullable = false;
    }
  }
  const Function untyped;
  EXPECT_FALSE(HasBorrowedCollectionKey(
      untyped, {.opcode = Opcode::BuiltinCall,
                .index = static_cast<std::uint32_t>(Builtin::CollectionHas),
                .location = {}}));
}

TEST(AnalysisTest, ReachabilityHandlesEmptyGraphsCyclesAndUnreachablePredecessors) {
  EXPECT_TRUE(FindReachableBlocks({}).empty());
  FlowGraph graph{
      .blocks =
          {
              {.successors = {1}, .predecessors = {1}},
              {.successors = {0}, .predecessors = {0, 2}},
              {.successors = {1}, .predecessors = {}},
              {.successors = {}, .predecessors = {}},
          },
      .instruction_blocks = {},
  };
  EXPECT_EQ(FindReachableBlocks(graph), (std::vector<std::uint8_t>{1, 1, 0, 0}));
}

TEST(AnalysisTest, RegisterOriginsRejectOverwrittenParametersAndUnanchoredMoveCycles) {
  constexpr RegisterId kOverwrittenAlias = 5;
  constexpr RegisterId kCycleLeft = 6;
  constexpr RegisterId kCycleRight = 7;
  Function function;
  function.parameter_count = 2;
  function.register_count = kCycleRight + 1;
  function.instructions = {
      {.opcode = Opcode::Move, .dst = 2, .lhs = 3, .location = {}},
      {.opcode = Opcode::LoadInt, .dst = 3, .location = {}},
      {.opcode = Opcode::Move, .dst = 4, .lhs = 0, .location = {}},
      {.opcode = Opcode::LoadInt, .dst = 1, .location = {}},
      {.opcode = Opcode::Move, .dst = kOverwrittenAlias, .lhs = 1, .location = {}},
      {.opcode = Opcode::Move, .dst = kCycleLeft, .lhs = kCycleRight, .location = {}},
      {.opcode = Opcode::Move, .dst = kCycleRight, .lhs = kCycleLeft, .location = {}},
  };
  const auto accesses = AnalyzeRegisterAccesses(function, {});
  const auto flow = AnalyzeRegisterFlow(function, accesses);
  const auto& definitions = flow.definitions;
  EXPECT_EQ(definitions[0].count, 1U);
  EXPECT_FALSE(definitions[0].last);
  EXPECT_EQ(definitions[1].count, 2U);
  EXPECT_EQ(definitions[1].first, 3U);
  EXPECT_EQ(definitions[1].last, 3U);
  const auto& origins = flow.origins;
  EXPECT_EQ(origins[2], 3U);
  EXPECT_EQ(origins[4], 0U);
  EXPECT_FALSE(origins[kOverwrittenAlias]);
  EXPECT_FALSE(origins[kCycleLeft]);
  EXPECT_FALSE(origins[kCycleRight]);
  EXPECT_EQ(flow.OriginDefinition(2), 1U);
  EXPECT_FALSE(flow.OriginDefinition(4));
  EXPECT_FALSE(flow.OriginDefinition(kOverwrittenAlias));
  EXPECT_FALSE(flow.OriginDefinition(kCycleLeft));
}

TEST(AnalysisTest, LateOptimizationPreservesCanonicalErrorAndHandlerOrigins) {
  constexpr std::uint32_t kHandlerTarget = 5;
  constexpr std::int64_t kUnusedConstant = 20;
  constexpr std::size_t kOriginBase = 100;
  Function function;
  function.parameter_count = 2;
  function.register_count = 4;
  function.handlers = {{.target = kHandlerTarget}};
  function.instructions = {
      {.opcode = Opcode::LoadInt, .dst = 2, .immediate = 0, .location = {}},
      {.opcode = Opcode::Jump, .index = 2, .location = {}},
      {.opcode = Opcode::LoadInt, .dst = 2, .immediate = kUnusedConstant, .location = {}},
      {.opcode = Opcode::AddInt, .dst = 3, .lhs = 0, .rhs = 1, .location = {}, .handler = 0},
      {.opcode = Opcode::Return, .dst = 3, .location = {}},
      {.opcode = Opcode::Catch, .dst = 2, .location = {}},
      {.opcode = Opcode::Return, .dst = 0, .location = {}},
  };
  std::vector<std::size_t> origins(function.instructions.size());
  std::ranges::iota(origins, kOriginBase);
  Optimize(function, {}, &origins);
  ASSERT_EQ(origins.size(), function.instructions.size());
  const auto addition =
      std::ranges::find(function.instructions, Opcode::AddInt, &Instruction::opcode);
  ASSERT_NE(addition, function.instructions.end());
  const auto position = static_cast<std::size_t>(addition - function.instructions.begin());
  EXPECT_EQ(origins.at(position), kOriginBase + 3);
  const auto handler = addition->handler;
  if (!handler) {
    FAIL() << "missing exception handler";
  }
  const auto target = function.handlers.at(*handler).target;
  EXPECT_EQ(function.instructions.at(target).opcode, Opcode::Catch);
  EXPECT_EQ(origins.at(target), kOriginBase + kHandlerTarget);
}

TEST(AnalysisTest, InvalidIntegerConstantsKeepTheirOperationsAndExceptionEdges) {
  constexpr auto kMinimum = std::numeric_limits<std::int64_t>::min();
  constexpr auto kMaximum = std::numeric_limits<std::int64_t>::max();
  struct Case final {
    Opcode opcode;
    std::int64_t left;
    std::int64_t right;
  };
  constexpr std::array<Case, 6> kCases = {
      {
          {.opcode = Opcode::AddInt, .left = kMaximum, .right = 1},
          {.opcode = Opcode::SubInt, .left = kMinimum, .right = 1},
          {.opcode = Opcode::MulInt, .left = kMaximum, .right = 2},
          {.opcode = Opcode::DivInt, .left = kMinimum, .right = -1},
          {.opcode = Opcode::DivInt, .left = 42, .right = 0},
          {.opcode = Opcode::NegInt, .left = kMinimum, .right = 0},
      },
  };
  for (const auto& scenario : kCases) {
    SCOPED_TRACE(static_cast<int>(scenario.opcode));
    Function function;
    function.register_count = 4;
    function.handlers = {{.target = 4}};
    function.instructions = {
        {.opcode = Opcode::LoadInt, .dst = 0, .immediate = scenario.left, .location = {}},
        {.opcode = Opcode::LoadInt, .dst = 1, .immediate = scenario.right, .location = {}},
        {.opcode = scenario.opcode, .dst = 2, .lhs = 0, .rhs = 1, .location = {}, .handler = 0},
        {.opcode = Opcode::Return, .dst = 2, .location = {}},
        {.opcode = Opcode::Catch, .dst = 3, .location = {}},
        {.opcode = Opcode::Return, .dst = 0, .location = {}},
    };
    Optimize(function, {});
    EXPECT_TRUE(std::ranges::any_of(function.instructions, [&](const auto& instruction) {
      return instruction.opcode == scenario.opcode && instruction.handler.has_value();
    }));
    EXPECT_FALSE(function.handlers.empty());
  }
}

TEST(AnalysisTest, FailureKeepsPreviousDestinationAliveForTheHandler) {
  Function function;
  function.parameter_count = 2;
  function.register_count = 3;
  function.handlers = {{.target = 4}};
  function.instructions = {
      {.opcode = Opcode::LoadString, .dst = 0, .location = {}},
      {.opcode = Opcode::Jump, .index = 2, .location = {}},
      {.opcode = Opcode::CheckedCast, .dst = 0, .lhs = 1, .location = {}, .handler = 0},
      {.opcode = Opcode::Return, .dst = 0, .location = {}},
      {.opcode = Opcode::Catch, .dst = 2, .location = {}},
      {.opcode = Opcode::Return, .dst = 0, .location = {}},
  };
  const auto graph = BuildFlowGraph(function);
  const auto liveness = AnalyzeLiveness(function, graph, {});
  const auto& before_cast = liveness.at(graph.instruction_blocks.at(2)).live_in;
  EXPECT_TRUE(before_cast.Has(0));
  EXPECT_TRUE(before_cast.Has(1));

  Optimize(function, {});
  EXPECT_TRUE(std::ranges::any_of(function.instructions, [](const auto& instruction) {
    return instruction.opcode == Opcode::LoadString;
  }));
}

TEST(AnalysisTest, SuccessfulOverwriteDoesNotKeepThePreviousDestinationAlive) {
  Function function;
  function.parameter_count = 2;
  function.register_count = 2;
  function.instructions = {
      {.opcode = Opcode::LoadString, .dst = 0, .location = {}},
      {.opcode = Opcode::CheckedCast, .dst = 0, .lhs = 1, .location = {}},
      {.opcode = Opcode::Return, .dst = 0, .location = {}},
  };
  Optimize(function, {});
  EXPECT_FALSE(std::ranges::any_of(function.instructions, [](const auto& instruction) {
    return instruction.opcode == Opcode::LoadString;
  }));
}

TEST(AnalysisTest, CopyRemovalAndConstantBranchesShareStableInstructionPositions) {
  constexpr std::int64_t kResult = 42;
  constexpr std::uint32_t kFalseTarget = 6;
  Function function;
  function.register_count = 3;
  function.instructions = {
      {.opcode = Opcode::LoadInt, .dst = 0, .immediate = kResult, .location = {}},
      {.opcode = Opcode::Move, .dst = 1, .lhs = 0, .location = {}},
      {.opcode = Opcode::Move, .dst = 1, .lhs = 0, .location = {}},
      {.opcode = Opcode::LoadBool, .dst = 2, .immediate = 1, .location = {}},
      {.opcode = Opcode::JumpIfFalse, .lhs = 2, .index = kFalseTarget, .location = {}},
      {.opcode = Opcode::Return, .dst = 1, .location = {}},
      {.opcode = Opcode::LoadInt, .dst = 1, .location = {}},
      {.opcode = Opcode::Return, .dst = 1, .location = {}},
  };
  Optimize(function, {});
  ASSERT_EQ(function.instructions.size(), 2U);
  EXPECT_EQ(function.instructions.front().opcode, Opcode::LoadInt);
  EXPECT_EQ(function.instructions.front().immediate, 42);
  EXPECT_EQ(function.instructions.back().opcode, Opcode::Return);
  EXPECT_EQ(function.instructions.back().dst, function.instructions.front().dst);
}

TEST(AnalysisTest, ConstantEvaluationEliminatesPrivateEmptySnapshotsAndZeroTripLoops) {
  constexpr RegisterId kCondition = 5;
  constexpr std::uint32_t kLoopHeader = 7;
  constexpr std::uint32_t kLoopExit = 12;
  constexpr std::size_t kFirstOrigin = 100;
  constexpr std::int64_t kResult = 42;
  Function function;
  function.register_count = kCondition + 1;
  function.value_types.resize(function.register_count);
  function.value_types[0].kind = frontend::TypeDescriptor::Kind::Map;
  function.value_types[1].kind = frontend::TypeDescriptor::Kind::Array;
  function.instructions = {
      {.opcode = Opcode::NewCollection, .dst = 0, .location = {}},
      {
          .opcode = Opcode::BuiltinCall,
          .dst = 2,
          .lhs = 0,
          .index = static_cast<std::uint32_t>(Builtin::CollectionSize),
          .location = {},
      },
      {.opcode = Opcode::NewDynamicArray, .dst = 1, .lhs = 2, .location = {}},
      {
          .opcode = Opcode::BuiltinCall,
          .dst = 1,
          .lhs = 0,
          .index = static_cast<std::uint32_t>(Builtin::CollectionValues),
          .location = {},
      },
      {.opcode = Opcode::LoadInt, .dst = 3, .location = {}},
      {
          .opcode = Opcode::BuiltinCall,
          .dst = 4,
          .lhs = 1,
          .index = static_cast<std::uint32_t>(Builtin::ArrayLength),
          .location = {},
      },
      {.opcode = Opcode::Jump, .index = kLoopHeader, .location = {}},
      {.opcode = Opcode::LessInt, .dst = kCondition, .lhs = 3, .rhs = 4, .location = {}},
      {.opcode = Opcode::JumpIfFalse, .lhs = kCondition, .index = kLoopExit, .location = {}},
      {.opcode = Opcode::GetIndex, .dst = 2, .lhs = 1, .rhs = 3, .location = {}},
      {.opcode = Opcode::AddInt, .dst = 3, .lhs = 3, .rhs = 2, .location = {}},
      {.opcode = Opcode::Jump, .index = kLoopHeader, .location = {}},
      {.opcode = Opcode::LoadInt, .dst = 2, .immediate = kResult, .location = {}},
      {.opcode = Opcode::Return, .dst = 2, .location = {}},
  };
  std::vector<std::size_t> origins(function.instructions.size());
  std::ranges::iota(origins, kFirstOrigin);
  Optimize(function, {}, &origins);
  ASSERT_EQ(function.instructions.size(), 2U);
  EXPECT_EQ(function.instructions[0].opcode, Opcode::LoadInt);
  EXPECT_EQ(function.instructions[0].immediate, kResult);
  EXPECT_EQ(function.instructions[1].opcode, Opcode::Return);
  EXPECT_EQ(origins, std::vector<std::size_t>(2, kFirstOrigin + kLoopExit + 1));
}

TEST(AnalysisTest, ConstantEvaluationRetainsEscapesMutationsUnknownCallsAndIntegerFailures) {
  constexpr RegisterId kRegisterCount = 5;
  constexpr std::int64_t kStoredValue = 42;
  for (const auto operation : {
           Opcode::Return,
           Opcode::SetGlobal,
           Opcode::BuiltinCall,
           Opcode::CallIndirect,
           Opcode::DivInt,
       }) {
    SCOPED_TRACE(static_cast<int>(operation));
    Function function;
    function.register_count = kRegisterCount;
    function.value_types.resize(function.register_count);
    function.value_types[0].kind = frontend::TypeDescriptor::Kind::Map;
    function.instructions = {
        {.opcode = Opcode::NewCollection, .dst = 0, .location = {}},
        {.opcode = Opcode::LoadInt, .dst = 1, .immediate = kStoredValue, .location = {}},
        {.opcode = Opcode::LoadInt, .dst = 2, .location = {}},
        {
            .opcode = operation,
            .dst = 0,
            .lhs = 0,
            .rhs = 1,
            .index = static_cast<std::uint32_t>(Builtin::MapSet),
            .location = {},
        },
        {.opcode = Opcode::Return, .dst = 1, .location = {}},
    };
    if (operation == Opcode::CallIndirect) {
      function.instructions[3].index = 0;
    } else if (operation == Opcode::DivInt) {
      function.instructions[3].dst = 3;
      function.instructions[3].lhs = 1;
      function.instructions[3].rhs = 2;
    }
    Optimize(function, {});
    EXPECT_TRUE(std::ranges::any_of(function.instructions, [&](const auto& instruction) {
      return instruction.opcode == operation;
    }));
    EXPECT_TRUE(std::ranges::any_of(function.instructions, [](const auto& instruction) {
      return instruction.opcode == Opcode::NewCollection;
    }));
  }
}

TEST(AnalysisTest, ConstantEvaluationPreservesExecutedBoundedLoopsForSourceObservation) {
  constexpr std::uint32_t kWhileLoopExit = 7;
  for (const auto conditional_backedge : {false, true}) {
    SCOPED_TRACE(conditional_backedge);
    Function function;
    function.register_count = 4;
    function.instructions = {
        {.opcode = Opcode::LoadInt, .dst = 0, .location = {}},
        {.opcode = Opcode::LoadInt, .dst = 1, .immediate = 1, .location = {}},
        {.opcode = Opcode::LoadInt, .dst = 2, .immediate = 3, .location = {}},
    };
    if (conditional_backedge) {
      function.instructions.insert(
          function.instructions.end(),
          {
              {.opcode = Opcode::AddInt, .dst = 0, .lhs = 0, .rhs = 1, .location = {}},
              {.opcode = Opcode::LessInt, .dst = 3, .lhs = 2, .rhs = 0, .location = {}},
              {.opcode = Opcode::JumpIfFalse, .lhs = 3, .index = 3, .location = {}},
              {.opcode = Opcode::Return, .dst = 0, .location = {}},
          });
    } else {
      function.instructions.insert(
          function.instructions.end(),
          {
              {.opcode = Opcode::LessInt, .dst = 3, .lhs = 0, .rhs = 2, .location = {}},
              {.opcode = Opcode::JumpIfFalse, .lhs = 3, .index = kWhileLoopExit, .location = {}},
              {.opcode = Opcode::AddInt, .dst = 0, .lhs = 0, .rhs = 1, .location = {}},
              {.opcode = Opcode::Jump, .index = 3, .location = {}},
              {.opcode = Opcode::Return, .dst = 0, .location = {}},
          });
    }
    Optimize(function, {});
    EXPECT_TRUE(std::ranges::any_of(function.instructions, [](const auto& instruction) {
      return instruction.opcode == Opcode::AddInt;
    }));
  }
}

TEST(AnalysisTest, ConstantEvaluationDoesNotExecuteUnboundedLoopsDuringCompilation) {
  Function function;
  function.instructions = {{.opcode = Opcode::Jump, .location = {}}};
  Optimize(function, {});
  ASSERT_EQ(function.instructions.size(), 1U);
  EXPECT_EQ(function.instructions.front().opcode, Opcode::Jump);
  EXPECT_EQ(function.instructions.front().index, 0U);
}

TEST(AnalysisTest, AwaitHasASeparateResumeBlockWithoutAnExceptionHandler) {
  Function function;
  function.is_async = true;
  function.parameter_count = 1;
  function.register_count = 2;
  function.instructions = {
      {.opcode = Opcode::Await, .dst = 1, .lhs = 0, .location = {}},
      {.opcode = Opcode::Return, .dst = 1, .location = {}},
  };
  const auto graph = BuildFlowGraph(function);
  ASSERT_EQ(graph.blocks.size(), 2U);
  EXPECT_EQ(graph.blocks.front().end, 1U);
  ASSERT_EQ(graph.blocks.front().successors.size(), 1U);
  EXPECT_EQ(graph.blocks.front().successors.front(), 1U);
  const auto liveness = AnalyzeLiveness(function, graph, {});
  EXPECT_TRUE(liveness.front().live_in.Has(0));
  EXPECT_FALSE(liveness.front().live_in.Has(1));
  EXPECT_TRUE(liveness.front().live_out.Has(1));
}

TEST(AnalysisTest, NormalAndExceptionalEdgesRemainDistinctWhenTheyShareATarget) {
  Function function;
  function.register_count = 2;
  function.handlers = {{.target = 1}};
  function.instructions = {
      {.opcode = Opcode::CheckedCast, .dst = 0, .lhs = 1, .location = {}, .handler = 0},
      {.opcode = Opcode::Return, .dst = 0, .location = {}},
  };
  const auto graph = BuildFlowGraph(function);
  ASSERT_EQ(graph.blocks.size(), 2U);
  const auto& first = graph.blocks.front();
  EXPECT_EQ(first.successors, (std::vector<std::size_t>{1, 1}));
  ASSERT_EQ(first.NormalSuccessors().size(), 1U);
  EXPECT_EQ(first.NormalSuccessors().front(), 1U);

  function.instructions.front() = {
      .opcode = Opcode::CallIndirect,
      .rhs = 1,
      .location = {},
      .handler = 0,
      .no_normal_return = true,
  };
  const auto terminated = BuildFlowGraph(function);
  ASSERT_EQ(terminated.blocks.size(), 2U);
  EXPECT_EQ(terminated.blocks.front().successors, (std::vector<std::size_t>{1}));
  EXPECT_TRUE(terminated.blocks.front().NormalSuccessors().empty());
}

TEST(AnalysisTest, AnUnreachableFinalizerDoesNotLeaveExceptionTargetsPastTheCode) {
  constexpr std::int64_t kUnreachableResult = 42;
  Function function;
  function.register_count = 2;
  function.handlers = {{.target = 3}};
  function.instructions = {
      {.opcode = Opcode::LoadBool, .dst = 0, .immediate = 1, .location = {}, .handler = 0},
      {.opcode = Opcode::JumpIfFalse, .lhs = 0, .index = 3, .location = {}, .handler = 0},
      {.opcode = Opcode::Jump, .index = 0, .location = {}, .handler = 0},
      {.opcode = Opcode::LoadInt, .dst = 1, .immediate = kUnreachableResult, .location = {}},
      {.opcode = Opcode::Print, .dst = 1, .location = {}},
      {.opcode = Opcode::Return, .dst = 1, .location = {}},
  };
  Optimize(function, {});
  EXPECT_TRUE(function.handlers.empty());
  EXPECT_FALSE(std::ranges::any_of(function.instructions, [](const auto& instruction) {
    return instruction.handler.has_value() || instruction.opcode == Opcode::Print;
  }));
}

TEST(AnalysisTest, ReturnCompletionRetainsItsExceptionHandler) {
  Function function;
  function.is_async = true;
  function.register_count = 2;
  function.handlers = {{.target = 2}};
  function.instructions = {
      {.opcode = Opcode::LoadInt, .dst = 0, .immediate = 1, .location = {}},
      {.opcode = Opcode::Return, .dst = 0, .location = {}, .handler = 0},
      {.opcode = Opcode::Catch, .dst = 1, .location = {}},
      {.opcode = Opcode::Return, .dst = 1, .location = {}},
  };
  Optimize(function, {});
  EXPECT_TRUE(std::ranges::any_of(function.instructions, [](const auto& instruction) {
    return instruction.opcode == Opcode::Catch;
  }));
}

TEST(AnalysisTest, PropagatesLoopAndExceptionLivenessAcrossBitsetWords) {
  constexpr RegisterId kWordBits = std::numeric_limits<std::uint64_t>::digits;
  constexpr auto kPreviousWord = kWordBits - 1;
  constexpr auto kDistantWord = kWordBits * 4;
  constexpr auto kResult = kDistantWord + 1;
  constexpr auto kCaught = kWordBits + 1;
  constexpr std::uint32_t kNormalExit = 5;
  constexpr std::uint32_t kExceptionTarget = kNormalExit + 1;
  Function function;
  function.register_count = kResult + 1;
  function.handlers = {{.target = kExceptionTarget}};
  function.instructions = {
      {.opcode = Opcode::Jump, .index = 1, .location = {}},
      {.opcode = Opcode::JumpIfFalse, .lhs = kWordBits, .index = kNormalExit, .location = {}},
      {
          .opcode = Opcode::CheckedCast,
          .dst = kResult,
          .lhs = kPreviousWord,
          .location = {},
          .handler = 0,
      },
      {.opcode = Opcode::Move, .dst = kPreviousWord, .lhs = kDistantWord, .location = {}},
      {.opcode = Opcode::Jump, .index = 1, .location = {}},
      {.opcode = Opcode::Return, .dst = kResult, .location = {}},
      {.opcode = Opcode::Catch, .dst = kCaught, .location = {}},
      {.opcode = Opcode::Return, .dst = kResult, .location = {}},
  };
  const auto graph = BuildFlowGraph(function);
  const auto live = AnalyzeLiveness(function, graph, {});
  std::vector<RegisterId> entry;
  live.front().live_in.ForEach([&](RegisterId reg) { entry.push_back(reg); });
  EXPECT_EQ(entry, (std::vector<RegisterId>{kPreviousWord, kWordBits, kDistantWord, kResult}));
  const auto& before_cast = live.at(graph.instruction_blocks.at(2)).live_in;
  EXPECT_TRUE(before_cast.Has(kPreviousWord));
  EXPECT_TRUE(before_cast.Has(kResult));
  EXPECT_FALSE(before_cast.Has(kCaught));
}

TEST(AnalysisTest, ExceptionalTransferKillsOnlyDefinitionsCompletedBeforeFailure) {
  constexpr std::uint32_t kRegisterCount = 5;
  constexpr std::int64_t kBeforeCast = 42;
  Function function;
  function.register_count = kRegisterCount;
  function.handlers = {{.target = 4}};
  function.instructions = {
      {.opcode = Opcode::LoadInt, .dst = 0, .immediate = kBeforeCast, .location = {}, .handler = 0},
      {.opcode = Opcode::Move, .dst = 1, .lhs = 2, .location = {}, .handler = 0},
      {.opcode = Opcode::CheckedCast, .dst = 0, .lhs = 3, .location = {}, .handler = 0},
      {.opcode = Opcode::Return, .dst = 0, .location = {}},
      {.opcode = Opcode::Catch, .dst = 4, .location = {}},
      {.opcode = Opcode::Return, .dst = 0, .location = {}},
  };
  const auto graph = BuildFlowGraph(function);
  ASSERT_EQ(graph.blocks.front().end, 3U);
  const auto all = AnalyzeLiveness(function, graph, {});
  EXPECT_FALSE(all.front().live_in.Has(0));
  EXPECT_TRUE(all.front().live_in.Has(2));
  EXPECT_TRUE(all.front().live_in.Has(3));
  const auto necessary = AnalyzeNecessaryLiveness(function, graph, {});
  EXPECT_EQ(necessary, (std::vector<std::uint8_t>{1, 0, 1, 1, 1, 1}));
}

TEST(AnalysisTest, NecessaryInstructionsBecomeLiveThroughLoopSuccessors) {
  Function function;
  function.register_count = 4;
  function.instructions = {
      {.opcode = Opcode::Move, .dst = 1, .lhs = 2, .location = {}},
      {.opcode = Opcode::Move, .dst = 3, .lhs = 2, .location = {}},
      {.opcode = Opcode::JumpIfFalse, .lhs = 0, .index = 0, .location = {}},
      {.opcode = Opcode::Return, .dst = 1, .location = {}},
  };
  const auto graph = BuildFlowGraph(function);
  const auto necessary = AnalyzeNecessaryLiveness(function, graph, {});
  EXPECT_EQ(necessary, (std::vector<std::uint8_t>{1, 0, 1, 1}));
}

TEST(AnalysisTest, UniformRequirementsMatchPerInstructionUsesAcrossOverwritesAndLoops) {
  Function function;
  function.register_count = 3;
  function.instructions = {
      {.opcode = Opcode::LoadInt, .dst = 1, .location = {}},
      {.opcode = Opcode::Move, .dst = 2, .lhs = 1, .location = {}},
      {.opcode = Opcode::JumpIfFalse, .lhs = 0, .index = 0, .location = {}},
      {.opcode = Opcode::Return, .dst = 2, .location = {}},
  };
  const std::vector<RegisterId> uniform{1, 2};
  const std::vector<std::vector<RegisterId>> required(function.instructions.size(), uniform);
  const auto graph = BuildFlowGraph(function);
  const auto explicit_uses = AnalyzeLiveness(function, graph, {}, required);
  const auto uniform_uses = AnalyzeLiveness(function, graph, {}, {}, uniform);
  ASSERT_EQ(uniform_uses.size(), explicit_uses.size());
  for (std::size_t index = 0; index < uniform_uses.size(); ++index) {
    EXPECT_EQ(uniform_uses[index].live_in, explicit_uses[index].live_in);
    EXPECT_EQ(uniform_uses[index].live_out, explicit_uses[index].live_out);
  }
  EXPECT_TRUE(uniform_uses.front().live_in.Has(1));
  EXPECT_TRUE(uniform_uses.front().live_in.Has(2));
}

TEST(AnalysisTest, RecoveryUsesKeepThePreviousDefinitionAliveAtAnOverwrite) {
  Function function;
  function.parameter_count = 1;
  function.register_count = 2;
  function.instructions = {
      {.opcode = Opcode::LoadString, .dst = 1, .location = {}},
      {.opcode = Opcode::Jump, .index = 2, .location = {}},
      {.opcode = Opcode::CheckedCast, .dst = 1, .lhs = 0, .location = {}},
      {.opcode = Opcode::Return, .dst = 1, .location = {}},
  };
  std::vector<std::vector<RegisterId>> required(function.instructions.size());
  required.at(2) = {1};
  const auto graph = BuildFlowGraph(function);
  const auto normal = AnalyzeLiveness(function, graph, {});
  const auto recovery = AnalyzeLiveness(function, graph, {}, required);
  const auto block = graph.instruction_blocks.at(2);
  EXPECT_FALSE(normal.at(block).live_in.Has(1));
  EXPECT_TRUE(recovery.at(block).live_in.Has(1));
  RegisterSet live(function.register_count);
  live.Insert(1);
  const auto& instruction = function.instructions.at(2);
  TransferLiveness(function, graph, recovery, instruction, AnalyzeRegisters(instruction, {}), live,
                   {.at_instruction = required.at(2), .uniform = {}});
  EXPECT_TRUE(live.Has(0));
  EXPECT_TRUE(live.Has(1));
}

}  // namespace
}  // namespace vela::ir
