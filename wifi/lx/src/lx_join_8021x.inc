/*
 * 802.1X / WPA2-Enterprise & WPA3-Enterprise async key installation & EAPOL replay.
 * Included by lx_join.c right after station_leave() to keep lx_join.c strictly < 1200 lines.
 */

#ifndef WLAN_CIPHER_SUITE_TKIP
#define WLAN_CIPHER_SUITE_TKIP		0x000FAC02U
#endif

enum {
	LX_EAP_CIPHER_NONE	= 0,
	LX_EAP_CIPHER_TKIP	= 3,
	LX_EAP_CIPHER_AES_CCM	= 5,
	LX_EAP_CIPHER_PMK	= 6,
	LX_EAP_CIPHER_PMKSA	= 7,
	LX_EAP_CIPHER_BIP	= 8,
};

#define LX_EAP_KEY_FLAG_UNICAST		0x01u
#define LX_EAP_KEY_FLAG_MULTICAST	0x02u

static void
eap_key_free_failed(struct ieee80211_key_conf *conf)
{
	if (conf != NULL) {
		explicit_bzero(conf->key, conf->keylen);
		kfree(conf);
	}
}

static bool
eap_session_active(struct lx_radio *radio)
{
	bool active;

	lx_os_lock();
	active = radio->sta != NULL && radio->joined && radio->eap_mode;
	lx_os_unlock();
	return (active);
}

static void
eap_key_drop_slot(struct lx_radio *radio, struct ieee80211_key_conf **slot, bool pairwise)
{
	struct ieee80211_key_conf *old;

	lx_os_lock();
	old = *slot;
	*slot = NULL;
	if (pairwise && old != NULL) {
		while (radio->tx_inflight != 0) {
			lx_os_sleep(&radio->tx_inflight, 5 * 1000000ull);
		}
	}
	lx_os_unlock();
	if (old != NULL) {
		key_drop(radio, &old, pairwise);
	}
}

static bool
eap_key_install(struct lx_radio *radio, struct ieee80211_key_conf **slot, const uint8_t *key,
    unsigned key_len, unsigned index, bool pairwise, uint32_t cipher, int *ret_out)
{
	struct ieee80211_key_conf *old = *slot, *new_key;
	int ret = 0;
	bool ok;

	if (old != NULL && old->keyidx == index) {
		eap_key_drop_slot(radio, slot, pairwise);
		old = NULL;
	}
	new_key = key_set(radio, key, key_len, index, pairwise, cipher, &ret);
	ok = (cipher == WLAN_CIPHER_SUITE_AES_CMAC) ? lx_sae_igtk_set_ok(ret) : (ret == 0);
	if (ok) {
		lx_os_lock();
		*slot = new_key;
		if (pairwise && old != NULL) {
			while (radio->tx_inflight != 0) {
				lx_os_sleep(&radio->tx_inflight, 5 * 1000000ull);
			}
		}
		lx_os_unlock();
		if (old != NULL) {
			key_drop(radio, &old, pairwise);
		}
		ret = 0;
	} else {
		eap_key_free_failed(new_key);
	}
	*ret_out = ret;
	return (ok);
}

static int
eap_authorize_port(struct lx_radio *radio, const char *how)
{
	int ret = 0;
	bool authorized = false;

	if (!eap_session_active(radio)) {
		return (-ENXIO);
	}
	if (radio->reached == IEEE80211_STA_ASSOC) {
		ret = station_state(radio, IEEE80211_STA_ASSOC, IEEE80211_STA_AUTHORIZED);
		if (ret != 0) {
			lx_tell("lx: 802.1X sta_state(ASSOC->AUTHORIZED) failed: %d\n", ret);
			return (ret);
		}
		lx_os_lock();
		radio->reached = IEEE80211_STA_AUTHORIZED;
		lx_os_unlock();
	}
	lx_os_lock();
	if (radio->joined && radio->eap_mode && !radio->port_authorized) {
		radio->port_authorized = true;
		authorized = true;
	}
	lx_os_unlock();
	if (authorized) {
		station_power_save(radio, power_save);
		lx_tell("lx: 802.1X port AUTHORIZED (%s)\n", how);
	}
	return (0);
}

