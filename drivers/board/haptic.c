/*
 * A vibration motor: a linear resonant actuator driven by an
 * Awinic AW86927 (chip ID 0x9270), Android's "haptic_hv" (Xiaomi's driver aw8692x, version 1.7.0).
 * Which pins the chip is on and the motor's calibration are the board's (haptic { }, board/board.h);
 * the chip's registers and Android's values for them are this driver's. On the phone it was written
 * for, from Android's own device tree, its kernel's log and the chip's registers as Android leaves
 * them (read from sysfs, read-only):
 *
 *   I2C        the serial engine 9 (qupv3_se9_i2c at 0xa84000, function qup11 on GPIO 36 data and
 *              37 clock, internal pull-ups, 400 kHz under Android), address 0x5a; done by hand here
 *              (board/i2c_gpio.h), the two pins taken for each transaction and given back as they
 *              were found
 *   reset      GPIO 35, high = running (Android: low for 5 ms, then high, at its driver's start)
 *   interrupt  GPIO 18, pulled up, low when the chip has something to say (not used: polled)
 *   the motor  f0 175.5 Hz as Android calibrated it (f0_pre 170.0 Hz, calibration data 0x0d)
 *   effects    Android's RAM waveforms, /vendor/firmware/aw8697_haptic.bin of the phone (fw-haptic/
 *              here, not in the repository; userland/build.sh puts it into /fw of the system image):
 *              eleven of them, 1..10 short (Android's effects 0..9), 11 the one looped for a
 *              vibration of some length
 *
 * Nothing here is done unless a boot-arg asks for it:
 *
 *   haptic=1   a look, reading only: the pins, and whether the chip answers (its ID and registers,
 *              against what Android leaves in them). Out of Android's bootloader the reset pin is an
 *              input with a pull-down: the chip is held in reset and does not answer.
 *   haptic=2   ... and the reset released as Android's driver releases it (low 5 ms, then high; it
 *              stays released until the run ends), and the chip's registers read as they come out
 *              of reset, against Android's. Nothing is written to the chip.
 *   haptic=3   ... and Android's configuration written (every write read back), Android's
 *              waveforms loaded into its RAM and read back; then standby. Nothing moves.
 *   haptic=4   ... and one short effect played (haptic_effect=N, default 1: Android's effect 0)
 *   haptic=5   ... configured and loaded as for 3, and instead of the effect the motor for Darwin until
 *              the run ends: what Darwin plays on its "Actuator" device (the HAL plug-in's,
 *              components/audio/audio_plugin.c: the system's feedbacks and vibrations, CoreHaptics'
 *              patterns, UIKit's feedbacks) is written to /dev/hakios-haptic as samples of one
 *              channel, and the motor plays Android's waveforms by it: each waveform of Darwin's (a
 *              stretch of samples after a pause) a short tap (waveform 1), and one that goes on for
 *              longer than a tap the waveform Android loops for vibrations (11), until it ends -- or
 *              for HAPTIC_MAX_MS at most, after which the motor rests for as long before it plays
 *              again. The gain follows how loud Darwin's waveform is: Android's own (0x80) from a third
 *              of full scale up, five eighths of it for the softest, never above it (gain_for()).
 *              A tap starts as soon as that loudness is known -- a third of full scale reached, or 256
 *              frames of the waveform heard, or the waveform over (boot-arg haptic_settle) -- 0.4 to
 *              6 ms after Darwin's first write of it (it writes 5 ms ahead of when it means it played);
 *              the tap's registers are set while the chip waits, so the start is one write of the go bit.
 *
 *   haptic_tap_gain=N  with 5: every tap at this one gain (1..0x80, Android's; more is taken as 0x80), whatever
 *              Darwin's loudness, and as the shortest of Android's short waveforms (1..10, by their lengths
 *              in the file), started as soon as Darwin's waveform is heard. 0, the default: taps as above.
 *              Vibrations are played as above either way. A tap chosen by the first milliseconds of
 *              Darwin's waveform comes out strong or weak by chance, a tap of 23 to 35 ms is felt as a
 *              buzz rather than a click, and so is the short one played strong: one short tick at a low
 *              fixed gain is what felt like a click. After the OnePlus Nord 2 port of iOS
 *              (frxncyyy/ios-denniz, its haptic pieces 0611 to 0618, the finding only), whose user settled
 *              on an 11.8 ms tick at gain 0x57 for an AW8697.
 *
 *   4 and 5 play Android's waveforms only once they are loaded: without the file (or with one that does
 *   not add up) nothing is played, and that is said -- not whatever the chip's RAM holds after its reset.
 *
 * Limits, whatever asks: Android's own values only (its gain 0x80, its boost and drive levels, its
 * waveforms); no effect longer than HAPTIC_MAX_MS, and the chip is told to stop and put into
 * standby when that is over whether it has stopped or not; any fault the chip reports (under-
 * voltage, over-current, over-temperature, the boost's short circuit or over-voltage), a write that
 * does not read back or a byte nobody acknowledges, and the chip is put into reset and nothing more
 * is done for the rest of the run. At the run's end (and on a panic's way out) the chip goes back
 * into reset. Nothing is written anywhere but to the chip's registers and its RAM.
 */
#include <kern/clock.h>
#include <kern/thread.h>
#include <kern/sched_prim.h>
#include <libkern/libkern.h>
#include <mach/mach_types.h>
#include <machine/machine_routines.h>
#include <pexpert/pexpert.h>
#include <miscfs/devfs/devfs.h>
#include <sys/conf.h>
#include <sys/systm.h>
#include <sys/uio.h>
#include <sys/board/audio.h>
#include <sys/board/input.h>

#include "kernel.h"
#include "board.h"
#include "log.h"

extern void HakiosHapticsReady(void);             /* iokit/Kernel/BoardHaptics.cpp */
extern void HakiosHapticsGone(void);

static vm_offset_t tlmm;
static uint32_t level;
static bool broken, released, leaving;
static uint32_t tap_gain;                       /* haptic_tap_gain=: every tap's gain, 0 for gain_for()'s */
static unsigned tap_waveform = 1;               /* the waveform a tap plays: 1, or with tap_gain the shortest */

/* every line to the loader's log as well (and to the console when that may be written) */
HAKIOS_DEFINE_SAY(!leaving && ml_get_interrupts_enabled())

#include "mmio.h"
#include "time.h"
#include "spmi.h"

#define wait_ms(ms)             hakios_wait_ms((ms), leaving)   /* (spun on the way out) */

/* ---- pins ------------------------------------------------------------------------------------------ */

#define TLMM_PHYS               (hakios_board()->pins.tlmm)     /* the SoC file's pins { } */
#define HAKIOS_TLMM             tlmm
#include "tlmm.h"                    /* a pin's two registers, and the four things done with them */

/* which pins: the board's haptic { } (on the phone this was written for: 36 data, 37 clock, 35 reset, 18 interrupt) */
#define PIN_SDA                 (hakios_board()->haptic.sda)
#define PIN_SCL                 (hakios_board()->haptic.scl)
#define PIN_RESET               (hakios_board()->haptic.reset)
#define PIN_INT                 (hakios_board()->haptic.interrupt)

static void
show_pins(void)
{
	const struct {
		unsigned pin;
		const char *what;
	} pins[] = { { PIN_SDA, "I2C data" }, { PIN_SCL, "I2C clock" }, { PIN_RESET, "reset" }, { PIN_INT, "interrupt" } };

	for (unsigned i = 0; i < sizeof(pins) / sizeof(pins[0]); i++) {
		uint32_t cfg = rd(GPIO_CFG(pins[i].pin)), io = rd(GPIO_IO(pins[i].pin));

		say("haptic: gpio%u (%s): function %u, pull %u, %u mA, %s, reads %u\n", pins[i].pin, pins[i].what, (cfg >> 2) & 15,
		    cfg & 3, (((cfg >> 6) & 7) + 1) * 2, (cfg & CFG_OUTPUT) ? (io & 2 ? "drives high" : "drives low") : "input", io & 1);
	}
}

/* the reset pin as an output of the GPIO function, driving `high' (2 mA, no pull, as Android has it) */
static void
reset_pin(bool high)
{
	wr(GPIO_IO(PIN_RESET), high ? 2 : 0);
	wr(GPIO_CFG(PIN_RESET), CFG_OUTPUT);
	released = high;
}

/* ---- I2C by hand (as in board/speaker.c) ---------------------------------------------------------- */

#include "i2c_gpio.h"                /* the two lines, a bit, a byte, the bus taken and given back */

static struct i2c_gpio i2c_bus;          /* (its two pins: the board's, at the start) */

static bool
bus_take(void)
{
	if (i2c_gpio_take(&i2c_bus)) {
		return true;
	}
	say("haptic: the I2C bus is not at rest (gpio%u reads %u, gpio%u reads %u): not touched\n", PIN_SDA,
	    i2c_gpio_level(PIN_SDA), PIN_SCL, i2c_gpio_level(PIN_SCL));
	return false;
}

static void
bus_give_back(void)
{
	i2c_gpio_give_back(&i2c_bus);
}

#define AW_ADDRESS              0x5a

/* `count' 8-bit registers from `reg' on (the chip's address counts up, but for its RAM data port) */
static bool
regs_read(uint8_t reg, uint8_t *values, unsigned count)
{
	bool answered;

	if (!bus_take()) {
		return false;
	}
	i2c_gpio_start(&i2c_bus);
	answered = i2c_gpio_write(&i2c_bus, AW_ADDRESS << 1) && i2c_gpio_write(&i2c_bus, reg);
	if (answered) {
		i2c_gpio_start(&i2c_bus);
		answered = i2c_gpio_write(&i2c_bus, AW_ADDRESS << 1 | 1);
	}
	for (unsigned i = 0; answered && i < count; i++) {
		values[i] = i2c_gpio_read(&i2c_bus, i + 1 < count);
	}
	i2c_gpio_stop(&i2c_bus);
	bus_give_back();
	return answered;
}

static bool
regs_write(uint8_t reg, const uint8_t *values, unsigned count)
{
	bool answered;

	if (!bus_take()) {
		return false;
	}
	i2c_gpio_start(&i2c_bus);
	answered = i2c_gpio_write(&i2c_bus, AW_ADDRESS << 1) && i2c_gpio_write(&i2c_bus, reg);
	for (unsigned i = 0; answered && i < count; i++) {
		answered = i2c_gpio_write(&i2c_bus, values[i]);
	}
	i2c_gpio_stop(&i2c_bus);
	bus_give_back();
	return answered;
}

/* ---- the chip -------------------------------------------------------------------------------------- */

#define AW_RSTCFG               0x00            /* 0xaa: a soft reset */
#define AW_SYSST                0x01
#define AW_SYSINT               0x02            /* read: cleared */
#define AW_SYSINTM              0x03
#define AW_PLAYCFG1             0x06            /* [7] boost on, [6:0] its voltage */
#define AW_PLAYCFG2             0x07            /* the gain */
#define AW_PLAYCFG3             0x08            /* [1:0] the play mode: 0 RAM */
#define AW_PLAYCFG4             0x09            /* [1] stop, [0] go */
#define AW_WAVCFG1              0x0a            /* the first waveform to play, 1..127 (0: the end) */
#define AW_WAVCFG2              0x0b
#define AW_WAVCFG9              0x12            /* [7:4] how often the first is repeated, 15: until told to stop */
#define AW_BASEADDRH            0x2d
#define AW_BASEADDRL            0x2e
#define AW_GLBRD5               0x3f            /* [3:0] the state: 0 standby */
#define AW_RAMADDRH             0x40
#define AW_RAMADDRL             0x41
#define AW_RAMDATA              0x42
#define AW_SYSCTRL3             0x45            /* [5] standby, [2] the RAM open for loading */
#define AW_TMCFG                0x5b            /* 0x7d opens the analog registers 0x70.. for writing, 0 closes them */
#define AW_TRIM_LRA             0x79            /* the motor's f0 calibration */
#define AW_CHIPIDH              0x57
#define AW_CHIPIDL              0x58
#define AW_CHIPID               0x9270

#define SYSINT_FAULTS           0xe6            /* boost short circuit and over-voltage, under-voltage, over-current, over-temperature */
#define HAPTIC_MAX_MS           1000

static void
give_up(const char *why)
{
	broken = true;
	say("haptic: %s: THE CHIP IS PUT INTO RESET (gpio%u low) and nothing more is done\n", why, PIN_RESET);
	if (tlmm != 0) {
		reset_pin(false);
	}
}

static bool
get(uint8_t reg, uint8_t *value)
{
	if (!regs_read(reg, value, 1)) {
		say("haptic: 0x%02x NOT READ\n", reg);
		return false;
	}
	return true;
}

/* One register written and read back. */
static bool
put(uint8_t reg, uint8_t value)
{
	uint8_t after = 0;

	if (broken) {
		return false;
	}
	if (!regs_write(reg, &value, 1)) {
		say("haptic: 0x%02x <- 0x%02x NOT ACKNOWLEDGED\n", reg, value);
		give_up("a write was not acknowledged");
		return false;
	}
	if (!regs_read(reg, &after, 1)) {
		give_up("a register could not be read back");
		return false;
	}
	say("haptic: 0x%02x <- 0x%02x, reads 0x%02x%s\n", reg, value, after, after == value ? "" : ": NOT AS WRITTEN");
	if (after != value) {
		give_up("a register did not read back as written");
		return false;
	}
	return true;
}

/* The chip's interrupt flags (reading clears them): false, and the chip given up on, if one is a fault. */
static bool
healthy(const char *when)
{
	uint8_t flags = 0;

	if (!get(AW_SYSINT, &flags)) {
		give_up("the flags could not be read");
		return false;
	}
	if (flags & SYSINT_FAULTS) {
		say("haptic: %s: the chip reports 0x%02x:%s%s%s%s%s\n", when, flags, flags & 0x80 ? " BOOST SHORT CIRCUIT" : "",
		    flags & 0x40 ? " BOOST OVER-VOLTAGE" : "", flags & 0x20 ? " UNDER-VOLTAGE" : "", flags & 0x04 ? " OVER-CURRENT" : "",
		    flags & 0x02 ? " OVER-TEMPERATURE" : "");
		give_up("a fault");
		return false;
	}
	return true;
}

/* Android's registers as its driver leaves them, read from the phone's sysfs (fw-haptic/android/haptic-sysfs.txt) */
static const uint8_t android_regs[0x7d] = {
	[0x00] = 0x82, [0x01] = 0x10, [0x02] = 0x11, [0x03] = 0x59, [0x04] = 0x09, [0x05] = 0x00, [0x06] = 0x47, [0x07] = 0x80,
	[0x08] = 0x07, [0x09] = 0x00, [0x0a] = 0x0b, [0x12] = 0xf0, [0x18] = 0x1e, [0x19] = 0x8d, [0x1a] = 0x71, [0x1b] = 0x06,
	[0x1c] = 0x58, [0x1d] = 0xcf, [0x1e] = 0x28, [0x1f] = 0x04, [0x20] = 0x06, [0x21] = 0x08, [0x22] = 0x0c, [0x23] = 0x0c,
	[0x24] = 0x62, [0x25] = 0x08, [0x26] = 0xa0, [0x27] = 0x08, [0x28] = 0x8c, [0x2d] = 0x08, [0x2f] = 0x46, [0x33] = 0x01,
	[0x34] = 0x01, [0x35] = 0x01, [0x36] = 0x02, [0x37] = 0x02, [0x38] = 0x02, [0x3b] = 0x05, [0x3c] = 0x08, [0x3e] = 0x1b,
	[0x40] = 0x08, [0x41] = 0x03, [0x45] = 0x12, [0x46] = 0x09, [0x47] = 0x5a, [0x49] = 0x28, [0x4a] = 0xbf, [0x4b] = 0x32,
	[0x4d] = 0x24, [0x4e] = 0x04, [0x4f] = 0x0a, [0x51] = 0x07, [0x57] = 0x92, [0x58] = 0x70, [0x59] = 0x04, [0x5a] = 0x98,
	[0x5d] = 0xf5, [0x5e] = 0x0d, [0x5f] = 0xf5, [0x60] = 0x41, [0x61] = 0xf6, [0x62] = 0x5c, [0x63] = 0x0e, [0x64] = 0xf9,
	[0x68] = 0x05, [0x69] = 0x21, [0x6b] = 0x02, [0x6c] = 0x15, [0x6d] = 0x89, [0x6e] = 0xc2, [0x6f] = 0x48, [0x70] = 0x0f,
	[0x71] = 0x93, [0x72] = 0x69, [0x73] = 0xa4, [0x74] = 0x89, [0x75] = 0x88, [0x77] = 0x40, [0x79] = 0x0d,
};

