/*
 * libannibale-compass26.dylib (tools/waffle/userland/src/waffle_compass26.c):
 * Native-yielding CoreLocation (GNSS + CLHeading + per-manager private queue) and
 * CoreMotion (9-DoF CMDeviceMotion + raw CMAccelerometerData / CMGyroData) bridge
 * for OnePlus 12 (waffle / SM8650) on iOS 26 (23G90).
 *
 * Strictly process-gated via getprogname():
 *   - locationd: ensures runtime cache directories exist, initializes
 *     LocationServicesEnabledIn8.0 = true when unset on fresh boot, and arms cellular
 *     HTTP/3+QUIC opt-out + bounded zero-PII task completion diagnostics. Zero sensor hooks/threads.
 *   - geod: arms cellular HTTP/3+QUIC opt-out (plus cellular/expensive access) + bounded zero-PII
 *     task completion diagnostics. Zero GNSS/CoreMotion hooks or sensor threads.
 *   - Compass / Maps / Weather / Measure:
 *     0. Maps & Weather also arm cellular HTTP/3+QUIC opt-out on NSURLSession/NSMutableURLRequest.
 *     1. Captures each CLLocationManager's private callback dispatch_queue_t from
 *        initWithEffectiveBundle{Identifier,Path,}:delegate:onQueue: / ...:silo: and retains
 *        the manager across async dispatch so Weather/Maps never hit dispatch_assert_queue SIGTRAP.
 *     2. Bridges QMI_LOC GNSS fixes from /dev/annibale-modem + full accuracy & auth callbacks.
 *     3. Reads calibrated ADSP SSC accel + gyro + mag from /dev/annibale-sensors (now readable by
 *        uid 501 on waffle), computes 3D tilt-compensated magnetic heading + ENU 9-DoF quaternion
 *        + raw accelerometer/gyro samples at up to 100 Hz with hardware-synced timestamps.
 */
#include <Block.h>
#include <CoreFoundation/CoreFoundation.h>
#include <dispatch/dispatch.h>
#include <errno.h>
#include <fcntl.h>
#include <mach/mach_time.h>
#include <math.h>
#include <objc/message.h>
#include <objc/runtime.h>
#include <os/lock.h>
#include <os/log.h>
#include <pthread.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/stat.h>
#include <sys/sysctl.h>
#include <time.h>
#include <unistd.h>

#ifndef M_PI
#define M_PI 3.14159265358979323846
#endif

#define ANNIBALE_SENSORS_DEVICE "/dev/annibale-sensors"
#define ANNIBALE_MODEM_DEVICE   "/dev/annibale-modem"
#define ANNIBALE_MODEM_MAGIC    0x414e4e4du

#include "waffle_motion_fifo.h"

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
	uint32_t tech_mask;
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
_Static_assert(sizeof(struct waffle_modem_location) == 88u, "modem location ioctl ABI");

struct waffle_cl_coord2d {
	double latitude;
	double longitude;
};
_Static_assert(sizeof(struct waffle_cl_coord2d) == 16u, "CLLocationCoordinate2D ABI");

#define ANNIBALE_MODEM_IOC_GET_LOCATION _IOR('M', 6, struct waffle_modem_location)

/* Exact 23G90 CoreLocation CLClientHeading ABI (88 B) */
struct waffle_cl_client_heading {
	double  x, y, z;
	double  magneticHeading;
	double  trueHeading;
	double  accuracy;
	double  timestamp;
	double  temperature;
	double  magnitude;
	double  inclination;
	int32_t calibration;
	int32_t headingMode;
};
_Static_assert(sizeof(struct waffle_cl_client_heading) == 88u, "23G90 CLClientHeading ABI");

/* Exact 23G90 CoreMotion -[CMDeviceMotion initWithDeviceMotion:internal:timestamp:] ABI */
struct waffle_cm_quat  { double w, x, y, z; };
struct waffle_cm_vec3f { float x, y, z; };
struct waffle_cm_vec3d { double x, y, z; };

struct waffle_cm_device_motion_arg {
	struct waffle_cm_quat  quaternion;
	struct waffle_cm_vec3f userAcceleration;
	struct waffle_cm_vec3f rotationRate;
	struct waffle_cm_vec3f magneticField;
	int32_t                magneticFieldCalibrationLevel;
	uint8_t                doingYawCorrection;
	uint8_t                doingBiasEstimation;
	uint8_t                isInitialized;
	uint8_t                _pad0;
	float                  heading;
	uint8_t                fusedWithVision;
	uint8_t                usingVisionCorrections;
	uint8_t                _pad1[2];
	int32_t                sensorLocation;
};
struct waffle_cm_device_motion_internal_arg {
	float                  headingAccuracy;
	struct waffle_cm_vec3f magnetometerBiasEstimateVariance;
};
_Static_assert(sizeof(struct waffle_cm_device_motion_arg) == 88u, "23G90 CMDeviceMotion ABI");
_Static_assert(sizeof(struct waffle_cm_device_motion_internal_arg) == 16u, "23G90 CMDeviceMotion internal ABI");

static const char *g_prog = "compass";
static mach_timebase_info_data_t g_tb;
static pthread_once_t wc_tb_once = PTHREAD_ONCE_INIT;
static void wc_init_tb(void) { (void)mach_timebase_info(&g_tb); }

static void
wc_log(const char *msg)
{
	os_log(OS_LOG_DEFAULT, "%{public}s", msg);
	size_t len = strlen(msg);
	if (len > 0) {
		(void)sysctlbyname("kern.annibale.say", NULL, NULL, (void *)msg, len);
	}
}

static double
wc_ticks_to_sec(uint64_t ticks)
{
	if (!ticks) return 0.0;
	(void)pthread_once(&wc_tb_once, wc_init_tb);
	if (!g_tb.denom || !g_tb.numer) return 0.0;
	return ((double)ticks * (double)g_tb.numer / (double)g_tb.denom) * 1e-9;
}

static bool
wc_verify_heading_abi(const char *enc)
{
	if (!enc) return false;
	int d = 0, i = 0;
	const char *p = strchr(enc, '{');
	if (!p) return false;
	while (*p && *p != '}') {
		if (*p == 'd') d++;
		else if (*p == 'i') i++;
		p++;
	}
	return d == 10 && i == 2;
}

static bool
wc_verify_dm_abi(const char *enc)
{
	return enc != NULL &&
	    strstr(enc, "{?={?=dddd}{?=fff}{?=fff}{?=fff}iBBBfBBi}") != NULL &&
	    strstr(enc, "{?=f{?=fff}}") != NULL;
}

/* Return 1 for {?=fff} (float3), 2 for {?=ddd} (double3), 0 otherwise. */
static int
wc_verify_vec3_ts_abi(const char *enc)
{
	if (!enc) return 0;
	const char *p = strchr(enc, '{');
	if (!p) return 0;
	const char *end = strchr(p, '}');
	if (!end) return 0;
	int f = 0, d = 0;
	for (const char *q = p; q < end; q++) {
		if (*q == 'f') f++;
		else if (*q == 'd') d++;
	}
	if (strchr(end, 'd') == NULL) return 0;
	if (f == 3 && d == 0) return 1;
	if (d == 3 && f == 0) return 2;
	return 0;
}

/* ---- Shared sensor state & 3D tilt-compensated compass / 9-DoF ENU math ---- */

static os_unfair_lock g_lock = OS_UNFAIR_LOCK_INIT;
static bool g_has_accel, g_has_gyro, g_has_mag;
static double g_ax = 0.0, g_ay = 0.0, g_az = 9.80665;
static double g_gx = 0.0, g_gy = 0.0, g_gz = 0.0;
static double g_mx = 0.0, g_my = 40.0, g_mz = 0.0;
static uint64_t g_accel_ts, g_gyro_ts, g_mag_ts, g_fused_ts, g_motion_epoch;
static bool g_gyro_unmapped;
static uint64_t g_stream_epoch[3];
static double g_smooth_sin = 0.0, g_smooth_cos = 1.0;
static bool g_heading_init, g_heading_pending;
static bool g_heading_bridge_live, g_sensors_readable_cached;
static bool g_reader_running;

#define WC_MAX_MGRS 16
#define WC_MAX_QUEUES 32
#define WC_NATIVE_LOC_FRESH_MS 30000LL

struct wc_cl_entry {
	bool heading_queued;
	bool has_heading;
	uint64_t heading_epoch;
	struct waffle_cl_client_heading latest;
	uintptr_t key;
	id        mgr;
	bool      native_seen;
	uint32_t  delivered_seq;
	double    native_hacc;
	int64_t   native_ts_ms;
};
struct wc_cl_queue_entry {
	uintptr_t        key;
	dispatch_queue_t queue;
};
typedef void (^wc_cm_handler_t)(id data, id error);

struct wc_cm_entry {
	uintptr_t       key;
	id              queue;
	wc_cm_handler_t handler;
	bool            native_seen;
	uint64_t        generation;
	bool            queued;
	uint64_t        motion_epoch;
	id              latest;
	double          native_until;
};

static struct wc_cl_entry g_cl_mgrs[WC_MAX_MGRS];
static struct wc_cl_entry g_cl_loc_mgrs[WC_MAX_MGRS];
static struct wc_cl_queue_entry g_cl_queues[WC_MAX_QUEUES];
static struct wc_cm_entry g_cm_mgrs[WC_MAX_MGRS];
static struct wc_cm_entry g_cm_acc_mgrs[WC_MAX_MGRS];
static struct wc_cm_entry g_cm_gyr_mgrs[WC_MAX_MGRS];
static struct waffle_modem_location g_last_loc;
static bool g_has_loc;

static bool g_cl_hooked, g_heading_abi_ok, g_loc_hooked, g_cl_init_hooked;
static bool g_cm_hooked, g_dm_abi_ok;
static int g_acc_abi_kind, g_gyr_abi_kind;

static IMP g_orig_cl_cls_avail, g_orig_cl_inst_avail, g_orig_cl_start, g_orig_cl_stop;
static IMP g_orig_cl_get, g_orig_cl_on_evt, g_orig_cl_dealloc;
static IMP g_orig_cl_start_loc, g_orig_cl_start_loc_prompt, g_orig_cl_stop_loc, g_orig_cl_req_loc, g_orig_cl_loc;
static IMP g_orig_cl_loc_enabled, g_orig_cl_loc_err, g_orig_cl_on_loc_evt;
static IMP g_orig_cl_init_bid_q, g_orig_cl_init_bpath_q, g_orig_cl_init_bundle_q, g_orig_cl_init_silo;

static IMP g_orig_cm_avail, g_orig_cm_frames, g_orig_cm_start, g_orig_cm_start_ref;
static IMP g_orig_cm_start_q, g_orig_cm_start_ref_q;
static IMP g_orig_cm_stop, g_orig_cm_dm, g_orig_cm_dealloc;
static IMP g_orig_cm_acc_avail, g_orig_cm_acc_start, g_orig_cm_acc_start_q, g_orig_cm_acc_stop, g_orig_cm_acc_data;
static IMP g_orig_cm_gyr_avail, g_orig_cm_gyr_start, g_orig_cm_gyr_start_q, g_orig_cm_gyr_stop, g_orig_cm_gyr_data;
static IMP g_orig_cm_mag_avail;

static void
wc_cl_queue_record(id mgr, dispatch_queue_t q)
{
	if (!mgr || !q) return;
	dispatch_retain(q);
	dispatch_queue_t old_q = NULL;
	os_unfair_lock_lock(&g_lock);
	int slot = -1;
	for (unsigned i = 0; i < WC_MAX_QUEUES; i++) {
		if (g_cl_queues[i].key == (uintptr_t)mgr) { slot = (int)i; break; }
		if (slot < 0 && g_cl_queues[i].key == 0) slot = (int)i;
	}
	if (slot >= 0) {
		old_q = g_cl_queues[slot].queue;
		g_cl_queues[slot].key = (uintptr_t)mgr;
		g_cl_queues[slot].queue = q;
		q = NULL;
	}
	os_unfair_lock_unlock(&g_lock);
	if (old_q) dispatch_release(old_q);
	if (q) dispatch_release(q);
}

static void
wc_cl_queue_forget(id mgr)
{
	if (!mgr) return;
	dispatch_queue_t old_q = NULL;
	os_unfair_lock_lock(&g_lock);
	for (unsigned i = 0; i < WC_MAX_QUEUES; i++) {
		if (g_cl_queues[i].key == (uintptr_t)mgr) {
			old_q = g_cl_queues[i].queue;
			g_cl_queues[i].key = 0;
			g_cl_queues[i].queue = NULL;
			break;
		}
	}
	os_unfair_lock_unlock(&g_lock);
	if (old_q) dispatch_release(old_q);
}

/* Returns a retained dispatch_queue_t (caller must dispatch_release). */
static dispatch_queue_t
wc_cl_queue_copy(id mgr)
{
	dispatch_queue_t q = NULL;
	os_unfair_lock_lock(&g_lock);
	for (unsigned i = 0; i < WC_MAX_QUEUES; i++) {
		if (g_cl_queues[i].key == (uintptr_t)mgr && g_cl_queues[i].queue != NULL) {
			q = g_cl_queues[i].queue;
			dispatch_retain(q);
			break;
		}
	}
	os_unfair_lock_unlock(&g_lock);
	if (!q) {
		q = dispatch_get_main_queue();
		dispatch_retain(q);
	}
	return q;
}

static int64_t
wc_now_ms(void)
{
	return (int64_t)(clock_gettime_nsec_np(CLOCK_UPTIME_RAW) / 1000000ULL);
}

static bool
wc_loc_should_deliver_locked(const struct wc_cl_entry *e, float hacc_f, int64_t now_ms)
{
	if (!e || e->key == 0 || e->mgr == nil) return false;
	if (!isfinite(hacc_f) || hacc_f <= 0.0f) return false;
	bool native_recent = (e->native_ts_ms > 0) &&
	    (now_ms >= e->native_ts_ms) &&
	    ((now_ms - e->native_ts_ms) < WC_NATIVE_LOC_FRESH_MS);
	if (!native_recent) return true;
	return (hacc_f <= 100.0f) && (e->native_hacc <= 0.0 || hacc_f < (float)e->native_hacc);
}

static unsigned
wc_active_count_locked(void)
{
	unsigned n = 0;
	for (unsigned i = 0; i < WC_MAX_MGRS; i++) {
		if (g_cl_mgrs[i].key != 0 && !g_cl_mgrs[i].native_seen) n++;
		if (g_cl_loc_mgrs[i].key != 0) n++;
		if (g_cm_mgrs[i].key != 0 && !g_cm_mgrs[i].native_seen) n++;
		if (g_cm_acc_mgrs[i].key != 0 && !g_cm_acc_mgrs[i].native_seen) n++;
		if (g_cm_gyr_mgrs[i].key != 0 && !g_cm_gyr_mgrs[i].native_seen) n++;
	}
	return n;
}

static unsigned
wc_imu_active_count_locked(void)
{
	unsigned n = 0;
	for (unsigned i = 0; i < WC_MAX_MGRS; i++) {
		if (g_cm_mgrs[i].key != 0 && !g_cm_mgrs[i].native_seen) n++;
		if (g_cm_acc_mgrs[i].key != 0 && !g_cm_acc_mgrs[i].native_seen) n++;
		if (g_cm_gyr_mgrs[i].key != 0 && !g_cm_gyr_mgrs[i].native_seen) n++;
	}
	return n;
}

static unsigned
wc_loc_active_count_locked(void)
{
	unsigned n = 0;
	for (unsigned i = 0; i < WC_MAX_MGRS; i++) {
		if (g_cl_loc_mgrs[i].key != 0) n++;
	}
	return n;
}

/* BEGIN WC_VECTOR_FILTER
 * Gravity and magnetic north are fixed in world coordinates. Predict their
 * device-frame vectors with inverse gyro rotation, then correct with the
 * independently clocked measurements. Never integrate across suspend. */
struct wc_vectors {
	double up[3], field[3], last, last_gyro, last_acc, magnetic;
	double yaw_residual, quiet_time, raw_gap;
	double still_time, last_heading, speed2;
	double travel, output_time, output_rad, gyro_span;
	bool ready, valid, source_interrupted_since_output;
};
static struct wc_vectors g_vectors;
/* Process-local counts diagnose publication gaps without logging new raw values. */
struct wc_heading_guard_stats {
	uint64_t covered_long, uncovered_long, gyro_stale, accel_reset, gyro_reset, mag_reset;
};
static struct wc_heading_guard_stats g_heading_guard;

/* Use the same rest threshold for integration and displayed azimuth.
 * 7 mrad/s exceeds the measured 2-4 mrad/s desk bias but does not
 * discard the 7-12 mrad/s motion already accepted by the gyro filter. */
#define WC_REST_GYRO_RAD_S 0.007

/* Same-stream intervals remain measurable during AP mapping gaps. This
 * controls only the displayed azimuth. Never advance publication clocks. */
