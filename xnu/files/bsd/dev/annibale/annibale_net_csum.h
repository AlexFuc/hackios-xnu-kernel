/*
 * Strict inbound hardware checksum classification for en0 frames.
 *
 * WCN7850 RXOLE validates IPv4 header and TCP/UDP pseudo-header + payload
 * checksums on decapsulated frames. Only non-fragmented, option-free IPv4
 * and extension-free IPv6 TCP/UDP packets with a non-zero UDP checksum are
 * marked hardware-verified for XNU; all other frames remain at 0 so the
 * BSD stack verifies them in software.
 */
#ifndef _ANNIBALE_NET_CSUM_H_
#define _ANNIBALE_NET_CSUM_H_

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifndef KERNEL
enum {
	MBUF_CSUM_DID_IP     = 0x0100,
	MBUF_CSUM_IP_GOOD    = 0x0200,
	MBUF_CSUM_DID_DATA   = 0x0400,
	MBUF_CSUM_PSEUDO_HDR = 0x0800
};
#endif

static inline uint32_t
annibale_net_rx_csum_flags(const uint8_t *frame, size_t length, bool hw_csum_ok,
    uint32_t *csum_val)
{
	uint16_t etype;

	if (csum_val != NULL) {
		*csum_val = 0;
	}
	if (!hw_csum_ok || frame == NULL || length < 14u + 20u) {
		return 0;
	}
	etype = (uint16_t)(((uint16_t)frame[12] << 8) | frame[13]);
	if (etype == 0x0800u) {
		uint16_t ip_len = (uint16_t)(((uint16_t)frame[16] << 8) | frame[17]);
		uint16_t frag = (uint16_t)(((uint16_t)frame[20] << 8) | frame[21]);
		uint8_t proto = frame[23];

		if (frame[14] != 0x45u || ip_len < 20u ||
		    14u + (size_t)ip_len > length || (frag & 0x3fffu) != 0) {
			return 0;
		}
		if (proto == 6u) {
			if (ip_len < 20u + 20u) {
				return 0;
			}
		} else if (proto == 17u) {
			if (ip_len < 20u + 8u ||
			    (frame[14 + 20 + 6] | frame[14 + 20 + 7]) == 0) {
				return 0;
			}
		} else {
			return 0;
		}
		if (csum_val != NULL) {
			*csum_val = 0xffffu;
		}
		return (MBUF_CSUM_DID_IP | MBUF_CSUM_IP_GOOD |
		    MBUF_CSUM_DID_DATA | MBUF_CSUM_PSEUDO_HDR);
	}
	if (etype == 0x86ddu) {
		uint16_t payload_len;
		uint8_t nxt;

		if (length < 14u + 40u || (frame[14] >> 4) != 6u) {
			return 0;
		}
		payload_len = (uint16_t)(((uint16_t)frame[18] << 8) | frame[19]);
		nxt = frame[20];
		if (14u + 40u + (size_t)payload_len > length) {
			return 0;
		}
		if (nxt == 6u) {
			if (payload_len < 20u) {
				return 0;
			}
		} else if (nxt == 17u) {
			if (payload_len < 8u ||
			    (frame[14 + 40 + 6] | frame[14 + 40 + 7]) == 0) {
				return 0;
			}
		} else {
			return 0;
		}
		if (csum_val != NULL) {
			*csum_val = 0xffffu;
		}
		return (MBUF_CSUM_DID_DATA | MBUF_CSUM_PSEUDO_HDR);
	}
	return 0;
}

#endif /* _ANNIBALE_NET_CSUM_H_ */
