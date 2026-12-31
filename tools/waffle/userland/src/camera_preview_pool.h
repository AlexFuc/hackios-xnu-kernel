/*
 * Real-time preview render pool for camera_device_stream.inc (G28).
 *
 * The capture thread runs under Darwin THREAD_TIME_CONSTRAINT_POLICY so software
 * HEVC encoding (VCPHEVC) cannot preempt metering or autofocus. Dispatching preview
 * render slices onto a global QOS_CLASS_USER_INTERACTIVE queue inverted priority:
 * normal-QoS libdispatch workers were preempted by VCPHEVC for 24-28 ms while the
 * RT capture thread blocked at dispatch_apply_f. Persistent per-stream helper threads
 * configured with the same time-constraint policy plus lock-free atomic work stealing
 * keep every preview slice at RT priority without static-partition tail stalls.
 */
#ifndef ANNIBALE_CAMERA_PREVIEW_POOL_H
#define ANNIBALE_CAMERA_PREVIEW_POOL_H

#include <mach/kern_return.h>
#include <mach/mach_time.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>
#include <sys/sysctl.h>

#define CAMERA_PREVIEW_POOL_MAX_HELPERS 2u

typedef kern_return_t (*camera_preview_rt_fn)(const mach_timebase_info_data_t *tb, uint32_t fps_milli);
typedef void (*camera_preview_work_fn)(void *ctx, size_t piece);

struct camera_preview_pool {
	pthread_mutex_t lock;
	pthread_cond_t work_cv;
	pthread_cond_t done_cv;
	pthread_t helpers[CAMERA_PREVIEW_POOL_MAX_HELPERS];
	mach_timebase_info_data_t tb;
	uint32_t fps_milli;
	camera_preview_rt_fn rt_fn;
	camera_preview_work_fn fn;
	void *ctx;
	size_t pieces;
	_Atomic size_t next_piece;
	uint64_t gen;
	unsigned n_helpers;
	unsigned active_helpers;
	bool stop;
	bool initialized;
};

static _Thread_local struct camera_preview_pool *camera_preview_active_pool;

static inline unsigned
camera_preview_pool_helper_count(int ncpu)
{
	if (ncpu <= 1) {
		return 0u;
	}
	unsigned want = (unsigned)(ncpu - 1);
	return want > CAMERA_PREVIEW_POOL_MAX_HELPERS ? CAMERA_PREVIEW_POOL_MAX_HELPERS : want;
}

static inline int
camera_preview_pool_online_cpus(void)
{
	int ncpu = 0;
	size_t size = sizeof(ncpu);

	if (sysctlbyname("hw.ncpu", &ncpu, &size, NULL, 0) != 0 || ncpu < 1) {
		return 1;
	}
	return ncpu;
}

static void *
camera_preview_pool_worker(void *arg)
{
	struct camera_preview_pool *pool = arg;
	uint64_t seen_gen = 0;

	pthread_setname_np("annibale-cam-rt");
	if (pool->rt_fn != NULL) {
		(void)pool->rt_fn(&pool->tb, pool->fps_milli);
	}
	for (;;) {
		camera_preview_work_fn fn;
		void *ctx;
		size_t pieces;

		pthread_mutex_lock(&pool->lock);
		while (!pool->stop && pool->gen == seen_gen) {
			pthread_cond_wait(&pool->work_cv, &pool->lock);
		}
		if (pool->stop) {
			pthread_mutex_unlock(&pool->lock);
			return NULL;
		}
		seen_gen = pool->gen;
		fn = pool->fn;
		ctx = pool->ctx;
		pieces = pool->pieces;
		pthread_mutex_unlock(&pool->lock);

		for (;;) {
			size_t idx = atomic_fetch_add_explicit(&pool->next_piece, 1u, memory_order_relaxed);
			if (idx >= pieces) {
				break;
			}
			fn(ctx, idx);
		}

		pthread_mutex_lock(&pool->lock);
		if (--pool->active_helpers == 0u) {
			pthread_cond_signal(&pool->done_cv);
		}
		pthread_mutex_unlock(&pool->lock);
	}
}

