/* Passive, generation-scoped WMS binding and readiness evidence.
 * Message IDs: public Qualcomm GobiAPI_2013-07-31-1347 enum; selected
 * fields corroborated by wwan-go v0.2.9 and quectel-qmi-go v0.6.0-vocat.1.
 * Internal transaction numbers correlate existing accepted frames only,
 * never emitted as diagnostics or retained with any subscriber/message data.
 * No messages sent, no control/payload changes, no inferred IMS delivery.
 */
#ifndef ANNIBALE_BB_WMS_BINDING_H
#define ANNIBALE_BB_WMS_BINDING_H
#include "annibale_bb_qmux.h"

#define BB_WMS_SUB_UNKNOWN 3u
#define BB_WMS_READY_UNKNOWN 9u
#define BB_WMS_LAYER_UNKNOWN 2u
#define BB_WMS_ASSOC_RAW_MAX 4u

enum bb_wms_assoc_kind { BB_WMS_BIND_SET, BB_WMS_BIND_GET, BB_WMS_READY, BB_WMS_LAYER, BB_WMS_ASSOC_KIND_COUNT };
enum bb_wms_assoc_parse { BB_WMS_ASSOC_IGNORED, BB_WMS_ASSOC_INVALID, BB_WMS_ASSOC_ERROR, BB_WMS_ASSOC_VALID };
struct bb_wms_assoc_event {
    enum bb_wms_assoc_kind kind;
    uint8_t type;
    uint16_t txn;
    int32_t value; /* known finite enum, else -1 */
};
static inline enum bb_wms_assoc_kind
bb_wms_assoc_kind_for(const uint8_t *sdu, uint32_t len)
{
    if (!sdu || len < BBQ_SDU_HDR) return BB_WMS_ASSOC_KIND_COUNT;
    const uint16_t msg = (uint16_t)bbq_rd16(sdu + 3);
    const bool call = sdu[0] == BBQ_REQUEST || sdu[0] == BBQ_RESPONSE;
    if (call && msg == 0x4cu) return BB_WMS_BIND_SET;
    if (call && msg == 0x58u) return BB_WMS_BIND_GET;
    if ((call && msg == 0x5cu) || (sdu[0] == BBQ_INDICATION && msg == 0x5du)) return BB_WMS_READY;
    if ((call && msg == 0x48u) || (sdu[0] == BBQ_INDICATION && msg == 0x49u)) return BB_WMS_LAYER;
    return BB_WMS_ASSOC_KIND_COUNT;
}
static inline enum bb_wms_assoc_parse
bb_wms_assoc_parse_event(const uint8_t *sdu, uint32_t len, struct bb_wms_assoc_event *out)
{
    const enum bb_wms_assoc_kind kind = bb_wms_assoc_kind_for(sdu, len);
    if (kind == BB_WMS_ASSOC_KIND_COUNT) return BB_WMS_ASSOC_IGNORED;
    if (!out) return BB_WMS_ASSOC_INVALID;
    struct bb_wms_assoc_event e = {kind, sdu[0], (uint16_t)bbq_rd16(sdu + 1), -1};
    *out = e; /* even malformed known frames can invalidate old observations */
    if (bbq_rd16(sdu + 5) != len - BBQ_SDU_HDR) return BB_WMS_ASSOC_INVALID;
    const bool req = e.type == BBQ_REQUEST, rsp = e.type == BBQ_RESPONSE;
    if (req && kind != BB_WMS_BIND_SET) return len == BBQ_SDU_HDR ? BB_WMS_ASSOC_VALID : BB_WMS_ASSOC_INVALID;
    const uint8_t target = kind == BB_WMS_BIND_SET ? 0x01u : kind == BB_WMS_BIND_GET ? 0x10u :
        kind == BB_WMS_READY ? (rsp ? 0x11u : 0x01u) : (rsp ? 0x10u : 0x01u);
    const uint32_t width = kind == BB_WMS_READY ? 4u : 1u;
    const bool inspect_value = !(rsp && kind == BB_WMS_BIND_SET);
    uint16_t result = 0, error = 0;
    bool seen_result = false, seen_value = false;
    for (uint32_t at = BBQ_SDU_HDR; at < len;) {
        if (len - at < 3u) return BB_WMS_ASSOC_INVALID;
        const uint8_t tag = sdu[at];
        const uint32_t n = bbq_rd16(sdu + at + 1u);
        at += 3u;
        if (n > len - at) return BB_WMS_ASSOC_INVALID;
        if (rsp && tag == 0x02u) {
            if (seen_result || n != 4u) return BB_WMS_ASSOC_INVALID;
            seen_result = true;
            result = (uint16_t)bbq_rd16(sdu + at);
            error = (uint16_t)bbq_rd16(sdu + at + 2u);
            if (result > 1u || ((result == 0u) != (error == 0u))) return BB_WMS_ASSOC_INVALID;
        } else if (inspect_value && tag == target) {
            if (seen_value || n != width) return BB_WMS_ASSOC_INVALID;
            seen_value = true;
            const uint32_t raw = width == 4u ? bbq_rd32(sdu + at) : sdu[at];
            const uint32_t max = kind == BB_WMS_READY ? 8u : kind == BB_WMS_LAYER ? 1u : 2u;
            if (raw <= max) e.value = (int32_t)raw;
        }
        at += n;
    }
    if (rsp && !seen_result) return BB_WMS_ASSOC_INVALID;
    if (rsp && result != 0u) return BB_WMS_ASSOC_ERROR;
    if (req && kind == BB_WMS_BIND_SET && !seen_value) return BB_WMS_ASSOC_INVALID;
    *out = e;
    return BB_WMS_ASSOC_VALID;
}

