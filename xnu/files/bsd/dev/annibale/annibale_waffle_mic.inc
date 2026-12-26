/*
 * OnePlus 12 (waffle, SM8650) microphone capture driver:
 * WCD9395 analog codec -> VA SoundWire v2.1 (swr2 @ 0x06D30000) ->
 * LPASS TX Macro (0x06AE0000) -> CODEC_DMA-LPAIF_RXTX-TX-3 -> AudioReach Capture.
 *
 * Included by annibale_mic.c; never runs on REDMI K90 (!annibale_platform_is_waffle()).
 * Gated on waffle by boot-arg waffle_mic=1..4 (default 0 = completely inactive):
 *   waffle_mic=1 : Read-only PRM + MMIO survey (TLMM, LPI TLMM, VA/TX Macro, VA SWR v2.1)
 *   waffle_mic=2 : RPMh supplies + WCD9395 reset + LPI SWR pins + SWR v2.1 enum + Chip ID read
 *   waffle_mic=3 : Full timed self-test capture (waffle_mic_secs=N, default 5 s) with integer RMS/dBFS
 *   waffle_mic=4 : Production iOS microphone (/dev/annibale-mic + /dev/annibale-audio read())
 */

#include "annibale_waffle_mic_hw.inc"

/* AudioReach & Capture Ring state */
static int16_t *wmic_ring;
static uint32_t wmic_ring_head;
static uint32_t wmic_ring_tail;
static uint32_t wmic_open_clients;
static uint32_t wmic_graphs_opened;
static bool wmic_graphs_started;
static bool wmic_hw_up;
static int wmic_cap_error;
static uint64_t wmic_last_block_ns;
static volatile uint64_t wmic_last_read_ns;
static volatile uint32_t wmic_inflight_mask;
static uint32_t wmic_ready_slots[MIC_SLOTS];
static uint32_t wmic_ready_bytes[MIC_SLOTS];
static uint32_t wmic_ready_head;
static uint32_t wmic_ready_tail;
static uint32_t wmic_ready_mask;
static bool wmic_primed;
static volatile bool wmic_async_failed;
extern kern_return_t kernel_thread_start_priority(thread_continue_t continuation, void *parameter,
    integer_t priority, thread_t *new_thread);
static volatile uint8_t *wmic_slot_dma_va;
static uint64_t wmic_slot_dsp_base;
static uint32_t wmic_slot_map_handle;

/* Acoustic & transport telemetry (all integer, zero FPU) */
static uint32_t wmic_swgain = 1u;       /* waffle_mic_swgain=1..16 (default 1 = 0 dB; relies on 24-bit HW PGA+TX_DEC gain for zero quantization loss) */
static int32_t  wmic_dc_prev_x;
static int64_t  wmic_dc_prev_y;         /* Q12 fixed-point DC-blocker state (zero FPU, no LSB deadzone) */
static uint32_t wmic_sent_cnt;
static uint32_t wmic_done_cnt;
static uint32_t wmic_err_cnt;
static uint32_t wmic_last_bytes;
static uint32_t wmic_win_frames;
static uint32_t wmic_win_nonzero;
static uint32_t wmic_win_peak;
static int64_t  wmic_win_sum;
static uint64_t wmic_win_sum_sq;
static uint32_t wmic_tot_frames;
static uint32_t wmic_tot_nonzero;
static uint32_t wmic_tot_peak;

/* ---- Integer Acoustic Math & ADSP Readiness --------------------------------------------------- */

/* Exact integer floor(sqrt(n)) for RMS computation without FPU. */
static uint32_t
wmic_isqrt64(uint64_t n)
{
	uint64_t x = 0;
	uint64_t bit = 1ULL << 62;

	while (bit > n) {
		bit >>= 2;
	}
	while (bit != 0) {
		if (n >= x + bit) {
			n -= x + bit;
			x = (x >> 1) + bit;
		} else {
			x >>= 1;
		}
		bit >>= 2;
	}
	return (uint32_t)x;
}

/*
 * Approximate -20 * log10(rms / 32768) in tenths of a dB (e.g. 245 => -24.5 dBFS).
 * Pure integer math; returns 960 (-96.0 dBFS) when rms == 0.
 */
static uint32_t
wmic_rms_below_fs_tenths(uint32_t rms)
{
	/* -20 * log10((16 + i) / 32) in tenths of a dB, for i = 0..16 */
	static const uint16_t frac_db10[17] = {
		60, 55, 50, 45, 41, 37, 32, 28, 25, 21, 18, 14, 11, 8, 5, 3, 0
	};
	if (rms == 0u) {
		return 960u;
	}
	if (rms >= 32768u) {
		return 0u;
	}
	uint32_t octaves = 0;
	uint32_t scaled = rms;
	while (scaled < 16384u) {
		scaled <<= 1;
		octaves++;
	}
	/* Now scaled is in [16384, 32767], representing 16384 * (16..32)/16. */
	uint32_t idx = (scaled - 16384u) >> 10; /* 0..15 */
	if (idx > 15u) {
		idx = 15u;
	}
	/* Each octave below full-scale is 6.0206 dB (60206 / 10000). */
	uint32_t db10 = (octaves * 602u + 5u) / 10u + frac_db10[idx];
	return db10 > 960u ? 960u : db10;
}

/*
 * On waffle, check ADSP HW up + AudioReach DMA buffer mapped (map_handle != 0).
 * Do NOT gate on annibale_audio_reach_is_active(), which is false when speakers are idle.
 */
static bool
wmic_dsp_ready(void)
{
	volatile uint8_t *va = NULL;
	uint64_t pa = 0, dsp = 0;
	uint32_t handle = 0;

	return annibale_adsp_is_hw_up() &&
	    annibale_audio_reach_dma_info(&va, &pa, &dsp, &handle) &&
	    va != NULL && handle != 0;
}

static bool
wmic_wait_dsp_ready(uint32_t timeout_ms)
{
	for (uint32_t waited = 0; waited < timeout_ms; waited += 50u) {
		if (wmic_dsp_ready()) {
			wsay("[step 0] ADSP + AudioReach DMA ready after %u ms\n", waited);
			return true;
		}
		wmic_sleep_ms(50u);
	}
	wsay("[step 0 FAIL] ADSP/AudioReach DMA not ready after %u ms (adsp_up=%d; pair waffle_mic= with waffle_audio=1)\n",
	    timeout_ms, annibale_adsp_is_hw_up() ? 1 : 0);
	return false;
}

/* ---- AudioReach Capture Graph (SG_MIC 0x4007 -> SG_CAPTURE 0x4003) ----------------------------- */

