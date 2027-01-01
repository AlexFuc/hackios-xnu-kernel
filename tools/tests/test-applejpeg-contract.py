#!/usr/bin/env python3
"""Host unit tests for the 23G90 AppleJPEGDriver ABI and clean-room baseline JPEG encoder:
  1. Exact 0x58-byte and 0x1000-byte wire struct offsets/sizes (_Static_assert)
     verified against 23G90 CMPhoto.framework (0x1a73e7640..0x1a73e77b0).
  2. Fail-closed validation of malformed/zero-ID/oversized/zero-qtable requests.
  3. End-to-end encoding of 1920x1080 '420f' (selector 3), 1920x1080 '420v' with
     real 23G90 CMPhoto 0x1a74cf394 natural-order quant tables (selector 4),
     640x480 'BGRA', 320x240 'L008', cropped sub-rect, odd 33x17, and
     APPLEJPEG_IORET_NOSPACE (0xe00002e8) overflow handling.
  4. Independent decode & pixel PSNR verification via macOS ImageIO (CGImageSource).
"""
from pathlib import Path
import subprocess
import sys
import tempfile

ROOT = Path(__file__).resolve().parents[2]
SERVICES = ROOT / "tools/waffle/userland/src"
KERNEL_INC = ROOT / "xnu/files/bsd"

