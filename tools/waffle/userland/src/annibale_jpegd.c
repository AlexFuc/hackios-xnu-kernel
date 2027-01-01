/*
 * annibale-jpegd: root userland worker daemon for /dev/annibale-jpeg
 * (Live Photo M10 / #121).
 *
 * When boot-arg apple_jpeg=0 (or boot_defaults=0), /dev/annibale-jpeg does not
 * exist and annibale-jpegd exits 0 immediately (zero background process, zero wakeups).
 * When apple_jpeg=1 (default on K90 via ANNIBALE_BOOT_DEFAULTS), blocks in ANNIBALE_JPEG_IOC_WAIT_JOB, maps IOSurfaces via
 * IOSurfaceLookup, executes baseline JPEG encode (annibale_jpeg_codec.inc) or
 * decode (shipped 23G90 AppleJPEG.framework), and completes each job via
 * ANNIBALE_JPEG_IOC_COMPLETE_JOB.
 */

#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <unistd.h>

#include <CoreFoundation/CoreFoundation.h>
#include <IOSurface/IOSurfaceRef.h>

#include "annibale_jpeg.h"
#include "annibale_jpeg_codec.inc"
#include "annibale_jpeg_decode.inc"

static volatile sig_atomic_t g_stop;

static void
on_signal(int sig __unused)
{
	g_stop = 1;
}

static size_t
surface_plane_size(IOSurfaceRef surf, size_t plane)
{
	size_t bpr = IOSurfaceGetBytesPerRowOfPlane(surf, plane);
	size_t h = IOSurfaceGetHeightOfPlane(surf, plane);
	size_t alloc = IOSurfaceGetAllocSize(surf);
	if (bpr == 0u || h == 0u) {
		return alloc;
	}
	size_t need = bpr * h;
	return need <= alloc ? need : alloc;
}

static uint32_t
handle_encode_job(struct annibale_jpeg_job *job)
{
	const struct applejpeg_params *p = &job->payload.base;
	IOSurfaceRef src = IOSurfaceLookup(p->src_surface_id);
	IOSurfaceRef dst = IOSurfaceLookup(p->dst_surface_id);
	if (src == NULL || dst == NULL) {
		if (src != NULL) CFRelease(src);
		if (dst != NULL) CFRelease(dst);
		return APPLEJPEG_IORET_BAD_ARG;
	}

	if (IOSurfaceLock(src, kIOSurfaceLockReadOnly, NULL) != KERN_SUCCESS) {
		CFRelease(src);
		CFRelease(dst);
		return APPLEJPEG_IORET_BAD_ARG;
	}
	if (IOSurfaceLock(dst, 0, NULL) != KERN_SUCCESS) {
		IOSurfaceUnlock(src, kIOSurfaceLockReadOnly, NULL);
		CFRelease(src);
		CFRelease(dst);
		return APPLEJPEG_IORET_BAD_ARG;
	}

	struct annibale_jpeg_src jsrc;
	memset(&jsrc, 0, sizeof(jsrc));
	jsrc.pixel_format = (uint32_t)IOSurfaceGetPixelFormat(src);
	jsrc.surface_w = (uint32_t)IOSurfaceGetWidth(src);
	jsrc.surface_h = (uint32_t)IOSurfaceGetHeight(src);
	size_t pcount = IOSurfaceGetPlaneCount(src);
	if (pcount >= 2u) {
		jsrc.plane0 = (const uint8_t *)IOSurfaceGetBaseAddressOfPlane(src, 0);
		jsrc.plane0_stride = IOSurfaceGetBytesPerRowOfPlane(src, 0);
		jsrc.plane0_size = surface_plane_size(src, 0);
		jsrc.plane1 = (const uint8_t *)IOSurfaceGetBaseAddressOfPlane(src, 1);
		jsrc.plane1_stride = IOSurfaceGetBytesPerRowOfPlane(src, 1);
		jsrc.plane1_size = surface_plane_size(src, 1);
	} else {
		jsrc.plane0 = (const uint8_t *)IOSurfaceGetBaseAddress(src);
		jsrc.plane0_stride = IOSurfaceGetBytesPerRow(src);
		jsrc.plane0_size = IOSurfaceGetAllocSize(src);
	}

	uint8_t *dst_ptr = (uint8_t *)IOSurfaceGetBaseAddress(dst);
	size_t dst_cap = IOSurfaceGetAllocSize(dst);
	if (p->dst_alloc_size > 0u && (size_t)p->dst_alloc_size < dst_cap) {
		dst_cap = (size_t)p->dst_alloc_size;
	}

	uint32_t encoded_bytes = 0u;
	uint32_t ret = annibale_jpeg_encode_baseline(job->selector, &job->payload,
	    job->struct_size, &jsrc, dst_ptr, dst_cap, &encoded_bytes);
	if (ret == APPLEJPEG_IORET_SUCCESS) {
		job->payload.base.encoded_size = encoded_bytes;
	}

	IOSurfaceUnlock(dst, 0, NULL);
	IOSurfaceUnlock(src, kIOSurfaceLockReadOnly, NULL);
	CFRelease(dst);
	CFRelease(src);
	return ret;
}