static void
eap_pmk_work_fn(struct work_struct *work)
{
	struct lx_radio *radio = __containerof(work, struct lx_radio, eap_pmk_work);
	uint8_t frame[sizeof(radio->pending_eapol)];
	uint8_t new_pmk[32];

	for (;;) {
		bool apply_pmk = false, replayed = false;
		unsigned frame_len = 0;

		lx_os_lock();
		if (radio->sta == NULL || !radio->joined || !radio->eap_mode || radio->eap_userland_4way) {
			radio->eap_pmk_pending = false;
			radio->pending_eapol_len = 0;
			radio->eap_eapol_head = radio->eap_eapol_count = 0;
			explicit_bzero(radio->eap_pmk_staged, sizeof(radio->eap_pmk_staged));
			explicit_bzero(radio->pending_eapol, sizeof(radio->pending_eapol));
			explicit_bzero(radio->eap_eapol_queue, sizeof(radio->eap_eapol_queue));
			lx_os_unlock();
			break;
		}
		if (radio->eap_pmk_pending) {
			memcpy(new_pmk, radio->eap_pmk_staged, sizeof(new_pmk));
			explicit_bzero(radio->eap_pmk_staged, sizeof(radio->eap_pmk_staged));
			radio->eap_pmk_pending = false;
			apply_pmk = true;
		}
		if (radio->eap_pmk_ready) {
			if (radio->pending_eapol_len != 0) {
				frame_len = radio->pending_eapol_len;
				if (frame_len > sizeof(frame)) {
					frame_len = sizeof(frame);
				}
				memcpy(frame, radio->pending_eapol, frame_len);
				radio->pending_eapol_len = 0;
				explicit_bzero(radio->pending_eapol, sizeof(radio->pending_eapol));
				replayed = true;
			} else if (radio->eap_eapol_count != 0) {
				unsigned idx = radio->eap_eapol_head;
				frame_len = radio->eap_eapol_len[idx];
				if (frame_len > sizeof(frame)) {
					frame_len = sizeof(frame);
				}
				memcpy(frame, radio->eap_eapol_queue[idx], frame_len);
				explicit_bzero(radio->eap_eapol_queue[idx], sizeof(radio->eap_eapol_queue[idx]));
				radio->eap_eapol_len[idx] = 0;
				radio->eap_eapol_head = (idx + 1u) % nitems(radio->eap_eapol_queue);
				radio->eap_eapol_count--;
			}
		}
		lx_os_unlock();
		if (!apply_pmk && frame_len == 0) {
			break;
		}
		if (apply_pmk) {
			memcpy(radio->wpa.pmk, new_pmk, sizeof(new_pmk));
			explicit_bzero(new_pmk, sizeof(new_pmk));
			radio->wpa.have_keys = 0;
			radio->wpa.replay_known = 0;
		}
		if (frame_len != 0) {
			if (replayed) {
				lx_tell("lx: 802.1X replaying buffered EAPOL-Key (%uB) with PMK\n", frame_len);
			}
			lx_handshake_message(radio, frame, frame_len);
		}
		explicit_bzero(frame, sizeof(frame));
	}
	explicit_bzero(new_pmk, sizeof(new_pmk));
	explicit_bzero(frame, sizeof(frame));
}