/* What the chip holds now, against Android's (registers 0x00..0x7c; 0x32 and 0x42 are data ports, not read). */
static void
show_registers(void)
{
	unsigned differ = 0;

	for (unsigned reg = 0; reg <= 0x7c; reg++) {
		uint8_t value = 0;

		if (reg == 0x32 || reg == 0x42) {
			continue;
		}
		if (!regs_read((uint8_t)reg, &value, 1)) {
			say("haptic: 0x%02x NOT READ\n", reg);
			return;
		}
		if (value != android_regs[reg]) {
			differ++;
			say("haptic: 0x%02x = 0x%02x (Android leaves 0x%02x)\n", reg, value, android_regs[reg]);
		}
	}
	say("haptic: %u registers differ from what Android leaves in them\n", differ);
}

static bool
chip_answers(void)
{
	uint8_t id[2] = { 0, 0 };

	if (!regs_read(AW_CHIPIDH, id, 2)) {
		say("haptic: nobody answers at %#x on the bus of gpio%u/%u\n", AW_ADDRESS, PIN_SDA, PIN_SCL);
		return false;
	}
	say("haptic: the chip at %#x is 0x%04x%s\n", AW_ADDRESS, id[0] << 8 | id[1], (id[0] << 8 | id[1]) == AW_CHIPID ? ", an AW86927" :
	    ": NOT THE AW86927 EXPECTED");
	return (id[0] << 8 | id[1]) == AW_CHIPID;
}

/*
 * Android's configuration: the registers its driver sets (and the mainline Linux driver aw86927.c sets the
 * same way), with Android's values -- those that differ from the chip's own after a reset, as the phone
 * showed (haptic=2). Not written: the status and interrupt flags, the RAM's address and data ports, the
 * results of the chip's measurements (0x25..0x28: they do not take what is written, they are what its f0
 * tracking found under Android; 0x4f, 0x51, 0x59, 0x5a likewise), and what is set for each playing (0x08 the mode,
 * 0x0a/0x12 the waveform and its repeats). The values are all read from the chip as Android leaves it.
 */
static const uint8_t android_config[][2] = {
	{ 0x03, 0x59 },         /* the interrupt mask */
	{ 0x06, 0x47 },         /* PLAYCFG1: the boost in bypass, its voltage setting 0x47 (Android's vmax 7938 mV) */
	{ 0x1a, 0x71 },         /* CONTCFG3 */
	{ 0x1d, 0xcf },         /* CONTCFG6: f0 tracking on, the first drive level 0x4f */
	{ 0x1e, 0x28 },         /* CONTCFG7: the second drive level */
	{ 0x2f, 0x46 },         /* the FIFO's thresholds */
	{ 0x36, 0x02 }, { 0x37, 0x02 }, { 0x38, 0x02 },  /* the trigger pins' waveforms (the triggers stay off) */
	{ 0x39, 0x00 }, { 0x3a, 0x00 },  /* ... and off */
	{ 0x46, 0x09 },         /* SYSCTRL4: 24 kHz waveforms, the gain applied as it is */
	{ 0x47, 0x5a },
};
/*
 * ... and the analog ones, behind AW_TMCFG (the boost: skip mode, peak current 3.45 A, peak back, slew).
 * These too are Android's: what the phone's registers hold under Android (they differ from the chip's
 * own after a reset, so Android's driver set them); mainline Linux's aw86927.c sets the same values.
 */
static const uint8_t android_analog[][2] = {
	{ 0x70, 0x0f }, { 0x71, 0x93 }, { 0x72, 0x69 }, { 0x74, 0x89 }, { 0x75, 0x88 },
};
/* ... and Android's f0 calibration of the motor (its log: "f0_cali_data = 0x0D" on the first phone): the board's haptic { } */

/* The analog registers opened or closed for writing (AW_TMCFG reads back as 0 either way: what tells is that the writes stick). */
static bool
unlock(bool open)
{
	uint8_t value = open ? 0x7d : 0x00;

	if (broken || !regs_write(AW_TMCFG, &value, 1)) {
		give_up("the analog registers could not be opened");
		return false;
	}
	say("haptic: 0x%02x <- 0x%02x (the analog registers %s)\n", AW_TMCFG, value, open ? "opened" : "closed");
	return true;
}

static bool
configure(void)
{
	say("haptic: Android's configuration is written\n");
	for (unsigned i = 0; i < sizeof(android_config) / sizeof(android_config[0]); i++) {
		if (!put(android_config[i][0], android_config[i][1])) {
			return false;
		}
	}
	if (!unlock(true)) {
		return false;
	}
	for (unsigned i = 0; i < sizeof(android_analog) / sizeof(android_analog[0]); i++) {
		if (!put(android_analog[i][0], android_analog[i][1])) {
			(void)unlock(false);
			return false;
		}
	}
	if (!put(AW_TRIM_LRA, hakios_board()->haptic.f0_calibration)) {
		(void)unlock(false);
		return false;
	}
	return unlock(false) && healthy("after the configuration");
}

static uint32_t states_seen;           /* the GLBRD5 states seen by the last wait, a bit each */

/*
 * Until the chip says it is in standby (GLBRD5 state 0), at the latest until the clock says `until' (now_us()).
 * By the clock, not by the waits counted: each look is a read on the bus by hand, which takes its own time
 * (more if the chip holds the clock), and counted waits would let the limit grow by all of them.
 */
static bool
wait_standby_until(uint64_t until)
{
	states_seen = 0;
	for (;;) {
		uint8_t state = 0xff;

		if (!get(AW_GLBRD5, &state)) {
			return false;
		}
		states_seen |= 1u << (state & 0x0f);
		if ((state & 0x0f) == 0) {
			return true;
		}
		if (now_us() >= until) {
			return false;
		}
		wait_ms(2);
	}
}

/* ... at most `ms' from now (0: one look) */
static bool
wait_standby(unsigned ms)
{
	return wait_standby_until(now_us() + ms * 1000ull);
}

/*
 * With haptic_tap_gain=: the shortest of Android's short waveforms (1..10; the first of them on a tie) for every
 * tap. The RAM's contents begin with a version byte, then each waveform's start and end address, two bytes each.
 */
static void
choose_tap(const uint8_t *file, uint64_t size, uint32_t base)
{
	uint32_t first = (uint32_t)(file[5] << 8 | file[6]), shortest = 0;
	unsigned count = first > base ? (first - base - 1) / 4 : 0;

	for (unsigned w = 1; w <= 10 && w <= count && 5 + 4ull * w <= size; w++) {
		const uint8_t *entry = file + 5 + 4 * (w - 1);
		uint32_t start = (uint32_t)(entry[0] << 8 | entry[1]), end = (uint32_t)(entry[2] << 8 | entry[3]);

		if (end >= start && (shortest == 0 || end - start + 1 < shortest)) {
			shortest = end - start + 1;
			tap_waveform = w;
		}
	}
	say("haptic: taps at the fixed gain 0x%02x (haptic_tap_gain), as waveform %u, the shortest (%u samples, about %u ms "
	    "at 24 kHz)\n", tap_gain, tap_waveform, shortest, (shortest + 12) / 24);
}

/*
 * Android's waveforms into the chip's RAM: the file is a checksum (16 bits, of all that follows), the
 * address the RAM's contents begin at (0x0800), and those contents -- a version byte, the start and end
 * address of each waveform, the waveforms. Written through the data port with the address counting up,
 * then read back the same way and compared.
 */
static bool
load_waveforms(void)
{
	uint64_t size = 0;
	const uint8_t *file = hakios_wifi_file("aw8697_haptic.bin", &size);
	uint32_t sum = 0, base, length;
	uint8_t address[2], back[64];

	if (file == NULL || size < 8) {
		say("haptic: no aw8697_haptic.bin in fw/ of the small image (fw-haptic/ when it is built)\n");
		return false;
	}
	for (uint64_t i = 2; i < size; i++) {
		sum += file[i];
	}
	if ((sum & 0xffff) != (uint32_t)(file[0] << 8 | file[1])) {
		say("haptic: aw8697_haptic.bin does not add up (%#x, it says %#x): not loaded\n", sum & 0xffff, file[0] << 8 | file[1]);
		return false;
	}
	base = (uint32_t)(file[2] << 8 | file[3]);
	length = (uint32_t)size - 4;
	say("haptic: Android's waveforms: %u bytes from %#x on, %u waveforms\n", length, base, (unsigned)(((file[5] << 8 | file[6]) -
	    base - 1) / 4));
	if (!wait_standby(250) || !put(AW_SYSCTRL3, (uint8_t)(android_regs[AW_SYSCTRL3] | 0x04))) {
		give_up("the RAM could not be opened");
		return false;
	}
	address[0] = (uint8_t)(base >> 8);
	address[1] = (uint8_t)base;
	if (!put(AW_BASEADDRH, address[0]) || !put(AW_BASEADDRL, address[1]) || !regs_write(AW_RAMADDRH, address, 2)) {
		give_up("the RAM's address could not be set");
		return false;
	}
	for (uint32_t at = 0; at < length; at += 32) {
		unsigned n = length - at < 32 ? length - at : 32;

		if (!regs_write(AW_RAMDATA, file + 4 + at, n)) {
			give_up("the RAM could not be written");
			return false;
		}
	}
	if (!regs_write(AW_RAMADDRH, address, 2)) {
		give_up("the RAM's address could not be set again");
		return false;
	}
	for (uint32_t at = 0; at < length; at += sizeof(back)) {
		unsigned n = length - at < sizeof(back) ? length - at : sizeof(back);

		if (!regs_read(AW_RAMDATA, back, n) || memcmp(back, file + 4 + at, n) != 0) {
			say("haptic: the RAM reads back differently at %#x\n", base + at);
			give_up("the waveforms did not load");
			return false;
		}
	}
	if (!put(AW_SYSCTRL3, android_regs[AW_SYSCTRL3])) {
		return false;
	}
	say("haptic: Android's waveforms are in the chip's RAM and read back as written\n");
	if (tap_gain != 0) {
		choose_tap(file, size, base);
	}
	return healthy("after the waveforms");
}

/* One waveform played once (Android's effect `effect' - 1), stopped at HAPTIC_MAX_MS at the latest. */
static bool
play_effect(unsigned effect)
{
	uint64_t began = mach_absolute_time(), ended, started;
	bool done;

	say("haptic: waveform %u is played once, at Android's gain %#x\n", effect, android_regs[AW_PLAYCFG2]);
	if (!wait_standby(250) || !put(AW_PLAYCFG3, 0x04) || !put(AW_WAVCFG1, (uint8_t)effect) || !put(AW_WAVCFG2, 0x00) ||
	    !put(AW_WAVCFG9, 0x00) || !put(AW_PLAYCFG2, android_regs[AW_PLAYCFG2]) || !healthy("before playing")) {
		return false;
	}
	{
		uint8_t go = 0x01;

		if (!regs_write(AW_PLAYCFG4, &go, 1)) {
			give_up("the start was not acknowledged");
			return false;
		}
		started = now_us();
	}
	wait_ms(2);
	done = wait_standby_until(started + HAPTIC_MAX_MS * 1000ull);     /* (HAPTIC_MAX_MS from the start, by the clock) */
	absolutetime_to_nanoseconds(mach_absolute_time() - began, &ended);
	if (!done) {
		uint8_t stop = 0x02;

		say("haptic: STILL PLAYING after %u ms: stopped\n", HAPTIC_MAX_MS);
		(void)regs_write(AW_PLAYCFG4, &stop, 1);
		if (!wait_standby(50)) {
			give_up("it does not stop");
			return false;
		}
	}
	say("haptic: the waveform has played: back in standby after %llu ms (states seen meanwhile: %#x, a bit each; 0 is "
	    "standby)\n", ended / NSEC_PER_MSEC, states_seen);
	return healthy("after playing");
}

/* ---- haptic=5: the motor for Darwin ------------------------------------------------------------------- */

#define ACTIVE_US               30000           /* a write that was not silence counts for this long */
#define SILENT_BELOW            256             /* of 32768: AW86927 threshold (hv uses 128 for soft keyboard ticks) */
#define HV_SILENT_BELOW         128             /* of 32768: PM8350B threshold so soft keyboard ticks are heard */
#define TAP_US                  60000           /* longer than this, and it is a vibration, not a tap */
#define SETTLE_US               8000            /* how long Darwin's waveform is listened to before a tap at most: its loudness */
#define SETTLE_FRAMES           256             /* ... or until this much of it is heard (48 kHz: 5.3 ms), or it has ended, */
#define LOUD_ENOUGH             (32767 / 3)     /* ... or it is this loud already: Android's full gain, which more cannot raise */
#define FOLLOW_US               20000           /* how often a vibration's strength follows Darwin's */

#define TOLD_EVENTS             24              /* the first so many taps and vibrations are each said */

static volatile uint64_t heard_us;              /* when the last write that was not silence came */
static volatile uint64_t quiet_us;              /* when the last write that was silence came */
static volatile uint64_t onset_us;              /* when Darwin's last waveform began: the first write not silence after a pause */
static volatile uint32_t heard_peak;            /* the largest sample of that waveform, or since the service last looked */
static volatile uint32_t onset_frames;          /* how much of that waveform has been heard, in frames from its first loud one */
static volatile uint32_t onset_zc;              /* zero crossings seen in the current waveform (sharpness/pitch hint) */
static volatile int16_t onset_last_sample;
static uint32_t settle_frames = SETTLE_FRAMES;  /* boot-arg haptic_settle */
static bool hv_active;                          /* true when using PM8350B qcom-hv-haptics backend */
static uint32_t hv_fifo_en = 1;                 /* boot-arg haptic_fifo=0 reverts to Pattern 1 */
static bool staged;                             /* a tap's registers are set (stage_tap()) */
static uint8_t staged_gain;
static uint64_t written_frames;
static unsigned taps, loops, capped;            /* what has been played, for the run's end */

/*
 * Real-time 48 kHz -> 8 kHz (6:1 decimated) ring for PM8350B FIFO streaming (haptic_fifo=1).
 * Kept as int16_t so the drain thread can apply dynamic per-chunk VMAX + K90-style safety caps.
 */
#define HV_FIFO_RING_SAMPLES    8192u           /* ~1.024 s at 8 kHz (power of 2) */
#define HV_FIFO_RING_MASK       (HV_FIFO_RING_SAMPLES - 1u)
#define HV_FIFO_DECIM           6u              /* 48 kHz / 6 = 8 kHz */

static int16_t hv_fifo_ring[HV_FIFO_RING_SAMPLES];
static volatile uint32_t hv_fifo_wr_idx;
static volatile uint32_t hv_fifo_rd_idx;
static volatile uint32_t hv_fifo_overruns;
static int32_t hv_decim_acc;
static uint32_t hv_decim_cnt;

static void
hv_fifo_ring_push_48k(int16_t s)
{
	hv_decim_acc += s;
	if (++hv_decim_cnt < HV_FIFO_DECIM) {
		return;
	}
	int32_t avg = hv_decim_acc / (int32_t)HV_FIFO_DECIM;
	uint32_t wr = hv_fifo_wr_idx;
	uint32_t rd = __atomic_load_n(&hv_fifo_rd_idx, __ATOMIC_ACQUIRE);

	hv_decim_acc = 0;
	hv_decim_cnt = 0;
	if (wr - rd >= HV_FIFO_RING_SAMPLES) {
		hv_fifo_overruns++;
		return;
	}
	if (avg > 32767) avg = 32767;
	if (avg < -32768) avg = -32768;
	hv_fifo_ring[wr & HV_FIFO_RING_MASK] = (int16_t)avg;
	__atomic_store_n(&hv_fifo_wr_idx, wr + 1u, __ATOMIC_RELEASE);
}