static uint32_t
handle_decode_job(struct annibale_jpeg_job *job)
{
	const struct applejpeg_params *p = &job->payload.base;
	IOSurfaceRef src = IOSurfaceLookup(p->src_surface_id);
	IOSurfaceRef dst = IOSurfaceLookup(p->dst_surface_id);
	if (src == NULL || dst == NULL) {
		if (src != NULL) CFRelease(src);
		if (dst != NULL) CFRelease(dst);
		return APPLEJPEG_IORET_BAD_ARG;
	}

	if (IOSurfaceLock(src, kIOSurfaceLockReadOnly, NULL) != KERN_SUCCESS) {
		CFRelease(src);
		CFRelease(dst);
		return APPLEJPEG_IORET_BAD_ARG;
	}
	if (IOSurfaceLock(dst, 0, NULL) != KERN_SUCCESS) {
		IOSurfaceUnlock(src, kIOSurfaceLockReadOnly, NULL);
		CFRelease(src);
		CFRelease(dst);
		return APPLEJPEG_IORET_BAD_ARG;
	}

	const uint8_t *src_ptr = (const uint8_t *)IOSurfaceGetBaseAddress(src);
	size_t src_cap = IOSurfaceGetAllocSize(src);
	if (p->src_alloc_size > 0u && (size_t)p->src_alloc_size < src_cap) {
		src_cap = (size_t)p->src_alloc_size;
	}

	struct annibale_jpeg_dec_dst jdst;
	memset(&jdst, 0, sizeof(jdst));
	jdst.pixel_format = (uint32_t)IOSurfaceGetPixelFormat(dst);
	jdst.width = (uint32_t)IOSurfaceGetWidth(dst);
	jdst.height = (uint32_t)IOSurfaceGetHeight(dst);
	if (p->width > 0u && p->width <= jdst.width) {
		jdst.width = p->width;
	}
	if (p->height > 0u && p->height <= jdst.height) {
		jdst.height = p->height;
	}
	if (job->selector == APPLEJPEG_SEL_DECODE_V2) {
		const struct applejpeg_decode_v2 *dv2 =
		    (const struct applejpeg_decode_v2 *)(const void *)&job->payload;
		if (dv2->crop_enabled != 0u) {
			jdst.crop_enabled = true;
			jdst.crop_x = dv2->crop_x;
			jdst.crop_y = dv2->crop_y;
			jdst.crop_w = dv2->crop_w;
			jdst.crop_h = dv2->crop_h;
		}
	}

	size_t pcount = IOSurfaceGetPlaneCount(dst);
	if (pcount >= 2u) {
		jdst.plane0 = (uint8_t *)IOSurfaceGetBaseAddressOfPlane(dst, 0);
		jdst.plane0_stride = IOSurfaceGetBytesPerRowOfPlane(dst, 0);
		jdst.plane0_size = surface_plane_size(dst, 0);
		jdst.plane1 = (uint8_t *)IOSurfaceGetBaseAddressOfPlane(dst, 1);
		jdst.plane1_stride = IOSurfaceGetBytesPerRowOfPlane(dst, 1);
		jdst.plane1_size = surface_plane_size(dst, 1);
	} else {
		jdst.plane0 = (uint8_t *)IOSurfaceGetBaseAddress(dst);
		jdst.plane0_stride = IOSurfaceGetBytesPerRow(dst);
		jdst.plane0_size = IOSurfaceGetAllocSize(dst);
	}

	uint32_t ret = annibale_jpeg_decode_applejpeg(src_ptr, src_cap, &jdst);
	if (ret == APPLEJPEG_IORET_SUCCESS) {
		/* 23G90 CMPhoto selector 7 (0x1a737180c/0x1a737181c) reads decoded width/height from +0x14/+0x18. */
		job->payload.base.width = jdst.width;
		job->payload.base.height = jdst.height;
	}

	IOSurfaceUnlock(dst, 0, NULL);
	IOSurfaceUnlock(src, kIOSurfaceLockReadOnly, NULL);
	CFRelease(dst);
	CFRelease(src);
	return ret;
}

