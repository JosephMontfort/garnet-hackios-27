/*
 * Keeping the phone from getting hot, for any device of the Qualcomm kind: one driver; what differs
 * between devices is the board's data (board/board.h: thermal { } of arch/arm64/boot/dts/NAME/board.dts, thermal { } and
 * cpufreq { } of its SoC's file), and the arithmetic is board/thermal_core.h (tested on the host:
 * workbench/thermal_test.c, and the driver itself: workbench/thermal_driver_test.c).
 *
 * Every second the SoC's temperature sensors are read (every TSENS controller, every sensor that has a
 * reading: Linux's tsens-v2.c; read only, never written), and from the hottest of them:
 *
 *   - the processors: each group's (EPSS or OSM domain's: board/cpufreq_hw.h) frequency row is held back one row a second while the
 *     hottest is at or above th_trip, given back one row a second at or below th_clear, all the way down
 *     to the group's floor at once at th_critical. Never above the row the group was at when this started
 *     (cpufreq=1 raises them first; without it nothing is ever raised here), never below its floor (the
 *     first row at the profile's floor_mhz: the interface must stay usable);
 *   - the panel's light: hakios_backlight_set_cap(), from full when nothing is held back down to 60%
 *     when everything is (an AMOLED at full white is heat as well), as an iPhone dims when hot.
 *
 * At the run's end the rows are given back, so the loader is not left slow.
 *
 * And every look a line, "tl: h at US hottest TENTHS sensor N limit MHz,... asked MHz,... gpu MHz": the
 * hottest sensor; each group's frequency as the hardware allows it now (EPSS's DOMAIN_STATE, the OSM's current vote: the limit its
 * own LMh, the SoC's limits-management hardware, sets when hot -- below the row asked for when it throttles,
 * whatever this driver does) and as asked (PERF_STATE's row); and the GPU's core clock as the SoC's frequency
 * counter measures it (hakios_adreno_core_mhz(); 0 while the GPU is not up). A frame rate that drops as the
 * phone warms is then told apart from one that is slow by itself (darwin/tools/frames.py shows them per gesture).
 *
 * Boot-args:
 *   thermal=0          off: nothing read
 *   thermal=1          (the default) looking only: a "tl: h" line a look, the hottest reading logged every
 *                      ten seconds, nothing written
 *   thermal=2          held back as above
 *   thermal=3          multi-stage CPU/GPU/DDR hysteresis (garnet SM7435) + GPU PLL scaling
 *   th_trip=N th_clear=N th_critical=N   in tenths of a degree (default 700, 620, 950; mode 2)
 *   th_period_ms=N     how often it looks (default 1000)
 *   th_dwell=N         consecutive cool looks before stepping down in mode 3 (default 2)
 *   th_gpu=0           disable GPU PLL scaling in mode 3 / screen-off idle (default 1)
 *   screen_idle=0      disable immediate CPU/GPU idle drop when screen turns off (default 1)
 *
 * sysctl hw.thermal: hottest (tenths of a degree), step and most (how far held back, of how far it can
 * be), trip, clear, critical (root may change them while it runs: tuning without a new kernel; each 0 to 125.0 C,
 * and while the three are out of order the last policy that was in order stays in force).
 *
 * A SoC without EPSS whose firmware has SCMI performance domains (SM8845: scmi_perf=2) is held back the
 * same way, a domain's levels standing for the rows, from the highest the firmware allows down to the
 * level the domain was found at.
 *
 * Adding a device: the TSENS controllers ("tsens_tm_physical") and the frequency block ("cpufreq-hw") in its
 * SoC's file, the floors in its board file. GPU frequency is not touched here: the GPU's speed belongs to
 * its GMU (bsd/dev/board/adreno.c, boot-arg adreno_speed); hakios_thermal_step() tells it how far to go.
 */
#include <kern/clock.h>
#include <kern/sched_prim.h>
#include <kern/thread.h>
#include <libkern/libkern.h>
#include <mach/mach_types.h>
#include <machine/machine_routines.h>
#include <pexpert/pexpert.h>
#include <sys/errno.h>
#include <sys/sysctl.h>
#include <sys/systm.h>

#include "kernel.h"
#include "board.h"
#include "cpufreq_hw.h"
#include "thermal_core.h"
#include "log.h"

extern void hakios_backlight_set_cap(uint32_t level);
extern uint32_t hakios_cpufreq_top_row(uint32_t domain);    /* board/cpufreq.c */
extern void hakios_tl(const char *format, ...) __printflike(1, 2);
extern uint32_t hakios_adreno_core_mhz(void);
extern uint32_t hakios_adreno_core_mhz_brief(void);
extern bool hakios_cpu_measure_mhz(uint32_t *a55_mhz, uint32_t *a78_mhz, uint32_t *l3_mhz);
extern bool hakios_gpu_temp_tenths(int32_t out[2]);
extern int hakios_scmi_perf_domain(unsigned domain, uint32_t *found, uint32_t *top);
extern int hakios_scmi_perf_set(unsigned domain, uint32_t level);
#if defined(__APPLE__)
extern void hakios_cpufreq_screen_idle(bool idle) __attribute__((weak_import));
extern void hakios_ddr_screen_idle(bool idle) __attribute__((weak_import));
extern uint64_t hakios_adreno_last_submit_at(void) __attribute__((weak_import));
extern uint32_t hakios_cpufreq_group_mhz(uint32_t domain) __attribute__((weak_import));
extern bool hakios_adreno_set_core_mhz(uint32_t mhz) __attribute__((weak_import));
extern uint32_t hakios_adreno_boot_mhz(void) __attribute__((weak_import));
extern uint32_t hakios_backlight_power_state(void) __attribute__((weak_import));
#else
extern void hakios_cpufreq_screen_idle(bool idle);
extern void hakios_ddr_screen_idle(bool idle) __attribute__((weak));
extern uint64_t hakios_adreno_last_submit_at(void) __attribute__((weak));
extern uint32_t hakios_cpufreq_group_mhz(uint32_t domain);
extern bool hakios_adreno_set_core_mhz(uint32_t mhz);
extern uint32_t hakios_adreno_boot_mhz(void);
extern uint32_t hakios_backlight_power_state(void);
#endif

