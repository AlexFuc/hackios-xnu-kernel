/*
 * /dev/annibale-touch: a queue of touch samples (see sys/annibale_input.h).
 */
#include <kern/clock.h>
#include <kern/locks.h>
#include <kern/thread_call.h>
#include <libkern/libkern.h>
#include <mach/mach_types.h>
#include <miscfs/devfs/devfs.h>
#include <sys/conf.h>
#include <sys/errno.h>
#include <sys/proc.h>
#include <sys/annibale_fp.h>
#include <sys/annibale_input.h>
#include <sys/systm.h>
#include <sys/sysctl.h>
#include <sys/uio.h>
#include <pexpert/pexpert.h>
#include <pexpert/device_tree.h>

#define TOUCH_QUEUE     512             /* records; a power of two */

/*
 * Boot-arg touch_lat=1: for measuring how long a touch takes to reach the panel, a line for every
 * sample posted ("tl: p TYPE FINGER X Y at US", the time in microseconds of mach_absolute_time),
 * to be matched with the window server's lines about reading it (userland/src/inject.c), drawing
 * (eagl.c) and the display driver's about the frame (MiniIOMobileFramebuffer.cpp): see
 * tools/latency.py.
 */
static uint32_t touch_lat = 2;          /* 2: not yet looked up */

uint32_t annibale_frames_shown;          /* (bsd/sys/annibale_input.h: the framebuffer's count) */

SYSCTL_DECL(_kern_annibale);
SYSCTL_INT(_kern_annibale, OID_AUTO, frames, CTLFLAG_RD, &annibale_frames_shown, 0,
    "frames put on the panel since boot");

extern int annibale_fb_rec_arm(int value, int *current_out);
extern int annibale_fb_rec_stream(int value, int *current_out);
extern void annibale_fb_rec_info(char *buf, size_t size);

static int
annibale_sysctl_rec_arm SYSCTL_HANDLER_ARGS
{
	int val = 0, error;

	(void)oidp;
	(void)arg1;
	(void)arg2;
	if (req->newptr == USER_ADDR_NULL) {
		(void)annibale_fb_rec_arm(0, &val);
		return SYSCTL_OUT(req, &val, sizeof(val));
	}
	error = SYSCTL_IN(req, &val, sizeof(val));
	if (error != 0) {
		return error;
	}
	return annibale_fb_rec_arm(val, NULL);
}

static int
annibale_sysctl_rec_stream SYSCTL_HANDLER_ARGS
{
	int val = 0, error;

	(void)oidp;
	(void)arg1;
	(void)arg2;
	if (req->newptr == USER_ADDR_NULL) {
		(void)annibale_fb_rec_stream(0, &val);
		return SYSCTL_OUT(req, &val, sizeof(val));
	}
	error = SYSCTL_IN(req, &val, sizeof(val));
	if (error != 0) {
		return error;
	}
	return annibale_fb_rec_stream(val, NULL);
}

static int
annibale_sysctl_rec_info SYSCTL_HANDLER_ARGS
{
	char line[128];

	(void)oidp;
	(void)arg1;
	(void)arg2;
	annibale_fb_rec_info(line, sizeof(line));
	return SYSCTL_OUT(req, line, strlen(line) + 1);
}

SYSCTL_PROC(_kern_annibale, OID_AUTO, rec_arm, CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_LOCKED,
    NULL, 0, annibale_sysctl_rec_arm, "I",
    "arm screen recording for N seconds (0 disarms, <0 samples panel scanout)");
SYSCTL_PROC(_kern_annibale, OID_AUTO, rec_stream, CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_LOCKED,
    NULL, 0, annibale_sysctl_rec_stream, "I",
    "stream the screen at up to N frames a second for the host to read while running (0 stops)");
SYSCTL_PROC(_kern_annibale, OID_AUTO, rec_info, CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_LOCKED,
    NULL, 0, annibale_sysctl_rec_info, "A",
    "screen recording physical address, bytes, frames, width, height, active, buffer size");

extern void loader_log_line(const char *line);

