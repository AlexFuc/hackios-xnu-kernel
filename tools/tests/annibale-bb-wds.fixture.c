static void test_wda_format_diag(void) {
    uint8_t buf[64];
    struct bbq_wda_format fmt;
    uint32_t n = bbq_wda_encode_get_format(buf, sizeof(buf), 4, 1, 7u);
    assert(n == BBQ_SDU_HDR + 11u && buf[0] == BBQ_REQUEST && bbq_rd16(buf + 1) == 7u &&
           bbq_rd16(buf + 3) == BBQ_WDA_GET_DATA_FORMAT && bbq_rd16(buf + 5) == 11u &&
           buf[7] == 0x10 && bbq_rd16(buf + 8) == 8u && bbq_rd32(buf + 10) == 4u && bbq_rd32(buf + 14) == 1u);
    assert(bbq_wda_encode_get_format(buf, 17u, 4, 1, 1u) == 0u);

    /* A successful response carrying every format TLV. */
    uint8_t rsp[128];
    uint8_t *t = rsp + BBQ_SDU_HDR;
    uint32_t tl = 0;
    t[tl++] = 0x02; bbq_wr16(t + tl, 4); tl += 2; bbq_wr16(t + tl, 0); tl += 2; bbq_wr16(t + tl, 0); tl += 2;
    t[tl++] = 0x10; bbq_wr16(t + tl, 1); tl += 2; t[tl++] = 0;
    t[tl++] = 0x11; bbq_wr16(t + tl, 4); tl += 2; bbq_wr16(t + tl, 2); tl += 2; bbq_wr16(t + tl, 0); tl += 2;
    t[tl++] = 0x12; bbq_wr16(t + tl, 4); tl += 2; bbq_wr16(t + tl, 9); tl += 2; bbq_wr16(t + tl, 0); tl += 2;
    t[tl++] = 0x13; bbq_wr16(t + tl, 4); tl += 2; bbq_wr16(t + tl, 9); tl += 2; bbq_wr16(t + tl, 0); tl += 2;
    t[tl++] = 0x15; bbq_wr16(t + tl, 4); tl += 2; bbq_wr16(t + tl, 32); tl += 2; bbq_wr16(t + tl, 0); tl += 2;
    t[tl++] = 0x16; bbq_wr16(t + tl, 4); tl += 2; t[tl++] = 63; t[tl++] = 0; t[tl++] = 0; t[tl++] = 0;
    t[tl++] = 0x17; bbq_wr16(t + tl, 4); tl += 2; bbq_wr16(t + tl, 1); tl += 2; bbq_wr16(t + tl, 0); tl += 2;
    t[tl++] = 0x18; bbq_wr16(t + tl, 4); tl += 2; bbq_wr16(t + tl, 64512u & 0xffffu); tl += 2; bbq_wr16(t + tl, 64512u >> 16); tl += 2;
    t[tl++] = 0x1a; bbq_wr16(t + tl, 4); tl += 2; bbq_wr16(t + tl, 0); tl += 2; bbq_wr16(t + tl, 0); tl += 2;
    t[tl++] = 0x1b; bbq_wr16(t + tl, 1); tl += 2; t[tl++] = 1;
    rsp[0] = BBQ_RESPONSE; bbq_wr16(rsp + 1, BBQ_WDA_TXN); bbq_wr16(rsp + 3, BBQ_WDA_GET_DATA_FORMAT);
    bbq_wr16(rsp + 5, tl);
    uint32_t rn = BBQ_SDU_HDR + tl;
    assert(bbq_wda_parse_format(rsp, rn, 1u, &fmt) == 1);
    assert(fmt.result == 0u && fmt.error == 0u && fmt.qos_fmt == 0u && fmt.llp == 2u &&
           fmt.ul_agg == 9u && fmt.dl_agg == 9u && fmt.dl_max_dgram == 32u && fmt.dl_max_size == 63u &&
           fmt.ul_max_dgram == 1u && fmt.ul_max_size == 64512u && fmt.dl_min_pad == 0u && fmt.flow_ctrl == 1u);
    assert(fmt.seen == 0x3ffu);
    assert(!bbq_wda_parse_format(rsp, rn, BB_WDS_SEQ_VERIFY, &fmt));
    bbq_wr16(rsp + 5, tl + 1);
    rsp[rn] = 0x11;
    assert(!bbq_wda_parse_format(rsp, rn + 1, 1, &fmt));
    bbq_wr16(rsp + 5, tl + 7);
    memcpy(rsp + rn, t, 7);
    assert(!bbq_wda_parse_format(rsp, rn + 7, 1, &fmt));

    /* An error response parses as a stream but carries no format TLVs. */
    uint32_t el = 0;
    uint8_t *e = t;
    e[el++] = 0x02; bbq_wr16(e + el, 4); el += 2; bbq_wr16(e + el, 1); el += 2; bbq_wr16(e + el, 0x30); el += 2;
    rsp[0] = BBQ_RESPONSE; bbq_wr16(rsp + 5, el);
    assert(bbq_wda_parse_format(rsp, BBQ_SDU_HDR + el, 1u, &fmt) == 1);
    assert(fmt.result == 1u && fmt.error == 0x30u && fmt.seen == 0u);

    /* Header mismatches and truncation are rejected. */
    rsp[0] = BBQ_REQUEST;
    assert(bbq_wda_parse_format(rsp, BBQ_SDU_HDR + el, 1u, &fmt) == 0);
    rsp[0] = BBQ_RESPONSE; bbq_wr16(rsp + 1, 9);
    assert(bbq_wda_parse_format(rsp, BBQ_SDU_HDR + el, 1u, &fmt) == 0);
    rsp[0] = BBQ_RESPONSE; bbq_wr16(rsp + 1, BBQ_WDA_TXN); bbq_wr16(rsp + 3, 0x0020);
    assert(bbq_wda_parse_format(rsp, BBQ_SDU_HDR + el, 1u, &fmt) == 0);
    bbq_wr16(rsp + 3, BBQ_WDA_GET_DATA_FORMAT);
    assert(bbq_wda_parse_format(rsp, BBQ_SDU_HDR + el - 1u, 1u, &fmt) == 0);
    assert(bbq_wda_parse_format(rsp, 3u, 1u, &fmt) == 0);
    bbq_wr16(rsp + 1, BBQ_WDA_TXN); bbq_wr16(rsp + 3, BBQ_WDA_GET_DATA_FORMAT);
    assert(bbq_wda_parse_format(rsp, BBQ_SDU_HDR + el, 2u, &fmt) == 0); /* transaction mismatch */
}

