/*
 * The IPA's data path for this processor: GSI rings, the IPA's endpoints for the application
 * processor, and the immediate commands that give the IPA its tables.
 *
 * The IPA (Qualcomm's "IP accelerator", here IPA 4.11 with GSI 2.11) moves packets between the
 * modem and this processor. Each side has "endpoints" (pipes) in the IPA and "channels" in the
 * GSI (the DMA engine beside it): a channel is a ring of transfer elements (TREs: address, length,
 * flags; 16 bytes) that this processor fills and the hardware consumes, and an event ring the
 * hardware fills with one event per finished TRE. Writing a doorbell register tells the hardware
 * how far the ring is filled; the event ring's write pointer, read from a register, tells us how
 * far the hardware got. No interrupt is used: the interface's thread polls (hakios_cell.c).
 *
 * What this processor needs, as Linux's driver sets them up for IPA 4.11 (drivers/net/ipa,
 * ipa_data-v4.11.c, gsi.c, ipa_endpoint.c, ipa_cmd.c, ipa_table.c; the register layout from
 * reg/gsi_reg-v4.11.c and reg/ipa_reg-v4.11.c):
 *   - the command endpoint (7, channel 5): immediate commands to the IPA itself, which is how it
 *     is told where its filter and route tables and its header table are;
 *   - the "LAN" receive endpoint (9, channel 14): the IPA's default route (what matches no rule)
 *     and its exceptions end here; it is looked at and dropped;
 *   - the modem transmit endpoint (2, channel 2): IP packets to the modem, each behind a QMAP
 *     header (4 bytes: pad length, mux id, packet length, big-endian);
 *   - the modem receive endpoint (16, channel 7): IP packets from the modem, QMAP-framed, several
 *     per buffer (the IPA aggregates them until 12 KB or 500 us).
 * No checksum offload, no status packets: the network stack computes its checksums itself and
 * the modem is told QMAP without checksum (hakios_mpss.c, WDA Set Data Format).
 *
 * All of this is done before the modem starts (Linux does the same): the tables the commands
 * write hold pointers to one "zero rule", and the modem then writes its own rules into its part
 * of them. The IPA reaches this memory through the SMMU context the modem driver gave it, which
 * shows DDR as it is (physical addresses). The memory is cached for us, so every buffer is
 * written back and dropped from the cache (dc civac) before the hardware looks at it and before
 * we look at what the hardware wrote.
 *
 * modem_ipa_data_off=1: none of this. modem_ipa_data_trace=1: a line per packet.
 */
#include <stdarg.h>
#include <kern/clock.h>
#include <kern/kalloc.h>
#include <kern/locks.h>
#include <libkern/libkern.h>
#include <mach/mach_types.h>
#include <mach/vm_param.h>
#include <pexpert/pexpert.h>
#include <sys/systm.h>
#include <vm/vm_kern.h>
#include <vm/vm_kern_xnu.h>  /* xnu-12377: the KMA flags and kmem_alloc moved to the internal header */
#include <sys/board/ipa.h>
#include "board.h"

/*
 * Mirror ipa: lines to the dual-boot loader log as well as printf() (same as mpss.c / ios-hyper),
 * so IPA data-path setup, immediate commands, QMAP control ACKs, and errors are always visible.
 */
extern void loader_log_putc(char c);

static int ipa_say(const char *format, ...) __printflike(1, 2);

static int
ipa_say(const char *format, ...)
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
	return length;
}
#define printf ipa_say

extern vm_offset_t ml_io_map(vm_offset_t phys_addr, vm_size_t size);
extern uint64_t kvtophys(vm_offset_t va);
extern void FlushPoC_DcacheRegion(vm_offset_t va, size_t length);

static LCK_GRP_DECLARE(ipa_lock_group, "hakios-ipa");
/*
 * Separate RX and TX locks (always acquired in order ipa_rx_lock -> ipa_tx_lock when both are
 * needed) so uplink TCP ACKs in hakios_ipa_transmit() never stall behind downlink
 * qmap_rx_parse() -> cell_receive() -> mbuf_allocpacket() -> ifnet_input().
 */
static LCK_MTX_DECLARE(ipa_rx_lock, &ipa_lock_group);
static LCK_MTX_DECLARE(ipa_tx_lock, &ipa_lock_group);

/* ---- the registers ---------------------------------------------------------------------------- */

/*
 * Where the IPA and the GSI are. These are the values of the first phone (POCO X5 Pro, SM7325),
 * which another Qualcomm phone overrides from its own device tree: the "reg" of the node whose
 * compatible is "qcom,ipa" (reg-names "ipa-base" and "gsi-base"), passed as boot-args soc_ipa_base
 * and soc_gsi_base (tools/soc-args.py reads them off the phone's fdt). The IPA driver has one
 * execution environment's worth of GSI registers mapped, from the inter-EE masks to the scratch.
 */
#define IPA_REGS_PHYS_DEFAULT   0x01e40000ull
#define GSI_PHYS_DEFAULT        0x01e04000ull
#define IPA_REGS_SIZE           0x2000
#define GSI_FROM                0xc000          /* what is used of the GSI's registers: from the inter-EE masks (0xc01c/0xc020) to the scratch */
#define GSI_SIZE                (ipa_v5 ? 0x2c400 : 0x7000)  /* v5: covers EE0 + EE1 (modem crash diagnostics up to 0x37244) */

static bool ipa_v5, ipa_qmap_v5;
static uint64_t ipa_regs_phys = IPA_REGS_PHYS_DEFAULT, gsi_phys = GSI_PHYS_DEFAULT;
static vm_offset_t ipa_regs, gsi_regs;         /* gsi_regs maps gsi_phys + GSI_FROM */

static inline uint32_t
ipa_rd(uint32_t offset)
{
	return *(volatile uint32_t *)(ipa_regs + offset);
}

static inline void
ipa_dsb(void)
{
#if defined(__aarch64__) || defined(__arm64__)
	__asm__ volatile ("dsb sy" ::: "memory");
#else
	__sync_synchronize();
#endif
}

static inline void
ipa_wr(uint32_t offset, uint32_t value)
{
	*(volatile uint32_t *)(ipa_regs + offset) = value;
	ipa_dsb();
}

static inline uint32_t
gsi_rd(uint32_t offset)
{
	return *(volatile uint32_t *)(gsi_regs + (offset - GSI_FROM));
}

static inline void
gsi_wr(uint32_t offset, uint32_t value)
{
	*(volatile uint32_t *)(gsi_regs + (offset - GSI_FROM)) = value;
	ipa_dsb();
}

/* The GSI's registers for our execution environment (EE 0; v4.11 vs v5.0+) */
#define CH_CNTXT(c, n)          ((ipa_v5 ? 0x14000 : 0xf000) + 0x80 * (c) + 4 * (n))
#define CH_QOS(c)               ((ipa_v5 ? 0x14048 : 0xf05c) + 0x80 * (c))
#define CH_SCRATCH(c, n)        ((ipa_v5 ? 0x1404c : 0xf060) + 0x80 * (c) + 4 * (n))
#define EV_CNTXT(e, n)          ((ipa_v5 ? 0x1c000 : 0x10000) + 0x80 * (e) + 4 * (n))
#define CH_DOORBELL(c)          ((ipa_v5 ? 0x24000 : 0x11000) + 8 * (c))
#define EV_DOORBELL(e)          ((ipa_v5 ? 0x24800 : 0x11100) + 8 * (e))
#define GSI_STATUS              (ipa_v5 ? 0x25000 : 0x12000)
#define CH_CMD                  (ipa_v5 ? 0x25008 : 0x12008)
#define EV_CH_CMD               (ipa_v5 ? 0x25010 : 0x12010)
#define CNTXT_TYPE_IRQ          (ipa_v5 ? 0x25080 : 0x12080)
#define CNTXT_TYPE_IRQ_MSK      (ipa_v5 ? 0x25088 : 0x12088)
#define CNTXT_SRC_CH_IRQ        (ipa_v5 ? 0x25090 : 0x12090)
#define CNTXT_SRC_EV_CH_IRQ     (ipa_v5 ? 0x2509c : 0x12094)
#define CNTXT_SRC_CH_IRQ_MSK    (ipa_v5 ? 0x25094 : 0x12098)
#define CNTXT_SRC_EV_CH_IRQ_MSK (ipa_v5 ? 0x250a0 : 0x1209c)
#define CNTXT_SRC_CH_IRQ_CLR    (ipa_v5 ? 0x25098 : 0x120a0)
#define CNTXT_SRC_EV_CH_IRQ_CLR (ipa_v5 ? 0x250a4 : 0x120a4)
#define CNTXT_SRC_IEOB_IRQ      (ipa_v5 ? 0x250a8 : 0x120b0)
#define CNTXT_SRC_IEOB_IRQ_MSK  (ipa_v5 ? 0x250ac : 0x120b8)
#define CNTXT_SRC_IEOB_IRQ_CLR  (ipa_v5 ? 0x250b0 : 0x120c0)
#define CNTXT_GLOB_IRQ_STTS     (ipa_v5 ? 0x25200 : 0x12100)
#define CNTXT_GLOB_IRQ_EN       (ipa_v5 ? 0x25204 : 0x12108)
#define CNTXT_GLOB_IRQ_CLR      (ipa_v5 ? 0x25208 : 0x12110)
#define CNTXT_GSI_IRQ_STTS      (ipa_v5 ? 0x2520c : 0x12118)
#define CNTXT_GSI_IRQ_EN        (ipa_v5 ? 0x25210 : 0x12120)
#define CNTXT_GSI_IRQ_CLR       (ipa_v5 ? 0x25214 : 0x12128)
#define CNTXT_INTSET            (ipa_v5 ? 0x25220 : 0x12180)
#define ERROR_LOG               (ipa_v5 ? 0x25240 : 0x12200)
#define ERROR_LOG_CLR           (ipa_v5 ? 0x25244 : 0x12210)
#define INTER_EE_SRC_CH_IRQ_MSK (ipa_v5 ? 0xc01c : 0xc020)
#define INTER_EE_SRC_EV_CH_IRQ_MSK (ipa_v5 ? 0xc028 : 0xc024)

