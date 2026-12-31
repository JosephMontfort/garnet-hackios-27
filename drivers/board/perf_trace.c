/*
 * Lock-free L1-L6 rendering bottleneck telemetry & worst-stall flight recorder.
 *
 * - 256-slot circular event ring in static BSS (~6 KiB)
 * - 10-bucket exact-range histograms per event kind (zero sorting, zero malloc)
 * - Top-worst stall snapshot per window + rate-limited immediate dump on >=200 ms stalls
 * - Optional perf_trace=0 kill-switch (default 1)
 */
#include "perf_trace.h"

#ifdef HAKIOS_PERF_TRACE_HOST
#include <stdio.h>
#include <string.h>
extern uint64_t pt_host_now_us(void);
extern void pt_host_log(const char *fmt, ...);
extern void pt_host_sys_snap(struct pt_sys_snap *out);
#define PT_NOW_US()        pt_host_now_us()
#define PT_LOG(...)        pt_host_log(__VA_ARGS__)
#define PT_SYS_SNAP(p)     pt_host_sys_snap(p)
#define PT_BOOTARG_READ()  (1)
#else
#include <kern/clock.h>
#include <kern/sched_prim.h>
#include <kern/thread.h>
#include <libkern/libkern.h>
#include <mach/mach_types.h>
#include <pexpert/pexpert.h>
#include <sys/systm.h>
#include <vm/vm_page.h>

extern void hakios_tl(const char *format, ...) __printflike(1, 2);
extern void hakios_thermal_temps(int32_t *hot_c10, int32_t *cpu_c10, int32_t *gpu_c10, int32_t *ddr_c10) __attribute__((weak_import));
extern uint32_t hakios_adreno_last_mhz(void) __attribute__((weak_import));
extern uint32_t hakios_backlight_power_state(void) __attribute__((weak_import));

/*
 * 20261224: frames stop for ~280 ms while both CPU clusters are under 60% busy. Are timers, or wake-ups, late? One
 * thread sleeps 10 ms at a time and then wakes a second; the display driver takes the worst of each since its last
 * present ("late=timer/wake" on its stall lines).
 */
static uint64_t lat_timer_worst, lat_wake_worst, lat_posted;
static uint32_t lat_started;
static int lat_event;

static void
lat_note(uint64_t *worst, uint64_t abs)
{
	uint64_t ns;

	absolutetime_to_nanoseconds(abs, &ns);
	if (ns > __atomic_load_n(worst, __ATOMIC_RELAXED)) {
		__atomic_store_n(worst, ns, __ATOMIC_RELAXED);
	}
}

static void
lat_waiter(void *arg __unused, wait_result_t result __unused)
{
	for (;;) {
		assert_wait(&lat_event, THREAD_UNINT);
		thread_block(THREAD_CONTINUE_NULL);
		lat_note(&lat_wake_worst, mach_absolute_time() - __atomic_load_n(&lat_posted, __ATOMIC_ACQUIRE));
	}
}

static void
lat_sleeper(void *arg __unused, wait_result_t result __unused)
{
	for (;;) {
		uint64_t deadline, now;
		const bool scr_off = (hakios_backlight_power_state != NULL && hakios_backlight_power_state() == 0);

		clock_interval_to_deadline(scr_off ? 250 : 10, NSEC_PER_MSEC, &deadline);
		assert_wait_deadline(&lat_timer_worst, THREAD_UNINT, deadline);
		thread_block(THREAD_CONTINUE_NULL);
		if (scr_off) {
			continue;
		}
		now = mach_absolute_time();
		if (now > deadline) {
			lat_note(&lat_timer_worst, now - deadline);
		}
		__atomic_store_n(&lat_posted, mach_absolute_time(), __ATOMIC_RELEASE);
		thread_wakeup(&lat_event);
	}
}

void hakios_latprobe_read(uint32_t *timer_ms, uint32_t *wake_ms);
void
hakios_latprobe_read(uint32_t *timer_ms, uint32_t *wake_ms)
{
	if (__atomic_exchange_n(&lat_started, 1, __ATOMIC_RELAXED) == 0) {
		thread_t thread;

		if (kernel_thread_start(lat_waiter, NULL, &thread) == KERN_SUCCESS) {
			thread_deallocate(thread);
		}
		if (kernel_thread_start(lat_sleeper, NULL, &thread) == KERN_SUCCESS) {
			thread_deallocate(thread);
		}
	}
	*timer_ms = (uint32_t)(__atomic_exchange_n(&lat_timer_worst, 0, __ATOMIC_RELAXED) / 1000000);
	*wake_ms = (uint32_t)(__atomic_exchange_n(&lat_wake_worst, 0, __ATOMIC_RELAXED) / 1000000);
}

