/* Host test: cc -Wall -Wextra -Werror test-annibale-awdl-services.c */
#include <assert.h>
#include <errno.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "../../xnu/files/bsd/dev/annibale/annibale_awdl_services.h"

int
main(void)
{
	/* Browse, TXT and PTR in request order. The instance is "demo". */
	static const uint8_t requests[] = {
		1, 2, 0, 0, 0,
		2, 28, 0, 19, 0, 4, 'd', 'e', 'm', 'o',
		8, '_', 'a', 'i', 'r', 'd', 'r', 'o', 'p', 0xc0, 0x0c, 0, 16, 1,
		3, 0, 0, 0, 2, 'o', 'k',
		2, 27, 0, 14, 0, 8, '_', 'a', 'i', 'r', 'd', 'r', 'o', 'p', 0xc0, 0x0c, 0, 12, 1,
		7, 0, 0, 0, 4, 'd', 'e', 'm', 'o', 0xc0, 0x27,
	};
	static const uint8_t expected[] = {
		6, 11, 0, 0, 0, 0, 0x34, 0x12, 4, 0, 8, 0, 0x80, 0x40,
		2, 14, 0, 3, 0, 0xc0, 7, 12, 5, 0, 0, 0, 4, 'd', 'e', 'm', 'o',
		2, 17, 0, 8, 0, 4, 'd', 'e', 'm', 'o', 0xc0, 7, 16, 3, 0, 0, 0, 2, 'o', 'k',
	};
	uint8_t wire[128];
	unsigned n;
	assert(!awdl_encode_services(requests, sizeof(requests), 0x1234, wire, sizeof(wire), &n));
	assert(n == sizeof(expected) && !memcmp(wire, expected, n));
	assert(awdl_encode_services(requests, sizeof(requests) - 1, 0, wire, sizeof(wire), &n) == EINVAL && !n);
	assert(awdl_encode_services(requests, sizeof(requests), 0, wire, 48, &n) == ENOSPC && !n);
	assert(!awdl_encode_services(NULL, 0, 0, wire, sizeof(wire), &n) && !n);
	puts("AWDL: DNS-SD wire records, bitmap, truncation and clear passed");
}