static inline void
wc_track_rest(struct wc_vectors *v, const double w[3], double dt)
{
	v->speed2 = w[0]*w[0]+w[1]*w[1]+w[2]*w[2];
	if (!(dt > 0 && dt <= 0.25) || !isfinite(v->speed2)) {
		v->output_time = v->travel = v->gyro_span = 0;
		v->source_interrupted_since_output = false;
	} else {
		v->gyro_span += dt;
		if (v->speed2 >= WC_REST_GYRO_RAD_S*WC_REST_GYRO_RAD_S)
			v->travel = fmin(M_PI, v->travel + sqrt(v->speed2)*dt);
	}
	if (dt > 0 && dt <= 0.05 && v->speed2 < WC_REST_GYRO_RAD_S*WC_REST_GYRO_RAD_S)
		v->still_time = fmin(1.0, v->still_time + dt);
	else {
		v->still_time = 0;
		v->last_heading = 0;
	}
}

/* Limit the displayed azimuth separately from attitude. A delayed mag
 * report can put the last gyro outside the 50 ms correction window even
 * when raw sampling never stopped. Spend each interval only once. */
static inline double
wc_display_azimuth(struct wc_vectors *v, double angle)
{
	if (!(v->last_gyro > 0) || v->last - v->last_gyro > 0.25) {
		v->output_time = v->travel = v->gyro_span = 0;
		v->source_interrupted_since_output = false;
		return angle;
	}
	/* Publication may pause because ANY required stream is unmapped or
	 * stale, even while every gyro interval remains mapped. The measured
	 * gyro span, not the presence of an unmapped gyro, proves coverage.
	 * With uninterrupted sources, an infrequent getter must still see
	 * legitimate magnetic correction that has converged in the meantime.
	 * A gyro discontinuity clears output_time before this point. */
	double elapsed = v->last - v->output_time;
	bool covered = v->source_interrupted_since_output && v->gyro_span > 0 &&
	    fabs(elapsed - v->gyro_span) <= 0.25;
	if (v->output_time > 0 && elapsed > 0.5 && v->source_interrupted_since_output) {
		if (covered) ++g_heading_guard.covered_long;
		else ++g_heading_guard.uncovered_long;
	}
	if (v->output_time > 0 && elapsed >= 0 && (elapsed <= 0.5 || covered)) {
		double d = remainder(angle - v->output_rad, 2*M_PI);
		/* Azimuth may change faster than body rotation when tilted. */
		double limit = v->travel * (fabs(v->up[2]) > 0.9 ? 1.1 : 1.8);
		angle = v->output_rad + fmax(-limit, fmin(limit, d));
	}
	v->travel = v->gyro_span = 0;
	v->source_interrupted_since_output = false;
	v->output_time = v->last;
	v->output_rad = remainder(angle, 2*M_PI);
	return v->output_rad;
}

static void
wc_predict(double v[3], const double w[3], double dt)
{
	double speed = sqrt(w[0]*w[0] + w[1]*w[1] + w[2]*w[2]);
	if (speed < 0.001 || !isfinite(speed)) return;
	double x = w[0]/speed, y = w[1]/speed, z = w[2]/speed;
	double a = v[0], b = v[1], c = v[2];
	double sn = sin(speed*dt), cs = cos(speed*dt);
	double dot = (a*x+b*y+c*z)*(1.0-cs);
	v[0] = cs*a + sn*(b*z-c*y) + x*dot;
	v[1] = cs*b + sn*(c*x-a*z) + y*dot;
	v[2] = cs*c + sn*(a*y-b*x) + z*dot;
}

/* A fresh timestamp does not imply a reliable azimuth. Limit only the
 * yaw correction, in radians per second of magnetic sample time. Keep
 * inclination and horizontal strength responsive, and let the gyro carry
 * fast turns. Never rate-limit acquisition or gyro-less operation. */
static void
wc_correct_field(struct wc_vectors *v, const double mag[3], double elapsed)
{
	const double *u = v->up;
	double vertical = 0, measured = 0;
	for (int k = 0; k < 3; ++k) {
		vertical += v->field[k]*u[k];
		measured += mag[k]*u[k];
	}
	double p[3], q[3], pp = 0, qq = 0, dot = 0;
	for (int k = 0; k < 3; ++k) {
		p[k] = v->field[k] - vertical*u[k];
		q[k] = mag[k] - measured*u[k];
		pp += p[k]*p[k];
		qq += q[k]*q[k];
		dot += p[k]*q[k];
	}
	if (pp < 1e-6) {
		for (int k = 0; k < 3; ++k) v->field[k] = mag[k];
		return;
	}
	if (qq < 1e-6) return;
	double side[3] = {u[1]*p[2]-u[2]*p[1], u[2]*p[0]-u[0]*p[2], u[0]*p[1]-u[1]*p[0]};
	double angle = atan2(side[0]*q[0]+side[1]*q[1]+side[2]*q[2], dot);
	v->yaw_residual = angle;
	/* Soften magnetic noise immediately. Gyro integration stays active
	 * until the longer stationary window has elapsed. */
	bool quiet = v->quiet_time > 0;
	double gain = 1.0 - exp(-elapsed / (quiet ? 4.0 : 0.16));
	/* Allow faster convergence inside the reported 10-degree accuracy. */
	double rate = fabs(angle) < 10.0*M_PI/180.0 ? 3.0 : 1.5;
	if (quiet) rate = 0.25;
	double limit = elapsed * rate * M_PI / 180.0;
	double turn = fmax(-limit, fmin(limit, angle*gain));
	double scale = 1.0 + gain*(sqrt(qq/pp)-1.0);
	double c = scale*cos(turn), s = scale*sin(turn);
	vertical += gain*(measured-vertical);
	for (int k = 0; k < 3; ++k)
		v->field[k] = c*p[k] + s*side[k] + vertical*u[k];
}

static void
wc_update_vectors_timed(struct wc_vectors *v, double now, const double gyro[3],
    const double acc[3], const double mag[3], double dt)
{
	if (!(now > 0) || !isfinite(now)) return;
	if (gyro && now > v->last_gyro) {
		wc_track_rest(v, gyro, dt);
		v->raw_gap = 0;
		/* Wave55 desk samples show ~2-4 mrad/s gyro bias. Require a
		 * continuous quiet interval and fresh gravity before filtering it.
		 * Release on the very first moving sample. */
		double w2 = gyro[0]*gyro[0]+gyro[1]*gyro[1]+gyro[2]*gyro[2];
		if (dt > 0 && dt <= 0.05 && now-v->last_gyro <= 0.05 &&
		    v->ready && fabs(now-v->last_acc) <= 0.05 && w2 < WC_REST_GYRO_RAD_S*WC_REST_GYRO_RAD_S)
			v->quiet_time = fmin(1.0, v->quiet_time + dt);
		else
			v->quiet_time = 0;
		if (dt > 0 && dt <= 0.25) {
			if (v->quiet_time < 0.35 && v->ready) wc_predict(v->up, gyro, dt);
			if (v->quiet_time < 0.35 && v->valid) wc_predict(v->field, gyro, dt);
		} else if (dt > 0.25 || (v->last_gyro && now - v->last_gyro > 0.25 && dt <= 0)) {
			if (now - v->last_acc > 0.25) v->ready = false;
			if (now - v->magnetic > 0.25) v->valid = false;
		}
		v->last_gyro = now;
	}
	v->last = fmax(v->last, now);
	if (v->valid && v->last - v->magnetic > 0.3) {
		v->valid = false;
		v->source_interrupted_since_output = true;
	}
	bool tracking = v->last_gyro > 0 && fabs(now - v->last_gyro) <= 0.05;
	if (acc && now > v->last_acc && v->last - now <= 0.25) {
		v->last_acc = now;
		double norm = sqrt(acc[0]*acc[0]+acc[1]*acc[1]+acc[2]*acc[2]);
		if (fabs(norm-9.81) > 0.4) v->quiet_time = 0;
		if (norm > 7.0 && norm < 12.5) {
			double gain = !v->ready || !tracking ? 1.0 : (v->quiet_time >= 0.35 ? 0.003 : 0.03);
			for (int k = 0; k < 3; k++)
				v->up[k] += gain * (acc[k]/norm - v->up[k]);
			double n = hypot(hypot(v->up[0], v->up[1]), v->up[2]);
			v->ready = n > 1e-6;
			if (v->ready) for (int k = 0; k < 3; ++k) v->up[k] /= n;
		}
	}
	if (mag && now > v->magnetic && v->last - now <= 0.3) {
		double n2 = mag[0]*mag[0]+mag[1]*mag[1]+mag[2]*mag[2];
		if (n2 >= 25.0 && n2 <= 250000.0) {
			if (v->valid && v->ready && tracking && now > v->magnetic)
				wc_correct_field(v, mag, now - v->magnetic);
			else {
				v->yaw_residual = 0;
				for (int k = 0; k < 3; ++k) v->field[k] = mag[k];
			}
			v->magnetic = now;
			v->valid = true;
		}
	}
}
static inline void
wc_predict_unmapped(struct wc_vectors *v, const double gyro[3], double dt)
{
	wc_track_rest(v, gyro, dt);
	if (dt > 0 && dt <= 0.25) v->source_interrupted_since_output = true;
	/* Bridge at most 50 ms of quiet raw samples. Never acquire stillness
	 * from an unmapped interval, and release on the first moving sample. */
	double w2 = gyro[0]*gyro[0]+gyro[1]*gyro[1]+gyro[2]*gyro[2];
	v->raw_gap += dt;
	if (!(dt > 0 && v->raw_gap <= 0.05 && w2 < WC_REST_GYRO_RAD_S*WC_REST_GYRO_RAD_S))
		v->quiet_time = 0;
	if (v->quiet_time >= 0.35) return;
	if (dt > 0 && dt <= 0.25) {
		if (v->ready) wc_predict(v->up, gyro, dt);
		if (v->valid) wc_predict(v->field, gyro, dt);
	}
	/* AP clock, tracking timestamps and sample freshness are intentionally unchanged. */
}
/* END WC_VECTOR_FILTER */

static bool
wc_compute_enu_locked(double E[3], double N[3], double U[3], double *heading_deg,
    double *mag_norm, double *incl_deg)
{
	if (!g_has_mag || (g_vectors.last && !g_vectors.valid)) return false;
	double ax = g_vectors.ready ? g_vectors.up[0] : g_ax;
	double ay = g_vectors.ready ? g_vectors.up[1] : g_ay;
	double az = g_vectors.ready ? g_vectors.up[2] : g_az;
	double an = g_has_accel ? sqrt(ax*ax + ay*ay + az*az) : 0.0;
	if (an < 0.1) {
		U[0] = U[1] = 0.0; U[2] = 1.0;
	} else {
		U[0] = ax/an; U[1] = ay/an; U[2] = az/an;
	}
	double mx = g_vectors.valid ? g_vectors.field[0] : g_mx;
	double my = g_vectors.valid ? g_vectors.field[1] : g_my;
	double mz = g_vectors.valid ? g_vectors.field[2] : g_mz;
	double mn = sqrt(mx*mx + my*my + mz*mz);
	if (mn < 5.0 || mn > 500.0) return false;
	double ex = my * U[2] - mz * U[1];
	double ey = mz * U[0] - mx * U[2];
	double ez = mx * U[1] - my * U[0];
	double en = sqrt(ex * ex + ey * ey + ez * ez);
	if (en < 1e-3) return false;
	E[0] = ex / en; E[1] = ey / en; E[2] = ez / en;

	N[0] = U[1] * E[2] - U[2] * E[1];
	N[1] = U[2] * E[0] - U[0] * E[2];
	N[2] = U[0] * E[1] - U[1] * E[0];

	/* Use the back camera direction when the top points straight up, with hysteresis. */
	static bool upright;
	if (U[1] > 0.75 || (U[1] > 0.45 && U[2] < -0.05)) upright = true;
	else if (U[1] < 0.65 || !g_heading_init) upright = false;
	double raw_rad = upright ? atan2(-E[2], -N[2]) : atan2(E[1], N[1]);
	double s = sin(raw_rad), c = cos(raw_rad);
	bool tracked = g_vectors.ready && g_vectors.valid && g_vectors.last_gyro > 0 &&
	    g_vectors.last - g_vectors.last_gyro <= 0.05;
	bool recent = tracked && g_vectors.last_heading > 0 &&
	    g_vectors.last - g_vectors.last_heading <= 0.5;
	if (g_heading_init && recent && g_vectors.still_time >= 0.2) {
		/* Preserve the last displayed direction through magnetometer
		 * reacquisition. The underlying attitude continues updating. */
	} else if (g_heading_init && recent && g_vectors.still_time > 0) {
		if (g_heading_pending) {
			g_smooth_sin += 0.04 * (s - g_smooth_sin);
			g_smooth_cos += 0.04 * (c - g_smooth_cos);
		}
	} else if (!g_heading_init || tracked) {
		g_smooth_sin = s;
		g_smooth_cos = c;
		g_heading_init = true;
	} else if (g_heading_pending) {
		/* Apply the filter once per sample, independently of getter frequency. */
		g_smooth_sin = g_smooth_sin * 0.40 + s * 0.60;
		g_smooth_cos = g_smooth_cos * 0.40 + c * 0.60;
	}
	if (g_heading_pending) g_vectors.last_heading = tracked ? g_vectors.last : 0;
	g_heading_pending = false;
	double azimuth = wc_display_azimuth(&g_vectors, atan2(g_smooth_sin, g_smooth_cos));
	/* Publish a single north reference. The scalar azimuth can differ from
	 * the measured field after reacquisition. Rotate only the horizontal
	 * basis; leave gravity, the filter state and measured field untouched. */
	double delta = azimuth - raw_rad;
	double cd = cos(delta), sd = sin(delta);
	for (unsigned k = 0; k < 3; ++k) {
		double e = E[k], n = N[k];
		E[k] = cd*e + sd*n;
		N[k] = cd*n - sd*e;
	}
	double h = azimuth * (180.0 / M_PI);
	if (h < 0.0) h += 360.0;
	if (h >= 360.0) h -= 360.0;
	*heading_deg = h;
	*mag_norm = mn;
	double b_dot_u = (mx * U[0] + my * U[1] + mz * U[2]) / mn;
	if (b_dot_u > 1.0) b_dot_u = 1.0;
	if (b_dot_u < -1.0) b_dot_u = -1.0;
	*incl_deg = -asin(b_dot_u) * (180.0 / M_PI);
	return true;
}

static void
wc_rot3x3_to_quat(const double r[3][3], struct waffle_cm_quat *q)
{
	double tr = r[0][0] + r[1][1] + r[2][2];
	if (tr > 0.0) {
		double s = sqrt(tr + 1.0) * 2.0;
		q->w = 0.25 * s;
		q->x = (r[2][1] - r[1][2]) / s;
		q->y = (r[0][2] - r[2][0]) / s;
		q->z = (r[1][0] - r[0][1]) / s;
	} else if (r[0][0] > r[1][1] && r[0][0] > r[2][2]) {
		double s = sqrt(1.0 + r[0][0] - r[1][1] - r[2][2]) * 2.0;
		q->w = (r[2][1] - r[1][2]) / s;
		q->x = 0.25 * s;
		q->y = (r[0][1] + r[1][0]) / s;
		q->z = (r[0][2] + r[2][0]) / s;
	} else if (r[1][1] > r[2][2]) {
		double s = sqrt(1.0 + r[1][1] - r[0][0] - r[2][2]) * 2.0;
		q->w = (r[0][2] - r[2][0]) / s;
		q->x = (r[0][1] + r[1][0]) / s;
		q->y = 0.25 * s;
		q->z = (r[1][2] + r[2][1]) / s;
	} else {
		double s = sqrt(1.0 + r[2][2] - r[0][0] - r[1][1]) * 2.0;
		q->w = (r[1][0] - r[0][1]) / s;
		q->x = (r[0][2] + r[2][0]) / s;
		q->y = (r[1][2] + r[2][1]) / s;
		q->z = 0.25 * s;
	}
	double n = sqrt(q->w * q->w + q->x * q->x + q->y * q->y + q->z * q->z);
	if (n > 1e-9) {
		q->w /= n; q->x /= n; q->y /= n; q->z /= n;
	} else {
		q->w = 1.0; q->x = q->y = q->z = 0.0;
	}
}

static bool
wc_recent(double sample_s, double allowance)
{
	double age = wc_ticks_to_sec(mach_absolute_time()) - sample_s;
	return sample_s > 0 && age >= -0.010 && age <= allowance;
}

/* A previously observed gyro cannot silently become a gyro-less compass
 * merely because its AP publication pauses. Retain the last timestamped
 * heading rather than publishing a fresh-looking, unbounded magnetic
 * reacquisition. A true gyro-less start/reset still permits mag+accel. */
static bool
wc_heading_gyro_recent_locked(void)
{
	if (!(g_vectors.last_gyro > 0)) return true;
	if (g_has_gyro && g_vectors.last - g_vectors.last_gyro <= 0.25 &&
	    wc_recent(g_vectors.last_gyro, 0.25)) return true;
	++g_heading_guard.gyro_stale;
	g_vectors.source_interrupted_since_output = true;
	return false;
}

