/* RAW10 video. Retain both green phases at native pitch. On each Bayer row the
 * other colour supplies R-G or B-G at its own sites, two sites apart in both
 * dimensions. Reconstruct RGB in linear light before the CCM. */
struct video_axis {
	int centre;
	int16_t left, right;
};

/* Project pixel centres into the full-resolution crop. A symmetric low-pass
 * term on reduction leaves the centre of mass unchanged. At 4:3 reduction
 * and beyond, the centre and its neighbours have equal total weight, so
 * alternation at the input Nyquist frequency cancels at every phase. */
static struct video_axis
video_axis(float pos, float step)
{
	int centre = (int)(pos + 0.5f);
	float d = pos - centre;
	float extra = fminf(0.5f, fmaxf(0, 2.0f * (step - 1) / step)) * (0.5f - fabsf(d));
	return (struct video_axis){ centre, (int16_t)((extra + fmaxf(0, -d)) * 32768 + 0.5f),
		(int16_t)((extra + fmaxf(0, d)) * 32768 + 0.5f) };
}

/* Eight output pixels span at most 16 native sites. TBL gathers the pairs of
 * bytes of each int16_t. Red and blue each have their own horizontal origin. */
struct video_map {
	int g0, d0[2];
	uint16_t green[8], colour[2][8];
	int16_t left[8], right[8], mix[2][8];
};

struct video_row {
	int y;
	int16_t *g, *delta;
};

struct video_lines {
	uint32_t x0, y0, cw, ch;
	int red;
	struct pipe pipe;
	struct video_map *map;
	struct video_row row[4];
	int raw_y[5];
	int16_t *raw[5], *green, *delta;
};

static void
video_map_x(struct video_lines *v, uint32_t width, uint32_t sensor_width)
{
	float step = 2.0f * v->cw / width;
	for (uint32_t x = 0; x < width; x += 8) {
		struct video_map *m = v->map + x / 8;
		for (unsigned i = 0; i < 8; i++) {
			float sx = 2 * v->x0 + ((x + i < width ? x + i : width - 1) + 0.5f) * step - 0.5f;
			sx = fminf(sensor_width - 1, fmaxf(0, sx));
			struct video_axis a = video_axis(sx, step);
			if (i == 0) m->g0 = a.centre;
			m->green[i] = 0x100 + (a.centre - m->g0) * 0x202;
			m->left[i] = a.left;
			m->right[i] = a.right;
			for (int phase = 0; phase < 2; phase++) {
				float pos = fminf(sensor_width / 2 - 1, fmaxf(0, (sx - phase) * 0.5f));
				int j = (int)pos;
				if (i == 0) m->d0[phase] = j;
				m->colour[phase][i] = 0x100 + (j - m->d0[phase]) * 0x202;
				m->mix[phase][i] = (int16_t)((pos - j) * 32767 + 0.5f);
			}
		}
	}
}

/* dispatch_apply can render on the camera thread and on the global pool.
 * Each participating thread owns one growable buffer until that thread exits. */
static pthread_key_t video_key;
static bool video_key_ready;

static void
video_make_key(void)
{
	video_key_ready = pthread_key_create(&video_key, free) == 0;
}

static void *
video_storage(size_t bytes)
{
	static pthread_once_t once = PTHREAD_ONCE_INIT;
	if (pthread_once(&once, video_make_key) != 0 || !video_key_ready) return NULL;
	size_t *block = pthread_getspecific(video_key);
	if (!block || *block < bytes) {
		/* Keep the old binding valid until the new one is installed. */
		size_t *larger = malloc(sizeof(*larger) + bytes);
		if (!larger) return NULL;
		*larger = bytes;
		if (pthread_setspecific(video_key, larger) != 0) {
			free(larger);
			return NULL;
		}
		free(block);
		block = larger;
	}
	return block + 1;
}

/* Padding covers the rightmost table load and the last partial vector,
 * without reading past a row of the camera buffer. */
