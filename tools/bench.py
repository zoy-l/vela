#!/usr/bin/env python3
"""Build Vela Google Benchmark workloads; forward arguments after --."""

from __future__ import annotations

import argparse
from collections.abc import Callable
from dataclasses import dataclass
import json
import os
from pathlib import Path
import re
import subprocess
import sys

from tools.benchmark_report import (aot_comparison_report, benchmark_option, comparison_report,
                                    default_jit_comparison_cases, jit_comparison_report,
                                    native_call_report)
from tools.escape_benchmark_report import escape_comparison_report
from tools.gc_benchmark_report import gc_report
from tools.gc_pause_report import gc_pause_report
from tools.native_class_benchmark_report import native_class_comparison_report
from tools.reflection_benchmark_report import reflection_comparison_report
from tools import production_report
from tools import production_soak
from tools import production_catalog
from tools import production_memory
import tempfile
from tools.build import build
from tools.command_line import split_forwarded_arguments
from tools.config import BUILD_VARIANTS, ROOT, executable_name


@dataclass(frozen=True)
class ReportMode:
    filename: str
    filter_pattern: str
    summarize: Callable[[dict, list[str], int], str]
    executable: str
    help: str


REPORT_MODES = {
    "compare": ReportMode(
        "comparison.json",
        "^(compare/(cpp|jit)/|first/jit/|compile/representative/)",
        comparison_report, "vela_benchmarks",
        "Compare Vela JIT with C++ and report first execution and compilation"),
    "native_compare": ReportMode(
        "native_comparison.json", "^native/", native_call_report, "vela_aot_benchmarks",
        "Compare baseline/optimized JIT and AOT native calls with direct and indirect C++ calls"),
    "native_class_compare": ReportMode(
        "native_class_comparison.json", "^native_class/", native_class_comparison_report,
        "vela_aot_benchmarks",
        "Compare generated class bindings across JIT, AOT and reloadable modes"),
    "aot_compare": ReportMode(
        "aot_comparison.json", "^aot/", aot_comparison_report, "vela_aot_benchmarks",
        "Compare offline AOT and C++ workloads"),
    "jit_compare": ReportMode(
        "jit_comparison.json", "^(aot/(native|cpp)/[^/]+/[0-9]+/real_time$|hot/steady/)", jit_comparison_report,
        "vela_aot_benchmarks",
        "Compare reloadable baseline and optimized JIT with offline AOT and C++"),
    "escape_compare": ReportMode(
        "escape_comparison.json", "^(escape/|hot/(baseline|optimized)/virtual/)",
        escape_comparison_report, "vela_aot_benchmarks",
        "Compare heap, scalar replacement and private borrowing with virtual-frame reload"),
    "gc_report": ReportMode(
        "gc_report.json", "^gc/cohort/", gc_report, "vela_benchmarks",
        "Report Vela collector cycles, step latency and heap reclamation"),
    "gc_pause_report": ReportMode(
        "gc_pause_report.json",
        "^gc/",
        gc_pause_report,
        "vela_benchmarks", "Require every GC wall-clock pause to be below 1 ms"),
    "reflection_compare": ReportMode(
        "reflection_comparison.json", "^reflection/", reflection_comparison_report, "vela_benchmarks",
        "Compare AOT/JIT reflection with ordinary/dynamic access and a hand-registered C++ reference"),
}


def gc_pause_cases(names: list[str]) -> list[str]:
    # 借用根同步扫描和纯吞吐/计时对照不参加增量停顿门禁；新增 GC 场景默认纳入。
    controls = ('gc/root_read_control/', 'gc/empty_probe_control/', 'gc/root_scan/',
                'gc/map_references/', 'gc/array_mark_with_appends/')
    return [name for name in names if not name.startswith(controls)]


def select_exact_cases(arguments: list[str], original_filter: str, cases: list[str]) -> None:
    arguments.remove(f'--benchmark_filter={original_filter}')
    exact_filter = '^(' + '|'.join(map(re.escape, cases)) + ')$'
    arguments.append(f'--benchmark_filter={exact_filter}')


