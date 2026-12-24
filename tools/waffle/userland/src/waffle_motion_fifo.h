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
static inline int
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
static inline int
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

/* BEGIN WC_TIMED_DRAIN
 * S/14 preserves the S/12 payload while exposing the source clock separately.
 * Raw SSC ticks are only compared within one sensor and service generation.
 * AP arrival is diagnostic, not a replacement for a missing AP sample time.
 */
struct wc_timed_sample {
	struct waffle_motion_snapshot_v1 sample;
	uint64_t ssc_ticks, ap_received_at, generation, flags;
};
_Static_assert(sizeof(struct wc_timed_sample) == 64, "S/14 sample ABI");
struct wc_timed_drain {
	uint32_t sensor, since_sequence, count, dropped;
	struct wc_timed_sample samples[32];
};
_Static_assert(sizeof(struct wc_timed_drain) == 2064, "S/14 ioctl ABI");
#define ANNIBALE_SENSORS_DRAIN_MOTION_V2 _IOWR('S', 14, struct wc_timed_drain)
enum { WC_RAW_TIME = 1u, WC_AP_TIME = 2u, WC_GAP = 4u, WC_ANCHOR = 8u };
enum { WC_TRY_V2, WC_V2, WC_V1, WC_SNAPSHOT };
struct wc_timed_window {
	uint32_t count, dropped;
	struct wc_timed_sample samples[64];
};
struct wc_timed_reader {
	unsigned mode;
	uint32_t cursor[3];
	uint64_t ap_seen[3], raw_seen[3], generation;
	bool gap[3];
};
struct wc_timed_event {
	struct waffle_motion_snapshot_v1 sample;
	double dt; /* measured interval, seconds, zero when the interval is unknown */
	bool raw_valid, ap_valid, discontinuity, anchor_changed, v2;
};
static inline void
wc_timed_reset(struct wc_timed_reader *r, unsigned mask)
{
	for (unsigned k = 0; k < 3; ++k)
		if (mask & (1u << k)) {
			r->raw_seen[k] = 0;
			r->gap[k] = true;
			/* Keep the published AP watermark across epochs/reopens. */
		}
}
static inline bool
wc_seq_forward(uint32_t seq, uint32_t prev)
{
	return seq != 0 && (!prev || (seq != prev && (uint32_t)(seq - prev) < 0x80000000u));
}
static inline int
wc_read_timed_window(int fd, unsigned sensor, struct wc_timed_reader *r, struct wc_timed_window *out)
{
	memset(out, 0, sizeof(*out));
	uint32_t cursor = r->cursor[sensor];
	if (r->mode <= WC_V2) {
		for (unsigned i = 0; i < 2; ++i) {
			struct wc_timed_drain page;
			memset(&page, 0, sizeof(page));
			page.sensor = sensor;
			page.since_sequence = cursor;
			if (ioctl(fd, ANNIBALE_SENSORS_DRAIN_MOTION_V2, &page) != 0) {
				/* Only the actual ioctl absence allows downgrade, before any v2 records. */
				if (errno == ENOTTY && r->mode == WC_TRY_V2 && !out->count) {
					r->mode = WC_V1;
					break;
				}
				return -1;
			}
			r->mode = WC_V2;
			if (page.sensor != sensor || page.count > 32) {
				out->dropped = 1; errno = EPROTO; return -1;
			}
			if (page.dropped) out->dropped = 1;
			if (!page.count) return 0;
			for (unsigned j = 0; j < page.count; ++j) {
				uint32_t seq = page.samples[j].sample.sequence;
				if (!wc_seq_forward(seq, cursor)) {
					out->dropped = 1; errno = EPROTO; return -1;
				}
				out->samples[out->count++] = page.samples[j];
				cursor = seq;
			}
			if (page.count < 32) return 0;
		}
		if (r->mode == WC_V2) return 0;
	}
	struct wc_window old;
	bool snapshots = (r->mode == WC_SNAPSHOT);
	int ret = wc_read_window(fd, sensor, r->cursor[sensor], &snapshots, &old);
	r->mode = snapshots ? WC_SNAPSHOT : WC_V1;
	out->dropped = old.dropped;
	for (unsigned i = 0; i < old.count; ++i) {
		out->samples[out->count].sample = old.samples[i];
		out->samples[out->count].flags = old.samples[i].received_at ? WC_AP_TIME : 0;
		out->count++;
	}
	return ret;
}

/* Read at most 2 pages per stream. A restart between ioctls may leave old
 * records in some pages and new records in others; select only newest epoch.
 * Return a mask of actual discontinuities to clear the consumer's state.
 */
