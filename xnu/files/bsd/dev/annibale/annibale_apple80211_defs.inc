/*
 * Apple80211 ioctl names and request/scan/associate wire layouts (iOS 16.5/26).
 * Included by annibale_apple80211.c.
 */

/* (as far as they have come by: the names help reading the log) */
static const char *
type_name(int32_t type)
{
	static const struct {
		int32_t type;
		const char *name;
	} names[] = {
		{ 1, "SSID" }, { 2, "AUTH_TYPE" }, { 3, "CIPHER_KEY" }, { 4, "CHANNEL" }, { 5, "POWERSAVE" }, { 6, "PROTMODE" },
		{ 7, "TXPOWER" }, { 8, "RATE" }, { 9, "BSSID" }, { 10, "SCAN_REQ" }, { 11, "SCAN_RESULT" }, { 12, "CARD_CAPABILITIES" },
		{ 13, "STATE" }, { 14, "PHY_MODE" }, { 15, "OP_MODE" }, { 16, "RSSI" }, { 17, "NOISE" }, { 18, "INT_MIT" }, { 19, "POWER" },
		{ 20, "ASSOCIATE" }, { 21, "ASSOCIATE_RESULT" }, { 22, "DISASSOCIATE" }, { 23, "STATUS_DEV_NAME" }, { 24, "IBSS_MODE" },
		{ 25, "HOST_AP_MODE" }, { 26, "AP_MODE" }, { 27, "SUPPORTED_CHANNELS" }, { 28, "LOCALE" }, { 29, "DEAUTH" },
		{ 30, "COUNTERMEASURES" }, { 32, "RATE_SET" }, { 42, "STATION_LIST" }, { 43, "DRIVER_VERSION" },
		{ 44, "HARDWARE_VERSION" }, { 46, "RSN_IE" }, { 47, "BACKGROUND_SCAN" }, { 48, "AP_IE_LIST" }, { 49, "STATS" },
		{ 50, "ASSOCIATION_STATUS" }, { 51, "COUNTRY_CODE" }, { 54, "RADIO_INFO" }, { 57, "MCS" }, { 66, "MCS_INDEX_SET" },
		{ 70, "WOW_ENABLED" }, { 79, "STA_STATS" }, { 80, "ROAM_THRESH" }, { 85, "IE" }, { 86, "SCAN_REQ_MULTIPLE" },
		{ 87, "BTCOEX_MODE" }, { 90, "SCANCACHE_CLEAR" }, { 94, "VIRTUAL_IF_CREATE" }, { 95, "VIRTUAL_IF_DELETE" },
		{ 96, "VIRTUAL_IF_ROLE" }, { 97, "VIRTUAL_IF_PARENT" }, { 103, "CURRENT_NETWORK" }, { 106, "RSSI_BOUNDS" },
		{ 107, "ROAM" }, { 115, "POWER_DEBUG_INFO" }, { 117, "AWDL_SYNC_ENABLED" }, { 120, "AWDL_PEER_SERVICE_REQUEST" },
		{ 134, "AWDL_SYNC_STATE" }, { 164, "AWDL_PEER_TRAFFIC_REGISTRATION" },
		{ 207, "CHANNELS_INFO" }, { 254, "HW_SUPPORTED_CHANNELS" }, { 353, "NSS" }, { 365, "DISPLAY_STATE" },
		{ 383, "SET_PROPERTY" }, { 387, "COLOCATED_NETWORK_SCOPE_ID" }, { 389, "USERSPACE_P2P_OPTIONS" },
		{ 415, "POST_PRESENCE_DONE" }, { 423, "COUNTRY_BAND_SUPPORT" }, { 450, "GATEWAY_ADDRESS" },
		{ 470, "DHCP_RENEWAL_DATA" }, { 471, "MOVING_NETWORK" }, { 473, "MIMO_CONFIG" }, { 481, "HEARTBEAT" },
		{ 482, "INTERFACE_SETTING" }, { 483, "EXTERNAL_POWER_STATE" }, { 485, "APP_STATE" }, { 511, "TRIGGER_DISCONNECT" },
		{ 512, "INFRA_ENUMERATED" }, { 531, "ROAM_PARAMS" }, { 552, "DEVICE_TYPE_IN_DHCP_ALLOW" },
		{ 560, "PROTOCOL_CLEANUP_COMPLETE" }, { 563, "CONNECTION_ID" }, { 564, "EVENT_FILTER" }, { 566, "HAS_BATTERY" },
		{ 571, "DEVICE_ORIENTATION" }, { 572, "ACCESSORY_STATE" }, { 582, "REAL_TIME_3PARTY_APP" },
	};

	for (unsigned i = 0; i < sizeof(names) / sizeof(names[0]); i++) {
		if (names[i].type == type) {
			return names[i].name;
		}
	}
	return "?";
}

/* ---- the layouts ------------------------------------------------------------------------------------------ */

#define CHANNEL_20MHZ           0x2u
#define CHANNEL_40MHZ           0x4u
#define CHANNEL_2GHZ            0x8u
#define CHANNEL_5GHZ            0x10u
#define CHANNEL_ACTIVE          0x80u           /* the radio may send there */
#define CHANNEL_DFS             0x100u
#define CHANNEL_80MHZ           0x400u
#define CHANNEL_160MHZ          0x800u

