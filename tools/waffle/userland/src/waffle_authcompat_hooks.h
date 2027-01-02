// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <stdbool.h>

// True for the FairPlay Mach/XPC services whose daemon is unavailable on this port
// (com.apple.fairplayd, com.apple.fairplayd.*, com.apple.fpsd, com.apple.fpsd.*).
// Exact prefix matching keeps com.apple.fairplaydeviceidentityd (a real iOS 26.6.2
// daemon) out of the short-circuit.
bool is_fairplay_service_name(const char *name);

// Installs/activates the C function hooks `process` needs (via native DYLD_INTERPOSE
// when injected through kern.exec_inject, with ElleKit MSHookFunction fallback if
// dynamically loaded). Returns how many C hooks are active for `process`, or 0.
int install_function_hooks(const char *process);

// Exported marker queried by libannibale-store26.dylib via dlsym(RTLD_DEFAULT, ...)
// so co-loaded processes (e.g. Preferences) yield auth/Keychain hooks cleanly.
#ifdef __cplusplus
extern "C"
#endif
int waffle_authcompat_active(void);