uint32_t hakios_vm_free_mb(void);
uint32_t
hakios_vm_free_mb(void)
{
	return (uint32_t)(((uint64_t)vm_page_free_count * PAGE_SIZE) >> 20);
}

static inline uint64_t
pt_now_us_kern(void)
{
	uint64_t ns = 0;

	absolutetime_to_nanoseconds(mach_absolute_time(), &ns);
	return ns / 1000ull;
}

static inline int
pt_bootarg_enabled(void)
{
	uint32_t on = 1;

	PE_parse_boot_argn("perf_trace", &on, sizeof(on));
	return on != 0;
}

static inline void
pt_sys_snap_kern(struct pt_sys_snap *out)
{
	memset(out, 0, sizeof(*out));
	if (hakios_thermal_temps != NULL) {
		hakios_thermal_temps(&out->hot_c10, &out->cpu_c10, &out->gpu_c10, &out->ddr_c10);
	}
	if (hakios_adreno_last_mhz != NULL) {
		out->gpu_mhz = hakios_adreno_last_mhz();
	}
	out->free_mb = (uint32_t)(((uint64_t)vm_page_free_count * PAGE_SIZE) >> 20);
	out->inactive_mb = (uint32_t)(((uint64_t)vm_page_inactive_count * PAGE_SIZE) >> 20);
	out->wired_mb = (uint32_t)(((uint64_t)vm_page_wire_count * PAGE_SIZE) >> 20);
}

#define PT_NOW_US()        pt_now_us_kern()
#define PT_LOG(...)        hakios_tl(__VA_ARGS__)
#define PT_SYS_SNAP(p)     pt_sys_snap_kern(p)
#define PT_BOOTARG_READ()  pt_bootarg_enabled()
#endif

#define PT_RING_SIZE       256u
#define PT_RING_MASK       (PT_RING_SIZE - 1u)
#define PT_SNAP_EVENTS     12u

static const char *const pt_names[PT_KIND_COUNT] = {
	"tch_rd", "tch_gap", "tch_post",
	"gpu_lck", "gpu_shn", "gpu_fair", "gpu_flsh", "gpu_kick", "gpu_wait", "gpu_fnce",
	"swp_stl", "swp_gpu", "swp_cpy", "swp_tot",
	"fb_setl", "vs_intf", "vs_late"
};

/* Stall capture thresholds (us); 0 disables flight-recorder capture for that kind. */
static const uint32_t pt_stall_thresh[PT_KIND_COUNT] = {
	10000, 100000, 0,
	20000, 15000, 0, 15000, 10000, 50000, 50000,
	30000, 50000, 10000, 50000,
	15000, 35000, 4000
};

static int pt_enabled = -1;
static struct pt_event pt_ring[PT_RING_SIZE];
static uint32_t pt_ring_seq;

struct pt_hist {
	uint32_t count;
	uint32_t max_us;
	uint64_t sum_us;
	uint32_t b[PT_BUCKETS];
};

static struct pt_hist pt_hists[PT_KIND_COUNT];
static uint32_t pt_gpu_freq_bins[5];   /* <400, 400-699, 700-899, >=900, collapsed(0) */
static uint32_t pt_gpu_ring_max;
static uint32_t pt_a55_bins[3];        /* <1100, 1100-1699, >=1700 */
static uint32_t pt_a78_bins[3];        /* <1200, 1200-1999, >=2000 */
static uint32_t pt_last_a55, pt_last_a78;
static uint32_t pt_swap_zc, pt_swap_dup, pt_swap_same, pt_swap_nogpu;

struct pt_stall_snap {
	uint32_t valid;
	uint32_t dur_us;
	uint16_t kind;
	uint16_t count;
	uint64_t ts_us;
	uint32_t arg0;
	uint32_t arg1;
	struct pt_sys_snap sys;
	struct pt_event ev[PT_SNAP_EVENTS];
};

static volatile uint32_t pt_snap_lock;
static struct pt_stall_snap pt_worst;
static uint64_t pt_last_imm_us;

static inline unsigned
pt_bucket(uint32_t us)
{
	if (us <= 100) return 0;
	if (us <= 500) return 1;
	if (us <= 1000) return 2;
	if (us <= 2000) return 3;
	if (us <= 4000) return 4;
	if (us <= 8333) return 5;
	if (us <= 16700) return 6;
	if (us <= 33333) return 7;
	if (us <= 100000) return 8;
	return 9;
}

