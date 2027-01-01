// SPDX-License-Identifier: GPL-3.0-or-later
//
// waffle_faced - OnePlus 12 (waffle / SM8650 / iOS 26 23G90) software Face ID
// recognition daemon and enrollment tool.
//
// Pipeline:
//   front IMX615 (AVCaptureSession) -> VNDetectFaceRectanglesRequest
//   -> face ROI -> VNGenerateImageFeaturePrintRequest -> VNFeaturePrintObservation
//   -> compare against enrolled templates (computeDistance:toFeaturePrint:) 
//   -> consecutive-hit policy (waffle_faced_compat.h state machine)
//   -> ioctl(/dev/annibale-face, ANNIBALE_FACE_IOC_MATCH, for_unlock=1)
//   -> notify_post("com.annibale.face.unlock") consumed by the injected
//      SpringBoard bridge (waffle_face_sb.m) which performs the actual
//      AKS-unlock-with-empty-secret + lock screen dismissal.
//
// Security properties:
//   - /dev/annibale-face only accepts MATCH from a root process whose executable
//     vnode is /annibale/bin/waffle_faced; this daemon only ever asks for the
//     for_unlock grant, never for an ACM credential context.
//   - Templates live in /private/var/waffle_anisetted/face/uid-<uid>.bin with
//     directory 0700 root:wheel and file 0600 root:wheel, verified by lstat +
//     O_NOFOLLOW/fstat on every access; writes are O_EXCL temp + fsync + rename.
//   - No image or feature vector is ever written to a log; only distances and
//     bounding-box fractions are logged.
//   - The camera is only opened in short recognition windows (< 4 s) while the
//     lock screen is up and the panel is on (or on explicit enroll/match-once).
//
// Commands:
//   daemon (default)  run the lock-screen watcher
//   enroll            capture N live samples from the front camera and save them
//   match-once        one recognition attempt against enrolled templates
//   status / drop     query / revoke the kernel biometric grant
//   list / forget     inspect / delete templates
//   version

#import <AVFoundation/AVFoundation.h>
#import <CoreMedia/CoreMedia.h>
#import <CoreVideo/CoreVideo.h>
#import <Foundation/Foundation.h>
#import <ImageIO/ImageIO.h>
#import <Vision/Vision.h>

#include <errno.h>
#include <fcntl.h>
#include <mach/mach_time.h>
#include <math.h>
#include <notify.h>
#include <pthread.h>
#include <signal.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/file.h>
#include <sys/ioctl.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <string>
#include <time.h>
#include <unistd.h>
#include <vector>

#include "waffle_faced_compat.h"
#include "waffle_face_core.h"

#ifndef WAFFLE_FACED_VERSION
#define WAFFLE_FACED_VERSION "1.0.0"
#endif

static_assert(sizeof(struct wfface_template_header) == WFFACE_TEMPLATE_HEADER_SIZE,
    "waffle template header must stay 32 bytes");
static_assert(sizeof(struct wfface_status) == 32u, "wfface_status ABI size");
static_assert(sizeof(struct wfface_match_req) == 92u, "wfface_match_req ABI size");

static void
wf_on_signal(int sig)
{
	(void)sig;
	g_stop_requested = 1;
}

#pragma mark - enrollment

/* Pairwise consistency gate + save. */
static int
wf_finish_enrollment(uint32_t uid, NSArray<VNFeaturePrintObservation *> *prints, float threshold)
{
	if (prints.count < 2u || prints.count > WFFACE_TEMPLATE_MAX) {
		wf_log("enroll: need 2..%u consistent samples (got %u)", WFFACE_TEMPLATE_MAX,
		    (unsigned)prints.count);
		return 1;
	}
	float worst = 0.0f;
	for (NSUInteger i = 0; i < prints.count; i++) {
		for (NSUInteger j = i + 1; j < prints.count; j++) {
			float d = 0.0f;
			NSError *e = nil;
			if ([prints[i] computeDistance:&d toFeaturePrintObservation:prints[j] error:&e] &&
			    d > worst) {
				worst = d;
			}
		}
	}
	wf_log("enroll: intra-template worst distance %.3f (threshold %.3f)", worst, threshold);
	if (worst > threshold) {
		wf_log("enroll: samples inconsistent with threshold; retry in steadier lighting");
		return 1;
	}
	NSError *err = nil;
	if (!wf_save_templates(uid, prints, threshold, &err)) {
		wf_log("enroll: save failed: %s", err ? err.localizedDescription.UTF8String : "unknown");
		return 1;
	}
	wf_log("enroll: saved %u templates for uid %u under %s (threshold %.3f)",
	    (unsigned)prints.count, uid, WFFACE_FACE_DIR, threshold);
	return 0;
}

/* Enrolls from still images (offline enrollment and the automated selftest). */
static int
wf_enroll_from_images(uint32_t uid, NSArray<NSString *> *images, float threshold)
{
	NSMutableArray<VNFeaturePrintObservation *> *prints = [NSMutableArray array];
	for (NSString *path in images) {
		@autoreleasepool {
			wf_face_info info;
			VNFeaturePrintObservation *fp = wf_face_print_from_image(path, &info);
			if (fp == nil || !info.ok) {
				wf_log("enroll: %s: no face detected", path.UTF8String);
				return 1;
			}
			if (!info.usable) {
				wf_log("enroll: %s: unusable face (area=%.3f multiple=%d)", path.UTF8String,
				    info.area_frac, info.multiple_faces ? 1 : 0);
				return 1;
			}
			[prints addObject:fp];
			wf_log("enroll: %s -> sample %u area=%.3f width=%.2f", path.UTF8String,
			    (unsigned)prints.count, info.area_frac, (double)info.bbox.size.width);
		}
	}
	return wf_finish_enrollment(uid, prints, threshold);
}

