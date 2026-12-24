/*
 * Minimal AppleSPUHIDDevice provider for the virtual orientation / 6-axis motion service.
 *
 * The iOS userland IOHIDEventSystem creates virtual HID services, but those
 * services only have a HID event-system ID. CLSPUHIDDriverInterface resolves
 * that ID through IORegistryEntryIDMatching and then asks
 * IOCreatePlugInInterfaceForService for AppleSPULib. This provider supplies
 * that IOService and the user-client channel; it does not try to implement a
 * hardware SPU.
 *
 * Adapted for OnePlus 12 (waffle) & K90 (annibale):
 *  - Sets the proxy driver's registry entry ID via protected IORegistryEntry::reserved
 *    with runtime layout verification against getRegistryEntryID() (zero extra XNU
 *    core patches required).
 *  - Starts automatically at boot on waffle (and lazily on ANNIBALE_SENSORS_SET_SPU_ID
 *    on any platform) without altering K90 boot defaults.
 *  - Zero floating-point arithmetic and zero 128-bit division.
 */
#include <IOKit/IOService.h>
#include <IOKit/IOUserClient.h>
#include <IOKit/IOBufferMemoryDescriptor.h>
#include <IOKit/IOMemoryDescriptor.h>
#include <IOKit/IOLib.h>
#include <IOKit/IOLocks.h>
#include <IOKit/IOKitKeys.h>
#include <IOKit/IOPlatformExpert.h>
#include <kern/clock.h>
#include <mach/mach_time.h>
#include <sys/errno.h>
#include <libkern/c++/OSDictionary.h>
#include <libkern/c++/OSNumber.h>
#include <libkern/c++/OSString.h>
#include <libkern/c++/OSSymbol.h>

extern "C" uint64_t gAnnibaleSPUVirtualID;
extern "C" bool AnnibaleSPUStart(void);
extern "C" bool annibale_platform_is_waffle(void);

class AnnibaleSPUHIDNode;
class AppleSPUHIDDevice;

uint64_t gAnnibaleSPUVirtualID;
static IOLock *gAnnibaleSPULock;
static bool gAnnibaleSPUStarting;
static AppleSPUHIDDevice *gAnnibaleSPU;
static AnnibaleSPUHIDNode *gAnnibaleSPUProxies[16];
static IOService *gAnnibaleSPUProxyParents[16];
static uint32_t gAnnibaleSPUProxyCount;
static uint32_t gAnnibaleSPUOpenCount;
static const UInt32 kAnnibaleSPUFastPathType = 2;
static const UInt32 kAnnibaleSPUFastPathLegacyType = 'HIDF';

