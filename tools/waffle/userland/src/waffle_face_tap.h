/*
 * waffle_face_tap.h - Pure-C shared front-camera tap wire format, NV12/BGRA
 * downsampler, and MIPI RAW10 -> BGRA + simple AE helpers for the OnePlus 12
 * (waffle, SM8650) software Face ID stack.
 *
 * Used by both:
 *   1. libannibale-media.dylib (cameracaptured): publishes 320x240 sensor-native
 *      BGRA frames from IMX615 (sensor=2) only while WAFFLE_FACE_TAP_REQ_PATH
 *      exists (Face ID enrollment or foreground-camera contention).
 *   2. waffle_face_core.mm (waffle_pearld / libBKDM1.dylib / waffle_faced):
 *      consumes tap frames when /dev/annibale-camera is held by cameracaptured,
 *      or captures IMX615 RAW10 directly from /dev/annibale-camera when idle
 *      (Lock Screen Face ID unlock) and converts to the exact same 320x240
 *      sensor-native BGRA format.
 *
 * Pure C11/C++17 with no ObjC or kernel-only headers so host tests compile it
 * directly under ASan/UBSan.
 */
#ifndef WAFFLE_FACE_TAP_H
#define WAFFLE_FACE_TAP_H

#include <math.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>
#include <sys/ioccom.h>

