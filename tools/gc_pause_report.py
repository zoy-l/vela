"""Require every measured GC call's raw wall time to satisfy the hard limit."""

from tools.benchmark_report import iteration_rows, validate_counters


LIMIT_NS = 1000000
PHASES = ('start', 'roots', 'mark', 'sweep')
COUNTERS = ('hard_limit_ns', 'hard_limit_passed', 'hard_limit_violations') + tuple(
    f'{phase}_{suffix}' for phase in PHASES
    for suffix in ('maximum_ns', 'samples'))


def gc_pause_report(report: dict, expected_cases: list[str], repetitions: int) -> str:
    rows = iteration_rows(report, expected_cases, repetitions)
    lines = [f'Every GC wall-clock pause must be below {LIMIT_NS:,} ns ({LIMIT_NS / 1e6:g} ms).',
             'All repetitions count. No scheduler delay is subtracted.', '',
             '| Case | Largest pause ns | Violations | Result |',
             '| --- | ---: | ---: | --- |']
    failed = []
    for name, entries in rows.items():
        maximum = 0
        violations = 0
        for entry in entries:
            missing = [field for field in COUNTERS if field not in entry]
            if missing:
                raise ValueError(f'{name}: missing GC pause counters: {", ".join(missing)}')
            validate_counters(name, entry, COUNTERS)
            if entry['hard_limit_ns'] != LIMIT_NS:
                raise ValueError(f'{name}: incorrect pause limit')
            phase_max = max(entry[f'{phase}_maximum_ns'] for phase in PHASES)
            sample_count = sum(entry[f'{phase}_samples'] for phase in PHASES)
            count = entry['hard_limit_violations']
            exceeded = phase_max >= LIMIT_NS
            if (sample_count <= 0 or count != int(count) or count > sample_count or
                    exceeded != (count > 0) or entry['hard_limit_passed'] != int(not exceeded)):
                raise ValueError(f'{name}: inconsistent pause acceptance counters')
            maximum = max(maximum, phase_max)
            violations += int(count)
        if violations:
            failed.append(name)
        lines.append(f'| {name} | {maximum:.0f} | {violations} | '
                     f'{"FAIL" if violations else "PASS"} |')
    text = '\n'.join(lines) + '\n'
    if failed:
        raise ValueError(text + f'Wall-clock pause limit failed in {len(failed)} case(s). '
                         'Every raw overrun counts as a failure. Raw JSON retained.')
    return text
