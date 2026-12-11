"""Inventory and measure existing AOT/C++ suites without changing their timing contracts."""

from __future__ import annotations

import json
import math
from pathlib import Path
from statistics import mean, median, stdev
import subprocess

from tools.benchmark_report import MICROSECONDS, NATIVE_BASELINES, aot_comparison_report, checked_result, iteration_rows
from tools.config import ROOT, executable_name
from tools.native_class_benchmark_report import aggregate_native_class_results
from tools.reflection_benchmark_report import aggregate_reflection_results


REQUIRED_GROUPS = {
    'Set': ('containers/set_ops/' + operation for operation in (
        'build/', 'duplicates/', 'has_hit/', 'has_miss/', 'delete/', 'clear/', 'iterate/',
        'reinsert/', 'union/', 'intersection/', 'difference/', 'NaN_zero', 'numeric_kinds')),
    'Map operations': ('containers/map_ops/' + operation for operation in (
        'build/', 'duplicates/', 'get/', 'has_hit/', 'has_miss/', 'update/', 'delete/', 'clear/', 'keys/', 'iterate/', 'reinsert/')),
    'Map literal semantics': ('containers/map/',),
    'Array builtins': ('containers/array_ops/' + operation for operation in (
        'map/', 'reduce/', 'forEach/', 'some/', 'every/', 'findIndex/', 'sort/', 'fill/', 'slice/',
        'splice/', 'reverse/', 'push/', 'unshift/', 'pop/', 'shift/', 'clear/', 'reserve/')),
    'Array distributions/layouts': ('containers/array_ops/' + operation for operation in (
        'filter/0_percent/', 'filter/100_percent/', 'filter/captured/', 'filter/doubles/', 'filter/structs/',
        'map/captured/', 'map/doubles/', 'map/structs/', 'find/first/', 'find/middle/', 'includes/first/')),
    'String / Unicode': ('strings/' + operation for operation in (
        'concat/', 'interpolation/', 'join/', 'builder/', 'unicode/lower/', 'unicode/upper/',
        'unicode/code_points/', 'unicode/graphemes/', 'unicode/grapheme_slice/')),
    'Typed JSON extensions': ('json/' + operation for operation in (
        'scale/', 'escaped_text/', 'depth/', 'fields/', 'boundary/syntax', 'boundary/integer_overflow',
        'boundary/integer_underflow', 'boundary/double_overflow', 'boundary/int64_minimum', 'boundary/int64_maximum')),
    'Async lifecycle': ('async/' + operation for operation in (
        'failure/propagate', 'failure/recover', 'failure/finally', 'failure/wait_cleanup',
        'cancel/token', 'cancel/timers/', 'timeout/replacement', 'timers/deadline/')),
    'Retained-state workloads': iter(('longrun/ring/', 'longrun/collections', 'longrun/json_decode', 'longrun/suspended_tasks')),
}
REQUIRED_GROUPS = {name: tuple(prefixes) for name, prefixes in REQUIRED_GROUPS.items()}

REACTIVITY_COUNTERS = (
    'allocations_per_batch', 'allocated_bytes_per_batch', 'heap_peak_bytes',
    'node_evaluations_per_batch', 'user_computed_evaluations_per_batch',
    'dependency_checks', 'watch_callbacks', 'native_stack_segments', 'active_nodes',
    'reverse_edges', 'retained_delta_bytes', 'records', 'payload_bytes', 'versions',
    'live_before_ack_delta', 'allocations', 'allocation_bytes', 'seal_copy_bytes',
    'logical_insertions', 'logical_removals', 'live_after_ack_delta', 'model_bytes',
    'commits', 'effects', 'copy_bytes',
)


def list_cases(executable: Path, pattern: str) -> list[str]:
    names = subprocess.run([str(executable), '--benchmark_list_tests=true', '--benchmark_filter=' + pattern],
        cwd=ROOT, check=True, capture_output=True, text=True, encoding='utf-8').stdout.splitlines()
    if not names or len(names) != len(set(names)):
        raise ValueError(f'Empty or duplicate benchmark registry: {executable}')
    return names


def production_coverage(records: list[dict], registered: list[str]) -> list[dict]:
    names = [case['name'] for case in records]
    if len(names) != len(set(names)):
        raise ValueError('Duplicate generated production cases')
    expected = {f'production/{backend}/{name}/real_time' for name in names for backend in ('cpp', 'aot')}
    if set(registered) != expected:
        raise ValueError('Production registry differs from generated contracts')
    result = []
    for group, prefixes in REQUIRED_GROUPS.items():
        missing = [prefix for prefix in prefixes if not any(name.startswith(prefix) for name in names)]
        if missing:
            raise ValueError(f'{group}: uncovered contracts: {missing}')
        selected = [case for case in records if case['name'].startswith(prefixes)]
        paired = sum(case.get('ratio_comparable', True) for case in selected)
        result.append(dict(group=group, paired_workloads=paired,
                           unpaired_controls=len(selected) - paired,
                           required_contracts=list(prefixes)))
    return result


