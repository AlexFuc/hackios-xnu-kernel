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

#ifdef __cplusplus
}
#endif

#endif /* WAFFLE_BKDM_POLICY_H */
