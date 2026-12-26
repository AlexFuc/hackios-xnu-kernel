/*
 * OnePlus 12 (waffle) accelerometer and device-orientation HID bridge for input26-service.
 *
 * Reads the ADSP SSC accelerometer snapshot from /dev/annibale-sensors
 * (ANNIBALE_SENSORS_GET_ACCEL_V1), maps QSH/Android axes (+X right, +Y up, +Z out of screen,
 * in mm/s^2) into:
 *   1. An Apple Vendor accelerometer virtual HID service (0xff00 / 0x0003) emitting
 *      kIOHIDEventTypeAccelerometer (13) and kIOHIDEventTypeOrientation (10) events;
 *   2. Discrete device orientations with hysteresis (1=Portrait, 2=PortraitUpsideDown,
 *      3=LandscapeLeft, 4=LandscapeRight, 5=FaceUp, 6=FaceDown), encoded in the 23G90
 *      SpringBoard -_handleDeviceOrientationChangedHIDEvent: format:
 *        event type 10 (kIOHIDEventTypeOrientation)
 *        field 0x000a0003 (OrientationType) = 1 (DeviceOrientation / CMUsage)
 *        field 0x000a0004 (DeviceOrientationUsage) = 0x64 + orientation (0x65..0x6a)
 *   3. the same number as the state of a Darwin notification, which is what turns the screen:
 *      backboardd asks CoreMotion and not HID (waffle_orient.m, injected into it).
 */
#include <CoreFoundation/CoreFoundation.h>
#include <dispatch/dispatch.h>
#include <dlfcn.h>
#include <errno.h>
#include <fcntl.h>
#include <mach/mach_time.h>
#include <math.h>
#include <notify.h>
#include <pthread.h>
#include <stdarg.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/sysctl.h>
#include <unistd.h>
#include "waffle_orientation_state.h"

typedef struct __IOHIDEvent *IOHIDEventRef;
typedef struct __IOHIDEventSystemClient *IOHIDEventSystemClientRef;
typedef struct __IOHIDServiceClient *IOHIDServiceClientRef;

struct waffle_virtual_callbacks {
	uint64_t version;
	void (*notification)(void *target, void *refcon, IOHIDServiceClientRef service, uint32_t type,
	    CFDictionaryRef property);
	Boolean (*setProperty)(void *target, void *refcon, IOHIDServiceClientRef service, CFStringRef key,
	    CFTypeRef value);
	CFTypeRef (*copyProperty)(void *target, void *refcon, IOHIDServiceClientRef service, CFStringRef key);
	IOHIDEventRef (*copyEvent)(void *target, void *refcon, IOHIDServiceClientRef service, uint32_t type,
	    IOHIDEventRef matching, uint32_t options);
	int (*setOutputEvent)(void *target, void *refcon, IOHIDServiceClientRef service, IOHIDEventRef event);
	CFTypeRef (*copyMatchingEvent)(void *target, void *refcon, IOHIDServiceClientRef service,
	    CFDictionaryRef matching);
};

extern IOHIDServiceClientRef IOHIDVirtualServiceClientCreateWithCallbacks(IOHIDEventSystemClientRef client,
    CFDictionaryRef attributes, const struct waffle_virtual_callbacks *callbacks, void *target, void *refcon);
extern Boolean IOHIDVirtualServiceClientDispatchEvent(IOHIDServiceClientRef service, IOHIDEventRef event);
extern void IOHIDEventSetIntegerValue(IOHIDEventRef event, uint32_t field, CFIndex value);
extern void IOHIDEventSetFloatValue(IOHIDEventRef event, uint32_t field, double value);

#define ANNIBALE_SENSORS_DEVICE                 "/dev/annibale-sensors"
#define HID_PAGE_APPLE_VENDOR                   0xff00
#define HID_PAGE_APPLE_SENSOR                   0xff0c
#define HID_USAGE_APPLE_ACCELEROMETER           0x0003
#define HID_USAGE_APPLE_GYRO                    0x0009
#define HID_USAGE_APPLE_COMPASS                 0x0004
#define HID_USAGE_APPLE_FUSION                  0x0005
#define HID_PAGE_SENSOR                         0x0020
#define HID_USAGE_SENSOR_ORIENTATION            0x008a

#define HID_EVENT_TYPE_ORIENTATION              10u
#define HID_EVENT_TYPE_ACCELEROMETER            13u
#define HID_EVENT_TYPE_GYRO                     20u
#define HID_EVENT_TYPE_COMPASS                  21u
#define FIELD_IS_BUILT_IN                       0x4u
#define FIELD_ORIENT_TYPE                       0x000a0003u
#define FIELD_ORIENT_DEVICE_USAGE               0x000a0004u
#define ORIENT_TYPE_DEVICE_USAGE                1
#define ORIENT_USAGE_BASE                       0x64u

/*
 * Exact 23G90 CoreMotion CLSensorFusionServiceSPU::populateDeviceMotion VendorDefined report
 * for usage pair {0xFF0C, 0x0005}: type 3 = 52 B, scalar w LAST {qx, qy, qz, qw}.
 */
struct __attribute__((packed)) waffle_spu_fusion_report_v3 {
	uint8_t  type;          /* +0x00: 3 (6-DoF SPU fusion, 52 B) */
	uint16_t status;        /* +0x01: 0x0100 = initialized */
	uint8_t  pad0;          /* +0x03: 0 */
	uint64_t client_id;     /* +0x04: monotonic sample sequence */
	float    qx;            /* +0x0c: unit quaternion x */
	float    qy;            /* +0x10: unit quaternion y */
	float    qz;            /* +0x14: unit quaternion z */
	float    qw;            /* +0x18: unit quaternion w (scalar LAST) */
	float    rx;            /* +0x1c: rotationRate.x (rad/s) */
	float    ry;            /* +0x20: rotationRate.y (rad/s) */
	float    rz;            /* +0x24: rotationRate.z (rad/s) */
	float    ax;            /* +0x28: userAcceleration.x (g) */
	float    ay;            /* +0x2c: userAcceleration.y (g) */
	float    az;            /* +0x30: userAcceleration.z (g) */
};
_Static_assert(sizeof(struct waffle_spu_fusion_report_v3) == 52u, "23G90 SPU fusion report v3 ABI");

struct waffle_fusion6_state {
	float    qx, qy, qz, qw;
	float    last_ax, last_ay, last_az;
	uint64_t last_ts_abs;
	uint64_t seq;
	bool     initialized;
	bool     has_accel;
};

#include "waffle_motion_fifo.h"

struct waffle_accel_service {
	const char *name;
	CFMutableDictionaryRef properties;
	_Atomic bool opened;
};

static IOHIDEventRef (*fn_hid_event_create)(CFAllocatorRef, uint32_t, uint64_t, uint32_t);
static IOHIDEventRef (*fn_hid_accel_create)(CFAllocatorRef, uint64_t, double, double, double, uint32_t);
static IOHIDEventRef (*fn_hid_gyro_create)(CFAllocatorRef, uint64_t, double, double, double, uint32_t);
static IOHIDEventRef (*fn_hid_compass_create)(CFAllocatorRef, uint64_t, double, double, double, uint32_t);
static IOHIDEventRef (*fn_hid_vendor_create)(CFAllocatorRef, uint64_t, uint32_t, uint32_t, uint32_t,
    const uint8_t *, CFIndex, uint32_t);