static int
run_stats(void)
{
	int fd = open(ANNIBALE_JPEG_DEVICE, O_RDONLY);
	if (fd < 0) {
		if (errno == ENOENT) {
			printf("apple_jpeg=0\n");
			return 0;
		}
		fprintf(stderr, "annibale-jpegd: open(%s) failed: %s\n",
		    ANNIBALE_JPEG_DEVICE, strerror(errno));
		return 1;
	}
	struct annibale_jpeg_stats st;
	memset(&st, 0, sizeof(st));
	int rc = ioctl(fd, ANNIBALE_JPEG_IOC_GET_STATS, &st);
	close(fd);
	if (rc != 0) {
		fprintf(stderr, "annibale-jpegd: GET_STATS failed: %s\n", strerror(errno));
		return 1;
	}
	printf("apple_jpeg=1 worker=%u enc_ok=%llu enc_nospace=%llu enc_err=%llu dec_ok=%llu dec_err=%llu timeouts=%llu\n",
	    st.worker_connected,
	    (unsigned long long)st.encode_ok,
	    (unsigned long long)st.encode_nospace,
	    (unsigned long long)st.encode_err,
	    (unsigned long long)st.decode_ok,
	    (unsigned long long)st.decode_err,
	    (unsigned long long)st.timeouts);
	return 0;
}

int
main(int argc, char **argv)
{
	if (argc >= 2 && strcmp(argv[1], "--stats") == 0) {
		return run_stats();
	}

	int fd = open(ANNIBALE_JPEG_DEVICE, O_RDWR);
	if (fd < 0) {
		if (errno == ENOENT) {
			/* apple_jpeg=0 / boot_defaults=0: exit cleanly so launchd keeps zero idle process. */
			return 0;
		}
		fprintf(stderr, "annibale-jpegd: open(%s) failed: %s\n",
		    ANNIBALE_JPEG_DEVICE, strerror(errno));
		return 1;
	}

	signal(SIGTERM, on_signal);
	signal(SIGINT, on_signal);
	fprintf(stderr, "annibale-jpegd: connected to %s\n", ANNIBALE_JPEG_DEVICE);

	struct annibale_jpeg_job *job = calloc(1u, sizeof(*job));
	if (job == NULL) {
		close(fd);
		return 1;
	}

	while (!g_stop) {
		memset(job, 0, sizeof(*job));
		if (ioctl(fd, ANNIBALE_JPEG_IOC_WAIT_JOB, job) != 0) {
			if (errno == EINTR) {
				continue;
			}
			fprintf(stderr, "annibale-jpegd: WAIT_JOB failed: %s\n", strerror(errno));
			break;
		}
		if (job->selector == APPLEJPEG_SEL_DECODE ||
		    job->selector == APPLEJPEG_SEL_DECODE_V2) {
			job->io_return = handle_decode_job(job);
		} else if (job->selector == APPLEJPEG_SEL_ENCODE ||
		           job->selector == APPLEJPEG_SEL_ENCODE_EXT ||
		           job->selector == APPLEJPEG_SEL_ENCODE_V2) {
			job->io_return = handle_encode_job(job);
		} else {
			job->io_return = APPLEJPEG_IORET_UNSUPPORTED;
		}
		if (ioctl(fd, ANNIBALE_JPEG_IOC_COMPLETE_JOB, job) != 0) {
			if (errno != EINTR) {
				fprintf(stderr, "annibale-jpegd: COMPLETE_JOB failed: %s\n", strerror(errno));
				break;
			}
		}
	}

	free(job);
	close(fd);
	return 0;
}