static bool
wmic_open_graphs(void)
{
	static const struct mic_mod mic_mods[] = {
		{ MOD_CODEC_DMA_SOURCE, IID_MIC_SOURCE, 0u, 1u }
	};
	static const struct mic_mod cap_mods[] = {
		{ MOD_RD_SHMEM, IID_CAP_SHMEM, 1u, 0u },
		{ MOD_PCM_ENC,  IID_CAP_ENC,   1u, 1u },
		{ MOD_PCM_CNV,  IID_CAP_CNV,   1u, 1u },
		{ MOD_MFC,      IID_CAP_MFC,   1u, 1u }
	};
	static const struct mic_link cap_links[] = {
		{ IID_MIC_SOURCE, IID_CAP_MFC },
		{ IID_CAP_MFC,    IID_CAP_CNV },
		{ IID_CAP_CNV,    IID_CAP_ENC },
		{ IID_CAP_ENC,    IID_CAP_SHMEM }
	};
	struct mic_pkt p;
	uint32_t ch_mask = 1u << wmic_cur_dec();

	mpkt_graph_open(&p, SG_MIC, 1u, mic_mods, 1u, NULL, 0u);
	if (!annibale_audio_reach_send_cmd(p.buf, p.len, "WMIC OPEN SG_MIC (0x4007)", NULL, NULL, 0u)) {
		return false;
	}
	wmic_graphs_opened |= 1u;

	/* Matches OnePlus 12 acdb_cal.acdb SG 0xb0000003 / 0xb0000033 (no DMA_DATA_ALIGN) */
	mpkt_begin(&p, OUR_MIC_PORT, APM_IID, OP_SET_CFG);
	uint32_t cmd = mpkt_cmd_begin(&p);
	uint32_t at = mpkt_param_begin(&p, IID_MIC_SOURCE, 0x08001063u); /* CODEC_DMA_INTF_CFG */
	mpkt_put32(&p, wmic_lpaif);
	mpkt_put32(&p, wmic_intf);
	mpkt_put32(&p, ch_mask);
	mpkt_param_end(&p, at);
	at = mpkt_param_begin(&p, IID_MIC_SOURCE, 0x08001018u); /* HW_EP_FRAME_SIZE_FACTOR */
	mpkt_put32(&p, 1u);
	mpkt_param_end(&p, at);
	at = mpkt_param_begin(&p, IID_MIC_SOURCE, 0x08001017u); /* HW_EP_MF */
	mpkt_put32(&p, MIC_RATE);
	mpkt_put16(&p, 16u);
	mpkt_put16(&p, 1u);
	mpkt_put32(&p, 1u);
	mpkt_param_end(&p, at);
	at = mpkt_param_begin(&p, IID_MIC_SOURCE, PARAM_ID_HW_EP_POWER_MODE_CFG);
	mpkt_put32(&p, wmic_pmode);
	mpkt_param_end(&p, at);
	mpkt_cmd_end(&p, cmd);
	mpkt_finish(&p);
	if (!annibale_audio_reach_send_cmd(p.buf, p.len, "WMIC SET_CFG MIC_SOURCE", NULL, NULL, 0u)) {
		return false;
	}

	mpkt_graph_open(&p, SG_CAPTURE, 1u, cap_mods, 4u, cap_links, 4u);
	if (!annibale_audio_reach_send_cmd(p.buf, p.len, "WMIC OPEN SG_CAPTURE (0x4003)", NULL, NULL, 0u)) {
		return false;
	}
	wmic_graphs_opened |= 2u;

	mpkt_begin(&p, OUR_MIC_PORT, APM_IID, OP_SET_CFG);
	cmd = mpkt_cmd_begin(&p);
	at = mpkt_param_begin(&p, IID_CAP_MFC, 0x08001024u); /* MFC_OUTPUT_MEDIA_FORMAT */
	mpkt_put32(&p, MIC_RATE);
	mpkt_put16(&p, 16u);
	mpkt_put16(&p, 1u);
	mpkt_put16(&p, 1u); /* PCM_CHANNEL_FL */
	mpkt_put16(&p, 0u);
	mpkt_param_end(&p, at);
	mpkt_cmd_end(&p, cmd);
	mpkt_finish(&p);
	if (!annibale_audio_reach_send_cmd(p.buf, p.len, "WMIC SET_CFG CAP_MFC", NULL, NULL, 0u)) {
		return false;
	}

	mpkt_begin(&p, OUR_MIC_PORT, APM_IID, OP_SET_CFG);
	cmd = mpkt_cmd_begin(&p);
	static const uint32_t pcm_iids[2] = { IID_CAP_CNV, IID_CAP_ENC };
	for (unsigned i = 0; i < 2u; i++) {
		at = mpkt_param_begin(&p, pcm_iids[i], 0x08001008u);
		mpkt_put32(&p, 1u); mpkt_put32(&p, 0x09001000u); mpkt_put32(&p, 17u);
		mpkt_put16(&p, 16u); mpkt_put16(&p, 1u); mpkt_put16(&p, 16u); mpkt_put16(&p, 15u);
		mpkt_put16(&p, 1u);  mpkt_put16(&p, 1u); mpkt_put16(&p, 0u);  mpkt_put16(&p, 1u);
		mpkt_put8(&p, 1u);
		mpkt_param_end(&p, at);
	}
	mpkt_cmd_end(&p, cmd);
	mpkt_finish(&p);
	if (!annibale_audio_reach_send_cmd(p.buf, p.len, "WMIC SET_CFG CAP_CNV & ENC", NULL, NULL, 0u)) {
		return false;
	}

	wsay("[step 3e OK] AudioReach capture graphs opened (lpaif=%u intf=%u ch_mask=%#x pmode=%u)\n",
	    wmic_lpaif, wmic_intf, ch_mask, wmic_pmode);
	return true;
}

static void
wmic_close_graphs(void)
{
	if ((wmic_graphs_opened & 2u) != 0u) {
		(void)mic_graph_cmd(OP_GRAPH_CLOSE, SG_CAPTURE, "WMIC CLOSE SG_CAPTURE");
	}
	if ((wmic_graphs_opened & 1u) != 0u) {
		(void)mic_graph_cmd(OP_GRAPH_CLOSE, SG_MIC, "WMIC CLOSE SG_MIC");
	}
	wmic_graphs_opened = 0u;
}

static bool
wmic_hw_up_all(void)
{
	if (wmic_hw_up) {
		return true;
	}
	if (!wmic_dsp_ready() || !wmic_map_mmio()) {
		return false;
	}
	if (!wmic_prm_on() ||
	    !wmic_rpmh_supplies_on() ||
	    !wmic_pins_on()) {
		return false;
	}
	wmic_wcd_reset_pulse();
	if (!wmic_macro_clocks_on() ||
	    !wmic_swrm_on() ||
	    !wmic_enum_wcd9395() ||
	    !wmic_probe_chip_id() ||
	    !wmic_wcd9395_init() ||
	    !wmic_adc_enable() ||
	    !wmic_datapath_on() ||
	    !wmic_tx_dec_on()) {
		return false;
	}
	wmic_hw_up = true;
	return true;
}

