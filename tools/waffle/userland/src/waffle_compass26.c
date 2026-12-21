/*
 * libannibale-compass26.dylib (tools/waffle/userland/src/waffle_compass26.c):
 * Lightweight, native-yielding CoreLocation CLHeading + 9-DoF CMDeviceMotion bridge
 * for OnePlus 12 (waffle / SM8650) on iOS 26 (23G90).
 *
 * Strictly process-gated via getprogname():
 *   - locationd: ensures runtime cache directories exist and initializes
 *     LocationServicesEnabledIn8.0 = true when unset on fresh boot. Zero background threads.
 *   - Compass / Maps / Weather: reads calibrated ADSP SSC accel + gyro + mag from
 *     /dev/annibale-sensors (ANNIBALE_SENSORS_GET_{ACCEL,GYRO,MAG}_V1), computes 3D
 *     tilt-compensated magnetic heading + ENU 9-DoF attitude quaternion, and delivers
 *     ABI-verified 88-byte CLHeading (-[CLHeading initWithClientHeading:]) and 88+16-byte
 *     CMDeviceMotion (-[CMDeviceMotion initWithDeviceMotion:internal:timestamp:]) only when
 *     native CoreLocation/CoreMotion has not produced a valid heading (yields immediately
 *     if native delivery succeeds).
 */
#include <Block.h>
#include <CoreFoundation/CoreFoundation.h>
#include <dispatch/dispatch.h>
#include <errno.h>
#include <fcntl.h>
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
#include <time.h>
#include <unistd.h>

#ifndef M_PI
#define M_PI 3.14159265358979323846
#endif

#define ANNIBALE_SENSORS_DEVICE "/dev/annibale-sensors"
#define ANNIBALE_MODEM_DEVICE   "/dev/annibale-modem"
#define ANNIBALE_MODEM_MAGIC    0x414e4e4du

struct waffle_motion_snapshot_v1 {
	uint64_t received_at;
	uint64_t ssc_status;
	uint32_t sequence;
	int32_t  sensor_xyz_milli[3];
};
_Static_assert(sizeof(struct waffle_motion_snapshot_v1) == 32u, "motion snapshot v1 ABI");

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
_Static_assert(sizeof(struct waffle_modem_location) == 88u, "modem location ioctl ABI");

struct waffle_cl_coord2d {
	double latitude;
	double longitude;
};
_Static_assert(sizeof(struct waffle_cl_coord2d) == 16u, "CLLocationCoordinate2D ABI");

#define ANNIBALE_SENSORS_GET_ACCEL_V1  _IOR('S', 4, struct waffle_motion_snapshot_v1)
#define ANNIBALE_SENSORS_GET_GYRO_V1   _IOR('S', 5, struct waffle_motion_snapshot_v1)
#define ANNIBALE_SENSORS_GET_MAG_V1    _IOR('S', 7, struct waffle_motion_snapshot_v1)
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