#define say hakios_say

/* ---- what differs between devices: the board's data (board/board.h) -------------------------------- */

#define TH_CONTROLLERS          HAKIOS_TSENS_MAX        /* a SoC has up to so many TSENS controllers ... */
#define TH_SENSORS              16              /* ... of up to 16 sensors each */
#define TH_DOMAINS              HAKIOS_CPU_GROUPS       /* the groups of cores, at most (the board says how many) */

#define TSENS_STATUS(sensor)    (0xa0 + 4 * (sensor))
static const struct cpufreq_hw_layout *layout = &cpufreq_hw_layouts[HAKIOS_CPUFREQ_EPSS];  /* (the board's, at the start) */

static const struct hakios_board *this_board;      /* (hakios_board(), looked up once) */
static uint32_t mode = 1;
static struct th_policy policy = { 700, 620, 950 };
/*
 * The policy the thread holds to: the last one that was in order (clear < trip < critical). root may tune the three
 * in any order -- a trip lowered before its clear is, for a moment, under it -- and meanwhile the last good one
 * stays in force rather than a muddle of both.
 */
static struct th_policy in_force = { 700, 620, 950 };
/* No threshold above this, from a boot-arg or from root: the critical step is what keeps a phone that runs away
 * from cooking itself, and a critical of 150 C would be none (silicon's junction limit is about 125 C). */
#define TH_THRESHOLD_MOST       1250
static vm_offset_t tsens[TH_CONTROLLERS], epss[TH_DOMAINS];
static uint32_t top_row[TH_DOMAINS], floor_row[TH_DOMAINS], row_now[TH_DOMAINS];
static unsigned groups;                         /* how many groups of cores the board has */
static bool scmi;                               /* the groups are SCMI performance domains (no EPSS) */
static volatile int32_t hottest = TH_NONE;
static volatile uint32_t step, most;
static volatile uint32_t th_stage, th_gstage;     /* mode 3 CPU/DDR and GPU stages (0..TH_STAGE_MAX) */
static uint32_t th_cool_looks, th_gcool_looks;
static uint32_t th_dwell = 2;                   /* boot-arg th_dwell=N (1..20) */
static uint32_t th_gpu_en = 1;                  /* boot-arg th_gpu=0 disables GPU PLL scaling */
static uint32_t screen_idle_en = 1;             /* boot-arg screen_idle=0 disables screen-off idle */
static volatile uint32_t screen_power = 1;      /* 0 OFF, 1 ON, 2 DIM */
static uint32_t target_gpu_cap_mhz = 940;
static uint32_t last_gpu_cap_mhz;
static uint32_t stage_cap_row[TH_DOMAINS];
static uint32_t screen_transitions;

#define HAKIOS_MMIO_SYNC
#include "mmio.h"

/* the rows of the board's groups, as text: "8 8 8" */
static const char *
rows_text(const uint32_t *rows, char *text, size_t size)
{
	size_t at = 0;

	text[0] = 0;
	for (unsigned d = 0; d < groups && at < size; d++) {
		at += (size_t)snprintf(text + at, size - at, "%s%u", d ? " " : "", rows[d]);
	}
	return text;
}

/*
 * tenths of a degree as text, "72.0" or "-0.5": the sign said by itself, as the tenths alone would lose it between 0 and -1 C
 * (-5 tenths divided by ten is 0, and "0.5" is warm where -0.5 is a phone left out in the frost)
 */
static const char *
tenths_text(int32_t t, char *text, size_t size)
{
	snprintf(text, size, "%s%d.%d", t < 0 ? "-" : "", t / 10 < 0 ? -(t / 10) : t / 10, t % 10 < 0 ? -(t % 10) : t % 10);
	return text;
}

/*
 * The sensors that have had a reading at some look. One of them silent now (no reading in four tries) is not a sensor
 * that is not wired up: it is one whose temperature is not known this look -- and it may well be the hottest, the one
 * the phone was held back for. Its silence is no reason to give anything back (th_thread).
 */
static bool answered[TH_CONTROLLERS * TH_SENSORS];

/*
 * the hottest reading of every sensor of every controller, and which it is (controller * 16 + sensor); `*silent`: how many
 * of the sensors that answered at an earlier look have no reading now
 */
static int32_t last_cpu_hot = TH_NONE, last_gpu_hot = TH_NONE, last_ddr_t = TH_NONE;
static uint32_t last_gpu_mhz;

