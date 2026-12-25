/* Depth/stencil-only end-of-pass MTLStoreActionDontCare invalidation tag on RW_COPY_CLEAR. */
#define RW_DISCARD_DEPTH_STORE_BIT (1u << 16)

typedef void (*rw_texture_invalidate_fn_t)(struct rwa_device *, struct rwa_texture *);
typedef int (*rw_buffer_to_texture_nowait_fn_t)(struct rwa_buffer *, size_t, size_t,
	struct rwa_texture *, unsigned, unsigned, const unsigned[3], const unsigned[3],
	char *, size_t);

static rw_texture_invalidate_fn_t
rw_texture_invalidate_sym(void)
{
	static rw_texture_invalidate_fn_t fn;
	static uint32_t looked;
	static os_unfair_lock lock = OS_UNFAIR_LOCK_INIT;

	if (__builtin_expect(__atomic_load_n(&looked, __ATOMIC_ACQUIRE) == 0, 0)) {
		os_unfair_lock_lock(&lock);
		if (looked == 0) {
			if (mesa.handle != NULL) {
				*(void **)&fn = dlsym(mesa.handle, "rwa_texture_invalidate");
			}
			__atomic_store_n(&looked, 1u, __ATOMIC_RELEASE);
		}
		os_unfair_lock_unlock(&lock);
	}
	return fn;
}

static bool
rw_has_texture_invalidate(void)
{
	return rw_texture_invalidate_sym() != NULL;
}

static rw_buffer_to_texture_nowait_fn_t
rw_buffer_to_texture_nowait_sym(void)
{
	static rw_buffer_to_texture_nowait_fn_t fn;
	static uint32_t looked;
	static os_unfair_lock lock = OS_UNFAIR_LOCK_INIT;

	if (__builtin_expect(__atomic_load_n(&looked, __ATOMIC_ACQUIRE) == 0, 0)) {
		os_unfair_lock_lock(&lock);
		if (looked == 0) {
			if (mesa.handle != NULL) {
				*(void **)&fn = dlsym(mesa.handle, "rwa_buffer_to_texture_nowait");
			}
			__atomic_store_n(&looked, 1u, __ATOMIC_RELEASE);
		}
		os_unfair_lock_unlock(&lock);
	}
	return fn;
}

static bool
rw_blit_force_finish(void)
{
	static int forced = -1;

	if (__builtin_expect(forced < 0, 0)) {
		const char *val = getenv("ANNIBALE_BLIT_FINISH");
		forced = (val != NULL && val[0] != '\0' && strcmp(val, "0") != 0) ? 1 : 0;
	}
	return forced != 0;
}

/* Tracks buffers potentially written by queued GPU work so pure CPU-staging
 * copyFromBuffer:toTexture: blits can skip synchronous mesa.finish().
 * Keep execute-time marks (RW_COPY_FILL/RW_COPY_BUFFER, serialized under rw_commit_lock and
 * cleared on mesa.finish()) separate from encode-time non-stream render shader buffer marks
 * (sticky, never cleared by an unrelated command buffer's mesa.finish() to prevent races). */
#define RW_BUF_EXEC_DIRTY_CAP 512u
#define RW_BUF_EXEC_DIRTY_MAX 384u
#define RW_BUF_RENDER_DIRTY_CAP 4096u
#define RW_BUF_RENDER_DIRTY_MAX 3072u
static os_unfair_lock rw_buf_dirty_lock = OS_UNFAIR_LOCK_INIT;
static uintptr_t rw_buf_exec_dirty_set[RW_BUF_EXEC_DIRTY_CAP];
static unsigned rw_buf_exec_dirty_count;
static bool rw_buf_exec_dirty_overflow;
static uintptr_t rw_buf_render_dirty_set[RW_BUF_RENDER_DIRTY_CAP];
static unsigned rw_buf_render_dirty_count;
static bool rw_buf_render_dirty_overflow;

static inline unsigned
rw_buf_hash_slot(uintptr_t key, unsigned mask)
{
	return (unsigned)((((uint64_t)key >> 4) * 0x9e3779b97f4a7c15ULL) >> 32) & mask;
}

static void
rw_buf_set_insert(uintptr_t *set, unsigned *count, bool *overflow, unsigned cap, unsigned max_load, uintptr_t key)
{
	if (*overflow) {
		return;
	}
	unsigned mask = cap - 1u;
	unsigned idx = rw_buf_hash_slot(key, mask);
	for (unsigned probe = 0; probe < cap; probe++) {
		uintptr_t cur = set[idx];
		if (cur == key) {
			return;
		}
		if (cur == 0) {
			if (*count >= max_load) {
				*overflow = true;
				return;
			}
			set[idx] = key;
			(*count)++;
			return;
		}
		idx = (idx + 1u) & mask;
	}
	*overflow = true;
}

