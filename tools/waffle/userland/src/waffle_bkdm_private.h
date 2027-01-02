/*
 * waffle_bkdm_private.h - Private BiometricSupport / BiometricKit Objective-C
 * declarations used by the OnePlus 12 (waffle) Pearl Face ID biometrickitd
 * plugin (libBKDM1.dylib).
 *
 * The selector signatures mirror the subset of the 23G90 BiometricSupport
 * BiometricKitXPCServer surface that the K90 Mesa plugin
 * (hackios-xnu-userland userland/src/services/bkdm1_private.h) verified and
 * that the stock biometrickitd + BiometricKit client pair drives.
 */

#ifndef _WAFFLE_BKDM_PRIVATE_H_
#define _WAFFLE_BKDM_PRIVATE_H_

#ifdef __OBJC__
#import <Foundation/Foundation.h>
#endif
#include <dispatch/dispatch.h>
#include <notify.h>
#include <os/log.h>
#include <stdbool.h>
#include <stdint.h>
#include <string.h>
#include <unistd.h>

#include "waffle_bkdm_policy.h"

#ifdef __OBJC__
extern os_log_t gWafflePearlLog;

@interface NSXPCListener (BiometricPrivate)
- (void)_setQueue:(dispatch_queue_t)queue;
@end

@interface BiometricKitIdentity : NSObject <NSSecureCoding, NSCopying>
+ (instancetype)biometricKitIdentity;
@property (nonatomic, strong) NSUUID *uuid;
@property (nonatomic, assign) uint32_t userID;
@property (nonatomic, assign) int type;
@property (nonatomic, assign) int attribute;
@property (nonatomic, assign) int entity;
@property (nonatomic, copy) NSString *name;
@property (nonatomic, strong) NSDate *creationTime;
@property (nonatomic, assign) int64_t matchCount;
@end

@interface BiometricKitXPCExportedClientObject : NSObject
- (void)enrollResult:(BiometricKitIdentity *)identity details:(NSDictionary *)details;
- (void)matchResult:(BiometricKitIdentity *)identity details:(NSDictionary *)details;
- (void)enrollUpdate:(NSData *)data;
- (void)enrollFeedback:(NSData *)data;
@end

@interface BiometricOperation : NSObject
@property (nonatomic, readonly) int type;
@property (nonatomic, assign) int status;
@property (nonatomic, strong) BiometricKitXPCExportedClientObject *client;
- (uint32_t)cancelledMessage;
@end

@interface BiometricEnrollOperation : BiometricOperation
@property (nonatomic, assign) uint32_t userID;
@end

@interface BiometricMatchOperation : BiometricOperation
@property (nonatomic, assign) uint32_t userID;
@property (nonatomic, strong) NSData *selectedIdentitiesBlob;
@property (nonatomic, assign) BOOL forUnlock;
@property (nonatomic, assign) BOOL forCredentialSet;
@property (nonatomic, assign) BOOL stopOnSuccess;
@property (nonatomic, assign) BOOL noBioLockout;
@property (nonatomic, strong) NSData *acmContext;
@end

@interface BiometricPresenceDetectOperation : BiometricOperation
@end

@interface UserProtectedConfig : NSObject
@property (nonatomic, assign) int unlockEnabled;
@property (nonatomic, assign) int identificationEnabled;
@property (nonatomic, assign) int loginEnabled;
@property (nonatomic, assign) int applePayEnabled;
@property (nonatomic, assign) int attentionDetectionEnabled;
@property (nonatomic, assign) int periocularMatchEnabled;
@end

@interface SystemProtectedConfig : NSObject
@property (nonatomic, assign) int biometryEnabled;
@property (nonatomic, assign) int unlockEnabled;
@property (nonatomic, assign) int identificationEnabled;
@property (nonatomic, assign) int loginEnabled;
@property (nonatomic, assign) int unlockTokenMaxLifetime;
@property (nonatomic, assign) int bioMatchLifespan;
@property (nonatomic, assign) int passcodeInputLifespan;
@property (nonatomic, assign) int periocularMatchEnabled;
@end

@interface BKCatacomb : NSObject
@property (nonatomic, readonly) NSString *catacombDir;
@end

@interface CatacombComponent : NSObject
+ (instancetype)masterComponent;
+ (instancetype)componentForUserID:(uint32_t)uid;
@property (nonatomic, readonly) uint32_t userID;
@end

@interface BiometricKitXPCServer : NSObject <NSXPCListenerDelegate>
- (dispatch_queue_t)cmdDispatchQueue;
- (NSArray<BiometricOperation *> *)activeBioOpsQueue;
- (uint32_t)currentAccountUserID;
- (BOOL)hasMultipleUserAccounts;
- (int)initEnrollOperation:(BiometricEnrollOperation *)op
             biometricType:(int)biometricType
                    userID:(uint32_t)userID
                   options:(NSDictionary *)options
                    client:(id)client;
- (int)initMatchOperation:(BiometricMatchOperation *)op
                   filter:(NSDictionary *)filter
                  options:(NSDictionary *)options
                   client:(id)client;
- (int)enrollContinue;
- (int)suspendEnrollment:(BOOL)suspend withClient:(id)client;
- (int)completeEnrollmentWithClient:(id)client;
- (void)sendStatusMessage:(uint32_t)msg toClient:(BiometricKitXPCExportedClientObject *)client;
- (void)switchToNextBioOperation:(BOOL)stopCurrent;
- (void)updateEnrollmentChangedNotification:(BOOL)enrolled;
- (void)postGeneralLockoutStateNotification;
- (BKCatacomb *)catacomb;
- (NSRecursiveLock *)catacombLock;
- (int)readCatacombState;
- (int)checkCatacombForUser:(uint32_t)uid;
- (int)syncTemplateListForUser:(uint32_t)uid;
- (int)loadCatacombForUser:(uint32_t)uid;
- (void)clearTemplateList;
- (void)clearTemplateListForUser:(uint32_t)uid;
- (int)saveCatacombForComponents:(NSArray<CatacombComponent *> *)components;
- (int)saveCatacombForIdentity:(BiometricKitIdentity *)identity;
- (int)cacheAccessories;
- (NSString *)catacombFileNameForComponent:(CatacombComponent *)component;
- (uint64_t)identitiesCount;
- (NSArray *)identitiesOfUser:(uint32_t)uid;
- (BiometricKitIdentity *)getIdentityObjectByUserID:(uint32_t)uid UUID:(NSUUID *)uuid;
- (void)addIdentityObject:(BiometricKitIdentity *)identity;
- (void)removeIdentityObject:(BiometricKitIdentity *)identity;
- (int)updatePropertiesOfIdentities;
- (void)setTemplatesAtBoot:(BOOL)val;
@end

#endif /* __OBJC__ */

#endif /* _WAFFLE_BKDM_PRIVATE_H_ */
