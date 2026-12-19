/*
 * MiniAppleKeyStore: a stand-in for Apple's AppleKeyStore (the kernel side of the keybag,
 * which on real hardware talks to the Secure Enclave), as seen by MobileKeyBag.framework
 * and libaks.
 *
 * It describes one fixed situation: a device that has no passcode -- never locked, unlocked
 * since boot. No keys exist here. The keychain (securityd) gives every item a key of its own and
 * has it wrapped by the key of the item's protection class (kAKSWrapKey) before it stores it, and
 * unwrapped (kAKSUnwrapKey) to read the item: that is answered, so that the keychain works -- but
 * with nothing secret to wrap with, the "wrapping" is a reversible transformation and protects
 * nothing (and the keychain lives in /private/var, in memory, and is gone at the next start).
 * Requests that would need real keys or bags otherwise (creating or loading bags, keys kept in the
 * key store) are refused, logged once.
 *
 * The protocol was worked out from the user-space side of iOS 16.5: selectors, and the
 * DER-encoded answers ("SET of SEQUENCE { UTF8String key, INTEGER value }").
 */

#include <IOKit/IODeviceTreeSupport.h>
#include <IOKit/IOLib.h>
#include <IOKit/IOKitKeys.h>
#include <IOKit/IOService.h>
#include <IOKit/IOUserClient.h>
#include <IOKit/IOMemoryDescriptor.h>
#include <libkern/c++/OSData.h>
#include <libkern/c++/OSString.h>
#include <sys/systm.h>
#include <sys/proc.h>

#include "MiniDrivers.h"
#include "MiniAppleKeyStoreAESKW.inc"

enum {
	kAKSOpenCheck           = 0x00,
	kAKSGetLockState        = 0x07,         /* in: handle; out: state flags */
	kAKSLockDevice          = 0x08,
	kAKSUnlockDevice        = 0x09,
	kAKSWrapKey             = 0x0a,         /* in: handle, class; a key; out: the class, the key wrapped */
	kAKSUnwrapKey           = 0x0b,         /* in: handle, class; a wrapped key; out: the key */
	kAKSUnlockBag           = 0x0c,
	kAKSGetSystem           = 0x0e,         /* out: the handle of the system keybag */
	kAKSGetDeviceState      = 0x11,         /* in: handle; out: DER */
	kAKSGetBagUUID          = 0x17,         /* out: 16 bytes */
	kAKSAssertHold          = 0x1a,
	kAKSAssertDrop          = 0x1b,
	kAKSGetConfiguration    = 0x1f,         /* in: handle; out: DER (a big buffer, so out of line) */
	kAKSLockDeviceNow       = 0x20,
	kAKSGetExtendedState    = 0x23,         /* as kAKSGetDeviceState */
	kAKSGeneration          = 0x28,
	kAKSOperation           = 0x2b,         /* __aks_operation (SEP RefKey/SIK: honest unsupported) */
	kAKSRemotePeerGetState  = 0x39,         /* _aks_remote_peer_get_state (sharingd Watch unlock -> NotReady) */
	kAKSAssertPromote       = 0x64,
	kAKSAssertConsume       = 0x65,
	kAKSNotifyStateSet      = 0x66,         /* "the first-unlock notification has been posted" */
	kAKSNotifyStateIsSet    = 0x67,
	kAKSPrewarm             = 0x73,
	kAKSBakGet              = 0x87,         /* _aks_bak_get_{beacon,swizzler} (SEP cmd 0x56: honest unsupported) */
	kAKSMementoGetState     = 0x8b,         /* _aks_memento_get_state -> inactive memento DER */
	kAKSGetInternalState    = 0x8e,         /* _aks_get_internal_state (dasd) -> deviceState DER */
};

/* state flags: bit 1 no passcode, bit 2 unlocked since boot */
#define kAKSStateFlags          0x6
/* lock state: 0 unlocked, 1 locked, 2 locking, 3 disabled (no passcode) */
#define kAKSLockStateDisabled   3

static uint64_t gAKSLogged[4];          /* selectors already reported */
static bool     gAKSNotifyState;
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
	memset(seed, 0, sizeof(seed));
	gAKSDeviceKEKReady = true;
}

/* Append SEQUENCE { UTF8String key, INTEGER value } for a value below 128; returns the new length. */
static size_t
derPut(uint8_t * buf, size_t length, const char * key, uint8_t value)
{
	size_t keyLength = strlen(key);

	buf[length++] = 0x30;
	buf[length++] = (uint8_t) (keyLength + 5);
	buf[length++] = 0x0c;
	buf[length++] = (uint8_t) keyLength;
	memcpy(buf + length, key, keyLength);
	length += keyLength;
	buf[length++] = 0x02;
	buf[length++] = 0x01;
	buf[length++] = value;
	return length;
}

/* The answer to "device state": every field zero, except the two that say "no passcode, unlocked". */
static size_t
deviceState(uint8_t * buf)
{
	size_t length = 2;

	length = derPut(buf, length, "sb", 0);          /* backoff */
	length = derPut(buf, length, "sr", 0);
	length = derPut(buf, length, "ss", kAKSStateFlags);
	length = derPut(buf, length, "sas", 0);         /* assertion set */
	length = derPut(buf, length, "sfa", 0);         /* failed attempts */
	length = derPut(buf, length, "sgs", 0);         /* generation state */
	length = derPut(buf, length, "sls", kAKSLockStateDisabled);
	length = derPut(buf, length, "sgpe", 0);        /* grace period enabled */
	length = derPut(buf, length, "srcd", 0);        /* recovery countdown */
	length = derPut(buf, length, "lt", 0);          /* lock time (23G90 dasd internal state) */
	length = derPut(buf, length, "cxw", 0xff);      /* -1 in 1-byte signed DER INTEGER (no window) */
	buf[0] = 0x31;
	buf[1] = (uint8_t) (length - 2);
	return length;
}