static void
wmic_hw_down_all(void)
{
	wmic_tx_dec_off();
	wmic_adc_disable();
	wmic_swrm_off();
	wmic_macro_clocks_off();
	wmic_pins_restore();
	wmic_wcd_reset_restore();
	wmic_prm_off();
	/* Shared RPMh rails (ldob15/bobb1/ldoc3) stay voted on to avoid disrupting other consumers. */
	wmic_hw_up = false;
}

static volatile bool wmic_stopping;

static bool
wmic_start_pipeline(void)
{
	if (wmic_graphs_started) {
		return true;
	}
	bool hw_was_up = wmic_hw_up;
	if (!wmic_hw_up_all()) {
		wmic_hw_down_all();
		return false;
	}
	if (hw_was_up) {
		wmic_tx_dec_apply_gain(wmic_dec_idx, true);
	}
	if (wmic_graphs_opened != 3u) {
		if (!wmic_open_graphs()) {
			wmic_close_graphs();
			wmic_hw_down_all();
			return false;
		}
	}
	if (wmic_ring_lock != NULL) {
		lck_spin_lock(wmic_ring_lock);
		wmic_dc_prev_x = 0;
		wmic_dc_prev_y = 0;
		lck_spin_unlock(wmic_ring_lock);
	} else {
		wmic_dc_prev_x = 0;
		wmic_dc_prev_y = 0;
	}
	if (!mic_graph_cmd_retry(OP_GRAPH_PREPARE, SG_MIC, "WMIC PREPARE SG_MIC") ||
	    !mic_graph_cmd_retry(OP_GRAPH_PREPARE, SG_CAPTURE, "WMIC PREPARE SG_CAPTURE") ||
	    !mic_graph_cmd_retry(OP_GRAPH_START, SG_CAPTURE, "WMIC START SG_CAPTURE") ||
	    !mic_graph_cmd_retry(OP_GRAPH_START, SG_MIC, "WMIC START SG_MIC")) {
		wmic_close_graphs();
		wmic_hw_down_all();
		return false;
	}
	__atomic_store_n(&wmic_async_failed, false, __ATOMIC_RELEASE);
	__atomic_store_n(&wmic_stopping, false, __ATOMIC_RELEASE);
	wmic_graphs_started = true;
	wsay("[step 3f OK] AudioReach SG_MIC (0x4007) & SG_CAPTURE (0x4003) RUNNING\n");
	return true;
}

static void
wmic_stop_pipeline(bool close_and_hw_down)
{
	__atomic_store_n(&wmic_stopping, true, __ATOMIC_RELEASE);
	if (wmic_graphs_started) {
		wsay("capture stop summary: sent=%u done=%u err=%u frames=%u peak=%u nonzero=%u/%u\n",
		    wmic_sent_cnt, wmic_done_cnt, wmic_err_cnt,
		    wmic_tot_frames, wmic_tot_peak, wmic_tot_nonzero, wmic_tot_frames);
		(void)mic_graph_cmd(OP_GRAPH_STOP, SG_CAPTURE, "WMIC STOP SG_CAPTURE");
		(void)mic_graph_cmd(OP_GRAPH_STOP, SG_MIC, "WMIC STOP SG_MIC");
		wmic_graphs_started = false;
	}
	if (close_and_hw_down) {
		wmic_close_graphs();
		wmic_hw_down_all();
	}
	if (wmic_ring_lock != NULL) {
		lck_spin_lock(wmic_ring_lock);
		wmic_inflight_mask = 0u;
		wmic_ready_head = 0u;
		wmic_ready_tail = 0u;
		wmic_ready_mask = 0u;
		wmic_primed = false;
		wmic_ring_head = 0u;
		wmic_ring_tail = 0u;
		lck_spin_unlock(wmic_ring_lock);
	}
	__atomic_store_n(&wmic_async_failed, false, __ATOMIC_RELEASE);
	wmic_last_block_ns = 0u;
	thread_wakeup((event_t)__DEVOLATILE(void *, &wmic_inflight_mask));
}

/* ---- Async 4-slot DMA Submission, Harvesting & GPR Completion Handler -------------------------- */

static bool
wmic_queue_slot_async(uint32_t slot, volatile uint8_t *dma_va, uint64_t dsp_base, uint32_t map_handle)
{
	struct mic_pkt p;
	uint64_t slot_addr = dsp_base + MIC_OFFSET + (uint64_t)slot * MIC_PERIOD_BYTES;

	__builtin_arm_dsb(0xf);
	mpkt_begin(&p, OUR_MIC_PORT, IID_CAP_SHMEM, OP_READ_BUF);
	mpkt_put32(&p, (uint32_t)slot_addr);
	mpkt_put32(&p, (uint32_t)(slot_addr >> 32));
	mpkt_put32(&p, map_handle);
	mpkt_put32(&p, MIC_PERIOD_BYTES);
	mpkt_put32(&p, 0u);
	mpkt_put32(&p, 0u);
	mpkt_put32(&p, 0u);
	mpkt_put32(&p, 0u);
	mpkt_finish(&p);

	lck_spin_lock(wmic_ring_lock);
	wmic_slot_dma_va = dma_va;
	wmic_slot_dsp_base = dsp_base;
	wmic_slot_map_handle = map_handle;
	wmic_inflight_mask |= (1u << slot);
	lck_spin_unlock(wmic_ring_lock);

	if (!annibale_adsp_gpr_send(p.buf, p.len, 0u, NULL, NULL, 0u)) {
		lck_spin_lock(wmic_ring_lock);
		wmic_inflight_mask &= ~(1u << slot);
		lck_spin_unlock(wmic_ring_lock);
		return false;
	}
	lck_spin_lock(wmic_ring_lock);
	wmic_sent_cnt++;
	lck_spin_unlock(wmic_ring_lock);
	return true;
}