/* From the audio server's I/O thread: never waits. */
static int
haptic_write(__unused dev_t dev, struct uio *uio, __unused int ioflag)
{
	int16_t samples[256];
	int error = 0;

	while (uio_resid(uio) >= 2) {
		user_ssize_t bytes = uio_resid(uio);
		uint32_t peak = 0;

		if (bytes > (user_ssize_t)sizeof(samples)) {
			bytes = sizeof(samples);
		}
		bytes &= ~(user_ssize_t)1;
		if ((error = uiomove((caddr_t)samples, (int)bytes, uio)) != 0) {
			break;
		}
		unsigned first = (unsigned)(bytes / 2);
		uint32_t silent = hv_active ? HV_SILENT_BELOW : SILENT_BELOW;
		uint32_t zc = 0;
		int16_t prev = onset_last_sample;

		for (unsigned i = 0; i < bytes / 2; i++) {
			int16_t s = samples[i];
			uint32_t v = s < 0 ? (uint32_t)-(int32_t)s : (uint32_t)s;

			if (hv_active && hv_fifo_en) {
				hv_fifo_ring_push_48k(s);
			}
			peak = v > peak ? v : peak;
			if (v > silent) {
				if (first == bytes / 2) {
					first = i;
				}
				if ((prev < 0 && s > 0) || (prev > 0 && s < 0)) {
					zc++;
				}
				prev = s;
			}
		}
		onset_last_sample = prev;
		written_frames += (uint64_t)bytes / 2;
		if (peak > silent) {
			uint64_t now = now_us();
			uint32_t before = onset_frames;
			bool onset = heard_us == 0 || quiet_us > heard_us || now - heard_us >= ACTIVE_US;

			if (onset) {
				onset_us = now;
				heard_peak = 0;
				onset_zc = 0;
				before = onset_frames = 0;
			}
			onset_frames = before + (uint32_t)(bytes / 2) - (onset ? first : 0);
			onset_zc += zc;
			heard_us = now;
			if (peak > heard_peak) {
				heard_peak = peak;
			}
			/* the service at once, rather than at its next look, when there is something to decide (serve()) */
			if (onset || (before < settle_frames && onset_frames >= settle_frames) || heard_peak >= LOUD_ENOUGH) {
				thread_wakeup((event_t)&onset_frames);
			}
		} else {
			uint64_t now = now_us();

			if (heard_us > quiet_us && onset_frames < settle_frames) {
				quiet_us = now;
				thread_wakeup((event_t)&onset_frames);  /* a waveform shorter than the settling: it has ended */
			}
			quiet_us = now;
		}
	}
	return error;
}

/*
 * A test's stand-in for Darwin's waveform (board/mic.c, mic_tap=1: the microphone hears the motor): as if
 * a write of this loudness (of 32767) had just come, or silence for 0. The service plays it with all its
 * own limits, as it plays Darwin's.
 */
void
hakios_haptic_pretend(uint32_t peak)
{
	uint64_t now = now_us();

	if (peak <= SILENT_BELOW) {
		quiet_us = now;
		return;
	}
	if (heard_us == 0 || quiet_us > heard_us || now - heard_us >= ACTIVE_US) {
		onset_us = now;
		heard_peak = 0;
		onset_frames = 0;                       /* (no samples: settled by the clock, SETTLE_US) */
	}
	heard_us = now;
	if (peak > heard_peak) {
		heard_peak = peak;
	}
}

static int
haptic_open(__unused dev_t dev, __unused int flags, __unused int type, __unused struct proc *p)
{
	return 0;
}

static const struct cdevsw haptic_cdevsw = {
	.d_open = haptic_open, .d_close = haptic_open, .d_read = eno_rdwrt, .d_write = haptic_write,
	.d_ioctl = eno_ioctl, .d_stop = eno_stop, .d_reset = eno_reset, .d_select = eno_select,
	.d_mmap = eno_mmap, .d_strategy = eno_strat, .d_type = 0
};

/* Start a waveform without waiting for it: once, or (`forever') until stopped. */
static bool
start_waveform(unsigned waveform, bool forever, uint8_t gain)
{
	uint8_t go = 0x01;

	staged = false;
	if (!put(AW_PLAYCFG3, 0x04) || !put(AW_WAVCFG1, (uint8_t)waveform) || !put(AW_WAVCFG2, 0x00) ||
	    !put(AW_WAVCFG9, forever ? 0xf0 : 0x00) || !put(AW_PLAYCFG2, gain)) {
		return false;
	}
	if (!regs_write(AW_PLAYCFG4, &go, 1)) {
		give_up("the start was not acknowledged");
		return false;
	}
	return true;
}

static bool
stop_waveform(void)
{
	uint8_t stop = 0x02;

	if (!regs_write(AW_PLAYCFG4, &stop, 1) || !wait_standby(50)) {
		give_up("it does not stop");
		return false;
	}
	return true;
}

/*
 * A tap's registers set beforehand, while the chip waits in standby: then the tap itself is one write
 * of the go bit (and of the gain, when it is not the last one), about 0.3 ms on this bus, where all of
 * start_waveform()'s writes, each read back, take some 4.5 ms. Nothing else writes them between taps;
 * a vibration (start_waveform(11, true, ...)) does, and they are set again once it is over.
 */
static void
stage_tap(void)
{
	uint8_t gain = tap_gain != 0 ? (uint8_t)tap_gain : android_regs[AW_PLAYCFG2];

	staged = put(AW_PLAYCFG3, 0x04) && put(AW_WAVCFG1, (uint8_t)tap_waveform) && put(AW_WAVCFG2, 0x00) &&
	    put(AW_WAVCFG9, 0x00) && put(AW_PLAYCFG2, gain);
	staged_gain = gain;
}

static bool
start_tap(uint8_t gain)
{
	uint8_t go = 0x01;

	if (!staged) {
		return start_waveform(tap_waveform, false, gain);
	}
	if (gain != staged_gain) {
		if (!put(AW_PLAYCFG2, gain)) {
			return false;
		}
		staged_gain = gain;
	}
	if (!regs_write(AW_PLAYCFG4, &go, 1)) {
		give_up("the start was not acknowledged");
		return false;
	}
	return true;
}

/* the chip's state (GLBRD5: 0 standby, 7 and 11 seen while a waveform plays), 0xff if it cannot be read */
static unsigned
chip_state(void)
{
	uint8_t state = 0xff;

	return get(AW_GLBRD5, &state) ? state & 0x0f : 0xff;
}

/*
 * How strong to play what Darwin plays. Darwin drives its Taptic Engine with waveforms far under full
 * scale for most feedbacks (a tap's peak anywhere from 1000 to 33000 of 32768, a vibration's
 * about 17000), and followed in proportion (gain = Android's * peak / full scale) most of them came
 * out at a tenth of Android's gain or less: not felt at all. Android plays its own clicks and
 * vibrations at its gain, 0x80. So: Android's gain from a third of full scale up, and below that
 * down to five eighths of it for the softest -- never above Android's.
 */
static uint8_t
gain_for(uint32_t peak)
{
	uint32_t top = android_regs[AW_PLAYCFG2], low = top * 5 / 8, third = LOUD_ENOUGH;

	return (uint8_t)(peak >= third ? top : low + (top - low) * peak / third);
}

static void
serve(void)
{
	enum { IDLE, TAP, LOOP, REST } state = IDLE;
	uint64_t since = 0, rest_until = 0, last_look = 0, tap_onset = 0, followed = 0;
	uint8_t playing_gain = 0;
	unsigned follows = 0;                   /* how often the vibration playing now has changed strength */
	int major = cdevsw_add(-1, &haptic_cdevsw);

	if (major < 0 || devfs_make_node(makedev(major, 0), DEVFS_CHAR, UID_ROOT, GID_WHEEL, 0666, "hakios-haptic") == NULL) {
		say("haptic: /dev/hakios-haptic cannot be made\n");
		return;
	}
	say("haptic: THE MOTOR PLAYS WHAT DARWIN PLAYS ON ITS ACTUATOR (/dev/hakios-haptic) from here on, until the run ends\n");
	HakiosHapticsReady();           /* the service Darwin's haptic server waits for (iokit/Kernel/BoardHaptics.cpp) */
	while (!broken) {
		uint64_t now = now_us();
		bool active = heard_us != 0 && now - heard_us < ACTIVE_US;
		uint32_t peak = heard_peak;
		uint8_t gain = gain_for(peak);
		uint8_t tap = tap_gain != 0 ? (uint8_t)tap_gain : gain ? gain : 1;
		uint64_t settle = tap_gain != 0 ? 0 : SETTLE_US;        /* (a fixed gain needs no loudness heard first) */

		switch (state) {
		case IDLE:
		case TAP:
			/*
			 * A waveform of Darwin's that has begun (after a pause: a tap of a series is a tap of its own) is
			 * a tap -- once its first milliseconds are heard: a waveform begins softly, and they say how
			 * loud it is; one that goes on without a pause, a vibration.
			 */
			if (active && onset_us != tap_onset && (onset_frames >= settle_frames || peak >= LOUD_ENOUGH ||
			    quiet_us > heard_us || now - onset_us >= settle)) {
				uint64_t began = onset_us;

				if (state == TAP && !wait_standby(0) && !stop_waveform()) {
					break;
				}
				/* (a fault the chip latched in the last tap, after the last look below, is found here, not once the next plays) */
				if (!healthy("before a tap") || !(state == IDLE ? start_tap(tap) : start_waveform(tap_waveform, false, tap))) {
					break;
				}
				state = TAP;
				since = now;
				tap_onset = began;
				taps++;
				if (taps + loops <= TOLD_EVENTS) {
					uint64_t started = now_us() - began;

					wait_ms(4);
					say("haptic: tap %u: Darwin's waveform peaks at %u of 32768: Android's waveform %u at gain 0x%02x; the "
					    "chip's state %u; started %llu us after the waveform's first write\n", taps, peak, tap_waveform, tap,
					    chip_state(), started);
				}
				break;
			}
			if (state == IDLE) {
				break;
			}
			if (active && quiet_us < tap_onset && now - since > TAP_US) {
				if (stop_waveform() && healthy("before a vibration") && start_waveform(11, true, gain ? gain : 1)) {
					state = LOOP;
					since = followed = now;
					playing_gain = gain ? gain : 1;
					follows = 0;
					loops++;
					heard_peak = 0;
					if (taps + loops <= TOLD_EVENTS) {
						wait_ms(4);
						say("haptic: vibration %u: Darwin goes on playing (peak %u): Android's waveform 11 over and over at "
						    "gain 0x%02x, %u ms at most; the chip's state %u\n", loops, peak, gain ? gain : 1,
						    HAPTIC_MAX_MS, chip_state());
					}
				}
			} else if (!active && now - since > TAP_US) {
				state = wait_standby(0) || stop_waveform() ? IDLE : state;
			}
			break;
		case LOOP:
			/* as strong as Darwin's waveform is now (Android's gain at full scale, never more) */
			if (active && now - followed >= FOLLOW_US) {
				followed = now;
				heard_peak = 0;
				if (peak != 0 && (gain > playing_gain + 8 || gain + 8 < playing_gain)) {
					if (!put(AW_PLAYCFG2, gain)) {
						break;
					}
					playing_gain = gain;
					follows++;
				}
			}
			if (!active || now - since > HAPTIC_MAX_MS * 1000ull) {
				bool cut = now - since > HAPTIC_MAX_MS * 1000ull;

				if (cut) {
					capped++;
					rest_until = now + HAPTIC_MAX_MS * 1000ull;
				}
				if (stop_waveform()) {
					state = rest_until > now ? REST : IDLE;
					if (taps + loops <= TOLD_EVENTS + 1) {
						say("haptic: vibration %u: %s after %llu ms (its strength changed %u times, last to gain 0x%02x); "
						    "the chip is in standby\n", loops, cut ? "CUT at the limit" : "Darwin stopped, and so does the motor",
						    (now - since) / 1000, follows, playing_gain);
					}
				}
			}
			break;
		case REST:
			if (now >= rest_until) {
				state = IDLE;
			}
			break;
		}
		if (!broken && state != IDLE && state != REST && now - last_look > 50000) {
			last_look = now;
			if (!healthy("while playing")) {
				break;
			}
		}
		if (state == IDLE && !staged && !active && !broken) {
			stage_tap();
		}
		/* a look every 4 ms, or at once when haptic_write() has something to decide */
		if (leaving) {
			wait_ms(4);
		} else {
			assert_wait_timeout((event_t)&onset_frames, THREAD_UNINT, 4000, NSEC_PER_USEC);
			thread_block(THREAD_CONTINUE_NULL);
		}
	}
	say("haptic: the motor is given up on (%u taps and %u vibrations played, %u cut at %u ms)\n", taps, loops, capped,
	    HAPTIC_MAX_MS);
	/* the service taken away: audiomxd is not to go on being told that the firmware is ready (not on the way out, where
	 * the chip was put into reset by the run's end, not by a fault, and IOKit is not to be asked to do anything) */
	if (!leaving) {
		HakiosHapticsGone();
	}
}

static void
haptic_thread(__unused void *parameter, __unused wait_result_t result)
{
	tlmm = ml_io_map(TLMM_PHYS, TLMM_SIZE);
	say("haptic: level %u: %s\n", level, level == 1 ? "a look, reading only" : level == 2 ? "the reset released, registers read" :
	    level == 3 ? "the chip configured and its waveforms loaded, nothing played" : level == 4 ? "one effect played" :
	    "the motor for Darwin");
	show_pins();
	if (level >= 2 && !((rd(GPIO_CFG(PIN_RESET)) & CFG_OUTPUT) && (rd(GPIO_IO(PIN_RESET)) & 2))) {
		/* (Android's driver: the pin low, 5 ms, high, and the chip ready for I2C 8 ms later) */
		say("haptic: the reset is released: gpio%u low for 5 ms, then high\n", PIN_RESET);
		reset_pin(false);
		wait_ms(5);
		reset_pin(true);
		wait_ms(8);
	} else if (level >= 2) {
		/*
		 * Found released (a run before this one that did not get to put it back, a panic on the way out): this run is
		 * the chip's all the same, and the run's end holds it in reset as if this run had let it out.
		 */
		say("haptic: the reset is found released already (gpio%u drives high)\n", PIN_RESET);
		released = true;
	}
	if (!chip_answers()) {
		say("haptic: (the reset pin %s)\n", (rd(GPIO_CFG(PIN_RESET)) & CFG_OUTPUT) && (rd(GPIO_IO(PIN_RESET)) & 2) ?
		    "drives high: the chip should answer" : "does not drive high: the chip is held in reset or not powered");
		if (released) {
			give_up("the chip does not answer");
		}
	} else {
		show_registers();
		if (level >= 3 && configure()) {
			if (!load_waveforms()) {
				if (level >= 4 && !broken) {
					say("haptic: Android's waveforms are not in the chip's RAM: nothing is played (not whatever the RAM "
					    "holds after the chip's reset)\n");
				}
			} else if (level == 4) {
				uint32_t effect = 1;

				PE_parse_boot_argn("haptic_effect", &effect, sizeof(effect));
				if (effect < 1 || effect > 10) {
					effect = 1;     /* (the short ones only) */
				}
				(void)play_effect(effect);
			} else if (level == 5) {
				serve();
			}
		}
	}
	say("haptic: done\n");
	thread_terminate(current_thread());
}

/* ---- Qualcomm PMIC HV-Haptics over SPMI (board: haptic-hv { }, feature "haptic-qcom-hv") ------------- */

/*
 * Verified from Garnet live /proc/device-tree (PM8350B qcom,hv-haptics@f000, slave 3),
 * /sys/class/qcom-haptics/lra_frequency_hz (173.4 Hz -> 5767 us), and qcom-hv-haptics.ko:
 *   HAP_CFG  (0x3f0): 0x00..0x05 REV/TYPE/SUBTYPE, 0x0d VMAX step (bit 1: 50 mV else 32 mV),
 *                     0x46 EN_CTL (0x80 enable), 0x48 VMAX, 0x49 DRV_WF_SEL,
 *                     0x4c SPMI_PLAY (0x80 | src; src=2 Pattern1, src=5 FIFO),
 *                     0x50 DRV_SIG_SHAPE (mask 0xcf: drv_sig<<6 | brake_sig<<2 | brake_mode),
 *                     0x5c..0x5d TLRA_OL_HIGH/LOW (us / 5), 0x63 AUTO_RES (bit 7 disables),
 *                     0x66 MOD_STATUS (0x07 play, 0x00 stop), 0x67 VMAX_HDRM, 0x68, 0x72
 *   HAP_PTN  (0x3f1): 0x26 DIRECT_PLAY, 0x30..0x31 PTRN1_TLRA (us / 5),
 *                     0x34..0x4b PTRN1_CFG (24 bytes = 8 x 3-byte tuples),
 *                     0x70..0x77 BRAKE_CFG (8 bytes)
 *   HAP_HBST (0x3f2): 0x41 HBST_EN mirror (bit 7 of 0x46), 0x46 HBST_VREG_CTL, 0x70 STATUS
 */
