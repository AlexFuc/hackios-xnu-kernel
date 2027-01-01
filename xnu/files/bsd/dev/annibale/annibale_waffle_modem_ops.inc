#ifndef _ANNIBALE_WAFFLE_MODEM_OPS_INC_
#define _ANNIBALE_WAFFLE_MODEM_OPS_INC_
/* Included by annibale_waffle_modem.inc: Stage-1 preflight, Stage-2 bring-up, safe shutdown & init. */

/* ---- Stage 1: Pure Read-Only Preflight (waffle_modem=1) --------------------------------------------- */

static bool
waffle_modem_run_preflight(void)
{
	bool mem_ok = waffle_modem_check_memory_map();
	uint64_t dtb_fsz = 0, fw_fsz = 0, dtb_span = 0, fw_span = 0;
	uint32_t dtb_segs = 0, fw_segs = 0;

	bool dtb_ok = waffle_modem_probe_mdt("modem_dtb.mdt",
	    WAFFLE_MPSS_DTB_MEM_PHYS, WAFFLE_MPSS_DTB_MEM_SIZE, &dtb_fsz, &dtb_segs, &dtb_span);
	bool fw_ok = waffle_modem_probe_mdt("modem.mdt",
	    WAFFLE_MPSS_FW_MEM_PHYS, WAFFLE_MPSS_FW_MEM_SIZE, &fw_fsz, &fw_segs, &fw_span);
	bool ipa_ok = annibale_fw_exists("ipa_fws.mdt");
	g_waffle_modem.fw_dtb_ok = dtb_ok;
	g_waffle_modem.fw_modem_ok = fw_ok;
	g_waffle_modem.fw_ipa_ok = ipa_ok;
	g_waffle_modem.fw_dtb_span = dtb_span;
	g_waffle_modem.fw_modem_span = fw_span;

	waffle_modem_probe_servreg_jsn();
	unsigned ok_parts = waffle_rmtfs_probe_all_parts();

	/* Read-only SMEM / SMP2P / GLINK / TCSR / IPCC snapshot (zero writes).
	 * Keep ml_io_map() regions mapped once (matching annibale_modem.c) — ml_io_unmap()
	 * requires PAGE_SIZE-aligned ml_io_map_unmappable() mappings. */
	if (smem_base == NULL) {
		smem_base = (volatile uint32_t *)ml_io_map_unmappable(
		    WAFFLE_MPSS_SMEM_PHYS, WAFFLE_MPSS_SMEM_SIZE, VM_WIMG_WCOMB);
	}
	if (ipcc_base == 0) {
		ipcc_base = ml_io_map(WAFFLE_MPSS_IPCC_PHYS, WAFFLE_MPSS_IPCC_SIZE);
	}
	if (tcsr_lock_base == 0) {
		tcsr_lock_base = ml_io_map(WAFFLE_MPSS_TCSR_LOCK_PHYS, 0x1000u);
	}

	uint32_t part_sz = 0, part_cl = 0;
	uint32_t part_off = smem_find_partition(SMEM_HOST_APPS, SMEM_HOST_MPSS, &part_sz, &part_cl);
	uint32_t s_ours_sz = 0, s_theirs_sz = 0, g_desc_sz = 0, g_oq_sz = 0, g_tq_sz = 0;
	uint32_t s_ours = smem_find_mpss_item(ITEM_SMP2P_MPSS_OURS, &s_ours_sz);
	uint32_t s_theirs = smem_find_mpss_item(ITEM_SMP2P_MPSS_THEIRS, &s_theirs_sz);
	uint32_t g_desc = smem_find_mpss_item(ITEM_GLINK_DESCRIPTOR, &g_desc_sz);
	uint32_t g_oq = smem_find_mpss_item(ITEM_GLINK_OUR_QUEUE, &g_oq_sz);
	uint32_t g_tq = smem_find_mpss_item(ITEM_GLINK_THEIR_QUEUE, &g_tq_sz);
	uint32_t smp2p_val = 0, smp2p_flags = 0;
	bool smp2p_present = false;
	if (s_theirs != 0 && s_theirs_sz >= sizeof(struct modem_smp2p_item)) {
		struct modem_smp2p_item item;
		smem_read_bytes(s_theirs, &item, sizeof(item));
		if (item.magic == SMP2P_MAGIC) {
			smp2p_flags = item.flags;
			for (unsigned i = 0; i < item.valid && i < 16u; i++) {
				if (strncmp(item.entry[i].name, "slave-kernel", 16) == 0) {
					smp2p_val = item.entry[i].value;
					smp2p_present = true;
				}
			}
		}
	}
	uint32_t ipcc_id = ipcc_base != 0 ? *(volatile uint32_t *)(ipcc_base + 0x00u) : 0u;
	uint32_t ipcc_ver = ipcc_base != 0 ? *(volatile uint32_t *)(ipcc_base + 0x04u) : 0u;
	uint32_t tcsr_owner = tcsr_lock_base != 0 ? *(volatile uint32_t *)tcsr_lock_base : 0u;
	g_waffle_modem.smem_part_ok = (part_off != 0 && part_sz >= 64u);

	uint64_t sup_dtb = 0, sup_fw = 0;
	int64_t rc_dtb = annibale_tz_pas_is_supported(WAFFLE_MPSS_DTB_PAS_ID, &sup_dtb);
	int64_t rc_fw = annibale_tz_pas_is_supported(WAFFLE_MPSS_FW_PAS_ID, &sup_fw);
	uint32_t a_cx = annibale_cmd_db_lookup("cx.lvl", NULL, NULL);
	uint32_t a_mss = annibale_cmd_db_lookup("mss.lvl", NULL, NULL);
	uint32_t a_ce0 = annibale_cmd_db_lookup("CE0", NULL, NULL);
	uint32_t a_sh0 = annibale_cmd_db_lookup("SH0", NULL, NULL);
	uint32_t a_mc0 = annibale_cmd_db_lookup("MC0", NULL, NULL);

	printf("annibale-modem: waffle preflight mem=%s fw=0x%llx/0x%llx dtb=0x%llx/0x%llx "
	    "dsm=(0x%llx/0x%llx, 0x%llx/0x%llx, 0x%llx/0x%llx)\n", mem_ok ? "ok" : "FAIL",
	    (unsigned long long)WAFFLE_MPSS_FW_MEM_PHYS, (unsigned long long)WAFFLE_MPSS_FW_MEM_SIZE,
	    (unsigned long long)WAFFLE_MPSS_DTB_MEM_PHYS, (unsigned long long)WAFFLE_MPSS_DTB_MEM_SIZE,
	    (unsigned long long)WAFFLE_MPSS_DSM1_MEM_PHYS, (unsigned long long)WAFFLE_MPSS_DSM1_MEM_SIZE,
	    (unsigned long long)WAFFLE_MPSS_DSM2_MEM_PHYS, (unsigned long long)WAFFLE_MPSS_DSM2_MEM_SIZE,
	    (unsigned long long)WAFFLE_MPSS_DSM3_MEM_PHYS, (unsigned long long)WAFFLE_MPSS_DSM3_MEM_SIZE);
	printf("annibale-modem: waffle preflight lowdma=%s rmtfs=0x%llx/0x%x memshare=0x%llx/0x%llx\n",
	    g_waffle_modem.lowdma_ok ? "ok" : "absent",
	    (unsigned long long)g_waffle_modem.lowdma_rmtfs_pa, RMTFS_SHARED_SIZE,
	    (unsigned long long)g_waffle_modem.lowdma_memshare_pa,
	    (unsigned long long)g_waffle_modem.lowdma_memshare_sz);
	printf("annibale-modem: waffle preflight FAT16 dtb=%d(sz=%llu segs=%u span=0x%llx) "
	    "modem=%d(sz=%llu segs=%u span=0x%llx) ipa=%d servreg_inst=%u\n",
	    dtb_ok ? 1 : 0, (unsigned long long)dtb_fsz, dtb_segs, (unsigned long long)dtb_span,
	    fw_ok ? 1 : 0, (unsigned long long)fw_fsz, fw_segs, (unsigned long long)fw_span,
	    ipa_ok ? 1 : 0, g_waffle_modem.servreg_modem_inst);
	printf("annibale-modem: waffle preflight SMEM part=(%#x,%#x,cl=%u) smp2p=(ours=%#x theirs=%#x "
	    "slave=%d val=%#x fl=%#x) glink=(%#x,%#x,%#x) ipcc=(%#x,%#x) tcsr=%#x\n",
	    part_off, part_sz, part_cl, s_ours, s_theirs, smp2p_present ? 1 : 0, smp2p_val, smp2p_flags,
	    g_desc, g_oq, g_tq, ipcc_id, ipcc_ver, tcsr_owner);
	printf("annibale-modem: waffle preflight PAS_IS_SUPPORTED dtb38=(%lld,%#llx) fw4=(%lld,%#llx) "
	    "cmd_db=(cx=%#x mss=%#x ce0=%#x sh0=%#x mc0=%#x)\n",
	    (long long)rc_dtb, (unsigned long long)sup_dtb, (long long)rc_fw, (unsigned long long)sup_fw,
	    a_cx, a_mss, a_ce0, a_sh0, a_mc0);

	g_waffle_modem.preflight_done = true;
	g_waffle_modem.preflight_ok = mem_ok && g_waffle_modem.lowdma_ok && dtb_ok && fw_ok &&
	    ok_parts >= 3u && g_waffle_modem.smem_part_ok;
	waffle_modem_sync_sysctl();
	printf("annibale-modem: waffle stage-1 preflight complete: ok=%d mem=%d lowdma=%d fw_dtb=%d "
	    "fw_modem=%d rmtfs_parts=%u/4 smem_part=%d ufs_wr=%llu\n",
	    g_waffle_modem.preflight_ok ? 1 : 0, mem_ok ? 1 : 0, g_waffle_modem.lowdma_ok ? 1 : 0,
	    dtb_ok ? 1 : 0, fw_ok ? 1 : 0, ok_parts, g_waffle_modem.smem_part_ok ? 1 : 0,
	    (unsigned long long)g_waffle_modem.rmtfs_ro_ufs_wr_cnt);
	return g_waffle_modem.preflight_ok;
}

