/*
 * waffle_anisetted.mm -- OnePlus 12 (waffle) native on-device loopback Anisette HTTP daemon.
 *
 * Uses clean-room MIT apple-auth (C++20 ADI provisioning/OTP) + MbedTLS crypto,
 * zero proprietary Apple binaries, zero CPU emulation, zero external PC/server,
 * zero PrivateFrameworks link dependencies.
 *
 * Design & Safety Guarantees:
 *   - Binds STRICTLY to 127.0.0.1:<port> (default 6969, INADDR_LOOPBACK only).
 *   - ZERO boot-time network I/O and zero idle timer wakeups (poll(-1) + non-SA_RESTART
 *     SIGTERM/SIGINT): provisions lazily on the first GET / or GET /store request,
 *     persists encrypted ADI state under /private/var/waffle_anisetted/adi/ (0600,
 *     atomic O_EXCL|O_NOFOLLOW + fchmod + fsync + rename), and serves subsequent OTPs offline.
 *   - Resilient multi-IPv4 TLS client (reads active SCDynamicStore IPv4 DNS + router via
 *     dlopen, supplements with public IPv4 DNS + getaddrinfo, non-blocking 1.8s per-IP
 *     failover + 10-min bad-IP cache, verifies certificates via Security.framework Apple Root CA,
 *     enforces strict *.apple.com host allowlist).
 *   - Provisions GSA ADI with Mac OS X 26.6 identity (required by Apple GSA policy on non-SEP
 *     software ADI), intentionally OMITS raw X-MMe-Client-Info / X-Mme-Device-Id from GET /
 *     JSON so generic iOS callers keep native OnePlus 12 iPhone headers, and exposes internal
 *     metadata keys (X-Waffle-GSA-Client-Info / X-Waffle-GSA-Device-Id) consumed exclusively
 *     by waffle_store26 for GSA / iCloud alignment.
 */
#import <Foundation/Foundation.h>
#include <Security/Security.h>
#include <apple_auth/core.hpp>
#if defined(__has_include)
#if __has_include(<apple_auth/store_core.hpp>)
#include <apple_auth/store_core.hpp>
#define WF_ANI_HAS_KBSYNC 1
#endif
#endif
#ifndef WF_ANI_HAS_KBSYNC
#define WF_ANI_HAS_KBSYNC 0
#endif

#include "waffle_nacd_compat.h"

#include <arpa/inet.h>
#include <dlfcn.h>
#include <errno.h>
#include <fcntl.h>
#include <netdb.h>
#include <netinet/in.h>
#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/sysctl.h>
#include <sys/time.h>
#include <time.h>
#include <unistd.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <map>
#include <memory>
#include <string>
#include <unordered_map>
#include <vector>

#define WF_ANI_DEFAULT_PORT      6969u
#define WF_ANI_STATE_PARENT_DIR  "/private/var/waffle_anisetted"
#define WF_ANI_DEFAULT_STATE_DIR "/private/var/waffle_anisetted/adi"
#define WF_ANI_PROFILE_NAME      "adi.pb"
#define WF_ANI_STORE_PROF_NAME   "adi.pb"
#define WF_ANI_PROV_CLIENT_INFO  "<MacBookPro13,3> <Mac OS X;26.6;25F84> <com.apple.AuthKit/1 (com.apple.akd/1.0)>"
#define WF_ANI_PROV_USER_AGENT   "akd/1.0 CFNetwork/811.5.4 Darwin/16.7.0"
#define WF_ANI_PROV_APP_NAME     "Xcode"
#define WF_ANI_PROV_BUNDLE_ID    "com.apple.dt.Xcode"
#define WF_ANI_PROV_APP_INFO     "com.apple.gs.xcode.auth"
#define WF_ANI_XCODE_VERSION     "27.0 (27A5218g)"
#define WF_ANI_GSA_HEADER_VER    2
#define WF_ANI_STORE_USER_AGENT  "Configurator/2.17 (Macintosh; OS X 15.2; 24C101) AppleWebKit/0620.1.16.11.6"
#define WF_ANI_STORE_FINISH_URL  "https://auth.itunes.apple.com/auth/v1/otp/1.5/finish"
#define WF_ANI_DEFAULT_RINFO     "17106176"

/* BEGIN WF_ANISETTE_PURE_LOGIC */
#define WF_ANI_MAX_HDR_BYTES        4096u
#define WF_ANI_MAX_BODY_BYTES       16384u
#define WF_ANI_MAX_PROXY_BODY_BYTES 131072u
#define WF_ANI_MAX_PROV_SESSIONS    16u
#define WF_ANI_PROV_SESSION_TTL_SEC 120LL
#define WF_ANI_MAX_MD_CACHE         16u

static inline int
wf_ani_ascii_tolower(int c)
{
	return (c >= 'A' && c <= 'Z') ? (c + ('a' - 'A')) : c;
}

static inline bool
wf_ani_find_hdr_end(const char *buf, size_t len, size_t *hdr_end_out)
{
	if (hdr_end_out != NULL) *hdr_end_out = 0u;
	if (buf == NULL || len < 4u) return false;
	for (size_t i = 0u; i + 3u < len; i++) {
		if (buf[i] == '\r' && buf[i + 1u] == '\n' &&
		    buf[i + 2u] == '\r' && buf[i + 3u] == '\n') {
			if (hdr_end_out != NULL) *hdr_end_out = i + 4u;
			return true;
		}
	}
	return false;
}

static inline bool
wf_ani_prefix_ci(const char *s, size_t slen, const char *prefix, size_t plen)
{
	if (slen < plen) return false;
	for (size_t i = 0u; i < plen; i++) {
		if (wf_ani_ascii_tolower((unsigned char)s[i]) != wf_ani_ascii_tolower((unsigned char)prefix[i])) {
			return false;
		}
	}
	return true;
}

static inline bool
wf_ani_parse_content_length_limit(const char *hdrs, size_t hdr_len, size_t max_body,
    size_t *cl_out, int *err_status_out)
{
	if (cl_out != NULL) *cl_out = 0u;
	if (err_status_out != NULL) *err_status_out = 400;
	if (hdrs == NULL || hdr_len < 4u) return false;

	bool seen_cl = false;
	size_t cl_val = 0u;
	size_t pos = 0u;
	/* Skip request line */
	while (pos + 1u < hdr_len && !(hdrs[pos] == '\r' && hdrs[pos + 1u] == '\n')) {
		pos++;
	}
	if (pos + 1u >= hdr_len) return false;
	pos += 2u;

	while (pos < hdr_len) {
		size_t line_start = pos;
		while (pos + 1u < hdr_len && !(hdrs[pos] == '\r' && hdrs[pos + 1u] == '\n')) {
			pos++;
		}
		size_t line_len = pos - line_start;
		if (pos + 1u < hdr_len) pos += 2u;
		else break;
		if (line_len == 0u) break;

		const char *line = hdrs + line_start;
		if (wf_ani_prefix_ci(line, line_len, "transfer-encoding:", 18u)) {
			if (err_status_out != NULL) *err_status_out = 400;
			return false;
		}
		if (wf_ani_prefix_ci(line, line_len, "content-length:", 15u)) {
			size_t vpos = 15u;
			while (vpos < line_len && (line[vpos] == ' ' || line[vpos] == '\t')) vpos++;
			size_t vend = line_len;
			while (vend > vpos && (line[vend - 1u] == ' ' || line[vend - 1u] == '\t')) vend--;
			if (vend == vpos) {
				if (err_status_out != NULL) *err_status_out = 400;
				return false;
			}
			uint64_t val = 0ULL;
			for (size_t i = vpos; i < vend; i++) {
				if (line[i] < '0' || line[i] > '9') {
					if (err_status_out != NULL) *err_status_out = 400;
					return false;
				}
				uint64_t d = (uint64_t)(line[i] - '0');
				if (val > (UINT64_MAX - d) / 10ULL) {
					if (err_status_out != NULL) *err_status_out = 413;
					return false;
				}
				val = val * 10ULL + d;
			}
			if (val > (uint64_t)max_body) {
				if (err_status_out != NULL) *err_status_out = 413;
				return false;
			}
			if (seen_cl && cl_val != (size_t)val) {
				if (err_status_out != NULL) *err_status_out = 400;
				return false;
			}
			seen_cl = true;
			cl_val = (size_t)val;
		}
	}
	if (cl_out != NULL) *cl_out = cl_val;
	return true;
}

static inline __attribute__((unused)) bool
wf_ani_parse_content_length(const char *hdrs, size_t hdr_len, size_t *cl_out, int *err_status_out)
{
	return wf_ani_parse_content_length_limit(hdrs, hdr_len, WF_ANI_MAX_BODY_BYTES, cl_out, err_status_out);
}

static inline bool
wf_ani_parse_positive_dsid(const char *s, size_t len, uint64_t *out)
{
	if (out != NULL) *out = 0ULL;
	if (s == NULL || len == 0u || len > 20u) return false;
	uint64_t val = 0ULL;
	for (size_t i = 0u; i < len; i++) {
		if (s[i] < '0' || s[i] > '9') return false;
		uint64_t d = (uint64_t)(s[i] - '0');
		if (val > (UINT64_MAX - d) / 10ULL) return false;
		val = val * 10ULL + d;
	}
	if (val == 0ULL || val == UINT64_MAX || val == (UINT64_MAX - 1ULL)) {
		return false;
	}
	if (out != NULL) *out = val;
	return true;
}

static inline bool
wf_ani_parse_u32_nonzero(const char *s, size_t len, uint32_t *out)
{
	if (out != NULL) *out = 0u;
	if (s == NULL || len == 0u || len > 10u) return false;
	uint64_t val = 0ULL;
	for (size_t i = 0u; i < len; i++) {
		if (s[i] < '0' || s[i] > '9') return false;
		val = val * 10ULL + (uint64_t)(s[i] - '0');
		if (val > 0x7fffffffULL) return false;
	}
	if (val == 0ULL) return false;
	if (out != NULL) *out = (uint32_t)val;
	return true;
}

typedef struct {
	uint32_t session_id;
	uint64_t dsid;
	int64_t  created_at;
	bool     is_store_amd;
	bool     active;
} wf_prov_slot_meta_t;

static inline bool
wf_prov_slot_is_expired(const wf_prov_slot_meta_t *m, int64_t now)
{
	if (m == NULL || !m->active) return false;
	return (now < m->created_at) || ((now - m->created_at) >= WF_ANI_PROV_SESSION_TTL_SEC);
}

static inline size_t
wf_prov_sweep_expired(wf_prov_slot_meta_t *slots, size_t cap, int64_t now)
{
	size_t evicted = 0u;
	if (slots == NULL) return 0u;
	for (size_t i = 0u; i < cap; i++) {
		if (wf_prov_slot_is_expired(&slots[i], now)) {
			slots[i].active = false;
			slots[i].session_id = 0u;
			slots[i].dsid = 0ULL;
			evicted++;
		}
	}
	return evicted;
}

static inline size_t
wf_prov_pick_slot(wf_prov_slot_meta_t *slots, size_t cap, int64_t now)
{
	(void)wf_prov_sweep_expired(slots, cap, now);
	for (size_t i = 0u; i < cap; i++) {
		if (!slots[i].active) return i;
	}
	size_t oldest = 0u;
	for (size_t i = 1u; i < cap; i++) {
		if (slots[i].created_at < slots[oldest].created_at) {
			oldest = i;
		}
	}
	return oldest;
}

static inline int
wf_prov_find_slot(const wf_prov_slot_meta_t *slots, size_t cap,
    uint32_t sid, uint64_t dsid, bool is_store_amd, int64_t now)
{
	if (slots == NULL || sid == 0u) return -1;
	for (size_t i = 0u; i < cap; i++) {
		if (!slots[i].active) continue;
		if (wf_prov_slot_is_expired(&slots[i], now)) continue;
		if (slots[i].session_id == sid &&
		    slots[i].is_store_amd == is_store_amd &&
		    (is_store_amd || slots[i].dsid == dsid)) {
			return (int)i;
		}
	}
	return -1;
}

static inline uint32_t
wf_prov_next_sid(uint32_t *counter)
{
	if (counter == NULL) return 1u;
	uint32_t v = *counter;
	if (v == 0u || v >= 0x7fffffffu) {
		v = 1u;
	}
	*counter = (v >= 0x7fffffffu) ? 1u : (v + 1u);
	return v;
}

static inline __attribute__((unused)) bool
wf_ani_parse_http_status_line(const char *buf, size_t len, long *code_out)
{
	if (code_out != NULL) *code_out = 0L;
	if (buf == NULL || len < 12u) return false;
	if (memcmp(buf, "HTTP/1.", 7u) != 0 || (buf[7] != '0' && buf[7] != '1') || buf[8] != ' ') {
		return false;
	}
	size_t i = 8u;
	while (i < len && buf[i] == ' ') i++;
	if (i + 3u > len) return false;
	long code = 0L;
	for (size_t k = 0u; k < 3u; k++) {
		char c = buf[i + k];
		if (c < '0' || c > '9') return false;
		code = code * 10L + (long)(c - '0');
	}
	if (i + 3u < len && buf[i + 3u] != ' ' && buf[i + 3u] != '\r' && buf[i + 3u] != '\n') {
		return false;
	}
	if (code < 100L || code > 599L) return false;
	if (code_out != NULL) *code_out = code;
	return true;
}

static inline __attribute__((unused)) bool
wf_ani_decode_chunked_bounds(const uint8_t *src, size_t src_len,
    uint8_t *dst, size_t dst_cap, size_t *out_len)
{
	if (out_len != NULL) *out_len = 0u;
	if (src == NULL || (dst == NULL && dst_cap > 0u)) return false;
	size_t pos = 0u;
	size_t out_pos = 0u;
	while (pos < src_len) {
		size_t crlf = pos;
		while (crlf + 1u < src_len && !(src[crlf] == '\r' && src[crlf + 1u] == '\n')) {
			crlf++;
		}
		if (crlf + 1u >= src_len) return false;
		size_t hex_end = pos;
		while (hex_end < crlf && src[hex_end] != ';' && src[hex_end] != ' ' && src[hex_end] != '\t') {
			hex_end++;
		}
		if (hex_end == pos || (hex_end - pos) > 8u) return false;
		uint64_t csz = 0ULL;
		for (size_t i = pos; i < hex_end; i++) {
			uint8_t c = src[i];
			uint64_t nib = 0ULL;
			if (c >= '0' && c <= '9') nib = (uint64_t)(c - '0');
			else if (c >= 'a' && c <= 'f') nib = (uint64_t)(c - 'a' + 10);
			else if (c >= 'A' && c <= 'F') nib = (uint64_t)(c - 'A' + 10);
			else return false;
			if (csz > (UINT64_MAX >> 4)) return false;
			csz = (csz << 4) | nib;
		}
		pos = crlf + 2u;
		if (csz == 0ULL) {
			if (out_len != NULL) *out_len = out_pos;
			return true;
		}
		if (csz > (uint64_t)(src_len - pos) || csz > (uint64_t)(dst_cap - out_pos)) {
			return false;
		}
		if (dst != NULL) {
			memcpy(dst + out_pos, src + pos, (size_t)csz);
		}
		out_pos += (size_t)csz;
		pos += (size_t)csz;
		if (pos + 2u > src_len || src[pos] != '\r' || src[pos + 1u] != '\n') {
			return false;
		}
		pos += 2u;
	}
	return false;
}

static inline __attribute__((unused)) bool
wf_ani_skip_dns_name(const uint8_t *pkt, size_t pkt_len, size_t off, size_t *next_off_out)
{
	if (next_off_out != NULL) *next_off_out = off;
	if (pkt == NULL || off >= pkt_len) return false;
	for (unsigned steps = 0u; steps < 128u && off < pkt_len; steps++) {
		uint8_t tag = pkt[off];
		if (tag == 0u) {
			if (next_off_out != NULL) *next_off_out = off + 1u;
			return true;
		}
		if ((tag & 0xc0u) == 0xc0u) {
			if (off + 2u > pkt_len) return false;
			if (next_off_out != NULL) *next_off_out = off + 2u;
			return true;
		}
		if ((tag & 0xc0u) != 0u) {
			return false;
		}
		size_t adv = 1u + (size_t)tag;
		if (adv > pkt_len - off) return false;
		off += adv;
	}
	return false;
}

typedef struct {
	uint32_t fail_streak;
	int64_t  until_ms;
} wf_ani_backoff_t;

static inline __attribute__((unused)) void
wf_ani_backoff_init(wf_ani_backoff_t *b)
{
	if (b == NULL) return;
	b->fail_streak = 0u;
	b->until_ms = 0LL;
}

static inline __attribute__((unused)) bool
wf_ani_backoff_is_open(const wf_ani_backoff_t *b, int64_t now_ms)
{
	if (b == NULL || b->fail_streak == 0u || b->until_ms <= 0LL) return false;
	return now_ms < b->until_ms;
}

static inline __attribute__((unused)) int64_t
wf_ani_backoff_on_failure(wf_ani_backoff_t *b, int64_t now_ms, int64_t base_ms, int64_t max_ms)
{
	if (b == NULL || base_ms <= 0LL || max_ms < base_ms) return 0LL;
	if (b->fail_streak < 16u) b->fail_streak++;
	int64_t delay = base_ms;
	for (uint32_t i = 1u; i < b->fail_streak; i++) {
		if (delay >= max_ms / 2LL) {
			delay = max_ms;
			break;
		}
		delay *= 2LL;
	}
	if (delay > max_ms) delay = max_ms;
	b->until_ms = (now_ms <= INT64_MAX - delay) ? (now_ms + delay) : INT64_MAX;
	return delay;
}

static inline __attribute__((unused)) void
wf_ani_backoff_on_success(wf_ani_backoff_t *b)
{
	if (b == NULL) return;
	b->fail_streak = 0u;
	b->until_ms = 0LL;
}

#define WF_ANI_REPROV_MIN_AGE_MS 300000LL

static inline __attribute__((unused)) bool
wf_ani_query_has_force(const char *path)
{
	if (path == NULL) return false;
	const char *q = strchr(path, '?');
	if (q == NULL) return false;
	q++;
	while (*q != '\0') {
		const char *amp = strchr(q, '&');
		size_t plen = amp != NULL ? (size_t)(amp - q) : strlen(q);
		if (plen == 7u && strncmp(q, "force=1", 7u) == 0) {
			return true;
		}
		if (!amp) break;
		q = amp + 1;
	}
	return false;
}

static inline __attribute__((unused)) bool
wf_ani_should_suppress_reprovision(bool force_reset, bool force_override,
    bool has_profile, int64_t last_prov_ms, int64_t now_ms, int64_t *age_ms_out)
{
	if (age_ms_out != NULL) *age_ms_out = 0LL;
	if (!force_reset || force_override || !has_profile) {
		return false;
	}
	if (last_prov_ms <= 0LL || now_ms < last_prov_ms) {
		return false;
	}
	int64_t age = now_ms - last_prov_ms;
	if (age_ms_out != NULL) *age_ms_out = age;
	return age < WF_ANI_REPROV_MIN_AGE_MS;
}

static inline __attribute__((unused)) void
wf_ani_format_serial_from_bytes(const uint8_t raw[9], char out[13])
{
	/* Safe uppercase alphanumeric alphabet (32 chars, excludes I/O/U/Z, zero modulo bias). */
	static const char k_alpha[32] = {
		'0','1','2','3','4','5','6','7','8','9',
		'A','B','C','D','E','F','G','H','J','K',
		'L','M','N','P','Q','R','S','T','V','W',
		'X','Y'
	};
	out[0] = 'C';
	out[1] = '0';
	out[2] = '2';
	for (size_t i = 0u; i < 9u; i++) {
		out[3u + i] = k_alpha[raw[i] & 0x1fu];
	}
	out[12] = '\0';
}

static inline __attribute__((unused)) bool
wf_ani_is_valid_serial(const char *s, size_t len)
{
	if (s == NULL || len != 12u) return false;
	for (size_t i = 0u; i < len; i++) {
		char c = s[i];
		bool is_num = (c >= '0' && c <= '9');
		bool is_up = (c >= 'A' && c <= 'Z') && c != 'I' && c != 'O' && c != 'U' && c != 'Z';
		if (!is_num && !is_up) return false;
	}
	return true;
}

