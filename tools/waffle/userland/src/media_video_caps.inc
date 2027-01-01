/*
 * Align CMCapture FigCaptureSourceBacking video HEVC advertisement with real hardware
 * VideoToolbox encoder capabilities (included by inject_media.c).
 *
 * In 23G90 CMCapture (0x1aeb877c8), FigCaptureSourceBackingsProvider sets both
 * kFigCaptureSourceAttributeKey_HEVC ("HEVC") and kFigCaptureSourceAttributeKey_HEIF
 * ("HEIF") to @YES whenever chipID >= 3, assuming AppleAVE2 hardware HEVC encoding.
 * AVFCapture's -[AVCaptureFigVideoDevice isHEVCSupported] (0x1aafad90c, used only by
 * +[AVCaptureOutput availableVideoCodecTypesForSourceDevice:...]) checks "HEVC", while
 * -[AVCaptureFigVideoDevice isHEIFSupported] (0x1aafb47fc, used by AVCapturePhotoOutput)
 * checks "HEIF".
 *
 * When VideoToolbox has no hardware-accelerated 'hvc1' encoder (only CPU VCPHEVC for
 * single-frame HEIC stills), clearing "HEVC" to kCFBooleanFalse while preserving "HEIF"
 * keeps video recording on hardware H.264 ('avc1') across Camera and third-party apps
 * without breaking HEIC still photo capture.
 */
#ifndef ANNIBALE_MEDIA_VIDEO_CAPS_INC
#define ANNIBALE_MEDIA_VIDEO_CAPS_INC

#include <stdbool.h>
#include <stdint.h>
#include <string.h>

static inline int
waffle_audio_capture_mode_value(void)
{
	return 0; /* Mono audio capture: disables broken 4-ch apac spatial track. */
}

static inline int
waffle_flip_video_orientation_180(int orientation)
{
	switch (orientation) {
	case 1: return 2;
	case 2: return 1;
	case 3: return 4;
	case 4: return 3;
	default: return orientation;
	}
}

static inline int
waffle_flip_video_rotation_degrees_180(int degrees)
{
	int64_t norm = (((int64_t)degrees % 360) + 360) % 360;
	return (int)((norm + 180) % 360);
}

/*
 * Phase 3 R3 fix: allow BWImageQueueSinkNode late-frame skipping whenever the
 * preview presentation lag exceeds 500 ms, independent of recording state.
 *
 * R3 evidence: in video-mode viewfinder (rec=0) the preview sink ran at ~25.4
 * fps against a 29.4 fps sensor input, so lag grew 111 ms -> 1242 ms -> 2029 ms
 * and the stream needed ~2 s to drain after stop. The old gate only armed skip
 * while recording AND lag > 1.20 s, so rec=0 viewfinder lag grew without bound.
 *
 * With the gate armed for lag > 0.500 s, annibale_preview_should_skip() drops
 * stale frames to the 60 ms (30 fps) / 30 ms (60 fps) catch-up cadence, cutting
 * per-frame render cost until the queue drains below the threshold. Normal
 * viewfinder jitter stays well under 100 ms and is never affected.
 */
#define ANNIBALE_PREVIEW_SINK_LAG_GATE_S 0.500

static inline bool
annibale_preview_sink_gate(bool recording_active, double now_s, double pts_s)
{
	(void)recording_active;
	return (now_s - pts_s) > ANNIBALE_PREVIEW_SINK_LAG_GATE_S;
}

#ifndef ANNIBALE_MEDIA_VIDEO_CAPS_PURE_C_TEST
#include <CoreFoundation/CoreFoundation.h>

#ifndef ANNIBALE_MEDIA_VIDEO_CAPS_HOST_TEST
#include <CoreMedia/CoreMedia.h>
#include <dlfcn.h>
#include <fcntl.h>
#include <mach/mach_time.h>
#include <objc/message.h>
#include <objc/runtime.h>
#include <pthread.h>
#include <sys/ioctl.h>
#include <unistd.h>
#include "../services/camera_pool_policy.h"