#ifdef __cplusplus
extern "C" {
#endif

/* ---- shared front-camera preview tap wire format ------------------------- */
#define WAFFLE_FACE_TAP_MAGIC       "WFTAP01\0"
#define WAFFLE_FACE_TAP_VERSION     1u
#define WAFFLE_FACE_TAP_REQ_PATH    "/private/var/tmp/.waffle_face_tap_on"
#define WAFFLE_FACE_TAP_FRAME_PATH  "/private/var/tmp/waffle_face_tap.raw"
#define WAFFLE_FACE_TAP_TMP_PATH    "/private/var/tmp/waffle_face_tap.tmp"
#define WAFFLE_FACE_TAP_MIN_DIM     32u
#define WAFFLE_FACE_TAP_MAX_DIM     640u
#define WAFFLE_FACE_TAP_TARGET_LONG 320u
#define WAFFLE_FACE_TAP_HEADER_SIZE 48u
#define WAFFLE_FACE_TAP_SENSOR_FRONT 2u

struct waffle_face_tap_header {
	char     magic[8];
	uint32_t version;
	uint32_t width;
	uint32_t height;
	uint32_t stride;
	uint64_t seq;
	uint64_t mono_ms;
	uint32_t sensor;
	uint32_t crc32;
} __attribute__((packed));

/* ---- /dev/annibale-camera ABI mirror (checked against annibale_camera.h) - */
#define WFTAP_CAM_DEVICE             "/dev/annibale-camera"
#define WFTAP_CAM_FRONT_PROFILE_PATH "/annibale/fw/camera-ov20b-front-mode4.tab"
#define WFTAP_CAM_FRAME_MAGIC        "RWFRAME1"
#define WFTAP_CAM_PROFILE_MAGIC      "RWCTAB03"
#define WFTAP_CAM_FRONT_PROFILE_BYTES 6440u
#define WFTAP_CAM_FRONT_SENSOR       2u
#define WFTAP_CAM_FRONT_MODE         4u

#define WFTAP_CAM_CMD_EXPOSURE       1u
#define WFTAP_CAM_CMD_PROFILE        5u

#define WFTAP_CAM_INFO_NATIVE_PROFILE (1u << 5)
#define WFTAP_CAM_INFO_FRONT_MODE4    (1u << 6)

#define WFTAP_CAM_CAPTURE_STOPPED    3u
#define WFTAP_CAM_CAPTURE_STREAMING  6u
#define WFTAP_CAM_CAPTURE_BUF_DONE   (1u << 0)
#define WFTAP_CAM_CAPTURE_ADDR_MATCH (1u << 1)
#define WFTAP_CAM_CAPTURE_COMPLETE   0x3fu

struct wftap_cam_frame {
	char     magic[8];
	uint32_t header_bytes;
	uint32_t width, height;
	uint32_t stride;
	uint32_t format;
	uint32_t bayer;
	uint32_t black;
	uint64_t sequence;
	uint64_t time;
	uint32_t exposure_lines;
	uint32_t line_ns;
	uint32_t gain;
	uint32_t gain_unity;
	uint32_t gain_max;
	uint32_t frame_lines;
	uint32_t frame_lines_min;
	uint32_t frame_lines_max;
	uint32_t margin;
	uint32_t sensor;
	uint32_t focus;
	uint32_t pd_width;
	uint32_t pd_height;
	uint32_t pd_stride;
	uint32_t pd_bytes;
	uint32_t pd_flags;
};

struct wftap_cam_command {
	uint32_t command;
	uint32_t bytes;
	uint32_t a, b, c, d;
};

struct wftap_cam_info {
	uint32_t flags;
	uint16_t wide_chip_id;
	uint16_t front_chip_id;
	uint8_t  wide_slave;
	uint8_t  front_slave;
	uint8_t  active_sensor;
	uint8_t  smmu_slot;
	uint32_t csid_hw_ver;
	uint32_t ife_hw_ver;
};

struct wftap_cam_profile {
	char     magic[8];
	uint32_t bytes, sensor, mode;
	uint32_t width, height, stride, bayer;
	uint32_t lane_assign, lane_count, settle_count, virtual_channel, data_type;
	uint32_t output_pixel_clock, line_length, frame_length, fps_milli;
	uint32_t init_count, mode_count, on_count, off_count, up_count, down_count;
	uint8_t  source_sha256[32];
};

struct wftap_cam_capture {
	uint32_t state, error, flags;
	uint32_t buf_done, top_irq, rx_irq, path_irq;
	uint32_t consumed_addr, fifo_count, reset_status, wm_cfg;
	uint32_t width, height, stride, bytes;
	uint64_t dma_address, sequence, time;
};

#define WFTAP_CAMIOC_G_INFO    _IOR('C', 1, struct wftap_cam_info)
#define WFTAP_CAMIOC_CAPTURE   _IOR('C', 2, struct wftap_cam_capture)

static inline bool
wftap_cam_capture_has_frame(const struct wftap_cam_capture *c)
{
	if (c == NULL || c->error != 0u) {
		return false;
	}
	if (c->state == WFTAP_CAM_CAPTURE_STOPPED &&
	    (c->flags & WFTAP_CAM_CAPTURE_COMPLETE) == WFTAP_CAM_CAPTURE_COMPLETE) {
		return true;
	}
	if (c->state == WFTAP_CAM_CAPTURE_STREAMING &&
	    (c->flags & (WFTAP_CAM_CAPTURE_BUF_DONE | WFTAP_CAM_CAPTURE_ADDR_MATCH)) ==
	    (WFTAP_CAM_CAPTURE_BUF_DONE | WFTAP_CAM_CAPTURE_ADDR_MATCH)) {
		return true;
	}
	return false;
}

/* ---- CRC32 and tap header codec ------------------------------------------ */

static inline uint32_t
wftap_crc32(const uint8_t *data, size_t len)
{
	uint32_t crc = 0xffffffffu;
	for (size_t i = 0; i < len; i++) {
		crc ^= data[i];
		for (int k = 0; k < 8; k++) {
			crc = (crc >> 1) ^ (0xedb88320u & (0u - (crc & 1u)));
		}
	}
	return ~crc;
}

static inline void
wftap_target_dims(uint32_t src_w, uint32_t src_h, uint32_t *out_w, uint32_t *out_h)
{
	uint32_t longest = src_w > src_h ? src_w : src_h;
	if (longest == 0u) {
		*out_w = 0u;
		*out_h = 0u;
		return;
	}
	uint32_t dw = (uint32_t)(((uint64_t)src_w * WAFFLE_FACE_TAP_TARGET_LONG) / longest) & ~1u;
	uint32_t dh = (uint32_t)(((uint64_t)src_h * WAFFLE_FACE_TAP_TARGET_LONG) / longest) & ~1u;
	if (dw < WAFFLE_FACE_TAP_MIN_DIM) dw = WAFFLE_FACE_TAP_MIN_DIM;
	if (dh < WAFFLE_FACE_TAP_MIN_DIM) dh = WAFFLE_FACE_TAP_MIN_DIM;
	if (dw > WAFFLE_FACE_TAP_MAX_DIM) dw = WAFFLE_FACE_TAP_MAX_DIM;
	if (dh > WAFFLE_FACE_TAP_MAX_DIM) dh = WAFFLE_FACE_TAP_MAX_DIM;
	*out_w = dw;
	*out_h = dh;
}

static inline void
wftap_header_encode(struct waffle_face_tap_header *hdr, uint32_t width, uint32_t height,
    uint64_t seq, uint64_t mono_ms, uint32_t sensor)
{
	memset(hdr, 0, sizeof(*hdr));
	memcpy(hdr->magic, WAFFLE_FACE_TAP_MAGIC, 8);
	hdr->version = WAFFLE_FACE_TAP_VERSION;
	hdr->width = width;
	hdr->height = height;
	hdr->stride = width * 4u;
	hdr->seq = seq;
	hdr->mono_ms = mono_ms;
	hdr->sensor = sensor;
	hdr->crc32 = wftap_crc32((const uint8_t *)hdr, offsetof(struct waffle_face_tap_header, crc32));
}

static inline bool
wftap_header_valid(const struct waffle_face_tap_header *hdr, size_t total_file_bytes)
{
	if (hdr == NULL || total_file_bytes < sizeof(*hdr)) {
		return false;
	}
	if (memcmp(hdr->magic, WAFFLE_FACE_TAP_MAGIC, 8) != 0 ||
	    hdr->version != WAFFLE_FACE_TAP_VERSION) {
		return false;
	}
	if (hdr->width < WAFFLE_FACE_TAP_MIN_DIM || hdr->width > WAFFLE_FACE_TAP_MAX_DIM ||
	    hdr->height < WAFFLE_FACE_TAP_MIN_DIM || hdr->height > WAFFLE_FACE_TAP_MAX_DIM) {
		return false;
	}
	if (hdr->stride != hdr->width * 4u) {
		return false;
	}
	size_t expected = sizeof(*hdr) + (size_t)hdr->height * (size_t)hdr->stride;
	if (total_file_bytes != expected) {
		return false;
	}
	uint32_t crc = wftap_crc32((const uint8_t *)hdr,
	    offsetof(struct waffle_face_tap_header, crc32));
	return hdr->crc32 == crc;
}

/* ---- Preview downsamplers (BGRA / NV12 / 10-bit biplanar -> tight BGRA) -- */

static inline uint8_t
wftap_clamp_u8(int v)
{
	return (uint8_t)(v < 0 ? 0 : (v > 255 ? 255 : v));
}

static inline bool
wftap_downsample_bgra(const uint8_t *src, size_t src_bpr, uint32_t src_w, uint32_t src_h,
    uint8_t *dst, uint32_t dst_w, uint32_t dst_h)
{
	if (src == NULL || dst == NULL || src_w == 0u || src_h == 0u ||
	    dst_w == 0u || dst_h == 0u || src_bpr < (size_t)src_w * 4u) {
		return false;
	}
	size_t dst_bpr = (size_t)dst_w * 4u;
	for (uint32_t y = 0; y < dst_h; y++) {
		uint32_t sy = (uint32_t)(((uint64_t)y * src_h) / dst_h);
		const uint8_t *srow = src + (size_t)sy * src_bpr;
		uint8_t *drow = dst + (size_t)y * dst_bpr;
		for (uint32_t x = 0; x < dst_w; x++) {
			uint32_t sx = (uint32_t)(((uint64_t)x * src_w) / dst_w);
			memcpy(drow + (size_t)x * 4u, srow + (size_t)sx * 4u, 4u);
		}
	}
	return true;
}

static inline bool
wftap_downsample_nv12(const uint8_t *yp, size_t ys, const uint8_t *uvp, size_t uvs,
    bool is10, bool is422, uint32_t src_w, uint32_t src_h,
    uint8_t *dst, uint32_t dst_w, uint32_t dst_h)
{
	if (yp == NULL || uvp == NULL || dst == NULL || src_w < 2u || src_h < 2u ||
	    dst_w == 0u || dst_h == 0u) {
		return false;
	}
	size_t min_ys = (size_t)src_w * (is10 ? 2u : 1u);
	size_t min_uvs = (size_t)(src_w & ~1u) * (is10 ? 2u : 1u);
	if (ys < min_ys || uvs < min_uvs) {
		return false;
	}
	size_t dst_bpr = (size_t)dst_w * 4u;
	for (uint32_t y = 0; y < dst_h; y++) {
		uint32_t sy = (uint32_t)(((uint64_t)y * src_h) / dst_h);
		uint32_t uvy = is422 ? sy : (sy >> 1);
		uint8_t *drow = dst + (size_t)y * dst_bpr;
		for (uint32_t x = 0; x < dst_w; x++) {
			uint32_t sx = (uint32_t)(((uint64_t)x * src_w) / dst_w);
			uint32_t uvx = sx & ~1u;
			if (uvx + 1u >= src_w) {
				uvx = (src_w >= 2u) ? (src_w - 2u) : 0u;
			}
			int yv, cb, cr;
			if (is10) {
				const uint16_t *yr = (const uint16_t *)(const void *)(yp + (size_t)sy * ys);
				const uint16_t *uvr = (const uint16_t *)(const void *)(uvp + (size_t)uvy * uvs);
				yv = (int)(yr[sx] >> 8);
				cb = (int)(uvr[uvx] >> 8) - 128;
				cr = (int)(uvr[uvx + 1u] >> 8) - 128;
			} else {
				yv = (int)yp[(size_t)sy * ys + sx];
				cb = (int)uvp[(size_t)uvy * uvs + uvx] - 128;
				cr = (int)uvp[(size_t)uvy * uvs + uvx + 1u] - 128;
			}
			int r = yv + ((359 * cr) >> 8);
			int g = yv - ((88 * cb + 183 * cr) >> 8);
			int b = yv + ((454 * cb) >> 8);
			drow[(size_t)x * 4u + 0u] = wftap_clamp_u8(b);
			drow[(size_t)x * 4u + 1u] = wftap_clamp_u8(g);
			drow[(size_t)x * 4u + 2u] = wftap_clamp_u8(r);
			drow[(size_t)x * 4u + 3u] = 255u;
		}
	}
	return true;
}

/* ---- Direct MIPI RAW10 -> 320x240 BGRA + simple sensor AE ---------------- */

static inline void
wftap_raw10_cell(const uint8_t *top, size_t stride, uint32_t cx, uint32_t black, int v[4])
{
	const uint8_t *g0 = top + (size_t)(cx >> 1) * 5u;
	const uint8_t *g1 = g0 + stride;
	unsigned o = (cx & 1u) * 2u;

	v[0] = ((int)g0[o] << 2 | ((g0[4] >> (o * 2u)) & 3)) - (int)black;
	v[1] = ((int)g0[o + 1u] << 2 | ((g0[4] >> (o * 2u + 2u)) & 3)) - (int)black;
	v[2] = ((int)g1[o] << 2 | ((g1[4] >> (o * 2u)) & 3)) - (int)black;
	v[3] = ((int)g1[o + 1u] << 2 | ((g1[4] >> (o * 2u + 2u)) & 3)) - (int)black;
	for (int i = 0; i < 4; i++) {
		if (v[i] < 0) v[i] = 0;
	}
}

static inline uint8_t
wftap_srgb_u8(double lin)
{
	if (lin <= 0.0) return 0u;
	if (lin >= 1.0) return 255u;
	double s = (lin <= 0.0031308) ? (12.92 * lin) : (1.055 * pow(lin, 1.0 / 2.4) - 0.055);
	int iv = (int)(s * 255.0 + 0.5);
	return wftap_clamp_u8(iv);
}

/*
 * Fast 2-pass MIPI RAW10 -> tight BGRA downsampler in sensor-native coordinates.
 * Pass 1 estimates grey-world WB + display gain + AE metrics on a 64x48 subgrid;
 * Pass 2 demosaics nearest 2x2 Bayer cells with sRGB gamma into dst (dst_w x dst_h).
 */
static inline bool
wftap_raw10_to_bgra(const uint8_t *raw, size_t stride, uint32_t src_w, uint32_t src_h,
    uint32_t bayer, uint32_t black, uint8_t *dst, uint32_t dst_w, uint32_t dst_h,
    float *out_mean_g, float *out_bright_g)
{
	if (raw == NULL || dst == NULL || src_w < 4u || src_h < 4u ||
	    (src_w & 1u) != 0u || (src_h & 1u) != 0u ||
	    dst_w == 0u || dst_h == 0u || black >= 1023u) {
		return false;
	}
	size_t min_stride = ((size_t)(src_w + 3u) / 4u) * 5u;
	if (stride < min_stride) {
		return false;
	}
	static const int red_pos[4] = { 0, 1, 2, 3 };
	static const int blue_pos[4] = { 3, 2, 1, 0 };
	int r_idx = red_pos[bayer & 3u];
	int b_idx = blue_pos[bayer & 3u];
	uint32_t cells_w = src_w / 2u;
	uint32_t cells_h = src_h / 2u;
	float white = (float)(1023u - black);

	/* Pass 1: 64x48 subgrid statistics for WB, display gain, and AE. */
	const uint32_t sw = 64u, sh = 48u;
	double sum_r = 0.0, sum_g = 0.0, sum_b = 0.0;
	uint32_t hist[64];
	memset(hist, 0, sizeof(hist));
	uint32_t samples = 0u;
	for (uint32_t sy = 0; sy < sh; sy++) {
		uint32_t cy = (uint32_t)(((uint64_t)sy * cells_h) / sh);
		const uint8_t *top = raw + (size_t)cy * 2u * stride;
		for (uint32_t sx = 0; sx < sw; sx++) {
			uint32_t cx = (uint32_t)(((uint64_t)sx * cells_w) / sw);
			int v[4];
			wftap_raw10_cell(top, stride, cx, black, v);
			int rv = v[r_idx];
			int bv = v[b_idx];
			int gv = (v[0] + v[1] + v[2] + v[3] - rv - bv) >> 1;
			sum_r += (double)rv;
			sum_g += (double)gv;
			sum_b += (double)bv;
			int bin = gv >> 4;
			if (bin > 63) bin = 63;
			hist[bin]++;
			samples++;
		}
	}
	float mean_r = samples ? (float)(sum_r / samples) : 0.0f;
	float mean_g = samples ? (float)(sum_g / samples) : 0.0f;
	float mean_b = samples ? (float)(sum_b / samples) : 0.0f;
	float bright_g = 0.0f;
	uint32_t above = 0u;
	for (int i = 63; i >= 0; i--) {
		above += hist[i];
		if (above * 100u >= samples) {
			bright_g = (float)(i * 16 + 8);
			break;
		}
	}
	if (out_mean_g != NULL) *out_mean_g = mean_g;
	if (out_bright_g != NULL) *out_bright_g = bright_g;

	float wb_r = (mean_r > 4.0f && mean_g > 4.0f) ? (mean_g / mean_r) : 1.0f;
	float wb_b = (mean_b > 4.0f && mean_g > 4.0f) ? (mean_g / mean_b) : 1.0f;
	if (wb_r < 0.7f) wb_r = 0.7f;
	if (wb_r > 2.5f) wb_r = 2.5f;
	if (wb_b < 0.7f) wb_b = 0.7f;
	if (wb_b > 2.5f) wb_b = 2.5f;

	/* Gentle software exposure boost so dark/early warmup frames remain readable by Vision. */
	float target_g = 0.18f * white;
	float dgain = (mean_g > 6.0f) ? (target_g / mean_g) : 4.0f;
	if (dgain < 0.5f) dgain = 0.5f;
	if (dgain > 6.0f) dgain = 6.0f;
	float inv_white = 1.0f / white;

	uint8_t lut[1024];
	for (int i = 0; i < 1024; i++) {
		lut[i] = wftap_srgb_u8((double)i / 1023.0);
	}

	/* Pass 2: demosaic nearest Bayer cell into dst_w x dst_h BGRA. */
	size_t dst_bpr = (size_t)dst_w * 4u;
	float scale_r = wb_r * dgain * inv_white * 1023.0f;
	float scale_g = dgain * inv_white * 1023.0f;
	float scale_b = wb_b * dgain * inv_white * 1023.0f;

	for (uint32_t y = 0; y < dst_h; y++) {
		uint32_t cy = (uint32_t)(((uint64_t)y * cells_h) / dst_h);
		const uint8_t *top = raw + (size_t)cy * 2u * stride;
		uint8_t *drow = dst + (size_t)y * dst_bpr;
		for (uint32_t x = 0; x < dst_w; x++) {
			uint32_t cx = (uint32_t)(((uint64_t)x * cells_w) / dst_w);
			int v[4];
			wftap_raw10_cell(top, stride, cx, black, v);
			int rv = v[r_idx];
			int bv = v[b_idx];
			int gv = (v[0] + v[1] + v[2] + v[3] - rv - bv) >> 1;

			int ri = (int)((float)rv * scale_r + 0.5f);
			int gi = (int)((float)gv * scale_g + 0.5f);
			int bi = (int)((float)bv * scale_b + 0.5f);
			if (ri < 0) ri = 0; else if (ri > 1023) ri = 1023;
			if (gi < 0) gi = 0; else if (gi > 1023) gi = 1023;
			if (bi < 0) bi = 0; else if (bi > 1023) bi = 1023;

			drow[(size_t)x * 4u + 0u] = lut[bi];
			drow[(size_t)x * 4u + 1u] = lut[gi];
			drow[(size_t)x * 4u + 2u] = lut[ri];
			drow[(size_t)x * 4u + 3u] = 255u;
		}
	}
	return true;
}

/* Simple bounded AE step for direct IMX615 Face ID capture. */
static inline bool
wftap_compute_ae(uint32_t exposure_lines, uint32_t gain, uint32_t gain_unity,
    uint32_t gain_max, uint32_t frame_lines_min, uint32_t frame_lines_max,
    uint32_t margin, float mean_g, float bright_g, uint32_t black,
    uint32_t *out_lines, uint32_t *out_gain, uint32_t *out_frame_lines)
{
	if (exposure_lines == 0u || gain == 0u || gain_unity == 0u ||
	    gain_max < gain_unity || frame_lines_min <= margin ||
	    frame_lines_max < frame_lines_min || black >= 1023u ||
	    out_lines == NULL || out_gain == NULL || out_frame_lines == NULL) {
		return false;
	}
	double white = (double)(1023u - black);
	double target = 0.18 * white;
	double cur = mean_g > 1.0f ? (double)mean_g : 1.0;
	double ratio = target / cur;
	if (bright_g > 0.0f && (double)bright_g * ratio > 0.90 * white) {
		double cap = 0.90 * white / (double)bright_g;
		if (cap < ratio) ratio = cap;
	}
	if (ratio < 0.125) ratio = 0.125;
	if (ratio > 4.0) ratio = 4.0;
	if (ratio >= 0.85 && ratio <= 1.20) {
		return false;
	}
	double now = (double)exposure_lines * ((double)gain / (double)gain_unity);
	double want = now * pow(ratio, 0.75);
	uint32_t fast = frame_lines_min - margin;
	uint32_t longest = frame_lines_min * 2u;
	if (longest > frame_lines_max) longest = frame_lines_max;
	double max_gain = (double)gain_max / (double)gain_unity;
	double pref_gain = max_gain < 4.0 ? max_gain : 4.0;

	uint32_t lines = fast;
	uint32_t new_gain = gain_unity;
	uint32_t fl = 0u;
	if (want <= (double)fast) {
		lines = want < 4.0 ? 4u : (uint32_t)want;
		new_gain = gain_unity;
	} else if (want <= (double)fast * pref_gain) {
		lines = fast;
		new_gain = (uint32_t)((want / (double)fast) * (double)gain_unity);
	} else {
		double max_lines = (double)(longest - margin);
		double want_lines = want / pref_gain;
		if (want_lines < (double)fast) want_lines = (double)fast;
		if (want_lines > max_lines) want_lines = max_lines;
		lines = (uint32_t)want_lines;
		fl = lines + margin;
		double g = want / (double)lines;
		if (g > max_gain) g = max_gain;
		if (g < 1.0) g = 1.0;
		new_gain = (uint32_t)(g * (double)gain_unity);
	}
	if (new_gain < gain_unity) new_gain = gain_unity;
	if (new_gain > gain_max) new_gain = gain_max;
	if (lines == exposure_lines && new_gain == gain && fl == 0u) {
		return false;
	}
	*out_lines = lines;
	*out_gain = new_gain;
	*out_frame_lines = fl;
	return true;
}

#ifdef __cplusplus
}
#endif

#endif /* WAFFLE_FACE_TAP_H */
