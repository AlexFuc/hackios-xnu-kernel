// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

// Installs the C function hooks `process` needs. Returns how many were installed, 0 when it
// needs none, or -1 when ElleKit's MSHookFunction is missing.
int install_function_hooks(const char *process);
