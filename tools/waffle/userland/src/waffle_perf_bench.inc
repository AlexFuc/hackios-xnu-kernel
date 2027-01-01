/*
 * waffle_perf_bench.inc — Automated Phase 5A hands-free performance, 3D GPU gaming,
 * storage (UFS 4.0 / APFS), and adaptive scheduling benchmark suite for waffle_probe.
 *
 * Subcommands (invoked via annsh or CLI, zero UI interaction required):
 *   waffle_probe perf-storage   UFS DKIOC attributes + direct-I/O seq/rand4k + APFS unlinked fsync
 *   waffle_probe perf-cpu       4-profile (eco/daily/gaming/auto) 120Hz burst, ST, 8T compute & cooldown
 *   waffle_probe perf-gpu       Adreno 750 GLES 3.0 1080p 3D shader + Metal/CoreImage + auto-gaming hint
 *
 * Pure C statistics helpers between PERF_BENCH_STATS_BEGIN / END are host-tested under ASan/UBSan.
 */
#ifndef WAFFLE_PERF_BENCH_INC
#define WAFFLE_PERF_BENCH_INC

#import <CoreGraphics/CoreGraphics.h>
#import <CoreImage/CoreImage.h>
#import <Metal/Metal.h>
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wdeprecated-declarations"
#import <OpenGLES/EAGL.h>
#import <OpenGLES/ES3/gl.h>
#import <OpenGLES/ES3/glext.h>
#pragma clang diagnostic pop

#include <math.h>
#include <net/if.h>
#include <pthread.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <sys/sysctl.h>
#include <time.h>

/* Exact XNU 12377.121.6 bsd/sys/disk.h DKIOC constants (omitted from iPhoneOS SDK headers). */
#define WAFFLE_DKIOCGETBLOCKSIZE            _IOR('d', 24, uint32_t)
#define WAFFLE_DKIOCGETLOCATION             _IOR('d', 33, uint64_t)
#define WAFFLE_DKIOCGETMAXBLOCKCOUNTREAD    _IOR('d', 64, uint64_t)
#define WAFFLE_DKIOCGETMAXSEGMENTCOUNTREAD  _IOR('d', 66, uint64_t)
#define WAFFLE_DKIOCGETMAXBYTECOUNTREAD     _IOR('d', 70, uint64_t)
#define WAFFLE_DKIOCISVIRTUAL               _IOR('d', 72, uint32_t)
#define WAFFLE_DKIOCGETCOMMANDPOOLSIZE      _IOR('d', 78, uint32_t)
#define WAFFLE_DKIOCISSOLIDSTATE            _IOR('d', 79, uint32_t)
#define WAFFLE_DKIOCGETTHROTTLEMASK         _IOR('d', 80, uint64_t)

/* PERF_BENCH_STATS_BEGIN */
struct perf_bench_stats {
	size_t count;
	double avg_ms;
	double p50_ms;
	double p95_ms;
	double p99_ms;
	double max_ms;
	double avg_fps;
	double low1_fps;
	size_t over_8p3ms;
	size_t over_16p7ms;
};

static int
perf_cmp_double(const void *a, const void *b)
{
	double da = *(const double *)a;
	double db = *(const double *)b;
	return (da > db) - (da < db);
}

static void
perf_compute_stats(const double *samples_ms, size_t n, struct perf_bench_stats *out)
{
	memset(out, 0, sizeof(*out));
	if (samples_ms == NULL || n == 0) {
		return;
	}
	double *sorted = (double *)malloc(n * sizeof(double));
	if (sorted == NULL) {
		return;
	}
	double sum = 0.0;
	for (size_t i = 0; i < n; i++) {
		double v = samples_ms[i];
		if (v < 0.0) v = 0.0;
		sorted[i] = v;
		sum += v;
		if (v > 8.3333) out->over_8p3ms++;
		if (v > 16.6667) out->over_16p7ms++;
	}
	qsort(sorted, n, sizeof(double), perf_cmp_double);
	out->count = n;
	out->avg_ms = sum / (double)n;
	out->p50_ms = sorted[(size_t)((n - 1) * 0.50)];
	out->p95_ms = sorted[(size_t)((n - 1) * 0.95)];
	out->p99_ms = sorted[(size_t)((n - 1) * 0.99)];
	out->max_ms = sorted[n - 1];
	out->avg_fps = out->avg_ms > 1e-6 ? (1000.0 / out->avg_ms) : 0.0;
	/* True 1% Low FPS: mean of the slowest ceil(1%) frames. */
	size_t slow_n = (n + 99) / 100;
	if (slow_n < 1) slow_n = 1;
	if (slow_n > n) slow_n = n;
	double slow_sum = 0.0;
	for (size_t i = n - slow_n; i < n; i++) {
		slow_sum += sorted[i];
	}
	double slow_avg = slow_sum / (double)slow_n;
	out->low1_fps = slow_avg > 1e-6 ? (1000.0 / slow_avg) : 0.0;
	free(sorted);
}

static uint32_t
perf_fnv1a32(const uint8_t *data, size_t len)
{
	uint32_t h = 2166136261u;
	for (size_t i = 0; i < len; i++) {
		h ^= (uint32_t)data[i];
		h *= 16777619u;
	}
	return h;
}
/* PERF_BENCH_STATS_END */

static inline uint64_t
perf_now_ns(void)
{
	return clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
}

static bool
perf_sysctl_u32(const char *name, uint32_t *out)
{
	uint32_t v = 0;
	size_t sz = sizeof(v);
	if (sysctlbyname(name, &v, &sz, NULL, 0) != 0) {
		return false;
	}
	*out = v;
	return true;
}

static bool
perf_sysctl_set_u32(const char *name, uint32_t val)
{
	return sysctlbyname(name, NULL, NULL, &val, sizeof(val)) == 0;
}

static bool
perf_sysctl_u64(const char *name, uint64_t *out)
{
	uint64_t v = 0;
	size_t sz = sizeof(v);
	if (sysctlbyname(name, &v, &sz, NULL, 0) != 0) {
		return false;
	}
	*out = v;
	return true;
}

static void
perf_sysctl_str(const char *name, char *buf, size_t bufsz)
{
	size_t sz = bufsz > 0 ? bufsz - 1 : 0;
	if (bufsz == 0) return;
	buf[0] = '\0';
	if (sysctlbyname(name, buf, &sz, NULL, 0) == 0) {
		buf[sz < bufsz ? sz : bufsz - 1] = '\0';
	} else {
		snprintf(buf, bufsz, "(unavail)");
	}
}

/* =========================== Stage 1: UFS + APFS Storage =========================== */

static void
perf_probe_disk_ioctls(const char *devpath)
{
	int fd = open(devpath, O_RDONLY | O_NONBLOCK);
	if (fd < 0) {
		printf("waffle_probe: perf_storage dev=%s open_err=%d(%s)\n", devpath, errno, strerror(errno));
		return;
	}
	uint32_t is_ssd = 99, is_virt = 99, blk_sz = 0, cmd_pool = 0;
	uint64_t throt = 0, loc = 99, max_blk = 0, max_byte = 0, max_seg = 0;
	int r_ssd = ioctl(fd, WAFFLE_DKIOCISSOLIDSTATE, &is_ssd);
	int r_thr = ioctl(fd, WAFFLE_DKIOCGETTHROTTLEMASK, &throt);
	int r_vrt = ioctl(fd, WAFFLE_DKIOCISVIRTUAL, &is_virt);
	int r_loc = ioctl(fd, WAFFLE_DKIOCGETLOCATION, &loc);
	int r_blk = ioctl(fd, WAFFLE_DKIOCGETBLOCKSIZE, &blk_sz);
	int r_mbl = ioctl(fd, WAFFLE_DKIOCGETMAXBLOCKCOUNTREAD, &max_blk);
	int r_mby = ioctl(fd, WAFFLE_DKIOCGETMAXBYTECOUNTREAD, &max_byte);
	int r_msg = ioctl(fd, WAFFLE_DKIOCGETMAXSEGMENTCOUNTREAD, &max_seg);
	int r_cpl = ioctl(fd, WAFFLE_DKIOCGETCOMMANDPOOLSIZE, &cmd_pool);
	close(fd);
	printf("waffle_probe: perf_storage dev=%s isssd=%d(rc=%d) throttle=0x%llx(rc=%d) virt=%u(rc=%d) loc=%llu(rc=%d) blk=%u(rc=%d)\n",
	    devpath, (int)is_ssd, r_ssd, (unsigned long long)throt, r_thr,
	    is_virt, r_vrt, (unsigned long long)loc, r_loc, blk_sz, r_blk);
	printf("waffle_probe: perf_storage dev=%s max_blk=%llu(rc=%d) max_byte=%llu(rc=%d) max_seg=%llu(rc=%d) cmd_pool=%u(rc=%d)\n",
	    devpath, (unsigned long long)max_blk, r_mbl, (unsigned long long)max_byte, r_mby,
	    (unsigned long long)max_seg, r_msg, cmd_pool, r_cpl);
}

