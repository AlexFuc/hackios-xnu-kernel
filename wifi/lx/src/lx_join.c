/*
 * The station of the 802.11 layer, its second half (the first is lx_80211.c, whose remarks at the
 * top describe both): joining one network protected with WPA2 -- authentication, association,
 * the four-way handshake of lx_wpa.c, the keys given to the driver --, block ack sessions the
 * access point asks for, leaving again, and the station as the kernel asks for it (annibale_sta.h).
 */
#include "lx_80211.h"

/* ---- the station: block ack & channel width ----------------------------------------------------------- */

#include "lx_join_width.inc"

/* ---- the station: joining a network -------------------------------------------------------------------- */

/* Wait for the access point's answer to a management frame: one of the ANSWER_s, or ANSWER_NONE when the time is up. */
static int
answer_wait(struct lx_radio *radio, unsigned ms)
{
	unsigned long long began = lx_os_nanoseconds();
	int answer;

	lx_os_lock();
	while (radio->answer == ANSWER_NONE && lx_os_nanoseconds() - began < ms * 1000000ull) {
		lx_os_sleep(&radio->answer, 20 * 1000000ull);
	}
	answer = radio->answer;
	lx_os_unlock();
	return (answer);
}

/* The rates among `count` bytes of a rates element that the band has, as bits in the band's own order; and the "basic" ones. */
static uint32_t
rates_of(const struct ieee80211_supported_band *band, const uint8_t *rates, unsigned count, uint32_t *basic)
{
	uint32_t has = 0;

	for (unsigned i = 0; i < count; i++) {
		for (int r = 0; r < band->n_bitrates; r++) {
			if (band->bitrates[r].bitrate == (rates[i] & 0x7f) * 5u) {	/* (half megabits there, tenths here) */
				has |= 1u << r;
				*basic |= rates[i] & 0x80 ? 1u << r : 0;
			}
		}
	}
	return (has);
}

/*
 * What the access point says it can do, into the form the driver reads it in when it tells the
 * firmware about the peer (mac.c: ath12k_peer_assoc_prepare()): rates, the HT and VHT
 * capabilities, WMM. `elements` are the association response's, or the beacon's before that.
 */
static void
station_abilities(struct lx_radio *radio, const uint8_t *elements, unsigned length)
{
	struct ieee80211_supported_band *band = radio->wiphy->bands[radio->channel->def.chan->band];
	struct ieee80211_sta *sta = radio->sta;
	struct ieee80211_bss_conf *conf = &radio->vif->bss_conf;
	const uint8_t *e;
	uint32_t rates = 0, basic = 0;

	if ((e = lx_element(elements, length, 1)) != NULL) {
		rates |= rates_of(band, e + 2, e[1], &basic);
	}
	if ((e = lx_element(elements, length, 50)) != NULL) {
		rates |= rates_of(band, e + 2, e[1], &basic);
	}
	sta->deflink.supp_rates[band->band] = rates;
	conf->basic_rates = basic;
	sta->wme = conf->qos = lx_vendor_element(elements, length, wmm) != NULL;
	sta->deflink.bandwidth = radio->width == 160 ? IEEE80211_STA_RX_BW_160 : radio->width == 80 ? IEEE80211_STA_RX_BW_80 :
	    radio->width == 40 ? IEEE80211_STA_RX_BW_40 : IEEE80211_STA_RX_BW_20;
	sta->deflink.rx_nss = 1;
	sta->deflink.smps_mode = IEEE80211_SMPS_OFF;
	if ((e = lx_element(elements, length, 45)) != NULL && e[1] >= 26 && band->ht_cap.ht_supported) {	/* HT capabilities */
		struct ieee80211_sta_ht_cap *ht = &sta->deflink.ht_cap;

		ht->ht_supported = true;
		/* (without the bits for 40 MHz where the channel is 20 MHz wide) */
		ht->cap = (uint16_t)((e[2] | e[3] << 8) & (radio->width > 20 ? 0xffff : ~(IEEE80211_HT_CAP_SUP_WIDTH_20_40 |
		    IEEE80211_HT_CAP_SGI_40)));
		ht->ampdu_factor = e[4] & 3;
		ht->ampdu_density = e[4] >> 2 & 7;
		memcpy(&ht->mcs, e + 5, sizeof(ht->mcs));
		sta->deflink.rx_nss = ht->mcs.rx_mask[1] != 0 ? 2 : 1;
	}
	if ((e = lx_element(elements, length, 191)) != NULL && e[1] >= 12 && band->vht_cap.vht_supported) {	/* VHT capabilities */
		struct ieee80211_sta_vht_cap *vht = &sta->deflink.vht_cap;
		uint16_t ap_rx_map = (uint16_t)(e[6] | ((uint16_t)e[7] << 8));
		uint8_t own_mcs[2] = { 0, 0 };
		uint16_t own_rx_map;
		uint8_t vht_nss = 0;

		vht->vht_supported = true;
		vht->cap = e[2] | e[3] << 8 | e[4] << 16 | (uint32_t)e[5] << 24;
		memcpy(&vht->vht_mcs, e + 6, sizeof(vht->vht_mcs));
		memcpy(own_mcs, &band->vht_cap.vht_mcs, sizeof(own_mcs));
		own_rx_map = (uint16_t)(own_mcs[0] | ((uint16_t)own_mcs[1] << 8));
		for (unsigned s = 0; s < 8; s++) {
			if (((ap_rx_map >> (2u * s)) & 3u) != 3u && ((own_rx_map >> (2u * s)) & 3u) != 3u) {
				vht_nss = (uint8_t)(s + 1u);
			}
		}
		if (vht_nss > sta->deflink.rx_nss) {
			sta->deflink.rx_nss = vht_nss;
		}
	}
	lx_os_lock();
	radio->rx_nss = sta->deflink.rx_nss;
	lx_os_unlock();
	if ((e = lx_element(elements, length, 61)) != NULL && e[1] >= 22) {	/* HT operation: the protection in use */
		conf->ht_operation_mode = (uint16_t)(e[4] | e[5] << 8);
	}
	if ((e = lx_element(elements, length, 5)) != NULL && e[1] >= 2 && e[3] != 0) {	/* the TIM: every how many beacons */
		conf->dtim_period = e[3];
	}
}

/*
 * Our association request's elements, after the two fixed fields: the name, our rates, what
 * 802.11h asks of a station where the access point uses it, RSN (what we agree to of what it
 * offers: CCMP between the two, its cipher for the group, a passphrase's key), our HT and VHT
 * capabilities if it has them, and WMM. Returns their length.
 */
