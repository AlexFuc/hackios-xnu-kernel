/*
 * waffle_bkdm_pearl.m - OnePlus 12 (waffle, SM8650) Face ID (Pearl)
 * biometrickitd plugin installed as /usr/lib/libBKDM1.dylib.
 *
 * Loaded by Apple's /usr/libexec/biometrickitd ("-module 1", or the default
 * [1,2,3] list): dlopen("/usr/lib/libBKDM1.dylib", RTLD_LAZY), then
 * BKDMInitialize() / BKDMTerminate().
 *
 * Architecture (mirrors the K90 Mesa plugin layout):
 *   BiometricKitXPCServer subclass <- BiometricKit.framework XPC protocol
 *     -> perform*Command: overrides (identity count/list, lockout state,
 *        enroll, match, presence, cancel, protected config)
 *     -> waffle_face_core.mm (front IMX615 AVFoundation capture, Vision face
 *        detection + feature print, uid-501 templates in
 *        /private/var/waffle_anisetted/face/)
 *     -> /dev/annibale-face (ANNIBALE_FACE_IOC_MATCH for_unlock/credential_set)
 *
 * NOTE: only the identity type byte differs from the Touch ID Mesa plugin:
 * WPEARL_IDENTITY_TYPE_FACE (2) instead of the finger type (1).  The wire
 * records (ident/record/last-match/daemon-info) are identical to the verified
 * 23G90 BiometricSupport layouts.
 */

#import <Foundation/Foundation.h>
#import <IOKit/IOKitLib.h>
#include <CommonCrypto/CommonDigest.h>
#include <dispatch/dispatch.h>
#include <dlfcn.h>
#include <errno.h>
#include <fcntl.h>
#include <notify.h>
#include <objc/message.h>
#include <objc/runtime.h>
#include <os/log.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/stat.h>
#include <unistd.h>

#import "waffle_bkdm_private.h"
#include "waffle_bkdm_policy.h"
#include "waffle_face_core.h"

os_log_t gWafflePearlLog;
extern os_log_t __osLog;
extern os_log_t __osLogTrace;

#define WPEARL_IDENTITY_FILE        "bkdm-identity.bin"
#define WPEARL_PROTECTED_CFG_PLIST  "/private/var/waffle_anisetted/face/protected_config.plist"
#define WPEARL_ENROLL_SAMPLES       6u
#define WPEARL_ENROLL_TIMEOUT_MS    45000
#define WPEARL_MATCH_TIMEOUT_MS     20000
#define WPEARL_EXTEND_TIMEOUT_MS    30000
#define WPEARL_PRESENCE_TIMEOUT_MS  15000
#define WPEARL_MAX_BIO_FAILS        5u

#include <stdarg.h>
#include <time.h>

/* Append a diagnostic line to /private/var/tmp/waffle_bkdm.log (0600 root). */
static void
wklog(const char *fmt, ...)
{
	char buf[512];
	va_list ap;
	va_start(ap, fmt);
	int n = vsnprintf(buf, sizeof(buf), fmt, ap);
	va_end(ap);
	if (n <= 0) {
		return;
	}
	if ((size_t)n >= sizeof(buf)) {
		n = (int)sizeof(buf) - 1;
	}
	int fd = open("/private/var/tmp/waffle_bkdm.log", O_WRONLY | O_CREAT | O_APPEND | O_CLOEXEC, 0600);
	if (fd < 0) {
		return;
	}
	(void)write(fd, buf, (size_t)n);
	if (n == 0 || buf[n - 1] != '\n') {
		(void)write(fd, "\n", 1);
	}
	close(fd);
}

struct wpearl_device_state {
	uint32_t flags;
	uint32_t lockState;
	uint64_t backoff;
	uint8_t  rest[50];
} __attribute__((packed));

static bool
wpearl_read_device_state(struct wpearl_device_state *state)
{
	typedef int (*ReadState)(int32_t, struct wpearl_device_state *);
	static dispatch_once_t once;
	static ReadState readState;
	dispatch_once(&once, ^{
		void *image = dlopen("/System/Library/PrivateFrameworks/AppleKeyStore.framework/AppleKeyStore",
		    RTLD_LAZY | RTLD_LOCAL);
		if (image != NULL) {
			readState = (ReadState)dlsym(image, "aks_get_device_state");
		}
	});
	return readState != NULL && readState(0, state) == 0;
}

static uint32_t
wpearl_query_aks_flags(bool *out_ok)
{
	if (out_ok != NULL) {
		*out_ok = false;
	}
	io_service_t svc = IOServiceGetMatchingService(kIOMainPortDefault,
	    IOServiceMatching("AppleKeyStore"));
	if (svc == IO_OBJECT_NULL) {
		return 0;
	}
	io_connect_t conn = IO_OBJECT_NULL;
	kern_return_t kr = IOServiceOpen(svc, mach_task_self(), 0, &conn);
	IOObjectRelease(svc);
	if (kr != KERN_SUCCESS || conn == IO_OBJECT_NULL) {
		return 0;
	}
	uint64_t in_scalar = 0;
	uint64_t out_scalar = 0;
	uint32_t out_cnt = 1;
	kr = IOConnectCallScalarMethod(conn, WPEARL_AKS_SELECTOR_GET_LOCK_STATE,
	    &in_scalar, 1, &out_scalar, &out_cnt);
	IOServiceClose(conn);
	if (kr != KERN_SUCCESS || out_cnt < 1) {
		return 0;
	}
	if (out_ok != NULL) {
		*out_ok = true;
	}
	return (uint32_t)out_scalar;
}

@interface WafflePearlXPCServer : BiometricKitXPCServer {
	int _faceFd;
	dispatch_queue_t _hwQueue;
	_Atomic uint64_t _activeSeq;
	_Atomic uint64_t _pass1CompleteSeq;
	_Atomic int64_t _pass1CompleteAtMs;
	_Atomic uint64_t _finalCompleteSeq;
	_Atomic int64_t _finalCompleteAtMs;
	_Atomic uint64_t _suspendSeq;
	_Atomic BOOL _enrollClientToComplete;
	dispatch_semaphore_t _enrollEventSem;
	__weak BiometricOperation *_currentOp;
	__weak BiometricMatchOperation *_extendEnrollOp;
	uint32_t _bioFailCount;
	BOOL _bioLockedOut;
	int _lockNotifyToken;
	int _passcodeNotifyToken;
	BOOL _displayOn;
	int _userUnlockEnabled;
	int _userIdentEnabled;
	int _userLoginEnabled;
	int _userApplePayEnabled;
	int _sysBiometryEnabled;
	int _sysUnlockEnabled;
	int _sysIdentEnabled;
	int _sysLoginEnabled;
	int _sysUnlockLifetime;
	NSUUID *_catacombUUID;
	BOOL _hasPersistedCatacombUUID;
	uint8_t _persistedCatacombUUID[16];
	uint32_t _userCatalogFlags;
	BOOL _needsCatacombSync;
	BOOL _templatePresent;
	BOOL _hasIdentity;
	uint8_t _identityUUID[16];
	struct wpearl_last_match _lastMatch;
}
- (instancetype)initWithFaceFD:(int)fd;
- (BOOL)listener:(NSXPCListener *)listener shouldAcceptNewConnection:(NSXPCConnection *)newConnection;
- (void)shutdown;
- (int)performGetIdentitiesListCommand:(uint32_t)uid outBuffer:(NSMutableData *)buf;
- (void)loadPersistedConfig;
- (void)savePersistedConfig;
- (void)syncPersistedCatacombUUIDIfNeeded;
- (int)catalogFileStatus:(CatacombComponent *)component;
- (int)verifyPearlCatalogAfterLoadIntoEmptyList:(BOOL)wasEmpty;
- (int)verifyPearlCatalog;
- (int)preparePearlCatalog;
- (int)ensureCatacombSynced;
- (int)publishEnrolledIdentity:(BiometricKitIdentity *)ident;
- (void)registerKeybagNotifications;
- (void)loadEnrolledIdentity;
- (BOOL)templatePresentForUid:(uint32_t)uid;
- (BOOL)persistIdentityUUID:(const uint8_t *)uuid forUid:(uint32_t)uid;
- (void)registerIdentityWithBase;
- (BiometricKitIdentity *)makeIdentityWithUUID:(const uint8_t *)uuid;
- (BiometricKitIdentity *)identityForResultWithUid:(uint32_t)uid uuid:(const uint8_t *)uuid;
- (int)removeEnrolledIdentityForUid:(uint32_t)uid;
- (BOOL)getEnabledForUnlock;
- (void)finishInterruptedOperation:(BiometricOperation *)op;
- (void)activateDeviceOperation:(BiometricOperation *)op;
- (void)deliverMatchFailure:(uint32_t)uid
                     client:(BiometricKitXPCExportedClientObject *)client
                       cmdQ:(dispatch_queue_t)cmdQ
                        seq:(uint64_t)seq
                         op:(BiometricOperation *)op
               noBioLockout:(BOOL)noBioLockout
              stopOnSuccess:(BOOL)stopOnSuccess
                    stopNow:(BOOL *)stopNow;
@end

@implementation WafflePearlXPCServer

- (BOOL)listener:(NSXPCListener *)listener shouldAcceptNewConnection:(NSXPCConnection *)newConnection
{
	wklog("connection pid=%d uid=%d euid=%d", (int)newConnection.processIdentifier,
	    (int)newConnection.effectiveUserIdentifier, (int)newConnection.effectiveGroupIdentifier);
	struct objc_super sup = { self, [BiometricKitXPCServer class] };
	SEL sel = @selector(listener:shouldAcceptNewConnection:);
	if (class_getInstanceMethod([BiometricKitXPCServer class], sel) == NULL) {
		wklog("BiometricKitXPCServer has no listener delegate method");
		return NO;
	}
	typedef BOOL (*SuperDelegateFn)(struct objc_super *, SEL, id, id);
	SuperDelegateFn fn = (SuperDelegateFn)(void *)objc_msgSendSuper;
	return fn(&sup, sel, listener, newConnection);
}

- (instancetype)initWithFaceFD:(int)fd
{
	wklog("server init fd=%d", fd);
	_faceFd = fd;
	_hwQueue = dispatch_queue_create("com.waffle.bkdm.pearl.hw", DISPATCH_QUEUE_SERIAL);
	_activeSeq = 0;
	_pass1CompleteSeq = 0;
	_pass1CompleteAtMs = 0;
	_finalCompleteSeq = 0;
	_finalCompleteAtMs = 0;
	_suspendSeq = 0;
	_enrollClientToComplete = YES;
	_enrollEventSem = dispatch_semaphore_create(0);
	_bioFailCount = 0;
	_bioLockedOut = NO;
	_lockNotifyToken = -1;
	_passcodeNotifyToken = -1;
	_displayOn = YES;
	_userCatalogFlags = 0u;
	_needsCatacombSync = NO;
	_templatePresent = NO;
	_hasIdentity = NO;
	memset(_identityUUID, 0, sizeof(_identityUUID));
	memset(&_lastMatch, 0, sizeof(_lastMatch));
	[self loadPersistedConfig];

	self = [super init];
	if (self != nil) {
		[self loadEnrolledIdentity];
		int catRc = [self preparePearlCatalog];
		wklog("catalog.boot enrolled=%d rc=%#x identities=%llu flags=%#x syncNeed=%d",
		    _hasIdentity ? 1 : 0, catRc, (unsigned long long)[self identitiesCount],
		    _userCatalogFlags, _needsCatacombSync ? 1 : 0);
		[self registerKeybagNotifications];
		os_log_info(gWafflePearlLog ?: OS_LOG_DEFAULT,
		    "WafflePearl: ready enrolled=%d catRc=%#x", _hasIdentity ? 1 : 0, catRc);
	}
	return self;
}