static void
waffle_modem_preflight_thread(__unused void *arg, __unused wait_result_t wres)
{
	uint8_t probe[RMTFS_SECTOR_SIZE];

	for (unsigned w = 0; w < 50u; w++) {
		if (annibale_ufs_part_read("modemst1", 0u, probe, sizeof(probe)) == 0 ||
		    annibale_fw_exists("modem.mdt")) {
			break;
		}
		modem_sleep_ms(100);
	}
	(void)waffle_modem_run_preflight();
	thread_terminate(current_thread());
}

/* ---- Stage 2: Read-Only RAM Shadow RMTFS + SM8650 PAS Bring-up -------------------------------------- */

static bool
waffle_modem_prepare_stage2(void)
{
	if (!waffle_modem_check_memory_map()) {
		printf("annibale-modem: waffle stage-2 aborted: SM8650 memory map invalid\n");
		return false;
	}
	waffle_modem_probe_servreg_jsn();
	(void)waffle_rmtfs_probe_all_parts();
	modem_dma_arena_init();
	(void)waffle_tz_ensure_unassign_page();

	/* Arm the 4 MiB shared RMTFS buffer (HYP_ASSIGN shared HLOS+MSA) BEFORE booting MPSS. */
	if (!rmtfs_ensure_shared_buf()) {
		printf("annibale-modem: waffle stage-2 aborted: RMTFS 4 MiB shared buffer unavailable\n");
		waffle_modem_sync_sysctl();
		return false;
	}
	unsigned preloaded = waffle_rmtfs_preload_all();
	g_waffle_modem.stage2_armed = true;
	waffle_modem_sync_sysctl();
	printf("annibale-modem: waffle RAM shadow RMTFS armed (rmtfs_pa=%#llx sz=%#x, parts=%u/4, "
	    "UFS writes STRICTLY FORBIDDEN)\n",
	    (unsigned long long)modem_dma_arena.rmtfs_pa, modem_dma_arena.rmtfs_sz, preloaded);
	return true;
}

