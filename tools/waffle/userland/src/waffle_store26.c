/*
 * libannibale-store26.dylib (tools/waffle/userland/src/waffle_store26.c):
 * Lightweight AppleMediaServices storefront & deadlock breaker for OnePlus 12
 * (waffle / SM8650) on iOS 26 (23G90).
 *
 * Strictly process-gated via getprogname() to:
 *   appstored, AppStore, Music, itunesstored
 *
 * Breaks the exact 4 AMS waits on un-activated / non-FairPlay devices:
 *   1. Missing storefront getters (ACAccount / AMSBag*): fallback to China Mainland
 *      storefront "143465-19,29" only when the real getter returns nil or empty.
 *   2. -[ACAccountStore _ams_localiTunesAccountAfterUpdatingStorefront:] circular
 *      bag <-> account update deadlock: return ams_localiTunesAccount directly.
 *   3. -[ACAccountStore _updateStorefrontInLocalAccount:] wait on amsaccountsd:
 *      return ams_localiTunesAccount directly.
 *   4. -[NSMutableURLRequest ams_addCookiesForAccount:clientInfo:bag:cleanupGlobalCookies:]
 *      wait on amsaccountsd: return nil (no cookies) immediately.
 *   5. -[AMSUserAgent _sharedComponentFairPlayDeviceType] infinite Mach wait on
 *      fairplayd.H2: return static non-empty fallback string immediately.
 */
#include <CoreFoundation/CoreFoundation.h>
#include <dispatch/dispatch.h>
#include <fcntl.h>
#include <mach-o/dyld.h>
#include <objc/message.h>
#include <objc/runtime.h>
#include <os/lock.h>
#include <os/log.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#define WS_DEFAULT_STOREFRONT     "143465-19,29"
#define WS_FALLBACK_FP_DEVTYPE    "iPhone"

static CFStringRef g_storefront;
static CFStringRef g_fp_devtype;
static os_unfair_lock g_lock = OS_UNFAIR_LOCK_INIT;
static const char *g_prog = "store";

static void
ws_log(const char *msg)
{
	os_log(OS_LOG_DEFAULT, "%{public}s", msg);
	int fd = open("/dev/console", O_WRONLY | O_NOCTTY);
	if (fd >= 0) {
		(void)write(fd, msg, strlen(msg));
		close(fd);
	}
}

static bool
ws_nonempty_str(id obj)
{
	if (obj == nil) return false;
	return CFStringGetLength((CFStringRef)obj) > 0;
}

/* ---- Original IMP pointers (strictly one slot per hooked method) ---- */

static id (*orig_ams_storefront)(id, SEL);
static id (*orig_copy_storefront)(id, SEL, id);
static id (*orig_cached_storefront)(id, SEL);
static id (*orig_bag_sf_fixed)(id, SEL, id);
static id (*orig_bag_sf_active)(id, SEL, id);
static id (*orig_after_updating)(id, SEL, id);
static id (*orig_update_sf)(id, SEL, id);
static id (*orig_add_cookies4)(id, SEL, id, id, id, id);
static id (*orig_fp_devtype)(id, SEL);

/* ---- Hook implementations ---- */

static id
hook_ams_storefront(id self, SEL cmd)
{
	id was = orig_ams_storefront ? orig_ams_storefront(self, cmd) : nil;
	return ws_nonempty_str(was) ? was : (id)g_storefront;
}

static id
hook_copy_storefront(id self, SEL cmd, id account)
{
	id was = orig_copy_storefront ? orig_copy_storefront(self, cmd, account) : nil;
	return ws_nonempty_str(was) ? was : (id)g_storefront;
}

static id
hook_cached_storefront(id self, SEL cmd)
{
	id was = orig_cached_storefront ? orig_cached_storefront(self, cmd) : nil;
	return ws_nonempty_str(was) ? was : (id)g_storefront;
}

static id
hook_bag_sf_fixed(id self, SEL cmd, id media_type)
{
	id was = orig_bag_sf_fixed ? orig_bag_sf_fixed(self, cmd, media_type) : nil;
	return ws_nonempty_str(was) ? was : (id)g_storefront;
}

static id
hook_bag_sf_active(id self, SEL cmd, id media_type)
{
	id was = orig_bag_sf_active ? orig_bag_sf_active(self, cmd, media_type) : nil;
	return ws_nonempty_str(was) ? was : (id)g_storefront;
}

static id
hook_after_updating(id self, SEL cmd, id storefront)
{
	(void)cmd;
	(void)storefront;
	SEL s = sel_registerName("ams_localiTunesAccount");
	if (self && class_respondsToSelector(object_getClass(self), s)) {
		return ((id (*)(id, SEL))objc_msgSend)(self, s);
	}
	return nil;
}

static id
hook_update_sf(id self, SEL cmd, id account)
{
	(void)cmd;
	(void)account;
	SEL s = sel_registerName("ams_localiTunesAccount");
	if (self && class_respondsToSelector(object_getClass(self), s)) {
		return ((id (*)(id, SEL))objc_msgSend)(self, s);
	}
	return nil;
}

static id
hook_add_cookies4(id self, SEL cmd, id account, id client, id bag, id cleanup)
{
	(void)self;
	(void)cmd;
	(void)account;
	(void)client;
	(void)bag;
	(void)cleanup;
	return nil;
}

static id
hook_fp_devtype(id self, SEL cmd)
{
	(void)self;
	(void)cmd;
	return (id)g_fp_devtype;
}

/* ---- Safe installation with superclass-inheritance guard ---- */

