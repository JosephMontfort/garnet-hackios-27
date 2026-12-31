/*
 * The arithmetic of the thermal limiter (bsd/dev/board/thermal.c), apart from any hardware: what a
 * sensor's word says, how hot the phone is, how far to hold the processors back. Integers only, no
 * state; compiled by the host tests too (workbench/thermal_test.c).
 *
 * Temperatures are in tenths of a degree Celsius throughout.
 */
#ifndef _HAKIOS_THERMAL_CORE_H
#define _HAKIOS_THERMAL_CORE_H

#include <stdbool.h>
#include <stdint.h>

#define TH_NONE                 (-2730)         /* no reading */
#define TH_PLAUSIBLE_LOW        (-400)
#define TH_PLAUSIBLE_HIGH       1500

/*
 * A Qualcomm TSENS (v2) sensor's status word: the last reading in its low 12 bits, signed, in tenths of a
 * degree, and bit 21 when there is one (Linux's tsens-v2.c). TH_NONE when there is none or it cannot be
 * true (a sensor not wired up reads -273 or nonsense).
 */
#define TSENS_VALID             (1u << 21)

static inline int32_t
th_tsens_tenths(uint32_t status)
{
	int32_t tenths;

	if (!(status & TSENS_VALID)) {
		return TH_NONE;
	}
	tenths = (int32_t)(status << 20) >> 20;
	return tenths < TH_PLAUSIBLE_LOW || tenths > TH_PLAUSIBLE_HIGH ? TH_NONE : tenths;
}

/* the hottest of `n` readings (TH_NONE if none of them is one) */
static inline int32_t
th_hottest(const int32_t *tenths, unsigned n)
{
	int32_t hottest = TH_NONE;

	for (unsigned i = 0; i < n; i++) {
		if (tenths[i] != TH_NONE && tenths[i] > hottest) {
			hottest = tenths[i];
		}
	}
	return hottest;
}

/*
 * How far the processors are held back: 0 not at all, each step one row of every group's frequency
 * table lower, up to `most`. Above `trip` a step more each look; at or below `clear` a step less; in
 * between it stays (so it does not go up and down around one temperature); at `critical` all the way at
 * once. No reading at all: it stays where it is, neither more nor less. It used to be one step less, as if it
 * were cool -- but a sensor goes silent for reasons that have nothing to do with the phone being cool (a
 * TSENS controller that stops answering, sensors that read nonsense as they get hot), and taken for cool
 * that gave every row back, a step a look, to a phone that was held back because it was hot, with nothing
 * left to hold it back but the hardware's own reset. Not knowing how hot it is is no reason to let it run
 * faster: what was held back stays held back until a sensor answers again and says it has cooled.
 */
struct th_policy {
	int32_t trip, clear, critical;
};

static inline uint32_t
th_next_step(uint32_t step, uint32_t most, int32_t hottest, const struct th_policy *p)
{
	if (hottest == TH_NONE) {
		return step > most ? most : step;
	}
	if (hottest >= p->critical) {
		return most;
	}
	if (hottest >= p->trip) {
		return step < most ? step + 1 : most;
	}
	if (hottest <= p->clear && step > 0) {
		return step - 1;
	}
	return step > most ? most : step;
}

/* a group's row at `step`: its top row, so many lower, never below its floor */
static inline uint32_t
th_row(uint32_t top, uint32_t floor, uint32_t step)
{
	if (floor > top) {
		floor = top;
	}
	return top - floor < step ? floor : top - step;
}

/*
 * The panel's light is heat too (an AMOLED at full white draws more than a core): the most the backlight
 * may show at `step` of `most`, 1000 when not held back, down to `lowest` when held back all the way.
 */
static inline uint32_t
th_backlight_cap(uint32_t step, uint32_t most, uint32_t lowest)
{
	if (step == 0 || most == 0) {
		return 1000;
	}
	if (step >= most) {
		return lowest;
	}
	return 1000 - (1000 - lowest) * step / most;
}

/*
 * Multi-stage CPU / GPU / DDR hysteresis policy (thermal=3), tightened from 115405.txt
 * (where cpu=74/ddr=68 kept Stage 1 at a55=1651/a78=2112/gpu=940 for 75% of the boot and
 * battery hit 44 C / skin ~45 C with gstage stuck at 0/4).
 *
 *   Stage 0 (Normal):   CPU <= 62 C, GPU <= 56 C, DDR <= 58 C  -> 100% A55 / 100% A78 / 940 MHz GPU / bl 1000
 *   Stage 1 (Warm):     CPU >= 68 C, GPU >= 62 C, DDR >= 64 C  ->  80% A55 /  80% A78 / 734 MHz GPU / bl  900
 *   Stage 2 (Hot):      CPU >= 74 C, GPU >= 67 C, DDR >= 69 C  ->  70% A55 /  70% A78 / 600 MHz GPU / bl  800
 *   Stage 3 (Very Hot): CPU >= 79 C, GPU >= 72 C, DDR >= 74 C  ->  60% A55 /  58% A78 / 500 MHz GPU / bl  700
 *   Stage 4 (Critical): CPU >= 84 C, GPU >= 76 C, DDR >= 78 C  ->  floor   /  floor   / 345 MHz GPU / bl  550
 *
 * Hysteresis deadband is 5-7 C per stage, plus `dwell` consecutive cool looks before stepping down.
 */
#define TH_STAGE_MAX            4u
#define TH_REASON_COOL          0u
#define TH_REASON_CPU           1u
#define TH_REASON_GPU           2u
#define TH_REASON_DDR           3u
#define TH_REASON_CRIT          4u
#define TH_REASON_HOLD          5u

