/*
 * libannibale-waffle-bb26.dylib (tools/waffle/userland/src/waffle_bb26.c):
 * OnePlus 12 (waffle / SM8650 / iOS 26 23G90) CommCenter CarrierEntitlements VoLTE unlock.
 *
 * Strictly process-gated to "CommCenter" in constructor.
 * Zero PrivateFrameworks links, zero libc++ links, zero PII in logs.
 *
 * Patches CarrierEntitlements dictionaries returned via:
 *   - CFPropertyListCreateWithData
 *   - CFPropertyListCreateWithStream
 *   - CarrierBundleUtilities dictAfterMergingPlistsAtPath (in waffle_bb26_cxx.cpp, x8 sret)
 *
 * Thread-local wbb_verify_depth (guarded by VerifyCarrierBundleSignature* in waffle_bb26_cxx.cpp)
 * suspends patching during carrier-bundle signature verification so on-disk signature checks
 * always inspect unmodified plists.
 *
 * Ownership contract: wbb_patch_carrier_entitlements_plist takes ownership of one (+1) CFTypeRef
 * and returns one (+1) CFTypeRef (either the original unchanged or a mutable copy after releasing
 * the original).
 */

#include <CoreFoundation/CoreFoundation.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/sysctl.h>

#define WBB_ENTITLEMENT_CLEAR_MASK 0x30LL /* bit 4: VoLTE (0x10), bit 5: VoWiFi (0x20) */

#define WBB_DYLD_INTERPOSE(_replacement, _replacee) \
	__attribute__((used)) static const struct { \
		const void *replacement; \
		const void *replacee; \
	} _wbb_interpose_##_replacee __attribute__((section("__DATA,__interpose"))) = { \
		(const void *)(uintptr_t)&_replacement, \
		(const void *)(uintptr_t)&_replacee \
	};

static int wbb_active;
static uint32_t wbb_patch_count;
static uint32_t wbb_already_count;
static _Thread_local uint32_t wbb_verify_depth;

void wbb_verify_enter(void);
void wbb_verify_leave(void);
CFTypeRef wbb_patch_carrier_entitlements_plist(CFTypeRef plist, const char *src);

__attribute__((format(printf, 1, 2)))
static void
wbb_say(const char *format, ...)
{
	char line[256];
	va_list args;
	int n;

	va_start(args, format);
	n = vsnprintf(line, sizeof(line), format, args);
	va_end(args);
	if (n <= 0) {
		return;
	}
	size_t len = (size_t)(n < (int)sizeof(line) ? n : (int)sizeof(line) - 1);
	(void)sysctlbyname("kern.annibale.say", NULL, NULL, line, len);
}

void
wbb_verify_enter(void)
{
	if (wbb_verify_depth < UINT32_MAX) {
		wbb_verify_depth++;
	}
}

void
wbb_verify_leave(void)
{
	if (wbb_verify_depth > 0u) {
		wbb_verify_depth--;
	}
}

