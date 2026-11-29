"""Required production contracts, complete registries and soak-window acceptance."""

import json
from pathlib import Path
import tempfile
import unittest

from tools.production_array_cases import array_cases
from tools.production_async_cases import async_cases
from tools.production_cases import container_cases
from tools.production_churn_cases import churn_cases
from tools.production_collection_cases import collection_cases
from tools.production_json_cases import json_cases
from tools.production_json_more_cases import json_more_cases
from tools.production_string_cases import string_cases
from tools.production_catalog import production_coverage
from tools.production_soak import validate_timeline


def records():
    return (container_cases() + collection_cases() + array_cases() + string_cases() +
            json_cases() + json_more_cases() + async_cases() + churn_cases())


def registry(cases):
    return [f"production/{backend}/{case['name']}/real_time" for case in cases for backend in ('cpp', 'aot')]


class ProductionCoverageTest(unittest.TestCase):
    def test_all_declared_contract_groups_have_paired_registrations(self):
        cases = records()
        groups = production_coverage(cases, registry(cases))
        self.assertEqual(len(groups), 8)
        self.assertTrue(all(group['paired_workloads'] > 0 for group in groups))
        self.assertEqual(len(cases), len({case['name'] for case in cases}))

    def test_missing_set_delete_contract_and_missing_backend_are_rejected(self):
        cases = [case for case in records() if not case['name'].startswith('containers/set_ops/delete/')]
        with self.assertRaisesRegex(ValueError, 'Set: uncovered'):
            production_coverage(cases, registry(cases))
        cases = records()
        with self.assertRaisesRegex(ValueError, 'registry differs'):
            production_coverage(cases, registry(cases)[1:])

    def test_readonly_collection_inputs_use_prepared_state(self):
        cases = collection_cases()
        readonly = [case for case in cases if case.get('operation') in ('HasHit', 'HasMiss', 'Get')]
        self.assertTrue(readonly)
        for case in readonly:
            self.assertIn('collectionPrepared', case['setup'])
            self.assertNotIn('const values =', case['body'])

    def test_default_sort_is_lexical_and_comparator_sort_is_numeric(self):
        cases = {case['name']: case for case in array_cases()}
        prefix = 'containers/array_ops/sort/'
        self.assertNotEqual(cases[prefix + 'default/64']['expected'], cases[prefix + 'comparator/64']['expected'])
        self.assertIn('sort();', cases[prefix + 'default/64']['body'])
        self.assertIn('left - right', cases[prefix + 'comparator/64']['body'])

    def test_churn_cleanup_only_touches_owned_state(self):
        cases = {case['name']: case for case in churn_cases()}
        self.assertEqual(cases['longrun/ring/64']['cleanup'], 'cleanupRing')
        self.assertEqual(cases['longrun/collections']['cleanup'], 'cleanupCollections')
        self.assertEqual(cases['longrun/suspended_tasks']['cleanup'], 'cleanupTasks')
        self.assertTrue(cases['longrun/suspended_tasks']['asynchronous'])

    def test_soak_preserves_every_latency_window_and_rejects_gaps(self):
        rows = [dict(kind='resident', elapsed_seconds=0, calls=0, resident_bytes=100, peak_resident_bytes=100),
                dict(kind='window', samples=2, call_end=2, p95_ns=10, p99_ns=10, maximum_ns=10),
                dict(kind='window', samples=1, call_end=3, p95_ns=20, p99_ns=20, maximum_ns=20),
                dict(kind='resident', elapsed_seconds=60, calls=3, resident_bytes=100, peak_resident_bytes=120)]
        with tempfile.TemporaryDirectory() as temporary:
            path = Path(temporary) / 'timeline.jsonl'
            path.write_text('\n'.join(json.dumps(row) for row in rows), encoding='utf-8')
            result = validate_timeline(path, 3)
            self.assertEqual(result['latency_windows'], 2)
            self.assertEqual(result['worst_window_p99_ns'], 20)
            rows[2]['call_end'] = 4
            path.write_text('\n'.join(json.dumps(row) for row in rows), encoding='utf-8')
            with self.assertRaisesRegex(ValueError, 'Noncontiguous'):
                validate_timeline(path, 3)


if __name__ == '__main__':
    unittest.main()
