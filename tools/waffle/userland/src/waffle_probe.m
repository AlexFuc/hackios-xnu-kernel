/*
 * waffle_probe: OnePlus 12 (waffle) end-to-end hardware & iOS 26 service verifier.
 *
 * Subcommands:
 *   sensors        drop to uid 501 and verify /dev/annibale-sensors (accel/gyro/mag) + modem loc
 *   audio          inspect AVAudioSession, AVOutputContext, and AVSystemController pickable routes/volume
 *   video [front]  run real AVCaptureSession video+audio capture for 2.5 s and count non-black frames
 *   photo [front]  capture and encode in memory, without saving or logging the picture
 *   carriers             compare service providers without printing subscriber identifiers
 *   telephony            observe public CoreTelephony radio/data service status only (no identifiers)
 *   carrier-links        read-only inspection of Carrier Bundles symlinks/dirs/permissions (no identifiers)
 *   carrier-links-reset  atomically back up Carrier Bundles to CarrierBundles.bak and recreate 501:501 dirs
 *   open BUNDLEID        launch an iOS app via FBSOpenApplicationService / LSApplicationWorkspace
 */
#import <AVFoundation/AVFoundation.h>
#import <CoreMedia/CoreMedia.h>
#import <CoreVideo/CoreVideo.h>
#import <Foundation/Foundation.h>
#import <CoreFoundation/CoreFoundation.h>
#include <dirent.h>
#include <dlfcn.h>
#include <errno.h>
#include <fcntl.h>
#include <objc/message.h>
#include <objc/runtime.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <strings.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/stat.h>
#include <unistd.h>
#include "waffle_telephony_status.h"
#include "waffle_perf_bench.inc"

struct waffle_motion_snapshot_v1 {
	uint64_t received_at;
	uint64_t ssc_status;
	uint32_t sequence;
	int32_t  sensor_xyz_milli[3];
};

struct waffle_modem_location {
	uint32_t magic;
	uint32_t valid;
	uint32_t seq;
	uint32_t status;
	uint32_t sv_used;
	uint32_t fix_count;
	uint32_t loc_online;
	uint32_t loc_reg_ok;
	uint32_t session_active;
	uint32_t _pad0;
	uint64_t lat_bits;
	uint64_t lon_bits;
	uint32_t alt_bits;
	uint32_t h_acc_bits;
	uint32_t v_acc_bits;
	uint32_t speed_bits;
	uint32_t heading_bits;
	uint32_t _pad1;
	uint64_t timestamp_utc_ms;
};

#define ANNIBALE_SENSORS_GET_ACCEL_V1   _IOR('S', 4, struct waffle_motion_snapshot_v1)
#define ANNIBALE_SENSORS_GET_GYRO_V1    _IOR('S', 5, struct waffle_motion_snapshot_v1)
#define ANNIBALE_SENSORS_GET_MAG_V1     _IOR('S', 7, struct waffle_motion_snapshot_v1)
#define ANNIBALE_MODEM_IOC_GET_LOCATION _IOR('M', 6, struct waffle_modem_location)

static int
cmd_sensors(void)
{
	if (geteuid() == 0) {
		(void)setgid(501);
		(void)setuid(501);
	}
	printf("waffle_probe: sensors uid=%u euid=%u\n", (unsigned)getuid(), (unsigned)geteuid());
	int fd = open("/dev/annibale-sensors", O_RDONLY | O_NONBLOCK);
	if (fd < 0) {
		printf("waffle_probe: open /dev/annibale-sensors failed errno=%d (%s)\n", errno, strerror(errno));
		return 1;
	}
	struct {
		const char *name;
		unsigned long cmd;
	} list[] = {
		{ "accel", ANNIBALE_SENSORS_GET_ACCEL_V1 },
		{ "gyro",  ANNIBALE_SENSORS_GET_GYRO_V1  },
		{ "mag",   ANNIBALE_SENSORS_GET_MAG_V1   },
	};
	int fail = 0;
	for (size_t i = 0; i < 3; i++) {
		struct waffle_motion_snapshot_v1 s;
		memset(&s, 0, sizeof(s));
		if (ioctl(fd, list[i].cmd, &s) == 0) {
			printf("waffle_probe: %s OK seq=%u ts=%llu xyz_milli=(%d,%d,%d)\n",
			    list[i].name, s.sequence, (unsigned long long)s.received_at,
			    s.sensor_xyz_milli[0], s.sensor_xyz_milli[1], s.sensor_xyz_milli[2]);
			if (s.received_at == 0) fail++;
		} else {
			printf("waffle_probe: %s FAIL errno=%d (%s)\n", list[i].name, errno, strerror(errno));
			fail++;
		}
	}
	close(fd);

	int mfd = open("/dev/annibale-modem", O_RDONLY | O_NONBLOCK);
	if (mfd >= 0) {
		struct waffle_modem_location loc;
		memset(&loc, 0, sizeof(loc));
		if (ioctl(mfd, ANNIBALE_MODEM_IOC_GET_LOCATION, &loc) == 0) {
			float hacc = -1.0f;
			if ((loc.valid & (1u << 2)) != 0u) {
				memcpy(&hacc, &loc.h_acc_bits, sizeof(hacc));
			}
			printf("waffle_probe: modem_loc OK magic=0x%x valid=0x%x seq=%u status=%u sv=%u h_acc_m=%.1f fixes=%u online=%u reg=%u\n",
			    loc.magic, loc.valid, loc.seq, loc.status, loc.sv_used, hacc,
			    loc.fix_count, loc.loc_online, loc.loc_reg_ok);
		} else {
			printf("waffle_probe: modem_loc FAIL errno=%d (%s)\n", errno, strerror(errno));
		}
		close(mfd);
	} else {
		printf("waffle_probe: open /dev/annibale-modem failed errno=%d (%s)\n", errno, strerror(errno));
	}
	return fail ? 1 : 0;
}