#define GSI_CH_ALLOCATE         0x0     /* channel commands (CH_CMD bits 31:24; the channel in 7:0) */
#define GSI_CH_START            0x1
#define GSI_CH_STOP             0x2
#define GSI_CH_RESET            0x9
#define GSI_CH_DE_ALLOC         0xa
#define GSI_EVT_ALLOCATE        0x0     /* event ring commands (EV_CH_CMD, the same layout) */
#define GSI_EVT_RESET           0x9
#define GSI_EVT_DE_ALLOC        0xa
#define CH_STATE_NOT_ALLOCATED  0       /* CH_CNTXT 0 bits 23:20 */
#define CH_STATE_ALLOCATED      1
#define CH_STATE_STARTED        2
#define CH_STATE_STOPPED        3
#define EV_STATE_NOT_ALLOCATED  0       /* EV_CNTXT 0 bits 23:20 */
#define EV_STATE_ALLOCATED      1
#define GSI_CHANNEL_TYPE_GPI    2
#define ELEMENT_SIZE            16

/* The IPA's endpoint registers (0x70 apart on v4.11 from 0x808, 0x80 apart on v5.0+ from 0x1008) */
#define ENDP_BASE(ep)           (ipa_v5 ? (0x1008 + 0x80 * (ep)) : (0x808 + 0x70 * (ep)))
#define ENDP_INIT_CFG(ep)       (ENDP_BASE(ep) + 0x00)
#define ENDP_INIT_NAT(ep)       (ENDP_BASE(ep) + 0x04)
#define ENDP_INIT_HDR(ep)       (ENDP_BASE(ep) + 0x08)
#define ENDP_INIT_HDR_EXT(ep)   (ENDP_BASE(ep) + 0x0c)
#define ENDP_INIT_HDR_METADATA_MASK(ep) (ENDP_BASE(ep) + 0x10)
#define ENDP_INIT_MODE(ep)      (ENDP_BASE(ep) + 0x18)
#define ENDP_INIT_AGGR(ep)      (ENDP_BASE(ep) + 0x1c)
#define ENDP_INIT_HOL_BLOCK_EN(ep) (ENDP_BASE(ep) + 0x24)
#define ENDP_INIT_DEAGGR(ep)    (ENDP_BASE(ep) + 0x2c)
#define ENDP_INIT_RSRC_GRP(ep)  (ENDP_BASE(ep) + 0x30)
#define ENDP_INIT_SEQ(ep)       (ENDP_BASE(ep) + 0x34)
#define ENDP_STATUS(ep)         (ENDP_BASE(ep) + 0x38)
#define IPA_SHARED_MEM_SIZE     (ipa_v5 ? 0x40 : 0x54)
#define IPA_FILT_ROUT_HASH_FLUSH (ipa_v5 ? 0x404 : 0x14c)

/* ---- memory the hardware reads and writes ------------------------------------------------------ */

struct dma {
	vm_offset_t     virt;
	uint64_t        phys;
};

/* One page (16 KB), zeroed, written out of the cache; false if there is none. */
static bool
dma_page(struct dma *d)
{
	vm_offset_t virt = 0;

	if (kmem_alloc(kernel_map, &virt, PAGE_SIZE, KMA_KOBJECT | KMA_ZERO | KMA_DATA, VM_KERN_MEMORY_IOKIT) != KERN_SUCCESS) {
		return false;
	}
	d->virt = virt;
	d->phys = kvtophys(virt);
	FlushPoC_DcacheRegion(virt, PAGE_SIZE);
	return true;
}

/* Written back and dropped from the cache: before the hardware reads it, and before we read what the hardware wrote. */
static inline void
dma_sync(vm_offset_t virt, size_t size)
{
	vm_offset_t from = virt & ~63ul;

	FlushPoC_DcacheRegion(from, ((virt + size + 63) & ~63ul) - from);
	ipa_dsb();
}

/* ---- the channels ------------------------------------------------------------------------------ */

struct tre {
	uint64_t        addr;
	uint16_t        len_opcode;     /* bytes to transfer, or the immediate command's opcode */
	uint16_t        reserved;
	uint32_t        flags;          /* TRE_* */
};
#define TRE_CHAIN               (1u << 0)
#define TRE_IEOT                (1u << 9)       /* an event when done */
#define TRE_BEI                 (1u << 10)      /* ... but no interrupt for it */
#define TRE_TYPE_XFER           (2u << 16)
#define TRE_TYPE_COMMAND        (3u << 16)

struct event {
	uint64_t        xfer;           /* the address of the TRE that finished */
	uint16_t        len;            /* bytes moved (what a receive buffer got) */
	uint8_t         reserved1;
	uint8_t         code;
	uint16_t        reserved2;
	uint8_t         type;
	uint8_t         chid;
};

struct channel {
	const char *    name;
	uint8_t         id, ring_id, endpoint;  /* the channel, its event ring, the IPA's endpoint */
	bool            to_ipa, command, qmap, aggregate, close_eof;
	uint32_t        slots;          /* TREs in the ring, and buffers (a power of two; they fit one page: at most 1024) */
	uint32_t        tlv;            /* the endpoint's TLV FIFO: how many TREs may be outstanding (ipa_data-v4.11.c tlv_count) */
	uint32_t        buffer_size;    /* bytes per slot (a divisor or a multiple of the page size) */
	struct dma      tre_ring, event_ring;
	struct dma *    pages;          /* the buffers, slot by slot */
	uint32_t        page_count;
	uint32_t        next;           /* the next TRE to fill (counts up; the slot is next % slots) */
	uint32_t        done;           /* the next TRE whose completion is awaited (transmit) */
	uint32_t        events;         /* the next event to read (counts up) */
	bool            started;
	uint64_t        packets, bytes, dropped, errors;
	uint32_t        most;           /* the most events found at one asking */
	uint64_t        full;           /* askings that found every posted slot used: the hardware may have waited for us */
};

/*
 * The four: numbers from Linux's ipa_data-v4.11.c (channel, endpoint, TLV counts, which has
 * QMAP and aggregation). Rings here are smaller than Linux's; the buffers are a page for a receive
 * slot (the IPA aggregates into it) and 2 KB for a transmit slot (one packet and its header).
 */
static struct channel command = { "command", 5, 0, 7, true, true, false, false, false, 16, 20, 64 };
#define RECEIVE_BUFFER          16384           /* a page: the IPA aggregates into it */
static struct channel lan_rx = { "lan-rx", 14, 1, 9, false, false, false, true, false, 16, 9, RECEIVE_BUFFER };
static struct channel modem_tx = { "modem-tx", 2, 2, 2, true, false, true, false, false, 128, 16, 2048 };
/* 256 slots (4096 B ring, fits 16 KB page): matches Linux / ios-hyper #22 so bursts do not stall modem channels. */
static struct channel modem_rx = { "modem-rx", 7, 3, 16, false, false, true, true, true, 256, 9, RECEIVE_BUFFER };
static struct channel *channels[] = { &command, &lan_rx, &modem_tx, &modem_rx };
#define AGGR_LIMIT_KB           14              /* the IPA closes a receive buffer once this much is in it (leaves ~2 KB for next packet in 16 KB page) */
#define AGGR_TIME_TICKS         5               /* ... or after 5 ticks of the first pulse generator: 500 us (TIMERS_PULSE_GRAN_CFG gran 0 = 100 us) */

