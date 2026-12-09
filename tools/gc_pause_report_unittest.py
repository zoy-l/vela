"""The GC gate uses maximum wall time and never discards a failing repetition."""

import unittest

from tools.gc_pause_report import COUNTERS, LIMIT_NS, PHASES, gc_pause_report


def sample(maximum, repetition=0, repetitions=1):
    row = dict.fromkeys(COUNTERS, 0)
    row.update(name='gc/root_buffer/0/1048576/0', real_time=1000000, time_unit='ns',
               repetition_index=repetition, repetitions=repetitions,
               hard_limit_ns=LIMIT_NS, roots_samples=1024, roots_maximum_ns=maximum,
               hard_limit_violations=int(maximum >= LIMIT_NS),
               hard_limit_passed=int(maximum < LIMIT_NS))
    return row


class GcPauseReportTest(unittest.TestCase):
    def test_accepts_below_limit(self):
        row = sample(LIMIT_NS - 1)
        self.assertIn('PASS', gc_pause_report({'benchmarks': [row]}, [row['name']], 1))

    def test_exact_limit_fails(self):
        row = sample(LIMIT_NS)
        with self.assertRaisesRegex(ValueError, 'Wall-clock pause limit failed'):
            gc_pause_report({'benchmarks': [row]}, [row['name']], 1)

    def test_missing_pause_counters_name_the_case_and_field(self):
        row = sample(1000)
        del row['mark_samples']
        with self.assertRaisesRegex(ValueError, 'gc/root_buffer/.*missing GC pause counters: mark_samples'):
            gc_pause_report({'benchmarks': [row]}, [row['name']], 1)

    def test_one_outlier_fails_even_with_low_median(self):
        rows = [sample(1000, 0, 3), sample(1000, 1, 3), sample(LIMIT_NS + 1, 2, 3)]
        with self.assertRaisesRegex(ValueError, 'Wall-clock pause limit failed'):
            gc_pause_report({'benchmarks': rows}, [rows[0]['name']], 3)

    def test_priority_waits_and_demotion_do_not_discount_raw_overruns(self):
        row = sample(LIMIT_NS + 1)
        row.update(scheduling_wait_ns=10000000, priority_waits=5,
                   priority_changed_calls=1, cycle_wall_ns=20000000)
        with self.assertRaisesRegex(ValueError, 'Every raw overrun counts as a failure'):
            gc_pause_report({'benchmarks': [row]}, [row['name']], 1)
        row.update(roots_maximum_ns=LIMIT_NS - 1, hard_limit_violations=0, hard_limit_passed=1)
        self.assertIn('PASS', gc_pause_report({'benchmarks': [row]}, [row['name']], 1))

    def test_rejects_unreported_violations_and_missing_samples(self):
        row = sample(LIMIT_NS + 1)
        row.update(hard_limit_passed=1, hard_limit_violations=0)
        with self.assertRaisesRegex(ValueError, 'inconsistent'):
            gc_pause_report({'benchmarks': [row]}, [row['name']], 1)
        row = sample(1000)
        row['roots_samples'] = 0
        with self.assertRaisesRegex(ValueError, 'inconsistent'):
            gc_pause_report({'benchmarks': [row]}, [row['name']], 1)

    def test_covers_each_phase_and_requires_exact_limit(self):
        for phase in PHASES:
            row = sample(1000)
            row[f'{phase}_maximum_ns'] = LIMIT_NS + 1
            row.update(hard_limit_passed=0, hard_limit_violations=1)
            with self.subTest(phase=phase), self.assertRaisesRegex(ValueError, 'FAIL'):
                gc_pause_report({'benchmarks': [row]}, [row['name']], 1)
        row = sample(1000)
        row['hard_limit_ns'] = LIMIT_NS + 1
        with self.assertRaisesRegex(ValueError, 'incorrect pause limit'):
            gc_pause_report({'benchmarks': [row]}, [row['name']], 1)


if __name__ == '__main__':
    unittest.main()