static int
cmd_audio(void)
{
	(void)dlopen("/System/Library/PrivateFrameworks/Celestial.framework/Celestial", RTLD_NOW);
	(void)dlopen("/System/Library/PrivateFrameworks/MediaExperience.framework/MediaExperience", RTLD_NOW);
	Class avsc = objc_getClass("AVSystemController");
	id ctrl = avsc ? ((id (*)(id, SEL))objc_msgSend)((id)avsc, sel_registerName("sharedAVSystemController")) : nil;
	printf("waffle_probe: AVSystemController=%s\n", ctrl ? "present" : "nil");
	if (ctrl) {
		NSArray *cats = @[ @"Audio/Video", @"Ringtone", @"MediaPlayback", @"Playback" ];
		for (NSString *cat in cats) {
			float vol = -1.0f;
			BOOL ok = ((BOOL (*)(id, SEL, float *, id))objc_msgSend)(
			    ctrl, sel_registerName("getVolume:forCategory:"), &vol, cat);
			id routes = ((id (*)(id, SEL, id))objc_msgSend)(
			    ctrl, sel_registerName("pickableRoutesForCategory:"), cat);
			printf("waffle_probe: cat=%s getVol ok=%d val=%.4f pickable=%lu\n",
			    cat.UTF8String, ok, vol,
			    [routes isKindOfClass:[NSArray class]] ? (unsigned long)[(NSArray *)routes count] : 0UL);
			if ([routes isKindOfClass:[NSArray class]]) {
				for (id r in (NSArray *)routes) {
					printf("waffle_probe:   route=%s\n", [[r description] stringByReplacingOccurrencesOfString:@"\n" withString:@" "].UTF8String);
				}
			}
		}
		float activeVol = -1.0f;
		id activeCat = nil;
		BOOL aok = ((BOOL (*)(id, SEL, float *, id *))objc_msgSend)(
		    ctrl, sel_registerName("getActiveCategoryVolume:andName:"), &activeVol, &activeCat);
		printf("waffle_probe: activeCategory ok=%d name=%s vol=%.4f\n",
		    aok, activeCat ? [activeCat description].UTF8String : "(null)", activeVol);

		float testVol = (activeVol > 0.45f) ? 0.375f : 0.625f;
		BOOL sok = ((BOOL (*)(id, SEL, float, id))objc_msgSend)(
		    ctrl, sel_registerName("setVolumeTo:forCategory:"), testVol, @"Audio/Video");
		float afterVol = -1.0f;
		(void)((BOOL (*)(id, SEL, float *, id))objc_msgSend)(
		    ctrl, sel_registerName("getVolume:forCategory:"), &afterVol, @"Audio/Video");
		printf("waffle_probe: setVolumeTo(%.3f, Audio/Video) ok=%d after=%.4f\n", testVol, sok, afterVol);
		if (activeVol >= 0.0f && activeVol <= 1.0f) {
			(void)((BOOL (*)(id, SEL, float, id))objc_msgSend)(
			    ctrl, sel_registerName("setVolumeTo:forCategory:"), activeVol, @"Audio/Video");
		}
	}

	AVAudioSession *sess = [AVAudioSession sharedInstance];
	NSError *err = nil;
	BOOL cok = [sess setCategory:AVAudioSessionCategoryPlayback error:&err];
	BOOL aok = [sess setActive:YES error:&err];
	AVAudioSessionRouteDescription *rt = sess.currentRoute;
	printf("waffle_probe: AVAudioSession Playback cat=%d act=%d err=%ld vol=%.3f outs=%lu\n",
	    cok, aok, (long)err.code, sess.outputVolume, (unsigned long)rt.outputs.count);
	for (AVAudioSessionPortDescription *p in rt.outputs) {
		printf("waffle_probe:   out=%s (%s)\n", p.portType.UTF8String, p.UID.UTF8String);
	}
	return 0;
}

