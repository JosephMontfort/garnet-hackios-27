/* Host unit test for drivers/board/perf_trace.c: histograms, residency, worst-stall flight recorder. */
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define HAKIOS_PERF_TRACE_IMPL 1
#define HAKIOS_PERF_TRACE_HOST 1
#include "board/perf_trace.h"

static uint64_t g_now_us = 1000000;
static char g_log[8192];
static size_t g_log_len;

uint64_t pt_host_now_us(void) { return g_now_us += 100; }
void pt_host_log(const char *fmt, ...) {
	va_list ap;
	va_start(ap, fmt);
	int n = vsnprintf(g_log + g_log_len, sizeof(g_log) - g_log_len, fmt, ap);
	va_end(ap);
	if (n > 0) g_log_len += (size_t)n;
}
void pt_host_sys_snap(struct pt_sys_snap *out) {
	memset(out, 0, sizeof(*out));
	out->hot_c10 = 875; out->cpu_c10 = 875; out->gpu_c10 = 642; out->ddr_c10 = 791;
	out->gpu_mhz = 940; out->free_mb = 28; out->inactive_mb = 350; out->wired_mb = 1600;
}

#include "board/perf_trace.c"

static int fails;
#define CHECK(c, msg) do { if (!(c)) { fprintf(stderr, "FAIL: %s\n", msg); fails++; } } while (0)

int main(void) {
	hakios_pt_init();
	hakios_pt_cpu_residency(1958, 2400);
	hakios_pt_cpu_residency(0, 2400);
	for (int i = 0; i < 20; i++) {
		hakios_pt_record(PT_TOUCH_READ, 450, (uint32_t)i, 0, 0);
		hakios_pt_record(PT_GPU_FLUSH, 250, 5120, 120, 0);
	}
	hakios_pt_record(PT_SWAP_TOTAL, 245000, 99, 18, 0);
	hakios_pt_record(PT_GPU_FENCE, 62000, 42, 0, 0);
	hakios_pt_gpu_freq(940, 12);
	hakios_pt_gpu_freq(345, 3);
	hakios_pt_swap_meta(0, 1, 1, 0);
	hakios_pt_dump(10);

	CHECK(strstr(g_log, "pt:L1 10s: tch_rd(n=20") != NULL, "L1 touch histogram");
	CHECK(strstr(g_log, "pt:L3 10s: gpu_flsh(n=20") != NULL, "L3 flush histogram");
	CHECK(strstr(g_log, "pt:L4 10s: swp_tot(n=1") != NULL && strstr(g_log, "max=245000") != NULL, "L4 swap max");
	CHECK(strstr(g_log, "pt:res 10s: gpu(<400/4-6/7-8/>=900/off)=1/0/0/1/0 rmax=12 a55=0/0/1 a78=0/0/2") != NULL, "GPU/CPU residency skips 0 MHz & ring max");
	CHECK(strstr(g_log, "swap(zc=0 dup=1 same=1 ng=0)") != NULL, "swap meta counters");
	CHECK(strstr(g_log, "pt:stall swp_tot dur=245000us") != NULL, "worst-stall flight recorder");
	CHECK(strstr(g_log, "hot=87.5 cpu=87.5 gpu=64.2 ddr=79.1 clk=940/1958/2400") != NULL, "stall snapshot temps/clocks");
	CHECK(strstr(g_log, "pt:trail") != NULL && strstr(g_log, "swp_tot=245000us") != NULL, "chronological trail");

	g_log_len = 0; g_log[0] = 0;
	hakios_pt_dump(10);
	CHECK(strstr(g_log, "pt:stall") == NULL, "stall snapshot cleared after dump");

	if (fails) return 1;
	printf("perf_trace_test: all checks passed\n");
	return 0;
}
