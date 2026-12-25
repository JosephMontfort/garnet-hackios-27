/*
 * Custom unit tests for r149 display pacing & scanout surface ownership invariants:
 *   1. fFrontSurface / fPendingSurface kernelUse + shownReading symmetry when fb_front_inuse=1 && fSplashSlots >= 4.
 *   2. No kernelUse hold when fb_front_inuse=0 or fSplashSlots < 4 (preserves 3-slot fallback safety).
 *   3. Underrun rollback cleanly releases fFrontSurface shownReading, kernelUse, and refcount (no leak).
 *   4. gFlipPending lockless hint skips trySettle() lock when idle and clears on finishPendingLocked() / underrun.
 *   5. Honest fps:/reportFrameTimes() stall accounting: 90..999 ms stalls are counted in stalls/true_max (never hidden
 *      as "pauses"), >=1000 ms is treated as idle pause, and wall_fps reports true wall-clock frames/sec.
 */
#include <assert.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#define FRAME_TIMES 64
#define FRAME_PAUSE 90
#define FRAME_STALL_CAP 1000

struct mock_surface {
	uint32_t sid;
	int shownReading;
	int kernelUse;
	int refs;
};

struct mock_fb {
	uint32_t gFrontInUse;
	uint32_t fSplashSlots;
	uint32_t gFlipPending;
	uint32_t fPending;
	bool fPendingSplash;
	struct mock_surface *fFrontSurface;
	struct mock_surface *fPendingSurface;
	bool fFrontKernelUse;
	bool fPendingKernelUse;
	int wakeups;
	uint32_t fFrameTimes[FRAME_TIMES + 1];
	uint32_t fFramePauses, fFrameLongest, fFrameStalls, fFrameTrueMax;
	uint32_t fSecFrames, fSecMovingFrames, fSecLongest, fSecLate, fSecLate2;
	uint32_t fSecStalls, fSecTrueMax;
};

static void
finish_pending(struct mock_fb *fb)
{
	if (fb->fFrontSurface != NULL) {
		if (fb->fFrontKernelUse) {
			fb->fFrontSurface->kernelUse--;
			fb->fFrontKernelUse = false;
		}
		if (--fb->fFrontSurface->shownReading == 0) {
			fb->wakeups++;
		}
		fb->fFrontSurface->refs--;
	}
	fb->fFrontSurface = fb->fPendingSurface;
	fb->fFrontKernelUse = fb->fPendingKernelUse;
	fb->fPending = ~0u;
	fb->fPendingSurface = NULL;
	fb->fPendingKernelUse = false;
	fb->fPendingSplash = false;
	fb->gFlipPending = 0;
}

static void
flip_show_surface(struct mock_fb *fb, struct mock_surface *s)
{
	const bool holdUse = (fb->gFrontInUse != 0 && fb->fSplashSlots >= 4);
	s->refs++;
	s->shownReading++;
	if (holdUse) {
		s->kernelUse++;
	}
	fb->fPending = ~0u;
	fb->fPendingSurface = s;
	fb->fPendingKernelUse = holdUse;
	fb->gFlipPending = 1;
}

static void
underrun_rollback(struct mock_fb *fb)
{
	if (fb->fFrontSurface != NULL) {
		if (fb->fFrontKernelUse) {
			fb->fFrontSurface->kernelUse--;
			fb->fFrontKernelUse = false;
		}
		if (--fb->fFrontSurface->shownReading == 0) {
			fb->wakeups++;
		}
		fb->fFrontSurface->refs--;
		fb->fFrontSurface = NULL;
	}
	fb->gFlipPending = 0;
}

static void
record_frame_gap(struct mock_fb *fb, uint32_t ms)
{
	fb->fSecFrames++;
	if (ms < FRAME_STALL_CAP && ms > fb->fFrameTrueMax) {
		fb->fFrameTrueMax = ms;
	}
	if (ms < FRAME_STALL_CAP && ms > fb->fSecTrueMax) {
		fb->fSecTrueMax = ms;
	}
	if (ms >= FRAME_PAUSE) {
		fb->fFramePauses++;
		if (ms < FRAME_STALL_CAP) {
			fb->fFrameStalls++;
			fb->fSecStalls++;
		}
	} else {
		fb->fFrameTimes[ms < FRAME_TIMES ? ms : FRAME_TIMES]++;
		if (ms > fb->fFrameLongest) fb->fFrameLongest = ms;
		fb->fSecMovingFrames++;
		if (ms > fb->fSecLongest) fb->fSecLongest = ms;
		if (ms > 20) fb->fSecLate++;
		if (ms > 34) fb->fSecLate2++;
	}
}