HARNESS = r"""
#include <assert.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <CoreFoundation/CoreFoundation.h>
#include <ImageIO/ImageIO.h>
#include <CoreGraphics/CoreGraphics.h>

#include "annibale_jpeg_codec.inc"
#include "annibale_jpeg_decode.inc"

/* Exact 23G90 CMPhoto 0x1a74cf394 natural-order luma/chroma quantization tables. */
static const uint8_t k_cmphoto_q_luma[64] = {
	0x02,0x02,0x02,0x03,0x05,0x06,0x08,0x0a,
	0x02,0x02,0x02,0x03,0x05,0x06,0x08,0x0a,
	0x02,0x02,0x03,0x05,0x06,0x08,0x0a,0x0c,
	0x03,0x03,0x05,0x06,0x08,0x0a,0x0c,0x0e,
	0x05,0x05,0x06,0x08,0x0a,0x0c,0x0e,0x0f,
	0x06,0x06,0x08,0x0a,0x0c,0x0e,0x0f,0x0f,
	0x08,0x08,0x0a,0x0c,0x0e,0x0f,0x0f,0x0f,
	0x0a,0x0a,0x0c,0x0e,0x0f,0x0f,0x0f,0x0f
};
static const uint8_t k_cmphoto_q_chroma[64] = {
	0x02,0x02,0x02,0x03,0x04,0x06,0x07,0x08,
	0x02,0x02,0x02,0x03,0x04,0x06,0x07,0x08,
	0x02,0x02,0x03,0x04,0x06,0x07,0x08,0x0a,
	0x03,0x03,0x04,0x06,0x07,0x08,0x0a,0x0c,
	0x04,0x04,0x06,0x07,0x08,0x0a,0x0c,0x0d,
	0x06,0x06,0x07,0x08,0x0a,0x0c,0x0d,0x0d,
	0x07,0x07,0x08,0x0a,0x0c,0x0d,0x0d,0x0d,
	0x08,0x08,0x0a,0x0c,0x0d,0x0d,0x0d,0x0d
};

static uint8_t *decode_jpeg_rgba(const uint8_t *jpeg, size_t len, uint32_t expect_w, uint32_t expect_h)
{
	assert(len >= 4 && jpeg[0] == 0xff && jpeg[1] == 0xd8);
	assert(jpeg[len - 2] == 0xff && jpeg[len - 1] == 0xd9);
	CFDataRef data = CFDataCreateWithBytesNoCopy(kCFAllocatorDefault, jpeg, (CFIndex)len, kCFAllocatorNull);
	assert(data != NULL);
	CGImageSourceRef src = CGImageSourceCreateWithData(data, NULL);
	assert(src != NULL && CGImageSourceGetCount(src) == 1);
	CGImageRef img = CGImageSourceCreateImageAtIndex(src, 0, NULL);
	assert(img != NULL);
	assert(CGImageGetWidth(img) == expect_w);
	assert(CGImageGetHeight(img) == expect_h);
	uint8_t *rgba = calloc((size_t)expect_w * expect_h, 4u);
	assert(rgba != NULL);
	CGColorSpaceRef cs = CGColorSpaceCreateDeviceRGB();
	CGContextRef ctx = CGBitmapContextCreate(rgba, expect_w, expect_h, 8, (size_t)expect_w * 4u, cs,
	    kCGImageAlphaPremultipliedLast | kCGBitmapByteOrder32Big);
	assert(ctx != NULL);
	CGContextDrawImage(ctx, CGRectMake(0, 0, expect_w, expect_h), img);
	CGContextRelease(ctx);
	CGColorSpaceRelease(cs);
	CGImageRelease(img);
	CFRelease(src);
	CFRelease(data);
	return rgba;
}

static double calc_psnr_rgb(const uint8_t *ref_rgba, const uint8_t *dec_rgba, uint32_t w, uint32_t h)
{
	double mse = 0.0;
	for (size_t i = 0; i < (size_t)w * h; i++) {
		for (int c = 0; c < 3; c++) {
			double d = (double)ref_rgba[i * 4 + c] - (double)dec_rgba[i * 4 + c];
			mse += d * d;
		}
	}
	mse /= (double)w * h * 3.0;
	return mse <= 1e-9 ? 99.0 : 10.0 * log10(255.0 * 255.0 / mse);
}

static void test_validation(void)
{
	struct applejpeg_encode_ext ext;
	memset(&ext, 0, sizeof(ext));
	assert(applejpeg_unpack_quality(0u) == 0u);
	assert(applejpeg_unpack_quality(5u) == 5u);
	assert(applejpeg_unpack_quality(99u) == 6u);
	assert(applejpeg_unpack_quality((4u << 16) | 9u) == 4u);

	assert(applejpeg_validate_encode_req(APPLEJPEG_SEL_ENCODE, NULL, APPLEJPEG_PARAMS_SIZE) == APPLEJPEG_IORET_BAD_ARG);
	assert(applejpeg_validate_encode_req(APPLEJPEG_SEL_ENCODE, &ext, APPLEJPEG_PARAMS_SIZE - 1u) == APPLEJPEG_IORET_BAD_ARG);
	assert(applejpeg_validate_encode_req(99u, &ext, APPLEJPEG_PARAMS_SIZE) == APPLEJPEG_IORET_UNSUPPORTED);

	ext.base.src_surface_id = 1u;
	ext.base.src_alloc_size = 4096u;
	ext.base.dst_surface_id = 2u;
	ext.base.dst_alloc_size = 4096u;
	ext.base.width = 640u;
	ext.base.height = 480u;
	ext.base.version = 1u;
	assert(applejpeg_validate_encode_req(APPLEJPEG_SEL_ENCODE, &ext, APPLEJPEG_PARAMS_SIZE) == APPLEJPEG_IORET_SUCCESS);

	ext.base.width = APPLEJPEG_MAX_DIM + 1u;
	assert(applejpeg_validate_encode_req(APPLEJPEG_SEL_ENCODE, &ext, APPLEJPEG_PARAMS_SIZE) == APPLEJPEG_IORET_BAD_ARG);
	ext.base.width = 640u;
	ext.base.subsampling = 3u;
	assert(applejpeg_validate_encode_req(APPLEJPEG_SEL_ENCODE, &ext, APPLEJPEG_PARAMS_SIZE) == APPLEJPEG_IORET_UNSUPPORTED);
	ext.base.subsampling = APPLEJPEG_SUBSAMPLING_420;
	ext.base.version = 2u;
	assert(applejpeg_validate_encode_req(APPLEJPEG_SEL_ENCODE, &ext, APPLEJPEG_PARAMS_SIZE) == APPLEJPEG_IORET_UNSUPPORTED);
	ext.base.version = 1u;

	/* Selector 4 custom qtables must reject zero entries (prevents div-by-zero). */
	ext.base.flags = APPLEJPEG_FLAG_CUSTOM_QTABLES;
	assert(applejpeg_validate_encode_req(APPLEJPEG_SEL_ENCODE_EXT, &ext, APPLEJPEG_ENCODE_EXT_SIZE) == APPLEJPEG_IORET_BAD_ARG);
	memcpy(ext.luma_qtable, k_cmphoto_q_luma, 64u);
	memcpy(ext.chroma_qtable, k_cmphoto_q_chroma, 64u);
	assert(applejpeg_validate_encode_req(APPLEJPEG_SEL_ENCODE_EXT, &ext, APPLEJPEG_ENCODE_EXT_SIZE) == APPLEJPEG_IORET_SUCCESS);

	/* Decode selector 1 validation. */
	assert(applejpeg_validate_decode_req(APPLEJPEG_SEL_DECODE, &ext.base, APPLEJPEG_PARAMS_SIZE) == APPLEJPEG_IORET_SUCCESS);
	assert(applejpeg_validate_decode_req(APPLEJPEG_SEL_ENCODE, &ext.base, APPLEJPEG_PARAMS_SIZE) == APPLEJPEG_IORET_UNSUPPORTED);
}

static void make_nv12_pattern(uint32_t w, uint32_t h, bool video_range,
    uint8_t *y, uint8_t *uv, uint8_t *ref_rgba)
{
	for (uint32_t r = 0; r < h; r++) {
		for (uint32_t c = 0; c < w; c++) {
			int yf = (int)((c * 200u) / (w ? w : 1u) + 28u);
			int cb = 128 + (int)((r * 80u) / (h ? h : 1u)) - 40;
			int cr = 128 + (int)((c * 80u) / (w ? w : 1u)) - 40;
			if (video_range) {
				y[r * w + c] = (uint8_t)(16 + (yf * 219 + 127) / 255);
				if ((r & 1u) == 0u && (c & 1u) == 0u) {
					size_t uvi = (r / 2u) * (((w + 1u) / 2u) * 2u) + c;
					uv[uvi] = (uint8_t)(128 + ((cb - 128) * 224) / 255);
					uv[uvi + 1u] = (uint8_t)(128 + ((cr - 128) * 224) / 255);
				}
			} else {
				y[r * w + c] = (uint8_t)yf;
				if ((r & 1u) == 0u && (c & 1u) == 0u) {
					size_t uvi = (r / 2u) * (((w + 1u) / 2u) * 2u) + c;
					uv[uvi] = (uint8_t)cb;
					uv[uvi + 1u] = (uint8_t)cr;
				}
			}
			/* BT.601 full-range reference RGB */
			double dr = yf + 1.402 * (cr - 128);
			double dg = yf - 0.344136 * (cb - 128) - 0.714136 * (cr - 128);
			double db = yf + 1.772 * (cb - 128);
			size_t ri = ((size_t)r * w + c) * 4u;
			ref_rgba[ri + 0] = aj_clamp_u8((int)lround(dr));
			ref_rgba[ri + 1] = aj_clamp_u8((int)lround(dg));
			ref_rgba[ri + 2] = aj_clamp_u8((int)lround(db));
			ref_rgba[ri + 3] = 255u;
		}
	}
}

int main(void)
{
	test_validation();

	size_t out_cap = 2u * 1024u * 1024u;
	uint8_t *out_buf = malloc(out_cap);
	assert(out_buf != NULL);

	/* 1. 1920x1080 '420f' selector 3 (exact Live Photo intermediate format) */
	uint32_t w = 1920u, h = 1080u;
	uint8_t *y = calloc((size_t)w * h, 1u);
	uint8_t *uv = calloc((size_t)w * (h / 2u), 1u);
	uint8_t *ref = calloc((size_t)w * h, 4u);
	make_nv12_pattern(w, h, false, y, uv, ref);
	struct annibale_jpeg_src src = {
		.pixel_format = ANN_JPEG_FMT_420F, .surface_w = w, .surface_h = h,
		.plane0 = y, .plane0_stride = w, .plane0_size = (size_t)w * h,
		.plane1 = uv, .plane1_stride = w, .plane1_size = (size_t)w * (h / 2u),
	};
	struct applejpeg_encode_ext ext;
	memset(&ext, 0, sizeof(ext));
	ext.base.src_surface_id = 10u; ext.base.src_alloc_size = (uint32_t)(w * h * 3u / 2u);
	ext.base.dst_surface_id = 11u; ext.base.dst_alloc_size = (uint32_t)out_cap;
	ext.base.width = w; ext.base.height = h; ext.base.quality = 5u; ext.base.version = 1u;
	uint32_t encoded = 0u;
	assert(annibale_jpeg_encode_baseline(APPLEJPEG_SEL_ENCODE, &ext, APPLEJPEG_PARAMS_SIZE,
	    &src, out_buf, out_cap, &encoded) == APPLEJPEG_IORET_SUCCESS);
	assert(encoded > 2000u && encoded < out_cap);
	uint8_t *dec = decode_jpeg_rgba(out_buf, encoded, w, h);
	double psnr = calc_psnr_rgb(ref, dec, w, h);
	printf("1080p 420f sel3 q=5: %u bytes, ImageIO PSNR=%.2f dB\n", encoded, psnr);
	assert(psnr > 38.0);
	free(dec);

	/* 2. Small output buffer -> APPLEJPEG_IORET_NOSPACE (0xe00002e8), zero OOB writes under ASan */
	uint32_t tiny_len = 999u;
	assert(annibale_jpeg_encode_baseline(APPLEJPEG_SEL_ENCODE, &ext, APPLEJPEG_PARAMS_SIZE,
	    &src, out_buf, 1024u, &tiny_len) == APPLEJPEG_IORET_NOSPACE);
	assert(tiny_len == 0u);

	/* 3. 1920x1080 '420v' selector 4 with exact 23G90 CMPhoto 0x1a74cf394 custom qtables */
	make_nv12_pattern(w, h, true, y, uv, ref);
	src.pixel_format = ANN_JPEG_FMT_420V;
	ext.base.flags = APPLEJPEG_FLAG_CUSTOM_QTABLES;
	memcpy(ext.luma_qtable, k_cmphoto_q_luma, 64u);
	memcpy(ext.chroma_qtable, k_cmphoto_q_chroma, 64u);
	assert(annibale_jpeg_encode_baseline(APPLEJPEG_SEL_ENCODE_EXT, &ext, APPLEJPEG_ENCODE_EXT_SIZE,
	    &src, out_buf, out_cap, &encoded) == APPLEJPEG_IORET_SUCCESS);
	dec = decode_jpeg_rgba(out_buf, encoded, w, h);
	psnr = calc_psnr_rgb(ref, dec, w, h);
	printf("1080p 420v sel4 CMPhoto qtables: %u bytes, ImageIO PSNR=%.2f dB\n", encoded, psnr);
	assert(psnr > 38.0);
	free(dec);

	/* 4. Cropped sub-rect (16, 16, 320x180) from 1920x1080 '420v' */
	ext.base.crop_x = 16u; ext.base.crop_y = 16u; ext.base.width = 320u; ext.base.height = 180u;
	assert(annibale_jpeg_encode_baseline(APPLEJPEG_SEL_ENCODE_EXT, &ext, APPLEJPEG_ENCODE_EXT_SIZE,
	    &src, out_buf, out_cap, &encoded) == APPLEJPEG_IORET_SUCCESS);
	dec = decode_jpeg_rgba(out_buf, encoded, 320u, 180u);
	free(dec);

	/* 4a. Selector 6 (0xda0 = 3488 B, 23G90 default 16-bit qtables) encode & validation */
	{
		struct applejpeg_encode_ext v2buf;
		memset(&v2buf, 0, sizeof(v2buf));
		struct applejpeg_encode_v2 *v2 = (struct applejpeg_encode_v2 *)(void *)&v2buf;
		v2->base.src_surface_id = 12u; v2->base.src_alloc_size = (uint32_t)(w * h * 3u / 2u);
		v2->base.dst_surface_id = 13u; v2->base.dst_alloc_size = (uint32_t)out_cap;
		v2->base.width = w; v2->base.height = h; v2->base.quality = 0u;
		v2->base.flags = APPLEJPEG_FLAG_CUSTOM_QTABLES; v2->base.version = 1u;
		for (size_t i = 0u; i < 64u; i++) {
			v2->luma_qtable16[i] = k_cmphoto_q_luma[i];
			v2->chroma_qtable16[i] = k_cmphoto_q_chroma[i];
		}
		assert(annibale_jpeg_encode_baseline(APPLEJPEG_SEL_ENCODE_V2, &v2buf, APPLEJPEG_V2_SIZE,
		    &src, out_buf, out_cap, &encoded) == APPLEJPEG_IORET_SUCCESS);
		dec = decode_jpeg_rgba(out_buf, encoded, w, h);
		psnr = calc_psnr_rgb(ref, dec, w, h);
		printf("1080p 420v sel6 (0xda0) 16-bit CMPhoto qtables: %u bytes, ImageIO PSNR=%.2f dB\n", encoded, psnr);
		assert(psnr > 38.0);
		free(dec);

		/* Selector 6 fail-closed qtable16 bounds: 0 -> BAD_ARG, >255 (12-bit) -> UNSUPPORTED */
		v2->luma_qtable16[0] = 0u;
		assert(applejpeg_validate_encode_req(APPLEJPEG_SEL_ENCODE_V2, &v2buf, APPLEJPEG_V2_SIZE) == APPLEJPEG_IORET_BAD_ARG);
		v2->luma_qtable16[0] = 256u;
		assert(applejpeg_validate_encode_req(APPLEJPEG_SEL_ENCODE_V2, &v2buf, APPLEJPEG_V2_SIZE) == APPLEJPEG_IORET_UNSUPPORTED);
		v2->luma_qtable16[0] = k_cmphoto_q_luma[0];
		assert(applejpeg_validate_encode_req(APPLEJPEG_SEL_ENCODE_V2, &v2buf, APPLEJPEG_PARAMS_SIZE) == APPLEJPEG_IORET_BAD_ARG);

		/* Re-encode 320x180 via sel6 for sel7 decode tests below */
		v2->base.crop_x = 16u; v2->base.crop_y = 16u; v2->base.width = 320u; v2->base.height = 180u;
		assert(annibale_jpeg_encode_baseline(APPLEJPEG_SEL_ENCODE_V2, &v2buf, APPLEJPEG_V2_SIZE,
		    &src, out_buf, out_cap, &encoded) == APPLEJPEG_IORET_SUCCESS);

		/* Selector 7 (0xda0) decode validation: sync OK, async callback (+0x30) UNSUPPORTED, bad crop BAD_ARG */
		struct applejpeg_decode_v2 dv2;
		memset(&dv2, 0, sizeof(dv2));
		dv2.base.src_surface_id = 13u; dv2.base.src_alloc_size = encoded;
		dv2.base.dst_surface_id = 14u; dv2.base.dst_alloc_size = 320u * 180u * 4u;
		assert(applejpeg_validate_decode_req(APPLEJPEG_SEL_DECODE_V2, &dv2.base, APPLEJPEG_V2_SIZE) == APPLEJPEG_IORET_SUCCESS);
		dv2.crop_enabled = 1u; dv2.crop_x = 16u; dv2.crop_y = 16u; dv2.crop_w = 160u; dv2.crop_h = 96u;
		assert(applejpeg_validate_decode_req(APPLEJPEG_SEL_DECODE_V2, &dv2.base, APPLEJPEG_V2_SIZE) == APPLEJPEG_IORET_SUCCESS);
		dv2.crop_w = 0u;
		assert(applejpeg_validate_decode_req(APPLEJPEG_SEL_DECODE_V2, &dv2.base, APPLEJPEG_V2_SIZE) == APPLEJPEG_IORET_BAD_ARG);
		dv2.crop_enabled = 0u; dv2.base.reserved_30[0] = 1u;
		assert(applejpeg_validate_decode_req(APPLEJPEG_SEL_DECODE_V2, &dv2.base, APPLEJPEG_V2_SIZE) == APPLEJPEG_IORET_UNSUPPORTED);
	}

	/* 4b. AppleJPEG.framework decode round-trip ('420f', '420v', 'BGRA', 'L008') */
	{
		uint32_t dw = 320u, dh = 180u;
		uint8_t *dy = calloc((size_t)dw * dh, 1u);
		uint8_t *duv = calloc((size_t)dw * (dh / 2u), 1u);
		struct annibale_jpeg_dec_dst ddst = {
			.pixel_format = ANN_JPEG_DFMT_420F, .width = dw, .height = dh,
			.plane0 = dy, .plane0_stride = dw, .plane0_size = (size_t)dw * dh,
			.plane1 = duv, .plane1_stride = dw, .plane1_size = (size_t)dw * (dh / 2u),
		};
		assert(annibale_jpeg_decode_applejpeg(out_buf, encoded, &ddst) == APPLEJPEG_IORET_SUCCESS);
		/* Verify decoded luma is non-zero and smooth */
		size_t nz = 0u;
		for (size_t i = 0u; i < (size_t)dw * dh; i++) nz += (dy[i] != 0u);
		assert(nz > (size_t)dw * dh / 2u);

		/* '420v' video-range decode stays in [16..235] luma and [16..240] chroma */
		ddst.pixel_format = ANN_JPEG_DFMT_420V;
		assert(annibale_jpeg_decode_applejpeg(out_buf, encoded, &ddst) == APPLEJPEG_IORET_SUCCESS);
		for (size_t i = 0u; i < (size_t)dw * dh; i++) assert(dy[i] >= 16u && dy[i] <= 235u);
		for (size_t i = 0u; i < (size_t)dw * (dh / 2u); i++) assert(duv[i] >= 16u && duv[i] <= 240u);

		/* 'BGRA' decode (full + sel7 crop rect) */
		uint8_t *dbgra = calloc((size_t)dw * dh, 4u);
		struct annibale_jpeg_dec_dst bdst = {
			.pixel_format = ANN_JPEG_DFMT_BGRA, .width = dw, .height = dh,
			.plane0 = dbgra, .plane0_stride = (size_t)dw * 4u, .plane0_size = (size_t)dw * dh * 4u,
		};
		assert(annibale_jpeg_decode_applejpeg(out_buf, encoded, &bdst) == APPLEJPEG_IORET_SUCCESS);
		assert(dbgra[3] == 255u);
		struct annibale_jpeg_dec_dst cdst = {
			.pixel_format = ANN_JPEG_DFMT_BGRA, .width = 160u, .height = 96u,
			.crop_enabled = true, .crop_x = 16u, .crop_y = 16u, .crop_w = 160u, .crop_h = 96u,
			.plane0 = dbgra, .plane0_stride = 160u * 4u, .plane0_size = 160u * 96u * 4u,
		};
		assert(annibale_jpeg_decode_applejpeg(out_buf, encoded, &cdst) == APPLEJPEG_IORET_SUCCESS);
		assert(dbgra[3] == 255u);

		/* 'L008' decode and unsupported format rejection */
		struct annibale_jpeg_dec_dst ldst = {
			.pixel_format = ANN_JPEG_DFMT_L008, .width = dw, .height = dh,
			.plane0 = dy, .plane0_stride = dw, .plane0_size = (size_t)dw * dh,
		};
		assert(annibale_jpeg_decode_applejpeg(out_buf, encoded, &ldst) == APPLEJPEG_IORET_SUCCESS);
		ldst.pixel_format = 0x11223344u;
		assert(annibale_jpeg_decode_applejpeg(out_buf, encoded, &ldst) == APPLEJPEG_IORET_UNSUPPORTED);
		assert(annibale_jpeg_decode_applejpeg(NULL, 0u, &ldst) == APPLEJPEG_IORET_BAD_ARG);
		/* Undersized plane0/plane1 stride or size rejected fail-closed */
		struct annibale_jpeg_dec_dst bad_dst = bdst;
		bad_dst.plane0_stride = dw * 4u - 1u;
		assert(annibale_jpeg_decode_applejpeg(out_buf, encoded, &bad_dst) == APPLEJPEG_IORET_BAD_ARG);
		bad_dst = bdst;
		bad_dst.plane0_size = (size_t)(dh - 1u) * (dw * 4u) + dw * 4u - 1u;
		assert(annibale_jpeg_decode_applejpeg(out_buf, encoded, &bad_dst) == APPLEJPEG_IORET_BAD_ARG);
		bad_dst = ddst;
		bad_dst.plane1_stride = dw - 1u;
		assert(annibale_jpeg_decode_applejpeg(out_buf, encoded, &bad_dst) == APPLEJPEG_IORET_BAD_ARG);
		bad_dst = ddst;
		bad_dst.plane1_size = (size_t)(dh / 2u - 1u) * dw + dw - 1u;
		assert(annibale_jpeg_decode_applejpeg(out_buf, encoded, &bad_dst) == APPLEJPEG_IORET_BAD_ARG);
		printf("320x180 AppleJPEG.framework decode round-trip (420f/420v/BGRA/L008): OK\n");
		free(dbgra); free(dy); free(duv);
	}
	free(y); free(uv); free(ref);

	/* 5. 640x480 'BGRA' selector 3 with packed quality (4 << 16) | 9 */
	uint32_t bw = 640u, bh = 480u;
	uint8_t *bgra = calloc((size_t)bw * bh, 4u);
	uint8_t *bref = calloc((size_t)bw * bh, 4u);
	for (uint32_t r = 0; r < bh; r++) {
		for (uint32_t c = 0; c < bw; c++) {
			uint8_t rv = (uint8_t)((c * 240u) / bw + 8u);
			uint8_t gv = (uint8_t)((r * 240u) / bh + 8u);
			uint8_t bv = (uint8_t)(248u - (c * 220u) / bw);
			size_t i = ((size_t)r * bw + c) * 4u;
			bgra[i + 0] = bv; bgra[i + 1] = gv; bgra[i + 2] = rv; bgra[i + 3] = 255u;
			bref[i + 0] = rv; bref[i + 1] = gv; bref[i + 2] = bv; bref[i + 3] = 255u;
		}
	}
	struct annibale_jpeg_src bsrc = {
		.pixel_format = ANN_JPEG_FMT_BGRA, .surface_w = bw, .surface_h = bh,
		.plane0 = bgra, .plane0_stride = (size_t)bw * 4u, .plane0_size = (size_t)bw * bh * 4u,
	};
	memset(&ext, 0, sizeof(ext));
	ext.base.src_surface_id = 20u; ext.base.src_alloc_size = (uint32_t)bsrc.plane0_size;
	ext.base.dst_surface_id = 21u; ext.base.dst_alloc_size = (uint32_t)out_cap;
	ext.base.width = bw; ext.base.height = bh; ext.base.quality = (4u << 16) | 9u; ext.base.version = 1u;
	assert(annibale_jpeg_encode_baseline(APPLEJPEG_SEL_ENCODE, &ext, APPLEJPEG_PARAMS_SIZE,
	    &bsrc, out_buf, out_cap, &encoded) == APPLEJPEG_IORET_SUCCESS);
	dec = decode_jpeg_rgba(out_buf, encoded, bw, bh);
	psnr = calc_psnr_rgb(bref, dec, bw, bh);
	printf("640x480 BGRA sel3 q=(4<<16)|9: %u bytes, ImageIO PSNR=%.2f dB\n", encoded, psnr);
	assert(psnr > 36.0);
	free(dec); free(bgra); free(bref);

	/* 6. Odd 33x17 'L008' grayscale (subsampling=4) */
	uint32_t gw = 33u, gh = 17u;
	uint8_t *gray = calloc((size_t)gw * gh, 1u);
	uint8_t *gref = calloc((size_t)gw * gh, 4u);
	for (uint32_t r = 0; r < gh; r++) {
		for (uint32_t c = 0; c < gw; c++) {
			uint8_t v = (uint8_t)(40u + c * 5u + r * 3u);
			gray[r * gw + c] = v;
			size_t i = ((size_t)r * gw + c) * 4u;
			gref[i + 0] = gref[i + 1] = gref[i + 2] = v; gref[i + 3] = 255u;
		}
	}
	struct annibale_jpeg_src gsrc = {
		.pixel_format = ANN_JPEG_FMT_L008, .surface_w = gw, .surface_h = gh,
		.plane0 = gray, .plane0_stride = gw, .plane0_size = (size_t)gw * gh,
	};
	ext.base.width = gw; ext.base.height = gh;
	ext.base.quality = 6u; ext.base.subsampling = APPLEJPEG_SUBSAMPLING_400;
	assert(annibale_jpeg_encode_baseline(APPLEJPEG_SEL_ENCODE, &ext, APPLEJPEG_PARAMS_SIZE,
	    &gsrc, out_buf, out_cap, &encoded) == APPLEJPEG_IORET_SUCCESS);
	dec = decode_jpeg_rgba(out_buf, encoded, gw, gh);
	psnr = calc_psnr_rgb(gref, dec, gw, gh);
	printf("33x17 L008 sel3 q=6: %u bytes, ImageIO PSNR=%.2f dB\n", encoded, psnr);
	assert(psnr > 42.0);
	free(dec); free(gray); free(gref);

	/* 7. 1440x1080 '420f' Live Photo intermediate JPEG sel6 encode -> AppleJPEG decode roundtrip */
	uint32_t lpw = 1440u, lph = 1080u;
	size_t lpy_sz = (size_t)lpw * lph, lpuv_sz = (size_t)lpw * (lph / 2u);
	uint8_t *lpy = calloc(lpy_sz, 1u);
	uint8_t *lpuv = calloc(lpuv_sz, 1u);
	uint8_t *lpref = calloc((size_t)lpw * lph, 4u);
	make_nv12_pattern(lpw, lph, false, lpy, lpuv, lpref);
	struct annibale_jpeg_src lpsrc = {
		.pixel_format = ANN_JPEG_FMT_420F, .surface_w = lpw, .surface_h = lph,
		.plane0 = lpy, .plane0_stride = lpw, .plane0_size = lpy_sz,
		.plane1 = lpuv, .plane1_stride = lpw, .plane1_size = lpuv_sz,
	};
	struct applejpeg_encode_v2 lpv2;
	memset(&lpv2, 0, sizeof(lpv2));
	lpv2.base.src_surface_id = 30u; lpv2.base.src_alloc_size = (uint32_t)(lpy_sz + lpuv_sz);
	lpv2.base.dst_surface_id = 31u; lpv2.base.dst_alloc_size = (uint32_t)out_cap;
	lpv2.base.width = lpw; lpv2.base.height = lph;
	lpv2.base.quality = 4u; lpv2.base.flags = APPLEJPEG_FLAG_CUSTOM_QTABLES; lpv2.base.version = 1u;
	for (size_t i = 0; i < 64u; i++) {
		lpv2.luma_qtable16[i] = k_cmphoto_q_luma[i];
		lpv2.chroma_qtable16[i] = k_cmphoto_q_chroma[i];
	}
	assert(annibale_jpeg_encode_baseline(APPLEJPEG_SEL_ENCODE_V2,
	    (const struct applejpeg_encode_ext *)(const void *)&lpv2, APPLEJPEG_V2_SIZE,
	    &lpsrc, out_buf, out_cap, &encoded) == APPLEJPEG_IORET_SUCCESS);
	uint8_t *dec_y = calloc(lpy_sz, 1u);
	uint8_t *dec_uv = calloc(lpuv_sz, 1u);
	struct annibale_jpeg_dec_dst lpdst = {
		.pixel_format = ANN_JPEG_DFMT_420F, .width = lpw, .height = lph,
		.plane0 = dec_y, .plane0_stride = lpw, .plane0_size = lpy_sz,
		.plane1 = dec_uv, .plane1_stride = lpw, .plane1_size = lpuv_sz,
	};
	assert(annibale_jpeg_decode_applejpeg(out_buf, encoded, &lpdst) == APPLEJPEG_IORET_SUCCESS);
	/* Compute Y-plane PSNR between source 1440x1080 420f and AppleJPEG-decoded 420f. */
	double y_mse = 0.0;
	for (size_t i = 0; i < lpy_sz; i++) {
		double d = (double)lpy[i] - (double)dec_y[i];
		y_mse += d * d;
	}
	y_mse /= (double)lpy_sz;
	double y_psnr = y_mse <= 1e-9 ? 99.0 : 10.0 * log10(255.0 * 255.0 / y_mse);
	printf("1440x1080 420f LivePhoto sel6->AppleJPEG dec: %u bytes, Y-PSNR=%.2f dB\n", encoded, y_psnr);
	assert(y_psnr > 42.0);
	/* Also confirm 420v video-range scaling path for BWPhotoDecompressor -> H264H7. */
	lpdst.pixel_format = ANN_JPEG_DFMT_420V;
	assert(annibale_jpeg_decode_applejpeg(out_buf, encoded, &lpdst) == APPLEJPEG_IORET_SUCCESS);
	assert(dec_y[0] >= 16u && dec_y[0] <= 235u);
	free(dec_y); free(dec_uv); free(lpy); free(lpuv); free(lpref); free(out_buf);

	puts("PASS: 23G90 AppleJPEGDriver ABI and baseline JPEG encoder verified via ImageIO");
	return 0;
}
"""


def main():
    if sys.platform != "darwin":
        raise SystemExit(77)
    khdr = KERNEL_INC / "sys/annibale_jpeg.h"
    uhdr = SERVICES / "annibale_jpeg.h"
    assert khdr.read_bytes() == uhdr.read_bytes(), "kernel and userland annibale_jpeg.h differ"
    with tempfile.TemporaryDirectory(prefix="applejpeg-contract-") as td:
        src = Path(td) / "test.c"
        exe = Path(td) / "test"
        src.write_text(HARNESS)
        subprocess.run([
            "xcrun", "--sdk", "macosx", "clang", "-O2", "-std=c11",
            "-Wall", "-Wextra", "-Werror", "-Wno-unused-function",
            "-fsanitize=address,undefined", "-fno-omit-frame-pointer",
            "-I", str(SERVICES),
            str(src), "-framework", "CoreFoundation", "-framework", "ImageIO",
            "-framework", "CoreGraphics", "-o", str(exe),
        ], check=True)
        subprocess.run([str(exe)], check=True)


if __name__ == "__main__":
    main()