static bool ready;
static uint32_t trace_mode;                     /* 0: first 12 RX slots; 1: cap per-packet logs at 32; 2: log every packet */
static uint32_t mem_offset;                     /* the local memory's offset within the IPA's shared memory */
static struct dma table, zero;                  /* the tables' page (below) and a page of zeros */
static uint64_t qmap_v5_rx, qmap_v5_drop;       /* QMAPv5 next-header extension frames accepted / rejected */

static inline vm_offset_t
slot_virt(const struct channel *ch, uint32_t slot)
{
	uint64_t at = (uint64_t)slot * ch->buffer_size;

	return ch->pages[at / PAGE_SIZE].virt + at % PAGE_SIZE;
}

static inline uint64_t
slot_phys(const struct channel *ch, uint32_t slot)
{
	uint64_t at = (uint64_t)slot * ch->buffer_size;

	return ch->pages[at / PAGE_SIZE].phys + at % PAGE_SIZE;
}

static inline struct tre *
tre_at(const struct channel *ch, uint32_t index)
{
	return (struct tre *)(ch->tre_ring.virt + (index % ch->slots) * ELEMENT_SIZE);
}

static bool
channel_memory(struct channel *ch)
{
	uint64_t bytes = (uint64_t)ch->slots * ch->buffer_size;

	ch->page_count = (uint32_t)((bytes + PAGE_SIZE - 1) / PAGE_SIZE);
	ch->pages = kalloc_type(struct dma, ch->page_count, Z_WAITOK | Z_ZERO);
	if (ch->pages == NULL || !dma_page(&ch->tre_ring) || !dma_page(&ch->event_ring)) {
		return false;
	}
	for (uint32_t p = 0; p < ch->page_count; p++) {
		if (!dma_page(&ch->pages[p])) {
			return false;
		}
	}
	return true;
}

static void
gsi_error(const char *what)
{
	uint32_t log = gsi_rd(ERROR_LOG);

	printf("ipa: %s: GSI status %#x, error log %#x (code %u, type %u, EE %u, index %u, args %#x), global %#x, general %#x\n", what,
	    gsi_rd(GSI_STATUS), log, (log >> 12) & 0xf, (log >> 24) & 0xf, log >> 28, (log >> 19) & 0x1f, log & 0xfff,
	    gsi_rd(CNTXT_GLOB_IRQ_STTS), gsi_rd(CNTXT_GSI_IRQ_STTS));
	if (log != 0) {
		gsi_wr(ERROR_LOG, 0);
		gsi_wr(ERROR_LOG_CLR, ~0u);
	}
}

static inline uint32_t
channel_state(const struct channel *ch)
{
	return (gsi_rd(CH_CNTXT(ch->id, 0)) >> 20) & 0xf;
}

static inline uint32_t
event_ring_state(const struct channel *ch)
{
	return (gsi_rd(EV_CNTXT(ch->ring_id, 0)) >> 20) & 0xf;
}

/* A command to the GSI about a channel or an event ring; true once the state is `wanted` (within 50 ms). */
static bool
gsi_command(struct channel *ch, bool event, uint32_t opcode, uint32_t wanted)
{
	uint32_t state = 0, number = event ? ch->ring_id : ch->id;

	gsi_wr(event ? EV_CH_CMD : CH_CMD, number | opcode << 24);
	for (unsigned us = 0; us < 50000; us += 100) {
		state = event ? event_ring_state(ch) : channel_state(ch);
		if (state == wanted) {
			break;
		}
		delay_for_interval(100, NSEC_PER_USEC);
	}
	/* (the completion is also flagged as an interrupt source, masked: cleared) */
	gsi_wr(event ? CNTXT_SRC_EV_CH_IRQ_CLR : CNTXT_SRC_CH_IRQ_CLR, 1u << number);
	if (state != wanted) {
		printf("ipa: %s: command %#x on %s %u leaves it in state %u, not %u\n", ch->name, opcode, event ? "event ring" : "channel", number,
		    state, wanted);
		gsi_error(ch->name);
		return false;
	}
	return true;
}

/* As Linux's gsi_irq_setup(): interrupts, not MSIs; every source masked (nothing is handled here: the rings are polled). */
static void
gsi_interrupts_off(void)
{
	gsi_wr(CNTXT_INTSET, 1);
	gsi_wr(CNTXT_TYPE_IRQ_MSK, 0);
	gsi_wr(CNTXT_SRC_CH_IRQ_MSK, 0);
	gsi_wr(CNTXT_SRC_EV_CH_IRQ_MSK, 0);
	gsi_wr(CNTXT_GLOB_IRQ_EN, 0);
	gsi_wr(CNTXT_SRC_IEOB_IRQ_MSK, 0);
	gsi_wr(INTER_EE_SRC_CH_IRQ_MSK, 0);
	gsi_wr(INTER_EE_SRC_EV_CH_IRQ_MSK, 0);
	gsi_wr(CNTXT_GSI_IRQ_EN, 0);
}

/* As Linux's gsi_evt_ring_program() and gsi_channel_program(), for the GPI protocol. */
static bool
channel_setup(struct channel *ch)
{
	uint32_t e = ch->ring_id, c = ch->id, value;

	if (!gsi_command(ch, true, GSI_EVT_ALLOCATE, EV_STATE_ALLOCATED)) {
		return false;
	}
	gsi_wr(EV_CNTXT(e, 0), GSI_CHANNEL_TYPE_GPI | (ipa_v5 ? 1u << 7 : 1u << 16) /* INTYPE: interrupt, not MSI */ | ELEMENT_SIZE << 24);
	gsi_wr(EV_CNTXT(e, 1), ch->slots * ELEMENT_SIZE);
	gsi_wr(EV_CNTXT(e, 2), (uint32_t)ch->event_ring.phys);
	gsi_wr(EV_CNTXT(e, 3), (uint32_t)(ch->event_ring.phys >> 32));
	gsi_wr(EV_CNTXT(e, 8), 32 /* moderation: 1 ms at 32 kHz */ | 1u << 16 /* MODC */);
	for (unsigned n = 9; n <= 13; n++) {
		gsi_wr(EV_CNTXT(e, n), 0);              /* no MSI, no read pointer updates */
	}
	/* "the last processed event": the ring's last entry, as nothing has been processed */
	gsi_wr(EV_DOORBELL(e), (uint32_t)(ch->event_ring.phys + (ch->slots - 1) * ELEMENT_SIZE));

	if (!gsi_command(ch, false, GSI_CH_ALLOCATE, CH_STATE_ALLOCATED)) {
		return false;
	}
	gsi_wr(CH_CNTXT(c, 0), GSI_CHANNEL_TYPE_GPI | (ch->to_ipa ? 1u << (ipa_v5 ? 7 : 3) : 0) | (ipa_v5 ? 0 : e << 14) | ELEMENT_SIZE << 24);
	gsi_wr(CH_CNTXT(c, 1), (ch->slots * ELEMENT_SIZE) | (ipa_v5 ? e << 24 : 0));
	gsi_wr(CH_CNTXT(c, 2), (uint32_t)ch->tre_ring.phys);
	gsi_wr(CH_CNTXT(c, 3), (uint32_t)(ch->tre_ring.phys >> 32));
	/* QOS: the command channel gets the lowest round-robin weight and no escape buffer; the doorbell counts bytes */
	value = (ch->command ? 0xf : 0) | (ch->command ? 0 : 1u << 10 /* PREFETCH_MODE: escape buffer only */) | 1u << 24;
	gsi_wr(CH_QOS(c), value);
	/* the GPI scratch: the most outstanding TREs (in bytes), the threshold 2 TREs */
	gsi_wr(CH_SCRATCH(c, 0), (ch->tlv * ELEMENT_SIZE) << 16);
	gsi_wr(CH_SCRATCH(c, 1), (2 * ELEMENT_SIZE) << 16);
	gsi_wr(CH_SCRATCH(c, 2), 0);
	gsi_wr(CH_SCRATCH(c, 3), gsi_rd(CH_SCRATCH(c, 3)) & 0xffff);
	return true;
}

