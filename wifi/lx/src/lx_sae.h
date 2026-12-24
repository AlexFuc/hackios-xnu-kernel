/*
 * WPA3-SAE (IEEE 802.11-2020 §12.4, Group 19 NIST P-256 / secp256r1) + dynamic RSN IE builder.
 *
 * Pure integer arithmetic (ZERO floating point, ZERO ___udivti3), self-contained and host-testable
 * alongside lx_wpa.c (no radio, no kernel dependencies).
 */
#ifndef _LX_SAE_H_
#define _LX_SAE_H_

#include <stdbool.h>
#include <stdint.h>

#define LX_SAE_GROUP_19			19u
#define LX_SAE_AUTH_ALG			3u
#define LX_SAE_SEQ_COMMIT		1u
#define LX_SAE_SEQ_CONFIRM		2u
#define LX_SAE_STATUS_SUCCESS		0u
#define LX_SAE_STATUS_ANTI_CLOGGING	76u
#define LX_SAE_STATUS_H2E		126u

#define LX_SAE_COMMIT_BODY_MAX		192u	/* 6B auth hdr + 2B grp + 32B scalar + 64B elem + <=67B token/container */
#define LX_SAE_CONFIRM_BODY_LEN		40u	/* 6B auth hdr + 2B send-confirm + 32B confirm */
#define LX_SAE_RSN_MAX			56u	/* <=44B RSN IE + optional 3B RSNXE (0xf4 0x01 0x20) */
#define LX_SAE_RSNXE_LEN		3u	/* EID 244 (0xf4), len 1, H2E cap bit 5 (0x20) */

/* ath12k_mac_op_set_key() returns 0 (HW) or +1 (host SW BIP-CMAC-128) for IGTK; only < 0 is fatal. */
static inline bool
lx_sae_igtk_set_ok(int ret)
{
	return (ret == 0 || ret == 1);
}

/* Parsed AP RSN policy used by lx_join.c to choose AKM / PMF / H2E and build our Assoc Req RSN IE. */
struct lx_rsn_policy {
	uint8_t  group_cipher;		/* 2 = TKIP, 4 = CCMP */
	uint8_t  akm;			/* 0 = open, 1 = EAP, 2 = PSK, 5 = EAP-SHA256, 6 = PSK-SHA256, 8 = SAE */
	bool     mfpc;			/* AP supports PMF (RSN cap bit 7) */
	bool     mfpr;			/* AP requires PMF (RSN cap bit 6) */
	bool     use_pmf;		/* we negotiate PMF (true for AKM 8, MFPR=1, or AKM 5/6+MFPC) */
	bool     use_h2e;		/* AP RSNXE advertises SAE H2E (bit 5 of first RSNXE octet) */
	bool     has_psk;		/* AP offers AKM 2 */
	bool     has_psk256;		/* AP offers AKM 6 */
	bool     has_sae;		/* AP offers AKM 8 */
	bool     has_eap1;		/* AP offers AKM 1 (802.1X EAP) */
	bool     has_eap256;		/* AP offers AKM 5 (802.1X EAP-SHA256) */
	bool     has_eap;		/* has_eap1 || has_eap256 */
};

/* One SAE authentication session (Group 19 NIST P-256). */
struct lx_sae {
	uint8_t  own_mac[6];
	uint8_t  peer_mac[6];
	bool     h2e;
	uint8_t  pwe_x[32];		/* derived Password Element PWE = (pwe_x, pwe_y) */
	uint8_t  pwe_y[32];
	uint8_t  rand[32];		/* ephemeral secret rand in (1, r) */
	uint8_t  mask[32];		/* ephemeral secret mask in (1, r) */
	uint8_t  own_scalar[32];	/* (rand + mask) mod r */
	uint8_t  own_elem_x[32];	/* -(mask * PWE) */
	uint8_t  own_elem_y[32];
	uint8_t  peer_scalar[32];
	uint8_t  peer_elem_x[32];
	uint8_t  peer_elem_y[32];
	uint8_t  kck[32];		/* SAE Key Confirmation Key */
	uint8_t  pmk[32];		/* resulting 256-bit PMK for 4-way handshake */
	uint8_t  pmkid[16];		/* SHA-256(min(s1,s2) || max(s1,s2))[:16] */
	uint16_t send_confirm;
	uint8_t  token[64];		/* Anti-Clogging Token (if AP returned status 76) */
	unsigned token_len;
	bool     ready;			/* own commit built */
	bool     keys_derived;		/* peer commit processed; kck/pmk/pmkid valid */
};

