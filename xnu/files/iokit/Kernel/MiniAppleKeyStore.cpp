/*
 * MiniAppleKeyStore: a stand-in for Apple's AppleKeyStore (the kernel side of the keybag,
 * which on real hardware talks to the Secure Enclave), as seen by MobileKeyBag.framework
 * and libaks. Implements a software keybag with PBKDF2-HMAC-SHA256 passcode verification,
 * serialized 'HKSB' v1 keybag persistence (via keybagd -> /private/var/keybags/systembag.kb),
 * lock/unlock state machine, failed-attempt counting and backoff, ACM credential lookup,
 * class-10 software reference keys (kAKSRefKey), and Layer 4 HKw2 AES-128 Key Wrap
 * (with legacy HKwr unwrap fallback) for Data-volume key continuity.
 */

#include <IOKit/IODeviceTreeSupport.h>
#include <IOKit/IOLib.h>
#include <IOKit/IOKitKeys.h>
#include <IOKit/IOLocks.h>
#include <IOKit/IOService.h>
#include <IOKit/IOUserClient.h>
#include <IOKit/IOMemoryDescriptor.h>
#include <libkern/c++/OSData.h>
#include <libkern/c++/OSString.h>
#include <kern/clock.h>
#include <sys/systm.h>
#include <sys/proc.h>

#include "MiniDrivers.h"
#include "MiniAppleKeyStoreCore.h"
#include "MiniAppleKeyStoreAESKW.inc"

extern "C" void read_random(void * buffer, unsigned int numBytes);

#include "MiniAKSRefKey.h"
#include "MiniAKSRefStorage.h"

enum {
	kAKSOpenCheck            = 0x00,
	kAKSCreateBag            = 0x02,         /* in: 7 scalars; out: handle */
	kAKSSaveBag              = 0x03,         /* in: handle; out: serialized blob (<= 32 KiB) */
	kAKSUnloadBag            = 0x04,         /* in: handle */
	kAKSSetSystem            = 0x05,         /* in: handle, uid, secretPtr, secretLen, isACM */
	kAKSLoadBag              = 0x06,         /* in: serialized blob; out: handle */
	kAKSGetLockState         = 0x07,         /* in: handle; out: state flags */
	kAKSLockDevice           = 0x08,
	kAKSUnlockDevice         = 0x09,         /* in: handle, secretPtr, secretLen, isACM */
	kAKSWrapKey              = 0x0a,         /* in: handle, class; a key; out: the class, the key wrapped */
	kAKSUnwrapKey            = 0x0b,         /* in: handle, class; a wrapped key; out: the key */
	kAKSUnlockBag            = 0x0c,
	kAKSGetSystem            = 0x0e,         /* out: the handle of the system keybag */
	kAKSChangeSecretOpts     = 0x0f,         /* in: 12 scalars; out: tempHandle */
	kAKSGetDeviceState       = 0x11,         /* in: handle; out: DER */
	kAKSGetBagUUID           = 0x17,         /* out: 16 bytes */
	kAKSAssertHold           = 0x1a,
	kAKSAssertDrop           = 0x1b,
	kAKSSetConfiguration     = 0x1e,         /* in: handle, derPtr, derLen */
	kAKSGetConfiguration     = 0x1f,         /* in: handle; out: DER (a big buffer, so out of line) */
	kAKSLockDeviceNow        = 0x20,
	kAKSGetExtendedState     = 0x23,         /* as kAKSGetDeviceState */
	kAKSGeneration           = 0x28,
	kAKSVerifyPasswordOpts   = 0x2a,         /* in: handle, isMemento, packedPtr, packedLen, isACM */
	kAKSRefKey               = 0x2b,
	kAKSRemotePeerGetState   = 0x39,         /* _aks_remote_peer_get_state (sharingd Watch unlock -> NotReady) */
	kAKSAssertPromote        = 0x64,
	kAKSAssertConsume        = 0x65,
	kAKSNotifyStateSet       = 0x66,         /* "the first-unlock notification has been posted" */
	kAKSNotifyStateIsSet     = 0x67,
	kAKSChangeSecretEpilogue = 0x69,         /* in: handle, newPtr, newLen, isACM */
	kAKSPrewarm              = 0x73,
	kAKSBakGet               = 0x87,         /* _aks_bak_get_{beacon,swizzler} (SEP cmd 0x56: honest unsupported) */
	kAKSMementoGetState      = 0x8b,         /* _aks_memento_get_state -> inactive memento DER */
	kAKSGetInternalState     = 0x8e,         /* _aks_get_internal_state (dasd) -> deviceState DER */
};

static IOLock *gAKSLock;
static IOLock *gRefLock;
static MiniAKSState *gAKSState;
static uint64_t gAKSLogged[4];   /* selectors already reported */
static uint8_t  gAKSDeviceKEK[16];
static bool     gAKSDeviceKEKReady;

/*
 * Derive a deterministic 128-bit device KEK from IODT ECID (unique-chip-id) and/or
 * root serial-number, with a deterministic waffle fallback so wrapped keys survive reboots.
 */
