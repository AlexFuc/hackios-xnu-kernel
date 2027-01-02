/*
 * Beacon/probe reception, scan completion summary, and software A-MSDU
 * subframe extraction for lx_80211.c.
 */

static void ethernet_frame_received(struct lx_radio *radio, const uint8_t *data, unsigned len, bool csum_ok);

/* Called under lx_os_lock. WMI still labels some beacons with the AP
 * frequency while the radio is tuned away for an AWDL dwell. */
static void
station_signal(struct lx_radio *radio, const struct ieee80211_rx_status *rx)
{
	if (!radio->awdl_offchannel && rx->freq == radio->target.frequency &&
	    !(rx->flag & (RX_FLAG_NO_SIGNAL_VAL | RX_FLAG_FAILED_FCS_CRC))) {
		radio->signal = rx->signal;
		radio->weakest = min(radio->signal, radio->weakest);
	}
}

/*
 * A beacon or an answer to a probe (IEEE 802.11-2020, 9.3.3): after the 24 bytes every
 * management frame begins with -- the sender's network is the third address -- a time stamp, the
 * beacon interval, the capabilities, and then elements, of which the name (0), the channel the
 * sender says it is on (3) and whether it announces RSN (48) are taken. Of the network that is
 * wanted, the access point heard best is kept whole.
 */
static void
heard(struct lx_radio *radio, const uint8_t *frame, unsigned length, const struct ieee80211_rx_status *rx)
{
	struct lx_heard *network = NULL;
	unsigned frequency = rx->freq;
	int signal = rx->signal;
	const uint8_t *elements = frame + 36, *name = lx_element(elements, length - 36, 0);

	lx_os_lock();
	/* Ignore a delayed loss callback if the associated AP resumed beaconing. */
	if (radio->beacon_missed && frame[0] == 0x80 && !(rx->flag & RX_FLAG_FAILED_FCS_CRC) &&
	    memcmp(radio->target.address, frame + 16, ETH_ALEN) == 0) {
		radio->beacon_missed = false;
	}
	if (name != NULL && radio->want_length != 0 && name[1] == radio->want_length &&
	    memcmp(name + 2, radio->want, radio->want_length) == 0 && (!radio->target.found || signal > radio->target.signal) &&
	    length - 36 <= ELEMENTS_MOST && radio->sta == NULL) {
		radio->target.found = true;
		memcpy(radio->target.address, frame + 16, ETH_ALEN);
		radio->target.frequency = (uint16_t)frequency;
		radio->target.interval = (uint16_t)(frame[32] | frame[33] << 8);
		radio->target.capability = (uint16_t)(frame[34] | frame[35] << 8);
		radio->target.signal = (int8_t)signal;
		radio->target.elements_length = length - 36;
		memcpy(radio->target.elements, elements, length - 36);
	}
	for (unsigned i = 0; i < radio->heard_count && network == NULL; i++) {
		if (memcmp(radio->heard[i].sender, frame + 16, ETH_ALEN) == 0) {
			network = &radio->heard[i];
		}
	}
	if (network == NULL) {
		if (radio->heard_count == HEARD_MOST) {
			radio->heard_lost++;
			lx_os_unlock();
			return;
		}
		network = &radio->heard[radio->heard_count++];
		bzero(network, sizeof(*network));
		memcpy(network->sender, frame + 16, ETH_ALEN);
		network->signal = -128;
	}
	network->times++;
	network->last = lx_os_nanoseconds();
	network->interval = (uint16_t)(frame[32] | frame[33] << 8);
	network->capability = (uint16_t)(frame[34] | frame[35] << 8);
	if (length - 36 <= ELEMENTS_MOST) {
		network->elements_length = (uint16_t)(length - 36);
		memcpy(network->elements, elements, length - 36);
	}
	if (radio->sta != NULL && memcmp(radio->target.address, frame + 16, ETH_ALEN) == 0) {
		station_signal(radio, rx);
		radio->beacons++;
	}
	if (signal > network->signal) {
		network->signal = (int8_t)signal;
		network->frequency = (uint16_t)frequency;
	}
	if (name != NULL && name[1] <= sizeof(network->name) && (name[1] != 0 || network->name_length == 0)) {
		network->name_length = name[1];
		memcpy(network->name, name + 2, name[1]);
	}
	if (lx_element(elements, length - 36, 3) != NULL && lx_element(elements, length - 36, 3)[1] == 1) {
		network->says_channel = lx_element(elements, length - 36, 3)[2];
	}
	network->protected = lx_element(elements, length - 36, 48) != NULL;
	lx_os_unlock();
}

/* The driver's word that the scan it was asked for is over. */
void
linuxkpi_ieee80211_scan_completed(struct ieee80211_hw *hw, struct cfg80211_scan_info *info)
{
	struct lx_radio *radio = lx_radio_of(hw);

	lx_os_lock();
	radio->scan = info != NULL && info->aborted ? 3 : 2;
	lx_os_wakeup(&radio->scan);
	lx_os_unlock();
}

/*
 * What was heard, the strongest first. Names and addresses of other people's networks: for the log of the run only.
 * Boot-arg wifi_quiet=1 keeps only the summary line: wifid scans every few seconds, and the list of every network
 * at each scan pushes everything else out of the kernel's log in about a minute.
 */
