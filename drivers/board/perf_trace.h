/*
 * Lock-free, zero-allocation, low-overhead L1-L6 rendering bottleneck telemetry
 * and worst-stall flight recorder.
 *
 * Hot path: 1 timestamp read + 1 relaxed atomic add + 3 struct stores (~20 ns),
 * zero mutexes, zero allocations, zero UART printing inside frames.
 * Controlled via boot-arg perf_trace=0 (default 1: enabled).
 * Dumped every cputop window (default 10 s) by drivers/board/cputop.c.
 */
#ifndef HAKIOS_PERF_TRACE_H
#define HAKIOS_PERF_TRACE_H

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

enum pt_kind {
	PT_TOUCH_READ = 0,   /* L1: ft3683g SPI/GPI read duration */
	PT_TOUCH_GAP,        /* L1: active inter-sample gap */
	PT_TOUCH_POST,       /* L1: input.c touch_post enqueue */
	PT_GPU_LOCK,         /* L3: BoardGPU submit wait for gGPULock */
	PT_GPU_SHOWN,        /* L3: BoardGPU wait for shownReading */
	PT_GPU_FAIR,         /* L3: BoardGPU fair wait */
	PT_GPU_FLUSH,        /* L3: BoardGPU dc civac flush (arg0=KB) */
	PT_GPU_KICK,         /* L3: BoardGPU adreno submit ring kick */
	PT_GPU_WAIT,         /* L3: BoardGPU gpuWait total duration */
	PT_GPU_FENCE,        /* L3: adreno AON GPU execution duration */
	PT_SWAP_STALE,       /* L4: FB show() wait for newer drawn fence */
	PT_SWAP_GPU,         /* L4: FB show() wait for GPU fence complete */
	PT_SWAP_COPY,        /* L4: FB flipCopyToSplash duration */
	PT_SWAP_TOTAL,       /* L4: FB show() total duration */
	PT_SETTLE,           /* L5: FB flipSettle() CTL_FLUSH wait */
	PT_VSYNC_INTF,       /* L5: INTF1 hardware frame period delta */
	PT_VSYNC_LATE,       /* L5: vsync() notification lateness */
	PT_KIND_COUNT
};

#define PT_BUCKETS 10  /* <=100us, <=500us, <=1ms, <=2ms, <=4ms, <=8.3ms, <=16.7ms, <=33ms, <=100ms, >100ms */

struct pt_event {
	uint64_t ts_us;
	uint32_t dur_us;
	uint32_t arg0;
	uint32_t arg1;
	uint16_t kind;
	uint16_t flags;
};

struct pt_sys_snap {
	int32_t  hot_c10;
	int32_t  cpu_c10;
	int32_t  gpu_c10;
	int32_t  ddr_c10;
	uint32_t gpu_mhz;
	uint32_t a55_mhz;
	uint32_t a78_mhz;
	uint32_t free_mb;
	uint32_t inactive_mb;
	uint32_t wired_mb;
	uint32_t ddr_vote;
};

#if defined(__APPLE__) || defined(HAKIOS_PERF_TRACE_IMPL)
void hakios_pt_init(void);
void hakios_pt_record(enum pt_kind kind, uint32_t dur_us, uint32_t arg0, uint32_t arg1, uint16_t flags);
void hakios_pt_gpu_freq(uint32_t mhz, uint32_t ring_depth);
void hakios_pt_cpu_residency(uint32_t a55_mhz, uint32_t a78_mhz);
void hakios_pt_swap_meta(uint8_t zero_copy, uint8_t dup_sid, uint8_t same_drawn, uint8_t no_gpu);
void hakios_pt_dump(uint32_t seconds);
#else
static inline void hakios_pt_init(void) {}
static inline void hakios_pt_record(enum pt_kind kind, uint32_t dur_us, uint32_t arg0, uint32_t arg1, uint16_t flags)
{
	(void)kind; (void)dur_us; (void)arg0; (void)arg1; (void)flags;
}
static inline void hakios_pt_gpu_freq(uint32_t mhz, uint32_t ring_depth)
{
	(void)mhz; (void)ring_depth;
}
static inline void hakios_pt_cpu_residency(uint32_t a55_mhz, uint32_t a78_mhz)
{
	(void)a55_mhz; (void)a78_mhz;
}
static inline void hakios_pt_swap_meta(uint8_t zero_copy, uint8_t dup_sid, uint8_t same_drawn, uint8_t no_gpu)
{
	(void)zero_copy; (void)dup_sid; (void)same_drawn; (void)no_gpu;
}
static inline void hakios_pt_dump(uint32_t seconds) { (void)seconds; }
#endif

#ifdef __cplusplus
}
#endif

#endif /* HAKIOS_PERF_TRACE_H */
