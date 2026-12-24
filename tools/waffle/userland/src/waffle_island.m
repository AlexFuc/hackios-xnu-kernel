/*
 * waffle (OnePlus 12): Dynamic Island layout redesign + SpringBoard full-screen corner radius.
 *
 * Part A (Full-Screen Corner Radius):
 *   Hooks cornerRadiiForIndex: on the 6 full-screen endpoint SBSwitcherModifier classes so
 *   full-screen corners (>= 38.0 pt, iPhone 17's 62 pt) map cleanly to 37.2 pt (ColorOS exact
 *   134 px physical corner radius on OnePlus 12; overridable via boot-arg fb_corner_radius).
 *   Leaves UIScreen._displayCornerRadius, Dynamic Island, and App Switcher cards native.
 *
 * Part B (Dynamic Island Layout Redesign):
 *   iPhone18,3's island is 125.333 x 36.667 points, 14 points below the top edge
 *   (-[SBUISystemApertureLayoutMetrics sensorRegionSize] and -_minimumScreenEdgeInset in
 *   SpringBoardUIServices). Boot-args island_w, island_h and island_top (tenths of a point)
 *   give SpringBoard the panel's resting pill size and gap (matching MiniFramebufferRows.inc
 *   islandMask) AND lock active compact/minimal pill heights and corner radii to wi_h so
 *   resting and elongated pills share 100% identical vertical geometry.
 *
 * Built into libannibale-sbmetal-experiment.dylib (-fno-objc-arc -Wall -Wextra -Werror),
 * which init inserts into SpringBoard; acts only there. Every swizzle verifies the exact
 * 23G90 Objective-C type encoding and release-stores the original IMP before publishing.
 */
#import <Foundation/Foundation.h>
#import <UIKit/UIKit.h>
#include <mach-o/dyld.h>
#include <math.h>
#include <objc/message.h>
#include <objc/runtime.h>
#include <pthread.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/sysctl.h>
#include <unistd.h>

#define WI_CORNER_RADIUS_DEFAULT      37.2
#define WI_CORNER_RADIUS_THRESHOLD    38.0
#define WI_CORNER_RADIUS_MAX          62.0

typedef struct {
	double topLeft;
	double bottomLeft;
	double bottomRight;
	double topRight;
} wi_corner_radii_t;

typedef struct {
	CGSize size;
	double scale;
	double continuousCornerRadius;
} wi_icon_image_info_t;

typedef wi_corner_radii_t (*wi_corner_radii_fn)(id, SEL, unsigned long);

static pthread_mutex_t wi_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_mutex_t wi_cal_lock = PTHREAD_MUTEX_INITIALIZER;

/* Part B: Dynamic Island metrics state */
static int wi_island_enabled;
static double wi_w, wi_h, wi_top;       /* points */
static int wi_hooked;

static CGSize (*wi_sensor0)(id, SEL);
static CGSize (*wi_inert0)(id, SEL);
static double (*wi_inset0)(id, SEL);
static NSDirectionalEdgeInsets (*wi_insets0)(id, SEL);
static CGSize (*wi_min_compact0)(id, SEL);
static CGSize (*wi_max_compact0)(id, SEL);
static CGSize (*wi_concentric0)(id, SEL);
static CGSize (*wi_min_minimal0)(id, SEL);
static CGSize (*wi_max_hminimal0)(id, SEL);
static CGSize (*wi_max_lt0)(id, SEL);
static double (*wi_min_cr0)(id, SEL);

/* Part A: SpringBoard full-screen corner radius state */
static int wi_corner_enabled;
static double wi_corner_target = WI_CORNER_RADIUS_DEFAULT;
static int wi_corner_hooked;
static ptrdiff_t wi_deck_to_fs_dir_off = -1;

static wi_corner_radii_fn wi_fs_floor_cr0;
static wi_corner_radii_fn wi_deck_to_fs_cr0;
static wi_corner_radii_fn wi_home_cz_cr0;
static wi_corner_radii_fn wi_fs_cz_down_cr0;
static wi_corner_radii_fn wi_dosido_cr0;
static wi_corner_radii_fn wi_grid_to_active_cr0;

/* Part C: Calendar icon flicker fix state (SBCalendarIconImageProvider / SBHCalendarApplicationIcon) */
static int wi_cal_enabled;
static int wi_cal_hooked;
static NSString *wi_cal_isicon_key;
static id wi_cal_isicon_val;
static NSString *wi_cal_img_day_key;
static NSMutableDictionary *wi_cal_img_cache;
static _Thread_local int wi_in_cal_layer;

static id (*wi_cal_prepared_isicon0)(id, SEL);
static void (*wi_cal_reload_icon0)(id, SEL);
static void (*wi_cal_locale_changed0)(id, SEL);
static void (*wi_cal_override_date0)(id, SEL, id, id);
static id (*wi_cal_icon_layer0)(id, SEL, wi_icon_image_info_t, id, unsigned long long);
static BOOL (*wi_cal_supports_cache0)(id, SEL);
static BOOL (*wi_cal_is_cached0)(id, SEL, wi_icon_image_info_t, id, unsigned long long);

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

/* name=DOUBLE among the boot-args, a whole word; false when absent or invalid */
static int
wi_arg_double(const char *args, const char *name, double *out)
{
	size_t n = strlen(name);

	for (const char *p = args; (p = strstr(p, name)) != NULL; p += n) {
		if ((p == args || p[-1] == ' ') && p[n] == '=') {
			char *endp = NULL;
			double v = strtod(p + n + 1, &endp);
			if (endp != p + n + 1 && (*endp == '\0' || *endp == ' ') && v == v) {
				*out = v;
				return 1;
			}
		}
	}
	return 0;
}