static pthread_mutex_t property_lock = PTHREAD_MUTEX_INITIALIZER;
static _Atomic unsigned poll_us[4] = {25000, 25000, 20000, 25000};
static _Atomic unsigned batch_us[4];
static pthread_mutex_t accel_state_lock = PTHREAD_MUTEX_INITIALIZER;
static IOHIDServiceClientRef g_accel_service;
static IOHIDServiceClientRef g_gyro_service;
static IOHIDServiceClientRef g_mag_service;
static IOHIDServiceClientRef g_fusion_service;
static struct waffle_fusion6_state g_fusion6;
static bool g_fusion_clock_unmapped;
static mach_timebase_info_data_t g_timebase = {1u, 1u};
static uint64_t last_sample_ts;
static double last_ax, last_ay, last_az;
static uint64_t last_gyro_ts;
static double last_gx, last_gy, last_gz;
static uint64_t last_mag_ts;
static double last_mx, last_my, last_mz;
static uint32_t current_orient;        /* 0=unknown, 1..6=UIDeviceOrientation */
static uint32_t candidate_orient;
static unsigned candidate_streak;
static bool opt_notify_fallback;
static bool opt_swap_xy;
static int opt_sign_x = 1, opt_sign_y = 1, opt_sign_z = 1;
static int raw_orient_token = -1;
static int waffle_orient_token = -1;    /* legacy numeric orientation */
static int waffle_orient_sample_token = -1; /* timestamped project-private notification */

static void
accel_say(const char *fmt, ...)
{
	char line[512];
	va_list ap;

	va_start(ap, fmt);
	int n = vsnprintf(line, sizeof(line), fmt, ap);
	va_end(ap);
	if (n > 0) {
		size_t len = (size_t)n < sizeof(line) ? (size_t)n : sizeof(line) - 1;
		(void)write(STDERR_FILENO, line, len);
	}
}

static CFNumberRef
accel_cfnum(int v)
{
	return CFNumberCreate(NULL, kCFNumberIntType, &v);
}

static void
accel_resolve_symbols(void)
{
	static bool resolved;

	if (resolved) {
		return;
	}
	resolved = true;
	fn_hid_event_create = (IOHIDEventRef (*)(CFAllocatorRef, uint32_t, uint64_t, uint32_t))
	    dlsym(RTLD_DEFAULT, "IOHIDEventCreate");
	fn_hid_accel_create = (IOHIDEventRef (*)(CFAllocatorRef, uint64_t, double, double, double, uint32_t))
	    dlsym(RTLD_DEFAULT, "IOHIDEventCreateAccelerometerEvent");
	fn_hid_gyro_create = (IOHIDEventRef (*)(CFAllocatorRef, uint64_t, double, double, double, uint32_t))
	    dlsym(RTLD_DEFAULT, "IOHIDEventCreateGyroEvent");
	fn_hid_compass_create = (IOHIDEventRef (*)(CFAllocatorRef, uint64_t, double, double, double, uint32_t))
	    dlsym(RTLD_DEFAULT, "IOHIDEventCreateCompassEvent");
	fn_hid_vendor_create = (IOHIDEventRef (*)(CFAllocatorRef, uint64_t, uint32_t, uint32_t, uint32_t,
	    const uint8_t *, CFIndex, uint32_t))
	    dlsym(RTLD_DEFAULT, "IOHIDEventCreateVendorDefinedEvent");
	accel_say("input26: waffle_accel: EventCreate=%p Accel=%p Gyro=%p Compass=%p Vendor=%p\n",
	    (void *)fn_hid_event_create, (void *)fn_hid_accel_create,
	    (void *)fn_hid_gyro_create, (void *)fn_hid_compass_create, (void *)fn_hid_vendor_create);
}

static void
waffle_fusion6_init(struct waffle_fusion6_state *st)
{
	memset(st, 0, sizeof(*st));
	st->qw = 1.0f;
	st->last_az = -1.0f;
}

static void
waffle_fusion6_gravity(float qx, float qy, float qz, float qw, float *gx, float *gy, float *gz)
{
	*gx = 2.0f * (qy * qw - qx * qz);
	*gy = -2.0f * (qx * qw + qy * qz);
	*gz = 2.0f * (qx * qx + qy * qy) - 1.0f;
}

/* Takes Apple-convention gravity-direction acceleration (g): resting face-up ~= (0, 0, -1). */
static void
waffle_fusion6_feed_accel(struct waffle_fusion6_state *st, float ax, float ay, float az)
{
	float n2 = ax * ax + ay * ay + az * az;

	if (!(n2 == n2) || n2 < 0.09f || n2 > 9.0f) {
		return;
	}
	st->last_ax = ax;
	st->last_ay = ay;
	st->last_az = az;
	st->has_accel = true;
	if (!st->initialized) {
		float inv = 1.0f / sqrtf(n2);
		float ux = ax * inv, uy = ay * inv, uz = az * inv;
		float w = 1.0f - uz;
		if (w < 1e-4f) {
			st->qx = 1.0f; st->qy = 0.0f; st->qz = 0.0f; st->qw = 0.0f;
		} else {
			float qx = -uy, qy = ux, qn = sqrtf(qx * qx + qy * qy + w * w);
			st->qx = qx / qn; st->qy = qy / qn; st->qz = 0.0f; st->qw = w / qn;
		}
		st->initialized = true;
	}
}

static void
waffle_fusion6_step_gyro(struct waffle_fusion6_state *st, float rx, float ry, float rz, float dt_s,
    bool correct, struct waffle_spu_fusion_report_v3 *out)
{
	float wx = rx, wy = ry, wz = rz;
	float gx, gy, gz, qx, qy, qz, qw, qn;

	/* Caller has verified a real interval. Never replace/clamp elapsed time. */
	if (!(dt_s > 0.0f && dt_s <= 0.10f)) return;
	if (correct && st->has_accel) {
		float a2 = st->last_ax * st->last_ax + st->last_ay * st->last_ay + st->last_az * st->last_az;
		if (a2 >= 0.36f && a2 <= 1.96f) {
			float inv = 1.0f / sqrtf(a2);
			float mx = st->last_ax * inv, my = st->last_ay * inv, mz = st->last_az * inv;
			waffle_fusion6_gravity(st->qx, st->qy, st->qz, st->qw, &gx, &gy, &gz);
			wx += 1.5f * (my * gz - mz * gy);
			wy += 1.5f * (mz * gx - mx * gz);
			wz += 1.5f * (mx * gy - my * gx);
		}
	}
	qx = st->qx + 0.5f * dt_s * ( st->qw * wx + st->qy * wz - st->qz * wy);
	qy = st->qy + 0.5f * dt_s * ( st->qw * wy + st->qz * wx - st->qx * wz);
	qz = st->qz + 0.5f * dt_s * ( st->qw * wz + st->qx * wy - st->qy * wx);
	qw = st->qw + 0.5f * dt_s * (-st->qx * wx - st->qy * wy - st->qz * wz);
	qn = sqrtf(qx * qx + qy * qy + qz * qz + qw * qw);
	if (!(qn == qn) || qn < 1e-6f) {
		st->qx = 0.0f; st->qy = 0.0f; st->qz = 0.0f; st->qw = 1.0f;
	} else {
		st->qx = qx / qn; st->qy = qy / qn; st->qz = qz / qn; st->qw = qw / qn;
	}
	waffle_fusion6_gravity(st->qx, st->qy, st->qz, st->qw, &gx, &gy, &gz);
	memset(out, 0, sizeof(*out));
	out->type = 3u;
	out->status = 0x0100u;
	out->client_id = ++st->seq;
	out->qx = st->qx; out->qy = st->qy; out->qz = st->qz; out->qw = st->qw;
	out->rx = rx; out->ry = ry; out->rz = rz;
	if (correct && st->has_accel) {
		out->ax = st->last_ax - gx;
		out->ay = st->last_ay - gy;
		out->az = st->last_az - gz;
	}
}