static bool
video_init(struct video_lines *v, const struct isp *isp, const struct annibale_camera_frame *f,
    uint32_t width, uint32_t height)
{
	crop(isp, f, width, height, &v->x0, &v->y0, &v->cw, &v->ch);
	/* Keep unzoomed full-FOV preview/video (including Front IMX615 2132x2132 and 1280x1280)
	 * on the fast NEON cell path (~5 ms/frame); use green-guided demosaic on zoomed crops. */
	if ((v->cw >= width && v->ch >= height) || isp->zoom < 1.5f) {
		pipe_init(isp, &v->pipe, f->black);
		return true;
	}
	if (f->width < 2 || f->height < 2) return false;
	int blue;
	cell_places(f->bayer, &v->red, &blue);
	size_t src = f->width + 32, dst = (width + 7) & ~7u;
	size_t maps = dst / 8 * sizeof(struct video_map);
	v->map = video_storage(maps + (7 * src + 8 * dst) * sizeof(int16_t));
	if (!v->map) {
		pipe_init(isp, &v->pipe, f->black);
		return true;
	}
	int16_t *p = (int16_t *)((uint8_t *)v->map + maps);
	for (int i = 0; i < 5; i++) {
		v->raw_y[i] = -1;
		v->raw[i] = p + 2;
		p += src;
	}
	v->green = p + 1;
	v->delta = p + src;
	p += 2 * src;
	for (int i = 0; i < 4; i++) {
		v->row[i] = (struct video_row){ -1, p, p + dst };
		p += 2 * dst;
	}
	/* RAW rows already include white balance and carry one fractional bit.
	 * Apply Bradford/D65 linear sRGB -> Display-P3 D65 when color_space == 1, matching pipe_init(). */
	static const float m_srgb_to_p3[3][3] = {
		{ 0.822462f, 0.177538f, 0.000000f },
		{ 0.033194f, 0.966806f, 0.000000f },
		{ 0.017083f, 0.072397f, 0.910520f },
	};
	float eff[3][3];
	if (isp->color_space == 1) {
		for (int c = 0; c < 3; c++) {
			for (int j = 0; j < 3; j++) {
				eff[c][j] = m_srgb_to_p3[c][0] * isp->ccm[0][j] +
				    m_srgb_to_p3[c][1] * isp->ccm[1][j] +
				    m_srgb_to_p3[c][2] * isp->ccm[2][j];
			}
		}
	} else {
		memcpy(eff, isp->ccm, sizeof(eff));
	}
	float scale = isp->digital * (LUT_WHITE / (2.0f * (f->black < WHITE ? WHITE - f->black : 1)));
	for (int i = 0; i < 3; i++)
		for (int j = 0; j < 3; j++) v->pipe.m[i][j] = eff[i][j] * scale;
	video_map_x(v, width, f->width);
	return true;
}

/* Four consecutive packed groups occupy 20 bytes, including the tail of a
 * tightly packed row. The two overlapping loads read exactly those bytes. */
static inline uint8x16x2_t
video_unpack16(const uint8_t *p)
{
	uint8x16x2_t bytes = { { vld1q_u8(p), vld1q_u8(p + 4) } };
	uint8x16_t hi = vqtbl2q_u8(bytes, (uint8x16_t){ 0,1,2,3, 5,6,7,8, 10,11,12,13, 15,28,29,30 });
	uint8x16_t lo = vqtbl2q_u8(bytes, (uint8x16_t){ 4,4,4,4, 9,9,9,9, 14,14,14,14, 31,31,31,31 });
	lo = vshlq_u8(lo, (int8x16_t){ 0,-2,-4,-6, 0,-2,-4,-6, 0,-2,-4,-6, 0,-2,-4,-6 });
	return (uint8x16x2_t){ { hi, vandq_u8(lo, vdupq_n_u8(3)) } };
}

static inline int16x8_t
video_raw8(uint8x8_t hi, uint8x8_t lo, uint16x8_t black, int16x8_t gain)
{
	uint16x8_t sample = vaddw_u8(vshll_n_u8(hi, 2), lo);
	uint16x8_t value = vqsubq_u16(sample, black);
	return vqrdmulhq_s16(vreinterpretq_s16_u16(vshlq_n_u16(value, 5)), gain);
}

