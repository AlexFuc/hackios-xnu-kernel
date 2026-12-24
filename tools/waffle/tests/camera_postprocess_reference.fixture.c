/*
 * Frozen scalar Wave31 reference: 3cd483d, pinned 3b33f37 userland,
 * camera-wave31.patch already applied. The host tests compare the entire
 * output buffer with this unoptimized math (padding included).
 */
bool
isp_hdr_merge_raw10_reference(const struct annibale_camera_frame *f, const uint8_t *base_raw,
    const uint8_t *const *alt_raws, unsigned n_alt, uint8_t *out_raw)
{
	if (f == NULL || base_raw == NULL || alt_raws == NULL || out_raw == NULL ||
	    n_alt == 0u || f->width < 64u || f->height < 64u || (f->width & 3u) != 0u ||
	    f->stride < (f->width * 5u) / 4u) {
		return false;
	}
	if (n_alt > 3u) {
		n_alt = 3u;
	}
	const uint32_t w = f->width, h = f->height, stride = f->stride;
	const int black = (int)f->black;
	const float gain_x = (f->gain_unity > 0u && f->gain > 0u) ?
	    ((float)f->gain / (float)f->gain_unity) : 1.0f;
	const float read_var = (2.5f * gain_x) * (2.5f * gain_x);
	const float shot_k = 0.85f * gain_x;

	int r_pos, b_pos;
	cell_places(f->bayer, &r_pos, &b_pos);
	const uint32_t g_col = (r_pos == 0 || b_pos == 0) ? 1u : 0u;

	enum { TILE = 32u, DEGHOST_MAD = 65u };
	const uint32_t tx_cnt = (w + TILE - 1u) / TILE;

	for (uint32_t ty = 0; ty < h; ty += TILE) {
		uint32_t y_end = ty + TILE < h ? ty + TILE : h;
		uint32_t th = y_end - ty;
		for (uint32_t tx_i = 0; tx_i < tx_cnt; tx_i++) {
			uint32_t tx = tx_i * TILE;
			uint32_t x_end = tx + TILE < w ? tx + TILE : w;
			uint32_t tw = x_end - tx;
			int best_dx[3] = { 0, 0, 0 }, best_dy[3] = { 0, 0, 0 };
			bool alt_ok[3] = { false, false, false };

			/* Coarse-to-fine even-offset tile alignment on green channel (16 samples/tile). */
			for (unsigned k = 0; k < n_alt; k++) {
				const uint8_t *alt = alt_raws[k];
				if (alt == NULL) {
					continue;
				}
				int cdx = 0, cdy = 0;
				uint32_t best_sad = UINT32_MAX;
				for (int dy = -8; dy <= 8; dy += 4) {
					for (int dx = -8; dx <= 8; dx += 4) {
						uint32_t sad = 0, cnt = 0;
						for (uint32_t sy = 2u; sy + 2u < th; sy += 8u) {
							int ay = (int)(ty + sy) + dy;
							if (ay < 0 || ay >= (int)h) continue;
							for (uint32_t sx = g_col; sx + 2u < tw; sx += 8u) {
								int ax = (int)(tx + sx) + dx;
								if (ax < 0 || ax >= (int)w) continue;
								int diff = (int)raw10_px(base_raw, stride, tx + sx, ty + sy) -
								    (int)raw10_px(alt, stride, (uint32_t)ax, (uint32_t)ay);
								sad += (uint32_t)(diff < 0 ? -diff : diff);
								cnt++;
							}
						}
						if (cnt > 0u) {
							uint32_t mad = sad / cnt;
							if (mad < best_sad || (mad == best_sad && dx*dx + dy*dy < cdx*cdx + cdy*cdy)) {
								best_sad = mad;
								cdx = dx;
								cdy = dy;
							}
						}
					}
				}
				int fdx = cdx, fdy = cdy;
				for (int oy = -2; oy <= 2; oy += 2) {
					for (int ox = -2; ox <= 2; ox += 2) {
						if (ox == 0 && oy == 0) continue;
						int dx = cdx + ox, dy = cdy + oy;
						uint32_t sad = 0, cnt = 0;
						for (uint32_t sy = 2u; sy + 2u < th; sy += 8u) {
							int ay = (int)(ty + sy) + dy;
							if (ay < 0 || ay >= (int)h) continue;
							for (uint32_t sx = g_col; sx + 2u < tw; sx += 8u) {
								int ax = (int)(tx + sx) + dx;
								if (ax < 0 || ax >= (int)w) continue;
								int diff = (int)raw10_px(base_raw, stride, tx + sx, ty + sy) -
								    (int)raw10_px(alt, stride, (uint32_t)ax, (uint32_t)ay);
								sad += (uint32_t)(diff < 0 ? -diff : diff);
								cnt++;
							}
						}
						if (cnt > 0u) {
							uint32_t mad = sad / cnt;
							if (mad < best_sad || (mad == best_sad && dx*dx + dy*dy < fdx*fdx + fdy*fdy)) {
								best_sad = mad;
								fdx = dx;
								fdy = dy;
							}
						}
					}
				}
				if (best_sad <= DEGHOST_MAD) {
					best_dx[k] = fdx & ~1;
					best_dy[k] = fdy & ~1;
					alt_ok[k] = true;
				}
			}

			if (!alt_ok[0] && !alt_ok[1] && !alt_ok[2]) {
				/* No aligned alternate: the biweight reduces to exactly the base.
				 * Copy just this tile, preserving row padding and the Bayer phase. */
				for (uint32_t y = ty; y < y_end; ++y) {
					size_t off = (size_t)y * stride + (size_t)(tx / 4) * 5;
					if (out_raw != base_raw) memcpy(out_raw + off, base_raw + off, (size_t)(tw / 4) * 5);
				}
				continue;
			}

			/* Shot-noise-calibrated Tukey-biweight pixel merge, packed back to MIPI RAW10. */
			for (uint32_t y = ty; y < y_end; y++) {
				uint8_t *dst_row = out_raw + (size_t)y * stride;
				for (uint32_t x = tx; x + 3u < x_end; x += 4u) {
					uint16_t out4[4];
					for (uint32_t lane = 0; lane < 4u; lane++) {
						uint32_t px = x + lane;
						uint16_t b = raw10_px(base_raw, stride, px, y);
						float sig = (float)(b > (uint16_t)black ? b - (uint16_t)black : 0);
						float c2 = 9.0f * (read_var + shot_k * sig);
						if (c2 < 256.0f) c2 = 256.0f;
						float inv_c2 = 1.0f / c2;
						float num = (float)b, den = 1.0f;
						for (unsigned k = 0; k < n_alt; k++) {
							if (!alt_ok[k]) continue;
							int ax = (int)px + best_dx[k];
							int ay = (int)y + best_dy[k];
							if (ax < 0 || ax >= (int)w || ay < 0 || ay >= (int)h) continue;
							uint16_t a = raw10_px(alt_raws[k], stride, (uint32_t)ax, (uint32_t)ay);
							float d = (float)a - (float)b;
							float u2 = d * d * inv_c2;
							if (u2 < 1.0f) {
								float t = 1.0f - u2;
								float wk = t * t;
								num += wk * (float)a;
								den += wk;
							}
						}
						int mv = (int)(num / den + 0.5f);
						out4[lane] = (uint16_t)(mv < 0 ? 0 : mv > 1023 ? 1023 : mv);
					}
					raw10_pack4(dst_row + (size_t)(x >> 2) * 5u, out4[0], out4[1], out4[2], out4[3]);
				}
			}
		}
	}
	return true;
}

