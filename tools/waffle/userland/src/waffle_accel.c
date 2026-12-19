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
#define HID_USAGE_APPLE_ACCELEROMETER           0x0003
#define HID_PAGE_SENSOR                         0x0020
#define HID_USAGE_SENSOR_ORIENTATION            0x008a

#define HID_EVENT_TYPE_ORIENTATION              10u
#define HID_EVENT_TYPE_ACCELEROMETER            13u
#define FIELD_IS_BUILT_IN                       0x4u
#define FIELD_ORIENT_TYPE                       0x000a0003u
#define FIELD_ORIENT_DEVICE_USAGE               0x000a0004u
#define ORIENT_TYPE_DEVICE_USAGE                1
#define ORIENT_USAGE_BASE                       0x64u

struct waffle_accel_snapshot_v1 {
	uint64_t received_at;
	uint64_t ssc_status;
	uint32_t sequence;
	int32_t  sensor_xyz_milli[3];
};
_Static_assert(sizeof(struct waffle_accel_snapshot_v1) == 32, "annibale accel snapshot v1 ABI");
#define ANNIBALE_SENSORS_GET_ACCEL_V1           _IOR('S', 4, struct waffle_accel_snapshot_v1)

struct waffle_accel_service {
	CFMutableDictionaryRef properties;
	_Atomic bool opened;
};

static IOHIDEventRef (*fn_hid_event_create)(CFAllocatorRef, uint32_t, uint64_t, uint32_t);
static IOHIDEventRef (*fn_hid_accel_create)(CFAllocatorRef, uint64_t, double, double, double, uint32_t);

static pthread_mutex_t accel_state_lock = PTHREAD_MUTEX_INITIALIZER;
static uint64_t last_sample_ts;
static double last_ax, last_ay, last_az;
static uint32_t current_orient;        /* 0=unknown, 1..6=UIDeviceOrientation */
static uint32_t candidate_orient;
static unsigned candidate_streak;
static bool opt_notify_fallback;
static bool opt_swap_xy;
static int opt_sign_x = 1, opt_sign_y = 1, opt_sign_z = 1;
static int raw_orient_token = -1;
static int waffle_orient_token = -1;    /* waffle_orient.m's WO_NAME */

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
	accel_say("input26: waffle_accel: IOHIDEventCreate=%p IOHIDEventCreateAccelerometerEvent=%p\n",
	    (void *)fn_hid_event_create, (void *)fn_hid_accel_create);
}

static IOHIDEventRef
make_orientation_event(uint64_t ts, uint32_t orient)
{
	if (!fn_hid_event_create || orient < 1 || orient > 6) {
		return NULL;
	}
	IOHIDEventRef ev = fn_hid_event_create(NULL, HID_EVENT_TYPE_ORIENTATION,
	    ts ? ts : mach_absolute_time(), 0);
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
	if (!fn_hid_accel_create) {
		return NULL;
	}
	IOHIDEventRef ev = fn_hid_accel_create(NULL, ts ? ts : mach_absolute_time(), ax, ay, az, 0);
	if (!ev) {
		return NULL;
	}
	IOHIDEventSetIntegerValue(ev, FIELD_IS_BUILT_IN, 1);
	return ev;
}

static CFTypeRef
accel_copy_property(__unused void *target, void *refcon, __unused IOHIDServiceClientRef service, CFStringRef key)
{
	struct waffle_accel_service *srv = (struct waffle_accel_service *)refcon;
	CFTypeRef val = (key && srv && srv->properties) ? CFDictionaryGetValue(srv->properties, key) : NULL;

	return val ? CFRetain(val) : NULL;
}

