// SPDX-License-Identifier: GPL-3.0-or-later
//
// waffle_face_core.mm - Shared OnePlus 12 (waffle) software Face ID core:
// front IMX615 AVFoundation capture, Vision face detection + feature print,
// secure template store under /private/var/waffle_anisetted/face/, and the
// /dev/annibale-face kernel gate wrappers.  Linked into both waffle_faced
// (CLI + lock-screen daemon) and the biometrickitd BKDM plugin
// (waffle_bkdm_pearl.m / libBKDM1.dylib).

#import <AVFoundation/AVFoundation.h>
#import <CoreImage/CoreImage.h>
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
#include "waffle_face_tap.h"
#include "waffle_face_embed.h"
#include "waffle_face_core.h"

#pragma mark - WFFacePrint (Apple ANFR faceprint + Vision SceneNet + pure-C fallback)

@implementation WFFacePrint

@synthesize kind = _kind;
@synthesize anfrRevision = _anfrRevision;

+ (BOOL)supportsSecureCoding
{
	return YES;
}

- (BOOL)isLocalEmbed
{
	return _kind == WFFacePrintKindLocalEmbed;
}

+ (instancetype)printWithAppleFaceVector:(const float *)vec
                                     dim:(uint32_t)dim
                                revision:(uint64_t)revision
{
	if (vec == NULL || dim < WFFACE_ANFR_MIN_DIM || dim > WFFACE_ANFR_MAX_DIM) {
		return nil;
	}
	uint8_t raw[WFFACE_ANFR_BLOB_HEADER + WFFACE_ANFR_MAX_DIM * sizeof(float) + 4u];
	size_t n = wfface_anfr_blob_encode(revision, vec, dim, raw, sizeof(raw));
	if (n == 0u) {
		return nil;
	}
	float decoded[WFFACE_ANFR_MAX_DIM];
	uint64_t decRev = 0u;
	uint32_t decDim = 0u;
	if (!wfface_anfr_blob_decode(raw, n, &decRev, decoded, WFFACE_ANFR_MAX_DIM, &decDim)) {
		return nil;
	}
	WFFacePrint *p = [[WFFacePrint alloc] init];
	if (p != nil) {
		p->_kind = WFFacePrintKindAppleFace;
		p->_anfrBlob = [NSData dataWithBytes:raw length:n];
		memcpy(p->_anfrVec, decoded, (size_t)decDim * sizeof(float));
		p->_anfrDim = decDim;
		p->_anfrRevision = decRev;
	}
	return p;
}

+ (instancetype)printWithVisionObservation:(VNFeaturePrintObservation *)obs
{
	if (obs == nil || obs.data.length == 0 || obs.elementCount == 0) {
		return nil;
	}
	WFFacePrint *p = [[WFFacePrint alloc] init];
	if (p != nil) {
		p->_kind = WFFacePrintKindVisionScene;
		p->_visionPrint = obs;
	}
	return p;
}

+ (instancetype)printWithLocalVector:(const float[WFFACE_EMBED_DIM])vec
{
	if (vec == NULL) {
		return nil;
	}
	uint8_t raw[WFFACE_EMBED_BLOB_SIZE];
	wfface_embed_blob_encode(vec, raw);
	float decoded[WFFACE_EMBED_DIM];
	if (!wfface_embed_blob_decode(raw, sizeof(raw), decoded)) {
		return nil;
	}
	WFFacePrint *p = [[WFFacePrint alloc] init];
	if (p != nil) {
		p->_kind = WFFacePrintKindLocalEmbed;
		p->_localBlob = [NSData dataWithBytes:raw length:sizeof(raw)];
		memcpy(p->_localVec, decoded, sizeof(decoded));
	}
	return p;
}

- (void)encodeWithCoder:(NSCoder *)coder
{
	if (_kind == WFFacePrintKindAppleFace && _anfrBlob != nil) {
		[coder encodeObject:_anfrBlob forKey:@"wfAnfrPrint"];
	} else if (_kind == WFFacePrintKindLocalEmbed && _localBlob != nil) {
		[coder encodeObject:_localBlob forKey:@"wfLocalEmbed"];
	} else if (_visionPrint != nil) {
		[coder encodeObject:_visionPrint forKey:@"wfVisionPrint"];
	}
}

- (instancetype)initWithCoder:(NSCoder *)coder
{
	self = [super init];
	if (self == nil) {
		return nil;
	}
	NSData *anfrBlob = [coder decodeObjectOfClass:[NSData class] forKey:@"wfAnfrPrint"];
	if (anfrBlob != nil) {
		uint64_t rev = 0u;
		uint32_t dim = 0u;
		if (!wfface_anfr_blob_decode((const uint8_t *)anfrBlob.bytes, anfrBlob.length,
		    &rev, _anfrVec, WFFACE_ANFR_MAX_DIM, &dim)) {
			return nil;
		}
		_anfrBlob = anfrBlob;
		_anfrDim = dim;
		_anfrRevision = rev;
		_kind = WFFacePrintKindAppleFace;
		return self;
	}
	NSData *blob = [coder decodeObjectOfClass:[NSData class] forKey:@"wfLocalEmbed"];
	if (blob != nil) {
		if (!wfface_embed_blob_decode((const uint8_t *)blob.bytes, blob.length, _localVec)) {
			return nil;
		}
		_localBlob = blob;
		_kind = WFFacePrintKindLocalEmbed;
		return self;
	}
	VNFeaturePrintObservation *vp = [coder decodeObjectOfClass:[VNFeaturePrintObservation class]
	    forKey:@"wfVisionPrint"];
	if (vp != nil && vp.data.length > 0 && vp.elementCount > 0) {
		_visionPrint = vp;
		_kind = WFFacePrintKindVisionScene;
		return self;
	}
	return nil;
}

- (BOOL)computeDistance:(float *)outDist
    toFeaturePrintObservation:(id)other
                        error:(NSError **)errOut
{
	if (outDist == NULL || other == nil) {
		if (errOut) {
			*errOut = [NSError errorWithDomain:@"waffle_faced" code:20 userInfo:@{
				NSLocalizedDescriptionKey: @"invalid distance arguments" }];
		}
		return NO;
	}
	if (_kind == WFFacePrintKindAppleFace) {
		if (![other isKindOfClass:[WFFacePrint class]]) {
			if (errOut) {
				*errOut = [NSError errorWithDomain:@"waffle_faced" code:21 userInfo:@{
					NSLocalizedDescriptionKey: @"incompatible face print representation" }];
			}
			return NO;
		}
		WFFacePrint *ow = (WFFacePrint *)other;
		if (ow->_kind != WFFacePrintKindAppleFace || ow->_anfrDim != _anfrDim ||
		    ow->_anfrRevision != _anfrRevision) {
			if (errOut) {
				*errOut = [NSError errorWithDomain:@"waffle_faced" code:21 userInfo:@{
					NSLocalizedDescriptionKey: @"incompatible ANFR faceprint kind/revision" }];
			}
			return NO;
		}
		*outDist = wfface_anfr_distance(_anfrVec, ow->_anfrVec, _anfrDim);
		return YES;
	}
	if (_kind == WFFacePrintKindLocalEmbed) {
		if (![other isKindOfClass:[WFFacePrint class]] ||
		    ((WFFacePrint *)other)->_kind != WFFacePrintKindLocalEmbed) {
			if (errOut) {
				*errOut = [NSError errorWithDomain:@"waffle_faced" code:21 userInfo:@{
					NSLocalizedDescriptionKey: @"incompatible face print representation" }];
			}
			return NO;
		}
		*outDist = wfface_embed_distance(_localVec, ((WFFacePrint *)other)->_localVec);
		return YES;
	}
	VNFeaturePrintObservation *otherVp = nil;
	if ([other isKindOfClass:[WFFacePrint class]]) {
		WFFacePrint *ow = (WFFacePrint *)other;
		if (ow->_kind != WFFacePrintKindVisionScene) {
			if (errOut) {
				*errOut = [NSError errorWithDomain:@"waffle_faced" code:21 userInfo:@{
					NSLocalizedDescriptionKey: @"incompatible face print representation" }];
			}
			return NO;
		}
		otherVp = ow->_visionPrint;
	} else if ([other isKindOfClass:[VNFeaturePrintObservation class]]) {
		otherVp = (VNFeaturePrintObservation *)other;
	}
	if (_visionPrint == nil || otherVp == nil) {
		if (errOut) {
			*errOut = [NSError errorWithDomain:@"waffle_faced" code:22 userInfo:@{
				NSLocalizedDescriptionKey: @"missing Vision feature print" }];
		}
		return NO;
	}
	return [_visionPrint computeDistance:outDist toFeaturePrintObservation:otherVp error:errOut];
}