static inline __attribute__((unused)) bool
wf_ani_is_valid_hw_hex(const char *s, size_t len)
{
	if (s == NULL || (len != 12u && len != 40u)) return false;
	for (size_t i = 0u; i < len; i++) {
		char c = s[i];
		bool ok = (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f') || (c >= 'A' && c <= 'F');
		if (!ok) return false;
	}
	return true;
}

static inline __attribute__((unused)) bool
wf_ani_url_is_gsa_proxy_allowed(const char *url)
{
	if (url == NULL || url[0] == '\0') return false;
	size_t len = 0u;
	for (; url[len] != '\0'; len++) {
		unsigned char c = (unsigned char)url[len];
		if (len >= 2048u || c <= 0x20u || c >= 0x7fu || c == '\\' || c == '@' || c == '#') {
			return false;
		}
	}
	static const char k_scheme[] = "https://";
	const size_t slen = sizeof(k_scheme) - 1u;
	if (len < slen + 13u || !wf_ani_prefix_ci(url, len, k_scheme, slen)) {
		return false;
	}
	const char *p = url + slen;
	size_t rem = len - slen;
	static const char *const k_hosts[] = {
		"gsa.apple.com",
		"gsas.apple.com",
		"idmsa.apple.com",
		"iforgot.apple.com",
		"appleid.apple.com",
		"account.apple.com",
		"setup.icloud.com",
	};
	for (size_t hi = 0u; hi < sizeof(k_hosts) / sizeof(k_hosts[0]); hi++) {
		size_t hlen = strlen(k_hosts[hi]);
		if (rem < hlen || !wf_ani_prefix_ci(p, rem, k_hosts[hi], hlen)) continue;
		const char *after = p + hlen;
		if (after[0] == ':' && after[1] == '4' && after[2] == '4' && after[3] == '3') {
			after += 4;
		}
		if (after[0] == '/' || after[0] == '?' || after[0] == '\0') {
			return true;
		}
	}
	/* Also allow strict *.icloud.com subdomains (no empty labels, no leading dot). */
	size_t hlen = 0u;
	while (hlen < rem && p[hlen] != '/' && p[hlen] != '?' && p[hlen] != ':') {
		unsigned char c = (unsigned char)p[hlen];
		if (!((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
		      (c >= '0' && c <= '9') || c == '-' || c == '.')) {
			return false;
		}
		hlen++;
	}
	static const char k_icloud[] = ".icloud.com";
	const size_t iclen = sizeof(k_icloud) - 1u;
	if (hlen > iclen && p[0] != '.' && p[hlen - 1u] != '.') {
		bool bad_dot = false;
		for (size_t i = 1u; i < hlen; i++) {
			if (p[i] == '.' && p[i - 1u] == '.') { bad_dot = true; break; }
		}
		if (!bad_dot && wf_ani_prefix_ci(p + (hlen - iclen), iclen, k_icloud, iclen)) {
			const char *after = p + hlen;
			if (after[0] == ':' && after[1] == '4' && after[2] == '4' && after[3] == '3') {
				after += 4;
			}
			if (after[0] == '/' || after[0] == '?' || after[0] == '\0') {
				return true;
			}
		}
	}
	return false;
}

static inline __attribute__((unused)) bool
wf_ani_http_header_safe(const char *s, size_t len, bool is_name)
{
	if (s == NULL || (is_name && len == 0u) || len > 8192u) return false;
	for (size_t i = 0u; i < len; i++) {
		unsigned char c = (unsigned char)s[i];
		if (c == '\r' || c == '\n' || c == '\0') return false;
		if (is_name) {
			if (c <= 0x20u || c >= 0x7fu || c == ':') return false;
		} else {
			if ((c < 0x20u && c != '\t') || c == 0x7fu) return false;
		}
	}
	return true;
}

static inline __attribute__((unused)) void
wf_ani_format_safe_path(const char *url, char *out, size_t cap)
{
	if (out == NULL || cap == 0u) return;
	out[0] = '\0';
	if (url == NULL || url[0] == '\0') {
		if (cap > 4u) memcpy(out, "none", 5u);
		return;
	}
	const char *p = strstr(url, "://");
	p = (p != NULL) ? (p + 3) : url;
	size_t pos = 0u;
	for (; *p != '\0' && *p != '?' && *p != '#' && pos + 1u < cap; p++) {
		unsigned char c = (unsigned char)*p;
		if (c == '@') {
			pos = 0u;
			continue;
		}
		if (c > 0x20u && c < 0x7fu && c != '\\' && c != '"') {
			out[pos++] = (char)c;
		}
	}
	out[pos] = '\0';
	if (pos == 0u && cap > 5u) {
		memcpy(out, "other", 6u);
	}
}

static inline __attribute__((unused)) size_t
wf_ani_skip_http_status_line(const char *bytes, size_t hdr_block_len)
{
	size_t hpos = 0u;
	while (hpos + 1u < hdr_block_len && !(bytes[hpos] == '\r' && bytes[hpos + 1u] == '\n')) hpos++;
	if (hpos + 1u < hdr_block_len) return hpos + 2u;
	return hdr_block_len;
}

static inline __attribute__((unused)) bool
wf_ani_next_http_hdr_line(const char *bytes, size_t hdr_block_len, size_t *hpos_io,
    const char **line_out, size_t *len_out)
{
	if (bytes == NULL || hpos_io == NULL || line_out == NULL || len_out == NULL) return false;
	size_t hpos = *hpos_io;
	if (hpos >= hdr_block_len) return false;
	size_t ls = hpos;
	while (hpos + 1u < hdr_block_len && !(bytes[hpos] == '\r' && bytes[hpos + 1u] == '\n')) hpos++;
	size_t lend = (hpos + 1u < hdr_block_len) ? hpos : hdr_block_len;
	size_t llen = lend - ls;
	if (hpos + 1u < hdr_block_len) hpos += 2u;
	else hpos = hdr_block_len;
	*hpos_io = hpos;
	if (llen == 0u) return false;
	*line_out = bytes + ls;
	*len_out = llen;
	return true;
}

/* One HTTP/1.x response per connection. Distinguish absent length from
 * explicit zero and never publish a timed-out prefix as a complete reply. */
enum wf_reply_state { WF_INVALID, WF_INTERIM, WF_FIXED, WF_CHUNKED, WF_CLOSE };
static inline wf_reply_state
wf_reply_headers(const char *p, size_t end, bool head, size_t *length)
{
	long code = 0;
	*length = 0;
	if (end < 4 || !wf_ani_parse_http_status_line(p, end - 4, &code)) return WF_INVALID;
	if (code < 200) return code == 101 ? WF_INVALID : WF_INTERIM;
	if (head || code == 204 || code == 304) return WF_FIXED;
	bool cl = false, te = false;
	size_t pos = wf_ani_skip_http_status_line(p, end - 4), n;
	const char *line;
	while (wf_ani_next_http_hdr_line(p, end - 4, &pos, &line, &n)) {
		if (wf_ani_prefix_ci(line, n, "content-length:", 15)) cl = true;
		if (wf_ani_prefix_ci(line, n, "transfer-encoding:", 18)) {
			size_t i = 18;
			while (i < n && (line[i] == ' ' || line[i] == '\t')) i++;
			while (n > i && (line[n-1] == ' ' || line[n-1] == '\t')) n--;
			if (te || n-i != 7 || !wf_ani_prefix_ci(line+i, n-i, "chunked", 7)) return WF_INVALID;
			te = true;
		}
	}
	if (te) return cl ? WF_INVALID : WF_CHUNKED;
	if (!cl) return WF_CLOSE;
	return wf_ani_parse_content_length_limit(p, end, 1048576u, length, NULL) ? WF_FIXED : WF_INVALID;
}
/* END WF_ANISETTE_PURE_LOGIC */

static volatile sig_atomic_t g_stop = 0;
static volatile uint64_t g_ani_tmp_seq = 0ULL;

static void
handle_signal(int sig)
{
	(void)sig;
	g_stop = 1;
}

static int64_t
wf_ani_monotonic_ms(void)
{
	struct timespec ts;
	if (clock_gettime(CLOCK_MONOTONIC, &ts) == 0) {
		return (int64_t)ts.tv_sec * 1000LL + (int64_t)(ts.tv_nsec / 1000000L);
	}
	return (int64_t)time(NULL) * 1000LL;
}

static NSString *
wf_safe_nsstr(const char *s, NSString *fallback)
{
	if (s != NULL && s[0] != '\0') {
		NSString *ns = [NSString stringWithUTF8String:s];
		if (ns != nil) return ns;
	}
	return fallback != nil ? fallback : @"";
}

static std::string
wf_json_escape(const std::string &s)
{
	std::string out;
	out.reserve(s.size() + 8u);
	for (unsigned char c : s) {
		if (c == '"') out += "\\\"";
		else if (c == '\\') out += "\\\\";
		else if (c == '\n') out += "\\n";
		else if (c == '\r') out += "\\r";
		else if (c == '\t') out += "\\t";
		else if (c < 0x20u || c == 0x7fu) {
			char esc[8];
			snprintf(esc, sizeof(esc), "\\u%04x", (unsigned)c);
			out += esc;
		} else {
			out.push_back((char)c);
		}
	}
	return out;
}

static void
wf_set_socket_flags(int fd)
{
	if (fd < 0) return;
	(void)fcntl(fd, F_SETFD, FD_CLOEXEC);
#ifdef SO_NOSIGPIPE
	int one = 1;
	(void)setsockopt(fd, SOL_SOCKET, SO_NOSIGPIPE, &one, sizeof(one));
#endif
}

static std::string
iso_utc_now(void)
{
	time_t t = time(NULL);
	struct tm g;
	gmtime_r(&t, &g);
	char buf[32];
	strftime(buf, sizeof(buf), "%Y-%m-%dT%H:%M:%SZ", &g);
	return std::string(buf);
}

static std::string
bytes_to_hex(const uint8_t *data, size_t len, bool upper)
{
	const char *hd = upper ? "0123456789ABCDEF" : "0123456789abcdef";
	std::string out;
	out.reserve(len * 2u);
	for (size_t i = 0u; i < len; i++) {
		out.push_back(hd[data[i] >> 4]);
		out.push_back(hd[data[i] & 0x0fu]);
	}
	return out;
}

static bool
hex_to_bytes(const char *hex, uint8_t *out, size_t want_len)
{
	if (!hex || strlen(hex) != want_len * 2u) {
		return false;
	}
	for (size_t i = 0u; i < want_len; i++) {
		char pair[3] = { hex[i * 2u], hex[i * 2u + 1u], '\0' };
		char *end = NULL;
		unsigned v = (unsigned)strtoul(pair, &end, 16);
		if (end != pair + 2) {
			return false;
		}
		out[i] = (uint8_t)v;
	}
	return true;
}

static void
ensure_state_dirs(const std::string &state_dir)
{
	size_t sl = state_dir.rfind('/');
	if (sl != std::string::npos && sl > 0u) {
		std::string parent = state_dir.substr(0, sl);
		(void)mkdir(parent.c_str(), 0755);
	}
	(void)mkdir(WF_ANI_STATE_PARENT_DIR, 0755);
	(void)mkdir(state_dir.c_str(), 0700);
	struct stat st;
	if (lstat(state_dir.c_str(), &st) == 0 && !S_ISLNK(st.st_mode) && S_ISDIR(st.st_mode)) {
		(void)chmod(state_dir.c_str(), 0700);
	}
}

static bool
atomic_write_file(const std::string &path, const void *data, size_t len, mode_t mode)
{
	uint64_t seq = __atomic_fetch_add(&g_ani_tmp_seq, 1ULL, __ATOMIC_RELAXED) + 1ULL;
	char suffix[48];
	snprintf(suffix, sizeof(suffix), ".%ld.%llu.tmp", (long)getpid(), (unsigned long long)seq);
	std::string tmp = path + suffix;
	int fd = open(tmp.c_str(), O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC, mode);
	if (fd < 0) {
		return false;
	}
	const uint8_t *p = (const uint8_t *)data;
	size_t written = 0u;
	while (written < len) {
		ssize_t n = write(fd, p + written, len - written);
		if (n < 0 && errno == EINTR) continue;
		if (n <= 0) {
			close(fd);
			unlink(tmp.c_str());
			return false;
		}
		written += (size_t)n;
	}
	bool ok = (fchmod(fd, mode) == 0 && fsync(fd) == 0);
	if (close(fd) != 0) ok = false;
	if (!ok || rename(tmp.c_str(), path.c_str()) != 0) {
		unlink(tmp.c_str());
		return false;
	}
	return true;
}

static bool
read_whole_file(const std::string &path, std::vector<uint8_t> &out, size_t max_bytes)
{
	int fd = open(path.c_str(), O_RDONLY | O_NOFOLLOW | O_NONBLOCK | O_CLOEXEC);
	if (fd < 0) {
		return false;
	}
	struct stat st;
	if (fstat(fd, &st) != 0 || !S_ISREG(st.st_mode) || st.st_size <= 0 || (size_t)st.st_size > max_bytes) {
		close(fd);
		return false;
	}
	out.resize((size_t)st.st_size);
	size_t got = 0u;
	while (got < out.size()) {
		ssize_t n = read(fd, out.data() + got, out.size() - got);
		if (n < 0 && errno == EINTR) continue;
		if (n <= 0) {
			close(fd);
			out.clear();
			return false;
		}
		got += (size_t)n;
	}
	close(fd);
	return true;
}

/* ============================================================================
 * Multi-IPv4 Resilient DNS + SecureTransport HTTPS Client (Apple Root CA)
 * ============================================================================ */

static void
push_unique_ip(std::vector<struct in_addr> &out, struct in_addr a)
{
	if (a.s_addr == 0u || a.s_addr == htonl(INADDR_LOOPBACK)) {
		return;
	}
	for (const auto &ex : out) {
		if (ex.s_addr == a.s_addr) {
			return;
		}
	}
	out.push_back(a);
}

static void
udp_dns_a_all(const char *server_ip, const char *host, std::vector<struct in_addr> &out)
{
	if (server_ip == NULL || host == NULL || host[0] == '\0' || strlen(host) > 200u) return;
	int fd = socket(AF_INET, SOCK_DGRAM, 0);
	if (fd < 0) return;
	wf_set_socket_flags(fd);
	struct timeval tv = { 2, 0 };
	(void)setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
	struct sockaddr_in sa;
	memset(&sa, 0, sizeof(sa));
	sa.sin_family = AF_INET;
	sa.sin_port = htons(53);
	if (inet_pton(AF_INET, server_ip, &sa.sin_addr) != 1) {
		close(fd);
		return;
	}

	uint8_t pkt[256];
	memset(pkt, 0, sizeof(pkt));
	uint16_t qid = (uint16_t)(arc4random() & 0xffffu);
	pkt[0] = (uint8_t)(qid >> 8);
	pkt[1] = (uint8_t)(qid & 0xffu);
	pkt[2] = 0x01;
	pkt[5] = 0x01;
	size_t pos = 12u;
	const char *p = host;
	while (*p) {
		const char *dot = strchr(p, '.');
		size_t l = dot ? (size_t)(dot - p) : strlen(p);
		if (l == 0u || l > 63u || pos + 1u + l + 5u > sizeof(pkt)) {
			close(fd);
			return;
		}
		pkt[pos++] = (uint8_t)l;
		memcpy(pkt + pos, p, l);
		pos += l;
		if (!dot) break;
		p = dot + 1;
	}
	pkt[pos++] = 0u;
	pkt[pos++] = 0u; pkt[pos++] = 1u;
	pkt[pos++] = 0u; pkt[pos++] = 1u;

	if (sendto(fd, pkt, pos, 0, (struct sockaddr *)&sa, sizeof(sa)) != (ssize_t)pos) {
		close(fd);
		return;
	}
	int64_t dns_deadline = wf_ani_monotonic_ms() + 2000LL;
	ssize_t n = -1;
	uint8_t resp[512];
	while (!g_stop) {
		int64_t rem = dns_deadline - wf_ani_monotonic_ms();
		if (rem <= 0) break;
		int wait_ms = (rem < 250LL) ? (int)rem : 250;
		struct pollfd dpfd;
		dpfd.fd = fd;
		dpfd.events = POLLIN;
		dpfd.revents = 0;
		int pr = poll(&dpfd, 1, wait_ms);
		if (pr > 0 && (dpfd.revents & POLLIN) != 0) {
			n = recvfrom(fd, resp, sizeof(resp), 0, NULL, NULL);
			break;
		}
		if (pr < 0 && errno != EINTR) break;
	}
	close(fd);
	if (n < 12 || resp[0] != pkt[0] || resp[1] != pkt[1] || (resp[2] & 0x80u) == 0u) return;

	size_t rlen_total = (size_t)n;
	uint16_t qdcount = (uint16_t)((resp[4] << 8) | resp[5]);
	uint16_t ancount = (uint16_t)((resp[6] << 8) | resp[7]);
	size_t off = 12u;
	for (uint16_t q = 0u; q < qdcount; q++) {
		if (!wf_ani_skip_dns_name(resp, rlen_total, off, &off) || off + 4u > rlen_total) {
			return;
		}
		off += 4u;
	}
	for (uint16_t i = 0u; i < ancount && off < rlen_total; i++) {
		if (!wf_ani_skip_dns_name(resp, rlen_total, off, &off)) break;
		if (off + 10u > rlen_total) break;
		uint16_t rtype = (uint16_t)((resp[off] << 8) | resp[off + 1]);
		uint16_t rlen = (uint16_t)((resp[off + 8] << 8) | resp[off + 9]);
		off += 10u;
		if (rlen > rlen_total - off) break;
		if (rtype == 1u && rlen == 4u) {
			struct in_addr a;
			memcpy(&a.s_addr, resp + off, 4u);
			push_unique_ip(out, a);
		}
		off += rlen;
	}
}

typedef const void *(*wf_sc_create_t)(CFAllocatorRef, CFStringRef, void *, void *);
typedef CFPropertyListRef (*wf_sc_copy_t)(const void *, CFStringRef);

static pthread_once_t g_sc_once = PTHREAD_ONCE_INIT;
static wf_sc_create_t g_sc_create = NULL;
static wf_sc_copy_t g_sc_copy = NULL;

static void
wf_resolve_sc_once(void)
{
	void *sc = dlopen("/System/Library/Frameworks/SystemConfiguration.framework/SystemConfiguration",
	    RTLD_LAZY | RTLD_LOCAL);
	if (sc != NULL) {
		g_sc_create = (wf_sc_create_t)dlsym(sc, "SCDynamicStoreCreate");
		g_sc_copy = (wf_sc_copy_t)dlsym(sc, "SCDynamicStoreCopyValue");
	}
}

static std::vector<std::string>
discover_ipv4_dns_servers(void)
{
	std::vector<std::string> servers;
	auto add_v4 = [&](const char *s) {
		struct in_addr tmp;
		if (!s || inet_pton(AF_INET, s, &tmp) != 1) return;
		std::string ss(s);
		for (const auto &e : servers) {
			if (e == ss) return;
		}
		servers.push_back(ss);
	};

	(void)pthread_once(&g_sc_once, wf_resolve_sc_once);
	if (g_sc_create != NULL && g_sc_copy != NULL) {
		const void *store = g_sc_create(NULL, CFSTR("waffle_anisetted"), NULL, NULL);
		if (store) {
			CFPropertyListRef g4 = g_sc_copy(store, CFSTR("State:/Network/Global/IPv4"));
			if (g4 && CFGetTypeID(g4) == CFDictionaryGetTypeID()) {
				NSDictionary *d = (__bridge NSDictionary *)g4;
				NSString *router = d[@"Router"];
				if ([router isKindOfClass:[NSString class]]) add_v4(router.UTF8String);
			}
			if (g4) CFRelease(g4);

			CFPropertyListRef gd = g_sc_copy(store, CFSTR("State:/Network/Global/DNS"));
			if (gd && CFGetTypeID(gd) == CFDictionaryGetTypeID()) {
				NSDictionary *d = (__bridge NSDictionary *)gd;
				NSArray *addrs = d[@"ServerAddresses"];
				if ([addrs isKindOfClass:[NSArray class]]) {
					for (id item in addrs) {
						if ([item isKindOfClass:[NSString class]]) {
							add_v4([(NSString *)item UTF8String]);
						}
					}
				}
			}
			if (gd) CFRelease(gd);
			CFRelease(store);
		}
	}
	/* Multi-carrier / multi-edge public DNS supplements (mitigates dead ISP Apple edge IPs) */
	add_v4("223.5.5.5");
	add_v4("119.29.29.29");
	add_v4("1.1.1.1");
	return servers;
}

struct BadIpEntry {
	uint32_t addr;
	int64_t  until_ms;
};
static BadIpEntry g_bad_ips[16];
static pthread_mutex_t g_bad_ip_mu = PTHREAD_MUTEX_INITIALIZER;

static bool
is_bad_ip(struct in_addr a)
{
	int64_t now_ms = wf_ani_monotonic_ms();
	bool bad = false;
	pthread_mutex_lock(&g_bad_ip_mu);
	for (size_t i = 0u; i < sizeof(g_bad_ips) / sizeof(g_bad_ips[0]); i++) {
		if (g_bad_ips[i].addr == a.s_addr && g_bad_ips[i].until_ms > now_ms) {
			bad = true;
			break;
		}
	}
	pthread_mutex_unlock(&g_bad_ip_mu);
	return bad;
}

static void
mark_bad_ip(struct in_addr a)
{
	int64_t now_ms = wf_ani_monotonic_ms();
	pthread_mutex_lock(&g_bad_ip_mu);
	size_t slot = 0u;
	int64_t oldest_until = INT64_MAX;
	for (size_t i = 0u; i < sizeof(g_bad_ips) / sizeof(g_bad_ips[0]); i++) {
		if (g_bad_ips[i].addr == a.s_addr || g_bad_ips[i].until_ms <= now_ms) {
			slot = i;
			break;
		}
		if (g_bad_ips[i].until_ms < oldest_until) {
			oldest_until = g_bad_ips[i].until_ms;
			slot = i;
		}
	}
	g_bad_ips[slot].addr = a.s_addr;
	g_bad_ips[slot].until_ms = now_ms + 600000LL;
	pthread_mutex_unlock(&g_bad_ip_mu);
}

static int
connect_nonblock_ms(struct in_addr addr, uint16_t port, int timeout_ms)
{
	int fd = socket(AF_INET, SOCK_STREAM, 0);
	if (fd < 0) return -1;
	wf_set_socket_flags(fd);
	int fl = fcntl(fd, F_GETFL, 0);
	if (fl < 0 || fcntl(fd, F_SETFL, fl | O_NONBLOCK) != 0) {
		close(fd);
		return -1;
	}
	struct sockaddr_in sin;
	memset(&sin, 0, sizeof(sin));
	sin.sin_family = AF_INET;
	sin.sin_port = htons(port);
	sin.sin_addr = addr;

	int rc = connect(fd, (struct sockaddr *)&sin, sizeof(sin));
	if (rc != 0 && errno != EINPROGRESS) {
		close(fd);
		return -1;
	}
	if (rc != 0) {
		int64_t deadline = wf_ani_monotonic_ms() + (int64_t)timeout_ms;
		for (;;) {
			if (g_stop) {
				close(fd);
				return -1;
			}
			int64_t rem = deadline - wf_ani_monotonic_ms();
			if (rem <= 0) {
				close(fd);
				return -1;
			}
			int slice = (rem < 250LL) ? (int)rem : 250;
			struct pollfd pfd;
			pfd.fd = fd;
			pfd.events = POLLOUT;
			pfd.revents = 0;
			int pr = poll(&pfd, 1, slice);
			if (pr < 0 && errno == EINTR) continue;
			if (pr == 0) continue;
			if (pr < 0) {
				close(fd);
				return -1;
			}
			break;
		}
		int so_err = 0;
		socklen_t elen = sizeof(so_err);
		if (getsockopt(fd, SOL_SOCKET, SO_ERROR, &so_err, &elen) != 0 || so_err != 0) {
			close(fd);
			return -1;
		}
	}
	(void)fcntl(fd, F_SETFL, fl);
	struct timeval tv_rcv = { 15, 0 };
	struct timeval tv_snd = { 10, 0 };
	(void)setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv_rcv, sizeof(tv_rcv));
	(void)setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv_snd, sizeof(tv_snd));
	return fd;
}

#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wdeprecated-declarations"
static OSStatus
st_read(SSLConnectionRef conn, void *data, size_t *len)
{
	int fd = *(const int *)conn;
	size_t want = *len, got = 0u;
	while (got < want) {
		ssize_t n = recv(fd, (uint8_t *)data + got, want - got, 0);
		if (n > 0) got += (size_t)n;
		else if (n == 0) { *len = got; return errSSLClosedGraceful; }
		else if (errno == EINTR) continue;
		else if (errno == EAGAIN || errno == EWOULDBLOCK) {
			/* Socket is blocking with SO_RCVTIMEO: EAGAIN means hard read timeout, never spin. */
			*len = got;
			return got > 0u ? (OSStatus)noErr : (OSStatus)errSSLClosedAbort;
		}
		else { *len = got; return errSSLClosedAbort; }
	}
	*len = got;
	return noErr;
}

static OSStatus
st_write(SSLConnectionRef conn, const void *data, size_t *len)
{
	int fd = *(const int *)conn;
	size_t want = *len, sent = 0u;
	while (sent < want) {
		ssize_t n = send(fd, (const uint8_t *)data + sent, want - sent, 0);
		if (n > 0) sent += (size_t)n;
		else if (n < 0 && errno == EINTR) continue;
		else { *len = sent; return errSSLClosedAbort; }
	}
	*len = sent;
	return noErr;
}

/* Keep only verified endpoints, never account or request data. Each
 * connection still negotiates TLS and evaluates trust for the original name. */
struct WfEdge {
	char host[128];
	struct in_addr addr;
	int64_t until;
};
static WfEdge g_edges[16];
static pthread_mutex_t g_edge_mu = PTHREAD_MUTEX_INITIALIZER;

static bool
wf_edge_lookup(const char *host, struct in_addr *addr)
{
	bool found = false;
	int64_t now = wf_ani_monotonic_ms();
	pthread_mutex_lock(&g_edge_mu);
	for (const auto &e : g_edges) {
		if (e.until > now && strcmp(e.host, host) == 0) {
			*addr = e.addr;
			found = true;
			break;
		}
	}
	pthread_mutex_unlock(&g_edge_mu);
	return found && !is_bad_ip(*addr);
}

static void
wf_edge_remember(const char *host, struct in_addr addr)
{
	if (strlen(host) >= sizeof(g_edges[0].host)) return;
	pthread_mutex_lock(&g_edge_mu);
	WfEdge *slot = &g_edges[0];
	for (auto &e : g_edges) {
		if (strcmp(e.host, host) == 0) { slot = &e; break; }
		if (e.until < slot->until) slot = &e;
	}
	strlcpy(slot->host, host, sizeof(slot->host));
	slot->addr = addr;
	slot->until = wf_ani_monotonic_ms() + 300000LL;
	pthread_mutex_unlock(&g_edge_mu);
}

