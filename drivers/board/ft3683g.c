/*
 * FocalTech FT3683G touch screen on SPI (POCO X6 5G / garnet, SM7435-AB), feeding /dev/hakios-touch.
 * Ported from hakios-xnu-kernel-garnet (iOS 16.5) drivers/input/hakios.focaltech.c to the common
 * board/SoC table interface.
 *
 * Activated with boot-arg touchscreen=1 (or garnet_touch=1) on a board listing "touch-ft3683g".
 * Hardware wiring comes from touch { } in board.dts:
 *   - QUP1 SE3 SPI (0x00a8c000), pins 10/11/12/13 (MISO, MOSI, CLK, CS), INT 98, RESET 96
 *   - Analog supply (3.224 V): touch.analog_supply ("ldoe9") via RPMh VRM
 *   - I/O supply (1.8 V): PM6150L GPIO3 (SPMI peripheral 0x4c2) via SPMI arbiter
 *
 * Tries GENI SPI first; falls back to GPIO bitbang SPI if the serial engine has no SPI firmware or
 * fails to probe, then uploads the FT3683G PRAM firmware (ft3683g_fw.h) and polls for PV2 (8-byte)
 * or standard (6-byte) touch reports.
 */
#include <kern/clock.h>
#include <kern/locks.h>
#include <kern/sched_prim.h>
#include <kern/thread.h>
#include <libkern/libkern.h>
#include <mach/mach_types.h>
#include <pexpert/pexpert.h>
#include <sys/board/input.h>
#include <sys/systm.h>
#include <vm/pmap.h>
#include <vm/vm_kern.h>
#include <vm/vm_kern_xnu.h>

extern lck_mtx_t hakios_smmu_lock;
extern vm_offset_t ml_io_map_wcomb(vm_offset_t phys_addr, vm_size_t size);
#include "cache.h"

static vm_offset_t tlmm, gcc, se, rsc, cmd_db;
static bool leaving, busy, in_transfer;
static bool goodix_mode;

#define HAKIOS_MMIO_SYNC
#include "kernel.h"
#include "board.h"
#include "perf_trace.h"
#include "mmio.h"
#include "time.h"

static void
ft_wait_us(uint32_t us)
{
	if (__atomic_load_n(&leaving, __ATOMIC_SEQ_CST)) {
		spin_us(us);
	} else {
		sleep_us(us);
	}
}
#define sleep_us ft_wait_us

#include "log.h"
#define printf hakios_say

static char sleep_event;
static void
ft_sleep_ms(uint32_t ms)
{
	if (__atomic_load_n(&leaving, __ATOMIC_SEQ_CST)) {
		spin_us(ms * 1000);
		return;
	}
	assert_wait_timeout((event_t)&sleep_event, THREAD_UNINT, ms, NSEC_PER_MSEC);
	thread_block(THREAD_CONTINUE_NULL);
}

/* ---- pins (TLMM) ------------------------------------------------------------------------------- */

#define TLMM_PHYS               (hakios_board()->pins.tlmm)
#define HAKIOS_TLMM             tlmm
#include "tlmm.h"

#define WIRED                   (&hakios_board()->touch)
#define PIN_MISO                ((unsigned)WIRED->data_in)
#define PIN_MOSI                ((unsigned)WIRED->data_out)
#define PIN_CLK                 ((unsigned)WIRED->clock)
#define PIN_CS                  ((unsigned)WIRED->chip_select)
#define PIN_INT                 ((unsigned)WIRED->interrupt)
#define PIN_RESET               ((unsigned)WIRED->reset)
#define PIN_FUNCTION_SPI        1

/* ---- SPMI (PM6150L GPIO3 1.8 V touch_vddio) ---------------------------------------------------- */

#include "spmi.h"
#define PM6150L_GPIO3_PPID      0x4c2

static vm_offset_t vddio_reader;        /* the observer channel of PM6150L GPIO3: its status read again by the health log */

/* ---- Goodix VDDIO host-testable ----
 * PMIC GPIO output status is not a voltage measurement. Linux's SPMI GPIO
 * driver samples RT_STS only for input-enabled pins; output-only pins use
 * their configured level. Verify the actual GPIO control registers instead.
 * Preserve the board's existing VIN selection, and select the register
 * layout using the peripheral subtype rather than mixing LV/MV and legacy.
 */
static bool
goodix_vddio_configured(const uint8_t cfg[7], bool lv_mv)
{
	if (!(cfg[6] & 0x80) || (cfg[5] & 0x30) || !(cfg[5] & 0x03))
		return false;
	return lv_mv ? (cfg[0] & 0x03) == 1 && (cfg[4] & 0x8f) == 0x80 :
	       (cfg[0] & 0x7f) == 0x11;
}

static bool
goodix_enable_vddio(vm_offset_t wch, vm_offset_t rch)
{
	uint8_t id[2] = { 0 }, before[7] = { 0 }, after[7] = { 0 }, status = 0;
	const char *err;
	bool lv_mv;
	unsigned failed_reg = 0;

	hakios_spmi_lock();
	err = hakios_spmi_read(rch, 0x04, id, 2);
	if (!err)
		err = hakios_spmi_read(rch, 0x40, before, 7);
	hakios_spmi_unlock();
	if (err) {
		printf("garnet-goodix: VDDIO GPIO identification/config read failed: %s\n", err);
		return false;
	}
	if (id[0] != 0x10) {
		printf("garnet-goodix: VDDIO unexpected peripheral type %#x subtype %#x\n", id[0], id[1]);
		return false;
	}
	switch (id[1]) {
	case 0x10: case 0x11: case 0x12: case 0x13: case 0x14: case 0x15:
		lv_mv = true;
		break;
	case 0x01: case 0x05: case 0x09: case 0x0d:
		lv_mv = false;
		break;
	default:
		printf("garnet-goodix: VDDIO unsupported GPIO subtype %#x\n", id[1]);
		return false;
	}
	printf("garnet-goodix: VDDIO before: type=%#x subtype=%#x mode=%#x vin=%#x pull=%#x in=%#x src=%#x drive=%#x en=%#x\n",
	    id[0], id[1], before[0], before[1], before[2], before[3], before[4], before[5], before[6]);

	/* Do not disturb an already configured, high push-pull output. */
	if (!goodix_vddio_configured(before, lv_mv)) {
		const uint8_t regs[] = { 0x42, 0x45, 0x44, 0x40, 0x46 };
		const uint8_t vals[] = { 0x05, 0x03, 0x80, lv_mv ? 0x01 : 0x11, 0x80 };
		hakios_spmi_lock();
		for (unsigned i = 0; i < sizeof(regs); i++) {
			if (!lv_mv && regs[i] == 0x44)
				continue; /* legacy uses MODE_CTL, not LV/MV OUT_SOURCE */
			err = hakios_spmi_write(wch, regs[i], vals[i]);
			if (err) {
				failed_reg = regs[i];
				break;
			}
		}
		hakios_spmi_unlock();
		if (err) {
			printf("garnet-goodix: VDDIO write reg %#x failed: %s\n", failed_reg, err);
			return false;
		}
	}
	ft_sleep_ms(10);
	hakios_spmi_lock();
	err = hakios_spmi_read(rch, 0x40, after, 7);
	const char *status_err = hakios_spmi_read(rch, 0x10, &status, 1);
	hakios_spmi_unlock();
	if (err) {
		printf("garnet-goodix: VDDIO control readback failed: %s\n", err);
		return false;
	}
	const bool configured = goodix_vddio_configured(after, lv_mv) &&
	    after[1] == before[1];
	printf("garnet-goodix: VDDIO after: mode=%#x vin=%#x pull=%#x in=%#x src=%#x drive=%#x en=%#x RT_STS=%#x%s, configured=%s\n",
	    after[0], after[1], after[2], after[3], after[4], after[5], after[6],
	    status, status_err ? " (read failed)" : "", configured ? "HIGH" : "INVALID");
	/* A configured high output is not proof of the physical 1.8 V rail;
	 * the subsequent checksummed SPI version probe must confirm communication. */
	return configured;
}
/* ---- end of Goodix VDDIO host-testable ---- */

static bool
enable_touch_vddio(void)
{
	struct hakios_spmi arb = { 0 };
	uint32_t channels;
	int found = -1;

	if (!hakios_spmi_map(&arb)) {
		printf("ft3683g: failed to map SPMI arbiter\n");
		return false;
	}
	channels = arb.channels;
	for (uint32_t n = 0; n < channels; n++) {
		uint32_t map = hakios_spmi_channel_map(&arb, n);

		if (map == 0 || SPMI_ID_OF(map) != PM6150L_GPIO3_PPID) {
			continue;
		}
		if (found < 0 || hakios_spmi_channel_owner(&arb, n) == arb.system) {
			found = (int)n;
		}
	}
	if (found < 0) {
		printf("ft3683g: PM6150L GPIO3 (0x%x) not found in SPMI arbiter\n", PM6150L_GPIO3_PPID);
		return false;
	}

	vm_offset_t wch = hakios_spmi_map_write(&arb, (uint32_t)found);
	vm_offset_t rch = hakios_spmi_observer(&arb, (uint32_t)found);
	if (!wch || !rch) {
		printf("ft3683g: failed to map SPMI channel %d\n", found);
		return false;
	}
	vddio_reader = rch;

	if (goodix_mode)
		return goodix_enable_vddio(wch, rch);

	hakios_spmi_lock();
	(void)hakios_spmi_write(wch, 0x40, 0x11); /* MODE: digital output, out_val=1 */
	(void)hakios_spmi_write(wch, 0x41, 0x00); /* DIG_VIN: VIN0 (1.8 V) */
	(void)hakios_spmi_write(wch, 0x42, 0x05); /* PULL: no pull */
	(void)hakios_spmi_write(wch, 0x44, 0x80); /* OUT_SRC: constant HIGH */
	(void)hakios_spmi_write(wch, 0x45, 0x03); /* DIG_OUT_CTL: push-pull, high drive */
	(void)hakios_spmi_write(wch, 0x46, 0x80); /* EN_CTL: enable */
	hakios_spmi_unlock();

	ft_sleep_ms(10);

	uint8_t status = 0;
	hakios_spmi_lock();
	const char *err = hakios_spmi_read(rch, 0x10, &status, 1);
	hakios_spmi_unlock();
	if (err) {
		printf("ft3683g: PM6150L GPIO3 status read failed: %s\n", err);
		return false;
	}
	printf("ft3683g: PM6150L GPIO3 (touch_vddio 1.8V) = %s (%#x)\n",
	    (status & 0x01) ? "HIGH" : "LOW", status);
	return (status & 0x01) != 0;
}

/* ---- RPMh (analog supply, e.g. ldoe9 3.224 V) -------------------------------------------------- */

#define CMD_DB_PHYS             (hakios_board()->rpmh.cmd_db)
#define CMD_DB_SIZE             (hakios_board()->rpmh.cmd_db_size)
#define RSC_PHYS                (hakios_board()->rpmh.rsc)
#define RSC_SIZE                0x10000UL
#define TCS(reg)                (rsc + hakios_board()->rpmh.tcs_offset + (reg))
#include "rpmh.h"
#include "cmd_db.h"

#define VRM_VOLTAGE             0
#define VRM_ENABLE              4
#define VRM_MODE                8
#define VRM_MODE_LDO_HPM        7

static uint32_t analog_supply;
static bool analog_voted;

static bool
supplies_on(void)
{
	if (!enable_touch_vddio() && goodix_mode) {
		return false;
	}

	const char *aname = WIRED->analog_supply;
	if (!aname || !aname[0]) {
		return true;
	}
	const struct cmd_db_header *db = (const struct cmd_db_header *)cmd_db;
	if (!db || !hakios_cmd_db_valid(db)) {
		printf("ft3683g: invalid command database\n");
		return false;
	}
	uint32_t base = hakios_cmd_db_address(db, CMD_DB_SIZE, aname);
	if (base == 0 || ((base >> 16) & 0xf) != 4) {
		printf("ft3683g: RPMh: regulator \"%s\" not found (addr %#x)\n", aname, base);
		return false;
	}
	uint32_t address[3] = { base + VRM_VOLTAGE, base + VRM_ENABLE, base + VRM_MODE };
	uint32_t data[3] = { 3224, 1, VRM_MODE_LDO_HPM };
	hakios_rpmh_lock();
	const char *problem = hakios_rpmh_send_rsc(rsc, hakios_board()->rpmh.tcs_offset, address, data, 3);
	hakios_rpmh_unlock();
	if (problem) {
		printf("ft3683g: RPMh %s failed: %s\n", aname, problem);
		return false;
	}
	analog_supply = base;
	analog_voted = true;
	printf("ft3683g: %s supply on (3.224 V)\n", aname);
	return true;
}

