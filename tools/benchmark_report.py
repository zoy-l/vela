"""Summarize selected execution backends, cold calls, compilation and memory separately."""

from __future__ import annotations

from collections import defaultdict
from collections.abc import Iterable
import json
import math
from pathlib import Path
import re
from statistics import mean, median, stdev


ALGORITHM_WORKLOADS = frozenset(case["name"] for case in json.loads(
    (Path(__file__).resolve().parent.parent / "benchmarks/algorithms/cases.json").read_text(encoding="utf-8")))


CASE = re.compile(
    r"^(compare|first|compile)/(cpp|jit|representative)/"
    r"([^/]+)/(\d+)(?:/real_time)?$")
MICROSECONDS = {"ns": 0.001, "us": 1.0, "ms": 1000.0, "s": 1_000_000.0}
LABELS = {"cpp": "C++", "jit": "Vela JIT", "representative": "Vela compile"}
NATIVE_CASE = re.compile(
    r"^native/(cpp|cpp_indirect|baseline|optimized|aot|baseline_control|optimized_control|aot_control)/"
    r"(empty|integer|double|boolean|string_borrow(?:_\d+)?)/(\d+)/real_time$")
TEMPORARY_OBJECT_CASE = re.compile(
    r"^(?:aot/(native)|hot/steady/(baseline|optimized))/temporaryObjects/(\d+)/real_time$")
STEADY_WORKLOAD = r"((?:[^/]+/)*[^/]+)/(\d+)/real_time"
AOT_CASE = re.compile(r"aot/(native|cpp|first_native)/" + STEADY_WORKLOAD)
JIT_STEADY_CASE = re.compile(r"hot/steady/(baseline|optimized)/" + STEADY_WORKLOAD)
NATIVE_BASELINES = {
    "math_atan2": "Same varying integer inputs, double conversions, std::atan2 semantics, scaled rounding and checksum. Compilation/input setup excluded; Vela includes ordinary native binding calls.",
    "math_cbrt": "Same positive/negative inputs, std::cbrt semantics, scaled rounding and checksum. The C++ kernel is independently compiled without fast-math.",
    "math_hypot": "Same nonconstant pairs, std::hypot semantics, scaled rounding and checksum. C++ does not replace hypot with an overflow-prone sqrt(x*x+y*y).",
    "math_remainder": "Both use IEEE remainder with nearest-even quotient; varying inputs and scaled integer checksum. This is not a comparison against fmod or the % operator.",
    "string_boundary": "Same valid UTF-8 containing multibyte characters and NUL; same byte-offset domain including out-of-range and continuation bytes; constant-time boundary check.",
    "string_slice_bytes": "Same validated byte boundaries and copied output larger than common C++ SSO capacity. Both account for output code-point length; C++ std::string releases each result, Vela includes automatic GC.",
    "string_replace_bytes": "Same checked byte ranges and alternating replacement lengths. C++ reserves one result and appends prefix/replacement/suffix; both compute output code-point length. Allocator/GC lifetime differences remain included.",
    "string_byte_offset": "Same mixed UTF-8 input and queries including invalid/end positions. Both retain a position cache and select the nearest endpoint; C++ does not rescan from the start for each query.",
    "string_trim": "Same Unicode White_Space contract and unchanged/padded/all-whitespace inputs. Unchanged content is borrowed, changed content is copied and its code-point length is computed; GC is included only on the Vela side.",
    "dynamic_values": "Mixed arrays: C++ std::variant<int64_t, string, bool>; Vela dynamic[] with is checks and typed reads.",
    "dynamic_dispatch": "Bound calls: C++ std::function with a statically typed signature; Vela resolves a public method on a dynamic receiver and checks the int result. C++ has no runtime member-name lookup.",
    "json_roundtrip": "Construct, encode, decode and validate ordered records containing Unicode and mixed arrays. C++ uses pinned yyjson DOM arenas; Vela uses native Map/dynamic[] graphs, runtime checks and GC. The ratio includes these representation and contract differences, not only generated-code execution.",
    "byte_data_little": "Zeroed byte buffer, unaligned 64-bit stores/loads and an owner-alias check; C++ vector<byte>/memcpy with explicit little endian.",
    "byte_data_big": "Zeroed byte buffer, unaligned 64-bit stores/loads and an owner-alias check; C++ vector<byte>/memcpy with explicit big endian.",
    "regexp_records": "Both compile pinned PCRE2 with UTF/UCP, matching newline/BSR settings, interpreter budgets and no JIT. Build Unicode input, collect nonempty matches, convert coordinates to code points, copy captures and parse numbers inside timing.",
    "numeric_parse": "Format integers, parse decimal int/double values, verify the fraction and accumulate. C++ uses from_chars and pinned Abseil SimpleAtod; inputs are valid decimal strings.",
    "ascii_case": "Construct ASCII strings and verify upper/lower round trips. C++ uses ASCII character mapping; this workload makes no Unicode-casing comparison.",
    "utc_roundtrip": "Construct UTC timestamps, format canonical milliseconds, parse and inspect calendar fields. C++ uses pinned Abseil Time; inputs are valid canonical UTC strings, not the complete Vela error/range contract.",
}