/* As Linux's ipa_endpoint_program() for IPA 4.11, with no checksum offload and no status. */
static void
endpoint_program(const struct channel *ch)
{
	uint32_t ep = ch->endpoint, value;

	/*
	 * Live Garnet ipc_logging/ipa_regs.log + ipam.ko ipareg_construct_endp_init_cfg_n (0xd306c):
	 *   IPA_ENDP_INIT_CFG_n_2  = 0xa (CS_OFFLOAD_EN=1 [2:1] | CS_METADATA_HDR_OFFSET=1 [6:3])
	 *   IPA_ENDP_INIT_CFG_n_18 = 0x2 (CS_OFFLOAD_EN=1 [2:1])
	 * Leaving EP 2 at 0 makes IPA v5.2's QMAP deaggregator treat the UL header as 4 B instead of 8 B,
	 * truncating every UL IP packet by 4 B and bouncing its 4 B tail as an exception to lan-rx (EP 11).
	 */
	value = 0;
	if (ipa_v5 && ipa_qmap_v5 && ch->qmap) {
		value = ch->to_ipa ? 0xau : 0x2u;
	}
	ipa_wr(ENDP_INIT_CFG(ep), value);
	ipa_wr(ENDP_INIT_NAT(ep), 0);                   /* NAT bypassed */
	value = 0;
	if (ch->qmap) {
		uint32_t hdr_len = (ipa_v5 && ipa_qmap_v5) ? 8u : 4u;

		value = hdr_len /* HDR_LEN */ | 1u << 6 /* HDR_OFST_METADATA_VALID, at 0 */;
		if (!ch->to_ipa) {
			/* where the IPA writes the mux id (byte 1) and the packet's length (bytes 2-3) of the header it makes */
			value |= 1u << 7 /* HDR_OFST_METADATA */ | 1u << 19 /* HDR_OFST_PKT_SIZE_VALID */ | 2u << 20 /* HDR_OFST_PKT_SIZE */;
		} else if (ipa_v5) {
			/* Live Garnet ipam.ko (ipc_ipa.log:1128.245409): ofst_pkt_size=2, ofst_pkt_size_valid=0 (HDR_2=0x200048 for QMAPv5) */
			value |= 2u << 20 /* HDR_OFST_PKT_SIZE */;
		}
	}
	ipa_wr(ENDP_INIT_HDR(ep), value);
	value = 0;
	if (ch->qmap) {
		value = 1 /* HDR_ENDIANNESS: big */;
		if (!ch->to_ipa) {
			value |= 1u << 1 /* HDR_TOTAL_LEN_OR_PAD_VALID */;
			value |= 1u << 3 /* HDR_PAYLOAD_LEN_INC_PADDING */;
			/* Live Garnet ep_reg + ipc_ipa.log:1129.107074: AP_MODEM_RX (ep 18) HDR_EXT=0x000b (pad_align=0) */
		} else if (ipa_v5) {
			/* Live Garnet ep_reg + ipc_ipa.log:1128.245415: AP_MODEM_TX (ep 2) HDR_EXT=0x080b (pad_align=2, inc_pad=1, pad_valid=1, BE) */
			value |= 1u << 1 | 1u << 3 | 2u << 10;
		}
	}
	ipa_wr(ENDP_INIT_HDR_EXT(ep), value);
	if (!ch->to_ipa) {
		ipa_wr(ENDP_INIT_HDR_METADATA_MASK(ep), ch->qmap ? 0xff000000 : 0);   /* the metadata's low byte, big-endian */
	} else {
		if (ipa_v5 && ch->qmap) {
			/* Extract byte 1 (mux_id) of the big-endian QMAP header for modem routing. */
			ipa_wr(ENDP_INIT_HDR_METADATA_MASK(ep), 0x00ff0000u);
		}
		/* the command endpoint moves its data to the LAN receive endpoint (DMA mode); live v5.2 ep 2 MODE=0xb0 (dst=11) */
		ipa_wr(ENDP_INIT_MODE(ep), ch->command ? (3u | (uint32_t)lan_rx.endpoint << 4) : (ipa_v5 ? ((uint32_t)lan_rx.endpoint << 4) : 0u));
	}
	if (!ch->to_ipa && ch->aggregate) {
		value = 1 /* AGGR_EN: aggregate */ | 4u << 2 /* AGGR_TYPE: generic */ | AGGR_LIMIT_KB << 5 | AGGR_TIME_TICKS << 12 |
		    (ch->close_eof ? 1u << 23 /* SW_EOF_ACTIVE */ : 0);
	} else if (ch->to_ipa && ch->qmap) {
		value = 2 /* AGGR_EN: deaggregate */ | 6u << 2 /* AGGR_TYPE: QCMAP */;
	} else {
		value = 0;
	}
	ipa_wr(ENDP_INIT_AGGR(ep), value);
	if (!ch->to_ipa) {
		ipa_wr(ENDP_INIT_HOL_BLOCK_EN(ep), 0);  /* no head-of-line blocking drops */
	} else {
		ipa_wr(ENDP_INIT_DEAGGR(ep), 0);
	}
	ipa_wr(ENDP_INIT_RSRC_GRP(ep), (ipa_v5 && !ch->to_ipa && ch->qmap) ? 1u : 0u); /* v5.2 AP_MODEM_RX uses DST_DL (1) */
	if (ch->to_ipa) {
		ipa_wr(ENDP_INIT_SEQ(ep), ch->command ? 0 /* DMA */ : 4 /* 2_PASS_SKIP_LAST_UC */);
	}
	ipa_wr(ENDP_STATUS(ep), 0);                     /* no status packets */
}

/* The TRE at `index` of the channel's ring, filled and written out; the doorbell is rung separately. */
static void
tre_fill(struct channel *ch, uint32_t index, uint64_t addr, uint16_t len_opcode, uint32_t flags)
{
	struct tre *t = tre_at(ch, index);

	t->addr = addr;
	t->len_opcode = len_opcode;
	t->reserved = 0;
	t->flags = flags;
	dma_sync((vm_offset_t)t, sizeof(*t));
}

static inline void
channel_doorbell(struct channel *ch)
{
	gsi_wr(CH_DOORBELL(ch->id), (uint32_t)(ch->tre_ring.phys + (ch->next % ch->slots) * ELEMENT_SIZE));
}

/*
 * The events the hardware has written since last time, each to `each`. The event ring's write
 * pointer is in its context register 4; the doorbell afterwards tells the hardware the last event
 * read, which makes room.
 */
static unsigned
channel_events(struct channel *ch, void (*each)(struct channel *, const struct event *, void *), void *context)
{
	uint32_t wp = gsi_rd(EV_CNTXT(ch->ring_id, 4)), base = (uint32_t)ch->event_ring.phys, index;
	unsigned n = 0;

	if (wp < base || wp >= base + ch->slots * ELEMENT_SIZE) {
		if (ch->errors++ == 0) {
			printf("ipa: %s: the event ring's write pointer %#x is outside the ring at %#x\n", ch->name, wp, base);
		}
		return 0;
	}
	index = (wp - base) / ELEMENT_SIZE;
	while (ch->events % ch->slots != index) {
		struct event *e = (struct event *)(ch->event_ring.virt + (ch->events % ch->slots) * ELEMENT_SIZE);

		dma_sync((vm_offset_t)e, sizeof(*e));
		each(ch, e, context);
		ch->events++;
		n++;
	}
	if (n > ch->most) {
		ch->most = n;
	}
	if (n >= ch->slots - 1) {
		ch->full++;
	}
	if (n != 0) {
		gsi_wr(EV_DOORBELL(ch->ring_id), (uint32_t)(ch->event_ring.phys + ((ch->events - 1) % ch->slots) * ELEMENT_SIZE));
		if (!ch->to_ipa) {
			channel_doorbell(ch);           /* batch RX replenishment doorbell once per event drain */
		}
	}
	return n;
}

/* ---- immediate commands ------------------------------------------------------------------------- */

#define IPA_CMD_IP_V4_FILTER_INIT 0x3
#define IPA_CMD_IP_V6_FILTER_INIT 0x4
#define IPA_CMD_IP_V4_ROUTING_INIT 0x7
#define IPA_CMD_IP_V6_ROUTING_INIT 0x8
#define IPA_CMD_HDR_INIT_LOCAL  0x9
#define IPA_CMD_DMA_SHARED_MEM  0x13

struct command_done {
	uint64_t        tre;
	bool            done;
	uint8_t         code;
};

static void
command_event(__unused struct channel *ch, const struct event *e, void *context)
{
	struct command_done *waiting = context;

	if (e->xfer == waiting->tre) {
		waiting->done = true;
		waiting->code = e->code;
	}
	command.done++;
}