static int
cmd_perf_storage(void)
{
	printf("waffle_probe: perf_storage begin\n");
	perf_probe_disk_ioctls("/dev/disk0");

	uint64_t req0 = 0, err0 = 0, mif0 = 0, wr0 = 0;
	perf_sysctl_u64("kern.annibale.ufs_native_requests", &req0);
	perf_sysctl_u64("kern.annibale.ufs_native_errors", &err0);
	perf_sysctl_u64("kern.annibale.ufs_native_most_in_flight", &mif0);
	perf_sysctl_u64("kern.annibale.ufs_native_writes", &wr0);

	const char *tmp_path = "/private/var/tmp/waffle_perf_io.tmp";
	const size_t chunk_sz = 256u * 1024u;
	const size_t total_chunks = 64u; /* 16 MiB */
	const size_t total_bytes = chunk_sz * total_chunks;
	uint8_t *buf = (uint8_t *)malloc(chunk_sz);
	if (buf == NULL) {
		printf("waffle_probe: perf_storage oom\n");
		return 1;
	}
	for (size_t i = 0; i < chunk_sz; i++) {
		buf[i] = (uint8_t)((i * 131u + 17u) & 0xffu);
	}
	uint32_t expected_crc = perf_fnv1a32(buf, chunk_sz);

	unlink(tmp_path);
	int fd = open(tmp_path, O_CREAT | O_RDWR | O_TRUNC, 0600);
	if (fd < 0) {
		printf("waffle_probe: perf_storage open %s failed errno=%d(%s)\n", tmp_path, errno, strerror(errno));
		free(buf);
		return 1;
	}
	(void)fcntl(fd, F_NOCACHE, 1);

	/* 1. Sequential 16 MiB write + fsync */
	uint64_t t0 = perf_now_ns();
	ssize_t wrote_total = 0;
	for (size_t c = 0; c < total_chunks; c++) {
		ssize_t w = write(fd, buf, chunk_sz);
		if (w != (ssize_t)chunk_sz) {
			printf("waffle_probe: perf_storage write err=%d at chunk=%zu\n", errno, c);
			close(fd);
			unlink(tmp_path);
			free(buf);
			return 1;
		}
		wrote_total += w;
	}
	uint64_t t_wr = perf_now_ns();
	int fs_rc = fsync(fd);
	uint64_t t_fs = perf_now_ns();
	double wr_s = (double)(t_wr - t0) / 1e9;
	double fs_ms = (double)(t_fs - t_wr) / 1e6;
	double wr_mbs = wr_s > 1e-6 ? ((double)wrote_total / (1024.0 * 1024.0)) / wr_s : 0.0;

	/* 2. Sequential 16 MiB direct read + verify */
	memset(buf, 0, chunk_sz);
	lseek(fd, 0, SEEK_SET);
	uint64_t tr0 = perf_now_ns();
	ssize_t read_total = 0;
	int crc_bad = 0;
	for (size_t c = 0; c < total_chunks; c++) {
		ssize_t r = read(fd, buf, chunk_sz);
		if (r != (ssize_t)chunk_sz) {
			printf("waffle_probe: perf_storage read err=%d at chunk=%zu\n", errno, c);
			close(fd);
			unlink(tmp_path);
			free(buf);
			return 1;
		}
		if (c == 0 || c == total_chunks - 1) {
			if (perf_fnv1a32(buf, chunk_sz) != expected_crc) crc_bad++;
		}
		read_total += r;
	}
	uint64_t tr1 = perf_now_ns();
	double rd_s = (double)(tr1 - tr0) / 1e9;
	double rd_mbs = rd_s > 1e-6 ? ((double)read_total / (1024.0 * 1024.0)) / rd_s : 0.0;

	/* 3. Random 4 KiB direct pread (512 ops) */
	const size_t r4k_ops = 512u;
	double r4k_ms[512];
	uint8_t blk4k[4096];
	uint32_t rng = 0x51a7f321u;
	size_t max_4k = total_bytes / 4096u;
	uint64_t rr0 = perf_now_ns();
	for (size_t i = 0; i < r4k_ops; i++) {
		rng ^= rng << 13;
		rng ^= rng >> 17;
		rng ^= rng << 5;
		off_t off = (off_t)(rng % max_4k) * 4096;
		uint64_t op0 = perf_now_ns();
		ssize_t r = pread(fd, blk4k, sizeof(blk4k), off);
		uint64_t op1 = perf_now_ns();
		r4k_ms[i] = (double)(op1 - op0) / 1e6;
		if (r != (ssize_t)sizeof(blk4k)) {
			crc_bad++;
		}
	}
	uint64_t rr1 = perf_now_ns();
	double r4k_s = (double)(rr1 - rr0) / 1e9;
	double r4k_iops = r4k_s > 1e-6 ? (double)r4k_ops / r4k_s : 0.0;
	struct perf_bench_stats r4k_st;
	perf_compute_stats(r4k_ms, r4k_ops, &r4k_st);

	close(fd);
	unlink(tmp_path);
	free(buf);

	/* 4. APFS discarded-vnode fsync (exercises Phase 5A an_gone flush skip) vs live fsync */
	const char *gone_path = "/private/var/tmp/waffle_perf_gone.tmp";
	const size_t fs_iters = 48u;
	double gone_empty_ms[48], gone_data_ms[48], live_data_ms[48];
	uint8_t page4k[4096];
	memset(page4k, 0x5a, sizeof(page4k));

	for (size_t i = 0; i < fs_iters; i++) {
		/* A: zero-size unlinked vnode fsync (direct an_gone fast-path) */
		int gfd = open(gone_path, O_CREAT | O_RDWR | O_TRUNC, 0600);
		if (gfd >= 0) {
			unlink(gone_path);
			uint64_t s0 = perf_now_ns();
			(void)fsync(gfd);
			uint64_t s1 = perf_now_ns();
			gone_empty_ms[i] = (double)(s1 - s0) / 1e6;
			close(gfd);
		} else {
			gone_empty_ms[i] = 0.0;
		}
		/* B: written then unlinked vnode fsync */
		int dfd = open(gone_path, O_CREAT | O_RDWR | O_TRUNC, 0600);
		if (dfd >= 0) {
			(void)write(dfd, page4k, sizeof(page4k));
			unlink(gone_path);
			uint64_t s0 = perf_now_ns();
			(void)fsync(dfd);
			uint64_t s1 = perf_now_ns();
			gone_data_ms[i] = (double)(s1 - s0) / 1e6;
			close(dfd);
		} else {
			gone_data_ms[i] = 0.0;
		}
		/* C: live written vnode fsync (control) */
		int lfd = open(gone_path, O_CREAT | O_RDWR | O_TRUNC, 0600);
		if (lfd >= 0) {
			(void)write(lfd, page4k, sizeof(page4k));
			uint64_t s0 = perf_now_ns();
			(void)fsync(lfd);
			uint64_t s1 = perf_now_ns();
			live_data_ms[i] = (double)(s1 - s0) / 1e6;
			close(lfd);
			unlink(gone_path);
		} else {
			live_data_ms[i] = 0.0;
		}
	}
	struct perf_bench_stats st_ge, st_gd, st_ld;
	perf_compute_stats(gone_empty_ms, fs_iters, &st_ge);
	perf_compute_stats(gone_data_ms, fs_iters, &st_gd);
	perf_compute_stats(live_data_ms, fs_iters, &st_ld);

	uint64_t req1 = 0, err1 = 0, mif1 = 0, wr1 = 0;
	char bw_str[128], hib_str[128];
	perf_sysctl_u64("kern.annibale.ufs_native_requests", &req1);
	perf_sysctl_u64("kern.annibale.ufs_native_errors", &err1);
	perf_sysctl_u64("kern.annibale.ufs_native_most_in_flight", &mif1);
	perf_sysctl_u64("kern.annibale.ufs_native_writes", &wr1);
	perf_sysctl_str("kern.annibale.ufs_native_bandwidth", bw_str, sizeof(bw_str));
	perf_sysctl_str("kern.annibale.ufs_native_hibern8", hib_str, sizeof(hib_str));

	printf("waffle_probe: perf_storage seq_16m write_MBs=%.1f fsync_ms=%.2f(rc=%d) read_MBs=%.1f crc_bad=%d\n",
	    wr_mbs, fs_ms, fs_rc, rd_mbs, crc_bad);
	printf("waffle_probe: perf_storage rand4k_read ops=%zu iops=%.0f avg_us=%.0f p50_us=%.0f p99_us=%.0f max_us=%.0f\n",
	    r4k_ops, r4k_iops, r4k_st.avg_ms * 1000.0, r4k_st.p50_ms * 1000.0, r4k_st.p99_ms * 1000.0, r4k_st.max_ms * 1000.0);
	printf("waffle_probe: perf_storage apfs_fsync gone_empty_avg_us=%.0f(p99=%.0f) gone_data_avg_us=%.0f(p99=%.0f) live_avg_us=%.0f(p99=%.0f)\n",
	    st_ge.avg_ms * 1000.0, st_ge.p99_ms * 1000.0,
	    st_gd.avg_ms * 1000.0, st_gd.p99_ms * 1000.0,
	    st_ld.avg_ms * 1000.0, st_ld.p99_ms * 1000.0);
	printf("waffle_probe: perf_storage ufs_delta reqs=%llu writes=%llu errs=%llu(total=%llu) peak_qd=%llu bw=[%s] hib=[%s]\n",
	    (unsigned long long)(req1 - req0), (unsigned long long)(wr1 - wr0),
	    (unsigned long long)(err1 - err0), (unsigned long long)err1,
	    (unsigned long long)mif1, bw_str, hib_str);
	return (crc_bad == 0 && err1 == err0 && fs_rc == 0) ? 0 : 1;
}

/* =========================== Stage 2: CPU & Adaptive Scheduling =========================== */

static uint64_t
perf_cpu_kernel_work(uint32_t iters, uint32_t seed)
{
	double a = 1.000123 + (double)(seed & 0xffu) * 1e-4;
	double b = 0.999871;
	uint64_t acc = (uint64_t)seed * 0x9e3779b97f4a7c15ULL;
	for (uint32_t i = 0; i < iters; i++) {
		a = a * 1.0000003 + b * 0.9999997;
		b = b * 0.9999995 + 0.0000004 * a;
		if (a > 4.0) a *= 0.25;
		if (b < 0.25) b += 1.0;
		acc ^= (acc << 7) ^ (acc >> 9) ^ (uint64_t)(i * 2654435761u);
	}
	return acc ^ (uint64_t)(a * 1e6);
}

struct perf_mt_arg {
	uint32_t tid;
	uint64_t stop_ns;
	uint64_t ops_done;
	uint64_t sink;
};

static void *
perf_mt_worker(void *p)
{
	struct perf_mt_arg *arg = (struct perf_mt_arg *)p;
	uint64_t ops = 0, sink = arg->tid + 1u;
	const uint32_t batch = 40000u;
	while (perf_now_ns() < arg->stop_ns) {
		sink ^= perf_cpu_kernel_work(batch, (uint32_t)sink);
		ops += batch;
	}
	arg->ops_done = ops;
	arg->sink = sink;
	return NULL;
}