struct ws_hook {
	const char *cls_name;
	const char *sel_name;
	bool        is_class;
	IMP         replacement;
	IMP        *original;
	bool        installed;
};

static struct ws_hook g_hooks[] = {
	{ "ACAccount",                  "ams_storefront",                                              false, (IMP)hook_ams_storefront,    (IMP *)&orig_ams_storefront,    false },
	{ "ACAccount",                  "ams_copyStorefrontFromAccount:",                              false, (IMP)hook_copy_storefront,   (IMP *)&orig_copy_storefront,   false },
	{ "AMSBagNetworkDataSource",    "cachedStorefront",                                            false, (IMP)hook_cached_storefront, (IMP *)&orig_cached_storefront, false },
	{ "AMSBagFixedAccountProvider", "bagStorefrontForAccountMediaType:",                           false, (IMP)hook_bag_sf_fixed,      (IMP *)&orig_bag_sf_fixed,      false },
	{ "AMSBagActiveAccountProvider","bagStorefrontForAccountMediaType:",                           false, (IMP)hook_bag_sf_active,     (IMP *)&orig_bag_sf_active,     false },
	{ "ACAccountStore",             "_ams_localiTunesAccountAfterUpdatingStorefront:",             false, (IMP)hook_after_updating,    (IMP *)&orig_after_updating,    false },
	{ "ACAccountStore",             "_updateStorefrontInLocalAccount:",                            false, (IMP)hook_update_sf,         (IMP *)&orig_update_sf,         false },
	{ "NSMutableURLRequest",        "ams_addCookiesForAccount:clientInfo:bag:cleanupGlobalCookies:", false, (IMP)hook_add_cookies4,    (IMP *)&orig_add_cookies4,      false },
	{ "AMSUserAgent",               "_sharedComponentFairPlayDeviceType",                          false, (IMP)hook_fp_devtype,        (IMP *)&orig_fp_devtype,        false },
};

static unsigned
ws_install_hooks(void)
{
	unsigned newly = 0;

	os_unfair_lock_lock(&g_lock);
	for (size_t i = 0; i < sizeof(g_hooks) / sizeof(g_hooks[0]); i++) {
		struct ws_hook *h = &g_hooks[i];
		if (h->installed) continue;
		Class cls = objc_getClass(h->cls_name);
		if (!cls) continue;
		SEL sel = sel_registerName(h->sel_name);
		Method m = h->is_class ? class_getClassMethod(cls, sel) : class_getInstanceMethod(cls, sel);
		if (!m) {
			/* Fallback: probe opposite (+ vs -) in case an iOS 26 class moved a method. */
			bool alt = !h->is_class;
			m = alt ? class_getClassMethod(cls, sel) : class_getInstanceMethod(cls, sel);
			if (m) {
				h->is_class = alt;
			}
		}
		if (!m) continue;
		Class super = class_getSuperclass(cls);
		if (super != NULL) {
			Method sm = h->is_class ? class_getClassMethod(super, sel) : class_getInstanceMethod(super, sel);
			if (m == sm) continue; /* never replace a method inherited from a superclass */
		}
		IMP prev = method_setImplementation(m, h->replacement);
		if (prev != NULL && prev != h->replacement) {
			*h->original = prev;
			h->installed = true;
			newly++;
		}
	}
	os_unfair_lock_unlock(&g_lock);
	return newly;
}

static void
ws_on_image_added(const struct mach_header *hdr __unused, intptr_t slide __unused)
{
	unsigned n = ws_install_hooks();
	if (n > 0) {
		unsigned total = 0;
		const char *first_missing = NULL;
		for (size_t i = 0; i < sizeof(g_hooks) / sizeof(g_hooks[0]); i++) {
			if (g_hooks[i].installed) {
				total++;
			} else if (first_missing == NULL) {
				first_missing = g_hooks[i].sel_name;
			}
		}
		char buf[224];
		if (first_missing != NULL) {
			snprintf(buf, sizeof(buf), "waffle_store26(%s): armed %u/%zu AMS hooks (sf=%s, miss=%s)\n",
			    g_prog, total, sizeof(g_hooks) / sizeof(g_hooks[0]), WS_DEFAULT_STOREFRONT, first_missing);
		} else {
			snprintf(buf, sizeof(buf), "waffle_store26(%s): armed %u/%zu AMS hooks (sf=%s)\n",
			    g_prog, total, sizeof(g_hooks) / sizeof(g_hooks[0]), WS_DEFAULT_STOREFRONT);
		}
		ws_log(buf);
	}
}

__attribute__((constructor))
static void
waffle_store26_init(void)
{
	const char *prog = getprogname();
	if (!prog) return;
	if (strcmp(prog, "appstored") != 0 &&
	    strcmp(prog, "AppStore") != 0 &&
	    strcmp(prog, "Music") != 0 &&
	    strcmp(prog, "itunesstored") != 0 &&
	    strcmp(prog, "amsengagementd") != 0 &&
	    strcmp(prog, "amsaccountsd") != 0) {
		return;
	}
	g_prog = prog;
	g_storefront = CFSTR(WS_DEFAULT_STOREFRONT);
	g_fp_devtype = CFSTR(WS_FALLBACK_FP_DEVTYPE);

	_dyld_register_func_for_add_image(ws_on_image_added);
	ws_on_image_added(NULL, 0);
	dispatch_after(dispatch_time(DISPATCH_TIME_NOW, 500LL * NSEC_PER_MSEC),
	    dispatch_get_global_queue(QOS_CLASS_UTILITY, 0), ^{
		ws_on_image_added(NULL, 0);
	});
}