#define HV_CFG_REV1             0x00
#define HV_CFG_TYPE             0x04
#define HV_CFG_SUBTYPE          0x05
#define HV_CFG_VMAX_CFG_FLAG    0x0d
#define HV_CFG_EN_CTL           0x46
#define HV_CFG_VMAX             0x48
#define HV_CFG_DRV_WF_SEL       0x49
#define HV_CFG_SPMI_PLAY        0x4c
#define HV_CFG_DRV_SIG_SHAPE    0x50
#define HV_CFG_TLRA_OL_HIGH     0x5c
#define HV_CFG_TLRA_OL_LOW      0x5d
#define HV_CFG_TLRA_CL_HIGH     0x5e            /* qcom-hv-haptics.ko haptics_set_fifo: 2-bit MSB */
#define HV_CFG_TLRA_CL_LOW      0x5f            /* qcom-hv-haptics.ko haptics_set_fifo: 8-bit LSB */
#define HV_CFG_AUTO_RES         0x63
#define HV_CFG_MOD_STATUS       0x66
#define HV_CFG_VMAX_HDRM        0x67
#define HV_CFG_CAL_EN           0x68
#define HV_CFG_STATUS_DATA_LSB  0x70            /* write 0x05 to select FIFO fill status */
#define HV_CFG_STATUS_DATA_MSB  0x71            /* write 0x80 to select FIFO fill status */
#define HV_CFG_MISC_STATUS      0x72            /* mask 0x0c: 0x08 FIFO play, 0x04 FIFO stop/brake */
#define HV_CFG_STATUS_RD_MSB    0x09            /* 2-byte status readback MSB (mask 0x03 on hw_type==2) */
#define HV_CFG_STATUS_RD_LSB    0x0a            /* 2-byte status readback LSB */
#define HV_CFG_INT_RT_STS       0x10            /* bit 1: FIFO_EMPTY real-time IRQ status */

#define HV_PTN_FIFO_DATA_0      0x20            /* 4-byte sequential FIFO port (hw_type==2 / PM8350B) */
#define HV_PTN_FIFO_RATE_CFG    0x24            /* mask 0x0f: 0x08 = F_8KHZ (125 us/sample) */
#define HV_PTN_DIRECT_PLAY      0x26
#define HV_PTN_FIFO_EMPTY_CFG   0x2a            /* mask 0x0f: threshold in 40-byte units (hw_type==2) */
#define HV_PTN_PTRN1_TLRA_MSB   0x30
#define HV_PTN_PTRN1_TLRA_LSB   0x31
#define HV_PTN_PTRN1_CFG        0x34
#define HV_PTN_BRAKE_CFG        0x70

#define HV_HBST_EN_CTL          0x41
#define HV_HBST_VREG_CTL        0x46
#define HV_HBST_STATUS          0x70

#define HV_PLAY_SRC_FIFO        0x00            /* qcom-hv-haptics.ko: pattern_src==0 is FIFO (5 is PATTERN_MEM!) */
#define HV_PLAY_SRC_PATTERN1    0x02
#define HV_PLAY_GO              0x80
#define HV_FIFO_RATE_8KHZ       0x08            /* period_str[8] = F_8KHZ in Garnet qcom-hv-haptics.ko */
#define HV_FIFO_DEPTH           640u            /* hw_type==2 (HAP520 / PM8350B): 0x280 bytes */
#define HV_FIFO_BURST           320u            /* max single write in haptics_set_fifo: 0x140 bytes */
#define HV_FIFO_PREFILL         256u            /* 32 ms at 8 kHz (multiple of 4) */
#define HV_FIFO_HIGH_WATER      448u            /* keep FIFO <= 448 bytes to stay low-latency */
#define HV_FIFO_PEAK_MV         3600u           /* brief peak cap <= 3600 mV (first 34 ms, DT qcom,wf-vmax-mv = 0xe10) */
#define HV_FIFO_SUSTAIN_MV      1400u           /* sustained cap <= 1400 mV (Garnet DT qcom,vmax-mv = 0x578) */
#define HV_FIFO_RING_SUSTAIN_MV 3600u           /* ringtone-only sustained cap = 3600 mV (DT qcom,wf-vmax-mv = 0xe10) */
#define HV_FIFO_RING_FLOOR_MV   3000u           /* ringtone-only active floor (69-100% full-scale LRA power during rings) */
#define HAPTIC_RING_MAX_MS      2500u           /* allow full 2.5 s ringtone bursts without premature 1 s CUT */
#define HV_FIFO_BRIEF_FLOOR_MV  2400u           /* brief UI/keyboard click floor: Xiaomi .bin clicks drive 88-100% FS */
#define HV_FIFO_BRIEF_SAMPLES   272u            /* 34 ms at 8 kHz */
#define HV_FIFO_CLICK_GAP_SAMPLES 96u           /* 12 ms at 8 kHz: quiet gap separating discrete clicks */
#define HV_FIFO_CLICK_GAP_US    12000ull        /* 12 ms empty-FIFO pause also re-arms a fresh brief click */
#define HV_FIFO_BRIEF_MIN_READY 32u             /* 4 ms at 8 kHz: start finished short click promptly once writes pause */
#define HV_FIFO_EMPTY_UNIT      40u             /* hw_type==2 threshold unit in qcom-hv-haptics.ko */
#define HV_DRV_SIG_GARNET       0x45            /* drv_sig=1 (sine), brake_sig=1 (sine), brake_mode=1 (OL) */
#define HV_DRV_SIG_MASK         0xcf
#define HV_MAX_MV               3600u           /* Garnet DT effect max: qcom,wf-vmax-mv = 0xe10 */
#define HV_MIN_MV               500u

static volatile bool hv_ringing;

void
hakios_haptic_set_ringing(bool ringing)
{
	if (hv_ringing != ringing) {
		hv_ringing = ringing;
		say("haptic: ringtone boost %s (sustain_cap=%umV floor=%umV max=%ums)\n",
		    ringing ? "ON" : "OFF",
		    ringing ? HV_FIFO_RING_SUSTAIN_MV : HV_FIFO_SUSTAIN_MV,
		    ringing ? HV_FIFO_RING_FLOOR_MV : HV_MIN_MV,
		    ringing ? HAPTIC_RING_MAX_MS : HAPTIC_MAX_MS);
	}
}

#define HV_SPMI_RETRIES         12u             /* retry STATUS_DROPPED under arbiter contention */
#define HV_MAX_CONSEC_ERRS      8u              /* disable only on sustained failures, not 1 transient drop */
#define HV_STATUS_ERR_LIMIT     3u              /* tolerate transient fifo_status drops during active stream */
#define HV_BUZZ_CYCLES          4u              /* 4-tuple resonant buzz (~23.1 ms at 173.4 Hz) */

/*
 * Live Garnet DT qcom,brake-pattern = { 0xff, 0x3f, 0x1f } (verified on r193 silicon readback:
 * brk=ff3f1f00). r193 accidentally wrote this reversed (00 1f 3f ff), causing late-kick rattle.
 */
static const uint8_t hv_garnet_brake[8] = {
	0xff, 0x3f, 0x1f, 0x00, 0x00, 0x00, 0x00, 0x00,
};

/*
 * Crisp Taptic-style Pattern 1 waveforms for PM8350B HAP_PTN (0x34..0x4b, 8 x 3-byte tuples).
 * Verified from Garnet qcom-hv-haptics.ko haptics_set_pattern() (0x629c..0x6308):
 *   byte 0: (f_lra_x2 << 7) | (t_lra_period & 0x07)  [0 = T_LRA, 1 = T_LRA/2]
 *   byte 1: sign (0 = +, 1 = -)
 *   byte 2: amplitude (0x00..0xff; 0x00 stops pattern early and enters active brake)
 */
enum hv_wf_id {
	HV_WF_NONE  = -1,
	HV_WF_TICK  = 0,        /* ultra-crisp ~5.8 ms 1-cycle snap (keyboard / picker / light) */
	HV_WF_CLICK = 1,        /* crisp ~11.5 ms click (toggle / back / volume limit) */
	HV_WF_HEAVY = 2,        /* firm ~17.3 ms thud (app switcher / deep impact) */
	HV_WF_BUZZ  = 3,        /* smooth ~23.1 ms 4-tuple resonant loop (ringtone / alert) */
};

static const char *const hv_wf_names[4] = { "tick", "click", "heavy", "buzz" };

static const uint8_t hv_wf_patterns[4][24] = {
	/* HV_WF_TICK: half-cycle + kick + half-cycle - snap brake (~5.8 ms at 173.4 Hz) */
	[HV_WF_TICK] = {
		0x01, 0x00, 0xdf,  0x01, 0x01, 0x6f,  0x00, 0x00, 0x00,  0x00, 0x00, 0x00,
		0x00, 0x00, 0x00,  0x00, 0x00, 0x00,  0x00, 0x00, 0x00,  0x00, 0x00, 0x00,
	},
	/* HV_WF_CLICK: 1 full cycle +100% / -75% (~11.5 ms + immediate brake) */
	[HV_WF_CLICK] = {
		0x00, 0x00, 0xff,  0x00, 0x01, 0xbf,  0x00, 0x00, 0x00,  0x00, 0x00, 0x00,
		0x00, 0x00, 0x00,  0x00, 0x00, 0x00,  0x00, 0x00, 0x00,  0x00, 0x00, 0x00,
	},
	/* HV_WF_HEAVY: 1.5-cycle punch +0x9f / -0xff / +0x7f (~17.3 ms + immediate brake) */
	[HV_WF_HEAVY] = {
		0x00, 0x00, 0x9f,  0x00, 0x01, 0xff,  0x00, 0x00, 0x7f,  0x00, 0x00, 0x00,
		0x00, 0x00, 0x00,  0x00, 0x00, 0x00,  0x00, 0x00, 0x00,  0x00, 0x00, 0x00,
	},
	/* HV_WF_BUZZ: smooth 4-tuple resonant sine (~23.1 ms at 173.4 Hz, capped at hv_vmax_mv) */
	[HV_WF_BUZZ] = {
		0x00, 0x00, 0x7f,  0x00, 0x00, 0xbf,  0x00, 0x01, 0xbf,  0x00, 0x01, 0x7f,
		0x00, 0x00, 0x00,  0x00, 0x00, 0x00,  0x00, 0x00, 0x00,  0x00, 0x00, 0x00,
	},
};

static struct hakios_spmi hv_arb;
static uint32_t hv_cfg_ch, hv_ptn_ch, hv_hbst_ch;
static bool hv_has_hbst;
static vm_offset_t hv_cfg_wr, hv_ptn_wr, hv_hbst_wr;
static uint32_t hv_vmax_mv, hv_tap_vmax_mv, hv_lra_us, hv_pt_us, hv_vmax_step_mv = 50;
static uint32_t hv_vmax_override;               /* boot-arg haptic_vmax_mv=N, clamped 500..3600 */
static uint32_t hv_sig_val = HV_DRV_SIG_GARNET; /* boot-arg haptic_sig=N (0x45 sine brk, 0x41 square brk) */
static uint8_t hv_orig_auto_res;
static bool hv_auto_res_saved;
static enum hv_wf_id hv_loaded_wf = HV_WF_NONE;
static uint32_t hv_spmi_retries, hv_spmi_drops, hv_consec_errs, hv_dropped_reqs;

static uint32_t
hv_clamp_mv(uint32_t mv)
{
	if (mv < HV_MIN_MV) {
		return HV_MIN_MV;
	}
	return mv > HV_MAX_MV ? HV_MAX_MV : mv;
}

static bool
hv_rd(uint32_t ch, uint8_t reg, uint8_t *bytes, uint32_t count)
{
	const char *problem = NULL;

	for (uint32_t attempt = 0; attempt < HV_SPMI_RETRIES; attempt++) {
		hakios_spmi_lock();
		problem = hakios_spmi_read(hakios_spmi_observer(&hv_arb, ch), reg, bytes, count);
		hakios_spmi_unlock();
		if (problem == NULL) {
			return true;
		}
		if (strcmp(problem, SPMI_SAYS_DROPPED) != 0) {
			break;
		}
		hv_spmi_retries++;
		spin_us(50u + attempt * 25u);
	}
	if (problem != NULL && strcmp(problem, SPMI_SAYS_DROPPED) == 0) {
		hv_spmi_drops++;
	}
	say("haptic: qcom-hv-haptics: read ch=%u reg=%#x (%u) failed: %s (retries=%u drops=%u)\n",
	    ch, reg, count, problem, hv_spmi_retries, hv_spmi_drops);
	return false;
}

static bool
hv_wr(vm_offset_t wr_ch, uint8_t reg, uint8_t value)
{
	const char *problem = NULL;

	if (broken || wr_ch == 0) {
		return false;
	}
	for (uint32_t attempt = 0; attempt < HV_SPMI_RETRIES; attempt++) {
		hakios_spmi_lock();
		problem = hakios_spmi_write(wr_ch, reg, value);
		hakios_spmi_unlock();
		if (problem == NULL) {
			return true;
		}
		if (strcmp(problem, SPMI_SAYS_DROPPED) != 0) {
			break;
		}
		hv_spmi_retries++;
		spin_us(50u + attempt * 25u);
	}
	if (problem != NULL && strcmp(problem, SPMI_SAYS_DROPPED) == 0) {
		hv_spmi_drops++;
	}
	say("haptic: qcom-hv-haptics: write reg=%#x <- %#x failed: %s (retries=%u drops=%u)\n",
	    reg, value, problem, hv_spmi_retries, hv_spmi_drops);
	return false;
}

static bool
hv_wr4(vm_offset_t wr_ch, uint8_t reg, const uint8_t *bytes, uint32_t count)
{
	const char *problem = NULL;

	if (broken || wr_ch == 0) {
		return false;
	}
	for (uint32_t attempt = 0; attempt < HV_SPMI_RETRIES; attempt++) {
		hakios_spmi_lock();
		problem = hakios_spmi_write4(wr_ch, reg, bytes, count);
		hakios_spmi_unlock();
		if (problem == NULL) {
			return true;
		}
		if (strcmp(problem, SPMI_SAYS_DROPPED) != 0) {
			break;
		}
		hv_spmi_retries++;
		spin_us(50u + attempt * 25u);
	}
	if (problem != NULL && strcmp(problem, SPMI_SAYS_DROPPED) == 0) {
		hv_spmi_drops++;
	}
	say("haptic: qcom-hv-haptics: bulk write reg=%#x (%uB) failed: %s (retries=%u drops=%u)\n",
	    reg, count, problem, hv_spmi_retries, hv_spmi_drops);
	return false;
}