def parse_arguments(arguments: list[str] | None = None) -> argparse.Namespace:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--variant", choices=BUILD_VARIANTS, default="release")
    comparison = parser.add_mutually_exclusive_group()
    comparison.add_argument('--production-compare', action='store_const', dest='report_mode',
                            const='production_compare', help='Compare production AOT and independent C++ with isolated memory and latency profiles')
    comparison.add_argument('--production-soak', action='store_const', dest='report_mode',
                            const='production_soak', help='Run isolated time-based soaks with RSS and bounded latency windows')
    comparison.add_argument('--production-coverage', action='store_const', dest='report_mode',
                            const='production_coverage', help='Audit the complete registered AOT/C++ coverage matrix')
    comparison.add_argument('--memory-report', action='store_const', dest='report_mode',
                            const='memory_report', help='Measure standalone production peak RSS without a benchmark framework')
    for name, mode in REPORT_MODES.items():
        comparison.add_argument("--" + name.replace("_", "-"), action="store_const",
                                dest="report_mode", const=name, help=mode.help)
    parser.add_argument("--report", type=Path, help="Benchmark JSON report (default: out/benchmarks/<mode>.json)")
    parser.add_argument('--profile-samples', type=int, default=2048)
    parser.add_argument('--allocation-samples', type=int, default=256)
    parser.add_argument('--longrun-samples', type=int, default=100000)
    parser.add_argument('--gc-strategy', choices=('incremental', 'generational'),
                        default='incremental', help='Collector for standalone memory experiments')
    parser.add_argument('--gc-highest-priority', action='store_true',
                        help='Run the Windows GC pause benchmark as High / Highest priority')
    parser.add_argument('--gc-pro-audio-priority', action='store_true',
                        help='Run the Windows GC pause benchmark with MMCSS Pro Audio priority 26')
    parser.add_argument('--soak-seconds', type=int, default=60)
    parser.add_argument('--retain', action='store_true', help='Atomically retain a complete production comparison')
    options, forwarded = split_forwarded_arguments(arguments)
    parsed = parser.parse_args(options)
    parsed.benchmark_arguments = forwarded
    reporting = parsed.report_mode is not None
    if min(parsed.profile_samples, parsed.allocation_samples, parsed.longrun_samples) < 1:
        parser.error('profile sample counts must be positive')
    if parsed.soak_seconds < 1:
        parser.error('soak-seconds must be positive')
    if parsed.retain and parsed.report_mode not in {'production_compare', 'memory_report'}:
        parser.error('--retain requires --production-compare or --memory-report')
    if parsed.report and not reporting:
        parser.error("--report requires a report mode")
    if parsed.gc_strategy != 'incremental' and parsed.report_mode != 'memory_report':
        parser.error('--gc-strategy requires --memory-report')
    if parsed.report_mode == 'memory_report' and sys.platform != 'win32':
        parser.error('--memory-report is supported only on Windows')
    for option in ('gc_highest_priority', 'gc_pro_audio_priority'):
        if not getattr(parsed, option):
            continue
        flag = '--' + option.replace('_', '-')
        if parsed.report_mode != 'gc_pause_report':
            parser.error(f'{flag} requires --gc-pause-report')
        if sys.platform != 'win32':
            parser.error(f'{flag} is supported only on Windows')
    if parsed.report and parsed.report.suffix != ".json":
        parser.error("--report must name a .json file")
    if reporting and parsed.variant != "release":
        parser.error("reports require the Release build")
    if reporting and any(value.startswith(("--benchmark_out=", "--benchmark_out_format="))
                              or value in {"--benchmark_out", "--benchmark_out_format"}
                              for value in parsed.benchmark_arguments):
        parser.error("use --report for report output")
    return parsed


