/*
 * Waffle-gated Apple80211 802.1X / Enterprise IOCTL helpers (CIPHER_KEY, RSN_IE, AP_IE_LIST,
 * and key-less ASSOCIATE enterprise dispatch).
 * Included by annibale_apple80211.c to keep it strictly < 1200 lines.
 * NEVER log key bytes or SSIDs.
 */

_Static_assert(sizeof(struct apple80211_key) == 0x50 && offsetof(struct apple80211_key, key) == 0x10,
    "apple80211_key wire layout");
_Static_assert(sizeof(struct apple80211_rsn_ie_data) == 264 && offsetof(struct apple80211_rsn_ie_data, ie) == 6,
    "apple80211_rsn_ie_data wire layout");

static void
wipe_secret(void *buf, size_t len)
{
	volatile uint8_t *p = (volatile uint8_t *)buf;

	(void)memset_s(buf, len, 0, len);
	for (size_t i = 0; i < len; i++) {
		p[i] = 0;
	}
}

static int
assoc_26(const struct apple80211req *request, struct apple80211_assoc *asked, uint32_t *auth_lower, uint32_t *auth_upper)
{
	struct apple80211_assoc_26 *sent = kalloc_data(sizeof(*sent), Z_WAITOK | Z_ZERO);
	if (sent == NULL) return ENOMEM;
	int error = copyin(request->req_data, sent, offsetof(struct apple80211_assoc_26, rest));
	if (error == 0) {
		asked->version = sent->version; asked->mode = sent->mode;
		asked->auth_lower = (uint16_t)sent->auth_lower; asked->auth_upper = (uint16_t)sent->auth_upper;
		*auth_lower = sent->auth_lower; *auth_upper = sent->auth_upper;
		asked->ssid_length = sent->ssid_length;
		memcpy(asked->ssid, sent->ssid, sizeof(asked->ssid));
		memcpy(asked->bssid, sent->bssid, sizeof(asked->bssid));
		asked->key_length = sent->key_length; asked->key_cipher = sent->key_cipher;
		memcpy(asked->key, sent->key, sizeof(asked->key));
	}
	wipe_secret(sent, sizeof(*sent));
	kfree_data(sent, sizeof(*sent));
	return error;
}

static int
apple80211_join_no_key(uint32_t auth_upper, struct annibale_sta_join *what)
{
	if (annibale_platform_is_waffle()) {
		if ((auth_upper & 0xefa5u) != 0 || (auth_upper & 0xffff0000u) != 0) {
			what->security = ANNIBALE_STA_8021X;
			printf("apple80211: join auth_upper %#x requests 802.1X enterprise\n", auth_upper);
			return 0;
		}
		what->security = ANNIBALE_STA_OPEN;
		return 0;
	}
	if ((auth_upper & 0xcd85u) != 0) {
		printf("apple80211: join refused: 802.1X enterprise (auth_upper %#x) is not built\n", auth_upper);
		return ENOTSUP;
	}
	what->security = ANNIBALE_STA_OPEN;
	return 0;
}

static int
set_cipher_key_8021x(const struct apple80211req *request, char *said, size_t said_size)
{
	struct apple80211_key raw;
	struct annibale_sta_key skey;
	size_t hdr_len = offsetof(struct apple80211_key, key);
	size_t to_copy;
	int error;

	if (request->req_len < hdr_len || request->req_data == USER_ADDR_NULL) {
		return EINVAL;
	}
	if (!annibale_platform_is_waffle()) {
		uint8_t key_hdr[16];
		error = copyin(request->req_data, key_hdr, sizeof(key_hdr));
		wipe_secret(key_hdr, sizeof(key_hdr));
		if (error != 0) {
			return error;
		}
		snprintf(said, said_size, " (802.1X cipher key %uB)", request->req_len);
		return 0;
	}
	bzero(&raw, sizeof(raw));
	bzero(&skey, sizeof(skey));
	to_copy = request->req_len < sizeof(raw) ? request->req_len : sizeof(raw);
	error = copyin(request->req_data, &raw, to_copy);
	if (error != 0) {
		goto out;
	}
	if (raw.key_len > sizeof(raw.key) || hdr_len + raw.key_len > to_copy) {
		error = EINVAL;
		goto out;
	}
	skey.cipher = raw.key_cipher_type;
	skey.flags = raw.key_flags;
	skey.index = raw.key_index;
	skey.length = raw.key_len;
	if (raw.key_len != 0) {
		memcpy(skey.key, raw.key, raw.key_len);
	}
	snprintf(said, said_size, " (802.1X key: cipher=%u flags=%#x idx=%u len=%u)",
	    skey.cipher, skey.flags, skey.index, skey.length);
	error = annibale_sta_set_key(&skey);
out:
	wipe_secret(&raw, sizeof(raw));
	wipe_secret(&skey, sizeof(skey));
	return error;
}

static int
get_rsn_ie_8021x(struct apple80211req *request, const struct annibale_sta_state *state)
{
	struct apple80211_rsn_ie_data ans;
	unsigned ie_len;

	if (!annibale_platform_is_waffle()) {
		return EOPNOTSUPP;
	}
	if (state->phase != ANNIBALE_STA_JOINED) {
		return ENXIO;
	}
	if (state->rsn_length == 0) {
		return ENOENT;
	}
	ie_len = state->rsn_length;
	if (ie_len >= 2u && state->rsn[0] == 48u && 2u + state->rsn[1] <= ie_len) {
		ie_len = 2u + state->rsn[1];
	}
	if (ie_len > sizeof(ans.ie)) {
		ie_len = sizeof(ans.ie);
	}
	bzero(&ans, sizeof(ans));
	ans.version = 1u;
	ans.len = (uint16_t)ie_len;
	memcpy(ans.ie, state->rsn, ie_len);
	if (request->req_data == USER_ADDR_NULL || request->req_len == 0) {
		request->req_len = (uint32_t)sizeof(ans);
		return 0;
	}
	return give(request, &ans, sizeof(ans));
}

static int
get_ap_ie_list_8021x(struct apple80211req *request, const struct annibale_sta_state *state)
{
	int error;

	if (!annibale_platform_is_waffle()) {
		return EOPNOTSUPP;
	}
	if (state->phase != ANNIBALE_STA_JOINED) {
		return ENXIO;
	}
	if (request->req_data == USER_ADDR_NULL || request->req_len == 0) {
		request->req_len = state->bss.elements_length;
		return 0;
	}
	error = give(request, state->bss.elements, state->bss.elements_length);
	if (error == 0) {
		request->req_len = MIN(request->req_len, (uint32_t)state->bss.elements_length);
	}
	return error;
}