- (void)loadPersistedConfig
{
	_userUnlockEnabled = 1;
	_userIdentEnabled = 1;
	_userLoginEnabled = 1;
	_userApplePayEnabled = 1;
	_sysBiometryEnabled = 1;
	_sysUnlockEnabled = 1;
	_sysIdentEnabled = 1;
	_sysLoginEnabled = 1;
	_sysUnlockLifetime = 30;
	_catacombUUID = [NSUUID UUID];
	_hasPersistedCatacombUUID = NO;
	memset(_persistedCatacombUUID, 0, sizeof(_persistedCatacombUUID));

	NSDictionary *dict = [NSDictionary dictionaryWithContentsOfFile:@WPEARL_PROTECTED_CFG_PLIST];
	if (![dict isKindOfClass:[NSDictionary class]]) {
		return;
	}
	NSNumber *v;
	if ((v = dict[@"userUnlock"]) != nil) _userUnlockEnabled = v.intValue;
	if ((v = dict[@"userIdent"]) != nil) _userIdentEnabled = v.intValue;
	if ((v = dict[@"userLogin"]) != nil) _userLoginEnabled = v.intValue;
	if ((v = dict[@"userPay"]) != nil) _userApplePayEnabled = v.intValue;
	if ((v = dict[@"sysBio"]) != nil) _sysBiometryEnabled = v.intValue;
	if ((v = dict[@"sysUnlock"]) != nil) _sysUnlockEnabled = v.intValue;
	if ((v = dict[@"sysIdent"]) != nil) _sysIdentEnabled = v.intValue;
	if ((v = dict[@"sysLogin"]) != nil) _sysLoginEnabled = v.intValue;
	if ((v = dict[@"sysLifetime"]) != nil) _sysUnlockLifetime = v.intValue;
	NSString *uuidStr = dict[@"catacombUUID"];
	if ([uuidStr isKindOfClass:[NSString class]]) {
		NSUUID *u = [[NSUUID alloc] initWithUUIDString:uuidStr];
		if (u != nil) {
			_catacombUUID = u;
			[_catacombUUID getUUIDBytes:_persistedCatacombUUID];
			_hasPersistedCatacombUUID = YES;
		}
	}
}

- (void)savePersistedConfig
{
	int dirfd = wf_open_face_dir();
	if (dirfd >= 0) {
		close(dirfd);
	}
	NSDictionary *dict = @{
		@"userUnlock": @(_userUnlockEnabled),
		@"userIdent": @(_userIdentEnabled),
		@"userLogin": @(_userLoginEnabled),
		@"userPay": @(_userApplePayEnabled),
		@"sysBio": @(_sysBiometryEnabled),
		@"sysUnlock": @(_sysUnlockEnabled),
		@"sysIdent": @(_sysIdentEnabled),
		@"sysLogin": @(_sysLoginEnabled),
		@"sysLifetime": @(_sysUnlockLifetime),
		@"catacombUUID": _catacombUUID.UUIDString ?: @"",
	};
	if ([dict writeToFile:@WPEARL_PROTECTED_CFG_PLIST atomically:YES]) {
		chmod(WPEARL_PROTECTED_CFG_PLIST, 0600);
		if (_catacombUUID != nil) {
			[_catacombUUID getUUIDBytes:_persistedCatacombUUID];
			_hasPersistedCatacombUUID = YES;
		}
	}
}

- (void)syncPersistedCatacombUUIDIfNeeded
{
	if (_catacombUUID == nil) {
		return;
	}
	uint8_t cur[16] = { 0 };
	[_catacombUUID getUUIDBytes:cur];
	if (wpearl_catacomb_uuid_needs_persist(_hasPersistedCatacombUUID,
	    _persistedCatacombUUID, cur)) {
		[self savePersistedConfig];
	}
}

- (int)catalogFileStatus:(CatacombComponent *)component
{
	if (component == nil) {
		return EINVAL;
	}
	NSString *dir = [self catacomb].catacombDir;
	NSString *name = [self catacombFileNameForComponent:component];
	if (dir.length == 0 || name.length == 0) {
		return EINVAL;
	}
	NSString *path = [dir stringByAppendingPathComponent:name];
	struct stat st;
	if (lstat(path.fileSystemRepresentation, &st) != 0) {
		return errno;
	}
	return S_ISREG(st.st_mode) && st.st_size > 0 ? 0 : EIO;
}

- (int)verifyPearlCatalogAfterLoadIntoEmptyList:(BOOL)wasEmpty
{
	NSRecursiveLock *lock = [self catacombLock];
	[lock lock];
	uint64_t count = [super identitiesCount];
	uint32_t expected = (_hasIdentity && _templatePresent) ? 1u : 0u;
	if (wasEmpty && expected == 0u && count > 0u) {
		wklog("catalog.unbound archived=%llu local=0", (unsigned long long)count);
		[super clearTemplateListForUser:[self currentAccountUserID]];
		count = [super identitiesCount];
	}
	int rc = 0;
	if (count != expected) {
		rc = ESTALE;
	} else if (expected == 1u) {
		NSUUID *uuid = [[NSUUID alloc] initWithUUIDBytes:_identityUUID];
		if ([super getIdentityObjectByUserID:WPEARL_ACCOUNT_UID UUID:uuid] == nil) {
			rc = ESTALE;
		}
	}
	[lock unlock];
	return rc;
}

- (int)verifyPearlCatalog
{
	return [self verifyPearlCatalogAfterLoadIntoEmptyList:NO];
}

- (int)ensureCatacombSynced
{
	NSRecursiveLock *lock = [self catacombLock];
	[lock lock];
	if (!_hasIdentity || !_templatePresent) {
		_needsCatacombSync = NO;
		[lock unlock];
		return 0;
	}
	[self registerIdentityWithBase];
	NSUUID *uuid = [[NSUUID alloc] initWithUUIDBytes:_identityUUID];
	BiometricKitIdentity *ident = [super getIdentityObjectByUserID:WPEARL_ACCOUNT_UID UUID:uuid];
	if (ident == nil) {
		[lock unlock];
		return ENOENT;
	}
	(void)[self updatePropertiesOfIdentities];
	int rc = [self saveCatacombForIdentity:ident];
	if (rc == 0) {
		_userCatalogFlags = WPEARL_CATALOG_LOADED;
		_needsCatacombSync = NO;
		(void)[self readCatacombState];
		[self syncPersistedCatacombUUIDIfNeeded];
	} else {
		_needsCatacombSync = YES;
	}
	wklog("catalog.sync.save rc=%#x flags=%#x identities=%llu", rc, _userCatalogFlags,
	    (unsigned long long)[super identitiesCount]);
	[lock unlock];
	return rc;
}

- (int)preparePearlCatalog
{
	int rc = [self cacheAccessories];
	if (rc != 0) {
		wklog("catalog.accessories rc=%#x", rc);
	}
	uint32_t uid = [self currentAccountUserID];
	CatacombComponent *userComp = [CatacombComponent componentForUserID:uid];
	CatacombComponent *masterComp = [CatacombComponent masterComponent];
	int userFile = [self catalogFileStatus:userComp];
	int masterFile = [self catalogFileStatus:masterComp];
	wklog("catalog.boot files user=%d master=%d hasIdent=%d", userFile, masterFile,
	    (_hasIdentity && _templatePresent) ? 1 : 0);
	rc = 0;
	if (userFile == 0 && masterFile == 0) {
		rc = [self readCatacombState];
		if (rc == 0) {
			rc = [self checkCatacombForUser:uid];
		}
		if (rc == 0) {
			rc = [self verifyPearlCatalog];
		}
	}
	if (_hasIdentity && _templatePresent) {
		if (userFile != 0 || masterFile != 0 || rc != 0 || [self identitiesCount] == 0) {
			/* Repair/migrate missing Catacomb for an enrolled local Face ID template
			 * so loadCatacombAfterFirstUnlock never wipes _cachedIdentities. */
			[self registerIdentityWithBase];
			(void)[self updatePropertiesOfIdentities];
			rc = [self ensureCatacombSynced];
		} else {
			(void)[self updatePropertiesOfIdentities];
		}
	}
	[self setTemplatesAtBoot:(_hasIdentity && _templatePresent) || ([self identitiesCount] != 0)];
	return rc;
}

- (int)publishEnrolledIdentity:(BiometricKitIdentity *)ident
{
	if (ident == nil || ident.uuid == nil || ident.userID != WPEARL_ACCOUNT_UID) {
		return EINVAL;
	}
	NSRecursiveLock *lock = [self catacombLock];
	[lock lock];
	if ([super getIdentityObjectByUserID:ident.userID UUID:ident.uuid] == nil) {
		[self addIdentityObject:ident];
	}
	(void)[self updatePropertiesOfIdentities];
	int rc = [self saveCatacombForIdentity:ident];
	if (rc == 0) {
		_userCatalogFlags = WPEARL_CATALOG_LOADED;
		_needsCatacombSync = NO;
		(void)[self readCatacombState];
	} else {
		_needsCatacombSync = YES;
	}
	wklog("enroll.publish rc=%#x identities=%llu flags=%#x", rc,
	    (unsigned long long)[super identitiesCount], _userCatalogFlags);
	[lock unlock];
	[self syncPersistedCatacombUUIDIfNeeded];
	[self updateEnrollmentChangedNotification:YES];
	return rc;
}

- (void)shutdown
{
	atomic_fetch_add(&_activeSeq, 1);
	if (_enrollEventSem != nil) {
		dispatch_semaphore_signal(_enrollEventSem);
	}
	_currentOp = nil;
	_extendEnrollOp = nil;
	if (_lockNotifyToken != -1) {
		notify_cancel(_lockNotifyToken);
		_lockNotifyToken = -1;
	}
	if (_passcodeNotifyToken != -1) {
		notify_cancel(_passcodeNotifyToken);
		_passcodeNotifyToken = -1;
	}
	if (_faceFd >= 0) {
		(void)wf_face_drop();
		close(_faceFd);
		_faceFd = -1;
	}
}

- (uint32_t)currentAccountUserID
{
	return WPEARL_ACCOUNT_UID;
}

- (BOOL)hasMultipleUserAccounts
{
	return NO;
}

- (BOOL)getEnabledForUnlock
{
	bool ok = false;
	uint32_t flags = wpearl_query_aks_flags(&ok);
	if (ok && (flags & WPEARL_AKS_FLAG_NO_PIN) != 0) {
		return NO;
	}
	return (_userUnlockEnabled != 0 && _sysUnlockEnabled != 0 &&
	    _sysBiometryEnabled != 0);
}

- (void)registerKeybagNotifications
{
	_lockNotifyToken = -1;
	_passcodeNotifyToken = -1;
	dispatch_queue_t q = [self cmdDispatchQueue] ?: dispatch_get_main_queue();
	if (q == nil) {
		return;
	}
	__weak WafflePearlXPCServer *weakSelf = self;
	notify_register_dispatch("com.apple.mobile.keybagd.lock_status", &_lockNotifyToken, q,
	    ^(int tok) {
		(void)tok;
		WafflePearlXPCServer *s = weakSelf;
		if (s == nil) {
			return;
		}
		bool ok = false;
		uint32_t flags = wpearl_query_aks_flags(&ok);
		if (ok && (flags & WPEARL_AKS_FLAG_LOCKED) == 0) {
			s->_bioFailCount = 0;
			if (s->_bioLockedOut) {
				s->_bioLockedOut = NO;
				[s postGeneralLockoutStateNotification];
			}
			if (s->_needsCatacombSync && s->_hasIdentity && s->_templatePresent) {
				(void)[s ensureCatacombSynced];
			}
		}
	});
	notify_register_dispatch("com.apple.managedconfiguration.passcodechanged", &_passcodeNotifyToken,
	    q, ^(int tok) {
		(void)tok;
		WafflePearlXPCServer *s = weakSelf;
		if (s == nil) {
			return;
		}
		s->_bioFailCount = 0;
		s->_bioLockedOut = NO;
		(void)wf_face_drop();
		[s postGeneralLockoutStateNotification];
	});
}

- (BOOL)templatePresentForUid:(uint32_t)uid
{
	float thr = 0.0f;
	NSArray<WFFacePrint *> *templates = wf_templates_for(uid, NAN, &thr);
	return templates != nil && templates.count > 0u;
}