@interface WaffleVideoSink : NSObject <AVCaptureVideoDataOutputSampleBufferDelegate>
@property (nonatomic, assign) int frames;
@property (nonatomic, assign) int nonBlack;
@property (nonatomic, assign) int width;
@property (nonatomic, assign) int height;
@property (nonatomic, assign) double avgLuma;
@end

@implementation WaffleVideoSink
- (void)captureOutput:(AVCaptureOutput *)output
didOutputSampleBuffer:(CMSampleBufferRef)sampleBuffer
       fromConnection:(AVCaptureConnection *)connection
{
	(void)output;
	(void)connection;
	CVImageBufferRef img = CMSampleBufferGetImageBuffer(sampleBuffer);
	if (!img) return;
	if (CVPixelBufferGetPlaneCount(img) < 2 ||
	    CVPixelBufferLockBaseAddress(img, kCVPixelBufferLock_ReadOnly) != kCVReturnSuccess) return;
	size_t w = CVPixelBufferGetWidth(img);
	size_t h = CVPixelBufferGetHeight(img);
	const uint8_t *y = (const uint8_t *)CVPixelBufferGetBaseAddressOfPlane(img, 0);
	size_t bpr = CVPixelBufferGetBytesPerRowOfPlane(img, 0);
	uint64_t sum = 0, cnt = 0;
	if (y && w > 0 && h > 0 && bpr >= w) {
		for (size_t row = 0; row < h; row += 16) {
			const uint8_t *rp = y + row * bpr;
			for (size_t col = 0; col < w; col += 16) {
				sum += rp[col];
				cnt++;
			}
		}
	}
	CVPixelBufferUnlockBaseAddress(img, kCVPixelBufferLock_ReadOnly);
	double mean = cnt ? (double)sum / (double)cnt : 0.0;
	self.frames++;
	self.width = (int)w;
	self.height = (int)h;
	self.avgLuma = mean;
	if (mean > 18.0) self.nonBlack++;
}
@end

@interface WafflePhotoSink : NSObject <AVCapturePhotoCaptureDelegate>
@property (atomic) BOOL finished;
@property (atomic) NSUInteger bytes;
@property (atomic) NSInteger failure;
@end

@implementation WafflePhotoSink
- (void)captureOutput:(AVCapturePhotoOutput *)output didFinishProcessingPhoto:(AVCapturePhoto *)photo
                error:(NSError *)error
{
	(void)output;
	self.failure = error.code;
	if (!error) self.bytes = photo.fileDataRepresentation.length;
}
- (void)captureOutput:(AVCapturePhotoOutput *)output didFinishCaptureForResolvedSettings:(AVCaptureResolvedPhotoSettings *)settings
                error:(NSError *)error
{
	(void)output;
	(void)settings;
	if (error) self.failure = error.code;
	self.finished = YES;
}
@end

static id
probe_observe_runtime_error(AVCaptureSession *session, const char *label)
{
	NSString *tag = [NSString stringWithUTF8String:label];
	return [[NSNotificationCenter defaultCenter]
	    addObserverForName:AVCaptureSessionRuntimeErrorNotification
	                object:session
	                 queue:nil
	            usingBlock:^(NSNotification *note) {
		NSError *err = note.userInfo[AVCaptureSessionErrorKey];
		printf("waffle_probe: %s runtime error domain=%s code=%ld desc=%s\n",
		    tag.UTF8String,
		    err.domain ? err.domain.UTF8String : "(nil)",
		    (long)err.code,
		    err.localizedDescription ? err.localizedDescription.UTF8String : "(nil)");
	}];
}