static void
supplies_off(void)
{
	if (!analog_voted || !analog_supply) {
		return;
	}
	uint32_t addr = analog_supply + VRM_ENABLE;
	uint32_t data = 0;
	if (!__atomic_load_n(&leaving, __ATOMIC_SEQ_CST)) {
		hakios_rpmh_lock();
	}
	(void)hakios_rpmh_send_rsc(rsc, hakios_board()->rpmh.tcs_offset, &addr, &data, 1);
	if (!__atomic_load_n(&leaving, __ATOMIC_SEQ_CST)) {
		hakios_rpmh_unlock();
	}
	analog_voted = false;
}

/* ---- clocks (GCC) & GENI SPI ------------------------------------------------------------------- */

#define GCC_PHYS                (hakios_board()->clocks.gcc)
#define GCC_SIZE                0x100000UL
#define GCC_M_AHB_CBCR          (gcc + WIRED->m_ahb_clock)
#define GCC_S_AHB_CBCR          (gcc + WIRED->s_ahb_clock)
#define GCC_SE_CBCR             (gcc + WIRED->se_clock)
#define GCC_SE_CMD_RCGR         (gcc + WIRED->se_clock + 8)
#define GCC_SE_CFG_RCGR         (gcc + WIRED->se_clock + 12)
#define GCC_VOTE                (gcc + WIRED->vote_register)
#define CLOCK_OFF               (1u << 31)
#define XO_HZ                   19200000

static uint32_t se_source_hz, se_clock_select;
static bool using_geni, using_gpi;

static bool
ft_ahb_clock_ready(uint32_t status)
{
	return !(status & CLOCK_OFF) || (status & (1u << 1));
}

static bool
clocks_on(void)
{
	if (!gcc) {
		return false;
	}
	if (WIRED->vote_register != 0) {
		const uint32_t wrapper_votes = (1u << WIRED->vote[0]) | (1u << WIRED->vote[1]) |
		    (1u << WIRED->vote[2]) | (1u << WIRED->vote[3]);
		const uint32_t se_vote = (1u << WIRED->vote[4]);
		const uint32_t all_votes = wrapper_votes | se_vote;

		wr(GCC_VOTE, rd(GCC_VOTE) | wrapper_votes);
		if (rd(GCC_SE_CBCR) & CLOCK_OFF) {
			wr(GCC_SE_CFG_RCGR, rd(GCC_SE_CFG_RCGR) & ~0x371fu);
			wr(GCC_SE_CMD_RCGR, rd(GCC_SE_CMD_RCGR) | 1);
			for (int i = 0; i < 500 && (rd(GCC_SE_CMD_RCGR) & 1); i++) {
				sleep_us(10);
			}
			se_source_hz = XO_HZ;
			se_clock_select = 0;
		} else {
			uint32_t cfg = rd(GCC_SE_CFG_RCGR);
			uint32_t src = (cfg >> 8) & 7;
			se_clock_select = 0;
			se_source_hz = (src == 0) ? XO_HZ : 100000000;
		}
		wr(GCC_VOTE, rd(GCC_VOTE) | se_vote);
		if ((rd(GCC_VOTE) & all_votes) != all_votes) {
			printf("ft3683g: GCC vote register %#x did not accept %#x (got %#x)\n",
			    (unsigned)WIRED->vote_register, all_votes, rd(GCC_VOTE));
			return false;
		}
		for (int i = 0; i < 1000; i++) {
			if (ft_ahb_clock_ready(rd(GCC_M_AHB_CBCR)) &&
			    ft_ahb_clock_ready(rd(GCC_S_AHB_CBCR)) &&
			    !(rd(GCC_SE_CBCR) & CLOCK_OFF)) {
				printf("ft3683g: GENI clocks ready: vote=%#x AHB %#x %#x SE %#x src=%uHz\n",
				    rd(GCC_VOTE), rd(GCC_M_AHB_CBCR), rd(GCC_S_AHB_CBCR),
				    rd(GCC_SE_CBCR), se_source_hz);
				return true;
			}
			sleep_us(10);
		}
		return false;
	}
	wr(GCC_M_AHB_CBCR, rd(GCC_M_AHB_CBCR) | 1);
	wr(GCC_S_AHB_CBCR, rd(GCC_S_AHB_CBCR) | 1);

	if (rd(GCC_SE_CBCR) & CLOCK_OFF) {
		wr(GCC_SE_CFG_RCGR, rd(GCC_SE_CFG_RCGR) & ~0x371fu);
		wr(GCC_SE_CMD_RCGR, rd(GCC_SE_CMD_RCGR) | 1);
		for (int i = 0; i < 500 && (rd(GCC_SE_CMD_RCGR) & 1); i++) {
			sleep_us(10);
		}
		wr(GCC_SE_CBCR, rd(GCC_SE_CBCR) | 1);
		for (int i = 0; i < 1000 && (rd(GCC_SE_CBCR) & CLOCK_OFF); i++) {
			sleep_us(10);
		}
		se_source_hz = XO_HZ;
		se_clock_select = 0;
	} else {
		uint32_t cfg = rd(GCC_SE_CFG_RCGR);
		uint32_t src = (cfg >> 8) & 7;
		se_clock_select = src;
		se_source_hz = (src == 0) ? XO_HZ : 100000000;
	}
	return !(rd(GCC_SE_CBCR) & CLOCK_OFF);
}

#define SE_SIZE                 0x4000UL
#define GENI_SPI_NAME           "ft3683g"
#include "geni_spi.h"
#include "smmu.h"

/* ---- QUP1 SE3 GPI DMA (Garnet live DT: qcom,gpi-dma@a00000, GPII 0, SE 3, streams 0x416/0x403) -- */

#define FT_GPI_PHYS             0x00a00000UL
#define FT_GPI_SIZE             0x00060000UL
#define FT_GPI_EE_OFFSET        0x00010000UL
#define FT_GPI_MAX_GPII         12u
#define FT_GPI_SE_ID            3u
#define FT_GPI_REG(off)         (ft_gpi + (off) - FT_GPI_EE_OFFSET)
#define FT_GPI_CH_CNTXT(n, k)   FT_GPI_REG(0x20000UL + 0x4000UL * (n) + 0x80UL * (k))
#define FT_GPI_CH_QOS(n, k)     FT_GPI_REG(0x2005cUL + 0x4000UL * (n) + 0x80UL * (k))
#define FT_GPI_CH_SCRATCH(n, k, i) FT_GPI_REG(0x20060UL + 0x4000UL * (n) + 0x80UL * (k) + 4UL * (i))
#define FT_GPI_EV_CNTXT(n)      FT_GPI_REG(0x21000UL + 0x4000UL * (n))
#define FT_GPI_CH_DB(n, k)      FT_GPI_REG(0x22000UL + 0x4000UL * (n) + 8UL * (k))
#define FT_GPI_EV_DB(n)         FT_GPI_REG(0x22100UL + 0x4000UL * (n))
#define FT_GPI_CH_CMD(n)        FT_GPI_REG(0x23008UL + 0x4000UL * (n))
#define FT_GPI_EV_CMD(n)        FT_GPI_REG(0x23010UL + 0x4000UL * (n))
#define FT_GPI_TYPE_IRQ_MSK(n)  FT_GPI_REG(0x23088UL + 0x4000UL * (n))
#define FT_GPI_GLOB_IRQ_STTS(n) FT_GPI_REG(0x23100UL + 0x4000UL * (n))
#define FT_GPI_GPII_IRQ_STTS(n) FT_GPI_REG(0x23118UL + 0x4000UL * (n))
#define FT_GPI_INTSET(n)        FT_GPI_REG(0x23180UL + 0x4000UL * (n))
#define FT_GPI_ERROR_LOG(n)     FT_GPI_REG(0x23200UL + 0x4000UL * (n))

#define FT_CNTXT_CONFIG         0x00
#define FT_CNTXT_LENGTH         0x04
#define FT_CNTXT_BASE_LSB       0x08
#define FT_CNTXT_BASE_MSB       0x0c
#define FT_CNTXT_RP_LSB         0x10
#define FT_CNTXT_INT_MOD        0x20
#define FT_CNTXT_MSI_LSB        0x28
#define FT_CNTXT_MSI_MSB        0x2c
#define FT_CNTXT_RP_UPDATE_LSB  0x30
#define FT_CNTXT_RP_UPDATE_MSB  0x34
#define FT_CNTXT_STATE(v)       (((v) >> 20) & 0xfu)

#define FT_GPI_CMD_ALLOCATE     0u
#define FT_GPI_CMD_START        1u
#define FT_GPI_CMD_STOP         2u
#define FT_GPI_CMD_RESET        9u
#define FT_GPI_CMD_DE_ALLOC     10u
#define FT_CH_ALLOCATED         1u
#define FT_CH_STARTED           2u
#define FT_CH_STOPPED           3u

/* Two 4 KiB pages mapped at SMMU_IOVA (qcom,iommu-dma-addr-pool = <0x100000 0x100000>):
 *   page 0 (+0x0000): event ring (256 x 16 B = 0x1000, matching ev-factor=2)
 *   page 1 (+0x1000): TX ring (0x400), RX ring (0x400), TX buf (0x400), RX buf (0x400) */
#define FT_GPI_EV_LEN           0x1000u
#define FT_GPI_RING_LEN         0x0400u
#define FT_GPI_TX_RING_OFF      0x0000u
#define FT_GPI_RX_RING_OFF      0x0400u
#define FT_GPI_TX_BUF_OFF       0x0800u
#define FT_GPI_RX_BUF_OFF       0x0c00u
#define FT_GPI_BUF_MAX          0x0400u
#define FT_GPI_IOVA             0x00100000UL
#define FT_GPI_DATA_IOVA        (FT_GPI_IOVA + 0x1000UL)

#define FT_TRE_DMA              0x10u
#define FT_TRE_GO               0x20u
#define FT_TRE_CONFIG0          0x22u
#define FT_TRE_CHAIN            (1u << 0)
#define FT_TRE_IEOT             (1u << 9)
#define FT_TRE_LINK             (1u << 11)
#define FT_SPI_GO_DUPLEX        3u
#define FT_EV_XFER_COMPLETE     0x22u
#define FT_SMMU_PTE_RW          (3ull | (1ull << 6) | (2ull << 8) | (1ull << 10) | (1ull << 11))

static const uint32_t ft_smmu_streams[2] = { 0x416u, 0x403u }; /* GSI, QUP1 wrapper */
static vm_offset_t ft_gpi, ft_smmu_g0, ft_smmu_g1, ft_smmu_cb;
static vm_offset_t ft_gpi_pages, ft_smmu_tables;
static uint64_t ft_gpi_pa0, ft_gpi_pa1;
static volatile uint8_t *ft_ev_mem, *ft_data_mem;
static uint32_t ft_gpii, ft_ev_rp, ft_ev_wp, ft_tx_wp, ft_rx_wp;
static uint32_t ft_smmu_bank = ~0u, ft_smmu_groups[2] = { ~0u, ~0u };
static bool ft_gpi_ready, ft_smmu_attached, ft_gpi_logged_ok;
static uint32_t ft_gpi_spi_hz = 6000000u;

static void
ft_gpi_report(const char *what)
{
	if (!ft_gpi) {
		return;
	}
	printf("ft3683g: GPI %s: gpii=%u ev=%u ch=%u/%u err=%#x irq=%#x/%#x\n",
	    what, ft_gpii,
	    FT_CNTXT_STATE(rd(FT_GPI_EV_CNTXT(ft_gpii))),
	    FT_CNTXT_STATE(rd(FT_GPI_CH_CNTXT(ft_gpii, 0))),
	    FT_CNTXT_STATE(rd(FT_GPI_CH_CNTXT(ft_gpii, 1))),
	    rd(FT_GPI_ERROR_LOG(ft_gpii)),
	    rd(FT_GPI_GLOB_IRQ_STTS(ft_gpii)),
	    rd(FT_GPI_GPII_IRQ_STTS(ft_gpii)));
}

static bool
ft_gpi_cmd(vm_offset_t cmd, uint32_t opcode, uint32_t chid, vm_offset_t ctx, uint32_t state, const char *what)
{
	wr(cmd, (opcode << 24) | chid);
	for (int i = 0; i < 2500; i++) {
		if (FT_CNTXT_STATE(rd(ctx)) == state) {
			return true;
		}
		sleep_us(100);
	}
	ft_gpi_report(what);
	return false;
}

