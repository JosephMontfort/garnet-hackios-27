/*
 * Host tests of the thermal limiter's arithmetic (drivers/board/thermal_core.h).
 */
#include <stdio.h>

#include "board/thermal_core.h"

static int failures, checks;
#define CHECK(cond, ...) do { checks++; if (!(cond)) { failures++; printf("FAIL %s:%d: %s: ", __FILE__, __LINE__, #cond); \
	printf(__VA_ARGS__); printf("\n"); } } while (0)

int
main(void)
{
	const struct th_policy p = { 700, 620, 950 };
	int32_t r[4] = { TH_NONE, 455, 712, TH_NONE };
	uint32_t s;

	/* the sensor's word */
	CHECK(th_tsens_tenths(TSENS_VALID | 455) == 455, "%d", th_tsens_tenths(TSENS_VALID | 455));
	CHECK(th_tsens_tenths(455) == TH_NONE, "no valid bit");
	CHECK(th_tsens_tenths(TSENS_VALID | (0xfff & (uint32_t)-55)) == -55, "%d", th_tsens_tenths(TSENS_VALID | (0xfff & (uint32_t)-55)));
	CHECK(th_tsens_tenths(TSENS_VALID | (0xfff & (uint32_t)-2000)) == TH_NONE, "-200 C is no reading");
	CHECK(th_tsens_tenths(TSENS_VALID | 0x7ff) == TH_NONE, "204.7 C is no reading");
	CHECK(th_tsens_tenths(TSENS_VALID | 0xff000000u | 600) == 600, "high bits other than valid ignored");
	/* the hottest */
	CHECK(th_hottest(r, 4) == 712, "%d", th_hottest(r, 4));
	CHECK(th_hottest(r, 1) == TH_NONE, "none");
	/* the steps */
	CHECK(th_next_step(0, 5, 650, &p) == 0, "between clear and trip from cool: stays cool");
	CHECK(th_next_step(2, 5, 650, &p) == 2, "between: stays held");
	CHECK(th_next_step(2, 5, 700, &p) == 3, "at trip: one more");
	CHECK(th_next_step(5, 5, 800, &p) == 5, "never beyond most");
	CHECK(th_next_step(2, 5, 620, &p) == 1, "at clear: one less");
	CHECK(th_next_step(0, 5, 300, &p) == 0, "never below 0");
	CHECK(th_next_step(1, 5, 950, &p) == 5, "critical: all at once");
	CHECK(th_next_step(3, 5, TH_NONE, &p) == 3, "no reading: held where it is, not given back as if cool: %u", th_next_step(3, 5, TH_NONE, &p));
	CHECK(th_next_step(0, 5, TH_NONE, &p) == 0, "no reading from cool: not held back either");
	s = 5;
	for (int i = 0; i < 10; i++) {
		s = th_next_step(s, 5, TH_NONE, &p);
	}
	CHECK(s == 5, "held back all the way, then ten looks without a reading: still all the way: %u", s);
	CHECK(th_next_step(9, 5, 650, &p) == 5, "a step beyond most comes back within");
	CHECK(th_next_step(9, 5, TH_NONE, &p) == 5, "a step beyond most comes back within, a reading or none: %u", th_next_step(9, 5, TH_NONE, &p));
	/* a run: heating holds back a step a look, cooling gives back a step a look, hysteresis between */
	s = 0;
	for (int t = 600; t <= 760; t += 20) {
		s = th_next_step(s, 6, t, &p);
	}
	CHECK(s == 4, "after 700, 720, 740, 760: a step each: %u", s);
	for (int i = 0; i < 3; i++) {
		s = th_next_step(s, 6, 660, &p);
	}
	CHECK(s == 4, "held at 66 C: %u", s);
	for (int i = 0; i < 10; i++) {
		s = th_next_step(s, 6, 500, &p);
	}
	CHECK(s == 0, "cool: all given back: %u", s);
	/* rows */
	CHECK(th_row(20, 8, 0) == 20 && th_row(20, 8, 5) == 15 && th_row(20, 8, 12) == 8 && th_row(20, 8, 99) == 8, "rows");
	CHECK(th_row(5, 9, 3) == 5, "a floor above the top: the top, untouched");
	/* the panel */
	CHECK(th_backlight_cap(0, 6, 600) == 1000 && th_backlight_cap(6, 6, 600) == 600 && th_backlight_cap(3, 6, 600) == 800,
	    "%u %u %u", th_backlight_cap(0, 6, 600), th_backlight_cap(6, 6, 600), th_backlight_cap(3, 6, 600));
	CHECK(th_backlight_cap(3, 0, 600) == 1000, "nothing to hold back: full");
	/* multi-stage CPU/GPU/DDR hysteresis (thermal=3) */
	{
		uint32_t s3 = 0, cool = 0;

		/* Normal Android swipe CPU (64 C) stays stage 0 */
		CHECK(th_domain_target_stage(0, 640, &th_garnet_cpu_thresh) == 0, "cpu 64C -> stage 0");
		/* Trip stage 1 at 68.0 C, hold between 62.0 and 68.0 C */
		CHECK(th_domain_target_stage(0, 680, &th_garnet_cpu_thresh) == 1, "cpu 68.0C -> stage 1");
		CHECK(th_domain_target_stage(1, 650, &th_garnet_cpu_thresh) == 1, "cpu 65.0C holds stage 1");
		CHECK(th_domain_target_stage(1, 620, &th_garnet_cpu_thresh) == 0, "cpu 62.0C clears to stage 0");
		/* Dwell=2 requires two cool looks before stepping down */
		s3 = th_stage_advance(0, 1, &cool, 2, false);
		CHECK(s3 == 1 && cool == 0, "step up 0->1 immediately");
		s3 = th_stage_advance(1, 0, &cool, 2, false);
		CHECK(s3 == 1 && cool == 1, "cool look 1/2 holds stage 1");
		s3 = th_stage_advance(1, 0, &cool, 2, false);
		CHECK(s3 == 0 && cool == 0, "cool look 2/2 clears to stage 0");
		/* Silent sensor holds stage even when target < cur */
		s3 = th_stage_advance(2, 0, &cool, 1, true);
		CHECK(s3 == 2 && cool == 0, "silent hold blocks step-down");
		/* Critical jumps immediately to stage 4 */
		CHECK(th_domain_target_stage(0, 830, &th_garnet_cpu_thresh) == 4, "cpu 83C -> stage 4");
		s3 = th_stage_advance(0, 4, &cool, 2, false);
		CHECK(s3 == 4, "critical jumps straight to stage 4");
		/* GPU & DDR thresholds & caps */
		CHECK(th_domain_target_stage(0, 620, &th_garnet_gpu_thresh) == 1, "gpu 62.0C -> gstage 1");
		CHECK(th_domain_target_stage(1, 590, &th_garnet_gpu_thresh) == 1, "gpu 59.0C holds gstage 1");
		CHECK(th_domain_target_stage(1, 560, &th_garnet_gpu_thresh) == 0, "gpu 56.0C clears to gstage 0");
		CHECK(th_domain_target_stage(0, 600, &th_garnet_ddr_thresh) == 0, "ddr 60.0C -> stage 0");
		CHECK(th_domain_target_stage(0, 780, &th_garnet_ddr_thresh) == 4, "ddr 78C -> stage 4");
		/* Load-based GPU DVFS target helper */
		CHECK(th_gpu_dvfs_target_mhz(true, true, 0, 940) == 295, "scr_off always 295 MHz");
		CHECK(th_gpu_dvfs_target_mhz(false, true, 5000, 940) == 940, "touch/UI hint ramps to cap");
		CHECK(th_gpu_dvfs_target_mhz(false, false, 100, 734) == 734, "recent GPU submit (<250ms) uses cap");
		CHECK(th_gpu_dvfs_target_mhz(false, false, 500, 940) == 500, "quiet GPU (250-999ms) drops to 500 MHz");
		CHECK(th_gpu_dvfs_target_mhz(false, false, 500, 345) == 345, "quiet GPU respects thermal cap <500 MHz");
		CHECK(th_gpu_dvfs_target_mhz(false, false, 1000, 940) == 295, "idle GPU (>=1000ms) drops to 295 MHz");
		CHECK(th_stage_gpu_mhz(0, 940) == 940 && th_stage_gpu_mhz(1, 940) == 734 &&
		    th_stage_gpu_mhz(2, 940) == 600 && th_stage_gpu_mhz(3, 940) == 345 &&
		    th_stage_gpu_mhz(4, 940) == 295, "gpu stage MHz caps");
		CHECK(th_stage_gpu_mhz(0, 734) == 734, "gpu cap never exceeds boot max");
		CHECK(th_stage_cpu_pct(0, 1) == 84 && th_stage_cpu_pct(1, 1) == 82 && th_stage_cpu_pct(0, 4) == 0,
		    "cpu stage pct caps");
		CHECK(th_stage_bl_cap(0) == 1000 && th_stage_bl_cap(4) == 550, "stage backlight caps");
	}
	printf("thermal_test: %d checks, %d failed\n", checks, failures);
	return failures != 0;
}
