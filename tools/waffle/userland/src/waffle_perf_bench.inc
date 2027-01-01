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
#include <pthread.h>
#include <sys/ioctl.h>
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

#endif /* WAFFLE_PERF_BENCH_INC */