static int
probe_photo(AVCaptureSession *session)
{
	AVCapturePhotoOutput *out = [AVCapturePhotoOutput new];
	if (![session canAddOutput:out]) {
		printf("waffle_probe: photo output rejected\n");
		return 1;
	}
	[session addOutput:out];
	WafflePhotoSink *sink = [WafflePhotoSink new];
	id obs = probe_observe_runtime_error(session, "photo");
	[session startRunning];
	if (!session.running) {
		printf("waffle_probe: photo session did not start\n");
		[[NSNotificationCenter defaultCenter] removeObserver:obs];
		return 1;
	}
	[out capturePhotoWithSettings:[AVCapturePhotoSettings photoSettings] delegate:sink];
	double deadline = NSProcessInfo.processInfo.systemUptime + 12.0;
	while (!sink.finished && NSProcessInfo.processInfo.systemUptime < deadline) {
		[[NSRunLoop currentRunLoop] runUntilDate:[NSDate dateWithTimeIntervalSinceNow:0.05]];
	}
	[session stopRunning];
	[[NSNotificationCenter defaultCenter] removeObserver:obs];
	printf("waffle_probe: photo complete=%d encoded_bytes=%lu error=%ld\n",
	    sink.finished, (unsigned long)sink.bytes, (long)sink.failure);
	return sink.finished && sink.bytes && !sink.failure ? 0 : 1;
}

/* Print only canonical network brands, never arbitrary SIM strings or service keys. */
static const char *
probe_known_carrier_name(const char *reported)
{
	if (reported == NULL || *reported == '\0') return "not reported";
	static const struct { const char *alias, *label; } brands[] = {
		{"China Mobile", "China Mobile"}, {"CMCC", "China Mobile"}, {"中国移动", "China Mobile"},
		{"China Telecom", "China Telecom"}, {"CHN-CT", "China Telecom"}, {"中国电信", "China Telecom"},
		{"China Unicom", "China Unicom"}, {"CHN-UNICOM", "China Unicom"}, {"中国联通", "China Unicom"},
		{"China Broadnet", "China Broadnet"}, {"中国广电", "China Broadnet"},
	};
	for (size_t i = 0; i < sizeof(brands) / sizeof(brands[0]); i++) {
		if (strcasecmp(reported, brands[i].alias) == 0) return brands[i].label;
	}
	return "other";
}

static int
cmd_carriers(void)
{
	/* Service keys are opaque. Never label dictionary order as physical SIM slots. */
	if (!dlopen("/System/Library/Frameworks/CoreTelephony.framework/CoreTelephony", RTLD_LAZY)) return 1;
	Class cls = NSClassFromString(@"CTTelephonyNetworkInfo");
	id info = [[cls alloc] init];
	SEL services = sel_registerName("serviceSubscriberCellularProviders");
	if (![info respondsToSelector:services]) return 1;
	NSDictionary *providers = ((id (*)(id, SEL))objc_msgSend)(info, services);
	if (![providers isKindOfClass:[NSDictionary class]]) return 1;
	unsigned seen = 0;
	for (id carrier in providers.allValues) {
		SEL country = sel_registerName("mobileCountryCode"), network = sel_registerName("mobileNetworkCode");
		if (![carrier respondsToSelector:country] || ![carrier respondsToSelector:network]) continue;
		NSString *mcc = ((id (*)(id, SEL))objc_msgSend)(carrier, country);
		NSString *mnc = ((id (*)(id, SEL))objc_msgSend)(carrier, network);
		if (![mcc isKindOfClass:NSString.class] || ![mnc isKindOfClass:NSString.class] ||
		    mcc.length != 3 || mnc.length < 2 || mnc.length > 3) continue;
		NSCharacterSet *invalid = [NSCharacterSet characterSetWithCharactersInString:@"0123456789"].invertedSet;
		if ([[mcc stringByAppendingString:mnc] rangeOfCharacterFromSet:invalid].location != NSNotFound) continue;
		SEL nameSelector = sel_registerName("carrierName");
		id name = [carrier respondsToSelector:nameSelector] ?
		    ((id (*)(id, SEL))objc_msgSend)(carrier, nameSelector) : nil;
		NSString *reported = [name isKindOfClass:NSString.class] ? name : nil;
		const char *display = reported.length > 64u ? "other" :
		    probe_known_carrier_name([reported stringByTrimmingCharactersInSet:
		    NSCharacterSet.whitespaceAndNewlineCharacterSet].UTF8String);
		printf("waffle_probe: carrier MCC=%s MNC=%s name=%s (physical slot unknown)\n",
		    mcc.UTF8String, mnc.UTF8String, display);
		seen++;
	}
	printf("waffle_probe: providers=%lu valid_network_codes=%u\n", (unsigned long)providers.count, seen);
	return seen >= 2 ? 0 : 1;
}

/* These are public CTTelephonyNetworkInfo observations only. Never request
 * a call, SMS, IMS registration, policy override, carrier details or an active
 * network test. Opaque data-service keys are only compared in memory. */
