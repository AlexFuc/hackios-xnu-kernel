/*
 * waffle (OnePlus 12): the Dynamic Island's size, from the boot-args.
 *
 * iPhone18,3's island is 125.333 x 36.667 points, 14 points below the top edge
 * (-[SBUISystemApertureLayoutMetrics sensorRegionSize] and -_minimumScreenEdgeInset in
 * SpringBoardUIServices). It is drawn around two sensors; the OnePlus 12 has one round camera hole,
 * 22.8 points across with its middle 22.1 points from the top, which that island leaves partly
 * outside and dwarfs. Boot-args island_w, island_h and island_top (tenths of a point) give SpringBoard
 * another size and gap. The kernel reads the same three for the resting pill it draws on the panel
 * (MiniFramebufferRows.inc, islandMask), so the island at rest and the island iOS opens out of it are
 * one shape. Without them, or out of range, nothing here changes anything.
 *
 * Built into libannibale-sbmetal-experiment.dylib, which init inserts into SpringBoard; acts only there.
 * Each method is replaced only when its type encoding is the one 23G90 has.
 */
#import <Foundation/Foundation.h>
#import <UIKit/UIKit.h>
#include <objc/runtime.h>
#include <mach-o/dyld.h>
#include <math.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/sysctl.h>
#include <unistd.h>

static double wi_w, wi_h, wi_top;       /* points */
static int wi_hooked;
static CGSize (*wi_sensor0)(id, SEL);
static CGSize (*wi_inert0)(id, SEL);
static double (*wi_inset0)(id, SEL);
static NSDirectionalEdgeInsets (*wi_insets0)(id, SEL);

static void
wi_say(const char *format, ...)
{
	char line[256];
	va_list ap;

	va_start(ap, format);
	vsnprintf(line, sizeof(line), format, ap);
	va_end(ap);
	fputs(line, stderr);
	sysctlbyname("kern.annibale.say", NULL, NULL, line, strlen(line) + 1);
}

/* name=N among the boot-args, a whole word; false when absent */
static int
wi_arg(const char *args, const char *name, unsigned *out)
{
	size_t n = strlen(name);

	for (const char *p = args; (p = strstr(p, name)) != NULL; p += n) {
		if ((p == args || p[-1] == ' ') && p[n] == '=') {
			*out = (unsigned) strtoul(p + n + 1, NULL, 10);
			return 1;
		}
	}
	return 0;
}

static CGSize
wi_sensor(id self, SEL cmd)
{
	static int said;
	CGSize o = wi_sensor0(self, cmd);

	if (!said++) {
		wi_say("waffle_island: sensorRegionSize %.3f x %.3f -> %.1f x %.1f\n", o.width, o.height, wi_w, wi_h);
	}
	return CGSizeMake(wi_w, wi_h);
}

static CGSize
wi_inert(id self, SEL cmd)
{
	static int said;
	CGSize o = wi_inert0(self, cmd), s = wi_sensor0(self, sel_registerName("sensorRegionSize"));
	int same = fabs(o.width - s.width) < 0.01 && fabs(o.height - s.height) < 0.01;

	if (!said++) {
		wi_say("waffle_island: _inertSize %.3f x %.3f (%s the sensor region)%s\n", o.width, o.height,
		    same ? "is" : "is not", same ? ": follows it" : ": kept");
	}
	return same ? CGSizeMake(wi_w, wi_h) : o;
}

static double
wi_inset(id self, SEL cmd)
{
	static int said;
	double o = wi_inset0(self, cmd);

	if (!said++) {
		wi_say("waffle_island: _minimumScreenEdgeInset %.3f -> %.1f\n", o, wi_top);
	}
	return wi_top;
}

