/*
 * waffle (OnePlus 12): the status bar's time and battery centred on the island the boot-args give.
 *
 * iOS 26's split status bar (SystemStatusUI's STUIStatusBarVisualProvider_DynamicSplit in
 * SpringBoard, UIKitCore's _UIStatusBarVisualProvider_DynamicSplit in applications) places
 * everything vertically from one rectangle, the sensor area: -setupInContainerView: (23G90,
 * disassembled) makes a "cutout" layout guide with
 *     cutout.top == container.top + sensor.y        cutout.height == sensor.height
 * a main-regions guide whose bottom is the cutout's bottom and whose height is the same, and
 * centres every region on that guide. On iPhone18,3 the sensor area is the stock island, 14 points
 * down and 36.667 high, middle at 32.3; the OnePlus 12's island (island_top, island_h in tenths of
 * a point; waffle_island.m, the kernel's islandMask) has its middle at 22.1 for option D, and the
 * time and the battery were drawn 10 points below it (R2, 2026-12-17).
 *
 * After the original -setupInContainerView: (and statusbar26.m's, in whatever order they were
 * installed) this finds that one top constraint and moves it so that the cutout's middle -- and so
 * the regions' -- is the island's middle. The cutout's height is left alone, and nothing horizontal is
 * touched. Neither class keeps that constraint in an ivar, so nothing sets it back later.
 *
 * Built into libannibale-statusbar.dylib with statusbar26.m; without island_top and island_h among the
 * boot-args, or out of range, nothing here changes anything.
 */
#import <UIKit/UIKit.h>
#include <mach-o/dyld.h>
#include <math.h>
#include <objc/runtime.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/sysctl.h>
#include <unistd.h>

@interface NSObject (WaffleStatusBar)
- (UILayoutGuide *)cutoutLayoutGuide;
@end

typedef id (*ws_setup_function)(id, SEL, UIView *);

static double ws_middle;                /* points from the top: the island's middle */
static ws_setup_function ws_stui0, ws_uikit0;

static void
ws_say(const char *format, ...)
{
	char line[256];
	va_list ap;

	va_start(ap, format);
	vsnprintf(line, sizeof(line), format, ap);
	va_end(ap);
	fputs(line, stderr);
	sysctlbyname("kern.annibale.say", NULL, NULL, line, strlen(line) + 1);
}

static int
ws_arg(const char *args, const char *name, unsigned *out)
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

static void
ws_center(id provider, UIView *container)
{
	static int said;
	UILayoutGuide *cutout = [provider respondsToSelector:@selector(cutoutLayoutGuide)] ? [provider cutoutLayoutGuide] : nil;
	NSLayoutConstraint *top = nil, *height = nil;

	if (cutout == nil) {
		return;
	}
	for (NSLayoutConstraint *c in container.constraints) {
		if (c.firstItem == cutout && c.firstAttribute == NSLayoutAttributeTop && c.secondItem == container &&
		    c.secondAttribute == NSLayoutAttributeTop && c.relation == NSLayoutRelationEqual && c.multiplier == 1.0) {
			top = c;
		} else if (c.firstItem == cutout && c.firstAttribute == NSLayoutAttributeHeight && c.secondItem == nil &&
		    c.relation == NSLayoutRelationEqual) {
			height = c;
		}
	}
	if (top == nil || height == nil) {
		if (said++ < 2) {
			ws_say("waffle_statusbar: %s %s: cutout constraints not found (top %d height %d), left alone\n",
			    getprogname(), object_getClassName(provider), top != nil, height != nil);
		}
		return;
	}
	double was = top.constant, delta = ws_middle - (was + height.constant / 2);

	if (fabs(delta) < 0.05 || fabs(delta) > 30.0) {
		if (said++ < 2) {
			ws_say("waffle_statusbar: %s %s: cutout top %.2f height %.2f, a move of %.2f left undone\n",
			    getprogname(), object_getClassName(provider), was, height.constant, delta);
		}
		return;
	}
	top.constant = was + delta;
	if (said++ < 2) {
		ws_say("waffle_statusbar: %s %s: cutout top %.2f -> %.2f (height %.2f, middle %.1f)\n", getprogname(),
		    object_getClassName(provider), was, top.constant, height.constant, ws_middle);
	}
}

static id
ws_stui(id self, SEL cmd, UIView *container)
{
	id regions = ws_stui0(self, cmd, container);

	ws_center(self, container);
	return regions;
}

static id
ws_uikit(id self, SEL cmd, UIView *container)
{
	id regions = ws_uikit0(self, cmd, container);

	ws_center(self, container);
	return regions;
}

#include <pthread.h>

static pthread_mutex_t ws_lock = PTHREAD_MUTEX_INITIALIZER;

static void
ws_install(const char *name, IMP replacement, ws_setup_function *original)
{
	Class cls = objc_getClass(name);
	Method m = cls ? class_getInstanceMethod(cls, @selector(setupInContainerView:)) : NULL;
	const char *enc = m ? method_getTypeEncoding(m) : NULL;

	if (cls == Nil) {
		return;
	}
	if (enc == NULL || strcmp(enc, "@24@0:8@16") != 0 || class_getInstanceMethod(cls, @selector(cutoutLayoutGuide)) == NULL) {
		ws_say("waffle_statusbar: %s %s: setupInContainerView: is %s, left alone\n", getprogname(), name,
		    enc ? enc : "missing");
		*original = (ws_setup_function) 1;     /* not again */
		return;
	}
	/* Store original IMP before publishing replacement to avoid NULL-IMP dereference or double-swizzle recursion. */
	*original = (ws_setup_function) method_getImplementation(m);
	__sync_synchronize();
	(void) method_setImplementation(m, replacement);
}

static void
ws_added(const struct mach_header *header, intptr_t slide)
{
	(void) header;
	(void) slide;
	pthread_mutex_lock(&ws_lock);
	if (ws_stui0 == NULL) {
		ws_install("STUIStatusBarVisualProvider_DynamicSplit", (IMP) ws_stui, &ws_stui0);
	}
	if (ws_uikit0 == NULL) {
		ws_install("_UIStatusBarVisualProvider_DynamicSplit", (IMP) ws_uikit, &ws_uikit0);
	}
	pthread_mutex_unlock(&ws_lock);
}

__attribute__((constructor)) static void
waffle_statusbar_start(void)
{
	char args[2048] = "";
	size_t len = sizeof(args) - 1;
	unsigned top = 0, h = 0;

	if (sysctlbyname("kern.bootargs", args, &len, NULL, 0) != 0) {
		return;
	}
	args[len < sizeof(args) ? len : sizeof(args) - 1] = 0;
	if (!ws_arg(args, "island_top", &top) || !ws_arg(args, "island_h", &h) || top > 200 || h < 200 || h > 400) {
		return;
	}
	ws_middle = (top + h / 2.0) / 10.0;
	_dyld_register_func_for_add_image(ws_added);
}
