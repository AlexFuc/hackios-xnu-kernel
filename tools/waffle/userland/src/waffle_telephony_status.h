/* Privacy-minimal, observation-only CoreTelephony status summary.
 * No service keys, provider names, identifiers, call/message data or private
 * registration controls leave the adapter. Not an IMS readiness claim. */
#ifndef WAFFLE_TELEPHONY_STATUS_H
#define WAFFLE_TELEPHONY_STATUS_H

#include <stdbool.h>
#include <stddef.h>
#include <stdio.h>

#define WAFFLE_TELEPHONY_MAX_SERVICES 16u

enum waffle_ct_state {
    WAFFLE_CT_UNSUPPORTED,
    WAFFLE_CT_NOT_REPORTED,
    WAFFLE_CT_MALFORMED,
    WAFFLE_CT_REPORTED,
    WAFFLE_CT_CHANGED
};

enum waffle_ct_rat {
    WAFFLE_RAT_UNAVAILABLE,
    WAFFLE_RAT_NOT_REPORTED,
    WAFFLE_RAT_INVALID,
    WAFFLE_RAT_OTHER,
    WAFFLE_RAT_2G,
    WAFFLE_RAT_3G,
    WAFFLE_RAT_LTE,
    WAFFLE_RAT_NRNSA,
    WAFFLE_RAT_NR,
    WAFFLE_RAT_COUNT
};

/* Documented public CoreTelephony constant symbols; the ObjC adapter resolves
 * their actual NSString values from the framework, rather than guessing
 * their string representation, and never prints unknown raw values. */
static const struct waffle_rat_symbol {
    const char *symbol;
    enum waffle_ct_rat rat;
} waffle_ct_symbols[] = {
    {"CTRadioAccessTechnologyGPRS", WAFFLE_RAT_2G},
    {"CTRadioAccessTechnologyEdge", WAFFLE_RAT_2G},
    {"CTRadioAccessTechnologyCDMA1x", WAFFLE_RAT_2G},
    {"CTRadioAccessTechnologyWCDMA", WAFFLE_RAT_3G},
    {"CTRadioAccessTechnologyHSDPA", WAFFLE_RAT_3G},
    {"CTRadioAccessTechnologyHSUPA", WAFFLE_RAT_3G},
    {"CTRadioAccessTechnologyCDMAEVDORev0", WAFFLE_RAT_3G},
    {"CTRadioAccessTechnologyCDMAEVDORevA", WAFFLE_RAT_3G},
    {"CTRadioAccessTechnologyCDMAEVDORevB", WAFFLE_RAT_3G},
    {"CTRadioAccessTechnologyeHRPD", WAFFLE_RAT_3G},
    {"CTRadioAccessTechnologyLTE", WAFFLE_RAT_LTE},
    {"CTRadioAccessTechnologyNRNSA", WAFFLE_RAT_NRNSA},
    {"CTRadioAccessTechnologyNR", WAFFLE_RAT_NR},
};

struct waffle_telephony_observation {
    bool coretelephony;
    enum waffle_ct_state radio_map, data_service;
    enum waffle_ct_rat data_rat;
    unsigned entries, rat[WAFFLE_RAT_COUNT];
};

static inline enum waffle_ct_state
waffle_data_sample_state(enum waffle_ct_state first, enum waffle_ct_state second, bool same)
{
    if (first == WAFFLE_CT_UNSUPPORTED || second == WAFFLE_CT_UNSUPPORTED)
        return WAFFLE_CT_UNSUPPORTED;
    if (first == WAFFLE_CT_MALFORMED || second == WAFFLE_CT_MALFORMED)
        return WAFFLE_CT_MALFORMED;
    if (first == WAFFLE_CT_NOT_REPORTED && second == WAFFLE_CT_NOT_REPORTED)
        return WAFFLE_CT_NOT_REPORTED;
    if (first == WAFFLE_CT_REPORTED && second == WAFFLE_CT_REPORTED && same)
        return WAFFLE_CT_REPORTED;
    return WAFFLE_CT_CHANGED;
}

static inline bool
waffle_radio_observe(struct waffle_telephony_observation *o, enum waffle_ct_rat rat)
{
    if (!o || o->radio_map != WAFFLE_CT_REPORTED ||
        o->entries >= WAFFLE_TELEPHONY_MAX_SERVICES)
        return false;
    if (rat <= WAFFLE_RAT_UNAVAILABLE || rat >= WAFFLE_RAT_COUNT)
        rat = WAFFLE_RAT_INVALID;
    ++o->entries;
    ++o->rat[rat];
    return true;
}

static inline const char *
waffle_ct_state_name(enum waffle_ct_state s)
{
    switch (s) {
    case WAFFLE_CT_UNSUPPORTED: return "unsupported";
    case WAFFLE_CT_NOT_REPORTED: return "not_reported";
    case WAFFLE_CT_REPORTED: return "reported";
    case WAFFLE_CT_CHANGED: return "changed_during_sample";
    default: return "malformed";
    }
}

static inline const char *
waffle_ct_rat_name(enum waffle_ct_rat r)
{
    switch (r) {
    case WAFFLE_RAT_UNAVAILABLE: return "unavailable";
    case WAFFLE_RAT_NOT_REPORTED: return "not_reported";
    case WAFFLE_RAT_OTHER: return "other";
    case WAFFLE_RAT_2G: return "2g";
    case WAFFLE_RAT_3G: return "3g";
    case WAFFLE_RAT_LTE: return "lte";
    case WAFFLE_RAT_NRNSA: return "nr_nsa";
    case WAFFLE_RAT_NR: return "nr";
    default: return "malformed";
    }
}

static inline bool
waffle_telephony_format(const struct waffle_telephony_observation *o,
    char *out, size_t size)
{
    if (!o || !out || !size)
        return false;
    /* No positive service-readiness inference: reported access technology
     * and a data service are observations, not transport/IMS/SMS proof. */
    enum waffle_ct_rat data_rat =
        o->radio_map == WAFFLE_CT_REPORTED && o->data_service == WAFFLE_CT_REPORTED ?
        o->data_rat : WAFFLE_RAT_UNAVAILABLE;
    int n = snprintf(out, size,
        "waffle_probe: telephony schema=1 observation_only=1 coretelephony=%s "
        "rat_map=%s rat_entries=%u rat_not_reported=%u rat_invalid=%u rat_other=%u "
        "rat_2g=%u rat_3g=%u rat_lte=%u rat_nr_nsa=%u rat_nr=%u "
        "data_service=%s data_rat=%s ims=unverified voice=unverified sms=unverified\n",
        o->coretelephony ? "available" : "unavailable", waffle_ct_state_name(o->radio_map),
        o->entries, o->rat[WAFFLE_RAT_NOT_REPORTED], o->rat[WAFFLE_RAT_INVALID],
        o->rat[WAFFLE_RAT_OTHER], o->rat[WAFFLE_RAT_2G], o->rat[WAFFLE_RAT_3G],
        o->rat[WAFFLE_RAT_LTE], o->rat[WAFFLE_RAT_NRNSA], o->rat[WAFFLE_RAT_NR],
        waffle_ct_state_name(o->data_service), waffle_ct_rat_name(data_rat));
    return n >= 0 && (size_t)n < size;
}

static inline bool
waffle_telephony_observed(const struct waffle_telephony_observation *o)
{
    /* Exit success means a getter returned a usable object, not a call or
     * data service being healthy. Empty RAT map is still an observation. */
    return o && o->coretelephony &&
        (o->radio_map == WAFFLE_CT_REPORTED || o->data_service == WAFFLE_CT_REPORTED);
}
#endif
