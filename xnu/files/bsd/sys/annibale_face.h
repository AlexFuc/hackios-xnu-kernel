/*
 * annibale_face.h - OnePlus 12 (waffle, SM8650) software Face ID kernel ABI.
 *
 * /dev/annibale-face (0600 root:wheel) is the trusted gate between the
 * waffle_faced root daemon (front IMX615 + Vision face detection/feature
 * print matching) and the existing biometric policy hooks in
 * MiniAppleKeyStore (bio unlock arming) and MiniAppleCredentialManager
 * (ACM biometry satisfaction).  Only a root process whose executable vnode is
 * /annibale/bin/waffle_faced or /usr/libexec/biometrickitd (driving the
 * libBKDM1.dylib Face ID plugin) may submit a match; the daemon itself owns the enrollment template
 * store under /private/var/waffle_anisetted/face/.
 */

#ifndef _SYS_ANNIBALE_FACE_H_
#define _SYS_ANNIBALE_FACE_H_

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <sys/ioccom.h>

#define ANNIBALE_FACE_DEVICE            "/dev/annibale-face"
#define ANNIBALE_FACE_ABI_VERSION       1u
#define ANNIBALE_FACE_DAEMON_PATH       "/annibale/bin/waffle_faced"
#define ANNIBALE_FACE_BIOMETRICKITD_PATH "/usr/libexec/biometrickitd"
#define ANNIBALE_FACE_PEARLD_PATH       "/annibale/bin/waffle_pearld"
#define ANNIBALE_FACE_IDENTITY_PATH     "/private/var/waffle_anisetted/face/bkdm-identity.bin"
#define ANNIBALE_FACE_TEMPLATE_PATH     "/private/var/waffle_anisetted/face/uid-501.bin"
#define ANNIBALE_FACE_BIO_UNLOCK_TTL    30u
#define ANNIBALE_FACE_MAX_ACM_CTX       64u
#define ANNIBALE_FACE_ANY_UID           0xffffffffu

struct annibale_face_status {
	uint32_t version;
	uint32_t registered;
	uint32_t match_ok_count;
	uint32_t match_reject_count;
	uint32_t bio_unlock_armed_count;
	uint32_t acm_granted_count;
	int32_t  last_errno;
	uint32_t reserved;
};

struct annibale_face_match_req {
	uint32_t uid;                  /* enrolled user (501); 0xffffffff = any */
	uint32_t for_unlock;           /* arm AKS bio unlock for TTL seconds */
	uint32_t for_credential_set;   /* satisfy ACM context biometry */
	uint32_t acm_context_len;      /* 16..ANNIBALE_FACE_MAX_ACM_CTX when set */
	uint8_t  acm_context[ANNIBALE_FACE_MAX_ACM_CTX];
	uint32_t bio_unlock_armed;     /* out */
	uint32_t acm_granted;          /* out */
	int32_t  result;               /* out: 0 granted, else errno */
};

#define ANNIBALE_FACE_IOC_GET_STATUS   _IOR('G', 1, struct annibale_face_status)
#define ANNIBALE_FACE_IOC_MATCH        _IOWR('G', 2, struct annibale_face_match_req)
#define ANNIBALE_FACE_IOC_DROP_UNLOCK  _IO('G', 3)

static inline bool
annibale_face_uid_valid(uint32_t uid)
{
	return uid == ANNIBALE_FACE_ANY_UID || (uid >= 501u && uid < 10000u);
}

static inline bool
annibale_face_req_sane(const struct annibale_face_match_req *req)
{
	if (req == NULL) {
		return false;
	}
	if (!annibale_face_uid_valid(req->uid)) {
		return false;
	}
	if (req->for_unlock == 0u && req->for_credential_set == 0u) {
		return false;
	}
	if (req->for_credential_set != 0u &&
	    (req->acm_context_len < 16u || req->acm_context_len > ANNIBALE_FACE_MAX_ACM_CTX)) {
		return false;
	}
	return true;
}

#ifdef KERNEL
#ifdef __cplusplus
extern "C" {
#endif
void annibale_face_init(void);
void annibale_face_prime_bio_hash(void);
bool annibale_face_current_bio_hash(uint8_t out_hash[32]);
#ifdef __cplusplus
}
#endif
#endif

#endif /* _SYS_ANNIBALE_FACE_H_ */
