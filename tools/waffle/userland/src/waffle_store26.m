/*
 * libannibale-store26.dylib (tools/waffle/userland/src/waffle_store26.m):
 * AppleMediaServices storefront, MediaToken, PAT, Mescal/FairPlay guards,
 * promise-ABI, direct-HTTPS, non-SEP Keychain, cdpd guard, and Stage A on-device
 * Anisette (127.0.0.1:6969) compatibility bridge for OnePlus 12 (waffle / SM8650)
 * on iOS 26.6.2 (23G90).
 *
 * Strictly process-gated via getprogname():
 *   Store procs: appstored, AppStore, Games, Music, Podcasts, Books, AppleTV,
 *                Stocks, StocksWidget, itunesstored, amsengagementd, amsaccountsd,
 *                jetpackassetd, storekitd
 *   Auth/Account/UI daemons: accountsd, akd, Preferences, appleaccountd, ind,
 *                familycircled, AccountAuthenticationDialog, AuthKitUIService,
 *                AuthenticationServicesAgent
 *   FairPlay guard only: itunescloudd, absd
 *   CDP guard only: cdpd
 *   CloudKit C2/Persona + HTTP/3 opt-out + Keychain akpu->cku: cloudd
 *   Standalone APNs P12 loader + Keychain akpu->cku: apsd
 *   Keychain akpu->cku only: com.apple.sbd, ProtectedCloudKeySyncing,
 *                dataaccessd, calaccessd, cloudphotod, photolibraryd,
 *                bookdatastored, findmydeviced
 *
 * Public frameworks only (Foundation, CoreFoundation, Security, libobjc); zero PrivateFrameworks.
 */
#import <Foundation/Foundation.h>
#include <CoreFoundation/CoreFoundation.h>
#include <Security/Security.h>
#include <arpa/inet.h>
#include <dispatch/dispatch.h>
#include <dlfcn.h>
#include <errno.h>
#include <fcntl.h>
#include <mach/mach.h>
#include <mach-o/dyld.h>
#include <math.h>
#include <netinet/in.h>
#include <objc/message.h>
#include <objc/runtime.h>
#include <os/lock.h>
#include <os/log.h>
#include <poll.h>
#include <pthread.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/sysctl.h>
#include <time.h>
#include <unistd.h>
#include "waffle_account_observe.h"

#define WS_DEFAULT_STOREFRONT         "143465-19,29"
#define WS_BOOKS_STOREFRONT           "143441-1,29"
#define WS_FALLBACK_FP_DEVTYPE        "iPhone"
#define WS_AMS_REVERSE_PUSH_DISABLED  2L
#define WS_ANISETTE_DEFAULT_URL       "http://127.0.0.1:6969"
#define WS_ANISETTE_URL_PATH          "/private/var/waffle_anisetted/anisette_url.txt"
#define WS_ANISETTE_DEFAULT_RINFO     17106176ULL
#define WS_SAPD_SIGN_URL              "http://127.0.0.1:8099/sign"
#define WS_APPSTORE_PROXY_SENTINEL    "waffle-appstore-proxy"
#define WS_STOCKS_BRIDGE_SIG          "waffle-stocks-bridge-sig"
#define WS_WEB_JWT_UA                 "Mozilla/5.0 (iPhone; CPU iPhone OS 18_0 like Mac OS X) AppleWebKit/605.1.15 (KHTML, like Gecko) Version/18.0 Mobile/15E148 Safari/604.1"

static const char *const kWsAbsintheRequestsJSON =
    "[{\"criteria\":{\"path\":\"/buyProduct\",\"buyParams\":{\"addFunds\":\"true\"},\"host\":\"buy.itunes.apple.com\"},\"body\":true},"
    "{\"headers\":[\"X-Apple-I-Client-Time\"],\"criteria\":{\"regex\":\"^https://.*-?buy[.]itunes[.]apple[.]com.*/offers/device($|[?].*)\"},\"body\":true},"
    "{\"criteria\":{\"regex\":\"^(http|https)://.*-?buy[.]itunes[.]apple[.]com/commerce/adoption/eligibility.*\"},\"body\":true},"
    "{\"criteria\":{\"regex\":\"^(http|https)://.*-?buy[.]itunes[.]apple[.]com/WebObjects/MZFinance[.]woa/wa((/com[.]apple[.]jingle[.]app[.]finance[.]DirectAction)?)/adopt.*\"},\"body\":false,\"params\":[\"udid\",\"serial-no\"]},"
    "{\"criteria\":{\"regex\":\"^(http|https)://play[.]itunes[.]apple[.]com/WebObjects/MZPlay[.]woa/wa/eligibility/deviceAccountCheck.*\"},\"body\":true},"
    "{\"criteria\":{\"regex\":\"^(http|https)://musicstatus[.]itunes[.]apple[.]com/v1/eligibility/deviceAccountCheck.*\"},\"body\":true},"
    "{\"criteria\":{\"regex\":\"^(http|https)://mzstorekit(-sb)?[.]itunes[.]apple[.]com/inApps/v1/refund.*\"},\"body\":false,\"params\":[\"guid\"]},"
    "{\"criteria\":{\"path\":\"/v1/owl/signToken\",\"host\":\"news-client.apple.com\",\"params\":[\"udid\",\"serial-no\"]},\"body\":true},"
    "{\"criteria\":{\"path\":\"/account/reengagement/token/evaluate\"},\"body\":true},"
    "{\"criteria\":{\"path\":\"/adAttribution/reengagement/token/evaluate\"},\"body\":true},"
    "{\"criteria\":{\"regex\":\"^(http|https)://amp-api[.]apps-marketplace[.]apple[.]com/report/2/xp_app_install\"},\"body\":true}]";

static NSString *g_storefront = nil;
static NSString *g_fp_devtype = nil;
static os_unfair_lock g_lock = OS_UNFAIR_LOCK_INIT;
static const char *g_prog = "store";
static bool g_is_store_proc = false;
static bool g_is_appstore = false;
static bool g_is_music = false;
static bool g_is_podcasts = false;
static bool g_is_books = false;
static bool g_is_stocks = false;
static bool g_is_media_token_app = false;
static bool g_is_store_diag_proc = false;
static bool g_is_accountsd = false;
static bool g_is_akd = false;
static bool g_is_preferences = false;
static bool g_is_appleaccountd = false;
static bool g_is_auth_ui = false;
static bool g_is_aa_daemon = false;
static bool g_is_ind = false;
static bool g_is_fp_guard_only = false;
static bool g_is_cdpd = false;
static bool g_is_cloudd = false;
static bool g_is_apsd = false;
static bool g_is_webkit_auth_proc = false;
static bool g_is_auth_proxy_proc = false;
static bool g_fp_ipc_guard = false;
static bool g_needs_kc_compat = false;
static bool g_authcompat_active = false;
static volatile int g_sapd_native_ok = 0;
static _Thread_local int t_in_set_protocol_classes = 0;

static bool ws_has_native_api_token(void);
static void ws_attach_stocks_protocol(id cfg);
static void ws_configure_akd_session_config(id cfg);

static inline bool
ws_stocks_bridge_active(void)
{
	return g_is_stocks && !ws_has_native_api_token() &&
	       __atomic_load_n(&g_sapd_native_ok, __ATOMIC_ACQUIRE) == 0;
}

static volatile uint32_t g_late_image_epoch = 0u;
static volatile int g_in_add_image_register = 0;
static volatile int g_late_retry_armed = 0;
static _Thread_local int t_in_bundle_rehook = 0;

/* ARC-safe alloc/init function pointer typedefs */
typedef id (*ws_objc_alloc_fn_t)(id, SEL) __attribute__((ns_returns_retained));
typedef id (*ws_objc_init_fn_t)(__attribute__((ns_consumed)) id, SEL) __attribute__((ns_returns_retained));
typedef id (*ws_objc_init1_fn_t)(__attribute__((ns_consumed)) id, SEL, id) __attribute__((ns_returns_retained));
typedef id (*ws_mreq_init_fn_t)(__attribute__((ns_consumed)) id, SEL, NSURL *,
    NSURLRequestCachePolicy, NSTimeInterval) __attribute__((ns_returns_retained));
typedef id (*ws_fp_init_fn_t)(__attribute__((ns_consumed)) id, SEL, NSInteger, id,
    NSError *__autoreleasing *) __attribute__((ns_returns_retained));
typedef id (*ws_ssv_sap_init_fn_t)(__attribute__((ns_consumed)) id, SEL, NSInteger)
    __attribute__((ns_returns_retained));
typedef id (*ws_xpc_init_mach_fn_t)(__attribute__((ns_consumed)) id, SEL, id, NSUInteger)
    __attribute__((ns_returns_retained));
typedef id (*ws_xpc_init_ep_fn_t)(__attribute__((ns_consumed)) id, SEL, id)
    __attribute__((ns_returns_retained));
typedef id (*ws_media_tok_init_fn_t)(__attribute__((ns_consumed)) id, SEL, id, id, double, BOOL)
    __attribute__((ns_returns_retained));
typedef id (*ws_aa_resp_init_media_fn_t)(__attribute__((ns_consumed)) id, SEL, id, id, id)
    __attribute__((ns_returns_retained));
typedef id (*ws_ams_sess_init_fn_t)(__attribute__((ns_consumed)) id, SEL, id, id, id)
    __attribute__((ns_returns_retained));
typedef id (*ws_url_result_init4_fn_t)(__attribute__((ns_consumed)) id, SEL, id, id, id, id)
    __attribute__((ns_returns_retained));
typedef id (*ws_ckp_init_id_type_fn_t)(__attribute__((ns_consumed)) id, SEL, NSString *, NSUInteger)
    __attribute__((ns_returns_retained));
typedef struct { double x, y; } ws_cgpoint_t;
typedef struct { double w, h; } ws_cgsize_t;
typedef struct { ws_cgpoint_t origin; ws_cgsize_t size; } ws_cgrect_t;
typedef id (*ws_renderer_init_sz_fn_t)(__attribute__((ns_consumed)) id, SEL, ws_cgsize_t)
    __attribute__((ns_returns_retained));
typedef id (*ws_if_img_init_fn_t)(__attribute__((ns_consumed)) id, SEL, void *, double)
    __attribute__((ns_returns_retained));

/* Atomic acquire load for saved original IMPs (paired with release store before swizzle) */
#define WS_LOAD_ORIG(var) __atomic_load_n(&(var), __ATOMIC_ACQUIRE)

static void
ws_log(const char *msg)
{
	if (msg == NULL || msg[0] == '\0') return;
	os_log(OS_LOG_DEFAULT, "%{public}s", msg);
	size_t len = strlen(msg);
	if (len > 0u) {
		(void)sysctlbyname("kern.annibale.say", NULL, NULL, (void *)msg, len);
	}
}

static int64_t
ws_monotonic_ms(void)
{
	struct timespec ts;
	if (clock_gettime(CLOCK_MONOTONIC, &ts) == 0) {
		return (int64_t)ts.tv_sec * 1000LL + (int64_t)(ts.tv_nsec / 1000000L);
	}
	return (int64_t)time(NULL) * 1000LL;
}

static int
ws_open_retry(const char *path, int flags, mode_t mode)
{
	int fd;
	do {
		fd = open(path, flags, mode);
	} while (fd < 0 && errno == EINTR);
	return fd;
}

static int
ws_ascii_tolower(int c)
{
	return (c >= 'A' && c <= 'Z') ? (c + ('a' - 'A')) : c;
}

static bool
ws_nonempty_str(id obj)
{
	return [obj isKindOfClass:[NSString class]] && [(NSString *)obj length] > 0;
}

/* ============================================================================
 * Pure-C Policy & URL Helpers
 * ============================================================================ */

static bool
ws_anisette_sanitize_url(const char *raw, char *out, size_t cap, bool *explicit_off_out)
{
	if (explicit_off_out != NULL) *explicit_off_out = false;
	if (out != NULL && cap > 0u) out[0] = '\0';
	if (raw == NULL || out == NULL || cap < 16u) return false;

	const char *s = raw;
	while (*s == ' ' || *s == '\t' || *s == '\r' || *s == '\n') s++;
	if (*s == '\0' || *s == '#') return false;

	size_t len = 0u;
	while (s[len] != '\0' && s[len] != '\r' && s[len] != '\n') len++;
	while (len > 0u && (s[len - 1u] == ' ' || s[len - 1u] == '\t')) len--;
	if (len == 0u || len >= cap) return false;

	if (len == 3u && (s[0] == 'o' || s[0] == 'O') &&
	    (s[1] == 'f' || s[1] == 'F') && (s[2] == 'f' || s[2] == 'F')) {
		if (explicit_off_out != NULL) *explicit_off_out = true;
		return false;
	}

	bool is_http = (len >= 10u && strncmp(s, "http://", 7u) == 0);
	bool is_https = (len >= 11u && strncmp(s, "https://", 8u) == 0);
	if (!is_http && !is_https) return false;

	size_t host_off = is_https ? 8u : 7u;
	if (host_off >= len || s[host_off] == '/' || s[host_off] == ' ') return false;

	for (size_t i = 0u; i < len; i++) {
		unsigned char ch = (unsigned char)s[i];
		if (ch <= 0x20u || ch >= 0x7fu) return false;
	}

	memcpy(out, s, len);
	out[len] = '\0';
	return true;
}

static bool
ws_anisette_is_loopback_url(const char *url)
{
	if (url == NULL) return false;
	return strncmp(url, "http://127.0.0.1:", 17u) == 0 ||
	       strncmp(url, "http://localhost:", 17u) == 0;
}

static uint64_t
ws_anisette_parse_rinfo(const char *s)
{
	if (s == NULL || *s == '\0') return WS_ANISETTE_DEFAULT_RINFO;
	while (*s == ' ' || *s == '\t') s++;
	if (*s < '0' || *s > '9') return WS_ANISETTE_DEFAULT_RINFO;
	uint64_t val = 0ULL;
	while (*s >= '0' && *s <= '9') {
		uint64_t d = (uint64_t)(*s - '0');
		if (val > (UINT64_MAX - d) / 10ULL) return WS_ANISETTE_DEFAULT_RINFO;
		val = val * 10ULL + d;
		s++;
	}
	return val > 0ULL ? val : WS_ANISETTE_DEFAULT_RINFO;
}

static bool
ws_parse_u64_strict(const char *s, uint64_t *out)
{
	if (out != NULL) *out = 0ULL;
	if (s == NULL || *s < '0' || *s > '9') return false;
	uint64_t val = 0ULL;
	while (*s >= '0' && *s <= '9') {
		uint64_t d = (uint64_t)(*s - '0');
		if (val > (UINT64_MAX - d) / 10ULL) return false;
		val = val * 10ULL + d;
		s++;
	}
	if (*s != '\0' || val == 0ULL) return false;
	if (out != NULL) *out = val;
	return true;
}

static bool
ws_hdr_is_waffle_internal(const char *key)
{
	static const char k_pfx[] = "x-waffle-";
	if (key == NULL) return false;
	for (size_t i = 0u; i < sizeof(k_pfx) - 1u; i++) {
		if (key[i] == '\0' || ws_ascii_tolower((unsigned char)key[i]) != (unsigned char)k_pfx[i]) {
			return false;
		}
	}
	return true;
}

static bool
ws_gsa_prov_headers_valid(const char *ci, const char *did)
{
	if (ci == NULL || did == NULL || ci[0] == '\0' || did[0] == '\0') return false;
	for (size_t i = 0u; ci[i] != '\0'; i++) {
		unsigned char c = (unsigned char)ci[i];
		if (i >= 256u || c < 0x20u || c >= 0x7fu) return false;
	}
	if (strstr(ci, "<macOS;") != NULL) return false;
	for (size_t i = 0u; did[i] != '\0'; i++) {
		unsigned char c = (unsigned char)did[i];
		if (i >= 128u || c <= 0x20u || c >= 0x7fu) return false;
	}
	return true;
}

static bool
ws_url_is_gsa_host(const char *url)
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
	if (len < slen + 13u) return false;
	for (size_t i = 0u; i < slen; i++) {
		if (ws_ascii_tolower((unsigned char)url[i]) != (unsigned char)k_scheme[i]) {
			return false;
		}
	}
	const char *p = url + slen;
	static const char *const k_hosts[] = {
		"gsa.apple.com",
		"gsas.apple.com",
		"idmsa.apple.com",
		"iforgot.apple.com",
		"appleid.apple.com",
		"account.apple.com",
	};
	for (size_t hi = 0u; hi < sizeof(k_hosts) / sizeof(k_hosts[0]); hi++) {
		size_t hlen = strlen(k_hosts[hi]);
		if (len < slen + hlen) continue;
		bool eq = true;
		for (size_t i = 0u; i < hlen; i++) {
			if (ws_ascii_tolower((unsigned char)p[i]) != (unsigned char)k_hosts[hi][i]) {
				eq = false;
				break;
			}
		}
		if (eq) {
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

static bool
ws_url_is_interactive_apple_web_page(const char *url)
{
	if (url == NULL || url[0] == '\0') return false;
	static const char k_scheme[] = "https://";
	const size_t slen = sizeof(k_scheme) - 1u;
	size_t len = strlen(url);
	if (len < slen + 13u) return false;
	for (size_t i = 0u; i < slen; i++) {
		if (ws_ascii_tolower((unsigned char)url[i]) != (unsigned char)k_scheme[i]) {
			return false;
		}
	}
	const char *p = url + slen;
	static const char *const k_direct_hosts[] = {
		"iforgot.apple.com",
		"appleid.apple.com",
		"account.apple.com",
	};
	for (size_t hi = 0u; hi < sizeof(k_direct_hosts) / sizeof(k_direct_hosts[0]); hi++) {
		size_t hlen = strlen(k_direct_hosts[hi]);
		if (len < slen + hlen) continue;
		bool eq = true;
		for (size_t i = 0u; i < hlen; i++) {
			if (ws_ascii_tolower((unsigned char)p[i]) != (unsigned char)k_direct_hosts[hi][i]) {
				eq = false;
				break;
			}
		}
		if (eq) {
			const char *after = p + hlen;
			if (after[0] == ':' && after[1] == '4' && after[2] == '4' && after[3] == '3') after += 4;
			if (after[0] == '/' || after[0] == '?' || after[0] == '\0') return true;
		}
	}
	static const struct { const char *host; const char *path; } k_direct_prefixes[] = {
		{ "gsa.apple.com", "/iforgot" },
		{ "idmsa.apple.com", "/IDMSWebAuth" },
	};
	for (size_t pi = 0u; pi < sizeof(k_direct_prefixes) / sizeof(k_direct_prefixes[0]); pi++) {
		size_t hlen = strlen(k_direct_prefixes[pi].host);
		size_t plen = strlen(k_direct_prefixes[pi].path);
		if (len < slen + hlen + plen) continue;
		bool eq = true;
		for (size_t i = 0u; i < hlen; i++) {
			if (ws_ascii_tolower((unsigned char)p[i]) != (unsigned char)k_direct_prefixes[pi].host[i]) {
				eq = false;
				break;
			}
		}
		if (!eq) continue;
		const char *after = p + hlen;
		if (after[0] == ':' && after[1] == '4' && after[2] == '4' && after[3] == '3') after += 4;
		if (strncmp(after, k_direct_prefixes[pi].path, plen) == 0 &&
		    (after[plen] == '/' || after[plen] == '?' || after[plen] == '\0')) {
			return true;
		}
	}
	return false;
}

static bool
ws_url_is_gsa_proxy_host(const char *url)
{
	if (url == NULL || url[0] == '\0') return false;
	if (ws_url_is_interactive_apple_web_page(url)) return false;
	size_t len = 0u;
	for (; url[len] != '\0'; len++) {
		unsigned char c = (unsigned char)url[len];
		if (len >= 2048u || c <= 0x20u || c >= 0x7fu || c == '\\' || c == '@' || c == '#') {
			return false;
		}
	}
	static const char k_scheme[] = "https://";
	const size_t slen = sizeof(k_scheme) - 1u;
	if (len < slen + 13u) return false;
	for (size_t i = 0u; i < slen; i++) {
		if (ws_ascii_tolower((unsigned char)url[i]) != (unsigned char)k_scheme[i]) {
			return false;
		}
	}
	const char *p = url + slen;
	static const char *const k_hosts[] = {
		"gsa.apple.com",
		"gsas.apple.com",
		"idmsa.apple.com",
		"setup.icloud.com",
	};
	for (size_t hi = 0u; hi < sizeof(k_hosts) / sizeof(k_hosts[0]); hi++) {
		size_t hlen = strlen(k_hosts[hi]);
		if (len < slen + hlen) continue;
		bool eq = true;
		for (size_t i = 0u; i < hlen; i++) {
			if (ws_ascii_tolower((unsigned char)p[i]) != (unsigned char)k_hosts[hi][i]) {
				eq = false;
				break;
			}
		}
		if (eq) {
			const char *after = p + hlen;
			if (after[0] == ':' && after[1] == '4' && after[2] == '4' && after[3] == '3') {
				after += 4;
			}
			/* Leave the setup configuration bootstrap to NSURLSession,
			 * including its native headers, redirects and cache policy. */
			static const char init[] = "/configurations/init";
			if (strcmp(k_hosts[hi], "setup.icloud.com") == 0 &&
			    strncmp(after, init, sizeof(init)-1) == 0 &&
			    (after[sizeof(init)-1] == '\0' || after[sizeof(init)-1] == '?')) return false;
			if (after[0] == '/' || after[0] == '?' || after[0] == '\0') {
				return true;
			}
		}
	}
	/* Also allow strict *.icloud.com subdomains (no empty labels, no leading dot). */
	size_t hlen = 0u;
	size_t rem = len - slen;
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
		if (!bad_dot) {
			bool match = true;
			const char *sfx = p + (hlen - iclen);
			for (size_t i = 0u; i < iclen; i++) {
				if (ws_ascii_tolower((unsigned char)sfx[i]) != (unsigned char)k_icloud[i]) {
					match = false;
					break;
				}
			}
			if (match) {
				const char *after = p + hlen;
				if (after[0] == ':' && after[1] == '4' && after[2] == '4' && after[3] == '3') {
					after += 4;
				}
				if (after[0] == '/' || after[0] == '?' || after[0] == '\0') {
					return true;
				}
			}
		}
	}
	return false;
}

static bool
ws_url_is_icloud_host(const char *url)
{
	if (url == NULL || url[0] == '\0') return false;
	static const char k_https[] = "https://";
	const size_t slen = sizeof(k_https) - 1u;
	for (size_t i = 0u; i < slen; i++) {
		if (url[i] == '\0' || ws_ascii_tolower((unsigned char)url[i]) != (unsigned char)k_https[i]) {
			return false;
		}
	}
	const char *p = url + slen;
	size_t hlen = 0u;
	char host[128];
	while (p[hlen] != '\0' && p[hlen] != '/' && p[hlen] != '?' && p[hlen] != ':') {
		unsigned char c = (unsigned char)p[hlen];
		if (hlen + 1u >= sizeof(host)) return false;
		bool ok = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
		          (c >= '0' && c <= '9') || c == '.' || c == '-';
		if (!ok) return false;
		host[hlen++] = (char)ws_ascii_tolower(c);
	}
	host[hlen] = '\0';
	if (hlen < 10u || host[0] == '.' || host[0] == '-' ||
	    host[hlen - 1u] == '.' || host[hlen - 1u] == '-') {
		return false;
	}
	for (size_t i = 1u; i < hlen; i++) {
		if (host[i] == '.' && host[i - 1u] == '.') return false;
	}
	const char *rest = p + hlen;
	if (rest[0] == ':') {
		if (strncmp(rest, ":443", 4u) != 0) return false;
		rest += 4;
	}
	if (rest[0] != '\0' && rest[0] != '/' && rest[0] != '?') return false;
	for (size_t i = 0u; rest[i] != '\0'; i++) {
		unsigned char c = (unsigned char)rest[i];
		if (i >= 2048u || c <= 0x20u || c >= 0x7fu || c == '\\' || c == '#') return false;
	}
	if (strcmp(host, "icloud.com") == 0) return true;
	static const char k_suf[] = ".icloud.com";
	const size_t suflen = sizeof(k_suf) - 1u;
	return hlen > suflen && strcmp(host + (hlen - suflen), k_suf) == 0;
}

static bool
ws_url_is_aa_token_exchange(const char *url)
{
	if (url == NULL || url[0] == '\0') return false;
	size_t len = 0u;
	for (; url[len] != '\0'; len++) {
		unsigned char c = (unsigned char)url[len];
		if (len >= 2048u || c <= 0x20u || c >= 0x7fu || c == '\\' || c == '@' || c == '#') {
			return false;
		}
	}
	static const char k_pfx[] = "https://setup.icloud.com";
	const size_t plen = sizeof(k_pfx) - 1u;
	if (len < plen + 20u) return false;
	for (size_t i = 0u; i < plen; i++) {
		if (ws_ascii_tolower((unsigned char)url[i]) != (unsigned char)k_pfx[i]) return false;
	}
	const char *p = url + plen;
	if (p[0] == ':' && p[1] == '4' && p[2] == '4' && p[3] == '3') p += 4;
	static const char *const k_paths[] = {
		"/setup/iosbuddy/loginDelegates",
		"/setup/signin/v2/login",
		"/setup/login_or_create_account",
	};
	for (size_t i = 0u; i < sizeof(k_paths) / sizeof(k_paths[0]); i++) {
		size_t klen = strlen(k_paths[i]);
		if (strncmp(p, k_paths[i], klen) == 0 &&
		    (p[klen] == '\0' || p[klen] == '?' || p[klen] == '/')) {
			return true;
		}
	}
	return false;
}

static bool
ws_proc_wants_baa_hooks(void)
{
	return g_is_store_proc || g_is_accountsd || g_is_akd || g_is_preferences ||
	       g_is_appleaccountd || g_is_auth_ui || g_is_aa_daemon;
}

static bool
ws_proc_wants_aa_hooks(void)
{
	return g_is_preferences || g_is_appleaccountd || g_is_accountsd || g_is_aa_daemon;
}

static bool
ws_url_wants_aligned_identity(const char *url)
{
	if (url == NULL || url[0] == '\0') return false;
	if (ws_url_is_gsa_host(url)) return true;
	if (strstr(url, "/configurations/init") != NULL) return false;
	return ws_proc_wants_aa_hooks() && ws_url_is_icloud_host(url);
}

static bool
ws_strcasestr_ascii(const char *hay, const char *needle)
{
	if (hay == NULL || needle == NULL || needle[0] == '\0') return false;
	size_t nlen = strlen(needle);
	for (size_t i = 0u; hay[i] != '\0'; i++) {
		size_t j = 0u;
		while (j < nlen && hay[i + j] != '\0' &&
		       ws_ascii_tolower((unsigned char)hay[i + j]) == ws_ascii_tolower((unsigned char)needle[j])) {
			j++;
		}
		if (j == nlen) return true;
	}
	return false;
}

static bool
ws_host_should_disable_http3(const char *host)
{
	if (host == NULL || host[0] == '\0') return false;
	static const char *const k_patterns[] = {
		"amp-api",
		"mzstatic.com",
		"apps.apple.com",
		"music.apple.com",
		"itunes.apple.com",
		"podcasts.apple.com",
		"books.apple.com",
		"uts-api.itunes.apple.com",
		"stocks-data-service",
		"stocks-edge",
		"query1.finance.yahoo.com",
		"query2.finance.yahoo.com",
		"news-client",
		"apple-cloudkit",
		"icloud.com",
		"icloud-content.com",
		"init.itunes.apple.com",
		"bag.itunes.apple.com",
		"itunes-api.apple.com",
		"xp.apple.com",
		"gsa.apple.com",
		"gsas.apple.com",
		"idmsa.apple.com",
		"iforgot.apple.com",
		"appleid.apple.com",
		"account.apple.com",
	};
	for (size_t i = 0u; i < sizeof(k_patterns) / sizeof(k_patterns[0]); i++) {
		if (ws_strcasestr_ascii(host, k_patterns[i])) {
			return true;
		}
	}
	return false;
}

static bool
ws_is_blocked_fairplay_xpc(const char *service_name)
{
	if (service_name == NULL || service_name[0] == '\0') return false;
	return strcmp(service_name, "com.apple.fairplayd") == 0 ||
	       strncmp(service_name, "com.apple.fairplayd.", 20u) == 0 ||
	       strcmp(service_name, "com.apple.fpsd") == 0;
}

/* Diagnostic category only. Never emit user-controlled URL components. */
static void
ws_format_safe_url_path(const char *url, char *out, size_t cap)
{
	if (out == NULL || cap == 0u) return;
	const char *tag = "other";
	if (!url) tag = "none";
	else if (strstr(url, "/grandslam/GsService2/lookup")) tag = "lookup";
	else if (strstr(url, "/grandslam/GsService2")) tag = "gsa";
	else if (strstr(url, "/configurations/init")) tag = "setup";
	strlcpy(out, tag, cap);
}

/* Pure-C Web JS bundle URL & public ES256 JWT extractors (Music/Podcasts clean-room fallback) */
static bool
ws_is_js_path_char(unsigned char c)
{
	return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
	       (c >= '0' && c <= '9') || c == '.' || c == '_' || c == '-';
}

static bool
ws_is_b64url_char(unsigned char c)
{
	return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
	       (c >= '0' && c <= '9') || c == '_' || c == '-';
}

static bool
ws_is_host_char(unsigned char c)
{
	return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
	       (c >= '0' && c <= '9') || c == '.' || c == '-';
}

static bool
ws_host_is_apple_cdn(const char *host, size_t hlen)
{
	if (host == NULL || hlen < 9u || host[0] == '.' || host[0] == '-' ||
	    host[hlen - 1u] == '.' || host[hlen - 1u] == '-') {
		return false;
	}
	char low[128];
	if (hlen >= sizeof(low)) return false;
	for (size_t i = 0u; i < hlen; i++) {
		unsigned char c = (unsigned char)host[i];
		if (!ws_is_host_char(c)) return false;
		if (i > 0u && c == '.' && host[i - 1u] == '.') return false;
		low[i] = (char)ws_ascii_tolower(c);
	}
	low[hlen] = '\0';
	static const char k_apple[] = ".apple.com";
	static const char k_mz[] = ".mzstatic.com";
	if (hlen > sizeof(k_apple) - 1u &&
	    strcmp(low + (hlen - (sizeof(k_apple) - 1u)), k_apple) == 0) {
		return true;
	}
	if (hlen > sizeof(k_mz) - 1u &&
	    strcmp(low + (hlen - (sizeof(k_mz) - 1u)), k_mz) == 0) {
		return true;
	}
	return strcmp(low, "apple.com") == 0;
}

static bool
ws_extract_web_js_url(const char *html, size_t html_len, const char *app_host,
    char *out, size_t out_cap)
{
	if (out != NULL && out_cap > 0u) out[0] = '\0';
	if (html == NULL || html_len < 20u || app_host == NULL || app_host[0] == '\0' ||
	    out == NULL || out_cap < 48u) {
		return false;
	}
	static const char k_needle[] = "/assets/index";
	const size_t nlen = sizeof(k_needle) - 1u;

	for (int pass = 0; pass < 2; pass++) {
		size_t off = 0u;
		while (off + nlen + 4u <= html_len) {
			const char *hit = (const char *)memmem(html + off, html_len - off, k_needle, nlen);
			if (hit == NULL) break;
			size_t pos = (size_t)(hit - html);
			off = pos + nlen;
			if (pos + nlen >= html_len) break;
			char sep = html[pos + nlen];
			if (pass == 0) {
				if (sep != '~') continue;
			} else {
				if (sep != '.' && sep != '-') continue;
			}
			size_t end = pos + nlen + 1u;
			while (end < html_len && ws_is_js_path_char((unsigned char)html[end]) &&
			       (end - pos) < 256u) {
				end++;
			}
			size_t path_len = end - pos;
			if (path_len < nlen + 5u || memcmp(html + end - 3u, ".js", 3u) != 0) {
				continue;
			}
			if (end < html_len) {
				unsigned char next = (unsigned char)html[end];
				if (next != '"' && next != '\'' && next != '?' && next != ' ' &&
				    next != '>' && next != '\r' && next != '\n' && next != '\t') {
					continue;
				}
			}
			size_t start = pos;
			while (start > 0u && (pos - start) < 160u) {
				unsigned char c = (unsigned char)html[start - 1u];
				if (c == '"' || c == '\'' || c == ' ' || c == '\t' ||
				    c == '\r' || c == '\n' || c == '<' || c == '>' ||
				    c == '(' || c == '=') {
					break;
				}
				start--;
			}
			if (start < pos) {
				size_t pfx_len = pos - start;
				if (pfx_len > 8u && strncmp(html + start, "https://", 8u) == 0 &&
				    ws_host_is_apple_cdn(html + start + 8u, pfx_len - 8u)) {
					size_t full_len = end - start;
					if (full_len < out_cap) {
						memcpy(out, html + start, full_len);
						out[full_len] = '\0';
						return true;
					}
				}
				continue;
			}
			int w = snprintf(out, out_cap, "https://%s%.*s",
			    app_host, (int)path_len, html + pos);
			if (w > 0 && (size_t)w < out_cap) {
				return true;
			}
		}
	}
	return false;
}

static bool
ws_is_ascii_xdigit(unsigned char c)
{
	return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f') || (c >= 'A' && c <= 'F');
}

static bool
ws_extract_es256_jwt(const char *js, size_t js_len, char *out, size_t out_cap)
{
	if (out != NULL && out_cap > 0u) out[0] = '\0';
	if (js == NULL || js_len < 120u || out == NULL || out_cap < 121u) {
		return false;
	}
	static const char *const k_pfxs[] = {
		"eyJ0eXAiOiJKV1QiLCJhbGciOiJFUzI1Ni",
		"eyJhbGciOiJFUzI1Ni",
	};
	for (size_t pi = 0u; pi < sizeof(k_pfxs) / sizeof(k_pfxs[0]); pi++) {
		const char *pfx = k_pfxs[pi];
		const size_t pfx_len = strlen(pfx);
		size_t off = 0u;
		while (off + 120u <= js_len) {
			const char *hit = (const char *)memmem(js + off, js_len - off, pfx, pfx_len);
			if (hit == NULL) break;
			size_t pos = (size_t)(hit - js);
			off = pos + pfx_len;
			if (pos > 0u) {
				unsigned char prev = (unsigned char)js[pos - 1u];
				bool pct_esc = (pos >= 3u && js[pos - 3u] == '%' &&
				    ws_is_ascii_xdigit((unsigned char)js[pos - 2u]) && ws_is_ascii_xdigit(prev));
				if (!pct_esc && (ws_is_b64url_char(prev) || prev == '.')) {
					continue;
				}
			}
			size_t dot1 = 0u, dot2 = 0u;
			unsigned dots = 0u;
			size_t i = 0u;
			size_t max_scan = js_len - pos;
			if (max_scan > 1201u) max_scan = 1201u;
			for (; i < max_scan; i++) {
				unsigned char c = (unsigned char)hit[i];
				if (c == '.') {
					dots++;
					if (dots == 1u) dot1 = i;
					else if (dots == 2u) dot2 = i;
					else break;
				} else if (!ws_is_b64url_char(c)) {
					break;
				}
			}
			if (dots == 2u && i >= 120u && i <= 1200u && i < out_cap &&
			    dot1 >= pfx_len && dot2 > dot1 + 10u && i > dot2 + 20u) {
				memcpy(out, hit, i);
				out[i] = '\0';
				return true;
			}
		}
	}
	return false;
}

static bool
ws_is_valid_hw_hex(const char *s, size_t len)
{
	if (s == NULL || (len != 12u && len != 40u)) return false;
	for (size_t i = 0u; i < len; i++) {
		unsigned char c = (unsigned char)s[i];
		bool ok = (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f') || (c >= 'A' && c <= 'F');
		if (!ok) return false;
	}
	return true;
}

typedef enum {
	WS_SEARCH_NONE = 0,
	WS_SEARCH_APPS = 1,
	WS_SEARCH_HINTS = 2,
} ws_search_kind_t;

static ws_search_kind_t
ws_parse_appstore_search_path(const char *path, char *cc_out, size_t cc_cap)
{
	if (cc_out != NULL && cc_cap > 0u) cc_out[0] = '\0';
	if (path == NULL) return WS_SEARCH_NONE;
	static const char k_pfx[] = "/v1/catalog/";
	const size_t plen = sizeof(k_pfx) - 1u;
	if (strncmp(path, k_pfx, plen) != 0) return WS_SEARCH_NONE;
	const char *p = path + plen;
	const char *slash = strchr(p, '/');
	if (slash == NULL) return WS_SEARCH_NONE;
	size_t cclen = (size_t)(slash - p);
	if (cclen < 2u || cclen > 3u) return WS_SEARCH_NONE;
	char cc[4];
	for (size_t i = 0u; i < cclen; i++) {
		unsigned char c = (unsigned char)p[i];
		if (!((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z'))) {
			return WS_SEARCH_NONE;
		}
		cc[i] = (char)ws_ascii_tolower(c);
	}
	cc[cclen] = '\0';
	ws_search_kind_t kind = WS_SEARCH_NONE;
	if (strcmp(slash, "/search") == 0) {
		kind = WS_SEARCH_APPS;
	} else if (strcmp(slash, "/search/hints") == 0) {
		kind = WS_SEARCH_HINTS;
	} else {
		return WS_SEARCH_NONE;
	}
	if (cc_out != NULL && cc_cap > cclen) {
		memcpy(cc_out, cc, cclen + 1u);
	}
	return kind;
}

/* Pure-C Battery/Settings bundle matcher & battery health percent calculator (zero PII). */
static bool
ws_match_battery_bundle_name(const char *path, char *name_out, size_t name_cap)
{
	if (name_out != NULL && name_cap > 0u) name_out[0] = '\0';
	if (path == NULL || path[0] == '\0') return false;
	static const char *const k_tokens[] = {
		"BatteryUsageUI",
		"BatterySettingsExtension",
		"BatterySettingsIntentsExtension",
		"BatteryUIExtension",
		"BatteryHealth",
		"BatteryHealthUI",
		"BatterySettings",
		"BatteryCenter",
		"BatteryUI",
		"PowerUI",
		"CoreRepair",
		"CoreRepairKit",
		"SettingsBattery",
		"SettingsUI",
	};
	const char *base = strrchr(path, '/');
	base = (base != NULL && base[1] != '\0') ? (base + 1) : path;
	for (size_t i = 0u; i < sizeof(k_tokens) / sizeof(k_tokens[0]); i++) {
		const char *tok = k_tokens[i];
		size_t tlen = strlen(tok);
		const char *hit = path;
		while ((hit = strstr(hit, tok)) != NULL) {
			bool left_ok = (hit == path) || hit[-1] == '/' || hit[-1] == '_' || hit[-1] == '.';
			char after = hit[tlen];
			bool right_ok = (after == '\0' || after == '/' || after == '.' || after == '_');
			if (left_ok && right_ok) {
				if (name_out != NULL && name_cap > 1u) {
					size_t out_n = 0u;
					for (const char *p = base; *p != '\0' && out_n + 1u < name_cap && out_n < 63u; p++) {
						unsigned char c = (unsigned char)*p;
						if (c > 0x20u && c < 0x7fu && c != '\\' && c != '"') {
							name_out[out_n++] = (char)c;
						}
					}
					name_out[out_n] = '\0';
				}
				return true;
			}
			hit += tlen;
		}
	}
	return false;
}

static int
ws_compute_battery_health_pct(int explicit_pct, int nominal_mah, int raw_max_mah, int design_mah)
{
	if (explicit_pct > 0 && explicit_pct <= 100) {
		return explicit_pct;
	}
	if (design_mah > 0) {
		int cap = nominal_mah > 0 ? nominal_mah : raw_max_mah;
		if (cap > 0) {
			long long pct = ((long long)cap * 100LL + (long long)(design_mah / 2)) / (long long)design_mah;
			if (pct < 1LL) return 0; /* below display precision */
			if (pct > 100LL) return 100;
			return (int)pct;
		}
	}
	return 0; /* no usable measurement; never assume a new battery */
}

/* ============================================================================
 * Backoff Circuit Breaker & Loopback HTTP Client
 * ============================================================================ */

typedef struct {
	uint32_t fail_streak;
	int64_t  until_ms;
} ws_cb_t;

static pthread_mutex_t g_ani_cb_mu = PTHREAD_MUTEX_INITIALIZER;
static ws_cb_t g_ani_cb = { 0u, 0LL };
static pthread_mutex_t g_fp_cb_mu = PTHREAD_MUTEX_INITIALIZER;
static ws_cb_t g_fp_cb = { 0u, 0LL };
static pthread_mutex_t g_sapd_cb_mu = PTHREAD_MUTEX_INITIALIZER;
static ws_cb_t g_sapd_cb = { 0u, 0LL };
static pthread_mutex_t g_sync_http_mu = PTHREAD_MUTEX_INITIALIZER;
static _Thread_local int t_in_anisette_fetch = 0;
static _Thread_local int t_in_sapd_sign = 0;

static bool
ws_cb_is_open(pthread_mutex_t *mu, const ws_cb_t *cb)
{
	int64_t now_ms = ws_monotonic_ms();
	pthread_mutex_lock(mu);
	bool open = (cb->fail_streak > 0u && cb->until_ms > 0LL && now_ms < cb->until_ms);
	pthread_mutex_unlock(mu);
	return open;
}

static void
ws_cb_fail(pthread_mutex_t *mu, ws_cb_t *cb, int64_t base_ms, int64_t max_ms)
{
	int64_t now_ms = ws_monotonic_ms();
	pthread_mutex_lock(mu);
	if (cb->fail_streak < 16u) cb->fail_streak++;
	int64_t delay = base_ms;
	for (uint32_t i = 1u; i < cb->fail_streak; i++) {
		if (delay >= max_ms / 2LL) {
			delay = max_ms;
			break;
		}
		delay *= 2LL;
	}
	if (delay > max_ms) delay = max_ms;
	cb->until_ms = (now_ms <= INT64_MAX - delay) ? (now_ms + delay) : INT64_MAX;
	pthread_mutex_unlock(mu);
}

static void
ws_cb_ok(pthread_mutex_t *mu, ws_cb_t *cb)
{
	pthread_mutex_lock(mu);
	cb->fail_streak = 0u;
	cb->until_ms = 0LL;
	pthread_mutex_unlock(mu);
}

static NSURLSession *
ws_loopback_session(void)
{
	static NSURLSession *session = nil;
	static dispatch_once_t onceToken;
	dispatch_once(&onceToken, ^{
		NSURLSessionConfiguration *cfg = [NSURLSessionConfiguration ephemeralSessionConfiguration];
		cfg.timeoutIntervalForRequest = 16.0;
		cfg.timeoutIntervalForResource = 20.0;
		cfg.requestCachePolicy = NSURLRequestReloadIgnoringLocalCacheData;
		cfg.HTTPShouldSetCookies = NO;
		cfg.HTTPCookieStorage = nil;
		cfg.URLCache = nil;
		cfg.HTTPMaximumConnectionsPerHost = 8;
		session = [NSURLSession sessionWithConfiguration:cfg];
	});
	return session;
}

static NSData *
ws_sync_http_request_ms_task(NSURLSession *sess, NSURLRequest *req, int64_t timeout_ms,
    size_t max_body, long *status_out, NSURLSessionDataTask *__autoreleasing *task_out)
{
	if (status_out != NULL) *status_out = 0;
	if (task_out != NULL) *task_out = nil;
	if (sess == nil || req == nil || timeout_ms <= 0 || max_body == 0u) return nil;
	int64_t eff_ms = (pthread_main_np() != 0 && timeout_ms > 6000LL) ? 6000LL : timeout_ms;

	__block NSData *respData = nil;
	__block long respStatus = 0;
	__block bool timedOut = false;
	dispatch_semaphore_t sem = dispatch_semaphore_create(0);
	NSURLSessionDataTask *task = [sess dataTaskWithRequest:req
	    completionHandler:^(NSData *body, NSURLResponse *resp, NSError *err) {
		(void)err;
		long st = 0;
		if ([resp isKindOfClass:[NSHTTPURLResponse class]]) {
			st = [(NSHTTPURLResponse *)resp statusCode];
		}
		NSData *kept = (body.length > 0 && body.length <= max_body) ? [body copy] : nil;
		pthread_mutex_lock(&g_sync_http_mu);
		if (!timedOut) {
			respStatus = st;
			respData = kept;
		}
		pthread_mutex_unlock(&g_sync_http_mu);
		dispatch_semaphore_signal(sem);
	}];
	if (task == nil) return nil;
	if (task_out != NULL) *task_out = task;
	[task resume];
	long waited = dispatch_semaphore_wait(sem,
	    dispatch_time(DISPATCH_TIME_NOW, eff_ms * NSEC_PER_MSEC));
	NSData *outData = nil;
	long outStatus = 0;
	pthread_mutex_lock(&g_sync_http_mu);
	if (waited != 0) {
		timedOut = true;
		respData = nil;
	} else {
		outData = respData;
		outStatus = respStatus;
	}
	pthread_mutex_unlock(&g_sync_http_mu);
	if (waited != 0) {
		[task cancel];
		return nil;
	}
	if (status_out != NULL) *status_out = outStatus;
	return outData;
}

static NSData *
ws_sync_http_request_ms(NSURLSession *sess, NSURLRequest *req, int64_t timeout_ms,
    size_t max_body, long *status_out)
{
	return ws_sync_http_request_ms_task(sess, req, timeout_ms, max_body, status_out, NULL);
}

static NSData *
ws_sync_http_request(NSURLSession *sess, NSURLRequest *req, int64_t timeout_sec,
    size_t max_body, long *status_out)
{
	if (timeout_sec <= 0) {
		if (status_out != NULL) *status_out = 0;
		return nil;
	}
	return ws_sync_http_request_ms(sess, req, timeout_sec * 1000LL, max_body, status_out);
}

static NSString *
ws_anisette_configured_url(void)
{
	char raw[320] = "";
	char clean[320] = "";
	int fd = ws_open_retry(WS_ANISETTE_URL_PATH, O_RDONLY | O_NOFOLLOW | O_NONBLOCK | O_CLOEXEC, 0);
	if (fd < 0) {
		return @WS_ANISETTE_DEFAULT_URL;
	}
	struct stat st;
	if (fstat(fd, &st) != 0 || !S_ISREG(st.st_mode)) {
		close(fd);
		return @WS_ANISETTE_DEFAULT_URL;
	}
	ssize_t n;
	do {
		n = read(fd, raw, sizeof(raw) - 1u);
	} while (n < 0 && errno == EINTR);
	close(fd);
	if (n <= 0) {
		return @WS_ANISETTE_DEFAULT_URL;
	}
	raw[n] = '\0';
	bool explicit_off = false;
	if (!ws_anisette_sanitize_url(raw, clean, sizeof(clean), &explicit_off)) {
		return explicit_off ? nil : @WS_ANISETTE_DEFAULT_URL;
	}
	NSString *ns = [NSString stringWithUTF8String:clean];
	return ns != nil ? ns : @WS_ANISETTE_DEFAULT_URL;
}

static NSData *
ws_anisette_loopback_req(NSString *method, NSString *pathSuffix, NSString *contentType,
    NSData *reqBody, long *statusOut)
{
	if (statusOut != NULL) *statusOut = 0;
	if (t_in_anisette_fetch > 0 || method == nil || pathSuffix == nil) return nil;
	if (ws_cb_is_open(&g_ani_cb_mu, &g_ani_cb) && [method isEqualToString:@"GET"]) {
		return nil;
	}
	NSString *baseStr = ws_anisette_configured_url();
	if (baseStr == nil || !ws_anisette_is_loopback_url(baseStr.UTF8String)) {
		return nil;
	}
	NSString *trimmed = [baseStr hasSuffix:@"/"] ? [baseStr substringToIndex:baseStr.length - 1] : baseStr;
	NSURL *url = [NSURL URLWithString:[trimmed stringByAppendingString:pathSuffix]];
	if (url == nil) return nil;

	t_in_anisette_fetch++;
	NSMutableURLRequest *req = [NSMutableURLRequest requestWithURL:url];
	req.HTTPMethod = method;
	[req setValue:@"WaffleAnisette/1.0" forHTTPHeaderField:@"User-Agent"];
	[req setValue:@"application/json" forHTTPHeaderField:@"Accept"];
	if (contentType != nil) {
		[req setValue:contentType forHTTPHeaderField:@"Content-Type"];
	}
	if (reqBody != nil) {
		req.HTTPBody = reqBody;
	}

	long respStatus = 0;
	NSData *respData = nil;
	int max_attempts = pthread_main_np() ? 1 : 3;
	if (![method isEqualToString:@"GET"]) max_attempts = 1;
	for (int attempt = 0; attempt < max_attempts; attempt++) {
		respStatus = 0;
		respData = ws_sync_http_request(ws_loopback_session(), req, 18, 65536u, &respStatus);
		if (respStatus != 0) {
			break;
		}
		if (attempt + 1 < max_attempts) usleep(150000);
	}
	t_in_anisette_fetch--;

	if (respStatus == 0 || respStatus == 503) {
		ws_cb_fail(&g_ani_cb_mu, &g_ani_cb, 2000LL, 16000LL);
	} else {
		ws_cb_ok(&g_ani_cb_mu, &g_ani_cb);
	}
	if (statusOut != NULL) *statusOut = respStatus;
	return respData;
}

static NSDictionary *
ws_fetch_anisette_headers_ex(bool include_gsa_meta)
{
	if (t_in_anisette_fetch > 0 || ws_cb_is_open(&g_ani_cb_mu, &g_ani_cb)) {
		return nil;
	}
	NSString *urlStr = ws_anisette_configured_url();
	if (urlStr == nil) return nil;
	NSURL *url = [NSURL URLWithString:urlStr];
	if (url == nil) return nil;

	t_in_anisette_fetch++;
	NSMutableURLRequest *req = [NSMutableURLRequest requestWithURL:url];
	req.HTTPMethod = @"GET";
	[req setValue:@"WaffleAnisette/1.0" forHTTPHeaderField:@"User-Agent"];
	[req setValue:@"application/json" forHTTPHeaderField:@"Accept"];

	bool is_loopback = ws_anisette_is_loopback_url(urlStr.UTF8String);
	int max_attempts = is_loopback ? (pthread_main_np() ? 1 : 3) : 1;
	long status = 0;
	NSData *respData = nil;
	for (int attempt = 0; attempt < max_attempts; attempt++) {
		status = 0;
		respData = ws_sync_http_request(ws_loopback_session(), req, 18, 65536u, &status);
		if (status != 0) break;
		if (attempt + 1 < max_attempts) usleep(150000);
	}
	t_in_anisette_fetch--;

	if (status == 0 || status == 503) {
		ws_cb_fail(&g_ani_cb_mu, &g_ani_cb, 2000LL, 16000LL);
		return nil;
	}
	ws_cb_ok(&g_ani_cb_mu, &g_ani_cb);
	if (status != 200 || respData == nil) return nil;

	id parsed = [NSJSONSerialization JSONObjectWithData:respData options:0 error:nil];
	if (![parsed isKindOfClass:[NSDictionary class]]) return nil;
	NSDictionary *dict = (NSDictionary *)parsed;
	id otp = dict[@"X-Apple-I-MD"];
	id mid = dict[@"X-Apple-I-MD-M"];
	if (!ws_nonempty_str(otp) || !ws_nonempty_str(mid)) return nil;

	NSMutableDictionary *out = [NSMutableDictionary dictionaryWithCapacity:12];
	static NSString *const kCopyKeys[] = {
		@"X-Apple-I-MD", @"X-Apple-I-MD-M", @"X-Apple-I-MD-RINFO",
		@"X-Apple-I-MD-LU", @"X-Apple-I-SRL-NO",
		@"X-Apple-I-Client-Time", @"X-Apple-I-TimeZone", @"X-Apple-Locale",
	};
	for (size_t i = 0u; i < sizeof(kCopyKeys) / sizeof(kCopyKeys[0]); i++) {
		id v = dict[kCopyKeys[i]];
		if (ws_nonempty_str(v)) {
			out[kCopyKeys[i]] = v;
		} else if ([v isKindOfClass:[NSNumber class]]) {
			out[kCopyKeys[i]] = [(NSNumber *)v stringValue];
		}
	}
	id ci = dict[@"X-MMe-Client-Info"];
	id devId = dict[@"X-Mme-Device-Id"];
	if (ws_nonempty_str(ci) && ws_nonempty_str(devId) &&
	    ![(NSString *)ci containsString:@"<macOS;"]) {
		out[@"X-MMe-Client-Info"] = ci;
		out[@"X-Mme-Device-Id"] = devId;
	}
	if (include_gsa_meta) {
		id gsaCi = dict[@"X-Waffle-GSA-Client-Info"];
		id gsaDevId = dict[@"X-Waffle-GSA-Device-Id"];
		if ([gsaCi isKindOfClass:[NSString class]] && [gsaDevId isKindOfClass:[NSString class]] &&
		    ws_gsa_prov_headers_valid([(NSString *)gsaCi UTF8String], [(NSString *)gsaDevId UTF8String])) {
			out[@"X-Waffle-GSA-Client-Info"] = gsaCi;
			out[@"X-Waffle-GSA-Device-Id"] = gsaDevId;
		}
	}
	if (out[@"X-Apple-I-MD-RINFO"] == nil) {
		out[@"X-Apple-I-MD-RINFO"] = [NSString stringWithFormat:@"%llu", (unsigned long long)WS_ANISETTE_DEFAULT_RINFO];
	}
	return out;
}

static NSDictionary *
ws_fetch_anisette_headers(void)
{
	return ws_fetch_anisette_headers_ex(false);
}

static NSDictionary *
ws_fetch_store_amd_headers(void)
{
	if (t_in_anisette_fetch > 0 || ws_cb_is_open(&g_ani_cb_mu, &g_ani_cb)) {
		return nil;
	}
	NSString *baseStr = ws_anisette_configured_url();
	if (baseStr == nil) return nil;
	if (!ws_anisette_is_loopback_url(baseStr.UTF8String)) {
		return ws_fetch_anisette_headers();
	}
	long status = 0;
	NSData *respData = ws_anisette_loopback_req(@"GET", @"/store", nil, nil, &status);
	if (status != 200 || respData == nil) return nil;

	id parsed = [NSJSONSerialization JSONObjectWithData:respData options:0 error:nil];
	if (![parsed isKindOfClass:[NSDictionary class]]) return nil;
	NSDictionary *dict = (NSDictionary *)parsed;
	id otp = dict[@"X-Apple-AMD"];
	id mid = dict[@"X-Apple-AMD-M"];
	if (!ws_nonempty_str(otp) || !ws_nonempty_str(mid)) return nil;
	/* Stock 23G90 +[AMSAnisette _headersForRequest:account:type:] (type == 2) emits ONLY X-Apple-AMD and X-Apple-AMD-M. */
	return @{
		@"X-Apple-AMD": otp,
		@"X-Apple-AMD-M": mid,
	};
}

/* ============================================================================
 * PART 1: Wave 22 Storefront, Promise-ABI, Cookie, RemoteSigning, RP, HTTP/3
 * ============================================================================ */

static id (*orig_ams_storefront)(id, SEL);
static id (*orig_ams_storefront_media)(id, SEL, id);
static id (*orig_copy_storefront)(id, SEL, id);
static id (*orig_cached_storefront)(id, SEL);
static id (*orig_bag_sf_fixed)(id, SEL, id);
static id (*orig_bag_sf_active)(id, SEL, id);
static id (*orig_acct_for_media)(id, SEL, id, BOOL);
static id (*orig_update_sf)(id, SEL, id);
static void (*orig_add_cookies4)(id, SEL, id, id, id, BOOL);
static id (*orig_fp_devtype)(id, SEL);
static BOOL (*orig_no_remote_signing_cls)(id, SEL);
static BOOL (*orig_no_remote_signing_inst)(id, SEL);
static long (*orig_reverse_push_enabled)(id, SEL);
static id (*orig_should_enable_rp)(id, SEL, id);
static ws_mreq_init_fn_t orig_mreq_init_url;
static void (*orig_mreq_set_url)(id, SEL, NSURL *);

static id
ws_account_continue_block(id self, SEL cmd, id block)
{
	(void)cmd;
	if (block != nil) {
		void (^cb)(id, id) = (void (^)(id, id))block;
		cb(self, nil);
	}
	Class promiseCls = objc_getClass("AMSPromise");
	if (promiseCls != Nil) {
		return ((id (*)(id, SEL, id))objc_msgSend)(
		    (id)promiseCls, sel_registerName("promiseWithResult:"), nil);
	}
	return nil;
}

static void
ws_teach_account_promise(void)
{
	static int done = 0;
	if (__atomic_load_n(&done, __ATOMIC_ACQUIRE)) return;
	Class acctCls = objc_getClass("ACAccount");
	if (acctCls == Nil) return;
	if (__atomic_exchange_n(&done, 1, __ATOMIC_ACQ_REL) != 0) return;
	if (class_getInstanceMethod(acctCls, sel_registerName("continueWithBlock:")) == NULL) {
		class_addMethod(acctCls, sel_registerName("continueWithBlock:"), (IMP)ws_account_continue_block, "@@:@?");
	}
	if (class_getInstanceMethod(acctCls, sel_registerName("thenWithBlock:")) == NULL) {
		class_addMethod(acctCls, sel_registerName("thenWithBlock:"), (IMP)ws_account_continue_block, "@@:@?");
	}
}

static id
ws_effective_storefront(id was)
{
	if (!ws_nonempty_str(was)) {
		return g_storefront;
	}
	if (g_is_books && [(NSString *)was hasPrefix:@"143465"]) {
		return g_storefront;
	}
	return was;
}

static id
hook_ams_storefront(id self, SEL cmd)
{
	__typeof__(orig_ams_storefront) orig = WS_LOAD_ORIG(orig_ams_storefront);
	id was = orig ? orig(self, cmd) : nil;
	return ws_effective_storefront(was);
}

static id
hook_ams_storefront_media(id self, SEL cmd, id media_type)
{
	__typeof__(orig_ams_storefront_media) orig = WS_LOAD_ORIG(orig_ams_storefront_media);
	id was = orig ? orig(self, cmd, media_type) : nil;
	return ws_effective_storefront(was);
}

static id
hook_copy_storefront(id self, SEL cmd, id account)
{
	__typeof__(orig_copy_storefront) orig = WS_LOAD_ORIG(orig_copy_storefront);
	id was = orig ? orig(self, cmd, account) : nil;
	return ws_effective_storefront(was);
}

static id
hook_cached_storefront(id self, SEL cmd)
{
	__typeof__(orig_cached_storefront) orig = WS_LOAD_ORIG(orig_cached_storefront);
	id was = orig ? orig(self, cmd) : nil;
	return ws_effective_storefront(was);
}

static id
hook_bag_sf_fixed(id self, SEL cmd, id media_type)
{
	__typeof__(orig_bag_sf_fixed) orig = WS_LOAD_ORIG(orig_bag_sf_fixed);
	id was = orig ? orig(self, cmd, media_type) : nil;
	return ws_effective_storefront(was);
}

static id
hook_bag_sf_active(id self, SEL cmd, id media_type)
{
	__typeof__(orig_bag_sf_active) orig = WS_LOAD_ORIG(orig_bag_sf_active);
	id was = orig ? orig(self, cmd, media_type) : nil;
	return ws_effective_storefront(was);
}

static id
hook_acct_for_media(id self, SEL cmd, id media_type, BOOL update_sf)
{
	ws_teach_account_promise();
	SEL local_sel = sel_registerName("ams_localiTunesAccount");
	id local = (self != nil && [self respondsToSelector:local_sel])
	    ? ((id (*)(id, SEL))objc_msgSend)(self, local_sel) : nil;
	Class promiseCls = objc_getClass("AMSPromise");
	if (local != nil && promiseCls != Nil) {
		return ((id (*)(id, SEL, id))objc_msgSend)(
		    (id)promiseCls, sel_registerName("promiseWithResult:"), local);
	}
	__typeof__(orig_acct_for_media) orig = WS_LOAD_ORIG(orig_acct_for_media);
	return orig ? orig(self, cmd, media_type, update_sf) : nil;
}

static id
hook_update_sf(id self, SEL cmd, id account)
{
	Class bpCls = objc_getClass("AMSBinaryPromise");
	if (bpCls != Nil) {
		return ((id (*)(id, SEL))objc_msgSend)((id)bpCls, sel_registerName("promiseWithSuccess"));
	}
	__typeof__(orig_update_sf) orig = WS_LOAD_ORIG(orig_update_sf);
	return orig ? orig(self, cmd, account) : nil;
}

static void
hook_add_cookies4(id self, SEL cmd, id account, id client, id bag, BOOL cleanup)
{
	if (account == nil) return;
	SEL local_sel = sel_registerName("ams_isLocalAccount");
	if ([account respondsToSelector:local_sel] &&
	    ((BOOL (*)(id, SEL))objc_msgSend)(account, local_sel)) {
		return;
	}
	__typeof__(orig_add_cookies4) orig = WS_LOAD_ORIG(orig_add_cookies4);
	if (orig != NULL) {
		orig(self, cmd, account, client, bag, cleanup);
	}
}

static id
hook_fp_devtype(id self, SEL cmd)
{
	(void)self;
	(void)cmd;
	return (g_is_accountsd || g_is_fp_guard_only) ? nil : g_fp_devtype;
}

static BOOL
hook_no_remote_signing(id self, SEL cmd)
{
	(void)self;
	(void)cmd;
	return NO;
}

static long
hook_reverse_push_enabled(id self, SEL cmd)
{
	(void)self;
	(void)cmd;
	return WS_AMS_REVERSE_PUSH_DISABLED;
}

static id
hook_should_enable_rp(id self, SEL cmd, id task)
{
	Class promiseCls = objc_getClass("AMSPromise");
	Class boolCls = objc_getClass("AMSBoolean");
	if (promiseCls != Nil && boolCls != Nil) {
		id noObj = ((id (*)(id, SEL, BOOL))objc_msgSend)(
		    (id)boolCls, sel_registerName("booleanWithBool:"), NO);
		if (noObj != nil) {
			id p = ((id (*)(id, SEL, id))objc_msgSend)(
			    (id)promiseCls, sel_registerName("promiseWithResult:"), noObj);
			if (p != nil) return p;
		}
	}
	__typeof__(orig_should_enable_rp) orig = WS_LOAD_ORIG(orig_should_enable_rp);
	return orig ? orig(self, cmd, task) : nil;
}

static void
ws_apply_request_flags(id req, NSURL *url)
{
	if (req == nil) return;
	if (g_is_store_proc) {
		SEL sso_sel = sel_registerName("set_preventsAppSSO:");
		if ([req respondsToSelector:sso_sel]) {
			((void (*)(id, SEL, BOOL))objc_msgSend)(req, sso_sel, YES);
		}
	}
	NSString *host = url.host;
	if (host != nil && ws_host_should_disable_http3(host.UTF8String)) {
		SEL h3_sel = sel_registerName("setAssumesHTTP3Capable:");
		if ([req respondsToSelector:h3_sel]) {
			((void (*)(id, SEL, BOOL))objc_msgSend)(req, h3_sel, NO);
		}
		SEL quic_sel = sel_registerName("set_allowsQUIC:");
		if ([req respondsToSelector:quic_sel]) {
			((void (*)(id, SEL, BOOL))objc_msgSend)(req, quic_sel, NO);
		}
	}
}

static void
ws_disable_http3_on_config(id cfg)
{
	if (cfg == nil) return;
	SEL h3_sel = sel_registerName("set_allowsHTTP3:");
	if ([cfg respondsToSelector:h3_sel]) {
		((void (*)(id, SEL, BOOL))objc_msgSend)(cfg, h3_sel, NO);
	}
	SEL quic_sel = sel_registerName("set_allowsQUIC:");
	if ([cfg respondsToSelector:quic_sel]) {
		((void (*)(id, SEL, BOOL))objc_msgSend)(cfg, quic_sel, NO);
	}
}

static id (*orig_cfg_default)(id, SEL);
static id
hook_cfg_default(id self, SEL cmd)
{
	__typeof__(orig_cfg_default) orig = WS_LOAD_ORIG(orig_cfg_default);
	id cfg = orig ? orig(self, cmd) : nil;
	if (cfg != nil) {
		ws_disable_http3_on_config(cfg);
		ws_attach_stocks_protocol(cfg);
		ws_configure_akd_session_config(cfg);
	}
	return cfg;
}

static id (*orig_cfg_ephemeral)(id, SEL);
static id
hook_cfg_ephemeral(id self, SEL cmd)
{
	__typeof__(orig_cfg_ephemeral) orig = WS_LOAD_ORIG(orig_cfg_ephemeral);
	id cfg = orig ? orig(self, cmd) : nil;
	if (cfg != nil) {
		ws_disable_http3_on_config(cfg);
		ws_attach_stocks_protocol(cfg);
		ws_configure_akd_session_config(cfg);
	}
	return cfg;
}

static NSArray *ws_prepend_gsa_proxy_class(NSArray *classes);

static void (*orig_cfg_set_waits)(id, SEL, BOOL);
static void
hook_cfg_set_waits(id self, SEL cmd, BOOL waits)
{
	__typeof__(orig_cfg_set_waits) orig = WS_LOAD_ORIG(orig_cfg_set_waits);
	if (orig != NULL) {
		orig(self, cmd, g_is_auth_proxy_proc ? NO : waits);
	}
}

static void (*orig_cfg_set_waits_cf)(id, SEL, BOOL);
static void
hook_cfg_set_waits_cf(id self, SEL cmd, BOOL waits)
{
	__typeof__(orig_cfg_set_waits_cf) orig = WS_LOAD_ORIG(orig_cfg_set_waits_cf);
	if (orig != NULL) {
		orig(self, cmd, g_is_auth_proxy_proc ? NO : waits);
	}
}

static void (*orig_cfg_set_proto_classes)(id, SEL, id);
static void
hook_cfg_set_proto_classes(id self, SEL cmd, id classes)
{
	__typeof__(orig_cfg_set_proto_classes) orig = WS_LOAD_ORIG(orig_cfg_set_proto_classes);
	if (orig == NULL) return;
	if (g_is_auth_proxy_proc && t_in_set_protocol_classes == 0) {
		id next = ws_prepend_gsa_proxy_class([classes isKindOfClass:[NSArray class]] ? (NSArray *)classes : nil);
		t_in_set_protocol_classes++;
		orig(self, cmd, next);
		t_in_set_protocol_classes--;
		return;
	}
	orig(self, cmd, classes);
}

static void (*orig_cfg_set_proto_classes_cf)(id, SEL, id);
static void
hook_cfg_set_proto_classes_cf(id self, SEL cmd, id classes)
{
	__typeof__(orig_cfg_set_proto_classes_cf) orig = WS_LOAD_ORIG(orig_cfg_set_proto_classes_cf);
	if (orig == NULL) return;
	if (g_is_auth_proxy_proc && t_in_set_protocol_classes == 0) {
		id next = ws_prepend_gsa_proxy_class([classes isKindOfClass:[NSArray class]] ? (NSArray *)classes : nil);
		t_in_set_protocol_classes++;
		orig(self, cmd, next);
		t_in_set_protocol_classes--;
		return;
	}
	orig(self, cmd, classes);
}

static id (*orig_cfg_background)(id, SEL, id);
static id
hook_cfg_background(id self, SEL cmd, id identifier)
{
	__typeof__(orig_cfg_background) orig = WS_LOAD_ORIG(orig_cfg_background);
	id cfg = orig ? orig(self, cmd, identifier) : nil;
	if (cfg != nil) ws_disable_http3_on_config(cfg);
	return cfg;
}

static ws_ams_sess_init_fn_t orig_ams_sess_init_cfg = NULL;
__attribute__((ns_returns_retained))
static id
hook_ams_sess_init_cfg(__attribute__((ns_consumed)) id self, SEL cmd,
    id config, id delegate, id delegateQueue)
{
	if (config != nil) {
		ws_disable_http3_on_config(config);
	}
	ws_ams_sess_init_fn_t orig = WS_LOAD_ORIG(orig_ams_sess_init_cfg);
	return orig ? orig(self, cmd, config, delegate, delegateQueue) : nil;
}

static id (*orig_c2_sess_cfg_name)(id, SEL, id);
static id
hook_c2_sess_cfg_name(id self, SEL cmd, id name)
{
	__typeof__(orig_c2_sess_cfg_name) orig = WS_LOAD_ORIG(orig_c2_sess_cfg_name);
	id cfg = orig ? orig(self, cmd, name) : nil;
	if (cfg != nil) ws_disable_http3_on_config(cfg);
	return cfg;
}

__attribute__((ns_returns_retained))
static id
hook_mreq_init_url(__attribute__((ns_consumed)) id self, SEL cmd, NSURL *url,
    NSURLRequestCachePolicy policy, NSTimeInterval timeout)
{
	ws_mreq_init_fn_t orig = WS_LOAD_ORIG(orig_mreq_init_url);
	id r = orig ? orig(self, cmd, url, policy, timeout) : nil;
	if (r != nil) {
		ws_apply_request_flags(r, url);
	}
	return r;
}

static void
hook_mreq_set_url(id self, SEL cmd, NSURL *url)
{
	__typeof__(orig_mreq_set_url) orig = WS_LOAD_ORIG(orig_mreq_set_url);
	if (orig) {
		orig(self, cmd, url);
	}
	ws_apply_request_flags(self, url);
}

/* ---- Unified FairPlay Negative-Cache & Live Mach Bootstrap Presence Gate ---- */

#define WS_BOOTSTRAP_UNKNOWN_SERVICE ((kern_return_t)1102)

typedef void *ws_xpc_obj_t;
extern mach_port_t bootstrap_port;
extern kern_return_t ws_real_bootstrap_look_up(mach_port_t bp, const char *service_name, mach_port_t *sp)
    __asm__("_bootstrap_look_up");
extern kern_return_t ws_real_bootstrap_look_up2(mach_port_t bp, const char *service_name, mach_port_t *sp,
    pid_t target_pid, uint64_t flags) __asm__("_bootstrap_look_up2");
extern ws_xpc_obj_t ws_real_xpc_create_mach_service(const char *name, dispatch_queue_t queue, uint64_t flags)
    __asm__("_xpc_connection_create_mach_service");

static int g_fp_disk_cache = 0;
static _Thread_local int t_in_fp_bs_probe = 0;

static bool
ws_fp_daemon_files_present(void)
{
	int cached = __atomic_load_n(&g_fp_disk_cache, __ATOMIC_ACQUIRE);
	if (cached != 0) return cached > 0;
	if (t_in_fp_bs_probe > 0) return false;

	static dispatch_once_t onceToken;
	dispatch_once(&onceToken, ^{
		t_in_fp_bs_probe++;
		bool found = false;
		mach_port_t bp = bootstrap_port;
		bool dealloc_bp = false;
		if (bp == MACH_PORT_NULL) {
			if (task_get_special_port(mach_task_self(), TASK_BOOTSTRAP_PORT, &bp) == KERN_SUCCESS &&
			    bp != MACH_PORT_NULL) {
				dealloc_bp = true;
			}
		}
		if (bp != MACH_PORT_NULL) {
			mach_port_t port = MACH_PORT_NULL;
			kern_return_t kr = ws_real_bootstrap_look_up(bp, "com.apple.fairplayd.versioned", &port);
			if (kr == KERN_SUCCESS) {
				found = true;
				if (port != MACH_PORT_NULL) {
					(void)mach_port_deallocate(mach_task_self(), port);
				}
			}
		}
		if (dealloc_bp) {
			(void)mach_port_deallocate(mach_task_self(), bp);
		}
		__atomic_store_n(&g_fp_disk_cache, found ? 1 : -1, __ATOMIC_RELEASE);
		t_in_fp_bs_probe--;
	});
	return __atomic_load_n(&g_fp_disk_cache, __ATOMIC_ACQUIRE) > 0;
}

static bool
ws_fp_can_probe_native(void)
{
	if (!ws_fp_daemon_files_present()) return false;
	return !ws_cb_is_open(&g_fp_cb_mu, &g_fp_cb);
}

static void
ws_fp_record_fail(void)
{
	ws_cb_fail(&g_fp_cb_mu, &g_fp_cb, 15000LL, 120000LL);
}

/* Negative cache for AMSFairPlayContext -fairplayContextIDWithError: (eliminates fairplayd lookup storms) */
static unsigned int (*orig_ams_fp_ctx_id)(id, SEL, NSError *__autoreleasing *);
static unsigned int
hook_ams_fp_ctx_id(id self, SEL cmd, NSError *__autoreleasing *error)
{
	if (!ws_fp_can_probe_native()) {
		if (error != NULL) {
			*error = [NSError errorWithDomain:@"AMSErrorDomain"
			                             code:505
			                         userInfo:@{ NSLocalizedDescriptionKey: @"FairPlay context unavailable" }];
		}
		return 0u;
	}
	__typeof__(orig_ams_fp_ctx_id) orig = WS_LOAD_ORIG(orig_ams_fp_ctx_id);
	if (orig == NULL) return 0u;
	unsigned int ctx = orig(self, cmd, error);
	if (ctx != 0u) {
		ws_cb_ok(&g_fp_cb_mu, &g_fp_cb);
	} else {
		ws_fp_record_fail();
	}
	return ctx;
}

/* ---- Loopback SAP v200 Signer (http://127.0.0.1:8099/sign) & AMSMescal Hooks ---- */

static volatile uint32_t g_sapd_log_cnt = 0u;

static NSURLSession *
ws_sapd_session(void)
{
	static NSURLSession *session = nil;
	static dispatch_once_t onceToken;
	dispatch_once(&onceToken, ^{
		NSURLSessionConfiguration *cfg = [NSURLSessionConfiguration ephemeralSessionConfiguration];
		ws_disable_http3_on_config(cfg);
		cfg.timeoutIntervalForRequest = 0.8;
		cfg.timeoutIntervalForResource = 0.8;
		cfg.requestCachePolicy = NSURLRequestReloadIgnoringLocalCacheData;
		cfg.HTTPShouldSetCookies = NO;
		cfg.HTTPCookieStorage = nil;
		cfg.URLCache = nil;
		cfg.HTTPMaximumConnectionsPerHost = 4;
		session = [NSURLSession sessionWithConfiguration:cfg];
	});
	return session;
}

static NSData *
ws_sapd_sign(id dataObj)
{
	if (t_in_sapd_sign > 0 || dataObj == nil || ![dataObj isKindOfClass:[NSData class]]) {
		return nil;
	}
	NSData *data = (NSData *)dataObj;
	if (data.length == 0 || data.length > 4u * 1024u * 1024u) {
		return nil;
	}
	if (ws_cb_is_open(&g_sapd_cb_mu, &g_sapd_cb)) {
		return nil;
	}
	NSURL *url = [NSURL URLWithString:@WS_SAPD_SIGN_URL];
	if (url == nil) {
		return nil;
	}
	NSMutableURLRequest *req = [NSMutableURLRequest requestWithURL:url];
	req.HTTPMethod = @"POST";
	req.HTTPBody = data;
	req.timeoutInterval = 0.8;
	[req setValue:@"application/octet-stream" forHTTPHeaderField:@"Content-Type"];

	t_in_sapd_sign++;
	long status = 0;
	NSData *body = ws_sync_http_request_ms(ws_sapd_session(), req, 800LL, 65536u, &status);
	t_in_sapd_sign--;
	if (status > 0 && status != 503) {
		ws_cb_ok(&g_sapd_cb_mu, &g_sapd_cb);
	} else {
		ws_cb_fail(&g_sapd_cb_mu, &g_sapd_cb, 30000LL, 120000LL);
	}
	if (status == 200 && body.length > 0) {
		__atomic_store_n(&g_sapd_native_ok, 1, __ATOMIC_RELEASE);
		return body;
	}
	return nil;
}

static NSError *
ws_mescal_unavailable_error(void)
{
	return [NSError errorWithDomain:@"AMSErrorDomain"
	                           code:204
	                       userInfo:@{ NSLocalizedDescriptionKey: @"Mescal signing unavailable" }];
}

static id
ws_ams_failed_promise(NSError *err)
{
	Class promiseCls = objc_getClass("AMSPromise");
	if (promiseCls == Nil) return nil;
	NSError *e = err != nil ? err : ws_mescal_unavailable_error();
	SEL errSel = sel_registerName("promiseWithError:");
	if ([(id)promiseCls respondsToSelector:errSel]) {
		return ((id (*)(id, SEL, id))objc_msgSend)((id)promiseCls, errSel, e);
	}
	Class mutCls = objc_getClass("AMSMutablePromise");
	if (mutCls != Nil) {
		id allocObj = ((ws_objc_alloc_fn_t)objc_msgSend)((id)mutCls, sel_registerName("alloc"));
		id p = allocObj != nil ? ((ws_objc_init_fn_t)objc_msgSend)(allocObj, sel_registerName("init")) : nil;
		if (p != nil && [p respondsToSelector:sel_registerName("finishWithError:")]) {
			((void (*)(id, SEL, id))objc_msgSend)(p, sel_registerName("finishWithError:"), e);
			return p;
		}
	}
	return nil;
}

static const void *kWsFpStubKey = &kWsFpStubKey;

static id (*orig_mescal_session_signErr)(id, SEL, id, id, NSError *__autoreleasing *);
static id
hook_mescal_session_signErr(id self, SEL cmd, id data, id bag, NSError *__autoreleasing *error)
{
	NSData *sig = ws_sapd_sign(data);
	if (sig.length > 0) {
		if (__atomic_fetch_add(&g_sapd_log_cnt, 1u, __ATOMIC_RELAXED) < 8u) {
			char lbuf[160];
			snprintf(lbuf, sizeof(lbuf), "waffle_store26(%s): mescal signData:bag:error: %lu -> %lu B\n",
			    g_prog, (unsigned long)[(NSData *)data length], (unsigned long)sig.length);
			ws_log(lbuf);
		}
		if (error != NULL) *error = nil;
		return sig;
	}
	if (!ws_fp_can_probe_native()) {
		if (ws_stocks_bridge_active()) {
			if (error != NULL) *error = nil;
			return [NSData dataWithBytes:WS_STOCKS_BRIDGE_SIG length:sizeof(WS_STOCKS_BRIDGE_SIG) - 1u];
		}
		if (error != NULL) *error = ws_mescal_unavailable_error();
		return nil;
	}
	__typeof__(orig_mescal_session_signErr) orig = WS_LOAD_ORIG(orig_mescal_session_signErr);
	return orig != NULL ? orig(self, cmd, data, bag, error) : nil;
}

static id (*orig_mescal_session_signBag)(id, SEL, id, id);
static id
hook_mescal_session_signBag(id self, SEL cmd, id data, id bag)
{
	NSData *sig = ws_sapd_sign(data);
	Class promiseCls = objc_getClass("AMSPromise");
	if (sig.length > 0 && promiseCls != Nil) {
		id p = ((id (*)(id, SEL, id))objc_msgSend)((id)promiseCls, sel_registerName("promiseWithResult:"), sig);
		if (p != nil) {
			if (__atomic_fetch_add(&g_sapd_log_cnt, 1u, __ATOMIC_RELAXED) < 8u) {
				char lbuf[160];
				snprintf(lbuf, sizeof(lbuf), "waffle_store26(%s): mescal signData:bag: %lu -> %lu B\n",
				    g_prog, (unsigned long)[(NSData *)data length], (unsigned long)sig.length);
				ws_log(lbuf);
			}
			return p;
		}
	}
	if (!ws_fp_can_probe_native()) {
		if (ws_stocks_bridge_active() && promiseCls != Nil) {
			NSData *s = [NSData dataWithBytes:WS_STOCKS_BRIDGE_SIG length:sizeof(WS_STOCKS_BRIDGE_SIG) - 1u];
			id p = ((id (*)(id, SEL, id))objc_msgSend)((id)promiseCls, sel_registerName("promiseWithResult:"), s);
			if (p != nil) return p;
		}
		id fp = ws_ams_failed_promise(nil);
		if (fp != nil) return fp;
	}
	__typeof__(orig_mescal_session_signBag) orig = WS_LOAD_ORIG(orig_mescal_session_signBag);
	return orig != NULL ? orig(self, cmd, data, bag) : nil;
}

static id (*orig_mescal_sigPromise)(id, SEL, id, NSInteger, id);
static id
hook_mescal_sigPromise(id self, SEL cmd, id data, NSInteger type, id bag)
{
	NSData *sig = ws_sapd_sign(data);
	Class promiseCls = objc_getClass("AMSPromise");
	if (sig.length > 0 && promiseCls != Nil) {
		id p = ((id (*)(id, SEL, id))objc_msgSend)((id)promiseCls, sel_registerName("promiseWithResult:"), sig);
		if (p != nil) {
			if (__atomic_fetch_add(&g_sapd_log_cnt, 1u, __ATOMIC_RELAXED) < 8u) {
				char lbuf[160];
				snprintf(lbuf, sizeof(lbuf), "waffle_store26(%s): mescal signaturePromiseFromData %lu -> %lu B\n",
				    g_prog, (unsigned long)[(NSData *)data length], (unsigned long)sig.length);
				ws_log(lbuf);
			}
			return p;
		}
	}
	if (!ws_fp_can_probe_native()) {
		if (ws_stocks_bridge_active() && promiseCls != Nil) {
			NSData *s = [NSData dataWithBytes:WS_STOCKS_BRIDGE_SIG length:sizeof(WS_STOCKS_BRIDGE_SIG) - 1u];
			id p = ((id (*)(id, SEL, id))objc_msgSend)((id)promiseCls, sel_registerName("promiseWithResult:"), s);
			if (p != nil) return p;
		}
		id fp = ws_ams_failed_promise(nil);
		if (fp != nil) return fp;
	}
	__typeof__(orig_mescal_sigPromise) orig = WS_LOAD_ORIG(orig_mescal_sigPromise);
	return orig != NULL ? orig(self, cmd, data, type, bag) : nil;
}

static id (*orig_fp_signData)(id, SEL, id, NSError *__autoreleasing *);
static id
hook_fp_signData(id self, SEL cmd, id data, NSError *__autoreleasing *error)
{
	NSData *sig = ws_sapd_sign(data);
	if (sig.length > 0) {
		if (__atomic_fetch_add(&g_sapd_log_cnt, 1u, __ATOMIC_RELAXED) < 8u) {
			char lbuf[160];
			snprintf(lbuf, sizeof(lbuf), "waffle_store26(%s): mescal fp signData %lu -> %lu B\n",
			    g_prog, (unsigned long)[(NSData *)data length], (unsigned long)sig.length);
			ws_log(lbuf);
		}
		if (error != NULL) *error = nil;
		return sig;
	}
	if (objc_getAssociatedObject(self, kWsFpStubKey) != nil || !ws_fp_can_probe_native()) {
		if (ws_stocks_bridge_active()) {
			if (error != NULL) *error = nil;
			return [NSData dataWithBytes:WS_STOCKS_BRIDGE_SIG length:sizeof(WS_STOCKS_BRIDGE_SIG) - 1u];
		}
		if (error != NULL) *error = ws_mescal_unavailable_error();
		return nil;
	}
	__typeof__(orig_fp_signData) orig = WS_LOAD_ORIG(orig_fp_signData);
	return orig != NULL ? orig(self, cmd, data, error) : nil;
}

/* ---- AMSMescalFairPlay ARC-Safe Stub Hooks ---- */

static ws_fp_init_fn_t orig_fp_initType = NULL;

__attribute__((ns_returns_retained))
static id
hook_fp_initType(__attribute__((ns_consumed)) id self, SEL cmd, NSInteger type, id logKey,
    NSError *__autoreleasing *error)
{
	ws_fp_init_fn_t orig = WS_LOAD_ORIG(orig_fp_initType);
	if (ws_fp_can_probe_native() && orig != NULL) {
		NSError *e = nil;
		id res = orig(self, cmd, type, logKey, &e);
		if (res != nil) {
			ws_cb_ok(&g_fp_cb_mu, &g_fp_cb);
			if (error != NULL) *error = e;
			return res;
		}
		ws_fp_record_fail();
	}
	if (error != NULL) *error = nil;
	Class cls = objc_getClass("AMSMescalFairPlay");
	if (cls == Nil) return nil;
	id stub = ((ws_objc_alloc_fn_t)objc_msgSend)((id)cls, sel_registerName("alloc"));
	if (stub != nil) {
		objc_setAssociatedObject(stub, kWsFpStubKey, @YES, OBJC_ASSOCIATION_RETAIN);
	}
	return stub;
}

static id (*orig_fp_exchangeData)(id, SEL, id, NSError *__autoreleasing *);
static id
hook_fp_exchangeData(id self, SEL cmd, id data, NSError *__autoreleasing *error)
{
	if (objc_getAssociatedObject(self, kWsFpStubKey) != nil) {
		if (error != NULL) {
			*error = [NSError errorWithDomain:@"AMSErrorDomain"
			                             code:204
			                         userInfo:@{ NSLocalizedDescriptionKey: @"FairPlay Mescal exchange unavailable" }];
		}
		return nil;
	}
	__typeof__(orig_fp_exchangeData) orig = WS_LOAD_ORIG(orig_fp_exchangeData);
	return orig != NULL ? orig(self, cmd, data, error) : nil;
}

static BOOL (*orig_fp_isComplete)(id, SEL);
static BOOL
hook_fp_isComplete(id self, SEL cmd)
{
	(void)self;
	(void)cmd;
	return YES;
}

static BOOL (*orig_fp_verifySig)(id, SEL, id, id, NSError *__autoreleasing *);
static BOOL
hook_fp_verifySig(id self, SEL cmd, id sig, id data, NSError *__autoreleasing *error)
{
	if (objc_getAssociatedObject(self, kWsFpStubKey) != nil) {
		if (error != NULL) *error = nil;
		return YES;
	}
	__typeof__(orig_fp_verifySig) orig = WS_LOAD_ORIG(orig_fp_verifySig);
	return orig != NULL ? orig(self, cmd, sig, data, error) : NO;
}

static BOOL (*orig_fp_verifyPrime)(id, SEL, id, NSError *__autoreleasing *);
static BOOL
hook_fp_verifyPrime(id self, SEL cmd, id sig, NSError *__autoreleasing *error)
{
	if (objc_getAssociatedObject(self, kWsFpStubKey) != nil) {
		if (error != NULL) *error = nil;
		return YES;
	}
	__typeof__(orig_fp_verifyPrime) orig = WS_LOAD_ORIG(orig_fp_verifyPrime);
	return orig != NULL ? orig(self, cmd, sig, error) : NO;
}

/* ---- AMSKeybag / StoreServices / NSXPCConnection FairPlay Guards ---- */

static unsigned int (*orig_kb_fp_ctx)(id, SEL, NSError *__autoreleasing *);
static unsigned int
hook_kb_fp_ctx(id self, SEL cmd, NSError *__autoreleasing *error)
{
	if (!ws_fp_can_probe_native()) {
		if (error != NULL) {
			*error = [NSError errorWithDomain:@"AMSErrorDomain"
			                             code:505
			                         userInfo:@{ NSLocalizedDescriptionKey: @"FairPlay context unavailable" }];
		}
		return 0u;
	}
	__typeof__(orig_kb_fp_ctx) orig = WS_LOAD_ORIG(orig_kb_fp_ctx);
	if (orig == NULL) return 0u;
	unsigned int ctx = orig(self, cmd, error);
	if (ctx != 0u) ws_cb_ok(&g_fp_cb_mu, &g_fp_cb);
	else ws_fp_record_fail();
	return ctx;
}

static unsigned int (*orig_kb_fp_ctx_swift)(id, SEL, NSError *__autoreleasing *);
static unsigned int
hook_kb_fp_ctx_swift(id self, SEL cmd, NSError *__autoreleasing *error)
{
	if (!ws_fp_can_probe_native()) {
		if (error != NULL) {
			*error = [NSError errorWithDomain:@"AMSErrorDomain"
			                             code:505
			                         userInfo:@{ NSLocalizedDescriptionKey: @"FairPlay context unavailable" }];
		}
		return 0u;
	}
	__typeof__(orig_kb_fp_ctx_swift) orig = WS_LOAD_ORIG(orig_kb_fp_ctx_swift);
	if (orig == NULL) return 0u;
	unsigned int ctx = orig(self, cmd, error);
	if (ctx != 0u) ws_cb_ok(&g_fp_cb_mu, &g_fp_cb);
	else ws_fp_record_fail();
	return ctx;
}

static BOOL (*orig_kb_import_div)(id, SEL, id, NSError *__autoreleasing *);
static BOOL
hook_kb_import_div(id self, SEL cmd, id data, NSError *__autoreleasing *error)
{
	if (!ws_fp_can_probe_native()) {
		if (error != NULL) {
			*error = [NSError errorWithDomain:@"AMSErrorDomain"
			                             code:505
			                         userInfo:@{ NSLocalizedDescriptionKey: @"FairPlay diversity bag unavailable" }];
		}
		return NO;
	}
	__typeof__(orig_kb_import_div) orig = WS_LOAD_ORIG(orig_kb_import_div);
	if (orig == NULL) return NO;
	BOOL ok = orig(self, cmd, data, error);
	if (ok) ws_cb_ok(&g_fp_cb_mu, &g_fp_cb);
	else ws_fp_record_fail();
	return ok;
}

/* ---- AMSKeybag kbsync & importKeybag hooks (unblocks Store finish provisioning) ---- */

static _Thread_local int t_in_kb_sync = 0;
static _Thread_local int t_in_kb_import = 0;
static volatile uint32_t g_kb_log_cnt = 0u;

static uint64_t
ws_extract_account_dsid_value(id accountID)
{
	uint64_t val = 0ULL;
	if ([accountID isKindOfClass:[NSNumber class]]) {
		val = [(NSNumber *)accountID unsignedLongLongValue];
	} else if ([accountID isKindOfClass:[NSString class]]) {
		(void)ws_parse_u64_strict([(NSString *)accountID UTF8String], &val);
	}
	if (val == UINT64_MAX || val == (UINT64_MAX - 1ULL)) {
		return 0ULL;
	}
	return val;
}

static NSData *
ws_fetch_local_kbsync(uint64_t dsid)
{
	if (dsid == 0ULL || t_in_anisette_fetch > 0 || ws_cb_is_open(&g_ani_cb_mu, &g_ani_cb)) {
		return nil;
	}
	NSString *baseStr = ws_anisette_configured_url();
	if (baseStr == nil || !ws_anisette_is_loopback_url(baseStr.UTF8String)) {
		return nil;
	}
	char hw_buf[41] = "";
	Class devCls = objc_getClass("AMSDevice");
	SEL guidSel = sel_registerName("deviceGUID");
	if (devCls != Nil && [(id)devCls respondsToSelector:guidSel]) {
		id guidObj = ((id (*)(id, SEL))objc_msgSend)((id)devCls, guidSel);
		if ([guidObj isKindOfClass:[NSString class]]) {
			const char *gs = [(NSString *)guidObj UTF8String];
			if (gs != NULL) {
				size_t glen = strlen(gs);
				if (ws_is_valid_hw_hex(gs, glen) && glen < sizeof(hw_buf)) {
					memcpy(hw_buf, gs, glen + 1u);
				}
			}
		}
	}
	NSString *suffix = (hw_buf[0] != '\0')
	    ? [NSString stringWithFormat:@"/kbsync?dsid=%llu&hw=%s", (unsigned long long)dsid, hw_buf]
	    : [NSString stringWithFormat:@"/kbsync?dsid=%llu", (unsigned long long)dsid];
	long status = 0;
	NSData *respData = ws_anisette_loopback_req(@"GET", suffix, nil, nil, &status);
	if (status != 200 || respData == nil || respData.length == 0) {
		return nil;
	}
	id parsed = [NSJSONSerialization JSONObjectWithData:respData options:0 error:nil];
	if (![parsed isKindOfClass:[NSDictionary class]]) {
		return nil;
	}
	id b64 = ((NSDictionary *)parsed)[@"kbsync"];
	if (![b64 isKindOfClass:[NSString class]] || [(NSString *)b64 length] < 64) {
		return nil;
	}
	NSData *pkt = [[NSData alloc] initWithBase64EncodedString:(NSString *)b64 options:0];
	if (pkt.length < 64) {
		return nil;
	}
	return pkt;
}

typedef id (*ws_kb_sync_fn_t)(id, SEL, id, unsigned int, NSError *__autoreleasing *);
static ws_kb_sync_fn_t orig_kb_sync_acct = NULL;
static ws_kb_sync_fn_t orig_kb_sync_legacy = NULL;
static ws_kb_sync_fn_t orig_kb_sync_swift = NULL;

static id
ws_kb_sync_common(ws_kb_sync_fn_t fn, id self, SEL cmd, id accountID,
    unsigned int txType, NSError *__autoreleasing *error)
{
	if (fn == NULL) return nil;
	if (t_in_kb_sync > 0) {
		return fn(self, cmd, accountID, txType, error);
	}
	uint64_t dsid = ws_extract_account_dsid_value(accountID);
	if (!ws_fp_can_probe_native()) {
		if (dsid != 0ULL) {
			NSData *pkt = ws_fetch_local_kbsync(dsid);
			if (pkt.length > 0) {
				if (__atomic_fetch_add(&g_kb_log_cnt, 1u, __ATOMIC_RELAXED) < 4u) {
					char lbuf[160];
					snprintf(lbuf, sizeof(lbuf),
					    "waffle_store26(%s): AMSKeybag kbsync loopback OK (tx=%u bytes=%lu)\n",
					    g_prog, txType, (unsigned long)pkt.length);
					ws_log(lbuf);
				}
				if (error != NULL) *error = nil;
				return pkt;
			}
		}
		if (error != NULL) {
			*error = [NSError errorWithDomain:@"AMSErrorDomain"
			                             code:505
			                         userInfo:@{ NSLocalizedDescriptionKey: @"FairPlay keybag unavailable" }];
		}
		return nil;
	}
	NSError *origErr = nil;
	t_in_kb_sync++;
	id res = fn(self, cmd, accountID, txType, &origErr);
	t_in_kb_sync--;
	if (res != nil && [res isKindOfClass:[NSData class]] && [(NSData *)res length] > 0) {
		ws_cb_ok(&g_fp_cb_mu, &g_fp_cb);
		if (error != NULL) *error = origErr;
		return res;
	}
	ws_fp_record_fail();
	if (dsid != 0ULL) {
		NSData *pkt = ws_fetch_local_kbsync(dsid);
		if (pkt.length > 0) {
			if (error != NULL) *error = nil;
			return pkt;
		}
	}
	if (error != NULL) *error = origErr;
	return res;
}

static id
hook_kb_sync_acct(id self, SEL cmd, id accountID, unsigned int txType, NSError *__autoreleasing *error)
{
	return ws_kb_sync_common(WS_LOAD_ORIG(orig_kb_sync_acct), self, cmd, accountID, txType, error);
}

static id
hook_kb_sync_legacy(id self, SEL cmd, id accountID, unsigned int txType, NSError *__autoreleasing *error)
{
	return ws_kb_sync_common(WS_LOAD_ORIG(orig_kb_sync_legacy), self, cmd, accountID, txType, error);
}

static id
hook_kb_sync_swift(id self, SEL cmd, id accountID, unsigned int txType, NSError *__autoreleasing *error)
{
	return ws_kb_sync_common(WS_LOAD_ORIG(orig_kb_sync_swift), self, cmd, accountID, txType, error);
}

typedef BOOL (*ws_kb_import_fn_t)(id, SEL, id, NSError *__autoreleasing *);
static ws_kb_import_fn_t orig_kb_import = NULL;
static ws_kb_import_fn_t orig_kb_import_legacy = NULL;

static BOOL
ws_kb_import_common(ws_kb_import_fn_t fn, id self, SEL cmd, id data, NSError *__autoreleasing *error)
{
	if (fn == NULL) return NO;
	if (t_in_kb_import > 0) {
		return fn(self, cmd, data, error);
	}
	NSString *baseStr = ws_anisette_configured_url();
	bool loopback = (baseStr != nil && ws_anisette_is_loopback_url(baseStr.UTF8String));
	if (!ws_fp_can_probe_native()) {
		if (loopback && [data isKindOfClass:[NSData class]] && [(NSData *)data length] > 0) {
			if (__atomic_fetch_add(&g_kb_log_cnt, 1u, __ATOMIC_RELAXED) < 4u) {
				char lbuf[160];
				snprintf(lbuf, sizeof(lbuf),
				    "waffle_store26(%s): AMSKeybag importKeybag accepted (bytes=%lu)\n",
				    g_prog, (unsigned long)[(NSData *)data length]);
				ws_log(lbuf);
			}
			if (error != NULL) *error = nil;
			return YES;
		}
		if (error != NULL) {
			*error = [NSError errorWithDomain:@"AMSErrorDomain"
			                             code:505
			                         userInfo:@{ NSLocalizedDescriptionKey: @"FairPlay keybag unavailable" }];
		}
		return NO;
	}
	NSError *origErr = nil;
	t_in_kb_import++;
	BOOL ok = fn(self, cmd, data, &origErr);
	t_in_kb_import--;
	if (ok) {
		ws_cb_ok(&g_fp_cb_mu, &g_fp_cb);
		if (error != NULL) *error = origErr;
		return YES;
	}
	ws_fp_record_fail();
	if (loopback && [data isKindOfClass:[NSData class]] && [(NSData *)data length] > 0) {
		if (error != NULL) *error = nil;
		return YES;
	}
	if (error != NULL) *error = origErr;
	return NO;
}

static BOOL
hook_kb_import(id self, SEL cmd, id data, NSError *__autoreleasing *error)
{
	return ws_kb_import_common(WS_LOAD_ORIG(orig_kb_import), self, cmd, data, error);
}

static BOOL
hook_kb_import_legacy(id self, SEL cmd, id data, NSError *__autoreleasing *error)
{
	return ws_kb_import_common(WS_LOAD_ORIG(orig_kb_import_legacy), self, cmd, data, error);
}

static id (*orig_ss_fp_devtype)(id, SEL);
static id
hook_ss_fp_devtype(id self, SEL cmd)
{
	if (!ws_fp_can_probe_native()) return nil;
	__typeof__(orig_ss_fp_devtype) orig = WS_LOAD_ORIG(orig_ss_fp_devtype);
	if (orig == NULL) return nil;
	id res = orig(self, cmd);
	if (res != nil) ws_cb_ok(&g_fp_cb_mu, &g_fp_cb);
	else ws_fp_record_fail();
	return res;
}

static ws_ssv_sap_init_fn_t orig_ssv_sap_ctx_init = NULL;
__attribute__((ns_returns_retained))
static id
hook_ssv_sap_ctx_init(__attribute__((ns_consumed)) id self, SEL cmd, NSInteger version)
{
	if (!ws_fp_can_probe_native()) return nil;
	ws_ssv_sap_init_fn_t orig = WS_LOAD_ORIG(orig_ssv_sap_ctx_init);
	if (orig == NULL) return nil;
	id res = orig(self, cmd, version);
	if (res == nil) ws_fp_record_fail();
	return res;
}

/* Legacy StoreServices SSVFairPlaySAPSession bridge -> loopback sapd / fast-fail */
static _Thread_local int t_in_ssv_sap = 0;

static id (*orig_ssv_sig_err)(id, SEL, id, NSError *__autoreleasing *);
static id
hook_ssv_sig_err(id self, SEL cmd, id data, NSError *__autoreleasing *error)
{
	if (t_in_ssv_sap == 0 && data != nil) {
		t_in_ssv_sap++;
		NSData *sig = ws_sapd_sign(data);
		t_in_ssv_sap--;
		if (sig.length > 0) {
			if (__atomic_fetch_add(&g_sapd_log_cnt, 1u, __ATOMIC_RELAXED) < 8u) {
				char lbuf[160];
				snprintf(lbuf, sizeof(lbuf), "waffle_store26(%s): SSVFairPlaySAPSession signatureWithData %lu -> %lu B\n",
				    g_prog, (unsigned long)[(NSData *)data length], (unsigned long)sig.length);
				ws_log(lbuf);
			}
			if (error != NULL) *error = nil;
			return sig;
		}
	}
	if (!ws_fp_can_probe_native()) {
		if (error != NULL) {
			*error = [NSError errorWithDomain:@"SSVFairPlayErrorDomain"
			                             code:-1
			                         userInfo:@{ NSLocalizedDescriptionKey: @"FairPlay SAP signing unavailable" }];
		}
		return nil;
	}
	__typeof__(orig_ssv_sig_err) orig = WS_LOAD_ORIG(orig_ssv_sig_err);
	return orig != NULL ? orig(self, cmd, data, error) : nil;
}

static id (*orig_ssv_isign_err)(id, SEL, id, NSError *__autoreleasing *);
static id
hook_ssv_isign_err(id self, SEL cmd, id data, NSError *__autoreleasing *error)
{
	if (t_in_ssv_sap == 0 && data != nil) {
		t_in_ssv_sap++;
		NSData *sig = ws_sapd_sign(data);
		t_in_ssv_sap--;
		if (sig.length > 0) {
			if (error != NULL) *error = nil;
			return sig;
		}
	}
	if (!ws_fp_can_probe_native()) {
		if (error != NULL) {
			*error = [NSError errorWithDomain:@"SSVFairPlayErrorDomain"
			                             code:-1
			                         userInfo:@{ NSLocalizedDescriptionKey: @"FairPlay SAP signing unavailable" }];
		}
		return nil;
	}
	__typeof__(orig_ssv_isign_err) orig = WS_LOAD_ORIG(orig_ssv_isign_err);
	return orig != NULL ? orig(self, cmd, data, error) : nil;
}

static void (*orig_ssv_sign_comp)(id, SEL, id, void (^)(NSData *, NSError *));
static void
hook_ssv_sign_comp(id self, SEL cmd, id data, void (^completion)(NSData *, NSError *))
{
	__typeof__(orig_ssv_sign_comp) orig = WS_LOAD_ORIG(orig_ssv_sign_comp);
	if (completion != nil && data != nil) {
		void (^cb)(NSData *, NSError *) = [completion copy];
		dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{
			NSData *sig = ws_sapd_sign(data);
			if (sig.length > 0) {
				cb(sig, nil);
				return;
			}
			if (!ws_fp_can_probe_native()) {
				NSError *err = [NSError errorWithDomain:@"SSVFairPlayErrorDomain"
				                                   code:-1
				                               userInfo:@{ NSLocalizedDescriptionKey: @"FairPlay SAP signing unavailable" }];
				cb(nil, err);
				return;
			}
			if (orig != NULL) {
				orig(self, cmd, data, cb);
			} else {
				cb(nil, nil);
			}
		});
		return;
	}
	if (orig != NULL) {
		orig(self, cmd, data, completion);
	}
}

static BOOL (*orig_ssv_primed)(id, SEL);
static BOOL
hook_ssv_primed(id self, SEL cmd)
{
	(void)self;
	(void)cmd;
	return YES;
}

static void (*orig_ssv_sub_enum)(id, SEL, id);
static void
hook_ssv_sub_enum(id self, SEL cmd, id block)
{
	if (!ws_fp_can_probe_native()) return;
	__typeof__(orig_ssv_sub_enum) orig = WS_LOAD_ORIG(orig_ssv_sub_enum);
	if (orig != NULL) orig(self, cmd, block);
}

static id (*orig_ssv_sub_status)(id, SEL, unsigned long long);
static id
hook_ssv_sub_status(id self, SEL cmd, unsigned long long accountUID)
{
	if (!ws_fp_can_probe_native()) return nil;
	__typeof__(orig_ssv_sub_status) orig = WS_LOAD_ORIG(orig_ssv_sub_status);
	if (orig == NULL) return nil;
	id res = orig(self, cmd, accountUID);
	if (res == nil) ws_fp_record_fail();
	return res;
}

static BOOL (*orig_ssv_sub_stop)(id, SEL, NSError *__autoreleasing *);
static BOOL
hook_ssv_sub_stop(id self, SEL cmd, NSError *__autoreleasing *error)
{
	if (!ws_fp_can_probe_native()) {
		if (error != NULL) {
			*error = [NSError errorWithDomain:@"SSVFairPlayErrorDomain"
			                             code:-1
			                         userInfo:@{ NSLocalizedDescriptionKey: @"FairPlay unavailable" }];
		}
		return NO;
	}
	__typeof__(orig_ssv_sub_stop) orig = WS_LOAD_ORIG(orig_ssv_sub_stop);
	if (orig == NULL) return NO;
	BOOL ok = orig(self, cmd, error);
	if (!ok) ws_fp_record_fail();
	return ok;
}

static BOOL (*orig_ssv_sub_import1)(id, SEL, id, NSError *__autoreleasing *);
static BOOL
hook_ssv_sub_import1(id self, SEL cmd, id data, NSError *__autoreleasing *error)
{
	if (!ws_fp_can_probe_native()) {
		if (error != NULL) {
			*error = [NSError errorWithDomain:@"SSVFairPlayErrorDomain"
			                             code:-1
			                         userInfo:@{ NSLocalizedDescriptionKey: @"FairPlay unavailable" }];
		}
		return NO;
	}
	__typeof__(orig_ssv_sub_import1) orig = WS_LOAD_ORIG(orig_ssv_sub_import1);
	if (orig == NULL) return NO;
	BOOL ok = orig(self, cmd, data, error);
	if (!ok) ws_fp_record_fail();
	return ok;
}

static BOOL (*orig_ssv_sub_import2)(id, SEL, id, id, NSError *__autoreleasing *);
static BOOL
hook_ssv_sub_import2(id self, SEL cmd, id data, id leaseInfo, NSError *__autoreleasing *error)
{
	if (!ws_fp_can_probe_native()) {
		if (error != NULL) {
			*error = [NSError errorWithDomain:@"SSVFairPlayErrorDomain"
			                             code:-1
			                         userInfo:@{ NSLocalizedDescriptionKey: @"FairPlay unavailable" }];
		}
		return NO;
	}
	__typeof__(orig_ssv_sub_import2) orig = WS_LOAD_ORIG(orig_ssv_sub_import2);
	if (orig == NULL) return NO;
	BOOL ok = orig(self, cmd, data, leaseInfo, error);
	if (!ok) ws_fp_record_fail();
	return ok;
}

static BOOL (*orig_ssv_sub_genbag)(id, SEL, unsigned long long, unsigned int, id, NSData *__autoreleasing *, NSError *__autoreleasing *);
static BOOL
hook_ssv_sub_genbag(id self, SEL cmd, unsigned long long accountUID, unsigned int txType,
    id machineIDData, NSData *__autoreleasing *outBagData, NSError *__autoreleasing *error)
{
	if (!ws_fp_can_probe_native()) {
		if (outBagData != NULL) *outBagData = nil;
		if (error != NULL) {
			*error = [NSError errorWithDomain:@"SSVFairPlayErrorDomain"
			                             code:-1
			                         userInfo:@{ NSLocalizedDescriptionKey: @"FairPlay unavailable" }];
		}
		return NO;
	}
	__typeof__(orig_ssv_sub_genbag) orig = WS_LOAD_ORIG(orig_ssv_sub_genbag);
	if (orig == NULL) return NO;
	BOOL ok = orig(self, cmd, accountUID, txType, machineIDData, outBagData, error);
	if (!ok) ws_fp_record_fail();
	return ok;
}

static ws_xpc_init_mach_fn_t orig_fp_xpc_init_mach = NULL;
__attribute__((ns_returns_retained))
static id
hook_fp_xpc_init_mach(__attribute__((ns_consumed)) id self, SEL cmd, id serviceName, NSUInteger options)
{
	ws_xpc_init_mach_fn_t orig = WS_LOAD_ORIG(orig_fp_xpc_init_mach);
	const char *svc_c = [serviceName isKindOfClass:[NSString class]]
	    ? [(NSString *)serviceName UTF8String]
	    : NULL;
	if (!ws_fp_can_probe_native() && ws_is_blocked_fairplay_xpc(svc_c)) {
		Class listenerCls = objc_getClass("NSXPCListener");
		SEL s_anon = sel_registerName("anonymousListener");
		SEL s_ep = sel_registerName("endpoint");
		SEL s_init_ep = sel_registerName("initWithListenerEndpoint:");
		SEL s_inv = sel_registerName("invalidate");
		if (listenerCls != Nil &&
		    [(id)listenerCls respondsToSelector:s_anon] &&
		    [self respondsToSelector:s_init_ep]) {
			id listener = ((id (*)(id, SEL))objc_msgSend)((id)listenerCls, s_anon);
			id ep = (listener != nil && [listener respondsToSelector:s_ep])
			    ? ((id (*)(id, SEL))objc_msgSend)(listener, s_ep)
			    : nil;
			if (ep != nil) {
				id conn = ((ws_xpc_init_ep_fn_t)objc_msgSend)(self, s_init_ep, ep);
				if ([listener respondsToSelector:s_inv]) {
					((void (*)(id, SEL))objc_msgSend)(listener, s_inv);
				}
				if (conn != nil && [conn respondsToSelector:s_inv]) {
					((void (*)(id, SEL))objc_msgSend)(conn, s_inv);
				}
				return conn;
			}
			if (listener != nil && [listener respondsToSelector:s_inv]) {
				((void (*)(id, SEL))objc_msgSend)(listener, s_inv);
			}
		}
	}
	return orig != NULL ? orig(self, cmd, serviceName, options) : nil;
}

/* ---- NSPPrivateAccessTokenFetcher Fast-Fail (eliminates 30s PAT stall) ---- */

static volatile uint32_t g_pat_log_cnt = 0u;
static void (*orig_pat_fetch)(id, SEL, dispatch_queue_t, id);
static void
hook_pat_fetch(id self, SEL cmd, dispatch_queue_t queue, id handler)
{
	(void)self;
	(void)cmd;
	if (__atomic_fetch_add(&g_pat_log_cnt, 1u, __ATOMIC_RELAXED) < 2u) {
		char lbuf[128];
		snprintf(lbuf, sizeof(lbuf), "waffle_store26(%s): PAT fetch fast-fail\n", g_prog);
		ws_log(lbuf);
	}
	if (handler == nil) return;
	void (^done)(NSData *, NSError *) = [(void (^)(NSData *, NSError *))handler copy];
	NSError *err = [NSError errorWithDomain:@"NSPErrorDomain"
	                                   code:1
	                               userInfo:@{ NSLocalizedDescriptionKey: @"PAT unavailable on device" }];
	dispatch_queue_t q = queue != nil ? queue : dispatch_get_global_queue(QOS_CLASS_DEFAULT, 0);
	dispatch_async(q, ^{
		done(nil, err);
	});
}

/* ---- ISAMSBagShim absinthe-requests Fallback ---- */

static NSArray *
ws_absinthe_array(void)
{
	static NSArray *arr = nil;
	static dispatch_once_t onceToken;
	dispatch_once(&onceToken, ^{
		NSData *d = [NSData dataWithBytes:kWsAbsintheRequestsJSON length:strlen(kWsAbsintheRequestsJSON)];
		id obj = [NSJSONSerialization JSONObjectWithData:d options:0 error:nil];
		if ([obj isKindOfClass:[NSArray class]]) {
			arr = (NSArray *)obj;
		}
	});
	return arr;
}

static id (*orig_shim_arrayForKey)(id, SEL, id);
static id
hook_shim_arrayForKey(id self, SEL cmd, id key)
{
	__typeof__(orig_shim_arrayForKey) orig = WS_LOAD_ORIG(orig_shim_arrayForKey);
	id r = orig != NULL ? orig(self, cmd, key) : nil;
	if (r == nil && [key isKindOfClass:[NSString class]] && [(NSString *)key isEqualToString:@"absinthe-requests"]) {
		return ws_absinthe_array();
	}
	return r;
}

static id (*orig_shim_bagVal)(id, SEL, id, NSInteger);
static id
hook_shim_bagVal(id self, SEL cmd, id key, NSInteger valType)
{
	__typeof__(orig_shim_bagVal) orig = WS_LOAD_ORIG(orig_shim_bagVal);
	id r = orig != NULL ? orig(self, cmd, key, valType) : nil;
	if (r == nil && [key isKindOfClass:[NSString class]] && [(NSString *)key isEqualToString:@"absinthe-requests"]) {
		return ws_absinthe_array();
	}
	return r;
}

/* ---- accountsd iTunes Store Account Type Seed ---- */

static id (*orig_acd_moc)(id, SEL);
static id
hook_acd_moc(id self, SEL cmd)
{
	static int ran = 0;
	__typeof__(orig_acd_moc) orig = WS_LOAD_ORIG(orig_acd_moc);
	id ctx = orig != NULL ? orig(self, cmd) : nil;
	if (__atomic_exchange_n(&ran, 1, __ATOMIC_ACQ_REL) == 0) {
		Class initCls = objc_getClass("ACDDatabaseInitializer");
		if (initCls != Nil) {
			id allocObj = ((ws_objc_alloc_fn_t)objc_msgSend)((id)initCls, sel_registerName("alloc"));
			id initr = allocObj != nil ? ((ws_objc_init1_fn_t)objc_msgSend)(
			    allocObj, sel_registerName("initWithDatabaseConnection:"), self) : nil;
			if (initr != nil) {
				((void (*)(id, SEL))objc_msgSend)(initr, sel_registerName("_addiTunesStoreAccountType"));
				NSError *err = nil;
				BOOL ok = ((BOOL (*)(id, SEL, NSError *__autoreleasing *))objc_msgSend)(
				    self, sel_registerName("saveWithError:"), &err);
				if (!ok || err != nil) {
					char buf[160];
					snprintf(buf, sizeof(buf), "waffle_store26[accountsd]: _addiTunesStoreAccountType saved=%d err=%ld\n",
					    ok ? 1 : 0, err != nil ? (long)err.code : 0L);
					ws_log(buf);
				}
			}
		}
	}
	return ctx;
}

/* ---- Storefront apiToken Capture, accountsd /auth/v1/native->fast, MediaToken & Icon Fix ---- */

static pthread_mutex_t g_token_mu = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t g_token_cv = PTHREAD_COND_INITIALIZER;
static char g_api_token[1536] = "";
static volatile int g_api_tok_inflight = 0;
static volatile int g_auth_native_log_cnt = 0;
static volatile uint32_t g_appstore_proxy_log_cnt = 0u;

static pthread_mutex_t g_web_jwt_mu = PTHREAD_MUTEX_INITIALIZER;
static char g_web_jwt[2048] = "";
static int64_t g_web_jwt_ts_ms = 0LL;
static int64_t g_web_jwt_fail_ts_ms = 0LL;
static _Thread_local int t_in_web_jwt_fetch = 0;

static bool
ws_has_native_api_token(void)
{
	pthread_mutex_lock(&g_token_mu);
	bool has = (g_api_token[0] != '\0');
	pthread_mutex_unlock(&g_token_mu);
	return has;
}

static NSURLSession *
ws_web_jwt_session(void)
{
	static NSURLSession *session = nil;
	static dispatch_once_t onceToken;
	dispatch_once(&onceToken, ^{
		NSURLSessionConfiguration *cfg = [NSURLSessionConfiguration ephemeralSessionConfiguration];
		ws_disable_http3_on_config(cfg);
		cfg.timeoutIntervalForRequest = 8.0;
		cfg.timeoutIntervalForResource = 8.0;
		cfg.requestCachePolicy = NSURLRequestReloadIgnoringLocalCacheData;
		cfg.HTTPShouldSetCookies = NO;
		cfg.HTTPCookieStorage = nil;
		cfg.URLCache = nil;
		cfg.HTTPMaximumConnectionsPerHost = 2;
		session = [NSURLSession sessionWithConfiguration:cfg];
	});
	return session;
}

static NSString *
ws_fetch_public_web_jwt(const char *app_host)
{
	if (app_host == NULL || app_host[0] == '\0' ||
	    t_in_web_jwt_fetch > 0 || pthread_main_np() != 0) {
		return nil;
	}
	pthread_mutex_lock(&g_web_jwt_mu);
	int64_t now_ms = ws_monotonic_ms();
	if (g_web_jwt[0] != '\0' && g_web_jwt_ts_ms > 0LL &&
	    now_ms >= g_web_jwt_ts_ms && (now_ms - g_web_jwt_ts_ms) < 3600000LL) {
		NSString *cached = [NSString stringWithUTF8String:g_web_jwt];
		pthread_mutex_unlock(&g_web_jwt_mu);
		return cached;
	}
	if (g_web_jwt_fail_ts_ms > 0LL &&
	    now_ms >= g_web_jwt_fail_ts_ms && (now_ms - g_web_jwt_fail_ts_ms) < 60000LL) {
		pthread_mutex_unlock(&g_web_jwt_mu);
		return nil;
	}

	t_in_web_jwt_fetch++;
	char found_jwt[2048] = "";
	bool ok = false;

	@autoreleasepool {
		char browse_url_c[256];
		bool is_books_host = (strcmp(app_host, "books.apple.com") == 0);
		int bw = snprintf(browse_url_c, sizeof(browse_url_c),
		    is_books_host ? "https://%s/us" : "https://%s/cn/browse", app_host);
		NSURL *browseURL = (bw > 0 && (size_t)bw < sizeof(browse_url_c))
		    ? [NSURL URLWithString:[NSString stringWithUTF8String:browse_url_c]] : nil;
		if (browseURL != nil) {
			NSMutableURLRequest *hreq = [NSMutableURLRequest requestWithURL:browseURL];
			hreq.HTTPMethod = @"GET";
			hreq.timeoutInterval = 8.0;
			[hreq setValue:@WS_WEB_JWT_UA forHTTPHeaderField:@"User-Agent"];
			[hreq setValue:@"text/html,application/xhtml+xml,*/*;q=0.8" forHTTPHeaderField:@"Accept"];

			long hst = 0;
			NSData *htmlData = ws_sync_http_request_ms(ws_web_jwt_session(), hreq,
			    9000LL, 6u * 1024u * 1024u, &hst);
			char js_url_c[512] = "";
			bool html_ok = (hst == 200 || (is_books_host && hst == 404));
			if (html_ok && htmlData != nil && htmlData.length >= 120u &&
			    ws_extract_es256_jwt((const char *)htmlData.bytes, htmlData.length,
			        found_jwt, sizeof(found_jwt))) {
				ok = true;
			} else if (html_ok && htmlData != nil && htmlData.length > 0 &&
			    ws_extract_web_js_url((const char *)htmlData.bytes, htmlData.length,
			        app_host, js_url_c, sizeof(js_url_c))) {
				NSURL *jsURL = [NSURL URLWithString:[NSString stringWithUTF8String:js_url_c]];
				if (jsURL != nil) {
					NSMutableURLRequest *jreq = [NSMutableURLRequest requestWithURL:jsURL];
					jreq.HTTPMethod = @"GET";
					jreq.timeoutInterval = 8.0;
					[jreq setValue:@WS_WEB_JWT_UA forHTTPHeaderField:@"User-Agent"];
					[jreq setValue:@"*/*" forHTTPHeaderField:@"Accept"];

					long jst = 0;
					NSData *jsData = ws_sync_http_request_ms(ws_web_jwt_session(), jreq,
					    9000LL, 10u * 1024u * 1024u, &jst);
					if (jst == 200 && jsData != nil && jsData.length >= 120u &&
					    ws_extract_es256_jwt((const char *)jsData.bytes, jsData.length,
					        found_jwt, sizeof(found_jwt))) {
						ok = true;
					}
				}
			}
		}
	}
	t_in_web_jwt_fetch--;

	NSString *result = nil;
	size_t jwt_len = 0u;
	int64_t done_ms = ws_monotonic_ms();
	if (ok && found_jwt[0] != '\0') {
		jwt_len = strlen(found_jwt);
		strlcpy(g_web_jwt, found_jwt, sizeof(g_web_jwt));
		g_web_jwt_ts_ms = done_ms;
		g_web_jwt_fail_ts_ms = 0LL;
		result = [NSString stringWithUTF8String:g_web_jwt];
	} else {
		g_web_jwt_fail_ts_ms = done_ms;
	}
	pthread_mutex_unlock(&g_web_jwt_mu);

	if (result != nil) {
		char lbuf[160];
		snprintf(lbuf, sizeof(lbuf), "waffle_store26(%s): fetched public web JWT (len=%zu)\n",
		    g_prog, jwt_len);
		ws_log(lbuf);
	} else {
		char lbuf[160];
		snprintf(lbuf, sizeof(lbuf), "waffle_store26(%s): public web JWT fetch failed (backoff 60s)\n",
		    g_prog);
		ws_log(lbuf);
	}
	return result;
}

static void
ws_capture_api_token(NSData *data)
{
	if (data == nil || data.length < 40 || data.length > 65536) return;
	NSString *str = [[NSString alloc] initWithData:data encoding:NSUTF8StringEncoding];
	if (str == nil) return;
	const char *body = str.UTF8String;
	if (body == NULL) return;
	char best[1536] = "";
	size_t best_len = 0u;
	for (const char *p = body; *p != '\0'; p++) {
		if (*p == '"') {
			const char *end = strchr(p + 1, '"');
			if (end == NULL) break;
			size_t len = (size_t)(end - p - 1);
			if (len > best_len && len < sizeof(best)) {
				best_len = len;
				memcpy(best, p + 1, len);
				best[len] = '\0';
			}
			p = end;
		}
	}
	if (best_len > 40u) {
		pthread_mutex_lock(&g_token_mu);
		bool changed = (strcmp(g_api_token, best) != 0);
		if (changed) {
			strlcpy(g_api_token, best, sizeof(g_api_token));
			pthread_cond_broadcast(&g_token_cv);
		}
		pthread_mutex_unlock(&g_token_mu);
		if (changed) {
			char buf[128];
			snprintf(buf, sizeof(buf), "waffle_store26(%s): captured storefront apiToken (%zu chars)\n",
			    g_prog, best_len);
			ws_log(buf);
		}
	}
}

static id
ws_make_media_token_from_string(NSString *tokStr)
{
	if (tokStr == nil || tokStr.length == 0) return nil;
	Class tokCls = objc_getClass("AMSMediaToken");
	if (tokCls == Nil) return nil;
	NSDate *exp = [NSDate dateWithTimeIntervalSinceNow:36000.0];
	id allocObj = ((ws_objc_alloc_fn_t)objc_msgSend)((id)tokCls, sel_registerName("alloc"));
	if (allocObj == nil) return nil;
	return ((ws_media_tok_init_fn_t)objc_msgSend)(
	    allocObj, sel_registerName("initWithString:expirationDate:lifetime:valid:"),
	    tokStr, exp, 36000.0, YES);
}

static id
ws_make_media_token(void)
{
	char buf[1536] = "";
	pthread_mutex_lock(&g_token_mu);
	strlcpy(buf, g_api_token, sizeof(buf));
	pthread_mutex_unlock(&g_token_mu);

	if (buf[0] == '\0') return nil;
	return ws_make_media_token_from_string([NSString stringWithUTF8String:buf]);
}

static id
ws_prepare_catalog_request(id req)
{
	if (req == nil || ![req isKindOfClass:[NSURLRequest class]]) {
		return req;
	}
	NSURLRequest *urlReq = (NSURLRequest *)req;
	NSURL *url = urlReq.URL;
	NSString *host = url.host;
	if (url == nil || host == nil || host.length == 0) {
		return req;
	}

	if (g_is_appstore &&
	    ([host caseInsensitiveCompare:@"amp-api.apps.apple.com"] == NSOrderedSame ||
	     [host caseInsensitiveCompare:@"amp-api-edge.apps.apple.com"] == NSOrderedSame)) {
		NSString *authHdr = [urlReq valueForHTTPHeaderField:@"Authorization"];
		bool hasSentinel = (authHdr != nil && [authHdr containsString:@WS_APPSTORE_PROXY_SENTINEL]);
		if (hasSentinel || authHdr.length == 0) {
			NSURLComponents *comps = [NSURLComponents componentsWithURL:url resolvingAgainstBaseURL:NO];
			if (comps == nil) return req;
			NSString *origPath = comps.percentEncodedPath;
			if (origPath == nil || origPath.length == 0) {
				origPath = @"/";
			} else if (![origPath hasPrefix:@"/"]) {
				origPath = [@"/" stringByAppendingString:origPath];
			}
			if ([origPath hasPrefix:@"/api/apps/"]) {
				return req;
			}
			comps.host = @"apps.apple.com";
			comps.percentEncodedPath = [@"/api/apps" stringByAppendingString:origPath];
			NSURL *newURL = comps.URL;
			if (newURL == nil) return req;
			NSMutableURLRequest *mreq = [urlReq mutableCopy];
			if (mreq == nil) return req;
			mreq.URL = newURL;
			[mreq setValue:nil forHTTPHeaderField:@"Authorization"];
			[mreq setValue:nil forHTTPHeaderField:@"X-Apple-Store-Front"];
			[mreq setValue:nil forHTTPHeaderField:@"X-Apple-Client-Application"];
			if ([mreq valueForHTTPHeaderField:@"Host"] != nil) {
				[mreq setValue:nil forHTTPHeaderField:@"Host"];
			}
			[mreq setValue:@"https://apps.apple.com" forHTTPHeaderField:@"Origin"];
			if (__atomic_fetch_add(&g_appstore_proxy_log_cnt, 1u, __ATOMIC_RELAXED) < 8u) {
				char safePath[128];
				char lbuf[224];
				NSString *newStr = newURL.absoluteString;
				ws_format_safe_url_path(newStr != nil ? newStr.UTF8String : NULL, safePath, sizeof(safePath));
				snprintf(lbuf, sizeof(lbuf), "waffle_store26(AppStore): proxy rewrite -> %s\n", safePath);
				ws_log(lbuf);
			}
			return mreq;
		}
		return req;
	}

	if (g_is_books) {
		NSString *sfHdr = [urlReq valueForHTTPHeaderField:@"X-Apple-Store-Front"];
		if (sfHdr != nil && [sfHdr hasPrefix:@"143465"] && g_storefront != nil) {
			NSMutableURLRequest *mreq = [urlReq mutableCopy];
			if (mreq != nil) {
				[mreq setValue:g_storefront forHTTPHeaderField:@"X-Apple-Store-Front"];
				urlReq = mreq;
				req = mreq;
			}
		}
	}

	if ((g_is_music || g_is_podcasts || g_is_books) && !ws_has_native_api_token()) {
		const char *hostC = host.UTF8String;
		NSString *wantOrigin = nil;
		if (g_is_music && hostC != NULL &&
		    ws_strcasestr_ascii(hostC, "amp-api") &&
		    ws_strcasestr_ascii(hostC, "music.apple.com")) {
			wantOrigin = @"https://music.apple.com";
		} else if (g_is_podcasts && hostC != NULL &&
		    ws_strcasestr_ascii(hostC, "amp-api") &&
		    ws_strcasestr_ascii(hostC, "podcasts.apple.com")) {
			wantOrigin = @"https://podcasts.apple.com";
		} else if (g_is_books && hostC != NULL &&
		    ws_strcasestr_ascii(hostC, "amp-api") &&
		    ws_strcasestr_ascii(hostC, "books.apple.com")) {
			wantOrigin = @"https://books.apple.com";
		}
		if (wantOrigin != nil) {
			NSString *curOrigin = [urlReq valueForHTTPHeaderField:@"Origin"];
			bool needOrigin = (curOrigin == nil || [curOrigin caseInsensitiveCompare:wantOrigin] != NSOrderedSame);
			NSURL *patchedURL = nil;
			/* Clean-room Podcasts compatibility: strip transcripts on include[...]/extend[...]/with,
			 * and on /groupings drop views= and map platform=ios -> iphone. */
			if (g_is_podcasts) {
				bool isGroupings = (url.path != nil && [url.path containsString:@"/groupings"]);
				NSURLComponents *comps = [NSURLComponents componentsWithURL:url resolvingAgainstBaseURL:NO];
				if (comps != nil && comps.queryItems.count > 0) {
					NSMutableArray<NSURLQueryItem *> *kept = [NSMutableArray arrayWithCapacity:comps.queryItems.count];
					bool changed = false;
					for (NSURLQueryItem *qi in comps.queryItems) {
						NSString *qname = qi.name;
						NSString *qval = qi.value;
						if (isGroupings && [qname isEqualToString:@"views"]) {
							changed = true;
							continue;
						}
						if (isGroupings && [qname isEqualToString:@"platform"] && qval != nil &&
						    [qval caseInsensitiveCompare:@"ios"] == NSOrderedSame) {
							[kept addObject:[NSURLQueryItem queryItemWithName:@"platform" value:@"iphone"]];
							changed = true;
							continue;
						}
						bool isTranscriptParam = (qname != nil && (
						    [qname isEqualToString:@"with"] ||
						    [qname hasPrefix:@"include["] ||
						    [qname hasPrefix:@"extend["]));
						if (isTranscriptParam && qval.length > 0) {
							NSArray<NSString *> *parts = [qval componentsSeparatedByString:@","];
							NSMutableArray<NSString *> *filtered = [NSMutableArray arrayWithCapacity:parts.count];
							bool itemChanged = false;
							for (NSString *part in parts) {
								NSString *trimmed = [part stringByTrimmingCharactersInSet:[NSCharacterSet whitespaceCharacterSet]];
								if ([trimmed caseInsensitiveCompare:@"transcripts"] == NSOrderedSame) {
									itemChanged = true;
									continue;
								}
								if (part.length > 0) {
									[filtered addObject:part];
								}
							}
							if (itemChanged) {
								changed = true;
								if (filtered.count > 0) {
									[kept addObject:[NSURLQueryItem queryItemWithName:qname
									                                            value:[filtered componentsJoinedByString:@","]]];
								}
								continue;
							}
						}
						[kept addObject:qi];
					}
					if (changed) {
						comps.queryItems = (kept.count > 0) ? kept : nil;
						patchedURL = comps.URL;
					}
				}
			}
			if (needOrigin || patchedURL != nil) {
				NSMutableURLRequest *mreq = [urlReq mutableCopy];
				if (mreq != nil) {
					if (needOrigin) [mreq setValue:wantOrigin forHTTPHeaderField:@"Origin"];
					if (patchedURL != nil) mreq.URL = patchedURL;
					return mreq;
				}
			}
		}
	}
	return req;
}

static id
ws_rewrite_accountsd_auth_request(id req)
{
	if (!g_is_accountsd || req == nil || ![req isKindOfClass:[NSURLRequest class]]) {
		return req;
	}
	NSURLRequest *urlReq = (NSURLRequest *)req;
	NSURL *url = urlReq.URL;
	NSString *method = urlReq.HTTPMethod;
	NSString *host = url.host;
	NSString *path = url.path;
	if (url == nil || method == nil || host == nil || path == nil) return req;
	if ([method caseInsensitiveCompare:@"POST"] != NSOrderedSame ||
	    [host caseInsensitiveCompare:@"auth.itunes.apple.com"] != NSOrderedSame ||
	    ![path isEqualToString:@"/auth/v1/native"]) {
		return req;
	}
	if (ws_anisette_configured_url() == nil) return req;

	NSURLComponents *comps = [NSURLComponents componentsWithURL:url resolvingAgainstBaseURL:NO];
	if (comps == nil) return req;
	comps.path = @"/auth/v1/native/fast";
	NSURL *newURL = comps.URL;
	if (newURL == nil) return req;
	NSMutableURLRequest *mreq = [urlReq mutableCopy];
	if (mreq == nil) return req;
	mreq.URL = newURL;
	if (__atomic_fetch_add(&g_auth_native_log_cnt, 1, __ATOMIC_RELAXED) < 4) {
		ws_log("waffle_store26(accountsd): auth_native rewrite /auth/v1/native -> /auth/v1/native/fast\n");
	}
	return mreq;
}

static volatile uint32_t g_sess_diag_cnt = 0u;
static volatile uint32_t g_media_tok_diag_cnt = 0u;
static volatile uint32_t g_search_bridge_log_cnt = 0u;

/* Clean-Room App Store Search Bridge: iTunes Search API -> amp-api JSON envelope */
static NSDictionary *
ws_translate_itunes_search_to_amp(NSData *rawData, ws_search_kind_t kind, NSString *cc, NSUInteger *countOut)
{
	if (countOut != NULL) *countOut = 0u;
	if (rawData == nil || rawData.length == 0 || cc == nil || cc.length == 0) return nil;
	id parsed = [NSJSONSerialization JSONObjectWithData:rawData options:0 error:nil];
	if (![parsed isKindOfClass:[NSDictionary class]]) return nil;
	id resultsObj = ((NSDictionary *)parsed)[@"results"];
	if (![resultsObj isKindOfClass:[NSArray class]]) return nil;
	NSArray *results = (NSArray *)resultsObj;

	if (kind == WS_SEARCH_HINTS) {
		NSMutableArray<NSString *> *terms = [NSMutableArray arrayWithCapacity:results.count];
		NSMutableSet<NSString *> *seen = [NSMutableSet setWithCapacity:results.count];
		for (id item in results) {
			if (![item isKindOfClass:[NSDictionary class]]) continue;
			id nameObj = ((NSDictionary *)item)[@"trackName"];
			if (ws_nonempty_str(nameObj) && ![seen containsObject:(NSString *)nameObj]) {
				[seen addObject:(NSString *)nameObj];
				[terms addObject:(NSString *)nameObj];
			}
		}
		if (countOut != NULL) *countOut = terms.count;
		return @{ @"results": @{ @"terms": terms } };
	}

	NSMutableArray<NSDictionary *> *apps = [NSMutableArray arrayWithCapacity:results.count];
	for (id item in results) {
		if (![item isKindOfClass:[NSDictionary class]]) continue;
		NSDictionary *r = (NSDictionary *)item;
		id tidObj = r[@"trackId"];
		NSString *idStr = nil;
		if ([tidObj isKindOfClass:[NSNumber class]]) {
			idStr = [(NSNumber *)tidObj stringValue];
		} else if (ws_nonempty_str(tidObj)) {
			idStr = (NSString *)tidObj;
		}
		id nameObj = r[@"trackName"];
		if (idStr.length == 0 || !ws_nonempty_str(nameObj)) continue;

		NSString *artistName = ws_nonempty_str(r[@"artistName"]) ? (NSString *)r[@"artistName"] : @"";
		NSString *bundleId = ws_nonempty_str(r[@"bundleId"]) ? (NSString *)r[@"bundleId"] : @"";
		NSString *artUrl = ws_nonempty_str(r[@"artworkUrl512"]) ? (NSString *)r[@"artworkUrl512"]
		    : (ws_nonempty_str(r[@"artworkUrl100"]) ? (NSString *)r[@"artworkUrl100"]
		    : (ws_nonempty_str(r[@"artworkUrl60"]) ? (NSString *)r[@"artworkUrl60"] : @""));
		NSString *appUrl = ws_nonempty_str(r[@"trackViewUrl"])
		    ? (NSString *)r[@"trackViewUrl"]
		    : [NSString stringWithFormat:@"https://apps.apple.com/%@/app/id%@", cc, idStr];
		NSString *fmtPrice = ws_nonempty_str(r[@"formattedPrice"]) ? (NSString *)r[@"formattedPrice"] : @"Free";
		NSString *currency = ws_nonempty_str(r[@"currency"]) ? (NSString *)r[@"currency"] : @"USD";
		NSNumber *priceNum = [r[@"price"] isKindOfClass:[NSNumber class]] ? (NSNumber *)r[@"price"] : @(0.0);
		NSString *offerType = ([priceNum doubleValue] > 0.0) ? @"buy" : @"get";
		NSString *contentRating = ws_nonempty_str(r[@"contentAdvisoryRating"])
		    ? (NSString *)r[@"contentAdvisoryRating"] : @"4+";
		NSString *versionStr = ws_nonempty_str(r[@"version"]) ? (NSString *)r[@"version"] : @"1.0";
		NSString *minOS = ws_nonempty_str(r[@"minimumOsVersion"])
		    ? (NSString *)r[@"minimumOsVersion"]
		    : (ws_nonempty_str(r[@"minimumOSVersion"]) ? (NSString *)r[@"minimumOSVersion"] : @"14.0");
		NSArray<NSString *> *deviceFamilies = @[ @"iphone", @"ipad" ];

		NSMutableArray<NSString *> *genreNames = [NSMutableArray array];
		if ([r[@"genres"] isKindOfClass:[NSArray class]]) {
			for (id g in (NSArray *)r[@"genres"]) {
				if (ws_nonempty_str(g)) [genreNames addObject:(NSString *)g];
			}
		} else if (ws_nonempty_str(r[@"primaryGenreName"])) {
			[genreNames addObject:(NSString *)r[@"primaryGenreName"]];
		}

		NSDictionary *artwork = @{
			@"width": @(512),
			@"height": @(512),
			@"url": artUrl,
		};
		NSDictionary *offer = @{
			@"actionText": @{ @"short": fmtPrice, @"medium": fmtPrice },
			@"price": priceNum,
			@"priceFormatted": fmtPrice,
			@"currencyCode": currency,
			@"type": offerType,
		};

		NSMutableDictionary *iosPlat = [NSMutableDictionary dictionaryWithDictionary:@{
			@"bundleId": bundleId,
			@"artwork": artwork,
			@"offers": @[ offer ],
			@"versionHistory": @[ @{ @"versionDisplay": versionStr } ],
			@"deviceFamilies": deviceFamilies,
			@"minimumOSVersion": minOS,
		}];
		if ([r[@"screenshotUrls"] isKindOfClass:[NSArray class]]) {
			iosPlat[@"screenshotUrls"] = r[@"screenshotUrls"];
		}
		if (ws_nonempty_str(r[@"fileSizeBytes"])) {
			iosPlat[@"fileSizeBytes"] = r[@"fileSizeBytes"];
		}

		NSMutableDictionary *attrs = [NSMutableDictionary dictionaryWithDictionary:@{
			@"name": nameObj,
			@"artistName": artistName,
			@"genreNames": genreNames,
			@"url": appUrl,
			@"contentRating": contentRating,
			@"artwork": artwork,
			@"offers": @[ offer ],
			@"deviceFamilies": deviceFamilies,
			@"minimumOSVersion": minOS,
			@"platformAttributes": @{ @"ios": iosPlat },
		}];
		if ([r[@"averageUserRating"] isKindOfClass:[NSNumber class]] &&
		    [r[@"userRatingCount"] isKindOfClass:[NSNumber class]]) {
			attrs[@"userRating"] = @{
				@"value": r[@"averageUserRating"],
				@"ratingCount": r[@"userRatingCount"],
			};
		}

		[apps addObject:@{
			@"id": idStr,
			@"type": @"apps",
			@"href": [NSString stringWithFormat:@"/v1/catalog/%@/apps/%@", cc, idStr],
			@"attributes": attrs,
		}];
	}

	if (countOut != NULL) *countOut = apps.count;
	return @{
		@"results": @{
			@"apps": @{
				@"href": [NSString stringWithFormat:@"/v1/catalog/%@/search?types=apps", cc],
				@"data": apps,
			},
		},
		@"meta": @{
			@"results": @{
				@"order": @[ @"apps" ],
			},
		},
	};
}

static id
ws_make_amp_url_result(id origTask, NSURL *origURL, NSDictionary *ampDict, NSString *logUUID)
{
	if (origURL == nil || ampDict == nil) return nil;
	NSData *ampData = [NSJSONSerialization dataWithJSONObject:ampDict options:0 error:nil];
	if (ampData == nil || ampData.length == 0) return nil;
	NSHTTPURLResponse *httpResp = [[NSHTTPURLResponse alloc]
	    initWithURL:origURL
	     statusCode:200
	    HTTPVersion:@"HTTP/1.1"
	   headerFields:@{ @"Content-Type": @"application/json; charset=utf-8" }];
	if (httpResp == nil) return nil;

	/* Verified iOS 26.6.2 (23G90) selector: -[AMSURLResult initWithTask:response:data:object:] (@48@0:8@16@24@32@40) */
	Class resCls = objc_getClass("AMSURLResult");
	SEL init4Sel = sel_registerName("initWithTask:response:data:object:");
	if (resCls == Nil || ![resCls instancesRespondToSelector:init4Sel]) return nil;
	id allocObj = ((ws_objc_alloc_fn_t)objc_msgSend)((id)resCls, sel_registerName("alloc"));
	if (allocObj == nil) return nil;
	id res = ((ws_url_result_init4_fn_t)objc_msgSend)(allocObj, init4Sel, origTask, httpResp, ampData, ampDict);
	if (res != nil && logUUID != nil) {
		SEL setLogSel = sel_registerName("setLogUUID:");
		if ([res respondsToSelector:setLogSel]) {
			((void (*)(id, SEL, id))objc_msgSend)(res, setLogSel, logUUID);
		}
	}
	return res;
}

static NSMutableURLRequest *
ws_try_prepare_appstore_search(id req, ws_search_kind_t *kindOut, NSString *__autoreleasing *ccOut,
    NSURL *__autoreleasing *origURLOut, NSURL *__autoreleasing *itunesURLOut)
{
	if (kindOut != NULL) *kindOut = WS_SEARCH_NONE;
	if (!g_is_appstore || ws_has_native_api_token() || req == nil || ![req isKindOfClass:[NSURLRequest class]]) {
		return nil;
	}
	NSURLRequest *urlReq = (NSURLRequest *)req;
	NSURL *origURL = urlReq.URL;
	NSString *host = origURL.host;
	NSString *path = origURL.path;
	if (origURL == nil || host.length == 0 || path.length == 0) return nil;
	if ([host caseInsensitiveCompare:@"amp-api.apps.apple.com"] != NSOrderedSame &&
	    [host caseInsensitiveCompare:@"amp-api-edge.apps.apple.com"] != NSOrderedSame) {
		return nil;
	}
	NSString *authHdr = [urlReq valueForHTTPHeaderField:@"Authorization"];
	bool hasSentinel = (authHdr != nil && [authHdr containsString:@WS_APPSTORE_PROXY_SENTINEL]);
	if (!hasSentinel && authHdr.length > 0) return nil;

	char ccBuf[8] = "";
	ws_search_kind_t kind = ws_parse_appstore_search_path(path.UTF8String, ccBuf, sizeof(ccBuf));
	if (kind == WS_SEARCH_NONE || ccBuf[0] == '\0') return nil;

	NSURLComponents *inComps = [NSURLComponents componentsWithURL:origURL resolvingAgainstBaseURL:NO];
	if (inComps == nil) return nil;
	NSString *term = nil;
	NSInteger limit = (kind == WS_SEARCH_HINTS) ? 10 : 25;
	for (NSURLQueryItem *qi in inComps.queryItems) {
		if ([qi.name isEqualToString:@"term"] && qi.value.length > 0) {
			term = qi.value;
		} else if ([qi.name isEqualToString:@"limit"] && qi.value.length > 0) {
			NSInteger parsedLim = [qi.value integerValue];
			if (parsedLim >= 1 && parsedLim <= 50) limit = parsedLim;
		}
	}
	if (term == nil || term.length == 0) return nil;

	NSString *ccStr = [NSString stringWithUTF8String:ccBuf];
	if (ccStr == nil) return nil;
	NSURLComponents *outComps = [[NSURLComponents alloc] init];
	outComps.scheme = @"https";
	outComps.host = @"itunes.apple.com";
	outComps.path = @"/search";
	outComps.queryItems = @[
		[NSURLQueryItem queryItemWithName:@"term" value:term],
		[NSURLQueryItem queryItemWithName:@"country" value:ccStr],
		[NSURLQueryItem queryItemWithName:@"media" value:@"software"],
		[NSURLQueryItem queryItemWithName:@"entity" value:@"software"],
		[NSURLQueryItem queryItemWithName:@"limit" value:[NSString stringWithFormat:@"%ld", (long)limit]],
	];
	NSURL *itunesURL = outComps.URL;
	if (itunesURL == nil) return nil;

	NSMutableURLRequest *mreq = [urlReq mutableCopy];
	if (mreq == nil) return nil;
	mreq.URL = itunesURL;
	mreq.HTTPMethod = @"GET";
	[mreq setValue:nil forHTTPHeaderField:@"Authorization"];
	[mreq setValue:nil forHTTPHeaderField:@"X-Apple-Store-Front"];
	[mreq setValue:nil forHTTPHeaderField:@"X-Apple-Client-Application"];
	[mreq setValue:nil forHTTPHeaderField:@"Host"];
	[mreq setValue:nil forHTTPHeaderField:@"Origin"];
	[mreq setValue:@"application/json" forHTTPHeaderField:@"Accept"];
	ws_apply_request_flags(mreq, itunesURL);

	if (kindOut != NULL) *kindOut = kind;
	if (ccOut != NULL) *ccOut = ccStr;
	if (origURLOut != NULL) *origURLOut = origURL;
	if (itunesURLOut != NULL) *itunesURLOut = itunesURL;
	return mreq;
}

static void (*orig_sess_create)(id, SEL, id, unsigned long long, id, id, id);
static void
hook_sess_create(id self, SEL cmd, id req, unsigned long long sp, id activity, id h1, id h2)
{
	__typeof__(orig_sess_create) orig = WS_LOAD_ORIG(orig_sess_create);
	if (orig == NULL) return;
	if (g_is_accountsd) {
		id effReq = ws_rewrite_accountsd_auth_request(req);
		orig(self, cmd, effReq, sp, activity, h1, h2);
		return;
	}
	if (g_is_appstore && h2 != nil) {
		ws_search_kind_t searchKind = WS_SEARCH_NONE;
		NSString *searchCC = nil;
		NSURL *origSearchURL = nil;
		NSURL *itunesURL = nil;
		NSMutableURLRequest *searchReq = ws_try_prepare_appstore_search(
		    req, &searchKind, &searchCC, &origSearchURL, &itunesURL);
		if (searchReq != nil && searchKind != WS_SEARCH_NONE && origSearchURL != nil && itunesURL != nil) {
			if (__atomic_fetch_add(&g_search_bridge_log_cnt, 1u, __ATOMIC_RELAXED) < 8u) {
				char lbuf[160];
				snprintf(lbuf, sizeof(lbuf),
				    "waffle_store26(AppStore): search_bridge rewrite kind=%s cc=%s\n",
				    searchKind == WS_SEARCH_HINTS ? "hints" : "apps",
				    searchCC != nil ? searchCC.UTF8String : "cn");
				ws_log(lbuf);
			}
			void (^origDone)(id, id) = [(void (^)(id, id))h2 copy];
			__block NSURLSessionTask *capturedTask = nil;
			id effH1 = h1;
			if (h1 != nil) {
				void (^origH1)(id, id) = [(void (^)(id, id))h1 copy];
				effH1 = ^(id task, id err) {
					if ([task isKindOfClass:[NSURLSessionTask class]]) {
						capturedTask = (NSURLSessionTask *)task;
					}
					origH1(task, err);
				};
			}
			void (^searchWrapped)(id, id) = ^(id result, id error) {
				if ([error isKindOfClass:[NSError class]]) {
					NSError *ne = (NSError *)error;
					if ([ne.domain isEqualToString:NSURLErrorDomain] && ne.code == NSURLErrorCancelled) {
						origDone(result, error);
						return;
					}
				}
				NSData *rawData = nil;
				id origTask = nil;
				NSString *logUUID = nil;
				if (result != nil) {
					if ([result respondsToSelector:sel_registerName("data")]) {
						id dObj = ((id (*)(id, SEL))objc_msgSend)(result, sel_registerName("data"));
						if ([dObj isKindOfClass:[NSData class]]) rawData = (NSData *)dObj;
					}
					if ([result respondsToSelector:sel_registerName("task")]) {
						origTask = ((id (*)(id, SEL))objc_msgSend)(result, sel_registerName("task"));
					}
					if ([result respondsToSelector:sel_registerName("logUUID")]) {
						id luObj = ((id (*)(id, SEL))objc_msgSend)(result, sel_registerName("logUUID"));
						if ([luObj isKindOfClass:[NSString class]]) logUUID = (NSString *)luObj;
					}
				}
				id effectiveTask = (origTask != nil) ? origTask : (id)capturedTask;
				if (rawData.length > 0 && error == nil) {
					NSUInteger cnt = 0u;
					NSDictionary *ampDict = ws_translate_itunes_search_to_amp(rawData, searchKind, searchCC, &cnt);
					id synthetic = ws_make_amp_url_result(effectiveTask, origSearchURL, ampDict, logUUID);
					if (synthetic != nil) {
						if (__atomic_fetch_add(&g_search_bridge_log_cnt, 1u, __ATOMIC_RELAXED) < 16u) {
							char lbuf[160];
							snprintf(lbuf, sizeof(lbuf),
							    "waffle_store26(AppStore): search_bridge ok kind=%s items=%lu\n",
							    searchKind == WS_SEARCH_HINTS ? "hints" : "apps", (unsigned long)cnt);
							ws_log(lbuf);
						}
						origDone(synthetic, nil);
						return;
					}
				}
				if (capturedTask != nil &&
				    (capturedTask.state == NSURLSessionTaskStateCanceling ||
				     (capturedTask.error != nil &&
				      [capturedTask.error.domain isEqualToString:NSURLErrorDomain] &&
				      capturedTask.error.code == NSURLErrorCancelled))) {
					origDone(result, error);
					return;
				}
				/* Fallback if AMSURLResponseDecoder rejected iTunes text/javascript Content-Type */
				dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{
					if (capturedTask != nil &&
					    (capturedTask.state == NSURLSessionTaskStateCanceling ||
					     (capturedTask.error != nil &&
					      [capturedTask.error.domain isEqualToString:NSURLErrorDomain] &&
					      capturedTask.error.code == NSURLErrorCancelled))) {
						origDone(result, error);
						return;
					}
					NSMutableURLRequest *fbReq = [NSMutableURLRequest requestWithURL:itunesURL];
					fbReq.HTTPMethod = @"GET";
					fbReq.timeoutInterval = 8.0;
					[fbReq setValue:@"application/json" forHTTPHeaderField:@"Accept"];
					long hst = 0;
					NSURLSessionDataTask *fbTask = nil;
					NSData *fbData = ws_sync_http_request_ms_task(ws_web_jwt_session(), fbReq,
					    8000LL, 2u * 1024u * 1024u, &hst, &fbTask);
					if (capturedTask != nil &&
					    (capturedTask.state == NSURLSessionTaskStateCanceling ||
					     (capturedTask.error != nil &&
					      [capturedTask.error.domain isEqualToString:NSURLErrorDomain] &&
					      capturedTask.error.code == NSURLErrorCancelled))) {
						origDone(result, error);
						return;
					}
					if (hst == 200 && fbData.length > 0) {
						NSUInteger cnt = 0u;
						NSDictionary *ampDict = ws_translate_itunes_search_to_amp(
						    fbData, searchKind, searchCC, &cnt);
						id taskForRes = (effectiveTask != nil) ? effectiveTask : (id)fbTask;
						id synthetic = ws_make_amp_url_result(taskForRes, origSearchURL, ampDict, logUUID);
						if (synthetic != nil) {
							if (__atomic_fetch_add(&g_search_bridge_log_cnt, 1u, __ATOMIC_RELAXED) < 16u) {
								char lbuf[160];
								snprintf(lbuf, sizeof(lbuf),
								    "waffle_store26(AppStore): search_bridge fb_ok kind=%s items=%lu\n",
								    searchKind == WS_SEARCH_HINTS ? "hints" : "apps", (unsigned long)cnt);
								ws_log(lbuf);
							}
							origDone(synthetic, nil);
							return;
						}
					}
					origDone(result, error);
				});
			};
			orig(self, cmd, searchReq, sp, activity, effH1, searchWrapped);
			return;
		}
	}
	id effReq = ws_prepare_catalog_request(req);
	NSURL *u = [effReq respondsToSelector:@selector(URL)]
	    ? ((NSURL *(*)(id, SEL))objc_msgSend)(effReq, @selector(URL)) : nil;
	NSString *us = u.absoluteString;
	bool want_api_tok = (us != nil && [us containsString:@"apiToken"]);
	bool want_diag = (g_is_store_diag_proc && h2 != nil &&
	    __atomic_load_n(&g_sess_diag_cnt, __ATOMIC_RELAXED) < 24u);
	if ((want_api_tok || want_diag) && h2 != nil) {
		if (want_api_tok) {
			__atomic_fetch_add(&g_api_tok_inflight, 1, __ATOMIC_ACQ_REL);
		}
		__block int dec_done = 0;
		char safePath[96];
		ws_format_safe_url_path(us != nil ? us.UTF8String : NULL, safePath, sizeof(safePath));
		NSString *safePathStr = [NSString stringWithUTF8String:safePath];
		bool grouping = g_is_podcasts && [u.path containsString:@"/groupings"];
		void (^origDone)(id, id) = [(void (^)(id, id))h2 copy];
		void (^wrapped)(id, id) = ^(id result, id error) {
			if (want_api_tok) {
				if (result != nil && [result respondsToSelector:sel_registerName("data")]) {
					NSData *d = ((NSData *(*)(id, SEL))objc_msgSend)(result, sel_registerName("data"));
					ws_capture_api_token(d);
				}
				if (__atomic_exchange_n(&dec_done, 1, __ATOMIC_ACQ_REL) == 0) {
					__atomic_fetch_sub(&g_api_tok_inflight, 1, __ATOMIC_ACQ_REL);
				}
			}
			if (want_diag && __atomic_fetch_add(&g_sess_diag_cnt, 1u, __ATOMIC_RELAXED) < 24u) {
				long httpSt = 0L;
				if (result != nil) {
					SEL stSel = sel_registerName("responseStatusCode");
					if ([result respondsToSelector:stSel]) {
						httpSt = (long)((NSInteger (*)(id, SEL))objc_msgSend)(result, stSel);
					} else if ([result respondsToSelector:@selector(response)]) {
						id resp = ((id (*)(id, SEL))objc_msgSend)(result, @selector(response));
						if ([resp isKindOfClass:[NSHTTPURLResponse class]]) {
							httpSt = (long)[(NSHTTPURLResponse *)resp statusCode];
						}
					}
				}
				const char *errDom = "none";
				long errCode = 0L;
				if ([error isKindOfClass:[NSError class]]) {
					NSError *ne = (NSError *)error;
					if (ne.domain.length > 0) errDom = wo_domain(ne.domain.UTF8String);
					errCode = (long)ne.code;
					if (httpSt == 0L) {
						id amsSt = ne.userInfo[@"AMSStatusCode"];
						if (amsSt != nil && [amsSt respondsToSelector:@selector(longValue)]) {
							httpSt = ((long (*)(id, SEL))objc_msgSend)(amsSt, @selector(longValue));
						}
					}
				}
				char lbuf[224];
				snprintf(lbuf, sizeof(lbuf),
				    "waffle_store26(%s): ams_req path=%s http=%ld err=%s:%ld\n",
				    g_prog, safePathStr != nil ? safePathStr.UTF8String : "none",
				    httpSt, errDom != NULL ? errDom : "none", errCode);
				ws_log(lbuf);
				if (grouping && httpSt == 400) ws_log("waffle_store26(Podcasts): groupings_400\n");
			}
			origDone(result, error);
		};
		orig(self, cmd, effReq, sp, activity, h1, wrapped);
		return;
	}
	orig(self, cmd, effReq, sp, activity, h1, h2);
}

static id (*orig_fetch_media_token)(id, SEL);
static id
hook_fetch_media_token(id self, SEL cmd)
{
	__typeof__(orig_fetch_media_token) orig = WS_LOAD_ORIG(orig_fetch_media_token);
	if (orig == NULL) return nil;
	if (!g_is_media_token_app) {
		return orig(self, cmd);
	}
	Class mutCls = objc_getClass("AMSMutablePromise");
	id allocObj = mutCls != Nil ? ((ws_objc_alloc_fn_t)objc_msgSend)((id)mutCls, sel_registerName("alloc")) : nil;
	id ours = allocObj != nil ? ((ws_objc_init_fn_t)objc_msgSend)(allocObj, sel_registerName("init")) : nil;
	id real = orig(self, cmd);
	if (ours == nil || real == nil || ![real respondsToSelector:sel_registerName("addFinishBlock:")]) {
		return real;
	}
	void (^finishBlock)(id, id) = ^(id result, id error) {
		if (((BOOL (*)(id, SEL))objc_msgSend)(ours, sel_registerName("isFinished"))) return;
		if (result != nil) {
			if (__atomic_fetch_add(&g_media_tok_diag_cnt, 1u, __ATOMIC_RELAXED) < 8u) {
				char lbuf[160];
				snprintf(lbuf, sizeof(lbuf), "waffle_store26(%s): fetchMediaToken native_ok=1\n", g_prog);
				ws_log(lbuf);
			}
			((void (*)(id, SEL, id))objc_msgSend)(ours, sel_registerName("finishWithResult:"), result);
			return;
		}
		dispatch_async(dispatch_get_global_queue(QOS_CLASS_DEFAULT, 0), ^{
			bool wait_native = (__atomic_load_n(&g_api_tok_inflight, __ATOMIC_ACQUIRE) > 0) ||
			                   ws_fp_can_probe_native() ||
			                   !ws_cb_is_open(&g_sapd_cb_mu, &g_sapd_cb);
			if (wait_native) {
				int64_t end_ms = ws_monotonic_ms() + 1500LL;
				pthread_mutex_lock(&g_token_mu);
				while (g_api_token[0] == '\0') {
					int64_t rem_ms = end_ms - ws_monotonic_ms();
					if (rem_ms <= 0LL) break;
#ifdef __APPLE__
					struct timespec rel;
					rel.tv_sec = (time_t)(rem_ms / 1000LL);
					rel.tv_nsec = (long)((rem_ms % 1000LL) * 1000000LL);
					if (pthread_cond_timedwait_relative_np(&g_token_cv, &g_token_mu, &rel) != 0) {
						break;
					}
#else
					struct timespec ts;
					clock_gettime(CLOCK_REALTIME, &ts);
					ts.tv_sec += (time_t)(rem_ms / 1000LL);
					ts.tv_nsec += (long)((rem_ms % 1000LL) * 1000000LL);
					if (ts.tv_nsec >= 1000000000L) {
						ts.tv_sec++;
						ts.tv_nsec -= 1000000000L;
					}
					if (pthread_cond_timedwait(&g_token_cv, &g_token_mu, &ts) != 0) {
						break;
					}
#endif
				}
				pthread_mutex_unlock(&g_token_mu);
			}

			if (!((BOOL (*)(id, SEL))objc_msgSend)(ours, sel_registerName("isFinished"))) {
				const char *errDom = "none";
				long errCode = 0L;
				if ([error isKindOfClass:[NSError class]]) {
					NSError *ne = (NSError *)error;
					if (ne.domain.length > 0) errDom = wo_domain(ne.domain.UTF8String);
					errCode = (long)ne.code;
				}
				const char *fbKind = "none";
				id made = ws_make_media_token();
				if (made != nil) {
					fbKind = "apiToken";
				} else if (g_is_music) {
					NSString *jwt = ws_fetch_public_web_jwt("music.apple.com");
					if (jwt != nil) {
						made = ws_make_media_token_from_string(jwt);
						if (made != nil) fbKind = "web_jwt";
					}
				} else if (g_is_podcasts) {
					NSString *jwt = ws_fetch_public_web_jwt("podcasts.apple.com");
					if (jwt != nil) {
						made = ws_make_media_token_from_string(jwt);
						if (made != nil) fbKind = "web_jwt";
					}
				} else if (g_is_books) {
					NSString *jwt = ws_fetch_public_web_jwt("books.apple.com");
					if (jwt != nil) {
						made = ws_make_media_token_from_string(jwt);
						if (made != nil) fbKind = "web_jwt";
					}
				} else if (g_is_appstore) {
					made = ws_make_media_token_from_string(@WS_APPSTORE_PROXY_SENTINEL);
					if (made != nil) fbKind = "appstore_proxy";
				}
				if (made != nil) {
					if (__atomic_fetch_add(&g_media_tok_diag_cnt, 1u, __ATOMIC_RELAXED) < 8u) {
						char lbuf[224];
						snprintf(lbuf, sizeof(lbuf),
						    "waffle_store26(%s): fetchMediaToken native_ok=0 fallback_ok=1 kind=%s err=%s:%ld\n",
						    g_prog, fbKind, errDom != NULL ? errDom : "none", errCode);
						ws_log(lbuf);
					}
					((void (*)(id, SEL, id))objc_msgSend)(ours, sel_registerName("finishWithResult:"), made);
				} else {
					if (__atomic_fetch_add(&g_media_tok_diag_cnt, 1u, __ATOMIC_RELAXED) < 8u) {
						char lbuf[224];
						snprintf(lbuf, sizeof(lbuf),
						    "waffle_store26(%s): fetchMediaToken native_ok=0 fallback_ok=0 kind=%s err=%s:%ld\n",
						    g_prog, fbKind, errDom != NULL ? errDom : "none", errCode);
						ws_log(lbuf);
					}
					if ([ours respondsToSelector:sel_registerName("finishWithError:")]) {
						NSError *ferr = [error isKindOfClass:[NSError class]]
						    ? (NSError *)error
						    : [NSError errorWithDomain:@"AMSErrorDomain"
						                          code:301
						                      userInfo:@{ NSLocalizedDescriptionKey: @"media token unavailable" }];
						((void (*)(id, SEL, id))objc_msgSend)(ours, sel_registerName("finishWithError:"), ferr);
					}
				}
			}
		});
	};
	((void (*)(id, SEL, id))objc_msgSend)(real, sel_registerName("addFinishBlock:"), finishBlock);
	return ours;
}

static int
ws_fix_icons_walk(id obj, int depth)
{
	if (obj == nil || depth >= 32) return 0;
	int changed = 0;
	if ([obj isKindOfClass:[NSDictionary class]]) {
		static NSString *const iconKeys[4] = {
			@"iconArtwork", @"customIconArtwork", @"circularIconArtwork", @"ovalIconArtwork"
		};
		static NSString *const artKeys[4] = {
			@"artwork", @"customArtwork", @"circularArtwork", @"ovalArtwork"
		};
		NSDictionary *dict = (NSDictionary *)obj;
		for (int i = 0; i < 4; i++) {
			id ia = dict[iconKeys[i]];
			id aw = dict[artKeys[i]];
			if ([ia isKindOfClass:[NSMutableDictionary class]] && [aw isKindOfClass:[NSDictionary class]]) {
				id iau = ((NSDictionary *)ia)[@"url"];
				id awu = ((NSDictionary *)aw)[@"url"];
				if ([iau isKindOfClass:[NSString class]] && [awu isKindOfClass:[NSString class]] &&
				    [(NSString *)iau containsString:@"Placeholder.mill"] &&
				    ![(NSString *)awu containsString:@"Placeholder.mill"]) {
					((NSMutableDictionary *)ia)[@"url"] = awu;
					changed++;
				}
			}
		}
		for (id val in dict.allValues) {
			changed += ws_fix_icons_walk(val, depth + 1);
		}
	} else if ([obj isKindOfClass:[NSArray class]]) {
		for (id item in (NSArray *)obj) {
			changed += ws_fix_icons_walk(item, depth + 1);
		}
	}
	return changed;
}

static id (*orig_result_data)(id, SEL);
static id
hook_result_data(id self, SEL cmd)
{
	__typeof__(orig_result_data) orig = WS_LOAD_ORIG(orig_result_data);
	if (orig == NULL) return nil;
	NSData *data = orig(self, cmd);
	if (!g_is_appstore || data == nil) return data;
	static char kIconCacheKey;
	id cached = objc_getAssociatedObject(self, &kIconCacheKey);
	if (cached != nil) {
		return cached == (id)kCFBooleanFalse ? data : cached;
	}
	id resp = [self respondsToSelector:@selector(response)]
	    ? ((id (*)(id, SEL))objc_msgSend)(self, @selector(response)) : nil;
	NSURL *u = [resp respondsToSelector:@selector(URL)]
	    ? ((NSURL *(*)(id, SEL))objc_msgSend)(resp, @selector(URL)) : nil;
	NSString *us = u.absoluteString;
	NSData *patched = nil;
	if (us != nil && ([us containsString:@"amp-api"] || [us containsString:@"apps.apple.com/api/apps/"]) &&
	    data.length >= 16u && data.length <= 4u * 1024u * 1024u &&
	    memmem(data.bytes, data.length, "Placeholder.mill", 16u) != NULL) {
		NSError *err = nil;
		id root = [NSJSONSerialization JSONObjectWithData:data options:NSJSONReadingMutableContainers error:&err];
		if (root != nil && ws_fix_icons_walk(root, 0) > 0) {
			patched = [NSJSONSerialization dataWithJSONObject:root options:0 error:&err];
		}
	}
	objc_setAssociatedObject(self, &kIconCacheKey,
	    patched != nil ? (id)patched : (id)kCFBooleanFalse, OBJC_ASSOCIATION_RETAIN);
	return patched != nil ? patched : data;
}

/* ============================================================================
 * PART 2: Non-SEP Keychain akpu/SecAccessControl -> cku Compatibility Interpose
 * ============================================================================ */

#define WS_DYLD_INTERPOSE(_replacement, _replacee) \
	__attribute__((used)) static struct { const void *replacement; const void *replacee; } \
	_ws_interpose_##_replacee __attribute__((section("__DATA,__interpose"))) = { \
		(const void *)(unsigned long)&_replacement, \
		(const void *)(unsigned long)&_replacee \
	};

static _Thread_local int t_in_sec_item = 0;

static CFDictionaryRef
ws_adjust_kc_dict(CFDictionaryRef dict)
{
	if (dict == NULL || CFGetTypeID(dict) != CFDictionaryGetTypeID()) {
		return NULL;
	}
	CFTypeRef ac = CFDictionaryGetValue(dict, kSecAttrAccessControl);
	CFTypeRef acc = CFDictionaryGetValue(dict, kSecAttrAccessible);
	if (ac != NULL) {
		CFMutableDictionaryRef copy = CFDictionaryCreateMutableCopy(NULL, 0, dict);
		if (copy != NULL) {
			CFDictionaryRemoveValue(copy, kSecAttrAccessControl);
			CFDictionarySetValue(copy, kSecAttrAccessible, kSecAttrAccessibleAfterFirstUnlockThisDeviceOnly);
		}
		return copy;
	}
	if (acc != NULL && CFGetTypeID(acc) == CFStringGetTypeID() &&
	    CFEqual(acc, kSecAttrAccessibleWhenPasscodeSetThisDeviceOnly)) {
		CFMutableDictionaryRef copy = CFDictionaryCreateMutableCopy(NULL, 0, dict);
		if (copy != NULL) {
			CFDictionarySetValue(copy, kSecAttrAccessible, kSecAttrAccessibleAfterFirstUnlockThisDeviceOnly);
		}
		return copy;
	}
	return NULL;
}

static OSStatus
ws_hook_SecItemAdd(CFDictionaryRef attrs, CFTypeRef *result)
{
	if (!g_needs_kc_compat || t_in_sec_item > 0) {
		return SecItemAdd(attrs, result);
	}
	t_in_sec_item++;
	CFDictionaryRef adj = ws_adjust_kc_dict(attrs);
	OSStatus st = adj != NULL ? SecItemAdd(adj, result) : SecItemAdd(attrs, result);
	if (adj != NULL) CFRelease(adj);
	t_in_sec_item--;
	return st;
}

static OSStatus
ws_hook_SecItemUpdate(CFDictionaryRef query, CFDictionaryRef attrs)
{
	if (!g_needs_kc_compat || t_in_sec_item > 0) {
		return SecItemUpdate(query, attrs);
	}
	t_in_sec_item++;
	CFDictionaryRef adj = ws_adjust_kc_dict(attrs);
	OSStatus st = adj != NULL ? SecItemUpdate(query, adj) : SecItemUpdate(query, attrs);
	if (adj != NULL) CFRelease(adj);
	t_in_sec_item--;
	return st;
}

static OSStatus
ws_hook_SecItemCopyMatching(CFDictionaryRef query, CFTypeRef *result)
{
	if (!g_needs_kc_compat || t_in_sec_item > 0) {
		return SecItemCopyMatching(query, result);
	}
	t_in_sec_item++;
	CFDictionaryRef adj = ws_adjust_kc_dict(query);
	OSStatus st;
	if (adj != NULL) {
		st = SecItemCopyMatching(adj, result);
		CFRelease(adj);
		if (st == errSecItemNotFound) {
			st = SecItemCopyMatching(query, result);
		}
	} else {
		st = SecItemCopyMatching(query, result);
	}
	t_in_sec_item--;
	return st;
}

WS_DYLD_INTERPOSE(ws_hook_SecItemAdd, SecItemAdd)
WS_DYLD_INTERPOSE(ws_hook_SecItemUpdate, SecItemUpdate)
WS_DYLD_INTERPOSE(ws_hook_SecItemCopyMatching, SecItemCopyMatching)

/* ---- C-Level FairPlay IPC Interposers (zero launchd lookup storms when fairplayd is absent) ---- */

static _Thread_local int t_in_fp_xpc = 0;

static ws_xpc_obj_t
ws_make_inert_xpc_conn(dispatch_queue_t queue)
{
	typedef ws_xpc_obj_t (*fn_create_t)(const char *, dispatch_queue_t);
	typedef ws_xpc_obj_t (*fn_ep_create_t)(ws_xpc_obj_t);
	typedef ws_xpc_obj_t (*fn_from_ep_t)(ws_xpc_obj_t);
	typedef void (*fn_set_q_t)(ws_xpc_obj_t, dispatch_queue_t);
	typedef void (*fn_set_eh_t)(ws_xpc_obj_t, void (^)(ws_xpc_obj_t));
	typedef void (*fn_resume_t)(ws_xpc_obj_t);
	typedef void (*fn_cancel_t)(ws_xpc_obj_t);
	typedef void (*fn_release_t)(ws_xpc_obj_t);

	static fn_create_t s_create = NULL;
	static fn_ep_create_t s_ep_create = NULL;
	static fn_from_ep_t s_from_ep = NULL;
	static fn_set_q_t s_set_q = NULL;
	static fn_set_eh_t s_set_eh = NULL;
	static fn_resume_t s_resume = NULL;
	static fn_cancel_t s_cancel = NULL;
	static fn_release_t s_release = NULL;
	static dispatch_once_t onceToken;
	dispatch_once(&onceToken, ^{
		s_create = (fn_create_t)dlsym(RTLD_DEFAULT, "xpc_connection_create");
		s_ep_create = (fn_ep_create_t)dlsym(RTLD_DEFAULT, "xpc_endpoint_create");
		s_from_ep = (fn_from_ep_t)dlsym(RTLD_DEFAULT, "xpc_connection_create_from_endpoint");
		s_set_q = (fn_set_q_t)dlsym(RTLD_DEFAULT, "xpc_connection_set_target_queue");
		s_set_eh = (fn_set_eh_t)dlsym(RTLD_DEFAULT, "xpc_connection_set_event_handler");
		s_resume = (fn_resume_t)dlsym(RTLD_DEFAULT, "xpc_connection_resume");
		s_cancel = (fn_cancel_t)dlsym(RTLD_DEFAULT, "xpc_connection_cancel");
		s_release = (fn_release_t)dlsym(RTLD_DEFAULT, "xpc_release");
	});
	if (s_create == NULL || s_ep_create == NULL || s_from_ep == NULL ||
	    s_set_eh == NULL || s_resume == NULL || s_cancel == NULL || s_release == NULL) {
		return NULL;
	}
	ws_xpc_obj_t listener = s_create(NULL, nil);
	if (listener == NULL) return NULL;
	s_set_eh(listener, ^(ws_xpc_obj_t __unused evt) {});
	ws_xpc_obj_t ep = s_ep_create(listener);
	ws_xpc_obj_t conn = (ep != NULL) ? s_from_ep(ep) : NULL;
	/* Cancel then resume before release so libxpc _xpc_connection_dispose sees suspend_count == 0. */
	s_cancel(listener);
	s_resume(listener);
	s_release(listener);
	if (ep != NULL) s_release(ep);
	if (conn != NULL && queue != nil && s_set_q != NULL) {
		s_set_q(conn, queue);
	}
	return conn;
}

static kern_return_t
ws_hook_bootstrap_look_up(mach_port_t bp, const char *service_name, mach_port_t *sp)
{
	if (t_in_fp_bs_probe == 0 && g_fp_ipc_guard &&
	    ws_is_blocked_fairplay_xpc(service_name) && !ws_fp_daemon_files_present()) {
		if (sp != NULL) *sp = MACH_PORT_NULL;
		return WS_BOOTSTRAP_UNKNOWN_SERVICE;
	}
	return ws_real_bootstrap_look_up(bp, service_name, sp);
}

static kern_return_t
ws_hook_bootstrap_look_up2(mach_port_t bp, const char *service_name, mach_port_t *sp,
    pid_t target_pid, uint64_t flags)
{
	if (t_in_fp_bs_probe == 0 && g_fp_ipc_guard &&
	    ws_is_blocked_fairplay_xpc(service_name) && !ws_fp_daemon_files_present()) {
		if (sp != NULL) *sp = MACH_PORT_NULL;
		return WS_BOOTSTRAP_UNKNOWN_SERVICE;
	}
	return ws_real_bootstrap_look_up2(bp, service_name, sp, target_pid, flags);
}

static ws_xpc_obj_t
ws_hook_xpc_create_mach_service(const char *name, dispatch_queue_t queue, uint64_t flags)
{
	if (g_fp_ipc_guard && t_in_fp_xpc == 0 &&
	    ws_is_blocked_fairplay_xpc(name) && !ws_fp_daemon_files_present()) {
		t_in_fp_xpc++;
		ws_xpc_obj_t inert = ws_make_inert_xpc_conn(queue);
		t_in_fp_xpc--;
		if (inert != NULL) return inert;
	}
	return ws_real_xpc_create_mach_service(name, queue, flags);
}

WS_DYLD_INTERPOSE(ws_hook_bootstrap_look_up, ws_real_bootstrap_look_up)
WS_DYLD_INTERPOSE(ws_hook_bootstrap_look_up2, ws_real_bootstrap_look_up2)
WS_DYLD_INTERPOSE(ws_hook_xpc_create_mach_service, ws_real_xpc_create_mach_service)

/* ============================================================================
 * PART 3: Stage A AuthKit / AppleAccount / AMSAnisette Hooks
 * ============================================================================ */

static id
ws_build_ak_anisette_data(NSDictionary *hdrs)
{
	if (hdrs == nil) return nil;
	Class cls = objc_getClass("AKAnisetteData");
	if (cls == Nil) return nil;
	id allocObj = ((ws_objc_alloc_fn_t)objc_msgSend)((id)cls, sel_registerName("alloc"));
	id data = allocObj != nil ? ((ws_objc_init_fn_t)objc_msgSend)(allocObj, sel_registerName("init")) : nil;
	if (data == nil) return nil;

	NSString *mid = hdrs[@"X-Apple-I-MD-M"];
	NSString *otp = hdrs[@"X-Apple-I-MD"];
	NSString *rinfoStr = hdrs[@"X-Apple-I-MD-RINFO"];
	uint64_t rinfo = ws_anisette_parse_rinfo(rinfoStr != nil ? rinfoStr.UTF8String : NULL);

	((void (*)(id, SEL, id))objc_msgSend)(data, sel_registerName("setMachineID:"), mid);
	((void (*)(id, SEL, id))objc_msgSend)(data, sel_registerName("setOneTimePassword:"), otp);
	((void (*)(id, SEL, uint64_t))objc_msgSend)(data, sel_registerName("setRoutingInfo:"), rinfo);
	return data;
}

static id
ws_build_ak_attestation_data(NSDictionary *hdrs)
{
	if (hdrs == nil) return nil;
	Class cls = objc_getClass("AKAttestationData");
	if (cls == Nil) return nil;
	NSMutableDictionary *attDict = [NSMutableDictionary dictionaryWithCapacity:4];
	static NSString *const kAttKeys[] = {
		@"X-Apple-I-MD", @"X-Apple-I-MD-M", @"X-Apple-I-MD-RINFO", @"X-Apple-I-MD-LU"
	};
	for (size_t i = 0u; i < sizeof(kAttKeys) / sizeof(kAttKeys[0]); i++) {
		id v = hdrs[kAttKeys[i]];
		if (ws_nonempty_str(v)) attDict[kAttKeys[i]] = v;
	}
	if (attDict[@"X-Apple-I-MD"] == nil || attDict[@"X-Apple-I-MD-M"] == nil) return nil;
	id allocObj = ((ws_objc_alloc_fn_t)objc_msgSend)((id)cls, sel_registerName("alloc"));
	return allocObj != nil
	    ? ((ws_objc_init1_fn_t)objc_msgSend)(allocObj, sel_registerName("initWithDictionary:"), attDict)
	    : nil;
}

static id
ws_build_ak_baa_attestation_data(NSDictionary *hdrs)
{
	id akd = ws_build_ak_anisette_data(hdrs);
	if (akd == nil) return nil;
	Class cls = objc_getClass("AKBAAAttestationData");
	if (cls == Nil) return nil;
	id allocObj = ((ws_objc_alloc_fn_t)objc_msgSend)((id)cls, sel_registerName("alloc"));
	id baa = allocObj != nil ? ((ws_objc_init_fn_t)objc_msgSend)(allocObj, sel_registerName("init")) : nil;
	if (baa == nil) return nil;

	SEL updSel = sel_registerName("updateFromAnisetteData:");
	if ([baa respondsToSelector:updSel]) {
		((void (*)(id, SEL, id))objc_msgSend)(baa, updSel, akd);
	} else {
		NSString *mid = hdrs[@"X-Apple-I-MD-M"];
		NSString *otp = hdrs[@"X-Apple-I-MD"];
		NSString *rinfoStr = hdrs[@"X-Apple-I-MD-RINFO"];
		uint64_t rinfo = ws_anisette_parse_rinfo(rinfoStr != nil ? rinfoStr.UTF8String : NULL);
		((void (*)(id, SEL, id))objc_msgSend)(baa, sel_registerName("setMachineID:"), mid);
		((void (*)(id, SEL, id))objc_msgSend)(baa, sel_registerName("setOneTimePassword:"), otp);
		((void (*)(id, SEL, uint64_t))objc_msgSend)(baa, sel_registerName("setRoutingInfo:"), rinfo);
	}
	SEL exclSel = sel_registerName("setClientOrHostExcludesBAA:");
	if ([baa respondsToSelector:exclSel]) {
		((void (*)(id, SEL, BOOL))objc_msgSend)(baa, exclSel, YES);
	}
	return baa;
}

/* Cached GSA provisioning identity for request alignment */
static pthread_mutex_t g_gsa_id_mu = PTHREAD_MUTEX_INITIALIZER;
static int64_t g_gsa_id_cache_ts_ms = 0LL;
static NSString *g_gsa_cached_ci = nil;
static NSString *g_gsa_cached_did = nil;
static NSString *g_gsa_cached_lu = nil;
static NSString *g_gsa_cached_srl = nil;
static int64_t g_ani_reprov_last_ms = 0LL;
static _Thread_local int t_in_serial_hook = 0;

static bool
ws_trigger_anisette_reprovision(const char *reason)
{
	const char *why = (reason != NULL && reason[0] != '\0') ? reason : "unknown";
	int64_t now_ms = ws_monotonic_ms();
	int64_t last_ms = __atomic_load_n(&g_ani_reprov_last_ms, __ATOMIC_ACQUIRE);
	if (last_ms > 0LL && now_ms >= last_ms && (now_ms - last_ms) < 15000LL) {
		char buf[160];
		snprintf(buf, sizeof(buf), "waffle_store26(%s): reprovision rate-limited (reason=%s)\n", g_prog, why);
		ws_log(buf);
		return ws_fetch_anisette_headers() != nil;
	}
	if (!__atomic_compare_exchange_n(&g_ani_reprov_last_ms, &last_ms, now_ms,
	        false, __ATOMIC_ACQ_REL, __ATOMIC_RELAXED)) {
		return ws_fetch_anisette_headers() != nil;
	}
	{
		char buf[160];
		snprintf(buf, sizeof(buf), "waffle_store26(%s): reprovision requested (reason=%s)\n", g_prog, why);
		ws_log(buf);
	}
	/* Reset stale GET circuit breaker so explicit AuthKit erase/reset recovery is never suppressed. */
	ws_cb_ok(&g_ani_cb_mu, &g_ani_cb);
	long st = 0;
	NSData *resp = ws_anisette_loopback_req(@"GET", @"/reprovision", nil, nil, &st);
	bool ok = (st == 200 && resp != nil && resp.length > 0);
	{
		char buf[160];
		snprintf(buf, sizeof(buf), "waffle_store26(%s): reprovision done (reason=%s http=%ld ok=%d)\n",
		    g_prog, why, st, ok ? 1 : 0);
		ws_log(buf);
	}
	__atomic_store_n(&g_gsa_id_cache_ts_ms, 0LL, __ATOMIC_RELEASE);
	return ok || (ws_fetch_anisette_headers() != nil);
}

static bool
ws_get_cached_gsa_identity(NSString *__autoreleasing *ciOut, NSString *__autoreleasing *didOut,
    NSString *__autoreleasing *luOut, NSString *__autoreleasing *srlOut)
{
	int64_t now_ms = ws_monotonic_ms();
	int64_t cached_ts = __atomic_load_n(&g_gsa_id_cache_ts_ms, __ATOMIC_ACQUIRE);
	if (cached_ts > 0LL && (now_ms - cached_ts) >= 0LL && (now_ms - cached_ts) < 60000LL) {
		pthread_mutex_lock(&g_gsa_id_mu);
		NSString *ci = g_gsa_cached_ci;
		NSString *did = g_gsa_cached_did;
		NSString *lu = g_gsa_cached_lu;
		NSString *srl = g_gsa_cached_srl;
		pthread_mutex_unlock(&g_gsa_id_mu);
		if (ci.length > 0 && did.length > 0) {
			if (ciOut != NULL) *ciOut = ci;
			if (didOut != NULL) *didOut = did;
			if (luOut != NULL) *luOut = lu;
			if (srlOut != NULL) *srlOut = srl;
			return true;
		}
	}
	NSDictionary *hdrs = ws_fetch_anisette_headers_ex(true);
	id ciObj = hdrs[@"X-Waffle-GSA-Client-Info"];
	id didObj = hdrs[@"X-Waffle-GSA-Device-Id"];
	id luObj = hdrs[@"X-Apple-I-MD-LU"];
	id srlObj = hdrs[@"X-Apple-I-SRL-NO"];
	if (!ws_nonempty_str(ciObj) || !ws_nonempty_str(didObj)) return false;

	NSString *ciStr = [(NSString *)ciObj copy];
	NSString *didStr = [(NSString *)didObj copy];
	NSString *luStr = ws_nonempty_str(luObj) ? [(NSString *)luObj copy] : nil;
	NSString *srlStr = ws_nonempty_str(srlObj) ? [(NSString *)srlObj copy] : nil;
	pthread_mutex_lock(&g_gsa_id_mu);
	g_gsa_cached_ci = ciStr;
	g_gsa_cached_did = didStr;
	g_gsa_cached_lu = luStr;
	g_gsa_cached_srl = srlStr;
	pthread_mutex_unlock(&g_gsa_id_mu);
	__atomic_store_n(&g_gsa_id_cache_ts_ms, now_ms, __ATOMIC_RELEASE);
	if (ciOut != NULL) *ciOut = ciStr;
	if (didOut != NULL) *didOut = didStr;
	if (luOut != NULL) *luOut = luStr;
	if (srlOut != NULL) *srlOut = srlStr;
	return true;
}

static NSString *
ws_get_cached_serial(void)
{
	if (t_in_serial_hook > 0 || t_in_anisette_fetch > 0 || ws_anisette_configured_url() == nil) {
		return nil;
	}
	t_in_serial_hook++;
	NSString *srl = nil;
	(void)ws_get_cached_gsa_identity(NULL, NULL, NULL, &srl);
	t_in_serial_hook--;
	return (srl != nil && srl.length > 0) ? srl : nil;
}

static void
ws_dict_set_key_ci(NSMutableDictionary *dict, NSString *key, id val)
{
	if (dict == nil || key == nil) return;
	NSMutableArray<NSString *> *dups = nil;
	for (id ek in dict) {
		if ([ek isKindOfClass:[NSString class]] &&
		    [(NSString *)ek caseInsensitiveCompare:key] == NSOrderedSame &&
		    ![(NSString *)ek isEqualToString:key]) {
			if (dups == nil) dups = [NSMutableArray arrayWithCapacity:2];
			[dups addObject:(NSString *)ek];
		}
	}
	for (NSString *dk in dups) {
		[dict removeObjectForKey:dk];
	}
	if (val != nil) dict[key] = val;
}

static void
ws_dict_remove_key_ci(NSMutableDictionary *dict, NSString *key)
{
	if (dict == nil || key == nil) return;
	NSMutableArray<NSString *> *hits = nil;
	for (id ek in dict) {
		if ([ek isKindOfClass:[NSString class]] &&
		    [(NSString *)ek caseInsensitiveCompare:key] == NSOrderedSame) {
			if (hits == nil) hits = [NSMutableArray arrayWithCapacity:2];
			[hits addObject:(NSString *)ek];
		}
	}
	for (NSString *hk in hits) {
		[dict removeObjectForKey:hk];
	}
}

static id
ws_dict_get_key_ci(NSDictionary *dict, NSString *key)
{
	if (dict == nil || key == nil) return nil;
	id direct = dict[key];
	if (direct != nil) return direct;
	for (id ek in dict) {
		if ([ek isKindOfClass:[NSString class]] &&
		    [(NSString *)ek caseInsensitiveCompare:key] == NSOrderedSame) {
			return dict[ek];
		}
	}
	return nil;
}

static void
ws_apply_gsa_identity_to_mreq(NSMutableURLRequest *mreq, NSDictionary *hdrs)
{
	if (mreq == nil) return;
	NSString *reqUrlStr = mreq.URL.absoluteString;
	if (reqUrlStr == nil || !ws_url_wants_aligned_identity(reqUrlStr.UTF8String)) return;

	bool isIcloud = ws_url_is_icloud_host(reqUrlStr.UTF8String);
	NSString *gsaCi = nil;
	NSString *gsaDevId = nil;
	NSString *gsaLu = nil;
	NSString *gsaSrl = nil;
	if (hdrs != nil) {
		if (ws_nonempty_str(hdrs[@"X-Waffle-GSA-Client-Info"])) gsaCi = hdrs[@"X-Waffle-GSA-Client-Info"];
		if (ws_nonempty_str(hdrs[@"X-Waffle-GSA-Device-Id"])) gsaDevId = hdrs[@"X-Waffle-GSA-Device-Id"];
		if (ws_nonempty_str(hdrs[@"X-Apple-I-MD-LU"])) gsaLu = hdrs[@"X-Apple-I-MD-LU"];
		if (ws_nonempty_str(hdrs[@"X-Apple-I-SRL-NO"])) gsaSrl = hdrs[@"X-Apple-I-SRL-NO"];
	}
	if (gsaCi == nil || gsaDevId == nil || gsaSrl == nil) {
		(void)ws_get_cached_gsa_identity(
		    gsaCi == nil ? &gsaCi : NULL,
		    gsaDevId == nil ? &gsaDevId : NULL,
		    gsaLu == nil ? &gsaLu : NULL,
		    gsaSrl == nil ? &gsaSrl : NULL);
	}
	if (gsaCi.length > 0 && gsaDevId.length > 0) {
		[mreq setValue:gsaCi forHTTPHeaderField:@"X-MMe-Client-Info"];
		[mreq setValue:gsaDevId forHTTPHeaderField:@"X-Mme-Device-Id"];
		[mreq setValue:gsaDevId forHTTPHeaderField:@"X-Apple-I-Provisioning-Device-Id"];
		if (isIcloud) {
			[mreq setValue:gsaDevId forHTTPHeaderField:@"Device-UDID"];
			[mreq setValue:gsaDevId forHTTPHeaderField:@"X-Apple-Device-Id"];
			if ([mreq valueForHTTPHeaderField:@"X-Client-UDID"] != nil) {
				[mreq setValue:gsaDevId forHTTPHeaderField:@"X-Client-UDID"];
			}
		}
		if (gsaLu.length > 0) {
			[mreq setValue:gsaLu forHTTPHeaderField:@"X-Apple-I-MD-LU"];
		}
		if (gsaSrl.length > 0) {
			[mreq setValue:gsaSrl forHTTPHeaderField:@"X-Apple-I-SRL-NO"];
		}
	}
}

/* ---- BAA Exclusion & AKBAAAttestationData hooks ---- */

static _Thread_local int t_in_baa_hook = 0;

static bool
ws_baa_has_mid_otp(id obj)
{
	if (obj == nil) return false;
	SEL midSel = sel_registerName("machineID");
	SEL otpSel = sel_registerName("oneTimePassword");
	if (![obj respondsToSelector:midSel] || ![obj respondsToSelector:otpSel]) return false;
	id mid = ((id (*)(id, SEL))objc_msgSend)(obj, midSel);
	id otp = ((id (*)(id, SEL))objc_msgSend)(obj, otpSel);
	return ws_nonempty_str(mid) && ws_nonempty_str(otp);
}

static void
ws_baa_fill_from_hdrs(id baa, NSDictionary *hdrs)
{
	if (baa == nil || hdrs == nil) return;
	id midObj = hdrs[@"X-Apple-I-MD-M"];
	id otpObj = hdrs[@"X-Apple-I-MD"];
	if (!ws_nonempty_str(midObj) || !ws_nonempty_str(otpObj)) return;
	NSString *rinfoStr = [hdrs[@"X-Apple-I-MD-RINFO"] isKindOfClass:[NSString class]]
	    ? (NSString *)hdrs[@"X-Apple-I-MD-RINFO"] : nil;
	uint64_t rinfo = ws_anisette_parse_rinfo(rinfoStr != nil ? rinfoStr.UTF8String : NULL);

	SEL setMid = sel_registerName("setMachineID:");
	SEL setOtp = sel_registerName("setOneTimePassword:");
	SEL setRi = sel_registerName("setRoutingInfo:");
	SEL setExcl = sel_registerName("setClientOrHostExcludesBAA:");
	if ([baa respondsToSelector:setMid]) ((void (*)(id, SEL, id))objc_msgSend)(baa, setMid, midObj);
	if ([baa respondsToSelector:setOtp]) ((void (*)(id, SEL, id))objc_msgSend)(baa, setOtp, otpObj);
	if ([baa respondsToSelector:setRi]) ((void (*)(id, SEL, uint64_t))objc_msgSend)(baa, setRi, rinfo);
	if ([baa respondsToSelector:setExcl]) ((void (*)(id, SEL, BOOL))objc_msgSend)(baa, setExcl, YES);
}

static BOOL (*orig_ak_device_strong_id)(id, SEL);
static BOOL
hook_ak_device_strong_id(id self, SEL cmd)
{
	if (ws_proc_wants_baa_hooks() && ws_anisette_configured_url() != nil) {
		return NO;
	}
	__typeof__(orig_ak_device_strong_id) orig = WS_LOAD_ORIG(orig_ak_device_strong_id);
	return orig ? orig(self, cmd) : NO;
}

static void (*orig_ak_should_exclude_baa)(id, SEL, id, id, void (^)(BOOL, NSError *));
static void
hook_ak_should_exclude_baa(id self, SEL cmd, id procName, id hostName, void (^completion)(BOOL, NSError *))
{
	if (ws_proc_wants_baa_hooks() && ws_anisette_configured_url() != nil) {
		if (completion != nil) {
			void (^cb)(BOOL, NSError *) = [completion copy];
			dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{
				cb(YES, nil);
			});
		}
		return;
	}
	__typeof__(orig_ak_should_exclude_baa) orig = WS_LOAD_ORIG(orig_ak_should_exclude_baa);
	if (orig) {
		orig(self, cmd, procName, hostName, completion);
	}
}

static BOOL (*orig_nat_vm_baa_exempt)(id, SEL);
static BOOL
hook_nat_vm_baa_exempt(id self, SEL cmd)
{
	if (ws_proc_wants_baa_hooks() && ws_anisette_configured_url() != nil) {
		return YES;
	}
	__typeof__(orig_nat_vm_baa_exempt) orig = WS_LOAD_ORIG(orig_nat_vm_baa_exempt);
	return orig ? orig(self, cmd) : NO;
}

static void (*orig_baa_update_from_anisette)(id, SEL, id);
static void
hook_baa_update_from_anisette(id self, SEL cmd, id anisetteData)
{
	__typeof__(orig_baa_update_from_anisette) orig = WS_LOAD_ORIG(orig_baa_update_from_anisette);
	if (t_in_baa_hook > 0 || !ws_proc_wants_baa_hooks() || ws_anisette_configured_url() == nil) {
		if (orig) orig(self, cmd, anisetteData);
		return;
	}
	t_in_baa_hook++;
	NSDictionary *hdrs = nil;
	id useData = anisetteData;
	if (!ws_baa_has_mid_otp(useData)) {
		hdrs = ws_fetch_anisette_headers();
		id made = ws_build_ak_anisette_data(hdrs);
		if (made != nil) useData = made;
	}
	if (orig) orig(self, cmd, useData);
	if (!ws_baa_has_mid_otp(self)) {
		if (hdrs == nil) hdrs = ws_fetch_anisette_headers();
		ws_baa_fill_from_hdrs(self, hdrs);
	}
	t_in_baa_hook--;
}

static void (*orig_baa_encode_with_coder)(id, SEL, id);
static void
hook_baa_encode_with_coder(id self, SEL cmd, id coder)
{
	if (t_in_baa_hook == 0 && ws_proc_wants_baa_hooks() && ws_anisette_configured_url() != nil) {
		t_in_baa_hook++;
		if (!ws_baa_has_mid_otp(self)) {
			ws_baa_fill_from_hdrs(self, ws_fetch_anisette_headers());
		}
		t_in_baa_hook--;
	}
	__typeof__(orig_baa_encode_with_coder) orig = WS_LOAD_ORIG(orig_baa_encode_with_coder);
	if (orig) orig(self, cmd, coder);
}

static NSDictionary *(*orig_baa_all_headers)(id, SEL);
static NSDictionary *
hook_baa_all_headers(id self, SEL cmd)
{
	__typeof__(orig_baa_all_headers) orig = WS_LOAD_ORIG(orig_baa_all_headers);
	if (t_in_baa_hook > 0 || !ws_proc_wants_baa_hooks() || ws_anisette_configured_url() == nil) {
		return orig ? orig(self, cmd) : nil;
	}
	t_in_baa_hook++;
	NSDictionary *hdrs = nil;
	if (!ws_baa_has_mid_otp(self)) {
		hdrs = ws_fetch_anisette_headers();
		ws_baa_fill_from_hdrs(self, hdrs);
	}
	NSDictionary *origDict = orig ? orig(self, cmd) : nil;
	bool origIsDict = [origDict isKindOfClass:[NSDictionary class]];
	bool origHasMd = origIsDict && ws_nonempty_str(origDict[@"X-Apple-I-MD"]);
	bool origHasMdm = origIsDict && ws_nonempty_str(origDict[@"X-Apple-I-MD-M"]);
	bool origHasRinfo = origIsDict &&
	    (ws_nonempty_str(origDict[@"X-Apple-I-MD-RINFO"]) ||
	     [origDict[@"X-Apple-I-MD-RINFO"] isKindOfClass:[NSNumber class]]);

	NSDictionary *result = origDict;
	if (!origIsDict || !origHasMd || !origHasMdm || !origHasRinfo) {
		if (hdrs == nil) hdrs = ws_fetch_anisette_headers();
		if (hdrs != nil) {
			NSMutableDictionary *merged = origIsDict
			    ? [NSMutableDictionary dictionaryWithDictionary:origDict]
			    : [NSMutableDictionary dictionaryWithCapacity:hdrs.count];
			for (NSString *k in hdrs) {
				if (![k isKindOfClass:[NSString class]] || ws_hdr_is_waffle_internal(k.UTF8String)) {
					continue;
				}
				id v = hdrs[k];
				if (ws_nonempty_str(v)) merged[k] = v;
			}
			result = [merged copy];
		}
	}
	t_in_baa_hook--;
	return result;
}

/* ---- AKNativeAnisetteService hooks (akd) ---- */

static void (*orig_nat_fetch)(id, SEL, BOOL, void (^)(id, NSError *));
static void
hook_nat_fetch(id self, SEL cmd, BOOL prov, void (^completion)(id, NSError *))
{
	__typeof__(orig_nat_fetch) orig = WS_LOAD_ORIG(orig_nat_fetch);
	if (completion != nil && ws_anisette_configured_url() != nil) {
		void (^cb)(id, NSError *) = [completion copy];
		dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{
			id akd = ws_build_ak_anisette_data(ws_fetch_anisette_headers());
			if (akd != nil) {
				cb(akd, nil);
				return;
			}
			if (orig) orig(self, cmd, prov, cb);
			else cb(nil, nil);
		});
		return;
	}
	if (orig) orig(self, cmd, prov, completion);
}

static void (*orig_nat_prov)(id, SEL, void (^)(BOOL, NSError *));
static void
hook_nat_prov(id self, SEL cmd, void (^completion)(BOOL, NSError *))
{
	__typeof__(orig_nat_prov) orig = WS_LOAD_ORIG(orig_nat_prov);
	if (completion != nil && ws_anisette_configured_url() != nil) {
		void (^cb)(BOOL, NSError *) = [completion copy];
		dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{
			if (ws_fetch_anisette_headers() != nil) {
				cb(YES, nil);
				return;
			}
			if (orig) orig(self, cmd, cb);
			else cb(NO, nil);
		});
		return;
	}
	if (orig) orig(self, cmd, completion);
}

static void (*orig_nat_sync)(id, SEL, id, void (^)(BOOL, NSError *));
static void
hook_nat_sync(id self, SEL cmd, id simData, void (^completion)(BOOL, NSError *))
{
	__typeof__(orig_nat_sync) orig = WS_LOAD_ORIG(orig_nat_sync);
	if (completion != nil && ws_anisette_configured_url() != nil) {
		void (^cb)(BOOL, NSError *) = [completion copy];
		dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{
			if (ws_fetch_anisette_headers() != nil) {
				cb(YES, nil);
				return;
			}
			if (orig) orig(self, cmd, simData, cb);
			else cb(NO, nil);
		});
		return;
	}
	if (orig) orig(self, cmd, simData, completion);
}

static void (*orig_nat_erase)(id, SEL, void (^)(BOOL, NSError *));
static void
hook_nat_erase(id self, SEL cmd, void (^completion)(BOOL, NSError *))
{
	__typeof__(orig_nat_erase) orig = WS_LOAD_ORIG(orig_nat_erase);
	if (completion != nil && ws_anisette_configured_url() != nil) {
		void (^cb)(BOOL, NSError *) = [completion copy];
		dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{
			if (ws_trigger_anisette_reprovision("nat_erase")) {
				cb(YES, nil);
				return;
			}
			if (orig) orig(self, cmd, cb);
			else cb(NO, nil);
		});
		return;
	}
	if (orig) orig(self, cmd, completion);
}

static void (*orig_nat_legacy)(id, SEL, id, void (^)(id, NSError *));
static void
hook_nat_legacy(id self, SEL cmd, id dsid, void (^completion)(id, NSError *))
{
	__typeof__(orig_nat_legacy) orig = WS_LOAD_ORIG(orig_nat_legacy);
	if (completion != nil && ws_anisette_configured_url() != nil) {
		void (^cb)(id, NSError *) = [completion copy];
		dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{
			id akd = ws_build_ak_anisette_data(ws_fetch_anisette_headers());
			if (akd != nil) {
				cb(akd, nil);
				return;
			}
			if (orig) orig(self, cmd, dsid, cb);
			else cb(nil, nil);
		});
		return;
	}
	if (orig) orig(self, cmd, dsid, completion);
}

static void (*orig_nat_att_req)(id, SEL, id, void (^)(id, NSError *));
static void
hook_nat_att_req(id self, SEL cmd, id reqData, void (^completion)(id, NSError *))
{
	__typeof__(orig_nat_att_req) orig = WS_LOAD_ORIG(orig_nat_att_req);
	if (completion != nil && ws_anisette_configured_url() != nil) {
		void (^cb)(id, NSError *) = [completion copy];
		dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{
			id baa = ws_build_ak_baa_attestation_data(ws_fetch_anisette_headers());
			if (baa != nil) {
				cb(baa, nil);
				return;
			}
			if (orig) orig(self, cmd, reqData, cb);
			else cb(nil, nil);
		});
		return;
	}
	if (orig) orig(self, cmd, reqData, completion);
}

/* ---- AKAnisetteProvisioningService XPC Daemon hooks (14 methods, 23G90 ABI) ---- */

static void (*orig_svc_fetch)(id, SEL, id, BOOL, void (^)(id, NSError *));
static void
hook_svc_fetch(id self, SEL cmd, id ctx, BOOL prov, void (^completion)(id, NSError *))
{
	__typeof__(orig_svc_fetch) orig = WS_LOAD_ORIG(orig_svc_fetch);
	if (completion != nil && ws_anisette_configured_url() != nil) {
		void (^cb)(id, NSError *) = [completion copy];
		dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{
			id akd = ws_build_ak_anisette_data(ws_fetch_anisette_headers());
			if (akd != nil) {
				cb(akd, nil);
				return;
			}
			if (orig) orig(self, cmd, ctx, prov, cb);
			else cb(nil, nil);
		});
		return;
	}
	if (orig) orig(self, cmd, ctx, prov, completion);
}

static void (*orig_svc_prov)(id, SEL, id, void (^)(BOOL, NSError *));
static void
hook_svc_prov(id self, SEL cmd, id ctx, void (^completion)(BOOL, NSError *))
{
	__typeof__(orig_svc_prov) orig = WS_LOAD_ORIG(orig_svc_prov);
	if (completion != nil && ws_anisette_configured_url() != nil) {
		void (^cb)(BOOL, NSError *) = [completion copy];
		dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{
			if (ws_fetch_anisette_headers() != nil) {
				cb(YES, nil);
				return;
			}
			if (orig) orig(self, cmd, ctx, cb);
			else cb(NO, nil);
		});
		return;
	}
	if (orig) orig(self, cmd, ctx, completion);
}

static void (*orig_svc_sync)(id, SEL, id, id, void (^)(BOOL, NSError *));
static void
hook_svc_sync(id self, SEL cmd, id ctx, id simData, void (^completion)(BOOL, NSError *))
{
	__typeof__(orig_svc_sync) orig = WS_LOAD_ORIG(orig_svc_sync);
	if (completion != nil && ws_anisette_configured_url() != nil) {
		void (^cb)(BOOL, NSError *) = [completion copy];
		dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{
			if (ws_fetch_anisette_headers() != nil) {
				cb(YES, nil);
				return;
			}
			if (orig) orig(self, cmd, ctx, simData, cb);
			else cb(NO, nil);
		});
		return;
	}
	if (orig) orig(self, cmd, ctx, simData, completion);
}

static void (*orig_svc_fetch_dev)(id, SEL, BOOL, id, void (^)(id, NSError *));
static void
hook_svc_fetch_dev(id self, SEL cmd, BOOL prov, id device, void (^completion)(id, NSError *))
{
	__typeof__(orig_svc_fetch_dev) orig = WS_LOAD_ORIG(orig_svc_fetch_dev);
	if (completion != nil && ws_anisette_configured_url() != nil) {
		void (^cb)(id, NSError *) = [completion copy];
		dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{
			id akd = ws_build_ak_anisette_data(ws_fetch_anisette_headers());
			if (akd != nil) {
				cb(akd, nil);
				return;
			}
			if (orig) orig(self, cmd, prov, device, cb);
			else cb(nil, nil);
		});
		return;
	}
	if (orig) orig(self, cmd, prov, device, completion);
}

static void (*orig_svc_prov_dev)(id, SEL, id, void (^)(BOOL, NSError *));
static void
hook_svc_prov_dev(id self, SEL cmd, id device, void (^completion)(BOOL, NSError *))
{
	__typeof__(orig_svc_prov_dev) orig = WS_LOAD_ORIG(orig_svc_prov_dev);
	if (completion != nil && ws_anisette_configured_url() != nil) {
		void (^cb)(BOOL, NSError *) = [completion copy];
		dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{
			if (ws_fetch_anisette_headers() != nil) {
				cb(YES, nil);
				return;
			}
			if (orig) orig(self, cmd, device, cb);
			else cb(NO, nil);
		});
		return;
	}
	if (orig) orig(self, cmd, device, completion);
}

static void (*orig_svc_sync_dev)(id, SEL, id, id, void (^)(BOOL, NSError *));
static void
hook_svc_sync_dev(id self, SEL cmd, id simData, id device, void (^completion)(BOOL, NSError *))
{
	__typeof__(orig_svc_sync_dev) orig = WS_LOAD_ORIG(orig_svc_sync_dev);
	if (completion != nil && ws_anisette_configured_url() != nil) {
		void (^cb)(BOOL, NSError *) = [completion copy];
		dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{
			if (ws_fetch_anisette_headers() != nil) {
				cb(YES, nil);
				return;
			}
			if (orig) orig(self, cmd, simData, device, cb);
			else cb(NO, nil);
		});
		return;
	}
	if (orig) orig(self, cmd, simData, device, completion);
}

static void (*orig_svc_erase_dev)(id, SEL, id, void (^)(BOOL, NSError *));
static void
hook_svc_erase_dev(id self, SEL cmd, id device, void (^completion)(BOOL, NSError *))
{
	__typeof__(orig_svc_erase_dev) orig = WS_LOAD_ORIG(orig_svc_erase_dev);
	if (completion != nil && ws_anisette_configured_url() != nil) {
		void (^cb)(BOOL, NSError *) = [completion copy];
		dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{
			if (ws_trigger_anisette_reprovision("svc_erase_dev")) {
				cb(YES, nil);
				return;
			}
			if (orig) orig(self, cmd, device, cb);
			else cb(NO, nil);
		});
		return;
	}
	if (orig) orig(self, cmd, device, completion);
}

static void (*orig_svc_reset_id)(id, SEL, void (^)(NSError *));
static void
hook_svc_reset_id(id self, SEL cmd, void (^completion)(NSError *))
{
	__typeof__(orig_svc_reset_id) orig = WS_LOAD_ORIG(orig_svc_reset_id);
	if (completion != nil && ws_anisette_configured_url() != nil) {
		void (^cb)(NSError *) = [completion copy];
		dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{
			if (ws_fetch_anisette_headers() != nil) {
				char buf[160];
				snprintf(buf, sizeof(buf), "waffle_store26(%s): svc_reset_id kept healthy Anisette (no MID rotation)\n", g_prog);
				ws_log(buf);
				cb(nil);
				return;
			}
			if (ws_trigger_anisette_reprovision("svc_reset_id_unhealthy")) {
				cb(nil);
				return;
			}
			if (orig) orig(self, cmd, cb);
			else cb(nil);
		});
		return;
	}
	if (orig) orig(self, cmd, completion);
}

/* 23G90 AKAnisetteProvisioningDaemonProtocol: void (^)(uint64_t, NSError *) */
static void (*orig_svc_set_time_adj)(id, SEL, id, void (^)(uint64_t, NSError *));
static void
hook_svc_set_time_adj(id self, SEL cmd, id serverTime, void (^completion)(uint64_t, NSError *))
{
	if (completion != nil && ws_anisette_configured_url() != nil) {
		void (^cb)(uint64_t, NSError *) = [completion copy];
		dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{
			cb(1ULL, nil);
		});
		return;
	}
	__typeof__(orig_svc_set_time_adj) orig = WS_LOAD_ORIG(orig_svc_set_time_adj);
	if (orig) orig(self, cmd, serverTime, completion);
}

static void (*orig_svc_refresh_baa)(id, SEL, void (^)(NSError *));
static void
hook_svc_refresh_baa(id self, SEL cmd, void (^completion)(NSError *))
{
	if (completion != nil && ws_anisette_configured_url() != nil) {
		void (^cb)(NSError *) = [completion copy];
		dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{
			cb(nil);
		});
		return;
	}
	__typeof__(orig_svc_refresh_baa) orig = WS_LOAD_ORIG(orig_svc_refresh_baa);
	if (orig) orig(self, cmd, completion);
}

static void (*orig_svc_legacy_dev)(id, SEL, id, id, void (^)(id, NSError *));
static void
hook_svc_legacy_dev(id self, SEL cmd, id dsid, id device, void (^completion)(id, NSError *))
{
	__typeof__(orig_svc_legacy_dev) orig = WS_LOAD_ORIG(orig_svc_legacy_dev);
	if (completion != nil && ws_anisette_configured_url() != nil) {
		void (^cb)(id, NSError *) = [completion copy];
		dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{
			id akd = ws_build_ak_anisette_data(ws_fetch_anisette_headers());
			if (akd != nil) {
				cb(akd, nil);
				return;
			}
			if (orig) orig(self, cmd, dsid, device, cb);
			else cb(nil, nil);
		});
		return;
	}
	if (orig) orig(self, cmd, dsid, device, completion);
}

static void (*orig_svc_legacy_ctx)(id, SEL, id, id, void (^)(id, NSError *));
static void
hook_svc_legacy_ctx(id self, SEL cmd, id ctx, id dsid, void (^completion)(id, NSError *))
{
	__typeof__(orig_svc_legacy_ctx) orig = WS_LOAD_ORIG(orig_svc_legacy_ctx);
	if (completion != nil && ws_anisette_configured_url() != nil) {
		void (^cb)(id, NSError *) = [completion copy];
		dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{
			id akd = ws_build_ak_anisette_data(ws_fetch_anisette_headers());
			if (akd != nil) {
				cb(akd, nil);
				return;
			}
			if (orig) orig(self, cmd, ctx, dsid, cb);
			else cb(nil, nil);
		});
		return;
	}
	if (orig) orig(self, cmd, ctx, dsid, completion);
}

static void (*orig_svc_att_req)(id, SEL, id, void (^)(id, NSError *));
static void
hook_svc_att_req(id self, SEL cmd, id reqData, void (^completion)(id, NSError *))
{
	__typeof__(orig_svc_att_req) orig = WS_LOAD_ORIG(orig_svc_att_req);
	if (completion != nil && ws_anisette_configured_url() != nil) {
		void (^cb)(id, NSError *) = [completion copy];
		dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{
			id baa = ws_build_ak_baa_attestation_data(ws_fetch_anisette_headers());
			if (baa != nil) {
				cb(baa, nil);
				return;
			}
			if (orig) orig(self, cmd, reqData, cb);
			else cb(nil, nil);
		});
		return;
	}
	if (orig) orig(self, cmd, reqData, completion);
}

static void (*orig_svc_att_dev)(id, SEL, id, id, void (^)(id, NSError *));
static void
hook_svc_att_dev(id self, SEL cmd, id device, id req, void (^completion)(id, NSError *))
{
	__typeof__(orig_svc_att_dev) orig = WS_LOAD_ORIG(orig_svc_att_dev);
	if (completion != nil && ws_anisette_configured_url() != nil) {
		void (^cb)(id, NSError *) = [completion copy];
		dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{
			id att = ws_build_ak_attestation_data(ws_fetch_anisette_headers());
			if (att != nil) {
				cb(att, nil);
				return;
			}
			if (orig) orig(self, cmd, device, req, cb);
			else cb(nil, nil);
		});
		return;
	}
	if (orig) orig(self, cmd, device, req, completion);
}

/* ---- AKAnisetteProvisioningController hooks (15 client methods) ---- */

static id (*orig_apc_data_err)(id, SEL, NSError *__autoreleasing *);
static id
hook_apc_data_err(id self, SEL cmd, NSError *__autoreleasing *error)
{
	if (ws_anisette_configured_url() != nil) {
		id akd = ws_build_ak_anisette_data(ws_fetch_anisette_headers());
		if (akd != nil) {
			if (error != NULL) *error = nil;
			return akd;
		}
	}
	__typeof__(orig_apc_data_err) orig = WS_LOAD_ORIG(orig_apc_data_err);
	return orig ? orig(self, cmd, error) : nil;
}

static void (*orig_apc_data_comp)(id, SEL, void (^)(id, NSError *));
static void
hook_apc_data_comp(id self, SEL cmd, void (^completion)(id, NSError *))
{
	__typeof__(orig_apc_data_comp) orig = WS_LOAD_ORIG(orig_apc_data_comp);
	if (completion != nil && ws_anisette_configured_url() != nil) {
		void (^cb)(id, NSError *) = [completion copy];
		dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{
			id akd = ws_build_ak_anisette_data(ws_fetch_anisette_headers());
			if (akd != nil) {
				cb(akd, nil);
				return;
			}
			if (orig) orig(self, cmd, cb);
			else cb(nil, nil);
		});
		return;
	}
	if (orig) orig(self, cmd, completion);
}

static id (*orig_apc_req_err)(id, SEL, id, NSError *__autoreleasing *);
static id
hook_apc_req_err(id self, SEL cmd, id req, NSError *__autoreleasing *error)
{
	if (ws_anisette_configured_url() != nil) {
		id akd = ws_build_ak_anisette_data(ws_fetch_anisette_headers());
		if (akd != nil) {
			if (error != NULL) *error = nil;
			return akd;
		}
	}
	__typeof__(orig_apc_req_err) orig = WS_LOAD_ORIG(orig_apc_req_err);
	return orig ? orig(self, cmd, req, error) : nil;
}

static void (*orig_apc_req_comp)(id, SEL, id, void (^)(id, NSError *));
static void
hook_apc_req_comp(id self, SEL cmd, id req, void (^completion)(id, NSError *))
{
	__typeof__(orig_apc_req_comp) orig = WS_LOAD_ORIG(orig_apc_req_comp);
	if (completion != nil && ws_anisette_configured_url() != nil) {
		void (^cb)(id, NSError *) = [completion copy];
		dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{
			id akd = ws_build_ak_anisette_data(ws_fetch_anisette_headers());
			if (akd != nil) {
				cb(akd, nil);
				return;
			}
			if (orig) orig(self, cmd, req, cb);
			else cb(nil, nil);
		});
		return;
	}
	if (orig) orig(self, cmd, req, completion);
}

static id (*orig_apc_fetch_err)(id, SEL, BOOL, NSError *__autoreleasing *);
static id
hook_apc_fetch_err(id self, SEL cmd, BOOL prov, NSError *__autoreleasing *error)
{
	if (ws_anisette_configured_url() != nil) {
		id akd = ws_build_ak_anisette_data(ws_fetch_anisette_headers());
		if (akd != nil) {
			if (error != NULL) *error = nil;
			return akd;
		}
	}
	__typeof__(orig_apc_fetch_err) orig = WS_LOAD_ORIG(orig_apc_fetch_err);
	return orig ? orig(self, cmd, prov, error) : nil;
}

static void (*orig_apc_fetch_comp)(id, SEL, BOOL, void (^)(id, NSError *));
static void
hook_apc_fetch_comp(id self, SEL cmd, BOOL prov, void (^completion)(id, NSError *))
{
	__typeof__(orig_apc_fetch_comp) orig = WS_LOAD_ORIG(orig_apc_fetch_comp);
	if (completion != nil && ws_anisette_configured_url() != nil) {
		void (^cb)(id, NSError *) = [completion copy];
		dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{
			id akd = ws_build_ak_anisette_data(ws_fetch_anisette_headers());
			if (akd != nil) {
				cb(akd, nil);
				return;
			}
			if (orig) orig(self, cmd, prov, cb);
			else cb(nil, nil);
		});
		return;
	}
	if (orig) orig(self, cmd, prov, completion);
}

static id (*orig_apc_ifetch_err)(id, SEL, BOOL, NSError *__autoreleasing *);
static id
hook_apc_ifetch_err(id self, SEL cmd, BOOL prov, NSError *__autoreleasing *error)
{
	if (ws_anisette_configured_url() != nil) {
		id akd = ws_build_ak_anisette_data(ws_fetch_anisette_headers());
		if (akd != nil) {
			if (error != NULL) *error = nil;
			return akd;
		}
	}
	__typeof__(orig_apc_ifetch_err) orig = WS_LOAD_ORIG(orig_apc_ifetch_err);
	return orig ? orig(self, cmd, prov, error) : nil;
}

static void (*orig_apc_ifetch_comp)(id, SEL, BOOL, void (^)(id, NSError *));
static void
hook_apc_ifetch_comp(id self, SEL cmd, BOOL prov, void (^completion)(id, NSError *))
{
	__typeof__(orig_apc_ifetch_comp) orig = WS_LOAD_ORIG(orig_apc_ifetch_comp);
	if (completion != nil && ws_anisette_configured_url() != nil) {
		void (^cb)(id, NSError *) = [completion copy];
		dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{
			id akd = ws_build_ak_anisette_data(ws_fetch_anisette_headers());
			if (akd != nil) {
				cb(akd, nil);
				return;
			}
			if (orig) orig(self, cmd, prov, cb);
			else cb(nil, nil);
		});
		return;
	}
	if (orig) orig(self, cmd, prov, completion);
}

static void (*orig_apc_legacy_comp)(id, SEL, id, void (^)(id, NSError *));
static void
hook_apc_legacy_comp(id self, SEL cmd, id dsid, void (^completion)(id, NSError *))
{
	__typeof__(orig_apc_legacy_comp) orig = WS_LOAD_ORIG(orig_apc_legacy_comp);
	if (completion != nil && ws_anisette_configured_url() != nil) {
		void (^cb)(id, NSError *) = [completion copy];
		dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{
			id akd = ws_build_ak_anisette_data(ws_fetch_anisette_headers());
			if (akd != nil) {
				cb(akd, nil);
				return;
			}
			if (orig) orig(self, cmd, dsid, cb);
			else cb(nil, nil);
		});
		return;
	}
	if (orig) orig(self, cmd, dsid, completion);
}

static void (*orig_apc_sync_comp)(id, SEL, id, void (^)(BOOL, NSError *));
static void
hook_apc_sync_comp(id self, SEL cmd, id simData, void (^completion)(BOOL, NSError *))
{
	__typeof__(orig_apc_sync_comp) orig = WS_LOAD_ORIG(orig_apc_sync_comp);
	if (completion != nil && ws_anisette_configured_url() != nil) {
		void (^cb)(BOOL, NSError *) = [completion copy];
		dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{
			if (ws_fetch_anisette_headers() != nil) {
				cb(YES, nil);
				return;
			}
			if (orig) orig(self, cmd, simData, cb);
			else cb(NO, nil);
		});
		return;
	}
	if (orig) orig(self, cmd, simData, completion);
}

static void (*orig_apc_erase_comp)(id, SEL, void (^)(BOOL, NSError *));
static void
hook_apc_erase_comp(id self, SEL cmd, void (^completion)(BOOL, NSError *))
{
	__typeof__(orig_apc_erase_comp) orig = WS_LOAD_ORIG(orig_apc_erase_comp);
	if (completion != nil && ws_anisette_configured_url() != nil) {
		void (^cb)(BOOL, NSError *) = [completion copy];
		dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{
			if (ws_trigger_anisette_reprovision("apc_erase")) {
				cb(YES, nil);
				return;
			}
			if (orig) orig(self, cmd, cb);
			else cb(NO, nil);
		});
		return;
	}
	if (orig) orig(self, cmd, completion);
}

static void (*orig_apc_reset_id)(id, SEL, void (^)(NSError *));
static void
hook_apc_reset_id(id self, SEL cmd, void (^completion)(NSError *))
{
	__typeof__(orig_apc_reset_id) orig = WS_LOAD_ORIG(orig_apc_reset_id);
	if (completion != nil && ws_anisette_configured_url() != nil) {
		void (^cb)(NSError *) = [completion copy];
		dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{
			if (ws_fetch_anisette_headers() != nil) {
				char buf[160];
				snprintf(buf, sizeof(buf), "waffle_store26(%s): apc_reset_id kept healthy Anisette (no MID rotation)\n", g_prog);
				ws_log(buf);
				cb(nil);
				return;
			}
			if (ws_trigger_anisette_reprovision("apc_reset_id_unhealthy")) {
				cb(nil);
				return;
			}
			if (orig) orig(self, cmd, cb);
			else cb(nil);
		});
		return;
	}
	if (orig) orig(self, cmd, completion);
}

/* 23G90 AKAnisetteProvisioningController client-side block signature is void (^)(NSError *) */
static void (*orig_apc_set_time_adj)(id, SEL, id, void (^)(NSError *));
static void
hook_apc_set_time_adj(id self, SEL cmd, id serverTime, void (^completion)(NSError *))
{
	if (completion != nil && ws_anisette_configured_url() != nil) {
		void (^cb)(NSError *) = [completion copy];
		dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{
			cb(nil);
		});
		return;
	}
	__typeof__(orig_apc_set_time_adj) orig = WS_LOAD_ORIG(orig_apc_set_time_adj);
	if (orig) orig(self, cmd, serverTime, completion);
}

static void (*orig_apc_refresh_baa)(id, SEL, void (^)(NSError *));
static void
hook_apc_refresh_baa(id self, SEL cmd, void (^completion)(NSError *))
{
	if (completion != nil && ws_anisette_configured_url() != nil) {
		void (^cb)(NSError *) = [completion copy];
		dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{
			cb(nil);
		});
		return;
	}
	__typeof__(orig_apc_refresh_baa) orig = WS_LOAD_ORIG(orig_apc_refresh_baa);
	if (orig) orig(self, cmd, completion);
}

static void (*orig_apc_prov_comp)(id, SEL, void (^)(BOOL, NSError *));
static void
hook_apc_prov_comp(id self, SEL cmd, void (^completion)(BOOL, NSError *))
{
	__typeof__(orig_apc_prov_comp) orig = WS_LOAD_ORIG(orig_apc_prov_comp);
	if (completion != nil && ws_anisette_configured_url() != nil) {
		void (^cb)(BOOL, NSError *) = [completion copy];
		dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{
			if (ws_fetch_anisette_headers() != nil) {
				cb(YES, nil);
				return;
			}
			if (orig) orig(self, cmd, cb);
			else cb(NO, nil);
		});
		return;
	}
	if (orig) orig(self, cmd, completion);
}

/* ---- NSMutableURLRequest (AuthKit) Header Hooks ---- */

static void (*orig_ak_add_anisette_hdrs)(id, SEL);
static void
hook_ak_add_anisette_hdrs(id self, SEL cmd)
{
	if (ws_anisette_configured_url() != nil && [self isKindOfClass:[NSMutableURLRequest class]]) {
		NSMutableURLRequest *mreq = (NSMutableURLRequest *)self;
		NSString *reqUrlStr = mreq.URL.absoluteString;
		bool wantAlign = (reqUrlStr != nil && ws_url_wants_aligned_identity(reqUrlStr.UTF8String));
		NSDictionary *hdrs = ws_fetch_anisette_headers_ex(wantAlign);
		if (hdrs != nil) {
			for (NSString *k in hdrs) {
				if (![k isKindOfClass:[NSString class]] || ws_hdr_is_waffle_internal(k.UTF8String)) {
					continue;
				}
				if ([k caseInsensitiveCompare:@"X-Apple-Locale"] == NSOrderedSame ||
				    [k caseInsensitiveCompare:@"X-Apple-I-TimeZone"] == NSOrderedSame) {
					if (![mreq valueForHTTPHeaderField:k].length) {
						NSString *local = [k caseInsensitiveCompare:@"X-Apple-Locale"] == NSOrderedSame
						    ? [NSLocale currentLocale].localeIdentifier : [NSTimeZone localTimeZone].name;
						if (local.length) [mreq setValue:local forHTTPHeaderField:k];
					}
					continue;
				}
				id v = hdrs[k];
				if (ws_nonempty_str(v)) {
					[mreq setValue:(NSString *)v forHTTPHeaderField:k];
				}
			}
			if (wantAlign) {
				ws_apply_gsa_identity_to_mreq(mreq, hdrs);
			}
			return;
		}
	}
	__typeof__(orig_ak_add_anisette_hdrs) orig = WS_LOAD_ORIG(orig_ak_add_anisette_hdrs);
	if (orig) orig(self, cmd);
}

static void (*orig_ak_add_attest_hdrs)(id, SEL);
static void
hook_ak_add_attest_hdrs(id self, SEL cmd)
{
	__typeof__(orig_ak_add_attest_hdrs) orig = WS_LOAD_ORIG(orig_ak_add_attest_hdrs);
	if (orig) orig(self, cmd);
	if (ws_anisette_configured_url() != nil && [self isKindOfClass:[NSMutableURLRequest class]]) {
		NSMutableURLRequest *mreq = (NSMutableURLRequest *)self;
		NSString *reqUrlStr = mreq.URL.absoluteString;
		if (reqUrlStr != nil && ws_url_wants_aligned_identity(reqUrlStr.UTF8String)) {
			NSDictionary *hdrs = ws_fetch_anisette_headers_ex(true);
			if (hdrs != nil) {
				static NSString *const kAttAniKeys[] = {
					@"X-Apple-I-MD", @"X-Apple-I-MD-M",
					@"X-Apple-I-MD-RINFO", @"X-Apple-I-MD-LU",
					@"X-Apple-I-SRL-NO",
				};
				for (size_t i = 0u; i < sizeof(kAttAniKeys) / sizeof(kAttAniKeys[0]); i++) {
					id v = hdrs[kAttAniKeys[i]];
					if (ws_nonempty_str(v)) {
						[mreq setValue:(NSString *)v forHTTPHeaderField:kAttAniKeys[i]];
					}
				}
				ws_apply_gsa_identity_to_mreq(mreq, hdrs);
			}
		}
	}
}

static void (*orig_ak_add_client_info_hdr)(id, SEL);
static void
hook_ak_add_client_info_hdr(id self, SEL cmd)
{
	__typeof__(orig_ak_add_client_info_hdr) orig = WS_LOAD_ORIG(orig_ak_add_client_info_hdr);
	if (orig) orig(self, cmd);
	if (ws_anisette_configured_url() != nil && [self isKindOfClass:[NSMutableURLRequest class]]) {
		NSMutableURLRequest *mreq = (NSMutableURLRequest *)self;
		NSString *reqUrlStr = mreq.URL.absoluteString;
		if (reqUrlStr != nil && ws_url_wants_aligned_identity(reqUrlStr.UTF8String)) {
			NSString *gsaCi = nil;
			if (ws_get_cached_gsa_identity(&gsaCi, NULL, NULL, NULL) && gsaCi.length > 0) {
				[mreq setValue:gsaCi forHTTPHeaderField:@"X-MMe-Client-Info"];
			}
		}
	}
}

static void (*orig_ak_add_device_udid_hdr)(id, SEL);
static void
hook_ak_add_device_udid_hdr(id self, SEL cmd)
{
	__typeof__(orig_ak_add_device_udid_hdr) orig = WS_LOAD_ORIG(orig_ak_add_device_udid_hdr);
	if (orig) orig(self, cmd);
	if (ws_anisette_configured_url() != nil && [self isKindOfClass:[NSMutableURLRequest class]]) {
		NSMutableURLRequest *mreq = (NSMutableURLRequest *)self;
		NSString *reqUrlStr = mreq.URL.absoluteString;
		if (reqUrlStr != nil && ws_url_wants_aligned_identity(reqUrlStr.UTF8String)) {
			ws_apply_gsa_identity_to_mreq(mreq, nil);
		}
	}
}

static void (*orig_ak_add_prov_udid_hdr)(id, SEL);
static void
hook_ak_add_prov_udid_hdr(id self, SEL cmd)
{
	__typeof__(orig_ak_add_prov_udid_hdr) orig = WS_LOAD_ORIG(orig_ak_add_prov_udid_hdr);
	if (orig) orig(self, cmd);
	if (ws_anisette_configured_url() != nil && [self isKindOfClass:[NSMutableURLRequest class]]) {
		NSMutableURLRequest *mreq = (NSMutableURLRequest *)self;
		NSString *reqUrlStr = mreq.URL.absoluteString;
		if (reqUrlStr != nil && ws_url_wants_aligned_identity(reqUrlStr.UTF8String)) {
			NSString *gsaDevId = nil;
			if (ws_get_cached_gsa_identity(NULL, &gsaDevId, NULL, NULL) && gsaDevId.length > 0) {
				[mreq setValue:gsaDevId forHTTPHeaderField:@"X-Apple-I-Provisioning-Device-Id"];
			}
		}
	}
}

static void (*orig_ak_add_serial_hdr)(id, SEL);
static void
hook_ak_add_serial_hdr(id self, SEL cmd)
{
	__typeof__(orig_ak_add_serial_hdr) orig = WS_LOAD_ORIG(orig_ak_add_serial_hdr);
	if (orig) orig(self, cmd);
	if ([self isKindOfClass:[NSMutableURLRequest class]]) {
		NSString *srl = ws_get_cached_serial();
		if (srl.length > 0) {
			[(NSMutableURLRequest *)self setValue:srl forHTTPHeaderField:@"X-Apple-I-SRL-NO"];
		}
	}
}

static void (*orig_ak_add_dev_serial_hdr)(id, SEL);
static void
hook_ak_add_dev_serial_hdr(id self, SEL cmd)
{
	__typeof__(orig_ak_add_dev_serial_hdr) orig = WS_LOAD_ORIG(orig_ak_add_dev_serial_hdr);
	if (orig) orig(self, cmd);
	if ([self isKindOfClass:[NSMutableURLRequest class]]) {
		NSString *srl = ws_get_cached_serial();
		if (srl.length > 0) {
			[(NSMutableURLRequest *)self setValue:srl forHTTPHeaderField:@"X-Apple-I-SRL-NO"];
		}
	}
}

static id (*orig_ak_device_serial)(id, SEL);
static id
hook_ak_device_serial(id self, SEL cmd)
{
	NSString *srl = ws_get_cached_serial();
	if (srl.length > 0) {
		return srl;
	}
	__typeof__(orig_ak_device_serial) orig = WS_LOAD_ORIG(orig_ak_device_serial);
	return orig ? orig(self, cmd) : nil;
}

static id (*orig_aa_devinfo_serial_inst)(id, SEL);
static id
hook_aa_devinfo_serial_inst(id self, SEL cmd)
{
	NSString *srl = ws_get_cached_serial();
	if (srl.length > 0) {
		return srl;
	}
	__typeof__(orig_aa_devinfo_serial_inst) orig = WS_LOAD_ORIG(orig_aa_devinfo_serial_inst);
	return orig ? orig(self, cmd) : nil;
}

static id (*orig_aa_devinfo_serial_cls)(id, SEL);
static id
hook_aa_devinfo_serial_cls(id self, SEL cmd)
{
	NSString *srl = ws_get_cached_serial();
	if (srl.length > 0) {
		return srl;
	}
	__typeof__(orig_aa_devinfo_serial_cls) orig = WS_LOAD_ORIG(orig_aa_devinfo_serial_cls);
	return orig ? orig(self, cmd) : nil;
}

/* AuthKitUI AKAppleIDServerResourceLoadDelegate sync & async signRequest alignment */
static void
ws_align_srl_request(id request)
{
	if (ws_anisette_configured_url() == nil || ![request isKindOfClass:[NSMutableURLRequest class]]) {
		return;
	}
	NSMutableURLRequest *mreq = (NSMutableURLRequest *)request;
	if ([mreq valueForHTTPHeaderField:@"X-MMe-Nas-E"] != nil) {
		[mreq setValue:nil forHTTPHeaderField:@"X-MMe-Nas-E"];
	}
	NSString *reqUrlStr = mreq.URL.absoluteString;
	if (reqUrlStr != nil && ws_url_wants_aligned_identity(reqUrlStr.UTF8String)) {
		NSDictionary *hdrs = ws_fetch_anisette_headers_ex(true);
		if (hdrs != nil) {
			static NSString *const kSrlAniKeys[] = {
				@"X-Apple-I-MD", @"X-Apple-I-MD-M",
				@"X-Apple-I-MD-RINFO", @"X-Apple-I-MD-LU",
				@"X-Apple-I-SRL-NO",
			};
			for (size_t i = 0u; i < sizeof(kSrlAniKeys) / sizeof(kSrlAniKeys[0]); i++) {
				id v = hdrs[kSrlAniKeys[i]];
				if (ws_nonempty_str(v)) {
					[mreq setValue:(NSString *)v forHTTPHeaderField:kSrlAniKeys[i]];
				}
			}
		}
		ws_apply_gsa_identity_to_mreq(mreq, hdrs);
	}
}

static void (*orig_ak_srl_sign_common)(id, SEL, id);
static void
hook_ak_srl_sign_common(id self, SEL cmd, id request)
{
	__typeof__(orig_ak_srl_sign_common) orig = WS_LOAD_ORIG(orig_ak_srl_sign_common);
	if (orig) orig(self, cmd, request);
	ws_align_srl_request(request);
}

static void (*orig_ak_srl_sign_async)(id, SEL, id, id);
static void
hook_ak_srl_sign_async(id self, SEL cmd, id request, id completionHandler)
{
	__typeof__(orig_ak_srl_sign_async) orig = WS_LOAD_ORIG(orig_ak_srl_sign_async);
	if (orig == NULL) return;
	if (completionHandler == nil) {
		orig(self, cmd, request, nil);
		ws_align_srl_request(request);
		return;
	}
	void (^origDone)(BOOL, id) = [(void (^)(BOOL, id))completionHandler copy];
	void (^wrapped)(BOOL, id) = ^(BOOL ok, id err) {
		ws_align_srl_request(request);
		if (origDone != nil) origDone(ok, err);
	};
	orig(self, cmd, request, wrapped);
}

/* ---- AIASSession GSA Identity Alignment & AKAppleIDPushHelperService Guards (akd only) ---- */

static void
ws_align_cpd_dict(NSMutableDictionary *mCpd, NSDictionary *hdrs, NSString *gsaCi, NSString *gsaDevId)
{
	static NSString *const kGsaAniKeys[] = {
		@"X-Apple-I-MD", @"X-Apple-I-MD-M",
		@"X-Apple-I-MD-RINFO", @"X-Apple-I-MD-LU",
		@"X-Apple-I-SRL-NO",
		@"X-Apple-I-Client-Time",
	};
	ws_dict_set_key_ci(mCpd, @"X-Mme-Device-Id", gsaDevId);
	ws_dict_set_key_ci(mCpd, @"X-MMe-Client-Info", gsaCi);
	if (ws_dict_get_key_ci(mCpd, @"X-Apple-I-Provisioning-Device-Id") != nil) {
		ws_dict_set_key_ci(mCpd, @"X-Apple-I-Provisioning-Device-Id", gsaDevId);
	}
	ws_dict_remove_key_ci(mCpd, @"X-MMe-Nas-E");
	for (size_t i = 0u; i < sizeof(kGsaAniKeys) / sizeof(kGsaAniKeys[0]); i++) {
		NSString *k = kGsaAniKeys[i];
		id v = hdrs[k];
		if (!ws_nonempty_str(v)) continue;
		if ([k isEqualToString:@"X-Apple-I-MD-RINFO"] &&
		    [ws_dict_get_key_ci(mCpd, k) isKindOfClass:[NSNumber class]]) {
			uint64_t rv = ws_anisette_parse_rinfo([(NSString *)v UTF8String]);
			ws_dict_set_key_ci(mCpd, k, @(rv));
		} else {
			ws_dict_set_key_ci(mCpd, k, v);
		}
	}
}

static NSDictionary *
ws_align_gsa_dict_cpd(NSDictionary *dataDict, NSDictionary *hdrs, NSString *gsaCi, NSString *gsaDevId, bool *changedOut)
{
	if (changedOut) *changedOut = false;
	if (![dataDict isKindOfClass:[NSDictionary class]]) return dataDict;
	NSMutableDictionary *mData = nil;
	id cpdObj = dataDict[@"cpd"];
	if ([cpdObj isKindOfClass:[NSDictionary class]]) {
		mData = [dataDict mutableCopy];
		NSMutableDictionary *mCpd = [(NSDictionary *)cpdObj mutableCopy];
		ws_align_cpd_dict(mCpd, hdrs, gsaCi, gsaDevId);
		mData[@"cpd"] = [mCpd copy];
		if (changedOut) *changedOut = true;
	}
	id reqObj = dataDict[@"Request"];
	if ([reqObj isKindOfClass:[NSDictionary class]]) {
		NSDictionary *reqDict = (NSDictionary *)reqObj;
		id reqCpd = reqDict[@"cpd"];
		if ([reqCpd isKindOfClass:[NSDictionary class]]) {
			if (mData == nil) mData = [dataDict mutableCopy];
			NSMutableDictionary *mReq = [reqDict mutableCopy];
			NSMutableDictionary *mCpd = [(NSDictionary *)reqCpd mutableCopy];
			ws_align_cpd_dict(mCpd, hdrs, gsaCi, gsaDevId);
			mReq[@"cpd"] = [mCpd copy];
			mData[@"Request"] = [mReq copy];
			if (changedOut) *changedOut = true;
		}
	}
	return mData != nil ? [mData copy] : dataDict;
}

static NSData *
ws_align_gsa_plist_body(NSData *rawBody, NSDictionary *hdrs, wo_input *obs)
{
	if (rawBody == nil || rawBody.length < 16u || hdrs == nil) return rawBody;
	id gsaCi = hdrs[@"X-Waffle-GSA-Client-Info"];
	id gsaDevId = hdrs[@"X-Waffle-GSA-Device-Id"];
	if (!ws_nonempty_str(gsaCi) || !ws_nonempty_str(gsaDevId)) return rawBody;
	const char *bytes = (const char *)rawBody.bytes;
	if (bytes == NULL || (bytes[0] != '<' && !(rawBody.length >= 6u && memcmp(bytes, "bplist", 6) == 0))) {
		return rawBody;
	}
	NSPropertyListFormat fmt = NSPropertyListXMLFormat_v1_0;
	id pl = [NSPropertyListSerialization propertyListWithData:rawBody options:0 format:&fmt error:nil];
	if (obs) obs->parsed = [pl isKindOfClass:[NSDictionary class]] ? '1' : '0';
	if (![pl isKindOfClass:[NSDictionary class]]) return rawBody;
	bool changed = false;
	NSDictionary *aligned = ws_align_gsa_dict_cpd((NSDictionary *)pl, hdrs, (NSString *)gsaCi, (NSString *)gsaDevId, &changed);
	if (obs) obs->attempted = changed ? '1' : '0';
	if (!changed) return rawBody;
	NSData *out = [NSPropertyListSerialization dataWithPropertyList:aligned format:fmt options:0 error:nil];
	if (obs) obs->rewritten = out.length ? '1' : '0';
	return out.length > 0 ? out : rawBody;
}

static id (*orig_aias_req_with_url)(id, SEL, id, id, id, id, id, id, id, id);
static _Thread_local int t_in_aias_hook = 0;
static volatile uint32_t g_aias_diag_cnt = 0u;
static char ws_observation_key;
static volatile uint32_t g_aias_wait_diag_cnt = 0u;
static int64_t g_aias_last_req_ms = 0LL;

static id
hook_aias_request_with_url(id self, SEL cmd, id url, id data, id clientInfo,
    id proxiedClientInfo, id companionClientInfo, id teamId, id clientId, id additionalHeaders)
{
	id effData = data;
	id effClientInfo = clientInfo;
	id effAddHdrs = additionalHeaders;

	if (t_in_aias_hook == 0 && g_is_akd && ws_anisette_configured_url() != nil &&
	    [url isKindOfClass:[NSURL class]]) {
		NSString *urlStr = [(NSURL *)url absoluteString];
		if (urlStr != nil && ws_url_is_gsa_host(urlStr.UTF8String)) {
			__atomic_store_n(&g_aias_last_req_ms, ws_monotonic_ms(), __ATOMIC_RELEASE);
			t_in_aias_hook++;
			NSDictionary *hdrs = ws_fetch_anisette_headers_ex(true);
			id gsaCi = hdrs[@"X-Waffle-GSA-Client-Info"];
			id gsaDevId = hdrs[@"X-Waffle-GSA-Device-Id"];
			bool aligned = ws_nonempty_str(gsaCi) && ws_nonempty_str(gsaDevId);
			if (__atomic_fetch_add(&g_aias_diag_cnt, 1u, __ATOMIC_RELAXED) < 24u) {
				char safePath[96];
				char lbuf[192];
				ws_format_safe_url_path(urlStr.UTF8String, safePath, sizeof(safePath));
				snprintf(lbuf, sizeof(lbuf), "waffle_store26(%s): pid=%d AIASSession path=%s aligned=%d\n",
				    g_prog, (int)getpid(), safePath, aligned ? 1 : 0);
				ws_log(lbuf);
			}
			if (aligned) {
				effClientInfo = gsaCi;
				NSMutableDictionary *mHdrs = [additionalHeaders isKindOfClass:[NSDictionary class]]
				    ? [(NSDictionary *)additionalHeaders mutableCopy]
				    : [NSMutableDictionary dictionaryWithCapacity:8];
				/* AppleIDAuthSupport populates X-MMe-Client-Info from effClientInfo and rejects it in additionalHeaders. */
				ws_dict_remove_key_ci(mHdrs, @"X-MMe-Client-Info");
				ws_dict_set_key_ci(mHdrs, @"X-Mme-Device-Id", gsaDevId);
				if (mHdrs[@"X-Apple-I-Provisioning-Device-Id"] != nil) {
					ws_dict_set_key_ci(mHdrs, @"X-Apple-I-Provisioning-Device-Id", gsaDevId);
				}
				static NSString *const kGsaAniKeys[] = {
					@"X-Apple-I-MD", @"X-Apple-I-MD-M",
					@"X-Apple-I-MD-RINFO", @"X-Apple-I-MD-LU",
					@"X-Apple-I-SRL-NO",
				};
				for (size_t i = 0u; i < sizeof(kGsaAniKeys) / sizeof(kGsaAniKeys[0]); i++) {
					id v = hdrs[kGsaAniKeys[i]];
					if (ws_nonempty_str(v)) {
						ws_dict_set_key_ci(mHdrs, kGsaAniKeys[i], v);
					}
				}
				effAddHdrs = [mHdrs copy];

				if ([data isKindOfClass:[NSDictionary class]]) {
					bool changed = false;
					NSDictionary *alignedDict = ws_align_gsa_dict_cpd((NSDictionary *)data, hdrs, gsaCi, gsaDevId, &changed);
					if (changed) {
						effData = alignedDict;
					}
				} else if ([data isKindOfClass:[NSData class]]) {
					effData = ws_align_gsa_plist_body((NSData *)data, hdrs, NULL);
				}
			}
			t_in_aias_hook--;
		}
	}
	__typeof__(orig_aias_req_with_url) orig = WS_LOAD_ORIG(orig_aias_req_with_url);
	return orig
	    ? orig(self, cmd, url, effData, effClientInfo, proxiedClientInfo,
	          companionClientInfo, teamId, clientId, effAddHdrs)
	    : nil;
}

/* Only the response to the local relay carries a nonce. Associate it with
 * the exact task, never with a PID, URL, wall clock or "last" global. */
static void
ws_observe_local(NSURLProtocol *owner, NSURLResponse *response, NSError *error, wo_input input)
{
	@try {
		NSHTTPURLResponse *http = [response isKindOfClass:[NSHTTPURLResponse class]]
		    ? (NSHTTPURLResponse *)response : nil;
		NSString *value = [http valueForHTTPHeaderField:@WO_LOCAL_HEADER];
		const char *rid = wo_checked_id(value.length == 32 ? value.UTF8String : NULL);
		NSURLSessionTask *task = owner.task;
		if (task) {
			/* Multiple exchanges on one task cannot identify its final result. */
			@synchronized(task) {
				if (objc_getAssociatedObject(task, &ws_observation_key) || !strcmp(rid, "unknown")) {
					objc_setAssociatedObject(task, &ws_observation_key, @"unknown", OBJC_ASSOCIATION_COPY);
				} else {
					objc_setAssociatedObject(task, &ws_observation_key, value, OBJC_ASSOCIATION_COPY);
				}
			}
		}
		char line[256], status[16], err[64];
		snprintf(line, sizeof(line),
		    "wo1 local rid=%s stream=%s plist=%c attempted=%c rewritten=%c http=%s error=%s\n",
		    rid, wo_stream_name(input.stream), input.parsed, input.attempted, input.rewritten,
		    wo_http((long)http.statusCode, status), !response && !error ? "unknown" : wo_error(error, err));
		ws_log(line);
	} @catch (NSException *exception) {
		(void)exception;
	}
}

static void
ws_observe_failure(NSURLProtocol *owner, NSError *error)
{
	@try {
		if (!g_is_akd) return;
		NSURLSessionTask *task = owner.task;
		NSString *rid = task ? objc_getAssociatedObject(task, &ws_observation_key) : nil;
		char line[192], err[64];
		snprintf(line, sizeof(line), "wo1 protocol rid=%s terminal=%s auth=unknown\n",
		    wo_checked_id(rid.UTF8String), wo_error(error, err));
		ws_log(line);
	} @catch (NSException *exception) {
		(void)exception;
	}
}

static void (*orig_aias_task_complete)(id, SEL, id, id, id);
static void
hook_aias_task_complete(id self, SEL cmd, id session, id task, id error)
{
	if (g_is_akd && [task isKindOfClass:[NSURLSessionTask class]]) {
		@try {
			NSURLSessionTask *t = (NSURLSessionTask *)task;
			NSString *rid = objc_getAssociatedObject(t, &ws_observation_key);
			NSHTTPURLResponse *res = [t.response isKindOfClass:[NSHTTPURLResponse class]]
			    ? (NSHTTPURLResponse *)t.response : nil;
			char lbuf[256], code[16], err[64];
			snprintf(lbuf, sizeof(lbuf),
			    "waffle_store26(%s): pid=%d wo1 task rid=%s http=%s task_error=%s auth=unknown\n",
			    g_prog, (int)getpid(), wo_checked_id(rid.UTF8String),
			    wo_http((long)res.statusCode, code), wo_error(error, err));
			ws_log(lbuf);
			if (rid) objc_setAssociatedObject(t, &ws_observation_key, nil, OBJC_ASSOCIATION_COPY);
		} @catch (NSException *exception) {
			(void)exception;
		}
	}
	__typeof__(orig_aias_task_complete) orig = WS_LOAD_ORIG(orig_aias_task_complete);
	if (orig != NULL) {
		orig(self, cmd, session, task, error);
	}
}

static void (*orig_aias_waiting_for_conn)(id, SEL, id, id);
static void
hook_aias_waiting_for_conn(id self, SEL cmd, id session, id task)
{
	if (g_is_akd && __atomic_fetch_add(&g_aias_wait_diag_cnt, 1u, __ATOMIC_RELAXED) < 16u) {
		NSURL *u = nil;
		if ([task isKindOfClass:[NSURLSessionTask class]]) {
			NSURLSessionTask *t = (NSURLSessionTask *)task;
			u = t.currentRequest.URL ?: t.originalRequest.URL;
		}
		int64_t t0 = __atomic_load_n(&g_aias_last_req_ms, __ATOMIC_ACQUIRE);
		int64_t nowMs = ws_monotonic_ms();
		long long elapsed = (t0 > 0LL && nowMs >= t0) ? (long long)(nowMs - t0) : -1LL;
		char safePath[96];
		char lbuf[192];
		ws_format_safe_url_path(u.absoluteString != nil ? u.absoluteString.UTF8String : NULL,
		    safePath, sizeof(safePath));
		snprintf(lbuf, sizeof(lbuf),
		    "waffle_store26(%s): pid=%d AIASSession waitingForConnectivity path=%s ms=%lld\n",
		    g_prog, (int)getpid(), safePath, elapsed);
		ws_log(lbuf);
	}
	__typeof__(orig_aias_waiting_for_conn) orig = WS_LOAD_ORIG(orig_aias_waiting_for_conn);
	if (orig != NULL) {
		orig(self, cmd, session, task);
	}
}

/* ---- Loopback Multi-IPv4 GSA Proxy NSURLProtocol (WS_SCOPE_AKD ONLY) ---- */

static pthread_mutex_t g_gsa_proxy_cb_mu = PTHREAD_MUTEX_INITIALIZER;
static ws_cb_t g_gsa_proxy_cb = { 0u, 0LL };
static volatile uint32_t g_gsa_proxy_log_cnt = 0u;
static volatile uint32_t g_gsa_proxy_fb_log_cnt = 0u;

static NSURLSession *
ws_gsa_proxy_session(void)
{
	static NSURLSession *session = nil;
	static dispatch_once_t onceToken;
	dispatch_once(&onceToken, ^{
		__typeof__(orig_cfg_ephemeral) orig = WS_LOAD_ORIG(orig_cfg_ephemeral);
		NSURLSessionConfiguration *cfg = (orig != NULL)
		    ? (NSURLSessionConfiguration *)orig([NSURLSessionConfiguration class],
		          @selector(ephemeralSessionConfiguration))
		    : [NSURLSessionConfiguration ephemeralSessionConfiguration];
		if (cfg == nil) cfg = [NSURLSessionConfiguration ephemeralSessionConfiguration];
		t_in_set_protocol_classes++;
		cfg.protocolClasses = @[];
		t_in_set_protocol_classes--;
		cfg.waitsForConnectivity = NO;
		ws_disable_http3_on_config(cfg);
		cfg.timeoutIntervalForRequest = 25.0;
		cfg.timeoutIntervalForResource = 30.0;
		cfg.requestCachePolicy = NSURLRequestReloadIgnoringLocalCacheData;
		cfg.HTTPShouldSetCookies = NO;
		cfg.HTTPCookieStorage = nil;
		cfg.URLCache = nil;
		cfg.HTTPMaximumConnectionsPerHost = 8;
		session = [NSURLSession sessionWithConfiguration:cfg];
	});
	return session;
}

static NSURLSession *
ws_gsa_direct_fallback_session(void)
{
	static NSURLSession *session = nil;
	static dispatch_once_t onceToken;
	dispatch_once(&onceToken, ^{
		__typeof__(orig_cfg_ephemeral) orig = WS_LOAD_ORIG(orig_cfg_ephemeral);
		NSURLSessionConfiguration *cfg = (orig != NULL)
		    ? (NSURLSessionConfiguration *)orig([NSURLSessionConfiguration class],
		          @selector(ephemeralSessionConfiguration))
		    : [NSURLSessionConfiguration ephemeralSessionConfiguration];
		if (cfg == nil) cfg = [NSURLSessionConfiguration ephemeralSessionConfiguration];
		t_in_set_protocol_classes++;
		cfg.protocolClasses = @[];
		t_in_set_protocol_classes--;
		cfg.waitsForConnectivity = NO;
		ws_disable_http3_on_config(cfg);
		cfg.timeoutIntervalForRequest = 25.0;
		cfg.timeoutIntervalForResource = 30.0;
		cfg.requestCachePolicy = NSURLRequestReloadIgnoringLocalCacheData;
		cfg.HTTPMaximumConnectionsPerHost = 6;
		session = [NSURLSession sessionWithConfiguration:cfg];
	});
	return session;
}

static bool
ws_gsa_request_exceeds_proxy_cap(NSURLRequest *req)
{
	if (req == nil) return false;
	if (req.HTTPBody != nil && req.HTTPBody.length > 96000u) return true;
	NSString *clHdr = [req valueForHTTPHeaderField:@"Content-Length"];
	if (clHdr != nil && clHdr.length > 0) {
		const char *s = clHdr.UTF8String;
		if (s != NULL) {
			while (*s == ' ' || *s == '\t') s++;
			if (*s >= '0' && *s <= '9') {
				char *endp = NULL;
				unsigned long long cl = strtoull(s, &endp, 10);
				if (endp != s && cl > 96000ULL) return true;
			}
		}
	}
	return false;
}

static NSData *
ws_gsa_read_request_body(NSURLRequest *req, wo_input *obs)
{
	if (req == nil) return nil;
	if (req.HTTPBody != nil && req.HTTPBody.length > 0) {
		obs->stream = WO_DATA;
		return req.HTTPBody;
	}
	NSInputStream *stream = req.HTTPBodyStream;
	if (stream == nil) return nil;
	NSMutableData *buf = [NSMutableData data];
	uint8_t chunk[4096];
	[stream open];
	while (buf.length < 2097152u) {
		NSInteger n = [stream read:chunk maxLength:sizeof(chunk)];
		obs->stream = wo_read_result((long)n, buf.length + (n > 0 ? (NSUInteger)n : 0u));
		if (n <= 0) break;
		[buf appendBytes:chunk length:(NSUInteger)n];
	}
	[stream close];
	return buf;
}

@interface WSGsaProxyURLProtocol : NSURLProtocol {
	volatile int _cancelled;
	NSURLSessionDataTask *_proxyTask;
	NSURLSessionDataTask *_fallbackTask;
}
@end

@implementation WSGsaProxyURLProtocol

+ (BOOL)canInitWithRequest:(NSURLRequest *)request
{
	if (!g_is_auth_proxy_proc || request == nil) {
		return NO;
	}
	if ([NSURLProtocol propertyForKey:@"WSGsaProxyHandled" inRequest:request] != nil) {
		return NO;
	}
	if (ws_gsa_request_exceeds_proxy_cap(request)) {
		return NO;
	}
	if (ws_cb_is_open(&g_gsa_proxy_cb_mu, &g_gsa_proxy_cb)) {
		return NO;
	}
	NSString *baseStr = ws_anisette_configured_url();
	if (baseStr == nil || !ws_anisette_is_loopback_url(baseStr.UTF8String)) {
		return NO;
	}
	NSString *urlStr = request.URL.absoluteString;
	if (urlStr == nil || !ws_url_is_gsa_proxy_host(urlStr.UTF8String)) {
		return NO;
	}
	return YES;
}

+ (NSURLRequest *)canonicalRequestForRequest:(NSURLRequest *)request
{
	return request;
}

- (void)stopLoading
{
	NSURLSessionDataTask *pt = nil;
	NSURLSessionDataTask *ft = nil;
	@synchronized(self) {
		__atomic_store_n(&_cancelled, 1, __ATOMIC_RELEASE);
		pt = _proxyTask;
		_proxyTask = nil;
		ft = _fallbackTask;
		_fallbackTask = nil;
	}
	if (pt != nil) [pt cancel];
	if (ft != nil) [ft cancel];
}

- (void)ws_runDirectFallback:(NSURLRequest *)origReq body:(NSData *)reqBody
{
	if (__atomic_load_n(&_cancelled, __ATOMIC_ACQUIRE) != 0) return;
	NSMutableURLRequest *fbReq = [origReq mutableCopy];
	if (fbReq == nil) {
		@synchronized(self) {
			if (__atomic_load_n(&_cancelled, __ATOMIC_ACQUIRE) != 0) return;
			NSError *err = [NSError errorWithDomain:NSURLErrorDomain code:NSURLErrorCannotConnectToHost userInfo:nil];
			ws_observe_failure(self, err);
			[self.client URLProtocol:self didFailWithError:err];
		}
		return;
	}
	if (fbReq.HTTPBody == nil && reqBody != nil && reqBody.length > 0) {
		fbReq.HTTPBody = reqBody;
	}
	[NSURLProtocol setProperty:@YES forKey:@"WSGsaProxyHandled" inRequest:fbReq];
	ws_apply_request_flags(fbReq, fbReq.URL);

	NSURLSessionDataTask *ft = [ws_gsa_direct_fallback_session() dataTaskWithRequest:fbReq
	    completionHandler:^(NSData *data, NSURLResponse *resp, NSError *err) {
		@synchronized(self) {
			self->_fallbackTask = nil;
			if (__atomic_load_n(&self->_cancelled, __ATOMIC_ACQUIRE) != 0) return;
			id<NSURLProtocolClient> c = self.client;
			if (c == nil) return;
			if (err != nil || resp == nil) {
				NSError *fe = err ?: [NSError errorWithDomain:NSURLErrorDomain
				                                         code:NSURLErrorUnknown
				                                     userInfo:nil];
				ws_observe_failure(self, fe);
				[c URLProtocol:self didFailWithError:fe];
				return;
			}
			[c URLProtocol:self didReceiveResponse:resp cacheStoragePolicy:NSURLCacheStorageNotAllowed];
			if (data.length > 0) {
				[c URLProtocol:self didLoadData:data];
			}
			[c URLProtocolDidFinishLoading:self];
		}
	}];
	@synchronized(self) {
		if (__atomic_load_n(&_cancelled, __ATOMIC_ACQUIRE) != 0) {
			[ft cancel];
			return;
		}
		_fallbackTask = ft;
	}
	[ft resume];
}

- (void)startLoading
{
	NSURLRequest *req = self.request;
	NSURL *origURL = req.URL;
	NSString *urlStr = origURL.absoluteString;
	NSString *baseStr = ws_anisette_configured_url();
	if (origURL == nil || urlStr == nil || baseStr == nil || !ws_anisette_is_loopback_url(baseStr.UTF8String)) {
		[self ws_runDirectFallback:req body:nil];
		return;
	}
	NSString *trimmed = [baseStr hasSuffix:@"/"] ? [baseStr substringToIndex:baseStr.length - 1] : baseStr;
	NSURL *proxyURL = [NSURL URLWithString:[trimmed stringByAppendingString:@"/v1/gsa_proxy"]];
	if (proxyURL == nil) {
		[self ws_runDirectFallback:req body:nil];
		return;
	}
	if (ws_gsa_request_exceeds_proxy_cap(req)) {
		[self ws_runDirectFallback:req body:nil];
		return;
	}

	wo_input obs = { WO_UNKNOWN, '?', '?', '?' };
	NSData *reqBody = ws_gsa_read_request_body(req, &obs);
	if (reqBody.length > 96000u) {
		if (g_is_akd) ws_observe_local(self, nil, nil, obs);
		[self ws_runDirectFallback:req body:reqBody];
		return;
	}
	NSMutableDictionary<NSString *, NSString *> *hdrs = [NSMutableDictionary dictionary];
	NSDictionary<NSString *, NSString *> *allHdrs = req.allHTTPHeaderFields;
	bool hasCookieHdr = false;
	for (id k in allHdrs) {
		if (![k isKindOfClass:[NSString class]]) continue;
		id v = allHdrs[k];
		if ([v isKindOfClass:[NSString class]]) {
			hdrs[(NSString *)k] = (NSString *)v;
			if ([(NSString *)k caseInsensitiveCompare:@"Cookie"] == NSOrderedSame) {
				hasCookieHdr = true;
			}
		}
	}
	if (!hasCookieHdr && req.HTTPShouldHandleCookies && !g_is_webkit_auth_proc) {
		NSArray<NSHTTPCookie *> *cookies = [[NSHTTPCookieStorage sharedHTTPCookieStorage] cookiesForURL:origURL];
		if (cookies.count > 0) {
			NSDictionary<NSString *, NSString *> *cHdrs = [NSHTTPCookie requestHeaderFieldsWithCookies:cookies];
			NSString *cVal = cHdrs[@"Cookie"];
			if (cVal.length > 0) {
				hdrs[@"Cookie"] = cVal;
			}
		}
	}
	NSString *method = req.HTTPMethod.length > 0 ? req.HTTPMethod : @"GET";
	if ([method isEqualToString:@"POST"] && reqBody.length > 0 &&
	    [urlStr rangeOfString:@"GsService2"].location != NSNotFound &&
	    [urlStr rangeOfString:@"/lookup" options:NSCaseInsensitiveSearch].location == NSNotFound &&
	    !g_is_webkit_auth_proc) {
		/* Align both HTTP headers AND Request.cpd from one atomic Anisette snapshot
		 * so X-Apple-I-MD / X-Mme-Device-Id / X-MMe-Client-Info never diverge on the wire. */
		NSDictionary *aniHdrs = ws_fetch_anisette_headers_ex(true);
		if (aniHdrs != nil) {
			id gsaCi = aniHdrs[@"X-Waffle-GSA-Client-Info"];
			id gsaDevId = aniHdrs[@"X-Waffle-GSA-Device-Id"];
			if (ws_nonempty_str(gsaCi) && ws_nonempty_str(gsaDevId)) {
				ws_dict_set_key_ci(hdrs, @"X-MMe-Client-Info", (NSString *)gsaCi);
				ws_dict_set_key_ci(hdrs, @"X-Mme-Device-Id", (NSString *)gsaDevId);
				if (ws_dict_get_key_ci(hdrs, @"X-Apple-I-Provisioning-Device-Id") != nil) {
					ws_dict_set_key_ci(hdrs, @"X-Apple-I-Provisioning-Device-Id", (NSString *)gsaDevId);
				}
				static NSString *const kWireAniKeys[] = {
					@"X-Apple-I-MD", @"X-Apple-I-MD-M",
					@"X-Apple-I-MD-RINFO", @"X-Apple-I-MD-LU",
					@"X-Apple-I-SRL-NO",
					@"X-Apple-I-Client-Time",
				};
				for (size_t i = 0u; i < sizeof(kWireAniKeys) / sizeof(kWireAniKeys[0]); i++) {
					id v = aniHdrs[kWireAniKeys[i]];
					if (ws_nonempty_str(v)) {
						ws_dict_set_key_ci(hdrs, kWireAniKeys[i], (NSString *)v);
					}
				}
				ws_dict_remove_key_ci(hdrs, @"X-MMe-Nas-E");
			}
			reqBody = ws_align_gsa_plist_body(reqBody, aniHdrs, &obs);
		}
	}
	NSString *bodyB64 = reqBody.length > 0 ? [reqBody base64EncodedStringWithOptions:0] : @"";
	NSDictionary *payload = @{
		@"method": method,
		@"url": urlStr,
		@"headers": hdrs,
		@"body_b64": bodyB64 != nil ? bodyB64 : @"",
	};
	NSData *jsonPayload = [NSJSONSerialization dataWithJSONObject:payload options:0 error:nil];
	if (jsonPayload == nil || jsonPayload.length == 0 || jsonPayload.length > 130000u) {
		if (g_is_akd) ws_observe_local(self, nil, nil, obs);
		[self ws_runDirectFallback:req body:reqBody];
		return;
	}

	NSMutableURLRequest *pReq = [NSMutableURLRequest requestWithURL:proxyURL];
	pReq.HTTPMethod = @"POST";
	pReq.HTTPBody = jsonPayload;
	pReq.timeoutInterval = 30.0;
	[pReq setValue:@"application/json" forHTTPHeaderField:@"Content-Type"];
	[pReq setValue:@"application/json" forHTTPHeaderField:@"Accept"];
	[NSURLProtocol setProperty:@YES forKey:@"WSGsaProxyHandled" inRequest:pReq];

	int64_t startMs = ws_monotonic_ms();
	char safePath[96];
	ws_format_safe_url_path(urlStr.UTF8String, safePath, sizeof(safePath));
	NSString *safePathNS = [NSString stringWithUTF8String:safePath];

	NSURLSessionDataTask *pt = [ws_gsa_proxy_session() dataTaskWithRequest:pReq
	    completionHandler:^(NSData *body, NSURLResponse *resp, NSError *err) {
		@synchronized(self) {
			self->_proxyTask = nil;
			if (__atomic_load_n(&self->_cancelled, __ATOMIC_ACQUIRE) != 0) return;
		}
		if (g_is_akd && [method isEqualToString:@"POST"] &&
		    [urlStr rangeOfString:@"GsService2"].location != NSNotFound) {
			ws_observe_local(self, resp, err, obs);
		}
		long proxyHttp = [resp isKindOfClass:[NSHTTPURLResponse class]]
		    ? (long)[(NSHTTPURLResponse *)resp statusCode] : 0L;
		if (err == nil && proxyHttp == 200L && body.length > 0) {
			id parsed = [NSJSONSerialization JSONObjectWithData:body options:0 error:nil];
			if ([parsed isKindOfClass:[NSDictionary class]]) {
				NSDictionary *d = (NSDictionary *)parsed;
				id stObj = d[@"status"];
				id hdrObj = d[@"headers"];
				id b64Obj = d[@"body_b64"];
				if ([stObj isKindOfClass:[NSNumber class]]) {
					NSInteger upSt = [(NSNumber *)stObj integerValue];
					if (upSt >= 100 && upSt <= 599) {
						/* If Apple/Akamai WAF rejects a non-GrandSlam GET through the TLS 1.2
						 * HTTP/1.1 proxy (503/403), retry directly over native TLS 1.3 / HTTP/2. */
						if ((upSt == 503 || upSt == 403) &&
						    [method isEqualToString:@"GET"] &&
						    [urlStr rangeOfString:@"/grandslam/" options:NSCaseInsensitiveSearch].location == NSNotFound) {
							char fbuf[224];
							snprintf(fbuf, sizeof(fbuf),
							    "waffle_store26(%s): gsa_proxy waf_retry_direct path=%s http=%ld\n",
							    g_prog, safePathNS != nil ? safePathNS.UTF8String : "gsa", (long)upSt);
							ws_log(fbuf);
							[self ws_runDirectFallback:req body:reqBody];
							return;
						}
						ws_cb_ok(&g_gsa_proxy_cb_mu, &g_gsa_proxy_cb);
						NSMutableDictionary<NSString *, NSString *> *respHdrs =
						    [hdrObj isKindOfClass:[NSDictionary class]]
						    ? [(NSDictionary *)hdrObj mutableCopy]
						    : [NSMutableDictionary dictionary];
						id setCookiesObj = d[@"set_cookies"];
						if ([setCookiesObj isKindOfClass:[NSArray class]]) {
							NSMutableArray<NSString *> *cookieLines = [NSMutableArray array];
							for (id scObj in (NSArray *)setCookiesObj) {
								if (![scObj isKindOfClass:[NSString class]] || [(NSString *)scObj length] == 0) continue;
								[cookieLines addObject:(NSString *)scObj];
								if (req.HTTPShouldHandleCookies && !g_is_webkit_auth_proc) {
									NSArray<NSHTTPCookie *> *parsedCookies = [NSHTTPCookie
									    cookiesWithResponseHeaderFields:@{ @"Set-Cookie": (NSString *)scObj }
									                             forURL:origURL];
									if (parsedCookies.count > 0) {
										[[NSHTTPCookieStorage sharedHTTPCookieStorage] setCookies:parsedCookies
										                                                   forURL:origURL
										                                          mainDocumentURL:req.mainDocumentURL];
									}
								}
							}
							if (cookieLines.count > 0) {
								respHdrs[@"Set-Cookie"] = [cookieLines componentsJoinedByString:@", "];
							}
						}
						NSData *upData = ([b64Obj isKindOfClass:[NSString class]] && [(NSString *)b64Obj length] > 0)
						    ? [[NSData alloc] initWithBase64EncodedString:(NSString *)b64Obj
						                                          options:NSDataBase64DecodingIgnoreUnknownCharacters]
						    : [NSData data];
						if (upData == nil) upData = [NSData data];
						if (upSt != 204 && upSt != 304 && ![method isEqualToString:@"HEAD"]) {
							bool hasCL = false;
							for (NSString *hk in respHdrs) {
								if ([hk caseInsensitiveCompare:@"Content-Length"] == NSOrderedSame) {
									hasCL = true;
									break;
								}
							}
							if (!hasCL) {
								respHdrs[@"Content-Length"] = @(upData.length).stringValue;
							}
						}
						NSHTTPURLResponse *httpResp = [[NSHTTPURLResponse alloc]
						    initWithURL:origURL
						     statusCode:upSt
						    HTTPVersion:@"HTTP/1.1"
						   headerFields:respHdrs];
						if (__atomic_fetch_add(&g_gsa_proxy_log_cnt, 1u, __ATOMIC_RELAXED) < 24u) {
							long long ms = (long long)(ws_monotonic_ms() - startMs);
							char lbuf[224];
							snprintf(lbuf, sizeof(lbuf),
							    "waffle_store26(%s): gsa_proxy ok path=%s http=%ld bytes=%lu ms=%lld\n",
							    g_prog,
							    safePathNS != nil ? safePathNS.UTF8String : "gsa",
							    (long)upSt, (unsigned long)upData.length, ms);
							ws_log(lbuf);
						}
						if (upSt == 301 || upSt == 302 || upSt == 303 || upSt == 307 || upSt == 308) {
							NSString *loc = [httpResp valueForHTTPHeaderField:@"Location"];
							NSURL *redirURL = loc.length > 0 ? [NSURL URLWithString:loc relativeToURL:origURL].absoluteURL : nil;
							if (redirURL != nil &&
							    ([redirURL.scheme caseInsensitiveCompare:@"https"] == NSOrderedSame ||
							     [redirURL.scheme caseInsensitiveCompare:@"http"] == NSOrderedSame)) {
								NSMutableURLRequest *redirReq = [req mutableCopy];
								redirReq.URL = redirURL;
								[NSURLProtocol removePropertyForKey:@"WSGsaProxyHandled" inRequest:redirReq];
								if (upSt == 303 ||
								    ((upSt == 301 || upSt == 302) && [method isEqualToString:@"POST"])) {
									redirReq.HTTPMethod = @"GET";
									redirReq.HTTPBody = nil;
									redirReq.HTTPBodyStream = nil;
									[redirReq setValue:nil forHTTPHeaderField:@"Content-Length"];
									[redirReq setValue:nil forHTTPHeaderField:@"Content-Type"];
								}
								@synchronized(self) {
									if (__atomic_load_n(&self->_cancelled, __ATOMIC_ACQUIRE) != 0) return;
									id<NSURLProtocolClient> c = self.client;
									if (c == nil) return;
									[c URLProtocol:self wasRedirectedToRequest:redirReq redirectResponse:httpResp];
								}
								return;
							}
						}
						@synchronized(self) {
							if (__atomic_load_n(&self->_cancelled, __ATOMIC_ACQUIRE) != 0) return;
							id<NSURLProtocolClient> c = self.client;
							if (c == nil) return;
							[c URLProtocol:self didReceiveResponse:httpResp cacheStoragePolicy:NSURLCacheStorageNotAllowed];
							if (upData.length > 0) {
								[c URLProtocol:self didLoadData:upData];
							}
							[c URLProtocolDidFinishLoading:self];
						}
						return;
					}
				}
			}
		}
		if (proxyHttp == 0L || proxyHttp == 404L || proxyHttp == 503L) {
			ws_cb_fail(&g_gsa_proxy_cb_mu, &g_gsa_proxy_cb, 10000LL, 60000LL);
		}
		if (__atomic_fetch_add(&g_gsa_proxy_fb_log_cnt, 1u, __ATOMIC_RELAXED) < 8u) {
			long long ms = (long long)(ws_monotonic_ms() - startMs);
			char lbuf[224];
			snprintf(lbuf, sizeof(lbuf),
			    "waffle_store26(%s): pid=%d gsa_proxy fallback direct path=%s proxy_http=%ld ms=%lld\n",
			    g_prog, (int)getpid(), safePathNS != nil ? safePathNS.UTF8String : "gsa", proxyHttp, ms);
			ws_log(lbuf);
		}
		[self ws_runDirectFallback:req body:reqBody];
	}];

	@synchronized(self) {
		if (__atomic_load_n(&_cancelled, __ATOMIC_ACQUIRE) != 0) {
			[pt cancel];
			return;
		}
		_proxyTask = pt;
	}
	[pt resume];
}

@end

static NSArray *
ws_prepend_gsa_proxy_class(NSArray *existing)
{
	Class protoCls = [WSGsaProxyURLProtocol class];
	if (existing != nil && [existing containsObject:protoCls]) {
		return existing;
	}
	NSMutableArray<Class> *list = [NSMutableArray arrayWithCapacity:(existing != nil ? existing.count : 0u) + 1u];
	[list addObject:protoCls];
	if (existing != nil) {
		[list addObjectsFromArray:existing];
	}
	return list;
}

static void
ws_attach_gsa_proxy_protocol(id cfg)
{
	if (!g_is_auth_proxy_proc || cfg == nil || ![cfg isKindOfClass:[NSURLSessionConfiguration class]]) {
		return;
	}
	NSURLSessionConfiguration *sc = (NSURLSessionConfiguration *)cfg;
	NSArray<Class> *existing = sc.protocolClasses;
	NSArray<Class> *next = ws_prepend_gsa_proxy_class(existing);
	if (next != existing) {
		t_in_set_protocol_classes++;
		sc.protocolClasses = next;
		t_in_set_protocol_classes--;
	}
}

static void
ws_configure_akd_session_config(id cfg)
{
	if (!g_is_auth_proxy_proc || cfg == nil) return;
	if ([cfg respondsToSelector:@selector(setWaitsForConnectivity:)]) {
		((void (*)(id, SEL, BOOL))objc_msgSend)(cfg, @selector(setWaitsForConnectivity:), NO);
	}
	ws_attach_gsa_proxy_protocol(cfg);
}

static NSData *(*orig_ak_public_aps_token)(id, SEL);
static _Thread_local int t_in_ak_aps_probe = 0;

static NSData *
hook_ak_public_aps_token(id self, SEL cmd)
{
	__typeof__(orig_ak_public_aps_token) orig = WS_LOAD_ORIG(orig_ak_public_aps_token);
	if (t_in_ak_aps_probe > 0 || self == nil) {
		return orig ? orig(self, cmd) : nil;
	}
	Class cls = object_getClass(self);
	Ivar q_ivar = cls != Nil ? class_getInstanceVariable(cls, "_pushServiceQueue") : NULL;
	Ivar conn_ivar = cls != Nil ? class_getInstanceVariable(cls, "_apsConnection") : NULL;
	if (q_ivar == NULL || conn_ivar == NULL ||
	    ivar_getOffset(q_ivar) <= 0 || ivar_getOffset(conn_ivar) <= 0) {
		return orig ? orig(self, cmd) : nil;
	}
	id q_obj = object_getIvar(self, q_ivar);
	if (q_obj == nil) {
		return orig ? orig(self, cmd) : nil;
	}
	dispatch_queue_t q = (dispatch_queue_t)q_obj;
	__block bool has_conn = false;
	__block bool has_tok = false;
	SEL pub_sel = sel_registerName("publicToken");

	t_in_ak_aps_probe++;
	const char *cur_lbl = dispatch_queue_get_label(DISPATCH_CURRENT_QUEUE_LABEL);
	const char *q_lbl = dispatch_queue_get_label(q);
	if (cur_lbl != NULL && q_lbl != NULL && q_lbl[0] != '\0' && strcmp(cur_lbl, q_lbl) == 0) {
		id conn = object_getIvar(self, conn_ivar);
		has_conn = (conn != nil);
		if (conn != nil && [conn respondsToSelector:pub_sel]) {
			NSData *tok = ((NSData *(*)(id, SEL))objc_msgSend)(conn, pub_sel);
			has_tok = (tok != nil);
		}
	} else {
		dispatch_sync(q, ^{
			id conn = object_getIvar(self, conn_ivar);
			has_conn = (conn != nil);
			if (conn != nil && [conn respondsToSelector:pub_sel]) {
				NSData *tok = ((NSData *(*)(id, SEL))objc_msgSend)(conn, pub_sel);
				has_tok = (tok != nil);
			}
		});
	}
	t_in_ak_aps_probe--;

	if (has_conn && has_tok) {
		return orig ? orig(self, cmd) : nil;
	}
	return nil;
}

static BOOL (*orig_ak_should_process_push)(id, SEL, id, id);
static BOOL
hook_ak_should_process_push(id self, SEL cmd, id message, id account)
{
	if (g_is_akd && message != nil && ws_anisette_configured_url() != nil) {
		SEL cmd_sel = sel_registerName("command");
		if ([message respondsToSelector:cmd_sel]) {
			uint64_t pushCmd = ((NSUInteger (*)(id, SEL))objc_msgSend)(message, cmd_sel);
			/* Command 100 (AKPushMessageCommandShowLoginCode) requires SEP adid OTP */
			if (pushCmd == 100ULL) {
				return NO;
			}
		}
	}
	__typeof__(orig_ak_should_process_push) orig = WS_LOAD_ORIG(orig_ak_should_process_push);
	return orig ? orig(self, cmd, message, account) : NO;
}

/* ---- AppleAccount Hooks (Preferences / appleaccountd / accountsd) ---- */

static NSDictionary *(*orig_aa_dev_prov_info)(id, SEL);
static NSDictionary *
hook_aa_dev_prov_info(id self, SEL cmd)
{
	__typeof__(orig_aa_dev_prov_info) orig = WS_LOAD_ORIG(orig_aa_dev_prov_info);
	if (ws_anisette_configured_url() == nil) {
		return orig ? orig(self, cmd) : nil;
	}
	Class cls = object_getClass(self);
	Ivar dsid_ivar = cls != Nil ? class_getInstanceVariable(cls, "_dsid") : NULL;
	if (dsid_ivar != NULL && ivar_getOffset(dsid_ivar) > 0 && object_getIvar(self, dsid_ivar) == nil) {
		return nil;
	}
	NSDictionary *hdrs = ws_fetch_anisette_headers();
	NSString *mid = ws_nonempty_str(hdrs[@"X-Apple-I-MD-M"]) ? hdrs[@"X-Apple-I-MD-M"] : nil;
	NSString *otp = ws_nonempty_str(hdrs[@"X-Apple-I-MD"]) ? hdrs[@"X-Apple-I-MD"] : nil;
	if (mid != nil && otp != nil) {
		return @{ @"mid_data": mid, @"otp_data": otp };
	}
	return orig ? orig(self, cmd) : nil;
}

/*
 * Loopback NAC signer bridge (/private/var/waffle_anisetted/nac_signer.conf,
 * fallback /private/var/waffle_nacd/nac_signer.conf). Must be root-owned,
 * non-group/world-writable (e.g. 0644 root:wheel so mobile Preferences can read).
 * Supported lines:
 *   endpoint=127.0.0.1:<port>
 *   nonce=<8..128 safe ASCII [0-9A-Za-z._-]>
 *   diag=0|1|on|off|true|false
 *   enabled=0|1|on|off|true|false
 * Or single-line shorthand: "127.0.0.1:<port> <nonce>"
 */
#define WS_NAC_SIGNER_CONF_PATH          "/private/var/waffle_anisetted/nac_signer.conf"
#define WS_NAC_SIGNER_CONF_FALLBACK_PATH "/private/var/waffle_nacd/nac_signer.conf"
#define WS_NAC_SIGNER_CONF_MAX_BYTES     512LL
#define WS_NAC_SIGNER_CONF_CACHE_MS      5000LL
#define WS_NAC_SIGNER_NONCE_MIN_LEN      8u
#define WS_NAC_SIGNER_NONCE_MAX_LEN      128u
#define WS_NAC_SIGNER_MAX_BODY_BYTES     (1024u * 1024u)
#define WS_NAC_SIGNER_MAX_REPLY_BYTES    65536u

typedef struct {
	bool bridge_enabled;
	bool diag_enabled;
	uint16_t port;
	char nonce[WS_NAC_SIGNER_NONCE_MAX_LEN + 1u];
} ws_nac_signer_conf_t;

static pthread_mutex_t g_nac_conf_mu = PTHREAD_MUTEX_INITIALIZER;
static int64_t g_nac_conf_cached_at_ms = 0LL;
static ws_nac_signer_conf_t g_nac_conf_cache;
static pthread_mutex_t g_nac_cb_mu = PTHREAD_MUTEX_INITIALIZER;
static int64_t g_nac_cb_open_until_ms = 0LL;
static uint32_t g_nac_cb_fail_streak = 0u;
static volatile uint64_t g_nac_req_seq = 0ULL;
static volatile uint32_t g_nac_diag_log_cnt = 0u;

static inline bool
ws_proc_wants_nac_signer_hooks(void)
{
	return g_is_preferences || g_is_appleaccountd || g_is_accountsd || g_is_ind;
}

static bool
ws_nac_conf_validate_stat(mode_t st_mode, uid_t st_uid, off_t st_size)
{
	if (!S_ISREG(st_mode)) return false;
	if (st_uid != 0u) return false;
	if ((st_mode & (S_IWGRP | S_IWOTH)) != 0u) return false;
	if (st_size <= 0 || (int64_t)st_size > WS_NAC_SIGNER_CONF_MAX_BYTES) return false;
	return true;
}

static bool
ws_nac_parse_loopback_endpoint(const char *val, size_t len, uint16_t *port_out)
{
	static const char k_lo[] = "127.0.0.1:";
	const size_t k_lo_len = sizeof(k_lo) - 1u;
	if (port_out != NULL) *port_out = 0u;
	if (val == NULL || port_out == NULL || len <= k_lo_len || len > k_lo_len + 5u) {
		return false;
	}
	if (memcmp(val, k_lo, k_lo_len) != 0) return false;
	uint32_t port = 0u;
	for (size_t i = k_lo_len; i < len; i++) {
		unsigned char c = (unsigned char)val[i];
		if (c < '0' || c > '9') return false;
		port = port * 10u + (uint32_t)(c - '0');
		if (port > 65535u) return false;
	}
	if (port == 0u || port > 65535u) return false;
	*port_out = (uint16_t)port;
	return true;
}

static bool
ws_nac_validate_nonce(const char *val, size_t len, char *out, size_t cap)
{
	if (out != NULL && cap > 0u) out[0] = '\0';
	if (val == NULL || out == NULL || cap <= WS_NAC_SIGNER_NONCE_MAX_LEN) return false;
	if (len < WS_NAC_SIGNER_NONCE_MIN_LEN || len > WS_NAC_SIGNER_NONCE_MAX_LEN) return false;
	for (size_t i = 0u; i < len; i++) {
		unsigned char c = (unsigned char)val[i];
		bool ok = (c >= '0' && c <= '9') ||
		    (c >= 'a' && c <= 'z') ||
		    (c >= 'A' && c <= 'Z') ||
		    c == '-' || c == '_' || c == '.';
		if (!ok) {
			out[0] = '\0';
			return false;
		}
		out[i] = (char)c;
	}
	out[len] = '\0';
	return true;
}

static bool
ws_nac_parse_bool_tok(const char *val, size_t len, bool *out_val)
{
	if (val == NULL || out_val == NULL || len == 0u || len > 5u) return false;
	if (len == 1u && val[0] == '1') { *out_val = true; return true; }
	if (len == 1u && val[0] == '0') { *out_val = false; return true; }
	char lo[8];
	for (size_t i = 0u; i < len; i++) {
		lo[i] = (char)ws_ascii_tolower((unsigned char)val[i]);
	}
	lo[len] = '\0';
	if (strcmp(lo, "on") == 0 || strcmp(lo, "true") == 0 || strcmp(lo, "yes") == 0) {
		*out_val = true;
		return true;
	}
	if (strcmp(lo, "off") == 0 || strcmp(lo, "false") == 0 || strcmp(lo, "no") == 0) {
		*out_val = false;
		return true;
	}
	return false;
}

static bool
ws_nac_signer_parse_conf(const char *raw, size_t raw_len, ws_nac_signer_conf_t *out)
{
	if (out == NULL) return false;
	memset(out, 0, sizeof(*out));
	if (raw == NULL || raw_len == 0u || raw_len > (size_t)WS_NAC_SIGNER_CONF_MAX_BYTES) {
		return false;
	}
	bool has_endpoint = false;
	bool has_nonce = false;
	bool explicitly_disabled = false;
	bool invalid_bridge_field = false;
	uint16_t parsed_port = 0u;
	char parsed_nonce[WS_NAC_SIGNER_NONCE_MAX_LEN + 1u];
	parsed_nonce[0] = '\0';

	size_t pos = 0u;
	while (pos < raw_len) {
		size_t line_start = pos;
		while (pos < raw_len && raw[pos] != '\n') {
			if (raw[pos] == '\0') {
				memset(out, 0, sizeof(*out));
				return false;
			}
			pos++;
		}
		size_t line_end = pos;
		if (pos < raw_len && raw[pos] == '\n') pos++;
		if (line_end > line_start && raw[line_end - 1u] == '\r') line_end--;
		while (line_start < line_end && (raw[line_start] == ' ' || raw[line_start] == '\t')) line_start++;
		while (line_end > line_start && (raw[line_end - 1u] == ' ' || raw[line_end - 1u] == '\t')) line_end--;
		if (line_start >= line_end || raw[line_start] == '#') continue;

		const char *line = raw + line_start;
		size_t llen = line_end - line_start;
		const char *eq = (const char *)memchr(line, '=', llen);
		if (eq != NULL) {
			size_t klen = (size_t)(eq - line);
			while (klen > 0u && (line[klen - 1u] == ' ' || line[klen - 1u] == '\t')) klen--;
			const char *val = eq + 1;
			size_t vlen = llen - (size_t)(val - line);
			while (vlen > 0u && (*val == ' ' || *val == '\t')) { val++; vlen--; }
			while (vlen > 0u && (val[vlen - 1u] == ' ' || val[vlen - 1u] == '\t')) vlen--;
			if (klen == 8u && memcmp(line, "endpoint", 8u) == 0) {
				if (ws_nac_parse_loopback_endpoint(val, vlen, &parsed_port)) {
					has_endpoint = true;
				} else {
					invalid_bridge_field = true;
				}
			} else if (klen == 5u && memcmp(line, "nonce", 5u) == 0) {
				if (ws_nac_validate_nonce(val, vlen, parsed_nonce, sizeof(parsed_nonce))) {
					has_nonce = true;
				} else {
					invalid_bridge_field = true;
				}
			} else if (klen == 4u && memcmp(line, "diag", 4u) == 0) {
				bool dv = false;
				if (ws_nac_parse_bool_tok(val, vlen, &dv)) out->diag_enabled = dv;
			} else if (klen == 7u && memcmp(line, "enabled", 7u) == 0) {
				bool ev = false;
				if (ws_nac_parse_bool_tok(val, vlen, &ev)) {
					if (!ev) explicitly_disabled = true;
				} else {
					invalid_bridge_field = true;
				}
			}
		} else {
			size_t sp = 0u;
			while (sp < llen && line[sp] != ' ' && line[sp] != '\t') sp++;
			if (sp == 0u || sp >= llen) {
				bool ev = false;
				if (ws_nac_parse_bool_tok(line, llen, &ev) && !ev) {
					explicitly_disabled = true;
				} else {
					invalid_bridge_field = true;
				}
				continue;
			}
			size_t nstart = sp;
			while (nstart < llen && (line[nstart] == ' ' || line[nstart] == '\t')) nstart++;
			if (ws_nac_parse_loopback_endpoint(line, sp, &parsed_port) &&
			    ws_nac_validate_nonce(line + nstart, llen - nstart, parsed_nonce, sizeof(parsed_nonce))) {
				has_endpoint = true;
				has_nonce = true;
			} else {
				invalid_bridge_field = true;
			}
		}
	}

	if (!explicitly_disabled && !invalid_bridge_field && has_endpoint && has_nonce) {
		out->bridge_enabled = true;
		out->port = parsed_port;
		memcpy(out->nonce, parsed_nonce, strlen(parsed_nonce) + 1u);
	}
	return out->bridge_enabled || out->diag_enabled;
}

static void
ws_read_cached_nac_conf(ws_nac_signer_conf_t *out)
{
	if (out == NULL) return;
	memset(out, 0, sizeof(*out));
	int64_t now_ms = ws_monotonic_ms();
	pthread_mutex_lock(&g_nac_conf_mu);
	if (g_nac_conf_cached_at_ms > 0LL && now_ms >= g_nac_conf_cached_at_ms &&
	    (now_ms - g_nac_conf_cached_at_ms) < WS_NAC_SIGNER_CONF_CACHE_MS) {
		*out = g_nac_conf_cache;
		pthread_mutex_unlock(&g_nac_conf_mu);
		return;
	}
	pthread_mutex_unlock(&g_nac_conf_mu);

	ws_nac_signer_conf_t parsed;
	memset(&parsed, 0, sizeof(parsed));
	int fd = ws_open_retry(WS_NAC_SIGNER_CONF_PATH, O_RDONLY | O_NOFOLLOW | O_NONBLOCK | O_CLOEXEC, 0);
	if (fd < 0) {
		fd = ws_open_retry(WS_NAC_SIGNER_CONF_FALLBACK_PATH, O_RDONLY | O_NOFOLLOW | O_NONBLOCK | O_CLOEXEC, 0);
	}
	if (fd >= 0) {
		struct stat st;
		if (fstat(fd, &st) == 0 &&
		    ws_nac_conf_validate_stat(st.st_mode, st.st_uid, st.st_size)) {
			char raw[WS_NAC_SIGNER_CONF_MAX_BYTES + 1];
			ssize_t n;
			do {
				n = read(fd, raw, (size_t)WS_NAC_SIGNER_CONF_MAX_BYTES);
			} while (n < 0 && errno == EINTR);
			if (n > 0) {
				raw[n] = '\0';
				(void)ws_nac_signer_parse_conf(raw, (size_t)n, &parsed);
			}
		}
		close(fd);
	}

	pthread_mutex_lock(&g_nac_conf_mu);
	g_nac_conf_cached_at_ms = now_ms;
	g_nac_conf_cache = parsed;
	*out = parsed;
	pthread_mutex_unlock(&g_nac_conf_mu);
}

static bool
ws_nac_cb_is_open(void)
{
	int64_t now_ms = ws_monotonic_ms();
	pthread_mutex_lock(&g_nac_cb_mu);
	bool open = (g_nac_cb_open_until_ms > 0LL && now_ms < g_nac_cb_open_until_ms);
	pthread_mutex_unlock(&g_nac_cb_mu);
	return open;
}

static void
ws_nac_cb_ok(void)
{
	pthread_mutex_lock(&g_nac_cb_mu);
	g_nac_cb_fail_streak = 0u;
	g_nac_cb_open_until_ms = 0LL;
	pthread_mutex_unlock(&g_nac_cb_mu);
}

static void
ws_nac_cb_fail(void)
{
	int64_t now_ms = ws_monotonic_ms();
	pthread_mutex_lock(&g_nac_cb_mu);
	if (g_nac_cb_fail_streak < 8u) g_nac_cb_fail_streak++;
	unsigned shift = (g_nac_cb_fail_streak > 0u) ? (g_nac_cb_fail_streak - 1u) : 0u;
	if (shift > 3u) shift = 3u;
	int64_t backoff_ms = 2000LL << shift;
	if (backoff_ms > 15000LL) backoff_ms = 15000LL;
	g_nac_cb_open_until_ms = now_ms + backoff_ms;
	pthread_mutex_unlock(&g_nac_cb_mu);
}

static bool
ws_nac_read_all(int fd, void *buf, size_t len)
{
	uint8_t *p = (uint8_t *)buf;
	size_t off = 0u;
	while (off < len) {
		ssize_t nr = read(fd, p + off, len - off);
		if (nr < 0 && errno == EINTR) continue;
		if (nr <= 0) return false;
		off += (size_t)nr;
	}
	return true;
}

static bool
ws_nac_write_all(int fd, const void *buf, size_t len)
{
	const uint8_t *p = (const uint8_t *)buf;
	size_t off = 0u;
	while (off < len) {
		ssize_t nw = write(fd, p + off, len - off);
		if (nw < 0 && errno == EINTR) continue;
		if (nw <= 0) return false;
		off += (size_t)nw;
	}
	return true;
}

static NSData *
ws_nac_bridge_sign(const ws_nac_signer_conf_t *conf, NSData *body)
{
	if (conf == NULL || !conf->bridge_enabled || conf->port == 0u || conf->nonce[0] == '\0' ||
	    body == nil || body.length == 0u || body.length > WS_NAC_SIGNER_MAX_BODY_BYTES) {
		return nil;
	}
	int fd = socket(AF_INET, SOCK_STREAM, 0);
	if (fd < 0) return nil;
	int one = 1;
	(void)setsockopt(fd, SOL_SOCKET, SO_NOSIGPIPE, &one, sizeof(one));
	int flags = fcntl(fd, F_GETFL, 0);
	if (flags < 0 || fcntl(fd, F_SETFL, flags | O_NONBLOCK) != 0) {
		close(fd);
		return nil;
	}

	struct sockaddr_in addr;
	memset(&addr, 0, sizeof(addr));
	addr.sin_len = sizeof(addr);
	addr.sin_family = AF_INET;
	addr.sin_port = htons(conf->port);
	addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);

	int rc = connect(fd, (struct sockaddr *)&addr, sizeof(addr));
	if (rc != 0) {
		if (errno != EINPROGRESS) {
			close(fd);
			return nil;
		}
		struct pollfd pfd;
		pfd.fd = fd;
		pfd.events = POLLOUT;
		pfd.revents = 0;
		int pr;
		do {
			pr = poll(&pfd, 1, 2000);
		} while (pr < 0 && errno == EINTR);
		int so_err = 0;
		socklen_t so_len = sizeof(so_err);
		if (pr <= 0 || getsockopt(fd, SOL_SOCKET, SO_ERROR, &so_err, &so_len) != 0 || so_err != 0) {
			close(fd);
			return nil;
		}
	}
	if (fcntl(fd, F_SETFL, flags) != 0) {
		close(fd);
		return nil;
	}
	struct timeval snd_tv = { 5, 0 };
	struct timeval rcv_tv = { 45, 0 };
	(void)setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &snd_tv, sizeof(snd_tv));
	(void)setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &rcv_tv, sizeof(rcv_tv));

	uint64_t req_id = __atomic_add_fetch(&g_nac_req_seq, 1ULL, __ATOMIC_RELAXED);
	NSString *nonceStr = [NSString stringWithUTF8String:conf->nonce];
	NSString *bodyEnc = [body base64EncodedStringWithOptions:0];
	if (nonceStr == nil || bodyEnc == nil) {
		close(fd);
		return nil;
	}
	NSDictionary *reqObj = @{
		@"op": @"nac-sign",
		@"nonce": nonceStr,
		@"request": @(req_id),
		@"body": bodyEnc,
	};
	NSData *wireReq = [NSJSONSerialization dataWithJSONObject:reqObj options:0 error:nil];
	if (wireReq == nil || wireReq.length == 0u || wireReq.length > 1500000u) {
		close(fd);
		return nil;
	}
	uint32_t reqLenNet = htonl((uint32_t)wireReq.length);
	if (!ws_nac_write_all(fd, &reqLenNet, sizeof(reqLenNet)) ||
	    !ws_nac_write_all(fd, wireReq.bytes, wireReq.length)) {
		close(fd);
		return nil;
	}

	uint32_t repLenNet = 0u;
	if (!ws_nac_read_all(fd, &repLenNet, sizeof(repLenNet))) {
		close(fd);
		return nil;
	}
	uint32_t repLen = ntohl(repLenNet);
	if (repLen == 0u || repLen > WS_NAC_SIGNER_MAX_REPLY_BYTES) {
		close(fd);
		return nil;
	}
	NSMutableData *wireRep = [NSMutableData dataWithLength:repLen];
	if (wireRep == nil || !ws_nac_read_all(fd, wireRep.mutableBytes, repLen)) {
		close(fd);
		return nil;
	}
	close(fd);

	id parsed = [NSJSONSerialization JSONObjectWithData:wireRep options:0 error:nil];
	if (![parsed isKindOfClass:[NSDictionary class]]) return nil;
	NSDictionary *rep = (NSDictionary *)parsed;
	id repNonce = rep[@"nonce"];
	id repReq = rep[@"request"];
	id repSig = rep[@"signature"];
	if (![repNonce isKindOfClass:[NSString class]] || ![(NSString *)repNonce isEqualToString:nonceStr] ||
	    ![repReq isKindOfClass:[NSNumber class]] || [(NSNumber *)repReq unsignedLongLongValue] != req_id ||
	    ![repSig isKindOfClass:[NSString class]] || [(NSString *)repSig length] == 0u) {
		return nil;
	}
	NSData *outSig = [[NSData alloc] initWithBase64EncodedString:(NSString *)repSig options:0];
	if (outSig == nil || outSig.length == 0u || outSig.length > 16384u) return nil;
	return outSig;
}

static void (*orig_aa_absinthe_hdrs)(id, SEL, id, id, void (^)(NSDictionary *, NSError *));
static void
hook_aa_absinthe_hdrs(id self, SEL cmd, id data, id flowID, void (^completion)(NSDictionary *, NSError *))
{
	bool nac_bridge_active = false;
	if (ws_proc_wants_nac_signer_hooks()) {
		ws_nac_signer_conf_t nac_conf;
		ws_read_cached_nac_conf(&nac_conf);
		nac_bridge_active = nac_conf.bridge_enabled;
	}
	if (!nac_bridge_active && ws_anisette_configured_url() != nil && completion != nil) {
		void (^cb)(NSDictionary *, NSError *) = [completion copy];
		dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{
			cb(nil, nil);
		});
		return;
	}
	__typeof__(orig_aa_absinthe_hdrs) orig = WS_LOAD_ORIG(orig_aa_absinthe_hdrs);
	if (orig) orig(self, cmd, data, flowID, completion);
}

/* AAAbsintheSigner: loopback NAC bridge when nac_signer.conf active, else skip local Absinthe in ind */
static void (*orig_aa_absinthe_signer_sig)(id, SEL, NSData *, void (^)(NSData *, NSError *));
static void
hook_aa_absinthe_signer_sig(id self, SEL cmd, NSData *data, void (^completion)(NSData *, NSError *))
{
	__typeof__(orig_aa_absinthe_signer_sig) orig = WS_LOAD_ORIG(orig_aa_absinthe_signer_sig);
	ws_nac_signer_conf_t conf;
	memset(&conf, 0, sizeof(conf));
	if (ws_proc_wants_nac_signer_hooks()) {
		ws_read_cached_nac_conf(&conf);
	}
	size_t in_len = [data isKindOfClass:[NSData class]] ? (size_t)data.length : 0u;

	if (conf.bridge_enabled && completion != nil &&
	    [data isKindOfClass:[NSData class]] && in_len > 0u && in_len <= WS_NAC_SIGNER_MAX_BODY_BYTES &&
	    !ws_nac_cb_is_open()) {
		void (^cb)(NSData *, NSError *) = [completion copy];
		NSData *bodyCopy = [data copy];
		ws_nac_signer_conf_t confCopy = conf;
		dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{
			@autoreleasepool {
				NSData *outSig = ws_nac_bridge_sign(&confCopy, bodyCopy);
				if (outSig != nil) {
					ws_nac_cb_ok();
					if (__atomic_fetch_add(&g_nac_diag_log_cnt, 1u, __ATOMIC_RELAXED) < 16u) {
						char lbuf[192];
						snprintf(lbuf, sizeof(lbuf),
						    "waffle_store26(%s): AAAbsintheSigner bridge OK (in_len=%zu out_len=%lu)\n",
						    g_prog, in_len, (unsigned long)outSig.length);
						ws_log(lbuf);
					}
					cb(outSig, nil);
					return;
				}
				ws_nac_cb_fail();
				if (__atomic_fetch_add(&g_nac_diag_log_cnt, 1u, __ATOMIC_RELAXED) < 16u) {
					char lbuf[192];
					snprintf(lbuf, sizeof(lbuf),
					    "waffle_store26(%s): AAAbsintheSigner bridge unavailable/timeout -> orig fallback (in_len=%zu)\n",
					    g_prog, in_len);
					ws_log(lbuf);
				}
				if (orig != NULL) {
					orig(self, cmd, bodyCopy, cb);
				} else {
					cb(nil, nil);
				}
			}
		});
		return;
	}

	if (g_is_ind && !conf.bridge_enabled && ws_anisette_configured_url() != nil && completion != nil) {
		void (^cb)(NSData *, NSError *) = [completion copy];
		dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{
			cb(nil, nil);
		});
		return;
	}

	if (conf.diag_enabled && completion != nil && orig != NULL) {
		void (^saved_cb)(NSData *, NSError *) = [completion copy];
		orig(self, cmd, data, ^(NSData *sigOut, NSError *errOut) {
			if (__atomic_fetch_add(&g_nac_diag_log_cnt, 1u, __ATOMIC_RELAXED) < 16u) {
				const char *edom = (errOut != nil && errOut.domain != nil && errOut.domain.UTF8String != NULL)
				    ? errOut.domain.UTF8String : "none";
				long ecode = errOut != nil ? (long)errOut.code : 0L;
				unsigned long slen = [sigOut isKindOfClass:[NSData class]] ? (unsigned long)sigOut.length : 0UL;
				char lbuf[224];
				snprintf(lbuf, sizeof(lbuf),
				    "waffle_store26(%s): AAAbsintheSigner orig done (in_len=%zu sig_len=%lu err=%s:%ld)\n",
				    g_prog, in_len, slen, edom, ecode);
				ws_log(lbuf);
			}
			saved_cb(sigOut, errOut);
		});
		return;
	}

	if (orig) orig(self, cmd, data, completion);
}

/*
 * Settings Sign-Out & IDSSignInController 180s anti-hang hooks
 * (Preferences / appleaccountd / accountsd):
 * Avoids AAError -11/-12 or minutes-long stalls from missing backupd / Find My SEP
 * and prevents IDSSignInController from blocking Settings "Signing in..." for 180s.
 */
static void (*orig_aa_so_start)(id, SEL, id, id);
static void
hook_aa_so_start(id self, SEL cmd, id acct, id comp)
{
	char lbuf[192];
	snprintf(lbuf, sizeof(lbuf), "waffle_store26(%s): SignOut signOutAppleAccount:start\n", g_prog);
	ws_log(lbuf);
	void (^origCb)(BOOL, NSError *) = comp != nil ? [comp copy] : nil;
	void (^wrap)(BOOL, NSError *) = ^(BOOL ok, NSError *err) {
		const char *edom = (err != nil && err.domain != nil && err.domain.UTF8String != NULL)
		    ? err.domain.UTF8String : "none";
		char dbuf[224];
		snprintf(dbuf, sizeof(dbuf),
		    "waffle_store26(%s): SignOut signOutAppleAccount:done ok=%d err=%s:%ld\n",
		    g_prog, ok ? 1 : 0, edom, err != nil ? (long)err.code : 0L);
		ws_log(dbuf);
		if (origCb != nil) origCb(ok, err);
	};
	__typeof__(orig_aa_so_start) orig = WS_LOAD_ORIG(orig_aa_so_start);
	if (orig) orig(self, cmd, acct, wrap);
}

static void (*orig_aaui_completed_restore)(id, SEL, id);
static void
hook_aaui_completed_restore(id self, SEL cmd, id comp)
{
	(void)self;
	(void)cmd;
	char lbuf[160];
	snprintf(lbuf, sizeof(lbuf), "waffle_store26(%s): SignOut _completedRestoreFromiCloud -> YES\n", g_prog);
	ws_log(lbuf);
	void (^cb)(BOOL) = comp;
	if (cb != nil) cb(YES);
}

static void (*orig_aaui_conv_completed_restore)(id, SEL, id);
static void
hook_aaui_conv_completed_restore(id self, SEL cmd, id comp)
{
	(void)self;
	(void)cmd;
	char lbuf[160];
	snprintf(lbuf, sizeof(lbuf), "waffle_store26(%s): SignOut conv._completedRestoreFromiCloud -> YES\n", g_prog);
	ws_log(lbuf);
	void (^cb)(BOOL) = comp;
	if (cb != nil) cb(YES);
}

static BOOL (*orig_aaui_dls_state_known)(id, SEL);
static volatile uint32_t g_dls_known_log_cnt = 0u;
static BOOL
hook_aaui_dls_state_known(id self, SEL cmd)
{
	__typeof__(orig_aaui_dls_state_known) orig = WS_LOAD_ORIG(orig_aaui_dls_state_known);
	BOOL known = orig ? orig(self, cmd) : NO;
	if (!known && __atomic_fetch_add(&g_dls_known_log_cnt, 1u, __ATOMIC_RELAXED) < 6u) {
		char lbuf[160];
		snprintf(lbuf, sizeof(lbuf),
		    "waffle_store26(%s): AAUIDeviceLocatorService.isStateKnown orig=0 -> YES\n", g_prog);
		ws_log(lbuf);
	}
	return YES;
}

static BOOL (*orig_aaui_dls_enabled)(id, SEL);
static volatile uint32_t g_dls_en_log_cnt = 0u;
static BOOL
hook_aaui_dls_enabled(id self, SEL cmd)
{
	__typeof__(orig_aaui_dls_enabled) orig = WS_LOAD_ORIG(orig_aaui_dls_enabled);
	BOOL en = orig ? orig(self, cmd) : NO;
	if (__atomic_fetch_add(&g_dls_en_log_cnt, 1u, __ATOMIC_RELAXED) < 6u) {
		char lbuf[160];
		snprintf(lbuf, sizeof(lbuf),
		    "waffle_store26(%s): AAUIDeviceLocatorService.isEnabled orig=%d -> NO\n",
		    g_prog, en ? 1 : 0);
		ws_log(lbuf);
	}
	return NO;
}

static BOOL (*orig_aa_better_signout)(id, SEL);
static BOOL
hook_aa_better_signout(id self, SEL cmd)
{
	(void)self;
	(void)cmd;
	return NO;
}

static BOOL (*orig_aaui_signout_redesign)(id, SEL);
static BOOL
hook_aaui_signout_redesign(id self, SEL cmd)
{
	(void)self;
	(void)cmd;
	return NO;
}

static id (*orig_aaui_so_dataclass_opts)(id, SEL);
static id
hook_aaui_so_dataclass_opts(id self, SEL cmd)
{
	(void)self;
	(void)cmd;
	return @{};
}

static double (*orig_ids_signin_timeout)(id, SEL);
static double
hook_ids_signin_timeout(id self, SEL cmd)
{
	__typeof__(orig_ids_signin_timeout) orig = WS_LOAD_ORIG(orig_ids_signin_timeout);
	double val = orig ? orig(self, cmd) : 5.0;
	return (val > 5.0 || val <= 0.0) ? 5.0 : val;
}

static void (*orig_ids_signin_cred)(id, SEL, id, id, unsigned long long, BOOL, id);
static void
hook_ids_signin_cred(id self, SEL cmd, id user, id cred, unsigned long long svc, BOOL waitReg, id comp)
{
	if (waitReg) {
		char lbuf[160];
		snprintf(lbuf, sizeof(lbuf),
		    "waffle_store26(%s): IDSSignInController svc=%llu waitReg=1 -> NO\n", g_prog, svc);
		ws_log(lbuf);
	}
	__typeof__(orig_ids_signin_cred) orig = WS_LOAD_ORIG(orig_ids_signin_cred);
	if (orig) orig(self, cmd, user, cred, svc, NO, comp);
}

static void (*orig_ids_signin_user)(id, SEL, id, unsigned long long, BOOL, id);
static void
hook_ids_signin_user(id self, SEL cmd, id user, unsigned long long svc, BOOL waitReg, id comp)
{
	if (waitReg) {
		char lbuf[160];
		snprintf(lbuf, sizeof(lbuf),
		    "waffle_store26(%s): IDSSignInController(noCred) svc=%llu waitReg=1 -> NO\n", g_prog, svc);
		ws_log(lbuf);
	}
	__typeof__(orig_ids_signin_user) orig = WS_LOAD_ORIG(orig_ids_signin_user);
	if (orig) orig(self, cmd, user, svc, NO, comp);
}

static BOOL (*orig_acd_can_remove)(id, SEL, id, id, NSError *__autoreleasing *);
static BOOL
hook_acd_can_remove(id self, SEL cmd, id account, id store, NSError *__autoreleasing *error)
{
	NSError *localErr = nil;
	__typeof__(orig_acd_can_remove) orig = WS_LOAD_ORIG(orig_acd_can_remove);
	BOOL ok = orig ? orig(self, cmd, account, store, &localErr) : YES;
	if (!ok && localErr != nil) {
		const char *acctTypeC = NULL;
		if (account != nil && [account respondsToSelector:sel_registerName("accountType")]) {
			id at = ((id (*)(id, SEL))objc_msgSend)(account, sel_registerName("accountType"));
			if (at != nil && [at respondsToSelector:sel_registerName("identifier")]) {
				id ident = ((id (*)(id, SEL))objc_msgSend)(at, sel_registerName("identifier"));
				if ([ident isKindOfClass:[NSString class]]) {
					acctTypeC = [(NSString *)ident UTF8String];
				}
			}
		}
		const char *domC = (localErr.domain != nil) ? localErr.domain.UTF8String : NULL;
		long code = (long)localErr.code;
		if (acctTypeC != NULL && domC != NULL &&
		    strcmp(acctTypeC, "com.apple.account.AppleAccount") == 0 &&
		    strcmp(domC, "com.apple.accounts") == 0 && code == 17L) {
			char lbuf[192];
			snprintf(lbuf, sizeof(lbuf),
			    "waffle_store26(%s): ACDAccountNotifier.canRemoveAccount override AppleAccount ACErrorDeniedByPlugin(17) -> YES\n",
			    g_prog);
			ws_log(lbuf);
			if (error != NULL) *error = nil;
			return YES;
		}
	}
	if (error != NULL) *error = localErr;
	return ok;
}

/* Zero-PII diagnostic observers for AAResponse & AALoginAccountResponse */
static ws_aa_resp_init_media_fn_t orig_aa_resp_init_media = NULL;
static volatile uint32_t g_aa_resp_diag_cnt = 0u;

__attribute__((ns_returns_retained))
static id
hook_aa_resp_init_media(__attribute__((ns_consumed)) id self, SEL cmd,
    id httpResponse, id data, id mediaType)
{
	ws_aa_resp_init_media_fn_t orig = WS_LOAD_ORIG(orig_aa_resp_init_media);
	if (orig == NULL) return nil;
	id ret = orig(self, cmd, httpResponse, data, mediaType);
	if (ret != nil && [httpResponse isKindOfClass:[NSHTTPURLResponse class]] &&
	    __atomic_fetch_add(&g_aa_resp_diag_cnt, 1u, __ATOMIC_RELAXED) < 32u) {
		NSHTTPURLResponse *hr = (NSHTTPURLResponse *)httpResponse;
		long httpSt = (long)hr.statusCode;
		unsigned long dlen = [data isKindOfClass:[NSData class]] ? (unsigned long)[(NSData *)data length] : 0UL;
		long plistSt = -9999L;
		SEL stSel = sel_registerName("status");
		if ([ret respondsToSelector:stSel]) {
			id stObj = ((id (*)(id, SEL))objc_msgSend)(ret, stSel);
			if ([stObj respondsToSelector:@selector(integerValue)]) {
				plistSt = (long)[stObj integerValue];
			}
		}
		char safePath[96];
		char lbuf[224];
		NSString *u = hr.URL.absoluteString;
		ws_format_safe_url_path(u != nil ? u.UTF8String : NULL, safePath, sizeof(safePath));
		snprintf(lbuf, sizeof(lbuf), "waffle_store26(%s): AAResponse path=%s http=%ld bytes=%lu plist_st=%ld\n",
		    g_prog, safePath, httpSt, dlen, plistSt);
		ws_log(lbuf);
	}
	return ret;
}

static void (*orig_aa_login_acct_parse)(id, SEL, NSInteger, id);
static volatile uint32_t g_aa_login_diag_cnt = 0u;
static void
hook_aa_login_acct_parse(id self, SEL cmd, NSInteger httpStatus, id responseBody)
{
	__typeof__(orig_aa_login_acct_parse) orig = WS_LOAD_ORIG(orig_aa_login_acct_parse);
	if (orig) orig(self, cmd, httpStatus, responseBody);
	if (self != nil && __atomic_fetch_add(&g_aa_login_diag_cnt, 1u, __ATOMIC_RELAXED) < 16u) {
		long plistSt = -9999L;
		SEL stSel = sel_registerName("status");
		if ([self respondsToSelector:stSel]) {
			id stObj = ((id (*)(id, SEL))objc_msgSend)(self, stSel);
			if ([stObj respondsToSelector:@selector(integerValue)]) {
				plistSt = (long)[stObj integerValue];
			}
		}
		if (plistSt == -9999L && [responseBody isKindOfClass:[NSDictionary class]]) {
			NSDictionary *rb = (NSDictionary *)responseBody;
			id altSt = rb[@"status"] ?: rb[@"errorCode"] ?: rb[@"error"];
			if ([altSt respondsToSelector:@selector(integerValue)]) {
				plistSt = (long)[altSt integerValue];
			}
		}
		char lbuf[160];
		snprintf(lbuf, sizeof(lbuf), "waffle_store26(%s): AALoginAccountResponse http=%ld plist_st=%ld\n",
		    g_prog, (long)httpStatus, plistSt);
		ws_log(lbuf);
	}
}

static id
ws_align_aa_token_exchange_req(id reqObj)
{
	if (reqObj == nil || !ws_proc_wants_aa_hooks() ||
	    ws_anisette_configured_url() == nil || ![reqObj isKindOfClass:[NSURLRequest class]]) {
		return reqObj;
	}
	NSString *reqUrlStr = [(NSURLRequest *)reqObj URL].absoluteString;
	if (reqUrlStr == nil || !ws_url_is_aa_token_exchange(reqUrlStr.UTF8String)) {
		return reqObj;
	}
	NSDictionary *hdrs = ws_fetch_anisette_headers_ex(true);
	id ciObj = hdrs[@"X-Waffle-GSA-Client-Info"];
	id didObj = hdrs[@"X-Waffle-GSA-Device-Id"];
	id luObj = hdrs[@"X-Apple-I-MD-LU"];
	id srlObj = hdrs[@"X-Apple-I-SRL-NO"];
	id mdObj = hdrs[@"X-Apple-I-MD"];
	id mdmObj = hdrs[@"X-Apple-I-MD-M"];
	if (!ws_nonempty_str(ciObj) || !ws_nonempty_str(didObj)) return reqObj;

	NSMutableURLRequest *mreq = [reqObj isKindOfClass:[NSMutableURLRequest class]]
	    ? (NSMutableURLRequest *)reqObj
	    : [(NSURLRequest *)reqObj mutableCopy];
	if (mreq == nil) return reqObj;

	[mreq setValue:(NSString *)ciObj forHTTPHeaderField:@"X-MMe-Client-Info"];
	[mreq setValue:(NSString *)didObj forHTTPHeaderField:@"X-Mme-Device-Id"];
	[mreq setValue:(NSString *)didObj forHTTPHeaderField:@"Device-UDID"];
	[mreq setValue:(NSString *)didObj forHTTPHeaderField:@"X-Apple-I-Provisioning-Device-Id"];
	if ([mreq valueForHTTPHeaderField:@"X-Client-UDID"] != nil) {
		[mreq setValue:(NSString *)didObj forHTTPHeaderField:@"X-Client-UDID"];
	}
	if ([mreq valueForHTTPHeaderField:@"X-Apple-Device-Id"] != nil) {
		[mreq setValue:(NSString *)didObj forHTTPHeaderField:@"X-Apple-Device-Id"];
	}
	if (ws_nonempty_str(luObj)) [mreq setValue:(NSString *)luObj forHTTPHeaderField:@"X-Apple-I-MD-LU"];
	if (ws_nonempty_str(srlObj)) [mreq setValue:(NSString *)srlObj forHTTPHeaderField:@"X-Apple-I-SRL-NO"];
	if (ws_nonempty_str(mdObj) && ws_nonempty_str(mdmObj)) {
		[mreq setValue:(NSString *)mdObj forHTTPHeaderField:@"X-Apple-MD"];
		[mreq setValue:(NSString *)mdmObj forHTTPHeaderField:@"X-Apple-MD-M"];
	}
	return mreq;
}

static id (*orig_aa_base_req_url_req)(id, SEL);
static id
hook_aa_base_req_url_req(id self, SEL cmd)
{
	__typeof__(orig_aa_base_req_url_req) orig = WS_LOAD_ORIG(orig_aa_base_req_url_req);
	id reqObj = orig ? orig(self, cmd) : nil;
	if (reqObj == nil || !ws_proc_wants_aa_hooks() ||
	    ws_anisette_configured_url() == nil || ![reqObj isKindOfClass:[NSURLRequest class]]) {
		return reqObj;
	}
	NSString *reqUrlStr = [(NSURLRequest *)reqObj URL].absoluteString;
	if (reqUrlStr == nil || !ws_url_wants_aligned_identity(reqUrlStr.UTF8String)) return reqObj;
	NSMutableURLRequest *mreq = [reqObj isKindOfClass:[NSMutableURLRequest class]]
	    ? (NSMutableURLRequest *)reqObj
	    : [(NSURLRequest *)reqObj mutableCopy];
	if (mreq == nil) return reqObj;
	ws_apply_gsa_identity_to_mreq(mreq, nil);
	return mreq;
}

static void (*orig_aa_add_devid_hdr)(id, SEL);
static void
hook_aa_add_devid_hdr(id self, SEL cmd)
{
	__typeof__(orig_aa_add_devid_hdr) orig = WS_LOAD_ORIG(orig_aa_add_devid_hdr);
	if (orig) orig(self, cmd);
	if (ws_proc_wants_aa_hooks() && ws_anisette_configured_url() != nil &&
	    [self isKindOfClass:[NSMutableURLRequest class]]) {
		ws_apply_gsa_identity_to_mreq((NSMutableURLRequest *)self, nil);
	}
}

static id (*orig_aa_login_delegates_url_req)(id, SEL);
static id
hook_aa_login_delegates_url_req(id self, SEL cmd)
{
	__typeof__(orig_aa_login_delegates_url_req) orig = WS_LOAD_ORIG(orig_aa_login_delegates_url_req);
	id reqObj = orig ? orig(self, cmd) : nil;
	return ws_align_aa_token_exchange_req(reqObj);
}

static id (*orig_aa_login_acct_url_req)(id, SEL);
static id
hook_aa_login_acct_url_req(id self, SEL cmd)
{
	__typeof__(orig_aa_login_acct_url_req) orig = WS_LOAD_ORIG(orig_aa_login_acct_url_req);
	id reqObj = orig ? orig(self, cmd) : nil;
	return ws_align_aa_token_exchange_req(reqObj);
}

static void (*orig_aa_ctx_appleid_hdrs)(id, SEL, id, id, id, void (^)(BOOL, NSDictionary *));
static void
hook_aa_ctx_appleid_hdrs(id self, SEL cmd, id session, id task, id response,
    void (^completionHandler)(BOOL, NSDictionary *))
{
	__typeof__(orig_aa_ctx_appleid_hdrs) orig = WS_LOAD_ORIG(orig_aa_ctx_appleid_hdrs);
	if (orig == NULL) {
		if (completionHandler != nil) completionHandler(NO, nil);
		return;
	}
	NSString *taskUrlStr = nil;
	bool hasClientUdid = false;
	if (ws_proc_wants_aa_hooks() && ws_anisette_configured_url() != nil &&
	    completionHandler != nil && task != nil) {
		id req = nil;
		if ([task respondsToSelector:@selector(currentRequest)]) {
			req = ((id (*)(id, SEL))objc_msgSend)(task, @selector(currentRequest));
		}
		if (req == nil && [task respondsToSelector:@selector(originalRequest)]) {
			req = ((id (*)(id, SEL))objc_msgSend)(task, @selector(originalRequest));
		}
		if ([req isKindOfClass:[NSURLRequest class]]) {
			NSURLRequest *ureq = (NSURLRequest *)req;
			taskUrlStr = ureq.URL.absoluteString;
			hasClientUdid = ([ureq valueForHTTPHeaderField:@"X-Client-UDID"] != nil);
		}
	}
	if (taskUrlStr == nil || !ws_url_wants_aligned_identity(taskUrlStr.UTF8String)) {
		orig(self, cmd, session, task, response, completionHandler);
		return;
	}
	void (^cb)(BOOL, NSDictionary *) = [completionHandler copy];
	orig(self, cmd, session, task, response, ^(BOOL shouldRetry, NSDictionary *hdrsIn) {
		if (shouldRetry) {
			NSString *gsaCi = nil;
			NSString *gsaDevId = nil;
			NSString *gsaLu = nil;
			NSString *gsaSrl = nil;
			if (ws_get_cached_gsa_identity(&gsaCi, &gsaDevId, &gsaLu, &gsaSrl) &&
			    gsaCi.length > 0 && gsaDevId.length > 0) {
				NSMutableDictionary *m = [hdrsIn isKindOfClass:[NSDictionary class]]
				    ? [hdrsIn mutableCopy]
				    : [NSMutableDictionary dictionaryWithCapacity:10];
				(void)ws_dict_get_key_ci(m, @"X-Apple-Device-Id");
				ws_dict_set_key_ci(m, @"X-MMe-Client-Info", gsaCi);
				ws_dict_set_key_ci(m, @"X-Mme-Device-Id", gsaDevId);
				ws_dict_set_key_ci(m, @"Device-UDID", gsaDevId);
				ws_dict_set_key_ci(m, @"X-Apple-I-Provisioning-Device-Id", gsaDevId);
				ws_dict_set_key_ci(m, @"X-Apple-Device-Id", gsaDevId);
				if (hasClientUdid) ws_dict_set_key_ci(m, @"X-Client-UDID", gsaDevId);
				if (gsaLu.length > 0) ws_dict_set_key_ci(m, @"X-Apple-I-MD-LU", gsaLu);
				if (gsaSrl.length > 0) ws_dict_set_key_ci(m, @"X-Apple-I-SRL-NO", gsaSrl);
				cb(shouldRetry, [m copy]);
				return;
			}
		}
		cb(shouldRetry, hdrsIn);
	});
}

/* ---- AMSAnisette V1 + V1.5 & AMSAnisetteProvisionTask Hooks ---- */

static uint64_t
ws_account_extract_dsid(id account)
{
	if (account == nil) return 0ULL;
	SEL dsidSel = sel_registerName("ams_DSID");
	if (![account respondsToSelector:dsidSel]) return 0ULL;
	id d = ((id (*)(id, SEL))objc_msgSend)(account, dsidSel);
	if ([d isKindOfClass:[NSNumber class]]) {
		return [(NSNumber *)d unsignedLongLongValue];
	}
	if ([d isKindOfClass:[NSString class]]) {
		uint64_t v = 0ULL;
		if (ws_parse_u64_strict([(NSString *)d UTF8String], &v)) return v;
	}
	return 0ULL;
}

static NSDictionary *
ws_ams_anisette_headers_for_type(long type, id account)
{
	NSString *baseStr = ws_anisette_configured_url();
	if (baseStr == nil) return nil;
	if (type == 2L) {
		return ws_fetch_store_amd_headers();
	}
	if (type == 1L && ws_anisette_is_loopback_url(baseStr.UTF8String)) {
		uint64_t dsid = ws_account_extract_dsid(account);
		if (dsid == 0ULL || dsid == UINT64_MAX || dsid == (UINT64_MAX - 1ULL)) {
			return @{};
		}
		long st = 0;
		NSString *suffix = [NSString stringWithFormat:@"/md?dsid=%llu", (unsigned long long)dsid];
		NSData *resp = ws_anisette_loopback_req(@"GET", suffix, nil, nil, &st);
		if (st == 200 && resp.length > 0) {
			id parsed = [NSJSONSerialization JSONObjectWithData:resp options:0 error:nil];
			if ([parsed isKindOfClass:[NSDictionary class]]) {
				id otp = ((NSDictionary *)parsed)[@"X-Apple-MD"];
				id mid = ((NSDictionary *)parsed)[@"X-Apple-MD-M"];
				if (ws_nonempty_str(otp) && ws_nonempty_str(mid)) {
					return @{ @"X-Apple-MD": otp, @"X-Apple-MD-M": mid };
				}
			}
		}
		if (st == 404) {
			return @{};
		}
	}
	return nil;
}

static volatile uint32_t g_ams_ani_fail_log_cnt = 0u;
static id (*orig_ams_anisette_ihdrs)(id, SEL, id, id, long);
static id
hook_ams_anisette_ihdrs(id self, SEL cmd, id req, id account, long type)
{
	NSDictionary *hdrs = ws_ams_anisette_headers_for_type(type, account);
	if (hdrs != nil) return hdrs;
	if ((type == 1L || type == 2L) && ws_anisette_configured_url() != nil &&
	    __atomic_fetch_add(&g_ams_ani_fail_log_cnt, 1u, __ATOMIC_RELAXED) < 4u) {
		char lbuf[160];
		snprintf(lbuf, sizeof(lbuf),
		    "waffle_store26(%s): AMSAnisette loopback fetch failed type=%ld cb_open=%d\n",
		    g_prog, type, ws_cb_is_open(&g_ani_cb_mu, &g_ani_cb) ? 1 : 0);
		ws_log(lbuf);
	}
	__typeof__(orig_ams_anisette_ihdrs) orig = WS_LOAD_ORIG(orig_ams_anisette_ihdrs);
	return orig ? orig(self, cmd, req, account, type) : nil;
}

static id (*orig_ams_ani_handle_action)(id, SEL, id, id, id, long, id);
static volatile uint32_t g_ams_act_log_cnt = 0u;
static id
hook_ams_ani_handle_action(id self, SEL cmd, id actionName, id actionData, id account, long type, id bag)
{
	if (__atomic_fetch_add(&g_ams_act_log_cnt, 1u, __ATOMIC_RELAXED) < 16u) {
		const char *an = [actionName isKindOfClass:[NSString class]]
		    ? [(NSString *)actionName UTF8String] : "nil";
		unsigned long dlen = [actionData isKindOfClass:[NSData class]]
		    ? (unsigned long)[(NSData *)actionData length] : 0UL;
		bool has_dsid = (ws_account_extract_dsid(account) != 0ULL);
		char lbuf[192];
		snprintf(lbuf, sizeof(lbuf),
		    "waffle_store26(%s): AMSAnisette _handleActionName=%s type=%ld data=%lu B has_dsid=%d\n",
		    g_prog, an != NULL ? an : "nil", type, dlen, has_dsid ? 1 : 0);
		ws_log(lbuf);
	}
	__typeof__(orig_ams_ani_handle_action) orig = WS_LOAD_ORIG(orig_ams_ani_handle_action);
	return orig ? orig(self, cmd, actionName, actionData, account, type, bag) : nil;
}

static pthread_mutex_t g_reprov_mu = PTHREAD_MUTEX_INITIALIZER;
static int64_t g_last_reprov[4] = { 0, 0, 0, 0 };

static bool
ws_trigger_local_erase(long type, id account, bool *rate_limited_out)
{
	if (rate_limited_out != NULL) *rate_limited_out = false;
	if (t_in_anisette_fetch > 0 || (type != 1L && type != 2L)) return false;
	NSString *baseStr = ws_anisette_configured_url();
	if (baseStr == nil || !ws_anisette_is_loopback_url(baseStr.UTF8String)) return false;
	uint64_t dsid = (type == 1L) ? ws_account_extract_dsid(account) : 0ULL;
	if (type == 1L && (dsid == 0ULL || dsid == UINT64_MAX || dsid == (UINT64_MAX - 1ULL))) {
		return false;
	}
	int64_t now = (int64_t)time(NULL);
	pthread_mutex_lock(&g_reprov_mu);
	if (g_last_reprov[type] > 0 && now >= g_last_reprov[type] && (now - g_last_reprov[type]) < 15LL) {
		pthread_mutex_unlock(&g_reprov_mu);
		if (rate_limited_out != NULL) *rate_limited_out = true;
		return false;
	}
	g_last_reprov[type] = now;
	pthread_mutex_unlock(&g_reprov_mu);

	NSString *suffix = (type == 2L)
	    ? @"/store/erase"
	    : [NSString stringWithFormat:@"/md/erase?dsid=%llu", (unsigned long long)dsid];
	long st = 0;
	(void)ws_anisette_loopback_req(@"POST", suffix, nil, nil, &st);
	return st == 200;
}

static id (*orig_ams_ani_erase)(id, SEL, long, id);
static id
hook_ams_ani_erase(id self, SEL cmd, long type, id account)
{
	NSString *baseStr = ws_anisette_configured_url();
	if (baseStr != nil && ws_anisette_is_loopback_url(baseStr.UTF8String) && (type == 1L || type == 2L)) {
		bool limited = false;
		if (ws_trigger_local_erase(type, account, &limited)) {
			Class actCls = objc_getClass("AMSURLAction");
			if (actCls != Nil) {
				id retry = ((id (*)(id, SEL))objc_msgSend)((id)actCls, sel_registerName("retryAction"));
				if (retry != nil) return retry;
			}
		}
		if (limited) return nil;
	}
	__typeof__(orig_ams_ani_erase) orig = WS_LOAD_ORIG(orig_ams_ani_erase);
	return orig ? orig(self, cmd, type, account) : nil;
}

static id (*orig_ams_ani_sync)(id, SEL, id, long, id, id);
static id
hook_ams_ani_sync(id self, SEL cmd, id actionData, long type, id account, id bag)
{
	NSString *baseStr = ws_anisette_configured_url();
	if (baseStr != nil && ws_anisette_is_loopback_url(baseStr.UTF8String) && (type == 1L || type == 2L)) {
		bool limited = false;
		if (ws_trigger_local_erase(type, account, &limited)) {
			Class actCls = objc_getClass("AMSURLAction");
			if (actCls != Nil) {
				id retry = ((id (*)(id, SEL))objc_msgSend)((id)actCls, sel_registerName("retryAction"));
				if (retry != nil) return retry;
			}
		}
		if (limited) return nil;
	}
	__typeof__(orig_ams_ani_sync) orig = WS_LOAD_ORIG(orig_ams_ani_sync);
	return orig ? orig(self, cmd, actionData, type, account, bag) : nil;
}

static NSData *(*orig_ams_prov_start)(id, SEL, uint32_t *, NSError *__autoreleasing *);
static NSData *
hook_ams_prov_start(id self, SEL cmd, uint32_t *outSessionID, NSError *__autoreleasing *error)
{
	NSString *baseStr = ws_anisette_configured_url();
	bool loopback = (baseStr != nil && ws_anisette_is_loopback_url(baseStr.UTF8String));
	long type = [self respondsToSelector:sel_registerName("type")]
	    ? ((long (*)(id, SEL))objc_msgSend)(self, sel_registerName("type")) : 0L;
	id account = [self respondsToSelector:sel_registerName("account")]
	    ? ((id (*)(id, SEL))objc_msgSend)(self, sel_registerName("account")) : nil;
	id dataObj = [self respondsToSelector:sel_registerName("data")]
	    ? ((id (*)(id, SEL))objc_msgSend)(self, sel_registerName("data")) : nil;
	NSData *spim = [dataObj isKindOfClass:[NSData class]] ? (NSData *)dataObj : nil;
	uint64_t dsid = (type == 1L) ? ws_account_extract_dsid(account) : 0ULL;

	bool relay = loopback && spim.length > 0 &&
	    (type == 2L || (type == 1L && dsid > 0ULL && dsid != UINT64_MAX && dsid != (UINT64_MAX - 1ULL)));
	if (!relay) {
		__typeof__(orig_ams_prov_start) orig = WS_LOAD_ORIG(orig_ams_prov_start);
		return orig ? orig(self, cmd, outSessionID, error) : nil;
	}

	NSString *suffix = (type == 2L)
	    ? @"/store/start"
	    : [NSString stringWithFormat:@"/md/start?dsid=%llu", (unsigned long long)dsid];
	long st = 0;
	NSData *resp = ws_anisette_loopback_req(@"POST", suffix, @"application/octet-stream", spim, &st);
	if (st == 200 && resp.length > 0) {
		id parsed = [NSJSONSerialization JSONObjectWithData:resp options:0 error:nil];
		if ([parsed isKindOfClass:[NSDictionary class]]) {
			id sidObj = ((NSDictionary *)parsed)[@"session_id"];
			id cpimB64 = ((NSDictionary *)parsed)[@"cpim"];
			uint32_t sid = [sidObj isKindOfClass:[NSNumber class]] ? [(NSNumber *)sidObj unsignedIntValue] : 0u;
			NSData *cpim = [cpimB64 isKindOfClass:[NSString class]]
			    ? [[NSData alloc] initWithBase64EncodedString:(NSString *)cpimB64 options:NSDataBase64DecodingIgnoreUnknownCharacters] : nil;
			if (sid > 0u && cpim.length > 0) {
				if (outSessionID != NULL) *outSessionID = sid;
				if (error != NULL) *error = nil;
				return cpim;
			}
		}
	}
	if (error != NULL) {
		*error = [NSError errorWithDomain:@"AMSErrorDomain"
		                             code:307
		                         userInfo:@{ NSLocalizedDescriptionKey: @"waffle_anisetted start provisioning failed" }];
	}
	return nil;
}

static BOOL (*orig_ams_prov_finish)(id, SEL, id, uint32_t, NSError *__autoreleasing *);
static BOOL
hook_ams_prov_finish(id self, SEL cmd, id result, uint32_t sessionID, NSError *__autoreleasing *error)
{
	NSString *baseStr = ws_anisette_configured_url();
	bool loopback = (baseStr != nil && ws_anisette_is_loopback_url(baseStr.UTF8String));
	long type = [self respondsToSelector:sel_registerName("type")]
	    ? ((long (*)(id, SEL))objc_msgSend)(self, sel_registerName("type")) : 0L;
	id account = [self respondsToSelector:sel_registerName("account")]
	    ? ((id (*)(id, SEL))objc_msgSend)(self, sel_registerName("account")) : nil;
	uint64_t dsid = (type == 1L) ? ws_account_extract_dsid(account) : 0ULL;

	bool relay = loopback && sessionID > 0u &&
	    (type == 2L || (type == 1L && dsid > 0ULL && dsid != UINT64_MAX && dsid != (UINT64_MAX - 1ULL)));
	if (!relay) {
		__typeof__(orig_ams_prov_finish) orig = WS_LOAD_ORIG(orig_ams_prov_finish);
		return orig ? orig(self, cmd, result, sessionID, error) : NO;
	}

	id obj = (result != nil && [result respondsToSelector:sel_registerName("object")])
	    ? ((id (*)(id, SEL))objc_msgSend)(result, sel_registerName("object")) : nil;
	NSDictionary *dict = [obj isKindOfClass:[NSDictionary class]] ? (NSDictionary *)obj : nil;
	id si = dict[@"settingInfo"];
	id tk = dict[@"transportKey"];
	id kb = dict[@"keybag"];

	NSData *kbData = nil;
	if ([kb isKindOfClass:[NSData class]] && [(NSData *)kb length] > 0) {
		kbData = (NSData *)kb;
	} else if ([kb isKindOfClass:[NSString class]] && [(NSString *)kb length] > 0) {
		kbData = [[NSData alloc] initWithBase64EncodedString:(NSString *)kb options:NSDataBase64DecodingIgnoreUnknownCharacters];
	}
	if (kbData.length > 0) {
		Class kbCls = objc_getClass("AMSKeybag");
		if (kbCls != Nil) {
			id kbInst = ((id (*)(id, SEL))objc_msgSend)((id)kbCls, sel_registerName("sharedInstance"));
			if (kbInst != nil && [kbInst respondsToSelector:sel_registerName("importKeybagWithData:error:")]) {
				NSError *kbErr = nil;
				BOOL kbOk = ((BOOL (*)(id, SEL, id, NSError *__autoreleasing *))objc_msgSend)(
				    kbInst, sel_registerName("importKeybagWithData:error:"), kbData, &kbErr);
				if (!kbOk) {
					if (error != NULL) *error = kbErr;
					return NO;
				}
			}
		}
	}

	NSString *siStr = [si isKindOfClass:[NSString class]] ? (NSString *)si
	    : ([si isKindOfClass:[NSData class]] ? [(NSData *)si base64EncodedStringWithOptions:0] : nil);
	NSString *tkStr = [tk isKindOfClass:[NSString class]] ? (NSString *)tk
	    : ([tk isKindOfClass:[NSData class]] ? [(NSData *)tk base64EncodedStringWithOptions:0] : nil);
	if (siStr.length == 0 || tkStr.length == 0) {
		if (error != NULL) {
			*error = [NSError errorWithDomain:@"AMSErrorDomain"
			                             code:307
			                         userInfo:@{ NSLocalizedDescriptionKey: @"finish provisioning missing settingInfo/transportKey" }];
		}
		return NO;
	}

	NSDictionary *payload = @{ @"settingInfo": siStr, @"transportKey": tkStr };
	NSData *jsonBody = [NSJSONSerialization dataWithJSONObject:payload options:0 error:nil];
	NSString *suffix = (type == 2L)
	    ? [NSString stringWithFormat:@"/store/finish?session_id=%u", sessionID]
	    : [NSString stringWithFormat:@"/md/finish?dsid=%llu&session_id=%u", (unsigned long long)dsid, sessionID];
	long st = 0;
	(void)ws_anisette_loopback_req(@"POST", suffix, @"application/json", jsonBody, &st);
	if (st == 200) {
		if (error != NULL) *error = nil;
		return YES;
	}
	if (error != NULL) {
		*error = [NSError errorWithDomain:@"AMSErrorDomain"
		                             code:307
		                         userInfo:@{ NSLocalizedDescriptionKey: @"waffle_anisetted finish provisioning failed" }];
	}
	return NO;
}

/* ---- cdpd Non-SEP Hardware Recovery Guard (clearFollowUpWithContext:completion: kept untouched) ---- */

static volatile uint32_t g_cdpd_log_cnt = 0u;

static void (*orig_cdpd_handle_state)(id, SEL, id, id, void (^)(BOOL, BOOL, NSError *));
static void
hook_cdpd_handle_state(id self, SEL cmd, id ctx, id uiProvider,
    void (^completion)(BOOL, BOOL, NSError *))
{
	if (g_is_cdpd && uiProvider != nil) {
		if (__atomic_fetch_add(&g_cdpd_log_cnt, 1u, __ATOMIC_RELAXED) < 8u) {
			ws_log("waffle_store26(cdpd): handleCloudDataProtectionState interactive -> short-circuit\n");
		}
		if (completion != nil) {
			void (^cb)(BOOL, BOOL, NSError *) = [completion copy];
			dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{
				cb(YES, NO, nil);
			});
		}
		return;
	}
	__typeof__(orig_cdpd_handle_state) orig = WS_LOAD_ORIG(orig_cdpd_handle_state);
	if (orig) orig(self, cmd, ctx, uiProvider, completion);
}

static void (*orig_cdpd_repair_cdp)(id, SEL, id, id, void (^)(BOOL, NSError *));
static void
hook_cdpd_repair_cdp(id self, SEL cmd, id ctx, id uiProvider,
    void (^completion)(BOOL, NSError *))
{
	if (g_is_cdpd && uiProvider != nil) {
		if (__atomic_fetch_add(&g_cdpd_log_cnt, 1u, __ATOMIC_RELAXED) < 8u) {
			ws_log("waffle_store26(cdpd): repairCloudDataProtectionState interactive -> short-circuit\n");
		}
		if (completion != nil) {
			void (^cb)(BOOL, NSError *) = [completion copy];
			dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{
				cb(YES, nil);
			});
		}
		return;
	}
	__typeof__(orig_cdpd_repair_cdp) orig = WS_LOAD_ORIG(orig_cdpd_repair_cdp);
	if (orig) orig(self, cmd, ctx, uiProvider, completion);
}

static void (*orig_cdpd_repair_pdp)(id, SEL, id, id, void (^)(BOOL, NSError *));
static void
hook_cdpd_repair_pdp(id self, SEL cmd, id ctx, id uiProvider,
    void (^completion)(BOOL, NSError *))
{
	if (g_is_cdpd && uiProvider != nil) {
		if (__atomic_fetch_add(&g_cdpd_log_cnt, 1u, __ATOMIC_RELAXED) < 8u) {
			ws_log("waffle_store26(cdpd): repairPDPState interactive -> short-circuit\n");
		}
		if (completion != nil) {
			void (^cb)(BOOL, NSError *) = [completion copy];
			dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{
				cb(YES, nil);
			});
		}
		return;
	}
	__typeof__(orig_cdpd_repair_pdp) orig = WS_LOAD_ORIG(orig_cdpd_repair_pdp);
	if (orig) orig(self, cmd, ctx, uiProvider, completion);
}

static void (*orig_cdpd_should_repair)(id, SEL, id, BOOL, void (^)(BOOL, NSError *));
static void
hook_cdpd_should_repair(id self, SEL cmd, id ctx, BOOL forceFetch,
    void (^completion)(BOOL, NSError *))
{
	if (g_is_cdpd) {
		if (completion != nil) {
			void (^cb)(BOOL, NSError *) = [completion copy];
			dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{
				cb(NO, nil);
			});
		}
		return;
	}
	__typeof__(orig_cdpd_should_repair) orig = WS_LOAD_ORIG(orig_cdpd_should_repair);
	if (orig) orig(self, cmd, ctx, forceFetch, completion);
}

static void (*orig_cdpd_should_auth_repair)(id, SEL, id, BOOL, void (^)(BOOL, NSError *));
static void
hook_cdpd_should_auth_repair(id self, SEL cmd, id ctx, BOOL forceFetch,
    void (^completion)(BOOL, NSError *))
{
	if (g_is_cdpd) {
		if (completion != nil) {
			void (^cb)(BOOL, NSError *) = [completion copy];
			dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{
				cb(NO, nil);
			});
		}
		return;
	}
	__typeof__(orig_cdpd_should_auth_repair) orig = WS_LOAD_ORIG(orig_cdpd_should_auth_repair);
	if (orig) orig(self, cmd, ctx, forceFetch, completion);
}

static void (*orig_cdpd_should_silent_escrow)(id, SEL, id, BOOL, void (^)(BOOL, NSError *));
static void
hook_cdpd_should_silent_escrow(id self, SEL cmd, id ctx, BOOL usingCache,
    void (^completion)(BOOL, NSError *))
{
	if (g_is_cdpd) {
		if (completion != nil) {
			void (^cb)(BOOL, NSError *) = [completion copy];
			dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{
				cb(NO, nil);
			});
		}
		return;
	}
	__typeof__(orig_cdpd_should_silent_escrow) orig = WS_LOAD_ORIG(orig_cdpd_should_silent_escrow);
	if (orig) orig(self, cmd, ctx, usingCache, completion);
}

static void (*orig_cdpd_post_followup)(id, SEL, id, void (^)(BOOL, NSError *));
static void
hook_cdpd_post_followup(id self, SEL cmd, id fctx, void (^completion)(BOOL, NSError *))
{
	if (g_is_cdpd) {
		if (__atomic_fetch_add(&g_cdpd_log_cnt, 1u, __ATOMIC_RELAXED) < 8u) {
			ws_log("waffle_store26(cdpd): postFollowUpWithContext suppressed\n");
		}
		if (completion != nil) {
			void (^cb)(BOOL, NSError *) = [completion copy];
			dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{
				cb(YES, nil);
			});
		}
		return;
	}
	__typeof__(orig_cdpd_post_followup) orig = WS_LOAD_ORIG(orig_cdpd_post_followup);
	if (orig) orig(self, cmd, fctx, completion);
}

static BOOL (*orig_cdpd_allow_enroll)(id, SEL);
static BOOL
hook_cdpd_allow_enroll(id self, SEL cmd)
{
	if (g_is_cdpd) return NO;
	__typeof__(orig_cdpd_allow_enroll) orig = WS_LOAD_ORIG(orig_cdpd_allow_enroll);
	return orig ? orig(self, cmd) : NO;
}

/* ============================================================================
 * PART 3A: Clean-Room Stocks (Stocks / StocksWidget) Yahoo Finance Bridge
 *   Strictly gated to ws_stocks_bridge_active() (g_is_stocks && !native token && !sapd).
 *   100% public Foundation NSURLProtocol + dedicated Yahoo NSURLSession + 15s TTL cache.
 * ============================================================================ */

#define WS_STOCKS_CACHE_CAP    64u
#define WS_STOCKS_CACHE_TTL_MS 15000LL

static pthread_mutex_t g_stocks_cache_mu = PTHREAD_MUTEX_INITIALIZER;
static NSMutableDictionary<NSString *, NSDictionary *> *g_stocks_cache_map = nil;
static volatile uint32_t g_stocks_log_cnt = 0u;

static NSURLSession *
ws_stocks_yahoo_session(void)
{
	static NSURLSession *session = nil;
	static dispatch_once_t onceToken;
	dispatch_once(&onceToken, ^{
		__typeof__(orig_cfg_ephemeral) orig = WS_LOAD_ORIG(orig_cfg_ephemeral);
		NSURLSessionConfiguration *cfg = (orig != NULL)
		    ? (NSURLSessionConfiguration *)orig([NSURLSessionConfiguration class],
		          @selector(ephemeralSessionConfiguration))
		    : [NSURLSessionConfiguration ephemeralSessionConfiguration];
		if (cfg == nil) {
			cfg = [NSURLSessionConfiguration ephemeralSessionConfiguration];
		}
		cfg.protocolClasses = @[];
		ws_disable_http3_on_config(cfg);
		cfg.timeoutIntervalForRequest = 10.0;
		cfg.timeoutIntervalForResource = 12.0;
		cfg.requestCachePolicy = NSURLRequestReloadIgnoringLocalCacheData;
		cfg.HTTPShouldSetCookies = NO;
		cfg.HTTPCookieStorage = nil;
		cfg.URLCache = nil;
		cfg.HTTPMaximumConnectionsPerHost = 4;
		session = [NSURLSession sessionWithConfiguration:cfg];
	});
	return session;
}

static dispatch_semaphore_t
ws_stocks_fetch_sem(void)
{
	static dispatch_semaphore_t sem = nil;
	static dispatch_once_t onceToken;
	dispatch_once(&onceToken, ^{
		sem = dispatch_semaphore_create(4);
	});
	return sem;
}

static NSString *
ws_stocks_iso8601_from_unix(int64_t ts)
{
	time_t t = (time_t)(ts > 0 ? ts : time(NULL));
	struct tm tm_utc;
	if (gmtime_r(&t, &tm_utc) == NULL) {
		return @"1970-01-01T00:00:00Z";
	}
	char buf[32];
	snprintf(buf, sizeof(buf), "%04d-%02d-%02dT%02d:%02d:%02dZ",
	    tm_utc.tm_year + 1900, tm_utc.tm_mon + 1, tm_utc.tm_mday,
	    tm_utc.tm_hour, tm_utc.tm_min, tm_utc.tm_sec);
	return [NSString stringWithUTF8String:buf];
}

static void
ws_stocks_map_range(NSString *rawRange, NSString *__autoreleasing *yRangeOut,
    NSString *__autoreleasing *yIntOut)
{
	NSString *r = (rawRange != nil) ? [rawRange lowercaseString] : @"";
	NSString *yr = @"1d";
	NSString *yi = @"5m";
	if ([r isEqualToString:@"1w"] || [r isEqualToString:@"oneweek"] || [r isEqualToString:@"5d"]) {
		yr = @"5d"; yi = @"15m";
	} else if ([r isEqualToString:@"1m"] || [r isEqualToString:@"onemonth"] || [r isEqualToString:@"1mo"]) {
		yr = @"1mo"; yi = @"1h";
	} else if ([r isEqualToString:@"3m"] || [r isEqualToString:@"threemonths"] || [r isEqualToString:@"3mo"]) {
		yr = @"3mo"; yi = @"1d";
	} else if ([r isEqualToString:@"6m"] || [r isEqualToString:@"sixmonths"] || [r isEqualToString:@"6mo"]) {
		yr = @"6mo"; yi = @"1d";
	} else if ([r isEqualToString:@"ytd"]) {
		yr = @"ytd"; yi = @"1d";
	} else if ([r isEqualToString:@"1y"] || [r isEqualToString:@"oneyear"]) {
		yr = @"1y"; yi = @"1d";
	} else if ([r isEqualToString:@"2y"] || [r isEqualToString:@"twoyears"]) {
		yr = @"2y"; yi = @"1wk";
	} else if ([r isEqualToString:@"5y"] || [r isEqualToString:@"fiveyears"]) {
		yr = @"5y"; yi = @"1wk";
	} else if ([r isEqualToString:@"10y"] || [r isEqualToString:@"tenyears"]) {
		yr = @"10y"; yi = @"1mo";
	} else if ([r isEqualToString:@"all"] || [r isEqualToString:@"max"]) {
		yr = @"max"; yi = @"1mo";
	}
	if (yRangeOut != NULL) *yRangeOut = yr;
	if (yIntOut != NULL) *yIntOut = yi;
}

static NSString *
ws_stocks_normalize_sym_type(NSString *rawType)
{
	if (!ws_nonempty_str(rawType)) return @"UNKNOWN";
	NSString *up = [rawType uppercaseString];
	if ([up isEqualToString:@"EQUITY"]) return @"EQUITY";
	if ([up isEqualToString:@"ETF"]) return @"ETF";
	if ([up isEqualToString:@"INDEX"]) return @"INDEX";
	if ([up isEqualToString:@"CURRENCY"]) return @"CURRENCY";
	if ([up isEqualToString:@"CRYPTOCURRENCY"] || [up isEqualToString:@"CRYPTO_CURRENCY"]) return @"CRYPTO_CURRENCY";
	if ([up isEqualToString:@"FUTURE"] || [up isEqualToString:@"FUTURES"]) return @"FUTURES";
	if ([up isEqualToString:@"MUTUALFUND"] || [up isEqualToString:@"MUTUAL_FUND"]) return @"MUTUAL_FUND";
	return @"UNKNOWN";
}

static NSDictionary *
ws_stocks_sds_metadata(void)
{
	return @{
		@"source": @{
			@"name": @"Yahoo Finance",
			@"homeUrl": @"https://finance.yahoo.com",
			@"logos": @[
				@{ @"url": @"https://stocks-data-service.apple.com/resources/images/NewYahoo-Light.pdf", @"variant": @"light" },
				@{ @"url": @"https://stocks-data-service.apple.com/resources/images/NewYahoo-Dark.pdf", @"variant": @"dark" },
			],
		},
	};
}

static bool
ws_stocks_num_double(id obj, double *out)
{
	if (![obj isKindOfClass:[NSNumber class]]) return false;
	double v = [(NSNumber *)obj doubleValue];
	if (!isfinite(v)) return false;
	if (out != NULL) *out = v;
	return true;
}

static NSData *
ws_stocks_read_request_body(NSURLRequest *req)
{
	if (req == nil) return nil;
	if (req.HTTPBody != nil && req.HTTPBody.length > 0) {
		return req.HTTPBody;
	}
	NSInputStream *stream = req.HTTPBodyStream;
	if (stream == nil) return nil;
	NSMutableData *buf = [NSMutableData data];
	uint8_t chunk[4096];
	[stream open];
	while (buf.length < 262144u) {
		NSInteger n = [stream read:chunk maxLength:sizeof(chunk)];
		if (n <= 0) break;
		[buf appendBytes:chunk length:(NSUInteger)n];
	}
	[stream close];
	return buf;
}

static NSDictionary *
ws_stocks_fetch_yahoo_chart(NSString *sym, NSString *yRange, NSString *yInterval)
{
	if (!ws_nonempty_str(sym) || !ws_nonempty_str(yRange) || !ws_nonempty_str(yInterval)) {
		return nil;
	}
	NSString *cacheKey = [NSString stringWithFormat:@"%@|%@|%@", sym, yRange, yInterval];

	int64_t nowMs = ws_monotonic_ms();
	pthread_mutex_lock(&g_stocks_cache_mu);
	if (g_stocks_cache_map != nil) {
		NSDictionary *entry = g_stocks_cache_map[cacheKey];
		if ([entry isKindOfClass:[NSDictionary class]]) {
			NSNumber *tsNum = entry[@"ts"];
			NSDictionary *hit = entry[@"chart"];
			if ([tsNum isKindOfClass:[NSNumber class]] && [hit isKindOfClass:[NSDictionary class]]) {
				int64_t tsMs = [tsNum longLongValue];
				if (nowMs >= tsMs && (nowMs - tsMs) < WS_STOCKS_CACHE_TTL_MS) {
					pthread_mutex_unlock(&g_stocks_cache_mu);
					return hit;
				}
			}
		}
	}
	pthread_mutex_unlock(&g_stocks_cache_mu);

	NSMutableCharacterSet *allowed = [[NSCharacterSet URLPathAllowedCharacterSet] mutableCopy];
	[allowed removeCharactersInString:@"/?#&="];
	NSString *encSym = [sym stringByAddingPercentEncodingWithAllowedCharacters:allowed];
	if (encSym.length == 0) return nil;
	NSString *urlStr = [NSString stringWithFormat:
	    @"https://query1.finance.yahoo.com/v8/finance/chart/%@?range=%@&interval=%@&includePrePost=true",
	    encSym, yRange, yInterval];
	NSURL *yURL = [NSURL URLWithString:urlStr];
	if (yURL == nil) return nil;

	NSMutableURLRequest *yReq = [NSMutableURLRequest requestWithURL:yURL];
	yReq.HTTPMethod = @"GET";
	yReq.timeoutInterval = 10.0;
	[yReq setValue:@"Mozilla/5.0" forHTTPHeaderField:@"User-Agent"];
	[yReq setValue:@"application/json" forHTTPHeaderField:@"Accept"];
	[NSURLProtocol setProperty:@YES forKey:@"WSStocksBridgeHandled" inRequest:yReq];

	dispatch_semaphore_t sem = ws_stocks_fetch_sem();
	dispatch_semaphore_wait(sem, DISPATCH_TIME_FOREVER);
	long hst = 0;
	NSData *body = ws_sync_http_request_ms(ws_stocks_yahoo_session(), yReq, 10000LL, 2u * 1024u * 1024u, &hst);
	dispatch_semaphore_signal(sem);
	if (hst != 200 || body == nil || body.length == 0) {
		return nil;
	}

	id parsed = [NSJSONSerialization JSONObjectWithData:body options:0 error:nil];
	if (![parsed isKindOfClass:[NSDictionary class]]) return nil;
	id chartObj = ((NSDictionary *)parsed)[@"chart"];
	if (![chartObj isKindOfClass:[NSDictionary class]]) return nil;
	id resArr = ((NSDictionary *)chartObj)[@"result"];
	if (![resArr isKindOfClass:[NSArray class]] || [(NSArray *)resArr count] == 0) return nil;
	id first = ((NSArray *)resArr)[0];
	if (![first isKindOfClass:[NSDictionary class]]) return nil;
	NSDictionary *chartDict = (NSDictionary *)first;

	int64_t doneMs = ws_monotonic_ms();
	pthread_mutex_lock(&g_stocks_cache_mu);
	if (g_stocks_cache_map == nil) {
		g_stocks_cache_map = [NSMutableDictionary dictionaryWithCapacity:WS_STOCKS_CACHE_CAP];
	}
	if (g_stocks_cache_map[cacheKey] == nil && g_stocks_cache_map.count >= WS_STOCKS_CACHE_CAP) {
		NSString *oldestKey = nil;
		int64_t oldestTs = INT64_MAX;
		for (NSString *k in g_stocks_cache_map) {
			NSDictionary *e = g_stocks_cache_map[k];
			int64_t t = [e[@"ts"] isKindOfClass:[NSNumber class]] ? [e[@"ts"] longLongValue] : 0LL;
			if (t < oldestTs) {
				oldestTs = t;
				oldestKey = k;
			}
		}
		if (oldestKey != nil) {
			[g_stocks_cache_map removeObjectForKey:oldestKey];
		}
	}
	g_stocks_cache_map[cacheKey] = @{ @"ts": @(doneMs), @"chart": chartDict };
	pthread_mutex_unlock(&g_stocks_cache_mu);
	return chartDict;
}

static NSDictionary *
ws_stocks_build_quote_item(NSString *reqSym, NSDictionary *chartDict, bool wantChart)
{
	if (![chartDict isKindOfClass:[NSDictionary class]]) return nil;
	id metaObj = chartDict[@"meta"];
	if (![metaObj isKindOfClass:[NSDictionary class]]) return nil;
	NSDictionary *meta = (NSDictionary *)metaObj;

	NSString *sym = ws_nonempty_str(meta[@"symbol"]) ? (NSString *)meta[@"symbol"] : reqSym;
	if (!ws_nonempty_str(sym)) return nil;
	NSString *longName = ws_nonempty_str(meta[@"longName"]) ? (NSString *)meta[@"longName"] : nil;
	NSString *shortName = ws_nonempty_str(meta[@"shortName"]) ? (NSString *)meta[@"shortName"] : nil;
	NSString *name = longName != nil ? longName : (shortName != nil ? shortName : sym);
	NSString *sName = shortName != nil ? shortName : name;
	NSString *exchange = ws_nonempty_str(meta[@"fullExchangeName"])
	    ? (NSString *)meta[@"fullExchangeName"]
	    : (ws_nonempty_str(meta[@"exchangeName"]) ? (NSString *)meta[@"exchangeName"] : @"");
	NSString *symType = ws_stocks_normalize_sym_type(
	    [meta[@"instrumentType"] isKindOfClass:[NSString class]] ? (NSString *)meta[@"instrumentType"] : nil);
	NSString *currency = ws_nonempty_str(meta[@"currency"]) ? (NSString *)meta[@"currency"] : @"USD";
	NSString *tzCode = ws_nonempty_str(meta[@"timezone"]) ? (NSString *)meta[@"timezone"] : @"UTC";
	int64_t gmtOffset = [meta[@"gmtoffset"] isKindOfClass:[NSNumber class]]
	    ? [(NSNumber *)meta[@"gmtoffset"] longLongValue] : 0LL;
	int64_t mktTime = [meta[@"regularMarketTime"] isKindOfClass:[NSNumber class]]
	    ? [(NSNumber *)meta[@"regularMarketTime"] longLongValue] : (int64_t)time(NULL);
	NSString *nowIso = ws_stocks_iso8601_from_unix((int64_t)time(NULL));
	NSString *srcIso = ws_stocks_iso8601_from_unix(mktTime);

	double price = 0.0;
	bool hasPrice = ws_stocks_num_double(meta[@"regularMarketPrice"], &price);
	double prevClose = 0.0;
	bool hasPrev = ws_stocks_num_double(meta[@"chartPreviousClose"], &prevClose) ||
	               ws_stocks_num_double(meta[@"previousClose"], &prevClose);
	if (!hasPrev && hasPrice) {
		prevClose = price;
		hasPrev = true;
	}

	/* Sanitize OHLCV entries and derive day open/high/low fallbacks if needed */
	NSMutableArray<NSDictionary *> *entries = [NSMutableArray array];
	int64_t startTs = 0LL, endTs = 0LL;
	double firstOpen = 0.0;
	bool hasFirstOpen = false;
	id tsArrObj = chartDict[@"timestamp"];
	id indObj = chartDict[@"indicators"];
	NSDictionary *q0 = nil;
	if ([indObj isKindOfClass:[NSDictionary class]]) {
		id qArr = ((NSDictionary *)indObj)[@"quote"];
		if ([qArr isKindOfClass:[NSArray class]] && [(NSArray *)qArr count] > 0 &&
		    [((NSArray *)qArr)[0] isKindOfClass:[NSDictionary class]]) {
			q0 = (NSDictionary *)((NSArray *)qArr)[0];
		}
	}
	if ([tsArrObj isKindOfClass:[NSArray class]] && q0 != nil) {
		NSArray *tsArr = (NSArray *)tsArrObj;
		NSArray *opens = [q0[@"open"] isKindOfClass:[NSArray class]] ? (NSArray *)q0[@"open"] : nil;
		NSArray *highs = [q0[@"high"] isKindOfClass:[NSArray class]] ? (NSArray *)q0[@"high"] : nil;
		NSArray *lows = [q0[@"low"] isKindOfClass:[NSArray class]] ? (NSArray *)q0[@"low"] : nil;
		NSArray *closes = [q0[@"close"] isKindOfClass:[NSArray class]] ? (NSArray *)q0[@"close"] : nil;
		NSArray *vols = [q0[@"volume"] isKindOfClass:[NSArray class]] ? (NSArray *)q0[@"volume"] : nil;
		NSUInteger count = tsArr.count;
		for (NSUInteger i = 0u; i < count; i++) {
			if (![tsArr[i] isKindOfClass:[NSNumber class]]) continue;
			if (closes == nil || i >= closes.count) continue;
			double c = 0.0;
			if (!ws_stocks_num_double(closes[i], &c)) continue;
			int64_t ts = [(NSNumber *)tsArr[i] longLongValue];
			double o = c, h = c, l = c, v = 0.0;
			if (opens != nil && i < opens.count) (void)ws_stocks_num_double(opens[i], &o);
			if (highs != nil && i < highs.count) (void)ws_stocks_num_double(highs[i], &h);
			if (lows != nil && i < lows.count) (void)ws_stocks_num_double(lows[i], &l);
			if (vols != nil && i < vols.count && ws_stocks_num_double(vols[i], &v) && v < 0.0) {
				v = 0.0;
			}
			if (!hasFirstOpen) {
				firstOpen = o;
				hasFirstOpen = true;
			}
			if (startTs == 0LL || ts < startTs) startTs = ts;
			if (ts > endTs) endTs = ts;
			if (!hasPrice) {
				price = c;
			}
			if (wantChart) {
				[entries addObject:@{
					@"referenceDate": @(ts),
					@"open": @(o),
					@"high": @(h),
					@"low": @(l),
					@"close": @(c),
					@"volume": @(v),
				}];
			}
		}
	}

	/* Exchange status from currentTradingPeriod */
	NSString *exchStatus = @"CLOSED";
	int64_t regStart = 0LL, regEnd = 0LL;
	id ctpObj = meta[@"currentTradingPeriod"];
	if ([ctpObj isKindOfClass:[NSDictionary class]]) {
		NSDictionary *ctp = (NSDictionary *)ctpObj;
		int64_t nowSec = (int64_t)time(NULL);
		NSDictionary *pre = [ctp[@"pre"] isKindOfClass:[NSDictionary class]] ? (NSDictionary *)ctp[@"pre"] : nil;
		NSDictionary *reg = [ctp[@"regular"] isKindOfClass:[NSDictionary class]] ? (NSDictionary *)ctp[@"regular"] : nil;
		NSDictionary *post = [ctp[@"post"] isKindOfClass:[NSDictionary class]] ? (NSDictionary *)ctp[@"post"] : nil;
		if (reg != nil && [reg[@"start"] isKindOfClass:[NSNumber class]] && [reg[@"end"] isKindOfClass:[NSNumber class]]) {
			regStart = [(NSNumber *)reg[@"start"] longLongValue];
			regEnd = [(NSNumber *)reg[@"end"] longLongValue];
			if (nowSec >= regStart && nowSec <= regEnd) {
				exchStatus = @"OPEN";
			}
		}
		if ([exchStatus isEqualToString:@"CLOSED"] && pre != nil &&
		    [pre[@"start"] isKindOfClass:[NSNumber class]] && [pre[@"end"] isKindOfClass:[NSNumber class]]) {
			int64_t ps = [(NSNumber *)pre[@"start"] longLongValue];
			int64_t pe = [(NSNumber *)pre[@"end"] longLongValue];
			if (nowSec >= ps && nowSec <= pe) exchStatus = @"PRE_MARKET";
		}
		if ([exchStatus isEqualToString:@"CLOSED"] && post != nil &&
		    [post[@"start"] isKindOfClass:[NSNumber class]] && [post[@"end"] isKindOfClass:[NSNumber class]]) {
			int64_t ps = [(NSNumber *)post[@"start"] longLongValue];
			int64_t pe = [(NSNumber *)post[@"end"] longLongValue];
			if (nowSec >= ps && nowSec <= pe) exchStatus = @"AFTER_HOURS";
		}
	}

	NSMutableDictionary *qd = [NSMutableDictionary dictionary];
	if (isfinite(price)) qd[@"price"] = @(price);
	if (hasPrev && isfinite(price - prevClose)) qd[@"priceChange"] = @(price - prevClose);
	double dVal = 0.0;
	if (hasFirstOpen && isfinite(firstOpen)) qd[@"dayOpenPrice"] = @(firstOpen);
	if (ws_stocks_num_double(meta[@"regularMarketDayHigh"], &dVal)) qd[@"dayHighPrice"] = @(dVal);
	if (ws_stocks_num_double(meta[@"regularMarketDayLow"], &dVal)) qd[@"dayLowPrice"] = @(dVal);
	if (ws_stocks_num_double(meta[@"fiftyTwoWeekHigh"], &dVal)) qd[@"yearHighPrice"] = @(dVal);
	if (ws_stocks_num_double(meta[@"fiftyTwoWeekLow"], &dVal)) qd[@"yearLowPrice"] = @(dVal);
	if ([meta[@"regularMarketVolume"] isKindOfClass:[NSNumber class]]) {
		int64_t vol = [(NSNumber *)meta[@"regularMarketVolume"] longLongValue];
		qd[@"volume"] = @(vol >= 0LL ? vol : 0LL);
	}
	qd[@"currencyCode"] = currency;
	NSMutableCharacterSet *urlSymAllowed = [[NSCharacterSet URLPathAllowedCharacterSet] mutableCopy];
	[urlSymAllowed removeCharactersInString:@"/?#&="];
	NSString *encDetailSym = [sym stringByAddingPercentEncodingWithAllowedCharacters:urlSymAllowed];
	if (encDetailSym.length == 0) encDetailSym = @"AAPL";
	qd[@"detailsURL"] = [NSString stringWithFormat:@"https://finance.yahoo.com/quote/%@", encDetailSym];
	qd[@"exchangeStatus"] = exchStatus;
	qd[@"priceSource"] = @"GENERIC_REALTIME";
	qd[@"exchangeTimeZone"] = @{ @"offset": @(gmtOffset) };
	if (regStart > 0LL) qd[@"exchangeOpen"] = ws_stocks_iso8601_from_unix(regStart);
	if (regEnd > 0LL) qd[@"exchangeClose"] = ws_stocks_iso8601_from_unix(regEnd);

	NSMutableDictionary *item = [NSMutableDictionary dictionaryWithDictionary:@{
		@"symbol": sym,
		@"name": name,
		@"shortName": sName,
		@"compactName": sName,
		@"exchange": exchange,
		@"symbolType": symType,
		@"createdAt": nowIso,
		@"sourceCreatedAt": srcIso,
		@"quoteDetail": qd,
	}];

	if (wantChart) {
		if (startTs == 0LL) startTs = mktTime;
		if (endTs == 0LL) endTs = mktTime;
		NSMutableDictionary *ch = [NSMutableDictionary dictionaryWithDictionary:@{
			@"dateRange": @{ @"startDate": @(startTs), @"endDate": @(endTs) },
			@"entries": entries,
			@"marketTimeZone": @{ @"code": tzCode, @"offset": @(gmtOffset) },
		}];
		if (hasPrev && isfinite(prevClose)) {
			ch[@"previousClose"] = @(prevClose);
		}
		item[@"chart"] = ch;
	}
	return item;
}

static NSDictionary *
ws_stocks_build_sparkline_series(NSString *reqSym, NSDictionary *chartDict)
{
	if (![chartDict isKindOfClass:[NSDictionary class]]) return nil;
	NSDictionary *meta = [chartDict[@"meta"] isKindOfClass:[NSDictionary class]]
	    ? (NSDictionary *)chartDict[@"meta"] : @{};
	NSString *sym = ws_nonempty_str(meta[@"symbol"]) ? (NSString *)meta[@"symbol"] : reqSym;
	double prevClose = 0.0;
	if (!ws_stocks_num_double(meta[@"chartPreviousClose"], &prevClose)) {
		(void)ws_stocks_num_double(meta[@"previousClose"], &prevClose);
	}
	int64_t gmtOffset = [meta[@"gmtoffset"] isKindOfClass:[NSNumber class]]
	    ? [(NSNumber *)meta[@"gmtoffset"] longLongValue] : 0LL;

	NSMutableArray<NSDictionary *> *points = [NSMutableArray array];
	NSArray *tsArr = [chartDict[@"timestamp"] isKindOfClass:[NSArray class]]
	    ? (NSArray *)chartDict[@"timestamp"] : nil;
	NSArray *closes = nil;
	id indObj = chartDict[@"indicators"];
	if ([indObj isKindOfClass:[NSDictionary class]]) {
		id qArr = ((NSDictionary *)indObj)[@"quote"];
		if ([qArr isKindOfClass:[NSArray class]] && [(NSArray *)qArr count] > 0 &&
		    [((NSArray *)qArr)[0] isKindOfClass:[NSDictionary class]]) {
			id cObj = ((NSDictionary *)((NSArray *)qArr)[0])[@"close"];
			if ([cObj isKindOfClass:[NSArray class]]) closes = (NSArray *)cObj;
		}
	}
	if (tsArr != nil && closes != nil) {
		NSUInteger cnt = tsArr.count < closes.count ? tsArr.count : closes.count;
		for (NSUInteger i = 0u; i < cnt; i++) {
			if (![tsArr[i] isKindOfClass:[NSNumber class]]) continue;
			double c = 0.0;
			if (!ws_stocks_num_double(closes[i], &c)) continue;
			int64_t ts = [(NSNumber *)tsArr[i] longLongValue];
			[points addObject:@{
				@"ref": [NSString stringWithFormat:@"%lld", ts],
				@"v": @[ [NSString stringWithFormat:@"%.4f", c] ],
			}];
		}
	}
	return @{
		@"values-meta": @{ @"value": @[ @{ @"id": @"close" } ] },
		@"reference-meta": @{ @"type": @"Timestamp" },
		@"series": @{ @"p": points },
		@"meta": @{
			@"feature": @[
				@{ @"name": @"ticker", @"content": sym != nil ? sym : @"" },
				@{ @"name": @"previous_close", @"content": [NSString stringWithFormat:@"%.4f", prevClose] },
				@{ @"name": @"gmtoffset", @"content": [NSString stringWithFormat:@"%lld", gmtOffset] },
			],
		},
	};
}

static NSArray<NSString *> *
ws_stocks_extract_symbols(NSURLComponents *comps, NSString *path)
{
	NSMutableArray<NSString *> *syms = [NSMutableArray array];
	NSMutableSet<NSString *> *seen = [NSMutableSet set];
	for (NSURLQueryItem *qi in comps.queryItems) {
		NSString *n = qi.name != nil ? [qi.name lowercaseString] : @"";
		if (([n isEqualToString:@"symbols"] || [n isEqualToString:@"symbol"] ||
		     [n isEqualToString:@"tickers"] || [n isEqualToString:@"ticker"]) &&
		    qi.value.length > 0) {
			NSArray<NSString *> *parts = [qi.value componentsSeparatedByString:@","];
			for (NSString *p in parts) {
				NSString *s = [p stringByTrimmingCharactersInSet:[NSCharacterSet whitespaceAndNewlineCharacterSet]];
				if (s.length > 0 && ![seen containsObject:s]) {
					[seen addObject:s];
					[syms addObject:s];
				}
			}
		}
	}
	if (syms.count == 0 && path.length > 0) {
		NSRange r = [path rangeOfString:@"/quote/"];
		if (r.location != NSNotFound && NSMaxRange(r) < path.length) {
			NSString *tail = [path substringFromIndex:NSMaxRange(r)];
			NSArray<NSString *> *parts = [tail componentsSeparatedByString:@","];
			for (NSString *p in parts) {
				NSString *s = [p stringByTrimmingCharactersInSet:[NSCharacterSet whitespaceAndNewlineCharacterSet]];
				if (s.length > 0 && ![s containsString:@"/"] && ![seen containsObject:s]) {
					[seen addObject:s];
					[syms addObject:s];
				}
			}
		}
	}
	return syms;
}

@interface WSStocksBridgeURLProtocol : NSURLProtocol {
	volatile int _cancelled;
}
@end

@implementation WSStocksBridgeURLProtocol

+ (BOOL)canInitWithRequest:(NSURLRequest *)request
{
	if (!ws_stocks_bridge_active() || request == nil) {
		return NO;
	}
	if ([NSURLProtocol propertyForKey:@"WSStocksBridgeHandled" inRequest:request] != nil) {
		return NO;
	}
	NSURL *url = request.URL;
	NSString *host = url.host;
	NSString *path = url.path;
	if (host == nil || [host caseInsensitiveCompare:@"stocks-data-service.apple.com"] != NSOrderedSame) {
		return NO;
	}
	if (path != nil && [path hasPrefix:@"/resources/"]) {
		return NO;
	}
	return YES;
}

+ (NSURLRequest *)canonicalRequestForRequest:(NSURLRequest *)request
{
	return request;
}

- (void)stopLoading
{
	@synchronized(self) {
		__atomic_store_n(&_cancelled, 1, __ATOMIC_RELEASE);
	}
}

- (void)ws_deliverJSON:(NSDictionary *)obj status:(NSInteger)status
{
	if (__atomic_load_n(&_cancelled, __ATOMIC_ACQUIRE) != 0) return;
	NSData *jsonData = (obj != nil)
	    ? [NSJSONSerialization dataWithJSONObject:obj options:0 error:nil] : nil;
	if (jsonData == nil) {
		jsonData = [NSData dataWithBytes:"{}" length:2u];
	}
	NSURL *url = self.request.URL;
	if (url == nil) return;
	NSHTTPURLResponse *resp = [[NSHTTPURLResponse alloc]
	    initWithURL:url
	     statusCode:status
	    HTTPVersion:@"HTTP/1.1"
	   headerFields:@{
		@"Content-Type": @"application/json; charset=utf-8",
		@"Content-Length": [NSString stringWithFormat:@"%lu", (unsigned long)jsonData.length],
	   }];
	@synchronized(self) {
		if (__atomic_load_n(&_cancelled, __ATOMIC_ACQUIRE) != 0) return;
		id<NSURLProtocolClient> c = self.client;
		if (c == nil) return;
		[c URLProtocol:self didReceiveResponse:resp cacheStoragePolicy:NSURLCacheStorageNotAllowed];
		[c URLProtocol:self didLoadData:jsonData];
		[c URLProtocolDidFinishLoading:self];
	}
}

- (void)startLoading
{
	NSURLRequest *req = self.request;
	NSURL *url = req.URL;
	NSString *path = url.path != nil ? url.path : @"";
	NSURLComponents *comps = [NSURLComponents componentsWithURL:url resolvingAgainstBaseURL:NO];

	if (__atomic_fetch_add(&g_stocks_log_cnt, 1u, __ATOMIC_RELAXED) < 16u) {
		ws_log("waffle_store26: stocks_bridge\n");
	}

	/* POST /api/v1/sign: synthesize SDSSignResponse immediately */
	if ([path hasSuffix:@"/sign"]) {
		NSData *body = ws_stocks_read_request_body(req);
		NSMutableArray<NSDictionary *> *items = [NSMutableArray array];
		if (body.length > 0) {
			id parsed = [NSJSONSerialization JSONObjectWithData:body options:0 error:nil];
			if ([parsed isKindOfClass:[NSDictionary class]]) {
				id urlsObj = ((NSDictionary *)parsed)[@"urls"];
				if ([urlsObj isKindOfClass:[NSArray class]]) {
					for (id u in (NSArray *)urlsObj) {
						if (ws_nonempty_str(u)) {
							[items addObject:@{
								@"url": (NSString *)u,
								@"accessKey": @"waffle-stocks-bridge",
							}];
						}
					}
				}
			}
		}
		[self ws_deliverJSON:@{ @"signResponseItems": items } status:200];
		return;
	}

	dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{
		@autoreleasepool {
			if (__atomic_load_n(&self->_cancelled, __ATOMIC_ACQUIRE) != 0) return;

			/* GET /api/v1/quote */
			if ([path containsString:@"/quote"]) {
				NSArray<NSString *> *syms = ws_stocks_extract_symbols(comps, path);
				NSString *rawRange = nil;
				NSString *dataSet = nil;
				for (NSURLQueryItem *qi in comps.queryItems) {
					NSString *n = qi.name != nil ? [qi.name lowercaseString] : @"";
					if (([n isEqualToString:@"range"] || [n isEqualToString:@"chartrange"]) && qi.value.length > 0) {
						rawRange = qi.value;
					} else if ([n isEqualToString:@"dataset"] && qi.value.length > 0) {
						dataSet = [qi.value lowercaseString];
					}
				}
				NSString *yRange = @"1d", *yInt = @"5m";
				ws_stocks_map_range(rawRange, &yRange, &yInt);
				bool wantChart = (dataSet == nil || [dataSet containsString:@"chart"] || rawRange != nil);

				NSUInteger count = syms.count > 40u ? 40u : syms.count;
				NSMutableArray<id> *results = [NSMutableArray arrayWithCapacity:count];
				for (NSUInteger i = 0u; i < count; i++) [results addObject:[NSNull null]];

				if (count > 1u) {
					dispatch_group_t grp = dispatch_group_create();
					dispatch_queue_t q = dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0);
					for (NSUInteger i = 0u; i < count; i++) {
						NSString *sym = syms[i];
						dispatch_group_async(grp, q, ^{
							if (__atomic_load_n(&self->_cancelled, __ATOMIC_ACQUIRE) != 0) return;
							NSDictionary *ch = ws_stocks_fetch_yahoo_chart(sym, yRange, yInt);
							NSDictionary *qiDict = ws_stocks_build_quote_item(sym, ch, wantChart);
							if (qiDict != nil) {
								@synchronized(results) {
									results[i] = qiDict;
								}
							}
						});
					}
					dispatch_group_wait(grp, dispatch_time(DISPATCH_TIME_NOW, 12LL * NSEC_PER_SEC));
				} else if (count == 1u) {
					NSDictionary *ch = ws_stocks_fetch_yahoo_chart(syms[0], yRange, yInt);
					NSDictionary *qiDict = ws_stocks_build_quote_item(syms[0], ch, wantChart);
					if (qiDict != nil) results[0] = qiDict;
				}

				NSMutableArray<NSDictionary *> *quotes = [NSMutableArray arrayWithCapacity:count];
				@synchronized(results) {
					for (id obj in results) {
						if ([obj isKindOfClass:[NSDictionary class]]) [quotes addObject:(NSDictionary *)obj];
					}
				}
				[self ws_deliverJSON:@{
					@"quotes": quotes,
					@"sdsMetadata": ws_stocks_sds_metadata(),
				} status:200];
				return;
			}

			/* GET /sparklines */
			if ([path containsString:@"/sparklines"]) {
				NSArray<NSString *> *syms = ws_stocks_extract_symbols(comps, path);
				NSUInteger count = syms.count > 40u ? 40u : syms.count;
				NSMutableArray<id> *results = [NSMutableArray arrayWithCapacity:count];
				for (NSUInteger i = 0u; i < count; i++) [results addObject:[NSNull null]];

				dispatch_group_t grp = dispatch_group_create();
				dispatch_queue_t q = dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0);
				for (NSUInteger i = 0u; i < count; i++) {
					NSString *sym = syms[i];
					dispatch_group_async(grp, q, ^{
						if (__atomic_load_n(&self->_cancelled, __ATOMIC_ACQUIRE) != 0) return;
						NSDictionary *ch = ws_stocks_fetch_yahoo_chart(sym, @"1d", @"5m");
						NSDictionary *ser = ws_stocks_build_sparkline_series(sym, ch);
						if (ser != nil) {
							@synchronized(results) {
								results[i] = ser;
							}
						}
					});
				}
				dispatch_group_wait(grp, dispatch_time(DISPATCH_TIME_NOW, 12LL * NSEC_PER_SEC));

				NSMutableArray<NSDictionary *> *seriesArr = [NSMutableArray arrayWithCapacity:count];
				@synchronized(results) {
					for (id obj in results) {
						if ([obj isKindOfClass:[NSDictionary class]]) [seriesArr addObject:(NSDictionary *)obj];
					}
				}
				[self ws_deliverJSON:@{ @"data": @{ @"data-series": seriesArr } } status:200];
				return;
			}

			/* GET /api/v1/search */
			if ([path containsString:@"/search"]) {
				NSString *term = nil;
				for (NSURLQueryItem *qi in comps.queryItems) {
					NSString *n = qi.name != nil ? [qi.name lowercaseString] : @"";
					if (([n isEqualToString:@"query"] || [n isEqualToString:@"q"] ||
					     [n isEqualToString:@"term"]) && qi.value.length > 0) {
						term = qi.value;
						break;
					}
				}
				NSMutableArray<NSDictionary *> *items = [NSMutableArray array];
				if (term.length > 0) {
					NSURLComponents *yc = [[NSURLComponents alloc] init];
					yc.scheme = @"https";
					yc.host = @"query2.finance.yahoo.com";
					yc.path = @"/v1/finance/search";
					yc.queryItems = @[
						[NSURLQueryItem queryItemWithName:@"q" value:term],
						[NSURLQueryItem queryItemWithName:@"quotesCount" value:@"20"],
						[NSURLQueryItem queryItemWithName:@"newsCount" value:@"0"],
					];
					NSURL *yURL = yc.URL;
					if (yURL != nil) {
						NSMutableURLRequest *yReq = [NSMutableURLRequest requestWithURL:yURL];
						yReq.HTTPMethod = @"GET";
						yReq.timeoutInterval = 8.0;
						[yReq setValue:@"Mozilla/5.0" forHTTPHeaderField:@"User-Agent"];
						[yReq setValue:@"application/json" forHTTPHeaderField:@"Accept"];
						[NSURLProtocol setProperty:@YES forKey:@"WSStocksBridgeHandled" inRequest:yReq];
						long hst = 0;
						NSData *body = ws_sync_http_request_ms(ws_stocks_yahoo_session(), yReq, 8000LL, 1024u * 1024u, &hst);
						if (hst == 200 && body.length > 0) {
							id parsed = [NSJSONSerialization JSONObjectWithData:body options:0 error:nil];
							if ([parsed isKindOfClass:[NSDictionary class]]) {
								id quotesObj = ((NSDictionary *)parsed)[@"quotes"];
								if ([quotesObj isKindOfClass:[NSArray class]]) {
									for (id q in (NSArray *)quotesObj) {
										if (![q isKindOfClass:[NSDictionary class]]) continue;
										NSDictionary *qd = (NSDictionary *)q;
										NSString *sym = ws_nonempty_str(qd[@"symbol"]) ? (NSString *)qd[@"symbol"] : nil;
										if (sym == nil) continue;
										NSString *ln = ws_nonempty_str(qd[@"longname"]) ? (NSString *)qd[@"longname"] : nil;
										NSString *sn = ws_nonempty_str(qd[@"shortname"]) ? (NSString *)qd[@"shortname"] : nil;
										NSString *name = ln != nil ? ln : (sn != nil ? sn : sym);
										NSString *exch = ws_nonempty_str(qd[@"exchDisp"])
										    ? (NSString *)qd[@"exchDisp"]
										    : (ws_nonempty_str(qd[@"exchange"]) ? (NSString *)qd[@"exchange"] : @"");
										NSString *stype = ws_stocks_normalize_sym_type(
										    [qd[@"quoteType"] isKindOfClass:[NSString class]] ? (NSString *)qd[@"quoteType"] : nil);
										[items addObject:@{
											@"symbol": sym,
											@"name": name,
											@"shortName": sn != nil ? sn : name,
											@"compactName": sn != nil ? sn : sym,
											@"exchange": exch,
											@"symbolType": stype,
										}];
									}
								}
							}
						}
					}
				}
				[self ws_deliverJSON:@{ @"searchItems": items } status:200];
				return;
			}

			/* GET /api/v1/currencies */
			if ([path containsString:@"/currencies"]) {
				NSArray<NSString *> *syms = ws_stocks_extract_symbols(comps, path);
				NSMutableArray<NSDictionary *> *cItems = [NSMutableArray array];
				NSString *nowIso = ws_stocks_iso8601_from_unix((int64_t)time(NULL));
				for (NSString *rawPair in syms) {
					NSString *clean = [rawPair stringByReplacingOccurrencesOfString:@"=X" withString:@""];
					clean = [clean stringByReplacingOccurrencesOfString:@"-" withString:@""];
					if (clean.length < 6u) continue;
					NSString *cFrom = [[clean substringToIndex:3u] uppercaseString];
					NSString *cTo = [[clean substringWithRange:NSMakeRange(3u, 3u)] uppercaseString];
					NSString *ySym = [NSString stringWithFormat:@"%@%@=X", cFrom, cTo];
					NSDictionary *ch = ws_stocks_fetch_yahoo_chart(ySym, @"1d", @"5m");
					NSDictionary *meta = [ch[@"meta"] isKindOfClass:[NSDictionary class]]
					    ? (NSDictionary *)ch[@"meta"] : nil;
					double px = 0.0;
					if (meta != nil && ws_stocks_num_double(meta[@"regularMarketPrice"], &px)) {
						int64_t ts = [meta[@"regularMarketTime"] isKindOfClass:[NSNumber class]]
						    ? [(NSNumber *)meta[@"regularMarketTime"] longLongValue] : (int64_t)time(NULL);
						[cItems addObject:@{
							@"currencyFrom": cFrom,
							@"currencyTo": cTo,
							@"price": @(px),
							@"timestamp": ws_stocks_iso8601_from_unix(ts),
						}];
					}
				}
				[self ws_deliverJSON:@{
					@"currencyItems": cItems,
					@"createdAt": nowIso,
					@"sourceCreatedAt": nowIso,
					@"sdsMetadata": ws_stocks_sds_metadata(),
				} status:200];
				return;
			}

			/* GET /api/v1/news */
			if ([path containsString:@"/news"]) {
				NSArray<NSString *> *syms = ws_stocks_extract_symbols(comps, path);
				NSMutableArray<NSDictionary *> *newsItems = [NSMutableArray array];
				if (syms.count > 0) {
					NSURLComponents *yc = [[NSURLComponents alloc] init];
					yc.scheme = @"https";
					yc.host = @"query2.finance.yahoo.com";
					yc.path = @"/v1/finance/search";
					yc.queryItems = @[
						[NSURLQueryItem queryItemWithName:@"q" value:syms[0]],
						[NSURLQueryItem queryItemWithName:@"quotesCount" value:@"0"],
						[NSURLQueryItem queryItemWithName:@"newsCount" value:@"10"],
					];
					NSURL *yURL = yc.URL;
					if (yURL != nil) {
						NSMutableURLRequest *yReq = [NSMutableURLRequest requestWithURL:yURL];
						yReq.HTTPMethod = @"GET";
						yReq.timeoutInterval = 8.0;
						[yReq setValue:@"Mozilla/5.0" forHTTPHeaderField:@"User-Agent"];
						[yReq setValue:@"application/json" forHTTPHeaderField:@"Accept"];
						[NSURLProtocol setProperty:@YES forKey:@"WSStocksBridgeHandled" inRequest:yReq];
						long hst = 0;
						NSData *body = ws_sync_http_request_ms(ws_stocks_yahoo_session(), yReq, 8000LL, 1024u * 1024u, &hst);
						if (hst == 200 && body.length > 0) {
							id parsed = [NSJSONSerialization JSONObjectWithData:body options:0 error:nil];
							if ([parsed isKindOfClass:[NSDictionary class]]) {
								id nArr = ((NSDictionary *)parsed)[@"news"];
								if ([nArr isKindOfClass:[NSArray class]]) {
									for (id nObj in (NSArray *)nArr) {
										if (![nObj isKindOfClass:[NSDictionary class]]) continue;
										NSDictionary *nd = (NSDictionary *)nObj;
										NSString *title = ws_nonempty_str(nd[@"title"]) ? (NSString *)nd[@"title"] : nil;
										NSString *link = ws_nonempty_str(nd[@"link"]) ? (NSString *)nd[@"link"] : nil;
										if (title == nil || link == nil) continue;
										NSString *pub = ws_nonempty_str(nd[@"publisher"]) ? (NSString *)nd[@"publisher"] : @"Yahoo Finance";
										int64_t pts = [nd[@"providerPublishTime"] isKindOfClass:[NSNumber class]]
										    ? [(NSNumber *)nd[@"providerPublishTime"] longLongValue] : (int64_t)time(NULL);
										[newsItems addObject:@{
											@"provider": pub,
											@"publishDate": ws_stocks_iso8601_from_unix(pts),
											@"summary": title,
											@"title": title,
											@"url": link,
										}];
									}
								}
							}
						}
					}
				}
				[self ws_deliverJSON:@{
					@"newsItems": newsItems,
					@"sdsMetadata": ws_stocks_sds_metadata(),
				} status:200];
				return;
			}

			[self ws_deliverJSON:@{} status:200];
		}
	});
}

@end

static void
ws_attach_stocks_protocol(id cfg)
{
	if (!ws_stocks_bridge_active() || cfg == nil ||
	    ![cfg isKindOfClass:[NSURLSessionConfiguration class]]) {
		return;
	}
	NSURLSessionConfiguration *sc = (NSURLSessionConfiguration *)cfg;
	Class protoCls = [WSStocksBridgeURLProtocol class];
	NSArray<Class> *existing = sc.protocolClasses;
	if (existing != nil && [existing containsObject:protoCls]) {
		return;
	}
	NSMutableArray<Class> *list = [NSMutableArray arrayWithCapacity:(existing != nil ? existing.count : 0u) + 1u];
	[list addObject:protoCls];
	if (existing != nil) {
		[list addObjectsFromArray:existing];
	}
	sc.protocolClasses = list;
}

/* ============================================================================
 * PART 3B: Settings -> Battery 24h Usage Graph, Battery Health & Row Icon Fallback
 *   Strictly gated to g_is_preferences (Preferences).
 *   Resolves IOKit lazily via dlopen and UIKit via objc_getClass (zero PrivateFrameworks).
 * ============================================================================ */

static volatile int g_bui_fallback_logged = 0;
static volatile int g_bui_image_logged = 0;
static volatile int g_bui_health_logged = 0;
static volatile int g_bui_icon_logged = 0;

typedef struct {
	int current_capacity;
	int is_charging;
	int max_capacity_percent;
	int cycle_count;
	int design_capacity;
	int nominal_charge_capacity;
	int raw_max_capacity;
	int64_t manufacture_date;
	int64_t sample_wall_sec;
} ws_battery_health_t;

static bool
ws_cfdict_read_int(CFDictionaryRef d, CFStringRef key, int *out)
{
	if (d == NULL || key == NULL || out == NULL) return false;
	CFTypeRef v = CFDictionaryGetValue(d, key);
	if (v != NULL && CFGetTypeID(v) == CFNumberGetTypeID()) {
		int64_t tmp = 0;
		if (CFNumberGetValue((CFNumberRef)v, kCFNumberSInt64Type, &tmp)) {
			if (tmp >= INT32_MIN && tmp <= INT32_MAX) {
				*out = (int)tmp;
				return true;
			}
		}
	}
	return false;
}

static bool
ws_cfdict_read_i64(CFDictionaryRef d, CFStringRef key, int64_t *out)
{
	if (d == NULL || key == NULL || out == NULL) return false;
	CFTypeRef v = CFDictionaryGetValue(d, key);
	if (v != NULL && CFGetTypeID(v) == CFNumberGetTypeID()) {
		int64_t tmp = 0;
		if (CFNumberGetValue((CFNumberRef)v, kCFNumberSInt64Type, &tmp)) {
			*out = tmp;
			return true;
		}
	}
	return false;
}

static void
ws_read_live_battery(int *out_level, int *out_charging)
{
	typedef CFTypeRef (*iops_copy_info_fn)(void);
	typedef CFArrayRef (*iops_copy_list_fn)(CFTypeRef);
	typedef CFDictionaryRef (*iops_get_desc_fn)(CFTypeRef, CFTypeRef);
	static iops_copy_info_fn fn_info = NULL;
	static iops_copy_list_fn fn_list = NULL;
	static iops_get_desc_fn fn_desc = NULL;
	static dispatch_once_t onceToken;
	dispatch_once(&onceToken, ^{
		void *h = dlopen("/System/Library/Frameworks/IOKit.framework/IOKit", RTLD_LAZY | RTLD_LOCAL);
		if (h != NULL) {
			fn_info = (iops_copy_info_fn)dlsym(h, "IOPSCopyPowerSourcesInfo");
			fn_list = (iops_copy_list_fn)dlsym(h, "IOPSCopyPowerSourcesList");
			fn_desc = (iops_get_desc_fn)dlsym(h, "IOPSGetPowerSourceDescription");
		}
	});
	int level = -1;
	int charging = -1;
	if (fn_info != NULL && fn_list != NULL && fn_desc != NULL) {
		CFTypeRef info = fn_info();
		if (info != NULL) {
			CFArrayRef list = fn_list(info);
			if (list != NULL) {
				if (CFArrayGetCount(list) > 0) {
					CFDictionaryRef d = fn_desc(info, CFArrayGetValueAtIndex(list, 0));
					if (d != NULL) {
						CFTypeRef v = CFDictionaryGetValue(d, CFSTR("Current Capacity"));
						if (v != NULL && CFGetTypeID(v) == CFNumberGetTypeID()) {
							int tmp = -1;
							if (CFNumberGetValue((CFNumberRef)v, kCFNumberIntType, &tmp) &&
							    tmp >= 0 && tmp <= 100) {
								level = tmp;
							}
						}
						v = CFDictionaryGetValue(d, CFSTR("Is Charging"));
						if (v != NULL && CFGetTypeID(v) == CFBooleanGetTypeID()) {
							charging = CFBooleanGetValue((CFBooleanRef)v) ? 1 : 0;
						}
					}
				}
				CFRelease(list);
			}
			CFRelease(info);
		}
	}
	if (out_level != NULL) *out_level = level;
	if (out_charging != NULL) *out_charging = charging;
}

static void
ws_read_battery_snapshot_uncached(ws_battery_health_t *out)
{
	typedef CFMutableDictionaryRef (*io_svc_matching_fn)(const char *);
	typedef uint32_t (*io_svc_get_matching_fn)(mach_port_t, CFDictionaryRef);
	typedef kern_return_t (*io_reg_create_props_fn)(uint32_t, CFMutableDictionaryRef *, CFAllocatorRef, uint32_t);
	typedef kern_return_t (*io_obj_release_fn)(uint32_t);
	static io_svc_matching_fn fn_matching = NULL;
	static io_svc_get_matching_fn fn_get_svc = NULL;
	static io_reg_create_props_fn fn_create_props = NULL;
	static io_obj_release_fn fn_release = NULL;
	static dispatch_once_t onceToken;
	dispatch_once(&onceToken, ^{
		void *h = dlopen("/System/Library/Frameworks/IOKit.framework/IOKit", RTLD_LAZY | RTLD_LOCAL);
		if (h != NULL) {
			fn_matching = (io_svc_matching_fn)dlsym(h, "IOServiceMatching");
			fn_get_svc = (io_svc_get_matching_fn)dlsym(h, "IOServiceGetMatchingService");
			fn_create_props = (io_reg_create_props_fn)dlsym(h, "IORegistryEntryCreateCFProperties");
			fn_release = (io_obj_release_fn)dlsym(h, "IOObjectRelease");
		}
	});

	memset(out, 0, sizeof(*out));
	out->current_capacity = -1;
	out->is_charging = -1;
	out->cycle_count = -1; /* a reported zero is meaningful */

	int explicit_pct = 0;
	if (fn_matching != NULL && fn_get_svc != NULL && fn_create_props != NULL && fn_release != NULL) {
		/* Prefer the internal battery on systems with multiple power sources. */
		CFMutableDictionaryRef match = fn_matching("AppleSmartBattery");
		uint32_t svc = match != NULL ? fn_get_svc(0u, match) : 0u;
		if (svc == 0u) {
			match = fn_matching("IOPMPowerSource");
			if (match != NULL) svc = fn_get_svc(0u, match);
		}
		if (svc != 0u) {
			CFMutableDictionaryRef props = NULL;
			if (fn_create_props(svc, &props, kCFAllocatorDefault, 0u) == KERN_SUCCESS && props != NULL) {
				int tmp = 0;
				if (ws_cfdict_read_int(props, CFSTR("CurrentCapacity"), &tmp) &&
				    tmp >= 0 && tmp <= 100) {
					out->current_capacity = tmp;
				}
				CFTypeRef chg = CFDictionaryGetValue(props, CFSTR("IsCharging"));
				if (chg != NULL && CFGetTypeID(chg) == CFBooleanGetTypeID()) {
					out->is_charging = CFBooleanGetValue((CFBooleanRef)chg) ? 1 : 0;
				}
				(void)ws_cfdict_read_int(props, CFSTR("MaximumCapacityPercent"), &explicit_pct);
				(void)ws_cfdict_read_int(props, CFSTR("CycleCount"), &out->cycle_count);
				(void)ws_cfdict_read_int(props, CFSTR("DesignCapacity"), &out->design_capacity);
				(void)ws_cfdict_read_int(props, CFSTR("NominalChargeCapacity"), &out->nominal_charge_capacity);
				(void)ws_cfdict_read_int(props, CFSTR("AppleRawMaxCapacity"), &out->raw_max_capacity);
				(void)ws_cfdict_read_i64(props, CFSTR("ManufactureDate"), &out->manufacture_date);

				CFTypeRef bd = CFDictionaryGetValue(props, CFSTR("BatteryData"));
				if (bd != NULL && CFGetTypeID(bd) == CFDictionaryGetTypeID()) {
					CFDictionaryRef bdict = (CFDictionaryRef)bd;
					if (explicit_pct <= 0 || explicit_pct > 100) {
						(void)ws_cfdict_read_int(bdict, CFSTR("MaximumCapacityPercent"), &explicit_pct);
					}
					if (out->cycle_count < 0) {
						(void)ws_cfdict_read_int(bdict, CFSTR("CycleCount"), &out->cycle_count);
					}
					int dcap = 0;
					if (out->design_capacity <= 0 && ws_cfdict_read_int(bdict, CFSTR("DesignCapacity"), &dcap) && dcap > 0) {
						out->design_capacity = dcap;
					}
					if (out->nominal_charge_capacity <= 0) {
						(void)ws_cfdict_read_int(bdict, CFSTR("NominalChargeCapacity"), &out->nominal_charge_capacity);
					}
					if (out->raw_max_capacity <= 0) {
						(void)ws_cfdict_read_int(bdict, CFSTR("AppleRawMaxCapacity"), &out->raw_max_capacity);
					}
					if (out->manufacture_date <= 0) {
						(void)ws_cfdict_read_i64(bdict, CFSTR("ManufactureDate"), &out->manufacture_date);
					}
					int bmax = 0;
					if (out->raw_max_capacity <= 0 &&
					    ws_cfdict_read_int(bdict, CFSTR("MaxCapacity"), &bmax) && bmax > 100) {
						out->raw_max_capacity = bmax;
					}
				}
				CFRelease(props);
			}
			fn_release(svc);
		}
	}
	/* IORegistry usually supplies both. Avoid another power-source IPC unless
	 * it is needed, and don't overwrite an authoritative zero or false. */
	if (out->current_capacity < 0 || out->is_charging < 0) {
		int level = -1, charging = -1;
		ws_read_live_battery(&level, &charging);
		if (out->current_capacity < 0) out->current_capacity = level;
		if (out->is_charging < 0) out->is_charging = charging;
	}
	if (out->cycle_count < 0) out->cycle_count = -1;
	out->max_capacity_percent = ws_compute_battery_health_pct(
	    explicit_pct, out->nominal_charge_capacity, out->raw_max_capacity, out->design_capacity);
	out->sample_wall_sec = (int64_t)time(NULL);
}

/* Settings asks for multiple battery fields during a single layout pass.
 * Keep the last sample for at most 250 ms, including unavailable results.
 * The mutex protects value copies only: never hold it across IORegistry/IOPS. */
#define WS_BATTERY_SNAPSHOT_TTL_MS 250LL
static pthread_mutex_t g_battery_sample_mu = PTHREAD_MUTEX_INITIALIZER;
static ws_battery_health_t g_battery_sample;
static int64_t g_battery_sample_started_ms;
static bool g_battery_sample_valid;

static void
ws_read_live_battery_health(ws_battery_health_t *out)
{
	int64_t started = ws_monotonic_ms();
	pthread_mutex_lock(&g_battery_sample_mu);
	if (g_battery_sample_valid && started >= g_battery_sample_started_ms &&
	    started - g_battery_sample_started_ms < WS_BATTERY_SNAPSHOT_TTL_MS) {
		*out = g_battery_sample;
		pthread_mutex_unlock(&g_battery_sample_mu);
		return;
	}
	pthread_mutex_unlock(&g_battery_sample_mu);
	ws_read_battery_snapshot_uncached(out);
	int64_t ended = ws_monotonic_ms();

	/* Don't cache a slow read or let an older concurrent query overwrite
	 * a more recent one. A clock rollback also invalidates the cached age. */
	if (ended < started || ended - started >= WS_BATTERY_SNAPSHOT_TTL_MS) return;
	pthread_mutex_lock(&g_battery_sample_mu);
	if (!g_battery_sample_valid || started >= g_battery_sample_started_ms ||
	    g_battery_sample_started_ms > ended) {
		g_battery_sample = *out;
		g_battery_sample_started_ms = started;
		g_battery_sample_valid = true;
	}
	pthread_mutex_unlock(&g_battery_sample_mu);
}

static bool
ws_mach_service_available(const char *svc_name)
{
	if (svc_name == NULL || svc_name[0] == '\0') return false;
	mach_port_t bp = bootstrap_port;
	bool dealloc_bp = false;
	if (bp == MACH_PORT_NULL) {
		if (task_get_special_port(mach_task_self(), TASK_BOOTSTRAP_PORT, &bp) == KERN_SUCCESS &&
		    bp != MACH_PORT_NULL) {
			dealloc_bp = true;
		}
	}
	bool avail = false;
	if (bp != MACH_PORT_NULL) {
		mach_port_t port = MACH_PORT_NULL;
		kern_return_t kr = ws_real_bootstrap_look_up(bp, svc_name, &port);
		if (kr == KERN_SUCCESS) {
			avail = true;
			if (port != MACH_PORT_NULL) {
				(void)mach_port_deallocate(mach_task_self(), port);
			}
		}
	}
	if (dealloc_bp) {
		(void)mach_port_deallocate(mach_task_self(), bp);
	}
	return avail;
}

static bool
ws_powerlog_helper_available(void)
{
	return ws_mach_service_available("com.apple.powerlogHelperd.XPCService.xpc");
}

static bool
ws_powerui_should_fallback(void)
{
	/* PowerUIAgent registers com.apple.powerui.smartChargeManager; fall back when
	 * that service is absent OR when powerlogHelperd is absent so Settings never spins. */
	return g_is_preferences &&
	    (!ws_mach_service_available("com.apple.powerui.smartChargeManager") ||
	     !ws_powerlog_helper_available());
}

static NSDictionary *
ws_health_fields(const ws_battery_health_t *bh)
{
	NSMutableDictionary *d = [NSMutableDictionary dictionaryWithCapacity:6];
	if (bh->max_capacity_percent > 0) d[@"MaximumCapacityPercent"] = @(bh->max_capacity_percent);
	if (bh->cycle_count >= 0) d[@"CycleCount"] = @(bh->cycle_count);
	if (bh->design_capacity > 0) d[@"DesignCapacity"] = @(bh->design_capacity);
	if (bh->nominal_charge_capacity > 0) d[@"NominalChargeCapacity"] = @(bh->nominal_charge_capacity);
	if (bh->raw_max_capacity > 0) d[@"AppleRawMaxCapacity"] = @(bh->raw_max_capacity);
	if (bh->manufacture_date > 0) d[@"ManufactureDate"] = @(bh->manufacture_date);
	return [d copy];
}

static NSDictionary *
ws_battery_response_for_sample(const ws_battery_health_t *bh)
{
	double now = (double)time(NULL);
	/* Power sources supply a snapshot, not past levels, last charge, or usage. */
	NSArray *levels = @[];
	if (bh->current_capacity >= 0 && bh->current_capacity <= 100 && bh->sample_wall_sec > 0) {
		NSMutableDictionary *sample = [@{@"PLBatteryUITimestampKey": @(bh->sample_wall_sec),
		    @"PLBatteryUIBatteryLevelsKey": @(bh->current_capacity)} mutableCopy];
		if (bh->is_charging >= 0) sample[@"PLBatteryUIChargingStateKey"] = @(bh->is_charging);
		levels = @[sample];
	}
	return @{
		@"PLBatteryUIXPCVersionKey": @1.0,
		@"PLBatteryUIQueryTime": @(now),
		@"PLBatteryUIAppArrayKey": @[],
		@"PLBatteryUISuggestionArrayKey": @[],
		@"PLBatteryUIBatteryHealthKey": ws_health_fields(bh),
		@"PLBatteryUIGraph24hrs": @{
			@"PLBatteryUIAppArrayKey": @[],
			@"PLBatteryUIGraphKey": @{
				@"PLBatteryUIBatteryLevelsKey": levels,
				@"PLBatteryUIQueryTime": @(now),
				@"PLBatteryUIGraphScreenOnArrayKey": @[],
				@"PLBatteryUIGraphScreenOffArrayKey": @[],
			},
		},
		@"PLBatteryUIGraphDays": @{
			@"PLBatteryUIAppArrayKey": @[],
			@"PLBatteryUIGraphKey": @{
				@"PLBatteryUIBatteryLevelsKey": @[],
				@"PLBatteryUIQueryTime": @(now),
			},
		},
	};
}

static NSDictionary *
ws_make_battery_fallback_response(void)
{
	ws_battery_health_t bh;
	ws_read_live_battery_health(&bh);
	return ws_battery_response_for_sample(&bh);
}

static void (*orig_bui_run_query)(id, SEL);
static void
hook_bui_run_query(id self, SEL cmd)
{
	if (g_is_preferences && !ws_powerlog_helper_available()) {
		SEL setResSel = sel_registerName("setQueryResult:");
		if ([self respondsToSelector:setResSel]) {
			((void (*)(id, SEL, id))objc_msgSend)(self, setResSel, ws_make_battery_fallback_response());
			if (__atomic_exchange_n(&g_bui_fallback_logged, 1, __ATOMIC_ACQ_REL) == 0) {
				ws_log("waffle_store26(Preferences): BatteryUsageUI fallback active (powerlogHelperd absent)\n");
			}
			return;
		}
		/* Unknown controller ABI: do not swallow its original query. */
	}
	__typeof__(orig_bui_run_query) orig = WS_LOAD_ORIG(orig_bui_run_query);
	if (orig != NULL) orig(self, cmd);
}

/* The original fallback generated the snapshot inside its main-queue
 * callback. Move blocking power-source reads to a serial worker but preserve
 * UI completion order and main-thread affinity. */
static dispatch_queue_t
ws_battery_query_queue(void)
{
	static dispatch_queue_t queue;
	static dispatch_once_t onceToken;
	dispatch_once(&onceToken, ^{
		queue = dispatch_queue_create("org.annibale.battery.snapshot",
		    dispatch_queue_attr_make_with_qos_class(DISPATCH_QUEUE_SERIAL, QOS_CLASS_USER_INITIATED, 0));
	});
	return queue;
}

static void (*orig_bui_query_backend)(id, SEL, id, void (^)(id));
static void
hook_bui_query_backend(id self, SEL cmd, id query, void (^completion)(id))
{
	if (g_is_preferences && !ws_powerlog_helper_available()) {
		if (__atomic_exchange_n(&g_bui_fallback_logged, 1, __ATOMIC_ACQ_REL) == 0) {
			ws_log("waffle_store26(Preferences): BatteryUsageUI fallback active (powerlogHelperd absent)\n");
		}
		if (completion != nil) {
			void (^cb)(id) = [completion copy];
			dispatch_async(ws_battery_query_queue(), ^{
				@autoreleasepool {
					NSDictionary *response = ws_make_battery_fallback_response();
					dispatch_async(dispatch_get_main_queue(), ^{ cb(response); });
				}
			});
			return;
		}
		/* A call without a completion should keep its original side effects. */
	}
	__typeof__(orig_bui_query_backend) orig = WS_LOAD_ORIG(orig_bui_query_backend);
	if (orig != NULL) orig(self, cmd, query, completion);
}

/* ---- Battery Health UI live IORegistry fallback hooks (Preferences only) ---- */

static bool
ws_bh_is_int_encoding(const char *enc)
{
	if (enc == NULL) return false;
	char c = enc[0];
	return c == 'q' || c == 'i' || c == 'l' || c == 'Q' || c == 'I';
}

/* A scalar cycle count uses -1 for unavailable. Leave unsigned native
 * accessors alone: encoding that sentinel there would show billions of cycles. */
static bool
ws_bh_cycle_scalar_supported(const char *selector, char encoding)
{
	if (strcmp(selector, "batteryCycleCount") && strcmp(selector, "cycleCount") &&
	    strcmp(selector, "getChargeCycles") && strcmp(selector, "chargeCycles")) return true;
	return encoding == 'q' || encoding == 'i' || encoding == 'l' || encoding == 's';
}

static void
ws_log_bh_fallback_once(const ws_battery_health_t *bh)
{
	if (__atomic_exchange_n(&g_bui_health_logged, 1, __ATOMIC_ACQ_REL) == 0) {
		char lbuf[160];
		snprintf(lbuf, sizeof(lbuf),
		    "waffle_store26(Preferences): BatteryHealth live IORegistry fallback max=%d%% cycles=%d design=%d\n",
		    bh->max_capacity_percent, bh->cycle_count, bh->design_capacity);
		ws_log(lbuf);
	}
}

static id (*orig_bh_max_cap_obj)(id, SEL);
static id
hook_bh_max_cap_obj(id self, SEL cmd)
{
	__typeof__(orig_bh_max_cap_obj) orig = WS_LOAD_ORIG(orig_bh_max_cap_obj);
	bool offline = g_is_preferences && !ws_powerlog_helper_available();
	id v = !offline && orig != NULL ? orig(self, cmd) : nil;
	if (g_is_preferences &&
	    (v == nil || ![v isKindOfClass:[NSNumber class]] || [(NSNumber *)v integerValue] <= 0 ||
	     offline)) {
		ws_battery_health_t bh;
		ws_read_live_battery_health(&bh);
		ws_log_bh_fallback_once(&bh);
		return bh.max_capacity_percent > 0 ? @(bh.max_capacity_percent) : nil;
	}
	return v;
}

static NSInteger (*orig_bh_max_cap)(id, SEL);
static NSInteger
hook_bh_max_cap(id self, SEL cmd)
{
	__typeof__(orig_bh_max_cap) orig = WS_LOAD_ORIG(orig_bh_max_cap);
	bool offline = g_is_preferences && !ws_powerlog_helper_available();
	NSInteger v = !offline && orig != NULL ? orig(self, cmd) : 0;
	if (g_is_preferences && (v <= 0 || offline)) {
		ws_battery_health_t bh;
		ws_read_live_battery_health(&bh);
		ws_log_bh_fallback_once(&bh);
		return (NSInteger)bh.max_capacity_percent;
	}
	return v;
}

static id (*orig_bh_cycle_count_obj)(id, SEL);
static id
hook_bh_cycle_count_obj(id self, SEL cmd)
{
	__typeof__(orig_bh_cycle_count_obj) orig = WS_LOAD_ORIG(orig_bh_cycle_count_obj);
	bool offline = g_is_preferences && !ws_powerlog_helper_available();
	id v = !offline && orig != NULL ? orig(self, cmd) : nil;
	if (g_is_preferences &&
	    (v == nil || ![v isKindOfClass:[NSNumber class]] || [(NSNumber *)v integerValue] < 0 ||
	     offline)) {
		ws_battery_health_t bh;
		ws_read_live_battery_health(&bh);
		ws_log_bh_fallback_once(&bh);
		return bh.cycle_count >= 0 ? @(bh.cycle_count) : nil;
	}
	return v;
}

static NSInteger (*orig_bh_cycle_count)(id, SEL);
static NSInteger
hook_bh_cycle_count(id self, SEL cmd)
{
	__typeof__(orig_bh_cycle_count) orig = WS_LOAD_ORIG(orig_bh_cycle_count);
	bool offline = g_is_preferences && !ws_powerlog_helper_available();
	NSInteger v = !offline && orig != NULL ? orig(self, cmd) : -1;
	if (g_is_preferences && (v < 0 || offline)) {
		ws_battery_health_t bh;
		ws_read_live_battery_health(&bh);
		ws_log_bh_fallback_once(&bh);
		return (NSInteger)bh.cycle_count;
	}
	return v;
}

static id (*orig_bh_cycles_obj)(id, SEL);
static id
hook_bh_cycles_obj(id self, SEL cmd)
{
	__typeof__(orig_bh_cycles_obj) orig = WS_LOAD_ORIG(orig_bh_cycles_obj);
	bool offline = g_is_preferences && !ws_powerlog_helper_available();
	id v = !offline && orig != NULL ? orig(self, cmd) : nil;
	if (g_is_preferences &&
	    (v == nil || ![v isKindOfClass:[NSNumber class]] || [(NSNumber *)v integerValue] < 0 ||
	     offline)) {
		ws_battery_health_t bh;
		ws_read_live_battery_health(&bh);
		ws_log_bh_fallback_once(&bh);
		return bh.cycle_count >= 0 ? @(bh.cycle_count) : nil;
	}
	return v;
}

static NSInteger (*orig_bh_cycles)(id, SEL);
static NSInteger
hook_bh_cycles(id self, SEL cmd)
{
	__typeof__(orig_bh_cycles) orig = WS_LOAD_ORIG(orig_bh_cycles);
	bool offline = g_is_preferences && !ws_powerlog_helper_available();
	NSInteger v = !offline && orig != NULL ? orig(self, cmd) : -1;
	if (g_is_preferences && (v < 0 || offline)) {
		ws_battery_health_t bh;
		ws_read_live_battery_health(&bh);
		ws_log_bh_fallback_once(&bh);
		return (NSInteger)bh.cycle_count;
	}
	return v;
}

static BOOL (*orig_bh_data_ready)(id, SEL);
static BOOL
hook_bh_data_ready(id self, SEL cmd)
{
	if (g_is_preferences && !ws_powerlog_helper_available()) {
		ws_battery_health_t bh;
		ws_read_live_battery_health(&bh);
		return bh.max_capacity_percent > 0 || bh.cycle_count >= 0;
	}
	__typeof__(orig_bh_data_ready) orig = WS_LOAD_ORIG(orig_bh_data_ready);
	return orig != NULL ? orig(self, cmd) : NO;
}

static id (*orig_bhds_max_cap_obj)(id, SEL);
static id
hook_bhds_max_cap_obj(id self, SEL cmd)
{
	__typeof__(orig_bhds_max_cap_obj) orig = WS_LOAD_ORIG(orig_bhds_max_cap_obj);
	bool offline = g_is_preferences && !ws_powerlog_helper_available();
	id v = !offline && orig != NULL ? orig(self, cmd) : nil;
	if (g_is_preferences &&
	    (v == nil || ![v isKindOfClass:[NSNumber class]] || [(NSNumber *)v integerValue] <= 0 ||
	     offline)) {
		ws_battery_health_t bh;
		ws_read_live_battery_health(&bh);
		ws_log_bh_fallback_once(&bh);
		return bh.max_capacity_percent > 0 ? @(bh.max_capacity_percent) : nil;
	}
	return v;
}

static NSInteger (*orig_bhds_max_cap)(id, SEL);
static NSInteger
hook_bhds_max_cap(id self, SEL cmd)
{
	__typeof__(orig_bhds_max_cap) orig = WS_LOAD_ORIG(orig_bhds_max_cap);
	bool offline = g_is_preferences && !ws_powerlog_helper_available();
	NSInteger v = !offline && orig != NULL ? orig(self, cmd) : 0;
	if (g_is_preferences && (v <= 0 || offline)) {
		ws_battery_health_t bh;
		ws_read_live_battery_health(&bh);
		ws_log_bh_fallback_once(&bh);
		return (NSInteger)bh.max_capacity_percent;
	}
	return v;
}

static id (*orig_bhds_cycles_obj)(id, SEL);
static id
hook_bhds_cycles_obj(id self, SEL cmd)
{
	__typeof__(orig_bhds_cycles_obj) orig = WS_LOAD_ORIG(orig_bhds_cycles_obj);
	bool offline = g_is_preferences && !ws_powerlog_helper_available();
	id v = !offline && orig != NULL ? orig(self, cmd) : nil;
	if (g_is_preferences &&
	    (v == nil || ![v isKindOfClass:[NSNumber class]] || [(NSNumber *)v integerValue] < 0 ||
	     offline)) {
		ws_battery_health_t bh;
		ws_read_live_battery_health(&bh);
		ws_log_bh_fallback_once(&bh);
		return bh.cycle_count >= 0 ? @(bh.cycle_count) : nil;
	}
	return v;
}

static NSInteger (*orig_bhds_cycles)(id, SEL);
static NSInteger
hook_bhds_cycles(id self, SEL cmd)
{
	__typeof__(orig_bhds_cycles) orig = WS_LOAD_ORIG(orig_bhds_cycles);
	bool offline = g_is_preferences && !ws_powerlog_helper_available();
	NSInteger v = !offline && orig != NULL ? orig(self, cmd) : -1;
	if (g_is_preferences && (v < 0 || offline)) {
		ws_battery_health_t bh;
		ws_read_live_battery_health(&bh);
		ws_log_bh_fallback_once(&bh);
		return (NSInteger)bh.cycle_count;
	}
	return v;
}

/* ---- PLClientLogger, CoreRepairKit, PowerUISmartChargeClient & Dynamic BatteryHealth Discovery ---- */

static volatile int g_pl_logger_logged = 0;
static volatile int g_pui_fallback_logged = 0;

static NSDictionary *
ws_make_powerlog_query_fallback(void)
{
	ws_battery_health_t bh;
	ws_read_live_battery_health(&bh);
	NSMutableDictionary *d = [ws_battery_response_for_sample(&bh) mutableCopy];
	/* Both dictionary shapes must reflect exactly the same IORegistry sample. */
	[d addEntriesFromDictionary:d[@"PLBatteryUIBatteryHealthKey"]];
	return [d copy];
}

static id (*orig_pl_query_client)(id, SEL, short, id, id);
static id
hook_pl_query_client(id self, SEL cmd, short clientID, id key, id payload)
{
	if (g_is_preferences && !ws_powerlog_helper_available()) {
		if (__atomic_exchange_n(&g_pl_logger_logged, 1, __ATOMIC_ACQ_REL) == 0) {
			char lbuf[160];
			snprintf(lbuf, sizeof(lbuf),
			    "waffle_store26(Preferences): PLClientLogger live IORegistry fallback (clientID=%d)\n",
			    (int)clientID);
			ws_log(lbuf);
		}
		return ws_make_powerlog_query_fallback();
	}
	__typeof__(orig_pl_query_client) orig = WS_LOAD_ORIG(orig_pl_query_client);
	return orig != NULL ? orig(self, cmd, clientID, key, payload) : nil;
}

static id (*orig_pl_xpc_send_reply)(id, SEL, id, short, id, id);
static id
hook_pl_xpc_send_reply(id self, SEL cmd, id message, short clientID, id key, id payload)
{
	if (g_is_preferences && !ws_powerlog_helper_available()) {
		if (__atomic_exchange_n(&g_pl_logger_logged, 1, __ATOMIC_ACQ_REL) == 0) {
			char lbuf[160];
			snprintf(lbuf, sizeof(lbuf),
			    "waffle_store26(Preferences): PLClientLogger XPC reply fallback (clientID=%d)\n",
			    (int)clientID);
			ws_log(lbuf);
		}
		return ws_make_powerlog_query_fallback();
	}
	__typeof__(orig_pl_xpc_send_reply) orig = WS_LOAD_ORIG(orig_pl_xpc_send_reply);
	return orig != NULL ? orig(self, cmd, message, clientID, key, payload) : nil;
}

/* Clang Block ABI signature inspector (100% public ABI) so reply blocks can NEVER mismatch on ARM64 */
struct ws_block_desc_copy {
	unsigned long reserved;
	unsigned long size;
	void (*copy_helper)(void *, void *);
	void (*dispose_helper)(void *);
	const char *signature;
};

struct ws_block_desc_nocopy {
	unsigned long reserved;
	unsigned long size;
	const char *signature;
};

struct ws_block_layout {
	void *isa;
	int flags;
	int reserved;
	void (*invoke)(void *, ...);
	void *descriptor;
};

static const char *
ws_block_get_signature(id blk)
{
	if (blk == nil) return NULL;
	struct ws_block_layout *b = (__bridge struct ws_block_layout *)blk;
	if ((b->flags & (1 << 30)) == 0 || b->descriptor == NULL) {
		return NULL;
	}
	if ((b->flags & (1 << 25)) != 0) {
		return ((struct ws_block_desc_copy *)b->descriptor)->signature;
	}
	return ((struct ws_block_desc_nocopy *)b->descriptor)->signature;
}

static const char *
ws_objc_skip_type_qualifiers(const char *t)
{
	if (t == NULL) return NULL;
	while (*t == 'r' || *t == 'n' || *t == 'N' || *t == 'o' ||
	       *t == 'O' || *t == 'R' || *t == 'V' || *t == 'A') {
		t++;
	}
	return t;
}

static char
ws_objc_base_type_char(const char *t)
{
	const char *p = ws_objc_skip_type_qualifiers(t);
	return p != NULL ? *p : '\0';
}

static bool
ws_objc_is_scalar_or_obj_type(char c)
{
	return c == '@' || c == 'B' || c == 'c' || c == 'C' ||
	       c == 's' || c == 'S' || c == 'i' || c == 'I' ||
	       c == 'l' || c == 'L' || c == 'q' || c == 'Q';
}

static bool
ws_invoke_validated_reply_block(id replyBlock, NSUInteger uVal, BOOL bVal, id objVal,
    NSUInteger *nargsOut, char *arg1Out)
{
	if (replyBlock == nil) return false;
	id cb = [replyBlock copy];
	if (cb == nil) return false;
	const char *sig = ws_block_get_signature(cb);
	if (sig == NULL || sig[0] == '\0') return false;

	NSMethodSignature *ms = nil;
	@try {
		ms = [NSMethodSignature signatureWithObjCTypes:sig];
	} @catch (NSException *ex) {
		(void)ex;
		ms = nil;
	}
	if (ms == nil) return false;
	if (ws_objc_base_type_char(ms.methodReturnType) != 'v') return false;

	NSUInteger nargs = ms.numberOfArguments;
	if (nargs < 2u || nargs > 5u) return false;

	for (NSUInteger i = 1u; i < nargs; i++) {
		char tc = ws_objc_base_type_char([ms getArgumentTypeAtIndex:i]);
		if (!ws_objc_is_scalar_or_obj_type(tc)) return false;
	}
	char arg1 = ws_objc_base_type_char([ms getArgumentTypeAtIndex:1u]);
	if (nargsOut != NULL) *nargsOut = nargs;
	if (arg1Out != NULL) *arg1Out = arg1;

	dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{
		@autoreleasepool {
			switch (nargs) {
			case 2u:
				if (arg1 == '@') ((void (^)(id))cb)(objVal);
				else if (arg1 == 'B' || arg1 == 'c') ((void (^)(BOOL))cb)(bVal);
				else if (arg1 == 'C') ((void (^)(uint8_t))cb)((uint8_t)uVal);
				else ((void (^)(NSUInteger))cb)(uVal);
				break;
			case 3u:
				if (arg1 == '@') ((void (^)(id, uintptr_t))cb)(objVal, 0u);
				else if (arg1 == 'B' || arg1 == 'c') ((void (^)(BOOL, uintptr_t))cb)(bVal, 0u);
				else if (arg1 == 'C') ((void (^)(uint8_t, uintptr_t))cb)((uint8_t)uVal, 0u);
				else ((void (^)(NSUInteger, uintptr_t))cb)(uVal, 0u);
				break;
			case 4u:
				if (arg1 == '@') ((void (^)(id, uintptr_t, uintptr_t))cb)(objVal, 0u, 0u);
				else if (arg1 == 'B' || arg1 == 'c') ((void (^)(BOOL, uintptr_t, uintptr_t))cb)(bVal, 0u, 0u);
				else if (arg1 == 'C') ((void (^)(uint8_t, uintptr_t, uintptr_t))cb)((uint8_t)uVal, 0u, 0u);
				else ((void (^)(NSUInteger, uintptr_t, uintptr_t))cb)(uVal, 0u, 0u);
				break;
			case 5u:
				if (arg1 == '@') ((void (^)(id, uintptr_t, uintptr_t, uintptr_t))cb)(objVal, 0u, 0u, 0u);
				else if (arg1 == 'B' || arg1 == 'c') ((void (^)(BOOL, uintptr_t, uintptr_t, uintptr_t))cb)(bVal, 0u, 0u, 0u);
				else if (arg1 == 'C') ((void (^)(uint8_t, uintptr_t, uintptr_t, uintptr_t))cb)((uint8_t)uVal, 0u, 0u, 0u);
				else ((void (^)(NSUInteger, uintptr_t, uintptr_t, uintptr_t))cb)(uVal, 0u, 0u, 0u);
				break;
			default:
				break;
			}
		}
	});
	return true;
}

static bool
ws_invoke_pui_handler(id handler, NSUInteger uVal, BOOL bVal, id objVal)
{
	if (!ws_invoke_validated_reply_block(handler, uVal, bVal, objVal, NULL, NULL)) {
		return false;
	}
	if (__atomic_exchange_n(&g_pui_fallback_logged, 1, __ATOMIC_ACQ_REL) == 0) {
		ws_log("waffle_store26(Preferences): PowerUISmartChargeClient fallback active\n");
	}
	return true;
}

static void (*orig_pui_smart_enabled_h)(id, SEL, id);
static void
hook_pui_smart_enabled_h(id self, SEL cmd, id handler)
{
	if (ws_powerui_should_fallback() && ws_invoke_pui_handler(handler, 0u, NO, nil)) return;
	__typeof__(orig_pui_smart_enabled_h) orig = WS_LOAD_ORIG(orig_pui_smart_enabled_h);
	if (orig != NULL) orig(self, cmd, handler);
}

static void (*orig_pui_mcl_supp_h)(id, SEL, id);
static void
hook_pui_mcl_supp_h(id self, SEL cmd, id handler)
{
	if (ws_powerui_should_fallback() && ws_invoke_pui_handler(handler, 0u, NO, nil)) return;
	__typeof__(orig_pui_mcl_supp_h) orig = WS_LOAD_ORIG(orig_pui_mcl_supp_h);
	if (orig != NULL) orig(self, cmd, handler);
}

static void (*orig_pui_mcl_enabled_h)(id, SEL, id);
static void
hook_pui_mcl_enabled_h(id self, SEL cmd, id handler)
{
	if (ws_powerui_should_fallback() && ws_invoke_pui_handler(handler, 0u, NO, nil)) return;
	__typeof__(orig_pui_mcl_enabled_h) orig = WS_LOAD_ORIG(orig_pui_mcl_enabled_h);
	if (orig != NULL) orig(self, cmd, handler);
}

static void (*orig_pui_deoc_supp_h)(id, SEL, id);
static void
hook_pui_deoc_supp_h(id self, SEL cmd, id handler)
{
	if (ws_powerui_should_fallback() && ws_invoke_pui_handler(handler, 0u, NO, nil)) return;
	__typeof__(orig_pui_deoc_supp_h) orig = WS_LOAD_ORIG(orig_pui_deoc_supp_h);
	if (orig != NULL) orig(self, cmd, handler);
}

static void (*orig_pui_deoc_enabled_h)(id, SEL, id);
static void
hook_pui_deoc_enabled_h(id self, SEL cmd, id handler)
{
	if (ws_powerui_should_fallback() && ws_invoke_pui_handler(handler, 0u, NO, nil)) return;
	__typeof__(orig_pui_deoc_enabled_h) orig = WS_LOAD_ORIG(orig_pui_deoc_enabled_h);
	if (orig != NULL) orig(self, cmd, handler);
}

static void (*orig_pui_avail_limits_h)(id, SEL, id);
static void
hook_pui_avail_limits_h(id self, SEL cmd, id handler)
{
	if (ws_powerui_should_fallback() &&
	    ws_invoke_pui_handler(handler, 100u, YES, @[ @80, @85, @90, @95, @100 ])) {
		return;
	}
	__typeof__(orig_pui_avail_limits_h) orig = WS_LOAD_ORIG(orig_pui_avail_limits_h);
	if (orig != NULL) orig(self, cmd, handler);
}

static void (*orig_pui_rec_limit_h)(id, SEL, id);
static void
hook_pui_rec_limit_h(id self, SEL cmd, id handler)
{
	if (ws_powerui_should_fallback() && ws_invoke_pui_handler(handler, 100u, YES, @100)) return;
	__typeof__(orig_pui_rec_limit_h) orig = WS_LOAD_ORIG(orig_pui_rec_limit_h);
	if (orig != NULL) orig(self, cmd, handler);
}

static void (*orig_pui_mcl_limit_h)(id, SEL, id);
static void
hook_pui_mcl_limit_h(id self, SEL cmd, id handler)
{
	if (ws_powerui_should_fallback() && ws_invoke_pui_handler(handler, 100u, YES, @100)) return;
	__typeof__(orig_pui_mcl_limit_h) orig = WS_LOAD_ORIG(orig_pui_mcl_limit_h);
	if (orig != NULL) orig(self, cmd, handler);
}

static void (*orig_pui_deadline_h)(id, SEL, id);
static void
hook_pui_deadline_h(id self, SEL cmd, id handler)
{
	if (ws_powerui_should_fallback() && ws_invoke_pui_handler(handler, 0u, NO, nil)) return;
	__typeof__(orig_pui_deadline_h) orig = WS_LOAD_ORIG(orig_pui_deadline_h);
	if (orig != NULL) orig(self, cmd, handler);
}

static void (*orig_pui_cec_deadline_h)(id, SEL, id);
static void
hook_pui_cec_deadline_h(id self, SEL cmd, id handler)
{
	if (ws_powerui_should_fallback() && ws_invoke_pui_handler(handler, 0u, NO, nil)) return;
	__typeof__(orig_pui_cec_deadline_h) orig = WS_LOAD_ORIG(orig_pui_cec_deadline_h);
	if (orig != NULL) orig(self, cmd, handler);
}

static void (*orig_pui_obc_engaged_h)(id, SEL, id);
static void
hook_pui_obc_engaged_h(id self, SEL cmd, id handler)
{
	if (ws_powerui_should_fallback() && ws_invoke_pui_handler(handler, 0u, NO, nil)) return;
	__typeof__(orig_pui_obc_engaged_h) orig = WS_LOAD_ORIG(orig_pui_obc_engaged_h);
	if (orig != NULL) orig(self, cmd, handler);
}

static id (*orig_pui_smart_enabled_obj)(id, SEL, NSError *__autoreleasing *);
static id
hook_pui_smart_enabled_obj(id self, SEL cmd, NSError *__autoreleasing *error)
{
	if (ws_powerui_should_fallback()) { if (error != NULL) *error = nil; return @0; }
	__typeof__(orig_pui_smart_enabled_obj) orig = WS_LOAD_ORIG(orig_pui_smart_enabled_obj);
	return orig != NULL ? orig(self, cmd, error) : nil;
}

static NSUInteger (*orig_pui_smart_enabled)(id, SEL, NSError *__autoreleasing *);
static NSUInteger
hook_pui_smart_enabled(id self, SEL cmd, NSError *__autoreleasing *error)
{
	if (ws_powerui_should_fallback()) { if (error != NULL) *error = nil; return 0u; }
	__typeof__(orig_pui_smart_enabled) orig = WS_LOAD_ORIG(orig_pui_smart_enabled);
	return orig != NULL ? orig(self, cmd, error) : 0u;
}

static unsigned char (*orig_pui_smart_enabled_byte)(id, SEL, NSError *__autoreleasing *);
static unsigned char
hook_pui_smart_enabled_byte(id self, SEL cmd, NSError *__autoreleasing *error)
{
	if (ws_powerui_should_fallback()) { if (error != NULL) *error = nil; return 0u; }
	__typeof__(orig_pui_smart_enabled_byte) orig = WS_LOAD_ORIG(orig_pui_smart_enabled_byte);
	return orig != NULL ? orig(self, cmd, error) : 0u;
}

static id (*orig_pui_mcl_enabled_obj)(id, SEL, NSError *__autoreleasing *);
static id
hook_pui_mcl_enabled_obj(id self, SEL cmd, NSError *__autoreleasing *error)
{
	if (ws_powerui_should_fallback()) { if (error != NULL) *error = nil; return @0; }
	__typeof__(orig_pui_mcl_enabled_obj) orig = WS_LOAD_ORIG(orig_pui_mcl_enabled_obj);
	return orig != NULL ? orig(self, cmd, error) : nil;
}

static NSUInteger (*orig_pui_mcl_enabled)(id, SEL, NSError *__autoreleasing *);
static NSUInteger
hook_pui_mcl_enabled(id self, SEL cmd, NSError *__autoreleasing *error)
{
	if (ws_powerui_should_fallback()) { if (error != NULL) *error = nil; return 0u; }
	__typeof__(orig_pui_mcl_enabled) orig = WS_LOAD_ORIG(orig_pui_mcl_enabled);
	return orig != NULL ? orig(self, cmd, error) : 0u;
}

static unsigned char (*orig_pui_mcl_enabled_byte)(id, SEL, NSError *__autoreleasing *);
static unsigned char
hook_pui_mcl_enabled_byte(id self, SEL cmd, NSError *__autoreleasing *error)
{
	if (ws_powerui_should_fallback()) { if (error != NULL) *error = nil; return 0u; }
	__typeof__(orig_pui_mcl_enabled_byte) orig = WS_LOAD_ORIG(orig_pui_mcl_enabled_byte);
	return orig != NULL ? orig(self, cmd, error) : 0u;
}

static id (*orig_pui_deoc_enabled_obj)(id, SEL, NSError *__autoreleasing *);
static id
hook_pui_deoc_enabled_obj(id self, SEL cmd, NSError *__autoreleasing *error)
{
	if (ws_powerui_should_fallback()) { if (error != NULL) *error = nil; return @0; }
	__typeof__(orig_pui_deoc_enabled_obj) orig = WS_LOAD_ORIG(orig_pui_deoc_enabled_obj);
	return orig != NULL ? orig(self, cmd, error) : nil;
}

static NSUInteger (*orig_pui_deoc_enabled)(id, SEL, NSError *__autoreleasing *);
static NSUInteger
hook_pui_deoc_enabled(id self, SEL cmd, NSError *__autoreleasing *error)
{
	if (ws_powerui_should_fallback()) { if (error != NULL) *error = nil; return 0u; }
	__typeof__(orig_pui_deoc_enabled) orig = WS_LOAD_ORIG(orig_pui_deoc_enabled);
	return orig != NULL ? orig(self, cmd, error) : 0u;
}

static unsigned char (*orig_pui_deoc_enabled_byte)(id, SEL, NSError *__autoreleasing *);
static unsigned char
hook_pui_deoc_enabled_byte(id self, SEL cmd, NSError *__autoreleasing *error)
{
	if (ws_powerui_should_fallback()) { if (error != NULL) *error = nil; return 0u; }
	__typeof__(orig_pui_deoc_enabled_byte) orig = WS_LOAD_ORIG(orig_pui_deoc_enabled_byte);
	return orig != NULL ? orig(self, cmd, error) : 0u;
}

static id (*orig_pui_cur_limit_obj)(id, SEL, NSError *__autoreleasing *);
static id
hook_pui_cur_limit_obj(id self, SEL cmd, NSError *__autoreleasing *error)
{
	if (ws_powerui_should_fallback()) { if (error != NULL) *error = nil; return @100; }
	__typeof__(orig_pui_cur_limit_obj) orig = WS_LOAD_ORIG(orig_pui_cur_limit_obj);
	return orig != NULL ? orig(self, cmd, error) : nil;
}

static NSUInteger (*orig_pui_cur_limit)(id, SEL, NSError *__autoreleasing *);
static NSUInteger
hook_pui_cur_limit(id self, SEL cmd, NSError *__autoreleasing *error)
{
	if (ws_powerui_should_fallback()) { if (error != NULL) *error = nil; return 100u; }
	__typeof__(orig_pui_cur_limit) orig = WS_LOAD_ORIG(orig_pui_cur_limit);
	return orig != NULL ? orig(self, cmd, error) : 100u;
}

static unsigned char (*orig_pui_cur_limit_byte)(id, SEL, NSError *__autoreleasing *);
static unsigned char
hook_pui_cur_limit_byte(id self, SEL cmd, NSError *__autoreleasing *error)
{
	if (ws_powerui_should_fallback()) { if (error != NULL) *error = nil; return 100u; }
	__typeof__(orig_pui_cur_limit_byte) orig = WS_LOAD_ORIG(orig_pui_cur_limit_byte);
	return orig != NULL ? orig(self, cmd, error) : 100u;
}

static id (*orig_pui_rec_limit_obj)(id, SEL, NSError *__autoreleasing *);
static id
hook_pui_rec_limit_obj(id self, SEL cmd, NSError *__autoreleasing *error)
{
	if (ws_powerui_should_fallback()) { if (error != NULL) *error = nil; return @100; }
	__typeof__(orig_pui_rec_limit_obj) orig = WS_LOAD_ORIG(orig_pui_rec_limit_obj);
	return orig != NULL ? orig(self, cmd, error) : nil;
}

static NSUInteger (*orig_pui_rec_limit)(id, SEL, NSError *__autoreleasing *);
static NSUInteger
hook_pui_rec_limit(id self, SEL cmd, NSError *__autoreleasing *error)
{
	if (ws_powerui_should_fallback()) { if (error != NULL) *error = nil; return 100u; }
	__typeof__(orig_pui_rec_limit) orig = WS_LOAD_ORIG(orig_pui_rec_limit);
	return orig != NULL ? orig(self, cmd, error) : 100u;
}

static unsigned char (*orig_pui_rec_limit_byte)(id, SEL, NSError *__autoreleasing *);
static unsigned char
hook_pui_rec_limit_byte(id self, SEL cmd, NSError *__autoreleasing *error)
{
	if (ws_powerui_should_fallback()) { if (error != NULL) *error = nil; return 100u; }
	__typeof__(orig_pui_rec_limit_byte) orig = WS_LOAD_ORIG(orig_pui_rec_limit_byte);
	return orig != NULL ? orig(self, cmd, error) : 100u;
}

static id (*orig_pui_avail_limits)(id, SEL, NSError *__autoreleasing *);
static id
hook_pui_avail_limits(id self, SEL cmd, NSError *__autoreleasing *error)
{
	if (ws_powerui_should_fallback()) { if (error != NULL) *error = nil; return @[ @80, @85, @90, @95, @100 ]; }
	__typeof__(orig_pui_avail_limits) orig = WS_LOAD_ORIG(orig_pui_avail_limits);
	return orig != NULL ? orig(self, cmd, error) : nil;
}

static id (*orig_pui_mcl_limit_obj)(id, SEL, NSError *__autoreleasing *);
static id
hook_pui_mcl_limit_obj(id self, SEL cmd, NSError *__autoreleasing *error)
{
	if (ws_powerui_should_fallback()) { if (error != NULL) *error = nil; return @100; }
	__typeof__(orig_pui_mcl_limit_obj) orig = WS_LOAD_ORIG(orig_pui_mcl_limit_obj);
	return orig != NULL ? orig(self, cmd, error) : nil;
}

static NSUInteger (*orig_pui_mcl_limit_int)(id, SEL, NSError *__autoreleasing *);
static NSUInteger
hook_pui_mcl_limit_int(id self, SEL cmd, NSError *__autoreleasing *error)
{
	if (ws_powerui_should_fallback()) { if (error != NULL) *error = nil; return 100u; }
	__typeof__(orig_pui_mcl_limit_int) orig = WS_LOAD_ORIG(orig_pui_mcl_limit_int);
	return orig != NULL ? orig(self, cmd, error) : 100u;
}

static unsigned char (*orig_pui_mcl_limit)(id, SEL, NSError *__autoreleasing *);
static unsigned char
hook_pui_mcl_limit(id self, SEL cmd, NSError *__autoreleasing *error)
{
	if (ws_powerui_should_fallback()) { if (error != NULL) *error = nil; return 100u; }
	__typeof__(orig_pui_mcl_limit) orig = WS_LOAD_ORIG(orig_pui_mcl_limit);
	return orig != NULL ? orig(self, cmd, error) : 100u;
}

static id (*orig_pui_status)(id, SEL);
static id
hook_pui_status(id self, SEL cmd)
{
	if (ws_powerui_should_fallback()) return @{ @"status": @"disabled", @"chargeLimit": @100 };
	__typeof__(orig_pui_status) orig = WS_LOAD_ORIG(orig_pui_status);
	return orig != NULL ? orig(self, cmd) : nil;
}

static id (*orig_pui_pl_status)(id, SEL);
static id
hook_pui_pl_status(id self, SEL cmd)
{
	if (ws_powerui_should_fallback()) return @{ @"status": @"disabled", @"chargeLimit": @100 };
	__typeof__(orig_pui_pl_status) orig = WS_LOAD_ORIG(orig_pui_pl_status);
	return orig != NULL ? orig(self, cmd) : nil;
}

/* Bounded zero-PII runtime class/method discovery for iOS 26 BatteryHealth bundles */
#define WS_DYN_BH_CAP 32u
#define WS_BUI_IMG_CAP 24u

struct ws_dyn_bh_entry {
	Class cls;
	SEL   sel;
	IMP   saved_imp;
};

static pthread_mutex_t g_bui_disc_mu = PTHREAD_MUTEX_INITIALIZER;
static char g_bui_img_paths[WS_BUI_IMG_CAP][256];
static bool g_bui_img_scanned[WS_BUI_IMG_CAP];
static size_t g_bui_img_count = 0u;
static struct ws_dyn_bh_entry g_dyn_bh_entries[WS_DYN_BH_CAP];
static size_t g_dyn_bh_count = 0u;

static IMP
ws_dyn_bh_lookup_saved(id self, SEL cmd)
{
	Class cls = object_getClass(self);
	size_t n = __atomic_load_n(&g_dyn_bh_count, __ATOMIC_ACQUIRE);
	if (n > WS_DYN_BH_CAP) n = WS_DYN_BH_CAP;
	for (Class c = cls; c != Nil; c = class_getSuperclass(c)) {
		for (size_t i = 0u; i < n; i++) {
			if (g_dyn_bh_entries[i].cls == c && g_dyn_bh_entries[i].sel == cmd) {
				return __atomic_load_n(&g_dyn_bh_entries[i].saved_imp, __ATOMIC_ACQUIRE);
			}
		}
	}
	return NULL;
}

static id
hook_dyn_bh_max_cap_obj(id self, SEL cmd)
{
	if (g_is_preferences && !ws_powerlog_helper_available()) {
		ws_battery_health_t bh;
		ws_read_live_battery_health(&bh);
		ws_log_bh_fallback_once(&bh);
		return bh.max_capacity_percent > 0 ? @(bh.max_capacity_percent) : nil;
	}
	IMP fn = ws_dyn_bh_lookup_saved(self, cmd);
	return fn != NULL ? ((id (*)(id, SEL))fn)(self, cmd) : nil;
}

static NSInteger
hook_dyn_bh_max_cap_int(id self, SEL cmd)
{
	if (g_is_preferences && !ws_powerlog_helper_available()) {
		ws_battery_health_t bh;
		ws_read_live_battery_health(&bh);
		ws_log_bh_fallback_once(&bh);
		return (NSInteger)bh.max_capacity_percent;
	}
	IMP fn = ws_dyn_bh_lookup_saved(self, cmd);
	return fn != NULL ? ((NSInteger (*)(id, SEL))fn)(self, cmd) : 0;
}

static id
hook_dyn_bh_cycles_obj(id self, SEL cmd)
{
	if (g_is_preferences && !ws_powerlog_helper_available()) {
		ws_battery_health_t bh;
		ws_read_live_battery_health(&bh);
		ws_log_bh_fallback_once(&bh);
		return bh.cycle_count >= 0 ? @(bh.cycle_count) : nil;
	}
	IMP fn = ws_dyn_bh_lookup_saved(self, cmd);
	return fn != NULL ? ((id (*)(id, SEL))fn)(self, cmd) : nil;
}

static NSInteger
hook_dyn_bh_cycles_int(id self, SEL cmd)
{
	if (g_is_preferences && !ws_powerlog_helper_available()) {
		ws_battery_health_t bh;
		ws_read_live_battery_health(&bh);
		ws_log_bh_fallback_once(&bh);
		return (NSInteger)bh.cycle_count;
	}
	IMP fn = ws_dyn_bh_lookup_saved(self, cmd);
	return fn != NULL ? ((NSInteger (*)(id, SEL))fn)(self, cmd) : -1;
}

static BOOL
hook_dyn_bh_bool_yes(id self, SEL cmd)
{
	if (g_is_preferences && !ws_powerlog_helper_available()) {
		ws_battery_health_t bh;
		ws_read_live_battery_health(&bh);
		return bh.max_capacity_percent > 0 || bh.cycle_count >= 0;
	}
	IMP fn = ws_dyn_bh_lookup_saved(self, cmd);
	return fn != NULL ? ((BOOL (*)(id, SEL))fn)(self, cmd) : NO;
}

static BOOL
hook_dyn_bh_bool_no(id self, SEL cmd)
{
	if (g_is_preferences && !ws_powerlog_helper_available()) return NO;
	IMP fn = ws_dyn_bh_lookup_saved(self, cmd);
	return fn != NULL ? ((BOOL (*)(id, SEL))fn)(self, cmd) : NO;
}

static void
ws_register_battery_image(const char *path)
{
	if (!g_is_preferences || path == NULL || path[0] == '\0') return;
	if (!ws_match_battery_bundle_name(path, NULL, 0u)) return;
	pthread_mutex_lock(&g_bui_disc_mu);
	for (size_t i = 0u; i < g_bui_img_count; i++) {
		if (strcmp(g_bui_img_paths[i], path) == 0) {
			pthread_mutex_unlock(&g_bui_disc_mu);
			return;
		}
	}
	if (g_bui_img_count < WS_BUI_IMG_CAP) {
		strlcpy(g_bui_img_paths[g_bui_img_count], path, sizeof(g_bui_img_paths[0]));
		g_bui_img_scanned[g_bui_img_count] = false;
		g_bui_img_count++;
	}
	pthread_mutex_unlock(&g_bui_disc_mu);
}

static void *
ws_self_dylib_base(void)
{
	static void *s_base = NULL;
	static dispatch_once_t onceToken;
	dispatch_once(&onceToken, ^{
		Dl_info info;
		if (dladdr((const void *)&ws_self_dylib_base, &info) != 0) {
			s_base = info.dli_fbase;
		}
	});
	return s_base;
}

static bool
ws_imp_belongs_to_self(IMP imp)
{
	if (imp == NULL) return false;
	void *selfBase = ws_self_dylib_base();
	if (selfBase == NULL) return false;
	Dl_info info;
	if (dladdr((const void *)imp, &info) != 0 && info.dli_fbase == selfBase) {
		return true;
	}
	return false;
}

static bool
ws_dyn_bh_install_one(Class cls, Method m, IMP rep)
{
	if (cls == Nil || m == NULL || rep == NULL) return false;
	SEL sel = method_getName(m);
	IMP cur = method_getImplementation(m);
	if (cur == NULL || cur == rep || ws_imp_belongs_to_self(cur)) return false;
	size_t idx = __atomic_load_n(&g_dyn_bh_count, __ATOMIC_ACQUIRE);
	for (size_t i = 0u; i < idx && i < WS_DYN_BH_CAP; i++) {
		if (g_dyn_bh_entries[i].cls == cls && g_dyn_bh_entries[i].sel == sel) {
			return false;
		}
	}
	if (idx >= WS_DYN_BH_CAP) return false;
	g_dyn_bh_entries[idx].cls = cls;
	g_dyn_bh_entries[idx].sel = sel;
	__atomic_store_n(&g_dyn_bh_entries[idx].saved_imp, cur, __ATOMIC_RELEASE);
	__atomic_store_n(&g_dyn_bh_count, idx + 1u, __ATOMIC_RELEASE);
	(void)method_setImplementation(m, rep);
	return true;
}

static void
ws_discover_battery_health_classes(void)
{
	if (!g_is_preferences) return;

	/* Seed from already-loaded images if dyld add_image ran before Preferences init or late */
	/* The dyld callback registers later images. Only enumerate the initial
	 * set once and close the constructor/registration gap on the next pass. */
	static uint32_t seeded;
	uint32_t imgCnt = _dyld_image_count();
	uint32_t start = __atomic_exchange_n(&seeded, imgCnt, __ATOMIC_RELAXED);
	if (start > imgCnt) start = 0;
	for (uint32_t i = start; i < imgCnt; i++) {
		const char *iname = _dyld_get_image_name(i);
		if (iname != NULL && ws_match_battery_bundle_name(iname, NULL, 0u)) {
			ws_register_battery_image(iname);
		}
	}

	for (size_t slot = 0u; slot < WS_BUI_IMG_CAP; slot++) {
		char path[256] = "";
		pthread_mutex_lock(&g_bui_disc_mu);
		if (slot < g_bui_img_count && !g_bui_img_scanned[slot]) {
			strlcpy(path, g_bui_img_paths[slot], sizeof(path));
		}
		pthread_mutex_unlock(&g_bui_disc_mu);
		if (path[0] == '\0') continue;

		unsigned int clsCnt = 0u;
		const char **clsNames = objc_copyClassNamesForImage(path, &clsCnt);
		if (clsNames == NULL || clsCnt == 0u) {
			free(clsNames);
			continue;
		}
		pthread_mutex_lock(&g_bui_disc_mu);
		g_bui_img_scanned[slot] = true;
		pthread_mutex_unlock(&g_bui_disc_mu);

		char matchedLog[384] = "";
		size_t logPos = 0u;
		unsigned matchedCls = 0u;
		unsigned hookedMethods = 0u;
		unsigned int limit = clsCnt;
		unsigned diagSelLines = 0u;

		for (unsigned int ci = 0u; ci < limit; ci++) {
			const char *cname = clsNames[ci];
			if (cname == NULL || cname[0] == '\0') continue;
			if (ws_strcasestr_ascii(cname, "Accessibility") || strncmp(cname, "AX", 2u) == 0) continue;
			bool isHealth = ws_strcasestr_ascii(cname, "BatteryHealth") ||
			                ws_strcasestr_ascii(cname, "BatteryCapacity") ||
			                ws_strcasestr_ascii(cname, "BatteryState") ||
			                ws_strcasestr_ascii(cname, "RepairStatus") ||
			                ws_strcasestr_ascii(cname, "PowerUI") ||
			                ws_strcasestr_ascii(cname, "Charging");
			bool isBat = isHealth ||
			             ws_strcasestr_ascii(cname, "BatteryUsage") ||
			             ws_strcasestr_ascii(cname, "BatteryUI") ||
			             ws_strcasestr_ascii(cname, "Battery");
			if (!isBat) continue;

			if (matchedCls < 16u && logPos + 2u < sizeof(matchedLog)) {
				int w = snprintf(matchedLog + logPos, sizeof(matchedLog) - logPos,
				    "%s%.32s", matchedCls > 0u ? "," : "", cname);
				if (w > 0 && (size_t)w < sizeof(matchedLog) - logPos) logPos += (size_t)w;
			}
			matchedCls++;

			Class cls = objc_getClass(cname);
			if (cls == Nil) continue;
			unsigned int mcnt = 0u;
			Method *methods = class_copyMethodList(cls, &mcnt);
			if (methods == NULL) continue;
			unsigned int mlim = mcnt > 256u ? 256u : mcnt;
			char selLog[224] = "";
			size_t selPos = 0u;
			for (unsigned int mi = 0u; mi < mlim; mi++) {
				Method m = methods[mi];
				const char *sname = sel_getName(method_getName(m));
				const char *enc = method_getTypeEncoding(m);
				if (sname == NULL || enc == NULL || enc[0] == '\0') continue;
				if ((isHealth || ws_strcasestr_ascii(cname, "Controller") ||
				     ws_strcasestr_ascii(cname, "Model") ||
				     ws_strcasestr_ascii(cname, "DataSource") ||
				     ws_strcasestr_ascii(cname, "Manager") ||
				     ws_strcasestr_ascii(cname, "Client")) &&
				    (ws_strcasestr_ascii(sname, "health") ||
				     ws_strcasestr_ascii(sname, "capacity") ||
				     ws_strcasestr_ascii(sname, "cycle") ||
				     ws_strcasestr_ascii(sname, "loading") ||
				     ws_strcasestr_ascii(sname, "query") ||
				     ws_strcasestr_ascii(sname, "fetch") ||
				     ws_strcasestr_ascii(sname, "ready") ||
				     ws_strcasestr_ascii(sname, "spinner") ||
				     ws_strcasestr_ascii(sname, "battery"))) {
					if (selPos + 2u < sizeof(selLog)) {
						int w = snprintf(selLog + selPos, sizeof(selLog) - selPos,
						    "%s%.40s", selPos > 0u ? "," : "", sname);
						if (w > 0 && (size_t)w < sizeof(selLog) - selPos) selPos += (size_t)w;
					}
				}
				if (method_getNumberOfArguments(m) != 2u) continue;
				IMP curImp = method_getImplementation(m);
				if (curImp == NULL || ws_imp_belongs_to_self(curImp)) continue;

				IMP rep = NULL;
				if (strcmp(sname, "maximumCapacityPercent") == 0 ||
				    strcmp(sname, "maxCapacityPercent") == 0 ||
				    strcmp(sname, "batteryHealthPercent") == 0 ||
				    strcmp(sname, "batteryMaximumCapacity") == 0 ||
				    strcmp(sname, "maximumCapacity") == 0) {
					if (enc[0] == '@') rep = (IMP)hook_dyn_bh_max_cap_obj;
					else if (ws_bh_is_int_encoding(enc)) rep = (IMP)hook_dyn_bh_max_cap_int;
				} else if (strcmp(sname, "batteryCycleCount") == 0 ||
				    strcmp(sname, "cycleCount") == 0 ||
				    strcmp(sname, "getChargeCycles") == 0 ||
				    strcmp(sname, "chargeCycles") == 0) {
					if (enc[0] == '@') rep = (IMP)hook_dyn_bh_cycles_obj;
					else if (ws_bh_is_int_encoding(enc) && ws_bh_cycle_scalar_supported(sname, enc[0]))
						rep = (IMP)hook_dyn_bh_cycles_int;
				} else if (strcmp(sname, "isBatteryHealthDataReady") == 0 ||
				    strcmp(sname, "batteryHealthDataReady") == 0 ||
				    strcmp(sname, "hasLoadedBatteryHealth") == 0 ||
				    strcmp(sname, "isDataReady") == 0) {
					if (enc[0] == 'B' || enc[0] == 'c') rep = (IMP)hook_dyn_bh_bool_yes;
				} else if (isHealth &&
				    (strcmp(sname, "isLoading") == 0 ||
				     strcmp(sname, "isFetchingBatteryHealth") == 0 ||
				     strcmp(sname, "isUpdatingBatteryHealth") == 0 ||
				     strcmp(sname, "isFetching") == 0)) {
					if (enc[0] == 'B' || enc[0] == 'c') rep = (IMP)hook_dyn_bh_bool_no;
				}
				if (rep != NULL) {
					os_unfair_lock_lock(&g_lock);
					if (ws_dyn_bh_install_one(cls, m, rep)) hookedMethods++;
					os_unfair_lock_unlock(&g_lock);
				}
			}
			free(methods);
			if (selPos > 0u && diagSelLines < 20u) {
				diagSelLines++;
				char sbuf[320];
				snprintf(sbuf, sizeof(sbuf),
				    "waffle_store26(Preferences): BH cls=%.48s sels=[%s]\n",
				    cname, selLog);
				ws_log(sbuf);
			}
		}
		free(clsNames);

		if (matchedCls > 0u) {
			char bname[64] = "";
			(void)ws_match_battery_bundle_name(path, bname, sizeof(bname));
			char lbuf[320];
			snprintf(lbuf, sizeof(lbuf),
			    "waffle_store26(Preferences): BatteryHealth discovery bundle=%s matched=%u dyn_hooks=%u classes=[%s]\n",
			    bname[0] != '\0' ? bname : "BatteryUI", matchedCls, hookedMethods, matchedLog);
			ws_log(lbuf);
		}
	}
}

/* ---- Preferences-scoped Battery row icon fallback (iOS 26 PKIconImageCache/IconServices/UIListContentConfiguration) ---- */

static pthread_mutex_t g_bui_icon_mu = PTHREAD_MUTEX_INITIALIZER;
static id g_bui_cached_icon = nil;
static volatile int g_bui_icon_hit_logged = 0;
static _Thread_local int t_in_spec_prop = 0;
static _Thread_local int t_in_spec_bundle = 0;
static _Thread_local int t_in_cell_cfg = 0;
static _Thread_local int t_in_is_icon = 0;

static void
ws_log_battery_icon_hit_once(const char *via)
{
	if (__atomic_exchange_n(&g_bui_icon_hit_logged, 1, __ATOMIC_ACQ_REL) == 0) {
		char lbuf[160];
		snprintf(lbuf, sizeof(lbuf),
		    "waffle_store26(Preferences): Battery row fallback icon served via %s\n",
		    via != NULL ? via : "hook");
		ws_log(lbuf);
	}
}

static bool
ws_cgimage_is_blank(void *cgImg)
{
	if (cgImg == NULL) return true;
	typedef size_t (*cg_dim_fn)(void *);
	typedef void *(*cg_cs_rgb_fn)(void);
	typedef void (*cg_rel_fn)(void *);
	typedef void *(*cg_ctx_create_fn)(void *, size_t, size_t, size_t, size_t, void *, uint32_t);
	typedef void (*cg_draw_img_fn)(void *, ws_cgrect_t, void *);
	static cg_dim_fn fn_w = NULL;
	static cg_dim_fn fn_h = NULL;
	static cg_cs_rgb_fn fn_cs_rgb = NULL;
	static cg_rel_fn fn_cs_rel = NULL;
	static cg_ctx_create_fn fn_ctx_create = NULL;
	static cg_draw_img_fn fn_draw = NULL;
	static cg_rel_fn fn_ctx_rel = NULL;
	static dispatch_once_t onceToken;
	dispatch_once(&onceToken, ^{
		void *h = dlopen("/System/Library/Frameworks/CoreGraphics.framework/CoreGraphics", RTLD_LAZY | RTLD_LOCAL);
		if (h != NULL) {
			fn_w = (cg_dim_fn)dlsym(h, "CGImageGetWidth");
			fn_h = (cg_dim_fn)dlsym(h, "CGImageGetHeight");
			fn_cs_rgb = (cg_cs_rgb_fn)dlsym(h, "CGColorSpaceCreateDeviceRGB");
			fn_cs_rel = (cg_rel_fn)dlsym(h, "CGColorSpaceRelease");
			fn_ctx_create = (cg_ctx_create_fn)dlsym(h, "CGBitmapContextCreate");
			fn_draw = (cg_draw_img_fn)dlsym(h, "CGContextDrawImage");
			fn_ctx_rel = (cg_rel_fn)dlsym(h, "CGContextRelease");
		}
	});
	if (fn_w == NULL || fn_h == NULL) return false;
	if (fn_w(cgImg) == 0u || fn_h(cgImg) == 0u) return true;
	if (fn_cs_rgb == NULL || fn_cs_rel == NULL || fn_ctx_create == NULL || fn_draw == NULL || fn_ctx_rel == NULL) {
		return false;
	}
	uint8_t px[8u * 8u * 4u];
	memset(px, 0, sizeof(px));
	void *cs = fn_cs_rgb();
	if (cs == NULL) return false;
	/* kCGImageAlphaPremultipliedLast (1) | kCGBitmapByteOrder32Big (4 << 12) */
	void *ctx = fn_ctx_create(px, 8u, 8u, 8u, 8u * 4u, cs, 1u | (4u << 12));
	fn_cs_rel(cs);
	if (ctx == NULL) return false;
	ws_cgrect_t r = { { 0.0, 0.0 }, { 8.0, 8.0 } };
	fn_draw(ctx, r, cgImg);
	fn_ctx_rel(ctx);
	uint8_t max_a = 0u;
	for (size_t i = 3u; i < sizeof(px); i += 4u) {
		if (px[i] > max_a) max_a = px[i];
	}
	return max_a < 8u;
}

static bool
ws_uiimage_is_blank(id img)
{
	if (img == nil) return true;
	if ([img respondsToSelector:sel_registerName("size")]) {
		ws_cgsize_t sz = ((ws_cgsize_t (*)(id, SEL))objc_msgSend)(img, sel_registerName("size"));
		if (!(sz.w > 0.0) || !(sz.h > 0.0)) return true;
	}
	SEL symSel = sel_registerName("isSymbolImage");
	if ([img respondsToSelector:symSel] && ((BOOL (*)(id, SEL))objc_msgSend)(img, symSel)) {
		return false;
	}
	SEL cgSel = sel_registerName("CGImage");
	if ([img respondsToSelector:cgSel]) {
		void *cg = ((void *(*)(id, SEL))objc_msgSend)(img, cgSel);
		if (cg != NULL && ws_cgimage_is_blank(cg)) {
			return true;
		}
	}
	return false;
}

static bool
ws_ifimage_is_blank(id img)
{
	if (img == nil) return true;
	SEL phSel = sel_registerName("placeholder");
	if ([img respondsToSelector:phSel] && ((BOOL (*)(id, SEL))objc_msgSend)(img, phSel)) {
		return true;
	}
	SEL cgSel = sel_registerName("CGImage");
	if ([img respondsToSelector:cgSel]) {
		void *cg = ((void *(*)(id, SEL))objc_msgSend)(img, cgSel);
		return ws_cgimage_is_blank(cg);
	}
	return false;
}

static id
ws_battery_fallback_icon_image(void)
{
	pthread_mutex_lock(&g_bui_icon_mu);
	id cached = g_bui_cached_icon;
	pthread_mutex_unlock(&g_bui_icon_mu);
	if (cached != nil) return cached;

	Class imgCls = objc_getClass("UIImage");
	Class colorCls = objc_getClass("UIColor");
	Class bezierCls = objc_getClass("UIBezierPath");
	Class rendererCls = objc_getClass("UIGraphicsImageRenderer");
	Class symCfgCls = objc_getClass("UIImageSymbolConfiguration");
	if (imgCls == Nil || colorCls == Nil || bezierCls == Nil || rendererCls == Nil) {
		return nil;
	}

	id symCfg = nil;
	if (symCfgCls != Nil && [(id)symCfgCls respondsToSelector:sel_registerName("configurationWithPointSize:weight:")]) {
		symCfg = ((id (*)(id, SEL, double, NSInteger))objc_msgSend)(
		    (id)symCfgCls, sel_registerName("configurationWithPointSize:weight:"), 16.0, 5);
	}
	id sym = nil;
	SEL symCfgSel = sel_registerName("systemImageNamed:withConfiguration:");
	SEL symPlainSel = sel_registerName("systemImageNamed:");
	if (symCfg != nil && [(id)imgCls respondsToSelector:symCfgSel]) {
		sym = ((id (*)(id, SEL, id, id))objc_msgSend)((id)imgCls, symCfgSel, @"battery.100percent", symCfg);
		if (sym == nil) {
			sym = ((id (*)(id, SEL, id, id))objc_msgSend)((id)imgCls, symCfgSel, @"battery.100", symCfg);
		}
	} else if ([(id)imgCls respondsToSelector:symPlainSel]) {
		sym = ((id (*)(id, SEL, id))objc_msgSend)((id)imgCls, symPlainSel, @"battery.100percent");
		if (sym == nil) {
			sym = ((id (*)(id, SEL, id))objc_msgSend)((id)imgCls, symPlainSel, @"battery.100");
		}
	}
	if (sym != nil && [sym respondsToSelector:sel_registerName("imageWithTintColor:renderingMode:")]) {
		id white = ((id (*)(id, SEL))objc_msgSend)((id)colorCls, sel_registerName("whiteColor"));
		if (white != nil) {
			sym = ((id (*)(id, SEL, id, NSInteger))objc_msgSend)(
			    sym, sel_registerName("imageWithTintColor:renderingMode:"), white, 1);
		}
	}

	ws_cgsize_t sz = { 29.0, 29.0 };
	id allocR = ((ws_objc_alloc_fn_t)objc_msgSend)((id)rendererCls, sel_registerName("alloc"));
	id renderer = allocR != nil
	    ? ((ws_renderer_init_sz_fn_t)objc_msgSend)(allocR, sel_registerName("initWithSize:"), sz)
	    : nil;
	if (renderer == nil) return nil;

	id rendered = ((id (*)(id, SEL, void (^)(id)))objc_msgSend)(
	    renderer, sel_registerName("imageWithActions:"), ^(id ctx) {
		(void)ctx;
		ws_cgrect_t bounds = { { 0.0, 0.0 }, { 29.0, 29.0 } };
		id green = ((id (*)(id, SEL, double, double, double, double))objc_msgSend)(
		    (id)colorCls, sel_registerName("colorWithRed:green:blue:alpha:"),
		    0.204, 0.780, 0.349, 1.0);
		if (green != nil) {
			((void (*)(id, SEL))objc_msgSend)(green, sel_registerName("setFill"));
		}
		id path = ((id (*)(id, SEL, ws_cgrect_t, double))objc_msgSend)(
		    (id)bezierCls, sel_registerName("bezierPathWithRoundedRect:cornerRadius:"),
		    bounds, 6.5);
		if (path != nil) {
			((void (*)(id, SEL))objc_msgSend)(path, sel_registerName("fill"));
		}
		if (sym != nil) {
			ws_cgsize_t ssz = ((ws_cgsize_t (*)(id, SEL))objc_msgSend)(sym, sel_registerName("size"));
			double dw = ssz.w > 0.0 ? ssz.w : 20.0;
			double dh = ssz.h > 0.0 ? ssz.h : 12.0;
			double scale = fmin(21.0 / dw, 14.0 / dh);
			dw *= scale;
			dh *= scale;
			ws_cgrect_t dst = { { (29.0 - dw) * 0.5, (29.0 - dh) * 0.5 }, { dw, dh } };
			((void (*)(id, SEL, ws_cgrect_t))objc_msgSend)(sym, sel_registerName("drawInRect:"), dst);
		}
	});
	if (rendered != nil) {
		pthread_mutex_lock(&g_bui_icon_mu);
		if (g_bui_cached_icon == nil) g_bui_cached_icon = rendered;
		cached = g_bui_cached_icon;
		pthread_mutex_unlock(&g_bui_icon_mu);
		if (__atomic_exchange_n(&g_bui_icon_logged, 1, __ATOMIC_ACQ_REL) == 0) {
			ws_log("waffle_store26(Preferences): synthesized Battery row SF Symbol fallback icon\n");
		}
	}
	return cached;
}

static id
ws_make_battery_fallback_ifimage(id descriptor)
{
	id uiImg = ws_battery_fallback_icon_image();
	if (uiImg == nil || ![uiImg respondsToSelector:sel_registerName("CGImage")]) return nil;
	void *cg = ((void *(*)(id, SEL))objc_msgSend)(uiImg, sel_registerName("CGImage"));
	if (cg == NULL) return nil;
	Class ifCls = objc_getClass("IFConcreteImage");
	if (ifCls == Nil) return nil;
	SEL initSel = sel_registerName("initWithCGImage:scale:");
	if (![ifCls instancesRespondToSelector:initSel]) return nil;
	Method initMethod = class_getInstanceMethod(ifCls, initSel);
	if (initMethod == NULL || method_getNumberOfArguments(initMethod) != 4u) return nil;
	char retType[16] = "";
	char arg2Type[32] = "";
	char arg3Type[16] = "";
	method_getReturnType(initMethod, retType, sizeof(retType));
	method_getArgumentType(initMethod, 2u, arg2Type, sizeof(arg2Type));
	method_getArgumentType(initMethod, 3u, arg3Type, sizeof(arg3Type));
	if (ws_objc_base_type_char(retType) != '@' ||
	    ws_objc_base_type_char(arg2Type) != '^' ||
	    ws_objc_base_type_char(arg3Type) != 'd') {
		return nil;
	}
	double scale = 3.0;
	if (descriptor != nil && [descriptor respondsToSelector:sel_registerName("scale")]) {
		double ds = ((double (*)(id, SEL))objc_msgSend)(descriptor, sel_registerName("scale"));
		if (ds > 0.0 && ds <= 6.0) scale = ds;
	}
	id allocImg = ((ws_objc_alloc_fn_t)objc_msgSend)((id)ifCls, sel_registerName("alloc"));
	if (allocImg == nil) return nil;
	id ifImg = ((ws_if_img_init_fn_t)objc_msgSend)(allocImg, initSel, cg, scale);
	if (ifImg != nil && [ifImg respondsToSelector:sel_registerName("setPlaceholder:")]) {
		((void (*)(id, SEL, BOOL))objc_msgSend)(ifImg, sel_registerName("setPlaceholder:"), NO);
	}
	return ifImg;
}

static bool
ws_str_is_battery_icon_key(id obj, bool allow_contains)
{
	if (![obj isKindOfClass:[NSString class]]) return false;
	NSString *s = (NSString *)obj;
	if (s.length == 0) return false;
	if ([s caseInsensitiveCompare:@"BATTERY_USAGE"] == NSOrderedSame ||
	    [s caseInsensitiveCompare:@"BATTERY"] == NSOrderedSame ||
	    [s isEqualToString:@"电池"] ||
	    [s caseInsensitiveCompare:@"com.apple.graphic-icon.battery"] == NSOrderedSame ||
	    [s caseInsensitiveCompare:@"com.apple.settings.battery"] == NSOrderedSame ||
	    [s caseInsensitiveCompare:@"com.apple.preferences.battery"] == NSOrderedSame) {
		return true;
	}
	const char *u = s.UTF8String;
	if (u == NULL) return false;
	if (ws_strcasestr_ascii(u, "graphic-icon.battery") ||
	    ws_strcasestr_ascii(u, "settings.battery") ||
	    ws_strcasestr_ascii(u, "preferences.battery") ||
	    ws_strcasestr_ascii(u, "BatteryUsageUI") ||
	    ws_strcasestr_ascii(u, "BatterySettings")) {
		return true;
	}
	if (allow_contains && ws_strcasestr_ascii(u, "battery")) {
		return true;
	}
	return false;
}

static bool
ws_is_battery_specifier(id spec)
{
	if (spec == nil) return false;
	SEL idSel = sel_registerName("identifier");
	if ([spec respondsToSelector:idSel]) {
		id ident = ((id (*)(id, SEL))objc_msgSend)(spec, idSel);
		if (ws_str_is_battery_icon_key(ident, false)) return true;
	}
	SEL nameSel = sel_registerName("name");
	if ([spec respondsToSelector:nameSel]) {
		id nm = ((id (*)(id, SEL))objc_msgSend)(spec, nameSel);
		if ([nm isKindOfClass:[NSString class]]) {
			NSString *ns = (NSString *)nm;
			if ([ns caseInsensitiveCompare:@"Battery"] == NSOrderedSame ||
			    [ns isEqualToString:@"电池"]) {
				return true;
			}
		}
	}
	if (t_in_spec_bundle == 0 && [spec respondsToSelector:sel_registerName("propertyForKey:")]) {
		static NSString *const kPropKeys[] = {
			@"bundle",
			@"lazyIconID",
			@"iconUTTypeIdentifier",
			@"graphicIconIdentifier",
			@"iconCacheKey",
			@"iconImagePersistentID",
		};
		t_in_spec_bundle++;
		t_in_spec_prop++;
		bool matched = false;
		for (size_t i = 0u; i < sizeof(kPropKeys) / sizeof(kPropKeys[0]) && !matched; i++) {
			id v = ((id (*)(id, SEL, id))objc_msgSend)(spec, sel_registerName("propertyForKey:"), kPropKeys[i]);
			bool broad = (i >= 1u);
			if (ws_str_is_battery_icon_key(v, broad)) {
				matched = true;
			}
		}
		t_in_spec_prop--;
		t_in_spec_bundle--;
		if (matched) return true;
	}
	return false;
}

static bool
ws_cell_is_battery_row(id cell, id specifierOpt)
{
	if (specifierOpt != nil && ws_is_battery_specifier(specifierOpt)) return true;
	if (cell == nil) return false;
	if ([cell respondsToSelector:sel_registerName("specifier")]) {
		id spec = ((id (*)(id, SEL))objc_msgSend)(cell, sel_registerName("specifier"));
		if (ws_is_battery_specifier(spec)) return true;
	}
	if ([cell respondsToSelector:sel_registerName("getLazyIconID")]) {
		id lid = ((id (*)(id, SEL))objc_msgSend)(cell, sel_registerName("getLazyIconID"));
		if (ws_str_is_battery_icon_key(lid, true)) return true;
	}
	if ([cell respondsToSelector:sel_registerName("lazyIconUTTypeIdentifier")]) {
		id uti = ((id (*)(id, SEL))objc_msgSend)(cell, sel_registerName("lazyIconUTTypeIdentifier"));
		if (ws_str_is_battery_icon_key(uti, true)) return true;
	}
	return false;
}

static void
ws_apply_battery_icon_to_cell(id cell, const char *via)
{
	if (cell == nil) return;
	id fb = ws_battery_fallback_icon_image();
	if (fb == nil) return;

	if (t_in_cell_cfg == 0 &&
	    [cell respondsToSelector:sel_registerName("contentConfiguration")] &&
	    [cell respondsToSelector:sel_registerName("setContentConfiguration:")]) {
		id cfg = ((id (*)(id, SEL))objc_msgSend)(cell, sel_registerName("contentConfiguration"));
		if (cfg != nil &&
		    [cfg respondsToSelector:sel_registerName("image")] &&
		    [cfg respondsToSelector:sel_registerName("setImage:")]) {
			id cur = ((id (*)(id, SEL))objc_msgSend)(cfg, sel_registerName("image"));
			if (ws_uiimage_is_blank(cur)) {
				id mutCfg = [cfg respondsToSelector:@selector(copy)] ? [cfg copy] : cfg;
				((void (*)(id, SEL, id))objc_msgSend)(mutCfg, sel_registerName("setImage:"), fb);
				t_in_cell_cfg++;
				((void (*)(id, SEL, id))objc_msgSend)(cell, sel_registerName("setContentConfiguration:"), mutCfg);
				t_in_cell_cfg--;
				ws_log_battery_icon_hit_once(via);
				return;
			}
		}
	}

	if ([cell respondsToSelector:sel_registerName("imageView")]) {
		id iv = ((id (*)(id, SEL))objc_msgSend)(cell, sel_registerName("imageView"));
		if (iv != nil && [iv respondsToSelector:sel_registerName("image")] &&
		    [iv respondsToSelector:sel_registerName("setImage:")]) {
			id cur = ((id (*)(id, SEL))objc_msgSend)(iv, sel_registerName("image"));
			if (ws_uiimage_is_blank(cur)) {
				((void (*)(id, SEL, id))objc_msgSend)(iv, sel_registerName("setImage:"), fb);
				ws_log_battery_icon_hit_once(via);
			}
		}
	}
}

static id (*orig_pk_icon_cache_img)(id, SEL, id);
static id
hook_pk_icon_cache_img(id self, SEL cmd, id key)
{
	__typeof__(orig_pk_icon_cache_img) orig = WS_LOAD_ORIG(orig_pk_icon_cache_img);
	id img = orig != NULL ? orig(self, cmd, key) : nil;
	if (g_is_preferences && ws_str_is_battery_icon_key(key, false) && ws_uiimage_is_blank(img)) {
		id fb = ws_battery_fallback_icon_image();
		if (fb != nil) {
			ws_log_battery_icon_hit_once("PKIconImageCache");
			return fb;
		}
	}
	return img;
}

static id (*orig_uiimage_ps_sync_icon)(id, SEL, id);
static id
hook_uiimage_ps_sync_icon(id self, SEL cmd, id typeID)
{
	__typeof__(orig_uiimage_ps_sync_icon) orig = WS_LOAD_ORIG(orig_uiimage_ps_sync_icon);
	id img = orig != NULL ? orig(self, cmd, typeID) : nil;
	if (g_is_preferences && ws_str_is_battery_icon_key(typeID, true) && ws_uiimage_is_blank(img)) {
		id fb = ws_battery_fallback_icon_image();
		if (fb != nil) {
			ws_log_battery_icon_hit_once("UIImage+ps_synchronousIcon");
			return fb;
		}
	}
	return img;
}

static bool
ws_is_icon_matches_battery(id iconObj)
{
	if (iconObj == nil) return false;
	SEL typeSel = sel_registerName("type");
	if ([iconObj respondsToSelector:typeSel]) {
		id t = ((id (*)(id, SEL))objc_msgSend)(iconObj, typeSel);
		if (ws_str_is_battery_icon_key(t, true)) return true;
	}
	SEL bidSel = sel_registerName("bundleIdentifier");
	if ([iconObj respondsToSelector:bidSel]) {
		id bid = ((id (*)(id, SEL))objc_msgSend)(iconObj, bidSel);
		if (ws_str_is_battery_icon_key(bid, true)) return true;
	}
	SEL idSel = sel_registerName("identifier");
	if ([iconObj respondsToSelector:idSel]) {
		id ident = ((id (*)(id, SEL))objc_msgSend)(iconObj, idSel);
		if (ws_str_is_battery_icon_key(ident, true)) return true;
	}
	return false;
}

static id (*orig_is_concrete_img_desc)(id, SEL, id);
static id
hook_is_concrete_img_desc(id self, SEL cmd, id descriptor)
{
	__typeof__(orig_is_concrete_img_desc) orig = WS_LOAD_ORIG(orig_is_concrete_img_desc);
	id img = orig != NULL ? orig(self, cmd, descriptor) : nil;
	if (g_is_preferences && t_in_is_icon == 0 && ws_is_icon_matches_battery(self) && ws_ifimage_is_blank(img)) {
		t_in_is_icon++;
		id fb = ws_make_battery_fallback_ifimage(descriptor);
		t_in_is_icon--;
		if (fb != nil) {
			ws_log_battery_icon_hit_once("ISConcreteIcon");
			return fb;
		}
	}
	return img;
}

static id (*orig_is_type_img_desc)(id, SEL, id);
static id
hook_is_type_img_desc(id self, SEL cmd, id descriptor)
{
	__typeof__(orig_is_type_img_desc) orig = WS_LOAD_ORIG(orig_is_type_img_desc);
	id img = orig != NULL ? orig(self, cmd, descriptor) : nil;
	if (g_is_preferences && t_in_is_icon == 0 && ws_is_icon_matches_battery(self) && ws_ifimage_is_blank(img)) {
		t_in_is_icon++;
		id fb = ws_make_battery_fallback_ifimage(descriptor);
		t_in_is_icon--;
		if (fb != nil) {
			ws_log_battery_icon_hit_once("ISTypeIcon");
			return fb;
		}
	}
	return img;
}

static id (*orig_spec_prop_for_key)(id, SEL, id);
static id
hook_spec_prop_for_key(id self, SEL cmd, id key)
{
	__typeof__(orig_spec_prop_for_key) orig = WS_LOAD_ORIG(orig_spec_prop_for_key);
	id val = orig != NULL ? orig(self, cmd, key) : nil;
	if (g_is_preferences && t_in_spec_prop == 0 &&
	    [key isKindOfClass:[NSString class]] && [(NSString *)key isEqualToString:@"iconImage"] &&
	    ws_uiimage_is_blank(val)) {
		t_in_spec_prop++;
		bool isBat = ws_is_battery_specifier(self);
		t_in_spec_prop--;
		if (isBat) {
			id fb = ws_battery_fallback_icon_image();
			if (fb != nil) {
				ws_log_battery_icon_hit_once("PSSpecifier");
				return fb;
			}
		}
	}
	return val;
}

static id (*orig_cell_get_icon)(id, SEL);
static id
hook_cell_get_icon(id self, SEL cmd)
{
	__typeof__(orig_cell_get_icon) orig = WS_LOAD_ORIG(orig_cell_get_icon);
	id img = orig != NULL ? orig(self, cmd) : nil;
	if (g_is_preferences && ws_uiimage_is_blank(img) && ws_cell_is_battery_row(self, nil)) {
		id fb = ws_battery_fallback_icon_image();
		if (fb != nil) {
			ws_log_battery_icon_hit_once("PSTableCell.getIcon");
			return fb;
		}
	}
	return img;
}

static id (*orig_cell_get_is_icon)(id, SEL);
static id
hook_cell_get_is_icon(id self, SEL cmd)
{
	__typeof__(orig_cell_get_is_icon) orig = WS_LOAD_ORIG(orig_cell_get_is_icon);
	id img = orig != NULL ? orig(self, cmd) : nil;
	if (g_is_preferences && ws_uiimage_is_blank(img) && ws_cell_is_battery_row(self, nil)) {
		id fb = ws_battery_fallback_icon_image();
		if (fb != nil) {
			ws_log_battery_icon_hit_once("PSTableCell.getIconFromIconServices");
			return fb;
		}
	}
	return img;
}

static id (*orig_cell_get_lazy_icon)(id, SEL);
static id
hook_cell_get_lazy_icon(id self, SEL cmd)
{
	__typeof__(orig_cell_get_lazy_icon) orig = WS_LOAD_ORIG(orig_cell_get_lazy_icon);
	id img = orig != NULL ? orig(self, cmd) : nil;
	if (g_is_preferences && ws_uiimage_is_blank(img) && ws_cell_is_battery_row(self, nil)) {
		id fb = ws_battery_fallback_icon_image();
		if (fb != nil) {
			ws_log_battery_icon_hit_once("PSTableCell.getLazyIcon");
			return fb;
		}
	}
	return img;
}

static void (*orig_cell_load_is_icon)(id, SEL, id);
static void
hook_cell_load_is_icon(id self, SEL cmd, id specifier)
{
	__typeof__(orig_cell_load_is_icon) orig = WS_LOAD_ORIG(orig_cell_load_is_icon);
	if (orig != NULL) orig(self, cmd, specifier);
	if (g_is_preferences && ws_cell_is_battery_row(self, specifier)) {
		ws_apply_battery_icon_to_cell(self, "PSTableCell.loadISIcon");
	}
}

static void (*orig_cell_refresh_spec)(id, SEL, id);
static void
hook_cell_refresh_spec(id self, SEL cmd, id specifier)
{
	__typeof__(orig_cell_refresh_spec) orig = WS_LOAD_ORIG(orig_cell_refresh_spec);
	if (orig != NULL) orig(self, cmd, specifier);
	if (g_is_preferences && ws_cell_is_battery_row(self, specifier)) {
		ws_apply_battery_icon_to_cell(self, "PSTableCell.refresh");
	}
}

static void (*orig_swift_cell_refresh_spec)(id, SEL, id);
static void
hook_swift_cell_refresh_spec(id self, SEL cmd, id specifier)
{
	__typeof__(orig_swift_cell_refresh_spec) orig = WS_LOAD_ORIG(orig_swift_cell_refresh_spec);
	if (orig != NULL) orig(self, cmd, specifier);
	if (g_is_preferences && ws_cell_is_battery_row(self, specifier)) {
		ws_apply_battery_icon_to_cell(self, "PSSpecifierContentConfigurationCell");
	}
}

static void (*orig_tvcell_set_content_cfg)(id, SEL, id);
static void
hook_tvcell_set_content_cfg(id self, SEL cmd, id config)
{
	id effCfg = config;
	if (g_is_preferences && t_in_cell_cfg == 0 && config != nil &&
	    [config respondsToSelector:sel_registerName("image")] &&
	    [config respondsToSelector:sel_registerName("setImage:")]) {
		bool isBatCell = ws_cell_is_battery_row(self, nil);
		if (!isBatCell && [config respondsToSelector:sel_registerName("text")]) {
			id txt = ((id (*)(id, SEL))objc_msgSend)(config, sel_registerName("text"));
			if ([txt isKindOfClass:[NSString class]] &&
			    ([(NSString *)txt caseInsensitiveCompare:@"Battery"] == NSOrderedSame ||
			     [(NSString *)txt isEqualToString:@"电池"])) {
				const char *cname = object_getClassName(self);
				if (cname != NULL &&
				    (strstr(cname, "PS") != NULL || strstr(cname, "Preferences") != NULL ||
				     strstr(cname, "Settings") != NULL)) {
					isBatCell = true;
				}
			}
		}
		if (isBatCell) {
			id curImg = ((id (*)(id, SEL))objc_msgSend)(config, sel_registerName("image"));
			if (ws_uiimage_is_blank(curImg)) {
				id fb = ws_battery_fallback_icon_image();
				if (fb != nil) {
					id mutCfg = [config respondsToSelector:@selector(copy)] ? [config copy] : config;
					((void (*)(id, SEL, id))objc_msgSend)(mutCfg, sel_registerName("setImage:"), fb);
					effCfg = mutCfg;
					ws_log_battery_icon_hit_once("UITableViewCell.setContentConfiguration");
				}
			}
		}
	}
	__typeof__(orig_tvcell_set_content_cfg) orig = WS_LOAD_ORIG(orig_tvcell_set_content_cfg);
	if (orig != NULL) {
		t_in_cell_cfg++;
		orig(self, cmd, effCfg);
		t_in_cell_cfg--;
	}
}

static id (*orig_list_ctrl_icon_for_spec)(id, SEL, id);
static id
hook_list_ctrl_icon_for_spec(id self, SEL cmd, id specifier)
{
	__typeof__(orig_list_ctrl_icon_for_spec) orig = WS_LOAD_ORIG(orig_list_ctrl_icon_for_spec);
	id img = orig != NULL ? orig(self, cmd, specifier) : nil;
	if (g_is_preferences && ws_uiimage_is_blank(img) && ws_is_battery_specifier(specifier)) {
		id fb = ws_battery_fallback_icon_image();
		if (fb != nil) {
			ws_log_battery_icon_hit_once("PSListController");
			return fb;
		}
	}
	return img;
}

/* ============================================================================
 * PART 3C: cloudd C2RequestOptions Alignment & Dynamic Persona Guard
 *   Strictly gated to WS_SCOPE_CLOUDD (g_is_cloudd).
 * ============================================================================ */

#define WS_LEGACY_SYNTH_PERSONA_UUID      "11111111-1111-4111-8111-000000000501"
#define WS_REAL_PERSONAL_PERSONA_FALLBACK "FEEDEEEE-DDDD-CCCC-BBBB-0000000001F5"

static pthread_mutex_t g_cloudd_persona_mu = PTHREAD_MUTEX_INITIALIZER;
static bool g_cloudd_persona_resolved = false;
static char g_cloudd_real_persona[64] = "";
static NSUInteger g_cloudd_real_persona_type = 1u;
static _Thread_local int t_in_cloudd_persona = 0;
static volatile uint32_t g_cloudd_persona_log_cnt = 0u;
static volatile uint32_t g_cloudd_c2_log_cnt = 0u;

static bool
ws_cloudd_is_legacy_synth_persona(const char *s)
{
	static const char k_legacy[] = WS_LEGACY_SYNTH_PERSONA_UUID;
	const size_t klen = sizeof(k_legacy) - 1u;
	if (s == NULL) return false;
	for (size_t i = 0u; i < klen; i++) {
		if (s[i] == '\0' || ws_ascii_tolower((unsigned char)s[i]) != ws_ascii_tolower((unsigned char)k_legacy[i])) {
			return false;
		}
	}
	return s[klen] == '\0';
}

static NSString *
ws_cloudd_resolve_real_persona(NSUInteger *type_out)
{
	char cached[64] = "";
	NSUInteger cached_type = 1u;
	pthread_mutex_lock(&g_cloudd_persona_mu);
	if (g_cloudd_persona_resolved && g_cloudd_real_persona[0] != '\0') {
		strlcpy(cached, g_cloudd_real_persona, sizeof(cached));
		cached_type = g_cloudd_real_persona_type;
	}
	pthread_mutex_unlock(&g_cloudd_persona_mu);
	if (cached[0] != '\0') {
		if (type_out != NULL) *type_out = cached_type;
		return [NSString stringWithUTF8String:cached];
	}
	if (t_in_cloudd_persona > 0) {
		if (type_out != NULL) *type_out = 1u;
		return @WS_REAL_PERSONAL_PERSONA_FALLBACK;
	}

	t_in_cloudd_persona++;
	NSString *found = nil;
	NSUInteger found_type = 0u;

	Class ckpCls = objc_getClass("CKPersona");
	if (ckpCls != Nil) {
		SEL sels[2] = { sel_registerName("launchPersona"), sel_registerName("currentPersona") };
		SEL idSel = sel_registerName("identifier");
		SEL typeSel = sel_registerName("type");
		SEL dsSel = sel_registerName("isDataSeparated");
		for (size_t i = 0u; i < 2u && found == nil; i++) {
			if (![(id)ckpCls respondsToSelector:sels[i]]) continue;
			id p = ((id (*)(id, SEL))objc_msgSend)((id)ckpCls, sels[i]);
			if (p == nil || ![p respondsToSelector:idSel]) continue;
			if ([p respondsToSelector:dsSel]) {
				NSInteger ds = ((NSInteger (*)(id, SEL))objc_msgSend)(p, dsSel);
				if (ds == 1) continue;
			}
			id pid = ((id (*)(id, SEL))objc_msgSend)(p, idSel);
			if (ws_nonempty_str(pid)) {
				const char *u = ((NSString *)pid).UTF8String;
				if (u != NULL && u[0] != '\0' && !ws_cloudd_is_legacy_synth_persona(u)) {
					found = (NSString *)pid;
					if ([p respondsToSelector:typeSel]) {
						found_type = ((NSUInteger (*)(id, SEL))objc_msgSend)(p, typeSel);
					}
				}
			}
		}
	}

	if (found == nil) {
		Class umAttrCls = objc_getClass("UMUserPersonaAttributes");
		SEL attrSel = sel_registerName("personaAttributesForPersonaType:");
		SEL uniqSel = sel_registerName("userPersonaUniqueString");
		if (umAttrCls != Nil && [(id)umAttrCls respondsToSelector:attrSel]) {
			id attrs = ((id (*)(id, SEL, NSUInteger))objc_msgSend)((id)umAttrCls, attrSel, (NSUInteger)0);
			if (attrs != nil && [attrs respondsToSelector:uniqSel]) {
				id pid = ((id (*)(id, SEL))objc_msgSend)(attrs, uniqSel);
				if (ws_nonempty_str(pid)) {
					const char *u = ((NSString *)pid).UTF8String;
					if (u != NULL && u[0] != '\0' && !ws_cloudd_is_legacy_synth_persona(u)) {
						found = (NSString *)pid;
					}
				}
			}
		}
	}
	t_in_cloudd_persona--;

	const char *final_utf8 = WS_REAL_PERSONAL_PERSONA_FALLBACK;
	if (found != nil && found.UTF8String != NULL && found.UTF8String[0] != '\0' &&
	    !ws_cloudd_is_legacy_synth_persona(found.UTF8String)) {
		final_utf8 = found.UTF8String;
	}
	if (found_type == 0u) found_type = 1u;

	pthread_mutex_lock(&g_cloudd_persona_mu);
	if (!g_cloudd_persona_resolved) {
		strlcpy(g_cloudd_real_persona, final_utf8, sizeof(g_cloudd_real_persona));
		g_cloudd_real_persona_type = found_type;
		g_cloudd_persona_resolved = true;
	}
	strlcpy(cached, g_cloudd_real_persona, sizeof(cached));
	cached_type = g_cloudd_real_persona_type;
	pthread_mutex_unlock(&g_cloudd_persona_mu);

	if (type_out != NULL) *type_out = cached_type;
	return [NSString stringWithUTF8String:cached];
}

static NSString *
ws_cloudd_maybe_normalize_persona(NSString *maybe_str, NSUInteger *type_out, const char *site)
{
	if (!g_is_cloudd || !ws_nonempty_str(maybe_str)) return maybe_str;
	if (!ws_cloudd_is_legacy_synth_persona(maybe_str.UTF8String)) return maybe_str;
	NSUInteger real_type = 0u;
	NSString *real_ns = ws_cloudd_resolve_real_persona(&real_type);
	if (type_out != NULL) *type_out = real_type;
	if (__atomic_fetch_add(&g_cloudd_persona_log_cnt, 1u, __ATOMIC_RELAXED) < 8u) {
		char lbuf[160];
		snprintf(lbuf, sizeof(lbuf), "waffle_store26(cloudd): normalized synthetic persona via %s\n",
		    site != NULL ? site : "unknown");
		ws_log(lbuf);
	}
	return real_ns != nil ? real_ns : maybe_str;
}

static id (*orig_ckp_with_id_err)(id, SEL, NSString *, NSError *__autoreleasing *);
static id
hook_ckp_with_id_err(id self, SEL cmd, NSString *identifier, NSError *__autoreleasing *error)
{
	NSString *eff = ws_cloudd_maybe_normalize_persona(identifier, NULL, "CKPersona.withIdErr");
	__typeof__(orig_ckp_with_id_err) orig = WS_LOAD_ORIG(orig_ckp_with_id_err);
	return orig != NULL ? orig(self, cmd, eff, error) : nil;
}

static ws_ckp_init_id_type_fn_t orig_ckp_init_id_type = NULL;
__attribute__((ns_returns_retained))
static id
hook_ckp_init_id_type(__attribute__((ns_consumed)) id self, SEL cmd, NSString *identifier, NSUInteger type)
{
	NSUInteger eff_type = type;
	NSUInteger resolved_type = 0u;
	NSString *eff = ws_cloudd_maybe_normalize_persona(identifier, &resolved_type, "CKPersona.initIdType");
	if (eff != identifier && eff_type == 0u && resolved_type != 0u) {
		eff_type = resolved_type;
	}
	ws_ckp_init_id_type_fn_t orig = WS_LOAD_ORIG(orig_ckp_init_id_type);
	return orig != NULL ? orig(self, cmd, eff, eff_type) : nil;
}

static id (*orig_um_attr_for_str)(id, SEL, NSString *);
static id
hook_um_attr_for_str(id self, SEL cmd, NSString *uniqueStr)
{
	NSString *eff = ws_cloudd_maybe_normalize_persona(uniqueStr, NULL, "UMAttr.str");
	__typeof__(orig_um_attr_for_str) orig = WS_LOAD_ORIG(orig_um_attr_for_str);
	return orig != NULL ? orig(self, cmd, eff) : nil;
}

static id (*orig_um_attr_for_str_err)(id, SEL, NSString *, NSError *__autoreleasing *);
static id
hook_um_attr_for_str_err(id self, SEL cmd, NSString *uniqueStr, NSError *__autoreleasing *error)
{
	NSString *eff = ws_cloudd_maybe_normalize_persona(uniqueStr, NULL, "UMAttr.strErr");
	__typeof__(orig_um_attr_for_str_err) orig = WS_LOAD_ORIG(orig_um_attr_for_str_err);
	return orig != NULL ? orig(self, cmd, eff, error) : nil;
}

static id (*orig_ckd_acct_primary_for_persona)(id, SEL, NSString *);
static id
hook_ckd_acct_primary_for_persona(id self, SEL cmd, NSString *personaID)
{
	NSString *eff = ws_cloudd_maybe_normalize_persona(personaID, NULL, "CKDAccountStore.primary");
	__typeof__(orig_ckd_acct_primary_for_persona) orig = WS_LOAD_ORIG(orig_ckd_acct_primary_for_persona);
	return orig != NULL ? orig(self, cmd, eff) : nil;
}

static bool
ws_cloudd_url_is_icloud_content(id maybe_url)
{
	if (maybe_url == nil || ![maybe_url isKindOfClass:[NSURL class]]) return false;
	NSString *host = ((NSURL *)maybe_url).host;
	return host != nil && host.UTF8String != NULL &&
	       ws_strcasestr_ascii(host.UTF8String, "icloud-content.com");
}

static bool
ws_cloudd_c2_opts_is_icloud_content(id c2_opts)
{
	if (c2_opts == nil) return false;
	SEL origHostSel = sel_registerName("originalHost");
	if ([c2_opts respondsToSelector:origHostSel]) {
		id h = ((id (*)(id, SEL))objc_msgSend)(c2_opts, origHostSel);
		if (ws_nonempty_str(h) && ((NSString *)h).UTF8String != NULL &&
		    ws_strcasestr_ascii(((NSString *)h).UTF8String, "icloud-content.com")) {
			return true;
		}
	}
	SEL invUrlSel = sel_registerName("invokedURL");
	if ([c2_opts respondsToSelector:invUrlSel]) {
		id u = ((id (*)(id, SEL))objc_msgSend)(c2_opts, invUrlSel);
		if (ws_cloudd_url_is_icloud_content(u)) return true;
	}
	return false;
}

static void
ws_cloudd_apply_task_http3_optout(id task)
{
	if (task == nil) return;
	SEL setH3 = sel_registerName("set_assumesHTTP3Capable:");
	if ([task respondsToSelector:setH3]) {
		((void (*)(id, SEL, BOOL))objc_msgSend)(task, setH3, NO);
	}
	SEL setQuic = sel_registerName("set_allowsQUIC:");
	if ([task respondsToSelector:setQuic]) {
		((void (*)(id, SEL, BOOL))objc_msgSend)(task, setQuic, NO);
	}
}

typedef id (*ws_c2_copy_decorate_req_fn_t)(id, SEL, id) __attribute__((ns_returns_retained));
static ws_c2_copy_decorate_req_fn_t orig_c2_copy_decorate_req;
static id __attribute__((ns_returns_retained))
hook_c2_copy_decorate_req(id self, SEL cmd, id req)
{
	ws_c2_copy_decorate_req_fn_t orig = WS_LOAD_ORIG(orig_c2_copy_decorate_req);
	id decorated = orig != NULL ? orig(self, cmd, req) : nil;
	if (g_is_cloudd && decorated != nil) {
		if ([decorated isKindOfClass:[NSMutableURLRequest class]]) {
			NSMutableURLRequest *mreq = (NSMutableURLRequest *)decorated;
			NSString *uStr = mreq.URL.absoluteString;
			if (uStr != nil && ws_url_is_icloud_host(uStr.UTF8String) &&
			    strstr(uStr.UTF8String, "/configurations/init") == NULL &&
			    ws_anisette_configured_url() != nil) {
				NSString *gsaCi = nil;
				NSString *gsaDevId = nil;
				if (ws_get_cached_gsa_identity(&gsaCi, &gsaDevId, NULL, NULL) &&
				    gsaCi.length > 0 && gsaDevId.length > 0) {
					[mreq setValue:gsaCi forHTTPHeaderField:@"X-MMe-Client-Info"];
					if ([mreq valueForHTTPHeaderField:@"X-CloudKit-DeviceID"] != nil) {
						[mreq setValue:gsaDevId forHTTPHeaderField:@"X-CloudKit-DeviceID"];
					}
					if ([mreq valueForHTTPHeaderField:@"X-Mme-Device-Id"] != nil) {
						[mreq setValue:gsaDevId forHTTPHeaderField:@"X-Mme-Device-Id"];
					}
					if ([mreq valueForHTTPHeaderField:@"X-Apple-Device-Id"] != nil) {
						[mreq setValue:gsaDevId forHTTPHeaderField:@"X-Apple-Device-Id"];
					}
					if (__atomic_fetch_add(&g_cloudd_c2_log_cnt, 1u, __ATOMIC_RELAXED) < 8u) {
						char safePath[96];
						ws_format_safe_url_path(uStr.UTF8String, safePath, sizeof(safePath));
						char lbuf[192];
						snprintf(lbuf, sizeof(lbuf),
						    "waffle_store26(cloudd): C2 aligned=1 target=%s\n", safePath);
						ws_log(lbuf);
					}
				}
			}
		}
		bool disableH3 = ws_cloudd_c2_opts_is_icloud_content(self) ||
		    ([decorated isKindOfClass:[NSURLRequest class]] &&
		     ws_cloudd_url_is_icloud_content(((NSURLRequest *)decorated).URL));
		if (disableH3) {
			SEL setAssumesH3 = sel_registerName("setAssumesHTTP3Capable:");
			if ([decorated respondsToSelector:setAssumesH3]) {
				((void (*)(id, SEL, BOOL))objc_msgSend)(decorated, setAssumesH3, NO);
			}
		}
	}
	return decorated;
}

static id (*orig_c2_decorate_task)(id, SEL, id);
static id
hook_c2_decorate_task(id self, SEL cmd, id task)
{
	__typeof__(orig_c2_decorate_task) orig = WS_LOAD_ORIG(orig_c2_decorate_task);
	id ret = orig != NULL ? orig(self, cmd, task) : nil;
	if (g_is_cloudd && (task != nil || ret != nil)) {
		bool disableH3 = ws_cloudd_c2_opts_is_icloud_content(self);
		id probe = (task != nil) ? task : ret;
		if (!disableH3 && [probe isKindOfClass:[NSURLSessionTask class]]) {
			NSURLSessionTask *st = (NSURLSessionTask *)probe;
			disableH3 = ws_cloudd_url_is_icloud_content(st.originalRequest.URL) ||
			            ws_cloudd_url_is_icloud_content(st.currentRequest.URL);
		}
		if (disableH3) {
			ws_cloudd_apply_task_http3_optout(task);
			if (ret != nil && ret != task) {
				ws_cloudd_apply_task_http3_optout(ret);
			}
		}
	}
	return ret;
}

/* ============================================================================
 * PART 3D: Standalone apsd P12 Client Identity Loader (strictly WS_SCOPE_APSD)
 *   Loads /private/var/waffle_anisetted/apns_identity.p12 (strict 0600, O_NOFOLLOW)
 *   in-memory via SecPKCS12Import; zero-impact passthrough if absent.
 * ============================================================================ */

#define WS_APSD_P12_PRIMARY   "/private/var/waffle_anisetted/apns_identity.p12"
#define WS_APSD_P12_FALLBACK  "/private/var/mobile/Library/ApplePushService/apns_identity.p12"
#define WS_APSD_PASS_PRIMARY  "/private/var/waffle_anisetted/apns_identity.pass"
#define WS_APSD_PASS_FALLBACK "/private/var/mobile/Library/ApplePushService/apns_identity.pass"
#define WS_APSD_P12_MIN_BYTES 64LL
#define WS_APSD_P12_MAX_BYTES 65536LL
#define WS_APSD_PASS_MAX_BYTES 256LL
#define WS_APSD_RETRY_TTL_MS  5000LL

static pthread_mutex_t g_apsd_id_mu = PTHREAD_MUTEX_INITIALIZER;
static SecIdentityRef g_apsd_identity = NULL;
static int64_t g_apsd_last_attempt_ms = 0LL;
static bool g_apsd_logged_miss = false;

static void
ws_apsd_secure_zero(void *buf, size_t len)
{
	volatile unsigned char *p = (volatile unsigned char *)buf;
	for (size_t i = 0u; i < len; i++) {
		p[i] = 0u;
	}
}

static bool
ws_apsd_read_file_strict0600(const char *path, int64_t min_bytes, int64_t max_bytes,
    uint8_t *buf, size_t cap, size_t *out_len, int *out_errno)
{
	if (out_len != NULL) *out_len = 0u;
	if (out_errno != NULL) *out_errno = 0;
	if (path == NULL || buf == NULL || cap == 0u) return false;
	int fd = ws_open_retry(path, O_RDONLY | O_NOFOLLOW | O_CLOEXEC, 0);
	if (fd < 0) {
		if (out_errno != NULL) *out_errno = errno;
		return false;
	}
	struct stat st;
	if (fstat(fd, &st) != 0) {
		if (out_errno != NULL) *out_errno = errno;
		close(fd);
		return false;
	}
	/* Strict 0600 regular file check: reject non-regular, exec bits, or any group/other bits. */
	if (!S_ISREG(st.st_mode) ||
	    (st.st_mode & (S_IRWXG | S_IRWXO | S_IXUSR)) != 0 ||
	    (int64_t)st.st_size < min_bytes ||
	    (int64_t)st.st_size > max_bytes ||
	    (size_t)st.st_size > cap) {
		if (out_errno != NULL) *out_errno = EACCES;
		close(fd);
		return false;
	}
	size_t target = (size_t)st.st_size;
	size_t off = 0u;
	while (off < target) {
		ssize_t r = read(fd, buf + off, target - off);
		if (r < 0 && errno == EINTR) continue;
		if (r <= 0) {
			if (out_errno != NULL) *out_errno = (r < 0) ? errno : EIO;
			close(fd);
			return false;
		}
		off += (size_t)r;
	}
	close(fd);
	if (out_len != NULL) *out_len = off;
	return true;
}

static bool
ws_apsd_parse_passphrase(const char *raw, size_t len, char *out, size_t cap)
{
	if (out == NULL || cap == 0u) return false;
	out[0] = '\0';
	if (raw == NULL || len == 0u) return true;
	size_t n = len;
	if (n > 0u && raw[n - 1u] == '\n') {
		n--;
		if (n > 0u && raw[n - 1u] == '\r') n--;
	}
	if (n >= cap) return false;
	for (size_t i = 0u; i < n; i++) {
		if (raw[i] == '\0' || raw[i] == '\r' || raw[i] == '\n') return false;
		out[i] = raw[i];
	}
	out[n] = '\0';
	return true;
}

static void
ws_apsd_load_p12_locked(void)
{
	static const char *const k_p12_paths[2] = { WS_APSD_P12_PRIMARY, WS_APSD_P12_FALLBACK };
	static const char *const k_pass_paths[2] = { WS_APSD_PASS_PRIMARY, WS_APSD_PASS_FALLBACK };
	uint8_t *p12_buf = (uint8_t *)malloc((size_t)WS_APSD_P12_MAX_BYTES);
	if (p12_buf == NULL) return;

	size_t p12_len = 0u;
	int chosen = -1;
	int last_err = ENOENT;
	for (int i = 0; i < 2; i++) {
		int err = 0;
		if (ws_apsd_read_file_strict0600(k_p12_paths[i], WS_APSD_P12_MIN_BYTES,
		        WS_APSD_P12_MAX_BYTES, p12_buf, (size_t)WS_APSD_P12_MAX_BYTES, &p12_len, &err)) {
			chosen = i;
			break;
		}
		if (err != 0) last_err = err;
	}
	if (chosen < 0) {
		ws_apsd_secure_zero(p12_buf, (size_t)WS_APSD_P12_MAX_BYTES);
		free(p12_buf);
		if (!g_apsd_logged_miss && last_err != ENOENT) {
			g_apsd_logged_miss = true;
			char lbuf[128];
			snprintf(lbuf, sizeof(lbuf), "waffle_store26(apsd): P12 unreadable (errno=%d)\n", last_err);
			ws_log(lbuf);
		}
		return;
	}

	char pass_raw[(size_t)WS_APSD_PASS_MAX_BYTES];
	char pass_clean[(size_t)WS_APSD_PASS_MAX_BYTES + 1u];
	pass_clean[0] = '\0';
	size_t pass_len = 0u;
	if (ws_apsd_read_file_strict0600(k_pass_paths[chosen], 0LL, WS_APSD_PASS_MAX_BYTES,
	        (uint8_t *)pass_raw, sizeof(pass_raw), &pass_len, NULL)) {
		if (!ws_apsd_parse_passphrase(pass_raw, pass_len, pass_clean, sizeof(pass_clean))) {
			pass_clean[0] = '\0';
		}
	}

	@autoreleasepool {
		NSData *p12Data = [NSData dataWithBytes:p12_buf length:p12_len];
		NSString *p12Pass = [NSString stringWithUTF8String:pass_clean];
		NSDictionary *opts = @{
			(__bridge id)kSecImportExportPassphrase: (p12Pass != nil ? p12Pass : @""),
		};
		CFArrayRef items = NULL;
		OSStatus st = SecPKCS12Import((__bridge CFDataRef)p12Data,
		    (__bridge CFDictionaryRef)opts, &items);
		if (st == errSecSuccess && items != NULL) {
			CFIndex cnt = CFArrayGetCount(items);
			for (CFIndex idx = 0; idx < cnt; idx++) {
				CFTypeRef elem = CFArrayGetValueAtIndex(items, idx);
				if (elem == NULL || CFGetTypeID(elem) != CFDictionaryGetTypeID()) continue;
				CFTypeRef val = CFDictionaryGetValue((CFDictionaryRef)elem, kSecImportItemIdentity);
				if (val == NULL || CFGetTypeID(val) != SecIdentityGetTypeID()) continue;
				SecIdentityRef ident = (SecIdentityRef)val;
				SecCertificateRef cert = NULL;
				SecKeyRef pkey = NULL;
				OSStatus c_st = SecIdentityCopyCertificate(ident, &cert);
				OSStatus k_st = SecIdentityCopyPrivateKey(ident, &pkey);
				if (c_st == errSecSuccess && cert != NULL && k_st == errSecSuccess && pkey != NULL) {
					g_apsd_identity = (SecIdentityRef)CFRetain(ident);
					char lbuf[160];
					snprintf(lbuf, sizeof(lbuf),
					    "waffle_store26(apsd): loaded standalone P12 identity (p12_bytes=%zu)\n", p12_len);
					ws_log(lbuf);
				}
				if (cert != NULL) CFRelease(cert);
				if (pkey != NULL) CFRelease(pkey);
				if (g_apsd_identity != NULL) break;
			}
			CFRelease(items);
		} else {
			char lbuf[160];
			snprintf(lbuf, sizeof(lbuf),
			    "waffle_store26(apsd): SecPKCS12Import failed (status=%d p12_bytes=%zu)\n",
			    (int)st, p12_len);
			ws_log(lbuf);
		}
	}

	ws_apsd_secure_zero(pass_raw, sizeof(pass_raw));
	ws_apsd_secure_zero(pass_clean, sizeof(pass_clean));
	ws_apsd_secure_zero(p12_buf, (size_t)WS_APSD_P12_MAX_BYTES);
	free(p12_buf);
}

static SecIdentityRef
ws_apsd_copy_cached_identity(void)
{
	if (!g_is_apsd) return NULL;
	pthread_mutex_lock(&g_apsd_id_mu);
	if (g_apsd_identity != NULL) {
		SecIdentityRef out = (SecIdentityRef)CFRetain(g_apsd_identity);
		pthread_mutex_unlock(&g_apsd_id_mu);
		return out;
	}
	int64_t now_ms = ws_monotonic_ms();
	if (g_apsd_last_attempt_ms == 0LL || now_ms < g_apsd_last_attempt_ms ||
	    (now_ms - g_apsd_last_attempt_ms) >= WS_APSD_RETRY_TTL_MS) {
		g_apsd_last_attempt_ms = now_ms;
		ws_apsd_load_p12_locked();
	}
	SecIdentityRef out = (g_apsd_identity != NULL) ? (SecIdentityRef)CFRetain(g_apsd_identity) : NULL;
	pthread_mutex_unlock(&g_apsd_id_mu);
	return out;
}

static bool
ws_apsd_has_identity(void)
{
	SecIdentityRef ident = ws_apsd_copy_cached_identity();
	if (ident != NULL) {
		CFRelease(ident);
		return true;
	}
	return false;
}

static BOOL (*orig_aps_util_baa_enabled)(id, SEL);
static BOOL
hook_aps_util_baa_enabled(id self, SEL cmd)
{
	if (g_is_apsd && ws_apsd_has_identity()) return NO;
	__typeof__(orig_aps_util_baa_enabled) orig = WS_LOAD_ORIG(orig_aps_util_baa_enabled);
	return orig != NULL ? orig(self, cmd) : NO;
}

static BOOL (*orig_aps_util_use_multi)(id, SEL);
static BOOL
hook_aps_util_use_multi(id self, SEL cmd)
{
	if (g_is_apsd && ws_apsd_has_identity()) return NO;
	__typeof__(orig_aps_util_use_multi) orig = WS_LOAD_ORIG(orig_aps_util_use_multi);
	return orig != NULL ? orig(self, cmd) : NO;
}

static BOOL (*orig_aps_util_dev_id_supported)(id, SEL);
static BOOL
hook_aps_util_dev_id_supported(id self, SEL cmd)
{
	if (g_is_apsd && ws_apsd_has_identity()) return NO;
	__typeof__(orig_aps_util_dev_id_supported) orig = WS_LOAD_ORIG(orig_aps_util_dev_id_supported);
	return orig != NULL ? orig(self, cmd) : NO;
}

static BOOL (*orig_aps_util_albert_supported)(id, SEL);
static BOOL
hook_aps_util_albert_supported(id self, SEL cmd)
{
	if (g_is_apsd && ws_apsd_has_identity()) return YES;
	__typeof__(orig_aps_util_albert_supported) orig = WS_LOAD_ORIG(orig_aps_util_albert_supported);
	return orig != NULL ? orig(self, cmd) : NO;
}

static void (*orig_aps_kc_copy_identity)(id, SEL, SecIdentityRef *);
static void
hook_aps_kc_copy_identity(id self, SEL cmd, SecIdentityRef *outIdentity)
{
	if (g_is_apsd) {
		SecIdentityRef ident = ws_apsd_copy_cached_identity();
		if (ident != NULL) {
			if (outIdentity != NULL) {
				*outIdentity = ident;
			} else {
				CFRelease(ident);
			}
			return;
		}
	}
	__typeof__(orig_aps_kc_copy_identity) orig = WS_LOAD_ORIG(orig_aps_kc_copy_identity);
	if (orig != NULL) orig(self, cmd, outIdentity);
}

static BOOL (*orig_aps_kc_has_underlying_changed)(id, SEL);
static BOOL
hook_aps_kc_has_underlying_changed(id self, SEL cmd)
{
	if (g_is_apsd && ws_apsd_has_identity()) return NO;
	__typeof__(orig_aps_kc_has_underlying_changed) orig = WS_LOAD_ORIG(orig_aps_kc_has_underlying_changed);
	return orig != NULL ? orig(self, cmd) : NO;
}

/* ============================================================================
 * PART 4: Hook Table, NSBundle Synchronous Rehook & Dyld Image Observer
 * ============================================================================ */

#define WS_SCOPE_STORE         (1u << 0)
#define WS_SCOPE_ACCOUNTSD     (1u << 1)
#define WS_SCOPE_AKD           (1u << 2)
#define WS_SCOPE_PREFS         (1u << 3)
#define WS_SCOPE_APPLEACCOUNTD (1u << 4)
#define WS_SCOPE_AUTH_UI       (1u << 5)
#define WS_SCOPE_AA_DAEMON     (1u << 6)
#define WS_SCOPE_FP_GUARD      (1u << 7)
#define WS_SCOPE_CDPD          (1u << 8)
#define WS_SCOPE_CLOUDD        (1u << 9)
#define WS_SCOPE_APSD          (1u << 10)
#define WS_SCOPE_WEBKIT_AUTH   (1u << 11)
#define WS_SCOPE_PREFS_BATTERY (1u << 12)
#define WS_SCOPE_ALL           (WS_SCOPE_STORE | WS_SCOPE_ACCOUNTSD | WS_SCOPE_AKD | \
                                WS_SCOPE_PREFS | WS_SCOPE_APPLEACCOUNTD | \
                                WS_SCOPE_AUTH_UI | WS_SCOPE_AA_DAEMON)
#define WS_SCOPE_AUTH_PROXY    (WS_SCOPE_AKD | WS_SCOPE_PREFS | WS_SCOPE_AUTH_UI | \
                                WS_SCOPE_APPLEACCOUNTD | WS_SCOPE_ACCOUNTSD | \
                                WS_SCOPE_AA_DAEMON | WS_SCOPE_WEBKIT_AUTH)
#define WS_SCOPE_HTTP3_CFG     (WS_SCOPE_ALL | WS_SCOPE_CLOUDD | WS_SCOPE_WEBKIT_AUTH)
#define WS_SCOPE_BAA           WS_SCOPE_ALL
#define WS_SCOPE_AA            (WS_SCOPE_PREFS | WS_SCOPE_APPLEACCOUNTD | WS_SCOPE_ACCOUNTSD | WS_SCOPE_AA_DAEMON)
#define WS_SCOPE_AMS_ANI       (WS_SCOPE_STORE | WS_SCOPE_ACCOUNTSD)
#define WS_SCOPE_FP_ALL        (WS_SCOPE_STORE | WS_SCOPE_ACCOUNTSD | WS_SCOPE_FP_GUARD)

struct ws_hook {
	const char *cls_name;
	const char *sel_name;
	bool        is_class;
	unsigned    scope;
	IMP         replacement;
	IMP        *original;
	bool        installed;
};

static struct ws_hook g_hooks[] = {
	/* Storefront / Promise-ABI / Cookies / RemoteSigning / ReversePush / HTTP3 */
	{ "ACAccount",                  "ams_storefront",                                              false, WS_SCOPE_STORE, (IMP)hook_ams_storefront,        (IMP *)&orig_ams_storefront,        false },
	{ "ACAccount",                  "ams_storefrontForMediaType:",                                 false, WS_SCOPE_STORE, (IMP)hook_ams_storefront_media,  (IMP *)&orig_ams_storefront_media,  false },
	{ "ACAccount",                  "ams_copyStorefrontFromAccount:",                              false, WS_SCOPE_STORE, (IMP)hook_copy_storefront,       (IMP *)&orig_copy_storefront,       false },
	{ "AMSBagNetworkDataSource",    "cachedStorefront",                                            false, WS_SCOPE_STORE, (IMP)hook_cached_storefront,     (IMP *)&orig_cached_storefront,     false },
	{ "AMSBagFixedAccountProvider", "bagStorefrontForAccountMediaType:",                           false, WS_SCOPE_STORE, (IMP)hook_bag_sf_fixed,          (IMP *)&orig_bag_sf_fixed,          false },
	{ "AMSBagActiveAccountProvider","bagStorefrontForAccountMediaType:",                           false, WS_SCOPE_STORE, (IMP)hook_bag_sf_active,         (IMP *)&orig_bag_sf_active,         false },
	{ "ACAccountStore",             "_ams_localiTunesAccountForAccountMediaType:updateStorefront:",false, WS_SCOPE_STORE, (IMP)hook_acct_for_media,        (IMP *)&orig_acct_for_media,        false },
	{ "ACAccountStore",             "_updateStorefrontInLocalAccount:",                            false, WS_SCOPE_STORE, (IMP)hook_update_sf,             (IMP *)&orig_update_sf,             false },
	{ "NSMutableURLRequest",        "ams_addCookiesForAccount:clientInfo:bag:cleanupGlobalCookies:", false, WS_SCOPE_STORE, (IMP)hook_add_cookies4,        (IMP *)&orig_add_cookies4,          false },
	{ "AMSUserAgent",               "_sharedComponentFairPlayDeviceType",                          false, WS_SCOPE_FP_ALL, (IMP)hook_fp_devtype,           (IMP *)&orig_fp_devtype,            false },
	{ "AMSDefaults",                "enableRemoteSecuritySigning",                                 true,  WS_SCOPE_STORE | WS_SCOPE_ACCOUNTSD, (IMP)hook_no_remote_signing, (IMP *)&orig_no_remote_signing_cls, false },
	{ "AMSURLRequestEncoder",       "enableRemoteSecuritySigning",                                 false, WS_SCOPE_STORE | WS_SCOPE_ACCOUNTSD, (IMP)hook_no_remote_signing, (IMP *)&orig_no_remote_signing_inst, false },
	{ "AMSDefaults",                "reversePushEnabled",                                          true,  WS_SCOPE_STORE, (IMP)hook_reverse_push_enabled,  (IMP *)&orig_reverse_push_enabled,  false },
	{ "AMSURLProtocolHandler",      "shouldEnableReversePushForTask:",                             false, WS_SCOPE_STORE, (IMP)hook_should_enable_rp,      (IMP *)&orig_should_enable_rp,      false },
	{ "NSMutableURLRequest",        "initWithURL:cachePolicy:timeoutInterval:",                    false, WS_SCOPE_HTTP3_CFG, (IMP)hook_mreq_init_url,   (IMP *)&orig_mreq_init_url,   false },
	{ "NSMutableURLRequest",        "setURL:",                                                     false, WS_SCOPE_HTTP3_CFG, (IMP)hook_mreq_set_url,    (IMP *)&orig_mreq_set_url,    false },
	{ "NSURLSessionConfiguration",  "defaultSessionConfiguration",                                 true,  WS_SCOPE_HTTP3_CFG, (IMP)hook_cfg_default,     (IMP *)&orig_cfg_default,     false },
	{ "NSURLSessionConfiguration",  "ephemeralSessionConfiguration",                               true,  WS_SCOPE_HTTP3_CFG, (IMP)hook_cfg_ephemeral,   (IMP *)&orig_cfg_ephemeral,   false },
	{ "NSURLSessionConfiguration",  "backgroundSessionConfigurationWithIdentifier:",               true,  WS_SCOPE_HTTP3_CFG, (IMP)hook_cfg_background,  (IMP *)&orig_cfg_background,  false },
	{ "NSURLSessionConfiguration",  "setWaitsForConnectivity:",                                    false, WS_SCOPE_AUTH_PROXY,(IMP)hook_cfg_set_waits,   (IMP *)&orig_cfg_set_waits,   false },
	{ "__NSCFURLSessionConfiguration", "setWaitsForConnectivity:",                                 false, WS_SCOPE_AUTH_PROXY,(IMP)hook_cfg_set_waits_cf,(IMP *)&orig_cfg_set_waits_cf,false },
	{ "NSURLSessionConfiguration",  "setProtocolClasses:",                                         false, WS_SCOPE_AUTH_PROXY,(IMP)hook_cfg_set_proto_classes,   (IMP *)&orig_cfg_set_proto_classes,   false },
	{ "__NSCFURLSessionConfiguration", "setProtocolClasses:",                                      false, WS_SCOPE_AUTH_PROXY,(IMP)hook_cfg_set_proto_classes_cf,(IMP *)&orig_cfg_set_proto_classes_cf,false },
	{ "AMSURLSession",              "initWithConfiguration:delegate:delegateQueue:",               false, WS_SCOPE_STORE | WS_SCOPE_ACCOUNTSD, (IMP)hook_ams_sess_init_cfg, (IMP *)&orig_ams_sess_init_cfg, false },
	{ "C2RequestOptions",           "sessionConfigurationWithName:",                               false, WS_SCOPE_CLOUDD,    (IMP)hook_c2_sess_cfg_name,(IMP *)&orig_c2_sess_cfg_name,false },
	{ "C2RequestOptions",           "copyAndDecorateRequest:",                                     false, WS_SCOPE_CLOUDD,    (IMP)hook_c2_copy_decorate_req, (IMP *)&orig_c2_copy_decorate_req, false },
	{ "C2RequestOptions",           "decorateTask:",                                               false, WS_SCOPE_CLOUDD,    (IMP)hook_c2_decorate_task, (IMP *)&orig_c2_decorate_task, false },
	{ "CKPersona",                  "personaWithIdentifier:error:",                                true,  WS_SCOPE_CLOUDD,    (IMP)hook_ckp_with_id_err,  (IMP *)&orig_ckp_with_id_err,  false },
	{ "CKPersona",                  "initWithIdentifier:type:",                                    false, WS_SCOPE_CLOUDD,    (IMP)hook_ckp_init_id_type, (IMP *)&orig_ckp_init_id_type, false },
	{ "UMUserPersonaAttributes",    "personaAttributesForPersonaUniqueString:",                    true,  WS_SCOPE_CLOUDD,    (IMP)hook_um_attr_for_str,  (IMP *)&orig_um_attr_for_str,  false },
	{ "UMUserPersonaAttributes",    "personaAttributesForPersonaUniqueString:withError:",          true,  WS_SCOPE_CLOUDD,    (IMP)hook_um_attr_for_str_err, (IMP *)&orig_um_attr_for_str_err, false },
	{ "CKDAccountStore",            "primaryAccountWithPersonaIdentifier:",                        false, WS_SCOPE_CLOUDD,    (IMP)hook_ckd_acct_primary_for_persona, (IMP *)&orig_ckd_acct_primary_for_persona, false },

	/* Storefront apiToken capture + accountsd /auth/v1/native->fast + MediaToken + Icon fix + PAT + BagShim + ACD seed */
	{ "AMSURLSession",              "createDataTaskWithRequest:signpostID:activity:dataTaskCreationCompletionHandler:requestCompletionHandler:", false, WS_SCOPE_STORE | WS_SCOPE_ACCOUNTSD, (IMP)hook_sess_create, (IMP *)&orig_sess_create, false },
	{ "AMSMediaTokenService",       "fetchMediaToken",                                             false, WS_SCOPE_STORE, (IMP)hook_fetch_media_token,     (IMP *)&orig_fetch_media_token,     false },
	{ "AMSURLResult",               "data",                                                        false, WS_SCOPE_STORE, (IMP)hook_result_data,           (IMP *)&orig_result_data,           false },
	{ "NSPPrivateAccessTokenFetcher", "fetchTokenWithQueue:completionHandler:",                    false, WS_SCOPE_STORE, (IMP)hook_pat_fetch,             (IMP *)&orig_pat_fetch,             false },
	{ "ISAMSBagShim",               "arrayForKey:",                                                false, WS_SCOPE_STORE, (IMP)hook_shim_arrayForKey,      (IMP *)&orig_shim_arrayForKey,      false },
	{ "ISAMSBagShim",               "_bagValueForKey:valueType:",                                  false, WS_SCOPE_STORE, (IMP)hook_shim_bagVal,           (IMP *)&orig_shim_bagVal,           false },
	{ "ACDDatabaseConnection",      "managedObjectContext",                                        false, WS_SCOPE_ACCOUNTSD, (IMP)hook_acd_moc,           (IMP *)&orig_acd_moc,               false },

	/* AMSMescal / AMSMescalSession / AMSMescalFairPlay signing + ARC-safe stub hooks & FairPlay guards */
	{ "AMSMescalSession",           "signData:bag:error:",                                         false, WS_SCOPE_STORE | WS_SCOPE_ACCOUNTSD, (IMP)hook_mescal_session_signErr, (IMP *)&orig_mescal_session_signErr, false },
	{ "AMSMescalSession",           "signData:bag:",                                               false, WS_SCOPE_STORE | WS_SCOPE_ACCOUNTSD, (IMP)hook_mescal_session_signBag, (IMP *)&orig_mescal_session_signBag, false },
	{ "AMSMescal",                  "signaturePromiseFromData:type:bag:",                          true,  WS_SCOPE_STORE | WS_SCOPE_ACCOUNTSD, (IMP)hook_mescal_sigPromise,      (IMP *)&orig_mescal_sigPromise,      false },
	{ "AMSMescalFairPlay",          "signData:error:",                                             false, WS_SCOPE_STORE | WS_SCOPE_ACCOUNTSD, (IMP)hook_fp_signData,            (IMP *)&orig_fp_signData,            false },
	{ "AMSMescalFairPlay",          "initWithMescalType:logKey:error:",                            false, WS_SCOPE_STORE | WS_SCOPE_ACCOUNTSD, (IMP)hook_fp_initType,     (IMP *)&orig_fp_initType,     false },
	{ "AMSMescalFairPlay",          "exchangeData:error:",                                         false, WS_SCOPE_STORE | WS_SCOPE_ACCOUNTSD, (IMP)hook_fp_exchangeData, (IMP *)&orig_fp_exchangeData, false },
	{ "AMSMescalFairPlay",          "isComplete",                                                  false, WS_SCOPE_STORE | WS_SCOPE_ACCOUNTSD, (IMP)hook_fp_isComplete,   (IMP *)&orig_fp_isComplete,   false },
	{ "AMSMescalFairPlay",          "verifySignature:forData:error:",                              false, WS_SCOPE_STORE | WS_SCOPE_ACCOUNTSD, (IMP)hook_fp_verifySig,    (IMP *)&orig_fp_verifySig,    false },
	{ "AMSMescalFairPlay",          "verifyPrimeSignature:error:",                                 false, WS_SCOPE_STORE | WS_SCOPE_ACCOUNTSD, (IMP)hook_fp_verifyPrime,  (IMP *)&orig_fp_verifyPrime,  false },
	{ "AMSFairPlayContext",         "fairplayContextIDWithError:",                                 false, WS_SCOPE_FP_ALL, (IMP)hook_ams_fp_ctx_id,        (IMP *)&orig_ams_fp_ctx_id,         false },
	{ "AMSKeybag",                  "fairplayContextWithError:",                                   false, WS_SCOPE_FP_ALL, (IMP)hook_kb_fp_ctx,            (IMP *)&orig_kb_fp_ctx,             false },
	{ "AMSKeybag",                  "fairplayContextWithErrorForSwift:",                           false, WS_SCOPE_FP_ALL, (IMP)hook_kb_fp_ctx_swift,      (IMP *)&orig_kb_fp_ctx_swift,       false },
	{ "AMSKeybag",                  "importDiversityBagWithData:error:",                           false, WS_SCOPE_FP_ALL, (IMP)hook_kb_import_div,        (IMP *)&orig_kb_import_div,         false },
	{ "AMSKeybag",                  "importKeybagWithData:error:",                                 false, WS_SCOPE_AMS_ANI,(IMP)hook_kb_import,            (IMP *)&orig_kb_import,             false },
	{ "AMSKeybag",                  "importKeybagData:outError:",                                  false, WS_SCOPE_AMS_ANI,(IMP)hook_kb_import_legacy,     (IMP *)&orig_kb_import_legacy,      false },
	{ "AMSKeybag",                  "keybagSyncDataWithAccountID:transactionType:error:",          false, WS_SCOPE_AMS_ANI,(IMP)hook_kb_sync_acct,         (IMP *)&orig_kb_sync_acct,          false },
	{ "AMSKeybag",                  "keybagSyncData:transactionType:outError:",                    false, WS_SCOPE_AMS_ANI,(IMP)hook_kb_sync_legacy,       (IMP *)&orig_kb_sync_legacy,        false },
	{ "AMSKeybag",                  "keybagSyncDataWithAccountID:transactionType:errorForSwift:",  false, WS_SCOPE_AMS_ANI,(IMP)hook_kb_sync_swift,        (IMP *)&orig_kb_sync_swift,         false },
	{ "SSDevice",                   "_fairPlayDeviceTypeString",                                   false, WS_SCOPE_FP_ALL, (IMP)hook_ss_fp_devtype,        (IMP *)&orig_ss_fp_devtype,         false },
	{ "SSVFairPlaySAPContext",      "initWithSAPVersion:",                                         false, WS_SCOPE_FP_ALL, (IMP)hook_ssv_sap_ctx_init,     (IMP *)&orig_ssv_sap_ctx_init,      false },
	{ "SSVFairPlaySAPSession",      "signatureWithData:error:",                                    false, WS_SCOPE_STORE,  (IMP)hook_ssv_sig_err,          (IMP *)&orig_ssv_sig_err,           false },
	{ "SSVFairPlaySAPSession",      "_signData:error:",                                            false, WS_SCOPE_STORE,  (IMP)hook_ssv_isign_err,        (IMP *)&orig_ssv_isign_err,         false },
	{ "SSVFairPlaySAPSession",      "signData:completionBlock:",                                   false, WS_SCOPE_STORE,  (IMP)hook_ssv_sign_comp,        (IMP *)&orig_ssv_sign_comp,         false },
	{ "SSVFairPlaySAPSession",      "primed",                                                      false, WS_SCOPE_STORE,  (IMP)hook_ssv_primed,           (IMP *)&orig_ssv_primed,            false },
	{ "SSVFairPlaySubscriptionController", "_enumerateSubscriptionInfoUsingBlock:",                false, WS_SCOPE_FP_ALL, (IMP)hook_ssv_sub_enum,         (IMP *)&orig_ssv_sub_enum,          false },
	{ "SSVFairPlaySubscriptionController", "subscriptionStatusForAccountUniqueIdentifier:",        false, WS_SCOPE_FP_ALL, (IMP)hook_ssv_sub_status,       (IMP *)&orig_ssv_sub_status,        false },
	{ "SSVFairPlaySubscriptionController", "stopSubscriptionLease:",                               false, WS_SCOPE_FP_ALL, (IMP)hook_ssv_sub_stop,         (IMP *)&orig_ssv_sub_stop,          false },
	{ "SSVFairPlaySubscriptionController", "importSubscriptionKeyBagData:returningError:",         false, WS_SCOPE_FP_ALL, (IMP)hook_ssv_sub_import1,      (IMP *)&orig_ssv_sub_import1,       false },
	{ "SSVFairPlaySubscriptionController", "importSubscriptionKeyBagData:leaseInfoData:returningError:", false, WS_SCOPE_FP_ALL, (IMP)hook_ssv_sub_import2, (IMP *)&orig_ssv_sub_import2,       false },
	{ "SSVFairPlaySubscriptionController", "generateSubscriptionBagRequestWithAccountUniqueIdentifier:transactionType:machineIDData:returningSubscriptionBagData:error:", false, WS_SCOPE_FP_ALL, (IMP)hook_ssv_sub_genbag, (IMP *)&orig_ssv_sub_genbag, false },
	{ "NSXPCConnection",            "initWithMachServiceName:options:",                            false, WS_SCOPE_FP_ALL, (IMP)hook_fp_xpc_init_mach,     (IMP *)&orig_fp_xpc_init_mach,      false },

	/* Stage A BAA Exclusion & AKBAAAttestationData */
	{ "AKDevice",                     "isStrongDeviceIdentitySupported",                           false, WS_SCOPE_BAA, (IMP)hook_ak_device_strong_id,       (IMP *)&orig_ak_device_strong_id,       false },
	{ "AKStrongDeviceIdentitySigner", "_shouldExcludeBAAForProcessName:requestHostName:completion:", false, WS_SCOPE_BAA, (IMP)hook_ak_should_exclude_baa,   (IMP *)&orig_ak_should_exclude_baa,     false },
	{ "AKBAAAttestationData",         "updateFromAnisetteData:",                                   false, WS_SCOPE_BAA, (IMP)hook_baa_update_from_anisette,  (IMP *)&orig_baa_update_from_anisette,  false },
	{ "AKBAAAttestationData",         "encodeWithCoder:",                                          false, WS_SCOPE_BAA, (IMP)hook_baa_encode_with_coder,     (IMP *)&orig_baa_encode_with_coder,     false },
	{ "AKBAAAttestationData",         "allHeaders",                                                false, WS_SCOPE_BAA, (IMP)hook_baa_all_headers,           (IMP *)&orig_baa_all_headers,           false },

	/* Stage A AKNativeAnisetteService (akd) */
	{ "AKNativeAnisetteService", "fetchAnisetteDataAndProvisionIfNecessary:withCompletion:",       false, WS_SCOPE_ALL, (IMP)hook_nat_fetch,                 (IMP *)&orig_nat_fetch,                 false },
	{ "AKNativeAnisetteService", "provisionAnisetteWithCompletion:",                               false, WS_SCOPE_ALL, (IMP)hook_nat_prov,                  (IMP *)&orig_nat_prov,                  false },
	{ "AKNativeAnisetteService", "syncAnisetteWithSIMData:completion:",                            false, WS_SCOPE_ALL, (IMP)hook_nat_sync,                  (IMP *)&orig_nat_sync,                  false },
	{ "AKNativeAnisetteService", "eraseAnisetteWithCompletion:",                                   false, WS_SCOPE_ALL, (IMP)hook_nat_erase,                 (IMP *)&orig_nat_erase,                 false },
	{ "AKNativeAnisetteService", "legacyAnisetteDataForDSID:withCompletion:",                      false, WS_SCOPE_ALL, (IMP)hook_nat_legacy,                (IMP *)&orig_nat_legacy,                false },
	{ "AKNativeAnisetteService", "fetchAttestationDataForRequestData:completion:",                 false, WS_SCOPE_ALL, (IMP)hook_nat_att_req,               (IMP *)&orig_nat_att_req,               false },
	{ "AKNativeAnisetteService", "_isProcessExemptedFromVMBAA",                                    false, WS_SCOPE_BAA, (IMP)hook_nat_vm_baa_exempt,         (IMP *)&orig_nat_vm_baa_exempt,         false },

	/* Stage A AKAnisetteProvisioningService (14 XPC daemon methods) */
	{ "AKAnisetteProvisioningService", "fetchAnisetteDataForContext:provisionIfNecessary:withCompletion:", false, WS_SCOPE_ALL, (IMP)hook_svc_fetch,         (IMP *)&orig_svc_fetch,                 false },
	{ "AKAnisetteProvisioningService", "provisionAnisetteForContext:withCompletion:",              false, WS_SCOPE_ALL, (IMP)hook_svc_prov,                  (IMP *)&orig_svc_prov,                  false },
	{ "AKAnisetteProvisioningService", "syncAnisetteForContext:withSIMData:completion:",           false, WS_SCOPE_ALL, (IMP)hook_svc_sync,                  (IMP *)&orig_svc_sync,                  false },
	{ "AKAnisetteProvisioningService", "fetchAnisetteDataAndProvisionIfNecessary:device:completion:", false, WS_SCOPE_ALL, (IMP)hook_svc_fetch_dev,          (IMP *)&orig_svc_fetch_dev,             false },
	{ "AKAnisetteProvisioningService", "provisionAnisetteForDevice:completion:",                   false, WS_SCOPE_ALL, (IMP)hook_svc_prov_dev,              (IMP *)&orig_svc_prov_dev,              false },
	{ "AKAnisetteProvisioningService", "syncAnisetteWithSIMData:device:completion:",               false, WS_SCOPE_ALL, (IMP)hook_svc_sync_dev,              (IMP *)&orig_svc_sync_dev,              false },
	{ "AKAnisetteProvisioningService", "eraseAnisetteForDevice:completion:",                       false, WS_SCOPE_ALL, (IMP)hook_svc_erase_dev,             (IMP *)&orig_svc_erase_dev,             false },
	{ "AKAnisetteProvisioningService", "resetDeviceIdentityWithCompletion:",                       false, WS_SCOPE_ALL, (IMP)hook_svc_reset_id,              (IMP *)&orig_svc_reset_id,              false },
	{ "AKAnisetteProvisioningService", "setTimeAdjustmentWithServerTime:completion:",              false, WS_SCOPE_ALL, (IMP)hook_svc_set_time_adj,          (IMP *)&orig_svc_set_time_adj,          false },
	{ "AKAnisetteProvisioningService", "refreshBAADeviceTokenWithCompletion:",                     false, WS_SCOPE_ALL, (IMP)hook_svc_refresh_baa,           (IMP *)&orig_svc_refresh_baa,           false },
	{ "AKAnisetteProvisioningService", "legacyAnisetteDataForDSID:device:completion:",             false, WS_SCOPE_ALL, (IMP)hook_svc_legacy_dev,            (IMP *)&orig_svc_legacy_dev,            false },
	{ "AKAnisetteProvisioningService", "legacyAnisetteDataForContext:DSID:withCompletion:",        false, WS_SCOPE_ALL, (IMP)hook_svc_legacy_ctx,            (IMP *)&orig_svc_legacy_ctx,            false },
	{ "AKAnisetteProvisioningService", "attestationDataForRequestData:completion:",                false, WS_SCOPE_ALL, (IMP)hook_svc_att_req,               (IMP *)&orig_svc_att_req,               false },
	{ "AKAnisetteProvisioningService", "attestationDataForDevice:withRequest:completion:",         false, WS_SCOPE_ALL, (IMP)hook_svc_att_dev,               (IMP *)&orig_svc_att_dev,               false },

	/* Stage A AKAnisetteProvisioningController (15 client methods) */
	{ "AKAnisetteProvisioningController", "anisetteDataWithError:",                                false, WS_SCOPE_ALL, (IMP)hook_apc_data_err,              (IMP *)&orig_apc_data_err,              false },
	{ "AKAnisetteProvisioningController", "anisetteDataWithCompletion:",                           false, WS_SCOPE_ALL, (IMP)hook_apc_data_comp,             (IMP *)&orig_apc_data_comp,             false },
	{ "AKAnisetteProvisioningController", "anisetteDataForURLRequest:error:",                      false, WS_SCOPE_ALL, (IMP)hook_apc_req_err,               (IMP *)&orig_apc_req_err,               false },
	{ "AKAnisetteProvisioningController", "anisetteDataForURLRequest:completion:",                 false, WS_SCOPE_ALL, (IMP)hook_apc_req_comp,              (IMP *)&orig_apc_req_comp,              false },
	{ "AKAnisetteProvisioningController", "fetchAnisetteDataAndProvisionIfNecessary:error:",       false, WS_SCOPE_ALL, (IMP)hook_apc_fetch_err,             (IMP *)&orig_apc_fetch_err,             false },
	{ "AKAnisetteProvisioningController", "fetchAnisetteDataAndProvisionIfNecessary:withCompletion:", false, WS_SCOPE_ALL, (IMP)hook_apc_fetch_comp,         (IMP *)&orig_apc_fetch_comp,            false },
	{ "AKAnisetteProvisioningController", "_fetchAnisetteDataAndProvisionIfNecessary:error:",      false, WS_SCOPE_ALL, (IMP)hook_apc_ifetch_err,            (IMP *)&orig_apc_ifetch_err,            false },
	{ "AKAnisetteProvisioningController", "_fetchAnisetteDataAndProvisionIfNecessary:withCompletion:", false, WS_SCOPE_ALL, (IMP)hook_apc_ifetch_comp,       (IMP *)&orig_apc_ifetch_comp,           false },
	{ "AKAnisetteProvisioningController", "legacyAnisetteDataForDSID:withCompletion:",             false, WS_SCOPE_ALL, (IMP)hook_apc_legacy_comp,           (IMP *)&orig_apc_legacy_comp,           false },
	{ "AKAnisetteProvisioningController", "syncWithSIMData:completion:",                           false, WS_SCOPE_ALL, (IMP)hook_apc_sync_comp,             (IMP *)&orig_apc_sync_comp,             false },
	{ "AKAnisetteProvisioningController", "eraseWithCompletion:",                                  false, WS_SCOPE_ALL, (IMP)hook_apc_erase_comp,            (IMP *)&orig_apc_erase_comp,            false },
	{ "AKAnisetteProvisioningController", "resetDeviceIdentityWithCompletion:",                    false, WS_SCOPE_ALL, (IMP)hook_apc_reset_id,              (IMP *)&orig_apc_reset_id,              false },
	{ "AKAnisetteProvisioningController", "setTimeAdjustmentWithServerTime:completion:",           false, WS_SCOPE_ALL, (IMP)hook_apc_set_time_adj,          (IMP *)&orig_apc_set_time_adj,          false },
	{ "AKAnisetteProvisioningController", "refreshBAADeviceTokenWithCompletion:",                  false, WS_SCOPE_ALL, (IMP)hook_apc_refresh_baa,           (IMP *)&orig_apc_refresh_baa,           false },
	{ "AKAnisetteProvisioningController", "provisionWithCompletion:",                              false, WS_SCOPE_ALL, (IMP)hook_apc_prov_comp,             (IMP *)&orig_apc_prov_comp,             false },

	/* Stage A NSMutableURLRequest (AuthKit) headers, per-device serial & AuthKitUI ServerResourceLoadDelegate */
	{ "NSMutableURLRequest", "ak_addAnisetteHeaders",                                              false, WS_SCOPE_ALL, (IMP)hook_ak_add_anisette_hdrs,      (IMP *)&orig_ak_add_anisette_hdrs,      false },
	{ "NSMutableURLRequest", "ak_addAttestationDataHeaders",                                       false, WS_SCOPE_ALL, (IMP)hook_ak_add_attest_hdrs,        (IMP *)&orig_ak_add_attest_hdrs,        false },
	{ "NSMutableURLRequest", "ak_addClientInfoHeader",                                             false, WS_SCOPE_ALL, (IMP)hook_ak_add_client_info_hdr,    (IMP *)&orig_ak_add_client_info_hdr,    false },
	{ "NSMutableURLRequest", "ak_addDeviceUDIDHeader",                                             false, WS_SCOPE_ALL, (IMP)hook_ak_add_device_udid_hdr,    (IMP *)&orig_ak_add_device_udid_hdr,    false },
	{ "NSMutableURLRequest", "ak_addProvisioningUDIDHeader",                                       false, WS_SCOPE_ALL, (IMP)hook_ak_add_prov_udid_hdr,      (IMP *)&orig_ak_add_prov_udid_hdr,      false },
	{ "NSMutableURLRequest", "ak_addSerialNumberHeader",                                           false, WS_SCOPE_ALL, (IMP)hook_ak_add_serial_hdr,         (IMP *)&orig_ak_add_serial_hdr,         false },
	{ "NSMutableURLRequest", "ak_addDeviceSerialNumberHeader",                                     false, WS_SCOPE_ALL, (IMP)hook_ak_add_dev_serial_hdr,     (IMP *)&orig_ak_add_dev_serial_hdr,     false },
	{ "AKDevice",            "serialNumber",                                                       false, WS_SCOPE_ALL, (IMP)hook_ak_device_serial,          (IMP *)&orig_ak_device_serial,          false },
	{ "AADeviceInfo",        "serialNumber",                                                       false, WS_SCOPE_ALL, (IMP)hook_aa_devinfo_serial_inst,    (IMP *)&orig_aa_devinfo_serial_inst,    false },
	{ "AADeviceInfo",        "serialNumber",                                                       true,  WS_SCOPE_ALL, (IMP)hook_aa_devinfo_serial_cls,     (IMP *)&orig_aa_devinfo_serial_cls,     false },
	{ "AKAppleIDServerResourceLoadDelegate", "signRequestWithCommonHeaders:",                      false, WS_SCOPE_ALL, (IMP)hook_ak_srl_sign_common,        (IMP *)&orig_ak_srl_sign_common,        false },
	{ "AKAppleIDServerResourceLoadDelegate", "signRequest:withCompletionHandler:",                 false, WS_SCOPE_ALL, (IMP)hook_ak_srl_sign_async,         (IMP *)&orig_ak_srl_sign_async,         false },

	/* Stage A akd AIASSession & PushHelperService */
	{ "AIASSession",                "requestWithURL:data:clientInfo:proxiedClientInfo:companionClientInfo:appleITeamId:appleIClientId:additionalHeaders:", false, WS_SCOPE_AKD, (IMP)hook_aias_request_with_url, (IMP *)&orig_aias_req_with_url, false },
	{ "AIASSession",                "URLSession:task:didCompleteWithError:",                       false, WS_SCOPE_AKD, (IMP)hook_aias_task_complete,    (IMP *)&orig_aias_task_complete,    false },
	{ "AIASSession",                "URLSession:taskIsWaitingForConnectivity:",                    false, WS_SCOPE_AKD, (IMP)hook_aias_waiting_for_conn, (IMP *)&orig_aias_waiting_for_conn, false },
	{ "AKAppleIDPushHelperService", "_publicAPSToken",                                             false, WS_SCOPE_AKD, (IMP)hook_ak_public_aps_token,       (IMP *)&orig_ak_public_aps_token,       false },
	{ "AKAppleIDPushHelperService", "_shouldProcessPushMessage:withAccount:",                      false, WS_SCOPE_AKD, (IMP)hook_ak_should_process_push,    (IMP *)&orig_ak_should_process_push,    false },

	/* Stage A AppleAccount (Preferences / appleaccountd / accountsd / ind / familycircled) */
	{ "AADeviceProvisioningSession", "deviceProvisioningInfo",                                     false, WS_SCOPE_AA,  (IMP)hook_aa_dev_prov_info,          (IMP *)&orig_aa_dev_prov_info,          false },
	{ "AAURLSessionContext",         "_additionalAbsintheHeadersForData:withFlowID:completion:",   false, WS_SCOPE_AA,  (IMP)hook_aa_absinthe_hdrs,          (IMP *)&orig_aa_absinthe_hdrs,          false },
	{ "AAAbsintheSigner",            "signatureForData:completion:",                               false, WS_SCOPE_AA,  (IMP)hook_aa_absinthe_signer_sig,    (IMP *)&orig_aa_absinthe_signer_sig,    false },
	{ "AAURLSessionContext",         "URLSession:task:getAppleIDHeadersForResponse:completionHandler:", false, WS_SCOPE_AA, (IMP)hook_aa_ctx_appleid_hdrs,   (IMP *)&orig_aa_ctx_appleid_hdrs,       false },
	{ "AARequest",                   "urlRequest",                                                 false, WS_SCOPE_AA,  (IMP)hook_aa_base_req_url_req,       (IMP *)&orig_aa_base_req_url_req,       false },
	{ "AALoginDelegatesRequest",     "urlRequest",                                                 false, WS_SCOPE_AA,  (IMP)hook_aa_login_delegates_url_req,(IMP *)&orig_aa_login_delegates_url_req,false },
	{ "AALoginAccountRequest",       "urlRequest",                                                 false, WS_SCOPE_AA,  (IMP)hook_aa_login_acct_url_req,     (IMP *)&orig_aa_login_acct_url_req,     false },
	{ "NSMutableURLRequest",         "aa_addDeviceIDHeader",                                       false, WS_SCOPE_AA,  (IMP)hook_aa_add_devid_hdr,          (IMP *)&orig_aa_add_devid_hdr,          false },
	{ "AAResponse",                  "initWithHTTPResponse:data:mediaType:",                       false, WS_SCOPE_AA,  (IMP)hook_aa_resp_init_media,        (IMP *)&orig_aa_resp_init_media,        false },
	{ "AALoginAccountResponse",      "_parseResponse:responseBody:",                               false, WS_SCOPE_AA,  (IMP)hook_aa_login_acct_parse,       (IMP *)&orig_aa_login_acct_parse,       false },

	/* Settings Sign-Out & IDSSignInController 180s anti-hang hooks */
	{ "AASignOutFlowController",                        "signOutAppleAccount:completion:",                                          false, WS_SCOPE_PREFS | WS_SCOPE_APPLEACCOUNTD, (IMP)hook_aa_so_start,                 (IMP *)&orig_aa_so_start,                 false },
	{ "AAUISignOutFlowControllerDelegate",              "_completedRestoreFromiCloud:",                                             false, WS_SCOPE_PREFS | WS_SCOPE_APPLEACCOUNTD, (IMP)hook_aaui_completed_restore,      (IMP *)&orig_aaui_completed_restore,      false },
	{ "AAUIAccountConversionSignOutFlowControllerDelegate", "_completedRestoreFromiCloud:",                                         false, WS_SCOPE_PREFS | WS_SCOPE_APPLEACCOUNTD, (IMP)hook_aaui_conv_completed_restore, (IMP *)&orig_aaui_conv_completed_restore, false },
	{ "AAUIDeviceLocatorService",                       "isStateKnown",                                                             false, WS_SCOPE_PREFS | WS_SCOPE_APPLEACCOUNTD, (IMP)hook_aaui_dls_state_known,        (IMP *)&orig_aaui_dls_state_known,        false },
	{ "AAUIDeviceLocatorService",                       "isEnabled",                                                                false, WS_SCOPE_PREFS | WS_SCOPE_APPLEACCOUNTD, (IMP)hook_aaui_dls_enabled,            (IMP *)&orig_aaui_dls_enabled,            false },
	{ "AAFeatureFlags",                                 "isBetterSignOutEnabled",                                                   true,  WS_SCOPE_PREFS | WS_SCOPE_APPLEACCOUNTD, (IMP)hook_aa_better_signout,           (IMP *)&orig_aa_better_signout,           false },
	{ "AAUIFeatureFlags",                               "isSignOutRedesignEnabled",                                                 true,  WS_SCOPE_PREFS | WS_SCOPE_APPLEACCOUNTD, (IMP)hook_aaui_signout_redesign,       (IMP *)&orig_aaui_signout_redesign,       false },
	{ "AAUISignOutController",                          "_dataclassOptions",                                                        false, WS_SCOPE_PREFS | WS_SCOPE_APPLEACCOUNTD, (IMP)hook_aaui_so_dataclass_opts,      (IMP *)&orig_aaui_so_dataclass_opts,      false },
	{ "IDSSignInController",                            "signInTimeout",                                                            false, WS_SCOPE_PREFS,                          (IMP)hook_ids_signin_timeout,          (IMP *)&orig_ids_signin_timeout,          false },
	{ "IDSSignInController",                            "signInUsername:withProvidedCredential:onService:waitUntilRegistered:completion:", false, WS_SCOPE_PREFS,                     (IMP)hook_ids_signin_cred,             (IMP *)&orig_ids_signin_cred,             false },
	{ "IDSSignInController",                            "signInUsername:onService:waitUntilRegistered:withCompletion:",             false, WS_SCOPE_PREFS,                          (IMP)hook_ids_signin_user,             (IMP *)&orig_ids_signin_user,             false },
	{ "ACDAccountNotifier",                             "canRemoveAccount:inStore:error:",                                          false, WS_SCOPE_ACCOUNTSD,                      (IMP)hook_acd_can_remove,              (IMP *)&orig_acd_can_remove,              false },

	/* Stage A AMS Store Anisette (V1 MD + V1.5 AMD + Action + ProvisionTask) */
	{ "AMSAnisette",              "_headersForRequest:account:type:",                              true,  WS_SCOPE_AMS_ANI, (IMP)hook_ams_anisette_ihdrs,    (IMP *)&orig_ams_anisette_ihdrs,        false },
	{ "AMSAnisette",              "_handleActionName:actionData:account:type:bag:",                true,  WS_SCOPE_AMS_ANI, (IMP)hook_ams_ani_handle_action, (IMP *)&orig_ams_ani_handle_action,     false },
	{ "AMSAnisette",              "_eraseProvisioningForType:account:",                            true,  WS_SCOPE_AMS_ANI, (IMP)hook_ams_ani_erase,         (IMP *)&orig_ams_ani_erase,             false },
	{ "AMSAnisette",              "_syncMachineWithActionData:type:account:bag:",                  true,  WS_SCOPE_AMS_ANI, (IMP)hook_ams_ani_sync,          (IMP *)&orig_ams_ani_sync,              false },
	{ "AMSAnisetteProvisionTask", "_startProvisioningWithOutputSessionID:error:",                  false, WS_SCOPE_AMS_ANI, (IMP)hook_ams_prov_start,        (IMP *)&orig_ams_prov_start,            false },
	{ "AMSAnisetteProvisionTask", "_processFinishProvisioningResult:sessionID:error:",             false, WS_SCOPE_AMS_ANI, (IMP)hook_ams_prov_finish,       (IMP *)&orig_ams_prov_finish,           false },

	/* cdpd Non-SEP Recovery Guard (clearFollowUpWithContext:completion: intentionally unhooked) */
	{ "CDPDClientHandler", "handleCloudDataProtectionStateWithContext:uiProvider:completion:",     false, WS_SCOPE_CDPD, (IMP)hook_cdpd_handle_state,        (IMP *)&orig_cdpd_handle_state,         false },
	{ "CDPDClientHandler", "repairCloudDataProtectionStateWithContext:uiProvider:completion:",     false, WS_SCOPE_CDPD, (IMP)hook_cdpd_repair_cdp,          (IMP *)&orig_cdpd_repair_cdp,           false },
	{ "CDPDClientHandler", "repairPDPStateWithContext:uiProvider:completion:",                     false, WS_SCOPE_CDPD, (IMP)hook_cdpd_repair_pdp,          (IMP *)&orig_cdpd_repair_pdp,           false },
	{ "CDPDClientHandler", "shouldPerformRepairForContext:forceFetch:completion:",                 false, WS_SCOPE_CDPD, (IMP)hook_cdpd_should_repair,       (IMP *)&orig_cdpd_should_repair,        false },
	{ "CDPDClientHandler", "shouldPerformAuthenticatedRepairForContext:forceFetch:completion:",    false, WS_SCOPE_CDPD, (IMP)hook_cdpd_should_auth_repair,  (IMP *)&orig_cdpd_should_auth_repair,   false },
	{ "CDPDClientHandler", "shouldPerformSilentEscrowRecordRepairWithContext:usingCache:completion:", false, WS_SCOPE_CDPD, (IMP)hook_cdpd_should_silent_escrow, (IMP *)&orig_cdpd_should_silent_escrow, false },
	{ "CDPDClientHandler", "postFollowUpWithContext:completion:",                                  false, WS_SCOPE_CDPD, (IMP)hook_cdpd_post_followup,       (IMP *)&orig_cdpd_post_followup,        false },
	{ "CDPDStateMachine",  "shouldAllowCDPEnrollment",                                             false, WS_SCOPE_CDPD, (IMP)hook_cdpd_allow_enroll,        (IMP *)&orig_cdpd_allow_enroll,         false },

	/* Settings -> Battery 24h Usage Graph, Battery Health & Row Icon fallback (Preferences only) */
	{ "BatteryUsageQueryModule",   "queryBackend:withCompletion:",                                 false, WS_SCOPE_PREFS_BATTERY, (IMP)hook_bui_query_backend,       (IMP *)&orig_bui_query_backend,         false },
	{ "PLBatteryUIBackendModel",   "runQuery",                                                     false, WS_SCOPE_PREFS_BATTERY, (IMP)hook_bui_run_query,           (IMP *)&orig_bui_run_query,             false },
	{ "PLClientLogger",            "queryForClientID:withKey:withPayload:",                        false, WS_SCOPE_PREFS_BATTERY, (IMP)hook_pl_query_client,         (IMP *)&orig_pl_query_client,           false },
	{ "PLClientLogger",            "xpcSendMessageWithReply:withClientID:withKey:withPayload:",    false, WS_SCOPE_PREFS_BATTERY, (IMP)hook_pl_xpc_send_reply,       (IMP *)&orig_pl_xpc_send_reply,         false },
	{ "PowerUISmartChargeClient",  "isSmartChargingCurrentlyEnabledWithHandler:",                  false, WS_SCOPE_PREFS_BATTERY, (IMP)hook_pui_smart_enabled_h,     (IMP *)&orig_pui_smart_enabled_h,       false },
	{ "PowerUISmartChargeClient",  "isMCLSupportedWithHandler:",                                   false, WS_SCOPE_PREFS_BATTERY, (IMP)hook_pui_mcl_supp_h,          (IMP *)&orig_pui_mcl_supp_h,            false },
	{ "PowerUISmartChargeClient",  "isMCLCurrentlyEnabledWithHandler:",                            false, WS_SCOPE_PREFS_BATTERY, (IMP)hook_pui_mcl_enabled_h,       (IMP *)&orig_pui_mcl_enabled_h,         false },
	{ "PowerUISmartChargeClient",  "isDEoCSupportedWithHandler:",                                  false, WS_SCOPE_PREFS_BATTERY, (IMP)hook_pui_deoc_supp_h,         (IMP *)&orig_pui_deoc_supp_h,           false },
	{ "PowerUISmartChargeClient",  "isDEoCCurrentlyEnabledWithHandler:",                           false, WS_SCOPE_PREFS_BATTERY, (IMP)hook_pui_deoc_enabled_h,      (IMP *)&orig_pui_deoc_enabled_h,        false },
	{ "PowerUISmartChargeClient",  "availableChargeLimitsWithHandler:",                            false, WS_SCOPE_PREFS_BATTERY, (IMP)hook_pui_avail_limits_h,      (IMP *)&orig_pui_avail_limits_h,        false },
	{ "PowerUISmartChargeClient",  "currentRecommendedChargeLimitWithHandler:",                    false, WS_SCOPE_PREFS_BATTERY, (IMP)hook_pui_rec_limit_h,         (IMP *)&orig_pui_rec_limit_h,           false },
	{ "PowerUISmartChargeClient",  "getMCLLimitWithHandler:",                                      false, WS_SCOPE_PREFS_BATTERY, (IMP)hook_pui_mcl_limit_h,         (IMP *)&orig_pui_mcl_limit_h,           false },
	{ "PowerUISmartChargeClient",  "fullChargeDeadlineWithHandler:",                               false, WS_SCOPE_PREFS_BATTERY, (IMP)hook_pui_deadline_h,          (IMP *)&orig_pui_deadline_h,            false },
	{ "PowerUISmartChargeClient",  "cecFullChargeDeadlineWithHandler:",                            false, WS_SCOPE_PREFS_BATTERY, (IMP)hook_pui_cec_deadline_h,      (IMP *)&orig_pui_cec_deadline_h,        false },
	{ "PowerUISmartChargeClient",  "isOBCEngagedOrChargeLimitedWithHandler:",                      false, WS_SCOPE_PREFS_BATTERY, (IMP)hook_pui_obc_engaged_h,       (IMP *)&orig_pui_obc_engaged_h,         false },
	{ "BatteryHealthUIController", "isBatteryHealthDataReady",                                     false, WS_SCOPE_PREFS_BATTERY, (IMP)hook_bh_data_ready,           (IMP *)&orig_bh_data_ready,             false },
	{ "PKIconImageCache",          "imageForKey:",                                                 false, WS_SCOPE_PREFS_BATTERY, (IMP)hook_pk_icon_cache_img,       (IMP *)&orig_pk_icon_cache_img,         false },
	{ "UIImage",                   "ps_synchronousIconWithTypeIdentifier:",                        true,  WS_SCOPE_PREFS_BATTERY, (IMP)hook_uiimage_ps_sync_icon,    (IMP *)&orig_uiimage_ps_sync_icon,      false },
	{ "ISConcreteIcon",            "imageForDescriptor:",                                          false, WS_SCOPE_PREFS_BATTERY, (IMP)hook_is_concrete_img_desc,    (IMP *)&orig_is_concrete_img_desc,      false },
	{ "ISTypeIcon",                "imageForDescriptor:",                                          false, WS_SCOPE_PREFS_BATTERY, (IMP)hook_is_type_img_desc,        (IMP *)&orig_is_type_img_desc,          false },
	{ "PSSpecifier",               "propertyForKey:",                                              false, WS_SCOPE_PREFS_BATTERY, (IMP)hook_spec_prop_for_key,       (IMP *)&orig_spec_prop_for_key,         false },
	{ "PSTableCell",               "getIcon",                                                      false, WS_SCOPE_PREFS_BATTERY, (IMP)hook_cell_get_icon,           (IMP *)&orig_cell_get_icon,             false },
	{ "PSTableCell",               "getIconFromIconServices",                                      false, WS_SCOPE_PREFS_BATTERY, (IMP)hook_cell_get_is_icon,        (IMP *)&orig_cell_get_is_icon,          false },
	{ "PSTableCell",               "getLazyIcon",                                                  false, WS_SCOPE_PREFS_BATTERY, (IMP)hook_cell_get_lazy_icon,      (IMP *)&orig_cell_get_lazy_icon,        false },
	{ "PSTableCell",               "loadISIconFromSpecifier:",                                     false, WS_SCOPE_PREFS_BATTERY, (IMP)hook_cell_load_is_icon,       (IMP *)&orig_cell_load_is_icon,         false },
	{ "PSTableCell",               "refreshCellContentsWithSpecifier:",                            false, WS_SCOPE_PREFS_BATTERY, (IMP)hook_cell_refresh_spec,       (IMP *)&orig_cell_refresh_spec,         false },
	{ "_TtC11Preferences35PSSpecifierContentConfigurationCell", "refreshCellContentsWithSpecifier:", false, WS_SCOPE_PREFS_BATTERY, (IMP)hook_swift_cell_refresh_spec, (IMP *)&orig_swift_cell_refresh_spec, false },
	{ "UITableViewCell",           "setContentConfiguration:",                                     false, WS_SCOPE_PREFS_BATTERY, (IMP)hook_tvcell_set_content_cfg,  (IMP *)&orig_tvcell_set_content_cfg,    false },
	{ "PSListController",          "getIconForSpecifier:",                                         false, WS_SCOPE_PREFS_BATTERY, (IMP)hook_list_ctrl_icon_for_spec, (IMP *)&orig_list_ctrl_icon_for_spec,   false },

	/* Standalone apsd P12 client identity & BAA opt-out (apsd only) */
	{ "APSIdentityUtilities",              "baaPushIdentityEnabled",                               false, WS_SCOPE_APSD,  (IMP)hook_aps_util_baa_enabled,    (IMP *)&orig_aps_util_baa_enabled,      false },
	{ "APSIdentityUtilities",              "useMultiIdentityProvider",                             false, WS_SCOPE_APSD,  (IMP)hook_aps_util_use_multi,      (IMP *)&orig_aps_util_use_multi,        false },
	{ "APSIdentityUtilities",              "deviceIdentitySupported",                              false, WS_SCOPE_APSD,  (IMP)hook_aps_util_dev_id_supported,(IMP *)&orig_aps_util_dev_id_supported, false },
	{ "APSIdentityUtilities",              "albertIdentitySupported",                              false, WS_SCOPE_APSD,  (IMP)hook_aps_util_albert_supported,(IMP *)&orig_aps_util_albert_supported, false },
	{ "APSKeychainClientIdentityProvider", "_copyClientIdentityFromKeychain:",                     false, WS_SCOPE_APSD,  (IMP)hook_aps_kc_copy_identity,    (IMP *)&orig_aps_kc_copy_identity,      false },
	{ "APSKeychainClientIdentityProvider", "hasUnderlyingIdentityChanged",                         false, WS_SCOPE_APSD,  (IMP)hook_aps_kc_has_underlying_changed, (IMP *)&orig_aps_kc_has_underlying_changed, false },
};

/* Return-type & arity inspected hooks: choose '@' (id/NSNumber), integer ('q'/'i'/'l'/'Q'/'I'/'L'/'s'/'S'), or byte/bool ('C'/'B'/'c') IMP at swizzle time. */
struct ws_typed_hook {
	const char *cls_name;
	const char *sel_name;
	unsigned    expected_nargs;
	unsigned    scope;
	IMP         obj_replacement;
	IMP        *obj_original;
	IMP         int_replacement;
	IMP        *int_original;
	IMP         byte_replacement;
	IMP        *byte_original;
	bool        installed;
};

static struct ws_typed_hook g_typed_hooks[] = {
	{ "BatteryHealthUIController", "maximumCapacityPercent",                 2u, WS_SCOPE_PREFS_BATTERY, (IMP)hook_bh_max_cap_obj,          (IMP *)&orig_bh_max_cap_obj,          (IMP)hook_bh_max_cap,        (IMP *)&orig_bh_max_cap,        NULL,                            NULL,                                 false },
	{ "BatteryHealthUIController", "batteryCycleCount",                      2u, WS_SCOPE_PREFS_BATTERY, (IMP)hook_bh_cycle_count_obj,      (IMP *)&orig_bh_cycle_count_obj,      (IMP)hook_bh_cycle_count,    (IMP *)&orig_bh_cycle_count,    NULL,                            NULL,                                 false },
	{ "BatteryHealthUIController", "getChargeCycles",                        2u, WS_SCOPE_PREFS_BATTERY, (IMP)hook_bh_cycles_obj,           (IMP *)&orig_bh_cycles_obj,           (IMP)hook_bh_cycles,         (IMP *)&orig_bh_cycles,         NULL,                            NULL,                                 false },
	{ "BHBatteryHealthDataSource", "maximumCapacityPercent",                 2u, WS_SCOPE_PREFS_BATTERY, (IMP)hook_bhds_max_cap_obj,        (IMP *)&orig_bhds_max_cap_obj,        (IMP)hook_bhds_max_cap,      (IMP *)&orig_bhds_max_cap,      NULL,                            NULL,                                 false },
	{ "BHBatteryHealthDataSource", "cycleCount",                             2u, WS_SCOPE_PREFS_BATTERY, (IMP)hook_bhds_cycles_obj,         (IMP *)&orig_bhds_cycles_obj,         (IMP)hook_bhds_cycles,       (IMP *)&orig_bhds_cycles,       NULL,                            NULL,                                 false },
	{ "PowerUISmartChargeClient",  "isSmartChargingCurrentlyEnabled:",       3u, WS_SCOPE_PREFS_BATTERY, (IMP)hook_pui_smart_enabled_obj,   (IMP *)&orig_pui_smart_enabled_obj,   (IMP)hook_pui_smart_enabled, (IMP *)&orig_pui_smart_enabled, (IMP)hook_pui_smart_enabled_byte,(IMP *)&orig_pui_smart_enabled_byte,  false },
	{ "PowerUISmartChargeClient",  "isMCLCurrentlyEnabled:",                 3u, WS_SCOPE_PREFS_BATTERY, (IMP)hook_pui_mcl_enabled_obj,     (IMP *)&orig_pui_mcl_enabled_obj,     (IMP)hook_pui_mcl_enabled,   (IMP *)&orig_pui_mcl_enabled,   (IMP)hook_pui_mcl_enabled_byte,  (IMP *)&orig_pui_mcl_enabled_byte,    false },
	{ "PowerUISmartChargeClient",  "isDEoCCurrentlyEnabled:",                3u, WS_SCOPE_PREFS_BATTERY, (IMP)hook_pui_deoc_enabled_obj,    (IMP *)&orig_pui_deoc_enabled_obj,    (IMP)hook_pui_deoc_enabled,  (IMP *)&orig_pui_deoc_enabled,  (IMP)hook_pui_deoc_enabled_byte, (IMP *)&orig_pui_deoc_enabled_byte,   false },
	{ "PowerUISmartChargeClient",  "currentChargeLimit:",                    3u, WS_SCOPE_PREFS_BATTERY, (IMP)hook_pui_cur_limit_obj,       (IMP *)&orig_pui_cur_limit_obj,       (IMP)hook_pui_cur_limit,     (IMP *)&orig_pui_cur_limit,     (IMP)hook_pui_cur_limit_byte,    (IMP *)&orig_pui_cur_limit_byte,      false },
	{ "PowerUISmartChargeClient",  "currentRecommendedChargeLimitWithError:",3u, WS_SCOPE_PREFS_BATTERY, (IMP)hook_pui_rec_limit_obj,       (IMP *)&orig_pui_rec_limit_obj,       (IMP)hook_pui_rec_limit,     (IMP *)&orig_pui_rec_limit,     (IMP)hook_pui_rec_limit_byte,    (IMP *)&orig_pui_rec_limit_byte,      false },
	{ "PowerUISmartChargeClient",  "availableChargeLimitsWithError:",        3u, WS_SCOPE_PREFS_BATTERY, (IMP)hook_pui_avail_limits,        (IMP *)&orig_pui_avail_limits,        NULL,                        NULL,                           NULL,                            NULL,                                 false },
	{ "PowerUISmartChargeClient",  "getMCLLimitWithError:",                  3u, WS_SCOPE_PREFS_BATTERY, (IMP)hook_pui_mcl_limit_obj,       (IMP *)&orig_pui_mcl_limit_obj,       (IMP)hook_pui_mcl_limit_int, (IMP *)&orig_pui_mcl_limit_int, (IMP)hook_pui_mcl_limit,         (IMP *)&orig_pui_mcl_limit,           false },
	{ "PowerUISmartChargeClient",  "status",                                 2u, WS_SCOPE_PREFS_BATTERY, (IMP)hook_pui_status,              (IMP *)&orig_pui_status,              NULL,                        NULL,                           NULL,                            NULL,                                 false },
	{ "PowerUISmartChargeClient",  "powerLogStatus",                         2u, WS_SCOPE_PREFS_BATTERY, (IMP)hook_pui_pl_status,           (IMP *)&orig_pui_pl_status,           NULL,                        NULL,                           NULL,                            NULL,                                 false },
};

static unsigned
ws_current_scope_mask(void)
{
	if (g_authcompat_active) {
		/* When libannibale-authcompat.dylib is co-loaded, it owns all AuthKit,
		 * AppleAccount, Keychain, FairPlay, Mescal, and App Store hooks.
		 * Restrict store26 strictly to non-overlapping OnePlus 12 companions:
		 * Settings Battery/Icon UI, CloudKit C2/Persona, and standalone apsd P12. */
		return (g_is_preferences ? WS_SCOPE_PREFS_BATTERY : 0u) |
		       (g_is_cloudd ? WS_SCOPE_CLOUDD : 0u) |
		       (g_is_apsd ? WS_SCOPE_APSD : 0u);
	}
	return (g_is_store_proc ? WS_SCOPE_STORE : 0u) |
	       (g_is_accountsd ? WS_SCOPE_ACCOUNTSD : 0u) |
	       (g_is_akd ? WS_SCOPE_AKD : 0u) |
	       (g_is_preferences ? (WS_SCOPE_PREFS | WS_SCOPE_PREFS_BATTERY) : 0u) |
	       (g_is_appleaccountd ? WS_SCOPE_APPLEACCOUNTD : 0u) |
	       (g_is_auth_ui ? WS_SCOPE_AUTH_UI : 0u) |
	       (g_is_aa_daemon ? WS_SCOPE_AA_DAEMON : 0u) |
	       (g_is_fp_guard_only ? WS_SCOPE_FP_GUARD : 0u) |
	       (g_is_cdpd ? WS_SCOPE_CDPD : 0u) |
	       (g_is_cloudd ? WS_SCOPE_CLOUDD : 0u) |
	       (g_is_apsd ? WS_SCOPE_APSD : 0u) |
	       (g_is_webkit_auth_proc ? WS_SCOPE_WEBKIT_AUTH : 0u);
}

static unsigned
ws_install_hooks(void)
{
	unsigned newly = 0u;
	unsigned mask = ws_current_scope_mask();
	if (mask == 0u) return 0u;

	os_unfair_lock_lock(&g_lock);
	for (size_t i = 0u; i < sizeof(g_hooks) / sizeof(g_hooks[0]); i++) {
		struct ws_hook *h = &g_hooks[i];
		if (h->installed || (h->scope & mask) == 0u) continue;
		Class cls = objc_getClass(h->cls_name);
		if (!cls) continue;
		SEL sel = sel_registerName(h->sel_name);
		Method m = h->is_class ? class_getClassMethod(cls, sel) : class_getInstanceMethod(cls, sel);
		if (!m) {
			bool alt = !h->is_class;
			m = alt ? class_getClassMethod(cls, sel) : class_getInstanceMethod(cls, sel);
			if (m) h->is_class = alt;
		}
		if (!m) continue;
		IMP cur = method_getImplementation(m);
		if (cur == NULL || cur == h->replacement) continue;
		if (h->original != NULL) {
			__atomic_store_n(h->original, cur, __ATOMIC_RELEASE);
		}
		Class super = class_getSuperclass(cls);
		Method sm = (super != Nil)
		    ? (h->is_class ? class_getClassMethod(super, sel) : class_getInstanceMethod(super, sel))
		    : NULL;
		if (m == sm) {
			Class target_cls = h->is_class ? object_getClass((id)cls) : cls;
			const char *types = method_getTypeEncoding(m);
			if (target_cls != Nil && types != NULL &&
			    class_addMethod(target_cls, sel, h->replacement, types)) {
				h->installed = true;
				newly++;
			}
		} else {
			(void)method_setImplementation(m, h->replacement);
			h->installed = true;
			newly++;
		}
	}
	for (size_t i = 0u; i < sizeof(g_typed_hooks) / sizeof(g_typed_hooks[0]); i++) {
		struct ws_typed_hook *th = &g_typed_hooks[i];
		if (th->installed || (th->scope & mask) == 0u) continue;
		Class cls = objc_getClass(th->cls_name);
		if (!cls) continue;
		SEL sel = sel_registerName(th->sel_name);
		Method m = class_getInstanceMethod(cls, sel);
		if (!m) continue;
		if (method_getNumberOfArguments(m) != th->expected_nargs) continue;
		if (th->expected_nargs == 3u) {
			char arg2[32] = "";
			method_getArgumentType(m, 2u, arg2, sizeof(arg2));
			const char *a2p = ws_objc_skip_type_qualifiers(arg2);
			if (a2p == NULL || a2p[0] != '^' || a2p[1] != '@') continue;
		}
		const char *types = method_getTypeEncoding(m);
		if (types == NULL) continue;
		char ret = ws_objc_base_type_char(types);
		IMP rep = NULL;
		IMP *saved_slot = NULL;
		if (ret == '@' && th->obj_replacement != NULL) {
			rep = th->obj_replacement;
			saved_slot = th->obj_original;
		} else if ((ret == 'q' || ret == 'i' || ret == 'l' || ret == 'Q' ||
		            ret == 'I' || ret == 'L' || ret == 's' || ret == 'S') &&
		           th->int_replacement != NULL && ws_bh_cycle_scalar_supported(th->sel_name, ret)) {
			rep = th->int_replacement;
			saved_slot = th->int_original;
		} else if ((ret == 'C' || ret == 'B' || ret == 'c') &&
		           th->byte_replacement != NULL) {
			rep = th->byte_replacement;
			saved_slot = th->byte_original;
		} else {
			continue;
		}
		IMP cur = method_getImplementation(m);
		if (cur == NULL || cur == rep) continue;
		if (saved_slot != NULL) {
			__atomic_store_n(saved_slot, cur, __ATOMIC_RELEASE);
		}
		Class super = class_getSuperclass(cls);
		Method sm = (super != Nil) ? class_getInstanceMethod(super, sel) : NULL;
		if (m == sm) {
			if (class_addMethod(cls, sel, rep, types)) {
				th->installed = true;
				newly++;
			}
		} else {
			(void)method_setImplementation(m, rep);
			th->installed = true;
			newly++;
		}
	}
	if (g_is_akd) {
		Class aiasCls = objc_getClass("AIASSession");
		if (aiasCls != Nil) {
			SEL waitSel = sel_registerName("URLSession:taskIsWaitingForConnectivity:");
			if (class_getInstanceMethod(aiasCls, waitSel) == NULL) {
				(void)class_addMethod(aiasCls, waitSel, (IMP)hook_aias_waiting_for_conn, "v32@0:8@16@24");
			}
		}
	}
	os_unfair_lock_unlock(&g_lock);
	return newly;
}

static void
ws_rehook_and_log(void)
{
	unsigned n = ws_install_hooks();
	if (g_is_preferences) {
		ws_discover_battery_health_classes();
	}
	if (n > 0u) {
		unsigned mask = ws_current_scope_mask();
		unsigned total = 0u, eligible = 0u;
		for (size_t i = 0u; i < sizeof(g_hooks) / sizeof(g_hooks[0]); i++) {
			if ((g_hooks[i].scope & mask) == 0u) continue;
			eligible++;
			if (g_hooks[i].installed) total++;
		}
		for (size_t i = 0u; i < sizeof(g_typed_hooks) / sizeof(g_typed_hooks[0]); i++) {
			if ((g_typed_hooks[i].scope & mask) == 0u) continue;
			eligible++;
			if (g_typed_hooks[i].installed) total++;
		}
		char buf[192];
		snprintf(buf, sizeof(buf), "waffle_store26(%s): armed %u/%u hooks (sf=%s)\n",
		    g_prog, total, eligible,
		    g_storefront != nil ? g_storefront.UTF8String : WS_DEFAULT_STOREFRONT);
		ws_log(buf);
	}
}

/* Synchronous NSBundle post-load rehook (handles dyld4 add_image firing before libobjc registers classes) */
static BOOL (*orig_bundle_load)(id, SEL);
static BOOL
hook_bundle_load(id self, SEL cmd)
{
	__typeof__(orig_bundle_load) orig = WS_LOAD_ORIG(orig_bundle_load);
	if (!orig) return NO;
	uint32_t before = __atomic_load_n(&g_late_image_epoch, __ATOMIC_ACQUIRE);
	BOOL ok = orig(self, cmd);
	uint32_t after = __atomic_load_n(&g_late_image_epoch, __ATOMIC_ACQUIRE);
	if (ok && before != after && t_in_bundle_rehook == 0) {
		t_in_bundle_rehook++;
		ws_rehook_and_log();
		t_in_bundle_rehook--;
	}
	return ok;
}

static BOOL (*orig_bundle_load_err)(id, SEL, NSError *__autoreleasing *);
static BOOL
hook_bundle_load_err(id self, SEL cmd, NSError *__autoreleasing *error)
{
	__typeof__(orig_bundle_load_err) orig = WS_LOAD_ORIG(orig_bundle_load_err);
	if (!orig) return NO;
	uint32_t before = __atomic_load_n(&g_late_image_epoch, __ATOMIC_ACQUIRE);
	BOOL ok = orig(self, cmd, error);
	uint32_t after = __atomic_load_n(&g_late_image_epoch, __ATOMIC_ACQUIRE);
	if (ok && before != after && t_in_bundle_rehook == 0) {
		t_in_bundle_rehook++;
		ws_rehook_and_log();
		t_in_bundle_rehook--;
	}
	return ok;
}

static Class (*orig_bundle_principal_class)(id, SEL);
static Class
hook_bundle_principal_class(id self, SEL cmd)
{
	__typeof__(orig_bundle_principal_class) orig = WS_LOAD_ORIG(orig_bundle_principal_class);
	if (!orig) return Nil;
	uint32_t before = __atomic_load_n(&g_late_image_epoch, __ATOMIC_ACQUIRE);
	Class cls = orig(self, cmd);
	uint32_t after = __atomic_load_n(&g_late_image_epoch, __ATOMIC_ACQUIRE);
	if (cls != Nil && before != after && t_in_bundle_rehook == 0) {
		t_in_bundle_rehook++;
		ws_rehook_and_log();
		t_in_bundle_rehook--;
	}
	return cls;
}

static void
ws_install_bundle_rehook(void)
{
	static bool done = false;
	if (done) return;
	Class cls = objc_getClass("NSBundle");
	if (cls == Nil) return;
	struct { const char *sel; IMP repl; IMP *orig; } entries[3] = {
		{ "load", (IMP)hook_bundle_load, (IMP *)&orig_bundle_load },
		{ "loadAndReturnError:", (IMP)hook_bundle_load_err, (IMP *)&orig_bundle_load_err },
		{ "principalClass", (IMP)hook_bundle_principal_class, (IMP *)&orig_bundle_principal_class },
	};
	for (size_t i = 0u; i < 3u; i++) {
		SEL sel = sel_registerName(entries[i].sel);
		Method m = class_getInstanceMethod(cls, sel);
		if (!m) continue;
		IMP cur = method_getImplementation(m);
		if (cur == NULL || cur == entries[i].repl) continue;
		__atomic_store_n(entries[i].orig, cur, __ATOMIC_RELEASE);
		Class super = class_getSuperclass(cls);
		Method sm = (super != Nil) ? class_getInstanceMethod(super, sel) : NULL;
		if (m == sm) {
			const char *types = method_getTypeEncoding(m);
			if (types != NULL) {
				(void)class_addMethod(cls, sel, entries[i].repl, types);
			}
		} else {
			(void)method_setImplementation(m, entries[i].repl);
		}
	}
	done = true;
}

static void
ws_on_image_added(const struct mach_header *hdr, intptr_t slide __unused)
{
	if (__atomic_load_n(&g_in_add_image_register, __ATOMIC_ACQUIRE) != 0) return;
	if (g_is_preferences && hdr != NULL) {
		Dl_info dli;
		if (dladdr(hdr, &dli) != 0 && dli.dli_fname != NULL) {
			char bname[64] = "";
			if (ws_match_battery_bundle_name(dli.dli_fname, bname, sizeof(bname))) {
				ws_register_battery_image(dli.dli_fname);
				if (__atomic_exchange_n(&g_bui_image_logged, 1, __ATOMIC_ACQ_REL) == 0) {
					char lbuf[160];
					snprintf(lbuf, sizeof(lbuf),
					    "waffle_store26(Preferences): detected battery/settings bundle %s\n",
					    bname[0] != '\0' ? bname : "BatteryUI");
					ws_log(lbuf);
				}
			}
		}
	}
	__atomic_fetch_add(&g_late_image_epoch, 1u, __ATOMIC_ACQ_REL);
	ws_rehook_and_log();
	if (__atomic_exchange_n(&g_late_retry_armed, 1, __ATOMIC_ACQ_REL) == 0) {
		dispatch_queue_t q = dispatch_get_global_queue(QOS_CLASS_UTILITY, 0);
		dispatch_after(dispatch_time(DISPATCH_TIME_NOW, 30LL * NSEC_PER_MSEC), q, ^{
			ws_rehook_and_log();
		});
		dispatch_after(dispatch_time(DISPATCH_TIME_NOW, 150LL * NSEC_PER_MSEC), q, ^{
			__atomic_store_n(&g_late_retry_armed, 0, __ATOMIC_RELEASE);
			ws_rehook_and_log();
		});
	}
}

__attribute__((constructor))
static void
waffle_store26_init(void)
{
	const char *prog = getprogname();
	if (!prog) return;
	g_prog = prog;

	typedef int (*ws_authcompat_active_fn_t)(void);
	ws_authcompat_active_fn_t ac_fn =
	    (ws_authcompat_active_fn_t)dlsym(RTLD_DEFAULT, "waffle_authcompat_active");
	g_authcompat_active = (ac_fn != NULL && ac_fn() != 0);

	if (strcmp(prog, "com.apple.sbd") == 0 ||
	    strcmp(prog, "ProtectedCloudKeySyncing") == 0 ||
	    strcmp(prog, "dataaccessd") == 0 ||
	    strcmp(prog, "calaccessd") == 0 ||
	    strcmp(prog, "cloudphotod") == 0 ||
	    strcmp(prog, "photolibraryd") == 0 ||
	    strcmp(prog, "bookdatastored") == 0 ||
	    strcmp(prog, "findmydeviced") == 0) {
		g_needs_kc_compat = !g_authcompat_active;
		return;
	}

	if (strcmp(prog, "cloudd") == 0) {
		g_is_cloudd = true;
	} else if (strcmp(prog, "apsd") == 0) {
		g_is_apsd = true;
	} else if (strcmp(prog, "akd") == 0) {
		g_is_akd = true;
	} else if (strcmp(prog, "accountsd") == 0) {
		g_is_accountsd = true;
	} else if (strcmp(prog, "Preferences") == 0 ||
	    strcmp(prog, "BatterySettingsExtension") == 0 ||
	    strcmp(prog, "BatteryUIExtension") == 0) {
		g_is_preferences = true;
	} else if (strcmp(prog, "appleaccountd") == 0) {
		g_is_appleaccountd = true;
	} else if (strcmp(prog, "AccountAuthenticationDialog") == 0 ||
	    strcmp(prog, "AuthKitUIService") == 0 ||
	    strcmp(prog, "AuthenticationServicesAgent") == 0) {
		g_is_auth_ui = true;
	} else if (strcmp(prog, "ind") == 0) {
		g_is_aa_daemon = true;
		g_is_ind = true;
	} else if (strcmp(prog, "familycircled") == 0) {
		g_is_aa_daemon = true;
	} else if (strcmp(prog, "cdpd") == 0) {
		g_is_cdpd = true;
	} else if (strcmp(prog, "WebSheet") == 0 ||
	    strcmp(prog, "com.apple.WebKit.Networking") == 0) {
		/* When libannibale-authcompat.dylib is installed on-device, do not
		 * hijack Safari / SafariViewService / WebSheet WebKit traffic through
		 * the legacy waffle_anisetted gsa_proxy (breaks icloud.com/idmsa web
		 * sign-in and Settings HTTP 409 Terms/SafariViewService sheets). */
		if (access("/private/var/waffle_auth/lib/libannibale-authcompat.dylib", R_OK) == 0 ||
		    access("/annibale/lib/libannibale-authcompat.dylib", R_OK) == 0) {
			return;
		}
		g_is_webkit_auth_proc = true;
	} else if (strcmp(prog, "itunescloudd") == 0 ||
	    strcmp(prog, "absd") == 0) {
		g_is_fp_guard_only = true;
	} else if (strcmp(prog, "appstored") == 0 ||
	    strcmp(prog, "AppStore") == 0 ||
	    strcmp(prog, "Games") == 0 ||
	    strcmp(prog, "Music") == 0 ||
	    strcmp(prog, "Podcasts") == 0 ||
	    strcmp(prog, "Books") == 0 ||
	    strcmp(prog, "AppleTV") == 0 ||
	    strcmp(prog, "Stocks") == 0 ||
	    strcmp(prog, "StocksWidget") == 0 ||
	    strcmp(prog, "itunesstored") == 0 ||
	    strcmp(prog, "amsengagementd") == 0 ||
	    strcmp(prog, "amsaccountsd") == 0 ||
	    strcmp(prog, "jetpackassetd") == 0 ||
	    strcmp(prog, "storekitd") == 0) {
		g_is_store_proc = true;
		g_is_appstore = (strcmp(prog, "AppStore") == 0 || strcmp(prog, "Games") == 0);
		g_is_music = (strcmp(prog, "Music") == 0);
		g_is_podcasts = (strcmp(prog, "Podcasts") == 0);
		g_is_books = (strcmp(prog, "Books") == 0);
		g_is_stocks = (strcmp(prog, "Stocks") == 0 || strcmp(prog, "StocksWidget") == 0);
		g_is_media_token_app = g_is_appstore || g_is_music || g_is_podcasts || g_is_books;
		g_is_store_diag_proc = g_is_media_token_app ||
		    g_is_stocks ||
		    strcmp(prog, "AppleTV") == 0 ||
		    strcmp(prog, "appstored") == 0 ||
		    strcmp(prog, "amsaccountsd") == 0 ||
		    strcmp(prog, "amsengagementd") == 0;
	} else {
		return;
	}

	if (g_authcompat_active) {
		g_is_auth_proxy_proc = false;
		g_fp_ipc_guard = false;
		g_needs_kc_compat = false;
		if (!g_is_preferences && !g_is_cloudd && !g_is_apsd) {
			char ybuf[128];
			snprintf(ybuf, sizeof(ybuf),
			    "waffle_store26(%s): yielding to libannibale-authcompat.dylib\n", g_prog);
			ws_log(ybuf);
			return;
		}
		char cbuf[160];
		snprintf(cbuf, sizeof(cbuf),
		    "waffle_store26(%s): companion mode with authcompat (prefs_bat=%d cloudd=%d apsd=%d)\n",
		    g_prog, g_is_preferences ? 1 : 0, g_is_cloudd ? 1 : 0, g_is_apsd ? 1 : 0);
		ws_log(cbuf);
	} else {
		g_is_auth_proxy_proc = g_is_akd || g_is_preferences || g_is_auth_ui ||
		    g_is_appleaccountd || g_is_accountsd || g_is_aa_daemon || g_is_webkit_auth_proc;
		g_fp_ipc_guard = (g_is_store_proc || g_is_accountsd || g_is_fp_guard_only);
		g_needs_kc_compat = !g_is_fp_guard_only && !g_is_webkit_auth_proc;
		g_storefront = g_is_books ? @WS_BOOKS_STOREFRONT : @WS_DEFAULT_STOREFRONT;
		g_fp_devtype = @WS_FALLBACK_FP_DEVTYPE;

		if (g_is_stocks) {
			[NSURLProtocol registerClass:[WSStocksBridgeURLProtocol class]];
		}
		if (g_is_auth_proxy_proc) {
			[NSURLProtocol registerClass:[WSGsaProxyURLProtocol class]];
		}
	}

	ws_install_bundle_rehook();
	ws_rehook_and_log();

	__atomic_store_n(&g_in_add_image_register, 1, __ATOMIC_RELEASE);
	_dyld_register_func_for_add_image(ws_on_image_added);
	__atomic_store_n(&g_in_add_image_register, 0, __ATOMIC_RELEASE);
	ws_rehook_and_log();

	dispatch_after(dispatch_time(DISPATCH_TIME_NOW, 500LL * NSEC_PER_MSEC),
	    dispatch_get_global_queue(QOS_CLASS_UTILITY, 0), ^{
		ws_rehook_and_log();
	});
}
