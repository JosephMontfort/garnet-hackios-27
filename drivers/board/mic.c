/*
 * The microphones on a WCD938x codec, through the audio DSP. The codec's reset pin is the board's
 * mic { }, the LPASS blocks the SoC file's lpass { }. The numbers below were found on the first phone,
 * from Android's own live device tree, its mixer paths (fw-audio/android/) and the vendor's open kernel (techpack/audio: asoc/codecs/bolero/, asoc/codecs/wcd938x/,
 * soc/swr-mstr-ctrl.c, soc/pinctrl-lpi.c, dsp/q6afe.c, asoc/codecs/audio-ext-clk-up.c). Nothing
 * here happens unless boot-arg mic=N asks for it, with adsp=1 (board/adsp.c), which calls
 * hakios_mic_dsp_up() once the DSP's audio services are up.
 *
 * The main microphone under Android (mixer paths "handset-mic" = "amic1", "audio-record"): the
 * analog microphone at ADC1 of the WCD938x codec, whose samples go over SoundWire (the TX master
 * of the LPASS's digital codec, "bolero") into decimator 1 of the TX macro, out of it through the
 * codec DMA interface TX_CDC_DMA_TX_3, the AFE's port, into a stream that is read (ASM). Before any
 * of it: the LPASS's own clocks, which the DSP gives out (Android's audio-ref-clk nodes):
 *   lpass_core_hw_vote   AFE_CMD_REMOTE_LPASS_CORE_HW_VOTE_REQUEST, block 3 ("LPASS_HW_MACRO")
 *   lpass_audio_hw_vote  the same, block 4 ("LPASS_HW_DCODEC")
 *   tx_core_clk          AFE clock 0x30c at 19.2 MHz (qcom,codec-lpass-clk-id, -ext-clk-freq)
 *   tx_npl_clk           AFE clock 0x30d at 19.2 MHz
 * Without them the macros' registers are not to be touched at all: an access to a block without
 * its clock may hang the bus.
 *
 *   mic=1    a look: the votes and the two clocks asked for, then -- only if all four were given --
 *            the registers of the TX and VA macros, of the TX SoundWire master, of the LPASS pins
 *            the master uses and of the codec's reset pin read (nothing written to any of them);
 *            then the clocks and the votes given back
 *   mic=2    ... and the codec brought up far enough to answer on SoundWire, nothing of it set:
 *            its supplies as the boot chain leaves them (L18B and BoB are on: the codec answers; nothing
 *            of the PMICs is touched), its reset released (GPIO83 low 20 us, then high, 16 mA:
 *            msm-cdc-pinctrl's two states), the master's pins to their active state (LPASS GPIOs
 *            0, 1, 2, 14: function 1, 2 mA, slew rate 1; the clock without a pull, the data with a
 *            keeper), the TX macro's clocks as tx_macro_tx_va_mclk_enable() starts them (bolero's
 *            "fs-gen-sequence" in the VA macro, FREQ_MCLK, MCLK_CONTROL, FS_CNT_CONTROL, the
 *            SoundWire clock with a reset), the master started as swrm_runtime_resume() and
 *            swrm_master_init() start it (the frame 50 rows x 2 columns, auto-enumeration, its
 *            interrupts' masks), the codec's TX device waited for (ID 0x000d01170223, the tree's
 *            wcd938x-tx-slave) and its chip ID read over SoundWire. Then all of it undone, in reverse:
 *            the codec back in reset, the pins and registers as they were found
 *   mic=3    ... and the main microphone listened to for mic_secs seconds (default 10, at most 600)
 *            the way Android records from it: the codec set up as wcd938x_bind() and
 *            wcd938x_init_reg() set it up (its interrupts as edges, the mic biases' 2750 mV, its
 *            bias and sleep registers); the DSP's side (a stream read through our memory, ASM
 *            session 2; a device path for recording, ADM; the codec DMA port TX_CDC_DMA_TX_3, AFE
 *            port 0xB037, 48 kHz, 16 bits, one channel: decimator 1); the TX macro's decimator 1 fed
 *            from SWR_MIC0 (the mixer controls "TX DEC1 MUX" SWR_MIC, "TX SMIC MUX1" SWR_MIC0, and
 *            tx_macro_enable_dec()); "MIC BIAS1" and ADC1 in "low power" mode, "ADC1 Volume" 6 (Xiaomi's
 *            mixer paths); the SoundWire port with the bus as Android has it for its handset
 *            microphones (see datapath_on()); then the decimator unmuted after 200 ms and its
 *            filter settled after 300 ms, as tx-macro's delayed work does. Each second's level goes
 *            to the log; with rec_sound=N rec_sound_mic=1 the samples go into the recording that
 *            ./bench sound fetches. Every register write is read back (a few registers that read 0
 *            whatever is written, as on Android, are said so); any mismatch or a DSP command
 *            refused stops it all. Tests: mic_input=0 (decimator 1 fed from ZERO: exact silence),
 *            mic_adc=0 (ADC1 left off), mic_test=1 (no mic bias), mic_test=2 (ADC1's input held),
 *            mic_main=1 (the bus and ports of Android's one-microphone tables: a tone, not the room),
 *            mic_tap=1 with haptic=5 (the vibration motor from 2 s to 3 s of listening, once in a run:
 *            the motor's 175.5 Hz in the samples)
 *
 * What is asked for is given back at the end, and before the DSP is shut down (hakios_mic_dsp_down()).
 */
#include <kern/clock.h>
#include <kern/locks.h>
#include <kern/thread.h>
#include <libkern/libkern.h>
#include <libkern/OSAtomic.h>
#include <kern/kalloc.h>
#include <mach/mach_types.h>
#include <miscfs/devfs/devfs.h>
#include <pexpert/pexpert.h>
#include <sys/conf.h>
#include <sys/board/audio.h>
#include <sys/board/input.h>
#include <sys/systm.h>
#include <sys/uio.h>

#include "kernel.h"
#include "cache.h"
#include "board.h"
#include "time.h"
#include "audioreach.h"
#include "cmd_db.h"

extern void hakios_rpmh_lock(void);
extern void hakios_rpmh_unlock(void);

static LCK_GRP_DECLARE(mic_lock_group, "hakios-mic");
static LCK_MTX_DECLARE(mic_lock, &mic_lock_group);      /* what is asked for, and given back */

static uint32_t level;
static bool running;

static int say(const char *format, ...) __printflike(1, 2);

/*
 * Every line is kept as well, and all of them said again at the run's end (hakios_mic_quiesce()):
 * the log of a run keeps its beginning and its end, and this happens in between.
 */
#define KEPT_LINES              400
static char kept[KEPT_LINES][168];
static unsigned kept_count;

static int
say(const char *format, ...)
{
	char line[400];
	va_list list;
	int length;

	va_start(list, format);
	length = vsnprintf(line, sizeof(line), format, list);
	va_end(list);
	for (const char *c = line; *c != 0; c++) {
		loader_log_putc(*c);
	}
	printf("%s", line);
	strlcpy(kept[kept_count++ % KEPT_LINES], line, sizeof(kept[0]));
	return length;
}

/* A line that says all went as it should: not said again in Darwin's later recordings (mic=4), where it is the same each time. */
static bool quiet;
#define note(...)       do { if (!quiet) { say(__VA_ARGS__); } } while (0)

void
hakios_mic_quiesce(void)
{
	if (kept_count == 0) {
		return;
	}
	for (const char *c = "mic: what happened in this run, again:\n"; *c != 0; c++) {
		loader_log_putc(*c);
	}
	for (unsigned i = kept_count > KEPT_LINES ? kept_count - KEPT_LINES : 0; i < kept_count; i++) {
		loader_log_putc('>');
		loader_log_putc(' ');
		const char *line = kept[i % KEPT_LINES];
		size_t length = strlen(line);

		for (const char *c = line; *c != 0; c++) {
			loader_log_putc(*c);
		}
		if (length == 0 || line[length - 1] != '\n') {
			loader_log_putc('\n');
		}
	}
}

#define HAKIOS_MMIO_EXACT
#include "mmio.h"
#include "rpmh.h"

static bool broken;                     /* a write that did not read back: nothing more is written, all is undone */
static char last_write[120] = "nothing written";

struct block {
	const char *name;
	uint32_t phys, size;
	vm_offset_t base;
};

static uint32_t
get(struct block *b, const char *name, uint32_t offset)
{
	uint32_t value;

	if (b->base == 0) {
		b->base = ml_io_map(b->phys, b->size);
	}
	value = rd(b->base + offset);
	note("mic: %s %s (%#x) = %#x\n", b->name, name, b->phys + offset, value);
	return value;
}

/*
 * A register written (and read back, unless `check' is 0: some bits clear themselves). A write that
 * does not read back as written (in the bits of `check') stops the bring-up.
 */
static bool
put(struct block *b, const char *name, uint32_t offset, uint32_t value, uint32_t check)
{
	uint32_t back;

	if (broken) {
		return false;
	}
	if (b->base == 0) {
		b->base = ml_io_map(b->phys, b->size);
	}
	snprintf(last_write, sizeof(last_write), "%#x to %s %s (%#x)", value, b->name, name, b->phys + offset);
	wr(b->base + offset, value);
	back = rd(b->base + offset);
	if ((back & check) != (value & check)) {
		say("mic: %s %s (%#x) <- %#x, but it reads %#x: STOPPING HERE\n", b->name, name, b->phys + offset, value, back);
		broken = true;
		return false;
	}
	note("mic: %s %s (%#x) <- %#x%s\n", b->name, name, b->phys + offset, value, check ? ", reads back" : "");
	return true;
}

/* only the bits of `mask' changed */
static bool
put_bits(struct block *b, const char *name, uint32_t offset, uint32_t mask, uint32_t value)
{
	uint32_t now;

	if (b->base == 0) {
		b->base = ml_io_map(b->phys, b->size);
	}
	now = rd(b->base + offset);
	return put(b, name, offset, (now & ~mask) | (value & mask), mask);
}

/* ---- the DSP: votes and clocks ------------------------------------------------------------------- */

#define APR_SVC_AFE                             4
#define APR_BASIC_RSP_RESULT                    0x000110e8u
#define APR_WAIT_MS                             1000
#define AFE_SVC_CMD_SET_PARAM                   0x000100f3u
#define AFE_MODULE_CLOCK_SET                    0x0001028fu
#define AFE_PARAM_ID_CLOCK_SET                  0x00010290u
#define AFE_CMD_REMOTE_LPASS_CORE_HW_VOTE_REQUEST       0x000100f4u
#define AFE_CMD_RSP_REMOTE_LPASS_CORE_HW_VOTE_REQUEST   0x000100f5u
#define AFE_CMD_REMOTE_LPASS_CORE_HW_DEVOTE_REQUEST     0x000100f6u
#define LPASS_HW_MACRO_BLOCK                    3
#define LPASS_HW_DCODEC_BLOCK                   4
#define CLOCK_TX_CORE                           0x30c
#define CLOCK_TX_NPL                            0x30d
#define CLOCK_HZ                                19200000
#define CLOCK_COUPLE_NO                         1

static bool unanswered;                 /* the last command() had no answer (the DSP may have done it all the same) */

/*
 * The DSP did not answer a request whose answer carries the handle it is given back with (a vote, our
 * memory's map, a device path): if it was done, it cannot be undone. Nothing more is asked of the DSP
 * for the microphone until the run ends, so that no more of it is left held.
 */
static bool dsp_held;

static void
held(const char *what)
{
	say("mic: %s: NO ANSWER; if the DSP did it, it cannot be given back without the answer's handle: the microphone "
	    "stays off until the run ends\n", what);
	dsp_held = true;
	broken = true;
}

static bool
command(const char *what, uint8_t service, uint32_t opcode, const void *payload, uint32_t length, uint32_t wanted,
    struct hakios_apr_answer *answer)
{
	struct hakios_apr_answer local;

	if (answer == NULL) {
		answer = &local;
	}
	unanswered = !hakios_adsp_apr(service, 0, 0, opcode, payload, length, APR_WAIT_MS, answer);
	if (unanswered) {
		say("mic: %s (opcode %#x): NO ANSWER\n", what, opcode);
		return false;
	}
	if (answer->opcode == APR_BASIC_RSP_RESULT && answer->words[0] == opcode) {
		if (answer->words[1] == 0) {
			note("mic: %s: done\n", what);
		} else {
			say("mic: %s: REFUSED: %s\n", what, hakios_apr_status_name(answer->words[1]));
		}
		return answer->words[1] == 0 && wanted == 0;
	}
	if (wanted != 0 && answer->opcode == wanted) {
		return true;
	}
	say("mic: %s: an answer not expected: opcode %#x, %u bytes: %#x %#x\n", what, answer->opcode, answer->length,
	    answer->words[0], answer->words[1]);
	return false;
}

struct afe_param {
	uint32_t module, param;
	uint16_t size, reserved;
} __attribute__((packed));

struct afe_clock_set {
	uint32_t version, id, hz;
	uint16_t attribute, root;
	uint32_t enable;
} __attribute__((packed));

static bool
afe_service_param(const char *what, uint32_t module, uint32_t param, const void *data, uint16_t size)
{
	uint8_t packet[16 + sizeof(struct afe_param) + 64];
	uint32_t *head = (uint32_t *)packet;
	struct afe_param *p = (struct afe_param *)(packet + 16);

	bzero(packet, sizeof(packet));
	head[0] = (uint32_t)sizeof(*p) + size;          /* payload size; address 0 and handle 0: in band */
	p->module = module;
	p->param = param;
	p->size = size;
	memcpy(packet + 16 + sizeof(*p), data, size);
	return command(what, APR_SVC_AFE, AFE_SVC_CMD_SET_PARAM, packet, 16 + (uint32_t)sizeof(*p) + size, 0, NULL);
}

#define MIC_GPR_PORT            0x2010u
#define MIC_GPR_DATA_PORT       0x2011u
#define MIC_AR_SG_CAP           0x4e03u
#define MIC_AR_SG_DEV           0x4e07u
#define MIC_AR_CONT_CAP         0x4e03u
#define MIC_AR_CONT_DEV         0x4e07u
#define MIC_AR_CDC_IID          0x6070u
#define MIC_AR_CNV_IID          0x6022u
#define MIC_AR_ENC_IID          0x6023u
#define MIC_AR_RD_IID           0x6024u

/* Garnet WCD937x cdc-vdd-buck (pm6450_l20 / ldob20, 1.8 V) is disabled when idle in live Android. */
#define MIC_VRM_VOLTAGE         0x0u
#define MIC_VRM_ENABLE          0x4u
#define MIC_VRM_MODE            0x8u
#define MIC_VRM_MODE_HPM        7u

static bool ldob20_on;
static uint32_t ldob20_addr;

static void
codec_rail_set(bool on)
{
	const struct hakios_board *b = hakios_board();
	uint32_t addrs[3], vals[3];
	const char *err;
	static vm_offset_t rsc_base;

	if (b->lpass.tx_swr_hctl != 0 || b->rpmh.cmd_db == 0 || b->rpmh.rsc == 0) {
		return;
	}
	if (on && ldob20_on) {
		return;
	}
	if (!on && !ldob20_on) {
		return;
	}
	if (ldob20_addr == 0) {
		const struct cmd_db_header *db = (const struct cmd_db_header *)ml_io_map_wcomb(b->rpmh.cmd_db, b->rpmh.cmd_db_size);

		ldob20_addr = hakios_cmd_db_address(db, b->rpmh.cmd_db_size, "ldob20");
		if (ldob20_addr == 0 || ((ldob20_addr >> 16) & 0xf) != 4) {
			say("mic: ldob20 (cdc-vdd-buck): missing or unexpected RPMh addr %#x\n", ldob20_addr);
			ldob20_addr = 0;
			return;
		}
	}
	if (rsc_base == 0) {
		rsc_base = ml_io_map(b->rpmh.rsc, 0x10000);
	}
	if (on) {
		addrs[0] = ldob20_addr + MIC_VRM_VOLTAGE; vals[0] = 1800;
		addrs[1] = ldob20_addr + MIC_VRM_MODE;    vals[1] = MIC_VRM_MODE_HPM;
		addrs[2] = ldob20_addr + MIC_VRM_ENABLE;  vals[2] = 1;
	} else {
		addrs[0] = ldob20_addr + MIC_VRM_ENABLE;  vals[0] = 0;
		addrs[1] = ldob20_addr + MIC_VRM_MODE;    vals[1] = 0;
		addrs[2] = ldob20_addr + MIC_VRM_VOLTAGE; vals[2] = 0;
	}
	hakios_rpmh_lock();
	err = hakios_rpmh_send_rsc(rsc_base, b->rpmh.tcs_offset, addrs, vals, 3);
	hakios_rpmh_unlock();
	if (err == NULL) {
		ldob20_on = on;
		note("mic: ldob20 (cdc-vdd-buck, 1.8 V) %s via RPMh\n", on ? "enabled" : "disabled");
		if (on) {
			sleep_ms(2);
		}
	} else {
		say("mic: ldob20 %s failed: %s\n", on ? "enable" : "disable", err);
	}
}

static bool
afe_clock(const char *what, uint32_t id, bool on)
{
	struct afe_clock_set clock = { 1, id, CLOCK_HZ, CLOCK_COUPLE_NO, 0, on };

	if (hakios_adsp_is_gpr()) {
		return ar_prm_clock(MIC_GPR_PORT, id, on ? CLOCK_HZ : 0);
	}
	return afe_service_param(what, AFE_MODULE_CLOCK_SET, AFE_PARAM_ID_CLOCK_SET, &clock, sizeof(clock));
}

static uint32_t vote_handle[5];
static bool voted[5], core_clock, npl_clock, va_clock;

static bool
vote(uint32_t block, const char *client)
{
	struct {
		uint32_t block;
		char client[8];
	} __attribute__((packed)) request = { block, { 0 } };
	struct hakios_apr_answer answer;
	char what[80];

	if (hakios_adsp_is_gpr()) {
		uint32_t hw_id = (block == LPASS_HW_DCODEC_BLOCK) ? AR_PRM_HW_CORE_DCODEC : AR_PRM_HW_CORE_LPASS;

		if (!ar_prm_hw_core(MIC_GPR_PORT, hw_id, true)) {
			say("mic: Q6PRM hw core %u (%s) vote FAILED\n", hw_id, client);
			return false;
		}
		note("mic: Q6PRM hw core %u (%s) voted\n", hw_id, client);
		voted[block] = true;
		return true;
	}

	strlcpy(request.client, client, sizeof(request.client));
	snprintf(what, sizeof(what), "the LPASS's vote for block %u (\"%s\")", block, client);
	if (!command(what, APR_SVC_AFE, AFE_CMD_REMOTE_LPASS_CORE_HW_VOTE_REQUEST, &request, sizeof(request),
	    AFE_CMD_RSP_REMOTE_LPASS_CORE_HW_VOTE_REQUEST, &answer)) {
		if (unanswered) {
			held(what);
		}
		return false;
	}
	vote_handle[block] = answer.words[0];
	voted[block] = true;
	say("mic: %s: given, handle %u\n", what, vote_handle[block]);
	return true;
}

static void
devote(uint32_t block)
{
	uint32_t request[2] = { block, vote_handle[block] };
	char what[64];

	if (!voted[block]) {
		return;
	}
	if (hakios_adsp_is_gpr()) {
		uint32_t hw_id = (block == LPASS_HW_DCODEC_BLOCK) ? AR_PRM_HW_CORE_DCODEC : AR_PRM_HW_CORE_LPASS;

		(void)ar_prm_hw_core(MIC_GPR_PORT, hw_id, false);
		voted[block] = false;
		return;
	}
	snprintf(what, sizeof(what), "the LPASS's vote for block %u, given back", block);
	(void)command(what, APR_SVC_AFE, AFE_CMD_REMOTE_LPASS_CORE_HW_DEVOTE_REQUEST, request, sizeof(request), 0, NULL);
	voted[block] = false;
}

