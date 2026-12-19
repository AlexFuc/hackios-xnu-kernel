/*
 * waffle_anisette_client.c - POSIX loopback HTTP client for on-device Anisette (127.0.0.1:6969).
 */
#include "waffle_anisette_client.h"

#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <poll.h>
#include <stdio.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <unistd.h>

static void
populate_fallback(struct waffle_anisette_data *out)
{
	memset(out, 0, sizeof(*out));
	snprintf(out->md_rinfo, sizeof(out->md_rinfo), "17106176");
	snprintf(out->md_lu, sizeof(out->md_lu), "00000000-0000-0000-0000-000000000000");
	out->from_fallback = 1;
}

static int
json_extract_string(const char *json, const char *key, char *dst, size_t dst_sz)
{
	char pattern[96];
	int plen = snprintf(pattern, sizeof(pattern), "\"%s\"", key);
	if (plen <= 0 || (size_t)plen >= sizeof(pattern) || dst_sz == 0) {
		return -1;
	}
	const char *p = strstr(json, pattern);
	if (p == NULL) {
		return -1;
	}
	p += (size_t)plen;
	while (*p == ' ' || *p == '\t' || *p == '\r' || *p == '\n') {
		p++;
	}
	if (*p != ':') {
		return -1;
	}
	p++;
	while (*p == ' ' || *p == '\t' || *p == '\r' || *p == '\n') {
		p++;
	}
	if (*p != '"') {
		return -1;
	}
	p++;
	size_t n = 0;
	while (*p != '\0' && *p != '"') {
		if (*p == '\\' && p[1] != '\0') {
			p++;
		}
		if (n + 1u < dst_sz) {
			dst[n++] = *p;
		}
		p++;
	}
	if (*p != '"') {
		return -1;
	}
	dst[n] = '\0';
	return n > 0 ? 0 : -1;
}

static int
connect_with_timeout(uint16_t port, uint32_t timeout_ms)
{
	int fd = socket(AF_INET, SOCK_STREAM, 0);
	if (fd < 0) {
		return -1;
	}
	int flags = fcntl(fd, F_GETFL, 0);
	if (flags < 0 || fcntl(fd, F_SETFL, flags | O_NONBLOCK) < 0) {
		close(fd);
		return -1;
	}

	struct sockaddr_in addr;
	memset(&addr, 0, sizeof(addr));
	addr.sin_family = AF_INET;
	addr.sin_port = htons(port);
	addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);

	int rc = connect(fd, (struct sockaddr *)&addr, sizeof(addr));
	if (rc < 0 && errno != EINPROGRESS) {
		close(fd);
		return -1;
	}
	if (rc < 0) {
		struct pollfd pfd = { .fd = fd, .events = POLLOUT, .revents = 0 };
		int prc = poll(&pfd, 1, (int)timeout_ms);
		if (prc <= 0 || (pfd.revents & (POLLERR | POLLHUP | POLLNVAL)) != 0) {
			close(fd);
			return -1;
		}
		int so_err = 0;
		socklen_t so_len = sizeof(so_err);
		if (getsockopt(fd, SOL_SOCKET, SO_ERROR, &so_err, &so_len) < 0 || so_err != 0) {
			close(fd);
			return -1;
		}
	}

	(void)fcntl(fd, F_SETFL, flags);
	struct timeval tv;
	tv.tv_sec = (time_t)(timeout_ms / 1000u);
	tv.tv_usec = (suseconds_t)((timeout_ms % 1000u) * 1000u);
	(void)setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
	(void)setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));
	return fd;
}

int
waffle_anisette_fetch(struct waffle_anisette_data *out, uint16_t port, uint32_t timeout_ms)
{
	if (out == NULL) {
		return -1;
	}
	if (port == 0) {
		port = WAFFLE_ANISETTE_DEFAULT_PORT;
	}
	if (timeout_ms == 0) {
		timeout_ms = WAFFLE_ANISETTE_TIMEOUT_MS;
	}
	populate_fallback(out);

	int fd = connect_with_timeout(port, timeout_ms);
	if (fd < 0) {
		return 1;
	}

	static const char req[] =
	    "GET / HTTP/1.1\r\n"
	    "Host: 127.0.0.1\r\n"
	    "Connection: close\r\n"
	    "\r\n";
	size_t sent = 0;
	while (sent < sizeof(req) - 1u) {
		ssize_t n = send(fd, req + sent, (sizeof(req) - 1u) - sent, 0);
		if (n <= 0) {
			close(fd);
			return 1;
		}
		sent += (size_t)n;
	}

	char buf[4096];
	size_t used = 0;
	while (used + 1u < sizeof(buf)) {
		ssize_t n = recv(fd, buf + used, (sizeof(buf) - 1u) - used, 0);
		if (n <= 0) {
			break;
		}
		used += (size_t)n;
	}
	close(fd);
	buf[used] = '\0';

	const char *body = strstr(buf, "\r\n\r\n");
	if (body == NULL) {
		return 1;
	}
	body += 4;

	struct waffle_anisette_data parsed;
	memset(&parsed, 0, sizeof(parsed));
	if (json_extract_string(body, "X-Apple-I-MD", parsed.md, sizeof(parsed.md)) != 0 ||
	    json_extract_string(body, "X-Apple-I-MD-M", parsed.md_m, sizeof(parsed.md_m)) != 0) {
		return 1;
	}
	if (json_extract_string(body, "X-Apple-I-MD-RINFO", parsed.md_rinfo, sizeof(parsed.md_rinfo)) != 0) {
		snprintf(parsed.md_rinfo, sizeof(parsed.md_rinfo), "17106176");
	}
	if (json_extract_string(body, "X-Apple-I-MD-LU", parsed.md_lu, sizeof(parsed.md_lu)) != 0) {
		snprintf(parsed.md_lu, sizeof(parsed.md_lu), "00000000-0000-0000-0000-000000000000");
	}
	parsed.from_fallback = 0;
	*out = parsed;
	return 0;
}