static IOHIDEventRef
make_orientation_event(uint64_t ts, uint32_t orient)
{
	if (!ts || !fn_hid_event_create || orient < 1 || orient > 6) {
		return NULL;
	}
	IOHIDEventRef ev = fn_hid_event_create(NULL, HID_EVENT_TYPE_ORIENTATION,
	    ts, 0);
	if (!ev) {
		return NULL;
	}
	IOHIDEventSetIntegerValue(ev, FIELD_IS_BUILT_IN, 1);
	IOHIDEventSetIntegerValue(ev, FIELD_ORIENT_TYPE, ORIENT_TYPE_DEVICE_USAGE);
	IOHIDEventSetIntegerValue(ev, FIELD_ORIENT_DEVICE_USAGE, (CFIndex)(ORIENT_USAGE_BASE + orient));
	return ev;
}

static IOHIDEventRef
make_accel_event(uint64_t ts, double ax, double ay, double az)
{
	if (!ts || !fn_hid_accel_create) {
		return NULL;
	}
	IOHIDEventRef ev = fn_hid_accel_create(NULL, ts, ax, ay, az, 0);
	if (!ev) {
		return NULL;
	}
	IOHIDEventSetIntegerValue(ev, FIELD_IS_BUILT_IN, 1);
	return ev;
}

static IOHIDEventRef
make_gyro_event(uint64_t ts, double gx, double gy, double gz)
{
	if (!ts) return NULL;
	uint64_t t = ts;
	IOHIDEventRef ev = NULL;

	if (fn_hid_gyro_create) {
		ev = fn_hid_gyro_create(NULL, t, gx, gy, gz, 0);
	} else if (fn_hid_event_create) {
		ev = fn_hid_event_create(NULL, HID_EVENT_TYPE_GYRO, t, 0);
		if (ev) {
			IOHIDEventSetFloatValue(ev, (HID_EVENT_TYPE_GYRO << 16) | 0u, gx);
			IOHIDEventSetFloatValue(ev, (HID_EVENT_TYPE_GYRO << 16) | 1u, gy);
			IOHIDEventSetFloatValue(ev, (HID_EVENT_TYPE_GYRO << 16) | 2u, gz);
		}
	}
	if (ev) {
		IOHIDEventSetIntegerValue(ev, FIELD_IS_BUILT_IN, 1);
	}
	return ev;
}

static IOHIDEventRef
make_compass_event(uint64_t ts, double mx, double my, double mz)
{
	if (!ts) return NULL;
	uint64_t t = ts;
	IOHIDEventRef ev = NULL;

	if (fn_hid_compass_create) {
		ev = fn_hid_compass_create(NULL, t, mx, my, mz, 0);
	} else if (fn_hid_event_create) {
		ev = fn_hid_event_create(NULL, HID_EVENT_TYPE_COMPASS, t, 0);
		if (ev) {
			IOHIDEventSetFloatValue(ev, (HID_EVENT_TYPE_COMPASS << 16) | 0u, mx);
			IOHIDEventSetFloatValue(ev, (HID_EVENT_TYPE_COMPASS << 16) | 1u, my);
			IOHIDEventSetFloatValue(ev, (HID_EVENT_TYPE_COMPASS << 16) | 2u, mz);
		}
	}
	if (ev) {
		IOHIDEventSetIntegerValue(ev, FIELD_IS_BUILT_IN, 1);
	}
	return ev;
}

static CFTypeRef
accel_copy_property(__unused void *target, void *refcon, __unused IOHIDServiceClientRef service, CFStringRef key)
{
	struct waffle_accel_service *srv = (struct waffle_accel_service *)refcon;
	pthread_mutex_lock(&property_lock);
	CFTypeRef val = (key && srv && srv->properties) ? CFDictionaryGetValue(srv->properties, key) : NULL;

	if (val) CFRetain(val);
	pthread_mutex_unlock(&property_lock);
	return val;
}

static Boolean
accel_set_property(__unused void *target, void *refcon, IOHIDServiceClientRef service, CFStringRef key, CFTypeRef value)
{
	struct waffle_accel_service *srv = (struct waffle_accel_service *)refcon;
	static unsigned prop_logs[4];

	if (!key || !srv || !srv->properties) return false;
	unsigned index = !strcmp(srv->name, "accel") ? 0 :
	    !strcmp(srv->name, "gyro") ? 1 :
	    !strcmp(srv->name, "compass") ? 2 : 3;
	bool rate = CFEqual(key, CFSTR("ReportInterval")) || CFEqual(key, CFSTR("ReportIntervalUS")) ||
	    CFEqual(key, CFSTR("SensorPropertyReportInterval"));
	bool batch = CFEqual(key, CFSTR("BatchInterval"));
	long long us = 0;
	if ((rate || batch) && value && (CFGetTypeID(value) != CFNumberGetTypeID() ||
	    !CFNumberGetValue(value, kCFNumberLongLongType, &us))) return false;
	unsigned applied = 0;
	unsigned floor = batch || index != 2 ? 5000u : 20000u; /* 200 Hz IMU; 50 Hz magnetic field. */
	if (us > 0 && us < 10000000LL) applied = (unsigned)us < floor ? floor : (unsigned)us;
	CFNumberRef actual = applied && (long long)applied != us ? accel_cfnum((int)applied) : NULL;
	pthread_mutex_lock(&property_lock);
	if (value) CFDictionarySetValue(srv->properties, key, actual ? (CFTypeRef)actual : value);
	else CFDictionaryRemoveValue(srv->properties, key);
	bool log_property = prop_logs[index] < 16;
	if (log_property) prop_logs[index]++;
	if (rate) atomic_store(&poll_us[index], applied ? applied : (index == 2 ? 20000u : 25000u));
	if (batch) atomic_store(&batch_us[index], applied);
	pthread_mutex_unlock(&property_lock);
	if (actual) CFRelease(actual);
	if (log_property) {
		char kbuf[96] = "?";
		const char *sname = (srv && srv->name) ? srv->name : "sensor";
		CFStringGetCString(key, kbuf, sizeof(kbuf), kCFStringEncodingUTF8);
		if (value && CFGetTypeID(value) == CFNumberGetTypeID()) {
			long long nv = 0;
			CFNumberGetValue(value, kCFNumberLongLongType, &nv);
			accel_say("input26: waffle_%s: setProperty %s=%lld (service=%p)\n", sname, kbuf, nv, (void *)service);
		} else if (value && CFGetTypeID(value) == CFBooleanGetTypeID()) {
			accel_say("input26: waffle_%s: setProperty %s=%s (service=%p)\n", sname, kbuf,
			    CFBooleanGetValue(value) ? "true" : "false", (void *)service);
		} else {
			accel_say("input26: waffle_%s: setProperty %s (service=%p)\n", sname, kbuf, (void *)service);
		}
	}
	if (key && value && CFEqual(key, CFSTR("DeviceOpenedByEventSystem")) &&
	    CFGetTypeID(value) == CFBooleanGetTypeID() && CFBooleanGetValue(value)) {
		atomic_store(&srv->opened, true);
	}
	return true;
}