- (BOOL)persistIdentityUUID:(const uint8_t *)uuid forUid:(uint32_t)uid
{
	uint8_t blob[WPEARL_IDENTITY_BLOB_SIZE];
	wpearl_identity_blob_encode(uid, uuid, blob);
	int dirfd = wf_open_face_dir();
	if (dirfd < 0) {
		return NO;
	}
	int rc = wf_write_atomic_secure(dirfd, WPEARL_IDENTITY_FILE, blob, sizeof(blob));
	close(dirfd);
	return rc == 0;
}

- (BiometricKitIdentity *)makeIdentityWithUUID:(const uint8_t *)uuid
{
	BiometricKitIdentity *ident = [BiometricKitIdentity biometricKitIdentity];
	if (ident == nil) {
		ident = [[BiometricKitIdentity alloc] init];
	}
	if (ident == nil) {
		return nil;
	}
	ident.uuid = [[NSUUID alloc] initWithUUIDBytes:uuid];
	ident.userID = WPEARL_ACCOUNT_UID;
	ident.type = WPEARL_IDENTITY_TYPE_FACE;
	ident.attribute = 0;
	ident.entity = 0;
	ident.name = @"Face";
	ident.creationTime = [NSDate date];
	ident.matchCount = 0;
	return ident;
}

- (void)registerIdentityWithBase
{
	if (!_hasIdentity) {
		return;
	}
	NSUUID *uuid = [[NSUUID alloc] initWithUUIDBytes:_identityUUID];
	BiometricKitIdentity *existing = [super getIdentityObjectByUserID:WPEARL_ACCOUNT_UID UUID:uuid];
	if (existing != nil) {
		return;
	}
	BiometricKitIdentity *ident = [self makeIdentityWithUUID:_identityUUID];
	if (ident != nil) {
		[super addIdentityObject:ident];
	}
}

- (BiometricKitIdentity *)identityForResultWithUid:(uint32_t)uid uuid:(const uint8_t *)uuid
{
	NSUUID *u = [[NSUUID alloc] initWithUUIDBytes:uuid];
	BiometricKitIdentity *ident = [super getIdentityObjectByUserID:uid UUID:u];
	if (ident == nil) {
		ident = [self makeIdentityWithUUID:uuid];
	}
	return ident;
}

- (void)loadEnrolledIdentity
{
	uint32_t uid = WPEARL_ACCOUNT_UID;
	_templatePresent = [self templatePresentForUid:uid];
	if (!_templatePresent) {
		return;
	}
	uint8_t uuid[16] = { 0 };
	BOOL haveUuid = NO;
	int dirfd = wf_open_face_dir();
	if (dirfd >= 0) {
		size_t len = 0;
		uint8_t *blob = wf_read_secure(dirfd, WPEARL_IDENTITY_FILE, &len,
		    WPEARL_IDENTITY_BLOB_SIZE);
		close(dirfd);
		if (blob != NULL) {
			uint32_t buid = 0;
			if (wpearl_identity_blob_decode(blob, len, &buid, uuid) && buid == uid) {
				haveUuid = YES;
			}
			free(blob);
		}
	}
	if (!haveUuid) {
		NSUUID *u = [NSUUID UUID];
		[u getUUIDBytes:uuid];
		(void)[self persistIdentityUUID:uuid forUid:uid];
	}
	memcpy(_identityUUID, uuid, sizeof(_identityUUID));
	_hasIdentity = YES;
}

- (int)removeEnrolledIdentityForUid:(uint32_t)uid
{
	(void)wf_remove_templates(uid);
	int dirfd = wf_open_face_dir();
	if (dirfd >= 0) {
		(void)unlinkat(dirfd, WPEARL_IDENTITY_FILE, 0);
		(void)fsync(dirfd);
		close(dirfd);
	}
	if (_hasIdentity && uid == WPEARL_ACCOUNT_UID) {
		NSUUID *uuid = [[NSUUID alloc] initWithUUIDBytes:_identityUUID];
		BiometricKitIdentity *existing = [super getIdentityObjectByUserID:uid UUID:uuid];
		if (existing != nil) {
			[super removeIdentityObject:existing];
		}
	}
	_hasIdentity = NO;
	_templatePresent = NO;
	memset(_identityUUID, 0, sizeof(_identityUUID));
	return 0;
}

- (int)initMatchOperation:(BiometricMatchOperation *)op
                   filter:(NSDictionary *)filter
                  options:(NSDictionary *)options
                   client:(id)client
{
	BiometricKitIdentity *filterIdent = nil;
	id rawIdent = filter[@"BKFilterIdentity"];
	if ([rawIdent isKindOfClass:[BiometricKitIdentity class]]) {
		filterIdent = (BiometricKitIdentity *)rawIdent;
	} else if ([rawIdent isKindOfClass:[NSArray class]]) {
		id first = [(NSArray *)rawIdent firstObject];
		if ([first isKindOfClass:[BiometricKitIdentity class]]) {
			filterIdent = (BiometricKitIdentity *)first;
		}
	}
	NSNumber *extend = options[@"BKOptionMatchForExtendEnrollment"];
	BOOL isExtend = filterIdent != nil && [extend isKindOfClass:[NSNumber class]] &&
	    extend.boolValue;

	NSMutableDictionary *normFilter = filter ? [filter mutableCopy] : [NSMutableDictionary dictionary];
	if (normFilter[@"BKFilterUserID"] == nil) {
		uint32_t uid = (filterIdent != nil && filterIdent.userID != 0) ?
		    filterIdent.userID : WPEARL_ACCOUNT_UID;
		normFilter[@"BKFilterUserID"] = @(uid);
	}
	NSMutableDictionary *normOpts = options ? [options mutableCopy] : [NSMutableDictionary dictionary];
	if (filterIdent != nil && normOpts[@"BKOptionMatchSelectedIdentities"] == nil) {
		normOpts[@"BKOptionMatchSelectedIdentities"] = @[filterIdent];
	}
	int rc = [super initMatchOperation:op filter:normFilter options:normOpts client:client];
	if (rc != 0) {
		os_log_error(gWafflePearlLog ?: OS_LOG_DEFAULT,
		    "WafflePearl: initMatchOperation failed rc=%#x extend=%d", rc, (int)isExtend);
		return rc;
	}
	if (isExtend && !op.forUnlock && !op.forCredentialSet) {
		op.stopOnSuccess = NO;
		_extendEnrollOp = op;
	} else if (_extendEnrollOp == op) {
		_extendEnrollOp = nil;
	}
	return 0;
}

- (int)performGetDeviceHardwareStateCommand:(uint32_t *)outState
{
	if (outState != NULL) {
		*outState = 2u; /* 2 = healthy sensor hardware (23G90 BKDM convention) */
	}
	return 0;
}

- (int)performGetSKSLockStateCommand:(uint32_t)uid outState:(uint32_t *)outState
{
	(void)uid;
	struct wpearl_device_state info = {};
	bool ok = wpearl_read_device_state(&info);
	uint32_t flags = info.flags;
	if (ok && (flags & WPEARL_AKS_FLAG_LOCKED) == 0 &&
	    (flags & WPEARL_AKS_FLAG_BEEN_UNLOCKED) != 0) {
		_bioFailCount = 0;
		_bioLockedOut = NO;
	}
	bool unlockEnabled = _userUnlockEnabled && _sysUnlockEnabled && _sysBiometryEnabled;
	bool applePayEnabled = _userApplePayEnabled && _sysBiometryEnabled;
	uint32_t state = wpearl_sks_lockout_state(ok, flags, info.backoff, _bioLockedOut,
	    unlockEnabled, applePayEnabled);
	if (outState != NULL) {
		*outState = state;
	}
	return 0;
}

- (int)performRequestMaxIdentityCountCommand:(uint32_t *)outCount
{
	if (outCount != NULL) {
		*outCount = WPEARL_MAX_IDENTITIES;
	}
	return 0;
}

- (int)performGetFreeIdentityCountCommand:(uint32_t)uid outCount:(uint32_t *)outCount
{
	uint32_t used = 0;
	if (uid == WPEARL_ACCOUNT_UID && _templatePresent && _hasIdentity) {
		used = 1;
	}
	if (outCount != NULL) {
		*outCount = used < WPEARL_MAX_IDENTITIES ? (WPEARL_MAX_IDENTITIES - used) : 0u;
	}
	return 0;
}

- (int)performGetFreeIdentityCountCommand:(uint32_t)uid group:(const void *)group
    outCount:(uint32_t *)outCount
{
	(void)group;
	return [self performGetFreeIdentityCountCommand:uid outCount:outCount];
}

- (int)performGetTemplatesValidityCommand:(uint32_t)uid isValid:(BOOL *)outValid
{
	BOOL valid = (uid == WPEARL_ACCOUNT_UID) && _templatePresent && _hasIdentity;
	BOOL recheck = [self templatePresentForUid:WPEARL_ACCOUNT_UID];
	if (uid == WPEARL_ACCOUNT_UID && recheck != _templatePresent) {
		_templatePresent = recheck;
		valid = recheck && _hasIdentity;
	}
	if (outValid != NULL) {
		*outValid = valid;
	}
	return 0;
}

- (int)performIsXARTAvailableCommand:(BOOL *)outAvail
{
	if (outAvail != NULL) {
		*outAvail = NO;
	}
	return 0;
}

- (int)performGetBiometrickitdInfoCommand:(struct wpearl_daemon_info *)info
{
	if (info != NULL) {
		memset(info, 0, sizeof(*info));
		info->version = WPEARL_DAEMON_INFO_VERSION;
		info->status = 0;
		info->max_templates = WPEARL_MAX_IDENTITIES;
		info->sensor_id = 0;
	}
	return 0;
}

- (int)performGetIdentitiesListCommand:(uint32_t)uid outBuffer:(NSMutableData *)buf
{
	if (buf == nil) {
		return EINVAL;
	}
	[buf setLength:0];
	if (uid != 0xffffffffu && uid != WPEARL_ACCOUNT_UID) {
		return 0;
	}
	if (!_hasIdentity || !_templatePresent) {
		return 0;
	}
	struct wpearl_ident rec;
	memset(&rec, 0, sizeof(rec));
	rec.uid = WPEARL_ACCOUNT_UID;
	memcpy(rec.uuid, _identityUUID, 16);
	[buf appendBytes:&rec length:sizeof(rec)];
	return 0;
}

- (int)performGetIdentityRecordsCommand:(NSMutableData *)buf
{
	if (buf == nil) {
		return EINVAL;
	}
	[buf setLength:0];
	if (!_hasIdentity || !_templatePresent) {
		return 0;
	}
	struct wpearl_record rec;
	memset(&rec, 0, sizeof(rec));
	rec.ident.uid = WPEARL_ACCOUNT_UID;
	memcpy(rec.ident.uuid, _identityUUID, 16);
	rec.flags = 1u;
	[buf appendBytes:&rec length:sizeof(rec)];
	return 0;
}

- (int)performGetBioDeviceListCommand:(NSMutableData *)buf
{
	if (buf != nil) {
		[buf setLength:0];
	}
	return 0;
}

- (int)performRemoveIdentityCommand:(const struct wpearl_ident *)ident
{
	if (ident == NULL || ident->uid != WPEARL_ACCOUNT_UID) {
		return EINVAL;
	}
	if (!_hasIdentity || memcmp(ident->uuid, _identityUUID, 16) != 0) {
		return ESTALE;
	}
	int rc = [self removeEnrolledIdentityForUid:ident->uid];
	if (rc == 0) {
		[self updateEnrollmentChangedNotification:NO];
	}
	return rc;
}

- (int)performRemoveUserDataCommand:(uint32_t)uid
{
	if (uid != WPEARL_ACCOUNT_UID) {
		return EINVAL;
	}
	int rc = [self removeEnrolledIdentityForUid:uid];
	if (rc == 0) {
		[self updateEnrollmentChangedNotification:NO];
	}
	return rc;
}

- (int)performDropUnlockTokenCommand
{
	(void)wf_face_drop();
	return 0;
}

- (int)performDisplayStatusChangedCommand:(BOOL)on
{
	_displayOn = on;
	return 0;
}

- (int)performForceBioLockoutCommand:(uint32_t)uid
{
	(void)uid;
	_bioLockedOut = YES;
	(void)wf_face_drop();
	return 0;
}

- (int)performSaveBioLockoutRecordCommand:(NSMutableData *)buf
{
	if (buf != nil) {
		[buf setLength:0];
	}
	return 0;
}

