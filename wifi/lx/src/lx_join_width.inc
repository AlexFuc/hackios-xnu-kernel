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