static enum waffle_ct_rat
probe_telephony_rat(void *framework, id value)
{
    if (value == nil) return WAFFLE_RAT_NOT_REPORTED;
    if (![value isKindOfClass:NSString.class]) return WAFFLE_RAT_INVALID;
    if ([(NSString *)value length] == 0u) return WAFFLE_RAT_NOT_REPORTED;
    if ([(NSString *)value length] > 128u) return WAFFLE_RAT_INVALID;
    for (size_t i = 0; i < sizeof(waffle_ct_symbols) / sizeof(waffle_ct_symbols[0]); i++) {
        CFStringRef const *slot = (CFStringRef const *)dlsym(framework, waffle_ct_symbols[i].symbol);
        if (slot != NULL && *slot != NULL && CFEqual((__bridge CFStringRef)value, *slot))
            return waffle_ct_symbols[i].rat;
    }
    return WAFFLE_RAT_OTHER;
}

static enum waffle_ct_state
probe_telephony_key_state(id value)
{
    if (value == nil) return WAFFLE_CT_NOT_REPORTED;
    if (![value isKindOfClass:NSString.class] || [(NSString *)value length] > 256u)
        return WAFFLE_CT_MALFORMED;
    if ([(NSString *)value length] == 0u) return WAFFLE_CT_NOT_REPORTED;
    return WAFFLE_CT_REPORTED;
}

static NSString *
probe_telephony_key(id value, enum waffle_ct_state *state)
{
    *state = probe_telephony_key_state(value);
    /* Only snapshot the selected service identifier for the two-read check.
     * Other opaque service keys are classified without copying or printing. */
    return *state == WAFFLE_CT_REPORTED ? [(NSString *)value copy] : nil;
}

static enum waffle_ct_state
probe_telephony_radio_map(id value, NSDictionary **snapshot)
{
    *snapshot = nil;
    if (value == nil) return WAFFLE_CT_NOT_REPORTED;
    if (![value isKindOfClass:NSDictionary.class] ||
        [(NSDictionary *)value count] > WAFFLE_TELEPHONY_MAX_SERVICES)
        return WAFFLE_CT_MALFORMED;
    *snapshot = [(NSDictionary *)value copy];
    if ((*snapshot).count > WAFFLE_TELEPHONY_MAX_SERVICES) {
        *snapshot = nil;
        return WAFFLE_CT_MALFORMED;
    }
    return WAFFLE_CT_REPORTED;
}

static int
cmd_telephony(void)
{
    struct waffle_telephony_observation o = {0};
    void *framework = dlopen("/System/Library/Frameworks/CoreTelephony.framework/CoreTelephony",
        RTLD_LAZY | RTLD_LOCAL);
    Class cls = framework != NULL ? NSClassFromString(@"CTTelephonyNetworkInfo") : Nil;
    id info = cls != Nil ? [[cls alloc] init] : nil;
    if (info != nil) {
        o.coretelephony = true;
        /* Sample the public default data-service key on either side of the RAT
         * dictionary. Do not label a changed default as a stable association. */
        SEL ds = sel_registerName("dataServiceIdentifier");
        SEL rs = sel_registerName("serviceCurrentRadioAccessTechnology");
        enum waffle_ct_state before = WAFFLE_CT_UNSUPPORTED, after = WAFFLE_CT_UNSUPPORTED;
        NSString *first = [info respondsToSelector:ds] ?
            probe_telephony_key(((id (*)(id, SEL))objc_msgSend)(info, ds), &before) : nil;
        NSDictionary *snapshot = nil;
        if ([info respondsToSelector:rs])
            o.radio_map = probe_telephony_radio_map(((id (*)(id, SEL))objc_msgSend)(info, rs), &snapshot);
        NSString *last = [info respondsToSelector:ds] ?
            probe_telephony_key(((id (*)(id, SEL))objc_msgSend)(info, ds), &after) : nil;
        o.data_service = waffle_data_sample_state(before, after,
            first != nil && last != nil && [first isEqualToString:last]);
        o.data_rat = WAFFLE_RAT_UNAVAILABLE;
        if (o.radio_map == WAFFLE_CT_REPORTED) {
            for (id key in snapshot) {
                enum waffle_ct_state key_state = probe_telephony_key_state(key);
                enum waffle_ct_rat rat = key_state == WAFFLE_CT_REPORTED ?
                    probe_telephony_rat(framework, [snapshot objectForKey:key]) : WAFFLE_RAT_INVALID;
                if (!waffle_radio_observe(&o, rat)) return 1;
            }
            if (o.data_service == WAFFLE_CT_REPORTED)
                o.data_rat = probe_telephony_rat(framework, [snapshot objectForKey:first]);
        }
        /* Keep the framework resident for this short process: ARC objects
         * created by it can outlive the local strong references. */
    }
    char line[512];
    if (!waffle_telephony_format(&o, line, sizeof(line))) return 1;
    fputs(line, stdout);
    return waffle_telephony_observed(&o) ? 0 : 1;
}

