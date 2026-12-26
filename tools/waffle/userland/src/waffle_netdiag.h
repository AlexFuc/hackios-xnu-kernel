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

/* Public URLSession task metrics reduced to a fixed, non-identifying vocabulary.
 * A missing handshake date is not a failed TLS handshake (connections may be reused).
 * Multi-transaction tasks are deliberately not attributed to a single transport. */
enum nd_metric_status { ND_METRIC_NOT_RUN, ND_METRIC_UNAVAILABLE, ND_METRIC_SINGLE, ND_METRIC_MULTIPLE };
enum nd_fetch { ND_FETCH_UNKNOWN, ND_FETCH_NETWORK, ND_FETCH_CACHE };
enum nd_proto { ND_PROTO_UNKNOWN, ND_PROTO_HTTP1, ND_PROTO_H2, ND_PROTO_H3, ND_PROTO_OTHER };
enum nd_tls { ND_TLS_UNKNOWN, ND_TLS_STARTED, ND_TLS_COMPLETED, ND_TLS_REUSED };
enum nd_proxy { ND_PROXY_UNKNOWN, ND_PROXY_NO, ND_PROXY_YES };
enum nd_cellular { ND_CELL_UNKNOWN, ND_CELL_NO, ND_CELL_YES };
enum nd_path_if { ND_PATH_IF_UNKNOWN, ND_PATH_IF_CELLULAR, ND_PATH_IF_WIFI, ND_PATH_IF_BOTH, ND_PATH_IF_NEITHER };
enum nd_path_ip { ND_PATH_IP_UNKNOWN, ND_PATH_IP_V4, ND_PATH_IP_V6, ND_PATH_IP_DUAL, ND_PATH_IP_NONE };

typedef struct {
    enum nd_metric_status status;
    enum nd_fetch fetch;
    enum nd_proto protocol;
    enum nd_tls tls;
    enum nd_proxy proxy;
    enum nd_cellular cellular;
} nd_metrics;

static inline nd_metrics nd_metrics_classify(size_t count, enum nd_fetch fetch,
    enum nd_proto protocol, bool reused, bool tls_start, bool tls_end, bool proxied,
    bool cellular)
{
    nd_metrics m = {0};
    m.status = count == 0 ? ND_METRIC_UNAVAILABLE : count == 1 ?
        ND_METRIC_SINGLE : ND_METRIC_MULTIPLE;
    if (m.status != ND_METRIC_SINGLE) return m;
    m.fetch = fetch;
    /* Cached content does not prove a new connection; ignore transport fields. */
    if (fetch == ND_FETCH_CACHE) return m;
    m.protocol = protocol;
    m.tls = tls_end ? ND_TLS_COMPLETED : tls_start ? ND_TLS_STARTED :
        reused ? ND_TLS_REUSED : ND_TLS_UNKNOWN;
    m.proxy = proxied ? ND_PROXY_YES : ND_PROXY_NO;
    /* A false flag without an identified protocol cannot establish a
     * non-cellular connection. */
    if (fetch == ND_FETCH_NETWORK) {
        m.cellular = cellular ? ND_CELL_YES : protocol != ND_PROTO_UNKNOWN ?
            ND_CELL_NO : ND_CELL_UNKNOWN;
    }
    return m;
}