- (int)performLoadBioLockoutRecordCommand:(NSData *)data
{
	(void)data;
	return 0;
}

- (int)performGetLastMatchEventCommand:(struct wpearl_last_match *)outEvent
{
	if (outEvent != NULL) {
		memcpy(outEvent, &_lastMatch, sizeof(*outEvent));
	}
	return 0;
}

- (NSData *)pullAlignmentData
{
	return [NSData data];
}

- (uint64_t)identitiesCount
{
	NSRecursiveLock *lock = [self catacombLock];
	[lock lock];
	uint64_t count = [super identitiesCount];
	[lock unlock];
	return count;
}

- (NSArray *)identitiesOfUser:(uint32_t)uid
{
	NSRecursiveLock *lock = [self catacombLock];
	[lock lock];
	NSArray *identities = [super identitiesOfUser:uid];
	if (uid == WPEARL_ACCOUNT_UID && _hasIdentity && _templatePresent &&
	    (identities == nil || identities.count == 0)) {
		[self registerIdentityWithBase];
		identities = [super identitiesOfUser:uid];
	}
	[lock unlock];
	return identities;
}

- (int)syncTemplateListForUser:(uint32_t)uid
{
	NSRecursiveLock *lock = [self catacombLock];
	[lock lock];
	int rc = [self verifyPearlCatalog];
	if (rc != 0 && _hasIdentity && _templatePresent) {
		[self registerIdentityWithBase];
		rc = [self verifyPearlCatalog];
	}
	if (rc == 0) {
		rc = [super syncTemplateListForUser:uid];
	}
	[lock unlock];
	return rc;
}

- (int)loadCatacombForUser:(uint32_t)uid
{
	NSRecursiveLock *lock = [self catacombLock];
	[lock lock];
	if (_userCatalogFlags & WPEARL_CATALOG_DIRTY) {
		[lock unlock];
		return EBUSY;
	}
	BOOL wasEmpty = [super identitiesCount] == 0;
	int rc = [super loadCatacombForUser:uid];
	if (uid == WPEARL_ACCOUNT_UID) {
		_userCatalogFlags &= ~WPEARL_CATALOG_LOADED;
		if (_hasIdentity && _templatePresent) {
			if (rc != 0 || [self verifyPearlCatalogAfterLoadIntoEmptyList:wasEmpty] != 0) {
				[self registerIdentityWithBase];
				(void)[self updatePropertiesOfIdentities];
				int src = [self ensureCatacombSynced];
				rc = (src == 0) ? 0 : 0;
			} else {
				_userCatalogFlags |= WPEARL_CATALOG_LOADED;
				(void)[self readCatacombState];
			}
		} else {
			if ([super identitiesCount] > 0) {
				[super clearTemplateListForUser:uid];
			}
			rc = 0;
		}
	}
	wklog("catalog.load uid=%u rc=%#x flags=%#x identities=%llu", uid, rc,
	    _userCatalogFlags, (unsigned long long)[super identitiesCount]);
	[lock unlock];
	return rc;
}

- (void)clearTemplateList
{
	NSRecursiveLock *lock = [self catacombLock];
	[lock lock];
	[super clearTemplateList];
	_userCatalogFlags = wpearl_catalog_flags_on_clear(_userCatalogFlags);
	[lock unlock];
}

- (void)clearTemplateListForUser:(uint32_t)uid
{
	NSRecursiveLock *lock = [self catacombLock];
	[lock lock];
	[super clearTemplateListForUser:uid];
	if (uid == WPEARL_ACCOUNT_UID) {
		_userCatalogFlags = wpearl_catalog_flags_on_clear(_userCatalogFlags);
	}
	[lock unlock];
}

- (void)removeIdentityObject:(BiometricKitIdentity *)identity
{
	NSRecursiveLock *lock = [self catacombLock];
	[lock lock];
	uint64_t before = [super identitiesCount];
	[super removeIdentityObject:identity];
	if (identity.userID == WPEARL_ACCOUNT_UID && [super identitiesCount] < before) {
		_userCatalogFlags |= WPEARL_CATALOG_DIRTY;
	}
	[lock unlock];
}

- (int)saveCatacombForComponents:(NSArray<CatacombComponent *> *)components
{
	NSRecursiveLock *lock = [self catacombLock];
	[lock lock];
	CatacombComponent *user = [CatacombComponent componentForUserID:WPEARL_ACCOUNT_UID];
	BOOL savingUser = components ? [components containsObject:user] :
	    (_userCatalogFlags & WPEARL_CATALOG_DIRTY) != 0;
	int rc = [super saveCatacombForComponents:components];
	if (savingUser && rc == 0) {
		rc = [self catalogFileStatus:user];
		if (rc == 0) {
			_userCatalogFlags = WPEARL_CATALOG_LOADED;
			(void)[self readCatacombState];
		} else {
			_userCatalogFlags = WPEARL_CATALOG_DIRTY;
		}
	}
	[lock unlock];
	return rc;
}

- (int)performGetCatacombStateCommand:(NSMutableData *)buf
{
	if (buf == nil) {
		return EINVAL;
	}
	[buf setLength:0];
	CatacombComponent *master = [CatacombComponent masterComponent];
	CatacombComponent *user = [CatacombComponent componentForUserID:WPEARL_ACCOUNT_UID];
	if (master == nil || user == nil) {
		return EIO;
	}
	for (CatacombComponent *component in @[master, user]) {
		int rc = [self catalogFileStatus:component];
		if (rc == ENOENT) {
			continue;
		}
		if (rc != 0) {
			[buf setLength:0];
			return rc;
		}
		struct wpearl_catacomb_state st = {
			.uid = component.userID,
			.state = WPEARL_CATALOG_PRESENT,
		};
		if (component == user) {
			NSRecursiveLock *lock = [self catacombLock];
			[lock lock];
			st.state |= _userCatalogFlags;
			[lock unlock];
		}
		[buf appendBytes:&st length:sizeof(st)];
	}
	return 0;
}

- (int)performGetCatacombGroupStateCommand:(NSMutableData *)buf
{
	if (buf != nil) {
		[buf setLength:0];
	}
	return 0;
}

- (int)performPrepareSaveCatacombCommand:(CatacombComponent *)comp outDataSize:(uint32_t *)outSize
{
	(void)comp;
	if (outSize != NULL) {
		*outSize = 16u;
	}
	return 0;
}

- (int)performCompleteSaveCatacombCommand:(CatacombComponent *)comp outBuffer:(NSMutableData *)buf
{
	(void)comp;
	if (buf != nil) {
		uint8_t uuidBytes[16] = { 0 };
		[_catacombUUID getUUIDBytes:uuidBytes];
		[buf setLength:0];
		[buf appendBytes:uuidBytes length:sizeof(uuidBytes)];
	}
	return 0;
}

- (int)performConfirmSaveCatacombCommand:(CatacombComponent *)comp
{
	(void)comp;
	return 0;
}

- (int)performNoCatacombCommand:(uint32_t)uid
{
	(void)uid;
	return 0;
}

- (int)performLoadCatacombCommand:(CatacombComponent *)comp inData:(NSData *)data
{
	(void)comp;
	if (data != nil && data.length == 16) {
		NSUUID *u = [[NSUUID alloc] initWithUUIDBytes:(const unsigned char *)data.bytes];
		if (u != nil) {
			_catacombUUID = u;
			[self syncPersistedCatacombUUIDIfNeeded];
		}
	}
	return 0;
}

- (int)performGetCatacombUUIDCommand:(uint32_t)uid outUUID:(NSUUID **)outUUID
{
	(void)uid;
	if (outUUID != NULL) {
		*outUUID = _catacombUUID;
	}
	return 0;
}

- (int)performGetCatacombHashCommand:(uint32_t)uid outHash:(NSData **)outHash
{
	NSMutableData *identBuf = [NSMutableData data];
	if (uid == WPEARL_ACCOUNT_UID) {
		(void)[self performGetIdentitiesListCommand:uid outBuffer:identBuf];
	}
	uint8_t digest[CC_SHA256_DIGEST_LENGTH];
	CC_SHA256(identBuf.bytes, (CC_LONG)identBuf.length, digest);
	if (outHash != NULL) {
		*outHash = [NSData dataWithBytes:digest length:sizeof(digest)];
	}
	return 0;
}

- (int)performGetProtectedConfigCommand:(uint32_t)uid
                             outSetCfg:(UserProtectedConfig **)outSet
                       outEffectiveCfg:(UserProtectedConfig **)outEff
{
	(void)uid;
	UserProtectedConfig *setCfg = [[UserProtectedConfig alloc] init];
	setCfg.unlockEnabled = _userUnlockEnabled;
	setCfg.identificationEnabled = _userIdentEnabled;
	setCfg.loginEnabled = _userLoginEnabled;
	setCfg.applePayEnabled = _userApplePayEnabled;
	setCfg.attentionDetectionEnabled = 0;
	setCfg.periocularMatchEnabled = 0;

	UserProtectedConfig *effCfg = [[UserProtectedConfig alloc] init];
	effCfg.unlockEnabled = (_userUnlockEnabled != 0 && _sysUnlockEnabled != 0 &&
	    _sysBiometryEnabled != 0) ? 1 : 0;
	effCfg.identificationEnabled = (_userIdentEnabled != 0 && _sysIdentEnabled != 0 &&
	    _sysBiometryEnabled != 0) ? 1 : 0;
	effCfg.loginEnabled = (_userLoginEnabled != 0 && _sysLoginEnabled != 0 &&
	    _sysBiometryEnabled != 0) ? 1 : 0;
	effCfg.applePayEnabled = (_userApplePayEnabled != 0 && _sysBiometryEnabled != 0) ? 1 : 0;
	effCfg.attentionDetectionEnabled = 0;
	effCfg.periocularMatchEnabled = 0;
	if (outSet != NULL) {
		*outSet = setCfg;
	}
	if (outEff != NULL) {
		*outEff = effCfg;
	}
	return 0;
}

- (int)performGetSystemProtectedConfigCommand:(SystemProtectedConfig **)outCfg
{
	SystemProtectedConfig *cfg = [[SystemProtectedConfig alloc] init];
	cfg.biometryEnabled = _sysBiometryEnabled;
	cfg.unlockEnabled = _sysUnlockEnabled;
	cfg.identificationEnabled = _sysIdentEnabled;
	cfg.loginEnabled = _sysLoginEnabled;
	cfg.unlockTokenMaxLifetime = _sysUnlockLifetime;
	cfg.bioMatchLifespan = 30;
	cfg.passcodeInputLifespan = 30;
	cfg.periocularMatchEnabled = 0;
	if (outCfg != NULL) {
		*outCfg = cfg;
	}
	return 0;
}

- (int)performSetProtectedConfigCommand:(uint32_t)uid
                                    cfg:(UserProtectedConfig *)cfg
                               authData:(const void *)auth
{
	(void)uid;
	(void)auth;
	if (cfg != nil) {
		if (cfg.unlockEnabled >= 0) _userUnlockEnabled = cfg.unlockEnabled ? 1 : 0;
		if (cfg.identificationEnabled >= 0) _userIdentEnabled = cfg.identificationEnabled ? 1 : 0;
		if (cfg.loginEnabled >= 0) _userLoginEnabled = cfg.loginEnabled ? 1 : 0;
		if (cfg.applePayEnabled >= 0) _userApplePayEnabled = cfg.applePayEnabled ? 1 : 0;
		[self savePersistedConfig];
	}
	return 0;
}

- (int)performSetSystemProtectedConfigCommand:(SystemProtectedConfig *)cfg
                                     authData:(const void *)auth
{
	(void)auth;
	if (cfg != nil) {
		if (cfg.biometryEnabled >= 0) _sysBiometryEnabled = cfg.biometryEnabled ? 1 : 0;
		if (cfg.unlockEnabled >= 0) _sysUnlockEnabled = cfg.unlockEnabled ? 1 : 0;
		if (cfg.identificationEnabled >= 0) _sysIdentEnabled = cfg.identificationEnabled ? 1 : 0;
		if (cfg.loginEnabled >= 0) _sysLoginEnabled = cfg.loginEnabled ? 1 : 0;
		if (cfg.unlockTokenMaxLifetime > 0) _sysUnlockLifetime = cfg.unlockTokenMaxLifetime;
		[self savePersistedConfig];
	}
	return 0;
}