def existing_catalog(output: Path) -> dict:
    native = output / executable_name('vela_aot_benchmarks')
    runtime = output / executable_name('vela_benchmarks')
    definitions = [
        ('aot', native, r'^aot/(cpp|native)/'),
        ('native_free', native, r'^native/(cpp|aot)/'),
        ('native_class', native, r'^native_class/(aot|cpp_pointer|cpp_adapter)/'),
        ('reflection', runtime, r'^reflection/(cpp|aot)/'),
        ('callbacks', native, r'^interop/(cpp|aot)/saved_callback/'),
        ('reactivity', runtime, r'^reactivity/'),
    ]
    groups = {}
    for label, executable, pattern in definitions:
        names = list_cases(executable, pattern)
        if label == 'reactivity':
            groups[label] = dict(executable=str(executable), pattern=pattern, cases=names, pairs={},
                unpaired_controls=names, timing_unit='ns per benchmark iteration',
                scope='reactive JIT and shared-runtime controls; no independent C++ reference')
            continue
        pairs = {}
        for name in names:
            parts = name.split('/')
            mode = parts[1]
            if label == 'native_class':
                if mode == 'cpp_adapter':
                    continue
                workload = parts[-2]
                if mode == 'cpp_pointer':
                    for path in ('class', 'free'):
                        pairs.setdefault(path + '/' + workload, {})['cpp'] = name
                else:
                    pairs.setdefault('/'.join(parts[2:-1]), {})['aot'] = name
            else:
                backend = 'aot' if mode == 'native' else mode
                key = '/'.join(parts[2:]).removesuffix('/real_time')
                pairs.setdefault(key, {})[backend] = name
        paired = {key: value for key, value in pairs.items() if set(value) == {'cpp', 'aot'}}
        used = {name for pair in paired.values() for name in pair.values()}
        unpaired = sorted(set(names) - used)
        groups[label] = dict(executable=str(executable), pattern=pattern, cases=names, pairs=paired,
            unpaired_controls=unpaired, timing_unit='ns per call' if label in ('native_free', 'native_class') else 'ns per operation' if label == 'reflection' else 'ns per complete workload',
            scope='qualified reference' if label in ('reflection', 'callbacks') else 'native ABI direct-reference' if label in ('native_free', 'native_class') else 'paired workload; asyncWork is a shared-runtime control')
    return groups


def inventory(output: Path) -> dict:
    records = json.loads((output / 'gen/benchmarks/production_native/cases.json').read_text(encoding='utf-8'))
    registered = list_cases(output / executable_name('vela_production_benchmarks'), '^production/')
    existing = existing_catalog(output)
    paired_workloads = sum(case.get('ratio_comparable', True) for case in records)
    return dict(production_workloads=len(records), production_pairs=paired_workloads,
                production_controls=len(records) - paired_workloads,
                production=production_coverage(records, registered),
                existing={label: {key: value for key, value in group.items() if key != 'executable'} for label, group in existing.items()},
                note='Paired workloads, ABI references, qualified references and reactive JIT/shared-runtime controls retain distinct contracts')


def render_inventory(catalog: dict) -> str:
    lines = ['# Production coverage', '',
             '| Group | Paired workloads | Unpaired controls |', '| --- | ---: | ---: |']
    for group in catalog['production']:
        lines.append(f"| {group['group']} | {group['paired_workloads']} | {group['unpaired_controls']} |")
    lines += ['', '| Existing suite | Pairs | Unpaired controls | Scope |', '| --- | ---: | ---: | --- |']
    for label, group in catalog['existing'].items():
        lines.append(f"| {label} | {len(group['pairs'])} | {len(group['unpaired_controls'])} | {group['scope']} |")
    lines += ['', catalog['note']]
    return '\n'.join(lines) + '\n'