def benchmark_option(arguments: list[str], name: str, default: str) -> str:
    value = default
    for index, argument in enumerate(arguments):
        if argument == f'--{name}':
            if index + 1 == len(arguments):
                raise ValueError(f'--{name} requires a value')
            value = arguments[index + 1]
        elif argument.startswith(f'--{name}='):
            value = argument.partition('=')[2]
    return value


def default_jit_comparison_cases(cases: list[str]) -> list[str]:
    jit_workloads = {match.groups()[1:] for name in cases
                     if (match := JIT_STEADY_CASE.fullmatch(name)) is not None}
    return [name for name in cases if (match := AOT_CASE.fullmatch(name)) is None
            or match.groups()[1:] in jit_workloads]


def variation(values: list[float]) -> str:
    return f"{stdev(values) / mean(values):.1%}" if len(values) > 1 else "-"


def median_cell(values: Iterable[float], precision: int, divisor: float = 1.0) -> str:
    return f"{median(values) / divisor:.{precision}f}"


def median_cells(entries: list[dict], fields: tuple[str, ...], precision: int,
                 divisor: float = 1.0) -> list[str]:
    return [median_cell((entry[field] for entry in entries), precision, divisor) for field in fields]


def checked_result(name: str, entry: dict) -> float:
    result = entry["result"]
    expected = entry.get("expected_result", result)
    if (not math.isfinite(result) or not math.isfinite(expected) or
            not math.isclose(result, expected, rel_tol=1e-12, abs_tol=1e-10)):
        raise ValueError(f"{name}: checksum mismatch")
    return expected


def checked_steady_result(name: str, backend: str, entry: dict) -> float:
    resident = entry["process_resident_bytes"]
    if not math.isfinite(resident) or resident <= 0:
        raise ValueError(f"{name}: invalid resident-memory counter")
    if backend != "cpp" and (entry["baseline_bytes"] != entry["retained_bytes"] or
                             entry["remaining_suspended_frames"] != 0 or entry["remaining_saved_bytes"] != 0):
        raise ValueError(f"{name}: retained temporary state after completion and GC")
    return checked_result(name, entry)


def iteration_rows(report: dict, expected_cases: list[str], repetitions: int) -> dict[str, list[dict]]:
    expected = set(expected_cases)
    if not expected or repetitions < 1:
        raise ValueError("Comparison requires selected cases and positive repetitions")
    rows: dict[str, list[dict]] = defaultdict(list)
    for entry in report["benchmarks"]:
        if entry.get("error_occurred"):
            raise ValueError(f'{entry["name"]}: {entry.get("error_message", "benchmark failed")}')
        if entry.get("run_type", "iteration") == "iteration":
            rows[entry.get("run_name", entry["name"])].append(entry)
    if set(rows) != expected:
        raise ValueError(f"Comparison cases differ from registry: missing {sorted(expected - rows.keys())}; "
                         f"unexpected {sorted(rows.keys() - expected)}")
    for name, entries in rows.items():
        if (len(entries) != repetitions or
                any(entry.get("repetitions", 1) != repetitions for entry in entries) or
                {entry.get("repetition_index", 0) for entry in entries} != set(range(repetitions))):
            raise ValueError(f"{name}: incomplete or duplicate repetitions")
        times = [entry["real_time"] * MICROSECONDS[entry["time_unit"]] for entry in entries]
        if any(not math.isfinite(value) or value <= 0 for value in times):
            raise ValueError(f"{name}: invalid wall time")
    return rows


def validate_counters(name: str, entry: dict, fields: tuple[str, ...]) -> None:
    for field in fields:
        value = entry[field]
        if not math.isfinite(value) or value < 0:
            raise ValueError(f"{name}: invalid {field}")


def append_temporary_object_allocations(lines: list[str], rows: dict[str, list[dict]]) -> None:
    fields = ("allocations_per_invocation", "allocation_bytes_per_invocation")
    allocations = {}
    for name, entries in rows.items():
        match = TEMPORARY_OBJECT_CASE.fullmatch(name)
        if not match:
            continue
        aot, jit, size = match.groups()
        for entry in entries:
            validate_counters(name, entry, fields)
        allocations[int(size), aot or jit] = [median(entry[field] for entry in entries) for field in fields]
    if not allocations:
        return
    lines.extend(["", "temporaryObjects measures temporary object construction, scalar formatting "
                  "and length consumption. C++ uses local values with ordinary optimization; "
                  "Vela may eliminate objects and strings. These are language-workload timings, "
                  "not collector-speed comparisons. Automatic GC remains timed; final forced "
                  "collection is excluded. Use vl bench --gc-report for collector measurements.",
                  "Managed allocation counts and bytes are per complete timed invocation, include "
                  "Heap-accounted external blocks, and exclude warm-up and final collection. "
                  "They are independent of end-of-run live heap snapshots and do not count C++ allocations.", "",
                  "| Workload | Size | Backend | Managed allocations/invocation | Allocation bytes/invocation |",
                  "| --- | ---: | --- | ---: | ---: |"])
    for (size, backend), values in sorted(allocations.items()):
        lines.append(f"| temporaryObjects | {size} | {backend} | {values[0]:.1f} | {values[1]:.1f} |")