static int
cmd_video(bool front, bool photo)
{
	AVCaptureDevicePosition pos = front ? AVCaptureDevicePositionFront : AVCaptureDevicePositionBack;
	AVCaptureDevice *dev = [AVCaptureDevice defaultDeviceWithDeviceType:AVCaptureDeviceTypeBuiltInWideAngleCamera
	                                                          mediaType:AVMediaTypeVideo
	                                                           position:pos];
	if (!dev) {
		printf("waffle_probe: video (%s) device not found\n", front ? "front" : "back");
		return 1;
	}
	NSError *err = nil;
	AVCaptureDeviceInput *vin = [AVCaptureDeviceInput deviceInputWithDevice:dev error:&err];
	if (!vin) {
		printf("waffle_probe: video input error=%s\n", err.description.UTF8String);
		return 1;
	}
	AVCaptureSession *session = [[AVCaptureSession alloc] init];
	session.sessionPreset = photo ? AVCaptureSessionPresetPhoto : AVCaptureSessionPreset1280x720;
	if (![session canAddInput:vin]) {
		printf("waffle_probe: cannot add video input\n");
		return 1;
	}
	[session addInput:vin];
	if (photo) return probe_photo(session);

	AVCaptureDevice *adev = [AVCaptureDevice defaultDeviceWithMediaType:AVMediaTypeAudio];
	AVCaptureDeviceInput *ain = adev ? [AVCaptureDeviceInput deviceInputWithDevice:adev error:&err] : nil;
	BOOL withAudio = ain && [session canAddInput:ain];
	if (withAudio) {
		[session addInput:ain];
	}
	WaffleVideoSink *sink = [[WaffleVideoSink alloc] init];
	AVCaptureVideoDataOutput *vout = [[AVCaptureVideoDataOutput alloc] init];
	dispatch_queue_t q = dispatch_queue_create("waffle.probe.video", DISPATCH_QUEUE_SERIAL);
	[vout setSampleBufferDelegate:sink queue:q];
	if (![session canAddOutput:vout]) return 1;
	[session addOutput:vout];
	vout.videoSettings = @{ (__bridge NSString *)kCVPixelBufferPixelFormatTypeKey: @(kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange) };
	printf("waffle_probe: video (%s) starting session (audio_in=%d)...\n",
	    front ? "front" : "back", withAudio);
	id obs = probe_observe_runtime_error(session, front ? "video (front)" : "video (back)");
	[session startRunning];
	if (!session.running) {
		printf("waffle_probe: video (%s) session did not start\n", front ? "front" : "back");
		[[NSNotificationCenter defaultCenter] removeObserver:obs];
		[vout setSampleBufferDelegate:nil queue:NULL];
		dispatch_sync(q, ^{});
		return 1;
	}
	usleep(2500000);
	[session stopRunning];
	[[NSNotificationCenter defaultCenter] removeObserver:obs];
	[vout setSampleBufferDelegate:nil queue:NULL];
	dispatch_sync(q, ^{});
	printf("waffle_probe: video (%s) done: frames=%d nonBlack=%d dims=%dx%d luma=%.1f\n",
	    front ? "front" : "back", sink.frames, sink.nonBlack, sink.width, sink.height, sink.avgLuma);
	return sink.nonBlack > 0 ? 0 : 1;
}

static bool
probe_is_hex_char(char c)
{
	return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f') || (c >= 'A' && c <= 'F');
}

/* Redact any contiguous hex/digit run of length >= 10 with >= 6 decimal digits (ICCID/IMSI/IMEI)
 * while preserving 5-digit PLMNs (46000/46011), bundle names, and version numbers. */
static void
probe_sanitize_path(const char *in, char *out, size_t out_sz)
{
	size_t w = 0;
	if (out_sz == 0) return;
	if (in == NULL) {
		out[0] = '\0';
		return;
	}
	for (size_t i = 0; in[i] != '\0' && w + 1 < out_sz;) {
		if (probe_is_hex_char(in[i])) {
			size_t j = i, digits = 0;
			while (in[j] != '\0' && probe_is_hex_char(in[j])) {
				if (in[j] >= '0' && in[j] <= '9') digits++;
				j++;
			}
			size_t run = j - i;
			if (run >= 10u && digits >= 6u) {
				const char *tag = "[ID]";
				for (size_t k = 0; tag[k] != '\0' && w + 1 < out_sz; k++)
					out[w++] = tag[k];
			} else {
				for (size_t k = i; k < j && w + 1 < out_sz; k++)
					out[w++] = in[k];
			}
			i = j;
		} else {
			out[w++] = in[i++];
		}
	}
	out[w] = '\0';
}