static int
wf_cmd_enroll(uint32_t uid, uint32_t want, float threshold, int timeout_s,
    NSArray<NSString *> *inputImages)
{
	if (!wfface_uid_valid(uid) || uid == WFFACE_ANY_UID) {
		wf_log("invalid uid %u", uid);
		return 1;
	}
	if (!wfface_threshold_valid(threshold)) {
		wf_log("threshold %.3f out of range (%.2f..%.2f)", threshold,
		    (double)WFFACE_MIN_THRESHOLD, (double)WFFACE_MAX_THRESHOLD);
		return 1;
	}
	if (inputImages.count > 0) {
		if (inputImages.count > WFFACE_TEMPLATE_MAX) {
			wf_log("enroll: at most %u input images", WFFACE_TEMPLATE_MAX);
			return 1;
		}
		return wf_enroll_from_images(uid, inputImages, threshold);
	}
	if (want < 2u || want > WFFACE_TEMPLATE_MAX) {
		wf_log("sample count must be 2..%u", WFFACE_TEMPLATE_MAX);
		return 1;
	}
	WFFaceCamera *cam = [[WFFaceCamera alloc] init];
	NSError *err = nil;
	if (![cam start:&err]) {
		wf_log("enroll: camera start failed: %s", err ? err.localizedDescription.UTF8String : "unknown");
		return 1;
	}
	NSMutableArray<VNFeaturePrintObservation *> *prints = [NSMutableArray array];
	int64_t deadline = wf_now_ms() + (int64_t)timeout_s * 1000;
	int64_t nextLog = 0;
	while (prints.count < want && wf_now_ms() < deadline && !g_stop_requested) {
		@autoreleasepool {
		CVPixelBufferRef pb = NULL;
		if (![cam grabPixelBuffer:&pb timeoutMs:500]) {
			continue;
		}
		wf_face_info info;
		VNFeaturePrintObservation *fp = wf_face_print_from_pixel_buffer(pb, &info);
		CVPixelBufferRelease(pb);
		int64_t now = wf_now_ms();
		if (fp == nil) {
			if (now >= nextLog) {
				wf_log("enroll: no face in frame (%u/%u samples)", (unsigned)prints.count, want);
				nextLog = now + 1500;
			}
			continue;
		}
		if (!info.usable) {
			if (now >= nextLog) {
				wf_log("enroll: unusable face (area=%.3f multiple=%d) (%u/%u)", info.area_frac,
				    info.multiple_faces ? 1 : 0, (unsigned)prints.count, want);
				nextLog = now + 1500;
			}
			continue;
		}
		float nearest = INFINITY;
		if (prints.count > 0 && wf_best_distance(fp, prints, &nearest) && nearest < 0.04f) {
			/* Same frame buffered twice: wait for a distinct pose. */
			if (now >= nextLog) {
				wf_log("enroll: duplicate sample (d=%.3f), hold still then move slightly", nearest);
				nextLog = now + 800;
			}
			continue;
		}
		[prints addObject:fp];
		wf_log("enroll: sample %u/%u area=%.3f width=%.2f (nearest=%.3f)", (unsigned)prints.count,
		    want, info.area_frac, (double)info.bbox.size.width,
		    prints.count > 1 ? nearest : 0.0f);
		}
	}
	[cam stop];
	if (prints.count < want) {
		wf_log("enroll: timed out with %u/%u samples", (unsigned)prints.count, want);
		return 1;
	}
	return wf_finish_enrollment(uid, prints, threshold);
}

#pragma mark - recognition helpers

#pragma mark - match-once

/* Submits the unlock grant to /dev/annibale-face and reports the outcome:
 * 0 armed, 2 ioctl rejected, 3 accepted but not armed (boot/policy gate). */
static int
wf_submit_match(uint32_t uid, bool notify_unlock, float best, float area)
{
	struct wfface_match_req mreq;
	int rc = wf_face_match(uid, true, &mreq);
	if (rc != 0) {
		wf_log("MATCH ioctl rejected: %s (result=%d)", strerror(errno), mreq.result);
		return 2;
	}
	if (mreq.bio_unlock_armed == 0) {
		wf_log("MATCH accepted but bio unlock not armed (first passcode unlock not done or biometry disallowed)");
		return 3;
	}
	wf_log("face matched (best=%.3f area=%.3f) -> armed bio unlock (uid=%u ttl=%us)", best, area, uid,
	    WFFACE_BIO_UNLOCK_TTL_S);
	if (notify_unlock) {
		wf_post_unlock_notify();
		wf_log("posted %s", WFFACE_NOTIFY_UNLOCK);
		wf_sleep_ms(400);
		struct wfface_status st;
		if (wf_face_status(&st) == 0) {
			wf_log("kernel gate ok=%u armed=%u reject=%u last_errno=%d", st.match_ok_count,
			    st.bio_unlock_armed_count, st.match_reject_count, st.last_errno);
		}
	}
	return 0;
}

