"""Native Vela workload ports; no JavaScript reactive framework implementation."""

from pathlib import Path
import json

COMMON = r'''
external func benchmarkCheckpoint(): int;
class InputValue { signal value: double; }
class DerivedValue {
  const evaluate: () => double;
  computed value: double = this.evaluate();
}
class Counter { value: int = 0; }
let input = InputValue(value: 0.0);
const inputs: InputValue[] = [];
const reads: (() => double)[] = [];
const observers: WatchSubscription[] = [];
let last: () => double = () => 0.0;
let selected = 0;
let counter = Counter();
func observe(reader: () => double): void {
  observers.push(Reactive.watch((() => { reader(); return 0.0; })(), (current, previous) => {}));
}
func observeCounted(reader: () => double): void {
  observers.push(Reactive.watch((() => { reader(); counter.value++; return 0.0; })(), (a, b) => {}));
}
func busy(): void { let a = 0; for (let i = 0; i < 100; i++) { a++; } }
export func cleanup(): double {
  for (const observer in observers) { observer.dispose(); }
  observers.clear(); inputs.clear(); reads.clear(); last = () => 0.0;
  return 0.0;
}
export func count(): double { return counter.value.toDouble(); }
'''


def wrap(setup, write, read, extra='', verify='return 1.0;'):
    return COMMON + extra + '\n' + f'''
export func setup(): double {{ {setup} return 0.0; }}
func write(index: int): double {{ {write} return 0.0; }}
func read(): double {{ {read} }}
export func verify(): double {{ {verify} }}
'''


def kairo(name):
    start = 'input = InputValue(value: 0.0); const head = input; '
    update = 'Reactive.update(() => { input.value = index.toDouble(); });'
    extra = ''
    if name == 'avoidablePropagation':
        setup = start + '''
const c1 = DerivedValue(evaluate: () => head.value);
const c2 = DerivedValue(evaluate: () => { const unused = c1.value; return 0.0; });
const c3 = DerivedValue(evaluate: () => { busy(); return c2.value + 1.0; });
const c4 = DerivedValue(evaluate: () => c3.value + 2.0);
const c5 = DerivedValue(evaluate: () => c4.value + 3.0);
last = () => c5.value;
observers.push(Reactive.watch((() => { const v = c5.value; busy(); return 0.0; })(), (a, b) => {}));
'''
        plan = [[1, 6.0]] + [[i, 6.0] for i in range(1000)]
    elif name in ['deepPropagation', 'triangle']:
        depth = 50 if name == 'deepPropagation' else 10
        setup = start + 'let current: () => double = () => head.value;\n'
        setup += f'for (let index = 0; index < {depth}; index++) {{\n'
        if name == 'triangle':
            setup += 'reads.push(current);\n'
        setup += '''const previous = current;
const node = DerivedValue(evaluate: () => previous() + 1.0);
current = () => node.value;
}
'''
        if name == 'triangle':
            setup += '''const total = DerivedValue(evaluate: () => {
  return reads.map(reader => reader()).reduce((sum, value) => sum + value, 0.0);
}); last = () => total.value; observe(last);'''
            plan = [[1, 55.0]] + [[i, float(45 + i * 10)] for i in range(100)]
        else:
            setup += 'last = current; observeCounted(last);'
            plan = [[1, None]] + [[i, float(i + 50)] for i in range(50)]
    elif name == 'broadPropagation':
        setup = start + '''for (let index = 0; index < 50; index++) {
const offset = index.toDouble();
const first = DerivedValue(evaluate: () => head.value + offset);
const second = DerivedValue(evaluate: () => first.value + 1.0);
const reader: () => double = () => second.value;
observe(reader); last = reader;
}'''
        plan = [[1, None]] + [[i, float(i + 50)] for i in range(50)]
    elif name == 'diamond':
        setup = start + '''for (let index = 0; index < 5; index++) {
const node = DerivedValue(evaluate: () => head.value + 1.0); reads.push(() => node.value);
}
const total = DerivedValue(evaluate: () => {
return reads.map(reader => reader()).reduce((sum, value) => sum + value, 0.0);
}); last = () => total.value; observe(last);'''
        plan = [[1, 10.0]] + [[i, float(5 * (i + 1))] for i in range(500)]
    elif name == 'repeatedObservers':
        setup = start + '''const total = DerivedValue(evaluate: () => {
let value = 0.0; for (let i = 0; i < 30; i++) { value += head.value; } return value;
}); last = () => total.value; observe(last);'''
        plan = [[1, 30.0]] + [[i, float(i * 30)] for i in range(100)]
    elif name == 'unstable':
        setup = start + '''const twice = DerivedValue(evaluate: () => head.value * 2.0);
const inverse = DerivedValue(evaluate: () => -head.value);
const total = DerivedValue(evaluate: () => {
let value = 0.0;
for (let i = 0; i < 20; i++) { value += head.value.toInt() % 2 != 0 ? twice.value : inverse.value; }
return value;
}); last = () => total.value; observe(last);'''
        plan = [[1, 40.0]] + [[i, float(i * 40 if i % 2 else i * -20)] for i in range(100)]
    elif name == 'mux':
        extra = '''class Snapshot {
const sources: InputValue[];
computed values: double[] {
  const output: double[] = []; for (const source in this.sources) { output.push(source.value); }
  return output;
}
}
'''
        setup = '''for (let index = 0; index < 100; index++) { inputs.push(InputValue(value: 0.0)); }
const snapshot = Snapshot(sources: inputs);
for (let index = 0; index < 100; index++) {
  const slot = index;
  const split = DerivedValue(evaluate: () => snapshot.values[slot]);
  const leaf = DerivedValue(evaluate: () => split.value + 1.0);
  const reader: () => double = () => leaf.value;
  reads.push(reader); observe(reader);
}
last = () => reads[selected]();'''
        update = '''selected = index % 10;
Reactive.update(() => { inputs[selected].value = (index < 10 ? selected : selected * 2).toDouble(); });'''
        plan = [[i, float(i + 1)] for i in range(10)] + [[i + 10, float(i * 2 + 1)] for i in range(10)]
    else:
        raise ValueError(name)
    if name not in ['avoidablePropagation', 'mux']:
        setup = setup.replace('observe(last)', 'observeCounted(last)').replace('observe(reader)', 'observeCounted(reader)')
    return wrap(setup, update, 'return last();', extra), dict(mode='kairo', outer=1000, plan=plan)