static bool
clocks_on(void)
{
	if (!vote(LPASS_HW_MACRO_BLOCK, "LPASS_HW_MACRO") || !vote(LPASS_HW_DCODEC_BLOCK, "LPASS_HW_DCODEC")) {
		return false;
	}
	/*
	 * Each clock taken before it is asked for: one the DSP did not answer for may be on all the same,
	 * and is turned off with the rest (an off for one that is not on is refused, and no harm)
	 */
	core_clock = true;
	if (!afe_clock("the TX macro's core clock (0x30c) at 19.2 MHz, on", CLOCK_TX_CORE, true)) {
		return false;
	}
	if (hakios_adsp_is_gpr() && hakios_board()->lpass.tx_swr_hctl == 0) {
		/* Garnet's va_swr_master@33b0000 lives under va-macro@33f0000: also ask Q6PRM for va_core_clk (0x307). */
		va_clock = afe_clock("the VA macro's core clock (0x307) at 19.2 MHz, on", AR_PRM_CLK_ID_VA_CORE_MCLK, true);
		if (!va_clock) {
			say("mic: Q6PRM va_core_clk (0x307) refused; continuing with TX clocks\n");
		}
	}
	npl_clock = true;
	return afe_clock("the TX macro's NPL clock (0x30d) at 19.2 MHz, on", CLOCK_TX_NPL, true);
}

static void
clocks_off(void)
{
	if (npl_clock) {
		(void)afe_clock("the TX macro's NPL clock, off", CLOCK_TX_NPL, false);
		npl_clock = false;
	}
	if (va_clock) {
		(void)afe_clock("the VA macro's core clock, off", AR_PRM_CLK_ID_VA_CORE_MCLK, false);
		va_clock = false;
	}
	if (core_clock) {
		(void)afe_clock("the TX macro's core clock, off", CLOCK_TX_CORE, false);
		core_clock = false;
	}
	devote(LPASS_HW_DCODEC_BLOCK);
	devote(LPASS_HW_MACRO_BLOCK);
}

/* ---- the blocks, read ------------------------------------------------------------------------------ */

/* (where each is: the SoC file's lpass { }, at the start) */
static struct block tx_macro = { "the TX macro", 0, 0x1000 };
static struct block va_macro = { "the VA macro", 0, 0x1000 };
static struct block tx_swr = { "the TX SoundWire master", 0, 0x2000 };
static struct block tx_hctl = { "the TX SoundWire master's HCTL", 0, 0x1000 };        /* the page of its register ... */
#define HCTL                    (hakios_board()->lpass.tx_swr_hctl & 0xfffu)            /* ... and where in it that is */
static struct block lpi = { "the LPASS pins", 0, 0x10000 };
static struct block tlmm = { "the pin controller", 0, 0x100000 };       /* where: the SoC file's pins { }, at the start */
/* the TX SoundWire's pins (the SoC file's lpass { } swr-tx-pins): the clock without a pull, the data lines pulled down */
#define SWR_PINS                (hakios_board()->lpass.swr_tx_pin_count)
#define SWR_PIN(i)              ((unsigned)hakios_board()->lpass.swr_tx_pins[i])
#define SWR_SLEW_BIT(i)         ((unsigned)hakios_board()->lpass.swr_tx_slew[i])
#define SWR_PULL(i)             ((i) == 0 ? 0u : 2u)

/* The codec's reset: which of the SoC's pins it is on is the board's mic { } (the codec node's reset-gpios). */
#define RESET_PIN               ((uint32_t)hakios_board()->mic.codec_reset)
#define TLMM_CFG_RESET          (0x1000 * RESET_PIN)
#define TLMM_IO_RESET           (0x1000 * RESET_PIN + 4)

/* "gpio83 " and what is said of it (for one line at a time: the text is the last asked for) */
static const char *
reset_name(const char *what)
{
	static char name[64];

	snprintf(name, sizeof(name), "gpio%u %s", RESET_PIN, what);
	return name;
}

static void
look(void)
{
	static const struct { const char *name; uint32_t offset; } tx[] = {
		{ "MCLK_CONTROL", 0x000 }, { "FS_CNT_CONTROL", 0x004 }, { "SWR_CONTROL", 0x008 }, { "TOP_CFG0", 0x080 },
		{ "SWR_CTRL", 0x088 }, { "FREQ_MCLK", 0x090 }, { "SWR_AMIC0_CTL", 0x0d0 }, { "SWR_AMIC1_CTL", 0x0d4 },
	}, va[] = {
		{ "MCLK_CONTROL", 0x000 }, { "FS_CNT_CONTROL", 0x004 }, { "TOP_CFG0", 0x080 },
	}, swr[] = {
		{ "COMP_HW_VERSION", 0x000 }, { "COMP_CFG", 0x004 }, { "COMP_STATUS", 0x014 }, { "COMP_PARAMS", 0x100 },
		{ "COMP_MASTER_ID", 0x104 }, { "INTERRUPT_STATUS", 0x200 }, { "ENUMERATOR_CFG", 0x500 },
		{ "ENUMERATOR_STATUS", 0x504 }, { "MCP_FRAME_CTRL_BANK0", 0x101c }, { "MCP_BUS_CTRL", 0x1044 },
		{ "MCP_CFG", 0x1048 }, { "MCP_STATUS", 0x104c }, { "MCP_SLV_STATUS", 0x1090 },
	};
	for (size_t i = 0; i < sizeof(tx) / sizeof(tx[0]); i++) {
		(void)get(&tx_macro, tx[i].name, tx[i].offset);
	}
	for (size_t i = 0; i < sizeof(va) / sizeof(va[0]); i++) {
		(void)get(&va_macro, va[i].name, va[i].offset);
	}
	for (unsigned i = 0; i < SWR_PINS; i++) {
		char name[48];

		snprintf(name, sizeof(name), "gpio%u config (SoundWire TX)", SWR_PIN(i));
		(void)get(&lpi, name, 0x1000 * SWR_PIN(i));
		snprintf(name, sizeof(name), "gpio%u in/out", SWR_PIN(i));
		(void)get(&lpi, name, 0x1000 * SWR_PIN(i) + 4);
	}
	(void)get(&tlmm, reset_name("config (the codec's reset)"), TLMM_CFG_RESET);
	(void)get(&tlmm, reset_name("in/out"), TLMM_IO_RESET);
	/* (last: the master is a block of its own, and not yet known; with its version above 1.5.1 the votes are all it needs) */
	for (size_t i = 0; i < sizeof(swr) / sizeof(swr[0]); i++) {
		(void)get(&tx_swr, swr[i].name, swr[i].offset);
	}
	if (hakios_board()->lpass.tx_swr_hctl != 0) {
		(void)get(&tx_hctl, "HCTL", HCTL);
	}
}

/* ---- the codec's reset, the master's pins ------------------------------------------------------------ */

static uint32_t found_reset_cfg, found_reset_io;
static bool reset_taken;

static bool
reset_release(void)
{
	if (tlmm.base == 0) {
		tlmm.base = ml_io_map(tlmm.phys, tlmm.size);
	}
	found_reset_cfg = rd(tlmm.base + TLMM_CFG_RESET);
	found_reset_io = rd(tlmm.base + TLMM_IO_RESET);
	reset_taken = true;
	/* the sleep state: gpio, 16 mA, no pull, output low; 20 us; the active state: output high */
	if (!put(&tlmm, reset_name("out (the codec's reset)"), TLMM_IO_RESET, 0, 2) ||
	    !put(&tlmm, reset_name("config: gpio, 16 mA, no pull, output"), TLMM_CFG_RESET, 0x3c0, 0x3ff)) {
		return false;
	}
	spin_us(30);
	if (!put(&tlmm, reset_name("out: high (the codec out of reset)"), TLMM_IO_RESET, 2, 2)) {
		return false;
	}
	spin_us(30);
	return true;
}

static void
reset_restore(void)
{
	if (!reset_taken) {
		return;
	}
	broken = false;         /* (putting back is done whatever went before) */
	(void)put(&tlmm, reset_name("out: low (the codec in reset)"), TLMM_IO_RESET, 0, 2);
	(void)put(&tlmm, reset_name("config, as it was found"), TLMM_CFG_RESET, found_reset_cfg, 0x3ff);
	(void)put(&tlmm, reset_name("out, as it was found"), TLMM_IO_RESET, found_reset_io & 2, 2);
	reset_taken = false;
}

static struct block lpi_slew = { "the LPASS pins' slew rates", 0, 0x1000 };     /* where: the SoC file's lpass { } */
static uint32_t found_pin_cfg[4], found_pin_dir[4], found_slew, slew_mask;   /* (the slew bits the pins have) */
static bool pins_taken;

/* where each block is: the SoC file's pins { } and lpass { } */
static void
blocks_from_board(void)
{
	tlmm.phys = hakios_board()->pins.tlmm;
	tx_macro.phys = hakios_board()->lpass.tx_macro;
	va_macro.phys = hakios_board()->lpass.va_macro;
	tx_swr.phys = hakios_board()->lpass.tx_swr;
	tx_hctl.phys = hakios_board()->lpass.tx_swr_hctl & ~0xfffu;
	lpi.phys = hakios_board()->lpass.lpi;
	lpi_slew.phys = hakios_board()->lpass.lpi_slew;
}

static bool
pins_on(void)
{
	uint32_t slew;

	if (lpi.base == 0) {
		lpi.base = ml_io_map(lpi.phys, lpi.size);
	}
	if (lpi_slew.base == 0) {
		lpi_slew.base = ml_io_map(lpi_slew.phys, lpi_slew.size);
	}
	for (unsigned i = 0; i < SWR_PINS; i++) {
		found_pin_cfg[i] = rd(lpi.base + 0x1000 * SWR_PIN(i));
		found_pin_dir[i] = rd(lpi.base + 0x1000 * SWR_PIN(i) + 4);
	}
	found_slew = rd(lpi_slew.base);
	pins_taken = true;
	slew = found_slew;
	for (unsigned i = 0; i < SWR_PINS; i++) {
		slew = (slew & ~(3u << SWR_SLEW_BIT(i))) | (1u << SWR_SLEW_BIT(i));
		slew_mask |= 3u << SWR_SLEW_BIT(i);
	}
	if (!put(&lpi_slew, "slew rates: 1 for the SoundWire's pins", 0, slew, slew_mask)) {
		return false;
	}
	for (unsigned i = 0; i < SWR_PINS; i++) {
		/* [1:0] pull, [5:2] function, [8:6] drive (mA / 2 - 1), [9] output: function 1, 4 mA (live Garnet DT), not an output */
		uint32_t drive = (hakios_board()->lpass.tx_swr_hctl == 0) ? (1u << 6) : 0u;
		uint32_t cfg = (found_pin_cfg[i] & ~0x3ffu) | SWR_PULL(i) | (1u << 2) | drive;

		if (!put(&lpi, i == 0 ? "the SoundWire TX clock's pin" : "a SoundWire TX data pin", 0x1000 * SWR_PIN(i), cfg, 0x3ff) ||
		    !put(&lpi, "its direction: in", 0x1000 * SWR_PIN(i) + 4, 0, 2)) {
			return false;
		}
	}
	return true;
}

static void
pins_restore(void)
{
	if (!pins_taken) {
		return;
	}
	broken = false;
	for (unsigned i = 0; i < SWR_PINS; i++) {
		(void)put(&lpi, "a pin, as it was found", 0x1000 * SWR_PIN(i), found_pin_cfg[i], 0x3ff);
		(void)put(&lpi, "its direction, as it was found", 0x1000 * SWR_PIN(i) + 4, found_pin_dir[i], 2);
	}
	(void)put(&lpi_slew, "slew rates, as they were found", 0, found_slew, slew_mask);
	pins_taken = false;
}

/* ---- the TX macro's clocks, the SoundWire master ----------------------------------------------------- */

#define TX_MCLK_CONTROL         0x000
#define TX_FS_CNT_CONTROL       0x004
#define TX_SWR_CONTROL          0x008
#define TX_FREQ_MCLK            0x090
#define VA_MCLK_CONTROL         0x000
#define VA_FS_CNT_CONTROL       0x004
#define VA_SWR_CONTROL          0x008
#define VA_TOP_CFG0             0x080

#define SWRM_COMP_CFG                   0x0004
#define SWRM_COMP_SW_RESET              0x0008
#define SWRM_COMP_FEATURE_CFG           0x0010          /* SWRM >= 1.7.0: 0x41e on port enable, 0x406 on disable */
#define SWRM_DIN_DP_PCM_PORT_CTRL(n)    (0x1054 + 0x100 * (n)) /* SWRM >= 1.7.0: 1 on port enable, 0 on disable */
#define SWRM_COMP_STATUS                0x0014
#define SWRM_LINK_MANAGER_EE            0x0018          /* SWRM >= 1.7.0 (Garnet swr_ctrl_dlkm.ko) */
#define SWRM_INTERRUPT_EN               0x0204
#define SWRM_INTERRUPT_CLEAR            0x0208
#define SWRM_CPU1_INTERRUPT_EN          0x0210
#define SWRM_CMD_FIFO_WR_CMD            0x0300
#define SWRM_CMD_FIFO_RD_CMD            0x0304
#define SWRM_CMD_FIFO_CMD               0x0308
#define SWRM_CMD_FIFO_STATUS            0x030c
#define SWRM_CMD_FIFO_CFG               0x0314
#define SWRM_CMD_FIFO_RD_FIFO           0x0318
#define SWRM_ENUMERATOR_CFG             0x0500
#define SWRM_ENUMERATOR_SLAVE_DEV_ID_1(m) (0x0530 + 0x8 * (m))
#define SWRM_ENUMERATOR_SLAVE_DEV_ID_2(m) (0x0534 + 0x8 * (m))
#define SWRM_MCP_FRAME_CTRL_BANK0       0x101c
#define SWRM_MCP_BUS_CTRL               0x1044
#define SWRM_MCP_CFG                    0x1048
#define SWRM_MCP_SLV_STATUS             0x1090
#define SWRM_INTERRUPT_STATUS_MASK      0x1fdfd
#define SWRM_INTERRUPT_STATUS_MASK_V17  0x001dfdfd      /* Garnet swrm_master_init() on hw >= 1.7.0 */
#define SWRM_VERSION_1_7_0              0x01070000u
#define SWR_BUS_HZ                      9600000         /* MCLK_FREQ: FREQ_MCLK 1 is 9.6 MHz */
#define SWR_ROWS                        50
#define SWR_COLUMNS                     2
#define SWR_FRAME_SYNC_HZ               4000
#define CODEC_TX_ID                     0x000d01170223ull       /* wcd938x-tx-slave */
#define CODEC_TX_ID_WCD937X             0x000a01170223ull       /* wcd937x-tx-slave (verified on live Garnet swr2) */
#define SWRS_SCP_INT_STATUS_MASK_1      0x41

static bool tx_clocks_taken, master_taken, swr_v17;
static uint32_t found_hctl;
static uint32_t swr_irq_mask = SWRM_INTERRUPT_STATUS_MASK;
static uint8_t read_id = 0;

static bool
tx_clocks_on(void)
{
	tx_clocks_taken = true;
	/* bolero_clk_rsc_fs_gen_request(): the tree's qcom,fs-gen-sequence, register, mask, value */
	return put_bits(&va_macro, "MCLK_CONTROL (fs-gen)", VA_MCLK_CONTROL, 0x01, 0x01) &&
	       put_bits(&va_macro, "FS_CNT_CONTROL (fs-gen)", VA_FS_CNT_CONTROL, 0x03, 0x03) &&
	       put_bits(&va_macro, "FS_CNT_CONTROL (fs-gen)", VA_FS_CNT_CONTROL, 0x03, 0x01) &&
	       put_bits(&va_macro, "TOP_CFG0 (fs-gen)", VA_TOP_CFG0, 0x02, 0x02) &&
	       /*
	        * tx_macro_mclk_enable(): "9.6 MHz MCLK" -- written as Android writes it; on the phone it reads
	        * 0 back whether the macro's clock runs or not (Android never reads it)
	        */
	       put(&tx_macro, "FREQ_MCLK: 9.6 MHz (it reads 0 back whatever is written)", TX_FREQ_MCLK, 1, 0) &&
	       put_bits(&tx_macro, "MCLK_CONTROL: on", TX_MCLK_CONTROL, 0x01, 0x01) &&
	       put_bits(&tx_macro, "FS_CNT_CONTROL: on", TX_FS_CNT_CONTROL, 0x01, 0x01) &&
	       /* va_swr_master (tx_swr_hctl == 0, e.g. Garnet 0x33b0000) is clocked by VA_SWR_CONTROL (0x33f0008),
	        * not TX_SWR_CONTROL (0x3220008) — live Garnet dmesg: lpass_cdc_va_macro_swrm_clock. */
	       (hakios_board()->lpass.tx_swr_hctl == 0
	        ? (put_bits(&va_macro, "VA SWR_CONTROL: reset", VA_SWR_CONTROL, 0x02, 0x02) &&
	           put_bits(&va_macro, "VA SWR_CONTROL: clock on", VA_SWR_CONTROL, 0x01, 0x01) &&
	           put_bits(&va_macro, "VA SWR_CONTROL: reset over", VA_SWR_CONTROL, 0x02, 0x00))
	        : (put_bits(&tx_macro, "SWR_CONTROL: reset", TX_SWR_CONTROL, 0x02, 0x02) &&
	           put_bits(&tx_macro, "SWR_CONTROL: clock on", TX_SWR_CONTROL, 0x01, 0x01) &&
	           put_bits(&tx_macro, "SWR_CONTROL: reset over", TX_SWR_CONTROL, 0x02, 0x00)));
}

static void
tx_clocks_off(void)
{
	if (!tx_clocks_taken) {
		return;
	}
	broken = false;
	if (hakios_board()->lpass.tx_swr_hctl == 0) {
		(void)put_bits(&va_macro, "VA SWR_CONTROL: clock off", VA_SWR_CONTROL, 0x01, 0x00);
	} else {
		(void)put_bits(&tx_macro, "SWR_CONTROL: clock off", TX_SWR_CONTROL, 0x01, 0x00);
	}
	(void)put_bits(&tx_macro, "FS_CNT_CONTROL: off", TX_FS_CNT_CONTROL, 0x01, 0x00);
	(void)put_bits(&tx_macro, "MCLK_CONTROL: off", TX_MCLK_CONTROL, 0x01, 0x00);
	(void)put(&tx_macro, "FREQ_MCLK: as at reset", TX_FREQ_MCLK, 0, 0);
	(void)put_bits(&va_macro, "TOP_CFG0 (fs-gen off)", VA_TOP_CFG0, 0x02, 0x00);
	(void)put_bits(&va_macro, "FS_CNT_CONTROL (fs-gen off)", VA_FS_CNT_CONTROL, 0x03, 0x00);
	(void)put_bits(&va_macro, "MCLK_CONTROL (fs-gen off)", VA_MCLK_CONTROL, 0x01, 0x00);
	tx_clocks_taken = false;
}

static uint32_t
swr_rd(uint32_t offset)
{
	if (tx_swr.base == 0) {
		tx_swr.base = ml_io_map(tx_swr.phys, tx_swr.size);
	}
	return rd(tx_swr.base + offset);
}