/* Single-shot recognition against one still image.
 * 0 armed, 2 ioctl rejected, 3 accepted not armed, 4 rejected/no face,
 * 5 no valid templates or distance error. */
static int
wf_match_once_image(uint32_t uid, NSString *path, bool notify_unlock, float threshold)
{
	float thr = 0.0f;
	NSArray<VNFeaturePrintObservation *> *templates = wf_templates_for(uid, threshold, &thr);
	if (templates == nil) {
		wf_log("match-once: no valid templates for uid %u", uid);
		return 5;
	}
	wfface_policy policy;
	wfface_policy_default(&policy);
	policy.threshold = thr;
	policy.required_hits = 1u;
	wfface_sm sm;
	wfface_sm_init(&sm);
	wf_face_info info;
	VNFeaturePrintObservation *fp = wf_face_print_from_image(path, &info);
	if (fp == nil || !info.ok) {
		wf_log("match-once: %s: no face detected", path.UTF8String);
		return 4;
	}
	float best = INFINITY;
	if (!wf_best_distance(fp, templates, &best)) {
		wf_log("match-once: distance computation failed");
		return 5;
	}
	wf_log("match-once: %s face area=%.3f usable=%d multiple=%d best=%.3f (threshold %.3f)",
	    path.UTF8String, info.area_frac, info.usable ? 1 : 0, info.multiple_faces ? 1 : 0, best, thr);
	wfface_feed_result feed = wfface_sm_feed(&sm, &policy, info.ok, info.usable, best, wf_now_ms());
	if (feed != WFFACE_FEED_MATCH) {
		wf_log("match-once: rejected (distance over threshold or ambiguous face)");
		return 4;
	}
	return wf_submit_match(uid, notify_unlock, best, info.area_frac);
}

static int
wf_cmd_match_once(uint32_t uid, bool notify_unlock, float threshold_override, int timeout_s,
    NSString *inputImage)
{
	if (inputImage != nil) {
		return wf_match_once_image(uid, inputImage, notify_unlock, threshold_override);
	}
	float threshold = 0.0f;
	NSArray<VNFeaturePrintObservation *> *templates = wf_templates_for(uid, threshold_override, &threshold);
	if (templates == nil) {
		wf_log("match-once: no valid templates for uid %u", uid);
		return 1;
	}
	wfface_policy policy;
	wfface_policy_default(&policy);
	policy.threshold = threshold;
	wfface_sm sm;
	wfface_sm_init(&sm);
	WFFaceCamera *cam = [[WFFaceCamera alloc] init];
	NSError *err = nil;
	if (![cam start:&err]) {
		wf_log("match-once: camera start failed: %s", err ? err.localizedDescription.UTF8String : "unknown");
		return 1;
	}
	int64_t deadline = wf_now_ms() + (int64_t)timeout_s * 1000;
	int64_t lastLog = 0;
	int result = 1;
	while (wf_now_ms() < deadline && !g_stop_requested) {
		@autoreleasepool {
		CVPixelBufferRef pb = NULL;
		if (![cam grabPixelBuffer:&pb timeoutMs:400]) {
			continue;
		}
		wf_face_info info;
		float best = INFINITY;
		BOOL settled = wf_inspect_frame(pb, templates, &info, &best);
		CVPixelBufferRelease(pb);
		if (!settled) {
			wf_log("match-once: distance computation failed");
			break;
		}
		int64_t now = wf_now_ms();
		if (info.ok) {
			wf_log("match-once: face area=%.3f usable=%d multiple=%d best=%.3f (threshold %.3f)",
			    info.area_frac, info.usable ? 1 : 0, info.multiple_faces ? 1 : 0,
			    isfinite(best) ? best : -1.0f, threshold);
		} else if (now - lastLog >= 1000) {
			wf_log("match-once: no face detected");
			lastLog = now;
		}
		wfface_feed_result feed = wfface_sm_feed(&sm, &policy, info.ok, info.usable, best, now);
		if (feed == WFFACE_FEED_MATCH) {
			result = wf_submit_match(uid, notify_unlock, best, info.area_frac);
			break;
		}
		}
	}
	[cam stop];
	if (result != 0 && !g_stop_requested && wf_now_ms() >= deadline) {
		wf_log("match-once: timed out without a match (rejects=%u)", sm.rejects_total);
	}
	return result;
}

#pragma mark - selftest

/* Fully automated on-device self-test:
 *   kernel gate -> optional camera probe -> enroll from fixtures A1+A2 ->
 *   B1 must be rejected without touching the gate -> A3 must match and arm
 *   the unlock grant -> cleanup (templates for the test uid removed, grant dropped).
 * Exit: 0 PASS (positive armed), 10 PARTIAL (kernel accepted, arm gated by
 * boot/passcode policy), 1 FAIL.  Uses its own uid (5099 by default) so the
 * user's enrolled templates are never overwritten. */