/* On 23G90 the server appends the new operation before calling perform*.
 * switchToNextBioOperation: retires the oldest active operation. */
- (void)finishInterruptedOperation:(BiometricOperation *)op
{
	if (op == nil || [self activeBioOpsQueue].firstObject != op) {
		return;
	}
	if (op.status == 4) {
		uint32_t message = [op cancelledMessage];
		if (message != 0) {
			[self sendStatusMessage:message toClient:op.client];
		}
	}
	[self switchToNextBioOperation:YES];
}

- (void)activateDeviceOperation:(BiometricOperation *)op
{
	BiometricOperation *previous = _currentOp;
	_currentOp = op;
	if (previous != nil && previous != op) {
		[self finishInterruptedOperation:previous];
	}
}

- (int)initEnrollOperation:(BiometricEnrollOperation *)op
             biometricType:(int)biometricType
                    userID:(uint32_t)userID
                   options:(NSDictionary *)options
                    client:(id)client
{
	NSNumber *ctc = options[@"BKOptionEnrollClientToComplete"];
	BOOL clientToComplete = [ctc isKindOfClass:[NSNumber class]] ? ctc.boolValue : NO;
	atomic_store(&_enrollClientToComplete, clientToComplete);
	/* Touch the preview tap marker before BiometricKitUI brings up IMX615 so
	 * cameracaptured publishes frames from its very first preview frame. */
	wf_touch_tap_request();
	wklog("initEnrollOperation type=%d uid=%u clientToComplete=%d opts=%s",
	    biometricType, userID, clientToComplete ? 1 : 0,
	    options ? options.description.UTF8String : "nil");
	return [super initEnrollOperation:op biometricType:biometricType userID:userID
	    options:options client:client];
}

- (int)enrollContinue
{
	/* 23G90 BiometricKit calls enrollContinue routinely from statusMessage:;
	 * it does NOT signal Scan 2 or completion. */
	return 0;
}

- (int)suspendEnrollment:(BOOL)suspend withClient:(id)client
{
	(void)client;
	uint64_t cur = atomic_load(&_activeSeq);
	if (suspend) {
		atomic_store(&_suspendSeq, cur);
		wklog("suspendEnrollment suspend=1 seq=%llu", (unsigned long long)cur);
	} else {
		atomic_store(&_suspendSeq, 0);
		wklog("suspendEnrollment suspend=0 (resume) seq=%llu", (unsigned long long)cur);
	}
	if (_enrollEventSem != nil) {
		dispatch_semaphore_signal(_enrollEventSem);
	}
	return 0;
}

- (int)completeEnrollmentWithClient:(id)client
{
	(void)client;
	uint64_t cur = atomic_load(&_activeSeq);
	int64_t now = wf_now_ms();
	/* 23G90 BiometricKitUI calls completeEnrollmentWithClient: TWICE on a single
	 * BKEnrollPearlOperation:
	 *   1st call: end of State 5 (Scan 1 -> 1.0 s delay -> State 6 "Continue").
	 *             Duplicate calls may arrive within that 1.0 s window while state==5.
	 *   2nd call: end of State 7 (Scan 2 -> 0.50 s delay -> State 8 -> enrollResult -> State 10). */
	if (atomic_load(&_pass1CompleteSeq) != cur) {
		atomic_store(&_pass1CompleteAtMs, now);
		atomic_store(&_pass1CompleteSeq, cur);
		wklog("completeEnrollmentWithClient seq=%llu pass=1 (State 5 -> State 6)",
		    (unsigned long long)cur);
	} else {
		int64_t p1At = atomic_load(&_pass1CompleteAtMs);
		if (now - p1At < (int64_t)WPEARL_ENROLL_PASS1_DEBOUNCE_MS) {
			wklog("completeEnrollmentWithClient seq=%llu pass=1-dup (%lld ms)",
			    (unsigned long long)cur, (long long)(now - p1At));
		} else if (atomic_load(&_finalCompleteSeq) != cur) {
			atomic_store(&_finalCompleteAtMs, now);
			atomic_store(&_finalCompleteSeq, cur);
			wklog("completeEnrollmentWithClient seq=%llu pass=2 FINAL (State 7 -> State 8)",
			    (unsigned long long)cur);
		}
	}
	if (_enrollEventSem != nil) {
		dispatch_semaphore_signal(_enrollEventSem);
	}
	return 0;
}

static float
wpearl_clampf(float v, float lo, float hi)
{
	if (!isfinite(v)) return 0.0f;
	if (v < lo) return lo;
	if (v > hi) return hi;
	return v;
}