static NSData *
https_apple_ipv4_ex(NSString *method, NSString *urlStr, NSDictionary *hdrs, NSData *body,
    long *statusOut, NSDictionary *__autoreleasing *respHdrsOut,
    NSArray<NSString *> *__autoreleasing *setCookiesOut = NULL)
{
	if (statusOut) *statusOut = 0;
	if (respHdrsOut) *respHdrsOut = nil;
	if (setCookiesOut) *setCookiesOut = nil;
	NSURL *u = [NSURL URLWithString:urlStr];
	NSString *host = u.host;
	if (!host.length) return nil;
	/* Strict Apple/iCloud/CDN endpoint guard (includes mzstatic/cdn-apple for SAP certs) */
	NSString *hostLower = host.lowercaseString;
	if (![hostLower hasSuffix:@".apple.com"] && ![hostLower hasSuffix:@".icloud.com"] &&
	    ![hostLower hasSuffix:@".icloud.com.cn"] && ![hostLower hasSuffix:@".mzstatic.com"] &&
	    ![hostLower hasSuffix:@".cdn-apple.com"] && ![hostLower hasSuffix:@".apple-cloudkit.com"]) {
		fprintf(stderr, "[waffle_anisetted] REFUSE non-apple host: %s\n", host.UTF8String);
		return nil;
	}
	NSURLComponents *components = [NSURLComponents componentsWithURL:u resolvingAgainstBaseURL:NO];
	if (!components) return nil;
	NSString *path = components.percentEncodedPath.length ? components.percentEncodedPath : @"/";
	if (components.percentEncodedQuery != nil)
		path = [path stringByAppendingFormat:@"?%@", components.percentEncodedQuery];

	std::vector<struct in_addr> ips;
	struct in_addr cached = {};
	bool have_cached = wf_edge_lookup(host.UTF8String, &cached);
	if (have_cached) ips.push_back(cached);
	/* A failed cache hit falls through to fresh DNS before any HTTP bytes
	 * are written. No replay of a partially sent POST. */
	auto resolve = [&]() -> bool {
		auto servers = discover_ipv4_dns_servers();
		for (const auto &srv : servers) {
			if (g_stop) return false;
			udp_dns_a_all(srv.c_str(), host.UTF8String, ips);
			size_t good = 0u;
			for (const auto &ip : ips) {
				if (!is_bad_ip(ip)) good++;
			}
			if (good >= 2u) break;
		}
		if (g_stop) return false;
		if (ips.empty()) {
			struct addrinfo hints, *res = NULL;
			memset(&hints, 0, sizeof(hints));
			hints.ai_family = AF_INET;
			hints.ai_socktype = SOCK_STREAM;
			if (getaddrinfo(host.UTF8String, "443", &hints, &res) == 0 && res) {
				for (struct addrinfo *p = res; p; p = p->ai_next) {
					push_unique_ip(ips, ((struct sockaddr_in *)p->ai_addr)->sin_addr);
				}
				freeaddrinfo(res);
			}
		}
		return !g_stop;
	};

	int fd = -1;
	SSLContextRef ssl = NULL;
	char ipbuf[64] = "";
	int tls_attempts = 0;
	/* Pass 1: try non-blacklisted IPs first (1.8s fast failover + TLS handshake failover);
	 * Pass 2: fallback to blacklisted IPs if all failed. */
	for (int pass = have_cached ? -1 : 0; pass < 2 && ssl == NULL && !g_stop; pass++) {
		if (pass == 0) {
			ips.clear();
			if (!resolve()) return nil;
		}
		for (const auto &ip : ips) {
			if (g_stop || tls_attempts >= 4) break;
			bool bad = is_bad_ip(ip);
			if ((pass == 0 && bad) || (pass == 1 && !bad)) continue;
			inet_ntop(AF_INET, &ip, ipbuf, sizeof(ipbuf));
			int cand_fd = connect_nonblock_ms(ip, 443, 1800);
			if (cand_fd < 0) {
				if (pass <= 0) mark_bad_ip(ip);
				continue;
			}
			tls_attempts++;
			SSLContextRef cand_ssl = SSLCreateContext(NULL, kSSLClientSide, kSSLStreamType);
			if (!cand_ssl) {
				close(cand_fd);
				continue;
			}
			fd = cand_fd;
			SSLSetIOFuncs(cand_ssl, st_read, st_write);
			SSLSetConnection(cand_ssl, &fd);
			SSLSetPeerDomainName(cand_ssl, host.UTF8String, strlen(host.UTF8String));
			OSStatus hs = SSLHandshake(cand_ssl);
			if (hs != noErr) {
				fprintf(stderr, "[waffle_anisetted] TLS handshake %s (%s) err=%d\n", host.UTF8String, ipbuf, (int)hs);
				CFRelease(cand_ssl);
				close(fd);
				fd = -1;
				if (pass <= 0) mark_bad_ip(ip);
				continue;
			}
			/* Explicit Apple Root CA / system trust verification via SecTrustEvaluateWithError */
			SecTrustRef peerTrust = NULL;
			OSStatus ptSt = SSLCopyPeerTrust(cand_ssl, &peerTrust);
			bool trustOk = false;
			if (ptSt == noErr && peerTrust != NULL) {
				CFErrorRef trustErr = NULL;
				trustOk = SecTrustEvaluateWithError(peerTrust, &trustErr);
				if (trustErr != NULL) CFRelease(trustErr);
				CFRelease(peerTrust);
			}
			if (!trustOk) {
				fprintf(stderr, "[waffle_anisetted] TLS SecTrustEvaluateWithError failed for %s (%s)\n",
				    host.UTF8String, ipbuf);
				SSLClose(cand_ssl);
				CFRelease(cand_ssl);
				close(fd);
				fd = -1;
				if (pass <= 0) mark_bad_ip(ip);
				continue;
			}
			if (pass >= 0) wf_edge_remember(host.UTF8String, ip);
			ssl = cand_ssl;
			break;
		}
	}
	if (fd < 0 || ssl == NULL) {
		fprintf(stderr, "[waffle_anisetted] connect/TLS failed for %s (%zu candidates)\n", host.UTF8String, ips.size());
		return nil;
	}

	NSMutableString *req = [NSMutableString stringWithFormat:@"%@ %@ HTTP/1.1\r\nHost: %@\r\nConnection: close\r\nAccept-Encoding: identity\r\n", method, path, host];
	bool has_ua = false;
	for (id kObj in hdrs) {
		if (![kObj isKindOfClass:[NSString class]]) continue;
		NSString *k = (NSString *)kObj;
		id vObj = hdrs[k];
		if (![vObj isKindOfClass:[NSString class]]) continue;
		NSString *v = (NSString *)vObj;
		if ([k caseInsensitiveCompare:@"Host"] == NSOrderedSame ||
		    [k caseInsensitiveCompare:@"Content-Length"] == NSOrderedSame ||
		    [k caseInsensitiveCompare:@"Connection"] == NSOrderedSame ||
		    [k caseInsensitiveCompare:@"Accept-Encoding"] == NSOrderedSame ||
		    [k caseInsensitiveCompare:@"Expect"] == NSOrderedSame ||
		    [k caseInsensitiveCompare:@"Transfer-Encoding"] == NSOrderedSame) {
			continue;
		}
		if ([k caseInsensitiveCompare:@"User-Agent"] == NSOrderedSame) {
			has_ua = true;
		}
		const char *kc = k.UTF8String;
		const char *vc = v.UTF8String;
		if (kc == NULL || vc == NULL ||
		    !wf_ani_http_header_safe(kc, strlen(kc), true) ||
		    !wf_ani_http_header_safe(vc, strlen(vc), false)) {
			continue;
		}
		[req appendFormat:@"%@: %@\r\n", k, v];
	}
	if (!has_ua) {
		[req appendFormat:@"User-Agent: %@\r\n", @WF_ANI_PROV_USER_AGENT];
	}
	if (body != nil && body.length > 0) {
		[req appendFormat:@"Content-Length: %lu\r\n", (unsigned long)body.length];
	} else if ([method isEqualToString:@"POST"] || [method isEqualToString:@"PUT"]) {
		[req appendString:@"Content-Length: 0\r\n"];
	}
	[req appendString:@"\r\n"];

	NSData *reqHdr = [req dataUsingEncoding:NSUTF8StringEncoding];
	size_t processed = 0u;
	if (!reqHdr.length || SSLWrite(ssl, reqHdr.bytes, reqHdr.length, &processed) != noErr) {
		SSLClose(ssl); CFRelease(ssl); close(fd); return nil;
	}
	if (body.length > 0) {
		const uint8_t *bp = (const uint8_t *)body.bytes;
		size_t brem = body.length;
		while (brem > 0u) {
			size_t wrote = 0u;
			if (SSLWrite(ssl, bp, brem, &wrote) != noErr || wrote == 0u) {
				SSLClose(ssl); CFRelease(ssl); close(fd); return nil;
			}
			bp += wrote;
			brem -= wrote;
		}
	}

	NSMutableData *raw = [NSMutableData data];
	uint8_t buf[4096];
	int64_t read_deadline = wf_ani_monotonic_ms() + 20000LL;
	size_t end = 0, length = 0;
	wf_reply_state framing = WF_INVALID;
	bool complete = false;
	bool head = [method isEqualToString:@"HEAD"];
	while (!g_stop && wf_ani_monotonic_ms() < read_deadline) {
		size_t n = 0;
		OSStatus r = SSLRead(ssl, buf, sizeof(buf), &n);
		if (raw.length + n > 4194304u) break;
		if (n) [raw appendBytes:buf length:n];
		while (!end && wf_ani_find_hdr_end((const char *)raw.bytes, raw.length, &end)) {
			framing = wf_reply_headers((const char *)raw.bytes, end, head, &length);
			if (framing != WF_INTERIM) break;
			[raw replaceBytesInRange:NSMakeRange(0, end) withBytes:NULL length:0];
			end = 0;
		}
		if (end && framing == WF_INVALID) break;
		if (!end && raw.length > 65536u) break;
		if (framing == WF_FIXED && raw.length >= end + length) {
			complete = raw.length == end + length;
			break;
		}
		if (framing == WF_CHUNKED && raw.length >= end + 5 &&
		    !memcmp((const char *)raw.bytes + raw.length - 4, "\r\n\r\n", 4)) {
			size_t decoded = 0;
			std::vector<uint8_t> scratch(raw.length - end);
			complete = wf_ani_decode_chunked_bounds((const uint8_t *)raw.bytes + end,
			    raw.length - end, scratch.data(), scratch.size(), &decoded);
			if (complete) break;
		}
		if (r == errSSLClosedGraceful) {
			complete = framing == WF_CLOSE;
			break;
		}
		if (r != noErr && r != errSSLWouldBlock) break;
		if (!n) usleep(1000);
	}
	SSLClose(ssl);
	CFRelease(ssl);
	close(fd);

	if (!complete) return nil;
	const char *bytes = (const char *)raw.bytes;
	size_t len = raw.length;
	size_t hdr_end = 0u;
	if (!wf_ani_find_hdr_end(bytes, len, &hdr_end) || hdr_end < 4u) return nil;
	const char *sep = bytes + (hdr_end - 4u);
	size_t hdr_block_len = (size_t)(sep - bytes);
	long code = 0;
	if (!wf_ani_parse_http_status_line(bytes, hdr_block_len, &code)) return nil;
	if (statusOut) *statusOut = code;

	bool is_chunked = false;
	NSMutableDictionary<NSString *, NSString *> *parsedHdrs = respHdrsOut != NULL
	    ? [NSMutableDictionary dictionaryWithCapacity:12] : nil;
	NSMutableArray<NSString *> *setCookies = setCookiesOut != NULL
	    ? [NSMutableArray arrayWithCapacity:4] : nil;
	/* Skip status line */
	size_t hpos = wf_ani_skip_http_status_line(bytes, hdr_block_len);
	const char *line = NULL;
	size_t llen = 0u;
	while (wf_ani_next_http_hdr_line(bytes, hdr_block_len, &hpos, &line, &llen)) {
		const char *colon = (const char *)memchr(line, ':', llen);
		if (colon == NULL || colon == line) continue;
		size_t klen = (size_t)(colon - line);
		const char *vstart = colon + 1;
		size_t vlen = llen - klen - 1u;
		while (vlen > 0u && (*vstart == ' ' || *vstart == '\t')) { vstart++; vlen--; }
		while (vlen > 0u && (vstart[vlen - 1u] == ' ' || vstart[vlen - 1u] == '\t')) vlen--;
		if (klen == 17u && wf_ani_prefix_ci(line, klen, "transfer-encoding", 17u)) {
			if (vlen >= 7u && wf_ani_prefix_ci(vstart, vlen, "chunked", 7u)) {
				is_chunked = true;
			}
			continue;
		}
		if (klen == 10u && wf_ani_prefix_ci(line, klen, "set-cookie", 10u)) {
			if (setCookies != nil) {
				NSString *cv = [[NSString alloc] initWithBytes:vstart length:vlen encoding:NSISOLatin1StringEncoding];
				if (cv.length > 0) {
					[setCookies addObject:cv];
				}
			}
			continue;
		}
		if (parsedHdrs != nil) {
			if ((klen == 10u && wf_ani_prefix_ci(line, klen, "connection", 10u)) ||
			    (klen == 14u && wf_ani_prefix_ci(line, klen, "content-length", 14u))) {
				continue;
			}
			NSString *hk = [[NSString alloc] initWithBytes:line length:klen encoding:NSISOLatin1StringEncoding];
			NSString *hv = [[NSString alloc] initWithBytes:vstart length:vlen encoding:NSISOLatin1StringEncoding];
			if (hk.length > 0 && hv != nil) {
				NSString *existing = parsedHdrs[hk];
				if (existing != nil) {
					parsedHdrs[hk] = [NSString stringWithFormat:@"%@, %@", existing, hv];
				} else {
					parsedHdrs[hk] = hv;
				}
			}
		}
	}

	const uint8_t *bptr = (const uint8_t *)(sep + 4);
	size_t blen = len - hdr_end;
	NSData *outBody = nil;
	if (is_chunked && framing == WF_CHUNKED) {
		std::vector<uint8_t> unchunked(blen > 0u ? blen : 1u);
		size_t out_len = 0u;
		if (!wf_ani_decode_chunked_bounds(bptr, blen, unchunked.data(), unchunked.size(), &out_len)) {
			return nil;
		}
		outBody = [NSData dataWithBytes:unchunked.data() length:out_len];
	} else {
		outBody = [NSData dataWithBytes:bptr length:blen];
	}
	if (respHdrsOut != NULL) {
		if (!head && code != 204 && code != 304)
			parsedHdrs[@"Content-Length"] = @(outBody.length).stringValue;
		*respHdrsOut = [parsedHdrs copy];
	}
	if (setCookiesOut != NULL) {
		*setCookiesOut = [setCookies copy];
	}
	return outBody;
}

static NSString *
wf_local_timezone_name(void)
{
	NSString *tz = [NSTimeZone localTimeZone].name;
	if (tz.length == 0) tz = [NSTimeZone localTimeZone].abbreviation;
	return tz.length > 0 ? tz : @"UTC";
}

static NSString *
wf_current_locale_id(void)
{
	NSDictionary *prefs = [NSDictionary dictionaryWithContentsOfFile:
	    @"/private/var/mobile/Library/Preferences/.GlobalPreferences.plist"];
	id val = [prefs isKindOfClass:[NSDictionary class]] ? prefs[@"AppleLocale"] : nil;
	if ([val isKindOfClass:[NSString class]] && [(NSString *)val length] > 0) {
		NSString *s = (NSString *)val;
		NSRange at = [s rangeOfString:@"@"];
		if (at.location != NSNotFound && at.location > 0) {
			s = [s substringToIndex:at.location];
		}
		if (s.length > 0) return s;
	}
	NSString *loc = [NSLocale currentLocale].localeIdentifier;
	return loc.length > 0 ? loc : @"en_US";
}

static NSData *
https_apple_ipv4(NSString *method, NSString *urlStr, NSDictionary *hdrs, NSData *body, long *statusOut)
{
	return https_apple_ipv4_ex(method, urlStr, hdrs, body, statusOut, NULL, NULL);
}
#pragma clang diagnostic pop

#include "waffle_anisetted_store.inc"

/* ============================================================================
 * Persistent Clean-Room ADI State Manager (Stage A: GSA + Store V1.5 + MD V1
 * + Store SAP-200 Mescal + Apple Configurator)
 * ============================================================================ */

struct AnisetteState {
	pthread_mutex_t mu = PTHREAD_MUTEX_INITIALIZER;
	std::string state_dir = WF_ANI_DEFAULT_STATE_DIR;
	apple_auth::HardwareId hw{};
	std::string device_id;
	std::string local_user_hash;
	std::string store_guid;
	std::string serial_no;
	std::string routing_info = WF_ANI_DEFAULT_RINFO;
	int gsa_header_version = 0;
	std::unique_ptr<apple_auth::Profile> profile;
	std::unique_ptr<apple_auth::Profile> store_profile;
	std::unordered_map<uint64_t, std::unique_ptr<apple_auth::Profile>> md_profiles;
#if WF_ANI_HAS_KBSYNC
	std::unique_ptr<apple_auth::SapSession> sap;
	std::unique_ptr<apple_auth::SapSession> cfg_sap;
#endif
	WfConfiguratorSession cfg_session;
	std::chrono::steady_clock::time_point cfg_signed_in_at{};
	std::atomic<int> cfg_auth_running{0};
	uint64_t sap_hits = 0;
	uint64_t cfg_hits = 0;
	wf_prov_slot_meta_t prov_meta[WF_ANI_MAX_PROV_SESSIONS] = {};
	std::unique_ptr<apple_auth::ProvisioningSession> prov_sessions[WF_ANI_MAX_PROV_SESSIONS];
	uint32_t next_prov_sid = 1u;
	wf_ani_backoff_t gsa_backoff = { 0u, 0LL };
	wf_ani_backoff_t store_backoff = { 0u, 0LL };
	int64_t last_gsa_prov_ms = 0LL;

	std::string meta_path(void) const { return state_dir + "/state.json"; }
	std::string shared_identity_path(void) const {
		if (state_dir == WF_ANI_DEFAULT_STATE_DIR) {
			return std::string(WF_ANI_STATE_PARENT_DIR) + "/identity.json";
		}
		return state_dir + "/identity.json";
	}
	std::string configurator_session_path(void) const {
		if (state_dir == WF_ANI_DEFAULT_STATE_DIR) {
			return std::string(WF_ANI_STATE_PARENT_DIR) + "/configurator_session.json";
		}
		return state_dir + "/configurator_session.json";
	}
	std::string prof_path(void) const { return state_dir + "/profile.bin"; }
	std::string store_prof_path(void) const { return state_dir + "/store_profile.bin"; }
	std::string md_prof_path(uint64_t dsid) const {
		char buf[128];
		snprintf(buf, sizeof(buf), "/md_%llu.bin", (unsigned long long)dsid);
		return state_dir + std::string(buf);
	}

	void sweep_prov_locked(int64_t now) {
		for (size_t i = 0u; i < WF_ANI_MAX_PROV_SESSIONS; i++) {
			if (wf_prov_slot_is_expired(&prov_meta[i], now)) {
				prov_meta[i].active = false;
				prov_meta[i].session_id = 0u;
				prov_meta[i].dsid = 0ULL;
				prov_sessions[i].reset();
			}
		}
	}

	void ensure_identity_locked(void) {
		if (device_id.empty() || local_user_hash.empty()) {
			arc4random_buf(hw.data(), hw.size());
			uint8_t lu_raw[32];
			arc4random_buf(lu_raw, sizeof(lu_raw));
			local_user_hash = bytes_to_hex(lu_raw, sizeof(lu_raw), true);
			device_id = [[[NSUUID UUID] UUIDString] UTF8String];
			routing_info = WF_ANI_DEFAULT_RINFO;
			gsa_header_version = WF_ANI_GSA_HEADER_VER;
		}
		if (store_guid.empty()) {
			uint8_t g_raw[6];
			arc4random_buf(g_raw, sizeof(g_raw));
			store_guid = bytes_to_hex(g_raw, sizeof(g_raw), true);
		}
		if (serial_no.empty() || !wf_ani_is_valid_serial(serial_no.c_str(), serial_no.size())) {
			uint8_t s_raw[9];
			arc4random_buf(s_raw, sizeof(s_raw));
			char s_buf[13];
			wf_ani_format_serial_from_bytes(s_raw, s_buf);
			serial_no.assign(s_buf, 12u);
		}
		if (gsa_header_version < WF_ANI_GSA_HEADER_VER) {
			gsa_header_version = WF_ANI_GSA_HEADER_VER;
		}
	}

	bool save_meta_locked(void) const {
		std::string hw_hex = bytes_to_hex(hw.data(), hw.size(), false);
		NSDictionary *d = @{
			@"hw_hex": wf_safe_nsstr(hw_hex.c_str(), @""),
			@"device_id": wf_safe_nsstr(device_id.c_str(), @""),
			@"local_user_hash": wf_safe_nsstr(local_user_hash.c_str(), @""),
			@"store_guid": wf_safe_nsstr(store_guid.c_str(), @""),
			@"serial_no": wf_safe_nsstr(serial_no.c_str(), @""),
			@"rinfo": wf_safe_nsstr(routing_info.c_str(), @WF_ANI_DEFAULT_RINFO),
			@"gsa_header_version": @(gsa_header_version),
		};
		NSData *json = [NSJSONSerialization dataWithJSONObject:d options:0 error:nil];
		if (!json.length) return false;
		bool ok = atomic_write_file(meta_path(), json.bytes, json.length, 0600);
		/* Mirror canonical identity to shared /private/var/waffle_anisetted/identity.json
		 * so waffle_nacd and waffle_authcompat share the exact same device_id/hw/store_guid. */
		NSDictionary *shared = @{
			@"schema_version": @(2),
			@"gsa_header_version": @(gsa_header_version),
			@"device_id": wf_safe_nsstr(device_id.c_str(), @""),
			@"hardware_hex": wf_safe_nsstr(hw_hex.c_str(), @""),
			@"local_user_hash": wf_safe_nsstr(local_user_hash.c_str(), @""),
			@"store_guid": wf_safe_nsstr(store_guid.c_str(), @""),
			@"routing_info": wf_safe_nsstr(routing_info.c_str(), @WF_ANI_DEFAULT_RINFO),
		};
		NSData *sjson = [NSJSONSerialization dataWithJSONObject:shared options:0 error:nil];
		if (sjson.length) {
			(void)atomic_write_file(shared_identity_path(), sjson.bytes, sjson.length, 0644);
		}
		return ok;
	}

	void load_configurator_session_locked(void) {
		std::vector<uint8_t> raw;
		if (!read_whole_file(configurator_session_path(), raw, 65536u)) return;
		id obj = [NSJSONSerialization JSONObjectWithData:[NSData dataWithBytes:raw.data() length:raw.size()] options:0 error:nil];
		if (![obj isKindOfClass:[NSDictionary class]]) return;
		NSDictionary *j = (NSDictionary *)obj;
		std::string g = wf_plist_scalar_str(j[@"guid"]);
		std::string dsid = wf_plist_scalar_str(j[@"dsid"]);
		std::string tok = wf_plist_scalar_str(j[@"password_token"]);
		if (g != store_guid || dsid.empty() || tok.empty()) return;
		cfg_session.guid = g;
		cfg_session.dsid = dsid;
		cfg_session.password_token = tok;
		cfg_session.pod = wf_plist_scalar_str(j[@"pod"]);
		cfg_session.storefront = wf_plist_scalar_str(j[@"storefront"]);
		cfg_session.cookies.clear();
		if ([j[@"cookies"] isKindOfClass:[NSDictionary class]]) {
			NSDictionary *ck = (NSDictionary *)j[@"cookies"];
			for (id k in ck) {
				if ([k isKindOfClass:[NSString class]] && [ck[k] isKindOfClass:[NSString class]]) {
					cfg_session.cookies[[(NSString *)k UTF8String]] = [(NSString *)ck[k] UTF8String];
				}
			}
		}
		fprintf(stderr, "[waffle_anisetted] loaded saved Configurator session dsid=%s cookies=%zu\n",
		    cfg_session.dsid.c_str(), cfg_session.cookies.size());
	}

	void save_configurator_session_locked(void) const {
		NSMutableDictionary *ck = [NSMutableDictionary dictionaryWithCapacity:cfg_session.cookies.size()];
		for (const auto &kv : cfg_session.cookies) {
			ck[wf_safe_nsstr(kv.first.c_str(), @"")] = wf_safe_nsstr(kv.second.c_str(), @"");
		}
		NSDictionary *j = @{
			@"guid": wf_safe_nsstr(cfg_session.guid.c_str(), @""),
			@"dsid": wf_safe_nsstr(cfg_session.dsid.c_str(), @""),
			@"password_token": wf_safe_nsstr(cfg_session.password_token.c_str(), @""),
			@"pod": wf_safe_nsstr(cfg_session.pod.c_str(), @""),
			@"storefront": wf_safe_nsstr(cfg_session.storefront.c_str(), @""),
			@"cookies": ck,
		};
		NSData *d = [NSJSONSerialization dataWithJSONObject:j options:0 error:nil];
		if (d.length) {
			(void)atomic_write_file(configurator_session_path(), d.bytes, d.length, 0600);
		}
	}