static void
wmic_harvest_period(uint32_t slot, volatile uint8_t *dma_va, uint32_t valid_bytes)
{
	int16_t mono[MIC_PERIOD_FRAMES];
	int16_t stereo[MIC_PERIOD_FRAMES * 2u];
	uint32_t n = valid_bytes / (uint32_t)sizeof(int16_t);

	if (dma_va == NULL || n == 0u || n > MIC_PERIOD_FRAMES) {
		return;
	}
	volatile int16_t *hw = (volatile int16_t *)(volatile void *)(dma_va + MIC_OFFSET + slot * MIC_PERIOD_BYTES);
	uint32_t peak = 0u, nz = 0u;
	int64_t  sum = 0;
	uint64_t sum_sq = 0;
	int32_t  gain = (int32_t)wmic_swgain;
	int32_t  prev_x = wmic_dc_prev_x;
	int64_t  prev_y = wmic_dc_prev_y;

	__builtin_arm_dmb(0xf);
	for (uint32_t i = 0; i < n; i++) {
		int32_t x = (int32_t)hw[i];
		/* 1-pole Q12 integer DC-blocker (R = 253/256, fc ~90 Hz @ 48 kHz; zero FPU) + saturating makeup gain */
		int64_t y_q12 = ((int64_t)(x - prev_x) << 12) + (prev_y * 253) / 256;
		prev_x = x;
		prev_y = y_q12;

		int64_t prod = y_q12 * (int64_t)gain;
		int64_t scaled = (prod + (prod >= 0 ? 2048 : -2048)) / 4096;
		if (scaled > 32767) {
			scaled = 32767;
		} else if (scaled < -32768) {
			scaled = -32768;
		}
		int16_t s = (int16_t)scaled;
		mono[i] = s;
		int32_t sv = (int32_t)s;
		uint32_t mag = (sv < 0) ? (uint32_t)(-sv) : (uint32_t)sv;
		if (mag > peak) peak = mag;
		if (s != 0) nz++;
		sum += sv;
		sum_sq += (uint64_t)mag * (uint64_t)mag;
	}
	wmic_dc_prev_x = prev_x;
	wmic_dc_prev_y = prev_y;

	lck_spin_lock(wmic_ring_lock);
	if (wmic_ring != NULL) {
		for (uint32_t i = 0; i < n; i++) {
			if ((wmic_ring_head - wmic_ring_tail) >= MIC_RING_SAMPLES) {
				wmic_ring_tail++;
			}
			wmic_ring[wmic_ring_head & MIC_RING_MASK] = mono[i];
			wmic_ring_head++;
		}
	}
	wmic_last_bytes = valid_bytes;
	wmic_win_frames += n;
	wmic_win_nonzero += nz;
	if (peak > wmic_win_peak) wmic_win_peak = peak;
	wmic_win_sum += sum;
	wmic_win_sum_sq += sum_sq;
	wmic_tot_frames += n;
	wmic_tot_nonzero += nz;
	if (peak > wmic_tot_peak) wmic_tot_peak = peak;
	lck_spin_unlock(wmic_ring_lock);

	if (annibale_audio_recording_mic()) {
		for (uint32_t i = 0; i < n; i++) {
			stereo[2u * i]      = mono[i];
			stereo[2u * i + 1u] = mono[i];
		}
		annibale_audio_record_fed(stereo, n);
	}
}

static void
wmic_drain_ready_slots(volatile uint8_t *dma_va)
{
	for (;;) {
		uint32_t slot = 0u, bytes = 0u;

		lck_spin_lock(wmic_ring_lock);
		if (wmic_ready_head == wmic_ready_tail) {
			lck_spin_unlock(wmic_ring_lock);
			break;
		}
		uint32_t idx = wmic_ready_tail % MIC_SLOTS;
		slot = wmic_ready_slots[idx];
		bytes = wmic_ready_bytes[idx];
		wmic_ready_tail++;
		lck_spin_unlock(wmic_ring_lock);

		if (wmic_graphs_started && !__atomic_load_n(&wmic_stopping, __ATOMIC_ACQUIRE)) {
			wmic_harvest_period(slot, dma_va, bytes);
		}
		/* Keep inflight bit set until CPU finishes reading the DMA slot so ADSP cannot overwrite it mid-harvest. */
		lck_spin_lock(wmic_ring_lock);
		wmic_ready_mask &= ~(1u << slot);
		wmic_inflight_mask &= ~(1u << slot);
		lck_spin_unlock(wmic_ring_lock);
	}
}

static bool
waffle_mic_gpr_event(uint32_t src_port, uint32_t dst_port, uint32_t opcode,
    const void *payload, uint32_t len)
{
	if (wmic_mode < 3u || wmic_ring_lock == NULL) {
		return false;
	}
	if (dst_port != OUR_MIC_PORT) {
		return false;
	}
	if (src_port != IID_CAP_SHMEM || opcode != OP_READ_BUF_DONE) {
		static uint32_t stray_cnt;
		if (wmic_inflight_mask != 0u && stray_cnt < 16u) {
			uint32_t w0 = 0, w1 = 0;
			if (payload != NULL && len >= 8u) {
				memcpy(&w0, payload, 4u);
				memcpy(&w1, (const uint8_t *)payload + 4u, 4u);
			}
			stray_cnt++;
			wsay("stray GPR: src=%#x dst=%#x op=%#x len=%u w0=%#x w1=%#x\n",
			    src_port, dst_port, opcode, len, w0, w1);
		}
		return false;
	}
	if (payload == NULL || len < 56u) {
		__atomic_store_n(&wmic_async_failed, true, __ATOMIC_RELEASE);
		lck_spin_lock(wmic_ring_lock);
		wmic_err_cnt++;
		lck_spin_unlock(wmic_ring_lock);
		thread_wakeup((event_t)__DEVOLATILE(void *, &wmic_inflight_mask));
		return true;
	}

	uint32_t words[14];
	memcpy(words, payload, sizeof(words));

	lck_spin_lock(wmic_ring_lock);
	uint64_t dsp_base = wmic_slot_dsp_base;
	uint32_t map_handle = wmic_slot_map_handle;
	uint32_t mask = wmic_inflight_mask;
	lck_spin_unlock(wmic_ring_lock);

	uint64_t cap_base = dsp_base + MIC_OFFSET;
	uint64_t done_addr = ((uint64_t)words[2] << 32) | words[1];
	bool addr_ok = (done_addr >= cap_base) &&
	    (done_addr < cap_base + (uint64_t)MIC_SLOTS * MIC_PERIOD_BYTES) &&
	    (((done_addr - cap_base) % MIC_PERIOD_BYTES) == 0ULL);
	uint32_t slot = addr_ok ? (uint32_t)((done_addr - cap_base) / MIC_PERIOD_BYTES) : 0u;

	if (__atomic_load_n(&wmic_stopping, __ATOMIC_ACQUIRE) || !wmic_graphs_started) {
		/* Ignore flushed OP_READ_BUF_DONE completions arriving during/after OP_GRAPH_STOP. */
		if (addr_ok) {
			lck_spin_lock(wmic_ring_lock);
			wmic_ready_mask &= ~(1u << slot);
			wmic_inflight_mask &= ~(1u << slot);
			lck_spin_unlock(wmic_ring_lock);
		}
		thread_wakeup((event_t)__DEVOLATILE(void *, &wmic_inflight_mask));
		return true;
	}

	if (!addr_ok || (mask & (1u << slot)) == 0u || words[0] != 0u ||
	    words[3] != map_handle || words[4] > MIC_PERIOD_BYTES ||
	    (words[4] % sizeof(int16_t)) != 0u || words[13] != 0u) {
		wsay("RD_SHMEM refused: st=%#x addr=%#x:%#x h=%#x(ours %#x) sz=%u w13=%#x mask=%#x\n",
		    words[0], words[2], words[1], words[3], map_handle, words[4], words[13], mask);
		__atomic_store_n(&wmic_async_failed, true, __ATOMIC_RELEASE);
		lck_spin_lock(wmic_ring_lock);
		wmic_err_cnt++;
		if (addr_ok) {
			wmic_ready_mask &= ~(1u << slot);
			wmic_inflight_mask &= ~(1u << slot);
		}
		lck_spin_unlock(wmic_ring_lock);
		thread_wakeup((event_t)__DEVOLATILE(void *, &wmic_inflight_mask));
		return true;
	}

	/* Enqueue completed slot for waffle-mic worker instead of harvesting under glink_rx_lock. */
	lck_spin_lock(wmic_ring_lock);
	if ((wmic_ready_mask & (1u << slot)) == 0u && (wmic_ready_head - wmic_ready_tail) < MIC_SLOTS) {
		uint32_t idx = wmic_ready_head % MIC_SLOTS;
		wmic_ready_slots[idx] = slot;
		wmic_ready_bytes[idx] = words[4];
		wmic_ready_head++;
		wmic_ready_mask |= (1u << slot);
		wmic_done_cnt++;
	} else {
		wmic_err_cnt++;
		__atomic_store_n(&wmic_async_failed, true, __ATOMIC_RELEASE);
	}
	lck_spin_unlock(wmic_ring_lock);
	thread_wakeup((event_t)__DEVOLATILE(void *, &wmic_inflight_mask));
	return true;
}

