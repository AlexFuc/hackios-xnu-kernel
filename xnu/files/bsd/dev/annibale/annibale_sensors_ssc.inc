/*
 * Native ADSP QMI SNS_CLIENT (service 400 / 0x190, node 5) client for ambient_light, proximity
 * and accel.
 *
 * Uses annibale_qrtr directly (independent of Wi-Fi MHI transport setup) to:
 *   1. Look up service 400 (QMI_SNS_CLIENT, v1 inst 0) over ADSP SMEM GLINK IPCRTR.
 *   2. Query SUIDs via SNS_SUID_REQ (msg_id 512) with register_updates set, as the Android
 *      sensors HAL's suid_lookup does.  SNS_CLIENT comes up before the sensors registry has
 *      loaded, so the first SUID events carry no SUID; the SUID sensor sends another event for a
 *      data type when sensors of that type register, and that event drives the subscription.
 *   3. Subscribe: ambient_light and proximity with SNS_STD_ON_CHANGE_CONFIG (514), accel with
 *      SNS_STD_SENSOR_CONFIG (513) at SSC_MOTION_RATE_F32.
 *   4. Decode SNS_STD_SENSOR_EVENT (1025) and SNS_PROXIMITY_EVENT (769) without floating-point
 *      instructions and feed sensor_state.  Message id 768 is SNS_SUID_EVENT only when it comes
 *      from the SUID sensor (SUID 0xabab...); from a physical sensor it is
 *      SNS_STD_SENSOR_PHYSICAL_CONFIG_EVENT, the stream configuration the sensor settled on.
 * After SNS_CLIENT goes away (ADSP restart) the SUIDs are forgotten and looked up again.
 *
 * Included by annibale_sensors.c.
 */

#include <sys/annibale_qrtr.h>
#include <arm/annibale_mach_timebase.h>

#define QMI_SVC_SNS_CLIENT              400u    /* 0x0190 */
#define QMI_SNS_CLIENT_REQ              0x0020u
#define QMI_SNS_CLIENT_RESP             0x0020u
#define QMI_SNS_CLIENT_REPORT_IND       0x0021u
#define QMI_SNS_CLIENT_JUMBO_IND        0x0022u

#define QMI_HDR_TYPE_REQ                0u
#define QMI_HDR_TYPE_RESP               2u
#define QMI_HDR_TYPE_IND                4u
#define QMI_HDR_LEN                     7u

#define SNS_STD_CLIENT_PROCESSOR_APSS   1u      /* 0=SSC, 1=APSS */
#define SNS_CLIENT_DELIVERY_WAKEUP      0u

#define SNS_SUID_LOOKUP_LOW             0xababababababababULL
#define SNS_SUID_LOOKUP_HIGH            0xababababababababULL
#define SNS_SUID_MSGID_REQ              512u
#define SNS_SUID_MSGID_EVENT            768u
#define SNS_CLIENT_MSGID_DISABLE        10u     /* ends the stream of the SUID it is sent to; no payload */
#define SNS_STD_SENSOR_MSGID_CONFIG     513u
#define SNS_STD_SENSOR_MSGID_ON_CHANGE  514u
#define SNS_STD_SENSOR_MSGID_PHYS_CFG   768u    /* from a physical sensor's SUID */
#define SSC_WAFFLE_MAG_RATE_F32         0x42480000u /* 50 Hz */
#define SNS_MAG_CAL_MSGID_EVENT         1022u
#define SSC_MOTION_RATE_F32              0x41a00000u /* 20.0 Hz, sns_std_sensor_config.sample_rate (mag 20 Hz, K90 IMU) */
#define SSC_IMU_RATE_F32                 0x43480000u /* 200.0 Hz, waffle accel/gyro for ARKit/Measure VIO */
#define SSC_PRESSURE_RATE_F32            0x3f800000u /* 1.0 Hz, barometer stream rate */
#define SSC_ALS_FALLBACK_RATE_F32        0x40000000u /* 2.0 Hz, fallback if ALS rejects on-change */
#define SNS_PROXIMITY_MSGID_EVENT       769u
#define SNS_STD_SENSOR_MSGID_EVENT      1025u

struct ssc_suid {
	uint64_t low;
	uint64_t high;
	bool     valid;
};

static struct annibale_qrtr_port *ssc_port;
static uint32_t ssc_srv_node, ssc_srv_port;
static bool ssc_srv_up;
static uint32_t ssc_pending_lookups, ssc_pending_configs, ssc_pending_stops, ssc_streaming;
static uint32_t ssc_sleep_stops, ssc_sleep_resumes, ssc_stop_logs;
static bool ssc_sleep_paused;
static uint32_t ssc_als_stream_fallback;
static uint64_t ssc_service_generation;
static uint16_t ssc_txn_id;
static struct ssc_suid ssc_als_suid, ssc_prox_suid;
static struct ssc_suid ssc_als_rear_suid, ssc_wise_light_suid, ssc_mag_cal_suid;
static struct ssc_suid ssc_color_suids[6];
static uint32_t ssc_color_logs;
static uint32_t ssc_resp_logs, ssc_als_logs, ssc_prox_logs, ssc_ind_count, ssc_rx_diag_logs;
static uint32_t ssc_cfg_logs, ssc_als_rear_logs, ssc_wise_logs, ssc_mag_cal_logs;
static bool ssc_front_als_seen, ssc_als_smooth_init, ssc_mag_cal_seen;
static int32_t ssc_mag_bias_milli[3];
/* Raw SSC QTimer ticks are 19.2MHz, but the iOS26 ARM64E kernel can
 * export Mach time at 24MHz (see annibale_mach_timebase.h). The anchor
 * stores one value in each domain. Constants below are hardware ticks;
 * convert them to Mach units for an AP interval comparison. The 1s
 * envelope remains one second, not a guessed counter rollover width. */
#define SSC_MOTION_AGE_TICKS 19200000ULL       /* 1.0s future / freshness threshold */
#define SSC_MOTION_PAST_TICKS 192000000ULL     /* 10.0s causal past delivery tolerance */
#define SSC_MOTION_LAG_REBASE_TICKS 3840000ULL /* 200ms sustained lag re-anchor threshold */
#define SSC_MOTION_UNBATCH_SPAN_TICKS 1920000ULL /* 100ms un-batched report span limit */
#define SSC_MOTION_LAG_STREAK_LIMIT 3u
/* Recovery is not a guessed counter wrap or a single-packet fallback.
 * Require a quiet common clock and several independent, coherent forward
 * reports from one source. Convert all observation windows to AP units. */
#define SSC_CLOCK_RECOVERY_MIN_TICKS 1920000ULL  /* 100ms */
#define SSC_CLOCK_RECOVERY_MAX_TICKS 192000000ULL /* 10s */
#define SSC_CLOCK_RECOVERY_SKEW_TICKS 4800000ULL /* 250ms jitter allowance */
#define SSC_CLOCK_RECOVERY_REPORTS 3u
static uint64_t ssc_motion_generation, ssc_clock_last_mapped_arrival;
struct ssc_clock_probe {
	uint64_t first_raw, first_ap, raw, ap;
	uint32_t reports;
};
static struct ssc_clock_probe ssc_clock_probes[3];
struct ssc_time_anchor {
	uint64_t raw, ap;
	bool valid;
};
static struct ssc_time_anchor ssc_qtimer_anchor;
static uint32_t ssc_clock_lag_streak;
static uint64_t ssc_clock_anchors, ssc_clock_late, ssc_clock_duplicates,
    ssc_clock_rejected, ssc_clock_unmapped, ssc_clock_untimed,
    ssc_clock_recovery_reports, ssc_clock_rebases;
struct ssc_report_time {
	uint64_t arrival, generation, motion_generation, first_raw, last_raw;
	uint64_t far_raw[3];
	/* Fully validated, forward candidates, independent of the clock gate.
	 * Per-source values are only committed by the complete-report pass. */
	uint64_t observed_first[3], observed_last[3];
	uint32_t observed_count[3];
	struct ssc_time_anchor anchor;
	bool anchor_changed;
};
static uint32_t ssc_als_smooth_lux;
/* Retain 1.28 s of 200 Hz source records through host scheduling pauses.
 * S/12 and S/14 serialized pages remain 32 records; no wire ABI change. */
#define SSC_MOTION_HISTORY 256u
static struct annibale_color_snapshot_v1 ssc_color;
/* Numeric, read-only clock diagnostics, protected by sensors_lck.
 * No axes, SUIDs, absolute source times or payload bytes are exported.
 * Counts/maxima are per boot; report endpoints are per SSC service. */
struct ssc_motion_diag {
	uint64_t reports, report_samples, report_nonmonotone, report_span_restarts;
	uint64_t first_raw, first_ap, last_raw, last_ap;
	uint64_t max_ap_gap, max_raw_gap, max_batch_raw_span, max_batch_samples;
	uint64_t mapped, unmapped, untimed, late, duplicates;
	uint64_t reject_past, reject_future, reject_no_anchor, reject_arithmetic, reject_no_report;
	uint64_t max_past, max_future, max_mapped_age;
};
static struct ssc_motion_stream {
	struct ssc_suid suid;
	annibale_motion_snapshot_v1 sample;
	struct annibale_motion_record_v2 history[SSC_MOTION_HISTORY];
	uint32_t head, used;
	uint64_t ssc_ticks;
	bool has_ssc_ticks;
	uint64_t last_raw, last_mapped;
	bool pending_gap;
	struct ssc_motion_diag diag;
} ssc_accel, ssc_gyro, ssc_mag;
static struct ssc_pressure_stream {
	struct ssc_suid suid;
	uint64_t received_at;
	uint64_t ssc_ticks;
	uint64_t ssc_status;
	uint32_t sequence;
	int32_t  pressure_mhpa;         /* milli-hPa (1013250 = 1013.250 hPa = 101325 Pa) */
	bool     has_ssc_ticks;
} ssc_pressure;

enum ssc_sensor_id {
	SSC_ALS,
	SSC_PROX,
	SSC_REGISTRY,
	SSC_ACCEL,
	SSC_GYRO,
	SSC_ALS_REAR,
	SSC_WISE_LIGHT,
	SSC_MAG,
	SSC_PRESSURE,
	SSC_MAG_CAL,
	SSC_OIS,
	SSC_OIS_SYSTEM,
	SSC_CCT, SSC_REAR_CCT, SSC_O_CCT, SSC_ALS_CCT, SSC_RGB, SSC_COLOR,
	SSC_SENSOR_COUNT
};

/* Display-dependent SSC streams paused while the panel is off; proximity stays active for calls. */
#define SSC_RESTS \
	((1u << SSC_ALS) | (1u << SSC_ACCEL) | (1u << SSC_GYRO) | \
	 (1u << SSC_ALS_REAR) | (1u << SSC_WISE_LIGHT) | (1u << SSC_MAG) | \
	 (1u << SSC_PRESSURE) | (1u << SSC_MAG_CAL) | \
	 (1u << SSC_CCT) | (1u << SSC_REAR_CCT) | (1u << SSC_O_CCT) | \
	 (1u << SSC_ALS_CCT) | (1u << SSC_RGB) | (1u << SSC_COLOR))

static uint16_t ssc_cfg_txn[SSC_SENSOR_COUNT];