/* Stale/ambiguous requests are purposefully never promoted to a confirmed
 * subscription merely from a generically successful modem response. */
struct bb_wms_assoc_pending {
    bool pending, conflict, eligible;
    uint16_t txn;
    uint64_t epoch;
    int32_t requested;
};
struct bb_wms_assoc_raw_pending {
    bool used, conflict;
    uint16_t txn;
    uint8_t group;
};
struct bb_wms_assoc_state {
    uint64_t generation, epoch;
    int32_t sub, ready, layer; /* last observed only; -1 unknown */
    uint64_t bind_at, ready_at, layer_at;
    struct bb_wms_assoc_pending pending[BB_WMS_ASSOC_KIND_COUNT];
    bool raw_wire_uncertain;
    struct bb_wms_assoc_raw_pending raw[BB_WMS_ASSOC_RAW_MAX];
};
static inline void
bb_wms_assoc_generation(struct bb_wms_assoc_state *s, uint64_t generation)
{
    if (s->generation == generation && generation) return;
    __builtin_memset(s, 0, sizeof(*s));
    s->generation = generation;
    s->sub = s->ready = s->layer = -1;
}
static inline bool
bb_wms_assoc_stable(const struct bb_wms_assoc_state *s)
{
    return s->generation && !s->pending[BB_WMS_BIND_SET].pending && !s->pending[BB_WMS_BIND_SET].conflict;
}
static inline unsigned
bb_wms_assoc_group(const struct bb_wms_assoc_state *s)
{
    return bb_wms_assoc_stable(s) && s->sub >= 0 && s->sub <= 2 ? (unsigned)s->sub : BB_WMS_SUB_UNKNOWN;
}
static inline void
bb_wms_assoc_clear_ready(struct bb_wms_assoc_state *s)
{
    s->ready = s->layer = -1;
    s->ready_at = s->layer_at = 0;
}
static inline bool
bb_wms_assoc_begin(struct bb_wms_assoc_state *s, const struct bb_wms_assoc_event *e, enum bb_wms_assoc_parse parsed)
{
    if (e->type != BBQ_REQUEST || e->kind >= BB_WMS_ASSOC_KIND_COUNT) return false;
    struct bb_wms_assoc_pending *p = &s->pending[e->kind];
    if (e->kind == BB_WMS_BIND_SET) {
        ++s->epoch;
        s->sub = -1;
        s->bind_at = 0;
        bb_wms_assoc_clear_ready(s);
    } else if (e->kind == BB_WMS_BIND_GET) {
        /* A query is observational; preserve an independently confirmed
         * prior binding unless the returned enum actually changes. */
    } else if (e->kind == BB_WMS_READY) { s->ready = -1; s->ready_at = 0; }
    else { s->layer = -1; s->layer_at = 0; }
    if (p->pending) p->conflict = true; /* conservative for the client generation */
    p->pending = true;
    p->txn = e->txn;
    p->epoch = s->epoch;
    p->requested = e->value;
    p->eligible = parsed == BB_WMS_ASSOC_VALID && !p->conflict &&
        (e->kind == BB_WMS_BIND_SET ? e->value >= 0 : bb_wms_assoc_stable(s));
    return p->eligible;
}
static inline bool
bb_wms_assoc_finish(struct bb_wms_assoc_state *s, const struct bb_wms_assoc_event *e,
    enum bb_wms_assoc_parse parsed, uint64_t now, bool late)
{
    if (e->kind >= BB_WMS_ASSOC_KIND_COUNT) return false;
    int32_t value = parsed == BB_WMS_ASSOC_VALID && !late ? e->value : -1;
    if (e->type == BBQ_RESPONSE) {
        struct bb_wms_assoc_pending *p = &s->pending[e->kind];
        if (!p->pending || p->txn != e->txn) return false;
        const bool eligible = p->eligible && !p->conflict && p->epoch == s->epoch && !late;
        const int32_t requested = p->requested;
        p->pending = p->eligible = false;
        p->txn = 0;
        p->epoch = 0;
        p->requested = -1;
        if (!eligible) return false;
        if (e->kind == BB_WMS_BIND_SET) value = parsed == BB_WMS_ASSOC_VALID ? requested : -1;
        else if (!bb_wms_assoc_stable(s)) return false;
    } else if (e->type == BBQ_INDICATION) {
        if (late || !bb_wms_assoc_stable(s) || (e->kind != BB_WMS_READY && e->kind != BB_WMS_LAYER)) return false;
    } else return false;
    if (e->kind == BB_WMS_BIND_SET || e->kind == BB_WMS_BIND_GET) {
        if (value != s->sub) { ++s->epoch; bb_wms_assoc_clear_ready(s); }
        s->sub = value;
        s->bind_at = value >= 0 ? now : 0;
    } else if (e->kind == BB_WMS_READY) { s->ready = value; s->ready_at = value >= 0 ? now : 0; }
    else { s->layer = value; s->layer_at = value >= 0 ? now : 0; }
    return true;
}
/* With an untracked or abandoned operation, a later response bearing
 * a reused transaction could belong to either operation. Until the
 * client generation changes, count actual frames but do not attribute
 * RAW_SEND to a potentially unrelated subscription. Keep no tombstone IDs. */
