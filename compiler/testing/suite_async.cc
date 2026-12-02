#include "base/execution_status.h"
#include "compiler/frontend/builtins/test_operation.h"
#include "compiler/testing/result.h"
#include "compiler/testing/suite.h"

#include <algorithm>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <expected>
#include <functional>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <utility>
#include <vector>

#include "runtime/async/execution_context.h"
#include "runtime/async/future.h"
#include "runtime/heap/heap.h"
#include "runtime/native/native_execution.h"
#include "runtime/value/value.h"

namespace vela::testing {

namespace {

enum class PumpResult : std::uint8_t { Boundary, Idle };

PumpResult PumpToBoundary(runtime::FutureScheduler& scheduler,
                          const std::function<bool()>& pending,
                          std::optional<std::chrono::milliseconds> interval) {
  bool alarm = false;
  std::optional<runtime::Timer> timer;
  if (interval) {
    timer = scheduler.After(*interval, [&alarm] { alarm = true; });
  }
  auto result = PumpResult::Boundary;
  while (pending() && !alarm) {
    if (scheduler.PumpOne(runtime::FuturePumpMode::WaitForHost) == runtime::FuturePumpStep::Idle) {
      result = PumpResult::Idle;
      break;
    }
  }
  if (timer) {
    timer->Cancel();
  }
  return result;
}

}  // namespace

bool Suite::IsCleanupPhase(TestPhase phase) {
  return phase == TestPhase::DynamicTearDown || phase == TestPhase::TearDown ||
         phase == TestPhase::TearDownAll;
}

Suite::WaitStatus Suite::WaitUntil(Node& scope,
                                   std::optional<std::chrono::milliseconds> timeout,
                                   TestPhase phase,
                                   const std::function<bool()>& pending) {
  using Clock = runtime::FutureScheduler::Clock;
  auto& scheduler = isolate_->scheduler();
  const bool cleanup = IsCleanupPhase(phase);
  const auto deadline_for = [&] {
    if (phase == TestPhase::Registration) {
      return options_.load_deadline;
    }
    return timeout.transform([&](auto duration) { return scope.heartbeat + duration; });
  };
  while (pending()) {
    if (!cleanup && options_.is_cancelled && options_.is_cancelled()) {
      scope.cancelled = true;
      return WaitStatus::Cancelled;
    }
    std::optional<std::chrono::milliseconds> interval;
    if (const auto deadline = deadline_for()) {
      interval =
          std::max(std::chrono::milliseconds(0),
                   std::chrono::duration_cast<std::chrono::milliseconds>(*deadline - Clock::now()));
    }
    if (options_.is_cancelled) {
      constexpr std::chrono::milliseconds kCancellationPoll{50};
      interval = std::min(interval.value_or(kCancellationPoll), kCancellationPoll);
    }
    if (PumpToBoundary(scheduler, pending, interval) == PumpResult::Idle) {
      return WaitStatus::Idle;
    }
    if (const auto deadline = deadline_for(); pending() && deadline && Clock::now() >= *deadline) {
      return WaitStatus::TimedOut;
    }
  }
  return WaitStatus::Completed;
}

runtime::ExecutionResult Suite::WaitFailure(WaitStatus status) const {
  auto& scheduler = isolate_->scheduler();
  auto failure_status = ExecutionStatus::AsyncIdle;
  std::string message = "test Future has no producer";
  if (status == WaitStatus::Cancelled) {
    failure_status = ExecutionStatus::ExecutionStopped;
    message = "test session cancelled";
  } else if (status == WaitStatus::TimedOut) {
    failure_status = ExecutionStatus::ExecutionTimedOut;
    message = "no test activity before the deadline";
  }
  return {
      .status = failure_status,
      .stack_trace = {},
      .message = std::move(message),
      .origin =
          {
              .context = scheduler.context(),
              .identity = scheduler.NewErrorIdentity(),
              .captured = true,
          },
  };
}

void Suite::AbandonExpectations(Node& scope) {
  for (auto& expectation : scope.expectations) {
    expectation.waiting = false;
    expectation.producer.reset();
  }
  for (const auto identity : scope.callback_expectations) {
    callbacks_.at(identity).state = CallbackExpectation::State::Abandoned;
  }
  scope.pending_expectations = 0;
  scope.pending_callbacks = 0;
}

void Suite::WaitExpectations(Node& scope, TestPhase phase, std::vector<TestError>& errors) {
  const auto status = WaitUntil(scope, scope.effective_timeout, phase, [&scope] {
    return scope.pending_expectations != 0 || scope.pending_callbacks != 0;
  });
  if (status != WaitStatus::Completed) {
    auto failure = WaitFailure(status);
    const std::vector<runtime::FutureTraceFrame>* trace = &scope.trace;
    for (const auto& expectation : scope.expectations) {
      if (expectation.waiting) {
        trace = &expectation.trace;
        break;
      }
    }
    for (const auto identity : scope.callback_expectations) {
      const auto& expectation = callbacks_.at(identity);
      if (expectation.state == CallbackExpectation::State::Pending) {
        trace = &expectation.trace;
        break;
      }
    }
    failure.stack_trace = *trace;
    RecordError(failure, phase, errors);
    AbandonExpectations(scope);
  }
}

runtime::ExecutionResult Suite::Await(runtime::ExecutionResult result,
                                      std::optional<std::chrono::milliseconds> timeout,
                                      Node& scope,
                                      TestPhase phase) {
  if (!result.Succeeded() || !result.value.IsObject()) {
    return result;
  }
  const auto* source = runtime::Heap::GetFuture(*result.value.AsObject());
  if (source == nullptr) {
    return result;
  }
  auto future = source->Rooted();
  struct Observation final {
    bool waiting = true;
    std::optional<std::size_t> retained;
  };
  auto observation = std::make_shared<Observation>();
  const auto identity = scope.id;
  future.ObserveResult([this, observation, identity, phase](const auto& completion) {
    if (!observation->waiting && completion.state == runtime::FutureState::Failed) {
      DeliverError(completion, identity, phase);
    }
    if (observation->retained) {
      scopes_.at(identity)->expectations.at(*observation->retained).future.reset();
    }
  });
  const auto status = WaitUntil(scope, timeout, phase, [&future] { return future.is_pending(); });
  observation->waiting = false;
  if (status != WaitStatus::Completed) {
    observation->retained = scope.expectations.size();
    scope.expectations.push_back(
        {.future = future.Rooted(), .trace = {}, .waiting = false, .producer = {}});
    AbandonExpectations(scope);
    return WaitFailure(status);
  }
  if (future.state() == runtime::FutureState::Failed) {
    return runtime::FutureFailure(future.result());
  }
  result.value = future.result().value;
  return result;
}

std::expected<runtime::ExecutionContext, std::string> Suite::ExecutingContext(ScopeUse use) {
  const bool cleanup = use == ScopeUse::Cleanup;
  const auto context = isolate_->scheduler().context();
  const auto required = [&] {
    return std::unexpected(cleanup ? "addTearDown requires an executing test or setup scope"
                                   : "asynchronous expectations require an executing test or hook");
  };
  if (!context || state_ != State::Running) {
    return required();
  }
  const auto* scope = ScopeFor(*context);
  if (scope == nullptr) {
    return required();
  }
  if (scope->closed) {
    return std::unexpected(cleanup ? "the cleanup scope has already closed"
                                   : "the test execution scope has already closed");
  }
  return *context;
}

std::expected<runtime::Value, std::string> Suite::TrackExpectation(
    runtime::Value value,
    std::vector<runtime::FutureTraceFrame> trace,
    ExpectationKind kind) {
  const auto executing = ExecutingContext(ScopeUse::Expectation);
  if (!executing) {
    return std::unexpected(executing.error());
  }
  auto* scope = scopes_.at(executing->scope);
  auto* source = value.IsObject() ? runtime::Heap::GetFuture(*value.AsObject()) : nullptr;
  if (source == nullptr) {
    return std::unexpected("asynchronous expectation must return a Future");
  }
  auto future = source->Rooted();
  const auto index = scope->expectations.size();
  scope->expectations.push_back({
      .future = future.Rooted(),
      .trace = std::move(trace),
      .producer = kind == ExpectationKind::CallObservation
                      ? std::make_shared<runtime::HostEventSource>(isolate_->scheduler())
                      : nullptr,
  });
  ++scope->pending_expectations;
  const auto identity = scope->id;
  const auto phase = static_cast<TestPhase>(executing->phase);
  future.ObserveResult([this, identity, index, phase, kind](const auto& completion) {
    auto& owner = *scopes_.at(identity);
    auto& expectation = owner.expectations.at(index);
    expectation.producer.reset();
    if (expectation.waiting) {
      --owner.pending_expectations;
      if (kind == ExpectationKind::Assertion ||
          completion.state == runtime::FutureState::Succeeded) {
        owner.heartbeat = runtime::FutureScheduler::Clock::now();
      }
      expectation.waiting = false;
    }
    if (completion.state == runtime::FutureState::Failed) {
      DeliverError(completion, identity, phase);
    }
    expectation.future.reset();
  });
  return runtime::Value::Null();
}

std::expected<runtime::Value, std::string> Suite::RegisterCallback(
    std::span<const runtime::Value> arguments,
    std::vector<runtime::FutureTraceFrame> trace) {
  const auto executing = ExecutingContext(ScopeUse::Expectation);
  if (!executing) {
    return std::unexpected(executing.error());
  }
  const auto minimum = arguments[1];
  const auto maximum = arguments[2];
  if (!minimum.IsInteger() || !maximum.IsInteger() || minimum.AsInteger() < 0 ||
      maximum.AsInteger() < minimum.AsInteger()) {
    return std::unexpected("expectAsync requires 0 <= count <= max");
  }
  const auto context = *executing;
  const auto identity = next_id_++;
  callbacks_.emplace(identity,
                     CallbackExpectation{
                         .context = context,
                         .minimum = minimum.AsInteger(),
                         .maximum = maximum.AsInteger(),
                         .calls = 0,
                         .state = minimum.AsInteger() != 0 ? CallbackExpectation::State::Pending
                                                           : CallbackExpectation::State::Satisfied,
                         .trace = std::move(trace),
                     });
  auto& scope = *scopes_.at(context.scope);
  scope.callback_expectations.push_back(identity);
  if (minimum.AsInteger() != 0) {
    ++scope.pending_callbacks;
  }
  return runtime::Value::Integer(static_cast<std::int64_t>(identity));
}

std::expected<runtime::Value, std::string> Suite::EnterCallback(runtime::Value identity) {
  const auto found = FindCallback(identity);
  if (!found) {
    return std::unexpected(found.error());
  }
  auto& scheduler = isolate_->scheduler();
  callback_contexts_.push_back(scheduler.context());
  scheduler.SetExecutionContext((*found)->context);
  return runtime::Value::Integer(static_cast<std::int64_t>(callback_contexts_.size()));
}

std::expected<Suite::CallbackExpectation*, std::string> Suite::FindCallback(
    runtime::Value identity) {
  if (!identity.IsInteger()) {
    return std::unexpected("invalid callback expectation identity");
  }
  const auto found = callbacks_.find(static_cast<std::uint64_t>(identity.AsInteger()));
  if (found == callbacks_.end()) {
    return std::unexpected("unknown callback expectation identity");
  }
  return &found->second;
}

std::expected<runtime::Value, std::string> Suite::ExitCallback(runtime::Value ticket) {
  if (!ticket.IsInteger() || ticket.AsInteger() <= 0 ||
      std::cmp_not_equal(ticket.AsInteger(), callback_contexts_.size())) {
    return std::unexpected("callback execution scopes must close in stack order");
  }
  isolate_->scheduler().SetExecutionContext(callback_contexts_.back());
  callback_contexts_.pop_back();
  return runtime::Value::Null();
}

std::expected<runtime::Value, std::string> Suite::CheckCallback(runtime::Value identity) {
  const auto found = FindCallback(identity);
  if (!found) {
    return std::unexpected(found.error());
  }
  auto& expectation = **found;
  if (expectation.calls == expectation.maximum) {
    return std::unexpected("expectAsync callback called more than max times");
  }
  ++expectation.calls;
  auto& scope = *scopes_.at(expectation.context.scope);
  if (expectation.state != CallbackExpectation::State::Abandoned) {
    scope.heartbeat = runtime::FutureScheduler::Clock::now();
    if (expectation.state == CallbackExpectation::State::Pending &&
        expectation.calls == expectation.minimum) {
      --scope.pending_callbacks;
      expectation.state = CallbackExpectation::State::Satisfied;
    }
  }
  return runtime::Value::Null();
}

std::expected<runtime::Value, std::string> Suite::Control(
    TestControl operation,
    std::span<const runtime::Value> arguments,
    std::vector<runtime::FutureTraceFrame> trace) {
  switch (operation) {
    case TestControl::TrackExpectation:
      return TrackExpectation(arguments.front(), std::move(trace), ExpectationKind::Assertion);
    case TestControl::RegisterCallback:
      return RegisterCallback(arguments, std::move(trace));
    case TestControl::EnterCallback:
      return EnterCallback(arguments.front());
    case TestControl::ExitCallback:
      return ExitCallback(arguments.front());
    case TestControl::CheckCallback:
      return CheckCallback(arguments.front());
    case TestControl::CurrentTestScope: {
      const auto* test = CurrentOpenTest();
      return runtime::Value::Integer(test == nullptr ? 0 : static_cast<std::int64_t>(test->id));
    }
    case TestControl::RegisterFinalizer:
      return RegisterFinalizer(arguments.front(), std::move(trace));
    case TestControl::ReleaseFinalizer:
      return ReleaseFinalizer(arguments.front());
    case TestControl::TrackCallWait:
      return TrackExpectation(arguments.front(), std::move(trace),
                              ExpectationKind::CallObservation);
  }
  std::unreachable();
}

Suite::Node* Suite::ScopeFor(const runtime::ExecutionContext& context) const {
  return context.owner == runtime::ExecutionContext::Owner::Test && context.suite == options_.suite
             ? scopes_.at(context.scope)
             : nullptr;
}

Suite::Node* Suite::CurrentTest() const {
  const auto context = isolate_->scheduler().context();
  auto* scope = context ? ScopeFor(*context) : nullptr;
  return scope != nullptr && scope->kind == NodeKind::Test ? scope : nullptr;
}

Suite::Node* Suite::CurrentOpenTest() const {
  auto* test = CurrentTest();
  return state_ == State::Running && test != nullptr && !test->closed ? test : nullptr;
}

std::expected<runtime::Value, std::string> Suite::RegisterFinalizer(
    runtime::Value callback,
    std::vector<runtime::FutureTraceFrame> trace) {
  auto* scope = CurrentOpenTest();
  if (scope == nullptr) {
    return std::unexpected("SDK finalizers require an executing test scope");
  }
  auto captured = Capture(callback, std::move(trace));
  if (!captured) {
    return std::unexpected(std::move(captured.error()));
  }
  const auto registration = captured->id;
  scope->finalizers.push_back(std::move(*captured));
  return runtime::Value::Integer(static_cast<std::int64_t>(registration));
}

std::expected<runtime::Value, std::string> Suite::ReleaseFinalizer(runtime::Value identity) {
  auto* scope = CurrentOpenTest();
  if (scope == nullptr || !identity.IsInteger()) {
    return std::unexpected("SDK finalizer release requires its executing test scope");
  }
  std::erase_if(scope->finalizers, [identity](const Callback& callback) {
    return std::cmp_equal(callback.id, identity.AsInteger());
  });
  return runtime::Value::Null();
}

void Suite::DeliverError(const runtime::FutureResult& completion,
                         std::uint64_t identity,
                         TestPhase phase) {
  auto& scope = *scopes_.at(identity);
  const auto failure = runtime::FutureFailure(completion);
  if (scope.result) {
    auto& result = result_.tests.at(*scope.result);
    RecordError(failure, phase, result.errors);
    result.status = TestStatus::Failed;
  } else if (scope.closed || phase == TestPhase::Registration) {
    RecordError(failure, phase, result_.errors);
  } else {
    RecordError(failure, phase, scope.errors);
  }
}

}  // namespace vela::testing
