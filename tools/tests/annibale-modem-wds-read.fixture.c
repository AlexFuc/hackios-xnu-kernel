static void check_read_only_wds(void)
{
    const uint8_t registered[] = { 2,4,0,0,0,0,0, 1,6,0,1,0,0,0,1,8 };
    const uint8_t searching[] = { 1,6,0,2,0,0,0,1,8 };
    const uint8_t sub[] = { 2,4,0,0,0,0,0, 0x10,4,0,1,0,0,0 };
    const uint8_t missing[] = { 2,4,0,0,0,0,0 };
    const uint8_t present[] = { 2,4,0,0,0,0,0, 1,1,0,173 };
    const uint8_t bad[] = { 2,4,0,0,0,0,0, 0x10,1,0,1 };
    const uint8_t reject[] = { 2,4,0,1,0,70,0 };
    uint16_t error = 0;
    const uint8_t dont_care[] = {2,4,0,0,0,0,0, 0x10,4,0,0xff,0,0,0};
    const uint8_t unknown[] = {2,4,0,0,0,0,0, 0x10,4,0,0xff,1,0,0};
    assert(!strcmp(modem_wds_diag_result(WDS_DIAG_SUBSCRIPTION,dont_care,sizeof(dont_care),&error),"dont-care"));
    assert(!strcmp(modem_wds_diag_result(WDS_DIAG_SUBSCRIPTION,unknown,sizeof(unknown),&error),"unknown"));
    assert(!strcmp(modem_wds_diag_result(WDS_DIAG_PROFILE,present,sizeof(present),&error),"present"));
    assert(!strcmp(modem_wds_diag_result(WDS_DIAG_SUBSCRIPTION,bad,sizeof(bad),&error),"malformed"));
    assert(!strcmp(modem_wds_diag_result(WDS_DIAG_PROFILE,reject,sizeof(reject),&error),"rejected") && error == 70);

    for (unsigned i = 0; i < 5; i++) {
        sent_count = 0;
        wds_pdp[0].wanted = false;
        wds_pending_txn = wds_pdp[0].pkt_handle = 0;
        modem_bb_arg = modem_no_wds_arg = 0;
        modem_boot_arg = 3;
        modem_wds_manual_arg = 1;
        nas_trace_enabled = true;
        memset(&modem_wds_diag,0,sizeof(modem_wds_diag));
        qmi_slots[SLOT_NAS] = (struct qmi_svc_slot){ .online=true, .port=81 };
        qmi_slots[SLOT_WDS] = (struct qmi_svc_slot){ .online=true, .port=96 };
        nas_trace.role = 1;
        nas_trace.ready = 18 + i;
        nas_trace.serving_ready = 0;
        nas_serving_txn = 1;
        modem_uim_config_arg = 2;
        modem_nas_receive(0,81,2,1,QMI_NAS_GET_SERVING_SYSTEM,registered,sizeof(registered));
        modem_wds_diag_poll();
        assert(!sent_count);

        nas_trace.serving_ready = nas_trace.ready;
        nas_serving_txn = 2;
        modem_uim_config_arg = 1;
        modem_nas_receive(0,81,2,2,QMI_NAS_GET_SERVING_SYSTEM,registered,sizeof(registered));
        modem_wds_diag_poll();
        assert(!sent_count);
        modem_uim_config_arg = 2;
        nas_serving_txn = 3;
        modem_nas_receive(0,81,2,3,QMI_NAS_GET_SERVING_SYSTEM,registered,sizeof(registered));
        modem_wds_diag_poll();
        assert(sent_count == 2 && sent[0] == 0x00b0u && sent[1] == 0x0049u);
        assert(!wds_pending_txn && !wds_pdp[0].pkt_handle && !wds_pdp[0].wanted);
        uint16_t sub_txn = modem_wds_diag.txn[0], profile_txn = modem_wds_diag.txn[1];

        receive_wds(1,96,sub_txn,0x00b0,sub,sizeof(sub));
        receive_wds(0,97,sub_txn,0x00b0,sub,sizeof(sub));
        receive_wds(0,96,profile_txn,0x00b0,sub,sizeof(sub));
        receive_wds_frame(0,96,4,sub_txn,0x00b0,sub,sizeof(sub),false);
        receive_wds_frame(0,96,2,sub_txn,0x00b0,sub,sizeof(sub),true);
        assert(modem_wds_diag.txn[0] == sub_txn && modem_wds_diag.txn[1] == profile_txn);
        if (i == 0) {
            receive_wds(0,96,profile_txn,0x0049,missing,sizeof(missing));
            receive_wds(0,96,sub_txn,0x00b0,sub,sizeof(sub));
        } else if (i == 1) {
            modem_qmi_server_cb((void*)(uintptr_t)SLOT_WDS,false,1,1,0,0,96);
            modem_qmi_server_cb((void*)(uintptr_t)SLOT_WDS,true,1,1,0,0,96);
        } else if (i == 2) {
            now = modem_wds_diag.deadline;
        } else if (i == 3) {
            nas_trace.ready += 100u;
            nas_trace.serving_ready = nas_trace.ready;
            nas_serving_txn = 4;
            modem_nas_receive(0,81,2,4,QMI_NAS_GET_SERVING_SYSTEM,registered,sizeof(registered));
        } else {
            modem_nas_receive(0,81,4,0,QMI_NAS_GET_SERVING_SYSTEM,searching,sizeof(searching));
        }
        receive_wds(0,96,sub_txn,0x00b0,sub,sizeof(sub));
        receive_wds(0,96,profile_txn,0x0049,present,sizeof(present));
        assert(!modem_wds_diag.txn[0] && !modem_wds_diag.txn[1]);
        modem_wds_diag_poll();
        assert(sent_count == 2 && !wds_pending_txn && !wds_pdp[0].pkt_handle);
    }
    puts("PASS: WDS read-only endpoint, READY, matching and timeout");
}