static int16_t *
video_raw(struct video_lines *v, const struct isp *isp, const struct annibale_camera_frame *f,
    const uint8_t *raw, int y)
{
	/* Mirror the row inside the sensor to keep the CFA phase at the edges. */
	if (y < 0) y = -y;
	if (y >= (int)f->height) y = abs(2 * (int)f->height - 2 - y);
	int slot = y % 5;
	int16_t *out = v->raw[slot];
	if (v->raw_y[slot] == y) return out;
	v->raw_y[slot] = y;
	const uint8_t *input = raw + (size_t)y * f->stride;
	uint32_t w = f->width;
	int red = (y & 1) == (v->red >> 1);
	int phase = (v->red & 1) ^ !red;
	int ca = phase == 0 ? (red ? 0 : 2) : 1;
	int cb = phase == 1 ? (red ? 0 : 2) : 1;
	uint16x8_t black = vdupq_n_u16(f->black);
	uint32_t x = 0;
	float gx = (float)(LSC_W - 1) / (w - 1), gy = (float)y * (LSC_H - 1) / (f->height - 1);
	int iy = (int)gy > LSC_H - 2 ? LSC_H - 2 : (int)gy;
	float fy = gy - iy;
	for (int k = 0; x < w; k++) {
		float a[2], slope[2];
		for (int i = 0; i < 2; i++) {
			int c = i ? cb : ca;
			float gain = isp->wb[c] * 2048.0f;
			float left = 1, right = 1;
			if (isp->lsc.on) {
				const float (*grid)[LSC_W] = isp->lsc.gain[c];
				left = grid[iy][k] * (1 - fy) + grid[iy + 1][k] * fy;
				right = grid[iy][k + 1] * (1 - fy) + grid[iy + 1][k + 1] * fy;
			}
			slope[i] = gain * (right - left) * gx;
			a[i] = gain * left + gain * (right - left) * ((float)(x + i) * gx - k);
		}
		uint32_t limit = isp->lsc.on ? (uint32_t)(k + 1) * (w - 1) / (LSC_W - 1) + 1 : w;
		float32x4_t d = { slope[0], slope[1], slope[0], slope[1] };
		float32x4_t gain = { a[0], a[1], a[0] + 2 * slope[0], a[1] + 2 * slope[1] };
		for (; x + 16 <= limit; x += 16) {
			uint8x16x2_t bytes = video_unpack16(input + (x / 4) * 5);
			for (int i = 0; i < 2; i++) {
				int16x8_t fixed = vcombine_s16(vqmovn_s32(vcvtnq_s32_f32(gain)),
				    vqmovn_s32(vcvtnq_s32_f32(gain + d * 4)));
				vst1q_s16(out + x + 8 * i, video_raw8(i ? vget_high_u8(bytes.val[0]) : vget_low_u8(bytes.val[0]),
				    i ? vget_high_u8(bytes.val[1]) : vget_low_u8(bytes.val[1]), black, fixed));
				gain += d * 8;
			}
		}
		/* Finish the partial RAW10 group at a shading boundary before loading the next 16 sites. */
		for (; x < w && x < ((limit + 3) & ~3u); x++) {
			const uint8_t *g = input + (x / 4) * 5;
			int sample = (g[x % 4] << 2 | ((g[4] >> (2 * (x % 4))) & 3)) - (int)f->black;
			float lsc[3] = { 1, 1, 1 };
			int c = x & 1 ? cb : ca;
			if (isp->lsc.on) lsc_at(isp, (float)x / (w - 1), (float)y / (f->height - 1), lsc);
			out[x] = (int16_t)fminf(32767, fmaxf(0, sample * isp->wb[c] * lsc[c] * 2 + 0.5f));
		}
	}
	out[-2] = w > 2 ? out[2] : out[0];
	out[-1] = out[1];
	out[w] = out[w - 2];
	out[w + 1] = w > 2 ? out[w - 3] : out[1];
	return out;
}

/* Fill green only at red/blue sites, following the smoother axis.
 * Keep both measured green sites. Interpolating the colour differences instead
 * of the red and blue levels keeps neutral edges in all three channels. */