- (int)performEnrollCommand:(BiometricEnrollOperation *)op
{
	if (op == nil || op.userID != WPEARL_ACCOUNT_UID) {
		return EINVAL;
	}
	uint64_t seq = atomic_fetch_add(&_activeSeq, 1) + 1;
	atomic_store(&_pass1CompleteSeq, 0);
	atomic_store(&_pass1CompleteAtMs, 0);
	atomic_store(&_finalCompleteSeq, 0);
	atomic_store(&_finalCompleteAtMs, 0);
	atomic_store(&_suspendSeq, 0);
	BOOL clientToComplete = atomic_load(&_enrollClientToComplete);
	while (_enrollEventSem != nil &&
	    dispatch_semaphore_wait(_enrollEventSem, DISPATCH_TIME_NOW) == 0) {
	}
	uint32_t uid = op.userID;
	BiometricKitXPCExportedClientObject *client = op.client;
	dispatch_queue_t cmdQ = [self cmdDispatchQueue] ?: dispatch_get_main_queue();
	BOOL clientHasEnrollUpdate = [client respondsToSelector:@selector(enrollUpdate:)];
	[self activateDeviceOperation:op];

	dispatch_async(_hwQueue, ^{
		@autoreleasepool {
		wklog("enroll start uid=%u seq=%llu hasEnrollUpdate=%d existing=%d",
		    uid, (unsigned long long)seq, clientHasEnrollUpdate ? 1 : 0,
		    self->_hasIdentity ? 1 : 0);
		WFFaceCamera *cam = [[WFFaceCamera alloc] init];
		NSError *err = nil;
		if (![cam startPreferTap:YES error:&err]) {
			const char *reason = err ? err.localizedDescription.UTF8String : "unknown";
			wf_log("bkdm.pearl: enroll camera start failed: %s", reason);
			wklog("enroll camera start failed: %s", reason);
			dispatch_async(cmdQ, ^{
				if (atomic_load(&self->_activeSeq) == seq) {
					if (self->_currentOp == op) {
						self->_currentOp = nil;
					}
					/* Never send enrollResult:nil; BiometricKitUI asserts enrolledIdentity != nil. */
					[self sendStatusMessage:WPEARL_STATUS_ENROLL_FAILED toClient:client];
					[self switchToNextBioOperation:YES];
				}
			});
			return;
		}
		wklog("enroll camera started");

		__block uint32_t wireFrame = 0u;
		void (^emitEnrollUpdate)(uint16_t, bool, bool, float, float, float, bool, uint8_t) =
		    ^(uint16_t pct, bool facePresent, bool multi, float pitchDeg,
		      float yawDeg, float rollDeg, bool centerDone, uint8_t secMask) {
			if (!clientHasEnrollUpdate || atomic_load(&self->_activeSeq) != seq) {
				return;
			}
			struct wpearl_enroll_node_info node;
			wpearl_enroll_node_init(&node, pct, facePresent, multi,
			    pitchDeg, yawDeg, rollDeg, ++wireFrame, centerDone, secMask);
			NSData *pkt = [NSData dataWithBytes:&node length:sizeof(node)];
			dispatch_async(cmdQ, ^{
				if (atomic_load(&self->_activeSeq) == seq) {
					[client enrollUpdate:pkt];
				}
			});
		};

		NSMutableArray<WFFacePrint *> *prints = [NSMutableArray array];
		const NSUInteger want = WPEARL_ENROLL_SAMPLES;
		NSUInteger targetPrints = want;
		int64_t deadline = wf_now_ms() + WPEARL_ENROLL_TIMEOUT_MS;
		struct wpearl_enroll_cluster_state cstate;
		wpearl_enroll_cluster_init(&cstate);
		struct wpearl_enroll_thresholds ethr;
		wpearl_enroll_thresholds_for_kind(WPEARL_PRINT_KIND_ANFR, &ethr);
		WFFacePrintKind activeKind = WFFacePrintKindAppleFace;
		BOOL haveKind = NO;
		__block uint8_t sectorMask = 0u;
		__block uint32_t pillMask = 0u;
		__block uint32_t sweepIdx = 0u;
		BOOL centerSent = NO;
		BOOL ringWarmupDone = NO;
		__block BOOL scan2Active = NO;
		BOOL completedByClient = NO;
		unsigned faceSeenCount = 0;
		unsigned usableSeenCount = 0;
		unsigned outlierRejects = 0;
		const float kRadToDeg = 57.2957795f;
		const float kSweepRadiusDeg = 16.0f;
		const double kTwoPi = 6.283185307179586;

		void (^emitSweepBins)(unsigned, uint16_t) = ^(unsigned count, uint16_t pct) {
			for (unsigned k = 0; k < count && atomic_load(&self->_activeSeq) == seq; k++) {
				if (atomic_load(&self->_finalCompleteSeq) == seq ||
				    atomic_load(&self->_suspendSeq) == seq) {
					break;
				}
				if (!scan2Active && atomic_load(&self->_pass1CompleteSeq) == seq) {
					break;
				}
				unsigned bin = sweepIdx % WPEARL_RING_BINS;
				/* Prefer the next uncovered bin if any remain. */
				if (pillMask != 0xffffffffu) {
					for (unsigned probe = 0; probe < WPEARL_RING_BINS; probe++) {
						unsigned cand = (sweepIdx + probe) % WPEARL_RING_BINS;
						if ((pillMask & (1u << cand)) == 0u) {
							bin = cand;
							break;
						}
					}
				}
				sweepIdx = (bin + 1u) % WPEARL_RING_BINS;
				pillMask |= (1u << bin);
				uint8_t sm = sectorMask | (uint8_t)(1u << ((bin * 8u) / WPEARL_RING_BINS));
				double ang = ((double)bin + 0.5) * (kTwoPi / (double)WPEARL_RING_BINS);
				float pDeg = WPEARL_NEUTRAL_PITCH_DEG;
				float yDeg = 0.0f;
				wpearl_ring_angle_to_pitch_yaw(ang, kSweepRadiusDeg, &pDeg, &yDeg);
				emitEnrollUpdate(pct, true, false, pDeg, yDeg, 0.0f, true, sm);
				wf_sleep_ms(30);
			}
		};

		/* Main capture + interactive/guided Pearl ring loop:
		 *   Pass 1 (State 4->5): lock center, collect 6 prints, fill Scan 1 ring ->
		 *     client calls completeEnrollmentWithClient: #1 (State 5 -> 1.0 s -> State 6).
		 *   Pass 2 (State 6->7): wait out 1.25 s quiet window, stream live poses + gentle
		 *     sweep so Scan 2 fills smoothly once user taps "Continue" ->
		 *     client calls completeEnrollmentWithClient: #2 (State 7 -> 0.50 s -> State 8). */
		int64_t lastPass2NudgeMs = 0;
		while (atomic_load(&_activeSeq) == seq && wf_now_ms() < deadline) {
			if (atomic_load(&_finalCompleteSeq) == seq && prints.count >= 2u) {
				completedByClient = YES;
				break;
			}
			/* Pause cleanly if the host app backgrounds / suspends enrollment. */
			if (atomic_load(&_suspendSeq) == seq) {
				wklog("enroll paused (suspended) pass=%d prints=%u",
				    scan2Active ? 2 : 1, (unsigned)prints.count);
				while (atomic_load(&_activeSeq) == seq &&
				    atomic_load(&_suspendSeq) == seq &&
				    atomic_load(&_finalCompleteSeq) != seq) {
					if (self->_enrollEventSem != nil) {
						(void)dispatch_semaphore_wait(self->_enrollEventSem,
						    dispatch_time(DISPATCH_TIME_NOW, 200 * NSEC_PER_MSEC));
					} else {
						wf_sleep_ms(150);
					}
				}
				deadline = wf_now_ms() + WPEARL_ENROLL_TIMEOUT_MS;
				if (atomic_load(&_activeSeq) != seq) {
					break;
				}
				if (atomic_load(&_finalCompleteSeq) == seq && prints.count >= 2u) {
					completedByClient = YES;
					break;
				}
			}
			/* Transition Pass 1 -> Pass 2 once State 5 emits completeEnrollmentWithClient: #1. */
			if (!scan2Active && atomic_load(&_pass1CompleteSeq) == seq) {
				scan2Active = YES;
				int64_t p1At = atomic_load(&_pass1CompleteAtMs);
				wklog("enroll Pass 1 done -> quiet %u ms before Scan 2 (prints=%u)",
				    WPEARL_ENROLL_PASS1_QUIET_MS, (unsigned)prints.count);
				/* Stay quiet while BiometricKitUI's 1.0 s State 5->6 timer fires. */
				while (atomic_load(&_activeSeq) == seq &&
				    atomic_load(&_finalCompleteSeq) != seq) {
					int64_t el = wf_now_ms() - p1At;
					if (el >= (int64_t)WPEARL_ENROLL_PASS1_QUIET_MS) {
						break;
					}
					wf_sleep_ms(40);
				}
				if (atomic_load(&_activeSeq) != seq) {
					break;
				}
				pillMask = 0u;
				sweepIdx = 0u;
				ringWarmupDone = NO;
				NSUInteger nextTarget = prints.count + WPEARL_ENROLL_SCAN2_SAMPLES;
				if (nextTarget > WFFACE_TEMPLATE_MAX) {
					nextTarget = WFFACE_TEMPLATE_MAX;
				}
				targetPrints = nextTarget;
				/* Give user generous time on State 6 ("Continue") + Scan 2. */
				deadline = wf_now_ms() + 90000;
				lastPass2NudgeMs = wf_now_ms();
				/* Ensure _bioKitCompletionPercentage reaches 1.0 for State 7 completion. */
				dispatch_async(cmdQ, ^{
					if (atomic_load(&self->_activeSeq) == seq) {
						[self sendStatusMessage:(WPEARL_STATUS_ENROLL_PROGRESS + 255u) toClient:client];
					}
				});
				wklog("enroll Pass 2 ready prints=%u target=%u",
				    (unsigned)prints.count, (unsigned)targetPrints);
				continue;
			}
			@autoreleasepool {
			CVPixelBufferRef pb = NULL;
			if (![cam grabPixelBuffer:&pb timeoutMs:350]) {
				if (centerSent && scan2Active && prints.count >= want) {
					emitSweepBins(1u, 100u);
				}
				continue;
			}
			wf_face_info info;
			WFFacePrint *fp = wf_face_print_from_pixel_buffer(pb, &info);
			CVPixelBufferRelease(pb);
			if (!info.ok) {
				emitEnrollUpdate(scan2Active ? 100u : 0u, false, false,
				    WPEARL_NEUTRAL_PITCH_DEG, 0.0f, 0.0f, centerSent, sectorMask);
				continue;
			}
			faceSeenCount++;
			if (info.multiple_faces) {
				emitEnrollUpdate(scan2Active ? 100u : 0u, true, true,
				    WPEARL_NEUTRAL_PITCH_DEG, 0.0f, 0.0f, centerSent, sectorMask);
				continue;
			}

			float liveYawDeg = info.has_pose
			    ? wpearl_clampf(info.yaw_rad * kRadToDeg * 1.8f, -26.0f, 26.0f) : 0.0f;
			float livePitchRel = info.has_pose
			    ? wpearl_clampf(info.pitch_rad * kRadToDeg * 1.8f, -24.0f, 24.0f) : 0.0f;
			float livePitchDeg = WPEARL_NEUTRAL_PITCH_DEG + livePitchRel;
			float liveRollDeg = info.has_pose
			    ? wpearl_clampf(info.roll_rad * kRadToDeg, -30.0f, 30.0f) : 0.0f;

			/* Calibrate BKUIPearlEnrollView _pitchCorrection on -20 deg and
			 * transition State 4 (Positioning) -> State 5 (Scan 1) via center=3. */
			if (!centerSent && info.usable) {
				for (int c = 0; c < 6 && atomic_load(&_activeSeq) == seq; c++) {
					emitEnrollUpdate(10u, true, false,
					    WPEARL_NEUTRAL_PITCH_DEG, 0.0f, 0.0f, false, 0u);
					wf_sleep_ms(20);
				}
				emitEnrollUpdate(100u, true, false,
				    WPEARL_NEUTRAL_PITCH_DEG, 0.0f, 0.0f, true, 0u);
				centerSent = YES;
				wklog("enroll center locked -> scan state (area=%.3f)", (double)info.area_frac);
				wf_sleep_ms(220);
			}

			/* Once in Scan state, prime the >10 frame fill threshold with live pose. */
			if (centerSent && !ringWarmupDone) {
				ringWarmupDone = YES;
				for (int w = 0; w < 11 && atomic_load(&_activeSeq) == seq &&
				    atomic_load(&_suspendSeq) != seq &&
				    atomic_load(&_finalCompleteSeq) != seq; w++) {
					if (!scan2Active && atomic_load(&_pass1CompleteSeq) == seq) {
						break;
					}
					double ang = ((double)w / 11.0) * (kTwoPi / 8.0);
					float pDeg = livePitchDeg;
					float yDeg = liveYawDeg;
					if (wpearl_ring_bin_from_pitch_yaw(pDeg, yDeg) < 0) {
						wpearl_ring_angle_to_pitch_yaw(ang, kSweepRadiusDeg, &pDeg, &yDeg);
					}
					emitEnrollUpdate(100u, true, false, pDeg, yDeg, liveRollDeg, true, sectorMask);
					wf_sleep_ms(18);
				}
			}

			if (centerSent) {
				int liveBin = wpearl_ring_bin_from_pitch_yaw(livePitchDeg, liveYawDeg);
				if (liveBin >= 0) {
					pillMask |= (1u << (unsigned)liveBin);
					sectorMask |= (uint8_t)(1u << (((unsigned)liveBin * 8u) / WPEARL_RING_BINS));
					emitEnrollUpdate(100u, true, false,
					    livePitchDeg, liveYawDeg, liveRollDeg, true, sectorMask);
				}
				/* In Pass 2 (State 6/7), continuously sweep ring bins gently while a face
				 * is visible so State 7 fills smoothly right after the user taps "Continue",
				 * regardless of how long they pause on State 6. */
				if (scan2Active && info.usable) {
					int64_t nowNudge = wf_now_ms();
					if (nowNudge - lastPass2NudgeMs >= 90) {
						lastPass2NudgeMs = nowNudge;
						if (pillMask == 0xffffffffu) {
							pillMask = 0u;
						}
						emitSweepBins(2u, 100u);
					}
				}
			}

			if (fp == nil || !info.usable) {
				continue;
			}
			usableSeenCount++;
			if (!haveKind) {
				activeKind = fp.kind;
				wpearl_enroll_thresholds_for_kind((int)activeKind, &ethr);
				haveKind = YES;
			} else if (fp.kind != activeKind) {
				continue;
			}

			if (prints.count < targetPrints) {
				int64_t now = wf_now_ms();
				int sec = info.has_pose
				    ? wpearl_pose_sector_from_angles(info.yaw_rad, info.pitch_rad) : -1;
				bool isNewSector = (sec >= 0 && (sectorMask & (uint8_t)(1u << sec)) == 0u);
				float distAnchor = 0.0f;
				float nearest = 0.0f;
				if (prints.count > 0) {
					NSError *de = nil;
					if (![fp computeDistance:&distAnchor toFeaturePrintObservation:prints[0]
					    error:&de]) {
						distAnchor = INFINITY;
					}
					nearest = INFINITY;
					(void)wf_best_distance(fp, prints, &nearest);
				}
				wpearl_enroll_decision dec = wpearl_enroll_cluster_step(
				    &cstate, &ethr, (uint32_t)prints.count, distAnchor, nearest,
				    isNewSector, now);
				if (dec == WPEARL_ENROLL_REJECT_OUTLIER) {
					outlierRejects++;
					if (outlierRejects <= 8u || (outlierRejects % 10u) == 0u) {
						wklog("enroll reject outlier kind=%d cnt=%u d0=%.3f dmin=%.3f max=%.3f/%.3f",
						    (int)activeKind, (unsigned)prints.count, distAnchor, nearest,
						    ethr.anchor_max, ethr.nearest_max);
					}
					continue;
				}
				if (dec == WPEARL_ENROLL_REPLACE_ANCHOR) {
					wklog("enroll slide unconfirmed anchor kind=%d d0=%.3f",
					    (int)activeKind, distAnchor);
					[prints removeAllObjects];
					[prints addObject:fp];
					sectorMask = (sec >= 0) ? (uint8_t)(1u << sec) : 0u;
					continue;
				}
				if (dec == WPEARL_ENROLL_ACCEPT) {
					[prints addObject:fp];
					if (sec >= 0) {
						sectorMask |= (uint8_t)(1u << sec);
					}
					uint32_t progress;
					if (!scan2Active) {
						progress = (uint32_t)((prints.count * 128u) / (want ? want : 1u));
						if (progress < 16u) progress = 16u;
						if (progress > 128u) progress = 128u;
					} else {
						progress = 255u;
					}
					uint32_t msg = WPEARL_STATUS_ENROLL_PROGRESS + progress;
					wklog("enroll sample=%u/%u pass=%d kind=%d progress=%u area=%.3f sec=%d mask=0x%02x pills=0x%08x yaw=%.2f pitch=%.2f d0=%.3f",
					    (unsigned)prints.count, (unsigned)targetPrints, scan2Active ? 2 : 1,
					    (int)activeKind, progress, (double)info.area_frac, sec,
					    (unsigned)sectorMask, (unsigned)pillMask,
					    (double)info.yaw_rad, (double)info.pitch_rad, (double)distAnchor);
					dispatch_async(cmdQ, ^{
						if (atomic_load(&self->_activeSeq) == seq) {
							[self sendStatusMessage:msg toClient:client];
						}
					});
					/* Advance circular pills proportionally with each captured sample. */
					if (centerSent && !scan2Active) {
						emitSweepBins(5u, 100u);
					}
				}
			}

			/* Pass 1 completion: once Scan 1 has all required samples, finish sweeping all
			 * 32 ring bins and wait for State 5's completeEnrollmentWithClient: #1.
			 * (Non-UI clients with clientToComplete=NO finalize directly here.) */
			if (!scan2Active && prints.count >= targetPrints && centerSent) {
				if (pillMask != 0xffffffffu) {
					unsigned rem = 0u;
					for (unsigned b = 0; b < WPEARL_RING_BINS; b++) {
						if ((pillMask & (1u << b)) == 0u) rem++;
					}
					emitSweepBins(rem, 100u);
				}
				for (unsigned p = 0; p < 16u && atomic_load(&_activeSeq) == seq &&
				    atomic_load(&_pass1CompleteSeq) != seq &&
				    atomic_load(&_suspendSeq) != seq; p++) {
					double ang = ((double)p / 16.0) * kTwoPi;
					float pDeg = WPEARL_NEUTRAL_PITCH_DEG;
					float yDeg = 0.0f;
					wpearl_ring_angle_to_pitch_yaw(ang, kSweepRadiusDeg, &pDeg, &yDeg);
					emitEnrollUpdate(100u, true, false, pDeg, yDeg, 0.0f, true, 0xffu);
					wf_sleep_ms(35);
				}
				if (!clientToComplete) {
					break;
				}
				wklog("enroll Pass 1 ring complete prints=%u wireFrames=%u waiting State 5 complete",
				    (unsigned)prints.count, wireFrame);
				int64_t waitEnd = wf_now_ms() + 8000;
				while (atomic_load(&_activeSeq) == seq && wf_now_ms() < waitEnd) {
					if (atomic_load(&_pass1CompleteSeq) == seq ||
					    atomic_load(&_finalCompleteSeq) == seq ||
					    atomic_load(&_suspendSeq) == seq) {
						break;
					}
					if (self->_enrollEventSem != nil) {
						(void)dispatch_semaphore_wait(self->_enrollEventSem,
						    dispatch_time(DISPATCH_TIME_NOW, 120 * NSEC_PER_MSEC));
					} else {
						wf_sleep_ms(100);
					}
					if (atomic_load(&_pass1CompleteSeq) == seq ||
					    atomic_load(&_finalCompleteSeq) == seq ||
					    atomic_load(&_suspendSeq) == seq) {
						break;
					}
					emitSweepBins(2u, 100u);
				}
				if (atomic_load(&_pass1CompleteSeq) == seq ||
				    atomic_load(&_suspendSeq) == seq) {
					continue;
				}
				break;
			}
			}
		}
		uint64_t framesSeen = [cam framesReceived];
		[cam stop];
		if (atomic_load(&_activeSeq) != seq) {
			wklog("enroll canceled seq=%llu frames=%llu faces=%u usable=%u",
			    (unsigned long long)seq, (unsigned long long)framesSeen,
			    faceSeenCount, usableSeenCount);
			return;
		}
		BOOL saved = NO;
		if (prints.count >= 2u && (prints.count >= want || completedByClient)) {
			float worst = 0.0f;
			for (NSUInteger i = 0; i < prints.count; i++) {
				for (NSUInteger j = i + 1; j < prints.count; j++) {
					float d = 0.0f;
					NSError *e = nil;
					if ([prints[i] computeDistance:&d
					    toFeaturePrintObservation:prints[j] error:&e] && d > worst) {
						worst = d;
					}
				}
			}
			wf_log("bkdm.pearl: enroll samples=%u kind=%d worst=%.3f limit=%.3f sectors=0x%02x clientComplete=%d",
			    (unsigned)prints.count, (int)activeKind, worst, ethr.pair_max,
			    (unsigned)sectorMask, completedByClient ? 1 : 0);
			wklog("enroll consistency samples=%u kind=%d frames=%llu faces=%u worst=%.3f limit=%.3f sectors=0x%02x clientComplete=%d",
			    (unsigned)prints.count, (int)activeKind, (unsigned long long)framesSeen,
			    faceSeenCount, worst, ethr.pair_max, (unsigned)sectorMask,
			    completedByClient ? 1 : 0);
			if (worst <= ethr.pair_max) {
				NSMutableArray<WFFacePrint *> *toSave = [NSMutableArray arrayWithArray:prints];
				/* If augmenting an existing enrollment (Scan 2), merge compatible Scan 1 prints. */
				if (self->_hasIdentity) {
					float prevThr = 0.0f;
					NSArray<WFFacePrint *> *prev = wf_templates_for(uid, NAN, &prevThr);
					if (prev != nil) {
						for (WFFacePrint *pp in prev) {
							if (toSave.count >= WFFACE_TEMPLATE_MAX) {
								break;
							}
							if (pp.kind != activeKind) {
								continue;
							}
							float dmin = INFINITY;
							if (wf_best_distance(pp, prints, &dmin) && dmin <= ethr.pair_max) {
								[toSave addObject:pp];
							}
						}
					}
				}
				float saveThr = wf_default_threshold_for_prints(toSave);
				NSError *serr = nil;
				saved = wf_save_templates(uid, toSave, saveThr, &serr);
				if (!saved) {
					wf_log("bkdm.pearl: enroll save failed: %s",
					    serr ? serr.localizedDescription.UTF8String : "unknown");
					wklog("enroll save failed");
				} else {
					wklog("enroll saved total=%u (new=%u) thr=%.3f",
					    (unsigned)toSave.count, (unsigned)prints.count, (double)saveThr);
				}
			}
		}
		if (!saved) {
			BOOL timedOut = (wf_now_ms() >= deadline);
			uint32_t failStatus = timedOut ? WPEARL_STATUS_ENROLL_TIMEOUT :
			    WPEARL_STATUS_ENROLL_FAILED;
			wf_log("bkdm.pearl: enroll failed samples=%u/%u frames=%llu faces=%u status=%u",
			    (unsigned)prints.count, (unsigned)want,
			    (unsigned long long)framesSeen, faceSeenCount, failStatus);
			wklog("enroll failed samples=%u/%u frames=%llu faces=%u status=%u",
			    (unsigned)prints.count, (unsigned)want,
			    (unsigned long long)framesSeen, faceSeenCount, failStatus);
			dispatch_async(cmdQ, ^{
				if (atomic_load(&self->_activeSeq) == seq) {
					if (self->_currentOp == op) {
						self->_currentOp = nil;
					}
					/* Never send enrollResult:nil; fail via BKEnrollOperation statusMessage. */
					[self sendStatusMessage:failStatus toClient:client];
					[self switchToNextBioOperation:YES];
				}
			});
			return;
		}
		struct { uint8_t b[16]; } uuidBox;
		memset(&uuidBox, 0, sizeof(uuidBox));
		BOOL reuse = self->_hasIdentity;
		if (reuse) {
			memcpy(uuidBox.b, self->_identityUUID, 16);
		} else {
			NSUUID *u = [NSUUID UUID];
			[u getUUIDBytes:uuidBox.b];
			(void)[self persistIdentityUUID:uuidBox.b forUid:uid];
		}
		BiometricKitIdentity *ident = [self makeIdentityWithUUID:uuidBox.b];
		/* Let BiometricKitUI's 0.50 s State 7->8 transition complete before
		 * enrollResult triggers finishedWithIdentity's 0.40 s -> setState:10. */
		int64_t completeAt = atomic_load(&self->_finalCompleteAtMs);
		if (completeAt > 0) {
			while (atomic_load(&self->_activeSeq) == seq) {
				int64_t elapsed = wf_now_ms() - completeAt;
				if (elapsed >= (int64_t)WPEARL_ENROLL_COMPLETE_SETTLE_MS) {
					break;
				}
				int64_t rem = (int64_t)WPEARL_ENROLL_COMPLETE_SETTLE_MS - elapsed;
				wf_sleep_ms((uint32_t)(rem > 50 ? 50 : rem));
			}
		}
		if (atomic_load(&self->_activeSeq) != seq) {
			wklog("enroll canceled during settle seq=%llu", (unsigned long long)seq);
			return;
		}
		NSDictionary *enrollDetails = @{
			@"BKEnrollDetailGlassesDetected": @NO,
		};
		wklog("enroll complete uid=%u type=%d frames=%llu wireFrames=%u clientComplete=%d sending enrollResult",
		    uid, ident ? ident.type : -1, (unsigned long long)framesSeen, wireFrame,
		    completedByClient ? 1 : 0);
		dispatch_sync(cmdQ, ^{
			if (atomic_load(&self->_activeSeq) != seq) {
				return;
			}
			memcpy(self->_identityUUID, uuidBox.b, 16);
			self->_hasIdentity = YES;
			self->_templatePresent = YES;
			(void)[self publishEnrolledIdentity:ident];
			if (self->_currentOp == op) {
				self->_currentOp = nil;
			}
			[self sendStatusMessage:(WPEARL_STATUS_ENROLL_PROGRESS + 255u) toClient:client];
			[client enrollResult:ident details:enrollDetails];
			[self switchToNextBioOperation:YES];
		});
		}
	});
	return 0;
}