def run(parsed: argparse.Namespace) -> None:
    if parsed.report_mode == 'memory_report':
        production_memory.run(build(parsed.variant, 'memory_benchmarks'), parsed)
        return
    output = build(parsed.variant, "benchmarks")
    if parsed.report_mode == 'production_coverage':
        catalog = production_catalog.inventory(output)
        report = (parsed.report or Path(tempfile.mkdtemp(prefix='vela-coverage-')) / 'coverage.json').resolve()
        report.parent.mkdir(parents=True, exist_ok=True)
        report.write_text(json.dumps(catalog, indent=2) + '\n', encoding='utf-8', newline='\n')
        report.with_suffix('.md').write_text(production_catalog.render_inventory(catalog), encoding='utf-8', newline='\n')
        print(production_catalog.render_inventory(catalog))
        print(f'Coverage matrix: {report}')
        return
    if parsed.report_mode == 'production_soak':
        production_soak.run(output / executable_name('vela_production_benchmarks'), parsed)
        return
    if parsed.report_mode == 'production_compare':
        production_report.run(output / executable_name('vela_production_benchmarks'), output, parsed)
        return
    mode = REPORT_MODES.get(parsed.report_mode)
    name = mode.executable if mode else "vela_benchmarks"
    executable = output / executable_name(name)
    arguments = list(parsed.benchmark_arguments)
    if mode:
        default_filter = not any(argument == "--benchmark_filter" or
                                 argument.startswith("--benchmark_filter=")
                                 for argument in arguments)
        report = (parsed.report or ROOT / "out" / "benchmarks" / mode.filename).resolve()
        report.parent.mkdir(parents=True, exist_ok=True)
        # A failed invocation must never reuse an earlier successful report.
        report.unlink(missing_ok=True)
        report.with_suffix(".md").unlink(missing_ok=True)
        defaults = {
            "benchmark_filter": mode.filter_pattern,
            "benchmark_min_time": "0.2s",
            "benchmark_repetitions": "7",
            "benchmark_enable_random_interleaving": "true",
        }
        for name, value in defaults.items():
            if not any(argument == f"--{name}" or argument.startswith(f"--{name}=") for argument in arguments):
                arguments.append(f"--{name}={value}")
        arguments.extend([f"--benchmark_out={report}", "--benchmark_out_format=json"])
        selected = subprocess.run(
            [str(executable), "--benchmark_list_tests=true",
             "--benchmark_filter=" + benchmark_option(arguments, "benchmark_filter", ".*")],
            cwd=ROOT, check=True, capture_output=True, text=True, encoding="utf-8")
        expected_cases = selected.stdout.splitlines()
        if parsed.report_mode == 'gc_pause_report' and default_filter:
            expected_cases = gc_pause_cases(expected_cases)
            select_exact_cases(arguments, mode.filter_pattern, expected_cases)
        if parsed.report_mode == "jit_compare" and default_filter:
            paired_cases = default_jit_comparison_cases(expected_cases)
            if paired_cases != expected_cases:
                expected_cases = paired_cases
                select_exact_cases(arguments, mode.filter_pattern, expected_cases)
        repetitions = int(benchmark_option(arguments, "benchmark_repetitions", "7"))
        if not expected_cases:
            raise ValueError("No benchmarks match the report filter")
        if repetitions < 1:
            raise ValueError("--benchmark_repetitions must be positive")
    environment = None
    if parsed.gc_highest_priority or parsed.gc_pro_audio_priority:
        environment = os.environ.copy()
        environment['VELA_GC_HIGH_HIGHEST_PRIORITY'] = '1'
        if parsed.gc_pro_audio_priority:
            environment['VELA_GC_PRO_AUDIO_PRIORITY'] = '1'
    subprocess.run(
        [str(executable), *arguments],
        cwd=ROOT,
        check=True,
        env=environment,
    )
    if mode:
        text = mode.summarize(
            json.loads(report.read_text(encoding="utf-8")), expected_cases, repetitions)
        report.with_suffix(".md").write_text(text, encoding="utf-8", newline="\n")
        print(text)
        print(f"Raw samples: {report}")


def main(arguments: list[str] | None = None) -> int:
    parsed = parse_arguments(arguments)
    run(parsed)
    return 0


if __name__ == "__main__":
    try:
        raise SystemExit(main())
    except (OSError, ValueError, KeyError, RuntimeError, subprocess.CalledProcessError) as error:
        print(f"benchmark failed: {error}", file=sys.stderr)
        raise SystemExit(1) from error