static NSDirectionalEdgeInsets
wi_insets(id self, SEL cmd)
{
	static int said;
	NSDirectionalEdgeInsets o = wi_insets0(self, cmd), r = o;
	double top0 = wi_inset0(self, sel_registerName("_minimumScreenEdgeInset"));

	if (fabs(o.top - top0) < 0.01) {
		r.top = wi_top;
	}
	if (!said++) {
		wi_say("waffle_island: minimumScreenEdgeInsets %.3f %.3f %.3f %.3f -> top %.1f\n", o.top, o.leading,
		    o.bottom, o.trailing, r.top);
	}
	return r;
}

#include <pthread.h>

static pthread_mutex_t wi_lock = PTHREAD_MUTEX_INITIALIZER;

static int
wi_replace(Class cls, const char *name, const char *encoding, IMP imp, IMP *orig)
{
	Method m = class_getInstanceMethod(cls, sel_registerName(name));
	const char *have = m ? method_getTypeEncoding(m) : NULL;

	if (!have || strcmp(have, encoding)) {
		wi_say("waffle_island: -%s: %s, left alone\n", name, have ? have : "missing");
		return 0;
	}
	/* Store original IMP before publishing replacement so concurrent callers never observe NULL *orig. */
	*orig = method_getImplementation(m);
	__sync_synchronize();
	(void)method_setImplementation(m, imp);
	return 1;
}

static void
wi_hook(void)
{
	Class cls;

	pthread_mutex_lock(&wi_lock);
	if (wi_hooked || (cls = objc_getClass("SBUISystemApertureLayoutMetrics")) == Nil) {
		pthread_mutex_unlock(&wi_lock);
		return;
	}
	wi_hooked = 1;
	/* the size and the gap are what the island's frame is made of; both or neither */
	if (!wi_replace(cls, "sensorRegionSize", "{CGSize=dd}16@0:8", (IMP) wi_sensor, (IMP *) &wi_sensor0)) {
		pthread_mutex_unlock(&wi_lock);
		return;
	}
	if (!wi_replace(cls, "_minimumScreenEdgeInset", "d16@0:8", (IMP) wi_inset, (IMP *) &wi_inset0)) {
		method_setImplementation(class_getInstanceMethod(cls, sel_registerName("sensorRegionSize")),
		    (IMP) wi_sensor0);
		pthread_mutex_unlock(&wi_lock);
		return;
	}
	wi_replace(cls, "_inertSize", "{CGSize=dd}16@0:8", (IMP) wi_inert, (IMP *) &wi_inert0);
	wi_replace(cls, "minimumScreenEdgeInsets", "{NSDirectionalEdgeInsets=dddd}16@0:8", (IMP) wi_insets,
	    (IMP *) &wi_insets0);
	pthread_mutex_unlock(&wi_lock);
	wi_say("waffle_island: SpringBoard[%d]: island %.1f x %.1f points, %.1f from the top\n", getpid(), wi_w, wi_h,
	    wi_top);
}

static void
wi_image_added(const struct mach_header *mh, intptr_t slide)
{
	(void) mh;
	(void) slide;
	wi_hook();
}

__attribute__((constructor)) static void
wi_install(void)
{
	char args[2048] = "";
	size_t size = sizeof(args) - 1;
	unsigned w, h, top;

	if (strcmp(getprogname(), "SpringBoard") || sysctlbyname("kern.bootargs", args, &size, NULL, 0) != 0) {
		return;
	}
	if (!wi_arg(args, "island_w", &w) || !wi_arg(args, "island_h", &h) || !wi_arg(args, "island_top", &top)) {
		return;
	}
	/* the kernel's own bounds (islandMask) */
	if (w < 600 || w > 1400 || h < 200 || h > 400 || top > 200) {
		wi_say("waffle_island: island_w=%u island_h=%u island_top=%u out of range: iOS's own island\n", w, h, top);
		return;
	}
	wi_w = w / 10.0;
	wi_h = h / 10.0;
	wi_top = top / 10.0;
	wi_hook();
	if (!wi_hooked) {
		/* SpringBoardUIServices not yet known to the runtime: at each image added, until it is */
		_dyld_register_func_for_add_image(wi_image_added);
	}
}