static void test_dpm_diag(void) {
    uint8_t buf[64];
    uint32_t n = bbq_dpm_encode_open_port(buf, sizeof(buf), 3u, 4u, 1u, 2u, 24u);
    assert(n == BBQ_SDU_HDR + 20u && buf[0] == BBQ_REQUEST && bbq_rd16(buf + 1) == 3u &&
           bbq_rd16(buf + 3) == BBQ_DPM_OPEN_PORT && bbq_rd16(buf + 5) == 20u &&
           buf[7] == 0x11 && bbq_rd16(buf + 8) == 17u && buf[10] == 1u &&
           bbq_rd32(buf + 11) == 4u && bbq_rd32(buf + 15) == 1u &&
           bbq_rd32(buf + 19) == 2u && bbq_rd32(buf + 23) == 24u);
    assert(bbq_dpm_encode_open_port(buf, 26u, 3u, 4u, 1u, 2u, 24u) == 0u);

    uint8_t rsp[32];
    uint32_t tl = 0;
    uint8_t *t = rsp + BBQ_SDU_HDR;
    uint16_t result = 9u, error = 9u;
    t[tl++] = 0x02; bbq_wr16(t + tl, 4); tl += 2; bbq_wr16(t + tl, 0); tl += 2; bbq_wr16(t + tl, 0); tl += 2;
    rsp[0] = BBQ_RESPONSE; bbq_wr16(rsp + 1, 3u); bbq_wr16(rsp + 3, BBQ_DPM_OPEN_PORT); bbq_wr16(rsp + 5, tl);
    assert(bbq_dpm_parse_open_rsp(rsp, BBQ_SDU_HDR + tl, 3u, &result, &error) == 1 && result == 0u && error == 0u);
    bbq_wr16(t + 3, 1u); bbq_wr16(t + 5, 0x1au);
    assert(bbq_dpm_parse_open_rsp(rsp, BBQ_SDU_HDR + tl, 3u, &result, &error) == 1 && result == 1u && error == 0x1au);
    assert(bbq_dpm_parse_open_rsp(rsp, BBQ_SDU_HDR + tl, 4u, &result, &error) == 0);
    bbq_wr16(rsp + 3, 0x0021u);
    assert(bbq_dpm_parse_open_rsp(rsp, BBQ_SDU_HDR + tl, 3u, &result, &error) == 0);
    bbq_wr16(rsp + 3, BBQ_DPM_OPEN_PORT);
    assert(bbq_dpm_parse_open_rsp(rsp, BBQ_SDU_HDR + tl - 1u, 3u, &result, &error) == 0);
}

static uint32_t wds_rsp(uint8_t *rsp, uint32_t txn, uint32_t msg, uint32_t result, uint32_t error,
                        const uint8_t *extra, uint32_t elen) {
    uint8_t *tl = rsp + BBQ_SDU_HDR;
    uint32_t n = 0;
    tl[n++] = 0x02; bbq_wr16(tl + n, 4); n += 2; bbq_wr16(tl + n, result); n += 2; bbq_wr16(tl + n, error); n += 2;
    if (extra != NULL) { memcpy(tl + n, extra, elen); n += elen; }
    rsp[0] = BBQ_RESPONSE; bbq_wr16(rsp + 1, txn); bbq_wr16(rsp + 3, msg); bbq_wr16(rsp + 5, n);
    return BBQ_SDU_HDR + n;
}