/* Parse AP Beacon/ProbeResp elements (RSN EID 48 + RSNXE EID 244) for requested security mode.
 * `security` matches ANNIBALE_STA_{OPEN,WPA2_PSK,WPA3_SAE,8021X} (0, 1, 2, 3).
 * Returns NULL if joinable, or a human-readable obstacle string (no PII). */
const char *lx_rsn_select(const uint8_t *elements, unsigned elements_len, uint16_t capability,
    int security, struct lx_rsn_policy *policy);

/* Build our Association Request RSN IE (EID 48) into `out` (room >= LX_SAE_RSN_MAX).
 * Includes MFPC/MFPR, optional PMKID (16 bytes for SAE), and BIP-CMAC-128 group mgmt cipher (00-0f-ac:06)
 * whenever `policy->use_pmf` is set. Returns total IE length (including 2-byte EID+len header), or 0 if open. */
unsigned lx_rsn_build(uint8_t *out, unsigned out_cap, const struct lx_rsn_policy *policy,
    const uint8_t *pmkid);

/* Initialize SAE context and derive PWE (Hunting-and-Pecking if !h2e, H2E if h2e).
 * Returns 0 on success, -1 on invalid inputs or failure. */
int lx_sae_init(struct lx_sae *sae, const uint8_t own_mac[6], const uint8_t peer_mac[6],
    const uint8_t *ssid, unsigned ssid_len, const uint8_t *passphrase, unsigned passphrase_len,
    bool h2e);

/* Generate own commit scalar/element from 64 bytes of fresh entropy (`entropy[0..31]` -> rand,
 * `entropy[32..63]` -> mask) and format the 802.11 Auth Commit frame body (starting at auth_alg).
 * Returns body length on success, 0 on failure. */
unsigned lx_sae_build_commit(struct lx_sae *sae, const uint8_t entropy[64],
    uint8_t *out, unsigned out_cap);

/* Re-format the existing Commit frame body (e.g., after receiving Anti-Clogging Token status 76). */
unsigned lx_sae_format_commit(const struct lx_sae *sae, uint8_t *out, unsigned out_cap);

/* Process received 802.11 Auth Commit body (starting at auth_alg, length >= 6).
 * Returns:
 *   0  -> peer commit accepted and KCK/PMK/PMKID derived
 *   76 -> Anti-Clogging Token saved in sae->token; caller should re-send Commit
 *  -1  -> invalid/rejected peer commit */
int lx_sae_process_commit(struct lx_sae *sae, const uint8_t *body, unsigned body_len);

/* Format 802.11 Auth Confirm frame body (starting at auth_alg, 40 bytes). Returns length or 0. */
unsigned lx_sae_build_confirm(struct lx_sae *sae, uint8_t *out, unsigned out_cap);

/* Verify received 802.11 Auth Confirm frame body (constant-time). Returns 0 if valid, -1 otherwise. */
int lx_sae_verify_confirm(const struct lx_sae *sae, const uint8_t *body, unsigned body_len);

/* Low-level P-256 test/self-check entry points (pure integer, big-endian 32-byte coordinates). */
bool lx_p256_point_on_curve(const uint8_t x[32], const uint8_t y[32]);
bool lx_p256_scalar_mul_base(const uint8_t k[32], uint8_t out_x[32], uint8_t out_y[32]);

/* Generic SAE Auth exchange driver (keeps lx_join.c well under 1200 lines).
 * `tx_wait(ctx, body, body_len, rx_buf, rx_cap, rx_len_out)` transmits an Auth (0xb0) frame with
 * `body[0..body_len)` and waits for a peer SAE Auth response, returning:
 *   1 = SAE Commit received in rx_buf, 2 = SAE Confirm received in rx_buf, 0 = timeout, <0 = error.
 * Returns 0 on success (PMK written to sae->pmk), 1 on timeout, -1 on auth failure. */
typedef int (*lx_sae_tx_wait_fn)(void *ctx, const uint8_t *body, unsigned body_len,
    uint8_t *rx_buf, unsigned rx_cap, unsigned *rx_len_out);
int lx_sae_run_exchange(struct lx_sae *sae, const uint8_t own_mac[6], const uint8_t peer_mac[6],
    const uint8_t *ssid, unsigned ssid_len, const uint8_t *passphrase, unsigned passphrase_len,
    bool h2e, const uint8_t entropy[64], lx_sae_tx_wait_fn tx_wait, void *ctx);

#endif