static int32_t
read_hottest(unsigned *which, unsigned *silent)
{
	int32_t readings[TH_CONTROLLERS * TH_SENSORS], hot;
	int32_t cpu_hot = TH_NONE, gpu_hot = TH_NONE, ddr_t = TH_NONE;
	unsigned n = 0;

	*silent = 0;

	for (unsigned c = 0; c < TH_CONTROLLERS; c++) {
		for (unsigned s = 0; s < TH_SENSORS; s++) {
			int32_t t = TH_NONE;

			/* a sensor caught between two readings has none for a moment: asked again */
			for (unsigned again = 0; tsens[c] != 0 && again < 4 && t == TH_NONE; again++) {
				t = th_tsens_tenths(rd(tsens[c] + TSENS_STATUS(s)));
			}
			if (t != TH_NONE) {
				answered[n] = true;
				/* Garnet (SM7435) live DT sensor map:
				 *   tsens0 (0xc263000): 1..4 cpu-0-*, 9 ddr
				 *   tsens1 (0xc265000): 1..2 cpuss-0..1, 3..10 cpu-1-*, 11..12 gpuss-0..1 */
				if (this_board != NULL && this_board->thermal.tsens[0] == 0x0c263000u &&
				    this_board->thermal.tsens[1] == 0x0c265000u) {
					if ((c == 0 && s >= 1 && s <= 4) || (c == 1 && s >= 1 && s <= 10)) {
						if (cpu_hot == TH_NONE || t > cpu_hot) {
							cpu_hot = t;
						}
					} else if (c == 1 && (s == 11 || s == 12)) {
						if (gpu_hot == TH_NONE || t > gpu_hot) {
							gpu_hot = t;
						}
					} else if (c == 0 && s == 9) {
						ddr_t = t;
					}
				}
			} else if (answered[n]) {
				(*silent)++;
			}
			readings[n++] = t;
		}
	}
	if (gpu_hot == TH_NONE) {
		int32_t gp[2];

		if (hakios_gpu_temp_tenths(gp)) {
			gpu_hot = gp[0] >= gp[1] ? gp[0] : gp[1];
		}
	}
	last_cpu_hot = cpu_hot;
	last_gpu_hot = gpu_hot;
	last_ddr_t = ddr_t;
	hot = th_hottest(readings, n);
	*which = 0;
	for (unsigned i = 0; i < n && hot != TH_NONE; i++) {
		if (readings[i] == hot) {
			*which = i;
			break;
		}
	}
	return hot;
}

/* a row's frequency in a group's table, in MHz */
static uint32_t
row_mhz(unsigned d, uint32_t row)
{
	return cpufreq_hw_khz(rd(epss[d] + cpufreq_hw_row(layout, row))) / 1000;
}

/* the line of this look: the hottest, each group's frequency allowed and asked, the GPU's */
static void
tell_look(int32_t t, unsigned which)
{
	char limits[48] = "", asked[48] = "";
	size_t al = 0, aa = 0;
	uint64_t now_ns;

	for (unsigned d = 0; d < groups && epss[d] != 0; d++) {
		al += (size_t)snprintf(limits + al, sizeof(limits) - al, "%s%u", d ? "," : "", CPUFREQ_HW_XO_KHZ * (rd(epss[d] + layout->limit) & layout->limit_mask) / 1000);
		aa += (size_t)snprintf(asked + aa, sizeof(asked) - aa, "%s%u", d ? "," : "", row_mhz(d, rd(epss[d] + layout->perf_state)));
	}
	absolutetime_to_nanoseconds(mach_absolute_time(), &now_ns);
	hakios_tl("tl: h at %llu hottest %d sensor %u limit %s asked %s gpu %u\n", now_ns / 1000, t, which,
	    limits[0] ? limits : "-", asked[0] ? asked : "-", last_gpu_mhz);
}

/* a group's frequency table: its top row and the first row at or above its floor */
static void
read_table(unsigned d)
{
	uint32_t top_khz = 0, last = 0;

	floor_row[d] = UINT32_MAX;
	for (uint32_t row = 0; row < CPUFREQ_HW_ROWS; row++) {
		uint32_t khz = cpufreq_hw_khz(rd(epss[d] + cpufreq_hw_row(layout, row)));

		if (row > 0 && khz <= top_khz) {
			break;                  /* the table ends by repeating its last row */
		}
		top_khz = khz;
		last = row;
		if (floor_row[d] == UINT32_MAX && khz >= this_board->thermal.floor_mhz[d] * 1000) {
			floor_row[d] = row;
		}
	}
	/*
	 * never above where cpufreq=1 raised the group (not where the governor has it this instant: that latched the A55s at
	 * 1113 MHz), or, not raised, where it is now: this only holds back, it does not raise -- nor past the table's last row,
	 * whatever the register reads (Linux's qcom_cpufreq_get_freq() bounds it the same way); the rows written are between
	 * the floor and this one
	 */
	const uint32_t raised = hakios_cpufreq_top_row(d);

	top_row[d] = row_now[d] = MIN(raised != UINT32_MAX ? raised : rd(epss[d] + layout->perf_state), last);
	if (floor_row[d] == UINT32_MAX || floor_row[d] > top_row[d]) {
		floor_row[d] = top_row[d];
	}
}

