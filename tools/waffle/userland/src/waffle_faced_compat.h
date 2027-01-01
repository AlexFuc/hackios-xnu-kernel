/*
 * waffle_faced_compat.h - OnePlus 12 (waffle, SM8650) software Face ID userland ABI.
 *
 * Mirrors the kernel gate ABI in xnu/files/bsd/sys/annibale_face.h so the
 * device daemon never pulls kernel-only headers, and hosts the pure-C parts
 * of the recognizer (decision state machine + template file constants) that
 * are exercised by tools/tests/test-waffle-faced.py on the build host.
 *
 * The values below are checked against annibale_face.h by that test: keep the
 * device names, ioctl numbers and struct field order in lock-step.
 */
#ifndef WAFFLE_FACED_COMPAT_H
#define WAFFLE_FACED_COMPAT_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <sys/ioccom.h>

/* ---- /dev/annibale-face kernel ABI (xnu/files/bsd/sys/annibale_face.h) ---- */
#define WFFACE_KDEV_PATH            "/dev/annibale-face"
#define WFFACE_DAEMON_PATH          "/annibale/bin/waffle_faced"
#define WFFACE_ABI_VERSION          1u
#define WFFACE_BIO_UNLOCK_TTL_S     30u
#define WFFACE_MAX_ACM_CTX          64u
#define WFFACE_ANY_UID              0xffffffffu

struct wfface_status {
	uint32_t version;
	uint32_t registered;
	uint32_t match_ok_count;
	uint32_t match_reject_count;
	uint32_t bio_unlock_armed_count;
	uint32_t acm_granted_count;
	int32_t  last_errno;
	uint32_t reserved;
};

struct wfface_match_req {
	uint32_t uid;
	uint32_t for_unlock;
	uint32_t for_credential_set;
	uint32_t acm_context_len;
	uint8_t  acm_context[WFFACE_MAX_ACM_CTX];
	uint32_t bio_unlock_armed;
	uint32_t acm_granted;
	int32_t  result;
};

#define WFFACE_IOC_GET_STATUS   _IOR('G', 1, struct wfface_status)
#define WFFACE_IOC_MATCH        _IOWR('G', 2, struct wfface_match_req)
#define WFFACE_IOC_DROP_UNLOCK  _IO('G', 3)

/* ---- daemon fixed paths and notifications ------------------------------- */
#define WFFACE_STATE_DIR            "/private/var/waffle_anisetted"
#ifndef WFFACE_FACE_DIR
#define WFFACE_FACE_DIR             "/private/var/waffle_anisetted/face"
#endif
#define WFFACE_LOCK_FILE            "/private/var/tmp/waffle_faced.lock"
#define WFFACE_DEFAULT_UID          501u
#define WFFACE_NOTIFY_UNLOCK        "com.annibale.face.unlock"
#define WFFACE_NOTIFY_LOCKSTATE     "com.apple.springboard.lockstate"
#define WFFACE_NOTIFY_BLANKED       "com.apple.springboard.hasBlankedScreen"

/* ---- template container (uid-<uid>.bin, 0600 root:wheel) ----------------- */
#define WFFACE_TEMPLATE_MAGIC       "WFFACET1"
#define WFFACE_TEMPLATE_VERSION     1u
#define WFFACE_TEMPLATE_MIN         1u
#define WFFACE_TEMPLATE_MAX         16u
#define WFFACE_TEMPLATE_BLOB_MAX    (1024u * 1024u)
#define WFFACE_TEMPLATE_HEADER_SIZE 32u

struct wfface_template_header {
	char     magic[8];
	uint32_t version;
	uint32_t uid;
	uint32_t count;
	uint32_t reserved;
	float    threshold;
	uint32_t crc32;
};

/* ---- enrollment / recognition policy defaults --------------------------- */
#define WFFACE_DEFAULT_THRESHOLD    0.360f
#define WFFACE_MIN_THRESHOLD        0.050f
#define WFFACE_MAX_THRESHOLD        0.900f
#define WFFACE_DEFAULT_HITS         2u
#define WFFACE_DEFAULT_ENROLL_N     5u
#define WFFACE_MIN_FACE_AREA_FRAC   0.020f   /* face bbox / frame area */
#define WFFACE_FACE_EXPAND          1.35f    /* ROI expansion for the feature print */

/* ---- pure-C decision state machine -------------------------------------- */
typedef struct {
	float    threshold;
	uint32_t required_hits;
	uint32_t max_frames_per_window;
	uint32_t max_windows_per_lock;
	uint32_t cooldown_ms;
	uint32_t unlock_guard_ms;
	uint32_t session_pause_ms;
} wfface_policy;

typedef struct {
	uint32_t hit_streak;
	uint32_t frames_this_window;
	uint32_t windows_this_lock;
	uint32_t rejects_total;
	uint32_t unlocks_total;
	uint32_t session_pauses;
	int64_t  cooldown_until_ms;
	int64_t  guard_until_ms;
} wfface_sm;

