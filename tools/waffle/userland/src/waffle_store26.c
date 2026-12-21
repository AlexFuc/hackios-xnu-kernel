/*
 * libannibale-store26.dylib (tools/waffle/userland/src/waffle_store26.c):
 * AppleMediaServices storefront, promise-ABI, direct-HTTPS, and non-SEP Keychain
 * compatibility bridge for OnePlus 12 (waffle / SM8650) on iOS 26 (23G90).
 *
 * Strictly process-gated via getprogname() to:
 *   Store processes: appstored, AppStore, Music, itunesstored, amsengagementd, amsaccountsd
 *   Account/Auth daemons: accountsd, akd
 *
 * Key 23G90 fixes:
 *   1. -[ACAccountStore _updateStorefrontInLocalAccount:]: returns [AMSBinaryPromise promiseWithSuccess]
 *      instead of raw ACAccount* (prevents -[ACAccount promiseAdapter] NSInvalidArgumentException
 *      crashing AppStore/Music/amsaccountsd/amsengagementd/itunesstored).
 *   2. -[ACAccountStore _ams_localiTunesAccountForAccountMediaType:updateStorefront:]: returns
 *      [AMSPromise promiseWithResult:localAccount] (plus continueWithBlock:/thenWithBlock: safety
 *      shim on ACAccount).
 *   3. -[NSMutableURLRequest ams_addCookiesForAccount:clientInfo:bag:cleanupGlobalCookies:]:
 *      void return; skips only nil / local anonymous accounts to prevent accountsd deadlock while
 *      forwarding signed-in Apple IDs untouched.
 *   4. Disables AMS remote security signing and APSR reverse push (avoids 35 s APSR hang ->
 *      "Cannot Connect to App Store") and sets preventsAppSSO=YES + disables HTTP/3 on
 *      amp-api / mzstatic.com hosts.
 *   5. In accountsd: returns nil from -[AMSUserAgent _sharedComponentFairPlayDeviceType] to
 *      suppress -42184 FairPlay errors without mutating Accounts/113 User-Agent.
 *   6. In akd: downgrades non-SEP kSecAttrAccessControl / kSecAttrAccessibleWhenPasscodeSetThisDeviceOnly
 *      to kSecAttrAccessibleAfterFirstUnlockThisDeviceOnly on SecItemAdd/SecItemUpdate.
 */
#include <CoreFoundation/CoreFoundation.h>
#include <Security/Security.h>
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
#include <sys/sysctl.h>
#include <unistd.h>

#define WS_DEFAULT_STOREFRONT     "143465-19,29"
#define WS_FALLBACK_FP_DEVTYPE    "iPhone"

static CFStringRef g_storefront;
static CFStringRef g_fp_devtype;
static os_unfair_lock g_lock = OS_UNFAIR_LOCK_INIT;
static const char *g_prog = "store";
static bool g_is_store_proc;
static bool g_is_accountsd;
static bool g_is_akd;