static bool
wc_fill_heading_locked(struct waffle_cl_client_heading *ch)
{
	double E[3], N[3], U[3], h = 0.0, mn = 0.0, incl = 0.0;
	double max_age = g_heading_bridge_live ? 5.0 : 2.0;
	if (g_gyro_unmapped || !g_fused_ts || !g_has_accel || !g_has_mag ||
	    !g_vectors.ready || !g_vectors.valid || !wc_recent(wc_ticks_to_sec(g_fused_ts), max_age) ||
	    !wc_recent(wc_ticks_to_sec(g_accel_ts), max_age) || !wc_recent(wc_ticks_to_sec(g_mag_ts), max_age) ||
	    !wc_recent(g_vectors.magnetic, max_age) || !wc_heading_gyro_recent_locked() ||
	    !wc_compute_enu_locked(E, N, U, &h, &mn, &incl)) return false;
	memset(ch, 0, sizeof(*ch));
	ch->x = g_mx;
	ch->y = g_my;
	ch->z = g_mz;
	ch->magneticHeading = h;
	ch->trueHeading = -1.0;
	ch->accuracy = 10.0;
	/* Convert the verified monotonic sample estimate to CF wall time by age. */
	ch->timestamp = CFAbsoluteTimeGetCurrent() - (wc_ticks_to_sec(mach_absolute_time()) - wc_ticks_to_sec(g_fused_ts));
	ch->temperature = 25.0;
	ch->magnitude = mn;
	ch->inclination = incl;
	ch->calibration = 3;
	ch->headingMode = 0;
	g_heading_bridge_live = true;
	return true;
}

static bool
wc_fill_dm_locked(struct waffle_cm_device_motion_arg *dm, struct waffle_cm_device_motion_internal_arg *dmi, uint64_t *ts_out)
{
	double E[3], N[3], U[3], h = 0.0, mn = 0.0, incl = 0.0;
	double max_age = g_heading_bridge_live ? 5.0 : 2.0;
	if (g_gyro_unmapped || !g_fused_ts || !g_has_accel || !g_has_gyro || !g_has_mag ||
	    !g_vectors.ready || !g_vectors.valid || !wc_recent(wc_ticks_to_sec(g_fused_ts), max_age) ||
	    !wc_recent(wc_ticks_to_sec(g_accel_ts), max_age) || !wc_recent(wc_ticks_to_sec(g_gyro_ts), max_age) ||
	    !wc_recent(wc_ticks_to_sec(g_mag_ts), max_age) || !wc_recent(g_vectors.magnetic, max_age) ||
	    !wc_heading_gyro_recent_locked() ||
	    !wc_compute_enu_locked(E, N, U, &h, &mn, &incl)) return false;
	memset(dm, 0, sizeof(*dm));
	memset(dmi, 0, sizeof(*dmi));
	double r[3][3] = {
		{  N[0],  N[1],  N[2] },
		{ -E[0], -E[1], -E[2] },
		{  U[0],  U[1],  U[2] },
	};
	wc_rot3x3_to_quat(r, &dm->quaternion);
	dm->userAcceleration.x = (float)(U[0] - g_ax/9.80665);
	dm->userAcceleration.y = (float)(U[1] - g_ay/9.80665);
	dm->userAcceleration.z = (float)(U[2] - g_az/9.80665);
	dm->rotationRate.x = (float)g_gx;
	dm->rotationRate.y = (float)g_gy;
	dm->rotationRate.z = (float)g_gz;
	dm->magneticField.x = (float)g_mx;
	dm->magneticField.y = (float)g_my;
	dm->magneticField.z = (float)g_mz;
	dm->magneticFieldCalibrationLevel = 2;
	dm->doingYawCorrection = 1;
	dm->doingBiasEstimation = 0;
	dm->isInitialized = 1;
	dm->heading = (float)h;
	dmi->headingAccuracy = 10.0f;
	if (ts_out) *ts_out = g_fused_ts;
	return true;
}

/* The reader is the only publisher of fused state. Polling managers and
 * callback delivery use immutable values from the last completed drain,
 * never run the display filter over a partially consumed gyro/accel/mag
 * batch. Timestamps in this record belong to the source samples. */
struct wc_motion_publication {
	uint64_t epoch, fused_ts, accel_ts, gyro_ts, mag_ts;
	double last_gyro, magnetic;
	bool have_heading, have_dm;
	struct waffle_cl_client_heading heading;
	struct waffle_cm_device_motion_arg dm;
	struct waffle_cm_device_motion_internal_arg dmi;
};
static struct wc_motion_publication g_motion_publication;

static inline bool
wc_publish_motion_locked(struct waffle_cl_client_heading *heading)
{
	struct wc_motion_publication next = {0};
	g_heading_pending = true;
	next.have_heading = wc_fill_heading_locked(&next.heading);
	if (next.have_heading) {
		next.have_dm = wc_fill_dm_locked(&next.dm, &next.dmi, &next.fused_ts);
		next.fused_ts = g_fused_ts;
		next.accel_ts = g_accel_ts;
		next.gyro_ts = g_gyro_ts;
		next.mag_ts = g_mag_ts;
		next.last_gyro = g_vectors.last_gyro;
		next.magnetic = g_vectors.magnetic;
		next.epoch = g_motion_epoch;
		*heading = next.heading;
	}
	g_motion_publication = next;
	return next.have_heading;
}

static inline bool
wc_publication_recent_locked(const struct wc_motion_publication *published)
{
	const double max_age = g_heading_bridge_live ? 5.0 : 2.0;
	return published->have_heading && published->epoch == g_motion_epoch &&
		!g_gyro_unmapped && wc_recent(wc_ticks_to_sec(published->fused_ts), max_age) &&
		wc_recent(wc_ticks_to_sec(published->accel_ts), max_age) &&
		wc_recent(wc_ticks_to_sec(published->mag_ts), max_age) &&
		wc_recent(published->magnetic, max_age) &&
		(!(published->last_gyro > 0) ||
		 (published->gyro_ts && wc_recent(published->last_gyro, 0.25)));
}

static inline bool
wc_copy_published_heading_locked(struct waffle_cl_client_heading *heading)
{
	if (!wc_publication_recent_locked(&g_motion_publication)) return false;
	*heading = g_motion_publication.heading;
	return true;
}

static inline bool
wc_copy_published_dm_locked(struct waffle_cm_device_motion_arg *dm,
	struct waffle_cm_device_motion_internal_arg *dmi, uint64_t *ts_out)
{
	if (!g_motion_publication.have_dm ||
		!wc_publication_recent_locked(&g_motion_publication) ||
		!wc_recent(wc_ticks_to_sec(g_motion_publication.gyro_ts), 0.25)) return false;
	*dm = g_motion_publication.dm;
	*dmi = g_motion_publication.dmi;
	if (ts_out) *ts_out = g_motion_publication.fused_ts;
	return true;
}

static void
wc_orient_heading(id manager, struct waffle_cl_client_heading *ch)
{
	SEL orientation = sel_registerName("headingOrientation");
	if (!((BOOL (*)(id,SEL,SEL))objc_msgSend)(manager, sel_registerName("respondsToSelector:"), orientation)) return;
	long o = ((long (*)(id,SEL))objc_msgSend)(manager, orientation);
	double offset = o == 2 ? 180.0 : o == 3 ? 90.0 : o == 4 ? -90.0 : 0;
	ch->magneticHeading = fmod(ch->magneticHeading + offset + 360.0, 360.0);
	/* trueHeading stays -1: no declination observation is available. */
}

/* Sample actual delivery outside g_lock. No object addresses, coordinates
 * or wall time. Values are reported only by Compass. */
enum wc_route {
	WC_CL_CALLBACK, WC_CL_GET, WC_CL_NATIVE, WC_DM_CALLBACK,
	WC_DM_GET, WC_DM_NATIVE_CALLBACK, WC_DM_NATIVE_GET, WC_ROUTE_COUNT
};
static void
wc_note_route(enum wc_route route, id data)
{
	static unsigned counts[WC_ROUTE_COUNT];
	if (!data || strcmp(g_prog, "Compass")) return;
	unsigned count = __atomic_add_fetch(&counts[route], 1u, __ATOMIC_RELAXED);
	if (count != 1 && count % 100u != 0) return;
	SEL sel = sel_registerName(route <= WC_CL_NATIVE ? "magneticHeading" : "heading");
	Method m = class_getInstanceMethod(object_getClass(data), sel);
	char type[8] = {0};
	if (m) method_getReturnType(m, type, sizeof(type));
	double angle = -1;
	if (type[0] == 'd') angle = ((double (*)(id, SEL))objc_msgSend)(data, sel);
	int ddeg = (angle >= 0 && angle <= 360) ? (int)(angle * 10) : -1;
	char msg[144];
	snprintf(msg, sizeof(msg), "waffle_compass26(Compass): route_v1 path=%u count=%u h_ddeg=%d tick_ms=%llu\n",
	    (unsigned)route, count, ddeg, (unsigned long long)(wc_ticks_to_sec(mach_absolute_time())*1000));
	wc_log(msg);
}

static id
wc_alloc_heading_obj(const struct waffle_cl_client_heading *ch)
{
	Class cls = objc_getClass("CLHeading");
	if (!cls) return nil;
	id obj = ((id (*)(id, SEL))objc_msgSend)((id)cls, sel_registerName("alloc"));
	if (!obj) return nil;
	return ((id (*)(id, SEL, struct waffle_cl_client_heading))objc_msgSend)(
	    obj, sel_registerName("initWithClientHeading:"), *ch);
}

static id
wc_alloc_dm_obj(const struct waffle_cm_device_motion_arg *dm,
    const struct waffle_cm_device_motion_internal_arg *dmi, uint64_t ts_ticks)
{
	if (!(wc_ticks_to_sec(ts_ticks) > 0)) return nil;
	Class cls = objc_getClass("CMDeviceMotion");
	if (!cls) return nil;
	id obj = ((id (*)(id, SEL))objc_msgSend)((id)cls, sel_registerName("alloc"));
	if (!obj) return nil;
	double ts_s = wc_ticks_to_sec(ts_ticks);
	return ((id (*)(id, SEL, struct waffle_cm_device_motion_arg,
	    struct waffle_cm_device_motion_internal_arg, double))objc_msgSend)(
	    obj, sel_registerName("initWithDeviceMotion:internal:timestamp:"), *dm, *dmi, ts_s);
}

static id
wc_alloc_accel_obj(double ax_mps2, double ay_mps2, double az_mps2, uint64_t ts_ticks)
{
	if (g_acc_abi_kind == 0 || !(wc_ticks_to_sec(ts_ticks) > 0)) return nil;
	Class cls = objc_getClass("CMAccelerometerData");
	if (!cls) return nil;
	id obj = ((id (*)(id, SEL))objc_msgSend)((id)cls, sel_registerName("alloc"));
	if (!obj) return nil;
	/* CoreMotion CMAcceleration is in G's (negative gravity along +Z when face-up on table). */
	const double inv_g = -1.0 / 9.80665;
	double ts_s = wc_ticks_to_sec(ts_ticks);
	SEL s = sel_registerName("initWithAcceleration:andTimestamp:");
	if (g_acc_abi_kind == 1) {
		struct waffle_cm_vec3f a = { (float)(ax_mps2 * inv_g), (float)(ay_mps2 * inv_g), (float)(az_mps2 * inv_g) };
		return ((id (*)(id, SEL, struct waffle_cm_vec3f, double))objc_msgSend)(obj, s, a, ts_s);
	}
	struct waffle_cm_vec3d a = { ax_mps2 * inv_g, ay_mps2 * inv_g, az_mps2 * inv_g };
	return ((id (*)(id, SEL, struct waffle_cm_vec3d, double))objc_msgSend)(obj, s, a, ts_s);
}

static id
wc_alloc_gyro_obj(double gx_rads, double gy_rads, double gz_rads, uint64_t ts_ticks)
{
	if (g_gyr_abi_kind == 0 || !(wc_ticks_to_sec(ts_ticks) > 0)) return nil;
	Class cls = objc_getClass("CMGyroData");
	if (!cls) return nil;
	id obj = ((id (*)(id, SEL))objc_msgSend)((id)cls, sel_registerName("alloc"));
	if (!obj) return nil;
	double ts_s = wc_ticks_to_sec(ts_ticks);
	SEL s = sel_registerName("initWithRotationRate:andTimestamp:");
	if (g_gyr_abi_kind == 1) {
		struct waffle_cm_vec3f g = { (float)gx_rads, (float)gy_rads, (float)gz_rads };
		return ((id (*)(id, SEL, struct waffle_cm_vec3f, double))objc_msgSend)(obj, s, g, ts_s);
	}
	struct waffle_cm_vec3d g = { gx_rads, gy_rads, gz_rads };
	return ((id (*)(id, SEL, struct waffle_cm_vec3d, double))objc_msgSend)(obj, s, g, ts_s);
}

/*
 * Strict GNSS acceptance gate: only accept genuine satellite fixes (sv_used >= 3 or SATELLITE tech bit 0x1)
 * with valid horizontal accuracy <= 2000 m. Never inject country-centroid or coarse CellID guesses
 * (e.g. tech=0x2, sv_used=0, h_acc=1,634 km); let native iOS locationd handle Wi-Fi WPS / Cell indoors.
 */
static bool
wc_loc_is_acceptable(const struct waffle_modem_location *loc, float *hacc_out)
{
	if (!loc || loc->magic != ANNIBALE_MODEM_MAGIC || (loc->valid & 1u) == 0u || loc->seq == 0u) {
		return false;
	}
	double lat = 0.0, lon = 0.0;
	memcpy(&lat, &loc->lat_bits, sizeof(lat));
	memcpy(&lon, &loc->lon_bits, sizeof(lon));
	if (!isfinite(lat) || !isfinite(lon) || lat < -90.0 || lat > 90.0 || lon < -180.0 || lon > 180.0 ||
	    (lat == 0.0 && lon == 0.0)) {
		return false;
	}
	float hacc_f = -1.0f;
	if ((loc->valid & (1u << 2)) != 0u) {
		memcpy(&hacc_f, &loc->h_acc_bits, sizeof(hacc_f));
	}
	if (hacc_out) *hacc_out = hacc_f;
	bool has_sat = (loc->sv_used >= 3u) || ((loc->tech_mask & 1u) != 0u);
	bool acc_ok = isfinite(hacc_f) && hacc_f > 0.0f && hacc_f <= 2000.0f;
	return has_sat && acc_ok;
}

static id
wc_alloc_location_obj(const struct waffle_modem_location *loc)
{
	float hacc_f = -1.0f;
	if (!wc_loc_is_acceptable(loc, &hacc_f)) return nil;
	double lat = 0.0, lon = 0.0;
	float alt_f = 0.0f, vacc_f = -1.0f, spd_f = -1.0f, hdg_f = -1.0f;
	memcpy(&lat, &loc->lat_bits, sizeof(lat));
	memcpy(&lon, &loc->lon_bits, sizeof(lon));
	if ((loc->valid & (1u << 1)) != 0u) {
		memcpy(&alt_f, &loc->alt_bits, sizeof(alt_f));
		if (!isfinite(alt_f)) alt_f = 0.0f;
	}
	if ((loc->valid & (1u << 3)) != 0u) {
		memcpy(&vacc_f, &loc->v_acc_bits, sizeof(vacc_f));
		if (!isfinite(vacc_f) || vacc_f <= 0.0f) vacc_f = -1.0f;
	}
	if ((loc->valid & (1u << 4)) != 0u) {
		memcpy(&spd_f, &loc->speed_bits, sizeof(spd_f));
		if (!isfinite(spd_f) || spd_f < 0.0f) spd_f = -1.0f;
	}
	if ((loc->valid & (1u << 5)) != 0u) {
		memcpy(&hdg_f, &loc->heading_bits, sizeof(hdg_f));
		if (!isfinite(hdg_f) || hdg_f < 0.0f || hdg_f >= 360.0f) hdg_f = -1.0f;
	}
	Class date_cls = objc_getClass("NSDate");
	Class loc_cls = objc_getClass("CLLocation");
	if (!date_cls || !loc_cls) return nil;
	id ts = nil;
	if ((loc->valid & (1u << 6)) != 0u && loc->timestamp_utc_ms > 1000000000000ULL) {
		double sec = (double)loc->timestamp_utc_ms * 0.001;
		ts = ((id (*)(id, SEL, double))objc_msgSend)((id)date_cls,
		    sel_registerName("dateWithTimeIntervalSince1970:"), sec);
	}
	if (!ts) {
		ts = ((id (*)(id, SEL))objc_msgSend)((id)date_cls, sel_registerName("date"));
	}
	id obj = ((id (*)(id, SEL))objc_msgSend)((id)loc_cls, sel_registerName("alloc"));
	if (!obj) return nil;
	struct waffle_cl_coord2d coord = { lat, lon };
	return ((id (*)(id, SEL, struct waffle_cl_coord2d, double, double, double, double, double, id))objc_msgSend)(
	    obj,
	    sel_registerName("initWithCoordinate:altitude:horizontalAccuracy:verticalAccuracy:course:speed:timestamp:"),
	    coord, (double)alt_f, (double)hacc_f, (double)vacc_f, (double)hdg_f, (double)spd_f, ts);
}