CFTypeRef
wbb_patch_carrier_entitlements_plist(CFTypeRef plist, const char *src)
{
	if (plist == NULL || __atomic_load_n(&wbb_active, __ATOMIC_ACQUIRE) == 0) {
		return plist;
	}
	if (wbb_verify_depth > 0u) {
		return plist;
	}
	if (CFGetTypeID(plist) != CFDictionaryGetTypeID()) {
		return plist;
	}

	CFDictionaryRef root = (CFDictionaryRef)plist;
	CFTypeRef orig_ent = CFDictionaryGetValue(root, CFSTR("CarrierEntitlements"));
	if (orig_ent == NULL || CFGetTypeID(orig_ent) != CFDictionaryGetTypeID()) {
		return plist;
	}

	CFDictionaryRef ent = (CFDictionaryRef)orig_ent;
	bool need_unknown_enable =
	    CFDictionaryGetValue(ent, CFSTR("EnableVolteWhileEntitlementStatusIsUnknown")) != kCFBooleanTrue;

	bool need_clear_bits = false;
	int64_t orig_bits = 0;
	int64_t new_bits = 0;
	CFTypeRef supp = CFDictionaryGetValue(ent, CFSTR("SupportedEntitlements"));
	if (supp != NULL && CFGetTypeID(supp) == CFNumberGetTypeID()) {
		int64_t val = 0;
		if (CFNumberGetValue((CFNumberRef)supp, kCFNumberSInt64Type, &val)) {
			orig_bits = val;
			if ((val & WBB_ENTITLEMENT_CLEAR_MASK) != 0LL) {
				need_clear_bits = true;
				new_bits = val & ~WBB_ENTITLEMENT_CLEAR_MASK;
			} else {
				new_bits = val;
			}
		}
	}

	if (!need_unknown_enable && !need_clear_bits) {
		uint32_t seen = __atomic_add_fetch(&wbb_already_count, 1u, __ATOMIC_RELAXED);
		if (seen <= 4u) {
			wbb_say("waffle_bb26: CarrierEntitlements already unlocked (src=%s bits=0x%llx)\n",
			    src != NULL ? src : "?",
			    (unsigned long long)(uint64_t)orig_bits);
		}
		return plist;
	}

	CFMutableDictionaryRef root_mut = CFDictionaryCreateMutableCopy(NULL, 0, root);
	CFMutableDictionaryRef ent_mut =
	    root_mut != NULL ? CFDictionaryCreateMutableCopy(NULL, 0, ent) : NULL;
	if (root_mut == NULL || ent_mut == NULL) {
		if (root_mut != NULL) {
			CFRelease(root_mut);
		}
		return plist;
	}

	CFDictionarySetValue(ent_mut, CFSTR("EnableVolteWhileEntitlementStatusIsUnknown"), kCFBooleanTrue);
	if (need_clear_bits) {
		CFNumberRef new_num = CFNumberCreate(NULL, kCFNumberSInt64Type, &new_bits);
		if (new_num == NULL) {
			CFRelease(ent_mut);
			CFRelease(root_mut);
			return plist;
		}
		CFDictionarySetValue(ent_mut, CFSTR("SupportedEntitlements"), new_num);
		CFRelease(new_num);
	}

	CFDictionarySetValue(root_mut, CFSTR("CarrierEntitlements"), ent_mut);
	CFRelease(ent_mut);
	CFRelease(plist);

	uint32_t cnt = __atomic_add_fetch(&wbb_patch_count, 1u, __ATOMIC_RELAXED);
	if (cnt <= 8u) {
		wbb_say("waffle_bb26: patched CarrierEntitlements (src=%s bits=0x%llx->0x%llx count=%u)\n",
		    src != NULL ? src : "?",
		    (unsigned long long)(uint64_t)orig_bits,
		    (unsigned long long)(uint64_t)new_bits,
		    (unsigned)cnt);
	}
	return root_mut;
}

__attribute__((used)) static CFPropertyListRef
wbb_CFPropertyListCreateWithData(CFAllocatorRef allocator, CFDataRef data,
    CFOptionFlags options, CFPropertyListFormat *format, CFErrorRef *error)
{
	CFPropertyListRef plist = CFPropertyListCreateWithData(allocator, data, options, format, error);
	return wbb_patch_carrier_entitlements_plist(plist, "CFPropertyListCreateWithData");
}
WBB_DYLD_INTERPOSE(wbb_CFPropertyListCreateWithData, CFPropertyListCreateWithData)

__attribute__((used)) static CFPropertyListRef
wbb_CFPropertyListCreateWithStream(CFAllocatorRef allocator, CFReadStreamRef stream,
    CFIndex streamLength, CFOptionFlags options, CFPropertyListFormat *format, CFErrorRef *error)
{
	CFPropertyListRef plist = CFPropertyListCreateWithStream(allocator, stream, streamLength, options, format, error);
	return wbb_patch_carrier_entitlements_plist(plist, "CFPropertyListCreateWithStream");
}
WBB_DYLD_INTERPOSE(wbb_CFPropertyListCreateWithStream, CFPropertyListCreateWithStream)

__attribute__((constructor))
static void
waffle_bb26_init(void)
{
	const char *prog = getprogname();
	if (prog != NULL && strcmp(prog, "CommCenter") == 0) {
		__atomic_store_n(&wbb_active, 1, __ATOMIC_RELEASE);
		wbb_say("waffle_bb26: armed CommCenter CarrierEntitlements VoLTE unlock\n");
	}
}