static bool
waffle_modem_assign_dsm(void)
{
	for (unsigned i = 0; i < WAFFLE_MPSS_DSM_COUNT; i++) {
		if ((g_waffle_modem.dsm_assigned_mask & (1u << i)) != 0u) continue;
		uint64_t res1 = 0;
		int64_t rc = annibale_tz_assign_mem(g_waffle_mpss_dsm[i].phys,
		    g_waffle_mpss_dsm[i].size, MPSS_VMID_MSA, false, &res1);
		printf("annibale-modem: waffle HYP_ASSIGN(excl->MSA) %s(0x%llx/0x%llx)=(%lld,%#llx)\n",
		    g_waffle_mpss_dsm[i].name, (unsigned long long)g_waffle_mpss_dsm[i].phys,
		    (unsigned long long)g_waffle_mpss_dsm[i].size, (long long)rc, (unsigned long long)res1);
		if (rc != 0 || res1 != 0) {
			modem_log_tz_diag();
			waffle_modem_unassign_dsm_to_hlos();
			return false;
		}
		g_waffle_modem.dsm_assigned_mask |= (1u << i);
	}
	mpss_dsm_assigned = (g_waffle_modem.dsm_assigned_mask == WAFFLE_MPSS_DSM_ALL_MASK);
	waffle_modem_sync_sysctl();
	return mpss_dsm_assigned;
}