static int
cmd_perf_cpu(void)
{
	printf("waffle_probe: perf_cpu begin\n");
	uint32_t orig_prof = 0;
	bool has_prof = perf_sysctl_u32("kern.annibale.perf_profile", &orig_prof);
	uint64_t h0 = 0, ew0 = 0, el0 = 0, ts0 = 0;
	perf_sysctl_u64("kern.annibale.epss_hints_accepted", &h0);
	perf_sysctl_u64("kern.annibale.epss_early_wakes", &ew0);
	perf_sysctl_u64("kern.annibale.epss_early_lifts", &el0);
	perf_sysctl_u64("kern.annibale.epss_hint_thermal_skips", &ts0);

	const struct { uint32_t id; const char *name; } profiles[] = {
		{ 3u, "eco" },
		{ 1u, "daily" },
		{ 2u, "gaming" },
		{ 0u, "auto" },
	};
	volatile uint64_t global_sink = 0;

	for (size_t p = 0; p < sizeof(profiles) / sizeof(profiles[0]); p++) {
		if (has_prof) {
			(void)perf_sysctl_set_u32("kern.annibale.perf_profile", profiles[p].id);
		}
		usleep(450000); /* allow governor to settle on requested profile */

		/* A. 120 Hz UI burst simulation (40 bursts, 5ms inter-burst idle) */
		double burst_ms[40];
		for (size_t i = 0; i < 40; i++) {
			uint64_t b0 = perf_now_ns();
			global_sink ^= perf_cpu_kernel_work(220000u, (uint32_t)(i + p * 100u));
			uint64_t b1 = perf_now_ns();
			burst_ms[i] = (double)(b1 - b0) / 1e6;
			usleep(5000);
		}
		struct perf_bench_stats ui_st;
		perf_compute_stats(burst_ms, 40, &ui_st);

		/* B. Single-core peak compute burst (fixed 12M iters) */
		uint64_t st0 = perf_now_ns();
		global_sink ^= perf_cpu_kernel_work(12000000u, (uint32_t)(0x33u + p));
		uint64_t st1 = perf_now_ns();
		double st_ms = (double)(st1 - st0) / 1e6;
		double st_mops = st_ms > 1e-3 ? (12.0 / (st_ms / 1000.0)) : 0.0;

		/* C. 8-core sustained compute (1.6s) + poll perf_gaming */
		pthread_t th[8];
		struct perf_mt_arg args[8];
		uint64_t mt0 = perf_now_ns();
		uint64_t stop = mt0 + 1600000000ULL;
		for (uint32_t t = 0; t < 8; t++) {
			args[t].tid = t;
			args[t].stop_ns = stop;
			args[t].ops_done = 0;
			args[t].sink = 0;
			pthread_create(&th[t], NULL, perf_mt_worker, &args[t]);
		}
		int gaming_enter_ms = -1;
		uint32_t gaming_peak = 0;
		while (perf_now_ns() < stop) {
			uint32_t gm = 0;
			if (perf_sysctl_u32("kern.annibale.perf_gaming", &gm) && gm != 0) {
				gaming_peak = 1;
				if (gaming_enter_ms < 0) {
					gaming_enter_ms = (int)((perf_now_ns() - mt0) / 1000000ULL);
				}
			}
			usleep(100000);
		}
		uint64_t total_ops = 0;
		for (uint32_t t = 0; t < 8; t++) {
			pthread_join(th[t], NULL);
			total_ops += args[t].ops_done;
			global_sink ^= args[t].sink;
		}
		uint64_t mt1 = perf_now_ns();
		double mt_s = (double)(mt1 - mt0) / 1e9;
		double mt_mops = mt_s > 1e-6 ? ((double)total_ops / 1e6) / mt_s : 0.0;

		printf("waffle_probe: perf_cpu profile=%s(%u) ui_avg_ms=%.2f ui_p95_ms=%.2f ui_p99_ms=%.2f over8p3=%zu st_ms=%.1f st_Mops=%.1f mt8_Mops=%.1f gaming=%u enter_ms=%d\n",
		    profiles[p].name, profiles[p].id, ui_st.avg_ms, ui_st.p95_ms, ui_st.p99_ms,
		    ui_st.over_8p3ms, st_ms, st_mops, mt_mops, gaming_peak, gaming_enter_ms);
	}

	/* In Auto mode (just finished), verify Gaming -> Daily idle cooldown within ~4.5s */
	uint64_t cd0 = perf_now_ns();
	uint32_t gm_start = 0, gm_end = 0;
	perf_sysctl_u32("kern.annibale.perf_gaming", &gm_start);
	int exit_ms = -1;
	for (int i = 0; i < 24; i++) {
		usleep(200000);
		if (perf_sysctl_u32("kern.annibale.perf_gaming", &gm_end) && gm_end == 0) {
			exit_ms = (int)((perf_now_ns() - cd0) / 1000000ULL);
			break;
		}
	}

	if (has_prof) {
		(void)perf_sysctl_set_u32("kern.annibale.perf_profile", orig_prof);
	}
	uint64_t h1 = 0, ew1 = 0, el1 = 0, ts1 = 0;
	perf_sysctl_u64("kern.annibale.epss_hints_accepted", &h1);
	perf_sysctl_u64("kern.annibale.epss_early_wakes", &ew1);
	perf_sysctl_u64("kern.annibale.epss_early_lifts", &el1);
	perf_sysctl_u64("kern.annibale.epss_hint_thermal_skips", &ts1);

	printf("waffle_probe: perf_cpu cooldown gm_start=%u gm_end=%u exit_ms=%d restored_profile=%u\n",
	    gm_start, gm_end, exit_ms, orig_prof);
	printf("waffle_probe: perf_cpu epss_totals hints=%llu(+%llu) early_wakes=%llu(+%llu) early_lifts=%llu(+%llu) thermal_skips=%llu(+%llu) sink=0x%llx\n",
	    (unsigned long long)h1, (unsigned long long)(h1 - h0),
	    (unsigned long long)ew1, (unsigned long long)(ew1 - ew0),
	    (unsigned long long)el1, (unsigned long long)(el1 - el0),
	    (unsigned long long)ts1, (unsigned long long)(ts1 - ts0),
	    (unsigned long long)global_sink);
	return 0;
}

/* =========================== Stage 3: Adreno 750 3D Gaming GPU =========================== */

/* AnnibaleMetal's rw_print() and Freedreno log verbosely to stdout/stderr, which can
 * overflow the annsh mailbox cap. Duplicate stdout before silencing fd 1/2 so only our
 * compact structured benchmark lines reach the mailbox. */
static FILE *g_perf_gpu_fp = NULL;
#define PERF_GPU_LOG(...) fprintf(g_perf_gpu_fp ? g_perf_gpu_fp : stdout, __VA_ARGS__)

#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wdeprecated-declarations"

static GLuint
perf_gl_compile(GLenum type, const char *src)
{
	GLuint sh = glCreateShader(type);
	if (!sh) return 0;
	glShaderSource(sh, 1, &src, NULL);
	glCompileShader(sh);
	GLint ok = 0;
	glGetShaderiv(sh, GL_COMPILE_STATUS, &ok);
	if (!ok) {
		char log[256] = { 0 };
		glGetShaderInfoLog(sh, sizeof(log) - 1, NULL, log);
		PERF_GPU_LOG("waffle_probe: perf_gpu gl_shader_err type=0x%x msg=%s\n", (unsigned)type, log);
		glDeleteShader(sh);
		return 0;
	}
	return sh;
}