static Boolean
accel_set_property(__unused void *target, void *refcon, IOHIDServiceClientRef service, CFStringRef key, CFTypeRef value)
{
	struct waffle_accel_service *srv = (struct waffle_accel_service *)refcon;
	static unsigned prop_logs;

	if (key && value && srv && srv->properties) {
		CFDictionarySetValue(srv->properties, key, value);
	}
	if (key && prop_logs < 24) {
		char kbuf[96] = "?";
		CFStringGetCString(key, kbuf, sizeof(kbuf), kCFStringEncodingUTF8);
		prop_logs++;
		if (value && CFGetTypeID(value) == CFNumberGetTypeID()) {
			long long nv = 0;
			CFNumberGetValue(value, kCFNumberLongLongType, &nv);
			accel_say("input26: waffle_accel: setProperty %s=%lld (service=%p)\n", kbuf, nv, (void *)service);
		} else if (value && CFGetTypeID(value) == CFBooleanGetTypeID()) {
			accel_say("input26: waffle_accel: setProperty %s=%s (service=%p)\n", kbuf,
			    CFBooleanGetValue(value) ? "true" : "false", (void *)service);
		} else {
			accel_say("input26: waffle_accel: setProperty %s (service=%p)\n", kbuf, (void *)service);
		}
	}
	if (key && value && CFEqual(key, CFSTR("DeviceOpenedByEventSystem")) &&
	    CFGetTypeID(value) == CFBooleanGetTypeID() && CFBooleanGetValue(value)) {
		atomic_store(&srv->opened, true);
	}
	return true;
}