/*
 * A "tl:" line, for the kernel's drivers: into the loader's log as it is written -- the kernel's own
 * log keeps only the last of a run, and a live look at the loader's (XL_FOLLOW) then misses nothing.
 * The buffer holds a kern.annibale.say line whole (255 bytes of text after "say PID NAME: "); a longer
 * line is cut and still ends with its newline, so it does not run into the next one.
 */
void annibale_tl(const char *format, ...) __printflike(1, 2);

void
annibale_tl(const char *format, ...)
{
	char line[320];
	va_list list;
	int length;

	va_start(list, format);
	length = vsnprintf(line, sizeof(line), format, list);
	va_end(list);
	if (length >= (int)sizeof(line)) {
		line[sizeof(line) - 2] = '\n';
	}
	loader_log_line(line);
}

static bool
latency_lines(void)
{
	if (touch_lat == 2) {
		uint32_t on = 0;

		touch_lat = PE_parse_boot_argn("touch_lat", &on, sizeof(on)) && on != 0;
	}
	return touch_lat != 0;
}

/*
 * The answer below is worked out once and kept, the first time by annibale_input_init(),
 * before the GPU paths that ask on every frame and every submission are up: pe_arm_get_soc_base_phys()
 * looks through the device tree with SecureDTFindEntry(), whose walk keeps its place in one static
 * variable, and two threads asking at the same time move each other's walk out of the tree (the
 * panic "Device tree pointer outside of device tree region").
 */
static int8_t is_annibale = -1;
static int8_t is_waffle = -1;

static bool platform_is_annibale(void);
static bool platform_is_waffle(void);

bool
annibale_platform_is_annibale(void)
{
	if (is_annibale < 0) {
		is_annibale = platform_is_annibale();
	}
	return is_annibale;
}

/*
 * waffle: the OnePlus 12 (SM8650). Its GIC distributor is at 0x17100000 and its redistributors at
 * 0x17180000 (span 0x200000), so the loader's reg entry reads {0x16D00000, 0x10000, 0x16D80000,
 * 0x200000}. None of the annibale (SM8750, Redmi K90) drivers has been checked against this SoC:
 * on waffle they are not started at all, whatever the command line or the boot defaults ask for.
 * Worked out once, first by annibale_input_init(), for the reason given above.
 */
bool
annibale_platform_is_waffle(void)
{
	if (is_waffle < 0) {
		is_waffle = platform_is_waffle();
	}
	return is_waffle;
}

/* annibale's GIC distributor is at 0x16000000 and its redistributors at 0x16080000
 * (span 0x200000) inside a block that starts at 0x00400000, so its reg entry reads
 * {0x15C00000, 0x10000, 0x15C80000, 0x200000}. Taken from the loader's device tree,
 * so nothing is read from hardware to answer this. */
static bool
platform_is_annibale(void)
{
	DTEntry entry;
	const void *property;
	unsigned int size;

	if (SecureDTLookupEntry(NULL, "/arm-io/gic", &entry) != kSuccess ||
	    SecureDTGetProperty(entry, "reg", &property, &size) != kSuccess || size != 4 * sizeof(uint64_t)) {
		return false;
	}
	const uint64_t *reg = property;

	return pe_arm_get_soc_base_phys() == 0x00400000 && reg[1] == 0x10000 && reg[3] == 0x200000 &&
	    reg[0] == 0x15C00000 && reg[2] == 0x15C80000;
}

static bool
platform_is_waffle(void)
{
	DTEntry entry;
	const void *property;
	unsigned int size;

	if (SecureDTLookupEntry(NULL, "/arm-io/gic", &entry) != kSuccess ||
	    SecureDTGetProperty(entry, "reg", &property, &size) != kSuccess || size != 4 * sizeof(uint64_t)) {
		return false;
	}
	const uint64_t *reg = property;

	return pe_arm_get_soc_base_phys() == 0x00400000 && reg[1] == 0x10000 && reg[3] == 0x200000 &&
	    reg[0] == 0x16D00000 && reg[2] == 0x16D80000;
}

