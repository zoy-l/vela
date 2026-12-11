"""Eager async workloads for the production scheduler comparison."""

from tools.config import ROOT


DECLARATIONS = (ROOT / 'compiler/test_support/async_failure.vela').read_text(encoding='utf-8') + """
let productionThenValues: int[] = [];
external func productionDeadline(milliseconds: int): int;
external func productionArrived(deadline: int): void;
async func productionTask(input: Future<int>): Future<int> {
  const live = [40, 2];
  return await input + live[0] + live[1];
}
"""


def async_cases() -> list[dict]:
    records = []
    def add(name, kind, size, expected, body, setup=''):
        records.append(dict(name='async/' + name, kind=kind, size=size, expected=expected,
                            setup=setup, body=body, asynchronous=True))
    add('no_await', 'AsyncNoAwait', 1, 42, 'return 42;')
    add('completed_await', 'AsyncCompleted', 1, 42, 'return await Future.value(42);')
    add('suspend_resume', 'AsyncSuspend', 1, 42, 'return await Future.microtask(() => 42);')
    add('then_chain/64', 'AsyncChain', 64, 64,
        'productionThenValues.clear(); let task = Future.value(0); '
        'for (let i = 0; i < 64; i++) { task = task.then(value => { '
        'productionThenValues.push(value); return value + 1; }); } '
        'const result = await task; let total = 0; '
        'for (let i = 0; i < productionThenValues.length; i++) { total += productionThenValues[i]; } '
        'const callbacks = productionThenValues.length; productionThenValues.clear(); '
        'return result == 64 && callbacks == 64 && total == 2016 ? result : 0;',
        setup='productionThenValues = []; productionThenValues.reserve(size);')
    for count in (1, 100, 1000):
        add(f'concurrent/{count}', 'AsyncConcurrent', count, count * 42,
            'const producer = Completer<int>(); const tasks: Future<int>[] = []; '
            f'for (let i = 0; i < {count}; i++) {{ tasks.push(productionTask(producer.future)); }} '
            'Timer.after(0, (): void => { producer.complete(0); }); '
            'const values = await Future.wait(tasks); let total = 0; '
            'for (const value in values) { total += value; } return total;')
        add(f'timers/{count}', 'AsyncTimers', count, count,
            f'let total = 0; for (let i = 0; i < {count}; i++) {{ '
            'Timer.after(0, (): void => { total++; }); } await sleep(0); return total;')
        add(f'cancel/timers/{count}', 'AsyncTimerCancel', count, 42,
            f'let total = 42; for (let i = 0; i < {count}; i++) {{ '
            'const timer = Timer.after(0, (): void => { total = 0; }); timer.cancel(); } await sleep(0); return total;')
        add(f'timers/deadline/{count}', 'AsyncDeadline', count, count,
            f'let total = 0; for (let i = 0; i < {count}; i++) {{ const target = productionDeadline(1); '
            'Timer.after(1, (): void => { productionArrived(target); total++; }); } await sleep(1); return total;')
    add('failure/propagate', 'AsyncFailure', 1, 42,
        "try { return await forwardingStage(); } catch (error: AsyncFailure) { return error.code == 42 && error.message == 'failed' ? 42 : 0; }")
    add('failure/recover', 'AsyncRecover', 1, 42,
        "return await Future.error<int>(AsyncFailure(code: 42, message: 'failed')).catchError((error: AsyncFailure) => error.message == 'failed' ? error.code : 0);")
    add('failure/finally', 'AsyncFinally', 1, 42,
        "let finalized = false; try { await Future.error<int>(AsyncFailure(code: 42, message: 'failed')).whenComplete((): void => { finalized = true; }); return 0; } catch (error: AsyncFailure) { return finalized && error.code == 42 && error.message == 'failed' ? 42 : 0; }")
    add('failure/wait_cleanup', 'AsyncWaitFailure', 3, 42,
        "let sum = 0; const later = Completer<int>(); const tasks: Future<int>[] = [Future.value(20), Future.error<int>(AsyncFailure(code: 42, message: 'failed')), later.future]; "
        "try { await Future.wait(tasks, eagerError: true, cleanUp: (value): void => { sum += value; }); return 0; } catch (error: AsyncFailure) { if (error.code != 42 || error.message != 'failed') { return 0; } } later.complete(22); await later.future; return sum;")
    add('cancel/token', 'AsyncCancelToken', 1, 42,
        'const token = CancellationToken(); if (token.isCancelled) { return 0; } token.cancel(); token.cancel(); return token.isCancelled ? 42 : 0;')
    add('timeout/replacement', 'AsyncTimeout', 1, 42,
        'return await Completer<int>().future.timeout(0, onTimeout: () => 42);')
    return records