static size_t
mementoState(uint8_t * buf)
{
	size_t length = 2;

	length = derPut(buf, length, "ses", 0);
	length = derPut(buf, length, "sfa", 0);
	length = derPut(buf, length, "mua", 0);
	length = derPut(buf, length, "ss", 0);
	buf[0] = 0x31;
	buf[1] = (uint8_t) (length - 2);
	return length;
}

static size_t
configuration(uint8_t * buf)
{
	size_t length = 2;

	length = derPut(buf, length, "bd", 0);          /* backoff delay */
	length = derPut(buf, length, "gp", 0);          /* grace period */
	length = derPut(buf, length, "mua", 10);        /* maximum unlock attempts */
	buf[0] = 0x31;
	buf[1] = (uint8_t) (length - 2);
	return length;
}

/* * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * */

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

/* keybagd asks to be told about keys to back up and bags to save; there never are any. */
IOReturn
AppleKeyStoreUserClient::registerNotificationPort(mach_port_t port, UInt32 type, io_user_reference_t refCon)
{
	releaseNotificationPort(port);
	return kIOReturnSuccess;
}

/*
 * kAKSWrapKey and kAKSUnwrapKey (Layer 4 software Keybag):
 *   - New keys are wrapped as HKw2: 8-byte header ('HKw2', class, flags, orig_len, ver=2)
 *     + RFC 3394 AES-128 Key Wrap ciphertext with a header-bound KEK derived from the
 *     device-unique KEK (ECID/serial from IODT, or deterministic fallback).
 *   - Legacy HKwr blobs remain supported on unwrap for backward compatibility.
 *   - Hardware SEP-only operations (kAKSOperation, kAKSBakGet, kAKSRemotePeerGetState)
 *     remain honestly unsupported / not-ready.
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
			out->writeBytes(0, bytes, length);
			out->complete();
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
AppleKeyStoreUserClient::externalMethod(uint32_t selector, IOExternalMethodArguments * args,
    IOExternalMethodDispatch * dispatch, OSObject * target, void * reference)
{
	static const uint8_t bagUUID[16] = { 0x61, 0x6e, 0x6e, 0x69, 0x62, 0x61, 0x6c, 0x65, 0x00, 0x6b, 0x65, 0x79, 0x62, 0x61, 0x67, 0x01 };
	uint8_t der[128];
	uint64_t * out = args->scalarOutput;

	switch (selector) {
	case kAKSOpenCheck:
	case kAKSLockDevice:
	case kAKSLockDeviceNow:
	case kAKSUnlockDevice:
	case kAKSUnlockBag:
	case kAKSAssertHold:
	case kAKSAssertDrop:
	case kAKSAssertPromote:
	case kAKSAssertConsume:
	case kAKSPrewarm:
		return kIOReturnSuccess;

	case kAKSGetLockState:
		if (args->scalarOutputCount < 1) {
			return kIOReturnBadArgument;
		}
		out[0] = kAKSStateFlags;
		args->scalarOutputCount = 1;
		return kIOReturnSuccess;

	case kAKSGetSystem:
	case kAKSGeneration:
		if (args->scalarOutputCount >= 1) {
			out[0] = 0;
			args->scalarOutputCount = 1;
		}
		return kIOReturnSuccess;

	case kAKSGetDeviceState:
	case kAKSGetExtendedState:
	case kAKSGetInternalState:
		return answer(args, der, deviceState(der));

	case kAKSMementoGetState:
		if (args->scalarInputCount != 1 || args->scalarOutputCount != 0) {
			return kIOReturnBadArgument;
		}
		return answer(args, der, mementoState(der));

	case kAKSRemotePeerGetState:
		args->scalarOutputCount = 0;
		return kIOReturnNotReady;

	case kAKSOperation:
		args->scalarOutputCount = 0;
		return kIOReturnUnsupported;

	case kAKSBakGet:
		if (args->scalarInputCount != 2 || args->scalarOutputCount != 0 ||
		    (args->scalarInput[0] != 1 && args->scalarInput[0] != 2)) {
			return kIOReturnBadArgument;
		}
		args->scalarOutputCount = 0;
		args->structureOutputSize = 0;
		return kIOReturnUnsupported;

	case kAKSGetConfiguration:
		return answer(args, der, configuration(der));

	case kAKSGetBagUUID:
		return answer(args, bagUUID, sizeof(bagUUID));

	case kAKSNotifyStateSet:
		gAKSNotifyState = true;
		return kIOReturnSuccess;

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
			return kIOReturnError;
		}
		if (args->scalarOutputCount >= 1) {
			out[0] = args->scalarInput[1];
			args->scalarOutputCount = 1;
		}
		return answer(args, wrapped, wrapped_len);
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
				memset(key, 0, sizeof(key));
				return kIOReturnError;
			}
			IOReturn ret = answer(args, key, key_len);
			memset(key, 0, sizeof(key));
			return ret;
		}
		if (memcmp(wrapped, kAKSWrapMarkLegacy, sizeof(kAKSWrapMarkLegacy)) == 0) {
			if (aks_legacy_hkwr_unwrap(wrapped, length, key, &key_len) != 0) {
				memset(key, 0, sizeof(key));
				return kIOReturnBadArgument;
			}
			IOReturn ret = answer(args, key, key_len);
			memset(key, 0, sizeof(key));
			return ret;
		}
		return kIOReturnBadArgument;
	}

	case kAKSNotifyStateIsSet:
		if (args->scalarOutputCount < 1) {
			return kIOReturnBadArgument;
		}
		out[0] = gAKSNotifyState;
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

void
MiniAppleKeyStoreStart(void)
{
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
