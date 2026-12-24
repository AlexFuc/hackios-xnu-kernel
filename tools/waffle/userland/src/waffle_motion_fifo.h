/* Shared by the system HID service and app CoreMotion bridge. */
#ifndef WAFFLE_MOTION_FIFO_H
#define WAFFLE_MOTION_FIFO_H
#include <stdint.h>
#include <stdbool.h>
#include <errno.h>
#include <string.h>
#include <sys/ioctl.h>
struct waffle_motion_snapshot_v1 {
	uint64_t received_at;
	uint64_t ssc_status;
	uint32_t sequence;
	int32_t  sensor_xyz_milli[3];
};
_Static_assert(sizeof(struct waffle_motion_snapshot_v1) == 32u, "motion snapshot v1 ABI");
#define ANNIBALE_SENSORS_GET_ACCEL_V1  _IOR('S', 4, struct waffle_motion_snapshot_v1)
#define ANNIBALE_SENSORS_GET_GYRO_V1   _IOR('S', 5, struct waffle_motion_snapshot_v1)
#define ANNIBALE_SENSORS_GET_MAG_V1    _IOR('S', 7, struct waffle_motion_snapshot_v1)

/* BEGIN WC_DRAIN: S/12 layout shared with the waffle sensor driver. */
struct wc_drain {
	uint32_t sensor, since_sequence, count, dropped;
	struct waffle_motion_snapshot_v1 samples[32];
};
_Static_assert(sizeof(struct wc_drain) == 1040, "S/12 ioctl ABI");
#define ANNIBALE_SENSORS_DRAIN_MOTION_V1 _IOWR('S', 12, struct wc_drain)

static int
wc_read_drain(int fd, unsigned sensor, uint32_t cursor, bool *legacy, struct wc_drain *out)
{
	memset(out, 0, sizeof(*out));
	out->sensor = sensor;
	out->since_sequence = cursor;
	if (!*legacy) {
		if (ioctl(fd, ANNIBALE_SENSORS_DRAIN_MOTION_V1, out) == 0) {
			if (out->count > 32) out->count = 0;
			return 0;
		}
		out->count = 0;
		if (errno != ENOTTY) return -1; /* EAGAIN does not mean legacy. */
		*legacy = true;
	}
	static const unsigned long cmd[] = {ANNIBALE_SENSORS_GET_ACCEL_V1,
	    ANNIBALE_SENSORS_GET_GYRO_V1, ANNIBALE_SENSORS_GET_MAG_V1};
	if (ioctl(fd, cmd[sensor], &out->samples[0]) != 0) return -1;
	if (out->samples[0].received_at && out->samples[0].sequence != cursor) out->count = 1;
	return 0;
}

/* Kernel retains 64 entries per source but a single ioctl returns at most 32.
 * Gathering a bounded second page before merging prevents slow magnetic events
 * from overtaking the second half of a queued 200 Hz gyro burst. */
struct wc_window {
	uint32_t count, dropped;
	struct waffle_motion_snapshot_v1 samples[64];
};
static int
wc_read_window(int fd, unsigned sensor, uint32_t cursor, bool *legacy, struct wc_window *out)
{
	struct wc_drain page;
	out->count = out->dropped = 0;
	for (unsigned i = 0; i < 2; ++i) {
		if (wc_read_drain(fd, sensor, cursor, legacy, &page) < 0) return -1;
		if (page.dropped) out->dropped = 1;
		if (!page.count) break;
		uint32_t tail = page.samples[page.count-1].sequence;
		if (tail == cursor) break; /* don't retry a non-progressing page */
		memcpy(out->samples + out->count, page.samples, page.count * sizeof(page.samples[0]));
		out->count += page.count;
		cursor = tail;
		if (page.count < 32) break;
	}
	return 0;
}

/* Merge independently ordered per-sensor streams without sorting or allocating. */
static int
wc_oldest(const struct wc_window rows[3], const unsigned idx[3])
{
	int best = -1;
	for (int k = 0; k < 3; ++k) {
		if (idx[k] >= rows[k].count) continue;
		if (best < 0 || rows[k].samples[idx[k]].received_at <
		    rows[best].samples[idx[best]].received_at) best = k;
	}
	return best;
}
/* Return only real, forward-moving samples; cursor tracks consumed wire
 * records even if a restart/driver repeats a previous timestamp. */
static int
wc_next_sample(const struct wc_window rows[3], unsigned idx[3], uint32_t cursor[3],
    uint64_t seen[3], const struct waffle_motion_snapshot_v1 **sample)
{
	int k;
	while ((k = wc_oldest(rows, idx)) >= 0) {
		const struct waffle_motion_snapshot_v1 *s = &rows[k].samples[idx[k]++];
		cursor[k] = s->sequence;
		if (!s->received_at || s->received_at <= seen[k]) continue;
		seen[k] = s->received_at;
		*sample = s;
		return k;
	}
	return -1;
}
/* END WC_DRAIN */
#endif
