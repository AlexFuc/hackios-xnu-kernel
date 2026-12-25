#!/usr/bin/env python3
"""Host regression test for AIR buffer_texture_upload and view-backing alias sync."""
import os
from pathlib import Path
import re
import subprocess
import tempfile


def extract(text, name):
    starts = list(re.finditer(r"^(?:static )?(?:unsigned|bool|int|char \*)\n" + name + r"\(", text, re.M))
    if len(starts) != 1:
        raise ValueError("not exactly one definition: " + name)
    start = starts[0].start()
    body = text.index("{", starts[0].end())
    depth = 0
    for end in range(body, len(text)):
        if text[end] == "{":
            depth += 1
        elif text[end] == "}":
            depth -= 1
            if depth == 0:
                return text[start:end + 1]
    raise ValueError("unterminated function: " + name)


HARNESS = r"""
#include <stdarg.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define ARRAY_SIZE(a) (sizeof(a) / sizeof((a)[0]))
#define PIPE_MAP_READ 1u
#define PIPE_MAP_WRITE 2u
#define RWA_BTEX_LOCKED ((void)0)

struct pipe_box { int x, y, z, width, height, depth; };
struct pipe_transfer { unsigned stride; void *ptr; bool is_buf; };
struct pipe_resource { unsigned width0, height0, format; uint8_t *mem; unsigned stride; };
struct pipe_sampler_view { int dummy; };
struct pipe_context {
   void *(*texture_map)(struct pipe_context *, struct pipe_resource *, unsigned,
                        unsigned, const struct pipe_box *, struct pipe_transfer **);
   void (*texture_unmap)(struct pipe_context *, struct pipe_transfer *);
   void (*texture_subdata)(struct pipe_context *, struct pipe_resource *, unsigned,
                           unsigned, const struct pipe_box *, const void *, unsigned, size_t);
};
struct rwa_device {
   struct pipe_context *pipe;
   unsigned written_buffer_textures;
   struct rwa_buffer_texture *buffer_textures;
};
struct rwa_buffer {
   struct pipe_resource *res;
   void *map;
   void *mirror;
   size_t size;
   uint64_t mirror_hash;
   bool mirror_hashed;
   unsigned references;
};
struct rwa_texture {
   struct rwa_device *device;
   struct rwa_texture *storage_owner;
   struct rwa_texture *chroma;
   struct pipe_resource *res;
   struct pipe_sampler_view *view;
   struct rwa_buffer_texture *backing;
   unsigned references;
};
struct rwa_buffer_texture {
   struct rwa_buffer_texture *next;
   struct rwa_texture *texture;
   struct rwa_buffer *source;
   size_t offset;
   unsigned row_bytes;
   bool hashed;
   uint64_t hash;
   bool written;
   bool unlinked;
   unsigned refs;
};
struct rwa_btex_pin {
   struct rwa_buffer_texture *b;
   struct rwa_texture *tex;
   struct rwa_buffer *src;
};

static struct { unsigned refreshes, uploads, unchanged; } upload_count;
static unsigned g_buf_maps, g_buf_unmaps, g_tex_maps, g_tex_unmaps, g_subdata;
static unsigned g_tex_written, g_view_inv, g_cleared, g_downloads, g_releases;
static uint8_t *g_mapped_buf_override;
static bool g_fail_buf_map, g_fail_tex_map;
static struct pipe_transfer g_buf_xfer, g_tex_xfer;

static void say(char *why, size_t n, const char *fmt, ...) {
   va_list ap; va_start(ap, fmt); if (why && n) vsnprintf(why, n, fmt, ap); va_end(ap);
}
static unsigned util_format_get_stride(unsigned fmt, unsigned w) { (void)fmt; return w * 4u; }
static unsigned util_format_get_nblocksy(unsigned fmt, unsigned h) { (void)fmt; return h; }
static size_t buffer_texture_span(const struct rwa_buffer_texture *b) {
   return (size_t)b->row_bytes * b->texture->res->height0;
}
static char *buffer_texture_bytes(struct rwa_buffer_texture *b, char *why, size_t n) {
   if (!b->source || !b->source->map) { say(why, n, "not mapped"); return NULL; }
   return (char *)b->source->map + b->offset;
}
static uint64_t rows_hash(const char *bytes, size_t size) {
   uint64_t h = 0xcbf29ce484222325ull;
   for (size_t i = 0; i < size; i++) h = (h ^ (unsigned char)bytes[i]) * 0x100000001b3ull;
   return h;
}
static void *pipe_buffer_map_range(struct pipe_context *pipe, struct pipe_resource *res,
                                   size_t off, size_t len, unsigned usage,
                                   struct pipe_transfer **out) {
   (void)pipe; (void)len;
   if (!(usage & PIPE_MAP_READ)) abort();
   g_buf_maps++;
   if (g_fail_buf_map) { *out = NULL; return NULL; }
   g_buf_xfer = (struct pipe_transfer){ .stride = res->stride, .is_buf = true };
   *out = &g_buf_xfer;
   uint8_t *base = g_mapped_buf_override ? g_mapped_buf_override : res->mem;
   return base + off;
}
static void pipe_buffer_unmap(struct pipe_context *pipe, struct pipe_transfer *xfer) {
   (void)pipe;
   if (!xfer || !xfer->is_buf) abort();
   g_buf_unmaps++;
}
static void *mock_tex_map(struct pipe_context *pipe, struct pipe_resource *res, unsigned lvl,
                          unsigned usage, const struct pipe_box *box, struct pipe_transfer **out) {
   (void)pipe; (void)lvl; (void)box;
   if (usage != PIPE_MAP_WRITE) abort(); /* must NOT pass DISCARD_RANGE */
   g_tex_maps++;
   if (g_fail_tex_map) { *out = NULL; return NULL; }
   g_tex_xfer = (struct pipe_transfer){ .stride = res->stride, .is_buf = false };
   *out = &g_tex_xfer;
   return res->mem;
}
static void mock_tex_unmap(struct pipe_context *pipe, struct pipe_transfer *xfer) {
   (void)pipe;
   if (!xfer || xfer->is_buf) abort();
   g_tex_unmaps++;
}
static void mock_subdata(struct pipe_context *pipe, struct pipe_resource *res, unsigned lvl,
                         unsigned usage, const struct pipe_box *box, const void *data,
                         unsigned stride, size_t layer_stride) {
   (void)pipe; (void)res; (void)lvl; (void)usage; (void)box; (void)data; (void)stride; (void)layer_stride;
   g_subdata++;
}
static void texture_written(struct rwa_texture *t) { (void)t; g_tex_written++; }
static void state_invalidate_view(struct rwa_device *d, struct pipe_sampler_view *v) { (void)d; (void)v; g_view_inv++; }
static void buffer_texture_clear_written(struct rwa_device *d, struct rwa_buffer_texture *b) {
   if (b->written) { b->written = false; d->written_buffer_textures--; }
   g_cleared++;
}
static bool rwa_try_retain_u(unsigned *refs) {
   if (*refs == 0) return false;
   (*refs)++;
   return true;
}
static void rwa_texture_destroy(struct rwa_texture *t) { if (t->references > 0) t->references--; }
static void rwa_buffer_destroy(struct rwa_buffer *b) { if (b->references > 0) b->references--; }
static bool buffer_textures_alias(const struct rwa_buffer_texture *a, const struct rwa_buffer_texture *b) {
   return a && b && a != b && a->source == b->source;
}
static int buffer_texture_download(struct rwa_buffer_texture *b, char *why, size_t n) {
   (void)b; (void)why; (void)n; g_downloads++;
   if (g_mapped_buf_override) memset(g_mapped_buf_override, 0x5a, 64);
   return 0;
}
static bool mirror_read(void *mirror, size_t size, uint64_t *h, void *dst) {
   (void)mirror; (void)size; (void)h; (void)dst; return false;
}
static unsigned buffer_textures_collect(struct rwa_device *d, const struct rwa_buffer *f,
                                        bool written_only, struct rwa_btex_pin *stack,
                                        unsigned cap, struct rwa_btex_pin **out) {
   (void)f;
   unsigned n = 0;
   for (struct rwa_buffer_texture *b = d->buffer_textures; b && n < cap; b = b->next) {
      if (b->unlinked || (written_only && !b->written)) continue;
      b->refs++; b->texture->references++; b->source->references++;
      stack[n++] = (struct rwa_btex_pin){ .b = b, .tex = b->texture, .src = b->source };
   }
   *out = stack;
   return n;
}
static void buffer_textures_release(struct rwa_btex_pin *arr, unsigned n, struct rwa_btex_pin *stack) {
   (void)stack;
   for (unsigned i = 0; i < n; i++) {
      arr[i].b->refs--;
      rwa_texture_destroy(arr[i].tex);
      rwa_buffer_destroy(arr[i].src);
      g_releases++;
   }
}

__FUNCTIONS__

#define CHECK(c) do { if (!(c)) { fprintf(stderr, "FAIL %s at line %d\n", #c, __LINE__); exit(1); } } while (0)

int main(void) {
   struct pipe_context pipe = { .texture_map = mock_tex_map, .texture_unmap = mock_tex_unmap, .texture_subdata = mock_subdata };
   struct rwa_device dev = { .pipe = &pipe };
   uint8_t stale_cpu[64], gpu_real[64], tex_mem[128];
   memset(stale_cpu, 0x11, sizeof(stale_cpu));
   memset(gpu_real, 0x77, sizeof(gpu_real));
   memset(tex_mem, 0x00, sizeof(tex_mem));
   struct pipe_resource src_res = { .width0 = 16, .height0 = 1, .stride = 64, .mem = gpu_real };
   struct pipe_resource dst_res = { .width0 = 4, .height0 = 2, .stride = 64, .mem = tex_mem };
   struct pipe_sampler_view sv = { 1 };
   struct rwa_buffer buf = { .res = &src_res, .map = stale_cpu, .size = sizeof(stale_cpu), .references = 1 };
   struct rwa_texture tex = { .device = &dev, .res = &dst_res, .view = &sv, .references = 1 };
   struct rwa_buffer_texture b = { .texture = &tex, .source = &buf, .offset = 0, .row_bytes = 32, .written = true, .refs = 1 };
   tex.backing = &b;
   dev.written_buffer_textures = 1;
   dev.buffer_textures = &b;
   g_mapped_buf_override = gpu_real;
   char why[128] = {0};

   /* 1. Upload must read from mapped src_xfer (0x77), NOT stale source->map (0x11), and NOT call texture_subdata. */
   CHECK(buffer_texture_upload(&b, why, sizeof(why)) == 0);
   CHECK(g_subdata == 0 && g_buf_maps == 1 && g_buf_unmaps == 1 && g_tex_maps == 1 && g_tex_unmaps == 1);
   CHECK(g_tex_written == 1 && g_view_inv == 1 && g_cleared == 1 && upload_count.uploads == 1);
   for (unsigned y = 0; y < 2; y++)
      for (unsigned x = 0; x < 16; x++)
         CHECK(tex_mem[y * 64 + x] == 0x77);

   /* 2. Identical hash skips texture map entirely. */
   CHECK(buffer_texture_upload(&b, why, sizeof(why)) == 0);
   CHECK(g_tex_maps == 1 && upload_count.unchanged == 1);

   /* 3. View alias sync resolves storage_owner and pins owner's backing. */
   struct pipe_resource alias_res = { .width0 = 4, .height0 = 2, .stride = 64, .mem = (uint8_t[128]){0} };
   struct rwa_texture alias_tex = { .device = &dev, .res = &alias_res, .references = 1 };
   struct rwa_buffer_texture alias_b = { .next = &b, .texture = &alias_tex, .source = &buf, .offset = 0, .row_bytes = 32, .written = true, .refs = 1 };
   alias_tex.backing = &alias_b;
   dev.buffer_textures = &alias_b;
   dev.written_buffer_textures = 1;
   struct rwa_texture view_tex = { .device = &dev, .storage_owner = &tex, .res = &dst_res, .references = 1 };
   CHECK(buffer_texture_sync_aliases(&view_tex, why, sizeof(why)) == 0);
   CHECK(g_downloads == 1 && g_releases == 2);
   CHECK(tex_mem[0] == 0x5a && tex_mem[64] == 0x5a);

   /* 4. Unaligned/short stride rejected safely with unmaps balanced. */
   b.hashed = false;
   b.row_bytes = 8;
   g_buf_maps = g_buf_unmaps = g_tex_maps = g_tex_unmaps = 0;
   CHECK(buffer_texture_upload(&b, why, sizeof(why)) < 0);
   CHECK(g_buf_maps == 1 && g_buf_unmaps == 1 && g_tex_maps == 1 && g_tex_unmaps == 1);

   /* 5. Map failures return error cleanly with unmaps balanced. */
   b.row_bytes = 32;
   g_fail_buf_map = true;
   g_buf_maps = g_buf_unmaps = g_tex_maps = g_tex_unmaps = 0;
   CHECK(buffer_texture_upload(&b, why, sizeof(why)) < 0);
   CHECK(g_buf_maps == 1 && g_buf_unmaps == 0 && g_tex_maps == 0);
   g_fail_buf_map = false;
   g_fail_tex_map = true;
   g_buf_maps = g_buf_unmaps = g_tex_maps = g_tex_unmaps = 0;
   CHECK(buffer_texture_upload(&b, why, sizeof(why)) < 0);
   CHECK(g_buf_maps == 1 && g_buf_unmaps == 1 && g_tex_maps == 1 && g_tex_unmaps == 0);

   printf("test-air-btex-upload: PASS all 5 scenarios\n");
   return 0;
}
"""


def main():
    air = Path(os.environ["ANNIBALE_AIR_DIR"])
    tex = (air / "air_metal_texture.inc").read_text()
    fns = "\n\n".join([
        extract(tex, "buffer_texture_upload"),
        extract(tex, "buffer_texture_pin_target"),
        extract(tex, "buffer_texture_sync_aliases"),
    ])
    with tempfile.TemporaryDirectory(prefix="air-btex-upload-") as tmp:
        src = Path(tmp) / "fixture.c"
        exe = Path(tmp) / "fixture"
        src.write_text(HARNESS.replace("__FUNCTIONS__", fns))
        subprocess.run(["clang", "-std=c11", "-Wall", "-Wextra", "-Werror", "-g",
                        "-fsanitize=address,undefined", "-fno-sanitize-recover=all",
                        str(src), "-o", str(exe)], check=True)
        subprocess.run([str(exe)], check=True)


if __name__ == "__main__":
    main()