	void load_from_disk_locked(void) {
		std::vector<uint8_t> mb;
		bool loaded_meta = read_whole_file(meta_path(), mb, 16384u);
		if (!loaded_meta) {
			loaded_meta = read_whole_file(shared_identity_path(), mb, 16384u);
		}
		if (!loaded_meta) {
			return;
		}
		id obj = [NSJSONSerialization JSONObjectWithData:[NSData dataWithBytes:mb.data() length:mb.size()] options:0 error:nil];
		if (![obj isKindOfClass:[NSDictionary class]]) return;
		NSDictionary *d = (NSDictionary *)obj;
		NSString *hwHex = [d[@"hw_hex"] isKindOfClass:[NSString class]] ? d[@"hw_hex"] : d[@"hardware_hex"];
		NSString *devId = d[@"device_id"];
		NSString *lu = d[@"local_user_hash"];
		NSString *sg = d[@"store_guid"];
		NSString *sn = d[@"serial_no"];
		NSString *ri = [d[@"rinfo"] isKindOfClass:[NSString class]] ? d[@"rinfo"] : d[@"routing_info"];
		NSNumber *gv = [d[@"gsa_header_version"] isKindOfClass:[NSNumber class]] ? d[@"gsa_header_version"] : nil;
		if (![hwHex isKindOfClass:[NSString class]] || ![devId isKindOfClass:[NSString class]] ||
		    ![lu isKindOfClass:[NSString class]]) {
			return;
		}
		apple_auth::HardwareId parsed_hw{};
		if (!hex_to_bytes(hwHex.UTF8String, parsed_hw.data(), parsed_hw.size())) return;
		hw = parsed_hw;
		device_id = devId.UTF8String;
		local_user_hash = lu.UTF8String;
		if ([sg isKindOfClass:[NSString class]] && sg.length > 0) {
			store_guid = sg.UTF8String;
		}
		if ([sn isKindOfClass:[NSString class]] && sn.UTF8String != NULL &&
		    wf_ani_is_valid_serial(sn.UTF8String, strlen(sn.UTF8String))) {
			serial_no = sn.UTF8String;
		}
		if ([ri isKindOfClass:[NSString class]] && ri.length > 0) {
			routing_info = ri.UTF8String;
		}
		int prev_gsa_ver = gv ? gv.intValue : 0;
		bool need_save = false;
		if (serial_no.empty() || store_guid.empty()) {
			ensure_state_dirs(state_dir);
			ensure_identity_locked();
			need_save = true;
		}
		if (prev_gsa_ver < WF_ANI_GSA_HEADER_VER) {
			/* Upgrade from legacy Setup GSA headers -> Xcode GSA headers (v2):
			 * drop only stale GSA profile.bin so GsService2 accepts fresh OTPs,
			 * preserving device_id, hw, store_guid, Store AMD, MD & Configurator. */
			if (unlink(prof_path().c_str()) == 0) {
				fprintf(stderr, "[waffle_anisetted] invalidated legacy GSA profile (hdr_ver=%d -> %d)\n",
				    prev_gsa_ver, WF_ANI_GSA_HEADER_VER);
			}
			routing_info = WF_ANI_DEFAULT_RINFO;
			gsa_header_version = WF_ANI_GSA_HEADER_VER;
			need_save = true;
		} else {
			gsa_header_version = prev_gsa_ver;
		}
		if (need_save) {
			ensure_state_dirs(state_dir);
			(void)save_meta_locked();
		} else {
			/* Ensure shared identity.json stays mirrored for nacd/authcompat. */
			struct stat sst{};
			if (stat(shared_identity_path().c_str(), &sst) != 0) {
				ensure_state_dirs(state_dir);
				(void)save_meta_locked();
			}
		}

		std::vector<uint8_t> pb;
		if (read_whole_file(prof_path(), pb, 65536u)) {
			try {
				auto p = apple_auth::Profile::import_file(
				    apple_auth::ByteView(pb.data(), pb.size()), hw, WF_ANI_PROFILE_NAME);
				profile = std::make_unique<apple_auth::Profile>(std::move(p));
				last_gsa_prov_ms = wf_ani_monotonic_ms();
				fprintf(stderr, "[waffle_anisetted] loaded persisted ADI profile (%zu B, rinfo=%s)\n",
				    pb.size(), routing_info.c_str());
			} catch (const std::exception &e) {
				fprintf(stderr, "[waffle_anisetted] persisted profile invalid (%s), will re-provision on demand\n", e.what());
				profile.reset();
			}
		}

		std::vector<uint8_t> spb;
		if (read_whole_file(store_prof_path(), spb, 65536u)) {
			try {
				auto sp = apple_auth::Profile::import_file(
				    apple_auth::ByteView(spb.data(), spb.size()), hw, WF_ANI_STORE_PROF_NAME);
				store_profile = std::make_unique<apple_auth::Profile>(std::move(sp));
				fprintf(stderr, "[waffle_anisetted] loaded persisted Store AMD profile (%zu B)\n", spb.size());
			} catch (const std::exception &e) {
				fprintf(stderr, "[waffle_anisetted] persisted Store profile invalid (%s), will re-provision on demand\n", e.what());
				store_profile.reset();
			}
		}

		load_configurator_session_locked();
	}

	bool provision_locked(bool force_reset, bool force_override = false, const char *req_path = NULL) {
		int64_t now_ms = wf_ani_monotonic_ms();
		if (force_reset) {
			int64_t age_ms = 0LL;
			if (wf_ani_should_suppress_reprovision(true, force_override, profile != nullptr,
			        last_gsa_prov_ms, now_ms, &age_ms)) {
				fprintf(stderr, "[waffle_anisetted] suppressed mid-session reprovision (age=%lld ms, keeping rinfo=%s)\n",
				    (long long)age_ms, routing_info.c_str());
				return true;
			}
			fprintf(stderr, "[waffle_anisetted] reprovision requested (path=%s, force=%d)\n",
			    req_path != NULL ? req_path : "/reprovision", force_override ? 1 : 0);
			profile.reset();
			unlink(prof_path().c_str());
			wf_ani_backoff_on_success(&gsa_backoff);
		}
		if (profile) return true;
		if (!force_reset && wf_ani_backoff_is_open(&gsa_backoff, now_ms)) {
			return false;
		}

		ensure_state_dirs(state_dir);
		ensure_identity_locked();

		NSMutableDictionary *hdrs = [@{
			@"User-Agent": @WF_ANI_PROV_USER_AGENT,
			@"Content-Type": @"application/x-www-form-urlencoded",
			@"Accept": @"text/x-xml-plist",
			@"X-Mme-Device-Id": wf_safe_nsstr(device_id.c_str(), @""),
			@"X-Apple-I-MD-LU": wf_safe_nsstr(local_user_hash.c_str(), @""),
			@"X-MMe-Client-Info": @WF_ANI_PROV_CLIENT_INFO,
			@"X-Apple-Client-App-Name": @WF_ANI_PROV_APP_NAME,
			@"X-Apple-I-Client-Bundle-Id": @WF_ANI_PROV_BUNDLE_ID,
			@"X-Apple-App-Info": @WF_ANI_PROV_APP_INFO,
			@"X-Xcode-Version": @WF_ANI_XCODE_VERSION,
			@"X-Apple-I-SRL-NO": wf_safe_nsstr(serial_no.c_str(), @""),
			@"X-Apple-I-Client-Time": wf_safe_nsstr(iso_utc_now().c_str(), @""),
			@"X-Apple-I-TimeZone": @"UTC",
			@"X-Apple-Locale": @"en_US",
		} mutableCopy];

		long st = 0;
		NSData *bagData = https_apple_ipv4(@"GET", @"https://gsa.apple.com/grandslam/GsService2/lookup", hdrs, nil, &st);
		if (st != 200 || !bagData.length) {
			int64_t dms = wf_ani_backoff_on_failure(&gsa_backoff, wf_ani_monotonic_ms(), 2000LL, 30000LL);
			fprintf(stderr, "[waffle_anisetted] lookup failed http=%ld (backoff=%lldms)\n", st, (long long)dms);
			return false;
		}
		NSDictionary *bagPl = [NSPropertyListSerialization propertyListWithData:bagData options:0 format:NULL error:nil];
		NSDictionary *urls = [bagPl isKindOfClass:[NSDictionary class]] ? bagPl[@"urls"] : nil;
		NSString *startUrl = [urls isKindOfClass:[NSDictionary class]] ? urls[@"midStartProvisioning"] : nil;
		NSString *endUrl = [urls isKindOfClass:[NSDictionary class]] ? urls[@"midFinishProvisioning"] : nil;
		if (![startUrl isKindOfClass:[NSString class]] || !startUrl.length ||
		    ![endUrl isKindOfClass:[NSString class]] || !endUrl.length) {
			(void)wf_ani_backoff_on_failure(&gsa_backoff, wf_ani_monotonic_ms(), 2000LL, 30000LL);
			fprintf(stderr, "[waffle_anisetted] lookup missing provisioning URLs\n");
			return false;
		}

		hdrs[@"X-Apple-I-Client-Time"] = wf_safe_nsstr(iso_utc_now().c_str(), @"");
		NSString *startXml = @"<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n"
		    "<!DOCTYPE plist PUBLIC \"-//Apple//DTD PLIST 1.0//EN\" \"http://www.apple.com/DTDs/PropertyList-1.0.dtd\">\n"
		    "<plist version=\"1.0\"><dict><key>Header</key><dict/><key>Request</key><dict/></dict></plist>";
		NSData *spimResp = https_apple_ipv4(@"POST", startUrl, hdrs, [startXml dataUsingEncoding:NSUTF8StringEncoding], &st);
		if (st != 200 || !spimResp.length) {
			(void)wf_ani_backoff_on_failure(&gsa_backoff, wf_ani_monotonic_ms(), 2000LL, 30000LL);
			fprintf(stderr, "[waffle_anisetted] midStartProvisioning failed http=%ld\n", st);
			return false;
		}
		NSDictionary *spimPl = [NSPropertyListSerialization propertyListWithData:spimResp options:0 format:NULL error:nil];
		NSDictionary *spimRespDict = [spimPl isKindOfClass:[NSDictionary class]] ? spimPl[@"Response"] : nil;
		NSString *spimB64 = [spimRespDict isKindOfClass:[NSDictionary class]] ? spimRespDict[@"spim"] : nil;
		NSData *spim = [spimB64 isKindOfClass:[NSString class]] ? [[NSData alloc] initWithBase64EncodedString:spimB64 options:0] : nil;
		if (!spim.length) {
			(void)wf_ani_backoff_on_failure(&gsa_backoff, wf_ani_monotonic_ms(), 2000LL, 30000LL);
			fprintf(stderr, "[waffle_anisetted] missing spim\n");
			return false;
		}

		try {
			apple_auth::ProvisioningSession ps(
			    apple_auth::ByteView((const uint8_t *)spim.bytes, spim.length),
			    hw, (uint32_t)time(NULL), apple_auth::ProfilePlatform::mac);
			std::string cpimB64 = apple_auth::base64(ps.request());

			hdrs[@"X-Apple-I-Client-Time"] = wf_safe_nsstr(iso_utc_now().c_str(), @"");
			NSString *endXml = [NSString stringWithFormat:
			    @"<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n"
			    "<!DOCTYPE plist PUBLIC \"-//Apple//DTD PLIST 1.0//EN\" \"http://www.apple.com/DTDs/PropertyList-1.0.dtd\">\n"
			    "<plist version=\"1.0\"><dict><key>Header</key><dict/><key>Request</key><dict>"
			    "<key>cpim</key><string>%s</string></dict></dict></plist>", cpimB64.c_str()];
			NSData *endResp = https_apple_ipv4(@"POST", endUrl, hdrs, [endXml dataUsingEncoding:NSUTF8StringEncoding], &st);
			if (st != 200 || !endResp.length) {
				(void)wf_ani_backoff_on_failure(&gsa_backoff, wf_ani_monotonic_ms(), 2000LL, 30000LL);
				fprintf(stderr, "[waffle_anisetted] midFinishProvisioning failed http=%ld\n", st);
				return false;
			}
			NSDictionary *endPl = [NSPropertyListSerialization propertyListWithData:endResp options:0 format:NULL error:nil];
			NSDictionary *er = [endPl isKindOfClass:[NSDictionary class]] ? endPl[@"Response"] : nil;
			NSString *ptmB64 = [er isKindOfClass:[NSDictionary class]] ? er[@"ptm"] : nil;
			NSString *tkB64 = [er isKindOfClass:[NSDictionary class]] ? er[@"tk"] : nil;
			NSString *ri = [er isKindOfClass:[NSDictionary class]] ? er[@"X-Apple-I-MD-RINFO"] : nil;
			NSData *ptm = [ptmB64 isKindOfClass:[NSString class]] ? [[NSData alloc] initWithBase64EncodedString:ptmB64 options:0] : nil;
			NSData *tk = [tkB64 isKindOfClass:[NSString class]] ? [[NSData alloc] initWithBase64EncodedString:tkB64 options:0] : nil;
			if (!ptm.length || tk.length != 16) {
				(void)wf_ani_backoff_on_failure(&gsa_backoff, wf_ani_monotonic_ms(), 2000LL, 30000LL);
				fprintf(stderr, "[waffle_anisetted] invalid ptm/tk\n");
				return false;
			}

			apple_auth::Block tkBlk{};
			memcpy(tkBlk.data(), tk.bytes, 16u);
			auto p = ps.finish(apple_auth::ByteView((const uint8_t *)ptm.bytes, ptm.length), tkBlk);
			auto blob = p.export_file(hw, WF_ANI_PROFILE_NAME);

			if ([ri isKindOfClass:[NSString class]] && ri.length > 0) {
				routing_info = ri.UTF8String;
			} else {
				routing_info = WF_ANI_DEFAULT_RINFO;
			}
			(void)save_meta_locked();
			(void)atomic_write_file(prof_path(), blob.data(), blob.size(), 0600);
			profile = std::make_unique<apple_auth::Profile>(std::move(p));
			last_gsa_prov_ms = wf_ani_monotonic_ms();
			wf_ani_backoff_on_success(&gsa_backoff);
			fprintf(stderr, "[waffle_anisetted] provisioned OK (blob=%zu B, rinfo=%s)\n",
			    blob.size(), routing_info.c_str());
			return true;
		} catch (const std::exception &e) {
			(void)wf_ani_backoff_on_failure(&gsa_backoff, wf_ani_monotonic_ms(), 2000LL, 30000LL);
			fprintf(stderr, "[waffle_anisetted] provision exception: %s\n", e.what());
			return false;
		}
	}

	std::string build_headers_json(bool force_reprovision, bool force_override = false, const char *req_path = NULL) {
		pthread_mutex_lock(&mu);
		bool ok = provision_locked(force_reprovision, force_override, req_path);
		std::string out;
		if (ok && profile) {
			if (serial_no.empty() || !wf_ani_is_valid_serial(serial_no.c_str(), serial_no.size())) {
				ensure_state_dirs(state_dir);
				ensure_identity_locked();
				(void)save_meta_locked();
			}
			try {
				std::string mid = profile->machine_id_header();
				std::string otp = profile->otp_header(apple_auth::time_counter(time(NULL)));
				std::string now = iso_utc_now();
				NSDictionary *d = @{
					@"X-Apple-I-MD": wf_safe_nsstr(otp.c_str(), @""),
					@"X-Apple-I-MD-M": wf_safe_nsstr(mid.c_str(), @""),
					@"X-Apple-I-MD-RINFO": wf_safe_nsstr(routing_info.c_str(), @WF_ANI_DEFAULT_RINFO),
					@"X-Apple-I-MD-LU": wf_safe_nsstr(local_user_hash.c_str(), @""),
					@"X-Apple-I-SRL-NO": wf_safe_nsstr(serial_no.c_str(), @""),
					@"X-Apple-I-Client-Time": wf_safe_nsstr(now.c_str(), @""),
					@"X-Apple-I-TimeZone": wf_local_timezone_name(),
					@"X-Apple-Locale": wf_current_locale_id(),
					@"X-Waffle-GSA-Client-Info": @WF_ANI_PROV_CLIENT_INFO,
					@"X-Waffle-GSA-Device-Id": wf_safe_nsstr(device_id.c_str(), @""),
					/* OnePlus 12: aliases consumed by waffle_authcompat (adapted from
					 * tiann/iauth) which reads the same keys its anisetted returns. */
					@"X-Idroid-GSA-Client-Info": @WF_ANI_PROV_CLIENT_INFO,
					@"X-Idroid-GSA-Device-Id": wf_safe_nsstr(device_id.c_str(), @""),
					@"mid": wf_safe_nsstr(mid.c_str(), @""),
					@"otp": wf_safe_nsstr(otp.c_str(), @""),
					@"routing": wf_safe_nsstr(routing_info.c_str(), @WF_ANI_DEFAULT_RINFO),
				};
				NSData *json = [NSJSONSerialization dataWithJSONObject:d options:0 error:nil];
				if (json.length) {
					out.assign((const char *)json.bytes, json.length);
				}
			} catch (const std::exception &e) {
				fprintf(stderr, "[waffle_anisetted] otp error: %s\n", e.what());
			}
		}
		pthread_mutex_unlock(&mu);
		return out;
	}

	bool provision_store_locked(bool force_reset) {
		if (force_reset) {
			store_profile.reset();
			unlink(store_prof_path().c_str());
			wf_ani_backoff_on_success(&store_backoff);
		}
		if (store_profile) return true;
		int64_t now_ms = wf_ani_monotonic_ms();
		if (!force_reset && wf_ani_backoff_is_open(&store_backoff, now_ms)) {
			return false;
		}

		ensure_state_dirs(state_dir);
		ensure_identity_locked();

		NSMutableDictionary *hdrs = [@{
			@"User-Agent": @WF_ANI_PROV_USER_AGENT,
			@"Content-Type": @"application/x-www-form-urlencoded",
			@"Accept": @"text/x-xml-plist",
			@"X-Mme-Device-Id": wf_safe_nsstr(device_id.c_str(), @""),
			@"X-Apple-I-MD-LU": wf_safe_nsstr(local_user_hash.c_str(), @""),
			@"X-MMe-Client-Info": @WF_ANI_PROV_CLIENT_INFO,
			@"X-Apple-Client-App-Name": @WF_ANI_PROV_APP_NAME,
			@"X-Apple-I-Client-Bundle-Id": @WF_ANI_PROV_BUNDLE_ID,
			@"X-Apple-App-Info": @WF_ANI_PROV_APP_INFO,
			@"X-Xcode-Version": @WF_ANI_XCODE_VERSION,
			@"X-Apple-I-SRL-NO": wf_safe_nsstr(serial_no.c_str(), @""),
			@"X-Apple-I-Client-Time": wf_safe_nsstr(iso_utc_now().c_str(), @""),
			@"X-Apple-I-TimeZone": @"UTC",
			@"X-Apple-Locale": @"en_US",
		} mutableCopy];

		long st = 0;
		NSData *bagData = https_apple_ipv4(@"GET", @"https://gsa.apple.com/grandslam/GsService2/lookup", hdrs, nil, &st);
		if (st != 200 || !bagData.length) {
			int64_t dms = wf_ani_backoff_on_failure(&store_backoff, wf_ani_monotonic_ms(), 2000LL, 30000LL);
			fprintf(stderr, "[waffle_anisetted] store lookup failed http=%ld (backoff=%lldms)\n", st, (long long)dms);
			return false;
		}
		NSDictionary *bagPl = [NSPropertyListSerialization propertyListWithData:bagData options:0 format:NULL error:nil];
		NSDictionary *urls = [bagPl isKindOfClass:[NSDictionary class]] ? bagPl[@"urls"] : nil;
		NSString *startUrl = [urls isKindOfClass:[NSDictionary class]] ? urls[@"midStartProvisioning"] : nil;
		if (![startUrl isKindOfClass:[NSString class]] || !startUrl.length) {
			(void)wf_ani_backoff_on_failure(&store_backoff, wf_ani_monotonic_ms(), 2000LL, 30000LL);
			return false;
		}

		hdrs[@"X-Apple-I-Client-Time"] = wf_safe_nsstr(iso_utc_now().c_str(), @"");
		NSString *startXml = @"<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n"
		    "<!DOCTYPE plist PUBLIC \"-//Apple//DTD PLIST 1.0//EN\" \"http://www.apple.com/DTDs/PropertyList-1.0.dtd\">\n"
		    "<plist version=\"1.0\"><dict><key>Header</key><dict/><key>Request</key><dict/></dict></plist>";
		NSData *spimResp = https_apple_ipv4(@"POST", startUrl, hdrs, [startXml dataUsingEncoding:NSUTF8StringEncoding], &st);
		if (st != 200 || !spimResp.length) {
			(void)wf_ani_backoff_on_failure(&store_backoff, wf_ani_monotonic_ms(), 2000LL, 30000LL);
			fprintf(stderr, "[waffle_anisetted] store midStartProvisioning failed http=%ld\n", st);
			return false;
		}
		NSDictionary *spimPl = [NSPropertyListSerialization propertyListWithData:spimResp options:0 format:NULL error:nil];
		NSDictionary *spimRespDict = [spimPl isKindOfClass:[NSDictionary class]] ? spimPl[@"Response"] : nil;
		NSString *spimB64 = [spimRespDict isKindOfClass:[NSDictionary class]] ? spimRespDict[@"spim"] : nil;
		NSData *spim = [spimB64 isKindOfClass:[NSString class]] ? [[NSData alloc] initWithBase64EncodedString:spimB64 options:0] : nil;
		if (!spim.length) {
			(void)wf_ani_backoff_on_failure(&store_backoff, wf_ani_monotonic_ms(), 2000LL, 30000LL);
			return false;
		}

		try {
			apple_auth::ProvisioningSession ps(
			    apple_auth::ByteView((const uint8_t *)spim.bytes, spim.length),
			    hw, (uint32_t)time(NULL), apple_auth::ProfileKind::store);
			std::string cpimB64 = apple_auth::base64(ps.request());

			NSDictionary *storeHdrs = @{
				@"User-Agent": @WF_ANI_STORE_USER_AGENT,
				@"Content-Type": @"application/x-apple-plist",
				@"Accept-Language": @"en-US",
			};
			NSString *endXml = [NSString stringWithFormat:
			    @"<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n"
			    "<!DOCTYPE plist PUBLIC \"-//Apple//DTD PLIST 1.0//EN\" \"http://www.apple.com/DTDs/PropertyList-1.0.dtd\">\n"
			    "<plist version=\"1.0\"><dict>"
			    "<key>clientData</key><string>%s</string>"
			    "<key>guid</key><string>%s</string>"
			    "</dict></plist>", cpimB64.c_str(), store_guid.c_str()];
			NSData *endResp = https_apple_ipv4(@"POST", @WF_ANI_STORE_FINISH_URL, storeHdrs,
			    [endXml dataUsingEncoding:NSUTF8StringEncoding], &st);
			if (st != 200 || !endResp.length) {
				(void)wf_ani_backoff_on_failure(&store_backoff, wf_ani_monotonic_ms(), 2000LL, 30000LL);
				fprintf(stderr, "[waffle_anisetted] store amd-finish-provisioning failed http=%ld\n", st);
				return false;
			}
			NSDictionary *endPl = [NSPropertyListSerialization propertyListWithData:endResp options:0 format:NULL error:nil];
			NSString *siB64 = [endPl isKindOfClass:[NSDictionary class]] ? endPl[@"settingInfo"] : nil;
			NSString *tkB64 = [endPl isKindOfClass:[NSDictionary class]] ? endPl[@"transportKey"] : nil;
			NSData *si = [siB64 isKindOfClass:[NSString class]] ? [[NSData alloc] initWithBase64EncodedString:siB64 options:0] : nil;
			NSData *tk = [tkB64 isKindOfClass:[NSString class]] ? [[NSData alloc] initWithBase64EncodedString:tkB64 options:0] : nil;
			if (!si.length || tk.length != 16) {
				(void)wf_ani_backoff_on_failure(&store_backoff, wf_ani_monotonic_ms(), 2000LL, 30000LL);
				fprintf(stderr, "[waffle_anisetted] store invalid settingInfo/transportKey\n");
				return false;
			}

			apple_auth::Block tkBlk{};
			memcpy(tkBlk.data(), tk.bytes, 16u);
			auto p = ps.finish(apple_auth::ByteView((const uint8_t *)si.bytes, si.length), tkBlk);
			auto blob = p.export_file(hw, WF_ANI_STORE_PROF_NAME);
			(void)save_meta_locked();
			(void)atomic_write_file(store_prof_path(), blob.data(), blob.size(), 0600);
			store_profile = std::make_unique<apple_auth::Profile>(std::move(p));
			wf_ani_backoff_on_success(&store_backoff);
			fprintf(stderr, "[waffle_anisetted] provisioned Store AMD OK (blob=%zu B)\n", blob.size());
			return true;
		} catch (const std::exception &e) {
			(void)wf_ani_backoff_on_failure(&store_backoff, wf_ani_monotonic_ms(), 2000LL, 30000LL);
			fprintf(stderr, "[waffle_anisetted] store provision exception: %s\n", e.what());
			return false;
		}
	}

