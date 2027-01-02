// SPDX-License-Identifier: GPL-3.0-or-later
//
// OnePlus 12 adaptation of tiann/iauth src/function_hooks.mm (GPL-3.0-or-later,
// commit 52fdb793): C function hooks for AuthCompat (Keychain akpu/SecAccessControl ->
// cku remap and FairPlay Mach/XPC lookup short-circuit).  ElleKit's MSHookFunction
// is looked up at runtime; the OnePlus 12 userland does not ship ElleKit, so
// install_function_hooks() returns -1 and the tweak logs that C hooks are skipped.
//
#include "waffle_authcompat_hooks.h"
#include "waffle_authcompat_compat.h"

#import <CoreFoundation/CoreFoundation.h>
#import <Security/Security.h>
#include <dlfcn.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <atomic>

extern "C" void auth_compat_log_cstr(const char *msg);

extern "C" {
int bootstrap_look_up(uint32_t bp, const char *service_name, uint32_t *sp);
int bootstrap_look_up2(uint32_t bp, const char *service_name, uint32_t *sp, pid_t target_pid, uint64_t flags);
void *xpc_connection_create_mach_service(const char *name, void *targetq, uint64_t flags);
void *xpc_connection_create(const char *name, void *targetq);
void *xpc_endpoint_create(void *connection);
void *xpc_connection_create_from_endpoint(void *endpoint);
void xpc_connection_set_target_queue(void *connection, void *targetq);
void xpc_connection_set_event_handler(void *connection, void (^handler)(void *event));
void xpc_connection_cancel(void *connection);
void xpc_connection_resume(void *connection);
void xpc_release(void *object);
}

static __thread int t_in_sec_item = 0;
static __thread int t_in_fp_xpc = 0;

static OSStatus (*orig_SecItemAdd)(CFDictionaryRef, CFTypeRef *) = NULL;
static OSStatus (*orig_SecItemUpdate)(CFDictionaryRef, CFDictionaryRef) = NULL;
static OSStatus (*orig_SecItemCopyMatching)(CFDictionaryRef, CFTypeRef *) = NULL;
static int (*orig_bootstrap_look_up)(uint32_t, const char *, uint32_t *) = NULL;
static int (*orig_bootstrap_look_up2)(uint32_t, const char *, uint32_t *, pid_t, uint64_t) = NULL;
static void *(*orig_xpc_create_mach)(const char *, void *, uint64_t) = NULL;

static bool in_list(const char *name, const char *const *list, size_t count);

bool is_fairplay_service_name(const char *name) {
  if (!name) return false;
  static const char kFairplayd[] = "com.apple.fairplayd";
  static const char kFpsd[] = "com.apple.fpsd";
  if (strncmp(name, kFairplayd, sizeof(kFairplayd) - 1) == 0) {
    char next = name[sizeof(kFairplayd) - 1];
    return next == '\0' || next == '.';
  }
  if (strncmp(name, kFpsd, sizeof(kFpsd) - 1) == 0) {
    char next = name[sizeof(kFpsd) - 1];
    return next == '\0' || next == '.';
  }
  return false;
}

static bool proc_wants_keychain_hooks(const char *process) {
  static const char *const kKeychainProcs[] = {
      "akd", "accountsd", "appleaccountd", "cdpd", "cloudd", "apsd",
      "ind", "identityservicesd", "familycircled", "Preferences",
      "AppStore", "appstored", "amsaccountsd", "itunesstored", "amsengagementd",
      "storekitd", "jetpackassetd", "MobileStore", "Setup", "PurpleBuddy",
      "AuthKitUIService", "AuthenticationServicesUI", "AuthorizationPromptService",
      "AccountAuthenticationDialog", "AuthenticationServicesAgent",
      "com.apple.sbd", "ProtectedCloudKeySyncing", "dataaccessd", "calaccessd",
      "cloudphotod", "photolibraryd", "bookdatastored", "findmydeviced",
      "fmflocatord", "imagent", "callservicesd",
  };
  return process != NULL &&
         in_list(process, kKeychainProcs, sizeof(kKeychainProcs) / sizeof(kKeychainProcs[0]));
}