static uint32_t
stage_row_for_pct(unsigned d, uint32_t pct)
{
	if (pct == 0 || d >= groups || epss[d] == 0) {
		return floor_row[d];
	}
	if (pct >= 100) {
		return top_row[d];
	}
	uint32_t top_khz = cpufreq_hw_khz(rd(epss[d] + cpufreq_hw_row(layout, top_row[d])));
	uint32_t want_khz = (uint32_t)((uint64_t)top_khz * pct / 100u);
	uint32_t pick = floor_row[d];

	for (uint32_t r = floor_row[d]; r <= top_row[d]; r++) {
		uint32_t khz = cpufreq_hw_khz(rd(epss[d] + cpufreq_hw_row(layout, r)));

		if (khz <= want_khz) {
			pick = r;
		} else {
			break;
		}
	}
	return pick;
}

static void
apply_stage_caps(uint32_t cstage, uint32_t gstage, bool scr_off)
{
	uint32_t max_gpu = (hakios_adreno_boot_mhz != NULL) ? hakios_adreno_boot_mhz() : 0;
	uint32_t gpu_mhz = th_stage_gpu_mhz(gstage, max_gpu);
	uint32_t bl_cap = th_stage_bl_cap(cstage > gstage ? cstage : gstage);

	for (unsigned d = 0; d < TH_DOMAINS; d++) {
		if (d < groups && epss[d] != 0) {
			uint32_t row = stage_row_for_pct(d, th_stage_cpu_pct(d, cstage));

			stage_cap_row[d] = row;
			if (!scr_off && row != row_now[d]) {
				wr(epss[d] + layout->perf_state, row);
				row_now[d] = row;
			}
		} else if (d < groups && scmi) {
			uint32_t span = top_row[d] > floor_row[d] ? top_row[d] - floor_row[d] : 0;
			uint32_t drop = span * cstage / TH_STAGE_MAX;
			uint32_t row = top_row[d] - drop;

			stage_cap_row[d] = row;
			if (!scr_off && row != row_now[d] && hakios_scmi_perf_set(d, row) == 0) {
				row_now[d] = row;
			}
		}
	}
	target_gpu_cap_mhz = gpu_mhz;
	if (th_gpu_en && !scr_off && hakios_adreno_set_core_mhz != NULL && gpu_mhz != last_gpu_cap_mhz) {
		/* Always enforce downward thermal clamps immediately; when cooling, let GPU DVFS raise on demand. */
		if (gpu_mhz < last_gpu_cap_mhz || last_gpu_cap_mhz == 0 || hakios_adreno_last_submit_at == NULL) {
			if (hakios_adreno_set_core_mhz(gpu_mhz)) {
				last_gpu_cap_mhz = gpu_mhz;
			}
		} else {
			last_gpu_cap_mhz = gpu_mhz;
		}
	}
	hakios_backlight_set_cap(bl_cap);
}

static void
apply(uint32_t s)
{
	for (unsigned d = 0; d < TH_DOMAINS; d++) {
		uint32_t row = th_row(top_row[d], floor_row[d], s);

		if (d < groups && scmi && row != row_now[d]) {
			if (hakios_scmi_perf_set(d, row) == 0) {
				row_now[d] = row;
			}
		} else if (epss[d] != 0 && row != row_now[d]) {
			wr(epss[d] + layout->perf_state, row);
			row_now[d] = row;
		}
	}
	hakios_backlight_set_cap(th_backlight_cap(s, most, 600));
}

#define PERIOD_MS       1000
static uint32_t period_ms = PERIOD_MS;          /* boot-arg th_period_ms (100 to 10000) */

static int poke;

