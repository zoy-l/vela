"""Run isolated time-based soaks with bounded latency windows and RSS timelines."""

from __future__ import annotations

import json
import hashlib
from datetime import datetime
from pathlib import Path
import re
import subprocess
import tempfile

from tools.benchmark_report import benchmark_option, checked_result, iteration_rows, validate_counters
from tools.config import ROOT


def validate_timeline(path: Path, calls: int) -> dict:
    records = [json.loads(line) for line in path.read_text(encoding='utf-8').splitlines()]
    windows = [row for row in records if row['kind'] == 'window']
    resident = [row for row in records if row['kind'] == 'resident']
    if not windows or len(resident) < 2 or sum(row['samples'] for row in windows) != calls:
        raise ValueError(f'Incomplete soak timeline: {path}')
    previous = 0
    for row in windows:
        if row['samples'] < 1 or row['call_end'] != previous + row['samples']:
            raise ValueError(f'Noncontiguous soak latency windows: {path}')
        if not 0 <= row['p95_ns'] <= row['p99_ns'] <= row['maximum_ns']:
            raise ValueError(f'Invalid soak latency quantiles: {path}')
        previous = row['call_end']
    if (any(row['resident_bytes'] <= 0 or row['peak_resident_bytes'] < row['resident_bytes'] for row in resident)
            or resident[0]['calls'] != 0 or resident[-1]['calls'] != calls
            or any(left['elapsed_seconds'] > right['elapsed_seconds'] or left['calls'] > right['calls']
                   for left, right in zip(resident, resident[1:]))):
        raise ValueError(f'Invalid soak RSS timeline: {path}')
    return dict(latency_windows=len(windows), rss_snapshots=len(resident),
                resident_first_bytes=resident[0]['resident_bytes'], resident_last_bytes=resident[-1]['resident_bytes'],
                peak_resident_bytes=max(row['peak_resident_bytes'] for row in resident),
                last_window_p95_ns=windows[-1]['p95_ns'], last_window_p99_ns=windows[-1]['p99_ns'],
                worst_window_p99_ns=max(row['p99_ns'] for row in windows))


def collect(executable: Path, report: Path, seconds: int, filter_pattern: str) -> dict:
    report.parent.mkdir(parents=True, exist_ok=True)
    report.unlink(missing_ok=True)
    report.with_suffix('.md').unlink(missing_ok=True)
    raw = report.parent / (report.stem + '-samples')
    raw.mkdir(parents=True, exist_ok=True)
    names = subprocess.run([str(executable), '--benchmark_list_tests=true', '--benchmark_filter=' + filter_pattern],
        cwd=ROOT, check=True, capture_output=True, text=True, encoding='utf-8').stdout.splitlines()
    if not names or any(not re.fullmatch(r'production/(cpp|aot)/longrun/.+/real_time', name) for name in names):
        raise ValueError('Soak filter must select registered long-run workloads')
    results = {}
    for position, name in enumerate(names):
        base = name.removesuffix('/real_time')
        directory = raw / str(position)
        directory.mkdir(parents=True, exist_ok=True)
        target = directory / 'benchmark.json'
        command = [str(executable), '--profile=soak', f'--soak-seconds={seconds}',
            '--timeline-dir=' + str(directory), '--benchmark_filter=^' + re.escape(base) + '/',
            '--benchmark_repetitions=1']
        expected = subprocess.run([*command, '--benchmark_list_tests=true'], cwd=ROOT, check=True,
            capture_output=True, text=True, encoding='utf-8').stdout.splitlines()
        if len(expected) != 1:
            raise ValueError(f'Soak must isolate one backend/case: {name}')
        process = subprocess.run([*command, f'--benchmark_out={target}', '--benchmark_out_format=json'],
            cwd=ROOT, capture_output=True, text=True, encoding='utf-8')
        if process.returncode:
            raise RuntimeError(f'{name}: {process.stderr}')
        document = json.loads(target.read_text(encoding='utf-8'))
        row = iteration_rows(document, expected, 1)[expected[0]][0]
        checked_result(name, row)
        fields = ('soak_calls', 'soak_wall_seconds', 'soak_windows', 'soak_rss_snapshots',
                  'last_window_p95_ns', 'last_window_p99_ns', 'worst_window_p99_ns')
        validate_counters(name, row, fields)
        if row['soak_calls'] != row['iterations'] or row['soak_wall_seconds'] < seconds:
            raise ValueError(f'Soak duration/call coverage incomplete: {name}')
        if '/aot/' in name and row['retained_bytes'] != row['expected_retained_bytes']:
            raise ValueError(f'Soak cleanup retained state: {name}')
        backend, workload = base.removeprefix('production/').split('/', 1)
        timeline = directory / (backend + '_' + workload.replace('/', '_') + '.jsonl')
        observed = validate_timeline(timeline, int(row['iterations']))
        expected_counters = dict(soak_windows=observed['latency_windows'], soak_rss_snapshots=observed['rss_snapshots'],
            **{key: observed[key] for key in ('last_window_p95_ns', 'last_window_p99_ns', 'worst_window_p99_ns')})
        if any(row[key] != value for key, value in expected_counters.items()):
            raise ValueError(f'Soak counters differ from complete timeline: {name}')
        results[name] = dict(requested_seconds=seconds, counters={field: row[field] for field in fields},
            timeline=str(timeline), command=command, **observed)
        print(f'Soak [{position + 1}/{len(names)}] {name}', flush=True)
    summary = dict(suite='production-soak', all_expected_cases_passed=True, cases=results,
        run_date=datetime.now().astimezone().isoformat(), requested_seconds=seconds,
        binary=dict(path=str(executable), sha256=hashlib.sha256(executable.read_bytes()).hexdigest()),
        measurement_scope='Fixed-duration checked calls; bounded windows; every latency sample belongs to an exported window; RSS once per second; sampling/serialization excluded from call latency')
    report.write_text(json.dumps(summary, indent=2) + '\n', encoding='utf-8', newline='\n')
    report.with_suffix('.md').write_text(render(summary), encoding='utf-8', newline='\n')
    return summary


def render(summary: dict) -> str:
    lines = ['# Production soak', '', '| Case | Wall s | Calls | Last p95 ns | Last p99 ns | Worst window p99 ns | Peak RSS MiB |',
             '| --- | ---: | ---: | ---: | ---: | ---: | ---: |']
    for name, value in summary['cases'].items():
        row = value['counters']
        lines.append(f"| {name} | {row['soak_wall_seconds']:.2f} | {row['soak_calls']:.0f} | {row['last_window_p95_ns']:.0f} | {row['last_window_p99_ns']:.0f} | {row['worst_window_p99_ns']:.0f} | {value['peak_resident_bytes'] / 2**20:.2f} |")
    return '\n'.join(lines) + '\n'


def run(executable: Path, parsed) -> None:
    if parsed.soak_seconds < 1:
        raise ValueError('Soak duration must be positive')
    if any(not argument.startswith('--benchmark_filter=') for argument in parsed.benchmark_arguments):
        raise ValueError('Soak accepts only --benchmark_filter= after --; duration uses --soak-seconds')
    report = (parsed.report or Path(tempfile.mkdtemp(prefix='vela-soak-')) / 'soak.json').resolve()
    collect(executable, report, parsed.soak_seconds,
        benchmark_option(parsed.benchmark_arguments, 'benchmark_filter', '^production/(cpp|aot)/longrun/'))
    print(f'Soak report: {report}')