/* Cached synchronous reads must not return an indefinitely stale event
 * when the ADSP stream goes quiet or loses its mapped sample clock. */
static bool
motion_ts_recent(uint64_t ts, uint64_t now, double max_age_ns)
{
	return ts && ts <= now && g_timebase.numer && g_timebase.denom &&
	    (double)(now-ts)*g_timebase.numer/g_timebase.denom <= max_age_ns;
}

static IOHIDEventRef
accel_copy_event(__unused void *target, __unused void *refcon, __unused IOHIDServiceClientRef service,
    uint32_t type, __unused IOHIDEventRef matching, __unused uint32_t options)
{
	uint64_t ts, gts, mts;
	double ax, ay, az, gx, gy, gz, mx, my, mz;
	uint32_t orient;

	pthread_mutex_lock(&accel_state_lock);
	ts = last_sample_ts;
	ax = last_ax;
	ay = last_ay;
	az = last_az;
	gts = last_gyro_ts;
	gx = last_gx;
	gy = last_gy;
	gz = last_gz;
	mts = last_mag_ts;
	mx = last_mx;
	my = last_my;
	mz = last_mz;
	orient = current_orient;
	pthread_mutex_unlock(&accel_state_lock);

	uint64_t now = mach_absolute_time();
	if (type == HID_EVENT_TYPE_ORIENTATION && motion_ts_recent(ts, now, 250e6) && orient >= 1 && orient <= 6) {
		return make_orientation_event(ts, orient);
	}
	if (type == HID_EVENT_TYPE_ACCELEROMETER && motion_ts_recent(ts, now, 250e6)) {
		return make_accel_event(ts, ax, ay, az);
	}
	if (type == HID_EVENT_TYPE_GYRO && motion_ts_recent(gts, now, 250e6)) {
		return make_gyro_event(gts, gx, gy, gz);
	}
	if (type == HID_EVENT_TYPE_COMPASS && motion_ts_recent(mts, now, 300e6)) {
		return make_compass_event(mts, mx, my, mz);
	}
	return NULL;
}

static void
accel_notification(__unused void *target, __unused void *refcon, __unused IOHIDServiceClientRef service,
    uint32_t type, __unused CFDictionaryRef property)
{
	if (type == 5) {
		static const char msg[] = "input26: waffle_accel: HID service reset; exiting for restart\n";
		(void)write(STDERR_FILENO, msg, sizeof(msg) - 1);
		_exit(1);
	}
}

static const struct waffle_virtual_callbacks accel_callbacks = {
	.version = 2,
	.notification = accel_notification,
	.setProperty = accel_set_property,
	.copyProperty = accel_copy_property,
	.copyEvent = accel_copy_event,
};

static IOHIDServiceClientRef
register_accel_service(IOHIDEventSystemClientRef client)
{
	struct waffle_accel_service *srv = calloc(1, sizeof(*srv));
	CFMutableDictionaryRef props = CFDictionaryCreateMutable(NULL, 0, &kCFTypeDictionaryKeyCallBacks,
	    &kCFTypeDictionaryValueCallBacks);
	CFMutableDictionaryRef pair0 = CFDictionaryCreateMutable(NULL, 0, &kCFTypeDictionaryKeyCallBacks,
	    &kCFTypeDictionaryValueCallBacks);
	CFMutableDictionaryRef pair1 = CFDictionaryCreateMutable(NULL, 0, &kCFTypeDictionaryKeyCallBacks,
	    &kCFTypeDictionaryValueCallBacks);
	CFNumberRef p_apple = accel_cfnum(HID_PAGE_APPLE_VENDOR);
	CFNumberRef u_accel = accel_cfnum(HID_USAGE_APPLE_ACCELEROMETER);
	CFNumberRef p_sensor = accel_cfnum(HID_PAGE_SENSOR);
	CFNumberRef u_orient = accel_cfnum(HID_USAGE_SENSOR_ORIENTATION);
	CFNumberRef zero = accel_cfnum(0);
	CFNumberRef one = accel_cfnum(1);
	CFNumberRef interval = accel_cfnum(25000);
	CFArrayRef pairs = NULL;
	IOHIDServiceClientRef service = NULL;

	if (!srv || !props || !pair0 || !pair1 || !p_apple || !u_accel || !p_sensor || !u_orient || !zero || !one || !interval) {
		goto fail;
	}
	CFDictionarySetValue(pair0, CFSTR("DeviceUsagePage"), p_apple);
	CFDictionarySetValue(pair0, CFSTR("DeviceUsage"), u_accel);
	const void *pair_items[1] = { pair0 };
	pairs = CFArrayCreate(NULL, pair_items, 1, &kCFTypeArrayCallBacks);
	if (!pairs) {
		goto fail;
	}

	CFDictionarySetValue(props, CFSTR("PrimaryUsagePage"), p_apple);
	CFDictionarySetValue(props, CFSTR("PrimaryUsage"), u_accel);
	CFDictionarySetValue(props, CFSTR("DeviceUsagePage"), p_apple);
	CFDictionarySetValue(props, CFSTR("DeviceUsage"), u_accel);
	CFDictionarySetValue(props, CFSTR("DeviceUsagePairs"), pairs);
	CFDictionarySetValue(props, CFSTR("Built-In"), kCFBooleanTrue);
	CFDictionarySetValue(props, CFSTR("Transport"), CFSTR("SPI"));
	CFDictionarySetValue(props, CFSTR("Manufacturer"), CFSTR("annibale"));
	CFDictionarySetValue(props, CFSTR("Product"), CFSTR("Annibale accelerometer"));
	CFDictionarySetValue(props, CFSTR("VendorID"), zero);
	CFDictionarySetValue(props, CFSTR("ProductID"), zero);
	CFDictionarySetValue(props, CFSTR("ReportInterval"), zero);
	CFDictionarySetValue(props, CFSTR("BatchInterval"), zero);
	srv->name = "accel";
	srv->properties = props;

	service = IOHIDVirtualServiceClientCreateWithCallbacks(client, props, &accel_callbacks, NULL, srv);
	if (!service) {
		accel_say("input26: waffle_accel: virtual service registration failed\n");
		goto fail;
	}
	CFRelease(pair0);
	CFRelease(pair1);
	CFRelease(pairs);
	CFRelease(p_apple);
	CFRelease(u_accel);
	CFRelease(p_sensor);
	CFRelease(u_orient);
	CFRelease(zero);
	CFRelease(one);
	CFRelease(interval);
	return service;

fail:
	if (pairs) CFRelease(pairs);
	if (pair0) CFRelease(pair0);
	if (pair1) CFRelease(pair1);
	if (p_apple) CFRelease(p_apple);
	if (u_accel) CFRelease(u_accel);
	if (p_sensor) CFRelease(p_sensor);
	if (u_orient) CFRelease(u_orient);
	if (zero) CFRelease(zero);
	if (one) CFRelease(one);
	if (interval) CFRelease(interval);
	if (props) CFRelease(props);
	free(srv);
	return NULL;
}