static void
video_green(const int16_t *before, const int16_t *above, const int16_t *mid, const int16_t *below, const int16_t *after,
    const int16_t *edge_g, int w, int phase, int16_t *green, int16_t *delta)
{
	const int16_t *dv_a = edge_g ? edge_g : above;
	for (int x = 0; x < w; x += 8) {
		int16x8_t here = vld1q_s16(mid + x);
		int16x8_t left = vld1q_s16(mid + x - 1), right = vld1q_s16(mid + x + 1);
		int16x8_t up = vld1q_s16(above + x), down = vld1q_s16(below + x);
		int16x8_t dh = vabdq_s16(left, right), dv = vabdq_s16(vld1q_s16(dv_a + x), down);
		/* At a stripe maximum the adjacent greens can tie. Compare the same colour two sites away. */
		dh = vqaddq_s16(dh, vabdq_s16(here, vrhaddq_s16(vld1q_s16(mid + x - 2), vld1q_s16(mid + x + 2))));
		dv = vqaddq_s16(dv, vabdq_s16(here, vrhaddq_s16(vld1q_s16(before + x), vld1q_s16(after + x))));
		int16x8_t h = vrhaddq_s16(left, right), v = vrhaddq_s16(up, down);
		int16x8_t g = vbslq_s16(vcltq_s16(dh, dv), h, v);
		g = vbslq_s16(vceqq_s16(dh, dv), vrhaddq_s16(h, v), g);
		uint16x8_t sites = { 0xffff,0,0xffff,0,0xffff,0,0xffff,0 };
		if (phase) sites = vmvnq_u16(sites);
		g = vbslq_s16(sites, g, here);
		vst1q_s16(green + x, g);
		int16x8_t d = vsubq_s16(here, g);
		vst1_s16(delta + x / 2, vget_low_s16(phase ? vuzp2q_s16(d, d) : vuzp1q_s16(d, d)));
	}
	/* Mirroring mid[-1]==mid[1] and mid[w]==mid[w-2] collapses |left-right| to 0 on
	 * outermost R/B columns. Use the nearest interior same-channel green pair there. */
	if (w >= 4) {
		int ex = phase == 0 ? 0 : w - 1;
		int g0 = ex == 0 ? 1 : w - 2, g1 = ex == 0 ? 3 : w - 4, c2 = ex == 0 ? 2 : w - 3;
		int dh = abs(mid[g0] - mid[g1]) + abs(mid[ex] - mid[c2]);
		int dv = abs(dv_a[ex] - below[ex]) + abs(mid[ex] - ((before[ex] + after[ex] + 1) >> 1));
		int h = mid[g0], v = (above[ex] + below[ex] + 1) >> 1;
		int g = dh < dv ? h : dh > dv ? v : (h + v + 1) >> 1;
		green[ex] = (int16_t)g;
		delta[ex / 2] = (int16_t)(mid[ex] - g);
	}
	green[-1] = green[0];
	green[w] = green[w - 1];
	delta[w / 2] = delta[w / 2 - 1];
}

static inline int16x8_t
video_sites(const int16_t *src, uint8x16_t idx)
{
	uint8x16x2_t table = vld1q_u8_x2((const uint8_t *)src);
	return vreinterpretq_s16_u8(vqtbl2q_u8(table, idx));
}

static inline int16x8_t
video_filter(int16x8_t left, int16x8_t centre, int16x8_t right, int16x8_t a, int16x8_t b)
{
	return centre + vqrdmulhq_s16(left - centre, a) + vqrdmulhq_s16(right - centre, b);
}

static inline int16x8_t
video_lerp(int16x8_t a, int16x8_t b, int16x8_t weight)
{
	return a + vqrdmulhq_s16(vqsubq_s16(b, a), weight);
}

static struct video_row *
video_row(struct video_lines *v, const struct isp *isp, const struct annibale_camera_frame *f,
    const uint8_t *raw, uint32_t width, int y)
{
	if (y < 0) y = 1;
	if (y >= (int)f->height) y = (int)f->height - 2;
	struct video_row *row = v->row + (y & 3);
	if (row->y == y) return row;
	row->y = y;
	int phase = (v->red & 1) ^ (y & 1) ^ (v->red >> 1);
	int16_t *before = video_raw(v, isp, f, raw, y - 2);
	int16_t *above = video_raw(v, isp, f, raw, y - 1);
	int16_t *mid = video_raw(v, isp, f, raw, y);
	int16_t *below = video_raw(v, isp, f, raw, y + 1);
	int16_t *after = video_raw(v, isp, f, raw, y + 2);
	const int16_t *edge_g = NULL;
	if (f->height >= 4) {
		if (y == 0) edge_g = video_raw(v, isp, f, raw, 3);
		else if (y == (int)f->height - 1) edge_g = video_raw(v, isp, f, raw, (int)f->height - 4);
	}
	video_green(before, above, mid, below, after, edge_g, f->width, phase, v->green, v->delta);
	for (uint32_t x = 0; x < width; x += 8) {
		const struct video_map *m = v->map + x / 8;
		const int16_t *g = v->green + m->g0;
		uint8x16_t idx = vreinterpretq_u8_u16(vld1q_u16(m->green));
		int16x8_t value = video_filter(video_sites(g - 1, idx), video_sites(g, idx), video_sites(g + 1, idx),
		    vld1q_s16(m->left), vld1q_s16(m->right));
		vst1q_s16(row->g + x, value);
		const int16_t *d = v->delta + m->d0[phase];
		uint8x16_t indices = vreinterpretq_u8_u16(vld1q_u16(m->colour[phase]));
		vst1q_s16(row->delta + x, video_lerp(video_sites(d, indices), video_sites(d + 1, indices),
		    vld1q_s16(m->mix[phase])));
	}
	return row;
}