static void
th_thread(__unused void *argument, __unused wait_result_t result)
{
	uint32_t looks = 0, said_step = 0;
	bool held_for_silence = false;          /* (said once each time it begins) */

	for (;;) {
		unsigned which = 0, silent = 0;
		int32_t t = read_hottest(&which, &silent);

		hottest = t;
		tell_look(t, which);
		if (mode == 2) {
			/*
			 * applied at every look, not only when the step changes: apply() writes only the groups that are not
			 * where the step puts them, so a level the firmware refused (an SCMI channel busy, a call that timed
			 * out) is asked for again at the next look -- a step held at the critical temperature is not lost to
			 * one failed call
			 */
			struct th_policy now = policy;
			uint32_t next;

			if (now.clear < now.trip && now.trip < now.critical) {
				in_force = now;
			}
			next = th_next_step(step, most, t, &in_force);
			if (silent != 0 && next < step) {
				if (!held_for_silence) {
					say("thermal: %u sensor%s that answered before %s silent: held back %u of %u, nothing given back until "
					    "every one answers again\n", silent, silent == 1 ? "" : "s", silent == 1 ? "is" : "are", step, most);
				}
				held_for_silence = true;
				next = step;
			} else if (silent == 0) {
				held_for_silence = false;
			}
			step = next;
			if (screen_power != 0) {
				apply(step);
			}
			if (step != said_step) {
				char rows[48], degrees[16];

				say("thermal: %s C: held back %u of %u (rows %s)\n", tenths_text(t, degrees, sizeof(degrees)),
				    step, most, rows_text(row_now, rows, sizeof(rows)));
				said_step = step;
			}
		} else if (mode >= 3) {
			/* Multi-stage CPU / GPU / DDR hysteresis with separate GPU thermal domain. */
			int32_t cpu_t = last_cpu_hot != TH_NONE ? last_cpu_hot : t;
			int32_t gpu_t = last_gpu_hot;
			int32_t ddr_t = last_ddr_t;
			uint32_t old_s = th_stage, old_gs = th_gstage;
			uint32_t t_cpu = th_domain_target_stage(old_s, cpu_t, &th_garnet_cpu_thresh);
			uint32_t t_ddr = th_domain_target_stage(old_s, ddr_t, &th_garnet_ddr_thresh);
			uint32_t t_gpu = th_domain_target_stage(old_gs, gpu_t, &th_garnet_gpu_thresh);
			uint32_t t_sys = t_cpu >= t_ddr ? t_cpu : t_ddr;
			uint32_t reason = TH_REASON_COOL;
			bool scr_off = (screen_power == 0);

			/* Couple GPU stage to system stage: shared SoC/DDR heat warms the battery even when gpu sensor reads lower. */
			if (t_sys > t_gpu) {
				t_gpu = t_sys;
			}
			if (t != TH_NONE && t >= in_force.critical) {
				t_sys = TH_STAGE_MAX;
				t_gpu = TH_STAGE_MAX;
				reason = TH_REASON_CRIT;
			} else if (t_sys > old_s) {
				reason = (t_ddr > t_cpu) ? TH_REASON_DDR : TH_REASON_CPU;
			} else if (t_gpu > old_gs) {
				reason = TH_REASON_GPU;
			}
			if (silent != 0) {
				if (!held_for_silence) {
					say("thermal: %u sensor%s silent: holding stage=%u/4 gstage=%u/4\n",
					    silent, silent == 1 ? "" : "s", old_s, old_gs);
				}
				held_for_silence = true;
			} else {
				held_for_silence = false;
			}
			uint32_t next_s = th_stage_advance(old_s, t_sys, &th_cool_looks, th_dwell, silent != 0);
			uint32_t next_gs = th_stage_advance(old_gs, t_gpu, &th_gcool_looks, th_dwell, silent != 0);

			th_stage = next_s;
			th_gstage = next_gs;
			/* Mirror stage onto legacy hw.thermal.step for existing tools/scripts. */
			step = most > 0 ? (next_s * most / TH_STAGE_MAX) : 0;
			apply_stage_caps(next_s, next_gs, scr_off);
			if (next_s != old_s || next_gs != old_gs) {
				char dc[16], dg[16], dd[16];
				const char *dir = (next_s > old_s || next_gs > old_gs) ? "UP" :
				    (next_s == 0 && next_gs == 0) ? "CLEAR" : "DOWN";
				uint32_t a55_lim = (groups > 0 && epss[0] != 0) ? row_mhz(0, stage_cap_row[0]) : 0;
				uint32_t a78_lim = (groups > 1 && epss[1] != 0) ? row_mhz(1, stage_cap_row[1]) : 0;

				if (next_s != old_s && next_s < old_s) {
					reason = TH_REASON_COOL;
				} else if (next_gs != old_gs && next_gs < old_gs && reason != TH_REASON_CPU && reason != TH_REASON_DDR) {
					reason = TH_REASON_COOL;
				}
				say("thermal: stage %s %u->%u gstage %u->%u (cpu=%sC gpu=%sC ddr=%sC) "
				    "limit a55=%uMHz a78=%uMHz gpu=%uMHz bl=%u reason=%s%s\n",
				    dir, old_s, next_s, old_gs, next_gs,
				    cpu_t != TH_NONE ? tenths_text(cpu_t, dc, sizeof(dc)) : "-",
				    gpu_t != TH_NONE ? tenths_text(gpu_t, dg, sizeof(dg)) : "-",
				    ddr_t != TH_NONE ? tenths_text(ddr_t, dd, sizeof(dd)) : "-",
				    a55_lim, a78_lim, target_gpu_cap_mhz,
				    th_stage_bl_cap(next_s > next_gs ? next_s : next_gs),
				    th_stage_reason_name(reason),
				    scr_off ? " scr=OFF" : "");
				said_step = step;
			}
		}
		if (looks++ % 10 == 0) {
			char deg_hot[16], deg_cpu[16], deg_gpu[16], deg_ddr[16];
			uint32_t a55_mhz = 0, a78_mhz = 0;
			const char *scr_s = screen_power == 0 ? "OFF" : (screen_power == 2 ? "DIM" : "ON");

			/* Measure actual 3D core + CPU cluster clocks once per 10 s (~2 ms brief window each). */
			last_gpu_mhz = hakios_adreno_core_mhz_brief();
			if (hakios_cpu_measure_mhz(&a55_mhz, &a78_mhz, NULL)) {
				say("thermal: hottest sensor %s C%s [cpu=%sC gpu=%sC ddr=%sC gpu_mhz=%u a55_mhz=%u a78_mhz=%u stage=%u/4 gstage=%u/4 scr=%s]\n",
				    tenths_text(t, deg_hot, sizeof(deg_hot)),
				    mode >= 2 ? "" : " (thermal=1: looking only)",
				    last_cpu_hot != TH_NONE ? tenths_text(last_cpu_hot, deg_cpu, sizeof(deg_cpu)) : "-",
				    last_gpu_hot != TH_NONE ? tenths_text(last_gpu_hot, deg_gpu, sizeof(deg_gpu)) : "-",
				    last_ddr_t != TH_NONE ? tenths_text(last_ddr_t, deg_ddr, sizeof(deg_ddr)) : "-",
				    last_gpu_mhz, a55_mhz, a78_mhz, th_stage, th_gstage, scr_s);
			} else {
				say("thermal: hottest sensor %s C%s [cpu=%sC gpu=%sC ddr=%sC gpu_mhz=%u stage=%u/4 gstage=%u/4 scr=%s]\n",
				    tenths_text(t, deg_hot, sizeof(deg_hot)),
				    mode >= 2 ? "" : " (thermal=1: looking only)",
				    last_cpu_hot != TH_NONE ? tenths_text(last_cpu_hot, deg_cpu, sizeof(deg_cpu)) : "-",
				    last_gpu_hot != TH_NONE ? tenths_text(last_gpu_hot, deg_gpu, sizeof(deg_gpu)) : "-",
				    last_ddr_t != TH_NONE ? tenths_text(last_ddr_t, deg_ddr, sizeof(deg_ddr)) : "-",
				    last_gpu_mhz, th_stage, th_gstage, scr_s);
			}
		}
		assert_wait_timeout(&poke, THREAD_UNINT, period_ms, NSEC_PER_MSEC);
		thread_block(THREAD_CONTINUE_NULL);
	}
}