static bool
master_on(void)
{
	uint32_t ssp = SWR_BUS_HZ * 2 / (SWR_ROWS * SWR_COLUMNS * SWR_FRAME_SYNC_HZ), cfg;
	bool linked = false;

	if (hakios_board()->lpass.tx_swr_hctl != 0) {
		if (tx_hctl.base == 0) {
			tx_hctl.base = ml_io_map(tx_hctl.phys, tx_hctl.size);
		}
		found_hctl = rd(tx_hctl.base + HCTL);
		master_taken = true;
		/* "SW workaround to gate hw_ctl for SWR version >= 1.6" */
		if (!put(&tx_hctl, "HCTL: bit 1 cleared", HCTL, found_hctl & ~2u, 0x3)) {
			return false;
		}
		spin_us(505);
	} else {
		master_taken = true;
	}
	/* swrm_runtime_resume(): the reset written twice, as it does */
	if (!put(&tx_swr, "COMP_SW_RESET", SWRM_COMP_SW_RESET, 1, 0) || !put(&tx_swr, "COMP_SW_RESET", SWRM_COMP_SW_RESET, 1, 0)) {
		return false;
	}
	spin_us(100);
	{
		uint32_t hw = swr_rd(0x000);
		bool v17 = (hw >= SWRM_VERSION_1_7_0);
		uint32_t ee = 1u; /* qcom,swr-master-ee-val absent on Garnet va_swr_master -> default 1 (swrm_probe) */
		uint32_t bus_start = v17 ? (2u << ee) : 2u;
		uint32_t frame0 = (1u << 3) | ((ssp - 1u) << 16);

		swr_v17 = v17;
		swr_irq_mask = v17 ? SWRM_INTERRUPT_STATUS_MASK_V17 : SWRM_INTERRUPT_STATUS_MASK;
		if (!v17 && !put(&tx_swr, "MCP_BUS_CTRL", SWRM_MCP_BUS_CTRL, 1, 0)) {
			return false;
		}
		/* swrm_master_init() — verified byte-for-byte against Garnet swr_ctrl_dlkm.ko */
		cfg = (swr_rd(SWRM_MCP_CFG) & ~0x3e0000u) | (0x1fu << 17);
		if (!put(&tx_swr, "MCP_FRAME_CTRL_BANK0: 50 rows, 2 columns", SWRM_MCP_FRAME_CTRL_BANK0, frame0, 0xffffffff) ||
		    !put(&tx_swr, "ENUMERATOR_CFG: auto", SWRM_ENUMERATOR_CFG, 1, 1) ||
		    !put(&tx_swr, "MCP_CFG: 31 pings", SWRM_MCP_CFG, cfg, 0x3e0000) ||
		    !put(&tx_swr, "CMD_FIFO_CFG: 3 retries", SWRM_CMD_FIFO_CFG, 3, 0xff) ||
		    (v17 && !put(&tx_swr, "LINK_MANAGER_EE: 1", SWRM_LINK_MANAGER_EE, ee, 0)) ||
		    !put(&tx_swr, v17 ? "MCP_BUS_CTRL: 2 << ee (4)" : "MCP_BUS_CTRL", SWRM_MCP_BUS_CTRL, bus_start, 0) ||
		    !put(&tx_swr, "COMP_CFG: interrupts as pulses", SWRM_COMP_CFG, 2, 0) ||
		    !put(&tx_swr, "INTERRUPT_CLEAR", SWRM_INTERRUPT_CLEAR, 0xffffffff, 0) ||
		    (!v17 && !put(&tx_swr, "INTERRUPT_EN", SWRM_INTERRUPT_EN, swr_irq_mask, 0)) ||
		    !put(&tx_swr, "CPU1_INTERRUPT_EN", SWRM_CPU1_INTERRUPT_EN, swr_irq_mask, 0) ||
		    !put(&tx_swr, "COMP_CFG: on", SWRM_COMP_CFG, 3, 0)) {
			return false;
		}
		for (int i = 0; i < 100 && !linked; i++) {
			linked = swr_rd(SWRM_COMP_STATUS) & 1;
			if (!linked) {
				spin_us(510);
			}
		}
		/* Garnet swrm_master_init() writes literal 0x8 (ssp=0) to MCP_FRAME_CTRL_BANK0; retry once if ssp=47 stalled. */
		if (!linked && v17) {
			(void)put(&tx_swr, "MCP_FRAME_CTRL_BANK0: retry 0x8", SWRM_MCP_FRAME_CTRL_BANK0, 0x8, 0xffffffff);
			(void)put(&tx_swr, "MCP_BUS_CTRL: retry 4", SWRM_MCP_BUS_CTRL, bus_start, 0);
			(void)put(&tx_swr, "COMP_CFG: retry on", SWRM_COMP_CFG, 3, 0);
			for (int i = 0; i < 100 && !linked; i++) {
				linked = swr_rd(SWRM_COMP_STATUS) & 1;
				if (!linked) {
					spin_us(510);
				}
			}
		}
		say("mic: the SoundWire link %s (COMP_STATUS %#x, hw %#x, ee %u, bus %#x)\n",
		    linked ? "IS UP" : "DID NOT COME UP", swr_rd(SWRM_COMP_STATUS), hw, v17 ? swr_rd(SWRM_LINK_MANAGER_EE) : 0,
		    swr_rd(SWRM_MCP_BUS_CTRL));
		if (!linked) {
			say("mic: SWR diag: hw=%#x params=%#x cfg=%#x ee=%#x bus=%#x irq=%#x ien=%#x/%#x enum=%#x/%#x frame=%#x mcp_cfg=%#x mcp=%#x fifo=%#x slv=%#x\n",
			    hw, swr_rd(0x100), swr_rd(0x004), swr_rd(SWRM_LINK_MANAGER_EE), swr_rd(SWRM_MCP_BUS_CTRL),
			    swr_rd(0x200), swr_rd(SWRM_INTERRUPT_EN), swr_rd(SWRM_CPU1_INTERRUPT_EN),
			    swr_rd(0x500), swr_rd(0x504), swr_rd(0x101c), swr_rd(0x1048), swr_rd(0x104c),
			    swr_rd(SWRM_CMD_FIFO_CFG), swr_rd(0x1090));
			return false;
		}
	}
	return put(&tx_swr, "CMD_FIFO_CFG: | 0x80000000", SWRM_CMD_FIFO_CFG, swr_rd(SWRM_CMD_FIFO_CFG) | 0x80000000u, 0);
}

static void
master_off(void)
{
	if (!master_taken) {
		return;
	}
	broken = false;
	if (swr_v17) {
		(void)put(&tx_swr, "DIN_DP1_PCM_PORT_CTRL: off", SWRM_DIN_DP_PCM_PORT_CTRL(1), 0, 0);
		(void)put(&tx_swr, "COMP_FEATURE_CFG: off", SWRM_COMP_FEATURE_CFG, 0x406, 0);
	}
	(void)put(&tx_swr, "COMP_CFG: off", SWRM_COMP_CFG, 0, 0);
	(void)put(&tx_swr, "INTERRUPT_EN: none", SWRM_INTERRUPT_EN, 0, 0);
	(void)put(&tx_swr, "CPU1_INTERRUPT_EN: none", SWRM_CPU1_INTERRUPT_EN, 0, 0);
	(void)put(&tx_swr, "COMP_SW_RESET", SWRM_COMP_SW_RESET, 1, 0);
	if (hakios_board()->lpass.tx_swr_hctl != 0) {
		(void)put(&tx_hctl, "HCTL, as it was found", HCTL, found_hctl, 0x3);
	}
	master_taken = false;
}

/* A command to a device on the bus (SWR_REG_VAL_PACK): a register written. */
static bool
swr_write(uint8_t device, uint16_t reg, uint8_t value, uint8_t id)
{
	uint32_t command = reg | (uint32_t)id << 16 | (uint32_t)device << 20 | (uint32_t)value << 24;

	for (int i = 0; i < 20 && ((swr_rd(SWRM_CMD_FIFO_STATUS) >> 8) & 0x1f) >= 16; i++) {
		spin_us(500);
	}
	snprintf(last_write, sizeof(last_write), "SoundWire: device %u register %#x <- %#x", device, reg, value);
	wr(tx_swr.base + SWRM_CMD_FIFO_WR_CMD, command);
	spin_us(155);
	return true;
}

/* ... and one read: false if the answer does not come (or is not this command's) */
static bool
swr_read(uint8_t device, uint16_t reg, uint8_t *value)
{
	uint32_t answer = 0;

	read_id = read_id < 14 ? read_id + 1 : 0;
	wr(tx_swr.base + SWRM_CMD_FIFO_RD_CMD, reg | (uint32_t)read_id << 16 | (uint32_t)device << 20 | 1u << 24);
	spin_us(255);
	for (int tries = 0; tries < 4; tries++) {
		for (int i = 0; i < 20 && ((swr_rd(SWRM_CMD_FIFO_STATUS) >> 16) & 0x1f) == 0; i++) {
			spin_us(500);
		}
		answer = swr_rd(SWRM_CMD_FIFO_RD_FIFO);
		if (((answer >> 8) & 0xf) == read_id) {
			*value = (uint8_t)answer;
			return true;
		}
		spin_us(505);
	}
	say("mic: SoundWire: device %u register %#x: no answer (fifo %#x, last %#x)\n", device, reg, swr_rd(SWRM_CMD_FIFO_STATUS),
	    answer);
	return false;
}

static uint8_t codec_device;

/* the codec's TX device, enumerated: its device number, 0 if it did not show up */
static uint8_t
codec_wait(void)
{
	for (int waited = 0; waited < 200; waited++) {
		for (uint8_t d = 1; d <= 11; d++) {
			uint64_t id = (uint64_t)swr_rd(SWRM_ENUMERATOR_SLAVE_DEV_ID_2(d)) << 32 | swr_rd(SWRM_ENUMERATOR_SLAVE_DEV_ID_1(d));
			uint32_t status = (swr_rd(SWRM_MCP_SLV_STATUS) >> (2 * d)) & 3;

			uint64_t dev_id = id & 0xffffffffffffull;

			if ((dev_id == CODEC_TX_ID || dev_id == CODEC_TX_ID_WCD937X) && (status == 1 || status == 2)) {
				say("mic: the codec's TX device (%s) is device %u on the bus (ID %#llx, status %u) after %d ms\n",
				    dev_id == CODEC_TX_ID_WCD937X ? "WCD937x" : "WCD938x", d, dev_id, status, waited);
				return d;
			}
		}
		sleep_ms(1);
	}
	say("mic: the codec's TX device did not show up; the master has seen:\n");
	for (uint8_t d = 1; d <= 11; d++) {
		uint64_t id = (uint64_t)swr_rd(SWRM_ENUMERATOR_SLAVE_DEV_ID_2(d)) << 32 | swr_rd(SWRM_ENUMERATOR_SLAVE_DEV_ID_1(d));

		if (id != 0) {
			say("mic:   device %u: ID %#llx\n", d, id);
		}
	}
	say("mic:   slave status %#x\n", swr_rd(SWRM_MCP_SLV_STATUS));
	return 0;
}

static void
codec_look(void)
{
	static const struct { const char *name; uint16_t reg; } regs[] = {
		{ "DIGITAL_CHIP_ID0", 0x3401 }, { "DIGITAL_CHIP_ID1", 0x3402 }, { "DIGITAL_CHIP_ID2", 0x3403 },
		{ "DIGITAL_CHIP_ID3", 0x3404 }, { "SCP DEVICE_ID_0", 0x0050 }, { "SCP DEVICE_ID_1", 0x0051 },
	};

	for (size_t i = 0; i < sizeof(regs) / sizeof(regs[0]); i++) {
		uint8_t value;

		if (swr_read(codec_device, regs[i].reg, &value)) {
			say("mic: the codec's %s (%#x) = %#x\n", regs[i].name, regs[i].reg, value);
		}
	}
}

/* ---- mic=3: the codec set up as Android sets it up for the main microphone ----------------------------- */

#define WCD_ANA_BIAS                    0x3001
#define WCD_ANA_TX_CH1                  0x300e
#define WCD_ANA_TX_CH2                  0x300f
#define WCD_ANA_MICB1                   0x3022
#define WCD_ANA_MICB2                   0x3023
#define WCD_ANA_MICB3                   0x3025
#define WCD_ANA_MICB4                   0x3026
#define WCD_BIAS_VBG_FINE_ADJ           0x3029
#define WCD_MICB1_TEST_CTL_1            0x306b
#define WCD_MICB1_TEST_CTL_2            0x306c
#define WCD_MICB2_TEST_CTL_1            0x306e
#define WCD_MICB2_TEST_CTL_2            0x306f
#define WCD_MICB3_TEST_CTL_1            0x3071
#define WCD_MICB3_TEST_CTL_2            0x3072
#define WCD_MICB4_TEST_CTL_1            0x3074
#define WCD_MICB4_TEST_CTL_2            0x3075
#define WCD_TX_3_4_TEST_BLK_EN2         0x308f
#define WCD_HPH_REFBUFF_UHQA_CTL        0x30dd
#define WCD_HPH_SURGE_HPHLR_SURGE_EN    0x30e2
#define WCD_SLEEP_CTL                   0x3103
#define WCD_LDORXTX_CONFIG              0x312a
#define WCD_HPH_NEW_INT_RDAC_GAIN_CTL   0x3132
#define WCD_HPH_NEW_INT_RDAC_HD2_CTL_L  0x3140
#define WCD_HPH_NEW_INT_RDAC_HD2_CTL_R  0x3141
#define WCD_TXFE_ICTRL_STG2MAIN_ULP     0x31df
#define WCD_TXFE_ICTRL_STG2CASC_ULP     0x31e1
#define WCD_SWR_TX_CLK_RATE             0x3405
#define WCD_CDC_ANA_CLK_CTL             0x3408
#define WCD_CDC_DIG_CLK_CTL             0x3409
#define WCD_CDC_TX_ANA_MODE_0_1         0x3410
#define WCD_CDC_ANA_TX_CLK_CTL          0x3417
#define WCD_CDC_REQ_CTL                 0x3457
#define WCD_CDC_DMIC_CTL                0x345b
#define WCD_INTR_LEVEL_0                0x3474
#define WCD_EFUSE_REG_30                0x34ce
#define WCD_TX_REQ_FB_CTL_0             0x34d0
#define SWRS_SCP_CONTROL                0x0044
#define SWRS_SCP_FRAME_CTRL_BANK(m)     (0x0060 + 0x10 * (m))
#define SWRS_SCP_HOST_CLK_DIV2_CTL_BANK(m) (0x00e0 + 0x10 * (m))
#define SWRS_DP_CHANNEL_ENABLE_BANK(n, m) (0x120 + 0x100 * (n) + 0x10 * (m))
#define SWRS_DP_SAMPLE_CONTROL_1_BANK(n, m) (0x122 + 0x100 * (n) + 0x10 * (m))
#define SWRS_DP_SAMPLE_CONTROL_2_BANK(n, m) (0x123 + 0x100 * (n) + 0x10 * (m))
#define SWRS_DP_OFFSET_CONTROL_1_BANK(n, m) (0x124 + 0x100 * (n) + 0x10 * (m))
#define SWRS_DP_OFFSET_CONTROL_2_BANK(n, m) (0x125 + 0x100 * (n) + 0x10 * (m))
#define SWRS_DP_LANE_CONTROL_BANK(n, m) (0x128 + 0x100 * (n) + 0x10 * (m))
#define SWRM_MCP_STATUS                 0x104c
#define SWRM_MCP_FRAME_CTRL_BANK(m)     (0x101c + 0x40 * (m))
#define SWRM_DP_PORT_CTRL_BANK(n, m)    (0x1024 + 0x100 * (n) + 0x40 * (m))
#define SWRM_DP_PORT_CTRL_2_BANK(n, m)  (0x1028 + 0x100 * (n) + 0x40 * (m))
#define SWRM_DP_PORT_HCTRL_BANK(n, m)   (0x1034 + 0x100 * (n) + 0x40 * (m))
#define SWRM_DP_SAMPLECTRL2_BANK(n, m)  (0x103c + 0x100 * (n) + 0x40 * (m))

static uint8_t write_id;

/* a register of the codec's (device codec_device on the bus) written and, unless `check' is 0, read back */
static bool
codec_put(uint16_t reg, uint8_t value, uint8_t check)
{
	uint8_t back = 0;

	if (broken) {
		return false;
	}
	write_id = write_id < 14 ? write_id + 1 : 0;
	swr_write(codec_device, reg, value, write_id);
	if (check == 0) {
		note("mic: the codec's 0x%04x <- 0x%02x\n", reg, value);
		return true;
	}
	if (!swr_read(codec_device, reg, &back) || (back & check) != (value & check)) {
		say("mic: the codec's 0x%04x <- 0x%02x, but it reads 0x%02x: STOPPING HERE\n", reg, value, back);
		broken = true;
		return false;
	}
	note("mic: the codec's 0x%04x <- 0x%02x, reads back\n", reg, value);
	return true;
}

static bool
codec_bits(uint16_t reg, uint8_t mask, uint8_t value)
{
	uint8_t now = 0;

	if (broken || !swr_read(codec_device, reg, &now)) {
		broken = true;
		return false;
	}
	return (now & mask) == (value & mask) || codec_put(reg, (uint8_t)((now & ~mask) | (value & mask)), mask);
}

/* a command to all devices on the bus (device 15, command id 15: Android's broadcasts) */
static void
broadcast(uint16_t reg, uint8_t value)
{
	swr_write(0xf, reg, value, 0xf);
	note("mic: SoundWire, to all: 0x%04x <- 0x%02x\n", reg, value);
	sleep_ms(10);           /* ("10 ms for the broadcast to complete", swrm_cmd_fifo_wr_cmd()) */
}

/* to all devices, with an ordinary command id (swrm_cmd_fifo_wr_cmd(..., 0xF, 0x00, ...)) */
static void
to_all(uint16_t reg, uint8_t value)
{
	write_id = write_id < 14 ? write_id + 1 : 0;
	swr_write(0xf, reg, value, write_id);
	note("mic: SoundWire, to all: 0x%04x <- 0x%02x\n", reg, value);
}

/* WCD937x registers verified against live Garnet /vendor_dlkm/lib/modules/wcd937x_dlkm.ko */
#define WCD937X_HPH_NEW_INT_RDAC_HD2_CTL_L  0x3133
#define WCD937X_HPH_NEW_INT_RDAC_HD2_CTL_R  0x3136
#define WCD937X_ANA_TX_CH3                  0x3010
#define WCD937X_ANA_TX_CH4                  0x3011
#define WCD937X_EFUSE_REG_16                0x34c0
#define WCD937X_EFUSE_REG_17                0x34c1
#define WCD937X_EFUSE_REG_29                0x34cd