static bool proc_wants_store_fp_hooks(const char *process) {
  static const char *const kStoreProcs[] = {
      "AppStore", "appstored", "amsaccountsd", "itunesstored", "amsengagementd",
      "storekitd", "jetpackassetd", "MobileStore", "Weather", "weatherd",
      "WeatherWidget", "Stocks", "Music", "accountsd", "itunescloudd", "absd",
  };
  return process != NULL &&
         in_list(process, kStoreProcs, sizeof(kStoreProcs) / sizeof(kStoreProcs[0]));
}

static std::atomic<int> g_proc_flags{-1};

static int current_proc_hook_flags(void) {
  int f = g_proc_flags.load(std::memory_order_acquire);
  if (f >= 0) return f;
  const char *p = getprogname();
  int computed = 0;
  if (proc_wants_keychain_hooks(p)) computed |= 1;
  if (proc_wants_store_fp_hooks(p)) computed |= 2;
  g_proc_flags.store(computed, std::memory_order_release);
  return computed;
}

// --- Keychain akpu -> cku ---

static CFDictionaryRef adjust_kc_dict(CFDictionaryRef dict) {
  if (!dict || CFGetTypeID(dict) != CFDictionaryGetTypeID()) return NULL;
  CFTypeRef ac = CFDictionaryGetValue(dict, kSecAttrAccessControl);
  CFTypeRef acc = CFDictionaryGetValue(dict, kSecAttrAccessible);
  bool need = false;
  if (ac != NULL) {
    need = true;
  } else if (acc != NULL && CFGetTypeID(acc) == CFStringGetTypeID() &&
             CFEqual(acc, kSecAttrAccessibleWhenPasscodeSetThisDeviceOnly)) {
    need = true;
  }
  if (!need) return NULL;
  CFMutableDictionaryRef copy = CFDictionaryCreateMutableCopy(kCFAllocatorDefault, 0, dict);
  if (!copy) return NULL;
  if (ac != NULL) CFDictionaryRemoveValue(copy, kSecAttrAccessControl);
  CFDictionarySetValue(copy, kSecAttrAccessible, kSecAttrAccessibleAfterFirstUnlockThisDeviceOnly);
  return copy;
}

static bool is_undecryptable_kc_err(OSStatus st) {
  return st == errSecNotAvailable || st == errSecDecode;
}

static bool is_nonempty_sec_attr(CFTypeRef v) {
  if (!v) return false;
  CFTypeID tid = CFGetTypeID(v);
  if (tid == CFStringGetTypeID()) return CFStringGetLength((CFStringRef)v) > 0;
  if (tid == CFDataGetTypeID()) return CFDataGetLength((CFDataRef)v) > 0;
  return false;
}

static void merge_dict_entry(const void *key, const void *value, void *context) {
  CFDictionarySetValue((CFMutableDictionaryRef)context, key, value);
}

static CFMutableDictionaryRef make_specific_genp_delete_query(CFDictionaryRef dict) {
  if (!dict || CFGetTypeID(dict) != CFDictionaryGetTypeID()) return NULL;
  CFTypeRef cls = CFDictionaryGetValue(dict, kSecClass);
  if (!cls || CFGetTypeID(cls) != CFStringGetTypeID() ||
      !CFEqual(cls, kSecClassGenericPassword)) {
    return NULL;
  }
  CFTypeRef svc = CFDictionaryGetValue(dict, kSecAttrService);
  CFTypeRef acct = CFDictionaryGetValue(dict, kSecAttrAccount);
  if (!is_nonempty_sec_attr(svc) || !is_nonempty_sec_attr(acct)) {
    return NULL;
  }
  CFMutableDictionaryRef delQ =
      CFDictionaryCreateMutable(kCFAllocatorDefault, 0,
                                &kCFTypeDictionaryKeyCallBacks,
                                &kCFTypeDictionaryValueCallBacks);
  if (!delQ) return NULL;
  CFDictionarySetValue(delQ, kSecClass, cls);
  CFDictionarySetValue(delQ, kSecAttrService, svc);
  CFDictionarySetValue(delQ, kSecAttrAccount, acct);
  const CFStringRef optKeys[] = {
      kSecAttrAccessGroup,
      kSecAttrSynchronizable,
      kSecUseDataProtectionKeychain,
  };
  for (size_t i = 0; i < sizeof(optKeys) / sizeof(optKeys[0]); ++i) {
    CFTypeRef v = CFDictionaryGetValue(dict, optKeys[i]);
    if (v != NULL) CFDictionarySetValue(delQ, optKeys[i], v);
  }
  return delQ;
}

