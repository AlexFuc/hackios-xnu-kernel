/*
 * waffle (OnePlus 12): which way the phone is held, given to backboardd.
 *
 * backboardd takes the device's orientation from CoreMotion's CMDeviceOrientationManager alone (23G90,
 * disassembled; BKAccelerometer): it starts updates with a queue and a block, asks for the last one with
 * -deviceOrientationBlocking, and sends what it hears to the applications and SpringBoard. CoreMotion
 * asks the accelerometer's HID driver, which this phone has none of ("fHidDeviceInterface NULL", "No
 * reply for LastOrientation" in its log), so nothing ever turned, although input26-service works the
 * orientation out of the ADSP's accelerometer (waffle_accel.c) and nobody listens to the HID event it
 * sends. It also leaves the number under a Darwin notification; here, in backboardd, that becomes a
 * CMDeviceOrientation for the block CoreMotion would have called.
 *
 * Built into libannibale-sbmetal-experiment.dylib, which is injected into backboardd (etc/inject.conf); in
 * the other processes nothing happens. Boot-arg waffle_orient=0 leaves CoreMotion alone.
 * Compiled without ARC, as the rest of that library is.
 */
#import <Foundation/Foundation.h>
#include <dispatch/dispatch.h>
#include <dlfcn.h>
#include <notify.h>
#include <mach/mach_time.h>
#include "waffle_orientation_state.h"
#include <objc/runtime.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/sysctl.h>

#define WO_NAME WAFFLE_ORIENTATION_SAMPLE_NAME /* timestamped, private v2 state */

typedef void (^wo_handler)(id orientation, NSError *error);
typedef void (*wo_start_function)(id, SEL, NSOperationQueue *, wo_handler);
typedef void (*wo_stop_function)(id, SEL);
typedef id (*wo_blocking_function)(id, SEL);

@interface NSObject (WaffleOrientation)
- (id)initWithOrientation:(int)orientation andTimestamp:(double)timestamp;
@end

static Class wo_class;                  /* CMDeviceOrientation */
static wo_start_function wo_start0;
static wo_stop_function wo_stop0;
static wo_blocking_function wo_blocking0;
static int wo_token = -1;
static mach_timebase_info_data_t wo_timebase;
static uint64_t wo_delivery_generation; /* atomic; checked on the handler queue */

static dispatch_queue_t wo_serial;      /* what follows is used on it alone */
static id wo_owner;                     /* manager instance that owns the active handler */
static NSOperationQueue *wo_queue;
static wo_handler wo_block;

static void
wo_say(const char *format, ...)
{
	char line[256];
	va_list ap;

	va_start(ap, format);
	vsnprintf(line, sizeof(line), format, ap);
	va_end(ap);
	sysctlbyname("kern.annibale.say", NULL, NULL, line, strlen(line) + 1);
}

static uint64_t
wo_now_ms(void)
{
	if (!wo_timebase.denom || !wo_timebase.numer) return 0;
	return (uint64_t)((double)mach_absolute_time() * wo_timebase.numer / wo_timebase.denom / 1e6);
}

static bool
wo_read(struct waffle_orientation_sample *sample)
{
	uint64_t state = 0;
	if (wo_token < 0 || notify_get_state(wo_token, &state) != NOTIFY_STATUS_OK) return false;
	uint64_t now = wo_now_ms();
	return now && waffle_orientation_unpack(state, now, sample);
}

static int
wo_now(void)
{
	struct waffle_orientation_sample sample;
	return wo_read(&sample) ? (int)sample.orientation : 0;
}

static bool
wo_delivery_current(uint64_t generation, struct waffle_orientation_sample *sample)
{
    if (__atomic_load_n(&wo_delivery_generation, __ATOMIC_ACQUIRE) != generation) return false;
    struct waffle_orientation_sample latest;
    if (!wo_read(&latest) || latest.orientation != sample->orientation ||
        latest.epoch != sample->epoch || latest.ms < sample->ms ||
        __atomic_load_n(&wo_delivery_generation, __ATOMIC_ACQUIRE) != generation) return false;
    /* The queue may be delayed while a healthy stationary stream continues.
     * Deliver the latest real sample of this episode, not the old capture. */
    *sample = latest;
    return true;
}

static id
wo_make(struct waffle_orientation_sample sample)
{
	/* Preserve the actual boot-relative sample timestamp, not the time of
	 * a later getter or scheduled operation. */
	return [[[wo_class alloc] initWithOrientation:(int)sample.orientation andTimestamp:(double)sample.ms / 1000.0] autorelease];
}

/* On wo_serial: the orientation there is, to the block there is. */
static void
wo_deliver(void)
{
	static unsigned said;
	struct waffle_orientation_sample sample;
	if (!wo_read(&sample) || wo_block == nil) {
		return;
	}
	@autoreleasepool {
		wo_handler block = wo_block;
		uint64_t generation = __atomic_load_n(&wo_delivery_generation, __ATOMIC_RELAXED);
        if (said++ < 24) {
            wo_say("waffle_orient: %d is queued for backboardd\n", (int)sample.orientation);
        }
        void (^deliver)(void) = ^{
            @autoreleasepool {
                struct waffle_orientation_sample latest = sample;
                if (wo_delivery_current(generation, &latest)) {
                    id what = wo_make(latest);
                    if (what != nil) block(what, nil);
                }
            }
        };
        if (wo_queue != nil) {
            [wo_queue addOperationWithBlock:deliver];
        } else {
            dispatch_async(dispatch_get_main_queue(), deliver);
        }
	}
}

