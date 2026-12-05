"""Reactive suite coverage, measured controls and complete sample acceptance."""

import copy
import json
from pathlib import Path
import subprocess
import tempfile
import unittest
from unittest.mock import patch

from tools.production_catalog import (aggregate_existing_group, collect_existing,
                                      existing_catalog, render_existing)


def reactive_fixture():
    names = ['reactivity/jit/signal_batch/real_time',
             'reactivity/list/push_unobserved/5000/real_time']

    def registered(_executable, pattern):
        return names if pattern == '^reactivity/' else [
            'control/cpp/example/real_time', 'control/aot/example/real_time']

    with patch('tools.production_catalog.list_cases', side_effect=registered):
        group = existing_catalog(Path('output'))['reactivity']
    rows = []
    for name in names:
        for index in range(2):
            rows.append(dict(name=name, real_time=100 + 20 * index, time_unit='ns',
                             repetitions=2, repetition_index=index,
                             allocations_per_batch=2 + 2 * index, retained_delta_bytes=-8))
    return names, group, dict(benchmarks=rows)


class ExistingReactiveCatalogTest(unittest.TestCase):
    def test_reactive_jit_and_runtime_cases_are_included_without_fabricated_pairs(self):
        names, group, _ = reactive_fixture()
        self.assertEqual(group['cases'], names)
        self.assertEqual(group['unpaired_controls'], names)
        self.assertEqual(group['pairs'], {})
        self.assertEqual(group['timing_unit'], 'ns per benchmark iteration')
        self.assertIn('no independent C++ reference', group['scope'])

    def test_unpaired_measurements_and_signed_lifecycle_counters_reach_the_report(self):
        names, group, document = reactive_fixture()
        result = aggregate_existing_group(document, 'reactivity', group, 2)
        self.assertEqual(set(result['cases']), set(names))
        self.assertEqual(result['group']['pairs'], [])
        for name in names:
            record = result['cases'][name]
            self.assertEqual(record['median_ns'], 110)
            self.assertEqual(record['counters']['allocations_per_batch'], 3)
            self.assertEqual(record['counters']['retained_delta_bytes'], -8)
            self.assertNotIn('ratios_to_cpp', record)
        report = render_existing(dict(groups={'reactivity': result['group']}), result['cases'])
        for name in names:
            self.assertIn(name, report)
        self.assertIn('110.00', report)

    def test_incomplete_samples_and_nonfinite_counters_are_rejected(self):
        _, group, document = reactive_fixture()
        incomplete = copy.deepcopy(document)
        incomplete['benchmarks'].pop()
        with self.assertRaisesRegex(ValueError, 'incomplete or duplicate repetitions'):
            aggregate_existing_group(incomplete, 'reactivity', group, 2)
        document['benchmarks'][0]['allocations_per_batch'] = float('nan')
        with self.assertRaisesRegex(ValueError, 'invalid allocations_per_batch'):
            aggregate_existing_group(document, 'reactivity', group, 2)

    def test_integrated_collection_keeps_raw_samples_commands_and_reactive_controls(self):
        names, group, document = reactive_fixture()

        def measured(command, **_options):
            target = next(value.removeprefix('--benchmark_out=') for value in command
                          if value.startswith('--benchmark_out='))
            Path(target).write_text(json.dumps(document), encoding='utf-8')
            return subprocess.CompletedProcess(command, 0, stdout='', stderr='')

        with tempfile.TemporaryDirectory() as temporary:
            with patch('tools.production_catalog.existing_catalog', return_value={'reactivity': group}), \
                 patch('tools.production_catalog.subprocess.run', side_effect=measured):
                summary = collect_existing(Path('output'), Path(temporary), 2, '0.1s')
            record = summary['groups']['reactivity']
            self.assertTrue(record['all_expected_cases_passed'])
            self.assertEqual(record['unpaired_controls'], names)
            self.assertNotIn('unpaired_measurements', record)
            self.assertIn('--benchmark_filter=^reactivity/', record['command'])
            self.assertTrue(Path(record['raw_samples']).is_file())


if __name__ == '__main__':
    unittest.main()