static bool
hv_map(void)
{
	uint16_t cfg_id = hakios_board()->haptic_hv.cfg;
	uint16_t ptn_id = hakios_board()->haptic_hv.ptn;
	uint16_t hbst_id = hakios_board()->haptic_hv.hbst;
	bool found_cfg = false, found_ptn = false, found_hbst = false;

	if (!hakios_spmi_map(&hv_arb)) {
		say("haptic: qcom-hv-haptics: SPMI arbiter unavailable (version=%#x)\n", hv_arb.version);
		return false;
	}
	for (uint32_t n = 0; n < hv_arb.channels; n++) {
		uint32_t id = SPMI_ID_OF(hakios_spmi_channel_map(&hv_arb, n));

		if (id == cfg_id) {
			hv_cfg_ch = n;
			found_cfg = true;
		} else if (id == ptn_id) {
			hv_ptn_ch = n;
			found_ptn = true;
		} else if (hbst_id != 0 && id == hbst_id) {
			hv_hbst_ch = n;
			found_hbst = true;
		}
	}
	if (!found_cfg || !found_ptn) {
		say("haptic: qcom-hv-haptics: missing SPMI channel (cfg %#x=%d, ptn %#x=%d, hbst %#x=%d)\n",
		    cfg_id, found_cfg, ptn_id, found_ptn, hbst_id, found_hbst);
		return false;
	}
	hv_has_hbst = found_hbst;
	say("haptic: qcom-hv-haptics: SPMI v%#x cfg=%#x(ch %u owner %u) ptn=%#x(ch %u owner %u) hbst=%#x(ch %u found=%d)\n",
	    hv_arb.version, cfg_id, hv_cfg_ch, hakios_spmi_channel_owner(&hv_arb, hv_cfg_ch),
	    ptn_id, hv_ptn_ch, hakios_spmi_channel_owner(&hv_arb, hv_ptn_ch),
	    hbst_id, hv_hbst_ch, hv_has_hbst);
	if (level >= 3) {
		if (hakios_spmi_channel_owner(&hv_arb, hv_cfg_ch) != hv_arb.system ||
		    hakios_spmi_channel_owner(&hv_arb, hv_ptn_ch) != hv_arb.system) {
			say("haptic: qcom-hv-haptics: cfg/ptn channel not owned by EE %u (read-only)\n", hv_arb.system);
			return false;
		}
		hv_cfg_wr = hakios_spmi_map_write(&hv_arb, hv_cfg_ch);
		hv_ptn_wr = hakios_spmi_map_write(&hv_arb, hv_ptn_ch);
		if (hv_cfg_wr == 0 || hv_ptn_wr == 0) {
			say("haptic: qcom-hv-haptics: failed to map SPMI write channels\n");
			return false;
		}
		if (hv_has_hbst && hakios_spmi_channel_owner(&hv_arb, hv_hbst_ch) == hv_arb.system) {
			hv_hbst_wr = hakios_spmi_map_write(&hv_arb, hv_hbst_ch);
		}
	}
	return true;
}

static bool
hv_show_regs(bool dump_pattern)
{
	uint8_t rev[6] = { 0 }, flag0d = 0, int10 = 0, en46 = 0, vmax48 = 0, wf49 = 0, play4c = 0;
	uint8_t sig50 = 0, tlra[2] = { 0 }, cl5e[2] = { 0 }, ar63 = 0, mod66 = 0, hdrm67 = 0, cal68 = 0, st72 = 0;
	uint8_t r24 = 0, dp26 = 0, r2a = 0, ptlra[2] = { 0 };
	uint8_t hb41 = 0, hb46 = 0, hb70 = 0;

	if (!hv_rd(hv_cfg_ch, HV_CFG_REV1, rev, 6) ||
	    !hv_rd(hv_cfg_ch, HV_CFG_VMAX_CFG_FLAG, &flag0d, 1) ||
	    !hv_rd(hv_cfg_ch, HV_CFG_INT_RT_STS, &int10, 1) ||
	    !hv_rd(hv_cfg_ch, HV_CFG_EN_CTL, &en46, 1) ||
	    !hv_rd(hv_cfg_ch, HV_CFG_VMAX, &vmax48, 1) ||
	    !hv_rd(hv_cfg_ch, HV_CFG_DRV_WF_SEL, &wf49, 1) ||
	    !hv_rd(hv_cfg_ch, HV_CFG_SPMI_PLAY, &play4c, 1) ||
	    !hv_rd(hv_cfg_ch, HV_CFG_DRV_SIG_SHAPE, &sig50, 1) ||
	    !hv_rd(hv_cfg_ch, HV_CFG_TLRA_OL_HIGH, tlra, 2) ||
	    !hv_rd(hv_cfg_ch, HV_CFG_TLRA_CL_HIGH, cl5e, 2) ||
	    !hv_rd(hv_cfg_ch, HV_CFG_AUTO_RES, &ar63, 1) ||
	    !hv_rd(hv_cfg_ch, HV_CFG_MOD_STATUS, &mod66, 1) ||
	    !hv_rd(hv_cfg_ch, HV_CFG_VMAX_HDRM, &hdrm67, 1) ||
	    !hv_rd(hv_cfg_ch, HV_CFG_CAL_EN, &cal68, 1) ||
	    !hv_rd(hv_cfg_ch, HV_CFG_MISC_STATUS, &st72, 1) ||
	    !hv_rd(hv_ptn_ch, HV_PTN_FIFO_RATE_CFG, &r24, 1) ||
	    !hv_rd(hv_ptn_ch, HV_PTN_DIRECT_PLAY, &dp26, 1) ||
	    !hv_rd(hv_ptn_ch, HV_PTN_FIFO_EMPTY_CFG, &r2a, 1) ||
	    !hv_rd(hv_ptn_ch, HV_PTN_PTRN1_TLRA_MSB, ptlra, 2)) {
		return false;
	}
	if (rev[5] == 3 || rev[5] == 4) {
		hv_vmax_step_mv = (flag0d & 0x02) ? 50u : 32u;
	} else {
		hv_vmax_step_mv = 50u;
	}
	if (hv_has_hbst) {
		(void)hv_rd(hv_hbst_ch, HV_HBST_EN_CTL, &hb41, 1);
		(void)hv_rd(hv_hbst_ch, HV_HBST_VREG_CTL, &hb46, 1);
		(void)hv_rd(hv_hbst_ch, HV_HBST_STATUS, &hb70, 1);
	}
	say("haptic: HAP_CFG rev=%u.%u type=%#x sub=%#x 0d=%#x(step=%umV) int10=%#x en=%#x vmax=%#x(%umV) wf=%#x play=%#x "
	    "sig=%#x tlra=%#x(%uus) cl5e=%#x ar=%#x mod=%#x hdrm=%#x cal=%#x st=%#x\n",
	    rev[1], rev[0], rev[4], rev[5], flag0d, hv_vmax_step_mv, int10, en46, vmax48, (uint32_t)vmax48 * hv_vmax_step_mv,
	    wf49, play4c, sig50, (uint32_t)tlra[0] << 8 | tlra[1], ((uint32_t)tlra[0] << 8 | tlra[1]) * 5u,
	    (uint32_t)cl5e[0] << 8 | cl5e[1], ar63, mod66, hdrm67, cal68, st72);
	say("haptic: HAP_PTN r24=%#x dp26=%#x r2a=%#x ptlra=%#x(%uus) HAP_HBST en41=%#x vreg46=%#x st70=%#x\n",
	    r24, dp26, r2a, (uint32_t)ptlra[0] << 8 | ptlra[1], ((uint32_t)ptlra[0] << 8 | ptlra[1]) * 5u,
	    hb41, hb46, hb70);
	if (dump_pattern) {
		uint8_t ptn[24] = { 0 }, brk[8] = { 0 };

		for (uint32_t off = 0; off < 24; off += 8) {
			(void)hv_rd(hv_ptn_ch, (uint8_t)(HV_PTN_PTRN1_CFG + off), ptn + off, 8);
		}
		(void)hv_rd(hv_ptn_ch, HV_PTN_BRAKE_CFG, brk, 8);
		say("haptic: HAP_PTN ptn1[0..11]=%02x%02x%02x %02x%02x%02x %02x%02x%02x %02x%02x%02x\n",
		    ptn[0], ptn[1], ptn[2], ptn[3], ptn[4], ptn[5], ptn[6], ptn[7], ptn[8], ptn[9], ptn[10], ptn[11]);
		say("haptic: HAP_PTN ptn1[12..23]=%02x%02x%02x %02x%02x%02x %02x%02x%02x %02x%02x%02x brk=%02x%02x%02x%02x\n",
		    ptn[12], ptn[13], ptn[14], ptn[15], ptn[16], ptn[17], ptn[18], ptn[19], ptn[20], ptn[21], ptn[22], ptn[23],
		    brk[0], brk[1], brk[2], brk[3]);
	}
	return true;
}

static uint8_t
hv_mv_to_reg(uint32_t mv)
{
	uint32_t step = hv_vmax_step_mv ? hv_vmax_step_mv : 50u;
	uint32_t val = hv_clamp_mv(mv) / step;

	return (uint8_t)(val > 0xffu ? 0xffu : val);
}

static void
hv_stop(void)
{
	if (hv_cfg_wr == 0) {
		return;
	}
	(void)hv_wr(hv_cfg_wr, HV_CFG_SPMI_PLAY, HV_PLAY_SRC_PATTERN1);
	wait_ms(2);
	(void)hv_wr(hv_cfg_wr, HV_CFG_EN_CTL, 0x00);
	(void)hv_wr(hv_cfg_wr, HV_CFG_MOD_STATUS, 0x00);
	if (hv_auto_res_saved) {
		(void)hv_wr(hv_cfg_wr, HV_CFG_AUTO_RES, hv_orig_auto_res);
	}
}

static void
hv_give_up(const char *why)
{
	broken = true;
	say("haptic: qcom-hv-haptics: %s: stopped and disabled\n", why);
	hv_stop();
}

static bool
hv_load_pattern(enum hv_wf_id wf)
{
	if (wf < HV_WF_TICK || wf > HV_WF_BUZZ) {
		return false;
	}
	if (hv_loaded_wf == wf) {
		return true;
	}
	const uint8_t *pat = hv_wf_patterns[wf];
	/* Write active tuples plus one terminating zero tuple (or all 24 bytes on first load). */
	uint32_t count = (hv_loaded_wf == HV_WF_NONE) ? 24u : 15u;

	for (uint32_t i = 0; i < count; i++) {
		if (!hv_wr(hv_ptn_wr, (uint8_t)(HV_PTN_PTRN1_CFG + i), pat[i])) {
			hv_loaded_wf = HV_WF_NONE;
			return false;
		}
	}
	hv_loaded_wf = wf;
	return true;
}

static bool
hv_configure(void)
{
	uint32_t tlra_ticks = hv_lra_us / 5u;
	uint32_t pt_ticks = hv_pt_us / 5u;
	uint8_t sig = 0, ar = 0, rb = 0, ptlra_rb[2] = { 0 }, tlra_rb[2] = { 0 };
	uint8_t vmax_reg = hv_mv_to_reg(hv_vmax_mv);

	if (!hv_rd(hv_cfg_ch, HV_CFG_DRV_SIG_SHAPE, &sig, 1) ||
	    !hv_rd(hv_cfg_ch, HV_CFG_AUTO_RES, &ar, 1)) {
		return false;
	}
	hv_orig_auto_res = ar;
	hv_auto_res_saved = true;

	/* Stop cleanly before modifying configuration/pattern (matches qcom-hv-haptics.ko). */
	if (!hv_wr(hv_cfg_wr, HV_CFG_SPMI_PLAY, HV_PLAY_SRC_PATTERN1) ||
	    !hv_wr(hv_cfg_wr, HV_CFG_EN_CTL, 0x00) ||
	    !hv_wr(hv_cfg_wr, HV_CFG_MOD_STATUS, 0x00)) {
		return false;
	}
	wait_ms(1);

	sig = (uint8_t)((sig & ~HV_DRV_SIG_MASK) | (hv_sig_val & HV_DRV_SIG_MASK));
	if (!hv_wr(hv_cfg_wr, HV_CFG_DRV_SIG_SHAPE, sig) ||
	    !hv_wr(hv_cfg_wr, HV_CFG_TLRA_OL_HIGH, (uint8_t)((tlra_ticks >> 8) & 0x0f)) ||
	    !hv_wr(hv_cfg_wr, HV_CFG_TLRA_OL_LOW, (uint8_t)(tlra_ticks & 0xff)) ||
	    !hv_wr(hv_cfg_wr, HV_CFG_VMAX, vmax_reg) ||
	    !hv_wr(hv_cfg_wr, HV_CFG_AUTO_RES, (uint8_t)(ar | 0x80)) ||
	    !hv_wr(hv_ptn_wr, HV_PTN_PTRN1_TLRA_MSB, (uint8_t)((pt_ticks >> 8) & 0x0f)) ||
	    !hv_wr(hv_ptn_wr, HV_PTN_PTRN1_TLRA_LSB, (uint8_t)(pt_ticks & 0xff))) {
		hv_give_up("config write failed");
		return false;
	}
	hv_loaded_wf = HV_WF_NONE;
	if (!hv_load_pattern(HV_WF_CLICK)) {
		hv_give_up("pattern1 write failed");
		return false;
	}
	for (uint32_t i = 0; i < sizeof(hv_garnet_brake); i++) {
		if (!hv_wr(hv_ptn_wr, (uint8_t)(HV_PTN_BRAKE_CFG + i), hv_garnet_brake[i])) {
			hv_give_up("brake write failed");
			return false;
		}
	}
	/* Read back key registers to verify writes took on silicon. */
	if (!hv_rd(hv_cfg_ch, HV_CFG_VMAX, &rb, 1) || rb != vmax_reg ||
	    !hv_rd(hv_cfg_ch, HV_CFG_TLRA_OL_HIGH, tlra_rb, 2) ||
	    ((uint32_t)tlra_rb[0] << 8 | tlra_rb[1]) != tlra_ticks ||
	    !hv_rd(hv_ptn_ch, HV_PTN_PTRN1_TLRA_MSB, ptlra_rb, 2) ||
	    ((uint32_t)ptlra_rb[0] << 8 | ptlra_rb[1]) != pt_ticks) {
		say("haptic: qcom-hv-haptics: readback mismatch (vmax=%#x/%#x tlra=%#x/%#x ptlra=%#x/%#x)\n",
		    rb, vmax_reg, (uint32_t)tlra_rb[0] << 8 | tlra_rb[1], tlra_ticks,
		    (uint32_t)ptlra_rb[0] << 8 | ptlra_rb[1], pt_ticks);
		hv_give_up("config readback mismatch");
		return false;
	}
	say("haptic: qcom-hv-haptics: configured (vmax=%umV tap=%umV step=%umV lra=%uus pt=%uus sig=%#x brk=%02x%02x%02x%02x wf=4)\n",
	    hv_vmax_mv, hv_tap_vmax_mv, hv_vmax_step_mv, hv_lra_us, hv_pt_us, sig,
	    hv_garnet_brake[0], hv_garnet_brake[1], hv_garnet_brake[2], hv_garnet_brake[3]);
	return true;
}

static void
hv_log_fault_regs(const char *when)
{
	uint8_t st72 = 0, mod66 = 0, ar63 = 0;

	(void)hv_rd(hv_cfg_ch, HV_CFG_MISC_STATUS, &st72, 1);
	(void)hv_rd(hv_cfg_ch, HV_CFG_MOD_STATUS, &mod66, 1);
	(void)hv_rd(hv_cfg_ch, HV_CFG_AUTO_RES, &ar63, 1);
	say("haptic: qcom-hv-haptics: err(%s) consec=%u/%u st72=%#x mod66=%#x ar63=%#x retries=%u drops=%u\n",
	    when, hv_consec_errs, HV_MAX_CONSEC_ERRS, st72, mod66, ar63, hv_spmi_retries, hv_spmi_drops);
}

static bool
hv_record_err(const char *when)
{
	hv_consec_errs++;
	hv_dropped_reqs++;
	hv_log_fault_regs(when);
	if (hv_consec_errs >= HV_MAX_CONSEC_ERRS) {
		hv_give_up("sustained SPMI errors");
		return false;
	}
	hv_stop();
	return false;
}

static bool
hv_play_wf(enum hv_wf_id wf, uint32_t mv)
{
	uint8_t vmax_reg = hv_mv_to_reg(mv);

	if (broken) {
		return false;
	}
	if (!hv_load_pattern(wf)) {
		return hv_record_err("pattern");
	}
	if (!hv_wr(hv_cfg_wr, HV_CFG_VMAX, vmax_reg) ||
	    !hv_wr(hv_cfg_wr, HV_CFG_MOD_STATUS, 0x07)) {
		return hv_record_err("pre-play");
	}
	/* Mirror HAP_HBST+0x46 bit 7 to HAP_HBST+0x41 if present (matches haptics_enable_play). */
	if (hv_has_hbst && hv_hbst_wr != 0) {
		uint8_t hb46 = 0;

		if (hv_rd(hv_hbst_ch, HV_HBST_VREG_CTL, &hb46, 1)) {
			(void)hv_wr(hv_hbst_wr, HV_HBST_EN_CTL, (uint8_t)(hb46 >> 7));
		}
	}
	if (!hv_wr(hv_cfg_wr, HV_CFG_EN_CTL, 0x00)) {
		return hv_record_err("en_reset");
	}
	wait_ms(1);
	if (!hv_wr(hv_cfg_wr, HV_CFG_EN_CTL, 0x80) ||
	    !hv_wr(hv_cfg_wr, HV_CFG_SPMI_PLAY, HV_PLAY_GO | HV_PLAY_SRC_PATTERN1)) {
		return hv_record_err("trigger");
	}
	hv_consec_errs = 0;
	return true;
}