static inline void
camera_preview_pool_init(struct camera_preview_pool *pool, const mach_timebase_info_data_t *tb,
    uint32_t fps_milli, int ncpu, camera_preview_rt_fn rt_fn)
{
	if (pool == NULL) {
		return;
	}
	memset(pool, 0, sizeof(*pool));
	unsigned want = camera_preview_pool_helper_count(ncpu);
	if (want == 0u) {
		return;
	}
	if (tb != NULL) {
		pool->tb = *tb;
	}
	pool->fps_milli = fps_milli;
	pool->rt_fn = rt_fn;
	if (pthread_mutex_init(&pool->lock, NULL) != 0) {
		return;
	}
	if (pthread_cond_init(&pool->work_cv, NULL) != 0) {
		pthread_mutex_destroy(&pool->lock);
		return;
	}
	if (pthread_cond_init(&pool->done_cv, NULL) != 0) {
		pthread_cond_destroy(&pool->work_cv);
		pthread_mutex_destroy(&pool->lock);
		return;
	}
	for (unsigned i = 0; i < want; i++) {
		if (pthread_create(&pool->helpers[pool->n_helpers], NULL, camera_preview_pool_worker, pool) == 0) {
			pool->n_helpers++;
		}
	}
	if (pool->n_helpers == 0u) {
		pthread_cond_destroy(&pool->done_cv);
		pthread_cond_destroy(&pool->work_cv);
		pthread_mutex_destroy(&pool->lock);
		return;
	}
	pool->initialized = true;
}

static inline void
camera_preview_pool_apply(struct camera_preview_pool *pool, size_t pieces, void *ctx, camera_preview_work_fn fn)
{
	if (pieces == 0u || fn == NULL) {
		return;
	}
	if (pool == NULL || !pool->initialized || pool->n_helpers == 0u || pieces == 1u) {
		for (size_t i = 0; i < pieces; i++) {
			fn(ctx, i);
		}
		return;
	}

	pthread_mutex_lock(&pool->lock);
	pool->fn = fn;
	pool->ctx = ctx;
	pool->pieces = pieces;
	atomic_store_explicit(&pool->next_piece, 0u, memory_order_relaxed);
	pool->active_helpers = pool->n_helpers;
	pool->gen++;
	pthread_cond_broadcast(&pool->work_cv);
	pthread_mutex_unlock(&pool->lock);

	for (;;) {
		size_t idx = atomic_fetch_add_explicit(&pool->next_piece, 1u, memory_order_relaxed);
		if (idx >= pieces) {
			break;
		}
		fn(ctx, idx);
	}

	pthread_mutex_lock(&pool->lock);
	while (pool->active_helpers != 0u) {
		pthread_cond_wait(&pool->done_cv, &pool->lock);
	}
	pool->fn = NULL;
	pool->ctx = NULL;
	pool->pieces = 0u;
	pthread_mutex_unlock(&pool->lock);
}

static inline void
camera_preview_pool_destroy(struct camera_preview_pool *pool)
{
	if (pool == NULL || !pool->initialized) {
		return;
	}
	pthread_mutex_lock(&pool->lock);
	pool->stop = true;
	pool->gen++;
	pthread_cond_broadcast(&pool->work_cv);
	pthread_mutex_unlock(&pool->lock);

	for (unsigned i = 0; i < pool->n_helpers; i++) {
		pthread_join(pool->helpers[i], NULL);
	}
	pthread_cond_destroy(&pool->done_cv);
	pthread_cond_destroy(&pool->work_cv);
	pthread_mutex_destroy(&pool->lock);
	memset(pool, 0, sizeof(*pool));
}

#endif /* ANNIBALE_CAMERA_PREVIEW_POOL_H */