static const struct {
	const char *name;
	struct ssc_suid *suid;
} ssc_sensors[SSC_SENSOR_COUNT] = {
	[SSC_ALS] = { "ambient_light", &ssc_als_suid },
	[SSC_PROX] = { "proximity", &ssc_prox_suid },
	[SSC_REGISTRY] = { "registry", NULL },
	[SSC_ACCEL] = { "accel", &ssc_accel.suid },
	[SSC_GYRO] = { "gyro", &ssc_gyro.suid },
	[SSC_ALS_REAR] = { "ambient_light_rear", &ssc_als_rear_suid },
	[SSC_WISE_LIGHT] = { "wise_light", &ssc_wise_light_suid },
	[SSC_MAG] = { "mag", &ssc_mag.suid },
	[SSC_PRESSURE] = { "pressure", &ssc_pressure.suid },
	[SSC_MAG_CAL] = { "mag_cal", &ssc_mag_cal_suid },
	[SSC_OIS] = { "ois", NULL },
	[SSC_OIS_SYSTEM] = { "ois_system", NULL },
	[SSC_CCT] = { "cct", &ssc_color_suids[0] },
	[SSC_REAR_CCT] = { "rear_cct", &ssc_color_suids[1] },
	[SSC_O_CCT] = { "o_cct", &ssc_color_suids[2] },
	[SSC_ALS_CCT] = { "als_cct", &ssc_color_suids[3] },
	[SSC_RGB] = { "rgb", &ssc_color_suids[4] },
	[SSC_COLOR] = { "color", &ssc_color_suids[5] },

};

static bool
ssc_is_als_sensor(unsigned sensor)
{
	return sensor == SSC_ALS || sensor == SSC_ALS_REAR || sensor == SSC_WISE_LIGHT;
}

static bool
ssc_sensor_enabled(unsigned sensor)
{
	if (sensor == SSC_GYRO) {
		return gyro_diag_enabled == 1;
	}
	if (sensor == SSC_MAG) {
		return mag_diag_enabled == 1 || (waffle && waffle_sensors_ext != 0);
	}
	if (sensor == SSC_OIS || sensor == SSC_OIS_SYSTEM) {
		return waffle;
	}
	if (sensor >= SSC_ALS_REAR) {
		return waffle && waffle_sensors_ext != 0;
	}
	return true;
}

/* Integer-only ALS calibration + anti-flicker filter for waffle (OnePlus 12).
 * Applies sensor_state.als_scale_milli (default 1000 = 1.0x on waffle) and smooths
 * small PWM/fluorescent ripples while tracking large lighting transitions (>=25% and >=10 lux) fast. */
static uint32_t
ssc_waffle_filter_als_locked(uint32_t raw_lux)
{
	uint32_t scaled = raw_lux;
	uint32_t scale = sensor_state.als_scale_milli;

	if (scale != 0 && scale != 1000u) {
		uint64_t tmp = ((uint64_t)raw_lux * scale + 500u) / 1000u;
		scaled = tmp > 100000u ? 100000u : (uint32_t)tmp;
	}
	if (!ssc_als_smooth_init) {
		ssc_als_smooth_lux = scaled;
		ssc_als_smooth_init = true;
		return scaled;
	}
	uint32_t prev = ssc_als_smooth_lux;
	uint32_t diff = scaled > prev ? (scaled - prev) : (prev - scaled);
	uint32_t out;
	if (diff >= 10u && (uint64_t)diff * 4u >= (uint64_t)prev) {
		out = (prev + scaled * 3u + 2u) / 4u;
	} else {
		out = (prev * 3u + scaled + 2u) / 4u;
	}
	if (out > 100000u) {
		out = 100000u;
	}
	ssc_als_smooth_lux = out;
	return out;
}

static int
ssc_motion_snapshot(const struct ssc_motion_stream *stream, void *data, bool timed)
{
	lck_mtx_lock(&sensors_lck);
	if (!ssc_srv_up || !stream->suid.valid || !stream->sample.received_at) {
		lck_mtx_unlock(&sensors_lck);
		return EAGAIN;
	}
	if (timed) {
		struct annibale_motion_snapshot_v2 *out = data;
		out->sample = stream->sample;
		out->ssc_ticks = stream->ssc_ticks;
		out->flags = stream->has_ssc_ticks ? ANNIBALE_MOTION_HAS_SSC_TICKS : 0;
	} else {
		*(annibale_motion_snapshot_v1 *)data = stream->sample;
	}
	lck_mtx_unlock(&sensors_lck);
	return 0;
}

/* Integer-only IEEE-754 binary32 -> non-negative integer conversion (safe in XNU kernel context). */
static uint32_t
ssc_f32_bits_to_u32(uint32_t bits, uint32_t max_val)
{
	uint32_t sign = bits >> 31;
	uint32_t exp = (bits >> 23) & 0xffu;
	uint32_t frac = bits & 0x7fffffu;

	if (sign != 0 || exp == 0 || exp < 127u) {
		return 0u;
	}
	if (exp == 0xffu) {
		return frac == 0 ? max_val : 0u;
	}
	uint32_t shift = exp - 127u;
	uint32_t mant = (1u << 23) | frac;
	if (shift >= 31u) {
		return max_val;
	}
	uint32_t val = shift >= 23u ? (mant << (shift - 23u)) : (mant >> (23u - shift));
	return val > max_val ? max_val : val;
}

/* Integer-only IEEE-754 binary32 -> value * 1000, saturated to int32 (NaN reads as 0). */
static int32_t
ssc_f32_bits_to_milli(uint32_t bits)
{
	uint32_t exp = (bits >> 23) & 0xffu;
	uint64_t m = (uint64_t)((1u << 23) | (bits & 0x7fffffu)) * 1000u;
	int32_t shift = (int32_t)exp - 150;

	if (exp == 0 || (exp == 0xffu && (bits & 0x7fffffu) != 0)) {
		return 0;
	}
	if (exp == 0xffu || shift > 20) {
		m = INT32_MAX;
	} else if (shift >= 0) {
		m <<= shift;
	} else {
		m = shift <= -64 ? 0 : m >> -shift;
	}
	if (m > INT32_MAX) {
		m = INT32_MAX;
	}
	return (bits >> 31) != 0 ? -(int32_t)m : (int32_t)m;
}

/* ---- Minimal bounds-checked Protobuf encoder --------------------------------------------------- */

struct pb_writer {
	uint8_t *buf;
	size_t   cap;
	size_t   pos;
	bool     overflow;
};

static void
pb_put_byte(struct pb_writer *w, uint8_t b)
{
	if (w->pos < w->cap) {
		w->buf[w->pos++] = b;
	} else {
		w->overflow = true;
	}
}

static void
pb_put_bytes(struct pb_writer *w, const void *src, size_t n)
{
	if (w->pos + n <= w->cap) {
		memcpy(w->buf + w->pos, src, n);
		w->pos += n;
	} else {
		w->overflow = true;
	}
}

static void
pb_put_varint(struct pb_writer *w, uint64_t v)
{
	do {
		uint8_t b = (uint8_t)(v & 0x7fu);
		v >>= 7;
		if (v != 0) {
			b |= 0x80u;
		}
		pb_put_byte(w, b);
	} while (v != 0);
}

static void
pb_put_tag(struct pb_writer *w, uint32_t field, uint32_t wire)
{
	pb_put_varint(w, ((uint64_t)field << 3) | (wire & 7u));
}

static void
pb_put_fixed32(struct pb_writer *w, uint32_t field, uint32_t v)
{
	uint8_t le[4] = { (uint8_t)v, (uint8_t)(v >> 8), (uint8_t)(v >> 16), (uint8_t)(v >> 24) };

	pb_put_tag(w, field, 5u);
	pb_put_bytes(w, le, 4u);
}

static void
pb_put_fixed64(struct pb_writer *w, uint32_t field, uint64_t v)
{
	uint8_t le[8];

	for (unsigned i = 0; i < 8u; i++) {
		le[i] = (uint8_t)(v >> (8u * i));
	}
	pb_put_tag(w, field, 1u);
	pb_put_bytes(w, le, 8u);
}

static void
pb_put_len_delim(struct pb_writer *w, uint32_t field, const void *data, size_t len)
{
	pb_put_tag(w, field, 2u);
	pb_put_varint(w, len);
	pb_put_bytes(w, data, len);
}

/* ---- Minimal bounds-checked Protobuf decoder --------------------------------------------------- */

struct pb_reader {
	const uint8_t *buf;
	size_t         len;
	size_t         pos;
};

static bool
pb_get_varint(struct pb_reader *r, uint64_t *out)
{
	uint64_t v = 0;
	unsigned shift = 0;

	while (r->pos < r->len && shift < 64u) {
		uint8_t b = r->buf[r->pos++];
		v |= (uint64_t)(b & 0x7fu) << shift;
		if ((b & 0x80u) == 0) {
			*out = v;
			return true;
		}
		shift += 7u;
	}
	return false;
}

static bool
pb_get_fixed32(struct pb_reader *r, uint32_t *out)
{
	if (r->len - r->pos < 4u) {
		return false;
	}
	uint32_t v = 0;
	memcpy(&v, r->buf + r->pos, 4u);
	r->pos += 4u;
	*out = v;
	return true;
}

static bool
pb_get_fixed64(struct pb_reader *r, uint64_t *out)
{
	if (r->len - r->pos < 8u) {
		return false;
	}
	uint64_t v = 0;
	memcpy(&v, r->buf + r->pos, 8u);
	r->pos += 8u;
	*out = v;
	return true;
}

static bool
pb_skip_field(struct pb_reader *r, uint32_t wire)
{
	uint64_t v = 0;

	if (wire == 0u) {
		return pb_get_varint(r, &v);
	}
	if (wire == 1u) {
		if (r->len - r->pos < 8u) return false;
		r->pos += 8u;
		return true;
	}
	if (wire == 2u) {
		if (!pb_get_varint(r, &v) || v > r->len - r->pos) return false;
		r->pos += (size_t)v;
		return true;
	}
	if (wire == 5u) {
		if (r->len - r->pos < 4u) return false;
		r->pos += 4u;
		return true;
	}
	return false;
}

/* ---- SNS_CLIENT request encoding & QMI send ---------------------------------------------------- */

static size_t
ssc_encode_client_req(uint8_t *out, size_t cap, uint64_t suid_low, uint64_t suid_high,
    uint32_t msg_id, const uint8_t *inner_payload, size_t inner_len)
{
	uint8_t suid_buf[24];
	struct pb_writer sw = { suid_buf, sizeof(suid_buf), 0, false };
	pb_put_fixed64(&sw, 1u, suid_low);
	pb_put_fixed64(&sw, 2u, suid_high);

	uint8_t susp_buf[8];
	struct pb_writer cw = { susp_buf, sizeof(susp_buf), 0, false };
	pb_put_tag(&cw, 1u, 0u); pb_put_varint(&cw, SNS_STD_CLIENT_PROCESSOR_APSS);
	pb_put_tag(&cw, 2u, 0u); pb_put_varint(&cw, SNS_CLIENT_DELIVERY_WAKEUP);

	uint8_t std_buf[128];
	struct pb_writer rw = { std_buf, sizeof(std_buf), 0, false };
	if (inner_payload != NULL && inner_len > 0) {
		pb_put_len_delim(&rw, 2u, inner_payload, inner_len);
	}

	struct pb_writer mw = { out, cap, 0, false };
	pb_put_len_delim(&mw, 1u, suid_buf, sw.pos);
	pb_put_fixed32(&mw, 2u, msg_id);
	pb_put_len_delim(&mw, 3u, susp_buf, cw.pos);
	pb_put_len_delim(&mw, 4u, std_buf, rw.pos);
	return (sw.overflow || cw.overflow || rw.overflow || mw.overflow) ? 0u : mw.pos;
}