static void
eap_keys_work_fn(struct work_struct *work)
{
	struct lx_radio *radio = __containerof(work, struct lx_radio, eap_keys_work);
	uint32_t gtk_cipher;
	unsigned gtk_len;
	int ret = 0;

	lx_pause_ms(30);	/* wait for EAPOL-Key M4 to transmit unciphered */
	if (!eap_session_active(radio)) {
		return;
	}
	gtk_cipher = (radio->rsn_policy.group_cipher == 2 || radio->wpa.group_length == 32) ?
	    WLAN_CIPHER_SUITE_TKIP : WLAN_CIPHER_SUITE_CCMP;
	gtk_len = gtk_cipher == WLAN_CIPHER_SUITE_TKIP ? 32u : 16u;

	if (eap_key_install(radio, &radio->pairwise_key, radio->wpa.pairwise, 16u, 0, true,
	    WLAN_CIPHER_SUITE_CCMP, &ret)) {
		(void)eap_key_install(radio, &radio->group_key, radio->wpa.group, gtk_len,
		    radio->wpa.group_index, false, gtk_cipher, &ret);
	}
	if (ret == 0 && radio->wpa.have_igtk) {
		(void)eap_key_install(radio, &radio->igtk_key, radio->wpa.igtk, 16u,
		    radio->wpa.igtk_index, false, WLAN_CIPHER_SUITE_AES_CMAC, &ret);
	}
	lx_tell("lx: 802.1X keys set: GTK idx=%u (%uB) IGTK=%u(idx=%u): %d\n",
	    radio->wpa.group_index, radio->wpa.group_length, radio->wpa.have_igtk, radio->wpa.igtk_index, ret);
	if (ret == 0) {
		(void)eap_authorize_port(radio, "PMK 4-way");
	}
}

static void
eap_key_work_fn(struct work_struct *work)
{
	struct lx_radio *radio = __containerof(work, struct lx_radio, eap_key_work);

	for (;;) {
		struct annibale_sta_key k;
		bool have = false;

		lx_os_lock();
		if (radio->direct_key_count != 0) {
			k = radio->direct_key_queue[radio->direct_key_head];
			explicit_bzero(&radio->direct_key_queue[radio->direct_key_head], sizeof(k));
			radio->direct_key_head = (radio->direct_key_head + 1u) % nitems(radio->direct_key_queue);
			radio->direct_key_count--;
			radio->direct_key = k;
			have = true;
		}
		lx_os_unlock();
		if (!have) {
			break;
		}
		if (!eap_session_active(radio)) {
			explicit_bzero(&k, sizeof(k));
			explicit_bzero(&radio->direct_key, sizeof(radio->direct_key));
			continue;
		}
		if (k.cipher == LX_EAP_CIPHER_NONE || k.length == 0) {
			if ((k.flags & LX_EAP_KEY_FLAG_UNICAST) != 0 ||
			    ((k.flags & LX_EAP_KEY_FLAG_MULTICAST) == 0 && k.index == 0)) {
				eap_key_drop_slot(radio, &radio->pairwise_key, true);
			} else if (k.index == 4u || k.index == 5u) {
				eap_key_drop_slot(radio, &radio->igtk_key, false);
			} else {
				eap_key_drop_slot(radio, &radio->group_key, false);
			}
		} else {
			bool is_igtk = k.cipher == LX_EAP_CIPHER_BIP || k.index == 4u || k.index == 5u;
			bool pairwise = !is_igtk && ((k.flags & LX_EAP_KEY_FLAG_UNICAST) != 0 ||
			    ((k.flags & LX_EAP_KEY_FLAG_MULTICAST) == 0 && k.index == 0));
			uint32_t cipher = is_igtk ? WLAN_CIPHER_SUITE_AES_CMAC :
			    k.cipher == LX_EAP_CIPHER_TKIP ? WLAN_CIPHER_SUITE_TKIP : WLAN_CIPHER_SUITE_CCMP;
			unsigned key_len = cipher == WLAN_CIPHER_SUITE_TKIP ? 32u : 16u;
			struct ieee80211_key_conf **slot = is_igtk ? &radio->igtk_key :
			    pairwise ? &radio->pairwise_key : &radio->group_key;
			int ret = 0;

			if (pairwise && !radio->port_authorized) {
				lx_pause_ms(20);
				if (!eap_session_active(radio)) {
					explicit_bzero(&k, sizeof(k));
					explicit_bzero(&radio->direct_key, sizeof(radio->direct_key));
					continue;
				}
			}
			if (eap_key_install(radio, slot, k.key, key_len, k.index, pairwise, cipher, &ret)) {
				lx_tell("lx: 802.1X direct key set (%s cipher=%u idx=%u len=%u): %d\n",
				    is_igtk ? "IGTK" : pairwise ? "PTK" : "GTK", k.cipher, k.index, key_len, ret);
			} else {
				lx_tell("lx: 802.1X direct key failed (%s cipher=%u idx=%u): %d\n",
				    is_igtk ? "IGTK" : pairwise ? "PTK" : "GTK", k.cipher, k.index, ret);
			}
			if (!radio->port_authorized && radio->pairwise_key != NULL && radio->group_key != NULL) {
				(void)eap_authorize_port(radio, "direct keys");
			}
		}
		explicit_bzero(&k, sizeof(k));
		explicit_bzero(&radio->direct_key, sizeof(radio->direct_key));
	}
}

