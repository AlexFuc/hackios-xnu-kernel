/* Project-private ordinary orientation state. The v2 notification carries a
 * categorical direction and the actual monotonic accelerometer sample time.
 * The original numeric notification is retained for older clients. */
#ifndef WAFFLE_ORIENTATION_STATE_H
#define WAFFLE_ORIENTATION_STATE_H
#include <stdint.h>
#include <stdbool.h>
#define WAFFLE_ORIENTATION_NAME "com.annibale.waffle.orientation"
#define WAFFLE_ORIENTATION_SAMPLE_NAME "com.annibale.waffle.orientation.sample.v2"
#define WAFFLE_ORIENTATION_AGE_MS 250u
#define WAFFLE_ORIENTATION_REFRESH_MS 100u

struct waffle_orientation_sample {
    uint64_t ms;
    uint32_t orientation;
    uint32_t epoch;
};

static inline uint64_t
waffle_orientation_pack(uint32_t orientation, uint64_t ms, uint32_t epoch)
{
    if (orientation < 1u || orientation > 6u || !ms || ms >= (UINT64_MAX >> 11)) return 0;
    return (ms << 11) | ((uint64_t)(epoch & 255u) << 3) | orientation;
}

static inline bool
waffle_orientation_unpack(uint64_t packed, uint64_t now_ms, struct waffle_orientation_sample *out)
{
    struct waffle_orientation_sample sample = {
        packed >> 11, (uint32_t)(packed & 7u), (uint32_t)((packed >> 3) & 255u)
    };
    if (sample.orientation < 1u || sample.orientation > 6u || !sample.ms ||
        sample.ms > now_ms || now_ms - sample.ms > WAFFLE_ORIENTATION_AGE_MS) return false;
    *out = sample;
    return true;
}

/* Do not flood the notification service with unchanged orientation samples.
 * Update the actual sample stamp periodically; notify only on direction or
 * validity changes and when a fresh stream returns after an expired interval. */
static inline bool
waffle_orientation_refresh_due(uint64_t previous, uint64_t next, bool *event)
{
    if (previous == UINT64_MAX) { *event = true; return true; }
    if (previous == next) { *event = false; return false; }
    if (next == 0 || previous == 0) { *event = true; return true; }
    uint64_t old_ms = previous >> 11, new_ms = next >> 11;
    if (new_ms < old_ms) { *event = false; return false; }
    *event = (previous & 2047u) != (next & 2047u) || new_ms - old_ms > WAFFLE_ORIENTATION_AGE_MS;
    return *event || new_ms - old_ms >= WAFFLE_ORIENTATION_REFRESH_MS;
}
#endif
