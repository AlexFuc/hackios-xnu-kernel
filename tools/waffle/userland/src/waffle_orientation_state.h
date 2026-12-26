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
/* 37 monotonic ms bits (over four years per boot), 24 publication generation
 * bits and three direction bits. This v2 candidate was never deployed. */
#define WO_GENERATION_MASK UINT32_C(0xffffff)
#define WO_WIRE_SHIFT 27u
#define WO_DIRECTION_MASK 7u

struct waffle_orientation_sample {
    uint64_t ms;
    uint32_t orientation;
    uint32_t epoch;
};

static inline uint64_t
waffle_orientation_pack(uint32_t orientation, uint64_t ms, uint32_t epoch)
{
    uint64_t gen = (uint64_t)(epoch & WO_GENERATION_MASK) << 3;
    if (orientation < 1u || orientation > 6u || !ms || ms > (UINT64_MAX >> WO_WIRE_SHIFT)) return gen;
    return (ms << WO_WIRE_SHIFT) | gen | orientation;
}

static inline bool
waffle_orientation_unpack(uint64_t packed, uint64_t now_ms, struct waffle_orientation_sample *out)
{
    struct waffle_orientation_sample sample = {
        packed >> WO_WIRE_SHIFT, (uint32_t)(packed & WO_DIRECTION_MASK), (uint32_t)((packed >> 3) & WO_GENERATION_MASK)
    };
    if (sample.orientation < 1u || sample.orientation > 6u || !sample.ms ||
        sample.ms > now_ms || now_ms - sample.ms > WAFFLE_ORIENTATION_AGE_MS) return false;
    *out = sample;
    return true;
}

/* A successful publication generation denotes a direction/validity episode;
 * a heartbeat changes only the true sample timestamp. Retain the generation
 * in unknown state so a publisher restart cannot silently reuse it. */
static inline bool
waffle_orientation_next(uint64_t previous, uint32_t orientation, uint64_t ms,
                         bool initial, uint64_t *next, bool *event)
{
    uint32_t epoch = (uint32_t)((previous >> 3) & WO_GENERATION_MASK);
    uint64_t old_ms = previous >> WO_WIRE_SHIFT;
    uint64_t packed = waffle_orientation_pack(orientation, ms, epoch);
    uint32_t state = (uint32_t)(packed & WO_DIRECTION_MASK);
    uint32_t old_state = (uint32_t)(previous & WO_DIRECTION_MASK);

    if (!initial && state && old_state && ms < old_ms) {
        *event = false;
        return false;
    }
    *event = initial || state != old_state ||
             (state && ms - old_ms > WAFFLE_ORIENTATION_AGE_MS);
    if (*event) packed = waffle_orientation_pack(state, ms, epoch + 1u);
    *next = packed;
    return *event || (state && ms - old_ms >= WAFFLE_ORIENTATION_REFRESH_MS);
}

#endif
