/*
 * Clean-room AppleJPEG.framework dynamic decode bridge for annibale-jpegd
 * (selector 1 decode contract for Live Photo M10 / #121).
 *
 * Verified against iOS 26.6.2 (23G90) AppleJPEG.framework:
 *   - outformat jump table 0x2477c8910 / 0x2477e1ac0:
 *     3 = RGBA8888 (1 plane), 4 = BGRA8888 (1 plane), 5 = L008 (1 plane),
 *     8 = 422f (2 planes), 10 = 420f (2 planes), 24 = 444f (2 planes).
 *   - applejpeg_decode_image_all (0x2477f74b8..0x2477f7708):
 *     4th argument is an output descriptor struct (>= 0xa8 bytes; we supply 512 B).
 */

#ifndef _ANNIBALE_JPEG_DECODE_INC_
#define _ANNIBALE_JPEG_DECODE_INC_

#include <dlfcn.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>

#define ANN_JPEG_DEC_FOURCC(a, b, c, d) \
	(((uint32_t)(a) << 24) | ((uint32_t)(b) << 16) | ((uint32_t)(c) << 8) | (uint32_t)(d))

#define ANN_JPEG_DFMT_420F ANN_JPEG_DEC_FOURCC('4', '2', '0', 'f')
#define ANN_JPEG_DFMT_420V ANN_JPEG_DEC_FOURCC('4', '2', '0', 'v')
#define ANN_JPEG_DFMT_422F ANN_JPEG_DEC_FOURCC('4', '2', '2', 'f')
#define ANN_JPEG_DFMT_422V ANN_JPEG_DEC_FOURCC('4', '2', '2', 'v')
#define ANN_JPEG_DFMT_444F ANN_JPEG_DEC_FOURCC('4', '4', '4', 'f')
#define ANN_JPEG_DFMT_444V ANN_JPEG_DEC_FOURCC('4', '4', '4', 'v')
#define ANN_JPEG_DFMT_BGRA ANN_JPEG_DEC_FOURCC('B', 'G', 'R', 'A')
#define ANN_JPEG_DFMT_RGBA ANN_JPEG_DEC_FOURCC('R', 'G', 'B', 'A')
#define ANN_JPEG_DFMT_L008 ANN_JPEG_DEC_FOURCC('L', '0', '0', '8')

struct aj_dec_buf {
	void *ptr;
	size_t size;
};

struct aj_dec_rect {
	uint32_t x;
	uint32_t y;
	uint32_t w;
	uint32_t h;
};

struct annibale_jpeg_dec_dst {
	uint32_t pixel_format;
	uint32_t width;
	uint32_t height;
	bool crop_enabled;
	uint32_t crop_x;
	uint32_t crop_y;
	uint32_t crop_w;
	uint32_t crop_h;
	uint8_t *plane0;
	size_t plane0_stride;
	size_t plane0_size;
	uint8_t *plane1;
	size_t plane1_stride;
	size_t plane1_size;
};

struct aj_dec_api {
	bool probed;
	bool available;
	void *(*create)(void *opts);
	int (*open_mem)(void *dec, const struct aj_dec_buf *buf);
	int (*set_outformat)(void *dec, int fmt);
	int (*set_outsize)(void *dec, int scale, uint32_t w, uint32_t h);
	int (*set_crop)(void *dec, struct aj_dec_rect rect);
	int (*set_stride)(void *dec, const size_t strides[4]);
	int (*image_all)(void *dec, struct aj_dec_buf *planes, int nplanes, void *out_desc);
	void (*destroy)(void *dec);
};

static struct aj_dec_api g_aj_dec_api;