static int
perf_run_gles3_3d(int *out_gaming_enter_ms)
{
	*out_gaming_enter_ms = -1;
	EAGLContext *ctx = [[EAGLContext alloc] initWithAPI:kEAGLRenderingAPIOpenGLES3];
	if (!ctx || ![EAGLContext setCurrentContext:ctx]) {
		PERF_GPU_LOG("waffle_probe: perf_gpu gles3_init_fail ctx=%s\n", ctx ? "present" : "nil");
		return 1;
	}
	const char *vendor = (const char *)glGetString(GL_VENDOR);
	const char *renderer = (const char *)glGetString(GL_RENDERER);
	const char *version = (const char *)glGetString(GL_VERSION);
	PERF_GPU_LOG("waffle_probe: perf_gpu gles3 vendor=[%s] renderer=[%s] version=[%s]\n",
	    vendor ? vendor : "null", renderer ? renderer : "null", version ? version : "null");

	const GLsizei W = 1080, H = 1920;
	GLuint fbo = 0, color_tex = 0, depth_rb = 0;
	glGenFramebuffers(1, &fbo);
	glBindFramebuffer(GL_FRAMEBUFFER, fbo);

	glGenTextures(1, &color_tex);
	glBindTexture(GL_TEXTURE_2D, color_tex);
	glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, W, H, 0, GL_RGBA, GL_UNSIGNED_BYTE, NULL);
	glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
	glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
	glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, color_tex, 0);

	glGenRenderbuffers(1, &depth_rb);
	glBindRenderbuffer(GL_RENDERBUFFER, depth_rb);
	glRenderbufferStorage(GL_RENDERBUFFER, GL_DEPTH_COMPONENT24, W, H);
	glFramebufferRenderbuffer(GL_FRAMEBUFFER, GL_DEPTH_ATTACHMENT, GL_RENDERBUFFER, depth_rb);

	GLenum fb_status = glCheckFramebufferStatus(GL_FRAMEBUFFER);
	if (fb_status != GL_FRAMEBUFFER_COMPLETE) {
		PERF_GPU_LOG("waffle_probe: perf_gpu gles3_fbo_incomplete status=0x%x\n", (unsigned)fb_status);
		[EAGLContext setCurrentContext:nil];
		return 1;
	}

	/* Heavy 3D procedural PBR + volumetric lighting shader to saturate Adreno 750 ALU & memory */
	static const char *vs_src =
		"#version 300 es\n"
		"precision highp float;\n"
		"layout(location=0) in vec3 aPos;\n"
		"uniform float uTime;\n"
		"uniform float uLayer;\n"
		"out vec2 vUv;\n"
		"out vec3 vNormal;\n"
		"void main() {\n"
		"  float ang = uTime * 0.7 + uLayer * 0.4;\n"
		"  float c = cos(ang), s = sin(ang);\n"
		"  vec2 rot = vec2(aPos.x * c - aPos.y * s, aPos.x * s + aPos.y * c);\n"
		"  vUv = aPos.xy * 0.5 + 0.5;\n"
		"  vNormal = normalize(vec3(rot, 0.8 + 0.2 * sin(uTime + aPos.z)));\n"
		"  gl_Position = vec4(aPos.xy, aPos.z * 0.5 + uLayer * 0.05, 1.0);\n"
		"}\n";

	static const char *fs_src =
		"#version 300 es\n"
		"precision highp float;\n"
		"uniform float uTime;\n"
		"in vec2 vUv;\n"
		"in vec3 vNormal;\n"
		"out vec4 oColor;\n"
		"void main() {\n"
		"  vec2 p = (vUv - 0.5) * 3.0;\n"
		"  vec3 col = vec3(0.0);\n"
		"  vec3 n = normalize(vNormal);\n"
		"  float t = uTime;\n"
		"  for (int i = 0; i < 20; i++) {\n"
		"    float fi = float(i) * 0.37;\n"
		"    vec2 q = p + vec2(sin(t + fi + p.y * 2.1), cos(t * 0.8 - fi + p.x * 2.3)) * 0.35;\n"
		"    float d = length(q) + 0.08;\n"
		"    vec3 ldir = normalize(vec3(sin(fi + t), cos(fi * 1.3 - t), 0.7));\n"
		"    float diff = max(dot(n, ldir), 0.0);\n"
		"    vec3 h = normalize(ldir + vec3(0.0, 0.0, 1.0));\n"
		"    float spec = pow(max(dot(n, h), 0.0), 16.0);\n"
		"    col += (vec3(0.25 + 0.2 * sin(fi), 0.22 + 0.2 * cos(fi * 1.7), 0.35) * diff + vec3(spec * 0.6)) / (1.0 + d * d * 2.2);\n"
		"    p = vec2(p.x * 0.96 - p.y * 0.28, p.x * 0.28 + p.y * 0.96) * 1.03;\n"
		"  }\n"
		"  oColor = vec4(clamp(col * 0.25, 0.02, 0.98), 0.85);\n"
		"}\n";

	GLuint vs = perf_gl_compile(GL_VERTEX_SHADER, vs_src);
	GLuint fs = perf_gl_compile(GL_FRAGMENT_SHADER, fs_src);
	if (!vs || !fs) {
		[EAGLContext setCurrentContext:nil];
		return 1;
	}
	GLuint prog = glCreateProgram();
	glAttachShader(prog, vs);
	glAttachShader(prog, fs);
	glLinkProgram(prog);
	GLint linked = 0;
	glGetProgramiv(prog, GL_LINK_STATUS, &linked);
	if (!linked) {
		char log[256] = { 0 };
		glGetProgramInfoLog(prog, sizeof(log) - 1, NULL, log);
		PERF_GPU_LOG("waffle_probe: perf_gpu gles3_link_err msg=%s\n", log);
		[EAGLContext setCurrentContext:nil];
		return 1;
	}
	glDeleteShader(vs);
	glDeleteShader(fs);

	/* 32x32 tessellated quad grid = 2048 triangles * 4 blended depth layers = 8192 tris/frame */
	const int G = 32;
	const int verts_per_layer = G * G * 6;
	float *vdata = (float *)malloc((size_t)verts_per_layer * 3u * sizeof(float));
	if (!vdata) {
		[EAGLContext setCurrentContext:nil];
		return 1;
	}
	int vi = 0;
	for (int gy = 0; gy < G; gy++) {
		for (int gx = 0; gx < G; gx++) {
			float x0 = -1.0f + 2.0f * (float)gx / (float)G;
			float x1 = -1.0f + 2.0f * (float)(gx + 1) / (float)G;
			float y0 = -1.0f + 2.0f * (float)gy / (float)G;
			float y1 = -1.0f + 2.0f * (float)(gy + 1) / (float)G;
			float z = 0.05f * sinf((float)(gx + gy) * 0.3f);
			float tri[18] = {
				x0, y0, z,  x1, y0, z,  x1, y1, z,
				x0, y0, z,  x1, y1, z,  x0, y1, z,
			};
			memcpy(&vdata[vi], tri, sizeof(tri));
			vi += 18;
		}
	}

	GLuint vao = 0, vbo = 0;
	glGenVertexArrays(1, &vao);
	glBindVertexArray(vao);
	glGenBuffers(1, &vbo);
	glBindBuffer(GL_ARRAY_BUFFER, vbo);
	glBufferData(GL_ARRAY_BUFFER, (GLsizeiptr)((size_t)verts_per_layer * 3u * sizeof(float)), vdata, GL_STATIC_DRAW);
	glEnableVertexAttribArray(0);
	glVertexAttribPointer(0, 3, GL_FLOAT, GL_FALSE, 3 * (GLsizei)sizeof(float), (const void *)0);
	free(vdata);

	glViewport(0, 0, W, H);
	glEnable(GL_DEPTH_TEST);
	glDepthFunc(GL_LEQUAL);
	glEnable(GL_BLEND);
	glBlendFunc(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA);
	glUseProgram(prog);
	GLint loc_time = glGetUniformLocation(prog, "uTime");
	GLint loc_layer = glGetUniformLocation(prog, "uLayer");

	/* 3-frame warmup (shader compile + cache populate) */
	for (int w = 0; w < 3; w++) {
		glClearColor(0.05f, 0.07f, 0.10f, 1.0f);
		glClear(GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT);
		glUniform1f(loc_time, 0.1f * (float)w);
		for (int layer = 0; layer < 4; layer++) {
			glUniform1f(loc_layer, (float)layer);
			glDrawArrays(GL_TRIANGLES, 0, verts_per_layer);
		}
		glFinish();
	}

	/* Sustained 6.0-second 3D gaming loop */
	const size_t max_frames = 1024u;
	double frame_ms[1024];
	size_t nframes = 0;
	uint32_t crc_first = 0, crc_last = 0;
	int nonzero_pixels = 0;
	uint8_t patch[16 * 16 * 4];
	GLenum first_err = GL_NO_ERROR;

	uint64_t t_run0 = perf_now_ns();
	uint64_t t_stop = t_run0 + 6000000000ULL;

	while (nframes < max_frames && perf_now_ns() < t_stop) {
		uint64_t f0 = perf_now_ns();
		glClearColor(0.05f, 0.07f, 0.10f, 1.0f);
		glClear(GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT);
		glUniform1f(loc_time, 0.04f * (float)nframes);
		for (int layer = 0; layer < 4; layer++) {
			glUniform1f(loc_layer, (float)layer);
			glDrawArrays(GL_TRIANGLES, 0, verts_per_layer);
		}
		glFinish();
		uint64_t f1 = perf_now_ns();
		frame_ms[nframes] = (double)(f1 - f0) / 1e6;

		if (nframes == 0) {
			glReadPixels(W / 2 - 8, H / 2 - 8, 16, 16, GL_RGBA, GL_UNSIGNED_BYTE, patch);
			crc_first = perf_fnv1a32(patch, sizeof(patch));
			for (size_t k = 0; k < sizeof(patch); k += 4) {
				if (patch[k] > 5 || patch[k + 1] > 5 || patch[k + 2] > 5) nonzero_pixels++;
			}
		}
		if (*out_gaming_enter_ms < 0) {
			uint32_t gm = 0;
			if (perf_sysctl_u32("kern.annibale.perf_gaming", &gm) && gm != 0) {
				*out_gaming_enter_ms = (int)((f1 - t_run0) / 1000000ULL);
			}
		}
		GLenum e = glGetError();
		if (e != GL_NO_ERROR && first_err == GL_NO_ERROR) first_err = e;
		nframes++;
	}

	glReadPixels(W / 2 - 8, H / 2 - 8, 16, 16, GL_RGBA, GL_UNSIGNED_BYTE, patch);
	crc_last = perf_fnv1a32(patch, sizeof(patch));

	struct perf_bench_stats st;
	perf_compute_stats(frame_ms, nframes, &st);

	glDeleteBuffers(1, &vbo);
	glDeleteVertexArrays(1, &vao);
	glDeleteProgram(prog);
	glDeleteRenderbuffers(1, &depth_rb);
	glDeleteTextures(1, &color_tex);
	glDeleteFramebuffers(1, &fbo);
	[EAGLContext setCurrentContext:nil];

	PERF_GPU_LOG("waffle_probe: perf_gpu gles3_1080p frames=%zu avg_fps=%.1f low1_fps=%.1f avg_ms=%.2f p50_ms=%.2f p95_ms=%.2f p99_ms=%.2f max_ms=%.2f\n",
	    nframes, st.avg_fps, st.low1_fps, st.avg_ms, st.p50_ms, st.p95_ms, st.p99_ms, st.max_ms);
	PERF_GPU_LOG("waffle_probe: perf_gpu gles3_verify gl_err=0x%x nonzero_px=%d/256 crc0=0x%08x crcN=0x%08x animated=%d gaming_enter_ms=%d\n",
	    (unsigned)first_err, nonzero_pixels, crc_first, crc_last,
	    (crc_first != crc_last) ? 1 : 0, *out_gaming_enter_ms);
	return (first_err == GL_NO_ERROR && nframes >= 10 && nonzero_pixels > 0) ? 0 : 1;
}

#pragma clang diagnostic pop

static int
perf_run_metal_ci(int *out_gaming_enter_ms)
{
	id<MTLDevice> dev = MTLCreateSystemDefaultDevice();
	if (!dev) {
		PERF_GPU_LOG("waffle_probe: perf_gpu metal_device=nil\n");
		return 1;
	}
	const char *backend = "unknown";
	void *air = dlopen("/annibale/lib/libannibaleair.dylib", RTLD_NOW | RTLD_NOLOAD);
	if (air && [dev respondsToSelector:sel_registerName("mesaDevice")]) {
		const char *(*dev_name_fn)(void *) = (const char *(*)(void *))dlsym(air, "rwa_device_name");
		void *mdev = ((void *(*)(id, SEL))objc_msgSend)(dev, sel_registerName("mesaDevice"));
		if (dev_name_fn && mdev) {
			const char *n = dev_name_fn(mdev);
			if (n) backend = n;
		}
	}
	PERF_GPU_LOG("waffle_probe: perf_gpu metal name=[%s] backend=[%s]\n",
	    dev.name ? dev.name.UTF8String : "null", backend);

	id<MTLCommandQueue> q = [dev newCommandQueue];
	if (!q) {
		PERF_GPU_LOG("waffle_probe: perf_gpu metal_queue=nil\n");
		return 1;
	}

	/* 1. Metal Blit VRAM copy bandwidth: 16 MiB x 32 */
	const NSUInteger copy_sz = 16u * 1024u * 1024u;
	id<MTLBuffer> src = [dev newBufferWithLength:copy_sz options:MTLResourceStorageModeShared];
	id<MTLBuffer> dst = [dev newBufferWithLength:copy_sz options:MTLResourceStorageModeShared];
	int blit_errs = 0;
	double blit_gbs = 0.0;
	if (src && dst) {
		memset(src.contents, 0x3c, copy_sz);
		memset(dst.contents, 0x00, copy_sz);
		uint64_t b0 = perf_now_ns();
		const int reps = 32;
		for (int i = 0; i < reps; i++) {
			@autoreleasepool {
				id<MTLCommandBuffer> cb = [q commandBuffer];
				id<MTLBlitCommandEncoder> bl = [cb blitCommandEncoder];
				[bl copyFromBuffer:src sourceOffset:0 toBuffer:dst destinationOffset:0 size:copy_sz];
				[bl endEncoding];
				[cb commit];
				[cb waitUntilCompleted];
				if (cb.status != MTLCommandBufferStatusCompleted) blit_errs++;
			}
		}
		uint64_t b1 = perf_now_ns();
		double bs = (double)(b1 - b0) / 1e9;
		/* Read+Write effective bandwidth = 2 * copy_sz * reps */
		blit_gbs = bs > 1e-6 ? ((double)copy_sz * 2.0 * (double)reps / 1e9) / bs : 0.0;
		const uint8_t *check = (const uint8_t *)dst.contents;
		if (check[0] != 0x3c || check[copy_sz - 1] != 0x3c) blit_errs++;
	} else {
		blit_errs++;
	}
	PERF_GPU_LOG("waffle_probe: perf_gpu metal_blit_16m reps=32 rw_GBs=%.2f errs=%d\n", blit_gbs, blit_errs);

	/* 2. CoreImage Metal multi-pass 1440x2560 GPU render (2.5s) */
	const NSUInteger CW = 1440, CH = 2560;
	MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm
	                                                                              width:CW height:CH mipmapped:NO];
	td.usage = MTLTextureUsageShaderRead | MTLTextureUsageShaderWrite | MTLTextureUsageRenderTarget;
	td.storageMode = MTLStorageModeShared;
	id<MTLTexture> tex = [dev newTextureWithDescriptor:td];
	CIContext *cictx = [CIContext contextWithMTLDevice:dev options:@{ kCIContextWorkingColorSpace: [NSNull null] }];
	CGColorSpaceRef cs = CGColorSpaceCreateDeviceRGB();
	double ci_ms[512];
	size_t ci_n = 0;
	int ci_errs = 0;
	uint64_t c0 = perf_now_ns();
	uint64_t c_stop = c0 + 2500000000ULL;

	if (tex && cictx && cs) {
		CIFilter *chk = [CIFilter filterWithName:@"CICheckerboardGenerator"];
		[chk setValue:[CIVector vectorWithX:0 Y:0] forKey:@"inputCenter"];
		[chk setValue:@40.0 forKey:@"inputWidth"];
		CIImage *base = [chk.outputImage imageByCroppingToRect:CGRectMake(0, 0, CW, CH)];
		while (ci_n < 512 && perf_now_ns() < c_stop) {
			@autoreleasepool {
				uint64_t f0 = perf_now_ns();
				CIImage *img = [base imageByApplyingGaussianBlurWithSigma:6.0 + (double)(ci_n % 5)];
				id<MTLCommandBuffer> cb = [q commandBuffer];
				[cictx render:img toMTLTexture:tex commandBuffer:cb bounds:CGRectMake(0, 0, CW, CH) colorSpace:cs];
				[cb commit];
				[cb waitUntilCompleted];
				uint64_t f1 = perf_now_ns();
				ci_ms[ci_n] = (double)(f1 - f0) / 1e6;
				if (cb.status != MTLCommandBufferStatusCompleted) ci_errs++;
				if (*out_gaming_enter_ms < 0) {
					uint32_t gm = 0;
					if (perf_sysctl_u32("kern.annibale.perf_gaming", &gm) && gm != 0) {
						*out_gaming_enter_ms = (int)((f1 - c0) / 1000000ULL);
					}
				}
				ci_n++;
			}
		}
	} else {
		ci_errs++;
	}
	if (cs) CGColorSpaceRelease(cs);

	struct perf_bench_stats ci_st;
	perf_compute_stats(ci_ms, ci_n, &ci_st);
	double mpix_s = ci_st.avg_fps * (double)(CW * CH) / 1e6;
	PERF_GPU_LOG("waffle_probe: perf_gpu metal_ci_1440p frames=%zu avg_fps=%.1f low1_fps=%.1f avg_ms=%.2f p99_ms=%.2f mpix_s=%.1f errs=%d\n",
	    ci_n, ci_st.avg_fps, ci_st.low1_fps, ci_st.avg_ms, ci_st.p99_ms, mpix_s, ci_errs);
	return (blit_errs == 0 && ci_errs == 0 && ci_n >= 3) ? 0 : 1;
}

