"""Offline test of neutral diagnostic result semantics and privacy contract."""
import json
from pathlib import Path
import subprocess
import tempfile
import unittest

SRC = Path(__file__).resolve().parents[1] / "userland/src"
FIXTURE = r"""
#include <assert.h>
#include "waffle_netdiag.h"

int main(void) {
    bool network = true;
    assert(nd_parse_mode("--clock-only", &network) && !network);
    assert(nd_parse_mode("--network", &network) && network);
    assert(!nd_parse_mode("--network=1", &network));
    assert(!nd_parse_mode("network", &network));
    assert(!nd_parse_mode(NULL, &network));
    assert(!nd_parse_mode("--network", NULL));
    int64_t ref;
    assert(nd_parse_ref("1798282400", &ref) && ref == 1798282400);
    assert(nd_parse_ref("1577836800", &ref));
    assert(nd_parse_ref("4102444800", &ref));
    const char *bad[] = {"", " ", "+1798282400", "-1798282400", "1798282400s",
        "1798282400.0", "1577836799", "4102444801", "99999999999999999999999"};
    for (unsigned i = 0; i < sizeof bad / sizeof bad[0]; ++i)
        assert(!nd_parse_ref(bad[i], &ref));
    assert(!nd_parse_ref(NULL, &ref));
    assert(!nd_parse_ref("1798282400", NULL));
    const int64_t t = INT64_C(1798282400);
    nd_result r = {0};
    char b[512];
    nd_set_clock(&r, t + 120, t);
    assert(r.clock_status == ND_OK && r.clock_delta_s == 120);
    nd_set_clock(&r, t - 120, t);
    assert(r.clock_status == ND_OK && r.clock_delta_s == -120);
    nd_set_clock(&r, t - 121, t);
    assert(r.clock_status == ND_CLOCK_SKEW && nd_exit(&r, false) == 1);
    nd_set_clock(&r, t + 121, t);
    assert(r.clock_status == ND_CLOCK_SKEW);
    nd_set_clock(&r, -1, t);
    assert(r.clock_status == ND_ERROR && r.clock_delta_s == 0);
    nd_set_clock(&r, t, t);
    assert(nd_exit(&r, false) == 0 && nd_exit(&r, true) == 1);
    assert(nd_format(&r, false, b, sizeof b) > 0);
    puts(b);

    nd_set_path(&r, ND_OK, true, false, true, true);
    nd_set_dns(&r, 0, false, false);
    assert(r.dns_status == ND_ERROR);
    nd_set_dns(&r, -2, true, true);
    assert(!r.ipv4 && !r.ipv6 && r.dns_status == ND_ERROR);
    nd_set_dns(&r, 0, false, true);
    assert(r.dns_status == ND_OK && !r.ipv4 && r.ipv6);
    nd_set_dns(&r, 0, true, false);
    assert(r.dns_status == ND_OK && r.ipv4 && !r.ipv6);

    nd_set_https(&r, 0, false, false, 0);
    assert(r.https_status == ND_ERROR && !r.http_status);
    nd_set_https(&r, 200, true, true, -1200);
    assert(r.https_status == ND_ERROR && r.http_status == 200 && r.https_url_error == -1200);
    nd_set_https(&r, 401, true, true, -1005);
    assert(r.https_status == ND_ERROR && r.http_status == 401 && nd_exit(&r, true) == 1);
    nd_set_https(&r, 0, true, false, 555);
    assert(r.https_status == ND_ERROR && r.https_other_error && !r.https_url_error);
    nd_set_https(&r, 301, false, false, 0);
    assert(r.https_status == ND_HTTP_RESPONSE && nd_exit(&r, true) == 1);
    nd_set_https(&r, 404, false, false, 0);
    assert(r.https_status == ND_HTTP_RESPONSE && nd_exit(&r, true) == 1);
    nd_set_https(&r, 604, false, false, 0);
    assert(r.https_status == ND_ERROR);
    nd_set_https(&r, 204, false, false, 0);
    r.metrics = nd_metrics_classify(1, ND_FETCH_CACHE, ND_PROTO_H3, false, true, true, true, false);
    assert(r.metrics.status == ND_METRIC_SINGLE && r.metrics.fetch == ND_FETCH_CACHE);
    assert(r.metrics.protocol == ND_PROTO_UNKNOWN && r.metrics.tls == ND_TLS_UNKNOWN &&
        r.metrics.proxy == ND_PROXY_UNKNOWN && nd_exit(&r, true) == 1);
    r.metrics = nd_metrics_classify(2, ND_FETCH_NETWORK, ND_PROTO_H3, true, true, true, true, false);
    assert(r.metrics.status == ND_METRIC_MULTIPLE && r.metrics.fetch == ND_FETCH_UNKNOWN &&
        r.metrics.proxy == ND_PROXY_UNKNOWN);
    r.metrics = nd_metrics_classify(0, ND_FETCH_NETWORK, ND_PROTO_H3, true, true, true, true, false);
    assert(r.metrics.status == ND_METRIC_UNAVAILABLE && r.metrics.protocol == ND_PROTO_UNKNOWN);
    r.metrics = nd_metrics_classify(1, ND_FETCH_NETWORK, ND_PROTO_HTTP1, true, false, false, true, false);
    assert(r.metrics.tls == ND_TLS_REUSED && r.metrics.proxy == ND_PROXY_YES);
    r.metrics = nd_metrics_classify(1, ND_FETCH_NETWORK, ND_PROTO_H3, false, true, false, false, false);
    assert(r.metrics.tls == ND_TLS_STARTED && r.metrics.protocol == ND_PROTO_H3);
    r.metrics = nd_metrics_classify(1, ND_FETCH_NETWORK, ND_PROTO_UNKNOWN, false, false, false, false, false);
    assert(r.metrics.cellular == ND_CELL_UNKNOWN);
    r.metrics = nd_metrics_classify(1, ND_FETCH_NETWORK, ND_PROTO_H2, false, true, true, false, true);
    assert(r.metrics.cellular == ND_CELL_YES);
    assert(r.metrics.tls == ND_TLS_COMPLETED && r.metrics.proxy == ND_PROXY_NO);
    assert(r.https_status == ND_OK && nd_exit(&r, true) == 0);
    assert(nd_format(&r, true, b, sizeof b) > 0);
    puts(b);

    /* Independent failures must not turn into success because HTTPS responded. */
    r.dns_status = ND_TIMEOUT;
    r.ipv4 = false;
    nd_set_path(&r, ND_REQUIRES_CONNECTION, true, false, true, false);
    assert(nd_exit(&r, true) == 1);
    assert(nd_format(&r, true, b, sizeof b) > 0);
    puts(b);
    assert(nd_format(&r, true, b, 1) > 1); /* caller must reject truncation */
    return 0;
}
"""


