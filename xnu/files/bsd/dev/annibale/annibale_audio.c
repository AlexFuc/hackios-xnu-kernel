/*
 * /dev/annibale-audio: the sound that iOS plays (see sys/annibale_audio.h).
 *
 * What is written goes two ways:
 *
 *   to a sink   a driver that plays it: the virtio sound device under QEMU
 *               (annibale_virtio_sound.c). On the phone there is none yet (annibale_speaker.c
 *               is where it begins).
 *
 *   into a recording, with boot-arg rec_sound=N: the first N seconds of sound are also kept
 *               in one piece of memory that is left in place when the kernel returns to the
 *               loader, which hands it to the host ("xl sound"; under QEMU, the monitor's
 *               pmemsave), where tools/sound.py makes a WAV file of it. Only what is played
 *               takes room, the silence in between does not: every write is stored with the
 *               time it was made.
 *
 *                 struct rec_header, then per write: struct rec_block, frames * 4 bytes
 *
 *               With rec_sound_fed=1 as well, the recording has instead what the speakers' guard
 *               let through (annibale_guard.c, on the phone): what reaches the amplifiers. With
 *               rec_sound_mic=1, what the main microphone hears (mic=3), in both
 *               channels.
 *
 * When the writer has stopped, a line in the log says how long it wrote, at what rate, how much
 * of it was not silence and how loud: the only way to "hear" a machine one cannot listen to.
 * (The audio server writes for as long as its device runs, a second or two beyond the sound.)
 */
#include <kern/clock.h>
#include <kern/locks.h>
#include <kern/thread_call.h>
#include <libkern/libkern.h>
#include <mach/mach_types.h>
#include <mach/vm_param.h>
#include <miscfs/devfs/devfs.h>
#include <pexpert/pexpert.h>
#include <sys/conf.h>
#include <sys/errno.h>
#include <sys/proc.h>
#include <sys/annibale_audio.h>
#include <sys/annibale_input.h>
#include <sys/systm.h>
#include <sys/sysctl.h>
#include <sys/uio.h>
#include <vm/vm_kern.h>

extern uint64_t kvtophys(vm_offset_t va);       /* pmap_paddr_t */

#define CHUNK_FRAMES    1024            /* what one pass of write() moves */
#define QUIET_MS        500             /* no write for this long: the writer has stopped */
#define SILENCE         8               /* samples no larger than this are silence */
#define REC_MAX_SECONDS 1200            /* 220 MB */

struct rec_header {
	char     magic[8];              /* "RWSND001" */
	uint32_t rate, channels;        /* ANNIBALE_AUDIO_RATE, ANNIBALE_AUDIO_CHANNELS; the samples are 16-bit */
	uint32_t blocks;
	uint32_t reserved;
};
struct rec_block {
	uint64_t nanoseconds;           /* when it was written, since the kernel started */
	uint32_t frames;
	uint32_t reserved;
};

/* { physical address, bytes, kernel address } of the recording, for the loader: osfmk/arm64/loader_return.c */
extern uint64_t loader_sound[3];

static LCK_GRP_DECLARE(audio_lck_grp, "annibale-audio");
static LCK_MTX_DECLARE(audio_lock, &audio_lck_grp);

static annibale_audio_sink_t audio_sink;
static uint64_t audio_write_sequence;

static uint8_t *rec_base;
static bool rec_fed;                    /* boot-arg rec_sound_fed=1: what the guard let through is recorded, not what was written */
static bool rec_mic;                    /* boot-arg rec_sound_mic=1: what the microphone hears */
static uint64_t rec_size, rec_used;
static uint64_t rec_frames, rec_frames_max;

SYSCTL_DECL(_kern_annibale);

