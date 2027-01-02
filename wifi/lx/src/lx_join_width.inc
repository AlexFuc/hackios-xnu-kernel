/*
 * Channel width selection (VHT160 both encodings, VHT80, HT40 fallback) and Block Ack handling,
 * split out of lx_join.c to keep it under 1200 lines. Included by wifi/lx/src/lx_join.c.
 */

/*
 * The access point's requests to send us frames in aggregates (A-MPDU) for a traffic class, and to
 * stop doing so, as mac80211 handles them (net/mac80211/agg-rx.c): the driver told (its
 * ampdu_action, which sets up the firmware's reorder queue for the class), then the answer, ADDBA
 * response, with the window size the driver can take. Without this every frame goes on its own
 * and the link carries about a third of what it could. On the driver's work queue: the driver's
 * call sends WMI commands, which the thread that brought the request must be free to see answered.
 */
static void
ba_handle(struct work_struct *work)
{
	struct lx_radio *radio = __containerof(work, struct lx_radio, ba_work);
	struct ieee80211_hw *hw = &radio->hw;

	for (unsigned tid = 0; tid < 8; tid++) {
		struct ieee80211_ampdu_params params = { .sta = radio->sta, .tid = (uint8_t)tid };
		struct sk_buff *skb;
		uint8_t *frame;
		bool asked, start;
		uint8_t token;
		uint16_t size;
		int ret = 0;

		lx_os_lock();
		asked = (radio->ba_asked & 1u << tid) != 0;
		radio->ba_asked &= (uint8_t)~(1u << tid);
		start = radio->ba[tid].start;
		token = radio->ba[tid].token;
		size = radio->ba[tid].size;
		params.ssn = radio->ba[tid].ssn;
		params.timeout = radio->ba[tid].timeout;
		params.amsdu = radio->ba[tid].amsdu;
		params.buf_size = size == 0 || size > hw->max_rx_aggregation_subframes ? hw->max_rx_aggregation_subframes : size;
		lx_os_unlock();
		if (!asked || radio->sta == NULL || radio->reached < IEEE80211_STA_ASSOC) {
			continue;
		}
		mutex_lock(&hw->wiphy->mtx);
		if (radio->ba[tid].active) {			/* a new request for a class that has one: the old one goes first */
			params.action = IEEE80211_AMPDU_RX_STOP;
			radio->ops->ampdu_action(hw, radio->vif, &params);
			radio->ba[tid].active = false;
		}
		if (start) {
			params.action = IEEE80211_AMPDU_RX_START;
			ret = radio->ops->ampdu_action(hw, radio->vif, &params);
			radio->ba[tid].active = ret == 0;
		}
		mutex_unlock(&hw->wiphy->mtx);
		if (!start) {
			continue;
		}
		radio->ba_sessions += ret == 0;
		radio->ba_refused += ret != 0;
		lx_tell("lx: BLOCK ACK for traffic class %u: the access point asks to send aggregates of up to %u frames; the driver "
		    "takes %u: %d\n", tid, size, params.buf_size, ret);
		if ((skb = lx_frame_new(radio, 24 + 9, &frame)) == NULL) {
			continue;
		}
		frame = lx_management(radio, frame, 0xd0);
		frame[0] = 3;				/* block ack */
		frame[1] = 1;				/* ADDBA response */
		frame[2] = token;
		frame[3] = ret == 0 ? 0 : 37;		/* success, or "the request has been declined" */
		frame[4] = 0;
		{
			unsigned answer = (params.amsdu ? 1u : 0u) | 2u | tid << 2 | (unsigned)params.buf_size << 6;

			frame[5] = (uint8_t)answer;
			frame[6] = (uint8_t)(answer >> 8);
		}
		frame[7] = (uint8_t)params.timeout;
		frame[8] = (uint8_t)(params.timeout >> 8);
		lx_frame_send(radio, skb);
	}
}

/* A contiguous VHT channel must include the primary on its 20 MHz grid. */
static bool
vht_channel_allowed(struct wiphy *wiphy, unsigned primary, unsigned center, unsigned width)
{
	unsigned first = center - width / 2 + 10;
	unsigned forbidden = IEEE80211_CHAN_DISABLED | IEEE80211_CHAN_NO_80MHZ;

	if (primary < first || primary >= first + width || (primary - first) % 20 != 0) {
		return (false);
	}
	if (width == 160) {
		forbidden |= IEEE80211_CHAN_NO_160MHZ;
	}
	for (unsigned freq = first; freq < first + width; freq += 20) {
		struct linuxkpi_ieee80211_channel *c = linuxkpi_ieee80211_get_channel(wiphy, freq);

		if (c == NULL || c->band != NL80211_BAND_5GHZ || (c->flags & forbidden)) {
			return (false);
		}
	}
	return (true);
}