/* Integer sqrt approximation for perceptual strength^0.65-like curve (stronger light taps, crisp ceiling). */
static uint32_t
hv_isqrt(uint32_t x)
{
	uint32_t r = 0, bit = 1u << 30;

	while (bit > x) {
		bit >>= 2;
	}
	while (bit != 0) {
		if (x >= r + bit) {
			x -= r + bit;
			r = (r >> 1) + bit;
		} else {
			r >>= 1;
		}
		bit >>= 2;
	}
	return r;
}

static uint32_t
hv_mv_for(uint32_t peak, uint32_t cap_mv)
{
	uint32_t top = hv_vmax_override != 0 ? hv_vmax_override : cap_mv;
	uint32_t low = hv_vmax_mv * 5u / 8u;
	uint32_t p = peak > LOUD_ENOUGH ? LOUD_ENOUGH : peak;
	uint32_t curve = hv_isqrt(p * 10000u / LOUD_ENOUGH); /* 0..100 */

	if (top < low) {
		low = top;
	}
	return hv_clamp_mv(low + (top - low) * curve / 100u);
}

static uint32_t
hv_pitch_hz_now(void)
{
	uint32_t frames = onset_frames;
	uint32_t zc = onset_zc;

	if (frames < 32 || zc == 0) {
		return 0;
	}
	return (zc * 24000u) / frames; /* 48 kHz / 2 zero crossings per cycle */
}

static enum hv_wf_id
hv_choose_wf(uint32_t peak, uint32_t hz)
{
	if (peak < 3500u || hz >= 220u) {
		return HV_WF_TICK;
	}
	if (peak < 11000u) {
		return HV_WF_CLICK;
	}
	return HV_WF_HEAVY;
}

static void
hv_serve(void)
{
	enum { IDLE, TAP, LOOP, REST } state = IDLE;
	uint64_t since = 0, rest_until = 0, tap_onset = 0, retrig_at = 0;
	uint32_t playing_mv = 0, loop_retrig_us = hv_pt_us * HV_BUZZ_CYCLES;
	int major = cdevsw_add(-1, &haptic_cdevsw);

	if (major < 0 || devfs_make_node(makedev(major, 0), DEVFS_CHAR, UID_ROOT, GID_WHEEL, 0666, "hakios-haptic") == NULL) {
		say("haptic: /dev/hakios-haptic cannot be made\n");
		return;
	}
	say("haptic: qcom-hv-haptics: THE MOTOR PLAYS WHAT DARWIN PLAYS ON ITS ACTUATOR (/dev/hakios-haptic)\n");
	HakiosHapticsReady();
	while (!broken && !leaving) {
		uint64_t now = now_us();
		bool active = heard_us != 0 && now - heard_us < ACTIVE_US;
		uint32_t peak = heard_peak;

		switch (state) {
		case IDLE:
		case TAP:
			if (active && onset_us != tap_onset && (onset_frames >= settle_frames || peak >= LOUD_ENOUGH ||
			    quiet_us > heard_us || now - onset_us >= SETTLE_US)) {
				uint64_t began = onset_us;
				uint32_t hz = hv_pitch_hz_now();
				enum hv_wf_id wf = hv_choose_wf(peak, hz);
				uint32_t mv = hv_mv_for(peak, wf == HV_WF_TICK ? hv_vmax_mv * 3u / 2u : hv_tap_vmax_mv);

				if (!hv_play_wf(wf, mv)) {
					tap_onset = began;
					break;
				}
				state = TAP;
				since = now;
				tap_onset = began;
				playing_mv = mv;
				taps++;
				if (taps + loops <= TOLD_EVENTS || (taps % 50u) == 0) {
					say("haptic: qcom-hv-haptics: tap %u wf=%s peak=%u hz=%u mv=%u brk=%02x%02x%02x%02x "
					    "src=ptn1 start=%lluus retries=%u drops=%u\n",
					    taps, hv_wf_names[wf], peak, hz, mv,
					    hv_garnet_brake[0], hv_garnet_brake[1], hv_garnet_brake[2], hv_garnet_brake[3],
					    now_us() - began, hv_spmi_retries, hv_spmi_drops);
				}
				break;
			}
			if (state == IDLE) {
				break;
			}
			if (active && quiet_us < tap_onset && now - since > TAP_US) {
				uint32_t mv = hv_mv_for(peak, hv_vmax_mv);

				if (hv_play_wf(HV_WF_BUZZ, mv)) {
					state = LOOP;
					since = retrig_at = now;
					playing_mv = mv;
					loops++;
					heard_peak = 0;
					if (taps + loops <= TOLD_EVENTS || (loops % 25u) == 0) {
						say("haptic: qcom-hv-haptics: vib %u wf=buzz peak=%u mv=%u period=%uus (%u ms max) "
						    "retries=%u drops=%u\n",
						    loops, peak, mv, loop_retrig_us, HAPTIC_MAX_MS,
						    hv_spmi_retries, hv_spmi_drops);
					}
				} else {
					hv_stop();
					state = IDLE;
				}
			} else if (!active && now - since > TAP_US) {
				hv_stop();
				state = IDLE;
			}
			break;
		case LOOP:
			if (!active || now - since > HAPTIC_MAX_MS * 1000ull) {
				bool cut = now - since > HAPTIC_MAX_MS * 1000ull;

				if (cut) {
					capped++;
					rest_until = now + HAPTIC_MAX_MS * 1000ull;
				}
				hv_stop();
				state = rest_until > now ? REST : IDLE;
				if (taps + loops <= TOLD_EVENTS + 1 || cut) {
					say("haptic: qcom-hv-haptics: vib %u %s after %llu ms (last %u mV)\n",
					    loops, cut ? "CUT at limit" : "stopped", (now - since) / 1000, playing_mv);
				}
			} else if (now - retrig_at >= loop_retrig_us) {
				uint32_t mv = hv_mv_for(peak, hv_vmax_mv);

				retrig_at = now;
				heard_peak = 0;
				playing_mv = mv;
				(void)hv_play_wf(HV_WF_BUZZ, mv);
			}
			break;
		case REST:
			if (active && onset_us != tap_onset) {
				tap_onset = onset_us;
				hv_dropped_reqs++;
				say("haptic: qcom-hv-haptics: drop reason=cooldown peak=%u left=%llums\n",
				    peak, (rest_until - now) / 1000u);
			}
			if (now >= rest_until) {
				state = IDLE;
			}
			break;
		}
		if (leaving) {
			wait_ms(4);
		} else {
			assert_wait_timeout((event_t)&onset_frames, THREAD_UNINT, 4000, NSEC_PER_USEC);
			thread_block(THREAD_CONTINUE_NULL);
		}
	}
	hv_stop();
	say("haptic: qcom-hv-haptics: stopped (%u taps, %u vibs, %u cut, %u dropped_reqs, %u spmi_retries, %u spmi_drops)\n",
	    taps, loops, capped, hv_dropped_reqs, hv_spmi_retries, hv_spmi_drops);
	if (!leaving) {
		HakiosHapticsGone();
	}
}

/* ---- Real-time 8 kHz 8-bit FIFO streaming (K90-inspired, Garnet qcom-hv-haptics.ko verified) ---- */

static uint32_t hv_fifo_events, hv_fifo_underruns, hv_fifo_faults;
static uint64_t hv_fifo_total_bytes, hv_fifo_total_samples;

static uint32_t
hv_fifo_ring_avail(void)
{
	return __atomic_load_n(&hv_fifo_wr_idx, __ATOMIC_ACQUIRE) - hv_fifo_rd_idx;
}

static uint32_t
hv_fifo_ring_pop(int16_t *out, uint32_t max_count)
{
	uint32_t rd = hv_fifo_rd_idx;
	uint32_t wr = __atomic_load_n(&hv_fifo_wr_idx, __ATOMIC_ACQUIRE);
	uint32_t n = wr - rd;

	if (n > max_count) {
		n = max_count;
	}
	for (uint32_t i = 0; i < n; i++) {
		out[i] = hv_fifo_ring[(rd + i) & HV_FIFO_RING_MASK];
	}
	__atomic_store_n(&hv_fifo_rd_idx, rd + n, __ATOMIC_RELEASE);
	return n;
}

/*
 * Exact Garnet qcom-hv-haptics.ko haptics_get_status_data(0x8005) + haptics_get_fifo_fill_status():
 *   write 0x80 -> HAP_CFG+0x71, 0x05 -> HAP_CFG+0x70, read 2 bytes from HAP_CFG+0x09 (MSB mask 0x03).
 */
static bool
hv_fifo_get_filled(uint32_t *filled_out)
{
	uint8_t buf[2] = { 0, 0 };

	if (!hv_wr(hv_cfg_wr, HV_CFG_STATUS_DATA_MSB, 0x80) ||
	    !hv_wr(hv_cfg_wr, HV_CFG_STATUS_DATA_LSB, 0x05) ||
	    !hv_rd(hv_cfg_ch, HV_CFG_STATUS_RD_MSB, buf, 2)) {
		return false;
	}
	uint32_t filled = (((uint32_t)buf[0] & 0x03u) << 8) | buf[1];

	if (filled > HV_FIFO_DEPTH) {
		filled = HV_FIFO_DEPTH;
	}
	*filled_out = filled;
	return true;
}

/*
 * Write signed 8-bit samples to HAP_PTN+0x20 as atomic 4-byte SPMI burst writes (zero-padded tail),
 * matching Garnet qcom-hv-haptics.ko haptics_update_memory_data() (0x6510..0x6580) for hw_type == 2.
 */
static bool
hv_fifo_write_bytes(const int8_t *data, uint32_t count)
{
	uint32_t off = 0;

	while (off < count) {
		uint8_t quad[4] = { 0, 0, 0, 0 };
		uint32_t n = count - off < 4u ? count - off : 4u;

		for (uint32_t i = 0; i < n; i++) {
			quad[i] = (uint8_t)data[off + i];
		}
		if (!hv_wr4(hv_ptn_wr, HV_PTN_FIFO_DATA_0, quad, 4u)) {
			return false;
		}
		off += n;
	}
	return true;
}

/*
 * Stop FIFO playback cleanly with active brake (matches haptics_stop_fifo_play in qcom-hv-haptics.ko).
 */
static void
hv_fifo_stop(void)
{
	uint8_t r72 = 0, r24 = 0, r2a = 0;

	if (hv_cfg_wr == 0) {
		return;
	}
	/* haptics_enable_play(0): clear GO while keeping SRC_FIFO, then clear rate and brake. */
	(void)hv_wr(hv_cfg_wr, HV_CFG_SPMI_PLAY, HV_PLAY_SRC_FIFO);
	if (hv_rd(hv_ptn_ch, HV_PTN_FIFO_RATE_CFG, &r24, 1)) {
		(void)hv_wr(hv_ptn_wr, HV_PTN_FIFO_RATE_CFG, (uint8_t)(r24 & ~0x0fu));
	}
	if (hv_rd(hv_ptn_ch, HV_PTN_FIFO_EMPTY_CFG, &r2a, 1)) {
		(void)hv_wr(hv_ptn_wr, HV_PTN_FIFO_EMPTY_CFG, (uint8_t)(r2a & ~0x0fu));
	}
	if (hv_rd(hv_cfg_ch, HV_CFG_MISC_STATUS, &r72, 1)) {
		(void)hv_wr(hv_cfg_wr, HV_CFG_MISC_STATUS, (uint8_t)((r72 & ~0x0cu) | 0x04u));
	}
	wait_ms(2);
	(void)hv_wr(hv_cfg_wr, HV_CFG_EN_CTL, 0x00);
	(void)hv_wr(hv_cfg_wr, HV_CFG_MOD_STATUS, 0x00);
}

/*
 * Exact Garnet qcom-hv-haptics.ko sequence verified by live Android SPMI trace (543.282..543.752s,
 * 631.456..631.530s) and disassembly (haptics_upload_effect -> haptics_set_fifo -> haptics_enable_play):
 *   1. Ensure SPMI_PLAY GO=0 (0x4c=0x00, SRC_FIFO=0), write VMAX (0x48)
 *   2. EN_CTL (0x46): 0x00 -> 100us -> 0x80 BEFORE haptics_set_fifo() (hw_type==2 config bit 3)
 *   3. AUTO_RES (0x63): clear bit 7 (Android leaves 0x0a enabled; r16 had 0x8a disabled)
 *   4. FIFO_RATE_CFG (0x24[3:0]=0x08 F_8KHZ)
 *   5. TLRA_CL (0x5e..0x5f): 2-byte big-endian burst (~lra_us / 10; Android writes [0x02, 0x43]=579,
 *      r16 left 0x0000 and drained 0 bytes while raising INT_RT_STS bit 0 -> 0x09!)
 *   6. MISC_STATUS (0x72[3:2]=0x08 FIFO_PLAY)
 *   7. Check filled FIFO room (0x80->0x71, 0x05->0x70, read 0x09..0x0a)
 *   8. Atomic 4-byte SPMI burst writes to HAP_PTN+0x20
 *   9. FIFO_EMPTY_CFG (0x2a[3:0] = thresh / 40)
 *  10. MOD_STATUS (0x66=0x07), do NOT overwrite HAP_HBST+0x41 (ko only reads it)
 *  11. SPMI_PLAY (0x4c=0x80 = GO | SRC_FIFO(0), rising edge last)
 */
static bool
hv_fifo_start(uint32_t mv, const int8_t *data, uint32_t count, uint32_t empty_thresh_bytes, uint32_t *pushed_out)
{
	uint8_t vmax_reg = hv_mv_to_reg(mv);
	uint8_t ar63 = 0, r72 = 0, r24 = 0, r2a = 0, cl_buf[2];
	uint32_t filled = 0, room = 0, n4 = 0;
	uint32_t cl_ticks = (hv_lra_us + 5u) / 10u;
	uint8_t thresh_units = (uint8_t)(empty_thresh_bytes / HV_FIFO_EMPTY_UNIT);

	if (cl_ticks == 0u) {
		cl_ticks = 577u;
	} else if (cl_ticks > 0x3ffu) {
		cl_ticks = 0x3ffu;
	}
	cl_buf[0] = (uint8_t)((cl_ticks >> 8) & 0x03u);
	cl_buf[1] = (uint8_t)(cl_ticks & 0xffu);
	if (thresh_units > 0x0fu) {
		thresh_units = 0x0fu;
	}
	if (!hv_rd(hv_cfg_ch, HV_CFG_AUTO_RES, &ar63, 1) ||
	    !hv_rd(hv_cfg_ch, HV_CFG_MISC_STATUS, &r72, 1) ||
	    !hv_rd(hv_ptn_ch, HV_PTN_FIFO_RATE_CFG, &r24, 1) ||
	    !hv_rd(hv_ptn_ch, HV_PTN_FIFO_EMPTY_CFG, &r2a, 1)) {
		return false;
	}
	if (!hv_wr(hv_cfg_wr, HV_CFG_SPMI_PLAY, HV_PLAY_SRC_FIFO) ||
	    !hv_wr(hv_cfg_wr, HV_CFG_VMAX, vmax_reg)) {
		return false;
	}
	/*
	 * haptics_upload_effect (0x3b44..0x3bb4, hw_type==2 config bit 3) resets EN_CTL 0x00 -> 0x80
	 * BEFORE haptics_set_fifo() pushes FIFO data. Toggling EN_CTL after pushing wiped the initial
	 * prefill (f0=0 on every stuck event in r15/r14/r203 logs).
	 */
	spin_us(100);
	if (!hv_wr(hv_cfg_wr, HV_CFG_EN_CTL, 0x00)) {
		return false;
	}
	spin_us(100);
	if (!hv_wr(hv_cfg_wr, HV_CFG_EN_CTL, 0x80)) {
		return false;
	}
	wait_ms(1);
	/* Enable auto-res tracking (clear bit 7 -> 0x0a on Garnet) as haptics_upload_effect does for FIFO. */
	if ((ar63 & 0x80u) != 0u && !hv_wr(hv_cfg_wr, HV_CFG_AUTO_RES, (uint8_t)(ar63 & ~0x80u))) {
		return false;
	}
	if (!hv_wr(hv_ptn_wr, HV_PTN_FIFO_RATE_CFG, (uint8_t)((r24 & ~0x0fu) | HV_FIFO_RATE_8KHZ)) ||
	    !hv_wr4(hv_cfg_wr, HV_CFG_TLRA_CL_HIGH, cl_buf, 2u) ||
	    !hv_wr(hv_cfg_wr, HV_CFG_MISC_STATUS, (uint8_t)((r72 & ~0x0cu) | 0x08u))) {
		return false;
	}
	if (!hv_fifo_get_filled(&filled)) {
		return false;
	}
	room = filled < HV_FIFO_DEPTH ? (HV_FIFO_DEPTH - filled) : 0u;
	n4 = count < room ? count : (room & ~3u);
	if (n4 > HV_FIFO_BURST) {
		n4 = HV_FIFO_BURST;
	}
	if (n4 < 4u || !hv_fifo_write_bytes(data, n4)) {
		return false;
	}
	if (pushed_out != NULL) {
		*pushed_out = n4;
	}
	if (!hv_wr(hv_ptn_wr, HV_PTN_FIFO_EMPTY_CFG, (uint8_t)((r2a & ~0x0fu) | thresh_units)) ||
	    !hv_wr(hv_cfg_wr, HV_CFG_MOD_STATUS, 0x07)) {
		return false;
	}
	/*
	 * qcom-hv-haptics.ko haptics_enable_play(1) writes (0x80 | play_src) = 0x80 to SPMI_PLAY (0x4c)
	 * because SRC_FIFO is 0 (0x05 is PATTERN_MEM).
	 */
	return hv_wr(hv_cfg_wr, HV_CFG_SPMI_PLAY, HV_PLAY_GO | HV_PLAY_SRC_FIFO);
}