void
isp_still_ltm_y_reference(const struct isp *isp, const struct annibale_camera_frame *f, uint8_t *y, size_t y_stride,
    uint32_t width, uint32_t height, bool video_range, bool hdr_merged)
{
	(void)f;
	if (y == NULL || width < 16u || height < 16u || y_stride < width) {
		return;
	}
	float drc = isp != NULL ? isp->drc : 1.0f;
	if (!hdr_merged && drc <= 1.08f) {
		return;
	}
	const float shadow_lift = hdr_merged ? 0.28f : (drc > 1.35f ? 0.18f : 0.12f);
	const float hi_compress = hdr_merged ? 0.10f : 0.06f;
	const float y_lo = video_range ? 16.0f : 0.0f;
	const float y_hi = video_range ? 235.0f : 255.0f;
	const float inv_span = 1.0f / (y_hi - y_lo);

	enum { GW = 128, GH = 96 };
	float *grid = malloc(2u * (size_t)GW * (size_t)GH * sizeof(float));
	if (grid == NULL) {
		return;
	}
	float *base = grid + (size_t)GW * (size_t)GH;

	for (int gy = 0; gy < GH; gy++) {
		uint32_t sy0 = (uint32_t)((uint64_t)gy * height / GH);
		uint32_t sy1 = (uint32_t)((uint64_t)(gy + 1) * height / GH);
		if (sy1 <= sy0) sy1 = sy0 + 1u;
		for (int gx = 0; gx < GW; gx++) {
			uint32_t sx0 = (uint32_t)((uint64_t)gx * width / GW);
			uint32_t sx1 = (uint32_t)((uint64_t)(gx + 1) * width / GW);
			if (sx1 <= sx0) sx1 = sx0 + 1u;
			uint32_t sum = 0, cnt = 0;
			uint32_t step_y = (sy1 - sy0) > 8u ? (sy1 - sy0) / 4u : 1u;
			uint32_t step_x = (sx1 - sx0) > 8u ? (sx1 - sx0) / 4u : 1u;
			for (uint32_t sy = sy0; sy < sy1; sy += step_y) {
				const uint8_t *row = y + (size_t)sy * y_stride;
				for (uint32_t sx = sx0; sx < sx1; sx += step_x) {
					sum += row[sx];
					cnt++;
				}
			}
			grid[gy * GW + gx] = cnt > 0u ? (float)sum / (float)cnt : y_lo;
		}
	}

	static const float sw[3] = { 1.0f, 0.78f, 0.41f };
	const float inv_2sr2 = 1.0f / (2.0f * 28.0f * 28.0f);
	for (int gy = 0; gy < GH; gy++) {
		for (int gx = 0; gx < GW; gx++) {
			float center = grid[gy * GW + gx];
			float wsum = 0.0f, vsum = 0.0f;
			for (int dy = -2; dy <= 2; dy++) {
				int ny = gy + dy;
				if (ny < 0) ny = 0; else if (ny >= GH) ny = GH - 1;
				float wy = sw[dy < 0 ? -dy : dy];
				for (int dx = -2; dx <= 2; dx++) {
					int nx = gx + dx;
					if (nx < 0) nx = 0; else if (nx >= GW) nx = GW - 1;
					float val = grid[ny * GW + nx];
					float diff = val - center;
					float rw = 1.0f / (1.0f + diff * diff * inv_2sr2);
					float w = wy * sw[dx < 0 ? -dx : dx] * rw;
					vsum += w * val;
					wsum += w;
				}
			}
			base[gy * GW + gx] = wsum > 0.0f ? vsum / wsum : center;
		}
	}

	const float scale_x = (float)(GW - 1) / (float)(width - 1u);
	const float scale_y = (float)(GH - 1) / (float)(height - 1u);
	for (uint32_t row = 0; row < height; row++) {
		float fy = (float)row * scale_y;
		int gy = (int)fy;
		if (gy > GH - 2) gy = GH - 2;
		float ty = fy - (float)gy;
		const float *b0 = base + gy * GW;
		const float *b1 = b0 + GW;
		float b_row[GW];
		for (int gx = 0; gx < GW; gx++) {
			b_row[gx] = b0[gx] + (b1[gx] - b0[gx]) * ty;
		}
		uint8_t *dst = y + (size_t)row * y_stride;
		for (uint32_t x = 0; x < width; x++) {
			float fx = (float)x * scale_x;
			int gx = (int)fx;
			if (gx > GW - 2) gx = GW - 2;
			float tx = fx - (float)gx;
			float b_val = b_row[gx] + (b_row[gx + 1] - b_row[gx]) * tx;
			float yn = ((float)dst[x] - y_lo) * inv_span;
			float bn = (b_val - y_lo) * inv_span;
			if (bn < 0.0f) bn = 0.0f; else if (bn > 1.0f) bn = 1.0f;
			float b_out = bn;
			if (bn < 0.45f) {
				float s = (0.45f - bn) / 0.45f;
				float toe = bn <= 0.03f ? 0.0f : (bn >= 0.12f ? 1.0f : (bn - 0.03f) / 0.09f);
				b_out = bn * (1.0f + shadow_lift * s * s * toe);
			} else if (bn > 0.72f) {
				float h = (bn - 0.72f) / 0.28f;
				b_out = bn * (1.0f - hi_compress * h * h);
			}
			float out_n = b_out + (yn - bn) * 1.04f;
			float out_v = y_lo + out_n * (y_hi - y_lo) + 0.5f;
			dst[x] = (uint8_t)(out_v < y_lo ? y_lo : out_v > y_hi ? y_hi : out_v);
		}
	}
	free(grid);
}