static IOHIDServiceClientRef
register_simple_sensor_service(IOHIDEventSystemClientRef client, const char *name, CFStringRef product,
    int usage_page, int usage, int report_interval_us)
{
	struct waffle_accel_service *srv = calloc(1, sizeof(*srv));
	CFMutableDictionaryRef props = CFDictionaryCreateMutable(NULL, 0, &kCFTypeDictionaryKeyCallBacks,
	    &kCFTypeDictionaryValueCallBacks);
	CFMutableDictionaryRef pair0 = CFDictionaryCreateMutable(NULL, 0, &kCFTypeDictionaryKeyCallBacks,
	    &kCFTypeDictionaryValueCallBacks);
	CFNumberRef p_page = accel_cfnum(usage_page);
	CFNumberRef u_id = accel_cfnum(usage);
	CFNumberRef zero = accel_cfnum(0);
	CFNumberRef one = accel_cfnum(1);
	CFNumberRef interval = accel_cfnum(report_interval_us);
	CFArrayRef pairs = NULL;
	IOHIDServiceClientRef service = NULL;

	if (!srv || !props || !pair0 || !p_page || !u_id || !zero || !one || !interval) {
		goto fail;
	}
	CFDictionarySetValue(pair0, CFSTR("DeviceUsagePage"), p_page);
	CFDictionarySetValue(pair0, CFSTR("DeviceUsage"), u_id);
	const void *pair_items[1] = { pair0 };
	pairs = CFArrayCreate(NULL, pair_items, 1, &kCFTypeArrayCallBacks);
	if (!pairs) {
		goto fail;
	}

	CFDictionarySetValue(props, CFSTR("PrimaryUsagePage"), p_page);
	CFDictionarySetValue(props, CFSTR("PrimaryUsage"), u_id);
	CFDictionarySetValue(props, CFSTR("DeviceUsagePage"), p_page);
	CFDictionarySetValue(props, CFSTR("DeviceUsage"), u_id);
	CFDictionarySetValue(props, CFSTR("DeviceUsagePairs"), pairs);
	CFDictionarySetValue(props, CFSTR("Built-In"), kCFBooleanTrue);
	CFDictionarySetValue(props, CFSTR("Transport"), CFSTR("SPI"));
	CFDictionarySetValue(props, CFSTR("Manufacturer"), CFSTR("annibale"));
	CFDictionarySetValue(props, CFSTR("Product"), product);
	CFDictionarySetValue(props, CFSTR("VendorID"), zero);
	CFDictionarySetValue(props, CFSTR("ProductID"), zero);
	CFDictionarySetValue(props, CFSTR("ReportInterval"), zero);
	CFDictionarySetValue(props, CFSTR("BatchInterval"), zero);
	(void)report_interval_us;
	srv->name = name;
	srv->properties = props;

	service = IOHIDVirtualServiceClientCreateWithCallbacks(client, props, &accel_callbacks, NULL, srv);
	if (!service) {
		accel_say("input26: waffle_%s: virtual service registration failed\n", name);
		goto fail;
	}
	CFRelease(pair0);
	CFRelease(pairs);
	CFRelease(p_page);
	CFRelease(u_id);
	CFRelease(zero);
	CFRelease(one);
	CFRelease(interval);
	return service;

fail:
	if (pairs) CFRelease(pairs);
	if (pair0) CFRelease(pair0);
	if (p_page) CFRelease(p_page);
	if (u_id) CFRelease(u_id);
	if (zero) CFRelease(zero);
	if (one) CFRelease(one);
	if (interval) CFRelease(interval);
	if (props) CFRelease(props);
	free(srv);
	return NULL;
}

static uint32_t
classify_orientation(double gx, double gy, double gz, uint32_t prev)
{
	double norm2 = gx * gx + gy * gy + gz * gz;

	if (!isfinite(norm2) || norm2 < 0.25 || norm2 > 2.56) {
		return prev;    /* ignore free-fall or strong shake */
	}
	double norm = sqrt(norm2);
	double az = fabs(gz) / norm;
	if (az > 0.85) {
		return gz >= 0.0 ? 5u : 6u;    /* FaceUp / FaceDown */
	}
	if (az >= 0.80) {
		return prev;    /* hysteresis band between flat and upright */
	}
	double xy = sqrt(gx * gx + gy * gy);
	if (xy < 0.15) {
		return prev;
	}
	/* Angle in XY plane: 0 = pure portrait, pi/2 = pure landscape.
	 * Use ~20 deg hysteresis (35/55 deg) when switching between portrait and landscape,
	 * and a narrower 40/50 deg band when emerging from flat/unknown. */
	double angle = atan2(fabs(gx), fabs(gy));
	double port_max = (prev >= 1 && prev <= 4) ? (35.0 * (M_PI / 180.0)) : (40.0 * (M_PI / 180.0));
	double land_min = (prev >= 1 && prev <= 4) ? (55.0 * (M_PI / 180.0)) : (50.0 * (M_PI / 180.0));
	if (angle < port_max) {
		return gy >= 0.0 ? 1u : 2u;    /* Portrait / PortraitUpsideDown */
	}
	if (angle > land_min) {
		return gx >= 0.0 ? 3u : 4u;    /* LandscapeLeft / LandscapeRight */
	}
	return prev;
}

static const char *
orient_name(uint32_t o)
{
	switch (o) {
	case 1: return "portrait";
	case 2: return "upside-down";
	case 3: return "landscape-left";
	case 4: return "landscape-right";
	case 5: return "face-up";
	case 6: return "face-down";
	default: return "unknown";
	}
}

/* BEGIN WAFFLE_LIFT
 * The local sns_tilt_to_wake registry uses a 1.1 s window and 160 ms
 * stability check. Require a flat start and an upright, face-up finish.
 * Samples are Android-specific force, in g, before the HID sign inversion. */
struct lift_state {
	uint64_t last, flat, armed, held, cooldown;
};

static bool
lift_step(struct lift_state *s, uint64_t now, double x, double y, double z, bool clear)
{
	if (!clear || now <= s->last || now - s->last > 150 || now < s->cooldown) {
		s->flat = s->held = s->armed = 0;
	}
	s->last = now;
	if (!clear || now < s->cooldown) return false;
	double g2 = x*x + y*y + z*z;
	bool stable = g2 >= 0.78 && g2 <= 1.25;
	if (stable && z > 0.90 && fabs(x) < 0.24 && fabs(y) < 0.20) {
		if (!s->flat) s->flat = now;
		if (now - s->flat >= 160) s->armed = now;
		s->held = 0;
		return false;
	}
	s->flat = 0;
	if (!s->armed || now - s->armed > 1100 || z < -0.15) {
		s->armed = s->held = 0;
		return false;
	}
	if (!stable || y < 0.50 || z < 0 || z > 0.87 || fabs(x) > 0.38) {
		s->held = 0;
		return false;
	}
	if (!s->held) s->held = now;
	if (now - s->held < 160) return false;
	s->armed = s->held = 0;
	s->cooldown = now + 5000;
	return true;
}
/* END WAFFLE_LIFT */