static LCK_GRP_DECLARE(touch_lck_grp, "annibale-touch");
static LCK_MTX_DECLARE(touch_lock, &touch_lck_grp);
static struct annibale_touch touch_queue[TOUCH_QUEUE];
static uint32_t touch_head, touch_tail;        /* read from head, add at tail */
static uint64_t screen_touched;                 /* mach_absolute_time() of the last finger sample, buttons not counted */

/*
 * The way back to the loader for a person at a computer: five fingers held on the screen for a
 * second and a half end the run, and the loader then waits in Fastboot until the person or the
 * computer restarts the phone. Without a computer on USB the gesture does nothing: the loader
 * would have nobody to serve, and a game held with five fingers must not end the run. Only a
 * driver's fingers count, not samples a program writes to the device.
 */
#define EXIT_FINGERS    5
#define EXIT_HOLD_MS    1500

extern void loader_return_by_gesture(void);
extern void loader_prepare_orderly_return(void);
extern bool annibale_usb_host_attached(uint32_t *link);

static thread_call_t exit_call;
static uint32_t fingers_down;           /* one bit for each finger a driver says is down */

static void
exit_hold_elapsed(__unused thread_call_param_t p0, __unused thread_call_param_t p1)
{
	uint32_t link;

	if (!annibale_usb_host_attached(&link)) {
		printf("\n--- %d fingers held on the screen for %d ms: no computer on USB (link state %u), the run goes on ---\n",
		    EXIT_FINGERS, EXIT_HOLD_MS, link);
		return;
	}
	printf("\n--- %d fingers held on the screen for %d ms: back to the loader ---\n", EXIT_FINGERS, EXIT_HOLD_MS);
	loader_prepare_orderly_return();
	loader_return_by_gesture();
}

/* With touch_lock held. */
static void
count_fingers(uint32_t type, uint32_t finger)
{
	int before = __builtin_popcount(fingers_down), now;
	uint64_t deadline;

	if (finger >= 32 || exit_call == NULL || (type != ANNIBALE_TOUCH_DOWN && type != ANNIBALE_TOUCH_UP)) {
		return;
	}
	if (type == ANNIBALE_TOUCH_DOWN) {
		fingers_down |= 1u << finger;
	} else {
		fingers_down &= ~(1u << finger);
	}
	now = __builtin_popcount(fingers_down);
	if (now >= EXIT_FINGERS && before < EXIT_FINGERS) {
		clock_interval_to_deadline(EXIT_HOLD_MS, NSEC_PER_MSEC, &deadline);
		thread_call_enter_delayed(exit_call, deadline);
	} else if (now < EXIT_FINGERS && before >= EXIT_FINGERS) {
		thread_call_cancel(exit_call);
	}
}

/*
 * What the fingers' samples were like, said every 8 strokes: the lines of touch_lat=1 are many, and a long run's log keeps only its
 * beginning and its end. From the first move after a finger came down, between moves, and from the last move to its lift.
 */
static struct {
	uint64_t last;
	uint32_t strokes, moves, firsts, slow_moves, longest_move, first_sum, first_longest, lift_sum, lift_longest;
	uint32_t finger;
	bool down, moved;
	uint64_t began;                 /* the finger's down, for the long-hold line */
	uint32_t x0, y0, x1, y1;        /* where it came down and where it is (0..65535) */
} touch_feel;

#define TOUCH_HELD_MS           2000u   /* a finger down longer: its place is said when it lifts (a grip on the edge?) */