/* One immediate command, waited for (up to 200 ms). The payload is copied into the slot's buffer. */
static bool
ipa_command(const char *what, uint8_t opcode, const void *payload, size_t size)
{
	uint32_t slot = command.next % command.slots;
	struct command_done waiting = { .tre = command.tre_ring.phys + slot * ELEMENT_SIZE };

	if (size > command.buffer_size || command.next - command.done >= command.slots - 1) {
		return false;
	}
	memcpy((void *)slot_virt(&command, slot), payload, size);
	dma_sync(slot_virt(&command, slot), size);
	tre_fill(&command, command.next, slot_phys(&command, slot), opcode, TRE_TYPE_COMMAND | TRE_IEOT);
	command.next++;
	channel_doorbell(&command);
	for (unsigned us = 0; us < 200000 && !waiting.done; us += 200) {
		channel_events(&command, command_event, &waiting);
		if (!waiting.done) {
			delay_for_interval(200, NSEC_PER_USEC);
		}
	}
	if (!waiting.done) {
		printf("ipa: the command %s (opcode %#x) is not answered in 200 ms; channel state %u\n", what, opcode, channel_state(&command));
		gsi_error(what);
		return false;
	}
	if (trace_mode != 0) {
		printf("ipa: the command %s (opcode %#x) done, code %u\n", what, opcode, waiting.code);
	}
	return true;
}

/*
 * The tables, as Linux's ipa_table_init() lays them out in one buffer: a "zero rule" (8 bytes of
 * zero, which every table entry points at until somebody installs a rule), then the filter
 * table's bitmap of the endpoints that filter (bit n+1 for endpoint n: 2, 5 and 8 -- our modem
 * transmit endpoint and two of the modem's), then as many entries as the longest table (15: the
 * route tables' size, 0x78 bytes), each the zero rule's address. The filter table is the bitmap
 * and 3 entries from offset 8; a route table the 15 entries from offset 16.
 *
 * The IPA's local memory, in the layout the modem driver zeroed (Android's ipa_4_11_mem_part,
 * the same offsets as Linux's ipa_mem_local_data for these): IPv4 filter hashed 0x288, not
 * hashed 0x308, IPv6 0x388/0x408; IPv4 route 0x488/0x508, IPv6 0x588/0x608; the modem's and our
 * headers 0x688, 0x440 bytes in all.
 */
/*
 * IPA v5.2 (Garnet SM7435, hw_type_index = 23, platform_type = 1 MSM) filter bitmap and empty-rule
 * encoding extracted directly from live /vendor_dlkm/lib/modules/ipam.ko:
 *   - ipa_init_ep_flt_bitmap (0x6db80) + ipa3_ep_mapping[23]: endpoints {0, 1, 2, 3, 5, 7, 10}
 *     -> bitmap 0x4af (7 endpoints -> 8 u64 words = 64 B, fits 0x78 B SRAM slot; unshifted on v5.x
 *     per ipa_fltrt_create_flt_bitmap_v5_0).
 *   - ipahal_flt_generate_empty_img (0xd71bc) / ipahal_rt_generate_empty_img (0xd6b9c) /
 *     ipahal_fltrt_allocate_hw_tbl_imgs (0xd7920) -> ipa_fltrt_create_tbl_addr(is_sys=0, 0x1000)
 *     = ((0x1000 >> 3) << 7) | 1 = 0x10001 (local SRAM empty rule; mpss.c zeroes 0x288..0x3fe8).
 */
#define IPA_V52_FILTERED_EPS    0x4afull        /* {0, 1, 2, 3, 5, 7, 10} */
#define IPA_V5_EMPTY_LCL_ADDR   ((((uint64_t)0x1000u) >> 3) << 7 | 1ull)
#define FILTERED_ENDPOINTS      (ipa_v5 ? IPA_V52_FILTERED_EPS : ((1ull << 2) | (1ull << 5) | (1ull << 8)))
#define FILTER_ENTRIES          (ipa_v5 ? 8u : 4u)      /* the bitmap and one per filtering endpoint */
#define ROUTE_ENTRIES           (ipa_v5 ? 19u : 15u)

static void
table_image_build(uint64_t *t, uint64_t zero_phys)
{
	uint64_t empty = ipa_v5 ? IPA_V5_EMPTY_LCL_ADDR : zero_phys;

	t[0] = 0;                                       /* the zero rule (v4.11 DDR target) */
	t[1] = ipa_v5 ? FILTERED_ENDPOINTS : (FILTERED_ENDPOINTS << 1); /* v5 drops leading global-filter bit */
	for (unsigned n = 0; n < ROUTE_ENTRIES; n++) {
		t[2 + n] = empty;
	}
}

static bool
table_init(const char *what, uint8_t opcode, bool filter, uint32_t hashed_offset, uint32_t offset)
{
	struct {
		uint64_t hash_rules_addr, flags, nhash_rules_addr;
	} payload;
	uint32_t entries = filter ? FILTER_ENTRIES : ROUTE_ENTRIES, size = entries * 8;
	uint64_t source = table.phys + (filter ? 8 : 16);

	payload.hash_rules_addr = source;
	payload.nhash_rules_addr = source;
	payload.flags = (uint64_t)size | (uint64_t)(mem_offset + hashed_offset) << 12 | (uint64_t)size << 28 |
	    (uint64_t)(mem_offset + offset) << 40;
	return ipa_command(what, opcode, &payload, sizeof(payload));
}

static bool
tables_setup(void)
{
	uint64_t *t = (uint64_t *)table.virt;
	struct {
		uint64_t hdr_table_addr;
		uint32_t flags, reserved;
	} headers;

	table_image_build(t, table.phys);
	dma_sync(table.virt, (2 + ROUTE_ENTRIES) * 8);
	if (ipa_v5) {
		printf("ipa: v5.2 tables: flt_bmap %#llx (%u entries, %u B), rt (%u entries, %u B), empty %#llx\n",
		    (unsigned long long)t[1], FILTER_ENTRIES, FILTER_ENTRIES * 8u,
		    ROUTE_ENTRIES, ROUTE_ENTRIES * 8u, (unsigned long long)t[2]);
	}
	if (!table_init("IPv4 route table init", IPA_CMD_IP_V4_ROUTING_INIT, false, 0x488, ipa_v5 ? 0x528 : 0x508) ||
	    !table_init("IPv6 route table init", IPA_CMD_IP_V6_ROUTING_INIT, false, ipa_v5 ? 0x5c8 : 0x588, ipa_v5 ? 0x668 : 0x608) ||
	    !table_init("IPv4 filter table init", IPA_CMD_IP_V4_FILTER_INIT, true, 0x288, 0x308) ||
	    !table_init("IPv6 filter table init", IPA_CMD_IP_V6_FILTER_INIT, true, 0x388, 0x408)) {
		return false;
	}
	headers.hdr_table_addr = zero.phys;
	headers.flags = (ipa_v5 ? 0x420u : 0x440u) | (mem_offset + (ipa_v5 ? 0x708u : 0x688u)) << 12;
	headers.reserved = 0;
	if (!ipa_command("header table init", IPA_CMD_HDR_INIT_LOCAL, &headers, sizeof(headers))) {
		return false;
	}
	ipa_wr(IPA_FILT_ROUT_HASH_FLUSH, ipa_v5 ? 0x11 : 0x1111);      /* the hashed tables' caches, flushed */
	if (ipa_v5) {
		ipa_wr(IPA_FILT_ROUT_HASH_FLUSH, 0);                    /* IPA v5: clear flush strobe after dsb sy */
	}
	return true;
}

/* ---- receiving and sending ---------------------------------------------------------------------- */

/* A receive slot handed to the hardware (one TRE for the whole buffer). */
static void
receive_post(struct channel *ch, uint32_t slot)
{
	tre_fill(ch, ch->next, slot_phys(ch, slot), (uint16_t)(ch->buffer_size > 0xffff ? 0xffff : ch->buffer_size), TRE_TYPE_XFER | TRE_IEOT);
	ch->next++;
}

static void transmit_event(struct channel *ch, const struct event *e, __unused void *context);

/* A frame already in QMAP (its header included) to the modem; with ipa_lock held (the poll's). */
static bool
transmit_raw(const uint8_t *frame, size_t length)
{
	struct channel *ch = &modem_tx;
	uint32_t slot;

	if (!ready || length == 0 || length > ch->buffer_size) {
		return false;
	}
	channel_events(ch, transmit_event, NULL);
	if (ch->next - ch->done >= ch->slots - 1) {
		ch->dropped++;
		return false;
	}
	slot = ch->next % ch->slots;
	memcpy((void *)slot_virt(ch, slot), frame, length);
	dma_sync(slot_virt(ch, slot), length);
	tre_fill(ch, ch->next, slot_phys(ch, slot), (uint16_t)length, TRE_TYPE_XFER | TRE_IEOT | TRE_BEI);
	ch->next++;
	channel_doorbell(ch);
	return true;
}

struct receive_context {
	void            (*receive)(uint8_t mux, const uint8_t *packet, size_t length);
	unsigned        packets;
};