extern bool waffle_proximity_clear(void);
static int lift_token = -1;
static struct lift_state lift;
static void
lift_invalidate(void)
{
	/* Keep cooldown, but never finish an interrupted pickup gesture. */
	lift.last = lift.flat = lift.held = lift.armed = 0;
}
static void
lift_poll(uint64_t ts, double x, double y, double z)
{
	if (lift_token < 0) return;
	uint64_t clock = mach_absolute_time();
	if (!ts || ts > clock || (double)(clock-ts) * g_timebase.numer/g_timebase.denom > 150e6) return;
	uint64_t now = (uint64_t)((double)ts * g_timebase.numer / g_timebase.denom / 1e6);
	if (now - lift.last < 32u) return;
	if (!lift_step(&lift, now, x, y, z, waffle_proximity_clear())) return;
	uint64_t blanked = 0;
	if (notify_get_state(lift_token, &blanked) != NOTIFY_STATUS_OK || blanked != 1) return;
	/* A local activity assertion can request illumination only. Never
	 * synthesize a lock key or change the phone's authentication state. */
	typedef int (*declare_fn)(CFStringRef, int, uint32_t *);
	typedef int (*release_fn)(uint32_t);
	declare_fn declare_activity = (declare_fn)dlsym(RTLD_DEFAULT, "IOPMAssertionDeclareUserActivity");
	release_fn release_activity = (release_fn)dlsym(RTLD_DEFAULT, "IOPMAssertionRelease");
	if (!declare_activity || !release_activity) return;
	uint32_t assertion = 0;
	int result = declare_activity(CFSTR("Waffle lift"), 0, &assertion);
	if (result == 0 && assertion) {
		/* Give powerd time to consume the local activity before releasing it.
		 * Finite hold; proximity and blanked gates remain mandatory. */
		dispatch_after(dispatch_time(DISPATCH_TIME_NOW, 1500LL * NSEC_PER_MSEC),
		    dispatch_get_global_queue(DISPATCH_QUEUE_PRIORITY_DEFAULT, 0), ^{
			(void)release_activity(assertion);
		});
	}
	accel_say("input26: lift activity status=%d\n", result);
}

static void
parse_accel_bootargs(void)
{
	char args[2048] = "";
	size_t sz = sizeof(args) - 1;

	if (sysctlbyname("kern.bootargs", args, &sz, NULL, 0) != 0) {
		return;
	}
	if (strstr(args, "waffle_raise=1") != NULL &&
	    notify_register_check("com.apple.springboard.hasBlankedScreen", &lift_token) != NOTIFY_STATUS_OK)
		lift_token = -1;
	if (strstr(args, "waffle_orient_notify=1") != NULL) {
		opt_notify_fallback = true;
	}
	if (strstr(args, "waffle_orient_swap=1") != NULL) {
		opt_swap_xy = true;
	}
	if (strstr(args, "waffle_orient_flipx=1") != NULL) {
		opt_sign_x = -1;
	}
	if (strstr(args, "waffle_orient_flipy=1") != NULL) {
		opt_sign_y = -1;
	}
	if (strstr(args, "waffle_orient_flipz=1") != NULL) {
		opt_sign_z = -1;
	}
}

/* HID ReportInterval controls the public event cadence. Always integrate
 * individual FIFO samples internally. Carry fractional-period remainder
 * across ticks (e.g. 16667 us from a 200 Hz source). Single sensor queue. */
struct waffle_gate { uint64_t due; unsigned request; };
static bool
waffle_gate_due(struct waffle_gate *gate, uint64_t now, unsigned period)
{
	if (!now || !period) return false;
	if (gate->request != period || !gate->due || now >= gate->due) {
		uint64_t next = now + period;
		if (gate->request == period && gate->due && now >= gate->due)
			next = now + period - (now - gate->due) % period;
		gate->due = next;
		gate->request = period;
		return true;
	}
	return false;
}
static bool
hid_due(unsigned sensor, uint64_t ts)
{
	static struct waffle_gate gate[4];
	uint64_t us = (uint64_t)((double)ts * g_timebase.numer / g_timebase.denom / 1000.0);
	return waffle_gate_due(&gate[sensor], us, atomic_load(&poll_us[sensor]));
}

/* Called on the sensor queue, never with accel_state_lock held. A cached
 * orientation is refreshed only by an actual newly mapped sample. */
static void
waffle_orientation_notify(uint32_t orientation, uint64_t sample_ms)
{
    static uint32_t last_legacy = UINT32_MAX;
    /* desired_wire describes the observed direction episode, even when
     * the notification service cannot publish it immediately. */
    static uint64_t desired_wire;
    static bool initial = true, pending_set, pending_event, pending_post;
    bool ready = waffle_orient_sample_token >= 0;
    if (initial && ready) {
        uint64_t previous = 0;
        if (notify_get_state(waffle_orient_sample_token, &previous) == NOTIFY_STATUS_OK)
            desired_wire = previous;
        else
            ready = false; /* Do not reuse an unknown prior publication generation. */
    }
    uint64_t next = desired_wire;
    bool event = false;
    bool due = waffle_orientation_next(desired_wire, orientation, sample_ms, initial, &next, &event);
    uint32_t state = (uint32_t)(next & WO_DIRECTION_MASK);
    if (waffle_orient_token >= 0 && last_legacy != state &&
        notify_set_state(waffle_orient_token, state) == NOTIFY_STATUS_OK) {
        last_legacy = state;
        (void)notify_post(WAFFLE_ORIENTATION_NAME);
    }
    if (!ready) return;
    if (due || pending_set) {
        desired_wire = next;
        initial = false;
        pending_set = true;
        pending_event |= event;
    }
    if (pending_set && notify_set_state(waffle_orient_sample_token, desired_wire) == NOTIFY_STATUS_OK) {
        pending_set = false;
        pending_post |= pending_event;
        pending_event = false;
    }
    /* A callback must observe the new state before its new event. */
    if (!pending_set && pending_post && notify_post(WAFFLE_ORIENTATION_SAMPLE_NAME) == NOTIFY_STATUS_OK)
        pending_post = false;
}

static bool
waffle_orientation_gravity_reliable(double gx, double gy, double gz)
{
    double norm2 = gx * gx + gy * gy + gz * gz;
    return isfinite(norm2) && norm2 >= 0.25 && norm2 <= 2.56;
}