static int
wi_replace(Class cls, const char *name, const char *encoding, IMP imp, IMP *orig)
{
	SEL sel = sel_registerName(name);
	Method m = cls != Nil ? class_getInstanceMethod(cls, sel) : NULL;
	const char *have = m ? method_getTypeEncoding(m) : NULL;

	if (!have || strcmp(have, encoding) != 0) {
		wi_say("waffle_island: -[%s %s]: %s, left alone\n",
		    cls != Nil ? class_getName(cls) : "(Nil)", name, have ? have : "missing");
		return 0;
	}
	IMP cur = method_getImplementation(m);
	if (cur == imp) {
		return 1;
	}
	/* Release-store original IMP BEFORE publishing replacement so concurrent callers
	 * doing acquire-loads never observe NULL *orig on ARM64e. */
	__atomic_store_n(orig, cur, __ATOMIC_RELEASE);
	if (!class_addMethod(cls, sel, imp, have)) {
		(void)method_setImplementation(m, imp);
	}
	return 1;
}

/* ---- Part A: SpringBoard full-screen corner radius (6 SBSwitcherModifier endpoints) ---- */

static inline double
wi_fs_corner_radius(double r, double target)
{
	if (!(r == r)) {
		return r;
	}
	return (r >= WI_CORNER_RADIUS_THRESHOLD && target < r) ? target : r;
}

static inline wi_corner_radii_t
wi_fs_corner_radii(wi_corner_radii_t r, double target)
{
	r.topLeft = wi_fs_corner_radius(r.topLeft, target);
	r.bottomLeft = wi_fs_corner_radius(r.bottomLeft, target);
	r.bottomRight = wi_fs_corner_radius(r.bottomRight, target);
	r.topRight = wi_fs_corner_radius(r.topRight, target);
	return r;
}

static bool
wi_sb_call_bool_sel(id obj, const char *sel_name)
{
	SEL s = sel_registerName(sel_name);
	if (obj == nil || !((BOOL (*)(id, SEL, SEL))objc_msgSend)(obj, sel_registerName("respondsToSelector:"), s)) {
		return false;
	}
	return ((BOOL (*)(id, SEL))objc_msgSend)(obj, s) ? true : false;
}

static wi_corner_radii_t
wi_sb_fs_floor_corner_radii(id self, SEL sel, unsigned long idx)
{
	wi_corner_radii_fn orig = __atomic_load_n(&wi_fs_floor_cr0, __ATOMIC_ACQUIRE);
	wi_corner_radii_t r = { 0.0, 0.0, 0.0, 0.0 };

	if (orig == NULL) {
		return r;
	}
	r = orig(self, sel, idx);
	return wi_fs_corner_radii(r, wi_corner_target);
}

static wi_corner_radii_t
wi_sb_deck_to_fs_corner_radii(id self, SEL sel, unsigned long idx)
{
	wi_corner_radii_fn orig = __atomic_load_n(&wi_deck_to_fs_cr0, __ATOMIC_ACQUIRE);
	wi_corner_radii_t r = { 0.0, 0.0, 0.0, 0.0 };
	ptrdiff_t off = __atomic_load_n(&wi_deck_to_fs_dir_off, __ATOMIC_ACQUIRE);

	if (orig == NULL) {
		return r;
	}
	r = orig(self, sel, idx);
	if (off > 0) {
		long dir = 1;
		memcpy(&dir, (const char *)self + off, sizeof(dir));
		if (dir == 0 && wi_sb_call_bool_sel(self, "isUpdatingLayout")) {
			r = wi_fs_corner_radii(r, wi_corner_target);
		}
	}
	return r;
}

static wi_corner_radii_t
wi_sb_home_cz_corner_radii(id self, SEL sel, unsigned long idx)
{
	wi_corner_radii_fn orig = __atomic_load_n(&wi_home_cz_cr0, __ATOMIC_ACQUIRE);
	wi_corner_radii_t r = { 0.0, 0.0, 0.0, 0.0 };

	if (orig == NULL) {
		return r;
	}
	r = orig(self, sel, idx);
	if (wi_sb_call_bool_sel(self, "isUpdatingLayout")) {
		r = wi_fs_corner_radii(r, wi_corner_target);
	}
	return r;
}

static wi_corner_radii_t
wi_sb_fs_cz_down_corner_radii(id self, SEL sel, unsigned long idx)
{
	wi_corner_radii_fn orig = __atomic_load_n(&wi_fs_cz_down_cr0, __ATOMIC_ACQUIRE);
	wi_corner_radii_t r = { 0.0, 0.0, 0.0, 0.0 };

	if (orig == NULL) {
		return r;
	}
	r = orig(self, sel, idx);
	if (wi_sb_call_bool_sel(self, "isPreparingLayout")) {
		r = wi_fs_corner_radii(r, wi_corner_target);
	}
	return r;
}

static wi_corner_radii_t
wi_sb_dosido_corner_radii(id self, SEL sel, unsigned long idx)
{
	wi_corner_radii_fn orig = __atomic_load_n(&wi_dosido_cr0, __ATOMIC_ACQUIRE);
	wi_corner_radii_t r = { 0.0, 0.0, 0.0, 0.0 };

	if (orig == NULL) {
		return r;
	}
	r = orig(self, sel, idx);
	if (wi_sb_call_bool_sel(self, "isUpdatingLayout")) {
		r = wi_fs_corner_radii(r, wi_corner_target);
	}
	return r;
}

static wi_corner_radii_t
wi_sb_grid_to_active_corner_radii(id self, SEL sel, unsigned long idx)
{
	wi_corner_radii_fn orig = __atomic_load_n(&wi_grid_to_active_cr0, __ATOMIC_ACQUIRE);
	wi_corner_radii_t r = { 0.0, 0.0, 0.0, 0.0 };

	if (orig == NULL) {
		return r;
	}
	r = orig(self, sel, idx);
	if (wi_sb_call_bool_sel(self, "_isEffectivelyFullScreen")) {
		r = wi_fs_corner_radii(r, wi_corner_target);
	}
	return r;
}