static bool waffle_pas_shutdown_active(bool send_aoss_off, bool allow_sleep);

static void
waffle_modem_abort_preauth(void)
{
	waffle_modem_unassign_dsm_to_hlos();
	(void)annibale_aoss_send_msg("{class: image, res: load_state, name: modem, val: off}");
	(void)mpss_drop_proxy_votes();
}

static void
waffle_modem_bringup_sequence(void)
{
	extern bool adreno8_init_done;
	extern bool annibale_adsp_is_hw_up(void);
	uint32_t gpu_arg = 0, aud_arg = 0, adsp_arg = 0;
	uint32_t dtb_pas = WAFFLE_MPSS_DTB_PAS_ID, fw_pas = WAFFLE_MPSS_FW_PAS_ID;

	(void)PE_parse_boot_argn("adreno8", &gpu_arg, sizeof(gpu_arg));
	(void)PE_parse_boot_argn("waffle_audio", &aud_arg, sizeof(aud_arg));
	(void)PE_parse_boot_argn("waffle_adsp", &adsp_arg, sizeof(adsp_arg));

	for (unsigned w = 0; gpu_arg != 0u && w < 120u && !adreno8_init_done && !mpss_stopping; w++)
		modem_sleep_ms(100);
	for (unsigned w = 0; w < 50u && !annibale_fw_exists("modem.mdt") && !mpss_stopping; w++)
		modem_sleep_ms(100);
	if (!annibale_fw_exists("modem.mdt") || !annibale_fw_exists("modem_dtb.mdt")) {
		printf("annibale-modem: waffle modem.mdt or modem_dtb.mdt not found on UFS FAT16 modem volume\n");
		return;
	}
	for (unsigned w = 0; (aud_arg == 1u || adsp_arg == 1u) && w < 80u &&
	    !annibale_adsp_is_hw_up() && !mpss_stopping; w++)
		modem_sleep_ms(100);
	if (os_atomic_load(&mpss_stopping, seq_cst)) return;

	lck_mtx_lock(&modem_lock);
	modem_status.state = MODEM_STATE_BOOTING;
	modem_sync_sysctls();
	lck_mtx_unlock(&modem_lock);

	mpss_pas_dtb_authed = mpss_pas_fw_authed = mpss_running = g_waffle_modem.shutdown_done = false;
	bool aoss_ok = annibale_aoss_send_msg("{class: image, res: load_state, name: modem, val: on}");
	uint32_t proxies = mpss_take_proxy_votes();
	printf("annibale-modem: waffle rails cx=%u mss=%u ce0=%u sh0=%u mc0=%u aoss=%u\n",
	    (proxies >> 0) & 1u, (proxies >> 1) & 1u, (proxies >> 2) & 1u,
	    (proxies >> 3) & 1u, (proxies >> 4) & 1u, aoss_ok ? 1u : 0u);

	uint64_t sup_dtb = 0, sup_fw = 0;
	int64_t rc_sup_dtb = annibale_tz_pas_is_supported(dtb_pas, &sup_dtb);
	int64_t rc_sup_fw = annibale_tz_pas_is_supported(fw_pas, &sup_fw);
	printf("annibale-modem: waffle PAS_IS_SUPPORTED pas%u=(%lld,%#llx) pas%u=(%lld,%#llx)\n",
	    dtb_pas, (long long)rc_sup_dtb, (unsigned long long)sup_dtb,
	    fw_pas, (long long)rc_sup_fw, (unsigned long long)sup_fw);

	smp2p_mpss_init_ours();
	mpss_glink_init_preboot();

	/* Assign all 3 SM8650 DSM regions (dsm1, dsm2, qlink_logging) exclusively to VMID_MSS_MSA. */
	if (!waffle_modem_assign_dsm()) {
		waffle_modem_abort_preauth();
		return;
	}
	/* Stage & authenticate modem_dtb.mdt (PAS 38 -> 0x9b000000, 512 KiB). */
	if (!modem_pas_stage("modem_dtb", WAFFLE_MPSS_DTB_PAS_ID, 0u,
	    WAFFLE_MPSS_DTB_MEM_PHYS, WAFFLE_MPSS_DTB_MEM_SIZE, &dtb_pas)) {
		printf("annibale-modem: waffle stage failed (modem_dtb)\n");
		waffle_modem_abort_preauth();
		return;
	}
	uint64_t dtb_res1 = 0;
	int64_t dtb_rc = modem_pas_auth(dtb_pas, &mpss_pas_dtb_authed, &dtb_res1);
	printf("annibale-modem: waffle PAS_AUTH_AND_RESET(modem_dtb, pas=%u) -> rc=%lld res1=%#llx\n",
	    dtb_pas, (long long)dtb_rc, (unsigned long long)dtb_res1);
	if (dtb_rc != 0 || dtb_res1 != 0 || !mpss_pas_dtb_authed) {
		modem_log_tz_diag();
		waffle_modem_abort_preauth();
		return;
	}
	g_waffle_modem.fw_dtb_ok = true;

	/* Stage & authenticate modem.mdt (PAS 4 -> 0x8bc00000, 244 MiB). */
	if (!modem_pas_stage("modem", WAFFLE_MPSS_FW_PAS_ID, 0u,
	    WAFFLE_MPSS_FW_MEM_PHYS, WAFFLE_MPSS_FW_MEM_SIZE, &fw_pas)) {
		printf("annibale-modem: waffle stage failed (modem); shutting down modem_dtb\n");
		(void)waffle_pas_shutdown_active(true, true);
		return;
	}
	uint32_t smp2p_prev = 0;
	(void)smp2p_mpss_read_slave(&smp2p_prev, NULL);
	uint64_t fw_res1 = 0;
	int64_t fw_rc = modem_pas_auth(fw_pas, &mpss_pas_fw_authed, &fw_res1);
	printf("annibale-modem: waffle PAS_AUTH_AND_RESET(modem, pas=%u) -> rc=%lld res1=%#llx\n",
	    fw_pas, (long long)fw_rc, (unsigned long long)fw_res1);

	bool mpss_ready = false, mpss_fatal = false;
	if (fw_rc == 0 && fw_res1 == 0 && mpss_pas_fw_authed) {
		bool saw_slave = false;
		uint32_t last_val = 0, last_flags = 0;

		g_waffle_modem.fw_modem_ok = true;
		for (unsigned ms = 0; ms < 8000u && !mpss_stopping; ms += 50u) {
			uint32_t val = 0, flags = 0;
			if (smp2p_mpss_read_slave(&val, &flags)) {
				if (!saw_slave || val != last_val || flags != last_flags) {
					printf("annibale-modem: waffle SMP2P slave-kernel val=%#x flags=%#x at %u ms\n",
					    val, flags, ms);
					saw_slave = true;
					last_val = val;
					last_flags = flags;
				}
				uint32_t rose = val & ~smp2p_prev;
				smp2p_prev = val;
				if ((rose & SMP2P_MPSS_FATAL) != 0u) {
					mpss_fatal = mpss_crashed = true;
					modem_log_crash_reason();
					break;
				}
				if ((rose & SMP2P_MPSS_READY) != 0u && (val & SMP2P_MPSS_FATAL) == 0u) {
					mpss_ready = mpss_running = true;
					printf("annibale-modem: waffle SM8650 MPSS SMP2P READY in %u ms\n", ms);
					break;
				}
			}
			modem_sleep_ms(50);
		}
		if (!mpss_ready && !mpss_fatal && !mpss_stopping) {
			printf("annibale-modem: waffle MPSS SMP2P READY timeout after 8000 ms (polling continues)\n");
		}
	} else {
		modem_log_tz_diag();
		modem_log_crash_reason();
		(void)waffle_pas_shutdown_active(true, true);
	}
	waffle_modem_sync_sysctl();
}