static void
publish_accel(IOHIDEventSystemClientRef client, const struct wc_timed_event *sample)
{
	static unsigned log_count, accel_dispatches;
	const struct waffle_motion_snapshot_v1 snap = sample->sample;
	if (!sample->ap_valid) {
		lift_invalidate();
		candidate_orient = candidate_streak = 0;
		pthread_mutex_lock(&accel_state_lock);
		last_sample_ts = 0;
		g_fusion6.has_accel = false;
		pthread_mutex_unlock(&accel_state_lock);
		return;
	}
	if (!g_accel_service) {
		g_accel_service = register_accel_service(client);
	}
	if (!g_accel_service) {
		return;
	}

	double rx = (double)snap.sensor_xyz_milli[0] / 9806.65;
	double ry = (double)snap.sensor_xyz_milli[1] / 9806.65;
	double rz = (double)snap.sensor_xyz_milli[2] / 9806.65;
	if (opt_swap_xy) {
		double t = rx;
		rx = ry;
		ry = t;
	}
	double gx = rx * opt_sign_x;
	double gy = ry * opt_sign_y;
	double gz = rz * opt_sign_z;

	lift_poll(snap.received_at, gx, gy, gz);
	/* Apple accelerometer events report gravity direction (opposite of Android specific force). */
	double ax = -gx, ay = -gy, az = -gz;
	uint64_t ts = snap.received_at;

	pthread_mutex_lock(&accel_state_lock);
	last_sample_ts = ts;
	last_ax = ax;
	last_ay = ay;
	last_az = az;
	if (!g_fusion_clock_unmapped) waffle_fusion6_feed_accel(&g_fusion6, (float)ax, (float)ay, (float)az);
	uint32_t prev = current_orient;
	pthread_mutex_unlock(&accel_state_lock);

	/* Dispatch each fresh accelerometer sample. */
	IOHIDEventRef aev = hid_due(0, ts) ? make_accel_event(ts, ax, ay, az) : NULL;
	if (aev) {
		Boolean ok = IOHIDVirtualServiceClientDispatchEvent(g_accel_service, aev);
		if (accel_dispatches < 3 || (!ok && (accel_dispatches & 1023u) == 0)) {
			accel_say("input26: waffle_accel: accel dispatch #%u ok=%u g=(%.2f,%.2f,%.2f)\n",
			    accel_dispatches + 1, ok, ax, ay, az);
		}
		accel_dispatches++;
		CFRelease(aev);
	}

	uint32_t want = classify_orientation(gx, gy, gz, prev);
	uint64_t sample_ms = (uint64_t)((double)ts * g_timebase.numer / g_timebase.denom / 1e6);
	if (want == 0 || want == prev) {
		/* A plausible gravity vector in a hysteresis band may retain the
         * orientation, but free fall or strong shaking is not a new
         * observation of that direction. Do not refresh it. */
        if (want != 0 && waffle_orientation_gravity_reliable(gx, gy, gz))
            waffle_orientation_notify(want, sample_ms);
		candidate_orient = 0;
		candidate_streak = 0;
		return;
	}
	if (want != candidate_orient) {
		candidate_orient = want;
		candidate_streak = 1;
		return;
	}
	if (++candidate_streak < 2) {
		return;
	}
	candidate_orient = 0;
	candidate_streak = 0;

	pthread_mutex_lock(&accel_state_lock);
	current_orient = want;
	pthread_mutex_unlock(&accel_state_lock);

	IOHIDEventRef oev = make_orientation_event(ts, want);
	Boolean ok = false;
	if (oev) {
		ok = IOHIDVirtualServiceClientDispatchEvent(g_accel_service, oev);
		CFRelease(oev);
	}
	waffle_orientation_notify(want, sample_ms);
	uint64_t raw_state = 0;
	if (raw_orient_token >= 0) {
		(void)notify_get_state(raw_orient_token, &raw_state);
		if (opt_notify_fallback && raw_state != want) {
			(void)notify_set_state(raw_orient_token, (uint64_t)want);
			(void)notify_post("com.apple.backboardd.rawOrientation");
		}
	}
	if (log_count++ < 40) {
		accel_say("input26: waffle_accel: orientation %u (%s) usage=%#x ok=%u rawNotify=%llu xyz=(%d,%d,%d)\n",
		    want, orient_name(want), ORIENT_USAGE_BASE + want, ok, (unsigned long long)raw_state,
		    snap.sensor_xyz_milli[0], snap.sensor_xyz_milli[1], snap.sensor_xyz_milli[2]);
	}
}

static void
publish_gyro(IOHIDEventSystemClientRef client, const struct wc_timed_event *sample)
{
	static unsigned gyro_dispatches, fusion_dispatches;
	const struct waffle_motion_snapshot_v1 snap = sample->sample;
	if (!sample->ap_valid && !sample->raw_valid) return;

	if (!g_gyro_service) {
		g_gyro_service = register_simple_sensor_service(client, "gyro", CFSTR("Annibale gyroscope"),
		    HID_PAGE_APPLE_VENDOR, HID_USAGE_APPLE_GYRO, 25000);
	}
	if (!g_gyro_service) {
		return;
	}

	/* Kernel provides mrad/s; iOS 26 (23G90) CoreMotion/ARKit expects rad/s directly from Gyro HID events. */
	double scale = 1.0 / 1000.0;
	double rx = (double)snap.sensor_xyz_milli[0] * scale;
	double ry = (double)snap.sensor_xyz_milli[1] * scale;
	double rz = (double)snap.sensor_xyz_milli[2] * scale;
	if (opt_swap_xy) {
		double t = rx;
		rx = ry;
		ry = t;
	}
	double gx = rx * opt_sign_x;
	double gy = ry * opt_sign_y;
	double gz = rz * opt_sign_z;
	uint64_t ts = snap.received_at;
	struct waffle_spu_fusion_report_v3 frep;
	bool emit_fusion = false;

	/* Sequence already deduplicated. Fusion needs stationary samples too. */
	pthread_mutex_lock(&accel_state_lock);
	last_gyro_ts = ts;
	last_gx = gx;
	last_gy = gy;
	last_gz = gz;
	if (g_fusion_service && fn_hid_vendor_create) {
		g_fusion6.last_ts_abs = ts;
		bool correct = ts && last_sample_ts && ts >= last_sample_ts &&
		    (double)(ts-last_sample_ts)*g_timebase.numer/g_timebase.denom <= 100e6;
		if (ts && g_fusion_clock_unmapped && correct) {
			waffle_fusion6_feed_accel(&g_fusion6, (float)last_ax, (float)last_ay, (float)last_az);
		}
		g_fusion_clock_unmapped = !ts;
		if (sample->dt > 0.10) {
			uint64_t seq = g_fusion6.seq;
			waffle_fusion6_init(&g_fusion6);
			g_fusion6.seq = seq;
			if (correct) waffle_fusion6_feed_accel(&g_fusion6, (float)last_ax, (float)last_ay, (float)last_az);
		} else if (g_fusion6.initialized && sample->dt > 0.0) {
			/* No cross-clock accel correction on an unmapped gyro record. */
			waffle_fusion6_step_gyro(&g_fusion6, (float)gx, (float)gy, (float)gz,
			    (float)sample->dt, correct, &frep);
			emit_fusion = ts && correct;
		}
	}
	pthread_mutex_unlock(&accel_state_lock);

	IOHIDEventRef gev = ts && hid_due(1, ts) ? make_gyro_event(ts, gx, gy, gz) : NULL;
	if (gev) {
		Boolean ok = IOHIDVirtualServiceClientDispatchEvent(g_gyro_service, gev);
		if (gyro_dispatches < 3 || (!ok && (gyro_dispatches & 1023u) == 0)) {
			accel_say("input26: waffle_gyro: gyro dispatch #%u ok=%u rps=(%.4f,%.4f,%.4f)\n",
			    gyro_dispatches + 1, ok, gx, gy, gz);
		}
		gyro_dispatches++;
		CFRelease(gev);
	}
	if (emit_fusion && hid_due(3, ts)) {
		IOHIDEventRef fev = fn_hid_vendor_create(NULL, ts, HID_PAGE_APPLE_SENSOR, HID_USAGE_APPLE_FUSION,
		    0u, (const uint8_t *)&frep, (CFIndex)sizeof(frep), 0u);
		if (fev) {
			IOHIDEventSetIntegerValue(fev, FIELD_IS_BUILT_IN, 1);
			Boolean ok = IOHIDVirtualServiceClientDispatchEvent(g_fusion_service, fev);
			if (fusion_dispatches < 3 || (!ok && (fusion_dispatches & 1023u) == 0)) {
				accel_say("input26: waffle_fusion: fusion6 dispatch #%u ok=%u q=(%.3f,%.3f,%.3f,%.3f)\n",
				    fusion_dispatches + 1, ok, frep.qx, frep.qy, frep.qz, frep.qw);
			}
			fusion_dispatches++;
			CFRelease(fev);
		}
	}
}