static void
wi_corner_hook(void)
{
	static const char *const k_cr_enc = "{UIRectCornerRadii=dddd}24@0:8Q16";
	Class fs_floor;
	int ok_fs = 0, ok_deck = 0, ok_hcz = 0, ok_fcd = 0, ok_dos = 0, ok_grid = 0;
	ptrdiff_t dir_off = -1;

	if (!wi_corner_enabled || __atomic_load_n(&wi_corner_hooked, __ATOMIC_ACQUIRE)) {
		return;
	}
	pthread_mutex_lock(&wi_lock);
	if (__atomic_load_n(&wi_corner_hooked, __ATOMIC_ACQUIRE) ||
	    (fs_floor = objc_getClass("_SBFullScreenAppFloorSwitcherModifier")) == Nil) {
		pthread_mutex_unlock(&wi_lock);
		return;
	}
	ok_fs = wi_replace(fs_floor, "cornerRadiiForIndex:", k_cr_enc,
	    (IMP)wi_sb_fs_floor_corner_radii, (IMP *)&wi_fs_floor_cr0);

	Class deck_to_fs = objc_getClass("SBDeckToFullScreenSwitcherModifier");
	if (deck_to_fs != Nil) {
		Ivar dir_iv = class_getInstanceVariable(deck_to_fs, "_direction");
		if (dir_iv != NULL) {
			dir_off = ivar_getOffset(dir_iv);
			__atomic_store_n(&wi_deck_to_fs_dir_off, dir_off, __ATOMIC_RELEASE);
			ok_deck = wi_replace(deck_to_fs, "cornerRadiiForIndex:", k_cr_enc,
			    (IMP)wi_sb_deck_to_fs_corner_radii, (IMP *)&wi_deck_to_fs_cr0);
		}
	}

	Class hcz = objc_getClass("SBHomeToFullScreenCenterZoomSwitcherModifier");
	if (hcz != Nil) {
		ok_hcz = wi_replace(hcz, "cornerRadiiForIndex:", k_cr_enc,
		    (IMP)wi_sb_home_cz_corner_radii, (IMP *)&wi_home_cz_cr0);
	}

	Class fcd = objc_getClass("SBFullScreenToHomeCenterZoomDownSwitcherModifier");
	if (fcd != Nil) {
		ok_fcd = wi_replace(fcd, "cornerRadiiForIndex:", k_cr_enc,
		    (IMP)wi_sb_fs_cz_down_corner_radii, (IMP *)&wi_fs_cz_down_cr0);
	}

	Class dos = objc_getClass("SBDosidoSwitcherModifier");
	if (dos != Nil) {
		ok_dos = wi_replace(dos, "cornerRadiiForIndex:", k_cr_enc,
		    (IMP)wi_sb_dosido_corner_radii, (IMP *)&wi_dosido_cr0);
	}

	Class g2a = objc_getClass("SBGridToActiveAppLayoutsSwitcherModifier");
	if (g2a != Nil) {
		ok_grid = wi_replace(g2a, "cornerRadiiForIndex:", k_cr_enc,
		    (IMP)wi_sb_grid_to_active_corner_radii, (IMP *)&wi_grid_to_active_cr0);
	}

	__atomic_store_n(&wi_corner_hooked, 1, __ATOMIC_RELEASE);
	pthread_mutex_unlock(&wi_lock);
	wi_say("waffle_island: corner-radius -> %.1fpt (floor=%d deck2fs=%d dirOff=%td hcz=%d fcd=%d dosido=%d grid2fs=%d)\n",
	    wi_corner_target, ok_fs, ok_deck, dir_off, ok_hcz, ok_fcd, ok_dos, ok_grid);
}

/* ---- Part B: Dynamic Island aesthetic redesign (SBUISystemApertureLayoutMetrics) ---- */

static CGSize
wi_sensor(id self, SEL cmd)
{
	static int said;
	CGSize (*orig)(id, SEL) = __atomic_load_n(&wi_sensor0, __ATOMIC_ACQUIRE);
	CGSize o = orig ? orig(self, cmd) : CGSizeMake(0.0, 0.0);

	if (!__atomic_exchange_n(&said, 1, __ATOMIC_RELAXED)) {
		wi_say("waffle_island: sensorRegionSize %.3f x %.3f -> %.1f x %.1f\n", o.width, o.height, wi_w, wi_h);
	}
	return CGSizeMake(wi_w, wi_h);
}

static CGSize
wi_inert(id self, SEL cmd)
{
	static int said;
	CGSize (*orig)(id, SEL) = __atomic_load_n(&wi_inert0, __ATOMIC_ACQUIRE);
	CGSize (*sensor_orig)(id, SEL) = __atomic_load_n(&wi_sensor0, __ATOMIC_ACQUIRE);
	CGSize o = orig ? orig(self, cmd) : CGSizeMake(0.0, 0.0);
	CGSize s = sensor_orig ? sensor_orig(self, sel_registerName("sensorRegionSize")) : CGSizeMake(0.0, 0.0);
	int same = fabs(o.width - s.width) < 0.01 && fabs(o.height - s.height) < 0.01;

	if (!__atomic_exchange_n(&said, 1, __ATOMIC_RELAXED)) {
		wi_say("waffle_island: _inertSize %.3f x %.3f (%s the sensor region)%s\n", o.width, o.height,
		    same ? "is" : "is not", same ? ": follows it" : ": kept");
	}
	return same ? CGSizeMake(wi_w, wi_h) : o;
}