#define QMAP_HDR_LEN            4u
#define QMAP_V5_CSUM_LEN        4u
#define QMAP_V5_CSUM_TYPE       2u
#define QMAP_NEXT_HEADER        0x40u
#define QMAP_CONTROL            0x80u

/*
 * Parse a QMAPv1 or QMAPv5 (4-byte checksum extension when NEXT_HEADER=0x40 is set) buffer from
 * the modem. Matches k90-port@28abbda: pkt_len excludes the base and extension headers and includes
 * trailing padding. Unsupported next-header types, control+next-header, and truncated frames stop
 * parsing safely (counted in *v5_drops).
 */
static void
qmap_rx_parse(const char *who, const uint8_t *buffer, uint32_t length,
    void (*receive)(uint8_t mux, const uint8_t *packet, size_t length),
    void (*send_cmd_ack)(const uint8_t *frame, size_t frame_len, uint8_t cmd_name),
    uint64_t *packets, unsigned *out_packets, uint64_t *v5_rx, uint64_t *v5_drops)
{
	for (uint32_t at = 0; length - at >= QMAP_HDR_LEN;) {
		uint32_t base = at;
		uint8_t pad_cd = buffer[at], mux = buffer[at + 1];
		uint32_t pad = pad_cd & 0x3fu;
		bool cmd = (pad_cd & QMAP_CONTROL) != 0;
		bool next_hdr = (pad_cd & QMAP_NEXT_HEADER) != 0;
		uint32_t packet = (uint32_t)buffer[at + 2] << 8 | buffer[at + 3];

		at += QMAP_HDR_LEN;
		if (next_hdr) {
			/* Live Garnet rmnet_core.ko rmnet_map_process_next_hdr_packet (0xcf5c): (byte0 >> 1) & 0x7f == 2 (0x04 or 0x05). */
			if (cmd || length - at < QMAP_V5_CSUM_LEN || packet <= pad ||
			    ((buffer[at] >> 1) & 0x7fu) != QMAP_V5_CSUM_TYPE) {
				if (v5_drops != NULL) {
					(*v5_drops)++;
				}
				if (trace_mode != 0) {
					printf("ipa: %s: QMAPv5 drop at %u/%u: pad_cd %#x mux %u len %u ext0 %#x\n",
					    who, base, length, pad_cd, mux, packet, length - at > 0 ? buffer[at] : 0);
				}
				break;
			}
			at += QMAP_V5_CSUM_LEN; /* checksum verified by BSD stack */
			if (v5_rx != NULL) {
				(*v5_rx)++;
			}
		}
		if (packet == 0 || length - at < packet || pad >= packet) {
			if (next_hdr && v5_drops != NULL) {
				(*v5_drops)++;
			}
			break;
		}
		if (!cmd) {
			if (packets != NULL) {
				(*packets)++;
			}
			if (out_packets != NULL) {
				(*out_packets)++;
			}
			if (receive != NULL) {
				receive(mux, buffer + at, packet - pad);
			}
		} else {
			/*
			 * A QMAP command from the modem (flow control etc.): log it and ACK requests
			 * (command type 0 -> 1), as Linux's rmnet_map_send_ack() and ios-hyper do.
			 */
			const uint8_t *c = buffer + at;

			printf("ipa: %s: QMAP COMMAND on mux %u, %u bytes: name %u, type %u; %02x %02x %02x %02x %02x %02x %02x %02x\n",
			    who, mux, packet, packet >= 1 ? c[0] : 0, packet >= 2 ? c[1] & 3 : 0, packet > 0 ? c[0] : 0,
			    packet > 1 ? c[1] : 0, packet > 2 ? c[2] : 0, packet > 3 ? c[3] : 0, packet > 4 ? c[4] : 0,
			    packet > 5 ? c[5] : 0, packet > 6 ? c[6] : 0, packet > 7 ? c[7] : 0);
			if (packet >= 2 && (c[1] & 3) == 0 && QMAP_HDR_LEN + packet <= 256 && send_cmd_ack != NULL) {
				send_cmd_ack(buffer + base, QMAP_HDR_LEN + packet, c[0]);
			}
		}
		at += packet;
	}
}

static void
qmap_cmd_ack_send(const uint8_t *frame, size_t frame_len, uint8_t cmd_name)
{
	uint8_t ack[256];
	bool sent;

	memcpy(ack, frame, frame_len);
	ack[QMAP_HDR_LEN + 1] = (uint8_t)((ack[QMAP_HDR_LEN + 1] & ~3u) | 1u);
	lck_mtx_lock(&ipa_tx_lock);             /* lock order: ipa_rx_lock (held by poll) -> ipa_tx_lock */
	sent = transmit_raw(ack, frame_len);
	lck_mtx_unlock(&ipa_tx_lock);
	printf("ipa: %s: QMAP command %u acknowledged: %s\n", modem_rx.name, cmd_name,
	    sent ? "sent" : "NOT SENT");
}

/* A receive buffer is full (or closed): the QMAP packets in it, one by one; then the slot is posted again. */
static void
receive_event(struct channel *ch, const struct event *e, void *context)
{
	struct receive_context *rc = context;
	/* (the place in 64 bits, checked before it is cut to 32: an address far above the ring is not a slot inside it) */
	uint64_t place = e->xfer >= ch->tre_ring.phys ? (e->xfer - ch->tre_ring.phys) / ELEMENT_SIZE : UINT64_MAX;
	uint32_t slot = place < ch->slots ? (uint32_t)place : UINT32_MAX, length = e->len;
	const uint8_t *buffer;

	if (slot >= ch->slots) {
		if (ch->errors++ < 4) {
			printf("ipa: %s: an event for TRE %#llx, outside the ring at %#llx\n", ch->name, e->xfer, ch->tre_ring.phys);
		}
		return;
	}
	/* receives complete in order; ch->done is the next expected slot, ch->next the next to post (slots-1 ahead) */
	if (slot != ch->done % ch->slots) {
		if (ch->errors++ < 4) {
			printf("ipa: %s: slot %u finished while slot %u was expected\n", ch->name, slot, ch->done % ch->slots);
		}
	}
	ch->done++;
	buffer = (const uint8_t *)slot_virt(ch, slot);
	if (length > ch->buffer_size) {
		length = ch->buffer_size;
	}
	dma_sync((vm_offset_t)buffer, length);
	ch->bytes += length;
	if (trace_mode >= 2 || (trace_mode == 1 && ch->done <= 32) || (trace_mode == 0 && ch->done <= 12)) {
		printf("ipa: %s: slot %u: %u bytes (code %u, hdr %02x %02x %02x %02x, body %02x %02x %02x %02x, ev rp %#x wp %#x)\n",
		    ch->name, slot, length, e->code,
		    length > 0 ? buffer[0] : 0, length > 1 ? buffer[1] : 0, length > 2 ? buffer[2] : 0, length > 3 ? buffer[3] : 0,
		    length > 4 ? buffer[4] : 0, length > 5 ? buffer[5] : 0, length > 6 ? buffer[6] : 0, length > 7 ? buffer[7] : 0,
		    gsi_rd(EV_CNTXT(ch->ring_id, 4)), gsi_rd(EV_CNTXT(ch->ring_id, 6)));
	}
	if (ch->qmap) {
		qmap_rx_parse(ch->name, buffer, length, rc->receive, qmap_cmd_ack_send,
		    &ch->packets, &rc->packets, &qmap_v5_rx, &qmap_v5_drop);
	} else {
		ch->packets++;                          /* the LAN endpoint: looked at, dropped */
	}
	/* the slot posted again -- doorbell is rung once per drained batch at the end of channel_events() */
	receive_post(ch, ch->next % ch->slots);
}

static void
transmit_event(struct channel *ch, const struct event *e, __unused void *context)
{
	uint64_t place = e->xfer >= ch->tre_ring.phys ? (e->xfer - ch->tre_ring.phys) / ELEMENT_SIZE : UINT64_MAX;
	uint32_t slot = place < ch->slots ? (uint32_t)place : UINT32_MAX;

	if (slot != ch->done % ch->slots && ch->errors++ < 4) {
		printf("ipa: %s: slot %u finished while slot %u was expected (code %u)\n", ch->name, slot, ch->done % ch->slots, e->code);
	}
	ch->done++;
}

/*
 * Build a QMAPv1 (4 B) or QMAPv5 (8 B with 4-byte checksum extension + 4-byte alignment padding)
 * uplink frame. Matches live Garnet rmnet_core.ko rmnet_map_add_map_header (0xc2b0) and
 * IPA_ENDP_INIT_HDR_EXT_n_2 = 0x80b (HDR_PAD_TO_ALIGNMENT = 2 -> 4 B, HDR_PAYLOAD_LEN_INC_PADDING = 1).
 */