static bool
rw_buf_set_contains(const uintptr_t *set, unsigned count, bool overflow, unsigned cap, uintptr_t key)
{
	if (overflow) {
		return true;
	}
	if (count == 0) {
		return false;
	}
	unsigned mask = cap - 1u;
	unsigned idx = rw_buf_hash_slot(key, mask);
	for (unsigned probe = 0; probe < cap; probe++) {
		uintptr_t cur = set[idx];
		if (cur == key) {
			return true;
		}
		if (cur == 0) {
			return false;
		}
		idx = (idx + 1u) & mask;
	}
	return false;
}

static void
rw_buf_mark_gpu_dirty(id buffer)
{
	uintptr_t key = (uintptr_t)buffer;

	if (key == 0) {
		return;
	}
	os_unfair_lock_lock(&rw_buf_dirty_lock);
	rw_buf_set_insert(rw_buf_exec_dirty_set, &rw_buf_exec_dirty_count,
	    &rw_buf_exec_dirty_overflow, RW_BUF_EXEC_DIRTY_CAP, RW_BUF_EXEC_DIRTY_MAX, key);
	os_unfair_lock_unlock(&rw_buf_dirty_lock);
}

static void
rw_buf_mark_render_dirty(id buffer)
{
	uintptr_t key = (uintptr_t)buffer;

	if (key == 0) {
		return;
	}
	os_unfair_lock_lock(&rw_buf_dirty_lock);
	rw_buf_set_insert(rw_buf_render_dirty_set, &rw_buf_render_dirty_count,
	    &rw_buf_render_dirty_overflow, RW_BUF_RENDER_DIRTY_CAP, RW_BUF_RENDER_DIRTY_MAX, key);
	os_unfair_lock_unlock(&rw_buf_dirty_lock);
}

static bool
rw_buf_is_gpu_dirty(id buffer)
{
	uintptr_t key = (uintptr_t)buffer;
	bool dirty = false;

	if (key == 0) {
		return false;
	}
	os_unfair_lock_lock(&rw_buf_dirty_lock);
	dirty = rw_buf_set_contains(rw_buf_exec_dirty_set, rw_buf_exec_dirty_count,
	        rw_buf_exec_dirty_overflow, RW_BUF_EXEC_DIRTY_CAP, key) ||
	    rw_buf_set_contains(rw_buf_render_dirty_set, rw_buf_render_dirty_count,
	        rw_buf_render_dirty_overflow, RW_BUF_RENDER_DIRTY_CAP, key);
	os_unfair_lock_unlock(&rw_buf_dirty_lock);
	return dirty;
}

static void
rw_buf_gpu_dirty_clear(void)
{
	os_unfair_lock_lock(&rw_buf_dirty_lock);
	if (rw_buf_exec_dirty_count != 0 || rw_buf_exec_dirty_overflow) {
		memset(rw_buf_exec_dirty_set, 0, sizeof(rw_buf_exec_dirty_set));
		rw_buf_exec_dirty_count = 0;
		rw_buf_exec_dirty_overflow = false;
	}
	os_unfair_lock_unlock(&rw_buf_dirty_lock);
}

/* Blit calls only record work. The command buffer executes these entries in the
 * same list as draws and dispatches, with the same resource ownership. */