/*
 * K90-inspired voltage cap: brief peak <= 3600 mV (first 34 ms), sustained <= 1400 mV.
 */
static uint32_t
hv_fifo_cap_mv(uint32_t played_samples)
{
	uint32_t sustain = hv_ringing ? HV_FIFO_RING_SUSTAIN_MV : HV_FIFO_SUSTAIN_MV;
	uint32_t cap = (played_samples < HV_FIFO_BRIEF_SAMPLES) ? HV_FIFO_PEAK_MV : sustain;

	if (hv_vmax_override != 0 && hv_vmax_override < cap) {
		cap = hv_vmax_override;
	}
	return hv_clamp_mv(cap);
}

static uint32_t
hv_fifo_mv_for_chunk_mode(const int16_t *pcm, uint32_t count, uint32_t played_samples, bool brief_click)
{
	uint32_t peak = 0, max_diff = 0;
	uint32_t cap = hv_fifo_cap_mv(played_samples);
	int32_t prev = 0;

	for (uint32_t i = 0; i < count; i++) {
		int32_t s = pcm[i];
		uint32_t a = s < 0 ? (uint32_t)-s : (uint32_t)s;

		if (a > peak) peak = a;
		if (i > 0) {
			int32_t d = s - prev;
			uint32_t ad = d < 0 ? (uint32_t)-d : (uint32_t)d;

			if (ad > max_diff) max_diff = ad;
		}
		prev = s;
	}
	/* Weight amplitude with slew/frequency proxy (K90 v4 lesson: low-freq soft, high-freq crisp). */
	uint32_t metric = peak;
	uint32_t diff_scaled = max_diff * 4u;

	if (diff_scaled > metric) {
		metric = (metric + diff_scaled) / 2u;
	}
	if (brief_click && played_samples < HV_FIFO_BRIEF_SAMPLES) {
		/*
		 * Brief keyboard/UI clicks on iOS Actuator peak at ~6277-15750/32767 (2-5 cycles, 10-27 ms).
		 * Real Garnet Xiaomi click .bin waveforms (0_click/2_tick/5_heavyClick/181_signalKeyUnit) drive
		 * 88-100% FS for 8.6-15.4 ms against DT wf-vmax-mv = 3600 mV. Scaling against 32767 without a
		 * tactile floor starved keyboard taps at ~1548-1836 mV (18-26% power). Use Pattern 1's
		 * LOUD_ENOUGH (1/3 FS) normalization with a 2400 mV floor while respecting cap/override.
		 */
		uint32_t low = HV_FIFO_BRIEF_FLOOR_MV;
		uint32_t p = metric > LOUD_ENOUGH ? LOUD_ENOUGH : metric;
		uint32_t curve = hv_isqrt((p * 10000u) / LOUD_ENOUGH); /* 0..100 */

		if (low > cap) {
			low = cap;
		}
		uint32_t mv = low + ((cap - low) * curve) / 100u;

		return mv < HV_MIN_MV ? HV_MIN_MV : (mv > cap ? cap : mv);
	}
	if (metric > 32767u) metric = 32767u;
	if (hv_ringing && peak > HV_SILENT_BELOW) {
		uint32_t low = HV_FIFO_RING_FLOOR_MV;
		uint32_t p = metric > LOUD_ENOUGH ? LOUD_ENOUGH : metric;
		uint32_t curve = hv_isqrt((p * 10000u) / LOUD_ENOUGH); /* 0..100 */

		if (low > cap) {
			low = cap;
		}
		uint32_t mv = low + ((cap - low) * curve) / 100u;

		return mv < HV_MIN_MV ? HV_MIN_MV : (mv > cap ? cap : mv);
	}
	/*
	 * Continuous FIFO curve (unchanged when not ringing),
	 * preserving exact 3600 mV brief / 1400 mV sustained caps.
	 */
	uint32_t curve = hv_isqrt((metric * 10000u) / 32767u); /* 0..100 */
	uint32_t mv = (cap * curve) / 100u;

	return mv < HV_MIN_MV ? HV_MIN_MV : (mv > cap ? cap : mv);
}

static uint32_t
hv_fifo_mv_for_chunk(const int16_t *pcm, uint32_t count, uint32_t played_samples)
{
	return hv_fifo_mv_for_chunk_mode(pcm, count, played_samples, false);
}

static void
hv_fifo_quantize_s8(const int16_t *pcm, int8_t *out, uint32_t count, uint32_t chunk_peak)
{
	uint32_t scale = chunk_peak > 256u ? chunk_peak : 256u;

	for (uint32_t i = 0; i < count; i++) {
		int32_t v = ((int32_t)pcm[i] * 127) / (int32_t)scale;

		if (v > 127) v = 127;
		if (v < -127) v = -127;
		out[i] = (int8_t)v;
	}
}

static uint32_t
hv_pcm_peak_u16(const int16_t *pcm, uint32_t count)
{
	uint32_t peak = 0;

	for (uint32_t i = 0; i < count; i++) {
		uint32_t a = pcm[i] < 0 ? (uint32_t)-(int32_t)pcm[i] : (uint32_t)pcm[i];

		if (a > peak) peak = a;
	}
	return peak;
}

static uint32_t
hv_pcm_active_count(const int16_t *pcm, uint32_t count)
{
	uint32_t active = 0;

	for (uint32_t i = 0; i < count; i++) {
		uint32_t a = pcm[i] < 0 ? (uint32_t)-(int32_t)pcm[i] : (uint32_t)pcm[i];

		if (a > HV_SILENT_BELOW) {
			active++;
		}
	}
	return active;
}

/*
 * Once >= 12 ms of silence has already been written to the hardware FIFO, stop forwarding
 * pure-zero CoreAudio chunks so the FIFO drains naturally and STREAMING returns to IDLE
 * between discrete keyboard clicks instead of hitting a false 1 s CUT + 1 s REST.
 */
static bool
hv_fifo_skip_silent_write(uint32_t peak, uint32_t quiet_run)
{
	return peak <= HV_SILENT_BELOW && quiet_run >= HV_FIFO_CLICK_GAP_SAMPLES;
}

/*
 * Safety cut (max 1 s continuous vibration, 1 s cooldown):
 * - Continuous vibration (rearms == 0): cuts at 1000 ms wall clock or 8000 samples (unchanged).
 * - Rapid discrete clicks (rearms > 0): never cuts purely on silent CoreAudio gaps; still cuts
 *   at 1000 ms continuous pulse, 1000 ms cumulative active samples, or 4 s wall-clock failsafe.
 */
static bool
hv_fifo_should_cut(uint64_t elapsed_us, uint32_t ev_samples, uint32_t active_samples,
    uint32_t pulse_samples, uint32_t rearms)
{
	uint32_t max_ms = hv_ringing ? HAPTIC_RING_MAX_MS : HAPTIC_MAX_MS;
	uint32_t max_samples = max_ms * 8u; /* 8 kHz FIFO rate */

	if (pulse_samples >= max_samples || active_samples >= max_samples) {
		return true;
	}
	if (rearms == 0) {
		return elapsed_us > (max_ms * 1000ull) || ev_samples >= max_samples;
	}
	return elapsed_us > (4ull * max_ms * 1000ull);
}

/*
 * Track quiet gaps inside a STREAMING event so rapid-typing clicks chained in one event each
 * re-arm a fresh brief-click pulse (<=34 ms, <=3600 mV) instead of collapsing to 1400 mV
 * (~612 mV on typical 6277/32767 key ticks) after the first 34 ms. Continuous tones (no
 * >=12 ms quiet gap) never re-arm, stay capped at 1400 mV after 34 ms, and cut at 1 s.
 */
static void
hv_fifo_pulse_step(const int16_t *pcm, uint32_t count, bool fifo_empty_gap,
    uint32_t *quiet_run, uint32_t *pulse_samples, bool *brief, uint32_t *rearms,
    uint32_t *mv_played_out, bool *mv_brief_out, uint32_t *gap_max_out)
{
	bool picked = false;
	uint32_t mv_played = *pulse_samples;
	bool mv_brief = *brief;

	if (fifo_empty_gap && *quiet_run < HV_FIFO_CLICK_GAP_SAMPLES) {
		*quiet_run = HV_FIFO_CLICK_GAP_SAMPLES;
	}
	if (gap_max_out != NULL && *quiet_run > *gap_max_out) {
		*gap_max_out = *quiet_run;
	}
	for (uint32_t i = 0; i < count; i++) {
		int32_t s = pcm[i];
		uint32_t a = s < 0 ? (uint32_t)-s : (uint32_t)s;

		if (a <= HV_SILENT_BELOW) {
			if (*quiet_run < UINT32_MAX) {
				(*quiet_run)++;
			}
			if (gap_max_out != NULL && *quiet_run > *gap_max_out) {
				*gap_max_out = *quiet_run;
			}
		} else {
			if (*quiet_run >= HV_FIFO_CLICK_GAP_SAMPLES) {
				*pulse_samples = 0;
				*brief = true;
				(*rearms)++;
				mv_played = 0;
				mv_brief = true;
				picked = true;
			} else if (!picked) {
				mv_played = *pulse_samples;
				mv_brief = *brief;
				picked = true;
			}
			*quiet_run = 0;
			(*pulse_samples)++;
		}
	}
	if (*pulse_samples >= HV_FIFO_BRIEF_SAMPLES) {
		*brief = false;
	}
	if (mv_played_out != NULL) {
		*mv_played_out = mv_played;
	}
	if (mv_brief_out != NULL) {
		*mv_brief_out = mv_brief;
	}
}