static int
annibale_sound_snapshot(__unused struct sysctl_oid *oidp, __unused void *arg1,
    __unused int arg2, struct sysctl_req *req)
{
	struct rec_header header;
	const uint8_t *data;
	size_t capacity, used;

	lck_mtx_lock(&audio_lock);
	data = rec_base;
	capacity = (size_t)rec_size;
	used = (size_t)rec_used;
	if (data != NULL) {
		memcpy(&header, data, sizeof(header));
	}
	lck_mtx_unlock(&audio_lock);

	/* Size queries report the fixed allocation size; appends only change used. */
	if (req->oldptr == USER_ADDR_NULL) {
		return SYSCTL_OUT(req, NULL, capacity);
	}
	if (data == NULL) {
		return 0;
	}
	/* Blocks below used are immutable; only the header's block count needs a private copy. */
	int error = SYSCTL_OUT(req, &header, sizeof(header));
	return error != 0 ? error : SYSCTL_OUT(req, data + sizeof(header), used - sizeof(header));
}

SYSCTL_PROC(_kern_annibale, OID_AUTO, sound_snapshot, CTLTYPE_OPAQUE | CTLFLAG_RD | CTLFLAG_LOCKED,
    NULL, 0, annibale_sound_snapshot, "S", "Completed RWSND001 blocks; size queries return recording capacity");

/* the stretch of writing in progress */
static uint64_t stretch_first, stretch_last;    /* mach_absolute_time() of its first and its latest write */
static uint64_t stretch_frames, stretch_latest; /* frames written, and how many of them by the latest write */
static uint64_t stretch_sound, stretch_lost;    /* frames in writes that were not silence; frames the sink did not take */
static uint32_t stretch_peak;                   /* the largest sample, as an absolute value */
static thread_call_t report_call;
static bool report_armed;

static void
audio_report(__unused thread_call_param_t p0, __unused thread_call_param_t p1)
{
	uint64_t frames, latest, sound, lost, deadline, since = 0, lasted = 0;
	uint32_t loudest;

	lck_mtx_lock(&audio_lock);
	absolutetime_to_nanoseconds(mach_absolute_time() - stretch_last, &since);
	if (since < QUIET_MS * NSEC_PER_MSEC) {
		/* still writing: look again later */
		clock_interval_to_deadline(2 * QUIET_MS, NSEC_PER_MSEC, &deadline);
		thread_call_enter_delayed(report_call, deadline);
		lck_mtx_unlock(&audio_lock);
		return;
	}
	absolutetime_to_nanoseconds(stretch_last - stretch_first, &lasted);
	frames = stretch_frames;
	latest = stretch_latest;
	sound = stretch_sound;
	lost = stretch_lost;
	loudest = stretch_peak;
	stretch_frames = stretch_sound = stretch_lost = 0;
	stretch_peak = 0;
	report_armed = false;
	lck_mtx_unlock(&audio_lock);

	printf("annibale-audio: %llu.%02llu s written", frames / ANNIBALE_AUDIO_RATE,
	    frames % ANNIBALE_AUDIO_RATE * 100 / ANNIBALE_AUDIO_RATE);
	if (lasted >= NSEC_PER_SEC) {
		/* what was written before the latest write took the time between the first and the latest */
		printf(" at %llu frames a second", (frames - latest) * NSEC_PER_SEC / lasted);
	}
	printf(", %llu.%02llu s of it sound, peak %u%% of full scale", sound / ANNIBALE_AUDIO_RATE,
	    sound % ANNIBALE_AUDIO_RATE * 100 / ANNIBALE_AUDIO_RATE, loudest * 100 / 32768);
	if (lost) {
		printf(", %llu ms lost (the sink was full)", lost * 1000 / ANNIBALE_AUDIO_RATE);
	}
	printf("\n");
}

/* With audio_lock held. */
static void
audio_record(const int16_t *frames, uint32_t count)
{
	struct rec_header *header = (struct rec_header *)(void *)rec_base;
	struct rec_block *block;
	uint64_t bytes = (uint64_t)count * ANNIBALE_AUDIO_FRAME;

	if (rec_base == NULL || rec_frames >= rec_frames_max || rec_used + sizeof(*block) + bytes > rec_size) {
		return;
	}
	block = (struct rec_block *)(void *)(rec_base + rec_used);
	absolutetime_to_nanoseconds(mach_absolute_time(), &block->nanoseconds);
	block->frames = count;
	block->reserved = 0;
	memcpy(block + 1, frames, bytes);
	rec_used += sizeof(*block) + bytes;
	rec_frames += count;
	header->blocks++;
	loader_sound[1] = rec_used;
	if (rec_frames >= rec_frames_max) {
		printf("annibale-audio: recording finished: %llu s in %u writes\n", rec_frames / ANNIBALE_AUDIO_RATE, header->blocks);
	}
}

