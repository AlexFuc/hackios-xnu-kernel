/*
 * waffle_face_core.h - Shared Vision/camera/template core for the OnePlus 12
 * (waffle) software Face ID stack (waffle_faced and the BKDM Face ID plugin).
 */
#ifndef WAFFLE_FACE_CORE_H
#define WAFFLE_FACE_CORE_H

#import <AVFoundation/AVFoundation.h>
#import <CoreGraphics/CoreGraphics.h>
#import <CoreVideo/CoreVideo.h>
#import <Foundation/Foundation.h>
#import <Vision/Vision.h>

#include <signal.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "waffle_faced_compat.h"
#include "waffle_face_embed.h"

typedef NS_ENUM(NSInteger, WFFacePrintKind) {
	WFFacePrintKindVisionScene = 0, /* VNFeaturePrintObservation (SceneNet_v5) */
	WFFacePrintKindLocalEmbed  = 1, /* 576-dim pure-C fallback (waffle_face_embed.h) */
	WFFacePrintKindAppleFace   = 2, /* Apple Vision VNCreateFaceprintRequest (ANFR) */
};

/* Unified face embedding wrapper supporting 3 mutually-isolated backends:
 *   1. Apple native VNCreateFaceprintRequest (ANFRv4_MD2 / v3 128-dim CNN,
 *      when non-ANE Espresso weights are staged in /private/var/annibale-weights)
 *   2. Apple VNGenerateImageFeaturePrintRequest (SceneNet_v5.13.0)
 *   3. Pure-C 576-dim landmark-aligned local embedding fallback (zero weights) */
@interface WFFacePrint : NSObject <NSSecureCoding> {
	WFFacePrintKind _kind;
	VNFeaturePrintObservation *_visionPrint;
	NSData *_localBlob;
	float _localVec[WFFACE_EMBED_DIM];
	NSData *_anfrBlob;
	float _anfrVec[WFFACE_ANFR_MAX_DIM];
	uint32_t _anfrDim;
	uint64_t _anfrRevision;
}
@property (nonatomic, readonly) WFFacePrintKind kind;
@property (nonatomic, readonly) BOOL isLocalEmbed;
@property (nonatomic, readonly) uint64_t anfrRevision;
+ (instancetype)printWithAppleFaceVector:(const float *)vec
                                     dim:(uint32_t)dim
                                revision:(uint64_t)revision;
+ (instancetype)printWithVisionObservation:(VNFeaturePrintObservation *)obs;
+ (instancetype)printWithLocalVector:(const float[WFFACE_EMBED_DIM])vec;
- (BOOL)computeDistance:(float *)outDist
    toFeaturePrintObservation:(id)other
                        error:(NSError **)errOut;
@end

#ifdef __cplusplus
extern "C" {
#endif

typedef struct {
	bool ok;
	bool usable;
	bool multiple_faces;
	bool has_pose;
	float area_frac;
	float yaw_rad;
	float pitch_rad;
	float roll_rad;
	CGRect bbox;
} wf_face_info;

extern volatile sig_atomic_t g_stop_requested;

void wf_log(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
int64_t wf_now_ms(void);
void wf_sleep_ms(int ms);

int wf_open_face_dir(void);
void wf_template_name(uint32_t uid, char out[32]);
int wf_write_atomic_secure(int dirfd, const char *name, const uint8_t *data, size_t len);
uint8_t *wf_read_secure(int dirfd, const char *name, size_t *out_len, size_t max_len);
int wf_remove_templates(uint32_t uid);

WFFacePrint *wf_face_print_from_pixel_buffer(CVPixelBufferRef pb, wf_face_info *info);
WFFacePrint *wf_face_print_from_image(NSString *path, wf_face_info *info);
float wf_default_threshold_for_prints(NSArray<WFFacePrint *> *prints);
BOOL wf_best_distance(WFFacePrint *fp,
    NSArray<WFFacePrint *> *templates, float *out_best);
BOOL wf_save_templates(uint32_t uid, NSArray<WFFacePrint *> *prints,
    float threshold, NSError **errOut);
NSArray<WFFacePrint *> *wf_load_templates(uint32_t uid, float *out_threshold,
    uint32_t *out_count, NSError **errOut);
NSArray<WFFacePrint *> *wf_templates_for(uint32_t uid, float threshold_override,
    float *out_threshold);
BOOL wf_inspect_frame(CVPixelBufferRef pb, NSArray<WFFacePrint *> *templates,
    wf_face_info *info, float *out_best);

int wf_face_status(struct wfface_status *st);
int wf_face_match(uint32_t uid, bool for_unlock, struct wfface_match_req *out);
int wf_face_match_ext(uint32_t uid, bool for_unlock, bool for_credential_set,
    const uint8_t *acm_context, uint32_t acm_len, struct wfface_match_req *out);
int wf_face_drop(void);
void wf_post_unlock_notify(void);
void wf_touch_tap_request(void);

#ifdef __cplusplus
}
#endif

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
	BOOL _useNative;
	BOOL _preferTap;
	int _stopReq;
	id _errObs;
	id _intObs;
	id _intEndObs;
}
- (BOOL)start:(NSError **)errOut;
- (BOOL)startPreferTap:(BOOL)preferTap error:(NSError **)errOut;
- (void)stop;
- (BOOL)grabPixelBuffer:(CVPixelBufferRef *)out timeoutMs:(int)timeoutMs;
- (BOOL)isRunning;
- (uint64_t)framesReceived;
@end

#endif /* WAFFLE_FACE_CORE_H */