static void
publish_mag(IOHIDEventSystemClientRef client, const struct wc_timed_event *sample)
{
	static unsigned mag_dispatches;
	const struct waffle_motion_snapshot_v1 snap = sample->sample;
	if (!sample->ap_valid) {
		pthread_mutex_lock(&accel_state_lock);
		last_mag_ts = 0;
		pthread_mutex_unlock(&accel_state_lock);
		return;
	}

	if (!g_mag_service) {
		g_mag_service = register_simple_sensor_service(client, "compass", CFSTR("Annibale compass"),
		    HID_PAGE_APPLE_SENSOR, HID_USAGE_APPLE_COMPASS, 20000);
	}
	if (!g_mag_service) {
		return;
	}

	/* Kernel provides milli-uT (nT); IOHIDEventCreateCompassEvent expects uT. */
	double rx = (double)snap.sensor_xyz_milli[0] / 1000.0;
	double ry = (double)snap.sensor_xyz_milli[1] / 1000.0;
	double rz = (double)snap.sensor_xyz_milli[2] / 1000.0;
	if (opt_swap_xy) {
		double t = rx;
		rx = ry;
		ry = t;
	}
	double mx = rx * opt_sign_x;
	double my = ry * opt_sign_y;
	double mz = rz * opt_sign_z;
	uint64_t ts = snap.received_at;

	/* Sequence already deduplicated. Fusion needs stationary samples too. */
	pthread_mutex_lock(&accel_state_lock);
	last_mag_ts = ts;
	last_mx = mx;
	last_my = my;
	last_mz = mz;
	pthread_mutex_unlock(&accel_state_lock);

	IOHIDEventRef mev = hid_due(2, ts) ? make_compass_event(ts, mx, my, mz) : NULL;
	if (mev) {
		Boolean ok = IOHIDVirtualServiceClientDispatchEvent(g_mag_service, mev);
		if (mag_dispatches < 3 || (!ok && (mag_dispatches & 1023u) == 0)) {
			accel_say("input26: waffle_compass: compass dispatch #%u ok=%u uT=(%.2f,%.2f,%.2f)\n",
			    mag_dispatches + 1, ok, mx, my, mz);
		}
		mag_dispatches++;
		CFRelease(mev);
	}
}

/* A real gap/epoch change invalidates published cached values and prevents a
 * synthetic interval across disconnection. Keep the vendor report sequence
 * monotonic even when the orientation must be re-initialized. */
static void
motion_invalidate(unsigned mask)
{
	if (mask & 1u) {
		lift_invalidate();
		candidate_orient = candidate_streak = 0;
	}
	pthread_mutex_lock(&accel_state_lock);
	if (mask & 1u) { last_sample_ts = 0; current_orient = 0; }
	if (mask & 2u) last_gyro_ts = 0;
	if (mask & 4u) last_mag_ts = 0;
	if (mask & 3u) {
		uint64_t seq = g_fusion6.seq;
		waffle_fusion6_init(&g_fusion6);
		g_fusion6.seq = seq;
		g_fusion_clock_unmapped = false;
	}
	pthread_mutex_unlock(&accel_state_lock);
	if (mask & 1u) waffle_orientation_notify(0u, 0u);
}

/* Serial ownership; no fabricated sample timestamps when AP mapping fails. */
static void
poll_motion(IOHIDEventSystemClientRef client)
{
	static int fd = -1;
	static struct wc_timed_reader reader;
	if (fd < 0) fd = open(ANNIBALE_SENSORS_DEVICE, O_RDONLY | O_NONBLOCK);
	if (fd < 0) return;
	struct wc_timed_window rows[3];
	unsigned idx[3] = {0};
	bool reopen = false;
	unsigned reset = wc_timed_read(fd, &reader, rows, &reopen);
	if (reopen) { close(fd); fd = -1; }
	if (reset) motion_invalidate(reset);
	struct wc_timed_event event;
	int k;
	while ((k = wc_timed_next(&reader, rows, idx, g_timebase.numer, g_timebase.denom, &event)) >= 0) {
		if (event.discontinuity && !(reset & (1u << k))) motion_invalidate(1u << k);
		reset &= ~(1u << k);
		if (k == 0) publish_accel(client, &event);
		else if (k == 1) publish_gyro(client, &event);
		else publish_mag(client, &event);
	}
}

void
waffle_accel_start(IOHIDEventSystemClientRef client, dispatch_queue_t sensor_queue)
{
	accel_resolve_symbols();
	parse_accel_bootargs();
	if (mach_timebase_info(&g_timebase) != KERN_SUCCESS ||
	    !g_timebase.numer || !g_timebase.denom) return;
	waffle_fusion6_init(&g_fusion6);
	(void)notify_register_check("com.apple.backboardd.rawOrientation", &raw_orient_token);
	(void)notify_register_check(WAFFLE_ORIENTATION_NAME, &waffle_orient_token);
	(void)notify_register_check(WAFFLE_ORIENTATION_SAMPLE_NAME, &waffle_orient_sample_token);
	waffle_orientation_notify(0u, 0u);

	/* Register all IMU virtual HID services eagerly so backboardd/CoreMotion find them at boot
	 * instead of giving up while ADSP SSC is still loading registry files. */
	g_accel_service = register_accel_service(client);
	g_gyro_service = register_simple_sensor_service(client, "gyro", CFSTR("Annibale gyroscope"),
	    HID_PAGE_APPLE_VENDOR, HID_USAGE_APPLE_GYRO, 25000);
	g_mag_service = register_simple_sensor_service(client, "compass", CFSTR("Annibale compass"),
	    HID_PAGE_APPLE_SENSOR, HID_USAGE_APPLE_COMPASS, 20000);
	g_fusion_service = register_simple_sensor_service(client, "fusion", CFSTR("Annibale SPU fusion"),
	    HID_PAGE_APPLE_SENSOR, HID_USAGE_APPLE_FUSION, 25000);
	accel_say("input26: waffle_accel: eager HID registered accel=%p gyro=%p compass=%p fusion=%p\n",
	    (void *)g_accel_service, (void *)g_gyro_service,
	    (void *)g_mag_service, (void *)g_fusion_service);

	dispatch_source_t timer = dispatch_source_create(DISPATCH_SOURCE_TYPE_TIMER, 0, 0, sensor_queue);
	if (!timer) {
		return;
	}
	dispatch_source_set_timer(timer, dispatch_time(DISPATCH_TIME_NOW, 25 * NSEC_PER_MSEC),
	    25 * NSEC_PER_MSEC, 5 * NSEC_PER_MSEC);
	__block unsigned period = 25000;
	dispatch_source_set_event_handler(timer, ^{
		poll_motion(client);
		/* Keep orientation responsive, honor faster HID clients down to 5 ms. */
		unsigned next = 25000;
		for (unsigned i = 0; i < 4; i++) {
			unsigned requested = atomic_load(&poll_us[i]);
			if (requested < next) next = requested;
			unsigned latency = atomic_load(&batch_us[i]);
			if (latency && latency < next) next = latency;
		}
		if (next < 5000) next = 5000;
		if (period != next) {
			period = next;
			uint64_t ns = (uint64_t)next * NSEC_PER_USEC;
			dispatch_source_set_timer(timer, dispatch_time(DISPATCH_TIME_NOW, ns), ns, ns / 10);
		}
	});
	dispatch_resume(timer);
	accel_say("input26: waffle_accel: poller started (adaptive 5-25 ms, accel+gyro+compass+fusion6, notify_fallback=%u, swap=%u)\n",
	    opt_notify_fallback, opt_swap_xy);
}