/* Decode both VHT operation encodings, then fall back through the primary 80 and HT channels. */
static void
station_width(struct lx_radio *radio, struct linuxkpi_ieee80211_channel *primary, struct cfg80211_chan_def *def)
{
	const struct lx_target *target = &radio->target;
	struct ieee80211_supported_band *band = radio->wiphy->bands[primary->band];
	const uint8_t *ht = lx_element(target->elements, target->elements_length, 61);
	const uint8_t *vht = lx_element(target->elements, target->elements_length, 192);
	unsigned offset;

	def->chan = primary;
	def->width = NL80211_CHAN_WIDTH_20;
	def->center_freq1 = primary->center_freq;
	radio->width = 20;
	if (ht == NULL || ht[1] < 22 || !band->ht_cap.ht_supported ||
	    !(band->ht_cap.cap & IEEE80211_HT_CAP_SUP_WIDTH_20_40) || !(ht[3] & 4)) {
		return;
	}
	if (vht != NULL && vht[1] >= 5 && primary->band == NL80211_BAND_5GHZ && band->vht_cap.vht_supported) {
		unsigned center80 = 0, center160 = 0;
		unsigned widths = band->vht_cap.cap & IEEE80211_VHT_CAP_SUPP_CHAN_WIDTH_MASK;

		if (vht[2] == IEEE80211_VHT_CHANWIDTH_160MHZ) {
			center160 = 5000 + 5 * vht[3];
			center80 = primary->center_freq < center160 ? center160 - 40 : center160 + 40;
		} else if (vht[2] == IEEE80211_VHT_CHANWIDTH_80MHZ || vht[2] == IEEE80211_VHT_CHANWIDTH_80P80MHZ) {
			center80 = 5000 + 5 * vht[3];
			/* Revised 160 MHz signalling places the full center eight channel numbers from segment 0. */
			if (vht[2] == IEEE80211_VHT_CHANWIDTH_80MHZ && vht[4] != 0 &&
			    (vht[3] + 8 == vht[4] || vht[4] + 8 == vht[3])) {
				center160 = 5000 + 5 * vht[4];
			}
		}
		if (center80 && vht_channel_allowed(radio->wiphy, primary->center_freq, center80, 80)) {
			if (center160 && (widths == IEEE80211_VHT_CAP_SUPP_CHAN_WIDTH_160MHZ ||
			    widths == IEEE80211_VHT_CAP_SUPP_CHAN_WIDTH_160_80PLUS80MHZ) &&
			    vht_channel_allowed(radio->wiphy, primary->center_freq, center160, 160)) {
				def->width = NL80211_CHAN_WIDTH_160;
				def->center_freq1 = center160;
				radio->width = 160;
			} else {
				def->width = NL80211_CHAN_WIDTH_80;
				def->center_freq1 = center80;
				radio->width = 80;
			}
			return;
		}
	}
	offset = ht[3] & 3;		/* the second 20 MHz: 1 above, 3 below, 0 none */
	if (offset == 1 || offset == 3) {
		struct linuxkpi_ieee80211_channel *second = linuxkpi_ieee80211_get_channel(radio->wiphy, offset == 1 ?
		    primary->center_freq + 20 : primary->center_freq - 20);

		if (second != NULL && !(second->flags & IEEE80211_CHAN_DISABLED) && !(primary->flags & (offset == 1 ?
		    IEEE80211_CHAN_NO_HT40PLUS : IEEE80211_CHAN_NO_HT40MINUS))) {
			def->width = NL80211_CHAN_WIDTH_40;
			def->center_freq1 = offset == 1 ? primary->center_freq + 10 : primary->center_freq - 10;
			radio->width = 40;
		}
	}
}

/* ---- Wi-Fi 6 (802.11ax HE) capability negotiation and 5 GHz candidate scoring -------------------------- */

#ifndef IEEE80211_HE_PHY_CAP6_PPE_THRESHOLD_PRESENT
#define IEEE80211_HE_PHY_CAP6_PPE_THRESHOLD_PRESENT	0x80u
#endif

