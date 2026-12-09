"""Standalone footprint reports require every workload, sample and cleanup invariant."""

import copy
import json
from pathlib import Path
import tempfile
import unittest
from unittest.mock import patch

from tools.production_benchmarks import generate
from tools.production_churn_cases import churn_cases
from tools.production_memory import RSS_LIMIT, discover_workloads, run, summarize
from tools.production_report import benchmark_source_files
from tools.bench import parse_arguments


TEST_WORKLOADS = {
    'ring_64': 'longrun/ring/64',
    'ring_1024': 'longrun/ring/1024',
    'collections': 'longrun/collections',
    'suspended_tasks': 'longrun/suspended_tasks',
    'json_decode': 'longrun/json_decode',
}


def samples():
    row = dict(calls=100, baseline_bytes=128, steady_live_bytes=128, retained_bytes=32,
               expected_retained_bytes=32, peak_live_bytes=256, committed_bytes=384,
               allocation_bytes=6400, allocation_count=100, peak_resident_bytes=RSS_LIMIT)
    return {name: [dict(row), dict(row, peak_resident_bytes=RSS_LIMIT - 4096)]
            for name in TEST_WORKLOADS.values()}


class ProductionMemoryTest(unittest.TestCase):
    @patch('tools.bench.sys.platform', 'win32')
    def test_generational_mode_uses_same_standalone_workloads(self):
        parsed = parse_arguments(['--memory-report', '--gc-strategy=generational'])
        self.assertEqual(parsed.gc_strategy, 'generational')
        self.assertEqual(parsed.longrun_samples, 100000)
        with self.assertRaises(SystemExit):
            parse_arguments(['--gc-strategy=generational'])

    def test_selected_image_preserves_the_original_workload_and_cleanup(self):
        target = next(row for row in churn_cases() if row['name'] == 'longrun/ring/1024')

        def compile_image(compiler, source, exports, output):
            self.assertEqual(exports, ['cleanupRing', 'prepare0', 'entry0'])
            self.assertIn(target['body'], source.read_text(encoding='utf-8'))
            return dict(image='memory_image', exports=[dict(name=name, function=index)
                        for index, name in enumerate(exports)])

        with tempfile.TemporaryDirectory() as temporary, \
                patch('tools.production_benchmarks.compile_workloads', side_effect=compile_image):
            output = Path(temporary)
            generate(Path('compiler'), output, ['longrun/ring/1024'])
            recorded = json.loads((output / 'cases.json').read_text(encoding='utf-8'))
            self.assertEqual(len(recorded), 1)
            self.assertTrue(all(recorded[0][key] == value for key, value in target.items()))
            with self.assertRaisesRegex(ValueError, 'registered workload'):
                generate(Path('compiler'), output, ['unknown'])

    def test_requires_maximum_sample_to_meet_the_limit(self):
        observed = samples()
        summary = summarize(observed, 100, 2, set(TEST_WORKLOADS.values()))
        self.assertTrue(summary['all_expected_cases_passed'])
        observed['longrun/ring/1024'][0]['peak_resident_bytes'] += 1
        summary = summarize(observed, 100, 2, set(TEST_WORKLOADS.values()))
        self.assertFalse(summary['all_expected_cases_passed'])
        self.assertEqual(summary['cases']['longrun/ring/1024']['maximum_peak_resident_bytes'],
                         RSS_LIMIT + 1)

    def test_over_limit_run_keeps_failure_evidence_and_never_promotes(self):
        contracts = {record['name']: record for record in churn_cases()}
        with tempfile.TemporaryDirectory() as temporary:
            output = Path(temporary)
            report = output / 'memory.json'
            for stem, name in TEST_WORKLOADS.items():
                generated = output / 'gen/benchmarks/memory' / stem
                generated.mkdir(parents=True)
                (generated / 'build_metrics.json').write_text('{}', encoding='utf-8')
                (generated / 'cases.json').write_text(json.dumps([contracts[name]]), encoding='utf-8')
            with patch('tools.bench.sys.platform', 'win32'):
                parsed = parse_arguments(['--memory-report', '--retain', '--longrun-samples=100',
                                          '--report', str(report), '--', '--benchmark_repetitions=1'])
            environment = dict(toolchain={}, build={}, source={})
            row = {key: value for key, value in samples()['longrun/ring/64'][0].items()
                   if key != 'peak_resident_bytes'}
            with patch('tools.production_memory.subprocess.Popen') as launch, \
                    patch('tools.production_memory.completed_peak', return_value=RSS_LIMIT + 1), \
                    patch('tools.production_memory.measurement_environment', return_value=environment), \
                    patch('tools.production_report.promote') as promote, \
                    patch('builtins.print'):
                process = launch.return_value.__enter__.return_value
                process.returncode = 0
                process.communicate.return_value = (json.dumps(row), '')
                with self.assertRaisesRegex(ValueError, f'{RSS_LIMIT / 2**20:.0f} MiB'):
                    run(output, parsed)
                promote.assert_not_called()
            summary = json.loads(report.read_text(encoding='utf-8'))
            self.assertFalse(summary['all_expected_cases_passed'])
            self.assertIn('fail', report.with_suffix('.md').read_text(encoding='utf-8'))
            self.assertEqual(len(list((output / 'memory-samples').glob('*.json'))),
                             len(TEST_WORKLOADS))

    def test_rejects_missing_calls_incomplete_runs_and_invalid_counters(self):
        observed = samples()
        with self.assertRaisesRegex(ValueError, 'positive counts'):
            summarize(observed, 0, 2, set(TEST_WORKLOADS.values()))
        for field, value in (('calls', 99), ('peak_resident_bytes', 0),
                             ('allocation_count', -1)):
            with self.subTest(field=field):
                invalid = copy.deepcopy(observed)
                invalid['longrun/ring/64'][0][field] = value
                with self.assertRaises(ValueError):
                    summarize(invalid, 100, 2, set(TEST_WORKLOADS.values()))
        observed['longrun/ring/64'].pop()
        with self.assertRaisesRegex(ValueError, 'incomplete repetitions'):
            summarize(observed, 100, 2, set(TEST_WORKLOADS.values()))
        del observed['longrun/ring/64']
        with self.assertRaisesRegex(ValueError, 'every registered workload'):
            summarize(observed, 100, 2, set(TEST_WORKLOADS.values()))

    def test_discovers_workloads_from_generated_manifests(self):
        contracts = {record['name']: record for record in churn_cases()}
        with tempfile.TemporaryDirectory() as temporary:
            output = Path(temporary)
            for stem, name in TEST_WORKLOADS.items():
                generated = output / 'gen/benchmarks/memory' / stem
                generated.mkdir(parents=True)
                (generated / 'cases.json').write_text(json.dumps([contracts[name]]),
                                                     encoding='utf-8')
            discovered = discover_workloads(output)
            self.assertEqual({stem: workload['name'] for stem, workload in discovered.items()},
                             TEST_WORKLOADS)

    def test_source_fingerprint_includes_all_production_declarations(self):
        names = {path.relative_to(Path.cwd()).as_posix() for path in benchmark_source_files()}
        expected = {path.as_posix() for path in Path('tools').glob('production*_cases.py')}
        self.assertTrue(expected)
        self.assertTrue(expected <= names)


if __name__ == '__main__':
    unittest.main()