static int
wf_cmd_selftest(uint32_t uid, NSString *fixtureDir, bool notifyUnlock, float threshold_override)
{
	float threshold = wfface_threshold_valid(threshold_override) ? threshold_override :
	    WFFACE_DEFAULT_THRESHOLD;
	wf_log("selftest: start uid=%u fixtures=%s threshold=%.3f notify=%d", uid,
	    fixtureDir.UTF8String, threshold, notifyUnlock ? 1 : 0);

	bool gate_ok = false;
	struct wfface_status st;
	if (wf_face_status(&st) == 0) {
		gate_ok = true;
		wf_log("selftest: kernel gate abi=%u registered=%u ok=%u armed=%u reject=%u", st.version,
		    st.registered, st.match_ok_count, st.bio_unlock_armed_count, st.match_reject_count);
	} else {
		wf_log("selftest: kernel gate %s unavailable: %s", WFFACE_KDEV_PATH, strerror(errno));
	}

	/* Informational camera probe (skipped in host-test builds: no TCC prompt). */
	int cam_rc = -2;
#ifndef WAFFLE_FACED_HOST_TEST
	cam_rc = -1;
	@autoreleasepool {
		WFFaceCamera *cam = [[WFFaceCamera alloc] init];
		NSError *err = nil;
		if (![cam start:&err]) {
			wf_log("selftest: camera probe failed: %s",
			    err ? err.localizedDescription.UTF8String : "unknown");
		} else {
			CVPixelBufferRef pb = NULL;
			if ([cam grabPixelBuffer:&pb timeoutMs:2000] && pb != NULL) {
				wf_face_info ci;
				VNFeaturePrintObservation *cfp = wf_face_print_from_pixel_buffer(pb, &ci);
				CVPixelBufferRelease(pb);
				wf_log("selftest: camera probe frame ok face=%d usable=%d area=%.3f",
				    ci.ok ? 1 : 0, ci.usable ? 1 : 0, ci.area_frac);
				cam_rc = ci.ok ? 2 : 1;
				(void)cfp;
			} else {
				wf_log("selftest: camera started but delivered no frame in 2s");
				cam_rc = 0;
			}
			[cam stop];
		}
	}
#endif

	NSString *dir = fixtureDir ?: @"/annibale/share/faceid";
	NSString *a1 = [dir stringByAppendingPathComponent:@"faceA1.jpg"];
	NSString *a2 = [dir stringByAppendingPathComponent:@"faceA2.jpg"];
	NSString *a3 = [dir stringByAppendingPathComponent:@"faceA3.jpg"];
	NSString *b1 = [dir stringByAppendingPathComponent:@"faceB1.jpg"];
	NSFileManager *fm = [NSFileManager defaultManager];
	for (NSString *p in @[a1, a2, a3, b1]) {
		if (![fm fileExistsAtPath:p]) {
			wf_log("selftest: missing fixture %s", p.UTF8String);
			printf("{\"selftest\":\"FAIL\",\"reason\":\"missing_fixture\"}\n");
			return 1;
		}
	}

	(void)wf_remove_templates(uid); /* start clean for the test uid */
	int erc = wf_enroll_from_images(uid, @[a1, a2], threshold);
	int brc = -1;
	int prc = -1;
	if (erc == 0) {
		brc = wf_match_once_image(uid, b1, false, threshold);
		wf_log("selftest: negative probe rc=%d (expect 4 = rejected)", brc);
		prc = wf_match_once_image(uid, a3, notifyUnlock, threshold);
		wf_log("selftest: positive probe rc=%d (expect 0 = armed, 3 = accepted not armed)", prc);
	}
	(void)wf_remove_templates(uid);
	(void)wf_face_drop();

	bool neg_ok = (brc == 4);
	bool pass = gate_ok && erc == 0 && neg_ok && prc == 0;
	bool partial = gate_ok && erc == 0 && neg_ok && prc == 3;
	const char *verdict = pass ? "PASS" : (partial ? "PARTIAL" : "FAIL");
	printf("{\"selftest\":\"%s\",\"kernel_gate\":%d,\"camera_probe\":%d,\"enroll_rc\":%d,"
	    "\"negative_rc\":%d,\"positive_rc\":%d,\"notify\":%d,\"uid\":%u}\n",
	    verdict, gate_ok ? 1 : 0, cam_rc, erc, brc, prc, notifyUnlock ? 1 : 0, uid);
	wf_log("selftest: %s (gate=%d camera=%d enroll=%d negative=%d positive=%d)", verdict,
	    gate_ok ? 1 : 0, cam_rc, erc, brc, prc);
	return pass ? 0 : (partial ? 10 : 1);
}

#pragma mark - daemon

@interface WFFaceDaemon : NSObject {
	wfface_policy _policy;
	wfface_sm _sm;
	uint32_t _uid;
	WFFaceCamera *_camera;
	BOOL _cameraRunning;
	BOOL _armedWaiting;
	int64_t _armedAtMs;
	int64_t _windowStartMs;
	BOOL _prevLocked;
	BOOL _haveState;
	int _lockTok;
	int _blankTok;
	BOOL _lockTokOk;
	BOOL _blankTokOk;
	BOOL _forceWindow;
	uint32_t _windowsRun;
	int64_t _lastStateLogMs;
	int64_t _lastUnlockLogMs;
}
- (instancetype)initWithUid:(uint32_t)uid policy:(wfface_policy)policy forceWindow:(BOOL)force;
- (int)runDaemon;
@end

@implementation WFFaceDaemon