- (void)deliverMatchFailure:(uint32_t)uid
                     client:(BiometricKitXPCExportedClientObject *)client
                       cmdQ:(dispatch_queue_t)cmdQ
                        seq:(uint64_t)seq
                         op:(BiometricOperation *)op
               noBioLockout:(BOOL)noBioLockout
              stopOnSuccess:(BOOL)stopOnSuccess
                    stopNow:(BOOL *)stopNow
{
	__block BOOL lockedNow = NO;
	dispatch_sync(cmdQ, ^{
		if (atomic_load(&self->_activeSeq) != seq) {
			if (stopNow != NULL) {
				*stopNow = YES;
			}
			return;
		}
		if (!noBioLockout) {
			self->_bioFailCount++;
			if (self->_bioFailCount >= WPEARL_MAX_BIO_FAILS) {
				self->_bioLockedOut = YES;
				(void)wf_face_drop();
				[self postGeneralLockoutStateNotification];
			}
		}
		uint64_t nowMs = (uint64_t)([[NSDate date] timeIntervalSince1970] * 1000.0);
		self->_lastMatch.time_ms = nowMs;
		self->_lastMatch.result = 0u;
		memset(&self->_lastMatch.ident, 0, sizeof(self->_lastMatch.ident));
		uint32_t sks = 0;
		[self performGetSKSLockStateCommand:uid outState:&sks];
		lockedNow = !noBioLockout && wpearl_sks_is_locked_out(sks);
		if (lockedNow) {
			if (self->_currentOp == op) {
				self->_currentOp = nil;
			}
			[self sendStatusMessage:WPEARL_STATUS_FINGER_OFF toClient:client];
		}
		NSDictionary *details = @{
			@"BKMatchDetailLockoutState": @(sks),
			@"BKMatchDetailUnlocked": @NO,
			@"BKMatchDetailCredentialAdded": @NO,
			@"BKMatchDetailResultIgnored": @NO,
		};
		[client matchResult:nil details:details];
		if (lockedNow) {
			[self switchToNextBioOperation:YES];
		}
	});
	if (lockedNow && stopNow != NULL) {
		*stopNow = YES;
	}
}