/*
 * Asynchronous one-shot Iris VPU3.3 PAS 9 pre-warm (userland-only; touches zero
 * Iris kernel code). Triggered when Camera.app opens a live stream so the ~8 s
 * first-boot PAS 9 firmware authentication completes quietly in the background
 * before the user taps Record, eliminating the first-recording stall/lag spike.
 */
struct annibale_iris_prewarm_info {
	uint32_t version, flags, codecs_mask, max_width, max_height, fw_size;
};
struct annibale_iris_prewarm_session {
	uint32_t codec_type, width, height, session_id;
};
struct annibale_iris_prewarm_enc {
	struct annibale_iris_prewarm_session session;
	uint32_t bitrate, fps, key_interval;
};
#define ANNIBALE_IRIS_PREWARM_GET_INFO      _IOR('V', 4, struct annibale_iris_prewarm_info)
#define ANNIBALE_IRIS_PREWARM_OPEN_ENCODER  _IOWR('V', 6, struct annibale_iris_prewarm_enc)
#define ANNIBALE_IRIS_PREWARM_CLOSE_SESSION _IOW('V', 3, uint32_t)

static void *
annibale_iris_prewarm_thread(void *arg)
{
	(void)arg;
	/* Yield 1.5 s so initial Camera.app launch and first preview frames stay instantaneous. */
	usleep(1500000u);
	int fd = open("/dev/annibale-iris", O_RDWR | O_CLOEXEC);
	if (fd < 0) {
		return NULL;
	}
	struct annibale_iris_prewarm_info info;
	memset(&info, 0, sizeof(info));
	if (ioctl(fd, ANNIBALE_IRIS_PREWARM_GET_INFO, &info) != 0 ||
	    (info.flags & 0x04u) != 0u || (info.flags & 0x02u) == 0u) {
		close(fd);
		return NULL;
	}
	mach_timebase_info_data_t tb = { 0, 0 };
	mach_timebase_info(&tb);
	uint64_t t0 = mach_absolute_time();
	say("annibale: media: pre-warming Iris VPU3.3 asynchronously\n");
	struct annibale_iris_prewarm_enc enc = {
		.session = { 1u, 1280u, 720u, 0u },
		.bitrate = 8000000u,
		.fps = 30u,
		.key_interval = 30u,
	};
	int rc = ioctl(fd, ANNIBALE_IRIS_PREWARM_OPEN_ENCODER, &enc);
	if (rc == 0 && enc.session.session_id != 0u) {
		uint32_t sid = enc.session.session_id;
		(void)ioctl(fd, ANNIBALE_IRIS_PREWARM_CLOSE_SESSION, &sid);
	}
	close(fd);
	double ms = tb.denom != 0 ? (double)(mach_absolute_time() - t0) * tb.numer / tb.denom / 1e6 : 0.0;
	say("annibale: media: Iris VPU3.3 pre-warm done in %.0f ms (rc=%d sid=%u)\n",
	    ms, rc, enc.session.session_id);
	return NULL;
}

void
annibale_iris_prewarm_async(void)
{
	static int started;
	if (__atomic_exchange_n(&started, 1, __ATOMIC_ACQ_REL) != 0) {
		return;
	}
	if (access("/dev/annibale-iris", R_OK | W_OK) != 0) {
		return;
	}
	pthread_attr_t attr;
	if (pthread_attr_init(&attr) != 0) {
		return;
	}
	pthread_attr_setdetachstate(&attr, PTHREAD_CREATE_DETACHED);
	pthread_t tid;
	(void)pthread_create(&tid, &attr, annibale_iris_prewarm_thread, NULL);
	pthread_attr_destroy(&attr);
}