typedef struct {
    enum nd_status clock_status, path_status, dns_status, https_status;
    enum nd_path_if path_if;
    enum nd_path_ip path_ip;
    int64_t clock_delta_s;
    int dns_code;
    bool ipv4, ipv6;
    int http_status;
    int https_url_error;
    bool https_other_error;
    nd_metrics metrics;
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

/* Default-path capability snapshot, not proof of the HTTP connection's route. */
static inline void nd_set_path(nd_result *r, enum nd_status status,
    bool cellular, bool wifi, bool v4, bool v6)
{
    r->path_status = status;
    r->path_if = ND_PATH_IF_UNKNOWN;
    r->path_ip = ND_PATH_IP_UNKNOWN;
    if (status != ND_OK && status != ND_UNSATISFIED && status != ND_REQUIRES_CONNECTION) return;
    r->path_if = cellular ? (wifi ? ND_PATH_IF_BOTH : ND_PATH_IF_CELLULAR) :
        (wifi ? ND_PATH_IF_WIFI : ND_PATH_IF_NEITHER);
    r->path_ip = v4 ? (v6 ? ND_PATH_IP_DUAL : ND_PATH_IP_V4) :
        (v6 ? ND_PATH_IP_V6 : ND_PATH_IP_NONE);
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
    /* Keep a valid partial HTTP response as evidence, but never let it
     * override a transport error. A completed response is not a login result. */
    r->http_status = status >= 100 && status <= 599 ? status : 0;
    r->https_url_error = 0;
    r->https_other_error = false;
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
    r->https_status = status >= 200 && status < 300 ? ND_OK : ND_HTTP_RESPONSE;
}

static inline int nd_exit(const nd_result *r, bool network)
{
    if (r->clock_status != ND_OK) return 1;
    if (!network) return 0;
    return (r->path_status == ND_OK && r->dns_status == ND_OK &&
        r->https_status == ND_OK && r->metrics.fetch != ND_FETCH_CACHE) ? 0 : 1;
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

static inline const char *nd_metric_name(enum nd_metric_status s)
{
    switch (s) {
    case ND_METRIC_NOT_RUN: return "not_run";
    case ND_METRIC_SINGLE: return "single";
    case ND_METRIC_MULTIPLE: return "multiple";
    default: return "unavailable";
    }
}
static inline const char *nd_fetch_name(enum nd_fetch s)
{
    switch (s) {
    case ND_FETCH_NETWORK: return "network";
    case ND_FETCH_CACHE: return "local_cache";

    default: return "unknown";
    }
}
static inline const char *nd_protocol_name(enum nd_proto s)
{
    switch (s) {
    case ND_PROTO_HTTP1: return "http1";
    case ND_PROTO_H2: return "h2";
    case ND_PROTO_H3: return "h3";
    case ND_PROTO_OTHER: return "other";
    default: return "unknown";
    }
}
static inline const char *nd_tls_name(enum nd_tls s)
{
    switch (s) {
    case ND_TLS_STARTED: return "started";
    case ND_TLS_COMPLETED: return "completed";
    case ND_TLS_REUSED: return "reused";
    default: return "unknown";
    }
}
static inline const char *nd_proxy_name(enum nd_proxy s)
{
    switch (s) {
    case ND_PROXY_YES: return "yes";
    case ND_PROXY_NO: return "no";
    default: return "unknown";
    }
}
static inline const char *nd_cellular_name(enum nd_cellular s)
{
    switch (s) {
    case ND_CELL_YES: return "yes";
    case ND_CELL_NO: return "no";
    default: return "unknown";
    }
}
static inline const char *nd_path_if_name(enum nd_path_if s)
{
    switch (s) {
    case ND_PATH_IF_CELLULAR: return "cellular";
    case ND_PATH_IF_WIFI: return "wifi";
    case ND_PATH_IF_BOTH: return "cellular_wifi";
    case ND_PATH_IF_NEITHER: return "neither";
    default: return "unknown";
    }
}
static inline const char *nd_path_ip_name(enum nd_path_ip s)
{
    switch (s) {
    case ND_PATH_IP_V4: return "v4";
    case ND_PATH_IP_V6: return "v6";
    case ND_PATH_IP_DUAL: return "dual";
    case ND_PATH_IP_NONE: return "none";
    default: return "unknown";
    }
}
static inline int nd_format(const nd_result *r, bool network, char *buffer, size_t len)
{
    return snprintf(buffer, len,
        "{\"schema\":3,\"mode\":\"%s\",\"clock\":\"%s\",\"clock_delta_s\":%lld,"
        "\"path\":\"%s\",\"path_if\":\"%s\",\"path_ip\":\"%s\","
        "\"dns\":\"%s\",\"dns_code\":%d,\"ipv4\":%s,\"ipv6\":%s,"
        "\"https\":\"%s\",\"http_status\":%d,\"https_url_error\":%d,"
        "\"https_other_error\":%s,\"metrics\":\"%s\",\"fetch\":\"%s\","
        "\"protocol\":\"%s\",\"tls\":\"%s\",\"proxy\":\"%s\","
        "\"cellular\":\"%s\",\"exit\":%d}",
        network ? "network" : "clock_only", nd_status_name(r->clock_status),
        (long long)r->clock_delta_s, nd_status_name(r->path_status),
        nd_path_if_name(r->path_if), nd_path_ip_name(r->path_ip),
        nd_status_name(r->dns_status), r->dns_code, r->ipv4 ? "true" : "false",
        r->ipv6 ? "true" : "false", nd_status_name(r->https_status),
        r->http_status, r->https_url_error, r->https_other_error ? "true" : "false",
        nd_metric_name(r->metrics.status), nd_fetch_name(r->metrics.fetch),
        nd_protocol_name(r->metrics.protocol), nd_tls_name(r->metrics.tls),
        nd_proxy_name(r->metrics.proxy), nd_cellular_name(r->metrics.cellular), nd_exit(r, network));
}
#endif