static int
cmd_perf_gpu(void)
{
	int saved_out = dup(STDOUT_FILENO);
	int saved_err = dup(STDERR_FILENO);
	int devnull = open("/dev/null", O_WRONLY);
	if (saved_out >= 0 && devnull >= 0) {
		g_perf_gpu_fp = fdopen(saved_out, "w");
		if (g_perf_gpu_fp) setvbuf(g_perf_gpu_fp, NULL, _IONBF, 0);
		(void)dup2(devnull, STDOUT_FILENO);
		(void)dup2(devnull, STDERR_FILENO);
	}
	if (devnull >= 0) close(devnull);

	PERF_GPU_LOG("waffle_probe: perf_gpu begin\n");
	uint32_t orig_prof = 0;
	bool has_prof = perf_sysctl_u32("kern.annibale.perf_profile", &orig_prof);
	if (has_prof && orig_prof != 0) {
		(void)perf_sysctl_set_u32("kern.annibale.perf_profile", 0u);
	}
	uint32_t rests0 = 0, hurries0 = 0, gm0 = 0;
	perf_sysctl_u32("kern.annibale.gpu_rests", &rests0);
	perf_sysctl_u32("kern.annibale.gpu_hurries", &hurries0);
	perf_sysctl_u32("kern.annibale.perf_gaming", &gm0);

	int gles_enter_ms = -1, mtl_enter_ms = -1;
	int rc_gles = perf_run_gles3_3d(&gles_enter_ms);
	int rc_mtl = perf_run_metal_ci(&mtl_enter_ms);

	uint32_t gm_peak = 0, rests_mid = 0;
	perf_sysctl_u32("kern.annibale.perf_gaming", &gm_peak);
	perf_sysctl_u32("kern.annibale.gpu_rests", &rests_mid);

	/* 4.5s idle cooldown: verify Gaming -> Daily auto-exit (~3.0s) and GPU bus-rest (500ms) */
	uint64_t cd0 = perf_now_ns();
	int exit_ms = -1;
	uint32_t gm_end = gm_peak;
	for (int i = 0; i < 20; i++) {
		usleep(250000);
		if (perf_sysctl_u32("kern.annibale.perf_gaming", &gm_end) && gm_end == 0 && exit_ms < 0) {
			exit_ms = (int)((perf_now_ns() - cd0) / 1000000ULL);
		}
	}

	uint32_t rests1 = 0, hurries1 = 0;
	char fault_str[128];
	perf_sysctl_u32("kern.annibale.gpu_rests", &rests1);
	perf_sysctl_u32("kern.annibale.gpu_hurries", &hurries1);
	perf_sysctl_str("kern.annibale.gpu_fault", fault_str, sizeof(fault_str));
	if (has_prof && orig_prof != 0) {
		(void)perf_sysctl_set_u32("kern.annibale.perf_profile", orig_prof);
	}

	PERF_GPU_LOG("waffle_probe: perf_gpu summary gm0=%u gm_peak=%u gm_end=%u gles_enter_ms=%d mtl_enter_ms=%d exit_ms=%d rests=%u->%u->%u hurries=+%u fault=[%s]\n",
	    gm0, gm_peak, gm_end, gles_enter_ms, mtl_enter_ms, exit_ms,
	    rests0, rests_mid, rests1, hurries1 - hurries0,
	    fault_str[0] ? fault_str : "none");

	if (g_perf_gpu_fp) {
		fflush(g_perf_gpu_fp);
		(void)dup2(fileno(g_perf_gpu_fp), STDOUT_FILENO);
		fclose(g_perf_gpu_fp);
		g_perf_gpu_fp = NULL;
	} else if (saved_out >= 0) {
		(void)dup2(saved_out, STDOUT_FILENO);
		close(saved_out);
	}
	if (saved_err >= 0) {
		(void)dup2(saved_err, STDERR_FILENO);
		close(saved_err);
	}
	return (rc_gles == 0 && rc_mtl == 0 && fault_str[0] == '\0') ? 0 : 1;
}

/* ---- Phase 5B: Automated Wireless (Wi-Fi MHI/Apple80211/AWDL + Bluetooth HCI/Skywalk) ---- */

#define WAFFLE_SIOCSA80211 0x802869c8UL
#define WAFFLE_SIOCGA80211 0xc02869c9UL

struct waffle_apple80211req {
	char     req_if_name[16];
	int32_t  req_type;
	int32_t  req_val;
	uint32_t req_len;
	uint64_t req_data __attribute__((aligned(8)));
};

_Static_assert(sizeof(struct waffle_apple80211req) == 40, "apple80211req ABI");

static int
perf_a80211_ioctl(int fd, const char *ifname, bool is_set, int32_t type, int32_t *val, void *buf, uint32_t len)
{
	struct waffle_apple80211req req;
	memset(&req, 0, sizeof(req));
	strlcpy(req.req_if_name, ifname, sizeof(req.req_if_name));
	req.req_type = type;
	req.req_val = val ? *val : 0;
	req.req_len = len;
	req.req_data = (uint64_t)(uintptr_t)buf;
	int rc = ioctl(fd, is_set ? WAFFLE_SIOCSA80211 : WAFFLE_SIOCGA80211, &req);
	if (rc == 0 && val) *val = req.req_val;
	return rc == 0 ? 0 : errno;
}