	std::string build_store_headers_json(bool force_reprovision) {
		pthread_mutex_lock(&mu);
		bool ok = provision_store_locked(force_reprovision);
		std::string out;
		if (ok && store_profile) {
			try {
				std::string mid = store_profile->machine_id_header();
				std::string otp = store_profile->otp_header(apple_auth::time_counter(time(NULL)));
				NSDictionary *d = @{
					@"X-Apple-AMD": wf_safe_nsstr(otp.c_str(), @""),
					@"X-Apple-AMD-M": wf_safe_nsstr(mid.c_str(), @""),
					@"X-Apple-AMD-RINFO": wf_safe_nsstr(routing_info.c_str(), @WF_ANI_DEFAULT_RINFO),
				};
				NSData *json = [NSJSONSerialization dataWithJSONObject:d options:0 error:nil];
				if (json.length) {
					out.assign((const char *)json.bytes, json.length);
				}
			} catch (const std::exception &e) {
				fprintf(stderr, "[waffle_anisetted] store otp error: %s\n", e.what());
			}
		}
		pthread_mutex_unlock(&mu);
		return out;
	}

	apple_auth::Profile *load_md_profile_locked(uint64_t dsid) {
		if (dsid == 0ULL || dsid == UINT64_MAX || dsid == (UINT64_MAX - 1ULL)) return nullptr;
		auto it = md_profiles.find(dsid);
		if (it != md_profiles.end() && it->second) {
			return it->second.get();
		}
		std::vector<uint8_t> mb;
		if (!read_whole_file(md_prof_path(dsid), mb, 65536u)) {
			return nullptr;
		}
		try {
			auto p = apple_auth::Profile::import_file(
			    apple_auth::ByteView(mb.data(), mb.size()), hw, WF_ANI_STORE_PROF_NAME);
			if (md_profiles.size() >= WF_ANI_MAX_MD_CACHE) {
				md_profiles.erase(md_profiles.begin());
			}
			auto up = std::make_unique<apple_auth::Profile>(std::move(p));
			apple_auth::Profile *raw = up.get();
			md_profiles[dsid] = std::move(up);
			fprintf(stderr, "[waffle_anisetted] loaded persisted MD profile (dsid=%llu, %zu B)\n",
			    (unsigned long long)dsid, mb.size());
			return raw;
		} catch (const std::exception &e) {
			fprintf(stderr, "[waffle_anisetted] persisted MD profile invalid (dsid=%llu: %s)\n",
			    (unsigned long long)dsid, e.what());
			unlink(md_prof_path(dsid).c_str());
			return nullptr;
		}
	}

	int build_md_headers_json(uint64_t dsid, std::string &out_json) {
		out_json.clear();
		pthread_mutex_lock(&mu);
		apple_auth::Profile *p = load_md_profile_locked(dsid);
		if (!p) {
			pthread_mutex_unlock(&mu);
			out_json = "{\"provisioned\":false}";
			return 404;
		}
		int status = 500;
		try {
			std::string mid = p->machine_id_header();
			std::string otp = p->otp_header(apple_auth::time_counter(time(NULL)));
			NSDictionary *d = @{
				@"X-Apple-MD": wf_safe_nsstr(otp.c_str(), @""),
				@"X-Apple-MD-M": wf_safe_nsstr(mid.c_str(), @""),
			};
			NSData *json = [NSJSONSerialization dataWithJSONObject:d options:0 error:nil];
			if (json.length) {
				out_json.assign((const char *)json.bytes, json.length);
				status = 200;
			}
		} catch (const std::exception &e) {
			fprintf(stderr, "[waffle_anisetted] md otp error (dsid=%llu): %s\n",
			    (unsigned long long)dsid, e.what());
			out_json = "{\"error\":\"md_otp_failed\"}";
		}
		pthread_mutex_unlock(&mu);
		return status;
	}

	int start_provisioning_json(uint64_t dsid, bool is_store_amd,
	    const std::vector<uint8_t> &req_body, std::string &out_json) {
		out_json.clear();
		std::vector<uint8_t> spim_bytes;
		if (req_body.empty()) {
			out_json = "{\"error\":\"empty_spim\"}";
			return 400;
		}
		if (req_body[0] == '{') {
			NSData *raw = [NSData dataWithBytes:req_body.data() length:req_body.size()];
			id obj = [NSJSONSerialization JSONObjectWithData:raw options:0 error:nil];
			NSString *b64 = [obj isKindOfClass:[NSDictionary class]] ? ((NSDictionary *)obj)[@"spim"] : nil;
			NSData *dec = [b64 isKindOfClass:[NSString class]]
			    ? [[NSData alloc] initWithBase64EncodedString:b64 options:NSDataBase64DecodingIgnoreUnknownCharacters] : nil;
			if (dec.length == 0) {
				out_json = "{\"error\":\"invalid_spim_json\"}";
				return 400;
			}
			spim_bytes.assign((const uint8_t *)dec.bytes, (const uint8_t *)dec.bytes + dec.length);
		} else {
			spim_bytes = req_body;
		}
		if (spim_bytes.size() < 64u || spim_bytes.size() > 4096u) {
			out_json = "{\"error\":\"invalid_spim_size\"}";
			return 400;
		}

		pthread_mutex_lock(&mu);
		ensure_state_dirs(state_dir);
		bool had_id = !device_id.empty();
		ensure_identity_locked();
		if (!had_id) {
			(void)save_meta_locked();
		}
		int64_t now = (int64_t)time(NULL);
		sweep_prov_locked(now);
		uint64_t eff_dsid = is_store_amd ? UINT64_MAX : dsid;
		int status = 500;
		try {
			auto ps = std::make_unique<apple_auth::ProvisioningSession>(
			    apple_auth::ByteView(spim_bytes.data(), spim_bytes.size()),
			    hw, (uint32_t)now, eff_dsid);
			std::string cpim_b64 = apple_auth::base64(ps->request());
			size_t slot = wf_prov_pick_slot(prov_meta, WF_ANI_MAX_PROV_SESSIONS, now);
			uint32_t sid = wf_prov_next_sid(&next_prov_sid);
			prov_sessions[slot].reset();
			prov_sessions[slot] = std::move(ps);
			prov_meta[slot].session_id = sid;
			prov_meta[slot].dsid = eff_dsid;
			prov_meta[slot].created_at = now;
			prov_meta[slot].is_store_amd = is_store_amd;
			prov_meta[slot].active = true;

			NSDictionary *d = @{
				@"session_id": @(sid),
				@"cpim": wf_safe_nsstr(cpim_b64.c_str(), @""),
			};
			NSData *json = [NSJSONSerialization dataWithJSONObject:d options:0 error:nil];
			if (json.length) {
				out_json.assign((const char *)json.bytes, json.length);
				status = 200;
				fprintf(stderr, "[waffle_anisetted] %s start OK (dsid=%llu sid=%u spim=%zu B)\n",
				    is_store_amd ? "store" : "md", (unsigned long long)eff_dsid, sid, spim_bytes.size());
			}
		} catch (const std::exception &e) {
			fprintf(stderr, "[waffle_anisetted] %s start exception (dsid=%llu): %s\n",
			    is_store_amd ? "store" : "md", (unsigned long long)eff_dsid, e.what());
			NSDictionary *ed = @{
				@"error": @"start_failed",
				@"detail": wf_safe_nsstr(e.what(), @"exception"),
			};
			NSData *ej = [NSJSONSerialization dataWithJSONObject:ed options:0 error:nil];
			out_json = ej.length ? std::string((const char *)ej.bytes, ej.length) : "{\"error\":\"start_failed\"}";
			status = 400;
		}
		pthread_mutex_unlock(&mu);
		return status;
	}

	int finish_provisioning_json(uint64_t dsid, bool is_store_amd, uint32_t sid,
	    const std::vector<uint8_t> &req_body, std::string &out_json) {
		out_json.clear();
		if (req_body.empty()) {
			out_json = "{\"error\":\"empty_body\"}";
			return 400;
		}
		NSData *raw = [NSData dataWithBytes:req_body.data() length:req_body.size()];
		id obj = [NSJSONSerialization JSONObjectWithData:raw options:0 error:nil];
		if (![obj isKindOfClass:[NSDictionary class]]) {
			out_json = "{\"error\":\"invalid_json\"}";
			return 400;
		}
		NSDictionary *dict = (NSDictionary *)obj;
		NSString *siB64 = [dict[@"settingInfo"] isKindOfClass:[NSString class]] ? dict[@"settingInfo"] : nil;
		NSString *tkB64 = [dict[@"transportKey"] isKindOfClass:[NSString class]] ? dict[@"transportKey"] : nil;
		NSData *si = siB64.length ? [[NSData alloc] initWithBase64EncodedString:siB64 options:NSDataBase64DecodingIgnoreUnknownCharacters] : nil;
		NSData *tk = tkB64.length ? [[NSData alloc] initWithBase64EncodedString:tkB64 options:NSDataBase64DecodingIgnoreUnknownCharacters] : nil;
		if (!si.length || tk.length != 16) {
			out_json = "{\"error\":\"invalid_settingInfo_or_transportKey\"}";
			return 400;
		}
		apple_auth::Block tkBlk{};
		memcpy(tkBlk.data(), tk.bytes, 16u);

		pthread_mutex_lock(&mu);
		int64_t now = (int64_t)time(NULL);
		sweep_prov_locked(now);
		uint64_t eff_dsid = is_store_amd ? UINT64_MAX : dsid;
		int idx = wf_prov_find_slot(prov_meta, WF_ANI_MAX_PROV_SESSIONS, sid, eff_dsid, is_store_amd, now);
		if (idx < 0 || !prov_sessions[idx]) {
			pthread_mutex_unlock(&mu);
			out_json = "{\"error\":\"session_not_found\"}";
			return 404;
		}
		int status = 500;
		try {
			auto p = prov_sessions[idx]->finish(
			    apple_auth::ByteView((const uint8_t *)si.bytes, si.length), tkBlk);
			auto blob = p.export_file(hw, WF_ANI_STORE_PROF_NAME);
			(void)save_meta_locked();
			if (is_store_amd) {
				(void)atomic_write_file(store_prof_path(), blob.data(), blob.size(), 0600);
				store_profile = std::make_unique<apple_auth::Profile>(std::move(p));
			} else {
				(void)atomic_write_file(md_prof_path(dsid), blob.data(), blob.size(), 0600);
				if (md_profiles.size() >= WF_ANI_MAX_MD_CACHE && md_profiles.find(dsid) == md_profiles.end()) {
					md_profiles.erase(md_profiles.begin());
				}
				md_profiles[dsid] = std::make_unique<apple_auth::Profile>(std::move(p));
			}
			prov_sessions[idx].reset();
			prov_meta[idx].active = false;
			prov_meta[idx].session_id = 0u;
			prov_meta[idx].dsid = 0ULL;
			fprintf(stderr, "[waffle_anisetted] %s finish OK (dsid=%llu sid=%u blob=%zu B)\n",
			    is_store_amd ? "store" : "md", (unsigned long long)eff_dsid, sid, blob.size());
			out_json = "{\"status\":\"ok\"}";
			status = 200;
		} catch (const std::exception &e) {
			fprintf(stderr, "[waffle_anisetted] %s finish exception (dsid=%llu sid=%u): %s\n",
			    is_store_amd ? "store" : "md", (unsigned long long)eff_dsid, sid, e.what());
			prov_sessions[idx].reset();
			prov_meta[idx].active = false;
			prov_meta[idx].session_id = 0u;
			prov_meta[idx].dsid = 0ULL;
			NSDictionary *ed = @{
				@"error": @"finish_failed",
				@"detail": wf_safe_nsstr(e.what(), @"exception"),
			};
			NSData *ej = [NSJSONSerialization dataWithJSONObject:ed options:0 error:nil];
			out_json = ej.length ? std::string((const char *)ej.bytes, ej.length) : "{\"error\":\"finish_failed\"}";
			status = 500;
		}
		pthread_mutex_unlock(&mu);
		return status;
	}

	void erase_md_profile(uint64_t dsid) {
		pthread_mutex_lock(&mu);
		md_profiles.erase(dsid);
		unlink(md_prof_path(dsid).c_str());
		for (size_t i = 0u; i < WF_ANI_MAX_PROV_SESSIONS; i++) {
			if (prov_meta[i].active && !prov_meta[i].is_store_amd && prov_meta[i].dsid == dsid) {
				prov_meta[i].active = false;
				prov_meta[i].session_id = 0u;
				prov_meta[i].dsid = 0ULL;
				prov_sessions[i].reset();
			}
		}
		pthread_mutex_unlock(&mu);
		fprintf(stderr, "[waffle_anisetted] erased MD profile (dsid=%llu)\n", (unsigned long long)dsid);
	}

	void erase_store_profile(void) {
		pthread_mutex_lock(&mu);
		store_profile.reset();
		unlink(store_prof_path().c_str());
		wf_ani_backoff_on_success(&store_backoff);
		for (size_t i = 0u; i < WF_ANI_MAX_PROV_SESSIONS; i++) {
			if (prov_meta[i].active && prov_meta[i].is_store_amd) {
				prov_meta[i].active = false;
				prov_meta[i].session_id = 0u;
				prov_meta[i].dsid = 0ULL;
				prov_sessions[i].reset();
			}
		}
		pthread_mutex_unlock(&mu);
		fprintf(stderr, "[waffle_anisetted] erased Store AMD profile\n");
	}

	int build_kbsync_json(uint64_t dsid, const std::string &hw_hex_opt, std::string &out_json) {
		out_json.clear();
#if WF_ANI_HAS_KBSYNC
		if (dsid == 0ULL) {
			out_json = "{\"error\":\"invalid_dsid\"}";
			return 400;
		}
		std::string guid_hex;
		pthread_mutex_lock(&mu);
		bool had_guid = !store_guid.empty();
		ensure_identity_locked();
		if (!had_guid) {
			ensure_state_dirs(state_dir);
			(void)save_meta_locked();
		}
		guid_hex = store_guid;
		pthread_mutex_unlock(&mu);

		std::vector<uint8_t> hw_bytes;
		std::string used_hex;
		if (wf_ani_is_valid_hw_hex(hw_hex_opt.c_str(), hw_hex_opt.size())) {
			hw_bytes.resize(hw_hex_opt.size() / 2u);
			if (hex_to_bytes(hw_hex_opt.c_str(), hw_bytes.data(), hw_bytes.size())) {
				used_hex = hw_hex_opt;
			} else {
				hw_bytes.clear();
			}
		}
		if (hw_bytes.empty()) {
			hw_bytes.resize(6u);
			if (!hex_to_bytes(guid_hex.c_str(), hw_bytes.data(), 6u)) {
				out_json = "{\"error\":\"kbsync_failed\"}";
				return 500;
			}
			used_hex = guid_hex;
		}
		try {
			auto pkt = apple_auth::generate_kbsync(dsid, apple_auth::ByteView(hw_bytes.data(), hw_bytes.size()));
			std::string b64 = apple_auth::base64(pkt);
			NSDictionary *d = @{
				@"kbsync": wf_safe_nsstr(b64.c_str(), @""),
				@"bytes": @(pkt.size()),
				@"dsid": [NSString stringWithFormat:@"%llu", (unsigned long long)dsid],
				@"guid": wf_safe_nsstr(used_hex.c_str(), @""),
			};
			NSData *json = [NSJSONSerialization dataWithJSONObject:d options:0 error:nil];
			if (json.length) {
				out_json.assign((const char *)json.bytes, json.length);
				return 200;
			}
		} catch (const std::exception &) {
			fprintf(stderr, "[waffle_anisetted] kbsync generation failed\n");
		}
		out_json = "{\"error\":\"kbsync_failed\"}";
		return 500;
#else
		(void)dsid;
		(void)hw_hex_opt;
		out_json = "{\"error\":\"kbsync_not_in_apple_auth\"}";
		return 501;
#endif
	}

	bool prepare_sap_locked(std::string *err_out) {
#if WF_ANI_HAS_KBSYNC
		if (sap && sap->ready()) return true;
		NSString *certUrl = @kWfSapCertFallback;
		NSString *setupUrl = @kWfSapSetupFallback;
		WfHttpsReply bag = wf_apple_https_req(@"GET", @kWfStoreBagUrl, @{
			@"User-Agent": @WF_ANI_STORE_USER_AGENT,
			@"Accept": @"application/xml",
		}, nil, true);
		if (bag.status == 200 && bag.body.length > 0) {
			NSDictionary *bdoc = wf_parse_plist_dict(bag.body);
			NSDictionary *inner = [bdoc[@"urlBag"] isKindOfClass:[NSDictionary class]] ? bdoc[@"urlBag"] : bdoc;
			if ([inner[@"sign-sap-setup-cert"] isKindOfClass:[NSString class]] &&
			    [(NSString *)inner[@"sign-sap-setup-cert"] length] > 0) {
				certUrl = inner[@"sign-sap-setup-cert"];
			}
			if ([inner[@"sign-sap-setup"] isKindOfClass:[NSString class]] &&
			    [(NSString *)inner[@"sign-sap-setup"] length] > 0) {
				setupUrl = inner[@"sign-sap-setup"];
			}
		}
		WfHttpsReply certR = wf_apple_https_req(@"GET", certUrl, @{
			@"User-Agent": @WF_ANI_STORE_USER_AGENT,
		}, nil, true);
		if (certR.status != 200 || certR.body.length == 0) {
			if (err_out) *err_out = "sap_cert_http_" + std::to_string(certR.status);
			return false;
		}
		NSDictionary *certDoc = wf_parse_plist_dict(certR.body);
		NSData *certBytes = wf_extract_binary_field(certDoc, @"sign-sap-setup-cert");
		if (!certBytes.length) {
			if (err_out) *err_out = "sap_cert_missing";
			return false;
		}
		try {
			auto pending = std::make_unique<apple_auth::SapSession>(
			    apple_auth::ByteView((const uint8_t *)certBytes.bytes, certBytes.length),
			    apple_auth::SapPlatform::macos);
			auto reqView = pending->request();
			NSData *reqBuf = [NSData dataWithBytes:reqView.data() length:reqView.size()];
			NSData *setupBody = wf_encode_xml_plist(@{ @"sign-sap-setup-buffer": reqBuf });
			WfHttpsReply sr = wf_apple_https_req(@"POST", setupUrl, @{
				@"User-Agent": @WF_ANI_STORE_USER_AGENT,
				@"Content-Type": @"application/x-plist",
			}, setupBody, true);
			if (sr.status != 200 || sr.body.length == 0) {
				if (err_out) *err_out = "sap_setup_http_" + std::to_string(sr.status);
				return false;
			}
			NSDictionary *sdoc = wf_parse_plist_dict(sr.body);
			NSData *replyBuf = wf_extract_binary_field(sdoc, @"sign-sap-setup-buffer");
			if (!replyBuf.length) {
				if (err_out) *err_out = "sap_reply_missing";
				return false;
			}
			pending->finish(apple_auth::ByteView((const uint8_t *)replyBuf.bytes, replyBuf.length));
			sap = std::move(pending);
			fprintf(stderr, "[waffle_anisetted] SAP-200 mescal session ready\n");
			return true;
		} catch (const std::exception &e) {
			if (err_out) *err_out = e.what();
			return false;
		}
#else
		if (err_out) *err_out = "sap_not_in_apple_auth";
		return false;
#endif
	}

	bool mescal_sign(const std::vector<uint8_t> &body, std::vector<uint8_t> &sig_out, std::string *err_out) {
#if WF_ANI_HAS_KBSYNC
		pthread_mutex_lock(&mu);
		bool ok = false;
		if (prepare_sap_locked(err_out)) {
			try {
				auto sig = sap->sign(apple_auth::ByteView(body.data(), body.size()));
				sig_out.assign(sig.begin(), sig.end());
				sap_hits++;
				ok = true;
			} catch (const std::exception &e) {
				sap.reset();
				if (err_out) *err_out = e.what();
			}
		}
		pthread_mutex_unlock(&mu);
		return ok;
#else
		(void)body; (void)sig_out;
		if (err_out) *err_out = "sap_not_in_apple_auth";
		return false;
#endif
	}

	bool prepare_configurator_sap(NSString *certUrl, NSString *setupUrl, std::string *err_out) {
#if WF_ANI_HAS_KBSYNC
		pthread_mutex_lock(&mu);
		bool ready = (cfg_sap && cfg_sap->ready());
		pthread_mutex_unlock(&mu);
		if (ready) return true;
		NSDictionary *certHdrs = @{
			@"User-Agent": @kWfCfgUserAgent,
			@"Accept-Language": @"en",
			@"X-Apple-Client-Application": @kWfCfgClientApp,
		};
		WfHttpsReply certR = wf_apple_https_req(@"GET", certUrl, certHdrs, nil, true);
		if (certR.status != 200 || certR.body.length == 0) {
			if (err_out) *err_out = "cfg_sap_cert_http_" + std::to_string(certR.status);
			return false;
		}
		NSData *certBytes = wf_extract_binary_field(wf_parse_plist_dict(certR.body), @"sign-sap-setup-cert");
		if (!certBytes.length) {
			if (err_out) *err_out = "cfg_sap_cert_missing";
			return false;
		}
		NSString *cands[2] = { @kWfCfgSapSetupUrl, setupUrl };
		std::string lastErr = "cfg_sap_setup_failed";
		for (int si = 0; si < 2; si++) {
			NSString *su = cands[si];
			if (!su.length || (si == 1 && [su isEqualToString:cands[0]])) continue;
			try {
				auto pending = std::make_unique<apple_auth::SapSession>(
				    apple_auth::ByteView((const uint8_t *)certBytes.bytes, certBytes.length),
				    apple_auth::SapPlatform::macos);
				auto reqView = pending->request();
				NSData *reqBuf = [NSData dataWithBytes:reqView.data() length:reqView.size()];
				NSData *setupBody = wf_encode_xml_plist(@{ @"sign-sap-setup-buffer": reqBuf });
				WfHttpsReply sr = wf_apple_https_req(@"POST", su, @{
					@"User-Agent": @kWfCfgUserAgent,
					@"Content-Type": @"application/x-plist",
					@"Accept-Language": @"en",
					@"X-Apple-Client-Application": @kWfCfgClientApp,
				}, setupBody, true);
				if (sr.status != 200 || sr.body.length == 0) {
					lastErr = "cfg_sap_setup_http_" + std::to_string(sr.status);
					continue;
				}
				NSData *replyBuf = wf_extract_binary_field(wf_parse_plist_dict(sr.body), @"sign-sap-setup-buffer");
				if (!replyBuf.length) {
					lastErr = "cfg_sap_reply_missing";
					continue;
				}
				pending->finish(apple_auth::ByteView((const uint8_t *)replyBuf.bytes, replyBuf.length));
				pthread_mutex_lock(&mu);
				cfg_sap = std::move(pending);
				pthread_mutex_unlock(&mu);
				return true;
			} catch (const std::exception &e) {
				lastErr = e.what();
			}
		}
		if (err_out) *err_out = lastErr;
		return false;
#else
		(void)certUrl; (void)setupUrl;
		if (err_out) *err_out = "sap_not_in_apple_auth";
		return false;
#endif
	}