static int
rw_run_copy(AnnibaleMetalWork *work, char *why, size_t why_size)
{
	if (work->copyKind == RW_COPY_FILL) {
		if (mesa.buffer_fill_nowait != NULL && !rw_sync_draws()) {
			rw_buf_mark_gpu_dirty(work->buffers[0]);
			return mesa.buffer_fill_nowait([work->buffers[0] mesaBuffer], work->copyOffsets[0],
			    work->copyLength, (uint8_t)work->copySize[0], why, why_size);
		}
		if (mesa.buffer_fill)
			return mesa.buffer_fill([work->buffers[0] mesaBuffer], work->copyOffsets[0],
			    work->copyLength, (uint8_t)work->copySize[0], why, why_size);
		snprintf(why, why_size, "AIR library lacks buffer fill support");
		return -1;
	}
	if (work->copyKind == RW_COPY_RGB2P_BEGIN || work->copyKind == RW_COPY_RGB2P_END) {
		if (mesa.texture_rgb2p_pass)
			return mesa.texture_rgb2p_pass([work->textures[0] mesaTexture],
			    work->copyKind == RW_COPY_RGB2P_BEGIN, why, why_size);
		snprintf(why, why_size, "AIR library lacks RGB2P render-pass support");
		return -1;
	}
	if (work->copyKind == RW_COPY_ROTATION_LOAD || work->copyKind == RW_COPY_ROTATION_STORE) {
		AnnibaleMetalTexture *texture = work->textures[0];
		return mesa.texture_rotate([texture mesaTexture], [texture annibaleRotationStorage],
		    work->copyKind == RW_COPY_ROTATION_LOAD, why, why_size);
	}
	if (work->copyKind == RW_COPY_CLEAR) {
		/* Depth/stencil-only end-of-pass MTLStoreActionDontCare invalidation: avoids
		 * GMEM->LPDDR5X depth/stencil writeback while leaving color attachments untouched. */
		if (work->colorCount == 0 && work->depth != nil &&
		    !work->clears && !work->clearsDepth && !work->clearsStencil &&
		    (work->discards & RW_DISCARD_DEPTH_STORE_BIT) != 0) {
			rw_texture_invalidate_fn_t inv = rw_texture_invalidate_sym();
			struct rwa_texture *depth = [work->depth mesaTexture];
			struct rwa_device *dev = [[work->depth device] mesaDevice];
			if (inv != NULL && dev != NULL && depth != NULL) {
				inv(dev, depth);
			}
			return 0;
		}
		struct rwa_texture *color[8] = { 0 }, *resolve[8] = { 0 };
		id owner = work->depth;
		for (unsigned i = 0; i < work->colorCount; i++) {
			color[i] = [work->color[i] mesaTexture];
			resolve[i] = [work->resolve[i] mesaTexture];
			if (work->color[i]) owner = work->color[i];
		}
		struct rwa_texture *depth = [work->depth mesaTexture];
		if (work->depth && !depth) {
			snprintf(why, why_size, "clear depth attachment is not an AIR texture");
			return -1;
		}
		struct rwa_draw pass = { .color = color, .color_count = work->colorCount, .resolve = resolve,
			.clear_color = work->clears ? &work->clearColor[0][0] : NULL,
			.discard = work->discards, .depth = depth,
			.clear_depth = work->clearsDepth ? &work->clearDepth : NULL,
			.clear_stencil = work->clearsStencil ? &work->clearStencil : NULL,
			.resolve_yinvert_mask = work->resolveYInvertMask };
		if (mesa.render_clear)
			return mesa.render_clear([[owner device] mesaDevice], &pass, why, why_size);
		snprintf(why, why_size, "AIR library lacks render-pass clear support");
		return -1;
	}
	if (work->copyKind == RW_COPY_ERROR) {
		snprintf(why, why_size, "%s", work->copyError);
		return -1;
	}
	if (work->copyKind == RW_COPY_BUFFER) {
		if (mesa.buffer_copy_nowait != NULL && !rw_sync_draws()) {
			rw_buf_mark_gpu_dirty(work->buffers[1]);
			return mesa.buffer_copy_nowait([work->buffers[0] mesaBuffer], work->copyOffsets[0],
				[work->buffers[1] mesaBuffer], work->copyOffsets[1], work->copyLength,
				why, why_size);
		}
		if (mesa.buffer_copy) {
			return mesa.buffer_copy([work->buffers[0] mesaBuffer], work->copyOffsets[0],
				[work->buffers[1] mesaBuffer], work->copyOffsets[1], work->copyLength,
				why, why_size);
		}
	}
	if (work->copyKind == RW_COPY_MIPMAP) {
		if (mesa.texture_generate_mipmaps == NULL) {
			snprintf(why, why_size, "this compiler library does not generate mipmaps");
			return -1;
		}
		return mesa.texture_generate_mipmaps([work->textures[0] mesaTexture], why,
						     why_size);
	}
	/* Written by the processor from the buffer's memory when the command buffer reaches it,
	 * which is how -replaceRegion: fills a texture; MercuryPosterExtension uploads its KTX
	 * textures this way. Skip synchronous mesa.finish() when the source is a pure CPU-staging
	 * buffer (Gallium's pipe->texture_subdata stages/syncs destination texture hazards). */
	if (work->copyKind == RW_COPY_BUFFER_TEXTURE && mesa.texture_write) {
		rw_buffer_to_texture_nowait_fn_t nowait_fn =
		    (!rw_sync_draws() && !rw_blit_force_finish()) ? rw_buffer_to_texture_nowait_sym() : NULL;
		if (nowait_fn != NULL && [work->buffers[0] mesaBuffer] != NULL) {
			return nowait_fn([work->buffers[0] mesaBuffer], work->copyOffsets[0],
				work->copyLength, [work->textures[0] mesaTexture], work->copyLevels[1],
				work->copySlices[1], work->copyOrigins[1], work->copySize, why, why_size);
		}
		id owner = work->textures[0] ? (id)work->textures[0] : (id)work->buffers[0];
		bool need_finish = rw_sync_draws() || rw_blit_force_finish() ||
		    __atomic_load_n(&rw_compute_ever_created, __ATOMIC_ACQUIRE) != 0 ||
		    __atomic_load_n(&rw_argbuf_ever_created, __ATOMIC_ACQUIRE) != 0 ||
		    rw_buf_is_gpu_dirty(work->buffers[0]);
		if (need_finish && mesa.finish != NULL) {
			if (mesa.finish([[owner device] mesaDevice], why, why_size) != 0)
				return -1;
			rw_buf_gpu_dirty_clear();
		}
		const char *bytes = [work->buffers[0] contents];

		return mesa.texture_write([work->textures[0] mesaTexture], work->copyLevels[1],
			work->copySlices[1], work->copyOrigins[1], work->copySize,
			bytes ? bytes + work->copyOffsets[0] : NULL, work->copyLength, why, why_size);
	}
	if (work->copyKind == RW_COPY_TEXTURE_BUFFER && mesa.texture_read) {
		id tex = work->textures[0];
		id buf = work->buffers[0];
		char *bytes = [buf contents];
		size_t buf_len = [buf length];
		if (bytes == NULL || work->copyOffsets[0] > buf_len) {
			snprintf(why, why_size, "texture-to-buffer copy destination is outside the buffer");
			return -1;
		}
		size_t avail = buf_len - work->copyOffsets[0];
		size_t h = work->copySize[1], d = work->copySize[2];
		if (h > 0 && d > 0 && work->copyLength > 0) {
			if (h > SIZE_MAX / d || work->copyLength > SIZE_MAX / (h * d) ||
			    work->copyLength * h * d > avail) {
				snprintf(why, why_size, "texture-to-buffer copy (%zu bytes/row x %zu x %zu) overflows destination buffer (%zu bytes)",
					 work->copyLength, h, d, avail);
				return -1;
			}
		}
		rw_buf_mark_gpu_dirty(buf);
		return mesa.texture_read([tex mesaTexture], work->copyLevels[0],
			work->copySlices[0], work->copyOrigins[0], work->copySize,
			bytes + work->copyOffsets[0], work->copyLength, why, why_size);
	}
	if (work->copyKind == RW_COPY_TEXTURE) {
		if (mesa.texture_copy_nowait != NULL && !rw_sync_draws()) {
			return mesa.texture_copy_nowait([work->textures[0] mesaTexture], work->copyLevels[0],
				work->copySlices[0], work->copyOrigins[0], [work->textures[1] mesaTexture],
				work->copyLevels[1], work->copySlices[1], work->copyOrigins[1],
				work->copySize, why, why_size);
		}
		if (mesa.texture_copy) {
			return mesa.texture_copy([work->textures[0] mesaTexture], work->copyLevels[0],
				work->copySlices[0], work->copyOrigins[0], [work->textures[1] mesaTexture],
				work->copyLevels[1], work->copySlices[1], work->copyOrigins[1],
				work->copySize, why, why_size);
		}
	}
	snprintf(why, why_size, "this compiler library does not implement the requested copy");
	return -1;
}

