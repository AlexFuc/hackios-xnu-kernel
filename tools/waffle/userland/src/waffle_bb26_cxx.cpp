/*
 * libannibale-waffle-bb26.dylib C++ wrapper (tools/waffle/userland/src/waffle_bb26_cxx.cpp):
 * Interposes CarrierBundleUtilities::dictAfterMergingPlistsAtPath (arm64e indirect x8-sret
 * non-trivial wrapper calling CFRelease) and guards VerifyCarrierBundleSignature* with a
 * thread-local scope so signature verification always reads unmodified on-disk plists.
 *
 * Compiled with -fno-exceptions -fno-rtti and linked via C driver clang with
 * -framework CoreFoundation -undefined dynamic_lookup (zero libc++ link, zero PrivateFrameworks link,
 * zero PII logging).
 */

#include <CoreFoundation/CoreFoundation.h>
#include <stdint.h>

extern "C" {
CFTypeRef wbb_patch_carrier_entitlements_plist(CFTypeRef plist, const char *src);
void wbb_verify_enter(void);
void wbb_verify_leave(void);
}

struct wbb_verify_scope {
	wbb_verify_scope() noexcept { wbb_verify_enter(); }
	~wbb_verify_scope() noexcept { wbb_verify_leave(); }
	wbb_verify_scope(const wbb_verify_scope &) = delete;
	wbb_verify_scope &operator=(const wbb_verify_scope &) = delete;
};

struct wbb_shared_dict {
	CFDictionaryRef p;

	wbb_shared_dict() noexcept : p(nullptr) {}
	explicit wbb_shared_dict(CFDictionaryRef r) noexcept : p(r) {}
	wbb_shared_dict(wbb_shared_dict &&other) noexcept : p(other.p)
	{
		other.p = nullptr;
	}
	~wbb_shared_dict() noexcept
	{
		if (p != nullptr) {
			CFRelease(p);
			p = nullptr;
		}
	}
	wbb_shared_dict(const wbb_shared_dict &) = delete;
	wbb_shared_dict &operator=(const wbb_shared_dict &) = delete;
};

extern wbb_shared_dict orig_dictAfterMergingPlistsAtPath(const void *path, const void *files)
    __asm__("__Z28dictAfterMergingPlistsAtPathRKNSt3__112basic_stringIcNS_11char_traitsIcEENS_9allocatorIcEEEERKNS_6vectorIS5_NS3_IS5_EEEE");

extern bool orig_VerifyCarrierBundleSignature(const void *path, uint64_t sig_type, uint64_t key_type)
    __asm__("__Z28VerifyCarrierBundleSignatureRKNSt3__112basic_stringIcNS_11char_traitsIcEENS_9allocatorIcEEEE15CBSignatureType16SignatureKeyType");

extern bool orig_VerifyCarrierBundleSignatureForType(const void *path, uint64_t sig_type)
    __asm__("__Z35VerifyCarrierBundleSignatureForTypeRKNSt3__112basic_stringIcNS_11char_traitsIcEENS_9allocatorIcEEEE15CBSignatureType");

__attribute__((used)) static wbb_shared_dict
wbb_dict_after_merging(const void *path, const void *files)
{
	wbb_shared_dict res = orig_dictAfterMergingPlistsAtPath(path, files);
	if (res.p != nullptr) {
		res.p = (CFDictionaryRef)wbb_patch_carrier_entitlements_plist(res.p, "dictAfterMergingPlistsAtPath");
	}
	return res;
}

__attribute__((used)) static bool
wbb_verify_signature(const void *path, uint64_t sig_type, uint64_t key_type)
{
	wbb_verify_scope guard;
	return orig_VerifyCarrierBundleSignature(path, sig_type, key_type);
}

__attribute__((used)) static bool
wbb_verify_signature_for_type(const void *path, uint64_t sig_type)
{
	wbb_verify_scope guard;
	return orig_VerifyCarrierBundleSignatureForType(path, sig_type);
}

__attribute__((used))
static const struct {
	const void *replacement;
	const void *replacee;
} _wbb_interpose_dictAfterMergingPlistsAtPath __attribute__((section("__DATA,__interpose"))) = {
	(const void *)(uintptr_t)&wbb_dict_after_merging,
	(const void *)(uintptr_t)&orig_dictAfterMergingPlistsAtPath,
};

__attribute__((used))
static const struct {
	const void *replacement;
	const void *replacee;
} _wbb_interpose_VerifyCarrierBundleSignature __attribute__((section("__DATA,__interpose"))) = {
	(const void *)(uintptr_t)&wbb_verify_signature,
	(const void *)(uintptr_t)&orig_VerifyCarrierBundleSignature,
};

__attribute__((used))
static const struct {
	const void *replacement;
	const void *replacee;
} _wbb_interpose_VerifyCarrierBundleSignatureForType __attribute__((section("__DATA,__interpose"))) = {
	(const void *)(uintptr_t)&wbb_verify_signature_for_type,
	(const void *)(uintptr_t)&orig_VerifyCarrierBundleSignatureForType,
};