	NSDictionary *get_store_amd_dict(bool force_reprov) {
		std::string j = build_store_headers_json(force_reprov);
		if (j.empty()) return nil;
		id obj = [NSJSONSerialization JSONObjectWithData:[NSData dataWithBytes:j.data() length:j.size()] options:0 error:nil];
		return [obj isKindOfClass:[NSDictionary class]] ? (NSDictionary *)obj : nil;
	}

	std::string build_configurator_status_json(void) {
		pthread_mutex_lock(&mu);
		ensure_identity_locked();
		bool ok = cfg_session.valid();
		long long age = -1;
		if (ok && cfg_signed_in_at != std::chrono::steady_clock::time_point{}) {
			age = std::chrono::duration_cast<std::chrono::seconds>(
			    std::chrono::steady_clock::now() - cfg_signed_in_at).count();
		}
		NSDictionary *d = @{
			@"ok": @YES,
			@"authenticated": @(ok),
			@"authenticating": @(cfg_auth_running.load() > 0),
			@"age": @(age),
			@"dsid": wf_safe_nsstr(cfg_session.dsid.c_str(), @""),
			@"pod": wf_safe_nsstr(cfg_session.pod.c_str(), @""),
			@"storefront": wf_safe_nsstr(cfg_session.storefront.c_str(), @""),
			@"cookies": @(cfg_session.cookies.size()),
			@"guid": wf_safe_nsstr(store_guid.c_str(), @""),
			@"hits": @(cfg_hits),
		};
		pthread_mutex_unlock(&mu);
		NSData *js = [NSJSONSerialization dataWithJSONObject:d options:0 error:nil];
		return js.length ? std::string((const char *)js.bytes, js.length) : "{\"ok\":false}";
	}

	void erase_configurator_session(const std::string &rejected_token = {}) {
		pthread_mutex_lock(&mu);
		if (rejected_token.empty() || cfg_session.password_token == rejected_token) {
			cfg_session = WfConfiguratorSession{};
			cfg_signed_in_at = {};
#if WF_ANI_HAS_KBSYNC
			cfg_sap.reset();
#endif
			(void)unlink(configurator_session_path().c_str());
			fprintf(stderr, "[waffle_anisetted] erased Configurator session\n");
		}
		pthread_mutex_unlock(&mu);
	}

	std::string configurator_auth_json(const std::vector<uint8_t> &body, int *status_out) {
		struct RunningGuard {
			std::atomic<int> &c;
			explicit RunningGuard(std::atomic<int> &x) : c(x) { ++c; }
			~RunningGuard() { --c; }
		} rg(cfg_auth_running);
		auto reply_dict = [&](int st, NSDictionary *d) -> std::string {
			if (status_out) *status_out = st;
			NSData *js = [NSJSONSerialization dataWithJSONObject:d options:0 error:nil];
			return js.length ? std::string((const char *)js.bytes, js.length) : "{\"ok\":false}";
		};
#if !WF_ANI_HAS_KBSYNC
		(void)body;
		return reply_dict(501, @{ @"ok": @NO, @"error": @"sap_not_in_apple_auth" });
#else
		id obj = [NSJSONSerialization JSONObjectWithData:[NSData dataWithBytes:body.data() length:body.size()] options:0 error:nil];
		if (![obj isKindOfClass:[NSDictionary class]]) {
			return reply_dict(400, @{ @"ok": @NO, @"error": @"invalid JSON body" });
		}
		NSDictionary *j = (NSDictionary *)obj;
		NSString *emailNs = [j[@"email"] isKindOfClass:[NSString class]] ? j[@"email"] : nil;
		NSString *passNs = [j[@"password"] isKindOfClass:[NSString class]] ? j[@"password"] : nil;
		NSString *codeNs = [j[@"code"] isKindOfClass:[NSString class]] ? j[@"code"] : @"";
		if (!emailNs.length || !passNs.length) {
			return reply_dict(400, @{ @"ok": @NO, @"error": @"missing email or password" });
		}
		std::string guid;
		pthread_mutex_lock(&mu);
		ensure_state_dirs(state_dir);
		ensure_identity_locked();
		(void)save_meta_locked();
		guid = store_guid;
		pthread_mutex_unlock(&mu);

		NSString *bagUrl = [NSString stringWithFormat:@"https://init.itunes.apple.com/bag.xml?ix=6&guid=%s", guid.c_str()];
		WfHttpsReply bagR = wf_apple_https_req(@"GET", bagUrl, @{
			@"User-Agent": @kWfCfgUserAgent,
			@"Accept": @"application/xml",
			@"Accept-Language": @"en",
			@"X-Apple-Client-Application": @kWfCfgClientApp,
		}, nil, false);
		NSString *authUrl = @kWfCfgAuthFallback;
		NSString *certUrl = @kWfCfgSapCertUrl;
		NSString *setupUrl = @kWfCfgSapSetupUrl;
		if (bagR.status == 200 && bagR.body.length > 0) {
			NSDictionary *bdoc = wf_parse_plist_dict(bagR.body);
			NSDictionary *inner = [bdoc[@"urlBag"] isKindOfClass:[NSDictionary class]] ? bdoc[@"urlBag"] : bdoc;
			if ([inner[@"authenticateAccount"] isKindOfClass:[NSString class]] &&
			    [(NSString *)inner[@"authenticateAccount"] length] > 0) {
				NSString *ep = inner[@"authenticateAccount"];
				NSURL *epU = [NSURL URLWithString:ep];
				bool isNative = (epU.host && [epU.host caseInsensitiveCompare:@"auth.itunes.apple.com"] == NSOrderedSame);
				if (!isNative && ![ep hasSuffix:@"/"]) ep = [ep stringByAppendingString:@"/"];
				authUrl = ep;
			}
			if ([inner[@"sign-sap-setup-cert"] isKindOfClass:[NSString class]] &&
			    [(NSString *)inner[@"sign-sap-setup-cert"] length] > 0) certUrl = inner[@"sign-sap-setup-cert"];
			if ([inner[@"sign-sap-setup"] isKindOfClass:[NSString class]] &&
			    [(NSString *)inner[@"sign-sap-setup"] length] > 0) setupUrl = inner[@"sign-sap-setup"];
		}
		std::string sapErr;
		if (!prepare_configurator_sap(certUrl, setupUrl, &sapErr)) {
			return reply_dict(503, @{ @"ok": @NO, @"error": wf_safe_nsstr(sapErr.c_str(), @"sap_failed") });
		}
		NSString *combinedPass = codeNs.length ? [passNs stringByAppendingString:codeNs] : passNs;
		NSData *plistBody = wf_encode_xml_plist(@{
			@"attempt": codeNs.length ? @"2" : @"1",
			@"appleId": emailNs,
			@"password": combinedPass,
			@"rmp": @"0",
			@"createSession": @YES,
			@"credentialSource": @0,
			@"deviceOffersCheck": @"true",
			@"isSilentAuthentication": @NO,
			@"passwordSettings": @{ @"free": @"always", @"paid": @"always" },
			@"why": @"signIn",
			@"guid": wf_safe_nsstr(guid.c_str(), @""),
		});
		if (!plistBody.length) return reply_dict(500, @{ @"ok": @NO, @"error": @"encode_plist_failed" });

		std::vector<uint8_t> sigBytes;
		pthread_mutex_lock(&mu);
		bool signedOk = false;
		if (cfg_sap && cfg_sap->ready()) {
			try {
				auto sig = cfg_sap->sign(apple_auth::ByteView((const uint8_t *)plistBody.bytes, plistBody.length));
				sigBytes.assign(sig.begin(), sig.end());
				signedOk = true;
			} catch (const std::exception &e) {
				cfg_sap.reset();
				sapErr = e.what();
			}
		}
		pthread_mutex_unlock(&mu);
		if (!signedOk) {
			return reply_dict(503, @{ @"ok": @NO, @"error": wf_safe_nsstr(sapErr.c_str(), @"cfg_sap_unavailable") });
		}
		NSString *sigB64 = [[NSData dataWithBytes:sigBytes.data() length:sigBytes.size()] base64EncodedStringWithOptions:0];
		NSDictionary *amdHdrs = get_store_amd_dict(false);
		std::map<std::string, std::string> cookies;
		std::string pod, storefront;
		NSString *curUrl = authUrl;
		WfHttpsReply lastR;
		for (int hop = 0; hop < 5; hop++) {
			NSURL *pCur = [NSURL URLWithString:curUrl];
			if (!pCur || !wf_is_apple_store_host(pCur.host)) {
				return reply_dict(502, @{ @"ok": @NO, @"error": @"invalid_auth_redirect_host" });
			}
			if (pCur.host.UTF8String) {
				std::string p = wf_extract_pod_from_host(pCur.host.UTF8String);
				if (!p.empty()) pod = p;
			}
			NSMutableDictionary *hdrs = [@{
				@"User-Agent": @kWfCfgUserAgent,
				@"Content-Type": @"application/x-www-form-urlencoded; charset=utf-8",
				@"Accept-Language": @"en",
				@"X-Apple-Client-Application": @kWfCfgClientApp,
				@"X-Apple-TZ": @"0",
				@"X-Apple-ActionSignature": sigB64 ?: @"",
			} mutableCopy];
			if (amdHdrs) {
				for (NSString *k in @[ @"X-Apple-AMD", @"X-Apple-AMD-M", @"X-Apple-AMD-RINFO" ]) {
					if ([amdHdrs[k] isKindOfClass:[NSString class]] && [amdHdrs[k] length] > 0) hdrs[k] = amdHdrs[k];
				}
			}
			std::string ck = wf_format_cookie_map(cookies);
			if (!ck.empty()) hdrs[@"Cookie"] = wf_safe_nsstr(ck.c_str(), @"");
			lastR = wf_apple_https_req(@"POST", curUrl, hdrs, plistBody, false);
			if (lastR.set_cookies.count) wf_merge_cookies_into_map(cookies, lastR.set_cookies);
			if (lastR.storefront.length && lastR.storefront.UTF8String) storefront = lastR.storefront.UTF8String;
			if (lastR.pod_hdr.length && lastR.pod_hdr.UTF8String && wf_is_all_digits(lastR.pod_hdr.UTF8String)) {
				pod = lastR.pod_hdr.UTF8String;
			}
			if ((lastR.status == 302 || lastR.status == 307) && lastR.location.length) {
				NSURL *nxt = [NSURL URLWithString:lastR.location relativeToURL:pCur].absoluteURL;
				if (!nxt || !wf_is_apple_store_host(nxt.host)) break;
				curUrl = nxt.absoluteString;
				continue;
			}
			break;
		}
		if (lastR.status != 200 || !lastR.body.length) {
			return reply_dict(502, @{ @"ok": @NO, @"error": [NSString stringWithFormat:@"Store auth HTTP %ld", lastR.status] });
		}
		NSDictionary *resDoc = wf_parse_plist_dict(lastR.body);
		if (!resDoc) return reply_dict(502, @{ @"ok": @NO, @"error": @"invalid_store_auth_plist" });
		std::string dsidStr = wf_plist_scalar_str(resDoc[@"dsPersonId"]);
		std::string tokStr = wf_plist_scalar_str(resDoc[@"passwordToken"]);
		std::string failStr = wf_plist_scalar_str(resDoc[@"failureType"]);
		std::string errCode = wf_plist_scalar_str(resDoc[@"errorCode"]);
		std::string custMsg = wf_plist_scalar_str(resDoc[@"customerMessage"]);
		bool stZero = ([resDoc[@"status"] isKindOfClass:[NSNumber class]] && [(NSNumber *)resDoc[@"status"] integerValue] == 0);
		bool mAllowed = ([resDoc[@"m-allowed"] isKindOfClass:[NSNumber class]] && [(NSNumber *)resDoc[@"m-allowed"] boolValue]);
		if ((stZero || mAllowed) && !dsidStr.empty() && !tokStr.empty()) {
			if (storefront.empty()) storefront = "143465-19,29";
			WfConfiguratorSession sess;
			sess.dsid = dsidStr;
			sess.password_token = tokStr;
			sess.pod = pod;
			sess.storefront = storefront;
			sess.guid = guid;
			sess.cookies = std::move(cookies);
			pthread_mutex_lock(&mu);
			cfg_session = sess;
			cfg_signed_in_at = std::chrono::steady_clock::now();
			save_configurator_session_locked();
			pthread_mutex_unlock(&mu);
			return reply_dict(200, @{
				@"ok": @YES,
				@"authenticated": @YES,
				@"dsid": wf_safe_nsstr(sess.dsid.c_str(), @""),
				@"pod": wf_safe_nsstr(sess.pod.c_str(), @""),
				@"storefront": wf_safe_nsstr(sess.storefront.c_str(), @""),
			});
		}
		bool needs2fa = (errCode == "-22947") ||
		    (failStr.empty() && custMsg == "MZFinance.BadLogin.Configurator_message");
		return reply_dict(401, @{
			@"ok": @NO,
			@"needs_2fa": @(needs2fa),
			@"failure_type": wf_safe_nsstr(failStr.c_str(), @""),
			@"error": wf_safe_nsstr((needs2fa ? "2FA code required" :
			    (custMsg.empty() ? "Store auth rejected" : custMsg)).c_str(), @"auth_rejected"),
		});
#endif
	}

	bool configurator_acquire(const std::vector<uint8_t> &body, std::vector<uint8_t> &plist_out,
	    int *status_out, std::string *err_out, bool *needs_auth_out, std::vector<uint64_t> *bundle_out) {
		plist_out.clear();
		if (bundle_out) bundle_out->clear();
		if (status_out) *status_out = 500;
		if (needs_auth_out) *needs_auth_out = false;
#if !WF_ANI_HAS_KBSYNC
		(void)body;
		if (status_out) *status_out = 501;
		if (err_out) *err_out = "kbsync_not_in_apple_auth";
		return false;
#else
		id obj = [NSJSONSerialization JSONObjectWithData:[NSData dataWithBytes:body.data() length:body.size()] options:0 error:nil];
		if (![obj isKindOfClass:[NSDictionary class]]) {
			if (status_out) *status_out = 400;
			if (err_out) *err_out = "invalid JSON body";
			return false;
		}
		NSDictionary *j = (NSDictionary *)obj;
		uint64_t itemId = strtoull(wf_plist_scalar_str(j[@"item_id"]).c_str(), NULL, 10);
		if (itemId == 0) {
			if (status_out) *status_out = 400;
			if (err_out) *err_out = "missing item_id";
			return false;
		}
		std::string reqEvid = wf_plist_scalar_str(j[@"external_version_id"]);
		if (reqEvid == "0") reqEvid.clear();
		std::string reqDsid = wf_plist_scalar_str(j[@"dsid"]);
		std::string reqPod = wf_plist_scalar_str(j[@"pod"]);
		if (!reqPod.empty() && !wf_is_all_digits(reqPod)) reqPod = wf_extract_pod_from_host(reqPod);
		std::string reqSf = wf_plist_scalar_str(j[@"storefront"]);
		std::string reqTok = wf_plist_scalar_str(j[@"x_token"]);
		std::string reqCookie = wf_plist_scalar_str(j[@"cookie"]);
		bool autoPurchase = !([j[@"auto_purchase"] isKindOfClass:[NSNumber class]] && ![(NSNumber *)j[@"auto_purchase"] boolValue]);
		bool savedOnly = ([j[@"saved_session_only"] isKindOfClass:[NSNumber class]] && [(NSNumber *)j[@"saved_session_only"] boolValue]);

		std::string guid;
		uint8_t hw6[6] = { 0 };
		WfConfiguratorSession savedSess;
		pthread_mutex_lock(&mu);
		ensure_identity_locked();
		guid = store_guid;
		bool hw6_ok = hex_to_bytes(guid.c_str(), hw6, 6u);
		savedSess = cfg_session;
		pthread_mutex_unlock(&mu);
		if (!hw6_ok) {
			if (err_out) *err_out = "invalid store_guid";
			return false;
		}

		struct CredCand {
			const char *tag;
			bool is_saved;
			std::string dsid, token, pod, storefront, cookie_hdr;
		};
		std::vector<CredCand> cands;
		if (savedSess.valid() && (reqDsid.empty() || savedSess.dsid == reqDsid)) {
			cands.push_back({
				"cfg_session", true, savedSess.dsid, savedSess.password_token,
				savedSess.pod.empty() ? reqPod : savedSess.pod,
				savedSess.storefront.empty() ? (reqSf.empty() ? "143465-19,29" : reqSf) : savedSess.storefront,
				wf_format_cookie_map(savedSess.cookies),
			});
		}
		if (!savedOnly && !reqDsid.empty() && !reqTok.empty()) {
			cands.push_back({
				"store_xtoken", false, reqDsid, reqTok, reqPod,
				reqSf.empty() ? "143465-19,29" : reqSf, reqCookie,
			});
		}
		if (cands.empty()) {
			if (status_out) *status_out = 401;
			if (needs_auth_out) *needs_auth_out = true;
			if (err_out) *err_out = "no Store credentials available for Configurator acquire";
			return false;
		}

		uint8_t serial9[9] = { 0x54, 0xc8, 0xb0, 0xa9, 0x88, hw6[2], hw6[3], hw6[4], hw6[5] };
		NSString *serialB64 = [[NSData dataWithBytes:serial9 length:sizeof(serial9)] base64EncodedStringWithOptions:0];
		std::string lastErr = "Configurator acquire failed";
		bool anyAuthErr = false;

		for (const auto &cred : cands) {
			uint64_t dsidNum = strtoull(cred.dsid.c_str(), NULL, 10);
			if (dsidNum == 0) continue;
			std::string evid = reqEvid;
			if (evid.empty()) {
				std::string cc = wf_country_code_for_storefront(cred.storefront);
				evid = wf_lookup_ios_external_version(itemId, cc);
				if (evid.empty()) {
					auto bi = wf_lookup_bundle_items(itemId, cc);
					if (!bi.empty()) {
						if (bundle_out) *bundle_out = std::move(bi);
						if (status_out) *status_out = 502;
						if (err_out) *err_out = "app_bundle";
						return false;
					}
				}
			}
			std::string kbsyncB64;
			try {
				auto kb = apple_auth::generate_kbsync(dsidNum, apple_auth::ByteView(hw6, 6u));
				kbsyncB64 = apple_auth::base64(kb);
			} catch (const std::exception &e) {
				lastErr = std::string("kbsync failed: ") + e.what();
				continue;
			}
			auto make_hdrs = [&](NSString *ct) -> NSMutableDictionary * {
				NSMutableDictionary *h = [@{
					@"User-Agent": @kWfCfgUserAgent,
					@"Content-Type": ct,
					@"Accept": @"*/*",
					@"Accept-Language": @"en",
					@"X-Apple-Client-Application": @kWfCfgClientApp,
					@"X-Apple-TZ": @"0",
					@"X-Dsid": wf_safe_nsstr(cred.dsid.c_str(), @""),
					@"iCloud-DSID": wf_safe_nsstr(cred.dsid.c_str(), @""),
					@"X-Apple-Store-Front": wf_safe_nsstr(cred.storefront.c_str(), @""),
					@"X-Token": wf_safe_nsstr(cred.token.c_str(), @""),
				} mutableCopy];
				if (!cred.cookie_hdr.empty()) h[@"Cookie"] = wf_safe_nsstr(cred.cookie_hdr.c_str(), @"");
				NSDictionary *amd = get_store_amd_dict(false);
				if (amd) {
					for (NSString *k in @[ @"X-Apple-AMD", @"X-Apple-AMD-M", @"X-Apple-AMD-RINFO" ]) {
						if ([amd[k] isKindOfClass:[NSString class]] && [amd[k] length] > 0) h[k] = amd[k];
					}
				}
				return h;
			};
			auto post_amd = [&](NSString *uStr, NSString *ct, NSDictionary *pDict) -> WfHttpsReply {
				NSData *bData = wf_encode_xml_plist(pDict);
				WfHttpsReply r = wf_apple_https_req(@"POST", uStr, make_hdrs(ct), bData, false);
				bool needRe = (r.amd_action.length > 0);
				if (!needRe && r.status == 200 && r.body.length) {
					NSDictionary *doc = wf_parse_plist_dict(r.body);
					if (doc && wf_plist_scalar_str(doc[@"failureType"]) == "5392") needRe = true;
				}
				if (needRe) {
					(void)get_store_amd_dict(true);
					r = wf_apple_https_req(@"POST", uStr, make_hdrs(ct), bData, false);
				}
				return r;
			};
			auto try_extract = [&](const WfHttpsReply &resp, std::string &failOut, std::string &msgOut) -> bool {
				failOut.clear(); msgOut.clear();
				if (resp.status != 200 || !resp.body.length) {
					msgOut = "HTTP " + std::to_string(resp.status);
					return false;
				}
				NSDictionary *doc = wf_parse_plist_dict(resp.body);
				if (!doc) { msgOut = "not_plist"; return false; }
				failOut = wf_plist_scalar_str(doc[@"failureType"]);
				msgOut = wf_plist_scalar_str(doc[@"customerMessage"]);
				if (!failOut.empty()) return false;
				NSArray *songs = [doc[@"songList"] isKindOfClass:[NSArray class]] ? doc[@"songList"] : nil;
				if (!songs.count || ![songs[0] isKindOfClass:[NSDictionary class]]) return false;
				NSDictionary *it0 = songs[0];
				if (it0[@"dpInfo"] != nil || it0[@"dp-info"] != nil) { msgOut = "has_dpinfo"; return false; }
				NSString *uStr = [it0[@"URL"] isKindOfClass:[NSString class]] ? it0[@"URL"] : nil;
				NSURL *pu = uStr.length ? [NSURL URLWithString:uStr] : nil;
				if (!pu || ![pu.scheme.lowercaseString isEqualToString:@"https"] || !wf_is_apple_store_host(pu.host)) {
					msgOut = "bad_asset_url"; return false;
				}
				if ([pu.host.lowercaseString isEqualToString:@"osxapps.itunes.apple.com"]) {
					msgOut = "mac_asset"; return false;
				}
				NSMutableDictionary *norm = [doc mutableCopy];
				norm[@"status"] = @0;
				norm[@"jingleDocType"] = @"purchaseSuccess";
				if (!norm[@"dsPersonId"]) norm[@"dsPersonId"] = wf_safe_nsstr(cred.dsid.c_str(), @"");
				[norm removeObjectForKey:@"failureType"];
				[norm removeObjectForKey:@"dialog"];
				[norm removeObjectForKey:@"authorized"];
				NSData *enc = wf_encode_xml_plist(norm);
				if (!enc.length) return false;
				plist_out.assign((const uint8_t *)enc.bytes, (const uint8_t *)enc.bytes + enc.length);
				pthread_mutex_lock(&mu);
				cfg_hits++;
				pthread_mutex_unlock(&mu);
				return true;
			};
			auto run_ent = [&](std::string &fOut, std::string &mOut) -> bool {
				if (evid.empty()) { mOut = "no_evid"; return false; }
				NSString *u = [NSString stringWithFormat:@"%s?guid=%s", kWfEntDownloadUrl, guid.c_str()];
				NSDictionary *pl = @{
					@"creditDisplay": @"",
					@"guid": wf_safe_nsstr(guid.c_str(), @""),
					@"kbsync": wf_safe_nsstr(kbsyncB64.c_str(), @""),
					@"salableAdamId": [NSString stringWithFormat:@"%llu", (unsigned long long)itemId],
					@"serialNumber": serialB64,
					@"externalVersionId": wf_safe_nsstr(evid.c_str(), @""),
				};
				return try_extract(post_amd(u, @"application/x-www-form-urlencoded; charset=utf-8", pl), fOut, mOut);
			};
			auto run_free = [&](std::string &fOut, std::string &mOut) -> bool {
				NSString *host = cred.pod.empty() ? @"buy.itunes.apple.com"
				    : [NSString stringWithFormat:@"p%s-buy.itunes.apple.com", cred.pod.c_str()];
				NSString *u = [NSString stringWithFormat:@"https://%@/WebObjects/MZFinance.woa/wa/buyProduct", host];
				static const char *kPP[2] = { "STDQ", "GAME" };
				for (int pi = 0; pi < 2; pi++) {
					NSDictionary *pl = @{
						@"appExtVrsId": @"0", @"buyWithoutAuthorization": @"true",
						@"clientCorrelationKey": [[NSUUID UUID] UUIDString],
						@"guid": wf_safe_nsstr(guid.c_str(), @""),
						@"hasAskedToFulfillPreorder": @"true", @"hasBeenAuthedForBuy": @YES,
						@"hasDoneAgeCheck": @"true", @"needDiv": @"0",
						@"origPage": [NSString stringWithFormat:@"Software-%llu", (unsigned long long)itemId],
						@"origPageLocation": @"Buy", @"price": @"0",
						@"pricingParameters": wf_safe_nsstr(kPP[pi], @"STDQ"),
						@"productType": @"C", @"salableAdamId": @(itemId),
					};
					WfHttpsReply r = post_amd(u, @"application/x-apple-plist", pl);
					fOut.clear(); mOut.clear();
					if (r.status == 500) return true;
					if (r.status != 200 || !r.body.length) { mOut = "HTTP " + std::to_string(r.status); return false; }
					NSDictionary *doc = wf_parse_plist_dict(r.body);
					if (!doc) { mOut = "not_plist"; return false; }
					fOut = wf_plist_scalar_str(doc[@"failureType"]);
					mOut = wf_plist_scalar_str(doc[@"customerMessage"]);
					std::string jdt = wf_plist_scalar_str(doc[@"jingleDocType"]);
					bool st0 = ([doc[@"status"] isKindOfClass:[NSNumber class]] && [(NSNumber *)doc[@"status"] integerValue] == 0);
					if (fOut == "5002" || (fOut.empty() && jdt == "purchaseSuccess" && st0)) return true;
					if (fOut == "2059" && pi == 0) continue;
					return false;
				}
				return false;
			};
			std::string failCode, failMsg;
			auto run_ent_lic = [&]() -> bool {
				if (run_ent(failCode, failMsg)) return true;
				if (failCode != "9610" || !autoPurchase) return false;
				std::string pf, pm;
				if (!run_free(pf, pm)) { failCode = pf; failMsg = pm; return false; }
				return run_ent(failCode, failMsg);
			};
			if (run_ent_lic()) { if (status_out) *status_out = 200; return true; }
			if (!reqEvid.empty() && failCode.empty() && failMsg != "HTTP 401") {
				std::string iosEvid = wf_lookup_ios_external_version(itemId, wf_country_code_for_storefront(cred.storefront));
				if (!iosEvid.empty() && iosEvid != evid) {
					evid = iosEvid;
					if (run_ent_lic()) { if (status_out) *status_out = 200; return true; }
				}
			}
			auto is_auth_err = [](const std::string &c, const std::string &m) -> bool {
				return c == "1008" || c == "2034" || c == "2042" || c == "5002" ||
				       m == "HTTP 401" || m == "Your password has changed.";
			};
			auto rec_auth_err = [&](const std::string &c, const std::string &m) {
				anyAuthErr = true;
				lastErr = "auth failed (" + (!c.empty() ? c : m) + ")";
				if (cred.is_saved) erase_configurator_session(cred.token);
			};
			if (is_auth_err(failCode, failMsg)) { rec_auth_err(failCode, failMsg); continue; }

			/* Step 3: volumeStoreDownloadProduct fallback */
			{
				NSString *host = cred.pod.empty() ? @"buy.itunes.apple.com"
				    : [NSString stringWithFormat:@"p%s-buy.itunes.apple.com", cred.pod.c_str()];
				NSString *u = [NSString stringWithFormat:@"https://%@/WebObjects/MZFinance.woa/wa/volumeStoreDownloadProduct?guid=%s",
				    host, guid.c_str()];
				NSMutableDictionary *pl = [@{
					@"creditDisplay": @"", @"guid": wf_safe_nsstr(guid.c_str(), @""),
					@"salableAdamId": @(itemId), @"serialNumber": @"0",
				} mutableCopy];
				if (!evid.empty()) pl[@"externalVersionId"] = wf_safe_nsstr(evid.c_str(), @"");
				std::string vf, vm;
				if (try_extract(post_amd(u, @"application/x-apple-plist", pl), vf, vm)) {
					if (status_out) *status_out = 200;
					return true;
				}
				if (is_auth_err(vf, vm)) { rec_auth_err(vf, vm); continue; }
			}
			/* Step 4: DownloadDispatch /r/redownload fallback */
			{
				NSString *u = [NSString stringWithFormat:@"%s?guid=%s", kWfRedownloadUrl, guid.c_str()];
				NSMutableDictionary *pl = [@{
					@"creditDisplay": @"", @"guid": wf_safe_nsstr(guid.c_str(), @""),
					@"salableAdamId": @(itemId), @"serialNumber": @"0",
				} mutableCopy];
				if (!evid.empty()) pl[@"appExtVrsId"] = wf_safe_nsstr(evid.c_str(), @"");
				std::string rf, rm;
				if (try_extract(post_amd(u, @"application/x-apple-plist", pl), rf, rm)) {
					if (status_out) *status_out = 200;
					return true;
				}
				if (is_auth_err(rf, rm)) { rec_auth_err(rf, rm); continue; }
			}
			if (!failMsg.empty()) lastErr = failMsg;
			else if (!failCode.empty()) lastErr = "failureType=" + failCode;
		}
		if (status_out) *status_out = anyAuthErr ? 401 : 502;
		if (needs_auth_out) *needs_auth_out = anyAuthErr;
		if (err_out) *err_out = lastErr;
		return false;
#endif
	}