/* wcd937x_init_reg() (Garnet wcd937x_dlkm.ko) or wcd938x_init_reg() (legacy boards) */
static bool
codec_init(void)
{
	uint8_t efuse = 0;
	/* the tree's qcom,cdc-micbias1..4-mv: 2750 mV, (2750 - 1000) / 50 */
	const uint8_t vout = (2750 - 1000) / 50;

	if (hakios_board()->lpass.tx_swr_hctl == 0) {
		uint8_t ef16 = 0, ef17 = 0, sleep_val;

		/* Exact wcd937x_init_reg() sequence from live Garnet wcd937x_dlkm.ko */
		if (!swr_read(codec_device, WCD937X_EFUSE_REG_29, &efuse) ||
		    !swr_read(codec_device, WCD937X_EFUSE_REG_16, &ef16) ||
		    !swr_read(codec_device, WCD937X_EFUSE_REG_17, &ef17)) {
			return false;
		}
		sleep_val = (ef16 != 2 && ef17 <= 9) ? 0x0e : (uint8_t)(efuse & 0x0f);
		if (!codec_bits(WCD_ANA_MICB1, 0x3f, vout) || !codec_bits(WCD_ANA_MICB2, 0x3f, vout) ||
		    !codec_bits(WCD_ANA_MICB3, 0x3f, vout) ||
		    !codec_bits(WCD_SLEEP_CTL, 0x0e, sleep_val) || !codec_bits(WCD_SLEEP_CTL, 0x80, 0x80)) {
			return false;
		}
		sleep_ms(1);
		if (!codec_bits(WCD_SLEEP_CTL, 0x40, 0x40)) {
			return false;
		}
		sleep_ms(1);
		if (!codec_bits(WCD_LDORXTX_CONFIG, 0x10, 0x00) || !codec_bits(WCD_BIAS_VBG_FINE_ADJ, 0xf0, 0x80) ||
		    !codec_bits(WCD_ANA_BIAS, 0x80, 0x80) || !codec_bits(WCD_ANA_BIAS, 0x40, 0x40)) {
			return false;
		}
		sleep_ms(10);
		if (!codec_bits(WCD_ANA_BIAS, 0x40, 0x00) ||
		    !codec_bits(WCD_HPH_SURGE_HPHLR_SURGE_EN, 0xff, 0xd9) ||
		    !codec_bits(WCD_MICB1_TEST_CTL_1, 0xff, 0xfa) ||
		    !codec_bits(WCD_MICB2_TEST_CTL_1, 0xff, 0xfa) ||
		    !codec_bits(WCD_MICB3_TEST_CTL_1, 0xff, 0xfa) ||
		    !codec_bits(WCD_MICB1_TEST_CTL_2, 0x38, 0x00) ||
		    !codec_bits(WCD_MICB2_TEST_CTL_2, 0x38, 0x00) ||
		    !codec_bits(WCD_MICB3_TEST_CTL_2, 0x38, 0x00) ||
		    !codec_bits(WCD937X_HPH_NEW_INT_RDAC_HD2_CTL_L, 0x1f, 0x04) ||
		    !codec_bits(WCD937X_HPH_NEW_INT_RDAC_HD2_CTL_R, 0x1f, 0x04) ||
		    !codec_bits(WCD_BIAS_VBG_FINE_ADJ, 0xf0, 0xb0) ||
		    !codec_bits(WCD_HPH_NEW_INT_RDAC_GAIN_CTL, 0xf0, 0x50)) {
			return false;
		}
		say("mic: the codec is set up as wcd937x_init_reg() sets it up (efuse 29: %#x, 16: %#x, 17: %#x)\n",
		    efuse, ef16, ef17);
		return true;
	}

	if (!codec_put(WCD_INTR_LEVEL_0, 0, 0xff) || !codec_put(WCD_INTR_LEVEL_0 + 1, 0, 0xff) ||
	    !codec_put(WCD_INTR_LEVEL_0 + 2, 0, 0xff) ||
	    !codec_bits(WCD_ANA_MICB1, 0x3f, vout) || !codec_bits(WCD_ANA_MICB2, 0x3f, vout) ||
	    !codec_bits(WCD_ANA_MICB3, 0x3f, vout) || !codec_bits(WCD_ANA_MICB4, 0x3f, vout) ||
	    !codec_bits(WCD_SLEEP_CTL, 0x0e, 0x0e) || !codec_bits(WCD_SLEEP_CTL, 0x80, 0x80)) {
		return false;
	}
	sleep_ms(1);
	if (!codec_bits(WCD_SLEEP_CTL, 0x40, 0x40)) {
		return false;
	}
	sleep_ms(1);
	if (!codec_bits(WCD_LDORXTX_CONFIG, 0x10, 0x00) || !codec_bits(WCD_BIAS_VBG_FINE_ADJ, 0xf0, 0x80) ||
	    !codec_bits(WCD_ANA_BIAS, 0x80, 0x80) || !codec_bits(WCD_ANA_BIAS, 0x40, 0x40)) {
		return false;
	}
	sleep_ms(10);
	if (!codec_bits(WCD_ANA_BIAS, 0x40, 0x00) || !codec_bits(WCD_HPH_NEW_INT_RDAC_GAIN_CTL, 0xf0, 0x00) ||
	    !codec_bits(WCD_HPH_NEW_INT_RDAC_HD2_CTL_L, 0x1f, 0x15) || !codec_bits(WCD_HPH_NEW_INT_RDAC_HD2_CTL_R, 0x1f, 0x15) ||
	    !codec_bits(WCD_HPH_REFBUFF_UHQA_CTL, 0xc0, 0x80) || !codec_bits(WCD_CDC_DMIC_CTL, 0x02, 0x02) ||
	    !codec_bits(WCD_TXFE_ICTRL_STG2CASC_ULP, 0xff, 0x14) || !codec_bits(WCD_TXFE_ICTRL_STG2MAIN_ULP, 0x1f, 0x08) ||
	    !codec_bits(WCD_TX_REQ_FB_CTL_0, 0xff, 0x55) || !codec_bits(WCD_TX_REQ_FB_CTL_0 + 1, 0xff, 0x44) ||
	    !codec_bits(WCD_TX_REQ_FB_CTL_0 + 2, 0xff, 0x11) || !codec_bits(WCD_TX_REQ_FB_CTL_0 + 3, 0xff, 0x00) ||
	    !codec_bits(WCD_TX_REQ_FB_CTL_0 + 4, 0xff, 0x00) ||
	    !codec_bits(WCD_MICB1_TEST_CTL_1, 0xe0, 0xe0) || !codec_bits(WCD_MICB2_TEST_CTL_1, 0xe0, 0xe0) ||
	    !codec_bits(WCD_MICB3_TEST_CTL_1, 0xe0, 0xe0) || !codec_bits(WCD_MICB4_TEST_CTL_1, 0xe0, 0xe0) ||
	    !codec_bits(WCD_TX_3_4_TEST_BLK_EN2, 0x01, 0x00) || !swr_read(codec_device, WCD_EFUSE_REG_30, &efuse) ||
	    !codec_bits(WCD_SLEEP_CTL, 0x0e, (uint8_t)((efuse & 0x07) << 1)) ||
	    !codec_bits(WCD_HPH_SURGE_HPHLR_SURGE_EN, 0xc0, 0x00)) {
		return false;
	}
	say("mic: the codec is set up as wcd938x_init_reg() sets it up (efuse 30: %#x)\n", efuse);
	return true;
}

/*
 * The bus and ADC1's data port as Android has them while the phone records from its handset
 * microphones (the HAL's "handset-mic" = "handset-dmic-endfire": ADC1, the main microphone, and
 * ADC4, the top one, both in "low power" mode). With two ADCs on, wcd938x_codec_enable_adc() asks
 * for twice an ADC's 4.8 MHz, 9.6 MHz, and swr-mstr-ctrl adds its ports' rates up to the same: the
 * bus at 9.6 MHz (MCLK / 1), the frame 50 rows x 16 columns, the codec's TX clock rate "9.6 MHz".
 * The ports then come from the 9.6 MHz tables: the codec's (the tree's qcom,swr-phy-dev-addr makes
 * swrm_get_device_frame_shape() use swrdev_frame_params_9p6MHz: tx_wcd_9p6MHz TX1 { si 3, offsets
 * 0 0, lane 1 }) and the master's (sm_port_map_shima, usecase 0: tx_frame_params_shima TX1 { si 7,
 * offsets 0 0, lane 1 }). ADC1 alone is all that is on here; its port is the codec's port 0 (its
 * DP1), channel 1, to the master's port 1, channel 1. Written into the bank not in use, then the
 * banks switched, then the other bank.
 *
 * Android's tables for ADC1 alone (the "main-mic" path: a 4.8 MHz bus, si 7 on both sides) carry
 * half of what ADC1 makes in "low power" mode: what comes out of the decimator is then a loud,
 * clipped tone at about the bus clock / 560, whatever the microphone hears (mic_main=1 shows it).
 */
static uint8_t bank_now;
static uint32_t adc_on = 1;             /* boot-arg mic_adc=0 (a test): ADC1 and its mic bias left off, the port alone */
static uint32_t main_timing;            /* boot-arg mic_main=1 (a test): the bus and ports of Android's one-microphone tables */
static uint32_t tap;                    /* boot-arg mic_tap=1 (a test): the vibration motor (haptic=5) runs from 2 s to 3 s of listening */
static uint32_t test_bits;              /* boot-arg mic_test=N (tests): 1 no mic bias, 2 the ADC's input held (HPF init) */
static uint32_t mic_vol = 84;           /* boot-arg mic_vol=N: TX1_TX_VOL_CTL (84 = 0 dB default; Garnet mixer uses 114 = +30 dB) */
static uint32_t mic_adc_gain = 0xff;    /* boot-arg mic_adc_gain=N: WCD_ANA_TX_CH1[4:0] (0xff = auto: Garnet 0 = 0 dB, else 6 = +9 dB) */
static uint32_t mic_si = 0xff;          /* boot-arg mic_si=N: codec DP1 sample interval (0xff = auto: main_timing ? 7 : 3) */
static uint32_t mic_msi = 0xff;         /* boot-arg mic_msi=N: master port 1 sample interval (0xff = auto: Garnet=codec_si, else 7) */
static uint32_t mic_off1 = 0xff;        /* boot-arg mic_off1=N: DP1 offset1 (0xff = auto: Garnet 9.6MHz=1, else 0) */
static uint32_t mic_lane = 0xff;        /* boot-arg mic_lane=N: SoundWire lane (0xff = auto: Garnet 9.6MHz=0, else 1) */
static uint32_t mic_tx_swr;             /* boot-arg mic_tx_swr=1: also enable TX_TOP_CSR_SWR_CTRL (0x88) + TX_SWR_MIC0_CTL (0xd0) */
static uint32_t mic_va94;               /* boot-arg mic_va94=1: clear VA_MACRO+0x94 bit 7 (per tx_macro_put_dec_enum) */
static uint32_t mic_din1 = 0;           /* boot-arg mic_din1=0/1: SWRM_DIN_DP1_PCM_PORT_CTRL (0x33b1154); 0 avoids r197 33k-65k pjump wraps */
static uint32_t mic_div2 = 1;           /* boot-arg mic_div2=0/1: SWRS_SCP_HOST_CLK_DIV2_CTL_BANK(bank) */
static uint32_t mic_mode = 5;           /* boot-arg mic_mode=N: WCD_CDC_TX_ANA_MODE_0_1[3:0] (0x3410, default 5) */
static uint32_t mic_hpf = 0xff;         /* boot-arg mic_hpf=0..3: TX1_PATH_CFG0[6:5] HPF (0xff=auto: Garnet 1=75Hz, else as found) */
static uint32_t mic_pwr = 0xff;         /* boot-arg mic_pwr=0..3: WCD_ANA_TX_CH1[6:5] (0xff=as found; 0 silenced ADC1 in r199_155225) */
static uint8_t last_off1, last_lane, last_si, last_msi, found_mode3410;

static bool
port_config(uint8_t bank, bool first)
{
	bool garnet = (hakios_board()->lpass.tx_swr_hctl == 0);
	uint8_t codec_interval = (mic_si != 0xff) ? (uint8_t)mic_si : (main_timing ? 7 : 3);
	/*
	 * Garnet swr_ctrl_dlkm.ko swrm_copy_data_port_config() (master_id=3):
	 *   w15 (master sinterval) = codec sinterval = (bus_clk * 2) / ch_rate - 1 (3 at 9.6 MHz / 4.8 MHz).
	 *   Legacy wcd938x (shima) uses master_interval = 7.
	 */
	uint8_t master_interval = (mic_msi != 0xff) ? (uint8_t)mic_msi : (garnet ? codec_interval : 7u);
	/*
	 * Live Garnet DT qcom,swr-tx-port-params (decoded via wcd937x_bind + swrm_init_port_params +
	 * swrm_copy_data_port_config for master_id=3):
	 *   usecase 0 (9.6 MHz bus): port 0 (ADC1) -> off1=1, lane_ctrl=0 (tx_swr_data0 / gpio1)
	 *   usecase 1 (4.8 MHz bus): port 0 (ADC1) -> off1=0, lane_ctrl=1 (tx_swr_data1 / gpio2)
	 */
	uint8_t off1 = (mic_off1 != 0xff) ? (uint8_t)mic_off1 : (garnet && !main_timing ? 1u : 0u);
	uint8_t lane = (mic_lane != 0xff) ? (uint8_t)(mic_lane & 0xff) : (garnet && !main_timing ? 0u : 1u);

	last_off1 = off1;
	last_lane = lane;
	last_si = codec_interval;
	last_msi = master_interval;

	/* Garnet swr_ctrl_dlkm.ko swrm_copy_data_port_config(): enable DIN_DP1 + COMP_FEATURE_CFG (0x41e) on SWRM >= 1.7.0. */
	if (first && swr_v17) {
		(void)get(&tx_swr, "COMP_FEATURE_CFG (as found)", SWRM_COMP_FEATURE_CFG);
		(void)get(&tx_swr, "DIN_DP1_PCM_PORT_CTRL (as found)", SWRM_DIN_DP_PCM_PORT_CTRL(1));
		if (!put(&tx_swr, mic_din1 ? "DIN_DP1_PCM_PORT_CTRL: on" : "DIN_DP1_PCM_PORT_CTRL: off (mic_din1=0)",
		         SWRM_DIN_DP_PCM_PORT_CTRL(1), mic_din1 ? 1u : 0u, 0) ||
		    !put(&tx_swr, "COMP_FEATURE_CFG: v1.7 port on", SWRM_COMP_FEATURE_CFG, 0x41eu, 0)) {
			return false;
		}
	}
	/* the codec's side (swrm_apply_port_config() first: the devices' clock halved in that bank) */
	if (first) {
		to_all(SWRS_SCP_HOST_CLK_DIV2_CTL_BANK(bank), mic_div2 ? 0x01 : 0x00);
	}
	write_id = write_id < 14 ? write_id + 1 : 0;
	swr_write(codec_device, SWRS_DP_CHANNEL_ENABLE_BANK(0, bank), 0x01, write_id);
	write_id = write_id < 14 ? write_id + 1 : 0;
	swr_write(codec_device, SWRS_DP_SAMPLE_CONTROL_1_BANK(0, bank), codec_interval, write_id);
	write_id = write_id < 14 ? write_id + 1 : 0;
	swr_write(codec_device, SWRS_DP_SAMPLE_CONTROL_2_BANK(0, bank), 0, write_id);
	write_id = write_id < 14 ? write_id + 1 : 0;
	swr_write(codec_device, SWRS_DP_OFFSET_CONTROL_1_BANK(0, bank), off1, write_id);
	write_id = write_id < 14 ? write_id + 1 : 0;
	swr_write(codec_device, SWRS_DP_OFFSET_CONTROL_2_BANK(0, bank), 0, write_id);
	write_id = write_id < 14 ? write_id + 1 : 0;
	swr_write(codec_device, SWRS_DP_LANE_CONTROL_BANK(0, bank), lane, write_id);
	note("mic: the codec's data port 1, bank %u: channel 1 on, sample interval %u, offsets %u 0, lane %u\n", bank, codec_interval, off1, lane);
	/* the master's port 1: ch_en[31:24] | off2[23:16] | off1[15:8] | si[7:0] (verified in swrm_copy_data_port_config) */
	return put(&tx_swr, "DP_PORT_CTRL (port 1): channel 1, offsets, interval", SWRM_DP_PORT_CTRL_BANK(1, bank),
	           0x01u << 24 | 0u << 16 | (uint32_t)off1 << 8 | master_interval, 0xffffffff) &&
	       put(&tx_swr, "DP_SAMPLECTRL2 (port 1)", SWRM_DP_SAMPLECTRL2_BANK(1, bank), 0, 0xff) &&
	       put(&tx_swr, "DP_PORT_CTRL_2 (port 1): lane", SWRM_DP_PORT_CTRL_2_BANK(1, bank), lane, 0xff) &&
	       /* (it reads 0 back on the phone whatever is written; Android writes it and never reads it) */
	       put(&tx_swr, "DP_PORT_HCTRL (port 1): hstop 15, hstart 0", SWRM_DP_PORT_HCTRL_BANK(1, bank), 0xf0, 0);
}

static bool
datapath_on(void)
{
	/* the codec's TX clock rate: "9.6 MHz" (0) in both banks; "4.8 MHz" (1) for mic_main=1 */
	uint8_t current = 0, bank, rate = main_timing ? 1 : 0;
	uint32_t frame;

	/* wcd938x_codec_enable_adc(): the codec's TX clock rate in the bank about to be used (absent on WCD937x). */
	if (hakios_board()->lpass.tx_swr_hctl != 0) {
		if (!swr_read(codec_device, SWRS_SCP_CONTROL, &current)) {
			return false;
		}
		bank = (current & 0x40) ? 0 : 1;
		if (!codec_bits(WCD_SWR_TX_CLK_RATE, bank ? 0xf0 : 0x0f, (uint8_t)(bank ? rate << 4 : rate))) {
			return false;
		}
	}
	/* swrm_slvdev_datapath_control() */
	bank = (swr_rd(SWRM_MCP_STATUS) & 1) ? 0 : 1;
	if (!put(&tx_swr, "CPU1_INTERRUPT_EN", SWRM_CPU1_INTERRUPT_EN, swr_irq_mask, 0) || !port_config(bank, true)) {
		return false;
	}
	/*
	 * 50 rows, 16 columns; the bus at 9.6 MHz: MCLK / 1, "ssp period" 9.6 MHz x 2 / (50 x 16 x 4000) = 6
	 * (mic_main=1: 4.8 MHz, MCLK / 2, 3)
	 */
	frame = (swr_rd(SWRM_MCP_FRAME_CTRL_BANK(bank)) & ~0xff07ffu) | 1u << 3 | 7u | (main_timing ? 1u : 0u) << 8 |
	    (main_timing ? 3u - 1 : 6u - 1) << 16;
	if (!put(&tx_swr, main_timing ? "MCP_FRAME_CTRL (the bank to come): 50 x 16, MCLK / 2" :
	    "MCP_FRAME_CTRL (the bank to come): 50 x 16, MCLK / 1", SWRM_MCP_FRAME_CTRL_BANK(bank), frame, 0xff07ff)) {
		return false;
	}
	broadcast(SWRS_SCP_FRAME_CTRL_BANK(bank), 1u << 3 | 7u);       /* (enable_bank_switch(): the switch itself) */
	bank_now = (swr_rd(SWRM_MCP_STATUS) & 1);
	say("mic: the banks switched: the master is in bank %u now (asked for %u)\n", bank_now, bank);
	if (bank_now != bank || !port_config(bank ? 0 : 1, false)) {
		return false;
	}
	/* and the codec's rate in the other bank (absent on WCD937x) */
	if (hakios_board()->lpass.tx_swr_hctl != 0 &&
	    !codec_bits(WCD_SWR_TX_CLK_RATE, bank ? 0x0f : 0xf0, (uint8_t)(bank ? rate : rate << 4))) {
		return false;
	}
	/* (what the codec's port says it is set to, both banks; its interrupts) */
	for (uint8_t b = 0; b < 2; b++) {
		uint8_t v[6] = { 0 };

		(void)swr_read(codec_device, SWRS_DP_CHANNEL_ENABLE_BANK(0, b), &v[0]);
		(void)swr_read(codec_device, SWRS_DP_SAMPLE_CONTROL_1_BANK(0, b), &v[1]);
		(void)swr_read(codec_device, SWRS_DP_OFFSET_CONTROL_1_BANK(0, b), &v[2]);
		(void)swr_read(codec_device, SWRS_DP_LANE_CONTROL_BANK(0, b), &v[3]);
		(void)swr_read(codec_device, SWRS_SCP_FRAME_CTRL_BANK(b), &v[4]);
		(void)swr_read(codec_device, SWRS_SCP_HOST_CLK_DIV2_CTL_BANK(b), &v[5]);
		note("mic: the codec's DP1, bank %u: channels %#x, interval %u, offset %u, lane %u; frame %#x, div2 %#x\n", b, v[0], v[1],
		    v[2], v[3], v[4], v[5]);
	}
	{
		uint8_t status = 0, control = 0, dp_int = 0, dp_ctl = 0;

		(void)swr_read(codec_device, 0x0040, &status);
		(void)swr_read(codec_device, SWRS_SCP_CONTROL, &control);
		(void)swr_read(codec_device, 0x0100, &dp_int);
		(void)swr_read(codec_device, 0x0102, &dp_ctl);
		note("mic: the codec's SCP int status %#x, control/status %#x; DP1 int status %#x, port control %#x; the master's DP1 "
		    "interrupt status %#x\n", status, control, dp_int, dp_ctl, swr_rd(0x1100));
	}
	return true;
}