static void
wmic_log_window_stats(uint32_t sec_idx, uint32_t sec_total)
{
	uint32_t frames, nz, peak, done, err;
	int64_t  sum;
	uint64_t sum_sq;

	lck_spin_lock(wmic_ring_lock);
	frames = wmic_win_frames;
	nz     = wmic_win_nonzero;
	peak   = wmic_win_peak;
	sum    = wmic_win_sum;
	sum_sq = wmic_win_sum_sq;
	done   = wmic_done_cnt;
	err    = wmic_err_cnt;
	wmic_win_frames = 0u;
	wmic_win_nonzero = 0u;
	wmic_win_peak = 0u;
	wmic_win_sum = 0;
	wmic_win_sum_sq = 0ULL;
	lck_spin_unlock(wmic_ring_lock);

	uint32_t rms = (frames > 0u) ? wmic_isqrt64(sum_sq / (uint64_t)frames) : 0u;
	uint32_t db10 = wmic_rms_below_fs_tenths(rms);
	int32_t  mean = (frames > 0u) ? (int32_t)(sum / (int64_t)frames) : 0;

	if (sec_total > 0u) {
		wsay("[sec %u/%u] done=%u err=%u frames=%u peak=%u rms=%u (~-%u.%u dBFS) mean=%d nonzero=%u/%u\n",
		    sec_idx, sec_total, done, err, frames, peak, rms,
		    db10 / 10u, db10 % 10u, mean, nz, frames);
	} else {
		wsay("[live] done=%u err=%u frames=%u peak=%u rms=%u (~-%u.%u dBFS) mean=%d nonzero=%u/%u\n",
		    done, err, frames, peak, rms, db10 / 10u, db10 % 10u, mean, nz, frames);
	}
}

/* ---- /dev/annibale-mic & /dev/annibale-audio read() Interface on Waffle ------------------------ */

static bool
wmic_capture_wanted(void)
{
	if (!annibale_adsp_is_hw_up()) {
		return false;
	}
	if (wmic_open_clients > 0u || annibale_audio_recording_mic()) {
		return true;
	}
	uint64_t last = __atomic_load_n(&wmic_last_read_ns, __ATOMIC_ACQUIRE);
	if (last == 0ULL) {
		return false;
	}
	uint64_t now_ns = 0;
	absolutetime_to_nanoseconds(mach_absolute_time(), &now_ns);
	return now_ns > last && (now_ns - last) < 3ULL * NSEC_PER_SEC;
}

static bool
waffle_mic_is_active(void)
{
	return wmic_graphs_started;
}

static int
waffle_mic_read(struct uio *uio, int ioflag)
{
	int16_t chunk[1024];
	int error = 0;
	bool nonblock = (ioflag & IO_NDELAY) != 0;
	bool moved_any = false;

	if (wmic_mode < 4u || wmic_ring == NULL || wmic_ring_lock == NULL) {
		return ENXIO;
	}

	uint64_t read_ns = 0;
	absolutetime_to_nanoseconds(mach_absolute_time(), &read_ns);
	__atomic_store_n(&wmic_last_read_ns, read_ns, __ATOMIC_RELEASE);

	/* Resource transitions own wmic_lock and may take time. A
	 * nonblocking reader must not wait for the transition itself. */
	if (nonblock) {
		if (!lck_mtx_try_lock(&wmic_lock)) {
			return EAGAIN;
		}
	} else {
		lck_mtx_lock(&wmic_lock);
	}
	if (!wmic_graphs_started) {
		if (wmic_cap_error != 0) {
			/* Allow automatic recovery rather than permanently locking out /dev/annibale-audio readers. */
			wmic_cap_error = 0;
		}
		if (nonblock) {
			/* Never run synchronous WCD9395/SoundWire/GPR bring-up on CoreAudio's non-blocking IO thread. */
			lck_mtx_unlock(&wmic_lock);
			thread_wakeup((event_t)&wmic_open_clients);
			return EAGAIN;
		}
		if (!wmic_start_pipeline()) {
			lck_mtx_unlock(&wmic_lock);
			return EIO;
		}
	} else if (wmic_cap_error != 0) {
		lck_mtx_unlock(&wmic_lock);
		return EIO;
	}
	lck_mtx_unlock(&wmic_lock);

	user_ssize_t total_req = uio_resid(uio);
	if (!nonblock && total_req >= 2) {
		uint64_t now_ns = 0;
		absolutetime_to_nanoseconds(mach_absolute_time(), &now_ns);
		uint64_t req_samples = (uint64_t)total_req / sizeof(int16_t);
		uint64_t need_ns = (req_samples * NSEC_PER_SEC) / MIC_RATE;
		uint64_t prev_ns = wmic_last_block_ns;
		if (prev_ns != 0ULL && now_ns < prev_ns + need_ns) {
			uint64_t wait_ns = (prev_ns + need_ns) - now_ns;
			if (wait_ns > 100ULL * NSEC_PER_MSEC) {
				wait_ns = 20ULL * NSEC_PER_MSEC;
			}
			wmic_sleep_us((uint32_t)(wait_ns / 1000ULL));
			absolutetime_to_nanoseconds(mach_absolute_time(), &now_ns);
		}
		wmic_last_block_ns = now_ns;
	}

	while (uio_resid(uio) >= (user_ssize_t)sizeof(int16_t)) {
		user_ssize_t bytes = uio_resid(uio);
		if (bytes > (user_ssize_t)sizeof(chunk)) {
			bytes = (user_ssize_t)sizeof(chunk);
		}
		bytes -= bytes % (user_ssize_t)sizeof(int16_t);
		uint32_t want = (uint32_t)(bytes / (user_ssize_t)sizeof(int16_t));
		uint32_t take = 0u;

		lck_spin_lock(wmic_ring_lock);
		uint32_t avail = wmic_ring_head - wmic_ring_tail;
		if (nonblock) {
			if (!wmic_primed) {
				if (avail < 2u * MIC_PERIOD_FRAMES) {
					lck_spin_unlock(wmic_ring_lock);
					if (!moved_any) {
						error = EAGAIN;
					}
					break;
				}
				wmic_primed = true;
			}
			take = (avail < want) ? avail : want;
			for (uint32_t i = 0; i < take; i++) {
				chunk[i] = wmic_ring[wmic_ring_tail & MIC_RING_MASK];
				wmic_ring_tail++;
			}
		} else {
			take = want;
			for (uint32_t i = 0; i < want; i++) {
				if (wmic_ring_tail != wmic_ring_head) {
					chunk[i] = wmic_ring[wmic_ring_tail & MIC_RING_MASK];
					wmic_ring_tail++;
				} else {
					chunk[i] = 0;
				}
			}
		}
		lck_spin_unlock(wmic_ring_lock);

		if (nonblock && take == 0u) {
			if (!moved_any) {
				error = EAGAIN;
			}
			break;
		}
		error = uiomove((caddr_t)chunk, (int)(take * (uint32_t)sizeof(int16_t)), uio);
		if (error != 0) {
			break;
		}
		moved_any = true;
		if (nonblock && take < want) {
			break;
		}
	}
	return error;
}