static bool
aj_dec_load_api(void)
{
	if (g_aj_dec_api.probed) {
		return g_aj_dec_api.available;
	}
	g_aj_dec_api.probed = true;
	void *h = dlopen("/System/Library/PrivateFrameworks/AppleJPEG.framework/AppleJPEG", RTLD_LAZY);
	if (h == NULL) {
		return false;
	}
	g_aj_dec_api.create = (void *(*)(void *))dlsym(h, "applejpeg_decode_create");
	g_aj_dec_api.open_mem = (int (*)(void *, const struct aj_dec_buf *))dlsym(h, "applejpeg_decode_open_mem");
	g_aj_dec_api.set_outformat = (int (*)(void *, int))dlsym(h, "applejpeg_decode_set_option_outformat");
	g_aj_dec_api.set_outsize = (int (*)(void *, int, uint32_t, uint32_t))dlsym(h, "applejpeg_decode_set_option_outsize");
	g_aj_dec_api.set_crop = (int (*)(void *, struct aj_dec_rect))dlsym(h, "applejpeg_decode_set_option_crop");
	g_aj_dec_api.set_stride = (int (*)(void *, const size_t[4]))dlsym(h, "applejpeg_decode_set_option_stride");
	g_aj_dec_api.image_all = (int (*)(void *, struct aj_dec_buf *, int, void *))dlsym(h, "applejpeg_decode_image_all");
	g_aj_dec_api.destroy = (void (*)(void *))dlsym(h, "applejpeg_decode_destroy");
	g_aj_dec_api.available = (g_aj_dec_api.create != NULL &&
	    g_aj_dec_api.open_mem != NULL &&
	    g_aj_dec_api.set_outformat != NULL &&
	    g_aj_dec_api.set_stride != NULL &&
	    g_aj_dec_api.image_all != NULL &&
	    g_aj_dec_api.destroy != NULL);
	return g_aj_dec_api.available;
}

static bool
aj_dec_map_format(uint32_t pixel_format, int *out_fmt, int *out_nplanes,
    bool *out_video_range, uint32_t *out_uv_hdiv, uint32_t *out_uv_vdiv)
{
	*out_video_range = false;
	*out_uv_hdiv = 1u;
	*out_uv_vdiv = 1u;
	switch (pixel_format) {
	case ANN_JPEG_DFMT_RGBA:
		*out_fmt = 3; *out_nplanes = 1; return true;
	case ANN_JPEG_DFMT_BGRA:
		*out_fmt = 4; *out_nplanes = 1; return true;
	case ANN_JPEG_DFMT_L008:
		*out_fmt = 5; *out_nplanes = 1; return true;
	case ANN_JPEG_DFMT_422F:
		*out_fmt = 8; *out_nplanes = 2; *out_uv_hdiv = 2u; *out_uv_vdiv = 1u; return true;
	case ANN_JPEG_DFMT_422V:
		*out_fmt = 8; *out_nplanes = 2; *out_video_range = true; *out_uv_hdiv = 2u; *out_uv_vdiv = 1u; return true;
	case ANN_JPEG_DFMT_420F:
		*out_fmt = 10; *out_nplanes = 2; *out_uv_hdiv = 2u; *out_uv_vdiv = 2u; return true;
	case ANN_JPEG_DFMT_420V:
		*out_fmt = 10; *out_nplanes = 2; *out_video_range = true; *out_uv_hdiv = 2u; *out_uv_vdiv = 2u; return true;
	case ANN_JPEG_DFMT_444F:
		*out_fmt = 24; *out_nplanes = 2; *out_uv_hdiv = 1u; *out_uv_vdiv = 1u; return true;
	case ANN_JPEG_DFMT_444V:
		*out_fmt = 24; *out_nplanes = 2; *out_video_range = true; *out_uv_hdiv = 1u; *out_uv_vdiv = 1u; return true;
	default:
		return false;
	}
}

static void
aj_dec_full_to_video_range(const struct annibale_jpeg_dec_dst *dst, uint32_t uv_hdiv, uint32_t uv_vdiv)
{
	for (uint32_t r = 0u; r < dst->height; r++) {
		uint8_t *row = dst->plane0 + (size_t)r * dst->plane0_stride;
		for (uint32_t c = 0u; c < dst->width; c++) {
			row[c] = (uint8_t)(16u + ((uint32_t)row[c] * 219u + 128u) / 255u);
		}
	}
	uint32_t uvw = (dst->width + uv_hdiv - 1u) / uv_hdiv;
	uint32_t uvh = (dst->height + uv_vdiv - 1u) / uv_vdiv;
	for (uint32_t r = 0u; r < uvh; r++) {
		uint8_t *row = dst->plane1 + (size_t)r * dst->plane1_stride;
		for (uint32_t c = 0u; c < uvw * 2u; c++) {
			int v = (int)row[c] - 128;
			int scaled = 128 + (v * 224 + (v >= 0 ? 127 : -127)) / 255;
			if (scaled < 16) scaled = 16;
			if (scaled > 240) scaled = 240;
			row[c] = (uint8_t)scaled;
		}
	}
}

