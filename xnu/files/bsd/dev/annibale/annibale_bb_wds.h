/* Wire helpers shared by the QMUX bridge and WDA negotiation. Included by annibale_bb_qmux.h. */
static inline int
bbq_wds_result(const uint8_t *sdu, uint32_t n, uint32_t *result, uint32_t *error)
{
	const uint8_t *v = BBQ_NULL;

	if (n < BBQ_SDU_HDR || sdu[0] != BBQ_RESPONSE || BBQ_SDU_HDR + bbq_rd16(sdu + 5) != n) {
		return 0;
	}
	for (uint32_t pos = BBQ_SDU_HDR; pos < n;) {
		if (n - pos < 3u) {
			return 0;
		}
		uint32_t len = bbq_rd16(sdu + pos + 1);
		if (len > n - pos - 3u) {
			return 0;
		}
		if (sdu[pos] == 0x02) {
			if (v != BBQ_NULL || len != 4u) {
				return 0;
			}
			v = sdu + pos + 3;
		}
		pos += 3u + len;
	}
	if (v == BBQ_NULL) {
		return 0;
	}
	*result = bbq_rd16(v);
	*error = bbq_rd16(v + 2);
	return (*result == 0 && *error == 0) || (*result == 1 && *error != 0);
}

static inline void
bbq_wds_put_ep(uint8_t *tmp, uint32_t *w)
{
	tmp[(*w)++] = 0x10;
	bbq_wr16(tmp + *w, 8); *w += 2;
	bbq_wr32(tmp + *w, BBQ_WDA_EP_EMBEDDED); *w += 4;
	bbq_wr32(tmp + *w, BBQ_WDA_IFACE_EMBEDDED); *w += 4;
}
static inline int
bbq_wds_tlv_stripped(uint32_t type)
{
	switch (type) {
	case 0x90: case 0x91: case 0x9b: case 0x9c: case 0xaa: case 0xae: case 0xaf: case 0xbd:
	case 0xc1: case 0xc2: case 0xd0: case 0xd1: case 0xdd: case 0xa1: case 0xa2:
		return 1;
	default:
		return 0;
	}
}
static inline uint32_t
bbq_wds_strip_apple_tlvs(const uint8_t *frame, uint32_t frame_len, uint8_t *out, uint32_t room)
{
	const uint8_t *sdu = frame + BBQ_HDR;
	const uint8_t *t;
	uint32_t slen = frame_len - BBQ_HDR, tlen, off = 0, w = BBQ_SDU_HDR;

	if (frame_len < BBQ_HDR + BBQ_SDU_HDR || room < BBQ_HDR + BBQ_SDU_HDR ||
	    BBQ_SDU_HDR + bbq_rd16(sdu + 5) != slen) {
		return 0;
	}
	uint8_t *tmp = out + BBQ_HDR;
	room -= BBQ_HDR;
	__builtin_memcpy(out, frame, BBQ_HDR);
	tlen = bbq_rd16(sdu + 5);
	t = sdu + BBQ_SDU_HDR;
	for (uint32_t i = 0; i < BBQ_SDU_HDR; i++) {
		tmp[i] = sdu[i];
	}
	while (off + 3u <= tlen) {
		uint32_t type = t[off], len = bbq_rd16(t + off + 1);
		const uint8_t *v = t + off + 3;

		if (off + 3u + len > tlen) {
			return 0;
		}
		if (bbq_wds_tlv_stripped(type)) {
			off += 3u + len;
			continue;
		}
		if (w + 3u + len > room) {
			return 0;
		}
		tmp[w++] = t[off];
		bbq_wr16(tmp + w, (uint16_t)len); w += 2;
		for (uint32_t j = 0; j < len; j++) {
			tmp[w++] = v[j];
		}
		off += 3u + len;
	}
	if (off != tlen) {
		return 0;
	}
	bbq_wr16(tmp + 5, (uint16_t)(w - BBQ_SDU_HDR));
	bbq_wr16(out + 1, (uint16_t)(BBQ_HDR + w - 1u));
	return w;
}

/* A mux-only request grows by eleven bytes. The caller supplies a separate output buffer. */
static inline uint32_t
bbq_wds_rebuild_bind(const uint8_t *frame, uint32_t frame_len, uint32_t insert_ep_if_mux,
    uint8_t *out, uint32_t room)
{
	const uint8_t *sdu = frame + BBQ_HDR;
	const uint8_t *t;
	uint32_t slen = frame_len - BBQ_HDR, tlen, off = 0, w = BBQ_SDU_HDR;
	int saw_ep = 0, saw_mux = 0;

	if (frame_len < BBQ_HDR + BBQ_SDU_HDR || room < BBQ_HDR + BBQ_SDU_HDR ||
	    BBQ_SDU_HDR + bbq_rd16(sdu + 5) != slen) {
		return 0;
	}
	uint8_t *tmp = out + BBQ_HDR;
	room -= BBQ_HDR;
	__builtin_memcpy(out, frame, BBQ_HDR);
	tlen = bbq_rd16(sdu + 5);
	t = sdu + BBQ_SDU_HDR;
	for (uint32_t i = 0; i < BBQ_SDU_HDR; i++) {
		tmp[i] = sdu[i];
	}
	while (off + 3u <= tlen) {
		uint32_t type = t[off], len = bbq_rd16(t + off + 1);
		const uint8_t *v = t + off + 3;

		if (off + 3u + len > tlen) {
			return 0;
		}
		if (bbq_wds_tlv_stripped(type)) {
			off += 3u + len;
			continue;
		}
		if (type == 0x10u) {
			if (saw_ep || len != 8u || w + 11u > room) {
				return 0;
			}
			bbq_wds_put_ep(tmp, &w);
			saw_ep = 1;
		} else if (type == 0x11u) {
			if (saw_mux || (len != 1u && len != 4u) || w + 4u > room) {
				return 0;
			}
			tmp[w++] = 0x11;
			bbq_wr16(tmp + w, 1); w += 2;
			tmp[w++] = v[0];
			saw_mux = 1;
		} else {
			if (w + 3u + len > room) {
				return 0;
			}
			tmp[w++] = t[off];
			bbq_wr16(tmp + w, (uint16_t)len); w += 2;
			for (uint32_t j = 0; j < len; j++) {
				tmp[w++] = v[j];
			}
		}
		off += 3u + len;
	}
	if (off != tlen || (insert_ep_if_mux && !saw_mux)) {
		return 0;
	}
	if (!saw_ep && insert_ep_if_mux) {
		if (w + 11u > room) {
			return 0;
		}
		bbq_wds_put_ep(tmp, &w);
	}
	bbq_wr16(tmp + 5, (uint16_t)(w - BBQ_SDU_HDR));
	bbq_wr16(out + 1, (uint16_t)(BBQ_HDR + w - 1u));
	return w;
}