static size_t
ssc_encode_qmi_req(uint8_t *qmi, size_t cap, uint16_t txn, const uint8_t *pb, size_t pb_len)
{
	/* 7B QMI header + TLV 0x01 (3B hdr + 2B len + pb_len) + TLV 0x10 (3B hdr + 1B use_jumbo=0) */
	size_t tlv1_len = 2u + pb_len;
	size_t body_len = (3u + tlv1_len) + 4u;
	size_t total = QMI_HDR_LEN + body_len;
	uint16_t msg_id = QMI_SNS_CLIENT_REQ;
	uint16_t blen16 = (uint16_t)body_len;
	uint16_t t1len16 = (uint16_t)tlv1_len;
	uint16_t plen16 = (uint16_t)pb_len;

	if (total > cap || pb_len > 998u) {
		return 0u;
	}
	qmi[0] = QMI_HDR_TYPE_REQ;
	memcpy(qmi + 1, &txn, 2u);
	memcpy(qmi + 3, &msg_id, 2u);
	memcpy(qmi + 5, &blen16, 2u);
	size_t at = QMI_HDR_LEN;
	qmi[at++] = 0x01u;
	memcpy(qmi + at, &t1len16, 2u); at += 2u;
	memcpy(qmi + at, &plen16, 2u); at += 2u;
	memcpy(qmi + at, pb, pb_len); at += pb_len;
	qmi[at++] = 0x10u;
	qmi[at++] = 0x01u;
	qmi[at++] = 0x00u;
	qmi[at++] = 0x00u;
	return at;
}

static int
ssc_send_pb_txn(uint32_t node, uint32_t port, uint64_t suid_low, uint64_t suid_high, uint32_t msg_id,
    const uint8_t *inner, size_t inner_len, uint16_t *txn_out)
{
	uint8_t pb[192], qmi[256];

	if (ssc_port == NULL) {
		return ENOTCONN;
	}
	size_t pb_len = ssc_encode_client_req(pb, sizeof(pb), suid_low, suid_high, msg_id, inner, inner_len);
	if (pb_len == 0) {
		return EINVAL;
	}
	uint16_t txn = ++ssc_txn_id;
	if (txn == 0) {
		txn = ++ssc_txn_id;
	}
	size_t qmi_len = ssc_encode_qmi_req(qmi, sizeof(qmi), txn, pb, pb_len);
	if (qmi_len == 0) {
		return EINVAL;
	}
	if (txn_out != NULL) {
		*txn_out = txn;
	}
	return annibale_qrtr.send(ssc_port, node, port, qmi, qmi_len);
}

static int
ssc_send_pb(uint32_t node, uint32_t port, uint64_t suid_low, uint64_t suid_high, uint32_t msg_id,
    const uint8_t *inner, size_t inner_len)
{
	return ssc_send_pb_txn(node, port, suid_low, suid_high, msg_id, inner, inner_len, NULL);
}

static int
ssc_send_suid_lookup(uint32_t node, uint32_t port, const char *data_type, bool all_matches)
{
	uint8_t inner[48];
	struct pb_writer w = { inner, sizeof(inner), 0, false };

	pb_put_len_delim(&w, 1u, data_type, strlen(data_type));
	pb_put_tag(&w, 2u, 0u);
	pb_put_varint(&w, 1u); /* register_updates = true */
	if (all_matches) {
		pb_put_tag(&w, 3u, 0u);
		pb_put_varint(&w, 0u); /* default_only = false: discover non-default/streaming sensors */
	}
	if (w.overflow) {
		return EINVAL;
	}
	return ssc_send_pb(node, port, SNS_SUID_LOOKUP_LOW, SNS_SUID_LOOKUP_HIGH, SNS_SUID_MSGID_REQ, inner, w.pos);
}

/* ---- SNS_CLIENT event decoding ----------------------------------------------------------------- */

static bool
ssc_decode_suid(const uint8_t *buf, size_t len, struct ssc_suid *out)
{
	struct pb_reader r = { buf, len, 0 };
	bool has_lo = false, has_hi = false;

	out->low = out->high = 0;
	out->valid = false;
	while (r.pos < r.len) {
		uint64_t tag = 0;
		if (!pb_get_varint(&r, &tag)) return false;
		uint32_t field = (uint32_t)(tag >> 3), wire = (uint32_t)(tag & 7u);
		if (field == 1u && wire == 1u) {
			if (!pb_get_fixed64(&r, &out->low)) return false;
			has_lo = true;
		} else if (field == 2u && wire == 1u) {
			if (!pb_get_fixed64(&r, &out->high)) return false;
			has_hi = true;
		} else if (!pb_skip_field(&r, wire)) {
			return false;
		}
	}
	out->valid = has_lo && has_hi;
	return out->valid;
}

static void
ssc_handle_suid_event(const uint8_t *buf, size_t len)
{
	struct pb_reader r = { buf, len, 0 };
	char dtype[32] = { 0 };
	struct ssc_suid first = { 0, 0, false };
	uint32_t count = 0;

	while (r.pos < r.len) {
		uint64_t tag = 0, flen = 0;
		if (!pb_get_varint(&r, &tag)) break;
		uint32_t field = (uint32_t)(tag >> 3), wire = (uint32_t)(tag & 7u);
		if (field == 1u && wire == 2u) {
			if (!pb_get_varint(&r, &flen) || flen > r.len - r.pos) break;
			size_t n = flen < sizeof(dtype) - 1u ? (size_t)flen : sizeof(dtype) - 1u;
			memcpy(dtype, r.buf + r.pos, n);
			dtype[n] = '\0';
			r.pos += (size_t)flen;
		} else if (field == 2u && wire == 2u) {
			if (!pb_get_varint(&r, &flen) || flen > r.len - r.pos) break;
			struct ssc_suid s;
			if (ssc_decode_suid(r.buf + r.pos, (size_t)flen, &s)) {
				if (count == 0) {
					first = s;
				}
				count++;
			}
			r.pos += (size_t)flen;
		} else if (!pb_skip_field(&r, wire)) {
			break;
		}
	}
	say("sensors-ssc: SUID event \"%s\" count=%u first=0x%016llx:%016llx\n",
	    dtype, count, (unsigned long long)first.high, (unsigned long long)first.low);
	if (!first.valid) {
		return;
	}
	/* Record discovered SUIDs under sensors_lck; actual QRTR send runs in sensors_ssc_tick()
	 * outside qrtr_calling to avoid self-deadlock if glink_take_their_intent() polls RX. */
	lck_mtx_lock(&sensors_lck);
	for (unsigned i = 0; i < SSC_SENSOR_COUNT; i++) {
		struct ssc_suid *suid = ssc_sensors[i].suid;
		if (suid != NULL && !suid->valid && ssc_sensor_enabled(i) &&
		    strcmp(dtype, ssc_sensors[i].name) == 0) {
			*suid = first;
			ssc_pending_configs |= 1u << i;
			break;
		}
	}
	lck_mtx_unlock(&sensors_lck);
}

static bool
ssc_suid_is(const struct ssc_suid *uid, const struct ssc_suid *known)
{
	return known->valid && uid->low == known->low && uid->high == known->high;
}

static const char *
ssc_suid_name(const struct ssc_suid *uid)
{
	if (ssc_suid_is(uid, &ssc_accel.suid)) return "accel";
	if (ssc_suid_is(uid, &ssc_gyro.suid)) return "gyro";
	if (ssc_suid_is(uid, &ssc_mag.suid)) return "mag";
	if (ssc_suid_is(uid, &ssc_mag_cal_suid)) return "mag_cal";
	if (ssc_suid_is(uid, &ssc_pressure.suid)) return "pressure";
	if (ssc_suid_is(uid, &ssc_als_suid)) return "ambient_light";
	if (ssc_suid_is(uid, &ssc_als_rear_suid)) return "ambient_light_rear";
	if (ssc_suid_is(uid, &ssc_wise_light_suid)) return "wise_light";
	if (ssc_suid_is(uid, &ssc_prox_suid)) return "proximity";
	return "sensor";
}

/* sns_std_sensor_physical_config_event: field 1 is the sample rate the sensor runs at. */
static void
ssc_handle_physical_config(const struct ssc_suid *uid, const uint8_t *buf, size_t len)
{
	struct pb_reader r = { buf, len, 0 };
	uint32_t rate = 0;
	uint32_t cfg_cap = waffle ? 16u : 8u;

	while (r.pos < r.len) {
		uint64_t tag = 0;
		if (!pb_get_varint(&r, &tag)) break;
		uint32_t field = (uint32_t)(tag >> 3), wire = (uint32_t)(tag & 7u);
		if (field == 1u && wire == 5u) {
			if (!pb_get_fixed32(&r, &rate)) break;
		} else if (!pb_skip_field(&r, wire)) {
			break;
		}
	}
	if (ssc_cfg_logs < cfg_cap) {
		ssc_cfg_logs++;
		say("sensors-ssc: %s stream config: %u Hz\n",
		    ssc_suid_name(uid), ssc_f32_bits_to_u32(rate, 100000u));
	}
}

/* Convert only a forward raw interval, retaining the fractional phase of
 * floor(5*raw/4). The kernel's existing platform helper determines whether
 * Mach uses 24MHz or the native 19.2MHz. Keep the exported raw fields
 * unscaled. Do not guess a rate from request latency, or convert an
 * absolute raw counter that might overflow. */
static bool
ssc_raw_delta_mach(uint64_t from, uint64_t to, uint64_t *delta)
{
	if (to < from) return false;
	uint64_t d = to - from;
	if (annibale_mach_timebase_scaled()) {
		uint64_t extra = (d >> 2) + (((from & 3u) + (d & 3u)) >> 2);
		if (extra > UINT64_MAX - d) return false;
		d += extra;
	}
	*delta = d;
	return true;
}

/* The shared platform conversion is safe for these bounded hardware
 * interval constants (at most ten seconds). */
static inline uint64_t
ssc_ap_interval(uint64_t hw_ticks)
{
	return annibale_hw_ticks_to_mach(hw_ticks);
}

/* Translate by a relative unsigned delta, never by a signed cast of the
 * entire counter. No implicit 32-bit rollover or clock reset is inferred. */
static bool
ssc_time_map(const struct ssc_time_anchor *a, uint64_t raw, uint64_t *mapped)
{
	if (!a->valid || !raw) return false;
	uint64_t delta;
	if (raw >= a->raw) {
		if (!ssc_raw_delta_mach(a->raw, raw, &delta) ||
		    delta > UINT64_MAX - a->ap) return false;
		*mapped = a->ap + delta;
	} else {
		if (!ssc_raw_delta_mach(raw, a->raw, &delta) ||
		    delta >= a->ap) return false;
		*mapped = a->ap - delta;
	}
	return *mapped != 0;
}

static bool
ssc_time_near(const struct ssc_time_anchor *a, uint64_t raw, uint64_t arrival)
{
	uint64_t t;
	if (!ssc_time_map(a, raw, &t))
		return false;
	if (arrival >= t)
		return arrival - t < ssc_ap_interval(SSC_MOTION_PAST_TICKS);
	return t - arrival < ssc_ap_interval(SSC_MOTION_AGE_TICKS);
}