static uint32_t
pt_pct(const struct pt_hist *h, unsigned pct)
{
	static const uint32_t hi[PT_BUCKETS] = {
		100, 500, 1000, 2000, 4000, 8333, 16700, 33333, 100000, 0
	};
	uint32_t need, acc = 0;

	if (h->count == 0) {
		return 0;
	}
	need = (uint32_t)(((uint64_t)h->count * pct + 99u) / 100u);
	for (unsigned i = 0; i < PT_BUCKETS; i++) {
		acc += h->b[i];
		if (acc >= need) {
			return hi[i] != 0 && hi[i] < h->max_us ? hi[i] : h->max_us;
		}
	}
	return h->max_us;
}

void
hakios_pt_init(void)
{
	pt_enabled = PT_BOOTARG_READ();
}

static void
pt_capture_stall(uint64_t now_us, enum pt_kind kind, uint32_t dur_us, uint32_t arg0, uint32_t arg1)
{
	uint32_t expected = 0;

	if (!__atomic_compare_exchange_n(&pt_snap_lock, &expected, 1u, 0, __ATOMIC_ACQUIRE, __ATOMIC_RELAXED)) {
		return; /* Never spin on hot path if another CPU is capturing. */
	}
	if (!pt_worst.valid || dur_us > pt_worst.dur_us) {
		uint32_t seq = __atomic_load_n(&pt_ring_seq, __ATOMIC_ACQUIRE);
		uint32_t n = seq < PT_SNAP_EVENTS ? seq : PT_SNAP_EVENTS;

		pt_worst.valid = 1;
		pt_worst.dur_us = dur_us;
		pt_worst.kind = (uint16_t)kind;
		pt_worst.count = (uint16_t)n;
		pt_worst.ts_us = now_us;
		pt_worst.arg0 = arg0;
		pt_worst.arg1 = arg1;
		PT_SYS_SNAP(&pt_worst.sys);
		pt_worst.sys.a55_mhz = __atomic_load_n(&pt_last_a55, __ATOMIC_RELAXED);
		pt_worst.sys.a78_mhz = __atomic_load_n(&pt_last_a78, __ATOMIC_RELAXED);
		for (uint32_t i = 0; i < n; i++) {
			pt_worst.ev[i] = pt_ring[(seq - n + i) & PT_RING_MASK];
		}
	}
	__atomic_store_n(&pt_snap_lock, 0u, __ATOMIC_RELEASE);
}

void
hakios_pt_record(enum pt_kind kind, uint32_t dur_us, uint32_t arg0, uint32_t arg1, uint16_t flags)
{
	uint64_t now_us;
	uint32_t slot, old_max;
	struct pt_hist *h;

	if (__builtin_expect(pt_enabled < 0, 0)) {
		hakios_pt_init();
	}
	if (!pt_enabled || (unsigned)kind >= PT_KIND_COUNT) {
		return;
	}
	now_us = PT_NOW_US();
	slot = __atomic_fetch_add(&pt_ring_seq, 1u, __ATOMIC_RELAXED) & PT_RING_MASK;
	pt_ring[slot].ts_us = now_us;
	pt_ring[slot].dur_us = dur_us;
	pt_ring[slot].arg0 = arg0;
	pt_ring[slot].arg1 = arg1;
	pt_ring[slot].kind = (uint16_t)kind;
	pt_ring[slot].flags = flags;

	h = &pt_hists[kind];
	__atomic_fetch_add(&h->count, 1u, __ATOMIC_RELAXED);
	__atomic_fetch_add(&h->sum_us, (uint64_t)dur_us, __ATOMIC_RELAXED);
	__atomic_fetch_add(&h->b[pt_bucket(dur_us)], 1u, __ATOMIC_RELAXED);
	old_max = __atomic_load_n(&h->max_us, __ATOMIC_RELAXED);
	while (dur_us > old_max &&
	    !__atomic_compare_exchange_n(&h->max_us, &old_max, dur_us, 0, __ATOMIC_RELAXED, __ATOMIC_RELAXED)) {
	}
	if (pt_stall_thresh[kind] != 0 && dur_us >= pt_stall_thresh[kind]) {
		pt_capture_stall(now_us, kind, dur_us, arg0, arg1);
	}
}