static void
wo_start(id self, SEL _cmd, NSOperationQueue *queue, wo_handler handler)
{
	wo_start0(self, _cmd, queue, handler);
	dispatch_async(wo_serial, ^{
		(void)__atomic_add_fetch(&wo_delivery_generation, 1u, __ATOMIC_RELEASE);
		wo_owner = self;
		if (wo_block != handler) {
			[wo_block release];
			wo_block = [handler copy];
		}
		if (wo_queue != queue) {
			[wo_queue release];
			wo_queue = [queue retain];
		}
		wo_say("waffle_orient: backboardd asks for the orientation (queue %d, block %d); it is %d\n", queue != nil,
		    handler != nil, wo_now());
		wo_deliver();
	});
}

static void
wo_stop(id self, SEL _cmd)
{
	wo_stop0(self, _cmd);
	dispatch_async(wo_serial, ^{
		if (wo_owner != self) {
			return;
		}
		(void)__atomic_add_fetch(&wo_delivery_generation, 1u, __ATOMIC_RELEASE);
		wo_owner = nil;
		[wo_block release];
		wo_block = nil;
		[wo_queue release];
		wo_queue = nil;
	});
}

static id
wo_blocking(id self, SEL _cmd)
{
	struct waffle_orientation_sample sample;
	id what = wo_read(&sample) ? wo_make(sample) : nil;

	return what != nil ? what : wo_blocking0(self, _cmd);
}

static BOOL
wo_yes(__unused id self, __unused SEL _cmd)
{
	return YES;
}

static IMP
wo_replace(Class class, SEL selector, IMP with)
{
	Method method = class_getInstanceMethod(class, selector);

	return method != NULL ? method_setImplementation(method, with) : NULL;
}

__attribute__((constructor)) static void
wo_install(void)
{
	char args[2048] = "";
	size_t size = sizeof(args) - 1;
	Class manager;

	if (strcmp(getprogname(), "backboardd") != 0) {
		return;
	}
	if (sysctlbyname("kern.bootargs", args, &size, NULL, 0) == 0 && strstr(args, "waffle_orient=0") != NULL) {
		return;
	}
	@autoreleasepool {
		if ((manager = objc_getClass("CMDeviceOrientationManager")) == Nil) {
			(void)dlopen("/System/Library/Frameworks/CoreMotion.framework/CoreMotion", RTLD_NOW);
			manager = objc_getClass("CMDeviceOrientationManager");
		}
		wo_class = objc_getClass("CMDeviceOrientation");
		if (manager == Nil || wo_class == Nil ||
		    ![wo_class instancesRespondToSelector:@selector(initWithOrientation:andTimestamp:)] ||
		    class_getInstanceMethod(manager, @selector(startDeviceOrientationUpdatesToQueue:withHandler:)) == NULL ||
		    class_getInstanceMethod(manager, @selector(stopDeviceOrientationUpdates)) == NULL ||
		    class_getInstanceMethod(manager, @selector(deviceOrientationBlocking)) == NULL) {
			wo_say("waffle_orient: CoreMotion's orientation manager is not the one known here: nothing is changed\n");
			return;
		}
		if (mach_timebase_info(&wo_timebase) != KERN_SUCCESS || !wo_timebase.numer || !wo_timebase.denom) return;
		wo_serial = dispatch_queue_create("com.annibale.waffle.orientation", DISPATCH_QUEUE_SERIAL);
		if (notify_register_dispatch(WO_NAME, &wo_token, wo_serial, ^(__unused int token) { wo_deliver(); }) !=
		    NOTIFY_STATUS_OK) {
			wo_token = -1;
			wo_say("waffle_orient: no notification to listen for: nothing is changed\n");
			return;
		}
		/* (the originals are in place before anybody but this thread runs: the library's constructors come first) */
		wo_start0 = (wo_start_function)wo_replace(manager, @selector(startDeviceOrientationUpdatesToQueue:withHandler:),
		    (IMP)wo_start);
		wo_stop0 = (wo_stop_function)wo_replace(manager, @selector(stopDeviceOrientationUpdates), (IMP)wo_stop);
		wo_blocking0 = (wo_blocking_function)wo_replace(manager, @selector(deviceOrientationBlocking), (IMP)wo_blocking);
		(void)wo_replace(manager, @selector(isDeviceOrientationAvailable), (IMP)wo_yes);
		(void)wo_replace(object_getClass(manager), @selector(isAvailable), (IMP)wo_yes);
		wo_say("waffle_orient: backboardd's orientation comes from input26-service; now %d\n", wo_now());
	}
}