static bool
ssc_motion_xyz(const struct ssc_motion_stream *stream, const uint32_t *f32,
    uint32_t n, int32_t xyz[3])
{
	if (n < 3u) return false;
	for (uint32_t i = 0; i < 3u; i++) {
		if (((f32[i] >> 23) & 0xffu) == 0xffu) return false;
		xyz[i] = ssc_f32_bits_to_milli(f32[i]);
		if (waffle && stream == &ssc_mag &&
		    (xyz[i] < -2000000 || xyz[i] > 2000000)) return false;
	}
	return true;
}

/* Preflight one real motion payload; other reports and invalid or already
 * consumed sample times cannot change the clock. No state changes here. */
static void
ssc_collect_motion_time(struct ssc_report_time *report, const struct ssc_suid *uid,
    const uint32_t *f32, uint32_t n, const uint64_t *ticks)
{
	if (ticks == NULL || !*ticks) return;
	const struct ssc_motion_stream *stream = NULL;
	lck_mtx_lock(&sensors_lck);
	if (ssc_srv_up && ssc_service_generation == report->generation) {
		if (ssc_suid_is(uid, &ssc_accel.suid)) stream = &ssc_accel;
		else if (ssc_suid_is(uid, &ssc_gyro.suid)) stream = &ssc_gyro;
		else if (ssc_suid_is(uid, &ssc_mag.suid)) stream = &ssc_mag;
		if (stream && *ticks <= stream->last_raw) stream = NULL;
	}
	lck_mtx_unlock(&sensors_lck);
	int32_t xyz[3];
	if (!stream || !ssc_motion_xyz(stream, f32, n, xyz)) return;
	unsigned k = stream == &ssc_accel ? 0u : stream == &ssc_gyro ? 1u : 2u;
	if (!report->observed_first[k] || *ticks < report->observed_first[k])
		report->observed_first[k] = *ticks;
	if (*ticks > report->observed_last[k]) report->observed_last[k] = *ticks;
	report->observed_count[k]++;
	if (report->anchor.valid &&
	    !ssc_time_near(&report->anchor, *ticks, report->arrival)) {
		/* Only the newest eligible raw tick per source per indication
		 * is evidence. Side effects are deferred until full validation. */
		if (*ticks > report->far_raw[k]) report->far_raw[k] = *ticks;
		return;
	}
	if (!report->first_raw || *ticks < report->first_raw) report->first_raw = *ticks;
	if (*ticks > report->last_raw) report->last_raw = *ticks;
}

/* Called under sensors_lck only after the entire indication validates.
 * The newest valid forward raw sample is an observation, not a new
 * anchor or proof of absolute sample time. No rate is fitted here. */
static void
ssc_diag_report(struct ssc_motion_diag *d, const struct ssc_report_time *r, unsigned k)
{
	uint64_t raw = r->observed_last[k], ap = r->arrival;
	if (!raw || !ap || !r->observed_count[k]) return;
	d->reports++;
	d->report_samples += r->observed_count[k];
	uint64_t span = raw - r->observed_first[k];
	if (span > d->max_batch_raw_span) d->max_batch_raw_span = span;
	if (r->observed_count[k] > d->max_batch_samples) d->max_batch_samples = r->observed_count[k];
	if (d->last_raw && (raw <= d->last_raw || ap <= d->last_ap)) {
		d->report_nonmonotone++;
		if (ap > d->last_ap && raw < d->last_raw) {
			/* Break only this observational span. A single forward
			 * outlier must not shadow subsequent genuine reports.
			 * This is not a clock reset or an accepted sample. */
			d->first_raw = d->last_raw = raw;
			d->first_ap = d->last_ap = ap;
			d->report_span_restarts++;
		}
		return;
	}
	if (!d->first_raw) {
		d->first_raw = raw;
		d->first_ap = ap;
	} else {
		uint64_t ar = ap - d->last_ap, rr = raw - d->last_raw;
		if (ar > d->max_ap_gap) d->max_ap_gap = ar;
		if (rr > d->max_raw_gap) d->max_raw_gap = rr;
	}
	d->last_raw = raw;
	d->last_ap = ap;
}

/* Classify only an already-rejected sample. These observations have no
 * effect on the existing age gate, watermark, rebase, or FIFO. */
static void
ssc_diag_reject(struct ssc_motion_diag *d, const struct ssc_report_time *r,
    uint64_t raw, uint64_t arrival)
{
	uint64_t mapped;
	if (!r) d->reject_no_report++;
	else if (!r->anchor.valid) d->reject_no_anchor++;
	else if (!ssc_time_map(&r->anchor, raw, &mapped)) d->reject_arithmetic++;
	else if (arrival >= mapped) {
		d->reject_past++;
		uint64_t gap = arrival - mapped;
		if (gap > d->max_past) d->max_past = gap;
	} else {
		d->reject_future++;
		uint64_t gap = mapped - arrival;
		if (gap > d->max_future) d->max_future = gap;
	}
}

/* Copy under lock and format after releasing it. Endpoints remain
 * private; only relative intervals and cumulative numeric counts leave
 * the kernel. AP intervals use the actual Mach timebase. */
static int
ssc_motion_diag_format(const struct ssc_motion_stream *stream, char *text, size_t size)
{
	lck_mtx_lock(&sensors_lck);
	struct ssc_motion_diag d = stream->diag;
	bool available = ssc_srv_up && stream->suid.valid;
	uint64_t generation = ssc_service_generation, now = mach_absolute_time();
	uint64_t sample_at = stream->sample.received_at;
	lck_mtx_unlock(&sensors_lck);
	bool have = available && d.last_ap && now >= d.last_ap;
	bool sample_have = available && sample_at && now >= sample_at;
	return snprintf(text, size,
	    "v=1 available=%u service_generation=%llu ap_hz=%u raw_hz_assumed=%u "
	    "reports=%llu report_samples=%llu report_nonmonotone=%llu span_restarts=%llu raw_span=%llu ap_span=%llu "
	    "report_age_valid=%u report_age=%llu sample_age_valid=%u sample_age=%llu max_ap_gap=%llu max_raw_gap=%llu "
	    "max_batch_raw_span=%llu max_batch_samples=%llu mapped=%llu unmapped=%llu untimed=%llu "
	    "late=%llu duplicates=%llu reject_past=%llu reject_future=%llu reject_no_anchor=%llu "
	    "reject_arithmetic=%llu reject_no_report=%llu max_past=%llu max_future=%llu max_mapped_age=%llu",
	    (unsigned)available, (unsigned long long)generation,
	    (unsigned)gPEClockFrequencyInfo.timebase_frequency_hz,
	    (unsigned)ANNIBALE_HW_TIMEBASE_HZ,
	    (unsigned long long)d.reports, (unsigned long long)d.report_samples,
	    (unsigned long long)d.report_nonmonotone, (unsigned long long)d.report_span_restarts,
	    (unsigned long long)(available ? d.last_raw - d.first_raw : 0),
	    (unsigned long long)(available ? d.last_ap - d.first_ap : 0),
	    (unsigned)have, (unsigned long long)(have ? now - d.last_ap : 0),
	    (unsigned)sample_have, (unsigned long long)(sample_have ? now - sample_at : 0),
	    (unsigned long long)d.max_ap_gap, (unsigned long long)d.max_raw_gap,
	    (unsigned long long)d.max_batch_raw_span, (unsigned long long)d.max_batch_samples,
	    (unsigned long long)d.mapped, (unsigned long long)d.unmapped, (unsigned long long)d.untimed,
	    (unsigned long long)d.late, (unsigned long long)d.duplicates,
	    (unsigned long long)d.reject_past, (unsigned long long)d.reject_future,
	    (unsigned long long)d.reject_no_anchor, (unsigned long long)d.reject_arithmetic,
	    (unsigned long long)d.reject_no_report, (unsigned long long)d.max_past,
	    (unsigned long long)d.max_future, (unsigned long long)d.max_mapped_age);
}

/* Caller holds sensors_lck. A sustained offset step (e.g. delivery stalls
 * or an AP/SSC clock-domain discontinuity) must not lock every sensor out
 * forever. Corroborate the new rate over separate reports from one source
 * instead of silently moving the anchor on arbitrary old/backward samples. */
static bool
ssc_clock_probe_observe(struct ssc_clock_probe *p, uint64_t raw, uint64_t ap)
{
	if (!raw || !ap) return false;
	if (p->reports && (raw <= p->raw || ap <= p->ap)) return false;
	if (p->reports) {
		uint64_t dr, step_raw, da = ap - p->first_ap, step_ap = ap - p->ap;
		uint64_t min_ticks = ssc_ap_interval(SSC_CLOCK_RECOVERY_MIN_TICKS);
		uint64_t max_ticks = ssc_ap_interval(SSC_CLOCK_RECOVERY_MAX_TICKS);
		uint64_t max_skew = ssc_ap_interval(SSC_CLOCK_RECOVERY_SKEW_TICKS);
		if (ssc_raw_delta_mach(p->first_raw, raw, &dr) &&
		    ssc_raw_delta_mach(p->raw, raw, &step_raw) &&
		    da <= max_ticks && dr <= max_ticks) {
			uint64_t skew = dr > da ? dr - da : da - dr;
			uint64_t step_skew = step_raw > step_ap ? step_raw - step_ap : step_ap - step_raw;
			/* Compare durations in the same AP units. Tighten total
			 * drift on short observations, retain the 250ms cap. */
			uint64_t smaller = dr < da ? dr : da;
			uint64_t tolerance = smaller / 4u + min_ticks / 5u;
			if (tolerance > max_skew) tolerance = max_skew;
			if (skew <= tolerance && step_skew <= max_skew) {
				p->raw = raw;
				p->ap = ap;
				if (p->reports < SSC_CLOCK_RECOVERY_REPORTS) p->reports++;
				return p->reports == SSC_CLOCK_RECOVERY_REPORTS &&
				    da >= min_ticks && dr >= min_ticks;
			}
		}
	}
	*p = (struct ssc_clock_probe){ .first_raw = raw, .first_ap = ap,
	    .raw = raw, .ap = ap, .reports = 1 };
	return false;
}

static void
ssc_clock_rebase_locked(uint64_t raw, uint64_t ap)
{
	ssc_qtimer_anchor = (struct ssc_time_anchor){ .raw = raw, .ap = ap, .valid = true };
	ssc_motion_generation++;
	/* Older FIFO entries no longer belong to the usable timing epoch.
	 * Preserve sequence and AP watermarks; neither a stale report nor
	 * a rebase is allowed to make published samples move backwards. */
	struct ssc_motion_stream *const streams[] = { &ssc_accel, &ssc_gyro, &ssc_mag };
	for (unsigned k = 0; k < 3; ++k) {
		streams[k]->used = 0;
		streams[k]->sample.received_at = 0;
		streams[k]->pending_gap = true;
	}
	bzero(ssc_clock_probes, sizeof(ssc_clock_probes));
	ssc_clock_lag_streak = 0;
	ssc_clock_rebases++;
}

/* Calibrate once per complete indication, against the newest eligible
 * measurement rather than against every event in its backlog. Keep the
 * least-latency anchor for this service. An ambiguous initial report does
 * not establish a clock, and implausible subsequent timestamps cannot
 * revoke a valid one. */