#include <objc/runtime.h>

/* A selector nobody answers aborts the process, and backboardd died fifteen times in one run on
 * -generateMipmapsForTexture: before anything was drawn. What a protocol of this encoder declares
 * is answered by forwarding: one log line each, so a single run shows every gap instead of only the
 * first. A selector no protocol declares still aborts. The protocols are looked up by name because
 * this file also builds into a host test that does not link Metal. */
static BOOL
protocol_declares(const char *name, SEL selector, struct objc_method_description *out)
{
	Protocol *protocol = objc_getProtocol(name);

	if (protocol == NULL) {
		return NO;
	}
	*out = protocol_getMethodDescription(protocol, selector, YES, YES);
	if (out->types == NULL) {
		*out = protocol_getMethodDescription(protocol, selector, NO, YES);
	}
	return out->types != NULL;
}

@interface AnnibaleMetalBlitEncoder : _MTLCommandEncoder {
	AnnibaleMetalCommandBuffer *_commandBuffer;
	BOOL _ended;
}
- (instancetype)initWithAnnibaleCommandBuffer:(AnnibaleMetalCommandBuffer *)commandBuffer;
@end

@implementation AnnibaleMetalBlitEncoder
- (instancetype)initWithAnnibaleCommandBuffer:(AnnibaleMetalCommandBuffer *)commandBuffer
{
	self = [super initWithCommandBuffer:commandBuffer];
	if (self) _commandBuffer = commandBuffer;
	return self;
}

- (id)device { return [_commandBuffer device]; }