static void
probe_dump_tree(const char *path, int depth, int max_depth)
{
	struct stat st;
	char spath[512];
	probe_sanitize_path(path, spath, sizeof(spath));
	if (lstat(path, &st) != 0) {
		printf("waffle_probe: cb_entry err=%d (%s) %s\n", errno, strerror(errno), spath);
		return;
	}
	char kind = S_ISDIR(st.st_mode) ? 'd' : S_ISLNK(st.st_mode) ? 'l' : S_ISREG(st.st_mode) ? '-' : '?';
	if (S_ISLNK(st.st_mode)) {
		char target[512], starget[512];
		ssize_t n = readlink(path, target, sizeof(target) - 1);
		if (n >= 0) {
			target[n] = '\0';
			probe_sanitize_path(target, starget, sizeof(starget));
		} else {
			snprintf(starget, sizeof(starget), "(readlink err=%d)", errno);
		}
		printf("waffle_probe: cb_entry %c %04o %u:%u %lld %ld %s -> %s\n",
		    kind, (unsigned)(st.st_mode & 07777), (unsigned)st.st_uid, (unsigned)st.st_gid,
		    (long long)st.st_size, (long)st.st_mtime, spath, starget);
		return;
	}
	printf("waffle_probe: cb_entry %c %04o %u:%u %lld %ld %s\n",
	    kind, (unsigned)(st.st_mode & 07777), (unsigned)st.st_uid, (unsigned)st.st_gid,
	    (long long)st.st_size, (long)st.st_mtime, spath);
	if (!S_ISDIR(st.st_mode) || depth >= max_depth) return;
	DIR *dir = opendir(path);
	if (!dir) {
		printf("waffle_probe: cb_entry opendir err=%d (%s) %s\n", errno, strerror(errno), spath);
		return;
	}
	struct dirent *de;
	while ((de = readdir(dir)) != NULL) {
		if (strcmp(de->d_name, ".") == 0 || strcmp(de->d_name, "..") == 0) continue;
		char child[1024];
		int n = snprintf(child, sizeof(child), "%s/%s", path, de->d_name);
		if (n > 0 && (size_t)n < sizeof(child))
			probe_dump_tree(child, depth + 1, max_depth);
	}
	closedir(dir);
}

static int
cmd_carrier_links(void)
{
	static const char *const sys_links[] = {
		"/System/Library/Carrier Bundles/iPhone/46000",
		"/System/Library/Carrier Bundles/iPhone/46011",
	};
	for (size_t i = 0; i < sizeof(sys_links) / sizeof(sys_links[0]); i++)
		probe_dump_tree(sys_links[i], 0, 0);
	probe_dump_tree("/private/var/mobile/Library/Carrier Bundles", 0, 4);
	probe_dump_tree("/private/var/wireless/Library/Carrier Bundles", 0, 4);
	return 0;
}

static int
cmd_carrier_links_reset(void)
{
	static const char *const live_dir = "/private/var/mobile/Library/Carrier Bundles";
	static const char *const bak_dir  = "/private/var/mobile/Library/CarrierBundles.bak";
	static const char *const subdirs[] = {
		"/private/var/mobile/Library/Carrier Bundles",
		"/private/var/mobile/Library/Carrier Bundles/BundleLinks",
		"/private/var/mobile/Library/Carrier Bundles/Library",
		"/private/var/mobile/Library/Carrier Bundles/Library/Preferences",
		"/private/var/mobile/Library/Carrier Bundles/Overlay",
	};
	struct stat st;
	if (lstat(bak_dir, &st) == 0) {
		printf("waffle_probe: carrier-links-reset refused: backup already exists (%s)\n", bak_dir);
		return 1;
	}
	if (lstat(live_dir, &st) == 0) {
		if (rename(live_dir, bak_dir) != 0) {
			printf("waffle_probe: carrier-links-reset rename failed errno=%d (%s)\n", errno, strerror(errno));
			return 1;
		}
		printf("waffle_probe: carrier-links-reset backed up -> %s\n", bak_dir);
	}
	for (size_t i = 0; i < sizeof(subdirs) / sizeof(subdirs[0]); i++) {
		if (mkdir(subdirs[i], 0755) != 0 && errno != EEXIST) {
			printf("waffle_probe: carrier-links-reset mkdir %s failed errno=%d (%s)\n",
			    subdirs[i], errno, strerror(errno));
			return 1;
		}
		if (chmod(subdirs[i], 0755) != 0 || chown(subdirs[i], 501, 501) != 0) {
			printf("waffle_probe: carrier-links-reset chmod/chown %s failed errno=%d (%s)\n",
			    subdirs[i], errno, strerror(errno));
			return 1;
		}
	}
	printf("waffle_probe: carrier-links-reset OK (recreated 501:501 Carrier Bundles tree)\n");
	return 0;
}

