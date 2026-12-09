"""Measure complete-process RSS for generated standalone production workloads."""

from __future__ import annotations

from datetime import datetime
import json
from pathlib import Path
from statistics import mean, median, stdev
import subprocess
import sys

from tools.benchmark_report import benchmark_option
from tools.config import ROOT, executable_name
from tools.production_report import (benchmark_source_files, measurement_environment,
                                     prepare_report, publish, source_file_hashes, RETAINED_REPORT)
from tools.production_churn_cases import churn_cases


RSS_LIMIT = 5 * 1024 * 1024
FIELDS = ('calls', 'baseline_bytes', 'steady_live_bytes', 'retained_bytes',
          'expected_retained_bytes', 'peak_live_bytes', 'committed_bytes',
          'allocation_bytes', 'allocation_count', 'peak_resident_bytes')


def completed_peak(process: subprocess.Popen) -> int:
    import ctypes
    from ctypes import wintypes

    class Counters(ctypes.Structure):
        _fields_ = [('cb', wintypes.DWORD), ('faults', wintypes.DWORD)] + [
            (name, ctypes.c_size_t) for name in
            ('peak', 'working', 'quota_peak_paged', 'quota_paged',
             'quota_peak_nonpaged', 'quota_nonpaged', 'pagefile', 'peak_pagefile')]

    query = ctypes.WinDLL('psapi', use_last_error=True).GetProcessMemoryInfo
    query.argtypes = [wintypes.HANDLE, ctypes.POINTER(Counters), wintypes.DWORD]
    query.restype = wintypes.BOOL
    counters = Counters(cb=ctypes.sizeof(Counters))
    if not query(process._handle, ctypes.byref(counters), counters.cb):
        raise ctypes.WinError(ctypes.get_last_error())
    return counters.peak


def discover_workloads(output: Path) -> dict[str, dict]:
    directory = output / 'gen/benchmarks/memory'
    workloads = {}
    names = set()
    for manifest_path in sorted(directory.glob('*/cases.json')):
        manifest = json.loads(manifest_path.read_text(encoding='utf-8'))
        if len(manifest) != 1:
            raise ValueError(f'{manifest_path.parent.name}: expected one registered workload')
        workload = manifest[0]
        name = workload['name']
        if name in names:
            raise ValueError(f'{name}: duplicate standalone workload registry entry')
        names.add(name)
        workloads[manifest_path.parent.name] = workload
    if not workloads:
        raise ValueError(f'No generated standalone workloads found under {directory}')
    return workloads


def summarize(samples: dict[str, list[dict]],
              calls: int,
              repetitions: int,
              expected_workloads: set[str]) -> dict:
    if set(samples) != expected_workloads or repetitions < 1 or calls < 1:
        raise ValueError('Standalone memory report requires every registered workload and positive counts')
    cases = {}
    for name, entries in samples.items():
        if len(entries) != repetitions:
            raise ValueError(f'{name}: incomplete repetitions')
        for row in entries:
            if any(type(row.get(field)) is not int or row[field] < 0 for field in FIELDS):
                raise ValueError(f'{name}: invalid memory counter')
            if row['calls'] != calls or row['peak_resident_bytes'] == 0:
                raise ValueError(f'{name}: incomplete calls or resident measurement')
        peaks = [row['peak_resident_bytes'] for row in entries]
        maximum = max(peaks)
        cases[name] = dict(suite='standalone-production-memory', unit='bytes',
            median_peak_resident_bytes=median(peaks), maximum_peak_resident_bytes=maximum,
            minimum_peak_resident_bytes=min(peaks),
            resident_cv=stdev(peaks) / mean(peaks) if repetitions > 1 else 0,
            counters={field: median(row[field] for row in entries) for field in FIELDS if field != 'peak_resident_bytes'},
            samples=repetitions, within_rss_limit=maximum <= RSS_LIMIT)
    return dict(schema_version=1, suite='standalone-production-memory', cases=cases,
        all_expected_cases_passed=all(row['within_rss_limit'] for row in cases.values()),
        goal_results=dict(rss_limit_bytes=RSS_LIMIT),
        validation=dict(all_registered_workloads_complete=True))