static unsigned
request_elements(struct lx_radio *radio, uint8_t *out, unsigned group_cipher)
{
	const struct lx_target *target = &radio->target;
	struct linuxkpi_ieee80211_channel *channel = radio->channel->def.chan;
	struct ieee80211_supported_band *band = radio->wiphy->bands[channel->band];
	uint8_t *at = out;
	int count = band->n_bitrates;

	*at++ = 0;
	*at++ = radio->want_length;
	memcpy(at, radio->want, radio->want_length);
	at += radio->want_length;
	*at++ = 1;
	*at++ = (uint8_t)(count < 8 ? count : 8);
	for (int r = 0; r < count; r++) {
		if (r == 8) {
			*at++ = 50;
			*at++ = (uint8_t)(count - 8);
		}
		*at++ = (uint8_t)(band->bitrates[r].bitrate / 5 | (radio->vif->bss_conf.basic_rates & 1u << r ? 0x80 : 0));
	}
	if (target->capability & 0x0100) {	/* spectrum management: the power we can send with, the channels we have */
		*at++ = 33;
		*at++ = 2;
		*at++ = 0;
		*at++ = (uint8_t)channel->max_power;
		*at++ = 36;
		*at++ = 2;
		*at++ = (uint8_t)lx_channel_of(channel->center_freq);
		*at++ = 1;
	}
	if (group_cipher != 0) {		/* (0: an open network, which is told nothing about protection) */
		const uint8_t *pmkid = radio->rsn_policy.akm == 8 && radio->sae.keys_derived ? radio->sae.pmkid : NULL;
		unsigned rsn_len = lx_rsn_build(radio->rsn, sizeof(radio->rsn), &radio->rsn_policy, pmkid);
		radio->wpa.rsn_length = rsn_len;
		memcpy(at, radio->rsn, rsn_len);
		at += rsn_len;
	}
	if (lx_element(target->elements, target->elements_length, 45) != NULL && band->ht_cap.ht_supported) {
		uint16_t cap = (uint16_t)(band->ht_cap.cap & (radio->width > 20 ? 0xffff : ~(IEEE80211_HT_CAP_SUP_WIDTH_20_40 |
		    IEEE80211_HT_CAP_SGI_40)));

		/* This station keeps its receive chains active. The hardware capability alone encodes static SMPS. */
		cap &= ~IEEE80211_HT_CAP_SM_PS;
		cap |= WLAN_HT_CAP_SM_PS_DISABLED << IEEE80211_HT_CAP_SM_PS_SHIFT;
		*at++ = 45;
		*at++ = 26;
		bzero(at, 26);
		at[0] = (uint8_t)cap;
		at[1] = (uint8_t)(cap >> 8);
		at[2] = (uint8_t)(band->ht_cap.ampdu_factor | band->ht_cap.ampdu_density << 2);
		memcpy(at + 3, &band->ht_cap.mcs, sizeof(band->ht_cap.mcs));
		at += 26;
	}
	if (lx_element(target->elements, target->elements_length, 191) != NULL && band->vht_cap.vht_supported) {
		uint32_t cap = band->vht_cap.cap;

		/* Never invite transmissions wider than the channel assigned to the firmware. */
		if (radio->width < 160) {
			cap &= ~(IEEE80211_VHT_CAP_SUPP_CHAN_WIDTH_MASK | IEEE80211_VHT_CAP_SHORT_GI_160 |
			    IEEE80211_VHT_CAP_EXT_NSS_BW_MASK);
		}
		*at++ = 191;
		*at++ = 12;
		at[0] = (uint8_t)cap;
		at[1] = (uint8_t)(cap >> 8);
		at[2] = (uint8_t)(cap >> 16);
		at[3] = (uint8_t)(cap >> 24);
		memcpy(at + 4, &band->vht_cap.vht_mcs, sizeof(band->vht_cap.vht_mcs));
		at += 12;
	}
	if (lx_vendor_element(target->elements, target->elements_length, wmm) != NULL) {
		memcpy(at, "\xdd\x07\x00\x50\xf2\x02\x00\x01\x00", 9);
		at += 9;
	}
	return ((unsigned)(at - out));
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

/* Prefer a joinable BSSID matching the requested security (Open / WPA2-PSK / WPA3-SAE). */
static bool
select_heard_target(struct lx_radio *radio, const struct annibale_sta_join *what, bool allow_fallback, bool *fallback_used)
{
	const struct lx_heard *best_exact = NULL, *best_join = NULL, *best_any = NULL;
	bool want_bssid = !is_zero_ether_addr(what->bssid);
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
		if (match && ok && (best_exact == NULL || n->signal > best_exact->signal)) best_exact = n;
		if (ok && (best_join == NULL || n->signal > best_join->signal)) best_join = n;
		if (match && (best_any == NULL || n->signal > best_any->signal)) best_any = n;
	}
	bool use_fallback = want_bssid && best_exact == NULL && best_join != NULL && (allow_fallback || best_any != NULL);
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

#ifndef WLAN_CIPHER_SUITE_TKIP
#define WLAN_CIPHER_SUITE_TKIP		0x000FAC02U
#endif

static struct ieee80211_key_conf *
key_set(struct lx_radio *radio, const uint8_t *key, unsigned key_len, unsigned index, bool pairwise, uint32_t cipher, int *error)
{
	struct ieee80211_key_conf *conf;

	if (cipher == WLAN_CIPHER_SUITE_TKIP && key_len != 32u) {
		*error = -EINVAL;
		return (NULL);
	}
	conf = kzalloc(sizeof(*conf) + key_len, GFP_KERNEL);
	if (conf == NULL) {
		*error = -ENOMEM;
		return (NULL);
	}
	conf->cipher = cipher;
	conf->keyidx = (uint8_t)index;
	conf->keylen = (uint8_t)key_len;
	conf->iv_len = cipher == WLAN_CIPHER_SUITE_AES_CMAC ? 0 : 8;
	conf->icv_len = cipher == WLAN_CIPHER_SUITE_TKIP ? 4 : 8;
	conf->flags = pairwise ? IEEE80211_KEY_FLAG_PAIRWISE : 0;
	conf->link_id = -1;
	if (cipher == WLAN_CIPHER_SUITE_TKIP) {
		/* IEEE 802.11 EAPOL-Key delivers TKIP GTK as [enc:16][AP-TX/STA-RX MIC:8][STA-TX/AP-RX MIC:8],
		 * whereas mac80211/ath12k expects TX MIC at +16 and RX MIC at +24. */
		memcpy(conf->key, key, 16);
		memcpy(conf->key + NL80211_TKIP_DATA_OFFSET_TX_MIC_KEY, key + 24, 8);
		memcpy(conf->key + NL80211_TKIP_DATA_OFFSET_RX_MIC_KEY, key + 16, 8);
	} else {
		memcpy(conf->key, key, key_len);
	}
	mutex_lock(&radio->wiphy->mtx);
	*error = radio->ops->set_key(&radio->hw, SET_KEY, radio->vif, pairwise ? radio->sta : NULL, conf);
	mutex_unlock(&radio->wiphy->mtx);
	if (*error != 0 && !(cipher == WLAN_CIPHER_SUITE_AES_CMAC && lx_sae_igtk_set_ok(*error))) {
		explicit_bzero(conf->key, conf->keylen);
		kfree(conf);
		return (NULL);
	}
	return (conf);
}

static void
key_drop(struct lx_radio *radio, struct ieee80211_key_conf **conf, bool pairwise)
{
	struct ieee80211_key_conf *old;

	lx_os_lock();
	old = *conf;
	*conf = NULL;
	if (pairwise && old != NULL) {
		while (radio->tx_inflight != 0) {
			lx_os_sleep(&radio->tx_inflight, 5 * 1000000ull);
		}
	}
	lx_os_unlock();
	if (old != NULL) {
		mutex_lock(&radio->wiphy->mtx);
		radio->ops->set_key(&radio->hw, DISABLE_KEY, radio->vif, pairwise ? radio->sta : NULL, old);
		mutex_unlock(&radio->wiphy->mtx);
		explicit_bzero(old->key, old->keylen);
		kfree(old);
	}
}

/* The access point has changed the group's key (it does every so often): the new one to the driver, the old one gone. */
static void
group_rekey(struct work_struct *work)
{
	struct lx_radio *radio = __containerof(work, struct lx_radio, group_work);
	struct ieee80211_key_conf *old = radio->group_key, *fresh;
	uint32_t gtk_cipher = (radio->rsn_policy.group_cipher == 2 || radio->wpa.group_length == 32) ?
	    WLAN_CIPHER_SUITE_TKIP : WLAN_CIPHER_SUITE_CCMP;
	unsigned gtk_len = gtk_cipher == WLAN_CIPHER_SUITE_TKIP ? 32u : 16u;
	int error = 0;

	radio->rekeys++;
	fresh = key_set(radio, radio->wpa.group, gtk_len, radio->wpa.group_index, false, gtk_cipher, &error);
	lx_tell("lx: the group's new key (number %u, %u bytes) is given to the driver: %d\n", radio->wpa.group_index,
	    radio->wpa.group_length, error);
	if (error == 0 && fresh != NULL) {
		radio->group_key = fresh;
		key_drop(radio, &old, false);
	}
	if (radio->wpa.have_igtk) {
		struct ieee80211_key_conf *old_igtk = radio->igtk_key, *fresh_igtk;
		fresh_igtk = key_set(radio, radio->wpa.igtk, 16u, radio->wpa.igtk_index, false, WLAN_CIPHER_SUITE_AES_CMAC, &error);
		if (lx_sae_igtk_set_ok(error) && fresh_igtk != NULL) {
			radio->igtk_key = fresh_igtk;
			key_drop(radio, &old_igtk, false);
		}
	}
}

/* One step of the station's state as the driver is told of it (mac80211: drv_sta_state()). */
static int
station_state(struct lx_radio *radio, enum ieee80211_sta_state from, enum ieee80211_sta_state to)
{
	int ret;

	mutex_lock(&radio->wiphy->mtx);
	ret = radio->ops->sta_state(&radio->hw, radio->vif, radio->sta, from, to);
	mutex_unlock(&radio->wiphy->mtx);
	return (ret);
}

/*
 * mac80211: ieee80211_bss_info_change_notify(). A driver with links (ath12k) has two calls in place of
 * bss_info_changed: what is of the interface as a whole, and what is of its one link, in that order.
 */
static void
bss_changed(struct lx_radio *radio, u64 what)
{
	/* ath12k reads vif->cfg.ps in link_info_changed, not vif_cfg_changed. */
	const u64 of_interface = BSS_CHANGED_ASSOC | BSS_CHANGED_IDLE | BSS_CHANGED_ARP_FILTER | BSS_CHANGED_SSID;

	mutex_lock(&radio->wiphy->mtx);
	if (radio->ops->bss_info_changed != NULL) {
		radio->ops->bss_info_changed(&radio->hw, radio->vif, &radio->vif->bss_conf, what);
	} else {
		if ((what & of_interface) != 0) {
			radio->ops->vif_cfg_changed(&radio->hw, radio->vif, what & of_interface);
		}
		if ((what & ~of_interface) != 0) {
			radio->ops->link_info_changed(&radio->hw, radio->vif, &radio->vif->bss_conf, what & ~of_interface);
		}
	}
	mutex_unlock(&radio->wiphy->mtx);
}

/*
 * Whether the station is to sleep between the access point's beacons. mac80211 turns it on by itself once the station is
 * associated, unless told not to (CONFIG_CFG80211_DEFAULT_PS, ieee80211_recalc_ps()), and so does the phone's own driver:
 * iOS only asks whether it is on. Off, the radio listens at full power all the time.
 */
static bool power_save = true;

static void
station_power_save(struct lx_radio *radio, bool on)
{
	if (radio->vif->cfg.ps != on) {
		radio->vif->cfg.ps = on;
		bss_changed(radio, BSS_CHANGED_PS);
	}
}

/* Everything a join has made, undone in mac80211's order; as far as it got. */
static void
station_leave(struct lx_radio *radio)
{
	struct ieee80211_hw *hw = &radio->hw;
	struct ieee80211_vif *vif = radio->vif;
	int state;
	bool send_deauth;

	/* Drop the net link first: annibale_net_link_state(false) drains in-flight net_output TX before peer teardown. */
	lx_os_lock();
	radio->leaving = true;
	radio->joined = false;
	lx_os_wakeup((const void *)&radio->joined);
	radio->eap_mode = radio->eap_pmk_ready = radio->eap_pmk_pending = radio->eap_userland_4way = false;
	radio->port_authorized = false;
	radio->pending_eapol_len = 0;
	radio->eap_eapol_head = radio->eap_eapol_count = 0;
	radio->direct_key_head = radio->direct_key_count = 0;
	radio->beacon_missed = radio->loss_pending = false;
	send_deauth = radio->sta != NULL && radio->reached >= IEEE80211_STA_AUTH;
	while (radio->eap_set_key_inflight != 0) {
		lx_os_sleep(&radio->eap_set_key_inflight, 5 * 1000000ull);
	}
	lx_os_unlock();
	lx_os_net_link(0);
	kfree(radio->awdl_proto);
	radio->awdl_proto = NULL;
	if (send_deauth) {
		if (radio->answer != ANSWER_GONE) {
			struct sk_buff *skb;
			uint8_t *frame;

			if ((skb = lx_frame_new(radio, 26, &frame)) != NULL) {	/* deauthentication, reason 3: we are leaving */
				frame = lx_management(radio, frame, 0xc0);
				frame[0] = 3;
				frame[1] = 0;
				lx_frame_send(radio, skb);
			}
		}
		lx_pause_ms(50);
	}
	cancel_work_sync(&radio->eap_pmk_work);
	cancel_work_sync(&radio->eap_keys_work);
	cancel_work_sync(&radio->eap_key_work);
	cancel_work_sync(&radio->group_work);
	cancel_work_sync(&radio->ba_work);
	lx_os_lock();
	state = radio->reached;
	radio->reached = IEEE80211_STA_NOTEXIST;
	lx_os_unlock();
	radio->ba_asked = 0;
	bzero(radio->ba, sizeof(radio->ba));		/* (the driver forgets the classes' queues with the station) */
	key_drop(radio, &radio->igtk_key, false);
	key_drop(radio, &radio->group_key, false);
	key_drop(radio, &radio->pairwise_key, true);
	explicit_bzero(radio->eap_pmk_staged, sizeof(radio->eap_pmk_staged));
	explicit_bzero(radio->pending_eapol, sizeof(radio->pending_eapol));
	explicit_bzero(radio->eap_eapol_queue, sizeof(radio->eap_eapol_queue));
	explicit_bzero(&radio->direct_key, sizeof(radio->direct_key));
	explicit_bzero(radio->direct_key_queue, sizeof(radio->direct_key_queue));
	explicit_bzero(&radio->wpa, sizeof(radio->wpa));
	explicit_bzero(&radio->sae, sizeof(radio->sae));
	for (; radio->sta != NULL && state > IEEE80211_STA_NOTEXIST; state--) {
		station_state(radio, state, state - 1);
	}
	if (vif != NULL && vif->cfg.assoc) {
		station_power_save(radio, false);
		vif->cfg.assoc = false;
		vif->cfg.aid = 0;
		bss_changed(radio, BSS_CHANGED_ASSOC);
	}
	if (radio->channel != NULL) {
		mutex_lock(&hw->wiphy->mtx);
		radio->ops->unassign_vif_chanctx(hw, vif, &vif->bss_conf, radio->channel);
		vif->bss_conf.chanctx_conf = NULL;
		radio->ops->remove_chanctx(hw, radio->channel);
		mutex_unlock(&hw->wiphy->mtx);
		kfree(radio->channel);
		radio->channel = NULL;
	}
	if (vif != NULL) {
		vif->bss_conf.bssid = no_network;
		bss_changed(radio, BSS_CHANGED_BSSID);
	}
	kfree(radio->sta_memory);
	radio->sta_memory = radio->sta = NULL;
	lx_os_lock();
	radio->rx_nss = 0;
	radio->reached = IEEE80211_STA_NOTEXIST;
	radio->leaving = false;
	lx_os_unlock();
}

#include "lx_join_8021x.inc"

static int
sae_tx_wait(void *ctx, const uint8_t *body, unsigned body_len, uint8_t *rx_buf, unsigned rx_cap, unsigned *rx_len_out)
{
	struct lx_radio *radio = ctx;
	bool confirm = body_len >= 4 && (body[2] | (body[3] << 8)) == LX_SAE_SEQ_CONFIRM;
	unsigned long long began = lx_os_nanoseconds();
	struct sk_buff *skb;
	uint8_t *frame;

	if ((skb = lx_frame_new(radio, 24u + body_len, &frame)) == NULL) return (-1);
	memcpy(lx_management(radio, frame, 0xb0), body, body_len);
	lx_frame_send(radio, skb);
	lx_os_lock();
	for (;;) {
		bool *rdy = confirm ? &radio->sae_confirm_ready : &radio->sae_commit_ready;
		if (*rdy) {
			unsigned len = confirm ? radio->sae_confirm_len : radio->sae_commit_len, copy = len < rx_cap ? len : rx_cap;
			memcpy(rx_buf, confirm ? radio->sae_confirm_buf : radio->sae_commit_buf, copy);
			*rx_len_out = copy; *rdy = false;
			lx_os_unlock();
			return (confirm ? 2 : 1);
		}
		if (radio->answer == ANSWER_GONE) { lx_os_unlock(); return (-1); }
		if (lx_os_nanoseconds() - began >= 700000000ull) { lx_os_unlock(); return (0); }
		lx_os_sleep(&radio->answer, 20000000ull);
	}
}

static int
sae_authenticate(struct lx_radio *radio, const struct annibale_sta_join *what)
{
	uint8_t entropy[64];
	int rc;

	if (what->passphrase_length == 0) return (EAUTH);
	lx_os_lock();
	radio->answer = ANSWER_NONE;
	radio->sae_commit_ready = radio->sae_confirm_ready = false;
	radio->sae_commit_len = radio->sae_confirm_len = radio->sae_commit_status = radio->sae_confirm_status = 0;
	lx_os_unlock();
	get_random_bytes(entropy, sizeof(entropy));
	rc = lx_sae_run_exchange(&radio->sae, radio->vif->addr, radio->target.address,
	    what->ssid, what->ssid_length, what->passphrase, what->passphrase_length,
	    radio->rsn_policy.use_h2e, entropy, sae_tx_wait, radio);
	explicit_bzero(entropy, sizeof(entropy));
	if (rc != 0) {
		lx_tell("lx: SAE auth failed (rc=%d c=%u f=%u h2e=%u)\n", rc, radio->sae_commit_status, radio->sae_confirm_status, radio->rsn_policy.use_h2e);
		return (rc > 0 ? ETIMEDOUT : EAUTH);
	}
	memcpy(radio->wpa.pmk, radio->sae.pmk, 32);
	lx_tell("lx: SAE auth ok (group 19 %s, PMK fp %04x)\n", radio->sae.h2e ? "H2E" : "H&P", lx_wpa_fingerprint(radio->wpa.pmk));
	return (0);
}

/*
 * Join the network of that name with that passphrase, or the open one of that name, in the order mac80211 goes through
 * (net/mac80211/mlme.c of Linux: ieee80211_mgd_auth(), ieee80211_mgd_assoc(), and what the
 * supplicant does after them): the access point found by a scan that asks for the network; the
 * channel taken; the access point made a station the driver knows; authentication; association;
 * the handshake; the keys. 0 when frames can pass, or an errno with the reason said. A network
 * that was joined before is left first. The access point is the one a scan has heard best --
 * the last scan, if that heard the network, or one made now.
 */
static int
station_join(struct lx_radio *radio, const struct annibale_sta_join *what)
{
	const uint8_t *name = what->ssid;
	unsigned name_length = what->ssid_length;
	struct ieee80211_hw *hw = &radio->hw;
	struct ieee80211_vif *vif;
	struct linuxkpi_ieee80211_channel *channel;
	struct lx_target *target = &radio->target;
	struct sk_buff *skb;
	uint8_t *frame;
	const char *obstacle;
	unsigned long long began;
	unsigned group_cipher = 0, length;
	bool open = what->security == ANNIBALE_STA_OPEN, eap = what->security == ANNIBALE_STA_8021X;
	bool joinable = false, bssid_fallback = false;
	int ret, error = 0, answer = ANSWER_NONE;

	if (name_length == 0 || name_length > sizeof(radio->want)) {
		return (EINVAL);
	}
	if (what->security != ANNIBALE_STA_WPA2_PSK && what->security != ANNIBALE_STA_WPA3_SAE && !open && !eap) {
		lx_tell("lx: unsupported security mode %d asked for\n", what->security);
		return (ENOTSUP);
	}
	if (radio->sta != NULL && radio->joined && (!radio->eap_mode || radio->port_authorized) &&
	    radio->want_length == name_length && memcmp(radio->want, name, name_length) == 0 &&
	    (is_zero_ether_addr(what->bssid) || memcmp(what->bssid, radio->target.address, ETH_ALEN) == 0)) {
		lx_tell("lx: already joined to the requested network; keeping active connection\n");
		lx_os_net_link(1);
		return (0);
	}
	if (radio->sta != NULL) {
		station_leave(radio);
		lx_tell("lx: the network joined before is left\n");
	}
	INIT_WORK(&radio->group_work, group_rekey);
	INIT_WORK(&radio->ba_work, ba_handle);
	INIT_WORK(&radio->eap_pmk_work, eap_pmk_work_fn);
	INIT_WORK(&radio->eap_keys_work, eap_keys_work_fn);
	INIT_WORK(&radio->eap_key_work, eap_key_work_fn);
	radio->ba_asked = 0;
	bzero(radio->ba, sizeof(radio->ba));
	memcpy(radio->want, name, name_length);
	radio->want_length = (uint8_t)name_length;
	bzero(target, sizeof(*target));
	bzero(&radio->rsn_policy, sizeof(radio->rsn_policy));
	if ((ret = lx_station_up(radio)) != 0) {
		return (ret);
	}
	vif = radio->vif;
	lx_os_lock();
	joinable = select_heard_target(radio, what, false, &bssid_fallback);
	lx_os_unlock();
	for (unsigned attempt = 0; attempt < 3 && !joinable; attempt++) {
		lx_scan(radio, name, name_length, false, NULL);
		lx_os_lock();
		joinable = select_heard_target(radio, what, true, &bssid_fallback);
		lx_os_unlock();
		if (target->found && !joinable)
			break;
	}
	if (!target->found) {
		lx_tell("lx: THE NETWORK THAT IS WANTED WAS NOT HEARD (a name of %u bytes), in three scans\n", name_length);
		return (ENOENT);
	}
	if (bssid_fallback) {
		lx_tell("lx: requested BSSID was not joinable; falling back to joinable sibling BSSID on %u MHz\n",
		    target->frequency);
	}
	channel = target_channel(hw->wiphy, target->frequency, target->elements, target->elements_length);
	obstacle = lx_rsn_select(target->elements, target->elements_length, target->capability, what->security, &radio->rsn_policy);
	group_cipher = radio->rsn_policy.group_cipher;
	lx_tell("lx: target ch %u (%u MHz) %d dBm cap %#x HT=%u VHT=%u WMM=%u akm=%u pmf=%u h2e=%u: %s%s\n",
	    channel != NULL ? lx_channel_of(channel->center_freq) : 0, channel != NULL ? channel->center_freq : 0,
	    target->signal, target->capability, lx_element(target->elements, target->elements_length, 45) != NULL,
	    lx_element(target->elements, target->elements_length, 191) != NULL,
	    lx_vendor_element(target->elements, target->elements_length, wmm) != NULL,
	    radio->rsn_policy.akm, radio->rsn_policy.use_pmf, radio->rsn_policy.use_h2e,
	    obstacle != NULL ? "CANNOT JOIN: " : "joinable", obstacle == NULL ? "" : obstacle);
	if (obstacle != NULL || channel == NULL || (channel->flags & IEEE80211_CHAN_DISABLED)) {
		return (ENOTSUP);
	}

	/* the key of the name and the passphrase, and what the handshake needs besides */
	began = lx_os_nanoseconds();
	bzero(&radio->wpa, sizeof(radio->wpa));
	bzero(&radio->sae, sizeof(radio->sae));
	if (open || eap || radio->rsn_policy.akm == 8) {
		/* (open: no key; 802.1X: PMK/keys from eapolclient; SAE: PMK derived during Commit/Confirm below) */
	} else if (what->passphrase_length != 0) {
		lx_wpa_pmk(what->passphrase, what->passphrase_length, name, name_length, radio->wpa.pmk);
	} else {
		memcpy(radio->wpa.pmk, what->pmk, sizeof(radio->wpa.pmk));
	}
	memcpy(radio->wpa.own, vif->addr, ETH_ALEN);
	memcpy(radio->wpa.peer, target->address, ETH_ALEN);
	get_random_bytes(radio->wpa.own_nonce, sizeof(radio->wpa.own_nonce));
	radio->wpa.rsn = radio->rsn;
	radio->wpa.rsn_length = open ? 0 : lx_rsn_build(radio->rsn, sizeof(radio->rsn), &radio->rsn_policy, NULL);
	radio->handshake = LX_WPA_NOTHING;
	radio->eapol = 0;
	lx_os_lock();
	radio->eap_mode = eap;
	radio->eap_pmk_ready = radio->eap_pmk_pending = radio->eap_userland_4way = false;
	radio->port_authorized = false;
	radio->pending_eapol_len = 0;
	radio->eap_eapol_head = radio->eap_eapol_count = 0;
	radio->direct_key_head = radio->direct_key_count = 0;
	lx_os_unlock();
	if (!open && !eap && radio->rsn_policy.akm != 8) {
		printf("lx: the key of the name (%u bytes) and the passphrase (%u bytes; 0: the key itself was given) is there: "
		    "%llu ms; its fingerprint %04x\n", name_length, what->passphrase_length, (lx_os_nanoseconds() - began) /
		    1000000ull, lx_wpa_fingerprint(radio->wpa.pmk));
	}

	/* the access point's address, and its channel, 20 MHz wide */
	vif->bss_conf.bssid = target->address;
	vif->bss_conf.beacon_int = target->interval;
	vif->bss_conf.assoc_capability = target->capability;
	vif->bss_conf.dtim_period = 1;
	vif->bss_conf.use_short_slot = (target->capability & 0x0400) != 0 || channel->band != NL80211_BAND_2GHZ;
	vif->bss_conf.use_short_preamble = (target->capability & 0x0020) != 0;
	memcpy(vif->cfg.ap_addr, target->address, ETH_ALEN);
	memcpy(vif->cfg.ssid, name, name_length);
	vif->cfg.ssid_len = name_length;
	bss_changed(radio, BSS_CHANGED_BSSID);
	radio->channel = kzalloc(sizeof(*radio->channel) + hw->chanctx_data_size + 64, GFP_KERNEL);
	radio->sta_memory = kzalloc(64 + sizeof(*radio->sta) + hw->sta_data_size, GFP_KERNEL);
	if (radio->channel == NULL || radio->sta_memory == NULL) {
		error = ENOMEM;
		goto out;
	}
	station_width(radio, channel, &radio->channel->def);
	radio->channel->min_def = radio->channel->def;
	radio->channel->rx_chains_static = radio->channel->rx_chains_dynamic = 2;
	vif->bss_conf.chanreq.oper = radio->channel->def;
	mutex_lock(&hw->wiphy->mtx);
	ret = radio->ops->add_chanctx(hw, radio->channel);
	if (ret == 0) {
		vif->bss_conf.chanctx_conf = radio->channel;
		ret = radio->ops->assign_vif_chanctx(hw, vif, &vif->bss_conf, radio->channel);
	}
	mutex_unlock(&hw->wiphy->mtx);
	lx_tell("lx: the channel is taken, %u MHz wide around %u MHz: %d\n", radio->width, radio->channel->def.center_freq1, ret);
	if (ret != 0) {
		error = -ret;
		goto out;
	}

	/* the access point as a station of the driver's: the firmware learns of it, and the radio goes to its channel */
	radio->signal = target->signal;
	radio->weakest = 0;
	radio->beacons = 0;
	radio->sta = (struct ieee80211_sta *)roundup2((uintptr_t)radio->sta_memory, 64);
	memcpy(radio->sta->addr, target->address, ETH_ALEN);
	memcpy(radio->sta->deflink.addr, target->address, ETH_ALEN);
	radio->sta->deflink.sta = radio->sta;
	radio->sta->link[0] = &radio->sta->deflink;
	station_abilities(radio, target->elements, target->elements_length);
	ret = station_state(radio, IEEE80211_STA_NOTEXIST, IEEE80211_STA_NONE);
	printf("lx: the access point is made known to the driver: %d\n", ret);
	if (ret != 0) {
		kfree(radio->sta_memory);
		radio->sta_memory = radio->sta = NULL;
		error = -ret;
		goto out;
	}
	radio->reached = IEEE80211_STA_NONE;

	/* authentication: WPA3-SAE Dragonfly (alg=3) or Open System (alg=0) */
	if (radio->rsn_policy.akm == 8) {
		if ((error = sae_authenticate(radio, what)) != 0 || (ret = station_state(radio, IEEE80211_STA_NONE, IEEE80211_STA_AUTH)) != 0) {
			if (error == 0) error = -ret;
			goto out;
		}
	} else {
		for (unsigned attempt = 0; attempt < 3 && answer == ANSWER_NONE; attempt++) {
			radio->answer = ANSWER_NONE;
			if ((skb = lx_frame_new(radio, 30, &frame)) == NULL) break;
			frame = lx_management(radio, frame, 0xb0);
			memcpy(frame, "\x00\x00\x01\x00\x00\x00", 6);
			lx_frame_send(radio, skb);
			answer = answer_wait(radio, 500);
		}
		lx_tell("lx: AUTHENTICATION: %s (status %u)\n", answer == ANSWER_AUTHENTICATED ? "the access point accepts" :
		    answer == ANSWER_NONE ? "NO ANSWER from the access point to three requests" : "THE ACCESS POINT REFUSES", radio->answer_status);
		if (answer != ANSWER_AUTHENTICATED || (ret = station_state(radio, IEEE80211_STA_NONE, IEEE80211_STA_AUTH)) != 0) {
			error = answer == ANSWER_NONE ? ETIMEDOUT : ECONNREFUSED;
			goto out;
		}
	}
	radio->reached = IEEE80211_STA_AUTH;

	/* association: what we can do, and that we want its protection */
	answer = ANSWER_NONE;
	for (unsigned attempt = 0; attempt < 3 && answer == ANSWER_NONE; attempt++) {
		radio->answer = ANSWER_NONE;
		if ((skb = lx_frame_new(radio, 28 + 300, &frame)) == NULL) break;
		frame = lx_management(radio, frame, 0x00);
		/* capabilities: an infrastructure network, protected, and of the access point's own what a station repeats */
		frame[0] = (uint8_t)(0x01 | (open ? 0 : 0x10) | (target->capability & 0x20));
		frame[1] = (uint8_t)((target->capability & 0x0500) >> 8);
		frame[2] = (uint8_t)hw->conf.listen_interval;
		frame[3] = (uint8_t)(hw->conf.listen_interval >> 8);
		length = request_elements(radio, frame + 4, group_cipher);
		skb_trim(skb, 28 + length);
		lx_frame_send(radio, skb);
		answer = answer_wait(radio, 500);
	}
	lx_tell("lx: ASSOCIATION: %s (status %u); we are its station number %u; its answer has %u bytes of elements\n", answer ==
	    ANSWER_ASSOCIATED ? "THE ACCESS POINT ACCEPTS" : answer == ANSWER_NONE ? "NO ANSWER from the access point to three "
	    "requests" : "THE ACCESS POINT REFUSES", radio->answer_status, radio->aid, radio->answer_length);
	if (answer != ANSWER_ASSOCIATED) { error = answer == ANSWER_NONE ? ETIMEDOUT : ECONNREFUSED; goto out; }
	station_abilities(radio, radio->answer_elements, radio->answer_length);
	radio->sta->aid = radio->aid;
	radio->sta->mfp = radio->rsn_policy.use_pmf;
	if ((ret = station_state(radio, IEEE80211_STA_AUTH, IEEE80211_STA_ASSOC)) != 0) { error = -ret; goto out; }
	radio->reached = IEEE80211_STA_ASSOC;
	vif->cfg.assoc = true;
	vif->cfg.aid = radio->aid;
	bss_changed(radio, BSS_CHANGED_ASSOC | BSS_CHANGED_BEACON_INT | BSS_CHANGED_ERP_SLOT | BSS_CHANGED_ERP_PREAMBLE | BSS_CHANGED_QOS);
	const uint8_t *wmm_e;
	if ((wmm_e = lx_vendor_element(radio->answer_elements, radio->answer_length, wmm)) != NULL && wmm_e[1] >= 24 && wmm_e[6] == 1) {
		mutex_lock(&hw->wiphy->mtx);
		for (unsigned i = 0; i < 4; i++) {
			const uint8_t *record = wmm_e + 10 + 4 * i;
			static const uint8_t classes[4] = { IEEE80211_AC_BE, IEEE80211_AC_BK, IEEE80211_AC_VI, IEEE80211_AC_VO };
			struct ieee80211_tx_queue_params params = { .aifs = record[0] & 0x0f, .cw_min = (uint16_t)((1u << (record[1] & 0x0f)) - 1),
			    .cw_max = (uint16_t)((1u << (record[1] >> 4)) - 1), .txop = (uint16_t)(record[2] | record[3] << 8), .acm = record[0] >> 4 & 1 };
			radio->ops->conf_tx(hw, vif, 0, classes[record[0] >> 5 & 3], &params);
		}
		mutex_unlock(&hw->wiphy->mtx);
	}
	printf("lx: the driver is told of the association (rates %#x, HT %s, VHT %s, %u streams)\n",
	    radio->sta->deflink.supp_rates[channel->band], radio->sta->deflink.ht_cap.ht_supported ? "yes" : "no",
	    radio->sta->deflink.vht_cap.vht_supported ? "yes" : "no", radio->sta->deflink.rx_nss);
	if (open) goto authorized;
	if (eap) {
		lx_os_lock();
		if (radio->answer == ANSWER_GONE) {
			lx_os_unlock();
			error = ECONNRESET;
			goto out;
		}
		radio->sent = radio->sent_lost = radio->received = radio->received_group = radio->rekeys = 0;
		radio->joined_at = lx_os_nanoseconds();
		radio->port_authorized = false;
		radio->joined = true;
		lx_os_unlock();
		lx_os_net_link(1);
		lx_tell("lx: 802.1X ASSOCIATED (akm=%u pmf=%u grp=%u): port unauthorized, EAPOL pass-through active\n",
		    radio->rsn_policy.akm, radio->rsn_policy.use_pmf, radio->rsn_policy.group_cipher);
		return (0);
	}
	lx_pause_ms(25);	/* (for the firmware's peer and transmit queue configuration to settle before EAPOL M2) */
	lx_os_lock();
	if (radio->pending_eapol_len != 0) {
		uint8_t pending[sizeof(radio->pending_eapol)];
		unsigned pending_len = radio->pending_eapol_len;
		memcpy(pending, radio->pending_eapol, pending_len);
		radio->pending_eapol_len = 0;
		lx_os_unlock();
		lx_handshake_message(radio, pending, pending_len);
	} else {
		lx_os_unlock();
	}
	/* the handshake: the access point begins it; its messages come in as frames and are answered where they come in */
	began = lx_os_nanoseconds();
	lx_os_lock();
	while (radio->handshake != LX_WPA_KEYS && radio->handshake != LX_WPA_BAD && radio->answer != ANSWER_GONE &&
	    lx_os_nanoseconds() - began < (radio->handshake == LX_WPA_NOTHING ? 6000000000ull : 8000000000ull)) {
		lx_os_sleep(&radio->handshake, 20 * 1000000ull);
	}
	lx_os_unlock();
	if (radio->handshake != LX_WPA_KEYS) {
		lx_tell("lx: THE HANDSHAKE DID NOT COME THROUGH in %llu ms: %s%s (%u of its messages came)\n", (lx_os_nanoseconds() - began) /
		    1000000ull, radio->answer == ANSWER_GONE ? "the access point has shown us the door (a wrong passphrase gives this)" :
		    radio->handshake == LX_WPA_BAD ? "a message was not good: " : radio->handshake == LX_WPA_ANSWER ? "our message 2 was "
		    "not answered (a wrong passphrase gives this)" : "the access point did not begin it", radio->handshake == LX_WPA_BAD ?
		    radio->handshake_why : "", radio->eapol);
		error = EAUTH; goto out;
	}
	lx_pause_ms(30);			/* (for message 4 to have left unciphered, before there is a key to cipher with) */
	radio->pairwise_key = key_set(radio, radio->wpa.pairwise, 16u, 0, true, WLAN_CIPHER_SUITE_CCMP, &ret);
	if (ret == 0) {
		uint32_t gtk_cipher = (radio->rsn_policy.group_cipher == 2 || radio->wpa.group_length == 32) ?
		    WLAN_CIPHER_SUITE_TKIP : WLAN_CIPHER_SUITE_CCMP;
		unsigned gtk_len = gtk_cipher == WLAN_CIPHER_SUITE_TKIP ? 32u : 16u;
		radio->group_key = key_set(radio, radio->wpa.group, gtk_len, radio->wpa.group_index, false, gtk_cipher, &ret);
	}
	if (ret == 0 && radio->wpa.have_igtk) {
		radio->igtk_key = key_set(radio, radio->wpa.igtk, 16u, radio->wpa.igtk_index, false, WLAN_CIPHER_SUITE_AES_CMAC, &ret);
		if (lx_sae_igtk_set_ok(ret)) ret = 0;		/* ath12k returns +1 for host-SW BIP-CMAC-128 */
	}
	lx_tell("lx: KEYS SET %llu ms after assoc: GTK idx=%u (%uB) IGTK=%u(idx=%u): %d\n",
	    (lx_os_nanoseconds() - began) / 1000000ull, radio->wpa.group_index, radio->wpa.group_length,
	    radio->wpa.have_igtk, radio->wpa.igtk_index, ret);
	if (ret != 0) { error = ret < 0 ? -ret : EIO; goto out; }
authorized:
	if ((ret = station_state(radio, IEEE80211_STA_ASSOC, IEEE80211_STA_AUTHORIZED)) != 0) { error = -ret; goto out; }
	radio->reached = IEEE80211_STA_AUTHORIZED;
	lx_os_lock();
	if (radio->answer == ANSWER_GONE) {
		lx_os_unlock();
		error = ECONNRESET;
		goto out;
	}
	radio->sent = radio->sent_lost = radio->received = radio->received_group = radio->rekeys = 0;
	radio->joined_at = lx_os_nanoseconds();
	radio->joined = true;
	lx_os_unlock();
	station_power_save(radio, power_save);
	lx_os_net_link(1);
	lx_tell("lx: THE NETWORK IS JOINED: frames can pass; the access point is heard at %d dBm on its channel (the scan said %d), "
	    "%u of its beacons so far\n", radio->signal, target->signal, radio->beacons);
	return (0);
out:
	station_leave(radio);
	return (error);
}

/* ---- for the rest of the layer ---------------------------------------------------------------------------- */

/* Join the network the kernel was given the name and passphrase of. 0 when frames can pass, or an errno. */
int
lx_station_join(void)
{
	static struct annibale_sta_join what;
	struct lx_radio *radio = the_radio;
	unsigned name_length = sizeof(what.ssid), passphrase_length = sizeof(what.passphrase);
	int error;

	if (radio == NULL || !radio->registered) {
		lx_tell("lx: no radio is registered: nothing to join with\n");
		return (ENXIO);
	}
	bzero(&what, sizeof(what));
	if (!lx_os_network(what.ssid, &name_length, what.passphrase, &passphrase_length)) {
		return (ENOENT);
	}
	what.ssid_length = (uint8_t)name_length;
	what.passphrase_length = (uint8_t)passphrase_length;
	what.security = ANNIBALE_STA_WPA2_PSK;
	lx_os_net_attach(radio->wiphy->perm_addr);
	error = station_join(radio, &what);
	explicit_bzero(&what, sizeof(what));
	return (error);
}

/* What has passed since the network was joined. */
void
lx_station_say(void)
{
	struct lx_radio *radio = the_radio;

	if (radio != NULL) {
		lx_tell("lx: the network is %s, %llu s after it was joined: %u frames sent (%u could not be), %u received for us and "
		    "%u sent to everybody; %u messages of the handshake, the group's key changed %u times; block ack: %u classes "
		    "taken, %u refused; the access point last heard at %d dBm, at its weakest %d, %u of its beacons since the join\n",
		    radio->joined ? "joined" : "NOT joined", radio->joined_at != 0 ? (lx_os_nanoseconds() - radio->joined_at) /
		    1000000000ull : 0, radio->sent, radio->sent_lost, radio->received, radio->received_group, radio->eapol,
		    radio->rekeys, radio->ba_sessions, radio->ba_refused, radio->signal, radio->weakest, radio->beacons);
	}
}

/* Leave the network, if one is joined, and take the interface down. */
void
lx_station_leave(void)
{
	struct lx_radio *radio = the_radio;

	if (radio == NULL || radio->vif == NULL) {
		return;
	}
	lx_station_say();
	if (radio->sta != NULL) {
		station_leave(radio);
		lx_tell("lx: the network is left\n");
	}
	lx_station_down(radio);
}

/* An Ethernet frame from the kernel for the network. 0, or an errno. */
int
lx_station_send(const unsigned char *frame, unsigned long length)
{
	struct lx_radio *radio = the_radio;

	if (radio == NULL || !lx_tx_ready(&radio->joined)) {
		return (ENETDOWN);
	}
	if (radio->eap_mode && !radio->port_authorized) {
		if (length < 14 || frame[12] != 0x88 || frame[13] != 0x8e) {
			return (EACCES);
		}
		if (length >= 16 && frame[15] == 3) {
			lx_os_lock();
			radio->eap_userland_4way = true;
			radio->pending_eapol_len = 0;
			radio->eap_eapol_head = radio->eap_eapol_count = 0;
			explicit_bzero(radio->pending_eapol, sizeof(radio->pending_eapol));
			explicit_bzero(radio->eap_eapol_queue, sizeof(radio->eap_eapol_queue));
			lx_os_unlock();
		}
	}
	return (lx_ethernet_send(radio, frame, (unsigned)length) ? 0 : ENOBUFS);
}

/* ---- the station boundary: what the kernel asks through sys/annibale_sta.h --------------------------------- */

static int
boundary_power(bool on)
{
	struct lx_radio *radio = the_radio;

	if (radio == NULL || !radio->registered) {
		return (ENXIO);
	}
	if (on) {
		return (lx_station_up(radio));
	}
	if (radio->sta != NULL) {
		station_leave(radio);
		lx_tell("lx: the network is left\n");
	}
	lx_station_down(radio);
	return (0);
}

static int
boundary_scan(const struct annibale_sta_scan *what)
{
	static unsigned said;
	struct lx_radio *radio = the_radio;
	unsigned long long began;
	int error;

	if (radio == NULL || !radio->registered) {
		return (ENXIO);
	}
	if ((error = lx_station_up(radio)) != 0) {
		return (error);
	}
	began = lx_os_nanoseconds();
	error = lx_scan(radio, what->ssid, what->ssid_length <= sizeof(what->ssid) ? what->ssid_length : 0, what->passive, what);
	if (said < 24) {			/* (the first few are told: whoever asks goes on asking as long as the system runs) */
		said++;
		lx_tell("lx: a scan for the kernel: %u channels named (0: all), %s, %u ms on each (0: the radio's own): %d; %u access "
		    "points heard, %u frames, in %llu ms\n", what->frequency_count, what->passive ? "listening" : "asking",
		    what->dwell_ms, error, radio->heard_count, radio->frames, (lx_os_nanoseconds() - began) / 1000000ull);
	}
	return (error);
}

static void
boundary_heard(void (*each)(const struct annibale_sta_bss *, void *), void *context)
{
	static struct annibale_sta_bss bss;	/* (one thread calls this) */
	struct lx_radio *radio = the_radio;

	for (unsigned i = 0; radio != NULL && i < radio->heard_count; i++) {
		const struct lx_heard *network = &radio->heard[i];

		lx_os_lock();
		bzero(&bss, sizeof(bss));
		memcpy(bss.bssid, network->sender, ETH_ALEN);
		memcpy(bss.ssid, network->name, network->name_length);
		bss.ssid_length = network->name_length;
		/* (a beacon can be heard on the channel next to its own: where it says it is counts) */
		bss.frequency = network->says_channel != 0 ? (uint16_t)linuxkpi_ieee80211_channel_to_frequency(network->says_channel,
		    network->frequency < 4000 ? NL80211_BAND_2GHZ : NL80211_BAND_5GHZ) : network->frequency;
		bss.rssi = network->signal;
		bss.beacon_interval = network->interval;
		bss.capability = network->capability;
		bss.age_ms = (uint32_t)((lx_os_nanoseconds() - network->last) / 1000000ull);
		bss.elements_length = network->elements_length;
		memcpy(bss.elements, network->elements, network->elements_length);
		lx_os_unlock();
		bss.noise = lx_ath12k_noise_dbm(&radio->hw, bss.frequency);
		each(&bss, context);
	}
}

static int
boundary_join(const struct annibale_sta_join *what)
{
	struct lx_radio *radio = the_radio;
	int error;

	if (radio == NULL || !radio->registered) {
		return (ENXIO);
	}
	radio->joining = true;
	error = station_join(radio, what);
	if (error != 0 && what->security == ANNIBALE_STA_WPA3_SAE && radio->rsn_policy.akm == 8 && radio->rsn_policy.has_psk) {
		struct annibale_sta_join fb = *what;
		fb.security = ANNIBALE_STA_WPA2_PSK;
		lx_tell("lx: SAE failed (%d) on WPA2/WPA3 transition AP; falling back to WPA2-PSK\n", error);
		error = station_join(radio, &fb);
		explicit_bzero(&fb, sizeof(fb));
	} else if (error == EAUTH && radio->handshake != LX_WPA_BAD && radio->answer != ANSWER_GONE) {
		lx_tell("lx: retrying handshake once after initial association timeout\n");
		error = station_join(radio, what);
	}
	lx_os_lock();
	if (!radio->loss_pending) {
		radio->last_error = error;
	}
	radio->joining = false;
	lx_os_unlock();
	return (error);
}

/* A leave, power-off or replacement join can have consumed the lost peer already. */
static bool
boundary_finish_loss(void)
{
	struct lx_radio *radio = the_radio;

	lx_os_lock();
	bool pending = radio != NULL && radio->loss_pending;
	lx_os_unlock();
	if (pending) {
		station_leave(radio);
	}
	return (pending);
}

static int
boundary_leave(void)
{
	struct lx_radio *radio = the_radio;

	if (radio != NULL && radio->sta != NULL) {
		lx_station_say();
		station_leave(radio);
		radio->last_error = 0;
		lx_tell("lx: the network is left\n");
	}
	return (0);
}

/* (on any thread: nothing here but reading) */
static void
boundary_state(struct annibale_sta_state *state)
{
	struct lx_radio *radio = the_radio;

	bzero(state, sizeof(*state));
	if (radio == NULL || radio->vif == NULL) {
		return;
	}
	lx_os_lock();
	state->phase = radio->joined ? ANNIBALE_STA_JOINED : radio->joining ? ANNIBALE_STA_JOINING : radio->scan == 1 ?
	    ANNIBALE_STA_SCANNING : ANNIBALE_STA_IDLE;
	state->last_error = radio->last_error;
	if ((radio->joined || radio->joining) && radio->target.found) {
		memcpy(state->bss.bssid, radio->target.address, ETH_ALEN);
		memcpy(state->bss.ssid, radio->want, radio->want_length);
		state->bss.ssid_length = radio->want_length;
		state->open = radio->wpa.rsn_length == 0;
		state->sae = radio->rsn_policy.akm == 8;
		state->eap = radio->eap_mode;
		state->akm = radio->rsn_policy.akm;
		state->rsn_length = (uint16_t)(radio->wpa.rsn_length <= sizeof(state->rsn) ? radio->wpa.rsn_length : 0);
		if (state->rsn_length != 0) {
			memcpy(state->rsn, radio->rsn, state->rsn_length);
		}
		state->rx_nss = radio->rx_nss;
		state->bss.frequency = radio->channel != NULL && radio->channel->def.chan != NULL ?
		    radio->channel->def.chan->center_freq : radio->target.frequency;
		state->bss.rssi = radio->joined ? radio->signal : radio->target.signal;
		state->bss.beacon_interval = radio->target.interval;
		state->bss.capability = radio->target.capability;
		state->bss.elements_length = (uint16_t)radio->target.elements_length;
		memcpy(state->bss.elements, radio->target.elements, radio->target.elements_length);
	}
	lx_os_unlock();
	if (state->bss.frequency) {
		state->bss.noise = lx_ath12k_noise_dbm(&radio->hw, state->bss.frequency);
		if (state->phase == ANNIBALE_STA_JOINED) {
			state->tx_mbps = lx_ath12k_tx_rate_mbps(&radio->hw, state->bss.frequency, state->bss.bssid);
		}
	}
}

static unsigned
boundary_channels(struct annibale_sta_channel *channels, unsigned most)
{
	struct lx_radio *radio = the_radio;
	unsigned count = 0;

	for (unsigned band = 0; radio != NULL && band < NUM_NL80211_BANDS; band++) {
		const struct ieee80211_supported_band *has = lx_band_supported(band) ? radio->wiphy->bands[band] : NULL;

		for (int i = 0; has != NULL && i < has->n_channels && count < most; i++) {
			if (!(has->channels[i].flags & IEEE80211_CHAN_DISABLED)) {
				channels[count].frequency = (uint16_t)has->channels[i].center_freq;
				channels[count++].flags = (uint16_t)((has->channels[i].flags & IEEE80211_CHAN_NO_IR ? ANNIBALE_STA_CHANNEL_PASSIVE :
				    0) | (has->channels[i].flags & IEEE80211_CHAN_RADAR ? ANNIBALE_STA_CHANNEL_RADAR : 0));
			}
		}
	}
	return (count);
}

static int
boundary_powersave(bool on)
{
	struct lx_radio *radio = the_radio;

	if (radio == NULL || radio->vif == NULL) {
		return (ENXIO);
	}
	power_save = on;
	if (radio->joined && (!radio->eap_mode || radio->port_authorized)) {
		station_power_save(radio, on);
	}
	return (0);
}

static struct annibale_sta_ops boundary = {
	.power = boundary_power,
	.scan = boundary_scan,
	.heard = boundary_heard,
	.join = boundary_join,
	.leave = boundary_leave,
	.finish_loss = boundary_finish_loss,
	.state = boundary_state,
	.channels = boundary_channels,
	.powersave = boundary_powersave,
	.awdl_listen = lx_awdl_listen,
	.set_key = boundary_set_key,
};

/*
 * The radio is the kernel's to ask from now on: an interface is brought up on it, and the
 * kernel is given the calls above. 0, or an errno.
 */
int
lx_station_offer(void)
{
	struct lx_radio *radio = the_radio;
	int error;

	if (radio == NULL || !radio->registered) {
		lx_tell("lx: no radio is registered: there is no station to offer\n");
		return (ENXIO);
	}
	lx_os_net_attach(radio->wiphy->perm_addr);
	if ((error = lx_station_up(radio)) != 0) {
		return (error);
	}
	memcpy(boundary.address, radio->wiphy->perm_addr, ETH_ALEN);
	lx_os_station(&boundary);
	return (0);
}

/* ... and no longer: returns when no call of the kernel's is under way. */
void
lx_station_withdraw(void)
{
	lx_os_station(NULL);
}
