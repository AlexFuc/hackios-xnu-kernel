// SPDX-License-Identifier: GPL-3.0-or-later
//
// waffle_face_sb.m - OnePlus 12 (waffle) SpringBoard side of the software
// Face ID unlock path. Injected into SpringBoard only (/annibale/lib/
// libannibale-face-sb.dylib via /etc/inject.conf).
//
// The root daemon /annibale/bin/waffle_faced has already:
//   1. recognised the enrolled face with the front camera + Vision,
//   2. armed the kernel biometric window via ioctl(/dev/annibale-face, MATCH),
//   3. posted the Darwin notification "com.annibale.face.unlock".
//
// On that notification this bridge runs on SpringBoard's main queue and asks
// SBLockScreenManager to perform the unlock:
//   A. Try SpringBoard's own passcode-unlock entry points with an empty
//      passcode (AKS accepts an empty secret while the bio window is armed):
//        attemptUnlockWithPasscode:                  (1 arg)
//        attemptUnlockWithPasscode:completion:       (2 args)
//        attemptUnlockWithPasscode:finishUIUnlock:completion: (3 args)
//      Each selector is argument-count checked with NSMethodSignature before
//      it is sent so a signature change on a future build cannot mis-call it.
//   B. If none exists (or SpringBoard is still locked after 350 ms), unlock
//      the keybag directly by calling AppleKeyStore user client selector 0x09
//      (kAKSUnlockDevice) with an empty secret, then dismiss the lock screen
//      with unlockUIFromSource:withOptions: (source 25 = CoverSheet), the same
//      call K90's sb26 uses for its boot unlock.
//
// Log: /private/var/tmp/waffle_faced_sb.log (append; no user data).

#import <Foundation/Foundation.h>
#import <IOKit/IOKitLib.h>
#import <objc/message.h>
#import <objc/runtime.h>

#include <fcntl.h>
#include <notify.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#define WFSB_LOG_PATH          "/private/var/tmp/waffle_faced_sb.log"
#define WFSB_NOTIFY_UNLOCK     "com.annibale.face.unlock"
#define WFSB_UNLOCK_SOURCE_COVER_SHEET 25

#define WFSB_AKS_SELECTOR_UNLOCK_DEVICE 0x09u

static void
wfsb_log(const char *fmt, ...) __attribute__((format(printf, 1, 2)));

static void
wfsb_log(const char *fmt, ...)
{
	char body[512];
	va_list ap;
	va_start(ap, fmt);
	vsnprintf(body, sizeof(body), fmt, ap);
	va_end(ap);
	struct timespec ts;
	clock_gettime(CLOCK_REALTIME, &ts);
	struct tm tm;
	localtime_r(&ts.tv_sec, &tm);
	char line[640];
	int n = snprintf(line, sizeof(line), "%04d-%02d-%02d %02d:%02d:%02d.%03ld waffle_face_sb[%d]: %s\n",
	    tm.tm_year + 1900, tm.tm_mon + 1, tm.tm_mday, tm.tm_hour, tm.tm_min, tm.tm_sec,
	    ts.tv_nsec / 1000000L, (int)getpid(), body);
	if (n <= 0) {
		return;
	}
	int fd = open(WFSB_LOG_PATH, O_WRONLY | O_CREAT | O_APPEND | O_CLOEXEC, 0644);
	if (fd >= 0) {
		(void)write(fd, line, (size_t)(n < (int)sizeof(line) ? n : (int)sizeof(line) - 1));
		close(fd);
	}
}

static id
wfsb_lock_screen_manager(void)
{
	Class cls = objc_getClass("SBLockScreenManager");
	if (cls == Nil) {
		return nil;
	}
	SEL sels[2] = {
		sel_registerName("sharedInstanceIfExists"),
		sel_registerName("sharedInstance"),
	};
	for (int i = 0; i < 2; i++) {
		if (class_getClassMethod(cls, sels[i]) != NULL) {
			id mgr = ((id (*)(Class, SEL))objc_msgSend)(cls, sels[i]);
			if (mgr != nil) {
				return mgr;
			}
		}
	}
	return nil;
}

static bool
wfsb_is_locked(id mgr)
{
	SEL sel = sel_registerName("isUILocked");
	if (mgr == nil || ![mgr respondsToSelector:sel]) {
		return false;
	}
	return ((BOOL (*)(id, SEL))objc_msgSend)(mgr, sel) ? true : false;
}

/* -1: selector missing; otherwise the ObjC method's argument count
 * (including self and _cmd). */
static long
wfsb_arg_count(id obj, SEL sel)
{
	if (obj == nil || ![obj respondsToSelector:sel]) {
		return -1;
	}
	NSMethodSignature *sig = [obj methodSignatureForSelector:sel];
	if (sig == nil) {
		return -1;
	}
	return (long)sig.numberOfArguments;
}

/* Path A: send one of SpringBoard's passcode-unlock entry points with an empty
 * passcode. Returns true if a call was sent. */
