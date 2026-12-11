"""Standalone reactive state, dynamic struct locations and public host list bindings."""

SOURCE = """
external func collect(): void;
struct Point {
  x: int; y: int;
  advance(): void { this.x++; collect(); this.x++; }
  fail(): void { this.x++; throw Error(message: 'partial'); }
  get next(): int { this.x++; collect(); return this.x; }
}
class Model {
  signal value: int = 1;
  signal items: Reactive.list<int> = [1, 2];
  computed doubled: int = this.value * 2;
}
const model = Model();
let watcher: WatchSubscription? = null;
let delivered = 0;
export func calculate(): int {
  signal points = [Point(x: 36, y: 2)];
  const erased: dynamic = points;
  const read: Reactive.read<int> = model.doubled;
  watcher = Reactive.watch(read, (current, previous) => {
    delivered = current + previous;
  });
  Reactive.update(() => {
    model.value = 20;
    erased[0].advance();
    try { erased[0].fail(); } catch (error: Error) {}
    const next = erased[0].next;
  });
  collect();
  return points[0].x + points[0].y;
}
export func verify(): int { return delivered; }
let batchWatcher: WatchSubscription? = null;
let batches = 0;
export func startBatchWatch(): void {
  const watch: (Reactive.read<Reactive.list<int>>, (ListBatch<int>) => void) => WatchSubscription =
      Reactive.watch<int>;
  batchWatcher = watch(model.items, batch => { batches += batch.operation(0).get(0); });
}
export func batchValue(): int { return batches; }
struct ScopePayload { count: int; }
export func scopeLifecycle(): int {
  let cleanup = 0;
  const scope: Reactive.scope<ScopePayload> = Reactive.scope(() => {
    Reactive.scope<void>(() => {
      Reactive.onDispose(() => { cleanup++; });
    });
    return ScopePayload(count: 40);
  });
  scope.onDispose(() => { cleanup++; });
  scope.dispose();
  return scope.value.count + cleanup;
}
export func makeRead(): Reactive.read<Reactive.list<int>> { return model.items; }
export func constantReader(): Reactive.read<bool> { return false; }
export func useConstantReader(value: Reactive.read<bool?>): int {
  return value == false ? 42 : -1;
}
export func list(): Reactive.list<int> { return model.items; }
export func argument(values: Reactive.list<int>): int { return values.length; }
export func change(): void {
  Reactive.update(() => {
    model.items.push(3); model.items.push(99); model.items.pop(); model.items[0] = 40;
  });
}
export func replace(): void { Reactive.update(() => { model.items = [42]; }); }

class Core {
  signal reverse: bool = false;
  signal failing: bool = false;
  signal a: int = 20;
  signal b: int = 22;
  computed total: int {
    if (this.failing) { throw Error(message: 'before old input'); }
    const first = this.reverse ? this.b : this.a;
    collect();
    return first + (this.reverse ? this.a : this.b);
  }
}
const core = Core();
let coreWatch: WatchSubscription? = null;
export func coreSetup(): int {
  coreWatch = Reactive.watch(core.total, (current, previous) => {});
  return core.total;
}
export func coreChange(): int {
  Reactive.update(() => { core.reverse = true; core.a++; core.b--; });
  return core.total;
}
export func coreFail(): int { Reactive.update(() => { core.failing = true; }); return 42; }
export func coreRetry(): int { Reactive.update(() => { core.a++; }); return 42; }
export func coreRecover(): int {
  Reactive.update(() => { core.failing = false; core.a = 20; core.b = 22; });
  return core.total;
}
export func coreDispose(): int {
  const current = coreWatch;
  if (current != null) { current.dispose(); }
  return 42;
}

class BorrowedValue { value: int; }
export func borrowedUpdateGc(): int {
  let current = BorrowedValue(value: 10);
  const original = current;
  let result = 0;
  Reactive.update(() => {
    current = BorrowedValue(value: 40);
    collect();
    result = current.value + 2;
  });
  collect();
  return original.value == 10 ? result : -1;
}
export func borrowedUpdateFailure(): int {
  let result = 0;
  try {
    Reactive.update(() => {
      result = 40;
      collect();
      throw Error(message: 'borrowed update failure');
    });
  } catch (error: Error) {}
  Reactive.update(() => { result += 2; });
  return result;
}
export func borrowedUpdateNested(): int {
  let result = 0;
  Reactive.update(() => {
    Reactive.update(() => { result = 42; });
    collect();
  });
  return result;
}
class BorrowedReadonly {
  const target: Model;
  computed result: int {
    const current = this.target;
    Reactive.update(() => { current.value = 999; });
    return 0;
  }
}
export func borrowedUpdateReadonly(): int {
  const target = Model();
  const check = BorrowedReadonly(target: target);
  try { const value = check.result; } catch (error: Error) {
    return target.value == 1 ? 42 : -1;
  }
  return -2;
}

class TransientSignal { signal value: double = 40.0; }
class TransientForwarder {
  const evaluate: () => double;
  computed value: double = this.evaluate();
}
func readTransient(input: TransientSignal, index: int): double {
  const source = input;
  const values = [2.0];
  const offset = index;
  const node = TransientForwarder(evaluate: () => {
    collect();
    return source.value + values[offset];
  });
  return node.value;
}
export func transientCapture(): double { return readTransient(TransientSignal(), 0); }
export func transientBounds(): double { return readTransient(TransientSignal(), 1); }
export func transientCollecting(): double {
  const input = TransientSignal();
  const output = TransientForwarder(evaluate: () => readTransient(input, 0));
  const initial = output.value;
  Reactive.update(() => { input.value = 20.0; });
  return initial == 42.0 ? output.value + 20.0 : -1.0;
}
export func transientRejectedWrite(): double {
  const input = TransientSignal();
  const node = TransientForwarder(evaluate: () => {
    Reactive.update(() => { input.value = 0.0; });
    return input.value;
  });
  return node.value;
}

class ClosureRootValue { value: int = 42; }
struct ClosureRootPrefix { first: int = 1; second: int = 2; }
class ClosureRootOwner {
  const prefix: ClosureRootPrefix = ClosureRootPrefix();
  const fixed: ClosureRootValue;
  current: ClosureRootValue;
}
export func makeClosureRootReader(kind: int): () => int {
  const owner = ClosureRootOwner(fixed: ClosureRootValue(), current: ClosureRootValue());
  if (kind == 0) {
    return () => { const saved = owner.fixed; collect(); return saved.value; };
  }
  if (kind == 1) {
    return () => {
      const saved = owner.current;
      owner.current = ClosureRootValue(value: 0);
      collect();
      return saved.value;
    };
  }
  let current = ClosureRootValue();
  return () => {
    const saved = current;
    current = ClosureRootValue(value: 0);
    collect();
    return saved.value;
  };
}

class DeepState {
  signal value: int = 0;
  signal enabled: bool = true;
  signal failing: bool = false;
}
const deepState = DeepState();
let deepBodies = 0;
class DeepNode {
  const previous: DeepNode?;
  const ordinal: int;
  computed total: int {
    deepBodies++;
    const text = 'kept:${deepState.value}:${this.ordinal}'.toUpperCase();
    const previous = this.previous;
    if (previous == null && deepState.failing) { throw Error(message: 'deep AOT failure'); }
    const total = previous == null ? 0 : previous.total;
    collect();
    if (text != 'kept:${deepState.value}:${this.ordinal}'.toUpperCase()) { return -100000; }
    return total + text.length;
  }
}
let deepRoot = DeepNode(previous: null, ordinal: 0);
class DeepResult { computed value: int { return deepState.enabled ? deepRoot.total : 42; } }
const deepResult = DeepResult();
export func deepSetup(): int {
  deepRoot = DeepNode(previous: null, ordinal: 0);
  // 让缩小后的原生 getter 帧仍跨越一个栈段，验证活跃根和异常跨段恢复。
  for (let index = 1; index < 768; index++) {
    deepRoot = DeepNode(previous: deepRoot, ordinal: index);
  }
  return 42;
}
export func deepWork(): int {
  deepBodies = 0;
  for (let round = 1; round <= 3; round++) {
    Reactive.update(() => { deepState.value = round; });
    if (deepResult.value != 7570) { return -1; }
  }
  return deepBodies == 2304 ? 42 : -2;
}
export func deepObsolete(): int {
  deepBodies = 0;
  Reactive.update(() => { deepState.value = 9; deepState.enabled = false; });
  return deepResult.value == 42 && deepBodies == 0 ? 42 : -1;
}
export func deepFail(): int {
  Reactive.update(() => { deepState.enabled = true; deepState.failing = true; });
  return deepResult.value;
}
export func deepRecover(): int {
  deepBodies = 0;
  Reactive.update(() => { deepState.enabled = true; deepState.failing = false; deepState.value = 0; });
  return deepResult.value == 7570 && deepBodies == 768 ? 42 : -1;
}
class StreamedValue { signal value: double; }
class StreamedComputation {
  const values: StreamedValue[];
  computed total: double {
    return this.values.map(value => { collect(); return value.value; })
        .reduce((sum, value) => sum + value, 0.0);
  }
}
export func streamedReduction(): int {
  const values = [StreamedValue(value: 10.0), StreamedValue(value: 20.0),
                  StreamedValue(value: 12.0)];
  const model = StreamedComputation(values: values);
  let changes = 0;
  const watcher = Reactive.watch(model.total, (current, previous) => {
    changes += current == previous ? 0 : 1;
  });
  if (model.total != 42.0) { watcher.dispose(); return -1; }
  Reactive.update(() => { values[0].value = 11.0; });
  if (model.total != 43.0) { watcher.dispose(); return -2; }
  collect();
  const current = model.total;
  watcher.dispose();
  collect();
  return current == 43.0 && changes == 0 ? 42 : -3;
}

class FixedReadInput {
  signal unrelated: double = 0.0;
  signal value: double = 39.5;
}
class FixedReadForwarder {
  const evaluate: () => double;
  computed value: double = this.evaluate();
}
class ProjectedSnapshot {
  signal short: bool = false;
  signal value: double = 40.0;
  computed values: double[] {
    return this.short ? [0.0] : [0.0, this.value];
  }
}
export func computedArrayProjection(index: int): double {
  const snapshot = ProjectedSnapshot();
  const slot = index;
  const split = FixedReadForwarder(evaluate: () => snapshot.values[slot]);
  const leaf = FixedReadForwarder(evaluate: () => split.value + 1.0);
  const watch = Reactive.watch(leaf.value, (current, previous) => {});
  Reactive.update(() => { snapshot.value = 41.0; });
  if (leaf.value != 42.0) { throw Error(message: 'stale projection'); }
  collect();
  Reactive.update(() => { snapshot.short = true; });
  let outOfBounds = false;
  try { const value = leaf.value; }
  catch (error: Error) { outOfBounds = error.code == 'IndexOutOfBounds'; }
  if (!outOfBounds) { throw Error(message: 'missing index failure'); }
  Reactive.update(() => { snapshot.short = false; snapshot.value = 42.0; });
  const result = leaf.value;
  watch.dispose();
  return result;
}
export func repeatedSignalSum(value: double): double {
  const input = FixedReadInput(value: 0.0);
  const node = FixedReadForwarder(evaluate: () => {
    let sum = 0.0;
    for (let i = 0; i < 30; i++) { sum += input.value; }
    return sum;
  });
  const watch = Reactive.watch(node.value, (current, previous) => {});
  Reactive.update(() => { input.value = value; });
  const result = node.value;
  watch.dispose();
  return result;
}
export func repeatedConditionalSum(value: double): double {
  const choose = FixedReadInput(value: 0.0);
  const positive = FixedReadForwarder(evaluate: () => value);
  const negative = FixedReadForwarder(evaluate: () => -value);
  const result = FixedReadForwarder(evaluate: () => {
    let sum = 0.0;
    for (let index = 0; index < 30; index++) {
      sum += choose.value.toInt() % 2 != 0 ? positive.value : negative.value;
    }
    return sum;
  });
  const watch = Reactive.watch(result.value, (current, previous) => {});
  if (result.value >= 0.0) { return -1.0; }
  Reactive.update(() => { choose.value = 1.0; });
  const one = FixedReadForwarder(evaluate: () => 1.0);
  const two = FixedReadForwarder(evaluate: () => 2.0);
  const stateful = FixedReadForwarder(evaluate: () => {
    let sum = 0.0;
    for (let index = 0; index < 30; index++) {
      sum += sum.toInt() == 0 ? one.value : two.value;
    }
    return sum;
  });
  const checked = stateful.value == 59.0 ? result.value : -2.0;
  watch.dispose();
  return checked;
}
const signalSumInputs: FixedReadInput[] = [];
export func globalSignalSum(): double {
  const left = FixedReadInput(value: 1.0);
  const right = FixedReadInput(value: 2.0);
  signalSumInputs.push(left);
  const node = FixedReadForwarder(evaluate: () => {
    let sum = 0.0;
    for (const source in signalSumInputs) { sum += source.value; }
    return sum;
  });
  if (node.value != 1.0) { return -1.0; }
  Reactive.update(() => { left.value = 3.0; });
  if (node.value != 3.0) { return -2.0; }
  Reactive.update(() => { left.value = 4.0; });
  if (node.value != 4.0) { return -3.0; }
  signalSumInputs[0] = right;
  if (node.value != 4.0) { return -4.0; }
  Reactive.update(() => { left.value = 5.0; });
  if (node.value != 2.0) { return -5.0; }
  signalSumInputs.push(right);
  collect();
  Reactive.update(() => { right.value = 6.0; });
  if (node.value != 12.0) { return -6.0; }
  signalSumInputs.pop();
  Reactive.update(() => { right.value = 42.0; });
  const result = node.value;
  signalSumInputs.clear();
  return result;
}
class ReadCounter { value: int = 0; }
class ReaderSum {
  const readers: (() => double)[];
  const counter: ReadCounter;
  computed value: double {
    this.counter.value++;
    let total = 0.0;
    for (const reader in this.readers) { total += reader(); }
    return total;
  }
}
export func boundReaderSum(): int {
  const left = FixedReadInput(value: 10.0);
  const right = FixedReadInput(value: 32.0);
  const other = FixedReadInput(value: 70.0);
  const inputs: (() => double)[] = [() => left.value, () => right.value];
  const count = ReadCounter();
  const sum = ReaderSum(readers: inputs, counter: count);
  const watch = Reactive.watch(sum.value, (a, b) => {});
  let valid = sum.value == 42.0 && count.value == 1;
  Reactive.update(() => { left.value = 11.0; });
  valid = valid && sum.value == 43.0 && count.value == 2;
  inputs[1] = () => { collect(); return other.value; };
  collect();
  Reactive.update(() => { left.value = 12.0; });
  valid = valid && sum.value == 82.0 && count.value == 3;
  Reactive.update(() => { right.value = 1.0; });
  valid = valid && sum.value == 82.0 && count.value == 3;
  inputs[0] = () => { throw Error(message: 'first reader failed'); };
  Reactive.update(() => { other.value = 71.0; });
  try { const unused = sum.value; valid = false; }
  catch (error: Error) { valid = valid && error.message == 'first reader failed' && count.value == 4; }
  watch.dispose();
  const ordered: (() => double)[] = [() => left.value, () => other.value];
  const high = ReadCounter();
  const guarded = ReaderSum(readers: ordered, counter: high);
  const guardWatch = Reactive.watch(guarded.value, (a, b) => {});
  valid = valid && guarded.value == 83.0 && high.value == 1;
  high.value = 9223372036854775807;
  Reactive.update(() => { left.value = 13.0; });
  try { const unused = guarded.value; valid = false; }
  catch (error: Error) {
    valid = valid && error.code == 'IntegerOverflow' && high.value == 9223372036854775807;
  }
  guardWatch.dispose();
  return valid ? 42 : -1;
}
const forwardedReaders: (() => double)[] = [];
export func forwardedReduction(): int {
  const input = StreamedValue(value: 13.0);
  for (let index = 0; index < 3; index++) {
    const offset = index.toDouble();
    const node = FixedReadForwarder(evaluate: () => input.value + offset);
    forwardedReaders.push(() => node.value);
  }
  const total = FixedReadForwarder(evaluate: () =>
      forwardedReaders.map(reader => reader()).reduce((sum, value) => sum + value, 0.0));
  const watch = Reactive.watch(total.value, (current, previous) => {});
  if (total.value != 42.0) { watch.dispose(); return -1; }
  Reactive.update(() => { input.value = 14.0; });
  if (total.value != 45.0) { watch.dispose(); return -2; }
  collect();
  forwardedReaders.reverse();
  Reactive.update(() => { input.value = 15.0; });
  if (total.value != 48.0) { watch.dispose(); return -3; }
  const replacement = FixedReadForwarder(evaluate: () => input.value + 9.0);
  forwardedReaders[0] = () => replacement.value;
  collect();
  Reactive.update(() => { input.value = 16.0; });
  if (total.value != 58.0) { watch.dispose(); return -4; }
  forwardedReaders.push(() => { collect(); return 1.0; });
  Reactive.update(() => { input.value = 17.0; });
  const value = total.value;
  watch.dispose();
  forwardedReaders.clear();
  return value == 62.0 ? 42 : -5;
}
export func forwardedReductionFailure(): int {
  const input = StreamedValue(value: 13.0);
  const readers: (() => double)[] = [];
  for (let index = 0; index < 3; index++) {
    const offset = index.toDouble();
    const node = FixedReadForwarder(evaluate: () => input.value + offset);
    readers.push(() => node.value);
  }
  let mutate = false;
  let failing = false;
  let visits = 0;
  readers.push(() => {
    visits++;
    collect();
    if (failing) { throw Error(message: 'forwarded mapper failure'); }
    if (mutate) { readers.push(() => 0.0); }
    return 1.0;
  });
  const total = FixedReadForwarder(evaluate: () =>
      readers.map(reader => reader()).reduce((sum, value) => sum + value, 0.0));
  const watch = Reactive.watch(total.value, (current, previous) => {});
  let valid = total.value == 43.0 && visits == 1;
  mutate = true;
  Reactive.update(() => { input.value = 14.0; });
  try { const unused = total.value; valid = false; }
  catch (error: Error) { valid = valid && error.code == 'ConcurrentModification' && visits == 2; }
  mutate = false;
  failing = true;
  Reactive.update(() => { input.value = 15.0; });
  try { const unused = total.value; valid = false; }
  catch (error: Error) {
    valid = valid && error.message == 'forwarded mapper failure' && visits == 3;
  }
  failing = false;
  Reactive.update(() => { input.value = 16.0; });
  valid = valid && total.value == 52.0 && visits == 4;
  watch.dispose();
  return valid ? 42 : -1;
}
func observeFixedRead(reader: () => double): WatchSubscription {
  return Reactive.watch((() => { reader(); return 0.0; })(), (current, previous) => {
    fixedReadChanges++;
  });
}
const fixedReadInput = FixedReadInput();
let fixedReadValue = FixedReadForwarder(evaluate: () => 0.0);
let fixedReadWatch: WatchSubscription? = null;
let fixedReadChanges = 0;
export func fixedReadSetup(): double {
  const source = fixedReadInput;
  const offset = source.unrelated + 1.5;
  const first = FixedReadForwarder(evaluate: () => source.value + offset);
  const node = FixedReadForwarder(evaluate: () => first.value + 1.0);
  fixedReadValue = node;
  const reader: () => double = () => node.value;
  fixedReadWatch = observeFixedRead(reader);
  return node.value;
}
export func fixedReadWrite(value: double, refresh: bool): double {
  Reactive.update(() => { fixedReadInput.unrelated += 1.0; fixedReadInput.value = value; });
  return refresh ? fixedReadValue.value : 0.0;
}
export func fixedReadVerify(): double {
  return fixedReadChanges == 0 ? fixedReadValue.value : -1.0;
}

let countedWatchCounter = ReadCounter();
let countedWatch: WatchSubscription? = null;
const countedWatchInput = FixedReadInput(value: 0.0);
func watchReaderAndCount(reader: () => double): WatchSubscription {
  return Reactive.watch((() => { reader(); countedWatchCounter.value++; return 0.0; })(),
                        (current, previous) => {});
}
export func countedWatchSetup(): void {
  const input = countedWatchInput;
  const first = FixedReadForwarder(evaluate: () => input.value + 9007199254740992.0);
  const second = FixedReadForwarder(evaluate: () => first.value + 1.0);
  const reader: () => double = () => second.value;
  countedWatch = watchReaderAndCount(reader);
}
export func countedWatchWrite(value: double): void {
  Reactive.update(() => { countedWatchInput.value = value; });
}
export func countedWatchReplace(value: int): void {
  countedWatchCounter = ReadCounter();
  countedWatchCounter.value = value;
}
export func countedWatchCount(): int { return countedWatchCounter.value; }

signal readyWaveValue = 0;
computed readyWaveCurrent = readyWaveValue;
let readyWaveOrder = 0;
let readyWaveWatch: WatchSubscription? = null;
export func readyWaveSetup(): void {
  readyWaveWatch = Reactive.watch(readyWaveCurrent, (current, previous) => {
    if (current % 2 == 0) {
      readyWaveOrder = readyWaveOrder * 10 + 3;
      return;
    }
    readyWaveOrder = readyWaveOrder * 10 + 1;
    Future.microtask((): void => { readyWaveOrder = readyWaveOrder * 10 + 2; });
    Reactive.update(() => { readyWaveValue = current + 1; });
  });
}
export func readyWaveWrite(value: int, queueFirst: bool): void {
  readyWaveOrder = 0;
  if (queueFirst) {
    Future.microtask((): void => { readyWaveOrder = readyWaveOrder * 10 + 4; });
  }
  Reactive.update(() => { readyWaveValue = value; });
}
export func readyWaveRead(): int { return readyWaveOrder; }

class FailingReadInput {
  signal failing: bool = false;
  signal value: double = 42.0;
  computed result: double {
    if (this.failing) { throw Error(message: 'failed fixed watch input'); }
    return this.value;
  }
}
const failingReadInput = FailingReadInput();
let failingReadWatch: WatchSubscription? = null;
export func failingReadSetup(): void {
  const node = failingReadInput;
  const reader: () => double = () => node.result;
  failingReadWatch = observeFixedRead(reader);
}
export func failingReadWrite(failing: bool, value: double): double {
  Reactive.update(() => { failingReadInput.failing = failing; failingReadInput.value = value; });
  try { return failingReadInput.result; } catch (error: Error) { return -1.0; }
}

class ValidationInput { signal value: double = 0.0; }
class ValidationNode {
  const parent: FixedReadForwarder;
  computed value: double { validationBodies++; return this.parent.value + 1.0; }
}
const validationInput = ValidationInput();
const additionInput = ValidationInput();
const additionReaders: (() => double)[] = [];
let additionWatch: WatchSubscription? = null;
let additionWatchCalls = 0;
export func additionSetup(): int {
  const input = additionInput;
  let current: () => double = () => input.value;
  for (let i = 0; i < 4; i++) {
    const previous = current;
    const node = FixedReadForwarder(evaluate: () => previous() + 1.0);
    current = () => node.value;
    additionReaders.push(current);
  }
  const tail = current;
  additionWatch = Reactive.watch(tail(), (current, previous) => { additionWatchCalls++; });
  return tail() == 4.0 ? 42 : -1;
}
export func additionReadPrefix(): int {
  let valid = true;
  Reactive.update(() => {
    additionInput.value = 10.0;
    valid = additionReaders[1]() == 12.0 && additionReaders[0]() == 11.0 &&
      additionReaders[1]() == 12.0;
    additionInput.value = 20.0;
    valid = valid && additionReaders[1]() == 22.0;
  });
  return valid ? 42 : -1;
}
export func additionVerify(): int {
  return additionReaders[3]() == 24.0 && additionWatchCalls == 1 ? 42 : -1;
}
const validationNodes: FixedReadForwarder[] = [];
let validationWatch: WatchSubscription? = null;
let validationBranch: WatchSubscription? = null;
let validationBodies = 0;
let validationBranchCalls = 0;
let validationWatchBodies = 0;
export func validationSetup(depth: int): int {
  const input = validationInput;
  const first = FixedReadForwarder(evaluate: () => input.value);
  const cutoff = FixedReadForwarder(evaluate: () => { const ignored = first.value; return 0.0; });
  validationNodes.push(first);
  validationNodes.push(cutoff);
  for (let i = 0; i < depth; i++) {
    const upstream = validationNodes[validationNodes.length - 1];
    const local = ValidationNode(parent: upstream);
    validationNodes.push(FixedReadForwarder(evaluate: () => local.value));
  }
  const tail = validationNodes[validationNodes.length - 1];
  validationWatch = Reactive.watch((() => { validationWatchBodies++; return tail.value; })(),
                                   (current, previous) => {});
  return tail.value == depth.toDouble() ? 42 : -1;
}
export func validationWrite(value: double, intermediate: bool): int {
  let valid = true;
  Reactive.update(() => {
    validationInput.value = value;
    if (intermediate) {
      valid = validationNodes[0].value == value && validationNodes[2].value == 1.0;
      validationInput.value = value + 0.5;
      valid = valid && validationNodes[0].value == value + 0.5;
      validationInput.value = value + 1.0;
    }
  });
  return valid ? 42 : -1;
}
export func validationAddBranch(): int {
  const first = validationNodes[0];
  validationBranch = Reactive.watch(first.value, (current, previous) => {
    validationBranchCalls++;
  });
  return 42;
}
export func validationVerify(depth: int, branchCalls: int): int {
  const tail = validationNodes[validationNodes.length - 1];
  return tail.value == depth.toDouble() && validationBodies == depth &&
    validationWatchBodies == 1 && validationBranchCalls == branchCalls ? 42 : -1;
}
export func validationDispose(): int {
  const main = validationWatch;
  if (main != null) { main.dispose(); }
  const other = validationBranch;
  if (other != null) { other.dispose(); }
  validationNodes.clear();
  return 42;
}
"""

