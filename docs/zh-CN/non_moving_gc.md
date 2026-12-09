# 非移动式 GC 的周期耗时与停顿

本指南定义 GC 的计时边界、Windows 复测流程和结果验收方法。停顿门禁要求每次被测
GC 调用的原始墙钟严格小于 1 ms；等于 1,000,000 ns 也判失败，扣除量为 0。
一次测量的结论只适用于该次记录的二进制、负载、平台和调度配置。

分配、扫描、写屏障、分代和退休的实现契约统一见
[Architecture and Contracts：Object fields](../../.agents/architecture.md#object-fields)。
构建与验证顺序见[开发流程](../../.agents/development_workflow.md#validation-and-completion)。

## 计时与验收边界

| 指标 | 边界 |
| --- | --- |
| 单次原始墙钟 | 一次 StartCollection、Step 或指定根发布从进入到返回 |
| 完整周期 cycle_wall_ns | 从启动周期到最后步骤返回，包含记录、优先级检查与恢复等待 |
| GC 调用合计 | 一个周期内全部 GC 调用的原始墙钟之和 |
| 周期中位数与 CV | 先计算每轮的完整周期均值，再统计轮间中位数和变异系数 |
| 最大单次 | 全部重复中 Start、Roots、Mark、Sweep 的最大调用墙钟 |
| 超限 | 调用墙钟 ≥1,000,000 ns |
| 正式调用数 | 正式重复的实际调用数；额外校准调用另计并参加最大值与超限检查 |

`real_time` 保留各基准的计时范围。`cohort`、`root_buffer`、`inline_element` 测完整周期，
`generational_stream` 测包含 minor 和周期性 major 的连续流调用合计，`root_registry` 和
`handle_roots` 测完整周期。`wide_array`、`wide_object` 和 `sweep_root_publication` 的 `real_time`
只测首步或根发布。退休场景测该周期的 GC 调用合计。比较完整周期时统一读取
`cycle_wall_ns`，不能把首步时间当成整个周期。

停顿报告从可执行文件的注册表发现 `gc/` 场景，并通过
[`gc_pause_cases`](../../tools/bench.py) 排除明确的对照：纯读与空计时、借用根的同步扫描、
Map 引用吞吐和带追加的数组标记吞吐。新增 GC 场景默认纳入门禁，不另维护家族白名单。
每轮检查结果、存活对象和资源归还；缺少场景、正式重复或有效停顿计数即失败。

## Windows 复测

先完成 Release 构建，再独占测量负载。测量期间停止构建、测试和其他性能基准。
选定一颗可用的逻辑 CPU，记录并回读亲和性。下例使用 CPU 4、掩码 `0x10`。
进程使用 High，线程注册 MMCSS Pro Audio，并在每次 GC 调用前确认实际优先级为 26。
固定 CPU 限制运行位置；内核中断、DPC 和更高优先级线程仍可占用该 CPU。

在仓库根目录使用普通 PowerShell 执行：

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

`pause.json` 保留每轮计数，`pause.log` 保留配置验证和执行输出，`samples/` 保留每个
阶段的最大样本及全部超限样本。Google Benchmark 的额外校准也会生成 CSV；完整验收
必须把这些记录一起纳入判定。继续在同一 PowerShell 中执行：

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

## 调度证据与结果保留

MMCSS 会在连续占用 CPU 后临时降低线程优先级。基准等待优先级恢复到 26 后进入被测
函数；`priority_waits` 和 `scheduling_wait_ns` 记录等待，`cycle_wall_ns` 将其完整计入。
执行期间降级由 `priority_changed_calls` 和 CSV 的 `ending_priority` 记录，原始调用墙钟
照常参与最大值和超限判定。

出现尖峰时，用 CSV 中的 benchmark、sequence、kind、before、after、monotonic_start_ns 定位该次
调用。诊断复测可设置 `VELA_GC_THREAD_CYCLES=1`，保留线程 CPU 周期和上下文切换增量。
它们不能换算成该窗口精确的抢占时长，也不能直接从墙钟中相减。若另有同一线程和窗口的
调度轨迹，可单列 off-CPU 诊断；停顿门禁仍使用未经扣除的原始墙钟。

每份报告给出最大单次、超限次数、实际调用数、完整周期中位数及 CV、GC 调用合计和
优先级恢复等待。单次测量的日期、源码状态、二进制哈希、命令和结果属于测量证据。
正式摘要按[结果保留规则](../../.agents/benchmark_results.md)写入
[滚动摘要](../../benchmarks/results/rolling_summary.json)；原始样本和临时日志存放在
操作系统临时目录。失败或不完整的测量不得提升为成功摘要。

## 独立程序 RSS

`python -m tools.vl bench --memory-report` 在 Windows 上为每个已注册的独立 AOT 生产负载启动单独的进程。
每个样本使用新进程，执行既定输入、预热、完整调用、稳定存活量和最终清理检查。父进程
在退出后读取 Windows 生命周期 working-set 高水位，覆盖初始化、执行、清理和退出，
包括共享 DLL、程序页、原生分配和托管堆，不扣除任何基线或共享页。

报告要求每个样本的峰值 RSS 不超过 5 MiB。任意样本超限即返回失败，保留失败报告和
原始样本，并禁止 `--retain` 提升该次结果。RSS 与 GC 停顿分别验收，不能用一项结果
代替另一项。