static void
aksInitDeviceKEK(void)
{
	static const uint8_t kFallbackSeed[] = "waffle-sm8650-aks-kek-v2";
	uint8_t seed[64];
	size_t seed_len = 0;

	if (gAKSDeviceKEKReady) {
		return;
	}

	IORegistryEntry * chosen = IORegistryEntry::fromPath("/chosen", gIODTPlane);
	if (chosen != NULL) {
		OSData * ecid = OSDynamicCast(OSData, chosen->getProperty("unique-chip-id"));
		if (ecid != NULL && ecid->getLength() > 0) {
			size_t n = ecid->getLength();
			if (n > sizeof(seed) - seed_len) {
				n = sizeof(seed) - seed_len;
			}
			memcpy(seed + seed_len, ecid->getBytesNoCopy(), n);
			seed_len += n;
		}
		OSSafeReleaseNULL(chosen);
	}

	IORegistryEntry * dtRoot = IORegistryEntry::fromPath("/", gIODTPlane);
	if (dtRoot != NULL) {
		OSObject * serialObj = dtRoot->getProperty("serial-number");
		OSData * serialData = OSDynamicCast(OSData, serialObj);
		OSString * serialStr = OSDynamicCast(OSString, serialObj);
		if (serialData != NULL && serialData->getLength() > 0 && seed_len < sizeof(seed)) {
			size_t n = serialData->getLength();
			if (n > sizeof(seed) - seed_len) {
				n = sizeof(seed) - seed_len;
			}
			memcpy(seed + seed_len, serialData->getBytesNoCopy(), n);
			seed_len += n;
		} else if (serialStr != NULL && serialStr->getLength() > 0 && seed_len < sizeof(seed)) {
			size_t n = serialStr->getLength();
			if (n > sizeof(seed) - seed_len) {
				n = sizeof(seed) - seed_len;
			}
			memcpy(seed + seed_len, serialStr->getCStringNoCopy(), n);
			seed_len += n;
		}
		OSSafeReleaseNULL(dtRoot);
	}

	if (seed_len == 0) {
		seed_len = sizeof(kFallbackSeed) - 1;
		memcpy(seed, kFallbackSeed, seed_len);
		IOLog("MiniAppleKeyStore: WARNING: DT unique-chip-id/serial-number unavailable; "
		    "falling back to static KEK seed\n");
	}

	aks_derive_kek(seed, seed_len, gAKSDeviceKEK);
	mini_aks_zero(seed, sizeof(seed));
	gAKSDeviceKEKReady = true;
}

static void
aksFillRandom(void * ctx __unused, uint8_t * buf, size_t len)
{
	read_random(buf, (unsigned int)len);
}

static const MiniAKSCallbacks gAKSCallbacks = {
	.fill_random = aksFillRandom,
};

static uint64_t
aksNowSec(void)
{
	clock_sec_t secs = 0;
	clock_usec_t usecs = 0;
	clock_get_system_microtime(&secs, &usecs);
	return (uint64_t)secs;
}

static bool
aksCallerIsKeybagd(void)
{
	char procname[32] = "";
	proc_selfname(procname, sizeof(procname));
	return strcmp(procname, "keybagd") == 0;
}

/*
 * Resolve a secret from user space (or from ACM when isACM != 0).
 * MUST be called WITHOUT holding gAKSLock so lock ordering stays strictly
 * gACMLock -> gAKSLock and never inverts.
 */
static IOReturn
aksResolveSecret(uint64_t userPtr, uint64_t userLen, bool isACM, uint32_t purpose,
    bool allowEmptyOnACMMiss, uint8_t * outBuf, size_t outCap, size_t * outLen)
{
	*outLen = 0;
	if (userLen == 0) {
		return kIOReturnSuccess;
	}
	if (userPtr == 0) {
		return kIOReturnBadArgument;
	}
	if (isACM) {
		if (userLen != 16) {
			return (IOReturn)kMiniAKSReturnBadArgument;
		}
		uint8_t handle[16];
		if (copyin((user_addr_t)userPtr, handle, sizeof(handle)) != 0) {
			return (IOReturn)kMiniAKSReturnBadArgument;
		}
		size_t sz = outCap;
		bool found = MiniAppleCredentialManagerLookupPassphrase(handle, purpose, outBuf, &sz);
		mini_aks_zero(handle, sizeof(handle));
		if (!found) {
			if (allowEmptyOnACMMiss) {
				*outLen = 0;
				return kIOReturnSuccess;
			}
			return (IOReturn)kMiniAKSReturnBadPassword;
		}
		*outLen = sz;
		return kIOReturnSuccess;
	}
	if (userLen > outCap) {
		return (IOReturn)kMiniAKSReturnBadArgument;
	}
	if (copyin((user_addr_t)userPtr, outBuf, (size_t)userLen) != 0) {
		return (IOReturn)kMiniAKSReturnBadArgument;
	}
	*outLen = (size_t)userLen;
	return kIOReturnSuccess;
}

static void
aksPublishState(IOService * provider, bool firstUnlock = false)
{
	if (provider == NULL) {
		return;
	}
	if (firstUnlock) {
		provider->messageClients(kMiniAKSFirstUnlockEvent);
	}
	provider->messageClients(kMiniAKSLockStateEvent);
}