- (void)rejectCopy:(const char *)reason
{
	AnnibaleMetalWork *work = [[AnnibaleMetalWork alloc] init];
	work->copyKind = RW_COPY_ERROR;
	snprintf(work->copyError, sizeof(work->copyError), "%s", reason);
	[_commandBuffer recordWork:work];
	[work release];
}

- (BOOL)acceptSource:(id)source destination:(id)destination resourceClass:(Class)cls
{
	if (_ended) {
		[NSException raise:NSInternalInconsistencyException format:@"copy after endEncoding"];
		return NO;
	}
	if (![source isKindOfClass:cls] || ![destination isKindOfClass:cls] ||
	    [source device] != [self device] || [destination device] != [self device]) {
		[self rejectCopy:"copy requires an active encoder and resources from its device"];
		return NO;
	}
	return YES;
}

- (void)fillBuffer:(id)buffer range:(NSRange)range value:(uint8_t)value
{
	if (![self acceptSource:buffer destination:buffer resourceClass:[AnnibaleMetalBuffer class]])
		return;
	AnnibaleMetalWork *work = [[AnnibaleMetalWork alloc] init];
	work->copyKind = RW_COPY_FILL;
	work->count = 1;
	work->buffers[0] = buffer;
	work->copyOffsets[0] = range.location;
	work->copyLength = range.length;
	work->copySize[0] = value;
	[_commandBuffer recordWork:work];
	[work release];
}

- (void)copyFromBuffer:(id)source sourceOffset:(NSUInteger)sourceOffset
	      toBuffer:(id)destination destinationOffset:(NSUInteger)destinationOffset
		  size:(NSUInteger)size
{
	if (![self acceptSource:source destination:destination resourceClass:[AnnibaleMetalBuffer class]])
		return;
	AnnibaleMetalWork *work = [[AnnibaleMetalWork alloc] init];
	work->copyKind = RW_COPY_BUFFER;
	work->count = 2;
	work->buffers[0] = source;
	work->buffers[1] = destination;
	work->copyOffsets[0] = sourceOffset;
	work->copyOffsets[1] = destinationOffset;
	work->copyLength = size;
	[_commandBuffer recordWork:work];
	[work release];
}

- (void)copyFromBuffer:(id)source sourceOffset:(NSUInteger)sourceOffset
     sourceBytesPerRow:(NSUInteger)bytesPerRow sourceBytesPerImage:(NSUInteger)bytesPerImage
	    sourceSize:(MTLSize)size toTexture:(id)destination
      destinationSlice:(NSUInteger)slice destinationLevel:(NSUInteger)level
     destinationOrigin:(MTLOrigin)origin
{
	(void)bytesPerImage;   /* rwa_texture_write takes a 3D region's slices as packed rows */
	if (_ended || ![source isKindOfClass:[AnnibaleMetalBuffer class]] ||
	    ![destination isKindOfClass:[AnnibaleMetalTexture class]] ||
	    [source device] != [self device] || [destination device] != [self device]) {
		[self rejectCopy:"buffer-to-texture copy requires an active encoder and a buffer and "
				 "a texture of its device"];
		return;
	}
	AnnibaleMetalWork *work = [[AnnibaleMetalWork alloc] init];
	work->copyKind = RW_COPY_BUFFER_TEXTURE;
	work->count = 1;
	work->buffers[0] = source;
	work->textureCount = 1;
	work->textures[0] = destination;
	work->copyOffsets[0] = sourceOffset;
	work->copyLength = bytesPerRow;
	work->copyLevels[1] = (unsigned)level;
	work->copySlices[1] = (unsigned)slice;
	unsigned to[3] = { origin.x, origin.y, origin.z };
	unsigned extent[3] = { size.width, size.height, size.depth };
	memcpy(work->copyOrigins[1], to, sizeof(to));
	memcpy(work->copySize, extent, sizeof(extent));
	[_commandBuffer recordWork:work];
	[work release];
}

- (void)copyFromBuffer:(id)source sourceOffset:(NSUInteger)sourceOffset
     sourceBytesPerRow:(NSUInteger)bytesPerRow sourceBytesPerImage:(NSUInteger)bytesPerImage
	    sourceSize:(MTLSize)size toTexture:(id)destination
      destinationSlice:(NSUInteger)slice destinationLevel:(NSUInteger)level
     destinationOrigin:(MTLOrigin)origin options:(NSUInteger)options
{
	/* MTLBlitOptionRowLinearPVRTC needs nothing here: a non-zero sourceBytesPerRow reaches
	 * rwa_texture_write as rows of blocks, which is how an Apple GPU reads a PVRTC copy from a
	 * buffer with or without the option. */
	(void)options;
	[self copyFromBuffer:source sourceOffset:sourceOffset sourceBytesPerRow:bytesPerRow
	 sourceBytesPerImage:bytesPerImage sourceSize:size toTexture:destination
	    destinationSlice:slice destinationLevel:level destinationOrigin:origin];
}