static int
cmd_perf_wireless(void)
{
	setvbuf(stdout, NULL, _IOLBF, 0);
	printf("waffle_probe: perf_wireless begin\n");
	int fails = 0;

	/* 1. Snapshot kernel Wi-Fi, GIC LPI & BT sysctls (zero PII) */
	char wifi_card0[256] = "", wifi_rings0[384] = "", gic_lpi[256] = "", btstat[1024] = "";
	uint32_t card_sleep0 = 0, powersave = 0, bt_ready = 0, bt_ended = 0;
	bool has_card_sleep = perf_sysctl_u32("kern.annibale.wifi_card_sleep", &card_sleep0);
	bool has_ps = perf_sysctl_u32("kern.annibale.wifi_powersave", &powersave);
	bool has_bt_ready = perf_sysctl_u32("kern.annibale.bt_ready", &bt_ready);
	bool has_bt_ended = perf_sysctl_u32("kern.annibale.bt_ended", &bt_ended);
	perf_sysctl_str("kern.annibale.wifi_card", wifi_card0, sizeof(wifi_card0));
	perf_sysctl_str("kern.annibale.wifi_rings", wifi_rings0, sizeof(wifi_rings0));
	perf_sysctl_str("kern.annibale.gic_lpi", gic_lpi, sizeof(gic_lpi));
	perf_sysctl_str("kern.annibale.btstat", btstat, sizeof(btstat));

	printf("waffle_probe: perf_wireless wifi_card_before=[%s] card_sleep=%u(ok=%d) powersave=%u(ok=%d)\n",
	    wifi_card0, card_sleep0, (int)has_card_sleep, powersave, (int)has_ps);
	printf("waffle_probe: perf_wireless wifi_rings_before=[%s] gic_lpi=[%s]\n", wifi_rings0, gic_lpi);
	printf("waffle_probe: perf_wireless bt ready=%u(ok=%d) ended=%u(ok=%d) btstat=[%s]\n",
	    bt_ready, (int)has_bt_ready, bt_ended, (int)has_bt_ended, btstat);

	if (!wifi_card0[0] || strstr(wifi_card0, "failed=0") == NULL || strstr(wifi_card0, "faults=0") == NULL) {
		printf("waffle_probe: perf_wireless FAIL wifi_card fault/missing\n");
		fails++;
	}
	if (!has_bt_ready || bt_ready != 1u || !has_bt_ended || bt_ended != 0u) {
		printf("waffle_probe: perf_wireless FAIL bt_ready=%u bt_ended=%u\n", bt_ready, bt_ended);
		fails++;
	}
	if (!btstat[0] || strstr(btstat, "baud_host=3000000") == NULL ||
	    strstr(btstat, "bad_h4=0") == NULL || strstr(btstat, "rx_attach_fail=0") == NULL ||
	    strstr(btstat, "tx_bad_packets=0") == NULL || strstr(btstat, "le_mask_edits=") == NULL ||
	    strstr(btstat, "sco_rewrites=") == NULL) {
		printf("waffle_probe: perf_wireless FAIL btstat contract mismatch\n");
		fails++;
	}

	/* 2. Apple80211 en0 & awdl0 socket IOCTL contract verification */
	int fd = socket(AF_INET, SOCK_DGRAM, 0);
	if (fd < 0) {
		printf("waffle_probe: perf_wireless FAIL socket errno=%d\n", errno);
		return 1;
	}

	/* 2a. en0 CARD_CAPABILITIES (12): TKIP(1), SCAN_MULTIPLE(22), AWDL(32), PMF(52), WPA3-SAE(75) */
	uint8_t caps[21] = { 0 };
	int rc_caps = perf_a80211_ioctl(fd, "en0", false, 12, NULL, caps, sizeof(caps));
	int cap_tkip = (caps[1 / 8] >> (1 % 8)) & 1;
	int cap_smul = (caps[22 / 8] >> (22 % 8)) & 1;
	int cap_awdl = (caps[32 / 8] >> (32 % 8)) & 1;
	int cap_pmf  = (caps[52 / 8] >> (52 % 8)) & 1;
	int cap_sae  = (caps[75 / 8] >> (75 % 8)) & 1;
	printf("waffle_probe: perf_wireless en0_caps rc=%d tkip=%d scan_mult=%d awdl=%d pmf=%d sae=%d\n",
	    rc_caps, cap_tkip, cap_smul, cap_awdl, cap_pmf, cap_sae);
	if (rc_caps != 0 || !cap_tkip || !cap_smul || !cap_awdl || !cap_pmf || !cap_sae) fails++;

	/* 2b. en0 HW_SUPPORTED_CHANNELS (254) & CHANNELS_INFO (207): 2.4/5 GHz only, 0 x 6 GHz */
	uint8_t *ch_buf = (uint8_t *)calloc(1, 4824);
	uint8_t *ci_buf = (uint8_t *)calloc(1, 10016);
	uint32_t hw_ver = 0, hw_cnt = 0, ch_2g = 0, ch_5g = 0, ch_6g = 0;
	uint16_t ci_cnt = 0;
	int rc_254 = ch_buf ? perf_a80211_ioctl(fd, "en0", false, 254, NULL, ch_buf, 4824) : ENOMEM;
	int rc_207 = ci_buf ? perf_a80211_ioctl(fd, "en0", false, 207, NULL, ci_buf, 10016) : ENOMEM;
	if (rc_254 == 0 && ch_buf) {
		memcpy(&hw_ver, ch_buf + 0, 4);
		memcpy(&hw_cnt, ch_buf + 4, 4);
		for (uint32_t i = 0; i < hw_cnt && i < 401; i++) {
			uint32_t cnum = 0, cflags = 0;
			memcpy(&cnum,   ch_buf + 8 + i * 12 + 4, 4);
			memcpy(&cflags, ch_buf + 8 + i * 12 + 8, 4);
			if (cflags & 0x2000u) ch_6g++;
			else if (cflags & 0x8u) ch_2g++;
			else if (cflags & 0x10u) ch_5g++;
		}
	}
	if (rc_207 == 0 && ci_buf) {
		memcpy(&ci_cnt, ci_buf + 12, 2);
	}
	free(ch_buf);
	free(ci_buf);
	printf("waffle_probe: perf_wireless en0_channels rc254=%d rc207=%d ver=%u hw_cnt=%u ci_cnt=%u ch2g=%u ch5g=%u ch6g=%u\n",
	    rc_254, rc_207, hw_ver, hw_cnt, (unsigned)ci_cnt, ch_2g, ch_5g, ch_6g);
	if (rc_254 != 0 || rc_207 != 0 || hw_ver != 1u || hw_cnt == 0u || hw_cnt != ci_cnt || ch_2g == 0u || ch_5g == 0u || ch_6g != 0u) {
		fails++;
	}

	/* 2c. en0 STATE (13), POWER (19), live 2-ch scan (10), SCANCACHE_CLEAR (90), and power-off cancel */
	int32_t st_val = -1;
	uint32_t st_words[2] = { 0, 0 };
	uint32_t pwr[6] = { 0 };
	int rc_st = perf_a80211_ioctl(fd, "en0", false, 13, &st_val, st_words, sizeof(st_words));
	int rc_pw = perf_a80211_ioctl(fd, "en0", false, 19, NULL, pwr, sizeof(pwr));
	uint32_t orig_power = pwr[2];
	uint32_t cur_power = orig_power;
	int rc_pw_on = 0;
	if (rc_pw == 0 && orig_power == 0u) {
		uint32_t set_on[6] = { 1u, 1u, 1u, 0u, 0u, 0u };
		rc_pw_on = perf_a80211_ioctl(fd, "en0", true, 19, NULL, set_on, sizeof(set_on));
		/* Suppress automatic standing-network rejoin so our 2-ch scan runs immediately without altering standing. */
		(void)perf_a80211_ioctl(fd, "en0", true, 22, NULL, NULL, 0);
		usleep(450000);
		memset(pwr, 0, sizeof(pwr));
		rc_pw = perf_a80211_ioctl(fd, "en0", false, 19, NULL, pwr, sizeof(pwr));
		cur_power = pwr[2];
	}
	printf("waffle_probe: perf_wireless en0_state rc13=%d state=%u rc19=%d orig_power=%u set_on_rc=%d power=%u\n",
	    rc_st, st_words[1], rc_pw, orig_power, rc_pw_on, cur_power);
	if (rc_st != 0 || rc_pw != 0 || rc_pw_on != 0 || cur_power != 1u) fails++;

	/* Live 2-channel active scan (ch 1 + ch 36) -> count results (zero PII) -> SCANCACHE_CLEAR (90) */
	uint8_t *scan_req = (uint8_t *)calloc(1, 5456);
	uint8_t *scan_res = (uint8_t *)calloc(1, 1164);
	int rc_scan = ENOMEM, rc_clear = ENOMEM, rc_post_clear = 0;
	int scan_wait_ms = 0, heard_cnt = 0;
	int rc_cancel_scan = 0, rc_pw_restore = 0;
	uint32_t restored_power = cur_power;
	if (scan_req && scan_res && cur_power == 1u) {
		uint32_t v1 = 1u, stype = 1u, ccnt = 2u;
		uint16_t dwell = 60u;
		uint32_t ch1[3]  = { 1u, 1u,  0x02u | 0x08u | 0x80u }; /* 2412 MHz 20MHz 2GHz ACTIVE */
		uint32_t ch36[3] = { 1u, 36u, 0x02u | 0x10u | 0x80u }; /* 5180 MHz 20MHz 5GHz ACTIVE */
		memcpy(scan_req + 0x00, &v1, 4);
		memcpy(scan_req + 0x34, &stype, 4);
		memcpy(scan_req + 0x3c, &dwell, 2);
		memcpy(scan_req + 0x44, &ccnt, 4);
		memcpy(scan_req + 0x48 + 0 * 12, ch1, 12);
		memcpy(scan_req + 0x48 + 1 * 12, ch36, 12);
		rc_scan = perf_a80211_ioctl(fd, "en0", true, 10, NULL, scan_req, 5456);
		if (rc_scan == 0) {
			/* Wait for scan to enter and finish (up to 4.5s) */
			usleep(250000);
			scan_wait_ms = 250;
			for (int i = 0; i < 60; i++) {
				uint32_t w[2] = { 0, 0 };
				(void)perf_a80211_ioctl(fd, "en0", false, 13, NULL, w, sizeof(w));
				if (w[1] != 1u && w[1] != 2u) break;
				usleep(100000);
				scan_wait_ms += 100;
			}
			for (int i = 0; i < 128; i++) {
				memset(scan_res, 0, 1164);
				int r = perf_a80211_ioctl(fd, "en0", false, 11, NULL, scan_res, 1164);
				if (r != 0) break;
				heard_cnt++;
			}
		}
		rc_clear = perf_a80211_ioctl(fd, "en0", true, 90, NULL, NULL, 0);
		memset(scan_res, 0, 1164);
		rc_post_clear = perf_a80211_ioctl(fd, "en0", false, 11, NULL, scan_res, 1164);

		/* If Wi-Fi started OFF, exercise live scan-cancel-by-power-off and restore user OFF state */
		if (orig_power == 0u) {
			uint32_t ccnt6 = 6u;
			uint16_t dwell2 = 100u;
			uint32_t chs[6][3] = {
				{ 1u, 1u,   0x02u | 0x08u | 0x80u },
				{ 1u, 6u,   0x02u | 0x08u | 0x80u },
				{ 1u, 11u,  0x02u | 0x08u | 0x80u },
				{ 1u, 36u,  0x02u | 0x10u | 0x80u },
				{ 1u, 40u,  0x02u | 0x10u | 0x80u },
				{ 1u, 149u, 0x02u | 0x10u | 0x80u },
			};
			memcpy(scan_req + 0x3c, &dwell2, 2);
			memcpy(scan_req + 0x44, &ccnt6, 4);
			memcpy(scan_req + 0x48, chs, sizeof(chs));
			rc_cancel_scan = perf_a80211_ioctl(fd, "en0", true, 10, NULL, scan_req, 5456);
			usleep(50000);
			uint32_t set_off[6] = { 1u, 1u, 0u, 0u, 0u, 0u };
			rc_pw_restore = perf_a80211_ioctl(fd, "en0", true, 19, NULL, set_off, sizeof(set_off));
			usleep(500000);
			memset(pwr, 0, sizeof(pwr));
			(void)perf_a80211_ioctl(fd, "en0", false, 19, NULL, pwr, sizeof(pwr));
			restored_power = pwr[2];
		}
	}
	free(scan_req);
	free(scan_res);
	printf("waffle_probe: perf_wireless en0_scan rc=%d wait_ms=%d heard=%d clear_rc=%d post_clear_rc=%d cancel_rc=%d restore_rc=%d restored_power=%u\n",
	    rc_scan, scan_wait_ms, heard_cnt, rc_clear, rc_post_clear, rc_cancel_scan, rc_pw_restore, restored_power);
	if (rc_scan != 0 || rc_clear != 0 || rc_post_clear != EIO ||
	    (orig_power == 0u && (rc_cancel_scan != 0 || rc_pw_restore != 0 || restored_power != 0u))) {
		fails++;
	}

	/* 2d. awdl0 virtual role (96), parent (97), and ioctl 164 (AWDL_PEER_TRAFFIC_REGISTRATION) */
	uint32_t awdl_role = 0;
	char awdl_parent[16] = { 0 };
	int rc_r96 = perf_a80211_ioctl(fd, "awdl0", false, 96, NULL, &awdl_role, sizeof(awdl_role));
	int rc_p97 = perf_a80211_ioctl(fd, "awdl0", false, 97, NULL, awdl_parent, sizeof(awdl_parent));
	uint8_t pt_in[184] = { 0 }, pt_out[184] = { 0 };
	uint32_t ver = 1u, uid_len = 5u, active = 0u, bad_uid = 129u;
	memcpy(pt_in + 0x00, &ver, 4);
	memcpy(pt_in + 0x0c, &uid_len, 4);
	memcpy(pt_in + 0x10, "probe", 5);
	memcpy(pt_in + 0xa8, &active, 4);
	int rc_164_short = perf_a80211_ioctl(fd, "awdl0", true, 164, NULL, pt_in, 100);
	int rc_164_set   = perf_a80211_ioctl(fd, "awdl0", true, 164, NULL, pt_in, sizeof(pt_in));
	int rc_164_get   = perf_a80211_ioctl(fd, "awdl0", false, 164, NULL, pt_out, sizeof(pt_out));
	int pt_match = (rc_164_set == 0 && rc_164_get == 0 && memcmp(pt_in, pt_out, sizeof(pt_in)) == 0) ? 1 : 0;
	memcpy(pt_in + 0x0c, &bad_uid, 4);
	int rc_164_bad = perf_a80211_ioctl(fd, "awdl0", true, 164, NULL, pt_in, sizeof(pt_in));
	printf("waffle_probe: perf_wireless awdl0 role=%u(rc=%d) parent=[%s](rc=%d) ioc164_short=%d set=%d get=%d match=%d bad_uid=%d\n",
	    awdl_role, rc_r96, awdl_parent, rc_p97, rc_164_short, rc_164_set, rc_164_get, pt_match, rc_164_bad);
	if (rc_r96 != 0 || awdl_role != 6u || rc_p97 != 0 || strcmp(awdl_parent, "en0") != 0 ||
	    rc_164_short != EINVAL || rc_164_set != 0 || rc_164_get != 0 || !pt_match || rc_164_bad != EINVAL) {
		fails++;
	}
	close(fd);

	/* 3. Live MHI card_sleep toggle (1 -> 0 -> 1) verifying L1.2/M2 clean wake & re-enable */
	char wifi_card_off[256] = "", wifi_card_after[256] = "", wifi_rings_after[384] = "";
	int toggle_ok = 0;
	if (has_card_sleep) {
		bool s0 = perf_sysctl_set_u32("kern.annibale.wifi_card_sleep", 0u);
		usleep(500000);
		perf_sysctl_str("kern.annibale.wifi_card", wifi_card_off, sizeof(wifi_card_off));
		bool s1 = perf_sysctl_set_u32("kern.annibale.wifi_card_sleep", card_sleep0);
		usleep(700000);
		perf_sysctl_str("kern.annibale.wifi_card", wifi_card_after, sizeof(wifi_card_after));
		perf_sysctl_str("kern.annibale.wifi_rings", wifi_rings_after, sizeof(wifi_rings_after));
		toggle_ok = (s0 && s1 &&
		    strstr(wifi_card_off, "failed=0") != NULL && strstr(wifi_card_off, "faults=0") != NULL &&
		    strstr(wifi_card_after, "failed=0") != NULL && strstr(wifi_card_after, "faults=0") != NULL) ? 1 : 0;
		printf("waffle_probe: perf_wireless card_sleep_toggle ok=%d off=[%s] restored=[%s]\n",
		    toggle_ok, wifi_card_off, wifi_card_after);
		printf("waffle_probe: perf_wireless wifi_rings_after=[%s]\n", wifi_rings_after);
		if (!toggle_ok) fails++;
	}

	printf("waffle_probe: perf_wireless summary fails=%d\n", fails);
	return fails == 0 ? 0 : 1;
}