static void test_wds_takeover(void) {
    struct bbq_bridge b;
    uint8_t f[256], rsp[256];
    bbq_init(&b, find_server, (void *)0x1234);
    uint32_t fn_ = get_client(f, 1, 0x01);
    struct bbq_result r = bbq_host(&b, 0, f, fn_, out, sizeof out);
    assert(r.action == BBQ_REPLY && r.slot >= 0);
    uint8_t cid_a = r.cid;
    int slot_a = r.slot;

    /* BindMux mux=2 with a foreign endpoint: tracked, endpoint rewritten to 4:1 in the queued SDU. */
    uint8_t bind_tlvs[32];
    uint32_t bl = 0;
    bind_tlvs[bl++] = 0x10; bbq_wr16(bind_tlvs + bl, 8); bl += 2; bbq_wr32(bind_tlvs + bl, 5u); bl += 4; bbq_wr32(bind_tlvs + bl, 9u); bl += 4;
    bind_tlvs[bl++] = 0x11; bbq_wr16(bind_tlvs + bl, 1); bl += 2; bind_tlvs[bl++] = 2;
    uint32_t bind_len = bl;
    fn_ = qmi_request(f, 0x01, cid_a, 0x0101, 0x00a2, bind_tlvs, bl);
    r = bbq_host(&b, 0, f, fn_, out, sizeof out);
    assert(r.action == BBQ_FORWARD && r.slot == slot_a && b.client[slot_a].wds_pending_mux == 2u &&
           b.client[slot_a].wds_bind_pending == 1u && b.client[slot_a].wds_bind_txn == 0x0101u);
    {
        assert(r.rewritten);
        const uint8_t *sdu = out + BBQ_HDR;
        assert(sdu[BBQ_SDU_HDR] == 0x10 && bbq_rd32(sdu + BBQ_SDU_HDR + 3) == 4u &&
               bbq_rd32(sdu + BBQ_SDU_HDR + 7) == 1u);
    }
    uint32_t rn = wds_rsp(rsp, 0x0101, 0x00a2, 0, 0, NULL, 0);
    r = bbq_modem(&b, (unsigned)slot_a, 0, 40, rsp, rn, out, sizeof out);
    assert(r.action == BBQ_REPLY && (r.wds_event & BBQ_WDS_EVT_BIND_OK) != 0 &&
           b.client[slot_a].wds_mux_id == 2u && b.client[slot_a].wds_bind_pending == 0u);

    /* SET_IP_FAMILY 6 tracked through its response. */
    uint8_t fam[4] = { 0x01, 1, 0, 6 };
    fn_ = qmi_request(f, 0x01, cid_a, 0x0102, 0x004d, fam, sizeof fam);
    r = bbq_host(&b, 0, f, fn_, out, sizeof out);
    assert(r.action == BBQ_FORWARD && b.client[slot_a].wds_pending_ip_ver == 6u);
    rn = wds_rsp(rsp, 0x0102, 0x004d, 0, 0, NULL, 0);
    r = bbq_modem(&b, (unsigned)slot_a, 0, 40, rsp, rn, out, sizeof out);
    assert((r.wds_event & BBQ_WDS_EVT_IPFAM_OK) != 0 && b.client[slot_a].wds_ip_ver == 6u && r.wds_ip_ver == 6u);

    /* Recover a family-bound, already-connected client, not a stale response. */
    fn_ = qmi_request(f, 1, cid_a, 77, BBQ_WDS_GET_STATUS, NULL, 0);
    r = bbq_host(&b, 0, f, fn_, out, sizeof out);
    assert(r.action == BBQ_FORWARD);
    uint8_t active[] = { 1,1,0,2 };
    rn = wds_rsp(rsp, 78, BBQ_WDS_GET_STATUS, 0, 0, active, sizeof active);
    r = bbq_modem(&b, slot_a, 0, 40, rsp, rn, out, sizeof out);
    assert(!b.client[slot_a].wds_up);
    rn = wds_rsp(rsp, 77, BBQ_WDS_GET_STATUS, 0, 0, active, sizeof active);
    r = bbq_modem(&b, slot_a, 0, 40, rsp, rn, out, sizeof out);
    assert(!r.wds_event && b.client[slot_a].wds_up && !b.client[slot_a].wds_pkt_handle);
    fn_ = qmi_request(f, 1, cid_a, 79, BBQ_WDS_GET_SETTINGS, NULL, 0);
    r = bbq_host(&b, 0, f, fn_, out, sizeof out);
    assert(b.client[slot_a].wds_runtime_pending);
    uint8_t disc[] = { BBQ_INDICATION,0,0,0x22,0,9,0, 1,2,0,1,0, 0x12,1,0,4 };
    r = bbq_modem(&b, slot_a, 0, 40, disc, sizeof disc, out, sizeof out);
    assert(!r.wds_event && b.client[slot_a].wds_up);
    disc[15] = 6;
    r = bbq_modem(&b, slot_a, 0, 40, disc, sizeof disc, out, sizeof out);
    assert(r.wds_event == BBQ_WDS_EVT_DOWN && r.wds_ip_ver == 6 && r.wds_mux == 2);
    assert(!b.client[slot_a].wds_up && !b.client[slot_a].wds_runtime_pending);
    rn = wds_rsp(rsp, 79, BBQ_WDS_GET_SETTINGS, 0, 0, NULL, 0);
    r = bbq_modem(&b, slot_a, 0, 40, rsp, rn, out, sizeof out);
    assert(!r.wds_event);
    /* final-check6: CommCenter chose profile 6 on a client bound to a different mux. */
    static const uint8_t start[] = { 0x31,1,0,6, 0x35,1,0,1, 0x3e,8,0,1,0,0,0,0,0,0,0 };
    fn_ = qmi_request(f, 0x01, cid_a, 0x0103, 0x0020, start, sizeof start);
    r = bbq_host(&b, 0, f, fn_, out, sizeof out);
    assert(r.action == BBQ_FORWARD && !r.rewritten && r.len == BBQ_SDU_HDR + sizeof start);
    assert(memcmp(f + BBQ_HDR + BBQ_SDU_HDR, start, sizeof start) == 0);
    uint8_t hdl[7] = { 0x01, 4, 0, 0x2a, 0, 0x34, 0x12 };
    rn = wds_rsp(rsp, 0x0103, 0x0020, 0, 0, hdl, sizeof hdl);
    r = bbq_modem(&b, (unsigned)slot_a, 0, 40, rsp, rn, out, sizeof out);
    assert((r.wds_event & BBQ_WDS_EVT_START_OK) != 0 && b.client[slot_a].wds_up == 1u &&
           b.client[slot_a].wds_pkt_handle == 0x1234002au);
    rn = wds_rsp(rsp, 0x0103, 0x0020, 1, 70, NULL, 0);
    r = bbq_modem(&b, (unsigned)slot_a, 0, 40, rsp, rn, out, sizeof out);
    assert(!r.wds_event && b.client[slot_a].wds_up);

    /* GET_SETTINGS success carries the tracked mux/ip_ver snapshot for the IPA callback. */
    fn_ = qmi_request(f, 0x01, cid_a, 0x0104, 0x002d, NULL, 0);
    r = bbq_host(&b, 0, f, fn_, out, sizeof out);
    assert(r.action == BBQ_FORWARD);
    rn = wds_rsp(rsp, 0x0104, 0x002d, 0, 0, NULL, 0);
    r = bbq_modem(&b, (unsigned)slot_a, 0, 40, rsp, rn, out, sizeof out);
    assert((r.wds_event & BBQ_WDS_EVT_RUNTIME_OK) != 0 && r.wds_mux == 2u && r.wds_ip_ver == 6u);

    /* A failed Bind must not prevent CommCenter retrying on the same client. */
    fn_ = get_client(f, 2, 0x01);
    r = bbq_host(&b, 0, f, fn_, out, sizeof out);
    assert(r.action == BBQ_REPLY && r.slot >= 0 && r.slot != slot_a);
    uint8_t cid_b = r.cid;
    int slot_b = r.slot;
    bind_tlvs[14] = 3;
    fn_ = qmi_request(f, 0x01, cid_b, 0x0201, 0x00a2, bind_tlvs, bind_len);
    r = bbq_host(&b, 0, f, fn_, out, sizeof out);
    assert(r.action == BBQ_FORWARD && b.client[slot_b].wds_pending_mux == 3u);
    rn = wds_rsp(rsp, 0x0201, 0x00a2, 1, 0x30, NULL, 0);
    r = bbq_modem(&b, (unsigned)slot_b, 0, 40, rsp, rn, out, sizeof out);
    assert((r.wds_event & BBQ_WDS_EVT_BIND_FAIL) != 0 && (r.wds_event & BBQ_WDS_EVT_DOWN) == 0 &&
           b.client[slot_b].wds_mux_id == 0u);
    fn_ = qmi_request(f, 0x01, cid_b, 0x0202, 0x00a2, bind_tlvs, bind_len);
    r = bbq_host(&b, 0, f, fn_, out, sizeof out);
    assert(r.action == BBQ_FORWARD && r.slot == slot_b);
    rn = wds_rsp(rsp, 0x0202, 0x00a2, 0, 0, NULL, 0);
    r = bbq_modem(&b, (unsigned)slot_b, 0, 40, rsp, rn, out, sizeof out);
    assert(r.wds_event == BBQ_WDS_EVT_BIND_OK && b.client[slot_b].wds_mux_id == 3u);
    /* DeleteAllProfiles (0x00cd): bridge replies NOT_SUPPORTED; ResetAndModifyProfileSettings (0x00c7): forwarded. */
    fn_ = qmi_request(f, 0x01, cid_b, 0x0205, 0x00cd, NULL, 0);
    r = bbq_host(&b, 0, f, fn_, out, sizeof out);
    assert(r.action == BBQ_REPLY && r.slot == slot_b && r.message == 0x00cdu);
    {
        const uint8_t *rsdu = out + BBQ_HDR;
        uint32_t rvlen = 0;
        const uint8_t *v = bbq_tlv(rsdu + BBQ_SDU_HDR, bbq_rd16(rsdu + 5), 0x02, &rvlen);

        assert(bbq_rd16(rsdu + 3) == 0x00cdu && bbq_rd16(rsdu + 1) == 0x0205u);
        assert(v != NULL && rvlen >= 4u && bbq_rd16(v) == 1u && bbq_rd16(v + 2) == BBQ_ERR_NOT_SUPPORTED);
    }
    fn_ = qmi_request(f, 0x01, cid_b, 0x0206, 0x00c7, NULL, 0);
    r = bbq_host(&b, 0, f, fn_, out, sizeof out);
    assert(r.action == BBQ_FORWARD && r.slot == slot_b && r.message == 0x00c7u);
    fn_ = qmi_request(f, 0x01, cid_b, 0x0203, 0x0021, NULL, 0);
    r = bbq_host(&b, 0, f, fn_, out, sizeof out);
    assert(r.action == BBQ_FORWARD);
    /* STOP_NETWORK response clears wds_up/handle but preserves wds_mux_id for the client lifetime. */
    rn = wds_rsp(rsp, 0x0203, 0x0021, 0, 0, NULL, 0);
    r = bbq_modem(&b, (unsigned)slot_b, 0, 40, rsp, rn, out, sizeof out);
    assert((r.wds_event & BBQ_WDS_EVT_STOP_OK) != 0 && b.client[slot_b].wds_mux_id == 3u && !b.client[slot_b].wds_up);
    fn_ = qmi_request(f, 0x01, cid_b, 0x0204, 0x00a2, bind_tlvs, bind_len);
    r = bbq_host(&b, 0, f, fn_, out, sizeof out);
    assert(r.action == BBQ_FORWARD && b.client[slot_b].wds_pending_mux == 3u);

    /* A failed second Start cannot tear down an existing handle. Only Stop ends it here. */
    fn_ = qmi_request(f, 0x01, cid_a, 0x0105, 0x0020, NULL, 0);
    r = bbq_host(&b, 0, f, fn_, out, sizeof out);
    assert(r.action == BBQ_FORWARD);
    rn = wds_rsp(rsp, 0x0105, 0x0020, 1, 0x46, NULL, 0);
    r = bbq_modem(&b, (unsigned)slot_a, 0, 40, rsp, rn, out, sizeof out);
    assert(r.wds_event == BBQ_WDS_EVT_START_FAIL && r.wds_mux == 2u && b.client[slot_a].wds_up);
    assert(b.client[slot_a].wds_pkt_handle == 0x1234002au);
    fn_ = qmi_request(f, 0x01, cid_a, 0x0106, 0x0020, NULL, 0);
    r = bbq_host(&b, 0, f, fn_, out, sizeof out);
    assert(r.action == BBQ_FORWARD && r.slot == slot_a);
    assert(b.client[slot_b].wds_mux_id == 3u);
    fn_ = qmi_request(f, 0x01, cid_b, 0x0207, 0x0020, NULL, 0);
    r = bbq_host(&b, 0, f, fn_, out, sizeof out);
    assert(r.action == BBQ_FORWARD);
    rn = wds_rsp(rsp, 0x0207, 0x0020, 1, 70, NULL, 0);
    r = bbq_modem(&b, (unsigned)slot_b, 0, 40, rsp, rn, out, sizeof out);
    assert(r.wds_event == BBQ_WDS_EVT_START_FAIL && !b.client[slot_b].wds_up);
    fn_ = qmi_request(f, 0x01, cid_b, 0x0208, 0x0020, start, sizeof start);
    r = bbq_host(&b, 0, f, fn_, out, sizeof out);
    assert(r.action == BBQ_FORWARD && r.slot == slot_b);
    rn = wds_rsp(rsp, 0x0208, 0x0020, 0, 0, hdl, sizeof hdl);
    r = bbq_modem(&b, (unsigned)slot_b, 0, 40, rsp, rn, out, sizeof out);
    assert(r.wds_event == BBQ_WDS_EVT_START_OK && b.client[slot_b].wds_up);
}