- (instancetype)initWithUid:(uint32_t)uid policy:(wfface_policy)policy forceWindow:(BOOL)force
{
	self = [super init];
	if (self) {
		_uid = uid;
		_policy = policy;
		wfface_sm_init(&_sm);
		_camera = [[WFFaceCamera alloc] init];
		_lockTok = 0;
		_blankTok = 0;
		_forceWindow = force;
	}
	return self;
}

- (void)stopCameraAndEndWindow:(const char *)why
{
	if (_cameraRunning) {
		[_camera stop];
		_cameraRunning = NO;
		int64_t now = wf_now_ms();
		wfface_sm_end_window(&_sm, &_policy, now);
		wf_log("window %u ended (%s) windows=%u cooldown=%ums", _windowsRun, why,
		    _sm.windows_this_lock, _sm.cooldown_until_ms > now ?
		    (unsigned)(_sm.cooldown_until_ms - now) : 0u);
	}
}

- (int)runDaemon
{
	if (geteuid() != 0) {
		wf_log("daemon must run as root (euid=%u)", geteuid());
		return 1;
	}
	int lockFd = open(WFFACE_LOCK_FILE, O_RDWR | O_CREAT | O_CLOEXEC, 0600);
	if (lockFd >= 0 && flock(lockFd, LOCK_EX | LOCK_NB) != 0) {
		wf_log("another waffle_faced instance holds %s", WFFACE_LOCK_FILE);
		close(lockFd);
		return 1;
	}
	if (notify_register_check(WFFACE_NOTIFY_LOCKSTATE, &_lockTok) == NOTIFY_STATUS_OK) {
		_lockTokOk = YES;
	} else {
		wf_log("notify_register_check(%s) unavailable", WFFACE_NOTIFY_LOCKSTATE);
	}
	if (notify_register_check(WFFACE_NOTIFY_BLANKED, &_blankTok) == NOTIFY_STATUS_OK) {
		_blankTokOk = YES;
	} else {
		wf_log("notify_register_check(%s) unavailable", WFFACE_NOTIFY_BLANKED);
	}
	wf_log("daemon starting uid=%u threshold=%.3f hits=%u frames/window=%u windows/lock=%u force=%d",
	    _uid, _policy.threshold, _policy.required_hits, _policy.max_frames_per_window,
	    _policy.max_windows_per_lock, _forceWindow ? 1 : 0);

	/* Fail fast when the kernel gate is missing so launchd logs stay actionable. */
	struct wfface_status st;
	if (wf_face_status(&st) != 0) {
		wf_log("warning: %s unavailable: %s (daemon will keep polling)", WFFACE_KDEV_PATH,
		    strerror(errno));
	} else {
		wf_log("kernel gate ready: abi=%u registered=%u ok=%u armed=%u", st.version,
		    st.registered, st.match_ok_count, st.bio_unlock_armed_count);
	}

	/* Load templates if they already exist; absence is not fatal (enroll later). */
	float thr = 0.0f;
	NSArray<VNFeaturePrintObservation *> *templates = wf_templates_for(_uid, NAN, &thr);
	if (templates == nil) {
		wf_log("no templates for uid %u yet; waiting for 'waffle_faced enroll'", _uid);
	} else {
		_policy.threshold = thr;
		wf_log("loaded %u templates for uid %u (threshold %.3f)", (unsigned)templates.count, _uid, thr);
	}

	int64_t lastTemplateCheck = wf_now_ms();
	while (!g_stop_requested) {
		@autoreleasepool {
		int64_t now = wf_now_ms();
		if (now - lastTemplateCheck >= 5000) {
			lastTemplateCheck = now;
			float newThr = 0.0f;
			NSArray<VNFeaturePrintObservation *> *fresh = wf_templates_for(_uid, NAN, &newThr);
			if (fresh != nil && (templates == nil || fresh.count != templates.count ||
			    newThr != thr)) {
				templates = fresh;
				thr = newThr;
				_policy.threshold = thr;
				wfface_sm_clear_guard(&_sm);
				wfface_sm_on_lock(&_sm);
				_armedWaiting = NO;
				wf_log("reloaded %u templates (threshold %.3f)", (unsigned)templates.count, thr);
			}
		}

		uint64_t lockV64 = 0;
		uint64_t blankV64 = 0;
		BOOL lockKnown = _lockTokOk &&
		    notify_get_state(_lockTok, &lockV64) == NOTIFY_STATUS_OK;
		BOOL blankKnown = _blankTokOk &&
		    notify_get_state(_blankTok, &blankV64) == NOTIFY_STATUS_OK;
		int lockVal = (int)lockV64;
		int blankVal = (int)blankV64;
		BOOL locked = lockKnown ? (lockVal != 0) : NO;
		BOOL screenOn = blankKnown ? (blankVal == 0) : NO;
		if (_forceWindow) {
			/* Bring-up aid: assume locked and light a 4 s window every 15 s. */
			locked = YES;
			screenOn = ((now % 15000) < 4000);
		}
		if (!_haveState || locked != _prevLocked) {
			wf_log("state: locked=%d screen_on=%d (lock=%d/%d blank=%d/%d)%s",
			    locked ? 1 : 0, screenOn ? 1 : 0, lockKnown ? 1 : 0, lockVal,
			    blankKnown ? 1 : 0, blankVal, locked ? " -> lock" : " -> unlock");
			_haveState = YES;
			_prevLocked = locked;
		}

		if (!locked) {
			/* Unlocked: make sure the camera is off and revoke any leftover grant. */
			if (_cameraRunning) {
				[_camera stop];
				_cameraRunning = NO;
				wfface_sm_end_window(&_sm, &_policy, now);
			}
			if (_armedWaiting) {
				(void)wf_face_drop();
				_armedWaiting = NO;
				wf_log("unlock observed; dropped leftover bio grant");
			}
			wfface_sm_on_lock(&_sm);
			wf_sleep_ms(250);
			continue;
		}

		if (!screenOn) {
			if (_cameraRunning) {
				[self stopCameraAndEndWindow:"screen off"];
			}
			if (_armedWaiting && now - _armedAtMs > (int64_t)_policy.unlock_guard_ms) {
				(void)wf_face_drop();
				_armedWaiting = NO;
				wfface_sm_end_window(&_sm, &_policy, now);
				wf_log("armed grant expired without unlock; dropped");
			}
			wf_sleep_ms(250);
			continue;
		}

		/* Locked with the panel on. */
		if (_armedWaiting) {
			if (now - _armedAtMs > (int64_t)_policy.unlock_guard_ms) {
				(void)wf_face_drop();
				_armedWaiting = NO;
				wfface_sm_end_window(&_sm, &_policy, now);
				wf_log("SpringBoard did not consume the bio grant within %ums; dropped",
				    _policy.unlock_guard_ms);
			}
			wf_sleep_ms(200);
			continue;
		}

		if (templates == nil) {
			if (now - _lastStateLogMs > 10000) {
				_lastStateLogMs = now;
				wf_log("locked but no templates enrolled for uid %u yet", _uid);
			}
			wf_sleep_ms(500);
			continue;
		}

		if (now < _sm.cooldown_until_ms || now < _sm.guard_until_ms) {
			if (_cameraRunning) {
				[self stopCameraAndEndWindow:"cooldown"];
			}
			wf_sleep_ms(200);
			continue;
		}

		if (!_cameraRunning) {
			NSError *err = nil;
			if (![_camera start:&err]) {
				wf_log("camera start failed: %s; backing off",
				    err ? err.localizedDescription.UTF8String : "unknown");
				wfface_sm_end_window(&_sm, &_policy, now);
				wf_sleep_ms(800);
				continue;
			}
			_cameraRunning = YES;
			_windowStartMs = now;
			_windowsRun++;
			wf_log("window %u starting (windows_this_lock=%u)", _windowsRun, _sm.windows_this_lock + 1u);
		}

		CVPixelBufferRef pb = NULL;
		if ([_camera grabPixelBuffer:&pb timeoutMs:220]) {
			wf_face_info info;
			float best = INFINITY;
			BOOL settled = wf_inspect_frame(pb, templates, &info, &best);
			CVPixelBufferRelease(pb);
			now = wf_now_ms();
			if (!settled) {
				wf_log("distance computation failed; ending window");
				[self stopCameraAndEndWindow:"vision error"];
				continue;
			}
			wfface_feed_result feed = wfface_sm_feed(&_sm, &_policy, info.ok, info.usable, best, now);
			if (feed == WFFACE_FEED_MATCH) {
				struct wfface_match_req mreq;
				int rc = wf_face_match(_uid, true, &mreq);
				[self stopCameraAndEndWindow:"match"];
				if (rc != 0) {
					wf_log("MATCH ioctl rejected: %s (result=%d)", strerror(errno), mreq.result);
				} else if (mreq.bio_unlock_armed == 0) {
					wf_log("MATCH accepted but bio unlock not armed (device not unlocked since boot?)");
				} else {
					wf_log("face matched (best=%.3f area=%.3f) -> armed bio unlock (ttl=%us), notifying SpringBoard",
					    best, info.area_frac, WFFACE_BIO_UNLOCK_TTL_S);
					notify_post(WFFACE_NOTIFY_UNLOCK);
					_armedWaiting = YES;
					_armedAtMs = now;
				}
				continue;
			}
			if (feed == WFFACE_FEED_WINDOW_DONE) {
				[self stopCameraAndEndWindow:"frame budget"];
				continue;
			}
			if (feed == WFFACE_FEED_HIT) {
				wf_log("hit streak %u/%u (best=%.3f area=%.3f)", _sm.hit_streak,
				    _policy.required_hits, best, info.area_frac);
			} else if (now - _lastStateLogMs >= 1000) {
				_lastStateLogMs = now;
				wf_log("scan: %s best=%.3f area=%.3f streak=%u frames=%u", info.ok ?
				    (info.usable ? "face" : "face-unusable") : "no-face",
				    isfinite(best) ? best : -1.0f, info.area_frac, _sm.hit_streak,
				    _sm.frames_this_window);
			}
		}
		if (_cameraRunning && now - _windowStartMs >= 4000) {
			[self stopCameraAndEndWindow:"time limit"];
		}
		if (!_cameraRunning) {
			wf_sleep_ms(120);
		}
		}
	}

	if (_cameraRunning) {
		[_camera stop];
		_cameraRunning = NO;
	}
	(void)wf_face_drop();
	wf_log("daemon exiting (unlocks=%u rejects=%u pauses=%u)", _sm.unlocks_total, _sm.rejects_total,
	    _sm.session_pauses);
	if (lockFd >= 0) {
		(void)flock(lockFd, LOCK_UN);
		close(lockFd);
	}
	return 0;
}

