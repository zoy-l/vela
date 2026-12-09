# Non-moving GC pause measurement

This guide defines GC timing boundaries, Windows reruns, and acceptance. Every measured GC call
must take strictly less than 1 ms of raw wall time. A call at 1,000,000 ns fails, and no time is
subtracted. Results apply only to the recorded binary, workload, platform, and scheduling settings.

Allocation, tracing, write-barrier, generational, and retirement contracts live in
[Architecture and Contracts: Object fields](../../.agents/architecture.md#object-fields). Build and
validation order is in the [development workflow](../../.agents/development_workflow.md#validation-and-completion).

## Timing and acceptance

| Metric | Boundary |
| --- | --- |
| Raw call wall time | One StartCollection, Step, or designated root publication, from entry to return |
| `cycle_wall_ns` | From collection start through the final step, including recording, priority checks, and recovery waits |
| GC call total | Sum of all raw GC calls in one cycle |
| Cycle median and CV | Compute each cycle's call mean, then the median and coefficient of variation across repetitions |
| Maximum call | Largest Start, Roots, Mark, or Sweep call across every repetition |
| Over limit | A call wall time greater than or equal to 1,000,000 ns |
| Formal calls | Calls from formal repetitions; calibration calls are counted separately and still affect maximum and over-limit checks |

`real_time` keeps each benchmark's registered timing scope. `cohort`, `root_buffer`,
`root_registry`, `handle_roots`, and `inline_element` measure complete cycles. `generational_stream`
sums calls across consecutive minor and periodic major cycles. `wide_array`, `wide_object`, and
`sweep_root_publication` measure a first step or root publication. Retirement cases measure all GC
calls in their cycle. Use `cycle_wall_ns` when comparing complete cycles; a first-step time does not
represent the full cycle.

The pause report discovers `gc/` cases from the executable registry. The explicit controls in
[`gc_pause_cases`](../../tools/bench.py) are excluded: read-only and empty timing controls, borrowed
synchronous-root scanning, Map-reference throughput, and array-marking throughput with appends.
New GC cases join the pause gate by default. Each repetition checks results, live objects, and
resource release. Missing cases, repetitions, or valid pause counters fail acceptance.

## Windows rerun

Build Release before measurement, then run the workload without concurrent builds, tests, or other
benchmarks. Select an available logical CPU and record and verify its affinity. This example uses
CPU 4 with mask `0x10`. The process uses High priority; its thread registers MMCSS Pro Audio and
verifies actual priority 26 before each GC call. Affinity pins execution location, while interrupts,
DPCs, and higher-priority threads can still use that CPU.

Run this from an ordinary PowerShell prompt at the repository root:

~~~powershell
python -m tools.vl build release benchmarks
if ($LASTEXITCODE -ne 0) { throw 'Release build failed' }

$gcRun = Join-Path $env:TEMP ('vela-gc-pause-' + [Guid]::NewGuid().ToString('N'))
$gcSamples = Join-Path $gcRun 'samples'
New-Item -ItemType Directory -Path $gcSamples | Out-Null
$gcShell = Get-Process -Id $PID
$gcSavedAffinity = $gcShell.ProcessorAffinity
$gcSavedSamples = $env:VELA_GC_PAUSE_DIR
$gcSavedCycles = $env:VELA_GC_THREAD_CYCLES
$gcExit = -1
try {
    $gcShell.ProcessorAffinity = [IntPtr]0x10
    $gcActualAffinity = (Get-Process -Id $PID).ProcessorAffinity.ToInt64()
    if ($gcActualAffinity -ne 0x10) { throw 'CPU affinity verification failed' }
    $env:VELA_GC_PAUSE_DIR = $gcSamples
    $env:VELA_GC_THREAD_CYCLES = $null
    @{
        binary_sha256 = (Get-FileHash 'out/release/vela_benchmarks.exe' -Algorithm SHA256).Hash
        logical_cpu = 4
        affinity_mask = $gcActualAffinity
        priority = 'High process, MMCSS Pro Audio, actual priority 26 before each GC call'
        repetitions = 7
        minimum_time = '0.2s'
        random_interleaving = $true
        hard_limit_ns = 1000000
        deducted_ns = 0
    } | ConvertTo-Json | Set-Content -Encoding utf8 (Join-Path $gcRun 'settings.json')
    python -m tools.vl bench --gc-pause-report --gc-pro-audio-priority `
        --report (Join-Path $gcRun 'pause.json') -- `
        --benchmark_min_time=0.2s --benchmark_repetitions=7 `
        --benchmark_enable_random_interleaving=true *> (Join-Path $gcRun 'pause.log')
    $gcExit = $LASTEXITCODE
}
finally {
    $gcShell.ProcessorAffinity = $gcSavedAffinity
    $env:VELA_GC_PAUSE_DIR = $gcSavedSamples
    $env:VELA_GC_THREAD_CYCLES = $gcSavedCycles
}
Write-Output $gcRun
if ($gcExit -ne 0) { throw "GC report failed, inspect $gcRun" }
~~~

`pause.json` contains per-repetition counters. `pause.log` records configuration and execution.
`samples/` contains maximum samples per phase and all overruns. Google Benchmark calibration also
produces CSV; include those rows in final acceptance. Run the following in the same PowerShell
session to verify the binary identity, registered cases, priority evidence, repetitions, and all
raw samples:

~~~powershell
@'
import csv
import hashlib
import json
from pathlib import Path
import subprocess
import sys
from tools.bench import REPORT_MODES, gc_pause_cases
from tools.gc_pause_report import LIMIT_NS, PHASES, gc_pause_report

output = Path(sys.argv[1])
settings = json.loads((output / 'settings.json').read_text(encoding='utf-8-sig'))
binary = Path('out/release/vela_benchmarks.exe')
assert hashlib.sha256(binary.read_bytes()).hexdigest().upper() == settings['binary_sha256']
pattern = REPORT_MODES['gc_pause_report'].filter_pattern
names = gc_pause_cases(subprocess.check_output([
    str(binary), '--benchmark_list_tests=true', '--benchmark_filter=' + pattern],
    text=True).splitlines())
assert names, 'empty GC registry'
(output / 'cases.txt').write_text('\n'.join(names) + '\n', encoding='utf-8')
report = json.loads((output / 'pause.json').read_text(encoding='utf-8-sig'))
repetitions = settings['repetitions']
gc_pause_report(report, names, repetitions)
rows = [row for row in report['benchmarks'] if row.get('run_type') == 'iteration']
assert len(rows) == len(names) * repetitions, 'incomplete repetitions'
assert all(row['high_highest_priority_verified'] == 1 and
           row['pro_audio_priority_verified'] == 1 for row in rows)
files = list((output / 'samples').glob('*.csv'))
assert files, 'missing raw samples'
samples = [row for path in files for row in csv.DictReader(path.open(encoding='utf-8'))]
maximum = max(float(row['wall_ns']) for row in samples)
assert maximum < LIMIT_NS and not any(row['kind'] == 'overrun' for row in samples)
calls = sum(row[f'{phase}_samples'] for row in rows for phase in PHASES)
print(f'{len(names)} cases, {int(calls)} formal calls, maximum including calibration {maximum / 1e6:.4f} ms')
'@ | python - $gcRun
if ($LASTEXITCODE -ne 0) { throw 'GC acceptance verification failed' }
~~~

## Scheduling evidence and result retention

MMCSS can temporarily lower the priority of a continuously busy thread. Before each call, the
benchmark waits until priority returns to 26. `priority_waits` and `scheduling_wait_ns` record the
wait; `cycle_wall_ns` includes it. `priority_changed_calls` and CSV `ending_priority` record a
downgrade during a call. The call's original wall time still participates in acceptance.

Use the CSV fields `benchmark`, `sequence`, `kind`, `before`, `after`, and `monotonic_start_ns` to locate a spike.
Set `VELA_GC_THREAD_CYCLES=1` for a diagnostic rerun with thread CPU-cycle and context-switch
deltas. Those counters do not provide an exact preemption duration and cannot be subtracted from
wall time. A separate scheduler trace can provide off-CPU diagnostics; the pause gate always uses
raw wall time.

Reports include the maximum call, overruns, call count, cycle median and CV, total GC time, and
priority-recovery wait. Record the date, source state, binary hash, command, and result for each
measurement. Promote aggregate results only under the
[retention rules](../../.agents/benchmark_results.md) and into the
[rolling summary](../../benchmarks/results/rolling_summary.json). Keep raw samples and temporary
logs in the operating-system temporary directory. Failed or incomplete measurements cannot be
promoted as successful results.

## Standalone program RSS

`python -m tools.vl bench --memory-report` runs each registered standalone production AOT workload
in a fresh Windows process. Each workload checks its inputs, warm-up, complete calls, steady live
plateau, and cleanup. After exit, the parent reads the process lifetime peak working set, including
initialization, warm-up, execution, cleanup, and exit. It subtracts neither baseline nor shared
pages.

Every sample must stay at or below 5 MiB. A single over-limit sample fails the run, keeps the failure
report and raw samples, and prevents `--retain` from promoting the result. RSS and GC pauses are
separate acceptance checks.
