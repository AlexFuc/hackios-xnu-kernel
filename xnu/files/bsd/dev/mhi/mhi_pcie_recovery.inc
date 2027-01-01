/* The IPCR worker is the sole consumer of both event rings. Stop polling before
 * detaching QRTR. A successful cold start creates its replacement worker. */
static bool
ipcr_resume(void)
{
	if (!mhi_pcie_endpoint_ready()) {
		return false;
	}
	uint32_t status = rd(bar + MHI_STATUS);
	if (status == UINT32_MAX || (status & MHI_STATUS_SYSERR)) {
		return false;
	}
	if (MHI_STATE(status) == MHI_M2 || MHI_STATE(status) == MHI_M1) {
		doorbell(db.wake, 1);
		return false;
	}
	if (MHI_STATE(status) != MHI_M0 || rd(bar + 0x58) != (uint32_t)ctx_pa ||
	    rd(bar + 0x5c) != (uint32_t)(ctx_pa >> 32)) {
		return false;
	}
	lck_spin_lock(&sleep_lock);
	card_sleep.failed = false;
	bool resumed = card_flush_locked();
	if (resumed) {
		card_sleep.resumptions++;
		doorbell(db.wake, card_sleep.votes != 0);
	} else {
		card_sleep.failed = true;
	}
	lck_spin_unlock(&sleep_lock);
	return resumed;
}

static bool
ipcr_recover(void)
{
	lck_spin_lock(&sleep_lock);
	card_sleep.failures++;
	uint32_t status = card_sleep.last_status;
	bool sys_err = card_sleep.sys_err;
	lck_spin_unlock(&sleep_lock);
	printf("pcie: IPCR paused: MHI status %#x, link active %u, SYS_ERR %u\n",
	    status, mhi_pcie_link_active(), sys_err);
	if (!sys_err) {
		uint64_t start = uptime_ms();
		do {
			if (ipcr_resume()) {
				return true;
			}
			ms(5);
		} while (uptime_ms() - start < WAKE_LIMIT_US / 1000);
	}
	lck_mtx_lock(&ul_lock);
	ipcr_online = false;
	lck_mtx_unlock(&ul_lock);
	annibale_qrtr_attach(NULL);
	if (mhi_pcie_radio()) {
		int error = annibale_lx_recover();
		printf("pcie: WLAN restart returned %d\n", error);
	}
	return false;
}

bool
mhi_pcie_restart(void)
{
	/* lx_stop has drained the station and CE workers. Keep the radio pool and
	 * MSI sink, reclaim the firmware arena only after the device has reset. */
	lck_mtx_lock(&sleep_change);
	if (!mhi_pcie_retrain()) {
		lck_mtx_unlock(&sleep_change);
		return false;
	}
	dma.used = firmware_dma_start;
	firmware_restart = true;
	lck_spin_lock(&sleep_lock);
	memset(&db, 0, sizeof(db));
	card_sleep.wanted = card_sleep.given = card_sleep.link = false;
	card_sleep.failed = card_sleep.sys_err = false;
	card_sleep.votes = 0;
	card_sleep.waiting_since = 0;
	memset(card_sleep.pending, 0, sizeof(card_sleep.pending));
	lck_spin_unlock(&sleep_lock);
	lck_mtx_unlock(&sleep_change);
	return true;
}
