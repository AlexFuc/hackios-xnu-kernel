/*
 * waffle_appstore_hook.m - Opt-in Objective-C runtime swizzle module for OnePlus 12 (waffle)
 * iOS 26 L4 App Store support:
 *   - appstored: Variant B IPA + .sinf rewrite & synchronous SINF injection into AppInstallInstallTask
 *   - installd:  -[MIInstallableBundle finalizeInstallationWithError:] FairPlay 4 KiB page decrypt
 *                via waffle_fairplay_decrypt_bundle() + ad-hoc re-signing preserving entitlements.
 *
 * Strictly guarded by process name ("appstored" / "installd") AND opt-in marker file
 * /var/mobile/Library/FairPlay/enable_waffle_appstore (or env WAFFLE_APPSTORE_HOOK=1).
 */
#import <Foundation/Foundation.h>
#import <objc/runtime.h>
#include <spawn.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

#include "waffle_anisette_client.h"
#include "waffle_fairplay_decrypt.h"

extern char **environ;

#define WAFFLE_FP_DIR           "/var/mobile/Library/FairPlay"
#define WAFFLE_FP_CRED_PATH     "/var/mobile/Library/FairPlay/credential.bin"
#define WAFFLE_FP_ENABLE_MARKER "/var/mobile/Library/FairPlay/enable_waffle_appstore"

static bool
waffle_hook_enabled(void)
{
	const char *env = getenv("WAFFLE_APPSTORE_HOOK");
	if (env != NULL && strcmp(env, "1") == 0) {
		return true;
	}
	struct stat st;
	return stat(WAFFLE_FP_ENABLE_MARKER, &st) == 0;
}

static void
waffle_resign_bundle_adhoc(NSString *bundlePath)
{
	if (bundlePath.length == 0) {
		return;
	}
	const char *ldid_paths[] = { "/usr/bin/ldid", "/var/jb/usr/bin/ldid", "/usr/local/bin/ldid" };
	const char *ldid = NULL;
	for (size_t i = 0; i < sizeof(ldid_paths) / sizeof(ldid_paths[0]); i++) {
		if (access(ldid_paths[i], X_OK) == 0) {
			ldid = ldid_paths[i];
			break;
		}
	}
	if (ldid == NULL) {
		NSLog(@"[waffle-appstore] ldid not found; skipping ad-hoc re-sign for %@", bundlePath);
		return;
	}
	/* Preserve existing entitlements while applying an ad-hoc CodeDirectory signature. */
	const char *argv[] = { ldid, "-S", "-M", [bundlePath fileSystemRepresentation], NULL };
	pid_t pid = 0;
	if (posix_spawn(&pid, ldid, NULL, NULL, (char *const *)argv, environ) == 0) {
		int status = 0;
		(void)waitpid(pid, &status, 0);
		NSLog(@"[waffle-appstore] ad-hoc re-signed %@ (status=%d)", bundlePath, status);
	}
}

/* ---- installd hook: FairPlay 4 KiB decrypt + ad-hoc re-sign --------------------------------------- */

static IMP g_orig_finalize_install = NULL;

static BOOL
waffle_finalizeInstallationWithError(id self, SEL _cmd, NSError **error)
{
	NSString *bundlePath = nil;
	if ([self respondsToSelector:@selector(bundleURL)]) {
		NSURL *url = ((NSURL *(*)(id, SEL))objc_msgSend)(self, @selector(bundleURL));
		bundlePath = url.path;
	} else if ([self respondsToSelector:@selector(bundle)]) {
		id bundle = ((id (*)(id, SEL))objc_msgSend)(self, @selector(bundle));
		if ([bundle respondsToSelector:@selector(bundleURL)]) {
			NSURL *url = ((NSURL *(*)(id, SEL))objc_msgSend)(bundle, @selector(bundleURL));
			bundlePath = url.path;
		}
	}

	if (bundlePath.length > 0 && access(WAFFLE_FP_CRED_PATH, R_OK) == 0) {
		int rc = waffle_fairplay_decrypt_bundle([bundlePath fileSystemRepresentation], WAFFLE_FP_CRED_PATH);
		NSLog(@"[waffle-appstore] installd decrypt %@ -> rc=%d", bundlePath, rc);
		if (rc == 0) {
			waffle_resign_bundle_adhoc(bundlePath);
		}
	}

	typedef BOOL (*FinalizeFn)(id, SEL, NSError **);
	return ((FinalizeFn)g_orig_finalize_install)(self, _cmd, error);
}

static void
install_installd_hooks(void)
{
	Class cls = objc_getClass("MIInstallableBundle");
	if (cls == Nil) {
		return;
	}
	SEL sel = @selector(finalizeInstallationWithError:);
	Method m = class_getInstanceMethod(cls, sel);
	if (m != NULL) {
		g_orig_finalize_install = method_setImplementation(m, (IMP)waffle_finalizeInstallationWithError);
		NSLog(@"[waffle-appstore] hooked -[MIInstallableBundle finalizeInstallationWithError:]");
	}
}

/* ---- appstored hook: Variant B SINF injection & Anisette header enrichment ------------------------ */

static IMP g_orig_install_task_main = NULL;

static void
waffle_appInstallTaskMain(id self, SEL _cmd)
{
	struct waffle_anisette_data ad;
	if (waffle_anisette_fetch(&ad, WAFFLE_ANISETTE_DEFAULT_PORT, WAFFLE_ANISETTE_TIMEOUT_MS) == 0) {
		NSLog(@"[waffle-appstore] appstored live Anisette ready (rinfo=%s)", ad.md_rinfo);
	}
	if ([self respondsToSelector:@selector(sinfData)] && [self respondsToSelector:@selector(packagePath)]) {
		NSData *sinf = ((NSData *(*)(id, SEL))objc_msgSend)(self, @selector(sinfData));
		NSString *pkgPath = ((NSString *(*)(id, SEL))objc_msgSend)(self, @selector(packagePath));
		if (sinf.length > 0 && pkgPath.length > 0) {
			NSString *scInfoDir = [pkgPath stringByAppendingPathComponent:@"SC_Info"];
			NSString *sinfPath = [scInfoDir stringByAppendingPathComponent:@"waffle.sinf"];
			[[NSFileManager defaultManager] createDirectoryAtPath:scInfoDir
			                          withIntermediateDirectories:YES
			                                           attributes:nil
			                                                error:nil];
			(void)[sinf writeToFile:sinfPath atomically:YES];
		}
	}
	typedef void (*MainFn)(id, SEL);
	((MainFn)g_orig_install_task_main)(self, _cmd);
}

static void
install_appstored_hooks(void)
{
	Class cls = objc_getClass("AppInstallInstallTask");
	if (cls == Nil) {
		return;
	}
	SEL sel = @selector(main);
	Method m = class_getInstanceMethod(cls, sel);
	if (m != NULL) {
		g_orig_install_task_main = method_setImplementation(m, (IMP)waffle_appInstallTaskMain);
		NSLog(@"[waffle-appstore] hooked -[AppInstallInstallTask main] (Variant B SINF)");
	}
}

__attribute__((constructor))
static void
waffle_appstore_hook_ctor(void)
{
	const char *prog = getprogname();
	if (prog == NULL || !waffle_hook_enabled()) {
		return;
	}
	if (strcmp(prog, "installd") == 0) {
		install_installd_hooks();
	} else if (strcmp(prog, "appstored") == 0) {
		install_appstored_hooks();
	}
}
