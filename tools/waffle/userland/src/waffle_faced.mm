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

#ifndef WAFFLE_FACED_VERSION
#define WAFFLE_FACED_VERSION "1.0.0"
#endif

static_assert(sizeof(struct wfface_template_header) == WFFACE_TEMPLATE_HEADER_SIZE,
    "waffle template header must stay 32 bytes");
static_assert(sizeof(struct wfface_status) == 32u, "wfface_status ABI size");
static_assert(sizeof(struct wfface_match_req) == 92u, "wfface_match_req ABI size");

#pragma mark - logging and time

static volatile sig_atomic_t g_stop_requested;

static void
wf_on_signal(int sig)
{
	(void)sig;
	g_stop_requested = 1;
}

static int64_t
wf_now_ms(void)
{
	struct timespec ts;
	clock_gettime(CLOCK_MONOTONIC, &ts);
	return (int64_t)ts.tv_sec * 1000 + (int64_t)(ts.tv_nsec / 1000000L);
}

static void
wf_log(const char *fmt, ...) __attribute__((format(printf, 1, 2)));

static void
wf_log(const char *fmt, ...)
{
	char body[768];
	va_list ap;
	va_start(ap, fmt);
	vsnprintf(body, sizeof(body), fmt, ap);
	va_end(ap);
	struct timespec ts;
	clock_gettime(CLOCK_REALTIME, &ts);
	struct tm tm;
	localtime_r(&ts.tv_sec, &tm);
	fprintf(stderr, "%04d-%02d-%02d %02d:%02d:%02d.%03ld waffle_faced: %s\n",
	    tm.tm_year + 1900, tm.tm_mon + 1, tm.tm_mday, tm.tm_hour, tm.tm_min,
	    tm.tm_sec, ts.tv_nsec / 1000000L, body);
	fflush(stderr);
}

static void
wf_sleep_ms(int ms)
{
	struct timespec ts = { .tv_sec = ms / 1000, .tv_nsec = (long)(ms % 1000) * 1000000L };
	while (nanosleep(&ts, &ts) != 0 && errno == EINTR && !g_stop_requested) {
	}
}

#pragma mark - CRC32 (template header integrity)

static uint32_t
wf_crc32(const uint8_t *data, size_t len)
{
	uint32_t crc = 0xffffffffu;
	for (size_t i = 0; i < len; i++) {
		crc ^= data[i];
		for (int k = 0; k < 8; k++) {
			crc = (crc >> 1) ^ (0xedb88320u & (0u - (crc & 1u)));
		}
	}
	return ~crc;
}

static void
wf_put_le32(uint8_t *p, uint32_t v)
{
	p[0] = (uint8_t)(v & 0xffu);
	p[1] = (uint8_t)((v >> 8) & 0xffu);
	p[2] = (uint8_t)((v >> 16) & 0xffu);
	p[3] = (uint8_t)((v >> 24) & 0xffu);
}

static uint32_t
wf_get_le32(const uint8_t *p)
{
	return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) |
	    ((uint32_t)p[3] << 24);
}

#pragma mark - secure template files