struct apple80211_channel {
	uint32_t version, channel, flags;
};

/* SUPPORTED_CHANNELS (27) and HW_SUPPORTED_CHANNELS (254): 4824 bytes */
struct apple80211_channels {
	uint32_t version, count;
	struct apple80211_channel channels[401];
	uint32_t unused;
};

/* CHANNELS_INFO (207): 10016 bytes; of each channel a byte in each of several rows, and a word of flags */
struct apple80211_channels_info {
	uint8_t unknown_0[12];
	uint16_t count;
	uint8_t unknown_1[800];
	uint8_t number[400], indoor[400], dfs[400], passive[400], wide_40[400], wide_80[400];
	uint8_t unknown_2[1602];
	uint32_t flags[400];
	uint8_t unknown_3[3600];
} __attribute__((packed));

/* SCAN_REQ (10): 5456 bytes. iOS 26 sends 5528 whose first 0x1548 are these (fields added at 0x1310 and from 0x154c on) */
struct apple80211_scan_request {
	uint32_t version, bss_type;
	uint8_t bssid[6], unused_0[2];
	uint32_t ssid_length;
	uint8_t ssid[32];
	uint32_t scan_type;                     /* 1: asking, 2: listening only */
	uint32_t phy_mode;
	uint16_t dwell_ms, unused_1;
	uint32_t rest_ms;
	uint32_t channel_count;
	struct apple80211_channel channels[400];
	uint64_t flags;
	uint32_t unused_2;
	uint32_t name_count;                    /* networks asked for by name, each in 56 bytes */
	uint8_t names[10][56];
	uint32_t short_ssid, unused_3;
};

#define SCAN_TYPE_CACHED        3u

/*
 * SCAN_REQ_MULTIPLE (86): 5352 bytes (0x14e8 in iOS 26):
 * 0x008: ssid_count (0..10), 0x00c: 10 x 40 B {version, ssid_len, ssid[32]},
 * 0x200: scan_type, 0x208: dwell_ms, 0x210: channel_count, 0x214: channels[400].
 */
#define SCAN_MULT_SSID_COUNT    0x008u
#define SCAN_MULT_SSIDS         0x00cu
#define SCAN_MULT_SSID_ENTRY    40u
#define SCAN_MULT_SSID_MAX      10u
#define SCAN_MULT_SCAN_TYPE     0x200u
#define SCAN_MULT_DWELL_MS      0x208u
#define SCAN_MULT_CHAN_COUNT    0x210u
#define SCAN_MULT_CHANNELS      0x214u
#define SCAN_MULT_MIN_LEN       0x214u
#define SCAN_MULT_MAX_LEN       0x14e8u

static inline uint32_t
scan_rd32(const uint8_t *p)
{
	uint32_t v;

	memcpy(&v, p, sizeof(v));
	return v;
}

static inline uint16_t
scan_rd16(const uint8_t *p)
{
	uint16_t v;

	memcpy(&v, p, sizeof(v));
	return v;
}

static inline int
scan_parse_multiple(const uint8_t *raw, struct annibale_sta_scan *what,
    uint32_t *scan_type_out, uint32_t *chan_count_out, uint32_t *name_count_out)
{
	uint32_t ssid_count = scan_rd32(raw + SCAN_MULT_SSID_COUNT);
	uint32_t named = 0, first_len = 0;
	const uint8_t *first_ssid = NULL;
	bool wildcard = false;

	if (ssid_count > SCAN_MULT_SSID_MAX) {
		return EINVAL;
	}
	for (uint32_t i = 0; i < ssid_count; i++) {
		const uint8_t *entry = raw + SCAN_MULT_SSIDS + i * SCAN_MULT_SSID_ENTRY;
		uint32_t slen = scan_rd32(entry + 4);

		if (slen > sizeof(what->ssid)) {
			return EINVAL;
		}
		if (slen == 0) {
			wildcard = true;
			continue;
		}
		if (named == 0) {
			first_ssid = entry + 8;
			first_len = slen;
		}
		named++;
	}
	if (named == 1 && !wildcard && first_ssid != NULL) {
		what->ssid_length = (uint8_t)first_len;
		memcpy(what->ssid, first_ssid, first_len);
	}
	*name_count_out = named;
	*scan_type_out = scan_rd32(raw + SCAN_MULT_SCAN_TYPE);
	what->dwell_ms = scan_rd16(raw + SCAN_MULT_DWELL_MS);
	*chan_count_out = scan_rd32(raw + SCAN_MULT_CHAN_COUNT);
	return 0;
}

/*
 * SCAN_RESULT (11) and CURRENT_NETWORK (103): 1164 bytes. iOS 26 asks with 2272: the same fields, room for 2048
 * bytes of elements, and fields of its own from 0x8d0 on, which are left 0.
 */
