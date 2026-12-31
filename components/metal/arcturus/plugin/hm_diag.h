/*
 * A GPU report every 30 s from each process that draws (boot-arg metal_diag=N seconds, 0: off), one "diag:" line per
 * subject: frame pacing, GPU time, pass kinds, shader compiles and every feature refused (what is still missing).
 * Plain C: the counters are under one lock, the report is printed by its own thread, outside the lock.
 */
#ifndef HM_DIAG_H
#define HM_DIAG_H

#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#ifdef __APPLE__
#include <sys/sysctl.h>
#endif

static void hm_print(const char *fmt, ...) __attribute__((format(printf, 1, 2)));

#define HM_DIAG_REFUSALS 12
#define HM_DIAG_PBKT 10  /* <=100us, <=500us, <=1ms, <=2ms, <=4ms, <=8.3ms, <=16.7ms, <=33ms, <=100ms, >100ms */
#ifndef HM_DIAG_ENGINE
#define HM_DIAG_ENGINE "classic"
#endif

struct hm_diag_hist {
	unsigned long n;
	double maxUs;
	unsigned long b[HM_DIAG_PBKT];
};

struct hm_diag_window {
	unsigned long buffers, presents, passes, draws, dispatches, copies, gmemPasses, tiles, binned;
	unsigned long sysmemPasses, fetchPasses;
	unsigned long freshenHoisted, freshenSplit, passSplits, gmemDepthDrops, nullTexDraws, shadowBlitRefreshes;
	unsigned vscOverflow;
	double gmemPassMs, sysmemPassMs;
	double doneSum, doneMax, encodeSum, encodeMax;
	unsigned long encodes, done[5];       /* commit to done: <=8, <=16.7, <=33, <=100, >100 ms */
	unsigned long gap[4];                 /* between commits: <=20, <=50, <=200, >200 ms (over 1 s: idle) */
	unsigned links, linksSlow;            /* slow: over 100 ms */
	double linkSum, linkMax;
	char linkWorst[72];
	unsigned long refused;
	struct { char what[110]; unsigned long n; } ref[HM_DIAG_REFUSALS];
	char gmemWhy[96];
	struct hm_diag_hist hEnc, hDefQ, hDefRun, hSub, hGpuW;
};

static struct {
	pthread_mutex_t lock;
	int interval;                         /* seconds; -1: not read yet; 0: off */
	int started;
	double lastCommit;
	unsigned long totalLinks;
	double totalLinkMs;
	const char *engine;
	struct hm_diag_window w;
} hm_diag = { PTHREAD_MUTEX_INITIALIZER, -1, 0, 0, 0, 0, HM_DIAG_ENGINE, { 0 } };

static double
hm_diag_clock(void)
{
	struct timespec t;

	clock_gettime(CLOCK_MONOTONIC, &t);
	return (double)t.tv_sec + (double)t.tv_nsec / 1e9;
}

static unsigned
hm_diag_pbkt(double us)
{
	if (us <= 100.0) return 0;
	if (us <= 500.0) return 1;
	if (us <= 1000.0) return 2;
	if (us <= 2000.0) return 3;
	if (us <= 4000.0) return 4;
	if (us <= 8333.0) return 5;
	if (us <= 16700.0) return 6;
	if (us <= 33333.0) return 7;
	if (us <= 100000.0) return 8;
	return 9;
}

static unsigned long
hm_diag_pct(const struct hm_diag_hist *h, unsigned pct)
{
	static const unsigned long hi[HM_DIAG_PBKT] = { 100, 500, 1000, 2000, 4000, 8333, 16700, 33333, 100000, 0 };
	unsigned long need, acc = 0, mx = (unsigned long)h->maxUs;

	if (h->n == 0) return 0;
	need = (h->n * pct + 99ul) / 100ul;
	for (unsigned i = 0; i < HM_DIAG_PBKT; i++) {
		acc += h->b[i];
		if (acc >= need) return hi[i] != 0 && hi[i] < mx ? hi[i] : mx;
	}
	return mx;
}

