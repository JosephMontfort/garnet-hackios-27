/*
 * Cameras on an SM7325's camera blocks. How each sensor is wired is the board's camera { } and its
 * sensor@N nodes; where the camera's blocks and clocks are, the SoC file's camera { }; what each sensor
 * chip is (chips[] below), and how the clock controller's PLLs are set up and its clocks divided, this
 * file's. It was written on a phone with four: the macro one, an OmniVision OV02B10 (2 MP,
 * "<phone>_aac_ov02b10_macro"), the wide one, a Samsung S5KHM2SD (108 MP, "<phone>_sunny_s5khm2sd_wide"),
 * the front one and the ultra-wide one, described below as an example. Every number was found on
 * that phone, from Android's own device tree (cam-sensor0 to cam-sensor3 and
 * what they point to), the sensors' module files of Android's camera stack (/vendor/lib64/camera/com.qti.sensormodule.<phone>_*.bin: the
 * slave address, the chip ID and where it is read, the power sequence, the tables) and the drivers
 * of the phone's open kernel (its device package names the tree: cam_sensor_util.c, qcom_pm8008-regulator.c,
 * camcc-yupik.c, gdsc-regulator.c, pinctrl-yupik.c, pinctrl-spmi-gpio.c, cam_csiphy_*), read as
 * data. The macro one (the others' differences are in the board file, chips[] below and capture_sensor()):
 *
 *   the sensor     on CCI 1, master 0 (GPIO 73 data, 74 clock, function cci_i2c, internal pull-ups),
 *                  slave address 0x3c; done by hand here, as the other drivers do their I2C (the
 *                  two pins taken for each transaction and given back as they were found)
 *   chip ID        Android reads it as a 16-bit register at the 16-bit address 0x0203 and wants
 *                  0x002b (mask 0xffff); done the same way here
 *   reset          GPIO 77, high = running
 *   MCLK           camcc's mclk2 (RCG 0xe038, branch 0xe050) at 19.2 MHz on GPIO 66 (function
 *                  cam_mclk, 4 mA); Android takes the 19.2 MHz from camcc's PLL2 (M/N 1/75), here
 *                  it is the crystal's own 19.2 MHz (the RCG's source 0), with no PLL to start.
 *                  Before it Android switches on the camera's top power domain ("cam_clk":
 *                  titan_top_gdsc, camcc 0xc194), and so does this.
 *   VDIG (DOVDD)   PM8008i's LDO6 at 1.8 V; VANA (AVDD) its LDO7 at 2.8 V (the device tree's
 *                  voltages, normal power mode for the load Android asks). The PM8008i is on the
 *                  serial engine 1's I2C (GPIO 4 data, 5 clock; addresses 0x08 for the chip, 0x09
 *                  for the regulators, 16-bit registers), done by hand too; its reset pin is
 *                  PM8350C GPIO 3 (output high, as Android's pinctrl "pm8008i_active" has it)
 *   power-up       (the module file's): reset low, 1 ms; VDIG on; VANA on, 2 ms; MCLK on, 4 ms;
 *                  reset high, 9 ms. Power-down: MCLK off; reset low, 1 ms; VANA off, 7 ms; VDIG off.
 *                  (Both are read from the sensor's table at run time, as the wide one's are.)
 *
 * The wide one: CCI 0 master 1 (GPIO 71/72), slave address 0x20, chip ID 0xfad2 at 0x0000, reset
 * GPIO 21, MCLK1 (RCG 0xe01c, branch 0xe034, GPIO 65); VDIG the PM8008i's LDO1 at 1.0 V, VIO its
 * LDO5 at 1.8 V, VANA a fixed 2.8 V regulator that GPIO 106 switches; three C-PHY trios into
 * CSIPHY 1.
 *
 * The front one, an OmniVision OV16A1Q (16 MP, cam-sensor1): CCI 0 master 0 (GPIO 69/70), slave
 * 0x10, chip ID 0x1641 at 0x300b, reset GPIO 20, MCLK0 (GPIO 64); VANA LDO3 at 2.8 V, VDIG LDO2 at
 * 1.2 V, VIO LDO5 at 1.8 V; four D-PHY lanes into CSIPHY 0.
 *
 * The ultra-wide one, a Samsung S5K4H7 (8 MP, cam-sensor3): CCI 1 master 1 (GPIO 75/76), slave
 * 0x2d, chip ID 0x487b at 0x0000, reset GPIO 78, MCLK3 (GPIO 67) at the 24 MHz its module file
 * asks for, from camcc's PLL2 (Android's 1440 MHz Zonda configuration); VANA LDO4 at 2.8 V, VIO
 * LDO5 at 1.8 V, VDIG a fixed 1.2 V regulator that GPIO 108 switches; four D-PHY lanes into CSIPHY 3.
 *
 * Nothing here is done unless a boot-arg asks for it:
 *
 *   cam=1   a look, reading only: the camera's clocks and power domain as they are, the pins, the
 *           PM8008i's reset pin, and if it is out of reset the PM8008i itself (its chip enable and
 *           the two LDOs)
 *   cam=2   ... and the sensor powered up as Android powers it, its chip ID read, and powered
 *           down again (every write read back)
 *   cam=3   the CSID's test pattern through RDI 0 and IFE-lite 0 into memory, which the loader hands
 *           to the host after the run (the first generation's xl camera): the camera subsystem's rails, PLL, clocks, SMMU
 *           and blocks without the sensor (capture_tpg() below)
 *   cam=4   the sensor's own frames that way, through its CSIPHY (capture_sensor() below)
 *
 * Which sensor it works on is the board's: see sensors_from_board() below.
 *
 * Limits, whatever asks: Android's voltages only (each sensor's supplies as the board's sensor@N gives
 * them, from the device tree; nothing else is ever written to the LDOs' set points); only the registers named above are written (a list each, checked at every
 * write) and each is read back; any write that does not read back, a regulator that is not ready
 * in time or reports over-current, a byte nobody acknowledges, and everything is switched off again
 * in the power-down's order and nothing more is done. At the run's end (and on a panic's way out)
 * whatever was switched on is switched off. Everything that was found switched on is left on.
 * The camera subsystem's own registers (camcc's PLL0 and the clocks named there, the sensor's CSIPHY,
 * CSID-lite 0, IFE-lite 0, one match register and context of the SMMU) are written the same way, read back
 * where they keep what they are given, and taken back in the reverse order.
 */
#include <kern/clock.h>
#include <kern/locks.h>
#include <kern/thread.h>
#include <vm/vm_kern.h>
#include <vm/vm_kern_xnu.h>  /* xnu-12377: the KMA flags and kmem_alloc moved to the internal header */
#include <libkern/libkern.h>
#include <mach/mach_types.h>
#include <machine/machine_routines.h>
#include <pexpert/pexpert.h>
#include <vm/memory_types.h>
#include <sys/systm.h>
#include <sys/conf.h>
#include <sys/uio.h>
#include <miscfs/devfs/devfs.h>
#include <sys/board/audio.h>
#include <sys/board/camera.h>
#include <sys/board/input.h>

#include "kernel.h"
#include "smmu.h"
#include "cache.h"
#include "board.h"
#include "log.h"

static uint32_t level;
static bool broken, leaving;

HAKIOS_DEFINE_SAY(!leaving && ml_get_interrupts_enabled())

#include "mmio.h"
#include "time.h"

#define wait_ms(ms)             hakios_wait_ms((ms), leaving)   /* (spun on the way out) */

static void
give_up(const char *why)
{
	if (!broken) {
		broken = true;
		say("camera: %s: nothing more is written in this run\n", why);
	}
}

/* ---- pins ------------------------------------------------------------------------------------------ */

#define TLMM_PHYS               (hakios_board()->pins.tlmm)     /* the SoC file's pins { } */
static vm_offset_t tlmm;
#define HAKIOS_TLMM             tlmm
#include "tlmm.h"                    /* a pin's two registers, and the four things done with them */

/*
 * The sensors come from the board (camera { } and its sensor@N { } in board.dts): where each is wired
 * -- its CCI master's pins (taken by hand), the reset, which MCLK (its pin, function 1, cam_mclk, at 4 mA),
 * the CSIPHY, and how the module file's power sequence switches its supplies (a PM8008 LDO at the device
 * tree's voltage, or a GPIO that switches a fixed regulator). What a sensor is -- its module file, how its
 * exposure registers are laid out, its colour order and gains -- is its chip's, in chips[] below. Boot-arg
 * cam_sensor=NAME picks one by its name in the board (the start of it, up to a dash, will do: "ultra");
 * without it, the board's test-sensor, and for cam=5 its darwin-sensor (the back camera; darwin-front, the front one).
 */
enum {
	REGS_OV_PAGED,                  /* OmniVision, 8-bit registers in pages (0xfd): exposure 0x0e/0x0f, gain 0x22, VTS 0x14/0x15 */
	REGS_SMIA,                      /* SMIA: frame length 0x0340, coarse integration 0x0202, analog gain 0x0204, hold 0x0104 */
	REGS_OV16,                      /* OmniVision, 16-bit addresses: exposure 0x3500.., gain 0x3508, VTS 0x380e, hold 0x3208 */
	REGS_SMIA_SONY,                 /* Sony SMIA (IMX355): linear gain mapped to 1024 - 1024/g (max 0x3c0) at 0x0204 */
};
#define IS_SM7435()             hakios_board_has(HAKIOS_HAS_CAMERA_SM7435)

/* the sensor chips this driver knows (tools/boards.py's CAMERA_CHIPS is this list's names) */
static const struct chip {
	const char *    name;           /* as the board names it, and for the frames' header */
	const char *    tab;            /* its module file, in fw/ of the small image (components/camera/tools/camsensor.py) */
	uint8_t         regs;           /* the exposure registers: REGS_OV_PAGED, REGS_SMIA or REGS_OV16 */
	uint8_t         bayer;          /* the picture's order as it comes here (camraw.py's codes: 1 GRBG, 3 BGGR) */
	uint8_t         pattern_bayer;  /* ... and its own colour bars' (its module file's "tpgon") */
	bool            exposure;       /* cam_shutter, cam_gain and cam_vblank have been tried on it */
	uint16_t        gain_unity, gain_max;   /* the analog gain register's 1x, and the most it is given */
} chips[] = {
	{ "OV02B10", "camera-ov02b10.tab", REGS_OV_PAGED, 3, 2, true, 16, 0xf8 },
	{ "S5KHM2SD", "camera-s5khm2sd.tab", REGS_SMIA, 1, 2, true, 32, 0x800 },
	{ "OV16A1Q", "camera-ov16a1q.tab", REGS_OV16, 3, 0, true, 0x100, 0xf80 },
	{ "S5K4H7", "camera-s5k4h7.tab", REGS_SMIA, 1, 2, false, 32, 0x200 },
	{ "OV64B40", "camera-ov64b40.tab", REGS_OV16, 3, 0, true, 0x100, 0xf80 },
	/* Garnet ultrawide (POCO X6 5G & Redmi Note 13 Pro 5G): IMX355, BGGR, Sony 1024-1024/g (1x..16x -> Q6 64..1024) */
	{ "IMX355", "camera-imx355.tab", REGS_SMIA_SONY, 3, 3, true, 64, 1024 },
	/* Garnet Redmi Note 13 Pro 5G 200 MP main (auto-fallback on sensor@0): S5KHP3, BGGR, linear SMIA 32=1x */
	{ "S5KHP3", "camera-s5khp3.tab", REGS_SMIA, 3, 3, true, 32, 0x800 },
};
/* a sensor as the rest of this file works on it: the board's wiring, its chip's ways, its clocks' registers */
struct sensor_hw {
	char            name[40];       /* "macro (OV02B10)" */
	const char *    tab;
	char            bus_name[24];   /* "CCI 1 master 0" */
	unsigned        sda, scl, reset;
	uint32_t        mclk_cmd, mclk_cbcr;
	unsigned        mclk_pin;
	struct hakios_camera_supply vana, vdig, vio;
	unsigned        csiphy;
	uint32_t        phy_cbcr, timer_cmd, timer_cbcr;
	uint8_t         regs, bayer, pattern_bayer;
	bool            exposure, focus_motor;
	const char *    chip;           /* for the frames' header */
	const char *    alt_chip;       /* optional fallback chip on same slot (e.g. S5KHP3 for OV64B40) */
	const char *    slot_name;      /* board sensor name ("wide", "front", "ultra") */
	uint16_t        gain_unity, gain_max;
};
static struct sensor_hw sensors[4];
static unsigned sensor_count;
static const struct sensor_hw *hw = &sensors[0];

/* The board's sensors, each with its chip's ways; false (and said why) when one of them cannot be worked with. */
static bool
sensors_from_board(void)
{
	const struct hakios_board *board = hakios_board();

	for (unsigned i = 0; i < board->cameras.sensor_count && i < sizeof(sensors) / sizeof(sensors[0]); i++) {
		const struct hakios_camera_sensor *wired = &board->cameras.sensors[i];
		const struct chip *chip = NULL;
		struct sensor_hw *to = &sensors[i];

		for (unsigned c = 0; c < sizeof(chips) / sizeof(chips[0]); c++) {
			chip = strcmp(chips[c].name, wired->chip) == 0 ? &chips[c] : chip;
		}
		if (chip == NULL || wired->mclk >= board->camera.mclk_count || wired->csiphy >= board->camera.csiphy_count) {
			say("camera: disabled: the board's %s camera is %s, which this driver does not know\n", wired->name,
			    chip == NULL ? wired->chip : "on an MCLK or a CSIPHY the SoC has not");
			return false;
		}
		snprintf(to->name, sizeof(to->name), "%s (%s)", wired->name, chip->name);
		snprintf(to->bus_name, sizeof(to->bus_name), "CCI %u master %u", wired->cci, wired->cci_master);
		to->tab = chip->tab;
		to->chip = chip->name;
		to->alt_chip = wired->alt_chip;
		to->slot_name = wired->name;
		to->regs = chip->regs;
		to->bayer = chip->bayer;
		to->pattern_bayer = chip->pattern_bayer;
		to->exposure = chip->exposure;
		to->gain_unity = chip->gain_unity;
		to->gain_max = chip->gain_max;
		to->sda = wired->sda;
		to->scl = wired->scl;
		to->reset = wired->reset;
		to->mclk_pin = wired->mclk_pin;
		to->mclk_cmd = board->camera.mclk_rcg[wired->mclk];
		to->mclk_cbcr = board->camera.mclk_branch[wired->mclk];
		to->csiphy = wired->csiphy;
		to->phy_cbcr = board->camera.csiphy_branch[wired->csiphy];
		to->timer_cmd = board->camera.csiphy_timer_rcg[wired->csiphy];
		to->timer_cbcr = board->camera.csiphy_timer_branch[wired->csiphy];
		to->vana = wired->vana;
		to->vdig = wired->vdig;
		to->vio = wired->vio;
		to->focus_motor = wired->focus_motor != 0;
		sensor_count = i + 1;
	}
	if (sensor_count == 0) {
		say("camera: disabled: the board's camera { } names no sensor\n");
		return false;
	}
	return true;
}
static unsigned hw_index;

static void
show_pin(unsigned pin, const char *what)
{
	uint32_t cfg = rd(GPIO_CFG(pin)), io = rd(GPIO_IO(pin));

	say("camera: gpio%u (%s): function %u, pull %u, %u mA, %s, reads %u\n", pin, what, (cfg >> 2) & 15, cfg & 3,
	    (((cfg >> 6) & 7) + 1) * 2, (cfg & CFG_OUTPUT) ? (io & 2 ? "drives high" : "drives low") : "input", io & 1);
}

/* The pins written while powered up, as they were found, to be put back: the reset pin, MCLK's, a supply's (supply_on()). */
static uint32_t found_reset_cfg, found_reset_io, found_mclk_cfg;
static bool pins_found;

/* the sensor's reset and MCLK pins as they are now (to be put back when it is powered down) */
static void
find_pins(void)
{
	found_reset_cfg = rd(GPIO_CFG(hw->reset));
	found_reset_io = rd(GPIO_IO(hw->reset));
	found_mclk_cfg = rd(GPIO_CFG(hw->mclk_pin));
	pins_found = true;
}

static void
reset_pin(bool high)
{
	wr(GPIO_IO(hw->reset), high ? 2 : 0);
	wr(GPIO_CFG(hw->reset), CFG_OUTPUT | CFG_DRIVE_MA(2));         /* GPIO, no pull, 2 mA: Android's cam_sensor_active_* */
}

/* ---- I2C by hand (as in board/haptic.c) ---------------------------------------------------------- */

#include "i2c_gpio.h"                /* the two lines, a bit, a byte, the bus taken, given back, and freed of a stuck device */

struct bus {
	const char *    name;
	struct i2c_gpio pins;
};
static struct bus pmic_bus = { .name = "the PM8008i's I2C" };    /* (its pins: the board's camera { } pmic_pins) */
static struct bus cci_bus;              /* the sensor's (from hw) */

static void
i2c_start(struct bus *b)
{
	i2c_gpio_start(&b->pins);
}

static void
i2c_stop(struct bus *b)
{
	i2c_gpio_stop(&b->pins);
}

static bool
i2c_write(struct bus *b, uint8_t byte)
{
	return i2c_gpio_write(&b->pins, byte);
}

static uint8_t
i2c_read(struct bus *b, bool more)
{
	return i2c_gpio_read(&b->pins, more);
}

static void
bus_give_back(struct bus *b)
{
	i2c_gpio_give_back(&b->pins);
}

/*
 * The bus taken for a transaction. A sensor stopped in the middle of a byte -- the camera switched
 * away from it between frames, its digital rail left on because the driver found it on -- goes on
 * holding the data line down: it is clocked out of that byte (board/i2c_gpio.h). This is what kept
 * the wide camera's bus (CCI 0 master 1) for the rest of a session once Camera.app had switched to
 * the front camera and back.
 */
static bool
bus_take(struct bus *b)
{
	unsigned clocks = 0;

	if (i2c_gpio_take(&b->pins)) {
		return true;
	}
	if (i2c_gpio_unwedge(&b->pins, &clocks)) {
		say("camera: %s: the data line was held down and came back after %u clock(s)\n", b->name, clocks);
		return true;
	}
	say("camera: %s is not at rest (gpio%u reads %u, gpio%u reads %u): not touched\n", b->name, b->pins.sda,
	    i2c_gpio_level(b->pins.sda), b->pins.scl, i2c_gpio_level(b->pins.scl));
	return false;
}

/*
 * A transaction: `out' (the register's address, and for a write the data) written, then for a read
 * `in_count' bytes read after a repeated start. False if anybody did not acknowledge.
 */
static bool
i2c_transfer(struct bus *b, uint8_t address, const uint8_t *out, unsigned out_count, uint8_t *in, unsigned in_count)
{
	bool answered;

	if (!bus_take(b)) {
		return false;
	}
	i2c_start(b);
	answered = i2c_write(b, (uint8_t)(address << 1));
	for (unsigned i = 0; answered && i < out_count; i++) {
		answered = i2c_write(b, out[i]);
	}
	if (answered && in_count != 0) {
		i2c_start(b);
		answered = i2c_write(b, (uint8_t)(address << 1 | 1));
		for (unsigned i = 0; answered && i < in_count; i++) {
			in[i] = i2c_read(b, i + 1 < in_count);
		}
	}
	i2c_stop(b);
	bus_give_back(b);
	return answered;
}

/* ---- the PMIC arbiter (versions 5 to 8: board/spmi.h), for the PMIC GPIO of the PM8008i's reset: as in board/torch.c ------ */

/* Where its blocks are: the SoC file's spmi { } (board/board.h). */
#include "spmi.h"

#define PGPIO_ID                (hakios_board()->cameras.pmic_reset)    /* the board's camera { } pmic-reset */
#define PGPIO_TYPE              0x04    /* 0x10: a GPIO */
#define PGPIO_SUBTYPE           0x05
#define PGPIO_RT_STS            0x10    /* [0] what the pin is at */
#define PGPIO_MODE_CTL          0x40    /* LV/MV: [1:0] direction (1 output) */
#define PGPIO_DIG_VIN_CTL       0x41    /* [2:0] which supply: 0 = VIN0 ("power-source 0") */
#define PGPIO_DIG_PULL_CTL      0x42    /* [2:0] 5 = no pull */
#define PGPIO_OUT_SOURCE_CTL    0x44    /* LV/MV: [7] the level (inverted "normal"), [3:0] the function: 0 normal */
#define PGPIO_EN_CTL            0x46    /* [7] enabled */

static struct hakios_spmi arb;
static vm_offset_t pgpio_write;
static uint16_t pgpio_channel;
static bool pgpio_found, pgpio_writable;

static void
lock(void)
{
	if (!leaving) {
		hakios_spmi_lock();
	}
}

static void
unlock(void)
{
	if (!leaving) {
		hakios_spmi_unlock();
	}
}

static const char *
pgpio_read(uint8_t reg, uint8_t *value)
{
	const char *problem = "no channel";

	for (int tries = 0; pgpio_found && tries < 3; tries++) {
		lock();
		problem = hakios_spmi_read(hakios_spmi_observer(&arb, pgpio_channel), reg, value, 1);
		unlock();
		if (problem == NULL || strcmp(problem, SPMI_SAYS_DROPPED) != 0) {
			break;
		}
	}
	return problem;
}

/* One of GPIO 3's five registers above written and read back (when `force', also after something went wrong). */
static bool
pgpio_put(uint8_t reg, uint8_t value, bool force)
{
	const char *problem = NULL;
	uint8_t back = 0xff;

	if ((broken && !force) || !pgpio_writable || pgpio_write == 0 || (reg != PGPIO_MODE_CTL && reg != PGPIO_DIG_VIN_CTL &&
	    reg != PGPIO_DIG_PULL_CTL && reg != PGPIO_OUT_SOURCE_CTL && reg != PGPIO_EN_CTL)) {
		give_up("a write to the PMIC that may not be made");
		return false;
	}
	if (SPMI_ID_OF(hakios_spmi_channel_map(&arb, pgpio_channel)) != PGPIO_ID) {
		give_up("the arbiter's channel is no longer the PM8008i's reset GPIO");
		return false;
	}
	for (int tries = 0; tries < 3; tries++) {
		lock();
		problem = hakios_spmi_write(pgpio_write, reg, value);
		unlock();
		if (problem == NULL || strcmp(problem, SPMI_SAYS_DROPPED) != 0) {
			break;
		}
	}
	if (problem != NULL || (problem = pgpio_read(reg, &back)) != NULL || back != value) {
		say("camera: the PM8008i's reset GPIO 0x%02x <- 0x%02x: %s (reads 0x%02x)\n", reg, value, problem ? problem : "does not read back", back);
		give_up("a write to the PMIC that failed");
		return false;
	}
	return true;
}

static void
pgpio_find(void)
{
	for (uint32_t n = 0; n < arb.channels; n++) {
		uint32_t map = hakios_spmi_channel_map(&arb, n), owner;

		if (map == 0 || SPMI_ID_OF(map) != PGPIO_ID) {
			continue;
		}
		owner = hakios_spmi_channel_owner(&arb, n);
		say("camera: channel %u is the PM8008i's reset GPIO (%#x); written by system %u%s\n", n, map, owner,
		    owner == arb.system ? ", which is us" : "");
		if (!pgpio_found || owner == arb.system) {
			pgpio_found = true;
			pgpio_channel = (uint16_t)n;
			pgpio_writable = owner == arb.system;
		}
	}
	if (pgpio_found && pgpio_writable) {
		pgpio_write = hakios_spmi_map_write(&arb, pgpio_channel);
	}
}

/* GPIO 3 as Android's "pm8008i_active" has it: enabled, an output of the normal function, high, VIN0, no pull. */
static uint8_t pgpio_found_regs[5];             /* DIG_VIN_CTL, DIG_PULL_CTL, MODE_CTL, OUT_SOURCE_CTL, EN_CTL as found */
static bool pgpio_changed;

static bool
pgpio_active(uint8_t *regs)
{
	return (regs[0] & 7) == 0 && (regs[1] & 7) == 5 && (regs[2] & 3) == 1 && regs[3] == 0x80 && (regs[4] & 0x80);
}

static const uint8_t pgpio_which[5] = { PGPIO_DIG_VIN_CTL, PGPIO_DIG_PULL_CTL, PGPIO_MODE_CTL, PGPIO_OUT_SOURCE_CTL, PGPIO_EN_CTL };

static bool
pgpio_read_all(uint8_t *regs)
{
	for (int i = 0; i < 5; i++) {
		if (pgpio_read(pgpio_which[i], &regs[i]) != NULL) {
			return false;
		}
	}
	return true;
}

/* ---- the PM8008i ----------------------------------------------------------------------------------- */

#define PM8008_CHIP             0x08    /* its I2C addresses: the chip ... */
#define PM8008_REGULATORS       0x09    /* ... and its regulators */
#define REVID_BASE              0x0100
#define MISC_CHIP_ENABLE        0x0950  /* [0] */
#define LDO_BASE(n)             (0x4000 + 0x100 * ((n) - 1))
#define LDO_STATUS1             0x08    /* [7] ready, [5] over-current, [1:0] mode: 3 normal, 2 low power */
#define LDO_VSET_LB             0x40    /* the set point in mV, low byte ... */
#define LDO_VSET_UB             0x41    /* ... high byte */
#define LDO_MODE_CTL1           0x45    /* [2:0] 7 normal, 4 low power */
#define LDO_ENABLE              0x46    /* [7] */

/* LDO n is one of the sensor's supplies, at that set point. */
static bool
sensor_ldo(unsigned n, unsigned mv)
{
	const struct hakios_camera_supply *all[3] = { &hw->vana, &hw->vdig, &hw->vio };

	for (int i = 0; i < 3; i++) {
		if (all[i]->kind == HAKIOS_SUPPLY_LDO && all[i]->ldo == n && (mv == 0 || all[i]->mv == mv)) {
			return true;
		}
	}
	return false;
}

/*
 * The PM8008i's I2C is bit-banged, on a bus whose lines the phone's own firmware holds as well, and
 * a transfer now and then goes unanswered -- more often the longer the run, and most often right
 * after the camera has been switched off and on again. Taken for a fault the first time, the camera
 * was gone for the rest of the run (give_up: nothing more is written); asked again, the chip
 * answers. The number of goes that were needed is said at the end of the run.
 */
#define PM8008_GOES             4

static uint64_t pm8008_retries;

static bool
pm8008_get(uint8_t address, uint16_t reg, uint8_t *values, unsigned count)
{
	uint8_t where[2] = { (uint8_t)(reg >> 8), (uint8_t)reg };

	for (unsigned go = 0; go < PM8008_GOES; go++) {
		if (i2c_transfer(&pmic_bus, address, where, 2, values, count)) {
			pm8008_retries += go;
			return true;
		}
		wait_ms(1);
	}
	pm8008_retries += PM8008_GOES;
	return false;
}

/* The registers the PM8008i may be written in: the chip enable, and the set point, mode and enable of the sensor's LDOs. */
static bool
pm8008_put(uint8_t address, uint16_t reg, uint8_t value, bool force)
{
	uint8_t out[3] = { (uint8_t)(reg >> 8), (uint8_t)reg, value }, back = 0xff;
	uint16_t base = reg & 0xff00, offset = reg & 0xff;
	bool allowed = (address == PM8008_CHIP && reg == MISC_CHIP_ENABLE) ||
	    (address == PM8008_REGULATORS && base >= LDO_BASE(1) && base <= LDO_BASE(7) && sensor_ldo((base - LDO_BASE(1)) / 0x100 + 1, 0) &&
	    (offset == LDO_MODE_CTL1 || offset == LDO_ENABLE || offset == LDO_VSET_LB || offset == LDO_VSET_UB));

	if ((broken && !force) || !allowed) {
		give_up(allowed ? "a write to the PM8008i after a fault" : "a PM8008i register that is not to be written");
		return false;
	}
	/*
	 * (only the bits the register keeps: MODE_CTL1 has three, the enable one -- a mode written as 0xff, from a read of
	 * all ones that was no answer, reads back 0x07, and ended the camera for the run as it opened, 28.11)
	 */
	const uint8_t kept = address == PM8008_REGULATORS && offset == LDO_MODE_CTL1 ? 0x07 :
	    address == PM8008_REGULATORS && offset == LDO_ENABLE ? 0x80 : 0xff;

	for (unsigned go = 0; go < PM8008_GOES; go++) {
		if (i2c_transfer(&pmic_bus, address, out, 3, NULL, 0) && pm8008_get(address, reg, &back, 1) && back != 0xff &&
		    (back & kept) == (value & kept)) {
			pm8008_retries += go;
			return true;
		}
		wait_ms(1);
	}
	say("camera: PM8008i 0x%02x:0x%04x <- 0x%02x: %s (reads 0x%02x), %u goes\n", address, reg, value, back == 0xff ? "no answer" :
	    "does not read back", back, PM8008_GOES);
	give_up("a write to the PM8008i that failed");
	return false;
}

static void
show_ldo(unsigned n)
{
	uint8_t status = 0, vset[2] = { 0, 0 }, mode = 0, enable = 0;

	if (pm8008_get(PM8008_REGULATORS, (uint16_t)(LDO_BASE(n) + LDO_STATUS1), &status, 1) &&
	    pm8008_get(PM8008_REGULATORS, (uint16_t)(LDO_BASE(n) + LDO_VSET_LB), vset, 2) &&
	    pm8008_get(PM8008_REGULATORS, (uint16_t)(LDO_BASE(n) + LDO_MODE_CTL1), &mode, 1) &&
	    pm8008_get(PM8008_REGULATORS, (uint16_t)(LDO_BASE(n) + LDO_ENABLE), &enable, 1)) {
		say("camera: PM8008i LDO%u: status 0x%02x (%sready%s, mode %u), set to %u mV, mode control 0x%02x, enable 0x%02x\n", n,
		    status, status & 0x80 ? "" : "not ", status & 0x20 ? ", OVER-CURRENT" : "", status & 3, vset[1] << 8 | vset[0], mode,
		    enable);
	} else {
		say("camera: PM8008i LDO%u: no answer\n", n);
	}
}

/*
 * An LDO on as Android's regulator framework puts it on (set point, load -> normal mode, enable),
 * then ready within 10 tries of the driver's wait, and not over its current. The PM8008i has seven,
 * LDO1 to LDO7: another number (a board's, not to be trusted past what tools/boards.py checks) is
 * refused before anything is read, written or remembered of it.
 */
#define PM8008_LDOS             7
static bool ldo_was_on[PM8008_LDOS + 1], ldo_switched[PM8008_LDOS + 1];      /* (by the LDO's number: [0] is not used) */

/* ---- WL2866D camera PMIC (SM7435 / garnet: QUP0 SE2 I2C 0x28, EN = TLMM pmic_reset) ----------------- */

#define WL2866D_ADDR            0x28
#define WL2866D_REG_ID          0x00
#define WL2866D_DVDD1           0x03    /* LDO1: 600 + code * 6 mV */
#define WL2866D_DVDD2           0x04    /* LDO2: 600 + code * 6 mV */
#define WL2866D_AVDD1           0x05    /* LDO3: 1200 + code * 12.5 mV */
#define WL2866D_AVDD2           0x06    /* LDO4: 1200 + code * 12.5 mV */
#define WL2866D_REG_EN          0x0e    /* bit0..3: DVDD1, DVDD2, AVDD1, AVDD2 */

static bool wl2866d_en_saved;
static uint32_t wl2866d_en_cfg, wl2866d_en_io;

static bool
wl2866d_get(uint8_t reg, uint8_t *val)
{
	for (unsigned go = 0; go < PM8008_GOES * 2; go++) {
		if (i2c_transfer(&pmic_bus, WL2866D_ADDR, &reg, 1, val, 1)) {
			return true;
		}
		wait_ms(2);
	}
	return false;
}

static bool
wl2866d_put(uint8_t reg, uint8_t val)
{
	uint8_t out[2] = { reg, val }, back = 0xff;

	for (unsigned go = 0; go < PM8008_GOES * 2; go++) {
		if (i2c_transfer(&pmic_bus, WL2866D_ADDR, out, 2, NULL, 0) && wl2866d_get(reg, &back) && back == val) {
			return true;
		}
		wait_ms(2);
	}
	say("camera: WL2866D 0x%02x <- 0x%02x failed (reads 0x%02x): transient\n", reg, val, back);
	return false;
}

static uint8_t
wl2866d_code(unsigned n, unsigned mv)
{
	if (n <= 2) {
		return mv <= 600 ? 0 : mv >= 1800 ? 200 : (uint8_t)((mv - 600) / 6);
	}
	return mv <= 1200 ? 0 : mv >= 4300 ? 248 : (uint8_t)(((mv - 1200) * 2 + 12) / 25);
}

static bool
wl2866d_up(void)
{
	unsigned en_pin = hakios_board()->cameras.pmic_reset;
	uint8_t id = 0;

	if (en_pin >= TLMM_SIZE / 0x1000) {
		give_up("the WL2866D enable pin is out of range");
		return false;
	}
	if (!wl2866d_en_saved) {
		wl2866d_en_cfg = rd(GPIO_CFG(en_pin));
		wl2866d_en_io = rd(GPIO_IO(en_pin));
		wl2866d_en_saved = true;
	}
	wr(GPIO_IO(en_pin), 2);
	wr(GPIO_CFG(en_pin), CFG_OUTPUT | CFG_DRIVE_MA(2));
	wait_ms(5);
	if (!wl2866d_get(WL2866D_REG_ID, &id)) {
		say("camera: WL2866D did not answer on probe: transient\n");
		return false;
	}
	say("camera: WL2866D answers: id 0x%02x\n", id);
	return true;
}

static void
wl2866d_down(void)
{
	if (leaving && wl2866d_en_saved) {
		unsigned en_pin = hakios_board()->cameras.pmic_reset;

		wr(GPIO_IO(en_pin), wl2866d_en_io & 2);
		wr(GPIO_CFG(en_pin), wl2866d_en_cfg);
		wl2866d_en_saved = false;
		say("camera: WL2866D enable gpio%u back as it was found\n", en_pin);
	}
}

static bool
wl2866d_ldo_on(unsigned n, unsigned mv)
{
	uint8_t en = 0, bit, reg, code;

	if (n < 1 || n > 4) {
		say("camera: WL2866D LDO%u: the chip has LDO1 to LDO4\n", n);
		give_up("an LDO the WL2866D has not");
		return false;
	}
	if (!sensor_ldo(n, mv)) {
		give_up("a voltage that is not Android's");
		return false;
	}
	bit = (uint8_t)(1u << (n - 1));
	reg = (uint8_t)(WL2866D_DVDD1 + (n - 1));
	code = wl2866d_code(n, mv);
	if (!wl2866d_get(WL2866D_REG_EN, &en)) {
		say("camera: WL2866D did not answer for LDO%u: transient\n", n);
		return false;
	}
	if (!wl2866d_put(reg, code)) {
		return false;
	}
	ldo_switched[n] = true;
	if (!wl2866d_put(WL2866D_REG_EN, (uint8_t)(en | bit))) {
		return false;
	}
	spin_us(500);
	say("camera: WL2866D LDO%u on at %u mV (reg 0x%02x=0x%02x, en=0x%02x)\n", n, mv, reg, code, (uint8_t)(en | bit));
	return true;
}

static void
wl2866d_ldo_off(unsigned n)
{
	uint8_t en = 0;

	if (n < 1 || n > 4 || !ldo_switched[n]) {
		return;
	}
	if (wl2866d_get(WL2866D_REG_EN, &en) && wl2866d_put(WL2866D_REG_EN, (uint8_t)(en & ~(1u << (n - 1))))) {
		ldo_switched[n] = false;
		say("camera: WL2866D LDO%u off\n", n);
	} else {
		say("camera: WL2866D LDO%u COULD NOT BE SWITCHED OFF\n", n);
	}
}

static bool
ldo_on(unsigned n, unsigned mv)
{
	if (IS_SM7435()) {
		return wl2866d_ldo_on(n, mv);
	}
	uint16_t base = (uint16_t)LDO_BASE(n);
	uint8_t enable = 0, mode = 0, status = 0;

	if (n < 1 || n > PM8008_LDOS) {
		say("camera: PM8008i LDO%u: the chip has LDO1 to LDO%u\n", n, PM8008_LDOS);
		give_up("an LDO the PM8008i has not");
		return false;
	}
	if (!sensor_ldo(n, mv)) {
		give_up("a voltage that is not Android's");
		return false;
	}
	/*
	 * (a byte of all ones is no answer on this bus, not the register -- see below: asked again. Taken as it came, an
	 * enable of 0xff said the LDO was on already, and a mode of 0xff was written back as one)
	 */
	bool answered = false;

	for (int go = 0; go < 4 && !answered; go++) {
		answered = pm8008_get(PM8008_REGULATORS, (uint16_t)(base + LDO_ENABLE), &enable, 1) &&
		    pm8008_get(PM8008_REGULATORS, (uint16_t)(base + LDO_MODE_CTL1), &mode, 1) && enable != 0xff && mode != 0xff;
		if (!answered) {
			wait_ms(1);
		}
	}
	if (!answered) {
		give_up("a PM8008i that does not answer");
		return false;
	}
	ldo_was_on[n] = enable & 0x80;
	if (ldo_was_on[n]) {
		say("camera: PM8008i LDO%u was on already: left as it is\n", n);
		return true;
	}
	if (!pm8008_put(PM8008_REGULATORS, (uint16_t)(base + LDO_VSET_LB), (uint8_t)mv, false) ||
	    !pm8008_put(PM8008_REGULATORS, (uint16_t)(base + LDO_VSET_UB), (uint8_t)(mv >> 8), false) ||
	    !pm8008_put(PM8008_REGULATORS, (uint16_t)(base + LDO_MODE_CTL1), (uint8_t)7, false)) {   /* (normal mode: the three bits the register has) */
		return false;
	}
	ldo_switched[n] = true;
	if (!pm8008_put(PM8008_REGULATORS, (uint16_t)(base + LDO_ENABLE), (uint8_t)(enable | 0x80), false)) {
		return false;
	}
	for (int tries = 0, allones = 0; tries < 10; tries++) {
		spin_us(20 + mv * 1000 / 38400 + 1);   /* the driver's wait: 20 us and the set point at the stepper's 38.4 mV/us */
		if (!pm8008_get(PM8008_REGULATORS, (uint16_t)(base + LDO_STATUS1), &status, 1)) {
			give_up("a PM8008i that does not answer");
			return false;
		}
		/*
		 * A byte with every bit set is not a status: a good one reads 0x87, and the bits between
		 * "ready" and the mode are not used. It is what this bus reads when the PM8008i has not
		 * answered properly, as it does for a few goes right after the front camera's rails have
		 * gone down -- and it was read as an over-current, which switched the camera off for the
		 * rest of the run just as Camera.app went back to the wide camera. Ask again.
		 */
		if (status == 0xff) {
			if (allones++ == 0) {
				say("camera: PM8008i LDO%u: a status of all ones, which is no answer: asking again\n", n);
			}
			continue;
		}
		if (status & 0x20) {
			uint8_t again = 0;

			/* as healthy() does while it runs: an over-current counts when it is still there */
			wait_ms(2);
			if (pm8008_get(PM8008_REGULATORS, (uint16_t)(base + LDO_STATUS1), &again, 1) && !(again & 0x20)) {
				say("camera: PM8008i LDO%u: status 0x%02x, and 0x%02x when asked again\n", n, status, again);
				status = again;
			} else {
				say("camera: PM8008i LDO%u reports over-current (status 0x%02x)\n", n, status);
				give_up("an LDO over its current");
				return false;
			}
		}
		if (status & 0x80) {
			say("camera: PM8008i LDO%u on at %u mV (status 0x%02x)\n", n, mv, status);
			return true;
		}
	}
	say("camera: PM8008i LDO%u not ready (status 0x%02x)\n", n, status);
	give_up(status == 0xff ? "a PM8008i whose status is all ones" : "an LDO that is not ready");
	return false;
}

static void
ldo_off(unsigned n)
{
	uint8_t enable = 0;

	if (IS_SM7435()) {
		wl2866d_ldo_off(n);
		return;
	}

	if (n < 1 || n > PM8008_LDOS || !ldo_switched[n]) {
		return;                 /* (one past the seventh was never switched on: ldo_on() refuses it) */
	}
	if (pm8008_get(PM8008_REGULATORS, (uint16_t)(LDO_BASE(n) + LDO_ENABLE), &enable, 1) &&
	    pm8008_put(PM8008_REGULATORS, (uint16_t)(LDO_BASE(n) + LDO_ENABLE), (uint8_t)(enable & ~0x80), true)) {
		ldo_switched[n] = false;
		say("camera: PM8008i LDO%u off\n", n);
	} else {
		say("camera: PM8008i LDO%u COULD NOT BE SWITCHED OFF\n", n);
	}
}

/* ---- the camera's clocks: camcc --------------------------------------------------------------------- */

#define GCC_PHYS                (hakios_board()->clocks.gcc)    /* the SoC file's clocks { } */
#define CAMERA                  (hakios_board()->camera)        /* the SoC file's camera { } */
#define GCC_CAMERA_AHB_CBCR     (CAMERA.gcc_ahb_branch)         /* always on (Linux keeps it so) */
#define GCC_CAMERA_XO_CBCR      (CAMERA.gcc_xo_branch)
#define CAMCC_PHYS              (CAMERA.camcc)
#define CAMCC_SIZE              0x20000UL
#define MCLK_CMD_RCGR           (hw->mclk_cmd)          /* [0] update, [31] the root is off */
#define MCLK_CFG_RCGR           (hw->mclk_cmd + 4)      /* [4:0] divider (2n - 1), [10:8] source (0: the crystal), [13:12] M/N mode */
#define MCLK_M                  (hw->mclk_cmd + 8)
#define MCLK_N                  (hw->mclk_cmd + 12)
#define MCLK_D                  (hw->mclk_cmd + 16)
#define MCLK_CBCR               (hw->mclk_cbcr)         /* [0] enable, [31] the clock is off */
#define TITAN_TOP_GDSCR         (CAMERA.top_gdsc)       /* [0] collapse, [11] keep the registers, [31] on */
#define CBCR_OFF                (1u << 31)
#define CMD_UPDATE              1u
#define GDSC_COLLAPSE           1u
#define GDSC_ON                 (1u << 31)

static vm_offset_t gcc, camcc;
static uint32_t found_mclk_cfg_rcgr, found_mclk_cbcr, found_gdscr, found_mclk_mnd[3];
static bool gdsc_switched, mclk_switched, pll2_switched;

/*
 * camcc's PLL2 (Zonda), for the 24 MHz MCLK the ultra-wide sensor's module file asks for. Where it is and
 * how it is configured are the SoC file's camera { } (pll2, pll2-config: camcc-CODENAME.c's cam_cc_pll2_config;
 * on an SM7325 its "1440MHz Configuration"); it is set as clk_zonda_pll_configure() and started as
 * clk_zonda_pll_enable() do it. The MCLK RCG takes its early output (camera { } pll2-source) divided by 10 and
 * by M/N 1/n, n what makes 24 MHz of the PLL's rate (6 of 1440 MHz: ftbl_cam_cc_mclk0_clk_src's 24 MHz).
 * Taken down as clk_zonda_pll_disable() does, with the MCLK.
 */
#define PLL2_BASE               (CAMERA.pll2)
#define PLL2_MODE               0x00            /* [0] outputs, [1] out of bypass, [2] out of reset, [20] voted, [29] frequency locked, [31] locked */
#define PLL2_L_VAL              0x04
#define PLL2_USER_CTL           0x0c            /* [3:0] the outputs */
#define PLL2_CONFIG_CTL         0x10
#define PLL2_CONFIG_CTL_U       0x14
#define PLL2_CONFIG_CTL_U1      0x18
#define PLL2_TEST_CTL           0x1c            /* [16] stays in CFA (then the frequency lock is what to wait for) */
#define PLL2_OPMODE             0x28            /* 0 standby, 1 run */
#define PLL2_STATUS             0x38
#define XO_KHZ                  19200           /* the crystal the PLLs multiply */

/* PLL2's rate: L times the crystal (a Zonda PLL here has no fraction) */
static uint32_t
pll2_khz(void)
{
	return CAMERA.pll2_config[0] * XO_KHZ;
}

/* n of the M/N 1/n that makes a 24 MHz MCLK of PLL2 after a divider of 10; 0 (and said why) when none does */
static uint32_t
mclk_24mhz_n(void)
{
	uint32_t n = pll2_khz() / 10 / 24000;

	if (n < 2 || n > 255 || n * 10 * 24000 != pll2_khz()) {
		say("camera: PLL2 at %u kHz (the SoC file's pll2-config) makes no 24 MHz by 10 and a whole 1/n\n", pll2_khz());
		return 0;
	}
	return n;
}

static bool
camcc_clocked(void)
{
	return camcc != 0 && gcc != 0 && (rd(gcc + GCC_CAMERA_AHB_CBCR) & CBCR_OFF) == 0;
}

static bool
camcc_readable(void)
{
	if (!IS_SM7435()) {
		return true;
	}
	return camcc_clocked();
}

static void
show_clocks(void)
{
	say("camera: GCC: camera AHB %#x, camera XO %#x\n", rd(gcc + GCC_CAMERA_AHB_CBCR), rd(gcc + GCC_CAMERA_XO_CBCR));
	if (!camcc_readable()) {
		say("camera: camcc: skipped (GCC camera AHB is off)\n");
		return;
	}
	say("camera: camcc: titan top GDSC %#x; the sensor's MCLK RCG cmd %#x cfg %#x m %#x n %#x d %#x, branch %#x\n", rd(camcc + TITAN_TOP_GDSCR),
	    rd(camcc + MCLK_CMD_RCGR), rd(camcc + MCLK_CFG_RCGR), rd(camcc + MCLK_M), rd(camcc + MCLK_N), rd(camcc + MCLK_D),
	    rd(camcc + MCLK_CBCR));
}

/* camcc's registers: only these, each read back (an RCG's update bit and a GDSC's status by waiting for them) */
static bool
camcc_put(uint32_t offset, uint32_t value, uint32_t check_mask)
{
	if (offset != TITAN_TOP_GDSCR && offset != MCLK_CFG_RCGR && offset != MCLK_CMD_RCGR && offset != MCLK_CBCR && offset != MCLK_M &&
	    offset != MCLK_N && offset != MCLK_D && !(offset >= PLL2_BASE && offset <= PLL2_BASE + PLL2_STATUS)) {
		give_up("a camcc register that is not to be written");
		return false;
	}
	wr(camcc + offset, value);
	if ((rd(camcc + offset) & check_mask) != (value & check_mask)) {
		say("camera: camcc %#x <- %#x, but it reads %#x\n", offset, value, rd(camcc + offset));
		give_up("a camcc register that did not read back");
		return false;
	}
	return true;
}

static bool
wait_bits(uint32_t offset, uint32_t mask, uint32_t want, uint32_t us)
{
	for (uint32_t waited = 0; waited <= us; waited += 10) {
		if ((rd(camcc + offset) & mask) == want) {
			return true;
		}
		spin_us(10);
	}
	return false;
}

static bool rails(bool on);
static bool rpmh_ldo_set(const char *name, bool on, uint32_t mv, uint32_t *base_io);
static bool rails_voted;
static bool sm7435_gcc_cam_on;

#define SM7435_GCC_CAMERA_SLEEP_CBCR    0x36018u

static bool
sm7435_gcc_cbcr_on(const char *name, uint32_t off)
{
	if (gcc == 0 || off == 0) {
		return true;
	}
	if ((rd(gcc + off) & CBCR_OFF) == 0) {
		return true;
	}
	wr(gcc + off, rd(gcc + off) | 1u);
	for (unsigned w = 0; rd(gcc + off) & CBCR_OFF; w += 10) {
		if (w > 500) {
			say("camera: GCC %s (%#x) does not come on (%#x)\n", name, off, rd(gcc + off));
			return false;
		}
		spin_us(10);
	}
	return true;
}

static bool
gdsc_on(void)
{
	if (IS_SM7435()) {
		if (!rails(true)) {
			give_up("RPMh did not take the camera's rails");
			return false;
		}
		if (!sm7435_gcc_cbcr_on("camera_ahb", GCC_CAMERA_AHB_CBCR) ||
		    !sm7435_gcc_cbcr_on("camera_xo", GCC_CAMERA_XO_CBCR) ||
		    !sm7435_gcc_cbcr_on("camera_sleep", SM7435_GCC_CAMERA_SLEEP_CBCR)) {
			give_up("a GCC camera clock that does not come on");
			return false;
		}
		sm7435_gcc_cam_on = true;
	}
	found_gdscr = rd(camcc + TITAN_TOP_GDSCR);
	if (!(found_gdscr & GDSC_COLLAPSE) && (found_gdscr & GDSC_ON)) {
		say("camera: the titan top power domain was on already\n");
		return true;
	}
	if (!camcc_put(TITAN_TOP_GDSCR, found_gdscr & ~GDSC_COLLAPSE, GDSC_COLLAPSE)) {
		return false;
	}
	gdsc_switched = true;
	spin_us(1);
	if (!wait_bits(TITAN_TOP_GDSCR, GDSC_ON, GDSC_ON, IS_SM7435() ? 5000 : 100)) {
		say("camera: the titan top power domain does not come on (%#x)\n", rd(camcc + TITAN_TOP_GDSCR));
		give_up("a power domain that does not come on");
		return false;
	}
	say("camera: the titan top power domain on (%#x)\n", rd(camcc + TITAN_TOP_GDSCR));
	return true;
}

static void
gdsc_off(void)
{
	if (!gdsc_switched || !camcc_clocked()) {
		gdsc_switched = false;
		return;
	}
	wr(camcc + TITAN_TOP_GDSCR, rd(camcc + TITAN_TOP_GDSCR) | GDSC_COLLAPSE);
	gdsc_switched = false;
	say("camera: the titan top power domain %s (%#x)\n", wait_bits(TITAN_TOP_GDSCR, GDSC_ON, 0, 100) ? "off" : "NOT OFF",
	    rd(camcc + TITAN_TOP_GDSCR));
}

/* MCLK at 19.2 MHz: the RCG from the crystal, divider 1, no M/N; then the branch; then the pin. */
static bool
pll2_up(void)
{
	uint32_t mode = rd(camcc + PLL2_BASE + PLL2_MODE);

	if (mode & (1u | 1u << 20)) {
		give_up("camcc's PLL2 is running or voted for already (somebody else's)");
		return false;
	}
	pll2_switched = true;
	/* clk_zonda_pll_configure() */
	const uint32_t *config = CAMERA.pll2_config;      /* L, config, config_u, config_u1, user */

	if (!camcc_put(PLL2_BASE + PLL2_L_VAL, config[0], ~0u) || !camcc_put(PLL2_BASE + PLL2_CONFIG_CTL, config[1], ~0u) ||
	    !camcc_put(PLL2_BASE + PLL2_CONFIG_CTL_U, config[2], ~0u) || !camcc_put(PLL2_BASE + PLL2_CONFIG_CTL_U1, config[3], ~0u) ||
	    !camcc_put(PLL2_BASE + PLL2_USER_CTL, config[4], ~0u) ||
	    !camcc_put(PLL2_BASE + PLL2_MODE, rd(camcc + PLL2_BASE + PLL2_MODE) & ~2u, 2) ||
	    !camcc_put(PLL2_BASE + PLL2_MODE, rd(camcc + PLL2_BASE + PLL2_MODE) & ~1u, 1) ||
	    !camcc_put(PLL2_BASE + PLL2_OPMODE, 0, 1) ||
	    !camcc_put(PLL2_BASE + PLL2_MODE, rd(camcc + PLL2_BASE + PLL2_MODE) | 4u, 4)) {
		return false;
	}
	/* clk_zonda_pll_enable(): out of bypass, 1 us, out of reset, run, locked, the outputs on */
	if (!camcc_put(PLL2_BASE + PLL2_MODE, rd(camcc + PLL2_BASE + PLL2_MODE) | 2u, 2)) {
		return false;
	}
	spin_us(1);
	if (!camcc_put(PLL2_BASE + PLL2_MODE, rd(camcc + PLL2_BASE + PLL2_MODE) | 4u, 4) || !camcc_put(PLL2_BASE + PLL2_OPMODE, 1, 1)) {
		return false;
	}
	uint32_t lock = rd(camcc + PLL2_BASE + PLL2_TEST_CTL) & (1u << 16) ? 1u << 29 : 1u << 31;

	if (!wait_bits(PLL2_BASE + PLL2_MODE, lock, lock, 1000)) {
		say("camera: camcc's PLL2 does not lock (mode %#x)\n", rd(camcc + PLL2_BASE + PLL2_MODE));
		give_up("a PLL that does not lock");
		return false;
	}
	if (!camcc_put(PLL2_BASE + PLL2_USER_CTL, rd(camcc + PLL2_BASE + PLL2_USER_CTL) | 0xf, 0xf) ||
	    !camcc_put(PLL2_BASE + PLL2_MODE, rd(camcc + PLL2_BASE + PLL2_MODE) | 1u, 1)) {
		return false;
	}
	say("camera: camcc's PLL2 locked at %u MHz (mode %#x, user_ctl %#x)\n", pll2_khz() / 1000, rd(camcc + PLL2_BASE + PLL2_MODE),
	    rd(camcc + PLL2_BASE + PLL2_USER_CTL));
	return true;
}

static void
pll2_down(void)
{
	if (!pll2_switched) {
		return;
	}
	wr(camcc + PLL2_BASE + PLL2_MODE, rd(camcc + PLL2_BASE + PLL2_MODE) & ~1u);
	wr(camcc + PLL2_BASE + PLL2_USER_CTL, rd(camcc + PLL2_BASE + PLL2_USER_CTL) & ~0xfu);
	wr(camcc + PLL2_BASE + PLL2_MODE, rd(camcc + PLL2_BASE + PLL2_MODE) & ~6u);
	wr(camcc + PLL2_BASE + PLL2_OPMODE, 0);
	pll2_switched = false;
	say("camera: camcc's PLL2 off (mode %#x)\n", rd(camcc + PLL2_BASE + PLL2_MODE));
}

/* MCLK at 19.2 MHz from the crystal itself, or at 24 MHz from PLL2 (khz: the module file's rate) */
static bool
mclk_on(uint32_t khz)
{
	bool pll = khz == 24000;
	uint32_t n = pll ? mclk_24mhz_n() : 0;

	if (pll && n == 0) {
		give_up("an MCLK the PLL cannot make");
		return false;
	}

	found_mclk_cfg_rcgr = rd(camcc + MCLK_CFG_RCGR);
	found_mclk_cbcr = rd(camcc + MCLK_CBCR);
	found_mclk_mnd[0] = rd(camcc + MCLK_M);
	found_mclk_mnd[1] = rd(camcc + MCLK_N);
	found_mclk_mnd[2] = rd(camcc + MCLK_D);
	if (found_mclk_cbcr & 1) {
		give_up("MCLK is on already (somebody else's)");
		return false;
	}
	if (pll) {
		/* __clk_rcg2_configure(): M 1, N as ~(n - m), D as ~2d (2d = n), then PLL2's source, divider 2 * 10 - 1, dual-edge M/N */
		if (!pll2_up() || !camcc_put(MCLK_M, (found_mclk_mnd[0] & ~0xffu) | 1, 0xff) ||
		    !camcc_put(MCLK_N, (found_mclk_mnd[1] & ~0xffu) | (~(n - 1) & 0xff), 0xff) ||
		    !camcc_put(MCLK_D, (found_mclk_mnd[2] & ~0xffu) | (~n & 0xff), 0xff)) {
			mclk_switched = true;
			return false;
		}
	}
	mclk_switched = true;
	if (!camcc_put(MCLK_CFG_RCGR, (found_mclk_cfg_rcgr & ~0x371fu) | (pll ? (uint32_t)CAMERA.pll2_source << 8 | 2u << 12 | 19u : 0u << 8 | 1u), 0x371f) ||
	    !camcc_put(MCLK_CMD_RCGR, rd(camcc + MCLK_CMD_RCGR) | CMD_UPDATE, 0)) {
		return false;
	}
	if (!wait_bits(MCLK_CMD_RCGR, CMD_UPDATE, 0, 500)) {
		say("camera: MCLK's RCG does not take its configuration (cmd %#x)\n", rd(camcc + MCLK_CMD_RCGR));
		give_up("an RCG that does not update");
		return false;
	}
	if (!camcc_put(MCLK_CBCR, found_mclk_cbcr | 1, 1)) {
		return false;
	}
	if (!wait_bits(MCLK_CBCR, CBCR_OFF, 0, 500)) {
		say("camera: MCLK's branch does not come on (%#x)\n", rd(camcc + MCLK_CBCR));
		give_up("a clock that does not come on");
		return false;
	}
	wr(GPIO_CFG(hw->mclk_pin), CFG_FUNCTION(1) | CFG_DRIVE_MA(4));    /* cam_mclk, no pull, 4 mA: cam_macro_mclk_active, cam_wide_mclk_active */
	say("camera: MCLK on at %u.%u MHz (RCG cfg %#x, branch %#x)\n", khz / 1000, khz % 1000 / 100, rd(camcc + MCLK_CFG_RCGR),
	    rd(camcc + MCLK_CBCR));
	return true;
}

static void
mclk_off(void)
{
	if (!mclk_switched) {
		return;
	}
	if (pins_found) {
		wr(GPIO_CFG(hw->mclk_pin), found_mclk_cfg);
	}
	if (!camcc_clocked()) {
		mclk_switched = false;
		return;
	}
	wr(camcc + MCLK_CBCR, rd(camcc + MCLK_CBCR) & ~1u);
	(void)wait_bits(MCLK_CBCR, CBCR_OFF, CBCR_OFF, 500);
	wr(camcc + MCLK_CFG_RCGR, found_mclk_cfg_rcgr);
	wr(camcc + MCLK_CMD_RCGR, rd(camcc + MCLK_CMD_RCGR) | CMD_UPDATE);
	(void)wait_bits(MCLK_CMD_RCGR, CMD_UPDATE, 0, 500);
	if (pll2_switched) {
		wr(camcc + MCLK_M, found_mclk_mnd[0]);
		wr(camcc + MCLK_N, found_mclk_mnd[1]);
		wr(camcc + MCLK_D, found_mclk_mnd[2]);
		pll2_down();
	}
	mclk_switched = false;
	say("camera: MCLK off (branch %#x, RCG cfg %#x as found)\n", rd(camcc + MCLK_CBCR), rd(camcc + MCLK_CFG_RCGR));
}

/* ---- the sensor's tables, its power and its ID ---------------------------------------------------------- */

/*
 * The sensor's tables are Android's, read at run time from fw/ of the small image, where
 * userland/build.sh puts what components/camera/tools/camsensor.py makes of the sensor's module file ("RWCTAB02"):
 * the slave address and the chip ID's read, the lane assignment, the modes, the power sequences
 * (Android's cam_sensor kinds: 0 MCLK, 1 VANA, 2 VDIG, 3 VIO, 8 RESET, with their delays) and the
 * register tables (init, res0.., on, off, ...).
 */
struct ctab_head {
	char            magic[8];       /* "RWCTAB02" */
	uint32_t        slave, address_bytes, data_bytes, id_address, id, id_mask, lane_assign, modes;
};
struct ctab_mode {
	uint32_t        width, height, x, y, lanes, cphy, settle, pixel_clock, line_length, frame_length, fps_milli, data_type;
};
struct ctab_entry {
	uint16_t        address, data;  /* (a power sequence's: kind, value -- MCLK in kHz) */
	uint8_t         address_bytes, data_bytes, operation, zero;
	uint32_t        delay_us;
};

static const struct ctab_head *ctab;
static const struct ctab_mode *ctab_modes;

/* the sensor the rest works on: its descriptor, its CCI master's pins (its tables are loaded afresh: ctab_load()) */
static void
select_sensor(unsigned i)
{
	hw_index = i;
	hw = &sensors[i];
	cci_bus.name = hw->bus_name;
	cci_bus.pins.sda = hw->sda;
	cci_bus.pins.scl = hw->scl;
	ctab = NULL;
}
static const uint8_t *ctab_power, *ctab_tables;
static uint64_t ctab_size;

static bool
ctab_load(void)
{
	const uint8_t *at, *end;

	ctab = (const struct ctab_head *)hakios_wifi_file(hw->tab, &ctab_size);
	if (ctab == NULL || ctab_size < sizeof(*ctab) || memcmp(ctab->magic, "RWCTAB02", 8) != 0 || ctab->modes == 0 ||
	    ctab->modes > 16) {
		say("camera: no %s (RWCTAB02) in fw/ of the small image (made from fw-camera/ when it is built)\n", hw->tab);
		ctab = NULL;
		return false;
	}
	end = (const uint8_t *)ctab + ctab_size;
	ctab_modes = (const struct ctab_mode *)(ctab + 1);
	ctab_power = (const uint8_t *)(ctab_modes + ctab->modes);
	at = ctab_power;
	for (int p = 0; p < 2; p++) {
		if (at + 12 > end) {
			ctab = NULL;
			return false;
		}
		at += 12 + *(const uint32_t *)(at + 8) * sizeof(struct ctab_entry);
	}
	ctab_tables = at;
	if (ctab_tables + 4 > end) {
		ctab = NULL;
		return false;
	}
	say("camera: the %s sensor's tables: slave %#x, chip ID %#x at %#x, lanes %#x, %u modes, %u tables\n", hw->name, ctab->slave,
	    ctab->id, ctab->id_address, ctab->lane_assign, ctab->modes, *(const uint32_t *)ctab_tables);
	for (uint32_t m = 0; m < ctab->modes; m++) {
		const struct ctab_mode *o = &ctab_modes[m];

		say("camera:   mode %u: %ux%u at %u,%u, %u %s, settle %u, pixel clock %u, line %u, frame %u, %u.%03u frames/s\n", m, o->width,
		    o->height, o->x, o->y, o->lanes, o->cphy ? "trio(s), C-PHY" : "lane(s), D-PHY", o->settle, o->pixel_clock,
		    o->line_length, o->frame_length, o->fps_milli / 1000, o->fps_milli % 1000);
	}
	return true;
}

static const struct ctab_entry *
ctab_block(const uint8_t *at, uint32_t blocks, const char *name, uint32_t *count)
{
	const uint8_t *end = (const uint8_t *)ctab + ctab_size;

	for (uint32_t t = 0; t < blocks && at + 12 <= end; t++) {
		uint32_t n = *(const uint32_t *)(at + 8);

		if (strncmp((const char *)at, name, 8) == 0 && at + 12 + n * sizeof(struct ctab_entry) <= end) {
			*count = n;
			return (const struct ctab_entry *)(at + 12);
		}
		at += 12 + n * sizeof(struct ctab_entry);
	}
	*count = 0;
	return NULL;
}

static const struct ctab_entry *
ctab_find(const char *name, uint32_t *count)
{
	return ctab == NULL ? NULL : ctab_block(ctab_tables + 4, *(const uint32_t *)ctab_tables, name, count);
}

static uint8_t
sensor_address(void)
{
	return (uint8_t)(ctab->slave >> 1);    /* (the module file's is the 8-bit one) */
}

static bool chip_enable_switched, powered, reset_driven;

/*
 * The pins of the GPIO-switched supplies as they were found, and whether each was switched: one each of the
 * sensor's VANA, VDIG and VIO (supply_gpio()). A sensor may have more than one so switched (tools/boards.py takes
 * any of the three as a pin, each its own): with one record for all, the second switched on wrote over what was
 * found of the first, the first was put back as the second had been found, and the second was left on.
 */
static uint32_t found_supply_cfg[3], found_supply_io[3];
static bool supply_gpio_switched[3];
static bool supply_rpmh_switched[3];
static uint32_t supply_rpmh_base[3];

static unsigned
supply_gpio(const struct hakios_camera_supply *s)
{
	return s == &hw->vana ? 0 : s == &hw->vdig ? 1 : 2;
}

/* A GPIO-switched supply (the wide sensor's VANA, the ultra-wide's VDIG): the pin a high output (GPIO, no pull, 2 mA: cam_sensor_active_*). */
static bool
supply_on(const struct hakios_camera_supply *s)
{
	if (s->kind == HAKIOS_SUPPLY_LDO) {
		return ldo_on(s->ldo, s->mv);
	}
	if (s->kind == HAKIOS_SUPPLY_GPIO) {
		unsigned which = supply_gpio(s);

		if (s->gpio >= TLMM_SIZE / 0x1000) {
			give_up("a supply's pin past the pins there are");     /* (tools/boards.py says 0 to 255; the table is not trusted past it) */
			return false;
		}
		found_supply_cfg[which] = rd(GPIO_CFG(s->gpio));
		found_supply_io[which] = rd(GPIO_IO(s->gpio));
		supply_gpio_switched[which] = true;
		wr(GPIO_IO(s->gpio), 2);
		wr(GPIO_CFG(s->gpio), CFG_OUTPUT | CFG_DRIVE_MA(2));
		if ((rd(GPIO_CFG(s->gpio)) & 0x3ff) != (CFG_OUTPUT | CFG_DRIVE_MA(2)) || !(rd(GPIO_IO(s->gpio)) & 2)) {
			give_up("a supply's pin that does not read back");
			return false;
		}
		spin_us(s->ramp_us);
		say("camera: gpio%u high: the fixed %u.%u V regulator on\n", s->gpio, s->mv / 1000, s->mv % 1000 / 100);
		return true;
	}
	if (s->kind == HAKIOS_SUPPLY_RPMH) {
		unsigned which = supply_gpio(s);

		if (!rpmh_ldo_set(s->rpmh, true, s->mv, &supply_rpmh_base[which])) {
			give_up("an RPMh supply that did not come on");
			return false;
		}
		supply_rpmh_switched[which] = true;
		spin_us(500);
		return true;
	}
	give_up("a supply this sensor does not have");
	return false;
}

static void
supply_off(const struct hakios_camera_supply *s)
{
	if (s->kind == HAKIOS_SUPPLY_LDO) {
		ldo_off(s->ldo);
	} else if (s->kind == HAKIOS_SUPPLY_GPIO && supply_gpio_switched[supply_gpio(s)]) {
		unsigned which = supply_gpio(s);

		wr(GPIO_IO(s->gpio), 0);
		spin_us(10);
		wr(GPIO_IO(s->gpio), found_supply_io[which] & 2);
		wr(GPIO_CFG(s->gpio), found_supply_cfg[which]);
		supply_gpio_switched[which] = false;
		say("camera: gpio%u back as it was found: the fixed regulator off\n", s->gpio);
	} else if (s->kind == HAKIOS_SUPPLY_RPMH && supply_rpmh_switched[supply_gpio(s)]) {
		unsigned which = supply_gpio(s);

		(void)rpmh_ldo_set(s->rpmh, false, 0, &supply_rpmh_base[which]);
		supply_rpmh_switched[which] = false;
	}
}

static void
sensor_delay(uint32_t us)
{
	if (us >= 1000) {
		wait_ms(us / 1000);
		us %= 1000;
	}
	spin_us(us);
}

/* One step of the module file's power sequence (`up': part of the power-up, where a fault stops it). */
static bool
power_step(const struct ctab_entry *e, bool up)
{
	const struct hakios_camera_supply *s = e->address == 1 ? &hw->vana : e->address == 2 ? &hw->vdig : e->address == 3 ? &hw->vio : NULL;

	switch (e->address) {
	case 8:
		reset_driven = true;
		reset_pin(e->data != 0);
		break;
	case 0:
		if (e->data != 0 && e->data != 19200 && e->data != 24000) {
			give_up("an MCLK rate not known here");
			return false;
		}
		if (e->data != 0) {
			if (!up || !gdsc_on() || !mclk_on(e->data)) {
				return false;
			}
		} else {
			mclk_off();
		}
		break;
	case 1: case 2: case 3:
		if (s->kind == HAKIOS_SUPPLY_NONE) {
			give_up("a supply the device tree does not give this sensor");
			return false;
		}
		if (e->data != 0) {
			if (!up || !supply_on(s)) {
				return false;
			}
		} else {
			supply_off(s);
		}
		break;
	case 4: case 5: case 6:
		/* Auxiliary/OIS/VAF rail step (e.g. S5KHP3 custom_reg1): AF rail is managed separately by af_up(). */
		break;
	default:
		say("camera: a power step of kind %u, which this does not know\n", e->address);
		give_up("a power sequence not understood");
		return false;
	}
	sensor_delay(e->delay_us);
	return true;
}

/* Everything that was switched on, off again: the module file's power-down, then the rest as it was found. */
static void
power_down(void)
{
	bool was = powered || mclk_switched || gdsc_switched || reset_driven || chip_enable_switched || pgpio_changed || wl2866d_en_saved ||
	    (IS_SM7435() && rails_voted) ||
	    supply_gpio_switched[0] || supply_gpio_switched[1] || supply_gpio_switched[2] ||
	    supply_rpmh_switched[0] || supply_rpmh_switched[1] || supply_rpmh_switched[2];
	uint32_t count = 0;
	const struct ctab_entry *e = ctab != NULL ? ctab_block(ctab_power, 2, "pwrdn", &count) : NULL;

	for (unsigned n = 1; n <= PM8008_LDOS; n++) {
		was |= ldo_switched[n];
	}
	if (!was) {
		return;
	}
	say("camera: powering down\n");
	for (uint32_t i = 0; e != NULL && i < count; i++) {
		(void)power_step(&e[i], false);
	}
	/* (whatever the sequence did not reach) */
	mclk_off();
	if (reset_driven) {
		reset_pin(false);
	}
	supply_off(&hw->vio);
	supply_off(&hw->vana);
	supply_off(&hw->vdig);
	gdsc_off();
	if (IS_SM7435() && rails_voted) {
		(void)rails(false);
	}
	wl2866d_down();
	/*
	 * The PM8008i itself stays as it is between one use of the camera and the next: out of reset and
	 * enabled, with its LDOs off (they are switched above). Put back into reset it does come out
	 * again -- it answers for its revision at 0x08 -- but its regulators are deaf from then on (a
	 * write to 0x09 reads back 0xff), and the camera is gone for the rest of the run. It is put back
	 * as it was found when the kernel leaves (hakios_camera_quiesce), which is where Android gets
	 * the phone back.
	 */
	if (leaving && chip_enable_switched) {
		uint8_t enable = 0;

		if (pm8008_get(PM8008_CHIP, MISC_CHIP_ENABLE, &enable, 1) &&
		    pm8008_put(PM8008_CHIP, MISC_CHIP_ENABLE, (uint8_t)(enable & ~1), true)) {
			say("camera: the PM8008i's chip enable back off\n");
		} else {
			say("camera: the PM8008i's chip enable COULD NOT BE PUT BACK\n");
		}
		chip_enable_switched = false;
	}
	if (leaving && pgpio_changed) {
		uint8_t now[5] = { 0 };
		bool all = pgpio_read_all(now);

		for (int i = 4; all && i >= 0; i--) {
			if (now[i] != pgpio_found_regs[i]) {
				all &= pgpio_put(pgpio_which[i], pgpio_found_regs[i], true);
			}
		}
		say("camera: the PM8008i's reset GPIO %s\n", all ? "back as it was found" : "COULD NOT BE PUT BACK");
		pgpio_changed = false;
	}
	if (reset_driven && pins_found) {
		wr(GPIO_IO(hw->reset), found_reset_io & 2);
		wr(GPIO_CFG(hw->reset), found_reset_cfg);
		reset_driven = false;
	}
	powered = false;
	if (pm8008_retries != 0) {
		say("camera: powered down (the PM8008i needed %llu more goes on its I2C)\n", pm8008_retries);
	} else {
		say("camera: powered down\n");
	}
}

/* The PM8008i out of reset (its reset pin as Android drives it) and enabled. */
static bool
pm8008_up(void)
{
	uint8_t regs[5], revid[4] = { 0 }, enable = 0;

	if (IS_SM7435()) {
		return wl2866d_up();
	}

	if (!pgpio_read_all(regs)) {
		give_up("the PM8008i's reset GPIO cannot be read");
		return false;
	}
	if (!pgpio_changed) {           /* (as Android left it, which is what the run's end puts back) */
		memcpy(pgpio_found_regs, regs, sizeof(regs));
	}
	if (!pgpio_active(regs)) {
		uint8_t want[5] = { (uint8_t)(regs[0] & ~7), (uint8_t)((regs[1] & ~7) | 5), (uint8_t)((regs[2] & ~3) | 1), 0x80,
			            (uint8_t)(regs[4] | 0x80) };

		say("camera: the PM8008i is held in reset (GPIO 3 vin, pull, mode, source, enable: %02x %02x %02x %02x %02x): let out as "
		    "Android lets it out\n", regs[0], regs[1], regs[2], regs[3], regs[4]);
		pgpio_changed = true;
		for (int i = 0; i < 5; i++) {
			/* (only what differs, in the order Android's pinctrl driver writes them: the enable last) */
			if (want[i] != regs[i] && !pgpio_put(pgpio_which[i], want[i], false)) {
				return false;
			}
		}
		wait_ms(5);
	}
	if (!pm8008_get(PM8008_CHIP, REVID_BASE, revid, 4)) {
		give_up("the PM8008i does not answer");
		return false;
	}
	say("camera: the PM8008i answers: revision %02x %02x %02x %02x\n", revid[0], revid[1], revid[2], revid[3]);
	/* (all ones is no answer on this bus: asked again -- see ldo_on) */
	bool answered = false;

	for (int go = 0; go < 4 && !answered; go++) {
		answered = pm8008_get(PM8008_CHIP, MISC_CHIP_ENABLE, &enable, 1) && enable != 0xff;
		if (!answered) {
			wait_ms(1);
		}
	}
	if (!answered) {
		give_up("the PM8008i does not answer");
		return false;
	}
	if (!(enable & 1)) {
		if (!pm8008_put(PM8008_CHIP, MISC_CHIP_ENABLE, (uint8_t)(enable | 1), false)) {
			return false;
		}
		chip_enable_switched = true;
		say("camera: the PM8008i's chip enabled\n");
	}
	return true;
}

/* The module file's power-up, step by step. */
static bool
power_up(void)
{
	uint32_t count = 0;
	const struct ctab_entry *e = ctab != NULL ? ctab_block(ctab_power, 2, "pwrup", &count) : NULL;

	if (e == NULL) {
		give_up("no power sequence");
		return false;
	}
	powered = true;
	if (!pm8008_up()) {
		return false;
	}
	for (uint32_t i = 0; i < count; i++) {
		if (!power_step(&e[i], true)) {
			return false;
		}
	}
	say("camera: the %s sensor powered up (%u steps)\n", hw->name, count);
	return true;
}

static bool
read_chip_id(void)
{
	uint8_t where[2] = { (uint8_t)(ctab->id_address >> 8), (uint8_t)ctab->id_address }, id[4] = { 0, 0, 0, 0 };
	unsigned out = ctab->address_bytes == 2 ? 2 : 1, in = ctab->data_bytes >= 1 && ctab->data_bytes <= 4 ? ctab->data_bytes : 2;
	uint32_t chip = 0;

	/*
	 * The first word asked of the sensor after its supplies have come up. Powered up again within a
	 * run -- the capture graph stops and starts the stream as the application reconfigures its
	 * session -- it is not always ready by the time the power sequence's own waits are over, and one
	 * unanswered transfer used to end the camera for the rest of the run. It is asked again, for as
	 * long as the sensor's own data sheet would have it waiting.
	 */
	unsigned go;

	for (go = 0; go < 20; go++) {
		if (i2c_transfer(&cci_bus, sensor_address(), out == 2 ? where : where + 1, out, id, in)) {
			break;
		}
		wait_ms(2);
	}
	if (go == 20) {
		say("camera: the %s sensor does not answer at 0x%02x\n", hw->name, sensor_address());
		return false;
	}
	if (go != 0) {
		say("camera: the %s sensor answered at 0x%02x after %u more goes (%u ms)\n", hw->name, sensor_address(), go, go * 2);
	}
	for (unsigned i = 0; i < in; i++) {
		chip = chip << 8 | id[i];
	}
	say("camera: the %s sensor's chip ID: 0x%04x (%s)\n", hw->name, chip, (chip & ctab->id_mask) == (ctab->id & ctab->id_mask) ?
	    "as Android expects" : "NOT what Android expects");
	return (chip & ctab->id_mask) == (ctab->id & ctab->id_mask);
}

/*
 * While powered up: the LDOs switched on still ready and not over their current. An over-current is
 * asked again 2 ms on before it counts: the lens motor's moves show one on LDO5 for an instant (at a
 * move of a few hundred steps, now and then), and the camera went on as before every time it was not
 * looked at then. And a status of all ones or all zeros is a read that went wrong on the bit-banged bus,
 * not the chip's (0xff, every bit, over-current included), asked again too. What counts is a state
 * still there at three looks in a row, some three seconds of frames: taken at the first look, an
 * LDO5 status of 0xbf and then 0xff ended the camera after a minute of the Camera app's preview
 * (28.11), the chip well again at the next look.
 */
#define LDO_BAD_LOOKS   3

static unsigned ldo_bad[8];

static bool
healthy(void)
{
	if (IS_SM7435()) {
		return true;
	}
	for (unsigned n = 1; n <= PM8008_LDOS; n++) {
		uint8_t status = 0;
		bool read = false;

		if (!ldo_switched[n]) {
			continue;
		}
		for (int look = 0; look < 3; look++) {
			read = pm8008_get(PM8008_REGULATORS, (uint16_t)(LDO_BASE(n) + LDO_STATUS1), &status, 1) && status != 0xff && status != 0;
			if (read && (status & 0x80) && !(status & 0x20)) {
				break;
			}
			if (look < 2) {
				say("camera: PM8008i LDO%u: status 0x%02x%s, asked again\n", n, status, read ? "" : " (a read gone wrong)");
				wait_ms(2);
			}
		}
		if (!read || !(status & 0x80) || (status & 0x20)) {
			if (++ldo_bad[n] < LDO_BAD_LOOKS) {
				say("camera: PM8008i LDO%u: status 0x%02x%s (%u look(s) so)\n", n, status, read ? "" : ", no good read", ldo_bad[n]);
				continue;
			}
			say("camera: PM8008i LDO%u: status 0x%02x, %u looks in a row\n", n, status, ldo_bad[n]);
			give_up("an LDO that is no longer well");
			return false;
		}
		ldo_bad[n] = 0;
	}
	return true;
}

/* ---- the camera subsystem's surroundings, read only: rails, the SMMU, camcc's PLLs ------------------- */

/*
 * What the camera's blocks need beyond the sensor (a look first, nothing written): the CX and MX
 * rails' levels (camcc's clocks at Android's rates want CX at SVS and, for PLL0's 1.2 GHz, MX at
 * SVS_L1), asked of RPMh by level positions from the boot loader's command database; what the
 * application processors' RPMh sequencer (DRV 2) holds for them; the two rails' set points in their
 * regulators (PM8350C S2 and S10); what the SMMU has for the IFEs' streams (dt: 0x800 and 0xc00 with
 * the mask 0x4e0); camcc's PLL0 and PLL6.
 */
#define CMD_DB_PHYS             (hakios_board()->rpmh.cmd_db)           /* the SoC file's rpmh { } */
#define CMD_DB_SIZE             (hakios_board()->rpmh.cmd_db_size)
#define RSC_PHYS                (hakios_board()->rpmh.rsc)      /* DRV 2's (dt: rsc@18200000, drv-id 2) */
#define RSC_TCS_BASE            (hakios_board()->rpmh.tcs_offset)
#define RSC_TCS(n)              (RSC_TCS_BASE + 672 * (n))
#define TCS_CONTROL             0x14
#define TCS_STATUS              0x18
#define TCS_ENABLED             0x1c
#define TCS_COMMAND(c)          (0x30 + 20 * (c))       /* message id, address, value, status */
#define RSC_TCS_COUNT           8               /* dt qcom,tcs-config: 2 active, 3 sleep, 3 wake */

#include "cmd_db.h"

static const struct cmd_db_header *cmd_db;
static vm_offset_t rsc;

/* RPMh's address for a resource, and its levels (as many as `max'); 0: not there. */
static uint32_t
rpmh_resource(const char *name, uint16_t *levels, unsigned max, unsigned *count)
{
	if (cmd_db == NULL) {
		cmd_db = (const struct cmd_db_header *)ml_io_map_unmappable(CMD_DB_PHYS, CMD_DB_SIZE, VM_WIMG_WCOMB);
	}
	return hakios_cmd_db_levels(cmd_db, CMD_DB_SIZE, name, levels, max, count);
}

static void
show_rail(const char *name, uint32_t *address)
{
	uint16_t levels[16];
	unsigned count;
	char line[200];
	int at;

	*address = rpmh_resource(name, levels, 16, &count);
	at = snprintf(line, sizeof(line), "camera: RPMh's %s at %#x, levels:", name, *address);
	for (unsigned l = 0; l < count && at < (int)sizeof(line) - 8; l++) {
		at += snprintf(line + at, sizeof(line) - (size_t)at, " %u", levels[l]);
	}
	say("%s\n", line);
	/* what DRV 2's sequencer holds for it, in any of its TCSs */
	for (unsigned t = 0; *address != 0 && t < RSC_TCS_COUNT; t++) {
		uint32_t enabled = rd(rsc + RSC_TCS(t) + TCS_ENABLED);

		for (unsigned c = 0; c < 16; c++) {
			uint32_t where = rd(rsc + RSC_TCS(t) + TCS_COMMAND(c) + 4);

			if (where == *address) {
				say("camera:   TCS %u command %u: value %u (position), %senabled, message id %#x, status %#x\n", t, c,
				    rd(rsc + RSC_TCS(t) + TCS_COMMAND(c) + 8), (enabled >> c) & 1 ? "" : "not ",
				    rd(rsc + RSC_TCS(t) + TCS_COMMAND(c)), rd(rsc + RSC_TCS(t) + TCS_COMMAND(c) + 12));
			}
		}
	}
}

#define SMMU_PHYS               ((unsigned long)hakios_board()->smmu.apps)      /* the SoC file's smmu { } */
#define IFE_STREAM              (hakios_board()->smmu.camera_stream[0])     /* the SoC file's smmu { } */
#define IFE_STREAM_MASK         (hakios_board()->smmu.camera_stream[1])

static vm_offset_t smmu;

static void
show_smmu(void)
{
	uint32_t scr0 = rd(smmu + SMMU_SCR0), idr0 = rd(smmu + SMMU_IDR0), idr1 = rd(smmu + SMMU_IDR1), free_matches = 0;
	bool used[256] = { false };
	unsigned contexts = idr1 & 0xff, free_contexts = 0;

	for (uint32_t n = 0; n < (idr0 & 0xff) && SMMU_SMR(n) < 0xc00; n++) {
		uint32_t smr = rd(smmu + SMMU_SMR(n)), s2cr = rd(smmu + SMMU_S2CR(n));
		uint32_t stream = smr & 0x7fff, mask = smr >> 16 & 0x7fff;

		if (!(smr >> 31)) {
			free_matches++;
			continue;
		}
		used[s2cr & 0xff] = true;
		for (uint32_t ife = 0; ife < 0x10; ife++) {
			uint32_t sid = (ife < 8 ? 0x800 : 0xc00) + 0x20 * (ife & 7);

			if (((stream ^ sid) & ~mask) == 0) {
				say("camera: SMMU match register %u (stream %#x mask %#x, s2cr %#x) covers the IFEs' stream %#x\n", n, stream,
				    mask, s2cr, sid);
				break;
			}
		}
	}
	for (unsigned c = 0; c < contexts; c++) {
		free_contexts += !used[c];
	}
	say("camera: the SMMU: scr0 %#x (a stream nobody matches %s), %u match registers free, %u of %u contexts unused by them\n", scr0,
	    scr0 & (1u << 10) ? "faults" : "passes", free_matches, free_contexts, contexts);
}

static void
show_plls(void)
{
	const unsigned step = IS_SM7435() ? 2 : 6;

	if (!camcc_readable()) {
		say("camera: camcc PLLs: skipped (GCC camera AHB is off)\n");
		return;
	}
	for (unsigned p = 0; p <= step; p += step) {
		vm_offset_t pll = camcc + 0x1000UL * p;

		say("camera: camcc PLL%u: mode %#x, l %#x, cal_l %#x, user_ctl %#x %#x, config_ctl %#x %#x %#x, opmode %#x, status %#x, "
		    "alpha %#x\n", p, rd(pll + 0x00), rd(pll + 0x04), rd(pll + 0x08), rd(pll + 0x0c), rd(pll + 0x10), rd(pll + 0x18),
		    rd(pll + 0x1c), rd(pll + 0x20), rd(pll + 0x38), rd(pll + 0x30), rd(pll + 0x40));
	}
}

static void
look_around(void)
{
	uint32_t cx = 0, mx = 0;

	if (rsc == 0) {
		rsc = ml_io_map(RSC_PHYS, 0x10000);
		smmu = ml_io_map(SMMU_PHYS, 0x1000);
	}
	show_rail("cx.lvl", &cx);
	show_rail("mx.lvl", &mx);
	show_smmu();
	show_plls();
}

/* ---- the camera subsystem (Titan 165): rails, PLL0, clocks ------------------------------------------- */

/*
 * cam=3: the path a picture takes, tried first with the CSID's own test pattern generator, so that
 * nothing outside the SoC is involved: CSID-lite 0 (0xacc8000, "csid-lite165": the register layout
 * of Android's cam_ife_csid_lite17x.h) makes RAW10 frames of a colour bar and sends them down its
 * RDI 0 path to IFE-lite 0 (0xacc4000, "vfe-lite165": cam_vfe_lite16x.h, the bus of
 * cam_vfe_bus_ver2.c), whose write master 0 writes each frame as it comes (Android's RDI frame mode)
 * to memory through the SMMU, as stream 0x800 with the mask 0x4e0 (dt: msm_cam_smmu_ife), into a
 * context of ours. The memory is one physically contiguous piece that the loader hands to the host
 * after the run ("the first generation's xl camera"; components/camera/tools/camraw.py makes pictures of it).
 *
 * What it takes, in Android's order and with Android's numbers (camcc-yupik.c, gcc-yupik.c, the
 * device tree's clock rates at the "svs" level of csid-lite 0, the sensor's csiphy and cpas):
 *   RPMh   CX at SVS (128) for camcc's clocks at 400 MHz, MX at SVS_L1 (192) for PLL0's 1.2 GHz --
 *          asked through DRV 2's second TCS for requests made at once, as camcc's vdd_cx and vdd_mx
 *          votes are, and given back (position 0) at the end: DRV 2 holds no other vote on them
 *          (cam=1 looks: none of its TCSs has a command for either)
 *   GCC    camera_hf_axi, camera_sf_axi (where each is: the SoC file's camera { }, as all the clocks below)
 *   camcc  PLL0 (Lucid, as the SoC file's pll0-config: 1200 MHz on an SM7325), then the RCGs
 *          slow_ahb 80 MHz, camnoc_axi 150, cphy_rx 400, csiNphytimer 300, ife_lite_0_csid 400,
 *          ife_lite_0 400 (all from PLL0's even (600) or odd (400) output) and the branches
 *          cpas_ahb, camnoc_axi, csiphyN, csiNphytimer, ife_lite_0_csid, ife_lite_0_cphy_rx,
 *          ife_lite_0 (the clocks the device tree gives cpas, the csiphy and csid-lite 0; N is the
 *          sensor's CSIPHY: 2 for the macro one and for the test pattern, 1 for the wide one)
 * Everything is taken back in the reverse order at the end, and on any fault.
 */
#define RSC_IRQ_STATUS          (RSC_TCS_BASE + 0x04)
#define RSC_IRQ_CLEAR           (RSC_TCS_BASE + 0x08)
#define TCS_WAIT_FOR_DONE       0x10
#define TCS_ACTIVE_MODE         (1u << 16)
#define TCS_TRIGGER             (1u << 24)
#define MSGID_WRITE_WAITED      (8u | 1u << 8 | 1u << 16)
#define CAMERA_TCS              1                       /* the second TCS for requests made at once (the audio DSP's driver takes the first) */
#define CX_LEVEL                128                     /* SVS */
#define MX_LEVEL                192                     /* SVS_L1 */

/* The position of the first level at or above `level' in RPMh's list for that rail; -1: not there. */
static int
rail_position(const char *name, uint32_t level, uint32_t *address)
{
	uint16_t levels[16];
	unsigned count;

	*address = rpmh_resource(name, levels, 16, &count);
	for (unsigned l = 0; *address != 0 && l < count; l++) {
		if (levels[l] >= level) {
			return (int)l;
		}
	}
	return -1;
}

/*
 * What became of a request to RPMh (rpmh_write()). One that was triggered but not answered may well be in force
 * all the same (as board/ddr.c takes it): what sent it marks it voted, and gives it back as it gives back one
 * that was answered.
 */
enum rpmh_sent {
	RPMH_NOT_SENT,          /* the TCS was busy: nothing was sent */
	RPMH_NO_ANSWER,         /* triggered, but RPMh did not say done within 100 ms */
	RPMH_DONE,              /* RPMh has said done */
};

/* Up to three writes to RPMh's resources through the camera's TCS, waited for. */
static enum rpmh_sent
rpmh_write(unsigned n, const uint32_t *addresses, const uint32_t *values)
{
	vm_offset_t tcs = rsc + RSC_TCS(CAMERA_TCS);
	uint32_t done = 0, all = (1u << n) - 1;

	if (rd(tcs + TCS_STATUS) == 0) {
		say("camera: TCS %u of the sequencer is busy (control %#x): nothing sent\n", CAMERA_TCS, rd(tcs + TCS_CONTROL));
		return RPMH_NOT_SENT;
	}
	wr(rsc + RSC_IRQ_CLEAR, 1u << CAMERA_TCS);
	for (unsigned r = 0; r < n; r++) {
		wr(tcs + TCS_COMMAND(r), MSGID_WRITE_WAITED);
		wr(tcs + TCS_COMMAND(r) + 4, addresses[r]);
		wr(tcs + TCS_COMMAND(r) + 8, values[r]);
	}
	wr(tcs + TCS_WAIT_FOR_DONE, all);
	wr(tcs + TCS_ENABLED, all);
	wr(tcs + TCS_CONTROL, rd(tcs + TCS_CONTROL) & ~TCS_TRIGGER);
	wr(tcs + TCS_CONTROL, rd(tcs + TCS_CONTROL) | TCS_ACTIVE_MODE);
	wr(tcs + TCS_CONTROL, rd(tcs + TCS_CONTROL) | TCS_TRIGGER);
	/* (each command's status: [8] issued, [16] completed -- the TCS's interrupt may not be enabled for this one) */
	for (unsigned waited = 0; waited < 100000 && !done; waited += 50) {
		unsigned completed = 0;

		for (unsigned r = 0; r < n; r++) {
			completed += (rd(tcs + TCS_COMMAND(r) + 12) >> 16) & 1;
		}
		done = (rd(rsc + RSC_IRQ_STATUS) & (1u << CAMERA_TCS)) || completed == n;
		if (!done) {
			spin_us(50);
		}
	}
	say("camera: RPMh's TCS %u: interrupt status %#x (enabled %#x), the commands' status %#x %#x %#x\n", CAMERA_TCS,
	    rd(rsc + RSC_IRQ_STATUS), rd(rsc + RSC_TCS_BASE), rd(tcs + TCS_COMMAND(0) + 12), n > 1 ? rd(tcs + TCS_COMMAND(1) + 12) : 0,
	    n > 2 ? rd(tcs + TCS_COMMAND(2) + 12) : 0);
	wr(rsc + RSC_IRQ_CLEAR, 1u << CAMERA_TCS);
	wr(tcs + TCS_CONTROL, rd(tcs + TCS_CONTROL) & ~(TCS_TRIGGER | TCS_ACTIVE_MODE));
	wr(tcs + TCS_ENABLED, 0);
	return done != 0 ? RPMH_DONE : RPMH_NO_ANSWER;
}

/*
 * CX and MX at the camera's levels, or given back (`on' false). True: RPMh has said done. The vote is marked
 * (rails_voted) once it was sent, answered or not, and the mark goes only when RPMh has said done to its
 * withdrawal: one that was not answered is made again (titan_down(), and at the run's end).
 */
#define CAM_VRM_VOLTAGE         0x0
#define CAM_VRM_ENABLE          0x4
#define CAM_VRM_MODE            0x8
#define CAM_VRM_MODE_HPM        7

extern void hakios_rpmh_lock(void);
extern void hakios_rpmh_unlock(void);

static bool
rpmh_ldo_set(const char *name, bool on, uint32_t mv, uint32_t *base_io)
{
	uint16_t levels[1];
	unsigned count = 0;
	uint32_t base = *base_io, addresses[3], values[3];
	enum rpmh_sent sent;

	if (hakios_board()->rpmh.cmd_db == 0 || hakios_board()->rpmh.rsc == 0) {
		return false;
	}
	if (rsc == 0) {
		rsc = ml_io_map(RSC_PHYS, 0x10000);
	}
	if (on) {
		if (base == 0 && (base = rpmh_resource(name, levels, 1, &count)) == 0) {
			say("camera: RPMh %s: missing from cmd_db\n", name);
			return false;
		}
		*base_io = base;
		addresses[0] = base + CAM_VRM_VOLTAGE; values[0] = mv;
		addresses[1] = base + CAM_VRM_MODE;    values[1] = CAM_VRM_MODE_HPM;
		addresses[2] = base + CAM_VRM_ENABLE;  values[2] = 1;
		if (!leaving) {
			hakios_rpmh_lock();
		}
		sent = rpmh_write(3, addresses, values);
		if (!leaving) {
			hakios_rpmh_unlock();
		}
		say("camera: RPMh %s (%#x) %u mV ON: %s\n", name, base, mv, sent == RPMH_DONE ? "ok" : "failed");
		return sent == RPMH_DONE;
	}
	if (base == 0) {
		return true;
	}
	addresses[0] = base + CAM_VRM_ENABLE; values[0] = 0;
	if (!leaving) {
		hakios_rpmh_lock();
	}
	sent = rpmh_write(1, addresses, values);
	if (!leaving) {
		hakios_rpmh_unlock();
	}
	say("camera: RPMh %s (%#x) OFF: %s\n", name, base, sent == RPMH_DONE ? "ok" : "failed");
	return sent == RPMH_DONE;
}

static uint32_t sm7435_phy_ldo5_base, sm7435_phy_ldo16_base;
static bool sm7435_phy_rails_on;

static bool
rails(bool on)
{
	uint32_t addresses[2], values[2];
	int cx, mx;
	enum rpmh_sent sent;
	bool done;

	if (on && rails_voted) {
		return true;
	}
	if (rsc == 0 && hakios_board()->rpmh.rsc != 0) {
		rsc = ml_io_map(RSC_PHYS, 0x10000);
	}
	cx = rail_position("cx.lvl", CX_LEVEL, &addresses[0]);
	mx = rail_position("mx.lvl", MX_LEVEL, &addresses[1]);
	if (cx < 0 || mx < 0) {
		say("camera: RPMh has no position for CX %u or MX %u\n", CX_LEVEL, MX_LEVEL);
		return false;
	}
	values[0] = on ? (uint32_t)cx : 0;
	values[1] = on ? (uint32_t)mx : 0;
	if (!leaving) {
		hakios_rpmh_lock();
	}
	sent = rpmh_write(2, addresses, values);
	if (!leaving) {
		hakios_rpmh_unlock();
	}
	done = sent == RPMH_DONE;
	if (on && sent != RPMH_NOT_SENT) {
		rails_voted = true;
	} else if (!on && done) {
		rails_voted = false;
	}
	say("camera: RPMh %s CX (%#x) position %u and MX (%#x) position %u%s\n", done ? "took" : sent == RPMH_NOT_SENT ? "WAS NOT ASKED FOR" :
	    "DID NOT SAY IT TOOK", addresses[0], values[0], addresses[1], values[1], on ? "" : rails_voted ? " (given back: to be asked again)" :
	    " (given back)");
	if (IS_SM7435()) {
		if (on && done && !sm7435_phy_rails_on) {
			(void)rpmh_ldo_set("ldob5", true, 880, &sm7435_phy_ldo5_base);
			(void)rpmh_ldo_set("ldob16", true, 1200, &sm7435_phy_ldo16_base);
			sm7435_phy_rails_on = true;
		} else if (!on && sm7435_phy_rails_on) {
			(void)rpmh_ldo_set("ldob16", false, 0, &sm7435_phy_ldo16_base);
			(void)rpmh_ldo_set("ldob5", false, 0, &sm7435_phy_ldo5_base);
			sm7435_phy_rails_on = false;
		}
	}
	return done;
}

/* camcc's PLL0 (Lucid; where it is: the SoC file's camera { } pll0): the registers of clk-alpha-pll.c's Lucid layout */
#define PLL0                    (CAMERA.pll0)
#define PLL_MODE                0x00            /* [0] outputs, [2] out of reset, [23] update bypass, [31] locked */
#define PLL_L_VAL               0x04
#define PLL_CAL_L_VAL           0x08
#define PLL_USER_CTL            0x0c            /* [2:0] the outputs: main, even, odd */
#define PLL_USER_CTL_U          0x10
#define PLL_USER_CTL_U1         0x14
#define PLL_CONFIG_CTL          0x18
#define PLL_CONFIG_CTL_U        0x1c
#define PLL_CONFIG_CTL_U1       0x20
#define PLL_OPMODE              0x38            /* 0 standby, 1 run */
#define PLL_ALPHA_VAL           0x40

static bool pll_on;

/* PLL0's rate: L and the fraction alpha / 2^16 times the crystal (pll0-config's first and third values) */
static uint32_t
pll0_khz(void)
{
	return CAMERA.pll0_config[0] * XO_KHZ + (uint32_t)(((uint64_t)CAMERA.pll0_config[2] * XO_KHZ) >> 16);
}

/*
 * ... and of its even and odd outputs, divided as USER_CTL's [11:8] and [15:12] say (clk-alpha-pll.c's Lucid
 * post-dividers: the even one's field is the divider less one, the odd one's the divider itself; 2 and 3 on
 * an SM7325)
 */
static uint32_t
pll0_output_khz(bool odd)
{
	if (IS_SM7435()) {
		/* SM7435 cam_cc_pll0 (Lucid Evo): 1200 MHz VCO, out_even = 600 MHz (src=6 for all 6 RCGs) */
		return pll0_khz() / 2;
	}
	uint32_t field = (CAMERA.pll0_config[6] >> (odd ? 12 : 8)) & 0xf;

	return pll0_khz() / (odd ? (field ? field : 1) : field + 1);
}

static bool
camcc_any(uint32_t offset, uint32_t value, uint32_t check)
{
	wr(camcc + offset, value);
	if ((rd(camcc + offset) & check) != (value & check)) {
		say("camera: camcc %#x <- %#x, but it reads %#x\n", offset, value, rd(camcc + offset));
		give_up("a camcc register that did not read back");
		return false;
	}
	return true;
}

static bool
pll0_up(void)
{
	/* the SoC file's camera { } pll0-config, in this order (camcc-CODENAME.c's cam_cc_pll0_config) */
	static const uint32_t config[] = { PLL_L_VAL, PLL_CAL_L_VAL, PLL_ALPHA_VAL, PLL_CONFIG_CTL, PLL_CONFIG_CTL_U,
	                                   PLL_CONFIG_CTL_U1, PLL_USER_CTL, PLL_USER_CTL_U, PLL_USER_CTL_U1 };

	_Static_assert(sizeof(config) / sizeof(config[0]) == sizeof(CAMERA.pll0_config) / sizeof(CAMERA.pll0_config[0]),
	    "a value each");

	if (rd(camcc + PLL0 + PLL_MODE) & 1) {
		give_up("camcc's PLL0 is running already (somebody else's)");
		return false;
	}
	if (IS_SM7435()) {
		/* Lucid Evo PLL layout (verified against adreno.c garnet_lucid_evo_pll_configure_and_enable):
		 * 0x00 MODE, 0x04 OPMODE, 0x10 L|(CAL_L<<16), 0x14 ALPHA, 0x18 USER_CTL, 0x1c USER_CTL_U,
		 * 0x20 CONFIG_CTL, 0x24 CONFIG_CTL_U, 0x28 CONFIG_CTL_U1 */
		wr(camcc + PLL0 + 0x10, CAMERA.pll0_config[0] | (CAMERA.pll0_config[1] << 16));
		wr(camcc + PLL0 + 0x14, CAMERA.pll0_config[2]);
		wr(camcc + PLL0 + 0x20, CAMERA.pll0_config[3]);
		wr(camcc + PLL0 + 0x24, CAMERA.pll0_config[4]);
		wr(camcc + PLL0 + 0x28, CAMERA.pll0_config[5]);
		wr(camcc + PLL0 + 0x18, CAMERA.pll0_config[6]);
		wr(camcc + PLL0 + 0x1c, CAMERA.pll0_config[7]);
		pll_on = true;
		wr(camcc + PLL0 + 0x00, rd(camcc + PLL0 + 0x00) & ~1u);
		wr(camcc + PLL0 + 0x04, 0);
		wr(camcc + PLL0 + 0x00, rd(camcc + PLL0 + 0x00) | 4u);
		wr(camcc + PLL0 + 0x04, 1);
		if (!wait_bits(PLL0 + 0x00, 1u << 31, 1u << 31, 20000)) {
			say("camera: camcc's Lucid Evo PLL0 does not lock (mode %#x, opmode %#x)\n",
			    rd(camcc + PLL0 + 0x00), rd(camcc + PLL0 + 0x04));
			give_up("a PLL that does not lock");
			return false;
		}
		wr(camcc + PLL0 + 0x18, rd(camcc + PLL0 + 0x18) | 7u);
		wr(camcc + PLL0 + 0x00, rd(camcc + PLL0 + 0x00) | 1u);
		say("camera: camcc's Lucid Evo PLL0 locked at %u MHz (mode %#x, user_ctl %#x)\n",
		    pll0_khz() / 1000, rd(camcc + PLL0 + 0x00), rd(camcc + PLL0 + 0x18));
		return true;
	}
	for (unsigned i = 0; i < sizeof(config) / sizeof(config[0]); i++) {
		if (!camcc_any(PLL0 + config[i], CAMERA.pll0_config[i], ~0u)) {
			return false;
		}
	}
	pll_on = true;
	/* clk_lucid_pll_configure(): update bypass, outputs off, standby, out of reset */
	if (!camcc_any(PLL0 + PLL_MODE, rd(camcc + PLL0 + PLL_MODE) | 1u << 23, 1u << 23) ||
	    !camcc_any(PLL0 + PLL_MODE, rd(camcc + PLL0 + PLL_MODE) & ~1u, 1) || !camcc_any(PLL0 + PLL_OPMODE, 0, 1) ||
	    !camcc_any(PLL0 + PLL_MODE, rd(camcc + PLL0 + PLL_MODE) | 1u << 2, 1u << 2)) {
		return false;
	}
	/* alpha_pll_lucid_enable(): run, locked, the outputs on */
	if (!camcc_any(PLL0 + PLL_OPMODE, 1, 1)) {
		return false;
	}
	if (!wait_bits(PLL0 + PLL_MODE, 1u << 31, 1u << 31, 1000)) {
		say("camera: camcc's PLL0 does not lock (mode %#x)\n", rd(camcc + PLL0 + PLL_MODE));
		give_up("a PLL that does not lock");
		return false;
	}
	if (!camcc_any(PLL0 + PLL_USER_CTL, rd(camcc + PLL0 + PLL_USER_CTL) | 7, 7) ||
	    !camcc_any(PLL0 + PLL_MODE, rd(camcc + PLL0 + PLL_MODE) | 1, 1)) {
		return false;
	}
	say("camera: camcc's PLL0 locked at %u MHz (mode %#x, user_ctl %#x)\n", pll0_khz() / 1000, rd(camcc + PLL0 + PLL_MODE),
	    rd(camcc + PLL0 + PLL_USER_CTL));
	return true;
}

static void
pll0_down(void)
{
	if (!pll_on || !camcc_clocked()) {
		pll_on = false;
		return;
	}
	if (IS_SM7435()) {
		wr(camcc + PLL0 + 0x00, rd(camcc + PLL0 + 0x00) & ~1u);
		wr(camcc + PLL0 + 0x18, rd(camcc + PLL0 + 0x18) & ~7u);
		wr(camcc + PLL0 + 0x04, 0);
		wr(camcc + PLL0 + 0x00, rd(camcc + PLL0 + 0x00) & ~(1u << 2));
	} else {
		/* alpha_pll_lucid_disable(), then back into reset as it was found */
		wr(camcc + PLL0 + PLL_MODE, rd(camcc + PLL0 + PLL_MODE) & ~1u);
		wr(camcc + PLL0 + PLL_USER_CTL, rd(camcc + PLL0 + PLL_USER_CTL) & ~7u);
		wr(camcc + PLL0 + PLL_OPMODE, 0);
		wr(camcc + PLL0 + PLL_MODE, rd(camcc + PLL0 + PLL_MODE) & ~(1u << 2));
	}
	pll_on = false;
	say("camera: camcc's PLL0 off (mode %#x)\n", rd(camcc + PLL0 + PLL_MODE));
}

/*
 * An RCG set (source, divider field 2n - 1, no M/N) and updated; then branches on. The rates are the
 * device tree's at the "svs" level; the source is one of PLL0's outputs (camera { } pll0-even-source,
 * pll0-odd-source) and the divider what makes the rate of it, in halves.
 */
struct rcg {
	const char *    name;
	uint32_t        khz;
	bool            odd;            /* from PLL0's odd output, not its even one */
	uint32_t        cmd, source, divider;
	uint32_t        found_cfg;
	bool            set;
};
static struct rcg rcgs[] = {                    /* (where each is: the SoC file's camera { }, in clocks_up()) */
	{ .name = "slow_ahb", .khz = 80000, .odd = false },            /* (an SM7325's PLL0 even, 600 MHz, / 7.5) */
	{ .name = "camnoc_axi", .khz = 150000, .odd = false },         /* / 4 */
	{ .name = "cphy_rx", .khz = 400000, .odd = false },            /* / 1.5 */
	{ .name = "csiNphytimer", .khz = 300000, .odd = false },       /* / 2 (the sensor's CSIPHY's) */
	{ .name = "ife_lite_0_csid", .khz = 400000, .odd = false },    /* / 1.5 */
	{ .name = "ife_lite_0", .khz = 400000, .odd = true },          /* (PLL0 odd, 400 MHz, / 1) */
};

/* each RCG's source and divider, of PLL0's outputs; false (and said which) when a rate is not to be had */
static bool
rcg_plan(void)
{
	for (unsigned i = 0; i < sizeof(rcgs) / sizeof(rcgs[0]); i++) {
		struct rcg *r = &rcgs[i];
		uint32_t parent = pll0_output_khz(r->odd), halves = 2 * parent / r->khz;

		r->source = r->odd ? CAMERA.pll0_odd_source : CAMERA.pll0_even_source;
		if (halves < 2 || halves > 32 || halves * r->khz != 2 * parent) {
			say("camera: %s at %u kHz is no whole number of halves of PLL0's %s output (%u kHz)\n", r->name, r->khz,
			    r->odd ? "odd" : "even", parent);
			return false;
		}
		r->divider = halves - 1;
	}
	return true;
}

struct branch {
	const char *    name;
	bool            gcc;
	uint32_t        cbcr;
	bool            set;
};
static bool sm7435_extra_set[5];

static struct branch branches[] = {            /* (the same) */
	{ .name = "gcc camera_hf_axi", .gcc = true }, { .name = "gcc camera_sf_axi", .gcc = true },
	{ .name = "cpas_ahb" }, { .name = "camnoc_axi" }, { .name = "csiphyN" }, { .name = "csiNphytimer" },
	{ .name = "ife_lite_0_csid" }, { .name = "ife_lite_0_cphy_rx" }, { .name = "ife_lite_0" },
};

static bool
clocks_up(void)
{
	const uint32_t rcg_at[] = { CAMERA.slow_ahb_rcg, CAMERA.camnoc_axi_rcg, CAMERA.cphy_rx_rcg, hw->timer_cmd,
	                            CAMERA.ife_csid_rcg, CAMERA.ife_rcg };
	const uint32_t branch_at[] = { CAMERA.gcc_hf_axi_branch, CAMERA.gcc_sf_axi_branch, CAMERA.cpas_ahb_branch,
	                               CAMERA.camnoc_axi_branch, hw->phy_cbcr, hw->timer_cbcr, CAMERA.ife_csid_branch,
	                               CAMERA.ife_cphy_rx_branch, CAMERA.ife_branch };

	_Static_assert(sizeof(rcg_at) / sizeof(rcg_at[0]) == sizeof(rcgs) / sizeof(rcgs[0]), "an RCG's place each");
	_Static_assert(sizeof(branch_at) / sizeof(branch_at[0]) == sizeof(branches) / sizeof(branches[0]), "a branch's each");
	if (!rcg_plan()) {
		give_up("a clock the PLL cannot make");
		return false;
	}
	for (unsigned i = 0; i < sizeof(rcgs) / sizeof(rcgs[0]); i++) {
		rcgs[i].cmd = rcg_at[i];
	}
	for (unsigned i = 0; i < sizeof(branches) / sizeof(branches[0]); i++) {
		branches[i].cbcr = branch_at[i];
	}
	for (unsigned i = 0; i < sizeof(rcgs) / sizeof(rcgs[0]); i++) {
		struct rcg *r = &rcgs[i];
		uint32_t cfg = r->cmd + 4;

		r->found_cfg = rd(camcc + cfg);
		if (!camcc_any(cfg, (r->found_cfg & ~0x371fu) | r->source << 8 | r->divider, 0x371f)) {
			return false;
		}
		r->set = true;
		wr(camcc + r->cmd, rd(camcc + r->cmd) | CMD_UPDATE);
		if (!wait_bits(r->cmd, CMD_UPDATE, 0, 500)) {
			say("camera: the RCG %s (%u kHz) does not take its configuration (cmd %#x)\n", r->name, r->khz, rd(camcc + r->cmd));
			give_up("an RCG that does not update");
			return false;
		}
	}
	for (unsigned i = 0; i < sizeof(branches) / sizeof(branches[0]); i++) {
		struct branch *b = &branches[i];
		vm_offset_t base = b->gcc ? gcc : camcc;

		if (rd(base + b->cbcr) & 1) {
			continue;               /* (on already: left on at the end too) */
		}
		wr(base + b->cbcr, rd(base + b->cbcr) | 1);
		if (!(rd(base + b->cbcr) & 1)) {
			say("camera: the branch %s does not take its enable (%#x)\n", b->name, rd(base + b->cbcr));
			give_up("a clock that does not read back");
			return false;
		}
		b->set = true;
		for (unsigned waited = 0; rd(base + b->cbcr) & CBCR_OFF; waited += 10) {
			if (waited > 500) {
				say("camera: the branch %s does not come on (%#x)\n", b->name, rd(base + b->cbcr));
				give_up("a clock that does not come on");
				return false;
			}
			spin_us(10);
		}
	}
	if (IS_SM7435()) {
		static const struct { const char *name; uint32_t cbcr; } extra[] = {
			{ "soc_ahb", 0x14018 }, { "core_ahb", 0x1401c }, { "camnoc_axi_hf", 0x1300c },
			{ "camnoc_axi_sf", 0x13004 }, { "tfe_0_ahb", 0x0c070 },
		};
		for (unsigned i = 0; i < sizeof(extra) / sizeof(extra[0]); i++) {
			if (rd(camcc + extra[i].cbcr) & 1u) {
				continue;
			}
			wr(camcc + extra[i].cbcr, rd(camcc + extra[i].cbcr) | 1u);
			sm7435_extra_set[i] = true;
			for (unsigned waited = 0; rd(camcc + extra[i].cbcr) & CBCR_OFF; waited += 10) {
				if (waited > 500) {
					say("camera: SM7435 branch %s (%#x) does not come on (%#x)\n",
					    extra[i].name, extra[i].cbcr, rd(camcc + extra[i].cbcr));
					give_up("a clock that does not come on");
					return false;
				}
				spin_us(10);
			}
		}
	}
	say("camera: the camera's clocks on (%u RCGs, %u branches)\n", (unsigned)(sizeof(rcgs) / sizeof(rcgs[0])),
	    (unsigned)(sizeof(branches) / sizeof(branches[0])));
	return true;
}

static void
clocks_down(void)
{
	if (IS_SM7435() && camcc_clocked()) {
		static const uint32_t extra_off[] = { 0x14018, 0x1401c, 0x1300c, 0x13004, 0x0c070 };
		for (int i = (int)(sizeof(extra_off) / sizeof(extra_off[0])) - 1; i >= 0; i--) {
			if (sm7435_extra_set[i]) {
				wr(camcc + extra_off[i], rd(camcc + extra_off[i]) & ~1u);
				sm7435_extra_set[i] = false;
			}
		}
	}
	for (int i = (int)(sizeof(branches) / sizeof(branches[0])) - 1; i >= 0; i--) {
		struct branch *b = &branches[i];
		vm_offset_t base = b->gcc ? gcc : camcc;

		if (b->set) {
			if (b->gcc ? gcc != 0 : camcc_clocked()) {
				wr(base + b->cbcr, rd(base + b->cbcr) & ~1u);
			}
			b->set = false;
		}
	}
	for (int i = (int)(sizeof(rcgs) / sizeof(rcgs[0])) - 1; i >= 0; i--) {
		struct rcg *r = &rcgs[i];

		if (r->set) {
			if (camcc_clocked()) {
				wr(camcc + r->cmd + 4, r->found_cfg);
				wr(camcc + r->cmd, rd(camcc + r->cmd) | CMD_UPDATE);
				(void)wait_bits(r->cmd, CMD_UPDATE, 0, 500);
			}
			r->set = false;
		}
	}
	say("camera: the camera's clocks off\n");
}

/* ---- the frames' memory, and the SMMU ---------------------------------------------------------------- */

#define FRAME_ADDRESSES         0x40000000ull           /* the IFE's addresses for it (in dt's iova pool 0x100000-0xfff00000) */
#define CAM_HEADER_BYTES        4096
#define CAM_FRAMES              2
#define SMMU_SCTLR_ON           (1u << 0 | 1u << 1 | 1u << 2 | 1u << 5 | 1u << 8 | 1u << 12)
#define CAM_PTE                 (3ull | 1ull << 6 | 2ull << 8 | 1ull << 10 | 1ull << 11)       /* as board/sound.c's */

/* What the loader hands to the host (components/camera/tools/camraw.py reads it). */
struct cam_header {
	char            magic[8];       /* "RWCAM001" */
	uint32_t        width, height;  /* pixels */
	uint32_t        stride;         /* bytes from one line to the next */
	uint32_t        format;         /* 1: MIPI RAW10, packed (four pixels in five bytes) */
	uint32_t        bayer;          /* 0 RGGB, 1 GRBG, 2 GBRG, 3 BGGR */
	uint32_t        frames;         /* how many were written whole */
	uint32_t        frame_bytes;    /* each, from CAM_HEADER_BYTES on */
	uint32_t        source;         /* 0: the CSID's test pattern, 1: the sensor */
	char            sensor[16];
	uint32_t        last;           /* which of the frames' places holds the last one written */
};

extern uint64_t loader_recording[3];
extern lck_mtx_t hakios_smmu_lock;

static vm_offset_t frames, smmu_second, smmu_context, page_tables;
static vm_offset_t keep;                /* memory in one piece, taken at boot (hakios_camera_init()) */
static uint64_t keep_bytes;
static uint64_t frames_bytes;
static uint32_t smmu_match = ~0u, smmu_context_n, smmu_old_smr, smmu_old_s2cr, smmu_pages_size, smmu_pages;
static bool smmu_on;
/*
 * The match register found free was written (smmu_up()): only then is it ours to put back. One found and not
 * taken -- no context left, no memory for the tables -- may be another driver's by the time the session ends
 * (the SMMU's lock is let go in between), and "putting it back" wrote the free register's old value over that
 * driver's stream.
 */
static bool smmu_match_taken;

static bool
frames_alloc(uint32_t width, uint32_t height, uint32_t stride, uint32_t source)
{
	struct cam_header *h;
	uint32_t frame_bytes = stride * height;

	frames_bytes = round_page(CAM_HEADER_BYTES + (uint64_t)CAM_FRAMES * frame_bytes);
	if (keep != 0 && keep_bytes >= frames_bytes) {
		frames = keep;                  /* (the piece taken at boot: hakios_camera_init()) */
		bzero((void *)frames, CAM_HEADER_BYTES);
	} else if (kmem_alloc_contig(kernel_map, &frames, frames_bytes, PAGE_MASK, 0, 0, KMA_KOBJECT | KMA_ZERO | KMA_DATA,
	    VM_KERN_MEMORY_IOKIT) != KERN_SUCCESS) {
		say("camera: no memory for %u frames (%llu KB)\n", CAM_FRAMES, frames_bytes >> 10);
		return false;
	}
	h = (struct cam_header *)frames;
	memcpy(h->magic, "RWCAM001", 8);
	h->width = width;
	h->height = height;
	h->stride = stride;
	h->format = 1;
	h->bayer = 0;                   /* (RGGB: the CSID's test pattern; a sensor's picture: capture_sensor()) */
	h->frame_bytes = frame_bytes;
	h->source = source;
	strlcpy(h->sensor, !source ? "CSID TPG" : hw->chip, sizeof(h->sensor));
	/* (what the processor wrote out of its caches; the IFE writes past them) */
	hakios_cache_flush(frames, frames + frames_bytes);
	loader_recording[0] = kvtophys(frames);
	loader_recording[1] = frames_bytes;
	loader_recording[2] = (uint64_t)frames;
	say("camera: %llu KB of memory for %u frames at %#llx, handed to the loader for the host\n", frames_bytes >> 10, CAM_FRAMES,
	    loader_recording[0]);
	return true;
}

static bool
smmu_find(void)
{
	bool used[256] = { false };
	uint32_t idr0 = rd(smmu + SMMU_IDR0), idr1 = rd(smmu + SMMU_IDR1);

	smmu_pages_size = idr1 >> 31 ? 0x10000 : 0x1000;
	smmu_pages = 2u << (idr1 >> 28 & 7);
	if (2 * smmu_pages * smmu_pages_size != 0x100000) {
		say("camera: the SMMU's layout is not the one known here\n");
		return false;
	}
	for (uint32_t n = 0; n < (idr0 & 0xff) && SMMU_SMR(n) < 0xc00; n++) {
		uint32_t smr = rd(smmu + SMMU_SMR(n)), s2cr = rd(smmu + SMMU_S2CR(n));

		if (smr >> 31) {
			used[s2cr & 0xff] = true;
			if ((((smr & 0x7fff) ^ IFE_STREAM) & ~((smr >> 16 & 0x7fff) | IFE_STREAM_MASK)) == 0) {
				say("camera: SMMU match register %u (%#x) is somebody's for the IFEs' streams: left alone\n", n, smr);
				return false;
			}
		} else if (smmu_match == ~0u) {
			smmu_match = n;
			smmu_old_smr = smr;
			smmu_old_s2cr = s2cr;
		}
	}
	for (smmu_context_n = 0; smmu_context_n < (idr1 & 0xff) && used[smmu_context_n]; smmu_context_n++) {
	}
	if (smmu_match == ~0u || smmu_context_n >= (idr1 & 0xff)) {
		say("camera: the SMMU has no match register or context left\n");
		return false;
	}
	/* (mapped once a context number: a session after every second of idleness mapped them anew, and nothing unmapped them) */
	{
		static uint32_t mapped_context = ~0u;
		static vm_offset_t second_page, context_page;

		if (second_page == 0) {
			second_page = ml_io_map(SMMU_PHYS + smmu_pages_size, 0x1000);
		}
		if (mapped_context != smmu_context_n || context_page == 0) {
			context_page = ml_io_map(SMMU_PHYS + (uint64_t)(smmu_pages + smmu_context_n) * smmu_pages_size, 0x1000);
			mapped_context = smmu_context_n;
		}
		smmu_second = second_page;
		smmu_context = context_page;
	}
	if (rd(smmu_context + SMMU_CB_SCTLR) & 1) {
		say("camera: SMMU context %u is switched on although no stream uses it: somebody's\n", smmu_context_n);
		return false;
	}
	return true;
}

static bool
smmu_put(vm_offset_t base, uint32_t offset, uint32_t value, uint32_t check)
{
	wr(base + offset, value);
	if ((rd(base + offset) & check) != (value & check)) {
		say("camera: SMMU %#x <- %#x, but it reads %#x\n", offset, value, rd(base + offset));
		give_up("an SMMU register that did not read back");
		return false;
	}
	return true;
}

/* The frames' memory behind FRAME_ADDRESSES for the IFEs' streams, through a free context with tables of ours. */
static bool
smmu_up(void)
{
	uint64_t *root, *second, table_root;
	uint32_t thirds = (uint32_t)((frames_bytes + 0x1fffff) >> 21), pages = (uint32_t)(frames_bytes >> 12);

	lck_mtx_lock(&hakios_smmu_lock);
	if (!smmu_find()) {
		lck_mtx_unlock(&hakios_smmu_lock);
		give_up("no place in the SMMU");
		return false;
	}
	if (kmem_alloc(kernel_map, &page_tables, (2 + thirds) * 4096, KMA_KOBJECT | KMA_ZERO | KMA_DATA, VM_KERN_MEMORY_IOKIT) !=
	    KERN_SUCCESS) {
		lck_mtx_unlock(&hakios_smmu_lock);
		give_up("no memory for page tables");
		return false;
	}
	root = (uint64_t *)page_tables;
	second = (uint64_t *)(page_tables + 4096);
	root[FRAME_ADDRESSES >> 30 & 0x1ff] = kvtophys((vm_offset_t)second) | 3;
	for (uint32_t t = 0; t < thirds; t++) {
		uint64_t *third = (uint64_t *)(page_tables + (2 + t) * 4096);

		second[(FRAME_ADDRESSES >> 21 & 0x1ff) + t] = kvtophys((vm_offset_t)third) | 3;
		for (uint32_t p = 0; p < 512 && t * 512 + p < pages; p++) {
			third[p] = kvtophys(frames + 4096ull * (t * 512 + p)) | CAM_PTE;
		}
	}
	hakios_cache_flush(page_tables, page_tables + (2 + thirds) * 4096);
	table_root = kvtophys(page_tables) | (uint64_t)smmu_context_n << 48;
	say("camera: SMMU: context %u gets our tables for %llu KB at %#llx; match register %u sends streams %#x/%#x through it\n",
	    smmu_context_n, frames_bytes >> 10, FRAME_ADDRESSES, smmu_match, IFE_STREAM, IFE_STREAM_MASK);
	if (!smmu_put(smmu_context, SMMU_CB_SCTLR, 0, ~0u) || !smmu_put(smmu_second, SMMU_CBA2R(smmu_context_n), 1, 1) ||
	    !smmu_put(smmu_second, SMMU_CBAR(smmu_context_n), SMMU_CBAR_STAGE_1, 0x30000) ||
	    !smmu_put(smmu_context, SMMU_CB_TCR2, SMMU_TCR2, 0) || !smmu_put(smmu_context, SMMU_CB_TCR, SMMU_TCR_39_BITS, ~0u) ||
	    !smmu_put(smmu_context, SMMU_CB_TTBR0, (uint32_t)table_root, ~0u) ||
	    !smmu_put(smmu_context, SMMU_CB_TTBR0 + 4, (uint32_t)(table_root >> 32), ~0u) ||
	    !smmu_put(smmu_context, SMMU_CB_TTBR1, 0, ~0u) || !smmu_put(smmu_context, SMMU_CB_TTBR1 + 4, 0, ~0u) ||
	    !smmu_put(smmu_context, SMMU_CB_MAIR0, SMMU_MAIR0, ~0u) || !smmu_put(smmu_context, SMMU_CB_MAIR1, 0, ~0u)) {
		lck_mtx_unlock(&hakios_smmu_lock);
		return false;
	}
	wr(smmu_context + SMMU_CB_FSR, SMMU_FSR_ALL);
	wr(smmu_context + SMMU_CB_TLBIASID, smmu_context_n);
	wr(smmu_context + SMMU_CB_TLBSYNC, 1);
	for (unsigned waited = 0; rd(smmu_context + SMMU_CB_TLBSTATUS) & 1; waited++) {
		if (waited > 1000) {
			lck_mtx_unlock(&hakios_smmu_lock);
			give_up("the SMMU does not finish forgetting");
			return false;
		}
		spin_us(10);
	}
	if (!smmu_put(smmu_context, SMMU_CB_SCTLR, SMMU_SCTLR_ON, 1)) {
		lck_mtx_unlock(&hakios_smmu_lock);
		return false;
	}
	smmu_on = true;
	smmu_match_taken = true;
	if (!smmu_put(smmu, SMMU_S2CR(smmu_match), smmu_context_n, 0x300ff) ||
	    !smmu_put(smmu, SMMU_SMR(smmu_match), 1u << 31 | (uint32_t)IFE_STREAM_MASK << 16 | IFE_STREAM, ~0u)) {
		lck_mtx_unlock(&hakios_smmu_lock);
		return false;
	}
	lck_mtx_unlock(&hakios_smmu_lock);
	return true;
}

static void
smmu_faults(void)
{
	uint32_t status, global;

	if (!smmu_on) {
		return;
	}
	status = rd(smmu_context + SMMU_CB_FSR);
	global = rd(smmu + SMMU_SGFSR);
	if ((status & SMMU_FSR_ALL) == 0 && global == 0) {
		say("camera: the SMMU has refused the IFE nothing (context %u)\n", smmu_context_n);
		return;
	}
	say("camera: THE SMMU HAS REFUSED A REQUEST: context %u status %#x, address %#llx, syndrome %#x; global status %#x, stream %#x\n",
	    smmu_context_n, status, (uint64_t)rd(smmu_context + SMMU_CB_FAR + 4) << 32 | rd(smmu_context + SMMU_CB_FAR),
	    rd(smmu_context + SMMU_CB_FSYNR0), global, rd(smmu + SMMU_SGFSYNR1));
}

static void
smmu_down(void)
{
	if (!smmu_on && !smmu_match_taken) {
		smmu_match = ~0u;       /* (found, not taken: not ours to put back) */
		return;
	}
	smmu_faults();
	if (!leaving) {
		lck_mtx_lock(&hakios_smmu_lock);
	}
	if (smmu_match_taken) {
		wr(smmu + SMMU_SMR(smmu_match), smmu_old_smr);
		wr(smmu + SMMU_S2CR(smmu_match), smmu_old_s2cr);
	}
	if (smmu_on) {
		wr(smmu_context + SMMU_CB_SCTLR, 0);
		wr(smmu_context + SMMU_CB_TLBIASID, smmu_context_n);
		wr(smmu_context + SMMU_CB_TLBSYNC, 1);
	}
	if (!leaving) {
		lck_mtx_unlock(&hakios_smmu_lock);
	}
	smmu_on = false;
	smmu_match_taken = false;
	smmu_match = ~0u;
	say("camera: the SMMU's match register and context put back as they were found\n");
}

/* ---- CSID-lite 0 and IFE-lite 0 ----------------------------------------------------------------------- */

#define CSID_PHYS               (hakios_board()->camera.csid)   /* the SoC file's camera { } */
#define IFE_PHYS                (hakios_board()->camera.ife)
#define CSIPHY_PHYS(n)          (hakios_board()->camera.csiphy + 0x2000UL * (n))

#define CSID_HW_VERSION         0x000
#define CSID_RST_STROBES        0x010
#define CSID_CSI2_RX_IRQ_STATUS 0x020
#define CSID_CSI2_RX_IRQ_MASK   0x024
#define CSID_CSI2_RX_IRQ_CLEAR  0x028
#define CSID_RDI0_IRQ_STATUS    0x030
#define CSID_RDI0_IRQ_MASK      0x034
#define CSID_RDI0_IRQ_CLEAR     0x038
#define CSID_TOP_IRQ_STATUS     0x070
#define CSID_TOP_IRQ_MASK       0x074
#define CSID_TOP_IRQ_CLEAR      0x078
#define CSID_IRQ_CMD            0x080
#define CSID_CSI2_RX_CFG0       0x100
#define CSID_CSI2_RX_CFG1       0x104
#define CSID_CSI2_RX_PKTS       0x160
#define CSID_CSI2_RX_ECC        0x164
#define CSID_CSI2_RX_CRC        0x168
#define CSID_RDI0_CFG0          0x200
#define CSID_RDI0_CFG1          0x204
#define CSID_RDI0_CTRL          0x208
#define CSID_RDI0_FRM_DROP_PATTERN 0x20c
#define CSID_RDI0_FRM_DROP_PERIOD  0x210
#define CSID_RDI0_IRQ_SUB_PATTERN  0x214
#define CSID_RDI0_IRQ_SUB_PERIOD   0x218
#define CSID_RDI0_PIX_DROP_PATTERN 0x224
#define CSID_RDI0_PIX_DROP_PERIOD  0x228
#define CSID_RDI0_LINE_DROP_PATTERN 0x22c
#define CSID_RDI0_LINE_DROP_PERIOD  0x230
#define CSID_RDI0_STATUS        0x250
#define CSID_RDI0_BYTES_PING    0x2e0
#define CSID_RDI0_BYTES_PONG    0x2e4
#define CSID_TPG_CTRL           0x600
#define CSID_TPG_VC_CFG0        0x604
#define CSID_TPG_VC_CFG1        0x608
#define CSID_TPG_LFSR_SEED      0x60c
#define CSID_TPG_DT0_CFG0       0x610
#define CSID_TPG_DT0_CFG1       0x614
#define CSID_TPG_DT0_CFG2       0x618
#define CSID_TPG_COLOR_BARS_CFG 0x640
#define CSID_TPG_COMMON_GEN_CFG 0x648
#define TPG_VC                  0xa
#define RAW10_DT                0x2b
/*
 * A line's bytes as the write master lays them out: RAW10 (four pixels in five bytes), the line
 * rounded up to 16 bytes, the bus's width (a 4000-pixel line takes 5008, not 5000).
 */
#define RAW10_STRIDE(width)     (((width) * 10 / 8 + 15) & ~15u)

#define IFE_HW_VERSION          0x0000
#define IFE_GLOBAL_RESET        0x0018
#define IFE_IRQ_MASK0           0x005c
#define IFE_IRQ_MASK1           0x0060
#define IFE_IRQ_CLEAR0          0x0064
#define IFE_IRQ_CLEAR1          0x0068
#define IFE_IRQ_STATUS0         0x006c
#define IFE_IRQ_STATUS1         0x0070
#define IFE_IRQ_GLOBAL_CLEAR    0x0058
#define IFE_VIOLATION_STATUS    0x007c
#define IFE_REG_UPDATE          0x04ac
#define BUS_HW_VERSION          0x2000
#define BUS_CGC_OVD             0x200c
#define BUS_IRQ_MASK1           0x2048
#define BUS_IRQ_CLEAR0          0x2050
#define BUS_IRQ_CLEAR1          0x2054
#define BUS_IRQ_CLEAR2          0x2058
#define BUS_IRQ_STATUS0         0x205c
#define BUS_IRQ_STATUS1         0x2060
#define BUS_IRQ_STATUS2         0x2064
#define BUS_IRQ_GLOBAL_CLEAR    0x2068
#define BUS_COMP_ERROR          0x206c
#define BUS_ADDR_SYNC_FRAME_HDR 0x2080
#define BUS_ADDR_SYNC_NO_SYNC   0x2084
#define BUS_TEST_CTRL           0x211c
#define WM0_STATUS0             0x2200
#define WM0_STATUS1             0x2204
#define WM0_CFG                 0x2208
#define WM0_IMAGE_ADDR          0x2214
#define WM0_IMAGE_ADDR_OFFSET   0x2218
#define WM0_WIDTH               0x221c
#define WM0_HEIGHT              0x2220
#define WM0_PACKER              0x2224
#define WM0_STRIDE              0x2228
#define WM0_IRQ_SUB_PERIOD      0x2248
#define WM0_IRQ_SUB_PATTERN     0x224c
#define WM0_FRAMEDROP_PERIOD    0x2250
#define WM0_FRAMEDROP_PATTERN   0x2254
#define WM0_FRAME_INC           0x2258
#define WM0_BURST_LIMIT         0x225c

/* SM7435 CSID640 + TFE640 register offsets (shared base 0x0ac62000, window 0x5000; verified from camera.ko) */
#define CSID640_RDI0_IRQ_STATUS      0x040
#define CSID640_RDI0_IRQ_MASK        0x044
#define CSID640_RDI0_IRQ_CLEAR       0x048
#define CSID640_RDI0_CFG0            0x300
#define CSID640_RDI0_CFG1            0x304
#define CSID640_RDI0_CTRL            0x308
#define CSID640_RDI0_STATUS          0x350
#define CSID640_RDI0_CFG2            0x3b0
#define CSID640_RDI0_BYTES_PING      0x3e0
#define CSID640_RDI0_BYTES_PONG      0x3e4

#define TFE640_HW_VERSION            0x1800
#define TFE640_GLOBAL_RESET          0x1814
#define TFE640_REG_UPDATE            0x182c
#define TFE640_IRQ_GLOBAL_CLEAR      0x1830
#define TFE640_IRQ_MASK0             0x1834
#define TFE640_IRQ_MASK1             0x1838
#define TFE640_IRQ_MASK2             0x183c
#define TFE640_IRQ_CLEAR0            0x1840
#define TFE640_IRQ_CLEAR1            0x1844
#define TFE640_IRQ_CLEAR2            0x1848
#define TFE640_IRQ_STATUS0           0x184c
#define TFE640_IRQ_STATUS1           0x1850
#define TFE640_IRQ_STATUS2           0x1854
#define TFE640_RDI0_MODULE_CFG       0x1e60
#define TFE640_RDI0_EPOCH_CFG        0x1e70
#define TFE640_RDI0_SOF              0x10u   /* in TFE640_IRQ_STATUS1 (camera.ko tfe640_rdi0_reg_data) */
#define TFE640_RDI0_EOF              0x20u   /* in TFE640_IRQ_STATUS1 */
#define TFE640_RDI0_EPOCH0           0x40u   /* in TFE640_IRQ_STATUS1 */
#define TFE640_RDI0_EPOCH1           0x80u   /* in TFE640_IRQ_STATUS1 */
#define TFE640_RDI0_ERR_MASK         0x00020200u /* in TFE640_IRQ_STATUS0 (overflow/error) */

#define TFE640_BUS_HW_VERSION        0x3000
#define TFE640_BUS_CGC_OVD           0x3008
#define TFE640_BUS_COMP_CFG0         0x300c
#define TFE640_BUS_COMP_CFG1         0x3010
#define TFE640_BUS_IRQ_MASK0         0x3018
#define TFE640_BUS_IRQ_MASK1         0x301c
#define TFE640_BUS_IRQ_CLEAR0        0x3020
#define TFE640_BUS_IRQ_CLEAR1        0x3024
#define TFE640_BUS_IRQ_STATUS0       0x3028
#define TFE640_BUS_IRQ_STATUS1       0x302c
#define TFE640_BUS_IRQ_GLOBAL_CLEAR  0x3030
#define TFE640_BUS_COMP_ERROR        0x305c
#define TFE640_BUS_IMG_SIZE_VIOL     0x3060
#define TFE640_BUS_VIOLATION_STATUS  0x3064
#define TFE640_BUS_DEBUG_STATUS0     0x3068
#define TFE640_BUS_DEBUG_STATUS1     0x3070
#define TFE640_BUS_ADDR_SYNC_CFG     0x30d4
#define TFE640_BUS_ADDR_SYNC_HDR     0x30d8
#define TFE640_BUS_ADDR_SYNC_NO_SYNC 0x30dc
/* TFE640 WM7 (RDI0) offsets verified verbatim from camera.ko tfe640_bus_hw_info + cam_tfe_bus_process_cmd */
#define TFE640_WM7_CFG               0x3900
#define TFE640_WM7_IMAGE_ADDR        0x3904
#define TFE640_WM7_FRAME_INC         0x3908
#define TFE640_WM7_IMAGE_SIZE        0x390c
#define TFE640_WM7_H_INIT            0x3910
#define TFE640_WM7_STRIDE            0x3914
#define TFE640_WM7_PACKER            0x3918
#define TFE640_WM7_BURST_LIMIT       0x391c
#define TFE640_WM7_FRAMEDROP_PER     0x3930
#define TFE640_WM7_FRAMEDROP_PAT     0x3934
#define TFE640_WM7_IRQ_SUB_PER       0x3938
#define TFE640_WM7_IRQ_SUB_PAT       0x393c
#define TFE640_WM7_ADDR_STATUS0      0x3968  /* last_consumed_addr */
#define TFE640_WM7_ADDR_STATUS1      0x396c  /* last_frame_addr */
#define TFE640_WM7_ADDR_STATUS2      0x3970  /* fifo_cnt */
#define TFE640_WM7_ADDR_STATUS3      0x3974  /* cur_clt_addr */
#define TFE640_WM7_DEBUG_CFG         0x3978
#define TFE640_WM7_DEBUG_STATUS0     0x397c
#define TFE640_WM7_DEBUG_STATUS1     0x3980
#define TFE640_WM_CFG_FRAME_MODE     0x10001u /* bit 16 = frame-based mode, bit 0 = enable (camera.ko cam_tfe_bus_acquire_tfe_out) */
#define TFE640_WM7_COMP_GRP          5u
#define TFE640_WM7_DONE              (1u << (8u + TFE640_WM7_COMP_GRP))

/* SM7435 CPAS_TOP (0x0ac13000), CAMNOC (0x0ac19000), and MMNOC SMMU TBU GDSCs (0x0018d050/0x0018d058; fdt.dts + camera.ko) */
#define SM7435_CPAS_TOP_PHYS         0x0ac13000ULL
#define SM7435_CPAS_HW_VERSION       0x0000
#define SM7435_CPAS_QCHANNEL_CTRL    0x0014
#define SM7435_CPAS_QCHANNEL_STATUS  0x0018
#define SM7435_CAMNOC_PHYS           0x0ac19000ULL
/* cam640_cpas200_camnoc_info common + TFE_RDI_RAW QoS/error registers (verified from camera.ko) */
#define SM7435_CAMNOC_RDI_PRIO_LO    0x5a30
#define SM7435_CAMNOC_RDI_PRIO_HI    0x5a34
#define SM7435_CAMNOC_RDI_URGENCY    0x5a38
#define SM7435_CAMNOC_RDI_DANGER     0x5a40
#define SM7435_CAMNOC_RDI_SAFE       0x5a48
#define SM7435_CAMNOC_ERR_MAINCTL    0x6608
#define SM7435_CAMNOC_ERR_VLD        0x6610
#define SM7435_CAMNOC_ERR_LOG0       0x6620
#define SM7435_CAMNOC_ERR_LOG1       0x6624
#define SM7435_CAMNOC_ERR_LOG2       0x6628
#define SM7435_CAMNOC_ERR_LOG3       0x662c
#define SM7435_CAMNOC_COMMON_CFG     0x6840
#define SM7435_TBU_GDSC_PHYS         0x0018d000ULL
#define SM7435_TBU_HF0_GDSC_OFF      0x0050 /* hlos1_vote_mmnoc_mmu_tbu_hf0_gdsc (SID 0x800..0xbff) */
#define SM7435_TBU_HF1_GDSC_OFF      0x0058 /* hlos1_vote_mmnoc_mmu_tbu_hf1_gdsc (SID 0xc00..0xfff) */

static vm_offset_t csid, ife, csiphy;
static vm_offset_t sm7435_cpas_top, sm7435_camnoc, sm7435_tbu_gdsc;
static bool sm7435_tbu_hf0_switched, sm7435_tbu_hf1_switched;
static bool csid_running, ife_running, tpg_running;

/* A register of the three camera blocks: written, and read back where it is one that keeps what it is given. */
static bool
blk_put(vm_offset_t base, const char *what, uint32_t offset, uint32_t value, bool check)
{
	wr(base + offset, value);
	hakios_barrier();
	if (check && rd(base + offset) != value) {
		say("camera: %s %#x <- %#x, but it reads %#x\n", what, offset, value, rd(base + offset));
		give_up("a camera register that did not read back");
		return false;
	}
	return true;
}

static bool
wait_reg(vm_offset_t base, uint32_t offset, uint32_t mask, uint32_t want, uint32_t us)
{
	for (uint32_t waited = 0; waited <= us; waited += 10) {
		if ((rd(base + offset) & mask) == want) {
			return true;
		}
		spin_us(10);
	}
	return false;
}

/* cam_ife_csid_global_reset() and reset_regs(): interrupts masked and cleared, then the registers, then the hardware. */
static bool
csid_reset(void)
{
	const uint32_t rdi_mask = IS_SM7435() ? CSID640_RDI0_IRQ_MASK : CSID_RDI0_IRQ_MASK;
	const uint32_t rdi_clr = IS_SM7435() ? CSID640_RDI0_IRQ_CLEAR : CSID_RDI0_IRQ_CLEAR;
	const uint32_t rdi_cfg0 = IS_SM7435() ? CSID640_RDI0_CFG0 : CSID_RDI0_CFG0;
	const unsigned rdi_cnt = IS_SM7435() ? 3 : 4;

	blk_put(csid, "CSID", CSID_CSI2_RX_IRQ_MASK, 0, false);
	for (unsigned r = 0; r < rdi_cnt; r++) {
		blk_put(csid, "CSID", rdi_mask + 0x10 * r, 0, false);
	}
	blk_put(csid, "CSID", CSID_TOP_IRQ_CLEAR, 1, false);
	blk_put(csid, "CSID", CSID_CSI2_RX_IRQ_CLEAR, 0xfffffff, false);
	for (unsigned r = 0; r < rdi_cnt; r++) {
		blk_put(csid, "CSID", rdi_clr + 0x10 * r, 0x7fff, false);
	}
	blk_put(csid, "CSID", CSID_IRQ_CMD, 1, false);
	blk_put(csid, "CSID", CSID_CSI2_RX_CFG1, 0x80, false);
	for (unsigned r = 0; r < rdi_cnt; r++) {
		blk_put(csid, "CSID", rdi_cfg0 + 0x100 * r, 2, false);
	}
	for (unsigned hw = 0; hw < 2; hw++) {
		blk_put(csid, "CSID", CSID_TOP_IRQ_CLEAR, 1, false);
		blk_put(csid, "CSID", CSID_IRQ_CMD, 1, false);
		if (hw) {
			blk_put(csid, "CSID", CSID_TOP_IRQ_MASK, 1, false);
			blk_put(csid, "CSID", CSID_IRQ_CMD, 1, false);
		}
		blk_put(csid, "CSID", CSID_RST_STROBES, hw ? 0x1e : 0x1, false);
		if (!hw) {
			blk_put(csid, "CSID", CSID_TOP_IRQ_MASK, 1, false);
			blk_put(csid, "CSID", CSID_IRQ_CMD, 1, false);
		}
		if (!wait_reg(csid, CSID_TOP_IRQ_STATUS, 1, 1, 100000)) {
			say("camera: the CSID's %s reset does not finish (top irq %#x)\n", hw ? "hardware" : "registers'",
			    rd(csid + CSID_TOP_IRQ_STATUS));
			give_up("a CSID that does not reset");
			return false;
		}
		blk_put(csid, "CSID", CSID_TOP_IRQ_CLEAR, 1, false);
		blk_put(csid, "CSID", CSID_IRQ_CMD, 1, false);
	}
	say("camera: CSID-lite 0 reset (version %#x)\n", rd(csid + CSID_HW_VERSION));
	return true;
}

/* The RX (from a PHY, or the test pattern generator: `phy' -1) and RDI 0, for RAW10 of vc/dt, written as it comes (packed). */
static bool
csid_config(int phy, unsigned lanes, uint32_t lane_cfg, uint32_t vc, uint32_t width, uint32_t height, bool cphy)
{
	uint32_t cfg0 = vc << 22 | RAW10_DT << 16 | 0u << 27 | 0xfu << 12 | 0u << 10 | 1u << 2 | 3u;

	/* SM7435 CSID640 uses 1-based 3-bit phy_sel (0=TPG, 1..4=CSIPHY0..3; verified in camera.ko cam_tfe_csid_cid_reserve). */
	uint32_t phy_sel = phy < 0 ? 0u : (IS_SM7435() ? ((uint32_t)(phy + 1) & 7u) : ((uint32_t)phy & 3u));

	if (!blk_put(csid, "CSID", CSID_CSI2_RX_CFG0, (lanes - 1) | lane_cfg << 4 | (uint32_t)cphy << 24 |
	    phy_sel << 20,
	    true) || !blk_put(csid, "CSID", CSID_CSI2_RX_CFG1, 1u << 6 | 1u, true)) {
		return false;
	}
	if (phy < 0) {
		/* cam_ife_csid_config_tpg(): one data type, frames without end, blanking 0x3ff lines and 0x740 pixels, RAW10, colour bars */
		if (!blk_put(csid, "CSID", CSID_TPG_VC_CFG0, 0u << 16 | 1u << 10 | vc, true) ||
		    !blk_put(csid, "CSID", CSID_TPG_VC_CFG1, 0x3ffu << 12 | 0x740, true) ||
		    !blk_put(csid, "CSID", CSID_TPG_LFSR_SEED, 0x12345678, true) ||
		    !blk_put(csid, "CSID", CSID_TPG_DT0_CFG0, width << 16 | height, true) ||
		    !blk_put(csid, "CSID", CSID_TPG_DT0_CFG1, RAW10_DT, true) ||
		    !blk_put(csid, "CSID", CSID_TPG_DT0_CFG2, (3u - 1) << 16 | 0x8, true) ||
		    !blk_put(csid, "CSID", CSID_TPG_COLOR_BARS_CFG, 1u << 5, true) ||
		    !blk_put(csid, "CSID", CSID_TPG_COMMON_GEN_CFG, 0, true)) {
			return false;
		}
	}
	if (IS_SM7435()) {
		/* cam_tfe_csid_init_hw(): RDI0 cfg0 low bits 0x5, cfg1 2, cfg2 (0x3b0) 9; 0x350..0x358 are RO status/timestamps */
		uint32_t cfg0_640 = vc << 22 | RAW10_DT << 16 | 0u << 27 | 0xfu << 12 | 0u << 10 | 0x5u;
		if (!blk_put(csid, "CSID", CSID640_RDI0_CFG0, cfg0_640, true) || !blk_put(csid, "CSID", CSID640_RDI0_CFG1, 2, true) ||
		    !blk_put(csid, "CSID", CSID640_RDI0_CFG2, 9, true) || !blk_put(csid, "CSID", CSID640_RDI0_CTRL, 0, true) ||
		    !blk_put(csid, "CSID", CSID640_RDI0_CFG0, cfg0_640 | 1u << 31, true)) {
			return false;
		}
		csid_running = true;
		/* Unmask CSI2 RX interrupts (poll-only, no GIC handler) so RX/SOT/ECC/CRC/FIFO errors are visible. */
		blk_put(csid, "CSID", CSID_CSI2_RX_IRQ_MASK, 0x0fffffffu, false);
		return blk_put(csid, "CSID", CSID640_RDI0_CTRL, 1, true) &&
		       blk_put(csid, "CSID", CSID640_RDI0_IRQ_MASK, 1u << 1 | 1u << 2 | 1u << 3 | 1u << 4 | 1u << 5 | 1u << 6, true);
	}
	/* cam_ife_csid_init_config_rdi_path() */
	if (!blk_put(csid, "CSID", CSID_RDI0_CFG0, cfg0, true) || !blk_put(csid, "CSID", CSID_RDI0_CFG1, 2, true) ||
	    !blk_put(csid, "CSID", CSID_RDI0_FRM_DROP_PERIOD, 1, true) || !blk_put(csid, "CSID", CSID_RDI0_FRM_DROP_PATTERN, 0, true) ||
	    !blk_put(csid, "CSID", CSID_RDI0_IRQ_SUB_PERIOD, 1, true) || !blk_put(csid, "CSID", CSID_RDI0_IRQ_SUB_PATTERN, 0, true) ||
	    !blk_put(csid, "CSID", CSID_RDI0_PIX_DROP_PATTERN, 0, true) || !blk_put(csid, "CSID", CSID_RDI0_PIX_DROP_PERIOD, 1, true) ||
	    !blk_put(csid, "CSID", CSID_RDI0_LINE_DROP_PATTERN, 0, true) ||
	    !blk_put(csid, "CSID", CSID_RDI0_LINE_DROP_PERIOD, 1, true) || !blk_put(csid, "CSID", CSID_RDI0_CTRL, 0, true) ||
	    !blk_put(csid, "CSID", CSID_RDI0_CFG0, cfg0 | 1u << 31, true)) {
		return false;
	}
	csid_running = true;
	/* cam_ife_csid_enable_rdi_path(): resume at the frame's boundary; the reset, overflow and count errors seen */
	return blk_put(csid, "CSID", CSID_RDI0_CTRL, 1, true) &&
	       blk_put(csid, "CSID", CSID_RDI0_IRQ_MASK, 1u << 1 | 1u << 2 | 1u << 3 | 1u << 4 | 1u << 5 | 1u << 6, true);
}

static bool
tpg_start(void)
{
	/* cam_ife_csid_tpg_start(): four lanes' worth */
	if (!blk_put(csid, "CSID", CSID_TPG_CTRL, 4u << 20 | 0x80u << 8 | 3u << 4 | 7u, true)) {
		return false;
	}
	tpg_running = true;
	return true;
}

/* cam_vfe_top_reset(), cam_vfe_bus_init_hw(), cam_vfe_bus_start_wm() and update_wm() for RDI 0 in frame mode. */
static bool
ife_config(uint64_t address, uint32_t frame_bytes, uint32_t frame_inc)
{
	if (IS_SM7435()) {
		blk_put(ife, "TFE", TFE640_IRQ_CLEAR0, 0xffffffff, false);
		blk_put(ife, "TFE", TFE640_IRQ_CLEAR1, 0xffffffff, false);
		blk_put(ife, "TFE", TFE640_IRQ_CLEAR2, 0xffffffff, false);
		blk_put(ife, "TFE", TFE640_IRQ_GLOBAL_CLEAR, 1, false);
		blk_put(ife, "TFE", TFE640_IRQ_MASK1, 0, false);
		blk_put(ife, "TFE", TFE640_IRQ_MASK2, 0, false);
		blk_put(ife, "TFE", TFE640_IRQ_MASK0, 1u, false);
		blk_put(ife, "TFE", TFE640_GLOBAL_RESET, 0x10000u, false);
		if (!wait_reg(ife, TFE640_IRQ_STATUS0, 1u, 1u, 100000)) {
			say("camera: TFE640 does not reset (hw %#x, bus %#x, irq %#x %#x)\n",
			    rd(ife + TFE640_HW_VERSION), rd(ife + TFE640_BUS_HW_VERSION),
			    rd(ife + TFE640_IRQ_STATUS0), rd(ife + TFE640_IRQ_STATUS1));
			give_up("an IFE that does not reset");
			return false;
		}
		blk_put(ife, "TFE", TFE640_IRQ_CLEAR0, 0xffffffff, false);
		blk_put(ife, "TFE", TFE640_IRQ_CLEAR1, 0xffffffff, false);
		blk_put(ife, "TFE", TFE640_IRQ_CLEAR2, 0xffffffff, false);
		blk_put(ife, "TFE", TFE640_IRQ_GLOBAL_CLEAR, 1, false);
		uint32_t wm_inc = frame_inc != 0 ? frame_inc : frame_bytes;
		say("camera: TFE640 reset (version %#x, bus %#x)\n", rd(ife + TFE640_HW_VERSION), rd(ife + TFE640_BUS_HW_VERSION));
		blk_put(ife, "TFE", TFE640_BUS_IRQ_CLEAR0, 0xffffffff, false);
		blk_put(ife, "TFE", TFE640_BUS_IRQ_CLEAR1, 0xffffffff, false);
		blk_put(ife, "TFE", TFE640_BUS_IRQ_GLOBAL_CLEAR, 1, false);
		/* cam_tfe_bus_init_hw() + cam_tfe_bus_start_wm() + cam_tfe_bus_start_tfe_out() for WM7 (RDI0, comp_grp 5).
		 * Verified against garnet camera.ko disassembly:
		 * - Do NOT write 0x3008/0x30d4/0x30d8 or 0x3920..0x3928 (camera.ko leaves them at reset defaults).
		 * - COMP_CFG0 (0x300c) and COMP_CFG1 (0x3010) are ONLY written when comp_grp->is_dual != 0
		 *   (cam_tfe_bus_start_tfe_out 0x15ff9c: ldr w8,[x27,#20]; cbz w8,160104). For standalone TFE0,
		 *   both MUST remain 0 so WM7 does not stall waiting for dual-TFE sync from TFE1.
		 * - WM7_STRIDE (0x3914) IS written (= 0xffff) in cam_tfe_bus_start_wm (0x162530..0x162564) for RDI0
		 *   (wm_idx == 7, is_dual == 0, out_type == 0 != 5); only per-frame update_wm skips it. */
		if (!blk_put(ife, "TFE", TFE640_WM7_BURST_LIMIT, 0xf, true) || !blk_put(ife, "TFE", TFE640_WM7_IMAGE_SIZE, 0xffff, true) ||
		    !blk_put(ife, "TFE", TFE640_WM7_H_INIT, 0, true) || !blk_put(ife, "TFE", TFE640_WM7_STRIDE, 0xffff, true) ||
		    !blk_put(ife, "TFE", TFE640_WM7_PACKER, 0, true) ||
		    !blk_put(ife, "TFE", TFE640_WM7_FRAMEDROP_PER, 0, true) ||
		    !blk_put(ife, "TFE", TFE640_WM7_FRAMEDROP_PAT, 1, true) || !blk_put(ife, "TFE", TFE640_WM7_IRQ_SUB_PER, 0, true) ||
		    !blk_put(ife, "TFE", TFE640_WM7_IRQ_SUB_PAT, 1, true) ||
		    !blk_put(ife, "TFE", TFE640_BUS_COMP_CFG0, 0, true) ||
		    !blk_put(ife, "TFE", TFE640_BUS_COMP_CFG1, 0, true) ||
		    !blk_put(ife, "TFE", TFE640_BUS_IRQ_MASK0, 0xffffffffu, false) ||
		    !blk_put(ife, "TFE", TFE640_BUS_IRQ_MASK1, 0xffffffffu, false) ||
		    !blk_put(ife, "TFE", TFE640_WM7_IMAGE_ADDR, (uint32_t)address, false) || !blk_put(ife, "TFE", TFE640_WM7_FRAME_INC, wm_inc, true) ||
		    !blk_put(ife, "TFE", TFE640_WM7_CFG, TFE640_WM_CFG_FRAME_MODE, true) ||
		    !blk_put(ife, "TFE", TFE640_RDI0_MODULE_CFG, 1u, true) ||
		    !blk_put(ife, "TFE", TFE640_RDI0_EPOCH_CFG, 0x00140014u, true) ||
		    !blk_put(ife, "TFE", TFE640_IRQ_MASK0, 0xffffffffu, false) ||
		    !blk_put(ife, "TFE", TFE640_IRQ_MASK1, 0xffffffffu, false) ||
		    !blk_put(ife, "TFE", TFE640_IRQ_MASK2, 0xffffffffu, false)) {
			return false;
		}
		ife_running = true;
		say("camera: TFE640 armed: comp=%#x/%#x wm7 cfg=%#x addr=%#x inc=%#x size=%#x stride=%#x fd=%#x/%#x sub=%#x/%#x\n",
		    rd(ife + TFE640_BUS_COMP_CFG0), rd(ife + TFE640_BUS_COMP_CFG1), rd(ife + TFE640_WM7_CFG),
		    rd(ife + TFE640_WM7_IMAGE_ADDR), rd(ife + TFE640_WM7_FRAME_INC), rd(ife + TFE640_WM7_IMAGE_SIZE),
		    rd(ife + TFE640_WM7_STRIDE), rd(ife + TFE640_WM7_FRAMEDROP_PER), rd(ife + TFE640_WM7_FRAMEDROP_PAT),
		    rd(ife + TFE640_WM7_IRQ_SUB_PER), rd(ife + TFE640_WM7_IRQ_SUB_PAT));
		return blk_put(ife, "TFE", TFE640_REG_UPDATE, 0x2, false);
	}
	blk_put(ife, "IFE", IFE_IRQ_MASK0, 1u << 31, false);
	blk_put(ife, "IFE", IFE_GLOBAL_RESET, 0x3f9f, false);
	if (!wait_reg(ife, IFE_IRQ_STATUS0, 1u << 31, 1u << 31, 100000)) {
		say("camera: the IFE does not reset (irq %#x)\n", rd(ife + IFE_IRQ_STATUS0));
		give_up("an IFE that does not reset");
		return false;
	}
	blk_put(ife, "IFE", IFE_IRQ_CLEAR0, 0xffffffff, false);
	blk_put(ife, "IFE", IFE_IRQ_CLEAR1, 0xffffffff, false);
	blk_put(ife, "IFE", IFE_IRQ_GLOBAL_CLEAR, 1, false);
	say("camera: IFE-lite 0 reset (version %#x, bus %#x)\n", rd(ife + IFE_HW_VERSION), rd(ife + BUS_HW_VERSION));
	if (!blk_put(ife, "IFE", BUS_ADDR_SYNC_FRAME_HDR, 0, true) || !blk_put(ife, "IFE", BUS_CGC_OVD, 0xfffff, false) ||
	    !blk_put(ife, "IFE", BUS_TEST_CTRL, 0, false) || !blk_put(ife, "IFE", BUS_ADDR_SYNC_NO_SYNC, 0xffffff, false) ||
	    !blk_put(ife, "IFE", WM0_BURST_LIMIT, 0xf, true) || !blk_put(ife, "IFE", WM0_WIDTH, 0xff01, true) ||
	    !blk_put(ife, "IFE", WM0_HEIGHT, 0, true) || !blk_put(ife, "IFE", WM0_PACKER, 0, true) ||
	    !blk_put(ife, "IFE", WM0_STRIDE, 0xff01, true) || !blk_put(ife, "IFE", WM0_FRAMEDROP_PERIOD, 0, true) ||
	    !blk_put(ife, "IFE", WM0_FRAMEDROP_PATTERN, 1, true) || !blk_put(ife, "IFE", WM0_IRQ_SUB_PERIOD, 0, true) ||
	    !blk_put(ife, "IFE", WM0_IRQ_SUB_PATTERN, 1, true) || !blk_put(ife, "IFE", BUS_IRQ_MASK1, 1, false) ||
	    !blk_put(ife, "IFE", WM0_IMAGE_ADDR, (uint32_t)address, false) || !blk_put(ife, "IFE", WM0_FRAME_INC, frame_inc, true) ||
	    !blk_put(ife, "IFE", WM0_CFG, 3, true)) {
		return false;
	}
	ife_running = true;
	/* the RDI 0 resource's start: its register update */
	return blk_put(ife, "IFE", IFE_REG_UPDATE, 0x2, false);
}

static void
show_paths(const char *when)
{
	if (IS_SM7435()) {
		say("camera: %s: CSID640 rx irq %#x, pkts %u, ecc %#x, crc %u; RDI0 irq %#x status %#x, bytes %u/%u; TFE irq %#x %#x; "
		    "bus irq %#x %#x, comp error %#x; WM7 addr_st %#x/%#x fifo %#x cur %#x\n", when, rd(csid + CSID_CSI2_RX_IRQ_STATUS),
		    rd(csid + CSID_CSI2_RX_PKTS), rd(csid + CSID_CSI2_RX_ECC), rd(csid + CSID_CSI2_RX_CRC),
		    rd(csid + CSID640_RDI0_IRQ_STATUS), rd(csid + CSID640_RDI0_STATUS), rd(csid + CSID640_RDI0_BYTES_PING),
		    rd(csid + CSID640_RDI0_BYTES_PONG), rd(ife + TFE640_IRQ_STATUS0), rd(ife + TFE640_IRQ_STATUS1),
		    rd(ife + TFE640_BUS_IRQ_STATUS0), rd(ife + TFE640_BUS_IRQ_STATUS1), rd(ife + TFE640_BUS_COMP_ERROR),
		    rd(ife + TFE640_WM7_ADDR_STATUS0), rd(ife + TFE640_WM7_ADDR_STATUS1),
		    rd(ife + TFE640_WM7_ADDR_STATUS2), rd(ife + TFE640_WM7_ADDR_STATUS3));
		say("camera: %s: CSID640 regs top=%#x rx_mask=%#x rx_cfg=%#x/%#x/%#x rdi0=%#x/%#x/%#x ctrl=%#x ts=%#x/%#x; "
		    "TFE640 irq2=%#x rdi0_cfg=%#x wm7 cfg=%#x addr=%#x size=%#x stride=%#x\n", when,
		    rd(csid + CSID_TOP_IRQ_STATUS), rd(csid + CSID_CSI2_RX_IRQ_MASK),
		    rd(csid + CSID_CSI2_RX_CFG0), rd(csid + CSID_CSI2_RX_CFG1), rd(csid + 0x108),
		    rd(csid + CSID640_RDI0_CFG0), rd(csid + CSID640_RDI0_CFG1), rd(csid + CSID640_RDI0_CFG2),
		    rd(csid + CSID640_RDI0_CTRL), rd(csid + 0x354), rd(csid + 0x358),
		    rd(ife + TFE640_IRQ_STATUS2), rd(ife + TFE640_RDI0_MODULE_CFG),
		    rd(ife + TFE640_WM7_CFG), rd(ife + TFE640_WM7_IMAGE_ADDR), rd(ife + TFE640_WM7_IMAGE_SIZE),
		    rd(ife + TFE640_WM7_STRIDE));
		say("camera: %s: CSID640 rx_st=%#x cap=%#x/%#x/%#x/%#x; TFE640 comp=%#x/%#x wm7_inc=%#x pkr=%#x bl=%#x; "
		    "bus viol=%#x/%#x dbg=%#x/%#x wm7_dbg=%#x/%#x cgc=%#x sync=%#x/%#x/%#x r920=%#x/%#x/%#x\n", when,
		    rd(csid + 0x110), rd(csid + 0x120), rd(csid + 0x124), rd(csid + 0x128), rd(csid + 0x12c),
		    rd(ife + TFE640_BUS_COMP_CFG0), rd(ife + TFE640_BUS_COMP_CFG1), rd(ife + TFE640_WM7_FRAME_INC),
		    rd(ife + TFE640_WM7_PACKER), rd(ife + TFE640_WM7_BURST_LIMIT),
		    rd(ife + TFE640_BUS_IMG_SIZE_VIOL), rd(ife + TFE640_BUS_VIOLATION_STATUS),
		    rd(ife + TFE640_BUS_DEBUG_STATUS0), rd(ife + TFE640_BUS_DEBUG_STATUS1),
		    rd(ife + TFE640_WM7_DEBUG_STATUS0), rd(ife + TFE640_WM7_DEBUG_STATUS1),
		    rd(ife + TFE640_BUS_CGC_OVD),
		    rd(ife + TFE640_BUS_ADDR_SYNC_CFG), rd(ife + TFE640_BUS_ADDR_SYNC_HDR), rd(ife + TFE640_BUS_ADDR_SYNC_NO_SYNC),
		    rd(ife + 0x3920), rd(ife + 0x3924), rd(ife + 0x3928));
		say("camera: %s: camcc pll0=%#x/%#x rcg_cfg slow=%#x noc=%#x cphy=%#x tmr=%#x csid=%#x tfe=%#x; "
		    "cbcr csid=%#x cphy_rx=%#x tfe=%#x phy%u=%#x timer%u=%#x tfe_ahb=%#x\n", when,
		    rd(camcc + PLL0 + 0x00), rd(camcc + PLL0 + 0x18),
		    rd(camcc + CAMERA.slow_ahb_rcg + 4), rd(camcc + CAMERA.camnoc_axi_rcg + 4),
		    rd(camcc + CAMERA.cphy_rx_rcg + 4), rd(camcc + hw->timer_cmd + 4),
		    rd(camcc + CAMERA.ife_csid_rcg + 4), rd(camcc + CAMERA.ife_rcg + 4),
		    rd(camcc + CAMERA.ife_csid_branch), rd(camcc + CAMERA.ife_cphy_rx_branch),
		    rd(camcc + CAMERA.ife_branch), hw->csiphy, rd(camcc + hw->phy_cbcr),
		    hw->csiphy, rd(camcc + hw->timer_cbcr), rd(camcc + 0x0c070));
		if (sm7435_cpas_top != 0 || sm7435_camnoc != 0 || sm7435_tbu_gdsc != 0) {
			say("camera: %s: cpas qctrl=%#x qst=%#x; camnoc err_vld=%#x log=%#x/%#x/%#x/%#x; tbu_gdsc hf0=%#x hf1=%#x\n",
			    when,
			    sm7435_cpas_top != 0 ? rd(sm7435_cpas_top + SM7435_CPAS_QCHANNEL_CTRL) : 0u,
			    sm7435_cpas_top != 0 ? rd(sm7435_cpas_top + SM7435_CPAS_QCHANNEL_STATUS) : 0u,
			    sm7435_camnoc != 0 ? rd(sm7435_camnoc + SM7435_CAMNOC_ERR_VLD) : 0u,
			    sm7435_camnoc != 0 ? rd(sm7435_camnoc + SM7435_CAMNOC_ERR_LOG0) : 0u,
			    sm7435_camnoc != 0 ? rd(sm7435_camnoc + SM7435_CAMNOC_ERR_LOG1) : 0u,
			    sm7435_camnoc != 0 ? rd(sm7435_camnoc + SM7435_CAMNOC_ERR_LOG2) : 0u,
			    sm7435_camnoc != 0 ? rd(sm7435_camnoc + SM7435_CAMNOC_ERR_LOG3) : 0u,
			    sm7435_tbu_gdsc != 0 ? rd(sm7435_tbu_gdsc + SM7435_TBU_HF0_GDSC_OFF) : 0u,
			    sm7435_tbu_gdsc != 0 ? rd(sm7435_tbu_gdsc + SM7435_TBU_HF1_GDSC_OFF) : 0u);
		}
		return;
	}
	say("camera: %s: CSID rx irq %#x, packets %u, ecc %#x, crc %u; RDI0 irq %#x status %#x, bytes %u/%u; IFE irq %#x %#x, "
	    "violation %#x; bus irq %#x %#x %#x, comp error %#x; WM0 status %#x %#x\n", when, rd(csid + CSID_CSI2_RX_IRQ_STATUS),
	    rd(csid + CSID_CSI2_RX_PKTS), rd(csid + CSID_CSI2_RX_ECC), rd(csid + CSID_CSI2_RX_CRC), rd(csid + CSID_RDI0_IRQ_STATUS),
	    rd(csid + CSID_RDI0_STATUS), rd(csid + CSID_RDI0_BYTES_PING), rd(csid + CSID_RDI0_BYTES_PONG), rd(ife + IFE_IRQ_STATUS0),
	    rd(ife + IFE_IRQ_STATUS1), rd(ife + IFE_VIOLATION_STATUS), rd(ife + BUS_IRQ_STATUS0), rd(ife + BUS_IRQ_STATUS1),
	    rd(ife + BUS_IRQ_STATUS2), rd(ife + BUS_COMP_ERROR), rd(ife + WM0_STATUS0), rd(ife + WM0_STATUS1));
}

static void
paths_down(void)
{
	if (tpg_running) {
		wr(csid + CSID_TPG_CTRL, 0);
		tpg_running = false;
	}
	if (csid_running) {
		uint32_t rmask = IS_SM7435() ? CSID640_RDI0_IRQ_MASK : CSID_RDI0_IRQ_MASK;
		uint32_t rctrl = IS_SM7435() ? CSID640_RDI0_CTRL : CSID_RDI0_CTRL;
		uint32_t rcfg0 = IS_SM7435() ? CSID640_RDI0_CFG0 : CSID_RDI0_CFG0;

		/* cam_ife_csid_disable_rdi_path(): halted at once, then the path off */
		wr(csid + rmask, 0);
		wr(csid + rctrl, (rd(csid + rctrl) & ~3u) | 2);
		wr(csid + rcfg0, rd(csid + rcfg0) & ~(1u << 31));
		wr(csid + CSID_CSI2_RX_CFG0, 0);
		csid_running = false;
	}
	if (ife_running) {
		wr(ife + (IS_SM7435() ? TFE640_WM7_CFG : WM0_CFG), 0);
		wr(ife + (IS_SM7435() ? TFE640_REG_UPDATE : IFE_REG_UPDATE), 0x2);
		spin_us(1000);
		ife_running = false;
	}
}

/* The camera's blocks up to their clocks; false (and everything taken back by titan_down()) on any fault. */
static bool
titan_up(void)
{
	/* (a mapping each: as many CSIPHYs as camera { } may list, and sensors_from_board() takes none past its count) */
	static vm_offset_t csiphys[HAKIOS_CAMERA_CLOCKS];

	if (csid == 0) {
		if (IS_SM7435()) {
			ife = ml_io_map(IFE_PHYS, 0x5000);
			csid = ife;
		} else {
			csid = ml_io_map(CSID_PHYS, 0x1000);
			ife = ml_io_map(IFE_PHYS, 0x4000);
		}
	}
	if (csiphys[hw->csiphy] == 0) {
		csiphys[hw->csiphy] = ml_io_map(CSIPHY_PHYS(hw->csiphy), 0x2000);
	}
	csiphy = csiphys[hw->csiphy];   /* (the sensor's: another one after a change of sensor) */
	if ((!camcc_clocked() || !(rd(camcc + TITAN_TOP_GDSCR) & GDSC_ON)) && !gdsc_on()) {
		return false;
	}
	if (!rails(true)) {
		give_up("RPMh did not take the camera's rails");
		return false;
	}
	if (!pll0_up() || !clocks_up()) {
		return false;
	}
	if (IS_SM7435()) {
		if (sm7435_tbu_gdsc == 0) {
			sm7435_tbu_gdsc = ml_io_map(SM7435_TBU_GDSC_PHYS, 0x1000);
		}
		if (sm7435_cpas_top == 0) {
			sm7435_cpas_top = ml_io_map(SM7435_CPAS_TOP_PHYS, 0x1000);
		}
		if (sm7435_camnoc == 0) {
			sm7435_camnoc = ml_io_map(SM7435_CAMNOC_PHYS, 0x8000);
		}
		if (sm7435_tbu_gdsc != 0) {
			uint32_t hf0_pre = rd(sm7435_tbu_gdsc + SM7435_TBU_HF0_GDSC_OFF);
			uint32_t hf1_pre = rd(sm7435_tbu_gdsc + SM7435_TBU_HF1_GDSC_OFF);
			if (!(hf0_pre & GDSC_ON) && (hf0_pre & GDSC_COLLAPSE)) {
				wr(sm7435_tbu_gdsc + SM7435_TBU_HF0_GDSC_OFF, hf0_pre & ~GDSC_COLLAPSE);
				sm7435_tbu_hf0_switched = true;
				(void)wait_reg(sm7435_tbu_gdsc, SM7435_TBU_HF0_GDSC_OFF, GDSC_ON, GDSC_ON, 5000);
			}
			if (!(hf1_pre & GDSC_ON) && (hf1_pre & GDSC_COLLAPSE)) {
				wr(sm7435_tbu_gdsc + SM7435_TBU_HF1_GDSC_OFF, hf1_pre & ~GDSC_COLLAPSE);
				sm7435_tbu_hf1_switched = true;
				(void)wait_reg(sm7435_tbu_gdsc, SM7435_TBU_HF1_GDSC_OFF, GDSC_ON, GDSC_ON, 5000);
			}
			say("camera: SM7435 MMNOC TBU GDSC hf0=%#x->%#x hf1=%#x->%#x\n",
			    hf0_pre, rd(sm7435_tbu_gdsc + SM7435_TBU_HF0_GDSC_OFF),
			    hf1_pre, rd(sm7435_tbu_gdsc + SM7435_TBU_HF1_GDSC_OFF));
		}
		if (sm7435_camnoc != 0) {
			uint32_t cfg_pre = rd(sm7435_camnoc + SM7435_CAMNOC_COMMON_CFG);
			uint32_t err_pre = rd(sm7435_camnoc + SM7435_CAMNOC_ERR_MAINCTL);
			uint32_t prio_pre = rd(sm7435_camnoc + SM7435_CAMNOC_RDI_PRIO_LO);
			/* Apply cam640_cpas200_camnoc_info common + TFE_RDI_RAW QoS/error settings verbatim from camera.ko. */
			wr(sm7435_camnoc + SM7435_CAMNOC_COMMON_CFG, 0x3eu);
			wr(sm7435_camnoc + SM7435_CAMNOC_ERR_MAINCTL, 0x1u);
			wr(sm7435_camnoc + SM7435_CAMNOC_RDI_PRIO_LO, 0x55554433u);
			wr(sm7435_camnoc + SM7435_CAMNOC_RDI_PRIO_HI, 0x66666666u);
			wr(sm7435_camnoc + SM7435_CAMNOC_RDI_URGENCY, 0x00001030u);
			wr(sm7435_camnoc + SM7435_CAMNOC_RDI_DANGER, 0xffffff00u);
			wr(sm7435_camnoc + SM7435_CAMNOC_RDI_SAFE, 0x0000000fu);
			hakios_barrier();
			say("camera: SM7435 CAMNOC cfg=%#x->%#x err_ctl=%#x->%#x rdi_qos=%#x->%#x/%#x/%#x/%#x/%#x\n",
			    cfg_pre, rd(sm7435_camnoc + SM7435_CAMNOC_COMMON_CFG),
			    err_pre, rd(sm7435_camnoc + SM7435_CAMNOC_ERR_MAINCTL),
			    prio_pre, rd(sm7435_camnoc + SM7435_CAMNOC_RDI_PRIO_LO),
			    rd(sm7435_camnoc + SM7435_CAMNOC_RDI_PRIO_HI),
			    rd(sm7435_camnoc + SM7435_CAMNOC_RDI_URGENCY),
			    rd(sm7435_camnoc + SM7435_CAMNOC_RDI_DANGER),
			    rd(sm7435_camnoc + SM7435_CAMNOC_RDI_SAFE));
		}
		if (sm7435_cpas_top != 0) {
			uint32_t ver = rd(sm7435_cpas_top + SM7435_CPAS_HW_VERSION);
			uint32_t qctrl = rd(sm7435_cpas_top + SM7435_CPAS_QCHANNEL_CTRL);
			uint32_t qst = rd(sm7435_cpas_top + SM7435_CPAS_QCHANNEL_STATUS);
			if ((qst & 1u) == 0u) {
				wr(sm7435_cpas_top + SM7435_CPAS_QCHANNEL_CTRL, qctrl & ~1u);
				(void)wait_reg(sm7435_cpas_top, SM7435_CPAS_QCHANNEL_STATUS, 1u, 1u, 5000);
			}
			say("camera: SM7435 CPAS ver=%#x qctrl=%#x->%#x qst=%#x->%#x\n", ver,
			    qctrl, rd(sm7435_cpas_top + SM7435_CPAS_QCHANNEL_CTRL),
			    qst, rd(sm7435_cpas_top + SM7435_CPAS_QCHANNEL_STATUS));
		}
	}
	return true;
}

static void
titan_down(void)
{
	paths_down();
	smmu_down();
	if (IS_SM7435() && sm7435_tbu_gdsc != 0) {
		if (sm7435_tbu_hf1_switched) {
			wr(sm7435_tbu_gdsc + SM7435_TBU_HF1_GDSC_OFF, rd(sm7435_tbu_gdsc + SM7435_TBU_HF1_GDSC_OFF) | GDSC_COLLAPSE);
			sm7435_tbu_hf1_switched = false;
		}
		if (sm7435_tbu_hf0_switched) {
			wr(sm7435_tbu_gdsc + SM7435_TBU_HF0_GDSC_OFF, rd(sm7435_tbu_gdsc + SM7435_TBU_HF0_GDSC_OFF) | GDSC_COLLAPSE);
			sm7435_tbu_hf0_switched = false;
		}
	}
	clocks_down();
	pll0_down();
	if (rails_voted && !(IS_SM7435() && gdsc_switched)) {
		(void)rails(false);     /* (still marked when RPMh did not say done: asked again next time, at the latest at the run's end) */
	}
}

/* cam=3: a few frames of the CSID's test pattern through RDI 0 and IFE-lite 0 into memory. */
static void
capture_tpg(void)
{
	const uint32_t width = 1600, height = 1200, stride = width * 10 / 8;
	struct cam_header *h;

	if (!frames_alloc(width, height, stride, 0) || !titan_up() || !smmu_up() || !csid_reset() ||
	    !csid_config(-1, 4, 0x3210, TPG_VC, width, height, false) || !ife_config(FRAME_ADDRESSES + CAM_HEADER_BYTES, stride * height, stride * height)) {
		titan_down();
		return;
	}
	show_paths("configured");
	if (!tpg_start()) {
		titan_down();
		return;
	}
	h = (struct cam_header *)frames;
	for (unsigned ms = 0; ms < 2000; ms += 100) {
		wait_ms(100);
		if (rd(ife + (IS_SM7435() ? TFE640_BUS_IRQ_STATUS0 : BUS_IRQ_STATUS1)) & (IS_SM7435() ? TFE640_WM7_DONE : 1u)) {
			h->frames = 1;
			say("camera: write master 0 says its frame is done after %u ms\n", ms + 100);
			break;
		}
	}
	show_paths("after the frames");
	smmu_faults();
	titan_down();
	/* (what the IFE wrote, a look: the first bytes of the frame, past the processor's caches) */
	hakios_cache_flush(frames, frames + CAM_HEADER_BYTES + 256);
	const uint8_t *p = (const uint8_t *)(frames + CAM_HEADER_BYTES);
	say("camera: the frame's first bytes: %02x %02x %02x %02x %02x %02x %02x %02x %02x %02x ... (frames done: %u)\n", p[0], p[1], p[2],
	    p[3], p[4], p[5], p[6], p[7], p[8], p[9], h->frames);
	hakios_cache_clean(frames, frames + CAM_HEADER_BYTES);
}

/* ---- cam=4: the sensor's own frames ------------------------------------------------------------------ */

/*
 * The sensor's tables are Android's, read at run time: components/camera/tools/camsensor.py makes camera-ov02b10.tab
 * and camera-s5khm2sd.tab out of the module files (userland/build.sh puts them into fw/ of the small
 * image). The sequence is Android's: power up, the chip ID, the initialisation ("init": the macro's
 * 108 writes, a soft reset and then its registers page by page; the wide one's 1441), the mode's own
 * table ("resN": boot-arg cam_mode=N, or the mode with the fewest pixels: the macro's 1600x1200 RAW10
 * on one lane at 665.6 Mbit/s, 30 frames a second; the wide one's 1920x1080 RAW10 on three C-PHY
 * trios at 3.11 Gbit/s each, 120 frames a second); the sensor's CSIPHY, CSID-lite 0's RX from that
 * PHY and RDI 0, IFE-lite 0's write master as for cam=3; then "on", the frames, "off" (and its 30 ms),
 * and everything down again. The sensor's writes are not read back (some of its registers start
 * something and clear themselves, a soft reset among them); each byte must be acknowledged.
 *
 * The CSIPHY ("qcom,csiphy-v1.2.1": Android's cam_csiphy_1_2_1_hwreg.h, cam_csiphy_core.c): its reset,
 * the common registers with the lanes to enable (from the module file's lane assignment: the macro's
 * data lane 0 and the clock lane; the wide one's three trios), then the two-phase (D-PHY) settings of
 * every lane position or the three-phase (C-PHY) ones of every trio with the row of the data rate's
 * table that covers the rate, the settle count among them, and its interrupts (status only, nothing
 * handled). The settle count is the module file's for the mode (the macro's 20, the wide one's 34,
 * in periods of the 300 MHz timer). Boot-arg cam_settle=N sets it instead.
 */
/* One of the sensor's tables written in order, as Android's sensor driver writes it. */
static bool
sensor_table(const char *name)
{
	uint32_t count;
	const struct ctab_entry *e = ctab_find(name, &count);

	if (e == NULL) {
		say("camera: the tables have no \"%s\"\n", name);
		return false;
	}
	for (uint32_t i = 0; i < count; i++) {
		uint8_t out[4];
		unsigned n = 0;

		if (e[i].operation != 0 || e[i].address_bytes < 1 || e[i].address_bytes > 2 || e[i].data_bytes < 1 || e[i].data_bytes > 2) {
			say("camera: \"%s\" %u: an operation not known here (%u, %u/%u bytes)\n", name, i, e[i].operation, e[i].address_bytes,
			    e[i].data_bytes);
			give_up("a sensor table not understood");
			return false;
		}
		if (e[i].address_bytes == 2) {
			out[n++] = (uint8_t)(e[i].address >> 8);
		}
		out[n++] = (uint8_t)e[i].address;
		if (e[i].data_bytes == 2) {
			out[n++] = (uint8_t)(e[i].data >> 8);
		}
		out[n++] = (uint8_t)e[i].data;
		if (broken || !i2c_transfer(&cci_bus, sensor_address(), out, n, NULL, 0)) {
			say("camera: \"%s\" %u: %#x <- %#x not acknowledged\n", name, i, e[i].address, e[i].data);
			give_up("a sensor write nobody acknowledged");
			return false;
		}
		if (e[i].delay_us != 0) {
			spin_us(e[i].delay_us > 100000 ? 100000 : e[i].delay_us);
		}
	}
	if (strcmp(name, "holdon") != 0 && strcmp(name, "holdoff") != 0) {
		say("camera: the sensor's \"%s\": %u writes\n", name, count);
	}
	return true;
}

static bool csiphy_running;

/* The common part of cam_csiphy_config_dev(): the lanes to enable, then the registers of the PHY's kind. */
static bool
csiphy_common(uint32_t lane_enable, bool cphy)
{
	if (IS_SM7435()) {
		/* Matches csiphy_common_reg_1_2_3 in garnet camera.ko: for C-PHY, 0x800 stays 0 until
		 * csiphy_3ph_v1_2_3_reg_n16 writes 0x800=0x0e after all three trios are configured. */
		if (!blk_put(csiphy, "CSIPHY", 0x814, lane_enable, true) || !blk_put(csiphy, "CSIPHY", 0x818, 0x01, true) ||
		    !blk_put(csiphy, "CSIPHY", 0x81c, 0x5a, true) ||
		    (!cphy && !blk_put(csiphy, "CSIPHY", 0x824, 0x72, true))) {
			return false;
		}
		if (!cphy) {
			wr(csiphy + 0x800, 0x03);
			spin_us(1);
			wr(csiphy + 0x800, 0x02);
		}
		return true;
	}
	if (!blk_put(csiphy, "CSIPHY", 0x814, lane_enable, true) || !blk_put(csiphy, "CSIPHY", 0x818, 0x01, true) ||
	    !blk_put(csiphy, "CSIPHY", 0x81c, cphy ? 0x52 : 0x02, true)) {
		return false;
	}
	wr(csiphy + 0x800, 0x03);
	spin_us(1);
	wr(csiphy + 0x800, cphy ? 0x0e : 0x02);
	return true;
}

/* D-PHY: csiphy_2ph_v1_2_1_reg (SM7325) or csiphy_2ph_v1_2_3_reg (SM7435) */
static bool
csiphy_dphy(unsigned settle)
{
	static const uint32_t lanes[5][2] = {           /* each lane position's two blocks: data lane 0, the clock lane, data lanes 1, 2, 3 */
		{ 0x000, 0x900 }, { 0x700, 0xc80 }, { 0x200, 0xa00 }, { 0x400, 0xb00 }, { 0x600, 0xc00 },
	};

	if (IS_SM7435()) {
		for (unsigned l = 0; l < 5; l++) {
			uint32_t b = lanes[l][0];
			bool clock = l == 1;

			if (!blk_put(csiphy, "CSIPHY", b + 0x30, 0x00, true) || !blk_put(csiphy, "CSIPHY", b + 0x24, 0x00, true) ||
			    (clock && !blk_put(csiphy, "CSIPHY", b + 0x28, 0x04, true)) ||
			    !blk_put(csiphy, "CSIPHY", b + 0x00, clock ? 0x80 : 0x8d, true) ||
			    (clock && !blk_put(csiphy, "CSIPHY", b + 0x0c, 0xa5, true)) ||
			    !blk_put(csiphy, "CSIPHY", b + 0x38, clock ? 0x1f : 0xfe, true) ||
			    !blk_put(csiphy, "CSIPHY", b + 0x2c, 0x01, true) || !blk_put(csiphy, "CSIPHY", b + 0x34, 0x0f, true) ||
			    !blk_put(csiphy, "CSIPHY", b + 0x10, 0x52, true) || !blk_put(csiphy, "CSIPHY", b + 0x1c, 0x0a, true) ||
			    !blk_put(csiphy, "CSIPHY", b + 0x14, 0x60, true) || !blk_put(csiphy, "CSIPHY", b + 0x3c, 0xb8, true) ||
			    !blk_put(csiphy, "CSIPHY", b + 0x04, 0x0c, true) || !blk_put(csiphy, "CSIPHY", b + 0x20, 0x00, true) ||
			    !blk_put(csiphy, "CSIPHY", b + 0x08, settle & 0xff, true) ||
			    !blk_put(csiphy, "CSIPHY", 0x800, 0x02, true)) {
				return false;
			}
		}
		return true;
	}

	for (unsigned l = 0; l < 5; l++) {
		uint32_t b = lanes[l][0], m = lanes[l][1];
		bool clock = l == 1;

		if (!blk_put(csiphy, "CSIPHY", b + 0x30, 0x00, true) || !blk_put(csiphy, "CSIPHY", m + 0x0, 0x05, true) ||
		    !blk_put(csiphy, "CSIPHY", m + 0x8, 0x10, true) || !blk_put(csiphy, "CSIPHY", m + 0x4, 0x00, true) ||
		    !blk_put(csiphy, "CSIPHY", m + 0x4, 0x07, true) || !blk_put(csiphy, "CSIPHY", b + 0x04, 0x0c, true) ||
		    !blk_put(csiphy, "CSIPHY", b + 0x2c, 0x01, true) || !blk_put(csiphy, "CSIPHY", b + 0x34, 0x07, true) ||
		    !blk_put(csiphy, "CSIPHY", b + 0x10, 0x02, true) || !blk_put(csiphy, "CSIPHY", b + 0x1c, 0x08, true) ||
		    !blk_put(csiphy, "CSIPHY", b + 0x3c, 0xb8, true) || !blk_put(csiphy, "CSIPHY", b + 0x08, settle & 0xff, true) ||
		    !blk_put(csiphy, "CSIPHY", b + 0x00, clock ? 0x80 : 0x8d, true) ||
		    (clock && !blk_put(csiphy, "CSIPHY", b + 0x0c, 0xa5, true)) ||
		    !blk_put(csiphy, "CSIPHY", b + 0x38, clock ? 0x1f : 0xfe, true) || !blk_put(csiphy, "CSIPHY", b + 0x14, 0x60, true) ||
		    (clock && !blk_put(csiphy, "CSIPHY", b + 0x28, 0x04, true)) || !blk_put(csiphy, "CSIPHY", 0x800, 0x02, true) ||
		    !blk_put(csiphy, "CSIPHY", 0x884, 0x01, true)) {
			return false;
		}
	}
	return true;
}

/*
 * C-PHY: csiphy_3ph_v1_2_1_reg, every trio position (three), then cam_csiphy_cphy_data_rate_config()'s
 * deltas of data_rate_delta_table_1_2_1 for the first rate that covers this one (its rows go up to
 * 2.5, 3.5 and 4.5 Gsym/s a trio, 2.28 bits a symbol).
 */
static bool
csiphy_cphy(unsigned settle, uint64_t bits_per_trio)
{
	static const uint32_t trios[3][2] = { { 0x100, 0x980 }, { 0x300, 0xa80 }, { 0x500, 0xb80 } };
	static const struct {
		uint64_t        bandwidth;
		uint8_t         r144, r164, r16c, rb4;  /* (rb4: 0 for none) */
	} rates[3] = {
		{ 5700000000ull, 0x32, 0x0b, 0x25, 0 }, { 7980000000ull, 0xb2, 0x33, 0x1d, 0x03 }, { 10260000000ull, 0xb2, 0x33, 0x25, 0x02 },
	};
	unsigned r = 0;

	if (IS_SM7435()) {
		uint32_t rate_reg = bits_per_trio > 6840000000ull ? 0x04 : 0x08;

		for (unsigned t = 0; t < 3; t++) {
			uint32_t b = trios[t][0], m = trios[t][1];

			if (!blk_put(csiphy, "CSIPHY", m + 0x10, 0x08, true) || !blk_put(csiphy, "CSIPHY", m + 0x14, 0x08, true) ||
			    !blk_put(csiphy, "CSIPHY", m + 0x18, 0x1a, true) || !blk_put(csiphy, "CSIPHY", m + 0x0c, 0xaf, true)) {
				return false;
			}
			spin_us(100);
			if (!blk_put(csiphy, "CSIPHY", b + 0x68, 0x80, true) || !blk_put(csiphy, "CSIPHY", b + 0x6c, 0x06, true) ||
			    !blk_put(csiphy, "CSIPHY", b + 0x5c, 0x56, true) || !blk_put(csiphy, "CSIPHY", b + 0x04, 0x06, true) ||
			    !blk_put(csiphy, "CSIPHY", b + 0x0c, settle & 0xff, true) ||
			    !blk_put(csiphy, "CSIPHY", b + 0x08, (settle >> 8) & 0xff, true) ||
			    !blk_put(csiphy, "CSIPHY", b + 0x14, 0x20, true) || !blk_put(csiphy, "CSIPHY", b + 0x50, 0x00, true) ||
			    !blk_put(csiphy, "CSIPHY", b + 0x88, 0x00, true) || !blk_put(csiphy, "CSIPHY", b + 0x8c, 0x7f, true) ||
			    !blk_put(csiphy, "CSIPHY", b + 0x90, 0x7f, true) || !blk_put(csiphy, "CSIPHY", b + 0x18, 0x3e, true) ||
			    !blk_put(csiphy, "CSIPHY", b + 0x1c, 0x41, true) || !blk_put(csiphy, "CSIPHY", b + 0x20, 0x41, true) ||
			    !blk_put(csiphy, "CSIPHY", b + 0x24, 0x7f, true) || !blk_put(csiphy, "CSIPHY", b + 0x28, 0x00, true) ||
			    !blk_put(csiphy, "CSIPHY", b + 0x2c, 0x00, true) || !blk_put(csiphy, "CSIPHY", b + 0x44, 0xb2, true) ||
			    !blk_put(csiphy, "CSIPHY", b + 0x60, 0x02, true) || !blk_put(csiphy, "CSIPHY", b + 0xcc, 0x41, true) ||
			    !blk_put(csiphy, "CSIPHY", b + 0x64, 0x33, true) || !blk_put(csiphy, "CSIPHY", b + 0xdc, 0x50, true) ||
			    !blk_put(csiphy, "CSIPHY", m + 0x04, 0x20, true) || !blk_put(csiphy, "CSIPHY", m + 0x08, 0x05, true) ||
			    !blk_put(csiphy, "CSIPHY", m + 0x00, 0x61, true) || !blk_put(csiphy, "CSIPHY", m + 0x30, 0x01, true) ||
			    !blk_put(csiphy, "CSIPHY", m + 0x34, rate_reg, true)) {
				return false;
			}
			spin_us(10);
		}
		/* Apply common C-PHY control once after all three trios are configured. */
		if (!blk_put(csiphy, "CSIPHY", 0x800, 0x0e, true) || !blk_put(csiphy, "CSIPHY", 0x884, 0x00, true) ||
		    !blk_put(csiphy, "CSIPHY", 0x88c, 0x0c, true)) {
			return false;
		}
		say("camera: CSIPHY %u: v1.2.3-n16 C-PHY configured (rate_reg=%#x for %llu bit/s a trio)\n",
		    hw->csiphy, rate_reg, bits_per_trio);
		return true;
	}
	for (unsigned t = 0; t < 3; t++) {
		uint32_t b = trios[t][0], m = trios[t][1];

		if (!blk_put(csiphy, "CSIPHY", m + 0x10, 0x00, true) || !blk_put(csiphy, "CSIPHY", m + 0x14, 0x00, true) ||
		    !blk_put(csiphy, "CSIPHY", m + 0x18, 0x00, true) || !blk_put(csiphy, "CSIPHY", m + 0x10, 0x08, true) ||
		    !blk_put(csiphy, "CSIPHY", m + 0x14, 0x08, true) || !blk_put(csiphy, "CSIPHY", m + 0x18, 0x1a, true) ||
		    !blk_put(csiphy, "CSIPHY", m + 0x0c, 0xaf, true)) {
			return false;
		}
		spin_us(1);
		if (!blk_put(csiphy, "CSIPHY", b + 0x5c, 0x46, true) || !blk_put(csiphy, "CSIPHY", b + 0x68, 0xa0, true) ||
		    !blk_put(csiphy, "CSIPHY", b + 0x04, 0x06, true) || !blk_put(csiphy, "CSIPHY", b + 0x0c, settle & 0xff, true) ||
		    !blk_put(csiphy, "CSIPHY", b + 0x08, (settle >> 8) & 0xff, true) || !blk_put(csiphy, "CSIPHY", b + 0x14, 0x20, true) ||
		    !blk_put(csiphy, "CSIPHY", b + 0x50, 0x00, true) || !blk_put(csiphy, "CSIPHY", b + 0x88, 0x00, true) ||
		    !blk_put(csiphy, "CSIPHY", b + 0x8c, 0x7f, true) || !blk_put(csiphy, "CSIPHY", b + 0x90, 0x7f, true) ||
		    !blk_put(csiphy, "CSIPHY", b + 0x18, 0x3e, true) || !blk_put(csiphy, "CSIPHY", b + 0x1c, 0x41, true) ||
		    !blk_put(csiphy, "CSIPHY", b + 0x20, 0x41, true) || !blk_put(csiphy, "CSIPHY", b + 0x24, 0x7f, true) ||
		    !blk_put(csiphy, "CSIPHY", b + 0x28, 0x00, true) || !blk_put(csiphy, "CSIPHY", b + 0x2c, 0x00, true) ||
		    !blk_put(csiphy, "CSIPHY", b + 0x60, 0x02, true) || !blk_put(csiphy, "CSIPHY", b + 0xcc, 0x41, true) ||
		    !blk_put(csiphy, "CSIPHY", b + 0xdc, 0x50, true) || !blk_put(csiphy, "CSIPHY", m + 0x04, 0x20, true) ||
		    !blk_put(csiphy, "CSIPHY", m + 0x08, 0x05, true) || !blk_put(csiphy, "CSIPHY", m + 0x00, 0x60, true) ||
		    !blk_put(csiphy, "CSIPHY", m + 0x2c, 0x35, true) || !blk_put(csiphy, "CSIPHY", m + 0x30, 0x01, true) ||
		    !blk_put(csiphy, "CSIPHY", 0x800, 0x0e, true) || !blk_put(csiphy, "CSIPHY", 0x884, 0x01, true)) {
			return false;
		}
	}
	while (r < 2 && bits_per_trio > rates[r].bandwidth) {
		r++;
	}
	for (unsigned t = 0; t < 3; t++) {
		uint32_t b = trios[t][0], m = trios[t][1];

		if (!blk_put(csiphy, "CSIPHY", b + 0x44, rates[r].r144, true) || !blk_put(csiphy, "CSIPHY", b + 0x64, rates[r].r164, true) ||
		    !blk_put(csiphy, "CSIPHY", b + 0x6c, rates[r].r16c, true) ||
		    (rates[r].rb4 != 0 && !blk_put(csiphy, "CSIPHY", m + 0x34, rates[r].rb4, true))) {
			return false;
		}
		if (rates[r].rb4 != 0) {
			spin_us(1);
		}
	}
	say("camera: CSIPHY %u: C-PHY rate row %u (up to %llu bit/s a trio) for %llu\n", hw->csiphy, r, rates[r].bandwidth, bits_per_trio);
	return true;
}

/* cam_csiphy_reset(), then the configuration for `lanes' lanes (trios) of the lane assignment, and the interrupt masks. */
static bool
csiphy_up(unsigned lanes, bool cphy, uint32_t lane_assign, unsigned settle, uint64_t bits_per_lane)
{
	static const uint8_t irq_masks[11] = { 0xff, 0xff, 0xfb, 0xff, 0x7f, 0xff, 0xff, 0xef, 0xff, 0xff, 0xff };
	uint32_t lane_enable = 0;

	/* cam_csiphy_get_lane_enable(): D-PHY data lane n at bit 2n, the clock lane at 7; C-PHY trio n at bit 2n + 1 */
	for (unsigned l = 0; l < lanes; l++, lane_assign >>= 4) {
		unsigned n = lane_assign & 0xf;

		if (n > (cphy ? 2u : 3u)) {
			give_up("a lane assignment not known here");
			return false;
		}
		lane_enable |= cphy ? 1u << (2 * n + 1) : 1u << (2 * n) | 0x80u;
	}
	wr(csiphy + 0x814, 0x00);
	spin_us(5);
	wr(csiphy + 0x818, 0x00);
	wr(csiphy + 0x81c, 0x00);
	wr(csiphy + 0x800, 0x01);
	spin_us(1);
	wr(csiphy + 0x800, 0x00);
	csiphy_running = true;
	if (!csiphy_common(lane_enable, cphy) || !(cphy ? csiphy_cphy(settle, bits_per_lane) : csiphy_dphy(settle))) {
		return false;
	}
	for (unsigned i = 0; i < 11; i++) {
		wr(csiphy + 0x82c + 4 * i, irq_masks[i]);
		wr(csiphy + 0x858 + 4 * i, 0xff);
	}
	wr(csiphy + 0x828, 0x1);
	wr(csiphy + 0x828, 0x0);
	say("camera: CSIPHY %u configured: %u %s (lanes enabled %#x), settle count %u\n", hw->csiphy, lanes, cphy ? "trio(s), C-PHY" :
	    "lane(s), D-PHY", lane_enable, settle);
	return true;
}

static void
show_csiphy(const char *when)
{
	char line[200];
	int at = snprintf(line, sizeof(line), "camera: CSIPHY %u %s, interrupt status:", hw->csiphy, when);

	for (unsigned i = 0; i < 11 && at < (int)sizeof(line) - 6; i++) {
		at += snprintf(line + at, sizeof(line) - (size_t)at, " %02x", rd(csiphy + 0x8b0 + 4 * i) & 0xff);
	}
	say("%s\n", line);
	if (IS_SM7435()) {
		say("camera: CSIPHY %u %s, common: 800=%#x 814=%#x 818=%#x 81c=%#x 884=%#x 88c=%#x; "
		    "trio0=%#x/%#x/%#x/%#x trio1=%#x/%#x/%#x/%#x trio2=%#x/%#x/%#x/%#x\n",
		    hw->csiphy, when,
		    rd(csiphy + 0x800), rd(csiphy + 0x814), rd(csiphy + 0x818),
		    rd(csiphy + 0x81c), rd(csiphy + 0x884), rd(csiphy + 0x88c),
		    rd(csiphy + 0x108), rd(csiphy + 0x10c), rd(csiphy + 0x980), rd(csiphy + 0x9b4),
		    rd(csiphy + 0x308), rd(csiphy + 0x30c), rd(csiphy + 0xa80), rd(csiphy + 0xab4),
		    rd(csiphy + 0x508), rd(csiphy + 0x50c), rd(csiphy + 0xb80), rd(csiphy + 0xbb4));
	}
}

static void
csiphy_down(void)
{
	if (!csiphy_running) {
		return;
	}
	wr(csiphy + 0x814, 0x00);
	spin_us(5);
	wr(csiphy + 0x818, 0x00);
	wr(csiphy + 0x81c, 0x00);
	wr(csiphy + 0x800, 0x01);
	spin_us(1);
	wr(csiphy + 0x800, 0x00);
	csiphy_running = false;
}

/*
 * The exposure. The OV02B10's module file has a table that sets it (page 1: analog gain 0x22, the
 * frame's extra lines 0x14/0x15, the exposure in lines 0x0e/0x0f, 0x9b, then 0xfe = 2 to apply it;
 * "holdon" here), written as Android's camera stack writes its first one; the S5KHM2SD's starts as
 * its tables leave it. Boot-args for a look in other light, written the sensor's way: cam_shutter=
 * LINES, cam_gain=N (OV02B10: 0x22, 16 is 1x; S5KHM2SD: 0x0204, 32 is 1x), cam_vblank=LINES (the
 * frame that much longer: OV02B10 0x14/0x15; S5KHM2SD 0x0340, the frame length, by as many lines),
 * the S5KHM2SD's between its group hold on and off (0x0104, its "holdon"/"holdoff" tables). The
 * other two sensors (the S5K4H7 has the SMIA registers too) start as their tables leave them; the
 * boot-args are for the macro and the wide one.
 */
static bool
sensor_write(uint16_t address, uint16_t value, bool sixteen)
{
	uint8_t out[4] = { (uint8_t)(address >> 8), (uint8_t)address, (uint8_t)(value >> 8), (uint8_t)value };

	if (hw->regs == REGS_OV_PAGED) {
		out[0] = (uint8_t)address;
		out[1] = (uint8_t)value;
		return i2c_transfer(&cci_bus, sensor_address(), out, 2, NULL, 0);
	}
	return sixteen ? i2c_transfer(&cci_bus, sensor_address(), out, 4, NULL, 0) :
	       i2c_transfer(&cci_bus, sensor_address(), (uint8_t[]){ out[0], out[1], out[3] }, 3, NULL, 0);
}

static int
sensor_read_byte(uint16_t address)
{
	uint8_t out[2] = { (uint8_t)(address >> 8), (uint8_t)address }, in = 0;

	if (!i2c_transfer(&cci_bus, sensor_address(), out, 2, &in, 1)) {
		return -1;
	}
	return (int)in;
}

static void
show_sensor_state(const char *when)
{
	if (hw->regs != REGS_OV16 || broken) {
		return;
	}
	int s100 = sensor_read_byte(0x0100);
	int s3208 = sensor_read_byte(0x3208);
	int e0 = sensor_read_byte(0x3500), e1 = sensor_read_byte(0x3501), e2 = sensor_read_byte(0x3502);
	int g0 = sensor_read_byte(0x3508), g1 = sensor_read_byte(0x3509);
	int v0 = sensor_read_byte(0x380e), v1 = sensor_read_byte(0x380f);
	say("camera: sensor %s %s: 0x0100=%d 0x3208=%d exp=%02x%02x%02x gain=%02x%02x vts=%02x%02x\n",
	    hw->name, when, s100, s3208,
	    e0 < 0 ? 0xff : e0, e1 < 0 ? 0xff : e1, e2 < 0 ? 0xff : e2,
	    g0 < 0 ? 0xff : g0, g1 < 0 ? 0xff : g1,
	    v0 < 0 ? 0xff : v0, v1 < 0 ? 0xff : v1);
}

/*
 * The wide camera's lens: a voice-coil motor driven by a Dongwoon DW9800 on the sensor's own I2C at
 * 0x0c (the module file's actuatorDriver, "<phone>_sunny_s5khm2sd_dw9800_wide"), powered by the
 * PM8350C's L9 (the device tree's actuator0: cam_vaf at 2.8 V, a regulator the SD card's slot has as
 * its vdd too; RPMh's "ldoc9"). The module file's initialisation, as it is: 0x02 = 0x01 (power down),
 * 0x02 = 0x00 and 1 ms, 0x02 = 0x02 (ring control), 0x06 = 0x40 (SAC3), 0x07 = 0x07 (its timing), the
 * position 0x190 and 20 ms, then 0x12c. The position is ten bits, 0x03 (the high two) and 0x04 written
 * together (its registerParam). Those registers only are written. A sensor without focus-motor has a
 * fixed lens. When the motor does not answer, its supply (the sensor node's focus-supply) is switched
 * on (and back off at the end) and it is asked again; at the end the lens is let down to 0 and the chip
 * powered down.
 */
#define AF_ADDRESS              0x0c
#define AF_CONTROL              0x02            /* [0] power down, [1] ring control */
#define AF_POSITION             0x03            /* and 0x04: ten bits */
#define AF_MODE                 0x06
#define AF_TIMING               0x07
#define VRM_VOLTAGE             0x0             /* an RPMh VRM resource's registers (rpmh-regulator.c) */
#define VRM_ENABLE              0x4
#define VRM_MODE                0x8
#define VRM_MODE_HPM            7               /* a PMIC5 LDO's high power mode */

static bool vaf_voted;                  /* a vote of ours on the lens motor's supply was sent: to be given back */
static uint32_t vaf_at;                 /* ... to that resource (the sensor's then: another may be chosen before it is given back) */
static const char *vaf_name;
static uint32_t af_position = HAKIOS_CAMERA_NO_FOCUS;

/* (a look, for now: what the LDOs say after the motor does something; said only when not all is well) */
static void
af_look(const char *when)
{
	if (IS_SM7435()) {
		return;         /* Garnet uses WL2866D, not PM8008i */
	}
	for (unsigned n = 1; n <= PM8008_LDOS; n++) {
		uint8_t status = 0;

		if (ldo_switched[n] && pm8008_get(PM8008_REGULATORS, (uint16_t)(LDO_BASE(n) + LDO_STATUS1), &status, 1) &&
		    (status & 0xb8) != 0x80) {
			say("camera: %s: PM8008i LDO%u status 0x%02x\n", when, n, status);
		}
	}
}

static bool
af_write(uint8_t reg, uint16_t value)
{
	uint8_t out[3] = { reg, (uint8_t)value, 0 };

	if (reg != AF_CONTROL && reg != AF_POSITION && reg != AF_MODE && reg != AF_TIMING) {
		return false;
	}
	if (reg == AF_POSITION) {
		out[1] = (uint8_t)(value >> 8 & 3);
		out[2] = (uint8_t)value;
	}
	return i2c_transfer(&cci_bus, AF_ADDRESS, out, reg == AF_POSITION ? 3 : 2, NULL, 0);
}

/*
 * The lens motor's supply (the sensor node's focus-supply) on in high power mode, or given back: its enable,
 * mode and voltage each back to 0, no request of ours, as the rails are given back. True: RPMh has said done.
 * The vote is marked (vaf_voted) once it was sent, answered or not, and the mark goes only when RPMh has said
 * done to its withdrawal: af_down() asks again, at the latest at the run's end.
 */
static bool
vaf(bool on)
{
	const struct hakios_camera_sensor *wired = &hakios_board()->cameras.sensors[hw_index];
	uint16_t levels[1];
	unsigned count;
	uint32_t base, addresses[3], values[3];
	enum rpmh_sent sent;

	if (!on) {
		if (!vaf_voted) {
			return true;    /* (nothing of ours to give back) */
		}
		base = vaf_at;
		addresses[0] = base + VRM_ENABLE;
		addresses[1] = base + VRM_MODE;
		addresses[2] = base + VRM_VOLTAGE;
		values[0] = values[1] = values[2] = 0;
	} else {
		if (wired->focus_supply[0] == 0) {
			say("camera: the board names no supply for the lens motor (focus-supply)\n");
			return false;
		}
		if ((base = rpmh_resource(wired->focus_supply, levels, 1, &count)) == 0) {
			say("camera: RPMh has no %s (the lens motor's supply)\n", wired->focus_supply);
			return false;
		}
		addresses[0] = base + VRM_VOLTAGE;
		values[0] = wired->focus_mv;
		addresses[1] = base + VRM_MODE;
		values[1] = VRM_MODE_HPM;
		addresses[2] = base + VRM_ENABLE;
		values[2] = 1;
	}
	if (!leaving) {
		hakios_rpmh_lock();
	}
	sent = rpmh_write(3, addresses, values);
	if (!leaving) {
		hakios_rpmh_unlock();
	}
	if (on && sent != RPMH_NOT_SENT) {
		vaf_voted = true;
		vaf_at = base;
		vaf_name = wired->focus_supply;
	} else if (!on && sent == RPMH_DONE) {
		vaf_voted = false;
	}
	if (on) {
		say("camera: RPMh %s %s (%#x) on, %u mV\n", sent == RPMH_DONE ? "took" : sent == RPMH_NOT_SENT ? "WAS NOT ASKED FOR" :
		    "DID NOT SAY IT TOOK", wired->focus_supply, base, wired->focus_mv);
	} else {
		say("camera: RPMh %s %s (%#x) given back%s\n", sent == RPMH_DONE ? "took" : sent == RPMH_NOT_SENT ? "WAS NOT ASKED FOR" :
		    "DID NOT SAY IT TOOK", vaf_name, base, vaf_voted ? ": to be asked again" : "");
	}
	return sent == RPMH_DONE;
}

static void
af_up(bool sensor_frames)
{
	af_position = HAKIOS_CAMERA_NO_FOCUS;
	if (!hw->focus_motor || !sensor_frames) {
		return;
	}
	if (!af_write(AF_CONTROL, 0x01)) {
		say("camera: the lens motor (DW9800 at 0x0c) does not answer: its supply on\n");
		if (!vaf(true)) {
			(void)vaf(false);       /* (sent but not answered, it may be in force: given back; nothing when it was not sent) */
			return;
		}
		wait_ms(2);
		af_look("the lens motor's supply on");
		if (!af_write(AF_CONTROL, 0x01)) {
			say("camera: the lens motor does not answer with its supply on either: no focus in this session\n");
			(void)vaf(false);
			return;
		}
	}
	if (!af_write(AF_CONTROL, 0x00)) {
		goto failed;
	}
	wait_ms(1);
	if (!af_write(AF_CONTROL, 0x02) || !af_write(AF_MODE, 0x40) || !af_write(AF_TIMING, IS_SM7435() ? 0x06 : 0x07) || !af_write(AF_POSITION, 0x190)) {
		goto failed;
	}
	wait_ms(20);
	if (!af_write(AF_POSITION, 0x12c)) {
		goto failed;
	}
	af_position = 0x12c;
	af_look("the lens motor initialised");
	say("camera: the lens motor (DW9800) is up, the lens at %u\n", af_position);
	return;
failed:
	say("camera: the lens motor stopped answering during its initialisation: no focus in this session\n");
}

static void
af_move(uint32_t position)
{
	if (af_position == HAKIOS_CAMERA_NO_FOCUS) {
		return;
	}
	position = position > 1023 ? 1023 : position;
	if (position != af_position && af_write(AF_POSITION, (uint16_t)position)) {
		char when[48];

		snprintf(when, sizeof(when), "the lens from %u to %u", af_position, position);
		af_position = position;
		af_look(when);
	}
}

static void
af_down(void)
{
	if (af_position != HAKIOS_CAMERA_NO_FOCUS) {
		/* down in steps, not to knock the lens against its stop */
		while (af_position > 0) {
			uint32_t was = af_position;

			af_move(af_position > 48 ? af_position - 48 : 0);
			if (af_position == was) {
				break;
			}
			wait_ms(10);
		}
		(void)af_write(AF_CONTROL, 0x01);
		af_position = HAKIOS_CAMERA_NO_FOCUS;
	}
	if (vaf_voted) {
		(void)vaf(false);
	}
}

static bool
exposure(const struct ctab_mode *mode)
{
	uint32_t shutter = 0, gain = 0, vblank = 0;
	bool ok;

	(void)PE_parse_boot_argn("cam_shutter", &shutter, sizeof(shutter));
	(void)PE_parse_boot_argn("cam_gain", &gain, sizeof(gain));
	(void)PE_parse_boot_argn("cam_vblank", &vblank, sizeof(vblank));
	if (hw->regs == REGS_OV_PAGED && !sensor_table("holdon")) {
		return false;
	}
	if (shutter == 0 && gain == 0 && vblank == 0) {
		return true;
	}
	if (!hw->exposure) {
		say("camera: cam_shutter, cam_gain and cam_vblank have been tried on the OV02B10 and the S5KHM2SD: the %s one's "
		    "exposure is its tables'\n", hw->name);
		return true;
	}
	vblank = vblank > 0x3fff ? 0x3fff : vblank;
	if (shutter > mode->frame_length + vblank - 40) {
		shutter = mode->frame_length + vblank - 40;     /* (within the frame's lines, as the sensors want) */
	}
	if (hw->regs == REGS_OV_PAGED) {
		gain = gain > 0xf8 ? 0xf8 : gain;
		ok = sensor_write(0xfd, 0x01, false) && (vblank == 0 || (sensor_write(0x14, (uint16_t)(vblank >> 8), false) &&
		    sensor_write(0x15, (uint16_t)(vblank & 0xff), false))) && (shutter == 0 ||
		    (sensor_write(0x0e, (uint16_t)(shutter >> 8), false) && sensor_write(0x0f, (uint16_t)(shutter & 0xff), false))) &&
		    (gain == 0 || sensor_write(0x22, (uint16_t)gain, false)) && sensor_write(0xfe, 0x02, false) &&
		    sensor_write(0xfd, 0x00, false);
	} else {
		gain = gain > 0x1000 ? 0x1000 : gain;
		ok = sensor_table("holdon") && (vblank == 0 || sensor_write(0x0340, (uint16_t)(mode->frame_length + vblank), true)) &&
		    (shutter == 0 || sensor_write(0x0202, (uint16_t)shutter, true)) && (gain == 0 || sensor_write(0x0204, (uint16_t)gain, true)) &&
		    sensor_table("holdoff");
	}
	if (!ok) {
		give_up("a sensor write nobody acknowledged");
		return false;
	}
	say("camera: the exposure set to %u lines, gain %#x, %u extra lines a frame\n", shutter, gain, vblank);
	return true;
}

static void
capture_sensor(void)
{
	uint32_t width, height, stride, settle = 0, pattern = 0, wanted = 8, mode_n = ~0u;
	const struct ctab_mode *mode;
	struct cam_header *h;
	char res[8];
	uint64_t rate;

	if (!ctab_load()) {
		return;
	}
	/* the mode: cam_mode=N, or the one with the fewest pixels */
	if (!PE_parse_boot_argn("cam_mode", &mode_n, sizeof(mode_n)) || mode_n >= ctab->modes) {
		mode_n = 0;
		for (uint32_t m = 1; m < ctab->modes; m++) {
			if ((uint64_t)ctab_modes[m].width * ctab_modes[m].height <
			    (uint64_t)ctab_modes[mode_n].width * ctab_modes[mode_n].height) {
				mode_n = m;
			}
		}
	}
	mode = &ctab_modes[mode_n];
	snprintf(res, sizeof(res), "res%u", mode_n);
	width = mode->width;
	height = mode->height;
	stride = RAW10_STRIDE(width);
	rate = (uint64_t)mode->pixel_clock * 10 / (mode->lanes ? mode->lanes : 1);
	/* boot-arg cam_frames=N: how many frames are taken, 1 to 300 (default 8) */
	(void)PE_parse_boot_argn("cam_frames", &wanted, sizeof(wanted));
	wanted = wanted < 1 ? 1 : wanted > 300 ? 300 : wanted;
	if (!PE_parse_boot_argn("cam_settle", &settle, sizeof(settle)) || settle == 0) {
		settle = mode->settle;  /* (the module file's, for this mode) */
	}
	if (mode->lanes < 1 || mode->lanes > (mode->cphy ? 3u : 4u) || mode->data_type != RAW10_DT || width % 4 != 0) {
		say("camera: mode %u: %u lanes, data type %#x: not what this is written for\n", mode_n, mode->lanes, mode->data_type);
		return;
	}
	say("camera: mode %u: %ux%u, %u %s at %llu bit/s each, settle count %u\n", mode_n, width, height, mode->lanes,
	    mode->cphy ? "trio(s)" : "lane(s)", rate, settle);
	if (!frames_alloc(width, height, stride, 1)) {
		return;
	}
	if (!power_up() || !healthy() || !read_chip_id() || !sensor_table("init") || !sensor_table(res) || !healthy() ||
	    !titan_up() || !smmu_up() || !csid_reset() ||
	    !csid_config((int)hw->csiphy, mode->lanes, ctab->lane_assign & ((1u << (4 * mode->lanes)) - 1), 0, width, height,
	    mode->cphy != 0) || !ife_config(FRAME_ADDRESSES + CAM_HEADER_BYTES, stride * height, stride * height) ||
	    !csiphy_up(mode->lanes, mode->cphy != 0, ctab->lane_assign, settle, rate)) {
		csiphy_down();
		titan_down();
		return;
	}
	show_paths("configured");
	h = (struct cam_header *)frames;
	(void)PE_parse_boot_argn("cam_pattern", &pattern, sizeof(pattern));
	/*
	 * The picture's order is the one each sensor's module file gives its modes (resolutionData's
	 * colorFilterArrangement, in CamX's order: 0 BGGR, 1 GBRG, 2 GRBG, 3 RGGB -- camera.qcom.so's
	 * TranslateColorFilterArrangement turns it into Android's by the table 3, 2, 1, 0): the OV02B10's
	 * and the OV16A1Q's BGGR, the S5KHM2SD's and the S5K4H7's GRBG (components/camera/tools/camsensor.py lists it).
	 * Their greens are where a picture of a room has them (the sites of a cell that track each
	 * other); red against blue had been guessed from raw levels under a warm light, the other way
	 * round, and every picture had the two swapped. The OV02B10's own colour bars (cam_pattern=1)
	 * are still taken for GBRG, as before: the module file says nothing of them. A sensor whose
	 * module file has no colour bars (the wide one's and the ultra-wide's have none) gives its
	 * picture instead.
	 */
	uint32_t tpg_count = 0;
	const struct ctab_entry *tpgon = ctab_find("tpgon", &tpg_count);

	if (pattern && (tpgon == NULL || tpg_count == 0 || tpgon[0].address == 0)) {
		say("camera: cam_pattern=1: the %s sensor's module file has no colour bars of its own: its picture\n", hw->name);
		pattern = 0;
	}
	h->bayer = pattern ? hw->pattern_bayer : hw->bayer;
	if ((pattern == 0 || sensor_table("tpgon")) && sensor_table("on") && exposure(mode)) {
		/* frames one after the other into the two places, the last of `wanted' kept (the first ones come before the exposure) */
		for (unsigned ms = 0, done = 0; ms < 5000 && done < wanted; ms += 2) {
			sensor_delay(2000);
			uint32_t bus_st1 = IS_SM7435() ? TFE640_BUS_IRQ_STATUS0 : BUS_IRQ_STATUS1;
			uint32_t bus_clr1 = IS_SM7435() ? TFE640_BUS_IRQ_CLEAR0 : BUS_IRQ_CLEAR1;
			uint32_t bus_gclr = IS_SM7435() ? TFE640_BUS_IRQ_GLOBAL_CLEAR : BUS_IRQ_GLOBAL_CLEAR;
			uint32_t wm_done = IS_SM7435() ? TFE640_WM7_DONE : 1u;
			if (!(rd(ife + bus_st1) & wm_done)) {
				continue;
			}
			done++;
			if (done <= 3 || done == wanted) {
				say("camera: frame %u written, %u ms after the sensor was started\n", done, ms + 2);
			}
			blk_put(ife, "IFE", bus_clr1, wm_done, false);
			blk_put(ife, "IFE", bus_gclr, 1, false);
			if (done < wanted) {
				blk_put(ife, "IFE", IS_SM7435() ? TFE640_WM7_IMAGE_ADDR : WM0_IMAGE_ADDR,
				    (uint32_t)(FRAME_ADDRESSES + CAM_HEADER_BYTES + (uint64_t)(done & 1) * stride * height), false);
				blk_put(ife, "IFE", IS_SM7435() ? TFE640_REG_UPDATE : IFE_REG_UPDATE, 0x2, false);
			}
			h->frames = done < CAM_FRAMES ? done : CAM_FRAMES;
			h->last = (done - 1) & 1;
			if ((done & 7) == 0 && !healthy()) {
				break;
			}
		}
		show_paths("after the frames");
		show_csiphy("after the frames");
		(void)sensor_table("off");
	}
	smmu_faults();
	csiphy_down();
	titan_down();
	hakios_cache_flush(frames, frames + CAM_HEADER_BYTES + 256);
	const uint8_t *p = (const uint8_t *)(frames + CAM_HEADER_BYTES);
	say("camera: the frame's first bytes: %02x %02x %02x %02x %02x %02x %02x %02x %02x %02x ... (frames done: %u)\n", p[0], p[1], p[2],
	    p[3], p[4], p[5], p[6], p[7], p[8], p[9], h->frames);
	hakios_cache_clean(frames, frames + CAM_HEADER_BYTES);
}

/* ---- cam=5: the wide camera for Darwin (/dev/hakios-camera) ------------------------------------------- */

/*
 * The sensor's frames for a program (Darwin's camera stack in mediaserverd, libhakios-media.dylib), for
 * as long as it holds /dev/hakios-camera open (sys/board/camera.h): the sensor powered up and
 * streaming at the first read after the open, everything down again at the last close, after
 * IDLE_MS without a read, and on any fault (and then for the rest of the run). The sequence is
 * cam=4's. The frames go into three places in turn (kernel memory, mapped page by page through the
 * SMMU): one the IFE writes, one a read may be copying, one ready.
 *
 * Which place the IFE writes: at each start of frame (RDI 0's SOF, polled every millisecond) the
 * address of the place for the frame after it goes to the write master, which takes it at the next
 * SOF (the register update is latched there): a whole frame's time to give it in, not the blanking
 * between two frames. Should no address be waiting at an SOF (the write master's frame increment is
 * 0 here: it then writes the frame where the last one went, not past it), that frame is counted as
 * written over -- and the one before it, done while no address was waiting, is dropped rather than
 * given to a read that would copy it while it is written over (place_written()). The exposure the
 * program asks for is written between two frames, after the address, in the sensor's group hold; it
 * counts from the second frame after.
 *
 * A picture for the host (HAKIOS_CAMERA_KEEP: what the program made of a frame) goes into one
 * piece of memory the loader hands over after the run, as cam=3 and cam=4's frames do (the first generation's xl camera).
 */
#define RING                    3
#define PLACE_SPARE             (256u << 10)    /* room after each frame: some come longer than the mode's lines */
#define IDLE_MS                 1000
#define FRAME_TIMEOUT_MS        1500
#define EXPOSURE_MARGIN         40
#define GAIN_UNITY              (hw->gain_unity)
#define GAIN_MAX                (hw->gain_max)
#define FRAME_LINES_MAX         0xfff0
#define RDI0_SOF                (1u << 27)      /* IFE_IRQ_STATUS0 (cam_vfe_lite16x.h: sof_irq_mask of RDI 0) */
#define WM0_DONE                1u              /* BUS_IRQ_STATUS1 */

/* QUEUED: the address given for the next frame, which the IFE takes at the next SOF -- not a reader's to take meanwhile */
enum { PLACE_FREE, PLACE_WRITING, PLACE_READY, PLACE_READING, PLACE_QUEUED };

static LCK_GRP_DECLARE(darwin_lck_grp, "hakios-camera");
static LCK_MTX_DECLARE(darwin_lock, &darwin_lck_grp);
static struct {
	uint8_t         state;
	uint64_t        sequence, time;
	uint32_t        exposure_lines, gain, frame_lines;
} place[RING];
static vm_offset_t ring;
static uint64_t ring_bytes, ring_tables_bytes, ring_place_bytes;
static uint32_t ring_frame_bytes, darwin_odd_frames;
static const struct ctab_mode *darwin_mode;
static uint32_t darwin_mode_n, darwin_line_ns;
static volatile bool darwin_open, darwin_streaming, darwin_wanted;  /* open; frames coming; a read wants them */
#define DARWIN_OPEN_CHANNEL        ((void *)(uintptr_t)&darwin_open)  /* what a wait on darwin_open sleeps on: its address */
static uint64_t darwin_last_read, darwin_given, darwin_frames_done, darwin_writes_late;
/*
 * Reads copying out of the ring now (camdev_read, which copies with darwin_lock let go): the ring is not freed
 * under them. Darwin 27's cameracaptured, asking for another sensor while a frame was being read, had the ring
 * taken away mid-copy and the kernel stopped on the cache maintenance of a page no longer there.
 */
static uint32_t darwin_readers;
static struct { uint32_t lines, gain, frame_lines; bool pending; uint32_t focus; bool focus_pending; } darwin_ask;
static struct { uint32_t lines, gain, frame_lines; uint64_t from; } darwin_now, darwin_next;
/*
 * The longest frame the sensor may be making now: the length in force, or a longer one written since and not yet
 * seen to have taken over -- what "no frame in its time" is measured by. darwin_now changes at the second frame
 * after a write (when the exposure shows in the pictures), but a sensor given a longer frame in a frame's blanking
 * may stretch that very blanking: the frame of 0xfff0 lines any process may ask for (1.7 s in a mode of 1300 lines
 * at 30 frames a second) was measured by the 33 ms one before it, given up on after 1.5 s, and the camera was gone
 * for the rest of the run.
 */
static uint32_t darwin_longest_lines;
/*
 * What the frames are (boot-arg cam_pattern): 0 the sensor's picture; 1 colour bars -- the sensor's own,
 * where its module file has a table for them (Android's "testPatternData"), else the CSID's; 2 the
 * CSID's colour bars (no sensor at all). The wide camera's module file has no colour bars of the
 * sensor's (its one test pattern table is empty), so cam_pattern=1 gives it the CSID's.
 */
enum { SOURCE_SENSOR, SOURCE_SENSOR_PATTERN, SOURCE_CSID_TPG };
static int darwin_source = SOURCE_SENSOR;
/* HAKIOS_CAMERA_SENSOR: the sensor (and mode) to change to, taken between sessions */
static volatile unsigned darwin_switch_to;         /* 1 + the sensor's index; 0: none asked for */
static uint32_t darwin_switch_mode;
static bool darwin_start_failed;                   /* transient start failure: wake current reader with EIO, keep serving */

static uint64_t
darwin_ms(void)
{
	uint64_t ns;

	absolutetime_to_nanoseconds(mach_absolute_time(), &ns);
	return ns / NSEC_PER_MSEC;
}

/* exposure_lines, gain, frame_lines within what the sensor takes (frame_lines 0: the shortest that holds the exposure) */
static void
exposure_limits(uint32_t *lines, uint32_t *gain, uint32_t *frame_lines)
{
	uint32_t shortest = darwin_mode->frame_length;

	*gain = *gain < GAIN_UNITY ? GAIN_UNITY : *gain > GAIN_MAX ? GAIN_MAX : *gain;
	*lines = *lines < 4 ? 4 : *lines > FRAME_LINES_MAX - EXPOSURE_MARGIN ? FRAME_LINES_MAX - EXPOSURE_MARGIN : *lines;
	if (*frame_lines == 0) {
		*frame_lines = *lines + EXPOSURE_MARGIN > shortest ? *lines + EXPOSURE_MARGIN : shortest;
	}
	*frame_lines = *frame_lines < shortest ? shortest : *frame_lines > FRAME_LINES_MAX ? FRAME_LINES_MAX : *frame_lines;
	if (*lines > *frame_lines - EXPOSURE_MARGIN) {
		*lines = *frame_lines - EXPOSURE_MARGIN;
	}
}

/*
 * The exposure, gain and frame length, written the sensor's way in its group hold (its module file's
 * "holdon" and "holdoff" tables; the OV02B10's page 1 and its 0xfe = 2):
 *   SMIA      0x0340 frame length, 0x0202 coarse integration (lines), 0x0204 analog gain (32 is 1x)
 *   OV16A1Q   0x380e/0x380f frame length (VTS), 0x3500..0x3502 exposure (lines, 20 bits), 0x3508/0x3509
 *             gain (0x100 is 1x) -- the registers its tables set the first exposure in
 *   OV02B10   0x14/0x15 the frame's extra lines, 0x0e/0x0f exposure (lines), 0x22 gain (16 is 1x)
 */
/*
 * (a look, once a session) what a SMIA sensor says its frame is: FRAME_LENGTH_LINES 0x0340 and LINE_LENGTH_PCK
 * 0x0342 as it holds them, and its clock tree's dividers and multiplier (0x0300-0x030e) -- the wide camera's
 * 4000x3000 mode, 30 frames a second by its table, gave 17.5 (28.11): its line and frame at the table's pixel
 * clock of 933 MHz make 57 ms
 */
static void
smia_look(void)
{
	static const uint16_t regs[] = { 0x0340, 0x0342, 0x0300, 0x0302, 0x0304, 0x0306, 0x0308, 0x030a, 0x030c, 0x030e, 0x0202 };
	char line[256];
	size_t at = 0;

	if (hw->regs != REGS_SMIA) {
		return;
	}
	for (size_t i = 0; i < sizeof(regs) / sizeof(regs[0]); i++) {
		uint8_t where[2] = { (uint8_t)(regs[i] >> 8), (uint8_t)regs[i] }, v[2] = { 0, 0 };

		if (i2c_transfer(&cci_bus, sensor_address(), where, 2, v, 2)) {
			at += (size_t)snprintf(line + at, sizeof(line) - at, " %04x=%u", regs[i], (unsigned)(v[0] << 8 | v[1]));
		} else {
			at += (size_t)snprintf(line + at, sizeof(line) - at, " %04x=?", regs[i]);
		}
	}
	say("camera: the %s sensor's timing as it holds it:%s\n", hw->name, line);
}

static bool
exposure_write(uint32_t lines, uint32_t gain, uint32_t frame_lines)
{
	bool ok;

	switch (hw->regs) {
	case REGS_SMIA:
		ok = sensor_table("holdon") && sensor_write(0x0340, (uint16_t)frame_lines, true) && sensor_write(0x0202, (uint16_t)lines, true) &&
		    sensor_write(0x0204, (uint16_t)gain, true) && sensor_table("holdoff");
		break;
	case REGS_SMIA_SONY: {
		uint32_t sreg = 0;

		if (gain > hw->gain_unity) {
			uint32_t denom = (1024u * hw->gain_unity + gain / 2) / gain;

			sreg = denom < 1024u ? 1024u - denom : 0;
			if (sreg > 0x3c0u) {
				sreg = 0x3c0u;
			}
		}
		ok = sensor_table("holdon") && sensor_write(0x0340, (uint16_t)frame_lines, true) && sensor_write(0x0202, (uint16_t)lines, true) &&
		    sensor_write(0x0204, (uint16_t)sreg, true) && sensor_table("holdoff");
		break;
	}
	case REGS_OV16:
		ok = sensor_table("holdon") && sensor_write(0x380e, (uint16_t)(frame_lines >> 8), false) &&
		    sensor_write(0x380f, (uint16_t)(frame_lines & 0xff), false) && sensor_write(0x3500, (uint16_t)(lines >> 16 & 0xf), false) &&
		    sensor_write(0x3501, (uint16_t)(lines >> 8 & 0xff), false) && sensor_write(0x3502, (uint16_t)(lines & 0xff), false) &&
		    sensor_write(0x3508, (uint16_t)(gain >> 8 & 0x1f), false) && sensor_write(0x3509, (uint16_t)(gain & 0xff), false) &&
		    sensor_table("holdoff");
		break;
	default: {
		uint32_t extra = frame_lines - darwin_mode->frame_length;

		ok = sensor_write(0xfd, 0x01, false) && sensor_write(0x14, (uint16_t)(extra >> 8), false) &&
		    sensor_write(0x15, (uint16_t)(extra & 0xff), false) && sensor_write(0x0e, (uint16_t)(lines >> 8), false) &&
		    sensor_write(0x0f, (uint16_t)(lines & 0xff), false) && sensor_write(0x22, (uint16_t)gain, false) &&
		    sensor_write(0xfe, 0x02, false) && sensor_write(0xfd, 0x00, false);
		break;
	}
	}
	if (!ok) {
		give_up("a sensor write nobody acknowledged");
		return false;
	}
	return true;
}

static void
ring_free(void)
{
	lck_mtx_lock(&darwin_lock);
	while (darwin_readers > 0) {
		(void)msleep(&darwin_readers, &darwin_lock, PZERO, "hakios-camera-readers", NULL);
	}
	lck_mtx_unlock(&darwin_lock);
	if (page_tables != 0) {
		kmem_free(kernel_map, page_tables, ring_tables_bytes);
		page_tables = 0;
	}
	if (ring != 0) {
		kmem_free(kernel_map, ring, ring_bytes);
		ring = 0;
	}
	frames = 0;
	frames_bytes = 0;
}

static bool
ring_alloc(uint32_t frame_bytes)
{
	ring_frame_bytes = frame_bytes;
	ring_place_bytes = round_page(frame_bytes) + PLACE_SPARE;
	ring_bytes = RING * ring_place_bytes;
	if (kmem_alloc(kernel_map, &ring, ring_bytes, KMA_KOBJECT | KMA_ZERO | KMA_DATA, VM_KERN_MEMORY_IOKIT) != KERN_SUCCESS) {
		say("camera: no memory for %u frames (%llu KB)\n", RING, ring_bytes >> 10);
		ring = 0;
		return false;
	}
	hakios_cache_flush(ring, ring + ring_bytes);
	frames = ring;                  /* (what smmu_up() maps) */
	frames_bytes = ring_bytes;
	ring_tables_bytes = (2 + ((ring_bytes + 0x1fffff) >> 21)) * 4096;
	return true;
}

/* the sensor was sent its "on" in this session: its "off" is due at the end (not to a sensor a start left before it) */
static bool darwin_sensor_on;

/* The session's end, whatever ended it: the sensor's "off", the blocks, the supplies, the memory. */
static void
darwin_stop(const char *why)
{
	lck_mtx_lock(&darwin_lock);
	darwin_streaming = false;
	for (int i = 0; i < RING; i++) {
		place[i].state = PLACE_FREE;
	}
	lck_mtx_unlock(&darwin_lock);
	wakeup(&darwin_frames_done);
	if (!broken && darwin_sensor_on && darwin_source != SOURCE_CSID_TPG) {
		(void)sensor_table("off");
	}
	darwin_sensor_on = false;
	af_down();
	/* (only when the paths were set up: a start that failed before them -- a PMIC that did not answer -- has no CSID mapped) */
	if (csid_running || ife_running) {
		show_paths("at the end");
	}
	smmu_faults();
	csiphy_down();
	titan_down();
	power_down();
	ring_free();
	say("camera: the frames for Darwin stopped (%s): %llu done, %llu given, %llu written over\n", why, darwin_frames_done, darwin_given,
	    darwin_writes_late);
}

/*
 * The places at the IFE's end of a frame and at its start of one (darwin_lock held). `writing' is the place
 * the IFE writes in; `next' the one whose address it was given at the last SOF for the frame after (-1: none was
 * free, every other place a reader's). Without one the IFE writes the next frame where it wrote this one: so a
 * frame done then is dropped, not given to a reader who would copy it while it is written over, and a place a
 * reader holds is never taken back from it.
 */
static bool
place_written(int writing, int next)
{
	if (next < 0 || place[writing].state != PLACE_WRITING) {
		return false;
	}
	place[writing].state = PLACE_READY;
	place[writing].sequence = darwin_frames_done;
	place[writing].time = mach_absolute_time();
	place[writing].exposure_lines = darwin_now.lines;
	place[writing].gain = darwin_now.gain;
	place[writing].frame_lines = darwin_now.frame_lines;
	return true;
}

static void
place_started(int *writing, int *next)
{
	if (*next >= 0) {
		*writing = *next;       /* (the address given at the last SOF, taken at this one) */
		*next = -1;
	} else {
		darwin_writes_late++;   /* no address waiting: this frame goes where the last one went */
	}
	if (place[*writing].state != PLACE_READING) {
		place[*writing].state = PLACE_WRITING;
	}
	/* the address for the frame after this one, taken at the next SOF: a whole frame's time to give it in */
	for (int i = 0; i < RING; i++) {
		int c = (*writing + 1 + i) % RING;

		if (c != *writing && place[c].state != PLACE_READING && (*next < 0 || place[c].sequence < place[*next].sequence)) {
			*next = c;
		}
	}
	if (*next >= 0) {
		place[*next].state = PLACE_QUEUED;      /* (a reader that came now would read what the IFE writes over) */
	}
}

static const char *darwin_res(void);
static bool darwin_select(unsigned index, uint32_t mode_n);

/*
 * Dual-variant slot probe fallback (e.g. Garnet sensor@0: OV64B40 on POCO X6 5G vs S5KHP3 on Redmi Note 13 Pro 5G).
 * If the primary chip fails ID read and alt_chip is configured, switch sensors[hw_index] to alt_chip in place,
 * reload its firmware table and mode, re-size the DMA ring, and retry power_up() + read_chip_id().
 */
static bool
sensor_switch_alt(void)
{
	struct sensor_hw *cur = &sensors[hw_index];
	const struct chip *alt = NULL;

	if (cur->alt_chip == NULL) {
		return false;
	}
	for (unsigned c = 0; c < sizeof(chips) / sizeof(chips[0]); c++) {
		if (strcmp(chips[c].name, cur->alt_chip) == 0) {
			alt = &chips[c];
			break;
		}
	}
	if (alt == NULL) {
		return false;
	}
	say("camera: %s did not answer; trying alternate chip %s on slot %u\n", cur->name, alt->name, hw_index);
	power_down();
	snprintf(cur->name, sizeof(cur->name), "%s (%s)", cur->slot_name, alt->name);
	cur->tab = alt->tab;
	cur->chip = alt->name;
	cur->alt_chip = NULL;   /* avoid infinite fallback loop */
	cur->regs = alt->regs;
	cur->bayer = alt->bayer;
	cur->pattern_bayer = alt->pattern_bayer;
	cur->exposure = alt->exposure;
	cur->gain_unity = alt->gain_unity;
	cur->gain_max = alt->gain_max;
	if (!darwin_select(hw_index, ~0u)) {
		return false;
	}
	ring_free();
	if (!ring_alloc(RAW10_STRIDE(darwin_mode->width) * darwin_mode->height)) {
		return false;
	}
	return power_up() && healthy() && read_chip_id();
}

static bool
darwin_start(void)
{
	uint32_t lines, gain, frame_lines;

	darwin_frames_done = darwin_given = darwin_writes_late = 0;
	darwin_odd_frames = 0;
	if (!ring_alloc(RAW10_STRIDE(darwin_mode->width) * darwin_mode->height)) {
		return false;
	}
	if (darwin_source == SOURCE_CSID_TPG) {
		/* the CSID's colour bars in the mode's size, as cam=3 makes them: no sensor, no CSIPHY */
		if (!titan_up() || !smmu_up() || !csid_reset() ||
		    !csid_config(-1, 4, 0x3210, TPG_VC, darwin_mode->width, darwin_mode->height, false) ||
		    !ife_config(FRAME_ADDRESSES, ring_frame_bytes, 0) || !tpg_start()) {
			return false;
		}
		lck_mtx_lock(&darwin_lock);
		for (int i = 0; i < RING; i++) {
			place[i].state = PLACE_FREE;
			place[i].sequence = 0;            /* (numbered afresh: see the SOF's choice of the next place) */
		}
		place[0].state = PLACE_WRITING;
		lck_mtx_unlock(&darwin_lock);
		darwin_now.lines = darwin_next.lines = darwin_mode->frame_length - EXPOSURE_MARGIN;
		darwin_now.gain = darwin_next.gain = GAIN_UNITY;
		darwin_now.frame_lines = darwin_next.frame_lines = darwin_mode->frame_length;
		darwin_next.from = 0;
		say("camera: the frames for Darwin: the CSID's colour bars, %ux%u (no sensor)\n", darwin_mode->width, darwin_mode->height);
		return true;
	}
	if ((!power_up() || !healthy() || !read_chip_id()) && !sensor_switch_alt()) {
		return false;
	}
	if (!sensor_table("init") || !sensor_table(darwin_res()) || !healthy() ||
	    !titan_up() || !smmu_up() || !csid_reset() ||
	    !csid_config((int)hw->csiphy, darwin_mode->lanes, ctab->lane_assign & ((1u << (4 * darwin_mode->lanes)) - 1), 0, darwin_mode->width,
	    darwin_mode->height, darwin_mode->cphy != 0) || !ife_config(FRAME_ADDRESSES, ring_frame_bytes, 0) ||
	    !csiphy_up(darwin_mode->lanes, darwin_mode->cphy != 0, ctab->lane_assign, darwin_mode->settle,
	    (uint64_t)darwin_mode->pixel_clock * 10 / darwin_mode->lanes)) {
		return false;
	}
	if (darwin_source == SOURCE_SENSOR_PATTERN && !sensor_table("tpgon")) {
		return false;
	}
	lck_mtx_lock(&darwin_lock);
	for (int i = 0; i < RING; i++) {
		place[i].state = PLACE_FREE;
		place[i].sequence = 0;            /* (numbered afresh: see the SOF's choice of the next place) */
	}
	place[0].state = PLACE_WRITING;
	lines = darwin_ask.lines;
	gain = darwin_ask.gain;
	frame_lines = darwin_ask.frame_lines;
	darwin_ask.pending = false;
	lck_mtx_unlock(&darwin_lock);
	exposure_limits(&lines, &gain, &frame_lines);
	darwin_sensor_on = true;
	if (!sensor_table("on") || !exposure_write(lines, gain, frame_lines)) {
		return false;
	}
	af_up(darwin_source == SOURCE_SENSOR);
	darwin_now.lines = darwin_next.lines = lines;
	darwin_now.gain = darwin_next.gain = gain;
	darwin_now.frame_lines = darwin_next.frame_lines = frame_lines;
	darwin_next.from = 0;
	say("camera: the frames for Darwin: %s mode %u, %ux%u (%u-lane %s, phy %u), %u lines of %u ns; exposure %u lines, gain %#x, "
	    "frame %u lines\n", hw->name, darwin_mode_n, darwin_mode->width, darwin_mode->height, darwin_mode->lanes,
	    darwin_mode->cphy ? "C-PHY" : "D-PHY", hw->csiphy, darwin_mode->frame_length, darwin_line_ns, lines, gain, frame_lines);
	show_sensor_state("darwin started");
	show_paths("darwin started");
	return true;
}

/*
 * The sensor and mode of the last session that started: where serve_darwin() goes back to when another does not
 * start (with no fault: no memory for its frames, a table it has not), rather than give the camera up for the run.
 */
static bool darwin_started;
static unsigned darwin_started_sensor;
static uint32_t darwin_started_mode;

/* A session, until it ends; false when it did not start without a fault (everything is down again, nothing given up). */
static bool
darwin_session(void)
{
	int writing = 0, next = 0;      /* (place 0's address is the write master's from ife_config(): taken at the first SOF) */
	uint64_t last_frame;

	if (!darwin_start()) {
		darwin_stop("it did not start");
		return broken;
	}
	darwin_started = true;
	darwin_started_sensor = hw_index;
	darwin_started_mode = darwin_mode_n;
	darwin_longest_lines = darwin_now.frame_lines;
	last_frame = darwin_ms();
	const uint64_t session_start_ms = last_frame;
	unsigned tfe_sof_ev = 0, tfe_done_ev = 0, tfe_err_ev = 0;
	/* On SM7435 TFE640, RDI0 SOF (0x10) / EOF (0x20) / EPOCH0/1 (0x40/0x80) live in IRQ_STATUS1 (0x1850), not STATUS0. */
	const uint32_t top_st0 = IS_SM7435() ? TFE640_IRQ_STATUS1 : IFE_IRQ_STATUS0;
	const uint32_t top_clr0 = IS_SM7435() ? TFE640_IRQ_CLEAR1 : IFE_IRQ_CLEAR0;
	const uint32_t top_gclr = IS_SM7435() ? TFE640_IRQ_GLOBAL_CLEAR : IFE_IRQ_GLOBAL_CLEAR;
	const uint32_t sof_bit = IS_SM7435() ? TFE640_RDI0_SOF : RDI0_SOF;
	const uint32_t bus_st1 = IS_SM7435() ? TFE640_BUS_IRQ_STATUS0 : BUS_IRQ_STATUS1;
	const uint32_t bus_clr1 = IS_SM7435() ? TFE640_BUS_IRQ_CLEAR0 : BUS_IRQ_CLEAR1;
	const uint32_t bus_gclr = IS_SM7435() ? TFE640_BUS_IRQ_GLOBAL_CLEAR : BUS_IRQ_GLOBAL_CLEAR;
	const uint32_t done_bit = IS_SM7435() ? TFE640_WM7_DONE : WM0_DONE;
	const uint32_t wm_addr = IS_SM7435() ? TFE640_WM7_IMAGE_ADDR : WM0_IMAGE_ADDR;
	const uint32_t reg_upd = IS_SM7435() ? TFE640_REG_UPDATE : IFE_REG_UPDATE;
	const uint32_t csid_ping = IS_SM7435() ? CSID640_RDI0_BYTES_PING : CSID_RDI0_BYTES_PING;
	const uint32_t csid_pong = IS_SM7435() ? CSID640_RDI0_BYTES_PONG : CSID_RDI0_BYTES_PONG;

	if (IS_SM7435()) {
		blk_put(ife, "TFE", TFE640_IRQ_CLEAR0, 0xffffffff, false);
		blk_put(ife, "TFE", TFE640_IRQ_CLEAR1, 0xffffffff, false);
		blk_put(ife, "TFE", TFE640_IRQ_CLEAR2, 0xffffffff, false);
		blk_put(ife, "TFE", TFE640_IRQ_GLOBAL_CLEAR, 1, false);
		blk_put(ife, "TFE", TFE640_BUS_IRQ_CLEAR0, 0xffffffff, false);
		blk_put(ife, "TFE", TFE640_BUS_IRQ_CLEAR1, 0xffffffff, false);
		blk_put(ife, "TFE", TFE640_BUS_IRQ_GLOBAL_CLEAR, 1, false);
	} else {
		blk_put(ife, "IFE", top_clr0, 0xffffffff, false);
		blk_put(ife, "IFE", top_gclr, 1, false);
	}
	lck_mtx_lock(&darwin_lock);
	darwin_streaming = true;
	darwin_last_read = darwin_ms();
	lck_mtx_unlock(&darwin_lock);
	while (!broken && darwin_open && darwin_switch_to == 0) {
		uint32_t top, bus, top0_err = 0, bus1_st = 0;
		uint64_t now;

		wait_ms(1);
		now = darwin_ms();
		top = rd(ife + top_st0);
		bus = rd(ife + bus_st1);
		if (IS_SM7435()) {
			top0_err = rd(ife + TFE640_IRQ_STATUS0);
			bus1_st = rd(ife + TFE640_BUS_IRQ_STATUS1);
			if ((top0_err & TFE640_RDI0_ERR_MASK) && tfe_err_ev < 5) {
				tfe_err_ev++;
				say("camera: tfe640 err#%u +%llu ms: irq0=%#x irq1=%#x bus=%#x/%#x comp_err=%#x viol=%#x/%#x "
				    "wm7=%#x/%#x/%#x/%#x addr=%#x fsr=%#x bytes=%u/%u\n",
				    tfe_err_ev, (unsigned long long)(now - session_start_ms), top0_err, top, bus, bus1_st,
				    rd(ife + TFE640_BUS_COMP_ERROR), rd(ife + TFE640_BUS_IMG_SIZE_VIOL), rd(ife + TFE640_BUS_VIOLATION_STATUS),
				    rd(ife + TFE640_WM7_ADDR_STATUS0), rd(ife + TFE640_WM7_ADDR_STATUS1),
				    rd(ife + TFE640_WM7_ADDR_STATUS2), rd(ife + TFE640_WM7_ADDR_STATUS3),
				    rd(ife + TFE640_WM7_IMAGE_ADDR), smmu_context != 0 ? rd(smmu_context + 0x58) : 0u,
				    rd(csid + csid_ping), rd(csid + csid_pong));
				blk_put(ife, "TFE", TFE640_IRQ_CLEAR0, top0_err & TFE640_RDI0_ERR_MASK, false);
				blk_put(ife, "TFE", TFE640_IRQ_GLOBAL_CLEAR, 1, false);
			}
		}
		if (!(top & sof_bit) && !(bus & done_bit)) {
			/*
			 * (no frame for 1.5 s, or for two frames' time where Darwin asked for frames that long: a frame length
			 * any process may ask for is not to give the camera up for the rest of the run)
			 */
			if (now - last_frame > MAX(FRAME_TIMEOUT_MS,
			    2 * (uint64_t)darwin_longest_lines * darwin_line_ns / 1000000)) {
				if (darwin_source != SOURCE_CSID_TPG) {
					show_sensor_state("no frame");
				}
				show_paths("no frame");
				show_csiphy("no frame");
				smmu_faults();
				if (IS_SM7435() && frames != 0) {
					hakios_cache_flush(frames, frames + 4096);
					const uint8_t *p = (const uint8_t *)frames;
					unsigned nz = 0;
					for (unsigned i = 0; i < 4096; i++) {
						if (p[i] != 0) nz++;
					}
					say("camera: no frame DRAM[0]: %02x %02x %02x %02x %02x %02x %02x %02x (nz=%u/4096, sof=%u, done=%u, err=%u)\n",
					    p[0], p[1], p[2], p[3], p[4], p[5], p[6], p[7], nz, tfe_sof_ev, tfe_done_ev, tfe_err_ev);
				}
				give_up("no frame in its time");
				break;
			}
			if (now - darwin_last_read > IDLE_MS) {
				break;
			}
			continue;
		}
		blk_put(ife, "IFE", top_clr0, top & sof_bit, false);
		blk_put(ife, "IFE", top_gclr, 1, false);
		blk_put(ife, "IFE", bus_clr1, bus & done_bit, false);
		blk_put(ife, "IFE", bus_gclr, 1, false);
		lck_mtx_lock(&darwin_lock);
		if (bus & done_bit) {
			uint32_t ping = rd(csid + csid_ping), pong = rd(csid + csid_pong);
			uint32_t data = darwin_mode->width * 10 / 8 * darwin_mode->height;

			if (darwin_frames_done == 0) {
				say("camera: first frame written in %llu ms (%s, ping %u, pong %u, bus %#x)\n",
				    (unsigned long long)(now - last_frame), hw->name, ping, pong, bus);
				if (IS_SM7435() && frames != 0) {
					vm_offset_t slot_va = frames + (uint64_t)writing * ring_place_bytes;
					hakios_cache_flush(slot_va, slot_va + 4096);
					const uint8_t *p = (const uint8_t *)slot_va;
					unsigned nz = 0;
					for (unsigned i = 0; i < 4096; i++) {
						if (p[i] != 0) nz++;
					}
					say("camera: first frame DRAM[%d]: %02x %02x %02x %02x %02x %02x %02x %02x (nz=%u/4096, wm7=%#x/%#x)\n",
					    writing, p[0], p[1], p[2], p[3], p[4], p[5], p[6], p[7], nz,
					    rd(ife + TFE640_WM7_ADDR_STATUS0), rd(ife + TFE640_WM7_ADDR_STATUS2));
				}
			}
			if (IS_SM7435() && tfe_done_ev < 5) {
				tfe_done_ev++;
				say("camera: tfe640 done#%u +%llu ms: w=%d next=%d bus=%#x/%#x irq=%#x/%#x wm7=%#x/%#x bytes=%u/%u\n",
				    tfe_done_ev, (unsigned long long)(now - session_start_ms), writing, next, bus, bus1_st,
				    top0_err, top, rd(ife + TFE640_WM7_ADDR_STATUS0), rd(ife + TFE640_WM7_ADDR_STATUS2), ping, pong);
			}
			last_frame = now;
			darwin_frames_done++;
			{
				static uint64_t first_at, from_frame;
				uint64_t t = mach_absolute_time();

				if (darwin_frames_done <= 1 || first_at == 0) {
					first_at = t;
					from_frame = darwin_frames_done;
				} else if (darwin_frames_done - from_frame == 150) {
					uint64_t ns;

					absolutetime_to_nanoseconds(t - first_at, &ns);
					say("camera: 150 frames in %llu ms: one every %llu us\n", ns / 1000000, ns / 150000);
					first_at = t;
					from_frame = darwin_frames_done;
				}
			}
			if (darwin_frames_done == 60) {
				smia_look();
			}
			if ((ping != data || (pong != data && darwin_frames_done > 1)) && darwin_odd_frames++ < 8) {
				say("camera: frame %llu: the CSID counted %u and %u bytes (the mode's frame is %u)\n", darwin_frames_done, ping, pong,
				    data);
			}
			if (darwin_frames_done >= darwin_next.from && darwin_next.from != 0) {
				darwin_now = darwin_next;
				darwin_next.from = 0;
				darwin_longest_lines = darwin_now.frame_lines;  /* (the last written has taken over: none other is to come) */
			}
			(void)place_written(writing, next);
		}
		if (top & sof_bit) {
			place_started(&writing, &next);
			if (IS_SM7435()) {
				int target = next >= 0 ? next : writing;
				uint32_t target_iova = (uint32_t)(FRAME_ADDRESSES + (uint64_t)target * ring_place_bytes);
				blk_put(ife, "TFE", wm_addr, target_iova, false);
				blk_put(ife, "TFE", TFE640_WM7_FRAME_INC, ring_frame_bytes, false);
				blk_put(ife, "TFE", TFE640_WM7_CFG, TFE640_WM_CFG_FRAME_MODE, false);
				blk_put(ife, "TFE", reg_upd, 0x2, false);
				if (tfe_sof_ev < 5) {
					tfe_sof_ev++;
					say("camera: tfe640 sof#%u +%llu ms: w=%d next=%d target=%d iova=%#x irq=%#x/%#x bus=%#x/%#x "
					    "wm7=%#x/%#x/%#x/%#x bytes=%u/%u\n",
					    tfe_sof_ev, (unsigned long long)(now - session_start_ms), writing, next, target, target_iova,
					    top0_err, top, bus, bus1_st,
					    rd(ife + TFE640_WM7_ADDR_STATUS0), rd(ife + TFE640_WM7_ADDR_STATUS1),
					    rd(ife + TFE640_WM7_ADDR_STATUS2), rd(ife + TFE640_WM7_ADDR_STATUS3),
					    rd(csid + csid_ping), rd(csid + csid_pong));
				}
			} else if (next >= 0) {
				blk_put(ife, "IFE", wm_addr, (uint32_t)(FRAME_ADDRESSES + (uint64_t)next * ring_place_bytes), false);
				blk_put(ife, "IFE", reg_upd, 0x2, false);
			}
		}
		bool ask = (bus & done_bit) && darwin_ask.pending, focus = (bus & done_bit) && darwin_ask.focus_pending;
		uint32_t lines = darwin_ask.lines, gain = darwin_ask.gain, frame_lines = darwin_ask.frame_lines, position = darwin_ask.focus;

		darwin_ask.pending = darwin_ask.pending && !ask;
		darwin_ask.focus_pending = darwin_ask.focus_pending && !focus;
		lck_mtx_unlock(&darwin_lock);
		if (focus) {
			af_move(position);
		}
		if (bus & done_bit) {
			wakeup(&darwin_frames_done);
		}
		if (ask && darwin_source != SOURCE_CSID_TPG) {
			exposure_limits(&lines, &gain, &frame_lines);
			if (lines != darwin_now.lines || gain != darwin_now.gain || frame_lines != darwin_now.frame_lines) {
				if (!exposure_write(lines, gain, frame_lines)) {
					break;
				}
				darwin_next.lines = lines;
				darwin_next.gain = gain;
				darwin_next.frame_lines = frame_lines;
				darwin_next.from = darwin_frames_done + 2;
				darwin_longest_lines = MAX(darwin_longest_lines, frame_lines);
			}
		}
		if ((bus & done_bit) && darwin_frames_done % 30 == 0) {
			uint32_t fsr = rd(smmu_context + SMMU_CB_FSR);

			if (!healthy()) {
				break;
			}
			if (fsr & SMMU_FSR_ALL) {
				smmu_faults();
				give_up("the SMMU refused the IFE");
				break;
			}
			if (darwin_frames_done == 30 || darwin_frames_done % 900 == 0) {
				show_paths("streaming");
			}
		}
	}
	darwin_stop(broken ? "a fault" : !darwin_open ? "closed" : darwin_switch_to != 0 ? "another sensor asked for" : "nobody reads");
	return true;
}

/*
 * cam_fake=1 (with cam=5; for QEMU): /dev/hakios-camera without the phone's camera. The sessions,
 * sensors, modes and frame headers are cam=5's, from the same tables in fw/, but nothing of the phone
 * is touched: the frames are a colour chart made here -- eight bars (white, beige, red, yellow, green,
 * cyan, blue, 18 % grey) over a grey ramp -- in RAW10 in the sensor's own Bayer order, as bright as the
 * exposure asked for makes them, so that everything above the kernel (the ISP of camera_test and of
 * the media library, the capture graph, Camera.app) runs as it does on the phone and has a known
 * picture to show. cam_fake_fps: frames a second (default 5: QEMU's processor is slow).
 */
static bool fake;

/* the bars' linear reflectance, R, G, B in thousandths */
static const uint16_t fake_bars[8][3] = {
	{ 900, 900, 900 }, { 730, 550, 300 }, { 600, 50, 50 }, { 750, 650, 50 },
	{ 80, 450, 100 }, { 50, 500, 600 }, { 50, 100, 550 }, { 180, 180, 180 },
};

/* one line of the chart, RAW10: `ramp' the grey ramp's, else the bars'; `odd' the second line of the cells */
static void
fake_line(uint8_t *out, uint32_t width, bool odd, bool ramp, uint64_t light)
{
	static const int red[4] = { 0, 1, 2, 3 }, blue[4] = { 3, 2, 1, 0 };
	int r = red[hw->bayer & 3], b = blue[hw->bayer & 3];
	uint32_t v[4];

	for (uint32_t x = 0; x < width; x += 4) {
		for (int i = 0; i < 4; i++) {
			uint32_t px = x + (uint32_t)i, site = (odd ? 2u : 0u) + (px & 1), c = site == (uint32_t)r ? 0 : site == (uint32_t)b ? 2 : 1;
			uint64_t refl = ramp ? (uint64_t)px * 1000 / width : fake_bars[px * 8 / width][c];
			/* (2/15 of a 10-bit step per thousandth of reflectance and line at 1x: 18 % grey at AE's 15 % of white near 6000) */
			uint64_t level = 64 + refl * light * 2 / 15000;

			v[i] = level > 1023 ? 1023 : (uint32_t)level;
		}
		uint8_t *g = out + (x / 4) * 5;

		g[0] = (uint8_t)(v[0] >> 2);
		g[1] = (uint8_t)(v[1] >> 2);
		g[2] = (uint8_t)(v[2] >> 2);
		g[3] = (uint8_t)(v[3] >> 2);
		g[4] = (uint8_t)((v[0] & 3) | (v[1] & 3) << 2 | (v[2] & 3) << 4 | (v[3] & 3) << 6);
	}
}

/* place p filled with the chart as an exposure of `lines' at `gain' shows it */
static void
fake_fill(int p, uint32_t lines, uint32_t gain)
{
	uint8_t *at = (uint8_t *)(ring + (uint64_t)p * ring_place_bytes);
	uint32_t width = darwin_mode->width, height = darwin_mode->height, stride = RAW10_STRIDE(width), ramp_from = height * 3 / 4 & ~1u;
	uint64_t light = (uint64_t)lines * gain / GAIN_UNITY;

	fake_line(at, width, false, false, light);
	fake_line(at + stride, width, true, false, light);
	fake_line(at + (uint64_t)ramp_from * stride, width, false, true, light);
	fake_line(at + (uint64_t)(ramp_from + 1) * stride, width, true, true, light);
	for (uint32_t y = 2; y < height; y++) {
		if (y != ramp_from && y != ramp_from + 1) {
			memcpy(at + (uint64_t)y * stride, at + (uint64_t)((y & 1) + (y >= ramp_from ? ramp_from : 0)) * stride, stride);
		}
	}
}

/* a session of cam_fake: darwin_session()'s, with the chart for the sensor and a timer for its frames */
static void
fake_session(void)
{
	uint32_t fps = 5, lines, gain, frame_lines, filled_lines[RING] = { 0 }, filled_gain[RING] = { 0 };

	(void)PE_parse_boot_argn("cam_fake_fps", &fps, sizeof(fps));
	fps = fps < 1 ? 1 : fps > 30 ? 30 : fps;
	darwin_frames_done = darwin_given = darwin_writes_late = 0;
	if (!ring_alloc(RAW10_STRIDE(darwin_mode->width) * darwin_mode->height)) {
		return;
	}
	lck_mtx_lock(&darwin_lock);
	for (int i = 0; i < RING; i++) {
		place[i].state = PLACE_FREE;
		place[i].sequence = 0;
	}
	lines = darwin_ask.lines;
	gain = darwin_ask.gain;
	frame_lines = darwin_ask.frame_lines;
	darwin_ask.pending = false;
	exposure_limits(&lines, &gain, &frame_lines);
	darwin_now.lines = lines;
	darwin_now.gain = gain;
	darwin_now.frame_lines = frame_lines;
	darwin_streaming = true;
	darwin_last_read = darwin_ms();
	lck_mtx_unlock(&darwin_lock);
	say("camera: the frames for Darwin: cam_fake's colour chart, %ux%u in %s's order, %u a second\n", darwin_mode->width, darwin_mode->height,
	    hw->chip, fps);
	while (darwin_open && darwin_switch_to == 0) {
		int p = -1;

		wait_ms(1000 / fps);
		lck_mtx_lock(&darwin_lock);
		if (darwin_ms() - darwin_last_read > IDLE_MS) {
			lck_mtx_unlock(&darwin_lock);
			break;
		}
		if (darwin_ask.pending) {
			lines = darwin_ask.lines;
			gain = darwin_ask.gain;
			frame_lines = darwin_ask.frame_lines;
			darwin_ask.pending = false;
			exposure_limits(&lines, &gain, &frame_lines);
			darwin_now.lines = lines;
			darwin_now.gain = gain;
			darwin_now.frame_lines = frame_lines;
		}
		for (int i = 0; i < RING; i++) {
			if (place[i].state != PLACE_READING && (p < 0 || place[i].sequence < place[p].sequence)) {
				p = i;
			}
		}
		if (p >= 0) {
			place[p].state = PLACE_WRITING;
		}
		lck_mtx_unlock(&darwin_lock);
		if (p < 0) {
			darwin_writes_late++;
			continue;
		}
		if (filled_lines[p] != darwin_now.lines || filled_gain[p] != darwin_now.gain) {
			fake_fill(p, darwin_now.lines, darwin_now.gain);
			filled_lines[p] = darwin_now.lines;
			filled_gain[p] = darwin_now.gain;
		}
		lck_mtx_lock(&darwin_lock);
		place[p].state = PLACE_READY;
		place[p].sequence = ++darwin_frames_done;
		place[p].time = mach_absolute_time();
		place[p].exposure_lines = darwin_now.lines;
		place[p].gain = darwin_now.gain;
		place[p].frame_lines = darwin_now.frame_lines;
		lck_mtx_unlock(&darwin_lock);
		wakeup(&darwin_frames_done);
	}
	lck_mtx_lock(&darwin_lock);
	darwin_streaming = false;
	for (int i = 0; i < RING; i++) {
		place[i].state = PLACE_FREE;
	}
	lck_mtx_unlock(&darwin_lock);
	wakeup(&darwin_frames_done);
	ring_free();
	say("camera: the frames for Darwin stopped (%s): %llu done, %llu given\n", !darwin_open ? "closed" : darwin_switch_to != 0 ?
	    "another sensor asked for" : "nobody reads", darwin_frames_done, darwin_given);
}

static const char *
darwin_res(void)
{
	static char res[8];

	snprintf(res, sizeof(res), "res%u", darwin_mode_n);
	return res;
}

static int
camdev_open(__unused dev_t dev, __unused int flags, __unused int type, __unused struct proc *p)
{
	if (broken) {
		return EIO;
	}
	darwin_open = true;
	return 0;
}

/* (the last close) */
static int
camdev_close(__unused dev_t dev, __unused int flags, __unused int type, __unused struct proc *p)
{
	darwin_open = false;
	darwin_wanted = false;
	wakeup(DARWIN_OPEN_CHANNEL);
	return 0;
}

static int
camdev_read(__unused dev_t dev, struct uio *uio, __unused int ioflag)
{
	struct hakios_camera_frame f;
	uint64_t since = darwin_ms();
	int b = -1, error = 0;
	vm_offset_t at;
	uint32_t frame_bytes;

	lck_mtx_lock(&darwin_lock);
	darwin_last_read = darwin_ms();
	if (!darwin_streaming && !darwin_wanted) {
		darwin_wanted = true;
		wakeup(DARWIN_OPEN_CHANNEL);
	}
	for (;;) {
		if (broken) {
			lck_mtx_unlock(&darwin_lock);
			return EIO;
		}
		if (darwin_start_failed) {
			darwin_start_failed = false;
			lck_mtx_unlock(&darwin_lock);
			return EIO;
		}
		b = -1;
		for (int i = 0; i < RING; i++) {
			if (place[i].state == PLACE_READY && place[i].sequence > darwin_given && (b < 0 || place[i].sequence > place[b].sequence)) {
				b = i;
			}
		}
		if (b >= 0) {
			break;
		}
		if (darwin_ms() - since > (darwin_streaming ? 3000u : 15000u)) {      /* (the sensor's tables take seconds) */
			lck_mtx_unlock(&darwin_lock);
			return EAGAIN;
		}
		if (!darwin_streaming && !darwin_wanted) {
			darwin_wanted = true;      /* (the frames stopped meanwhile: another sensor) */
			wakeup(DARWIN_OPEN_CHANNEL);
		}
		struct timespec ts = { 0, 100 * NSEC_PER_MSEC };
		error = msleep(&darwin_frames_done, &darwin_lock, PZERO | PCATCH, "hakios-camera", &ts);
		if (error != 0 && error != EWOULDBLOCK) {
			lck_mtx_unlock(&darwin_lock);
			return error;
		}
		darwin_last_read = darwin_ms();
	}
	place[b].state = PLACE_READING;
	darwin_given = place[b].sequence;
	darwin_readers++;
	at = ring + (uint64_t)b * ring_place_bytes;    /* (taken while the ring cannot change) */
	frame_bytes = ring_frame_bytes;
	bzero(&f, sizeof(f));
	memcpy(f.magic, HAKIOS_CAMERA_MAGIC, 8);
	f.header_bytes = sizeof(f);
	f.width = darwin_mode->width;
	f.height = darwin_mode->height;
	f.stride = RAW10_STRIDE(darwin_mode->width);
	f.format = 1;
	f.bayer = darwin_source == SOURCE_CSID_TPG ? 0 : darwin_source == SOURCE_SENSOR_PATTERN ? hw->pattern_bayer : hw->bayer;
	f.black = 64;
	f.sequence = place[b].sequence;
	f.time = place[b].time;
	f.exposure_lines = place[b].exposure_lines;
	f.line_ns = darwin_line_ns;
	f.gain = place[b].gain;
	f.gain_unity = GAIN_UNITY;
	f.gain_max = GAIN_MAX;
	f.frame_lines = place[b].frame_lines;
	f.frame_lines_min = darwin_mode->frame_length;
	f.frame_lines_max = FRAME_LINES_MAX;
	f.margin = EXPOSURE_MARGIN;
	f.sensor = hw_index;
	f.focus = af_position;
	strlcpy(f.chip, hw->chip, sizeof(f.chip));
	f.upside_down = hakios_board()->cameras.sensors[hw_index].upside_down;
	f.darwin_back = hakios_board()->cameras.darwin_sensor;
	f.darwin_front = hakios_board()->cameras.darwin_front;
	f.darwin_ultra = hakios_board()->cameras.darwin_ultra;
	lck_mtx_unlock(&darwin_lock);

	error = uiomove((caddr_t)&f, (int)MIN(sizeof(f), (size_t)uio_resid(uio)), uio);
	if (error == 0 && uio_resid(uio) > 0) {
		uint32_t n = (uint32_t)MIN((uint64_t)frame_bytes, (uint64_t)uio_resid(uio));

		uint64_t t0 = mach_absolute_time(), t1, t2;

		/* (what the IFE wrote went past the processor's caches) */
		hakios_cache_flush(at, at + n);
		t1 = mach_absolute_time();
		error = uiomove((caddr_t)at, (int)n, uio);
		t2 = mach_absolute_time();
		if (f.sequence <= 3 || f.sequence % 300 == 0) {
			uint64_t a, b;

			absolutetime_to_nanoseconds(t1 - t0, &a);
			absolutetime_to_nanoseconds(t2 - t1, &b);
			say("camera: frame %llu read: %u bytes, the caches' lines forgotten in %llu us, copied in %llu us\n", f.sequence, n,
			    a / 1000, b / 1000);
		}
	}
	lck_mtx_lock(&darwin_lock);
	if (place[b].state == PLACE_READING) {
		place[b].state = PLACE_READY;
	}
	darwin_last_read = darwin_ms();
	if (--darwin_readers == 0) {
		wakeup(&darwin_readers);
	}
	lck_mtx_unlock(&darwin_lock);
	return error;
}

/* one picture kept at a time: two writers at once would leave one's header over the other's pixels */
static LCK_MTX_DECLARE(keep_lock, &darwin_lck_grp);

/* HAKIOS_CAMERA_KEEP: a picture for the host, in one piece of memory the loader hands over. */
static int
keep_picture(const struct hakios_camera_command *c, struct uio *uio)
{
	struct cam_header *h;
	uint64_t want = round_page(CAM_HEADER_BYTES + (uint64_t)c->bytes);
	int error;

	if (c->bytes == 0 || c->d < 1 || c->d > 3 || (uint64_t)c->c * c->b > (uint64_t)c->bytes * 2) {
		return EINVAL;
	}
	if (keep == 0 || keep_bytes < want) {
		return ENOSPC;                  /* (the piece is made when the device is, while there is memory in one piece) */
	}
	lck_mtx_lock(&keep_lock);
	h = (struct cam_header *)keep;
	bzero(h, CAM_HEADER_BYTES);
	memcpy(h->magic, "RWCAM001", 8);
	h->width = c->a;
	h->height = c->b;
	h->stride = c->c;
	h->format = c->d;
	h->bayer = c->d == 1 ? hw->bayer : 0;
	h->frame_bytes = c->bytes;
	h->source = 2;
	strlcpy(h->sensor, "Darwin", sizeof(h->sensor));
	error = uiomove((caddr_t)(keep + CAM_HEADER_BYTES), (int)MIN((uint64_t)c->bytes, (uint64_t)uio_resid(uio)), uio);
	h->frames = error == 0 ? 1 : 0;
	hakios_cache_clean(keep, keep + want);
	loader_recording[0] = kvtophys(keep);
	loader_recording[1] = want;
	loader_recording[2] = (uint64_t)keep;
	lck_mtx_unlock(&keep_lock);
	say("camera: a picture from Darwin for the host: %ux%u, format %u, %u bytes\n", c->a, c->b, c->d, c->bytes);
	return error;
}

static int
camdev_write(__unused dev_t dev, struct uio *uio, __unused int ioflag)
{
	struct hakios_camera_command c;
	int error;

	if (uio_resid(uio) < (user_ssize_t)sizeof(c)) {
		return EINVAL;
	}
	if ((error = uiomove((caddr_t)&c, sizeof(c), uio)) != 0) {
		return error;           /* (the writer's memory could not be read: its own error, not "invalid") */
	}
	if (c.command == HAKIOS_CAMERA_EXPOSURE) {
		lck_mtx_lock(&darwin_lock);
		darwin_ask.lines = c.a;
		darwin_ask.gain = c.b;
		darwin_ask.frame_lines = c.c;
		darwin_ask.pending = true;
		lck_mtx_unlock(&darwin_lock);
		return 0;
	}
	if (c.command == HAKIOS_CAMERA_KEEP) {
		return keep_picture(&c, uio);
	}
	if (c.command == HAKIOS_CAMERA_FOCUS) {
		lck_mtx_lock(&darwin_lock);
		darwin_ask.focus = c.a;
		darwin_ask.focus_pending = true;
		lck_mtx_unlock(&darwin_lock);
		return 0;
	}
	if (c.command == HAKIOS_CAMERA_SENSOR) {
		if (c.a >= sensor_count) {
			return EINVAL;
		}
		lck_mtx_lock(&darwin_lock);
		if (darwin_switch_to == 0 && c.a == hw_index && (c.b == ~0u || c.b == darwin_mode_n)) {
			lck_mtx_unlock(&darwin_lock);
			return 0;
		}
		darwin_switch_mode = c.b;
		darwin_switch_to = c.a + 1;
		lck_mtx_unlock(&darwin_lock);
		wakeup(DARWIN_OPEN_CHANNEL);
		return 0;
	}
	return EINVAL;
}

static const struct cdevsw camdev_cdevsw = {
	.d_open = camdev_open, .d_close = camdev_close, .d_read = camdev_read, .d_write = camdev_write,
	.d_ioctl = eno_ioctl, .d_stop = eno_stop, .d_reset = eno_reset, .d_select = eno_select,
	.d_mmap = eno_mmap, .d_strategy = eno_strat, .d_type = 0
};

/*
 * The device node, made as the thread starts (before mediaserverd does: its capture stack looks for
 * cameras once, when it starts); reads wait until serve_darwin() is there to answer them.
 */
static bool camdev_made;

static void
camdev_make(void)
{
	int major = cdevsw_add(-1, &camdev_cdevsw);

	camdev_made = major >= 0 && devfs_make_node(makedev(major, 0), DEVFS_CHAR, UID_ROOT, GID_WHEEL, 0666, "hakios-camera") != NULL;
}

/*
 * A mode the sessions take: at most 13 megapixels and 30 frames a second (31 with what a table rounds). The
 * ring is three of its frames, wired; a mode past that, asked for by any process that opens the node, would
 * take hundreds of megabytes of the phone's memory.
 */
#define DARWIN_MOST_PIXELS      17000000ull
#define DARWIN_MOST_FPS_MILLI   61000u
#define DARWIN_DEFAULT_FPS_MILLI 31000u

static bool
darwin_mode_fits(const struct ctab_mode *o)
{
	return (uint64_t)o->width * o->height <= DARWIN_MOST_PIXELS && o->fps_milli <= DARWIN_MOST_FPS_MILLI;
}

/*
 * The sensor (and its mode) the sessions take: its tables, the mode asked for or else the one with
 * the most pixels of those at 4:3 that darwin_mode_fits() (the wide one's 4000x3000, the front one's
 * 2304x1728, the ultra-wide's 3264x2448, the macro's 1600x1200), the colour bars' source (cam_pattern),
 * the first exposure. False if the sensor cannot be used, or the mode asked for is past those limits.
 */
static bool
darwin_select(unsigned index, uint32_t mode_n)
{
	select_sensor(index);
	if (!fake) {
		find_pins();
	}
	if (!ctab_load()) {
		return false;
	}
	if (mode_n >= ctab->modes) {
		uint64_t best = 0;
		/*
		 * OV16A1Q is a 16 MP 4-cell (Quad-Bayer) sensor: its mode 0 (4608x3456, 15.9 MP) outputs
		 * un-remosaiced 4x4 Quad-Bayer (0x3814=0x11, 0x5000=0x01), which breaks 2x2 Bayer demosaic
		 * and collapses AWB to R=B=1.48 / 5000 K. Cap it below mode 0 so Darwin picks mode 1
		 * (2304x1728, 2x2 hardware-binned true Bayer BGGR, matching Android's activeArraySize).
		 */
		uint64_t max_pixels = strcmp(hw->chip, "OV16A1Q") == 0 ? 12000000ull : DARWIN_MOST_PIXELS;

		mode_n = 0;
		for (uint32_t m = 0; m < ctab->modes; m++) {
			const struct ctab_mode *o = &ctab_modes[m];
			uint64_t pixels = (uint64_t)o->width * o->height;

			int aspect_diff = (int)(o->width * 3) - (int)(o->height * 4);
			if (aspect_diff >= -64 && aspect_diff <= 64 && pixels <= max_pixels &&
			    o->fps_milli <= DARWIN_DEFAULT_FPS_MILLI && darwin_mode_fits(o) && pixels > best) {
				best = pixels;
				mode_n = m;
			}
		}
	}
	if (!darwin_mode_fits(&ctab_modes[mode_n])) {
		say("camera: mode %u (%ux%u, %u.%03u frames/s) is more than the sessions take (%llu pixels, %u.%03u frames/s at most)\n", mode_n,
		    ctab_modes[mode_n].width, ctab_modes[mode_n].height, ctab_modes[mode_n].fps_milli / 1000, ctab_modes[mode_n].fps_milli % 1000,
		    DARWIN_MOST_PIXELS, DARWIN_MOST_FPS_MILLI / 1000, DARWIN_MOST_FPS_MILLI % 1000);
		return false;
	}
	darwin_mode_n = mode_n;
	darwin_mode = &ctab_modes[mode_n];
	if (darwin_mode->lanes < 1 || darwin_mode->lanes > (darwin_mode->cphy ? 3u : 4u) || darwin_mode->data_type != RAW10_DT ||
	    darwin_mode->width % 4 != 0 || darwin_mode->fps_milli == 0 || darwin_mode->frame_length == 0) {
		say("camera: mode %u is not what this is written for\n", mode_n);
		return false;
	}
	darwin_line_ns = (uint32_t)(1000000000000ull / ((uint64_t)darwin_mode->fps_milli * darwin_mode->frame_length));
	uint32_t pattern = 0, count = 0;
	const struct ctab_entry *tpgon;

	(void)PE_parse_boot_argn("cam_pattern", &pattern, sizeof(pattern));
	tpgon = ctab_find("tpgon", &count);
	darwin_source = pattern == 0 ? SOURCE_SENSOR : pattern == 1 && tpgon != NULL && count > 0 && tpgon[0].address != 0 ?
	    SOURCE_SENSOR_PATTERN : SOURCE_CSID_TPG;
	if (pattern != 0) {
		say("camera: cam_pattern=%u: %s\n", pattern, darwin_source == SOURCE_SENSOR_PATTERN ? "the sensor's colour bars (its tpgon table)" :
		    "the CSID's colour bars");
	}
	/* the first exposure, until the program asks for its own: boot-args as cam=4's, else a room's */
	darwin_ask.lines = darwin_mode->frame_length - EXPOSURE_MARGIN;
	darwin_ask.gain = 8 * GAIN_UNITY;
	darwin_ask.frame_lines = 0;
	(void)PE_parse_boot_argn("cam_shutter", &darwin_ask.lines, sizeof(darwin_ask.lines));
	(void)PE_parse_boot_argn("cam_gain", &darwin_ask.gain, sizeof(darwin_ask.gain));
	say("camera: /dev/hakios-camera: the %s camera's frames (mode %u: %ux%u, %u.%03u frames/s at the most), whenever it is "
	    "read\n", hw->name, mode_n, darwin_mode->width, darwin_mode->height, darwin_mode->fps_milli / 1000, darwin_mode->fps_milli % 1000);
	return true;
}

/* cam=5: a session whenever a read wants frames, another sensor whenever one is asked for, until a fault. */
static void
serve_darwin(void)
{
	uint32_t mode_n = ~0u;

	if (!camdev_made) {
		say("camera: /dev/hakios-camera cannot be made\n");
		return;
	}
	(void)PE_parse_boot_argn("cam_mode", &mode_n, sizeof(mode_n));
	if (!darwin_select(hw_index, mode_n) && (mode_n == ~0u || !darwin_select(hw_index, ~0u))) {
		/*
		 * (a cam_mode that cannot be used: the usual mode instead.) Neither: no frames in this run, and said so
		 * to whoever opens the node -- it stays there, and was opened and read as if the camera were coming, each
		 * read waiting its 15 s for frames nothing would make, and each HAKIOS_CAMERA_SENSOR taken and never done.
		 */
		give_up("the sensor's tables or modes cannot be used");
		say("camera: /dev/hakios-camera: no frames in this run\n");
		return;
	}
	while (!broken) {
		lck_mtx_lock(&darwin_lock);
		while (!broken && !(darwin_open && darwin_wanted) && darwin_switch_to == 0) {
			(void)msleep(DARWIN_OPEN_CHANNEL, &darwin_lock, PZERO, "hakios-camera-idle", NULL);
		}
		unsigned to = darwin_switch_to;

		darwin_switch_to = 0;
		lck_mtx_unlock(&darwin_lock);
		if (broken) {
			break;
		}
		if (to != 0) {
			/* (the last session is over: everything is down) */
			unsigned was_sensor = hw_index;
			uint32_t was_mode = darwin_mode_n;

			if (!darwin_select(to - 1, darwin_switch_mode)) {
				/*
				 * A sensor or a mode that cannot be used, asked for by any process that opens the node: the one before
				 * is taken again, rather than the camera given up for the rest of the run.
				 */
				say("camera: sensor %u, mode %u cannot be used: back to sensor %u, mode %u\n", to - 1, darwin_switch_mode,
				    was_sensor, was_mode);
				if (!darwin_select(was_sensor, was_mode)) {
					give_up("neither the sensor asked for nor the one before can be used");
					break;
				}
			}
			continue;
		}
		lck_mtx_lock(&darwin_lock);
		darwin_wanted = false;
		darwin_start_failed = false;
		lck_mtx_unlock(&darwin_lock);
		if (fake) {
			fake_session();
		} else if (!darwin_session()) {
			/*
			 * It did not start, with no permanent fault, and everything is down again: back to the sensor and mode
			 * that last started if that was another; otherwise signal a transient EIO to waiting readers and stay
			 * alive after a short cooldown so the next open or scan recovers cleanly.
			 */
			unsigned was_sensor = hw_index;
			uint32_t was_mode = darwin_mode_n;

			if (darwin_started && (darwin_started_sensor != was_sensor || darwin_started_mode != was_mode)) {
				say("camera: sensor %u, mode %u did not start: back to sensor %u, mode %u\n", was_sensor, was_mode,
				    darwin_started_sensor, darwin_started_mode);
				if (darwin_select(darwin_started_sensor, darwin_started_mode)) {
					continue;
				}
			}
			say("camera: transient start failure on sensor %u mode %u: readers woken with EIO, retrying on next request\n",
			    was_sensor, was_mode);
			lck_mtx_lock(&darwin_lock);
			darwin_start_failed = true;
			lck_mtx_unlock(&darwin_lock);
			wakeup(&darwin_frames_done);
			wait_ms(250);
		}
	}
	say("camera: /dev/hakios-camera: no more frames in this run\n");
}

/* ---- the look, and the thread ----------------------------------------------------------------------- */

static void
show_ldos(void)
{
	const struct hakios_camera_supply *all[3] = { &hw->vana, &hw->vdig, &hw->vio };

	for (int i = 0; i < 3; i++) {
		if (all[i]->kind == HAKIOS_SUPPLY_LDO) {
			show_ldo(all[i]->ldo);
		}
	}
}

static void
look(void)
{
	uint8_t regs[5], type = 0, subtype = 0, sts = 0, revid[4] = { 0 }, enable = 0;

	show_clocks();
	show_pin(pmic_bus.pins.sda, "the PM8008i's I2C data");
	show_pin(pmic_bus.pins.scl, "the PM8008i's I2C clock");
	show_pin(hw->mclk_pin, "the sensor's MCLK");
	show_pin(hw->sda, "the sensor's CCI data");
	show_pin(hw->scl, "the sensor's CCI clock");
	show_pin(hw->reset, "the sensor's reset");
	if (hw->vana.kind == HAKIOS_SUPPLY_GPIO) {
		show_pin(hw->vana.gpio, "the sensor's VANA switch");
	}
	if (IS_SM7435()) {
		uint8_t wl_id = 0, wl_en = 0;

		show_pin(hakios_board()->cameras.pmic_reset, "WL2866D enable");
		if (wl2866d_get(WL2866D_REG_ID, &wl_id) && wl2866d_get(WL2866D_REG_EN, &wl_en)) {
			say("camera: WL2866D: id 0x%02x, enable 0x%02x\n", wl_id, wl_en);
		} else {
			say("camera: WL2866D does not answer yet (enable gpio%u likely low)\n", hakios_board()->cameras.pmic_reset);
		}
		return;
	}
	if (!pgpio_found || pgpio_read(PGPIO_TYPE, &type) != NULL || pgpio_read(PGPIO_SUBTYPE, &subtype) != NULL ||
	    pgpio_read(PGPIO_RT_STS, &sts) != NULL || !pgpio_read_all(regs)) {
		say("camera: the PM8008i's reset GPIO cannot be read\n");
		return;
	}
	say("camera: the PM8008i's reset GPIO: type 0x%02x subtype 0x%02x, at %u; vin 0x%02x pull 0x%02x mode 0x%02x "
	    "source 0x%02x enable 0x%02x: %s\n", type, subtype, sts & 1, regs[0], regs[1], regs[2], regs[3], regs[4],
	    pgpio_active(regs) ? "as Android's pm8008i_active (out of reset)" : "not as Android's pm8008i_active");
	if (!pm8008_get(PM8008_CHIP, REVID_BASE, revid, 4)) {
		say("camera: the PM8008i does not answer (in reset, or its bus is not at rest)\n");
		return;
	}
	(void)pm8008_get(PM8008_CHIP, MISC_CHIP_ENABLE, &enable, 1);
	say("camera: the PM8008i: revision %02x %02x %02x %02x, chip enable 0x%02x\n", revid[0], revid[1], revid[2], revid[3], enable);
	show_ldos();
}

static void
camera_thread(__unused void *parameter, __unused wait_result_t result)
{
	uint32_t secs = 20;
	char which[16] = "";

	/* boot-arg cam_after=N: how many seconds after the start the camera is looked at (default 20: the system up first) */
	(void)PE_parse_boot_argn("cam_after", &secs, sizeof(secs));
	if (level == 5) {
		camdev_make();
	}
	select_sensor(level == 5 ? hakios_board()->cameras.darwin_sensor : hakios_board()->cameras.test_sensor);
	if (PE_parse_boot_arg_str("cam_sensor", which, sizeof(which))) {
		for (unsigned i = 0; i < sensor_count; i++) {
			if (strncmp(which, sensors[i].name, strlen(which)) == 0 && (sensors[i].name[strlen(which)] == ' ' ||
			    sensors[i].name[strlen(which)] == '-')) {
				select_sensor(i);
			}
		}
	}
	if (fake) {
		say("camera: cam=5 cam_fake=1: the %s camera's frames for Darwin are a chart made here; nothing of the phone is touched\n",
		    hw->name);
		serve_darwin();
		say("camera: done\n");
		thread_terminate(current_thread());
	}
	wait_ms(secs * 1000);           /* (the system up first: nothing else is on these buses then) */
	tlmm = ml_io_map(TLMM_PHYS, TLMM_SIZE);
	gcc = ml_io_map(GCC_PHYS, 0x40000);
	camcc = ml_io_map(CAMCC_PHYS, CAMCC_SIZE);
	if (!IS_SM7435() && !hakios_spmi_map(&arb)) {
		say("camera: PMIC arbiter version %#x, not 5, 7 or 8: the PM8008i's reset GPIO is left alone\n", arb.version);
		arb.channels = 0;       /* (no channel is looked for, so nothing of a PMIC is read or written) */
	}
	say("camera: cam=%u: the %s camera%s\n", level, hw->name, level == 5 ? ": its frames for Darwin" :
	    level == 4 ? ": its frames through its CSIPHY and RDI 0 into memory" :
	    level == 3 ? ": the CSID's test pattern through RDI 0 into memory" :
	    level == 2 ? ": powered up, its chip ID read, powered down" : ": a look, reading only");
	if (!IS_SM7435()) {
		pgpio_find();
	}
	find_pins();
	look();
	look_around();
	if (level == 3) {
		capture_tpg();
		power_down();
	} else if (level == 5) {
		serve_darwin();
		power_down();
	} else if (level == 4) {
		capture_sensor();
		power_down();
	} else if (level >= 2) {
		if (ctab_load() && power_up() && healthy()) {
			(void)read_chip_id();
			(void)healthy();
			show_ldos();
		}
		power_down();
		look();
	}
	say("camera: done\n");
	thread_terminate(current_thread());
}

/*
 * Staged Garnet (SM7435-AB / parrot) camera bring-up probe.
 * Gated by boot-arg camera=N (default 0: completely inactive, zero boot risk).
 * Every address, pin, and supply below was verified from live Garnet /sys/firmware/devicetree/base/soc/,
 * /sys/class/regulator/, and /vendor_dlkm/lib/modules/camcc-parrot.ko:
 *   camcc=0x0ade0000 cpas=0x0ac13000 cci0=0x0ac15000 cci1=0x0ac16000
 *   tfe0=0x0ac62000 tfe1=0x0ac71000 tfe2=0x0ac80000
 *   csiphy0..3=0x0ace4000,0x0ace6000,0x0ace8000,0x0acea000
 *   QUP0 SE2 i2c@988000 (GPIO 24 SDA, 25 SCL):
 *     wl2866d@28 (REAL camera PMIC on garnet, EN=GPIO 36), aw882xx@34/35 (bus sanity check),
 *     fsa4480@42, pm8010i@08/09, pm8010j@0c/0d (not bound to any regulator on this board).
 *   cam-sensor0 (wide / primary rear, s5khp3/ov64b40):
 *     CCI0m1 (GPIO 51/52), CSIPHY1, MCLK3 (GPIO 42, 19.2MHz), RST1 (GPIO 45),
 *     VIO=wl2866d_dvdd1(0x03,1.8V), DVDD=GPIO67(1.04V), AVDD=wl2866d_avdd2(0x06,2.2V from live DT rgltr-min-voltage).
 *   cam-sensor2 (front / selfie, ov16a1q/s5k3p9sp04):
 *     CCI1m0 (GPIO 53/54), CSIPHY0, MCLK1 (GPIO 40, 19.2MHz, 4mA), RST3 (GPIO 47),
 *     VIO=wl2866d_dvdd1(0x03,1.8V), DVDD=pm6450_l15(ldob15,1.22V), AVDD=wl2866d_avdd1(0x05,2.8V).
 */
#define GARNET_WL2866D_ADDR     0x28
#define GARNET_WL2866D_REG_ID   0x00
#define GARNET_WL2866D_DVDD1    0x03    /* 0.600V + code * 0.006V (600..1800 mV) */
#define GARNET_WL2866D_DVDD2    0x04
#define GARNET_WL2866D_AVDD1    0x05    /* 1.200V + code * 0.0125V (1200..4300 mV) */
#define GARNET_WL2866D_AVDD2    0x06
#define GARNET_WL2866D_REG_EN   0x0e    /* bit0=DVDD1 bit1=DVDD2 bit2=AVDD1 bit3=AVDD2 */

#define GARNET_GPIO_WL2866D_EN  36
#define GARNET_GPIO_WIDE_VDIG   67
#define GARNET_GPIO_FM_AVDD     58
#define GARNET_GPIO_WIDE_AF2    105
#define GARNET_GPIO_WIDE_RST    45
#define GARNET_GPIO_FRONT_RST   47
#define GARNET_GPIO_FRONT_MCLK1 40
#define GARNET_GPIO_WIDE_MCLK3  42

/* Verified from live Garnet /proc/device-tree & /vendor_dlkm/lib/modules/camcc-parrot.ko:
 *   clock-controller@ade0000 reg <0x0ade0000 0x20000>, clocks = <gcc 0x0c> (iface = gcc_camera_ahb_clk)
 *   qcom,gdsc@adf4004 (cam_cc_camss_top_gdsc): 0x0adf4004 - 0x0ade0000 = 0x14004, ahb_clk = <gcc 0x0c>
 *   cam_cc_mclk1_clk_src/cbcr: 0x8024 / 0x803c (cam-sensor2 front, GPIO 40, cam_mclk, 4mA)
 *   cam_cc_mclk3_clk_src/cbcr: 0x8064 / 0x807c (cam-sensor0 wide, GPIO 42, cam_mclk, 2mA)
 *   ftbl_cam_cc_mclk0_clk_src[0]: 19.2 MHz, parent XO (src=0, hid_div=1 bypass).
 * Live gcc-parrot.ko (vendor_boot_a) places camera GCC CBCRs at 0x36000 (mirroring disp at 0x37000:
 * gcc_disp_ahb_clk=0x37004, qmip_disp_ahb=0x37008, disp_hf_axi=0x3700c):
 *   qmip_camera_nrt_ahb=0x36008, qmip_camera_rt_ahb=0x3600c, hf_axi=0x36010, sf_axi=0x36014, sleep=0x36018.
 * Note: gcc_camera_ahb_clk (0x36004) is omitted from gcc-parrot.ko's clk_branch table like disp_ahb (0x37004).
 * Reading 0x0adf4004 in r172 without enabling gcc_camera_ahb_clk first caused an SError panic in _say. */
#define GARNET_GCC_CAM_SIZE          0x40000UL
#define GARNET_GCC_CAMERA_AHB_CBCR   0x36004u
#define GARNET_CAMCC_PHYS            0x0ade0000UL
#define GARNET_CAMCC_SIZE            0x20000UL
#define GARNET_CAMCC_CAMSS_TOP_GDSCR 0x14004u
#define GARNET_CAMCC_MCLK1_CMD_RCGR  0x8024u
#define GARNET_CAMCC_MCLK1_CBCR      0x803cu
#define GARNET_CAMCC_MCLK3_CMD_RCGR  0x8064u
#define GARNET_CAMCC_MCLK3_CBCR      0x807cu

extern void hakios_rpmh_lock(void);
extern void hakios_rpmh_unlock(void);

static bool
garnet_ldob15_set(bool on, uint32_t mv, uint32_t *base_io)
{
	uint16_t levels[1];
	unsigned count = 0;
	uint32_t base = *base_io, addresses[3], values[3];
	enum rpmh_sent sent;

	if (hakios_board()->rpmh.cmd_db == 0 || hakios_board()->rpmh.rsc == 0) {
		say("cam: 7: ldob15 (pm6450_l15): no cmd_db/rsc in SoC DTS\n");
		return false;
	}
	if (rsc == 0) {
		rsc = ml_io_map(RSC_PHYS, 0x10000);
	}
	if (on) {
		if (base == 0 && (base = rpmh_resource("ldob15", levels, 1, &count)) == 0) {
			say("cam: 7: ldob15 (pm6450_l15): missing from cmd_db\n");
			return false;
		}
		if (((base >> 16) & 0xf) != 4) {
			say("cam: 7: ldob15 (pm6450_l15): unexpected RPMh addr %#x\n", base);
			return false;
		}
		*base_io = base;
		addresses[0] = base + VRM_VOLTAGE; values[0] = mv;
		addresses[1] = base + VRM_MODE;    values[1] = VRM_MODE_HPM;
		addresses[2] = base + VRM_ENABLE;  values[2] = 1;
		hakios_rpmh_lock();
		sent = rpmh_write(3, addresses, values);
		hakios_rpmh_unlock();
		say("cam: 7: ldob15 (pm6450_l15 %#x) %u mV ON: %s\n", base, mv,
		    sent == RPMH_DONE ? "ok" : sent == RPMH_NOT_SENT ? "not sent" : "no ack");
		return sent == RPMH_DONE;
	}
	if (base == 0) {
		return true;
	}
	addresses[0] = base + VRM_ENABLE;  values[0] = 0;
	hakios_rpmh_lock();
	sent = rpmh_write(1, addresses, values);
	hakios_rpmh_unlock();
	say("cam: 7: ldob15 (pm6450_l15 %#x) OFF: %s\n", base,
	    sent == RPMH_DONE ? "ok" : sent == RPMH_NOT_SENT ? "not sent" : "no ack");
	return sent == RPMH_DONE;
}

static bool
garnet_cam_wait_bits(vm_offset_t base, uint32_t offset, uint32_t mask, uint32_t want, unsigned tries_ms)
{
	for (unsigned i = 0; i < tries_ms * 10u; i++) {
		if ((rd(base + offset) & mask) == want) {
			return true;
		}
		spin_us(100);
	}
	return false;
}

static bool
garnet_mclk_on(vm_offset_t gcamcc, unsigned pin, unsigned drv_ma, uint32_t cmd_rcgr, uint32_t cbcr,
    uint32_t *save_pin, uint32_t *save_cfg, uint32_t *save_cbcr)
{
	uint32_t cfg_rcgr = cmd_rcgr + 4;

	*save_pin = rd(GPIO_CFG(pin));
	*save_cfg = rd(gcamcc + cfg_rcgr);
	*save_cbcr = rd(gcamcc + cbcr);
	if ((*save_cbcr & 1u) != 0) {
		say("cam: 8: MCLK gpio%u cbcr %#x already on (%#x): leaving untouched\n", pin, cbcr, *save_cbcr);
		return false;
	}
	wr(gcamcc + cfg_rcgr, (*save_cfg & ~0x371fu) | 1u); /* XO (src=0), hid_div=1 (19.2 MHz bypass) */
	wr(gcamcc + cmd_rcgr, rd(gcamcc + cmd_rcgr) | CMD_UPDATE);
	if (!garnet_cam_wait_bits(gcamcc, cmd_rcgr, CMD_UPDATE, 0, 50)) {
		say("cam: 8: MCLK gpio%u RCG %#x update timeout (cmd=%#x cfg=%#x)\n",
		    pin, cmd_rcgr, rd(gcamcc + cmd_rcgr), rd(gcamcc + cfg_rcgr));
		return false;
	}
	wr(gcamcc + cbcr, *save_cbcr | 1u);
	if (!garnet_cam_wait_bits(gcamcc, cbcr, CBCR_OFF, 0, 50)) {
		say("cam: 8: MCLK gpio%u cbcr %#x did not enable (%#x)\n", pin, cbcr, rd(gcamcc + cbcr));
		return false;
	}
	wr(GPIO_CFG(pin), CFG_FUNCTION(1) | CFG_DRIVE_MA(drv_ma));
	say("cam: 8: MCLK gpio%u ON 19.2 MHz (rcg=%#x cfg=%#x cbcr=%#x)\n",
	    pin, cmd_rcgr, rd(gcamcc + cfg_rcgr), rd(gcamcc + cbcr));
	return true;
}

static void
garnet_mclk_off(vm_offset_t gcamcc, unsigned pin, uint32_t cmd_rcgr, uint32_t cbcr,
    uint32_t save_pin, uint32_t save_cfg, uint32_t save_cbcr)
{
	wr(GPIO_CFG(pin), save_pin);
	wr(gcamcc + cbcr, save_cbcr & ~1u);
	(void)garnet_cam_wait_bits(gcamcc, cbcr, CBCR_OFF, CBCR_OFF, 50);
	wr(gcamcc + cmd_rcgr + 4, save_cfg);
	wr(gcamcc + cmd_rcgr, rd(gcamcc + cmd_rcgr) | CMD_UPDATE);
	(void)garnet_cam_wait_bits(gcamcc, cmd_rcgr, CMD_UPDATE, 0, 50);
}

static inline uint8_t
garnet_wl2866d_dvdd_code(unsigned mv)
{
	if (mv <= 600) {
		return 0;
	}
	if (mv >= 1800) {
		return 200;
	}
	return (uint8_t)((mv - 600) / 6);
}

static inline uint8_t
garnet_wl2866d_avdd_code(unsigned mv)
{
	if (mv <= 1200) {
		return 0;
	}
	if (mv >= 4300) {
		return 248;
	}
	return (uint8_t)(((mv - 1200) * 2) / 25);
}

static bool
garnet_wl_read(struct bus *b, uint8_t reg, uint8_t *val)
{
	return i2c_transfer(b, GARNET_WL2866D_ADDR, &reg, 1, val, 1);
}

static bool
garnet_wl_write(struct bus *b, uint8_t reg, uint8_t val)
{
	uint8_t pair[2] = { reg, val };

	return i2c_transfer(b, GARNET_WL2866D_ADDR, pair, 2, NULL, 0);
}

static void
garnet_cci_probe_sensor(const char *label, unsigned sda, unsigned scl, const uint8_t *addrs, unsigned naddrs)
{
	struct bus cci = { .name = label, .pins = { .sda = sda, .scl = scl } };
	static const uint8_t reg_s5k[2] = { 0x00, 0x00 };
	static const uint8_t reg_ov[2] = { 0x30, 0x0a };
	unsigned acks = 0;

	for (unsigned i = 0; i < naddrs; i++) {
		uint8_t addr = addrs[i];
		uint8_t id[2] = { 0, 0 };

		if (i2c_transfer(&cci, addr, reg_s5k, 2, id, 2)) {
			acks++;
			say("cam: 7:   %s addr=0x%02x ACK reg[0x0000]=%02x%02x\n", label, addr, id[0], id[1]);
			id[0] = id[1] = 0;
			if (i2c_transfer(&cci, addr, reg_ov, 2, id, 2)) {
				say("cam: 7:   %s addr=0x%02x ACK reg[0x300a]=%02x%02x\n", label, addr, id[0], id[1]);
			}
		} else if (i2c_transfer(&cci, addr, reg_ov, 2, id, 2)) {
			acks++;
			say("cam: 7:   %s addr=0x%02x ACK reg[0x300a]=%02x%02x\n", label, addr, id[0], id[1]);
		}
	}
	if (acks == 0) {
		say("cam: 7:   %s no ACK on %u candidate addrs (MCLK / DVDD may be required)\n", label, naddrs);
	}
}

static uint32_t garnet_cam_level;

static void
garnet_cam_thread(__unused void *parameter, __unused wait_result_t result)
{
	static const uint8_t pins[] = {
		24, 25,                         /* QUP0 SE2 I2C: wl2866d/aw88261/fsa4480/pm8010 */
		36,                             /* wl2866d EN */
		39, 40, 41, 42,                 /* MCLK0..3 */
		44, 45, 46, 47,                 /* RST0..3 */
		49, 50, 51, 52, 53, 54, 55, 56, /* CCI0 m0/m1, CCI1 m0/m1 */
		58, 67, 105                     /* front/macro AVDD en, wide VDIG en, wide AF2 en */
	};
	static const uint8_t revid_reg[2] = { 0x01, 0x00 };
	static const uint8_t aw_reg[1] = { 0x00 };
	static const uint8_t wide_addrs[] = { 0x10, 0x1a, 0x20, 0x2d, 0x34, 0x36, 0x44 };
	static const uint8_t front_addrs[] = { 0x10, 0x1a, 0x20, 0x2d, 0x36, 0x3c, 0x44 };
	struct bus qup2_bus = { .name = "QUP0 SE2 I2C (GPIO 24/25)", .pins = { .sda = 24, .scl = 25 } };
	uint32_t secs = 20;

	(void)PE_parse_boot_argn("cam_after", &secs, sizeof(secs));
	wait_ms(secs * 1000);

	say("cam: 1: garnet SM7435-AB camera probe level=%u (camcc=0x0ade0000 cpas=0x0ac13000 "
	    "cci0=0x0ac15000 cci1=0x0ac16000 tfe0..2=0x0ac62000/0x0ac71000/0x0ac80000 "
	    "csiphy0..3=0x0ace4000..0x0acea000)\n", garnet_cam_level);

	if (hakios_board()->pins.tlmm == 0) {
		say("cam: 2: FAIL: board pins.tlmm is 0\n");
		thread_terminate(current_thread());
	}
	tlmm = ml_io_map(TLMM_PHYS, TLMM_SIZE);
	if (tlmm == 0) {
		say("cam: 2: FAIL: ml_io_map(TLMM 0x%llx) failed\n", (unsigned long long)TLMM_PHYS);
		thread_terminate(current_thread());
	}

	say("cam: 2: TLMM read-only snapshot (i2c=24/25 wl_en=36 mclk=39-42 rst=44-47 cci=49-56 pwr=58/67/105):\n");
	for (unsigned i = 0; i < sizeof(pins) / sizeof(pins[0]); i++) {
		uint8_t p = pins[i];
		uint32_t cfg = rd(GPIO_CFG(p));
		uint32_t io = rd(GPIO_IO(p));
		say("cam: 2:   gpio%u cfg=0x%03x(fn=%u oe=%u pull=%u drv=%umA) io=%u/%u\n",
		    p, cfg, (cfg >> 2) & 0xf, (cfg >> 9) & 1, cfg & 3, (((cfg >> 6) & 7) + 1) * 2,
		    io & 1, (io >> 1) & 1);
	}

	say("cam: 3: skip CAMCC/CPAS/CCI/TFE MMIO reads (avoids unclocked SError before cam_cc_camss_top_gdsc)\n");
	say("cam: 4: sensors (live DT): wide=cam-sensor0(cci0m1 g51/52,phy1,mclk3/g42,rst45,vio=wl_dvdd1,vdig=g67,avdd=wl_avdd2) "
	    "front=cam-sensor2(cci1m0 g53/54,phy0,mclk1/g40,rst47,vio=wl_dvdd1,vdig=pm6450_l15,avdd=wl_avdd1)\n");
	say("cam: 5: camcc-parrot.ko: mclk1=0x8024/803c mclk3=0x8064/807c csiphy0..3=0x9020/44/68/8c "
	    "cci0=0x10004/1001c cci1=0x11004/1101c cpas_ahb=0x12004 core_ahb=0x1401c\n");

	if (garnet_cam_level >= 2) {
		uint8_t buf[4] = { 0 };
		uint8_t wl_id = 0, wl_en = 0, wl_v[4] = { 0 };
		bool ok_wl = garnet_wl_read(&qup2_bus, GARNET_WL2866D_REG_ID, &wl_id);
		if (ok_wl) {
			uint8_t wl_all[16] = { 0 };
			for (uint8_t r = 0; r < 16; r++) {
				(void)garnet_wl_read(&qup2_bus, r, &wl_all[r]);
			}
			wl_v[0] = wl_all[GARNET_WL2866D_DVDD1];
			wl_v[1] = wl_all[GARNET_WL2866D_DVDD2];
			wl_v[2] = wl_all[GARNET_WL2866D_AVDD1];
			wl_v[3] = wl_all[GARNET_WL2866D_AVDD2];
			wl_en = wl_all[GARNET_WL2866D_REG_EN];
			say("cam: 6: WL2866D(0x28) ok id=0x%02x vout=%02x/%02x/%02x/%02x en=0x%02x\n",
			    wl_id, wl_v[0], wl_v[1], wl_v[2], wl_v[3], wl_en);
			say("cam: 6: WL2866D regs 00..0f: %02x %02x %02x %02x %02x %02x %02x %02x %02x %02x %02x %02x %02x %02x %02x %02x\n",
			    wl_all[0], wl_all[1], wl_all[2], wl_all[3], wl_all[4], wl_all[5], wl_all[6], wl_all[7],
			    wl_all[8], wl_all[9], wl_all[10], wl_all[11], wl_all[12], wl_all[13], wl_all[14], wl_all[15]);
		} else {
			say("cam: 6: WL2866D(0x28) nack (gpio36 wl_en likely low)\n");
		}
		bool ok_aw0 = i2c_transfer(&qup2_bus, 0x34, aw_reg, 1, buf, 2);
		say("cam: 6: AW88261(0x34) sanity %s: %02x %02x\n", ok_aw0 ? "ok" : "nack", buf[0], buf[1]);
		buf[0] = buf[1] = 0;
		bool ok_aw1 = i2c_transfer(&qup2_bus, 0x35, aw_reg, 1, buf, 2);
		say("cam: 6: AW88261(0x35) sanity %s: %02x %02x\n", ok_aw1 ? "ok" : "nack", buf[0], buf[1]);
		buf[0] = 0;
		bool ok_fsa = i2c_transfer(&qup2_bus, 0x42, aw_reg, 1, buf, 1);
		say("cam: 6: FSA4480(0x42) sanity %s: %02x\n", ok_fsa ? "ok" : "nack", buf[0]);
		memset(buf, 0, sizeof(buf));
		bool ok_i = i2c_transfer(&qup2_bus, 0x08, revid_reg, 2, buf, 4);
		say("cam: 6: PM8010i(0x08) revid %s: %02x %02x %02x %02x\n",
		    ok_i ? "ok" : "nack", buf[0], buf[1], buf[2], buf[3]);
		memset(buf, 0, sizeof(buf));
		bool ok_j = i2c_transfer(&qup2_bus, 0x0c, revid_reg, 2, buf, 4);
		say("cam: 6: PM8010j(0x0c) revid %s: %02x %02x %02x %02x\n",
		    ok_j ? "ok" : "nack", buf[0], buf[1], buf[2], buf[3]);
	} else {
		say("cam: 6: Stage 1 read-only done (pass camera=2 for WL2866D + QUP0 SE2 I2C scan)\n");
	}
	if (garnet_cam_level >= 3) {
		uint32_t save_en_cfg = rd(GPIO_CFG(GARNET_GPIO_WL2866D_EN)), save_en_io = rd(GPIO_IO(GARNET_GPIO_WL2866D_EN));
		uint32_t save_vdig_cfg = rd(GPIO_CFG(GARNET_GPIO_WIDE_VDIG)), save_vdig_io = rd(GPIO_IO(GARNET_GPIO_WIDE_VDIG));
		uint32_t save_wrst_cfg = rd(GPIO_CFG(GARNET_GPIO_WIDE_RST)), save_wrst_io = rd(GPIO_IO(GARNET_GPIO_WIDE_RST));
		uint32_t save_frst_cfg = rd(GPIO_CFG(GARNET_GPIO_FRONT_RST)), save_frst_io = rd(GPIO_IO(GARNET_GPIO_FRONT_RST));
		uint8_t save_d1 = 0, save_a1 = 0, save_a2 = 0, save_en = 0, wl_id = 0;

		/* Enable WL2866D camera PMIC via GPIO 36. */
		wr(GPIO_IO(GARNET_GPIO_WL2866D_EN), 2);
		wr(GPIO_CFG(GARNET_GPIO_WL2866D_EN), CFG_OUTPUT | CFG_DRIVE_MA(2));
		wait_ms(5);

		if (!garnet_wl_read(&qup2_bus, GARNET_WL2866D_REG_ID, &wl_id)) {
			say("cam: 7: FAIL: WL2866D(0x28) still NACK after gpio36=HIGH (aborting rail probe)\n");
		} else {
			(void)garnet_wl_read(&qup2_bus, GARNET_WL2866D_DVDD1, &save_d1);
			(void)garnet_wl_read(&qup2_bus, GARNET_WL2866D_AVDD1, &save_a1);
			(void)garnet_wl_read(&qup2_bus, GARNET_WL2866D_AVDD2, &save_a2);
			(void)garnet_wl_read(&qup2_bus, GARNET_WL2866D_REG_EN, &save_en);
			say("cam: 7: WL2866D enabled id=0x%02x saved v=%02x/%02x/%02x en=0x%02x\n",
			    wl_id, save_d1, save_a1, save_a2, save_en);

			(void)garnet_wl_write(&qup2_bus, GARNET_WL2866D_DVDD1, garnet_wl2866d_dvdd_code(1800));
			(void)garnet_wl_write(&qup2_bus, GARNET_WL2866D_AVDD1, garnet_wl2866d_avdd_code(2800));
			/* CRITICAL: live DT cam-sensor0 rgltr-min/max-voltage for cam_vana is 0x002191c0 = 2.2 V (NOT 2.8 V). */
			(void)garnet_wl_write(&qup2_bus, GARNET_WL2866D_AVDD2, garnet_wl2866d_avdd_code(2200));
			{
				uint8_t rb_d1 = 0, rb_a1 = 0, rb_a2 = 0;

				(void)garnet_wl_read(&qup2_bus, GARNET_WL2866D_DVDD1, &rb_d1);
				(void)garnet_wl_read(&qup2_bus, GARNET_WL2866D_AVDD1, &rb_a1);
				(void)garnet_wl_read(&qup2_bus, GARNET_WL2866D_AVDD2, &rb_a2);
				say("cam: 7: WL2866D vout readback: d1=0x%02x(1.8V) a1=0x%02x(2.8V) a2=0x%02x(2.2V)\n",
				    rb_d1, rb_a1, rb_a2);
			}

			/* Optional Stage 4: verify/enable gcc_camera_ahb_clk (0x36004) BEFORE touching camcc (0x0ade0000).
			 * r172 (20261222-155836) panicked on the very first read of 0x0adf4004 (cam_cc_camss_top_gdsc)
			 * because clock-controller@ade0000's iface clock (gcc_camera_ahb_clk) was not confirmed active. */
			vm_offset_t ggcc = 0, gcamcc = 0;
			uint32_t save_gdscr = 0, save_gcc_ahb = 0;
			bool gcc_ahb_enabled = false, gdsc_on = false;
			if (garnet_cam_level >= 4 && hakios_board()->clocks.gcc != 0) {
				ggcc = ml_io_map(GCC_PHYS, GARNET_GCC_CAM_SIZE);
				if (ggcc != 0) {
					save_gcc_ahb = rd(ggcc + GARNET_GCC_CAMERA_AHB_CBCR);
					say("cam: 8: gcc_camera_ahb_clk (0x36004) before=%#x\n", save_gcc_ahb);
					if ((save_gcc_ahb & CBCR_OFF) != 0) {
						wr(ggcc + GARNET_GCC_CAMERA_AHB_CBCR, save_gcc_ahb | 1u);
						if (garnet_cam_wait_bits(ggcc, GARNET_GCC_CAMERA_AHB_CBCR, CBCR_OFF, 0, 50)) {
							gcc_ahb_enabled = true;
							say("cam: 8: gcc_camera_ahb_clk ON (%#x)\n", rd(ggcc + GARNET_GCC_CAMERA_AHB_CBCR));
						} else {
							say("cam: 8: gcc_camera_ahb_clk TIMEOUT (%#x): skipping CAMCC/MCLK to avoid SError\n",
							    rd(ggcc + GARNET_GCC_CAMERA_AHB_CBCR));
						}
					}
				}
				if (ggcc != 0 && ((rd(ggcc + GARNET_GCC_CAMERA_AHB_CBCR) & CBCR_OFF) == 0)) {
					(void)rails(true);
					if ((rd(ggcc + 0x3601cu) & CBCR_OFF) != 0) {
						wr(ggcc + 0x3601cu, rd(ggcc + 0x3601cu) | 1u);
						(void)garnet_cam_wait_bits(ggcc, 0x3601cu, CBCR_OFF, 0, 50);
					}
					if ((rd(ggcc + 0x36018u) & CBCR_OFF) != 0) {
						wr(ggcc + 0x36018u, rd(ggcc + 0x36018u) | 1u);
						(void)garnet_cam_wait_bits(ggcc, 0x36018u, CBCR_OFF, 0, 50);
					}
					gcamcc = ml_io_map(GARNET_CAMCC_PHYS, GARNET_CAMCC_SIZE);
					if (gcamcc != 0) {
						save_gdscr = rd(gcamcc + GARNET_CAMCC_CAMSS_TOP_GDSCR);
						say("cam: 8: cam_cc_camss_top_gdsc (0x14004) before=%#x\n", save_gdscr);
						if ((save_gdscr & GDSC_COLLAPSE) != 0) {
							wr(gcamcc + GARNET_CAMCC_CAMSS_TOP_GDSCR, save_gdscr & ~GDSC_COLLAPSE);
						}
						if (garnet_cam_wait_bits(gcamcc, GARNET_CAMCC_CAMSS_TOP_GDSCR, GDSC_ON, GDSC_ON, 50)) {
							gdsc_on = true;
							say("cam: 8: cam_cc_camss_top_gdsc ON (%#x)\n", rd(gcamcc + GARNET_CAMCC_CAMSS_TOP_GDSCR));
						} else {
							say("cam: 8: cam_cc_camss_top_gdsc TIMEOUT (%#x)\n", rd(gcamcc + GARNET_CAMCC_CAMSS_TOP_GDSCR));
						}
					}
				}
			}

			/* Probe primary rear (cam-sensor0, wide): VIO=DVDD1(1.8V), AVDD=AVDD2(2.2V), DVDD=GPIO67(1.04V). */
			{
				uint8_t rb_en = 0;
				uint32_t sp = 0, sc = 0, sb = 0;
				bool mclk3_on = false;

				(void)garnet_wl_write(&qup2_bus, GARNET_WL2866D_REG_EN, 0x09);
				(void)garnet_wl_read(&qup2_bus, GARNET_WL2866D_REG_EN, &rb_en);
				say("cam: 7: wide en=0x09 readback=0x%02x\n", rb_en);
				wr(GPIO_IO(GARNET_GPIO_WIDE_VDIG), 2);
				wr(GPIO_CFG(GARNET_GPIO_WIDE_VDIG), CFG_OUTPUT | CFG_DRIVE_MA(2));
				if (gdsc_on) {
					mclk3_on = garnet_mclk_on(gcamcc, GARNET_GPIO_WIDE_MCLK3, 2,
					    GARNET_CAMCC_MCLK3_CMD_RCGR, GARNET_CAMCC_MCLK3_CBCR, &sp, &sc, &sb);
				}
				wr(GPIO_IO(GARNET_GPIO_WIDE_RST), 0);
				wr(GPIO_CFG(GARNET_GPIO_WIDE_RST), CFG_OUTPUT | CFG_DRIVE_MA(2));
				wait_ms(2);
				wr(GPIO_IO(GARNET_GPIO_WIDE_RST), 2);
				wait_ms(5);
				garnet_cci_probe_sensor("wide-cci0m1", 51, 52, wide_addrs, sizeof(wide_addrs));
				if (mclk3_on) {
					garnet_mclk_off(gcamcc, GARNET_GPIO_WIDE_MCLK3,
					    GARNET_CAMCC_MCLK3_CMD_RCGR, GARNET_CAMCC_MCLK3_CBCR, sp, sc, sb);
				}
			}

			/* Probe selfie (cam-sensor2, front): VIO=DVDD1(1.8V), AVDD=AVDD1(2.8V), DVDD=pm6450_l15(ldob15,1.22V). */
			{
				uint8_t rb_en = 0;
				uint32_t ldob15_base = 0, sp = 0, sc = 0, sb = 0;
				bool l15_on = false, mclk1_on = false;

				(void)garnet_wl_write(&qup2_bus, GARNET_WL2866D_REG_EN, 0x05);
				(void)garnet_wl_read(&qup2_bus, GARNET_WL2866D_REG_EN, &rb_en);
				say("cam: 7: front en=0x05 readback=0x%02x\n", rb_en);
				l15_on = garnet_ldob15_set(true, 1220, &ldob15_base);
				wait_ms(2);
				if (gdsc_on) {
					mclk1_on = garnet_mclk_on(gcamcc, GARNET_GPIO_FRONT_MCLK1, 4,
					    GARNET_CAMCC_MCLK1_CMD_RCGR, GARNET_CAMCC_MCLK1_CBCR, &sp, &sc, &sb);
				}
				wr(GPIO_IO(GARNET_GPIO_FRONT_RST), 0);
				wr(GPIO_CFG(GARNET_GPIO_FRONT_RST), CFG_OUTPUT | CFG_DRIVE_MA(2));
				wait_ms(2);
				wr(GPIO_IO(GARNET_GPIO_FRONT_RST), 2);
				wait_ms(5);
				garnet_cci_probe_sensor("front-cci1m0", 53, 54, front_addrs, sizeof(front_addrs));
				if (mclk1_on) {
					garnet_mclk_off(gcamcc, GARNET_GPIO_FRONT_MCLK1,
					    GARNET_CAMCC_MCLK1_CMD_RCGR, GARNET_CAMCC_MCLK1_CBCR, sp, sc, sb);
				}
				if (l15_on) {
					(void)garnet_ldob15_set(false, 0, &ldob15_base);
				}
			}

			if (gcamcc != 0 && (save_gdscr & GDSC_COLLAPSE) != 0) {
				wr(gcamcc + GARNET_CAMCC_CAMSS_TOP_GDSCR, save_gdscr);
				(void)garnet_cam_wait_bits(gcamcc, GARNET_CAMCC_CAMSS_TOP_GDSCR, GDSC_ON, 0, 50);
			}
			if (ggcc != 0 && gcc_ahb_enabled) {
				wr(ggcc + GARNET_GCC_CAMERA_AHB_CBCR, save_gcc_ahb);
				(void)garnet_cam_wait_bits(ggcc, GARNET_GCC_CAMERA_AHB_CBCR, CBCR_OFF, CBCR_OFF, 50);
			}

			/* Restore WL2866D state cleanly. */
			(void)garnet_wl_write(&qup2_bus, GARNET_WL2866D_REG_EN, save_en);
			(void)garnet_wl_write(&qup2_bus, GARNET_WL2866D_DVDD1, save_d1);
			(void)garnet_wl_write(&qup2_bus, GARNET_WL2866D_AVDD1, save_a1);
			(void)garnet_wl_write(&qup2_bus, GARNET_WL2866D_AVDD2, save_a2);
		}
		wr(GPIO_IO(GARNET_GPIO_WIDE_RST), save_wrst_io);
		wr(GPIO_CFG(GARNET_GPIO_WIDE_RST), save_wrst_cfg);
		wr(GPIO_IO(GARNET_GPIO_FRONT_RST), save_frst_io);
		wr(GPIO_CFG(GARNET_GPIO_FRONT_RST), save_frst_cfg);
		wr(GPIO_IO(GARNET_GPIO_WIDE_VDIG), save_vdig_io);
		wr(GPIO_CFG(GARNET_GPIO_WIDE_VDIG), save_vdig_cfg);
		wr(GPIO_IO(GARNET_GPIO_WL2866D_EN), save_en_io);
		wr(GPIO_CFG(GARNET_GPIO_WL2866D_EN), save_en_cfg);
		say("cam: 7: Stage %u probe complete; all rails and GPIOs restored\n", garnet_cam_level);
	}
	thread_terminate(current_thread());
}

void
hakios_camera_init(void)
{
	thread_t thread;

	if (hakios_board()->name != NULL && strcmp(hakios_board()->name, "garnet") == 0 &&
	    PE_parse_boot_argn("camera", &garnet_cam_level, sizeof(garnet_cam_level)) && garnet_cam_level != 0) {
		if (garnet_cam_level > 4) {
			garnet_cam_level = 4;
		}
		if (kernel_thread_start(garnet_cam_thread, NULL, &thread) == KERN_SUCCESS) {
			thread_deallocate(thread);
		}
		return;
	}
	if (!PE_parse_boot_argn("cam", &level, sizeof(level)) || level == 0) {
		return;
	}
	if (!hakios_board_has(HAKIOS_HAS_CAMERA_SM7325) && !hakios_board_has(HAKIOS_HAS_CAMERA_SM7435)) {
		say("camera: disabled: this board's board.dts lists no \"camera-sm7325\" or \"camera-sm7435\"\n");
		level = 0;
		return;
	}
	if (!sensors_from_board()) {
		level = 0;
		return;
	}
	pmic_bus.pins.sda = hakios_board()->cameras.pmic_sda;
	pmic_bus.pins.scl = hakios_board()->cameras.pmic_scl;
	if (!IS_SM7435() && (hakios_board()->spmi.core == 0 || hakios_board()->spmi.channels == 0)) {
		say("camera: disabled: the SoC file's spmi { } does not say where the arbiter and its channels are\n");
		level = 0;
		return;
	}
	if (hakios_board()->pins.tlmm == 0 || hakios_board()->clocks.gcc == 0 || hakios_board()->rpmh.cmd_db == 0 ||
	    hakios_board()->smmu.apps == 0 || hakios_board()->camera.camcc == 0 || hakios_board()->camera.ife == 0 ||
	    hakios_board()->camera.csid == 0 || hakios_board()->camera.csiphy == 0) {
		say("camera: disabled: the SoC file does not say where the pins, the clock controller, RPMh, the SMMU and the "
		    "camera subsystem's blocks are (pins { }, clocks { }, rpmh { }, smmu { }, camera { })\n");
		level = 0;
		return;
	}
	level = level > 5 ? 5 : level;
	uint32_t fake_n = 0;

	fake = level == 5 && PE_parse_boot_argn("cam_fake", &fake_n, sizeof(fake_n)) && fake_n != 0;
	if (level >= 3) {
		/*
		 * Memory in one piece for the host (cam_keep_mb, default 24: a 12-megapixel NV12 picture of cam=5,
		 * or two frames of cam=3 and cam=4 up to 12 MB each), taken now, while the system's memory still
		 * is in large pieces.
		 */
		uint32_t keep_mb = 24;

		(void)PE_parse_boot_argn("cam_keep_mb", &keep_mb, sizeof(keep_mb));
		keep_bytes = (uint64_t)(keep_mb > 64 ? 64 : keep_mb) << 20;
		if (keep_bytes != 0 && kmem_alloc_contig(kernel_map, &keep, keep_bytes, PAGE_MASK, 0, 0, KMA_KOBJECT | KMA_ZERO | KMA_DATA,
		    VM_KERN_MEMORY_IOKIT) != KERN_SUCCESS) {
			printf("camera: no memory in one piece for a picture for the host (%u MB)\n", keep_mb);
			keep = 0;
			keep_bytes = 0;
		}
	}
	if (kernel_thread_start(camera_thread, NULL, &thread) == KERN_SUCCESS) {
		thread_deallocate(thread);
	}
}

/* At the run's end and on a panic's way out: whatever was switched on, off. */
void
hakios_camera_quiesce(void)
{
	if (level < 2 || tlmm == 0) {
		return;
	}
	leaving = true;
	broken = false;                 /* (one last time, whatever went before) */
	csiphy_down();
	titan_down();
	af_down();                      /* (the lens motor's supply vote too: it stayed on after the kernel had left) */
	power_down();
}