static __attribute__((__noinline__)) uint16_t
he_mcs_intersect(uint16_t ap_map, uint16_t own_map)
{
	uint16_t out = 0;

	for (unsigned s = 0; s < 8u; s++) {
		unsigned a = (ap_map >> (2u * s)) & 3u;
		unsigned b = (own_map >> (2u * s)) & 3u;
		unsigned m = (a == 3u || b == 3u) ? 3u : (a < b ? a : b);

		out |= (uint16_t)(m << (2u * s));
	}
	return (out);
}

static uint8_t
he_mcs_max_nss(uint16_t map)
{
	uint8_t nss = 0;

	for (unsigned s = 0; s < 8u; s++) {
		if (((map >> (2u * s)) & 3u) != 3u) {
			nss = (uint8_t)(s + 1u);
		}
	}
	return (nss);
}

static unsigned
he_ppe_len(const uint8_t *ppe, unsigned avail)
{
	unsigned nss, ru_mask, ru_cnt = 0, bits, len;

	if (avail == 0u) {
		return (0u);
	}
	nss = (ppe[0] & 0x07u) + 1u;
	ru_mask = (ppe[0] >> 3) & 0x0fu;
	for (unsigned i = 0; i < 4u; i++) {
		ru_cnt += (ru_mask >> i) & 1u;
	}
	if (ru_cnt == 0u) {
		return (0u);
	}
	bits = 7u + nss * ru_cnt * 6u;
	len = (bits + 7u) / 8u;
	if (len > IEEE80211_HE_CAP_PPE_THRES_MAX) {
		len = IEEE80211_HE_CAP_PPE_THRES_MAX;
	}
	return (len <= avail ? len : 0u);
}

