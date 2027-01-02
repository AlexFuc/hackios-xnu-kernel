/*
 * waffle_account_observe.h - Zero-PII request/response correlation helpers
 * for libannibale-store26.dylib local GSA relay diagnostics.
 */
#ifndef WAFFLE_ACCOUNT_OBSERVE_H
#define WAFFLE_ACCOUNT_OBSERVE_H

#import <Foundation/Foundation.h>
#include <stddef.h>
#include <stdio.h>
#include <string.h>

#define WO_LOCAL_HEADER "X-Waffle-Obs-Id"

typedef enum {
	WO_UNKNOWN = 0,
	WO_DATA = 1,
	WO_STREAM_OK = 2,
	WO_STREAM_EMPTY = 3,
	WO_STREAM_ERR = 4,
} wo_stream_kind;

typedef struct {
	wo_stream_kind stream;
	char parsed;
	char attempted;
	char rewritten;
} wo_input;

static inline const char *
wo_stream_name(wo_stream_kind k)
{
	switch (k) {
	case WO_DATA: return "data";
	case WO_STREAM_OK: return "stream_ok";
	case WO_STREAM_EMPTY: return "stream_empty";
	case WO_STREAM_ERR: return "stream_err";
	default: return "unknown";
	}
}

static inline wo_stream_kind
wo_read_result(long n, size_t total)
{
	if (n < 0) return WO_STREAM_ERR;
	return total > 0u ? WO_STREAM_OK : WO_STREAM_EMPTY;
}

static inline const char *
wo_checked_id(const char *s)
{
	if (s == NULL) return "unknown";
	for (size_t i = 0u; i < 32u; i++) {
		char c = s[i];
		if (!((c >= '0' && c <= '9') || (c >= 'a' && c <= 'f') || (c >= 'A' && c <= 'F'))) {
			return "unknown";
		}
	}
	return s[32] == '\0' ? s : "unknown";
}

static inline const char *
wo_domain(const char *dom)
{
	if (dom == NULL || dom[0] == '\0') return "none";
	for (size_t i = 0u; dom[i] != '\0'; i++) {
		unsigned char c = (unsigned char)dom[i];
		if (i >= 48u || !((c >= '0' && c <= '9') || (c >= 'A' && c <= 'Z') ||
		    (c >= 'a' && c <= 'z') || c == '.' || c == '_' || c == '-')) {
			return "other";
		}
	}
	return dom;
}

static inline const char *
wo_http(long code, char out[16])
{
	if (code >= 100L && code <= 599L) {
		snprintf(out, 16u, "%ld", code);
	} else {
		snprintf(out, 16u, "none");
	}
	return out;
}

static inline const char *
wo_error(NSError *err, char out[64])
{
	if (err == nil) {
		snprintf(out, 64u, "none");
		return out;
	}
	const char *dom = (err.domain != nil && err.domain.UTF8String != NULL)
	    ? wo_domain(err.domain.UTF8String) : "unknown";
	snprintf(out, 64u, "%s:%ld", dom, (long)err.code);
	return out;
}

#endif /* WAFFLE_ACCOUNT_OBSERVE_H */