static int
wmic_cdev_open(__unused dev_t dev, __unused int flags, __unused int devtype, struct proc *p)
{
	char who[32] = "?";
	if (p != NULL) {
		proc_name(proc_selfpid(), who, sizeof(who));
	}
	lck_mtx_lock(&wmic_lock);
	if (wmic_ring == NULL) {
		lck_mtx_unlock(&wmic_lock);
		return ENXIO;
	}
	if (wmic_open_clients == 0u) {
		lck_spin_lock(wmic_ring_lock);
		wmic_primed = false;
		lck_spin_unlock(wmic_ring_lock);
	}
	if (wmic_open_clients == 0u && wmic_cap_error != 0) {
		wmic_stop_pipeline(false);
		wmic_cap_error = 0;
	}
	wmic_open_clients++;
	wsay("open: pid=%d (%s) clients=%u (async bring-up)\n", proc_selfpid(), who, wmic_open_clients);
	lck_mtx_unlock(&wmic_lock);
	thread_wakeup((event_t)&wmic_open_clients);
	return 0;
}

static int
wmic_cdev_close(__unused dev_t dev, __unused int flags, __unused int devtype, struct proc *p)
{
	char who[32] = "?";
	if (p != NULL) {
		proc_name(proc_selfpid(), who, sizeof(who));
	}
	lck_mtx_lock(&wmic_lock);
	if (wmic_open_clients > 0u) {
		wmic_open_clients--;
	}
	wsay("close: pid=%d (%s) clients=%u rec=%d\n",
	    proc_selfpid(), who, wmic_open_clients, annibale_audio_recording_mic() ? 1 : 0);
	if (wmic_open_clients == 0u && !annibale_audio_recording_mic()) {
		__atomic_store_n(&wmic_last_read_ns, 0ULL, __ATOMIC_RELEASE);
		wmic_stop_pipeline(false);
		wmic_cap_error = 0;
	}
	lck_mtx_unlock(&wmic_lock);
	thread_wakeup((event_t)&wmic_open_clients);
	return 0;
}

static int
wmic_cdev_read(__unused dev_t dev, struct uio *uio, int ioflag)
{
	return waffle_mic_read(uio, ioflag);
}

static const struct cdevsw waffle_mic_cdevsw = {
	.d_open     = wmic_cdev_open,
	.d_close    = wmic_cdev_close,
	.d_read     = wmic_cdev_read,
	.d_write    = eno_rdwrt,
	.d_ioctl    = eno_ioctl,
	.d_stop     = eno_stop,
	.d_reset    = eno_reset,
	.d_select   = eno_select,
	.d_mmap     = eno_mmap,
	.d_strategy = eno_strat,
	.d_type     = 0
};

/* ---- Staged Worker Thread (Stages 1..3 Self-Tests & Stage 4 Production Feeder) ----------------- */

static void
wmic_run_stage1(void)
{
	if (!wmic_wait_dsp_ready(15000u)) {
		return;
	}
	lck_mtx_lock(&wmic_lock);
	bool ok = wmic_map_mmio() && wmic_prm_on();
	if (ok) {
		wmic_probe_dump_mmio();
	}
	wmic_prm_off();
	lck_mtx_unlock(&wmic_lock);
	wsay("[stage 1 %s] read-only PRM + MMIO probe complete\n", ok ? "PASS" : "FAIL");
}

static void
wmic_run_stage2(void)
{
	if (!wmic_wait_dsp_ready(15000u)) {
		return;
	}
	lck_mtx_lock(&wmic_lock);
	bool ok = wmic_map_mmio() &&
	    wmic_prm_on() &&
	    wmic_rpmh_supplies_on() &&
	    wmic_pins_on();
	if (ok) {
		wmic_wcd_reset_pulse();
		ok = wmic_macro_clocks_on() &&
		    wmic_swrm_on() &&
		    wmic_enum_wcd9395() &&
		    wmic_probe_chip_id();
	}
	wmic_hw_down_all();
	lck_mtx_unlock(&wmic_lock);
	wsay("[stage 2 %s] WCD9395 power/reset/SWR v2.1 enum/ChipID complete\n", ok ? "PASS" : "FAIL");
}

