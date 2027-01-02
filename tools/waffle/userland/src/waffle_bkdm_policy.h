/*
 * waffle_bkdm_policy.h - Pure C policy, wire records and identity persistence
 * helpers for the OnePlus 12 (waffle) Pearl/Face ID BKDM plugin
 * (tools/waffle/userland/src/waffle_bkdm_pearl.m -> libBKDM1.dylib).
 *
 * The packed layouts mirror the 23G90 BiometricSupport BiometricKitXPCServer
 * perform* wire structs that the Mesa plugin (K90 bkdm1_mesa.m) verified
 * against the stock system (BKDM1 SEP identity list / record / last-match),
 * plus the local identity blob stored beside the Vision templates in
 * /private/var/waffle_anisetted/face/.
 *
 * Kept free of Objective-C/IOKit headers so the host tests compile it under
 * ASan/UBSan in both C11 and C++17.
 */
#ifndef WAFFLE_BKDM_POLICY_H
#define WAFFLE_BKDM_POLICY_H

#include <math.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>

#ifdef __cplusplus
extern "C" {
#endif

/* BiometricKitIdentity type for a Face ID identity (Touch ID finger is 1). */
#define WPEARL_IDENTITY_TYPE_FACE   2
#define WPEARL_MAX_IDENTITIES       1u
#define WPEARL_ACCOUNT_UID          501u
#define WPEARL_DAEMON_INFO_VERSION  1u

/* 23G90 SKS lockout bitmask (identical to the Mesa plugin's verified values). */
enum {
	WPEARL_SKS_UNAVAILABLE       = 0x000u,
	WPEARL_SKS_PASSCODE_LOCKOUT  = 0x002u,
	WPEARL_SKS_BIO_LOCKOUT       = 0x004u,
	WPEARL_SKS_UNLOCK_AVAILABLE  = 0x008u,
	WPEARL_SKS_BEFORE_FIRST_UNLOCK = 0x010u,
	WPEARL_SKS_APPLE_PAY_AVAILABLE = 0x200u,
};

/* MiniAppleKeyStore kAKSGetLockState (selector 0x07) output flags. */
enum {
	WPEARL_AKS_FLAG_LOCKED        = 0x0001u,
	WPEARL_AKS_FLAG_NO_PIN        = 0x0002u,
	WPEARL_AKS_FLAG_BEEN_UNLOCKED = 0x0004u,
	WPEARL_AKS_FLAG_THRESHOLD     = 0x0008u,
};

enum {
	WPEARL_AKS_SELECTOR_GET_LOCK_STATE = 0x07u,
};

/* BiometricKit statusMessage codes (23G90 BiometricKitUI +[BKUIUtils nameForMessage:]). */
enum {
	WPEARL_STATUS_FINGER_ON       = 63u,
	WPEARL_STATUS_FINGER_OFF      = 64u,
	WPEARL_STATUS_ENROLL_COMPLETE = 65u,
	WPEARL_STATUS_ENROLL_CANCELED = 66u,
	WPEARL_STATUS_ENROLL_FAILED   = 67u,
	WPEARL_STATUS_ENROLL_TIMEOUT  = 68u,
	WPEARL_STATUS_CAPTURE_PARTIAL = 86u,
	WPEARL_STATUS_ENROLL_PROGRESS = 100u,
};

/* BiometricSupport wire structs (packed, network-order-free little endian). */
struct wpearl_ident {
	uint32_t uid;
	uint8_t  uuid[16];
} __attribute__((packed));

struct wpearl_record {
	struct wpearl_ident ident;
	uint32_t flags;
	uint8_t  reserved[16];
} __attribute__((packed));

struct wpearl_last_match {
	uint64_t time_ms;
	uint8_t  result;
	uint8_t  pad[3];
	struct wpearl_ident ident;
} __attribute__((packed));

struct wpearl_daemon_info {
	uint32_t version;
	uint32_t status;
	uint32_t max_templates;
	uint64_t sensor_id;
	uint8_t  flags[3];
} __attribute__((packed));

struct wpearl_catacomb_state {
	uint32_t uid;
	uint32_t state;
} __attribute__((packed));

struct wpearl_selection {
	struct wpearl_ident ident;
	uint8_t  selected;
} __attribute__((packed));

/* Local identity metadata blob (written 0600 into the face template store). */
#define WPEARL_IDENTITY_BLOB_VERSION 1u
#define WPEARL_IDENTITY_BLOB_SIZE    36u

static inline uint32_t
wpearl_crc32(const uint8_t *data, size_t len)
{
	uint32_t crc = 0xffffffffu;
	for (size_t i = 0; i < len; i++) {
		crc ^= data[i];
		for (int k = 0; k < 8; k++) {
			crc = (crc >> 1) ^ (0xedb88320u & (0u - (crc & 1u)));
		}
	}
	return ~crc;
}

static inline void
wpearl_put_le32(uint8_t *p, uint32_t v)
{
	p[0] = (uint8_t)(v & 0xffu);
	p[1] = (uint8_t)((v >> 8) & 0xffu);
	p[2] = (uint8_t)((v >> 16) & 0xffu);
	p[3] = (uint8_t)((v >> 24) & 0xffu);
}

static inline uint32_t
wpearl_get_le32(const uint8_t *p)
{
	return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) |
	    ((uint32_t)p[3] << 24);
}