static bool
annibale_vt_has_hw_hevc_encoder(void)
{
	typedef int32_t (*copy_list_fn)(CFDictionaryRef, CFArrayRef *);
	void *vt = dlopen("/System/Library/Frameworks/VideoToolbox.framework/VideoToolbox", RTLD_LAZY | RTLD_NOLOAD);
	if (vt == NULL) {
		vt = dlopen("/System/Library/Frameworks/VideoToolbox.framework/VideoToolbox", RTLD_LAZY | RTLD_LOCAL);
	}
	if (vt == NULL) {
		return false;
	}
	copy_list_fn copy_list = (copy_list_fn)dlsym(vt, "VTCopyVideoEncoderList");
	CFStringRef *codec_key_p = (CFStringRef *)dlsym(vt, "kVTVideoEncoderList_CodecType");
	CFStringRef *hw_key_p = (CFStringRef *)dlsym(vt, "kVTVideoEncoderList_IsHardwareAccelerated");
	if (copy_list == NULL || codec_key_p == NULL || *codec_key_p == NULL ||
	    hw_key_p == NULL || *hw_key_p == NULL) {
		return false;
	}
	CFArrayRef list = NULL;
	if (copy_list(NULL, &list) != 0 || list == NULL) {
		return false;
	}
	bool found = false;
	CFIndex count = CFArrayGetCount(list);
	for (CFIndex i = 0; i < count; i++) {
		CFTypeRef item = CFArrayGetValueAtIndex(list, i);
		if (item == NULL || CFGetTypeID(item) != CFDictionaryGetTypeID()) {
			continue;
		}
		CFDictionaryRef info = (CFDictionaryRef)item;
		CFTypeRef codec = CFDictionaryGetValue(info, *codec_key_p);
		CFTypeRef hw = CFDictionaryGetValue(info, *hw_key_p);
		int32_t fourcc = 0;
		if (hw == kCFBooleanTrue && codec != NULL && CFGetTypeID(codec) == CFNumberGetTypeID() &&
		    CFNumberGetValue((CFNumberRef)codec, kCFNumberSInt32Type, &fourcc) &&
		    (uint32_t)fourcc == 0x68766331u /* 'hvc1' */) {
			found = true;
			break;
		}
	}
	CFRelease(list);
	return found;
}
static bool
annibale_has_hw_jpeg_driver(void)
{
	typedef CFMutableDictionaryRef (*matching_fn)(const char *);
	typedef uint32_t (*get_matching_fn)(uint32_t, CFDictionaryRef);
	typedef int (*release_fn)(uint32_t);
	void *iokit = dlopen("/System/Library/Frameworks/IOKit.framework/IOKit", RTLD_LAZY | RTLD_NOLOAD);
	if (iokit == NULL) {
		iokit = dlopen("/System/Library/Frameworks/IOKit.framework/IOKit", RTLD_LAZY | RTLD_LOCAL);
	}
	if (iokit == NULL) {
		return false;
	}
	matching_fn matching = (matching_fn)dlsym(iokit, "IOServiceMatching");
	get_matching_fn get_svc = (get_matching_fn)dlsym(iokit, "IOServiceGetMatchingService");
	release_fn obj_rel = (release_fn)dlsym(iokit, "IOObjectRelease");
	if (matching == NULL || get_svc == NULL || obj_rel == NULL) {
		return false;
	}
	CFMutableDictionaryRef match = matching("AppleJPEGDriver");
	if (match == NULL) {
		return false;
	}
	uint32_t svc = get_svc(0u, match);
	if (svc == 0u) {
		return false;
	}
	obj_rel(svc);
	return true;
}
#endif /* ANNIBALE_MEDIA_VIDEO_CAPS_HOST_TEST */

/*
 * Align a FigCaptureSourceBacking attributes dictionary: when has_hw_hevc is false and
 * "HEVC" is kCFBooleanTrue, replace "HEVC" with kCFBooleanFalse while leaving "HEIF"
 * untouched. Modifies mutable dictionaries in-place (returning NULL in *owned_copy_out)
 * or allocates a mutable copy for immutable dictionaries (*owned_copy_out must be
 * CFReleased by the caller after passing to the original initializer).
 */