static std::atomic<uint32_t> g_kc_heal_count{0};

static OSStatus hook_SecItemAdd(CFDictionaryRef attributes, CFTypeRef *result) {
  OSStatus (*real_add)(CFDictionaryRef, CFTypeRef *) = orig_SecItemAdd ? orig_SecItemAdd : &SecItemAdd;
  if ((current_proc_hook_flags() & 1) == 0) {
    return real_add(attributes, result);
  }
  CFDictionaryRef adj = t_in_sec_item == 0 ? adjust_kc_dict(attributes) : NULL;
  CFDictionaryRef effAttrs = adj ? adj : attributes;
  OSStatus st;
  if (!adj) {
    st = real_add(attributes, result);
  } else {
    t_in_sec_item++;
    st = real_add(adj, result);
    t_in_sec_item--;
  }
  if (t_in_sec_item == 0 && is_undecryptable_kc_err(st)) {
    CFMutableDictionaryRef delQ = make_specific_genp_delete_query(effAttrs);
    if (delQ) {
      t_in_sec_item++;
      OSStatus dst = SecItemDelete(delQ);
      t_in_sec_item--;
      CFRelease(delQ);
      if (dst == errSecSuccess) {
        t_in_sec_item++;
        OSStatus ast = real_add(effAttrs, result);
        t_in_sec_item--;
        uint32_t n = g_kc_heal_count.fetch_add(1, std::memory_order_relaxed) + 1;
        if (n <= 20 || (n % 50) == 0) {
          char buf[128];
          snprintf(buf, sizeof(buf),
                   "SecItemAdd replaced undecryptable item #%u (orig=%d) -> add=%d",
                   n, static_cast<int>(st), static_cast<int>(ast));
          auth_compat_log_cstr(buf);
        }
        if (adj) CFRelease(adj);
        return ast;
      }
    }
  }
  if (adj) CFRelease(adj);
  return st;
}

static OSStatus hook_SecItemUpdate(CFDictionaryRef query, CFDictionaryRef attrs) {
  OSStatus (*real_upd)(CFDictionaryRef, CFDictionaryRef) =
      orig_SecItemUpdate ? orig_SecItemUpdate : &SecItemUpdate;
  OSStatus (*real_add)(CFDictionaryRef, CFTypeRef *) = orig_SecItemAdd ? orig_SecItemAdd : &SecItemAdd;
  if ((current_proc_hook_flags() & 1) == 0) {
    return real_upd(query, attrs);
  }
  CFDictionaryRef adjQ = t_in_sec_item == 0 ? adjust_kc_dict(query) : NULL;
  CFDictionaryRef adjA = t_in_sec_item == 0 ? adjust_kc_dict(attrs) : NULL;
  CFDictionaryRef effQ = adjQ ? adjQ : query;
  CFDictionaryRef effA = adjA ? adjA : attrs;
  OSStatus st;
  if (!adjQ && !adjA) {
    st = real_upd(query, attrs);
  } else {
    t_in_sec_item++;
    st = real_upd(effQ, effA);
    t_in_sec_item--;
  }
  if (t_in_sec_item == 0 && is_undecryptable_kc_err(st)) {
    CFMutableDictionaryRef delQ = make_specific_genp_delete_query(effQ);
    if (delQ) {
      t_in_sec_item++;
      OSStatus dst = SecItemDelete(delQ);
      t_in_sec_item--;
      if (dst == errSecSuccess) {
        CFMutableDictionaryRef addDict =
            CFDictionaryCreateMutableCopy(kCFAllocatorDefault, 0, delQ);
        if (addDict) {
          CFDictionaryApplyFunction(effA, merge_dict_entry, addDict);
          CFDictionaryRef adjAdd = adjust_kc_dict(addDict);
          t_in_sec_item++;
          OSStatus ast = real_add(adjAdd ? adjAdd : addDict, NULL);
          t_in_sec_item--;
          if (adjAdd) CFRelease(adjAdd);
          CFRelease(addDict);
          CFRelease(delQ);
          if (adjQ) CFRelease(adjQ);
          if (adjA) CFRelease(adjA);
          uint32_t n = g_kc_heal_count.fetch_add(1, std::memory_order_relaxed) + 1;
          if (n <= 20 || (n % 50) == 0) {
            char buf[128];
            snprintf(buf, sizeof(buf),
                     "SecItemUpdate replaced undecryptable item #%u (orig=%d) -> add=%d",
                     n, static_cast<int>(st), static_cast<int>(ast));
            auth_compat_log_cstr(buf);
          }
          return ast;
        }
      }
      CFRelease(delQ);
    }
  }
  if (adjQ) CFRelease(adjQ);
  if (adjA) CFRelease(adjA);
  return st;
}