static bool
wfsb_try_passcode_entry(id mgr)
{
	static const char *const names[] = {
		"attemptUnlockWithPasscode:",
		"attemptUnlockWithPasscode:completion:",
		"attemptUnlockWithPasscode:finishUIUnlock:completion:",
		"attemptUnlockWithPasscode:finishUIUnlock:",
	};
	for (size_t i = 0; i < sizeof(names) / sizeof(names[0]); i++) {
		SEL sel = sel_registerName(names[i]);
		long argc = wfsb_arg_count(mgr, sel);
		if (argc < 0) {
			continue;
		}
		NSString *empty = @"";
		if (argc == 3) {
			wfsb_log("passcode entry %s (1 arg)", names[i]);
			((void (*)(id, SEL, id))objc_msgSend)(mgr, sel, empty);
			return true;
		}
		if (argc == 4) {
			wfsb_log("passcode entry %s (2 args)", names[i]);
			((void (*)(id, SEL, id, id))objc_msgSend)(mgr, sel, empty, nil);
			return true;
		}
		if (argc == 5) {
			wfsb_log("passcode entry %s (3 args)", names[i]);
			((void (*)(id, SEL, id, BOOL, id))objc_msgSend)(mgr, sel, empty, YES, nil);
			return true;
		}
		wfsb_log("passcode entry %s has unexpected argc=%ld, skipped", names[i], argc);
	}
	return false;
}

/* Path B-1: AppleKeyStore user client, kAKSUnlockDevice with an empty secret.
 * The kernel only accepts this while the bio unlock window armed by
 * /dev/annibale-face is live; otherwise it consumes a failed attempt. */
static int
wfsb_aks_unlock_empty(void)
{
	io_service_t svc = IOServiceGetMatchingService(kIOMainPortDefault,
	    IOServiceMatching("AppleKeyStore"));
	if (svc == IO_OBJECT_NULL) {
		wfsb_log("AppleKeyStore service not found");
		return -1;
	}
	io_connect_t conn = IO_OBJECT_NULL;
	kern_return_t kr = IOServiceOpen(svc, mach_task_self(), 0, &conn);
	IOObjectRelease(svc);
	if (kr != KERN_SUCCESS || conn == IO_OBJECT_NULL) {
		wfsb_log("AppleKeyStore open failed kr=0x%x", kr);
		return -1;
	}
	uint64_t in[4] = { 0u, 0u, 0u, 0u }; /* handle, secretPtr, secretLen, isACM */
	uint64_t out[4] = { 0u, 0u, 0u, 0u };
	uint32_t outCount = 4u;
	kr = IOConnectCallScalarMethod(conn, WFSB_AKS_SELECTOR_UNLOCK_DEVICE,
	    in, 4u, out, &outCount);
	IOServiceClose(conn);
	wfsb_log("aks unlock(empty) kr=0x%x outCount=%u out0=0x%llx", kr, outCount,
	    (unsigned long long)out[0]);
	return kr == KERN_SUCCESS ? 0 : -1;
}

/* Path B-2: dismiss the lock screen UI, same entry K90's sb26 uses. */
static bool
wfsb_dismiss_lock_ui(id mgr)
{
	SEL sel = sel_registerName("unlockUIFromSource:withOptions:");
	long argc = wfsb_arg_count(mgr, sel);
	if (argc != 4) {
		wfsb_log("unlockUIFromSource:withOptions: unavailable (argc=%ld)", argc);
		return false;
	}
	BOOL answer = ((BOOL (*)(id, SEL, long, id))objc_msgSend)(mgr, sel,
	    (long)WFSB_UNLOCK_SOURCE_COVER_SHEET, nil);
	wfsb_log("unlockUIFromSource answer=%d", answer ? 1 : 0);
	return answer ? true : false;
}

static void wfsb_do_unlock(int stage);

static void
wfsb_do_unlock(int stage)
{
	@autoreleasepool {
		id mgr = wfsb_lock_screen_manager();
		if (mgr == nil) {
			wfsb_log("SBLockScreenManager unavailable");
			return;
		}
		if (!wfsb_is_locked(mgr)) {
			wfsb_log("already unlocked (stage %d)", stage);
			return;
		}
		if (stage == 0) {
			if (wfsb_try_passcode_entry(mgr)) {
				dispatch_after(dispatch_time(DISPATCH_TIME_NOW, (int64_t)350 * NSEC_PER_MSEC),
				    dispatch_get_main_queue(), ^{
					id again = wfsb_lock_screen_manager();
					if (again != nil && wfsb_is_locked(again)) {
						wfsb_log("passcode entry did not clear the lock screen; fallback");
						wfsb_do_unlock(1);
					} else {
						wfsb_log("lock screen cleared via passcode entry");
					}
				});
				return;
			}
			wfsb_do_unlock(1);
			return;
		}
		/* Stage 1: direct AKS empty-secret unlock + UI dismissal. */
		int kr = wfsb_aks_unlock_empty();
		bool ui = wfsb_dismiss_lock_ui(mgr);
		wfsb_log("fallback result aks=%d ui=%d locked_after=%d", kr, ui ? 1 : 0,
		    wfsb_is_locked(mgr) ? 1 : 0);
	}
}

static void
wfsb_on_unlock_notification(void)
{
	wfsb_log("unlock notification received");
	wfsb_do_unlock(0);
}

__attribute__((constructor))
static void
wfsb_init(void)
{
	const char *prog = getprogname();
	if (prog == NULL || strcmp(prog, "SpringBoard") != 0) {
		return; /* only SpringBoard; ignore accidental loads elsewhere */
	}
	int token = 0;
	uint32_t st = notify_register_dispatch(WFSB_NOTIFY_UNLOCK, &token,
	    dispatch_get_main_queue(), ^(int status) {
		(void)status;
		wfsb_on_unlock_notification();
	});
	wfsb_log("bridge loaded: notify_register=%u token=%d", st, token);
}
