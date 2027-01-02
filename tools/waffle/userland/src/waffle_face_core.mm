// SPDX-License-Identifier: GPL-3.0-or-later
//
// waffle_face_core.mm - Shared OnePlus 12 (waffle) software Face ID core:
// front IMX615 AVFoundation capture, Vision face detection + feature print,
// secure template store under /private/var/waffle_anisetted/face/, and the
// /dev/annibale-face kernel gate wrappers.  Linked into both waffle_faced
// (CLI + lock-screen daemon) and the biometrickitd BKDM plugin
// (waffle_bkdm_pearl.m / libBKDM1.dylib).

#import <AVFoundation/AVFoundation.h>
#import <CoreMedia/CoreMedia.h>
#import <CoreVideo/CoreVideo.h>
#import <Foundation/Foundation.h>
#import <ImageIO/ImageIO.h>
#import <Vision/Vision.h>
#import <objc/message.h>

#include <dispatch/dispatch.h>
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
#include <time.h>
#include <unistd.h>

#include "waffle_faced_compat.h"
#include "waffle_face_core.h"

#pragma mark - logging and time

volatile sig_atomic_t g_stop_requested;

int64_t
wf_now_ms(void)
{
	struct timespec ts;
	clock_gettime(CLOCK_MONOTONIC, &ts);
	return (int64_t)ts.tv_sec * 1000 + (int64_t)(ts.tv_nsec / 1000000L);
}

void
wf_log(const char *fmt, ...) __attribute__((format(printf, 1, 2)));

void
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

void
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

int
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

void
wf_template_name(uint32_t uid, char out[32])
{
	snprintf(out, 32, "uid-%u.bin", uid);
}

int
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

uint8_t *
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
VNFeaturePrintObservation *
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
VNFeaturePrintObservation *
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

BOOL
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

BOOL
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