static void
wc_dispatch_loc_to_mgr(id mgr, const struct waffle_modem_location *loc)
{
	if (!mgr || !loc) return;
	struct waffle_modem_location loc_copy = *loc;
	dispatch_queue_t q = wc_cl_queue_copy(mgr);
	((id (*)(id, SEL))objc_msgSend)(mgr, sel_registerName("retain"));
	dispatch_async(q, ^{
		float hacc_f = -1.0f;
		bool alive = false;
		if (wc_loc_is_acceptable(&loc_copy, &hacc_f)) {
			int64_t now_ms = wc_now_ms();
			os_unfair_lock_lock(&g_lock);
			for (unsigned j = 0; j < WC_MAX_MGRS; j++) {
				if (g_cl_loc_mgrs[j].key == (uintptr_t)mgr &&
				    wc_loc_should_deliver_locked(&g_cl_loc_mgrs[j], hacc_f, now_ms)) {
					alive = true;
					break;
				}
			}
			os_unfair_lock_unlock(&g_lock);
		}
		if (alive) {
			id del = ((id (*)(id, SEL))objc_msgSend)(mgr, sel_registerName("delegate"));
			if (del) {
				SEL cb_new = sel_registerName("locationManager:didUpdateLocations:");
				SEL cb_old = sel_registerName("locationManager:didUpdateToLocation:fromLocation:");
				BOOL has_new = ((BOOL (*)(id, SEL, SEL))objc_msgSend)(del, sel_registerName("respondsToSelector:"), cb_new);
				BOOL has_old = !has_new && ((BOOL (*)(id, SEL, SEL))objc_msgSend)(del, sel_registerName("respondsToSelector:"), cb_old);
				if (has_new || has_old) {
					id lobj = wc_alloc_location_obj(&loc_copy);
					if (lobj) {
						if (has_new) {
							Class arr_cls = objc_getClass("NSArray");
							if (arr_cls) {
								id arr = ((id (*)(id, SEL, id))objc_msgSend)((id)arr_cls, sel_registerName("arrayWithObject:"), lobj);
								if (arr) {
									((void (*)(id, SEL, id, id))objc_msgSend)(del, cb_new, mgr, arr);
								}
							}
						} else {
							((void (*)(id, SEL, id, id, id))objc_msgSend)(del, cb_old, mgr, lobj, nil);
						}
						((void (*)(id, SEL))objc_msgSend)(lobj, sel_registerName("release"));
					}
				}
			}
		}
		((void (*)(id, SEL))objc_msgSend)(mgr, sel_registerName("release"));
	});
	dispatch_release(q);
}

static void
wc_deliver_cm_table(struct wc_cm_entry *table, id (^make_obj)(void))
{
	/* One up-to-date fused object per manager while its queue is busy. Raw
	 * accelerometer/gyro handlers instead receive every sample in enqueue order. */
	bool coalesce = table == g_cm_mgrs;
	double now = wc_ticks_to_sec(mach_absolute_time());
	struct { uintptr_t key; uint64_t gen, motion_epoch; id queue; wc_cm_handler_t handler; } targets[WC_MAX_MGRS];
	unsigned n = 0;
	os_unfair_lock_lock(&g_lock);
	bool interested = false;
	for (unsigned i = 0; i < WC_MAX_MGRS; ++i) if (table[i].handler && table[i].native_until <= now) { interested = true; break; }
	os_unfair_lock_unlock(&g_lock);
	if (!interested) return;
	id object = make_obj();
	if (!object) return;
	os_unfair_lock_lock(&g_lock);
	for (unsigned i = 0; i < WC_MAX_MGRS; ++i) {
		struct wc_cm_entry *e = table + i;
		if (!e->key || !e->handler || e->native_until > now) continue;
		if (coalesce) {
			id old = e->latest;
			e->latest = ((id (*)(id, SEL))objc_msgSend)(object, sel_registerName("retain"));
			e->motion_epoch = g_motion_epoch;
			if (old) ((void (*)(id, SEL))objc_msgSend)(old, sel_registerName("release"));
			if (e->queued) continue;
			e->queued = true;
		}
		targets[n].key = e->key;
		targets[n].gen = e->generation;
		targets[n].motion_epoch = coalesce ? g_motion_epoch : g_stream_epoch[table == g_cm_acc_mgrs ? 0 : 1];
		targets[n].queue = ((id (*)(id, SEL))objc_msgSend)(e->queue, sel_registerName("retain"));
		targets[n++].handler = Block_copy(e->handler);
	}
	os_unfair_lock_unlock(&g_lock);
	for (unsigned i = 0; i < n; ++i) {
		uintptr_t key = targets[i].key;
		uint64_t gen = targets[i].gen, motion_epoch = targets[i].motion_epoch;
		id queue = targets[i].queue;
		wc_cm_handler_t handler = targets[i].handler;
		id raw = coalesce ? nil : ((id (*)(id, SEL))objc_msgSend)(object, sel_registerName("retain"));
		void (^deliver)(void) = ^{
			id data = nil;
			bool deliver_it = false;
			os_unfair_lock_lock(&g_lock);
			for (unsigned j = 0; j < WC_MAX_MGRS; ++j) {
				struct wc_cm_entry *e = table + j;
				if (e->key != key || e->generation != gen) continue;
				data = coalesce ? e->latest : raw;
				deliver_it = e->native_until <= wc_ticks_to_sec(mach_absolute_time()) &&
				    (coalesce ? (e->motion_epoch == g_motion_epoch && !g_gyro_unmapped && g_fused_ts) :
				    motion_epoch == g_stream_epoch[table == g_cm_acc_mgrs ? 0 : 1]);
				if (coalesce) { e->latest = nil; e->queued = false; }
				break;
			}
			os_unfair_lock_unlock(&g_lock);
			if (data && deliver_it) {
				if (coalesce) wc_note_route(WC_DM_CALLBACK, data);
				handler(data, nil);
			}
			id owned = coalesce ? data : raw;
			if (owned) ((void (*)(id, SEL))objc_msgSend)(owned, sel_registerName("release"));
			Block_release(handler);
		};
		SEL enqueue = sel_registerName("addOperationWithBlock:");
		if (queue && ((BOOL (*)(id, SEL, SEL))objc_msgSend)(queue, sel_registerName("respondsToSelector:"), enqueue))
			((void (*)(id, SEL, void (^)(void)))objc_msgSend)(queue, enqueue, deliver);
		else dispatch_async(dispatch_get_main_queue(), deliver);
		if (queue) ((void (*)(id, SEL))objc_msgSend)(queue, sel_registerName("release"));
	}
	((void (*)(id, SEL))objc_msgSend)(object, sel_registerName("release"));
}



/* Caller holds g_lock. The mapping epoch invalidates queued data from a
 * prior timing segment. Do not silently maintain a stale absolute snapshot. */
static void
wc_invalidate_motion_locked(unsigned mask)
{
	++g_motion_epoch;
	for (unsigned k = 0; k < 3; ++k) if (mask & (1u<<k)) ++g_stream_epoch[k];
	if (mask & 1u) { g_has_accel = false; g_accel_ts = 0; }
	if (mask & 2u) { g_has_gyro = false; g_gyro_ts = 0; g_gyro_unmapped = false; }
	if (mask & 4u) { g_has_mag = false; g_mag_ts = 0; }
	/* Independent accelerometer/magnetometer gaps invalidate their own
	 * observations and queued fused data, not a continuous gyro stream.
	 * Retain measured azimuth travel; only a gyro/whole-epoch break can
	 * erase its proof. No new fused snapshot until fresh sources return. */
	if (mask & 1u) ++g_heading_guard.accel_reset;
	if (mask & 2u) ++g_heading_guard.gyro_reset;
	if (mask & 4u) ++g_heading_guard.mag_reset;
	if (mask & 2u) memset(&g_vectors, 0, sizeof(g_vectors));
	else {
		if (mask & 5u) g_vectors.source_interrupted_since_output = true;
		if (mask & 1u) {
			g_vectors.ready = false;
			g_vectors.last_acc = g_vectors.quiet_time = 0;
		}
		if (mask & 4u) { g_vectors.valid = false; g_vectors.magnetic = 0; }
	}
	g_fused_ts = 0;
	g_heading_init = false;
}

/* Returns true only when this event has a verified AP-domain timestamp for
 * publication. Raw-valid unmapped gyro events still predict internally;
 * they cannot advance AP timestamps or publish a fused snapshot. */
static bool
wc_consume_motion_locked(unsigned k, const struct wc_timed_event *event, const double v[3], double t)
{
	uint64_t ts = event->sample.received_at;
	/* An excessive measured gyro interval invalidates the fused epoch and
	 * queued callbacks even if a later mapped sample itself is valid. */
	if (k == 1 && event->dt > 0.25) wc_invalidate_motion_locked(3u);
	if (!event->ap_valid || !(t > 0)) {
		if (k == 1) {
			if (!g_gyro_unmapped) { ++g_motion_epoch; ++g_stream_epoch[1]; }
			g_has_gyro = false; g_gyro_ts = 0; g_fused_ts = 0;
			g_gyro_unmapped = true;
			if (event->raw_valid && event->dt <= 0.25)
				wc_predict_unmapped(&g_vectors, v, event->dt);
			else if (event->dt > 0.25) {
				memset(&g_vectors, 0, sizeof(g_vectors)); g_heading_init = false;
			}
		} else {
			g_vectors.source_interrupted_since_output = true;
			/* Suppress publication until remapped. A continuous raw clock
			 * permits keeping the prior prediction, never applying this
			 * observation or advancing its freshness timestamp. */
			bool continuous = event->raw_valid && !event->discontinuity &&
			    event->dt > 0 && event->dt <= 0.05;
			if (k == 0) {
				g_has_accel = false; g_accel_ts = 0;
				if (!continuous) g_vectors.ready = false;
			} else {
				g_has_mag = false; g_mag_ts = 0;
				if (!continuous) { g_vectors.valid = false; g_vectors.magnetic = 0; }
			}
			++g_motion_epoch;
			++g_stream_epoch[k];
			g_fused_ts = 0;
		}
		return false;
	}
	if (k == 0) {
		g_ax=v[0]; g_ay=v[1]; g_az=v[2]; g_accel_ts=ts; g_has_accel=true;
	} else if (k == 1) {
		g_gx=v[0]; g_gy=v[1]; g_gz=v[2]; g_gyro_ts=ts; g_has_gyro=true;
		g_gyro_unmapped = false;
		if (event->dt > 0.25) {
			memset(&g_vectors, 0, sizeof(g_vectors));
			g_heading_init = false;
		}
	} else {
		g_mx=v[0]; g_my=v[1]; g_mz=v[2]; g_mag_ts=ts; g_has_mag=true;
	}
	/* If gyro is currently unmapped, valid raw accel/gyro callbacks still
	 * have their own timestamps. Defer cross-sensor corrections until a
	 * mapped gyro re-establishes the fusion clock. */
	if (!g_gyro_unmapped) {
		wc_update_vectors_timed(&g_vectors, t, k==1 ? v : NULL, k==0 ? v : NULL, k==2 ? v : NULL,
		    k==1 ? event->dt : 0.0);
		if (ts > g_fused_ts) g_fused_ts = ts;
	}
	return true;
}