static void check_wds_registration_phases(void)
{
    const uint8_t dms_online[] = {2,4,0,0,0,0,0, 1,1,0,0};
    const uint8_t dms_failed[] = {2,4,0,1,0,70,0, 1,1,0,0};
    const uint8_t registered[] = {2,4,0,0,0,0,0, 1,6,0,1,0,0,0,1,8};
    const uint8_t sub[] = {2,4,0,0,0,0,0, 0x10,4,0,1,0,0,0};
    memset(&modem_wds_diag,0,sizeof(modem_wds_diag));
    nas_trace.ready = nas_trace.serving_ready = 0;
    nas_trace.role = 0;
    modem_status.reg_state = 2;
    modem_wds_manual_arg = 1;
    modem_uim_config_arg = 2;
    modem_boot_arg = 3;
    modem_bb_arg = modem_no_wds_arg = 0;
    wds_pdp[0].wanted = false;
    wds_pdp[0].pkt_handle = wds_pending_txn = 0;
    sent_count = 0;
    qmi_slots[SLOT_DMS] = (struct qmi_svc_slot){.online=true,.port=106};
    qmi_slots[SLOT_NAS] = (struct qmi_svc_slot){.online=true,.port=81};
    qmi_slots[SLOT_WDS] = (struct qmi_svc_slot){.online=true,.port=96};
    modem_wds_diag_poll();
    assert(!sent_count);

    modem_qmi_send(SLOT_DMS,QMI_DMS_GET_OPERATING_MODE,NULL,0);
    uint16_t dms_txn = qmi_slots[SLOT_DMS].next_txn;
    receive_dms(0,107,2,dms_txn,dms_online,sizeof(dms_online));
    receive_dms(0,106,2,dms_txn+1,dms_online,sizeof(dms_online));
    modem_wds_diag_poll();
    assert(!sent_count);
    receive_dms(0,106,2,dms_txn,dms_failed,sizeof(dms_failed));
    receive_dms(0,106,2,dms_txn,dms_online,sizeof(dms_online));
    modem_wds_diag_poll();
    assert(!sent_count);

    modem_qmi_send(SLOT_DMS,QMI_DMS_GET_OPERATING_MODE,NULL,0);
    dms_txn = qmi_slots[SLOT_DMS].next_txn;
    receive_dms(0,106,2,dms_txn,dms_online,sizeof(dms_online));
    modem_wds_diag_poll();
    assert(sent_count == 2 && modem_wds_diag.phase == WDS_DIAG_PRE_REGISTRATION && !nas_trace.ready);
    uint16_t early = modem_wds_diag.txn[0];
    receive_wds(0,96,early,0x00b0,sub,sizeof(sub));
    modem_wds_diag_poll();
    assert(sent_count == 2 && !modem_wds_diag.txn[0]);
    early = modem_wds_diag.txn[1];
    nas_trace.role = 1;
    nas_trace.ready = nas_trace.serving_ready = 18;
    nas_serving_txn = 3;
    modem_nas_receive(0,81,2,3,QMI_NAS_GET_SERVING_SYSTEM,registered,sizeof(registered));
    modem_wds_diag_poll();
    assert(sent_count == 4 && modem_wds_diag.phase == WDS_DIAG_POST_REGISTRATION);
    uint16_t post = modem_wds_diag.txn[1];
    assert(post != early);
    receive_wds(0,96,early,0x0049,sub,sizeof(sub));
    assert(modem_wds_diag.txn[1] == post);
    modem_wds_diag_sent(SLOT_WDS,QMI_WDS_START_NET_IF);
    assert(!modem_wds_diag.txn[0] && !modem_wds_diag.txn[1] && modem_wds_diag.data_started);
    modem_wds_diag_poll();
    assert(sent_count == 4 && !wds_pending_txn && !wds_pdp[0].pkt_handle);

    memset(&modem_wds_diag,0,sizeof(modem_wds_diag));
    nas_trace.ready = 0;
    modem_qmi_send(SLOT_DMS,QMI_DMS_GET_OPERATING_MODE,NULL,0);
    dms_txn = qmi_slots[SLOT_DMS].next_txn;
    receive_dms(0,106,2,dms_txn,dms_online,sizeof(dms_online));
    modem_qmi_server_cb((void*)(uintptr_t)SLOT_DMS,false,2,1,0,0,106);
    modem_qmi_server_cb((void*)(uintptr_t)SLOT_DMS,true,2,1,0,0,106);
    modem_wds_diag_poll();
    assert(!modem_wds_diag.dms_online && sent_count == 4);

    nas_trace.role = 1;
    nas_trace.ready = nas_trace.serving_ready = 24;
    nas_serving_txn = 4;
    modem_nas_receive(0,81,2,4,QMI_NAS_GET_SERVING_SYSTEM,registered,sizeof(registered));
    modem_wds_diag_poll();
    assert(sent_count == 6 && modem_wds_diag.phase == WDS_DIAG_POST_REGISTRATION);
    const uint8_t searching[] = {1,6,0,2,0,0,0,1,8};
    modem_nas_receive(0,81,4,0,QMI_NAS_GET_SERVING_SYSTEM,searching,sizeof(searching));
    modem_qmi_send(SLOT_DMS,QMI_DMS_GET_OPERATING_MODE,NULL,0);
    receive_dms(0,106,2,qmi_slots[SLOT_DMS].next_txn,dms_online,sizeof(dms_online));
    modem_wds_diag_poll();
    assert(sent_count == 6 && modem_wds_diag.phase == WDS_DIAG_IDLE);

    puts("PASS: WDS before and after registration with current DMS and no data call");
}