static double
wi_inset(id self, SEL cmd)
{
	static int said;
	double (*orig)(id, SEL) = __atomic_load_n(&wi_inset0, __ATOMIC_ACQUIRE);
	double o = orig ? orig(self, cmd) : 0.0;

	if (!__atomic_exchange_n(&said, 1, __ATOMIC_RELAXED)) {
		wi_say("waffle_island: _minimumScreenEdgeInset %.3f -> %.1f\n", o, wi_top);
	}
	return wi_top;
}

static NSDirectionalEdgeInsets
wi_insets(id self, SEL cmd)
{
	static int said;
	NSDirectionalEdgeInsets (*orig)(id, SEL) = __atomic_load_n(&wi_insets0, __ATOMIC_ACQUIRE);
	double (*inset_orig)(id, SEL) = __atomic_load_n(&wi_inset0, __ATOMIC_ACQUIRE);
	NSDirectionalEdgeInsets o = orig ? orig(self, cmd) : NSDirectionalEdgeInsetsZero;
	NSDirectionalEdgeInsets r = o;
	double top0 = inset_orig ? inset_orig(self, sel_registerName("_minimumScreenEdgeInset")) : 0.0;

	if (fabs(o.top - top0) < 0.01) {
		r.top = wi_top;
	}
	if (!__atomic_exchange_n(&said, 1, __ATOMIC_RELAXED)) {
		wi_say("waffle_island: minimumScreenEdgeInsets %.3f %.3f %.3f %.3f -> top %.1f\n", o.top, o.leading,
		    o.bottom, o.trailing, r.top);
	}
	return r;
}

static CGSize
wi_min_compact(id self, SEL cmd)
{
	static int said;
	CGSize (*orig)(id, SEL) = __atomic_load_n(&wi_min_compact0, __ATOMIC_ACQUIRE);
	CGSize o = orig ? orig(self, cmd) : CGSizeMake(0.0, 0.0);

	if (!__atomic_exchange_n(&said, 1, __ATOMIC_RELAXED)) {
		wi_say("waffle_island: minimumCompactSize %.3f x %.3f -> %.1f x %.1f\n", o.width, o.height, wi_w, wi_h);
	}
	return CGSizeMake(wi_w, wi_h);
}

static CGSize
wi_max_compact(id self, SEL cmd)
{
	static int said;
	CGSize (*orig)(id, SEL) = __atomic_load_n(&wi_max_compact0, __ATOMIC_ACQUIRE);
	CGSize o = orig ? orig(self, cmd) : CGSizeMake(wi_w, wi_h);

	if (!__atomic_exchange_n(&said, 1, __ATOMIC_RELAXED)) {
		wi_say("waffle_island: maximumCompactSize %.3f x %.3f -> %.3f x %.1f\n", o.width, o.height, o.width, wi_h);
	}
	return CGSizeMake(o.width, wi_h);
}

static CGSize
wi_concentric(id self, SEL cmd)
{
	static int said;
	CGSize (*orig)(id, SEL) = __atomic_load_n(&wi_concentric0, __ATOMIC_ACQUIRE);
	CGSize o = orig ? orig(self, cmd) : CGSizeMake(0.0, 0.0);

	if (!__atomic_exchange_n(&said, 1, __ATOMIC_RELAXED)) {
		wi_say("waffle_island: compactConcentricAreaSize %.3f x %.3f -> %.1f x %.1f\n", o.width, o.height, wi_h, wi_h);
	}
	return CGSizeMake(wi_h, wi_h);
}

static CGSize
wi_min_minimal(id self, SEL cmd)
{
	static int said;
	CGSize (*orig)(id, SEL) = __atomic_load_n(&wi_min_minimal0, __ATOMIC_ACQUIRE);
	CGSize o = orig ? orig(self, cmd) : CGSizeMake(0.0, 0.0);

	if (!__atomic_exchange_n(&said, 1, __ATOMIC_RELAXED)) {
		wi_say("waffle_island: minimumMinimalSize %.3f x %.3f -> %.1f x %.1f\n", o.width, o.height, wi_h, wi_h);
	}
	return CGSizeMake(wi_h, wi_h);
}

static CGSize
wi_max_hminimal(id self, SEL cmd)
{
	static int said;
	CGSize (*orig)(id, SEL) = __atomic_load_n(&wi_max_hminimal0, __ATOMIC_ACQUIRE);
	CGSize o = orig ? orig(self, cmd) : CGSizeMake(wi_h, wi_h);

	if (!__atomic_exchange_n(&said, 1, __ATOMIC_RELAXED)) {
		wi_say("waffle_island: maximumHorizontalMinimalViewSize %.3f x %.3f -> %.3f x %.1f\n",
		    o.width, o.height, o.width, wi_h);
	}
	return CGSizeMake(o.width, wi_h);
}

static CGSize
wi_max_lt(id self, SEL cmd)
{
	static int said;
	CGSize (*orig)(id, SEL) = __atomic_load_n(&wi_max_lt0, __ATOMIC_ACQUIRE);
	CGSize o = orig ? orig(self, cmd) : CGSizeMake(wi_h, wi_h);

	if (!__atomic_exchange_n(&said, 1, __ATOMIC_RELAXED)) {
		wi_say("waffle_island: maximumLeadingTrailingViewSize %.3f x %.3f -> %.3f x %.1f\n",
		    o.width, o.height, o.width, wi_h);
	}
	return CGSizeMake(o.width, wi_h);
}

static double
wi_min_cr(id self, SEL cmd)
{
	static int said;
	double (*orig)(id, SEL) = __atomic_load_n(&wi_min_cr0, __ATOMIC_ACQUIRE);
	double o = orig ? orig(self, cmd) : 0.0;
	double r = wi_h * 0.5;

	if (!__atomic_exchange_n(&said, 1, __ATOMIC_RELAXED)) {
		wi_say("waffle_island: minimumContinuousCornerRadius %.3f -> %.2f\n", o, r);
	}
	return r;
}