struct apple80211_scan_result {
	uint32_t version;
	struct apple80211_channel channel;
	uint16_t noise_known;
	int16_t noise, snr, rssi;
	uint16_t beacon_interval, capability;
	uint8_t bssid[6];
	uint8_t rate_count, unused_0;
	uint32_t rates[15];                     /* Mbit/s */
	uint8_t ssid_length, ssid[32], unused_1[3];
	uint32_t age_ms;
	uint8_t flags, unused_2;
	uint16_t elements_length;               /* comes in as the room there is */
	uint8_t elements[1024];
};

/* ASSOCIATE (20): 592 bytes; of what follows the key (the RSN element wifid built, flags) nothing is used */
struct apple80211_assoc {
	uint32_t version;
	uint16_t mode, auth_lower, auth_upper, unused_0;
	uint32_t ssid_length;
	uint8_t ssid[32];
	uint8_t bssid[6], unused_1[2];
	uint32_t key_version, key_length, key_cipher;   /* cipher 10: a passphrase as typed; 6: the key (from 64 hex digits) */
	uint16_t key_flags, key_index;
	uint8_t key[64];
	uint8_t rest[0x250 - 0x88];
};

/*
 * ASSOCIATE as iOS 26 sends it: 908 bytes, the two authentication fields 32 bits wide, so everything after them is 4
 * bytes further on (IO80211's Apple80211AssociateAsync: the name's length at 0x10, the access point at 0x34, the
 * key's length and kind at 0x40 and 0x44, the key at 0x4c).
 */
struct apple80211_assoc_26 {
	uint32_t version;
	uint16_t mode, unused_0;
	uint32_t auth_lower, auth_upper;
	uint32_t ssid_length;
	uint8_t ssid[32];
	uint8_t bssid[6], unused_1[2];
	uint32_t key_version, key_length, key_cipher;
	uint16_t key_flags, key_index;
	uint8_t key[64];
	uint8_t rest[0x38c - 0x8c];
};

#define CIPHER_PMK              6
#define CIPHER_PMKSA            7
#define CIPHER_BIP              8
#define CIPHER_PASSPHRASE       10
#define AUTH_UPPER_SAE          0x1000u

/* CIPHER_KEY (3): header + 64-byte key material (matches embedded key inside apple80211_assoc) */
struct apple80211_key {
	uint32_t version;
	uint32_t key_len;
	uint32_t key_cipher_type;
	uint16_t key_flags;
	uint16_t key_index;
	uint8_t key[64];
};

/* RSN_IE (46): Apple80211 apple80211_rsn_ie_data (264 bytes) */
struct apple80211_rsn_ie_data {
	uint32_t version;
	uint16_t len;
	uint8_t ie[257];
};

static inline void
waffle_fill_extra_caps(uint8_t bits[21])
{
	bits[22 / 8] |= (uint8_t)(1u << (22 % 8));      /* SCAN_MULTIPLE */
	bits[46 / 8] |= (uint8_t)(1u << (46 % 8));      /* SCAN_CACHE / iOS 26 scan */
	bits[52 / 8] |= (uint8_t)(1u << (52 % 8));      /* 802.11w PMF (MFP) */
	bits[75 / 8] |= (uint8_t)(1u << (75 % 8));      /* WPA3-SAE */
}

static inline uint32_t
auth_type_upper(const struct annibale_sta_state *state)
{
	if (state->open) {
		return 0u;
	}
	if (annibale_platform_is_waffle()) {
		if (state->eap) {
			return state->akm == 5 ? 0x80u : 4u;
		}
		if (state->sae) {
			return AUTH_UPPER_SAE;
		}
	}
	return 8u;
}

static inline void
join_apply_sae(const struct apple80211_assoc *asked, struct annibale_sta_join *what)
{
	if (annibale_platform_is_waffle() && (asked->auth_upper & AUTH_UPPER_SAE) != 0 &&
	    what->security == ANNIBALE_STA_WPA2_PSK && what->passphrase_length != 0) {
		what->security = ANNIBALE_STA_WPA3_SAE;
	}
}

static inline uint32_t
channel_width_flag_from_ies(unsigned frequency, const uint8_t *elements, unsigned len)
{
	const uint8_t *ht = NULL, *vht = NULL;

	for (unsigned at = 0; at + 2 <= len && at + 2 + elements[at + 1] <= len; at += 2 + elements[at + 1]) {
		if (elements[at] == 61 && elements[at + 1] >= 22) {
			ht = elements + at;
		} else if (elements[at] == 192 && elements[at + 1] >= 5) {
			vht = elements + at;
		}
	}
	if (frequency >= 5000u && vht != NULL) {
		if (vht[2] == 2u || (vht[2] == 1u && vht[4] != 0u &&
		    (vht[3] + 8u == vht[4] || vht[4] + 8u == vht[3]))) {
			return CHANNEL_160MHZ;
		}
		if (vht[2] == 1u || vht[2] == 3u) {
			return CHANNEL_80MHZ;
		}
	}
	if (ht != NULL && (ht[3] & 4u) != 0u && ((ht[3] & 3u) == 1u || (ht[3] & 3u) == 3u)) {
		return CHANNEL_40MHZ;
	}
	return CHANNEL_20MHZ;
}
