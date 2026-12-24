/* A minimal "AppleSMC" service for a platform with no System Management Controller.
 *
 * iOS daemons take the AppleSMC service for granted: batteryintelligenced reads its
 * key table through the user client and crashes building a dictionary when the
 * lookup misses (IOServiceGetMatchingService(IOServiceMatching("AppleSMC")) returns
 * 0, its smcKeys property stays nil, and @{@"smcData": nil} is an
 * NSInvalidArgumentException -- 37 useraborts in one boot of
 * kernel-12377-say16-ubo15). IOServiceMatching is a class match, so the service
 * class below is named AppleSMC. Its user client answers every key query with
 * kSMCKeyNotFound: an empty but valid key table. Callers that handle a missing
 * SMC key then see the same result as on hardware whose SMC lacks that key.
 *
 * The status byte lives at offset 0x28 of the 0xA8-byte SMCParamStruct this
 * protocol uses; 0x84 is kSMCKeyNotFound. Method selectors follow AppleSMCFamily's
 * user client: 0 is the open handshake, 1 is close, 2 is the struct call that
 * carries every key op (read, write, index, info -- all answered "not found").
 */

#include <IOKit/IOLib.h>
#include <IOKit/IOService.h>
#include <IOKit/IOUserClient.h>
#include <IOKit/IOKitKeys.h>
#include <IOKit/IOPlatformExpert.h>
#include <libkern/OSByteOrder.h>

#define ANN_SMC_STRUCT_SIZE     0xA8
#define ANN_SMC_STATUS_OFF      0x28
#define ANN_SMC_SUCCESS         0x00
#define ANN_SMC_KEY_NOTFOUND    0x84
#define ANN_SMC_OP_READ_KEY     5u
#define ANN_SMC_OP_GET_KEY_INFO 9u
#define ANN_SMC_ATTR_READ       0x80u

#define ANN_SMC_FOURCC(a, b, c, d) \
	(((uint32_t)(uint8_t)(a) << 24) | ((uint32_t)(uint8_t)(b) << 16) | \
	 ((uint32_t)(uint8_t)(c) << 8) | (uint32_t)(uint8_t)(d))

/* Same layout as bsd/sys/annibale_input.h (not includable from iokit/Kernel). */
struct annibale_smc_battery_state {
	uint32_t size;
	int32_t  percent_hundredths;
	int32_t  voltage_uv;
	int32_t  current_ua;
	int32_t  temperature_hundredths;
	int32_t  present, external, status;
	int32_t  charge_uah, full_uah, design_uah, cycles;
	int32_t  usb_type;
	int32_t  usb_voltage_uv, usb_current_ua;
};

struct AnnSmcVersion {
	uint8_t  major;
	uint8_t  minor;
	uint8_t  build;
	uint8_t  reserved;
	uint16_t release;
};

struct AnnSmcPLimitData {
	uint16_t version;
	uint16_t length;
	uint32_t cpuPLimit;
	uint32_t gpuPLimit;
	uint32_t memPLimit;
};

struct AnnSmcKeyInfoData {
	uint32_t dataSize;
	uint32_t dataType;
	uint8_t  dataAttributes;
};

struct AnnSmcParamStruct {
	uint32_t         key;
	AnnSmcVersion    vers;
	AnnSmcPLimitData pLimitData;
	AnnSmcKeyInfoData keyInfo;
	uint8_t          result;
	uint8_t          status;
	uint8_t          data8;
	uint32_t         data32;
	uint8_t          bytes[120];
};

static_assert(sizeof(AnnSmcParamStruct) == ANN_SMC_STRUCT_SIZE, "SMCParamStruct size");
static_assert(offsetof(AnnSmcParamStruct, keyInfo.dataSize) == 0x1C, "SMCParamStruct keyInfo offset");
static_assert(offsetof(AnnSmcParamStruct, result) == ANN_SMC_STATUS_OFF, "SMCParamStruct result offset");
static_assert(offsetof(AnnSmcParamStruct, data8) == 0x2A, "SMCParamStruct data8 offset");
static_assert(offsetof(AnnSmcParamStruct, bytes) == 0x30, "SMCParamStruct bytes offset");