static CFDictionaryRef
annibale_align_source_hevc_attr(CFTypeRef attributes, bool is_mutable, bool has_hw_hevc,
    CFMutableDictionaryRef *owned_copy_out, bool *changed_out)
{
	if (owned_copy_out != NULL) {
		*owned_copy_out = NULL;
	}
	if (changed_out != NULL) {
		*changed_out = false;
	}
	if (has_hw_hevc || attributes == NULL || CFGetTypeID(attributes) != CFDictionaryGetTypeID()) {
		return (CFDictionaryRef)attributes;
	}
	CFDictionaryRef dict = (CFDictionaryRef)attributes;
	if (CFDictionaryGetValue(dict, CFSTR("HEVC")) != kCFBooleanTrue) {
		return dict;
	}
	if (is_mutable) {
		CFDictionarySetValue((CFMutableDictionaryRef)dict, CFSTR("HEVC"), kCFBooleanFalse);
		if (changed_out != NULL) {
			*changed_out = true;
		}
		return dict;
	}
	CFMutableDictionaryRef copy = CFDictionaryCreateMutableCopy(kCFAllocatorDefault, 0, dict);
	if (copy == NULL) {
		return dict;
	}
	CFDictionarySetValue(copy, CFSTR("HEVC"), kCFBooleanFalse);
	if (owned_copy_out != NULL) {
		*owned_copy_out = copy;
	}
	if (changed_out != NULL) {
		*changed_out = true;
	}
	return copy;
}

/*
 * Align a FigCaptureSourceFormat _formatDictionary: when AppleJPEGDriver is absent
 * (no apple_jpeg kernel device on waffle), clear "IrisSupported" from kCFBooleanTrue to
 * kCFBooleanFalse so Live Photo's BWIntermediateJPEGCompressor (RequireHardwareCodec=@YES)
 * never stalls still capture. When AppleJPEGDriver is present, preserve the native caps.
 */
static CFDictionaryRef
annibale_align_format_iris_dict(CFTypeRef format_dict, bool is_mutable, bool has_hw_jpeg,
    CFMutableDictionaryRef *owned_copy_out, bool *changed_out)
{
	if (owned_copy_out != NULL) {
		*owned_copy_out = NULL;
	}
	if (changed_out != NULL) {
		*changed_out = false;
	}
	if (has_hw_jpeg || format_dict == NULL || CFGetTypeID(format_dict) != CFDictionaryGetTypeID()) {
		return (CFDictionaryRef)format_dict;
	}
	CFDictionaryRef dict = (CFDictionaryRef)format_dict;
	if (CFDictionaryGetValue(dict, CFSTR("IrisSupported")) != kCFBooleanTrue) {
		return dict;
	}
	if (is_mutable) {
		CFDictionarySetValue((CFMutableDictionaryRef)dict, CFSTR("IrisSupported"), kCFBooleanFalse);
		if (changed_out != NULL) {
			*changed_out = true;
		}
		return dict;
	}
	CFMutableDictionaryRef copy = CFDictionaryCreateMutableCopy(kCFAllocatorDefault, 0, dict);
	if (copy == NULL) {
		return dict;
	}
	CFDictionarySetValue(copy, CFSTR("IrisSupported"), kCFBooleanFalse);
	if (owned_copy_out != NULL) {
		*owned_copy_out = copy;
	}
	if (changed_out != NULL) {
		*changed_out = true;
	}
	return copy;
}

#ifndef ANNIBALE_MEDIA_VIDEO_CAPS_HOST_TEST
static IMP original_source_backing_init;