static void check_short_registration_window(void)
{
    const uint8_t registered[] = {2,4,0,0,0,0,0, 1,6,0,1,0,0,0,1,0x0c};
    const uint8_t searching[] = {1,6,0,2,0,0,0,1,8};
    const uint8_t subscription[] = {2,4,0,0,0,0,0, 0x10,4,0,0xff,0,0,0};
    modem_nas_system_info_arg = 0;
    modem_boot_arg = 3;
    modem_uim_config_arg = 2;
    modem_wds_manual_arg = 1;
    modem_no_wds_arg = 0;
    nas_trace_enabled = true;
    wds_pdp[0].wanted = false;
    modem_status.reg_state = 2;
    qmi_slots[SLOT_NAS] = (struct qmi_svc_slot){.online = true, .port = 85};
    qmi_slots[SLOT_WDS] = (struct qmi_svc_slot){.online = true, .port = 96};
    nas_trace.role = 1;
    nas_trace.ready = 18;
    nas_trace.serving_ready = 17;
    nas_serving_txn = 5;
    modem_nas_receive(0,85,2,5,QMI_NAS_GET_SERVING_SYSTEM,registered,sizeof(registered));
    assert(sent_count == 0 && modem_wds_diag.registered_ready == 0);
    modem_nas_receive(0,85,4,0,QMI_NAS_GET_SERVING_SYSTEM,searching,sizeof(searching));

    nas_trace.serving_ready = nas_trace.ready;
    nas_serving_txn = 6;
    modem_nas_receive(0,84,2,6,QMI_NAS_GET_SERVING_SYSTEM,registered,sizeof(registered));
    modem_nas_receive(0,85,2,7,QMI_NAS_GET_SERVING_SYSTEM,registered,sizeof(registered));
    assert(sent_count == 0 && nas_serving_txn == 6);
    modem_nas_receive(0,85,2,6,QMI_NAS_GET_SERVING_SYSTEM,registered,sizeof(registered));
    assert(modem_wds_diag.registered_ready == 18 && modem_status.reg_state == 1);
    uint16_t subscription_txn = modem_wds_diag.txn[0];
    modem_nas_receive(0,85,4,0,QMI_NAS_GET_SERVING_SYSTEM,searching,sizeof(searching));
    modem_wds_diag_poll();
    assert(sent_count == 2 && sent[0] == 0x00b0u && sent[1] == 0x0049u);
    assert(modem_wds_diag.phase == WDS_DIAG_IDLE && !modem_wds_diag.txn[0] && !modem_wds_diag.txn[1]);
    receive_wds(0,96,subscription_txn,0x00b0,subscription,sizeof(subscription));
    assert(sent_count == 2 && !wds_pending_txn && !wds_pdp[0].pkt_handle);
    puts("PASS: WDS read submitted in a registration window shorter than the worker period");
}