	std::string build_health_json(void) {
		pthread_mutex_lock(&mu);
		bool prov = (profile != nullptr);
		bool sprov = (store_profile != nullptr);
#if WF_ANI_HAS_KBSYNC
		bool sap_rdy = (sap != nullptr && sap->ready());
#else
		bool sap_rdy = false;
#endif
		bool cfg_auth = cfg_session.valid();
		int ghv = gsa_header_version;
		size_t md_cnt = md_profiles.size();
		std::string ri = wf_json_escape(routing_info);
		std::string sg = wf_json_escape(store_guid);
		pthread_mutex_unlock(&mu);
		std::string ver = wf_json_escape(apple_auth::version() ? apple_auth::version() : "unknown");
		std::string out;
		out.reserve(320u + ri.size() + ver.size() + sg.size());
		char head[288];
		snprintf(head, sizeof(head),
		    "{\"status\":\"ok\",\"provisioned\":%s,\"store_provisioned\":%s,\"sap_ready\":%s,"
		    "\"configurator_authenticated\":%s,\"gsa_header_version\":%d,"
		    "\"md_v1\":true,\"gsa_proxy\":true,\"kbsync\":%s,\"md_count\":%zu,\"rinfo\":\"",
		    prov ? "true" : "false", sprov ? "true" : "false",
		    sap_rdy ? "true" : "false", cfg_auth ? "true" : "false", ghv,
		    WF_ANI_HAS_KBSYNC ? "true" : "false", md_cnt);
		out += head;
		out += ri;
		out += "\",\"store_guid\":\"";
		out += sg;
		out += "\",\"version\":\"";
		out += ver;
		out += "\"}";
		return out;
	}
};

static AnisetteState g_state;

static void
send_all(int fd, const void *buf, size_t len)
{
	const uint8_t *p = (const uint8_t *)buf;
	size_t sent = 0u;
	while (sent < len) {
		ssize_t n = send(fd, p + sent, len - sent, 0);
		if (n < 0 && errno == EINTR) continue;
		if (n <= 0) break;
		sent += (size_t)n;
	}
}

static void
send_http_json(int cfd, int status, const char *reason, const std::string &body)
{
	char hdr[256];
	int n = snprintf(hdr, sizeof(hdr),
	    "HTTP/1.1 %d %s\r\n"
	    "Content-Type: application/json\r\n"
	    "Content-Length: %zu\r\n"
	    "Cache-Control: no-store\r\n"
	    "Connection: close\r\n\r\n",
	    status, reason, body.size());
	if (n > 0) {
		send_all(cfd, hdr, (size_t)n);
	}
	if (!body.empty()) {
		send_all(cfd, body.data(), body.size());
	}
}

static const char *
http_reason(int status)
{
	switch (status) {
	case 200: return "OK";
	case 400: return "Bad Request";
	case 403: return "Forbidden";
	case 404: return "Not Found";
	case 405: return "Method Not Allowed";
	case 413: return "Payload Too Large";
	case 500: return "Internal Server Error";
	case 501: return "Not Implemented";
	case 502: return "Bad Gateway";
	case 503: return "Service Unavailable";
	default: return "Error";
	}
}

static bool
path_is_endpoint(const char *path, const char *ep)
{
	size_t n = strlen(ep);
	return strncmp(path, ep, n) == 0 && (path[n] == '\0' || path[n] == '?');
}

static bool
recv_http_request(int cfd, std::string &method_out, std::string &path_out,
    std::vector<uint8_t> &body_out, int &err_status_out)
{
	method_out.clear();
	path_out.clear();
	body_out.clear();
	err_status_out = 400;

	std::vector<uint8_t> raw;
	raw.reserve(1024u);
	size_t hdr_end = 0u;
	char chunk[2048];

	/* Phase 1: loop recv() until \r\n\r\n header boundary arrives */
	while (!wf_ani_find_hdr_end((const char *)raw.data(), raw.size(), &hdr_end)) {
		if (raw.size() >= WF_ANI_MAX_HDR_BYTES) {
			err_status_out = 400;
			return false;
		}
		size_t want = sizeof(chunk);
		if (raw.size() + want > WF_ANI_MAX_HDR_BYTES) {
			want = WF_ANI_MAX_HDR_BYTES - raw.size();
		}
		ssize_t n = recv(cfd, chunk, want, 0);
		if (n < 0 && errno == EINTR) {
			if (g_stop) {
				err_status_out = 0;
				return false;
			}
			continue;
		}
		if (n <= 0) {
			err_status_out = (n == 0 && raw.empty()) ? 0 : 400;
			return false;
		}
		raw.insert(raw.end(), (const uint8_t *)chunk, (const uint8_t *)chunk + n);
	}

	/* Parse request line safely inside [0, hdr_end): reject NUL/control bytes & truncated paths */
	size_t rl_end = 0u;
	while (rl_end + 1u < hdr_end && !(raw[rl_end] == '\r' && raw[rl_end + 1u] == '\n')) {
		unsigned char c = raw[rl_end];
		if (c < 0x20u || c == 0x7fu) {
			err_status_out = 400;
			return false;
		}
		rl_end++;
	}
	const char *rl = (const char *)raw.data();
	size_t sp1 = 0u;
	while (sp1 < rl_end && rl[sp1] != ' ') sp1++;
	if (sp1 == 0u || sp1 > 15u || sp1 + 1u >= rl_end) {
		err_status_out = 400;
		return false;
	}
	size_t pstart = sp1 + 1u;
	size_t sp2 = pstart;
	while (sp2 < rl_end && rl[sp2] != ' ') sp2++;
	size_t plen = sp2 - pstart;
	if (plen == 0u || plen > 255u || rl[pstart] != '/') {
		err_status_out = 400;
		return false;
	}
	if (sp2 < rl_end) {
		size_t vstart = sp2 + 1u;
		if (rl_end - vstart < 7u || memcmp(rl + vstart, "HTTP/1.", 7u) != 0) {
			err_status_out = 400;
			return false;
		}
	}
	method_out.assign(rl, sp1);
	path_out.assign(rl + pstart, plen);

	if (!waffle::is_local_client_request(std::string_view((const char *)raw.data(), hdr_end))) {
		err_status_out = 403;
		return false;
	}

	size_t content_len = 0u;
	size_t max_body = (path_is_endpoint(path_out.c_str(), "/v1/gsa_proxy") ||
	                   path_is_endpoint(path_out.c_str(), "/v1/mescal-sign") ||
	                   path_is_endpoint(path_out.c_str(), "/sign"))
	    ? WF_ANI_MAX_PROXY_BODY_BYTES : WF_ANI_MAX_BODY_BYTES;
	if (!wf_ani_parse_content_length_limit((const char *)raw.data(), hdr_end, max_body, &content_len, &err_status_out)) {
		return false;
	}

	/* Phase 2: loop recv() until exact Content-Length body bytes are assembled */
	size_t total_need = hdr_end + content_len;
	while (raw.size() < total_need) {
		size_t remain = total_need - raw.size();
		size_t want = remain < sizeof(chunk) ? remain : sizeof(chunk);
		ssize_t n = recv(cfd, chunk, want, 0);
		if (n < 0 && errno == EINTR) {
			if (g_stop) {
				err_status_out = 0;
				return false;
			}
			continue;
		}
		if (n <= 0) {
			err_status_out = (n == 0 && raw.empty()) ? 0 : 400;
			return false;
		}
		raw.insert(raw.end(), (const uint8_t *)chunk, (const uint8_t *)chunk + n);
	}
	if (content_len > 0u) {
		body_out.assign(raw.begin() + (ptrdiff_t)hdr_end, raw.begin() + (ptrdiff_t)total_need);
	}
	return true;
}

static bool
parse_query_params(const char *path, uint64_t *dsid_out, uint32_t *sid_out, std::string *hw_out = NULL)
{
	if (dsid_out != NULL) *dsid_out = 0ULL;
	if (sid_out != NULL) *sid_out = 0u;
	if (hw_out != NULL) hw_out->clear();
	const char *q = strchr(path, '?');
	if (q == NULL) return true;
	q++;
	while (*q != '\0') {
		const char *amp = strchr(q, '&');
		size_t plen = amp != NULL ? (size_t)(amp - q) : strlen(q);
		if (plen > 5u && strncmp(q, "dsid=", 5u) == 0 && dsid_out != NULL) {
			uint64_t v = 0ULL;
			if (wf_ani_parse_positive_dsid(q + 5u, plen - 5u, &v)) {
				*dsid_out = v;
			}
		} else if (plen > 11u && strncmp(q, "session_id=", 11u) == 0 && sid_out != NULL) {
			uint32_t s = 0u;
			if (wf_ani_parse_u32_nonzero(q + 11u, plen - 11u, &s)) {
				*sid_out = s;
			}
		} else if (plen > 3u && strncmp(q, "hw=", 3u) == 0 && hw_out != NULL) {
			if (wf_ani_is_valid_hw_hex(q + 3u, plen - 3u)) {
				hw_out->assign(q + 3u, plen - 3u);
			}
		}
		if (!amp) break;
		q = amp + 1;
	}
	return true;
}

static void
handle_gsa_proxy_request(int cfd, const std::vector<uint8_t> &req_body)
{
	@autoreleasepool {
		int64_t t0 = wf_ani_monotonic_ms();
		if (req_body.empty()) {
			send_http_json(cfd, 400, "Bad Request", "{\"error\":\"empty_body\"}");
			return;
		}
		NSData *raw = [NSData dataWithBytes:req_body.data() length:req_body.size()];
		id obj = [NSJSONSerialization JSONObjectWithData:raw options:0 error:nil];
		if (![obj isKindOfClass:[NSDictionary class]]) {
			send_http_json(cfd, 400, "Bad Request", "{\"error\":\"invalid_json\"}");
			return;
		}
		NSDictionary *dict = (NSDictionary *)obj;
		id methodObj = dict[@"method"];
		id urlObj = dict[@"url"];
		if (![methodObj isKindOfClass:[NSString class]] || ![urlObj isKindOfClass:[NSString class]]) {
			send_http_json(cfd, 400, "Bad Request", "{\"error\":\"missing_method_or_url\"}");
			return;
		}
		NSString *method = [(NSString *)methodObj uppercaseString];
		if (![method isEqualToString:@"GET"] && ![method isEqualToString:@"POST"] &&
		    ![method isEqualToString:@"PUT"] && ![method isEqualToString:@"HEAD"]) {
			send_http_json(cfd, 405, "Method Not Allowed", "{\"error\":\"method_not_allowed\"}");
			return;
		}
		NSString *urlStr = (NSString *)urlObj;
		const char *urlC = urlStr.UTF8String;
		if (urlC == NULL || !wf_ani_url_is_gsa_proxy_allowed(urlC)) {
			send_http_json(cfd, 403, "Forbidden", "{\"error\":\"host_not_allowed\"}");
			return;
		}

		NSMutableDictionary<NSString *, NSString *> *cleanHdrs = [NSMutableDictionary dictionary];
		id hdrsObj = dict[@"headers"];
		if ([hdrsObj isKindOfClass:[NSDictionary class]]) {
			NSDictionary *hd = (NSDictionary *)hdrsObj;
			for (id k in hd) {
				if (![k isKindOfClass:[NSString class]]) continue;
				id v = hd[k];
				if (![v isKindOfClass:[NSString class]]) continue;
				const char *kc = [(NSString *)k UTF8String];
				const char *vc = [(NSString *)v UTF8String];
				if (kc == NULL || vc == NULL ||
				    !wf_ani_http_header_safe(kc, strlen(kc), true) ||
				    !wf_ani_http_header_safe(vc, strlen(vc), false)) {
					continue;
				}
				cleanHdrs[(NSString *)k] = (NSString *)v;
			}
		}

		NSData *upBody = nil;
		id bodyB64 = dict[@"body_b64"];
		if ([bodyB64 isKindOfClass:[NSString class]] && [(NSString *)bodyB64 length] > 0) {
			upBody = [[NSData alloc] initWithBase64EncodedString:(NSString *)bodyB64
			                                             options:NSDataBase64DecodingIgnoreUnknownCharacters];
			if (upBody == nil) {
				send_http_json(cfd, 400, "Bad Request", "{\"error\":\"invalid_body_b64\"}");
				return;
			}
		}

		char safePath[96];
		wf_ani_format_safe_path(urlC, safePath, sizeof(safePath));
		auto hdr_val_ci = [](NSDictionary *hd, NSString *key) -> NSString * {
			if (hd == nil || key == nil) return nil;
			for (id k in hd) {
				if ([k isKindOfClass:[NSString class]] &&
				    [(NSString *)k caseInsensitiveCompare:key] == NSOrderedSame) {
					id v = hd[k];
					return [v isKindOfClass:[NSString class]] ? (NSString *)v : nil;
				}
			}
			return nil;
		};
		if (strstr(safePath, "GsService2") != NULL) {
			NSString *ciHdr = hdr_val_ci(cleanHdrs, @"X-MMe-Client-Info");
			if (ciHdr.length > 0 && [ciHdr rangeOfString:@"Mac OS X"].location != NSNotFound) {
				NSArray *keys = [cleanHdrs allKeys];
				for (id k in keys) {
					if ([k isKindOfClass:[NSString class]] &&
					    [(NSString *)k caseInsensitiveCompare:@"User-Agent"] == NSOrderedSame) {
						[cleanHdrs removeObjectForKey:k];
					}
				}
				cleanHdrs[@"User-Agent"] = @WF_ANI_PROV_USER_AGENT;
			}
		}

		long upStatus = 0;
		NSDictionary *respHdrs = nil;
		NSArray<NSString *> *setCookies = nil;
		NSData *respData = https_apple_ipv4_ex(method, urlStr, cleanHdrs, upBody, &upStatus, &respHdrs, &setCookies);
		int64_t elapsed = wf_ani_monotonic_ms() - t0;

		/* Zero-PII diagnostic line: safe host+path (query stripped), status, body byte count, elapsed ms */
		fprintf(stderr, "[waffle_anisetted] gsa_proxy path=%s upstream_http=%ld resp_bytes=%lu cookies=%lu ms=%lld\n",
		    safePath, upStatus, (unsigned long)(respData != nil ? respData.length : 0u),
		    (unsigned long)(setCookies != nil ? setCookies.count : 0u), (long long)elapsed);
		auto sanitize_diag = [](NSString *src, char *dst, size_t cap, bool single_tok) {
			if (dst == NULL || cap == 0u) return;
			dst[0] = '\0';
			if (![src isKindOfClass:[NSString class]] || src.length == 0) {
				if (cap > 1u) { dst[0] = '-'; dst[1] = '\0'; }
				return;
			}
			const char *s = src.UTF8String;
			if (s == NULL) {
				if (cap > 1u) { dst[0] = '-'; dst[1] = '\0'; }
				return;
			}
			size_t pos = 0u;
			const char *p = s;
			while (*p != '\0' && pos + 1u < cap) {
				while (*p == ' ' || *p == '\t' || *p == '\r' || *p == '\n') {
					if (!single_tok && pos > 0u && dst[pos - 1u] != ' ' && pos + 1u < cap) {
						dst[pos++] = ' ';
					}
					p++;
				}
				if (*p == '\0') break;
				const char *ts = p;
				unsigned digits = 0u;
				unsigned max_digits = 0u;
				bool has_at = false;
				while (*p != '\0' && *p != ' ' && *p != '\t' && *p != '\r' && *p != '\n') {
					if (*p == '@') has_at = true;
					if (*p >= '0' && *p <= '9') {
						digits++;
						if (digits > max_digits) max_digits = digits;
					} else {
						digits = 0u;
					}
					p++;
				}
				size_t tlen = (size_t)(p - ts);
				if (has_at || max_digits >= 5u) {
					static const char kRed[] = "[R]";
					for (size_t ri = 0u; ri < 3u && pos + 1u < cap; ri++) dst[pos++] = kRed[ri];
				} else {
					for (size_t ti = 0u; ti < tlen && pos + 1u < cap; ti++) {
						unsigned char c = (unsigned char)ts[ti];
						if (c == '"' || c == '\\') continue;
						if (c >= 0x20u && c <= 0x7eu) dst[pos++] = (char)c;
					}
				}
				if (single_tok) break;
			}
			while (pos > 0u && dst[pos - 1u] == ' ') pos--;
			dst[pos] = '\0';
			if (pos == 0u && cap > 1u) { dst[0] = '-'; dst[1] = '\0'; }
		};
		if (upStatus >= 400L && strstr(safePath, "setup.icloud.com") != NULL) {
			char prev[44] = "-";
			if (respData.length > 0) {
				size_t plen = respData.length < 128u ? respData.length : 128u;
				NSString *rawStr = [[NSString alloc] initWithBytes:respData.bytes length:plen encoding:NSUTF8StringEncoding];
				if (rawStr != nil) {
					sanitize_diag(rawStr, prev, sizeof(prev), false);
				}
			}
			fprintf(stderr, "[waffle_anisetted] setup_err method=%s http=%ld path=%s body=\"%s\"\n",
			    method.UTF8String != NULL ? method.UTF8String : "?", upStatus, safePath, prev);
		}
		if (respData.length > 0 && strstr(safePath, "GsService2") != NULL) {
			/* Zero-PII request/response diagnostics: redact any token containing '@' or >=5 consecutive digits. */
			char reqO[28] = "-";
			char reqLoc[20] = "-";
			char uKind[8] = "-";
			char reqKeys[68] = "-";
			int devMatch = -1;
			int otpMatch = -1;
			int ciMatch = -1;
			int rinfoNum = -1;
			NSString *hdrLoc = hdr_val_ci(cleanHdrs, @"X-Apple-Locale");
			NSString *hdrDev = hdr_val_ci(cleanHdrs, @"X-Mme-Device-Id");
			NSString *hdrOtp = hdr_val_ci(cleanHdrs, @"X-Apple-I-MD");
			NSString *hdrCi = hdr_val_ci(cleanHdrs, @"X-MMe-Client-Info");
			if (hdrLoc.length > 0) sanitize_diag(hdrLoc, reqLoc, sizeof(reqLoc), true);
			if (upBody.length > 0) {
				id rpl = [NSPropertyListSerialization propertyListWithData:upBody options:0 format:NULL error:nil];
				if ([rpl isKindOfClass:[NSDictionary class]]) {
					NSDictionary *rd = (NSDictionary *)rpl;
					id reqD = [rd[@"Request"] isKindOfClass:[NSDictionary class]] ? rd[@"Request"] : rd;
					if ([reqD isKindOfClass:[NSDictionary class]]) {
						NSDictionary *rq = (NSDictionary *)reqD;
						NSArray *rkeys = [[rq allKeys] sortedArrayUsingComparator:^NSComparisonResult(id a, id b) {
							return [[a description] compare:[b description]];
						}];
						size_t kp = 0u;
						for (id k in rkeys) {
							if (![k isKindOfClass:[NSString class]]) continue;
							const char *ks = [(NSString *)k UTF8String];
							if (ks == NULL) continue;
							size_t kl = strlen(ks);
							if (kp + (kp ? 1u : 0u) + kl + 1u >= sizeof(reqKeys)) break;
							if (kp > 0u) reqKeys[kp++] = ',';
							memcpy(reqKeys + kp, ks, kl);
							kp += kl;
						}
						if (kp > 0u) reqKeys[kp] = '\0';
						id uObj = rq[@"u"];
						if ([uObj isKindOfClass:[NSString class]] && [(NSString *)uObj length] > 0) {
							const char *us = [(NSString *)uObj UTF8String];
							bool hasAt = false, allPhone = (us != NULL && us[0] != '\0');
							for (size_t ui = 0u; us != NULL && us[ui] != '\0'; ui++) {
								unsigned char c = (unsigned char)us[ui];
								if (c == '@') hasAt = true;
								if (!((c >= '0' && c <= '9') || c == '+' || c == '-' || c == ' ')) allPhone = false;
							}
							const char *uk = hasAt ? "email" : (allPhone ? "phone" : "other");
							snprintf(uKind, sizeof(uKind), "%s", uk);
						}
						id oObj = rq[@"o"];
						if ([oObj isKindOfClass:[NSString class]]) {
							sanitize_diag((NSString *)oObj, reqO, sizeof(reqO), true);
						}
						id cpdObj = rq[@"cpd"];
						if ([cpdObj isKindOfClass:[NSDictionary class]]) {
							NSDictionary *cpd = (NSDictionary *)cpdObj;
							if (strcmp(reqLoc, "-") == 0) {
								NSString *cloc = hdr_val_ci(cpd, @"loc");
								if (cloc.length > 0) sanitize_diag(cloc, reqLoc, sizeof(reqLoc), true);
							}
							NSString *cdev = hdr_val_ci(cpd, @"X-Mme-Device-Id");
							if (cdev.length > 0 && hdrDev.length > 0) {
								devMatch = [cdev isEqualToString:hdrDev] ? 1 : 0;
							}
							NSString *cotp = hdr_val_ci(cpd, @"X-Apple-I-MD");
							if (cotp.length > 0 && hdrOtp.length > 0) {
								otpMatch = [cotp isEqualToString:hdrOtp] ? 1 : 0;
							}
							NSString *cci = hdr_val_ci(cpd, @"X-MMe-Client-Info");
							if (cci.length > 0 && hdrCi.length > 0) {
								ciMatch = [cci isEqualToString:hdrCi] ? 1 : 0;
							}
							for (id ck in cpd) {
								if ([ck isKindOfClass:[NSString class]] &&
								    [(NSString *)ck caseInsensitiveCompare:@"X-Apple-I-MD-RINFO"] == NSOrderedSame) {
									rinfoNum = [cpd[ck] isKindOfClass:[NSNumber class]] ? 1 : 0;
									break;
								}
							}
						}
					}
				}
			}
			id pl = [NSPropertyListSerialization propertyListWithData:respData options:0 format:NULL error:nil];
			if ([pl isKindOfClass:[NSDictionary class]]) {
				id r = ((NSDictionary *)pl)[@"Response"];
				id st = [r isKindOfClass:[NSDictionary class]] ? ((NSDictionary *)r)[@"Status"] : nil;
				if ([st isKindOfClass:[NSDictionary class]]) {
					NSDictionary *sd = (NSDictionary *)st;
					long long ec = [sd[@"ec"] respondsToSelector:@selector(longLongValue)] ? [sd[@"ec"] longLongValue] : 0LL;
					long long hsc = [sd[@"hsc"] respondsToSelector:@selector(longLongValue)] ? [sd[@"hsc"] longLongValue] : 0LL;
					char auBuf[36] = "-";
					char emBuf[96] = "-";
					if ([sd[@"au"] isKindOfClass:[NSString class]]) {
						sanitize_diag((NSString *)sd[@"au"], auBuf, sizeof(auBuf), true);
					}
					if ([sd[@"em"] isKindOfClass:[NSString class]]) {
						sanitize_diag((NSString *)sd[@"em"], emBuf, sizeof(emBuf), false);
					}
					fprintf(stderr,
					    "[waffle_anisetted] gsa_status path=%s req_o=%s ec=%lld hsc=%lld au=%s loc=%s dev_m=%d otp_m=%d ci_m=%d rinfo_num=%d u_kind=%s req_keys=%s em=\"%s\"\n",
					    safePath, reqO, ec, hsc, auBuf, reqLoc, devMatch, otpMatch, ciMatch, rinfoNum, uKind, reqKeys, emBuf);
				}
			}
		}

		if (upStatus < 100L || upStatus > 599L || respData == nil) {
			send_http_json(cfd, 502, "Bad Gateway", "{\"error\":\"upstream_failed\"}");
			return;
		}
		NSString *respB64 = respData.length > 0 ? [respData base64EncodedStringWithOptions:0] : @"";
		NSDictionary *outObj = @{
			@"status": @(upStatus),
			@"headers": respHdrs != nil ? respHdrs : @{},
			@"set_cookies": setCookies != nil ? setCookies : @[],
			@"body_b64": respB64 != nil ? respB64 : @"",
		};
		NSData *outJson = [NSJSONSerialization dataWithJSONObject:outObj options:0 error:nil];
		if (!outJson.length) {
			send_http_json(cfd, 500, "Internal Server Error", "{\"error\":\"encode_failed\"}");
			return;
		}
		std::string outStr((const char *)outJson.bytes, outJson.length);
		send_http_json(cfd, 200, "OK", outStr);
	}
}