static unsigned
annibale_align_source_format_iris(id fmt, bool has_hw_jpeg, unsigned depth)
{
	if (has_hw_jpeg || fmt == nil || depth > 2u) {
		return 0u;
	}
	unsigned updated = 0u;
	Class cls = object_getClass(fmt);
	Ivar dict_ivar = cls != Nil ? class_getInstanceVariable(cls, "_formatDictionary") : NULL;
	if (dict_ivar != NULL) {
		id dict_obj = object_getIvar(fmt, dict_ivar);
		if (dict_obj != nil) {
			const char *dcls = object_getClassName(dict_obj);
			bool is_mut = (dcls != NULL && strcmp(dcls, "__NSDictionaryM") == 0);
			CFMutableDictionaryRef owned_copy = NULL;
			bool changed = false;
			(void)annibale_align_format_iris_dict((CFTypeRef)dict_obj, is_mut, has_hw_jpeg,
			    &owned_copy, &changed);
			if (owned_copy != NULL) {
				/* 23G90 -[FigCaptureSourceFormat dealloc] owns the ivar with strong release. */
				object_setIvar(fmt, dict_ivar, (id)owned_copy);
				CFRelease((CFTypeRef)dict_obj);
			}
			if (changed) {
				updated++;
			}
		}
	}
	static const char *const kSubFormatIvars[4] = {
		"_cinematicFramingFormat",
		"_smartCropFormat",
		"_geometricDistortionCorrectionFormat",
		"_fastSwitchingMainCaptureStreamFormat",
	};
	for (size_t i = 0; i < sizeof(kSubFormatIvars) / sizeof(kSubFormatIvars[0]); i++) {
		Ivar sub_ivar = cls != Nil ? class_getInstanceVariable(cls, kSubFormatIvars[i]) : NULL;
		if (sub_ivar != NULL) {
			id sub_fmt = object_getIvar(fmt, sub_ivar);
			if (sub_fmt != nil && sub_fmt != fmt) {
				updated += annibale_align_source_format_iris(sub_fmt, has_hw_jpeg, depth + 1u);
			}
		}
	}
	return updated;
}

static id
source_backing_init(id self, SEL cmd, uint32_t media_type, id attributes, id cached_properties,
    id formats, id missing_format_names, id sync_ids, id unsync_ids)
{
	typedef id (*init_fn)(id, SEL, uint32_t, id, id, id, id, id, id);
	bool has_hw_hevc = annibale_vt_has_hw_hevc_encoder();
	bool has_hw_jpeg = annibale_has_hw_jpeg_driver();
	bool is_mutable = false;
	if (attributes != nil) {
		const char *cls_name = object_getClassName(attributes);
		if (cls_name != NULL && strcmp(cls_name, "__NSDictionaryM") == 0) {
			is_mutable = true;
		}
	}
	CFMutableDictionaryRef owned_copy = NULL;
	bool changed = false;
	CFDictionaryRef aligned = annibale_align_source_hevc_attr(
	    (CFTypeRef)attributes, is_mutable, has_hw_hevc, &owned_copy, &changed);
	if (changed) {
		static int logged;
		if (logged < 4) {
			logged++;
			say("annibale: media: aligned FigCaptureSourceBacking HEVC=0 (no HW HEVC encoder; HEIF preserved)\n");
		}
	}
	if (!has_hw_jpeg && formats != nil && CFGetTypeID((CFTypeRef)formats) == CFArrayGetTypeID()) {
		CFArrayRef fmt_arr = (CFArrayRef)formats;
		CFIndex n = CFArrayGetCount(fmt_arr);
		unsigned iris_cleared = 0u;
		for (CFIndex i = 0; i < n; i++) {
			id fmt = (id)CFArrayGetValueAtIndex(fmt_arr, i);
			iris_cleared += annibale_align_source_format_iris(fmt, false, 0u);
		}
		if (iris_cleared > 0u) {
			static int iris_off_logged;
			if (iris_off_logged < 4) {
				iris_off_logged++;
				say("annibale: media: aligned FigCaptureSourceFormat IrisSupported=0 (no AppleJPEGDriver; %u formats)\n",
				    iris_cleared);
			}
		}
	} else if (has_hw_jpeg) {
		static int iris_on_logged;
		if (iris_on_logged == 0) {
			iris_on_logged = 1;
			say("annibale: media: AppleJPEGDriver present; Live Photo IrisSupported preserved\n");
		}
	}
	id result = ((init_fn)original_source_backing_init)(self, cmd, media_type, (id)aligned,
	    cached_properties, formats, missing_format_names, sync_ids, unsync_ids);
	if (owned_copy != NULL) {
		CFRelease(owned_copy);
	}
	return result;
}