/* ---- Safe Shutdown & loader_return Quiesce ---------------------------------------------------------- */

static bool
waffle_pas_shutdown_active(bool send_aoss_off, bool allow_sleep)
{
	bool terminal = true, ok = true;

	if (!modem_pas_claim()) {
		return false;
	}
	if (!mpss_pas_fw_authed && !mpss_pas_dtb_authed) {
		if (allow_sleep) {
			waffle_modem_unassign_dsm_to_hlos();
			waffle_modem_unassign_shared_to_hlos();
		}
		bool clean = (g_waffle_modem.dsm_assigned_mask == 0u);
		modem_pas_finish(true);
		waffle_modem_sync_sysctl();
		return clean;
	}
	smp2p_mpss_set_stop();
	if (allow_sleep) {
		modem_sleep_ms(50);
	}
	if (mpss_pas_fw_authed) {
		unsigned max_tries = allow_sleep ? 10u : 1u;
		for (unsigned t = 0; t < max_tries; t++) {
			uint64_t res1 = 0;
			int64_t rc = annibale_tz_pas_shutdown(WAFFLE_MPSS_FW_PAS_ID, &res1, &terminal);
			printf("annibale-modem: waffle PAS_SHUTDOWN(modem, pas=%u, try=%u) -> rc=%lld res1=%#llx\n",
			    WAFFLE_MPSS_FW_PAS_ID, t + 1u, (long long)rc, (unsigned long long)res1);
			if (terminal && rc == 0 && res1 == 0) {
				mpss_pas_fw_authed = false;
				break;
			}
			if (!terminal || !allow_sleep || t + 1u == max_tries) {
				ok = false;
				break;
			}
			modem_sleep_ms(100);
		}
	}
	if (ok && mpss_pas_dtb_authed) {
		uint64_t res1 = 0;
		int64_t rc = annibale_tz_pas_shutdown(WAFFLE_MPSS_DTB_PAS_ID, &res1, &terminal);
		printf("annibale-modem: waffle PAS_SHUTDOWN(modem_dtb, pas=%u) -> rc=%lld res1=%#llx\n",
		    WAFFLE_MPSS_DTB_PAS_ID, (long long)rc, (unsigned long long)res1);
		if (terminal && rc == 0 && res1 == 0) {
			mpss_pas_dtb_authed = false;
		} else {
			ok = false;
		}
	}
	if (ok) {
		if (send_aoss_off) {
			(void)annibale_aoss_send_msg("{class: image, res: load_state, name: modem, val: off}");
			(void)mpss_drop_proxy_votes();
		}
		if (tcsr_lock_base != 0 && *(volatile uint32_t *)tcsr_lock_base == MPSS_SMEM_HWLOCK_OWNER) {
			mmio_wr(tcsr_lock_base, 0u);
		}
		/* DSM/shared TZ unassign uses sleeping SMC retries; only run in graceful thread context.
		 * Late non-sleeping quiesce (after CPUs stop) retains any unreleased DSM until reset. */
		if (allow_sleep) {
			waffle_modem_unassign_dsm_to_hlos();
			waffle_modem_unassign_shared_to_hlos();
			g_waffle_modem.shutdown_done = (g_waffle_modem.dsm_assigned_mask == 0u);
		}
	}
	ok = ok && (g_waffle_modem.dsm_assigned_mask == 0u);
	modem_pas_finish(terminal);
	waffle_modem_sync_sysctl();
	return ok;
}