extern "C" bool annibale_platform_is_waffle(void);
extern "C" bool annibale_battery_get_snapshot(void * out, unsigned size);

static uint16_t
ann_smc_clamp_u16(int64_t val)
{
	if (val < 0) {
		return 0u;
	}
	if (val > 65535) {
		return 65535u;
	}
	return (uint16_t)val;
}

static int16_t
ann_smc_clamp_s16(int64_t val)
{
	if (val < -32768) {
		return -32768;
	}
	if (val > 32767) {
		return 32767;
	}
	return (int16_t)val;
}

static inline void
ann_smc_put_u16_le(uint8_t * dst, uint16_t v)
{
	dst[0] = (uint8_t)(v & 0xffu);
	dst[1] = (uint8_t)((v >> 8) & 0xffu);
}

static inline int
ann_smc_printable(uint8_t c)
{
	return (c >= 0x20u && c <= 0x7eu) ? (int)c : '?';
}

#define ANN_SMC_WAFFLE_MFG_DATE       0x582fu /* SBS 1.1: 2024-01-15 */
#define ANN_SMC_WAFFLE_FIRST_USE_DATE 0x5841u /* SBS 1.1: 2024-02-01 */
#define ANN_SMC_WAFFLE_SERIAL         "OP12WAFFLE01"
#define ANN_SMC_WAFFLE_SERIAL_LEN     12u

static bool
ann_smc_key_meta(uint32_t key, uint32_t * sizeOut, uint32_t * typeOut)
{
	const uint32_t t_ui16 = ANN_SMC_FOURCC('u', 'i', '1', '6');
	const uint32_t t_si16 = ANN_SMC_FOURCC('s', 'i', '1', '6');
	const uint32_t t_hex  = ANN_SMC_FOURCC('h', 'e', 'x', '_');
	const uint32_t t_flag = ANN_SMC_FOURCC('f', 'l', 'a', 'g');
	const uint32_t t_ch8s = ANN_SMC_FOURCC('c', 'h', '8', '*');

	switch (key) {
	case ANN_SMC_FOURCC('B', '0', 'C', 'T'):
	case ANN_SMC_FOURCC('B', '0', 'F', 'C'):
	case ANN_SMC_FOURCC('B', '0', 'D', 'C'):
	case ANN_SMC_FOURCC('B', '0', 'R', 'M'):
	case ANN_SMC_FOURCC('B', '0', 'A', 'V'):
	case ANN_SMC_FOURCC('B', '0', 'S', 't'):
	case ANN_SMC_FOURCC('B', '0', 'P', 'S'):
	case ANN_SMC_FOURCC('B', 'R', 'S', 'C'):
	case ANN_SMC_FOURCC('B', 'N', 'C', 'C'):
	case ANN_SMC_FOURCC('B', 'M', 'A', 'X'):
	case ANN_SMC_FOURCC('B', '0', 'T', 'E'):
	case ANN_SMC_FOURCC('B', '0', 'T', 'F'):
	case ANN_SMC_FOURCC('B', '0', 'M', 'D'):
	case ANN_SMC_FOURCC('B', '0', 'F', 'U'):
	case ANN_SMC_FOURCC('B', '0', 'H', 'S'):
	case ANN_SMC_FOURCC('B', '0', 'H', 'D'):
	case ANN_SMC_FOURCC('B', '0', 'L', 'I'):
	case ANN_SMC_FOURCC('D', '0', 'I', 'R'):
		*sizeOut = 2u;
		*typeOut = t_ui16;
		return true;
	case ANN_SMC_FOURCC('B', '0', 'A', 'C'):
	case ANN_SMC_FOURCC('B', '0', 'A', 'm'):
		*sizeOut = 2u;
		*typeOut = t_si16;
		return true;
	case ANN_SMC_FOURCC('B', '0', 'S', 'N'):
		*sizeOut = ANN_SMC_WAFFLE_SERIAL_LEN;
		*typeOut = t_ch8s;
		return true;
	case ANN_SMC_FOURCC('B', 'B', 'A', 'D'):
		*sizeOut = 1u;
		*typeOut = t_flag;
		return true;
	case ANN_SMC_FOURCC('C', 'H', '0', 'C'):
	case ANN_SMC_FOURCC('C', 'H', '0', 'I'):
	case ANN_SMC_FOURCC('C', 'H', '0', 'B'):
		*sizeOut = 1u;
		*typeOut = t_hex;
		return true;
	default:
		return false;
	}
}