/* "MIC BIAS1" (wcd938x_micbias_control(MICB_ENABLE)), then ADC1's request (wcd938x_enable_req()) in "low power" mode */
static bool
adc1_on(void)
{
	if (hakios_board()->lpass.tx_swr_hctl == 0) {
		(void)swr_read(codec_device, WCD_CDC_TX_ANA_MODE_0_1, &found_mode3410);
	}
	return codec_bits(WCD_CDC_DIG_CLK_CTL, 0xf0, 0xf0) && codec_bits(WCD_CDC_ANA_CLK_CTL, 0x10, 0x10) &&
	       codec_bits(WCD_CDC_ANA_TX_CLK_CTL, 0x01, 0x01) && codec_bits(WCD_MICB1_TEST_CTL_2, 0x01, 0x01) &&
	       codec_bits(WCD_MICB2_TEST_CTL_2, 0x01, 0x01) && codec_bits(WCD_MICB3_TEST_CTL_2, 0x01, 0x01) &&
	       (hakios_board()->lpass.tx_swr_hctl == 0 || codec_bits(WCD_MICB4_TEST_CTL_2, 0x01, 0x01)) &&
	       codec_bits(WCD_ANA_MICB1, 0xc0, (test_bits & 1) ? 0x00 : 0x40) &&
	       /* "ADC1 Volume": auto = 0 (0 dB) on Garnet to avoid r195/r197/r199 ±32768 clipping, 6 (+9 dB) on legacy WCD938x */
	       codec_bits(WCD_ANA_TX_CH1, 0x1f,
	                  (uint8_t)(((mic_adc_gain != 0xff) ? mic_adc_gain :
	                             (hakios_board()->lpass.tx_swr_hctl == 0 ? 0u : 6u)) & 0x1f)) &&
	       (mic_pwr == 0xff || codec_bits(WCD_ANA_TX_CH1, 0x60, (uint8_t)((mic_pwr & 3u) << 5))) &&
	       codec_bits(WCD_CDC_ANA_CLK_CTL, 0x08, 0x08) && codec_bits(WCD_CDC_ANA_CLK_CTL, 0x10, 0x10) &&
	       codec_bits(WCD_CDC_REQ_CTL, 0x02, 0x02) && codec_bits(WCD_CDC_REQ_CTL, 0x01, 0x00) &&
	       codec_bits(WCD_ANA_TX_CH2, 0x40, 0x40) &&
	       (hakios_board()->lpass.tx_swr_hctl != 0 || codec_bits(WCD937X_ANA_TX_CH4, 0x40, 0x40)) &&
	       codec_bits(WCD_CDC_TX_ANA_MODE_0_1, 0x0f, (uint8_t)(mic_mode & 0x0f)) &&
	       codec_bits(WCD_CDC_DIG_CLK_CTL, 0x10, 0x10) &&
	       /*
	        * Live Garnet wcd937x_enable_req() powers up the TX analog channels via bit 7 (0x80) of
	        * 0x300e (before releasing 0x300f hold) and 0x300f/0x3010 (after), and holds 0x3011 bit 6.
	        */
	       (hakios_board()->lpass.tx_swr_hctl != 0 || codec_bits(WCD_ANA_TX_CH1, 0x80, 0x80)) &&
	       codec_bits(WCD_ANA_TX_CH2, 0x40, (test_bits & 2) ? 0x40 : 0x00) &&
	       (hakios_board()->lpass.tx_swr_hctl != 0 ||
	        (codec_bits(WCD_ANA_TX_CH2, 0x80, 0x80) && codec_bits(WCD937X_ANA_TX_CH3, 0x80, 0x80)));
}

/* ---- the TX macro's decimator 1 ------------------------------------------------------------------------- */

#define TX_TOP_CSR_SWR_CTRL             0x088
#define TX_SWR_MIC0_CTL                 0x0d0
#define TX_SWR_MIC1_CTL                 0x0d4
#define TX_SWR_MIC2_CTL                 0x0c0
#define TX_ADC_MUX1_CFG0                0x108
#define TX_ADC_MUX1_CFG1                0x10c
#define TX1_PATH_CTL                    0x480
#define TX1_PATH_CFG0                   0x484
#define TX1_VOL_CTL                     0x48c
#define TX1_PATH_SEC2                   0x498

#define VA_CORE_ID_0                    0x0c0
#define VA_CORE_ID_1                    0x0c4
#define VA_SWR_MIC_CTL0                 0x0d0
#define VA_SWR_MIC_CTL1                 0x0d4
#define VA_SWR_MIC_CTL2                 0x0d8

static uint32_t smic_input = 1;         /* boot-arg mic_input=N: TX SMIC MUX1's input (1 SWR_MIC0, Android's; 0 ZERO, a test) */
static bool dec_taken, va_mic_taken;
static unsigned bolero_version;         /* 20 or 21: the digital codec's own core ID (bolero_soc_codec_probe()) */
static uint8_t hpf_cut_off;             /* the decimator's high-pass filter as it was found */

/*
 * (CFG0 and SEC2 among them: a recording that ends before the filter has settled leaves it at 150 Hz,
 * which the next would otherwise find and keep as the decimator's own)
 */
static const uint32_t dec_regs[] = {
	TX_TOP_CSR_SWR_CTRL, TX_SWR_MIC0_CTL, TX_SWR_MIC1_CTL, TX_SWR_MIC2_CTL, TX_SWR_MIC2_CTL + 4, TX_SWR_MIC2_CTL + 8,
	TX_SWR_MIC2_CTL + 12, TX_ADC_MUX1_CFG0, TX_ADC_MUX1_CFG1, TX1_PATH_CFG0, TX1_PATH_SEC2, TX1_PATH_CTL,
};
static uint32_t found_dec[sizeof(dec_regs) / sizeof(dec_regs[0])], found_va_mic[3];

/*
 * Which bolero this is: its core ID, as bolero_soc_codec_probe() reads it (01 0F: 2.0, 02 0E: 2.1),
 * whatever the tree says ("qcom,bolero-version" 4). 2.1 has the SoundWire mics' clock dividers in
 * the VA macro, which va_macro_init() sets (SWR_MIC_CTL0..2: 0xEE, 0xCC); 2.0 in the TX macro,
 * which tx_macro_enable_dec() sets.
 */
static bool
bolero_look(void)
{
	uint32_t id0 = get(&va_macro, "CORE_ID_0", VA_CORE_ID_0) & 0xff, id1 = get(&va_macro, "CORE_ID_1", VA_CORE_ID_1) & 0xff;

	bolero_version = id0 == 0x01 && id1 == 0x0f ? 20 : id0 == 0x02 && id1 == 0x0e ? 21 : 0;
	if (bolero_version == 0 && hakios_adsp_is_gpr() && hakios_board()->lpass.tx_swr_hctl == 0 && (id0 != 0 || id1 != 0)) {
		say("mic: the digital codec ID is 0x%02x 0x%02x (lpass-cdc): assuming bolero 2.1 layout\n", id0, id1);
		bolero_version = 21;
	} else {
		say("mic: the digital codec is bolero %s\n", bolero_version == 20 ? "2.0" : bolero_version == 21 ? "2.1" : "OF AN UNKNOWN VERSION");
	}
	if (bolero_version != 21) {
		return bolero_version == 20;
	}
	for (unsigned i = 0; i < 3; i++) {
		found_va_mic[i] = get(&va_macro, "SWR_MIC_CTL (as found)", VA_SWR_MIC_CTL0 + 4 * i);
	}
	va_mic_taken = true;
	return put_bits(&va_macro, "SWR_MIC_CTL0 (va_macro_init())", VA_SWR_MIC_CTL0, 0xee, 0xcc) &&
	       put_bits(&va_macro, "SWR_MIC_CTL1", VA_SWR_MIC_CTL1, 0xee, 0xcc) &&
	       put_bits(&va_macro, "SWR_MIC_CTL2", VA_SWR_MIC_CTL2, 0xee, 0xcc);
}

/* the mixer controls' writes ("TX SMIC MUX1" SWR_MIC0, "TX DEC1 MUX" SWR_MIC), hw_params' rate, and the decimator's PMU */
static bool
dec1_on(void)
{
	uint32_t cfg0;

	for (size_t i = 0; i < sizeof(dec_regs) / sizeof(dec_regs[0]); i++) {
		found_dec[i] = get(&tx_macro, "(as found)", dec_regs[i]);
	}
	dec_taken = true;
	if (!put_bits(&tx_macro, "TX1_TX_PATH_CFG0: an analog mic", TX1_PATH_CFG0, 0x80, 0x00) ||
	    !put_bits(&tx_macro, smic_input == 1 ? "ADC_MUX1_CFG0: SWR_MIC0" : "ADC_MUX1_CFG0: ANOTHER INPUT (mic_input)", TX_ADC_MUX1_CFG0,
	    0x0f, smic_input & 0x0f) ||
	    !put_bits(&tx_macro, "ADC_MUX1_CFG1: SWR_MIC", TX_ADC_MUX1_CFG1, 0x03, 0x01) ||
	    !put_bits(&tx_macro, "TX1_TX_PATH_CTL: 48 kHz", TX1_PATH_CTL, 0x0f, 0x04) ||
	    /* PRE_PMU: the decimator's mode (0), its PGA muted */
	    !put_bits(&tx_macro, "TX1_TX_PATH_CFG0: mode 0", TX1_PATH_CFG0, 0x06, 0x00) ||
	    !put_bits(&tx_macro, "TX1_TX_PATH_CTL: muted", TX1_PATH_CTL, 0x10, 0x10) ||
	    /* POST_PMU: on; the high-pass filter at 150 Hz while it settles */
	    !put_bits(&tx_macro, "TX1_TX_PATH_CTL: on", TX1_PATH_CTL, 0x20, 0x20)) {
		return false;
	}
	cfg0 = get(&tx_macro, "TX1_TX_PATH_CFG0", TX1_PATH_CFG0);
	hpf_cut_off = (cfg0 & 0x60) >> 5;
	if (hpf_cut_off != 2 && !put_bits(&tx_macro, "TX1_TX_PATH_CFG0: high-pass 150 Hz", TX1_PATH_CFG0, 0x60, 2u << 5)) {
		return false;
	}
	if (hpf_cut_off != 2) {
		if (!put_bits(&tx_macro, "TX1_TX_PATH_SEC2: filter gate", TX1_PATH_SEC2, 0x03, 0x02)) {
			return false;
		}
		sleep_ms(6);
		if (!put_bits(&tx_macro, "TX1_TX_PATH_SEC2", TX1_PATH_SEC2, 0x02, 0x00)) {
			return false;
		}
	}
	/* Default TX_DEC1 Volume to 84 (0 dB, matching working WCD938x/umi); 114 (+30 dB) rails to +-32768. */
	{
		uint32_t cur_vol = get(&tx_macro, "TX1_TX_VOL_CTL", TX1_VOL_CTL);
		uint32_t target_vol = (hakios_board()->lpass.tx_swr_hctl == 0) ? (mic_vol & 0xffu) : cur_vol;

		if (!put(&tx_macro, "TX1_TX_VOL_CTL", TX1_VOL_CTL, target_vol, 0xff)) {
			return false;
		}
	}
	if (mic_va94 && !put_bits(&va_macro, "VA_0x94 (mic_va94)", 0x094, 0x80, 0x00)) {
		return false;
	}
	if (bolero_version != 20 && !mic_tx_swr) {
		return true;
	}
	/* bolero 2.0 (or mic_tx_swr=1): the SoundWire mics' clocks in TX_MACRO */
	return put_bits(&tx_macro, "TOP_CSR_SWR_CTRL", TX_TOP_CSR_SWR_CTRL, 0x01, 0x01) &&
	       put_bits(&tx_macro, "SWR_MIC0_CTL", TX_SWR_MIC0_CTL, 0x0e, 0x0c) &&
	       put_bits(&tx_macro, "SWR_MIC1_CTL", TX_SWR_MIC1_CTL, 0x0e, 0x0c) &&
	       put_bits(&tx_macro, "SWR_MIC2_CTL", TX_SWR_MIC2_CTL, 0x0e, 0x00) &&
	       put_bits(&tx_macro, "SWR_MIC3_CTL", TX_SWR_MIC2_CTL + 4, 0x0e, 0x00) &&
	       put_bits(&tx_macro, "SWR_MIC4_CTL", TX_SWR_MIC2_CTL + 8, 0x0e, 0x00) &&
	       put_bits(&tx_macro, "SWR_MIC5_CTL", TX_SWR_MIC2_CTL + 12, 0x0e, 0x00);
}

/* after TX_MACRO_AMIC_UNMUTE_DELAY_MS: the PGA unmuted */
static bool
dec1_unmute(void)
{
	return put_bits(&tx_macro, "TX1_TX_PATH_CTL: unmuted", TX1_PATH_CTL, 0x10, 0x00);
}

/* after TX_MACRO_AMIC_HPF_DELAY_MS: the codec's hold on ADC1 let go, the filter back to where it was */
static bool
dec1_settled(void)
{
	bool garnet = (hakios_board()->lpass.tx_swr_hctl == 0);
	uint32_t hpf = (mic_hpf != 0xff) ? (mic_hpf & 0x03u) : (garnet ? 1u : (uint32_t)hpf_cut_off);

	return codec_bits(WCD_ANA_TX_CH2, 0x40, (test_bits & 2) ? 0x40 : 0x00) &&
	       put_bits(&tx_macro, "TX1_TX_PATH_CFG0: high-pass as it was", TX1_PATH_CFG0, 0x60, hpf << 5) &&
	       put_bits(&tx_macro, "TX1_TX_PATH_SEC2: filter gate", TX1_PATH_SEC2, 0x03, 0x02) &&
	       (spin_us(21), put_bits(&tx_macro, "TX1_TX_PATH_SEC2", TX1_PATH_SEC2, 0x03, 0x01));
}

static void
dec1_off(void)
{
	if (!dec_taken) {
		return;
	}
	broken = false;
	(void)put_bits(&tx_macro, "TX1_TX_PATH_CTL: muted", TX1_PATH_CTL, 0x10, 0x10);
	(void)put_bits(&tx_macro, "TX1_TX_PATH_CTL: off", TX1_PATH_CTL, 0x20, 0x00);
	for (size_t i = 0; i < sizeof(dec_regs) / sizeof(dec_regs[0]); i++) {
		(void)put(&tx_macro, "(put back as found)", dec_regs[i], found_dec[i], 0);
	}
	dec_taken = false;
}

static void
va_mic_off(void)
{
	if (!va_mic_taken) {
		return;
	}
	broken = false;
	for (unsigned i = 0; i < 3; i++) {
		(void)put(&va_macro, "SWR_MIC_CTL (put back as found)", VA_SWR_MIC_CTL0 + 4 * i, found_va_mic[i], 0);
	}
	va_mic_taken = false;
}

/* ---- the DSP: the codec DMA port, a device path for recording, a stream that is read ------------------ */

#define APR_SVC_ASM                             7
#define APR_SVC_ADM                             8
#define AFE_PORT_CMD_DEVICE_START               0x000100e5u
#define AFE_PORT_CMD_DEVICE_STOP                0x000100e6u
#define AFE_PORT_CMD_SET_PARAM_V2               0x000100efu
#define AFE_MODULE_AUDIO_DEV_INTERFACE          0x0001020cu
#define AFE_PARAM_ID_CODEC_DMA_CONFIG           0x000102b8u
#define MIC_PORT                                0xb037          /* TX_CDC_DMA_TX_3 */
#define ADM_CMD_DEVICE_OPEN_V5                  0x00010326u
#define ADM_CMDRSP_DEVICE_OPEN_V5               0x00010329u
#define ADM_CMD_DEVICE_CLOSE_V5                 0x00010327u
#define ADM_CMD_MATRIX_MAP_ROUTINGS_V5          0x00010325u
#define ADM_PATH_LIVE_RECORDING                 2
#define ADM_MATRIX_AUDIO_TX                     1
#define ADM_TOPOLOGY_NONE                       0x00010312u
#define ASM_CMD_SHARED_MEM_MAP_REGIONS          0x00010d92u
#define ASM_CMDRSP_SHARED_MEM_MAP_REGIONS       0x00010d93u
#define ASM_CMD_SHARED_MEM_UNMAP_REGIONS        0x00010d94u
#define ASM_STREAM_CMD_OPEN_READ_V3             0x00010db4u
#define ASM_STREAM_CMD_SET_ENCDEC_PARAM         0x00010c10u
#define ASM_PARAM_ID_ENCDEC_ENC_CFG_BLK_V2      0x00010da3u
#define ASM_SESSION_CMD_RUN_V2                  0x00010daau
#define ASM_DATA_CMD_READ_V2                    0x00010dacu
#define ASM_DATA_EVENT_READ_DONE_V2             0x00010d9au
#define ASM_STREAM_CMD_CLOSE                    0x00010bcdu
#define ASM_TOPOLOGY_NONE                       0x00010c68u
#define ASM_MEDIA_FMT_MULTI_CHANNEL_PCM_V2      0x00010da5u
#define ASM_SHMEM_4K_POOL                       3
#define MIC_SESSION                             2               /* (the speakers' is 1) */
#define MIC_STREAM_PORT                         (MIC_SESSION << 8 | 1)
#define READ_TOKEN                              0x40000000u     /* | the period */
#define PCM_CHANNEL_FC                          3
#define MIC_RATE                                48000
#define MIC_PERIODS                             8
#define MIC_PERIOD_FRAMES                       960             /* 20 ms, one channel of 16 bits */
#define MIC_PERIOD_BYTES                        (MIC_PERIOD_FRAMES * 2)

static uintptr_t mic_memory;
static uint64_t mic_address;
static bool memory_taken, mic_mapped, mic_copp_open, mic_stream_open, mic_port_on;
static uint32_t mic_map_handle, mic_copp;
static volatile uint32_t read_ready, read_errors, reads_done;
static volatile uint32_t read_sizes[MIC_PERIODS];

