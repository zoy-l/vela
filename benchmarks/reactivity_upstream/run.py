"""Measure the 34 upstream workloads through Vela native AOT, without running JavaScript."""

from __future__ import annotations

import argparse
import datetime
import hashlib
import json
import math
import os
from pathlib import Path
import platform
import statistics
import subprocess
import sys
import tempfile
import time

ROOT = Path(__file__).resolve().parents[2]
sys.path.insert(0, str(ROOT))

from tools.build import build
from tools.config import toolchain_tools
from benchmarks.reactivity_upstream.workloads import generate


def digest(path: Path) -> str:
    return hashlib.sha256(path.read_bytes()).hexdigest()


def write_json(path: Path, value: dict | list) -> None:
    path.write_text(json.dumps(value, ensure_ascii=False, indent=2) + '\n',
                    encoding='utf-8', newline='\n')


def command(arguments: list[str | Path], directory: Path, log: Path) -> str:
    result = subprocess.run(list(map(str, arguments)), cwd=directory, capture_output=True,
                            text=True, encoding='utf-8', errors='replace', timeout=180)
    output = result.stdout + result.stderr
    log.write_text(output, encoding='utf-8', newline='\n')
    if result.returncode:
        raise RuntimeError(f'{arguments[0]} exited {result.returncode}; see {log}\n{output[-4000:]}')
    return result.stdout


def build_runner(directory: Path, cases: list[dict], output: Path) -> tuple[Path, list[str]]:
    tools = toolchain_tools()
    objects = []
    declarations = []
    registry = []
    identities = set()
    for case in cases:
        source = directory / case['source']
        obj = source.with_suffix('.obj')
        command([output / 'vela.exe', 'build', source, '--emit=obj',
                 *['--export=' + name for name in ['setup', 'cleanup', 'verify', 'count', 'run']],
                 '-o', obj], directory, source.with_suffix('.build.log'))
        manifest = json.loads(Path(str(obj) + '.aot.json').read_text(encoding='utf-8'))
        identities.add(manifest['runtime_abi'])
        image = manifest['image']
        declarations.append(f'extern "C" const NativeImage* {image}() noexcept;')
        count = case['expected_count']
        registry.append('{' + ','.join([json.dumps(case['name']), json.dumps(case['mode']),
                                        image, repr(case.get('expected', 0.0)),
                                        'std::nullopt' if count is None else repr(count)]) + '}')
        objects.append(obj)
        print('BUILT', case['name'], flush=True)
    (directory / 'registry.inc').write_text(
        '\n'.join(declarations) + '\nconst std::vector<Case> cases{\n' + ',\n'.join(registry)
        + '\n};\n', encoding='utf-8', newline='\n')
    obj = directory / 'runner.obj'
    command([tools['cxx'], '/nologo', '/MT', '/clang:-O3', '/clang:-std=c++23',
             '/D_ITERATOR_DEBUG_LEVEL=0', '/D_HAS_EXCEPTIONS=0', '/c',
             Path(__file__).with_name('runner.cc'), '/Fo' + str(obj),
             *['/I' + str(path) for path in [directory, ROOT, ROOT / 'include',
                                           ROOT / 'third_party/abseil-cpp']]],
            directory, directory / 'host.build.log')
    executable = directory / 'runner.exe'
    command([tools['cxx'], '/nologo', '/MT', '-fuse-ld=lld', '/Fe' + str(executable),
             obj, *objects, output / 'obj/runtime/vela_runtime.lib'], directory,
            directory / 'link.log')
    return executable, sorted(identities)


def run_cases(executable: Path, cases: list[dict], directory: Path, report: dict) -> None:
    started = time.monotonic()
    for index, case in enumerate(cases):
        print('RUN', case['name'], flush=True)
        try:
            raw = command([executable, str(index)], directory,
                          directory / (Path(case['source']).stem + '.run.log'))
            rows = [list(map(float, line.split('\t'))) for line in raw.splitlines() if '\t' in line]
            if len(rows) != 3 or [row[0] for row in rows] != [0, 1, 2]:
                raise ValueError('expected three ordered samples')
            if any(len(row) != 4 or any(not math.isfinite(value) for value in row) for row in rows):
                raise ValueError('incomplete or non-finite sample')
            if any(row[2:] != rows[0][2:] for row in rows):
                raise ValueError('checksum or count changed across samples')
            samples = [row[1] for row in rows]
            record = dict(suite=case['suite'], name=case['name'], status='passed',
                          samples_ms=samples, min_ms=min(samples),
                          median_ms=statistics.median(samples),
                          cv=statistics.pstdev(samples) / statistics.mean(samples),
                          value=rows[0][2], workload_count=rows[0][3],
                          count_kind='computed bodies' if case['mode'] == 'dynamic' else
                                     'watch reads in final outer iteration' if case['mode'] == 'kairo'
                                     else 'not instrumented')
            print(f"PASS {case['name']}: min={record['min_ms']:.4f} ms "
                  f"median={record['median_ms']:.4f} ms CV={record['cv']:.2%} "
                  f"count={record['workload_count']:g}", flush=True)
        except (RuntimeError, ValueError, subprocess.TimeoutExpired) as error:
            record = dict(suite=case['suite'], name=case['name'], status='failed', error=str(error))
            print('FAIL', case['name'], str(error), flush=True)
        report['results'].append(record)
        report['elapsed_seconds'] = time.monotonic() - started
        write_json(directory / 'results.json', report)
    complete = len(cases) == 34 and all(row['status'] == 'passed' for row in report['results'])
    report['all_expected_cases_passed'] = complete
    if complete:
        score = statistics.mean(row['min_ms'] for row in report['results'])
        report['aggregate_ms'] = score
        report['user_reference'] = dict(ms=60, ratio=score / 60,
                                        source='User-supplied score; reference project not executed.')
        print(f'34-case mean of minima: {score:.6f} ms', flush=True)
    write_json(directory / 'results.json', report)
    if any(row['status'] != 'passed' for row in report['results']):
        raise RuntimeError(f'one or more workloads failed; see {directory / "results.json"}')