static IOHIDEventRef
accel_copy_event(__unused void *target, __unused void *refcon, __unused IOHIDServiceClientRef service,
    uint32_t type, __unused IOHIDEventRef matching, __unused uint32_t options)
{
	uint64_t ts;
	double ax, ay, az;
	uint32_t orient;

	pthread_mutex_lock(&accel_state_lock);
	ts = last_sample_ts;
	ax = last_ax;
	ay = last_ay;
	az = last_az;
	orient = current_orient;
	pthread_mutex_unlock(&accel_state_lock);

	if (type == HID_EVENT_TYPE_ORIENTATION && orient >= 1 && orient <= 6) {
		return make_orientation_event(ts, orient);
	}
	if (type == HID_EVENT_TYPE_ACCELEROMETER && ts != 0) {
		return make_accel_event(ts, ax, ay, az);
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
	CFNumberRef interval = accel_cfnum(25000);
	CFArrayRef pairs = NULL;
	IOHIDServiceClientRef service = NULL;

	if (!srv || !props || !pair0 || !pair1 || !p_apple || !u_accel || !p_sensor || !u_orient || !zero || !interval) {
		goto fail;
	}
	CFDictionarySetValue(pair0, CFSTR("DeviceUsagePage"), p_apple);
	CFDictionarySetValue(pair0, CFSTR("DeviceUsage"), u_accel);
	CFDictionarySetValue(pair1, CFSTR("DeviceUsagePage"), p_sensor);
	CFDictionarySetValue(pair1, CFSTR("DeviceUsage"), u_orient);
	const void *pair_items[2] = { pair0, pair1 };
	pairs = CFArrayCreate(NULL, pair_items, 2, &kCFTypeArrayCallBacks);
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
	CFDictionarySetValue(props, CFSTR("ReportInterval"), interval);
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
	if (interval) CFRelease(interval);
	if (props) CFRelease(props);
	free(srv);
	return NULL;
}

static uint32_t
classify_orientation(double gx, double gy, double gz, uint32_t prev)
{
	double norm2 = gx * gx + gy * gy + gz * gz;

	if (norm2 < 0.25 || norm2 > 2.56) {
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

static void
parse_accel_bootargs(void)
{
	char args[1024] = "";
	size_t sz = sizeof(args) - 1;

	if (sysctlbyname("kern.bootargs", args, &sz, NULL, 0) != 0) {
		return;
	}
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

static void
poll_accel(IOHIDEventSystemClientRef client)
{
	static int fd = -1;
	static bool disabled;
	static uint32_t last_seq;
	static IOHIDServiceClientRef accel_service;
	static unsigned log_count;
	static unsigned accel_dispatches;

	if (disabled) {
		return;
	}
	if (fd < 0) {
		fd = open(ANNIBALE_SENSORS_DEVICE, O_RDONLY | O_NONBLOCK);
		if (fd < 0) {
			return;
		}
	}
	struct waffle_accel_snapshot_v1 snap;
	memset(&snap, 0, sizeof(snap));
	if (ioctl(fd, ANNIBALE_SENSORS_GET_ACCEL_V1, &snap) != 0) {
		if (errno == ENOTTY) {
			accel_say("input26: waffle_accel: GET_ACCEL_V1 returned ENOTTY; disabled\n");
			disabled = true;
		} else if (errno == ENXIO || errno == EBADF) {
			close(fd);
			fd = -1;
		}
		return;
	}
	if (snap.received_at == 0 || snap.sequence == last_seq) {
		return;
	}
	last_seq = snap.sequence;

	if (!accel_service) {
		accel_service = register_accel_service(client);
		if (accel_service) {
			accel_say("input26: waffle_accel: service registered (%p), first sample seq=%u xyz=(%d,%d,%d) mm/s^2\n",
			    (void *)accel_service, snap.sequence,
			    snap.sensor_xyz_milli[0], snap.sensor_xyz_milli[1], snap.sensor_xyz_milli[2]);
		}
	}
	if (!accel_service) {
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

	/* Apple accelerometer events report gravity direction (opposite of Android specific force). */
	double ax = -gx, ay = -gy, az = -gz;
	uint64_t ts = snap.received_at;

	pthread_mutex_lock(&accel_state_lock);
	last_sample_ts = ts;
	last_ax = ax;
	last_ay = ay;
	last_az = az;
	uint32_t prev = current_orient;
	pthread_mutex_unlock(&accel_state_lock);

	/* Dispatch accelerometer sample (40 Hz via timer). */
	IOHIDEventRef aev = make_accel_event(ts, ax, ay, az);
	if (aev) {
		Boolean ok = IOHIDVirtualServiceClientDispatchEvent(accel_service, aev);
		if (accel_dispatches < 3 || !ok) {
			accel_say("input26: waffle_accel: accel dispatch #%u ok=%u g=(%.2f,%.2f,%.2f)\n",
			    accel_dispatches + 1, ok, ax, ay, az);
		}
		accel_dispatches++;
		CFRelease(aev);
	}

	uint32_t want = classify_orientation(gx, gy, gz, prev);
	if (want == 0 || want == prev) {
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
		ok = IOHIDVirtualServiceClientDispatchEvent(accel_service, oev);
		CFRelease(oev);
	}
	if (waffle_orient_token >= 0) {
		(void)notify_set_state(waffle_orient_token, (uint64_t)want);
		(void)notify_post("com.annibale.waffle.orientation");
	}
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

void
waffle_accel_start(IOHIDEventSystemClientRef client, dispatch_queue_t sensor_queue)
{
	accel_resolve_symbols();
	parse_accel_bootargs();
	(void)notify_register_check("com.apple.backboardd.rawOrientation", &raw_orient_token);
	(void)notify_register_check("com.annibale.waffle.orientation", &waffle_orient_token);

	dispatch_source_t timer = dispatch_source_create(DISPATCH_SOURCE_TYPE_TIMER, 0, 0, sensor_queue);
	if (!timer) {
		return;
	}
	dispatch_source_set_timer(timer, dispatch_time(DISPATCH_TIME_NOW, 25 * NSEC_PER_MSEC),
	    25 * NSEC_PER_MSEC, 5 * NSEC_PER_MSEC);
	dispatch_source_set_event_handler(timer, ^{
		poll_accel(client);
	});
	dispatch_resume(timer);
	accel_say("input26: waffle_accel: poller started (25 ms, notify_fallback=%u, swap=%u)\n",
	    opt_notify_fallback, opt_swap_xy);
}