def aggregate_existing_group(document: dict, label: str, group: dict, repetitions: int) -> dict:
    names = group['cases']
    unit = group['timing_unit']
    rows = iteration_rows(document, names, repetitions)
    if label == 'aot':
        aot_comparison_report(document, names, repetitions)
    elif label == 'native_class':
        aggregate_native_class_results(document, names, repetitions)
    elif label == 'reflection':
        aggregate_reflection_results(document, names, repetitions)
    cases = {}
    for name, entries in rows.items():
        values = []
        for row in entries:
            if 'result' in row:
                checked_result(name, row)
            divisor = row['calls_per_iteration'] if label in ('native_free', 'native_class') else row['operations'] if label == 'reflection' else 1
            if not math.isfinite(divisor) or divisor <= 0:
                raise ValueError(f'{name}: invalid batch count')
            values.append(row['real_time'] * MICROSECONDS[row['time_unit']] * 1000 / divisor)
        record = dict(suite=label, unit=unit, median_ns=median(values),
            min_ns=min(values), max_ns=max(values), wall_cv=stdev(values) / mean(values) if len(values) > 1 else 0,
            samples=repetitions, correctness='in-benchmark checks; exported checksum also checked when present')
        if label == 'reactivity':
            fields = [field for field in REACTIVITY_COUNTERS if field in entries[0]]
            for row in entries:
                for field in fields:
                    if not math.isfinite(row[field]):
                        raise ValueError(f'{name}: invalid {field}')
            record['counters'] = {field: median(row[field] for row in entries) for field in fields}
        cases[name] = record
    pair_records = []
    for workload, pair in sorted(group['pairs'].items()):
        backends = {backend: dict(case=name, median_ns=cases[name]['median_ns'],
            wall_cv=cases[name]['wall_cv']) for backend, name in pair.items()}
        cpp, aot = pair['cpp'], pair['aot']
        for left, right in zip(rows[cpp], rows[aot]):
            if 'result' in left and 'result' in right and checked_result(cpp, left) != checked_result(aot, right):
                raise ValueError(f'{workload}: existing paired checksums differ')
        scope = 'shared-runtime control' if label == 'aot' and workload.startswith('asyncWork/') else group['scope']
        pair_records.append(dict(workload=label + '/' + workload, backends=backends,
            unit=unit, scope=scope, ratios_to_cpp=dict(aot=backends['aot']['median_ns'] / backends['cpp']['median_ns'])))
        if label == 'aot' and workload.startswith('representative/'):
            notes = NATIVE_BASELINES.get(workload.split('/')[1])
            if notes:
                pair_records[-1]['contract_notes'] = notes
    unpaired = group['unpaired_controls']
    measured = dict(pairs=pair_records, unpaired_controls=unpaired, all_expected_cases_passed=True)
    return dict(cases=cases, group=measured)


def collect_existing(output: Path, directory: Path, repetitions: int, minimum_time: str) -> dict:
    directory.mkdir(parents=True, exist_ok=True)
    summary = dict(cases={}, groups={})
    for label, group in existing_catalog(output).items():
        target = directory / (label + '.json')
        command = [group['executable'], '--benchmark_filter=' + group['pattern'],
            f'--benchmark_repetitions={repetitions}', f'--benchmark_min_time={minimum_time}',
            '--benchmark_enable_random_interleaving=true', '--benchmark_out_format=json', '--benchmark_out=' + str(target)]
        process = subprocess.run(command, cwd=ROOT, capture_output=True, text=True, encoding='utf-8')
        if process.returncode:
            raise RuntimeError(f'{label}: {process.stderr}')
        document = json.loads(target.read_text(encoding='utf-8'))
        measured = aggregate_existing_group(document, label, group, repetitions)
        summary['cases'].update(measured['cases'])
        record = measured['group']
        record.update(raw_samples=str(target), command=command)
        summary['groups'][label] = record
        print(f"Existing suite: {label}, {len(record['pairs'])} pairs, {len(measured['cases'])} checked cases", flush=True)
    return summary


def render_existing(summary: dict, cases: dict) -> str:
    lines = ['# Existing workload suites and controls', '',
        'Existing timing units remain unchanged. These suites have no new owned-allocation or tail profile; no absent metric is represented as zero.', '',
        '| Group / workload | Unit | C++ ns | AOT ns | AOT/C++ | CV C++ / AOT |',
        '| --- | --- | ---: | ---: | ---: | --- |']
    for label, group in summary['groups'].items():
        for pair in group['pairs']:
            cpp, aot = (pair['backends'][backend] for backend in ('cpp', 'aot'))
            lines.append(f"| {pair['workload']} | {pair['unit']} | {cpp['median_ns']:.2f} | {aot['median_ns']:.2f} | {pair['ratios_to_cpp']['aot']:.2f} | {cpp['wall_cv']:.1%} / {aot['wall_cv']:.1%} |")
        lines += ['', f"{label}: {len(group['unpaired_controls'])} unpaired/alternative controls retained separately; no fabricated C++ ratio.", '']
    lines += ['| Unpaired / alternative control | Unit | Median ns | CV |',
              '| --- | --- | ---: | ---: |']
    for group in summary['groups'].values():
        for name in group['unpaired_controls']:
            record = cases[name]
            lines.append(f"| {name} | {record['unit']} | {record['median_ns']:.2f} | {record['wall_cv']:.1%} |")
    lines += ['', 'Reactive lifecycle and allocation counters retain their original names and scopes in JSON.', '']
    return '\n'.join(lines) + '\n'