static size_t
qmap_tx_frame(uint8_t *buffer, uint8_t mux, const void *packet, size_t length, bool qmap_v5)
{
	if (qmap_v5) {
		size_t pad = (4u - (length & 3u)) & 3u;
		size_t pkt_len = length + pad;

		buffer[0] = (uint8_t)(QMAP_NEXT_HEADER | pad);
		buffer[1] = mux;
		buffer[2] = (uint8_t)(pkt_len >> 8);
		buffer[3] = (uint8_t)pkt_len;
		buffer[4] = (uint8_t)(QMAP_V5_CSUM_TYPE << 1);
		buffer[5] = 0;
		buffer[6] = 0;
		buffer[7] = 0;
		memcpy(buffer + QMAP_HDR_LEN + QMAP_V5_CSUM_LEN, packet, length);
		if (pad > 0) {
			memset(buffer + QMAP_HDR_LEN + QMAP_V5_CSUM_LEN + length, 0, pad);
		}
		return QMAP_HDR_LEN + QMAP_V5_CSUM_LEN + pkt_len;
	}
	buffer[0] = 0;                                  /* no pad, not a command */
	buffer[1] = mux;
	buffer[2] = (uint8_t)(length >> 8);
	buffer[3] = (uint8_t)length;
	memcpy(buffer + QMAP_HDR_LEN, packet, length);
	return QMAP_HDR_LEN + length;
}

bool
hakios_ipa_transmit(uint8_t mux, const void *packet, size_t length)
{
	struct channel *ch = &modem_tx;
	uint32_t slot;
	uint8_t *buffer;
	bool qmap_v5 = ipa_v5 && ipa_qmap_v5;
	size_t pad = qmap_v5 ? ((4u - (length & 3u)) & 3u) : 0u;
	size_t frame_len = (qmap_v5 ? (QMAP_HDR_LEN + QMAP_V5_CSUM_LEN) : QMAP_HDR_LEN) + length + pad;

	if (!ready || length == 0 || frame_len > ch->buffer_size) {
		return false;
	}
	lck_mtx_lock(&ipa_tx_lock);
	if (!ready) {
		lck_mtx_unlock(&ipa_tx_lock);   /* (stopped while this waited for the lock) */
		return false;
	}
	channel_events(ch, transmit_event, NULL);
	if (ch->next - ch->done >= ch->slots - 1) {     /* one slot always left free: write==read means empty */
		ch->dropped++;
		lck_mtx_unlock(&ipa_tx_lock);
		return false;
	}
	slot = ch->next % ch->slots;
	buffer = (uint8_t *)slot_virt(ch, slot);
	frame_len = qmap_tx_frame(buffer, mux, packet, length, qmap_v5);
	dma_sync((vm_offset_t)buffer, frame_len);
	tre_fill(ch, ch->next, slot_phys(ch, slot), (uint16_t)frame_len, TRE_TYPE_XFER | TRE_IEOT | TRE_BEI);
	ch->next++;
	channel_doorbell(ch);
	ch->packets++;
	ch->bytes += length;
	if (trace_mode >= 2 || (trace_mode == 1 && ch->packets <= 32)) {
		printf("ipa: %s: slot %u: %zu bytes on mux %u (hdr %02x %02x %02x %02x, ch rp %#x wp %#x, ev rp %#x wp %#x, drop %llu)\n",
		    ch->name, slot, length, mux, buffer[0], buffer[1], buffer[2], buffer[3],
		    gsi_rd(CH_CNTXT(ch->id, 4)), gsi_rd(CH_CNTXT(ch->id, 6)),
		    gsi_rd(EV_CNTXT(ch->ring_id, 4)), gsi_rd(EV_CNTXT(ch->ring_id, 6)), ch->dropped);
	}
	lck_mtx_unlock(&ipa_tx_lock);
	return true;
}

unsigned
hakios_ipa_poll(void (*receive)(uint8_t mux, const uint8_t *packet, size_t length))
{
	struct receive_context rc = { receive, 0 };

	if (!ready) {
		return 0;
	}
	lck_mtx_lock(&ipa_rx_lock);
	if (!ready) {
		lck_mtx_unlock(&ipa_rx_lock);   /* (stopped while this waited for the lock) */
		return 0;
	}
	channel_events(&modem_rx, receive_event, &rc);
	channel_events(&lan_rx, receive_event, &rc);
	lck_mtx_unlock(&ipa_rx_lock);
	lck_mtx_lock(&ipa_tx_lock);
	if (ready) {
		channel_events(&modem_tx, transmit_event, NULL);
	}
	lck_mtx_unlock(&ipa_tx_lock);
	return rc.packets;
}

void
hakios_ipa_modem_endpoints(uint32_t *to_modem, uint32_t *from_modem)
{
	const struct hakios_board *board = hakios_board();
	bool v5 = ipa_v5 || (board != NULL && board->ipa.version >= 50);

	*to_modem = v5 ? 2 : modem_tx.endpoint;
	*from_modem = v5 ? 18 : modem_rx.endpoint;
}

bool
hakios_ipa_data_ready(void)
{
	return ready;
}

void
hakios_ipa_data_stop(bool leaving)
{
	if (!ready) {
		return;
	}
	if (leaving) {
		ready = false;
		return;
	}
	lck_mtx_lock(&ipa_rx_lock);     /* (a poll or a send under way finishes first; order: rx -> tx) */
	lck_mtx_lock(&ipa_tx_lock);
	ready = false;
	lck_mtx_unlock(&ipa_tx_lock);
	lck_mtx_unlock(&ipa_rx_lock);
	printf("ipa: the data path is stopped: nothing more is sent or looked for\n");
}

/*
 * The channels' states are the GSI's registers: looked at only while the data path is up, under the lock
 * hakios_ipa_data_stop() takes, since en1's poll goes on asking for this line after the IPA's clock is off.
 */
void
hakios_ipa_status(char *to, size_t size)
{
	bool locked = ready;            /* (stopped: no lock, as on the way out, where none may be taken) */
	int length;

	if (locked) {
		lck_mtx_lock(&ipa_rx_lock);
		lck_mtx_lock(&ipa_tx_lock);
	}
	length = snprintf(to, size, "to the modem %llu packets (%llu bytes, %llu dropped), from it %llu (%llu bytes, qmapv5 %llu/%llu drop), "
	    "%llu to the LAN endpoint; errors %llu/%llu/%llu", modem_tx.packets, modem_tx.bytes, modem_tx.dropped, modem_rx.packets,
	    modem_rx.bytes, qmap_v5_rx, qmap_v5_drop, lan_rx.packets, modem_tx.errors, modem_rx.errors, lan_rx.errors);
	if (length >= 0 && (size_t)length < size) {
		if (locked && ready) {
			snprintf(to + length, size - (size_t)length, "; channels %u/%u/%u/%u", channel_state(&command),
			    channel_state(&lan_rx), channel_state(&modem_tx), channel_state(&modem_rx));
		} else {
			snprintf(to + length, size - (size_t)length, "; the data path is stopped");
		}
	}
	if (locked) {
		lck_mtx_unlock(&ipa_tx_lock);
		lck_mtx_unlock(&ipa_rx_lock);
	}
}

static int
ring_word(char *to, size_t size, uint32_t value, uint64_t base, uint32_t slots)
{
	uint32_t low = (uint32_t)base;

	if (value >= low && value < low + slots * ELEMENT_SIZE) {
		return snprintf(to, size, " %u", (value - low) / ELEMENT_SIZE);
	}
	return snprintf(to, size, " %#x", value);
}

static size_t
ring_line(char *to, size_t size, struct channel *ch)
{
	int n = snprintf(to, size, "%s: next %u done %u events %u; ch", ch->name, ch->next, ch->done, ch->events);
	size_t at = n > 0 ? (size_t)n : 0;

	for (unsigned w = 4; w < 8 && at < size; w++) {
		n = ring_word(to + at, size - at, gsi_rd(CH_CNTXT(ch->id, w)), ch->tre_ring.phys, ch->slots);
		at += n > 0 ? (size_t)n : 0;
	}
	if (at < size) {
		n = snprintf(to + at, size - at, "; ev");
		at += n > 0 ? (size_t)n : 0;
	}
	for (unsigned w = 4; w < 8 && at < size; w++) {
		n = ring_word(to + at, size - at, gsi_rd(EV_CNTXT(ch->ring_id, w)), ch->event_ring.phys, ch->slots);
		at += n > 0 ? (size_t)n : 0;
	}
	return at < size ? at : size;
}