static void
hm_diag_report(const struct hm_diag_window *w, double seconds)
{
	char line[900];
	size_t at;

	hm_print("diag: [%s] %.0f s: %lu buffers (%.1f/s), %lu presented; %lu passes, %lu draws (%.0f a buffer), %lu dispatches, "
	    "%lu copies/clears\n", hm_diag.engine, seconds, w->buffers, (double)w->buffers / seconds, w->presents, w->passes,
	    w->draws, w->buffers ? (double)w->draws / (double)w->buffers : 0.0, w->dispatches, w->copies);
	hm_print("diag: commit->done avg %.1f ms, max %.0f; <=8ms %lu, <=16.7 %lu, <=33 %lu, <=100 %lu, >100 %lu\n",
	    w->buffers ? w->doneSum / (double)w->buffers : 0.0, w->doneMax, w->done[0], w->done[1], w->done[2], w->done[3],
	    w->done[4]);
	if (w->hDefQ.n != 0 || w->hSub.n != 0) {
		hm_print("diag: perf(us): enc(p50=%lu/p95=%lu/max=%.0f) def_q(n=%lu p50=%lu/p95=%lu/p99=%lu/max=%.0f) "
		    "def_run(p50=%lu/p95=%lu/max=%.0f) sub(p50=%lu/p95=%lu/max=%.0f) gpu_w(p50=%lu/p95=%lu/p99=%lu/max=%.0f)\n",
		    hm_diag_pct(&w->hEnc, 50), hm_diag_pct(&w->hEnc, 95), w->hEnc.maxUs,
		    w->hDefQ.n, hm_diag_pct(&w->hDefQ, 50), hm_diag_pct(&w->hDefQ, 95), hm_diag_pct(&w->hDefQ, 99), w->hDefQ.maxUs,
		    hm_diag_pct(&w->hDefRun, 50), hm_diag_pct(&w->hDefRun, 95), w->hDefRun.maxUs,
		    hm_diag_pct(&w->hSub, 50), hm_diag_pct(&w->hSub, 95), w->hSub.maxUs,
		    hm_diag_pct(&w->hGpuW, 50), hm_diag_pct(&w->hGpuW, 95), hm_diag_pct(&w->hGpuW, 99), w->hGpuW.maxUs);
	}
	hm_print("diag: gaps between commits: <=20ms %lu, <=50 %lu, <=200 %lu, >200 %lu; CPU made->commit avg %.1f ms, max %.0f\n",
	    w->gap[0], w->gap[1], w->gap[2], w->gap[3], w->encodes ? w->encodeSum / (double)w->encodes : 0.0, w->encodeMax);
	hm_print("diag: gmem passes %lu (%lu tiles, %lu binned, %.0f ms) sysmem %lu (%.0f ms) fetch %lu%s%s\n",
	    w->gmemPasses, w->tiles, w->binned, w->gmemPassMs, w->sysmemPasses, w->sysmemPassMs, w->fetchPasses,
	    w->gmemWhy[0] ? ", left in sysmem: " : "", w->gmemWhy);
	if (w->freshenHoisted || w->freshenSplit || w->passSplits || w->gmemDepthDrops || w->nullTexDraws || w->vscOverflow || w->shadowBlitRefreshes) {
		hm_print("diag: glitch_tel: freshen_hoist=%lu freshen_split=%lu pass_splits=%lu gmem_depth_drops=%lu null_tex=%lu vsc_ovf=%u shadow_blit_ref=%lu\n",
		    w->freshenHoisted, w->freshenSplit, w->passSplits, w->gmemDepthDrops, w->nullTexDraws, w->vscOverflow, w->shadowBlitRefreshes);
	}
	{
		unsigned long long mh = 0, dh = 0, co = 0, dw = 0, cu = 0, ev = 0;
		unsigned ent = 0;

		hakios_metal_stage_stats(&mh, &dh, &co, &dw, &cu, &ev, &ent, 1);
		if (mh != 0 || dh != 0 || co != 0 || dw != 0 || ev != 0) {
			hm_print("diag: spec cache: mem_hit=%llu disk_hit=%llu compiled=%llu (%.0f ms) dedup_wait=%llu evict=%llu entries=%u\n",
			    mh, dh, co, (double)cu / 1e3, dw, ev, ent);
		}
	}
	hm_print("diag: shaders linked %u in %.0f ms (slow >100ms %u, max %.0f ms %s); since start %lu in %.1f s\n", w->links,
	    w->linkSum, w->linksSlow, w->linkMax, w->linkWorst, hm_diag.totalLinks, hm_diag.totalLinkMs / 1e3);
	if (w->refused != 0) {
		hm_print("diag: MISSING: %lu refused calls\n", w->refused);
		for (int i = 0; i < HM_DIAG_REFUSALS && w->ref[i].n != 0; i++) {
			at = (size_t)snprintf(line, sizeof(line), "diag:   x%lu %s", w->ref[i].n, w->ref[i].what);
			(void)at;
			hm_print("%s\n", line);
		}
	}
}