def aot_comparison_report(report: dict, expected_cases: list[str], repetitions: int) -> str:
    if not expected_cases or any(AOT_CASE.fullmatch(name) is None for name in expected_cases):
        raise ValueError("No supported AOT comparison cases selected")
    rows = iteration_rows(report, expected_cases, repetitions)
    samples = {}
    steady = {}
    checksums = defaultdict(set)
    for name, entries in rows.items():
        backend, workload, size = AOT_CASE.fullmatch(name).groups()
        key = workload, int(size)
        samples[backend, *key] = [entry["real_time"] * MICROSECONDS[entry["time_unit"]] for entry in entries]
        if backend == "first_native":
            continue
        steady[backend, *key] = entries
        checksums[key].update(checked_steady_result(name, backend, entry) for entry in entries)
        if backend == "cpp":
            continue
        fields = ("baseline_bytes", "allocated_bytes", "retained_bytes", "committed_bytes",
                  "suspended_frames", "saved_state_bytes", "entry_frame_bytes", "entry_shadow_slots",
                  "entry_static_root_stores")
        for entry in entries:
            validate_counters(name, entry, fields)
    if any(len(values) != 1 for values in checksums.values()):
        raise ValueError("AOT and C++ checksums differ")
    lines = ["Offline AOT and C++: median wall microseconds per workload.",
             f"Every selected case passed all {repetitions} repetitions and checksum checks.",
             "Steady execution excludes compilation, instantiation and warm-up. First native execution "
             "uses a fresh instance and includes lazy initialization, with instantiation excluded.",
             "C++ uses ordinary values, vector/string/unique_ptr ownership, and the same host kernel. "
             "Its async case queues two Future observation boundaries per element on the shared scheduler.",
             "Arithmetic computes a sum of squares over runtime-prepared int64 data; calls reduces "
             "the same data through an increment function with normal inlining on both sides. "
             "Input preparation is excluded. Ratios include the real language entry and safety contracts, "
             "not a subtraction of independently timed wrappers.",
             "Memory counters describe the Vela GC heap and saved continuations; they are not process RSS.", "",
             "| Workload | Size | AOT us | C++ us | First AOT us | AOT/C++ | CV AOT/C++ |",
             "| --- | ---: | ---: | ---: | ---: | ---: | --- |"]
    keys = sorted({(workload, size) for _, workload, size in samples})
    paired_ratios = []
    for workload, size in keys:
        values = {backend: samples.get((backend, workload, size), [])
                  for backend in ("native", "cpp", "first_native")}
        medians = {backend: median(times) for backend, times in values.items() if times}
        elapsed = [f"{medians[backend]:.3f}" if backend in medians else "-" for backend in values]
        ratio_cell = "-"
        if "native" in medians and "cpp" in medians:
            ratio = medians["native"] / medians["cpp"]
            ratio_cell = f"{ratio:.3f}"
            paired_ratios.append(ratio)
        cvs = "/".join(variation(values[backend]) if values[backend] else "-" for backend in ("native", "cpp"))
        lines.append("| " + " | ".join([workload, str(size), *elapsed, ratio_cell, cvs]) + " |")
    if paired_ratios:
        geometric_mean = math.exp(mean(math.log(value) for value in paired_ratios))
        lines.extend(["", f"Geometric mean AOT/C++ over {len(paired_ratios)} paired workloads: {geometric_mean:.2f}x."])
    append_temporary_object_allocations(lines, rows)
    if any(workload in ALGORITHM_WORKLOADS for workload, _ in keys):
        lines.extend(["", "The algorithm workloads use the same source as the JIT comparisons. Input preparation is excluded; "
                      "each timed call checks its result, and particle positions advance between calls. "
                      "Floating-point work uses double; sorting is stable on both sides. "
                      "Vela retains checked int64 arithmetic, managed containers and GC ownership. "
                      "SHA and iterative Fibonacci explicitly wrap at 32 bits."])
    lines.extend(["", "| Workload | Size | Backend | Baseline bytes | End bytes | Retained bytes | Committed bytes | Suspended frames | Saved bytes |",
                  "| --- | ---: | --- | ---: | ---: | ---: | ---: | ---: | ---: |"])
    for workload, size in keys:
        entries = steady.get(("native", workload, size))
        if entries:
            values = median_cells(entries, ("baseline_bytes", "allocated_bytes", "retained_bytes",
                                            "committed_bytes", "suspended_frames", "saved_state_bytes"), 0)
            lines.append("| " + " | ".join([workload, str(size), "native", *values]) + " |")
    lines.extend(["", "Native frame storage is the declared LLVM frame aggregate before optimization; "
                  "it is not measured machine-stack usage. Root stores count planned safepoint writes before LLVM optimization.", "",
                  "| Workload | Size | AOT frame storage bytes | AOT shadow slots | AOT static root stores |",
                  "| --- | ---: | ---: | ---: | ---: |"])
    for workload, size in keys:
        entries = steady.get(("native", workload, size))
        fields = ("entry_frame_bytes", "entry_shadow_slots", "entry_static_root_stores")
        columns = median_cells(entries, fields, 0) if entries else ["-"] * len(fields)
        lines.append("| " + " | ".join([workload, str(size), *columns]) + " |")
    lines.extend(["", "Process resident snapshots include the complete comparison executable and prior "
                  "work in this process. Run one backend filter per process to compare resident costs. "
                  "These are not peak RSS or the footprint of a standalone AOT application.", "",
                  "| Workload | Size | Backend | Process resident bytes |",
                  "| --- | ---: | --- | ---: |"])
    for (backend, workload, size), entries in sorted(steady.items()):
        resident = median_cell((entry["process_resident_bytes"] for entry in entries), 0)
        lines.append("| " + " | ".join([workload, str(size), backend, resident]) + " |")
    return "\n".join(lines) + "\n"


