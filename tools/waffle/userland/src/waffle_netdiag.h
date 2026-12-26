/* Neutral network-diagnostic reporting. No authentication, identifiers or raw errors. */
#ifndef WAFFLE_NETDIAG_H
#define WAFFLE_NETDIAG_H
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#define ND_REFERENCE_MIN INT64_C(1577836800) /* 2020-01-01 UTC */
#define ND_REFERENCE_MAX INT64_C(4102444800) /* 2100-01-01 UTC */
#define ND_CLOCK_TOLERANCE INT64_C(120)

enum nd_status {
    ND_NOT_RUN, ND_OK, ND_UNSATISFIED, ND_REQUIRES_CONNECTION, ND_TIMEOUT,
    ND_ERROR, ND_CLOCK_SKEW, ND_HTTP_RESPONSE
};

typedef struct {
    enum nd_status clock_status, path_status, dns_status, https_status;
    int64_t clock_delta_s;
    int dns_code;
    bool ipv4, ipv6;
    int http_status;
    int https_url_error;
    bool https_other_error;
} nd_result;

/* Exact, explicit option; unknown options must not start a network probe. */
static inline bool nd_parse_mode(const char *s, bool *network)
{
    if (!s || !network) return false;
    if (strcmp(s, "--clock-only") == 0) {
        *network = false;
        return true;
    }
    if (strcmp(s, "--network") == 0) {
        *network = true;
        return true;
    }
    return false;
}

static inline bool nd_parse_ref(const char *s, int64_t *out)
{
    if (!s || !*s || !out) return false;
    int64_t n = 0;
    for (; *s; ++s) {
        if (*s < '0' || *s > '9') return false;
        int d = *s - '0';
        if (n > (ND_REFERENCE_MAX - d) / 10) return false;
        n = n * 10 + d;
    }
    if (n < ND_REFERENCE_MIN || n > ND_REFERENCE_MAX) return false;
    *out = n;
    return true;
}

static inline void nd_set_clock(nd_result *r, int64_t now, int64_t ref)
{
    /* Only report a numeric delta from a plausible date; never a device identifier. */
    r->clock_delta_s = 0;
    if (now < 0 || now > ND_REFERENCE_MAX || ref < ND_REFERENCE_MIN ||
        ref > ND_REFERENCE_MAX) {
        r->clock_status = ND_ERROR;
        return;
    }
    r->clock_delta_s = now - ref;
    r->clock_status = (r->clock_delta_s >= -ND_CLOCK_TOLERANCE &&
        r->clock_delta_s <= ND_CLOCK_TOLERANCE) ? ND_OK : ND_CLOCK_SKEW;
}

static inline void nd_set_dns(nd_result *r, int code, bool v4, bool v6)
{
    r->dns_code = code;
    r->ipv4 = code == 0 && v4;
    r->ipv6 = code == 0 && v6;
    r->dns_status = (code == 0 && (v4 || v6)) ? ND_OK : ND_ERROR;
}

static inline void nd_set_https(nd_result *r, int status, bool has_error,
    bool url_error, int error_code)
{
    r->http_status = 0;
    r->https_url_error = 0;
    r->https_other_error = false;
    /* An error wins, even if a partial HTTP response was received. */
    if (has_error) {
        r->https_url_error = url_error ? error_code : 0;
        r->https_other_error = !url_error;
        r->https_status = ND_ERROR;
        return;
    }
    if (status < 100 || status > 599) {
        r->https_status = ND_ERROR;
        return;
    }
    r->http_status = status;
    r->https_status = status >= 200 && status < 300 ? ND_OK : ND_HTTP_RESPONSE;
}

static inline int nd_exit(const nd_result *r, bool network)
{
    if (r->clock_status != ND_OK) return 1;
    if (!network) return 0;
    return (r->path_status == ND_OK && r->dns_status == ND_OK &&
        r->https_status == ND_OK) ? 0 : 1;
}

static inline const char *nd_status_name(enum nd_status s)
{
    switch (s) {
    case ND_NOT_RUN: return "not_run";
    case ND_OK: return "ok";
    case ND_UNSATISFIED: return "unsatisfied";
    case ND_REQUIRES_CONNECTION: return "requires_connection";
    case ND_TIMEOUT: return "timeout";
    case ND_ERROR: return "error";
    case ND_CLOCK_SKEW: return "skew";
    case ND_HTTP_RESPONSE: return "http_response";
    }
    return "error";
}

static inline int nd_format(const nd_result *r, bool network, char *buffer, size_t len)
{
    return snprintf(buffer, len,
        "{\"schema\":1,\"mode\":\"%s\",\"clock\":\"%s\",\"clock_delta_s\":%lld,"
        "\"path\":\"%s\",\"dns\":\"%s\",\"dns_code\":%d,\"ipv4\":%s,\"ipv6\":%s,"
        "\"https\":\"%s\",\"http_status\":%d,\"https_url_error\":%d,"
        "\"https_other_error\":%s,\"exit\":%d}",
        network ? "network" : "clock_only", nd_status_name(r->clock_status),
        (long long)r->clock_delta_s, nd_status_name(r->path_status),
        nd_status_name(r->dns_status), r->dns_code, r->ipv4 ? "true" : "false",
        r->ipv6 ? "true" : "false", nd_status_name(r->https_status),
        r->http_status, r->https_url_error, r->https_other_error ? "true" : "false",
        nd_exit(r, network));
}
#endif
