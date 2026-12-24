/*
 * Dynamic RSN IE parser & builder:
 *   AKM 1 (802.1X EAP), AKM 2 (PSK), AKM 5 (802.1X EAP-SHA256), AKM 6 (PSK-SHA256), AKM 8 (SAE),
 *   802.11w PMF (BIP-CMAC-128), and SAE H2E RSNXE.
 * Included by lx_sae.c to keep lx_sae.c strictly < 1200 lines.
 */

static const uint8_t *
sae_find_ie(const uint8_t *elements, unsigned len, uint8_t eid)
{
	for (unsigned at = 0; at + 2 <= len && at + 2 + elements[at + 1] <= len; at += 2 + elements[at + 1]) {
		if (elements[at] == eid) {
			return (elements + at);
		}
	}
	return (NULL);
}

const char *
lx_rsn_select(const uint8_t *elements, unsigned elements_len, uint16_t capability,
    int security, struct lx_rsn_policy *policy)
{
	const uint8_t *rsn = sae_find_ie(elements, elements_len, 48);
	const uint8_t *rsnxe = sae_find_ie(elements, elements_len, 244);
	const uint8_t *at, *end;
	bool ccmp = false, has_eap_other = false;
	unsigned count;

	memset(policy, 0, sizeof(*policy));
	if (security == 0) {		/* ANNIBALE_STA_OPEN */
		return (rsn != NULL || (capability & 0x10) != 0 ?
		    "it is protected, and was asked for as an open network" : NULL);
	}
	if (rsn == NULL) {
		return ((capability & 0x10) != 0 ? "it is protected by something older than WPA2" :
		    security == 3 ? "it is not protected at all, and was asked for as 802.1X" :
		    "it is not protected at all, and was asked for with a passphrase");
	}
	at = rsn + 2;
	end = at + rsn[1];
	if (end - at < 8 || at[0] != 1 || at[1] != 0 || at[2] != 0x00 || at[3] != 0x0f || at[4] != 0xac) {
		return ("its RSN element is not one this reads");
	}
	policy->group_cipher = at[5];
	count = (unsigned)at[6] | ((unsigned)at[7] << 8);
	at += 8;
	for (; count != 0 && end - at >= 4; count--, at += 4) {
		ccmp |= at[0] == 0x00 && at[1] == 0x0f && at[2] == 0xac && at[3] == 4;
	}
	if (count != 0 || end - at < 2) {
		return ("its RSN element names no kind of key management");
	}
	count = (unsigned)at[0] | ((unsigned)at[1] << 8);
	at += 2;
	for (; count != 0 && end - at >= 4; count--, at += 4) {
		if (at[0] == 0x00 && at[1] == 0x0f && at[2] == 0xac) {
			policy->has_eap1 |= at[3] == 1;
			policy->has_psk |= at[3] == 2;
			policy->has_eap256 |= at[3] == 5;
			policy->has_psk256 |= at[3] == 6;
			policy->has_sae |= at[3] == 8;
			has_eap_other |= at[3] == 11 || at[3] == 12 || at[3] == 13;
		}
	}
	policy->has_eap = policy->has_eap1 || policy->has_eap256;
	if (count != 0) {
		return ("its RSN element is truncated in key management");
	}
	if (end - at >= 2) {
		policy->mfpr = (at[0] & 0x40) != 0;
		policy->mfpc = (at[0] & 0x80) != 0;
	}
	if (policy->group_cipher != 4 && !(security == 3 && policy->group_cipher == 2)) {
		return ("it ciphers frames to everybody with something other than CCMP (TKIP, for old stations), which is not done here");
	}
	if (!ccmp) {
		return ("it does not offer CCMP");
	}
	if (security == 3) {		/* ANNIBALE_STA_8021X */
		if (policy->has_eap1 && !policy->mfpr) {
			policy->akm = 1;
			policy->use_pmf = false;
		} else if (policy->has_eap256) {
			policy->akm = 5;
			policy->use_pmf = policy->mfpc || policy->mfpr;
		} else if (policy->has_eap1) {
			policy->akm = 1;
			policy->use_pmf = policy->mfpr;
		} else {
			return ("it does not offer a supported 802.1X key management suite");
		}
		return (NULL);
	}
	/* Choose AKM: prefer SAE when requested (or pure-SAE AP), else PSK / PSK-SHA256. */
	if (security == 2 && policy->has_sae) {		/* ANNIBALE_STA_WPA3_SAE */
		policy->akm = 8;
		policy->use_pmf = true;
	} else if (policy->has_psk && !policy->mfpr && security != 2) {
		policy->akm = 2;
		policy->use_pmf = false;		/* preserve legacy WPA2-PSK non-PMF path */
	} else if (policy->has_psk256) {
		policy->akm = 6;
		policy->use_pmf = policy->mfpc || policy->mfpr;
	} else if (policy->has_psk) {
		policy->akm = 2;
		policy->use_pmf = policy->mfpr;
	} else if (policy->has_sae) {
		policy->akm = 8;
		policy->use_pmf = true;
	} else if (policy->has_eap || has_eap_other) {
		return ("it is an 802.1X enterprise network (requires eapolclient pass-through)");
	} else {
		return ("it does not offer a supported passphrase key management suite");
	}
	policy->use_h2e = policy->akm == 8 && rsnxe != NULL && rsnxe[1] >= 1 && (rsnxe[2] & 0x20) != 0;
	return (NULL);
}

unsigned
lx_rsn_build(uint8_t *out, unsigned out_cap, const struct lx_rsn_policy *policy, const uint8_t *pmkid)
{
	uint8_t *at = out + 2;
	uint16_t caps = 0;

	if (policy == NULL || policy->group_cipher == 0 || policy->akm == 0 || out_cap < LX_SAE_RSN_MAX) return (0);
	*at++ = 1; *at++ = 0;							/* RSN Version 1 */
	*at++ = 0x00; *at++ = 0x0f; *at++ = 0xac; *at++ = policy->group_cipher;	/* Group Data Cipher */
	*at++ = 1; *at++ = 0; *at++ = 0x00; *at++ = 0x0f; *at++ = 0xac; *at++ = 0x04;	/* Pairwise CCMP */
	*at++ = 1; *at++ = 0; *at++ = 0x00; *at++ = 0x0f; *at++ = 0xac; *at++ = policy->akm;	/* AKM */
	if (policy->use_pmf) {
		caps |= 0x0080u;						/* MFPC */
		if (policy->mfpr || policy->akm == 8) caps |= 0x0040u;		/* MFPR */
	}
	*at++ = (uint8_t)(caps & 0xffu); *at++ = (uint8_t)(caps >> 8);
	if (policy->use_pmf || pmkid != NULL) {
		if (pmkid != NULL) {
			*at++ = 1; *at++ = 0;
			memcpy(at, pmkid, 16);
			at += 16;
		} else {
			*at++ = 0; *at++ = 0;
		}
		if (policy->use_pmf) {
			*at++ = 0x00; *at++ = 0x0f; *at++ = 0xac; *at++ = 0x06;	/* BIP-CMAC-128 */
		}
	}
	out[0] = 48;
	out[1] = (uint8_t)(at - (out + 2));
	if (policy->use_h2e && policy->akm == 8) {
		*at++ = 0xf4; *at++ = 0x01; *at++ = 0x20;			/* RSNXE: SAE H2E */
	}
	return ((unsigned)(at - out));
}
