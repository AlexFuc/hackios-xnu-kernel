/*
 * OnePlus 12 (waffle / SM8650 / iOS 26 23G90) compatibility shim for the
 * AuthCompat dylib adapted from tiann/iauth src/auth_compat.mm
 * (GPL-3.0-or-later, commit 52fdb793).
 *
 * iAuth resolves helper files under a jbroot prefix (/var/jb or a RootHide
 * .jbroot-<16hex> container).  The OnePlus 12 userland has no jailbreak root:
 * all auth-stack state lives under /private/var/waffle_anisetted, so every
 * absolute path the tweak asks for is rewritten to a fixed, writable location:
 *
 *   /var/db/idroid-auth/<x>  -> /private/var/waffle_anisetted/<x>
 *   /tmp[/<x>]               -> /private/var/tmp[/<x>]
 *   anything else            -> /private/var/waffle_anisetted/<x>
 *
 * Returned strings are intentionally never freed: hooked processes may still
 * log while they exit, matching iAuth's idroid_jbpath() contract.
 */
#ifndef WAFFLE_AUTHCOMPAT_COMPAT_H
#define WAFFLE_AUTHCOMPAT_COMPAT_H

#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifndef WAFFLE_AUTHCOMPAT_VERSION
#define WAFFLE_AUTHCOMPAT_VERSION "1.0.0"
#endif

#define WAFFLE_AUTHCOMPAT_STATE_ROOT   "/private/var/waffle_anisetted"
#define WAFFLE_AUTHCOMPAT_TMP_ROOT     "/private/var/tmp"
#define WAFFLE_AUTHCOMPAT_LOG_PATH     "/private/var/tmp/auth-compat.log"
#define WAFFLE_AUTHCOMPAT_LOG_ROTATED  "/private/var/tmp/auth-compat.log.1"
#define WAFFLE_AUTHCOMPAT_IDENTITY     "/private/var/waffle_anisetted/identity.json"
#define WAFFLE_AUTHCOMPAT_NATIVE_MODE  "/private/var/waffle_anisetted/auth_native_mode.txt"
#define WAFFLE_AUTHCOMPAT_STOREFRONT   "/private/var/waffle_anisetted/storefront.txt"

/* Loopback auth daemons (same ports as the iAuth originals). */
#define WAFFLE_AUTHCOMPAT_ANISETTE_PORT 6969u
#define WAFFLE_AUTHCOMPAT_NAC_PORT      19836u
#define WAFFLE_AUTHCOMPAT_FAIRPLAY_PORT 6968u

static inline const char *
waffle_jbpath(const char *relative)
{
	const char *src = relative ? relative : "";
	char *out;
	size_t cap;
	ssize_t n;

	if (strncmp(src, "/var/db/idroid-auth", 19) == 0) {
		n = snprintf(NULL, 0, "%s%s",
		    WAFFLE_AUTHCOMPAT_STATE_ROOT, src + 19);
		if (n < 0) return src;
		cap = (size_t)n + 1;
		out = (char *)malloc(cap);
		if (!out) return src;
		snprintf(out, cap, "%s%s", WAFFLE_AUTHCOMPAT_STATE_ROOT, src + 19);
		return out;
	}
	if (strcmp(src, "/tmp") == 0) {
		return WAFFLE_AUTHCOMPAT_TMP_ROOT;
	}
	if (strncmp(src, "/tmp/", 5) == 0) {
		n = snprintf(NULL, 0, "%s%s",
		    WAFFLE_AUTHCOMPAT_TMP_ROOT, src + 4);
		if (n < 0) return src;
		cap = (size_t)n + 1;
		out = (char *)malloc(cap);
		if (!out) return src;
		snprintf(out, cap, "%s%s", WAFFLE_AUTHCOMPAT_TMP_ROOT, src + 4);
		return out;
	}
	n = snprintf(NULL, 0, "%s%s", WAFFLE_AUTHCOMPAT_STATE_ROOT, src);
	if (n < 0) return src;
	cap = (size_t)n + 1;
	out = (char *)malloc(cap);
	if (!out) return src;
	snprintf(out, cap, "%s%s", WAFFLE_AUTHCOMPAT_STATE_ROOT, src);
	return out;
}

#endif /* WAFFLE_AUTHCOMPAT_COMPAT_H */