static bool
mic_events(uint8_t service, __unused uint16_t port, uint32_t opcode, uint32_t token, const uint32_t *payload, uint32_t length)
{
	if (service != APR_SVC_ASM || !(token & READ_TOKEN) || (token & 0x3fffffff) >= MIC_PERIODS) {
		return false;
	}
	if (opcode == ASM_DATA_EVENT_READ_DONE_V2) {
		if (length < 24 || payload[0] != 0) {
			OSIncrementAtomic((volatile SInt32 *)&read_errors);
		}
		read_sizes[token & 0x3fffffff] = length >= 24 ? payload[4] : 0;
		OSIncrementAtomic((volatile SInt32 *)&reads_done);
		OSBitOrAtomic(1u << (token & 31), &read_ready);
		return true;
	}
	if (opcode == APR_BASIC_RSP_RESULT) {
		OSIncrementAtomic((volatile SInt32 *)&read_errors);
		OSBitOrAtomic(1u << (token & 31), &read_ready);
		read_sizes[token & 0x3fffffff] = 0;
		return true;
	}
	return false;
}

static bool mic_sg_dev_open, mic_sg_cap_open;
static uint32_t mic_rd_logged, mic_rd_err_logged;

static bool
gpr_mic_events(uint32_t src_port, __unused uint32_t dest_port, uint32_t opcode, uint32_t token, const uint32_t *payload,
    uint32_t length)
{
	if (src_port != MIC_AR_RD_IID || !(token & READ_TOKEN) || (token & 0x3fffffff) >= MIC_PERIODS) {
		return false;
	}
	if (opcode == AR_DATA_RSP_RD_SH_MEM_EP_DONE) {
		uint32_t st = (length >= 4) ? payload[0] : 0xffffffffu;
		uint32_t got = (length >= 20) ? payload[4] : 0;

		if (length < 20 || st != 0) {
			OSIncrementAtomic((volatile SInt32 *)&read_errors);
			if (mic_rd_err_logged++ < 3) {
				say("mic: AR read done ERROR token=%#x status=%#x bytes=%u len=%u\n", token, st, got, length);
			}
		} else if (mic_rd_logged++ < 3) {
			say("mic: AR read done ok token=%#x bytes=%u len=%u\n", token, got, length);
		}
		read_sizes[token & 0x3fffffff] = got;
		OSIncrementAtomic((volatile SInt32 *)&reads_done);
		OSBitOrAtomic(1u << (token & 31), &read_ready);
		return true;
	}
	if (opcode == AR_GPR_BASIC_RSP_RESULT) {
		OSIncrementAtomic((volatile SInt32 *)&read_errors);
		if (mic_rd_err_logged++ < 3) {
			say("mic: AR read BASIC_RSP token=%#x op=%#x st=%#x len=%u\n",
			    token, length >= 4 ? payload[0] : 0, length >= 8 ? payload[1] : 0, length);
		}
		OSBitOrAtomic(1u << (token & 31), &read_ready);
		read_sizes[token & 0x3fffffff] = 0;
		return true;
	}
	return false;
}

static bool
mic_read(unsigned period)
{
	uint64_t addr = mic_address + 4096 * period;

	if (hakios_adsp_is_gpr()) {
		struct {
			uint32_t addr_lsw, addr_msw, handle, size;
			uint32_t md_lsw, md_msw, md_handle, md_size;
		} __attribute__((packed)) rd = { (uint32_t)addr, (uint32_t)(addr >> 32), mic_map_handle, MIC_PERIOD_BYTES,
			                         0, 0, 0, 0 };

		return hakios_adsp_gpr(MIC_GPR_DATA_PORT, MIC_AR_RD_IID, READ_TOKEN | period, AR_DATA_CMD_RD_SH_MEM_EP_V2,
		    &rd, sizeof(rd), 0, NULL);
	}
	{
		uint32_t read[5] = { (uint32_t)addr, (uint32_t)(addr >> 32), mic_map_handle, MIC_PERIOD_BYTES, period };

		return hakios_adsp_apr(APR_SVC_ASM, MIC_STREAM_PORT, READ_TOKEN | period, ASM_DATA_CMD_READ_V2, read,
		    sizeof(read), 0, NULL);
	}
}

static bool
afe_port_param(uint32_t module, uint32_t param, const void *data, uint16_t size, const char *what)
{
	uint8_t packet[16 + sizeof(struct afe_param) + 64];
	struct afe_param *p = (struct afe_param *)(packet + 16);

	bzero(packet, sizeof(packet));
	*(uint16_t *)packet = MIC_PORT;
	*(uint16_t *)(packet + 2) = (uint16_t)(sizeof(*p) + size);
	p->module = module;
	p->param = param;
	p->size = size;
	memcpy(packet + 16 + sizeof(*p), data, size);
	return command(what, APR_SVC_AFE, AFE_PORT_CMD_SET_PARAM_V2, packet, 16 + (uint32_t)sizeof(*p) + size, 0, NULL);
}

/* a command of the stream's or the path's not done: refused (with what came back), or not answered at all */
static void
not_done(const char *what, bool answered, const struct hakios_apr_answer *answer, uint32_t status)
{
	if (answered) {
		say("mic: %s: REFUSED (%#x %#x)\n", what, answer->opcode, status);
	} else {
		say("mic: %s: NO ANSWER\n", what);
	}
}

/* the stream and the path, opened, mapped and routed (msm-pcm-q6 and q6adm/q6asm at a recording's open and prepare) */
static bool
dsp_path_on(void)
{
	struct {
		uint16_t pool, regions;
		uint32_t property, low, high, size;
	} __attribute__((packed)) map = { ASM_SHMEM_4K_POOL, 1, 0, 0, 0, 0 };
	struct {
		uint16_t flags, mode, endpoint1, endpoint2;
		uint32_t topology;
		uint16_t channels, bits;
		uint32_t rate;
		uint8_t map[8];
	} __attribute__((packed)) open = { 0, ADM_PATH_LIVE_RECORDING, MIC_PORT, 0xffff, ADM_TOPOLOGY_NONE, 1, 16, MIC_RATE,
		                           { PCM_CHANNEL_FC } };
	struct {
		uint32_t mode, endpoint, topology, format;
		uint16_t bits, reserved;
	} __attribute__((packed)) reading = { 0, 0, ASM_TOPOLOGY_NONE, ASM_MEDIA_FMT_MULTI_CHANNEL_PCM_V2, 16, 0 };
	struct {
		uint32_t param, size, frames_per_buffer, block_size;
		uint16_t channels, bits;
		uint32_t rate;
		uint16_t is_signed, reserved;
		uint8_t map[8];
	} __attribute__((packed)) encoder = { ASM_PARAM_ID_ENCDEC_ENC_CFG_BLK_V2, 28, 0, 20, 1, 16, MIC_RATE, 1, 0, { PCM_CHANNEL_FC } };
	struct {
		uint32_t matrix, sessions;
		uint16_t session, copps;
		uint16_t copp[2];
	} __attribute__((packed)) route = { ADM_MATRIX_AUDIO_TX, 1, MIC_SESSION, 1, { 0, 0 } };
	struct hakios_apr_answer answer;
	uint32_t bytes = 0;
	bool answered;

	if (!hakios_audio_dsp_memory(&mic_memory, &mic_address, &bytes) || bytes < MIC_PERIODS * 4096) {
		say("mic: no memory the DSP can see\n");
		return false;
	}
	memory_taken = true;
	if (hakios_adsp_is_gpr()) {
		struct {
			struct ar_cmd_header hdr;
			struct ar_param_data p_mf;
			uint32_t sample_rate;
			uint16_t bit_width, num_channels;
			uint32_t data_format;
			uint32_t pad_mf;
			struct ar_param_data p_fs;
			uint32_t frame_size_factor;
			uint32_t pad_fs;
			struct ar_param_data p_intf;
			uint32_t lpaif_type, intf_index, active_channels_mask, intf_resv;
			struct ar_param_data p_pwr;
			uint32_t power_mode;
			uint32_t pad_pwr;
		} __attribute__((packed)) cdc_cfg;
		struct {
			struct ar_cmd_header hdr;
			struct ar_pcm_out_block cnv;
			struct ar_pcm_out_block enc;
			struct ar_param_data p_rdcfg;
			uint32_t rd_frames, rd_md;
		} __attribute__((packed)) cap_cfg;
		const uint32_t sgs[2] = { MIC_AR_SG_DEV, MIC_AR_SG_CAP };
		struct hakios_apr_answer ans;

		mic_rd_logged = mic_rd_err_logged = 0;
		hakios_adsp_gpr_events_second(gpr_mic_events);
		bzero(&ans, sizeof(ans));
		if (!ar_apm_shmem_map_ex(MIC_GPR_PORT, mic_address, MIC_PERIODS * 4096, &mic_map_handle, &ans)) {
			say("mic: AudioReach shared memory map failed (opcode %#x len %u w0 %#x w1 %#x)\n",
			    ans.opcode, ans.length, ans.words[0], ans.words[1]);
			return false;
		}
		mic_mapped = true;

		/* 1. Device SG (0x4e07): CODEC_DMA_SOURCE (0x07001024, iid 0x6070). */
		bzero(&ans, sizeof(ans));
		if (!ar_apm_graph_open_1mod_ex(MIC_GPR_PORT, MIC_AR_SG_DEV, AR_SG_DIR_TX, AR_SG_SCENARIO_RECORD,
		    MIC_AR_CONT_DEV, AR_CONT_POS_GLOBAL_DEV,
		    AR_MOD_CODEC_DMA_SOURCE, MIC_AR_CDC_IID, 0, 1, &ans)) {
			say("mic: AudioReach dev graph open failed (sg %#x, opcode %#x len %u w0 %#x w1 %#x)\n",
			    MIC_AR_SG_DEV, ans.opcode, ans.length, ans.words[0], ans.words[1]);
			return false;
		}
		mic_sg_dev_open = true;
		mic_copp_open = true;

		/* 2. Capture stream SG (0x4e03): CODEC_DMA_SOURCE -> PCM_CNV -> PCM_ENC -> RD_SHMEM (stream container pos=1). */
		bzero(&ans, sizeof(ans));
		if (!ar_apm_graph_open_3mod_link_ex(MIC_GPR_PORT, MIC_AR_SG_CAP, AR_SG_DIR_TX, AR_SG_SCENARIO_RECORD,
		    MIC_AR_CONT_CAP, AR_CONT_POS_STREAM,
		    AR_MOD_PCM_CNV,          MIC_AR_CNV_IID, 1, 1,
		    AR_MOD_PCM_ENC,          MIC_AR_ENC_IID, 1, 1,
		    AR_MOD_RD_SHARED_MEM_EP, MIC_AR_RD_IID,  1, 0,
		    MIC_AR_CDC_IID, MIC_AR_CNV_IID,
		    MIC_AR_CNV_IID, MIC_AR_ENC_IID,
		    MIC_AR_ENC_IID, MIC_AR_RD_IID, &ans)) {
			say("mic: AudioReach capture graph open failed (sg %#x, opcode %#x len %u w0 %#x w1 %#x)\n",
			    MIC_AR_SG_CAP, ans.opcode, ans.length, ans.words[0], ans.words[1]);
			return false;
		}
		mic_sg_cap_open = true;

		/* 3. Configure CODEC_DMA_SOURCE (exact unpadded param_sizes matching AudioReach / shennong). */
		bzero(&cdc_cfg, sizeof(cdc_cfg));
		cdc_cfg.hdr.payload_size = sizeof(cdc_cfg) - sizeof(cdc_cfg.hdr);
		cdc_cfg.p_mf = (struct ar_param_data){ MIC_AR_CDC_IID, AR_APM_PARAM_HW_EP_MF_CFG, 12, 0 };
		cdc_cfg.sample_rate = MIC_RATE;
		cdc_cfg.bit_width = 16;
		cdc_cfg.num_channels = 1;
		cdc_cfg.data_format = 1;
		cdc_cfg.p_fs = (struct ar_param_data){ MIC_AR_CDC_IID, AR_APM_PARAM_HW_EP_FS_FACTOR, 4, 0 };
		cdc_cfg.frame_size_factor = 1;
		cdc_cfg.p_intf = (struct ar_param_data){ MIC_AR_CDC_IID, AR_APM_PARAM_CODEC_DMA_INTF_CFG, 16, 0 };
		cdc_cfg.lpaif_type = 1; /* RXTX */
		cdc_cfg.intf_index = 4; /* TX_CODEC_DMA_TX_3 */
		cdc_cfg.active_channels_mask = 1u << 1;
		cdc_cfg.p_pwr = (struct ar_param_data){ MIC_AR_CDC_IID, AR_APM_PARAM_HW_EP_POWER_MODE, 4, 0 };
		cdc_cfg.power_mode = 0; /* DEFAULT (sound.c leaves power mode default; pm=2 returned 0 reads in r178) */
		bzero(&ans, sizeof(ans));
		if (!hakios_adsp_gpr(MIC_GPR_PORT, AR_GPR_APM_IID, 0, AR_APM_CMD_SET_CFG, &cdc_cfg, sizeof(cdc_cfg), 1000, &ans) ||
		    !ar_gpr_ok(&ans, 0)) {
			say("mic: AudioReach capture dev configure failed (opcode %#x len %u w0 %#x w1 %#x)\n",
			    ans.opcode, ans.length, ans.words[0], ans.words[1]);
			return false;
		}

		/* 4. Configure PCM_CNV, PCM_ENC (16-bit mono interleaved, FC=3), and RD_SH_MEM_CFG (0x08001007). */
		bzero(&cap_cfg, sizeof(cap_cfg));
		cap_cfg.hdr.payload_size = sizeof(cap_cfg) - sizeof(cap_cfg.hdr);
		ar_fill_pcm_out(&cap_cfg.cnv, MIC_AR_CNV_IID, 16, 1, AR_PCM_INTERLEAVED);
		ar_fill_pcm_out(&cap_cfg.enc, MIC_AR_ENC_IID, 16, 1, AR_PCM_INTERLEAVED);
		cap_cfg.cnv.channel_map[0] = 3; /* PCM_CHANNEL_FC (matches hakios.mic_shennong.c) */
		cap_cfg.enc.channel_map[0] = 3;
		cap_cfg.p_rdcfg = (struct ar_param_data){ MIC_AR_RD_IID, 0x08001007u, 8, 0 };
		bzero(&ans, sizeof(ans));
		if (!hakios_adsp_gpr(MIC_GPR_PORT, AR_GPR_APM_IID, 0, AR_APM_CMD_SET_CFG, &cap_cfg, sizeof(cap_cfg), 1000, &ans) ||
		    !ar_gpr_ok(&ans, 0)) {
			say("mic: AudioReach capture stream configure failed (opcode %#x len %u w0 %#x w1 %#x)\n",
			    ans.opcode, ans.length, ans.words[0], ans.words[1]);
			return false;
		}

		/* 5. Prepare device + capture subgraphs together. */
		bzero(&ans, sizeof(ans));
		if (!ar_apm_graph_mgmt_list_ex(MIC_GPR_PORT, AR_APM_CMD_GRAPH_PREPARE, sgs, 2, &ans)) {
			say("mic: AudioReach capture prepare failed (opcode %#x len %u w0 %#x w1 %#x)\n",
			    ans.opcode, ans.length, ans.words[0], ans.words[1]);
			return false;
		}
		mic_stream_open = true;
		say("mic: AudioReach capture graphs prepared (sg %#x+%#x, TX3 mask=2, pm=0, rdcfg=0)\n", MIC_AR_SG_DEV, MIC_AR_SG_CAP);
		return true;
	}
	map.low = (uint32_t)mic_address;
	map.high = (uint32_t)(mic_address >> 32);
	map.size = MIC_PERIODS * 4096;
	hakios_adsp_apr_events_second(mic_events);
	if (!command("our periods for the microphone, mapped for the DSP", APR_SVC_ASM, ASM_CMD_SHARED_MEM_MAP_REGIONS, &map,
	    sizeof(map), ASM_CMDRSP_SHARED_MEM_MAP_REGIONS, &answer)) {
		if (unanswered) {
			held("our periods for the microphone, mapped for the DSP");
		}
		return false;
	}
	mic_mapped = true;
	mic_map_handle = answer.words[0];
	say("mic: our %u KB at %#llx are the DSP's handle %#x\n", MIC_PERIODS * 4, mic_address, mic_map_handle);
	/* (open before it is asked for: a stream the DSP did not answer for may be open all the same, and is closed) */
	mic_stream_open = true;
	answered = hakios_adsp_apr(APR_SVC_ASM, MIC_STREAM_PORT, 0, ASM_STREAM_CMD_OPEN_READ_V3, &reading, sizeof(reading),
	    APR_WAIT_MS, &answer);
	if (!answered || answer.opcode != APR_BASIC_RSP_RESULT || answer.words[1] != 0) {
		not_done("the stream, opened for reading", answered, &answer, answer.words[1]);
		return false;
	}
	say("mic: the stream (session 2), opened for reading 16-bit linear PCM, no processing: done\n");
	answered = hakios_adsp_apr(APR_SVC_ASM, MIC_STREAM_PORT, 0, ASM_STREAM_CMD_SET_ENCDEC_PARAM, &encoder, sizeof(encoder),
	    APR_WAIT_MS, &answer);
	if (!answered || answer.opcode != APR_BASIC_RSP_RESULT || answer.words[1] != 0) {
		not_done("the stream's format", answered, &answer, answer.words[1]);
		return false;
	}
	say("mic: the stream's format: 1 channel of 16 bits at 48 kHz: done\n");
	answered = hakios_adsp_apr(APR_SVC_ADM, MIC_PORT, 0, ADM_CMD_DEVICE_OPEN_V5, &open, sizeof(open), APR_WAIT_MS, &answer);
	if (!answered) {
		held("a device path from the port");
		return false;
	}
	if (answer.opcode != ADM_CMDRSP_DEVICE_OPEN_V5 || answer.words[0] != 0) {
		not_done("a device path from the port", true, &answer, answer.words[0]);
		return false;
	}
	mic_copp_open = true;
	mic_copp = answer.words[1] & 0xffff;
	route.copp[0] = (uint16_t)mic_copp;
	say("mic: the device path from port %#x is open: COPP %u (live recording, no processing, 1 channel, 16 bits, 48 kHz)\n",
	    MIC_PORT, mic_copp);
	return command("the device path routed to session 2", APR_SVC_ADM, ADM_CMD_MATRIX_MAP_ROUTINGS_V5, &route, sizeof(route), 0,
	           NULL);
}