static int
wf_open_face_dir(void)
{
#ifndef WAFFLE_FACED_HOST_TEST
	if (mkdir(WFFACE_STATE_DIR, 0700) != 0 && errno != EEXIST) {
		wf_log("mkdir %s failed: %s", WFFACE_STATE_DIR, strerror(errno));
	}
#endif
	if (mkdir(WFFACE_FACE_DIR, 0700) != 0 && errno != EEXIST) {
		wf_log("mkdir %s failed: %s", WFFACE_FACE_DIR, strerror(errno));
		return -1;
	}
	int fd = open(WFFACE_FACE_DIR, O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
	if (fd < 0) {
		wf_log("open %s failed: %s", WFFACE_FACE_DIR, strerror(errno));
		return -1;
	}
	struct stat st;
	if (fstat(fd, &st) != 0 || !S_ISDIR(st.st_mode)) {
		wf_log("%s is not a directory", WFFACE_FACE_DIR);
		close(fd);
		return -1;
	}
#ifndef WAFFLE_FACED_HOST_TEST
	if (st.st_uid != 0) {
		wf_log("%s is not owned by root (uid %u); refusing", WFFACE_FACE_DIR, st.st_uid);
		close(fd);
		return -1;
	}
#endif
	if ((st.st_mode & 0777) != 0700 && fchmod(fd, 0700) != 0) {
		wf_log("fchmod %s 0700 failed: %s", WFFACE_FACE_DIR, strerror(errno));
		close(fd);
		return -1;
	}
	return fd;
}

static void
wf_template_name(uint32_t uid, char out[32])
{
	snprintf(out, 32, "uid-%u.bin", uid);
}

static int
wf_write_atomic_secure(int dirfd, const char *name, const uint8_t *data, size_t len)
{
	char tmp[96];
	snprintf(tmp, sizeof(tmp), "%s.tmp.%d.%llu", name, (int)getpid(),
	    (unsigned long long)mach_absolute_time());
	int fd = openat(dirfd, tmp, O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC, 0600);
	if (fd < 0) {
		wf_log("create %s failed: %s", tmp, strerror(errno));
		return -1;
	}
	int metaRc = fchmod(fd, 0600);
#ifndef WAFFLE_FACED_HOST_TEST
	if (metaRc == 0 && fchown(fd, 0, 0) != 0) {
		metaRc = -1;
	}
#endif
	if (metaRc != 0) {
		wf_log("fchmod/fchown %s failed: %s", tmp, strerror(errno));
		close(fd);
		unlinkat(dirfd, tmp, 0);
		return -1;
	}
	size_t off = 0;
	while (off < len) {
		ssize_t n = write(fd, data + off, len - off);
		if (n < 0 && errno == EINTR) {
			continue;
		}
		if (n <= 0) {
			wf_log("write %s failed: %s", tmp, strerror(errno));
			close(fd);
			unlinkat(dirfd, tmp, 0);
			return -1;
		}
		off += (size_t)n;
	}
	if (fsync(fd) != 0) {
		wf_log("fsync %s failed: %s", tmp, strerror(errno));
		close(fd);
		unlinkat(dirfd, tmp, 0);
		return -1;
	}
	close(fd);
	if (renameat(dirfd, tmp, dirfd, name) != 0) {
		wf_log("rename %s failed: %s", tmp, strerror(errno));
		unlinkat(dirfd, tmp, 0);
		return -1;
	}
	(void)fsync(dirfd);
	return 0;
}

static uint8_t *
wf_read_secure(int dirfd, const char *name, size_t *out_len, size_t max_len)
{
	int fd = openat(dirfd, name, O_RDONLY | O_NOFOLLOW | O_CLOEXEC);
	if (fd < 0) {
		return NULL;
	}
	struct stat st;
	if (fstat(fd, &st) != 0 || !S_ISREG(st.st_mode)) {
		wf_log("%s is not a regular file", name);
		close(fd);
		return NULL;
	}
#ifndef WAFFLE_FACED_HOST_TEST
	if (st.st_uid != 0) {
		wf_log("%s must be root-owned (uid=%u); refusing", name, st.st_uid);
		close(fd);
		return NULL;
	}
#endif
	if ((st.st_mode & 0077) != 0) {
		wf_log("%s must have mode 0600 (mode=%04o)", name, st.st_mode & 0777);
		close(fd);
		return NULL;
	}
	if (st.st_size < (off_t)WFFACE_TEMPLATE_HEADER_SIZE || (size_t)st.st_size > max_len) {
		wf_log("%s has invalid size %lld", name, (long long)st.st_size);
		close(fd);
		return NULL;
	}
	size_t len = (size_t)st.st_size;
	uint8_t *buf = (uint8_t *)malloc(len);
	if (buf == NULL) {
		close(fd);
		return NULL;
	}
	size_t off = 0;
	while (off < len) {
		ssize_t n = read(fd, buf + off, len - off);
		if (n < 0 && errno == EINTR) {
			continue;
		}
		if (n <= 0) {
			free(buf);
			close(fd);
			return NULL;
		}
		off += (size_t)n;
	}
	close(fd);
	*out_len = len;
	return buf;
}

#pragma mark - Vision feature prints

typedef struct {
	bool ok;
	bool usable;
	bool multiple_faces;
	float area_frac;
	CGRect bbox;
} wf_face_info;

static CGRect
wf_expand_roi(CGRect roi)
{
	CGFloat w = roi.size.width * WFFACE_FACE_EXPAND;
	CGFloat h = roi.size.height * WFFACE_FACE_EXPAND;
	CGFloat cx = roi.origin.x + roi.size.width / 2.0;
	CGFloat cy = roi.origin.y + roi.size.height / 2.0;
	CGRect out = CGRectMake(cx - w / 2.0, cy - h / 2.0, w, h);
	if (out.origin.x < 0.0) {
		out.origin.x = 0.0;
	}
	if (out.origin.y < 0.0) {
		out.origin.y = 0.0;
	}
	if (CGRectGetMaxX(out) > 1.0) {
		out.size.width = 1.0 - out.origin.x;
	}
	if (CGRectGetMaxY(out) > 1.0) {
		out.size.height = 1.0 - out.origin.y;
	}
	if (out.size.width <= 0.02 || out.size.height <= 0.02) {
		return CGRectMake(0, 0, 1, 1);
	}
	return out;
}

/* Runs face detection and the feature print request on already-built
 * handlers.  The feature print is retained for the caller across the pool. */
static VNFeaturePrintObservation *
wf_face_print_from_handlers(VNImageRequestHandler *detHandler, VNImageRequestHandler *fpHandler,
    wf_face_info *info)
{
	VNFeaturePrintObservation *result = nil;
	memset(info, 0, sizeof(*info));
	@autoreleasepool {
		VNDetectFaceRectanglesRequest *det = [[VNDetectFaceRectanglesRequest alloc] init];
		NSError *err = nil;
		if (![detHandler performRequests:@[det] error:&err]) {
			wf_log("face detection failed: %s", err ? err.localizedDescription.UTF8String : "unknown");
		} else {
			VNFaceObservation *best = nil;
			CGFloat bestArea = 0.0;
			int usableCount = 0;
			for (VNFaceObservation *f in det.results) {
				CGRect bb = f.boundingBox;
				CGFloat area = bb.size.width * bb.size.height;
				if (area >= (CGFloat)WFFACE_MIN_FACE_AREA_FRAC) {
					usableCount++;
					if (area > bestArea) {
						bestArea = area;
						best = f;
					}
				}
			}
			if (best != nil) {
				info->ok = true;
				info->multiple_faces = usableCount > 1;
				info->area_frac = (float)bestArea;
				info->bbox = best.boundingBox;
				CGFloat cx = best.boundingBox.origin.x + best.boundingBox.size.width / 2.0;
				CGFloat cy = best.boundingBox.origin.y + best.boundingBox.size.height / 2.0;
				info->usable = !info->multiple_faces &&
				    bestArea >= (CGFloat)WFFACE_MIN_FACE_AREA_FRAC && cx > 0.08 && cx < 0.92 &&
				    cy > 0.04 && cy < 0.99;

				VNGenerateImageFeaturePrintRequest *fpReq =
				    [[VNGenerateImageFeaturePrintRequest alloc] init];
				fpReq.imageCropAndScaleOption = VNImageCropAndScaleOptionScaleFill;
				fpReq.regionOfInterest = wf_expand_roi(best.boundingBox);
				err = nil;
				if (![fpHandler performRequests:@[fpReq] error:&err]) {
					wf_log("feature print failed: %s",
					    err ? err.localizedDescription.UTF8String : "unknown");
				} else {
					VNFeaturePrintObservation *fp = fpReq.results.firstObject;
					if (fp == nil || fp.data.length == 0 || fp.elementCount == 0) {
						wf_log("feature print returned no data");
					} else {
						result = fp;
					}
				}
			}
		}
	}
	return result;
}

/* Detects the largest face in a pixel buffer and computes its feature print.
 * The pixel buffer is expected to be upright (the capture connection rotates
 * the front sensor to portrait and mirrors it) so no extra orientation is
 * applied here. */
static VNFeaturePrintObservation *
wf_face_print_from_pixel_buffer(CVPixelBufferRef pb, wf_face_info *info)
{
	VNImageRequestHandler *detHandler = [[VNImageRequestHandler alloc]
	    initWithCVPixelBuffer:pb options:@{}];
	VNImageRequestHandler *fpHandler = [[VNImageRequestHandler alloc]
	    initWithCVPixelBuffer:pb options:@{}];
	return wf_face_print_from_handlers(detHandler, fpHandler, info);
}

/* Same pipeline on a still image file (offline enrollment and the automated
 * selftest); uses ImageIO + CGImage, no camera. */
static VNFeaturePrintObservation *
wf_face_print_from_image(NSString *path, wf_face_info *info)
{
	memset(info, 0, sizeof(*info));
	CGImageSourceRef src = CGImageSourceCreateWithURL((__bridge CFURLRef)[NSURL fileURLWithPath:path], NULL);
	if (src == NULL) {
		wf_log("cannot open image %s", path.UTF8String);
		return nil;
	}
	CGImageRef img = CGImageSourceCreateImageAtIndex(src, 0, NULL);
	CFRelease(src);
	if (img == NULL) {
		wf_log("cannot decode image %s", path.UTF8String);
		return nil;
	}
	VNImageRequestHandler *detHandler = [[VNImageRequestHandler alloc] initWithCGImage:img options:@{}];
	VNImageRequestHandler *fpHandler = [[VNImageRequestHandler alloc] initWithCGImage:img options:@{}];
	VNFeaturePrintObservation *result = wf_face_print_from_handlers(detHandler, fpHandler, info);
	CGImageRelease(img);
	return result;
}

static BOOL
wf_best_distance(VNFeaturePrintObservation *fp, NSArray<VNFeaturePrintObservation *> *templates,
    float *out_best)
{
	if (fp == nil || templates.count == 0 || out_best == NULL) {
		return NO;
	}
	float best = INFINITY;
	for (VNFeaturePrintObservation *t in templates) {
		float d = 0.0f;
		NSError *err = nil;
		if (![fp computeDistance:&d toFeaturePrintObservation:t error:&err]) {
			wf_log("computeDistance failed: %s", err ? err.localizedDescription.UTF8String : "unknown");
			return NO;
		}
		if (d < best) {
			best = d;
		}
	}
	*out_best = best;
	return YES;
}

#pragma mark - template store (NSKeyedArchiver blobs)

static BOOL
wf_save_templates(uint32_t uid, NSArray<VNFeaturePrintObservation *> *prints,
    float threshold, NSError **errOut)
{
	if (prints.count < WFFACE_TEMPLATE_MIN || prints.count > WFFACE_TEMPLATE_MAX) {
		if (errOut) {
			*errOut = [NSError errorWithDomain:@"waffle_faced" code:1 userInfo:@{
				NSLocalizedDescriptionKey: @"template count out of range" }];
		}
		return NO;
	}
	NSMutableArray<NSData *> *blobs = [NSMutableArray arrayWithCapacity:prints.count];
	size_t payload = 0;
	for (VNFeaturePrintObservation *fp in prints) {
		NSError *err = nil;
		NSData *blob = [NSKeyedArchiver archivedDataWithRootObject:fp
		    requiringSecureCoding:YES error:&err];
		if (blob.length == 0 || blob.length > WFFACE_TEMPLATE_BLOB_MAX) {
			if (errOut) {
				*errOut = err ?: [NSError errorWithDomain:@"waffle_faced" code:2 userInfo:@{
					NSLocalizedDescriptionKey: @"feature print archive failed" }];
			}
			return NO;
		}
		[blobs addObject:blob];
		payload += 4u + blob.length;
	}
	size_t total = WFFACE_TEMPLATE_HEADER_SIZE + payload;
	uint8_t *buf = (uint8_t *)calloc(1, total);
	if (buf == NULL) {
		return NO;
	}
	struct wfface_template_header hdr;
	memset(&hdr, 0, sizeof(hdr));
	memcpy(hdr.magic, WFFACE_TEMPLATE_MAGIC, 8);
	hdr.version = WFFACE_TEMPLATE_VERSION;
	hdr.uid = uid;
	hdr.count = (uint32_t)blobs.count;
	hdr.threshold = threshold;
	memcpy(buf, &hdr, WFFACE_TEMPLATE_HEADER_SIZE);
	size_t off = WFFACE_TEMPLATE_HEADER_SIZE;
	for (NSData *blob in blobs) {
		wf_put_le32(buf + off, (uint32_t)blob.length);
		off += 4u;
		memcpy(buf + off, blob.bytes, blob.length);
		off += blob.length;
	}
	wf_put_le32(buf + 28u, wf_crc32(buf, 28u));
	int dirfd = wf_open_face_dir();
	if (dirfd < 0) {
		free(buf);
		return NO;
	}
	char name[32];
	wf_template_name(uid, name);
	int rc = wf_write_atomic_secure(dirfd, name, buf, total);
	close(dirfd);
	free(buf);
	return rc == 0;
}

static NSArray<VNFeaturePrintObservation *> *
wf_load_templates(uint32_t uid, float *out_threshold, uint32_t *out_count, NSError **errOut)
{
	(void)errOut;
	const size_t max_len = WFFACE_TEMPLATE_HEADER_SIZE +
	    WFFACE_TEMPLATE_MAX * (4u + WFFACE_TEMPLATE_BLOB_MAX);
	int dirfd = wf_open_face_dir();
	if (dirfd < 0) {
		return nil;
	}
	char name[32];
	wf_template_name(uid, name);
	size_t len = 0;
	uint8_t *buf = wf_read_secure(dirfd, name, &len, max_len);
	close(dirfd);
	if (buf == NULL) {
		return nil;
	}
	struct wfface_template_header hdr;
	memcpy(&hdr, buf, sizeof(hdr));
	if (memcmp(hdr.magic, WFFACE_TEMPLATE_MAGIC, 8) != 0 ||
	    hdr.version != WFFACE_TEMPLATE_VERSION || hdr.uid != uid ||
	    hdr.count < WFFACE_TEMPLATE_MIN || hdr.count > WFFACE_TEMPLATE_MAX ||
	    !wfface_threshold_valid(hdr.threshold) ||
	    wf_get_le32(buf + 28u) != wf_crc32(buf, 28u)) {
		wf_log("template file %s failed header validation", name);
		free(buf);
		return nil;
	}
	NSMutableArray<VNFeaturePrintObservation *> *prints =
	    [NSMutableArray arrayWithCapacity:hdr.count];
	size_t off = WFFACE_TEMPLATE_HEADER_SIZE;
	for (uint32_t i = 0; i < hdr.count; i++) {
		if (off + 4u > len) {
			goto bad;
		}
		uint32_t blobLen = wf_get_le32(buf + off);
		off += 4u;
		if (blobLen == 0 || blobLen > WFFACE_TEMPLATE_BLOB_MAX || off + blobLen > len) {
			goto bad;
		}
		NSData *blob = [NSData dataWithBytes:buf + off length:blobLen];
		off += blobLen;
		NSError *err = nil;
		id obj = [NSKeyedUnarchiver unarchivedObjectOfClass:[VNFeaturePrintObservation class]
		    fromData:blob error:&err];
		if (![obj isKindOfClass:[VNFeaturePrintObservation class]]) {
			wf_log("template %u unarchive failed: %s", i,
			    err ? err.localizedDescription.UTF8String : "wrong class");
			goto bad;
		}
		[prints addObject:(VNFeaturePrintObservation *)obj];
	}
	free(buf);
	if (off != len) {
		wf_log("template file %s has trailing bytes", name);
		return nil;
	}
	if (out_threshold) {
		*out_threshold = hdr.threshold;
	}
	if (out_count) {
		*out_count = hdr.count;
	}
	return prints;
bad:
	free(buf);
	return nil;
}

#pragma mark - camera (front IMX615 through AVFoundation)

@interface WFFaceCamera : NSObject <AVCaptureVideoDataOutputSampleBufferDelegate> {
	AVCaptureSession *_session;
	AVCaptureVideoDataOutput *_output;
	dispatch_queue_t _queue;
	pthread_mutex_t _mu;
	pthread_cond_t _cv;
	CVPixelBufferRef _latest;
	uint64_t _seq;
	uint64_t _lastSeq;
	BOOL _running;
}
- (BOOL)start:(NSError **)errOut;
- (void)stop;
- (BOOL)grabPixelBuffer:(CVPixelBufferRef *)out timeoutMs:(int)timeoutMs;
- (BOOL)isRunning;
@end

@implementation WFFaceCamera

- (instancetype)init
{
	self = [super init];
	if (self) {
		pthread_mutex_init(&_mu, NULL);
		pthread_cond_init(&_cv, NULL);
		_queue = dispatch_queue_create("waffle.faced.capture", DISPATCH_QUEUE_SERIAL);
	}
	return self;
}

- (void)dealloc
{
	pthread_mutex_lock(&_mu);
	if (_latest != NULL) {
		CVPixelBufferRelease(_latest);
		_latest = NULL;
	}
	pthread_mutex_unlock(&_mu);
	pthread_cond_destroy(&_cv);
	pthread_mutex_destroy(&_mu);
}

- (BOOL)start:(NSError **)errOut
{
	if (_running) {
		return YES;
	}
	AVAuthorizationStatus auth = [AVCaptureDevice authorizationStatusForMediaType:AVMediaTypeVideo];
	if (auth == AVAuthorizationStatusNotDetermined) {
		dispatch_semaphore_t sem = dispatch_semaphore_create(0);
		__block BOOL granted = NO;
		[AVCaptureDevice requestAccessForMediaType:AVMediaTypeVideo
		    completionHandler:^(BOOL ok) {
			granted = ok;
			dispatch_semaphore_signal(sem);
		}];
		dispatch_semaphore_wait(sem, dispatch_time(DISPATCH_TIME_NOW, 4 * NSEC_PER_SEC));
		auth = granted ? AVAuthorizationStatusAuthorized : AVAuthorizationStatusDenied;
	}
	if (auth != AVAuthorizationStatusAuthorized) {
		wf_log("camera access not authorized (status=%ld)", (long)auth);
		if (errOut) {
			*errOut = [NSError errorWithDomain:@"waffle_faced" code:10 userInfo:@{
				NSLocalizedDescriptionKey: @"video capture not authorized" }];
		}
		return NO;
	}
	AVCaptureDevice *dev = [AVCaptureDevice
	    defaultDeviceWithDeviceType:AVCaptureDeviceTypeBuiltInWideAngleCamera
	    mediaType:AVMediaTypeVideo position:AVCaptureDevicePositionFront];
	if (dev == nil) {
		AVCaptureDeviceDiscoverySession *ds = [AVCaptureDeviceDiscoverySession
		    discoverySessionWithDeviceTypes:@[AVCaptureDeviceTypeBuiltInWideAngleCamera]
		    mediaType:AVMediaTypeVideo position:AVCaptureDevicePositionFront];
		dev = ds.devices.firstObject;
	}
	if (dev == nil) {
		wf_log("no front camera device");
		if (errOut) {
			*errOut = [NSError errorWithDomain:@"waffle_faced" code:11 userInfo:@{
				NSLocalizedDescriptionKey: @"front camera not found" }];
		}
		return NO;
	}
	NSError *err = nil;
	AVCaptureDeviceInput *input = [AVCaptureDeviceInput deviceInputWithDevice:dev error:&err];
	if (input == nil) {
		wf_log("front camera input failed: %s", err ? err.localizedDescription.UTF8String : "unknown");
		if (errOut) {
			*errOut = err;
		}
		return NO;
	}
	AVCaptureSession *session = [[AVCaptureSession alloc] init];
	if ([session canSetSessionPreset:AVCaptureSessionPreset1280x720]) {
		session.sessionPreset = AVCaptureSessionPreset1280x720;
	} else {
		session.sessionPreset = AVCaptureSessionPresetMedium;
	}
	if (![session canAddInput:input]) {
		wf_log("cannot add front camera input");
		return NO;
	}
	[session addInput:input];
	AVCaptureVideoDataOutput *output = [[AVCaptureVideoDataOutput alloc] init];
	output.alwaysDiscardsLateVideoFrames = YES;
	output.videoSettings = @{
		(__bridge NSString *)kCVPixelBufferPixelFormatTypeKey : @(kCVPixelFormatType_32BGRA)
	};
	if (![session canAddOutput:output]) {
		wf_log("cannot add video data output");
		return NO;
	}
	[session addOutput:output];
	[session beginConfiguration];
	AVCaptureConnection *conn = [output connectionWithMediaType:AVMediaTypeVideo];
	if (conn != nil) {
		/* The IMX615 streams landscape; rotate to portrait for the lock screen. */
		if ([conn isVideoRotationAngleSupported:90.0]) {
			conn.videoRotationAngle = 90.0;
		}
		if (conn.isVideoMirroringSupported) {
			conn.videoMirrored = YES;
		}
	}
	[session commitConfiguration];
	[output setSampleBufferDelegate:self queue:_queue];
	[session startRunning];
	if (!session.isRunning) {
		wf_log("front camera session did not start");
		[output setSampleBufferDelegate:nil queue:NULL];
		if (errOut) {
			*errOut = [NSError errorWithDomain:@"waffle_faced" code:12 userInfo:@{
				NSLocalizedDescriptionKey: @"capture session did not start" }];
		}
		return NO;
	}
	_session = session;
	_output = output;
	pthread_mutex_lock(&_mu);
	_lastSeq = _seq;
	_running = YES;
	pthread_mutex_unlock(&_mu);
	return YES;
}

- (void)stop
{
	if (_session == nil) {
		return;
	}
	pthread_mutex_lock(&_mu);
	_running = NO;
	pthread_cond_broadcast(&_cv);
	pthread_mutex_unlock(&_mu);
	[_session stopRunning];
	[_output setSampleBufferDelegate:nil queue:NULL];
	_session = nil;
	_output = nil;
	dispatch_sync(_queue, ^{
		pthread_mutex_lock(&self->_mu);
		if (self->_latest != NULL) {
			CVPixelBufferRelease(self->_latest);
			self->_latest = NULL;
		}
		pthread_mutex_unlock(&self->_mu);
	});
}

- (BOOL)isRunning
{
	return _running;
}

- (void)captureOutput:(AVCaptureOutput *)output
    didOutputSampleBuffer:(CMSampleBufferRef)sampleBuffer
    fromConnection:(AVCaptureConnection *)connection
{
	(void)output;
	(void)connection;
	CVPixelBufferRef pb = CMSampleBufferGetImageBuffer(sampleBuffer);
	if (pb == NULL) {
		return;
	}
	CVPixelBufferRetain(pb);
	pthread_mutex_lock(&_mu);
	if (_latest != NULL) {
		CVPixelBufferRelease(_latest);
	}
	_latest = pb;
	_seq++;
	pthread_cond_broadcast(&_cv);
	pthread_mutex_unlock(&_mu);
}

- (BOOL)grabPixelBuffer:(CVPixelBufferRef *)out timeoutMs:(int)timeoutMs
{
	if (out == NULL) {
		return NO;
	}
	*out = NULL;
	pthread_mutex_lock(&_mu);
	struct timespec ts;
	clock_gettime(CLOCK_REALTIME, &ts);
	ts.tv_sec += timeoutMs / 1000;
	ts.tv_nsec += (long)(timeoutMs % 1000) * 1000000L;
	if (ts.tv_nsec >= 1000000000L) {
		ts.tv_sec += 1;
		ts.tv_nsec -= 1000000000L;
	}
	while (_running && _seq == _lastSeq) {
		int rc = pthread_cond_timedwait(&_cv, &_mu, &ts);
		if (rc == ETIMEDOUT) {
			break;
		}
	}
	BOOL got = NO;
	if (_seq != _lastSeq && _latest != NULL) {
		CVPixelBufferRetain(_latest);
		*out = _latest;
		_lastSeq = _seq;
		got = YES;
	}
	pthread_mutex_unlock(&_mu);
	return got;
}

@end

#pragma mark - kernel gate glue

#ifdef WAFFLE_FACED_HOST_TEST
extern "C" int wf_hosttest_face_status(struct wfface_status *st);
extern "C" int wf_hosttest_face_match(uint32_t uid, bool for_unlock, struct wfface_match_req *out);
extern "C" int wf_hosttest_face_drop(void);
extern "C" int wf_hosttest_notify(const char *name);
#endif

static void
wf_post_unlock_notify(void)
{
#ifdef WAFFLE_FACED_HOST_TEST
	(void)wf_hosttest_notify(WFFACE_NOTIFY_UNLOCK);
#else
	notify_post(WFFACE_NOTIFY_UNLOCK);
#endif
}

static int
wf_face_status(struct wfface_status *st)
{
#ifdef WAFFLE_FACED_HOST_TEST
	return wf_hosttest_face_status(st);
#else
	int fd = open(WFFACE_KDEV_PATH, O_RDONLY | O_CLOEXEC);
	if (fd < 0) {
		return -1;
	}
	memset(st, 0, sizeof(*st));
	int rc = ioctl(fd, WFFACE_IOC_GET_STATUS, st);
	int saved = errno;
	close(fd);
	errno = saved;
	return rc;
#endif
}

static int
wf_face_match(uint32_t uid, bool for_unlock, struct wfface_match_req *out)
{
#ifdef WAFFLE_FACED_HOST_TEST
	return wf_hosttest_face_match(uid, for_unlock, out);
#else
	struct wfface_match_req req;
	memset(&req, 0, sizeof(req));
	req.uid = uid;
	req.for_unlock = for_unlock ? 1u : 0u;
	req.for_credential_set = 0u;
	req.acm_context_len = 0u;
	int fd = open(WFFACE_KDEV_PATH, O_RDONLY | O_CLOEXEC);
	if (fd < 0) {
		return -1;
	}
	int rc = ioctl(fd, WFFACE_IOC_MATCH, &req);
	int saved = errno;
	close(fd);
	if (out != NULL) {
		*out = req;
	}
	errno = saved;
	return rc;
#endif
}

static int
wf_face_drop(void)
{
#ifdef WAFFLE_FACED_HOST_TEST
	return wf_hosttest_face_drop();
#else
	int fd = open(WFFACE_KDEV_PATH, O_RDONLY | O_CLOEXEC);
	if (fd < 0) {
		return -1;
	}
	int rc = ioctl(fd, WFFACE_IOC_DROP_UNLOCK);
	int saved = errno;
	close(fd);
	errno = saved;
	return rc;
#endif
}

#pragma mark - enrollment

/* Removes uid-<uid>.bin if present (selftest cleanup / forget). */
static int
wf_remove_templates(uint32_t uid)
{
	int dirfd = wf_open_face_dir();
	if (dirfd < 0) {
		return -1;
	}
	char name[32];
	wf_template_name(uid, name);
	int rc = unlinkat(dirfd, name, 0);
	int saved = errno;
	if (rc == 0) {
		(void)fsync(dirfd);
	}
	close(dirfd);
	errno = saved;
	return rc;
}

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

/* Loads templates and honours an explicit threshold override. */
static NSArray<VNFeaturePrintObservation *> *
wf_templates_for(uint32_t uid, float threshold_override, float *out_threshold)
{
	float file_thr = 0.0f;
	uint32_t count = 0;
	NSArray<VNFeaturePrintObservation *> *prints = wf_load_templates(uid, &file_thr, &count, NULL);
	if (prints == nil) {
		return nil;
	}
	float thr = wfface_threshold_valid(threshold_override) ? threshold_override :
	    (wfface_threshold_valid(file_thr) ? file_thr : WFFACE_DEFAULT_THRESHOLD);
	*out_threshold = thr;
	return prints;
}

/* Inspects one frame and returns the distance against the templates.
 * Returns NO only when no frame-level answer exists (camera or Vision error). */
static BOOL
wf_inspect_frame(CVPixelBufferRef pb, NSArray<VNFeaturePrintObservation *> *templates,
    wf_face_info *info, float *out_best)
{
	VNFeaturePrintObservation *fp = wf_face_print_from_pixel_buffer(pb, info);
	if (fp == nil) {
		return YES;
	}
	float best = INFINITY;
	if (!wf_best_distance(fp, templates, &best)) {
		return NO;
	}
	*out_best = best;
	return YES;
}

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