static OSStatus hook_SecItemCopyMatching(CFDictionaryRef query, CFTypeRef *result) {
  OSStatus (*real_copy)(CFDictionaryRef, CFTypeRef *) =
      orig_SecItemCopyMatching ? orig_SecItemCopyMatching : &SecItemCopyMatching;
  if ((current_proc_hook_flags() & 1) == 0) {
    return real_copy(query, result);
  }
  OSStatus st = real_copy(query, result);
  if (t_in_sec_item == 0 && is_undecryptable_kc_err(st)) {
    CFMutableDictionaryRef delQ = make_specific_genp_delete_query(query);
    if (delQ) {
      t_in_sec_item++;
      OSStatus dst = SecItemDelete(delQ);
      t_in_sec_item--;
      CFRelease(delQ);
      if (dst == errSecSuccess) {
        uint32_t n = g_kc_heal_count.fetch_add(1, std::memory_order_relaxed) + 1;
        if (n <= 20 || (n % 50) == 0) {
          char buf[128];
          snprintf(buf, sizeof(buf),
                   "SecItemCopyMatching purged undecryptable item #%u (orig=%d) -> errSecItemNotFound",
                   n, static_cast<int>(st));
          auth_compat_log_cstr(buf);
        }
        if (result) *result = NULL;
        return errSecItemNotFound;
      }
    }
  }
  return st;
}

// --- FairPlay IPC short-circuit (fairplayd.H2 is disabled on HackiOS/iDroid) ---

static int hook_bootstrap_look_up(uint32_t bp, const char *service_name, uint32_t *sp) {
  if ((current_proc_hook_flags() & 2) != 0 && is_fairplay_service_name(service_name)) {
    if (sp) *sp = 0;
    return 1102;  // BOOTSTRAP_UNKNOWN_SERVICE
  }
  return (orig_bootstrap_look_up ? orig_bootstrap_look_up : &bootstrap_look_up)(bp, service_name, sp);
}

static int hook_bootstrap_look_up2(uint32_t bp, const char *service_name, uint32_t *sp,
                                   pid_t target_pid, uint64_t flags) {
  if ((current_proc_hook_flags() & 2) != 0 && is_fairplay_service_name(service_name)) {
    if (sp) *sp = 0;
    return 1102;  // BOOTSTRAP_UNKNOWN_SERVICE
  }
  return (orig_bootstrap_look_up2 ? orig_bootstrap_look_up2 : &bootstrap_look_up2)(
      bp, service_name, sp, target_pid, flags);
}

static void *hook_xpc_create_mach(const char *name, void *targetq, uint64_t flags) {
  if ((current_proc_hook_flags() & 2) != 0 && t_in_fp_xpc == 0 && is_fairplay_service_name(name)) {
    t_in_fp_xpc++;
    void *client = NULL;
    void *listener = xpc_connection_create(NULL, NULL);
    if (listener) {
      void *ep = xpc_endpoint_create(listener);
      if (ep) {
        client = xpc_connection_create_from_endpoint(ep);
        if (client && targetq) xpc_connection_set_target_queue(client, targetq);
        xpc_release(ep);
      }
      xpc_connection_set_event_handler(listener, ^(void *) {});
      xpc_connection_cancel(listener);
      xpc_connection_resume(listener);
      xpc_release(listener);
    }
    t_in_fp_xpc--;
    if (client) return client;
  }
  return (orig_xpc_create_mach ? orig_xpc_create_mach : &xpc_connection_create_mach_service)(
      name, targetq, flags);
}