class NetworkDiagnosticTest(unittest.TestCase):
    def test_offline_semantics(self):
        with tempfile.TemporaryDirectory() as tmp:
            exe = Path(tmp) / "networkdiag.exe"
            subprocess.run(
                ["cc", "-std=c11", "-Wall", "-Wextra", "-Werror", "-I", str(SRC),
                 "-x", "c", "-", "-o", str(exe)], input=FIXTURE, text=True, check=True,
            )
            rows = [json.loads(row) for row in
                    subprocess.check_output([str(exe)], text=True).splitlines()]
        self.assertEqual(len(rows), 3)
        self.assertEqual(set(rows[0]), {"schema", "mode", "clock", "clock_delta_s",
                         "path", "dns", "dns_code", "ipv4", "ipv6", "https",
                         "http_status", "https_url_error", "https_other_error",
                         "metrics", "fetch", "protocol", "tls", "proxy", "path_if", "path_ip", "cellular", "exit"})
        self.assertEqual(rows[0]["schema"], 3)
        self.assertEqual(rows[0]["metrics"], "not_run")
        self.assertEqual(rows[1]["metrics"], "single")
        self.assertEqual(rows[1]["fetch"], "network")
        self.assertEqual(rows[1]["protocol"], "h2")
        self.assertEqual(rows[1]["tls"], "completed")
        self.assertEqual(rows[1]["proxy"], "no")
        self.assertEqual(rows[1]["cellular"], "yes")
        self.assertEqual(rows[1]["path_if"], "cellular")
        self.assertEqual(rows[1]["path_ip"], "dual")
        self.assertEqual(rows[0]["path_if"], "unknown")
        self.assertEqual(rows[2]["path_ip"], "v4")
        self.assertEqual(rows[0]["mode"], "clock_only")
        self.assertEqual(rows[0]["https"], "not_run")
        self.assertEqual(rows[0]["path"], "not_run")
        self.assertEqual(rows[1]["mode"], "network")
        self.assertEqual(rows[1]["http_status"], 204)
        self.assertEqual(rows[1]["exit"], 0)
        self.assertEqual(rows[2]["https"], "ok")
        self.assertEqual(rows[2]["dns"], "timeout")
        self.assertEqual(rows[2]["exit"], 1)

    def test_source_privacy_guards(self):
        # Static supplementary checks only; runtime iOS behavior needs a device.
        src = (SRC / "waffle_netdiag.m").read_text(encoding="utf-8")
        for must in (
            '#define ND_HOST "example.com"',
            '#define ND_URL @"https://example.com/"',
            'ephemeralSessionConfiguration',
            'config.HTTPCookieStorage = nil',
            'config.URLCredentialStorage = nil',
            'config.URLCache = nil',
            'request.HTTPMethod = @"HEAD"',
            'completionHandler(nil)',
            'NSURLSessionAuthChallengePerformDefaultHandling',
            'NSURLSessionAuthChallengeCancelAuthenticationChallenge',
            'if (network)',
            'probe_https(&result)',
            'nw_path_has_ipv4(path)',
            'nw_path_has_ipv6(path)',
            '[item isCellular]',
            'didFinishCollectingMetrics:',
            'resourceFetchType',
            'secureConnectionEndDate != nil',
            'dispatch_semaphore_wait(_metricsDone, deadline)',
        ):
            self.assertIn(must, src)
        for forbidden in ("localizedDescription", "absoluteString", "allHeaderFields",
                          "inet_ntop", "NSURLSessionAuthChallengeUseCredential", "remoteAddress",
                          "localAddress", "currentRequest", "originalRequest", "peerCertificate",
                          "SecTrustSet", "HTTPBody", "HTTPAdditionalHeaders"):
            self.assertNotIn(forbidden, src)


if __name__ == "__main__":
    unittest.main()