void
isp_still_usm_y_reference(const struct isp *isp, const struct annibale_camera_frame *f, uint8_t *y, size_t y_stride,
    uint32_t width, uint32_t height, bool video_range)
{
	if (y == NULL || width < 3 || height < 3 || y_stride < width) {
		return;
	}
	float gain = (f != NULL && f->gain_unity > 0 && f->gain > 0) ?
	    ((float)f->gain / (float)f->gain_unity) * (isp != NULL && isp->digital > 1.0f ? isp->digital : 1.0f) : 1.0f;
	int strength_q8, coring;
	if (gain <= 2.0f) {
		strength_q8 = 72;       /* ~0.28 */
		coring = 4;
	} else if (gain <= 6.0f) {
		strength_q8 = 64;       /* 0.25 */
		coring = 6;
	} else if (gain <= 12.0f) {
		strength_q8 = 48;       /* ~0.19 */
		coring = 9;
	} else {
		strength_q8 = 36;       /* ~0.14 */
		coring = 12;
	}
	int y_min = video_range ? 16 : 0;
	int y_max = video_range ? 235 : 255;

	uint8_t *scratch = malloc(2u * (size_t)width);
	if (scratch == NULL) {
		return;
	}
	uint8_t *prev = scratch;
	uint8_t *cur = scratch + width;
	memcpy(prev, y, width);
	memcpy(cur, y + y_stride, width);

	for (uint32_t row = 1; row + 1 < height; row++) {
		uint8_t *dst = y + (size_t)row * y_stride;
		const uint8_t *next = y + (size_t)(row + 1) * y_stride;
		for (uint32_t x = 1; x + 1 < width; x++) {
			int blur = (prev[x - 1] + 2 * prev[x] + prev[x + 1] +
			    2 * cur[x - 1] + 4 * cur[x] + 2 * cur[x + 1] +
			    next[x - 1] + 2 * next[x] + next[x + 1] + 8) >> 4;
			int diff = (int)cur[x] - blur;
			int eff;
			if (diff > coring) {
				eff = diff - coring;
			} else if (diff < -coring) {
				eff = diff + coring;
			} else {
				continue;
			}
			if (cur[x] < 32u) {
				eff = (eff * (int)cur[x]) / 32;
			}
			int delta = eff >= 0 ? (eff * strength_q8 + 128) / 256 : -(((-eff) * strength_q8 + 128) / 256);
			if (delta > 20) {
				delta = 20;
			} else if (delta < -20) {
				delta = -20;
			}
			int out_v = (int)cur[x] + delta;
			dst[x] = (uint8_t)(out_v < y_min ? y_min : out_v > y_max ? y_max : out_v);
		}
		uint8_t *tmp = prev;
		prev = cur;
		cur = tmp;
		if (row + 2 < height) {
			memcpy(cur, next, width);
		}
	}
	free(scratch);
}