static uint32_t
annibale_jpeg_decode_applejpeg(const uint8_t *jpeg_bytes, size_t jpeg_size,
    const struct annibale_jpeg_dec_dst *dst)
{
	if (jpeg_bytes == NULL || jpeg_size < 4u || dst == NULL ||
	    dst->plane0 == NULL || dst->width == 0u || dst->height == 0u ||
	    dst->width > APPLEJPEG_MAX_DIM || dst->height > APPLEJPEG_MAX_DIM) {
		return APPLEJPEG_IORET_BAD_ARG;
	}
	int aj_fmt = 0, nplanes = 0;
	bool video_range = false;
	uint32_t uv_hdiv = 1u, uv_vdiv = 1u;
	if (!aj_dec_map_format(dst->pixel_format, &aj_fmt, &nplanes, &video_range, &uv_hdiv, &uv_vdiv)) {
		return APPLEJPEG_IORET_UNSUPPORTED;
	}
	size_t bpp0 = (dst->pixel_format == ANN_JPEG_DFMT_RGBA || dst->pixel_format == ANN_JPEG_DFMT_BGRA) ? 4u : 1u;
	size_t min_p0_row = (size_t)dst->width * bpp0;
	if (dst->plane0_stride < min_p0_row ||
	    (uint64_t)(dst->height - 1u) * (uint64_t)dst->plane0_stride + (uint64_t)min_p0_row > (uint64_t)dst->plane0_size) {
		return APPLEJPEG_IORET_BAD_ARG;
	}
	if (nplanes == 2) {
		uint32_t uvw = (dst->width + uv_hdiv - 1u) / uv_hdiv;
		uint32_t uvh = (dst->height + uv_vdiv - 1u) / uv_vdiv;
		size_t min_p1_row = (size_t)uvw * 2u;
		if (dst->plane1 == NULL || dst->plane1_stride < min_p1_row || uvh == 0u ||
		    (uint64_t)(uvh - 1u) * (uint64_t)dst->plane1_stride + (uint64_t)min_p1_row > (uint64_t)dst->plane1_size) {
			return APPLEJPEG_IORET_BAD_ARG;
		}
	}
	if (!aj_dec_load_api()) {
		return APPLEJPEG_IORET_NOT_READY;
	}

	void *dec = g_aj_dec_api.create(NULL);
	if (dec == NULL) {
		return APPLEJPEG_IORET_NOT_READY;
	}

	struct aj_dec_buf in_buf = { .ptr = (void *)(uintptr_t)jpeg_bytes, .size = jpeg_size };
	if (g_aj_dec_api.open_mem(dec, &in_buf) != 0) {
		g_aj_dec_api.destroy(dec);
		return APPLEJPEG_IORET_BAD_ARG;
	}
	if (g_aj_dec_api.set_outformat(dec, aj_fmt) != 0) {
		g_aj_dec_api.destroy(dec);
		return APPLEJPEG_IORET_UNSUPPORTED;
	}
	if (dst->crop_enabled) {
		if (g_aj_dec_api.set_crop == NULL || dst->crop_w == 0u || dst->crop_h == 0u) {
			g_aj_dec_api.destroy(dec);
			return APPLEJPEG_IORET_BAD_ARG;
		}
		struct aj_dec_rect rect = { dst->crop_x, dst->crop_y, dst->crop_w, dst->crop_h };
		if (g_aj_dec_api.set_crop(dec, rect) != 0) {
			g_aj_dec_api.destroy(dec);
			return APPLEJPEG_IORET_BAD_ARG;
		}
	}
	if (g_aj_dec_api.set_outsize != NULL) {
		(void)g_aj_dec_api.set_outsize(dec, 0, dst->width, dst->height);
	}
	size_t strides[4] = { dst->plane0_stride, (nplanes == 2) ? dst->plane1_stride : 0u, 0u, 0u };
	if (g_aj_dec_api.set_stride(dec, strides) != 0) {
		g_aj_dec_api.destroy(dec);
		return APPLEJPEG_IORET_BAD_ARG;
	}

	struct aj_dec_buf planes[2];
	planes[0].ptr = dst->plane0;
	planes[0].size = dst->plane0_size;
	planes[1].ptr = dst->plane1;
	planes[1].size = dst->plane1_size;

	uint8_t out_desc[512];
	memset(out_desc, 0, sizeof(out_desc));
	int rc = g_aj_dec_api.image_all(dec, planes, nplanes, out_desc);
	g_aj_dec_api.destroy(dec);
	if (rc != 0) {
		return APPLEJPEG_IORET_BAD_ARG;
	}
	if (video_range && nplanes == 2) {
		aj_dec_full_to_video_range(dst, uv_hdiv, uv_vdiv);
	}
	return APPLEJPEG_IORET_SUCCESS;
}

#endif /* _ANNIBALE_JPEG_DECODE_INC_ */