static void
touch_feel_add(uint32_t type, uint32_t finger, uint64_t now, uint32_t x, uint32_t y)
{
	uint64_t nanos;
	uint32_t ms;

	if (type == ANNIBALE_TOUCH_DOWN && !touch_feel.down) {
		touch_feel.down = true;
		touch_feel.moved = false;
		touch_feel.finger = finger;
		touch_feel.last = now;
		touch_feel.began = now;
		touch_feel.x0 = touch_feel.x1 = x;
		touch_feel.y0 = touch_feel.y1 = y;
		return;
	}
	if (!touch_feel.down || finger != touch_feel.finger) {
		return;
	}
	if (type != ANNIBALE_TOUCH_UP) {
		touch_feel.x1 = x;
		touch_feel.y1 = y;
	}
	absolutetime_to_nanoseconds(now - touch_feel.last, &nanos);
	ms = (uint32_t)(nanos / 1000000);
	touch_feel.last = now;
	if (type == ANNIBALE_TOUCH_UP) {
		touch_feel.down = false;
		touch_feel.strokes++;
		absolutetime_to_nanoseconds(now - touch_feel.began, &nanos);
		if (nanos / 1000000 >= TOUCH_HELD_MS) {
			printf("touch: finger %u held %llu ms, down at %u,%u and up from %u,%u (of 65535 x 65535)\n", finger,
			    nanos / 1000000, touch_feel.x0, touch_feel.y0, touch_feel.x1, touch_feel.y1);
		}
		touch_feel.lift_sum += ms;
		touch_feel.lift_longest = ms > touch_feel.lift_longest ? ms : touch_feel.lift_longest;
		if (touch_feel.strokes % 8 == 0) {
			printf("touch: %u strokes: first move after %u ms on average, %u at most; %u moves, %u of them over 13 ms apart, %u at most; "
			    "the lift %u ms after the last move on average, %u at most\n", touch_feel.strokes,
			    touch_feel.firsts != 0 ? touch_feel.first_sum / touch_feel.firsts : 0, touch_feel.first_longest, touch_feel.moves,
			    touch_feel.slow_moves, touch_feel.longest_move, touch_feel.lift_sum / touch_feel.strokes, touch_feel.lift_longest);
		}
	} else if (!touch_feel.moved) {
		touch_feel.moved = true;
		touch_feel.firsts++;
		touch_feel.first_sum += ms;
		touch_feel.first_longest = ms > touch_feel.first_longest ? ms : touch_feel.first_longest;
	} else {
		touch_feel.moves++;
		touch_feel.slow_moves += ms > 13;
		touch_feel.longest_move = ms > touch_feel.longest_move ? ms : touch_feel.longest_move;
	}
}

static void
touch_post(uint32_t type, uint32_t finger, uint32_t x, uint32_t y, bool from_driver)
{
	struct annibale_touch *t;

	lck_mtx_lock(&touch_lock);
	if (touch_tail - touch_head == TOUCH_QUEUE) {
		touch_head++;                   /* nobody reads: drop the oldest */
	}
	t = &touch_queue[touch_tail++ % TOUCH_QUEUE];
	t->time = mach_absolute_time();
	if (from_driver) {
		touch_feel_add(type, finger, t->time, x, y);
	}
	if (type <= ANNIBALE_TOUCH_UP) {
		__atomic_store_n(&screen_touched, t->time, __ATOMIC_RELAXED);
	}
	if (latency_lines()) {
		uint64_t ns;

		absolutetime_to_nanoseconds(t->time, &ns);
		annibale_tl("tl: p %u %u %u %u at %llu\n", type, finger, x, y, ns / 1000);
	}
	t->type = type;
	t->finger = finger;
	t->x = x > 65535 ? 65535 : x;
	t->y = y > 65535 ? 65535 : y;
	if (from_driver) {
		count_fingers(type, finger);
	}
	lck_mtx_unlock(&touch_lock);
	if (from_driver) {
		annibale_fp_notify_touch(type, finger, x, y);
	}
	wakeup(&touch_queue);
	annibale_cpufreq_touch();
}

/*
 * waffle, boot-arg grip=1: the OnePlus 12's grip rejection for its curved long edges, from the values
 * OnePlus tuned for this panel (device tree synaptics_tcm@0, in panel units of 23040 x 50688, a
 * sixteenth of a pixel): prevention,long_eliminate_point_type 2 23040 16896 445 50688 300 1 -- a finger
 * that lands within 445 of a long edge (28 px, 1.9 % of the width) below the top third, and stays, is
 * eliminated after 300 ms; prevention,edge_swipe_config 340 1130 -- one that goes 1130 (70 px) inward
 * is a swipe; prevention,normal_tap_condition 10 350 -- a quick tap there still counts. ColorOS does
 * this in its closed touch daemon (the panel streams raw frames over HBP there); the chip's own
 * positions are what this kernel has, so this is done on them. Run B5 (2026-12-17) showed the band must
 * run the edge's whole length here: a left-hand grip landed at x 0, y 13-14 % and held 7 s past it (the
 * device tree's top third is for ColorOS's other corner rules, not written here); in that top third a
 * finger that moves GRIP_EXIT_Y down (1130 of 50688: a pull from the top) is let through too.
 * Such a finger is held back: delivered
 * (down where it landed, then where it is) when it moves inward far enough or lifts within 300 ms,
 * dropped otherwise. Fingers landing anywhere else go through untouched.
 */