static inline void
bb_wms_assoc_raw_uncertain(struct bb_wms_assoc_state *s)
{
    s->raw_wire_uncertain = true;
    __builtin_memset(s->raw, 0, sizeof(s->raw));
}
static inline unsigned
bb_wms_assoc_raw_begin(struct bb_wms_assoc_state *s, uint16_t txn, unsigned group, bool *tracked)
{
    *tracked = false;
    if (s->raw_wire_uncertain) return BB_WMS_SUB_UNKNOWN;
    if (group > BB_WMS_SUB_UNKNOWN) group = BB_WMS_SUB_UNKNOWN;
    struct bb_wms_assoc_raw_pending *empty = 0;
    for (unsigned i = 0; i < BB_WMS_ASSOC_RAW_MAX; i++) {
        struct bb_wms_assoc_raw_pending *p = &s->raw[i];
        if (p->used && p->txn == txn) { bb_wms_assoc_raw_uncertain(s); return BB_WMS_SUB_UNKNOWN; }
        if (!p->used && !empty) empty = p;
    }
    if (!empty) { bb_wms_assoc_raw_uncertain(s); return BB_WMS_SUB_UNKNOWN; }
    empty->used = true;
    empty->conflict = false;
    empty->txn = txn;
    empty->group = (uint8_t)group;
    *tracked = true;
    return group;
}
static inline unsigned
bb_wms_assoc_raw_finish(struct bb_wms_assoc_state *s, uint16_t txn, bool late, bool *matched)
{
    *matched = false;
    for (unsigned i = 0; i < BB_WMS_ASSOC_RAW_MAX; i++) {
        struct bb_wms_assoc_raw_pending *p = &s->raw[i];
        if (!p->used || p->txn != txn) continue;
        unsigned group = p->group;
        const bool reliable = !late && !p->conflict;
        __builtin_memset(p, 0, sizeof(*p));
        if (!reliable) return BB_WMS_SUB_UNKNOWN;
        *matched = true;
        return group;
    }
    return BB_WMS_SUB_UNKNOWN;
}
/* Retire ephemeral transaction numbers on known local transport failure,
 * observed expiry/eviction or undelivered response. The original route
 * machinery decides the outcome; this observer only drops stale evidence. */
static inline bool
bb_wms_assoc_retire_request(struct bb_wms_assoc_state *s, uint16_t msg, uint16_t txn, bool uncertain_wire)
{
    if (msg == 0x20u) {
        for (unsigned i = 0; i < BB_WMS_ASSOC_RAW_MAX; i++) {
            struct bb_wms_assoc_raw_pending *p = &s->raw[i];
            if (p->used && p->txn == txn) {
                if (uncertain_wire) bb_wms_assoc_raw_uncertain(s);
                else __builtin_memset(p, 0, sizeof(*p));
                return true;
            }
        }
        return false;
    }
    enum bb_wms_assoc_kind kind = msg == 0x4cu ? BB_WMS_BIND_SET : msg == 0x58u ? BB_WMS_BIND_GET :
        msg == 0x5cu ? BB_WMS_READY : msg == 0x48u ? BB_WMS_LAYER : BB_WMS_ASSOC_KIND_COUNT;
    if (kind >= BB_WMS_ASSOC_KIND_COUNT) return false;
    struct bb_wms_assoc_pending *p = &s->pending[kind];
    if (!p->pending || p->txn != txn) return false;
    p->conflict = p->conflict || uncertain_wire;
    p->pending = p->eligible = false;
    p->txn = 0;
    p->epoch = 0;
    p->requested = -1;
    if (kind == BB_WMS_BIND_SET) { s->sub = -1; s->bind_at = 0; bb_wms_assoc_clear_ready(s); }
    else if (kind == BB_WMS_READY) { s->ready = -1; s->ready_at = 0; }
    else if (kind == BB_WMS_LAYER) { s->layer = -1; s->layer_at = 0; }
    return true;
}
#endif