@end

#pragma mark - misc commands

static int
wf_cmd_status(void)
{
	struct wfface_status st;
	if (wf_face_status(&st) != 0) {
		wf_log("open/ioctl %s failed: %s", WFFACE_KDEV_PATH, strerror(errno));
		return 1;
	}
	printf("{\"abi\":%u,\"registered\":%u,\"match_ok\":%u,\"match_reject\":%u,"
	    "\"bio_unlock_armed\":%u,\"acm_granted\":%u,\"last_errno\":%d}\n",
	    st.version, st.registered, st.match_ok_count, st.match_reject_count,
	    st.bio_unlock_armed_count, st.acm_granted_count, st.last_errno);
	return 0;
}

static int
wf_cmd_drop(void)
{
	if (wf_face_drop() != 0) {
		wf_log("DROP_UNLOCK failed: %s", strerror(errno));
		return 1;
	}
	printf("dropped bio unlock grant and ACM biometry\n");
	return 0;
}

static int
wf_cmd_list(uint32_t uid)
{
	int dirfd = wf_open_face_dir();
	if (dirfd < 0) {
		return 1;
	}
	char name[32];
	wf_template_name(uid, name);
	size_t len = 0;
	uint8_t *buf = wf_read_secure(dirfd, name, &len,
	    WFFACE_TEMPLATE_HEADER_SIZE + WFFACE_TEMPLATE_MAX * (4u + WFFACE_TEMPLATE_BLOB_MAX));
	close(dirfd);
	if (buf == NULL) {
		printf("uid %u: no templates (%s/%s)\n", uid, WFFACE_FACE_DIR, name);
		return 1;
	}
	struct wfface_template_header hdr;
	memcpy(&hdr, buf, sizeof(hdr));
	free(buf);
	bool ok = memcmp(hdr.magic, WFFACE_TEMPLATE_MAGIC, 8) == 0 &&
	    hdr.version == WFFACE_TEMPLATE_VERSION && hdr.uid == uid &&
	    hdr.count >= WFFACE_TEMPLATE_MIN && hdr.count <= WFFACE_TEMPLATE_MAX &&
	    wfface_threshold_valid(hdr.threshold);
	printf("uid %u: templates=%u threshold=%.3f crc=%s\n", uid, hdr.count,
	    (double)hdr.threshold, ok ? "ok" : "BAD");
	return ok ? 0 : 1;
}