static bool
ssc_finish_motion_time(struct ssc_report_time *report)
{
	lck_mtx_lock(&sensors_lck);
	if (!ssc_srv_up || ssc_service_generation != report->generation ||
	    ssc_motion_generation != report->motion_generation) {
		lck_mtx_unlock(&sensors_lck);
		return false;
	}
	ssc_diag_report(&ssc_accel.diag, report, 0);
	ssc_diag_report(&ssc_gyro.diag, report, 1);
	ssc_diag_report(&ssc_mag.diag, report, 2);
	bool candidate = report->last_raw && report->arrival &&
	    report->last_raw - report->first_raw < SSC_MOTION_AGE_TICKS;
	if (candidate) {
		uint64_t mapped;
		struct ssc_time_anchor next_anchor = {
			.raw = report->last_raw, .ap = report->arrival, .valid = true
		};
		if (!ssc_qtimer_anchor.valid) {
			ssc_qtimer_anchor = next_anchor;
			ssc_clock_lag_streak = 0;
			report->anchor_changed = true;
			ssc_clock_anchors++;
		} else if (ssc_time_near(&ssc_qtimer_anchor, report->last_raw, report->arrival) &&
		    ssc_time_map(&ssc_qtimer_anchor, report->last_raw, &mapped)) {
			if (mapped > report->arrival) {
				ssc_qtimer_anchor = next_anchor;
				ssc_clock_lag_streak = 0;
				report->anchor_changed = true;
				ssc_clock_anchors++;
			} else if (report->arrival - mapped > ssc_ap_interval(SSC_MOTION_LAG_REBASE_TICKS) &&
			    (report->last_raw - report->first_raw) < SSC_MOTION_UNBATCH_SPAN_TICKS) {
				/* After an AP/SSC sleep gap smaller than SSC_MOTION_PAST_TICKS (e.g. ~4 s),
				 * forward-only ratcheting leaves every sample permanently stamped in the past.
				 * Moving anchor.ap forward preserves monotonic ordering for new samples without
				 * bumping ssc_motion_generation or discarding valid history. */
				ssc_clock_lag_streak++;
				if (ssc_clock_lag_streak >= SSC_MOTION_LAG_STREAK_LIMIT) {
					ssc_qtimer_anchor = next_anchor;
					ssc_clock_lag_streak = 0;
					report->anchor_changed = true;
					ssc_clock_anchors++;
				}
			} else {
				ssc_clock_lag_streak = 0;
			}
		} else {
			ssc_clock_lag_streak = 0;
		}
	}
	if (report->last_raw || !ssc_qtimer_anchor.valid) {
		/* A normal report (or absence of a trustworthy anchor) is
		 * not evidence the established common timing stopped. */
		if (ssc_clock_probes[0].reports || ssc_clock_probes[1].reports || ssc_clock_probes[2].reports)
			bzero(ssc_clock_probes, sizeof(ssc_clock_probes));
	} else if (ssc_clock_last_mapped_arrival &&
	    report->arrival >= ssc_clock_last_mapped_arrival &&
	    report->arrival - ssc_clock_last_mapped_arrival >= ssc_ap_interval(SSC_MOTION_AGE_TICKS)) {
		struct ssc_motion_stream *const streams[] = { &ssc_accel, &ssc_gyro, &ssc_mag };
		for (unsigned k = 0; k < 3; ++k) {
			uint64_t raw = report->far_raw[k];
			struct ssc_clock_probe *p = &ssc_clock_probes[k];
			/* Another report may have legitimately advanced the anchor
			 * or sample watermark during this indication's preflight. */
			if (!streams[k]->suid.valid || raw <= streams[k]->last_raw ||
			    ssc_time_near(&ssc_qtimer_anchor, raw, report->arrival))
				continue;
			/* The candidate is NOT the published raw watermark. A
			 * single extreme forward outlier must not permanently
			 * shadow real, forward measurements. Expire only on a
			 * strictly newer AP observation after the bounded
			 * window, before checking candidate raw ordering.
			 * Expiry merely starts a new three-report hypothesis. */
			if (p->reports && report->arrival > p->ap &&
			    report->arrival - p->first_ap > ssc_ap_interval(SSC_CLOCK_RECOVERY_MAX_TICKS))
				bzero(p, sizeof(*p));
			if (p->reports && (raw <= p->raw || report->arrival <= p->ap))
				continue;
			ssc_clock_recovery_reports++;
			if (ssc_clock_probe_observe(p, raw, report->arrival)) {
				ssc_clock_rebase_locked(raw, report->arrival);
				report->motion_generation = ssc_motion_generation;
				report->anchor_changed = true;
				ssc_clock_anchors++;
				break;
			}
		}
	}
	report->anchor = ssc_qtimer_anchor;
	lck_mtx_unlock(&sensors_lck);
	return true;
}

/* QSH sns_std_sensor_event axes are m/s^2 for accel, rad/s for gyro, uT for mag. */
static void
ssc_handle_motion_sample(struct ssc_motion_stream *stream, const struct ssc_suid *uid, const uint32_t *f32,
    uint32_t n, uint64_t status, const uint64_t *ssc_ticks, const struct ssc_report_time *report)
{
	int32_t raw_xyz[3];
	if (!ssc_motion_xyz(stream, f32, n, raw_xyz)) return;
	lck_mtx_lock(&sensors_lck);
	if (!ssc_srv_up || !ssc_suid_is(uid, &stream->suid) ||
	    (report != NULL && (ssc_service_generation != report->generation ||
	    ssc_motion_generation != report->motion_generation))) {
		lck_mtx_unlock(&sensors_lck);
		return;
	}
	uint64_t now_abs = waffle && report != NULL ? report->arrival : mach_absolute_time();
	uint64_t ts_abs = now_abs, time_flags = 0, raw = ssc_ticks ? *ssc_ticks : 0;
	if (waffle) {
		if (raw) {
			/* Late or repeated source times are not fresh samples. A
			 * counter discontinuity without a service change is not
			 * assumed to be a wrap at any particular bit width. */
			if (raw == stream->last_raw) {
				ssc_clock_duplicates++;
				stream->diag.duplicates++;
				lck_mtx_unlock(&sensors_lck);
				return;
			}
			if (raw < stream->last_raw || report == NULL ||
			    !ssc_time_near(&report->anchor, raw, now_abs)) {
				if (raw < stream->last_raw) {
					ssc_clock_late++;
					stream->diag.late++;
				} else {
					ssc_clock_rejected++;
					ssc_diag_reject(&stream->diag, report, raw, now_abs);
				}
				stream->pending_gap = true;
				lck_mtx_unlock(&sensors_lck);
				return;
			}
			time_flags |= ANNIBALE_MOTION_RAW_VALID;
			if (report->anchor_changed) time_flags |= ANNIBALE_MOTION_ANCHOR_CHANGED;
			stream->last_raw = raw;
			if (!ssc_time_map(&report->anchor, raw, &ts_abs) ||
			    ts_abs > now_abs || ts_abs <= stream->last_mapped) {
				/* Raw record is still usable for same-clock fusion.
				 * Never invent a one-tick interval or future time. */
				ts_abs = 0;
				ssc_clock_unmapped++;
				stream->diag.unmapped++;
			} else {
				time_flags |= ANNIBALE_MOTION_AP_MAPPED;
				stream->diag.mapped++;
				uint64_t age = now_abs - ts_abs;
				if (age > stream->diag.max_mapped_age) stream->diag.max_mapped_age = age;
			}
		} else {
			/* Without a source time the report-arrival time is the
			 * only honest, low-confidence timestamp. Multiple
			 * untimed events in one report cannot be spaced. */
			ssc_clock_untimed++;
			stream->diag.untimed++;
			stream->pending_gap = true;
			if (ts_abs <= stream->last_mapped) ts_abs = 0;
		}
		if (stream->pending_gap || !stream->used)
			time_flags |= ANNIBALE_MOTION_DISCONTINUITY;
		stream->pending_gap = !raw;
		if (ts_abs) stream->last_mapped = ts_abs;
		if ((time_flags & ANNIBALE_MOTION_AP_MAPPED) &&
		    now_abs > ssc_clock_last_mapped_arrival)
			ssc_clock_last_mapped_arrival = now_abs;
	}
	if (waffle && stream == &ssc_mag) {
		/* Use one bias for the entire rotation. */
		static const int32_t chassis_bias[3] = { 82554, -31430, -30723 };
		const int32_t *bias = ssc_mag_cal_seen ? ssc_mag_bias_milli : chassis_bias;
		for (uint32_t i = 0; i < 3u; i++) raw_xyz[i] -= bias[i];
	}
	memcpy(stream->sample.sensor_xyz_milli, raw_xyz, sizeof(raw_xyz));
	stream->ssc_ticks = raw;
	stream->has_ssc_ticks = waffle ? !!(time_flags & ANNIBALE_MOTION_RAW_VALID) : ssc_ticks != NULL;
	stream->sample.received_at = ts_abs;
	stream->sample.ssc_status = status;
	uint32_t count = ++stream->sample.sequence;
	if (waffle) {
		/* 0 is the start-at-tip cursor, not an assignable Waffle sequence. */
		if (!count) count = ++stream->sample.sequence;
		stream->history[stream->head] = (struct annibale_motion_record_v2){
			.sample = stream->sample, .ssc_ticks = stream->ssc_ticks,
			.ap_received_at = now_abs, .generation = ssc_motion_generation,
			.flags = time_flags
		};
		stream->head = (stream->head + 1u) % SSC_MOTION_HISTORY;
		if (stream->used < SSC_MOTION_HISTORY) stream->used++;
	}
	int32_t xyz[3];
	memcpy(xyz, stream->sample.sensor_xyz_milli, sizeof(xyz));
	lck_mtx_unlock(&sensors_lck);
	if (count <= 8u || count % 300u == 0) {
		const char *label = stream == &ssc_accel ? "accel" :
		    (stream == &ssc_gyro ? "gyro" : "mag");
		const char *unit = stream == &ssc_accel ? "mm/s^2" :
		    (stream == &ssc_gyro ? "mrad/s" : "mUT");
		say("sensors-ssc: %s #%u x=%d y=%d z=%d %s status=%llu\n",
		    label, count, xyz[0], xyz[1], xyz[2], unit, (unsigned long long)status);
	}
}

/* QSH pressure sns_std_sensor_event: data[0] is atmospheric pressure in hPa (millibars). */
static void
ssc_handle_pressure_sample(const struct ssc_suid *uid, const uint32_t *f32,
    uint32_t n, uint64_t status, const uint64_t *ssc_ticks)
{
	if (n < 1u) {
		return;
	}
	if ((f32[0] >> 31) != 0 || ((f32[0] >> 23) & 0xffu) == 0xffu) {
		return;
	}
	int32_t mhpa = ssc_f32_bits_to_milli(f32[0]);
	lck_mtx_lock(&sensors_lck);
	if (!ssc_srv_up || !ssc_suid_is(uid, &ssc_pressure.suid)) {
		lck_mtx_unlock(&sensors_lck);
		return;
	}
	ssc_pressure.pressure_mhpa = mhpa;
	ssc_pressure.ssc_ticks = ssc_ticks ? *ssc_ticks : 0;
	ssc_pressure.has_ssc_ticks = ssc_ticks != NULL;
	ssc_pressure.received_at = mach_absolute_time();
	ssc_pressure.ssc_status = status;
	uint32_t count = ++ssc_pressure.sequence;
	lck_mtx_unlock(&sensors_lck);
	if (count <= 8u || count % 300u == 0) {
		say("sensors-ssc: pressure #%u %d.%03d hPa status=%llu\n",
		    count, mhpa / 1000, mhpa % 1000, (unsigned long long)status);
	}
}

/* Sequence zero is reserved; account for the skipped zero on rollover. */
static uint32_t
ssc_motion_distance(uint32_t to, uint32_t from)
{
	return to - from - (to < from ? 1u : 0u);
}