static void
waffle_modem_stop(void)
{
	if (g_waffle_modem.mode < 2u || os_atomic_xchg(&mpss_stopping, true, seq_cst)) {
		return;
	}
	annibale_ipa_modem_stop();
	if (os_atomic_load(&modem_pas_metadata, seq_cst) != MODEM_PAS_IDLE) {
		return;
	}
	if (!mpss_pas_fw_authed && !mpss_pas_dtb_authed) {
		waffle_modem_unassign_dsm_to_hlos();
		waffle_modem_unassign_shared_to_hlos();
		g_waffle_modem.shutdown_done = true;
		waffle_modem_sync_sysctl();
		return;
	}
	(void)waffle_pas_shutdown_active(true, true);
}

static bool
waffle_modem_return_quiesce(void)
{
	os_atomic_store(&mpss_stopping, true, seq_cst);
	if (g_waffle_modem.mode < 2u) {
		return true;
	}
	return waffle_pas_shutdown_active(false, false) && annibale_ipa_return_safe();
}

static void
waffle_modem_ssr_post_release(bool will_restart)
{
	waffle_modem_unassign_dsm_to_hlos();
	if (!will_restart) {
		waffle_modem_unassign_shared_to_hlos();
	}
	waffle_modem_sync_sysctl();
}