def comparison_report(report: dict, expected_cases: list[str], repetitions: int) -> str:
    if not expected_cases or any(CASE.fullmatch(name) is None for name in expected_cases):
        raise ValueError("No supported comparison cases selected")
    rows = iteration_rows(report, expected_cases, repetitions)
    samples: dict[tuple[str, str, str, int], list[float]] = {}
    counters: dict[tuple[str, str, int], dict[str, list[float]]] = {}
    allocation_fields = ("allocation_bytes_per_iteration", "allocation_count_per_iteration",
                         "peak_live_growth_bytes")
    for name, entries in rows.items():
        match = CASE.fullmatch(name)
        phase, backend, workload, size_text = match.groups()
        size = int(size_text)
        times = [entry["real_time"] * MICROSECONDS[entry["time_unit"]] for entry in entries]
        samples[phase, backend, workload, size] = times
        if phase != "compare" or backend == "cpp":
            continue
        fields = ("baseline_bytes", "allocated_bytes", "retained_bytes", "committed_bytes")
        for entry in entries:
            validate_counters(name, entry, fields)
        values = {field: [entry[field] for entry in entries] for field in fields}
        if any(field in entry for entry in entries for field in allocation_fields):
            for entry in entries:
                if not all(field in entry for field in allocation_fields):
                    raise ValueError(f"{name}: incomplete allocation counters")
                validate_counters(name, entry, allocation_fields)
            values.update({field: [entry[field] for entry in entries]
                           for field in allocation_fields})
        counters[backend, workload, size] = values

    lines = ["Median wall time per complete workload (microseconds).",
             "Ratios are Vela / the named backend; lower is better.",
             "Execution excludes source loading, native compilation, input setup and warm-up; "
             "normal GC remains timed.",
             f"Every selected case passed all {repetitions} repetitions.", ""]

    def table(phase: str, backends: tuple[str, ...], title: str) -> None:
        keys = sorted({(workload, size) for kind, _, workload, size in samples if kind == phase})
        if not keys:
            return
        lines.extend([title, ""])
        ratios = tuple(backend for backend in backends if backend != "jit") if phase != "compile" else ()
        columns = ["Workload", "Size", *(LABELS[backend] + " (us)" for backend in backends),
                   *("Vela/" + LABELS[backend] for backend in ratios),
                   "Samples " + "/".join(LABELS[backend] for backend in backends),
                   "CV " + "/".join(LABELS[backend] for backend in backends)]
        lines.extend(["| " + " | ".join(columns) + " |",
                      "| --- | " + " | ".join("---:" for _ in columns[1:]) + " |"])
        for workload, size in keys:
            values = {backend: samples.get((phase, backend, workload, size), []) for backend in backends}
            medians = {backend: median(times) for backend, times in values.items() if times}
            elapsed = [f"{medians[backend]:.3f}" if backend in medians else "-" for backend in backends]
            compared = [f'{medians["jit"] / medians[backend]:.2f}x'
                        if "jit" in medians and backend in medians else "-" for backend in ratios]
            counts = "/".join(str(len(values[backend])) for backend in backends)
            cvs = "/".join(variation(values[backend]) if values[backend] else "-" for backend in backends)
            lines.append("| " + " | ".join([workload, str(size), *elapsed, *compared, counts, cvs]) + " |")
        lines.append("")

    table("compare", ("cpp", "jit"), "Steady execution after warm-up.")
    table("first", ("jit",),
          "First invocation in a fresh state. Setup, compilation and destruction are excluded; "
          "lazy initialization during this invocation is included.")
    table("compile", ("representative",),
          "Compilation with a reusable JIT engine. Vela performs semantic analysis, optimization "
          "and native code preparation.")

    lines.extend(["Heap snapshots in bytes (medians), including rooted input and program/library objects.",
                  "Retained is after full GC; these counters are not process RSS.", "",
                  "| Workload | Size | Backend | Baseline | End heap | After GC | Committed |",
                  "| --- | ---: | --- | ---: | ---: | ---: | ---: |"])
    fields = ("baseline_bytes", "allocated_bytes", "retained_bytes", "committed_bytes")
    for (backend, workload, size), values in sorted(counters.items(), key=lambda item: (item[0][1:],
                                                                                     item[0][0])):
        numbers = [f"{median(values[field]):.0f}" if field in values else "-" for field in fields]
        lines.append("| " + " | ".join([workload, str(size), LABELS[backend], *numbers]) + " |")
    allocations = [(key, values) for key, values in counters.items()
                   if "allocation_bytes_per_iteration" in values]
    if allocations:
        lines.extend(["", "Vela allocation pressure per complete workload (normal GC remains timed).",
                      "These are managed heap counters, not C++ allocator measurements or isolated GC timings.", "",
                      "| Workload | Size | Allocated bytes/iteration | Allocations/iteration | Peak live growth bytes |",
                      "| --- | ---: | ---: | ---: | ---: |"])
        for (_, workload, size), values in sorted(allocations):
            numbers = [f"{median(values[field]):.2f}" for field in allocation_fields]
            lines.append("| " + " | ".join([workload, str(size), *numbers]) + " |")
    notes = [(name, note) for name, note in NATIVE_BASELINES.items()
             if any(workload == name for _, _, workload, _ in samples)]
    if notes:
        lines.extend(["", "Native baseline contracts (workload-local construction and ordinary GC are timed; final collection is excluded).",
                      "C++ may inline or vectorize these implementations; ratios compare complete workloads.", ""])
        lines.extend(f"- `{name}`: {note}" for name, note in notes)
    return "\n".join(lines) + "\n"