/* ==================== Stage 5: Phase 5C Power / Dark-Standby / Soak ==================== */

static bool
perf_parse_kv_u64(const char *buf, const char *key, uint64_t *out)
{
	if (!buf || !key || !out) return false;
	const char *p = strstr(buf, key);
	if (!p) return false;
	p += strlen(key);
	char *end = NULL;
	unsigned long long v = strtoull(p, &end, 0);
	if (end == p) return false;
	*out = (uint64_t)v;
	return true;
}

static bool
perf_sysctl_set_i32(const char *name, int32_t v, int *err_out)
{
	if (sysctlbyname(name, NULL, NULL, &v, sizeof(v)) == 0) {
		if (err_out) *err_out = 0;
		return true;
	}
	if (err_out) *err_out = errno;
	return false;
}

static bool
perf_sysctl_i32(const char *name, int32_t *out)
{
	size_t sz = sizeof(*out);
	return sysctlbyname(name, out, &sz, NULL, 0) == 0 && sz == sizeof(*out);
}

static bool
perf_send_lock_button(uint32_t hold_ms)
{
	struct {
		uint64_t time;
		uint32_t type;
		uint32_t finger;
		uint32_t x, y;
	} ev;
	int fd = open("/dev/annibale-touch", O_WRONLY);
	if (fd < 0) return false;
	memset(&ev, 0, sizeof(ev));
	ev.type = 4u;   /* ANNIBALE_BUTTON_DOWN */
	ev.finger = 1u; /* ANNIBALE_BUTTON_LOCK */
	ssize_t w1 = write(fd, &ev, sizeof(ev));
	usleep(hold_ms * 1000u);
	ev.type = 5u;   /* ANNIBALE_BUTTON_UP */
	ssize_t w2 = write(fd, &ev, sizeof(ev));
	close(fd);
	return w1 == (ssize_t)sizeof(ev) && w2 == (ssize_t)sizeof(ev);
}

static bool
perf_send_unlock_swipe(void)
{
	struct {
		uint64_t time;
		uint32_t type;
		uint32_t finger;
		uint32_t x, y;
	} ev;
	int fd = open("/dev/annibale-touch", O_WRONLY);
	if (fd < 0) return false;
	memset(&ev, 0, sizeof(ev));
	ev.finger = 0u;
	ev.x = 32768u;
	ev.y = 62000u;
	ev.type = 1u; /* ANNIBALE_TOUCH_DOWN */
	if (write(fd, &ev, sizeof(ev)) != (ssize_t)sizeof(ev)) { close(fd); return false; }
	for (int step = 1; step <= 12; step++) {
		usleep(20000);
		ev.type = 2u; /* ANNIBALE_TOUCH_MOVE */
		ev.y = (uint32_t)(62000 - (50000 * step) / 12);
		(void)write(fd, &ev, sizeof(ev));
	}
	usleep(20000);
	ev.type = 3u; /* ANNIBALE_TOUCH_UP */
	ev.y = 12000u;
	ssize_t wlast = write(fd, &ev, sizeof(ev));
	close(fd);
	return wlast == (ssize_t)sizeof(ev);
}

static void
perf_summarize_power_report(const char *label)
{
	char *rep = (char *)calloc(1, 16384);
	if (!rep) return;
	size_t sz = 16383;
	if (sysctlbyname("kern.annibale.battery_power_report", rep, &sz, NULL, 0) != 0) {
		printf("waffle_probe: perf_soak power_%s read_err=%d\n", label, errno);
		free(rep);
		return;
	}
	rep[sz] = '\0';
	int rows = 0;
	double sum_v = 0.0, sum_i = 0.0, sum_usb_mw = 0.0, sum_t = 0.0;
	int usb_rows = 0;
	char *save = NULL;
	for (char *line = strtok_r(rep, "\n", &save); line != NULL; line = strtok_r(NULL, "\n", &save)) {
		unsigned long long up_ms = 0, utc_ms = 0;
		long usb_uv = 0, usb_ua = 0, bat_uv = 0, bat_ua = 0, tc = 0;
		unsigned soc = 0, shown = 0, ext = 0, st = 0;
		if (sscanf(line, "%llu %llu %ld %ld %ld %ld %ld %u %u %u %u",
		    &up_ms, &utc_ms, &usb_uv, &usb_ua, &bat_uv, &bat_ua, &tc, &soc, &shown, &ext, &st) == 11) {
			rows++;
			sum_v += (double)bat_uv / 1000.0;
			sum_i += (double)bat_ua / 1000.0;
			sum_t += (double)tc / 100.0;
			if (usb_uv > 0 && usb_ua > 0) {
				sum_usb_mw += ((double)usb_uv / 1e6) * ((double)usb_ua / 1e3);
				usb_rows++;
			}
		}
	}
	double avg_v = rows > 0 ? sum_v / rows : 0.0;
	double avg_i = rows > 0 ? sum_i / rows : 0.0;
	double avg_t = rows > 0 ? sum_t / rows : 0.0;
	double avg_bat_mw = (avg_v / 1000.0) * avg_i;
	double avg_usb_mw = usb_rows > 0 ? sum_usb_mw / usb_rows : 0.0;
	printf("waffle_probe: perf_soak power_%s rows=%d avg_vbat_mV=%.1f avg_ibat_mA=%.1f avg_bat_mW=%.1f avg_usb_mW=%.1f(n=%d) avg_temp_C=%.2f\n",
	    label, rows, avg_v, avg_i, avg_bat_mw, avg_usb_mw, usb_rows, avg_t);
	free(rep);
}

