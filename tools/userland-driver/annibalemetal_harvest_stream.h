/*
 * Stream the append-only harvest format one bounded record at a time.
 * A snapshot of the initial file size excludes later appends; a short read
 * or corrupt framing terminates replay rather than guessing the next offset.
 * The caller owns the record only until next()/clear(), after synchronous
 * compiler input consumption. Checksums and content keys remain the caller's job.
 */
#ifndef ANNIBALE_METAL_HARVEST_STREAM_H
#define ANNIBALE_METAL_HARVEST_STREAM_H
#include <errno.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <sys/types.h>
#include <unistd.h>

struct rw_harvest_stream {
	int fd;
	off_t at, end;
	uint8_t *record;
};

static inline bool
rw_harvest_pread(int fd, void *out, size_t count, off_t at)
{
	uint8_t *p = out;
	while (count) {
		ssize_t n = pread(fd, p, count, at);
		if (n < 0 && errno == EINTR) continue;
		if (n <= 0) return false;
		at += n; p += n; count -= (size_t)n;
	}
	return true;
}

static inline void
rw_harvest_stream_clear(struct rw_harvest_stream *s)
{
	free(s->record);
	s->record = NULL;
}

/* At most max_record bytes of input held, even when the harvest grows large. */
static inline uint32_t
rw_harvest_stream_next(struct rw_harvest_stream *s, uint32_t expect_magic,
    uint32_t min_record, uint32_t max_record)
{
	uint32_t prefix[2];
	rw_harvest_stream_clear(s);
	if (min_record < sizeof(prefix) || min_record > max_record || s->at < 0 ||
	    s->end < s->at || (uint64_t)(s->end - s->at) < min_record ||
	    !rw_harvest_pread(s->fd, prefix, sizeof(prefix), s->at)) return 0;
	uint32_t len = prefix[1];
	if (prefix[0] != expect_magic || len < min_record || len > max_record ||
	    (uint64_t)len > (uint64_t)(s->end - s->at)) return 0;
	s->record = malloc(len);
	if (!s->record) return 0;
	memcpy(s->record, prefix, sizeof(prefix));
	if (!rw_harvest_pread(s->fd, s->record + sizeof(prefix), len - sizeof(prefix), s->at + sizeof(prefix))) {
		rw_harvest_stream_clear(s);
		return 0;
	}
	s->at += len;
	return len;
}
#endif