/* ---- Entrypoint on OnePlus 12 (waffle) -------------------------------------------------------------- */

static void
waffle_modem_init(void)
{
	uint32_t mode = 0, qteels = 0;
	thread_t th = THREAD_NULL;
	int major;

	(void)PE_parse_boot_argn("waffle_modem", &mode, sizeof(mode));
	(void)PE_parse_boot_argn("waffle_modem_qteels", &qteels, sizeof(qteels));
	g_waffle_modem.mode = mode;
	g_waffle_modem.qteels_enabled = (qteels == 1u);
	waffle_modem_sync_sysctl();

	if (mode == 0u) {
		printf("annibale-modem: waffle SM8650 MPSS disabled (pass waffle_modem=1 preflight or waffle_modem=2 full)\n");
		return;
	}
	if (mode == 1u) {
		printf("annibale-modem: waffle SM8650 MPSS stage-1 read-only preflight starting (UFS writes forbidden)\n");
		if (kernel_thread_start(waffle_modem_preflight_thread, NULL, &th) == KERN_SUCCESS) {
			thread_deallocate(th);
		}
		return;
	}

	g_waffle_modem.mode = 2u;
	modem_boot_arg = 3u;
	uint32_t waffle_bb = 0, waffle_ipa = 0;
	if (PE_parse_boot_argn("waffle_bb", &waffle_bb, sizeof(waffle_bb)) && waffle_bb == 1u) {
		modem_bb_arg = 1u;
	}
	(void)PE_parse_boot_argn("waffle_ipa", &waffle_ipa, sizeof(waffle_ipa));
	/* Default modem_no_wds=1 on waffle unless waffle_bb=1, waffle_ipa=2, or explicit modem_no_wds=0. */
	modem_no_wds_arg = (modem_bb_arg == 0u && waffle_ipa < 2u) ? 1u : 0u;
	static const struct { const char *key; uint32_t *dst; } u32_args[] = {
		{ "modem_no_wds", &modem_no_wds_arg }, { "modem_nas_subscription", &nas_subscription_arg },
		{ "modem_nas_system_info", &modem_nas_system_info_arg }, { "modem_nas_usage", &modem_nas_usage_arg },
		{ "mpss_diag", &modem_mpss_discovery_arg }, { "modem_nas_trace", &modem_nas_trace_arg },
		{ "modem_pin_verify", &modem_pin_verify_arg }, { "modem_enroll", &modem_enroll_arg },
		{ "modem_uim_config", &modem_uim_config_arg }, { "modem_uim_extended", &modem_uim_extended_arg },
		{ "modem_loc_probe", &modem_loc_probe_arg }, { "modem_wds_manual", &modem_wds_manual_arg },
	};
	for (unsigned i = 0; i < sizeof(u32_args) / sizeof(u32_args[0]); i++) {
		(void)PE_parse_boot_argn(u32_args[i].key, u32_args[i].dst, sizeof(uint32_t));
	}
	if (modem_wds_manual_arg == 1u && modem_no_wds_arg != 1u && modem_bb_arg == 0u) {
		for (unsigned i = 0; i < MODEM_WDS_PDP_COUNT; i++) wds_pdp[i].wanted = false;
		wds_refresh = WDS_REFRESH_UIM;
	}

	major = cdevsw_add(-1, &modem_cdevsw);
	if (major < 0 || devfs_make_node(makedev(major, 0), DEVFS_CHAR, UID_ROOT, GID_WHEEL,
	    0666, "annibale-modem") == NULL) {
		printf("annibale-modem: waffle failed to create /dev/annibale-modem\n");
	}
	modem_sync_sysctls();
	waffle_modem_sync_sysctl();

	if (modem_bb_arg != 0u) {
		annibale_bb_start();
	}
	if (kernel_thread_start(modem_worker_thread, NULL, &th) == KERN_SUCCESS) {
		thread_deallocate(th);
	}
	printf("annibale-modem: waffle SM8650 initialized (remoteproc-mss@04080000, dtb=0x%llx, "
	    "mpss=0x%llx, waffle_modem=2, UFS=read-only)\n",
	    (unsigned long long)WAFFLE_MPSS_DTB_MEM_PHYS,
	    (unsigned long long)WAFFLE_MPSS_FW_MEM_PHYS);
}


#endif /* _ANNIBALE_WAFFLE_MODEM_OPS_INC_ */