static inline unsigned
wc_timed_read(int fd, struct wc_timed_reader *r, struct wc_timed_window rows[3], bool *reopen)
{
	uint64_t generation = r->generation;
	unsigned reset = 0;
	*reopen = false;
	for (unsigned k = 0; k < 3; ++k) {
		if (wc_read_timed_window(fd, k, r, &rows[k]) < 0 &&
		    (errno == ENXIO || errno == EBADF || (errno == ENOTTY && r->mode == WC_V2))) *reopen = true;
		if (rows[k].dropped) reset |= 1u << k;
		for (unsigned i = 0; i < rows[k].count; ++i)
			if (rows[k].samples[i].generation > generation)
				generation = rows[k].samples[i].generation;
	}
	if (*reopen) {
		r->mode = WC_TRY_V2;
		for (unsigned k = 0; k < 3; ++k) rows[k].count = 0;
		reset = 7;
	} else if (generation != r->generation) {
		r->generation = generation;
		reset = 7;
	}
	wc_timed_reset(r, reset);
	return reset;
}

static inline bool
wc_timed_ap_candidate(const struct wc_timed_reader *r, unsigned k, const struct wc_timed_sample *s)
{
	return (s->flags & WC_AP_TIME) && s->sample.received_at > r->ap_seen[k] &&
	    (r->mode != WC_V2 || ((s->flags & WC_RAW_TIME) && s->generation == r->generation && s->ssc_ticks &&
	    s->ap_received_at && s->sample.received_at <= s->ap_received_at));
}

/* No raw-clock cross-sensor sorting. Unmapped records have no cross-stream
 * placement; consume the stream head in order, but never emit/correct using
 * arbitrary AP arrival time. Mapped heads use the common AP estimate.
 */
static inline int
wc_timed_next(struct wc_timed_reader *r, const struct wc_timed_window rows[3], unsigned idx[3],
    uint32_t numer, uint32_t denom, struct wc_timed_event *out)
{
	for (;;) {
		int best = -1;
		for (unsigned k = 0; k < 3; ++k) {
			if (idx[k] >= rows[k].count) continue;
			if (best < 0) { best = (int)k; continue; }
			const struct wc_timed_sample *a = &rows[k].samples[idx[k]], *b = &rows[best].samples[idx[best]];
			bool am = wc_timed_ap_candidate(r, k, a), bm = wc_timed_ap_candidate(r, (unsigned)best, b);
			if ((!am && bm) || (am && bm && a->sample.received_at < b->sample.received_at))
				best = (int)k;
		}
		if (best < 0) return -1;
		unsigned k = (unsigned)best;
		const struct wc_timed_sample *s = &rows[k].samples[idx[k]++];
		uint32_t previous = r->cursor[k];
		if (!wc_seq_forward(s->sample.sequence, previous)) continue;
		uint32_t expected = previous == UINT32_MAX ? 1u : previous + 1u;
		bool skipped = previous && s->sample.sequence != expected;
		r->cursor[k] = s->sample.sequence;
		memset(out, 0, sizeof(*out));
		out->v2 = r->mode == WC_V2;
		/* Epoch changed during the read: consume old cursors, not old values. */
		if (out->v2 && s->generation != r->generation) continue;
		out->sample = s->sample;
		out->discontinuity = r->gap[k] || skipped || ((s->flags & WC_GAP) != 0);
		out->anchor_changed = (s->flags & WC_ANCHOR) != 0;
		if (out->v2) {
			out->raw_valid = (s->flags & WC_RAW_TIME) && s->ssc_ticks && s->generation;
			if (out->raw_valid && r->raw_seen[k] && s->ssc_ticks <= r->raw_seen[k] && !out->discontinuity) {
				out->raw_valid = false;
			}
			if (!out->raw_valid) {
				r->raw_seen[k] = 0;
				r->gap[k] = true;
				out->sample.received_at = 0;
				out->discontinuity = true;
				/* Propagate invalidation to the actual consumer, but no sample publication. */
				return best;
			}
			if (!out->discontinuity && r->raw_seen[k])
				out->dt = (double)(s->ssc_ticks - r->raw_seen[k]) / 19200000.0;
			r->raw_seen[k] = s->ssc_ticks;
		} else if (!out->discontinuity && denom && numer && r->ap_seen[k] &&
		    s->sample.received_at > r->ap_seen[k]) {
			out->dt = (double)(s->sample.received_at - r->ap_seen[k]) * numer / denom * 1e-9;
		}
		out->ap_valid = wc_timed_ap_candidate(r, k, s);
		if (out->ap_valid) r->ap_seen[k] = s->sample.received_at;
		else out->sample.received_at = 0;
		r->gap[k] = false;
		if (out->ap_valid || out->raw_valid) return best;
		/* Legacy duplicate/invalid sample: keep the cursor, invalidate any prior interval. */
		r->gap[k] = true;
	}
}
/* END WC_TIMED_DRAIN */

#endif