static void *
wc_reader_thread(void *arg __unused)
{
	int fd = open(ANNIBALE_SENSORS_DEVICE, O_RDONLY | O_NONBLOCK);
	int mfd = -1;
	struct wc_timed_reader reader = {0};
	unsigned loc_tick = 0;
	uint64_t delivered_ts = 0;
	unsigned heading_count = 0;
	double fifo_prev_poll = 0, fifo_max_poll_gap = 0, fifo_last_diag = 0;
	uint64_t fifo_last_faults = 0;
	bool logged_sensor_ok = false;

	for (;;) {
		os_unfair_lock_lock(&g_lock);
		unsigned active = wc_active_count_locked();
		unsigned loc_active = wc_loc_active_count_locked();
		unsigned imu_active = wc_imu_active_count_locked();
		bool fast = imu_active > 0;
		bool heading_active = false;
		for (unsigned i = 0; !heading_active && i < WC_MAX_MGRS; i++)
			heading_active = g_cl_mgrs[i].key != 0;
		if (active == 0) {
			wc_invalidate_motion_locked(7);
			g_reader_running = false;
			os_unfair_lock_unlock(&g_lock);
			break;
		}
		os_unfair_lock_unlock(&g_lock);

		unsigned loc_div = (fast || heading_active) ? 100u : 10u; /* ~0.5 s */
		if (loc_active > 0 && (loc_tick++ % loc_div) == 0u) {
			if (mfd < 0) {
				mfd = open(ANNIBALE_MODEM_DEVICE, O_RDONLY | O_NONBLOCK);
			}
			if (mfd >= 0) {
				struct waffle_modem_location mloc;
				memset(&mloc, 0, sizeof(mloc));
				if (ioctl(mfd, ANNIBALE_MODEM_IOC_GET_LOCATION, &mloc) == 0 &&
				    mloc.magic == ANNIBALE_MODEM_MAGIC &&
				    (mloc.valid & 1u) != 0u &&
				    mloc.seq != 0u) {
					static uint32_t s_seen_seq;
					float hacc_f = -1.0f;
					bool accept = wc_loc_is_acceptable(&mloc, &hacc_f);
					if (mloc.seq != s_seen_seq) {
						s_seen_seq = mloc.seq;
						char buf[160];
						snprintf(buf, sizeof(buf),
						    "waffle-compass26(%s): loc seq=%u status=%u tech=%#x sv_used=%u h_acc_m=%d %s\n",
						    g_prog, mloc.seq, mloc.status, mloc.tech_mask, mloc.sv_used,
						    isfinite(hacc_f) ? (int)hacc_f : -1,
						    accept ? "ACCEPT(gnss)" : "REJECT(non-gnss/coarse)");
						wc_log(buf);
					}
					if (accept) {
						id ltargets[WC_MAX_MGRS];
						unsigned nlt = 0;
						int64_t now_ms = wc_now_ms();
						os_unfair_lock_lock(&g_lock);
						g_last_loc = mloc;
						g_has_loc = true;
						for (unsigned i = 0; i < WC_MAX_MGRS; i++) {
							if (g_cl_loc_mgrs[i].key != 0 && g_cl_loc_mgrs[i].mgr != nil &&
							    g_cl_loc_mgrs[i].delivered_seq != mloc.seq &&
							    wc_loc_should_deliver_locked(&g_cl_loc_mgrs[i], hacc_f, now_ms)) {
								g_cl_loc_mgrs[i].delivered_seq = mloc.seq;
								ltargets[nlt++] = ((id (*)(id, SEL))objc_msgSend)(
								    g_cl_loc_mgrs[i].mgr, sel_registerName("retain"));
							}
						}
						os_unfair_lock_unlock(&g_lock);
						for (unsigned i = 0; i < nlt; i++) {
							wc_dispatch_loc_to_mgr(ltargets[i], &mloc);
							((void (*)(id, SEL))objc_msgSend)(ltargets[i], sel_registerName("release"));
						}
					}
				}
			}
		}

		if (fd < 0) {
			fd = open(ANNIBALE_SENSORS_DEVICE, O_RDONLY | O_NONBLOCK);
		}
		bool imu_updated = false;
		if (fd >= 0 && (imu_active || heading_active)) {
			struct wc_timed_window rows[3];
			unsigned idx[3] = {0};
			bool reopen = false;
			double fifo_now = wc_ticks_to_sec(mach_absolute_time());
			if (fifo_prev_poll > 0 && fifo_now > fifo_prev_poll)
				fifo_max_poll_gap = fmax(fifo_max_poll_gap, fifo_now-fifo_prev_poll);
			fifo_prev_poll = fifo_now;
			unsigned reset = wc_timed_read(fd, &reader, rows, &reopen);
			if (reopen) { close(fd); fd = -1; }
			if (reset) {
				os_unfair_lock_lock(&g_lock);
				wc_invalidate_motion_locked(reset);
				os_unfair_lock_unlock(&g_lock);
			}
			int k;
			bool updated = false;
			struct wc_timed_event event;
			while ((k = wc_timed_next(&reader, rows, idx, g_tb.numer, g_tb.denom, &event)) >= 0) {
				uint64_t ts = event.sample.received_at;
				double t = wc_ticks_to_sec(ts), v[3];
				for (int i = 0; i < 3; ++i) v[i] = event.sample.sensor_xyz_milli[i] * 0.001;
				os_unfair_lock_lock(&g_lock);
				if (event.discontinuity && !(reset & (1u<<k))) wc_invalidate_motion_locked(1u<<k);
				reset &= ~(1u<<k);
				bool mapped = wc_consume_motion_locked((unsigned)k, &event, v, t);
				os_unfair_lock_unlock(&g_lock);
				if (!mapped) continue;
				updated = true;
				if (k < 2) imu_updated = true;
				const double x=v[0], y=v[1], z=v[2];
				if (k == 0 && imu_active && g_acc_abi_kind)
					wc_deliver_cm_table(g_cm_acc_mgrs, ^id{ return wc_alloc_accel_obj(x,y,z,ts); });
				if (k == 1 && imu_active && g_gyr_abi_kind)
					wc_deliver_cm_table(g_cm_gyr_mgrs, ^id{ return wc_alloc_gyro_obj(x,y,z,ts); });
			}
			/* Report only aggregate receiver causes. Rate limit independently
			 * of valid headings so a long outage does not hide its reason.
			 * Never log raw records, coordinates, or sequence histories here. */
			if (heading_active && fifo_now > 0 && !strcmp(g_prog, "Compass")) {
				const struct wc_fifo_diag *d = &reader.diag;
				uint64_t faults = d->generation_changes + d->reopens;
				for (unsigned sk = 0; sk < 3; sk++)
					faults += d->lost[sk] + d->seq_skip[sk] + d->wire_gap[sk] +
					    d->raw_missing[sk] + d->raw_backwards[sk] + d->long_dt[sk] +
					    d->protocol[sk] + d->io_error[sk];
				if (!fifo_last_diag || fifo_now-fifo_last_diag >= 10.0 ||
				    (faults != fifo_last_faults && fifo_now-fifo_last_diag >= 2.0)) {
					for (unsigned sk = 0; sk < 3; sk++) {
						char msg[256];
						int nn = snprintf(msg, sizeof(msg),
						    "waffle_compass26(Compass): fifo_v1 s=%u lost=%llu seq=%llu wire=%llu raw=%llu back=%llu dt=%llu ap=%llu full=%llu max=%u\n",
						    sk, (unsigned long long)d->lost[sk], (unsigned long long)d->seq_skip[sk],
						    (unsigned long long)d->wire_gap[sk], (unsigned long long)d->raw_missing[sk],
						    (unsigned long long)d->raw_backwards[sk], (unsigned long long)d->long_dt[sk],
						    (unsigned long long)d->ap_unmapped[sk], (unsigned long long)d->full[sk],
						    d->max_window[sk]);
						if (nn > 0 && (unsigned)nn < sizeof(msg)) wc_log(msg);
					}
					char msg[256];
					int nn = snprintf(msg, sizeof(msg),
					    "waffle_compass26(Compass): fifo_epoch_v1 gen=%llu reopen=%llu defer=%llu pollmax_ms=%u proto=%llu/%llu/%llu io=%llu/%llu/%llu\n",
					    (unsigned long long)d->generation_changes, (unsigned long long)d->reopens,
					    (unsigned long long)d->deferred, (unsigned)fmin(600000.0, fifo_max_poll_gap*1000.0),
					    (unsigned long long)d->protocol[0], (unsigned long long)d->protocol[1],
					    (unsigned long long)d->protocol[2], (unsigned long long)d->io_error[0],
					    (unsigned long long)d->io_error[1], (unsigned long long)d->io_error[2]);
					if (nn > 0 && (unsigned)nn < sizeof(msg)) wc_log(msg);
					fifo_last_diag = fifo_now;
					fifo_last_faults = faults;
				}
			}
			if (updated && !logged_sensor_ok) {
				logged_sensor_ok = true;
				wc_log(reader.mode == WC_V2 ? "waffle_compass26: S/14 source-clock IMU FIFO" :
				    reader.mode == WC_SNAPSHOT ? "waffle_compass26: legacy snapshot transport" :
				    "waffle_compass26: S/12 ordered AP-time IMU FIFO transport");
			}
			if (updated) {
				struct waffle_cl_client_heading ch;
				id targets[WC_MAX_MGRS];
				unsigned nt = 0;
				bool have_h = false;

				os_unfair_lock_lock(&g_lock);
				have_h = wc_publish_motion_locked(&ch);
				if (have_h && g_heading_abi_ok) {
					for (unsigned i = 0; i < WC_MAX_MGRS; i++) {
						if (g_cl_mgrs[i].key != 0 && g_cl_mgrs[i].mgr != nil) {
							g_cl_mgrs[i].latest = ch;
							g_cl_mgrs[i].has_heading = true;
							g_cl_mgrs[i].heading_epoch = g_motion_epoch;
							if (g_cl_mgrs[i].heading_queued) continue;
							g_cl_mgrs[i].heading_queued = true;
							targets[nt++] = ((id (*)(id, SEL))objc_msgSend)(
							    g_cl_mgrs[i].mgr, sel_registerName("retain"));
						}
					}
				}
				double residual = g_vectors.yaw_residual;
				double gyro_z = g_gz;
				bool has_gyro = g_has_gyro, quiet = g_vectors.still_time >= 0.2;
				struct wc_heading_guard_stats guard = g_heading_guard;
				os_unfair_lock_unlock(&g_lock);

				if (have_h && nt > 0 && g_heading_abi_ok) {
					if (++heading_count == 1 || heading_count % 1000u == 0 ||
					    (heading_count % 50u == 0 && !strcmp(g_prog, "Compass"))) {
						char msg[192];
						snprintf(msg, sizeof(msg), "waffle_compass26(%s): heading batches=%u listeners=%u gyro=%d h_ddeg=%d err_ddeg=%d quiet=%d gz_mrad=%d\n",
						    g_prog, heading_count, nt, has_gyro, (int)(ch.magneticHeading*10),
						    (int)(residual*1800/M_PI), quiet, (int)(gyro_z*1000));
						wc_log(msg);
						if (!strcmp(g_prog, "Compass")) {
							char guard_msg[256];
							snprintf(guard_msg, sizeof(guard_msg),
							    "waffle_compass26(Compass): guard_v1 covered=%llu uncovered=%llu stale_gyro=%llu accel_reset=%llu gyro_reset=%llu mag_reset=%llu\n",
							    (unsigned long long)guard.covered_long, (unsigned long long)guard.uncovered_long,
							    (unsigned long long)guard.gyro_stale, (unsigned long long)guard.accel_reset,
							    (unsigned long long)guard.gyro_reset, (unsigned long long)guard.mag_reset);
							wc_log(guard_msg);
						}
					}
					for (unsigned i = 0; i < nt; i++) {
						id mgr = targets[i];
						dispatch_queue_t q = wc_cl_queue_copy(mgr);
						dispatch_async(q, ^{
							struct waffle_cl_client_heading ch_copy;
							bool alive = false;
							os_unfair_lock_lock(&g_lock);
							for (unsigned j = 0; j < WC_MAX_MGRS; j++) {
								if (g_cl_mgrs[j].key == (uintptr_t)mgr) {
									ch_copy = g_cl_mgrs[j].latest;
									g_cl_mgrs[j].heading_queued = false;
									alive = g_cl_mgrs[j].heading_epoch == g_motion_epoch &&
									    !g_gyro_unmapped && g_fused_ts;
									break;
								}
							}
							os_unfair_lock_unlock(&g_lock);
							if (alive) {
								id del = ((id (*)(id, SEL))objc_msgSend)(mgr, sel_registerName("delegate"));
								SEL cb = sel_registerName("locationManager:didUpdateHeading:");
								if (del && ((BOOL (*)(id, SEL, SEL))objc_msgSend)(del, sel_registerName("respondsToSelector:"), cb)) {
									wc_orient_heading(mgr, &ch_copy);
									id hobj = wc_alloc_heading_obj(&ch_copy);
									if (hobj) {
										wc_note_route(WC_CL_CALLBACK, hobj);
										((void (*)(id, SEL, id, id))objc_msgSend)(del, cb, mgr, hobj);
										((void (*)(id, SEL))objc_msgSend)(hobj, sel_registerName("release"));
									}
								}
							}
							((void (*)(id, SEL))objc_msgSend)(mgr, sel_registerName("release"));
						});
						dispatch_release(q);
					}
				} else {
					for (unsigned i = 0; i < nt; i++) {
						((void (*)(id, SEL))objc_msgSend)(targets[i], sel_registerName("release"));
					}
				}
			}
		}

		if (imu_updated && g_dm_abi_ok && imu_active) {
			struct waffle_cm_device_motion_arg dm;
			struct waffle_cm_device_motion_internal_arg dmi;
			uint64_t dm_ts = 0;
			os_unfair_lock_lock(&g_lock);
			bool have_dm = wc_copy_published_dm_locked(&dm, &dmi, &dm_ts);
			os_unfair_lock_unlock(&g_lock);
			if (have_dm && dm_ts > delivered_ts) {
				delivered_ts = dm_ts;
				struct waffle_cm_device_motion_arg dm_c = dm;
				struct waffle_cm_device_motion_internal_arg dmi_c = dmi;
				wc_deliver_cm_table(g_cm_mgrs, ^id{
					return wc_alloc_dm_obj(&dm_c, &dmi_c, dm_ts);
				});
			}
		}
		usleep((fast || heading_active) ? 5000 : 50000);
	}
	if (fd >= 0) close(fd);
	if (mfd >= 0) close(mfd);
	return NULL;
}

static void
wc_maybe_spawn_reader(void)
{
	bool spawn = false;
	os_unfair_lock_lock(&g_lock);
	if (!g_reader_running && wc_active_count_locked() > 0) {
		g_reader_running = true;
		spawn = true;
	}
	os_unfair_lock_unlock(&g_lock);
	if (spawn) {
		pthread_t th;
		if (pthread_create(&th, NULL, wc_reader_thread, NULL) == 0) {
			pthread_detach(th);
		} else {
			os_unfair_lock_lock(&g_lock);
			g_reader_running = false;
			os_unfair_lock_unlock(&g_lock);
		}
	}
}

/* ---- CoreLocation private queue capture hooks ---- */

static id
wc_cl_init_bid_q(id self, SEL cmd, id bid, id del, dispatch_queue_t queue)
{
	id r = g_orig_cl_init_bid_q ?
	    ((id (*)(id, SEL, id, id, dispatch_queue_t))g_orig_cl_init_bid_q)(self, cmd, bid, del, queue) : nil;
	if (r && queue) wc_cl_queue_record(r, queue);
	return r;
}

static id
wc_cl_init_bpath_q(id self, SEL cmd, id bpath, id del, dispatch_queue_t queue)
{
	id r = g_orig_cl_init_bpath_q ?
	    ((id (*)(id, SEL, id, id, dispatch_queue_t))g_orig_cl_init_bpath_q)(self, cmd, bpath, del, queue) : nil;
	if (r && queue) wc_cl_queue_record(r, queue);
	return r;
}

static id
wc_cl_init_bundle_q(id self, SEL cmd, id bundle, id del, dispatch_queue_t queue)
{
	id r = g_orig_cl_init_bundle_q ?
	    ((id (*)(id, SEL, id, id, dispatch_queue_t))g_orig_cl_init_bundle_q)(self, cmd, bundle, del, queue) : nil;
	if (r && queue) wc_cl_queue_record(r, queue);
	return r;
}

static id
wc_cl_init_silo(id self, SEL cmd, id bid, id bpath, id wid, id obid, id del, id silo)
{
	id r = g_orig_cl_init_silo ?
	    ((id (*)(id, SEL, id, id, id, id, id, id))g_orig_cl_init_silo)(self, cmd, bid, bpath, wid, obid, del, silo) : nil;
	if (r && silo) {
		SEL qsel = sel_registerName("queue");
		if (((BOOL (*)(id, SEL, SEL))objc_msgSend)(silo, sel_registerName("respondsToSelector:"), qsel)) {
			dispatch_queue_t q = ((dispatch_queue_t (*)(id, SEL))objc_msgSend)(silo, qsel);
			if (q) wc_cl_queue_record(r, q);
		}
	}
	return r;
}

/* ---- CoreLocation hooks ---- */

static BOOL
wc_cl_cls_avail(id self, SEL cmd)
{
	if (g_heading_abi_ok && access(ANNIBALE_SENSORS_DEVICE, R_OK) == 0) return YES;
	return g_orig_cl_cls_avail ? ((BOOL (*)(id, SEL))g_orig_cl_cls_avail)(self, cmd) : NO;
}

static BOOL
wc_cl_inst_avail(id self, SEL cmd)
{
	if (g_heading_abi_ok && access(ANNIBALE_SENSORS_DEVICE, R_OK) == 0) return YES;
	return g_orig_cl_inst_avail ? ((BOOL (*)(id, SEL))g_orig_cl_inst_avail)(self, cmd) : NO;
}

static void
wc_cl_start(id self, SEL cmd)
{
	if (g_orig_cl_start) ((void (*)(id, SEL))g_orig_cl_start)(self, cmd);
	if (!g_heading_abi_ok || !self) return;
	bool readable = access(ANNIBALE_SENSORS_DEVICE, R_OK) == 0;
	os_unfair_lock_lock(&g_lock);
	g_sensors_readable_cached = readable;
	int slot = -1;
	for (unsigned i = 0; i < WC_MAX_MGRS; i++) {
		if (g_cl_mgrs[i].key == (uintptr_t)self) { slot = (int)i; break; }
		if (slot < 0 && g_cl_mgrs[i].key == 0) slot = (int)i;
	}
	if (slot >= 0) {
		g_cl_mgrs[slot].key = (uintptr_t)self;
		g_cl_mgrs[slot].mgr = self;
		g_cl_mgrs[slot].native_seen = false;
	}
	os_unfair_lock_unlock(&g_lock);
	wc_maybe_spawn_reader();
}

static void
wc_cl_detach(id self)
{
	os_unfair_lock_lock(&g_lock);
	bool any = false;
	for (unsigned i = 0; i < WC_MAX_MGRS; i++) {
		if (g_cl_mgrs[i].key == (uintptr_t)self) {
			g_cl_mgrs[i].key = 0;
			g_cl_mgrs[i].heading_queued = false;
			g_cl_mgrs[i].has_heading = false;
			g_cl_mgrs[i].mgr = nil;
			g_cl_mgrs[i].native_seen = false;
		} else if (g_cl_mgrs[i].key != 0) {
			any = true;
		}
	}
	if (!any) {
		g_heading_bridge_live = false;
	}
	os_unfair_lock_unlock(&g_lock);
}

static void
wc_cl_stop(id self, SEL cmd)
{
	wc_cl_detach(self);
	if (g_orig_cl_stop) ((void (*)(id, SEL))g_orig_cl_stop)(self, cmd);
}

static void
wc_cl_loc_track(id self)
{
	if (!g_loc_hooked || !self) return;
	struct waffle_modem_location cached;
	bool send_now = false;
	os_unfair_lock_lock(&g_lock);
	int slot = -1;
	for (unsigned i = 0; i < WC_MAX_MGRS; i++) {
		if (g_cl_loc_mgrs[i].key == (uintptr_t)self) { slot = (int)i; break; }
		if (slot < 0 && g_cl_loc_mgrs[i].key == 0) slot = (int)i;
	}
	if (slot >= 0) {
		bool is_new = (g_cl_loc_mgrs[slot].key != (uintptr_t)self);
		g_cl_loc_mgrs[slot].key = (uintptr_t)self;
		g_cl_loc_mgrs[slot].mgr = self;
		g_cl_loc_mgrs[slot].native_seen = false;
		g_cl_loc_mgrs[slot].delivered_seq = 0;
		if (is_new) {
			g_cl_loc_mgrs[slot].native_hacc = -1.0;
			g_cl_loc_mgrs[slot].native_ts_ms = 0;
		}
		float cached_hacc = -1.0f;
		if (g_has_loc && g_last_loc.seq != 0u &&
		    wc_loc_is_acceptable(&g_last_loc, &cached_hacc) &&
		    wc_loc_should_deliver_locked(&g_cl_loc_mgrs[slot], cached_hacc, wc_now_ms())) {
			cached = g_last_loc;
			g_cl_loc_mgrs[slot].delivered_seq = cached.seq;
			send_now = true;
		}
	}
	os_unfair_lock_unlock(&g_lock);
	wc_maybe_spawn_reader();
	if (send_now) {
		wc_dispatch_loc_to_mgr(self, &cached);
	}
}

static void
wc_cl_loc_detach(id self)
{
	os_unfair_lock_lock(&g_lock);
	for (unsigned i = 0; i < WC_MAX_MGRS; i++) {
		if (g_cl_loc_mgrs[i].key == (uintptr_t)self) {
			g_cl_loc_mgrs[i].key = 0;
			g_cl_loc_mgrs[i].mgr = nil;
			g_cl_loc_mgrs[i].native_seen = false;
			g_cl_loc_mgrs[i].delivered_seq = 0;
			g_cl_loc_mgrs[i].native_hacc = -1.0;
			g_cl_loc_mgrs[i].native_ts_ms = 0;
		}
	}
	os_unfair_lock_unlock(&g_lock);
}

static BOOL
wc_cl_loc_enabled(id self, SEL cmd)
{
	BOOL orig = g_orig_cl_loc_enabled ? ((BOOL (*)(id, SEL))g_orig_cl_loc_enabled)(self, cmd) : NO;
	if (orig) return YES;
	return access(ANNIBALE_MODEM_DEVICE, R_OK) == 0 ? YES : NO;
}

static void
wc_cl_on_loc_evt(id self, SEL cmd, id evt, BOOL force_mm, unsigned long type)
{
	static bool s_logged_native;
	if (g_orig_cl_on_loc_evt) {
		((void (*)(id, SEL, id, BOOL, unsigned long))g_orig_cl_on_loc_evt)(self, cmd, evt, force_mm, type);
	}
	if (self) {
		double native_hacc = -1.0;
		id loc_obj = g_orig_cl_loc ? ((id (*)(id, SEL))g_orig_cl_loc)(self, sel_registerName("location")) : nil;
		if (loc_obj != nil) {
			SEL hacc_sel = sel_registerName("horizontalAccuracy");
			if (((BOOL (*)(id, SEL, SEL))objc_msgSend)(loc_obj, sel_registerName("respondsToSelector:"), hacc_sel)) {
				double h = ((double (*)(id, SEL))objc_msgSend)(loc_obj, hacc_sel);
				if (isfinite(h) && h > 0.0) {
					native_hacc = h;
				}
			}
		}
		int64_t now_ms = wc_now_ms();
		os_unfair_lock_lock(&g_lock);
		for (unsigned i = 0; i < WC_MAX_MGRS; i++) {
			if (g_cl_loc_mgrs[i].key == (uintptr_t)self) {
				g_cl_loc_mgrs[i].native_hacc = native_hacc;
				g_cl_loc_mgrs[i].native_ts_ms = now_ms;
			}
		}
		os_unfair_lock_unlock(&g_lock);
		if (!s_logged_native) {
			s_logged_native = true;
			char buf[160];
			snprintf(buf, sizeof(buf),
			    "waffle-compass26(%s): native locationd fix received (h_acc_m=%d) — GNSS refinement active\n",
			    g_prog, native_hacc > 0.0 ? (int)native_hacc : -1);
			wc_log(buf);
		}
	}
}