/* the codec DMA port: TX_CDC_DMA_TX_3, one channel of 16 bits at 48 kHz from decimator 1 */
static bool
dsp_port_on(void)
{
	if (hakios_adsp_is_gpr()) {
		const uint32_t sgs[2] = { MIC_AR_SG_DEV, MIC_AR_SG_CAP };
		struct hakios_apr_answer ans, a_dev, a_cap;
		bool d_ok, c_ok;

		bzero(&ans, sizeof(ans));
		mic_port_on = true;
		if (ar_apm_graph_mgmt_list_ex(MIC_GPR_PORT, AR_APM_CMD_GRAPH_START, sgs, 2, &ans)) {
			return true;
		}
		bzero(&a_dev, sizeof(a_dev));
		bzero(&a_cap, sizeof(a_cap));
		d_ok = ar_apm_graph_mgmt_ex(MIC_GPR_PORT, AR_APM_CMD_GRAPH_START, MIC_AR_SG_DEV, &a_dev);
		c_ok = d_ok ? ar_apm_graph_mgmt_ex(MIC_GPR_PORT, AR_APM_CMD_GRAPH_START, MIC_AR_SG_CAP, &a_cap) : false;
		say("mic: AudioReach capture start failed (opcode %#x len %u w0 %#x w1 %#x; dev=%d:%#x cap=%d:%#x)\n",
		    ans.opcode, ans.length, ans.words[0], ans.words[1],
		    d_ok ? 1 : 0, a_dev.words[1], c_ok ? 1 : 0, a_cap.words[1]);
		if (d_ok && c_ok) {
			say("mic: AudioReach capture STARTED individually (dev+cap ok; combined w0 %#x w1 %#x)\n",
			    ans.words[0], ans.words[1]);
			return true;
		}
		if (d_ok) {
			(void)ar_apm_graph_mgmt(MIC_GPR_PORT, AR_APM_CMD_GRAPH_STOP, MIC_AR_SG_DEV);
		}
		/* Retry alternate CODEC_DMA_SOURCE bit width / power mode in case DEFAULT/16b caused EFAILED. */
		static const struct {
			uint16_t bits;
			uint32_t pm;
		} retries[] = {
			{ 16, 2 },
			{ 24, 0 },
			{ 24, 2 },
		};
		for (unsigned r = 0; r < sizeof(retries) / sizeof(retries[0]); r++) {
			struct {
				struct ar_cmd_header hdr;
				struct ar_param_data p_mf;
				uint32_t sample_rate;
				uint16_t bit_width, num_channels;
				uint32_t data_format, pad_mf;
				struct ar_param_data p_pwr;
				uint32_t power_mode, pad_pwr;
			} __attribute__((packed)) rc;

			bzero(&rc, sizeof(rc));
			rc.hdr.payload_size = sizeof(rc) - sizeof(rc.hdr);
			rc.p_mf = (struct ar_param_data){ MIC_AR_CDC_IID, AR_APM_PARAM_HW_EP_MF_CFG, 12, 0 };
			rc.sample_rate = MIC_RATE;
			rc.bit_width = retries[r].bits;
			rc.num_channels = 1;
			rc.data_format = 1;
			rc.p_pwr = (struct ar_param_data){ MIC_AR_CDC_IID, AR_APM_PARAM_HW_EP_POWER_MODE, 4, 0 };
			rc.power_mode = retries[r].pm;
			bzero(&ans, sizeof(ans));
			if (!hakios_adsp_gpr(MIC_GPR_PORT, AR_GPR_APM_IID, 0, AR_APM_CMD_SET_CFG, &rc, sizeof(rc), 1000, &ans) ||
			    !ar_gpr_ok(&ans, 0)) {
				continue;
			}
			bzero(&ans, sizeof(ans));
			if (!ar_apm_graph_mgmt_list_ex(MIC_GPR_PORT, AR_APM_CMD_GRAPH_PREPARE, sgs, 2, &ans)) {
				continue;
			}
			bzero(&ans, sizeof(ans));
			if (ar_apm_graph_mgmt_list_ex(MIC_GPR_PORT, AR_APM_CMD_GRAPH_START, sgs, 2, &ans)) {
				say("mic: AudioReach capture STARTED on retry (bits=%u pm=%u)\n", retries[r].bits, retries[r].pm);
				return true;
			}
			say("mic: AudioReach capture retry failed (bits=%u pm=%u w0 %#x w1 %#x)\n",
			    retries[r].bits, retries[r].pm, ans.words[0], ans.words[1]);
		}
		return false;
	}
	struct {
		uint32_t version, rate;
		uint16_t bits, format, channels, mask;
	} __attribute__((packed)) config = { 1, MIC_RATE, 16, 0, 1, 1u << 1 };
	uint16_t start[2] = { MIC_PORT, 0 };

	if (!afe_port_param(AFE_MODULE_AUDIO_DEV_INTERFACE, AFE_PARAM_ID_CODEC_DMA_CONFIG, &config, sizeof(config),
	    "the port TX_CDC_DMA_TX_3 (0xb037): 1 channel of 16 bits at 48 kHz, decimator 1")) {
		return false;
	}
	/* (on before it is asked for: a start the DSP did not answer may have been done, and is stopped) */
	mic_port_on = true;
	return command("the port 0xb037, started", APR_SVC_AFE, AFE_PORT_CMD_DEVICE_START, start, sizeof(start), 0, NULL);
}

static void
dsp_off(void)
{
	uint16_t stop[2] = { MIC_PORT, 0 };

	if (hakios_adsp_is_gpr()) {
		const uint32_t sgs[2] = { MIC_AR_SG_CAP, MIC_AR_SG_DEV };

		if (mic_port_on) {
			ar_apm_graph_mgmt_list_ex(MIC_GPR_PORT, AR_APM_CMD_GRAPH_STOP, sgs, 2, NULL);
			mic_port_on = false;
		}
		if (mic_sg_cap_open && mic_sg_dev_open) {
			ar_apm_graph_mgmt_list_ex(MIC_GPR_PORT, AR_APM_CMD_GRAPH_CLOSE, sgs, 2, NULL);
			mic_sg_cap_open = mic_sg_dev_open = false;
			mic_copp_open = false;
		} else {
			if (mic_sg_cap_open) {
				ar_apm_graph_mgmt(MIC_GPR_PORT, AR_APM_CMD_GRAPH_CLOSE, MIC_AR_SG_CAP);
				mic_sg_cap_open = false;
			}
			if (mic_sg_dev_open) {
				ar_apm_graph_mgmt(MIC_GPR_PORT, AR_APM_CMD_GRAPH_CLOSE, MIC_AR_SG_DEV);
				mic_sg_dev_open = false;
			}
			mic_copp_open = false;
		}
		mic_stream_open = false;
		if (mic_mapped) {
			ar_apm_shmem_unmap(MIC_GPR_PORT, mic_map_handle);
			mic_mapped = false;
		}
		hakios_adsp_gpr_events_second(NULL);
		if (memory_taken) {
			hakios_audio_dsp_memory_put();
			memory_taken = false;
		}
		return;
	}
	if (mic_stream_open) {
		(void)hakios_adsp_apr(APR_SVC_ASM, MIC_STREAM_PORT, 0, ASM_STREAM_CMD_CLOSE, NULL, 0, APR_WAIT_MS, NULL);
		say("mic: the stream, closed\n");
		mic_stream_open = false;
	}
	if (mic_copp_open) {
		(void)hakios_adsp_apr(APR_SVC_ADM, (uint16_t)mic_copp, 0, ADM_CMD_DEVICE_CLOSE_V5, NULL, 0, APR_WAIT_MS, NULL);
		say("mic: the device path, closed\n");
		mic_copp_open = false;
	}
	if (mic_port_on) {
		(void)command("the port 0xb037, stopped", APR_SVC_AFE, AFE_PORT_CMD_DEVICE_STOP, stop, sizeof(stop), 0, NULL);
		mic_port_on = false;
	}
	if (mic_mapped) {
		(void)command("our periods, unmapped", APR_SVC_ASM, ASM_CMD_SHARED_MEM_UNMAP_REGIONS, &mic_map_handle,
		    sizeof(mic_map_handle), 0, NULL);
		mic_mapped = false;
	}
	hakios_adsp_apr_events_second(NULL);
	if (memory_taken) {
		hakios_audio_dsp_memory_put();
		memory_taken = false;
	}
}

/* ---- mic=4: the microphone for Darwin ------------------------------------------------------------------- */

/*
 * What the microphone hears goes into a ring, and /dev/hakios-mic gives it to Darwin's audio server
 * (HakiosAudio.driver's device "Codec", components/audio/audio_plugin.c): 16-bit samples, one channel,
 * 48 kHz. The path is up only while the device is open (the audio server opens it when its input
 * starts and closes it when it stops), and a read never waits: it gives what has come, keeping the
 * reader about 40 ms behind the DSP (it comes in 20 ms periods), and nothing until that much is
 * there; the audio server makes up the rest with silence.
 */
#define RING_FRAMES             16384           /* 341 ms; a power of two */
#define RING_KEEP               1920            /* 40 ms: how far behind the DSP a reader is kept */
#define RING_MOST               4800            /* 100 ms: more than this waiting, and the oldest is skipped */

static int16_t *ring;
static volatile uint64_t ring_written;          /* frames put into the ring since the device was made */
static uint64_t ring_read;                      /* frames taken from it (one reader: the audio server) */
static bool ring_primed;                        /* the reader is RING_KEEP behind; false after it ran dry */
static uint64_t ring_skipped, ring_dry;         /* frames skipped, reads that found too little: said when Darwin stops */
static volatile uint32_t darwin_wants;             /* the device is open */
static volatile bool stopping;                  /* the run ends (hakios_mic_dsp_down()) */
static volatile bool voice_held;                /* voice call owns WCD937x / CODEC_DMA-LPAIF_RXTX-TX-3 */

static void
ring_put(const int16_t *samples, uint32_t count)
{
	uint64_t at = ring_written;

	for (uint32_t i = 0; i < count; i++) {
		ring[(at + i) % RING_FRAMES] = samples[i];
	}
	__atomic_store_n(&ring_written, at + count, __ATOMIC_RELEASE);
}

static int
mic_dev_read(__unused dev_t dev, struct uio *uio, __unused int ioflag)
{
	uint64_t written = __atomic_load_n(&ring_written, __ATOMIC_ACQUIRE), avail, want;
	int error = 0;
	bool dry;

	if (ring == NULL || uio_resid(uio) < 2) {
		return 0;
	}
	want = (uint64_t)uio_resid(uio) / 2;
	avail = written - ring_read;
	if (avail > RING_MOST) {
		ring_skipped += avail - RING_KEEP;
		ring_read = written - RING_KEEP;
		avail = RING_KEEP;
	}
	if (!ring_primed && avail < RING_KEEP) {
		return 0;
	}
	dry = avail < want;
	/* (what a fault kept from the reader is not taken: it is there for the next read, as if this one had not been) */
	while (want > 0 && avail > 0) {
		uint64_t at = ring_read % RING_FRAMES, n = want < avail ? want : avail;

		n = n < RING_FRAMES - at ? n : RING_FRAMES - at;
		error = uiomove((caddr_t)&ring[at], (int)(n * 2), uio);
		if (error != 0) {
			return error;
		}
		ring_read += n;
		want -= n;
		avail -= n;
	}
	ring_dry += dry;
	ring_primed = !dry;
	return 0;
}

static int
mic_dev_open(__unused dev_t dev, __unused int flags, __unused int type, __unused struct proc *p)
{
	darwin_wants = 1;
	return 0;
}

/* (on the last close) */
static int
mic_dev_close(__unused dev_t dev, __unused int flags, __unused int type, __unused struct proc *p)
{
	darwin_wants = 0;
	return 0;
}

static const struct cdevsw mic_cdevsw = {
	.d_open = mic_dev_open, .d_close = mic_dev_close, .d_read = mic_dev_read, .d_write = eno_rdwrt,
	.d_ioctl = eno_ioctl, .d_stop = eno_stop, .d_reset = eno_reset, .d_select = eno_select,
	.d_mmap = eno_mmap, .d_strategy = eno_strat, .d_type = 0
};

/* ---- listening ---------------------------------------------------------------------------------------------- */

static uint32_t mic_secs = 10;

/*
 * The stream run, read for mic_secs (for_darwin: while Darwin has the device open): how loud it is, every
 * second (for Darwin: the first three, then every 30th); into the recording with rec_sound_mic=1; for
 * Darwin into the ring. False if it broke off: the stream not run, its reads not sent, nothing heard
 * for 1.5 s, or a write that did not read back.
 */
static bool
listen(bool for_darwin)
{
	uint32_t run[3] = { 0, 0, 0 }, frames = 0, seconds = 0, peak = 0, periods = 0, empty = 0;
	uint32_t clip = 0, zc = 0, pjump = 0;
	int32_t smin = 32767, smax = -32768, prev_s = 0;
	bool prev_s_ok = false;
	int16_t sprev[8] = { 0 }, smid[8] = { 0 };
	uint8_t shex[16] = { 0 };
	bool sprev_ok = false, smid_ok = false;
	int64_t sum = 0;
	uint64_t squares = 0;
	unsigned next = 0;
	bool unmuted = false, settled = false, tapping = false, heard_nothing = false;
	uint64_t began = mach_absolute_time(), now, elapsed_ms, heard_ms = 0;   /* (heard_ms: the last period with samples) */
	struct hakios_apr_answer answer = { 0 };
	bool answered;

	read_ready = 0;
	reads_done = read_errors = 0;
	if (!hakios_adsp_is_gpr()) {
		answered = hakios_adsp_apr(APR_SVC_ASM, MIC_STREAM_PORT, 0, ASM_SESSION_CMD_RUN_V2, run, sizeof(run), APR_WAIT_MS,
		    &answer);
		if (!answered || answer.opcode != APR_BASIC_RSP_RESULT || answer.words[1] != 0) {
			not_done("the session, run", answered, &answer, answer.words[1]);
			return false;
		}
	}
	say("mic: the session 2, run: done\n");
	for (unsigned p = 0; p < MIC_PERIODS; p++) {
		if (!mic_read(p)) {
			say("mic: a read could not be sent\n");
			return false;
		}
	}
	if (for_darwin) {
		say("mic: LISTENING for Darwin: %u reads of 20 ms given to the DSP\n", MIC_PERIODS);
	} else {
		say("mic: LISTENING: %u reads of 20 ms given to the DSP; for %u s\n", MIC_PERIODS, mic_secs);
	}
	for (;;) {
		absolutetime_to_nanoseconds(mach_absolute_time() - began, &now);
		elapsed_ms = now / NSEC_PER_MSEC;
		if (!unmuted && elapsed_ms >= 200) {            /* TX_MACRO_AMIC_UNMUTE_DELAY_MS */
			unmuted = dec1_unmute();
		}
		if (!settled && elapsed_ms >= 300) {            /* TX_MACRO_AMIC_HPF_DELAY_MS */
			settled = dec1_settled();
			if (settled && hakios_board()->lpass.tx_swr_hctl == 0) {
				uint8_t dp103 = 0, dp121 = 0, dp126 = 0, dp127 = 0, ch1 = 0, mode = 0;

				(void)swr_read(codec_device, 0x0103, &dp103);
				(void)swr_read(codec_device, (uint16_t)(0x121u + 0x10u * bank_now), &dp121);
				(void)swr_read(codec_device, (uint16_t)(0x126u + 0x10u * bank_now), &dp126);
				(void)swr_read(codec_device, (uint16_t)(0x127u + 0x10u * bank_now), &dp127);
				(void)swr_read(codec_device, WCD_ANA_TX_CH1, &ch1);
				(void)swr_read(codec_device, WCD_CDC_TX_ANA_MODE_0_1, &mode);
				say("mic: WCD937x settled: bank=%u dp1cfg=%#x/%#x/%#x/%#x f=%#x ch1=%#x mode=%#x "
				    "tx(484=%#x 48c=%#x 498=%#x)\n",
				    bank_now, dp121, dp126, dp127, dp103, swr_rd(SWRM_MCP_FRAME_CTRL_BANK(bank_now)),
				    ch1, mode, rd(tx_macro.base + TX1_PATH_CFG0), rd(tx_macro.base + TX1_VOL_CTL),
				    rd(tx_macro.base + TX1_PATH_SEC2));
			}
		}
		/* (once in a run: Darwin's later recordings, mic=4, are not shaken again) */
		if (tap == 1 && elapsed_ms >= 2000 && elapsed_ms < 3000) {
			hakios_haptic_pretend(20000);
			tapping = true;
		} else if (tap == 1 && elapsed_ms >= 3000) {
			hakios_haptic_pretend(0);
			tapping = false;
			tap = 2;
		}
		/* (and the run's end, at every level: hakios_mic_dsp_down() waits for this under mic_lock) */
		if ((for_darwin ? !darwin_wants : elapsed_ms >= mic_secs * 1000ull) || stopping || broken || voice_held) {
			break;
		}
		/*
		 * Nothing with samples in it for 1.5 s: no read has come back, or the reads are refused or come
		 * back empty, or the DSP has stopped answering them. Asking again would go on for good, saying nothing.
		 */
		if (elapsed_ms - heard_ms > 1500) {
			if (reads_done == 0) {
				say("mic: NO READ HAS COME BACK in 1.5 s (done=%u err=%u peak=%u)\n", reads_done, read_errors, peak);
			} else {
				say("mic: NOTHING HEARD in 1.5 s (%u reads came back, %u errors): STOPPED (peak=%u)\n", reads_done, read_errors, peak);
			}
			heard_nothing = true;
			break;
		}
		if (!(read_ready & (1u << next))) {
			sleep_ms(2);
			continue;
		}
		OSBitAndAtomic(~(1u << next), &read_ready);
		{
			int16_t *samples = (int16_t *)(mic_memory + 4096 * next);
			uint32_t got = read_sizes[next] / 2;
			int16_t stereo[2 * 240];

			hakios_cache_invalidate((uintptr_t)samples, (uintptr_t)samples + MIC_PERIOD_BYTES);
			got = got > MIC_PERIOD_FRAMES ? MIC_PERIOD_FRAMES : got;
			empty += got == 0;
			if (got > 0) {
				heard_ms = elapsed_ms;
			}
			if (got > 0 && !sprev_ok) {
				for (uint32_t k = 0; k < 8 && k < got; k++) {
					sprev[k] = samples[k];
				}
				memcpy(shex, samples, got >= 8 ? 16 : got * 2);
				sprev_ok = true;
			}
			if (got >= 488 && !smid_ok && periods == 25) {
				for (uint32_t k = 0; k < 8; k++) {
					smid[k] = samples[480 + k];
				}
				smid_ok = true;
			}
			if (got > 0 && prev_s_ok) {
				int32_t dj = (int32_t)samples[0] - prev_s;
				uint32_t ad = (uint32_t)(dj < 0 ? -dj : dj);

				if (ad > pjump) pjump = ad;
			}
			for (uint32_t i = 0; i < got; i++) {
				int32_t v = samples[i];
				uint32_t a = (uint32_t)(v < 0 ? -v : v);

				sum += v;
				squares += (uint64_t)((int64_t)v * v);
				peak = a > peak ? a : peak;
				if (a >= 32760) clip++;
				if (prev_s_ok && ((prev_s < 0) != (v < 0))) zc++;
				prev_s = v;
				prev_s_ok = true;
				if (v < smin) smin = v;
				if (v > smax) smax = v;
			}
			frames += got;
			if (for_darwin) {
				ring_put(samples, got);
			}
			if (hakios_audio_recording_mic()) {
				for (uint32_t i = 0; i < got; i += 240) {
					uint32_t n = got - i < 240 ? got - i : 240;

					for (uint32_t j = 0; j < n; j++) {
						stereo[2 * j] = stereo[2 * j + 1] = samples[i + j];
					}
					hakios_audio_record_fed(stereo, n);
				}
			}
		}
		periods++;
		if (!mic_read(next)) {
			/* (that period would never come back, and this would wait on it for good, saying nothing) */
			say("mic: period %u could not be asked for again: STOPPED\n", next);
			broken = true;
			break;
		}
		next = (next + 1) % MIC_PERIODS;
		if (frames >= MIC_RATE) {
			uint64_t mean_square = squares / frames;
			uint32_t rms = 0;
			int db10 = -999;

			while ((uint64_t)(rms + 1) * (rms + 1) <= mean_square) {
				rms++;
			}
			if (rms > 0) {
				/* 20 log10(rms / 32768), in tenths, by a table of halvings: good enough to tell loud from quiet */
				uint32_t r = rms;
				int tenths = 0;

				while (r < 16384) {
					r *= 2;
					tenths -= 60;   /* 6.02 dB a halving, near enough */
				}
				db10 = tenths - (int)((32768 - r) * 60 / 16384);
			}
			seconds++;
			if (!for_darwin || seconds <= 3 || seconds % 30 == 0) {
				say("mic: second %u: %u frames (%u periods, %u empty), level %d.%d dBFS (rms %u), peak %u, mean %lld, "
				    "clip=%u zc=%u pjump=%u minmax %d..%d s=[%d,%d,%d,%d,%d,%d,%d,%d] mid=[%d,%d,%d,%d,%d,%d,%d,%d] "
				    "hex=%02x%02x%02x%02x%02x%02x%02x%02x%02x%02x%02x%02x%02x%02x%02x%02x; "
				    "reads %u, errors %u%s%s\n", seconds, frames, periods, empty,
				    db10 / 10, db10 < 0 ? -db10 % 10 : db10 % 10, rms, peak, sum / (int64_t)frames,
				    clip, zc, pjump, smin, smax,
				    sprev[0], sprev[1], sprev[2], sprev[3], sprev[4], sprev[5], sprev[6], sprev[7],
				    smid[0], smid[1], smid[2], smid[3], smid[4], smid[5], smid[6], smid[7],
				    shex[0], shex[1], shex[2], shex[3], shex[4], shex[5], shex[6], shex[7],
				    shex[8], shex[9], shex[10], shex[11], shex[12], shex[13], shex[14], shex[15],
				    reads_done, read_errors, unmuted ? "" : " (muted)", settled ? "" : " (settling)");
			}
			frames = periods = empty = peak = clip = zc = pjump = 0;
			smin = 32767;
			smax = -32768;
			bzero(shex, sizeof(shex));
			bzero(smid, sizeof(smid));
			sprev_ok = smid_ok = false;
			sum = 0;
			squares = 0;
		}
	}
	if (tapping) {
		/* (a recording that ended while the motor ran: it is not run again in the next) */
		hakios_haptic_pretend(0);
		tap = 2;
	}
	return !heard_nothing && !broken;
}

