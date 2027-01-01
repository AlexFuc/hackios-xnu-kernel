// SPDX-License-Identifier: GPL-3.0-or-later
//
// OnePlus 12 (waffle / SM8650 / iOS 26) paths and loopback request guard for
// waffle_nacd.  Adapted from tiann/iauth src/daemon_setup.h and
// src/local_request_guard.h (GPL-3.0-or-later, commit 52fdb793); the iDroid
// bootstrap root (/var/jb or .jbroot-<hex>) is replaced by the fixed OnePlus 12
// state directory under /private/var/waffle_anisetted, shared with
// waffle_anisetted and libannibale-store26.dylib.
#pragma once

#include <fcntl.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <string_view>
#include <sys/stat.h>
#include <unistd.h>

#define WAFFLE_NACD_DIR             "/private/var/waffle_anisetted"
#define WAFFLE_NACD_STATE_DIR       WAFFLE_NACD_DIR "/nac"
#define WAFFLE_NACD_SIGNER_CONF     WAFFLE_NACD_DIR "/nac_signer.conf"
#define WAFFLE_NACD_LOG_PATH        "/private/var/tmp/waffle_nacd.log"
#define WAFFLE_NACD_LOG_BACKUP_PATH "/private/var/tmp/waffle_nacd.log.1"
#define WAFFLE_NACD_STDERR_LOG      "/private/var/tmp/waffle_nacd-stderr.log"

// Creates the directories the daemon writes to and redirects stdout/stderr to
// a log file when launchd points them at /dev/null (a job whose log file cannot
// be opened does not start).
static inline void
waffle_nacd_prepare_dirs(void)
{
	mkdir("/private/var", 0755);
	mkdir("/private/var/tmp", 01777);
	chmod("/private/var/tmp", 01777);
	mkdir(WAFFLE_NACD_DIR, 0755);
	mkdir(WAFFLE_NACD_STATE_DIR, 0755);

	struct stat null_st, err_st;
	if (stat("/dev/null", &null_st) != 0) {
		return;
	}
	if (fstat(STDERR_FILENO, &err_st) == 0 &&
	    !(S_ISCHR(err_st.st_mode) && err_st.st_rdev == null_st.st_rdev)) {
		return;  /* a terminal, a pipe or a file: someone reads it */
	}
	const int fd = open(WAFFLE_NACD_STDERR_LOG,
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

// 8..128 chars of [0-9A-Za-z._-] — the nonce grammar expected by
// libannibale-store26's ws_nac_validate_nonce().
inline bool
waffle_nac_nonce_valid(const char* s, size_t len)
{
	if (s == nullptr || len < 8 || len > 128) return false;
	for (size_t i = 0; i < len; ++i) {
		unsigned char c = static_cast<unsigned char>(s[i]);
		bool ok = (c >= '0' && c <= '9') || (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
		          c == '-' || c == '_' || c == '.';
		if (!ok) return false;
	}
	return true;
}

namespace waffle {

inline bool
ascii_iequals(std::string_view a, std::string_view b)
{
	if (a.size() != b.size()) {
		return false;
	}
	for (size_t i = 0; i < a.size(); ++i) {
		char x = a[i], y = b[i];
		if (x >= 'A' && x <= 'Z') x = static_cast<char>(x - 'A' + 'a');
		if (y >= 'A' && y <= 'Z') y = static_cast<char>(y - 'A' + 'a');
		if (x != y) return false;
	}
	return true;
}

inline std::string_view
trim_ows(std::string_view s)
{
	while (!s.empty() && (s.front() == ' ' || s.front() == '\t')) s.remove_prefix(1);
	while (!s.empty() && (s.back() == ' ' || s.back() == '\t')) s.remove_suffix(1);
	return s;
}

inline bool
is_loopback_host(std::string_view host)
{
	const size_t colon = host.rfind(':');
	if (colon != std::string_view::npos) host = host.substr(0, colon);
	return host == "127.0.0.1" || ascii_iequals(host, "localhost");
}

// `head` is the request line and the headers. Rejects requests that
// - carry Origin (cross-origin fetch and form posts),
// - carry a Sec-Fetch-Site other than "none" (images, scripts, links), or
// - name another Host (DNS rebinding).
inline bool
is_local_client_request(std::string_view head)
{
	size_t pos = head.find("\r\n");  /* skip the request line */
	while (pos != std::string_view::npos) {
		pos += 2;
		const size_t end = head.find("\r\n", pos);
		const std::string_view line =
		    head.substr(pos, end == std::string_view::npos ? end : end - pos);
		pos = end;
		const size_t colon = line.find(':');
		if (colon == std::string_view::npos) continue;
		const std::string_view name = line.substr(0, colon);
		const std::string_view value = trim_ows(line.substr(colon + 1));
		if (ascii_iequals(name, "origin")) return false;
		if (ascii_iequals(name, "sec-fetch-site") && !ascii_iequals(value, "none")) return false;
		if (ascii_iequals(name, "host") && !is_loopback_host(value)) return false;
	}
	return true;
}

}  // namespace waffle