@end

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

#pragma mark - Vision feature prints (pure CPU; never stall AnnibaleMetal GPU)

static CIContext *
wf_cpu_ci_context(void)
{
	static CIContext *ctx = nil;
	static dispatch_once_t once;
	dispatch_once(&once, ^{
		ctx = [CIContext contextWithOptions:@{
			kCIContextUseSoftwareRenderer: @YES,
		}];
	});
	return ctx;
}

static CIDetector *
wf_cpu_face_detector(void)
{
	static CIDetector *det = nil;
	static dispatch_once_t once;
	dispatch_once(&once, ^{
		CIContext *ctx = wf_cpu_ci_context();
		det = [CIDetector detectorOfType:CIDetectorTypeFace
		    context:ctx options:@{
			CIDetectorAccuracy: CIDetectorAccuracyLow,
			CIDetectorMinFeatureSize: @0.08,
		}];
	});
	return det;
}

static NSDictionary<VNImageOption, id> *
wf_vision_handler_options(void)
{
	CIContext *ctx = wf_cpu_ci_context();
	if (ctx != nil) {
		return @{ VNImageOptionCIContext: ctx };
	}
	return @{};
}

/* Pin every Vision request to MLCPUComputeDevice + usesCPUOnly so inference
 * runs natively on the ARM64 CPU (~40-100 ms) instead of saturating
 * AnnibaleMetal GPU with 2.6 s paced MPS commits. */
static void
wf_configure_cpu_request(VNRequest *req)
{
	if (req == nil) {
		return;
	}
	static uint32_t g_logged_cpu = 0u;
	unsigned boundStages = 0u;
	unsigned totalStages = 0u;
	if ([req respondsToSelector:@selector(supportedComputeStageDevicesAndReturnError:)] &&
	    [req respondsToSelector:@selector(setComputeDevice:forComputeStage:)]) {
		NSError *err = nil;
		NSDictionary *stages = [req supportedComputeStageDevicesAndReturnError:&err];
		Class cpuCls = NSClassFromString(@"MLCPUComputeDevice");
		if (stages != nil) {
			totalStages = (unsigned)stages.count;
			for (id stage in stages) {
				NSArray *devs = stages[stage];
				for (id dev in devs) {
					if ((cpuCls != Nil && [dev isKindOfClass:cpuCls]) ||
					    [[dev description] containsString:@"CPU"]) {
						[req setComputeDevice:dev forComputeStage:stage];
						boundStages++;
						break;
					}
				}
			}
		}
	}
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wdeprecated-declarations"
	req.usesCPUOnly = YES;
#pragma clang diagnostic pop
	if (__atomic_exchange_n(&g_logged_cpu, 1u, __ATOMIC_RELAXED) == 0u) {
		wf_log("vision: configured CPU compute device (bound=%u/%u usesCPUOnly=1 ciSoftware=%d)",
		    boundStages, totalStages, wf_cpu_ci_context() != nil ? 1 : 0);
	}
}

static uint32_t
wf_bgra_mean_luma(CVPixelBufferRef pb)
{
	if (pb == NULL || CVPixelBufferGetPixelFormatType(pb) != kCVPixelFormatType_32BGRA) {
		return 128u;
	}
	size_t w = CVPixelBufferGetWidth(pb);
	size_t h = CVPixelBufferGetHeight(pb);
	if (w < 16u || h < 16u) {
		return 128u;
	}
	if (CVPixelBufferLockBaseAddress(pb, kCVPixelBufferLock_ReadOnly) != kCVReturnSuccess) {
		return 128u;
	}
	const uint8_t *base = (const uint8_t *)CVPixelBufferGetBaseAddress(pb);
	size_t bpr = CVPixelBufferGetBytesPerRow(pb);
	uint64_t sum = 0;
	uint32_t cnt = 0;
	if (base != NULL && bpr >= w * 4u) {
		for (uint32_t sy = 0; sy < 12u; sy++) {
			size_t y = (size_t)(((uint64_t)(sy * 2u + 1u) * h) / 24u);
			const uint8_t *row = base + y * bpr;
			for (uint32_t sx = 0; sx < 16u; sx++) {
				size_t x = (size_t)(((uint64_t)(sx * 2u + 1u) * w) / 32u);
				const uint8_t *p = row + x * 4u;
				uint32_t luma = ((uint32_t)p[2] * 77u + (uint32_t)p[1] * 150u +
				    (uint32_t)p[0] * 29u) >> 8;
				sum += luma;
				cnt++;
			}
		}
	}
	CVPixelBufferUnlockBaseAddress(pb, kCVPixelBufferLock_ReadOnly);
	return cnt ? (uint32_t)(sum / cnt) : 128u;
}

/* Convert a CIFaceFeature pixel rect (unoriented bottom-left coords on w x h)
 * into Vision's oriented normalized [0,1]x[0,1] bottom-left coordinate space. */
static CGRect
wf_ci_rect_to_vision_bbox(CGRect r, size_t w, size_t h, CGImagePropertyOrientation orient)
{
	if (w == 0u || h == 0u || r.size.width <= 1.0 || r.size.height <= 1.0) {
		return CGRectZero;
	}
	double fw = (double)w;
	double fh = (double)h;
	double x = r.origin.x, y = r.origin.y, bw = r.size.width, bh = r.size.height;
	CGRect out;
	switch (orient) {
	case kCGImagePropertyOrientationDown:
		out = CGRectMake((fw - x - bw) / fw, (fh - y - bh) / fh, bw / fw, bh / fh);
		break;
	case kCGImagePropertyOrientationRight:
		out = CGRectMake(y / fh, (fw - x - bw) / fw, bh / fh, bw / fw);
		break;
	case kCGImagePropertyOrientationLeft:
		out = CGRectMake((fh - y - bh) / fh, x / fw, bh / fh, bw / fw);
		break;
	case kCGImagePropertyOrientationUp:
	default:
		out = CGRectMake(x / fw, y / fh, bw / fw, bh / fh);
		break;
	}
	if (out.origin.x < 0.0) out.origin.x = 0.0;
	if (out.origin.y < 0.0) out.origin.y = 0.0;
	if (CGRectGetMaxX(out) > 1.0) out.size.width = 1.0 - out.origin.x;
	if (CGRectGetMaxY(out) > 1.0) out.size.height = 1.0 - out.origin.y;
	return out;
}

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

static uint32_t g_vision_anfr_broken = 0u;
static uint32_t g_vision_fp_broken = 0u;
static uint32_t g_vision_lm_broken = 0u;

typedef enum {
	WF_BACKEND_AUTO = 0,       /* Apple ANFR faceprint -> SceneNet -> local embed */
	WF_BACKEND_SCENEPRINT = 1, /* SceneNet -> local embed */
	WF_BACKEND_LOCAL = 2,      /* pure-C local embed only */
} wf_backend_mode;

