/*
 * annibale_face.c - OnePlus 12 (waffle, SM8650) software Face ID kernel gate.
 *
 * /dev/annibale-face (0600 root:wheel, waffle only) lets the root daemon
 * /annibale/bin/waffle_faced (or /usr/libexec/biometrickitd loading the
 * libBKDM1.dylib Face ID plugin) turn a successful front-camera face match
 * (Vision face detection + feature-print comparison in userland) into the
 * existing biometric policy grants:
 *   - MiniAppleKeyStoreArmBioUnlock(TTL)      -> AKS bio unlock window
 *   - MiniAppleCredentialManagerGrantBiometry -> ACM context biometry
 *   - MiniAppleKeyStoreDropBioUnlock / ClearAllBiometry for cancel/lock
 *
 * Nothing here performs recognition; the daemon owns enrollment templates in
 * /private/var/waffle_anisetted/face/ (0600).  Only a root process whose
 * executable vnode is ANNIBALE_FACE_DAEMON_PATH or
 * ANNIBALE_FACE_BIOMETRICKITD_PATH may submit grants.
 */

#include <IOKit/IOBSD.h>
#include <kern/locks.h>
#include <libkern/crypto/sha2.h>
#include <libkern/libkern.h>
#include <miscfs/devfs/devfs.h>
#include <os/atomic_private.h>
#include <sys/annibale_face.h>
#include <sys/annibale_input.h>
#include <sys/conf.h>
#include <sys/errno.h>
#include <sys/fcntl.h>
#include <sys/kauth.h>
#include <sys/proc.h>
#include <sys/proc_internal.h>
#include <sys/systm.h>
#include <sys/uio.h>
#include <sys/vnode.h>
#include <sys/vnode_if.h>

/* Kernel-internal biometric policy hooks (same symbols annibale_fp uses). */
extern bool MiniAppleKeyStoreArmBioUnlock(uint32_t ttl_sec);
extern void MiniAppleKeyStoreDropBioUnlock(void);
extern bool MiniAppleCredentialManagerGrantBiometry(const uint8_t *ext_buf, size_t ext_len);
extern void MiniAppleCredentialManagerClearAllBiometry(void);

static LCK_GRP_DECLARE(face_lck_grp, "annibale-face");
static LCK_MTX_DECLARE(face_lock, &face_lck_grp);
/* Leaf lock for cached Face ID catacomb hash; never held across VFS or AKS/ACM calls. */
static LCK_MTX_DECLARE(face_hash_lock, &face_lck_grp);

static bool face_registered;
static bool face_bio_hash_valid;
static uint8_t face_bio_hash[32];
static uint32_t face_match_ok;
static uint32_t face_match_reject;
static uint32_t face_unlock_armed;
static uint32_t face_acm_granted;
static int32_t face_last_errno;

#define ANNIBALE_FACE_IDENTITY_BLOB_SIZE 36u
#define ANNIBALE_FACE_ACCOUNT_UID        501u