static int
cmd_perf_soak(void)
{
	int fails = 0;
	printf("waffle_probe: perf_soak begin\n");

	/* 1. Verify default wifi_lpi=3 + MHI L1.2/M2 card sleep active out-of-the-box */
	char wifi_rings[384] = "", wifi_card[256] = "";
	perf_sysctl_str("kern.annibale.wifi_rings", wifi_rings, sizeof(wifi_rings));
	perf_sysctl_str("kern.annibale.wifi_card", wifi_card, sizeof(wifi_card));
	bool has_rings = wifi_rings[0] != '\0';
	bool has_card  = wifi_card[0] != '\0';
	bool lpi_ok = has_rings && strstr(wifi_rings, "lpi=2") != NULL &&
	    strstr(wifi_rings, "lpi_trusted=1") != NULL &&
	    strstr(wifi_rings, "lpi_failed=0") != NULL &&
	    strstr(wifi_rings, "lpi_missed=0") != NULL;
	uint64_t wifi_faults0 = 0;
	perf_parse_kv_u64(wifi_card, "faults=", &wifi_faults0);
	bool card_ok = has_card && strstr(wifi_card, "failed=0") != NULL &&
	    strstr(wifi_card, "link=1") != NULL;
	printf("waffle_probe: perf_soak default_wifi lpi_ok=%d card_ok=%d faults0=%llu rings=[%s] card=[%s]\n",
	    lpi_ok ? 1 : 0, card_ok ? 1 : 0, (unsigned long long)wifi_faults0, wifi_rings, wifi_card);
	if (!lpi_ok || !card_ok) fails++;

	/* 2. Verify waffle_charge_limit sysctl contract (validation + live ADSP apply + clean restore) */
	int32_t orig_lim = -1, cur_lim = -1;
	int err_neg = 0, err_low = 0, err_hi = 0, err_80 = 0, err_rst = 0;
	char chg_before[256] = "", chg_80[256] = "", chg_after[256] = "";
	bool has_lim = perf_sysctl_i32("kern.annibale.waffle_charge_limit", &orig_lim);
	perf_sysctl_str("kern.annibale.waffle_charge_status", chg_before, sizeof(chg_before));
	(void)perf_sysctl_set_i32("kern.annibale.waffle_charge_limit", -1, &err_neg);
	(void)perf_sysctl_set_i32("kern.annibale.waffle_charge_limit", 49, &err_low);
	(void)perf_sysctl_set_i32("kern.annibale.waffle_charge_limit", 101, &err_hi);
	bool set80_ok = perf_sysctl_set_i32("kern.annibale.waffle_charge_limit", 80, &err_80);
	usleep(1200000);
	perf_sysctl_str("kern.annibale.waffle_charge_status", chg_80, sizeof(chg_80));
	bool rst_ok = perf_sysctl_set_i32("kern.annibale.waffle_charge_limit", has_lim ? orig_lim : 0, &err_rst);
	usleep(1200000);
	perf_sysctl_i32("kern.annibale.waffle_charge_limit", &cur_lim);
	perf_sysctl_str("kern.annibale.waffle_charge_status", chg_after, sizeof(chg_after));
	bool chg_ok = has_lim && err_neg == EINVAL && err_low == EINVAL && err_hi == EINVAL &&
	    set80_ok && rst_ok && cur_lim == orig_lim &&
	    strstr(chg_80, "limit=80") != NULL && strstr(chg_after, "err=0") != NULL;
	printf("waffle_probe: perf_soak charge_limit ok=%d orig=%d cur=%d bad_errs=%d/%d/%d before=[%s] at80=[%s] after=[%s]\n",
	    chg_ok ? 1 : 0, orig_lim, cur_lim, err_neg, err_low, err_hi, chg_before, chg_80, chg_after);
	if (!chg_ok) fails++;

	/* 3. Awake in-memory power window capture (5s @ 1000ms) */
	int cap_err = 0;
	bool cap_start_ok = perf_sysctl_set_i32("kern.annibale.battery_power_capture", 1000, &cap_err);
	usleep(5200000);
	(void)perf_sysctl_set_i32("kern.annibale.battery_power_capture", 0, NULL);
	perf_summarize_power_report("awake");
	if (!cap_start_ok) fails++;

	/* 4. Hands-free real dark-screen standby & wake test via /dev/annibale-touch LOCK button */
	char ssc_pre[256] = "", acc_pre[1536] = "", bt_pre[1024] = "";
	perf_sysctl_str("kern.annibale.sensors_ssc_sleep", ssc_pre, sizeof(ssc_pre));
	perf_sysctl_str("kern.annibale.motion_clock_accel", acc_pre, sizeof(acc_pre));
	perf_sysctl_str("kern.annibale.btstat", bt_pre, sizeof(bt_pre));

	bool lock_sent = perf_send_lock_button(80u);
	int dark_enter_ms = -1;
	char ssc_dark0[256] = "";
	for (int i = 0; i < 40; i++) {
		usleep(200000);
		perf_sysctl_str("kern.annibale.sensors_ssc_sleep", ssc_dark0, sizeof(ssc_dark0));
		if (strstr(ssc_dark0, "dark=1") != NULL) {
			dark_enter_ms = (i + 1) * 200;
			break;
		}
	}
	/* Allow 2.0s for in-flight SSC disable QMI messages and PCIe/BT idle transitions to settle */
	usleep(2000000);
	char acc_dark0[1536] = "", bt_dark0[1024] = "", ssc_dark_mid[256] = "";
	perf_sysctl_str("kern.annibale.motion_clock_accel", acc_dark0, sizeof(acc_dark0));
	perf_sysctl_str("kern.annibale.btstat", bt_dark0, sizeof(bt_dark0));
	perf_sysctl_str("kern.annibale.sensors_ssc_sleep", ssc_dark_mid, sizeof(ssc_dark_mid));

	/* Record 10s of pure dark-screen standby power & wakeup deltas */
	(void)perf_sysctl_set_i32("kern.annibale.battery_power_capture", 1000, NULL);
	usleep(10000000);
	(void)perf_sysctl_set_i32("kern.annibale.battery_power_capture", 0, NULL);
	perf_summarize_power_report("dark");

	char acc_dark1[1536] = "", bt_dark1[1024] = "", card_dark[384] = "", rings_dark[512] = "";
	perf_sysctl_str("kern.annibale.motion_clock_accel", acc_dark1, sizeof(acc_dark1));
	perf_sysctl_str("kern.annibale.btstat", bt_dark1, sizeof(bt_dark1));
	perf_sysctl_str("kern.annibale.wifi_card", card_dark, sizeof(card_dark));
	perf_sysctl_str("kern.annibale.wifi_rings", rings_dark, sizeof(rings_dark));

	uint64_t acc_r0 = 0, acc_r1 = 0, bt_p0 = 0, bt_p1 = 0, bt_irq0 = 0, bt_irq1 = 0, wifi_faults_dark = 0;
	perf_parse_kv_u64(acc_dark0, "reports=", &acc_r0);
	perf_parse_kv_u64(acc_dark1, "reports=", &acc_r1);
	perf_parse_kv_u64(bt_dark0, "pumps=", &bt_p0);
	perf_parse_kv_u64(bt_dark1, "pumps=", &bt_p1);
	perf_parse_kv_u64(bt_dark0, "irq_events=", &bt_irq0);
	perf_parse_kv_u64(bt_dark1, "irq_events=", &bt_irq1);
	perf_parse_kv_u64(card_dark, "faults=", &wifi_faults_dark);
	uint64_t dark_acc_delta = acc_r1 >= acc_r0 ? (acc_r1 - acc_r0) : 0;
	uint64_t dark_bt_pumps = bt_p1 >= bt_p0 ? (bt_p1 - bt_p0) : 0;
	uint64_t dark_bt_irqs  = bt_irq1 >= bt_irq0 ? (bt_irq1 - bt_irq0) : 0;

	/* Wake display back up cleanly via LOCK button (retry once if needed), then swipe up to unlock */
	bool wake_sent = perf_send_lock_button(80u);
	int wake_ms = -1;
	char ssc_wake[256] = "";
	for (int i = 0; i < 30; i++) {
		usleep(200000);
		perf_sysctl_str("kern.annibale.sensors_ssc_sleep", ssc_wake, sizeof(ssc_wake));
		if (strstr(ssc_wake, "dark=0") != NULL) {
			wake_ms = (i + 1) * 200;
			break;
		}
		if (i == 14) {
			(void)perf_send_lock_button(80u);
		}
	}
	usleep(400000);
	bool unlock_swiped = perf_send_unlock_swipe();
	/* Verify SSC accel resumes streaming after wake */
	usleep(1800000);
	char acc_wake[1536] = "", ssc_post[256] = "";
	perf_sysctl_str("kern.annibale.motion_clock_accel", acc_wake, sizeof(acc_wake));
	perf_sysctl_str("kern.annibale.sensors_ssc_sleep", ssc_post, sizeof(ssc_post));
	uint64_t acc_r2 = 0, stops_post = 0, resumes_post = 0;
	perf_parse_kv_u64(acc_wake, "reports=", &acc_r2);
	perf_parse_kv_u64(ssc_post, "stops=", &stops_post);
	perf_parse_kv_u64(ssc_post, "resumes=", &resumes_post);
	uint64_t wake_acc_delta = acc_r2 >= acc_r1 ? (acc_r2 - acc_r1) : 0;

	bool dark_ok = lock_sent && dark_enter_ms >= 0 && wake_sent && wake_ms >= 0 && unlock_swiped &&
	    stops_post > 0 && resumes_post > 0 && acc_r0 > 0 && dark_acc_delta <= 25 && wake_acc_delta >= 20 &&
	    strstr(card_dark, "failed=0") != NULL && wifi_faults_dark == wifi_faults0 &&
	    strstr(rings_dark, "lpi_failed=0") != NULL;
	/* When BT IRQ is active and idle, 10s of dark standby should take <= 140 pumps (vs ~500 at 50 Hz) */
	bool bt_backoff_ok = (dark_bt_irqs > 80) || (dark_bt_pumps <= 140);
	printf("waffle_probe: perf_soak dark_standby ok=%d bt_backoff_ok=%d enter_ms=%d wake_ms=%d unlock_swipe=%d acc_r=%llu->%llu->%llu dark_acc_delta=%llu wake_acc_delta=%llu dark_bt_pumps=%llu(irqs=%llu) stops=%llu resumes=%llu\n",
	    dark_ok ? 1 : 0, bt_backoff_ok ? 1 : 0, dark_enter_ms, wake_ms, unlock_swiped ? 1 : 0,
	    (unsigned long long)acc_r0, (unsigned long long)acc_r1, (unsigned long long)acc_r2,
	    (unsigned long long)dark_acc_delta, (unsigned long long)wake_acc_delta,
	    (unsigned long long)dark_bt_pumps, (unsigned long long)dark_bt_irqs,
	    (unsigned long long)stops_post, (unsigned long long)resumes_post);
	printf("waffle_probe: perf_soak ssc_pre=[%s] ssc_dark=[%s] ssc_post=[%s]\n", ssc_pre, ssc_dark_mid, ssc_post);
	printf("waffle_probe: perf_soak dark_wifi card=[%s] rings=[%s]\n", card_dark, rings_dark);
	if (!dark_ok || !bt_backoff_ok) fails++;

	/* 5. Post-wake sustained stability mini-soak (15s mixed CPU/UFS/health) */
	uint64_t ufs_err0 = 0, ufs_err1 = 0, wifi_faults_end = 0;
	perf_sysctl_u64("kern.annibale.ufs_native_errors", &ufs_err0);
	volatile uint64_t sink = 0;
	uint64_t t_end = perf_now_ns() + 15000000000ULL;
	uint32_t soak_iters = 0;
	while (perf_now_ns() < t_end) {
		sink ^= perf_cpu_kernel_work(450000u, soak_iters++);
		usleep(40000);
	}
	perf_sysctl_u64("kern.annibale.ufs_native_errors", &ufs_err1);
	char ufs_hib[384] = "", wifi_card_end[384] = "";
	perf_sysctl_str("kern.annibale.ufs_native_hibern8", ufs_hib, sizeof(ufs_hib));
	perf_sysctl_str("kern.annibale.wifi_card", wifi_card_end, sizeof(wifi_card_end));
	perf_parse_kv_u64(wifi_card_end, "faults=", &wifi_faults_end);
	bool soak_ok = (ufs_err1 == ufs_err0) && strstr(wifi_card_end, "failed=0") != NULL &&
	    wifi_faults_end == wifi_faults0 && strstr(ufs_hib, "hw_enter=") != NULL;
	printf("waffle_probe: perf_soak stability ok=%d iters=%u ufs_errs=%llu->%llu wifi_faults=%llu->%llu hib=[%s] wifi_end=[%s] sink=%#llx\n",
	    soak_ok ? 1 : 0, soak_iters, (unsigned long long)ufs_err0, (unsigned long long)ufs_err1,
	    (unsigned long long)wifi_faults0, (unsigned long long)wifi_faults_end,
	    ufs_hib, wifi_card_end, (unsigned long long)(sink & 0xffffULL));
	if (!soak_ok) fails++;

	printf("waffle_probe: perf_soak summary fails=%d\n", fails);
	return fails == 0 ? 0 : 1;
}

#endif /* WAFFLE_PERF_BENCH_INC */