static __attribute__((__noinline__)) void
he_station_abilities(struct lx_radio *radio, const uint8_t *elements, unsigned length)
{
	struct ieee80211_supported_band *band = radio->wiphy->bands[radio->channel->def.chan->band];
	struct ieee80211_sta *sta = radio->sta;
	struct ieee80211_bss_conf *conf = &radio->vif->bss_conf;
	struct ieee80211_sta_he_cap *he = &sta->deflink.he_cap;
	const struct ieee80211_sta_he_cap *own;
	const uint8_t *e, *op;
	unsigned end, off;
	uint16_t ap_rx_80, ap_tx_80, ap_rx_160 = 0xffffu, ap_tx_160 = 0xffffu;
	uint16_t own_rx_80, own_tx_80, own_rx_160, own_tx_160;
	bool ap_160, ap_80p80, own_160, use_160;
	uint8_t he_nss;

	bzero(he, sizeof(*he));
	conf->he_support = false;
	conf->he_oper.params = 0;
	conf->he_bss_color.color = 0;
	conf->he_bss_color.enabled = 0;
	if (lx_os_option("wifi_no_he") != 0 || band == NULL) {
		return;
	}
	own = ieee80211_get_he_iftype_cap(band, NL80211_IFTYPE_STATION);
	if (own == NULL || !own->has_he) {
		return;
	}
	/* EID 255, Ext ID 35 (HE Capabilities): ext_id(1) + MAC(6) + PHY(11) + MCS80(4) >= 22 */
	if ((e = lx_ext_element(elements, length, 35)) == NULL || e[1] < 22u) {
		return;
	}
	end = 2u + (unsigned)e[1];
	memcpy(he->he_cap_elem.mac_cap_info, e + 3, 6);
	memcpy(he->he_cap_elem.phy_cap_info, e + 9, 11);
	off = 20u;
	ap_rx_80 = (uint16_t)(e[off] | ((uint16_t)e[off + 1] << 8));
	ap_tx_80 = (uint16_t)(e[off + 2] | ((uint16_t)e[off + 3] << 8));
	off += 4u;
	ap_160 = (he->he_cap_elem.phy_cap_info[0] & IEEE80211_HE_PHY_CAP0_CHANNEL_WIDTH_SET_160MHZ_IN_5G) != 0;
	ap_80p80 = (he->he_cap_elem.phy_cap_info[0] & IEEE80211_HE_PHY_CAP0_CHANNEL_WIDTH_SET_80PLUS80_MHZ_IN_5G) != 0;
	if (ap_160) {
		if (off + 4u > end) {
			return;
		}
		ap_rx_160 = (uint16_t)(e[off] | ((uint16_t)e[off + 1] << 8));
		ap_tx_160 = (uint16_t)(e[off + 2] | ((uint16_t)e[off + 3] << 8));
		off += 4u;
	}
	if (ap_80p80) {
		if (off + 4u > end) {
			return;
		}
		off += 4u;
	}
	own_160 = (own->he_cap_elem.phy_cap_info[0] & IEEE80211_HE_PHY_CAP0_CHANNEL_WIDTH_SET_160MHZ_IN_5G) != 0;
	use_160 = radio->width >= 160u && ap_160 && own_160;
	he->he_cap_elem.phy_cap_info[0] &= (uint8_t)~IEEE80211_HE_PHY_CAP0_CHANNEL_WIDTH_SET_80PLUS80_MHZ_IN_5G;
	if (!use_160) {
		he->he_cap_elem.phy_cap_info[0] &= (uint8_t)~IEEE80211_HE_PHY_CAP0_CHANNEL_WIDTH_SET_160MHZ_IN_5G;
	}
	if (radio->width < 40u) {
		he->he_cap_elem.phy_cap_info[0] &= (uint8_t)~(IEEE80211_HE_PHY_CAP0_CHANNEL_WIDTH_SET_40MHZ_IN_2G |
		    IEEE80211_HE_PHY_CAP0_CHANNEL_WIDTH_SET_40MHZ_80MHZ_IN_5G);
	}
	own_rx_80 = le16_to_cpu(own->he_mcs_nss_supp.rx_mcs_80);
	own_tx_80 = le16_to_cpu(own->he_mcs_nss_supp.tx_mcs_80);
	own_rx_160 = le16_to_cpu(own->he_mcs_nss_supp.rx_mcs_160);
	own_tx_160 = le16_to_cpu(own->he_mcs_nss_supp.tx_mcs_160);
	he->he_mcs_nss_supp.rx_mcs_80 = cpu_to_le16(he_mcs_intersect(ap_rx_80, own_tx_80));
	he->he_mcs_nss_supp.tx_mcs_80 = cpu_to_le16(he_mcs_intersect(ap_tx_80, own_rx_80));
	if (use_160) {
		he->he_mcs_nss_supp.rx_mcs_160 = cpu_to_le16(he_mcs_intersect(ap_rx_160, own_tx_160));
		he->he_mcs_nss_supp.tx_mcs_160 = cpu_to_le16(he_mcs_intersect(ap_tx_160, own_rx_160));
	} else {
		he->he_mcs_nss_supp.rx_mcs_160 = cpu_to_le16(0xffffu);
		he->he_mcs_nss_supp.tx_mcs_160 = cpu_to_le16(0xffffu);
	}
	he->he_mcs_nss_supp.rx_mcs_80p80 = cpu_to_le16(0xffffu);
	he->he_mcs_nss_supp.tx_mcs_80p80 = cpu_to_le16(0xffffu);
	he_nss = he_mcs_max_nss(le16_to_cpu(he->he_mcs_nss_supp.rx_mcs_80));
	if (he_nss == 0u || he_mcs_max_nss(le16_to_cpu(he->he_mcs_nss_supp.tx_mcs_80)) == 0u) {
		bzero(he, sizeof(*he));
		return;
	}
	if (use_160) {
		uint8_t nss160 = he_mcs_max_nss(le16_to_cpu(he->he_mcs_nss_supp.rx_mcs_160));

		if (nss160 == 0u || he_mcs_max_nss(le16_to_cpu(he->he_mcs_nss_supp.tx_mcs_160)) == 0u) {
			he->he_cap_elem.phy_cap_info[0] &= (uint8_t)~IEEE80211_HE_PHY_CAP0_CHANNEL_WIDTH_SET_160MHZ_IN_5G;
			he->he_mcs_nss_supp.rx_mcs_160 = cpu_to_le16(0xffffu);
			he->he_mcs_nss_supp.tx_mcs_160 = cpu_to_le16(0xffffu);
		} else if (nss160 < he_nss) {
			he_nss = nss160;
		}
	}
	if (he->he_cap_elem.phy_cap_info[6] & IEEE80211_HE_PHY_CAP6_PPE_THRESHOLD_PRESENT) {
		unsigned ppe_n = off < end ? he_ppe_len(e + off, end - off) : 0u;

		if (ppe_n != 0u) {
			memcpy(he->ppe_thres, e + off, ppe_n);
		} else {
			he->he_cap_elem.phy_cap_info[6] &= (uint8_t)~IEEE80211_HE_PHY_CAP6_PPE_THRESHOLD_PRESENT;
		}
	}
	he->has_he = true;
	conf->he_support = true;
	if (he_nss > sta->deflink.rx_nss) {
		sta->deflink.rx_nss = he_nss;
	}
	/* EID 255, Ext ID 36 (HE Operation): ext_id(1) + params(3) + bss_color(1) + basic_mcs(2) >= 7 */
	if ((op = lx_ext_element(elements, length, 36)) != NULL && op[1] >= 7u) {
		conf->he_oper.params = (uint32_t)op[3] | ((uint32_t)op[4] << 8) |
		    ((uint32_t)op[5] << 16) | ((uint32_t)op[6] << 24);
		conf->he_bss_color.color = op[6] & 0x3fu;
		conf->he_bss_color.enabled = (op[6] & 0x80u) == 0u;
	}
}