static bool
ann_smc_waffle_handle(AnnSmcParamStruct * out)
{
	uint32_t dataSize = 0, dataType = 0;

	if (out->data8 != ANN_SMC_OP_GET_KEY_INFO && out->data8 != ANN_SMC_OP_READ_KEY) {
		return false;
	}
	if (!ann_smc_key_meta(out->key, &dataSize, &dataType)) {
		uint32_t key = out->key;
		uint8_t k0 = (uint8_t)((key >> 24) & 0xffu);
		if (k0 == 'B' || k0 == 'C') {
			static uint32_t unknownLogged;
			if (__atomic_load_n(&unknownLogged, __ATOMIC_RELAXED) < 16u &&
			    __atomic_fetch_add(&unknownLogged, 1u, __ATOMIC_RELAXED) < 16u) {
				IOLog("AppleSMC: waffle unknown key '%c%c%c%c' (%#x) op=%u\n",
				    ann_smc_printable((uint8_t)((key >> 24) & 0xffu)),
				    ann_smc_printable((uint8_t)((key >> 16) & 0xffu)),
				    ann_smc_printable((uint8_t)((key >> 8) & 0xffu)),
				    ann_smc_printable((uint8_t)(key & 0xffu)),
				    key, (unsigned)out->data8);
			}
		}
		return false;
	}

	out->keyInfo.dataSize = dataSize;
	out->keyInfo.dataType = dataType;
	out->keyInfo.dataAttributes = ANN_SMC_ATTR_READ;

	if (out->data8 == ANN_SMC_OP_GET_KEY_INFO) {
		out->result = ANN_SMC_SUCCESS;
		out->status = 0u;
		return true;
	}

	struct annibale_smc_battery_state snap = {};
	bool have = annibale_battery_get_snapshot(&snap, sizeof(snap));
	int32_t soc = 50;
	uint16_t designMah = 5400u;
	uint16_t fullMah = 5400u;
	uint16_t rmMah = 2700u;
	uint16_t voltageMv = 3850u;
	int16_t currentMa = 0;
	uint16_t cycles = 1u;
	uint16_t present = 1u;
	uint16_t usbMa = 0u;
	uint16_t battStatus = 0x00c0u; /* INITIALIZED | DISCHARGING */

	if (have) {
		soc = (snap.percent_hundredths + 50) / 100;
		if (soc < 0) {
			soc = 0;
		} else if (soc > 100) {
			soc = 100;
		}
		if (snap.design_uah > 0) {
			designMah = ann_smc_clamp_u16(snap.design_uah / 1000);
		}
		if (snap.full_uah > 0) {
			fullMah = ann_smc_clamp_u16(snap.full_uah / 1000);
		} else {
			fullMah = designMah;
		}
		if (snap.charge_uah > 0) {
			rmMah = ann_smc_clamp_u16(snap.charge_uah / 1000);
		} else {
			rmMah = ann_smc_clamp_u16(((int64_t)fullMah * soc) / 100);
		}
		if (snap.voltage_uv > 0) {
			voltageMv = ann_smc_clamp_u16(snap.voltage_uv / 1000);
		}
		currentMa = ann_smc_clamp_s16(snap.current_ua / 1000);
		if (snap.cycles > 0) {
			cycles = ann_smc_clamp_u16(snap.cycles);
		}
		present = snap.present != 0 ? 1u : 0u;
		if (snap.external != 0 && snap.usb_current_ua > 0) {
			usbMa = ann_smc_clamp_u16(snap.usb_current_ua / 1000);
		}
		battStatus = 0x0080u; /* INITIALIZED */
		if (snap.status != 1) {
			battStatus |= 0x0040u; /* DISCHARGING */
		}
		if (snap.status == 4) {
			battStatus |= 0x0020u; /* FULLY_CHARGED */
		}
	}

	uint16_t healthPct = 100u;
	if (designMah > 0u && fullMah > 0u) {
		uint64_t pct = ((uint64_t)fullMah * 100ULL + (uint64_t)(designMah / 2u)) / (uint64_t)designMah;
		if (pct < 1ULL) {
			pct = 1ULL;
		} else if (pct > 100ULL) {
			pct = 100ULL;
		}
		healthPct = (uint16_t)pct;
	}

	bzero(out->bytes, sizeof(out->bytes));
	switch (out->key) {
	case ANN_SMC_FOURCC('B', '0', 'C', 'T'):
		ann_smc_put_u16_le(out->bytes, cycles);
		break;
	case ANN_SMC_FOURCC('B', '0', 'F', 'C'):
	case ANN_SMC_FOURCC('B', 'N', 'C', 'C'):
	case ANN_SMC_FOURCC('B', 'M', 'A', 'X'):
		ann_smc_put_u16_le(out->bytes, fullMah);
		break;
	case ANN_SMC_FOURCC('B', '0', 'D', 'C'):
		ann_smc_put_u16_le(out->bytes, designMah);
		break;
	case ANN_SMC_FOURCC('B', '0', 'R', 'M'):
		ann_smc_put_u16_le(out->bytes, rmMah);
		break;
	case ANN_SMC_FOURCC('B', '0', 'A', 'V'):
		ann_smc_put_u16_le(out->bytes, voltageMv);
		break;
	case ANN_SMC_FOURCC('B', '0', 'A', 'C'):
	case ANN_SMC_FOURCC('B', '0', 'A', 'm'):
		ann_smc_put_u16_le(out->bytes, (uint16_t)currentMa);
		break;
	case ANN_SMC_FOURCC('B', '0', 'S', 't'):
		ann_smc_put_u16_le(out->bytes, battStatus);
		break;
	case ANN_SMC_FOURCC('B', '0', 'P', 'S'):
		ann_smc_put_u16_le(out->bytes, present);
		break;
	case ANN_SMC_FOURCC('B', 'R', 'S', 'C'):
		ann_smc_put_u16_le(out->bytes, (uint16_t)soc);
		break;
	case ANN_SMC_FOURCC('B', '0', 'T', 'E'):
	case ANN_SMC_FOURCC('B', '0', 'T', 'F'):
		ann_smc_put_u16_le(out->bytes, 0xffffu);
		break;
	case ANN_SMC_FOURCC('B', '0', 'M', 'D'):
		ann_smc_put_u16_le(out->bytes, ANN_SMC_WAFFLE_MFG_DATE);
		break;
	case ANN_SMC_FOURCC('B', '0', 'F', 'U'):
		ann_smc_put_u16_le(out->bytes, ANN_SMC_WAFFLE_FIRST_USE_DATE);
		break;
	case ANN_SMC_FOURCC('B', '0', 'S', 'N'):
		memcpy(out->bytes, ANN_SMC_WAFFLE_SERIAL, ANN_SMC_WAFFLE_SERIAL_LEN);
		break;
	case ANN_SMC_FOURCC('B', '0', 'H', 'S'):
	case ANN_SMC_FOURCC('B', '0', 'H', 'D'):
		ann_smc_put_u16_le(out->bytes, 0u);
		break;
	case ANN_SMC_FOURCC('B', 'B', 'A', 'D'):
		out->bytes[0] = 0u;
		break;
	case ANN_SMC_FOURCC('B', '0', 'L', 'I'):
		ann_smc_put_u16_le(out->bytes, healthPct);
		break;
	case ANN_SMC_FOURCC('D', '0', 'I', 'R'):
		ann_smc_put_u16_le(out->bytes, usbMa);
		break;
	case ANN_SMC_FOURCC('C', 'H', '0', 'C'):
	case ANN_SMC_FOURCC('C', 'H', '0', 'I'):
	case ANN_SMC_FOURCC('C', 'H', '0', 'B'):
		out->bytes[0] = 0u;
		break;
	default:
		return false;
	}
	out->result = ANN_SMC_SUCCESS;
	out->status = 0u;
	return true;
}

