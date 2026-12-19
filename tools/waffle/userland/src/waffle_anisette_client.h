/*
 * waffle_anisette_client.h - Lightweight POSIX loopback HTTP client (127.0.0.1:6969)
 * for fetching Apple Anisette headers (X-Apple-I-MD, X-Apple-I-MD-M, X-Apple-I-MD-RINFO,
 * X-Apple-I-MD-LU) from the on-device loopback Anisette daemon.
 */
#ifndef _WAFFLE_ANISETTE_CLIENT_H_
#define _WAFFLE_ANISETTE_CLIENT_H_

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define WAFFLE_ANISETTE_DEFAULT_PORT    6969u
#define WAFFLE_ANISETTE_TIMEOUT_MS      1500u
#define WAFFLE_ANISETTE_FIELD_MAX       256u

struct waffle_anisette_data {
	char md[WAFFLE_ANISETTE_FIELD_MAX];       /* X-Apple-I-MD (one-time password) */
	char md_m[WAFFLE_ANISETTE_FIELD_MAX];     /* X-Apple-I-MD-M (machine ID) */
	char md_rinfo[64];                        /* X-Apple-I-MD-RINFO (routing info) */
	char md_lu[128];                          /* X-Apple-I-MD-LU (local user UUID) */
	int  from_fallback;                       /* 1 if fallback values were used */
};

/*
 * Fetch Anisette headers from 127.0.0.1:<port> (port == 0 uses WAFFLE_ANISETTE_DEFAULT_PORT).
 * timeout_ms == 0 uses WAFFLE_ANISETTE_TIMEOUT_MS.
 * Returns 0 on live fetch success, 1 if fallback defaults were populated, or -1 on invalid args.
 */
int waffle_anisette_fetch(struct waffle_anisette_data *out, uint16_t port, uint32_t timeout_ms);

#ifdef __cplusplus
}
#endif

#endif /* _WAFFLE_ANISETTE_CLIENT_H_ */
