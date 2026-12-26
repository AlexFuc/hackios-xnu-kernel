#!/usr/bin/env python3
"""Validate the standalone neutral network probe's single-line report.

No network access; accepts one local report or stdin. Invalid/malformed input
is never echoed. Exit 0 = all requested stages passed; 1 = valid report with
failed stages; 2 = malformed or inconsistent report.
"""
import argparse
import json
import sys

FIELDS = {
    "schema", "mode", "clock", "clock_delta_s", "path", "dns", "dns_code",
    "ipv4", "ipv6", "https", "http_status", "https_url_error",
    "https_other_error", "exit",
}
METRIC_FIELDS = {"metrics", "fetch", "protocol", "tls", "proxy"}
PATH_FIELDS = {"path_if", "path_ip", "cellular"}
MAX_REPORT_BYTES = 513  # native buffer is 512 bytes including NUL; plus newline(s)
INT32_MIN, INT32_MAX = -(2**31), 2**31 - 1


class InvalidReport(ValueError):
    pass


def require(condition):
    if not condition:
        raise InvalidReport("invalid or inconsistent diagnostic report")


def unique_object(pairs):
    result = {}
    for key, val in pairs:
        require(key not in result)
        result[key] = val
    return result


def reject_constant(_val):
    raise InvalidReport("invalid JSON constant")


def parse_report(raw: bytes) -> dict:
    require(type(raw) is bytes and len(raw) <= MAX_REPORT_BYTES)
    try:
        # The native generator emits canonical ASCII on one line. Refuse extra lines.
        text = raw.decode("ascii").removesuffix("\n").removesuffix("\r")
        require("\n" not in text and "\r" not in text and text.startswith("{")
                and text.endswith("}"))
        report = json.loads(text, object_pairs_hook=unique_object, parse_constant=reject_constant)
    except (UnicodeDecodeError, json.JSONDecodeError, RecursionError):
        raise InvalidReport("invalid diagnostic report") from None
    require(type(report) is dict and type(report.get("schema")) is int)
    schema = report["schema"]
    require(schema in (1, 2, 3))
    expected = FIELDS | (METRIC_FIELDS if schema >= 2 else set())
    if schema == 3:
        expected |= PATH_FIELDS
    require(set(report) == expected)
    require(type(report["mode"]) is str and report["mode"] in ("clock_only", "network"))
    for key in ("clock", "path", "dns", "https"):
        require(type(report[key]) is str)
    for key in ("ipv4", "ipv6", "https_other_error"):
        require(type(report[key]) is bool)
    for key in ("dns_code", "https_url_error", "http_status", "exit"):
        require(type(report[key]) is int and INT32_MIN <= report[key] <= INT32_MAX)
    delta = report["clock_delta_s"]
    require(type(delta) is int and -4102444800 <= delta <= 4102444800)
    clock = report["clock"]
    require(clock in ("ok", "skew", "error"))
    require(clock != "ok" or abs(delta) <= 120)
    require(clock != "skew" or abs(delta) > 120)
    require(clock != "error" or delta == 0)
    path, dns, https = report["path"], report["dns"], report["https"]
    families = report["ipv4"] or report["ipv6"]
    no_dns_data = not report["dns_code"] and not families
    http, url_error, other_error = (
        report["http_status"], report["https_url_error"], report["https_other_error"]
    )
    no_https_data = not http and not url_error and not other_error
    if schema >= 2:
        # Fixed enums only. Never accept raw protocol names, endpoints or dates.
        choices = {
            "metrics": ("not_run", "unavailable", "single", "multiple"),
            "fetch": ("unknown", "network", "local_cache"),
            "protocol": ("unknown", "http1", "h2", "h3", "other"),
            "tls": ("unknown", "started", "completed", "reused"),
            "proxy": ("unknown", "yes", "no"),
        }
        for key, allowed in choices.items():
            require(type(report[key]) is str and report[key] in allowed)
        detailed = report["metrics"] == "single"
        if not detailed:
            require(all(report[k] == "unknown" for k in METRIC_FIELDS - {"metrics"}))
        elif report["fetch"] == "local_cache":
            require(all(report[k] == "unknown" for k in ("protocol", "tls", "proxy")))
        else:
            require(report["proxy"] in ("yes", "no"))
    if schema == 3:
        route, family, cell = report["path_if"], report["path_ip"], report["cellular"]
        require(type(route) is str and route in ("unknown", "cellular", "wifi", "cellular_wifi", "neither"))
        require(type(family) is str and family in ("unknown", "v4", "v6", "dual", "none"))
        require(type(cell) is str and cell in ("unknown", "yes", "no"))
        observed = path in ("ok", "unsatisfied", "requires_connection")
        require(observed == (route != "unknown") == (family != "unknown"))
        if report["metrics"] != "single" or report["fetch"] != "network":
            require(cell == "unknown")
        elif report["protocol"] == "unknown":
            require(cell != "no")
        else:
            require(cell != "unknown")

    if report["mode"] == "clock_only":
        require(path == dns == https == "not_run")
        require(no_dns_data and no_https_data)
        require(schema == 1 or report["metrics"] == "not_run")
        all_ok = clock == "ok"
    else:
        require(path in ("ok", "unsatisfied", "requires_connection", "timeout", "error"))
        require(dns in ("ok", "timeout", "error"))
        require(https in ("ok", "http_response", "timeout", "error"))
        if schema >= 2:
            require(report["metrics"] != "not_run")
            require(https != "timeout" or report["metrics"] == "unavailable")
        if dns == "ok":
            require(families and not report["dns_code"])
        elif dns == "timeout":
            require(no_dns_data)
        else:
            require(not families)
        if https == "ok":
            require(200 <= http < 300 and not url_error and not other_error)
        elif https == "http_response":
            require(100 <= http <= 599 and not 200 <= http < 300
                    and not url_error and not other_error)
        elif https == "timeout":
            require(no_https_data)
        else:
            # V2 retains a valid partial HTTP response, but error still wins.
            require((not http or (schema >= 2 and 100 <= http <= 599))
                    and not (url_error and other_error))
        all_ok = clock == path == dns == https == "ok"
        if schema >= 2 and report["fetch"] == "local_cache":
            all_ok = False  # cached response must not pass a network probe
    require(report["exit"] == (0 if all_ok else 1))
    return report


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    parser.add_argument("report", nargs="?", help="local report file; default stdin")
    args = parser.parse_args()
    try:
        if args.report:
            with open(args.report, "rb") as stream:
                raw = stream.read(MAX_REPORT_BYTES + 1)
        else:
            raw = sys.stdin.buffer.read(MAX_REPORT_BYTES + 1)
        result = parse_report(raw)
    except (InvalidReport, OSError):
        print("Invalid or unreadable diagnostic report.", file=sys.stderr)
        return 2
    print(json.dumps(result, separators=(",", ":"), sort_keys=True))
    return result["exit"]


if __name__ == "__main__":
    raise SystemExit(main())