static void
wc_log(const char *msg)
{
	os_log(OS_LOG_DEFAULT, "%{public}s", msg);
	int fd = open("/dev/console", O_WRONLY | O_NOCTTY);
	if (fd >= 0) {
		(void)write(fd, msg, strlen(msg));
		close(fd);
	}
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

/* ---- Shared sensor state & 3D tilt-compensated compass / 9-DoF ENU math ---- */

static os_unfair_lock g_lock = OS_UNFAIR_LOCK_INIT;
static bool g_has_accel, g_has_mag;
static double g_ax = 0.0, g_ay = 0.0, g_az = 9.80665;
static double g_gx = 0.0, g_gy = 0.0, g_gz = 0.0;
static double g_mx = 0.0, g_my = 40.0, g_mz = 0.0;
static double g_smooth_sin = 0.0, g_smooth_cos = 1.0;
static bool g_heading_init;
static bool g_reader_running;

#define WC_MAX_MGRS 16
struct wc_cl_entry {
	uintptr_t key;
	id        mgr;
	bool      native_seen;
	uint32_t  delivered_seq;
};
typedef void (^wc_dm_handler_t)(id motion, id error);

struct wc_cm_entry {
	uintptr_t       key;
	id              queue;
	wc_dm_handler_t handler;
	bool            native_seen;
};
static struct wc_cl_entry g_cl_mgrs[WC_MAX_MGRS];
static struct wc_cl_entry g_cl_loc_mgrs[WC_MAX_MGRS];
static struct wc_cm_entry g_cm_mgrs[WC_MAX_MGRS];
static struct waffle_modem_location g_last_loc;
static bool g_has_loc;

static bool g_cl_hooked, g_heading_abi_ok, g_loc_hooked;
static bool g_cm_hooked, g_dm_abi_ok;
static IMP g_orig_cl_cls_avail, g_orig_cl_inst_avail, g_orig_cl_start, g_orig_cl_stop;
static IMP g_orig_cl_get, g_orig_cl_on_evt, g_orig_cl_dealloc;
static IMP g_orig_cl_start_loc, g_orig_cl_stop_loc, g_orig_cl_req_loc, g_orig_cl_loc;
static IMP g_orig_cl_loc_enabled, g_orig_cl_auth_inst, g_orig_cl_auth_cls, g_orig_cl_loc_err;
static IMP g_orig_cm_avail, g_orig_cm_frames, g_orig_cm_start, g_orig_cm_start_ref;
static IMP g_orig_cm_start_q, g_orig_cm_start_ref_q;
static IMP g_orig_cm_stop, g_orig_cm_dm, g_orig_cm_dealloc;

static unsigned
wc_active_count_locked(void)
{
	unsigned n = 0;
	for (unsigned i = 0; i < WC_MAX_MGRS; i++) {
		if (g_cl_mgrs[i].key != 0 && !g_cl_mgrs[i].native_seen) n++;
		if (g_cl_loc_mgrs[i].key != 0 && !g_cl_loc_mgrs[i].native_seen) n++;
		if (g_cm_mgrs[i].key != 0 && !g_cm_mgrs[i].native_seen) n++;
	}
	return n;
}

static unsigned
wc_loc_active_count_locked(void)
{
	unsigned n = 0;
	for (unsigned i = 0; i < WC_MAX_MGRS; i++) {
		if (g_cl_loc_mgrs[i].key != 0 && !g_cl_loc_mgrs[i].native_seen) n++;
	}
	return n;
}

/* Compute tilt-compensated ENU basis (East, North, Up) in body coordinates and magnetic heading.
 * QSH/Android axes match CoreMotion body axes (+X right, +Y up, +Z out of screen):
 *   Up    U = normalize(accel)   (static accel points +Up against gravity)
 *   East  E = normalize(B x U)   (cross product of geomagnetic vector B with Up)
 *   North N = U x E              (horizontal projection of magnetic North)
 * Phone top (+Y) azimuth clockwise from magnetic North: atan2(E.y, N.y) in [0, 360). */
static bool
wc_compute_enu_locked(double E[3], double N[3], double U[3], double *heading_deg,
    double *mag_norm, double *incl_deg)
{
	if (!g_has_mag) return false;
	double an = g_has_accel ? sqrt(g_ax * g_ax + g_ay * g_ay + g_az * g_az) : 0.0;
	if (an < 1.0) {
		U[0] = 0.0; U[1] = 0.0; U[2] = 1.0;
	} else {
		U[0] = g_ax / an; U[1] = g_ay / an; U[2] = g_az / an;
	}
	double mn = sqrt(g_mx * g_mx + g_my * g_my + g_mz * g_mz);
	if (mn < 5.0 || mn > 500.0) return false;

	/* E = B x U */
	double ex = g_my * U[2] - g_mz * U[1];
	double ey = g_mz * U[0] - g_mx * U[2];
	double ez = g_mx * U[1] - g_my * U[0];
	double en = sqrt(ex * ex + ey * ey + ez * ez);
	if (en < 1e-3) return false;
	E[0] = ex / en; E[1] = ey / en; E[2] = ez / en;

	/* N = U x E */
	N[0] = U[1] * E[2] - U[2] * E[1];
	N[1] = U[2] * E[0] - U[0] * E[2];
	N[2] = U[0] * E[1] - U[1] * E[0];

	/* Heading of device top (+Y) or screen normal (-Z when held upright) */
	double raw_rad = atan2(E[1], N[1]);
	double s = sin(raw_rad), c = cos(raw_rad);
	if (!g_heading_init) {
		g_smooth_sin = s;
		g_smooth_cos = c;
		g_heading_init = true;
	} else {
		g_smooth_sin = g_smooth_sin * 0.72 + s * 0.28;
		g_smooth_cos = g_smooth_cos * 0.72 + c * 0.28;
	}
	double h = atan2(g_smooth_sin, g_smooth_cos) * (180.0 / M_PI);
	if (h < 0.0) h += 360.0;
	if (h >= 360.0) h -= 360.0;
	*heading_deg = h;
	*mag_norm = mn;
	double b_dot_u = (g_mx * U[0] + g_my * U[1] + g_mz * U[2]) / mn;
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
wc_fill_heading_locked(struct waffle_cl_client_heading *ch)
{
	double E[3], N[3], U[3], h = 0.0, mn = 0.0, incl = 0.0;
	if (!wc_compute_enu_locked(E, N, U, &h, &mn, &incl)) return false;
	memset(ch, 0, sizeof(*ch));
	ch->x = g_mx;
	ch->y = g_my;
	ch->z = g_mz;
	ch->magneticHeading = h;
	ch->trueHeading = -1.0;
	ch->accuracy = 10.0;
	ch->timestamp = CFAbsoluteTimeGetCurrent();
	ch->temperature = 25.0;
	ch->magnitude = mn;
	ch->inclination = incl;
	ch->calibration = 3;
	ch->headingMode = 0;
	return true;
}

static bool
wc_fill_dm_locked(struct waffle_cm_device_motion_arg *dm, struct waffle_cm_device_motion_internal_arg *dmi)
{
	double E[3], N[3], U[3], h = 0.0, mn = 0.0, incl = 0.0;
	if (!wc_compute_enu_locked(E, N, U, &h, &mn, &incl)) return false;
	memset(dm, 0, sizeof(*dm));
	memset(dmi, 0, sizeof(*dmi));
	/* CoreMotion XMagneticNorthZVertical: reference X = Magnetic North, Y = West (-E), Z = Up.
	 * Rotation matrix R maps body vector to world: rows are [N; -E; U] transposed -> columns are body axes in world. */
	double r[3][3] = {
		{  N[0],  N[1],  N[2] },
		{ -E[0], -E[1], -E[2] },
		{  U[0],  U[1],  U[2] },
	};
	wc_rot3x3_to_quat(r, &dm->quaternion);
	dm->rotationRate.x = (float)g_gx;
	dm->rotationRate.y = (float)g_gy;
	dm->rotationRate.z = (float)g_gz;
	dm->magneticField.x = (float)g_mx;
	dm->magneticField.y = (float)g_my;
	dm->magneticField.z = (float)g_mz;
	dm->magneticFieldCalibrationLevel = 2; /* CMMagneticFieldCalibrationAccuracyHigh */
	dm->doingYawCorrection = 1;
	dm->doingBiasEstimation = 1;
	dm->isInitialized = 1;
	dm->heading = (float)h;
	dmi->headingAccuracy = 10.0f;
	return true;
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
    const struct waffle_cm_device_motion_internal_arg *dmi)
{
	Class cls = objc_getClass("CMDeviceMotion");
	if (!cls) return nil;
	id obj = ((id (*)(id, SEL))objc_msgSend)((id)cls, sel_registerName("alloc"));
	if (!obj) return nil;
	double ts_s = (double)clock_gettime_nsec_np(CLOCK_UPTIME_RAW) * 1e-9;
	return ((id (*)(id, SEL, struct waffle_cm_device_motion_arg,
	    struct waffle_cm_device_motion_internal_arg, double))objc_msgSend)(
	    obj, sel_registerName("initWithDeviceMotion:internal:timestamp:"), *dm, *dmi, ts_s);
}

static id
wc_alloc_location_obj(const struct waffle_modem_location *loc)
{
	if (!loc || loc->magic != ANNIBALE_MODEM_MAGIC || (loc->valid & 1u) == 0u) return nil;
	double lat = 0.0, lon = 0.0;
	float alt_f = 0.0f, hacc_f = 15.0f, vacc_f = -1.0f, spd_f = -1.0f, hdg_f = -1.0f;
	memcpy(&lat, &loc->lat_bits, sizeof(lat));
	memcpy(&lon, &loc->lon_bits, sizeof(lon));
	if (!isfinite(lat) || !isfinite(lon) || lat < -90.0 || lat > 90.0 || lon < -180.0 || lon > 180.0) {
		return nil;
	}
	if ((loc->valid & (1u << 1)) != 0u) {
		memcpy(&alt_f, &loc->alt_bits, sizeof(alt_f));
		if (!isfinite(alt_f)) alt_f = 0.0f;
	}
	if ((loc->valid & (1u << 2)) != 0u) {
		memcpy(&hacc_f, &loc->h_acc_bits, sizeof(hacc_f));
		if (!isfinite(hacc_f) || hacc_f <= 0.0f) hacc_f = 15.0f;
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
	dispatch_async(dispatch_get_main_queue(), ^{
		bool alive = false;
		os_unfair_lock_lock(&g_lock);
		for (unsigned j = 0; j < WC_MAX_MGRS; j++) {
			if (g_cl_loc_mgrs[j].key == (uintptr_t)mgr && !g_cl_loc_mgrs[j].native_seen) {
				alive = true;
				break;
			}
		}
		os_unfair_lock_unlock(&g_lock);
		if (!alive) return;
		id del = ((id (*)(id, SEL))objc_msgSend)(mgr, sel_registerName("delegate"));
		if (!del) return;
		SEL cb_new = sel_registerName("locationManager:didUpdateLocations:");
		SEL cb_old = sel_registerName("locationManager:didUpdateToLocation:fromLocation:");
		BOOL has_new = ((BOOL (*)(id, SEL, SEL))objc_msgSend)(del, sel_registerName("respondsToSelector:"), cb_new);
		BOOL has_old = !has_new && ((BOOL (*)(id, SEL, SEL))objc_msgSend)(del, sel_registerName("respondsToSelector:"), cb_old);
		if (!has_new && !has_old) return;
		id lobj = wc_alloc_location_obj(&loc_copy);
		if (!lobj) return;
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
	});
}

static void *
wc_reader_thread(void *arg __unused)
{
	int fd = open(ANNIBALE_SENSORS_DEVICE, O_RDONLY | O_NONBLOCK);
	int mfd = -1;
	uint32_t last_mag_seq = 0;
	unsigned loc_tick = 0;

	for (;;) {
		os_unfair_lock_lock(&g_lock);
		unsigned active = wc_active_count_locked();
		unsigned loc_active = wc_loc_active_count_locked();
		if (active == 0) {
			g_reader_running = false;
			os_unfair_lock_unlock(&g_lock);
			break;
		}
		os_unfair_lock_unlock(&g_lock);

		if (loc_active > 0 && (loc_tick++ % 20u) == 0u) {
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
					id ltargets[WC_MAX_MGRS];
					unsigned nlt = 0;
					os_unfair_lock_lock(&g_lock);
					g_last_loc = mloc;
					g_has_loc = true;
					for (unsigned i = 0; i < WC_MAX_MGRS; i++) {
						if (g_cl_loc_mgrs[i].key != 0 && g_cl_loc_mgrs[i].mgr != nil &&
						    !g_cl_loc_mgrs[i].native_seen &&
						    g_cl_loc_mgrs[i].delivered_seq != mloc.seq) {
							g_cl_loc_mgrs[i].delivered_seq = mloc.seq;
							ltargets[nlt++] = g_cl_loc_mgrs[i].mgr;
						}
					}
					os_unfair_lock_unlock(&g_lock);
					for (unsigned i = 0; i < nlt; i++) {
						wc_dispatch_loc_to_mgr(ltargets[i], &mloc);
					}
				}
			}
		}

		if (fd < 0) {
			fd = open(ANNIBALE_SENSORS_DEVICE, O_RDONLY | O_NONBLOCK);
		}
		bool sensor_updated = false;
		if (fd >= 0) {
			struct waffle_motion_snapshot_v1 snap;
			if (ioctl(fd, ANNIBALE_SENSORS_GET_ACCEL_V1, &snap) == 0 && snap.received_at != 0) {
				os_unfair_lock_lock(&g_lock);
				g_ax = (double)snap.sensor_xyz_milli[0] * 0.001;
				g_ay = (double)snap.sensor_xyz_milli[1] * 0.001;
				g_az = (double)snap.sensor_xyz_milli[2] * 0.001;
				g_has_accel = true;
				os_unfair_lock_unlock(&g_lock);
				sensor_updated = true;
			}
			if (ioctl(fd, ANNIBALE_SENSORS_GET_GYRO_V1, &snap) == 0 && snap.received_at != 0) {
				os_unfair_lock_lock(&g_lock);
				g_gx = (double)snap.sensor_xyz_milli[0] * 0.001;
				g_gy = (double)snap.sensor_xyz_milli[1] * 0.001;
				g_gz = (double)snap.sensor_xyz_milli[2] * 0.001;
				os_unfair_lock_unlock(&g_lock);
			}
			if (ioctl(fd, ANNIBALE_SENSORS_GET_MAG_V1, &snap) == 0 && snap.received_at != 0 &&
			    snap.sequence != last_mag_seq) {
				last_mag_seq = snap.sequence;
				struct waffle_cl_client_heading ch;
				id targets[WC_MAX_MGRS];
				unsigned nt = 0;
				bool have_h = false;

				os_unfair_lock_lock(&g_lock);
				g_mx = (double)snap.sensor_xyz_milli[0] * 0.001;
				g_my = (double)snap.sensor_xyz_milli[1] * 0.001;
				g_mz = (double)snap.sensor_xyz_milli[2] * 0.001;
				g_has_mag = true;
				have_h = wc_fill_heading_locked(&ch);
				if (have_h) {
					for (unsigned i = 0; i < WC_MAX_MGRS; i++) {
						if (g_cl_mgrs[i].key != 0 && g_cl_mgrs[i].mgr != nil) {
							targets[nt++] = g_cl_mgrs[i].mgr;
						}
					}
				}
				os_unfair_lock_unlock(&g_lock);
				sensor_updated = true;

				if (have_h && nt > 0 && g_heading_abi_ok) {
					struct waffle_cl_client_heading ch_copy = ch;
					for (unsigned i = 0; i < nt; i++) {
						id mgr = targets[i];
						dispatch_async(dispatch_get_main_queue(), ^{
							bool alive = false;
							os_unfair_lock_lock(&g_lock);
							for (unsigned j = 0; j < WC_MAX_MGRS; j++) {
								if (g_cl_mgrs[j].key == (uintptr_t)mgr) {
									alive = true;
									break;
								}
							}
							os_unfair_lock_unlock(&g_lock);
							if (!alive) return;
							id del = ((id (*)(id, SEL))objc_msgSend)(mgr, sel_registerName("delegate"));
							SEL cb = sel_registerName("locationManager:didUpdateHeading:");
							if (del && ((BOOL (*)(id, SEL, SEL))objc_msgSend)(del, sel_registerName("respondsToSelector:"), cb)) {
								id hobj = wc_alloc_heading_obj(&ch_copy);
								if (hobj) {
									((void (*)(id, SEL, id, id))objc_msgSend)(del, cb, mgr, hobj);
									((void (*)(id, SEL))objc_msgSend)(hobj, sel_registerName("release"));
								}
							}
						});
					}
				}
			}
		}

		if (sensor_updated && g_dm_abi_ok) {
			struct waffle_cm_device_motion_arg dm;
			struct waffle_cm_device_motion_internal_arg dmi;
			struct {
				uintptr_t       key;
				id              queue;
				wc_dm_handler_t handler;
			} cm_targets[WC_MAX_MGRS];
			unsigned ncm = 0;
			bool have_dm = false;

			os_unfair_lock_lock(&g_lock);
			have_dm = wc_fill_dm_locked(&dm, &dmi);
			if (have_dm) {
				for (unsigned i = 0; i < WC_MAX_MGRS; i++) {
					if (g_cm_mgrs[i].key != 0 && g_cm_mgrs[i].handler != NULL) {
						cm_targets[ncm].key = g_cm_mgrs[i].key;
						cm_targets[ncm].queue = g_cm_mgrs[i].queue ?
						    ((id (*)(id, SEL))objc_msgSend)(g_cm_mgrs[i].queue, sel_registerName("retain")) : nil;
						cm_targets[ncm].handler = Block_copy(g_cm_mgrs[i].handler);
						ncm++;
					}
				}
			}
			os_unfair_lock_unlock(&g_lock);

			for (unsigned i = 0; i < ncm; i++) {
				uintptr_t key = cm_targets[i].key;
				id queue = cm_targets[i].queue;
				wc_dm_handler_t handler = cm_targets[i].handler;
				struct waffle_cm_device_motion_arg dm_copy = dm;
				struct waffle_cm_device_motion_internal_arg dmi_copy = dmi;
				void (^deliver)(void) = ^{
					bool alive = false;
					os_unfair_lock_lock(&g_lock);
					for (unsigned j = 0; j < WC_MAX_MGRS; j++) {
						if (g_cm_mgrs[j].key == key && g_cm_mgrs[j].handler != NULL) {
							alive = true;
							break;
						}
					}
					os_unfair_lock_unlock(&g_lock);
					if (alive && handler != NULL) {
						id dmobj = wc_alloc_dm_obj(&dm_copy, &dmi_copy);
						if (dmobj) {
							handler(dmobj, nil);
							((void (*)(id, SEL))objc_msgSend)(dmobj, sel_registerName("release"));
						}
					}
				};
				if (queue != nil &&
				    ((BOOL (*)(id, SEL, SEL))objc_msgSend)(queue, sel_registerName("respondsToSelector:"),
				        sel_registerName("addOperationWithBlock:"))) {
					((void (*)(id, SEL, void (^)(void)))objc_msgSend)(queue, sel_registerName("addOperationWithBlock:"), deliver);
				} else {
					dispatch_async(dispatch_get_main_queue(), deliver);
				}
				if (handler != NULL) Block_release(handler);
				if (queue != nil) ((void (*)(id, SEL))objc_msgSend)(queue, sel_registerName("release"));
			}
		}
		usleep(50000); /* 20 Hz */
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
	os_unfair_lock_lock(&g_lock);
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
	for (unsigned i = 0; i < WC_MAX_MGRS; i++) {
		if (g_cl_mgrs[i].key == (uintptr_t)self) {
			g_cl_mgrs[i].key = 0;
			g_cl_mgrs[i].mgr = nil;
			g_cl_mgrs[i].native_seen = false;
		}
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
		g_cl_loc_mgrs[slot].key = (uintptr_t)self;
		g_cl_loc_mgrs[slot].mgr = self;
		g_cl_loc_mgrs[slot].native_seen = false;
		g_cl_loc_mgrs[slot].delivered_seq = 0;
		if (g_has_loc && g_last_loc.seq != 0u) {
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

static int
wc_cl_auth_inst(id self, SEL cmd)
{
	int st = g_orig_cl_auth_inst ? ((int (*)(id, SEL))g_orig_cl_auth_inst)(self, cmd) : 0;
	if ((st == 0 || st == 2) && access(ANNIBALE_MODEM_DEVICE, R_OK) == 0) {
		return 4; /* kCLAuthorizationStatusAuthorizedWhenInUse */
	}
	return st;
}

static int
wc_cl_auth_cls(id self, SEL cmd)
{
	int st = g_orig_cl_auth_cls ? ((int (*)(id, SEL))g_orig_cl_auth_cls)(self, cmd) : 0;
	if ((st == 0 || st == 2) && access(ANNIBALE_MODEM_DEVICE, R_OK) == 0) {
		return 4; /* kCLAuthorizationStatusAuthorizedWhenInUse */
	}
	return st;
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
	if (g_orig_cl_dealloc) ((void (*)(id, SEL))g_orig_cl_dealloc)(self, cmd);
}

static void
wc_cl_on_evt(id self, SEL cmd, id evt)
{
	/* Do not kill our fused heading bridge on CoreLocation's frozen 0.0° dummy events. */
	if (g_orig_cl_on_evt) ((void (*)(id, SEL, id))g_orig_cl_on_evt)(self, cmd, evt);
}

static id
wc_cl_get(id self, SEL cmd)
{
	if (g_heading_abi_ok) {
		struct waffle_cl_client_heading ch;
		os_unfair_lock_lock(&g_lock);
		bool ok = wc_fill_heading_locked(&ch);
		os_unfair_lock_unlock(&g_lock);
		if (ok) {
			id obj = wc_alloc_heading_obj(&ch);
			if (obj) return ((id (*)(id, SEL))objc_msgSend)(obj, sel_registerName("autorelease"));
		}
	}
	return g_orig_cl_get ? ((id (*)(id, SEL))g_orig_cl_get)(self, cmd) : nil;
}

/* ---- CoreMotion 9-DoF DeviceMotion hooks ---- */

static BOOL
wc_cm_avail(id self, SEL cmd)
{
	if (g_dm_abi_ok && access(ANNIBALE_SENSORS_DEVICE, R_OK) == 0) return YES;
	return g_orig_cm_avail ? ((BOOL (*)(id, SEL))g_orig_cm_avail)(self, cmd) : NO;
}

static uint64_t
wc_cm_frames(id self, SEL cmd)
{
	uint64_t orig = g_orig_cm_frames ? ((uint64_t (*)(id, SEL))g_orig_cm_frames)(self, cmd) : 0ULL;
	return (g_dm_abi_ok && access(ANNIBALE_SENSORS_DEVICE, R_OK) == 0) ? (orig | 0xFULL) : orig;
}

static void
wc_cm_track(id self, id queue, wc_dm_handler_t handler)
{
	if (!g_dm_abi_ok || !self) return;
	id new_q = queue ? ((id (*)(id, SEL))objc_msgSend)(queue, sel_registerName("retain")) : nil;
	wc_dm_handler_t new_h = handler ? Block_copy(handler) : NULL;
	id old_q = nil;
	wc_dm_handler_t old_h = NULL;

	os_unfair_lock_lock(&g_lock);
	int slot = -1;
	for (unsigned i = 0; i < WC_MAX_MGRS; i++) {
		if (g_cm_mgrs[i].key == (uintptr_t)self) { slot = (int)i; break; }
		if (slot < 0 && g_cm_mgrs[i].key == 0) slot = (int)i;
	}
	if (slot >= 0) {
		old_q = g_cm_mgrs[slot].queue;
		old_h = g_cm_mgrs[slot].handler;
		g_cm_mgrs[slot].key = (uintptr_t)self;
		g_cm_mgrs[slot].queue = new_q;
		g_cm_mgrs[slot].handler = new_h;
		g_cm_mgrs[slot].native_seen = false;
		new_q = nil;
		new_h = NULL;
	}
	os_unfair_lock_unlock(&g_lock);

	if (old_h) Block_release(old_h);
	if (old_q) ((void (*)(id, SEL))objc_msgSend)(old_q, sel_registerName("release"));
	if (new_h) Block_release(new_h);
	if (new_q) ((void (*)(id, SEL))objc_msgSend)(new_q, sel_registerName("release"));
	wc_maybe_spawn_reader();
}

static void
wc_cm_detach(id self)
{
	id old_q = nil;
	wc_dm_handler_t old_h = NULL;

	os_unfair_lock_lock(&g_lock);
	for (unsigned i = 0; i < WC_MAX_MGRS; i++) {
		if (g_cm_mgrs[i].key == (uintptr_t)self) {
			old_q = g_cm_mgrs[i].queue;
			old_h = g_cm_mgrs[i].handler;
			g_cm_mgrs[i].key = 0;
			g_cm_mgrs[i].queue = nil;
			g_cm_mgrs[i].handler = NULL;
			g_cm_mgrs[i].native_seen = false;
			break;
		}
	}
	os_unfair_lock_unlock(&g_lock);

	if (old_h) Block_release(old_h);
	if (old_q) ((void (*)(id, SEL))objc_msgSend)(old_q, sel_registerName("release"));
}

static void
wc_cm_start(id self, SEL cmd)
{
	if (g_orig_cm_start) ((void (*)(id, SEL))g_orig_cm_start)(self, cmd);
	wc_cm_track(self, nil, NULL);
}

static void
wc_cm_start_ref(id self, SEL cmd, uint64_t ref_frame)
{
	if (g_orig_cm_start_ref) ((void (*)(id, SEL, uint64_t))g_orig_cm_start_ref)(self, cmd, ref_frame);
	wc_cm_track(self, nil, NULL);
}

static void
wc_cm_start_q(id self, SEL cmd, id queue, wc_dm_handler_t handler)
{
	if (g_orig_cm_start_q) ((void (*)(id, SEL, id, wc_dm_handler_t))g_orig_cm_start_q)(self, cmd, queue, handler);
	wc_cm_track(self, queue, handler);
}

static void
wc_cm_start_ref_q(id self, SEL cmd, uint64_t ref_frame, id queue, wc_dm_handler_t handler)
{
	if (g_orig_cm_start_ref_q) ((void (*)(id, SEL, uint64_t, id, wc_dm_handler_t))g_orig_cm_start_ref_q)(self, cmd, ref_frame, queue, handler);
	wc_cm_track(self, queue, handler);
}

static void
wc_cm_stop(id self, SEL cmd)
{
	wc_cm_detach(self);
	if (g_orig_cm_stop) ((void (*)(id, SEL))g_orig_cm_stop)(self, cmd);
}

static void
wc_cm_dealloc(id self, SEL cmd)
{
	wc_cm_detach(self);
	if (g_orig_cm_dealloc) ((void (*)(id, SEL))g_orig_cm_dealloc)(self, cmd);
}

static id
wc_cm_dm(id self, SEL cmd)
{
	if (g_dm_abi_ok && self) {
		struct waffle_cm_device_motion_arg dm;
		struct waffle_cm_device_motion_internal_arg dmi;
		os_unfair_lock_lock(&g_lock);
		bool ok = wc_fill_dm_locked(&dm, &dmi);
		os_unfair_lock_unlock(&g_lock);
		if (ok) {
			id obj = wc_alloc_dm_obj(&dm, &dmi);
			if (obj) return ((id (*)(id, SEL))objc_msgSend)(obj, sel_registerName("autorelease"));
		}
	}
	return g_orig_cm_dm ? ((id (*)(id, SEL))g_orig_cm_dm)(self, cmd) : nil;
}

static void
wc_swizzle(Class cls, const char *sel_name, IMP rep, IMP *orig, bool is_class)
{
	SEL s = sel_registerName(sel_name);
	Method m = is_class ? class_getClassMethod(cls, s) : class_getInstanceMethod(cls, s);
	if (m) *orig = method_setImplementation(m, rep);
}

static void
wc_try_hook_all(void)
{
	if (!g_cl_hooked) {
		Class mgr = objc_getClass("CLLocationManager");
		Class hdg = objc_getClass("CLHeading");
		Method m = hdg ? class_getInstanceMethod(hdg, sel_registerName("initWithClientHeading:")) : NULL;
		if (mgr && m && wc_verify_heading_abi(method_getTypeEncoding(m))) {
			g_heading_abi_ok = true;
			g_cl_hooked = true;
			wc_swizzle(mgr, "headingAvailable", (IMP)wc_cl_cls_avail, &g_orig_cl_cls_avail, true);
			wc_swizzle(mgr, "headingAvailable", (IMP)wc_cl_inst_avail, &g_orig_cl_inst_avail, false);
			wc_swizzle(mgr, "startUpdatingHeading", (IMP)wc_cl_start, &g_orig_cl_start, false);
			wc_swizzle(mgr, "stopUpdatingHeading", (IMP)wc_cl_stop, &g_orig_cl_stop, false);
			wc_swizzle(mgr, "heading", (IMP)wc_cl_get, &g_orig_cl_get, false);
			wc_swizzle(mgr, "onClientEventHeading:", (IMP)wc_cl_on_evt, &g_orig_cl_on_evt, false);
			wc_swizzle(mgr, "dealloc", (IMP)wc_cl_dealloc, &g_orig_cl_dealloc, false);
			wc_log("waffle_compass26: CoreLocation heading bridge armed (abi88)\n");
		}
	}
	if (!g_loc_hooked) {
		Class mgr = objc_getClass("CLLocationManager");
		Class loc = objc_getClass("CLLocation");
		if (mgr && loc &&
		    class_getInstanceMethod(loc, sel_registerName("initWithCoordinate:altitude:horizontalAccuracy:verticalAccuracy:course:speed:timestamp:"))) {
			g_loc_hooked = true;
			wc_swizzle(mgr, "locationServicesEnabled", (IMP)wc_cl_loc_enabled, &g_orig_cl_loc_enabled, true);
			wc_swizzle(mgr, "authorizationStatus", (IMP)wc_cl_auth_inst, &g_orig_cl_auth_inst, false);
			wc_swizzle(mgr, "authorizationStatus", (IMP)wc_cl_auth_cls, &g_orig_cl_auth_cls, true);
			wc_swizzle(mgr, "startUpdatingLocation", (IMP)wc_cl_start_loc, &g_orig_cl_start_loc, false);
			wc_swizzle(mgr, "stopUpdatingLocation", (IMP)wc_cl_stop_loc, &g_orig_cl_stop_loc, false);
			wc_swizzle(mgr, "requestLocation", (IMP)wc_cl_req_loc, &g_orig_cl_req_loc, false);
			wc_swizzle(mgr, "location", (IMP)wc_cl_loc_get, &g_orig_cl_loc, false);
			wc_swizzle(mgr, "onClientEventLocationError:", (IMP)wc_cl_on_loc_err, &g_orig_cl_loc_err, false);
			if (!g_cl_hooked) {
				wc_swizzle(mgr, "dealloc", (IMP)wc_cl_dealloc, &g_orig_cl_dealloc, false);
			}
			wc_log("waffle_compass26: CoreLocation GNSS bridge armed (/dev/annibale-modem, auth+per-mgr)\n");
		}
	}
	if (!g_cm_hooked) {
		Class mgr = objc_getClass("CMMotionManager");
		Class dm = objc_getClass("CMDeviceMotion");
		Method m = dm ? class_getInstanceMethod(dm, sel_registerName("initWithDeviceMotion:internal:timestamp:")) : NULL;
		if (mgr && m && wc_verify_dm_abi(method_getTypeEncoding(m))) {
			g_dm_abi_ok = true;
			g_cm_hooked = true;
			wc_swizzle(mgr, "isDeviceMotionAvailable", (IMP)wc_cm_avail, &g_orig_cm_avail, false);
			wc_swizzle(mgr, "availableAttitudeReferenceFrames", (IMP)wc_cm_frames, &g_orig_cm_frames, true);
			wc_swizzle(mgr, "startDeviceMotionUpdates", (IMP)wc_cm_start, &g_orig_cm_start, false);
			wc_swizzle(mgr, "startDeviceMotionUpdatesUsingReferenceFrame:", (IMP)wc_cm_start_ref, &g_orig_cm_start_ref, false);
			wc_swizzle(mgr, "startDeviceMotionUpdatesToQueue:withHandler:", (IMP)wc_cm_start_q, &g_orig_cm_start_q, false);
			wc_swizzle(mgr, "startDeviceMotionUpdatesUsingReferenceFrame:toQueue:withHandler:", (IMP)wc_cm_start_ref_q, &g_orig_cm_start_ref_q, false);
			wc_swizzle(mgr, "stopDeviceMotionUpdates", (IMP)wc_cm_stop, &g_orig_cm_stop, false);
			wc_swizzle(mgr, "deviceMotion", (IMP)wc_cm_dm, &g_orig_cm_dm, false);
			wc_swizzle(mgr, "dealloc", (IMP)wc_cm_dealloc, &g_orig_cm_dealloc, false);
			wc_log("waffle_compass26: CoreMotion 9-DoF bridge armed (dm_abi+push)\n");
		}
	}
}

__attribute__((constructor))
static void
waffle_compass26_init(void)
{
	const char *prog = getprogname();
	if (!prog) return;
	if (strcmp(prog, "locationd") == 0) {
		(void)mkdir("/private/var/root/Library/Caches/locationd", 0755);
		(void)mkdir("/private/var/db/locationd", 0755);
		(void)mkdir("/private/var/mobile/Library/locationd", 0755);
		CFPropertyListRef cur = CFPreferencesCopyValue(CFSTR("LocationServicesEnabledIn8.0"),
		    CFSTR("com.apple.locationd"), CFSTR("mobile"), kCFPreferencesAnyHost);
		if (!cur) {
			CFPreferencesSetValue(CFSTR("LocationServicesEnabledIn8.0"), kCFBooleanTrue,
			    CFSTR("com.apple.locationd"), CFSTR("mobile"), kCFPreferencesAnyHost);
			CFPreferencesSynchronize(CFSTR("com.apple.locationd"), CFSTR("mobile"), kCFPreferencesAnyHost);
			wc_log("waffle_compass26: locationd initialized LocationServicesEnabledIn8.0=true\n");
		} else {
			wc_log("waffle_compass26: locationd active (LocationServicesEnabledIn8.0 present)\n");
			CFRelease(cur);
		}
		return;
	}
	if (strcmp(prog, "Compass") != 0 && strcmp(prog, "Maps") != 0 &&
	    strcmp(prog, "Weather") != 0 && strcmp(prog, "Measure") != 0) {
		return;
	}
	wc_try_hook_all();
	if (!g_cl_hooked || !g_loc_hooked || !g_cm_hooked) {
		dispatch_after(dispatch_time(DISPATCH_TIME_NOW, 300LL * NSEC_PER_MSEC),
		    dispatch_get_main_queue(), ^{ wc_try_hook_all(); });
	}
}