static void
wi_hook(void)
{
	static const char *const k_size_enc = "{CGSize=dd}16@0:8";
	static const char *const k_double_enc = "d16@0:8";
	Class cls;
	int ok_compact = 0;

	if (!wi_island_enabled || __atomic_load_n(&wi_hooked, __ATOMIC_ACQUIRE)) {
		return;
	}
	pthread_mutex_lock(&wi_lock);
	if (__atomic_load_n(&wi_hooked, __ATOMIC_ACQUIRE) ||
	    (cls = objc_getClass("SBUISystemApertureLayoutMetrics")) == Nil) {
		pthread_mutex_unlock(&wi_lock);
		return;
	}
	/* the size and the gap are what the island's frame is made of; both or neither */
	if (!wi_replace(cls, "sensorRegionSize", k_size_enc, (IMP)wi_sensor, (IMP *)&wi_sensor0)) {
		__atomic_store_n(&wi_hooked, 1, __ATOMIC_RELEASE);
		pthread_mutex_unlock(&wi_lock);
		return;
	}
	if (!wi_replace(cls, "_minimumScreenEdgeInset", k_double_enc, (IMP)wi_inset, (IMP *)&wi_inset0)) {
		method_setImplementation(class_getInstanceMethod(cls, sel_registerName("sensorRegionSize")),
		    (IMP)__atomic_load_n(&wi_sensor0, __ATOMIC_ACQUIRE));
		__atomic_store_n(&wi_hooked, 1, __ATOMIC_RELEASE);
		pthread_mutex_unlock(&wi_lock);
		return;
	}
	wi_replace(cls, "_inertSize", k_size_enc, (IMP)wi_inert, (IMP *)&wi_inert0);
	wi_replace(cls, "minimumScreenEdgeInsets", "{NSDirectionalEdgeInsets=dddd}16@0:8",
	    (IMP)wi_insets, (IMP *)&wi_insets0);
	ok_compact += wi_replace(cls, "minimumCompactSize", k_size_enc, (IMP)wi_min_compact, (IMP *)&wi_min_compact0);
	ok_compact += wi_replace(cls, "maximumCompactSize", k_size_enc, (IMP)wi_max_compact, (IMP *)&wi_max_compact0);
	ok_compact += wi_replace(cls, "compactConcentricAreaSize", k_size_enc, (IMP)wi_concentric, (IMP *)&wi_concentric0);
	ok_compact += wi_replace(cls, "minimumMinimalSize", k_size_enc, (IMP)wi_min_minimal, (IMP *)&wi_min_minimal0);
	ok_compact += wi_replace(cls, "maximumHorizontalMinimalViewSize", k_size_enc,
	    (IMP)wi_max_hminimal, (IMP *)&wi_max_hminimal0);
	ok_compact += wi_replace(cls, "maximumLeadingTrailingViewSize", k_size_enc,
	    (IMP)wi_max_lt, (IMP *)&wi_max_lt0);
	ok_compact += wi_replace(cls, "minimumContinuousCornerRadius", k_double_enc,
	    (IMP)wi_min_cr, (IMP *)&wi_min_cr0);
	__atomic_store_n(&wi_hooked, 1, __ATOMIC_RELEASE);
	pthread_mutex_unlock(&wi_lock);
	wi_say("waffle_island: SpringBoard[%d]: island %.1f x %.1f points, %.1f from the top (layout hooks %d/7)\n",
	    getpid(), wi_w, wi_h, wi_top, ok_compact);
}

/* ---- Part C: Calendar icon flicker fix (SBCalendarIconImageProvider / SBHCalendarApplicationIcon) ---- */

static NSString *
wi_cal_copy_day_key(id provider)
{
	NSString *key = nil;

	@autoreleasepool {
		NSDate *date = nil;
		if (provider != nil) {
			SEL dtSel = sel_registerName("dateTimeController");
			if ([provider respondsToSelector:dtSel]) {
				id dtc = ((id (*)(id, SEL))objc_msgSend)(provider, dtSel);
				SEL ovSel = sel_registerName("overrideDate");
				if (dtc != nil && [dtc respondsToSelector:ovSel]) {
					id ov = ((id (*)(id, SEL))objc_msgSend)(dtc, ovSel);
					if ([ov isKindOfClass:[NSDate class]]) {
						date = (NSDate *)ov;
					}
				}
			}
		}
		if (date == nil) {
			date = [NSDate date];
		}
		NSCalendar *cal = [NSCalendar currentCalendar];
		NSDateComponents *dc = [cal components:(NSCalendarUnitYear | NSCalendarUnitMonth | NSCalendarUnitDay)
		                              fromDate:date];
		NSString *loc = [[NSLocale currentLocale] localeIdentifier];
		if (loc == nil) {
			loc = @"";
		}
		key = [[NSString alloc] initWithFormat:@"%ld-%ld-%ld|%@",
		    (long)[dc year], (long)[dc month], (long)[dc day], loc];
	}
	return key;
}

static NSString *
wi_cal_copy_img_key(NSString *dayKey, wi_icon_image_info_t info, id traitCollection, unsigned long long options)
{
	long style = 0;
	long legibility = 0;

	if (traitCollection != nil) {
		SEL stSel = sel_registerName("userInterfaceStyle");
		if ([traitCollection respondsToSelector:stSel]) {
			style = (long)((NSInteger (*)(id, SEL))objc_msgSend)(traitCollection, stSel);
		}
		SEL legSel = sel_registerName("legibilityWeight");
		if ([traitCollection respondsToSelector:legSel]) {
			legibility = (long)((NSInteger (*)(id, SEL))objc_msgSend)(traitCollection, legSel);
		}
	}
	return [[NSString alloc] initWithFormat:@"%@|%ld|%ld|%ldx%ld@%ld|r%ld|o%llu",
	    dayKey != nil ? dayKey : @"",
	    style, legibility,
	    lrint(info.size.width * 10.0), lrint(info.size.height * 10.0),
	    lrint(info.scale * 10.0), lrint(info.continuousCornerRadius * 10.0),
	    options];
}