def jit_comparison_report(report: dict, expected_cases: list[str], repetitions: int) -> str:
    lifecycle_pattern = re.compile(
        r"^hot/(baseline|optimized)/(edits|closures|instances|continuations|rebuild|active|virtual)(?:/(\d+))?/manual_time$")
    scaling_pattern = re.compile(
        r"^hot/scaling/(baseline|optimized)/(independent|imports|fanout)/(\d+)/manual_time$")
    rows = iteration_rows(report, expected_cases, repetitions)
    lifecycle = {}
    scaling = {}
    samples = {}
    counters = {}
    checksums = defaultdict(set)
    for name, entries in rows.items():
        match = AOT_CASE.fullmatch(name) or JIT_STEADY_CASE.fullmatch(name)
        if match is None or match[1] == "first_native":
            scaling_match = scaling_pattern.fullmatch(name)
            if scaling_match is not None:
                tier, graph, count = scaling_match.groups()
                files = int(count)
                affected = 1 if tier == "baseline" or graph == "independent" else (
                    files if graph == "fanout" else 2)
                for entry in entries:
                    if (entry["files"] != files or entry["affected_functions"] != affected or
                            entry["compiled_functions"] != affected or
                            entry["released_code_images"] != 1):
                        raise ValueError(f"{name}: invalid incremental compilation or image retirement")
                    validate_counters(name, entry, ("source_ns", "source_loading_ns", "type_checking_ns", "typed_ir_ns",
                                  "code_ns", "pause_ns", "llvm_lowering_ns",
                                  "llvm_optimization_ns", "machine_compilation_ns", "linking_ns"))
                scaling[name] = entries
                continue
            lifecycle_match = lifecycle_pattern.fullmatch(name)
            if lifecycle_match is None:
                raise ValueError(f"Unsupported JIT comparison case: {name}")
            for entry in entries:
                if entry["released_code_images"] != 1 or entry["released_suspended_frames"] != 0:
                    raise ValueError(f"{name}: old images or suspended frames survived release")
                if (lifecycle_match[2] == "virtual" and
                        entry["materialized_objects"] != (1 if lifecycle_match[1] == "optimized" else 0)):
                    raise ValueError(f"{name}: incorrect materialized object count")
                validate_counters(name, entry, ("pause_ns", "pause_max_ns", "source_ns", "llvm_lowering_ns",
                              "llvm_optimization_ns", "machine_compilation_ns", "linking_ns",
                              "instantiation_ns", "validation_ns", "state_preparation_ns",
                              "deoptimization_ns", "commit_ns", "refresh_ns", "entry_ns",
                              "stopping_ns", "new_isolate_preparation_ns", "safepoint_waiting_ns",
                              "materialization_ns", "materialized_objects"))
            lifecycle[name] = entries
            continue
        backend, workload, size_text = match.groups()
        key = workload, int(size_text)
        samples[backend, *key] = [entry["real_time"] * MICROSECONDS[entry["time_unit"]]
                                 for entry in entries]
        counters[backend, *key] = entries
        for entry in entries:
            checksums[key].add(checked_steady_result(name, backend, entry))
            if backend in {"baseline", "optimized"}:
                for field in ("code_batches", "code_executable_bytes"):
                    value = entry[field]
                    if not math.isfinite(value) or value <= 0:
                        raise ValueError(f"{name}: invalid {field}")
                validate_counters(name, entry,
                                  ("code_read_only_bytes", "code_writable_bytes", "external_field_bytes"))
    backends = ("cpp", "native", "baseline", "optimized")
    keys = sorted(checksums)
    for key in keys:
        if len(checksums[key]) != 1 or any((backend, *key) not in samples for backend in backends):
            raise ValueError(f"{key}: requires matching C++, AOT, baseline and optimized JIT samples")
    lines = ["Reloadable JIT comparison: median wall microseconds per complete workload.",
             f"All selected cases passed all {repetitions} repetitions.",
             "Compilation and warm-up are excluded from steady timing. Named dispatch, precise roots, "
             "safepoints, external fields and ordinary GC remain enabled. Optimized code retains "
             "old-version baseline recovery; the closed AOT comparison uses its normal layout and call policy.",
             "Arithmetic reads runtime-prepared arrays; calls permits normal inlining in every backend. "
             "Input preparation is excluded from steady timing.", "",
             "| Workload | Size | C++ us | AOT us | Baseline us | Optimized us | Baseline/AOT | Optimized/AOT | AOT/C++ | Optimized/C++ | CV C++/AOT/baseline/optimized |",
             "| --- | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: | --- |"]
    ratios = {backend: [] for backend in ("baseline", "optimized")}
    qualified = {"native": 0, "optimized": 0}
    for key in keys:
        values = {backend: samples[backend, *key] for backend in backends}
        medians = {backend: median(elapsed) for backend, elapsed in values.items()}
        for backend in ("baseline", "optimized"):
            ratios[backend].append(medians[backend] / medians["native"])
        qualified["native"] += medians["native"] <= 2 * medians["cpp"]
        qualified["optimized"] += medians["optimized"] <= 3 * medians["cpp"]
        lines.append("| " + " | ".join([key[0], str(key[1]),
                                        *[f"{medians[backend]:.3f}" for backend in backends],
                                        f'{medians["baseline"] / medians["native"]:.2f}x',
                                        f'{medians["optimized"] / medians["native"]:.2f}x',
                                        f'{medians["native"] / medians["cpp"]:.2f}x',
                                        f'{medians["optimized"] / medians["cpp"]:.2f}x',
                                        "/".join(variation(values[backend]) for backend in backends)]) + " |")
    if keys:
        lines.append(f'AOT ≤ 2× C++: {qualified["native"]}/{len(keys)}; '
                     f'optimized JIT ≤ 3× C++: {qualified["optimized"]}/{len(keys)}. '
                     'All selected workloads, including arithmetic and fields, count toward these totals.')
    for backend, values in ratios.items():
        if values:
            ratio = math.exp(mean(math.log(value) for value in values))
            lines.append(f"Geometric mean {backend} JIT/AOT over {len(keys)} paired workloads: {ratio:.2f}x.")
            selected = [value for key, value in zip(keys, values) if key[0] != "fields"]
            if selected and len(selected) != len(values):
                ratio = math.exp(mean(math.log(value) for value in selected))
                lines.append(f"Geometric mean {backend} JIT/AOT excluding fields "
                             f"over {len(selected)} paired workloads: {ratio:.2f}x.")
    append_temporary_object_allocations(lines, rows)
    suite_fields = ("suite_preparation_ns", "file_capture_ns", "engine_creation_ns", "source_total_ns",
                    "code_total_ns", "source_loading_ns", "type_checking_ns", "typed_ir_ns",
                    "llvm_lowering_ns", "llvm_optimization_ns", "machine_compilation_ns", "linking_ns")
    suites = {}
    for key in keys:
        suite = "algorithms" if key[0] in ALGORITHM_WORKLOADS else "aot"
        for backend in ("baseline", "optimized"):
            for entry in counters[backend, *key]:
                validate_counters(f"{suite}/{backend}", entry, suite_fields)
                values = tuple(entry[field] for field in suite_fields)
                previous = suites.setdefault((suite, backend), values)
                if previous != values:
                    raise ValueError(f"{suite}/{backend}: suite was compiled more than once")
    if suites:
        context = report.get("context", {})
        if (context.get("jit_steady_setup") != "shared-image/fresh-isolate/v1" or
                context.get("jit_prepared_suites") != str(len(suites))):
            raise ValueError("Invalid shared-image JIT preparation context")
        lines.extend(["", "Suite preparation before all calibration and sampling, microseconds. "
                      "Each selected source suite/tier is compiled once with the object cache disabled. "
                      "These are single setup observations, not repeated cold-start measurements. "
                      "Other workloads and repetitions share the same image.", "",
                      "| Suite | Backend | " + " | ".join(field.removesuffix("_ns") + " us" for field in suite_fields) + " |",
                      "| --- | --- | " + " | ".join("---:" for _ in suite_fields) + " |"])
        for (suite, backend), values in sorted(suites.items()):
            lines.append("| " + " | ".join([suite, backend, *[f"{value / 1000:.3f}" for value in values]]) + " |")
    startup_fields = ("load_ns", "instantiation_ns", "initial_publication_pause_ns", "first_execution_ns")
    lines.extend(["", "Fresh-Isolate setup and first workload execution from a shared image, median microseconds. "
                  "load_ns includes Isolate creation and initial publication, and excludes suite compilation. "
                  "Algorithm input preparation runs after loading and before first_execution_ns; "
                  "it is excluded from both first-workload and steady timing.", "",
                  "| Workload | Backend | " + " | ".join(field.removesuffix("_ns") + " us" for field in startup_fields) + " |",
                  "| --- | --- | " + " | ".join("---:" for _ in startup_fields) + " |"])
    for key in keys:
        for backend in ("baseline", "optimized"):
            entries = counters[backend, *key]
            numbers = median_cells(entries, startup_fields, 3, 1000)
            lines.append("| " + " | ".join([key[0], backend, *numbers]) + " |")
    lines.extend(["", "Memory is reported separately from timing. Linked code/image counters count block "
                  "contents, excluding allocator page padding and OS debugger overhead. Read-only image "
                  "contents include linked constants and unwind information. Owned image data is stored "
                  "separately from ORC blocks and contains source versions and location maps. "
                  "Constant/debug payload counters describe logical image contents, including source "
                  "text and locations; they overlap image data or linked blocks and exclude allocator, string "
                  "deduplication and OS registration overhead. Process resident memory includes LLVM and "
                  "all prepared shared images; frontend snapshots are released after compilation. "
                  "Resident samples share a process and may "
                  "include LLVM initialized by earlier cases; they are not independent backend footprints. "
                  "Compilation peak is the process lifetime "
                  "resident high-water mark sampled after compilation; run one case in a fresh process "
                  "to attribute it to that workload.", "",
                  "| Workload | Size | Backend | Heap after GC | External fields | Executable | Read-only linked | Writable linked | Code batches | Image data | Images | Resident | Constant payload | Debug payload | Compilation process peak |",
                  "| --- | ---: | --- | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: |"])
    fields = ("retained_bytes", "external_field_bytes", "code_executable_bytes", "code_read_only_bytes",
              "code_writable_bytes", "code_batches", "image_data_bytes", "code_images", "process_resident_bytes", "constant_payload_bytes",
              "debug_payload_bytes", "compilation_peak_resident_bytes")
    for key in keys:
        for backend in backends:
            entries = counters[backend, *key]
            numbers = [median_cell((entry[field] for entry in entries), 0) if field in entries[0] else "-"
                       for field in fields]
            lines.append("| " + " | ".join([key[0], str(key[1]), backend, *numbers]) + " |")
    if lifecycle:
        fields = ("source_ns", "llvm_lowering_ns", "llvm_optimization_ns", "machine_compilation_ns",
                  "linking_ns", "safepoint_waiting_ns", "instantiation_ns", "validation_ns",
                  "materialization_ns", "state_preparation_ns", "deoptimization_ns", "commit_ns", "pause_ns", "pause_max_ns",
                  "new_isolate_preparation_ns", "stopping_ns", "entry_ns", "refresh_ns")
        lines.extend(["", "Reload lifecycle: wall microseconds per edit, including compilation. "
                      "Stage counters are per-edit averages; pause_max_ns records the largest complete "
                      "runtime pause in the sample. Instance expansion occurs on the first edit. "
                      "No framework refresh callback is installed, so refresh_ns is zero.", "",
                      "| Case | Total us | CV | Materialized objects | " + " | ".join(field.removesuffix("_ns") + " us" for field in fields) + " |",
                      "| --- | ---: | --- | ---: | " + " | ".join("---:" for _ in fields) + " |"])
        for name, entries in sorted(lifecycle.items()):
            times = [entry["real_time"] * MICROSECONDS[entry["time_unit"]] for entry in entries]
            numbers = median_cells(entries, fields, 3, 1000)
            materialized = median(entry["materialized_objects"] for entry in entries)
            lines.append("| " + " | ".join([name, f"{median(times):.3f}", variation(times),
                                            f"{materialized:.3f}", *numbers]) + " |")
        fields = ("heap_bytes", "external_field_bytes", "executable_bytes", "read_only_bytes",
                  "writable_bytes", "image_data_bytes", "constant_payload_bytes", "debug_payload_bytes", "code_batches", "code_images",
                  "suspended_frames", "saved_state_bytes")
        lines.extend(["", "Lifecycle memory snapshots after full GC, in bytes/counts. "
                      "Retained includes deliberately live old closures or continuations; released "
                      "drops them and verifies exactly one current image remains. Unchanged machine code "
                      "can be shared from earlier batches without retaining their source images.", "",
                      "| Case | State | " + " | ".join(fields) + " |",
                      "| --- | --- | " + " | ".join("---:" for _ in fields) + " |"])
        for name, entries in sorted(lifecycle.items()):
            for phase in ("before", "retained", "released"):
                if phase + "_heap_bytes" not in entries[0]:
                    continue
                numbers = median_cells(entries, tuple(phase + "_" + field for field in fields), 0)
                lines.append("| " + " | ".join([name, phase, *numbers]) + " |")
    if scaling:
        fields = ("source_ns", "source_loading_ns", "type_checking_ns", "typed_ir_ns",
                  "code_ns", "llvm_lowering_ns", "llvm_optimization_ns",
                  "machine_compilation_ns", "linking_ns", "pause_ns")
        lines.extend(["", "Hot reload scaling: one changed module per update. Independent modules and "
                      "imports keep the affected graph fixed as unrelated files grow; fanout grows the "
                      "actual direct-call dependency graph. Each update checks the result, exact compiled "
                      "function count and image retirement.", "",
                      "| Case | Total us | CV | Compiled functions | " + " | ".join(
                          field.removesuffix("_ns") + " us" for field in fields) + " |",
                      "| --- | ---: | --- | ---: | " + " | ".join("---:" for _ in fields) + " |"])
        for name, entries in sorted(scaling.items()):
            times = [entry["real_time"] * MICROSECONDS[entry["time_unit"]] for entry in entries]
            numbers = median_cells(entries, fields, 3, 1000)
            compiled = median(entry["compiled_functions"] for entry in entries)
            lines.append("| " + " | ".join([name, f"{median(times):.3f}", variation(times),
                                            f"{compiled:.0f}", *numbers]) + " |")
    return "\n".join(lines) + "\n"