void
hakios_ipa_rings(char *to, size_t size)
{
	size_t at;

	lck_mtx_lock(&ipa_rx_lock);
	lck_mtx_lock(&ipa_tx_lock);
	if (!ready) {
		lck_mtx_unlock(&ipa_tx_lock);
		lck_mtx_unlock(&ipa_rx_lock);
		snprintf(to, size, "the data path is stopped");
		return;
	}
	at = ring_line(to, size, &modem_rx);
	if (at + 4 < size) {
		snprintf(to + at, size - at, " | ");
		at += 3;
		at += ring_line(to + at, size - at, &modem_tx);
	}
	if (at < size) {
		snprintf(to + at, size - at, " | GSI status %#x | rx: at most %u of %u at once, full %llu times", gsi_rd(GSI_STATUS),
		    modem_rx.most, modem_rx.slots - 1, modem_rx.full);
	}
	lck_mtx_unlock(&ipa_tx_lock);
	lck_mtx_unlock(&ipa_rx_lock);
}

/* GSI 5.x modem execution environment (EE 1) sits 0x12000 past EE 0. Read-only crash diagnostic. */
#define GSI_EE1_OFF             0x12000u
#define GSI_EE1_CHANNELS        20u

void
hakios_ipa_modem_crashed(void)
{
	char line[400];

	if (!ipa_v5 || !ready) {
		return;
	}
	hakios_ipa_status(line, sizeof(line));
	printf("ipa: crash of the modem: %s\n", line);
	hakios_ipa_rings(line, sizeof(line));
	printf("ipa: crash of the modem: rings: %s\n", line);
	lck_mtx_lock(&ipa_rx_lock);
	lck_mtx_lock(&ipa_tx_lock);
	if (!ready) {
		lck_mtx_unlock(&ipa_tx_lock);
		lck_mtx_unlock(&ipa_rx_lock);
		return;
	}
	printf("ipa: crash of the modem: GSI EE0: status %#x glob %#x gsi %#x err %#x; EE1: status %#x glob %#x gsi %#x err %#x ch_cmd %#x ev_cmd %#x\n",
	    gsi_rd(GSI_STATUS), gsi_rd(CNTXT_GLOB_IRQ_STTS), gsi_rd(CNTXT_GSI_IRQ_STTS), gsi_rd(ERROR_LOG),
	    gsi_rd(GSI_STATUS + GSI_EE1_OFF), gsi_rd(CNTXT_GLOB_IRQ_STTS + GSI_EE1_OFF), gsi_rd(CNTXT_GSI_IRQ_STTS + GSI_EE1_OFF),
	    gsi_rd(ERROR_LOG + GSI_EE1_OFF), gsi_rd(CH_CMD + GSI_EE1_OFF), gsi_rd(EV_CH_CMD + GSI_EE1_OFF));
	for (unsigned c = 0; c < GSI_EE1_CHANNELS; c++) {
		uint32_t channel = gsi_rd(CH_CNTXT(c, 0) + GSI_EE1_OFF), ring = gsi_rd(EV_CNTXT(c, 0) + GSI_EE1_OFF);

		if (((channel >> 20) & 0xf) != 0) {
			printf("ipa: crash of the modem: EE1 ch %u: state %u (%#x) ring %#x rd %#x wr %#x\n", c,
			    (channel >> 20) & 0xf, channel, gsi_rd(CH_CNTXT(c, 1) + GSI_EE1_OFF), gsi_rd(CH_CNTXT(c, 4) + GSI_EE1_OFF),
			    gsi_rd(CH_CNTXT(c, 6) + GSI_EE1_OFF));
		}
		if (((ring >> 20) & 0xf) != 0) {
			printf("ipa: crash of the modem: EE1 ev %u: state %u (%#x) rd %#x wr %#x\n", c,
			    (ring >> 20) & 0xf, ring, gsi_rd(EV_CNTXT(c, 4) + GSI_EE1_OFF), gsi_rd(EV_CNTXT(c, 6) + GSI_EE1_OFF));
		}
	}
	lck_mtx_unlock(&ipa_tx_lock);
	lck_mtx_unlock(&ipa_rx_lock);
}

/* ---- setting up ---------------------------------------------------------------------------------- */

bool
hakios_ipa_data_setup(void)
{
	uint32_t status, shared;
	char line[256];

	if (ready) {
		return true;
	}
	{
		const struct hakios_board *board = hakios_board();
		bool v5_default = ipa_v5 || (board != NULL && board->ipa.version >= 50);
		uint32_t off = 0, qmap_ver = v5_default ? 9u : 5u;

		if (PE_parse_boot_argn("modem_ipa_data_off", &off, sizeof(off)) && off != 0) {
			printf("ipa: no data path (modem_ipa_data_off)\n");
			return false;
		}
		PE_parse_boot_argn("modem_ipa_data_trace", &off, sizeof(off));
		trace_mode = off;
		PE_parse_boot_argn("modem_wda_qmap", &qmap_ver, sizeof(qmap_ver));
		ipa_qmap_v5 = (qmap_ver == 9);
	}
	if (PAGE_SIZE != RECEIVE_BUFFER) {
		printf("ipa: pages of %lu bytes, not %u: no data path\n", (unsigned long)PAGE_SIZE, RECEIVE_BUFFER);
		return false;
	}
	if (ipa_regs == 0) {
		const struct hakios_board *board = hakios_board();

		if (board != NULL && board->ipa.version != 0) {
			ipa_v5 = board->ipa.version >= 50;
			if (board->ipa.regs != 0) ipa_regs_phys = board->ipa.regs;
			if (board->ipa.gsi_base != 0) gsi_phys = board->ipa.gsi_base;
			if (ipa_v5) {
				command.id = 6; command.endpoint = 9;
				lan_rx.id = 7; lan_rx.endpoint = 11;
				modem_tx.id = 5; modem_tx.endpoint = 2; modem_tx.tlv = 25;
				modem_rx.id = 9; modem_rx.endpoint = 18;
			}
		}
		PE_parse_boot_argn("soc_ipa_base", &ipa_regs_phys, sizeof(ipa_regs_phys));
		PE_parse_boot_argn("soc_gsi_base", &gsi_phys, sizeof(gsi_phys));
		ipa_regs = ml_io_map(ipa_regs_phys, IPA_REGS_SIZE);
		gsi_regs = ml_io_map(gsi_phys + GSI_FROM, GSI_SIZE);
	}
	if (ipa_regs == 0 || gsi_regs == 0) {
		printf("ipa: the registers cannot be mapped: no data path\n");
		return false;
	}
	status = gsi_rd(GSI_STATUS);
	shared = ipa_rd(IPA_SHARED_MEM_SIZE);
	mem_offset = 8 * (shared >> 16);
	if ((status & 1) == 0) {
		printf("ipa: the GSI is not enabled (status %#x): no data path\n", status);
		return false;
	}
	if (!dma_page(&table) || !dma_page(&zero)) {
		printf("ipa: no memory for the tables: no data path\n");
		return false;
	}
	for (unsigned n = 0; n < 4; n++) {
		if (!channel_memory(channels[n])) {
			printf("ipa: no memory for the %s channel: no data path\n", channels[n]->name);
			return false;
		}
	}
	printf("ipa: setting up this processor's data path: GSI status %#x, local memory at %#x; rings and buffers in DDR from %#llx "
	    "(the tables at %#llx)\n", status, mem_offset, modem_rx.pages[0].phys, table.phys);
	gsi_interrupts_off();
	for (unsigned n = 0; n < 4; n++) {
		struct channel *ch = channels[n];

		if (!channel_setup(ch)) {
			printf("ipa: the %s channel (%u, event ring %u) cannot be set up: no data path\n", ch->name, ch->id, ch->ring_id);
			return false;
		}
		endpoint_program(ch);
	}
	for (unsigned n = 0; n < 4; n++) {
		struct channel *ch = channels[n];

		if (!gsi_command(ch, false, GSI_CH_START, CH_STATE_STARTED)) {
			printf("ipa: the %s channel does not start: no data path\n", ch->name);
			return false;
		}
		ch->started = true;
		if (!ch->to_ipa) {
			/* one short of the ring: the doorbell is the write pointer, and writing it level with
			 * the read pointer (base) would mean "empty", not "full" */
			for (uint32_t slot = 0; slot + 1 < ch->slots; slot++) {
				receive_post(ch, slot);
			}
			channel_doorbell(ch);
		}
	}
	if (!tables_setup()) {
		printf("ipa: the IPA does not take its tables: no data path (the channels stay)\n");
		return false;
	}
	ready = true;
	hakios_ipa_status(line, sizeof(line));
	printf("ipa: THE DATA PATH IS UP: endpoints %u (commands), %u (LAN in), %u (to the modem), %u (from the modem); the tables set; %s\n",
	    command.endpoint, lan_rx.endpoint, modem_tx.endpoint, modem_rx.endpoint, line);
	return true;
}