static void
wc_cl_on_loc_err(id self, SEL cmd, id evt)
{
	os_unfair_lock_lock(&g_lock);
	bool have = g_has_loc;
	os_unfair_lock_unlock(&g_lock);
	if (have) return;
	if (g_orig_cl_loc_err) ((void (*)(id, SEL, id))g_orig_cl_loc_err)(self, cmd, evt);
}

static void
wc_cl_start_loc(id self, SEL cmd)
{
	if (g_orig_cl_start_loc) ((void (*)(id, SEL))g_orig_cl_start_loc)(self, cmd);
	wc_cl_loc_track(self);
}

static void
wc_cl_start_loc_prompt(id self, SEL cmd)
{
	if (g_orig_cl_start_loc_prompt) ((void (*)(id, SEL))g_orig_cl_start_loc_prompt)(self, cmd);
	wc_cl_loc_track(self);
}

static void
wc_cl_req_loc(id self, SEL cmd)
{
	if (g_orig_cl_req_loc) ((void (*)(id, SEL))g_orig_cl_req_loc)(self, cmd);
	wc_cl_loc_track(self);
}

static void
wc_cl_stop_loc(id self, SEL cmd)
{
	wc_cl_loc_detach(self);
	if (g_orig_cl_stop_loc) ((void (*)(id, SEL))g_orig_cl_stop_loc)(self, cmd);
}

static id
wc_cl_loc_get(id self, SEL cmd)
{
	id orig = g_orig_cl_loc ? ((id (*)(id, SEL))g_orig_cl_loc)(self, cmd) : nil;
	if (orig != nil) return orig;
	struct waffle_modem_location copy;
	bool have = false;
	os_unfair_lock_lock(&g_lock);
	if (g_has_loc) {
		copy = g_last_loc;
		have = true;
	}
	os_unfair_lock_unlock(&g_lock);
	if (have) {
		id obj = wc_alloc_location_obj(&copy);
		if (obj) return ((id (*)(id, SEL))objc_msgSend)(obj, sel_registerName("autorelease"));
	}
	return nil;
}

static void
wc_cl_dealloc(id self, SEL cmd)
{
	wc_cl_detach(self);
	wc_cl_loc_detach(self);
	wc_cl_queue_forget(self);
	if (g_orig_cl_dealloc) ((void (*)(id, SEL))g_orig_cl_dealloc)(self, cmd);
}

static void
wc_cl_on_evt(id self, SEL cmd, id evt)
{
	/* Suppress CoreLocation's frozen 0.0° dummy heading events whenever the
	 * live sensor bridge is active or armed on readable sensor hardware, so
	 * transient sample gaps/rebases never snap Compass back to due North. */
	os_unfair_lock_lock(&g_lock);
	bool suppress = false;
	if (g_heading_abi_ok) {
		bool have_mag = !g_gyro_unmapped && g_fused_ts && g_has_mag && g_vectors.valid &&
		    wc_recent(wc_ticks_to_sec(g_mag_ts), 0.3) && wc_recent(g_vectors.magnetic, 0.3);
		bool mgr_tracked = false;
		for (unsigned i = 0; i < WC_MAX_MGRS; i++) {
			if (g_cl_mgrs[i].key != 0) { mgr_tracked = true; break; }
		}
		suppress = have_mag || g_heading_bridge_live || (mgr_tracked && g_sensors_readable_cached);
	}
	os_unfair_lock_unlock(&g_lock);
	if (suppress) return;
	if (g_orig_cl_on_evt) ((void (*)(id, SEL, id))g_orig_cl_on_evt)(self, cmd, evt);
}

static id
wc_cl_get(id self, SEL cmd)
{
	if (g_heading_abi_ok) {
		struct waffle_cl_client_heading ch;
		bool ok = false, block_dummy = false;
		os_unfair_lock_lock(&g_lock);
		/* The reader unlocks between records. Never spend its angular
		 * budget from a getter observing a partially drained batch. */
		bool tracked = false;
		for (unsigned i = 0; i < WC_MAX_MGRS; i++) {
			if (g_cl_mgrs[i].key != (uintptr_t)self) continue;
			tracked = true;
			if (g_cl_mgrs[i].has_heading) {
				ch = g_cl_mgrs[i].latest;
				ok = true;
			}
			break;
		}
		block_dummy = g_heading_bridge_live || g_sensors_readable_cached;
		if (!tracked) ok = wc_copy_published_heading_locked(&ch);
		os_unfair_lock_unlock(&g_lock);
		if (ok) {
			wc_orient_heading(self, &ch);
			id obj = wc_alloc_heading_obj(&ch);
			if (obj) wc_note_route(WC_CL_GET, obj);
			if (obj) return ((id (*)(id, SEL))objc_msgSend)(obj, sel_registerName("autorelease"));
		}
		if (block_dummy) return nil;
	}
	id native = g_orig_cl_get ? ((id (*)(id, SEL))g_orig_cl_get)(self, cmd) : nil;
	wc_note_route(WC_CL_NATIVE, native);
	return native;
}

/* ---- CoreMotion 9-DoF DeviceMotion + Raw Accel/Gyro hooks ---- */

static void
wc_cm_table_track(struct wc_cm_entry *table, id self, id queue, wc_cm_handler_t handler)
{
	if (!self) return;
	id new_q = queue ? ((id (*)(id, SEL))objc_msgSend)(queue, sel_registerName("retain")) : nil;
	wc_cm_handler_t new_h = handler ? Block_copy(handler) : NULL;
	id old_q = nil, old_data = nil;
	wc_cm_handler_t old_h = NULL;

	os_unfair_lock_lock(&g_lock);
	int slot = -1;
	for (unsigned i = 0; i < WC_MAX_MGRS; i++) {
		if (table[i].key == (uintptr_t)self) { slot = (int)i; break; }
		if (slot < 0 && table[i].key == 0) slot = (int)i;
	}
	if (slot >= 0) {
		old_q = table[slot].queue;
		old_data = table[slot].latest;
		table[slot].latest = nil;
		table[slot].queued = false;
		table[slot].native_until = 0;
		++table[slot].generation;
		old_h = table[slot].handler;
		table[slot].key = (uintptr_t)self;
		table[slot].queue = new_q;
		table[slot].handler = new_h;
		table[slot].native_seen = false;
		new_q = nil;
		new_h = NULL;
	}
	os_unfair_lock_unlock(&g_lock);

	if (old_data) ((void (*)(id, SEL))objc_msgSend)(old_data, sel_registerName("release"));
	if (old_h) Block_release(old_h);
	if (old_q) ((void (*)(id, SEL))objc_msgSend)(old_q, sel_registerName("release"));
	if (new_h) Block_release(new_h);
	if (new_q) ((void (*)(id, SEL))objc_msgSend)(new_q, sel_registerName("release"));
	wc_maybe_spawn_reader();
}

static void
wc_cm_table_detach(struct wc_cm_entry *table, id self)
{
	id old_q = nil, old_data = nil;
	wc_cm_handler_t old_h = NULL;

	os_unfair_lock_lock(&g_lock);
	for (unsigned i = 0; i < WC_MAX_MGRS; i++) {
		if (table[i].key == (uintptr_t)self) {
			old_q = table[i].queue;
			old_data = table[i].latest;
			table[i].latest = nil;
			table[i].queued = false;
			table[i].native_until = 0;
			++table[i].generation;
			old_h = table[i].handler;
			table[i].key = 0;
			table[i].queue = nil;
			table[i].handler = NULL;
			table[i].native_seen = false;
			break;
		}
	}
	os_unfair_lock_unlock(&g_lock);

	if (old_data) ((void (*)(id, SEL))objc_msgSend)(old_data, sel_registerName("release"));
	if (old_h) Block_release(old_h);
	if (old_q) ((void (*)(id, SEL))objc_msgSend)(old_q, sel_registerName("release"));
}

static BOOL
wc_cm_avail(id self, SEL cmd)
{
	if (g_dm_abi_ok && access(ANNIBALE_SENSORS_DEVICE, R_OK) == 0) return YES;
	return g_orig_cm_avail ? ((BOOL (*)(id, SEL))g_orig_cm_avail)(self, cmd) : NO;
}

static BOOL
wc_cm_acc_avail(id self, SEL cmd)
{
	if (g_acc_abi_kind != 0 && access(ANNIBALE_SENSORS_DEVICE, R_OK) == 0) return YES;
	return g_orig_cm_acc_avail ? ((BOOL (*)(id, SEL))g_orig_cm_acc_avail)(self, cmd) : NO;
}

static BOOL
wc_cm_gyr_avail(id self, SEL cmd)
{
	if (g_gyr_abi_kind != 0 && access(ANNIBALE_SENSORS_DEVICE, R_OK) == 0) return YES;
	return g_orig_cm_gyr_avail ? ((BOOL (*)(id, SEL))g_orig_cm_gyr_avail)(self, cmd) : NO;
}

static BOOL
wc_cm_mag_avail(id self, SEL cmd)
{
	if (access(ANNIBALE_SENSORS_DEVICE, R_OK) == 0) return YES;
	return g_orig_cm_mag_avail ? ((BOOL (*)(id, SEL))g_orig_cm_mag_avail)(self, cmd) : NO;
}

static uint64_t
wc_cm_frames(id self, SEL cmd)
{
	uint64_t orig = g_orig_cm_frames ? ((uint64_t (*)(id, SEL))g_orig_cm_frames)(self, cmd) : 0ULL;
	return (g_dm_abi_ok && access(ANNIBALE_SENSORS_DEVICE, R_OK) == 0) ? (orig | 4u) : orig;
}

static BOOL
wc_cm_active_in_table(struct wc_cm_entry *table, id self, SEL cmd, IMP orig)
{
	if (orig && ((BOOL (*)(id, SEL))orig)(self, cmd)) return YES;
	bool tracked = false;
	os_unfair_lock_lock(&g_lock);
	for (unsigned i = 0; i < WC_MAX_MGRS; i++) {
		if (table[i].key == (uintptr_t)self && !table[i].native_seen) {
			tracked = true;
			break;
		}
	}
	os_unfair_lock_unlock(&g_lock);
	return tracked && access(ANNIBALE_SENSORS_DEVICE, R_OK) == 0;
}

static IMP g_orig_cm_active;
static BOOL wc_cm_active(id self, SEL cmd)
{
	return wc_cm_active_in_table(g_cm_mgrs, self, cmd, g_orig_cm_active);
}

static IMP g_orig_cm_acc_active;
static BOOL wc_cm_acc_active(id self, SEL cmd)
{
	return wc_cm_active_in_table(g_cm_acc_mgrs, self, cmd, g_orig_cm_acc_active);
}

static IMP g_orig_cm_gyr_active;
static BOOL wc_cm_gyr_active(id self, SEL cmd)
{
	return wc_cm_active_in_table(g_cm_gyr_mgrs, self, cmd, g_orig_cm_gyr_active);
}

/* Prefer a real, fresh native update. Keep the fallback reader alive so that
 * loss of native delivery can recover without resubscribing. */
static wc_cm_handler_t
wc_observe_native(struct wc_cm_entry *table, uintptr_t key, wc_cm_handler_t handler)
{
	if (!handler) return NULL;
	uint64_t generation = 0;
	os_unfair_lock_lock(&g_lock);
	for (unsigned i = 0; i < WC_MAX_MGRS; ++i)
		if (table[i].key == key) { generation = table[i].generation; break; }
	os_unfair_lock_unlock(&g_lock);
	if (!generation) return NULL;
	return Block_copy(^(id data, id error) {
		bool live = false;
		double now = wc_ticks_to_sec(mach_absolute_time());
		SEL stamp = sel_registerName("timestamp");
		bool fresh = data && !error && ((BOOL (*)(id,SEL,SEL))objc_msgSend)(data,sel_registerName("respondsToSelector:"),stamp)
		    && wc_recent(((double (*)(id,SEL))objc_msgSend)(data,stamp), 0.25);
		os_unfair_lock_lock(&g_lock);
		for (unsigned i = 0; i < WC_MAX_MGRS; ++i) {
			if (table[i].key != key || table[i].generation != generation) continue;
			live = true;
			if (fresh) table[i].native_until = now + 0.20;
			break;
		}
		os_unfair_lock_unlock(&g_lock);
		if (live && (fresh || error)) {
			if (table == g_cm_mgrs && fresh) wc_note_route(WC_DM_NATIVE_CALLBACK, data);
			handler(data,error);
		}
	});
}

static void wc_cm_start(id self, SEL cmd) { if (g_orig_cm_start) ((void (*)(id, SEL))g_orig_cm_start)(self, cmd); if (g_dm_abi_ok) wc_cm_table_track(g_cm_mgrs, self, nil, NULL); }
static void wc_cm_start_ref(id self, SEL cmd, uint64_t ref_frame)
{
	if (g_orig_cm_start_ref) ((void (*)(id,SEL,uint64_t))g_orig_cm_start_ref)(self,cmd,ref_frame);
	if (g_dm_abi_ok && ref_frame == 4) wc_cm_table_track(g_cm_mgrs,self,nil,NULL);
	else wc_cm_table_detach(g_cm_mgrs,self);
}
static void wc_cm_start_q(id self, SEL cmd, id queue, wc_cm_handler_t handler)
{
	bool bridge = g_dm_abi_ok;
	if (bridge) wc_cm_table_track(g_cm_mgrs,self,queue,handler);
	else wc_cm_table_detach(g_cm_mgrs,self);
	if (g_orig_cm_start_q) {
		wc_cm_handler_t h = bridge ? wc_observe_native(g_cm_mgrs, (uintptr_t)self, handler) : NULL;
		((void (*)(id,SEL,id,wc_cm_handler_t))g_orig_cm_start_q)(self,cmd,queue,h ? h : handler);
		if (h) Block_release(h);
	}
}
static void wc_cm_start_ref_q(id self, SEL cmd, uint64_t ref_frame, id queue, wc_cm_handler_t handler)
{
	bool bridge = g_dm_abi_ok && ref_frame == 4;
	if (bridge) wc_cm_table_track(g_cm_mgrs,self,queue,handler);
	else wc_cm_table_detach(g_cm_mgrs,self);
	if (g_orig_cm_start_ref_q) {
		wc_cm_handler_t h = bridge ? wc_observe_native(g_cm_mgrs, (uintptr_t)self, handler) : NULL;
		((void (*)(id,SEL,uint64_t,id,wc_cm_handler_t))g_orig_cm_start_ref_q)(self,cmd,ref_frame,queue,h ? h : handler);
		if (h) Block_release(h);
	}
}
static void wc_cm_stop(id self, SEL cmd) { wc_cm_table_detach(g_cm_mgrs, self); if (g_orig_cm_stop) ((void (*)(id, SEL))g_orig_cm_stop)(self, cmd); }

static void wc_cm_acc_start(id self, SEL cmd) { if (g_orig_cm_acc_start) ((void (*)(id, SEL))g_orig_cm_acc_start)(self, cmd); if (g_acc_abi_kind) wc_cm_table_track(g_cm_acc_mgrs, self, nil, NULL); }
static void wc_cm_acc_start_q(id self, SEL cmd, id queue, wc_cm_handler_t handler)
{
	bool bridge = g_acc_abi_kind;
	if (bridge) wc_cm_table_track(g_cm_acc_mgrs,self,queue,handler);
	else wc_cm_table_detach(g_cm_acc_mgrs,self);
	if (g_orig_cm_acc_start_q) {
		wc_cm_handler_t h = bridge ? wc_observe_native(g_cm_acc_mgrs, (uintptr_t)self, handler) : NULL;
		((void (*)(id,SEL,id,wc_cm_handler_t))g_orig_cm_acc_start_q)(self,cmd,queue,h ? h : handler);
		if (h) Block_release(h);
	}
}
static void wc_cm_acc_stop(id self, SEL cmd) { wc_cm_table_detach(g_cm_acc_mgrs, self); if (g_orig_cm_acc_stop) ((void (*)(id, SEL))g_orig_cm_acc_stop)(self, cmd); }

static void wc_cm_gyr_start(id self, SEL cmd) { if (g_orig_cm_gyr_start) ((void (*)(id, SEL))g_orig_cm_gyr_start)(self, cmd); if (g_gyr_abi_kind) wc_cm_table_track(g_cm_gyr_mgrs, self, nil, NULL); }
static void wc_cm_gyr_start_q(id self, SEL cmd, id queue, wc_cm_handler_t handler)
{
	bool bridge = g_gyr_abi_kind;
	if (bridge) wc_cm_table_track(g_cm_gyr_mgrs,self,queue,handler);
	else wc_cm_table_detach(g_cm_gyr_mgrs,self);
	if (g_orig_cm_gyr_start_q) {
		wc_cm_handler_t h = bridge ? wc_observe_native(g_cm_gyr_mgrs, (uintptr_t)self, handler) : NULL;
		((void (*)(id,SEL,id,wc_cm_handler_t))g_orig_cm_gyr_start_q)(self,cmd,queue,h ? h : handler);
		if (h) Block_release(h);
	}
}
static void wc_cm_gyr_stop(id self, SEL cmd) { wc_cm_table_detach(g_cm_gyr_mgrs, self); if (g_orig_cm_gyr_stop) ((void (*)(id, SEL))g_orig_cm_gyr_stop)(self, cmd); }