NSArray<VNFeaturePrintObservation *> *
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
	wf_log("camera auth status=%ld", (long)auth);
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
	wf_log("camera defaultFront=%p", dev);
	if (dev == nil) {
		AVCaptureDeviceDiscoverySession *ds = [AVCaptureDeviceDiscoverySession
		    discoverySessionWithDeviceTypes:@[AVCaptureDeviceTypeBuiltInWideAngleCamera]
		    mediaType:AVMediaTypeVideo position:AVCaptureDevicePositionFront];
		wf_log("camera discovery front count=%lu", (unsigned long)ds.devices.count);
		dev = ds.devices.firstObject;
	}
	if (dev == nil) {
		SEL legacySel = NSSelectorFromString(@"devicesWithMediaType:");
		typedef id (*LegacyDevicesFn)(id, SEL, id);
		id legacyRaw = ((LegacyDevicesFn)objc_msgSend)((id)[AVCaptureDevice class], legacySel, @"vide");
		NSArray<AVCaptureDevice *> *all = (NSArray<AVCaptureDevice *> *)legacyRaw;
		wf_log("camera legacy devices=%lu", (unsigned long)all.count);
		for (AVCaptureDevice *cand in all) {
			if (cand.position == AVCaptureDevicePositionFront) {
				dev = cand;
				break;
			}
		}
	}
	if (dev == nil) {
#if TARGET_OS_IPHONE
		NSArray<AVCaptureDeviceType> *anyTypes = @[
			AVCaptureDeviceTypeBuiltInWideAngleCamera,
			AVCaptureDeviceTypeBuiltInUltraWideCamera,
			AVCaptureDeviceTypeBuiltInTelephotoCamera,
		];
#else
		NSArray<AVCaptureDeviceType> *anyTypes = @[
			AVCaptureDeviceTypeBuiltInWideAngleCamera,
		];
#endif
		AVCaptureDeviceDiscoverySession *anyDs = [AVCaptureDeviceDiscoverySession
		    discoverySessionWithDeviceTypes:anyTypes
		    mediaType:AVMediaTypeVideo position:AVCaptureDevicePositionUnspecified];
		wf_log("camera discovery any count=%lu", (unsigned long)anyDs.devices.count);
		for (AVCaptureDevice *cand in anyDs.devices) {
			wf_log("camera any pos=%ld id=%s", (long)cand.position,
			    cand.uniqueID ? cand.uniqueID.UTF8String : "?");
			if (cand.position == AVCaptureDevicePositionFront && dev == nil) {
				dev = cand;
			}
		}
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
#if TARGET_OS_IPHONE
	if ([session respondsToSelector:@selector(isMultitaskingCameraAccessSupported)] &&
	    session.isMultitaskingCameraAccessSupported) {
		session.multitaskingCameraAccessEnabled = YES;
		wf_log("camera multitasking access enabled");
	}
#endif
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
	NSNotificationCenter *nc = [NSNotificationCenter defaultCenter];
	_errObs = [nc addObserverForName:AVCaptureSessionRuntimeErrorNotification
	    object:session queue:nil usingBlock:^(NSNotification *n) {
		NSError *se = n.userInfo[AVCaptureSessionErrorKey];
		wf_log("camera session runtime error: %s",
		    se ? se.description.UTF8String : "unknown");
	}];
#if TARGET_OS_IPHONE
	_intObs = [nc addObserverForName:AVCaptureSessionWasInterruptedNotification
	    object:session queue:nil usingBlock:^(NSNotification *n) {
		NSNumber *r = n.userInfo[AVCaptureSessionInterruptionReasonKey];
		wf_log("camera session interrupted reason=%ld", r ? (long)r.integerValue : -1L);
	}];
	_intEndObs = [nc addObserverForName:AVCaptureSessionInterruptionEndedNotification
	    object:session queue:nil usingBlock:^(NSNotification *n) {
		(void)n;
		wf_log("camera session interruption ended");
	}];
#endif
	[session startRunning];
	if (!session.isRunning) {
		wf_log("front camera session did not start");
		if (_errObs) { [nc removeObserver:_errObs]; _errObs = nil; }
		if (_intObs) { [nc removeObserver:_intObs]; _intObs = nil; }
		if (_intEndObs) { [nc removeObserver:_intEndObs]; _intEndObs = nil; }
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
	_seq = 0;
	_lastSeq = 0;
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
	uint64_t gotFrames = _seq;
	_running = NO;
	pthread_cond_broadcast(&_cv);
	pthread_mutex_unlock(&_mu);
	if (gotFrames == 0) {
		wf_log("camera stop: 0 frames received while running");
	}
	NSNotificationCenter *nc = [NSNotificationCenter defaultCenter];
	if (_errObs) { [nc removeObserver:_errObs]; _errObs = nil; }
	if (_intObs) { [nc removeObserver:_intObs]; _intObs = nil; }
	if (_intEndObs) { [nc removeObserver:_intEndObs]; _intEndObs = nil; }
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

- (uint64_t)framesReceived
{
	pthread_mutex_lock(&_mu);
	uint64_t n = _seq;
	pthread_mutex_unlock(&_mu);
	return n;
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

void
wf_post_unlock_notify(void)
{
#ifdef WAFFLE_FACED_HOST_TEST
	(void)wf_hosttest_notify(WFFACE_NOTIFY_UNLOCK);
#else
	notify_post(WFFACE_NOTIFY_UNLOCK);
#endif
}

int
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

int
wf_face_match_ext(uint32_t uid, bool for_unlock, bool for_credential_set,
    const uint8_t *acm_context, uint32_t acm_len, struct wfface_match_req *out)
{
	(void)for_credential_set;
	(void)acm_context;
	(void)acm_len;
#ifdef WAFFLE_FACED_HOST_TEST
	return wf_hosttest_face_match(uid, for_unlock, out);
#else
	struct wfface_match_req req;
	memset(&req, 0, sizeof(req));
	req.uid = uid;
	req.for_unlock = for_unlock ? 1u : 0u;
	req.for_credential_set = for_credential_set ? 1u : 0u;
	if (for_credential_set && acm_context != NULL && acm_len > 0u &&
	    acm_len <= WFFACE_MAX_ACM_CTX) {
		req.acm_context_len = acm_len;
		memcpy(req.acm_context, acm_context, acm_len);
	}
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

int
wf_face_match(uint32_t uid, bool for_unlock, struct wfface_match_req *out)
{
	return wf_face_match_ext(uid, for_unlock, false, NULL, 0u, out);
}

int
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

/* Removes uid-<uid>.bin if present (selftest cleanup / forget). */
int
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

/* Loads templates and honours an explicit threshold override. */
NSArray<VNFeaturePrintObservation *> *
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
BOOL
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