HOST_TESTS = r'''
#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <expected>
#include <limits>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>
#include <memory>
#include <gtest/gtest.h>
#include <vela/entry.h>
#include <vela/host.h>
#include <vela/reactivity.h>
#include "base/execution_status.h"
#include "runtime/async/future.h"
#include "runtime/heap/heap.h"
#include "runtime/isolate/isolate.h"
#include "runtime/native/native_execution.h"
#include "runtime/native/native_control.h"
#include "runtime/native/native_debugger.h"
#include "runtime/native/native_function.h"
#include "runtime/native/native_image.h"
#include "runtime/native/native_instance.h"
#include "runtime/reactivity/graph.h"
#include "runtime/reactivity/context.h"

extern "C" const vela::runtime::NativeImage* REACTIVITY_IMAGE() noexcept;

namespace {
void CollectReactive(vela::runtime::NativeContext& context) noexcept {
  context.isolate().heap().Collect();
}

class ReactiveAotTest : public testing::Test {
 protected:
  void SetUp() override {
    ASSERT_TRUE(isolate.RegisterNative(
        vela::runtime::NativeFunction::Bind<CollectReactive>("collect")));
    instance = vela::runtime::NativeInstance::Instantiate(isolate, *REACTIVITY_IMAGE());
    ASSERT_TRUE(instance) << instance.error().message;
  }

  vela::runtime::Isolate isolate{1};
  std::expected<std::unique_ptr<vela::runtime::NativeInstance>,
                vela::runtime::NativeInstantiationError> instance;
};

TEST_F(ReactiveAotTest, SelectedWatchOverloadDeliversListPayloads) {
  using namespace vela::runtime;
  const auto start = (*instance)->FindFunction("startBatchWatch");
  const auto replace = (*instance)->FindFunction("replace");
  const auto verify = (*instance)->FindFunction("batchValue");
  ASSERT_TRUE(start);
  ASSERT_TRUE(replace);
  ASSERT_TRUE(verify);
  ASSERT_TRUE(ExecuteNativeFunction(**instance, *start).Succeeded());
  EXPECT_EQ(isolate.scheduler().PumpOne(), FuturePumpStep::Executed);
  ASSERT_TRUE(ExecuteNativeFunction(**instance, *replace).Succeeded());
  EXPECT_EQ(isolate.scheduler().PumpOne(), FuturePumpStep::Executed);
  const auto result = ExecuteNativeFunction(**instance, *verify);
  ASSERT_TRUE(result.Succeeded()) << result.message;
  EXPECT_EQ(result.value.AsInteger(), 43);
}

TEST_F(ReactiveAotTest, FixedReadsReuseOnlySuccessfulUpstreamCachesAndHonorDebugObservation) {
  using namespace vela::runtime;
  class Observer final : public NativeDebugger {
   public:
    void AtSafepoint(const NativeDebugContext&) noexcept override {}
  } debugger;
  const auto setup = (*instance)->FindFunction("fixedReadSetup");
  const auto write = (*instance)->FindFunction("fixedReadWrite");
  const auto verify = (*instance)->FindFunction("fixedReadVerify");
  ASSERT_TRUE(setup && write && verify);
  const auto initial = ExecuteNativeFunction(**instance, *setup);
  ASSERT_TRUE(initial.Succeeded()) << initial.message;
  EXPECT_EQ(initial.value.AsDouble(), 42.0);

  struct Update final {
    double signal;
    bool refresh;
    bool debugger_attached;
    std::uint64_t evaluations;
  };
  constexpr std::array updates{
      Update{40.0, true, false, 0},
      Update{47.0, false, false, 3},
      Update{-10.0, true, true, 1},
      Update{5.0, true, false, 0},
  };
  auto& reactive = isolate.reactivity();
  for (const auto& update : updates) {
    const std::array arguments{Value::Double(update.signal), Value::Boolean(update.refresh)};
    const auto written = ExecuteNativeFunction(**instance, *write, arguments);
    ASSERT_TRUE(written.Succeeded()) << written.message;
    const auto result = update.signal + 2.5;
    EXPECT_EQ(written.value.AsDouble(), update.refresh ? result : 0.0);
    isolate.heap().Collect();
    isolate.native_control().SetDebugger(update.debugger_attached ? &debugger : nullptr);
    reactive.ResetStatistics();
    const auto pumped = isolate.scheduler().PumpOne();
    isolate.native_control().SetDebugger(nullptr);
    EXPECT_EQ(pumped, FuturePumpStep::Executed);
    EXPECT_EQ(reactive.statistics().computed_evaluations, update.evaluations);
    EXPECT_EQ(reactive.statistics().watch_callback_attempts, 0U);
    const auto value = ExecuteNativeFunction(**instance, *verify);
    ASSERT_TRUE(value.Succeeded()) << value.message;
    EXPECT_EQ(value.value.AsDouble(), result);
  }
}

TEST_F(ReactiveAotTest, ComputedArrayProjectionRefreshesAndPreservesIndexFailures) {
  using namespace vela::runtime;
  const auto plans = REACTIVITY_IMAGE()->functions.values();
  const auto projection = std::ranges::find_if(plans, [](const NativeFunctionDescription& entry) {
    return entry.reactive_read != nullptr &&
           entry.reactive_read->kind == NativeReactiveRead::Kind::ComputedArrayElement;
  });
  ASSERT_NE(projection, plans.end());
  EXPECT_EQ(projection->reactive_read->operand_kind, NativeReactiveRead::OperandKind::Capture);
  EXPECT_EQ(projection->reactive_read->operand, 1U);
  const auto run = (*instance)->FindFunction("computedArrayProjection");
  ASSERT_TRUE(run);
  const std::array arguments{Value::Integer(1)};
  const auto result = ExecuteNativeFunction(**instance, *run, arguments);
  ASSERT_TRUE(result.Succeeded()) << result.message;
  EXPECT_EQ(result.value.AsDouble(), 43.0);
}

TEST_F(ReactiveAotTest, ReadyReadWatchReportsARefreshedFailureAndRecovers) {
  using namespace vela::runtime;
  const auto setup = (*instance)->FindFunction("failingReadSetup");
  const auto write = (*instance)->FindFunction("failingReadWrite");
  ASSERT_TRUE(setup && write);
  const auto initial = ExecuteNativeFunction(**instance, *setup);
  ASSERT_TRUE(initial.Succeeded()) << initial.message;
  std::uint32_t errors = 0;
  isolate.scheduler().SetUnhandledErrorHandler([&](const Future&, Value) { ++errors; });
  struct Update final {
    bool failing;
    double signal;
    std::uint64_t evaluations;
  };
  constexpr std::array updates{Update{true, 43.0, 1}, Update{false, 44.0, 1},
                               Update{false, 45.0, 0}};
  for (const auto& update : updates) {
    const std::array arguments{Value::Boolean(update.failing), Value::Double(update.signal)};
    const auto read = ExecuteNativeFunction(**instance, *write, arguments);
    ASSERT_TRUE(read.Succeeded()) << read.message;
    EXPECT_EQ(read.value.AsDouble(), update.failing ? -1.0 : update.signal);
    isolate.reactivity().ResetStatistics();
    EXPECT_EQ(isolate.scheduler().PumpOne(), FuturePumpStep::Executed);
    EXPECT_EQ(isolate.reactivity().statistics().computed_evaluations, update.evaluations);
    EXPECT_EQ(errors, 1U);
  }
}

TEST_F(ReactiveAotTest, CountedWatchConsumesFixedVersionsAndReportsOverflowInOrder) {
  using namespace vela::runtime;
  const auto setup = (*instance)->FindFunction("countedWatchSetup");
  const auto write = (*instance)->FindFunction("countedWatchWrite");
  const auto replace = (*instance)->FindFunction("countedWatchReplace");
  const auto count = (*instance)->FindFunction("countedWatchCount");
  ASSERT_TRUE(setup && write && replace && count);
  std::vector<std::string> errors;
  isolate.scheduler().SetUnhandledErrorHandler([&](const Future& future, Value) {
    const auto failure = future.error_diagnostic();
    if (failure) {
      errors.push_back(failure->message);
    }
  });
  ASSERT_TRUE(ExecuteNativeFunction(**instance, *setup).Succeeded());
  constexpr auto kMax = std::numeric_limits<std::int64_t>::max();
  struct Update final {
    double source;
    std::int64_t starting_count;
    std::int64_t expected_count;
    std::size_t reported;
  };
  constexpr std::array updates{
      Update{1.0, 41, 41, 0},
      Update{4.0, 41, 42, 0},
      Update{8.0, kMax, kMax, 1},
      Update{12.0, 41, 42, 1},
  };
  for (const auto& update : updates) {
    const std::array replacement{Value::Integer(update.starting_count)};
    const std::array argument{Value::Double(update.source)};
    ASSERT_TRUE(ExecuteNativeFunction(**instance, *replace, replacement).Succeeded());
    ASSERT_TRUE(ExecuteNativeFunction(**instance, *write, argument).Succeeded());
    isolate.heap().Collect();
    EXPECT_EQ(isolate.scheduler().PumpOne(FuturePumpMode::ReadyWork), FuturePumpStep::Executed);
    const auto read = ExecuteNativeFunction(**instance, *count);
    ASSERT_TRUE(read.Succeeded()) << read.message;
    EXPECT_EQ(read.value.AsInteger(), update.expected_count);
    EXPECT_EQ(errors.size(), update.reported);
  }
  ASSERT_EQ(errors.size(), 1U);
  EXPECT_NE(errors.front().find("integer overflow"), std::string::npos);
}

TEST_F(ReactiveAotTest, ReadyPumpDrainsMicrotasksBeforeTheNextReactiveWave) {
  using namespace vela::runtime;
  const auto setup = (*instance)->FindFunction("readyWaveSetup");
  const auto write = (*instance)->FindFunction("readyWaveWrite");
  const auto read = (*instance)->FindFunction("readyWaveRead");
  ASSERT_TRUE(setup && write && read);
  ASSERT_TRUE(ExecuteNativeFunction(**instance, *setup).Succeeded());
  auto& scheduler = isolate.scheduler();
  for (const bool queue_first : {false, true}) {
    SCOPED_TRACE(queue_first);
    const std::array args{Value::Integer(queue_first ? 3 : 1), Value::Boolean(queue_first)};
    ASSERT_TRUE(ExecuteNativeFunction(**instance, *write, args).Succeeded());
    EXPECT_EQ(scheduler.PumpOne(FuturePumpMode::ReadyWork), FuturePumpStep::Executed);
    const auto result = ExecuteNativeFunction(**instance, *read);
    ASSERT_TRUE(result.Succeeded()) << result.message;
    EXPECT_EQ(result.value.AsInteger(), queue_first ? 4123 : 123);
    EXPECT_EQ(scheduler.PumpOne(FuturePumpMode::ReadyWork), FuturePumpStep::Idle);
  }
}

TEST_F(ReactiveAotTest, RepeatedSignalSumPreservesTheOriginalFloatingPointAdditionOrder) {
  using namespace vela::runtime;
  const std::array argument{Value::Double(0.1)};
  for (const auto* name : {"repeatedSignalSum", "repeatedConditionalSum"}) {
    SCOPED_TRACE(name);
    const auto function = (*instance)->FindFunction(name);
    ASSERT_TRUE(function);
    const auto result = ExecuteNativeFunction(**instance, *function, argument);
    ASSERT_TRUE(result.Succeeded()) << result.message;
    ASSERT_TRUE(result.value.IsDouble());
    EXPECT_EQ(result.value.AsDouble(), 3.0000000000000013);
  }
}

TEST_F(ReactiveAotTest, GlobalSignalSumRefreshesDormantCachesAndRecollectsChangedArrayInputs) {
  using namespace vela::runtime;
  const auto& image = *REACTIVITY_IMAGE();
  ASSERT_TRUE(std::ranges::any_of(image.functions.values(), [](const auto& function) {
    const auto* read = function.reactive_read;
    return read != nullptr && read->kind == NativeReactiveRead::Kind::GlobalSignalSum;
  }));
  const auto function = (*instance)->FindFunction("globalSignalSum");
  ASSERT_TRUE(function);
  const auto result = ExecuteNativeFunction(**instance, *function);
  ASSERT_TRUE(result.Succeeded()) << result.message;
  ASSERT_TRUE(result.value.IsDouble());
  EXPECT_EQ(result.value.AsDouble(), 42.0);
}

TEST_F(ReactiveAotTest, AdditionSegmentValidatesOnlyTheRequestedPrefixAfterEachBatchWrite) {
  using namespace vela::runtime;
  const auto call = [&](std::string_view name) {
    SCOPED_TRACE(name);
    const auto function = (*instance)->FindFunction(name);
    ASSERT_TRUE(function);
    const auto result = ExecuteNativeFunction(**instance, *function);
    ASSERT_TRUE(result.Succeeded()) << result.message;
    EXPECT_EQ(result.value.AsInteger(), 42);
  };
  call("additionSetup");
  auto& reactive = isolate.reactivity();
  reactive.ResetStatistics();
  call("additionReadPrefix");
  EXPECT_EQ(reactive.statistics().computed_evaluations, 4U);
  EXPECT_EQ(isolate.scheduler().PumpOne(), FuturePumpStep::Executed);
  EXPECT_EQ(reactive.statistics().computed_evaluations, 7U);
  call("additionVerify");
}

TEST_F(ReactiveAotTest, SharedValidationSkipsDeepChainAndSurvivesInBatchReadsAndFanout) {
  using namespace vela::runtime;
  class Observer final : public NativeDebugger {
   public:
    void AtSafepoint(const NativeDebugContext&) noexcept override {}
  } debugger;
  constexpr std::int64_t kDepth = 64;
  auto call = [&](std::string_view name, std::span<const Value> arguments = {}) {
    SCOPED_TRACE(name);
    const auto function = (*instance)->FindFunction(name);
    ASSERT_TRUE(function);
    const auto result = ExecuteNativeFunction(**instance, *function, arguments);
    ASSERT_TRUE(result.Succeeded()) << result.message;
    EXPECT_EQ(result.value.AsInteger(), 42);
  };
  const std::array depth{Value::Integer(kDepth)};
  call("validationSetup", depth);
  auto& reactive = isolate.reactivity();
  reactive.ResetStatistics();
  const std::array first{Value::Double(1.0), Value::Boolean(false)};
  call("validationWrite", first);
  EXPECT_EQ(isolate.scheduler().PumpOne(), FuturePumpStep::Executed);
  EXPECT_EQ(reactive.statistics().computed_evaluations, 2U);
  EXPECT_EQ(reactive.statistics().dependency_checks, 0U);

  const std::array debugged{Value::Double(1.5), Value::Boolean(false)};
  call("validationWrite", debugged);
  reactive.ResetStatistics();
  isolate.native_control().SetDebugger(&debugger);
  EXPECT_EQ(isolate.scheduler().PumpOne(), FuturePumpStep::Executed);
  isolate.native_control().SetDebugger(nullptr);
  EXPECT_EQ(reactive.statistics().computed_evaluations, 2U);
  EXPECT_GT(reactive.statistics().dependency_checks, 0U);

  const std::array intermediate{Value::Double(2.0), Value::Boolean(true)};
  call("validationWrite", intermediate);
  reactive.ResetStatistics();
  EXPECT_EQ(isolate.scheduler().PumpOne(), FuturePumpStep::Executed);
  EXPECT_EQ(reactive.statistics().computed_evaluations, 2U);
  EXPECT_EQ(reactive.statistics().dependency_checks, 0U);
  const std::array unbranched{Value::Integer(kDepth), Value::Integer(0)};
  call("validationVerify", unbranched);

  const std::array pending{Value::Double(4.0), Value::Boolean(false)};
  call("validationWrite", pending);
  call("validationAddBranch");
  EXPECT_EQ(isolate.scheduler().PumpOne(), FuturePumpStep::Executed);
  call("validationVerify", unbranched);

  const std::array branched{Value::Double(5.0), Value::Boolean(false)};
  call("validationWrite", branched);
  EXPECT_EQ(isolate.scheduler().PumpOne(), FuturePumpStep::Executed);
  const std::array verified{Value::Integer(kDepth), Value::Integer(1)};
  call("validationVerify", verified);
  call("validationDispose");
  isolate.heap().Collect();
  EXPECT_EQ(reactive.graph()->observer_count(), 0U);
  EXPECT_EQ(reactive.graph()->edge_count(), 0U);
}

TEST_F(ReactiveAotTest, StreamedReductionRetainsMapperReferencesAndReactiveReadsAcrossCollection) {
  for (const auto* name : {"streamedReduction", "forwardedReduction", "forwardedReductionFailure",
                           "boundReaderSum"}) {
    SCOPED_TRACE(name);
    const auto function = (*instance)->FindFunction(name);
    ASSERT_TRUE(function);
    const auto result = vela::runtime::ExecuteNativeFunction(**instance, *function);
    ASSERT_TRUE(result.Succeeded()) << result.message;
    EXPECT_EQ(result.value.AsInteger(), 42);
    isolate.heap().Collect();
  }
}

TEST_F(ReactiveAotTest, ScopeDisposesChildrenAndPreservesItsStructResult) {
  const auto scope = (*instance)->FindFunction("scopeLifecycle");
  ASSERT_TRUE(scope);
  const auto scoped = vela::runtime::ExecuteNativeFunction(**instance, *scope);
  ASSERT_TRUE(scoped.Succeeded()) << scoped.message;
  EXPECT_EQ(scoped.value.AsInteger(), 42);
}

TEST_F(ReactiveAotTest, DynamicStructWritesAndWatchDeliveryRunWithoutCompilerState) {
  const auto calculate = (*instance)->FindFunction("calculate");
  const auto verify = (*instance)->FindFunction("verify");
  ASSERT_TRUE(calculate);
  ASSERT_TRUE(verify);
  const auto result = vela::runtime::ExecuteNativeFunction(**instance, *calculate);
  ASSERT_TRUE(result.Succeeded()) << result.message;
  EXPECT_EQ(result.value.AsInteger(), 42);
  EXPECT_EQ(vela::runtime::ExecuteNativeFunction(**instance, *verify).value.AsInteger(), 0);
  EXPECT_EQ(isolate.scheduler().PumpOne(), vela::runtime::FuturePumpStep::Executed);
  const auto delivered = vela::runtime::ExecuteNativeFunction(**instance, *verify);
  ASSERT_TRUE(delivered.Succeeded()) << delivered.message;
  EXPECT_EQ(delivered.value.AsInteger(), 42);
  const auto list_function = (*instance)->FindFunction("list");
  const auto argument_function = (*instance)->FindFunction("argument");
  ASSERT_TRUE(list_function);
  ASSERT_TRUE(argument_function);
  const auto list = vela::runtime::ExecuteNativeFunction(**instance, *list_function);
  ASSERT_TRUE(list.Succeeded()) << list.message;
  const vela::runtime::RootRange root(isolate.heap(), &list.value, 1, std::nullopt);
  const auto length = vela::runtime::ExecuteNativeFunction(**instance, *argument_function,
                                                          std::span(&list.value, 1));
  ASSERT_TRUE(length.Succeeded()) << length.message;
  EXPECT_EQ(length.value.AsInteger(), 2);
}

TEST_F(ReactiveAotTest, SharedConstantReaderSurvivesGcAndCovariantCall) {
  using namespace vela::runtime;
  const auto make = (*instance)->FindFunction("constantReader");
  const auto use = (*instance)->FindFunction("useConstantReader");
  ASSERT_TRUE(make && use);
  const auto first = ExecuteNativeFunction(**instance, *make);
  ASSERT_TRUE(first.Succeeded()) << first.message;
  isolate.heap().Collect();
  const auto bytes = isolate.heap().allocated_bytes();
  const auto second = ExecuteNativeFunction(**instance, *make);
  ASSERT_TRUE(second.Succeeded()) << second.message;
  EXPECT_EQ(first.value.AsObject(), second.value.AsObject());
  EXPECT_EQ(isolate.heap().allocated_bytes(), bytes);
  const auto result = ExecuteNativeFunction(**instance, *use, std::span(&second.value, 1));
  ASSERT_TRUE(result.Succeeded()) << result.message;
  EXPECT_EQ(result.value.AsInteger(), 42);
}

TEST_F(ReactiveAotTest, PublicListBindingReplaysFinalModelsAndRebindsWithGc) {
  vela::HandleScope scope(isolate);
  using Read = vela::ReactiveRead<vela::ReactiveList<std::int64_t>>;
  const auto factory = vela::Entry<Read()>::Bind(**instance, "makeRead");
  ASSERT_TRUE(factory);
  const auto read = factory->Call(scope);
  ASSERT_TRUE(read);
  std::vector<std::int64_t> model;
  std::uint32_t effects = 0;
  auto binding = vela::ReactiveListBinding<std::int64_t>::Subscribe(scope, *read, {
      .commit = [&](vela::HandleScope& handles,
                    const std::optional<vela::ReactiveListDelivery<std::int64_t>>& delivery)
          -> vela::Result<vela::ReactiveCommit> {
        auto next = model;
        isolate.heap().Collect();
        for (std::size_t index = 0; index < delivery->operation_count(); ++index) {
          const auto operation = delivery->Operation(index);
          if (!operation) { return std::unexpected(operation.error()); }
          if (operation->kind() == vela::ReactiveListOperationKind::ReplaceAll) {
            next.clear();
          } else {
            const auto first = next.begin() + operation->index();
            next.erase(first, first + operation->removed());
          }
          const auto offset = operation->kind() == vela::ReactiveListOperationKind::ReplaceAll
                                  ? 0U : operation->index();
          for (std::uint32_t element = 0; element < operation->length(); ++element) {
            const auto value = operation->Get(handles, element);
            if (!value) { return std::unexpected(value.error()); }
            next.insert(next.begin() + offset + element, *value);
          }
        }
        model = std::move(next);
        return vela::ReactiveCommit::Changed;
      },
      .effect = [&] { ++effects; }, .cleanup = {},
  });
  ASSERT_TRUE(binding);
  EXPECT_EQ(isolate.scheduler().PumpOne(), vela::runtime::FuturePumpStep::Executed);
  EXPECT_EQ(model, (std::vector<std::int64_t>{1, 2}));
  const auto change = vela::Entry<void()>::Bind(**instance, "change");
  ASSERT_TRUE(change);
  ASSERT_TRUE(change->Call(scope));
  EXPECT_EQ(isolate.scheduler().PumpOne(), vela::runtime::FuturePumpStep::Executed);
  EXPECT_EQ(model, (std::vector<std::int64_t>{40, 2, 3}));
  const auto replace = vela::Entry<void()>::Bind(**instance, "replace");
  ASSERT_TRUE(replace);
  ASSERT_TRUE(replace->Call(scope));
  EXPECT_EQ(isolate.scheduler().PumpOne(), vela::runtime::FuturePumpStep::Executed);
  EXPECT_EQ(model, (std::vector<std::int64_t>{42}));
  EXPECT_EQ(effects, 3U);
  binding->Dispose();
  EXPECT_EQ(isolate.scheduler().PumpOne(), vela::runtime::FuturePumpStep::Idle);
}
TEST_F(ReactiveAotTest, OrderedCoreDependenciesFailuresAndLastSubscriberSurviveGc) {
  std::uint32_t errors = 0;
  isolate.scheduler().SetUnhandledErrorHandler(
      [&](const vela::runtime::Future&, vela::runtime::Value) { ++errors; });
  using Pump = vela::runtime::FuturePumpStep;
  struct Step {
    std::string_view function;
    Pump pump;
    std::uint32_t errors;
  };
  constexpr std::array steps{
      Step{"coreSetup", Pump::Idle, 0},
      Step{"coreChange", Pump::Executed, 0},
      Step{"coreFail", Pump::Executed, 1},
      Step{"coreRetry", Pump::Executed, 2},
      Step{"coreRecover", Pump::Executed, 2},
      Step{"coreDispose", Pump::Idle, 2},
  };
  for (const auto& step : steps) {
    SCOPED_TRACE(step.function);
    const auto function = (*instance)->FindFunction(step.function);
    ASSERT_TRUE(function);
    const auto result = vela::runtime::ExecuteNativeFunction(**instance, *function);
    ASSERT_TRUE(result.Succeeded()) << result.message;
    EXPECT_EQ(result.value.AsInteger(), 42);
    isolate.heap().Collect();
    EXPECT_EQ(isolate.scheduler().PumpOne(), step.pump);
    EXPECT_EQ(errors, step.errors);
  }
  const auto& graph = *isolate.reactivity().graph();
  EXPECT_EQ(graph.observer_count(), 0U);
  EXPECT_EQ(graph.edge_count(), 0U);
}

struct DeepReactiveCall {
  vela::runtime::NativeInstance& instance;
  std::uint32_t function;
  vela::runtime::ExecutionResult result;
};

std::uint8_t InvokeDeepReactive(void* argument) noexcept {
  auto& call = *static_cast<DeepReactiveCall*>(argument);
  call.result = vela::runtime::ExecuteNativeFunction(call.instance, call.function);
  return static_cast<std::uint8_t>(call.result.status);
}

TEST_F(ReactiveAotTest, BorrowedUpdatesPreserveGcFailuresNestingAndReadonlyBoundaries) {
  using vela::ExecutionStatus;
  for (const auto* name : {"borrowedUpdateGc", "borrowedUpdateFailure", "borrowedUpdateNested",
                           "borrowedUpdateReadonly"}) {
    SCOPED_TRACE(name);
    const auto function = (*instance)->FindFunction(name);
    ASSERT_TRUE(function);
    const auto result = vela::runtime::ExecuteNativeFunction(**instance, *function);
    ASSERT_EQ(result.status, ExecutionStatus::Returned) << result.message;
    EXPECT_EQ(result.value.AsInteger(), 42);
    EXPECT_EQ(*isolate.heap().native_stack_roots_head(), nullptr);
    EXPECT_FALSE(isolate.native_control().HasHostBorrow());
    isolate.heap().Collect();
  }
}

TEST_F(ReactiveAotTest, CallerRootsKeepImmutableCapturesAndMutableSnapshotsAlive) {
  const auto factory = (*instance)->FindFunction("makeClosureRootReader");
  ASSERT_TRUE(factory);
  for (std::int64_t kind = 0; kind < 3; ++kind) {
    SCOPED_TRACE(kind);
    const std::array arguments{vela::runtime::Value::Integer(kind)};
    const auto closure = vela::runtime::ExecuteNativeFunction(**instance, *factory, arguments);
    ASSERT_TRUE(closure.Succeeded()) << closure.message;
    const vela::runtime::RootRange root(isolate.heap(), &closure.value, 1, std::nullopt);
    isolate.heap().Collect();
    const auto result = vela::runtime::ExecuteNativeCallable(**instance, closure.value);
    ASSERT_TRUE(result.Succeeded()) << result.message;
    EXPECT_EQ(result.value.AsInteger(), 42);
    EXPECT_EQ(*isolate.heap().native_stack_roots_head(), nullptr);
  }
}

TEST_F(ReactiveAotTest, TransientComputedKeepsCaptureRootsReadOnlyScopesAndOuterDependencies) {
  using vela::ExecutionStatus;
  using namespace vela::runtime;
  struct Case {
    std::string_view name;
    ExecutionStatus status;
  };
  constexpr std::array cases{
      Case{"transientCapture", ExecutionStatus::Returned},
      Case{"transientBounds", ExecutionStatus::IndexOutOfBounds},
      Case{"transientRejectedWrite", ExecutionStatus::ReactiveReadOnly},
      Case{"transientCollecting", ExecutionStatus::Returned},
  };
  for (const auto& test : cases) {
    SCOPED_TRACE(test.name);
    const auto function = (*instance)->FindFunction(test.name);
    ASSERT_TRUE(function);
    const auto result = ExecuteNativeFunction(**instance, *function);
    ASSERT_EQ(result.status, test.status) << result.message;
    if (result.Succeeded()) {
      EXPECT_EQ(result.value.AsDouble(), 42.0);
    } else {
      ASSERT_GE(result.stack_trace.size(), 3U);
      EXPECT_NE(result.stack_trace.front().line, 0U);
    }
    if (test.name != "transientCollecting") {
      EXPECT_EQ(isolate.reactivity().source_owner_count(), 0U);
    }
    EXPECT_EQ(isolate.reactivity().phase(), ReactivePhase::Execution);
    EXPECT_EQ(*isolate.heap().native_stack_roots_head(), nullptr);
    isolate.heap().Collect();
  }
}

TEST_F(ReactiveAotTest, DeepSegmentsPreserveGcRootsAndErrorsWithoutEvaluatingObsoleteBranches) {
  using vela::ExecutionStatus;
  auto& pool = isolate.native_control().state().stack_pool;
  struct Step { std::string_view name; ExecutionStatus status; };
  const std::array steps{
      Step{"deepSetup", ExecutionStatus::Returned},
      Step{"deepWork", ExecutionStatus::Returned},
      Step{"deepObsolete", ExecutionStatus::Returned},
      Step{"deepFail", ExecutionStatus::Thrown},
      Step{"deepRecover", ExecutionStatus::Returned},
      Step{"deepWork", ExecutionStatus::Returned},
  };
  for (const auto& step : steps) {
    SCOPED_TRACE(step.name);
    const auto function = (*instance)->FindFunction(step.name);
    ASSERT_TRUE(function);
    DeepReactiveCall call{**instance, *function, {}};
    ASSERT_EQ(pool.Invoke(&InvokeDeepReactive, &call), static_cast<std::uint8_t>(step.status));
    ASSERT_EQ(call.result.status, step.status) << call.result.message;
    if (step.status == ExecutionStatus::Returned) {
      EXPECT_EQ(call.result.value.AsInteger(), 42);
    } else {
      EXPECT_GE(call.result.stack_trace.size(), 768U);
    }
    isolate.heap().Collect();
    EXPECT_EQ(*isolate.heap().native_stack_roots_head(), nullptr);
    EXPECT_FALSE(isolate.native_control().HasHostBorrow());
  }
  EXPECT_GE(pool.segment_count(), 2U);
}
}  // namespace
'''