bool
annibale_audio_recording_fed(void)
{
	return rec_fed && rec_base != NULL && rec_frames < rec_frames_max;
}

bool
annibale_audio_recording_mic(void)
{
	return rec_mic && rec_base != NULL && rec_frames < rec_frames_max;
}

/* From the speakers' feeder: what the guard let through, into the recording (rec_sound_fed=1). */
void
annibale_audio_record_fed(const int16_t *frames, uint32_t count)
{
	lck_mtx_lock(&audio_lock);
	audio_record(frames, count);
	lck_mtx_unlock(&audio_lock);
}

static void
audio_play(const int16_t *frames, uint32_t count, uint64_t submission)
{
	uint32_t loudest = 0, taken = 0;
	uint64_t deadline;

	for (uint32_t i = 0; i < count * ANNIBALE_AUDIO_CHANNELS; i++) {
		uint32_t level = frames[i] < 0 ? -(int32_t)frames[i] : frames[i];

		if (level > loudest) {
			loudest = level;
		}
	}
	lck_mtx_lock(&audio_lock);
	if (!rec_fed && !rec_mic) {
		audio_record(frames, count);
	}
	if (audio_sink != NULL) {
		taken = audio_sink(frames, count, submission);
		stretch_lost += count - taken;
	}
	stretch_last = mach_absolute_time();
	if (stretch_frames == 0) {
		stretch_first = stretch_last;
	}
	stretch_frames += count;
	stretch_latest = count;
	if (loudest > SILENCE) {
		stretch_sound += count;
	}
	if (loudest > stretch_peak) {
		stretch_peak = loudest;
	}
	if (!report_armed && report_call != NULL) {
		report_armed = true;
		clock_interval_to_deadline(2 * QUIET_MS, NSEC_PER_MSEC, &deadline);
		thread_call_enter_delayed(report_call, deadline);
	}
	lck_mtx_unlock(&audio_lock);
}

void
annibale_audio_set_sink(const char *name, annibale_audio_sink_t sink)
{
	lck_mtx_lock(&audio_lock);
	audio_sink = sink;
	lck_mtx_unlock(&audio_lock);
	printf("annibale-audio: sound goes to %s\n", name);
}

static int
audio_open(__unused dev_t dev, __unused int flags, __unused int devtype, __unused struct proc *p)
{
	return 0;
}

static int
audio_close(__unused dev_t dev, __unused int flags, __unused int devtype, __unused struct proc *p)
{
	return 0;
}

static int
audio_write(__unused dev_t dev, struct uio *uio, __unused int ioflag)
{
	int16_t frames[CHUNK_FRAMES * ANNIBALE_AUDIO_CHANNELS];
	uint64_t submission = __atomic_add_fetch(&audio_write_sequence, 1, __ATOMIC_RELAXED);
	int error = 0;

	while (uio_resid(uio) >= ANNIBALE_AUDIO_FRAME) {
		user_ssize_t bytes = uio_resid(uio);

		if (bytes > (user_ssize_t)sizeof(frames)) {
			bytes = sizeof(frames);
		}
		bytes -= bytes % ANNIBALE_AUDIO_FRAME;
		error = uiomove((caddr_t)frames, (int)bytes, uio);
		if (error) {
			break;
		}
		audio_play(frames, (uint32_t)(bytes / ANNIBALE_AUDIO_FRAME), submission);
	}
	return error;
}

/* the speakers' volume, as iOS sets it (sys/annibale_audio.h): kept for the sink's driver to look at */
static uint32_t volume_below, volume_generation;
static bool volume_muted;

extern void annibale_audio_reach_wake(void);