static void
undo(void)
{
	dsp_off();
	dec1_off();
	va_mic_off();
	master_off();
	tx_clocks_off();
	pins_restore();
	reset_restore();
	codec_rail_set(false);
	clocks_off();
}

/*
 * Everything up to the stream's run, in a recording's order; false if any of it fails. (Not all of it
 * sets `broken': a vote refused, a link that does not come up, a codec that does not show up do not.)
 */
static bool
path_up(void)
{
	if (!clocks_on()) {
		say("mic: the clocks were not all given: the blocks are not touched\n");
		return false;
	}
	codec_rail_set(true);
	if (!reset_release() || !pins_on() || !tx_clocks_on() || !master_on()) {
		return false;
	}
	sleep_ms(5);    /* ("5 ms for SoundWire's auto-enumeration", wcd938x_bind()) */
	if ((codec_device = codec_wait()) == 0) {
		return false;
	}
	swr_write(0xf, SWRS_SCP_INT_STATUS_MASK_1, 0x04, 0xf);  /* (swrm_runtime_resume(): broadcast) */
	sleep_ms(10);
	if (!quiet) {
		codec_look();
	}
	if (level < 3) {
		return true;
	}
	/* the stream and path, the port's format and start, the codec's widgets */
	if (!(bolero_look() && codec_init() && dsp_path_on() && dsp_port_on() && dec1_on() && (!adc_on || adc1_on()) &&
	    datapath_on())) {
		return false;
	}
	if (!quiet && hakios_board()->lpass.tx_swr_hctl == 0) {
		uint8_t bias = 0, mb1 = 0, ch1 = 0, ch2 = 0, ch3 = 0, ch4 = 0, mode = 0, req = 0, scp = 0, dp_int = 0, dp_ctl = 0;
		uint8_t r3408 = 0, r3409 = 0, r3417 = 0, dp121 = 0, dp126 = 0, dp127 = 0, dp103 = 0;

		(void)swr_read(codec_device, WCD_ANA_BIAS, &bias);
		(void)swr_read(codec_device, WCD_ANA_MICB1, &mb1);
		(void)swr_read(codec_device, WCD_ANA_TX_CH1, &ch1);
		(void)swr_read(codec_device, WCD_ANA_TX_CH2, &ch2);
		(void)swr_read(codec_device, WCD937X_ANA_TX_CH3, &ch3);
		(void)swr_read(codec_device, WCD937X_ANA_TX_CH4, &ch4);
		(void)swr_read(codec_device, WCD_CDC_ANA_CLK_CTL, &r3408);
		(void)swr_read(codec_device, WCD_CDC_DIG_CLK_CTL, &r3409);
		(void)swr_read(codec_device, WCD_CDC_ANA_TX_CLK_CTL, &r3417);
		(void)swr_read(codec_device, WCD_CDC_TX_ANA_MODE_0_1, &mode);
		(void)swr_read(codec_device, WCD_CDC_REQ_CTL, &req);
		(void)swr_read(codec_device, SWRS_SCP_CONTROL, &scp);
		(void)swr_read(codec_device, 0x0100, &dp_int);
		(void)swr_read(codec_device, 0x0102, &dp_ctl);
		(void)swr_read(codec_device, 0x0103, &dp103);
		(void)swr_read(codec_device, (uint16_t)(0x121u + 0x10u * bank_now), &dp121);
		(void)swr_read(codec_device, (uint16_t)(0x126u + 0x10u * bank_now), &dp126);
		(void)swr_read(codec_device, (uint16_t)(0x127u + 0x10u * bank_now), &dp127);
		say("mic: WCD937x regs: cfg(bank=%u off1=%u lane=%u si=%u msi=%u ch=1) "
		    "bias=%#x mb1=%#x ch=%#x/%#x/%#x/%#x 3408=%#x 3409=%#x 3417=%#x mode0=%#x mode=%#x req=%#x scp=%#x dp1=%#x/%#x "
		    "dp1cfg=%#x/%#x/%#x/%#x swr(10=%#x 14=%#x 1044=%#x f=%#x din1=%#x dpc=%#x dp2=%#x) "
		    "tx(88=%#x d0=%#x 108=%#x 10c=%#x 480=%#x 484=%#x 48c=%#x 498=%#x) va94=%#x\n",
		    bank_now, last_off1, last_lane, last_si, last_msi,
		    bias, mb1, ch1, ch2, ch3, ch4, r3408, r3409, r3417, found_mode3410, mode, req, scp, dp_int, dp_ctl,
		    dp121, dp126, dp127, dp103,
		    swr_rd(SWRM_COMP_FEATURE_CFG), swr_rd(SWRM_COMP_STATUS), swr_rd(SWRM_MCP_BUS_CTRL),
		    swr_rd(SWRM_MCP_FRAME_CTRL_BANK(bank_now)),
		    swr_rd(SWRM_DIN_DP_PCM_PORT_CTRL(1)), swr_rd(SWRM_DP_PORT_CTRL_BANK(1, bank_now)),
		    swr_rd(SWRM_DP_PORT_CTRL_2_BANK(1, bank_now)),
		    rd(tx_macro.base + TX_TOP_CSR_SWR_CTRL), rd(tx_macro.base + TX_SWR_MIC0_CTL),
		    rd(tx_macro.base + TX_ADC_MUX1_CFG0), rd(tx_macro.base + TX_ADC_MUX1_CFG1),
		    rd(tx_macro.base + TX1_PATH_CTL), rd(tx_macro.base + TX1_PATH_CFG0),
		    rd(tx_macro.base + TX1_VOL_CTL), rd(tx_macro.base + TX1_PATH_SEC2), rd(va_macro.base + 0x094));
	}
	return true;
}

/*
 * mic=4: the path up whenever Darwin opens /dev/hakios-mic, down when it closes it; after three
 * recordings that broke off, no more until the run ends. After one that broke off, the next waits
 * until Darwin has closed the device and opened it again, and RETRY_MS at least: its audio server
 * may well open it again at once.
 */
#define RETRY_MS                1000

static void
for_darwin(void)
{
	int major = cdevsw_add(-1, &mic_cdevsw);
	unsigned recordings = 0, failures = 0;

	ring = kalloc_data(RING_FRAMES * sizeof(int16_t), Z_WAITOK | Z_ZERO);
	if (ring == NULL || major < 0 ||
	    devfs_make_node(makedev(major, 0), DEVFS_CHAR, UID_ROOT, GID_WHEEL, 0666, "hakios-mic") == NULL) {
		say("mic: /dev/hakios-mic cannot be made\n");
		return;
	}
	say("mic: THE MICROPHONE IS DARWIN'S (/dev/hakios-mic) from here on, until the run ends: it listens only while Darwin records\n");
	while (!stopping) {
		uint64_t began, ns;
		bool failed, closed;

		if (!darwin_wants || voice_held) {
			sleep_ms(20);
			continue;
		}
		lck_mtx_lock(&mic_lock);
		if (stopping) {
			lck_mtx_unlock(&mic_lock);
			break;
		}
		recordings++;
		quiet = recordings > 1;
		ring_primed = false;
		ring_skipped = ring_dry = 0;
		ring_read = __atomic_load_n(&ring_written, __ATOMIC_ACQUIRE);
		began = mach_absolute_time();
		say("mic: Darwin records (%u): the path up%s\n", recordings, quiet ? " (the lines that say all went well are not said again)" :
		    "");
		failed = !path_up() || !listen(true) || broken;
		absolutetime_to_nanoseconds(mach_absolute_time() - began, &ns);
		say("mic: Darwin's recording %u %s after %llu.%llu s; last: %s; %llu frames skipped as too late, %llu reads found too little\n",
		    recordings, failed ? "BROKE OFF" : "ended", ns / NSEC_PER_SEC, ns % NSEC_PER_SEC / (NSEC_PER_SEC / 10), last_write,
		    ring_skipped, ring_dry);
		undo();
		lck_mtx_unlock(&mic_lock);
		if (dsp_held) {
			break;          /* (said where the DSP did not answer) */
		}
		if (failed) {
			broken = false;
			if (++failures >= 3) {
				say("mic: three recordings broke off: the microphone stays off until the run ends\n");
				break;
			}
			closed = false;
			for (unsigned waited = 0; (!closed || waited < RETRY_MS) && !stopping; waited += 20) {
				closed = closed || !darwin_wants;
				sleep_ms(20);
			}
		}
	}
}

static void
mic_thread(__unused void *parameter, __unused wait_result_t result)
{
	say("mic: level %u: %s\n", level, level == 1 ? "a look, after the LPASS's votes and clocks; nothing written to the codec" :
	    level == 2 ? "the codec brought up to answer on SoundWire, nothing of it set; then all undone" :
	    level == 3 ? "the main microphone, as Android records from it, listened to; then all undone" :
	    "the main microphone for Darwin (/dev/hakios-mic), up while Darwin records");
	if (level == 4) {
		for_darwin();
	} else {
		lck_mtx_lock(&mic_lock);
		if (stopping) {
			/* (the run ended before this began: nothing is brought up after hakios_mic_dsp_down() has undone it) */
			say("mic: the run has ended: nothing brought up\n");
		} else if (level == 1) {
			if (clocks_on()) {
				sleep_ms(10);
				look();
			} else {
				say("mic: the clocks were not all given: the blocks are not touched\n");
			}
		} else {
			bool done = path_up() && (level < 3 || listen(false));

			say("mic: %s; last: %s\n", !done || broken ? "STOPPED" : level >= 3 ? "listened" : "done", last_write);
		}
		undo();
		lck_mtx_unlock(&mic_lock);
	}
	running = false;
	say("mic: done\n");
	thread_terminate(current_thread());
}

void
hakios_mic_dsp_up(void)
{
	thread_t thread;

	if (!PE_parse_boot_argn("mic", &level, sizeof(level)) || level == 0) {
		return;
	}
	if (!hakios_board_has(HAKIOS_HAS_MIC_WCD938X)) {
		/* the codec, its pins and its SoundWire wiring below are one phone's */
		say("mic: disabled: this board's board.dts lists no \"mic-wcd938x\"\n");
		level = 0;
		return;
	}
	if (hakios_board()->pins.tlmm == 0 || hakios_board()->lpass.tx_macro == 0) {
		say("mic: disabled: the SoC file does not say where the pins and the audio subsystem's blocks are (pins { }, lpass { })\n");
		level = 0;
		return;
	}
	if (!hakios_board()->mic.wired) {
		say("mic: disabled: the board file does not say which pin the codec's reset is on (mic { })\n");
		level = 0;
		return;
	}
	blocks_from_board();
	level = level > 4 ? 4 : level;
	PE_parse_boot_argn("mic_secs", &mic_secs, sizeof(mic_secs));
	PE_parse_boot_argn("mic_input", &smic_input, sizeof(smic_input));
	PE_parse_boot_argn("mic_adc", &adc_on, sizeof(adc_on));
	PE_parse_boot_argn("mic_main", &main_timing, sizeof(main_timing));
	PE_parse_boot_argn("mic_test", &test_bits, sizeof(test_bits));
	PE_parse_boot_argn("mic_tap", &tap, sizeof(tap));
	PE_parse_boot_argn("mic_vol", &mic_vol, sizeof(mic_vol));
	PE_parse_boot_argn("mic_adc_gain", &mic_adc_gain, sizeof(mic_adc_gain));
	PE_parse_boot_argn("mic_si", &mic_si, sizeof(mic_si));
	PE_parse_boot_argn("mic_msi", &mic_msi, sizeof(mic_msi));
	PE_parse_boot_argn("mic_off1", &mic_off1, sizeof(mic_off1));
	PE_parse_boot_argn("mic_lane", &mic_lane, sizeof(mic_lane));
	PE_parse_boot_argn("mic_tx_swr", &mic_tx_swr, sizeof(mic_tx_swr));
	PE_parse_boot_argn("mic_va94", &mic_va94, sizeof(mic_va94));
	PE_parse_boot_argn("mic_din1", &mic_din1, sizeof(mic_din1));
	PE_parse_boot_argn("mic_div2", &mic_div2, sizeof(mic_div2));
	PE_parse_boot_argn("mic_mode", &mic_mode, sizeof(mic_mode));
	PE_parse_boot_argn("mic_hpf", &mic_hpf, sizeof(mic_hpf));
	PE_parse_boot_argn("mic_pwr", &mic_pwr, sizeof(mic_pwr));
	if (smic_input == 0) {
		say("mic: WARNING: mic_input=0 forces ZERO silence into TX DEC1 (remove mic_input=0 for real mic)\n");
	}
	if (main_timing != 0) {
		say("mic: WARNING: mic_main=%u bypasses Garnet 9.6 MHz off1=1/lane=0 defaults (remove mic_main=1)\n", main_timing);
	}
	if (mic_msi != 0xff) {
		say("mic: WARNING: mic_msi=%u overrides auto master sample interval\n", mic_msi);
	}
	if (mic_pwr == 0) {
		say("mic: WARNING: mic_pwr=0 silenced WCD937x ADC1 in r199_155225 (-90 dBFS, rms=1)\n");
	}
	mic_secs = mic_secs < 1 ? 1 : mic_secs > 600 ? 600 : mic_secs;
	running = true;
	if (kernel_thread_start(mic_thread, NULL, &thread) != KERN_SUCCESS) {
		running = false;
		return;
	}
	thread_deallocate(thread);
}

void
hakios_mic_voice_hold(bool hold)
{
	voice_held = hold;
	if (!running) {
		return;
	}
	if (hold) {
		/* Taking and releasing mic_lock waits until any active recording exits listen() and finishes undo(). */
		lck_mtx_lock(&mic_lock);
		say("mic: paused for voice call (WCD937x/CODEC_DMA yielded)\n");
		lck_mtx_unlock(&mic_lock);
	} else {
		say("mic: resumed after voice call\n");
	}
}

bool
hakios_mic_voice_hw(bool on)
{
	bool ok = false;

	if (!hakios_board_has(HAKIOS_HAS_MIC_WCD938X) ||
	    hakios_board()->pins.tlmm == 0 || hakios_board()->lpass.tx_macro == 0 ||
	    !hakios_board()->mic.wired) {
		say("mic: voice hw skipped (board has no WCD937x/938x mic wiring)\n");
		return false;
	}
	lck_mtx_lock(&mic_lock);
	if (!on) {
		undo();
		lck_mtx_unlock(&mic_lock);
		say("mic: voice hw torn down (WCD937x/SWR2/DEC1 off)\n");
		return true;
	}
	blocks_from_board();
	broken = false;
	if (!clocks_on()) {
		say("mic: voice hw: Q6PRM clocks refused\n");
		goto fail;
	}
	codec_rail_set(true);
	if (!reset_release() || !pins_on() || !tx_clocks_on() || !master_on()) {
		say("mic: voice hw: SWR2/LPASS TX bring-up failed (%s)\n", last_write);
		goto fail;
	}
	sleep_ms(5);
	if ((codec_device = codec_wait()) == 0) {
		say("mic: voice hw: WCD937x did not enumerate on SoundWire\n");
		goto fail;
	}
	swr_write(0xf, SWRS_SCP_INT_STATUS_MASK_1, 0x04, 0xf);
	sleep_ms(10);
	if (!(bolero_look() && codec_init() && dec1_on() && (!adc_on || adc1_on()) && datapath_on())) {
		say("mic: voice hw: WCD937x/DEC1 path bring-up failed (%s)\n", last_write);
		goto fail;
	}
	sleep_ms(50);
	(void)dec1_unmute();
	sleep_ms(20);
	(void)dec1_settled();
	ok = !broken;
	if (!ok) {
		say("mic: voice hw: DEC1 unmute/settle failed (%s)\n", last_write);
		goto fail;
	}
	lck_mtx_unlock(&mic_lock);
	say("mic: voice hw UP (WCD937x dev=%u, SWR2, ADC1->DEC1 48kHz unmuted)\n", codec_device);
	return true;
fail:
	undo();
	lck_mtx_unlock(&mic_lock);
	return false;
}

void
hakios_mic_voice_telemetry(const char *tag)
{
	uint32_t swr_st = 0xffffffffu, dp1_int = 0xffffffffu;
	uint32_t tx_ctl = 0xffffffffu, tx_cfg0 = 0xffffffffu, tx_vol = 0xffffffffu;

	if (!hakios_board_has(HAKIOS_HAS_MIC_WCD938X) || !hakios_board()->mic.wired) {
		return;
	}
	lck_mtx_lock(&mic_lock);
	if (tx_macro.base != 0) {
		tx_ctl = rd(tx_macro.base + TX1_PATH_CTL);
		tx_cfg0 = rd(tx_macro.base + TX1_PATH_CFG0);
		tx_vol = rd(tx_macro.base + TX1_VOL_CTL);
	}
	if (tx_swr.base != 0) {
		swr_st = rd(tx_swr.base + 0x00cu);
		dp1_int = rd(tx_swr.base + 0x1100u);
	}
	lck_mtx_unlock(&mic_lock);
	say("mic: telem[%s] dev=%u SWR2_ST=0x%x DP1_INT=0x%x TX1_CTL=0x%x TX1_CFG0=0x%x TX1_VOL=0x%x\n",
	    tag ? tag : "?", codec_device, swr_st, dp1_int, tx_ctl, tx_cfg0, tx_vol);
}

void
hakios_mic_dsp_down(void)
{
	stopping = true;
	if (running) {
		lck_mtx_lock(&mic_lock);
		undo();
		lck_mtx_unlock(&mic_lock);
	}
}