static void
wi_cal_clear_cache(void)
{
	NSString *oldIsKey = nil;
	id oldIsVal = nil;
	NSString *oldImgDay = nil;
	NSMutableDictionary *oldImgDict = nil;

	pthread_mutex_lock(&wi_cal_lock);
	oldIsKey = wi_cal_isicon_key;
	wi_cal_isicon_key = nil;
	oldIsVal = wi_cal_isicon_val;
	wi_cal_isicon_val = nil;
	oldImgDay = wi_cal_img_day_key;
	wi_cal_img_day_key = nil;
	oldImgDict = wi_cal_img_cache;
	wi_cal_img_cache = nil;
	pthread_mutex_unlock(&wi_cal_lock);

	[oldIsKey release];
	[oldIsVal release];
	[oldImgDay release];
	[oldImgDict release];
}

static bool
wi_cal_cache_is_warm(id iconSelf)
{
	id provider = nil;
	if (iconSelf != nil) {
		SEL provSel = sel_registerName("imageProvider");
		if ([iconSelf respondsToSelector:provSel]) {
			provider = ((id (*)(id, SEL))objc_msgSend)(iconSelf, provSel);
		}
	}
	NSString *dayKey = wi_cal_copy_day_key(provider);
	if (dayKey == nil) {
		return false;
	}
	bool warm = false;
	pthread_mutex_lock(&wi_cal_lock);
	if (wi_cal_img_day_key != nil && [wi_cal_img_day_key isEqualToString:dayKey] &&
	    wi_cal_img_cache != nil && [wi_cal_img_cache count] > 0) {
		warm = true;
	} else if (wi_cal_isicon_key != nil && [wi_cal_isicon_key isEqualToString:dayKey] &&
	    wi_cal_isicon_val != nil) {
		warm = true;
	}
	pthread_mutex_unlock(&wi_cal_lock);
	[dayKey release];
	return warm;
}

static id
wi_cal_make_flat_layer(UIImage *img, wi_icon_image_info_t info)
{
	if (img == nil) {
		return nil;
	}
	CGImageRef cgImg = [img CGImage];
	if (cgImg == NULL) {
		return nil;
	}
	Class caTx = objc_getClass("CATransaction");
	Class caLayerCls = objc_getClass("CALayer");
	if (caTx == Nil || caLayerCls == Nil) {
		return nil;
	}
	id allocLayer = ((id (*)(id, SEL))objc_msgSend)((id)caLayerCls, sel_registerName("alloc"));
	id layer = allocLayer != nil ? ((id (*)(id, SEL))objc_msgSend)(allocLayer, sel_registerName("init")) : nil;
	if (layer == nil) {
		return nil;
	}
	double scale = info.scale > 0.0 ? info.scale : 3.0;
	((void (*)(id, SEL))objc_msgSend)((id)caTx, sel_registerName("begin"));
	((void (*)(id, SEL, BOOL))objc_msgSend)((id)caTx, sel_registerName("setDisableActions:"), YES);
	((void (*)(id, SEL, CGRect))objc_msgSend)(layer, sel_registerName("setBounds:"),
	    CGRectMake(0.0, 0.0, info.size.width, info.size.height));
	((void (*)(id, SEL, double))objc_msgSend)(layer, sel_registerName("setContentsScale:"), scale);
	((void (*)(id, SEL, id))objc_msgSend)(layer, sel_registerName("setContents:"), (id)cgImg);
	((void (*)(id, SEL))objc_msgSend)((id)caTx, sel_registerName("commit"));
	return [layer autorelease];
}

static id
wi_cal_prepared_isicon(id self, SEL cmd)
{
	NSString *dayKey = wi_cal_copy_day_key(self);
	if (dayKey != nil) {
		pthread_mutex_lock(&wi_cal_lock);
		if (wi_cal_isicon_val != nil && wi_cal_isicon_key != nil &&
		    [wi_cal_isicon_key isEqualToString:dayKey]) {
			id hit = [wi_cal_isicon_val retain];
			pthread_mutex_unlock(&wi_cal_lock);
			[dayKey release];
			return [hit autorelease];
		}
		pthread_mutex_unlock(&wi_cal_lock);
	}

	id (*orig)(id, SEL) = __atomic_load_n(&wi_cal_prepared_isicon0, __ATOMIC_ACQUIRE);
	id res = orig ? orig(self, cmd) : nil;
	if (res != nil && dayKey != nil) {
		NSString *oldKey = nil;
		id oldVal = nil;
		pthread_mutex_lock(&wi_cal_lock);
		oldKey = wi_cal_isicon_key;
		oldVal = wi_cal_isicon_val;
		wi_cal_isicon_key = [dayKey retain];
		wi_cal_isicon_val = [res retain];
		pthread_mutex_unlock(&wi_cal_lock);
		[oldKey release];
		[oldVal release];
	}
	[dayKey release];
	return res;
}

static void
wi_cal_reload_icon(id self, SEL cmd)
{
	wi_cal_clear_cache();
	void (*orig)(id, SEL) = __atomic_load_n(&wi_cal_reload_icon0, __ATOMIC_ACQUIRE);
	if (orig != NULL) {
		orig(self, cmd);
	}
}