static void test_wda_set_rewrite(void) {
    struct bbq_bridge b;
    uint8_t f[256], rsp[256];
    bbq_init(&b, find_server, (void *)0x1234);
    uint32_t n = get_client(f, 1, 0x1a);
    struct bbq_result r = bbq_host(&b, 0, f, n, out, sizeof out);
    assert(r.action == BBQ_REPLY && r.slot >= 0);
    uint8_t cid = r.cid;
    int slot = r.slot;

    /* CommCenter-style SetDataFormat: foreign endpoint, wrong sizes, QoS TLV present. */
    uint8_t tlvs[96];
    uint32_t tl = 0;
    tlvs[tl++] = 0x10; bbq_wr16(tlvs + tl, 1); tl += 2; tlvs[tl++] = 0xff;
    tlvs[tl++] = 0x11; bbq_wr16(tlvs + tl, 4); tl += 2; bbq_wr32(tlvs + tl, 1u); tl += 4;
    tlvs[tl++] = 0x12; bbq_wr16(tlvs + tl, 4); tl += 2; bbq_wr32(tlvs + tl, 9u); tl += 4;
    tlvs[tl++] = 0x13; bbq_wr16(tlvs + tl, 4); tl += 2; bbq_wr32(tlvs + tl, 9u); tl += 4;
    tlvs[tl++] = 0x15; bbq_wr16(tlvs + tl, 4); tl += 2; bbq_wr32(tlvs + tl, 7u); tl += 4;
    tlvs[tl++] = 0x16; bbq_wr16(tlvs + tl, 4); tl += 2; bbq_wr32(tlvs + tl, 9999u); tl += 4;
    tlvs[tl++] = 0x17; bbq_wr16(tlvs + tl, 8); tl += 2; bbq_wr32(tlvs + tl, 5u); tl += 4; bbq_wr32(tlvs + tl, 3u); tl += 4;
    tlvs[tl++] = 0x1b; bbq_wr16(tlvs + tl, 4); tl += 2; bbq_wr32(tlvs + tl, 9u); tl += 4;
    tlvs[tl++] = 0x1c; bbq_wr16(tlvs + tl, 4); tl += 2; bbq_wr32(tlvs + tl, 999u); tl += 4;
    n = qmi_request(f, 0x1a, cid, 0x301, 0x0020, tlvs, tl);
    uint32_t frame_before = n;
    r = bbq_host(&b, 0, f, n, out, sizeof out);
    assert(r.action == BBQ_FORWARD && r.slot == slot);
    assert(r.len == frame_before - BBQ_HDR - 4u); /* QoS TLV (4 bytes) removed */
    assert(bbq_rd16(out + 1) == frame_before - 1u - 4u);
    {
        assert(r.rewritten);
        const uint8_t *sdu = out + BBQ_HDR;
        uint32_t sl = bbq_rd16(sdu + 5), off = BBQ_SDU_HDR, vlen = 0;
        const uint8_t *v;
        assert(BBQ_SDU_HDR + sl + BBQ_HDR == frame_before - 4u);
        v = bbq_tlv(sdu + BBQ_SDU_HDR, sl, 0x10, &vlen);
        assert(v == NULL);
        v = bbq_tlv(sdu + BBQ_SDU_HDR, sl, 0x11, &vlen); assert(v != NULL && vlen >= 4u && bbq_rd32(v) == 2u);
        v = bbq_tlv(sdu + BBQ_SDU_HDR, sl, 0x12, &vlen); assert(v != NULL && vlen >= 4u && bbq_rd32(v) == 5u);
        v = bbq_tlv(sdu + BBQ_SDU_HDR, sl, 0x13, &vlen); assert(v != NULL && vlen >= 4u && bbq_rd32(v) == 5u);
        v = bbq_tlv(sdu + BBQ_SDU_HDR, sl, 0x15, &vlen); assert(v != NULL && vlen >= 4u && bbq_rd32(v) == 32u);
        v = bbq_tlv(sdu + BBQ_SDU_HDR, sl, 0x16, &vlen); assert(v != NULL && vlen >= 4u && bbq_rd32(v) == 2048u);
        v = bbq_tlv(sdu + BBQ_SDU_HDR, sl, 0x17, &vlen);
        assert(v != NULL && vlen >= 8u && bbq_rd32(v) == 4u && bbq_rd32(v + 4) == 1u);
        v = bbq_tlv(sdu + BBQ_SDU_HDR, sl, 0x1b, &vlen); assert(v != NULL && vlen >= 4u && bbq_rd32(v) == 1u);
        v = bbq_tlv(sdu + BBQ_SDU_HDR, sl, 0x1c, &vlen); assert(v != NULL && vlen >= 4u && bbq_rd32(v) == 2048u);
        (void)off;
    }

    /* Waffle 8 KiB RX pool: wda_dl_max_size=8192 rewrites TLV 0x16 to 8192 cleanly. */
    b.wda_dl_max_size = 8192u;
    r = bbq_host(&b, 0, f, n, out, sizeof out);
    assert(r.action == BBQ_FORWARD && r.rewritten);
    {
        const uint8_t *sdu = out + BBQ_HDR;
        uint32_t sl = bbq_rd16(sdu + 5), vlen = 0;
        const uint8_t *v = bbq_tlv(sdu + BBQ_SDU_HDR, sl, 0x16, &vlen);
        assert(v != NULL && vlen >= 4u && bbq_rd32(v) == 8192u);
    }
    b.wda_dl_max_size = 0u;

    /* Host SET replies go back to the caller independently of bridge format verification. */
    uint32_t rn = wds_rsp(rsp, 0x0301, 0x0020, 1, 0x46, NULL, 0);
    r = bbq_modem(&b, (unsigned)slot, 0, 44, rsp, rn, out, sizeof out);
    assert(r.action == BBQ_REPLY && !memcmp(out + BBQ_HDR, rsp, rn));
    rn = wds_rsp(rsp, 0x0301, 0x0020, 0, 0, NULL, 0);
    r = bbq_modem(&b, (unsigned)slot, 0, 44, rsp, rn, out, sizeof out);
    assert(r.action == BBQ_REPLY && !memcmp(out + BBQ_HDR, rsp, rn));
    assert(bbq_restart(&b, out, sizeof out) != 0u);

    /* One direction alone is insufficient. */
    {
        struct bbq_wda_format fmt;
        uint8_t grsp[64];
        uint32_t gl = 0;
        uint8_t *gt = grsp + BBQ_SDU_HDR;
        gt[gl++] = 0x02; bbq_wr16(gt + gl, 4); gl += 2; bbq_wr16(gt + gl, 0); gl += 2; bbq_wr16(gt + gl, 0); gl += 2;
        gt[gl++] = 0x11; bbq_wr16(gt + gl, 4); gl += 2; bbq_wr32(gt + gl, 2u); gl += 4;
        gt[gl++] = 0x13; bbq_wr16(gt + gl, 4); gl += 2; bbq_wr32(gt + gl, 5u); gl += 4;
        grsp[0] = BBQ_RESPONSE; bbq_wr16(grsp + 1, 1u); bbq_wr16(grsp + 3, BBQ_WDA_GET_DATA_FORMAT); bbq_wr16(grsp + 5, gl);
        assert(bbq_wda_parse_format(grsp, BBQ_SDU_HDR + gl, 1u, &fmt) && !bb_wds_format_verified(&fmt));
        bbq_wr32(gt + 17, 0u); /* dl_agg present but 0: aggregation not built */
        assert(bbq_wda_parse_format(grsp, BBQ_SDU_HDR + gl, 1u, &fmt) && !bb_wds_format_verified(&fmt));
    }
}