static int
wf_cmd_forget(uint32_t uid)
{
	if (!wfface_uid_valid(uid) || uid == WFFACE_ANY_UID) {
		wf_log("invalid uid %u", uid);
		return 1;
	}
	if (wf_remove_templates(uid) != 0) {
		wf_log("forget: unlink uid-%u.bin failed: %s", uid, strerror(errno));
		return 1;
	}
	if (wf_face_drop() == 0) {
		wf_log("dropped bio unlock grant after forgetting templates");
	}
	printf("forgot templates for uid %u\n", uid);
	return 0;
}

static void
wf_usage(void)
{
	fprintf(stderr,
	    "usage: waffle_faced [command] [options]\n"
	    "  daemon [-u UID] [--threshold F] [--hits N] [--max-frames N] [--force-window]\n"
	    "  enroll [-u UID] [-n N] [--threshold F] [--timeout SEC] [--input-image FILE]...\n"
	    "  match-once [-u UID] [--threshold F] [--timeout SEC] [--notify] [--input-image FILE]\n"
	    "  selftest [-u UID] [--fixtures DIR] [--notify] [--threshold F]\n"
	    "  status | drop | list [-u UID] | forget [-u UID] | version\n"
	    "default command: daemon (uid %u); selftest defaults to uid 5099\n", WFFACE_DEFAULT_UID);
}