static inline void
video_colour(const struct isp *isp, const struct pipe *p, int16x4_t red, int16x4_t green, int16x4_t blue,
    uint8_t *rgb, int direction)
{
	float32x4_t r = vcvtq_f32_s32(vmovl_s16(red));
	float32x4_t g = vcvtq_f32_s32(vmovl_s16(green));
	float32x4_t b = vcvtq_f32_s32(vmovl_s16(blue));
	for (int c = 0; c < 3; c++) {
		float32x4_t value = r * p->m[c][0] + g * p->m[c][1] + b * p->m[c][2];
		int32x4_t at = vcvtq_s32_f32(value + 0.5f);
		at = vmaxq_s32(vdupq_n_s32(0), vminq_s32(at, vdupq_n_s32(4095)));
		for (int i = 0; i < 4; i++) rgb[i * direction + c] = isp->gamma[at[i]];
	}
}

static void
video_render_line(const struct isp *isp, const struct annibale_camera_frame *f, const uint8_t *raw,
    uint32_t width, uint32_t height, uint32_t row, uint8_t *rgb, struct video_lines *v)
{
	float step = 2.0f * v->ch / height;
	float sy = 2 * v->y0 + (row + 0.5f) * step - 0.5f;
	sy = fminf(f->height - 1, fmaxf(0, sy));
	int y = (int)sy;
	struct video_axis a = video_axis(sy, step);
	struct video_row *lines[4];
	for (int j = 0; j < 4; j++) lines[j] = video_row(v, isp, f, raw, width, y - 1 + j);
	int i = a.centre - y;
	int16x8_t top = vdupq_n_s16(a.left), bottom = vdupq_n_s16(a.right);
	int16x8_t f0 = vdupq_n_s16((int16_t)((sy - y) * 16384));
	int16x8_t f1 = vdupq_n_s16((int16_t)((sy - y + 1) * 16384));
	bool red_first = (y & 1) == (v->red >> 1);
	int direction = isp->turned ? -3 : 3;
	for (uint32_t x = 0; x < width; x += 8) {
		int16x8_t g = video_filter(vld1q_s16(lines[i]->g + x), vld1q_s16(lines[i + 1]->g + x),
		    vld1q_s16(lines[i + 2]->g + x), top, bottom);
		int16x8_t d0 = video_lerp(vld1q_s16(lines[1]->delta + x), vld1q_s16(lines[3]->delta + x), f0);
		int16x8_t d1 = video_lerp(vld1q_s16(lines[0]->delta + x), vld1q_s16(lines[2]->delta + x), f1);
		int16x8_t r = vqaddq_s16(g, red_first ? d0 : d1);
		int16x8_t b = vqaddq_s16(g, red_first ? d1 : d0);
		uint8_t tail[24];
		bool partial = x + 8 > width;
		uint8_t *out = partial ? tail : rgb + 3 * (isp->turned ? width - 1 - x : x);
		int stride = partial ? 3 : direction;
		video_colour(isp, &v->pipe, vget_low_s16(r), vget_low_s16(g), vget_low_s16(b), out, stride);
		video_colour(isp, &v->pipe, vget_high_s16(r), vget_high_s16(g), vget_high_s16(b), out + stride * 4, stride);
		if (partial) {
			for (uint32_t j = x; j < width; j++)
				memcpy(rgb + 3 * (isp->turned ? width - 1 - j : j), tail + 3 * (j - x), 3);
		}
	}
}