#define GRIP_FINGERS            10u
#define GRIP_BAND               1266u           /* 445 / 23040 of 65535 */
#define GRIP_EXIT               3214u           /* 1130 / 23040 of 65535 */
#define GRIP_TOP                21845u          /* 16896 / 50688 of 65535: above it a vertical move also frees */
#define GRIP_EXIT_Y             1461u           /* 1130 / 50688 of 65535 */
#define GRIP_HOLD_MS            300u

static struct {
	uint64_t landed;
	uint32_t x, y;
	uint8_t state;                  /* GRIP_* */
} grip_finger[GRIP_FINGERS];
enum { GRIP_PASS, GRIP_HELD, GRIP_DROPPED };
static int grip_on = -1;
static uint32_t grip_dropped, grip_released;

static bool
grip_in_band(uint32_t x, uint32_t y)
{
	(void)y;
	return x < GRIP_BAND || x > 65535u - GRIP_BAND;
}

void
annibale_touch_post(uint32_t type, uint32_t finger, uint32_t x, uint32_t y)
{
	uint64_t now = mach_absolute_time(), nanos;

	if (grip_on < 0) {
		uint32_t on = 0;
		grip_on = annibale_platform_is_waffle() && PE_parse_boot_argn("grip", &on, sizeof(on)) && on != 0;
		if (grip_on) {
			printf("touch: grip rejection on the long edges (%u of 65535 wide, %u ms)\n", GRIP_BAND, GRIP_HOLD_MS);
		}
	}
	if (!grip_on || finger >= GRIP_FINGERS || type > ANNIBALE_TOUCH_UP) {
		touch_post(type, finger, x, y, true);
		return;
	}
	if (type == ANNIBALE_TOUCH_DOWN) {
		grip_finger[finger].state = grip_in_band(x, y) ? GRIP_HELD : GRIP_PASS;
		grip_finger[finger].landed = now;
		grip_finger[finger].x = x;
		grip_finger[finger].y = y;
		if (grip_finger[finger].state == GRIP_PASS) {
			touch_post(type, finger, x, y, true);
		}
		return;
	}
	absolutetime_to_nanoseconds(now - grip_finger[finger].landed, &nanos);
	switch (grip_finger[finger].state) {
	case GRIP_PASS:
		touch_post(type, finger, x, y, true);
		break;
	case GRIP_HELD: {
		uint32_t x0 = grip_finger[finger].x;
		uint32_t y0 = grip_finger[finger].y;
		uint32_t inward = x0 < 32768u ? (x > x0 ? x - x0 : 0) : (x < x0 ? x0 - x : 0);
		uint32_t down = y > y0 ? y - y0 : 0;     /* only down: B5's held grip ended reported at 0,0 */

		if (y0 < GRIP_TOP && down >= GRIP_EXIT_Y) {
			inward = GRIP_EXIT;     /* a pull from the top: a swipe, not a grip */
		}

		if (nanos / 1000000 > GRIP_HOLD_MS && inward < GRIP_EXIT) {
			grip_finger[finger].state = GRIP_DROPPED;
			if (grip_dropped++ < 20) {
				printf("touch: grip: finger %u at %u,%u held on the edge: dropped\n", finger, x0, grip_finger[finger].y);
			}
		} else if (type == ANNIBALE_TOUCH_UP || inward >= GRIP_EXIT) {
			grip_finger[finger].state = GRIP_PASS;
			grip_released++;
			touch_post(ANNIBALE_TOUCH_DOWN, finger, x0, grip_finger[finger].y, true);
			touch_post(type, finger, x, y, true);
		}
		break;
	}
	default:
		break;
	}
	if (type == ANNIBALE_TOUCH_UP) {
		grip_finger[finger].state = GRIP_PASS;
	}
}