void
hakios_pt_gpu_freq(uint32_t mhz, uint32_t ring_depth)
{
	unsigned idx;
	uint32_t old_r;

	if (pt_enabled <= 0) {
		return;
	}
	if (mhz == 0) idx = 4;
	else if (mhz < 400) idx = 0;
	else if (mhz < 700) idx = 1;
	else if (mhz < 900) idx = 2;
	else idx = 3;
	__atomic_fetch_add(&pt_gpu_freq_bins[idx], 1u, __ATOMIC_RELAXED);
	old_r = __atomic_load_n(&pt_gpu_ring_max, __ATOMIC_RELAXED);
	while (ring_depth > old_r &&
	    !__atomic_compare_exchange_n(&pt_gpu_ring_max, &old_r, ring_depth, 0, __ATOMIC_RELAXED, __ATOMIC_RELAXED)) {
	}
}

void
hakios_pt_cpu_residency(uint32_t a55_mhz, uint32_t a78_mhz)
{
	if (pt_enabled <= 0) {
		return;
	}
	/* Skip 0 MHz (ungoverned group, e.g. A55 with bootcpu=7) rather than binning it as <1100 MHz. */
	if (a55_mhz != 0) {
		__atomic_store_n(&pt_last_a55, a55_mhz, __ATOMIC_RELAXED);
		__atomic_fetch_add(&pt_a55_bins[a55_mhz < 1100 ? 0 : a55_mhz < 1700 ? 1 : 2], 1u, __ATOMIC_RELAXED);
	}
	if (a78_mhz != 0) {
		__atomic_store_n(&pt_last_a78, a78_mhz, __ATOMIC_RELAXED);
		__atomic_fetch_add(&pt_a78_bins[a78_mhz < 1200 ? 0 : a78_mhz < 2000 ? 1 : 2], 1u, __ATOMIC_RELAXED);
	}
}

void
hakios_pt_swap_meta(uint8_t zero_copy, uint8_t dup_sid, uint8_t same_drawn, uint8_t no_gpu)
{
	if (pt_enabled <= 0) {
		return;
	}
	if (zero_copy) __atomic_fetch_add(&pt_swap_zc, 1u, __ATOMIC_RELAXED);
	if (dup_sid) __atomic_fetch_add(&pt_swap_dup, 1u, __ATOMIC_RELAXED);
	if (same_drawn) __atomic_fetch_add(&pt_swap_same, 1u, __ATOMIC_RELAXED);
	if (no_gpu) __atomic_fetch_add(&pt_swap_nogpu, 1u, __ATOMIC_RELAXED);
}

static void
pt_emit_hist_group(const char *tag, uint32_t seconds, unsigned first, unsigned last)
{
	char line[512];
	int at = 0;

	at += snprintf(line + at, sizeof(line) - (size_t)at, "pt:%s %us:", tag, seconds);
	for (unsigned k = first; k <= last && at < (int)sizeof(line) - 64; k++) {
		struct pt_hist h;

		h.count = __atomic_exchange_n(&pt_hists[k].count, 0u, __ATOMIC_RELAXED);
		h.max_us = __atomic_exchange_n(&pt_hists[k].max_us, 0u, __ATOMIC_RELAXED);
		h.sum_us = __atomic_exchange_n(&pt_hists[k].sum_us, 0ull, __ATOMIC_RELAXED);
		for (unsigned b = 0; b < PT_BUCKETS; b++) {
			h.b[b] = __atomic_exchange_n(&pt_hists[k].b[b], 0u, __ATOMIC_RELAXED);
		}
		if (h.count == 0) {
			continue;
		}
		at += snprintf(line + at, sizeof(line) - (size_t)at, " %s(n=%u p50=%u p95=%u p99=%u max=%u)",
		    pt_names[k], h.count, pt_pct(&h, 50), pt_pct(&h, 95), pt_pct(&h, 99), h.max_us);
	}
	if (at > 16) {
		PT_LOG("%s\n", line);
	}
}