static void
wc_cm_dealloc(id self, SEL cmd)
{
	wc_cm_table_detach(g_cm_mgrs, self);
	wc_cm_table_detach(g_cm_acc_mgrs, self);
	wc_cm_table_detach(g_cm_gyr_mgrs, self);
	if (g_orig_cm_dealloc) ((void (*)(id, SEL))g_orig_cm_dealloc)(self, cmd);
}

static id
wc_cm_dm(id self, SEL cmd)
{
	if (g_dm_abi_ok && self) {
		struct waffle_cm_device_motion_arg dm;
		struct waffle_cm_device_motion_internal_arg dmi;
		uint64_t ts = 0;
		os_unfair_lock_lock(&g_lock);
		bool tracked = false;
		for (unsigned i = 0; i < WC_MAX_MGRS; ++i)
			if (g_cm_mgrs[i].key == (uintptr_t)self) { tracked = true; break; }
		bool ok = tracked && wc_copy_published_dm_locked(&dm, &dmi, &ts);
		os_unfair_lock_unlock(&g_lock);
		if (ok) {
			id obj = wc_alloc_dm_obj(&dm, &dmi, ts);
			if (obj) wc_note_route(WC_DM_GET, obj);
			if (obj) return ((id (*)(id, SEL))objc_msgSend)(obj, sel_registerName("autorelease"));
		}
	}
	id native = g_orig_cm_dm ? ((id (*)(id, SEL))g_orig_cm_dm)(self, cmd) : nil;
	wc_note_route(WC_DM_NATIVE_GET, native);
	return native;
}

static id
wc_cm_acc_data(id self, SEL cmd)
{
	if (g_acc_abi_kind && self) {
		double ax, ay, az;
		uint64_t ts;
		os_unfair_lock_lock(&g_lock);
		bool ok = g_has_accel && g_accel_ts && wc_recent(wc_ticks_to_sec(g_accel_ts), 0.25);
		ax = g_ax; ay = g_ay; az = g_az; ts = g_accel_ts;
		os_unfair_lock_unlock(&g_lock);
		if (ok) {
			id obj = wc_alloc_accel_obj(ax, ay, az, ts);
			if (obj) return ((id (*)(id, SEL))objc_msgSend)(obj, sel_registerName("autorelease"));
		}
	}
	return g_orig_cm_acc_data ? ((id (*)(id, SEL))g_orig_cm_acc_data)(self, cmd) : nil;
}

static id
wc_cm_gyr_data(id self, SEL cmd)
{
	if (g_gyr_abi_kind && self) {
		double gx, gy, gz;
		uint64_t ts;
		os_unfair_lock_lock(&g_lock);
		bool ok = g_has_gyro && g_gyro_ts && wc_recent(wc_ticks_to_sec(g_gyro_ts), 0.25);
		gx = g_gx; gy = g_gy; gz = g_gz; ts = g_gyro_ts;
		os_unfair_lock_unlock(&g_lock);
		if (ok) {
			id obj = wc_alloc_gyro_obj(gx, gy, gz, ts);
			if (obj) return ((id (*)(id, SEL))objc_msgSend)(obj, sel_registerName("autorelease"));
		}
	}
	return g_orig_cm_gyr_data ? ((id (*)(id, SEL))g_orig_cm_gyr_data)(self, cmd) : nil;
}

static void
wc_swizzle(Class cls, const char *sel_name, IMP rep, IMP *orig, bool is_class)
{
	SEL s = sel_registerName(sel_name);
	Method m = is_class ? class_getClassMethod(cls, s) : class_getInstanceMethod(cls, s);
	if (m) {
		if (orig) *orig = method_getImplementation(m);
		IMP prev = method_setImplementation(m, rep);
		if (orig) *orig = prev;
	}
}

static void
wc_try_hook_all(void)
{
	Class cl_mgr = objc_getClass("CLLocationManager");
	if (!g_cl_init_hooked && cl_mgr) {
		g_cl_init_hooked = true;
		wc_swizzle(cl_mgr, "initWithEffectiveBundleIdentifier:delegate:onQueue:", (IMP)wc_cl_init_bid_q, &g_orig_cl_init_bid_q, false);
		wc_swizzle(cl_mgr, "initWithEffectiveBundlePath:delegate:onQueue:", (IMP)wc_cl_init_bpath_q, &g_orig_cl_init_bpath_q, false);
		wc_swizzle(cl_mgr, "initWithEffectiveBundle:delegate:onQueue:", (IMP)wc_cl_init_bundle_q, &g_orig_cl_init_bundle_q, false);
		wc_swizzle(cl_mgr, "initWithEffectiveBundleIdentifier:bundlePath:websiteIdentifier:originalBundleIdentifier:delegate:silo:",
		    (IMP)wc_cl_init_silo, &g_orig_cl_init_silo, false);
	}
	if (!g_cl_hooked && cl_mgr) {
		Class hdg = objc_getClass("CLHeading");
		Method m = hdg ? class_getInstanceMethod(hdg, sel_registerName("initWithClientHeading:")) : NULL;
		if (m && wc_verify_heading_abi(method_getTypeEncoding(m))) {
			g_heading_abi_ok = true;
			g_cl_hooked = true;
			wc_swizzle(cl_mgr, "headingAvailable", (IMP)wc_cl_cls_avail, &g_orig_cl_cls_avail, true);
			wc_swizzle(cl_mgr, "headingAvailable", (IMP)wc_cl_inst_avail, &g_orig_cl_inst_avail, false);
			wc_swizzle(cl_mgr, "startUpdatingHeading", (IMP)wc_cl_start, &g_orig_cl_start, false);
			wc_swizzle(cl_mgr, "stopUpdatingHeading", (IMP)wc_cl_stop, &g_orig_cl_stop, false);
			wc_swizzle(cl_mgr, "heading", (IMP)wc_cl_get, &g_orig_cl_get, false);
			wc_swizzle(cl_mgr, "onClientEventHeading:", (IMP)wc_cl_on_evt, &g_orig_cl_on_evt, false);
			if (!g_loc_hooked) {
				wc_swizzle(cl_mgr, "dealloc", (IMP)wc_cl_dealloc, &g_orig_cl_dealloc, false);
			}
			char msg[128];
			snprintf(msg, sizeof(msg), "waffle_compass26(%s): CoreLocation heading bridge armed (abi88)\n", g_prog);
			wc_log(msg);
		}
	}
	if (!g_loc_hooked && cl_mgr) {
		Class loc = objc_getClass("CLLocation");
		if (loc &&
		    class_getInstanceMethod(loc, sel_registerName("initWithCoordinate:altitude:horizontalAccuracy:verticalAccuracy:course:speed:timestamp:"))) {
			g_loc_hooked = true;
			wc_swizzle(cl_mgr, "locationServicesEnabled", (IMP)wc_cl_loc_enabled, &g_orig_cl_loc_enabled, true);
			wc_swizzle(cl_mgr, "startUpdatingLocation", (IMP)wc_cl_start_loc, &g_orig_cl_start_loc, false);
			wc_swizzle(cl_mgr, "startUpdatingLocationWithPrompt", (IMP)wc_cl_start_loc_prompt, &g_orig_cl_start_loc_prompt, false);
			wc_swizzle(cl_mgr, "stopUpdatingLocation", (IMP)wc_cl_stop_loc, &g_orig_cl_stop_loc, false);
			wc_swizzle(cl_mgr, "requestLocation", (IMP)wc_cl_req_loc, &g_orig_cl_req_loc, false);
			wc_swizzle(cl_mgr, "location", (IMP)wc_cl_loc_get, &g_orig_cl_loc, false);
			wc_swizzle(cl_mgr, "onClientEventLocation:forceMapMatching:type:", (IMP)wc_cl_on_loc_evt, &g_orig_cl_on_loc_evt, false);
			wc_swizzle(cl_mgr, "onClientEventLocationError:", (IMP)wc_cl_on_loc_err, &g_orig_cl_loc_err, false);
			if (!g_cl_hooked) {
				wc_swizzle(cl_mgr, "dealloc", (IMP)wc_cl_dealloc, &g_orig_cl_dealloc, false);
			}
			char msg[128];
			snprintf(msg, sizeof(msg), "waffle_compass26(%s): CoreLocation GNSS bridge armed (native-yielding, real-auth)\n", g_prog);
			wc_log(msg);
		}
	}
	if (!g_cm_hooked) {
		Class mgr = objc_getClass("CMMotionManager");
		Class dm = objc_getClass("CMDeviceMotion");
		Method m = dm ? class_getInstanceMethod(dm, sel_registerName("initWithDeviceMotion:internal:timestamp:")) : NULL;
		if (mgr && m && wc_verify_dm_abi(method_getTypeEncoding(m))) {
			g_dm_abi_ok = true;
			g_cm_hooked = true;
			Class acc_cls = objc_getClass("CMAccelerometerData");
			Method am = acc_cls ? class_getInstanceMethod(acc_cls, sel_registerName("initWithAcceleration:andTimestamp:")) : NULL;
			g_acc_abi_kind = am ? wc_verify_vec3_ts_abi(method_getTypeEncoding(am)) : 0;
			Class gyr_cls = objc_getClass("CMGyroData");
			Method gm = gyr_cls ? class_getInstanceMethod(gyr_cls, sel_registerName("initWithRotationRate:andTimestamp:")) : NULL;
			g_gyr_abi_kind = gm ? wc_verify_vec3_ts_abi(method_getTypeEncoding(gm)) : 0;

			wc_swizzle(mgr, "isDeviceMotionActive", (IMP)wc_cm_active, &g_orig_cm_active, false);
			wc_swizzle(mgr, "isDeviceMotionAvailable", (IMP)wc_cm_avail, &g_orig_cm_avail, false);
			wc_swizzle(mgr, "availableAttitudeReferenceFrames", (IMP)wc_cm_frames, &g_orig_cm_frames, true);
			wc_swizzle(mgr, "startDeviceMotionUpdates", (IMP)wc_cm_start, &g_orig_cm_start, false);
			wc_swizzle(mgr, "startDeviceMotionUpdatesUsingReferenceFrame:", (IMP)wc_cm_start_ref, &g_orig_cm_start_ref, false);
			wc_swizzle(mgr, "startDeviceMotionUpdatesToQueue:withHandler:", (IMP)wc_cm_start_q, &g_orig_cm_start_q, false);
			wc_swizzle(mgr, "startDeviceMotionUpdatesUsingReferenceFrame:toQueue:withHandler:", (IMP)wc_cm_start_ref_q, &g_orig_cm_start_ref_q, false);
			wc_swizzle(mgr, "stopDeviceMotionUpdates", (IMP)wc_cm_stop, &g_orig_cm_stop, false);
			wc_swizzle(mgr, "deviceMotion", (IMP)wc_cm_dm, &g_orig_cm_dm, false);

			wc_swizzle(mgr, "isAccelerometerActive", (IMP)wc_cm_acc_active, &g_orig_cm_acc_active, false);
			wc_swizzle(mgr, "isAccelerometerAvailable", (IMP)wc_cm_acc_avail, &g_orig_cm_acc_avail, false);
			wc_swizzle(mgr, "startAccelerometerUpdates", (IMP)wc_cm_acc_start, &g_orig_cm_acc_start, false);
			wc_swizzle(mgr, "startAccelerometerUpdatesToQueue:withHandler:", (IMP)wc_cm_acc_start_q, &g_orig_cm_acc_start_q, false);
			wc_swizzle(mgr, "stopAccelerometerUpdates", (IMP)wc_cm_acc_stop, &g_orig_cm_acc_stop, false);
			wc_swizzle(mgr, "accelerometerData", (IMP)wc_cm_acc_data, &g_orig_cm_acc_data, false);

			wc_swizzle(mgr, "isGyroActive", (IMP)wc_cm_gyr_active, &g_orig_cm_gyr_active, false);
			wc_swizzle(mgr, "isGyroAvailable", (IMP)wc_cm_gyr_avail, &g_orig_cm_gyr_avail, false);
			wc_swizzle(mgr, "startGyroUpdates", (IMP)wc_cm_gyr_start, &g_orig_cm_gyr_start, false);
			wc_swizzle(mgr, "startGyroUpdatesToQueue:withHandler:", (IMP)wc_cm_gyr_start_q, &g_orig_cm_gyr_start_q, false);
			wc_swizzle(mgr, "stopGyroUpdates", (IMP)wc_cm_gyr_stop, &g_orig_cm_gyr_stop, false);
			wc_swizzle(mgr, "gyroData", (IMP)wc_cm_gyr_data, &g_orig_cm_gyr_data, false);
			wc_swizzle(mgr, "isMagnetometerAvailable", (IMP)wc_cm_mag_avail, &g_orig_cm_mag_avail, false);

			wc_swizzle(mgr, "dealloc", (IMP)wc_cm_dealloc, &g_orig_cm_dealloc, false);
			char msg[160];
			snprintf(msg, sizeof(msg), "waffle_compass26(%s): CoreMotion 9-DoF+raw IMU armed (acc_abi=%d gyr_abi=%d)\n",
			    g_prog, g_acc_abi_kind, g_gyr_abi_kind);
			wc_log(msg);
		}
	}
}

/* ---- Cellular HTTP/3+QUIC opt-out & bounded zero-PII completion diagnostics ---- */

#define WC_NET_LOG_LIMIT 24u

static IMP g_orig_nsusc_default, g_orig_nsusc_ephemeral, g_orig_nsusc_bg;
static IMP g_orig_nsus_datatask, g_orig_nsus_datatask_cb;
static IMP g_orig_nsus_upload_data, g_orig_nsus_upload_data_cb;
static IMP g_orig_nsmur_init_url, g_orig_nsmur_set_url;
static IMP g_orig_task_did_finish;
static bool g_net_fix_armed, g_net_is_geod, g_net_is_diag, g_task_finish_hooked;
static volatile uint32_t g_net_log_cnt = 0u;

static void
wc_disable_cfg_http3(id cfg)
{
	if (!cfg) return;
	SEL s_resp = sel_registerName("respondsToSelector:");
	SEL s_h3 = sel_registerName("set_allowsHTTP3:");
	SEL s_q = sel_registerName("set_allowsQUIC:");
	if (((BOOL (*)(id, SEL, SEL))objc_msgSend)(cfg, s_resp, s_h3)) {
		((void (*)(id, SEL, BOOL))objc_msgSend)(cfg, s_h3, NO);
	}
	if (((BOOL (*)(id, SEL, SEL))objc_msgSend)(cfg, s_resp, s_q)) {
		((void (*)(id, SEL, BOOL))objc_msgSend)(cfg, s_q, NO);
	}
	if (g_net_is_geod) {
		SEL s_cell = sel_registerName("setAllowsCellularAccess:");
		SEL s_exp = sel_registerName("setAllowsExpensiveNetworkAccess:");
		if (((BOOL (*)(id, SEL, SEL))objc_msgSend)(cfg, s_resp, s_cell)) {
			((void (*)(id, SEL, BOOL))objc_msgSend)(cfg, s_cell, YES);
		}
		if (((BOOL (*)(id, SEL, SEL))objc_msgSend)(cfg, s_resp, s_exp)) {
			((void (*)(id, SEL, BOOL))objc_msgSend)(cfg, s_exp, YES);
		}
	}
}

static void
wc_disable_req_http3(id req)
{
	if (!req) return;
	SEL s_resp = sel_registerName("respondsToSelector:");
	SEL s_h3 = sel_registerName("setAssumesHTTP3Capable:");
	SEL s_q = sel_registerName("set_allowsQUIC:");
	if (((BOOL (*)(id, SEL, SEL))objc_msgSend)(req, s_resp, s_h3)) {
		((void (*)(id, SEL, BOOL))objc_msgSend)(req, s_h3, NO);
	}
	if (((BOOL (*)(id, SEL, SEL))objc_msgSend)(req, s_resp, s_q)) {
		((void (*)(id, SEL, BOOL))objc_msgSend)(req, s_q, NO);
	}
}

static id
wc_nsusc_default(id self, SEL cmd)
{
	id cfg = g_orig_nsusc_default ? ((id (*)(id, SEL))g_orig_nsusc_default)(self, cmd) : nil;
	wc_disable_cfg_http3(cfg);
	return cfg;
}

static id
wc_nsusc_ephemeral(id self, SEL cmd)
{
	id cfg = g_orig_nsusc_ephemeral ? ((id (*)(id, SEL))g_orig_nsusc_ephemeral)(self, cmd) : nil;
	wc_disable_cfg_http3(cfg);
	return cfg;
}

static id
wc_nsusc_bg(id self, SEL cmd, id ident)
{
	id cfg = g_orig_nsusc_bg ? ((id (*)(id, SEL, id))g_orig_nsusc_bg)(self, cmd, ident) : nil;
	wc_disable_cfg_http3(cfg);
	return cfg;
}