def native_call_report(report: dict, expected_cases: list[str], repetitions: int) -> str:
    rows = iteration_rows(report, expected_cases, repetitions)
    samples = {}
    heaps = {}
    for name, entries in rows.items():
        match = NATIVE_CASE.fullmatch(name)
        if match is None:
            raise ValueError(f"Unsupported native comparison case: {name}")
        backend, workload, count_text = match.groups()
        count = int(count_text)
        if count <= 0 or any(entry["calls_per_iteration"] != count for entry in entries):
            raise ValueError(f"{name}: invalid call count")
        samples[backend, workload, count] = [
            entry["real_time"] * MICROSECONDS[entry["time_unit"]] * 1000 / count
            for entry in entries]
        if backend not in {"cpp", "cpp_indirect"}:
            fields = ("baseline_heap_bytes", "end_heap_bytes", "baseline_heap_objects",
                      "end_heap_objects")
            values = {field: [entry[field] for entry in entries] for field in fields}
            for entry in entries:
                validate_counters(name, entry, fields)
            heaps[backend, workload, count] = values

    backends = ("cpp", "cpp_indirect", "baseline", "optimized", "aot",
                "baseline_control", "optimized_control", "aot_control")
    keys = sorted({(workload, count) for _, workload, count in samples})
    medians = {key: median(values) for key, values in samples.items()}
    for workload, count in keys:
        missing = [backend for backend in backends if (backend, workload, count) not in samples]
        if missing:
            raise ValueError(f"{workload}/{count}: native comparison requires all eight backends; "
                             f"missing {missing}")
    lines = ["Native call comparison: median wall nanoseconds per call/loop iteration.",
             f"Every selected case passed all {repetitions} repetitions.",
             "Baseline JIT, Optimized JIT and AOT compile the same generated source and use the same full runtime entry. "
             "Both JIT tiers use closed-program mode and Release/O3; each tier has its own script control. "
             "C++ uses the same non-inlined kernels and NativeContext. "
             "The indirect target is hidden from the compiler before timing.",
             "Script totals include loop work, checksum accumulation, native binding adapters and entry/exit "
             "amortized over the batch. Registration, compilation and warm-up are excluded.",
             "Ratios divide complete script batch time by C++ direct batch time. "
             "The string control uses the known kernel result.", "",
             "| Workload | Calls/batch | C++ direct ns | C++ indirect ns | Baseline JIT native ns | Optimized JIT native ns | AOT native ns | "
             "Baseline/C++ | Optimized/C++ | AOT/C++ | Samples direct/indirect/baseline/optimized/AOT/baseline-control/optimized-control/AOT-control | CV direct/indirect/baseline/optimized/AOT |",
             "| --- | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: | --- | --- |"]
    for workload, count in keys:
        values = [samples[backend, workload, count] for backend in backends]
        measured = [medians[backend, workload, count] for backend in backends]
        elapsed = [f"{value:.3f}" for value in measured[:5]]
        ratios = [f"{measured[index] / measured[0]:.3f}" for index in (2, 3, 4)]
        counts = "/".join(str(len(times)) for times in values)
        cvs = "/".join(variation(times) for times in values[:5])
        lines.append("| " + " | ".join([workload, str(count), *elapsed, *ratios, counts, cvs]) + " |")
    lines.extend(["", "Native minus control subtracts independent medians, not paired samples. "
                  "It estimates the additional native path including changed generated code, "
                  "not an isolated ABI cost.", "",
                  "| Workload | Calls/batch | Baseline control ns | Optimized control ns | AOT control ns | Baseline minus control ns | Optimized minus control ns | AOT minus control ns | CV baseline/optimized/AOT controls |",
                  "| --- | ---: | ---: | ---: | ---: | ---: | ---: | ---: | --- |"])
    native_backends = ("baseline", "optimized", "aot")
    for workload, count in keys:
        controls = [samples[backend + "_control", workload, count]
                    for backend in native_backends]
        control_medians = [medians[backend + "_control", workload, count]
                           for backend in native_backends]
        differences = [medians[backend, workload, count] - control
                       for backend, control in zip(native_backends, control_medians)]
        times = control_medians + differences
        lines.append("| " + " | ".join([workload, str(count), *[f"{time:.3f}" for time in times],
                                          "/".join(variation(values) for values in controls)]) + " |")
    lines.extend(["", "Script GC heap snapshots, in bytes/objects. "
                  "These are live snapshots, not cumulative allocation counts, host malloc counts "
                  "or process RSS.", "",
                  "| Workload | Calls/batch | Backend | Baseline heap bytes | End heap bytes | "
                  "Baseline objects | End objects |",
                  "| --- | ---: | --- | ---: | ---: | ---: | ---: |"])
    for (backend, workload, count), fields in sorted(heaps.items(), key=lambda item: (item[0][1:], item[0][0])):
        numbers = [f"{median(values):.0f}" for values in fields.values()]
        lines.append("| " + " | ".join([workload, str(count), backend, *numbers]) + " |")
    return "\n".join(lines) + "\n"