def render(summary: dict) -> str:
    lines = ['# Standalone production RSS', '',
        'Each sample starts a fresh native process containing one unchanged production workload. '
        'The process instantiates its AOT image, warms up, executes every checked call, validates '
        'the live plateau and cleanup, and destroys its Isolate. Windows peak working set includes '
        'initialization, warm-up, execution, cleanup and exit. The parent reads the peak after '
        'process termination; no baseline or shared pages are subtracted. '
        'There is no Google Benchmark or latency sample buffer in these processes.', '',
        f"| Workload | Peak median MiB | Peak maximum MiB | CV | Steady KiB | Retained KiB | ≤{RSS_LIMIT / 2**20:.0f} MiB |",
        '| --- | ---: | ---: | ---: | ---: | ---: | --- |']
    for name, row in summary['cases'].items():
        counters = row['counters']
        lines.append(f"| {name} | {row['median_peak_resident_bytes'] / 2**20:.3f} | "
            f"{row['maximum_peak_resident_bytes'] / 2**20:.3f} | {row['resident_cv']:.1%} | "
            f"{counters['steady_live_bytes'] / 1024:.2f} | {counters['retained_bytes'] / 1024:.2f} | "
            f"{'pass' if row['within_rss_limit'] else 'fail'} |")
    return '\n'.join(lines) + '\n'


def run(output: Path, parsed) -> None:
    arguments = parsed.benchmark_arguments
    if any(not argument.startswith('--benchmark_repetitions=') for argument in arguments):
        raise ValueError('Standalone memory accepts only --benchmark_repetitions=N after --')
    repetitions = int(benchmark_option(arguments, 'benchmark_repetitions', '7'))
    if repetitions < 1:
        raise ValueError('Repetitions must be positive')
    calls = parsed.longrun_samples
    report, raw = prepare_report(parsed.report, 'memory')
    samples = {}
    workloads = discover_workloads(output)
    binaries = {stem: output / executable_name('memory_' + stem) for stem in workloads}
    environment = measurement_environment(output, list(binaries.values()))
    commands = []
    metrics = {}
    started_at = datetime.now().astimezone().isoformat()
    contracts = {record['name']: record for record in churn_cases()}
    for stem, workload in workloads.items():
        name = workload['name']
        binary = binaries[stem]
        metrics[name] = json.loads((output / 'gen/benchmarks/memory' / stem / 'build_metrics.json').read_text(encoding='utf-8'))
        contract = contracts[name]
        if any(workload.get(key) != value for key, value in contract.items()):
            raise ValueError(f'{name}: standalone workload differs from the production contract')
        command = [str(binary), str(calls), parsed.gc_strategy]
        commands.append(command)
        entries = []
        for repetition in range(repetitions):
            with subprocess.Popen(command, cwd=ROOT, stdout=subprocess.PIPE, stderr=subprocess.PIPE,
                                  text=True, encoding='utf-8') as process:
                stdout, stderr = process.communicate()
                if process.returncode:
                    raise subprocess.CalledProcessError(process.returncode, command, stdout, stderr)
                peak = completed_peak(process)
            (raw / f'{stem}-{repetition}.log').write_text(stderr, encoding='utf-8', newline='\n')
            value = json.loads(stdout)
            value['peak_resident_bytes'] = peak
            (raw / f'{stem}-{repetition}.json').write_text(json.dumps(value, indent=2) + '\n', encoding='utf-8', newline='\n')
            entries.append(value)
        samples[name] = entries
        print(f'Memory [{len(samples)}/{len(workloads)}] {name}', flush=True)
    summary = summarize(samples, calls, repetitions, {workload['name'] for workload in workloads.values()})
    summary.update(environment)
    summary['validation']['all_checksums_and_cleanup_passed'] = True
    summary['toolchain']['workload_builds'] = metrics
    summary['build']['target'] = 'memory_benchmarks'
    summary.update(
        started_at=started_at, completed_at=datetime.now().astimezone().isoformat(),
        configuration=dict(variant='release', optimization='O3'),
        settings=dict(repetitions=repetitions, calls_per_process=calls,
                      gc_strategy=parsed.gc_strategy), commands=commands,
        command=[sys.executable, '-m', 'tools.vl', 'bench', *sys.argv[1:]], raw_samples=str(raw),
        measurement_scope='Lifetime peak RSS of one standalone AOT workload per process, without subtracting any memory')
    build_files = [ROOT / 'BUILD.gn', ROOT / 'build/config/BUILD.gn',
                   ROOT / 'build/windows_application.manifest']
    summary['source']['measurement_file_sha256'] = source_file_hashes(
        [*benchmark_source_files(), *build_files])
    markdown = render(summary)
    retained = RETAINED_REPORT if parsed.retain and summary['all_expected_cases_passed'] else None
    publish(summary, report, retained, markdown)
    print(markdown, end='')
    print(f'Aggregate report: {report}')
    if not summary['all_expected_cases_passed']:
        limit_mib = RSS_LIMIT / 2**20
        raise ValueError(f'Standalone production peak RSS exceeded the {limit_mib:.0f} MiB limit; '
                         'raw samples retained')