- (int)performMatchCommand:(BiometricMatchOperation *)op
{
	if (op == nil) {
		return EINVAL;
	}
	uint64_t seq = atomic_fetch_add(&_activeSeq, 1) + 1;
	[self activateDeviceOperation:op];
	uint32_t uid = op.userID;
	BOOL forUnlock = op.forUnlock;
	BOOL forCredentialSet = op.forCredentialSet;
	BOOL isExtend = (op == _extendEnrollOp) && !forUnlock && !forCredentialSet;
	BOOL stopOnSuccess = isExtend ? NO : (op.stopOnSuccess || forUnlock || forCredentialSet);
	BOOL noBioLockout = op.noBioLockout;
	NSData *acmData = [op.acmContext copy];
	NSData *selectedBlob = [op.selectedIdentitiesBlob copy];
	BiometricKitXPCExportedClientObject *client = op.client;
	dispatch_queue_t cmdQ = [self cmdDispatchQueue] ?: dispatch_get_main_queue();

	dispatch_async(_hwQueue, ^{
		@autoreleasepool {
		float threshold = 0.0f;
		NSArray<WFFacePrint *> *templates = wf_templates_for(uid, NAN, &threshold);
		if (templates == nil || templates.count == 0u || !self->_hasIdentity) {
			dispatch_async(cmdQ, ^{
				if (atomic_load(&self->_activeSeq) == seq) {
					if (self->_currentOp == op) {
						self->_currentOp = nil;
					}
					[self switchToNextBioOperation:YES];
				}
			});
			return;
		}
		wklog("match start uid=%u seq=%llu unlock=%d cred=%d", uid,
		    (unsigned long long)seq, forUnlock ? 1 : 0, forCredentialSet ? 1 : 0);
		WFFaceCamera *cam = [[WFFaceCamera alloc] init];
		NSError *err = nil;
		if (![cam startPreferTap:NO error:&err]) {
			wf_log("bkdm.pearl: match camera start failed: %s",
			    err ? err.localizedDescription.UTF8String : "unknown");
			wklog("match camera start failed");
			dispatch_async(cmdQ, ^{
				if (atomic_load(&self->_activeSeq) == seq) {
					if (self->_currentOp == op) {
						self->_currentOp = nil;
					}
					[self switchToNextBioOperation:YES];
				}
			});
			return;
		}
		wfface_policy policy;
		wfface_policy_default(&policy);
		if (templates.firstObject.kind == WFFacePrintKindAppleFace &&
		    threshold < WFFACE_ANFR_THRESHOLD) {
			threshold = WFFACE_ANFR_THRESHOLD;
		}
		policy.threshold = threshold;
		wfface_sm sm;
		wfface_sm_init(&sm);
		int64_t deadline = wf_now_ms() +
		    (isExtend ? WPEARL_EXTEND_TIMEOUT_MS : WPEARL_MATCH_TIMEOUT_MS);
		int64_t lastRejectNotify = 0;
		BOOL stopNow = NO;
		while (!stopNow && atomic_load(&_activeSeq) == seq && wf_now_ms() < deadline) {
			@autoreleasepool {
			CVPixelBufferRef pb = NULL;
			if (![cam grabPixelBuffer:&pb timeoutMs:400]) {
				continue;
			}
			wf_face_info info;
			float best = INFINITY;
			BOOL settled = wf_inspect_frame(pb, templates, &info, &best);
			CVPixelBufferRelease(pb);
			if (!settled) {
				break;
			}
			int64_t now = wf_now_ms();
			wfface_feed_result feed = wfface_sm_feed(&sm, &policy, info.ok, info.usable,
			    isfinite(best) ? best : -1.0f, now);
			if (feed == WFFACE_FEED_MATCH) {
				const uint8_t *acm = NULL;
				uint32_t acmLen = 0;
				if (acmData != nil && acmData.length > 0 &&
				    acmData.length <= WFFACE_MAX_ACM_CTX) {
					acm = (const uint8_t *)acmData.bytes;
					acmLen = (uint32_t)acmData.length;
				}
				BOOL armUnlock = forUnlock && [self getEnabledForUnlock];
				struct wfface_match_req mreq;
				memset(&mreq, 0, sizeof(mreq));
				int rc = wf_face_match_ext(uid, armUnlock, forCredentialSet != NO,
				    acm, acmLen, &mreq);
				BOOL allowed = (rc == 0) &&
				    wpearl_selection_allows((const uint8_t *)selectedBlob.bytes,
				        selectedBlob.length, uid, self->_identityUUID);
				if (rc == 0 && allowed) {
					wklog("match ok uid=%u best=%.3f thr=%.3f armReq=%d credReq=%d acmLen=%u armed=%u cred=%u",
					    uid, best, threshold, armUnlock ? 1 : 0, forCredentialSet ? 1 : 0,
					    acmLen, mreq.bio_unlock_armed, mreq.acm_granted);
					__block BOOL shouldStop = stopOnSuccess;
					dispatch_sync(cmdQ, ^{
						if (atomic_load(&self->_activeSeq) != seq) {
							shouldStop = YES;
							return;
						}
						if (stopOnSuccess) {
							if (self->_currentOp == op) {
								self->_currentOp = nil;
							}
							[self sendStatusMessage:WPEARL_STATUS_FINGER_OFF toClient:client];
						}
						self->_bioFailCount = 0;
						BiometricKitIdentity *ident = [self identityForResultWithUid:uid
						    uuid:self->_identityUUID];
						if (ident != nil) {
							ident.matchCount += 1;
						}
						uint64_t nowMs = (uint64_t)([[NSDate date] timeIntervalSince1970] * 1000.0);
						self->_lastMatch.time_ms = nowMs;
						self->_lastMatch.result = 1u;
						self->_lastMatch.ident.uid = uid;
						memcpy(self->_lastMatch.ident.uuid, self->_identityUUID, 16);
						uint32_t sks = 0;
						[self performGetSKSLockStateCommand:uid outState:&sks];
						NSDictionary *details = @{
							@"BKMatchDetailLockoutState": @(sks),
							@"BKMatchDetailUnlocked": @(mreq.bio_unlock_armed != 0),
							@"BKMatchDetailCredentialAdded": @(mreq.acm_granted != 0),
							@"BKMatchDetailResultIgnored": @NO,
						};
						[client matchResult:ident details:details];
						if (stopOnSuccess) {
							[self switchToNextBioOperation:YES];
						}
					});
					if (shouldStop) {
						stopNow = YES;
						break;
					}
				} else {
					wf_log("bkdm.pearl: match gate rejected rc=%d allowed=%d",
					    rc, allowed ? 1 : 0);
					wklog("match gate rejected rc=%d allowed=%d", rc, allowed ? 1 : 0);
					[self deliverMatchFailure:uid client:client cmdQ:cmdQ seq:seq op:op
					    noBioLockout:noBioLockout stopOnSuccess:stopOnSuccess stopNow:&stopNow];
				}
			} else if (feed == WFFACE_FEED_REJECT && info.ok && info.usable) {
				if (now - lastRejectNotify >= 1200) {
					lastRejectNotify = now;
					wklog("match reject uid=%u best=%.3f thr=%.3f", uid, best, threshold);
					[self deliverMatchFailure:uid client:client cmdQ:cmdQ seq:seq op:op
					    noBioLockout:noBioLockout stopOnSuccess:stopOnSuccess stopNow:&stopNow];
				}
			} else if (feed == WFFACE_FEED_WINDOW_DONE) {
				wfface_sm_end_window(&sm, &policy, now);
			}
			}
		}
		[cam stop];
		}
	});
	return 0;
}

- (int)performPresenceDetectCommand:(BiometricPresenceDetectOperation *)op
{
	if (op == nil) {
		return EINVAL;
	}
	uint64_t seq = atomic_fetch_add(&_activeSeq, 1) + 1;
	[self activateDeviceOperation:op];
	BiometricKitXPCExportedClientObject *client = op.client;
	dispatch_queue_t cmdQ = [self cmdDispatchQueue] ?: dispatch_get_main_queue();
	dispatch_async(_hwQueue, ^{
		@autoreleasepool {
		WFFaceCamera *cam = [[WFFaceCamera alloc] init];
		NSError *err = nil;
		if (![cam start:&err]) {
			return;
		}
		int64_t deadline = wf_now_ms() + WPEARL_PRESENCE_TIMEOUT_MS;
		while (atomic_load(&_activeSeq) == seq && wf_now_ms() < deadline) {
			@autoreleasepool {
			CVPixelBufferRef pb = NULL;
			if (![cam grabPixelBuffer:&pb timeoutMs:400]) {
				continue;
			}
			wf_face_info info;
			WFFacePrint *fp = wf_face_print_from_pixel_buffer(pb, &info);
			CVPixelBufferRelease(pb);
			if (fp == nil || !info.ok || !info.usable) {
				continue;
			}
			__block BOOL done = NO;
			dispatch_sync(cmdQ, ^{
				if (atomic_load(&self->_activeSeq) == seq) {
					if (self->_currentOp == op) {
						self->_currentOp = nil;
					}
					[self sendStatusMessage:WPEARL_STATUS_FINGER_ON toClient:client];
					[self switchToNextBioOperation:YES];
					done = YES;
				}
			});
			if (done) {
				break;
			}
			}
		}
		[cam stop];
		}
	});
	return 0;
}

- (int)performCancelCommand
{
	uint64_t nextSeq = atomic_fetch_add(&_activeSeq, 1) + 1;
	if (_enrollEventSem != nil) {
		dispatch_semaphore_signal(_enrollEventSem);
	}
	wklog("performCancelCommand nextSeq=%llu", (unsigned long long)nextSeq);
	BiometricOperation *op = _currentOp;
	if (op != nil && op.status == 4) {
		dispatch_queue_t cmdQ = [self cmdDispatchQueue] ?: dispatch_get_main_queue();
		dispatch_async(cmdQ, ^{
			if (self->_currentOp == op && op.status == 4) {
				self->_currentOp = nil;
				[self finishInterruptedOperation:op];
			}
		});
	}
	return 0;
}

@end

static NSXPCListener *gPearlListener = nil;
static NSXPCListener *gPearlCompatListener = nil;
static WafflePearlXPCServer *gPearlServer = nil;
static dispatch_queue_t gPearlListenerQueue = nil;

extern "C" {

static void
wpearl_log_class_selectors(const char *clsName)
{
	Class cls = objc_getClass(clsName);
	if (cls == Nil) {
		return;
	}
	unsigned int count = 0;
	Method *methods = class_copyMethodList(cls, &count);
	if (methods == NULL) {
		return;
	}
	for (unsigned int i = 0; i < count; i++) {
		const char *sname = sel_getName(method_getName(methods[i]));
		if (sname == NULL) {
			continue;
		}
		if (strstr(sname, "enroll") != NULL || strstr(sname, "Enroll") != NULL ||
		    strstr(sname, "status") != NULL || strstr(sname, "Status") != NULL ||
		    strstr(sname, "pearl") != NULL || strstr(sname, "Pearl") != NULL ||
		    strstr(sname, "progress") != NULL || strstr(sname, "Progress") != NULL) {
			const char *enc = method_getTypeEncoding(methods[i]);
			wklog("sel %s -%s [%s]", clsName, sname, enc ? enc : "?");
		}
	}
	free(methods);
}

__attribute__((visibility("default")))
int
BKDMInitialize(void)
{
	@autoreleasepool {
		os_log_t log = os_log_create("com.apple.BiometricKit", "Daemon-Pearl");
		if (log != nil) {
			gWafflePearlLog = log;
			__osLog = log;
			__osLogTrace = log;
		}
		log = gWafflePearlLog ?: OS_LOG_DEFAULT;

		wklog("BKDMInitialize enter uid=%d euid=%d", (int)getuid(), (int)geteuid());
		wpearl_log_class_selectors("BiometricKitXPCServer");
		wpearl_log_class_selectors("BiometricKitXPCExportedClientObject");
		int fd = open(WFFACE_KDEV_PATH, O_RDWR | O_CLOEXEC);
		if (fd < 0) {
			wklog("open %s failed errno=%d", WFFACE_KDEV_PATH, errno);
			os_log_info(log, "WafflePearl: %s unavailable (errno=%d), skipping Face ID module",
			    WFFACE_KDEV_PATH, errno);
			/* 19 (ENODEV): biometrickitd treats the module as absent hardware without aborting. */
			return ENODEV;
		}
		gPearlServer = [[WafflePearlXPCServer alloc] initWithFaceFD:fd];
		if (gPearlServer == nil) {
			wklog("server alloc returned nil");
			close(fd);
			return EINVAL;
		}
		gPearlListenerQueue = dispatch_queue_create("com.apple.biometrickitd.xpcListenerQueue",
		    DISPATCH_QUEUE_SERIAL);
		NSXPCListener *(*initMach)(id, SEL, NSString *) =
		    (NSXPCListener *(*)(id, SEL, NSString *))objc_msgSend;
		for (NSString *name in @[@"com.apple.pearld", @"com.apple.biometrickitd"]) {
			NSXPCListener *l = initMach([NSXPCListener alloc],
			    sel_registerName("initWithMachServiceName:"), name);
			if (l == nil) {
				wklog("listener %s init returned nil", name.UTF8String);
				os_log_error(log, "WafflePearl: listener %{public}@ unavailable", name);
				continue;
			}
			wklog("listener %s ptr=%p", name.UTF8String, (__bridge void *)l);
			l.delegate = gPearlServer;
			if ([l respondsToSelector:@selector(_setQueue:)] && gPearlListenerQueue != nil) {
				[l _setQueue:gPearlListenerQueue];
			}
			[l resume];
			if (gPearlListener == nil) {
				gPearlListener = l;
			} else {
				gPearlCompatListener = l;
			}
		}
		if (gPearlListener == nil && gPearlCompatListener == nil) {
			wklog("no listener could be created; failing init");
			[gPearlServer shutdown];
			gPearlServer = nil;
			return EINVAL;
		}
		wklog("BKDMInitialize ok listener=%p compat=%p", (__bridge void *)gPearlListener, (__bridge void *)gPearlCompatListener);
		os_log_info(log, "WafflePearl: Face ID XPC listener active on com.apple.pearld");
		return 0;
	}
}

__attribute__((visibility("default")))
void
BKDMTerminate(void)
{
	@autoreleasepool {
		if (gPearlListener != nil) {
			[gPearlListener invalidate];
			gPearlListener = nil;
		}
		if (gPearlCompatListener != nil) {
			[gPearlCompatListener invalidate];
			gPearlCompatListener = nil;
		}
		if (gPearlServer != nil) {
			[gPearlServer shutdown];
			gPearlServer = nil;
		}
		gPearlListenerQueue = nil;
	}
}

} /* extern "C" */