static void
hv_serve_fifo(void)
{
	enum { IDLE, STREAMING, REST } state = IDLE;
	uint64_t ev_start = 0, rest_until = 0, last_nonzero_us = 0;
	uint32_t ev_samples = 0, ev_bytes = 0, ev_peak_mv = 0, ev_min_mv = 0, ev_under = 0, playing_mv = 0;
	uint32_t ev_f0 = 0, ev_fmin = 0, ev_fmax = 0, ev_retrig = 0, ev_status_errs = 0;
	uint32_t ev_quiet_run = 0, ev_pulse_samples = 0, ev_active_samples = 0, ev_rearms = 0, ev_gap_max = 0;
	bool ev_brief = false;
	uint8_t ev_int0 = 0;
	int16_t pcm[HV_FIFO_BURST];
	int8_t s8[HV_FIFO_BURST];
	int major = cdevsw_add(-1, &haptic_cdevsw);

	if (major < 0 || devfs_make_node(makedev(major, 0), DEVFS_CHAR, UID_ROOT, GID_WHEEL, 0666, "hakios-haptic") == NULL) {
		say("haptic: /dev/hakios-haptic cannot be made\n");
		return;
	}
	say("haptic: qcom-hv-haptics: fifo=1 real-time 48kHz->8kHz 8-bit streaming enabled "
	    "(depth=%u burst=%u peak_cap=%umV sustain_cap=%umV max=%ums, haptic_fifo=0 to revert)\n",
	    HV_FIFO_DEPTH, HV_FIFO_BURST, HV_FIFO_PEAK_MV, HV_FIFO_SUSTAIN_MV, HAPTIC_MAX_MS);
	HakiosHapticsReady();

	while (!broken && !leaving) {
		uint64_t now = now_us();
		uint32_t avail = hv_fifo_ring_avail();

		switch (state) {
		case IDLE: {
			/* Wait for enough prefill (32 ms at 8 kHz) so ringtones cannot underrun on a 44-byte fragment.
			 * For short finished keyboard/UI clicks (quiet_us > heard_us), flush promptly once >= 4 ms
			 * has arrived; otherwise flush after writes pause for >= 12 ms. */
			if (avail == 0) {
				break;
			}
			bool writes_quiet = quiet_us > heard_us;
			bool short_ready = writes_quiet && avail >= HV_FIFO_BRIEF_MIN_READY;

			if (avail < HV_FIFO_PREFILL && !short_ready && (now - heard_us) < 12000ull) {
				break;
			}
			uint32_t want = avail < HV_FIFO_PREFILL ? avail : HV_FIFO_PREFILL;
			uint32_t n = hv_fifo_ring_pop(pcm, want);
			uint32_t peak = hv_pcm_peak_u16(pcm, n);

			if (peak <= HV_SILENT_BELOW) {
				break;
			}
			/* Align to 4-byte FIFO burst boundary. */
			uint32_t n4 = (n + 3u) & ~3u;

			if (n4 > HV_FIFO_BURST) n4 = HV_FIFO_BURST;
			for (uint32_t i = n; i < n4; i++) {
				pcm[i] = 0;
			}
			uint32_t avail_after = hv_fifo_ring_avail();
			bool is_brief = (avail_after < HV_FIFO_PREFILL) && (writes_quiet || n < HV_FIFO_PREFILL);
			uint32_t mv = hv_fifo_mv_for_chunk_mode(pcm, n, 0, is_brief);

			hv_fifo_quantize_s8(pcm, s8, n4, peak);
			uint32_t pushed = 0;

			if (!hv_fifo_start(mv, s8, n4, avail_after > 0 ? 160u : 0u, &pushed)) {
				hv_fifo_faults++;
				(void)hv_record_err("fifo_start");
				hv_fifo_stop();
				break;
			}
			hv_consec_errs = 0;
			state = STREAMING;
			ev_start = last_nonzero_us = now;
			ev_samples = n;
			ev_bytes = pushed;
			ev_peak_mv = mv;
			ev_min_mv = mv;
			playing_mv = mv;
			ev_under = 0;
			ev_f0 = 0;
			ev_fmin = HV_FIFO_DEPTH;
			ev_fmax = 0;
			ev_retrig = 0;
			ev_status_errs = 0;
			ev_quiet_run = 0;
			ev_pulse_samples = 0;
			ev_active_samples = hv_pcm_active_count(pcm, n);
			ev_rearms = 0;
			ev_gap_max = 0;
			ev_brief = is_brief;
			hv_fifo_pulse_step(pcm, n, false, &ev_quiet_run, &ev_pulse_samples, &ev_brief, &ev_rearms, NULL, NULL,
			    &ev_gap_max);
			ev_int0 = 0;
			(void)hv_fifo_get_filled(&ev_f0);
			(void)hv_rd(hv_cfg_ch, HV_CFG_INT_RT_STS, &ev_int0, 1);
			if (ev_f0 < ev_fmin) ev_fmin = ev_f0;
			if (ev_f0 > ev_fmax) ev_fmax = ev_f0;
			hv_fifo_events++;
			hv_fifo_total_samples += n;
			hv_fifo_total_bytes += pushed;
			break;
		}
		case STREAMING: {
			uint32_t filled = 0;
			bool cut = hv_fifo_should_cut(now - ev_start, ev_samples, ev_active_samples, ev_pulse_samples, ev_rearms);

			if (cut) {
				uint8_t st72 = 0, mod66 = 0, ar63 = 0, en46 = 0, play4c = 0;
				uint8_t int10 = 0, r24 = 0, r2a = 0, cl5e[2] = { 0 }, hb41 = 0;

				(void)hv_fifo_get_filled(&filled);
				(void)hv_rd(hv_cfg_ch, HV_CFG_INT_RT_STS, &int10, 1);
				(void)hv_rd(hv_cfg_ch, HV_CFG_MISC_STATUS, &st72, 1);
				(void)hv_rd(hv_cfg_ch, HV_CFG_MOD_STATUS, &mod66, 1);
				(void)hv_rd(hv_cfg_ch, HV_CFG_AUTO_RES, &ar63, 1);
				(void)hv_rd(hv_cfg_ch, HV_CFG_EN_CTL, &en46, 1);
				(void)hv_rd(hv_cfg_ch, HV_CFG_SPMI_PLAY, &play4c, 1);
				(void)hv_rd(hv_cfg_ch, HV_CFG_TLRA_CL_HIGH, cl5e, 2);
				(void)hv_rd(hv_ptn_ch, HV_PTN_FIFO_RATE_CFG, &r24, 1);
				(void)hv_rd(hv_ptn_ch, HV_PTN_FIFO_EMPTY_CFG, &r2a, 1);
				if (hv_has_hbst) {
					(void)hv_rd(hv_hbst_ch, HV_HBST_EN_CTL, &hb41, 1);
				}
				capped++;
				rest_until = now + (HAPTIC_MAX_MS * 1000ull);
				hv_fifo_stop();
				state = REST;
				say("haptic: qcom-hv-haptics: fifo=1 ev=%u CUT bytes=%u samples=%u active=%u peak_mv=%u min_mv=%u rearm=%u gap_max=%u dur=%llums "
				    "f0=%u fmin=%u fmax=%u filled=%u avail=%u retrig=%u int0=%#x int10=%#x r24=%#x r2a=%#x cl5e=%#x hb41=%#x "
				    "st72=%#x mod66=%#x ar63=%#x en46=%#x play4c=%#x under=%u over=%u faults=%u retries=%u drops=%u\n",
				    hv_fifo_events, ev_bytes, ev_samples, ev_active_samples, ev_peak_mv, ev_min_mv, ev_rearms, ev_gap_max,
				    (now - ev_start) / 1000u,
				    ev_f0, ev_fmin, ev_fmax, filled, avail, ev_retrig, ev_int0, int10, r24, r2a,
				    (uint32_t)cl5e[0] << 8 | cl5e[1], hb41, st72, mod66, ar63, en46, play4c,
				    ev_under, hv_fifo_overruns, hv_fifo_faults, hv_spmi_retries, hv_spmi_drops);
				break;
			}

			bool need_retrigger = false;
			if (!hv_fifo_get_filled(&filled)) {
				ev_status_errs++;
				hv_fifo_faults++;
				if (ev_status_errs < HV_STATUS_ERR_LIMIT) {
					hv_log_fault_regs("fifo_status_retry");
					break;
				}
				(void)hv_record_err("fifo_status");
				hv_fifo_stop();
				state = IDLE;
				break;
			}
			ev_status_errs = 0;
			if (filled < ev_fmin) ev_fmin = filled;
			if (filled > ev_fmax) ev_fmax = filled;
			if (filled == 0 && avail > 0) {
				/* Avoid immediate re-underrun on a 44-byte (5.5 ms) fragment: wait briefly for >=128 B unless writes paused. */
				if (avail < 128u && (now - heard_us) < 12000ull) {
					break;
				}
			}
			if (avail > 0 && filled < HV_FIFO_HIGH_WATER) {
				uint32_t room = HV_FIFO_DEPTH - filled;
				uint32_t want = avail < room ? avail : room;

				if (want > HV_FIFO_BURST) want = HV_FIFO_BURST;
				uint32_t n = hv_fifo_ring_pop(pcm, want);
				uint32_t peak = hv_pcm_peak_u16(pcm, n);
				uint32_t active_n = hv_pcm_active_count(pcm, n);
				bool was_quiet_gap = ev_quiet_run >= HV_FIFO_CLICK_GAP_SAMPLES;
				bool empty_gap = (filled == 0 && (now - last_nonzero_us) >= HV_FIFO_CLICK_GAP_US);
				uint32_t mv_played = 0;
				bool mv_brief = false;

				hv_fifo_pulse_step(pcm, n, empty_gap, &ev_quiet_run, &ev_pulse_samples, &ev_brief, &ev_rearms,
				    &mv_played, &mv_brief, &ev_gap_max);
				ev_active_samples += active_n;
				if (peak > HV_SILENT_BELOW) {
					last_nonzero_us = now;
					if (filled == 0) {
						need_retrigger = true;
						if (!was_quiet_gap) {
							ev_under++;
							hv_fifo_underruns++;
						}
					}
				}
				if (!hv_fifo_skip_silent_write(peak, ev_quiet_run)) {
					uint32_t n4 = (n + 3u) & ~3u;

					if (n4 > HV_FIFO_BURST) n4 = HV_FIFO_BURST;
					if (n4 > room) n4 = room & ~3u;
					if (n4 >= 4u) {
						for (uint32_t i = n; i < n4; i++) {
							pcm[i] = 0;
						}
						if (peak > HV_SILENT_BELOW) {
							uint32_t mv = hv_fifo_mv_for_chunk_mode(pcm, n, mv_played, mv_brief);

							if (mv != playing_mv) {
								(void)hv_wr(hv_cfg_wr, HV_CFG_VMAX, hv_mv_to_reg(mv));
								playing_mv = mv;
							}
							if (mv > ev_peak_mv) ev_peak_mv = mv;
							if (ev_min_mv == 0 || mv < ev_min_mv) ev_min_mv = mv;
						}
						hv_fifo_quantize_s8(pcm, s8, n4, peak > HV_SILENT_BELOW ? peak : 256u);
						if (!hv_fifo_write_bytes(s8, n4)) {
							hv_fifo_faults++;
							(void)hv_record_err("fifo_push");
							hv_fifo_stop();
							state = IDLE;
							break;
						}
						if (need_retrigger && peak > HV_SILENT_BELOW) {
							/* Toggle GO 0->1 while keeping EN_CTL=0x80 so hardware retriggers without flushing FIFO. */
							(void)hv_wr(hv_cfg_wr, HV_CFG_SPMI_PLAY, HV_PLAY_SRC_FIFO);
							(void)hv_wr(hv_cfg_wr, HV_CFG_MOD_STATUS, 0x07);
							(void)hv_wr(hv_cfg_wr, HV_CFG_SPMI_PLAY, HV_PLAY_GO | HV_PLAY_SRC_FIFO);
							ev_retrig++;
						}
						ev_samples += n;
						ev_bytes += n4;
						hv_fifo_total_samples += n;
						hv_fifo_total_bytes += n4;
					}
				}
			}
			/* End of event: FIFO drained and silence for >= 30 ms. */
			if (filled == 0 && (now - last_nonzero_us) >= ACTIVE_US) {
				hv_fifo_stop();
				state = IDLE;
				if (hv_fifo_events <= TOLD_EVENTS || (hv_fifo_events % 50u) == 0) {
					uint8_t cl_ok[2] = { 0 }, ar_ok = 0;

					(void)hv_rd(hv_cfg_ch, HV_CFG_TLRA_CL_HIGH, cl_ok, 2);
					(void)hv_rd(hv_cfg_ch, HV_CFG_AUTO_RES, &ar_ok, 1);
					say("haptic: qcom-hv-haptics: fifo=1 ev=%u bytes=%u samples=%u active=%u peak_mv=%u min_mv=%u brief=%u rearm=%u gap_max=%u "
					    "sustain_cap=%u dur=%llums f0=%u fmin=%u fmax=%u int0=%#x cl5e=%#x ar63=%#x "
					    "under=%u over=%u faults=%u rate=8kHz src=fifo retries=%u drops=%u\n",
					    hv_fifo_events, ev_bytes, ev_samples, ev_active_samples, ev_peak_mv, ev_min_mv, ev_brief ? 1u : 0u, ev_rearms, ev_gap_max, hv_ringing ? HV_FIFO_RING_SUSTAIN_MV : HV_FIFO_SUSTAIN_MV,
					    (now - ev_start) / 1000u, ev_f0, ev_fmin, ev_fmax, ev_int0,
					    (uint32_t)cl_ok[0] << 8 | cl_ok[1], ar_ok,
					    ev_under, hv_fifo_overruns, hv_fifo_faults,
					    hv_spmi_retries, hv_spmi_drops);
				}
			}
			break;
		}
		case REST:
			/* Discard queued samples during cooldown. */
			if (avail > 0) {
				(void)hv_fifo_ring_pop(pcm, avail < HV_FIFO_BURST ? avail : HV_FIFO_BURST);
				hv_dropped_reqs++;
			}
			if (now >= rest_until) {
				state = IDLE;
			}
			break;
		}

		if (leaving) {
			wait_ms(4);
		} else {
			assert_wait_timeout((event_t)&onset_frames, THREAD_UNINT, 4000, NSEC_PER_USEC);
			thread_block(THREAD_CONTINUE_NULL);
		}
	}
	hv_fifo_stop();
	say("haptic: qcom-hv-haptics: fifo=1 stopped (ev=%u bytes=%llu samples=%llu cut=%u under=%u over=%u faults=%u "
	    "spmi_retries=%u spmi_drops=%u)\n",
	    hv_fifo_events, hv_fifo_total_bytes, hv_fifo_total_samples, capped,
	    hv_fifo_underruns, hv_fifo_overruns, hv_fifo_faults, hv_spmi_retries, hv_spmi_drops);
	if (!leaving) {
		HakiosHapticsGone();
	}
}

static void
hv_haptic_thread(__unused void *parameter, __unused wait_result_t result)
{
	say("haptic: qcom-hv-haptics: level %u\n", level);
	if (hv_map() && hv_show_regs(level >= 2)) {
		if (level >= 3 && hv_configure()) {
			if (level == 4) {
				uint32_t mv = hv_vmax_override != 0 ? hv_vmax_override : hv_tap_vmax_mv;

				say("haptic: qcom-hv-haptics: playing one click tap at %u mV (pt=%uus)\n", mv, hv_pt_us);
				if (hv_play_wf(HV_WF_CLICK, mv)) {
					wait_ms(30);
				}
				hv_stop();
			} else if (level == 5) {
				if (hv_fifo_en) {
					hv_serve_fifo();
				} else {
					hv_serve();
				}
			}
		}
	}
	say("haptic: qcom-hv-haptics: done\n");
	thread_terminate(current_thread());
}

void
hakios_haptic_init(void)
{
	thread_t thread;

	if (!PE_parse_boot_argn("haptic", &level, sizeof(level)) || level == 0) {
		return;
	}
	if (level > 5) {
		level = 5;
	}
	if (hakios_board_has(HAKIOS_HAS_HAPTIC_QCOM_HV)) {
		const struct hakios_board *board = hakios_board();

		if (board->haptic_hv.cfg == 0 || board->haptic_hv.ptn == 0 || board->haptic_hv.lra_us == 0) {
			say("haptic: qcom-hv-haptics: disabled: incomplete haptic-hv { } in board.dts\n");
			level = 0;
			return;
		}
		hv_vmax_mv = hv_clamp_mv(board->haptic_hv.vmax_mv);
		hv_tap_vmax_mv = hv_clamp_mv(board->haptic_hv.tap_vmax_mv ? board->haptic_hv.tap_vmax_mv : hv_vmax_mv);
		hv_lra_us = board->haptic_hv.lra_us;
		hv_pt_us = hv_lra_us; /* tuned to LRA resonance (173.4 Hz), not DT effect_0's detuned 6667 us */
		if (PE_parse_boot_argn("haptic_pt_us", &hv_pt_us, sizeof(hv_pt_us)) && (hv_pt_us < 4000u || hv_pt_us > 10000u)) {
			hv_pt_us = hv_lra_us;
		}
		if (PE_parse_boot_argn("haptic_sig", &hv_sig_val, sizeof(hv_sig_val))) {
			hv_sig_val &= HV_DRV_SIG_MASK;
		}
		if (PE_parse_boot_argn("haptic_vmax_mv", &hv_vmax_override, sizeof(hv_vmax_override)) && hv_vmax_override != 0) {
			hv_vmax_override = hv_clamp_mv(hv_vmax_override);
			say("haptic: qcom-hv-haptics: haptic_vmax_mv=%u mV (clamped)\n", hv_vmax_override);
		}
		if (PE_parse_boot_argn("haptic_settle", &settle_frames, sizeof(settle_frames)) && settle_frames == 0) {
			settle_frames = UINT32_MAX;
		}
		PE_parse_boot_argn("haptic_fifo", &hv_fifo_en, sizeof(hv_fifo_en));
		hv_active = true;
		if (kernel_thread_start(hv_haptic_thread, NULL, &thread) == KERN_SUCCESS) {
			thread_deallocate(thread);
		}
		return;
	}
	if (!hakios_board_has(HAKIOS_HAS_HAPTIC_AW86927)) {
		/* every address below is one phone's: not on a board that does not say it is wired the same */
		say("haptic: disabled: this board's board.dts lists no \"haptic-aw86927\" or \"haptic-qcom-hv\"\n");
		level = 0;
		return;
	}
	if (hakios_board()->pins.tlmm == 0) {
		say("haptic: disabled: the SoC file does not say where the pins are (pins { })\n");
		level = 0;
		return;
	}
	if (hakios_board()->haptic.sda == hakios_board()->haptic.scl) {
		say("haptic: disabled: the board file does not say which pins the chip is on (haptic { })\n");
		level = 0;
		return;
	}
	i2c_bus.sda = PIN_SDA;
	i2c_bus.scl = PIN_SCL;
	if (PE_parse_boot_argn("haptic_tap_gain", &tap_gain, sizeof(tap_gain)) && tap_gain > android_regs[AW_PLAYCFG2]) {
		say("haptic: haptic_tap_gain=%#x is above Android's gain: 0x%02x\n", tap_gain, android_regs[AW_PLAYCFG2]);
		tap_gain = android_regs[AW_PLAYCFG2];
	}
	/*
	 * haptic_settle=N: how much of Darwin's waveform, in frames at 48 kHz, is heard before a tap starts (its
	 * loudness says the tap's gain); 256 (5.3 ms of waveform) unless said. 0: by the clock only, SETTLE_US
	 * after the waveform's first write.
	 */
	if (PE_parse_boot_argn("haptic_settle", &settle_frames, sizeof(settle_frames)) && settle_frames == 0) {
		settle_frames = UINT32_MAX;
	}
	if (kernel_thread_start(haptic_thread, NULL, &thread) == KERN_SUCCESS) {
		thread_deallocate(thread);
	}
}

/* At the run's end and on a panic's way out: stop and disable the motor driver. */
void
hakios_haptic_quiesce(void)
{
	if (hv_active) {
		leaving = true;
		hv_stop();
		if (level == 5) {
			say("haptic: qcom-hv-haptics: at run's end: %u taps, %u vibrations (%u cut at %u ms), from %llu frames\n",
			    taps, loops, capped, HAPTIC_MAX_MS, written_frames);
		}
		return;
	}
	if (released && tlmm != 0) {
		leaving = true;
		reset_pin(false);
		if (level == 5) {
			say("haptic: at the run's end: %u taps and %u vibrations played (%u cut at %u ms), from %llu frames Darwin "
			    "wrote; the chip is held in reset\n", taps, loops, capped, HAPTIC_MAX_MS, written_frames);
		}
	}
}