- (void)copyFromTexture:(id)source sourceSlice:(NSUInteger)sourceSlice
	   sourceLevel:(NSUInteger)sourceLevel sourceOrigin:(MTLOrigin)sourceOrigin
	    sourceSize:(MTLSize)size toBuffer:(id)destination
     destinationOffset:(NSUInteger)destinationOffset
destinationBytesPerRow:(NSUInteger)bytesPerRow
destinationBytesPerImage:(NSUInteger)bytesPerImage
{
	(void)bytesPerImage;   /* rwa_texture_read takes a 3D region's slices as packed rows */
	if (_ended || ![source isKindOfClass:[AnnibaleMetalTexture class]] ||
	    ![destination isKindOfClass:[AnnibaleMetalBuffer class]] ||
	    [source device] != [self device] || [destination device] != [self device]) {
		[self rejectCopy:"texture-to-buffer copy requires an active encoder and a texture and "
				 "a buffer of its device"];
		return;
	}
	if (sourceSlice > UINT32_MAX || sourceLevel > UINT32_MAX ||
	    sourceOrigin.x > UINT32_MAX || sourceOrigin.y > UINT32_MAX || sourceOrigin.z > UINT32_MAX ||
	    size.width > UINT32_MAX || size.height > UINT32_MAX || size.depth > UINT32_MAX) {
		[self rejectCopy:"texture-to-buffer copy parameters exceed the 32-bit resource contract"];
		return;
	}
	AnnibaleMetalWork *work = [[AnnibaleMetalWork alloc] init];
	work->copyKind = RW_COPY_TEXTURE_BUFFER;
	work->textureCount = 1;
	work->textures[0] = source;
	work->count = 1;
	work->buffers[0] = destination;
	work->copyOffsets[0] = destinationOffset;
	work->copyLength = bytesPerRow;
	work->copyLevels[0] = (unsigned)sourceLevel;
	work->copySlices[0] = (unsigned)sourceSlice;
	unsigned from[3] = { sourceOrigin.x, sourceOrigin.y, sourceOrigin.z };
	unsigned extent[3] = { size.width, size.height, size.depth };
	memcpy(work->copyOrigins[0], from, sizeof(from));
	memcpy(work->copySize, extent, sizeof(extent));
	[_commandBuffer recordWork:work];
	[work release];
}

- (void)copyFromTexture:(id)source sourceSlice:(NSUInteger)sourceSlice
	   sourceLevel:(NSUInteger)sourceLevel sourceOrigin:(MTLOrigin)sourceOrigin
	    sourceSize:(MTLSize)size toBuffer:(id)destination
     destinationOffset:(NSUInteger)destinationOffset
destinationBytesPerRow:(NSUInteger)bytesPerRow
destinationBytesPerImage:(NSUInteger)bytesPerImage
	       options:(NSUInteger)options
{
	(void)options;
	[self copyFromTexture:source sourceSlice:sourceSlice sourceLevel:sourceLevel
		 sourceOrigin:sourceOrigin sourceSize:size toBuffer:destination
	    destinationOffset:destinationOffset destinationBytesPerRow:bytesPerRow
     destinationBytesPerImage:bytesPerImage];
}