static void
ft_gpi_tre(uint32_t ring_off, uint32_t *wp, uint32_t d0, uint32_t d1, uint32_t d2, uint32_t d3)
{
	volatile uint32_t *tre = (volatile uint32_t *)(ft_data_mem + ring_off + *wp);
	tre[0] = d0;
	tre[1] = d1;
	tre[2] = d2;
	tre[3] = d3;
	*wp = (*wp + 16u) % FT_GPI_RING_LEN;
}

static uint32_t
ft_smmu_pick_group(vm_offset_t smmu, uint32_t groups, uint32_t stream, uint32_t skip)
{
	for (uint32_t n = 0; n < groups && SMMU_SMR(n) < 0xc00; n++) {
		uint32_t smr = rd(smmu + SMMU_SMR(n));
		if ((smr >> 31) && ((smr ^ stream) & ~(smr >> 16) & 0x7fffu) == 0) {
			return n;
		}
	}
	for (uint32_t n = groups; n-- > 6;) {
		if (n != skip && SMMU_SMR(n) < 0xc00 &&
		    rd(smmu + SMMU_SMR(n)) == 0 && ((rd(smmu + SMMU_S2CR(n)) >> 16) & 3u) == 2u) {
			return n;
		}
	}
	return groups;
}

static void
ft_smmu_fault_report(const char *when)
{
	if (!ft_smmu_cb) {
		return;
	}
	uint32_t fsr = rd(ft_smmu_cb + SMMU_CB_FSR);
	if (fsr & SMMU_FSR_ALL) {
		printf("ft3683g: SMMU fault (%s): bank=%u FSR=%#x FAR=%#x%08x FSYNR0=%#x SGFSR=%#x\n",
		    when, ft_smmu_bank, fsr,
		    rd(ft_smmu_cb + SMMU_CB_FAR + 4), rd(ft_smmu_cb + SMMU_CB_FAR),
		    rd(ft_smmu_cb + SMMU_CB_FSYNR0), ft_smmu_g0 ? rd(ft_smmu_g0 + SMMU_SGFSR) : 0u);
	}
}

static void
ft_smmu_detach(void)
{
	if (!ft_smmu_attached || !ft_smmu_g0 || !ft_smmu_cb) {
		return;
	}
	if (!__atomic_load_n(&leaving, __ATOMIC_SEQ_CST)) {
		lck_mtx_lock(&hakios_smmu_lock);
	}
	for (uint32_t i = 0; i < 2; i++) {
		if (ft_smmu_groups[i] != ~0u) {
			wr(ft_smmu_g0 + SMMU_SMR(ft_smmu_groups[i]), 0);
			wr(ft_smmu_g0 + SMMU_S2CR(ft_smmu_groups[i]), 2u << 16);
		}
	}
	wr(ft_smmu_cb + SMMU_CB_SCTLR, 0);
	wr(ft_smmu_cb + SMMU_CB_TLBIASID, ft_smmu_bank);
	wr(ft_smmu_cb + SMMU_CB_TLBSYNC, 1);
	for (int i = 0; i < 1000 && (rd(ft_smmu_cb + SMMU_CB_TLBSTATUS) & 1); i++) {
		sleep_us(10);
	}
	ft_smmu_attached = false;
	if (!__atomic_load_n(&leaving, __ATOMIC_SEQ_CST)) {
		lck_mtx_unlock(&hakios_smmu_lock);
	}
}

static bool
ft_smmu_attach(uint64_t pa0, uint64_t pa1)
{
	const uint32_t smmu_phys = hakios_board()->smmu.apps;
	if (!smmu_phys) {
		printf("ft3683g: no apps-smmu in SoC table\n");
		return false;
	}
	if (ft_smmu_attached) {
		return true;
	}
	lck_mtx_lock(&hakios_smmu_lock);
	if (!ft_smmu_g0) {
		ft_smmu_g0 = ml_io_map(smmu_phys, 0x1000);
	}
	if (!ft_smmu_g0) {
		lck_mtx_unlock(&hakios_smmu_lock);
		return false;
	}
	uint32_t scr0 = rd(ft_smmu_g0 + SMMU_SCR0);
	uint32_t idr0 = rd(ft_smmu_g0 + SMMU_IDR0);
	uint32_t idr1 = rd(ft_smmu_g0 + SMMU_IDR1);
	if (scr0 & (1u << 3)) {
		printf("ft3683g: apps-smmu uses 16-bit stream IDs\n");
		lck_mtx_unlock(&hakios_smmu_lock);
		return false;
	}
	uint32_t pg_size = (idr1 >> 31) ? 0x10000u : 0x1000u;
	uint32_t pages = 2u << ((idr1 >> 28) & 7u);
	uint32_t groups = idr0 & 0xffu;
	uint32_t banks = idr1 & 0xffu;
	if (!ft_smmu_g1) {
		ft_smmu_g1 = ml_io_map(smmu_phys + (uint64_t)pg_size, 0x1000);
	}
	uint32_t g0 = ft_smmu_pick_group(ft_smmu_g0, groups, ft_smmu_streams[0], groups);
	uint32_t g1 = ft_smmu_pick_group(ft_smmu_g0, groups, ft_smmu_streams[1], g0);
	if (g0 == groups || g1 == groups || !ft_smmu_g1) {
		printf("ft3683g: SMMU: no free match group (groups=%u)\n", groups);
		lck_mtx_unlock(&hakios_smmu_lock);
		return false;
	}
	bool used[256] = { false };
	for (uint32_t n = 0; n < groups && SMMU_SMR(n) < 0xc00; n++) {
		if (n == g0 || n == g1) {
			continue;
		}
		uint32_t smr = rd(ft_smmu_g0 + SMMU_SMR(n));
		uint32_t s2cr = rd(ft_smmu_g0 + SMMU_S2CR(n));
		if ((smr >> 31) && ((s2cr >> 16) & 3u) == 0u) {
			used[s2cr & 0xffu] = true;
		}
	}
	uint32_t bank = banks;
	for (uint32_t b = banks; b-- > 0;) {
		if (used[b]) {
			continue;
		}
		vm_offset_t cb = ml_io_map(smmu_phys + (uint64_t)(pages + b) * pg_size, 0x1000);
		if (cb && !(rd(cb + SMMU_CB_SCTLR) & 1u)) {
			bank = b;
			ft_smmu_cb = cb;
			break;
		}
	}
	if (bank == banks) {
		printf("ft3683g: SMMU: no free context bank (banks=%u)\n", banks);
		lck_mtx_unlock(&hakios_smmu_lock);
		return false;
	}
	if (!ft_smmu_tables &&
	    kmem_alloc(kernel_map, &ft_smmu_tables, 3 * 4096, KMA_KOBJECT | KMA_ZERO | KMA_DATA, VM_KERN_MEMORY_IOKIT) != KERN_SUCCESS) {
		ft_smmu_tables = 0;
		lck_mtx_unlock(&hakios_smmu_lock);
		return false;
	}
	uint64_t *l1 = (uint64_t *)ft_smmu_tables;
	uint64_t *l2 = (uint64_t *)(ft_smmu_tables + 4096);
	uint64_t *l3 = (uint64_t *)(ft_smmu_tables + 8192);
	l1[(FT_GPI_IOVA >> 30) & 0x1ffu] = kvtophys((vm_offset_t)l2) | 3ull;
	l2[(FT_GPI_IOVA >> 21) & 0x1ffu] = kvtophys((vm_offset_t)l3) | 3ull;
	l3[(FT_GPI_IOVA >> 12) & 0x1ffu] = pa0 | FT_SMMU_PTE_RW;
	l3[(FT_GPI_DATA_IOVA >> 12) & 0x1ffu] = pa1 | FT_SMMU_PTE_RW;
	hakios_cache_flush(ft_smmu_tables, ft_smmu_tables + 3 * 4096);

	uint64_t ttbr0 = kvtophys(ft_smmu_tables) | ((uint64_t)bank << 48);
	wr(ft_smmu_cb + SMMU_CB_SCTLR, 0);
	wr(ft_smmu_g1 + SMMU_CBA2R(bank), SMMU_CBA2R_64_BIT);
	wr(ft_smmu_g1 + SMMU_CBAR(bank), SMMU_CBAR_STAGE_1);
	wr(ft_smmu_cb + SMMU_CB_TCR2, SMMU_TCR2);
	wr(ft_smmu_cb + SMMU_CB_TCR, SMMU_TCR_39_BITS);
	wr(ft_smmu_cb + SMMU_CB_TTBR0, (uint32_t)ttbr0);
	wr(ft_smmu_cb + SMMU_CB_TTBR0 + 4, (uint32_t)(ttbr0 >> 32));
	wr(ft_smmu_cb + SMMU_CB_TTBR1, 0);
	wr(ft_smmu_cb + SMMU_CB_TTBR1 + 4, 0);
	wr(ft_smmu_cb + SMMU_CB_MAIR0, SMMU_MAIR0);
	wr(ft_smmu_cb + SMMU_CB_MAIR1, 0);
	wr(ft_smmu_cb + SMMU_CB_FSR, SMMU_FSR_ALL);
	wr(ft_smmu_cb + SMMU_CB_TLBIASID, bank);
	wr(ft_smmu_cb + SMMU_CB_TLBSYNC, 1);
	for (int i = 0; i < 1000 && (rd(ft_smmu_cb + SMMU_CB_TLBSTATUS) & 1); i++) {
		sleep_us(10);
	}
	wr(ft_smmu_cb + SMMU_CB_SCTLR, (1u << 0) | (1u << 1) | (1u << 2) | (1u << 5) | (1u << 6));
	__asm__ volatile ("dsb sy" ::: "memory");

	ft_smmu_bank = bank;
	ft_smmu_groups[0] = g0;
	ft_smmu_groups[1] = g1;
	bool ok = true;
	for (uint32_t i = 0; i < 2; i++) {
		uint32_t want_smr = (1u << 31) | ft_smmu_streams[i];
		wr(ft_smmu_g0 + SMMU_S2CR(ft_smmu_groups[i]), bank);
		wr(ft_smmu_g0 + SMMU_SMR(ft_smmu_groups[i]), want_smr);
		__asm__ volatile ("dsb sy" ::: "memory");
		uint32_t got_s2cr = rd(ft_smmu_g0 + SMMU_S2CR(ft_smmu_groups[i]));
		uint32_t got_smr = rd(ft_smmu_g0 + SMMU_SMR(ft_smmu_groups[i]));
		if (got_smr != want_smr || ((got_s2cr >> 16) & 3u) != 0u || (got_s2cr & 0xffu) != bank) {
			printf("ft3683g: SMMU refused stream %#x in group %u (SMR=%#x S2CR=%#x)\n",
			    ft_smmu_streams[i], ft_smmu_groups[i], got_smr, got_s2cr);
			ok = false;
			break;
		}
	}
	ft_smmu_attached = ok;
	if (ok) {
		printf("ft3683g: SMMU attached streams %#x/%#x groups=%u/%u bank=%u IOVA=%#lx\n",
		    ft_smmu_streams[0], ft_smmu_streams[1], g0, g1, bank, (unsigned long)FT_GPI_IOVA);
	}
	lck_mtx_unlock(&hakios_smmu_lock);
	return ok;
}