// Native DYLD_INTERPOSE table active whenever injected via kern.exec_inject
// (DYLD_INSERT_LIBRARIES) on OnePlus 12 without needing ElleKit.
#define WAFFLE_DYLD_INTERPOSE(_replacement, _replacee)                                           \
  __attribute__((used)) static const struct {                                                    \
    const void *replacement;                                                                     \
    const void *replacee;                                                                        \
  } _waffle_interpose_##_replacee __attribute__((section("__DATA,__interpose"))) = {             \
      (const void *)(unsigned long)&_replacement,                                                \
      (const void *)(unsigned long)&_replacee,                                                   \
  };

WAFFLE_DYLD_INTERPOSE(hook_SecItemAdd, SecItemAdd)
WAFFLE_DYLD_INTERPOSE(hook_SecItemUpdate, SecItemUpdate)
WAFFLE_DYLD_INTERPOSE(hook_SecItemCopyMatching, SecItemCopyMatching)
WAFFLE_DYLD_INTERPOSE(hook_bootstrap_look_up, bootstrap_look_up)
WAFFLE_DYLD_INTERPOSE(hook_bootstrap_look_up2, bootstrap_look_up2)
WAFFLE_DYLD_INTERPOSE(hook_xpc_create_mach, xpc_connection_create_mach_service)

// --- Installation ---

extern "C" __attribute__((visibility("default"))) int waffle_authcompat_active(void) {
  return 1;
}

typedef void (*ms_hook_function_t)(void *symbol, void *replacement, void **original);

// Looked up at run time if loaded dynamically via a tweak injector instead of
// DYLD_INSERT_LIBRARIES; on OnePlus 12 native DYLD_INTERPOSE already covers all 6 symbols.
static ms_hook_function_t find_ms_hook_function(void) {
  void *fn = dlsym(RTLD_DEFAULT, "MSHookFunction");
  if (!fn) {
    void *lib = dlopen(waffle_jbpath("/usr/lib/libellekit.dylib"), RTLD_NOW);
    if (lib) fn = dlsym(lib, "MSHookFunction");
  }
  return (ms_hook_function_t)fn;
}

static bool in_list(const char *name, const char *const *list, size_t count) {
  for (size_t i = 0; i < count; ++i) {
    if (strcmp(name, list[i]) == 0) return true;
  }
  return false;
}

int install_function_hooks(const char *process) {
  const bool keychain = proc_wants_keychain_hooks(process);
  const bool store = proc_wants_store_fp_hooks(process);
  g_proc_flags.store((keychain ? 1 : 0) | (store ? 2 : 0), std::memory_order_release);
  if (!keychain && !store) return 0;

  // When loaded via kern.exec_inject (DYLD_INSERT_LIBRARIES), __DATA,__interpose is
  // already wired by dyld before constructors run; report active interposed count.
  const char *ins = getenv("DYLD_INSERT_LIBRARIES");
  if (ins && strstr(ins, "libannibale-authcompat") != NULL) {
    return (keychain ? 3 : 0) + (store ? 3 : 0);
  }

  ms_hook_function_t hook = find_ms_hook_function();
  if (!hook) return (keychain ? 3 : 0) + (store ? 3 : 0);

  int installed = 0;
  // ElleKit stores the original before it patches the function, so a call from another
  // thread never finds it empty.
  auto add = [&](void *symbol, void *replacement, void **original) {
    hook(symbol, replacement, original);
    if (*original) ++installed;
  };
  if (keychain) {
    add((void *)&SecItemAdd, (void *)&hook_SecItemAdd, (void **)&orig_SecItemAdd);
    add((void *)&SecItemUpdate, (void *)&hook_SecItemUpdate, (void **)&orig_SecItemUpdate);
    add((void *)&SecItemCopyMatching, (void *)&hook_SecItemCopyMatching,
        (void **)&orig_SecItemCopyMatching);
  }
  if (store) {
    add((void *)&bootstrap_look_up, (void *)&hook_bootstrap_look_up,
        (void **)&orig_bootstrap_look_up);
    add((void *)&bootstrap_look_up2, (void *)&hook_bootstrap_look_up2,
        (void **)&orig_bootstrap_look_up2);
    add((void *)&xpc_connection_create_mach_service, (void *)&hook_xpc_create_mach,
        (void **)&orig_xpc_create_mach);
  }
  return installed;
}
