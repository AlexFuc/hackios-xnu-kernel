#!/usr/bin/env python3
import hashlib,importlib.util,json,sys,tempfile,subprocess,unittest
from pathlib import Path
P=Path(__file__).resolve().parent;spec=importlib.util.spec_from_file_location('summary',P/'parse_probe_summary.py');a=importlib.util.module_from_spec(spec);spec.loader.exec_module(a)
E=a.expected()
def case(name,bad=0,black=0,sentinel=0,stale=0,wrong=0):
    sha=E[name]['sha256'];got=hashlib.sha256((name+'bad').encode()).hexdigest() if bad else sha
    return [f'wdp1 case={name} pixels={E[name]["pixels"]} mismatch={bad} black={black} sentinel={sentinel} stale={stale} wrong={wrong} bbox='+('0,0,8,8' if bad else 'none'),f'wdp1 expected={name} sha256={sha}',f'wdp1 actual={name} sha256={got}']
def success():return ['wdp1 backend=waffle_fd750 uid=501']+[x for k in a.ORDER for x in case(k)]+['wdp1 complete=6']
class Test(unittest.TestCase):
    def test_normal_exact_six(self):self.assertEqual(a.parse_completed_rows(success(),0)['status'],'PASS')
    def test_black_sentinel_old_and_wrong_candidates(self):
        for vals in ((32,32,0,0,0),(32,0,32,0,0),(32,0,0,32,32),(32,0,0,0,32)):
            r=a.parse_completed_rows(['wdp1 backend=waffle_fd750 uid=501']+case('clear')+case('bgra_A')+case('bgra_B',*vals),1);self.assertEqual(r['status'],'FAIL');self.assertEqual(r['cases'][-1]['mismatch'],32);self.assertEqual(len(r['not_observed']),3)
    def test_partial_or_bad_report_no_pass(self):
        rows=success()
        for bad in (rows[:-1],rows[:7]+rows[8:],rows+[rows[1]],rows[:1]+rows[4:]):
            with self.assertRaises(a.Refuse):a.parse_completed_rows(bad,0)
    def test_digest_count_consistency_and_backend(self):
        rows=success();rows[3]=rows[3].replace(E['clear']['sha256'],'a'*64)
        with self.assertRaises(a.Refuse):a.parse_completed_rows(rows,0)
        rows=success();rows[0]='wdp1 backend=native_reference'
        with self.assertRaises(a.Refuse):a.parse_completed_rows(rows,0)
    def test_no_claim_after_timeout_or_unsupported(self):
        r=a.parse_completed_rows(['wdp1 backend=waffle_fd750 uid=501']+case('clear')+['wdp1 stop=completion_timeout'],124);self.assertEqual(r['status'],'FAIL');self.assertEqual(len(r['not_observed']),5)
        self.assertEqual(a.parse_completed_rows(['wdp1 stop=unsupported_backend'],77)['status'],'SKIP')
    def test_cli_only_fixture_and_no_raw_leak(self):
        with tempfile.TemporaryDirectory() as t:
            p=Path(t);v={'mode':'synthetic_fixture','backend':'waffle_fd750','rc':0,'rows':success()+['NONPROBE_RAW_MUST_NOT_LEAK']};(p/'in.json').write_text(json.dumps(v));r=subprocess.run([sys.executable,'-B','-I',str(P/'parse_probe_summary.py'),'--fixture-transcript',str(p/'in.json'),'--output',str(p/'out.json'),'--ack-synthetic-only'],capture_output=True,text=True);self.assertEqual(r.returncode,0);out=(p/'out.json').read_text();self.assertNotIn('NONPROBE_RAW_MUST_NOT_LEAK',out+r.stdout+r.stderr);self.assertIn('synthetic_fixture_not_hardware',out)
if __name__=='__main__':unittest.main(verbosity=2)