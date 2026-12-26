"""Exercise the real host report CLI with valid and malformed local fixtures."""
import json
from pathlib import Path
import subprocess
import sys
import tempfile
import unittest

SCRIPT = Path(__file__).resolve().parents[1] / "netdiag_report.py"
BASE = {
    "schema": 1, "mode": "network", "clock": "ok", "clock_delta_s": 0,
    "path": "ok", "dns": "ok", "dns_code": 0, "ipv4": True, "ipv6": False,
    "https": "ok", "http_status": 200, "https_url_error": 0,
    "https_other_error": False, "exit": 0,
}


def fixture(**changes):
    return json.dumps(BASE | changes, separators=(",", ":")).encode("ascii") + b"\n"


def fixture_v2(**changes):
    metrics = {"schema": 2, "metrics": "single", "fetch": "network",
               "protocol": "h2", "tls": "completed", "proxy": "no"}
    return fixture(**(metrics | changes))

def fixture_v3(**changes):
    return fixture_v2(**({"schema": 3, "path_if": "cellular", "path_ip": "dual",
                         "cellular": "yes"} | changes))



class ReportCLI(unittest.TestCase):
    def run_cli(self, data, expected):
        p = subprocess.run([sys.executable, str(SCRIPT)], input=data, capture_output=True)
        self.assertEqual(p.returncode, expected, p.stderr.decode("ascii", "replace"))
        if expected == 2:
            self.assertEqual(p.stdout, b"")
            self.assertIn(p.stderr, (b"Invalid or unreadable diagnostic report.\n", b"Invalid or unreadable diagnostic report.\r\n"))
            return
        self.assertEqual(p.stderr, b"")
        self.assertEqual(json.loads(p.stdout), json.loads(data))

    def test_valid_outcomes(self):
        cases = {
            "ok": (fixture(), 0),
            "clock_only": (fixture(mode="clock_only", path="not_run", dns="not_run",
                                   ipv4=False, https="not_run", http_status=0), 0),
            "clock_skew": (fixture(clock="skew", clock_delta_s=121, exit=1), 1),
            "dns_timeout_https_success": (fixture(dns="timeout", ipv4=False, exit=1), 1),
            "path_requires_connection": (fixture(path="requires_connection", exit=1), 1),
            "dns_error": (fixture(dns="error", dns_code=-2, ipv4=False, exit=1), 1),
            "https_404_not_pass": (fixture(https="http_response", http_status=404, exit=1), 1),
            "https_tls_error": (fixture(https="error", http_status=0,
                                        https_url_error=-1200, exit=1), 1),
            "https_timeout": (fixture(https="timeout", http_status=0, exit=1), 1),
            "https_unknown_error": (fixture(https="error", http_status=0, exit=1), 1),
            "windows_line_ending": (fixture().replace(b"\n", b"\r\n"), 0),
        }
        for name, (data, expected) in cases.items():
            with self.subTest(name=name):
                self.run_cli(data, expected)

    def test_schema2_partial_error_and_metrics(self):
        cases = {
            "live": (fixture_v2(), 0),
            "partial_response_401": (fixture_v2(https="error", http_status=401,
                                                  https_url_error=-1005, exit=1), 1),
            "partial_response_200": (fixture_v2(https="error", http_status=200,
                                                  https_url_error=-1005, exit=1), 1),
            "cache_is_not_network": (fixture_v2(fetch="local_cache", protocol="unknown",
                         tls="unknown", proxy="unknown", exit=1), 1),
            "missing_metrics": (fixture_v2(metrics="unavailable", fetch="unknown",
                         protocol="unknown", tls="unknown", proxy="unknown"), 0),
            "multiple_transactions": (fixture_v2(metrics="multiple", fetch="unknown",
                         protocol="unknown", tls="unknown", proxy="unknown"), 0),
            "reused": (fixture_v2(protocol="http1", tls="reused", proxy="yes"), 0),
            "quic": (fixture_v2(protocol="h3", tls="completed"), 0),
            "not_run": (fixture_v2(mode="clock_only", path="not_run", dns="not_run",
                       ipv4=False, https="not_run", http_status=0, metrics="not_run",
                       fetch="unknown", protocol="unknown", tls="unknown", proxy="unknown"), 0),
        }
        for name, (data, expected) in cases.items():
            with self.subTest(name=name):
                self.run_cli(data, expected)

    def test_schema2_reject_inconsistent_metrics(self):
        cases = {
            "false_error_pass": fixture_v2(https="error", http_status=200,
                                          https_url_error=-1005, exit=0),
            "false_cache_pass": fixture_v2(fetch="local_cache", protocol="unknown",
                                          tls="unknown", proxy="unknown"),
            "cache_with_claimed_handshake": fixture_v2(fetch="local_cache", exit=1),
            "unknown_metrics_with_protocol": fixture_v2(metrics="unavailable"),
            "multi_metrics_attribution": fixture_v2(metrics="multiple"),
            "network_metrics_not_run": fixture_v2(metrics="not_run", fetch="unknown",
                                  protocol="unknown", tls="unknown", proxy="unknown"),
            "raw_protocol": fixture_v2(protocol="SYNTHETIC_PRIVATE_MUST_NOT_ECHO"),
            "invalid_partial_status": fixture_v2(https="error", http_status=699, exit=1),
        }
        for name, data in cases.items():
            with self.subTest(name=name):
                self.run_cli(data, 2)

    def test_schema3_route_and_actual_connection(self):
        valid = (
            fixture_v3(),
            fixture_v3(path_if="cellular_wifi", path_ip="v6", cellular="no"),
            fixture_v3(protocol="unknown", cellular="unknown"),
            fixture_v3(metrics="multiple", fetch="unknown", protocol="unknown",
                       tls="unknown", proxy="unknown", cellular="unknown"),
            fixture_v3(metrics="unavailable", fetch="unknown", protocol="unknown",
                       tls="unknown", proxy="unknown", cellular="unknown"),
        )
        for data in valid:
            self.run_cli(data, 0)
        for data in (
            fixture_v3(path_if="unknown"),
            fixture_v3(path_ip="raw-private-data"),
            fixture_v3(metrics="multiple", cellular="yes"),
            fixture_v3(protocol="unknown", cellular="no"),
            fixture_v3(metrics="unavailable", fetch="unknown", protocol="unknown",
                       tls="unknown", proxy="unknown", cellular="yes"),
            fixture_v3(path="timeout", path_if="cellular", exit=1),
        ):
            self.run_cli(data, 2)
        self.run_cli(fixture_v3(path="timeout", path_if="unknown", path_ip="unknown", exit=1), 1)

    def test_invalid_report_never_passes_or_echoes(self):
        cases = {
            "falsely_passed_dns_timeout": fixture(dns="timeout", ipv4=False, exit=0),
            "falsely_passed_https_404": fixture(https="http_response", http_status=404, exit=0),
            "wrong_https_ok_status": fixture(http_status=503),
            "wrong_https_timeout_status": fixture(https="timeout", exit=1),
            "wrong_dns_family": fixture(ipv4=False, ipv6=False),
            "wrong_clock": fixture(clock="ok", clock_delta_s=121),
            "wrong_clock_error": fixture(clock="error", clock_delta_s=5, exit=1),
            "unrequested_stage": fixture(mode="clock_only"),
            "wrong_schema": fixture(schema=2),
            "wrong_bool_type": fixture(ipv4=1),
            "wrong_exit_type": fixture(exit=False),
            "wrong_status_type": fixture(clock=[]),
            "wrong_number_type": fixture(dns_code="0"),
            "wrong_mode": fixture(mode="unknown"),
            "report_extra_key": fixture(unexpected_value="SYNTHETIC_PRIVATE_MUST_NOT_ECHO"),
            "report_duplicate_key": fixture().replace(b'"exit":0', b'"exit":0,"exit":1'),
            "report_missing_key": fixture().replace(b',"exit":0', b''),
            "report_truncated": fixture()[:-10],
            "report_overlong": b"x" * 1024,
            "report_multiple_lines": fixture() + fixture(),
            "report_injected_log": b"SYNTHETIC_PRIVATE_MUST_NOT_ECHO\n" + fixture(),
            "report_nonascii": bytes([0xFF]) + fixture(),
            "report_nonfinite": fixture().replace(b'"clock_delta_s":0', b'"clock_delta_s":NaN'),
        }
        for name, data in cases.items():
            with self.subTest(name=name):
                self.run_cli(data, 2)

    def test_native_format_to_host_cli(self):
        # Compile the release formatter, not a hand-written approximation of its schema.
        src = Path(__file__).resolve().parents[1] / "userland/src"
        fixture_c = r"""
#include <assert.h>
#include "waffle_netdiag.h"
static void emit(const nd_result *r, bool network) {
    char buffer[512];
    int n = nd_format(r, network, buffer, sizeof buffer);
    assert(n > 0 && (size_t)n < sizeof buffer);
    puts(buffer);
}
int main(void) {
    nd_result r = {0};
    nd_set_clock(&r, 1798282400, 1798282400);
    emit(&r, false);
    nd_set_path(&r, ND_OK, true, false, true, true);
    r.metrics = nd_metrics_classify(1, ND_FETCH_NETWORK, ND_PROTO_H2, false, true, true, false, false);
    nd_set_dns(&r, 0, false, true);
    nd_set_https(&r, 200, false, false, 0);
    emit(&r, true);
    nd_set_path(&r, ND_UNSATISFIED, false, false, false, false);
    nd_set_dns(&r, -2, false, false);
    nd_set_https(&r, 0, true, true, -1200);
    r.metrics = nd_metrics_classify(1, ND_FETCH_NETWORK, ND_PROTO_H2, false, true, false, false, false);
    emit(&r, true);
    r = (nd_result){0};
    nd_set_clock(&r, 1798282279, 1798282400);
    r.path_status = r.dns_status = r.https_status = ND_TIMEOUT;
    r.metrics.status = ND_METRIC_UNAVAILABLE;
    emit(&r, true);
    nd_set_https(&r, 0, true, false, 17);
    emit(&r, true);
    return 0;
}
"""
        with tempfile.TemporaryDirectory() as tmp:
            exe = Path(tmp) / "report-native.exe"
            subprocess.run(
                ["cc", "-std=c11", "-Wall", "-Wextra", "-Werror", "-I", str(src),
                 "-x", "c", "-", "-o", str(exe)], input=fixture_c, text=True, check=True,
            )
            rows = subprocess.check_output([str(exe)]).splitlines(keepends=True)
        self.assertEqual(len(rows), 5)
        for row, code in zip(rows, (0, 0, 1, 1, 1)):
            self.run_cli(row, code)

    def test_file_entry(self):
        with tempfile.TemporaryDirectory() as tmp:
            report = Path(tmp) / "diag.json"
            report.write_bytes(fixture())
            result = subprocess.run([sys.executable, str(SCRIPT), str(report)], capture_output=True)
            self.assertEqual(result.returncode, 0)
            self.assertEqual(json.loads(result.stdout), BASE)
            missing = subprocess.run([sys.executable, str(SCRIPT), str(report) + ".missing"],
                                     capture_output=True)
            self.assertEqual(missing.returncode, 2)
            self.assertEqual(missing.stdout, b"")


if __name__ == "__main__":
    unittest.main()