void
hakios_pt_dump(uint32_t seconds)
{
	uint32_t gf[5], a55[3], a78[3], rmax, zc, dup, same, ng;
	struct pt_stall_snap snap;
	uint32_t have_snap = 0;

	if (pt_enabled <= 0) {
		return;
	}
	pt_emit_hist_group("L1", seconds, PT_TOUCH_READ, PT_TOUCH_POST);
	pt_emit_hist_group("L3", seconds, PT_GPU_LOCK, PT_GPU_FENCE);
	pt_emit_hist_group("L4", seconds, PT_SWAP_STALE, PT_SWAP_TOTAL);
	pt_emit_hist_group("L5", seconds, PT_SETTLE, PT_VSYNC_LATE);

	for (unsigned i = 0; i < 5; i++) gf[i] = __atomic_exchange_n(&pt_gpu_freq_bins[i], 0u, __ATOMIC_RELAXED);
	for (unsigned i = 0; i < 3; i++) {
		a55[i] = __atomic_exchange_n(&pt_a55_bins[i], 0u, __ATOMIC_RELAXED);
		a78[i] = __atomic_exchange_n(&pt_a78_bins[i], 0u, __ATOMIC_RELAXED);
	}
	rmax = __atomic_exchange_n(&pt_gpu_ring_max, 0u, __ATOMIC_RELAXED);
	zc = __atomic_exchange_n(&pt_swap_zc, 0u, __ATOMIC_RELAXED);
	dup = __atomic_exchange_n(&pt_swap_dup, 0u, __ATOMIC_RELAXED);
	same = __atomic_exchange_n(&pt_swap_same, 0u, __ATOMIC_RELAXED);
	ng = __atomic_exchange_n(&pt_swap_nogpu, 0u, __ATOMIC_RELAXED);
	PT_LOG("pt:res %us: gpu(<400/4-6/7-8/>=900/off)=%u/%u/%u/%u/%u rmax=%u a55=%u/%u/%u a78=%u/%u/%u swap(zc=%u dup=%u same=%u ng=%u)\n",
	    seconds, gf[0], gf[1], gf[2], gf[3], gf[4], rmax,
	    a55[0], a55[1], a55[2], a78[0], a78[1], a78[2], zc, dup, same, ng);

	uint32_t expected = 0;
	if (__atomic_compare_exchange_n(&pt_snap_lock, &expected, 1u, 0, __ATOMIC_ACQUIRE, __ATOMIC_RELAXED)) {
		if (pt_worst.valid) {
			snap = pt_worst;
			pt_worst.valid = 0;
			pt_worst.dur_us = 0;
			have_snap = 1;
		}
		__atomic_store_n(&pt_snap_lock, 0u, __ATOMIC_RELEASE);
	}
	if (have_snap && (snap.dur_us < 200000u || snap.ts_us - pt_last_imm_us >= 5000000ull || pt_last_imm_us == 0)) {
		char tl[640];
		int at = 0;
		const char *kname = snap.kind < PT_KIND_COUNT ? pt_names[snap.kind] : "?";

		if (snap.dur_us >= 200000u) {
			pt_last_imm_us = snap.ts_us;
		}
		PT_LOG("pt:stall %s dur=%uus at=%llu arg=%u/%u hot=%d.%d cpu=%d.%d gpu=%d.%d ddr=%d.%d clk=%u/%u/%u mem=%u/%u/%uMB\n",
		    kname, snap.dur_us, (unsigned long long)snap.ts_us, snap.arg0, snap.arg1,
		    snap.sys.hot_c10 / 10, snap.sys.hot_c10 < 0 ? (-snap.sys.hot_c10 % 10) : (snap.sys.hot_c10 % 10),
		    snap.sys.cpu_c10 / 10, snap.sys.cpu_c10 < 0 ? (-snap.sys.cpu_c10 % 10) : (snap.sys.cpu_c10 % 10),
		    snap.sys.gpu_c10 / 10, snap.sys.gpu_c10 < 0 ? (-snap.sys.gpu_c10 % 10) : (snap.sys.gpu_c10 % 10),
		    snap.sys.ddr_c10 / 10, snap.sys.ddr_c10 < 0 ? (-snap.sys.ddr_c10 % 10) : (snap.sys.ddr_c10 % 10),
		    snap.sys.gpu_mhz, snap.sys.a55_mhz, snap.sys.a78_mhz,
		    snap.sys.free_mb, snap.sys.inactive_mb, snap.sys.wired_mb);
		for (unsigned i = 0; i < snap.count && at < (int)sizeof(tl) - 56; i++) {
			const struct pt_event *e = &snap.ev[i];
			int64_t rel = (int64_t)(e->ts_us - snap.ts_us);
			const char *en = e->kind < PT_KIND_COUNT ? pt_names[e->kind] : "?";

			at += snprintf(tl + at, sizeof(tl) - (size_t)at, " [%+lld:%s=%uus(%u)]",
			    (long long)rel, en, e->dur_us, e->arg0);
		}
		if (at > 0) {
			PT_LOG("pt:trail%s\n", tl);
		}
	}
}