static void *
hm_diag_thread(void *unused)
{
	double since = hm_diag_clock();

	(void)unused;
	for (;;) {
		struct hm_diag_window w;
		double now;

		sleep((unsigned)hm_diag.interval);
		now = hm_diag_clock();
		pthread_mutex_lock(&hm_diag.lock);
		w = hm_diag.w;
		memset(&hm_diag.w, 0, sizeof(hm_diag.w));
		pthread_mutex_unlock(&hm_diag.lock);
		if (w.buffers != 0 || w.links != 0 || w.refused != 0) {
			hm_diag_report(&w, now - since);
		}
		since = now;
	}
	return NULL;
}

/* (under the lock) the interval from the boot-args, and the report thread on the first event; 0: off */
static int
hm_diag_ready(void)
{
	if (hm_diag.interval < 0) {
		char args[1024] = "";
		const char *at;

		hm_diag.interval = 30;
#ifdef __APPLE__
		size_t size = sizeof(args) - 1;
		if (sysctlbyname("kern.bootargs", args, &size, NULL, 0) != 0) {
			args[0] = 0;
		}
#else
		if (getenv("HM_DIAG_ARGS") != NULL) {
			snprintf(args, sizeof(args), "%s", getenv("HM_DIAG_ARGS"));
		}
#endif
		if ((at = strstr(args, "metal_diag=")) != NULL) {
			hm_diag.interval = atoi(at + 11);
		}
	}
	if (hm_diag.interval > 0 && !hm_diag.started) {
		pthread_t t;

		hm_diag.started = 1;
		if (pthread_create(&t, NULL, hm_diag_thread, NULL) == 0) {
			pthread_detach(t);
		}
	}
	return hm_diag.interval > 0;
}

/* whether reports are wanted (and the reader started) */
static int
hm_diag_on(void)
{
	int on;

	pthread_mutex_lock(&hm_diag.lock);
	on = hm_diag_ready();
	pthread_mutex_unlock(&hm_diag.lock);
	return on;
}

static void
hm_diag_commit(double encodeSeconds)
{
	double now = hm_diag_clock(), gap, ms = encodeSeconds * 1e3;

	pthread_mutex_lock(&hm_diag.lock);
	if (hm_diag_ready()) {
		gap = (now - hm_diag.lastCommit) * 1e3;
		if (hm_diag.lastCommit != 0 && gap <= 1000) {
			hm_diag.w.gap[gap <= 20 ? 0 : gap <= 50 ? 1 : gap <= 200 ? 2 : 3]++;
		}
		hm_diag.lastCommit = now;
		if (ms >= 0 && ms < 60000) {
			hm_diag.w.encodes++;
			hm_diag.w.encodeSum += ms;
			if (ms > hm_diag.w.encodeMax) {
				hm_diag.w.encodeMax = ms;
			}
		}
	}
	pthread_mutex_unlock(&hm_diag.lock);
}

static void
hm_diag_done_attr(double seconds, unsigned passes, unsigned draws, unsigned dispatches, unsigned copies, unsigned gmemPasses,
    unsigned tiles, unsigned binned, unsigned sysmemPasses, unsigned fetchPasses, double gmemPassMs, double sysmemPassMs,
    const char *gmemWhy)
{
	double ms = seconds * 1e3;

	pthread_mutex_lock(&hm_diag.lock);
	if (hm_diag_ready()) {
		struct hm_diag_window *w = &hm_diag.w;

		w->buffers++;
		w->passes += passes;
		w->draws += draws;
		w->dispatches += dispatches;
		w->copies += copies;
		w->gmemPasses += gmemPasses;
		w->tiles += tiles;
		w->binned += binned;
		w->sysmemPasses += sysmemPasses;
		w->fetchPasses += fetchPasses;
		w->gmemPassMs += gmemPassMs;
		w->sysmemPassMs += sysmemPassMs;
		w->doneSum += ms;
		if (ms > w->doneMax) {
			w->doneMax = ms;
		}
		w->done[ms <= 8 ? 0 : ms <= 16.7 ? 1 : ms <= 33 ? 2 : ms <= 100 ? 3 : 4]++;
		if (gmemWhy != NULL && gmemWhy[0] != 0) {
			snprintf(w->gmemWhy, sizeof(w->gmemWhy), "%s", gmemWhy);
		}
	}
	pthread_mutex_unlock(&hm_diag.lock);
}

