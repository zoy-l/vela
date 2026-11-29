"""Bounded retained object graphs with repeated replacement and complete validation."""

DECLARATIONS = """
class ChurnRecord { generation: int; text: string; values: int[]; }
let churnRing: ChurnRecord[] = [];
let churnSequence: int = 0;
let churnMap: Map<int, int> = Map<int, int>();
let churnSet: Set<int> = Set<int>();
let churnProducers: Completer<int>[] = [];
let churnTasks: Future<int>[] = [];
async func retainedChurnTask(input: Future<int>, generation: int): Future<int> {
  const live = [generation, 42];
  await input;
  return live[0] - generation + live[1];
}
"""

CLEANUP = """
export func cleanupNone(): void {}
export func cleanupRing(): void { churnRing = []; churnSequence = 0; }
export func cleanupCollections(): void { churnMap = Map<int, int>(); churnSet = Set<int>(); churnSequence = 0; }
export async func cleanupTasks(): Future<void> {
  for (const producer in churnProducers) { producer.complete(0); }
  const values = await Future.wait(churnTasks);
  for (const value in values) { if (value != 42) { throw Error(message: 'Retained task cleanup mismatch'); } }
  churnProducers = []; churnTasks = [];
  churnSequence = 0;
}
"""


def churn_cases() -> list[dict]:
    records = []
    for width in (64, 1024):
        body = f"""
const generation = churnSequence % 257;
const values: int[] = [];
for (let i = 0; i < {width}; i++) {{ values.push(generation + i); }}
const record = ChurnRecord(generation: generation,
  text: 'production-record-' + generation.toString(), values: values);
const slot = churnSequence % 64;
if (churnRing.length < 64) {{ churnRing.push(record); }} else {{ churnRing[slot] = record; }}
churnSequence++;
for (let i = 0; i < churnRing.length; i++) {{
  const item = churnRing[i];
  const last = churnSequence - 1;
  const expected = last - ((last - i) % 64);
  if (item.generation != expected % 257) {{ return 0; }}
  if (item.text != 'production-record-' + item.generation.toString() || item.values.length != {width}) {{ return 0; }}
  for (let j = 0; j < item.values.length; j++) {{
    if (item.values[j] != item.generation + j) {{ return 0; }}
  }}
}}
return 42;
"""
        records.append(dict(name=f'longrun/ring/{width}', kind='Churn', size=width, expected=42, cleanup='cleanupRing',
                            setup='churnRing = []; churnSequence = 0;', body=body))
    records.append(dict(name='longrun/collections', kind='ChurnCollections', size=64, expected=42, cleanup='cleanupCollections',
        setup='churnSequence = 0; churnMap = Map<int, int>(); churnSet = Set<int>();', body='''
const key = churnSequence % 257;
if (churnSequence >= 64) {
  const old = (churnSequence - 64) % 257;
  if (!churnMap.delete(old) || !churnSet.delete(old)) { return 0; }
}
churnMap.set(key, key + 1); churnSet.add(key); churnSequence++;
const keys = churnMap.keys(); const values = churnMap.values(); const members = churnSet.values();
const count = churnSequence < 64 ? churnSequence : 64;
if (keys.length != count || values.length != count || members.length != count) { return 0; }
for (let i = 0; i < count; i++) {
  const expected = (churnSequence - count + i) % 257;
  if (keys[i] != expected || members[i] != expected || values[i] != expected + 1) { return 0; }
}
return 42;
'''))
    records.append(dict(name='longrun/suspended_tasks', kind='ChurnSuspended', size=64, expected=42, cleanup='cleanupTasks',
        setup='churnSequence = 0; churnProducers = []; churnTasks = [];', asynchronous=True, body='''
const slot = churnSequence % 64;
if (churnTasks.length == 64) {
  churnProducers[slot].complete(0);
  if (await churnTasks[slot] != 42) { return 0; }
}
const producer = Completer<int>();
const task = retainedChurnTask(producer.future, churnSequence % 257);
if (churnTasks.length < 64) { churnProducers.push(producer); churnTasks.push(task); }
else { churnProducers[slot] = producer; churnTasks[slot] = task; }
churnSequence++;
return 42;
'''))
    import json
    source = json.dumps([dict(value=42, text='Vela') for _ in range(64)], separators=(',', ':'))
    records.append(dict(name='longrun/json_decode', kind='JsonArray', family='Churn', size=64,
        expected=46 * 64 * 65 // 2, setup='jsonSource = ' + json.dumps(source) + ';',
        body="const decoded = JSON.safeParse<JsonItem[]>(jsonSource); if (!decoded.success || decoded.value.length != 64) { return 0; } let rank = 0; let sum = 0; for (const item in decoded.value) { if (item.text != 'Vela') { return 0; } rank++; sum += rank * (item.value + item.text.length); } return sum;",
        json=dict(input=source, code='', path='', expected='', actual='', offset=-1)))
    return records