/*
 * Viewfinder late-frame skip strictly at BWImageQueueSinkNode (downstream of recording
 * fan-out): when preview presentation lags > 100 ms behind host time, drops closely-spaced
 * stale preview frames while preserving periodic catch-up updates and leaving recorded
 * video frames untouched.
 */
#define ANNIBALE_PREVIEW_SINKS_MAX 8u
struct annibale_preview_sink_slot {
	uintptr_t sink_key;
	struct annibale_preview_skip_state state;
	double win_start_s;
	uint32_t win_frames;
	uint32_t win_skipped;
	int last_rec;
	uint32_t rec_edge_logs;
};
static struct annibale_preview_sink_slot g_preview_sinks[ANNIBALE_PREVIEW_SINKS_MAX];
static unsigned g_preview_sink_next;
static pthread_mutex_t g_preview_sink_lock = PTHREAD_MUTEX_INITIALIZER;
static IMP original_preview_sink_render;
extern int g_annibale_video_recording_active;

static bool
annibale_preview_sink_should_skip(uintptr_t sink_key, CMSampleBufferRef sample)
{
	if (sample == NULL || CMSampleBufferGetImageBuffer(sample) == NULL) {
		return false;
	}
	CMTime now_t = CMClockGetTime(CMClockGetHostTimeClock());
	CMTime pts_t = CMSampleBufferGetPresentationTimeStamp(sample);
	if (!CMTIME_IS_NUMERIC(now_t) || !CMTIME_IS_NUMERIC(pts_t)) {
		return false;
	}
	double now_s = CMTimeGetSeconds(now_t);
	double pts_s = CMTimeGetSeconds(pts_t);
	int rec = __atomic_load_n(&g_annibale_video_recording_active, __ATOMIC_ACQUIRE) != 0 ? 1 : 0;
	bool gated = annibale_preview_sink_gate(rec != 0, now_s, pts_s);
	bool skip = false;
	bool log_now = false;
	double log_fps = 0.0;
	uint32_t log_skipped = 0u;

	pthread_mutex_lock(&g_preview_sink_lock);
	struct annibale_preview_sink_slot *slot = NULL;
	for (unsigned i = 0; i < ANNIBALE_PREVIEW_SINKS_MAX; i++) {
		if (g_preview_sinks[i].sink_key == sink_key) {
			slot = &g_preview_sinks[i];
			break;
		}
	}
	if (slot == NULL) {
		slot = &g_preview_sinks[g_preview_sink_next++ % ANNIBALE_PREVIEW_SINKS_MAX];
		memset(slot, 0, sizeof(*slot));
		slot->sink_key = sink_key;
		slot->win_start_s = now_s;
		slot->last_rec = rec;
		slot->rec_edge_logs = 2u;
		annibale_preview_skip_reset(&slot->state);
	}
	if (slot->last_rec != rec) {
		slot->last_rec = rec;
		slot->rec_edge_logs = 3u;
		slot->win_start_s = now_s;
		slot->win_frames = 0u;
		slot->win_skipped = 0u;
		annibale_preview_skip_reset(&slot->state);
	}
	if (gated) {
		skip = annibale_preview_should_skip(&slot->state, now_s, pts_s);
	}
	slot->win_frames++;
	if (skip) {
		slot->win_skipped++;
	}
	double elapsed = now_s - slot->win_start_s;
	if (slot->rec_edge_logs > 0u) {
		slot->rec_edge_logs--;
		log_now = true;
		log_fps = elapsed > 0.05 ? (double)slot->win_frames / elapsed : 0.0;
		log_skipped = slot->win_skipped;
	} else if (slot->win_frames >= 90u && elapsed > 0.25) {
		log_now = true;
		log_fps = (double)(slot->win_frames - slot->win_skipped) / elapsed;
		log_skipped = slot->win_skipped;
		slot->win_start_s = now_s;
		slot->win_frames = 0u;
		slot->win_skipped = 0u;
	}
	pthread_mutex_unlock(&g_preview_sink_lock);

	if (log_now) {
		say("annibale: media: preview-sink rec=%d lag=%.0fms fps=%.1f skipped=%u\n",
		    rec, (now_s - pts_s) * 1000.0, log_fps, log_skipped);
	}
	if (skip) {
		static int logged;
		if (logged < 8) {
			logged++;
			say("annibale: media: preview sink skipped late frame during recording (lag %.0f ms)\n",
			    (now_s - pts_s) * 1000.0);
		}
	}
	return skip;
}