static void
hm_diag_glitch(unsigned freshenHoisted, unsigned freshenSplit, unsigned passSplits, unsigned gmemDepthDrops,
    unsigned nullTexDraws, unsigned vscOverflow)
{
	pthread_mutex_lock(&hm_diag.lock);
	if (hm_diag_ready()) {
		struct hm_diag_window *w = &hm_diag.w;
		w->freshenHoisted += freshenHoisted;
		w->freshenSplit += freshenSplit;
		w->passSplits += passSplits;
		w->gmemDepthDrops += gmemDepthDrops;
		w->nullTexDraws += nullTexDraws;
		if (vscOverflow) w->vscOverflow = 1;
	}
	pthread_mutex_unlock(&hm_diag.lock);
}

static void
hm_diag_shadow_blit_refresh(void)
{
	pthread_mutex_lock(&hm_diag.lock);
	if (hm_diag_ready()) {
		hm_diag.w.shadowBlitRefreshes++;
	}
	pthread_mutex_unlock(&hm_diag.lock);
}

static void
hm_diag_done(double seconds, unsigned passes, unsigned draws, unsigned dispatches, unsigned copies, unsigned gmemPasses,
    unsigned tiles, unsigned binned, const char *gmemWhy)
{
	hm_diag_done_attr(seconds, passes, draws, dispatches, copies, gmemPasses, tiles, binned,
	    passes > gmemPasses ? passes - gmemPasses : 0, 0, 0.0, 0.0, gmemWhy);
}

static void
hm_diag_stage_hist(double encUs, double defQUs, double defRunUs, double subUs, double gpuWUs)
{
	pthread_mutex_lock(&hm_diag.lock);
	if (hm_diag_ready()) {
		struct hm_diag_window *w = &hm_diag.w;
		if (encUs >= 0.0) { w->hEnc.n++; w->hEnc.b[hm_diag_pbkt(encUs)]++; if (encUs > w->hEnc.maxUs) w->hEnc.maxUs = encUs; }
		if (defQUs >= 0.0) { w->hDefQ.n++; w->hDefQ.b[hm_diag_pbkt(defQUs)]++; if (defQUs > w->hDefQ.maxUs) w->hDefQ.maxUs = defQUs; }
		if (defRunUs >= 0.0) { w->hDefRun.n++; w->hDefRun.b[hm_diag_pbkt(defRunUs)]++; if (defRunUs > w->hDefRun.maxUs) w->hDefRun.maxUs = defRunUs; }
		if (subUs >= 0.0) { w->hSub.n++; w->hSub.b[hm_diag_pbkt(subUs)]++; if (subUs > w->hSub.maxUs) w->hSub.maxUs = subUs; }
		if (gpuWUs >= 0.0) { w->hGpuW.n++; w->hGpuW.b[hm_diag_pbkt(gpuWUs)]++; if (gpuWUs > w->hGpuW.maxUs) w->hGpuW.maxUs = gpuWUs; }
	}
	pthread_mutex_unlock(&hm_diag.lock);
}

static void
hm_diag_present(void)
{
	pthread_mutex_lock(&hm_diag.lock);
	if (hm_diag_ready()) {
		hm_diag.w.presents++;
	}
	pthread_mutex_unlock(&hm_diag.lock);
}

static void
hm_diag_link(const char *name, double ms)
{
	pthread_mutex_lock(&hm_diag.lock);
	if (hm_diag_ready()) {
		struct hm_diag_window *w = &hm_diag.w;

		w->links++;
		w->linksSlow += ms > 100;
		w->linkSum += ms;
		hm_diag.totalLinks++;
		hm_diag.totalLinkMs += ms;
		if (ms > w->linkMax) {
			w->linkMax = ms;
			snprintf(w->linkWorst, sizeof(w->linkWorst), "%s", name != NULL ? name : "?");
		}
	}
	pthread_mutex_unlock(&hm_diag.lock);
}

/* a "refused: ..." line of the plug-in: counted by its first 100 characters */
static void
hm_diag_refused(const char *what)
{
	char key[110];
	size_t n;

	snprintf(key, sizeof(key), "%s", what);
	n = strlen(key);
	while (n > 0 && key[n - 1] == '\n') {
		key[--n] = 0;
	}
	pthread_mutex_lock(&hm_diag.lock);
	if (hm_diag_ready()) {
		struct hm_diag_window *w = &hm_diag.w;
		int i;

		w->refused++;
		for (i = 0; i < HM_DIAG_REFUSALS; i++) {
			if (w->ref[i].n == 0) {
				memcpy(w->ref[i].what, key, sizeof(key));
			}
			if (strcmp(w->ref[i].what, key) == 0) {
				w->ref[i].n++;
				break;
			}
		}
	}
	pthread_mutex_unlock(&hm_diag.lock);
}

#endif /* HM_DIAG_H */