static void test_wds_seq(void) {
    /* Sliced encode: exact field layout, QoS TLV absent. */
    uint8_t buf[128];
    uint32_t n = bb_wds_encode_set_format(buf, sizeof(buf), 9u);
    assert(n == 67u && buf[0] == BBQ_REQUEST && bbq_rd16(buf + 1) == 9u && bbq_rd16(buf + 3) == 0x0020u &&
           bbq_rd16(buf + 5) == 60u);
    {
        const uint8_t *u = buf + BBQ_SDU_HDR;
        assert(u[0] == 0x11 && bbq_rd32(u + 3) == 2u);
        assert(u[7] == 0x12 && bbq_rd32(u + 10) == 5u);
        assert(u[14] == 0x13 && bbq_rd32(u + 17) == 5u);
        assert(u[21] == 0x15 && bbq_rd32(u + 24) == 32u);
        assert(u[28] == 0x16 && bbq_rd32(u + 31) == 2048u);
        assert(u[35] == 0x17 && bbq_rd32(u + 38) == 4u && bbq_rd32(u + 42) == 1u);
        assert(u[46] == 0x1b && bbq_rd32(u + 49) == 1u);
        assert(u[53] == 0x1c && bbq_rd32(u + 56) == 2048u);
    }
    assert(bb_wds_encode_set_format(buf, 66u, 9u) == 0u);
    /* Waffle 8 KiB dl_max variant patches TLV 0x16 to 8192 while keeping all other TLVs identical. */
    assert(bb_wds_encode_set_format_dl(buf, sizeof(buf), 9u, 8192u) == 67u);
    assert(buf[BBQ_SDU_HDR + 28u] == 0x16 && bbq_rd32(buf + BBQ_SDU_HDR + 31u) == 8192u);

    /* Step gating: nothing after DPM proceeds unless DPM itself succeeded. */
    assert(bb_wds_seq_decide(BB_WDS_SEQ_DPM, BB_WDS_SEQ_EV_DPM_FAIL) == BB_WDS_SEQ_DONE);
    assert(bb_wds_seq_decide(BB_WDS_SEQ_DPM, BB_WDS_SEQ_EV_TIMEOUT) == BB_WDS_SEQ_DONE);
    int ph = bb_wds_seq_decide(BB_WDS_SEQ_DPM, BB_WDS_SEQ_EV_DPM_OK);
    assert(ph == BB_WDS_SEQ_GET);
    assert(bb_wds_seq_decide(BB_WDS_SEQ_GET, BB_WDS_SEQ_EV_TIMEOUT) == BB_WDS_SEQ_DONE);
    assert(bb_wds_seq_decide(BB_WDS_SEQ_GET, BB_WDS_SEQ_EV_GET_BUILT) == BB_WDS_SEQ_DONE);
    ph = bb_wds_seq_decide(BB_WDS_SEQ_GET, BB_WDS_SEQ_EV_GET_UNBUILT);
    assert(ph == BB_WDS_SEQ_SET);
    assert(bb_wds_seq_decide(BB_WDS_SEQ_SET, BB_WDS_SEQ_EV_TIMEOUT) == BB_WDS_SEQ_DONE);
    ph = bb_wds_seq_decide(BB_WDS_SEQ_SET, BB_WDS_SEQ_EV_SET_DONE);
    assert(ph == BB_WDS_SEQ_VERIFY);
    assert(bb_wds_seq_decide(BB_WDS_SEQ_VERIFY, BB_WDS_SEQ_EV_VERIFY_OK) == BB_WDS_SEQ_DONE);
    assert(bb_wds_seq_decide(BB_WDS_SEQ_VERIFY, BB_WDS_SEQ_EV_VERIFY_FAIL) == BB_WDS_SEQ_DONE);
    assert(bb_wds_seq_decide(BB_WDS_SEQ_VERIFY, BB_WDS_SEQ_EV_TIMEOUT) == BB_WDS_SEQ_DONE);

    /* Only raw IP with the configured framing in both directions is usable. */
    struct bbq_wda_format fmt;
    memset(&fmt, 0, sizeof(fmt));
    fmt.seen = 0x0e; fmt.llp = 2; fmt.ul_agg = 5; fmt.dl_agg = 5;
    assert(bb_wds_format_verified(&fmt) == 1);
    fmt.llp = 1;
    assert(!bb_wds_format_verified(&fmt));
    fmt.llp = 2; fmt.ul_agg = 0;
    assert(!bb_wds_format_verified(&fmt));
    fmt.ul_agg = 5;
    fmt.dl_agg = 0;
    assert(bb_wds_format_verified(&fmt) == 0);
    fmt.dl_agg = 5; fmt.result = 1;
    assert(bb_wds_format_verified(&fmt) == 0);
    fmt.result = 0; fmt.seen = 0;
    assert(bb_wds_format_verified(&fmt) == 0);
}