def main() -> None:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--upstream-root', required=True, type=Path)
    parser.add_argument('--output-dir', type=Path)
    parser.add_argument('--case', action='append', default=[])
    args = parser.parse_args()
    if os.name != 'nt':
        parser.error('this native chart driver currently uses the Windows project toolchain')
    upstream = args.upstream_root.resolve(strict=True)
    if not (upstream / 'src/util/benchRepeat.ts').is_file():
        parser.error('--upstream-root must identify the js-reactivity-benchmark source checkout')
    directory = args.output_dir.resolve() if args.output_dir else Path(
        tempfile.mkdtemp(prefix='vela-reactivity-measurement-'))
    directory.mkdir(parents=True, exist_ok=True)
    cases = generate(directory)
    selected = set(args.case)
    missing = selected - {case['name'] for case in cases}
    if missing:
        parser.error('unknown cases: ' + ', '.join(sorted(missing)))
    if selected:
        cases = [case for case in cases if case['name'] in selected]
    write_json(directory / 'selected.json', cases)
    output = build('release', 'default')
    executable, identities = build_runner(directory, cases, output)
    source_paths = [*sorted((upstream / 'src').rglob('*.ts')), upstream / 'package.json']
    source_paths += [path for path in [upstream / 'package-lock.json'] if path.is_file()]
    report = dict(
        mode='Vela native AOT',
        benchmark_started_at=datetime.datetime.now(datetime.timezone.utc).isoformat(),
        machine=dict(os=platform.platform(), architecture=platform.machine(), cpu=platform.processor()),
        runtime_abi=identities, compiler=str(toolchain_tools()['cxx']),
        runtime_sha256=digest(output / 'obj/runtime/vela_runtime.lib'),
        runner_sha256=digest(executable), upstream=str(upstream),
        upstream_sha256={str(path.relative_to(upstream)): digest(path) for path in source_paths},
        adapted_source_sha256={case['source']: digest(directory / case['source']) for case in cases},
        harness_sha256={path.name: digest(path) for path in Path(__file__).parent.iterdir()
                        if path.suffix in {'.py', '.cc'}},
        command=[sys.executable, *sys.argv], results=[],
        methodology=dict(
            identity='complete-script-loop-with-safepoint-delivery',
            repeats=3, ranking_statistic='minimum', aggregate='arithmetic mean of 34 minima',
            unit='milliseconds per original default workload',
            warmup='one original workload; one outer iteration for kairo, iter(1) for mol',
            gc='explicit outside timing; automatic GC remains enabled inside timing',
            execution='one public native run entry per sample; update/read loops execute in Vela',
            transaction='native update scope; observed workloads drain the scheduler at a requested safepoint after each batch',
            checkpoint_bridge='host callback requests a safepoint; one bounded Vela backedge consumes it after the host callback returns; bridge costs included',
            effects='watch read performs the effect body and returns a fixed value; empty onChanged is never invoked',
            setup='dynamic graph build is timed; other graph preparation is outside timing; dynamic rows stay retained through the run',
            validation='kairo read checks are inside timing; returned checksums, final watch-read counts and cellx before/after checks are outside timing',
            adaptations='native Vela syntax and containers; no JS framework implementation or reference benchmark execution',
        ),
    )
    run_cases(executable, cases, directory, report)
    print('Results:', directory / 'results.json')


if __name__ == '__main__':
    try:
        main()
    except (OSError, ValueError, RuntimeError, subprocess.SubprocessError) as error:
        print(str(error), file=sys.stderr)
        raise SystemExit(1) from error