static inline bool
wpearl_uuid_is_zero(const uint8_t uuid[16])
{
	if (uuid == NULL) {
		return true;
	}
	uint8_t acc = 0u;
	for (size_t i = 0; i < 16u; i++) {
		acc |= uuid[i];
	}
	return acc == 0u;
}

static inline uint32_t
wpearl_sks_lockout_state(bool queried, uint32_t aks_flags, uint64_t backoff,
    bool bio_locked_out, bool unlock_enabled, bool apple_pay_enabled)
{
	if (!queried || (aks_flags & WPEARL_AKS_FLAG_NO_PIN) != 0u) {
		return WPEARL_SKS_UNAVAILABLE;
	}
	if ((aks_flags & WPEARL_AKS_FLAG_BEEN_UNLOCKED) == 0u) {
		return WPEARL_SKS_BEFORE_FIRST_UNLOCK;
	}
	bool passcode_locked = (backoff != 0u) ||
	    ((aks_flags & WPEARL_AKS_FLAG_THRESHOLD) != 0u);
	if (passcode_locked || bio_locked_out) {
		uint32_t mask = 0u;
		if (passcode_locked) {
			mask |= WPEARL_SKS_PASSCODE_LOCKOUT;
		}
		if (bio_locked_out) {
			mask |= WPEARL_SKS_BIO_LOCKOUT;
		}
		return mask;
	}
	uint32_t state = WPEARL_SKS_UNAVAILABLE;
	if (unlock_enabled) {
		state |= WPEARL_SKS_UNLOCK_AVAILABLE;
	}
	if (apple_pay_enabled) {
		state |= WPEARL_SKS_APPLE_PAY_AVAILABLE;
	}
	return state;
}

static inline bool
wpearl_sks_is_locked_out(uint32_t sks_state)
{
	return (sks_state & (WPEARL_SKS_PASSCODE_LOCKOUT | WPEARL_SKS_BIO_LOCKOUT)) != 0u;
}

/* Selected-identities blob: uint32_t count + struct wpearl_ident[count]. */
static inline bool
wpearl_selection_allows(const uint8_t *bytes, size_t len, uint32_t uid,
    const uint8_t uuid[16])
{
	if (bytes == NULL || len < sizeof(uint32_t) + sizeof(struct wpearl_ident)) {
		return true;
	}
	uint32_t hdr_count = 0u;
	memcpy(&hdr_count, bytes, sizeof(hdr_count));
	size_t max_entries = (len - sizeof(uint32_t)) / sizeof(struct wpearl_ident);
	size_t count = hdr_count < max_entries ? (size_t)hdr_count : max_entries;
	if (count == 0u) {
		return true;
	}
	for (size_t i = 0; i < count; i++) {
		struct wpearl_ident rec;
		memcpy(&rec, bytes + sizeof(uint32_t) + i * sizeof(rec), sizeof(rec));
		if ((rec.uid == uid || rec.uid == 0xffffffffu) &&
		    memcmp(rec.uuid, uuid, 16) == 0) {
			return true;
		}
	}
	return false;
}