static wf_backend_mode
wf_selected_backend_mode(void)
{
	static int cached = -1;
	if (cached < 0) {
		const char *b = getenv("WAFFLE_FACE_BACKEND");
		if (b != NULL && b[0] != '\0') {
			if (strcmp(b, "local") == 0) {
				cached = (int)WF_BACKEND_LOCAL;
			} else if (strcmp(b, "sceneprint") == 0 || strcmp(b, "scene") == 0) {
				cached = (int)WF_BACKEND_SCENEPRINT;
			} else {
				cached = (int)WF_BACKEND_AUTO;
			}
		} else {
			const char *v = getenv("WAFFLE_FACE_FORCE_LOCAL_EMBED");
			cached = (v != NULL && v[0] != '\0' && strcmp(v, "0") != 0) ?
			    (int)WF_BACKEND_LOCAL : (int)WF_BACKEND_AUTO;
		}
	}
	return (wf_backend_mode)cached;
}

/* Try Apple's native CPU-pinned VNCreateFaceprintRequest (ANFRv4_MD2 / v3)
 * backed by VisionCore/facerec_fp4.0_fa1.4_md2_2_fp16.espresso.weights_nonane
 * (or Vision/facerec_fp3.1.3b_fa1.3.espresso.weights_nonane) when staged in
 * /private/var/annibale-weights.  Uses NSClassFromString so no extra private
 * framework linkage is needed. */
static WFFacePrint *
wf_try_apple_faceprint(VNImageRequestHandler *handler, VNFaceObservation *faceObs, CGRect roiBox)
{
	if (handler == nil || __atomic_load_n(&g_vision_anfr_broken, __ATOMIC_RELAXED) != 0u) {
		return nil;
	}
	Class reqCls = NSClassFromString(@"VNCreateFaceprintRequest");
	if (reqCls == Nil) {
		__atomic_store_n(&g_vision_anfr_broken, 1u, __ATOMIC_RELAXED);
		return nil;
	}
	static uint32_t g_anfr_logged = 0u;
	/* Try default revision (ANFRv4_MD2 = 3737841669), then rev 3 (ANFRv3) if unavailable. */
	const NSUInteger revs[2] = { 0u, 3u };
	NSError *lastErr = nil;
	for (unsigned i = 0u; i < 2u; i++) {
		VNImageBasedRequest *req = [[reqCls alloc] init];
		if (req == nil) {
			break;
		}
		if (revs[i] != 0u) {
			req.revision = revs[i];
		}
		wf_configure_cpu_request(req);
		if (faceObs != nil && [req respondsToSelector:@selector(setInputFaceObservations:)]) {
			((void (*)(id, SEL, id))objc_msgSend)(req, @selector(setInputFaceObservations:),
			    @[faceObs]);
		} else {
			req.regionOfInterest = wf_expand_roi(roiBox);
		}
		NSError *err = nil;
		if (![handler performRequests:@[req] error:&err]) {
			lastErr = err;
			continue;
		}
		VNFaceObservation *fobs = req.results.firstObject;
		id fp = (fobs != nil && [fobs respondsToSelector:@selector(faceprint)]) ?
		    [fobs valueForKey:@"faceprint"] : nil;
		if (fp == nil) {
			continue;
		}
		NSData *desc = [fp valueForKey:@"descriptorData"];
		if (![desc isKindOfClass:[NSData class]] || desc.length < WFFACE_ANFR_MIN_DIM * sizeof(float) ||
		    (desc.length % sizeof(float)) != 0u) {
			continue;
		}
		uint32_t dim = (uint32_t)(desc.length / sizeof(float));
		uint64_t rev = [fp respondsToSelector:@selector(requestRevision)] ?
		    (uint64_t)((NSUInteger (*)(id, SEL))objc_msgSend)(fp, @selector(requestRevision)) :
		    (uint64_t)req.revision;
		WFFacePrint *res = [WFFacePrint printWithAppleFaceVector:(const float *)desc.bytes
		    dim:dim revision:rev];
		if (res != nil) {
			if (__atomic_exchange_n(&g_anfr_logged, 1u, __ATOMIC_RELAXED) == 0u) {
				wf_log("vision: Apple VNCreateFaceprintRequest active (rev=%llu dim=%u)",
				    (unsigned long long)rev, dim);
			}
			return res;
		}
	}
	if (lastErr != nil) {
		if (__atomic_exchange_n(&g_vision_anfr_broken, 1u, __ATOMIC_RELAXED) == 0u) {
			wf_log("vision: VNCreateFaceprintRequest unavailable (%s); falling back",
			    lastErr.localizedDescription.UTF8String);
		}
	}
	return nil;
}

/* Rotate cardinal EXIF orientation (1/6/3/8) by cwSteps * 90 deg clockwise. */
static CGImagePropertyOrientation
wf_exif_rotate_cw(CGImagePropertyOrientation ori, int cwSteps)
{
	static const CGImagePropertyOrientation ring[4] = {
		kCGImagePropertyOrientationUp,
		kCGImagePropertyOrientationRight,
		kCGImagePropertyOrientationDown,
		kCGImagePropertyOrientationLeft,
	};
	int idx = 0;
	for (int i = 0; i < 4; i++) {
		if (ring[i] == ori) {
			idx = i;
			break;
		}
	}
	return ring[(idx + (cwSteps & 3)) & 3];
}

/* Given VNFaceObservation.roll (radians) in probeOrient space, return the
 * cardinal EXIF orientation that makes the face upright (|roll| <= pi/4). */
static CGImagePropertyOrientation
wf_canon_orient_from_roll(CGImagePropertyOrientation probeOrient, double rollRad)
{
	const double q = 0.7853981633974483; /* pi/4 */
	if (fabs(rollRad) <= q) {
		return probeOrient;
	}
	if (fabs(rollRad) >= 3.0 * q) {
		return wf_exif_rotate_cw(probeOrient, 2);
	}
	return wf_exif_rotate_cw(probeOrient, rollRad > 0.0 ? 1 : 3);
}

static void
wf_region_center_norm(VNFaceLandmarkRegion2D *reg, CGRect bb,
    float out[2], uint32_t *mask, uint32_t bit)
{
	if (reg == nil || reg.pointCount == 0u) {
		return;
	}
	const CGPoint *pts = reg.normalizedPoints;
	if (pts == NULL) {
		return;
	}
	double sx = 0.0, sy = 0.0;
	for (NSUInteger i = 0; i < reg.pointCount; i++) {
		sx += pts[i].x;
		sy += pts[i].y;
	}
	double lx = sx / (double)reg.pointCount;
	double ly = sy / (double)reg.pointCount;
	out[0] = (float)(bb.origin.x + lx * bb.size.width);
	out[1] = (float)(1.0 - (bb.origin.y + ly * bb.size.height));
	*mask |= bit;
}

/* Refine facial landmarks on an already-detected face using CPU-backed Rev 2
 * (landmarkRefinerAndPupil_v2.bin on stock iOS 26 23G90). */
static bool
wf_extract_landmarks_rev2(VNImageRequestHandler *handler, VNFaceObservation *face,
    struct wfface_landmarks_norm *outLm)
{
	memset(outLm, 0, sizeof(*outLm));
	if (handler == nil || face == nil ||
	    __atomic_load_n(&g_vision_lm_broken, __ATOMIC_RELAXED) != 0u) {
		return false;
	}
	VNDetectFaceLandmarksRequest *lmReq = [[VNDetectFaceLandmarksRequest alloc] init];
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wdeprecated-declarations"
	lmReq.revision = VNDetectFaceLandmarksRequestRevision2;
#pragma clang diagnostic pop
	lmReq.inputFaceObservations = @[face];
	wf_configure_cpu_request(lmReq);
	NSError *err = nil;
	if (![handler performRequests:@[lmReq] error:&err]) {
		if (__atomic_exchange_n(&g_vision_lm_broken, 1u, __ATOMIC_RELAXED) == 0u) {
			wf_log("vision: landmarks rev2 failed (%s); using bbox-only local alignment",
			    err ? err.localizedDescription.UTF8String : "unknown");
		}
		return false;
	}
	VNFaceObservation *lf = lmReq.results.firstObject;
	VNFaceLandmarks2D *lms = lf.landmarks;
	if (lms == nil) {
		return false;
	}
	CGRect bb = lf.boundingBox;
	wf_region_center_norm(lms.leftEye, bb, outLm->left_eye, &outLm->mask, WFFACE_LM_LEFT_EYE);
	wf_region_center_norm(lms.rightEye, bb, outLm->right_eye, &outLm->mask, WFFACE_LM_RIGHT_EYE);
	wf_region_center_norm(lms.nose, bb, outLm->nose, &outLm->mask, WFFACE_LM_NOSE);
	wf_region_center_norm(lms.noseCrest, bb, outLm->nose_crest, &outLm->mask, WFFACE_LM_NOSE_CREST);
	wf_region_center_norm(lms.outerLips, bb, outLm->outer_lips, &outLm->mask, WFFACE_LM_OUTER_LIPS);
	wf_region_center_norm(lms.innerLips, bb, outLm->inner_lips, &outLm->mask, WFFACE_LM_INNER_LIPS);
	wf_region_center_norm(lms.leftEyebrow, bb, outLm->left_brow, &outLm->mask, WFFACE_LM_LEFT_BROW);
	wf_region_center_norm(lms.rightEyebrow, bb, outLm->right_brow, &outLm->mask, WFFACE_LM_RIGHT_BROW);
	wf_region_center_norm(lms.faceContour, bb, outLm->contour, &outLm->mask, WFFACE_LM_CONTOUR);
	return (outLm->mask & (WFFACE_LM_LEFT_EYE | WFFACE_LM_RIGHT_EYE)) ==
	    (WFFACE_LM_LEFT_EYE | WFFACE_LM_RIGHT_EYE);
}