static int
ssc_drain_motion_common(uint32_t sensor, uint32_t cursor, uint32_t *count, uint32_t *dropped,
    annibale_motion_snapshot_v1 *v1, struct annibale_motion_record_v2 *v2)
{
	struct ssc_motion_stream *st;
	if (!waffle) return ENOTTY;
	switch (sensor) {
	case ANNIBALE_MOTION_SENSOR_ACCEL: st = &ssc_accel; break;
	case ANNIBALE_MOTION_SENSOR_GYRO: st = &ssc_gyro; break;
	case ANNIBALE_MOTION_SENSOR_MAG: st = &ssc_mag; break;
	default: return EINVAL;
	}
	*count = *dropped = 0;
	lck_mtx_lock(&sensors_lck);
	if (!ssc_srv_up || !st->suid.valid || !st->used) {
		lck_mtx_unlock(&sensors_lck);
		return EAGAIN;
	}
	uint32_t available = 0, pos = 0;
	if (!cursor) {
		available = 1;
		pos = (st->head + SSC_MOTION_HISTORY - 1u) % SSC_MOTION_HISTORY;
	} else {
		uint32_t oldest = (st->head + SSC_MOTION_HISTORY - st->used) % SSC_MOTION_HISTORY;
		uint32_t dist = ssc_motion_distance(st->sample.sequence, cursor);
		if (dist <= 0x7fffffffu) {
			*dropped = dist > st->used ? dist - st->used : 0;
			available = dist > st->used ? st->used : dist;
			pos = (oldest + st->used - available) % SSC_MOTION_HISTORY;
		}
	}
	while (available-- && *count < ANNIBALE_MOTION_DRAIN_MAX) {
		if (v2) v2[*count] = st->history[pos];
		else v1[*count] = st->history[pos].sample;
		(*count)++;
		pos = (pos + 1u) % SSC_MOTION_HISTORY;
	}
	lck_mtx_unlock(&sensors_lck);
	return 0;
}

static int
ssc_drain_motion(struct annibale_motion_drain_v1 *out)
{
	return ssc_drain_motion_common(out->sensor, out->since_sequence,
	    &out->count, &out->dropped, out->samples, NULL);
}

static int
ssc_drain_motion_v2(struct annibale_motion_drain_v2 *out)
{
	return ssc_drain_motion_common(out->sensor, out->since_sequence,
	    &out->count, &out->dropped, NULL, out->samples);
}

static void
ssc_handle_std_sensor_event(const struct ssc_suid *uid, const uint8_t *buf, size_t len, const uint64_t *ssc_ticks,
    struct ssc_report_time *report, bool collect)
{
	struct pb_reader r = { buf, len, 0 };
	uint32_t f32[4] = { 0 };
	uint32_t n = 0;
	uint64_t status = 0, cal_status = 0;

	while (r.pos < r.len) {
		uint64_t tag = 0, plen = 0;
		if (!pb_get_varint(&r, &tag)) return;
		uint32_t field = (uint32_t)(tag >> 3), wire = (uint32_t)(tag & 7u);
		if (field == 1u && wire == 5u) {
			uint32_t v = 0;
			if (!pb_get_fixed32(&r, &v)) return;
			if (n < 4u) f32[n++] = v;
		} else if (field == 1u && wire == 2u) {
			if (!pb_get_varint(&r, &plen) || plen > r.len - r.pos || (plen & 3u)) return;
			size_t end = r.pos + (size_t)plen;
			while (r.pos + 4u <= end) {
				uint32_t v = 0;
				(void)pb_get_fixed32(&r, &v);
				if (n < 4u) f32[n++] = v;
			}
			r.pos = end;
		} else if (field == 4u && wire == 0u) {
			if (!pb_get_varint(&r, &cal_status)) return;
		} else if (field == 2u && wire == 0u) {
			if (!pb_get_varint(&r, &status)) return;
		} else if (!pb_skip_field(&r, wire)) {
			return;
		}
	}
	if (n == 0) return;
	if (collect) {
		ssc_collect_motion_time(report, uid, f32, n, ssc_ticks);
		return;
	}
	if (ssc_suid_is(uid, &ssc_accel.suid)) {
		ssc_handle_motion_sample(&ssc_accel, uid, f32, n, status, ssc_ticks, report);
	} else if (ssc_suid_is(uid, &ssc_gyro.suid)) {
		ssc_handle_motion_sample(&ssc_gyro, uid, f32, n, status, ssc_ticks, report);
	} else if (ssc_suid_is(uid, &ssc_mag.suid)) {
		ssc_handle_motion_sample(&ssc_mag, uid, f32, n, status, ssc_ticks, report);
	} else if (waffle && ssc_suid_is(uid, &ssc_mag_cal_suid) && n == 3u) {
		bool valid = true;
		int32_t b[3];
		for (uint32_t i = 0; i < 3u; i++) {
			if (((f32[i] >> 23) & 0xffu) == 0xffu) {
				valid = false;
				break;
			}
			b[i] = ssc_f32_bits_to_milli(f32[i]);
			if (b[i] < -500000 || b[i] > 500000) valid = false;
		}
		/* Uncalibrated zero data must not erase the last measured bias. Older
		 * firmware can omit the status for a real nonzero calibrated vector. */
		if (valid && (cal_status <= 3u) &&
		    (cal_status != 0 || b[0] || b[1] || b[2])) {
			lck_mtx_lock(&sensors_lck);
			if (ssc_srv_up && ssc_suid_is(uid, &ssc_mag_cal_suid)) {
				memcpy(ssc_mag_bias_milli, b, sizeof(b));
				ssc_mag_cal_seen = true;
			}
			lck_mtx_unlock(&sensors_lck);
			if (ssc_mag_cal_logs < 8u) {
				ssc_mag_cal_logs++;
				say("sensors-ssc: mag_cal #%u bias=(%d,%d,%d) mUT status=%llu\n",
				    ssc_mag_cal_logs, b[0], b[1], b[2], (unsigned long long)cal_status);
			}
		}
	} else if (ssc_suid_is(uid, &ssc_pressure.suid)) {
		ssc_handle_pressure_sample(uid, f32, n, status, ssc_ticks);
	} else if (ssc_suid_is(uid, &ssc_als_suid)) {
		uint32_t lux = ssc_f32_bits_to_u32(f32[0], 100000u);
		uint32_t raw = n >= 2u ? ssc_f32_bits_to_u32(f32[1], 1000000u) : lux * 4u;
		uint32_t pub_lux = lux;
		lck_mtx_lock(&sensors_lck);
		if (waffle) {
			ssc_front_als_seen = true;
			pub_lux = ssc_waffle_filter_als_locked(lux);
		}
		sensor_state.sample.als_lux = pub_lux;
		sensor_state.sample.clear_raw = raw;
		sensor_state.sample.source_flags |= ANNIBALE_SENSOR_SRC_ADSP_SSC | ANNIBALE_SENSOR_SRC_FRONT_OK;
		record_environment_locked(ENV_ALS, true);
		sensor_state.sample.timestamp = mach_absolute_time();
		lck_mtx_unlock(&sensors_lck);
		if (ssc_als_logs < 8u) {
			ssc_als_logs++;
			say("sensors-ssc: ambient_light lux=%u pub=%u raw=%u status=%llu (n=%u)\n",
			    lux, pub_lux, raw, (unsigned long long)status, n);
		}
	} else if (waffle && ssc_suid_is(uid, &ssc_wise_light_suid)) {
		uint32_t lux = ssc_f32_bits_to_u32(f32[0], 100000u);
		uint32_t raw = n >= 2u ? ssc_f32_bits_to_u32(f32[1], 1000000u) : lux * 4u;
		uint32_t pub_lux = lux;
		lck_mtx_lock(&sensors_lck);
		if (!ssc_als_suid.valid) {
			ssc_front_als_seen = true;
			pub_lux = ssc_waffle_filter_als_locked(lux);
			sensor_state.sample.als_lux = pub_lux;
			sensor_state.sample.clear_raw = raw;
			sensor_state.sample.source_flags |= ANNIBALE_SENSOR_SRC_ADSP_SSC | ANNIBALE_SENSOR_SRC_FRONT_OK;
			record_environment_locked(ENV_ALS, true);
			sensor_state.sample.timestamp = mach_absolute_time();
		}
		lck_mtx_unlock(&sensors_lck);
		if (ssc_wise_logs < 8u) {
			ssc_wise_logs++;
			say("sensors-ssc: wise_light lux=%u pub=%u raw=%u status=%llu (n=%u)\n",
			    lux, pub_lux, raw, (unsigned long long)status, n);
		}
	} else if (waffle && ssc_suid_is(uid, &ssc_als_rear_suid)) {
		uint32_t lux = ssc_f32_bits_to_u32(f32[0], 100000u);
		uint32_t raw = n >= 2u ? ssc_f32_bits_to_u32(f32[1], 1000000u) : lux * 4u;
		uint32_t pub_lux = lux;
		bool used_as_primary = false;
		lck_mtx_lock(&sensors_lck);
		sensor_state.back_als_lux = lux;
		back_als_raw = raw;
		back_received_at = mach_absolute_time();
		ssc_channels |= ENV_BACK;
		sensor_state.sample.source_flags |= ANNIBALE_SENSOR_SRC_BACK_OK;
		if (!ssc_front_als_seen) {
			pub_lux = ssc_waffle_filter_als_locked(lux);
			sensor_state.sample.als_lux = pub_lux;
			sensor_state.sample.clear_raw = raw;
			sensor_state.sample.source_flags |= ANNIBALE_SENSOR_SRC_ADSP_SSC;
			record_environment_locked(ENV_ALS, true);
			sensor_state.sample.timestamp = mach_absolute_time();
			used_as_primary = true;
		}
		lck_mtx_unlock(&sensors_lck);
		if (ssc_als_rear_logs < 8u) {
			ssc_als_rear_logs++;
			if (ssc_als_rear_logs <= 3u)
				say("sensors-ssc: ambient_light_rear n=%u f32=%08x/%08x/%08x/%08x\n",
				    n, f32[0], f32[1], f32[2], f32[3]);
			say("sensors-ssc: ambient_light_rear lux=%u pub=%u raw=%u primary=%u status=%llu (n=%u)\n",
			    lux, pub_lux, raw, used_as_primary ? 1u : 0u, (unsigned long long)status, n);
		}
	} else if (waffle) {
		/* Only a scalar correlated-colour-temperature channel has an
		 * interpretable unit (Kelvin). A lux vector's undocumented third
		 * component, generic RGB channel order and white point are unknown. */
		lck_mtx_lock(&sensors_lck);
		for (unsigned i = SSC_CCT; i <= SSC_COLOR; ++i) {
			if (!ssc_srv_up || !ssc_suid_is(uid, ssc_sensors[i].suid)) continue;
			uint32_t k = ssc_f32_bits_to_u32(f32[0], 25001u);
			if (i <= SSC_ALS_CCT && n == 1u && status >= 1u && status <= 3u &&
			    k >= 1000u && k <= 25000u) {
				ssc_color.received_at = mach_absolute_time();
				ssc_color.sequence++;
				ssc_color.cct_kelvin = k;
				ssc_color.flags = ANNIBALE_COLOR_HAS_CCT;
			}
			bool log = ssc_color_logs < 3u;
			if (log) ++ssc_color_logs;
			lck_mtx_unlock(&sensors_lck);
			if (log) say("sensors-ssc: %s n=%u f32=%08x/%08x/%08x/%08x status=%llu\n",
			    ssc_sensors[i].name, n, f32[0], f32[1], f32[2], f32[3], (unsigned long long)status);
			return;
		}
		lck_mtx_unlock(&sensors_lck);
	}
}