static void
wi_cal_locale_changed(id self, SEL cmd)
{
	wi_cal_clear_cache();
	void (*orig)(id, SEL) = __atomic_load_n(&wi_cal_locale_changed0, __ATOMIC_ACQUIRE);
	if (orig != NULL) {
		orig(self, cmd);
	}
}

static void
wi_cal_override_date(id self, SEL cmd, id controller, id oldDate)
{
	wi_cal_clear_cache();
	void (*orig)(id, SEL, id, id) = __atomic_load_n(&wi_cal_override_date0, __ATOMIC_ACQUIRE);
	if (orig != NULL) {
		orig(self, cmd, controller, oldDate);
	}
}

static id
wi_cal_icon_layer(id self, SEL cmd, wi_icon_image_info_t info, id traitCollection, unsigned long long options)
{
	static int said;
	id (*orig)(id, SEL, wi_icon_image_info_t, id, unsigned long long) =
	    __atomic_load_n(&wi_cal_icon_layer0, __ATOMIC_ACQUIRE);

	if (wi_in_cal_layer > 0 || !(info.size.width > 0.0) || !(info.size.height > 0.0)) {
		return orig ? orig(self, cmd, info, traitCollection, options) : nil;
	}

	NSString *dayKey = wi_cal_copy_day_key(self);
	NSString *imgKey = wi_cal_copy_img_key(dayKey, info, traitCollection, options);
	UIImage *hit = nil;

	if (dayKey != nil && imgKey != nil) {
		pthread_mutex_lock(&wi_cal_lock);
		if (wi_cal_img_day_key != nil && [wi_cal_img_day_key isEqualToString:dayKey] &&
		    wi_cal_img_cache != nil) {
			UIImage *cached = (UIImage *)[wi_cal_img_cache objectForKey:imgKey];
			if (cached != nil) {
				hit = [cached retain];
			}
		}
		pthread_mutex_unlock(&wi_cal_lock);
	}

	if (hit == nil) {
		SEL imgSel = sel_registerName("iconImageWithInfo:traitCollection:options:");
		if ([self respondsToSelector:imgSel]) {
			wi_in_cal_layer++;
			@autoreleasepool {
				id generated = ((id (*)(id, SEL, wi_icon_image_info_t, id, unsigned long long))objc_msgSend)(
				    self, imgSel, info, traitCollection, options);
				if ([generated isKindOfClass:[UIImage class]] && [(UIImage *)generated CGImage] != NULL) {
					hit = [(UIImage *)generated retain];
				}
			}
			wi_in_cal_layer--;
		}
		if (hit != nil && dayKey != nil && imgKey != nil) {
			NSString *oldDay = nil;
			NSMutableDictionary *oldDict = nil;
			pthread_mutex_lock(&wi_cal_lock);
			if (wi_cal_img_day_key == nil || ![wi_cal_img_day_key isEqualToString:dayKey] ||
			    wi_cal_img_cache == nil) {
				oldDay = wi_cal_img_day_key;
				oldDict = wi_cal_img_cache;
				wi_cal_img_day_key = [dayKey retain];
				wi_cal_img_cache = [[NSMutableDictionary alloc] initWithCapacity:8];
			}
			if ([wi_cal_img_cache count] >= 16) {
				[wi_cal_img_cache removeAllObjects];
			}
			[wi_cal_img_cache setObject:hit forKey:imgKey];
			pthread_mutex_unlock(&wi_cal_lock);
			[oldDay release];
			[oldDict release];
		}
	}

	[imgKey release];
	[dayKey release];

	if (hit != nil) {
		id flatLayer = wi_cal_make_flat_layer(hit, info);
		[hit release];
		if (flatLayer != nil) {
			if (!__atomic_exchange_n(&said, 1, __ATOMIC_RELAXED)) {
				wi_say("waffle_island: Calendar flat CGImage layer cache active (%.1fx%.1f@%.1fx)\n",
				    info.size.width, info.size.height, info.scale);
			}
			return flatLayer;
		}
	}
	return orig ? orig(self, cmd, info, traitCollection, options) : nil;
}

static BOOL
wi_cal_supports_cache(id self, SEL cmd)
{
	if (wi_cal_cache_is_warm(self)) {
		return YES;
	}
	BOOL (*orig)(id, SEL) = __atomic_load_n(&wi_cal_supports_cache0, __ATOMIC_ACQUIRE);
	return orig ? orig(self, cmd) : NO;
}

static bool
wi_cal_img_is_cached(id iconSelf, wi_icon_image_info_t info, id traitCollection, unsigned long long options)
{
	if (!wi_cal_cache_is_warm(iconSelf)) {
		return false;
	}
	id provider = nil;
	if (iconSelf != nil) {
		SEL provSel = sel_registerName("imageProvider");
		if ([iconSelf respondsToSelector:provSel]) {
			provider = ((id (*)(id, SEL))objc_msgSend)(iconSelf, provSel);
		}
	}
	NSString *dayKey = wi_cal_copy_day_key(provider);
	if (dayKey == nil) {
		return false;
	}
	NSString *imgKey = wi_cal_copy_img_key(dayKey, info, traitCollection, options);
	bool hit = false;
	if (imgKey != nil) {
		pthread_mutex_lock(&wi_cal_lock);
		if (wi_cal_img_day_key != nil && [wi_cal_img_day_key isEqualToString:dayKey] &&
		    wi_cal_img_cache != nil && [wi_cal_img_cache objectForKey:imgKey] != nil) {
			hit = true;
		}
		pthread_mutex_unlock(&wi_cal_lock);
	}
	[imgKey release];
	[dayKey release];
	return hit;
}