static __attribute__((__noinline__)) unsigned
he_request_element(struct lx_radio *radio, uint8_t *out)
{
	const struct lx_target *target = &radio->target;
	struct linuxkpi_ieee80211_channel *channel = radio->channel->def.chan;
	struct ieee80211_supported_band *band = radio->wiphy->bands[channel->band];
	const struct ieee80211_sta_he_cap *own;
	struct ieee80211_he_cap_elem elem;
	uint8_t *at = out;
	unsigned ppe_n = 0u;
	bool want_160;

	if (lx_os_option("wifi_no_he") != 0 || band == NULL ||
	    lx_ext_element(target->elements, target->elements_length, 35) == NULL) {
		return (0u);
	}
	own = ieee80211_get_he_iftype_cap(band, NL80211_IFTYPE_STATION);
	if (own == NULL || !own->has_he) {
		return (0u);
	}
	elem = own->he_cap_elem;
	elem.phy_cap_info[0] &= (uint8_t)~IEEE80211_HE_PHY_CAP0_CHANNEL_WIDTH_SET_80PLUS80_MHZ_IN_5G;
	if (radio->width < 160u) {
		elem.phy_cap_info[0] &= (uint8_t)~IEEE80211_HE_PHY_CAP0_CHANNEL_WIDTH_SET_160MHZ_IN_5G;
	}
	if (radio->width < 40u) {
		elem.phy_cap_info[0] &= (uint8_t)~(IEEE80211_HE_PHY_CAP0_CHANNEL_WIDTH_SET_40MHZ_IN_2G |
		    IEEE80211_HE_PHY_CAP0_CHANNEL_WIDTH_SET_40MHZ_80MHZ_IN_5G);
	}
	want_160 = (elem.phy_cap_info[0] & IEEE80211_HE_PHY_CAP0_CHANNEL_WIDTH_SET_160MHZ_IN_5G) != 0;
	if (elem.phy_cap_info[6] & IEEE80211_HE_PHY_CAP6_PPE_THRESHOLD_PRESENT) {
		ppe_n = he_ppe_len(own->ppe_thres, IEEE80211_HE_CAP_PPE_THRES_MAX);
		if (ppe_n == 0u) {
			elem.phy_cap_info[6] &= (uint8_t)~IEEE80211_HE_PHY_CAP6_PPE_THRESHOLD_PRESENT;
		}
	}
	*at++ = 255;
	*at++ = (uint8_t)(1u + sizeof(elem) + 4u + (want_160 ? 4u : 0u) + ppe_n);
	*at++ = 35;
	memcpy(at, &elem, sizeof(elem));
	at += sizeof(elem);
	memcpy(at, &own->he_mcs_nss_supp.rx_mcs_80, 4u);
	at += 4u;
	if (want_160) {
		memcpy(at, &own->he_mcs_nss_supp.rx_mcs_160, 4u);
		at += 4u;
	}
	if (ppe_n != 0u) {
		memcpy(at, own->ppe_thres, ppe_n);
		at += ppe_n;
	}
	return ((unsigned)(at - out));
}