static void
ssc_handle_prox_event(const struct ssc_suid *uid, const uint8_t *buf, size_t len)
{
	struct pb_reader r = { buf, len, 0 };
	uint64_t ptype = 0, raw_adc = 0, status = 0;
	bool has_type = false, has_adc = false, has_status = false;

	while (r.pos < r.len) {
		uint64_t tag = 0;
		if (!pb_get_varint(&r, &tag)) return;
		uint32_t field = (uint32_t)(tag >> 3), wire = (uint32_t)(tag & 7u);
		if (field == 1u && wire == 0u) {
			if (!pb_get_varint(&r, &ptype)) return;
			has_type = true;
		} else if (field == 2u && wire == 0u) {
			if (!pb_get_varint(&r, &raw_adc)) return;
			has_adc = true;
		} else if (field == 3u && wire == 0u) {
			if (!pb_get_varint(&r, &status)) return;
			has_status = true;
		} else if (!pb_skip_field(&r, wire)) {
			return;
		}
	}
	/* On K90 require explicit type/adc/status fields; on waffle (QSH proto3) default-zero
	 * fields (FAR=0, raw_adc=0, status=0) are omitted on the wire and must not drop FAR edges. */
	if (!waffle && (!has_type || !has_adc || !has_status)) {
		return;
	}
	if (ptype > 1u || raw_adc > UINT32_MAX) {
		return;
	}
	uint8_t near = ptype == 1u ? 1u : 0u;
	lck_mtx_lock(&sensors_lck);
	if (!ssc_suid_is(uid, &ssc_prox_suid)) {
		lck_mtx_unlock(&sensors_lck);
		return;
	}
	sensor_state.sample.prox_near = near;
	sensor_state.sample.prox_distance_mm = near ? 0u : 50u;
	sensor_state.sample.prox_raw = (uint32_t)raw_adc;
	record_environment_locked(ENV_PROX, true);
	sensor_state.sample.timestamp = mach_absolute_time();
	lck_mtx_unlock(&sensors_lck);
	if (ssc_prox_logs < 8u) {
		ssc_prox_logs++;
		say("sensors-ssc: proximity near=%u raw_adc=%llu status=%llu\n",
		    near, (unsigned long long)raw_adc, (unsigned long long)status);
	}
}

static bool
ssc_decode_event_msg(const uint8_t *pb, size_t pb_len, struct ssc_report_time *report, bool collect)
{
	struct pb_reader r = { pb, pb_len, 0 };
	struct ssc_suid uid = { 0, 0, false };

	while (r.pos < r.len) {
		uint64_t tag = 0, flen = 0;
		if (!pb_get_varint(&r, &tag)) return false;
		uint32_t field = (uint32_t)(tag >> 3), wire = (uint32_t)(tag & 7u);
		if (field == 1u && wire == 2u) {
			if (!pb_get_varint(&r, &flen) || flen > r.len - r.pos) return false;
			if (!ssc_decode_suid(r.buf + r.pos, (size_t)flen, &uid)) return false;
			r.pos += (size_t)flen;
		} else if (field == 2u && wire == 2u) {
			if (!pb_get_varint(&r, &flen) || flen > r.len - r.pos) return false;
			struct pb_reader er = { r.buf + r.pos, (size_t)flen, 0 };
			uint32_t msg_id = 0;
			uint64_t ssc_ticks = 0;
			bool has_ssc_ticks = false;
			const uint8_t *epayload = NULL;
			size_t epayload_len = 0;
			while (er.pos < er.len) {
				uint64_t etag = 0, ev = 0;
				if (!pb_get_varint(&er, &etag)) return false;
				uint32_t ef = (uint32_t)(etag >> 3), ew = (uint32_t)(etag & 7u);
				if (ef == 1u && ew == 5u) {
					if (!pb_get_fixed32(&er, &msg_id)) return false;
				} else if (ef == 1u && ew == 0u) {
					if (!pb_get_varint(&er, &ev)) return false;
					msg_id = (uint32_t)ev;
				} else if (ef == 2u && ew == 1u) {
					has_ssc_ticks = pb_get_fixed64(&er, &ssc_ticks);
					if (!has_ssc_ticks) {
						return false;
					}
				} else if (ef == 3u && ew == 2u) {
					if (!pb_get_varint(&er, &ev) || ev > er.len - er.pos) return false;
					epayload = er.buf + er.pos;
					epayload_len = (size_t)ev;
					er.pos += (size_t)ev;
				} else if (!pb_skip_field(&er, ew)) {
					return false;
				}
			}
			if (epayload != NULL && collect) {
				if (msg_id == SNS_STD_SENSOR_MSGID_EVENT) {
					ssc_handle_std_sensor_event(&uid, epayload, epayload_len,
					    has_ssc_ticks ? &ssc_ticks : NULL, report, true);
				}
			} else if (epayload != NULL) {
				if (msg_id == SNS_SUID_MSGID_EVENT && uid.low == SNS_SUID_LOOKUP_LOW &&
				    uid.high == SNS_SUID_LOOKUP_HIGH) {
					ssc_handle_suid_event(epayload, epayload_len);
				} else if (msg_id == SNS_STD_SENSOR_MSGID_PHYS_CFG) {
					ssc_handle_physical_config(&uid, epayload, epayload_len);
				} else if (msg_id == SNS_STD_SENSOR_MSGID_EVENT ||
				    (waffle && msg_id == SNS_MAG_CAL_MSGID_EVENT &&
				    ssc_suid_is(&uid, &ssc_mag_cal_suid))) {
					ssc_handle_std_sensor_event(&uid, epayload, epayload_len,
					    has_ssc_ticks ? &ssc_ticks : NULL, report, false);
				} else if (msg_id == SNS_PROXIMITY_MSGID_EVENT) {
					ssc_handle_prox_event(&uid, epayload, epayload_len);
				} else if (ssc_rx_diag_logs < 16u) {
					ssc_rx_diag_logs++;
					say("sensors-ssc: event msg_id=%u len=%zu suid=0x%016llx:%016llx\n",
					    msg_id, epayload_len, (unsigned long long)uid.high, (unsigned long long)uid.low);
				}
			}
			r.pos += (size_t)flen;
		} else if (!pb_skip_field(&r, wire)) {
			return false;
		}
	}
	return true;
}

static void
ssc_qrtr_rx(void *context __unused, uint32_t node, uint32_t port,
    const void *data, size_t length)
{
	const uint8_t *p = (const uint8_t *)data;
	if (length < QMI_HDR_LEN) {
		return;
	}
	lck_mtx_lock(&sensors_lck);
	bool current = ssc_srv_up && node == ssc_srv_node && port == ssc_srv_port;
	struct ssc_report_time report = {
		.arrival = mach_absolute_time(), .generation = ssc_service_generation,
		.motion_generation = ssc_motion_generation, .anchor = ssc_qtimer_anchor
	};
	lck_mtx_unlock(&sensors_lck);
	if (!current) {
		return;
	}
	uint8_t type = p[0];
	uint16_t txn = 0, msg_id = 0, body_len = 0;
	memcpy(&txn, p + 1, 2u);
	memcpy(&msg_id, p + 3, 2u);
	memcpy(&body_len, p + 5, 2u);
	if ((size_t)QMI_HDR_LEN + body_len > length) {
		return;
	}
	size_t at = QMI_HDR_LEN, end = QMI_HDR_LEN + body_len;

	if (type == QMI_HDR_TYPE_RESP && msg_id == QMI_SNS_CLIENT_RESP) {
		uint16_t qres = 0, qerr = 0;
		uint32_t sns_err = 0;
		while (at + 3u <= end) {
			uint8_t t = p[at];
			uint16_t l = 0;
			memcpy(&l, p + at + 1, 2u);
			at += 3u;
			if (at + l > end) break;
			if (t == 0x02u && l >= 4u) {
				memcpy(&qres, p + at, 2u);
				memcpy(&qerr, p + at + 2, 2u);
			} else if (t == 0x11u && l >= 4u) {
				memcpy(&sns_err, p + at, 4u);
			}
			at += l;
		}
		uint32_t resp_cap = waffle ? 24u : 6u;
		if (ssc_resp_logs < resp_cap) {
			ssc_resp_logs++;
			say("sensors-ssc: QMI resp txn=%u res=%u err=%u sns_err=%u\n", txn, qres, qerr, sns_err);
		}
		if (waffle && sns_err != 0 && txn != 0) {
			const char *retry_name = NULL;
			lck_mtx_lock(&sensors_lck);
			for (unsigned i = 0; i < SSC_SENSOR_COUNT; i++) {
				if (ssc_is_als_sensor(i) && ssc_cfg_txn[i] == txn &&
				    (ssc_als_stream_fallback & (1u << i)) == 0) {
					ssc_als_stream_fallback |= 1u << i;
					ssc_cfg_txn[i] = 0;
					ssc_pending_configs |= 1u << i;
					retry_name = ssc_sensors[i].name;
					break;
				}
			}
			lck_mtx_unlock(&sensors_lck);
			if (retry_name != NULL) {
				say("sensors-ssc: %s rejected on-change (sns_err=%u), retrying stream 2 Hz\n",
				    retry_name, sns_err);
			}
		}
	} else if (type == QMI_HDR_TYPE_IND &&
	    (msg_id == QMI_SNS_CLIENT_REPORT_IND || msg_id == QMI_SNS_CLIENT_JUMBO_IND)) {
		ssc_ind_count++;
		if (ssc_ind_count <= 8u) {
			say("sensors-ssc: QMI ind #%u msg=0x%04x len=%u\n", ssc_ind_count, msg_id, body_len);
		}
		size_t start = at;
		/* Waffle: preflight all QMI event TLVs before calibrating. The
		 * same receive timestamp and anchor are used for all samples.
		 * K90 legacy timing remains unchanged. */
		for (unsigned pass = waffle ? 0u : 1u; pass < 2u; pass++) {
			at = start;
			while (at + 3u <= end) {
				uint8_t t = p[at];
				uint16_t l = 0;
				memcpy(&l, p + at + 1, 2u);
				at += 3u;
				if (at + l > end) return;
				if (t == 0x02u && l >= 2u) {
					uint16_t pb_len = 0;
					memcpy(&pb_len, p + at, 2u);
					if ((size_t)2u + pb_len > l) return;
					if (!ssc_decode_event_msg(p + at + 2u, pb_len, &report, pass == 0u)) return;
				}
				at += l;
			}
			if (pass == 0u && (at != end || !ssc_finish_motion_time(&report))) return;
		}
	} else if (ssc_rx_diag_logs < 16u) {
		ssc_rx_diag_logs++;
		say("sensors-ssc: QMI rx type=%u txn=%u msg=0x%04x len=%u\n", type, txn, msg_id, body_len);
	}
}