static int
audio_ioctl(__unused dev_t dev, u_long command, caddr_t data, __unused int flags, __unused struct proc *p)
{
	const struct annibale_audio_volume *volume = (const struct annibale_audio_volume *)(const void *)data;

	if (command == ANNIBALE_AUDIO_SET_ROUTE) {
		const struct annibale_audio_route *route = (const struct annibale_audio_route *)(const void *)data;

		if (route->route != ANNIBALE_AUDIO_ROUTE_SPEAKER && route->route != ANNIBALE_AUDIO_ROUTE_RECEIVER) {
			return EINVAL;
		}
		if (!annibale_audio_amp_set_route(route->route)) {
			printf("annibale-audio: the route %u could not be set\n", route->route);
			return EIO;
		}
		printf("annibale-audio: the route: %s\n", route->route == ANNIBALE_AUDIO_ROUTE_RECEIVER ? "receiver" : "speaker");
		return 0;
	}
	if (command != ANNIBALE_AUDIO_SET_VOLUME) {
		return ENOTTY;
	}
	lck_mtx_lock(&audio_lock);
	volume_below = volume->below;
	volume_muted = volume->muted != 0;
	volume_generation++;
	lck_mtx_unlock(&audio_lock);
	annibale_audio_reach_wake();
	printf("annibale-audio: the volume: %s%u.%03u dB under the loudest\n", volume->muted ? "muted; " : "", volume->below / 8,
	    volume->below % 8 * 125);
	return 0;
}

bool
annibale_audio_volume(uint32_t *below, bool *muted, uint32_t *generation)
{
	lck_mtx_lock(&audio_lock);
	*below = volume_below;
	*muted = volume_muted;
	*generation = volume_generation;
	lck_mtx_unlock(&audio_lock);
	return *generation != 0;
}

extern int annibale_mic_read(struct uio *uio, int ioflag);

static int
audio_read(__unused dev_t dev, struct uio *uio, int ioflag)
{
	return annibale_mic_read(uio, ioflag);
}

static const struct cdevsw audio_cdevsw = {
	.d_open = audio_open, .d_close = audio_close, .d_read = audio_read, .d_write = audio_write,
	.d_ioctl = audio_ioctl, .d_stop = eno_stop, .d_reset = eno_reset, .d_select = eno_select,
	.d_mmap = eno_mmap, .d_strategy = eno_strat, .d_type = 0
};

static void
audio_recording_init(void)
{
	struct rec_header *header;
	uint32_t seconds = 0, fed = 0;
	vm_offset_t memory = 0;
	uint64_t size;

	if (!PE_parse_boot_argn("rec_sound", &seconds, sizeof(seconds)) || seconds == 0) {
		if ((PE_parse_boot_argn("rec_sound_fed", &fed, sizeof(fed)) && fed != 0) ||
		    (PE_parse_boot_argn("rec_sound_mic", &fed, sizeof(fed)) && fed != 0)) {
			printf("annibale-audio: rec_sound_fed/rec_sound_mic ignored without rec_sound=<sec>\n");
		}
		return;
	}
	if (seconds > REC_MAX_SECONDS) {
		seconds = REC_MAX_SECONDS;
	}
	/* the samples, and a block header for every write of ten milliseconds or more */
	size = sizeof(*header) + (uint64_t)seconds * (ANNIBALE_AUDIO_RATE * ANNIBALE_AUDIO_FRAME + 100 * sizeof(struct rec_block));
	size = round_page(size);
	/* one piece of physical memory: the loader will send it over USB as it lies */
	if (kmem_alloc_contig(kernel_map, &memory, size, PAGE_MASK, 0, 0, KMA_KOBJECT | KMA_ZERO | KMA_DATA,
	    VM_KERN_MEMORY_IOKIT) != KERN_SUCCESS) {
		printf("annibale-audio: no memory for a recording of %u s (%llu MB)\n", seconds, size >> 20);
		return;
	}
	header = (struct rec_header *)memory;
	memcpy(header->magic, "RWSND001", 8);
	header->rate = ANNIBALE_AUDIO_RATE;
	header->channels = ANNIBALE_AUDIO_CHANNELS;
	rec_size = size;
	rec_used = sizeof(*header);
	rec_frames_max = (uint64_t)seconds * ANNIBALE_AUDIO_RATE;
	rec_base = (uint8_t *)memory;
	loader_sound[0] = kvtophys(memory);
	loader_sound[1] = rec_used;
	loader_sound[2] = (uint64_t)memory;
	PE_parse_boot_argn("rec_sound_fed", &fed, sizeof(fed));
	rec_fed = fed != 0;
	fed = 0;
	PE_parse_boot_argn("rec_sound_mic", &fed, sizeof(fed));
	rec_mic = fed != 0;
	printf("annibale-audio: recording the first %u s of sound%s, into %llu MB at %#llx\n", seconds,
	    rec_fed ? " as the speakers' guard lets it through" : rec_mic ? " the microphone hears (in both channels)" : "", size >> 20,
	    loader_sound[0]);
}