uint32_t hakios_thermal_gpu_cap_mhz(void);
uint32_t
hakios_thermal_gpu_cap_mhz(void)
{
	if (screen_power == 0) {
		return 295u;
	}
	return target_gpu_cap_mhz;
}

/* how far the processors are held back now, 0 to `*of` (for the GPU's driver, should it want to follow) */
uint32_t
hakios_thermal_step(uint32_t *of)
{
	if (of != NULL) {
		*of = most;
	}
	return step;
}

/*
 * Direct screen-off/on hook from hw.backlight.power (drivers/board/backlight.c): zero polling.
 * 0 = OFF (immediate safe idle CPU/GPU), 1 = ON (immediate boost restore), 2 = DIM.
 */
void hakios_thermal_screen_state(uint32_t pwr);
void
hakios_thermal_screen_state(uint32_t pwr)
{
	uint64_t t0, t1, ns = 0;
	uint32_t a55 = 0, a78 = 0, gpu_mhz = 0;

	screen_power = pwr > 2 ? 1 : pwr;
	screen_transitions++;
	if (!screen_idle_en || mode < 2) {
		return;
	}
	t0 = mach_absolute_time();
	if (screen_power == 0) {
		if (hakios_cpufreq_screen_idle != NULL) {
			hakios_cpufreq_screen_idle(true);
		}
		if (hakios_ddr_screen_idle != NULL) {
			hakios_ddr_screen_idle(true);
		}
		if (th_gpu_en && hakios_adreno_set_core_mhz != NULL) {
			if (hakios_adreno_set_core_mhz(295u)) {
				last_gpu_cap_mhz = 295u;
			}
			gpu_mhz = 295u;
		}
	} else if (screen_power == 1) {
		uint32_t max_gpu = (hakios_adreno_boot_mhz != NULL) ? hakios_adreno_boot_mhz() : 940u;
		uint32_t want_gpu = mode >= 3 ? th_stage_gpu_mhz(th_gstage, max_gpu) : max_gpu;

		if (hakios_ddr_screen_idle != NULL) {
			hakios_ddr_screen_idle(false);
		}
		if (hakios_cpufreq_screen_idle != NULL) {
			hakios_cpufreq_screen_idle(false);
		}
		if (th_gpu_en && hakios_adreno_set_core_mhz != NULL && want_gpu != 0) {
			if (hakios_adreno_set_core_mhz(want_gpu)) {
				last_gpu_cap_mhz = want_gpu;
			}
			gpu_mhz = want_gpu;
		}
	}
	t1 = mach_absolute_time();
	absolutetime_to_nanoseconds(t1 - t0, &ns);
	if (hakios_cpufreq_group_mhz != NULL) {
		a55 = hakios_cpufreq_group_mhz(0);
		a78 = hakios_cpufreq_group_mhz(1);
	}
	say("screen: %s -> %s (a55=%uMHz a78=%uMHz gpu=%uMHz stage=%u/4 gstage=%u/4, took %lluus)\n",
	    screen_power == 0 ? "OFF" : (screen_power == 2 ? "DIM" : "ON"),
	    screen_power == 0 ? "idle" : (screen_power == 2 ? "hold" : "boost"),
	    a55, a78, gpu_mhz, th_stage, th_gstage, ns / 1000ull);
	thread_wakeup(&poke);
}

/* Ceiling row for cpufreq's load governor when thermal=2/3 is active (UINT32_MAX: uncapped). */
uint32_t
hakios_thermal_row_cap(uint32_t domain)
{
	if (mode < 2 || domain >= TH_DOMAINS || epss[domain] == 0) {
		return UINT32_MAX;
	}
	if (mode >= 3) {
		return __atomic_load_n(&stage_cap_row[domain], __ATOMIC_RELAXED);
	}
	return __atomic_load_n(&row_now[domain], __ATOMIC_RELAXED);
}