static void
ft_gpi_teardown(void)
{
	if (ft_gpi && ft_gpi_ready) {
		for (uint32_t k = 0; k < 2; k++) {
			uint32_t st = FT_CNTXT_STATE(rd(FT_GPI_CH_CNTXT(ft_gpii, k)));
			if (st == FT_CH_STARTED) {
				(void)ft_gpi_cmd(FT_GPI_CH_CMD(ft_gpii), FT_GPI_CMD_STOP, k, FT_GPI_CH_CNTXT(ft_gpii, k), FT_CH_STOPPED, "stop");
			}
			if (st != 0) {
				(void)ft_gpi_cmd(FT_GPI_CH_CMD(ft_gpii), FT_GPI_CMD_RESET, k, FT_GPI_CH_CNTXT(ft_gpii, k), FT_CH_ALLOCATED, "reset");
				(void)ft_gpi_cmd(FT_GPI_CH_CMD(ft_gpii), FT_GPI_CMD_DE_ALLOC, k, FT_GPI_CH_CNTXT(ft_gpii, k), 0, "de-alloc");
			}
		}
		if (FT_CNTXT_STATE(rd(FT_GPI_EV_CNTXT(ft_gpii))) != 0) {
			(void)ft_gpi_cmd(FT_GPI_EV_CMD(ft_gpii), FT_GPI_CMD_RESET, 0, FT_GPI_EV_CNTXT(ft_gpii), FT_CH_ALLOCATED, "ev-reset");
			(void)ft_gpi_cmd(FT_GPI_EV_CMD(ft_gpii), FT_GPI_CMD_DE_ALLOC, 0, FT_GPI_EV_CNTXT(ft_gpii), 0, "ev-dealloc");
		}
		ft_gpi_ready = false;
	}
	/* Return QUP1 SE3 to idle non-GPI state and release pins to safe GPIO levels so fallback works cleanly. */
	if (se) {
		wr(SE_GSI_EVENT_EN, 0u);
		wr(GENI_DMA_MODE_EN, 0u);
		wr(GENI_OUTPUT_CTRL, 0u);
		wr(GENI_FORCE_DEFAULT, 1u);
		wr(GENI_M_IRQ_CLEAR, 0xffffffffu);
		wr(GENI_S_IRQ_CLEAR, 0xffffffffu);
		wr(SE_DMA_TX_IRQ_CLR, 0xffffffffu);
		wr(SE_DMA_RX_IRQ_CLR, 0xffffffffu);
	}
	if (tlmm) {
		gpio_output(PIN_CS, true, PULL_NONE, 6);
		gpio_output(PIN_CLK, false, PULL_NONE, 6);
		gpio_output(PIN_MOSI, false, PULL_NONE, 6);
		gpio_configure(PIN_MISO, 0, PULL_NONE, 6, false);
	}
	__asm__ volatile ("dsb sy" ::: "memory");
}

static const char *
ft_gpi_setup(uint32_t hz)
{
	ft_gpi_spi_hz = hz;
	PE_parse_boot_argn("touch_gpi_gpii", &ft_gpii, sizeof(ft_gpii));
	if (ft_gpii >= FT_GPI_MAX_GPII) {
		return "invalid GPII";
	}
	if (!ft_gpi) {
		ft_gpi = ml_io_map(FT_GPI_PHYS, FT_GPI_SIZE);
		if (!ft_gpi) {
			return "failed to map gpi-dma@a00000";
		}
	}
	if (!ft_gpi_pages) {
		if (kmem_alloc(kernel_map, &ft_gpi_pages, 2 * 4096, KMA_KOBJECT | KMA_ZERO | KMA_DATA, VM_KERN_MEMORY_IOKIT) != KERN_SUCCESS) {
			ft_gpi_pages = 0;
			return "no memory for GPI rings";
		}
		hakios_cache_flush(ft_gpi_pages, ft_gpi_pages + 2 * 4096);
		ft_gpi_pa0 = kvtophys(ft_gpi_pages);
		ft_gpi_pa1 = kvtophys(ft_gpi_pages + 4096);
		ft_ev_mem = (volatile uint8_t *)ml_io_map_wcomb((vm_offset_t)ft_gpi_pa0, 4096);
		ft_data_mem = (volatile uint8_t *)ml_io_map_wcomb((vm_offset_t)ft_gpi_pa1, 4096);
		if (!ft_ev_mem || !ft_data_mem) {
			return "failed to map GPI ring pages";
		}
	}
	if (!ft_smmu_attached && !ft_smmu_attach(ft_gpi_pa0, ft_gpi_pa1)) {
		return "SMMU attach failed";
	}

	/* Reset any leftover state from an earlier boot/recovery */
	for (uint32_t k = 0; k < 2; k++) {
		uint32_t st = FT_CNTXT_STATE(rd(FT_GPI_CH_CNTXT(ft_gpii, k)));
		if (st == FT_CH_STARTED) {
			(void)ft_gpi_cmd(FT_GPI_CH_CMD(ft_gpii), FT_GPI_CMD_STOP, k, FT_GPI_CH_CNTXT(ft_gpii, k), FT_CH_STOPPED, "pre-stop");
		}
		if (st != 0) {
			(void)ft_gpi_cmd(FT_GPI_CH_CMD(ft_gpii), FT_GPI_CMD_RESET, k, FT_GPI_CH_CNTXT(ft_gpii, k), FT_CH_ALLOCATED, "pre-reset");
			(void)ft_gpi_cmd(FT_GPI_CH_CMD(ft_gpii), FT_GPI_CMD_DE_ALLOC, k, FT_GPI_CH_CNTXT(ft_gpii, k), 0, "pre-dealloc");
		}
	}
	if (FT_CNTXT_STATE(rd(FT_GPI_EV_CNTXT(ft_gpii))) != 0) {
		(void)ft_gpi_cmd(FT_GPI_EV_CMD(ft_gpii), FT_GPI_CMD_RESET, 0, FT_GPI_EV_CNTXT(ft_gpii), FT_CH_ALLOCATED, "pre-ev-reset");
		(void)ft_gpi_cmd(FT_GPI_EV_CMD(ft_gpii), FT_GPI_CMD_DE_ALLOC, 0, FT_GPI_EV_CNTXT(ft_gpii), 0, "pre-ev-dealloc");
	}

	/* Put QUP1 SE3 into GPI mode (geni_se_select_gpi_mode) */
	wr(GENI_CGC_CTRL, rd(GENI_CGC_CTRL) | 0x7fu);
	wr(SE_DMA_GENERAL_CFG, rd(SE_DMA_GENERAL_CFG) | 0xfu);
	wr(GENI_OUTPUT_CTRL, 0x7fu);
	wr(GENI_FORCE_DEFAULT, 1u);
	wr(GENI_M_IRQ_CLEAR, 0xffffffffu);
	wr(GENI_S_IRQ_CLEAR, 0xffffffffu);
	wr(SE_DMA_TX_IRQ_CLR, 0xffffffffu);
	wr(SE_DMA_RX_IRQ_CLR, 0xffffffffu);
	wr(SE_IRQ_EN, 0u);
	wr(GENI_M_IRQ_EN, rd(GENI_M_IRQ_EN) & ~(M_CMD_DONE | (1u << 26) | (1u << 27) | (1u << 30)));
	wr(GENI_DMA_MODE_EN, 1u);
	wr(SE_GSI_EVENT_EN, rd(SE_GSI_EVENT_EN) | 0xfu);
	wr(GENI_CLK_SEL, se_clock_select & 7u);

	wr(FT_GPI_TYPE_IRQ_MSK(ft_gpii), 0x4fu);
	wr(FT_GPI_INTSET(ft_gpii), 1u);
	wr(FT_GPI_ERROR_LOG(ft_gpii), 0u);

	for (uint32_t i = 0; i < FT_GPI_EV_LEN; i += 4) {
		*(volatile uint32_t *)(ft_ev_mem + i) = 0;
	}
	for (uint32_t i = 0; i < 2 * FT_GPI_RING_LEN; i += 4) {
		*(volatile uint32_t *)(ft_data_mem + i) = 0;
	}
	if (!ft_gpi_cmd(FT_GPI_EV_CMD(ft_gpii), FT_GPI_CMD_ALLOCATE, 0, FT_GPI_EV_CNTXT(ft_gpii), FT_CH_ALLOCATED, "ev-alloc")) {
		return "GSI event ring allocate failed";
	}
	wr(FT_GPI_EV_CNTXT(ft_gpii) + FT_CNTXT_CONFIG, (16u << 24) | (1u << 16) | 2u);
	wr(FT_GPI_EV_CNTXT(ft_gpii) + FT_CNTXT_LENGTH, FT_GPI_EV_LEN);
	wr(FT_GPI_EV_CNTXT(ft_gpii) + FT_CNTXT_BASE_LSB, (uint32_t)FT_GPI_IOVA);
	wr(FT_GPI_EV_CNTXT(ft_gpii) + FT_CNTXT_BASE_MSB, (uint32_t)(FT_GPI_IOVA >> 32));
	wr(FT_GPI_EV_DB(ft_gpii) + 4, (uint32_t)(FT_GPI_IOVA >> 32));
	wr(FT_GPI_EV_CNTXT(ft_gpii) + FT_CNTXT_INT_MOD, 0);
	wr(FT_GPI_EV_CNTXT(ft_gpii) + FT_CNTXT_MSI_LSB, 0);
	wr(FT_GPI_EV_CNTXT(ft_gpii) + FT_CNTXT_MSI_MSB, 0);
	wr(FT_GPI_EV_CNTXT(ft_gpii) + FT_CNTXT_RP_UPDATE_LSB, 0);
	wr(FT_GPI_EV_CNTXT(ft_gpii) + FT_CNTXT_RP_UPDATE_MSB, 0);
	ft_ev_rp = 0;
	ft_ev_wp = FT_GPI_EV_LEN - 16u;
	wr(FT_GPI_EV_DB(ft_gpii), (uint32_t)(FT_GPI_IOVA + ft_ev_wp));

	for (uint32_t k = 0; k < 2; k++) {
		uint64_t ring = FT_GPI_DATA_IOVA + (k == 0 ? FT_GPI_TX_RING_OFF : FT_GPI_RX_RING_OFF);
		if (!ft_gpi_cmd(FT_GPI_CH_CMD(ft_gpii), FT_GPI_CMD_ALLOCATE, k, FT_GPI_CH_CNTXT(ft_gpii, k), FT_CH_ALLOCATED, "ch-alloc")) {
			return "GSI channel allocate failed";
		}
		wr(FT_GPI_CH_CNTXT(ft_gpii, k) + FT_CNTXT_CONFIG, (16u << 24) | ((k == 0 ? 1u : 0u) << 3) | 2u);
		wr(FT_GPI_CH_CNTXT(ft_gpii, k) + FT_CNTXT_LENGTH, FT_GPI_RING_LEN);
		wr(FT_GPI_CH_CNTXT(ft_gpii, k) + FT_CNTXT_BASE_LSB, (uint32_t)ring);
		wr(FT_GPI_CH_CNTXT(ft_gpii, k) + FT_CNTXT_BASE_MSB, (uint32_t)(ring >> 32));
		wr(FT_GPI_CH_DB(ft_gpii, k) + 4, (uint32_t)(ring >> 32));
		wr(FT_GPI_CH_SCRATCH(ft_gpii, k, 0), ((1u - k) << 16) | (1u << 4) | FT_GPI_SE_ID);
		wr(FT_GPI_CH_SCRATCH(ft_gpii, k, 1), 0);
		wr(FT_GPI_CH_SCRATCH(ft_gpii, k, 2), 0);
		wr(FT_GPI_CH_SCRATCH(ft_gpii, k, 3), 0);
		wr(FT_GPI_CH_QOS(ft_gpii, k), 1u);
	}
	ft_tx_wp = ft_rx_wp = 0;
	for (uint32_t k = 0; k < 2; k++) {
		if (!ft_gpi_cmd(FT_GPI_CH_CMD(ft_gpii), FT_GPI_CMD_START, k, FT_GPI_CH_CNTXT(ft_gpii, k), FT_CH_STARTED, "ch-start")) {
			return "GSI channel start failed";
		}
	}
	ft_gpi_ready = true;
	ft_gpi_report("started");
	return NULL;
}

