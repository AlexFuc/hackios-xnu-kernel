"""Exercise Wave32 frame statistics through its real CLI without handset access."""
import json
from pathlib import Path
import subprocess
import sys
import tempfile
import unittest

SCRIPT = Path(__file__).with_name('frame_stats.py')
sys.path.insert(0, str(SCRIPT.parent))
from frame_stats import summarize, timing


def window(n, ms, waited=0, abandoned=0, late=0):
    return (f'MiniIOMobileFramebuffer: {n} frames in {ms} ms ({n*1000//max(ms,1)} a second), '
            f'100 us each in the driver, after 200 us waiting for the GPU and, 0 of them, '
            f'0 us for the next refresh; {waited} swaps waited for the frame before, '
            f'{abandoned} gave up; {late} swaps came a refresh late themselves')


def trace(i, end, legacy=False):
    s = f'tl: s {i} at {end-300}' if legacy else f'tl: s {i} 44 99177 TestProc at {end-300}'
    return [s, f'tl: v {i} ready {end-200} shown {end-100} done {end}']


class Tests(unittest.TestCase):
    def cli(self, lines, *args):
        with tempfile.TemporaryDirectory() as temp:
            log = Path(temp) / 'test.log'
            log.write_text('\n'.join(lines) + '\n', encoding='utf-8')
            r = subprocess.run([sys.executable, str(SCRIPT), str(log), *args],
                               capture_output=True, text=True)
            self.assertEqual(r.returncode, 0, r.stderr)
            return json.loads(r.stdout)

    def test_default_headline_does_not_hide_slow_windows(self):
        d = self.cli([window(120,1000,1,0,2), window(10,1000,40,5,9)],
                     '--active-windows','1:2')['display']
        self.assertEqual(d['fps'],65)
        self.assertEqual(d['frames'],130)
        self.assertEqual(d['waited'],41)
        self.assertEqual(d['abandoned'],5)
        self.assertEqual(d['late_arrivals'],11)
        self.assertEqual(d['threshold_filtered']['fps'],120)
        self.assertEqual(d['threshold_filtered']['excluded_windows'],1)
        self.assertEqual(d['threshold_filtered']['abandoned'],0)

    def test_empty_and_zero_window(self):
        d = summarize(['other data'])
        self.assertIsNone(d['display']['fps'])
        self.assertIsNone(d['display']['late_arrivals'])
        self.assertIsNone(d['timestamped_trace']['completion_gaps']['p99_ms'])
        zero = summarize([window(0,1000,3,4,7),window(1,0)])['display']
        self.assertEqual(zero['fps'],0)
        self.assertEqual(zero['invalid_windows'],1)
        self.assertEqual(zero['abandoned'],4)
        self.assertIsNone(zero['driver_us'])

    def test_real_frame_gaps_and_pair_both_formats(self):
        ends = [1000000,1008330,1016661,1033331,1050002,1550002]
        lines = [l for i,end in enumerate(ends,1) for l in trace(i,end,i%2==0)]
        # Exact duplicate is not a separate real frame.
        lines.extend(trace(6,ends[-1],True))
        r = self.cli(lines,'--active-us','1000000:1600000','--active-us','1008330:1050002')
        d=r['timestamped_trace']
        self.assertEqual(d['completion_events'],6)
        self.assertEqual(d['deduplicated_completions'],1)
        g=d['completion_gaps']
        self.assertEqual(g['count'],5)
        self.assertEqual(g['p50_ms'],16.67)
        self.assertEqual(g['p95_ms'],500)
        self.assertEqual(g['p99_ms'],500)
        self.assertEqual(g['over_8_33ms']['count'],4)
        self.assertEqual(g['over_16_67ms']['count'],2)
        self.assertEqual(d['swap_to_driver_completion']['count'],6)
        self.assertEqual(d['swap_to_driver_completion']['p50_ms'],.3)
        # Full operator duration includes slow gap and edge idle.
        a,b=r['active_intervals']
        self.assertEqual(a['observed_completion_rate_fps'],10)
        self.assertEqual(a['coverage'],'unbracketed_edges')
        self.assertEqual(b['coverage'],'boundary_bracketed_observed_only')
        self.assertEqual(b['observed_completions'],3)
        self.assertIsNone(a['abandoned'])
        self.assertIsNone(r['milestones']['input_to_present_ms'])

    def test_no_trace_no_fabricated_interval_fps(self):
        r=summarize([window(240,2000)], active_intervals=[(1,100)])
        a=r['active_intervals'][0]
        self.assertEqual(a['coverage'],'no_timestamped_trace')
        self.assertIsNone(a['observed_completion_rate_fps'])
        self.assertIsNone(a['completion_gaps']['p50_ms'])

    def test_censor_edges_and_empty_bracketed_interval(self):
        r=summarize(trace(1,1_000_000)+trace(2,2_000_000),
                    active_intervals=[(1_100_000,1_900_000),(2_100_000,2_900_000)])
        self.assertEqual(r['active_intervals'][0]['observed_completion_rate_fps'],0)
        self.assertIsNone(r['active_intervals'][1]['observed_completion_rate_fps'])
        self.assertIsNone(r['active_intervals'][0]['completion_gaps']['p95_ms'])

    def test_ambiguous_id_unpaired_and_known_loss_no_bridge(self):
        rows=trace(9,500000)+trace(9,600000)+['the log between the first 256 KB and the last 1 MB was dropped']
        rows+=trace(10,900000)+trace(11,908000)
        rows+=['tl: s 12 at 909000','tl: v 12 ready 908000 shown 910000 done 911000']
        r=summarize(rows)
        g=r['timestamped_trace']
        self.assertEqual(g['completion_gaps']['count'],3)
        self.assertEqual(g['completion_gaps']['max_ms'],100)
        self.assertEqual(g['swap_to_driver_completion']['count'],2)
        self.assertEqual(g['swap_to_driver_completion']['unpaired_completions'],3)
        self.assertEqual(g['missing_log_markers'],1)
        self.assertEqual(g['invalid_completion_records'],0)

    def test_garbled_trace_reset_unknown_and_no_causal_claim(self):
        g=summarize(trace(1,1000000)+trace(2,900000)+
                    ['tl: v invalid','milestone: first_frame at 1.123 s (swap 1)',
                     'milestone: first_touch_response at 3.500 s (touch at 3.000 s, latency 500 ms, frame 8)'],
                    active_intervals=[(800000,1200000)])
        self.assertEqual(g['timestamped_trace']['clock_regressions'],1)
        self.assertIsNone(g['timestamped_trace']['completion_gaps']['p50_ms'])
        self.assertEqual(g['active_intervals'][0]['coverage'],'ambiguous_clock')
        self.assertIsNone(g['active_intervals'][0]['observed_completions'])
        self.assertIsNone(g['milestones']['first_frame_driver_monotonic_ms'])
        self.assertIsNone(g['milestones']['input_to_present_ms'])
        m=summarize(['milestone: first_frame at 1.123 s (swap 1234)',
                     'milestone: first_touch_response at 3.500 s (touch at 3.000 s, latency 500 ms, frame 8)'])['milestones']
        self.assertEqual(m['first_frame_driver_monotonic_ms'],1123)
        self.assertEqual(m['first_touch_counter_observation_ms'],500)
        self.assertIsNone(m['input_to_present_ms'])

    def test_private_trace_not_echoed_and_ordinal_window_selection(self):
        r=self.cli([window(120,1000),window(10,1000,2,1,6),
                    'tl: s 1 44 18273 PRIVATE-NAME at 90000',
                    'tl: p 1 0 12345 54321 at 80000',
                    'tl: v 1 ready 91000 shown 92000 done 93000',
                    'unrelated secret example@example.invalid'],'--active-windows','2:2')
        self.assertEqual(r['active_report_windows'][0]['fps'],10)
        self.assertEqual(r['active_report_windows'][0]['abandoned'],1)
        serialized=json.dumps(r)
        self.assertNotIn('PRIVATE-NAME',serialized)
        self.assertNotIn('example@example.invalid',serialized)
        self.assertNotIn('54321',serialized)

    def test_bad_selection_rejected(self):
        with self.assertRaises(ValueError): summarize([window(30,1000)],active_windows=[(1,2)])
        with self.assertRaises(ValueError): summarize([],minimum_fps=float('nan'))
        with self.assertRaises(ValueError): summarize([],active_intervals=[(20,10)])
        self.assertEqual(timing([8330,8331,16670,16671])['over_16_67ms']['count'],1)

if __name__ == '__main__':
    unittest.main(verbosity=2)