/* Local identity blob: magic(8) version(4) uid(4) uuid(16) crc32(4). */
static inline void
wpearl_identity_blob_encode(uint32_t uid, const uint8_t uuid[16],
    uint8_t out[WPEARL_IDENTITY_BLOB_SIZE])
{
	memset(out, 0, WPEARL_IDENTITY_BLOB_SIZE);
	memcpy(out, "WPEARL1\0", 8);
	wpearl_put_le32(out + 8, WPEARL_IDENTITY_BLOB_VERSION);
	wpearl_put_le32(out + 12, uid);
	memcpy(out + 16, uuid, 16);
	wpearl_put_le32(out + 32, wpearl_crc32(out, 32));
}

static inline bool
wpearl_identity_blob_decode(const uint8_t *buf, size_t len, uint32_t *uid_out,
    uint8_t uuid_out[16])
{
	if (buf == NULL || len != WPEARL_IDENTITY_BLOB_SIZE) {
		return false;
	}
	if (memcmp(buf, "WPEARL1\0", 8) != 0 ||
	    wpearl_get_le32(buf + 8) != WPEARL_IDENTITY_BLOB_VERSION) {
		return false;
	}
	if (wpearl_get_le32(buf + 32) != wpearl_crc32(buf, 32)) {
		return false;
	}
	uint32_t uid = wpearl_get_le32(buf + 12);
	if (uid < 501u || uid >= 10000u) {
		return false;
	}
	if (wpearl_uuid_is_zero(buf + 16)) {
		return false;
	}
	if (uid_out != NULL) {
		*uid_out = uid;
	}
	if (uuid_out != NULL) {
		memcpy(uuid_out, buf + 16, 16);
	}
	return true;
}

/* ---- Enrollment cluster policy (fixes single-frame anchor lock-in) ------ */
enum {
	WPEARL_PRINT_KIND_SCENE = 0,
	WPEARL_PRINT_KIND_LOCAL = 1,
	WPEARL_PRINT_KIND_ANFR  = 2,
};

struct wpearl_enroll_thresholds {
	float anchor_max;   /* max distance from prints[0] (cluster center) */
	float nearest_max;  /* max distance from nearest already-accepted print */
	float pair_max;     /* max pairwise distance at final consistency check */
	float dup_min;      /* min distance to count as a fresh pose without wait */
	uint32_t steady_ms; /* elapsed ms allowing steady-face capture despite dup_min */
	uint32_t anchor_slide_rejects; /* consecutive rejects before replacing unconfirmed prints[0] */
};

static inline void
wpearl_enroll_thresholds_for_kind(int print_kind, struct wpearl_enroll_thresholds *out)
{
	if (out == NULL) {
		return;
	}
	if (print_kind == WPEARL_PRINT_KIND_ANFR) {
		/* Apple ANFRv4_MD2: same person 0.05..0.35 across head turns, impostor 0.75..1.10 */
		out->anchor_max = 0.58f;
		out->nearest_max = 0.46f;
		out->pair_max = 0.68f;
		out->dup_min = 0.025f;
		out->steady_ms = 420u;
		out->anchor_slide_rejects = 3u;
	} else if (print_kind == WPEARL_PRINT_KIND_LOCAL) {
		/* Pure-C local fallback: same person 0.08..0.52, impostor 0.72..0.85 */
		out->anchor_max = 0.62f;
		out->nearest_max = 0.50f;
		out->pair_max = 0.68f;
		out->dup_min = 0.030f;
		out->steady_ms = 450u;
		out->anchor_slide_rejects = 3u;
	} else {
		/* Vision SceneNet: same person 0.08..0.36, impostor 0.48..0.80 */
		out->anchor_max = 0.48f;
		out->nearest_max = 0.40f;
		out->pair_max = 0.55f;
		out->dup_min = 0.030f;
		out->steady_ms = 450u;
		out->anchor_slide_rejects = 3u;
	}
}