static WFFacePrint *
wf_local_print_from_bgra(const uint8_t *base, size_t bpr, uint32_t w, uint32_t h,
    CGImagePropertyOrientation orient, CGRect faceBox, const struct wfface_landmarks_norm *lm)
{
	float vec[WFFACE_EMBED_DIM];
	if (!wfface_embed_from_bgra(base, bpr, w, h, (uint32_t)orient,
	    (float)faceBox.origin.x, (float)faceBox.origin.y,
	    (float)faceBox.size.width, (float)faceBox.size.height, lm, vec)) {
		return nil;
	}
	return [WFFacePrint printWithLocalVector:vec];
}

static WFFacePrint *
wf_local_print_from_pb(CVPixelBufferRef pb, CGImagePropertyOrientation orient,
    CGRect faceBox, const struct wfface_landmarks_norm *lm)
{
	if (pb == NULL || CVPixelBufferGetPixelFormatType(pb) != kCVPixelFormatType_32BGRA) {
		return nil;
	}
	if (CVPixelBufferLockBaseAddress(pb, kCVPixelBufferLock_ReadOnly) != kCVReturnSuccess) {
		return nil;
	}
	const uint8_t *base = (const uint8_t *)CVPixelBufferGetBaseAddress(pb);
	size_t bpr = CVPixelBufferGetBytesPerRow(pb);
	uint32_t w = (uint32_t)CVPixelBufferGetWidth(pb);
	uint32_t h = (uint32_t)CVPixelBufferGetHeight(pb);
	WFFacePrint *fp = wf_local_print_from_bgra(base, bpr, w, h, orient, faceBox, lm);
	CVPixelBufferUnlockBaseAddress(pb, kCVPixelBufferLock_ReadOnly);
	return fp;
}

static WFFacePrint *
wf_local_print_from_cgimage(CGImageRef img, CGRect faceBox, const struct wfface_landmarks_norm *lm)
{
	if (img == NULL) {
		return nil;
	}
	uint32_t w = (uint32_t)CGImageGetWidth(img);
	uint32_t h = (uint32_t)CGImageGetHeight(img);
	if (w < 16u || h < 16u || w > 8192u || h > 8192u) {
		return nil;
	}
	size_t bpr = (size_t)w * 4u;
	uint8_t *buf = (uint8_t *)calloc((size_t)h, bpr);
	if (buf == NULL) {
		return nil;
	}
	CGColorSpaceRef cs = CGColorSpaceCreateDeviceRGB();
	CGContextRef ctx = CGBitmapContextCreate(buf, w, h, 8, bpr, cs,
	    kCGImageAlphaPremultipliedFirst | kCGBitmapByteOrder32Little);
	CGColorSpaceRelease(cs);
	WFFacePrint *fp = nil;
	if (ctx != NULL) {
		CGContextDrawImage(ctx, CGRectMake(0, 0, w, h), img);
		CGContextRelease(ctx);
		fp = wf_local_print_from_bgra(buf, bpr, w, h, kCGImagePropertyOrientationUp, faceBox, lm);
	}
	free(buf);
	return fp;
}

/* Runs CPU-only face detection and feature print extraction on already-built
 * handlers.  Falls back transparently to the pure-C landmark-aligned local
 * embedding (waffle_face_embed.h) when VNGenerateImageFeaturePrintRequest's
 * Espresso network is unavailable (stock iOS 26 23G90 H18-only .hwx). */
static WFFacePrint *
wf_face_print_from_handlers_ex(VNImageRequestHandler *detHandler, VNImageRequestHandler *fpHandler,
    CVPixelBufferRef srcPb, CGImageRef srcImg, CGImagePropertyOrientation orient,
    CGRect fallbackBox, bool fallbackMulti, wf_face_info *info,
    double *outRollRad, bool *outHaveRoll, uint32_t *outLmMask)
{
	WFFacePrint *result = nil;
	memset(info, 0, sizeof(*info));
	if (outRollRad) *outRollRad = 0.0;
	if (outHaveRoll) *outHaveRoll = false;
	if (outLmMask) *outLmMask = 0u;
	@autoreleasepool {
		VNDetectFaceRectanglesRequest *det = [[VNDetectFaceRectanglesRequest alloc] init];
		wf_configure_cpu_request(det);
		NSError *err = nil;
		bool haveFace = false;
		VNFaceObservation *bestObs = nil;
		CGRect faceBox = CGRectZero;
		CGFloat bestArea = 0.0;
		bool multi = false;
		if (![detHandler performRequests:@[det] error:&err]) {
			wf_log("face detection failed: %s", err ? err.localizedDescription.UTF8String : "unknown");
		} else {
			int usableCount = 0;
			for (VNFaceObservation *f in det.results) {
				CGRect bb = f.boundingBox;
				CGFloat area = bb.size.width * bb.size.height;
				if (area >= (CGFloat)WFFACE_MIN_FACE_AREA_FRAC) {
					usableCount++;
					if (area > bestArea) {
						bestArea = area;
						bestObs = f;
					}
				}
			}
			if (bestObs != nil) {
				haveFace = true;
				faceBox = bestObs.boundingBox;
				multi = usableCount > 1;
				if (bestObs.roll != nil) {
					if (outRollRad) *outRollRad = bestObs.roll.doubleValue;
					if (outHaveRoll) *outHaveRoll = true;
					info->roll_rad = (float)bestObs.roll.doubleValue;
				}
				if (bestObs.yaw != nil) {
					info->yaw_rad = (float)bestObs.yaw.doubleValue;
					info->has_pose = true;
				}
				if ([bestObs respondsToSelector:@selector(pitch)] && bestObs.pitch != nil) {
					info->pitch_rad = (float)bestObs.pitch.doubleValue;
					info->has_pose = true;
				}
			}
		}
		if (!haveFace && fallbackBox.size.width > 0.02 && fallbackBox.size.height > 0.02) {
			CGFloat fbArea = fallbackBox.size.width * fallbackBox.size.height;
			if (fbArea >= (CGFloat)WFFACE_MIN_FACE_AREA_FRAC) {
				haveFace = true;
				faceBox = fallbackBox;
				bestArea = fbArea;
				multi = fallbackMulti;
			}
		}
		if (haveFace) {
			info->ok = true;
			info->multiple_faces = multi;
			info->area_frac = (float)bestArea;
			info->bbox = faceBox;
			CGFloat cx = faceBox.origin.x + faceBox.size.width / 2.0;
			CGFloat cy = faceBox.origin.y + faceBox.size.height / 2.0;
			info->usable = !info->multiple_faces &&
			    bestArea >= (CGFloat)WFFACE_MIN_FACE_AREA_FRAC && cx > 0.08 && cx < 0.92 &&
			    cy > 0.04 && cy < 0.99;

			/* If caller wants roll canonicalization before extracting an embedding,
			 * skip embedding work when the face is rotated > 45 deg. */
			if (outHaveRoll != NULL && *outHaveRoll && fabs(*outRollRad) > 0.7853981633974483) {
				return nil;
			}

			wf_backend_mode mode = wf_selected_backend_mode();
			if (mode == WF_BACKEND_AUTO) {
				result = wf_try_apple_faceprint(fpHandler, bestObs, faceBox);
			}

			bool tryVisionFp = (result == nil) && (mode != WF_BACKEND_LOCAL) &&
			    __atomic_load_n(&g_vision_fp_broken, __ATOMIC_RELAXED) == 0u;
			if (tryVisionFp) {
				VNGenerateImageFeaturePrintRequest *fpReq =
				    [[VNGenerateImageFeaturePrintRequest alloc] init];
				wf_configure_cpu_request(fpReq);
				fpReq.imageCropAndScaleOption = VNImageCropAndScaleOptionScaleFill;
				fpReq.regionOfInterest = wf_expand_roi(faceBox);
				err = nil;
				if (![fpHandler performRequests:@[fpReq] error:&err]) {
					if (__atomic_exchange_n(&g_vision_fp_broken, 1u, __ATOMIC_RELAXED) == 0u) {
						wf_log("feature print unavailable (%s); switching to pure-C local face embedding",
						    err ? err.localizedDescription.UTF8String : "unknown");
					}
				} else {
					VNFeaturePrintObservation *fp = fpReq.results.firstObject;
					if (fp != nil && fp.data.length > 0 && fp.elementCount > 0) {
						result = [WFFacePrint printWithVisionObservation:fp];
					}
				}
			}

			if (result == nil) {
				struct wfface_landmarks_norm lm;
				bool haveLm = wf_extract_landmarks_rev2(detHandler, bestObs, &lm);
				if (outLmMask) *outLmMask = lm.mask;
				if (srcPb != NULL) {
					result = wf_local_print_from_pb(srcPb, orient, faceBox, haveLm ? &lm : NULL);
				} else if (srcImg != NULL) {
					result = wf_local_print_from_cgimage(srcImg, faceBox, haveLm ? &lm : NULL);
				}
			}
		}
	}
	return result;
}