static uint32_t
face_get_le32(const uint8_t *p)
{
	return (uint32_t)p[0] | ((uint32_t)p[1] << 8) |
	    ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

/*
 * Off-lock disk read of /private/var/waffle_anisetted/face/bkdm-identity.bin
 * (36-byte WPEARL1 record) paired with presence check on uid-501.bin.
 * Matches waffle_bkdm_pearl.mm performGetCatacombHashCommand:501 bit-for-bit:
 * SHA-256(le32(uid=501) || uuid[16]) == SHA-256(blob + 12, 20).
 */
static int
face_read_identity_blob(uint8_t out[ANNIBALE_FACE_IDENTITY_BLOB_SIZE])
{
	vfs_context_t ctx = vfs_context_kernel();
	vnode_t tvp = NULLVP;
	int err = vnode_lookup(ANNIBALE_FACE_TEMPLATE_PATH, VNODE_LOOKUP_NOFOLLOW_ANY, &tvp, ctx);
	if (err != 0) {
		return err;
	}
	bool tmpl_ok = false;
	if (vnode_isreg(tvp)) {
		struct vnode_attr tva;
		VATTR_INIT(&tva);
		VATTR_WANTED(&tva, va_data_size);
		VATTR_WANTED(&tva, va_uid);
		if (vnode_getattr(tvp, &tva, ctx) == 0 && tva.va_uid == 0 && tva.va_data_size > 0) {
			tmpl_ok = true;
		}
	}
	vnode_put(tvp);
	if (!tmpl_ok) {
		return ENOENT;
	}

	vnode_t vp = NULLVP;
	err = vnode_open(ANNIBALE_FACE_IDENTITY_PATH, FREAD | O_NONBLOCK, 0600,
	    VNODE_LOOKUP_NOFOLLOW_ANY, &vp, ctx);
	if (err != 0) {
		return err;
	}
	struct vnode_attr va;
	VATTR_INIT(&va);
	VATTR_WANTED(&va, va_data_size);
	VATTR_WANTED(&va, va_uid);
	VATTR_WANTED(&va, va_nlink);
	if (!vnode_isreg(vp) || vnode_getattr(vp, &va, ctx) != 0 ||
	    va.va_uid != 0 || va.va_nlink != 1 ||
	    va.va_data_size != ANNIBALE_FACE_IDENTITY_BLOB_SIZE) {
		err = EINVAL;
	} else {
		int resid = 0;
		err = vn_rdwr(UIO_READ, vp, (caddr_t)out, (int)ANNIBALE_FACE_IDENTITY_BLOB_SIZE, 0,
		    UIO_SYSSPACE, 0, vfs_context_ucred(ctx), &resid, vfs_context_proc(ctx));
		if (err == 0 && resid != 0) {
			err = EIO;
		}
	}
	int cerr = vnode_close(vp, FREAD, ctx);
	if (err == 0) {
		err = cerr;
	}
	if (err != 0) {
		return err;
	}
	if (memcmp(out, "WPEARL1\0", 8) != 0 ||
	    face_get_le32(out + 8u) != 1u ||
	    face_get_le32(out + 12u) != ANNIBALE_FACE_ACCOUNT_UID ||
	    crc32(0u, out, 32u) != face_get_le32(out + 32u)) {
		return EINVAL;
	}
	uint8_t acc = 0u;
	for (size_t i = 0; i < 16u; i++) {
		acc |= out[16u + i];
	}
	if (acc == 0u) {
		return EINVAL;
	}
	return 0;
}

void
annibale_face_prime_bio_hash(void)
{
	if (!face_registered) {
		return;
	}
	uint8_t blob[ANNIBALE_FACE_IDENTITY_BLOB_SIZE];
	int err = face_read_identity_blob(blob);
	if (err == 0) {
		uint8_t digest[32];
		SHA256_CTX sctx;
		SHA256_Init(&sctx);
		SHA256_Update(&sctx, blob + 12u, 20u);
		SHA256_Final(digest, &sctx);
		lck_mtx_lock(&face_hash_lock);
		memcpy(face_bio_hash, digest, sizeof(face_bio_hash));
		face_bio_hash_valid = true;
		lck_mtx_unlock(&face_hash_lock);
		bzero(digest, sizeof(digest));
	} else if (err == ENOENT || err == EINVAL) {
		lck_mtx_lock(&face_hash_lock);
		bzero(face_bio_hash, sizeof(face_bio_hash));
		face_bio_hash_valid = false;
		lck_mtx_unlock(&face_hash_lock);
	}
	bzero(blob, sizeof(blob));
}

bool
annibale_face_current_bio_hash(uint8_t out_hash[32])
{
	if (out_hash == NULL || !face_registered) {
		return false;
	}
	lck_mtx_lock(&face_hash_lock);
	bool valid = face_bio_hash_valid;
	if (valid) {
		memcpy(out_hash, face_bio_hash, sizeof(face_bio_hash));
	}
	lck_mtx_unlock(&face_hash_lock);
	return valid;
}

static const char *const face_trusted_paths[] = {
	ANNIBALE_FACE_DAEMON_PATH,
	ANNIBALE_FACE_BIOMETRICKITD_PATH,
	ANNIBALE_FACE_PEARLD_PATH,
};

static bool
face_caller_is_daemon(void)
{
	if (suser(kauth_cred_get(), NULL) != 0) {
		return false;
	}
	vnode_t actual = proc_getexecutablevnode(current_proc());
	if (actual == NULLVP) {
		return false;
	}
	bool ok = false;
	for (size_t i = 0; i < sizeof(face_trusted_paths) / sizeof(face_trusted_paths[0]); i++) {
		vnode_t expected = NULLVP;
		if (vnode_lookup(face_trusted_paths[i], VNODE_LOOKUP_NOFOLLOW_ANY,
		    &expected, vfs_context_kernel()) == 0) {
			if (actual == expected) {
				ok = true;
			}
			vnode_put(expected);
		}
		if (ok) {
			break;
		}
	}
	vnode_put(actual);
	return ok;
}

static int
face_ioctl(__unused dev_t dev, u_long command, caddr_t data, __unused int flags, __unused struct proc *p)
{
	if (data == NULL) {
		return EINVAL;
	}
	switch (command) {
	case ANNIBALE_FACE_IOC_GET_STATUS: {
		struct annibale_face_status st = {};
		st.version = ANNIBALE_FACE_ABI_VERSION;
		st.registered = 1u;
		st.match_ok_count = os_atomic_load(&face_match_ok, relaxed);
		st.match_reject_count = os_atomic_load(&face_match_reject, relaxed);
		st.bio_unlock_armed_count = os_atomic_load(&face_unlock_armed, relaxed);
		st.acm_granted_count = os_atomic_load(&face_acm_granted, relaxed);
		st.last_errno = face_last_errno;
		memcpy(data, &st, sizeof(st));
		return 0;
	}
	case ANNIBALE_FACE_IOC_MATCH: {
		struct annibale_face_match_req req;
		memcpy(&req, data, sizeof(req));
		if (!face_caller_is_daemon()) {
			os_atomic_add(&face_match_reject, 1u, relaxed);
			face_last_errno = EPERM;
			req.result = EPERM;
			memcpy(data, &req, sizeof(req));
			return EPERM;
		}
		if (!annibale_face_req_sane(&req)) {
			os_atomic_add(&face_match_reject, 1u, relaxed);
			face_last_errno = EINVAL;
			req.result = EINVAL;
			memcpy(data, &req, sizeof(req));
			return EINVAL;
		}
		uint32_t armed = 0u;
		uint32_t granted = 0u;
		/* Refresh Face ID catacomb hash off-lock before arming AKS / granting ACM. */
		annibale_face_prime_bio_hash();
		lck_mtx_lock(&face_lock);
		if (req.for_unlock != 0u) {
			if (MiniAppleKeyStoreArmBioUnlock(ANNIBALE_FACE_BIO_UNLOCK_TTL)) {
				armed = 1u;
				os_atomic_add(&face_unlock_armed, 1u, relaxed);
			}
		}
		if (req.for_credential_set != 0u && req.acm_context_len > 0u) {
			if (MiniAppleCredentialManagerGrantBiometry(req.acm_context,
			    req.acm_context_len)) {
				granted = 1u;
				os_atomic_add(&face_acm_granted, 1u, relaxed);
			}
		}
		os_atomic_add(&face_match_ok, 1u, relaxed);
		face_last_errno = 0;
		lck_mtx_unlock(&face_lock);
		req.bio_unlock_armed = armed;
		req.acm_granted = granted;
		req.result = 0;
		memcpy(data, &req, sizeof(req));
		return 0;
	}
	case ANNIBALE_FACE_IOC_DROP_UNLOCK: {
		if (!face_caller_is_daemon()) {
			return EPERM;
		}
		annibale_face_prime_bio_hash();
		lck_mtx_lock(&face_lock);
		MiniAppleKeyStoreDropBioUnlock();
		MiniAppleCredentialManagerClearAllBiometry();
		lck_mtx_unlock(&face_lock);
		return 0;
	}
	default:
		return ENOTTY;
	}
}

static int
face_open(__unused dev_t dev, __unused int flags, __unused int devtype, __unused struct proc *p)
{
	if (suser(kauth_cred_get(), NULL) != 0) {
		return EPERM;
	}
	return 0;
}

static int
face_close(__unused dev_t dev, __unused int flags, __unused int devtype, __unused struct proc *p)
{
	return 0;
}

static const struct cdevsw face_cdevsw = {
	.d_open     = face_open,
	.d_close    = face_close,
	.d_read     = eno_rdwrt,
	.d_write    = eno_rdwrt,
	.d_ioctl    = face_ioctl,
	.d_stop     = eno_stop,
	.d_reset    = eno_reset,
	.d_select   = eno_select,
	.d_mmap     = eno_mmap,
	.d_strategy = eno_strat,
	.d_type     = 0,
};

void
annibale_face_init(void)
{
	if (!annibale_platform_is_waffle() || face_registered) {
		return;
	}
	int major = cdevsw_add(-1, &face_cdevsw);
	if (major < 0) {
		printf("annibale-face: cdevsw_add failed\n");
		return;
	}
	if (devfs_make_node(makedev(major, 0), DEVFS_CHAR, UID_ROOT, GID_WHEEL, 0600,
	    "annibale-face") == NULL) {
		(void)cdevsw_remove(major, &face_cdevsw);
		printf("annibale-face: devfs_make_node failed\n");
		return;
	}
	face_registered = true;
	printf("annibale-face: registered %s (mode 0600, trust %s, %s, %s)\n",
	    ANNIBALE_FACE_DEVICE, ANNIBALE_FACE_DAEMON_PATH,
	    ANNIBALE_FACE_BIOMETRICKITD_PATH, ANNIBALE_FACE_PEARLD_PATH);
}