static void
send_http_bytes(int cfd, int status, const char *reason, const char *ctype,
    const void *data, size_t len)
{
	char hdr[256];
	int n = snprintf(hdr, sizeof(hdr),
	    "HTTP/1.1 %d %s\r\n"
	    "Content-Type: %s\r\n"
	    "Content-Length: %zu\r\n"
	    "Cache-Control: no-store\r\n"
	    "Connection: close\r\n\r\n",
	    status, reason, ctype, len);
	if (n > 0) send_all(cfd, hdr, (size_t)n);
	if (data && len > 0) send_all(cfd, data, len);
}

static waffle::ClientLimiter g_ani_client_limiter;

static void
handle_client(int cfd)
{
	@autoreleasepool {
		struct timeval tv = { 30, 0 };
		(void)setsockopt(cfd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
		(void)setsockopt(cfd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));

		std::string method_str, path_str;
		std::vector<uint8_t> req_body;
		int err_st = 400;
		if (!recv_http_request(cfd, method_str, path_str, req_body, err_st)) {
			if (err_st != 0) {
				const char *ebody = (err_st == 403) ? "{\"error\":\"forbidden\"}"
				    : (err_st == 413 ? "{\"error\":\"payload_too_large\"}" : "{\"error\":\"bad_request\"}");
				send_http_json(cfd, err_st, http_reason(err_st), ebody);
			}
			close(cfd);
			return;
		}
		const char *method = method_str.c_str();
		const char *path = path_str.c_str();

		if (strcmp(path, "/health") == 0) {
			send_http_json(cfd, 200, "OK", g_state.build_health_json());
			close(cfd);
			return;
		}
		/* Multi-IPv4 HTTPS relay restricted strictly to Apple/iCloud auth hosts */
		if (path_is_endpoint(path, "/v1/gsa_proxy")) {
			if (strcmp(method, "POST") != 0) {
				send_http_json(cfd, 405, "Method Not Allowed", "{\"error\":\"method_not_allowed\"}");
				close(cfd);
				return;
			}
			handle_gsa_proxy_request(cfd, req_body);
			close(cfd);
			return;
		}
		/* Store SAP-200 Mescal signing (/v1/mescal-sign and /sign) */
		if (path_is_endpoint(path, "/v1/mescal-sign") || path_is_endpoint(path, "/sign")) {
			if (strcmp(method, "POST") != 0) {
				send_http_json(cfd, 405, "Method Not Allowed", "{\"error\":\"method_not_allowed\"}");
				close(cfd);
				return;
			}
			std::vector<uint8_t> sig;
			std::string serr;
			if (g_state.mescal_sign(req_body, sig, &serr) && !sig.empty()) {
				send_http_bytes(cfd, 200, "OK", "application/octet-stream", sig.data(), sig.size());
			} else {
				send_http_json(cfd, 503, "Service Unavailable",
				    "{\"ok\":false,\"error\":\"" + wf_json_escape(serr.empty() ? "mescal_failed" : serr) + "\"}");
			}
			close(cfd);
			return;
		}
		/* Apple Configurator session & iOS-only App Store fallback */
		if (path_is_endpoint(path, "/v1/configurator/status")) {
			send_http_json(cfd, 200, "OK", g_state.build_configurator_status_json());
			close(cfd);
			return;
		}
		if (path_is_endpoint(path, "/v1/configurator/erase")) {
			if (strcmp(method, "POST") != 0) {
				send_http_json(cfd, 405, "Method Not Allowed", "{\"error\":\"method_not_allowed\"}");
				close(cfd);
				return;
			}
			g_state.erase_configurator_session();
			send_http_json(cfd, 200, "OK", "{\"ok\":true,\"status\":\"erased\"}");
			close(cfd);
			return;
		}
		if (path_is_endpoint(path, "/v1/configurator/auth")) {
			if (strcmp(method, "POST") != 0) {
				send_http_json(cfd, 405, "Method Not Allowed", "{\"error\":\"method_not_allowed\"}");
				close(cfd);
				return;
			}
			int st = 500;
			std::string rjson = g_state.configurator_auth_json(req_body, &st);
			send_http_json(cfd, st, http_reason(st), rjson);
			close(cfd);
			return;
		}
		if (path_is_endpoint(path, "/v1/configurator/acquire")) {
			if (strcmp(method, "POST") != 0) {
				send_http_json(cfd, 405, "Method Not Allowed", "{\"error\":\"method_not_allowed\"}");
				close(cfd);
				return;
			}
			std::vector<uint8_t> plist;
			std::vector<uint64_t> bundle;
			std::string cerr;
			int st = 500;
			bool needsAuth = false;
			if (g_state.configurator_acquire(req_body, plist, &st, &cerr, &needsAuth, &bundle) &&
			    !plist.empty()) {
				send_http_bytes(cfd, 200, "OK", "application/xml", plist.data(), plist.size());
			} else {
				NSMutableDictionary *errObj = [@{
					@"ok": @NO,
					@"needs_auth": @(needsAuth),
					@"error": wf_safe_nsstr(cerr.c_str(), @"acquire_failed"),
				} mutableCopy];
				if (!bundle.empty()) {
					NSMutableArray *arr = [NSMutableArray arrayWithCapacity:bundle.size()];
					for (uint64_t bid : bundle) [arr addObject:@(bid)];
					errObj[@"bundle_items"] = arr;
				}
				NSData *ej = [NSJSONSerialization dataWithJSONObject:errObj options:0 error:nil];
				std::string es = ej.length ? std::string((const char *)ej.bytes, ej.length) : "{\"ok\":false}";
				send_http_json(cfd, st, http_reason(st), es);
			}
			close(cfd);
			return;
		}
		/* FairPlay Store kbsync endpoint (/kbsync and /v1/kbsync) */
		if (path_is_endpoint(path, "/kbsync") || path_is_endpoint(path, "/v1/kbsync")) {
			if (strcmp(method, "GET") != 0) {
				send_http_json(cfd, 405, "Method Not Allowed", "{\"error\":\"method_not_allowed\"}");
				close(cfd);
				return;
			}
			uint64_t dsid = 0ULL;
			std::string hw_opt;
			(void)parse_query_params(path, &dsid, NULL, &hw_opt);
			if (dsid == 0ULL) {
				send_http_json(cfd, 400, "Bad Request", "{\"error\":\"invalid_dsid\"}");
				close(cfd);
				return;
			}
			std::string body;
			int st = g_state.build_kbsync_json(dsid, hw_opt, body);
			send_http_json(cfd, st, http_reason(st), body);
			close(cfd);
			return;
		}
		/* Store V1 MD (per-DSID) endpoints */
		if (path_is_endpoint(path, "/md")) {
			uint64_t dsid = 0ULL;
			(void)parse_query_params(path, &dsid, NULL);
			if (dsid == 0ULL) {
				send_http_json(cfd, 400, "Bad Request", "{\"error\":\"invalid_dsid\"}");
				close(cfd);
				return;
			}
			if (strcmp(method, "DELETE") == 0) {
				g_state.erase_md_profile(dsid);
				send_http_json(cfd, 200, "OK", "{\"status\":\"erased\"}");
				close(cfd);
				return;
			}
			std::string body;
			int st = g_state.build_md_headers_json(dsid, body);
			send_http_json(cfd, st, http_reason(st), body);
			close(cfd);
			return;
		}
		if (path_is_endpoint(path, "/md/start")) {
			if (strcmp(method, "POST") != 0) {
				send_http_json(cfd, 405, "Method Not Allowed", "{\"error\":\"method_not_allowed\"}");
				close(cfd);
				return;
			}
			uint64_t dsid = 0ULL;
			(void)parse_query_params(path, &dsid, NULL);
			if (dsid == 0ULL) {
				send_http_json(cfd, 400, "Bad Request", "{\"error\":\"invalid_dsid\"}");
				close(cfd);
				return;
			}
			std::string body;
			int st = g_state.start_provisioning_json(dsid, false, req_body, body);
			send_http_json(cfd, st, http_reason(st), body);
			close(cfd);
			return;
		}
		if (path_is_endpoint(path, "/md/finish")) {
			if (strcmp(method, "POST") != 0) {
				send_http_json(cfd, 405, "Method Not Allowed", "{\"error\":\"method_not_allowed\"}");
				close(cfd);
				return;
			}
			uint64_t dsid = 0ULL;
			uint32_t sid = 0u;
			(void)parse_query_params(path, &dsid, &sid);
			if (dsid == 0ULL || sid == 0u) {
				send_http_json(cfd, 400, "Bad Request", "{\"error\":\"invalid_dsid_or_session\"}");
				close(cfd);
				return;
			}
			std::string body;
			int st = g_state.finish_provisioning_json(dsid, false, sid, req_body, body);
			send_http_json(cfd, st, http_reason(st), body);
			close(cfd);
			return;
		}
		if (path_is_endpoint(path, "/md/erase")) {
			if (strcmp(method, "POST") != 0) {
				send_http_json(cfd, 405, "Method Not Allowed", "{\"error\":\"method_not_allowed\"}");
				close(cfd);
				return;
			}
			uint64_t dsid = 0ULL;
			(void)parse_query_params(path, &dsid, NULL);
			if (dsid == 0ULL) {
				send_http_json(cfd, 400, "Bad Request", "{\"error\":\"invalid_dsid\"}");
				close(cfd);
				return;
			}
			g_state.erase_md_profile(dsid);
			send_http_json(cfd, 200, "OK", "{\"status\":\"erased\"}");
			close(cfd);
			return;
		}
		/* Store V1.5 AMD (dsid=-1) server-driven provisioning & erase endpoints */
		if (path_is_endpoint(path, "/store/start")) {
			if (strcmp(method, "POST") != 0) {
				send_http_json(cfd, 405, "Method Not Allowed", "{\"error\":\"method_not_allowed\"}");
				close(cfd);
				return;
			}
			std::string body;
			int st = g_state.start_provisioning_json(UINT64_MAX, true, req_body, body);
			send_http_json(cfd, st, http_reason(st), body);
			close(cfd);
			return;
		}
		if (path_is_endpoint(path, "/store/finish")) {
			if (strcmp(method, "POST") != 0) {
				send_http_json(cfd, 405, "Method Not Allowed", "{\"error\":\"method_not_allowed\"}");
				close(cfd);
				return;
			}
			uint32_t sid = 0u;
			(void)parse_query_params(path, NULL, &sid);
			if (sid == 0u) {
				send_http_json(cfd, 400, "Bad Request", "{\"error\":\"invalid_session\"}");
				close(cfd);
				return;
			}
			std::string body;
			int st = g_state.finish_provisioning_json(UINT64_MAX, true, sid, req_body, body);
			send_http_json(cfd, st, http_reason(st), body);
			close(cfd);
			return;
		}
		if (path_is_endpoint(path, "/store/erase")) {
			if (strcmp(method, "POST") != 0) {
				send_http_json(cfd, 405, "Method Not Allowed", "{\"error\":\"method_not_allowed\"}");
				close(cfd);
				return;
			}
			g_state.erase_store_profile();
			send_http_json(cfd, 200, "OK", "{\"status\":\"erased\"}");
			close(cfd);
			return;
		}
		bool reprov = (path_is_endpoint(path, "/reprovision") || strstr(path, "reprovision=1") != NULL);
		bool force_override = wf_ani_query_has_force(path);
		if (path_is_endpoint(path, "/store")) {
			if (reprov) {
				fprintf(stderr, "[waffle_anisetted] store reprovision requested (path=%s)\n", path);
			}
			std::string body = g_state.build_store_headers_json(reprov);
			if (!body.empty()) {
				send_http_json(cfd, 200, "OK", body);
			} else {
				send_http_json(cfd, 503, "Service Unavailable", "{\"error\":\"store_provision_failed\"}");
			}
			close(cfd);
			return;
		}
		if (path_is_endpoint(path, "/") || path_is_endpoint(path, "/v1/headers") ||
		    path_is_endpoint(path, "/v1/anisette") || reprov) {
			std::string body = g_state.build_headers_json(reprov, force_override, path);
			if (!body.empty()) {
				send_http_json(cfd, 200, "OK", body);
			} else {
				send_http_json(cfd, 503, "Service Unavailable", "{\"error\":\"provision_failed\"}");
			}
			close(cfd);
			return;
		}
		send_http_json(cfd, 404, "Not Found", "{\"error\":\"not_found\"}");
		close(cfd);
	}
}

static int
run_self_check(uint16_t port)
{
	const char *ver = apple_auth::version();
	if (ver == NULL || ver[0] == '\0') {
		fprintf(stderr, "[waffle_anisetted] --check FAILED: empty apple_auth::version()\n");
		return 1;
	}
	printf("waffle_anisetted check: apple_auth=%s\n", ver);

	struct in_addr lo;
	lo.s_addr = htonl(INADDR_LOOPBACK);
	int fd = connect_nonblock_ms(lo, port, 500);
	if (fd >= 0) {
		const char req[] = "GET /health HTTP/1.1\r\nHost: 127.0.0.1\r\nConnection: close\r\n\r\n";
		send_all(fd, req, sizeof(req) - 1u);
		char resp[1024];
		size_t got = 0u;
		while (got + 1u < sizeof(resp)) {
			ssize_t n = recv(fd, resp + got, sizeof(resp) - 1u - got, 0);
			if (n < 0 && errno == EINTR) continue;
			if (n <= 0) break;
			got += (size_t)n;
		}
		close(fd);
		resp[got] = '\0';
		size_t hend = 0u;
		long code = 0L;
		if (wf_ani_find_hdr_end(resp, got, &hend) &&
		    wf_ani_parse_http_status_line(resp, hend, &code) && code == 200L) {
			printf("health(127.0.0.1:%u): %s\n", (unsigned)port, resp + hend);
		} else {
			printf("health(127.0.0.1:%u): unexpected response (http=%ld)\n", (unsigned)port, code);
		}
	} else {
		printf("health(127.0.0.1:%u): daemon not listening (offline check OK)\n", (unsigned)port);
	}
	return 0;
}

int
main(int argc, char **argv)
{
	setvbuf(stdout, NULL, _IONBF, 0);
	setvbuf(stderr, NULL, _IONBF, 0);
	signal(SIGPIPE, SIG_IGN);
	/* Use sigaction without SA_RESTART so SIGTERM/SIGINT immediately wakes infinite poll(-1) */
	struct sigaction sa_term;
	memset(&sa_term, 0, sizeof(sa_term));
	sa_term.sa_handler = handle_signal;
	sa_term.sa_flags = 0;
	(void)sigaction(SIGTERM, &sa_term, NULL);
	(void)sigaction(SIGINT, &sa_term, NULL);

	uint16_t port = WF_ANI_DEFAULT_PORT;
	bool check_only = false;
	for (int i = 1; i < argc; i++) {
		if (strcmp(argv[i], "--port") == 0 && i + 1 < argc) {
			unsigned long p = strtoul(argv[++i], NULL, 10);
			if (p > 0 && p <= 65535) port = (uint16_t)p;
		} else if (strcmp(argv[i], "--state-dir") == 0 && i + 1 < argc) {
			g_state.state_dir = argv[++i];
		} else if (strcmp(argv[i], "--check") == 0) {
			check_only = true;
		}
	}

	if (check_only) {
		return run_self_check(port);
	}

	bool has_prov = false;
	bool has_store = false;
	@autoreleasepool {
		pthread_mutex_lock(&g_state.mu);
		g_state.load_from_disk_locked();
		has_prov = (g_state.profile != nullptr);
		has_store = (g_state.store_profile != nullptr);
		pthread_mutex_unlock(&g_state.mu);
	}

	int lfd = socket(AF_INET, SOCK_STREAM, 0);
	if (lfd < 0) {
		perror("socket");
		return 1;
	}
	wf_set_socket_flags(lfd);
	int one = 1;
	(void)setsockopt(lfd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));

	struct sockaddr_in sa;
	memset(&sa, 0, sizeof(sa));
	sa.sin_family = AF_INET;
	sa.sin_port = htons(port);
	sa.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
	if (bind(lfd, (struct sockaddr *)&sa, sizeof(sa)) != 0) {
		fprintf(stderr, "[waffle_anisetted] bind 127.0.0.1:%u failed: %s\n", (unsigned)port, strerror(errno));
		close(lfd);
		return 2;
	}
	if (listen(lfd, 16) != 0) {
		perror("listen");
		close(lfd);
		return 3;
	}
	{
		char ready_msg[128];
		int n = snprintf(ready_msg, sizeof(ready_msg),
		    "waffle_anisetted: listening 127.0.0.1:%u prov=%d store=%d md_v1=1\n",
		    (unsigned)port, has_prov ? 1 : 0, has_store ? 1 : 0);
		if (n > 0) {
			size_t len = (size_t)n < sizeof(ready_msg) ? (size_t)n : (sizeof(ready_msg) - 1u);
			(void)sysctlbyname("kern.annibale.say", NULL, NULL, ready_msg, len);
		}
	}
	fprintf(stderr, "[waffle_anisetted] listening on 127.0.0.1:%u state_dir=%s (apple-auth %s)\n",
	    (unsigned)port, g_state.state_dir.c_str(), apple_auth::version());

	while (!g_stop) {
		struct pollfd pfd;
		pfd.fd = lfd;
		pfd.events = POLLIN;
		pfd.revents = 0;
		/* Zero idle dark-standby timer wakeups (0.000/s): sleep indefinitely until request or SIGTERM */
		int pr = poll(&pfd, 1, -1);
		if (pr <= 0) continue;
		if ((pfd.revents & (POLLERR | POLLNVAL)) != 0 && (pfd.revents & POLLIN) == 0) {
			break;
		}
		int cfd = accept(lfd, NULL, NULL);
		if (cfd < 0) {
			if (errno == EMFILE || errno == ENFILE) {
				struct timespec nap = { 0, 50000000L };
				(void)nanosleep(&nap, NULL);
			}
			continue;
		}
		wf_set_socket_flags(cfd);
		if (!g_ani_client_limiter.try_acquire()) {
			waffle::reject_busy_client_json(cfd);
			continue;
		}
		pthread_attr_t attr;
		pthread_t tid;
		if (pthread_attr_init(&attr) == 0) {
			(void)pthread_attr_setdetachstate(&attr, PTHREAD_CREATE_DETACHED);
			int rc = pthread_create(&tid, &attr, [](void *arg) -> void * {
				int fd = (int)(intptr_t)arg;
				waffle::ClientSlot slot(g_ani_client_limiter);
				handle_client(fd);
				return NULL;
			}, (void *)(intptr_t)cfd);
			(void)pthread_attr_destroy(&attr);
			if (rc == 0) {
				continue;
			}
		}
		g_ani_client_limiter.release();
		close(cfd);
	}

	close(lfd);
	for (int i = 0; i < 40 && g_ani_client_limiter.active() > 0; i++) {
		struct timespec nap = { 0, 25000000L };
		(void)nanosleep(&nap, NULL);
	}
	fprintf(stderr, "[waffle_anisetted] clean shutdown\n");
	return 0;
}
