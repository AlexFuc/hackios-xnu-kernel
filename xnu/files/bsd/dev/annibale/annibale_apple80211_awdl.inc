/*
 * Apple80211 AWDL virtual-interface ioctl handlers (awdl0).
 * Included by annibale_apple80211.c.
 */

/* AWDL_PEER_TRAFFIC_REGISTRATION (164): 184 B payload (+0x0c uid_len <= 128, +0xa8 active) */
#define AWDL_PEER_TRAFFIC_BYTES         184u
#define AWDL_PEER_TRAFFIC_UID_LEN_OFF   0x0cu
#define AWDL_PEER_TRAFFIC_ACTIVE_OFF    0xa8u

static uint8_t awdl_peer_traffic_blob[AWDL_PEER_TRAFFIC_BYTES];
static uint16_t awdl_peer_traffic_len;

static int
awdl_ioctl(struct apple80211req *request, bool is_set)
{
	/* A virtual interface must never proxy a join or power request to en0. */
	if (!is_set && request->req_type == 96) {
		uint32_t role = 6;
		request->req_val = (int32_t)role;
		return give(request, &role, sizeof(role));
	}
	if (!is_set && request->req_type == 97) {
		static const char parent[16] = "en0";
		return request->req_len < 4 ? EINVAL : give(request, parent, sizeof(parent));
	}
	if (!is_set && request->req_type == 117) {
		uint32_t sync[3] = { 1, 0, AnnibaleAWDLRole() != 0 };
		request->req_val = (int32_t)sync[2];
		return give(request, sync, sizeof(sync));
	}
	if (!is_set && request->req_type == 134) {
		uint32_t state[6] = { 1, AnnibaleAWDLRole() };
		request->req_val = (int32_t)state[1];
		return give(request, state, sizeof(state));
	}
	if (is_set && request->req_type == 120) {
		return annibale_awdl_services(request->req_data, request->req_len);
	}
	if (is_set && request->req_type == 164) {
		if (request->req_data == USER_ADDR_NULL || request->req_len < AWDL_PEER_TRAFFIC_ACTIVE_OFF + 4u) {
			return EINVAL;
		}
		uint8_t blob[AWDL_PEER_TRAFFIC_BYTES] = { 0 };
		size_t take = MIN((size_t)request->req_len, sizeof(blob));
		int error = copyin(request->req_data, blob, take);
		if (error != 0) {
			return error;
		}
		uint32_t uid_len = 0, active = 0;
		memcpy(&uid_len, blob + AWDL_PEER_TRAFFIC_UID_LEN_OFF, sizeof(uid_len));
		memcpy(&active, blob + AWDL_PEER_TRAFFIC_ACTIVE_OFF, sizeof(active));
		if (uid_len > 128u) {
			return EINVAL;
		}
		lck_mtx_lock(&apple80211_lock);
		memcpy(awdl_peer_traffic_blob, blob, take);
		awdl_peer_traffic_len = (uint16_t)take;
		lck_mtx_unlock(&apple80211_lock);
		if (active != 0u) {
			annibale_sta_awdl_wake();
		}
		return 0;
	}
	if (!is_set && request->req_type == 164) {
		if (request->req_data == USER_ADDR_NULL || request->req_len < 4u) {
			return EINVAL;
		}
		uint8_t blob[AWDL_PEER_TRAFFIC_BYTES] = { 0 };
		uint32_t ver = 1u;
		lck_mtx_lock(&apple80211_lock);
		if (awdl_peer_traffic_len > 0u) {
			memcpy(blob, awdl_peer_traffic_blob, awdl_peer_traffic_len);
		} else {
			memcpy(blob, &ver, sizeof(ver));
		}
		lck_mtx_unlock(&apple80211_lock);
		return give(request, blob, sizeof(blob));
	}
	if (is_set && request->req_type == 415) {
		return annibale_awdl_presence(request->req_data, request->req_len);
	}
	if (!is_set && (request->req_type == 12 || request->req_type == 19)) {
		return get(request);
	}
	return EOPNOTSUPP;
}