/* Samples posted that the input service has not read yet (for the freeze watchdog's line; unlocked). */
uint32_t
annibale_touch_unread(void)
{
	return __atomic_load_n(&touch_tail, __ATOMIC_RELAXED) - __atomic_load_n(&touch_head, __ATOMIC_RELAXED);
}

uint64_t
annibale_touch_last(void)
{
	return __atomic_load_n(&screen_touched, __ATOMIC_RELAXED);
}

static int
touch_open(__unused dev_t dev, __unused int flags, __unused int devtype, __unused struct proc *p)
{
	return 0;
}

static int
touch_close(__unused dev_t dev, __unused int flags, __unused int devtype, __unused struct proc *p)
{
	return 0;
}

static int
touch_read(__unused dev_t dev, struct uio *uio, __unused int ioflag)
{
	struct annibale_touch t;
	int error = 0, moved = 0;

	lck_mtx_lock(&touch_lock);
	while (touch_head == touch_tail) {
		error = msleep(&touch_queue, &touch_lock, PZERO | PCATCH, "annibale-touch", NULL);
		if (error) {
			lck_mtx_unlock(&touch_lock);
			return error;
		}
	}
	while (touch_head != touch_tail && uio_resid(uio) >= (user_ssize_t)sizeof(t)) {
		t = touch_queue[touch_head++ % TOUCH_QUEUE];
		lck_mtx_unlock(&touch_lock);
		error = uiomove((caddr_t)&t, sizeof(t), uio);
		lck_mtx_lock(&touch_lock);
		if (error) {
			break;
		}
		moved++;
	}
	lck_mtx_unlock(&touch_lock);
	return moved ? 0 : error;
}

static int
touch_write(__unused dev_t dev, struct uio *uio, __unused int ioflag)
{
	struct annibale_touch t;
	int error = 0;

	while (uio_resid(uio) >= (user_ssize_t)sizeof(t)) {
		error = uiomove((caddr_t)&t, sizeof(t), uio);
		if (error) {
			break;
		}
		if (t.type < ANNIBALE_TOUCH_DOWN || t.type > ANNIBALE_BUTTON_UP) {
			return EINVAL;
		}
		touch_post(t.type, t.finger, t.x, t.y, false);
	}
	return error;
}

static const struct cdevsw touch_cdevsw = {
	.d_open = touch_open, .d_close = touch_close, .d_read = touch_read, .d_write = touch_write,
	.d_ioctl = eno_ioctl, .d_stop = eno_stop, .d_reset = eno_reset, .d_select = eno_select,
	.d_mmap = eno_mmap, .d_strategy = eno_strat, .d_type = 0
};

void
annibale_input_init(void)
{
	int major = cdevsw_add(-1, &touch_cdevsw);

	(void)annibale_platform_is_annibale();
	if (major < 0 || devfs_make_node(makedev(major, 0), DEVFS_CHAR, UID_ROOT, GID_WHEEL, 0666, "annibale-touch") == NULL) {
		printf("annibale-touch: cannot create the device\n");
	}
	exit_call = thread_call_allocate(exit_hold_elapsed, NULL);
	if (annibale_platform_is_waffle()) {
		/*
		 * No K90 hardware driver touches this phone. Its own touch driver feeds /dev/annibale-touch;
		 * the storage is read through the loader's UEFI block service (ufs=2), which on this phone
		 * refuses every write itself; this kernel's own UFS controller path stays behind ufs_native=1.
		 */
		printf("annibale-touch: waffle (OnePlus 12): K90 touch, network and Bluetooth drivers not started\n");
		annibale_syna_tcm_init();
		annibale_ufs_init();
		annibale_epss_init();
		return;
	}
	if (annibale_platform_is_annibale()) {
		annibale_cpufreq_init();
	}
	annibale_virtio_input_init();
	annibale_goodix_init();
	annibale_ufs_init();
	annibale_net_init();
	annibale_bt_probe_init();
}