class AppleKeyStore : public IOService
{
	OSDeclareDefaultStructors(AppleKeyStore);

public:
	virtual bool start(IOService * provider) APPLE_KEXT_OVERRIDE;
};

OSDefineMetaClassAndStructors(AppleKeyStore, IOService);

bool
AppleKeyStore::start(IOService * provider)
{
	if (!IOService::start(provider)) {
		return false;
	}
	aksInitDeviceKEK();
	setProperty(kIOUserClientClassKey, "AppleKeyStoreUserClient");
	setName("AppleKeyStore");
	registerService();
	return true;
}

class AppleKeyStoreUserClient : public IOUserClient
{
	OSDeclareDefaultStructors(AppleKeyStoreUserClient);

	static IOReturn answer(IOExternalMethodArguments * args, const uint8_t * bytes, size_t length);
	static IOReturn readStructInput(IOExternalMethodArguments * args, uint8_t * dst, size_t cap, size_t * outLen);

public:
	virtual IOReturn clientClose(void) APPLE_KEXT_OVERRIDE;
	virtual IOReturn registerNotificationPort(mach_port_t port, UInt32 type, io_user_reference_t refCon) APPLE_KEXT_OVERRIDE;
	virtual IOReturn externalMethod(uint32_t selector, IOExternalMethodArguments * args,
	    IOExternalMethodDispatch * dispatch, OSObject * target, void * reference) APPLE_KEXT_OVERRIDE;
};

OSDefineMetaClassAndStructors(AppleKeyStoreUserClient, IOUserClient);

IOReturn
AppleKeyStoreUserClient::clientClose(void)
{
	if (!isInactive()) {
		terminate();
	}
	return kIOReturnSuccess;
}

IOReturn
AppleKeyStoreUserClient::registerNotificationPort(mach_port_t port, UInt32 type __unused, io_user_reference_t refCon __unused)
{
	if (port != MACH_PORT_NULL) {
		releaseNotificationPort(port);
	}
	return kIOReturnSuccess;
}

/*
 * kAKSWrapKey and kAKSUnwrapKey (Layer 4 software Keybag):
 *   - New keys are wrapped as HKw2: 8-byte header ('HKw2', class, flags, orig_len, ver=2)
 *     + RFC 3394 AES-128 Key Wrap ciphertext with a header-bound KEK derived from the
 *     device-unique KEK (ECID/serial from IODT, or deterministic fallback).
 *   - Legacy HKwr blobs remain supported on unwrap for backward compatibility.
 */

/* A structure answer; a big buffer on the other side arrives as a memory descriptor. */
IOReturn
AppleKeyStoreUserClient::answer(IOExternalMethodArguments * args, const uint8_t * bytes, size_t length)
{
	if (args->structureOutputDescriptor != NULL) {
		IOMemoryDescriptor * out = args->structureOutputDescriptor;
		IOReturn ret;

		if (out->getLength() < length) {
			return kIOReturnNoSpace;
		}
		ret = out->prepare();
		if (ret == kIOReturnSuccess) {
			size_t written = out->writeBytes(0, bytes, length);
			out->complete();
			if (written != length) {
				return kIOReturnIOError;
			}
			args->structureOutputDescriptorSize = (uint32_t) length;
		}
		return ret;
	}
	if (args->structureOutput == NULL || args->structureOutputSize < length) {
		return kIOReturnNoSpace;
	}
	memcpy(args->structureOutput, bytes, length);
	args->structureOutputSize = (uint32_t) length;
	return kIOReturnSuccess;
}

IOReturn
AppleKeyStoreUserClient::readStructInput(IOExternalMethodArguments * args,
    uint8_t * dst, size_t cap, size_t * outLen)
{
	*outLen = 0;
	if (args->structureInputDescriptor != NULL) {
		IOMemoryDescriptor * desc = args->structureInputDescriptor;
		size_t len = (size_t)desc->getLength();
		if (len == 0 || len > cap) {
			return (IOReturn)kMiniAKSReturnBadArgument;
		}
		IOReturn ret = desc->prepare();
		if (ret != kIOReturnSuccess) {
			return ret;
		}
		size_t actual = desc->readBytes(0, dst, len);
		desc->complete();
		if (actual != len) {
			return kIOReturnIOError;
		}
		*outLen = len;
		return kIOReturnSuccess;
	}
	if (args->structureInput == NULL || args->structureInputSize == 0 || args->structureInputSize > cap) {
		return (IOReturn)kMiniAKSReturnBadArgument;
	}
	memcpy(dst, args->structureInput, args->structureInputSize);
	*outLen = args->structureInputSize;
	return kIOReturnSuccess;
}