static int
cmd_open(const char *bid_c)
{
	NSString *bid = [NSString stringWithUTF8String:bid_c];
	(void)dlopen("/System/Library/PrivateFrameworks/FrontBoardServices.framework/FrontBoardServices", RTLD_NOW);
	Class svcCls = objc_getClass("FBSOpenApplicationService");
	if (svcCls) {
		id svc = ((id (*)(id, SEL))objc_msgSend)((id)svcCls, sel_registerName("serviceWithDefaultShellEndpoint"));
		if (svc) {
			dispatch_semaphore_t sem = dispatch_semaphore_create(0);
			__block int rc = 0;
			void (^cb)(id, NSError *) = ^(id proc, NSError *error) {
				if (error) {
					printf("waffle_probe: open %s FBS err=%ld (%s)\n",
					    bid_c, (long)error.code, error.localizedDescription.UTF8String);
					rc = 1;
				} else {
					printf("waffle_probe: open %s FBS OK proc=%s\n",
					    bid_c, proc ? [proc description].UTF8String : "(ok)");
				}
				dispatch_semaphore_signal(sem);
			};
			((void (*)(id, SEL, id, id, id))objc_msgSend)(
			    svc, sel_registerName("openApplication:withOptions:completion:"), bid, nil, cb);
			if (dispatch_semaphore_wait(sem, dispatch_time(DISPATCH_TIME_NOW, 8LL * NSEC_PER_SEC)) != 0) {
				printf("waffle_probe: open %s FBS timeout\n", bid_c);
				return 1;
			}
			return rc;
		}
	}
	Class wsCls = objc_getClass("LSApplicationWorkspace");
	id ws = wsCls ? ((id (*)(id, SEL))objc_msgSend)((id)wsCls, sel_registerName("defaultWorkspace")) : nil;
	BOOL ok = ws ? ((BOOL (*)(id, SEL, id))objc_msgSend)(ws, sel_registerName("openApplicationWithBundleID:"), bid) : NO;
	printf("waffle_probe: open %s LSWorkspace ok=%d\n", bid_c, ok);
	return ok ? 0 : 1;
}

int
main(int argc, char **argv)
{
	@autoreleasepool {
		setvbuf(stdout, NULL, _IONBF, 0);
		if (argc < 2) {
			printf("usage: waffle_probe sensors | audio | video [front] | photo [front] | carriers | telephony | carrier-links | carrier-links-reset | open BUNDLEID | perf-storage | perf-cpu | perf-gpu | perf-wireless | perf-soak\n");
			return 2;
		}
		if (strcmp(argv[1], "sensors") == 0) return cmd_sensors();
		if (strcmp(argv[1], "audio") == 0) return cmd_audio();
		if (strcmp(argv[1], "carriers") == 0) return cmd_carriers();
		if (strcmp(argv[1], "telephony") == 0) return cmd_telephony();
		if (strcmp(argv[1], "carrier-links") == 0) return cmd_carrier_links();
		if (strcmp(argv[1], "carrier-links-reset") == 0) return cmd_carrier_links_reset();
		if (strcmp(argv[1], "video") == 0 || strcmp(argv[1], "photo") == 0)
			return cmd_video(argc > 2 && strcmp(argv[2], "front") == 0, strcmp(argv[1], "photo") == 0);
		if (strcmp(argv[1], "open") == 0 && argc > 2) return cmd_open(argv[2]);
		if (strcmp(argv[1], "perf-storage") == 0) return cmd_perf_storage();
		if (strcmp(argv[1], "perf-cpu") == 0) return cmd_perf_cpu();
		if (strcmp(argv[1], "perf-gpu") == 0) return cmd_perf_gpu();
		if (strcmp(argv[1], "perf-wireless") == 0) return cmd_perf_wireless();
		if (strcmp(argv[1], "perf-soak") == 0) return cmd_perf_soak();
		printf("unknown subcommand: %s\n", argv[1]);
		return 2;
	}
}