def mol():
    extra = '''
class Point { const x: double; }
func fib(n: int): int { return n < 2 ? 1 : fib(n - 1) + fib(n - 2); }
func hard(n: double): double { return n + fib(16).toDouble(); }
class MolState {
 signal a: double = 0.0; signal b: double = 0.0;
 computed c: double = (this.a.toInt() % 2 + this.b.toInt() % 2).toDouble();
 computed d: Point[] {
   const values: Point[] = [];
   for (let i = 0; i < 5; i++) { values.push(Point(x: i.toDouble() + (this.a.toInt() % 2).toDouble() - (this.b.toInt() % 2).toDouble())); }
   return values;
 }
 computed e = hard(this.c + this.a + this.d[0].x);
 computed f: double { const x = this.d[2].x; return hard(x != 0.0 ? x : this.b); }
 computed g: double { const first = this.c; const second = this.c; return first + (second != 0.0 ? second : (this.e.toInt() % 2).toDouble()) + this.d[4].x + this.f; }
}
class Observed { h: double = 0.0; g: double = 0.0; j: double = 0.0; }
let model = MolState(); let observed = Observed();
'''
    setup = '''model = MolState(); observed = Observed();
observers.push(Reactive.watch((() => { observed.h = hard(model.g); return 0.0; })(), (a, b) => {}));
observers.push(Reactive.watch((() => { observed.g = model.g; return 0.0; })(), (a, b) => {}));
observers.push(Reactive.watch((() => { observed.j = hard(model.f); return 0.0; })(), (a, b) => {}));
'''
    write = '''const i = index / 2;
Reactive.update(() => {
 if (index % 2 == 0) { model.b = 1.0; model.a = (1 + i * 2).toDouble(); }
 else { model.a = (2 + i * 2).toDouble(); model.b = 2.0; }
});'''
    verify = 'return observed.h == 3201.0 && observed.g == 1604.0 && observed.j == 3196.0 ? 1.0 : 0.0;'
    return wrap(setup, write, 'return observed.g;', extra, verify), dict(mode='mol', iterations=10000)