struct th_stage_thresholds {
	int32_t trip[TH_STAGE_MAX];     /* enter stage i+1 at or above (tenths of C) */
	int32_t clear[TH_STAGE_MAX];    /* leave stage i+1 back to i at or below (tenths of C) */
};

/* Calibrated against live Garnet Android thermal truth (idle/swipe runs 55-61.4 C CPU, 53.8-55.5 C GPU,
 * 54.6 C DDR at throttling=0; kernel trips sit at 90 C DDR / 95 C GPU / 110 C CPU) so UI bursts stay at
 * full 940 MHz GPU / 2400 MHz A78 while sustained loads still step down smoothly well below hardware limits. */
static const struct th_stage_thresholds th_garnet_cpu_thresh = {
	.trip  = { 680, 730, 780, 830 },
	.clear = { 620, 670, 720, 770 },
};

static const struct th_stage_thresholds th_garnet_gpu_thresh = {
	.trip  = { 620, 670, 720, 770 },
	.clear = { 560, 610, 660, 710 },
};

static const struct th_stage_thresholds th_garnet_ddr_thresh = {
	.trip  = { 630, 680, 730, 780 },
	.clear = { 570, 620, 670, 720 },
};

/* Target stage implied by one sensor reading with hysteresis relative to `cur`. */
static inline uint32_t
th_domain_target_stage(uint32_t cur, int32_t temp_c10, const struct th_stage_thresholds *th)
{
	uint32_t s = cur > TH_STAGE_MAX ? TH_STAGE_MAX : cur;

	if (temp_c10 == TH_NONE) {
		return s;
	}
	/* Step up immediately to the highest tripped stage (handles spikes cleanly). */
	while (s < TH_STAGE_MAX && temp_c10 >= th->trip[s]) {
		s++;
	}
	if (s > cur) {
		return s;
	}
	/* Step down at most one stage per call when strictly at or below clear. */
	if (s > 0 && temp_c10 <= th->clear[s - 1]) {
		return s - 1;
	}
	return s;
}

static inline uint32_t
th_stage_advance(uint32_t cur, uint32_t target, uint32_t *cool_looks, uint32_t dwell, bool silent_hold)
{
	if (cur > TH_STAGE_MAX) {
		cur = TH_STAGE_MAX;
	}
	if (target > TH_STAGE_MAX) {
		target = TH_STAGE_MAX;
	}
	if (target > cur) {
		*cool_looks = 0;
		/* Critical (stage 4) jumps at once; stages 1..3 rise by 1 per look to avoid harsh cliffs. */
		return target == TH_STAGE_MAX ? TH_STAGE_MAX : cur + 1;
	}
	if (target < cur && !silent_hold) {
		(*cool_looks)++;
		if (*cool_looks >= (dwell ? dwell : 1u)) {
			*cool_looks = 0;
			return cur - 1;
		}
		return cur;
	}
	*cool_looks = 0;
	return cur;
}

static inline const char *
th_stage_reason_name(uint32_t reason)
{
	switch (reason) {
	case TH_REASON_COOL: return "cool";
	case TH_REASON_CPU:  return "cpu";
	case TH_REASON_GPU:  return "gpu";
	case TH_REASON_DDR:  return "ddr";
	case TH_REASON_CRIT: return "crit";
	case TH_REASON_HOLD: return "hold";
	default:             return "none";
	}
}

/* Garnet Adreno 710 stage caps (MHz) matching live KGSL OPPs (940/734/600/500/345). */
static inline uint32_t
th_stage_gpu_mhz(uint32_t gstage, uint32_t max_mhz)
{
	static const uint32_t caps[TH_STAGE_MAX + 1] = { 940, 734, 600, 345, 295 };
	uint32_t c = caps[gstage > TH_STAGE_MAX ? TH_STAGE_MAX : gstage];

	return (max_mhz != 0 && c > max_mhz) ? max_mhz : c;
}

/*
 * Load-based GPU DVFS target frequency (MHz), bounded by thermal cap_mhz.
 * Matches Garnet KGSL idle/light/active OPPs (295 / 500 / cap up to 940 MHz).
 */
static inline uint32_t
th_gpu_dvfs_target_mhz(bool scr_off, bool active, uint64_t idle_ms, uint32_t cap_mhz)
{
	uint32_t cap = cap_mhz < 295u ? 295u : cap_mhz;

	if (scr_off) {
		return 295u;
	}
	if (active || idle_ms < 250u) {
		return cap;
	}
	if (idle_ms < 1000u) {
		return cap < 500u ? cap : 500u;
	}
	return 295u;
}

/* CPU cluster frequency ceiling (% of top) for stage 0..4 (stage 4 uses board floor_row). */
static inline uint32_t
th_stage_cpu_pct(unsigned group, uint32_t stage)
{
	static const uint32_t pct_a55[TH_STAGE_MAX + 1] = { 100, 84, 72, 58, 0 };
	static const uint32_t pct_a78[TH_STAGE_MAX + 1] = { 100, 82, 70, 56, 0 };
	uint32_t s = stage > TH_STAGE_MAX ? TH_STAGE_MAX : stage;

	return group == 0 ? pct_a55[s] : pct_a78[s];
}

static inline uint32_t
th_stage_bl_cap(uint32_t stage)
{
	static const uint32_t caps[TH_STAGE_MAX + 1] = { 1000, 900, 800, 700, 550 };

	return caps[stage > TH_STAGE_MAX ? TH_STAGE_MAX : stage];
}

#endif /* _HAKIOS_THERMAL_CORE_H */