static void
ssc_qrtr_server(void *context __unused, bool arrived, uint32_t service, uint32_t version __unused,
    uint32_t instance __unused, uint32_t node, uint32_t port)
{
	if (service != QMI_SVC_SNS_CLIENT) {
		return;
	}
	lck_mtx_lock(&sensors_lck);
	bool current = ssc_srv_up && ssc_srv_node == node && ssc_srv_port == port;
	if (current == arrived) {
		lck_mtx_unlock(&sensors_lck);
		return;
	}
	/* A replacement service owns a new set of SUIDs even if its predecessor has not left yet. */
	if (ssc_channels & ENV_ALS) als_received_at = 0;
	if (ssc_channels & ENV_PROX) prox_received_at = 0;
	if (ssc_channels & ENV_BACK) back_received_at = 0;
	ssc_channels = 0;
	ssc_accel.sample.received_at = ssc_gyro.sample.received_at = ssc_mag.sample.received_at = 0;
	ssc_accel.used = ssc_gyro.used = ssc_mag.used = 0;
	ssc_color.received_at = 0;
	bzero(ssc_color_suids, sizeof(ssc_color_suids));
	ssc_pressure.received_at = 0;
	ssc_als_suid.valid = ssc_prox_suid.valid = false;
	ssc_als_rear_suid.valid = ssc_wise_light_suid.valid = ssc_mag_cal_suid.valid = false;
	ssc_accel.suid.valid = ssc_gyro.suid.valid = ssc_mag.suid.valid = ssc_pressure.suid.valid = false;
	ssc_front_als_seen = false;
	ssc_als_smooth_init = false;
	ssc_mag_cal_seen = false;
	ssc_qtimer_anchor.valid = false;
	ssc_clock_last_mapped_arrival = 0;
	bzero(ssc_clock_probes, sizeof(ssc_clock_probes));
	ssc_clock_lag_streak = 0;
	ssc_motion_generation++;
	ssc_accel.last_raw = ssc_gyro.last_raw = ssc_mag.last_raw = 0;
	struct ssc_motion_diag *const diag[] = { &ssc_accel.diag, &ssc_gyro.diag, &ssc_mag.diag };
	for (unsigned k = 0; k < 3; k++) {
		diag[k]->first_raw = diag[k]->first_ap = diag[k]->last_raw = diag[k]->last_ap = 0;
	}
	ssc_accel.last_mapped = ssc_gyro.last_mapped = ssc_mag.last_mapped = 0;
	ssc_accel.pending_gap = ssc_gyro.pending_gap = ssc_mag.pending_gap = true;
	bzero(ssc_mag_bias_milli, sizeof(ssc_mag_bias_milli));
	ssc_als_stream_fallback = 0;
	bzero(ssc_cfg_txn, sizeof(ssc_cfg_txn));
	ssc_pending_configs = 0;
	ssc_pending_stops = 0;
	ssc_streaming = 0;
	ssc_sleep_paused = false;
	ssc_pending_lookups = 0;
	ssc_service_generation++;
	if (!arrived) {
		ssc_srv_up = false;
		lck_mtx_unlock(&sensors_lck);
		return;
	}
	ssc_srv_node = node;
	ssc_srv_port = port;
	ssc_srv_up = true;
	for (unsigned i = 0; i < SSC_SENSOR_COUNT; i++) {
		if (ssc_sensor_enabled(i)) {
			ssc_pending_lookups |= 1u << i;
		}
	}
	lck_mtx_unlock(&sensors_lck);
	say("sensors-ssc: SNS_CLIENT online at node %u port %u\n", node, port);
}

static uint32_t
ssc_motion_rate(unsigned sensor)
{
	if (!waffle) return SSC_MOTION_RATE_F32;
	return sensor == SSC_MAG ? SSC_WAFFLE_MAG_RATE_F32 : SSC_IMU_RATE_F32;
}

static int
ssc_send_config(uint32_t node, uint32_t port, unsigned sensor, const struct ssc_suid *suid,
    bool stream_fallback, uint16_t *txn_out)
{
	uint32_t rate_f32 = 0;

	if (sensor == SSC_ACCEL || sensor == SSC_GYRO || sensor == SSC_MAG) {
		rate_f32 = ssc_motion_rate(sensor);
	} else if (sensor == SSC_PRESSURE) {
		rate_f32 = SSC_PRESSURE_RATE_F32;
	} else if (sensor >= SSC_CCT || (stream_fallback && ssc_is_als_sensor(sensor))) {
		rate_f32 = SSC_ALS_FALLBACK_RATE_F32;
	}
	if (rate_f32 != 0) {
		uint8_t cfg[8];
		struct pb_writer w = { cfg, sizeof(cfg), 0, false };
		pb_put_fixed32(&w, 1u, rate_f32);
		return ssc_send_pb_txn(node, port, suid->low, suid->high,
		    SNS_STD_SENSOR_MSGID_CONFIG, cfg, w.pos, txn_out);
	}
	return ssc_send_pb_txn(node, port, suid->low, suid->high,
	    SNS_STD_SENSOR_MSGID_ON_CHANGE, NULL, 0, txn_out);
}

enum ssc_request { SSC_LOOKUP, SSC_CONFIG, SSC_STOP };

/*
 * Motion and ambient-light sensors wake the application processor continuously
 * (200 Hz accel/gyro + 50 Hz mag on OnePlus 12). Pause display-dependent SSC
 * streams while the panel is off and resume them on wake; keep proximity running
 * so calls can still blank/unblank the screen cleanly.
 */
static void
ssc_follow_demand(void)
{
	bool dark = annibale_display_is_off();

	lck_mtx_lock(&sensors_lck);
	if (!ssc_srv_up) {
		lck_mtx_unlock(&sensors_lck);
		return;
	}
	if (dark) {
		ssc_pending_stops |= (ssc_streaming & SSC_RESTS);
		ssc_pending_configs &= ~SSC_RESTS;
		ssc_sleep_paused = true;
	} else {
		ssc_pending_stops &= ~SSC_RESTS;
		if (ssc_sleep_paused) {
			ssc_sleep_paused = false;
			ssc_sleep_resumes++;
			ssc_accel.pending_gap = ssc_gyro.pending_gap = ssc_mag.pending_gap = true;
			ssc_clock_lag_streak = 0;
			ssc_als_smooth_init = false;
		}
		for (unsigned i = 0; i < SSC_SENSOR_COUNT; i++) {
			uint32_t bit = 1u << i;
			if ((SSC_RESTS & bit) != 0u && ssc_sensors[i].suid != NULL &&
			    ssc_sensors[i].suid->valid && ssc_sensor_enabled(i) &&
			    (ssc_streaming & bit) == 0u) {
				ssc_pending_configs |= bit;
			}
		}
	}
	lck_mtx_unlock(&sensors_lck);
}

static void
ssc_run_request(unsigned sensor, enum ssc_request request, uint64_t generation)
{
	bool lookup = (request == SSC_LOOKUP);
	uint32_t *pending = lookup ? &ssc_pending_lookups :
	    (request == SSC_STOP ? &ssc_pending_stops : &ssc_pending_configs);
	uint32_t bit = 1u << sensor;
	struct ssc_suid suid = { 0 };
	bool stream_fb = false;

	lck_mtx_lock(&sensors_lck);
	if (ssc_service_generation != generation || (*pending & bit) == 0) {
		lck_mtx_unlock(&sensors_lck);
		return;
	}
	uint32_t node = ssc_srv_node;
	uint32_t port = ssc_srv_port;
	if (!lookup) {
		suid = *ssc_sensors[sensor].suid;
		stream_fb = (ssc_als_stream_fallback & bit) != 0;
	}
	lck_mtx_unlock(&sensors_lck);

	const char *name = ssc_sensors[sensor].name;
	uint16_t txn = 0;
	bool all_matches = waffle && (ssc_is_als_sensor(sensor) || sensor == SSC_OIS || sensor == SSC_OIS_SYSTEM);
	int err = lookup ? ssc_send_suid_lookup(node, port, name, all_matches) :
	    (request == SSC_CONFIG ? ssc_send_config(node, port, sensor, &suid, stream_fb, &txn) :
	     ssc_send_pb(node, port, suid.low, suid.high, SNS_CLIENT_MSGID_DISABLE, NULL, 0));
	/* The ADSP transport returned before publishing the datagram. Try on the next worker tick. */
	if (err == EAGAIN || err == ENOMEM || err == ENOTCONN || err == EIO) {
		return;
	}
	lck_mtx_lock(&sensors_lck);
	if (ssc_service_generation == generation) {
		*pending &= ~bit;
		if (!lookup && err == 0) {
			if (request == SSC_CONFIG) {
				ssc_cfg_txn[sensor] = txn;
				ssc_streaming |= bit;
			} else {
				ssc_streaming &= ~bit;
				ssc_sleep_stops++;
			}
		}
	}
	lck_mtx_unlock(&sensors_lck);
	if (request == SSC_STOP) {
		if (err != 0 || ssc_stop_logs < 24u) {
			ssc_stop_logs++;
			say("sensors-ssc: %s rests (display off) err=%d\n", name, err);
		}
	} else if (err != 0) {
		say("sensors-ssc: %s %s failed err=%d\n", lookup ? "SUID lookup" : "subscription", name, err);
	} else if (lookup) {
		say("sensors-ssc: SUID lookup \"%s\"%s -> err=%d\n", name, all_matches ? " (all)" : "", err);
	} else if (sensor == SSC_ACCEL || sensor == SSC_GYRO || sensor == SSC_MAG) {
		say("sensors-ssc: subscribed %s (stream %u Hz) err=%d\n", name,
		    ssc_f32_bits_to_u32(ssc_motion_rate(sensor), 1000u), err);
	} else if (sensor == SSC_PRESSURE) {
		say("sensors-ssc: subscribed %s (stream %u Hz) err=%d\n", name,
		    ssc_f32_bits_to_u32(SSC_PRESSURE_RATE_F32, 1000u), err);
	} else if (stream_fb || sensor >= SSC_CCT) {
		say("sensors-ssc: subscribed %s (stream %u Hz fallback) err=%d\n", name,
		    ssc_f32_bits_to_u32(SSC_ALS_FALLBACK_RATE_F32, 1000u), err);
	} else {
		say("sensors-ssc: subscribed %s (on-change) err=%d\n", name, err);
	}
}

static void
sensors_ssc_tick(void)
{
	if (ssc_port == NULL) {
		return;
	}
	lck_mtx_lock(&sensors_lck);
	bool up = ssc_srv_up;
	lck_mtx_unlock(&sensors_lck);
	if (!up) {
		annibale_qrtr_fresh();
	}

	ssc_follow_demand();
	lck_mtx_lock(&sensors_lck);
	uint64_t generation = ssc_service_generation;
	uint32_t lookups = ssc_pending_lookups;
	uint32_t configs = ssc_pending_configs;
	uint32_t stops = ssc_pending_stops;
	lck_mtx_unlock(&sensors_lck);
	for (unsigned i = 0; i < SSC_SENSOR_COUNT; i++) {
		uint32_t bit = 1u << i;
		if (lookups & bit) {
			ssc_run_request(i, SSC_LOOKUP, generation);
		}
		if (configs & bit) {
			ssc_run_request(i, SSC_CONFIG, generation);
		}
		if (stops & bit) {
			ssc_run_request(i, SSC_STOP, generation);
		}
	}
}

static void
sensors_ssc_init(void)
{
	if (ssc_port != NULL) {
		return;
	}
	ssc_port = annibale_qrtr.open(ssc_qrtr_rx, ssc_qrtr_server, NULL);
	if (ssc_port == NULL) {
		say("sensors-ssc: qrtr port open failed\n");
		return;
	}
	(void)annibale_qrtr.lookup(ssc_port, QMI_SVC_SNS_CLIENT, 1u, 0u);
	sensors_ssc_tick();
}