typedef enum {
	WFFACE_FEED_IGNORED = 0,     /* cooling down or waiting out a match guard */
	WFFACE_FEED_REJECT = 1,      /* no usable face or distance over threshold */
	WFFACE_FEED_HIT = 2,         /* accepted frame, streak below required_hits */
	WFFACE_FEED_MATCH = 3,       /* streak reached required_hits: submit MATCH */
	WFFACE_FEED_WINDOW_DONE = 4, /* frame budget exhausted without a match */
} wfface_feed_result;

static inline void
wfface_policy_default(wfface_policy *p)
{
	if (p == NULL) {
		return;
	}
	p->threshold = WFFACE_DEFAULT_THRESHOLD;
	p->required_hits = WFFACE_DEFAULT_HITS;
	p->max_frames_per_window = 14u;
	p->max_windows_per_lock = 4u;
	p->cooldown_ms = 1500u;
	p->unlock_guard_ms = 8000u;
	p->session_pause_ms = 30000u;
}

static inline void
wfface_sm_init(wfface_sm *sm)
{
	if (sm == NULL) {
		return;
	}
	sm->hit_streak = 0u;
	sm->frames_this_window = 0u;
	sm->windows_this_lock = 0u;
	sm->rejects_total = 0u;
	sm->unlocks_total = 0u;
	sm->session_pauses = 0u;
	sm->cooldown_until_ms = 0;
	sm->guard_until_ms = 0;
}

/* A fresh lock (or unlock) boundary: forget the previous lock session. */
static inline void
wfface_sm_on_lock(wfface_sm *sm)
{
	if (sm == NULL) {
		return;
	}
	sm->hit_streak = 0u;
	sm->frames_this_window = 0u;
	sm->windows_this_lock = 0u;
	sm->cooldown_until_ms = 0;
}

static inline void
wfface_sm_clear_guard(wfface_sm *sm)
{
	if (sm != NULL) {
		sm->guard_until_ms = 0;
	}
}

/* Feed one freshly classified frame.  `best_distance` is the smallest feature
 * print distance against the enrolled templates; it is ignored unless
 * face_found && face_usable. */
static inline wfface_feed_result
wfface_sm_feed(wfface_sm *sm, const wfface_policy *p, bool face_found,
    bool face_usable, float best_distance, int64_t now_ms)
{
	if (sm == NULL || p == NULL || p->required_hits == 0u) {
		return WFFACE_FEED_IGNORED;
	}
	if (now_ms < sm->guard_until_ms || now_ms < sm->cooldown_until_ms) {
		return WFFACE_FEED_IGNORED;
	}
	if (sm->frames_this_window >= p->max_frames_per_window) {
		return WFFACE_FEED_WINDOW_DONE;
	}
	sm->frames_this_window++;
	bool accept = face_found && face_usable && best_distance >= 0.0f &&
	    best_distance <= p->threshold;
	if (!accept) {
		sm->hit_streak = 0u;
		sm->rejects_total++;
		if (sm->frames_this_window >= p->max_frames_per_window) {
			return WFFACE_FEED_WINDOW_DONE;
		}
		return WFFACE_FEED_REJECT;
	}
	sm->hit_streak++;
	if (sm->hit_streak >= p->required_hits) {
		sm->hit_streak = 0u;
		sm->frames_this_window = 0u;
		sm->windows_this_lock = 0u;
		sm->unlocks_total++;
		sm->guard_until_ms = now_ms + (int64_t)p->unlock_guard_ms;
		return WFFACE_FEED_MATCH;
	}
	return WFFACE_FEED_HIT;
}

/* The current recognition window ended without a commit (timeout or budget). */
static inline void
wfface_sm_end_window(wfface_sm *sm, const wfface_policy *p, int64_t now_ms)
{
	if (sm == NULL || p == NULL) {
		return;
	}
	sm->hit_streak = 0u;
	sm->frames_this_window = 0u;
	sm->windows_this_lock++;
	if (sm->windows_this_lock >= p->max_windows_per_lock) {
		sm->windows_this_lock = 0u;
		sm->session_pauses++;
		sm->cooldown_until_ms = now_ms + (int64_t)p->session_pause_ms;
	} else {
		sm->cooldown_until_ms = now_ms + (int64_t)p->cooldown_ms;
	}
}

static inline bool
wfface_threshold_valid(float threshold)
{
	return threshold >= WFFACE_MIN_THRESHOLD && threshold <= WFFACE_MAX_THRESHOLD;
}

static inline bool
wfface_uid_valid(uint32_t uid)
{
	return uid == WFFACE_ANY_UID || (uid >= 501u && uid < 10000u);
}

#endif /* WAFFLE_FACED_COMPAT_H */