class AppleSMCUserClient : public IOUserClient
{
	OSDeclareDefaultStructors(AppleSMCUserClient);
public:
	virtual IOReturn externalMethod(uint32_t selector, IOExternalMethodArguments * args,
	    IOExternalMethodDispatch * dispatch, OSObject * target, void * reference) APPLE_KEXT_OVERRIDE;
};

OSDefineMetaClassAndStructors(AppleSMCUserClient, IOUserClient);

IOReturn
AppleSMCUserClient::externalMethod(uint32_t selector, IOExternalMethodArguments * args,
    IOExternalMethodDispatch * dispatch, OSObject * target, void * reference)
{
	(void)dispatch; (void)target; (void)reference;
	switch (selector) {
	case 0: /* kSMCUserClientOpen */
	case 1: /* kSMCUserClientClose */
		return kIOReturnSuccess;
	case 2: /* kSMCHandleYPCEvent: the 0xA8-byte SMCParamStruct call */
		if (args->structureInput == NULL || args->structureOutput == NULL ||
		    args->structureInputSize != ANN_SMC_STRUCT_SIZE ||
		    args->structureOutputSize < ANN_SMC_STRUCT_SIZE) {
			return kIOReturnBadArgument;
		}
		memcpy(args->structureOutput, args->structureInput, ANN_SMC_STRUCT_SIZE);
		if (annibale_platform_is_waffle()) {
			AnnSmcParamStruct * out = (AnnSmcParamStruct *)args->structureOutput;
			if (!ann_smc_waffle_handle(out)) {
				out->result = ANN_SMC_KEY_NOTFOUND;
			}
		} else {
			((uint8_t *)args->structureOutput)[ANN_SMC_STATUS_OFF] = ANN_SMC_KEY_NOTFOUND;
		}
		args->structureOutputSize = ANN_SMC_STRUCT_SIZE;
		return kIOReturnSuccess;
	default:
		return kIOReturnUnsupported;
	}
}

class AppleSMC : public IOService
{
	OSDeclareDefaultStructors(AppleSMC);
public:
	virtual bool start(IOService * provider) APPLE_KEXT_OVERRIDE;
};

OSDefineMetaClassAndStructors(AppleSMC, IOService);

bool
AppleSMC::start(IOService * provider)
{
	if (!IOService::start(provider)) {
		return false;
	}
	if (!setProperty(kIOUserClientClassKey, "AppleSMCUserClient")) {
		return false;
	}
	setName("AppleSMC");
	registerService(kIOServiceSynchronous);
	return true;
}

extern "C" bool AnnibaleSMCStart(void);

bool
AnnibaleSMCStart(void)
{
	IOPlatformExpert * provider = IOService::getPlatform();
	if (provider == NULL) {
		return false;
	}
	AppleSMC * smc = new AppleSMC;
	if (smc == NULL || !smc->init() || !smc->attach(provider) || !smc->start(provider)) {
		if (smc != NULL) {
			smc->release();
		}
		return false;
	}
	return true;
}