- (void)copyFromTexture:(id)source sourceSlice:(NSUInteger)sourceSlice
	   sourceLevel:(NSUInteger)sourceLevel sourceOrigin:(MTLOrigin)sourceOrigin
	    sourceSize:(MTLSize)size toTexture:(id)destination
      destinationSlice:(NSUInteger)destinationSlice destinationLevel:(NSUInteger)destinationLevel
     destinationOrigin:(MTLOrigin)destinationOrigin
{
	if (![self acceptSource:source destination:destination resourceClass:[AnnibaleMetalTexture class]])
		return;
	if (sourceSlice > UINT32_MAX || sourceLevel > UINT32_MAX ||
	    destinationSlice > UINT32_MAX || destinationLevel > UINT32_MAX ||
	    sourceOrigin.x > UINT32_MAX || sourceOrigin.y > UINT32_MAX || sourceOrigin.z > UINT32_MAX ||
	    destinationOrigin.x > UINT32_MAX || destinationOrigin.y > UINT32_MAX || destinationOrigin.z > UINT32_MAX ||
	    size.width > UINT32_MAX || size.height > UINT32_MAX || size.depth > UINT32_MAX) {
		[self rejectCopy:"texture copy parameters exceed the 32-bit resource contract"];
		return;
	}
	/* Still-capture triage: name an IOSurface a copy writes to (A1 first-shot dark). */
	static unsigned said_blit;
	void *sf = [destination respondsToSelector:sel_registerName("iosurface")] ?
	    ((void *(*)(id, SEL))objc_msgSend)(destination, sel_registerName("iosurface")) : NULL;
	if (sf != NULL && said_blit++ < 96) {
		rw_print("blit targets surface %u plane %lu\n", ann_surface_id(sf),
			 (unsigned long)((NSUInteger(*)(id, SEL))objc_msgSend)(
			     destination, sel_registerName("iosurfacePlane")));
	}
	AnnibaleMetalWork *work = [[AnnibaleMetalWork alloc] init];
	work->copyKind = RW_COPY_TEXTURE;
	work->textureCount = 2;
	work->textures[0] = source;
	work->textures[1] = destination;
	work->copyLevels[0] = sourceLevel;
	work->copyLevels[1] = destinationLevel;
	work->copySlices[0] = sourceSlice;
	work->copySlices[1] = destinationSlice;
	unsigned from[3] = { sourceOrigin.x, sourceOrigin.y, sourceOrigin.z };
	unsigned to[3] = { destinationOrigin.x, destinationOrigin.y, destinationOrigin.z };
	unsigned extent[3] = { size.width, size.height, size.depth };
	memcpy(work->copyOrigins[0], from, sizeof(from));
	memcpy(work->copyOrigins[1], to, sizeof(to));
	memcpy(work->copySize, extent, sizeof(extent));
	[_commandBuffer recordWork:work];
	[work release];
}

/* Whole levels and slices, recorded as one region copy each. */
- (void)copyFromTexture:(id)source sourceSlice:(NSUInteger)sourceSlice
	   sourceLevel:(NSUInteger)sourceLevel toTexture:(id)destination
      destinationSlice:(NSUInteger)destinationSlice destinationLevel:(NSUInteger)destinationLevel
	    sliceCount:(NSUInteger)sliceCount levelCount:(NSUInteger)levelCount
{
	if (![self acceptSource:source destination:destination resourceClass:[AnnibaleMetalTexture class]])
		return;
	id<MTLTexture> from = source;

	for (NSUInteger l = 0; l < levelCount; l++) {
		NSUInteger level = sourceLevel + l;
		MTLSize size = MTLSizeMake(MAX([from width] >> level, 1), MAX([from height] >> level, 1),
					   MAX([from depth] >> level, 1));

		for (NSUInteger s = 0; s < sliceCount; s++)
			[self copyFromTexture:source sourceSlice:sourceSlice + s sourceLevel:level
				 sourceOrigin:MTLOriginMake(0, 0, 0) sourceSize:size toTexture:destination
			     destinationSlice:destinationSlice + s destinationLevel:destinationLevel + l
			    destinationOrigin:MTLOriginMake(0, 0, 0)];
	}
}

- (void)copyFromTexture:(id)source toTexture:(id)destination
{
	if (![self acceptSource:source destination:destination resourceClass:[AnnibaleMetalTexture class]])
		return;
	id<MTLTexture> from = source, to = destination;
	MTLTextureType fromType = [from textureType], toType = [to textureType];
	NSUInteger fromSlices = [from arrayLength] *
	    (fromType == MTLTextureTypeCube || fromType == MTLTextureTypeCubeArray ? 6u : 1u);
	NSUInteger toSlices = [to arrayLength] *
	    (toType == MTLTextureTypeCube || toType == MTLTextureTypeCubeArray ? 6u : 1u);
	NSUInteger slices = MIN(fromSlices, toSlices);
	NSUInteger levels = MIN([from mipmapLevelCount], [to mipmapLevelCount]);

	[self copyFromTexture:source sourceSlice:0 sourceLevel:0 toTexture:destination
	     destinationSlice:0 destinationLevel:0 sliceCount:slices levelCount:levels];
}

- (void)generateMipmapsForTexture:(id)texture
{
	if (_ended) {
		[NSException raise:NSInternalInconsistencyException format:@"copy after endEncoding"];
		return;
	}
	if (![texture isKindOfClass:[AnnibaleMetalTexture class]] || [texture device] != [self device]) {
		[self rejectCopy:"mipmap generation requires a texture of this device"];
		return;
	}
	/* Recorded, not run: level 0 is written by whatever this command buffer drew into it
	 * earlier, and the downsample has to happen after that and before whatever samples the
	 * higher levels. The command buffer runs its work in the order it was recorded.
	 */
	AnnibaleMetalWork *work = [[AnnibaleMetalWork alloc] init];
	work->copyKind = RW_COPY_MIPMAP;
	work->textures[0] = texture;
	work->textureCount = 1;
	[_commandBuffer recordWork:work];
	[work release];
}