static void
wmic_run_stage3(void)
{
	if (!wmic_wait_dsp_ready(15000u)) {
		return;
	}
	uint32_t secs = (wmic_secs == 0u) ? 5u : (wmic_secs > 120u ? 120u : wmic_secs);
	uint32_t target_periods = secs * (MIC_RATE / MIC_PERIOD_FRAMES); /* 50 periods/sec */

	lck_spin_lock(wmic_ring_lock);
	wmic_sent_cnt = 0u;
	wmic_done_cnt = 0u;
	wmic_err_cnt = 0u;
	wmic_last_bytes = 0u;
	wmic_win_frames = 0u;
	wmic_win_nonzero = 0u;
	wmic_win_peak = 0u;
	wmic_win_sum = 0;
	wmic_win_sum_sq = 0ULL;
	wmic_tot_frames = 0u;
	wmic_tot_nonzero = 0u;
	wmic_tot_peak = 0u;
	wmic_ready_head = 0u;
	wmic_ready_tail = 0u;
	wmic_ready_mask = 0u;
	wmic_primed = false;
	lck_spin_unlock(wmic_ring_lock);

	lck_mtx_lock(&wmic_lock);
	if (!wmic_start_pipeline()) {
		lck_mtx_unlock(&wmic_lock);
		wsay("[stage 3 FAIL] pipeline start failed\n");
		return;
	}
	lck_mtx_unlock(&wmic_lock);

	uint32_t slot = 0u, last_done = 0u, stall_ticks = 0u, next_log_done = 50u, sec_idx = 0u;
	bool failed = false;

	while (annibale_adsp_is_hw_up()) {
		volatile uint8_t *dma_va = NULL;
		uint64_t dma_pa = 0, dsp_addr = 0;
		uint32_t map_handle = 0;

		lck_mtx_lock(&wmic_lock);
		if (__atomic_load_n(&wmic_async_failed, __ATOMIC_ACQUIRE) ||
		    !annibale_audio_reach_dma_info(&dma_va, &dma_pa, &dsp_addr, &map_handle) ||
		    map_handle == 0u) {
			failed = true;
			lck_mtx_unlock(&wmic_lock);
			break;
		}
		wmic_drain_ready_slots(dma_va);
		lck_spin_lock(wmic_ring_lock);
		uint32_t mask = wmic_inflight_mask;
		uint32_t done = wmic_done_cnt;
		lck_spin_unlock(wmic_ring_lock);
		if (done >= target_periods) {
			lck_mtx_unlock(&wmic_lock);
			break;
		}
		for (uint32_t i = 0; i < MIC_SLOTS; i++) {
			uint32_t s = (slot + i) % MIC_SLOTS;
			if ((mask & (1u << s)) != 0u) {
				continue;
			}
			if (!wmic_queue_slot_async(s, dma_va, dsp_addr, map_handle)) {
				failed = true;
				break;
			}
			slot = (s + 1u) % MIC_SLOTS;
			lck_spin_lock(wmic_ring_lock);
			mask = wmic_inflight_mask;
			lck_spin_unlock(wmic_ring_lock);
		}
		lck_mtx_unlock(&wmic_lock);
		if (failed) {
			break;
		}

		if (done >= next_log_done) {
			sec_idx++;
			wmic_log_window_stats(sec_idx, secs);
			next_log_done += 50u;
		}
		if (done != last_done) {
			last_done = done;
			stall_ticks = 0u;
		} else if (++stall_ticks >= 40u) { /* ~1 s without completion */
			wsay("[stage 3 FAIL] capture DMA stalled at done=%u sent=%u mask=%#x\n",
			    done, wmic_sent_cnt, mask);
			failed = true;
			break;
		}

		assert_wait_timeout((event_t)__DEVOLATILE(void *, &wmic_inflight_mask),
		    THREAD_INTERRUPTIBLE, 25u, NSEC_PER_MSEC);
		lck_spin_lock(wmic_ring_lock);
		bool can_step = (wmic_ready_head != wmic_ready_tail) ||
		    (__builtin_popcount(wmic_inflight_mask) < (int)MIC_SLOTS) ||
		    (wmic_done_cnt >= target_periods) ||
		    __atomic_load_n(&wmic_async_failed, __ATOMIC_ACQUIRE);
		lck_spin_unlock(wmic_ring_lock);
		if (can_step) {
			clear_wait(current_thread(), THREAD_AWAKENED);
		} else {
			thread_block(THREAD_CONTINUE_NULL);
		}
	}

	if (wmic_win_frames > 0u) {
		wmic_log_window_stats(sec_idx + 1u, secs);
	}
	lck_mtx_lock(&wmic_lock);
	wmic_stop_pipeline(true);
	lck_mtx_unlock(&wmic_lock);

	bool pass = !failed && wmic_done_cnt >= target_periods && wmic_err_cnt == 0u;
	wsay("[stage 3 %s] route=%s dec=%u done=%u/%u err=%u frames=%u peak=%u nonzero=%u/%u\n",
	    pass ? "PASS" : "FAIL", wmic_cur_route()->name, (unsigned)wmic_cur_dec(),
	    wmic_done_cnt, target_periods, wmic_err_cnt,
	    wmic_tot_frames, wmic_tot_peak, wmic_tot_nonzero, wmic_tot_frames);
}

static void
wmic_run_stage4(void)
{
	uint32_t slot = 0u, last_done = 0u, stall_ticks = 0u, next_log_done = 50u;

	wsay("[stage 4] production feeder active (%s, dec=%u, lpaif=%u intf=%u)\n",
	    wmic_cur_route()->name, (unsigned)wmic_cur_dec(), wmic_lpaif, wmic_intf);
	for (;;) {
		if (wmic_capture_wanted()) {
			lck_mtx_lock(&wmic_lock);
			if (wmic_cap_error != 0) {
				wmic_cap_error = 0;
			}
			if (!wmic_graphs_started) {
				__atomic_store_n(&wmic_stopping, false, __ATOMIC_RELEASE);
				if (!wmic_start_pipeline()) {
					lck_mtx_unlock(&wmic_lock);
					wmic_sleep_ms(100u);
					continue;
				}
			}
			if (__atomic_load_n(&wmic_async_failed, __ATOMIC_ACQUIRE)) {
				wmic_stop_pipeline(false);
				wmic_cap_error = EIO;
				lck_mtx_unlock(&wmic_lock);
				wsay("capture DMA completion failed; stopped\n");
				continue;
			}
			volatile uint8_t *dma_va = NULL;
			uint64_t dma_pa = 0, dsp_addr = 0;
			uint32_t map_handle = 0;
			if (!annibale_audio_reach_dma_info(&dma_va, &dma_pa, &dsp_addr, &map_handle) ||
			    map_handle == 0u) {
				wmic_stop_pipeline(false);
				wmic_cap_error = EIO;
				lck_mtx_unlock(&wmic_lock);
				continue;
			}
			wmic_drain_ready_slots(dma_va);

			lck_spin_lock(wmic_ring_lock);
			uint32_t mask = wmic_inflight_mask;
			uint32_t done = wmic_done_cnt;
			lck_spin_unlock(wmic_ring_lock);

			bool failed = false;
			for (uint32_t i = 0; i < MIC_SLOTS && wmic_graphs_started; i++) {
				uint32_t s = (slot + i) % MIC_SLOTS;
				if ((mask & (1u << s)) != 0u) {
					continue;
				}
				if (!wmic_queue_slot_async(s, dma_va, dsp_addr, map_handle)) {
					wmic_stop_pipeline(false);
					wmic_cap_error = EIO;
					failed = true;
					break;
				}
				slot = (s + 1u) % MIC_SLOTS;
				lck_spin_lock(wmic_ring_lock);
				mask = wmic_inflight_mask;
				lck_spin_unlock(wmic_ring_lock);
			}
			lck_mtx_unlock(&wmic_lock);
			if (failed) {
				continue;
			}

			if (done >= next_log_done) {
				wmic_log_window_stats(0u, 0u);
				next_log_done = done + 250u; /* every 5 s in production */
			}
			uint32_t inflight = (uint32_t)__builtin_popcount(mask);
			if (inflight == 0u || done != last_done) {
				last_done = done;
				stall_ticks = 0u;
			} else if (++stall_ticks >= 40u) {
				lck_mtx_lock(&wmic_lock);
				wmic_stop_pipeline(false);
				wmic_cap_error = EIO;
				lck_mtx_unlock(&wmic_lock);
				wsay("capture DMA stalled; stopped\n");
				stall_ticks = 0u;
				continue;
			}

			assert_wait_timeout((event_t)__DEVOLATILE(void *, &wmic_inflight_mask),
			    THREAD_INTERRUPTIBLE, 25u, NSEC_PER_MSEC);
			lck_spin_lock(wmic_ring_lock);
			bool can_step = (wmic_ready_head != wmic_ready_tail) ||
			    (__builtin_popcount(wmic_inflight_mask) < (int)MIC_SLOTS) ||
			    __atomic_load_n(&wmic_async_failed, __ATOMIC_ACQUIRE);
			lck_spin_unlock(wmic_ring_lock);
			if (can_step || !wmic_capture_wanted()) {
				clear_wait(current_thread(), THREAD_AWAKENED);
			} else {
				thread_block(THREAD_CONTINUE_NULL);
			}
		} else {
			lck_mtx_lock(&wmic_lock);
			if (wmic_graphs_started) {
				wmic_stop_pipeline(!annibale_adsp_is_hw_up());
			}
			lck_mtx_unlock(&wmic_lock);
			last_done = wmic_done_cnt;
			stall_ticks = 0u;
			assert_wait_timeout((event_t)&wmic_open_clients, THREAD_INTERRUPTIBLE, 250u, NSEC_PER_MSEC);
			if (wmic_capture_wanted()) {
				clear_wait(current_thread(), THREAD_AWAKENED);
			} else {
				thread_block(THREAD_CONTINUE_NULL);
			}
		}
	}
}