static BOOL
wi_cal_is_cached(id self, SEL cmd, wi_icon_image_info_t info, id traitCollection, unsigned long long options)
{
	if (wi_cal_img_is_cached(self, info, traitCollection, options)) {
		return YES;
	}
	BOOL (*orig)(id, SEL, wi_icon_image_info_t, id, unsigned long long) =
	    __atomic_load_n(&wi_cal_is_cached0, __ATOMIC_ACQUIRE);
	return orig ? orig(self, cmd, info, traitCollection, options) : NO;
}

static void
wi_cal_hook(void)
{
	static const char *const k_layer_enc = "@64@0:8{SBIconImageInfo={CGSize=dd}dd}16@48Q56";
	static const char *const k_cached_enc = "B64@0:8{SBIconImageInfo={CGSize=dd}dd}16@48Q56";
	Class provCls, iconCls;
	int ok = 0;

	if (!wi_cal_enabled || __atomic_load_n(&wi_cal_hooked, __ATOMIC_ACQUIRE)) {
		return;
	}
	pthread_mutex_lock(&wi_lock);
	if (__atomic_load_n(&wi_cal_hooked, __ATOMIC_ACQUIRE)) {
		pthread_mutex_unlock(&wi_lock);
		return;
	}
	provCls = objc_getClass("SBCalendarIconImageProvider");
	iconCls = objc_getClass("SBHCalendarApplicationIcon");
	if (provCls == Nil || iconCls == Nil) {
		pthread_mutex_unlock(&wi_lock);
		return;
	}

	ok += wi_replace(provCls, "preparedISIcon", "@16@0:8",
	    (IMP)wi_cal_prepared_isicon, (IMP *)&wi_cal_prepared_isicon0);
	ok += wi_replace(provCls, "reloadIconImage", "v16@0:8",
	    (IMP)wi_cal_reload_icon, (IMP *)&wi_cal_reload_icon0);
	ok += wi_replace(provCls, "localeChanged", "v16@0:8",
	    (IMP)wi_cal_locale_changed, (IMP *)&wi_cal_locale_changed0);
	(void)wi_replace(provCls, "controller:didChangeOverrideDateFromDate:", "v32@0:8@16@24",
	    (IMP)wi_cal_override_date, (IMP *)&wi_cal_override_date0);
	ok += wi_replace(provCls, "iconLayerWithInfo:traitCollection:options:", k_layer_enc,
	    (IMP)wi_cal_icon_layer, (IMP *)&wi_cal_icon_layer0);
	ok += wi_replace(iconCls, "supportsCachedIconLookup", "B16@0:8",
	    (IMP)wi_cal_supports_cache, (IMP *)&wi_cal_supports_cache0);
	ok += wi_replace(iconCls, "isIconImageCachedWithInfo:traitCollection:options:", k_cached_enc,
	    (IMP)wi_cal_is_cached, (IMP *)&wi_cal_is_cached0);

	__atomic_store_n(&wi_cal_hooked, 1, __ATOMIC_RELEASE);
	pthread_mutex_unlock(&wi_lock);
	wi_say("waffle_island: Calendar icon flicker guard armed (%d/6 hooks)\n", ok);
}

static void
wi_image_added(const struct mach_header *mh, intptr_t slide)
{
	(void)mh;
	(void)slide;
	if (wi_island_enabled) {
		wi_hook();
	}
	if (wi_corner_enabled) {
		wi_corner_hook();
	}
	if (wi_cal_enabled) {
		wi_cal_hook();
	}
}

__attribute__((constructor)) static void
wi_install(void)
{
	char args[2048] = "";
	size_t size = sizeof(args) - 1;
	unsigned w = 0, h = 0, top = 0;
	double cr = 0.0;

	if (strcmp(getprogname(), "SpringBoard") != 0 || sysctlbyname("kern.bootargs", args, &size, NULL, 0) != 0) {
		return;
	}

	/* Part A: Full-screen corner radius (ColorOS 134 px = 37.2 pt default, overridable via fb_corner_radius) */
	wi_corner_target = WI_CORNER_RADIUS_DEFAULT;
	if (wi_arg_double(args, "fb_corner_radius", &cr) && cr > 0.0 && cr <= WI_CORNER_RADIUS_MAX) {
		wi_corner_target = cr;
	}
	wi_corner_enabled = 1;

	/* Part C: Calendar icon flicker fix (SpringBoardHome SBCalendarIconImageProvider / SBHCalendarApplicationIcon) */
	wi_cal_enabled = 1;

	/* Part B: Dynamic Island metrics (from island_w, island_h, island_top) */
	if (wi_arg(args, "island_w", &w) && wi_arg(args, "island_h", &h) && wi_arg(args, "island_top", &top)) {
		/* the kernel's own bounds (islandMask) */
		if (w < 600 || w > 1400 || h < 200 || h > 400 || top > 200) {
			wi_say("waffle_island: island_w=%u island_h=%u island_top=%u out of range: iOS's own island\n",
			    w, h, top);
		} else {
			wi_w = w / 10.0;
			wi_h = h / 10.0;
			wi_top = top / 10.0;
			wi_island_enabled = 1;
		}
	}

	if (wi_island_enabled) {
		wi_hook();
	}
	if (wi_corner_enabled) {
		wi_corner_hook();
	}
	if (wi_cal_enabled) {
		wi_cal_hook();
	}
	if ((wi_island_enabled && !__atomic_load_n(&wi_hooked, __ATOMIC_ACQUIRE)) ||
	    (wi_corner_enabled && !__atomic_load_n(&wi_corner_hooked, __ATOMIC_ACQUIRE)) ||
	    (wi_cal_enabled && !__atomic_load_n(&wi_cal_hooked, __ATOMIC_ACQUIRE))) {
		/* SpringBoard / SpringBoardHome / SpringBoardUIServices not yet known to the runtime: retry on image load */
		_dyld_register_func_for_add_image(wi_image_added);
	}
}