static void
preview_sink_render_sample(id self, SEL cmd, CMSampleBufferRef sample, id input)
{
	if (annibale_preview_sink_should_skip((uintptr_t)self, sample)) {
		return;
	}
	((void (*)(id, SEL, CMSampleBufferRef, id))original_preview_sink_render)(self, cmd, sample, input);
}

/*
 * Track active front IMX615 stream (defined in camera_device.c, updated by
 * camera_device_worker.inc on stream start) so recorded front video orientation
 * is rotated 180 degrees without flipping preview pixels.
 */
extern int g_annibale_front_imx615_active;

static int
waffle_audio_capture_mode_mono(id self, SEL cmd)
{
	(void)self;
	(void)cmd;
	return waffle_audio_capture_mode_value();
}

static IMP original_movie_video_orientation;

static int
waffle_movie_video_orientation(id self, SEL cmd)
{
	typedef int (*orient_fn)(id, SEL);
	int orientation = ((orient_fn)original_movie_video_orientation)(self, cmd);
	if (__atomic_load_n(&g_annibale_front_imx615_active, __ATOMIC_ACQUIRE) != 0) {
		int flipped = waffle_flip_video_orientation_180(orientation);
		static int logged;
		if (logged < 8) {
			logged++;
			say("annibale: media: IMX615 front videoOrientation %d -> %d\n", orientation, flipped);
		}
		return flipped;
	}
	return orientation;
}

static IMP original_movie_video_rotation_degrees;

static int
waffle_movie_video_rotation_degrees(id self, SEL cmd)
{
	typedef int (*rot_fn)(id, SEL);
	int degrees = ((rot_fn)original_movie_video_rotation_degrees)(self, cmd);
	if (__atomic_load_n(&g_annibale_front_imx615_active, __ATOMIC_ACQUIRE) != 0) {
		int flipped = waffle_flip_video_rotation_degrees_180(degrees);
		static int logged;
		if (logged < 16) {
			logged++;
			say("annibale: media: IMX615 front videoRotationDegrees %d -> %d\n", degrees, flipped);
		}
		return flipped;
	}
	return degrees;
}

static IMP original_orient_node_update_rotation_degrees;

static void
waffle_orient_node_update_rotation_degrees(id self, SEL cmd, int degrees)
{
	typedef void (*update_rot_fn)(id, SEL, int);
	if (__atomic_load_n(&g_annibale_front_imx615_active, __ATOMIC_ACQUIRE) != 0) {
		int flipped = waffle_flip_video_rotation_degrees_180(degrees);
		static int logged;
		if (logged < 16) {
			logged++;
			say("annibale: media: IMX615 front updateRotationDegrees %d -> %d\n", degrees, flipped);
		}
		degrees = flipped;
	}
	((update_rot_fn)original_orient_node_update_rotation_degrees)(self, cmd, degrees);
}
#endif /* ANNIBALE_MEDIA_VIDEO_CAPS_HOST_TEST */
#endif /* ANNIBALE_MEDIA_VIDEO_CAPS_PURE_C_TEST */

#endif /* ANNIBALE_MEDIA_VIDEO_CAPS_INC */