static bool
ft_gpi_transfer(const uint8_t *tx, uint8_t *rx, uint32_t length)
{
	static unsigned gpi_complaints;
	uint32_t divider = (se_source_hz + ft_gpi_spi_hz - 1u) / ft_gpi_spi_hz;
	uint32_t tx_code = 0, rx_code = 0, tx_len = 0, rx_len = 0, tx_stat = 0, rx_stat = 0;
	uint32_t tx_ev[4] = { 0 }, rx_ev[4] = { 0 };
	bool tx_done = false, rx_done = false;
	uint64_t t0, deadline, dt;

	if (!ft_gpi_ready || length == 0 || length > FT_GPI_BUF_MAX) {
		return false;
	}
	if (divider == 0) {
		divider = 1;
	}
	in_transfer = true;
	for (uint32_t i = 0; i < length; i++) {
		ft_data_mem[FT_GPI_TX_BUF_OFF + i] = tx ? tx[i] : 0;
		ft_data_mem[FT_GPI_RX_BUF_OFF + i] = 0xa5;
	}
	ft_gpi_tre(FT_GPI_TX_RING_OFF, &ft_tx_wp, (8u - 4u) | (1u << 24) | (1u << 25), 0,
	    (divider & 0xfffu) | ((se_clock_select & 0xfu) << 16),
	    (FT_TRE_CONFIG0 << 16) | FT_TRE_CHAIN);
	ft_gpi_tre(FT_GPI_TX_RING_OFF, &ft_tx_wp, FT_SPI_GO_DUPLEX, 0, length,
	    (FT_TRE_GO << 16) | FT_TRE_CHAIN | FT_TRE_LINK);
	ft_gpi_tre(FT_GPI_TX_RING_OFF, &ft_tx_wp,
	    (uint32_t)(FT_GPI_DATA_IOVA + FT_GPI_TX_BUF_OFF),
	    (uint32_t)((FT_GPI_DATA_IOVA + FT_GPI_TX_BUF_OFF) >> 32),
	    length, (FT_TRE_DMA << 16) | FT_TRE_IEOT);
	ft_gpi_tre(FT_GPI_RX_RING_OFF, &ft_rx_wp,
	    (uint32_t)(FT_GPI_DATA_IOVA + FT_GPI_RX_BUF_OFF),
	    (uint32_t)((FT_GPI_DATA_IOVA + FT_GPI_RX_BUF_OFF) >> 32),
	    length, (FT_TRE_DMA << 16) | FT_TRE_IEOT);
	__asm__ volatile ("dsb sy" ::: "memory");

	wr(FT_GPI_CH_DB(ft_gpii, 1), (uint32_t)(FT_GPI_DATA_IOVA + FT_GPI_RX_RING_OFF + ft_rx_wp));
	wr(FT_GPI_CH_DB(ft_gpii, 0), (uint32_t)(FT_GPI_DATA_IOVA + FT_GPI_TX_RING_OFF + ft_tx_wp));

	t0 = now_us();
	clock_interval_to_deadline(200, NSEC_PER_MSEC, &deadline);
	while (!(tx_done && rx_done) && mach_absolute_time() < deadline) {
		uint32_t rp = (uint32_t)(rd(FT_GPI_EV_CNTXT(ft_gpii) + FT_CNTXT_RP_LSB) - (uint32_t)FT_GPI_IOVA);
		bool consumed = false;
		while (ft_ev_rp != rp && rp < FT_GPI_EV_LEN) {
			__asm__ volatile ("dsb sy" ::: "memory");
			volatile uint32_t *ev = (volatile uint32_t *)(ft_ev_mem + ft_ev_rp);
			uint32_t d0 = ev[0], d1 = ev[1], d2 = ev[2], d3 = ev[3];
			uint32_t type = (d3 >> 16) & 0xffu;
			uint32_t chid = d3 >> 24;
			uint32_t stat = d3 & 0xffffu;
			uint32_t code = d2 >> 24;
			uint32_t elen = d2 & 0xffffffu;
			if (type == FT_EV_XFER_COMPLETE && chid == 0) {
				tx_done = true;
				tx_code = code;
				tx_len = elen;
				tx_stat = stat;
				tx_ev[0] = d0; tx_ev[1] = d1; tx_ev[2] = d2; tx_ev[3] = d3;
			} else if (type == FT_EV_XFER_COMPLETE && chid == 1) {
				rx_done = true;
				rx_code = code;
				rx_len = elen;
				rx_stat = stat;
				rx_ev[0] = d0; rx_ev[1] = d1; rx_ev[2] = d2; rx_ev[3] = d3;
			} else if (gpi_complaints < 8) {
				printf("ft3683g: GPI event type=%#x ch=%u: %08x %08x %08x %08x\n",
				    type, chid, d0, d1, d2, d3);
			}
			ft_ev_rp = (ft_ev_rp + 16u) % FT_GPI_EV_LEN;
			ft_ev_wp = (ft_ev_wp + 16u) % FT_GPI_EV_LEN;
			consumed = true;
		}
		if (consumed) {
			wr(FT_GPI_EV_DB(ft_gpii), (uint32_t)(FT_GPI_IOVA + ft_ev_wp));
		}
		if (!(tx_done && rx_done)) {
			if (now_us() - t0 < 500) {
				spin_us(5);
			} else {
				sleep_us(100);
			}
		}
	}
	dt = now_us() - t0;
	__asm__ volatile ("dsb sy" ::: "memory");
	for (uint32_t i = 0; rx && i < length; i++) {
		rx[i] = ft_data_mem[FT_GPI_RX_BUF_OFF + i];
	}
	in_transfer = false;
	/*
	 * Qualcomm GSI Transfer Completion Event (verified against Garnet gpi.ko and spi-msm-geni.ko):
	 *   ev[2]: [31:24] completion_code (1 = SUCCESS, 2 = MSM_GPI_TCE_EOT), [23:0] actual_len
	 *   ev[3]: [31:24] chid, [23:16] type (0x22 = XFER_COMPLETE), [15:0] status (0x10 = error)
	 * SM7435 QUP1 SE3 returns code = 2 (EOT) on completed SPI transfers; spi-msm-geni.ko checks
	 * status != 0x10 and actual_len == expected_len.
	 */
	bool tx_ok = tx_done && tx_stat != 0x10u && (tx_code == 1u || tx_code == 2u) && tx_len == length;
	bool rx_ok = rx_done && rx_stat != 0x10u && (rx_code == 1u || rx_code == 2u) && rx_len == length;
	if (!tx_ok || !rx_ok) {
		if (gpi_complaints++ < 8) {
			printf("ft3683g: GPI xfer len=%u failed: tx=%d(c=%u l=%u s=%#x) rx=%d(c=%u l=%u s=%#x) err=%#x mirq=%#x sirq=%#x ch=%u/%u\n",
			    length, tx_done, tx_code, tx_len, tx_stat, rx_done, rx_code, rx_len, rx_stat,
			    rd(FT_GPI_ERROR_LOG(ft_gpii)), rd(GENI_M_IRQ_STATUS), rd(se + 0x640),
			    FT_CNTXT_STATE(rd(FT_GPI_CH_CNTXT(ft_gpii, 0))),
			    FT_CNTXT_STATE(rd(FT_GPI_CH_CNTXT(ft_gpii, 1))));
			printf("ft3683g: GPI ev tx=[%08x %08x %08x %08x] rx=[%08x %08x %08x %08x]\n",
			    tx_ev[0], tx_ev[1], tx_ev[2], tx_ev[3],
			    rx_ev[0], rx_ev[1], rx_ev[2], rx_ev[3]);
			ft_smmu_fault_report("xfer");
		}
		return false;
	}
	if (!ft_gpi_logged_ok) {
		ft_gpi_logged_ok = true;
		printf("ft3683g: GPI first ok: len=%u tx=(c=%u l=%u s=%#x) rx=(c=%u l=%u s=%#x) dt=%lluus rx0=%02x %02x %02x %02x\n",
		    length, tx_code, tx_len, tx_stat, rx_code, rx_len, rx_stat, (unsigned long long)dt,
		    length > 0 ? ft_data_mem[FT_GPI_RX_BUF_OFF] : 0,
		    length > 1 ? ft_data_mem[FT_GPI_RX_BUF_OFF + 1] : 0,
		    length > 2 ? ft_data_mem[FT_GPI_RX_BUF_OFF + 2] : 0,
		    length > 3 ? ft_data_mem[FT_GPI_RX_BUF_OFF + 3] : 0);
	}
	return true;
}

/* ---- bitbang SPI fallback ---------------------------------------------------------------------- */

static unsigned bitbang_in, bitbang_out;

static void
bitbang_init(void)
{
	gpio_output(PIN_CS, true, PULL_NONE, 6);
	gpio_output(PIN_CLK, false, PULL_NONE, 6);
	gpio_output(bitbang_out, false, PULL_NONE, 6);
	gpio_configure(bitbang_in, 0, PULL_NONE, 6, false);
	sleep_us(50);
}

static bool
bitbang_transfer(const uint8_t *tx, uint8_t *rx, uint32_t length)
{
	in_transfer = true;
	gpio_set(PIN_CS, false);
	spin_us(2);
	for (uint32_t i = 0; i < length; i++) {
		uint8_t out = tx ? tx[i] : 0;
		uint8_t in = 0;
		for (int bit = 7; bit >= 0; bit--) {
			gpio_set(bitbang_out, (out >> bit) & 1);
			spin_us(1);
			gpio_set(PIN_CLK, true);
			in = (uint8_t)((in << 1) | (gpio_get(bitbang_in) ? 1 : 0));
			spin_us(1);
			gpio_set(PIN_CLK, false);
		}
		if (rx) {
			rx[i] = in;
		}
	}
	spin_us(2);
	gpio_set(PIN_CS, true);
	in_transfer = false;
	return true;
}

static bool (*spi_transfer)(const uint8_t *tx, uint8_t *rx, uint32_t length);

/* ---- Garnet Goodix Berlin-D (experimental, selected by touch_goodix=1) ----
 * Reuses the Garnet bus/power setup above and the Berlin protocol in goodix.c.
 * No firmware/config upload, no FocalTech commands in this mode.
 * Wire format cross-checked against goodix/goodix_ts_berlin's brl driver.
 */
#define GARNET_GDX_VERSION      0x10014u
#define GARNET_GDX_IC_INFO      0x10070u
#define GARNET_GDX_MAX_READ     (FT_GPI_BUF_MAX - 8u)
#define GARNET_GDX_MAX_POINTS   10u
#define GARNET_GDX_REPORT_SIZE  (8u + 8u * GARNET_GDX_MAX_POINTS + 2u)

static uint32_t gdx_touch_addr, gdx_max_x, gdx_max_y;
static uint64_t gdx_last_report;
static uint8_t gdx_tx[FT_GPI_BUF_MAX], gdx_rx[FT_GPI_BUF_MAX];

static uint16_t
gdx_le16(const uint8_t *p)
{
	return (uint16_t)(p[0] | p[1] << 8);
}