static void
ws_log(const char *msg)
{
	os_log(OS_LOG_DEFAULT, "%{public}s", msg);
	size_t len = strlen(msg);
	if (len > 0) {
		(void)sysctlbyname("kern.annibale.say", NULL, NULL, (void *)msg, len);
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
static id (*orig_mreq_init_url)(id, SEL, id, unsigned long, double);
static void (*orig_mreq_set_url)(id, SEL, id);

/* ---- ACAccount promise safety shim ---- */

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
	if (__atomic_load_n(&done, __ATOMIC_ACQUIRE)) {
		return;
	}
	Class acctCls = objc_getClass("ACAccount");
	if (acctCls == Nil) {
		return;
	}
	if (__atomic_exchange_n(&done, 1, __ATOMIC_ACQ_REL) != 0) {
		return;
	}
	if (class_getInstanceMethod(acctCls, sel_registerName("continueWithBlock:")) == NULL) {
		class_addMethod(acctCls, sel_registerName("continueWithBlock:"), (IMP)ws_account_continue_block, "@@:@?");
	}
	if (class_getInstanceMethod(acctCls, sel_registerName("thenWithBlock:")) == NULL) {
		class_addMethod(acctCls, sel_registerName("thenWithBlock:"), (IMP)ws_account_continue_block, "@@:@?");
	}
}

/* ---- Hook implementations ---- */

static id
hook_ams_storefront(id self, SEL cmd)
{
	id was = orig_ams_storefront ? orig_ams_storefront(self, cmd) : nil;
	return ws_nonempty_str(was) ? was : (id)g_storefront;
}

static id
hook_ams_storefront_media(id self, SEL cmd, id media_type)
{
	id was = orig_ams_storefront_media ? orig_ams_storefront_media(self, cmd, media_type) : nil;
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
hook_acct_for_media(id self, SEL cmd, id media_type, BOOL update_sf)
{
	ws_teach_account_promise();
	SEL local_sel = sel_registerName("ams_localiTunesAccount");
	id local = (self && class_respondsToSelector(object_getClass(self), local_sel))
	    ? ((id (*)(id, SEL))objc_msgSend)(self, local_sel) : nil;
	Class promiseCls = objc_getClass("AMSPromise");
	if (local != nil && promiseCls != Nil) {
		return ((id (*)(id, SEL, id))objc_msgSend)(
		    (id)promiseCls, sel_registerName("promiseWithResult:"), local);
	}
	return orig_acct_for_media ? orig_acct_for_media(self, cmd, media_type, update_sf) : nil;
}

static id
hook_update_sf(id self, SEL cmd, id account)
{
	Class bpCls = objc_getClass("AMSBinaryPromise");
	if (bpCls != Nil) {
		return ((id (*)(id, SEL))objc_msgSend)((id)bpCls, sel_registerName("promiseWithSuccess"));
	}
	return orig_update_sf ? orig_update_sf(self, cmd, account) : nil;
}

static void
hook_add_cookies4(id self, SEL cmd, id account, id client, id bag, BOOL cleanup)
{
	if (account == nil) {
		return;
	}
	SEL local_sel = sel_registerName("ams_isLocalAccount");
	if (class_respondsToSelector(object_getClass(account), local_sel) &&
	    ((BOOL (*)(id, SEL))objc_msgSend)(account, local_sel)) {
		return;
	}
	if (orig_add_cookies4 != NULL) {
		orig_add_cookies4(self, cmd, account, client, bag, cleanup);
	}
}

static id
hook_fp_devtype(id self, SEL cmd)
{
	(void)self;
	(void)cmd;
	return g_is_accountsd ? nil : (id)g_fp_devtype;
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
	return 0;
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
	return orig_should_enable_rp ? orig_should_enable_rp(self, cmd, task) : nil;
}

static void
ws_apply_request_flags(id req, id url)
{
	if (req == nil) return;
	SEL sso_sel = sel_registerName("set_preventsAppSSO:");
	if (class_respondsToSelector(object_getClass(req), sso_sel)) {
		((void (*)(id, SEL, BOOL))objc_msgSend)(req, sso_sel, YES);
	}
	if (url == nil) return;
	SEL host_sel = sel_registerName("host");
	if (!class_respondsToSelector(object_getClass(url), host_sel)) return;
	id host = ((id (*)(id, SEL))objc_msgSend)(url, host_sel);
	if (host == nil || CFGetTypeID((CFTypeRef)host) != CFStringGetTypeID()) return;
	CFStringRef hstr = (CFStringRef)host;
	if (CFStringFind(hstr, CFSTR("amp-api"), 0).location != kCFNotFound ||
	    CFStringFind(hstr, CFSTR("mzstatic.com"), 0).location != kCFNotFound) {
		SEL h3_sel = sel_registerName("setAssumesHTTP3Capable:");
		if (class_respondsToSelector(object_getClass(req), h3_sel)) {
			((void (*)(id, SEL, BOOL))objc_msgSend)(req, h3_sel, NO);
		}
	}
}

static id
hook_mreq_init_url(id self, SEL cmd, id url, unsigned long policy, double timeout)
{
	id r = orig_mreq_init_url ? orig_mreq_init_url(self, cmd, url, policy, timeout) : nil;
	if (r != nil) {
		ws_apply_request_flags(r, url);
	}
	return r;
}

static void
hook_mreq_set_url(id self, SEL cmd, id url)
{
	if (orig_mreq_set_url) {
		orig_mreq_set_url(self, cmd, url);
	}
	ws_apply_request_flags(self, url);
}

/* ---- Non-SEP Keychain akpu/SecAccessControl -> cku compatibility for akd ---- */

#define WS_DYLD_INTERPOSE(_replacement, _replacee) \
	__attribute__((used)) static struct { const void *replacement; const void *replacee; } \
	_ws_interpose_##_replacee __attribute__((section("__DATA,__interpose"))) = { \
		(const void *)(unsigned long)&_replacement, \
		(const void *)(unsigned long)&_replacee \
	};

static _Thread_local int t_in_sec_item;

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
	if (!g_is_akd || t_in_sec_item > 0) {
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
	if (!g_is_akd || t_in_sec_item > 0) {
		return SecItemUpdate(query, attrs);
	}
	t_in_sec_item++;
	CFDictionaryRef adj = ws_adjust_kc_dict(attrs);
	OSStatus st = adj != NULL ? SecItemUpdate(query, adj) : SecItemUpdate(query, attrs);
	if (adj != NULL) CFRelease(adj);
	t_in_sec_item--;
	return st;
}

WS_DYLD_INTERPOSE(ws_hook_SecItemAdd, SecItemAdd)
WS_DYLD_INTERPOSE(ws_hook_SecItemUpdate, SecItemUpdate)

/* ---- Safe installation with superclass-inheritance guard ---- */

#define WS_SCOPE_STORE     1u
#define WS_SCOPE_ACCOUNTSD 2u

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
	{ "ACAccount",                  "ams_storefront",                                              false, WS_SCOPE_STORE, (IMP)hook_ams_storefront,        (IMP *)&orig_ams_storefront,        false },
	{ "ACAccount",                  "ams_storefrontForMediaType:",                                 false, WS_SCOPE_STORE, (IMP)hook_ams_storefront_media,  (IMP *)&orig_ams_storefront_media,  false },
	{ "ACAccount",                  "ams_copyStorefrontFromAccount:",                              false, WS_SCOPE_STORE, (IMP)hook_copy_storefront,       (IMP *)&orig_copy_storefront,       false },
	{ "AMSBagNetworkDataSource",    "cachedStorefront",                                            false, WS_SCOPE_STORE, (IMP)hook_cached_storefront,     (IMP *)&orig_cached_storefront,     false },
	{ "AMSBagFixedAccountProvider", "bagStorefrontForAccountMediaType:",                           false, WS_SCOPE_STORE, (IMP)hook_bag_sf_fixed,          (IMP *)&orig_bag_sf_fixed,          false },
	{ "AMSBagActiveAccountProvider","bagStorefrontForAccountMediaType:",                           false, WS_SCOPE_STORE, (IMP)hook_bag_sf_active,         (IMP *)&orig_bag_sf_active,         false },
	{ "ACAccountStore",             "_ams_localiTunesAccountForAccountMediaType:updateStorefront:",false, WS_SCOPE_STORE, (IMP)hook_acct_for_media,        (IMP *)&orig_acct_for_media,        false },
	{ "ACAccountStore",             "_updateStorefrontInLocalAccount:",                            false, WS_SCOPE_STORE, (IMP)hook_update_sf,             (IMP *)&orig_update_sf,             false },
	{ "NSMutableURLRequest",        "ams_addCookiesForAccount:clientInfo:bag:cleanupGlobalCookies:", false, WS_SCOPE_STORE, (IMP)hook_add_cookies4,        (IMP *)&orig_add_cookies4,          false },
	{ "AMSUserAgent",               "_sharedComponentFairPlayDeviceType",                          false, WS_SCOPE_STORE | WS_SCOPE_ACCOUNTSD, (IMP)hook_fp_devtype, (IMP *)&orig_fp_devtype, false },
	{ "AMSDefaults",                "enableRemoteSecuritySigning",                                 true,  WS_SCOPE_STORE | WS_SCOPE_ACCOUNTSD, (IMP)hook_no_remote_signing, (IMP *)&orig_no_remote_signing_cls, false },
	{ "AMSURLRequestEncoder",       "enableRemoteSecuritySigning",                                 false, WS_SCOPE_STORE | WS_SCOPE_ACCOUNTSD, (IMP)hook_no_remote_signing, (IMP *)&orig_no_remote_signing_inst, false },
	{ "AMSDefaults",                "reversePushEnabled",                                          true,  WS_SCOPE_STORE, (IMP)hook_reverse_push_enabled,  (IMP *)&orig_reverse_push_enabled,  false },
	{ "AMSURLProtocolHandler",      "shouldEnableReversePushForTask:",                             false, WS_SCOPE_STORE, (IMP)hook_should_enable_rp,      (IMP *)&orig_should_enable_rp,      false },
	{ "NSURLRequest",               "initWithURL:cachePolicy:timeoutInterval:",                    false, WS_SCOPE_STORE, (IMP)hook_mreq_init_url,         (IMP *)&orig_mreq_init_url,         false },
	{ "NSMutableURLRequest",        "setURL:",                                                     false, WS_SCOPE_STORE, (IMP)hook_mreq_set_url,          (IMP *)&orig_mreq_set_url,          false },
};