static void
say_heard(struct lx_radio *radio)
{
	bool quiet = lx_os_option("wifi_quiet") != 0;
	unsigned on_channel[200] = { 0 }, low = 0, high = 0, open = 0, nameless = 0;
	int strongest = -128, weakest = 127;
	char line[400] = "";
	bool said[HEARD_MOST] = { false };

	for (unsigned n = 0; n < radio->heard_count; n++) {
		const struct lx_heard *network = NULL;
		char name[33];
		unsigned which = 0, channel;
		bool wanted;

		for (unsigned i = 0; i < radio->heard_count; i++) {
			if (!said[i] && (network == NULL || radio->heard[i].signal > network->signal)) {
				network = &radio->heard[i];
				which = i;
			}
		}
		said[which] = true;
		for (unsigned i = 0; i < network->name_length; i++) {
			name[i] = network->name[i] >= 0x20 && network->name[i] < 0x7f ? (char)network->name[i] : '?';
		}
		name[network->name_length] = 0;
		channel = lx_channel_of(network->frequency);
		if (channel < nitems(on_channel)) {
			on_channel[channel]++;
		}
		*(network->frequency < 4000 ? &low : &high) += 1;
		open += !(network->capability & 0x10);
		nameless += network->name_length == 0 || network->name[0] == 0;
		strongest = network->signal > strongest ? network->signal : strongest;
		weakest = network->signal < weakest ? network->signal : weakest;
		/* (the network that is wanted is the user's own: its name is not said even here) */
		wanted = radio->want_length != 0 && network->name_length == radio->want_length &&
		    memcmp(network->name, radio->want, radio->want_length) == 0;
		if (quiet) {
			continue;
		}
		printf("lx: heard: channel %3u (%u MHz) %4d dBm  %02x:%02x:%02x:%02x:%02x:%02x  %s, %u times  \"%s\"\n", channel,
		    network->frequency, network->signal, network->sender[0], network->sender[1], network->sender[2], network->sender[3],
		    network->sender[4], network->sender[5], !(network->capability & 0x10) ? "open" : network->protected ? "RSN" :
		    "protected", network->times, wanted ? "(the network that is wanted)" : name);
	}
	for (unsigned channel = 0; channel < nitems(on_channel); channel++) {
		if (on_channel[channel] != 0) {
			snprintf(line + strlen(line), sizeof(line) - strlen(line), " %u on %u,", on_channel[channel], channel);
		}
	}
	printf("lx: THE SCAN HEARD %u NETWORKS (access points): %u at 2.4 GHz, %u at 5 GHz; by channel:%s the strongest at %d dBm, "
	    "the weakest at %d; %u open, %u without a name; %u frames in all, %u of them neither beacon nor answer to a probe%s\n",
	    radio->heard_count, low, high, line, radio->heard_count ? strongest : 0, radio->heard_count ? weakest : 0, open, nameless,
	    radio->frames, radio->others, radio->heard_lost ? "; MORE WERE HEARD THAN THERE WAS ROOM FOR" : "");
}

/*
 * Unpack an unsplit 802.11 QoS A-MSDU (QoS Control bit 7, IEEE 802.11-2020 9.3.2.2.2).
 * Returns true when the MPDU carries A-MSDU Present (consuming it even if a malformed or
 * CVE-2020-24588 spoofed subframe is rejected), false for ordinary single-MSDU frames.
 */
static __attribute__((__noinline__)) bool
lx_rx_amsdu_deliver(struct lx_radio *radio, const uint8_t *f, unsigned len, bool cipher_header_gone)
{
	static const uint8_t rfc1042_hdr[ETH_ALEN] = { 0xaa, 0xaa, 0x03, 0x00, 0x00, 0x00 };
	uint8_t eth[1514];
	unsigned control, qos_off, at, delivered = 0;

	if (len < 26) {
		return (false);
	}
	control = (unsigned)f[0] | ((unsigned)f[1] << 8);
	if ((control & 0x008cu) != 0x0088u) {
		return (false);
	}
	qos_off = 24u + ((control & 0x0300u) == 0x0300u ? 6u : 0u);
	if (len < qos_off + 2u || (f[qos_off] & 0x80u) == 0) {
		return (false);
	}
	at = qos_off + 2u;
	at += (control & 0x8080u) == 0x8080u ? 4u : 0u;
	at += ((control & 0x4000u) && !cipher_header_gone) ? 8u : 0u;
	while (at < len) {
		const uint8_t *llc;
		unsigned sub_len, etype, eth_len, step, pad;

		if (len - at < 14u + 8u) {
			delivered = 0;
			break;
		}
		sub_len = ((unsigned)f[at + 12] << 8) | f[at + 13];
		if (sub_len < 8u || sub_len > len - at - 14u ||
		    memcmp(f + at, rfc1042_hdr, ETH_ALEN) == 0) {
			delivered = 0;
			break;
		}
		llc = f + at + 14u;
		etype = ((unsigned)llc[6] << 8) | llc[7];
		if (llc[0] == 0xaau && llc[1] == 0xaau && llc[2] == 0x03u &&
		    llc[3] == 0x00u && llc[4] == 0x00u && etype >= 0x0600u &&
		    (llc[5] == 0xf8u || (llc[5] == 0x00u && etype != 0x80f3u && etype != 0x8137u))) {
			eth_len = 14u + (sub_len - 8u);
			if (eth_len <= sizeof(eth)) {
				memcpy(eth, f + at, 2u * ETH_ALEN);
				memcpy(eth + 12u, llc + 6u, sub_len - 6u);
				ethernet_frame_received(radio, eth, eth_len, false);
				delivered++;
			}
		}
		step = 14u + sub_len;
		pad = (4u - (step & 3u)) & 3u;
		at += (at + step + pad <= len) ? (step + pad) : step;
	}
	if (delivered == 0) {
		radio->others++;
	}
	return (true);
}