static uint32_t
gdx_le32(const uint8_t *p)
{
	return (uint32_t)p[0] | (uint32_t)p[1] << 8 |
	    (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24;
}

static bool
gdx_checksum(const uint8_t *data, uint32_t len)
{
	uint32_t sum = 0;
	bool blank = true;
	if (len < 2) {
		return false;
	}
	for (uint32_t i = 0; i < len - 2; i++) {
		sum += data[i];
		blank &= data[i] == 0 || data[i] == 0xff;
	}
	return !blank && (uint16_t)sum == gdx_le16(data + len - 2);
}

static bool
gdx_read(uint32_t addr, uint8_t *data, uint32_t len)
{
	if (!len || len > GARNET_GDX_MAX_READ) {
		return false;
	}
	gdx_tx[0] = 0xf1;
	gdx_tx[1] = (uint8_t)(addr >> 24);
	gdx_tx[2] = (uint8_t)(addr >> 16);
	gdx_tx[3] = (uint8_t)(addr >> 8);
	gdx_tx[4] = (uint8_t)addr;
	gdx_tx[5] = gdx_tx[6] = gdx_tx[7] = 0xff;
	memset(gdx_tx + 8, 0, len);
	if (!spi_transfer(gdx_tx, gdx_rx, len + 8)) {
		return false;
	}
	memcpy(data, gdx_rx + 8, len);
	return true;
}

/* The sole controller write in this mode: acknowledge a validated event. */
static bool
gdx_ack(void)
{
	uint8_t tx[6] = { 0xf0, (uint8_t)(gdx_touch_addr >> 24),
	    (uint8_t)(gdx_touch_addr >> 16), (uint8_t)(gdx_touch_addr >> 8),
	    (uint8_t)gdx_touch_addr, 0 };
	return gdx_touch_addr && spi_transfer(tx, NULL, sizeof(tx));
}

struct garnet_gdx_info {
	uint32_t touch_addr, max_x, max_y;
};

/* Parse v1 variable-length parameter lists or v2 tagged packages. Reject other
 * report layouts. In particular do not acknowledge an address from a bad block. */
static bool
gdx_parse_info(const uint8_t *info, uint32_t len, struct garnet_gdx_info *out)
{
	uint32_t addr = 0, head = 0, point = 0, x = 0, y = 0;
	uint32_t off;
	if (len < 14 || len > GARNET_GDX_MAX_READ ||
	    gdx_le16(info) != len || !gdx_checksum(info, len)) {
		return false;
	}
	const uint32_t end = len - 2;
	if (info[3] == 2) {
		/* v2 compatible header: 10 bytes following the 2-byte block length. */
		bool protocol_seen = false;
		for (off = 12; off < end;) {
			if (end - off < 4) {
				return false;
			}
			uint32_t size = info[off];
			uint32_t tag = gdx_le32(info + off) >> 20;
			if (size < 4 || size > end - off) {
				return false;
			}
			const uint8_t *p = info + off + 4;
			if (tag == 160) {
				if (protocol_seen || size < 23) {
					return false;
				}
				protocol_seen = true;
				addr = gdx_le32(p + 7);
				head = gdx_le16(p + 11);
				point = gdx_le16(p + 13);
			} else if (tag == 230 && size >= 18) {
				x = gdx_le16(p + 10);
				y = gdx_le16(p + 12);
			}
			off += size;
		}
	} else {
		off = 2 + 16 + 10 + 4;
		for (uint32_t i = 0; i < 5; i++) {
			if (off >= end || 1u + 2u * info[off] > end - off) {
				return false;
			}
			off += 1u + 2u * info[off];
		}
		if (end - off < 52) {
			return false;
		}
		addr = gdx_le32(info + off + 44);
		head = gdx_le16(info + off + 48);
		point = gdx_le16(info + off + 50);
		/* Optional v1 'other' screen_max_{x,y}, as in goodix.c. */
		if (end - off >= 142) {
			x = gdx_le16(info + off + 138);
			y = gdx_le16(info + off + 140);
		}
	}
	if (!addr || addr > UINT32_MAX - GARNET_GDX_REPORT_SIZE ||
	    head != 8 || point != 8) {
		return false;
	}
	out->touch_addr = addr;
	out->max_x = x;
	out->max_y = y;
	return true;
}

/* Validate all points before changing the contact state. The first experiment
 * accepts finger-only frames; stylus/key reports have different semantics. */
static bool
gdx_parse_report(const uint8_t *r, uint32_t len, uint32_t *count)
{
	if (len < 8 || !(r[0] & 0x80) || (r[0] & 0x40) ||
	    (r[3] & 0x10) || !gdx_checksum(r, 8)) {
		return false;
	}
	uint32_t n = r[2] & 0xf, ids = 0;
	if (n > GARNET_GDX_MAX_POINTS || len < 8 + n * 8 + 2 ||
	    (n && !gdx_checksum(r + 8, n * 8 + 2))) {
		return false;
	}
	for (uint32_t i = 0; i < n; i++) {
		uint8_t type = r[8 + 8 * i] & 0xf;
		uint32_t id = r[8 + 8 * i] >> 4;
		if (type != 2 || id >= GARNET_GDX_MAX_POINTS || (ids & (1u << id))) {
			return false;
		}
		ids |= 1u << id;
	}
	*count = n;
	return true;
}
/* ---- end of host-testable Garnet Goodix protocol ---- */

/* ---- FocalTech FT3683G protocol & PRAM firmware ------------------------------------------------ */

#define FOCALTECH_READ_CTRL         0xa0
#define FOCALTECH_WRITE_CTRL        0x00
#define FOCALTECH_CHIP_ID_H         0xa3
#define FOCALTECH_CHIP_ID_L         0x9f
#define FOCALTECH_TOUCH_DATA        0x01
#define FTS_CMD_START1              0x55
#define FTS_CMD_START2              0xaa
#define FTS_CMD_START_DELAY         12
#define FTS_CMD_READ_BOOT_ID        0x90
#define FTS_ROMBOOT_CMD_SET_PRAM_ADDR 0xad
#define FTS_ROMBOOT_CMD_WRITE       0xae
#define FTS_ROMBOOT_CMD_START_APP   0x08
#define FTS_FLASH_PACKET_LENGTH     32

#define FOCALTECH_MAX_TOUCHES       10
#define FOCALTECH_TOUCH_REPORT_LEN  (4 + 8 * FOCALTECH_MAX_TOUCHES)
#define FOCALTECH_MAX_TRANSFER      (7 + FOCALTECH_TOUCH_REPORT_LEN + 2)

#include "ft3683g_fw.h"

static uint8_t ft_tx[FOCALTECH_MAX_TRANSFER], ft_rx[FOCALTECH_MAX_TRANSFER];

static uint16_t
focaltech_crc(const uint8_t *data, uint32_t length)
{
	uint16_t crc = 0xffff;
	for (uint32_t i = 0; i < length; i++) {
		crc ^= data[i];
		for (int bit = 0; bit < 8; bit++) {
			crc = (crc & 1) ? (uint16_t)((crc >> 1) ^ 0x8408) : (uint16_t)(crc >> 1);
		}
	}
	return crc;
}

static bool
focaltech_read(uint8_t address, uint8_t *data, uint32_t length)
{
	const uint32_t data_offset = 7;
	uint32_t transfer_length = data_offset + length + 2;

	if (length == 0 || transfer_length > sizeof(ft_tx)) {
		return false;
	}
	for (int attempt = 0; attempt < 3; attempt++) {
		memset(ft_tx, 0, transfer_length);
		memset(ft_rx, 0, transfer_length);
		ft_tx[0] = address;
		ft_tx[1] = FOCALTECH_READ_CTRL;
		ft_tx[2] = (uint8_t)(length >> 8);
		ft_tx[3] = (uint8_t)length;
		if (!spi_transfer(ft_tx, ft_rx, transfer_length)) {
			sleep_us(150);
			continue;
		}
		uint16_t expected = focaltech_crc(ft_rx + data_offset, length);
		uint16_t received = (uint16_t)(ft_rx[data_offset + length] | (ft_rx[data_offset + length + 1] << 8));
		if (!(ft_rx[3] & 0xa0) && expected == received) {
			memcpy(data, ft_rx + data_offset, length);
			sleep_us(150);
			return true;
		}
		sleep_us(150);
	}
	return false;
}

static bool
focaltech_write(uint8_t address, const uint8_t *data, uint32_t length)
{
	uint32_t transfer_length = length == 0 ? 4 : 7 + length;
	if (transfer_length > sizeof(ft_tx)) {
		return false;
	}
	memset(ft_tx, 0, transfer_length);
	ft_tx[0] = address;
	ft_tx[1] = FOCALTECH_WRITE_CTRL;
	ft_tx[2] = (uint8_t)(length >> 8);
	ft_tx[3] = (uint8_t)length;
	if (data && length > 0) {
		memcpy(ft_tx + 7, data, length);
	}
	for (int attempt = 0; attempt < 3; attempt++) {
		if (spi_transfer(ft_tx, ft_rx, transfer_length) && !(ft_rx[3] & 0xa0)) {
			sleep_us(150);
			return true;
		}
		sleep_us(150);
	}
	return false;
}

static bool
id_valid(uint8_t high, uint8_t low)
{
	return (high == 0x56 || high == 0x36) &&
	       (low == 0x72 || low == 0x62 || low == 0x83 || low == 0xb3);
}

static bool
focaltech_read_boot_id(uint8_t *high, uint8_t *low)
{
	uint8_t aa = FTS_CMD_START2;
	uint8_t out[2] = { 0 };
	if (!focaltech_write(FTS_CMD_START1, &aa, 1)) {
		return false;
	}
	ft_sleep_ms(FTS_CMD_START_DELAY);
	if (!focaltech_read(FTS_CMD_READ_BOOT_ID, out, 2)) {
		return false;
	}
	*high = out[0];
	*low = out[1];
	return true;
}

static bool
focaltech_enter_boot_rom(void)
{
	uint8_t bh = 0, bl = 0;
	for (int cnt = 0; cnt < 5; cnt++) {
		gpio_set(PIN_RESET, false);
		ft_sleep_ms(10);
		gpio_set(PIN_RESET, true);
		ft_sleep_ms(FTS_CMD_START_DELAY + (uint32_t)cnt * 10);
		if (focaltech_read_boot_id(&bh, &bl) && id_valid(bh, bl)) {
			printf("ft3683g: in boot ROM (%02x %02x)\n", bh, bl);
			return true;
		}
		uint8_t aa = 0xaa, ff = 0x55;
		(void)focaltech_write(0xfc, &aa, 1);
		ft_sleep_ms(12);
		(void)focaltech_write(0xfc, &ff, 1);
		ft_sleep_ms(30);
		if (focaltech_read_boot_id(&bh, &bl) && id_valid(bh, bl)) {
			printf("ft3683g: in boot ROM after soft reset (%02x %02x)\n", bh, bl);
			return true;
		}
	}
	printf("ft3683g: boot ROM not entered (last %02x %02x)\n", bh, bl);
	return false;
}

static bool
focaltech_wait_valid(uint8_t *high, uint8_t *low)
{
	for (int attempt = 0; attempt < 8; attempt++) {
		if (focaltech_read(FOCALTECH_CHIP_ID_H, high, 1) &&
		    focaltech_read(FOCALTECH_CHIP_ID_L, low, 1) &&
		    id_valid(*high, *low)) {
			printf("ft3683g: runtime ID %02x %02x\n", *high, *low);
			return true;
		}
		ft_sleep_ms(50);
	}
	return false;
}

static bool
focaltech_write_pram(const uint8_t *buf, uint32_t len)
{
	uint8_t addr_bytes[3];
	for (uint32_t offset = 0; offset < len; offset += FTS_FLASH_PACKET_LENGTH) {
		uint32_t chunk = FTS_FLASH_PACKET_LENGTH;
		if (offset + chunk > len) {
			chunk = len - offset;
		}
		addr_bytes[0] = (uint8_t)(offset >> 16);
		addr_bytes[1] = (uint8_t)(offset >> 8);
		addr_bytes[2] = (uint8_t)offset;
		if (!focaltech_write(FTS_ROMBOOT_CMD_SET_PRAM_ADDR, addr_bytes, 3) ||
		    !focaltech_write(FTS_ROMBOOT_CMD_WRITE, buf + offset, chunk)) {
			return false;
		}
	}
	return true;
}

static bool
focaltech_probe(void)
{
	uint8_t high = 0, low = 0;
	if (focaltech_wait_valid(&high, &low)) {
		return true;
	}
	if (!focaltech_enter_boot_rom()) {
		return false;
	}
	printf("ft3683g: uploading %u bytes of firmware to PRAM...\n", FOCALTECH_FW_LENGTH);
	if (!focaltech_write_pram(focaltech_fw, FOCALTECH_FW_LENGTH)) {
		printf("ft3683g: PRAM download failed\n");
		return false;
	}
	if (!focaltech_write(FTS_ROMBOOT_CMD_START_APP, NULL, 0)) {
		printf("ft3683g: start-app failed\n");
		return false;
	}
	ft_sleep_ms(300);
	if (focaltech_wait_valid(&high, &low)) {
		return true;
	}
	printf("ft3683g: PRAM uploaded but runtime ID invalid (last %02x %02x)\n", high, low);
	return false;
}

/* ---- Touch report decoding (PV2 8-byte super-res + 6-byte standard) ---------------------------- */

#define FOCALTECH_EVENT_DOWN    0
#define FOCALTECH_EVENT_UP      1
#define FOCALTECH_EVENT_CONTACT 2

static int32_t flip;
static struct {
	bool down, seen;
	uint32_t x, y;
} contacts[FOCALTECH_MAX_TOUCHES];

static void
contact_update(uint32_t id, uint32_t event, uint32_t x, uint32_t y, uint32_t max_x, uint32_t max_y)
{
	if (id >= FOCALTECH_MAX_TOUCHES || max_x < 2 || max_y < 2) {
		return;
	}
	if (event != FOCALTECH_EVENT_DOWN && event != FOCALTECH_EVENT_CONTACT) {
		contacts[id].seen = true;
		if (contacts[id].down) {
			contacts[id].down = false;
			hakios_touch_post(HAKIOS_TOUCH_UP, id, contacts[id].x, contacts[id].y);
		}
		return;
	}
	x = x < max_x ? x : max_x - 1;
	y = y < max_y ? y : max_y - 1;
	switch (flip) {
	case 1: x = max_x - 1 - x; break;
	case 2: y = max_y - 1 - y; break;
	case 3: x = max_x - 1 - x; y = max_y - 1 - y; break;
	}
	uint32_t nx = (uint32_t)(((uint64_t)x * 65535) / (max_x - 1));
	uint32_t ny = (uint32_t)(((uint64_t)y * 65535) / (max_y - 1));
	contacts[id].seen = true;
	if (!contacts[id].down) {
		contacts[id].down = true;
		hakios_touch_post(HAKIOS_TOUCH_DOWN, id, nx, ny);
	} else if (contacts[id].x != nx || contacts[id].y != ny) {
		hakios_touch_post(HAKIOS_TOUCH_MOVE, id, nx, ny);
	}
	contacts[id].x = nx;
	contacts[id].y = ny;
}

static void
release_all(void)
{
	extern uint32_t hakios_tch_active;
	for (uint32_t i = 0; i < FOCALTECH_MAX_TOUCHES; i++) {
		if (contacts[i].down) {
			contacts[i].down = false;
			hakios_touch_post(HAKIOS_TOUCH_UP, i, contacts[i].x, contacts[i].y);
		}
	}
	__atomic_store_n(&hakios_tch_active, 0u, __ATOMIC_RELEASE);
}

static void
decode_report(const uint8_t *report)
{
	uint8_t format = (report[1] >> 4) & 0x0f;
	uint8_t count = report[1] & 0x0f;

	for (uint32_t i = 0; i < FOCALTECH_MAX_TOUCHES; i++) {
		contacts[i].seen = false;
	}
	if (format == 2) {
		for (uint32_t i = 0; i < count && i < FOCALTECH_MAX_TOUCHES; i++) {
			const uint8_t *t = report + 4 + 8 * i;
			uint32_t id = (t[2] >> 4) & 0x0f;
			uint32_t ev = (t[0] >> 6) & 0x03;
			uint32_t x = ((uint32_t)(t[0] & 0x0f) << 12) | ((uint32_t)t[1] << 4) | ((uint32_t)t[4] >> 4);
			uint32_t y = ((uint32_t)(t[2] & 0x0f) << 12) | ((uint32_t)t[3] << 4) | ((uint32_t)t[4] & 0x0f);
			contact_update(id, ev, x, y, 19520, 43392);
		}
	} else {
		uint32_t mx = WIRED->max_x ? WIRED->max_x : 1220;
		uint32_t my = WIRED->max_y ? WIRED->max_y : 2712;
		for (uint32_t i = 0; i < count && i < FOCALTECH_MAX_TOUCHES; i++) {
			const uint8_t *t = report + 2 + 6 * i;
			uint32_t id = (t[2] >> 4) & 0x0f;
			uint32_t ev = (t[0] >> 6) & 0x03;
			uint32_t x = ((uint32_t)(t[0] & 0x0f) << 8) | (uint32_t)t[1];
			uint32_t y = ((uint32_t)(t[2] & 0x0f) << 8) | (uint32_t)t[3];
			contact_update(id, ev, x, y, mx, my);
		}
	}
	for (uint32_t i = 0; i < FOCALTECH_MAX_TOUCHES; i++) {
		if (!contacts[i].seen && contacts[i].down) {
			contacts[i].down = false;
			hakios_touch_post(HAKIOS_TOUCH_UP, i, contacts[i].x, contacts[i].y);
		}
	}
}

/* Goodix runtime shares the Garnet contact queue and transport lifetime. */
static bool
gdx_probe(void)
{
	static uint8_t info[GARNET_GDX_MAX_READ];
	uint8_t version[28];
	struct garnet_gdx_info parsed;
	gdx_touch_addr = 0;
	for (unsigned attempt = 0; attempt < 3; attempt++) {
		if (gdx_read(GARNET_GDX_VERSION, version, sizeof(version)) &&
		    gdx_checksum(version, sizeof(version))) {
			printf("garnet-goodix: ROM %.6s patch %.8s sensor %u\n",
			    (const char *)version, (const char *)version + 10, version[23]);
			if (gdx_read(GARNET_GDX_IC_INFO, info, 2)) {
				uint32_t len = gdx_le16(info);
				if (len >= 14 && len <= sizeof(info) &&
				    gdx_read(GARNET_GDX_IC_INFO, info, len) &&
				    gdx_parse_info(info, len, &parsed)) {
					gdx_touch_addr = parsed.touch_addr;
					gdx_max_x = parsed.max_x > 1 ? parsed.max_x : WIRED->max_x;
					gdx_max_y = parsed.max_y > 1 ? parsed.max_y : WIRED->max_y;
					if (gdx_max_x < 2 || gdx_max_y < 2) {
						gdx_touch_addr = 0;
						return false;
					}
					gdx_last_report = now_us();
					printf("garnet-goodix: ready info v%u len=%u report=%#x coords=%ux%u\n",
					    info[3], len, gdx_touch_addr, gdx_max_x, gdx_max_y);
					return true;
				}
				printf("garnet-goodix: unsupported/invalid IC info len=%u\n", len);
			}
		}
		ft_sleep_ms(30);
	}
	printf("garnet-goodix: firmware/IC info probe failed; no firmware upload attempted\n");
	return false;
}

static bool
selected_touch_probe(void)
{
	return goodix_mode ? gdx_probe() : focaltech_probe();
}

static bool
gdx_poll(uint32_t *count, bool *frame)
{
	static uint8_t r[GARNET_GDX_REPORT_SIZE];
	static unsigned bad, requests;
	*count = 0;
	*frame = false;
	bool ok = gdx_touch_addr && gdx_read(gdx_touch_addr, r, sizeof(r));
	if (ok && r[0] != 0) {
		if (!gdx_checksum(r, 8)) {
			if (bad++ < 8) {
				printf("garnet-goodix: bad event header %02x %02x %02x %02x\n",
				    r[0], r[1], r[2], r[3]);
			}
			ok = false;
		} else if (!gdx_ack()) {
			ok = false;
		} else if (r[0] & 0x40) {
			if (requests++ < 8) {
				printf("garnet-goodix: firmware request %#x (not serviced in this build)\n", r[2]);
			}
		} else if (r[0] & 0x80) {
			if (!gdx_parse_report(r, sizeof(r), count)) {
				if (bad++ < 8) {
					printf("garnet-goodix: unsupported/bad touch frame\n");
				}
				ok = false;
			} else {
				*frame = true;
				gdx_last_report = now_us();
				for (uint32_t i = 0; i < FOCALTECH_MAX_TOUCHES; i++) {
					contacts[i].seen = false;
				}
				for (uint32_t i = 0; i < *count; i++) {
					const uint8_t *p = r + 8 + 8 * i;
					contact_update(p[0] >> 4, FOCALTECH_EVENT_CONTACT,
					    gdx_le16(p + 2), gdx_le16(p + 4), gdx_max_x, gdx_max_y);
				}
				for (uint32_t i = 0; i < FOCALTECH_MAX_TOUCHES; i++) {
					if (contacts[i].down && !contacts[i].seen) {
						contact_update(i, FOCALTECH_EVENT_UP, 0, 0, gdx_max_x, gdx_max_y);
					}
				}
			}
		}
	}
	if (now_us() - gdx_last_report >= 250000) {
		for (uint32_t i = 0; i < FOCALTECH_MAX_TOUCHES; i++) {
			if (contacts[i].down) {
				contact_update(i, FOCALTECH_EVENT_UP, 0, 0, gdx_max_x, gdx_max_y);
			}
		}
	}
	return ok;
}

/* ---- bring-up & thread ------------------------------------------------------------------------- */

static bool
bring_up_once(void)
{
	gpio_output(PIN_RESET, false, PULL_UP, 8);
	gpio_configure(PIN_INT, 0, PULL_UP, 8, false);
	if (!supplies_on()) {
		return false;
	}
	ft_sleep_ms(20);
	gpio_set(PIN_RESET, true);
	ft_sleep_ms(100);

	uint32_t use_geni = 1, use_gpi = 1;
	(void)PE_parse_boot_argn("touch_geni", &use_geni, sizeof(use_geni));
	(void)PE_parse_boot_argn("touch_gpi", &use_gpi, sizeof(use_gpi));
	using_geni = false;
	using_gpi = false;
	if (!use_geni) {
		printf("ft3683g: touch_geni=0: using bitbang SPI\n");
	} else if (!se || !gcc) {
		printf("ft3683g: no serial engine or clock controller in board.dts: bitbang\n");
	} else if (!clocks_on()) {
		/* (what the clock registers say, so that the board's offsets can be told right or wrong from a log) */
		printf("ft3683g: the engine's clocks stay off, bitbang: AHB %#x %#x, engine %#x at gcc+%#x %#x %#x %#x\n",
		    rd(GCC_M_AHB_CBCR), rd(GCC_S_AHB_CBCR), rd(GCC_SE_CBCR), (unsigned)WIRED->m_ahb_clock, (unsigned)WIRED->s_ahb_clock,
		    (unsigned)WIRED->se_clock, (unsigned)WIRED->serial_engine);
	} else {
		uint32_t if_dis = rd(GENI_IF_DISABLE_RO);
		uint32_t fw_rev = rd(GENI_FW_REVISION_RO);
		if (use_gpi && (if_dis & 1u) && ((fw_rev >> 8) & 0xffu) == 1u) {
			const char *gerr = ft_gpi_setup(6000000u);
			if (!gerr) {
				uint32_t divider = (se_source_hz + 6000000u - 1u) / 6000000u;
				gpio_configure(PIN_MISO, PIN_FUNCTION_SPI, PULL_NONE, 6, false);
				gpio_configure(PIN_MOSI, PIN_FUNCTION_SPI, PULL_NONE, 4, true);
				gpio_configure(PIN_CLK, PIN_FUNCTION_SPI, PULL_NONE, 4, true);
				gpio_configure(PIN_CS, PIN_FUNCTION_SPI, PULL_NONE, 6, true);
				spi_transfer = ft_gpi_transfer;
				if (selected_touch_probe()) {
					using_gpi = true;
					printf("ft3683g: ready on GPI DMA SPI (gpii=%u se=%u src=%uHz div=%u actual=%uHz)\n",
					    ft_gpii, FT_GPI_SE_ID, se_source_hz, divider, divider ? se_source_hz / divider : 0);
					return true;
				}
				printf("ft3683g: GPI DMA probe failed, tearing down for bitbang fallback\n");
				ft_smmu_fault_report("probe");
				ft_gpi_teardown();
				/* Reset touch IC cleanly after GPI teardown before falling back to bitbang. */
				gpio_set(PIN_RESET, false);
				ft_sleep_ms(20);
				gpio_set(PIN_RESET, true);
				ft_sleep_ms(100);
			} else {
				printf("ft3683g: GPI DMA unavailable (%s), trying FIFO/bitbang\n", gerr);
			}
		}
		if (!(if_dis & 1u)) {
			const char *why = geni_spi_init(6000000);
			if (!why) {
				uint32_t divider = (rd(GENI_SER_M_CLK_CFG) >> 4) & 0xfff;
				gpio_configure(PIN_MISO, PIN_FUNCTION_SPI, PULL_NONE, 6, false);
				gpio_configure(PIN_MOSI, PIN_FUNCTION_SPI, PULL_NONE, 4, true);
				gpio_configure(PIN_CLK, PIN_FUNCTION_SPI, PULL_NONE, 4, true);
				gpio_configure(PIN_CS, PIN_FUNCTION_SPI, PULL_NONE, 6, true);
				spi_transfer = geni_transfer;
				if (selected_touch_probe()) {
					using_geni = true;
					printf("ft3683g: ready on GENI SPI (src=%uHz div=%u actual=%uHz)\n",
					    se_source_hz, divider, divider ? se_source_hz / divider : 0);
					return true;
				}
				printf("ft3683g: GENI SPI probe failed, falling back to bitbang\n");
			} else {
				printf("ft3683g: GENI SPI unavailable (%s; fw=%#x if_dis=%#x), using bitbang\n",
				    why, fw_rev, if_dis);
			}
		} else {
			printf("ft3683g: GENI FIFO interface disabled (fw=%#x if_dis=%#x), using bitbang\n",
			    fw_rev, if_dis);
		}
	}

	spi_transfer = bitbang_transfer;
	for (int attempt = 0; attempt < (goodix_mode ? 1 : 2); attempt++) {
		bitbang_in = attempt == 0 ? PIN_MISO : PIN_MOSI;
		bitbang_out = attempt == 0 ? PIN_MOSI : PIN_MISO;
		bitbang_init();
		if (selected_touch_probe()) {
			printf("ft3683g: ready on bitbang SPI (in=gpio%u, out=gpio%u)\n", bitbang_in, bitbang_out);
			return true;
		}
	}
	printf("ft3683g: no answer from touch controller\n");
	return false;
}


/* ---- health: the controller and its pins looked at while the system runs ----------------------------- */

/*
 * The controller runs a program that bring-up put into its RAM (or found there, left by the firmware before us), so a
 * moment without its supply, a reset, or a pin that someone else took leaves a chip that no longer sends touches and a
 * driver that read zeroes and said nothing. On Garnet the touches were gone from the moment the audio DSP (adsp=1) was
 * started, however little else ran (r61 logs 170326, 170856, 171619; adsp=0: touch worked), and the log could not say
 * what had changed. So, every quarter of a second the pins' configuration is compared with what bring-up left (and put
 * back, said once per pin), every two seconds the controller is asked for its ID (a chip that does not answer, or
 * answers wrong, is brought up again, its supplies asked for again as well), eight reads in a row that fail do the same,
 * and a line says how it stands: at once, every two seconds for the first minute, every thirty seconds after.
 * touch_health=0 turns the recovery off (the lines stay).
 */
static struct {
	uint32_t polls, reads, failed, reports, recoveries, restored;
	uint32_t spi_timed;
	uint64_t spi_us_sum, spi_us_max;
} health;
static unsigned guarded[6], guarded_count;
static uint32_t guarded_cfg[6];
static uint32_t guard_said;

static void
remember_pins(void)
{
	const unsigned pins[6] = { PIN_INT, PIN_RESET, PIN_MISO, PIN_MOSI, PIN_CLK, PIN_CS };

	guarded_count = 0;
	for (unsigned i = 0; i < 6; i++) {
		bool again = false;

		for (unsigned j = 0; j < guarded_count; j++) {
			again |= guarded[j] == pins[i];
		}
		if (!again && pins[i] < 256) {
			guarded[guarded_count] = pins[i];
			guarded_cfg[guarded_count] = rd(GPIO_CFG(pins[i]));
			guarded_count++;
		}
	}
}

static void
guard_pins(void)
{
	for (unsigned i = 0; i < guarded_count; i++) {
		uint32_t now = rd(GPIO_CFG(guarded[i]));

		if (now != guarded_cfg[i]) {
			if (guard_said++ < 12) {
				printf("ft3683g: PIN CHANGED: gpio%u configuration was %#x, now %#x: put back (%u)\n", guarded[i],
				    guarded_cfg[i], now, health.restored + 1);
			}
			wr(GPIO_CFG(guarded[i]), guarded_cfg[i]);
			health.restored++;
		}
	}
}

static bool
touch_alive(void)
{
	uint8_t high = 0, low = 0;

	if (goodix_mode) {
		uint8_t version[28];
		return gdx_read(GARNET_GDX_VERSION, version, sizeof(version)) && gdx_checksum(version, sizeof(version));
	}
	return focaltech_read(FOCALTECH_CHIP_ID_H, &high, 1) && focaltech_read(FOCALTECH_CHIP_ID_L, &low, 1) && id_valid(high, low);
}

static void
health_line(const char *why)
{
	uint8_t vddio = 0xff;

	if (vddio_reader) {
		hakios_spmi_lock();
		if (hakios_spmi_read(vddio_reader, 0x10, &vddio, 1) != NULL) {
			vddio = 0xee;
		}
		hakios_spmi_unlock();
	}
	printf("ft3683g: health (%s): %u polls, %u reads ok, %u failed, %u reports, %u recoveries, %u pins put back; INT %u (cfg %#x), "
	    "RESET cfg %#x, MISO/MOSI/CLK/CS cfg %#x %#x %#x %#x, touch_vddio status %#x; mode=%s spi avg %llu us max %llu us tot %llu ms\n",
	    why, health.polls, health.reads,
	    health.failed, health.reports, health.recoveries, health.restored, gpio_get(PIN_INT), rd(GPIO_CFG(PIN_INT)),
	    rd(GPIO_CFG(PIN_RESET)), rd(GPIO_CFG(PIN_MISO)), rd(GPIO_CFG(PIN_MOSI)), rd(GPIO_CFG(PIN_CLK)), rd(GPIO_CFG(PIN_CS)),
	    vddio,
	    using_gpi ? "GPI" : (using_geni ? "GENI" : "BB"),
	    health.spi_timed ? (unsigned long long)(health.spi_us_sum / health.spi_timed) : 0ull,
	    (unsigned long long)health.spi_us_max,
	    (unsigned long long)(health.spi_us_sum / 1000));
	if (strcmp(why, "alive") == 0) {
		health.spi_timed = 0;
		health.spi_us_sum = 0;
		health.spi_us_max = 0;
	}
}

static bool
bring_up(void)
{
	bool ok = bring_up_once();

	if (ok) {
		remember_pins();
	}
	return ok;
}

static void
recover(const char *why)
{
	health.recoveries++;
	if (health.recoveries <= 20) {
		printf("ft3683g: RECOVERING (%s), time %u\n", why, health.recoveries);
		health_line("before");
	}
	release_all();
	if (bring_up() && health.recoveries <= 20) {
		health_line("after");
	}
}

static bool started;

static void
ft3683g_thread(__unused void *parameter, __unused wait_result_t result)
{
	uint32_t poll_us = 8000, recovery = 1, health_looks, since_check = 0, ticks = 0, cooldown = 0;
	unsigned idle = 0, idle_looks, failing = 0;
	static uint8_t report[FOCALTECH_TOUCH_REPORT_LEN];

	PE_parse_boot_argn("touch_poll_us", &poll_us, sizeof(poll_us));
	if (poll_us < 250 || poll_us > 100000) {
		poll_us = 8000;
	}
	idle_looks = 80000 / poll_us;

	tlmm = ml_io_map(TLMM_PHYS, 0x100000UL);
	gcc = GCC_PHYS ? ml_io_map(GCC_PHYS, GCC_SIZE) : 0;
	se = WIRED->serial_engine ? ml_io_map(WIRED->serial_engine, SE_SIZE) : 0;
	rsc = RSC_PHYS ? ml_io_map(RSC_PHYS, RSC_SIZE) : 0;
	cmd_db = CMD_DB_PHYS ? ml_io_map(CMD_DB_PHYS, CMD_DB_SIZE) : 0;
	if (!tlmm) {
		printf("ft3683g: failed to map TLMM\n");
		thread_terminate(current_thread());
		return;
	}

	if (!bring_up()) {
		gpio_output(PIN_RESET, false, PULL_NONE, 2);
		supplies_off();
		thread_terminate(current_thread());
		return;
	}
	/* Avoid repeated hardware resets in the first Goodix experiment. */
	if (goodix_mode) {
		recovery = 0;
	}
	PE_parse_boot_argn("touch_health", &recovery, sizeof(recovery));
	health_looks = 250000 / poll_us;
	if (health_looks == 0) {
		health_looks = 1;
	}
	health_line("bring-up done");

	while (!__atomic_load_n(&leaving, __ATOMIC_SEQ_CST)) {
		bool pending = goodix_mode || !gpio_get(PIN_INT);

		health.polls++;
		if (pending || ++idle >= idle_looks) {
			idle = 0;
			__atomic_store_n(&busy, true, __ATOMIC_SEQ_CST);
			if (!__atomic_load_n(&leaving, __ATOMIC_SEQ_CST)) {
				uint64_t spi_t0 = now_us();
				uint32_t ncnt = 0;
				bool frame = false;
				bool ok = goodix_mode ? gdx_poll(&ncnt, &frame) :
				    focaltech_read(FOCALTECH_TOUCH_DATA, report, sizeof(report));
				if (!goodix_mode && ok) {
					ncnt = report[1] & 0x0f;
					frame = true;
				}
				uint64_t spi_t1 = now_us();
				uint64_t spi_dt = spi_t1 - spi_t0;
				static uint64_t pt_last_touch_us;

				hakios_pt_record(PT_TOUCH_READ, (uint32_t)(spi_dt > UINT32_MAX ? UINT32_MAX : spi_dt),
				    ok ? ncnt : 0xffu, using_gpi ? 2u : (using_geni ? 1u : 0u), 0);
				health.spi_timed++;
				health.spi_us_sum += spi_dt;
				if (spi_dt > health.spi_us_max) {
					health.spi_us_max = spi_dt;
				}
				if (ok || goodix_mode) {
					extern uint64_t hakios_tch_last_down_us;
					extern uint64_t hakios_tch_last_up_us;
					extern uint32_t hakios_tch_active;
					uint32_t prev_active = __atomic_load_n(&hakios_tch_active, __ATOMIC_RELAXED);
					uint32_t now_active = 0;

					if (ok) {
						health.reads++;
						failing = 0;
					} else {
						health.failed++;
						failing++;
					}
					if (frame && ncnt != 0) {
						health.reports++;
						if (pt_last_touch_us != 0 && spi_t1 > pt_last_touch_us) {
							uint64_t gap = spi_t1 - pt_last_touch_us;
							if (gap < 2000000ull) {
								hakios_pt_record(PT_TOUCH_GAP, (uint32_t)gap, ncnt, 0, 0);
							}
						}
						pt_last_touch_us = spi_t1;
					}
					if (!goodix_mode) {
						decode_report(report);
					}
					/* Derive active state from decoded contacts[] (FT3683G UP reports keep ncnt>=1). */
					for (uint32_t i = 0; i < FOCALTECH_MAX_TOUCHES; i++) {
						if (contacts[i].down) {
							now_active = 1u;
							break;
						}
					}
					if (now_active != 0 && prev_active == 0) {
						__atomic_store_n(&hakios_tch_last_down_us, spi_t1, __ATOMIC_RELEASE);
						__atomic_store_n(&hakios_tch_active, 1u, __ATOMIC_RELEASE);
					} else if (now_active == 0 && prev_active != 0) {
						__atomic_store_n(&hakios_tch_last_up_us, spi_t1, __ATOMIC_RELEASE);
						__atomic_store_n(&hakios_tch_active, 0u, __ATOMIC_RELEASE);
					}
				} else {
					health.failed++;
					failing++;
				}
			}
			__atomic_store_n(&busy, false, __ATOMIC_SEQ_CST);
		}
		if (++since_check >= health_looks && !__atomic_load_n(&leaving, __ATOMIC_SEQ_CST)) {
			bool touching = false;

			since_check = 0;
			ticks++;
			for (uint32_t i = 0; i < FOCALTECH_MAX_TOUCHES; i++) {
				touching |= contacts[i].down;
			}
			__atomic_store_n(&busy, true, __ATOMIC_SEQ_CST);
			guard_pins();
			if (cooldown != 0) {
				cooldown--;
			} else if (recovery != 0) {
				if (failing >= 8) {
					recover("eight reads in a row failed");
					failing = 0;
					cooldown = 8;
				} else if (!touching && ticks % 8 == 0 && !touch_alive()) {
					recover("the controller does not give its ID");
					failing = 0;
					cooldown = 8;
				}
			}
			if (ticks % (ticks < 240 ? 8 : 120) == 0) {
				health_line("alive");
			}
			__atomic_store_n(&busy, false, __ATOMIC_SEQ_CST);
		}
		{
			extern uint32_t hakios_backlight_power_state(void) __attribute__((weak_import));
			uint32_t wait_us = (hakios_backlight_power_state != NULL && hakios_backlight_power_state() == 0) ? 50000u : poll_us;
			assert_wait_timeout((event_t)&sleep_event, THREAD_UNINT, wait_us, NSEC_PER_USEC);
			thread_block(THREAD_CONTINUE_NULL);
		}
	}
	release_all();
	thread_terminate(current_thread());
}

void
hakios_ft3683g_init(void)
{
	int32_t ts = 0, gt = 0, goodix = 0;
	thread_t t;

	if (!hakios_board_has(HAKIOS_HAS_TOUCH_FT3683G)) {
		return;
	}
	(void)PE_parse_boot_argn("touchscreen", &ts, sizeof(ts));
	(void)PE_parse_boot_argn("garnet_touch", &gt, sizeof(gt));
	if (ts <= 0 && gt <= 0) {
		return;
	}
	if (!WIRED->interrupt && !WIRED->reset) {
		printf("ft3683g: disabled (no touch { } wiring in board.dts)\n");
		return;
	}
	(void)PE_parse_boot_argn("touch_flip", &flip, sizeof(flip));
	(void)PE_parse_boot_argn("touch_goodix", &goodix, sizeof(goodix));
	goodix_mode = goodix == 1;
	printf("garnet-touch: selected %s\n", goodix_mode ? "Goodix Berlin-D (experimental)" : "FocalTech FT3683G");
	started = true;
	if (kernel_thread_start(ft3683g_thread, NULL, &t) == KERN_SUCCESS) {
		thread_deallocate(t);
	}
}

void
hakios_ft3683g_quiesce(void)
{
	if (!started) {
		return;
	}
	__atomic_store_n(&leaving, true, __ATOMIC_SEQ_CST);
	for (int i = 0; i < 500 && __atomic_load_n(&busy, __ATOMIC_SEQ_CST); i++) {
		spin_us(100);
	}
	if (tlmm) {
		if (in_transfer) {
			gpio_output(PIN_CS, true, PULL_NONE, 2);
		}
		gpio_output(PIN_RESET, false, PULL_NONE, 2);
	}
	release_all();
	ft_gpi_teardown();
	ft_smmu_detach();
	supplies_off();
}