static unsigned
ws_install_hooks(void)
{
	unsigned newly = 0;
	unsigned mask = (g_is_store_proc ? WS_SCOPE_STORE : 0u) | (g_is_accountsd ? WS_SCOPE_ACCOUNTSD : 0u);
	if (mask == 0u) return 0;

	os_unfair_lock_lock(&g_lock);
	for (size_t i = 0; i < sizeof(g_hooks) / sizeof(g_hooks[0]); i++) {
		struct ws_hook *h = &g_hooks[i];
		if (h->installed || (h->scope & mask) == 0u) continue;
		Class cls = objc_getClass(h->cls_name);
		if (!cls) continue;
		SEL sel = sel_registerName(h->sel_name);
		Method m = h->is_class ? class_getClassMethod(cls, sel) : class_getInstanceMethod(cls, sel);
		if (!m) {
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
			if (m == sm) continue;
		}
		IMP prev = method_setImplementation(m, h->replacement);
		if (prev != NULL && prev != h->replacement) {
			if (h->original) *h->original = prev;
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
		unsigned mask = (g_is_store_proc ? WS_SCOPE_STORE : 0u) | (g_is_accountsd ? WS_SCOPE_ACCOUNTSD : 0u);
		unsigned total = 0, eligible = 0;
		const char *first_missing = NULL;
		for (size_t i = 0; i < sizeof(g_hooks) / sizeof(g_hooks[0]); i++) {
			if ((g_hooks[i].scope & mask) == 0u) continue;
			eligible++;
			if (g_hooks[i].installed) {
				total++;
			} else if (first_missing == NULL) {
				first_missing = g_hooks[i].sel_name;
			}
		}
		char buf[224];
		if (first_missing != NULL) {
			snprintf(buf, sizeof(buf), "waffle_store26(%s): armed %u/%u AMS hooks (sf=%s, miss=%s)\n",
			    g_prog, total, eligible, WS_DEFAULT_STOREFRONT, first_missing);
		} else {
			snprintf(buf, sizeof(buf), "waffle_store26(%s): armed %u/%u AMS hooks (sf=%s)\n",
			    g_prog, total, eligible, WS_DEFAULT_STOREFRONT);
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
	g_prog = prog;
	if (strcmp(prog, "akd") == 0) {
		g_is_akd = true;
		ws_log("waffle_store26(akd): armed non-SEP Keychain akpu->cku interpose\n");
		return;
	}
	if (strcmp(prog, "accountsd") == 0) {
		g_is_accountsd = true;
	} else if (strcmp(prog, "appstored") == 0 ||
	    strcmp(prog, "AppStore") == 0 ||
	    strcmp(prog, "Music") == 0 ||
	    strcmp(prog, "itunesstored") == 0 ||
	    strcmp(prog, "amsengagementd") == 0 ||
	    strcmp(prog, "amsaccountsd") == 0) {
		g_is_store_proc = true;
	} else {
		return;
	}
	g_storefront = CFSTR(WS_DEFAULT_STOREFRONT);
	g_fp_devtype = CFSTR(WS_FALLBACK_FP_DEVTYPE);

	_dyld_register_func_for_add_image(ws_on_image_added);
	ws_on_image_added(NULL, 0);
	dispatch_after(dispatch_time(DISPATCH_TIME_NOW, 500LL * NSEC_PER_MSEC),
	    dispatch_get_global_queue(QOS_CLASS_UTILITY, 0), ^{
		ws_on_image_added(NULL, 0);
	});
}