void
annibale_audio_init(void)
{
	annibale_reboot_probe();
	annibale_pon_log();
	int major = cdevsw_add(-1, &audio_cdevsw);

	if (major < 0 || devfs_make_node(makedev(major, 0), DEVFS_CHAR, UID_ROOT, GID_WHEEL, 0666, "annibale-audio") == NULL) {
		printf("annibale-audio: cannot create the device\n");
		return;
	}
	report_call = thread_call_allocate(audio_report, NULL);
	audio_recording_init();
	if (annibale_platform_is_waffle()) {
		/*
		 * waffle (OnePlus 12): /dev/annibale-audio stays, with nothing behind it. None of the K90
		 * drivers below starts: the ADSP's would write its SMP2P entry into SMEM and ring LPASS
		 * at once, before any boot-arg is read; the others drive SM8750 blocks and PMIC registers.
		 */
		printf("annibale-audio: waffle (OnePlus 12): the K90's audio, power and camera drivers not started\n");
		annibale_battery_loader_init();         /* battery=1: the loader's readings of UEFI's charger drivers */
		/*
		 * buttons=1: the same keys as the K90's -- power and volume down on the PMK8550's power-on
		 * block (slave 0, 0x1300, ppid 0x013), volume up on GPIO6 of the PM8550 (slave 1, 0x8d00,
		 * ppid 0x18d), as this phone's device tree has them -- read, never written, through the
		 * same v7 arbiter; the driver checks each ppid against the arbiter's own table first.
		 */
		annibale_buttons_init();
		{
			/*
			 * waffle_adsp=1: the ADSP, from this phone's modem volume (adsp_dtb.mdt, adsp.mdt), into its own
			 * regions (annibale_adsp.c), and GLINK; off by default until a run shows what it does
			 */
			uint32_t adsp = 0;

			/*
			 * waffle_audio=1 instead: the K90's whole speaker path (annibale_audio_reach.c), which starts the
			 * ADSP itself, then the LPASS SMMU streams (0x1001/0x1061, as this phone's msm-audio-ion), the
			 * shared buffer in lowdma, secondary MI2S on GPIO121-124 (this phone's sec_i2s1_pinctrl, the
			 * same pins and function) and the amplifiers (annibale_waffle_amp.inc)
			 */
			uint32_t audio = 0;

			if (PE_parse_boot_argn("waffle_audio", &audio, sizeof(audio)) && audio == 1) {
				extern void annibale_audio_reach_init(void);
				annibale_audio_reach_init();
				extern void annibale_mic_init(void);
				annibale_mic_init();
			} else if (PE_parse_boot_argn("waffle_adsp", &adsp, sizeof(adsp)) && adsp == 1) {
				extern void annibale_adsp_init(void);
				annibale_adsp_init();
			}
		}
		/*
		 * hv_haptic=N (4 by default): the motor, on the PM8550B's hv-haptics block -- slave 7, 0xf000, the K90's
		 * own block and base -- with this phone's motor numbers (annibale_haptic_data.h)
		 */
		annibale_haptic_init();
		/*
		 * waffle_sensors=1 (off by default): light, proximity, accelerometer and gyroscope from the ADSP's
		 * sensor island over SNS_CLIENT (annibale_sensors.c), with the ADSP of waffle_adsp=1 or waffle_audio=1
		 */
		extern void annibale_sensors_init(void);
		annibale_sensors_init();
		/* torch=3 / torch_secs=N (off by default on waffle): PM8550 flash_led@ee00 (PPID 0x1ee) */
		annibale_torch_init();
		/* the DDR details in SMEM (item 603), read only: the highest bank bit for gpu_hbb= */
		extern void annibale_waffle_ddr_report(void);
		annibale_waffle_ddr_report();
		/* adreno7=N: the Adreno 750's own stepper (bsd/dev/adreno8/adreno7_waffle.c); reads only so far */
		extern void adreno7_init(void);
		adreno7_init();
		/* adreno8=N: the K90's Adreno 830 ladder, ported to this phone's Adreno 750 (adreno8_gen7), steps 1..14 */
		adreno8_init();
		/* waffle_display=1: what the boot firmware left the display doing, read only */
		extern void annibale_waffle_display_probe(void);
		annibale_waffle_display_probe();
		/* trikey=N: the alert slider's two hall sensors (annibale_waffle_trikey.c) */
		extern void annibale_waffle_trikey_init(void);
		annibale_waffle_trikey_init();
		/* waffle_cam=N: the front camera's first steps (annibale_waffle_camera.c) */
		extern void annibale_waffle_camera_init(void);
		annibale_waffle_camera_init();
		/* waffle_iris=N: SM8650 Iris VPU v3.3 (annibale_iris.c + annibale_waffle_iris.inc) */
		extern void annibale_iris_init(void);
		annibale_iris_init();
		{
			/* waffle_amp=1/2: the two TFA9874 speaker amplifiers, probed / configured, left powered down.
			 * Skip the second probe when waffle_audio=1 already ran annibale_audio_reach_init() (which
			 * probed the amplifiers itself), so we do not hard-reset them after AudioReach is up. */
			extern bool annibale_audio_amp_probe(void);
			extern void annibale_audio_amp_status(const char *when);
			uint32_t amp = 0, audio_on = 0;

			(void)PE_parse_boot_argn("waffle_audio", &audio_on, sizeof(audio_on));
			if (PE_parse_boot_argn("waffle_amp", &amp, sizeof(amp)) && amp != 0) {
				if (audio_on != 1) {
					(void)annibale_audio_amp_probe();
				}
				annibale_audio_amp_status("waffle_amp");
			}
		}
		/*
		 * pcie=N: the WCN7850 on root complex 0 and, with bt=N, its Bluetooth half, through the board
		 * table of mhi_pcie_power.c (mhi_pcie_board(): this phone's windows, pins, supplies, PDC, PHY
		 * sequence). Nothing happens without pcie= (R5 had pcie=10 and this call missing).
		 */
		mhi_pcie_init();
		/* waffle_ipa=1/2 (default 0): SM8650 IPA v5.5 probe / bring-up */
		extern void annibale_ipa_init(void);
		annibale_ipa_init();
		/* waffle_modem=1/2 (default 0): SM8650 MPSS + read-only RAM-shadow RMTFS (UFS writes forbidden) */
		extern void annibale_modem_init(void);
		annibale_modem_init();
		/* waffle_bb=1 (default 0): AnnibaleBaseband + /baseband IODT before launchd */
		extern void annibale_bb_start(void);
		annibale_bb_start();
		return;
	}
	annibale_virtio_sound_init();
	annibale_haptic_init();
	annibale_buttons_init();
	annibale_battery_init();
	annibale_torch_init();
	extern void annibale_adsp_init(void);
	extern void annibale_audio_reach_init(void);
	extern void annibale_mic_init(void);
	extern void annibale_camera_init(void);
	extern void annibale_iris_init(void);
	annibale_adsp_init();
	annibale_audio_reach_init();
	annibale_mic_init();
	annibale_camera_init();
	annibale_iris_init();
	mhi_pcie_init();
	adreno8_init();                   /* boot-arg adreno8=N: the Adreno 830's stepper, on this phone (bsd/dev/adreno8.c) */
	annibale_outbox_init();            /* boot-arg outbox_mb=N: memory in one piece for kern.annibale.outbox (annibale_threads.c) */
}