static WFFacePrint *
wf_face_print_from_handlers(VNImageRequestHandler *detHandler, VNImageRequestHandler *fpHandler,
    CGImageRef srcImg, wf_face_info *info)
{
	return wf_face_print_from_handlers_ex(detHandler, fpHandler, NULL, srcImg,
	    kCGImagePropertyOrientationUp, CGRectZero, false, info, NULL, NULL, NULL);
}

/* Detects the largest face in a pixel buffer and computes its face print.
 * Runs CPU-pinned Vision directly at the cached upright EXIF orientation
 * (canonicalizing once via VNFaceObservation.roll when rotated > 45 deg),
 * with pure-CPU software CIDetector as a fallback when no face is found. */
WFFacePrint *
wf_face_print_from_pixel_buffer(CVPixelBufferRef pb, wf_face_info *info)
{
	static uint32_t g_last_orient = (uint32_t)kCGImagePropertyOrientationRight;
	static uint32_t g_logged_orient = 0u;
	static uint32_t g_eval_count = 0u;
	memset(info, 0, sizeof(*info));
	if (pb == NULL) {
		return nil;
	}
	int64_t t0 = wf_now_ms();
	uint32_t evalNo = __atomic_fetch_add(&g_eval_count, 1u, __ATOMIC_RELAXED) + 1u;
	size_t w = CVPixelBufferGetWidth(pb);
	size_t h = CVPixelBufferGetHeight(pb);
	uint32_t luma = wf_bgra_mean_luma(pb);
	if (luma < 3u) {
		if (evalNo <= 6u || (evalNo % 25u) == 0u) {
			wf_log("vision: eval#%u skipped dark frame luma=%u (%zux%zu)", evalNo, luma, w, h);
		}
		return nil;
	}

	CGImagePropertyOrientation probeOrient =
	    (CGImagePropertyOrientation)__atomic_load_n(&g_last_orient, __ATOMIC_RELAXED);
	if (probeOrient != kCGImagePropertyOrientationUp &&
	    probeOrient != kCGImagePropertyOrientationDown &&
	    probeOrient != kCGImagePropertyOrientationLeft &&
	    probeOrient != kCGImagePropertyOrientationRight) {
		probeOrient = kCGImagePropertyOrientationRight;
	}

	NSDictionary<VNImageOption, id> *hopts = wf_vision_handler_options();
	VNImageRequestHandler *detHandler = [[VNImageRequestHandler alloc]
	    initWithCVPixelBuffer:pb orientation:probeOrient options:hopts];
	VNImageRequestHandler *fpHandler = [[VNImageRequestHandler alloc]
	    initWithCVPixelBuffer:pb orientation:probeOrient options:hopts];
	wf_face_info candInfo;
	double rollRad = 0.0;
	bool haveRoll = false;
	uint32_t lmMask = 0u;
	WFFacePrint *fp = wf_face_print_from_handlers_ex(detHandler, fpHandler, pb, NULL,
	    probeOrient, CGRectZero, false, &candInfo, &rollRad, &haveRoll, &lmMask);

	/* If Vision detected a face rotated > 45 deg, snap immediately to the
	 * canonical upright EXIF orientation and cache it for all later frames. */
	if (candInfo.ok && haveRoll && fabs(rollRad) > 0.7853981633974483) {
		CGImagePropertyOrientation canon = wf_canon_orient_from_roll(probeOrient, rollRad);
		if (canon != probeOrient) {
			probeOrient = canon;
			detHandler = [[VNImageRequestHandler alloc]
			    initWithCVPixelBuffer:pb orientation:probeOrient options:hopts];
			fpHandler = [[VNImageRequestHandler alloc]
			    initWithCVPixelBuffer:pb orientation:probeOrient options:hopts];
			fp = wf_face_print_from_handlers_ex(detHandler, fpHandler, pb, NULL,
			    probeOrient, CGRectZero, false, &candInfo, NULL, NULL, &lmMask);
		}
	}

	/* Fallback: if Vision saw no face, run software CIDetector across all 4
	 * cardinal EXIF orientations in case of low-light / extreme angle. */
	CGImagePropertyOrientation ciHitOrient = (CGImagePropertyOrientation)0;
	if (!candInfo.ok) {
		CIDetector *ciDet = wf_cpu_face_detector();
		if (ciDet != nil) {
			@autoreleasepool {
				CIImage *ciImg = [CIImage imageWithCVPixelBuffer:pb];
				if (ciImg != nil) {
					static const CGImagePropertyOrientation all[4] = {
						kCGImagePropertyOrientationRight,
						kCGImagePropertyOrientationLeft,
						kCGImagePropertyOrientationUp,
						kCGImagePropertyOrientationDown,
					};
					for (unsigned i = 0u; i < 4u; i++) {
						NSArray<CIFeature *> *fs = [ciDet featuresInImage:ciImg
						    options:@{ CIDetectorImageOrientation: @((int)all[i]) }];
						if (fs.count == 0u) {
							continue;
						}
						CGRect bestRaw = CGRectZero;
						double bestPxArea = 0.0;
						unsigned validCnt = 0u;
						double frameArea = (double)w * (double)h;
						for (CIFeature *feat in fs) {
							CGRect b = feat.bounds;
							double a = b.size.width * b.size.height;
							if (frameArea > 0.0 && (a / frameArea) >= (double)WFFACE_MIN_FACE_AREA_FRAC) {
								validCnt++;
								if (a > bestPxArea) {
									bestPxArea = a;
									bestRaw = b;
								}
							}
						}
						if (validCnt > 0u) {
							ciHitOrient = all[i];
							CGRect fbBox = wf_ci_rect_to_vision_bbox(bestRaw, w, h, ciHitOrient);
							probeOrient = ciHitOrient;
							detHandler = [[VNImageRequestHandler alloc]
							    initWithCVPixelBuffer:pb orientation:probeOrient options:hopts];
							fpHandler = [[VNImageRequestHandler alloc]
							    initWithCVPixelBuffer:pb orientation:probeOrient options:hopts];
							fp = wf_face_print_from_handlers_ex(detHandler, fpHandler, pb, NULL,
							    probeOrient, fbBox, validCnt > 1u, &candInfo, NULL, NULL, &lmMask);
							break;
						}
					}
				}
			}
		}
	}

	int64_t elapsedMs = wf_now_ms() - t0;
	if (candInfo.ok) {
		*info = candInfo;
		__atomic_store_n(&g_last_orient, (uint32_t)probeOrient, __ATOMIC_RELAXED);
		uint32_t prev = __atomic_exchange_n(&g_logged_orient, (uint32_t)probeOrient,
		    __ATOMIC_RELAXED);
		if (prev != (uint32_t)probeOrient || evalNo <= 6u) {
			wf_log("vision: eval#%u ms=%lld luma=%u ci=%u orient=%u usable=%d area=%.3f kind=%d yaw=%.2f pitch=%.2f lm=0x%x (%zux%zu)",
			    evalNo, (long long)elapsedMs, luma, (unsigned)ciHitOrient,
			    (unsigned)probeOrient, candInfo.usable ? 1 : 0,
			    (double)candInfo.area_frac, fp != nil ? (int)fp.kind : -1,
			    (double)candInfo.yaw_rad, (double)candInfo.pitch_rad,
			    lmMask, w, h);
		}
		return fp;
	}
	if (evalNo <= 6u || (evalNo % 20u) == 0u) {
		wf_log("vision: eval#%u ms=%lld luma=%u ci=%u probe=%u no-face (%zux%zu)",
		    evalNo, (long long)elapsedMs, luma, (unsigned)ciHitOrient,
		    (unsigned)probeOrient, w, h);
	}
	return nil;
}