static int
heard_target_score(const struct lx_heard *n)
{
	int score = (int)n->signal;

	if (lx_os_option("wifi_no_prefer_5g") != 0) {
		return (score);
	}
	if (n->frequency >= 5000u) {
		if (n->signal >= -74) {
			score += 18;
		} else if (n->signal >= -80) {
			score += 10;
		} else if (n->signal >= -84) {
			score += 4;
		}
	}
	if (lx_ext_element(n->elements, n->elements_length, 35) != NULL) {
		score += 4;
	}
	if (lx_element(n->elements, n->elements_length, 191) != NULL) {
		score += 2;
	}
	return (score);
}

static struct linuxkpi_ieee80211_channel *
target_channel(struct wiphy *wiphy, uint16_t frequency, const uint8_t *elements, unsigned elements_length)
{
	struct linuxkpi_ieee80211_channel *ch = linuxkpi_ieee80211_get_channel(wiphy, frequency), *ds;
	const uint8_t *e = lx_element(elements, elements_length, 3);

	if (e != NULL && e[1] == 1 && ch != NULL &&
	    (ds = linuxkpi_ieee80211_get_channel(wiphy, linuxkpi_ieee80211_channel_to_frequency(e[2], ch->band))) != NULL)
		ch = ds;
	return (ch);
}

/* Prefer a joinable BSSID matching the requested security (Open / WPA2-PSK / WPA3-SAE), favoring 5 GHz + HE. */
static bool
select_heard_target(struct lx_radio *radio, const struct annibale_sta_join *what, bool allow_fallback, bool *fallback_used)
{
	const struct lx_heard *best_exact = NULL, *best_join = NULL, *best_any = NULL;
	int best_join_score = -1000;
	bool want_bssid = !is_zero_ether_addr(what->bssid);
	bool steered_5g = false;
	struct lx_rsn_policy pol;

	*fallback_used = false;
	for (unsigned i = 0; i < radio->heard_count; i++) {
		const struct lx_heard *n = &radio->heard[i];
		if (n->name_length != what->ssid_length || memcmp(n->name, what->ssid, what->ssid_length) != 0 || !n->elements_length)
			continue;
		bool match = !want_bssid || memcmp(what->bssid, n->sender, ETH_ALEN) == 0;
		struct linuxkpi_ieee80211_channel *ch = target_channel(radio->hw.wiphy, n->frequency, n->elements, n->elements_length);
		bool ok = ch != NULL && !(ch->flags & IEEE80211_CHAN_DISABLED) &&
		    lx_rsn_select(n->elements, n->elements_length, n->capability, what->security, &pol) == NULL;
		if (want_bssid && match && ok && (best_exact == NULL || n->signal > best_exact->signal)) best_exact = n;
		if (ok) {
			int score = heard_target_score(n);
			if (best_join == NULL || score > best_join_score ||
			    (score == best_join_score && n->signal > best_join->signal)) {
				best_join = n;
				best_join_score = score;
			}
		}
		if (match && (best_any == NULL || n->signal > best_any->signal)) best_any = n;
	}
	/* If wifid pinned a 2.4 GHz BSSID while a healthy 5 GHz sibling of the same SSID+security is present, prefer 5 GHz. */
	if (want_bssid && best_exact != NULL && best_exact->frequency < 4000u &&
	    lx_os_option("wifi_no_prefer_5g") == 0 && best_join != NULL && best_join->frequency >= 5000u &&
	    best_join->signal >= -72 && best_join->signal >= best_exact->signal - 14) {
		lx_tell("lx: band steering from 2.4 GHz (%d dBm) to 5 GHz (%u MHz, %d dBm)\n",
		    best_exact->signal, best_join->frequency, best_join->signal);
		best_exact = best_join;
		steered_5g = true;
	}
	if (!want_bssid && best_join != NULL) {
		best_exact = best_join;
	}
	bool use_fallback = want_bssid && !steered_5g && best_exact == NULL && best_join != NULL && (allow_fallback || best_any != NULL);
	const struct lx_heard *pick = best_exact != NULL ? best_exact : use_fallback ? best_join : best_any;
	if (pick == NULL)
		return (false);
	*fallback_used = use_fallback;
	radio->target.found = true;
	memcpy(radio->target.address, pick->sender, ETH_ALEN);
	radio->target.frequency = pick->frequency;
	radio->target.interval = pick->interval;
	radio->target.capability = pick->capability;
	radio->target.signal = pick->signal;
	radio->target.elements_length = pick->elements_length;
	memcpy(radio->target.elements, pick->elements, pick->elements_length);
	return (best_exact != NULL || use_fallback);
}