static int
boundary_set_key(const struct annibale_sta_key *key)
{
	struct lx_radio *radio = the_radio;
	bool is_clear, is_pmk;

	if (key == NULL || key->length > sizeof(key->key) || key->index > 5u) {
		return (EINVAL);
	}
	is_clear = key->cipher == LX_EAP_CIPHER_NONE || key->length == 0;
	is_pmk = key->cipher == LX_EAP_CIPHER_PMK || key->cipher == LX_EAP_CIPHER_PMKSA;
	if (is_pmk) {
		if (key->length < 32u) {
			return (EINVAL);
		}
	} else if (is_clear) {
		/* fall through to queue key clear */
	} else if (key->cipher == LX_EAP_CIPHER_AES_CCM || key->cipher == LX_EAP_CIPHER_BIP) {
		if (key->length < 16u) {
			return (EINVAL);
		}
	} else if (key->cipher == LX_EAP_CIPHER_TKIP) {
		if (key->length < 32u) {
			return (EINVAL);
		}
	} else {
		return (EOPNOTSUPP);
	}
	if (radio == NULL) {
		return (is_clear ? 0 : ENXIO);
	}
	if (is_pmk) {
		unsigned fp;

		lx_os_lock();
		if (!radio->joined || !radio->eap_mode) {
			lx_os_unlock();
			return (ENXIO);
		}
		memcpy(radio->eap_pmk_staged, key->key, 32u);
		radio->eap_pmk_pending = true;
		radio->eap_pmk_ready = true;
		radio->eap_set_key_inflight++;
		fp = lx_wpa_fingerprint(radio->eap_pmk_staged);
		lx_os_unlock();
		lx_tell("lx: 802.1X PMK installed (cipher=%u %uB fp=%04x)\n", key->cipher, key->length, fp);
		queue_work(radio->work, &radio->eap_pmk_work);
		lx_os_lock();
		if (--radio->eap_set_key_inflight == 0) {
			lx_os_wakeup(&radio->eap_set_key_inflight);
		}
		lx_os_unlock();
		return (0);
	}
	lx_os_lock();
	if (!radio->joined || !radio->eap_mode) {
		lx_os_unlock();
		return (is_clear ? 0 : ENXIO);
	}
	if (radio->direct_key_count >= nitems(radio->direct_key_queue)) {
		lx_os_unlock();
		return (EBUSY);
	}
	radio->direct_key_queue[(radio->direct_key_head + radio->direct_key_count) % nitems(radio->direct_key_queue)] = *key;
	radio->direct_key_count++;
	if (!is_clear) {
		radio->eap_userland_4way = true;
		radio->pending_eapol_len = 0;
		radio->eap_eapol_head = radio->eap_eapol_count = 0;
		explicit_bzero(radio->pending_eapol, sizeof(radio->pending_eapol));
		explicit_bzero(radio->eap_eapol_queue, sizeof(radio->eap_eapol_queue));
	}
	radio->eap_set_key_inflight++;
	lx_os_unlock();
	queue_work(radio->work, &radio->eap_key_work);
	lx_os_lock();
	if (--radio->eap_set_key_inflight == 0) {
		lx_os_wakeup(&radio->eap_set_key_inflight);
	}
	lx_os_unlock();
	return (0);
}