static void
waffle_mic_thread(void *arg __unused, wait_result_t w __unused)
{
	if (wmic_mode == 1u) {
		wmic_run_stage1();
	} else if (wmic_mode == 2u) {
		wmic_run_stage2();
	} else if (wmic_mode == 3u) {
		wmic_run_stage3();
	} else if (wmic_mode >= 4u) {
		wmic_run_stage4();
	}
	thread_terminate(current_thread());
}

static void
waffle_mic_init(void)
{
	wmic_mode = 0u;
	wmic_dec_override = 0xffffffffu;
	(void)PE_parse_boot_argn("waffle_mic", &wmic_mode, sizeof(wmic_mode));
	if (wmic_mode == 0u) {
		wsay("disabled (pass waffle_mic=1..4 with waffle_audio=1 to enable)\n");
		return;
	}
	(void)PE_parse_boot_argn("waffle_mic_sel",    &wmic_sel,          sizeof(wmic_sel));
	(void)PE_parse_boot_argn("waffle_mic_dec",    &wmic_dec_override, sizeof(wmic_dec_override));
	(void)PE_parse_boot_argn("waffle_mic_gain",   &wmic_gain,         sizeof(wmic_gain));
	(void)PE_parse_boot_argn("waffle_mic_dgain",  &wmic_dgain_db,     sizeof(wmic_dgain_db));
	(void)PE_parse_boot_argn("waffle_mic_swgain", &wmic_swgain,       sizeof(wmic_swgain));
	if (wmic_swgain == 0u) {
		wmic_swgain = 1u;
	} else if (wmic_swgain > 16u) {
		wmic_swgain = 16u;
	}
	(void)PE_parse_boot_argn("waffle_mic_clk",    &wmic_clk_khz,      sizeof(wmic_clk_khz));
	(void)PE_parse_boot_argn("waffle_mic_si",     &wmic_si_override,  sizeof(wmic_si_override));
	(void)PE_parse_boot_argn("waffle_mic_lane",   &wmic_lane_override, sizeof(wmic_lane_override));
	(void)PE_parse_boot_argn("waffle_mic_adcmode",&wmic_adcmode_override, sizeof(wmic_adcmode_override));
	(void)PE_parse_boot_argn("waffle_mic_lpaif",  &wmic_lpaif,        sizeof(wmic_lpaif));
	(void)PE_parse_boot_argn("waffle_mic_intf",   &wmic_intf,         sizeof(wmic_intf));
	(void)PE_parse_boot_argn("waffle_mic_pmode",  &wmic_pmode,        sizeof(wmic_pmode));
	(void)PE_parse_boot_argn("waffle_mic_secs",   &wmic_secs,         sizeof(wmic_secs));
	(void)PE_parse_boot_argn("waffle_mic_adc",    &wmic_adc_on,       sizeof(wmic_adc_on));
	(void)PE_parse_boot_argn("waffle_mic_norpmh", &wmic_norpmh,       sizeof(wmic_norpmh));

	wsay("init waffle_mic=%u route=%s dec=%u gain=%udB dgain=%ddB swgain=%ux clk=%ukHz lpaif=%u intf=%u pmode=%u adc=%u\n",
	    wmic_mode, wmic_cur_route()->name, (unsigned)wmic_cur_dec(),
	    wmic_gain, wmic_dgain_db, wmic_swgain, wmic_clk_khz, wmic_lpaif, wmic_intf, wmic_pmode, wmic_adc_on);

	if (wmic_ring_lock == NULL) {
		wmic_ring_lock = lck_spin_alloc_init(&wmic_lck_grp, LCK_ATTR_NULL);
	}
	if (wmic_mode >= 3u && wmic_ring == NULL) {
		wmic_ring = kalloc_data(MIC_RING_SAMPLES * sizeof(int16_t), Z_WAITOK | Z_ZERO);
	}
	if (wmic_mode >= 4u) {
		int major = cdevsw_add(-1, &waffle_mic_cdevsw);
		if (major < 0 || devfs_make_node(makedev(major, 0), DEVFS_CHAR, UID_ROOT, GID_WHEEL,
		    0666, "annibale-mic") == NULL) {
			wsay("warning: failed to register /dev/annibale-mic\n");
		} else {
			wsay("registered /dev/annibale-mic (major %d)\n", major);
		}
	}

	thread_t th;
	if (kernel_thread_start_priority(waffle_mic_thread, NULL, 92, &th) == KERN_SUCCESS) {
		thread_set_thread_name(th, "waffle-mic");
		thread_deallocate(th);
	}
}