static void test_wds_bind_rebuild(void) {
    struct bbq_bridge b;
    uint8_t f[256], rsp[256];
    bbq_init(&b, find_server, (void *)0x1234);
    uint32_t n = get_client(f, 1, 0x01);
    struct bbq_result r = bbq_host(&b, 0, f, n, out, sizeof out);
    assert(r.action == BBQ_REPLY && r.slot >= 0);
    uint8_t cid = r.cid;
    int slot = r.slot;

    /* (a) CC-style ep-only BindMux (SDU len 11, no mux TLV): refused locally, nothing forwarded. */
    uint8_t ep_tlvs[11];
    ep_tlvs[0] = 0x10; bbq_wr16(ep_tlvs + 1, 8); bbq_wr32(ep_tlvs + 3, 5u); bbq_wr32(ep_tlvs + 7, 3u);
    n = qmi_request(f, 0x01, cid, 0x0401, 0x00a2, ep_tlvs, sizeof ep_tlvs);
    r = bbq_host(&b, 0, f, n, out, sizeof out);
    assert(r.action == BBQ_REPLY && r.slot == slot && b.client[slot].wds_bind_pending == 0u);
    {
        const uint8_t *rsdu = out + BBQ_HDR;
        uint32_t rvlen = 0;
        const uint8_t *v = bbq_tlv(rsdu + BBQ_SDU_HDR, bbq_rd16(rsdu + 5), 0x02, &rvlen);
        assert(v != NULL && rvlen >= 4u && bbq_rd16(v + 2) == BBQ_WDS_ERR_INVALID_OPERATION);
    }

    /* (b) ep + mux + extra + stripped Apple TLV: canonical rebuild, byte-exact. */
    uint8_t tlvs[64];
    uint32_t tl = 0;
    tlvs[tl++] = 0x10; bbq_wr16(tlvs + tl, 8); tl += 2; bbq_wr32(tlvs + tl, 5u); tl += 4; bbq_wr32(tlvs + tl, 3u); tl += 4;
    tlvs[tl++] = 0x11; bbq_wr16(tlvs + tl, 1); tl += 2; tlvs[tl++] = 2;
    tlvs[tl++] = 0x12; bbq_wr16(tlvs + tl, 4); tl += 2; bbq_wr32(tlvs + tl, 0xdeadbeefu); tl += 4;
    tlvs[tl++] = 0x90; bbq_wr16(tlvs + tl, 2); tl += 2; tlvs[tl++] = 1; tlvs[tl++] = 2;
    n = qmi_request(f, 0x01, cid, 0x0402, 0x00a2, tlvs, tl);
    r = bbq_host(&b, 0, f, n, out, sizeof out);
    assert(r.action == BBQ_FORWARD && r.slot == slot && b.client[slot].wds_pending_mux == 2u &&
           b.client[slot].wds_bind_pending == 1u && b.client[slot].wds_bind_txn == 0x0402u);
    {
        uint8_t exp[64];
        uint32_t e = 0;
        exp[e++] = 0x00; bbq_wr16(exp + e, 0x0402); e += 2; bbq_wr16(exp + e, 0x00a2); e += 2; bbq_wr16(exp + e, 22); e += 2;
        exp[e++] = 0x10; bbq_wr16(exp + e, 8); e += 2; bbq_wr32(exp + e, 4u); e += 4; bbq_wr32(exp + e, 1u); e += 4;
        exp[e++] = 0x11; bbq_wr16(exp + e, 1); e += 2; exp[e++] = 2;
        exp[e++] = 0x12; bbq_wr16(exp + e, 4); e += 2; bbq_wr32(exp + e, 0xdeadbeefu); e += 4;
        assert(r.len == e && memcmp(out + BBQ_HDR, exp, e) == 0);
        assert(bbq_rd16(out + 1) == (uint32_t)(r.len + BBQ_HDR - 1u));
    }
    uint32_t rn = wds_rsp(rsp, 0x0402, 0x00a2, 0, 0, NULL, 0);
    r = bbq_modem(&b, (unsigned)slot, 0, 40, rsp, rn, out, sizeof out);
    assert((r.wds_event & BBQ_WDS_EVT_BIND_OK) != 0 && b.client[slot].wds_mux_id == 2u);

    /* Replay with an exactly sized, read-only input and test the output boundary. */
    const uint8_t exact[] = { 1,16,0,0,1,cid,0,3,4,0xa2,0,4,0,0x11,1,0,3 };
    r = bbq_host(&b, 0, exact, sizeof exact, out, sizeof exact + 10);
    assert(r.action == BBQ_DROP && !b.client[slot].wds_bind_pending);
    r = bbq_host(&b, 0, exact, sizeof exact, out, sizeof exact + 11);
    assert(r.action == BBQ_FORWARD && r.rewritten && r.len == 22 && out[17] == 0x10);
    assert(bbq_rd32(out + 20) == 4 && bbq_rd32(out + 24) == 1);
    /* (c) mux present, endpoint absent: endpoint appended at the end. */
    tl = 0;
    tlvs[tl++] = 0x11; bbq_wr16(tlvs + tl, 1); tl += 2; tlvs[tl++] = 3;
    tlvs[tl++] = 0x12; bbq_wr16(tlvs + tl, 4); tl += 2; bbq_wr32(tlvs + tl, 0x11223344u); tl += 4;
    n = qmi_request(f, 0x01, cid, 0x0403, 0x00a2, tlvs, tl);
    r = bbq_host(&b, 0, f, n, out, sizeof out);
    assert(r.action == BBQ_FORWARD && b.client[slot].wds_pending_mux == 3u);
    {
        assert(r.rewritten);
        const uint8_t *sdu = out + BBQ_HDR;
        uint32_t sl = bbq_rd16(sdu + 5), vlen = 0;
        const uint8_t *v = bbq_tlv(sdu + BBQ_SDU_HDR, sl, 0x10, &vlen);
        assert(v != NULL && vlen >= 8u && bbq_rd32(v) == 4u && bbq_rd32(v + 4) == 1u);
        assert((uint32_t)(v - sdu) == BBQ_SDU_HDR + 4u + 7u + 3u); /* appended after 0x11 and 0x12 */
    }

    /* (d) mux out of range: refused locally. */
    tlvs[3] = 7;
    n = qmi_request(f, 0x01, cid, 0x0404, 0x00a2, tlvs, tl);
    r = bbq_host(&b, 0, f, n, out, sizeof out);
    assert(r.action == BBQ_REPLY && r.slot == slot);

    /* (e) BindDataPort ep-only: rebuilt endpoint, no mux gate. */
    n = qmi_request(f, 0x01, cid, 0x0405, 0x0089, ep_tlvs, sizeof ep_tlvs);
    r = bbq_host(&b, 0, f, n, out, sizeof out);
    assert(r.action == BBQ_FORWARD && r.len == BBQ_SDU_HDR + 11u);
    {
        assert(r.rewritten);
        const uint8_t *sdu = out + BBQ_HDR;
        assert(sdu[BBQ_SDU_HDR] == 0x10 && bbq_rd32(sdu + BBQ_SDU_HDR + 3) == 4u &&
               bbq_rd32(sdu + BBQ_SDU_HDR + 7) == 1u);
    }
}