/* Latest cached TSENS readings in tenths of C for perf_trace stall snapshots (zero MMIO on hot path). */
void
hakios_thermal_temps(int32_t *hot_c10, int32_t *cpu_c10, int32_t *gpu_c10, int32_t *ddr_c10)
{
	if (hot_c10 != NULL) *hot_c10 = hottest;
	if (cpu_c10 != NULL) *cpu_c10 = last_cpu_hot != TH_NONE ? last_cpu_hot : 0;
	if (gpu_c10 != NULL) *gpu_c10 = last_gpu_hot != TH_NONE ? last_gpu_hot : 0;
	if (ddr_c10 != NULL) *ddr_c10 = last_ddr_t != TH_NONE ? last_ddr_t : 0;
}

/* ---- sysctl hw.thermal ---------------------------------------------------------------------------- */

SYSCTL_NODE(_hw, OID_AUTO, thermal, CTLFLAG_RW | CTLFLAG_LOCKED, 0, "keeping the phone from getting hot");
SYSCTL_INT(_hw_thermal, OID_AUTO, hottest, CTLFLAG_RD | CTLFLAG_LOCKED, __DEVOLATILE(int32_t *, &hottest), 0,
    "the hottest sensor, tenths of a degree");
SYSCTL_UINT(_hw_thermal, OID_AUTO, step, CTLFLAG_RD | CTLFLAG_LOCKED, __DEVOLATILE(uint32_t *, &step), 0,
    "how far held back");
SYSCTL_UINT(_hw_thermal, OID_AUTO, most, CTLFLAG_RD | CTLFLAG_LOCKED, __DEVOLATILE(uint32_t *, &most), 0,
    "how far it can be held back");
SYSCTL_UINT(_hw_thermal, OID_AUTO, stage, CTLFLAG_RD | CTLFLAG_LOCKED, __DEVOLATILE(uint32_t *, &th_stage), 0,
    "multi-stage CPU/DDR thermal level (0..4)");
SYSCTL_UINT(_hw_thermal, OID_AUTO, gstage, CTLFLAG_RD | CTLFLAG_LOCKED, __DEVOLATILE(uint32_t *, &th_gstage), 0,
    "multi-stage GPU thermal level (0..4)");
SYSCTL_UINT(_hw_thermal, OID_AUTO, screen, CTLFLAG_RD | CTLFLAG_LOCKED, __DEVOLATILE(uint32_t *, &screen_power), 0,
    "panel power state (0 off, 1 on, 2 dim)");
SYSCTL_UINT(_hw_thermal, OID_AUTO, screen_events, CTLFLAG_RD | CTLFLAG_LOCKED, &screen_transitions, 0,
    "count of screen power transitions seen");
/* a threshold root sets: 0 to TH_THRESHOLD_MOST, or refused (EINVAL) and left as it was */
static int
sysctl_threshold SYSCTL_HANDLER_ARGS
{
#pragma unused(oidp, arg2)
	int32_t value = *(volatile int32_t *)arg1;
	int changed = 0;
	int error = sysctl_io_number(req, value, sizeof(value), &value, &changed);

	if (error != 0 || !changed) {
		return error;
	}
	if (value < 0 || value > TH_THRESHOLD_MOST) {
		return EINVAL;
	}
	*(volatile int32_t *)arg1 = value;
	return 0;
}

SYSCTL_PROC(_hw_thermal, OID_AUTO, trip, CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_LOCKED, &policy.trip, 0, sysctl_threshold, "I",
    "held back from, tenths of a degree");
SYSCTL_PROC(_hw_thermal, OID_AUTO, clear, CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_LOCKED, &policy.clear, 0, sysctl_threshold, "I",
    "given back at, tenths of a degree");
SYSCTL_PROC(_hw_thermal, OID_AUTO, critical, CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_LOCKED, &policy.critical, 0,
    sysctl_threshold, "I", "all the way at once, tenths of a degree");

/* ---- start and end ------------------------------------------------------------------------------- */

