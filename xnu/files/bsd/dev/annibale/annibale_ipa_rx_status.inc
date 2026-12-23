#ifndef _ANNIBALE_IPA_RX_STATUS_INC_
#define _ANNIBALE_IPA_RX_STATUS_INC_

/*
 * IPA v5.5 WAN consumer receive framing. Each packet on the AP receive pipe is preceded by a
 * 32-byte general packet status (ipahal ipa_gen_pkt_status_hw_v5_5): opcode byte 0, pkt_len bytes
 * 4..5, source endpoint byte 6, destination endpoint byte 30. The QMAP frame follows; its base
 * header carries the v5 checksum extension when the next-header bit is set, and pkt_len excludes
 * both headers but includes trailing padding. annibale_ipa_rx_qmap() validates the extension and
 * delivers the IP packet. The live RX format (status on/off, checksum offload, aggregation) is a
 * device-confirmation item; a frame that does not match is rejected, not coerced.
 */

enum ipa_wan_rx_format {
	IPA_WAN_RX_STATUS_55_QMAP = 1,
};

#define IPA_WAN_STATUS_55_LEN 32u

struct ipa_wan_rx {
	uint8_t *frame;
	size_t capacity;
	size_t frame_len;
	size_t frame_used;
	unsigned endpoint;
	unsigned endpoint_count;
	enum ipa_wan_rx_format format;
};

static int
ipa_wan_rx_init(struct ipa_wan_rx *rx, enum ipa_wan_rx_format format,
    uint8_t *frame, size_t capacity, unsigned endpoint, unsigned endpoint_count)
{
	if (format != IPA_WAN_RX_STATUS_55_QMAP) {
		return EPROTONOSUPPORT;
	}
	if (frame == NULL || capacity < QMAP_HDR_LEN || endpoint >= endpoint_count ||
	    endpoint_count > UINT8_MAX + 1u) {
		return EINVAL;
	}
	*rx = (struct ipa_wan_rx){ .frame = frame, .capacity = capacity,
		.endpoint = endpoint, .endpoint_count = endpoint_count, .format = format };
	return 0;
}

/* Run on the serialized RX consumer after DMA completion and synchronization. */
static int
ipa_wan_rx_feed(struct ipa_wan_rx *rx, const uint8_t *data, size_t len)
{
	if (rx->format != IPA_WAN_RX_STATUS_55_QMAP) {
		return EPROTONOSUPPORT;
	}
	while (len != 0) {
		if (rx->frame_len == 0) {
			if (len < IPA_WAN_STATUS_55_LEN) {
				return EMSGSIZE;
			}
			const uint8_t *status = data;
			data += IPA_WAN_STATUS_55_LEN;
			len -= IPA_WAN_STATUS_55_LEN;
			if (status[0] != 0x01 && status[0] != 0x04 && status[0] != 0x40) {
				return EPROTO;
			}
			if (status[6] >= rx->endpoint_count || status[30] >= rx->endpoint_count) {
				return EPROTO;
			}
			uint16_t status_len = (uint16_t)status[4] | ((uint16_t)status[5] << 8);
			/* Empty packet status marks the end of an aggregate. */
			if (status_len == 0) {
				continue;
			}
			if (status[30] != rx->endpoint) {
				return EPROTO;
			}
			if (len < QMAP_HDR_LEN) {
				return EMSGSIZE;
			}
			/* The v5 checksum extension follows the base header; pkt_len excludes both. */
			size_t hdr_len = QMAP_HDR_LEN +
			    ((data[0] & QMAP_NEXT_HEADER) ? QMAP_V5_CSUM_LEN : 0);
			if (len < hdr_len) {
				return EMSGSIZE;
			}
			size_t framed = hdr_len + ((size_t)data[2] << 8 | data[3]);
			/*
			 * If MPSS aggregated multiple QMAP frames under one IPA 5.5 status header,
			 * status_len covers the full aggregate payload (> framed). Validate frame
			 * boundaries cleanly so annibale_ipa_rx_qmap() can deliver every packet.
			 */
			if (status_len > framed && status_len <= rx->capacity && status_len <= len) {
				size_t off = framed;
				bool valid_aggr = true;
				while (off < status_len) {
					if (status_len - off < QMAP_HDR_LEN) {
						valid_aggr = false;
						break;
					}
					size_t nh = QMAP_HDR_LEN +
					    ((data[off] & QMAP_NEXT_HEADER) ? QMAP_V5_CSUM_LEN : 0);
					if (status_len - off < nh) {
						valid_aggr = false;
						break;
					}
					size_t qlen = ((size_t)data[off + 2] << 8 | data[off + 3]);
					size_t step = nh + qlen;
					if (qlen == 0 || off + step > status_len) {
						valid_aggr = false;
						break;
					}
					off += step;
				}
				if (valid_aggr && off == status_len) {
					framed = status_len;
				}
			}
			if (framed > rx->capacity) {
				return EMSGSIZE;
			}
			rx->frame_len = framed;
		}

		if (rx->frame_used == 0 && len >= rx->frame_len) {
			size_t flen = rx->frame_len;
			rx->frame_len = 0;
			annibale_ipa_rx_qmap(data, flen);
			data += flen;
			len -= flen;
			continue;
		}

		size_t frame_left = rx->frame_len - rx->frame_used;
		size_t copy_len = len < frame_left ? len : frame_left;
		memcpy(rx->frame + rx->frame_used, data, copy_len);
		rx->frame_used += copy_len;
		data += copy_len;
		len -= copy_len;
		if (rx->frame_used != rx->frame_len) {
			return 0;
		}
		annibale_ipa_rx_qmap(rx->frame, rx->frame_len);
		rx->frame_len = rx->frame_used = 0;
	}
	return 0;
}

/* End ownership of any retained fragment when the RX stream is stopped. */
static int
ipa_wan_rx_finish(struct ipa_wan_rx *rx)
{
	int error = rx->frame_len != 0 ? EMSGSIZE : 0;
	rx->frame_len = rx->frame_used = 0;
	return error;
}

#endif /* _ANNIBALE_IPA_RX_STATUS_INC_ */