int
main(int argc, char **argv)
{
	@autoreleasepool {
		g_stop_requested = 0;
		struct sigaction sa;
		memset(&sa, 0, sizeof(sa));
		sa.sa_handler = wf_on_signal;
		sigaction(SIGTERM, &sa, NULL);
		sigaction(SIGINT, &sa, NULL);
		signal(SIGPIPE, SIG_IGN);
		setvbuf(stderr, NULL, _IOLBF, 0);

		const char *cmd = "daemon";
		bool cmdSet = false;
		bool uidSet = false;
		uint32_t uid = WFFACE_DEFAULT_UID;
		uint32_t samples = WFFACE_DEFAULT_ENROLL_N;
		uint32_t hits = WFFACE_DEFAULT_HITS;
		uint32_t maxFrames = 0;
		float threshold = NAN;
		int timeoutS = 15;
		bool notifyUnlock = false;
		bool forceWindow = false;
		std::vector<std::string> inputImages;
		std::string fixtureDir = "/annibale/share/faceid";

		for (int i = 1; i < argc; i++) {
			const char *a = argv[i];
			if (strcmp(a, "--help") == 0 || strcmp(a, "-h") == 0) {
				wf_usage();
				return 0;
			}
			if (strcmp(a, "--uid") == 0 || strcmp(a, "-u") == 0) {
				if (++i >= argc) {
					wf_usage();
					return 2;
				}
				uid = (uint32_t)strtoul(argv[i], NULL, 10);
				uidSet = true;
			} else if (strncmp(a, "--uid=", 6) == 0) {
				uid = (uint32_t)strtoul(a + 6, NULL, 10);
				uidSet = true;
			} else if (strcmp(a, "--threshold") == 0) {
				if (++i >= argc) {
					wf_usage();
					return 2;
				}
				threshold = strtof(argv[i], NULL);
			} else if (strncmp(a, "--threshold=", 12) == 0) {
				threshold = strtof(a + 12, NULL);
			} else if (strcmp(a, "--samples") == 0 || strcmp(a, "-n") == 0) {
				if (++i >= argc) {
					wf_usage();
					return 2;
				}
				samples = (uint32_t)strtoul(argv[i], NULL, 10);
			} else if (strcmp(a, "--timeout") == 0) {
				if (++i >= argc) {
					wf_usage();
					return 2;
				}
				timeoutS = (int)strtol(argv[i], NULL, 10);
			} else if (strcmp(a, "--hits") == 0) {
				if (++i >= argc) {
					wf_usage();
					return 2;
				}
				hits = (uint32_t)strtoul(argv[i], NULL, 10);
			} else if (strcmp(a, "--max-frames") == 0) {
				if (++i >= argc) {
					wf_usage();
					return 2;
				}
				maxFrames = (uint32_t)strtoul(argv[i], NULL, 10);
			} else if (strcmp(a, "--input-image") == 0) {
				if (++i >= argc) {
					wf_usage();
					return 2;
				}
				inputImages.push_back(argv[i]);
			} else if (strncmp(a, "--input-image=", 14) == 0) {
				inputImages.push_back(a + 14);
			} else if (strcmp(a, "--fixtures") == 0) {
				if (++i >= argc) {
					wf_usage();
					return 2;
				}
				fixtureDir = argv[i];
			} else if (strcmp(a, "--notify") == 0) {
				notifyUnlock = true;
			} else if (strcmp(a, "--force-window") == 0) {
				forceWindow = true;
			} else if (a[0] == '-') {
				wf_log("unknown option %s", a);
				wf_usage();
				return 2;
			} else if (!cmdSet) {
				cmd = a;
				cmdSet = true;
			} else {
				wf_log("unexpected argument %s", a);
				wf_usage();
				return 2;
			}
		}
		if (timeoutS < 2) {
			timeoutS = 2;
		}
		if (hits < 1u || hits > 8u) {
			hits = WFFACE_DEFAULT_HITS;
		}
		if (!isfinite(threshold)) {
			threshold = NAN;
		} else if (!wfface_threshold_valid(threshold)) {
			wf_log("threshold out of range (%.2f..%.2f)", (double)WFFACE_MIN_THRESHOLD,
			    (double)WFFACE_MAX_THRESHOLD);
			return 2;
		}
		if (strcmp(cmd, "selftest") == 0 && !uidSet) {
			uid = 5099u; /* dedicated self-test uid, never the user's 501 */
		}
		if (!wfface_uid_valid(uid) || uid == WFFACE_ANY_UID) {
			wf_log("uid must be in 501..9999");
			return 2;
		}
		NSMutableArray<NSString *> *imageArr = [NSMutableArray array];
		for (const std::string &img : inputImages) {
			NSString *sImg = [NSString stringWithUTF8String:img.c_str()];
			if (sImg != nil) {
				[imageArr addObject:sImg];
			}
		}

		if (strcmp(cmd, "version") == 0) {
			printf("%s\n", WAFFLE_FACED_VERSION);
			return 0;
		}
		if (strcmp(cmd, "status") == 0) {
			return wf_cmd_status();
		}
		if (strcmp(cmd, "drop") == 0) {
			return wf_cmd_drop();
		}
		if (strcmp(cmd, "list") == 0) {
			return wf_cmd_list(uid);
		}
		if (strcmp(cmd, "forget") == 0) {
			return wf_cmd_forget(uid);
		}
		if (strcmp(cmd, "enroll") == 0) {
			float thr = isfinite(threshold) ? threshold : WFFACE_DEFAULT_THRESHOLD;
			return wf_cmd_enroll(uid, samples, thr, timeoutS, imageArr);
		}
		if (strcmp(cmd, "match-once") == 0) {
			if (imageArr.count > 1) {
				wf_log("match-once takes at most one --input-image");
				return 2;
			}
			return wf_cmd_match_once(uid, notifyUnlock, threshold, timeoutS, imageArr.firstObject);
		}
		if (strcmp(cmd, "selftest") == 0) {
			NSString *dir = [NSString stringWithUTF8String:fixtureDir.c_str()];
			return wf_cmd_selftest(uid, dir, notifyUnlock, threshold);
		}
		if (strcmp(cmd, "daemon") == 0) {
			wfface_policy policy;
			wfface_policy_default(&policy);
			if (isfinite(threshold)) {
				policy.threshold = threshold;
			}
			policy.required_hits = hits;
			if (maxFrames >= 4u && maxFrames <= 120u) {
				policy.max_frames_per_window = maxFrames;
			}
			WFFaceDaemon *daemon = [[WFFaceDaemon alloc] initWithUid:uid policy:policy
			    forceWindow:forceWindow];
			return [daemon runDaemon];
		}
		wf_log("unknown command %s", cmd);
		wf_usage();
		return 2;
	}
}