static IOLock *
getSPULock(void)
{
	IOLock *lock = __atomic_load_n(&gAnnibaleSPULock, __ATOMIC_ACQUIRE);
	if (lock != nullptr) {
		return lock;
	}
	IOLock *fresh = IOLockAlloc();
	if (fresh == nullptr) {
		return nullptr;
	}
	IOLock *expected = nullptr;
	if (__atomic_compare_exchange_n(&gAnnibaleSPULock, &expected, fresh, false,
	    __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
		return fresh;
	}
	IOLockFree(fresh);
	return expected;
}

static void updateOpenCountProperty(uint32_t openCount);

static inline bool
isFastPathClientType(UInt32 type)
{
	return type == kAnnibaleSPUFastPathType || type == kAnnibaleSPUFastPathLegacyType;
}

static void
setNumberProperty(IOService *service, const char *key, uint64_t value)
{
	OSNumber *number = OSNumber::withNumber(value, 32);
	if (number != nullptr) {
		service->setProperty(key, number);
		number->release();
	}
}

class AppleSPUHIDDeviceUserClient : public IOUserClient
{
	OSDeclareDefaultStructors(AppleSPUHIDDeviceUserClient);

	IOBufferMemoryDescriptor *fQueue;
	UInt32 fClientType;
	uint32_t fCountedOpen;

public:
	bool initWithTask(task_t owningTask, void *securityID, UInt32 type, OSDictionary *properties) APPLE_KEXT_OVERRIDE;
	void free(void) APPLE_KEXT_OVERRIDE;
	IOReturn clientClose(void) APPLE_KEXT_OVERRIDE;
	IOService *getService(void) APPLE_KEXT_OVERRIDE;
	IOReturn clientMemoryForType(UInt32 type, IOOptionBits *options,
	    IOMemoryDescriptor **memory) APPLE_KEXT_OVERRIDE;
	IOReturn externalMethod(uint32_t selector, IOExternalMethodArguments *arguments,
	    IOExternalMethodDispatch *dispatch, OSObject *target, void *reference) APPLE_KEXT_OVERRIDE;
	IOReturn fastPathCall(uint32_t selector, IOExternalMethodArguments *arguments);
	void noteOpenCounted(void);
	void releaseOpenCounted(void);
};

OSDefineMetaClassAndStructors(AppleSPUHIDDeviceUserClient, IOUserClient);

/* IOHIDFamily owns these classes on a stock kernel. Its device driver,
 * CoreMotion and the FastPath probe check the "IOHIDDevice" and
 * "IOHIDEventService" class identities before opening the plug-ins. */
class IOHIDEventService : public IOService
{
	OSDeclareDefaultStructors(IOHIDEventService);
};

OSDefineMetaClassAndStructors(IOHIDEventService, IOService);

class IOHIDDevice : public IOHIDEventService
{
	OSDeclareDefaultStructors(IOHIDDevice);
};

OSDefineMetaClassAndStructors(IOHIDDevice, IOHIDEventService);

bool
AppleSPUHIDDeviceUserClient::initWithTask(task_t owningTask, void *securityID, UInt32 type, OSDictionary *properties)
{
	if (type != 'ashd' && !isFastPathClientType(type)) {
		return false;
	}
	if (!IOUserClient::initWithTask(owningTask, securityID, type, properties)) {
		return false;
	}
	fClientType = type;
	if (isFastPathClientType(type)) {
		setNumberProperty(this, "UsagePercent", 100);
		setNumberProperty(this, "QueueSize", 0x4000);
	}
	fQueue = IOBufferMemoryDescriptor::withOptions(
	    kIOMemoryKernelUserShared | kIODirectionInOut, 0x4000);
	if (fQueue != nullptr) {
		memset(fQueue->getBytesNoCopy(), 0, 0x4000);
		if (type == 'ashd') {
			uint8_t *bytes = (uint8_t *)fQueue->getBytesNoCopy();
			/* SPUDataQueue header the AppleSPULib attach path expects. */
			*(uint32_t *)(bytes + 0x00) = 0x4000 - 0xC0;
			*(uint32_t *)(bytes + 0x04) = 0x00070006;
		}
	}
	return fQueue != nullptr;
}

void
AppleSPUHIDDeviceUserClient::noteOpenCounted(void)
{
	if (__atomic_exchange_n(&fCountedOpen, 1u, __ATOMIC_ACQ_REL) == 0u) {
		uint32_t count = __atomic_fetch_add(&gAnnibaleSPUOpenCount, 1u, __ATOMIC_RELAXED) + 1u;
		updateOpenCountProperty(count);
	}
}

void
AppleSPUHIDDeviceUserClient::releaseOpenCounted(void)
{
	if (__atomic_exchange_n(&fCountedOpen, 0u, __ATOMIC_ACQ_REL) != 0u) {
		uint32_t count = __atomic_fetch_sub(&gAnnibaleSPUOpenCount, 1u, __ATOMIC_RELAXED) - 1u;
		updateOpenCountProperty(count);
	}
}

void
AppleSPUHIDDeviceUserClient::free(void)
{
	releaseOpenCounted();
	if (fQueue != nullptr) {
		fQueue->release();
		fQueue = nullptr;
	}
	IOUserClient::free();
}

IOReturn
AppleSPUHIDDeviceUserClient::clientClose(void)
{
	releaseOpenCounted();
	terminate();
	return kIOReturnSuccess;
}

IOService *
AppleSPUHIDDeviceUserClient::getService(void)
{
	if (isFastPathClientType(fClientType)) {
		return this;
	}
	return IOUserClient::getService();
}

IOReturn
AppleSPUHIDDeviceUserClient::clientMemoryForType(UInt32 type, IOOptionBits *options,
    IOMemoryDescriptor **memory)
{
	if (type != 0 || fQueue == nullptr || memory == nullptr) {
		return kIOReturnUnsupported;
	}
	fQueue->retain();
	*memory = fQueue;
	if (options != nullptr) {
		*options = 0;
	}
	return kIOReturnSuccess;
}

IOReturn
AppleSPUHIDDeviceUserClient::externalMethod(uint32_t selector, IOExternalMethodArguments *arguments,
    IOExternalMethodDispatch *dispatch, OSObject *target, void *reference)
{
	(void)dispatch;
	(void)target;
	(void)reference;
	if (arguments == nullptr) {
		return kIOReturnUnsupported;
	}
	if (isFastPathClientType(fClientType)) {
		return fastPathCall(selector, arguments);
	}
	if (selector > 6) {
		return kIOReturnUnsupported;
	}
	arguments->scalarOutputCount = 0;
	if ((selector == 0 || selector == 6) && arguments->structureOutput != nullptr) {
		uint32_t output_size = arguments->structureOutputSize;
		memset(arguments->structureOutput, 0, output_size);
		arguments->structureOutputSize = output_size;
	} else {
		arguments->structureOutputSize = 0;
	}
	arguments->structureOutputDescriptorSize = 0;
	return kIOReturnSuccess;
}

class AnnibaleSPUHIDNode : public IOHIDDevice
{
	OSDeclareDefaultStructors(AnnibaleSPUHIDNode);

	IOLock *fEventLock;
	uint8_t fEvent[256];
	uint32_t fEventLength;

public:
	bool start(IOService *provider) APPLE_KEXT_OVERRIDE;
	void free(void) APPLE_KEXT_OVERRIDE;
	IOReturn newUserClient(task_t owningTask, void *securityID, UInt32 type,
	    OSDictionary *properties, IOUserClient **handler) APPLE_KEXT_OVERRIDE;
	void storeEvent(const void *data, uint32_t length);
	uint32_t takeEvent(void *destination, uint32_t capacity);
	bool setVirtualRegistryID(uint64_t id);
};

OSDefineMetaClassAndStructors(AnnibaleSPUHIDNode, IOHIDDevice);

bool
AnnibaleSPUHIDNode::setVirtualRegistryID(uint64_t id)
{
	if (IORegistryEntry::reserved == nullptr || id == 0) {
		return false;
	}
	uint64_t currentID = getRegistryEntryID();
	if (currentID == 0) {
		return false;
	}
	if (currentID == id) {
		return true;
	}
	/* XNU IORegistryEntry::ExpansionData holds { IORecursiveLock *fLock; uint64_t fRegistryEntryID; ... }.
	 * Explicitly qualify IORegistryEntry::reserved (shadowed by IOService::reserved) and probe ONLY slot 1
	 * (fRegistryEntryID) without touching slot 0 (fLock) or slot 2. Verify slots[1] == currentID before
	 * updating and confirm getRegistryEntryID() == id afterwards. */
	uint64_t *slots = reinterpret_cast<uint64_t *>(IORegistryEntry::reserved);
	if (slots[1] != currentID) {
		return false;
	}
	slots[1] = id;
	if (getRegistryEntryID() == id) {
		return true;
	}
	slots[1] = currentID;
	return false;
}

IOReturn
AppleSPUHIDDeviceUserClient::fastPathCall(uint32_t selector, IOExternalMethodArguments *arguments)
{
	uint32_t scalar_output_capacity = arguments->scalarOutputCount;
	uint32_t structure_output_size = arguments->structureOutputSize;
	arguments->scalarOutputCount = 0;
	arguments->structureOutputSize = 0;
	switch (selector) {
	case 0: {
		/* Open: the FastPath class passes the map policy as an input struct. */
		if (arguments->structureOutput != nullptr) {
			memset(arguments->structureOutput, 0, structure_output_size);
			arguments->structureOutputSize = structure_output_size;
		}
		return kIOReturnSuccess;
	}
	case 1:
		/* Scalar request used by the FastPath client to report its state. */
		if (arguments->scalarOutput != nullptr && scalar_output_capacity > 0) {
			arguments->scalarOutput[0] = 0;
			arguments->scalarOutputCount = 1;
		}
		return kIOReturnSuccess;
	case 2: {
		/* CopyEvent: the event length and serialized IOHIDEvent go into the
		 * shared buffer the client mapped as memory type 0. */
		AnnibaleSPUHIDNode *node = OSDynamicCast(AnnibaleSPUHIDNode, getProvider());
		uint8_t *bytes = fQueue != nullptr ? (uint8_t *)fQueue->getBytesNoCopy() : nullptr;
		if (node == nullptr || bytes == nullptr) {
			return kIOReturnNotReady;
		}
		uint32_t copied = node->takeEvent(bytes + 4, 0x4000 - 4);
		*(uint32_t *)bytes = copied;
		return kIOReturnSuccess;
	}
	default:
		return kIOReturnUnsupported;
	}
}

class AppleSPUHIDDevice : public AnnibaleSPUHIDNode
{
	OSDeclareDefaultStructors(AppleSPUHIDDevice);

public:
	bool start(IOService *provider) APPLE_KEXT_OVERRIDE;
};

OSDefineMetaClassAndStructors(AppleSPUHIDDevice, AnnibaleSPUHIDNode);

class AppleSPUHIDDriver : public AnnibaleSPUHIDNode
{
	OSDeclareDefaultStructors(AppleSPUHIDDriver);
};

OSDefineMetaClassAndStructors(AppleSPUHIDDriver, AnnibaleSPUHIDNode);

class AppleSPUHIDService : public AnnibaleSPUHIDNode
{
	OSDeclareDefaultStructors(AppleSPUHIDService);
};

OSDefineMetaClassAndStructors(AppleSPUHIDService, AnnibaleSPUHIDNode);

class AppleSPUTimesync : public IOService
{
	OSDeclareDefaultStructors(AppleSPUTimesync);

public:
	using IOService::copyProperty;
	bool start(IOService *provider) APPLE_KEXT_OVERRIDE;
	OSObject *copyProperty(const char *aKey) const APPLE_KEXT_OVERRIDE;
	OSObject *copyProperty(const OSSymbol *aKey) const APPLE_KEXT_OVERRIDE;
	OSObject *copyProperty(const OSString *aKey) const APPLE_KEXT_OVERRIDE;
};

OSDefineMetaClassAndStructors(AppleSPUTimesync, IOService);

class AppleSPU : public IOService
{
	OSDeclareDefaultStructors(AppleSPU);

public:
	bool start(IOService *provider) APPLE_KEXT_OVERRIDE;
};

OSDefineMetaClassAndStructors(AppleSPU, IOService);

/*
 * SpringBoardFoundation -[SBWakeLogger _lock_wakeDidBegin:] queries
 * IORegistryEntryCreateCFProperty(AppleSPUTimesync, CFSTR("timesync")) and
 * passes all four 64-bit numeric keys ("ap", "ap-cont", "spu", "calendar")
 * directly to CFNumberGetValue without NULL checks.
 */
static OSDictionary *
buildTimesyncDict(void)
{
	OSDictionary *timesync = OSDictionary::withCapacity(4);
	if (timesync == nullptr) {
		return nullptr;
	}
	uint64_t apNow = mach_absolute_time();
	uint64_t apContNow = mach_continuous_time();
	clock_sec_t secs = 0;
	clock_nsec_t nsecs = 0;
	clock_get_calendar_nanotime(&secs, &nsecs);
	uint64_t calendarNs = (uint64_t)secs * 1000000000ULL + (uint64_t)nsecs;

	OSNumber *ap = OSNumber::withNumber((unsigned long long)apNow, 64);
	OSNumber *apCont = OSNumber::withNumber((unsigned long long)apContNow, 64);
	OSNumber *spu = OSNumber::withNumber((unsigned long long)apNow, 64);
	OSNumber *calendar = OSNumber::withNumber((unsigned long long)calendarNs, 64);

	bool ok = (ap != nullptr && apCont != nullptr && spu != nullptr && calendar != nullptr &&
	    timesync->setObject("ap", ap) &&
	    timesync->setObject("ap-cont", apCont) &&
	    timesync->setObject("spu", spu) &&
	    timesync->setObject("calendar", calendar));

	OSSafeReleaseNULL(ap);
	OSSafeReleaseNULL(apCont);
	OSSafeReleaseNULL(spu);
	OSSafeReleaseNULL(calendar);

	if (!ok) {
		timesync->release();
		return nullptr;
	}
	return timesync;
}

bool
AppleSPUTimesync::start(IOService *provider)
{
	if (!IOService::start(provider)) {
		return false;
	}
	OSDictionary *timesync = buildTimesyncDict();
	if (timesync != nullptr) {
		setProperty("timesync", timesync);
		timesync->release();
	}
	registerService(kIOServiceSynchronous);
	return true;
}

OSObject *
AppleSPUTimesync::copyProperty(const char *aKey) const
{
	if (aKey != nullptr && strcmp(aKey, "timesync") == 0) {
		OSDictionary *timesync = buildTimesyncDict();
		if (timesync != nullptr) {
			return timesync;
		}
	}
	return IOService::copyProperty(aKey);
}

OSObject *
AppleSPUTimesync::copyProperty(const OSSymbol *aKey) const
{
	if (aKey != nullptr && aKey->isEqualTo("timesync")) {
		OSDictionary *timesync = buildTimesyncDict();
		if (timesync != nullptr) {
			return timesync;
		}
	}
	return IOService::copyProperty(aKey);
}

OSObject *
AppleSPUTimesync::copyProperty(const OSString *aKey) const
{
	if (aKey != nullptr && aKey->isEqualTo("timesync")) {
		OSDictionary *timesync = buildTimesyncDict();
		if (timesync != nullptr) {
			return timesync;
		}
	}
	return IOService::copyProperty(aKey);
}

bool
AppleSPU::start(IOService *provider)
{
	if (!IOService::start(provider)) {
		return false;
	}
	setNumberProperty(this, "slaveAlignment", 0x40);
	registerService(kIOServiceSynchronous);
	return true;
}

static void
setSPUProviderProperties(IOService *service)
{
	service->setProperty("Built-In", kOSBooleanTrue);
	service->setProperty("Transport", "SPU");
	/* The Waffle root anchors the virtual service/driver chain; only the
	 * endpoints receive events. Do not invite plugin opens on the root. */
	if (annibale_platform_is_waffle() && OSDynamicCast(AppleSPUHIDDevice, service) != nullptr)
		return;
	service->setProperty("HIDServiceSupport", kOSBooleanTrue);
	setNumberProperty(service, "UsagePercent", 100);
	setNumberProperty(service, "QueueSize", 0x4000);
	setNumberProperty(service, "PrimaryUsagePage", 0x20);
	setNumberProperty(service, "PrimaryUsage", 0x8a);
	service->setProperty("IOUserClientClass", "AppleSPUHIDDeviceUserClient");

	OSDictionary *plugins = OSDictionary::withCapacity(3);
	/* The bundle executable is a small shim that loads the cache image. */
	OSString *path = OSString::withCString("/annibale/lib/AppleSPULib.plugin");
	OSString *hidpath = OSString::withCString(
	    "/System/Library/Extensions/IOHIDFamily.kext/PlugIns/IOHIDLib.plugin");
	if (plugins != nullptr && path != nullptr && hidpath != nullptr) {
		plugins->setObject("3BC5CC87-845E-48AB-A9C2-9436001BA68A", path);
		plugins->setObject("7ACF5332-1A35-4893-87CB-BA64E1887FAE", path);
		plugins->setObject("0B842ADD-C395-4352-95F6-6585EB515623", hidpath);
		service->setProperty("IOCFPlugInTypes", plugins);
	}
	if (path != nullptr) path->release();
	if (hidpath != nullptr) hidpath->release();
	if (plugins != nullptr) plugins->release();
}

bool
AnnibaleSPUHIDNode::start(IOService *provider)
{
	if (fEventLock == nullptr) {
		fEventLock = IOLockAlloc();
	}
	if (fEventLock == nullptr) {
		return false;
	}
	setSPUProviderProperties(this);
	return IOService::start(provider);
}

void
AnnibaleSPUHIDNode::free(void)
{
	if (fEventLock != nullptr) {
		IOLockFree(fEventLock);
		fEventLock = nullptr;
	}
	IOService::free();
}

void
AnnibaleSPUHIDNode::storeEvent(const void *data, uint32_t length)
{
	if (fEventLock == nullptr || data == nullptr || length == 0) {
		return;
	}
	if (length > sizeof(fEvent)) {
		length = sizeof(fEvent);
	}
	IOLockLock(fEventLock);
	memcpy(fEvent, data, length);
	fEventLength = length;
	IOLockUnlock(fEventLock);
}

uint32_t
AnnibaleSPUHIDNode::takeEvent(void *destination, uint32_t capacity)
{
	uint32_t length = 0;
	if (fEventLock == nullptr || destination == nullptr) {
		return 0;
	}
	IOLockLock(fEventLock);
	length = fEventLength;
	if (length > capacity) {
		length = capacity;
	}
	if (length > 0) {
		memcpy(destination, fEvent, length);
	}
	fEventLength = 0;
	IOLockUnlock(fEventLock);
	return length;
}

bool
AppleSPUHIDDevice::start(IOService *provider)
{
	setName("AppleSPUHIDDevice");
	if (!AnnibaleSPUHIDNode::start(provider)) {
		return false;
	}
	registerService(kIOServiceSynchronous);
	/* Publish the plugin table again after the registry name and ID are set:
	 * existing IOKit clients can populate their service cache before start(). */
	setSPUProviderProperties(this);
	return true;
}

static void
updateOpenCountProperty(uint32_t openCount)
{
	IOLock *lock = getSPULock();
	if (lock == nullptr) {
		return;
	}
	AppleSPUHIDDevice *root = nullptr;
	IOLockLock(lock);
	if (gAnnibaleSPU != nullptr) {
		root = gAnnibaleSPU;
		root->retain();
	}
	IOLockUnlock(lock);
	if (root != nullptr) {
		setNumberProperty(root, "AnnibaleOpenCount", openCount);
		root->release();
	}
}

IOReturn
AnnibaleSPUHIDNode::newUserClient(task_t owningTask, void *securityID, UInt32 type,
    OSDictionary *properties, IOUserClient **handler)
{
	if (handler == nullptr || (type != 'ashd' && !isFastPathClientType(type))) {
		return kIOReturnUnsupported;
	}
	AppleSPUHIDDeviceUserClient *client = OSTypeAlloc(AppleSPUHIDDeviceUserClient);
	if (client == nullptr || !client->initWithTask(owningTask, securityID, type, properties) ||
	    !client->attach(this)) {
		OSSafeReleaseNULL(client);
		return kIOReturnError;
	}
	if (!client->start(this)) {
		client->detach(this);
		OSSafeReleaseNULL(client);
		return kIOReturnError;
	}
	client->noteOpenCounted();
	*handler = client;
	return kIOReturnSuccess;
}

static bool
createVirtualServiceChain(uint64_t value)
{
	if (value == 0) {
		return false;
	}
	IOLock *lock = getSPULock();
	if (lock == nullptr) {
		return false;
	}
	AppleSPUHIDDevice *root = nullptr;
	IOLockLock(lock);
	if (gAnnibaleSPU == nullptr) {
		IOLockUnlock(lock);
		return false;
	}
	for (uint32_t i = 0; i < gAnnibaleSPUProxyCount; i++) {
		if (gAnnibaleSPUProxies[i] != nullptr &&
		    gAnnibaleSPUProxies[i]->getRegistryEntryID() == value) {
			gAnnibaleSPUVirtualID = value;
			IOLockUnlock(lock);
			return true;
		}
	}
	if (gAnnibaleSPUProxyCount >= sizeof(gAnnibaleSPUProxies) / sizeof(gAnnibaleSPUProxies[0])) {
		IOLockUnlock(lock);
		return false;
	}
	root = gAnnibaleSPU;
	root->retain();
	IOLockUnlock(lock);

	AppleSPUHIDService *service = OSTypeAlloc(AppleSPUHIDService);
	AppleSPUHIDDriver *driver = OSTypeAlloc(AppleSPUHIDDriver);
	if (driver == nullptr || service == nullptr) {
		OSSafeReleaseNULL(driver);
		OSSafeReleaseNULL(service);
		root->release();
		return false;
	}
	if (!driver->init() || !service->init()) {
		OSSafeReleaseNULL(service);
		OSSafeReleaseNULL(driver);
		root->release();
		return false;
	}
	service->setName("AppleSPUHIDService");
	service->setProperty("Built-In", kOSBooleanTrue);
	service->setProperty("Transport", "SPU");
	driver->setName("AppleSPUHIDDriver");
	driver->setProperty("Built-In", kOSBooleanTrue);
	driver->setProperty("Transport", "SPU");
	setNumberProperty(driver, "PrimaryUsagePage", 0x20);
	setNumberProperty(driver, "PrimaryUsage", 0x8a);

	bool serviceAttached = service->attach(root);
	bool serviceStarted = serviceAttached && service->start(root);
	bool driverAttached = serviceStarted && driver->attach(service);
	bool driverStarted = driverAttached && driver->start(service);
	if (!driverStarted) {
		if (driverAttached) {
			driver->detach(service);
		}
		if (serviceStarted) {
			service->stop(root);
		}
		if (serviceAttached) {
			service->detach(root);
		}
		OSSafeReleaseNULL(driver);
		OSSafeReleaseNULL(service);
		root->release();
		return false;
	}
	if (!driver->setVirtualRegistryID(value)) {
		driver->stop(service);
		driver->detach(service);
		service->stop(root);
		service->detach(root);
		OSSafeReleaseNULL(driver);
		OSSafeReleaseNULL(service);
		root->release();
		return false;
	}

	IOLockLock(lock);
	for (uint32_t i = 0; i < gAnnibaleSPUProxyCount; i++) {
		if (gAnnibaleSPUProxies[i] != nullptr &&
		    gAnnibaleSPUProxies[i]->getRegistryEntryID() == value) {
			gAnnibaleSPUVirtualID = value;
			IOLockUnlock(lock);
			driver->stop(service);
			driver->detach(service);
			service->stop(root);
			service->detach(root);
			OSSafeReleaseNULL(driver);
			OSSafeReleaseNULL(service);
			root->release();
			return true;
		}
	}
	if (gAnnibaleSPUProxyCount >= sizeof(gAnnibaleSPUProxies) / sizeof(gAnnibaleSPUProxies[0])) {
		IOLockUnlock(lock);
		driver->stop(service);
		driver->detach(service);
		service->stop(root);
		service->detach(root);
		OSSafeReleaseNULL(driver);
		OSSafeReleaseNULL(service);
		root->release();
		return false;
	}
	gAnnibaleSPUProxies[gAnnibaleSPUProxyCount] = driver;
	gAnnibaleSPUProxyParents[gAnnibaleSPUProxyCount] = service;
	gAnnibaleSPUProxyCount++;
	gAnnibaleSPUVirtualID = value;
	driver->retain();
	IOLockUnlock(lock);

	driver->registerService(kIOServiceAsynchronous);
	driver->release();
	root->release();
	return true;
}

extern "C" bool
AnnibaleSPUStart(void)
{
	IOLock *lock = getSPULock();
	if (lock == nullptr) {
		return false;
	}
	IOLockLock(lock);
	while (gAnnibaleSPUStarting) {
		IOLockSleep(lock, &gAnnibaleSPUStarting, THREAD_UNINT);
	}
	if (gAnnibaleSPU != nullptr) {
		IOLockUnlock(lock);
		return true;
	}
	gAnnibaleSPUStarting = true;
	IOLockUnlock(lock);

	bool started = false;
	IOPlatformExpert *platform = IOService::getPlatform();
	AppleSPUHIDDevice *service = nullptr;
	if (platform != nullptr) {
		service = OSTypeAlloc(AppleSPUHIDDevice);
		if (service != nullptr) {
			if (!service->init() || !service->attach(platform)) {
				OSSafeReleaseNULL(service);
			} else if (!service->start(platform)) {
				service->detach(platform);
				OSSafeReleaseNULL(service);
			} else {
				started = true;
			}
		}
	}

	if (started) {
		AppleSPUTimesync *timesync = OSTypeAlloc(AppleSPUTimesync);
		if (timesync != nullptr) {
			if (!timesync->init() || !timesync->attach(platform)) {
				OSSafeReleaseNULL(timesync);
			} else if (!timesync->start(platform)) {
				timesync->detach(platform);
				OSSafeReleaseNULL(timesync);
			} else {
				timesync->release();
			}
		}
		AppleSPU *spu = OSTypeAlloc(AppleSPU);
		if (spu != nullptr) {
			if (!spu->init() || !spu->attach(platform)) {
				OSSafeReleaseNULL(spu);
			} else if (!spu->start(platform)) {
				spu->detach(platform);
				OSSafeReleaseNULL(spu);
			} else {
				spu->release();
			}
		}
	}

	IOLockLock(lock);
	if (started) {
		gAnnibaleSPU = service;
	}
	gAnnibaleSPUStarting = false;
	IOLockWakeup(lock, &gAnnibaleSPUStarting, false);
	IOLockUnlock(lock);

	if (started) {
		uint32_t openCount = __atomic_load_n(&gAnnibaleSPUOpenCount, __ATOMIC_RELAXED);
		if (openCount != 0u) {
			updateOpenCountProperty(openCount);
		}
	}
	return started;
}

extern "C" int
annibale_spu_set_virtual_id(uint64_t value)
{
	if (value == 0) {
		return EINVAL;
	}
	if (!AnnibaleSPUStart()) {
		return ENXIO;
	}
	return createVirtualServiceChain(value) ? 0 : ENOMEM;
}

extern "C" int
annibale_spu_post_event(uint64_t registry_id, const void *data, uint32_t length)
{
	if (registry_id == 0 || data == nullptr || length == 0) {
		return EINVAL;
	}
	IOLock *lock = getSPULock();
	if (lock == nullptr) {
		return ENOMEM;
	}
	AnnibaleSPUHIDNode *target = nullptr;
	IOLockLock(lock);
	for (uint32_t i = 0; i < gAnnibaleSPUProxyCount; i++) {
		AnnibaleSPUHIDNode *node = gAnnibaleSPUProxies[i];
		if (node != nullptr && node->getRegistryEntryID() == registry_id) {
			target = node;
			target->retain();
			break;
		}
	}
	IOLockUnlock(lock);
	if (target == nullptr) {
		return ENOENT;
	}
	target->storeEvent(data, length);
	target->release();
	return 0;
}