typedef enum {
	WPEARL_ENROLL_ACCEPT = 0,
	WPEARL_ENROLL_SKIP_DUP = 1,
	WPEARL_ENROLL_REJECT_OUTLIER = 2,
	WPEARL_ENROLL_REPLACE_ANCHOR = 3,
} wpearl_enroll_decision;

struct wpearl_enroll_cluster_state {
	uint32_t unconfirmed_rejects;
	int64_t  last_sample_ms;
};

static inline void
wpearl_enroll_cluster_init(struct wpearl_enroll_cluster_state *st)
{
	if (st != NULL) {
		st->unconfirmed_rejects = 0u;
		st->last_sample_ms = 0;
	}
}

/* Decide how to handle a newly extracted usable face print during enrollment.
 * Prevents a single blurred/angled first frame from locking out all subsequent
 * clean frames: when count == 1 and anchor_slide_rejects consecutive frames
 * disagree with prints[0], signals WPEARL_ENROLL_REPLACE_ANCHOR so prints[0]
 * slides to the live face.  Once count >= 2 (cluster confirmed), outliers are
 * strictly rejected so an impostor cannot poison an in-progress enrollment. */
static inline wpearl_enroll_decision
wpearl_enroll_cluster_step(struct wpearl_enroll_cluster_state *st,
    const struct wpearl_enroll_thresholds *thr, uint32_t current_count,
    float dist_anchor, float dist_nearest, bool new_pose_sector, int64_t now_ms)
{
	if (st == NULL || thr == NULL) {
		return WPEARL_ENROLL_REJECT_OUTLIER;
	}
	if (current_count == 0u) {
		st->unconfirmed_rejects = 0u;
		st->last_sample_ms = now_ms;
		return WPEARL_ENROLL_ACCEPT;
	}
	bool bad_anchor = !(dist_anchor >= 0.0f && dist_anchor <= thr->anchor_max);
	bool bad_nearest = !(dist_nearest >= 0.0f && dist_nearest <= thr->nearest_max);
	if (bad_anchor || bad_nearest) {
		if (current_count == 1u) {
			st->unconfirmed_rejects++;
			if (st->unconfirmed_rejects >= thr->anchor_slide_rejects) {
				st->unconfirmed_rejects = 0u;
				st->last_sample_ms = now_ms;
				return WPEARL_ENROLL_REPLACE_ANCHOR;
			}
		}
		return WPEARL_ENROLL_REJECT_OUTLIER;
	}
	st->unconfirmed_rejects = 0u;
	bool steady_ok = (st->last_sample_ms != 0 &&
	    (now_ms - st->last_sample_ms) >= (int64_t)thr->steady_ms);
	if (!new_pose_sector && !steady_ok && dist_nearest < thr->dup_min) {
		return WPEARL_ENROLL_SKIP_DUP;
	}
	st->last_sample_ms = now_ms;
	return WPEARL_ENROLL_ACCEPT;
}

/* Map head pose (yaw_rad, pitch_rad) to an 8-sector ring index [0..7] for
 * Pearl circular enrollment progress, or -1 if head is near neutral center. */
static inline int
wpearl_pose_sector_from_angles(float yaw_rad, float pitch_rad)
{
	float r2 = yaw_rad * yaw_rad + pitch_rad * pitch_rad;
	if (r2 < 0.010f) { /* < ~5.7 deg from center */
		return -1;
	}
	/* atan2 in [-pi, pi] -> [0..7] clockwise sectors around the ring */
	double ang = atan2((double)pitch_rad, (double)yaw_rad);
	if (ang < 0.0) {
		ang += 6.283185307179586;
	}
	int sec = (int)((ang + 0.39269908169872414) / 0.7853981633974483) & 7;
	return sec;
}

#ifdef __cplusplus
}
#endif

#endif /* WAFFLE_BKDM_POLICY_H */