static void check_start_reasons(void)
{
    static const uint8_t only_result[] = {2,4,0,1,0,70,0};
    static const uint8_t reasons[] = {
        2,4,0,1,0,70,0, 0x10,2,0,0x34,0x12, 0x11,4,0,6,0,0xfe,0xff, 0x13,1,0,0x48
    };
    static const uint8_t duplicate[] = {2,4,0,1,0,70,0, 0x10,2,0,4,0, 0x10,2,0,4,0};
    static const uint8_t short_verbose[] = {2,4,0,1,0,70,0, 0x11,2,0,6,0};
    static const uint8_t bad_result[] = {2,5,0,1,0,70,0,0};
    qmi_slots[SLOT_WDS] = (struct qmi_svc_slot){.online=true,.port=96};
    wds_pending_message = QMI_WDS_START_NET_IF;
    wds_pending_txn = 1;
    receive_wds(1,96,1,QMI_WDS_START_NET_IF,reasons,sizeof(reasons));
    receive_wds(0,97,1,QMI_WDS_START_NET_IF,reasons,sizeof(reasons));
    receive_wds(0,96,2,QMI_WDS_START_NET_IF,reasons,sizeof(reasons));
    receive_wds_frame(0,96,4,1,QMI_WDS_START_NET_IF,reasons,sizeof(reasons),false);
    receive_wds(0,96,1,QMI_WDS_GET_RUNTIME_SETTINGS,reasons,sizeof(reasons));
    assert(wds_pending_txn == 1);
    receive_wds(0,96,1,QMI_WDS_START_NET_IF,only_result,sizeof(only_result));
    receive_wds(0,96,1,QMI_WDS_START_NET_IF,reasons,sizeof(reasons));
    assert(wds_pending_txn == 0);
    wds_pending_txn = 2;
    receive_wds(0,96,2,QMI_WDS_START_NET_IF,reasons,sizeof(reasons));
    wds_pending_txn = 3;
    receive_wds(0,96,3,QMI_WDS_START_NET_IF,duplicate,sizeof(duplicate));
    wds_pending_txn = 4;
    receive_wds(0,96,4,QMI_WDS_START_NET_IF,short_verbose,sizeof(short_verbose));
    wds_pending_txn = 5;
    receive_wds(0,96,5,QMI_WDS_START_NET_IF,reasons,sizeof(reasons)-1);
    assert(wds_pending_txn == 5 && !wds_pdp[0].pkt_handle);
    wds_pending_txn = 6;
    receive_wds_frame(0,96,2,6,QMI_WDS_START_NET_IF,reasons,sizeof(reasons),true);
    assert(wds_pending_txn == 6 && !wds_pdp[0].pkt_handle);
    wds_pending_txn = 7;
    receive_wds(0,96,7,QMI_WDS_START_NET_IF,bad_result,sizeof(bad_result));
    assert(wds_pending_txn == 7 && !wds_pdp[0].pkt_handle);
    receive_wds(0,96,7,QMI_WDS_START_NET_IF,only_result,sizeof(only_result));
    assert(!sent_count && !wds_pdp[0].pkt_handle && !ipa_count && !wds_pending_txn);
}