/* Texture contents live in one layout in memory the GPU and the CPU read alike, so there is
 * no migration for these four to record: the access-optimization they exist to arrange is
 * already the only state a texture here has. They must still be implemented, because
 * _MTLCommandEncoder answers them with a raise of doesNotRecognizeSelector, and a raise the
 * superclass implementation performs never reaches methodSignatureForSelector below -- the
 * object aborts where a protocol-declared gap would only log. smoba (Unity) sends
 * -optimizeContentsForGPUAccess: while it uploads its first textures, two seconds into
 * launch, and died of exactly that on 2026-12-08. */
- (void)optimizeContentsForGPUAccess:(id)texture
{
	(void)texture;
}

- (void)optimizeContentsForGPUAccess:(id)texture slice:(NSUInteger)slice level:(NSUInteger)level
{
	(void)texture; (void)slice; (void)level;
}

- (void)optimizeContentsForCPUAccess:(id)texture
{
	(void)texture;
}

- (void)optimizeContentsForCPUAccess:(id)texture slice:(NSUInteger)slice level:(NSUInteger)level
{
	(void)texture; (void)slice; (void)level;
}

- (void)annibaleRecordMemoryBarrier
{
	if (_ended || _commandBuffer == nil) {
		return;
	}
	AnnibaleMetalWork *work = [[AnnibaleMetalWork alloc] init];
	work->copyKind = RW_COPY_MEMORY_BARRIER;
	work->copySize[0] = 0; /* 0 asks rwa_memory_barrier for the full default barrier mask */
	[_commandBuffer recordWork:work];
	[work release];
}

- (void)updateFence:(id)fence
{
	(void)fence;
	[self annibaleRecordMemoryBarrier];
}

- (void)waitForFence:(id)fence
{
	(void)fence;
	[self annibaleRecordMemoryBarrier];
}

- (NSMethodSignature *)methodSignatureForSelector:(SEL)selector
{
	NSMethodSignature *signature = [super methodSignatureForSelector:selector];
	struct objc_method_description description;

	if (signature == NULL &&
	    (protocol_declares("MTLBlitCommandEncoder", selector, &description) ||
	     protocol_declares("MTLCommandEncoder", selector, &description))) {
		signature = [NSMethodSignature signatureWithObjCTypes:description.types];
	}
	return signature;
}

- (void)forwardInvocation:(NSInvocation *)invocation
{
	static const char none[32];
	NSUInteger length = invocation.methodSignature.methodReturnLength;

	rw_print("blit selector %s is not implemented\n", sel_getName(invocation.selector));
	if (length > 0 && length <= sizeof(none)) {
		[invocation setReturnValue:(void *)none];
	}
}

- (void)endEncoding
{
	if (_ended) {
		[NSException raise:NSInternalInconsistencyException format:@"blit encoder already ended"];
		return;
	}
	_ended = YES;
	[super endEncoding];
	_commandBuffer = nil;
}
@end

static void
rw_record_resolve_blits(AnnibaleMetalCommandBuffer *cb, unsigned colorCount, id color[8],
    id resolveTo[8], const unsigned colorLevel[8], const unsigned colorSlice[8],
    const unsigned resolveLevel[8], const unsigned resolveSlice[8])
{
	for (unsigned i = 0; i < colorCount && i < 8; i++) {
		id from = color[i], to = resolveTo[i];
		if (from == nil || to == nil) continue;
		AnnibaleMetalWork *w = [[AnnibaleMetalWork alloc] init];
		unsigned fw = (unsigned)MAX([(id<MTLTexture>)from width], 1ul);
		unsigned fh = (unsigned)MAX([(id<MTLTexture>)from height], 1ul);
		unsigned tw = (unsigned)MAX([(id<MTLTexture>)to width] >> resolveLevel[i], 1ul);
		unsigned th = (unsigned)MAX([(id<MTLTexture>)to height] >> resolveLevel[i], 1ul);
		BOOL hasParent = [from respondsToSelector:@selector(parentTexture)] && [from parentTexture] != nil;

		w->copyKind = RW_BLIT_TEXTURE;
		w->textureCount = 2;
		w->textures[0] = from;
		w->textures[1] = to;
		w->copyLevels[0] = hasParent ? 0 : colorLevel[i];
		w->copyLevels[1] = resolveLevel[i];
		w->copySlices[0] = hasParent ? 0 : colorSlice[i];
		w->copySlices[1] = resolveSlice[i];
		w->copySize[0] = MIN(fw, tw);
		w->copySize[1] = MIN(fh, th);
		w->copySize[2] = 1;
		[cb recordWork:w];
		[w release];
	}
}
