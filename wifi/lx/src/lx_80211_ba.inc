/*
 * Regulatory domain application and Block Ack action parsing, split out of lx_80211.c to keep it under 1200 lines.
 * Included by wifi/lx/src/lx_80211.c.
 */

/*
 * What cfg80211 does with a domain (Linux: net/wireless/reg.c, handle_channel()): a channel
 * may be used if a rule covers its 20 MHz, and takes the rule's limits; otherwise it is
 * disabled. The driver reads the result off the channels when it tells the firmware which it
 * may use (reg.c: ath12k_reg_update_chan_list()), and so does the scan below.
 */
static void
regd_apply(struct lx_radio *radio)
{
	const struct linuxkpi_ieee80211_regdomain *regd = radio->regd;
	char said[160] = "";

	for (unsigned band = 0; band < NUM_NL80211_BANDS; band++) {
		struct ieee80211_supported_band *has = radio->wiphy->bands[band];
		int allowed = 0;

		for (int i = 0; has != NULL && i < has->n_channels; i++) {
			struct linuxkpi_ieee80211_channel *channel = &has->channels[i];
			const struct ieee80211_reg_rule *rule = NULL;

			if (!radio->kept) {
				channel->orig_flags = channel->flags;
				channel->orig_mpwr = channel->max_power;
			}
			for (int r = 0; r < regd->n_reg_rules && rule == NULL; r++) {
				if (regd->reg_rules[r].freq_range.start_freq_khz <= ((int)channel->center_freq - 10) * 1000 &&
				    regd->reg_rules[r].freq_range.end_freq_khz >= ((int)channel->center_freq + 10) * 1000) {
					rule = &regd->reg_rules[r];
				}
			}
			channel->flags = channel->orig_flags & ~(IEEE80211_CHAN_DISABLED | IEEE80211_CHAN_NO_IR | IEEE80211_CHAN_RADAR);
			if (rule == NULL) {
				channel->flags |= IEEE80211_CHAN_DISABLED;
				continue;
			}
			if (rule->flags & NL80211_RRF_NO_IR) {
				channel->flags |= IEEE80211_CHAN_NO_IR;
			}
			if (rule->flags & NL80211_RRF_DFS) {
				channel->flags |= IEEE80211_CHAN_RADAR;
			}
			/* AUTO_BW can span adjacent rules. station_width checks every 20 MHz in the block. */
			bool auto_bw = (rule->flags & NL80211_RRF_AUTO_BW) != 0;
			unsigned limit = rule->freq_range.max_bandwidth_khz;
			if ((rule->flags & NL80211_RRF_NO_80MHZ) || (!auto_bw && limit < 80000)) {
				channel->flags |= IEEE80211_CHAN_NO_80MHZ;
			}
			if ((rule->flags & NL80211_RRF_NO_160MHZ) || (!auto_bw && limit < 160000)) {
				channel->flags |= IEEE80211_CHAN_NO_160MHZ;
			}
			channel->max_reg_power = rule->power_rule.max_eirp / 100;	/* (hundredths of a dBm) */
			channel->max_antenna_gain = rule->power_rule.max_antenna_gain / 100;
			channel->max_power = channel->orig_mpwr != 0 && channel->orig_mpwr < channel->max_reg_power ?
			    channel->orig_mpwr : channel->max_reg_power;
			allowed++;
		}
		if (has != NULL) {
			snprintf(said + strlen(said), sizeof(said) - strlen(said), " %d of %d in band %u,", allowed, has->n_channels, band);
		}
	}
	radio->kept = true;
	printf("lx: the regulatory domain \"%c%c\" (%d rules) allows the radio's channels:%s\n", regd->alpha2[0], regd->alpha2[1],
	    regd->n_reg_rules, said);
}

/*
 * The driver's domain for its radio (which it has from the firmware). It keeps its own copy and
 * may free it. The driver calls this from work of its own, one call at a time, and may be
 * waiting for that work to end while it holds the radio's lock: so that lock is not taken here.
 * A domain that comes when the radio is no longer registered is not applied (the firmware sends
 * one whenever the country changes, also while the driver is on its way down).
 */
int
linuxkpi_regulatory_set_wiphy_regd_sync(struct wiphy *wiphy, struct linuxkpi_ieee80211_regdomain *regd)
{
	struct lx_radio *radio = (struct lx_radio *)wiphy->priv;
	struct linuxkpi_ieee80211_regdomain *copy, *old;
	size_t size;

	if (regd == NULL) {
		return (-EINVAL);
	}
	size = sizeof(*regd) + regd->n_reg_rules * sizeof(regd->reg_rules[0]);
	copy = kmalloc(size, GFP_KERNEL);
	if (copy == NULL) {
		return (-ENOMEM);
	}
	memcpy(copy, regd, size);
	lx_os_lock();
	if (!radio->registered) {
		lx_os_unlock();
		kfree(copy);
		return (-ENODEV);
	}
	radio->applying++;
	lx_os_unlock();
	old = radio->regd;
	radio->regd = copy;
	wiphy->regd = copy;
	regd_apply(radio);
	lx_os_lock();
	radio->applying--;
	lx_os_wakeup(&radio->applying);
	lx_os_unlock();
	kfree(old);
	return (0);
}

/* An action frame, block ack's: ADDBA request (0) or DELBA (2); done on the driver's terms in ba_handle(). */
static void
ba_action_received(struct lx_radio *radio, const uint8_t *f, unsigned length)
{
	unsigned tid;
	bool queued = false;

	lx_os_lock();
	if (radio->leaving || radio->reached < IEEE80211_STA_ASSOC) {
		lx_os_unlock();
		return;
	}
	if (f[25] == 0 && length >= 33) {
		unsigned params = f[27] | f[28] << 8;

		tid = params >> 2 & 15;
		if (tid >= nitems(radio->ba)) {
			lx_os_unlock();
			return;
		}
		radio->ba[tid].start = true;
		radio->ba[tid].amsdu = params & 1;
		radio->ba[tid].size = (uint16_t)(params >> 6);
		radio->ba[tid].token = f[26];
		radio->ba[tid].timeout = (uint16_t)(f[29] | f[30] << 8);
		radio->ba[tid].ssn = (uint16_t)((f[31] | f[32] << 8) >> 4);
		radio->ba_asked |= (uint8_t)(1u << tid);
		radio->eap_set_key_inflight++;
		queued = true;
	} else if (f[25] == 2) {
		tid = f[27] >> 4;
		if (!(f[27] & 8) || tid >= nitems(radio->ba)) { /* Only the originator can stop our RX session. */
			lx_os_unlock();
			return;
		}
		radio->ba[tid].start = false;
		radio->ba_asked |= (uint8_t)(1u << tid);
		radio->eap_set_key_inflight++;
		queued = true;
	}
	lx_os_unlock();
	if (queued) {
		queue_work(radio->work, &radio->ba_work);
		lx_os_lock();
		if (--radio->eap_set_key_inflight == 0) {
			lx_os_wakeup(&radio->eap_set_key_inflight);
		}
		lx_os_unlock();
	}
}