IOReturn
AppleKeyStoreUserClient::externalMethod(uint32_t selector, IOExternalMethodArguments * args,
    IOExternalMethodDispatch * dispatch __unused, OSObject * target __unused, void * reference __unused)
{
	if (gAKSLock == NULL || gAKSState == NULL || args == NULL) {
		return (IOReturn)kMiniAKSReturnError;
	}

	const uint64_t * in = args->scalarInput;
	uint64_t * out = args->scalarOutput;
	uint8_t der[256];

	switch (selector) {
	case kAKSOpenCheck:
	case kAKSAssertHold:
	case kAKSAssertDrop:
	case kAKSAssertPromote:
	case kAKSAssertConsume:
	case kAKSPrewarm:
		return kIOReturnSuccess;

	case kAKSCreateBag: {
		if (args->scalarOutputCount < 1) {
			return (IOReturn)kMiniAKSReturnBadArgument;
		}
		uint8_t secret[kMiniAKSMaxSecretLen];
		size_t secretLen = 0;
		if (args->scalarInputCount >= 4 && in[2] != 0 && in[3] != 0) {
			IOReturn sret = aksResolveSecret(in[2], in[3], false, 0, false, secret, sizeof(secret), &secretLen);
			if (sret != kIOReturnSuccess) {
				mini_aks_zero(secret, sizeof(secret));
				return sret;
			}
		}
		int32_t handle = -1;
		IOLockLock(gAKSLock);
		int32_t rc = mini_aks_create_bag(gAKSState, secret, secretLen, &gAKSCallbacks, NULL, &handle);
		IOLockUnlock(gAKSLock);
		mini_aks_zero(secret, sizeof(secret));
		if (rc == kMiniAKSReturnSuccess) {
			out[0] = (uint64_t)(int64_t)handle;
			args->scalarOutputCount = 1;
		}
		return (IOReturn)rc;
	}

	case kAKSSaveBag: {
		int32_t handle = args->scalarInputCount >= 1 ? (int32_t)in[0] : 0;
		uint8_t blob[kMiniAKSBagBlobSize];
		size_t blobLen = sizeof(blob);
		IOLockLock(gAKSLock);
		int32_t rc = mini_aks_save_bag(gAKSState, handle, blob, &blobLen);
		IOLockUnlock(gAKSLock);
		if (rc != kMiniAKSReturnSuccess) {
			return (IOReturn)rc;
		}
		IOReturn ret = answer(args, blob, blobLen);
		mini_aks_zero(blob, sizeof(blob));
		return ret;
	}

	case kAKSUnloadBag: {
		int32_t handle = args->scalarInputCount >= 1 ? (int32_t)in[0] : 0;
		IOLockLock(gAKSLock);
		int32_t rc = mini_aks_unload_bag(gAKSState, handle);
		IOLockUnlock(gAKSLock);
		return (IOReturn)rc;
	}

	case kAKSSetSystem: {
		if (args->scalarInputCount < 2) {
			return (IOReturn)kMiniAKSReturnBadArgument;
		}
		int32_t srcHandle = (int32_t)in[0];
		int32_t targetUid = (int32_t)in[1];
		uint64_t secPtr = args->scalarInputCount >= 4 ? in[2] : 0;
		uint64_t secLen = args->scalarInputCount >= 4 ? in[3] : 0;
		bool isACM = args->scalarInputCount >= 5 && in[4] != 0;
		uint8_t secret[kMiniAKSMaxSecretLen];
		size_t secretLen = 0;
		if (secPtr != 0 && secLen != 0) {
			IOReturn sret = aksResolveSecret(secPtr, secLen, isACM, UINT32_MAX, false,
			    secret, sizeof(secret), &secretLen);
			if (sret != kIOReturnSuccess) {
				mini_aks_zero(secret, sizeof(secret));
				return sret;
			}
		}
		bool changed = false;
		IOLockLock(gAKSLock);
		int32_t rc = mini_aks_set_system(gAKSState, srcHandle, targetUid, secret, secretLen, &changed);
		IOLockUnlock(gAKSLock);
		mini_aks_zero(secret, sizeof(secret));
		if (rc == kMiniAKSReturnSuccess && changed) {
			aksPublishState(getProvider());
		}
		return (IOReturn)rc;
	}

	case kAKSLoadBag: {
		if (args->scalarOutputCount < 1) {
			return (IOReturn)kMiniAKSReturnBadArgument;
		}
		uint8_t blob[512];
		size_t blobLen = 0;
		IOReturn rret = readStructInput(args, blob, sizeof(blob), &blobLen);
		if (rret != kIOReturnSuccess) {
			return rret;
		}
		int32_t handle = -1;
		IOLockLock(gAKSLock);
		int32_t rc = mini_aks_load_bag(gAKSState, blob, blobLen, &handle);
		IOLockUnlock(gAKSLock);
		mini_aks_zero(blob, sizeof(blob));
		if (rc == kMiniAKSReturnSuccess) {
			out[0] = (uint64_t)(int64_t)handle;
			args->scalarOutputCount = 1;
		}
		return (IOReturn)rc;
	}

	case kAKSGetLockState: {
		if (args->scalarOutputCount < 1) {
			return (IOReturn)kMiniAKSReturnBadArgument;
		}
		int32_t handle = args->scalarInputCount >= 1 ? (int32_t)in[0] : 0;
		uint64_t now = aksNowSec();
		IOLockLock(gAKSLock);
		MiniAKSBag * bag = mini_aks_get_bag(gAKSState, handle);
		uint32_t flags = bag != NULL ? mini_aks_compute_state_flags(bag, now) : 0;
		IOLockUnlock(gAKSLock);
		if (bag == NULL) {
			return (IOReturn)kMiniAKSReturnNotFound;
		}
		out[0] = flags;
		args->scalarOutputCount = 1;
		return kIOReturnSuccess;
	}

	case kAKSLockDevice:
	case kAKSLockDeviceNow: {
		int32_t handle = args->scalarInputCount >= 1 ? (int32_t)in[0] : 0;
		bool changed = false;
		IOLockLock(gAKSLock);
		int32_t rc = mini_aks_lock_device(gAKSState, handle, selector == kAKSLockDeviceNow, aksNowSec(), &changed);
		uint32_t state = mini_aks_compute_lock_state(&gAKSState->bags[0], aksNowSec());
		IOLockUnlock(gAKSLock);
		IOLog("MiniAppleKeyStore: lock selector=0x%x handle=%d rc=0x%x state=%u changed=%d\n",
		    selector, handle, (unsigned int)rc, state, changed);
		if (rc == kMiniAKSReturnSuccess && changed && handle == 0) {
			aksPublishState(getProvider());
		}
		return (IOReturn)rc;
	}

	case kAKSUnlockDevice:
	case kAKSUnlockBag: {
		int32_t handle = args->scalarInputCount >= 1 ? (int32_t)in[0] : 0;
		uint64_t secPtr = args->scalarInputCount >= 3 ? in[1] : 0;
		uint64_t secLen = args->scalarInputCount >= 3 ? in[2] : 0;
		bool isACM = args->scalarInputCount >= 4 && in[3] != 0;
		bool allowEmpty = !MiniAppleKeyStoreHasPasscode();
		uint8_t secret[kMiniAKSMaxSecretLen];
		size_t secretLen = 0;
		IOReturn sret = aksResolveSecret(secPtr, secLen, isACM, 0, allowEmpty,
		    secret, sizeof(secret), &secretLen);
		if (sret != kIOReturnSuccess) {
			mini_aks_zero(secret, sizeof(secret));
			return sret;
		}
		bool changed = false;
		IOLockLock(gAKSLock);
		bool firstUnlock = !gAKSState->bags[0].unlocked_since_boot;
		int32_t rc = mini_aks_unlock_device(gAKSState, handle, secret, secretLen, aksNowSec(), &changed);
		IOLockUnlock(gAKSLock);
		mini_aks_zero(secret, sizeof(secret));
		if (rc == kMiniAKSReturnSuccess && changed && handle == 0) {
			aksPublishState(getProvider(), firstUnlock);
		}
		return (IOReturn)rc;
	}

	case kAKSGetSystem: {
		bool isKeybagd = aksCallerIsKeybagd();
		int32_t handle = 0;
		IOLockLock(gAKSLock);
		int32_t rc = mini_aks_get_system(gAKSState, isKeybagd, &handle);
		IOLockUnlock(gAKSLock);
		if (rc == kMiniAKSReturnSuccess && args->scalarOutputCount >= 1) {
			out[0] = (uint64_t)(int64_t)handle;
			args->scalarOutputCount = 1;
		}
		return (IOReturn)rc;
	}

	case kAKSChangeSecretOpts: {
		if (args->scalarInputCount < 7 || args->scalarOutputCount < 1) {
			return (IOReturn)kMiniAKSReturnBadArgument;
		}
		int32_t handle = (int32_t)in[0];
		uint64_t oldPtr = in[3];
		uint64_t oldLen = in[4];
		uint64_t newPtr = in[5];
		uint64_t newLen = in[6];
		uint32_t opts = args->scalarInputCount >= 12 ? (uint32_t)in[11] : 0;
		bool oldIsACM = (opts & 0x04u) != 0;
		bool newIsACM = (opts & 0x04u) != 0;

		uint8_t oldSecret[kMiniAKSMaxSecretLen];
		uint8_t newSecret[kMiniAKSMaxSecretLen];
		size_t oldSecretLen = 0;
		size_t newSecretLen = 0;

		bool allowOldEmpty = !MiniAppleKeyStoreHasPasscode();
		IOReturn sret = aksResolveSecret(oldPtr, oldLen, oldIsACM, 0, allowOldEmpty,
		    oldSecret, sizeof(oldSecret), &oldSecretLen);
		if (sret != kIOReturnSuccess) {
			mini_aks_zero(oldSecret, sizeof(oldSecret));
			return sret;
		}
		sret = aksResolveSecret(newPtr, newLen, newIsACM,
		    UINT32_MAX, false,
		    newSecret, sizeof(newSecret), &newSecretLen);
		if (sret != kIOReturnSuccess) {
			mini_aks_zero(oldSecret, sizeof(oldSecret));
			mini_aks_zero(newSecret, sizeof(newSecret));
			return sret;
		}

		int32_t tempHandle = -1;
		IOLockLock(gAKSLock);
		int32_t rc = mini_aks_change_secret(gAKSState, handle,
		    oldSecret, oldSecretLen, newSecret, newSecretLen,
		    aksNowSec(), &gAKSCallbacks, NULL, &tempHandle);
		IOLockUnlock(gAKSLock);
		mini_aks_zero(oldSecret, sizeof(oldSecret));
		mini_aks_zero(newSecret, sizeof(newSecret));
		if (rc == kMiniAKSReturnSuccess) {
			out[0] = (uint64_t)(int64_t)tempHandle;
			args->scalarOutputCount = 1;
		}
		return (IOReturn)rc;
	}

	case kAKSChangeSecretEpilogue:
		return kIOReturnSuccess;

	case kAKSVerifyPasswordOpts: {
		if (args->scalarInputCount < 5) {
			return (IOReturn)kMiniAKSReturnBadArgument;
		}
		int32_t handle = (int32_t)in[0];
		uint64_t packedPtr = in[2];
		uint64_t packedLen = in[3];
		bool isACM = in[4] != 0;
		if (packedPtr == 0 || packedLen < 8 || packedLen > 1024) {
			return (IOReturn)kMiniAKSReturnBadArgument;
		}
		uint8_t packed[1024];
		if (copyin((user_addr_t)packedPtr, packed, (size_t)packedLen) != 0) {
			return (IOReturn)kMiniAKSReturnBadArgument;
		}
		const uint8_t * itemPtr = NULL;
		size_t itemLen = 0;
		const uint8_t * acmPtr = NULL;
		size_t acmLen = 0;
		if (!mini_aks_unpack_verify_buf(packed, (size_t)packedLen, &itemPtr, &itemLen, &acmPtr, &acmLen)) {
			mini_aks_zero(packed, sizeof(packed));
			return (IOReturn)kMiniAKSReturnBadArgument;
		}
		uint8_t stashHandle[16];
		if (acmLen != 0 && acmLen != sizeof(stashHandle)) {
			mini_aks_zero(packed, sizeof(packed));
			return (IOReturn)kMiniAKSReturnBadArgument;
		}
		bool hasStashHandle = !isACM && acmPtr != NULL && acmLen == sizeof(stashHandle);
		if (hasStashHandle) {
			memcpy(stashHandle, acmPtr, sizeof(stashHandle));
		}
		uint8_t secret[kMiniAKSMaxSecretLen];
		size_t secretLen = 0;
		if (isACM) {
			if (itemLen != sizeof(stashHandle)) {
				mini_aks_zero(packed, sizeof(packed));
				return (IOReturn)kMiniAKSReturnBadArgument;
			}
			size_t sz = sizeof(secret);
			bool found = MiniAppleCredentialManagerLookupPassphrase(itemPtr, 0, secret, &sz);
			mini_aks_zero(packed, sizeof(packed));
			if (!found) {
				if (!MiniAppleKeyStoreHasPasscode()) {
					secretLen = 0;
				} else {
					return (IOReturn)kMiniAKSReturnBadPassword;
				}
			} else {
				secretLen = sz;
			}
		} else {
			if (itemLen > sizeof(secret)) {
				mini_aks_zero(packed, sizeof(packed));
				return (IOReturn)kMiniAKSReturnBadArgument;
			}
			if (itemLen > 0) {
				memcpy(secret, itemPtr, itemLen);
			}
			secretLen = itemLen;
			mini_aks_zero(packed, sizeof(packed));
		}
		IOLockLock(gAKSLock);
		int32_t rc = mini_aks_verify_password(gAKSState, handle, secret, secretLen, aksNowSec());
		IOLockUnlock(gAKSLock);
		if (rc == kMiniAKSReturnSuccess && hasStashHandle &&
		    !MiniAppleCredentialManagerStashPassphrase(stashHandle, 0, secret, secretLen)) {
			rc = kMiniAKSReturnBadArgument;
		}
		mini_aks_zero(stashHandle, sizeof(stashHandle));
		mini_aks_zero(secret, sizeof(secret));
		return (IOReturn)rc;
	}

	case kAKSGeneration: {
		int32_t handle = args->scalarInputCount >= 1 ? (int32_t)in[0] : 0;
		IOLockLock(gAKSLock);
		MiniAKSBag * bag = mini_aks_get_bag(gAKSState, handle);
		uint32_t gen = bag != NULL ? bag->generation : 0;
		IOLockUnlock(gAKSLock);
		if (args->scalarOutputCount >= 1) {
			out[0] = gen;
			args->scalarOutputCount = 1;
		}
		return kIOReturnSuccess;
	}

	case kAKSGetDeviceState:
	case kAKSGetExtendedState:
	case kAKSGetInternalState: {
		int32_t handle = args->scalarInputCount >= 1 ? (int32_t)in[0] : 0;
		uint64_t now = aksNowSec();
		size_t dlen = 0;
		IOLockLock(gAKSLock);
		MiniAKSBag * bag = mini_aks_get_bag(gAKSState, handle);
		if (bag != NULL) {
			dlen = mini_aks_encode_device_state(bag, now, der, sizeof(der));
		}
		IOLockUnlock(gAKSLock);
		if (dlen == 0) {
			return (IOReturn)kMiniAKSReturnNotFound;
		}
		return answer(args, der, dlen);
	}

	case kAKSMementoGetState: {
		if (args->scalarInputCount != 1 || args->scalarOutputCount != 0) {
			return kIOReturnBadArgument;
		}
		size_t dlen = mini_aks_encode_memento_state(der, sizeof(der));
		if (dlen == 0) {
			return kIOReturnError;
		}
		return answer(args, der, dlen);
	}

	case kAKSRemotePeerGetState:
		args->scalarOutputCount = 0;
		return kIOReturnNotReady;

	case kAKSBakGet:
		if (args->scalarInputCount != 2 || args->scalarOutputCount != 0 ||
		    (in[0] != 1 && in[0] != 2)) {
			return kIOReturnBadArgument;
		}
		args->scalarOutputCount = 0;
		args->structureOutputSize = 0;
		return kIOReturnUnsupported;

	case kAKSSetConfiguration: {
		if (args->scalarInputCount < 3) {
			return (IOReturn)kMiniAKSReturnBadArgument;
		}
		int32_t handle = (int32_t)in[0];
		uint64_t derPtr = in[1];
		uint64_t derLen = in[2];
		if (derPtr == 0 || derLen == 0 || derLen > sizeof(der)) {
			return (IOReturn)kMiniAKSReturnBadArgument;
		}
		if (copyin((user_addr_t)derPtr, der, (size_t)derLen) != 0) {
			return (IOReturn)kMiniAKSReturnBadArgument;
		}
		IOLockLock(gAKSLock);
		MiniAKSBag * bag = mini_aks_get_bag(gAKSState, handle);
		bool ok = bag != NULL && mini_aks_apply_config_der(bag, der, (size_t)derLen);
		IOLockUnlock(gAKSLock);
		return ok ? kIOReturnSuccess : (IOReturn)kMiniAKSReturnBadArgument;
	}

	case kAKSGetConfiguration: {
		int32_t handle = args->scalarInputCount >= 1 ? (int32_t)in[0] : 0;
		size_t dlen = 0;
		IOLockLock(gAKSLock);
		MiniAKSBag * bag = mini_aks_get_bag(gAKSState, handle);
		if (bag != NULL) {
			dlen = mini_aks_encode_configuration(bag, der, sizeof(der));
		}
		IOLockUnlock(gAKSLock);
		if (dlen == 0) {
			return (IOReturn)kMiniAKSReturnNotFound;
		}
		return answer(args, der, dlen);
	}

	case kAKSGetBagUUID: {
		int32_t handle = args->scalarInputCount >= 1 ? (int32_t)in[0] : 0;
		uint8_t bagUUID[16];
		IOLockLock(gAKSLock);
		MiniAKSBag * bag = mini_aks_get_bag(gAKSState, handle);
		if (bag != NULL) {
			memcpy(bagUUID, bag->uuid, sizeof(bagUUID));
		}
		IOLockUnlock(gAKSLock);
		if (bag == NULL) {
			return (IOReturn)kMiniAKSReturnNotFound;
		}
		return answer(args, bagUUID, sizeof(bagUUID));
	}

	case kAKSNotifyStateSet:
		IOLockLock(gAKSLock);
		gAKSState->notify_state_set = true;
		IOLockUnlock(gAKSLock);
		return kIOReturnSuccess;

	case kAKSRefKey: {
		if (args->scalarInputCount != 1 || !in || in[0] != 0 || !gRefLock || !MiniAKSRef::isKeychainService()) {
			return kIOReturnUnsupported;
		}
		uint8_t input[768], output[320], root[32];
		size_t length = 0;
		MiniAKSRef::Writer reply = {output, sizeof(output), 0};
		MiniAKSRef::Request request = {};
		IOReturn result = readStructInput(args, input, sizeof(input), &length);
		if (!result) {
			result = request.parse({input, length});
		}
		if (!result) {
			IOLockLock(gRefLock);
			IOLockLock(gAKSLock);
			bool available = gAKSState->sys_loaded && gAKSState->bags[0].unlocked_since_boot;
			IOLockUnlock(gAKSLock);
			if (!available) {
				result = kMiniAKSReturnNoPermission;
			} else if (MiniAKSRef::loadKey(root, request.create)) {
				result = kIOReturnIOError;
			} else {
				IOLockLock(gAKSLock);
				result = gAKSState->bags[0].unlocked_since_boot ?
				    MiniAKSRef::process(request, root, gAKSCallbacks, MiniAKSRef::cryptCTR, reply) : kMiniAKSReturnNoPermission;
				IOLockUnlock(gAKSLock);
			}
			IOLockUnlock(gRefLock);
		}
		if (!result && reply.used) {
			result = answer(args, output, reply.used);
		} else {
			args->structureOutputSize = 0;
			args->structureOutputDescriptorSize = 0;
		}
		mini_aks_zero(root, sizeof(root));
		mini_aks_zero(input, sizeof(input));
		mini_aks_zero(output, sizeof(output));
		return result;
	}

	case kAKSWrapKey: {
		uint8_t wrapped[AKS_HKW2_MAX_BLOB_LEN];
		size_t length = args->structureInputSize;
		size_t wrapped_len = 0;

		if (args->structureInput == NULL || length == 0 || length > AKS_HKW_MAX_KEY_LEN ||
		    args->scalarInputCount < 2) {
			return kIOReturnBadArgument;
		}
		aksInitDeviceKEK();
		if (aks_hkw2_wrap(gAKSDeviceKEK, (uint8_t)args->scalarInput[1],
		    (const uint8_t *)args->structureInput, length, wrapped, &wrapped_len) != 0) {
			mini_aks_zero(wrapped, sizeof(wrapped));
			return kIOReturnError;
		}
		if (args->scalarOutputCount >= 1) {
			out[0] = args->scalarInput[1];
			args->scalarOutputCount = 1;
		}
		IOReturn ret = answer(args, wrapped, wrapped_len);
		mini_aks_zero(wrapped, sizeof(wrapped));
		return ret;
	}

	case kAKSUnwrapKey: {
		uint8_t key[AKS_HKW_MAX_KEY_LEN];
		const uint8_t * wrapped = (const uint8_t *)args->structureInput;
		size_t length = args->structureInputSize;
		size_t key_len = 0;

		if (wrapped == NULL || length < 4) {
			return kIOReturnBadArgument;
		}
		if (memcmp(wrapped, kAKSWrapMarkV2, sizeof(kAKSWrapMarkV2)) == 0) {
			aksInitDeviceKEK();
			if (aks_hkw2_unwrap(gAKSDeviceKEK, wrapped, length, NULL, key, &key_len) != 0) {
				mini_aks_zero(key, sizeof(key));
				return kIOReturnError;
			}
			IOReturn ret = answer(args, key, key_len);
			mini_aks_zero(key, sizeof(key));
			return ret;
		}
		if (memcmp(wrapped, kAKSWrapMarkLegacy, sizeof(kAKSWrapMarkLegacy)) == 0) {
			if (aks_legacy_hkwr_unwrap(wrapped, length, key, &key_len) != 0) {
				mini_aks_zero(key, sizeof(key));
				return kIOReturnBadArgument;
			}
			IOReturn ret = answer(args, key, key_len);
			mini_aks_zero(key, sizeof(key));
			return ret;
		}
		return kIOReturnBadArgument;
	}

	case kAKSNotifyStateIsSet:
		if (args->scalarOutputCount < 1) {
			return (IOReturn)kMiniAKSReturnBadArgument;
		}
		IOLockLock(gAKSLock);
		out[0] = gAKSState->notify_state_set ? 1 : 0;
		IOLockUnlock(gAKSLock);
		args->scalarOutputCount = 1;
		return kIOReturnSuccess;

	default:
		break;
	}

	if (selector < 256 && !(gAKSLogged[selector / 64] & (1ULL << (selector % 64)))) {
		char procname[32] = "?";

		gAKSLogged[selector / 64] |= 1ULL << (selector % 64);
		proc_selfname(procname, sizeof(procname));
		IOLog("MiniAppleKeyStore: %s[%d] selector 0x%x not implemented (scalars %u in, %u out; structure %u in, %u out)\n",
		    procname, proc_selfpid(), selector, args->scalarInputCount, args->scalarOutputCount, args->structureInputSize,
		    args->structureOutputSize);
	}
	return kIOReturnUnsupported;
}

/* * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * */

bool
MiniAppleKeyStoreHasPasscode(void)
{
	if (gAKSLock == NULL || gAKSState == NULL) {
		return false;
	}
	IOLockLock(gAKSLock);
	bool has = gAKSState->bags[0].has_passcode;
	IOLockUnlock(gAKSLock);
	return has;
}

bool
MiniAppleKeyStoreVerifyPasscode(const uint8_t * secret, size_t len)
{
	if (gAKSLock == NULL || gAKSState == NULL) {
		return len == 0;
	}
	IOLockLock(gAKSLock);
	bool ok = mini_aks_check_bag_secret(&gAKSState->bags[0], secret, len);
	IOLockUnlock(gAKSLock);
	return ok;
}

void
MiniAppleKeyStoreStart(void)
{
	if (gAKSLock == NULL) {
		gAKSLock = IOLockAlloc();
	}
	if (gRefLock == NULL) {
		gRefLock = IOLockAlloc();
	}
	if (gAKSState == NULL) {
		gAKSState = (MiniAKSState *)IOMallocData(sizeof(MiniAKSState));
		if (gAKSState != NULL) {
			mini_aks_init(gAKSState);
		}
	}
	if (gAKSLock == NULL || gAKSState == NULL) {
		IOLog("MiniAppleKeyStore: failed to allocate state\n");
		return;
	}

	/* user space looks for it by class, and by the path IOService:/IOResources/AppleKeyStore */
	IOService * resources = IOService::getResourceService();
	AppleKeyStore * store = OSTypeAlloc(AppleKeyStore);

	if (resources == NULL || store == NULL || !store->init() || !store->attach(resources)) {
		OSSafeReleaseNULL(store);
		IOLog("MiniAppleKeyStore: cannot create the service\n");
		return;
	}
	if (!store->start(resources)) {
		store->detach(resources);
	}
	store->release();
}
