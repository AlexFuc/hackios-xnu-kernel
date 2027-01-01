// SPDX-License-Identifier: GPL-3.0-or-later
//
// OnePlus 12 (waffle / SM8650 / iOS 26) paths and loopback request guard for
// waffle_fairplayd.  Adapted from tiann/iauth src/daemon_setup.h,
// src/local_request_guard.h and src/jbroot.h (GPL-3.0-or-later, commit
// 52fdb793); the iDroid bootstrap root (/var/jb or .jbroot-<hex>) is replaced
// by the fixed OnePlus 12 state directory under /private/var/waffle_anisetted,
// shared with waffle_anisetted, waffle_nacd and libannibale-store26.dylib.
#pragma once

#include "waffle_nacd_compat.h"

#include <fcntl.h>
#include <stdio.h>
#include <sys/stat.h>
#include <unistd.h>

// State root shared with anisetted / nacd; the FairPlay material lives in the
// 0700 "fairplay" subdirectory created by prepare_fairplay_dirs().
#define WAFFLE_FAIRPLAY_STATE_DIR       WAFFLE_NACD_DIR
#define WAFFLE_FAIRPLAY_DIR             WAFFLE_NACD_DIR "/fairplay"
#define WAFFLE_FAIRPLAY_LOG_PATH        "/private/var/tmp/waffle_fairplayd.log"
#define WAFFLE_FAIRPLAY_LOG_BACKUP_PATH "/private/var/tmp/waffle_fairplayd.log.1"
#define WAFFLE_FAIRPLAY_STDERR_LOG      "/private/var/tmp/waffle_fairplayd-stderr.log"

// Creates the directories the daemon writes to and redirects stdout/stderr to
// a log file when launchd points them at /dev/null (a job whose log file cannot
// be opened does not start).
static inline void
waffle_fairplayd_prepare_dirs(void)
{
	mkdir("/private/var", 0755);
	mkdir("/private/var/tmp", 01777);
	chmod("/private/var/tmp", 01777);
	mkdir(WAFFLE_FAIRPLAY_STATE_DIR, 0755);

	struct stat null_st, err_st;
	if (stat("/dev/null", &null_st) != 0) {
		return;
	}
	if (fstat(STDERR_FILENO, &err_st) == 0 &&
	    !(S_ISCHR(err_st.st_mode) && err_st.st_rdev == null_st.st_rdev)) {
		return;  /* a terminal, a pipe or a file: someone reads it */
	}
	const int fd = open(WAFFLE_FAIRPLAY_STDERR_LOG,
	    O_WRONLY | O_CREAT | O_APPEND | O_NOFOLLOW, 0644);
	if (fd < 0) {
		return;
	}
	dup2(fd, STDOUT_FILENO);
	dup2(fd, STDERR_FILENO);
	if (fd > STDERR_FILENO) {
		close(fd);
	}
}