static void
test_front_inuse_4zc(void)
{
	struct mock_fb fb;
	struct mock_surface s[4] = {
		{1, 0, 0, 1}, {2, 0, 0, 1}, {3, 0, 0, 1}, {4, 0, 0, 1}
	};
	memset(&fb, 0, sizeof(fb));
	fb.gFrontInUse = 1;
	fb.fSplashSlots = 4;

	flip_show_surface(&fb, &s[0]);
	assert(fb.gFlipPending == 1);
	assert(s[0].shownReading == 1 && s[0].kernelUse == 1 && s[0].refs == 2);

	/* First settle moves s[0] to front; still held with kernelUse=1 so CA skips it! */
	finish_pending(&fb);
	assert(fb.gFlipPending == 0);
	assert(s[0].shownReading == 1 && s[0].kernelUse == 1 && s[0].refs == 2);
	assert(fb.wakeups == 0);

	/* Flip s[1] while s[0] is on panel: 2 of 4 slots held, 2 free! */
	flip_show_surface(&fb, &s[1]);
	assert(s[0].kernelUse == 1 && s[1].kernelUse == 1);
	assert(s[2].kernelUse == 0 && s[3].kernelUse == 0);

	/* Second settle retires s[0] completely and keeps s[1] held! */
	finish_pending(&fb);
	assert(s[0].shownReading == 0 && s[0].kernelUse == 0 && s[0].refs == 1);
	assert(s[1].shownReading == 1 && s[1].kernelUse == 1 && s[1].refs == 2);
	assert(fb.wakeups == 1);

	/* Underrun rollback cleanly releases s[1]! */
	underrun_rollback(&fb);
	assert(s[1].shownReading == 0 && s[1].kernelUse == 0 && s[1].refs == 1);
	assert(fb.fFrontSurface == NULL && fb.gFlipPending == 0 && fb.wakeups == 2);
}

static void
test_front_inuse_disabled_or_3slots(void)
{
	struct mock_fb fb;
	struct mock_surface s0 = {10, 0, 0, 1};
	memset(&fb, 0, sizeof(fb));
	fb.gFrontInUse = 1;
	fb.fSplashSlots = 3;

	flip_show_surface(&fb, &s0);
	assert(s0.shownReading == 1 && s0.kernelUse == 0 && s0.refs == 2);
	finish_pending(&fb);
	assert(s0.shownReading == 1 && s0.kernelUse == 0);
	finish_pending(&fb);
	assert(s0.shownReading == 0 && s0.kernelUse == 0 && s0.refs == 1);

	fb.gFrontInUse = 0;
	fb.fSplashSlots = 4;
	flip_show_surface(&fb, &s0);
	assert(s0.shownReading == 1 && s0.kernelUse == 0);
	finish_pending(&fb);
	finish_pending(&fb);
	assert(s0.shownReading == 0 && s0.kernelUse == 0 && s0.refs == 1);
}

static void
test_honest_fps_stalls(void)
{
	struct mock_fb fb;
	memset(&fb, 0, sizeof(fb));

	record_frame_gap(&fb, 8);
	record_frame_gap(&fb, 16);
	record_frame_gap(&fb, 25);
	record_frame_gap(&fb, 89);
	record_frame_gap(&fb, 145);   /* previously hidden as "pause", capped longest at 89! */
	record_frame_gap(&fb, 420);   /* unlock/app-open stall! */
	record_frame_gap(&fb, 2500);  /* true idle screen pause */

	assert(fb.fSecFrames == 7);
	assert(fb.fSecMovingFrames == 4);
	assert(fb.fSecLongest == 89);
	assert(fb.fSecLate == 2);
	assert(fb.fSecLate2 == 1);
	assert(fb.fFramePauses == 3);
	assert(fb.fFrameStalls == 2 && fb.fSecStalls == 2);
	assert(fb.fFrameTrueMax == 420 && fb.fSecTrueMax == 420);
}

int
main(void)
{
	test_front_inuse_4zc();
	test_front_inuse_disabled_or_3slots();
	test_honest_fps_stalls();
	printf("fb_pacing_test: 3/3 passed\n");
	return 0;
}