/* Same pipeline on a still image file (offline enrollment and the automated
 * selftest); uses ImageIO + CGImage, no camera. */
WFFacePrint *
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
	NSDictionary<VNImageOption, id> *hopts = wf_vision_handler_options();
	VNImageRequestHandler *detHandler = [[VNImageRequestHandler alloc] initWithCGImage:img options:hopts];
	VNImageRequestHandler *fpHandler = [[VNImageRequestHandler alloc] initWithCGImage:img options:hopts];
	WFFacePrint *result = wf_face_print_from_handlers(detHandler, fpHandler, img, info);
	CGImageRelease(img);
	return result;
}

float
wf_default_threshold_for_prints(NSArray<WFFacePrint *> *prints)
{
	WFFacePrint *first = prints.firstObject;
	if (first != nil) {
		if (first.kind == WFFacePrintKindAppleFace) {
			return WFFACE_ANFR_THRESHOLD;
		}
		if (first.kind == WFFacePrintKindLocalEmbed) {
			return WFFACE_EMBED_THRESHOLD;
		}
	}
	return WFFACE_DEFAULT_THRESHOLD;
}

BOOL
wf_best_distance(WFFacePrint *fp, NSArray<WFFacePrint *> *templates,
    float *out_best)
{
	if (fp == nil || templates.count == 0 || out_best == NULL) {
		return NO;
	}
	float best = INFINITY;
	for (WFFacePrint *t in templates) {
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
wf_save_templates(uint32_t uid, NSArray<WFFacePrint *> *prints,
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
	for (WFFacePrint *fp in prints) {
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

NSArray<WFFacePrint *> *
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
	NSMutableArray<WFFacePrint *> *prints =
	    [NSMutableArray arrayWithCapacity:hdr.count];
	NSSet<Class> *allowedClasses = [NSSet setWithObjects:[WFFacePrint class],
	    [VNFeaturePrintObservation class], [NSData class], nil];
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
		id obj = [NSKeyedUnarchiver unarchivedObjectOfClasses:allowedClasses
		    fromData:blob error:&err];
		if (obj == nil) {
			obj = [NSKeyedUnarchiver unarchivedObjectOfClass:[VNFeaturePrintObservation class]
			    fromData:blob error:&err];
		}
		WFFacePrint *fp = nil;
		if ([obj isKindOfClass:[WFFacePrint class]]) {
			fp = (WFFacePrint *)obj;
		} else if ([obj isKindOfClass:[VNFeaturePrintObservation class]]) {
			fp = [WFFacePrint printWithVisionObservation:(VNFeaturePrintObservation *)obj];
		}
		if (fp == nil) {
			wf_log("template %u unarchive failed: %s", i,
			    err ? err.localizedDescription.UTF8String : "wrong class");
			goto bad;
		}
		[prints addObject:fp];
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

#pragma mark - camera (dual-path direct IMX615 + preview tap, with AVFoundation fallback)

#if TARGET_OS_IPHONE && !defined(WAFFLE_FACED_HOST_TEST)
static int
wf_cam_open_direct(struct wftap_cam_profile *profOut, int *errOut)
{
	struct {
		struct wftap_cam_command command;
		uint8_t bytes[WFTAP_CAM_FRONT_PROFILE_BYTES];
	} packet;
	memset(&packet, 0, sizeof(packet));
	packet.command.command = WFTAP_CAM_CMD_PROFILE;
	packet.command.bytes = WFTAP_CAM_FRONT_PROFILE_BYTES;

	int device = open(WFTAP_CAM_DEVICE, O_RDWR | O_CLOEXEC);
	if (device < 0) {
		if (errOut) *errOut = errno;
		return -1;
	}
	struct wftap_cam_info info;
	memset(&info, 0, sizeof(info));
	if (ioctl(device, WFTAP_CAMIOC_G_INFO, &info) != 0 ||
	    (info.flags & WFTAP_CAM_INFO_FRONT_MODE4) == 0u) {
		if (errOut) *errOut = errno ? errno : ENOTSUP;
		close(device);
		return -1;
	}

	int source = open(WFTAP_CAM_FRONT_PROFILE_PATH, O_RDONLY | O_CLOEXEC);
	if (source < 0) {
		if (errOut) *errOut = errno;
		close(device);
		return -1;
	}
	struct stat st;
	if (fstat(source, &st) != 0 || st.st_size != (off_t)WFTAP_CAM_FRONT_PROFILE_BYTES) {
		if (errOut) *errOut = EINVAL;
		close(source);
		close(device);
		return -1;
	}
	size_t off = 0;
	while (off < WFTAP_CAM_FRONT_PROFILE_BYTES) {
		ssize_t n = read(source, packet.bytes + off, WFTAP_CAM_FRONT_PROFILE_BYTES - off);
		if (n < 0 && errno == EINTR) continue;
		if (n <= 0) {
			if (errOut) *errOut = (n < 0) ? errno : EIO;
			close(source);
			close(device);
			return -1;
		}
		off += (size_t)n;
	}
	close(source);

	struct wftap_cam_profile prof;
	memcpy(&prof, packet.bytes, sizeof(prof));
	if (memcmp(prof.magic, WFTAP_CAM_PROFILE_MAGIC, 8) != 0 ||
	    prof.bytes != WFTAP_CAM_FRONT_PROFILE_BYTES ||
	    prof.sensor != WFTAP_CAM_FRONT_SENSOR ||
	    prof.mode != WFTAP_CAM_FRONT_MODE ||
	    prof.width < 64u || prof.height < 64u || prof.stride < prof.width) {
		if (errOut) *errOut = EINVAL;
		close(device);
		return -1;
	}

	size_t pktLen = sizeof(packet.command) + WFTAP_CAM_FRONT_PROFILE_BYTES;
	ssize_t wr = write(device, &packet, pktLen);
	if (wr != (ssize_t)pktLen) {
		if (errOut) *errOut = (wr < 0) ? errno : EIO;
		close(device);
		return -1;
	}
	memset(&info, 0, sizeof(info));
	if (ioctl(device, WFTAP_CAMIOC_G_INFO, &info) != 0 ||
	    (info.flags & WFTAP_CAM_INFO_NATIVE_PROFILE) == 0u) {
		if (errOut) *errOut = EIO;
		close(device);
		return -1;
	}
	if (profOut != NULL) {
		*profOut = prof;
	}
	return device;
}

static CVPixelBufferRef
wf_make_bgra_pixel_buffer(const uint8_t *bgra, uint32_t width, uint32_t height)
{
	if (bgra == NULL || width == 0u || height == 0u) {
		return NULL;
	}
	CVPixelBufferRef pb = NULL;
	if (CVPixelBufferCreate(kCFAllocatorDefault, width, height,
	    kCVPixelFormatType_32BGRA, NULL, &pb) != kCVReturnSuccess || pb == NULL) {
		return NULL;
	}
	if (CVPixelBufferLockBaseAddress(pb, 0) != kCVReturnSuccess) {
		CVPixelBufferRelease(pb);
		return NULL;
	}
	uint8_t *dst = (uint8_t *)CVPixelBufferGetBaseAddress(pb);
	size_t dstBpr = CVPixelBufferGetBytesPerRow(pb);
	size_t srcBpr = (size_t)width * 4u;
	if (dst == NULL || dstBpr < srcBpr) {
		CVPixelBufferUnlockBaseAddress(pb, 0);
		CVPixelBufferRelease(pb);
		return NULL;
	}
	for (uint32_t y = 0; y < height; y++) {
		memcpy(dst + (size_t)y * dstBpr, bgra + (size_t)y * srcBpr, srcBpr);
	}
	CVPixelBufferUnlockBaseAddress(pb, 0);
	return pb;
}

static volatile int g_tap_req_users;

void
wf_touch_tap_request(void)
{
	int fd = open(WAFFLE_FACE_TAP_REQ_PATH, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0644);
	if (fd >= 0) {
		(void)fchmod(fd, 0644);
		(void)write(fd, "1\n", 2);
		close(fd);
	}
}
#else
static volatile int g_tap_req_users;

void
wf_touch_tap_request(void)
{
}
#endif /* TARGET_OS_IPHONE && !WAFFLE_FACED_HOST_TEST */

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

- (void)publishPixelBuffer:(CVPixelBufferRef)pb
{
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

#if TARGET_OS_IPHONE && !defined(WAFFLE_FACED_HOST_TEST)
- (BOOL)tryReadTapFrame:(uint64_t *)lastTapSeq
                 tapBuf:(uint8_t **)bufPtr
                 tapCap:(size_t *)capPtr
{
	int fd = open(WAFFLE_FACE_TAP_FRAME_PATH, O_RDONLY | O_NOFOLLOW | O_CLOEXEC);
	if (fd < 0) {
		return NO;
	}
	struct stat st;
	const size_t maxBytes = sizeof(struct waffle_face_tap_header) +
	    (size_t)WAFFLE_FACE_TAP_MAX_DIM * (size_t)WAFFLE_FACE_TAP_MAX_DIM * 4u;
	if (fstat(fd, &st) != 0 || !S_ISREG(st.st_mode) ||
	    st.st_size < (off_t)sizeof(struct waffle_face_tap_header) ||
	    (size_t)st.st_size > maxBytes) {
		close(fd);
		return NO;
	}
	size_t want = (size_t)st.st_size;
	if (*capPtr < want) {
		uint8_t *nb = (uint8_t *)realloc(*bufPtr, want);
		if (nb == NULL) {
			close(fd);
			return NO;
		}
		*bufPtr = nb;
		*capPtr = want;
	}
	size_t got = 0;
	while (got < want) {
		ssize_t n = read(fd, *bufPtr + got, want - got);
		if (n < 0 && errno == EINTR) continue;
		if (n <= 0) {
			close(fd);
			return NO;
		}
		got += (size_t)n;
	}
	close(fd);

	struct waffle_face_tap_header hdr;
	memcpy(&hdr, *bufPtr, sizeof(hdr));
	if (!wftap_header_valid(&hdr, got) ||
	    hdr.sensor != WAFFLE_FACE_TAP_SENSOR_FRONT ||
	    hdr.seq == 0u || hdr.seq == *lastTapSeq) {
		return NO;
	}
	int64_t now = wf_now_ms();
	if (now - (int64_t)hdr.mono_ms > 2500 || (int64_t)hdr.mono_ms > now + 500) {
		return NO;
	}
	CVPixelBufferRef pb = wf_make_bgra_pixel_buffer(*bufPtr + sizeof(hdr),
	    hdr.width, hdr.height);
	if (pb == NULL) {
		return NO;
	}
	*lastTapSeq = hdr.seq;
	[self publishPixelBuffer:pb];
	CVPixelBufferRelease(pb);
	return YES;
}

- (void)nativeCaptureLoop
{
	int camFd = -1;
	struct wftap_cam_profile prof;
	memset(&prof, 0, sizeof(prof));
	uint8_t *rawBuf = NULL;
	size_t rawCap = 0;
	uint8_t *bgraBuf = NULL;
	size_t bgraCap = 0;
	uint8_t *tapBuf = NULL;
	size_t tapCap = 0;
	uint64_t lastTapSeq = 0;
	/* During Face ID enrollment (_preferTap), BiometricKitUI owns IMX615 via
	 * cameracaptured and needs ~1.5-3.0 s to bring up the preview pipeline.
	 * Wait up to 10 s for tap frames so we never steal /dev/annibale-camera
	 * from cameracaptured and black out the viewfinder.  Lockscreen match
	 * uses _preferTap=NO and opens direct IMX615 immediately (0 ms). */
	int64_t tapWaitUntil = _preferTap ? (wf_now_ms() + 10000) : 0;
	int64_t lastTapTouchMs = wf_now_ms();
	int64_t directRetryAt = 0;
	int64_t lastEmitMs = 0;
	unsigned directFrames = 0;
	unsigned aeWait = 0;
	BOOL loggedTap = NO;
	BOOL loggedBusy = NO;

	while (__atomic_load_n(&_stopReq, __ATOMIC_ACQUIRE) == 0) {
		int64_t now = wf_now_ms();
		if (camFd >= 0) {
			struct wftap_cam_capture cap;
			memset(&cap, 0, sizeof(cap));
			if (ioctl(camFd, WFTAP_CAMIOC_CAPTURE, &cap) != 0 ||
			    !wftap_cam_capture_has_frame(&cap)) {
				wf_log("camera: direct capture failed errno=%d state=%u err=%u",
				    errno, cap.state, cap.error);
				close(camFd);
				camFd = -1;
				directRetryAt = wf_now_ms() + 800;
				continue;
			}
			size_t mainTotal = sizeof(struct wftap_cam_frame) + (size_t)cap.bytes;
			if (cap.width != prof.width || cap.height != prof.height ||
			    cap.stride != prof.stride ||
			    cap.bytes != (uint64_t)prof.stride * prof.height ||
			    mainTotal > rawCap) {
				wf_log("camera: direct capture geometry mismatch %ux%u",
				    cap.width, cap.height);
				close(camFd);
				camFd = -1;
				directRetryAt = wf_now_ms() + 800;
				continue;
			}
			ssize_t nr = read(camFd, rawBuf, mainTotal);
			if (nr < (ssize_t)mainTotal) {
				wf_log("camera: direct read failed nr=%zd errno=%d", nr, errno);
				close(camFd);
				camFd = -1;
				directRetryAt = wf_now_ms() + 800;
				continue;
			}
			const struct wftap_cam_frame *f = (const struct wftap_cam_frame *)(const void *)rawBuf;
			if (memcmp(f->magic, WFTAP_CAM_FRAME_MAGIC, 8) != 0 ||
			    f->header_bytes != sizeof(*f) || f->format != 1u ||
			    f->width != prof.width || f->height != prof.height ||
			    f->stride != prof.stride) {
				continue;
			}
			directFrames++;
			uint32_t dw = 0, dh = 0;
			wftap_target_dims(f->width, f->height, &dw, &dh);
			size_t needBgra = (size_t)dw * (size_t)dh * 4u;
			if (bgraCap < needBgra) {
				uint8_t *nb = (uint8_t *)realloc(bgraBuf, needBgra);
				if (nb == NULL) continue;
				bgraBuf = nb;
				bgraCap = needBgra;
			}
			float meanG = 0.0f, brightG = 0.0f;
			const uint8_t *rawPixels = rawBuf + sizeof(*f);
			if (!wftap_raw10_to_bgra(rawPixels, f->stride, f->width, f->height,
			    f->bayer, f->black, bgraBuf, dw, dh, &meanG, &brightG)) {
				continue;
			}
			if (directFrames == 1u || directFrames == 2u || directFrames == 5u ||
			    directFrames == 15u) {
				wf_log("camera: direct frame=%u meanG=%.1f brightG=%.1f exp=%u gain=%u/%u black=%u",
				    directFrames, (double)meanG, (double)brightG,
				    f->exposure_lines, f->gain, f->gain_unity, f->black);
			}
			if (aeWait > 0u) {
				aeWait--;
			} else {
				uint32_t nLines = 0, nGain = 0, nFl = 0;
				if (wftap_compute_ae(f->exposure_lines, f->gain, f->gain_unity,
				    f->gain_max, f->frame_lines_min, f->frame_lines_max,
				    f->margin, meanG, brightG, f->black, &nLines, &nGain, &nFl)) {
					struct wftap_cam_command aeCmd;
					memset(&aeCmd, 0, sizeof(aeCmd));
					aeCmd.command = WFTAP_CAM_CMD_EXPOSURE;
					aeCmd.a = nLines;
					aeCmd.b = nGain;
					aeCmd.c = nFl;
					(void)write(camFd, &aeCmd, sizeof(aeCmd));
					aeWait = 3u;
				}
			}
			now = wf_now_ms();
			if ((directFrames >= 2u || meanG >= 20.0f) &&
			    (lastEmitMs == 0 || now - lastEmitMs >= 150)) {
				CVPixelBufferRef pb = wf_make_bgra_pixel_buffer(bgraBuf, dw, dh);
				if (pb != NULL) {
					[self publishPixelBuffer:pb];
					CVPixelBufferRelease(pb);
					lastEmitMs = now;
				}
			}
			continue;
		}

		/* Not holding /dev/annibale-camera: prefer preview tap while fresh. */
		if (_preferTap && now - lastTapTouchMs >= 500) {
			lastTapTouchMs = now;
			if (access(WAFFLE_FACE_TAP_REQ_PATH, F_OK) != 0) {
				wf_touch_tap_request();
			}
		}
		if ([self tryReadTapFrame:&lastTapSeq tapBuf:&tapBuf tapCap:&tapCap]) {
			if (!loggedTap) {
				wf_log("camera: receiving front preview tap frames (seq=%llu)",
				    (unsigned long long)lastTapSeq);
				loggedTap = YES;
			}
			directRetryAt = wf_now_ms() + 1500;
			wf_sleep_ms(50);
			continue;
		}

		if (now >= tapWaitUntil && now >= directRetryAt) {
			int oerr = 0;
			int fd = wf_cam_open_direct(&prof, &oerr);
			if (fd >= 0) {
				size_t needRaw = sizeof(struct wftap_cam_frame) +
				    (size_t)prof.stride * (size_t)prof.height;
				if (rawCap < needRaw) {
					uint8_t *nb = (uint8_t *)realloc(rawBuf, needRaw);
					if (nb == NULL) {
						close(fd);
						directRetryAt = wf_now_ms() + 800;
						wf_sleep_ms(50);
						continue;
					}
					rawBuf = nb;
					rawCap = needRaw;
				}
				camFd = fd;
				directFrames = 0;
				aeWait = 0;
				lastEmitMs = 0;
				wf_log("camera: direct IMX615 opened %ux%u stride=%u bayer=%u",
				    prof.width, prof.height, prof.stride, prof.bayer);
				continue;
			}
			if (oerr == EBUSY && !loggedBusy) {
				wf_log("camera: /dev/annibale-camera busy; using front preview tap");
				loggedBusy = YES;
			} else if (oerr != EBUSY) {
				wf_log("camera: direct IMX615 open failed errno=%d", oerr);
			}
			directRetryAt = wf_now_ms() + 600;
		}
		wf_sleep_ms(50);
	}

	if (camFd >= 0) {
		close(camFd);
		camFd = -1;
	}
	free(rawBuf);
	free(bgraBuf);
	free(tapBuf);
}
#endif /* TARGET_OS_IPHONE && !WAFFLE_FACED_HOST_TEST */

- (BOOL)start:(NSError **)errOut
{
	return [self startPreferTap:NO error:errOut];
}

- (BOOL)startPreferTap:(BOOL)preferTap error:(NSError **)errOut
{
	if (_running) {
		return YES;
	}
#if TARGET_OS_IPHONE && !defined(WAFFLE_FACED_HOST_TEST)
	if (access(WFTAP_CAM_DEVICE, F_OK) == 0) {
		__atomic_add_fetch(&g_tap_req_users, 1, __ATOMIC_ACQ_REL);
		wf_touch_tap_request();
		pthread_mutex_lock(&_mu);
		_seq = 0;
		_lastSeq = 0;
		_useNative = YES;
		_preferTap = preferTap;
		__atomic_store_n(&_stopReq, 0, __ATOMIC_RELEASE);
		_running = YES;
		pthread_mutex_unlock(&_mu);
		wf_log("camera: starting dual-path capture (preferTap=%d)", preferTap ? 1 : 0);
		dispatch_async(_queue, ^{
			@autoreleasepool {
				[self nativeCaptureLoop];
			}
		});
		return YES;
	}
#else
	(void)preferTap;
#endif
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
	if (_useNative) {
		__atomic_store_n(&_stopReq, 1, __ATOMIC_RELEASE);
		pthread_mutex_lock(&_mu);
		uint64_t gotFrames = _seq;
		_running = NO;
		pthread_cond_broadcast(&_cv);
		pthread_mutex_unlock(&_mu);
		if (__atomic_sub_fetch(&g_tap_req_users, 1, __ATOMIC_ACQ_REL) <= 0) {
			__atomic_store_n(&g_tap_req_users, 0, __ATOMIC_RELEASE);
			(void)unlink(WAFFLE_FACE_TAP_REQ_PATH);
		}
		dispatch_sync(_queue, ^{
			pthread_mutex_lock(&self->_mu);
			if (self->_latest != NULL) {
				CVPixelBufferRelease(self->_latest);
				self->_latest = NULL;
			}
			pthread_mutex_unlock(&self->_mu);
		});
		_useNative = NO;
		wf_log("camera: dual-path stopped (frames=%llu)", (unsigned long long)gotFrames);
		return;
	}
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
	[self publishPixelBuffer:pb];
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
NSArray<WFFacePrint *> *
wf_templates_for(uint32_t uid, float threshold_override, float *out_threshold)
{
	float file_thr = 0.0f;
	uint32_t count = 0;
	NSArray<WFFacePrint *> *prints = wf_load_templates(uid, &file_thr, &count, NULL);
	if (prints == nil) {
		return nil;
	}
	float thr = wfface_threshold_valid(threshold_override) ? threshold_override :
	    (wfface_threshold_valid(file_thr) ? file_thr : wf_default_threshold_for_prints(prints));
	if (out_threshold != NULL) {
		*out_threshold = thr;
	}
	return prints;
}

/* Inspects one frame and returns the distance against the templates.
 * Returns NO only when no frame-level answer exists (camera or Vision error). */
BOOL
wf_inspect_frame(CVPixelBufferRef pb, NSArray<WFFacePrint *> *templates,
    wf_face_info *info, float *out_best)
{
	WFFacePrint *fp = wf_face_print_from_pixel_buffer(pb, info);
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