def s_case(kind, n_in=0, n_out=0):
    count = 100000
    if kind == 'createDataSignals':
        read = f'''const values: InputValue[] = [];
for (let i = 0; i < {count}; i++) {{ values.push(InputValue(value: i.toDouble())); }}
let value = 0.0; for (const input in values) {{ value += input.value; }} return value;'''
        return wrap('', '', read), dict(mode='create', expected=count*(count-1)/2)
    groups = max(1, count // max(n_in, n_out))
    if kind == 'create':
        read = f'''const sources: InputValue[] = [];
for (let i = 0; i < {groups*n_in}; i++) {{ sources.push(InputValue(value: 1.0)); }}
let sum = 0.0;
for (let group = 0; group < {groups}; group++) {{
 const start = group * {n_in};
 for (let out = 0; out < {n_out}; out++) {{
  const node = DerivedValue(evaluate: () => {{
   let value = 0.0; for (let i = 0; i < {n_in}; i++) {{ value += sources[start + i].value; }} return value;
  }}); sum += node.value;
 }}
}} return sum;'''
        return wrap('', '', read), dict(mode='create', expected=float(groups*n_out*n_in))
    writes = max(2, count*4 // max(n_in, n_out))
    setup = f'''for (let i = 0; i < {n_in}; i++) {{ inputs.push(InputValue(value: 1.0)); }}
for (let i = 0; i < {n_out}; i++) {{
 const node = DerivedValue(evaluate: () => {{ let sum = 0.0; for (const source in inputs) {{ sum += source.value; }} return sum; }});
 const reader: () => double = () => node.value;
 reads.push(reader); const initial = reader();
}}'''
    write = 'Reactive.update(() => { inputs[0].value = index.toDouble(); });'
    read = 'let sum = 0.0; for (const reader in reads) { sum += reader(); } return sum;'
    return wrap(setup, write, read), dict(mode='update', iterations=writes,
        expected=float(n_out*(writes*(writes-1)//2+writes*(n_in-1))))


RNG = r'''
// xoshiro128** test-data generator, random 5.5.1, MIT, Travis Fischer.
// Copyright (c) 2024 Travis Fischer
// Permission is hereby granted, free of charge, to any person obtaining a copy
// of this software and associated documentation files (the "Software"), to deal
// in the Software without restriction, including without limitation the rights
// to use, copy, modify, merge, publish, distribute, sublicense, and/or sell
// copies of the Software, and to permit persons to whom the Software is
// furnished to do so, subject to the following conditions:
// The above copyright notice and this permission notice shall be included in all
// copies or substantial portions of the Software.
// THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
// IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
// FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT. IN NO EVENT SHALL THE
// AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER
// LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING FROM,
// OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS IN THE
// SOFTWARE.
class SeedRandom {
 a: int; b: int; c: int; d: int;
 rotate(x: int, shift: int): int { return ((x << shift) | (x >> (32 - shift))) & 4294967295; }
 nextWord(): int {
   const result = (this.rotate((this.b * 5) & 4294967295, 7) * 9) & 4294967295;
   const t = (this.b << 9) & 4294967295;
   this.c ^= this.a; this.d ^= this.b; this.b ^= this.c; this.a ^= this.d; this.c ^= t;
   this.d = this.rotate(this.d, 11); return result;
 }
 next(): double {
   const high = this.nextWord() >> 5; const low = this.nextWord() >> 6;
   return (high * 67108864 + low).toDouble() / 9007199254740992.0;
 }
}
func mul32(a: int, b: int): int {
 return ((a & 65535) * b + ((((a >> 16) * b) & 65535) << 16)) & 4294967295;
}
func makeRandom(): SeedRandom {
 let a = 1779033703; let b = 3144134277; let c = 1013904242; let d = 2773480762;
 const codes: int[] = [115, 101, 101, 100];
 for (const code in codes) {
  a = b ^ mul32(a ^ code, 597399067); b = c ^ mul32(b ^ code, 2869860233);
  c = d ^ mul32(c ^ code, 951274213); d = a ^ mul32(d ^ code, 2716044179);
 }
 a = mul32(c ^ (a >> 18), 597399067); b = mul32(d ^ (b >> 22), 2869860233);
 c = mul32(a ^ (c >> 17), 951274213); d = mul32(b ^ (d >> 19), 2716044179);
 a ^= b ^ c ^ d; b ^= a; c ^= a; d ^= a;
 return SeedRandom(a: a, b: b, c: c, d: d);
}
class StaticSum {
 const sources: (() => double)[]; const counter: Counter;
 computed value: double {
  this.counter.value++;
  let total = 0.0; for (const source in this.sources) { total += source(); } return total;
 }
}
class DynamicSum {
 const sources: (() => double)[]; const counter: Counter;
 computed value: double {
  this.counter.value++;
  let total = this.sources[0]();
  const shouldDrop = (total.toInt() & 1) != 0;
  const drop = total.toInt() % (this.sources.length - 1);
  for (let i = 1; i < this.sources.length; i++) {
   if (shouldDrop && i - 1 == drop) { continue; }
   total += this.sources[i]();
  }
  return total;
 }
}
'''


def dynamic(width, layers, static_fraction, sources, fraction, iterations, expected):
    skipped = int(width*(1-fraction)+0.5)
    setup = f'''counter = Counter();
let previous: (() => double)[] = [];
for (let i = 0; i < {width}; i++) {{
 const input = InputValue(value: i.toDouble()); inputs.push(input); previous.push(() => input.value);
}}
const random = makeRandom();
for (let layer = 0; layer < {layers-1}; layer++) {{
 const row: (() => double)[] = [];
 for (let index = 0; index < {width}; index++) {{
  const parents: (() => double)[] = [];
  for (let i = 0; i < {sources}; i++) {{ parents.push(previous[(index + i) % {width}]); }}
  if (random.next() < {float(static_fraction)}) {{
   const node = StaticSum(sources: parents, counter: counter); row.push(() => node.value);
  }} else {{
   const node = DynamicSum(sources: parents, counter: counter); row.push(() => node.value);
  }}
 }}
 graphRows.push(row); previous = row;
}}
for (const reader in previous) {{ reads.push(reader); }}
const selection = makeRandom();
for (let i = 0; i < {skipped}; i++) {{
 const remove = (selection.next() * reads.length.toDouble()).toInt(); reads.splice(remove, 1);
}}
for (const reader in reads) {{ observe(reader); }}
'''
    write = f'''Reactive.update(() => {{
 const source = index % {width}; inputs[source].value = (index + source).toDouble();
 for (const reader in reads) {{ const value = reader(); }}
}});'''
    read = 'let sum = 0.0; for (const reader in reads) { sum += reader(); } return sum;'
    extra = RNG + '\nconst graphRows: (() => double)[][] = [];\n'
    source = wrap(setup, write, read, extra)
    source = source.replace('observers.clear(); inputs.clear(); reads.clear();',
                            'observers.clear(); inputs.clear(); reads.clear(); graphRows.clear();')
    return source, dict(mode='dynamic', iterations=iterations, expected=expected)


def cellx(depth):
    def reference(values):
        a,b,c,d=values
        for _ in range(depth): a,b,c,d=b,a-c,b+d,c
        return [float(a),float(b),float(c),float(d)]
    before, after = reference([1,2,3,4]),reference([4,3,2,1])
    extra = 'let before: double[] = []; let after: double[] = []; let beforeRead = false;'
    setup = f'''for (let i = 0; i < 4; i++) {{ inputs.push(InputValue(value: (i + 1).toDouble())); }}
let previous: (() => double)[] = [];
for (const source in inputs) {{ previous.push(() => source.value); }}
for (let level = 0; level < {depth}; level++) {{
 const parent = previous;
 const n1 = DerivedValue(evaluate: () => parent[1]());
 const n2 = DerivedValue(evaluate: () => parent[0]() - parent[2]());
 const n3 = DerivedValue(evaluate: () => parent[1]() + parent[3]());
 const n4 = DerivedValue(evaluate: () => parent[2]());
 const row: (() => double)[] = [() => n1.value, () => n2.value, () => n3.value, () => n4.value];
 for (const reader in row) {{ observe(reader); }}
 for (const reader in row) {{ const initial = reader(); }}
 previous = row;
}}
for (const reader in previous) {{ reads.push(reader); }} beforeRead = false;'''
    write = '''Reactive.update(() => {
inputs[0].value = 4.0; inputs[1].value = 3.0; inputs[2].value = 2.0; inputs[3].value = 1.0;
});'''
    read = '''const values: double[] = [];
for (const reader in reads) { values.push(reader()); }
if (beforeRead) { after = values; } else { before = values; beforeRead = true; }
return 0.0;'''
    checks = [f'before[{i}] == {v}' for i,v in enumerate(before)] + [f'after[{i}] == {v}' for i,v in enumerate(after)]
    return wrap(setup, write, read, extra, 'return '+' && '.join(checks)+' ? 1.0 : 0.0;'), dict(mode='cellx', iterations=1)


def run_source(name, config):
    mode = config['mode']
    if mode == 'kairo':
        if name == 'mux':
            body = '''for (let index = 0; index < 10; index++) {
 write(index); benchmarkCheckpoint();
 if (read() != (index + 1).toDouble()) { throw Error(message: 'mux first pass'); }
}
for (let index = 0; index < 10; index++) {
 write(index + 10); benchmarkCheckpoint();
 if (read() != (index * 2 + 1).toDouble()) { throw Error(message: 'mux second pass'); }
}'''
        else:
            expressions = {
                'avoidablePropagation': (1000, '6.0'),
                'broadPropagation': (50, '(index + 50).toDouble()'),
                'deepPropagation': (50, '(index + 50).toDouble()'),
                'diamond': (500, '((index + 1) * 5).toDouble()'),
                'repeatedObservers': (100, '(index * 30).toDouble()'),
                'triangle': (100, '(45 + index * 10).toDouble()'),
                'unstable': (100, '(index % 2 != 0 ? index * 40 : index * -20).toDouble()'),
            }
            iterations, expected = expressions[name]
            initial = config['plan'][0][1]
            initial_check = '' if initial is None else (
                f"if (read() != {initial}) {{ throw Error(message: 'initial read'); }}")
            reset = '' if name == 'avoidablePropagation' else 'counter.value = 0;'
            body = f'''write(1); benchmarkCheckpoint(); {initial_check}
{reset}
for (let index = 0; index < {iterations}; index++) {{
 write(index); benchmarkCheckpoint();
 if (read() != {expected}) {{ throw Error(message: 'updated read'); }}
}}'''
        return f'''export func run(warmup: bool): double {{
 for (let round = 0; round < (warmup ? 1 : 1000); round++) {{ {body} }}
 return 0.0;
}}
'''
    if mode == 'mol':
        body = f'''for (let round = 0; round < (warmup ? 1 : {config['iterations']}); round++) {{
 const index = warmup ? 1 : round;
 write(index * 2); benchmarkCheckpoint();
 write(index * 2 + 1); benchmarkCheckpoint();
}} return 0.0;'''
    elif mode == 'update':
        body = f'''let sum = 0.0;
for (let index = 0; index < {config['iterations']}; index++) {{
 write(index);
 for (const reader in reads) {{ sum += reader(); }}
}} return sum;'''
    elif mode == 'create':
        body = 'return read();'
    elif mode == 'dynamic':
        body = f'''setup();
for (let index = 0; index < {config['iterations']}; index++) {{
 write(index); benchmarkCheckpoint();
}} return read();'''
    elif mode == 'cellx':
        body = 'read(); write(0); benchmarkCheckpoint(); read(); return 0.0;'
    else:
        raise ValueError(mode)
    return f'export func run(warmup: bool): double {{ {body} }}\n'


def generate(directory: Path):
    cases=[]
    def add(suite,name,generated):
        source,config=generated
        path=directory/(suite+'-'+name.replace(' ','_')+'.vela')
        # 宿主调用内禁止交付；返回后的一次有界回边消费已请求的安全点。
        source += '\n' + run_source(name, config).replace(
            'benchmarkCheckpoint();',
            'for (let checkpoint = benchmarkCheckpoint(); checkpoint > 0; checkpoint--) {}')
        path.write_text(source,encoding='utf-8',newline='\n')
        expected_count = {
            'broadPropagation': 2500.0, 'deepPropagation': 50.0, 'diamond': 500.0,
            'repeatedObservers': 100.0, 'triangle': 100.0, 'unstable': 100.0,
        }.get(name)
        cases.append(dict(suite=suite,name=name,source=path.name,
                          expected_count=expected_count,**config))
    for name in ['avoidablePropagation','broadPropagation','deepPropagation','diamond','mux','repeatedObservers','triangle','unstable']:
        add('kairo',name,kairo(name))
    add('mol','molBench',mol())
    add('s','createDataSignals',s_case('createDataSignals'))
    shapes=[(0,1),(1,1),(2,1),(4,1),(1000,1),(1,2),(1,4),(1,8),(1,1000)]
    for a,b in shapes: add('s',f'createComputations{a}to{b}',s_case('create',a,b))
    for a,b in shapes:
        if a>0 and b!=8: add('s',f'updateComputations{a}to{b}',s_case('update',a,b))
    configs=[('simple component',10,5,1,2,.2,600000,19199828.0),
             ('dynamic component',10,10,.75,6,.2,15000,302310477860.0),
             ('large web app',1000,12,.95,4,1,7000,29355933696000.0),
             ('wide dense',1000,5,1,25,1,3000,1171484375000.0),
             ('deep',5,500,1,3,1,500,3.0239642676898464e241)]
    for name,w,l,s,n,r,i,e in configs: add('dynamic',name,dynamic(w,l,s,n,r,i,e))
    for depth in [10,20,30]: add('cellx',f'cellx{depth}',cellx(depth))
    assert len(cases)==34
    (directory/'cases.json').write_text(json.dumps(cases,indent=2)+'\n',encoding='utf-8',newline='\n')
    print('Generated',len(cases),'native Vela workloads')
    return cases