void
hakios_thermal_init(void)
{
	thread_t thread;
	int32_t value;

	PE_parse_boot_argn("thermal", &mode, sizeof(mode));
	if (mode == 0) {
		return;
	}
	this_board = hakios_board();
	if (this_board == NULL || this_board->thermal.tsens[0] == 0) {
		say("thermal: this board's file has no thermal { } (arch/arm64/boot/dts/NAME/board.dts): nothing read\n");
		mode = 0;
		return;
	}
	if (mode >= 2 && this_board->cpufreq.epss == 0) {
		uint32_t found, top;

		/* SCMI: the firmware's levels are the rows, its highest the top, where it was found the floor */
		for (groups = 0; groups < TH_DOMAINS && hakios_scmi_perf_domain(groups, &found, &top); groups++) {
			top_row[groups] = row_now[groups] = top;
			floor_row[groups] = found;
		}
		scmi = groups > 0;
		if (!scmi) {
			say("thermal: this board's SoC file has no cpufreq { } and SCMI gave no levels (scmi_perf=2): looking only\n");
			mode = 1;
		}
	}
	if (PE_parse_boot_argn("th_trip", &value, sizeof(value))) {
		policy.trip = value;
	}
	if (PE_parse_boot_argn("th_clear", &value, sizeof(value))) {
		policy.clear = value;
	}
	if (PE_parse_boot_argn("th_critical", &value, sizeof(value))) {
		policy.critical = value;
	}
	if (PE_parse_boot_argn("th_period_ms", &value, sizeof(value)) && value >= 100 && value <= 10000) {
		period_ms = (uint32_t)value;
	}
	if (PE_parse_boot_argn("th_dwell", &value, sizeof(value)) && value >= 1 && value <= 20) {
		th_dwell = (uint32_t)value;
	}
	if (PE_parse_boot_argn("th_gpu", &value, sizeof(value))) {
		th_gpu_en = value != 0;
	}
	if (PE_parse_boot_argn("screen_idle", &value, sizeof(value))) {
		screen_idle_en = value != 0;
	}
	th_stage = th_gstage = 0;
	th_cool_looks = th_gcool_looks = 0;
	last_gpu_cap_mhz = 0;
	screen_power = (hakios_backlight_power_state != NULL) ? hakios_backlight_power_state() : 1u;
	if (policy.clear < 0 || policy.clear >= policy.trip || policy.trip >= policy.critical || policy.critical > TH_THRESHOLD_MOST) {
		say("thermal: 0 <= th_clear < th_trip < th_critical <= %d does not hold (%d, %d, %d): the defaults\n",
		    TH_THRESHOLD_MOST, policy.clear, policy.trip, policy.critical);
		policy = (struct th_policy){ 700, 620, 950 };
	}
	in_force = policy;
	for (unsigned c = 0; c < TH_CONTROLLERS; c++) {
		tsens[c] = this_board->thermal.tsens[c] ? ml_io_map(this_board->thermal.tsens[c], 0x200) : 0;
	}
	most = 0;
	if (scmi) {
		for (unsigned d = 0; d < groups; d++) {
			most = top_row[d] - floor_row[d] > most ? top_row[d] - floor_row[d] : most;
		}
	} else {
		groups = hakios_board_cpu_groups();
	}
	/* (looking only, the groups' registers are read and never written: what the hardware allows, in tell_look) */
	layout = cpufreq_hw_layout(this_board);
	for (unsigned d = 0; d < groups && !scmi && this_board->cpufreq.epss != 0; d++) {
		epss[d] = ml_io_map(cpufreq_hw_domain(this_board, d), cpufreq_hw_map_size(this_board));
		read_table(d);
		stage_cap_row[d] = top_row[d];
		if ((rd(epss[d] + layout->enable) & 1) == 0) {
			/* (as board/cpufreq.c leaves it, and Linux: looked at; its floor its row, so that row is never written) */
			say("thermal: group %u: the hardware is not in charge of its clock: looked at, never held back\n", d);
			floor_row[d] = top_row[d];
		}
		if (mode >= 2) {
			most = top_row[d] - floor_row[d] > most ? top_row[d] - floor_row[d] : most;
		}
	}
	{
		char tops[48], floors[48];

		if (mode >= 3) {
			say("thermal: %s: mode=%u cpu=%d/%d/%d/%d ddr=%d/%d/%d/%d gpu=%d/%d/%d/%d critical=%d.%d C; dwell=%u th_gpu=%u screen_idle=%u; the groups at rows %s, floors %s\n",
			    this_board->name, mode,
			    th_garnet_cpu_thresh.trip[0] / 10, th_garnet_cpu_thresh.trip[1] / 10,
			    th_garnet_cpu_thresh.trip[2] / 10, th_garnet_cpu_thresh.trip[3] / 10,
			    th_garnet_ddr_thresh.trip[0] / 10, th_garnet_ddr_thresh.trip[1] / 10,
			    th_garnet_ddr_thresh.trip[2] / 10, th_garnet_ddr_thresh.trip[3] / 10,
			    th_garnet_gpu_thresh.trip[0] / 10, th_garnet_gpu_thresh.trip[1] / 10,
			    th_garnet_gpu_thresh.trip[2] / 10, th_garnet_gpu_thresh.trip[3] / 10,
			    policy.critical / 10, policy.critical % 10, th_dwell, th_gpu_en, screen_idle_en,
			    rows_text(top_row, tops, sizeof(tops)), rows_text(floor_row, floors, sizeof(floors)));
		} else {
			say("thermal: %s: mode=%u trip %d.%d C, clear %d.%d C, critical %d.%d C; dwell=%u th_gpu=%u screen_idle=%u; the groups at rows %s, floors %s%s\n",
			    this_board->name, mode, policy.trip / 10, policy.trip % 10, policy.clear / 10, policy.clear % 10,
			    policy.critical / 10, policy.critical % 10, th_dwell, th_gpu_en, screen_idle_en,
			    rows_text(top_row, tops, sizeof(tops)), rows_text(floor_row, floors, sizeof(floors)),
			    mode >= 2 ? "" : " (thermal=1: looking only)");
		}
	}
	if (kernel_thread_start(th_thread, NULL, &thread) == KERN_SUCCESS) {
		thread_set_thread_name(thread, "thermal");
		thread_deallocate(thread);
	}
}

/* At the run's end: the groups back where they were found. */
void
hakios_thermal_quiesce(void)
{
	/* SCMI: nothing is asked here -- hakios_scmi_perf_quiesce(), called after this, asks each domain back to the level
	 * it was found at, held back or not */
	if (mode < 2 || step == 0 || scmi) {
		return;
	}
	for (unsigned d = 0; d < TH_DOMAINS; d++) {
		if (epss[d] != 0 && row_now[d] != top_row[d]) {
			wr(epss[d] + layout->perf_state, top_row[d]);
			row_now[d] = top_row[d];
		}
	}
	{
		char rows[48];

		say("thermal: at the run's end: the groups back at rows %s\n", rows_text(top_row, rows, sizeof(rows)));
	}
}