static id
wc_nsmur_init_url(id self, SEL cmd, id url, uintptr_t policy, double timeout)
{
	id r = g_orig_nsmur_init_url ?
	    ((id (*)(id, SEL, id, uintptr_t, double))g_orig_nsmur_init_url)(self, cmd, url, policy, timeout) : nil;
	if (r) {
		wc_disable_req_http3(r);
	}
	return r;
}

static void
wc_nsmur_set_url(id self, SEL cmd, id url)
{
	if (g_orig_nsmur_set_url) {
		((void (*)(id, SEL, id))g_orig_nsmur_set_url)(self, cmd, url);
	}
	wc_disable_req_http3(self);
}

static void
wc_copy_nsstr_utf8(id nsstr, char *dst, size_t cap)
{
	if (!dst || cap == 0u) return;
	dst[0] = '\0';
	if (!nsstr) return;
	SEL s_utf8 = sel_registerName("UTF8String");
	if (!((BOOL (*)(id, SEL, SEL))objc_msgSend)(nsstr, sel_registerName("respondsToSelector:"), s_utf8)) {
		return;
	}
	const char *p = ((const char *(*)(id, SEL))objc_msgSend)(nsstr, s_utf8);
	if (p) strlcpy(dst, p, cap);
}

struct wc_net_meta {
	char host[72];
	char path[48];
};

static void
wc_extract_req_host_path(id req, struct wc_net_meta *meta)
{
	memset(meta, 0, sizeof(*meta));
	strlcpy(meta->host, "none", sizeof(meta->host));
	if (!req) return;
	SEL s_resp = sel_registerName("respondsToSelector:");
	SEL s_url = sel_registerName("URL");
	if (!((BOOL (*)(id, SEL, SEL))objc_msgSend)(req, s_resp, s_url)) return;
	id url = ((id (*)(id, SEL))objc_msgSend)(req, s_url);
	if (!url) return;
	SEL s_host = sel_registerName("host");
	SEL s_path = sel_registerName("path");
	if (((BOOL (*)(id, SEL, SEL))objc_msgSend)(url, s_resp, s_host)) {
		id h = ((id (*)(id, SEL))objc_msgSend)(url, s_host);
		if (h) wc_copy_nsstr_utf8(h, meta->host, sizeof(meta->host));
	}
	if (((BOOL (*)(id, SEL, SEL))objc_msgSend)(url, s_resp, s_path)) {
		id p = ((id (*)(id, SEL))objc_msgSend)(url, s_path);
		if (p) {
			wc_copy_nsstr_utf8(p, meta->path, sizeof(meta->path));
			char *cut = strpbrk(meta->path, "?#");
			if (cut) *cut = '\0';
		}
	}
}

static void
wc_log_net_completion(const struct wc_net_meta *meta, id resp, unsigned long long bytes, id err)
{
	SEL s_resp = sel_registerName("respondsToSelector:");
	long http_st = 0L;
	if (resp && ((BOOL (*)(id, SEL, SEL))objc_msgSend)(resp, s_resp, sel_registerName("statusCode"))) {
		http_st = (long)((intptr_t (*)(id, SEL))objc_msgSend)(resp, sel_registerName("statusCode"));
	}
	char edom[48] = "none";
	long ecode = 0L;
	if (err && ((BOOL (*)(id, SEL, SEL))objc_msgSend)(err, s_resp, sel_registerName("code"))) {
		ecode = (long)((intptr_t (*)(id, SEL))objc_msgSend)(err, sel_registerName("code"));
		if (((BOOL (*)(id, SEL, SEL))objc_msgSend)(err, s_resp, sel_registerName("domain"))) {
			id d = ((id (*)(id, SEL))objc_msgSend)(err, sel_registerName("domain"));
			if (d) wc_copy_nsstr_utf8(d, edom, sizeof(edom));
		}
	}
	char lbuf[240];
	snprintf(lbuf, sizeof(lbuf),
	    "waffle_compass26(%s): net host=%.64s path=%.40s http=%ld bytes=%llu err=%.40s:%ld\n",
	    g_prog, meta->host, meta->path, http_st, bytes, edom, ecode);
	wc_log(lbuf);
}

static id
wc_nsus_datatask(id self, SEL cmd, id req)
{
	wc_disable_req_http3(req);
	id task = g_orig_nsus_datatask ? ((id (*)(id, SEL, id))g_orig_nsus_datatask)(self, cmd, req) : nil;
	wc_disable_req_http3(task);
	return task;
}

static id
wc_nsus_datatask_cb(id self, SEL cmd, id req, id cb)
{
	if (!g_orig_nsus_datatask_cb) return nil;
	wc_disable_req_http3(req);
	if (!g_net_is_diag || g_task_finish_hooked || !cb ||
	    __atomic_load_n(&g_net_log_cnt, __ATOMIC_RELAXED) >= WC_NET_LOG_LIMIT) {
		id task = ((id (*)(id, SEL, id, id))g_orig_nsus_datatask_cb)(self, cmd, req, cb);
		wc_disable_req_http3(task);
		return task;
	}
	struct wc_net_meta meta;
	wc_extract_req_host_path(req, &meta);
	typedef void (^wc_dt_cb_t)(id data, id resp, id err);
	wc_dt_cb_t orig_cb = (wc_dt_cb_t)Block_copy(cb);
	__block int cb_done = 0;
	wc_dt_cb_t wrapped = ^(id data, id resp, id err) {
		if (__atomic_load_n(&g_net_log_cnt, __ATOMIC_RELAXED) < WC_NET_LOG_LIMIT &&
		    __atomic_fetch_add(&g_net_log_cnt, 1u, __ATOMIC_RELAXED) < WC_NET_LOG_LIMIT) {
			unsigned long long dlen = 0ULL;
			if (data && ((BOOL (*)(id, SEL, SEL))objc_msgSend)(data,
			    sel_registerName("respondsToSelector:"), sel_registerName("length"))) {
				dlen = (unsigned long long)((uintptr_t (*)(id, SEL))objc_msgSend)(data, sel_registerName("length"));
			}
			wc_log_net_completion(&meta, resp, dlen, err);
		}
		if (__atomic_exchange_n(&cb_done, 1, __ATOMIC_ACQ_REL) == 0 && orig_cb) {
			orig_cb(data, resp, err);
			Block_release(orig_cb);
		}
	};
	id task = ((id (*)(id, SEL, id, id))g_orig_nsus_datatask_cb)(self, cmd, req, (id)wrapped);
	wc_disable_req_http3(task);
	return task;
}

static id
wc_nsus_upload_data(id self, SEL cmd, id req, id body)
{
	wc_disable_req_http3(req);
	id task = g_orig_nsus_upload_data ? ((id (*)(id, SEL, id, id))g_orig_nsus_upload_data)(self, cmd, req, body) : nil;
	wc_disable_req_http3(task);
	return task;
}

static id
wc_nsus_upload_data_cb(id self, SEL cmd, id req, id body, id cb)
{
	wc_disable_req_http3(req);
	id task = g_orig_nsus_upload_data_cb ?
	    ((id (*)(id, SEL, id, id, id))g_orig_nsus_upload_data_cb)(self, cmd, req, body, cb) : nil;
	wc_disable_req_http3(task);
	return task;
}

static void
wc_task_did_finish(id self, SEL cmd, id err)
{
	if (g_net_is_diag && self &&
	    __atomic_load_n(&g_net_log_cnt, __ATOMIC_RELAXED) < WC_NET_LOG_LIMIT &&
	    __atomic_fetch_add(&g_net_log_cnt, 1u, __ATOMIC_RELAXED) < WC_NET_LOG_LIMIT) {
		SEL s_resp = sel_registerName("respondsToSelector:");
		id req = nil;
		SEL s_cur = sel_registerName("currentRequest");
		SEL s_orig = sel_registerName("originalRequest");
		if (((BOOL (*)(id, SEL, SEL))objc_msgSend)(self, s_resp, s_cur)) {
			req = ((id (*)(id, SEL))objc_msgSend)(self, s_cur);
		}
		if (!req && ((BOOL (*)(id, SEL, SEL))objc_msgSend)(self, s_resp, s_orig)) {
			req = ((id (*)(id, SEL))objc_msgSend)(self, s_orig);
		}
		struct wc_net_meta meta;
		wc_extract_req_host_path(req, &meta);

		id resp = nil;
		SEL s_r = sel_registerName("response");
		if (((BOOL (*)(id, SEL, SEL))objc_msgSend)(self, s_resp, s_r)) {
			resp = ((id (*)(id, SEL))objc_msgSend)(self, s_r);
		}
		unsigned long long rx_bytes = 0ULL;
		SEL s_rx = sel_registerName("countOfBytesReceived");
		if (((BOOL (*)(id, SEL, SEL))objc_msgSend)(self, s_resp, s_rx)) {
			int64_t rx = ((int64_t (*)(id, SEL))objc_msgSend)(self, s_rx);
			if (rx > 0) rx_bytes = (unsigned long long)rx;
		}
		id eobj = err;
		if (!eobj) {
			SEL s_err = sel_registerName("error");
			if (((BOOL (*)(id, SEL, SEL))objc_msgSend)(self, s_resp, s_err)) {
				eobj = ((id (*)(id, SEL))objc_msgSend)(self, s_err);
			}
		}
		wc_log_net_completion(&meta, resp, rx_bytes, eobj);
	}
	if (g_orig_task_did_finish) {
		((void (*)(id, SEL, id))g_orig_task_did_finish)(self, cmd, err);
	}
}

static void
wc_arm_cellular_net_fix(const char *prog)
{
	if (!prog || g_net_fix_armed) return;
	g_net_fix_armed = true;
	g_net_is_geod = (strcmp(prog, "geod") == 0);
	g_net_is_diag = (strcmp(prog, "locationd") == 0 || g_net_is_geod);

	int armed = 0;
	int total = g_net_is_diag ? 10 : 9;
	Class cfg_cls = objc_getClass("NSURLSessionConfiguration");
	if (cfg_cls) {
		wc_swizzle(cfg_cls, "defaultSessionConfiguration", (IMP)wc_nsusc_default, &g_orig_nsusc_default, true);
		if (g_orig_nsusc_default) armed++;
		wc_swizzle(cfg_cls, "ephemeralSessionConfiguration", (IMP)wc_nsusc_ephemeral, &g_orig_nsusc_ephemeral, true);
		if (g_orig_nsusc_ephemeral) armed++;
		wc_swizzle(cfg_cls, "backgroundSessionConfigurationWithIdentifier:", (IMP)wc_nsusc_bg, &g_orig_nsusc_bg, true);
		if (g_orig_nsusc_bg) armed++;
	}
	Class sess_cls = objc_getClass("NSURLSession");
	if (sess_cls) {
		wc_swizzle(sess_cls, "dataTaskWithRequest:", (IMP)wc_nsus_datatask, &g_orig_nsus_datatask, false);
		if (g_orig_nsus_datatask) armed++;
		wc_swizzle(sess_cls, "dataTaskWithRequest:completionHandler:", (IMP)wc_nsus_datatask_cb, &g_orig_nsus_datatask_cb, false);
		if (g_orig_nsus_datatask_cb) armed++;
		wc_swizzle(sess_cls, "uploadTaskWithRequest:fromData:", (IMP)wc_nsus_upload_data, &g_orig_nsus_upload_data, false);
		if (g_orig_nsus_upload_data) armed++;
		wc_swizzle(sess_cls, "uploadTaskWithRequest:fromData:completionHandler:", (IMP)wc_nsus_upload_data_cb, &g_orig_nsus_upload_data_cb, false);
		if (g_orig_nsus_upload_data_cb) armed++;
	}
	Class req_cls = objc_getClass("NSMutableURLRequest");
	if (req_cls) {
		SEL s_init = sel_registerName("initWithURL:cachePolicy:timeoutInterval:");
		Method m_init = class_getInstanceMethod(req_cls, s_init);
		if (m_init && method_getNumberOfArguments(m_init) == 5u) {
			g_orig_nsmur_init_url = method_getImplementation(m_init);
			g_orig_nsmur_init_url = method_setImplementation(m_init, (IMP)wc_nsmur_init_url);
			if (g_orig_nsmur_init_url) armed++;
		}
		wc_swizzle(req_cls, "setURL:", (IMP)wc_nsmur_set_url, &g_orig_nsmur_set_url, false);
		if (g_orig_nsmur_set_url) armed++;
	}
	if (g_net_is_diag) {
		Class task_cls = objc_getClass("__NSCFLocalSessionTask");
		if (task_cls) {
			SEL s_fin = sel_registerName("_onqueue_didFinishWithError:");
			Method m_fin = class_getInstanceMethod(task_cls, s_fin);
			const char *enc = m_fin ? method_getTypeEncoding(m_fin) : NULL;
			if (m_fin && enc && strcmp(enc, "v24@0:8@16") == 0) {
				g_orig_task_did_finish = method_getImplementation(m_fin);
				g_orig_task_did_finish = method_setImplementation(m_fin, (IMP)wc_task_did_finish);
				if (g_orig_task_did_finish) {
					g_task_finish_hooked = true;
					armed++;
				}
			}
		}
	}
	char buf[160];
	snprintf(buf, sizeof(buf),
	    "waffle_compass26(%s): cellular HTTP/3 opt-out armed (%d/%d, diag=%d)\n",
	    prog, armed, total, g_task_finish_hooked ? 1 : 0);
	wc_log(buf);
}

__attribute__((constructor))
static void
waffle_compass26_init(void)
{
	const char *prog = getprogname();
	if (!prog) return;
	g_prog = prog;
	(void)pthread_once(&wc_tb_once, wc_init_tb);
	if (strcmp(prog, "locationd") == 0) {
		(void)mkdir("/private/var/root/Library/Caches/locationd", 0755);
		(void)mkdir("/private/var/db/locationd", 0755);
		(void)mkdir("/private/var/mobile/Library/locationd", 0755);
		/* 23G90 locationd reads LocationServicesEnabledIn8.0 on kCFPreferencesCurrentHost (0x100512d1c);
		 * seed both CurrentHost and AnyHost when unset without overriding an explicit user false. */
		bool seeded_cur = false, seeded_any = false;
		int cur_val = -1, any_val = -1;
		CFPropertyListRef cur_h = CFPreferencesCopyValue(CFSTR("LocationServicesEnabledIn8.0"),
		    CFSTR("com.apple.locationd"), CFSTR("mobile"), kCFPreferencesCurrentHost);
		if (!cur_h) {
			CFPreferencesSetValue(CFSTR("LocationServicesEnabledIn8.0"), kCFBooleanTrue,
			    CFSTR("com.apple.locationd"), CFSTR("mobile"), kCFPreferencesCurrentHost);
			CFPreferencesSynchronize(CFSTR("com.apple.locationd"), CFSTR("mobile"), kCFPreferencesCurrentHost);
			seeded_cur = true;
			cur_val = 1;
		} else {
			if (CFGetTypeID(cur_h) == CFBooleanGetTypeID()) {
				cur_val = CFBooleanGetValue((CFBooleanRef)cur_h) ? 1 : 0;
			}
			CFRelease(cur_h);
		}
		CFPropertyListRef any_h = CFPreferencesCopyValue(CFSTR("LocationServicesEnabledIn8.0"),
		    CFSTR("com.apple.locationd"), CFSTR("mobile"), kCFPreferencesAnyHost);
		if (!any_h) {
			CFPreferencesSetValue(CFSTR("LocationServicesEnabledIn8.0"), kCFBooleanTrue,
			    CFSTR("com.apple.locationd"), CFSTR("mobile"), kCFPreferencesAnyHost);
			CFPreferencesSynchronize(CFSTR("com.apple.locationd"), CFSTR("mobile"), kCFPreferencesAnyHost);
			seeded_any = true;
			any_val = 1;
		} else {
			if (CFGetTypeID(any_h) == CFBooleanGetTypeID()) {
				any_val = CFBooleanGetValue((CFBooleanRef)any_h) ? 1 : 0;
			}
			CFRelease(any_h);
		}
		wc_arm_cellular_net_fix(prog);
		char buf[160];
		snprintf(buf, sizeof(buf),
		    "waffle_compass26: locationd active (LocationServicesEnabledIn8.0 seeded cur=%d any=%d val=%d/%d)\n",
		    seeded_cur ? 1 : 0, seeded_any ? 1 : 0, cur_val, any_val);
		wc_log(buf);
		return;
	}
	if (strcmp(prog, "geod") == 0) {
		wc_arm_cellular_net_fix(prog);
		return;
	}
	if (strcmp(prog, "Compass") != 0 && strcmp(prog, "Maps") != 0 &&
	    strcmp(prog, "Weather") != 0 && strcmp(prog, "Measure") != 0) {
		return;
	}
	if (strcmp(prog, "Maps") == 0 || strcmp(prog, "Weather") == 0) {
		wc_arm_cellular_net_fix(prog);
	}
	wc_try_hook_all();
	if (!g_cl_hooked || !g_loc_hooked || !g_cm_hooked) {
		dispatch_after(dispatch_time(DISPATCH_TIME_NOW, 300LL * NSEC_PER_MSEC),
		    dispatch_get_main_queue(), ^{ wc_try_hook_all(); });
	}
}
