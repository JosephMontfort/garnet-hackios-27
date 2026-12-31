/*
 * The modem of the POCO X5 Pro (redwood), started, and asked about the network: step 1 of
 * cellular. Every address below belongs to this phone, and nothing here is touched unless a
 * boot-arg asks for it.
 *
 * The modem ("MPSS", Android's "modem") is a Hexagon of its own inside the SoC, exactly as the
 * Wi-Fi's and the audio's are (board/wifi.c, board/adsp.c): it stays in reset until somebody
 * loads its signed image -- modem.mdt and modem.b00 to modem.b29 from /vendor/firmware_mnt/image
 * of its Android, 85 MB, in the system image under /fw (MODEM=1 SYSTEM=1 userland/build.sh, from
 * fw-modem/) -- into the 246 MB reserved for it and asks TrustZone to authenticate and start it.
 * From there everything is conversation through the shared memory: SMP2P for "up", "given up",
 * "stopped"; GLINK for channels; QRTR on the channel "IPCRTR" for the modem's services, which
 * speak QMI (bsd/dev/board/qmi.c knows the protocol; here only two of its messages are made by
 * hand): the device management service is asked to put the modem online, and the network access
 * service what network it is on and how strong the signal is (board/nas.c). What this
 * learns goes to sysctl kern.hakios.cellular_* for the rest of the system; calls, SMS and data
 * are for the steps after this one.
 *
 * The way is the modem's, which is the Wi-Fi DSP's: board/adsp.c's comments say why each
 * thing is done so; this file is that one with the modem's numbers (dt: qcom,mss@4080000,
 * qcom,smp2p-modem, qcom,glink/modem, reserved-memory mpss@8b800000):
 *   - processor 1 in the shared memory; its SMP2P items 435 (its) and 428 (ours); its last words
 *     in item 421; GLINK's three items in our partition with it
 *   - its doorbells are IPCC client 2 (MPSS): signal 0 GLINK, signal 2 SMP2P
 *   - TrustZone knows it as image 4; its memory is 0x8b800000, 246 MB, of which the image takes
 *     the first 85 (TrustZone is told of all of it: the modem uses the rest)
 *   - its rails are CX and MSS (cx.lvl and mss.lvl), asked for at level 384 while it boots
 *   - the always-on processor is told of it as "modem"
 *   - the channel is IPCRTR only; the modem's others (DS, DATA*, glink_ssr) are left unanswered
 *   - the ports of QRTR are the Wi-Fi driver's (sys/board/qrtr.h): what the NAS client needs
 * The modem and the Wi-Fi DSP may run at the same time: the mailbox to the always-on
 * processor and the lock for allocating in the shared memory are shared, each behind a lock.
 *
 * Boot-arg modem_step=N performs steps 1 to N and stops; modem=1 is all of them, on a thread
 * beside the system's start, and the modem stays on, its network state asked every two seconds.
 *
 *   1  reads   the shared memory: our partition with the modem, its items, whether it has run
 *   2  reads   the firmware on the root (or in the small image): is it whole, does it fit
 *   3  writes  the always-on processor's mailbox open, unless it is
 *   4  asks    TrustZone to take the image's header (image 4) and where the image will be; a
 *              modem that a kernel before this one left running is asked to stop and shut down first
 *   5  writes  the image into the modem's memory, and reads it back
 *   6  writes  our SMP2P item (428) into the shared memory, and our two marks of GLINK to zero
 *   7  asks    RPMh for the modem's rails, writes "modem: on" to the always-on processor, asks
 *              TrustZone to authenticate and start the modem, and watches for its first words
 *   8  reads   GLINK's queues
 *   9  writes  our side of GLINK: the versions, the channel "IPCRTR" opened both ways, our intents;
 *              from here a thread of ours listens to the modem
 *  10  talks   QRTR on that channel: hello both ways, and the services the modem tells of
 *  11  talks   QMI: DMS "operating mode online" (modem_online=0: not), then NAS "serving system"
 *              and "signal info" every second for modem_nas_wait seconds (default 30), or until
 *              the modem says it is registered and how strong the signal is
 *
 * What is started is stopped: when the steps are over (unless modem_keep=1, and then when the run
 * ends), and on a panic's way back to the loader. More boot-args: modem_new=K, modem_pause=MS,
 * modem_wait=S (step 7's watch, default 10), modem_listen=S (step 10, default 3), modem_again=1,
 * modem_return=1, as the modem's.
 *
 * Nothing here writes a clock or changes a pin. One request goes to RPMh (the two rails), as
 * Linux's remoteproc makes it; the SIM is not touched, no call is made, no data session opened.
 */
#include <kern/clock.h>
#include <kern/kalloc.h>
#include <kern/locks.h>
#include <kern/thread.h>
#include <libkern/libkern.h>
#include <os/atomic_private.h>
#include <mach/mach_types.h>
#include <mach/vm_param.h>
#include <machine/machine_routines.h>
#include <vm/memory_types.h>
#include <pexpert/pexpert.h>
#include <sys/errno.h>
#include <sys/conf.h>
#include <sys/kauth.h>
#include <sys/stat.h>
#include <sys/systm.h>
#include <sys/uio.h>
#include <sys/vnode.h>
#include <sys/vnode_internal.h>
#include <miscfs/devfs/devfs.h>
#include <vm/vm_kern.h>
#include <vm/vm_kern_xnu.h>  /* xnu-12377: the KMA flags and kmem_alloc moved to the internal header */
#include <sys/board/input.h>
#include <sys/board/audio.h>
#include "apn.h"
#include "board.h"
#include "cache.h"
#include <sys/board/ipa.h>
#include <sys/board/nas.h>
#include <sys/board/loc.h>
#include <sys/board/qrtr.h>
#include <sys/sysctl.h>

extern vm_offset_t ml_io_map(vm_offset_t phys_addr, vm_size_t size);
extern vm_offset_t ml_io_map_unmappable(vm_offset_t phys_addr, vm_size_t size, unsigned int flags);
extern void ml_io_unmap(vm_offset_t addr, vm_size_t sz);
extern uint64_t kvtophys(vm_offset_t va);
extern void loader_return(void);
extern kern_return_t thread_terminate(thread_t thread);
extern dev_t mdevlookup(int devid);
extern int mdevgetkernelrange(dev_t dev, vm_offset_t *base, uint64_t *size);
extern void FlushPoC_DcacheRegion(vm_offset_t va, size_t length);   /* osfmk/arm64/caches_asm.s */

/* What the Wi-Fi's DSP and this one both use (board/wifi.c). */
extern lck_mtx_t hakios_aop_mailbox_lock;
extern lck_mtx_t hakios_smem_alloc_lock;
extern lck_mtx_t hakios_rsc_lock;            /* RPMh's sequencer, shared with the other DSP's driver */

static LCK_GRP_DECLARE(mpss_lock_group, "hakios-mpss");

/* the modem's file systems, served from here (rmtfs, below) */
static bool rmtfs_buffer_make(void);
static bool ipa_firmware_load(void);
static void ipa_firmware_stop(void);
static bool ipa_loaded;                 /* the IPA's firmware runs (ipa_firmware_load()) */
static uint32_t ipa_mem_offset;          /* where the IPA's local memory begins, as its register says */
static uint32_t ipa_mem_size;            /* how many bytes of local memory SHARED_MEM_SIZE reports */
static uint32_t ipa_version;             /* 0: v4.11 (SM7325), 52: v5.2 (SM7435) */
static bool rmtfs_share(bool in);
static bool rmtfs_start(void);
static void rmtfs_stop(void);
static void modem_mark_dead(void);

#define STEPS                   11

static uint32_t last_step, pause_ms = 2200, listen_seconds = 3;
static uint32_t step;                   /* the one being performed */
static uint32_t new_from;               /* the first of the steps that have not been seen to work: they wait */
static char last_write[96] = "nothing written";
static bool leaving;                    /* on the way back to the loader after a panic: no lock is taken, nothing sleeps */

/*
 * Every line goes to the log the loader reads from another core as well (as in board/wifi.c);
 * with modem=1 only the few that say how it went (tell()), the rest to the kernel's own log.
 */
extern void loader_log_putc(char c);

static LCK_MTX_DECLARE(say_lock, &mpss_lock_group);
static bool quiet;

static void
say_line(const char *line, bool aloud)
{
	if (leaving) {
		for (const char *c = line; *c != 0; c++) {
			loader_log_putc(*c);
		}
		return;
	}
	lck_mtx_lock(&say_lock);
	if (!quiet || aloud) {
		for (const char *c = line; *c != 0; c++) {
			loader_log_putc(*c);
		}
	}
	printf("%s", line);
	lck_mtx_unlock(&say_lock);
}

static int say(const char *format, ...) __printflike(1, 2);
static int tell(const char *format, ...) __printflike(1, 2);

static int
say(const char *format, ...)
{
	char line[400];
	va_list list;
	int length;

	va_start(list, format);
	length = vsnprintf(line, sizeof(line), format, list);
	va_end(list);
	say_line(line, false);
	return length;
}

static int
tell(const char *format, ...)
{
	char line[400];
	va_list list;
	int length;

	va_start(list, format);
	length = vsnprintf(line, sizeof(line), format, list);
	va_end(list);
	say_line(line, true);
	return length;
}
#define printf say

static void
sleep_us(uint32_t us)
{
	delay_for_interval(us, NSEC_PER_USEC);
}

static void
sleep_ms(uint32_t ms)
{
	delay_for_interval(ms, NSEC_PER_MSEC);
}

static uint64_t
now_us(void)
{
	uint64_t nanoseconds;

	absolutetime_to_nanoseconds(mach_absolute_time(), &nanoseconds);
	return nanoseconds / 1000;
}

/* Until every write to memory so far has been carried out ("dsb sy": board/cache.h). */
static void
settle(void)
{
	hakios_barrier();
}

static bool
option(const char *name)
{
	uint32_t value = 0;

	return PE_parse_boot_argn(name, &value, sizeof(value)) && value != 0;
}

/*
 * Text the modem or the network sends (names, paths, its last words, an error's message), made fit for the log
 * and a sysctl: at most `size` bytes of `from`, up to a zero, into `to`, every byte that is not printable ASCII
 * (0x20 to 0x7e) a '?', so that none of it moves the console's cursor, colours it or begins a line of its own.
 * `to` may be `from`. Returns `to`.
 */
static char *
printable(char *to, size_t to_size, const void *from, size_t size)
{
	const uint8_t *in = from;
	size_t n;

	if (to_size == 0) {
		return to;
	}
	for (n = 0; n < size && n < to_size - 1 && in[n] != 0; n++) {
		to[n] = in[n] >= 0x20 && in[n] <= 0x7e ? (char)in[n] : '?';
	}
	to[n] = 0;
	return to;
}

/* ---- register access (as in board/wifi.c) ------------------------------------------------------- */

/* One access is one plain "ldr" or "str" in a function of its own (board/mmio.h; a host test puts its model behind them) */
#define HAKIOS_MMIO_EXACT
#include "mmio.h"

struct block {
	const char *name;
	uint32_t phys, size;
	vm_offset_t base;
};

static void
need(struct block *b)
{
	if (b->base == 0) {
		b->base = ml_io_map(b->phys, b->size);
	}
}

/*
 * A block looked at once and given back after (give_back()): what need() maps stays mapped for good, and
 * cannot be taken down. The mapping is of whole pages, from the one the block begins in.
 */
static void
need_for_now(struct block *b)
{
	if (b->base == 0) {
		b->base = ml_io_map_unmappable(b->phys, b->size, VM_WIMG_IO);
	}
}

static void
give_back(struct block *b)
{
	if (b->base != 0) {
		ml_io_unmap(trunc_page(b->base), round_page(b->size + (b->phys & PAGE_MASK)));
		b->base = 0;
	}
}

/*
 * Time for the loader to note what has just been said, before the next thing is done: the loader copies the kernel's log
 * to the flash every 100 ms for the kernel's first two minutes (arch/arm64/boot/src/othercore_start.c), and a kernel that
 * ends in Qualcomm's crash dump leaves exactly what was copied. modem=1 (modem_barrier=MS, 250 by default, 0: not) waits
 * that long before every announcement, TrustZone call and register write, so the last line of a log that ends there is
 * the last thing the modem's bring-up began. (Not with interrupts off, in the panic's way out, or in a host test.)
 */
static uint32_t barrier_ms;

static void
barrier(void)
{
	if (barrier_ms != 0 && !leaving && ml_get_interrupts_enabled()) {
		sleep_ms(barrier_ms);
	}
}

/* Time for the loader to note what has just been said, where it is not yet known to be harmless. */
static void
hold(void)
{
	if (step >= new_from && pause_ms && !leaving) {
		sleep_ms(pause_ms);
	} else {
		barrier();
	}
}

static void
announce(const char *what)
{
	printf("mpss: step %u: %s\n", step, what);
	hold();
}

static uint32_t
get(struct block *b, const char *name, uint32_t offset)
{
	uint32_t value;

	need(b);
	value = rd(b->base + offset);
	printf("mpss: %u: %s %s (%#x) = %#x\n", step, b->name, name, b->phys + offset, value);
	return value;
}

static void
put(struct block *b, const char *name, uint32_t offset, uint32_t value)
{
	need(b);
	printf("mpss: %u: about to write %s %s at %#x: %#x\n", step, b->name, name, b->phys + offset, value);
	snprintf(last_write, sizeof(last_write), "step %u wrote %#x to %s %s at %#x", step, value, b->name, name, b->phys + offset);
	barrier();
	wr(b->base + offset, value);
}

/* ---- the shared memory (board/wifi.c, step 1) --------------------------------------------------- */

#define SMEM_PHYS_DEFAULT       0x80900000u   /* dt: reg of /soc/qcom,smem */
static uint32_t smem_phys = SMEM_PHYS_DEFAULT;
#define SMEM_SIZE               0x00200000u
#define SMEM_US                 0
#define SMEM_MPSS               1               /* dt: qcom,remote-pid of qcom,smp2p-modem and qcom,glink/modem */
#define SMEM_GLOBAL             0xfffe
#define SMEM_CANARY             0xa5a5

struct smem_table_entry {
	uint32_t offset, size, flags;
	uint16_t host0, host1;
	uint32_t cacheline, reserved[7];
};
struct smem_table {
	uint8_t magic[4];
	uint32_t version, count, reserved[5];
};
struct smem_partition {
	uint8_t magic[4];
	uint16_t host0, host1;
	uint32_t size, free_uncached, free_cached, reserved[3];
};
struct smem_entry {
	uint16_t canary, item;
	uint32_t size;
	uint16_t padding_data, padding_header;
	uint32_t reserved;
};
struct smem_item {
	uint32_t item, offset, size;
};

/*
 * The DSP's items (dt: qcom,smem of qcom,smp2p-modem, <435 428>: the item the DSP writes first, then
 * ours -- the Wi-Fi's <617 616> are in the same order; taken the other way round, the DSP made
 * our item its own and never said "up" --, and qcom,smem-id of qcom,mss@4080000).
 */
#define ITEM_SMP2P_OURS         428
#define ITEM_SMP2P_THEIRS       435
#define ITEM_CRASH_REASON       421
#define ITEM_CRASH_REASON_MPSS  611     /* SMEM_ERR_CRASH_REASON_MPSS (4096 B on SM7435) */

static const volatile uint8_t *smem;

static bool
smem_peek(uint64_t offset, void *to, uint32_t size)
{
	if (smem == NULL) {
		smem = (const volatile uint8_t *)ml_io_map_unmappable(smem_phys, SMEM_SIZE, VM_WIMG_WCOMB);
	}
	if (offset + size > SMEM_SIZE) {
		return false;
	}
	for (uint32_t i = 0; i < size; i++) {
		((uint8_t *)to)[i] = smem[offset + i];
	}
	return true;
}

static void
smem_poke(uint32_t offset, uint32_t value)
{
	if (smem == NULL || (uint64_t)offset + 4 > SMEM_SIZE || (offset & 3)) {
		printf("mpss: a write at %#x is outside the shared memory: not made\n", offset);
		return;
	}
	wr((vm_offset_t)smem + offset, value);
}

static uint32_t
smem_word(uint32_t offset)
{
	return rd((vm_offset_t)smem + offset);
}

static uint32_t
smem_partition(uint16_t one, uint16_t other, uint32_t *cacheline, uint32_t *size)
{
	struct smem_table table;
	struct smem_table_entry entry;
	struct smem_partition header;

	if (!smem_peek(SMEM_SIZE - 0x1000, &table, sizeof(table)) || memcmp(table.magic, "$TOC", 4) != 0 || table.version != 1 ||
	    table.count > 64) {
		return 0;
	}
	for (uint32_t i = 0; i < table.count; i++) {
		if (!smem_peek(SMEM_SIZE - 0x1000 + sizeof(table) + i * sizeof(entry), &entry, sizeof(entry)) || entry.offset == 0 ||
		    entry.size == 0) {
			continue;
		}
		if (!((entry.host0 == one && entry.host1 == other) || (entry.host0 == other && entry.host1 == one))) {
			continue;
		}
		if ((uint64_t)entry.offset + entry.size > SMEM_SIZE - 0x1000 || !smem_peek(entry.offset, &header, sizeof(header)) ||
		    memcmp(header.magic, "$PRT", 4) != 0 || header.size != entry.size) {
			return 0;
		}
		*cacheline = entry.cacheline;
		*size = entry.size;
		return entry.offset;
	}
	return 0;
}

static unsigned
smem_items(uint32_t partition, uint32_t cacheline, struct smem_item *found, unsigned max)
{
	struct smem_partition header;
	struct smem_entry entry;
	uint32_t at, step_back;
	unsigned count = 0;

	/* (as board/smem.h's hakios_smem_items(): every entry's padding and size inside the partition, the partition inside the area) */
	if (partition == 0 || !smem_peek(partition, &header, sizeof(header)) || header.free_uncached > header.size ||
	    header.free_cached > header.size || (uint64_t)partition + header.size > SMEM_SIZE) {
		return 0;
	}
	for (at = sizeof(header); at + sizeof(entry) <= header.free_uncached;) {
		if (!smem_peek(partition + at, &entry, sizeof(entry)) || entry.canary != SMEM_CANARY || entry.size > header.size ||
		    entry.padding_data > entry.size ||
		    (uint64_t)at + sizeof(entry) + entry.padding_header + entry.size > header.free_uncached) {
			break;
		}
		if (count < max) {
			found[count].item = entry.item;
			found[count].offset = partition + at + sizeof(entry) + entry.padding_header;
			found[count].size = entry.size - entry.padding_data;
		}
		count++;
		at += sizeof(entry) + entry.padding_header + entry.size;
	}
	if (cacheline == 0 || (cacheline & (cacheline - 1))) {
		return count;
	}
	step_back = ((uint32_t)sizeof(entry) + cacheline - 1) & ~(cacheline - 1);
	for (at = header.size - step_back; at > header.free_cached && at < header.size;) {
		if (!smem_peek(partition + at, &entry, sizeof(entry)) || entry.canary != SMEM_CANARY || entry.size > at ||
		    entry.padding_data > entry.size || at - entry.size < header.free_cached) {
			break;
		}
		if (count < max) {
			found[count].item = entry.item;
			found[count].offset = partition + at - entry.size;
			found[count].size = entry.size - entry.padding_data;
		}
		count++;
		if (entry.size + step_back > at) {
			break;
		}
		at -= entry.size + step_back;
	}
	return count;
}

/* An item the DSP and we share: in the partition of the two, or else in the global one. Where it is; 0: nowhere. */
static uint32_t
smem_item(uint32_t item, uint32_t *size)
{
	static struct smem_item found[256];
	static const uint16_t hosts[2][2] = { { SMEM_US, SMEM_MPSS }, { SMEM_GLOBAL, SMEM_GLOBAL } };

	for (unsigned h = 0; h < 2; h++) {
		uint32_t cacheline = 0, partition_size = 0;
		uint32_t partition = smem_partition(hosts[h][0], hosts[h][1], &cacheline, &partition_size);
		unsigned count = smem_items(partition, cacheline, found, 256);

		for (unsigned i = 0; i < count && i < 256; i++) {
			if (found[i].item == item) {
				*size = found[i].size;
				return found[i].offset;
			}
		}
	}
	return 0;
}

static void
show_partition(void)
{
	static struct smem_item found[256];
	struct smem_partition header;
	uint32_t cacheline = 0, size = 0, partition = smem_partition(SMEM_US, SMEM_MPSS, &cacheline, &size);
	unsigned count;
	char line[320];

	if (partition == 0 || !smem_peek(partition, &header, sizeof(header))) {
		printf("mpss: %u: there is no partition for us and the modem (0 and 1)\n", step);
		return;
	}
	count = smem_items(partition, cacheline, found, 256);
	printf("mpss: %u: the partition for us and the modem (0 and 1): at %#x, %#x bytes, of which %#x free; %u items\n", step,
	    smem_phys + partition, size, header.free_cached - header.free_uncached, count);
	for (unsigned i = 0; i < count && i < 256;) {
		int at = 0;

		for (unsigned n = 0; n < 12 && i < count && i < 256; n++, i++) {
			at += snprintf(line + at, sizeof(line) - (size_t)at, " %u (%u)", found[i].item, found[i].size);
		}
		printf("mpss: %u:   items (bytes):%s\n", step, line);
	}
}

/* ---- SMP2P ---------------------------------------------------------------------------------------- */

struct smp2p {
	uint32_t magic;
	uint32_t version;
	uint16_t local, remote, total, valid;
	uint32_t flags;
	struct {
		char name[16];
		uint32_t value;
	} entry[16];
};
#define SMP2P_MAGIC             0x504d5324
#define SMP2P_VERSION           1
#define SMP2P_RESTART_ACKS      1u
#define SMP2P_RESTART_DONE      (1u << 0)
#define SMP2P_RESTART_ACK       (1u << 1)
#define SMP2P_AT_VERSION        4
#define SMP2P_AT_PROCESSORS     8
#define SMP2P_AT_COUNTS         12
#define SMP2P_AT_FLAGS          16
#define SMP2P_AT_NAME(i)        (20 + 20 * (i))
#define SMP2P_AT_VALUE(i)       (36 + 20 * (i))

/* The bits of the DSP's entry "slave-kernel" (dt: the interrupts of qcom,lpass@3700000). */
#define DSP_FATAL               (1u << 0)
#define DSP_READY               (1u << 1)
#define DSP_HANDOVER            (1u << 2)
#define DSP_STOP_ACK            (1u << 3)
#define DSP_SHUTDOWN_ACK        (1u << 7)

/* Our entry (dt: the child "master-kernel" of qcom,smp2p-adsp; "qcom,force-stop" of qcom,lpass@3700000). */
#define OUR_ENTRY_STOP          "master-kernel"
#define DSP_STOP                (1u << 0)

static bool
dsp_words(struct smp2p *words)
{
	static uint32_t at;
	uint32_t size = 0;

	if (at == 0) {
		at = smem_item(ITEM_SMP2P_THEIRS, &size);
		if (at == 0 || size < sizeof(*words)) {
			at = 0;
			return false;
		}
	}
	return smem_peek(at, words, sizeof(*words)) && words->magic == SMP2P_MAGIC;
}

static int
smp2p_entry(const struct smp2p *words, const char *name)
{
	for (unsigned i = 0; i < words->valid && i < 16; i++) {
		if (strncmp(words->entry[i].name, name, sizeof(words->entry[i].name)) == 0) {
			return (int)i;
		}
	}
	return -1;
}

static uint32_t
dsp_state(const struct smp2p *words)
{
	int entry = smp2p_entry(words, "slave-kernel");

	return entry < 0 ? 0 : words->entry[entry].value;
}

static void
show_words(const char *prefix, const struct smp2p *words)
{
	char line[320];
	int at = 0;

	line[0] = 0;
	for (unsigned i = 0; i < words->valid && i < 16 && at < (int)sizeof(line) - 40; i++) {
		char name[sizeof(words->entry[i].name) + 1];

		at += snprintf(line + at, sizeof(line) - (size_t)at, " %s = %#x;", printable(name, sizeof(name), words->entry[i].name,
		    sizeof(words->entry[i].name)), words->entry[i].value);
	}
	printf("mpss: %u: %s: SMP2P version %u, features %#x, from processor %u to %u, flags %#x, %u of %u entries:%s\n", step, prefix,
	    words->version & 0xff, words->version >> 8, words->local, words->remote, words->flags, words->valid, words->total, line);
}

static void
show_crash_item(uint32_t item, const char *label)
{
	char text[257];
	uint8_t raw[16];
	uint32_t size = 0, at = smem_item(item, &size);

	if (at == 0 || size == 0) {
		printf("mpss: %u: item %u (%s): not there\n", step, item, label);
		return;
	}
	bzero(text, sizeof(text));
	smem_peek(at, text, size < sizeof(text) - 1 ? size : sizeof(text) - 1);
	printable(text, sizeof(text), text, sizeof(text));
	if (text[0] != 0) {
		printf("mpss: %u: THE MODEM'S LAST WORDS (item %u, %u bytes, %s): \"%s\"\n", step, item, size, label, text);
	} else {
		bool any = false;

		bzero(raw, sizeof(raw));
		smem_peek(at, raw, size < sizeof(raw) ? size : sizeof(raw));
		for (unsigned i = 0; i < sizeof(raw) && i < size; i++) {
			any = any || raw[i] != 0;
		}
		if (any) {
			printf("mpss: %u: item %u (%s, %u bytes): non-text head %02x%02x%02x%02x %02x%02x%02x%02x %02x%02x%02x%02x %02x%02x%02x%02x\n",
			    step, item, label, size, raw[0], raw[1], raw[2], raw[3], raw[4], raw[5], raw[6], raw[7],
			    raw[8], raw[9], raw[10], raw[11], raw[12], raw[13], raw[14], raw[15]);
		} else {
			printf("mpss: %u: item %u (%s, %u bytes): none\n", step, item, label, size);
		}
	}
}

static void
show_crash_reason(void)
{
	show_crash_item(ITEM_CRASH_REASON, "crash reason");
	show_crash_item(ITEM_CRASH_REASON_MPSS, "MPSS crash reason");
}

/* ---- the doorbells, and the mailbox to the always-on processor (board/wifi.c, steps 2 and 7) ------ */

#define QMP_MAGIC               0x00
#define QMP_MAGIC_VALUE         0x4d41494c
#define QMP_VERSION             0x04
#define QMP_THEIR_LINK          0x0c
#define QMP_THEIR_LINK_ACK      0x10
#define QMP_THEIR_CHANNEL       0x14
#define QMP_THEIR_CHANNEL_ACK   0x18
#define QMP_OUR_LINK            0x24
#define QMP_OUR_LINK_ACK        0x28
#define QMP_OUR_CHANNEL         0x2c
#define QMP_OUR_CHANNEL_ACK     0x30
#define QMP_OUR_BOX_SIZE        0x34
#define QMP_OUR_BOX             0x38
#define QMP_UP                  0x0000ffffu
#define QMP_DOWN                0xffff0000u
#define QMP_MESSAGE             64

static struct block aoss = { "mailbox", 0x0c300000, 0x400 };

#define IPCC_SEND               0x0c
#define IPCC_RECEIVED           0x10
#define IPCC_ENABLE             0x14
#define IPCC_DISABLE            0x18
#define IPCC_CLEAR              0x1c
#define IPCC_NOBODY             0xffffffffu
#define IPCC_AOP                0u
#define IPCC_MPSS              2u              /* dt: mboxes of qcom,smp2p-modem and qcom,glink/modem */
#define IPCC_GLINK              0u
#define IPCC_SMP2P              2u

static struct block ipcc = { "ipcc", 0x00408000, 0x1000 };

static struct {
	uint32_t glink, smp2p, aop, other, first_other, said;
	uint64_t since;
} doorbell;

/*
 * The modem's rings, counted and cleared. IPCC names one pending doorbell at a time until that
 * word is written to IPCC_CLEAR. Stale AOP mailbox rings (client 0, signal 0) block the head of
 * the queue because adsp/wifi/mpss all poll AOSS shared memory instead of IPCC_RECEIVED -- seen
 * live on Garnet (adsp:1 reads 0xffffffff before qmp_open, mpss:1 and wifi:2 read 0 after).
 * Clear client 0 signal 0 so MPSS doorbells surface; leave other subsystems' rings untouched.
 */
static void
doorbells(void)
{
	for (unsigned i = 0; i < 8; i++) {
		uint32_t who = rd(ipcc.base + IPCC_RECEIVED);

		if (who == IPCC_NOBODY) {
			return;
		}
		if (who == (IPCC_AOP << 16 | 0)) {
			wr(ipcc.base + IPCC_CLEAR, who);
			doorbell.aop++;
			continue;
		}
		if (who >> 16 != IPCC_MPSS) {
			if (doorbell.other == 0) {
				doorbell.first_other = who;
			}
			doorbell.other++;
			return;
		}
		wr(ipcc.base + IPCC_CLEAR, who);
		doorbell.glink += (who & 0xffff) == IPCC_GLINK;
		doorbell.smp2p += (who & 0xffff) == IPCC_SMP2P;
		if (doorbell.said < 24) {
			uint64_t now = now_us() - doorbell.since;

			doorbell.said++;
			printf("mpss: doorbell: +%llu.%03llu ms: signal %u of the modem; heard and cleared\n", now / 1000, now % 1000,
			    who & 0xffff);
		}
	}
}

static uint32_t our_box;                /* where in the message memory our mailbox is; 0: not open */

static bool
mailbox_wait(uint32_t offset, uint32_t value, uint32_t ms)
{
	for (uint32_t i = 0; i < ms * 10; i++) {
		if (rd(aoss.base + offset) == value) {
			return true;
		}
		sleep_us(100);
	}
	return rd(aoss.base + offset) == value;
}

static void
ring_aop(void)
{
	wr(ipcc.base + IPCC_SEND, IPCC_AOP << 16 | 0);
}

/* Linux's qmp_open(), as board/wifi.c does it; what is done already is found done. Under the mailbox's lock. */
static bool
mailbox_open(void)
{
	uint32_t box, size;

	need(&aoss);
	need(&ipcc);
	if (get(&aoss, "magic", QMP_MAGIC) != QMP_MAGIC_VALUE || get(&aoss, "version", QMP_VERSION) != 1) {
		printf("mpss: %u: not a mailbox this knows\n", step);
		return false;
	}
	box = get(&aoss, "our mailbox", QMP_OUR_BOX);
	size = get(&aoss, "our mailbox's size", QMP_OUR_BOX_SIZE);
	/* (as board/ipc.h's qmp_box_usable(): no sum of the processor's two words that can wrap past the block) */
	if (size < QMP_MESSAGE + 4 || box < 0x3c || (box & 3) || box > aoss.size || size > aoss.size - box) {
		printf("mpss: %u: our mailbox is not where a message fits\n", step);
		return false;
	}
	if (rd(aoss.base + QMP_OUR_LINK) == QMP_UP && rd(aoss.base + QMP_OUR_LINK_ACK) == QMP_UP &&
	    rd(aoss.base + QMP_OUR_CHANNEL) == QMP_UP && rd(aoss.base + QMP_THEIR_CHANNEL) == QMP_UP &&
	    rd(aoss.base + QMP_OUR_CHANNEL_ACK) == QMP_UP) {
		printf("mpss: %u: the mailbox is open already (the Wi-Fi's start, or a kernel before this one, opened it)\n", step);
		our_box = box;
		return true;
	}
	put(&aoss, "their link, seen by us", QMP_THEIR_LINK_ACK, rd(aoss.base + QMP_THEIR_LINK));
	put(&aoss, "our link", QMP_OUR_LINK, QMP_UP);
	ring_aop();
	if (!mailbox_wait(QMP_OUR_LINK_ACK, QMP_UP, 1000)) {
		printf("mpss: %u: THE ALWAYS-ON PROCESSOR DOES NOT ACKNOWLEDGE OUR LINK within a second; taken down again\n", step);
		put(&aoss, "our link", QMP_OUR_LINK, QMP_DOWN);
		ring_aop();
		return false;
	}
	put(&aoss, "our channel", QMP_OUR_CHANNEL, QMP_UP);
	ring_aop();
	if (!mailbox_wait(QMP_THEIR_CHANNEL, QMP_UP, 1000)) {
		printf("mpss: %u: THE ALWAYS-ON PROCESSOR DOES NOT OPEN ITS CHANNEL within a second; ours is taken down again\n", step);
		put(&aoss, "our channel", QMP_OUR_CHANNEL, QMP_DOWN);
		put(&aoss, "our link", QMP_OUR_LINK, QMP_DOWN);
		ring_aop();
		return false;
	}
	put(&aoss, "their channel, seen by us", QMP_THEIR_CHANNEL_ACK, QMP_UP);
	ring_aop();
	if (!mailbox_wait(QMP_OUR_CHANNEL_ACK, QMP_UP, 1000)) {
		printf("mpss: %u: THE ALWAYS-ON PROCESSOR DOES NOT ACKNOWLEDGE OUR CHANNEL within a second; taken down again\n", step);
		put(&aoss, "our channel", QMP_OUR_CHANNEL, QMP_DOWN);
		put(&aoss, "our link", QMP_OUR_LINK, QMP_DOWN);
		ring_aop();
		return false;
	}
	printf("mpss: %u: THE MAILBOX TO THE ALWAYS-ON PROCESSOR IS OPEN\n", step);
	our_box = box;
	return true;
}

/* A message to the always-on processor (Linux's qmp_send()), under the lock the Wi-Fi's start takes too. */
static bool
mailbox_send(const char *text)
{
	uint32_t words[QMP_MESSAGE / 4] = { 0 };
	bool sent = false;

	if (!leaving) {
		lck_mtx_lock(&hakios_aop_mailbox_lock);
	}
	if (our_box == 0 && (leaving || !mailbox_open())) {
		goto out;
	}
	strlcpy((char *)words, text, sizeof(words));
	printf("mpss: %u: about to tell the always-on processor \"%s\"\n", step, text);
	snprintf(last_write, sizeof(last_write), "step %u sent the always-on processor a message", step);
	if (rd(aoss.base + our_box) != 0) {
		printf("mpss: %u: our mailbox still holds a message of %u bytes: not sent\n", step, rd(aoss.base + our_box));
		goto out;
	}
	for (unsigned i = 0; i < QMP_MESSAGE / 4; i++) {
		wr(aoss.base + our_box + 4 + 4 * i, words[i]);
	}
	wr(aoss.base + our_box, QMP_MESSAGE);
	(void)rd(aoss.base + our_box);
	ring_aop();
	if (!mailbox_wait(our_box, 0, 1000)) {
		printf("mpss: %u: THE ALWAYS-ON PROCESSOR DOES NOT TAKE THE MESSAGE within a second; it is taken back\n", step);
		wr(aoss.base + our_box, 0);
		goto out;
	}
	printf("mpss: %u: the always-on processor has taken it\n", step);
	sent = true;
out:
	if (!leaving) {
		lck_mtx_unlock(&hakios_aop_mailbox_lock);
	}
	return sent;
}

/* ---- RPMh: the DSP's two rails, asked for while it boots ------------------------------------------------ */

/*
 * The modem's logic and memories run from LPASS's own rails, LCX and LMX (dt: vdd_cx and
 * vdd_mx of qcom,lpass@3700000 are PM7325 L5 and L4 "level" regulators, RPMh resources cx.lvl and
 * mss.lvl), which the boot loader leaves at retention (16). Linux and Android ask for level 384
 * while the DSP boots, until it says it has asked for its own (bit 2, "proxy-unvote"); without it
 * the DSP rang once and left "SFR Init: wdog or kernel error suspected." in its last words.
 *
 * A request goes to RPMh through the application processor's sequencer (dt: rsc@18200000, DRV 2,
 * qcom,tcs-offset 0xd00, qcom,tcs-config: TCSs 0 and 1 are for requests made at once), as Linux's
 * rpmh-rsc.c writes one: the command's message id, address and value into a TCS that is idle, the
 * command enabled and marked to be waited for, the TCS put in "active" mode and triggered, and its
 * bit in the status of completions looked for. A rail asked for by level is asked by position in
 * the list of its levels that the boot loader's command database keeps (cmd-db.c), the first
 * position at or above the level wanted.
 */
#define CMD_DB_PHYS_DEFAULT     0x80860000u   /* dt: reg of /reserved-memory/cmd_db */
static uint32_t cmd_db_phys = CMD_DB_PHYS_DEFAULT;
#define CMD_DB_SIZE             0x20000UL

struct cmd_db_slave {
	uint16_t id, header_offset, data_offset, count, version, reserved[3];
};
struct cmd_db_header {
	uint32_t version;
	uint8_t magic[4];
	struct cmd_db_slave slave[8];
	uint32_t checksum, reserved;
	uint8_t data[];
};
struct cmd_db_entry {
	char id[8];
	uint32_t priority[2];
	uint32_t address;
	uint16_t length, offset;
};

static const struct cmd_db_header *cmd_db;

static struct block rsc = { "rsc", 0x18220000, 0x10000 };
#define RSC_TCS_BASE            0xd00
#define RSC_IRQ_STATUS          (RSC_TCS_BASE + 0x04)   /* a bit per TCS: done */
#define RSC_IRQ_CLEAR           (RSC_TCS_BASE + 0x08)
#define RSC_TCS(n)              (RSC_TCS_BASE + 672 * (n))
#define TCS_WAIT_FOR_DONE       0x10
#define TCS_CONTROL             0x14
#define TCS_STATUS              0x18                    /* not zero: idle */
#define TCS_ENABLED             0x1c
#define TCS_COMMAND(c)          (0x30 + 20 * (c))       /* message id, address, value, status */
#define TCS_ACTIVE_MODE         (1u << 16)
#define TCS_TRIGGER             (1u << 24)
#define MSGID_WRITE_WAITED      (8u | 1u << 8 | 1u << 16)       /* four bytes, an answer wanted, a write */
#define RPMH_TCS                0                       /* the first of the two for requests made at once */

/* The level position RPMh takes for that rail and level; -1: not found. */
static int
rail_position(const char *name, uint32_t level, uint32_t *address)
{
	char id[8] = { 0 };

	if (cmd_db == NULL) {
		cmd_db = (const struct cmd_db_header *)ml_io_map_unmappable(cmd_db_phys, CMD_DB_SIZE, VM_WIMG_WCOMB);
		if (cmd_db == NULL) {
			return -1;
		}
	}
	if (!(cmd_db->magic[0] == 0xdb && cmd_db->magic[1] == 0x30 && cmd_db->magic[2] == 0x03 && cmd_db->magic[3] == 0x0c)) {
		printf("mpss: %u: the boot loader's command database is not there\n", step);
		return -1;
	}
	strlcpy(id, name, sizeof(id));
	for (unsigned s = 0; s < 8; s++) {
		const struct cmd_db_slave *slave = &cmd_db->slave[s];
		const struct cmd_db_entry *entry = (const struct cmd_db_entry *)(cmd_db->data + slave->header_offset);

		if (slave->id == 0 || slave->count > 512) {
			continue;
		}
		for (unsigned i = 0; i < slave->count; i++) {
			const uint8_t *data;
			char levels[160];
			int at;

			if (memcmp(entry[i].id, id, sizeof(id)) != 0) {
				continue;
			}
			if ((unsigned)slave->data_offset + entry[i].offset + entry[i].length > CMD_DB_SIZE - 0x1000) {
				return -1;
			}
			data = cmd_db->data + slave->data_offset + entry[i].offset;
			at = snprintf(levels, sizeof(levels), "%s at %#x, levels:", name, entry[i].address);
			for (unsigned l = 0; l < entry[i].length / 2u && l < 16; l++) {
				unsigned value = data[2 * l] | data[2 * l + 1] << 8;

				if (l > 0 && value == 0) {
					break;
				}
				at += snprintf(levels + at, sizeof(levels) - (size_t)at, " %u", value);
			}
			printf("mpss: %u: RPMh has %s\n", step, levels);
			int best = -1;
			uint32_t best_val = 0;

			for (unsigned l = 0; l < entry[i].length / 2u && l < 16; l++) {
				uint32_t value = data[2 * l] | data[2 * l + 1] << 8;

				if (l > 0 && value == 0) {
					break;
				}
				if (value >= level) {
					*address = entry[i].address;
					return (int)l;
				}
				if (value > 0) {
					best = (int)l;
					best_val = value;
				}
			}
			/* Linux qcom_rpmh_regulator clamps requested level (e.g. mss.lvl 384 on SM7435)
			 * to the rail's max ARC corner (320, index 6) rather than skipping the rail. */
			if (best >= 0 && level != 0) {
				*address = entry[i].address;
				printf("mpss: %u: clamping %s from %u to max level %u (index %d)\n",
				    step, name, level, best_val, best);
				return best;
			}
			return -1;
		}
	}
	printf("mpss: %u: RPMh has no \"%s\"\n", step, name);
	return -1;
}

/* The two rails at that level (Linux's proxy request), or given back (level 0). True: RPMh has said done. */
static const char *rails_voted_second;

static uint32_t
mpss_mss_level(uint32_t level)
{
	const struct hakios_board *board = hakios_board();
	uint32_t override = 0;

	if (level == 0) {
		return 0;
	}
	if (PE_parse_boot_argn("modem_mss_lvl", &override, sizeof(override)) && override > 0) {
		return override;
	}
	/*
	 * Live Garnet (SM7435) remoteproc-mss trace: pm6150l_s1_level logs
	 * "unsupportable voltage range: 384-320uV" and enables mss.lvl (0x30060)
	 * at index 1 (56), not clamped max index 6 (320).
	 */
	if (board != NULL && board->soc != NULL && strcmp(board->soc, "sm7435") == 0) {
		return 56u;
	}
	return level;
}

static bool
rails(uint32_t level)
{
	const char *rail_names[2] = { "cx.lvl", (level == 0 && rails_voted_second != NULL) ? rails_voted_second : "mss.lvl" };
	uint32_t addresses[2] = { 0, 0 }, values[2] = { 0, 0 }, done = 0;
	uint64_t began;

	for (unsigned r = 0; r < 2; r++) {
		const char *name = rail_names[r];
		uint32_t want = (r == 1 && strcmp(name, "mss.lvl") == 0) ? mpss_mss_level(level) : level;
		int position = rail_position(name, want, &addresses[r]);

		if (r == 1 && (position < 0 || addresses[r] == 0)) {
			name = "mx.lvl";
			rail_names[r] = name;
			addresses[r] = 0;
			position = rail_position(name, level, &addresses[r]);
		}
		if (level == 0) {
			position = 0;
		}
		if (position < 0 || addresses[r] == 0) {
			printf("mpss: %u: no position for %s at level %u: the rails are not asked\n", step, name, level);
			return false;
		}
		values[r] = (uint32_t)position;
	}
	need(&rsc);
	if (leaving) {
		/* (on the way back to the loader, interrupts off: whoever holds the sequencer's lock will not let it go) */
		if (!lck_mtx_try_lock(&hakios_rsc_lock)) {
			printf("mpss: %u: the sequencer's lock is held: the rails at level %u are not asked\n", step, level);
			return false;
		}
	} else {
		lck_mtx_lock(&hakios_rsc_lock);
	}
	/* (the boot loader leaves the trigger set after its last request, done: idle is what the status says) */
	if (rd(rsc.base + RSC_TCS(RPMH_TCS) + TCS_STATUS) == 0) {
		printf("mpss: %u: TCS %u of the sequencer is busy (status %#x, control %#x): the rails are not asked\n", step, RPMH_TCS,
		    rd(rsc.base + RSC_TCS(RPMH_TCS) + TCS_STATUS), rd(rsc.base + RSC_TCS(RPMH_TCS) + TCS_CONTROL));
		lck_mtx_unlock(&hakios_rsc_lock);
		return false;
	}
	printf("mpss: %u: about to ask RPMh, through TCS %u, for %s (%#x) = %u and %s (%#x) = %u (level %u%s)\n", step,
	    RPMH_TCS, rail_names[0], addresses[0], values[0], rail_names[1], addresses[1], values[1], level,
	    level == 0 ? ": given back" : "");
	snprintf(last_write, sizeof(last_write), "step %u asked RPMh for the modem's rails at level %u", step, level);
	hold();
	wr(rsc.base + RSC_IRQ_CLEAR, 1u << RPMH_TCS);
	for (unsigned r = 0; r < 2; r++) {
		wr(rsc.base + RSC_TCS(RPMH_TCS) + TCS_COMMAND(r), MSGID_WRITE_WAITED);
		wr(rsc.base + RSC_TCS(RPMH_TCS) + TCS_COMMAND(r) + 4, addresses[r]);
		wr(rsc.base + RSC_TCS(RPMH_TCS) + TCS_COMMAND(r) + 8, values[r]);
	}
	wr(rsc.base + RSC_TCS(RPMH_TCS) + TCS_WAIT_FOR_DONE, 3);
	wr(rsc.base + RSC_TCS(RPMH_TCS) + TCS_ENABLED, 3);
	settle();
	wr(rsc.base + RSC_TCS(RPMH_TCS) + TCS_CONTROL, rd(rsc.base + RSC_TCS(RPMH_TCS) + TCS_CONTROL) & ~TCS_TRIGGER);
	wr(rsc.base + RSC_TCS(RPMH_TCS) + TCS_CONTROL, rd(rsc.base + RSC_TCS(RPMH_TCS) + TCS_CONTROL) | TCS_ACTIVE_MODE);
	wr(rsc.base + RSC_TCS(RPMH_TCS) + TCS_CONTROL, rd(rsc.base + RSC_TCS(RPMH_TCS) + TCS_CONTROL) | TCS_TRIGGER);
	began = now_us();
	while (now_us() - began < 100000) {
		done = rd(rsc.base + RSC_IRQ_STATUS) & (1u << RPMH_TCS);
		if (done) {
			break;
		}
		sleep_us(50);
	}
	printf("mpss: %u: RPMh %s after %llu us; the commands' status %#x %#x, the TCS's %#x\n", step, done ? "HAS DONE IT" :
	    "HAS NOT SAID DONE", now_us() - began, rd(rsc.base + RSC_TCS(RPMH_TCS) + TCS_COMMAND(0) + 12),
	    rd(rsc.base + RSC_TCS(RPMH_TCS) + TCS_COMMAND(1) + 12), rd(rsc.base + RSC_TCS(RPMH_TCS) + TCS_STATUS));
	wr(rsc.base + RSC_IRQ_CLEAR, 1u << RPMH_TCS);
	wr(rsc.base + RSC_TCS(RPMH_TCS) + TCS_CONTROL, rd(rsc.base + RSC_TCS(RPMH_TCS) + TCS_CONTROL) & ~(TCS_TRIGGER | TCS_ACTIVE_MODE));
	wr(rsc.base + RSC_TCS(RPMH_TCS) + TCS_ENABLED, 0);
	lck_mtx_unlock(&hakios_rsc_lock);
	if (done != 0) {
		rails_voted_second = (level == 0) ? NULL : rail_names[1];
	}
	return done != 0;
}


/*
 * One command to RPMh through the sequencer, as rails() sends its two: a resource's address from
 * the command database and the word for it. True: RPMh has said done. The IPA's clock is such a
 * resource, a "bus clock manager" named IP0 (Linux's clk-rpmh.c: BCM votes are a word of commit
 * (bit 30), valid (bit 29) and a vote of 14 bits).
 */
static bool
rpmh_command(const char *name, uint32_t value)
{
	uint32_t address = 0, done = 0;
	uint64_t began;

	if (rail_position(name, 0, &address) < 0 || address == 0) {
		printf("mpss: %u: RPMh has no \"%s\": nothing is asked\n", step, name);
		return false;
	}
	need(&rsc);
	lck_mtx_lock(&hakios_rsc_lock);
	if (rd(rsc.base + RSC_TCS(RPMH_TCS) + TCS_STATUS) == 0) {
		printf("mpss: %u: TCS %u of the sequencer is busy: \"%s\" is not asked\n", step, RPMH_TCS, name);
		lck_mtx_unlock(&hakios_rsc_lock);
		return false;
	}
	printf("mpss: %u: about to ask RPMh, through TCS %u, for %s (%#x) = %#x\n", step, RPMH_TCS, name, address, value);
	snprintf(last_write, sizeof(last_write), "step %u asked RPMh for %s = %#x", step, name, value);
	hold();
	wr(rsc.base + RSC_IRQ_CLEAR, 1u << RPMH_TCS);
	wr(rsc.base + RSC_TCS(RPMH_TCS) + TCS_COMMAND(0), MSGID_WRITE_WAITED);
	wr(rsc.base + RSC_TCS(RPMH_TCS) + TCS_COMMAND(0) + 4, address);
	wr(rsc.base + RSC_TCS(RPMH_TCS) + TCS_COMMAND(0) + 8, value);
	wr(rsc.base + RSC_TCS(RPMH_TCS) + TCS_WAIT_FOR_DONE, 1);
	wr(rsc.base + RSC_TCS(RPMH_TCS) + TCS_ENABLED, 1);
	settle();
	wr(rsc.base + RSC_TCS(RPMH_TCS) + TCS_CONTROL, rd(rsc.base + RSC_TCS(RPMH_TCS) + TCS_CONTROL) & ~TCS_TRIGGER);
	wr(rsc.base + RSC_TCS(RPMH_TCS) + TCS_CONTROL, rd(rsc.base + RSC_TCS(RPMH_TCS) + TCS_CONTROL) | TCS_ACTIVE_MODE);
	wr(rsc.base + RSC_TCS(RPMH_TCS) + TCS_CONTROL, rd(rsc.base + RSC_TCS(RPMH_TCS) + TCS_CONTROL) | TCS_TRIGGER);
	began = now_us();
	while (now_us() - began < 100000) {
		done = rd(rsc.base + RSC_IRQ_STATUS) & (1u << RPMH_TCS);
		if (done) {
			break;
		}
		sleep_us(50);
	}
	printf("mpss: %u: RPMh %s after %llu us for %s; the command's status %#x\n", step, done ? "HAS DONE IT" : "HAS NOT SAID DONE",
	    now_us() - began, name, rd(rsc.base + RSC_TCS(RPMH_TCS) + TCS_COMMAND(0) + 12));
	wr(rsc.base + RSC_IRQ_CLEAR, 1u << RPMH_TCS);
	wr(rsc.base + RSC_TCS(RPMH_TCS) + TCS_CONTROL, rd(rsc.base + RSC_TCS(RPMH_TCS) + TCS_CONTROL) & ~(TCS_TRIGGER | TCS_ACTIVE_MODE));
	wr(rsc.base + RSC_TCS(RPMH_TCS) + TCS_ENABLED, 0);
	lck_mtx_unlock(&hakios_rsc_lock);
	return done != 0;
}

#define BCM_VOTE(on, vote)      (1u << 30 | (uint32_t)(on) << 29 | ((vote) & 0x3fffu))
#define BCM_ACV_APPS            8u

static bool
is_shared_ddr_bcm(const char *name)
{
	return strcmp(name, "SH0") == 0 || strcmp(name, "MC0") == 0 || strcmp(name, "ACV") == 0;
}

/* True when board/ddr.c holds the shared APSS MC0/SH0/ACV BCM votes (ddr=2 with cpufreq!=0). */
static bool
ddr_vote_active(void)
{
	uint32_t ddr = 2, cpufreq = 0, vote = 0x3fffu;

	PE_parse_boot_argn("ddr", &ddr, sizeof(ddr));
	PE_parse_boot_argn("cpufreq", &cpufreq, sizeof(cpufreq));
	PE_parse_boot_argn("ddr_vote", &vote, sizeof(vote));
	return ddr == 2 && cpufreq != 0 && vote != 0 && vote <= 0x3fffu &&
	    hakios_board_has(HAKIOS_HAS_DDR_RPMH);
}

static uint32_t
ipa_bcm_level(void)
{
	uint32_t lvl = (ipa_version >= 50) ? 256u : 0x3fffu;

	PE_parse_boot_argn("modem_ipa_bcm", &lvl, sizeof(lvl));
	if (lvl == 0) {
		lvl = 1u;
	} else if (lvl > 0x3fffu) {
		lvl = 0x3fffu;
	}
	return lvl;
}

static uint32_t
bcm_vote_word(const char *name, bool on)
{
	/* Match board/ddr.c: ACV uses BCM_ACV_APPS (bit 3), not all 14 bits. */
	if (strcmp(name, "ACV") == 0) {
		return BCM_VOTE(on, on ? BCM_ACV_APPS : 0);
	}
	/* Avoid pinning SM7435 SNOC/CNOC/CX at turbo (0x3fff): Android votes 0 at idle and ~77 MB/s active. */
	return BCM_VOTE(on, on ? ipa_bcm_level() : 0);
}

/* The IPA's clock, on or off: the BCM "IP0" (dt of Linux: clocks = <&rpmhcc RPMH_IPA_CLK>). */
static bool
ipa_clock(bool on)
{
	const uint32_t lvl = ipa_bcm_level();
	bool ok = rpmh_command("IP0", BCM_VOTE(on, on ? lvl : 0));
	bool keep_ddr = ddr_vote_active();

	/*
	 * The buses on the IPA's way to memory, voted for as Android's driver does while the IPA is on (its
	 * ipa3_enable_clks(): "ICC Voting for BW", the paths ipa_to_llcc, llcc_to_ebi1 and appss_to_ipa of the
	 * device tree): on v4/SM7325 SN8, SH0, MC0, ACV; on v5/SM7435 CN0 (appss_to_ipa / cnoc2, required
	 * for AP register/SRAM access) plus qnoc_parrot SN/SH/MC/ACV BCMs present in cmd_db (there is no SN8).
	 */
	if (ipa_version >= 50) {
		uint32_t addr = 0;

		if (rail_position("CN0", 0, &addr) >= 0 && addr != 0) {
			ok = rpmh_command("CN0", BCM_VOTE(on, on ? lvl : 0)) && ok;
		}
		if (!option("modem_ipa_bus_off")) {
			static const char *const buses_v5[] = { "SN7", "SN4", "SN3", "SN2", "SN1", "SN0", "SH0", "MC0", "ACV" };

			for (unsigned b = 0; b < sizeof(buses_v5) / sizeof(buses_v5[0]); b++) {
				if (keep_ddr && is_shared_ddr_bcm(buses_v5[b])) {
					continue;
				}
				addr = 0;
				if (rail_position(buses_v5[b], 0, &addr) >= 0 && addr != 0) {
					rpmh_command(buses_v5[b], bcm_vote_word(buses_v5[b], on));
				}
			}
		}
	} else if (!option("modem_ipa_bus_off")) {
		static const char *const buses[] = { "SN8", "SH0", "MC0", "ACV" };

		for (unsigned b = 0; b < sizeof(buses) / sizeof(buses[0]); b++) {
			if (keep_ddr && is_shared_ddr_bcm(buses[b])) {
				continue;
			}
			rpmh_command(buses[b], bcm_vote_word(buses[b], on));
		}
	}
	return ok;
}

static bool xo_asked;
static bool rproc_bw_asked;
static bool ce0_asked;
static uint32_t last_ipa_item_state;
static uint32_t last_rmtfs_dests;
static bool last_prevote_used;
static bool last_ab_used;
static uint32_t last_glink_features;

static uint32_t
ipa_fw_enabled(void)
{
	uint32_t ipa_fw = 1;

	PE_parse_boot_argn("modem_ipa_fw", &ipa_fw, sizeof(ipa_fw));
	return ipa_fw != 0 ? 1u : 0u;
}

static uint32_t
ipa_item_wanted(void)
{
	uint32_t ipa_item = ipa_fw_enabled() ? 497u : 0u;

	PE_parse_boot_argn("modem_ipa_item", &ipa_item, sizeof(ipa_item));
	return ipa_item;
}

static unsigned
rmtfs_dest_count(void)
{
	const struct hakios_board *board = hakios_board();
	bool is_sm7435 = board != NULL && board->soc != NULL && strcmp(board->soc, "sm7435") == 0;

	if (option("modem_no_nav") || is_sm7435) {
		return 2;
	}
	return 3;
}
static uint32_t last_keep_rails;
static uint64_t step_us[STEPS];

/*
 * Modem watchdog bark IRQ (live Garnet DT remoteproc-mss@04080000 interrupts-extended:
 * wdog = GIC SPI 0x108 = INTID 296, edge rising). Counts and masks a bark without probing
 * unmapped MMIO so Step 7/9 telemetry distinguishes a silent Q6 watchdog hang from a live loop.
 * Enabled by default on sm7435 (modem_wdog=0 disables).
 */
#define MPSS_WDOG_INTID_SM7435  (32u + 0x108u)
static volatile uint32_t wdog_barks;
static uint32_t wdog_seen_step7, wdog_seen_link;
static bool wdog_attached;

#if (defined(__arm64__) || defined(__aarch64__)) && !defined(HAKIOS_MMIO_TEST)
extern kern_return_t gic_v3_spi_attach(uint32_t intid, bool edge, void (*handler)(void *context, uint32_t intid), void *context);
extern void gic_v3_spi_mask(uint32_t intid);
extern void gic_v3_spi_detach(uint32_t intid);

static void
mpss_wdog_irq(__unused void *context, uint32_t intid)
{
	wdog_barks++;
	gic_v3_spi_mask(intid);
}

static void
wdog_attach(void)
{
	const struct hakios_board *board = hakios_board();
	uint32_t enable = 1;

	wdog_barks = 0;
	wdog_seen_step7 = 0;
	wdog_seen_link = 0;
	if (wdog_attached || board == NULL || board->soc == NULL || strcmp(board->soc, "sm7435") != 0) {
		return;
	}
	PE_parse_boot_argn("modem_wdog", &enable, sizeof(enable));
	if (enable == 0) {
		return;
	}
	if (gic_v3_spi_attach(MPSS_WDOG_INTID_SM7435, true, mpss_wdog_irq, NULL) == KERN_SUCCESS) {
		wdog_attached = true;
		printf("mpss: %u: modem watchdog bark IRQ attached (SPI %u, INTID %u)\n", step,
		    MPSS_WDOG_INTID_SM7435 - 32u, MPSS_WDOG_INTID_SM7435);
	} else {
		printf("mpss: %u: modem watchdog bark IRQ attach failed (INTID %u)\n", step, MPSS_WDOG_INTID_SM7435);
	}
}

static void
wdog_detach(void)
{
	if (!wdog_attached) {
		return;
	}
	if (leaving) {
		gic_v3_spi_mask(MPSS_WDOG_INTID_SM7435);
	} else {
		gic_v3_spi_detach(MPSS_WDOG_INTID_SM7435);
	}
	wdog_attached = false;
}
#else
static void
wdog_attach(void)
{
}

static void
wdog_detach(void)
{
}
#endif

/* Opt-in xo.lvl vote (modem_xo=1): live qcom_q6v5_pas.ko calls clk_prepare_enable(xo) before PAS_AUTH_AND_RESET(4). */
static bool
xo_vote(bool on)
{
	uint32_t addr = 0;
	int pos = 0;

	if (on) {
		pos = rail_position("xo.lvl", 384, &addr);
		if (pos <= 0 || addr == 0) {
			printf("mpss: %u: xo.lvl has no active corner in cmd_db: not voted\n", step);
			return false;
		}
	}
	return rpmh_command("xo.lvl", on ? (uint32_t)pos : 0);
}

/*
 * Opt-in rproc_ddr BCM vote (modem_rproc_bw=1): live qcom_q6v5_pas.ko votes rproc_ddr (mc_virt)
 * around PAS_AUTH_AND_RESET(4) independently of IPA. When modem_ipa_fw=0 skips ipa_clock(),
 * SH0/MC0/ACV are otherwise never voted (cf. K90 annibale_modem_proxy.inc).
 */
static bool
rproc_bw_vote(bool on)
{
	static const char *const bcms[] = { "SH0", "MC0", "ACV" };
	bool any = false;

	if (ddr_vote_active()) {
		if (on) {
			printf("mpss: %u: rproc_bw: preserving active ddr=2 SH0/MC0/ACV votes\n", step);
		}
		return false;
	}
	for (unsigned i = 0; i < sizeof(bcms) / sizeof(bcms[0]); i++) {
		uint32_t addr = 0;

		if (rail_position(bcms[i], 0, &addr) >= 0 && addr != 0) {
			any = rpmh_command(bcms[i], bcm_vote_word(bcms[i], on)) || any;
		}
	}
	return any;
}

static void
diag_step_timings(const char *tag)
{
	char line[256];
	int pos = 0;

	line[0] = 0;
	for (unsigned i = 0; i < STEPS && pos < (int)sizeof(line) - 24; i++) {
		if (step_us[i] != 0 || i < step) {
			pos += snprintf(line + pos, sizeof(line) - (size_t)pos, " s%u=%llu.%llums",
			    i + 1, step_us[i] / 1000, (step_us[i] % 1000) / 100);
		}
	}
	printf("mpss: %s: diag-time:%s\n", tag, line);
}

static void
diag_cmd_db_levels(void)
{
	static const char *const res[] = { "xo.lvl", "cx.lvl", "mss.lvl", "mx.lvl" };
	uint32_t addr;

	for (unsigned i = 0; i < sizeof(res) / sizeof(res[0]); i++) {
		addr = 0;
		(void)rail_position(res[i], 0, &addr);
	}
}

static void
diag_smem_toc_and_items(const char *tag)
{
	struct smem_table table;
	struct smem_table_entry tentry;
	struct smem_partition header;
	static struct smem_item found[256];
	uint32_t fixed[16];
	bool found_421 = false;
	unsigned printed = 0;

	if (smem == NULL) {
		smem = (const volatile uint8_t *)ml_io_map_unmappable(smem_phys, SMEM_SIZE, VM_WIMG_WCOMB);
		if (smem == NULL) {
			printf("mpss: %s: smem unavailable\n", tag);
			return;
		}
	}
	bzero(fixed, sizeof(fixed));
	if (smem_peek(0x40, fixed, sizeof(fixed))) {
		printf("mpss: %s: smem-ver@0x40: %08x %08x %08x %08x %08x %08x %08x %08x\n", tag,
		    fixed[0], fixed[1], fixed[2], fixed[3], fixed[4], fixed[5], fixed[6], fixed[7]);
	}
	if (!smem_peek(SMEM_SIZE - 0x1000, &table, sizeof(table)) || memcmp(table.magic, "$TOC", 4) != 0 || table.version != 1 ||
	    table.count > 64) {
		printf("mpss: %s: smem TOC invalid (ver=%u count=%u)\n", tag, table.version, table.count);
		return;
	}
	printf("mpss: %s: smem TOC: ver=%u count=%u phys=%#x size=%#x\n", tag, table.version, table.count, smem_phys, SMEM_SIZE);
	for (uint32_t i = 0; i < table.count; i++) {
		unsigned count;

		if (!smem_peek(SMEM_SIZE - 0x1000 + sizeof(table) + i * sizeof(tentry), &tentry, sizeof(tentry)) ||
		    tentry.offset == 0 || tentry.size == 0) {
			continue;
		}
		if (tentry.host0 != SMEM_US && tentry.host1 != SMEM_US) {
			printf("mpss: %s:   pt[%u] %u<->%u off=%#x sz=%#x cl=%u (skipped: non-APSS)\n",
			    tag, i, tentry.host0, tentry.host1, tentry.offset, tentry.size, tentry.cacheline);
			continue;
		}
		if ((uint64_t)tentry.offset + tentry.size > SMEM_SIZE - 0x1000 ||
		    !smem_peek(tentry.offset, &header, sizeof(header)) || memcmp(header.magic, "$PRT", 4) != 0) {
			printf("mpss: %s:   pt[%u] %u<->%u off=%#x sz=%#x cl=%u (invalid hdr)\n",
			    tag, i, tentry.host0, tentry.host1, tentry.offset, tentry.size, tentry.cacheline);
			continue;
		}
		count = smem_items(tentry.offset, tentry.cacheline, found, 256);
		printf("mpss: %s:   pt[%u] %u<->%u off=%#x sz=%#x cl=%u fu=%#x fc=%#x items=%u\n",
		    tag, i, tentry.host0, tentry.host1, tentry.offset, tentry.size, tentry.cacheline,
		    header.free_uncached, header.free_cached, count);
		for (unsigned j = 0; j < count && j < 256; j++) {
			uint32_t id = found[j].item, off = found[j].offset, sz = found[j].size;

			if (id == ITEM_CRASH_REASON && sz > 0) {
				char txt[161];

				bzero(txt, sizeof(txt));
				(void)smem_peek(off, txt, sz < sizeof(txt) - 1 ? sz : sizeof(txt) - 1);
				printable(txt, sizeof(txt), txt, sizeof(txt));
				printf("mpss: %s:     CR421 pt[%u] off=%#x sz=%u \"%s\"\n", tag, i, off, sz, txt);
				found_421 = true;
				continue;
			}
			if (printed >= 64) {
				continue;
			}
			if (id >= 605 && id <= 608 && sz >= 16) {
				uint32_t sw[8] = { 0 };

				(void)smem_peek(off, sw, sz < 32 ? sz : 32);
				printf("mpss: %s:     item %u (stats) +%#x (%uB): %08x %08x %08x %08x %08x %08x %08x %08x\n",
				    tag, id, off, sz, sw[0], sw[1], sw[2], sw[3], sw[4], sw[5], sw[6], sw[7]);
				printed++;
			} else if (id == 428 || id == 435 || id == 478 || id == 479 || id == 480 || id == 497) {
				printf("mpss: %s:     item %u +%#x (%uB)\n", tag, id, off, sz);
				printed++;
			} else if ((tentry.host0 == SMEM_US && tentry.host1 == SMEM_MPSS) ||
			    (tentry.host0 == SMEM_MPSS && tentry.host1 == SMEM_US) ||
			    (tentry.host0 == SMEM_GLOBAL && tentry.host1 == SMEM_GLOBAL)) {
				uint32_t w[4] = { 0 };
				char asc[17];

				(void)smem_peek(off, w, sz < 16 ? sz : 16);
				bzero(asc, sizeof(asc));
				if (w[0] != 0 || w[1] != 0 || w[2] != 0 || w[3] != 0) {
					memcpy(asc, w, 16);
					for (unsigned k = 0; k < 16; k++) {
						if (asc[k] < 32 || asc[k] > 126) asc[k] = '.';
					}
					asc[16] = 0;
					printf("mpss: %s:     item %u +%#x (%uB): %08x %08x %08x %08x \"%s\"\n",
					    tag, id, off, sz, w[0], w[1], w[2], w[3], asc);
				} else {
					printf("mpss: %s:     item %u +%#x (%uB): zero\n", tag, id, off, sz);
				}
				printed++;
			}
		}
	}
	printf("mpss: %s: smem item421 across all partitions: %s\n", tag, found_421 ? "FOUND" : "absent everywhere");
}

static void
diag_smp2p_nonzero(const char *tag, uint32_t item)
{
	uint32_t sz = 0, at = smem_item(item, &sz);
	char line[256];
	int pos = 0;
	unsigned nz = 0;

	if (at == 0 || sz < 4) {
		printf("mpss: %s: raw%u: absent\n", tag, item);
		return;
	}
	line[0] = 0;
	for (uint32_t off = 0; off + 4 <= sz && off < 340; off += 4) {
		uint32_t w = smem_word(at + off);

		if (w != 0) {
			nz++;
			if (pos < (int)sizeof(line) - 24) {
				pos += snprintf(line + pos, sizeof(line) - (size_t)pos, " w%u=%#x", off / 4, w);
			}
		}
	}
	printf("mpss: %s: raw%u (%uB, %u nz):%s\n", tag, item, sz, nz, line);
}

static bool
diag_q6ss_allowed(uint32_t mode)
{
	const struct hakios_board *board = hakios_board();
	const bool is_sm7435 = (board != NULL && board->soc != NULL && strcmp(board->soc, "sm7435") == 0) ||
	    ipa_version >= 50;

	/* Live Garnet /proc/iomem does not map 0x04080000 and reading it SError-panicked 144630/145617. */
	return mode >= 2 && !is_sm7435;
}

static void
diag_mmio_opt_in(const char *tag)
{
	struct block rpmh_stats = { "rpmh-stats", 0x0c3f0000u, 0x400u };
	struct block q6ss = { "q6ss", 0x04080000u, 0x100u };
	uint32_t mode = 0;
	uint32_t w[16];

	if (!PE_parse_boot_argn("modem_diag_mmio", &mode, sizeof(mode)) || mode == 0) {
		return;
	}
	/* Opt-in only (default off) so an unexpected clock-gate/XPU fault can never SError normal boots. */
	need_for_now(&rpmh_stats);
	if (rpmh_stats.base != 0) {
		for (unsigned r = 0; r < 3; r++) {
			uint32_t base = 0x48u + r * 0x20u;
			uint32_t ty = rd(rpmh_stats.base + base);
			uint32_t cnt = rd(rpmh_stats.base + base + 4);
			uint32_t le = rd(rpmh_stats.base + base + 8);
			uint32_t lx = rd(rpmh_stats.base + base + 16);

			printf("mpss: %s: rpmh-stats[%u] type=%#x cnt=%u last_in=%#x last_out=%#x\n", tag, r, ty, cnt, le, lx);
		}
		give_back(&rpmh_stats);
	}
	if (!diag_q6ss_allowed(mode)) {
		printf("mpss: %s: q6ss@0x04080000 skipped (%s)\n", tag,
		    mode >= 2 ? "unmapped on sm7435/IPA v5+; SError on 144630/145617" :
		    "modem_diag_mmio=1 reads rpmh-stats only");
		return;
	}
	need_for_now(&q6ss);
	if (q6ss.base != 0) {
		for (unsigned i = 0; i < 16; i++) {
			w[i] = rd(q6ss.base + i * 4);
		}
		printf("mpss: %s: q6ss@0x04080000: %08x %08x %08x %08x %08x %08x %08x %08x\n", tag,
		    w[0], w[1], w[2], w[3], w[4], w[5], w[6], w[7]);
		printf("mpss: %s: q6ss+0x20: %08x %08x %08x %08x %08x %08x %08x %08x\n", tag,
		    w[8], w[9], w[10], w[11], w[12], w[13], w[14], w[15]);
		give_back(&q6ss);
	}
}

/* ---- step 1: the shared memory --------------------------------------------------------------------- */

static bool
step_survey(void)
{
	struct smp2p words;
	uint32_t size = 0;

	announce("read our partition with the modem in the shared memory (0x80900000), and its items");
	show_partition();
	if (dsp_words(&words)) {
		show_words("the DSP's item (435) is there: it has run since the phone was started", &words);
	} else {
		printf("mpss: %u: the DSP's SMP2P item (435) is not there: it has not run since the phone was started\n", step);
	}
	printf("mpss: %u: our SMP2P item (428): %s; GLINK's descriptor (478): %s, our queue (479): %s, the DSP's (480): %s\n", step,
	    smem_item(ITEM_SMP2P_OURS, &size) ? "there" : "not there", smem_item(478, &size) ? "there" : "NOT THERE",
	    smem_item(479, &size) ? "there" : "NOT THERE", smem_item(480, &size) ? "there" : "not there (the DSP makes it)");
	show_crash_reason();
	need(&ipcc);
	printf("mpss: %u: the doorbells say %#x (ipcc hdr: 00=%#x 04=%#x 08=%#x)\n", step,
	    rd(ipcc.base + IPCC_RECEIVED), rd(ipcc.base + 0x00), rd(ipcc.base + 0x04), rd(ipcc.base + 0x08));
	return smem_partition(SMEM_US, SMEM_MPSS, &size, &size) != 0;
}

/* ---- step 2: the firmware -------------------------------------------------------------------------- */

#define MPSS_MEMORY_DEFAULT     0x8b800000u   /* the first phone's (dt: reserved-memory mpss@8b800000) */
#define MPSS_MEMORY_SIZE_DEFAULT 0x0f600000u   /* ... 246 MB */
#define PAS_MPSS_DEFAULT        4               /* dt: qcom,pas-id of qcom,mss */
static uint32_t mpss_memory = MPSS_MEMORY_DEFAULT;
static uint32_t mpss_memory_size = MPSS_MEMORY_SIZE_DEFAULT;
static uint32_t pas_mpss = PAS_MPSS_DEFAULT;
static uint32_t ipa_smem_size = 0x9000u;
static char ipa_fw_name[80] = "yupik_ipa_fws";


/*
 * A file of /fw on the root file system, read whole into memory of ours: the system image, where
 * userland/build.sh puts fw-modem/ when it makes that image. It is compressed there, which the file
 * system undoes and the reading of the small image's memory below does not; and it is there only
 * once the root is mounted, so only modem=1, which waits for that on its own thread, finds it so.
 */
static const uint8_t *
root_file(const char *name, uint64_t *size)
{
	char path[256];
	vfs_context_t context = vfs_context_kernel();
	vnode_t vnode = NULLVP;
	struct vnode_attr attributes;
	uint8_t *data;
	int left = 0, error;

	if (rootvnode == NULLVP) {
		return NULL;
	}
	snprintf(path, sizeof(path), "/fw/%s", name);
	if (vnode_lookup(path, 0, &vnode, context) != 0) {
		return NULL;
	}
	VATTR_INIT(&attributes);
	VATTR_WANTED(&attributes, va_data_size);
	if (vnode_getattr(vnode, &attributes, context) != 0 || attributes.va_data_size == 0 ||
	    attributes.va_data_size > mpss_memory_size) {
		vnode_put(vnode);
		return NULL;
	}
	data = kalloc_data(attributes.va_data_size, Z_WAITOK);
	if (data == NULL) {
		vnode_put(vnode);
		return NULL;
	}
	error = vn_rdwr(UIO_READ, vnode, (caddr_t)data, (int)attributes.va_data_size, 0, UIO_SYSSPACE, 0,
	    vfs_context_ucred(context), &left, vfs_context_proc(context));
	vnode_put(vnode);
	if (error != 0 || left != 0) {
		printf("mpss: %u: %s: read error %d, %d bytes left\n", step, path, error, left);
		kfree_data(data, attributes.va_data_size);
		return NULL;
	}
	*size = attributes.va_data_size;
	return data;
}

/*
 * A file of fw/ in the small image (MODEM=1 userland/build.sh puts fw-modem/ there), else of /fw on the root (above).
 * *ours: the size of the memory to give back once the file is written, the file's own (root_file()); 0 for one of the
 * small image, which is image.c's to keep. Each file says it of itself: the files of one image may come from both.
 */
extern const uint8_t *hakios_image_file(const char *dir, const char *name, uint64_t *size, int *disk_out);
static const uint8_t *mpss_fat16_read_file(const char *rel_path, uint64_t *size_out);

/*
 * Set while the modem's program is read from the phone's own modem partition. Its radio drivers
 * (modem_pr/so/<RF card>_0_0.mbn) are served from that partition already, and the program has to be of
 * the same firmware: two testers' phones (RF card 918) with the program staged from the developer's
 * (RF card 911) both crashed at once in RFLM_QLNK.
 */
static bool image_from_partition;

static const uint8_t *
image_file(const char *name, uint64_t *size, uint64_t *ours)
{
	*ours = 0;
	if (image_from_partition) {             /* (never completed from the staged copy: one firmware or none) */
		char path[32];
		const uint8_t *data;

		snprintf(path, sizeof(path), "image/%s", name);
		data = mpss_fat16_read_file(path, size);
		if (data != NULL) {
			*ours = *size;
		} else {
			printf("mpss: %u: no %s in the phone's modem partition\n", step, path);
		}
		return data;
	}
	{
		const uint8_t *data = hakios_image_file("fw", name, size, NULL);  /* (board/image.c) */

		if (data != NULL) {
			return data;
		}
	}
	{
		const uint8_t *data = root_file(name, size);

		if (data != NULL) {
			*ours = *size;
			return data;
		}
	}
	printf("mpss: %u: no fw/%s in the small image nor on the root: put the phone's /vendor/firmware_mnt/image/%s into "
	    "fw-modem/ and run SYSTEM=1 userland/build.sh (or MODEM=1, for the small image)\n", step, name, name);
	return NULL;
}


#define MDT_HASH(flags)         (((flags) >> 24 & 7) == 2)
#define MAX_SEGMENTS            48

struct elf_segment {
	uint32_t type, offset, vaddr, paddr, file_size, memory_size, flags, align;
};

static struct {
	const uint8_t *header;
	uint64_t header_size, header_ours;      /* ours: what image_file() said of it */
	struct {
		uint32_t at;
		uint32_t file_size, memory_size;
		const uint8_t *file;
		uint64_t ours;                  /* the bytes of root_file()'s to give back, which a file of the wrong size has too */
	} segment[MAX_SEGMENTS];
	unsigned segments;
	uint32_t size;
} image;

/* The image's files given back, those that were read into memory of ours, each with the size it was read with. */
static void
image_forget(void)
{
	if (image.header != NULL && image.header_ours != 0) {
		void *data = (void *)(uintptr_t)image.header;

		kfree_data(data, image.header_ours);
	}
	for (unsigned s = 0; s < image.segments; s++) {
		if (image.segment[s].file != NULL && image.segment[s].ours != 0) {
			void *data = (void *)(uintptr_t)image.segment[s].file;

			kfree_data(data, image.segment[s].ours);
		}
	}
	bzero(&image, sizeof(image));
}

static unsigned rmtfs_load(void);
static void servreg_load(void);

static bool
firmware_load(void)
{
	struct elf_segment segment;
	const uint8_t *header;
	uint64_t size = 0, files = 0, ours = 0;
	uint32_t count, hashes = 0, lowest = ~0u, highest = 0;

	announce("find the modem's image and check it against its own header");
	image_forget();
	image.segments = 0;
	header = image_file("modem.mdt", &size, &ours);
	if (header == NULL) {
		return false;
	}
	image.header = header;
	image.header_size = size;
	image.header_ours = ours;
	count = size >= 52 + 2 * 32 ? header[44] | header[45] << 8 : 0;
	/* (the count first: it is 0 for a file too short for a header, whose first five bytes may not be there) */
	if (count < 3 || memcmp(header, "\177ELF\1", 5) != 0 || count > MAX_SEGMENTS || 52 + 32 * count > size || size > PAGE_SIZE) {
		uint8_t first[4] = { 0 };

		memcpy(first, header, size < 4 ? size : 4);
		printf("mpss: %u: fw/modem.mdt is not such a header (%02x %02x %02x %02x, %u segments, %llu bytes)\n", step, first[0],
		    first[1], first[2], first[3], count, size);
		goto fail;
	}
	for (uint32_t i = 0; i < count; i++) {
		char name[16];

		memcpy(&segment, header + 52 + 32 * i, sizeof(segment));
		if (MDT_HASH(segment.flags)) {
			hashes = segment.file_size;
		}
		if (segment.type != 1 || MDT_HASH(segment.flags) || segment.memory_size == 0) {
			continue;
		}
		if (segment.paddr < mpss_memory || segment.file_size > segment.memory_size ||
		    (uint64_t)segment.paddr + segment.memory_size > (uint64_t)mpss_memory + mpss_memory_size) {
			printf("mpss: %u: segment %u (%#x, %#x bytes) is not within the DSP's memory\n", step, i, segment.paddr,
			    segment.memory_size);
			goto fail;
		}
		image.segment[image.segments].at = segment.paddr - mpss_memory;
		image.segment[image.segments].file_size = segment.file_size;
		image.segment[image.segments].memory_size = segment.memory_size;
		image.segment[image.segments].file = NULL;
		image.segment[image.segments].ours = 0;
		if (segment.file_size != 0) {
			uint64_t file_size = 0;

			snprintf(name, sizeof(name), "modem.b%02u", i);
			image.segment[image.segments].file = image_file(name, &file_size, &image.segment[image.segments].ours);
			if (image.segment[image.segments].file == NULL) {
				goto fail;
			}
			if (file_size != segment.file_size) {
				printf("mpss: %u: fw/%s has %llu bytes, the header says %u\n", step, name, file_size, segment.file_size);
				image.segments++;               /* (for its file to be given back) */
				goto fail;
			}
			files += file_size;
		}
		lowest = segment.paddr < lowest ? segment.paddr : lowest;
		highest = segment.paddr + segment.memory_size > highest ? segment.paddr + segment.memory_size : highest;
		image.segments++;
	}
	if (image.segments == 0 || lowest != mpss_memory || 52 + 32 * count + (uint64_t)hashes != size) {
		printf("mpss: %u: not what TrustZone takes: %u segments to load, the lowest at %#x; the header file has %llu bytes, "
		    "the header %u and the hashes %u\n", step, image.segments, lowest, size, 52 + 32 * count, hashes);
		goto fail;
	}
	image.header = header;
	image.header_size = size;
	image.size = ((highest + 0xfff) & ~0xfffu) - mpss_memory;
	printf("mpss: %u: the image is whole (%s): a header of %llu bytes (%u of hashes), %u segments, %llu bytes of files, %#x "
	    "bytes of the DSP's %#x from %#x\n", step, image_from_partition ? "from the phone's own modem partition" :
	    image.header_ours != 0 ? "from /fw on the root" : "from the small image", size, hashes,
	    image.segments, files, image.size, mpss_memory_size, mpss_memory);
	announce("read the modem's four file systems from the phone's storage into memory of ours (rmtfs below)");
	{
		unsigned loaded = rmtfs_load();

		printf("mpss: %u: %u of the modem's 4 file systems are here%s\n", step, loaded, loaded == 4 ? "" :
		    ": WITHOUT THEM ALL THE MODEM OFFERS NO SERVICES BUT ITS OWN (DMS, NAS... stay away)");
		servreg_load();
	}
	return true;
fail:
	image_forget();
	image.segments = 0;
	return false;
}

/* The phone's own modem image first (boot-arg modem_own_image=0: only the staged one). */
static bool
step_firmware(void)
{
	uint32_t own = 1;

	PE_parse_boot_argn("modem_own_image", &own, sizeof(own));
	if (own != 0) {
		image_from_partition = true;
		if (firmware_load()) {
			return true;
		}
		printf("mpss: %u: the phone's own modem image is not to be had whole: the staged one instead; if it is of "
		    "another firmware than the partition's radio drivers, the modem may crash at its start\n", step);
	}
	image_from_partition = false;
	return firmware_load();
}

/* ---- step 3: the mailbox --------------------------------------------------------------------------- */

static bool
step_mailbox(void)
{
	bool open;

	announce("open the mailbox to the always-on processor, unless it is open: words of its message memory, and its doorbell");
	lck_mtx_lock(&hakios_aop_mailbox_lock);
	open = mailbox_open();
	lck_mtx_unlock(&hakios_aop_mailbox_lock);
	return open;
}

/* ---- TrustZone, and stopping the DSP --------------------------------------------------------------- */

#define SCM_64                  (1ull << 30)
#define SCM_SIP                 (2ull << 24)
#define SCM_CALL(service, command) ((uint64_t)(service) << 8 | (command))
#define SCM_PAS_INIT_IMAGE      SCM_CALL(2, 1)
#define SCM_PAS_MEM_SETUP       SCM_CALL(2, 2)
#define SCM_PAS_AUTH_AND_RESET  SCM_CALL(2, 5)
#define SCM_PAS_SHUTDOWN        SCM_CALL(2, 6)
#define SCM_PAS_IS_SUPPORTED    SCM_CALL(2, 7)
#define SCM_ONE_VALUE           1
#define SCM_THREE_VALUES        3
#define SCM_VALUE_AND_BUFFER    (2 | 2 << 6)
#define SCM_INTERRUPTED         1

static LCK_MTX_DECLARE(dsp_lock, &mpss_lock_group);     /* the DSP being started or stopped */
static bool rails_asked;                /* our request for its rails stands (until it asks for its own, or is shut down) */
static bool dsp_started;
static bool stopped_by_its_word;
static uint32_t our_item;
static bool smp2p_agreed, smp2p_restart_acks, smp2p_restart_acked;

static int32_t
scm(const char *what, uint64_t function, uint64_t arguments, uint64_t first, uint64_t second, uint64_t third, uint64_t fourth,
    uint64_t *answer)
{
	uint64_t session = 0;

	function |= SCM_64 | SCM_SIP;
	printf("mpss: %u: about to ask TrustZone %s: smc %#llx, arguments %#llx, %#llx, %#llx\n", step, what, function, first,
	    second, third);
	snprintf(last_write, sizeof(last_write), "step %u asked TrustZone %#llx(%#llx, %#llx)", step, function, first, second);
	barrier();
#if defined(__arm64__) || defined(__aarch64__)            /* (a host test has no TrustZone: never answered, as below) */
	{
		uint64_t mpidr = 0;

		__asm__ volatile ("mrs %0, mpidr_el1" : "=r" (mpidr));
		/* the hypervisor's dump names the CPU that took an SError: this is the CPU that asks */
		printf("mpss: %u: the call is made on core %#llx, interrupts %s\n", step, mpidr & 0xffffff,
		    ml_get_interrupts_enabled() ? "on" : "OFF");
		/* (the loader copies the log ten times a second: this line has to be on the flash before a call that may end the phone) */
		barrier();
	}
	/*
	 * A call TrustZone preempts is resumed for as long as it takes: upstream (hakios-xnu-kernel 8080405d, scm.h) found "a long hash is preempted by every
	 * interrupt" and that giving a call up leaves its session half done in TrustZone, which is then TrustZone's for the next call. Ours gave up after a
	 * hundred resumes (r60-r89), and the only headers that ever ended the phone are ones TrustZone gets far enough with to be preempted a hundred
	 * times. A call it is busy for (-12) is asked again 30 ms apart, 20 times, as Linux's qcom_scm does.
	 */
	for (int busy = 0; busy < 20; busy++) {
	uint32_t resumes = 0;

	session = 0;
	if (busy != 0) {
		delay_for_interval(30, NSEC_PER_MSEC);
	}
	for (uint32_t i = 0; i < (1u << 20); i++) {
		resumes = i;
		register uint64_t x0 __asm__("x0") = i == 0 ? function : SCM_INTERRUPTED;
		register uint64_t x1 __asm__("x1") = arguments;
		register uint64_t x2 __asm__("x2") = first;
		register uint64_t x3 __asm__("x3") = second;
		register uint64_t x4 __asm__("x4") = third;
		register uint64_t x5 __asm__("x5") = fourth;
		register uint64_t x6 __asm__("x6") = session;
		register uint64_t x7 __asm__("x7") = 0;

		__asm__ volatile ("smc #0" : "+r" (x0), "+r" (x1), "+r" (x2), "+r" (x3), "+r" (x4), "+r" (x5), "+r" (x6),
		    "+r" (x7) : : "x8", "x9", "x10", "x11", "x12", "x13", "x14", "x15", "x16", "x17", "memory");
		session = x6;
		if (x0 != SCM_INTERRUPTED) {
			printf("mpss: %u: TrustZone returns %d, answer %#llx (after %u resumes)\n", step, (int32_t)x0, x1, resumes);
			*answer = x1;
			if ((int32_t)x0 == -12 && busy < 19) {
				break;          /* busy: asked again */
			}
			return (int32_t)x0;
		}
		/* (the K90 port waits a millisecond between resumes, so that the interrupt that preempted TrustZone is served: after the first sixteen) */
		if (i >= 16) {
			delay_for_interval(1, NSEC_PER_MSEC);
		}
	}
	}
#else
	(void)arguments, (void)fourth, (void)session;
#endif
	printf("mpss: %u: TrustZone keeps saying the call was interrupted\n", step);
	return -1;
}

static uint32_t
our_item_find(void)
{
	uint32_t size = 0, at = smem_item(ITEM_SMP2P_OURS, &size);

	return at != 0 && size >= sizeof(struct smp2p) ? at : 0;
}

/* What Linux does when the DSP rings for SMP2P: agree on the features once, and answer a restart. */
static void
dsp_listen(const struct smp2p *theirs)
{
	struct smp2p ours;

	if (our_item == 0 || !smem_peek(our_item, &ours, sizeof(ours)) || ours.magic != SMP2P_MAGIC) {
		return;
	}
	if (!smp2p_agreed) {
		uint32_t features = (ours.version >> 8) & (theirs->version >> 8);

		if ((theirs->version & 0xff) != (ours.version & 0xff)) {
			return;
		}
		if (features != ours.version >> 8) {
			smem_poke(our_item + SMP2P_AT_VERSION, features << 8 | (ours.version & 0xff));
		}
		smp2p_restart_acks = features & SMP2P_RESTART_ACKS;
		smp2p_agreed = true;
		printf("mpss: %u: the DSP and we agree on SMP2P: version %u, features %#x\n", step, ours.version & 0xff, features);
		/*
		 * Match Linux qcom_smp2p_negotiate(): immediately ring IPCC_SMP2P after writing our
		 * negotiated version/features. Live Garnet trace shows the modem answering 0.09 ms later
		 * and asserting READY 3.6 ms after HANDOVER.
		 */
		if (ipcc.base != 0) {
			settle();
			wr(ipcc.base + IPCC_SEND, IPCC_MPSS << 16 | IPCC_SMP2P);
		}
	}
	if (smp2p_restart_acks && ((theirs->flags & SMP2P_RESTART_DONE) != 0) != smp2p_restart_acked) {
		smp2p_restart_acked = !smp2p_restart_acked;
		printf("mpss: %u: the DSP's flags say it has restarted (%#x): answered in our flags (bit 1 = %u), and its SMP2P doorbell\n",
		    step, theirs->flags, smp2p_restart_acked);
		smem_poke(our_item + SMP2P_AT_FLAGS, (ours.flags & ~SMP2P_RESTART_ACK) | (smp2p_restart_acked ? SMP2P_RESTART_ACK : 0));
		settle();
		wr(ipcc.base + IPCC_SEND, IPCC_MPSS << 16 | IPCC_SMP2P);
	}
}

/* Linux's qcom_q6v5_request_stop(): our bit "stop", the DSP's "stop ack" waited for, our bit taken back. */
static bool
dsp_ask_to_stop(uint32_t bound_ms)
{
	struct smp2p ours, theirs;
	uint32_t at = our_item_find(), state, value_at;
	uint64_t asked, now;
	int entry = -1;

	if (at == 0 || !smem_peek(at, &ours, sizeof(ours)) || ours.magic != SMP2P_MAGIC || (ours.version & 0xff) != SMP2P_VERSION ||
	    (entry = smp2p_entry(&ours, OUR_ENTRY_STOP)) < 0) {
		printf("mpss: %u: the DSP is not asked to stop first: there is no SMP2P item of ours to ask it with\n", step);
		return false;
	}
	if (!dsp_words(&theirs) || smp2p_entry(&theirs, "slave-kernel") < 0) {
		printf("mpss: %u: the DSP is not asked to stop first: its item has no entry to answer in\n", step);
		return false;
	}
	state = dsp_state(&theirs);
	if (state & DSP_STOP_ACK) {
		printf("mpss: %u: the DSP is not asked to stop: its entry says %#x, that it has stopped when asked before\n", step, state);
		return true;
	}
	if (!(state & DSP_READY) || (state & DSP_FATAL)) {
		printf("mpss: %u: the DSP is not asked to stop first: its entry says %#x, not \"up\"\n", step, state);
		return false;
	}
	need(&ipcc);
	value_at = at + SMP2P_AT_VALUE((uint32_t)entry);
	printf("mpss: %u: about to ask the DSP to stop: bit 0 of our entry \"%s\" at %#x, and its SMP2P doorbell\n", step,
	    OUR_ENTRY_STOP, smem_phys + value_at);
	snprintf(last_write, sizeof(last_write), "step %u asked the modem to stop", step);
	smem_poke(value_at, ours.entry[entry].value | DSP_STOP);
	settle();
	wr(ipcc.base + IPCC_SEND, IPCC_MPSS << 16 | IPCC_SMP2P);
	asked = now = now_us();
	while (now - asked < bound_ms * 1000ull) {
		if (dsp_words(&theirs) && (dsp_state(&theirs) & (DSP_STOP_ACK | DSP_FATAL))) {
			break;
		}
		sleep_us(200);
		now = now_us();
	}
	state = dsp_words(&theirs) ? dsp_state(&theirs) : 0;
	printf("mpss: %u: %s after %llu.%03llu ms; its entry says %#x\n", step, state & DSP_STOP_ACK ?
	    "THE MODEM ACKNOWLEDGES THE STOP" : "THE MODEM DOES NOT ACKNOWLEDGE THE STOP", (now - asked) / 1000,
	    (now - asked) % 1000, state);
	smem_poke(value_at, ours.entry[entry].value & ~DSP_STOP);
	settle();
	wr(ipcc.base + IPCC_SEND, IPCC_MPSS << 16 | IPCC_SMP2P);
	return (state & DSP_STOP_ACK) != 0;
}

static void link_stop(void);

static struct {
	uint32_t at, file_size, memory_size;
} pm_seg[MAX_SEGMENTS];
static unsigned pm_segs;
static uint32_t pm_size;

static bool
pm_contains(const char *hay, const char *needle)
{
	size_t nlen = strlen(needle);

	if (nlen == 0) {
		return true;
	}
	for (const char *p = hay; *p != 0; p++) {
		if (*p == *needle && strncmp(p, needle, nlen) == 0) {
			return true;
		}
	}
	return false;
}

/*
 * modem_postmortem(): scan the modem's zeroed BSS tails (memsz past filesz) after TrustZone has
 * released the region via SCM_PAS_SHUTDOWN(4) == 0. Adapted from modem_postmortem.c: uses pm_seg[]
 * snapshotted before image_forget() frees image.header, avoids strstr(), unmaps cleanly, guards
 * against panic-path (leaving) calls, fast-skips zeroed 8-byte words, and records first nonzero
 * binary words for segments with no matching strings. Opt-in via modem_dump=1 (default off).
 */
static unsigned
modem_postmortem_scan(const volatile uint8_t *va, uint64_t base, uint32_t map_size)
{
	static const char *const want[] = {
		"rror", "ERR", "ssert", "ASSERT", "atal", "xception", "rash", "ail", ".c:",
		"anic", "ANIC", "bort", "BORT", "SFR", "wdog", "WDOG", "IPA", "GLINK", "SMP2P", "QMI",
	};
	uint32_t seen[64] = { 0 };
	unsigned shown = 0, kept = 0, dirty_segs = 0;
	uint64_t total_written = 0;

	/* Verify whether TrustZone scrubbed the whole region on SCM_PAS_SHUTDOWN(4). */
	if (pm_segs > 0 && pm_seg[0].file_size >= 16 && pm_seg[0].at <= map_size &&
	    16u <= map_size - pm_seg[0].at) {
		uint32_t h0 = *(const volatile uint32_t *)(va + pm_seg[0].at);
		uint32_t h1 = *(const volatile uint32_t *)(va + pm_seg[0].at + 4);
		uint32_t h2 = *(const volatile uint32_t *)(va + pm_seg[0].at + 8);
		uint32_t h3 = *(const volatile uint32_t *)(va + pm_seg[0].at + 12);

		tell("mpss: dump: seg0 head @%#llx: %08x %08x %08x %08x%s\n",
		    (unsigned long long)(base + pm_seg[0].at), h0, h1, h2, h3,
		    (h0 | h1 | h2 | h3) == 0 ? " (zeroed by TZ)" : "");
	}

	for (unsigned i = 0; i < pm_segs; i++) {
		uint64_t from, to, written = 0, first_off = 0;
		uint32_t fw[4] = { 0, 0, 0, 0 };
		bool have_first = false;
		char text[96];
		unsigned n = 0;

		if (pm_seg[i].memory_size <= pm_seg[i].file_size) {
			continue;
		}
		if (pm_seg[i].at > map_size || pm_seg[i].memory_size > map_size - pm_seg[i].at) {
			continue;
		}
		from = ((uint64_t)pm_seg[i].at + pm_seg[i].file_size + 7ull) & ~7ull;
		to = ((uint64_t)pm_seg[i].at + pm_seg[i].memory_size) & ~7ull;
		if (from >= to || to > map_size) {
			continue;
		}
		for (uint64_t at = from; at < to; at += 8) {
			uint64_t word = *(const volatile uint64_t *)(va + at);

			if (word == 0 && n == 0) {
				continue;
			}
			if (word != 0) {
				written += 8;
				if (!have_first) {
					have_first = true;
					first_off = at;
					for (unsigned w = 0; w < 4 && at + (uint64_t)(w + 1) * 4 <= to; w++) {
						fw[w] = *(const volatile uint32_t *)(va + at + (uint64_t)w * 4);
					}
				}
			}
			for (unsigned b = 0; b < 8; b++) {
				char c = (char)(word >> (8 * b));

				if (c >= 0x20 && c < 0x7f) {
					if (n < sizeof(text) - 1) {
						text[n++] = c;
					}
					continue;
				}
				if (n >= 8 && shown < 60) {
					bool telling = false;
					uint32_t sum = 5381;

					text[n] = 0;
					for (unsigned w = 0; w < sizeof(want) / sizeof(want[0]); w++) {
						if (pm_contains(text, want[w])) {
							telling = true;
							break;
						}
					}
					for (unsigned k = 0; k < n; k++) {
						sum = sum * 33u + (uint8_t)text[k];
					}
					for (unsigned k = 0; k < 64 && telling; k++) {
						if (seen[k] == sum) {
							telling = false;
						}
					}
					if (telling) {
						seen[kept++ % 64] = sum;
						shown++;
						tell("mpss: dump: %#llx: %s\n", (unsigned long long)(base + at + b - n), text);
					}
				}
				n = 0;
			}
		}
		if (written != 0) {
			dirty_segs++;
			total_written += written;
			tell("mpss: dump: seg %u at %#llx: wrote %llu/%llu B (first +%#llx: %08x %08x %08x %08x)\n",
			    i, (unsigned long long)(base + pm_seg[i].at), (unsigned long long)written,
			    (unsigned long long)(to - from), (unsigned long long)first_off, fw[0], fw[1], fw[2], fw[3]);
		}
	}
	tell("mpss: dump: done (%u segs scanned, %u dirty, %llu B written, %u strings)\n",
	    pm_segs, dirty_segs, (unsigned long long)total_written, shown);
	return shown;
}

static void
modem_postmortem(uint64_t base)
{
	vm_offset_t va;

	if (pm_segs == 0 || pm_size == 0 || pm_size > mpss_memory_size) {
		tell("mpss: dump: skipped (no saved segment map: segs=%u size=%#x limit=%#x)\n",
		    pm_segs, pm_size, mpss_memory_size);
		return;
	}
	settle();
	va = ml_io_map_unmappable((vm_offset_t)base, (vm_size_t)pm_size, VM_WIMG_WCOMB);
	if (va == 0) {
		tell("mpss: dump: the region could not be mapped (%#x B at %#llx)\n",
		    pm_size, (unsigned long long)base);
		return;
	}
	(void)modem_postmortem_scan((const volatile uint8_t *)va, base, pm_size);
	ml_io_unmap(va, (vm_size_t)pm_size);
}

/* Asked to stop, then shut down by TrustZone, then the always-on processor told that the image is gone. */
static bool
dsp_shutdown(const char *why)
{
	uint64_t answer = ~0ull;
	int32_t result;

	printf("mpss: %u: %s: the modem is asked to stop, then TrustZone to shut it down\n", step, why);
	if (!leaving) {
		link_stop();
	}
	stopped_by_its_word = dsp_ask_to_stop(leaving ? 2000 : 5000);
	result = scm("to shut the modem down", SCM_PAS_SHUTDOWN, SCM_ONE_VALUE, pas_mpss, 0, 0, 0, &answer);
	if (result != 0 || answer != 0) {
		printf("mpss: %u: TRUSTZONE DOES NOT SHUT THE MODEM DOWN: the call returns %d, its answer is %#llx\n", step, result,
		    answer);
		return false;
	}
	printf("mpss: %u: THE MODEM IS SHUT DOWN\n", step);
	if (!leaving && option("modem_dump")) {
		modem_postmortem(mpss_memory);
	}
	if (ipa_loaded) {
		ipa_firmware_stop();
		ipa_loaded = false;
	}
	if (!leaving) {
		rmtfs_share(false);
	}
	need(&ipcc);
	wr(ipcc.base + IPCC_DISABLE, IPCC_MPSS << 16 | IPCC_SMP2P);
	wdog_detach();
	doorbells();
	dsp_started = false;
	mailbox_send("{class: image, res: load_state, name: modem, val: off}");
	if (rails_asked) {
		rails(0);
		rails_asked = false;
	}
	if (xo_asked) {
		xo_vote(false);
		xo_asked = false;
	}
	if (rproc_bw_asked) {
		rproc_bw_vote(false);
		rproc_bw_asked = false;
	}
	if (ce0_asked) {
		uint32_t ce0_at = 0;

		if (rail_position("CE0", 0, &ce0_at) >= 0 && ce0_at != 0) {
			rpmh_command("CE0", BCM_VOTE(false, 0));
		}
		ce0_asked = false;
	}
	return true;
}

/* ---- step 4: TrustZone takes the header ------------------------------------------------------------ */

/*
 * The pages TrustZone is handed (the header of an image, the IPA's) are made early: every PAS_INIT_IMAGE TrustZone has taken
 * on Garnet (the GPU's zap shader, the Wi-Fi DSP, the audio DSP; 20 boots) was given a page the allocator found in the first
 * seconds, between 0x8c7000000 and 0x8cd200000, and the modem's, asked for after twenty seconds and 215 MB of firmware
 * read, came from 0x93e4b0000 / 0x944cb4000 and was refused (-3145797; r60, r61). A page of the kernel's own image (tried in
 * r62, 0x8c4211000) was worse: the call never returned and the phone went down (log 20261217-132216), so TrustZone is
 * not asked about such memory again. The pages are made when the driver starts (a fraction of a second into the boot),
 * kept, and lent out: one for each try of the modem's header, one for the IPA's.
 */
#define TZ_EARLY_PAGES  14              /* probes, two tries at the modem's header, the IPA's */
#define TZ_BLOCK_BYTES  0x100000        /* one megabyte, aligned to one: nothing else of the kernel's is near these pages */
#define TZ_PAGE_STRIDE  0x10000
static vm_offset_t tz_block;
static vm_offset_t tz_early_page[TZ_EARLY_PAGES];
static bool tz_early_taken[TZ_EARLY_PAGES];

static bool
alloc_tz_page_fresh(vm_offset_t *page)
{
	return kmem_alloc(kernel_map, page, PAGE_SIZE, KMA_KOBJECT | KMA_ZERO | KMA_DATA, VM_KERN_MEMORY_IOKIT) == KERN_SUCCESS;
}

/*
 * r87 (log 20261217-172013) and the hypervisor's own dump of that crash (rawdump: "Unhandled trap from VM 3, ESR_EL2 =
 * 0xbe000011" twice, 337 us apart, on CPU 7, then the watchdog's bite 15 s later; 0xbe000011 is an SError, uncontainable,
 * asynchronous) say that TrustZone refuses a header of zeroes cleanly (-3145738) and that the real header ends the VM with an
 * SError inside or right after the call, whichever page it is in. An SError is a bus error that came back late: the usual
 * cause is a cache line of ours written back to memory that was locked meanwhile. So the pages TrustZone is handed are in a
 * block of their own, megabyte-aligned, flushed whole after the allocator zeroed it, never written again, and the header's
 * page is kept (Linux keeps the metadata until the image is started, qcom_scm_pas_metadata_release).
 */
/*
 * Android starts the audio DSP, then the modem (15.0 s, "powering up 4080000.remoteproc-mss"), and the Wi-Fi DSP only after
 * (18.4 s, icnss2 "WLAN FW is ready"; CDSP not at boot): its modem's header meets TrustZone with no other DSP started by us.
 * Here the Wi-Fi DSP has run since the first second and the audio DSP's thread runs beside the modem's, and the header is the one
 * call that has ended the phone. With modem=1 the Wi-Fi and the audio DSP's threads wait until the modem's header is taken or refused
 * (modem_first=0: not; two minutes at most), asked through hakios_mpss_early_pending().
 */
static volatile bool early_pending;

bool
hakios_mpss_early_pending(void)
{
	return early_pending;
}

static void
make_tz_early_pages(void)
{
	uint64_t pool_pa = 0x9d000000ull;
	bool low = false;

	/*
	 * The K90 port (iola1999/hackios-xnu-kernel, annibale_ipa.c) found that its TrustZone "rejects metadata headers >= 4 GiB and pins
	 * SHM bridges until AUTH_AND_RESET": the headers of the modem and the IPA go in a pool below 4 GiB, three slots of 64 KiB, never
	 * reused. On Garnet every header TrustZone has taken for the GPU, the Wi-Fi DSP and the audio DSP was above 4 GiB (0x8c7...), and the
	 * modem's, in 0x8c8... or 0x93.., was refused (-3145797) or ended the phone (r60-r90), or, as one input in log 20261221-104611, was never
	 * answered. All of the kernel's own memory is above 4 GiB (the loader's low DMA pool is 0 here: UEFI has none to give), so the pool is a
	 * range of the PIL area that is plain RAM to Android (/proc/iomem 9a200000-9f4fffff), that the UEFI's map keeps as reserved, and that
	 * nothing of ours uses (the RMTFS buffer is 0x9c700000..0x9c97ffff): 1 MiB at 0x9d000000 (modem_tz_pa=ADDRESS, 0: not).
	 * Android's own metadata is a dma_alloc_coherent page below 4 GiB as well.
	 */
	PE_parse_boot_argn("modem_tz_pa", &pool_pa, sizeof(pool_pa));
	if (tz_block == 0 && pool_pa != 0 && pool_pa + TZ_BLOCK_BYTES <= 0x100000000ull) {
		vm_offset_t mapped = ml_io_map_unmappable((vm_offset_t)pool_pa, TZ_BLOCK_BYTES, VM_WIMG_DEFAULT);

		if (mapped != 0) {
			tz_block = mapped;
			low = true;
			bzero((void *)tz_block, TZ_BLOCK_BYTES);
			hakios_cache_flush(tz_block, tz_block + TZ_BLOCK_BYTES);
			settle();
			printf("mpss: init: a pool for TrustZone's headers BELOW 4 GiB: one megabyte at %#llx\n", pool_pa);
		}
	}
	if (tz_block == 0) {
		if (kmem_alloc_contig(kernel_map, &tz_block, TZ_BLOCK_BYTES, TZ_BLOCK_BYTES - 1, 0x7fffffff, 0,
		    KMA_KOBJECT | KMA_ZERO | KMA_DATA, VM_KERN_MEMORY_IOKIT) != KERN_SUCCESS) {
			tz_block = 0;
		} else {
			hakios_cache_flush(tz_block, tz_block + TZ_BLOCK_BYTES);
			settle();
			printf("mpss: init: a block for TrustZone's headers (above 4 GiB: the pool is not there), one megabyte of its own, at %#llx\n",
			    (uint64_t)kvtophys(tz_block));
		}
	}
	for (unsigned i = 0; i < TZ_EARLY_PAGES; i++) {
		if (tz_early_page[i] != 0) {
			continue;
		}
		if (tz_block != 0) {
			tz_early_page[i] = tz_block + i * TZ_PAGE_STRIDE;
		} else if (!alloc_tz_page_fresh(&tz_early_page[i])) {
			continue;
		}
		printf("mpss: init: page %u for TrustZone's headers at %#llx%s\n", i, low ? pool_pa + i * TZ_PAGE_STRIDE : (uint64_t)kvtophys(tz_early_page[i]),
		    low ? " (below 4 GiB)" : "");
	}
}

static bool
alloc_tz_page_early(vm_offset_t *page)
{
	for (unsigned i = 0; i < TZ_EARLY_PAGES; i++) {
		if (tz_early_page[i] != 0 && !tz_early_taken[i]) {
			tz_early_taken[i] = true;
			bzero((void *)tz_early_page[i], PAGE_SIZE);
			*page = tz_early_page[i];
			return true;
		}
	}
	return false;
}

static bool
alloc_tz_page(vm_offset_t *page)
{
	return alloc_tz_page_early(page) || alloc_tz_page_fresh(page);
}

/* A page given back: an early one is only marked free again. */
static void
free_tz_page(vm_offset_t page)
{
	for (unsigned i = 0; i < TZ_EARLY_PAGES; i++) {
		if (page == tz_early_page[i]) {
			tz_early_taken[i] = false;
			return;
		}
	}
	kmem_free(kernel_map, page, PAGE_SIZE);
}

/*
 * r88 (log 20261219-114944, adsp=0 and no Wi-Fi: no other DSP, the header's pages alone in a block of their own, the pre-header votes
 * done): a header of zeroes is refused cleanly (-3145738) and the real one ends the phone again, so the crash is in what TrustZone
 * does with a header that looks right. Headers that go wrong in steps say where, one TrustZone call each, the worst last: the ELF header
 * and the program headers alone with the hash segment zeroed (a valid ELF, nothing to check it against), then the whole header with one
 * bit of its signature changed (everything there, the signature wrong), then the real one. The first that ends the phone is the stage.
 */
static void
header_probe(const char *what, const uint8_t *header, size_t length, size_t flip)
{
	vm_offset_t page = 0;
	uint64_t answer = ~0ull;
	int32_t result;

	if (!alloc_tz_page(&page)) {
		tell("mpss: %u: probe (%s): no page\n", step, what);
		return;
	}
	if (length > PAGE_SIZE) {
		length = PAGE_SIZE;
	}
	memcpy((void *)page, header, length);
	if (flip < length) {
		((uint8_t *)page)[flip] ^= 0x01;
	}
	hakios_cache_flush(page, page + PAGE_SIZE);
	settle();
	tell("mpss: %u: probe (%s): %zu bytes in a page at %#llx\n", step, what, length, (uint64_t)kvtophys(page));
	result = scm("to see what TrustZone says of a header that goes wrong", SCM_PAS_INIT_IMAGE, SCM_VALUE_AND_BUFFER, pas_mpss,
	    kvtophys(page), 0, 0, &answer);
	tell("mpss: %u: probe (%s): TrustZone returns %d (%#x), its answer is %#llx\n", step, what, result, (uint32_t)result, answer);
}

/* What was asked before the header (AOSS load_state, rails, crypto engine bus), given back when the header is not taken. */
static bool prevoted;
static bool prevoted_qmp;

static void
pre_votes_given_back(void)
{
	uint32_t at = 0;

	if (prevoted_qmp) {
		mailbox_send("{class: image, res: load_state, name: modem, val: off}");
		prevoted_qmp = false;
	}
	if (prevoted) {
		rails(0);
		if (ce0_asked && rail_position("CE0", 0, &at) >= 0 && at != 0) {
			rpmh_command("CE0", BCM_VOTE(false, 0));
			ce0_asked = false;
		}
		prevoted = false;
	} else if (ce0_asked) {
		if (rail_position("CE0", 0, &at) >= 0 && at != 0) {
			rpmh_command("CE0", BCM_VOTE(false, 0));
		}
		ce0_asked = false;
	}
}

static uint32_t
mpss_mem_setup_size(void)
{
	/* Live Garnet remoteproc-mss passes reloc_size (image.size = 0xd700000), not full DT region (0xe600000). */
	if (!option("modem_full_mem") && image.size != 0 && image.size <= mpss_memory_size) {
		return image.size;
	}
	return mpss_memory_size;
}

static bool
step_header_body(void)
{
	struct smp2p words;
	vm_offset_t page = 0;
	uint64_t answer = ~0ull;
	int32_t result = -1;
	bool accepted = false, skip_real = false;

	if (image.segments == 0) {
		return false;
	}
	if (dsp_words(&words)) {
		show_words("the DSP has left words in the shared memory", &words);
		announce("ask TrustZone to shut down an modem that a kernel before this one may have left running");
		if (!dsp_shutdown("it may be running")) {
			return false;
		}
		if (!stopped_by_its_word && !option("modem_again")) {
			printf("mpss: %u: THE MODEM IS NOT STARTED AGAIN: it was shut down without having acknowledged a stop, and "
			    "with the Wi-Fi's DSP a start after that reset the phone (modem_again=1 to try all the same)\n", step);
			return false;
		}
	} else {
		printf("mpss: %u: the DSP has left nothing in the shared memory: it has not run since the phone was started\n", step);
	}

	announce("hand the image's header to TrustZone to check its signature (image 4), in a page of ours");
	/*
	 * Android's modem node asks for more than a page before TrustZone sees the header: cx and mx at level 384 (cx-uV-uA = <384
	 * 100000>), the XO, a path from the crypto engine to the DDR (crypto_ddr) and one for the modem itself (rproc_ddr), and the
	 * always-on processor told (qcom,qmp). Both of r62's tries with a page TrustZone knows (0x8c4211000 in the image, 0x8c8754000
	 * early) ended the phone in Qualcomm's crash dump inside the call, within 100 ms, where a late page was refused with an error;
	 * the images that go through (the GPU's, the Wi-Fi DSP's, the audio DSP's) are started with none of these. So, first, what
	 * Linux gives the modem's node before its load: the rails and the crypto engine's bus (modem_prevote=0: not). Then a page of
	 * zeroes as the modem's header, which can only be refused: a phone that ends here ends whatever the header says, a phone
	 * that does not has a header TrustZone cannot take (modem_probe=0: not).
	 */
	{
		uint32_t prevote = 1, probe = 0, ab = 0;

		PE_parse_boot_argn("modem_prevote", &prevote, sizeof(prevote));
		PE_parse_boot_argn("modem_probe", &probe, sizeof(probe));
		PE_parse_boot_argn("modem_ab", &ab, sizeof(ab));
		last_prevote_used = prevote != 0;
		last_ab_used = ab != 0 && probe == 0;
		if (prevote != 0) {
			uint32_t at = 0;
			bool rails_asked = rails(384);
			bool crypto_asked = rail_position("CE0", 0, &at) >= 0 && at != 0 && rpmh_command("CE0", BCM_VOTE(true, 0x3fffu));
			/*
			 * Live Garnet qcom_q6v5_pas.ko parrot_mpss_resource sets load_state=1 (unlike ADSP/WPSS=0).
			 * Send load_state=on before PAS_INIT_IMAGE (and roll back on failure) so AOSS/TZ has modem
			 * load state asserted when handling pas=4.
			 */
			bool qmp_asked = mailbox_send("{class: image, res: load_state, name: modem, val: on}");

			ce0_asked = crypto_asked;
			prevoted = rails_asked || crypto_asked;
			prevoted_qmp = qmp_asked;
			tell("mpss: %u: before the header: the rails %s, the crypto engine's bus (CE0) %s, AOP load_state %s\n", step,
			    rails_asked ? "asked" : "NOT asked", crypto_asked ? "asked" : "NOT asked (RPMh has none)",
			    qmp_asked ? "on" : "NOT sent");
		}
		if (ab != 0 && probe == 0 && image.header_size >= 72) {
			/*
			 * The A/B (Claude round 7): the 31-phdr header with only the hash segment's entry, using a page from
			 * the pool below 4 GiB (modem_tz_pa, default 0x9d000000). Answered => the page's address below 4 GiB
			 * is what TrustZone required, and the real header follows.
			 */
			uint32_t ehdr_size = 0;

			memcpy(&ehdr_size, image.header + 52 + 16, sizeof(ehdr_size));
			if (ehdr_size == 52 + 31 * 32) {
				uint8_t split[52 + 31 * 32];

				memcpy(split, image.header, ehdr_size);
				bzero(split + 52, 30 * 32);
				header_probe("ab: 31 phdrs, hash desc only (low pool)", split, ehdr_size, ~(size_t)0);
			}
		}
		if (probe != 0 && alloc_tz_page(&page)) {
			uint64_t refused = ~0ull;
			int32_t zero;

			hakios_cache_flush(page, page + PAGE_SIZE);
			settle();
			tell("mpss: %u: probe: a page of zeroes as image %u's header at %#llx\n", step, pas_mpss, (uint64_t)kvtophys(page));
			zero = scm("to be refused a header of zeroes", SCM_PAS_INIT_IMAGE, SCM_VALUE_AND_BUFFER, pas_mpss, kvtophys(page), 0, 0,
			    &refused);
			page = 0;     /* (the page stays taken: no page of these is used twice) */
			tell("mpss: %u: probe: TrustZone returns %d (%#x), its answer is %#llx (a header of zeroes is refused: it does not end the phone)\n",
			    step, zero, (uint32_t)zero, refused);
		}
		if (probe > 1) {
			uint8_t mini[52 + 2 * 32];
			uint32_t ehdr_size = 0;

			/*
			 * Minimal ELF32 header + 2 empty phdrs (p_paddr=0, zero hash segment) BEFORE the real 31-phdr
			 * probe: r89 (134628) died on the 1044-byte ELF+31-phdrs probe with zeroed hashes. If this
			 * minimal ELF also ends the phone, TZ dies entering PAS init for pas=4 before parsing phdrs.
			 */
			bzero(mini, sizeof(mini));
			memcpy(mini, "\177ELF\1\1\1", 7);
			mini[16] = 2;                   /* ET_EXEC */
			mini[18] = 164;                 /* EM_QDSP6 */
			mini[20] = 1;                   /* EV_CURRENT */
			mini[28] = 52;                  /* e_phoff */
			mini[40] = 52;                  /* e_ehsize */
			mini[42] = 32;                  /* e_phentsize */
			mini[44] = 2;                   /* e_phnum */
			header_probe("minimal ELF32 + 2 empty phdrs (p_paddr=0)", mini, sizeof(mini), ~(size_t)0);

			if (image.header_size >= 72) {
				memcpy(&ehdr_size, image.header + 52 + 16, sizeof(ehdr_size));       /* the first program header's p_filesz */
			}
			if (ehdr_size == 0 || ehdr_size >= image.header_size) {
				ehdr_size = 1044;
			}
			/*
			 * r133 (234505) & r135 (104611):
			 *   - zero page -> -3145738 (0xffcffff6)
			 *   - minimal ELF32 + 2 empty phdrs -> -3145741 (0xffcffff3)
			 *   - 31 phdrs, ph[0] only (ph[1..30] zeroed) -> -3145741 (0xffcffff3)
			 *   - 31 phdrs, hash desc zeroed (ph[0]+ph[1..29] only) -> -3145741 (0xffcffff3)
			 *   - 31 phdrs, hash desc only (ph[0..29] zeroed, hash bytes zeroed) -> CRASH (core 0x200)
			 *   - 31 phdrs, PT_LOAD zeroed (ph[0]+ph[30] only) -> CRASH (core 0x400 in r133)
			 * Keep the known-crashing ph[30] probes behind modem_probe=3 so modem_probe=2 stays safe.
			 */
			if (ehdr_size == 52 + 31 * 32) {
				uint8_t split[52 + 31 * 32];

				memcpy(split, image.header, ehdr_size);
				bzero(split + 52 + 32, 30 * 32);
				header_probe("31 phdrs, ph[0] only (ph[1..30] zeroed)", split, ehdr_size, ~(size_t)0);

				memcpy(split, image.header, ehdr_size);
				bzero(split + 52 + 30 * 32, 32);
				header_probe("31 phdrs, hash desc zeroed (ph[0]+ph[1..29] only)", split, ehdr_size, ~(size_t)0);

				if (probe > 2) {
					memcpy(split, image.header, ehdr_size);
					bzero(split + 52, 30 * 32);
					header_probe("31 phdrs, hash desc only (ph[0..29] zeroed)", split, ehdr_size, ~(size_t)0);

					memcpy(split, image.header, ehdr_size);
					bzero(split + 52 + 32, 29 * 32);
					header_probe("31 phdrs, PT_LOAD zeroed (ph[0]+ph[30] only)", split, ehdr_size, ~(size_t)0);
				}
			}
			if (probe > 2) {
				header_probe("the ELF header and program headers alone", image.header, ehdr_size, ~(size_t)0);
				header_probe("the whole header, one bit of its signature changed", image.header, image.header_size, image.header_size - 16);
			}
		}
	}
	/*
	 * Two tries, each with what it says: 0, a page made early (the kind every other image's header has been taken from); 1,
	 * after TrustZone is asked to forget an image 4 that might be half-taken (as the GPU's zap shader is before its start),
	 * another. The answer of each is told with the page's physical address, so that a log says whether the address, the
	 * state or the header is what TrustZone refuses.
	 */
	for (unsigned attempt = 0; attempt < 2 && !accepted && !skip_real; attempt++) {
		if (attempt == 1) {
			uint64_t forgotten = ~0ull;
			int32_t forget = scm("to forget an image 4 that may be half-taken", SCM_PAS_SHUTDOWN, SCM_ONE_VALUE, pas_mpss, 0, 0, 0,
			    &forgotten);

			tell("mpss: %u: TrustZone is asked to forget image 4: it returns %d, its answer is %#llx\n", step, forget, forgotten);
		}
		if (!alloc_tz_page(&page)) {
			tell("mpss: %u: no page for try %u\n", step, attempt);
			continue;
		}
		memcpy((void *)page, image.header, image.header_size);
		hakios_cache_flush(page, page + PAGE_SIZE);
		settle();
		tell("mpss: %u: try %u: the header (%u bytes, %u segments) in a page at %#llx\n", step, attempt, image.header_size,
		    image.segments, (uint64_t)kvtophys(page));
		answer = ~0ull;
		result = scm("to take the modem's header", SCM_PAS_INIT_IMAGE, SCM_VALUE_AND_BUFFER, pas_mpss, kvtophys(page), 0, 0, &answer);
		page = 0;         /* (kept, taken, until the image is started: Linux keeps the metadata that long) */
		if (result == 0 && answer == 0) {
			break;
		}
		tell("mpss: %u: TRUSTZONE DOES NOT TAKE THE HEADER (try %u): the call returns %d (%#x), its answer is %#llx\n", step, attempt,
		    result, (uint32_t)result, answer);
	}
	if (accepted) {
		result = 0;
		answer = 0;
		tell("mpss: %u: TRUSTZONE TOOK THE HEADER WITH ITS HASH SEGMENT'S p_offset MENDED: this is the header to hand over\n", step);
	}
	if (skip_real) {
		tell("mpss: %u: the header as it is has ended the phone three times (r87-r89) and is not sent again (modem_unpatched=1 to send it)\n", step);
	}
	if (result != 0 || answer != 0) {
		pre_votes_given_back();
		return false;
	}
	printf("mpss: %u: TRUSTZONE ACCEPTS THE MODEM'S SIGNATURE FROM THIS KERNEL\n", step);

	{
		uint32_t mem_setup_size = mpss_mem_setup_size();

		announce("tell TrustZone where the image will be (image.size, matching live remoteproc-mss trace)");
		result = scm("where the image will be", SCM_PAS_MEM_SETUP, SCM_THREE_VALUES, pas_mpss, mpss_memory, mem_setup_size, 0, &answer);
		if (result != 0 || answer != 0) {
			tell("mpss: %u: TRUSTZONE DOES NOT TAKE THE PLACE: the call returns %d, its answer is %#llx\n", step, result, answer);
			return false;
		}
		printf("mpss: %u: TrustZone takes the place: %#x bytes at %#x (region %#x, image %#x)\n", step, mem_setup_size, mpss_memory,
		    mpss_memory_size, image.size);
	}
	return true;
}

/* The step, and then the Wi-Fi and the audio DSP's threads (modem_first) are let go: its header has been taken or refused. */
static bool
step_header(void)
{
	bool taken = step_header_body();

	early_pending = false;
	return taken;
}

/* ---- step 5: the image, in the DSP's memory --------------------------------------------------------- */

static bool image_written;

static uint64_t
segment_word(unsigned s, uint32_t at)
{
	uint64_t word = 0;

	for (unsigned b = 0; b < 8 && at + b < image.segment[s].file_size; b++) {
		word |= (uint64_t)image.segment[s].file[at + b] << (8 * b);
	}
	return word;
}

/* A segment written at its place: words of eight where it begins on one, bytes where it does not or at its end. */
static void
segment_put(volatile uint8_t *dsp_memory, unsigned s)
{
	uint32_t at = image.segment[s].at, size = image.segment[s].memory_size, i = 0;

	if ((at & 7) == 0) {
		volatile uint64_t *to = (volatile uint64_t *)(dsp_memory + at);

		for (; i + 8 <= size; i += 8) {
			to[i / 8] = segment_word(s, i);
		}
	}
	for (; i < size; i++) {
		dsp_memory[at + i] = i < image.segment[s].file_size ? image.segment[s].file[i] : 0;
	}
}

/* ... and read back: how many words of eight (or bytes, where it is not written by words) differ. */
static uint64_t
segment_check(volatile uint8_t *dsp_memory, unsigned s)
{
	uint32_t at = image.segment[s].at, size = image.segment[s].memory_size, i = 0;
	uint64_t wrong = 0;

	if ((at & 7) == 0) {
		volatile uint64_t *from = (volatile uint64_t *)(dsp_memory + at);

		for (; i + 8 <= size; i += 8) {
			wrong += from[i / 8] != segment_word(s, i);
		}
	}
	for (; i < size; i++) {
		wrong += dsp_memory[at + i] != (i < image.segment[s].file_size ? image.segment[s].file[i] : 0);
	}
	return wrong;
}

static bool
step_image(void)
{
	volatile uint8_t *dsp_memory;
	uint64_t written = 0, cleared = 0, wrong = 0, began;

	if (image.segments == 0) {
		return false;
	}
	announce("put the image's segments into the modem's memory, with zeroes where a segment is longer than its file, and read them back");
	printf("mpss: %u: target memory %#x (%u MB, image %#x)\n", step, mpss_memory, mpss_memory_size / (1024u * 1024u), image.size);
	dsp_memory = (volatile uint8_t *)ml_io_map_unmappable(mpss_memory, image.size, VM_WIMG_WCOMB);
	if (dsp_memory == NULL) {
		printf("mpss: %u: the modem's memory cannot be mapped (%#x bytes)\n", step, image.size);
		return false;
	}
	snprintf(last_write, sizeof(last_write), "step %u wrote the image at %#x", step, mpss_memory);
	began = now_us();
	for (unsigned s = 0; s < image.segments; s++) {
		segment_put(dsp_memory, s);
		written += image.segment[s].file_size;
		cleared += image.segment[s].memory_size - image.segment[s].file_size;
	}
	settle();
	for (unsigned s = 0; s < image.segments; s++) {
		wrong += segment_check(dsp_memory, s);
	}
	printf("mpss: %u: %u segments, %llu bytes written and %llu cleared in %llu ms; read back, %llu words or bytes differ\n", step,
	    image.segments, written, cleared, (now_us() - began) / 1000, wrong);
	settle();
	ml_io_unmap((vm_offset_t)dsp_memory, image.size);
	image_written = wrong == 0;
	if (image_written) {
		pm_segs = image.segments;
		pm_size = image.size;
		for (unsigned s = 0; s < image.segments && s < MAX_SEGMENTS; s++) {
			pm_seg[s].at = image.segment[s].at;
			pm_seg[s].file_size = image.segment[s].file_size;
			pm_seg[s].memory_size = image.segment[s].memory_size;
		}
	} else {
		pm_segs = 0;
		pm_size = 0;
	}
	image_forget();                         /* (it is in the modem's memory now: what was read of the root, given back) */
	return image_written;
}

/* ---- step 6: our SMP2P item ------------------------------------------------------------------------ */

static struct block smem_lock = { "shared memory's lock", 0x01f43000, 0x1000 };
#define LOCK_OWNER              0x000
#define LOCK_US                 1u

/* Our item made in the partition, as Linux's qcom_smem_alloc_private() makes one (board/wifi.c: our_item_make()). */
static bool
our_item_make(uint32_t partition, uint32_t item, uint32_t bytes)
{
	struct smem_partition header;
	struct smem_entry entry;
	const uint32_t item_size = (bytes + 7) & ~7u, need_bytes = sizeof(entry) + item_size;
	uint32_t owner = ~0u, at;
	bool made = false;

	lck_mtx_lock(&hakios_smem_alloc_lock);         /* (the Wi-Fi's start allocates under the same hardware lock) */
	need(&smem_lock);
	printf("mpss: %u: about to take the lock (%#x), write an entry for item %u with %u bytes behind it at the partition's mark, "
	    "move the mark by %u, and release the lock\n", step, smem_lock.phys + LOCK_OWNER, item, item_size, need_bytes);
	snprintf(last_write, sizeof(last_write), "step %u took the shared memory's lock", step);
	for (uint32_t ms = 0; ms <= 1000; ms++) {
		wr(smem_lock.base + LOCK_OWNER, LOCK_US);
		owner = rd(smem_lock.base + LOCK_OWNER);
		if (owner == LOCK_US) {
			break;
		}
		sleep_ms(1);
	}
	if (owner != LOCK_US) {
		printf("mpss: %u: THE LOCK IS HELD BY PROCESSOR %u AND STAYS SO FOR A SECOND: nothing is written\n", step, owner);
		lck_mtx_unlock(&hakios_smem_alloc_lock);
		return false;
	}
	if (!smem_peek(partition, &header, sizeof(header)) || header.free_uncached > header.free_cached ||
	    header.free_cached > header.size) {
		printf("mpss: %u: the partition's marks make no sense: nothing is written\n", step);
		goto out;
	}
	for (at = sizeof(header); at < header.free_uncached;) {
		if (!smem_peek(partition + at, &entry, sizeof(entry)) || entry.canary != SMEM_CANARY || entry.item == item ||
		    entry.size > header.size) {
			break;
		}
		at += sizeof(entry) + entry.padding_header + entry.size;
	}
	if (at != header.free_uncached) {
		printf("mpss: %u: the partition's entries do not end at its mark (+%#x, the mark is +%#x), or the item has appeared: "
		    "nothing is written\n", step, at, header.free_uncached);
		goto out;
	}
	if (at + need_bytes > header.free_cached) {
		printf("mpss: %u: no room: %u bytes wanted, %u free: nothing is written\n", step, need_bytes, header.free_cached - at);
		goto out;
	}
	smem_poke(partition + at, SMEM_CANARY | item << 16);
	smem_poke(partition + at + 4, item_size);
	smem_poke(partition + at + 8, item_size - bytes);
	for (uint32_t z = 0; z < item_size; z += 4) {
		smem_poke(partition + at + (uint32_t)sizeof(entry) + z, 0);
	}
	smem_poke(partition + at + 12, 0);
	settle();
	smem_poke(partition + __offsetof(struct smem_partition, free_uncached), at + need_bytes);
	settle();
	made = true;
out:
	wr(smem_lock.base + LOCK_OWNER, 0);
	printf("mpss: %u: the lock is released (it reads %u)\n", step, rd(smem_lock.base + LOCK_OWNER));
	lck_mtx_unlock(&hakios_smem_alloc_lock);
	return made;
}

static void glink_reset(void);

static bool
step_our_item(void)
{
	struct smem_partition header;
	struct smp2p ours;
	uint32_t cacheline = 0, size = 0, partition, name[4] = { 0 };

	announce("look for an SMP2P item of ours (428) in our partition with the modem, make it if there is none, and fill it in");
	partition = smem_partition(SMEM_US, SMEM_MPSS, &cacheline, &size);
	if (partition == 0 || !smem_peek(partition, &header, sizeof(header))) {
		printf("mpss: %u: there is no such partition\n", step);
		return false;
	}
	our_item = our_item_find();
	if (our_item != 0) {
		printf("mpss: %u: item %u is there, at %#x: a kernel before this one made it, and it is used again\n", step,
		    ITEM_SMP2P_OURS, smem_phys + our_item);
	} else {
		if (!our_item_make(partition, ITEM_SMP2P_OURS, sizeof(struct smp2p))) {
			return false;
		}
		our_item = our_item_find();
		if (our_item == 0) {
			printf("mpss: %u: THE ITEM IS NOT FOUND where it was just made\n", step);
			return false;
		}
		printf("mpss: %u: item %u made, at %#x\n", step, ITEM_SMP2P_OURS, smem_phys + our_item);
	}
	/* zeroes; from processor 0 to 1, room for 16 entries, "master-kernel" at zero, feature bit 0; last the version */
	snprintf(last_write, sizeof(last_write), "step %u filled in our SMP2P item", step);
	for (uint32_t at = 0; at < sizeof(ours); at += 4) {
		smem_poke(our_item + at, 0);
	}
	settle();
	smem_poke(our_item, SMP2P_MAGIC);
	smem_poke(our_item + SMP2P_AT_PROCESSORS, SMEM_US | SMEM_MPSS << 16);
	strlcpy((char *)name, OUR_ENTRY_STOP, sizeof(name));
	for (uint32_t word = 0; word < 4; word++) {
		smem_poke(our_item + SMP2P_AT_NAME(0) + 4 * word, name[word]);
	}
	/*
	 * A second entry, "ipa" (dt: qcom,smp2p-ipa-1-out of qcom,smp2p-modem): the IPA driver's answer to the
	 * modem's question whether the IPA's clock is on, as Linux's ipa_smp2p.c gives it: bit 0 "the answer
	 * is valid", bit 1 "the clock is on". The modem, told so, keeps away from the IPA (there is no IPA
	 * driver here). Off unless modem_ipa=1 (valid, off) or 3 (on): with the entry the run of 23 October hung.
	 */
	{
		uint32_t ipa = 3;                       /* (the modem's IPA driver waits for this entry to exist: see the IPA's handshake) */

		PE_parse_boot_argn("modem_ipa", &ipa, sizeof(ipa));
		if (ipa != 0) {
			bzero(name, sizeof(name));
			strlcpy((char *)name, "ipa", sizeof(name));
			for (uint32_t word = 0; word < 4; word++) {
				smem_poke(our_item + SMP2P_AT_NAME(1) + 4 * word, name[word]);
			}
			smem_poke(our_item + SMP2P_AT_VALUE(1), ipa);
			printf("mpss: %u: our entry \"ipa\" = %#x\n", step, ipa);
		} else if (ipa_fw_enabled() != 0) {
			tell("mpss: %u: WARNING: modem_ipa=0 omits SMP2P entry \"ipa\" while modem_ipa_fw=1 -- "
			    "the modem's ipa_ctl task may wait and trigger dog_hb starvation\n", step);
		}
		smem_poke(our_item + SMP2P_AT_COUNTS, 16 | (ipa != 0 ? 2u : 1u) << 16);
	}
	smem_poke(our_item + SMP2P_AT_VERSION, SMP2P_RESTART_ACKS << 8);
	settle();
	smem_poke(our_item + SMP2P_AT_VERSION, SMP2P_RESTART_ACKS << 8 | SMP2P_VERSION);
	settle();
	smp2p_agreed = smp2p_restart_acks = smp2p_restart_acked = false;
	need(&ipcc);
	wr(ipcc.base + IPCC_SEND, IPCC_MPSS << 16 | IPCC_SMP2P);
	if (!smem_peek(our_item, &ours, sizeof(ours)) || ours.magic != SMP2P_MAGIC || smp2p_entry(&ours, OUR_ENTRY_STOP) < 0) {
		printf("mpss: %u: OUR ITEM DOES NOT READ BACK AS WRITTEN\n", step);
		return false;
	}
	show_words("our item reads back", &ours);
	/*
	 * The IPA's item: SMEM_IPA_FILTER_TABLE (497), 0x9000 bytes (dt: qcom,ipa-q6-smem-size of ipa_smmu_ap), which
	 * Android's IPA driver allocates in this partition at its probe (techpack/dataipa, ipa_smmu_ap_cb_probe():
	 * qcom_smem_alloc(SMEM_MODEM, SMEM_IPA_FILTER_TABLE, size)) and maps into the IPA's SMMU context as it is:
	 * the modem puts its filter tables there for the IPA to read. The modem looks for it when its IPA driver
	 * initializes; before the IPA ran here (22 October) an item of 0x2000 made the modem give up before any
	 * service, since it then went on to the unclocked IPA. Now that the IPA runs, made by default, zeroed
	 * (modem_ipa_item=0: not; our SMMU context maps all of DDR, so the item needs no mapping of its own).
	 */
	{
		uint32_t ipa_item = ipa_item_wanted(), ipa_size = 0;

		last_ipa_item_state = 0;
		if (ipa_item != 0) {
			if (smem_item(ipa_item, &ipa_size) != 0) {
				last_ipa_item_state = ipa_item;
				printf("mpss: %u: the IPA's item %u is there already (%u bytes)\n", step, ipa_item, ipa_size);
			} else if (our_item_make(partition, ipa_item, ipa_smem_size)) {
				last_ipa_item_state = ipa_item;
				tell("mpss: %u: THE IPA'S ITEM %u MADE, %#x bytes, zeroed (the modem's filter tables go there)\n", step, ipa_item,
				    ipa_smem_size);
			} else {
				printf("mpss: %u: the IPA's item %u could not be made\n", step, ipa_item);
			}
		} else {
			printf("mpss: %u: skipping SMEM IPA filter item 497 (%s)\n", step,
			    ipa_fw_enabled() ? "modem_ipa_item=0" : "modem_ipa_fw=0");
		}
	}
	glink_reset();
	return true;
}


/* ---- the IPA's firmware, loaded before the modem (Android's pil "ipa_fws") -------------------------- */

/*
 * The IPA (the SoC's packet engine, the modem's path for data) has a small firmware of its own,
 * which Android's IPA driver has TrustZone load before the modem starts (dt: qcom,ipa_fws, image
 * 15, yupik_ipa_fws.mdt + .b*, into reserved-memory ipa_fw@8b700000 and ipa_gsi@8b710000). A modem
 * that goes online without it dies in its LTE downlink task (23 October: "EX:kernel:0x0:enl2_dl",
 * a null pointer, twice of two). Nothing else of the IPA is done here yet: no clock, no tables.
 * modem_ipa_fw=0 leaves it out.
 */
#define PAS_IPA_DEFAULT         15              /* dt: qcom,pas-id of qcom,ipa_fws */
static uint32_t pas_ipa = PAS_IPA_DEFAULT;
/*
 * Where the image goes. Android's pil (its dmesg: "yupik_ipa_fws: loading from 0x8b710000 to 0x8b717000")
 * puts it at the ipa_gsi reservation (0x8b710000, 0xa000; gpu_micro_code follows at 0x8b71a000), not at
 * ipa_fw@8b700000 as the reservations' names suggest; loaded at 0x8b700000 (runs up to 23 of 24 October)
 * TrustZone started it and GSI came up, but the microcontroller never wrote "booted" and the modem,
 * which starts it, never answered INIT_DRIVER. Should the microcontroller fetch its code from DDR at
 * the address Android uses, this is why. modem_ipa_fw_at=ADDRESS chooses (0x8b700000 allows 0x1a000).
 */
static uint32_t ipa_fw_memory = 0x8b710000u, ipa_fw_size = 0xa000u;


/*
 * What the IPA says of itself, read with its clock on: its shared memory register (where the local
 * memory is), the microcontroller's area at the start of that memory (Linux's ipa_uc.c: command,
 * response -- 1 once it has booted --, event, error, hardware state, interface version) and GSI's
 * status (bit 0: the GSI firmware is enabled) and error log, for our execution environment.
 */
static struct block ipa_regs = { "ipa", 0x01e40000, 0x1000 };
static struct block ipa_sram = { "ipa-shared", 0x01e50000, 0x4000 };  /* the local memory: 0x3000 bytes (SHARED_MEM_SIZE) */
static struct block gsi_ee0 = { "gsi-ee0", 0x01e16000, 0x1000 };

static void
ipa_status(const char *when)
{
	uint32_t shared, uc0, uc3, uc5, uc7, uc8, gsi, error;

	need(&ipa_regs);
	need(&ipa_sram);
	need(&gsi_ee0);
	shared = rd(ipa_regs.base + (ipa_version >= 50 ? 0x40u : 0x54u));
	uc0 = rd(ipa_sram.base + 0x00);         /* command (byte 0) */
	uc3 = rd(ipa_sram.base + 0x0c);         /* response (byte 0) */
	uc5 = rd(ipa_sram.base + 0x14);         /* event (byte 0) */
	uc7 = rd(ipa_sram.base + 0x1c);         /* first error address */
	uc8 = rd(ipa_sram.base + 0x20);         /* hw_state (byte 0), warning counter (byte 1) */
	gsi = rd(gsi_ee0.base + 0x000);         /* GSI_STATUS */
	error = rd(gsi_ee0.base + (ipa_version >= 50 ? 0x240u : 0x200u));       /* ERROR_LOG */
	tell("mpss: ipa: %s: shared memory %#x (offset %u, %u bytes); uC command %#x response %#x (%s) event %#x error address %#x "
	    "hw_state %u warnings %u, interface %#x; GSI status %#x (%s), error log %#x\n", when, shared, 8 * (shared >> 16),
	    8 * (shared & 0xffff), uc0 & 0xff, uc3 & 0xff, (uc3 & 0xff) == 1 ? "booted" : "NOT booted", uc5 & 0xff, uc7, uc8 & 0xff,
	    (uc8 >> 8) & 0xff, rd(ipa_sram.base + 0x24) & 0xffff, gsi, gsi & 1 ? "ENABLED" : "NOT ENABLED", error);
	ipa_mem_offset = 8 * (shared >> 16);
	ipa_mem_size = 8 * (shared & 0xffff);
}


/*
 * The IPA's local memory as Linux's ipa_mem_config() and ipa_mem_setup() leave it before the modem
 * is told of it: zeroed, with "canaries" (0xdeadbeef) in the words before the regions that have
 * them (IPA v4.11: ipa_data-v4.11.c), and the register that says where the modem's processing
 * contexts begin. The modem reads this memory for the microcontroller's state and its own tables;
 * what it finds there after power-on is whatever was left.
 */
static void
ipa_memory_init(void)
{
	static const struct {
		uint16_t offset, canaries;
	} regions_v4[] = {
		/* Android's _ipa_init_sram_v3() for IPA 4.11 (its ipa_4_11_mem_part): two before each table and the modem's
		 * headers and processing contexts, one 16 bytes before the NAT table (0x17a0) and the modem's quota statistics
		 * (0x1d00), two before the modem's region (0x27d8), one at the end */
		{ 0x0288, 2 }, { 0x0308, 2 }, { 0x0388, 2 }, { 0x0408, 2 }, { 0x0488, 2 }, { 0x0508, 2 }, { 0x0588, 2 }, { 0x0608, 2 },
		{ 0x0688, 2 }, { 0x0ad0, 2 }, { 0x1794, 1 }, { 0x1cf4, 1 }, { 0x27d8, 2 }, { 0x3000, 1 },
	}, regions_v5[] = {
		/* Linux ipa_data-v5.2.c ipa_mem_local_data (ipam.ko ipa_5_2_mem_part ends at PDN_CONFIG 0x3ee8 + 0x100 = 0x3fe8) */
		{ 0x0288, 2 }, { 0x0308, 2 }, { 0x0388, 2 }, { 0x0408, 2 }, { 0x0488, 2 }, { 0x0528, 2 }, { 0x05c8, 2 }, { 0x0668, 2 },
		{ 0x0708, 2 }, { 0x0b40, 2 }, { 0x1868, 2 }, { 0x2898, 2 }, { 0x3ee8, 2 }, { 0x3fe8, 1 },
	};
	const bool v5 = ipa_version >= 50;
	uint32_t size = v5 ? 0x3fe8u : 0x3000u;
	const uint32_t nregions = v5 ? sizeof(regions_v5) / sizeof(regions_v5[0]) : sizeof(regions_v4) / sizeof(regions_v4[0]);

	if (ipa_mem_size != 0 && ipa_mem_size < size) {
		size = ipa_mem_size;
	}
	/*
	 * (the offset is the IPA's register's, up to half a megabyte, and the local memory is mapped as 0x4000/0x8000 bytes: its
	 * 0x3000/0x3fe8, the canaries before the regions among them, are written only where they lie inside that)
	 */
	if ((uint64_t)ipa_mem_offset + size > ipa_sram.size) {
		printf("mpss: ipa: its local memory said to begin at offset %#x: %#x bytes from there are not inside the %#x mapped; "
		    "left as it is\n", ipa_mem_offset, size, ipa_sram.size);
		return;
	}
	need(&ipa_sram);
	need(&ipa_regs);
	/* from 0x288: the microcontroller's own area (its shared words at 0, its info at 0x80) is left alone, as Linux leaves it */
	for (uint32_t at = 0x288; at < size; at += 4) {
		wr(ipa_sram.base + ipa_mem_offset + at, 0);
	}
	for (unsigned r = 0; r < nregions; r++) {
		uint16_t off = v5 ? regions_v5[r].offset : regions_v4[r].offset;
		uint16_t can = v5 ? regions_v5[r].canaries : regions_v4[r].canaries;

		for (unsigned c = 1; c <= can; c++) {
			uint32_t word_at = off - 4 * c;

			if (off >= 4 * c && word_at >= 0x288 && word_at + 4 <= size) {
				wr(ipa_sram.base + ipa_mem_offset + word_at, 0xdeadbeef);
			}
		}
	}
	wr(ipa_regs.base + (v5 ? 0x478u : 0x1e8u), ipa_mem_offset + (v5 ? 0x0b40u : 0x0ad0u));    /* LOCAL_PKT_PROC_CNTXT */
	settle();
	printf("mpss: ipa: its local memory zeroed (0x288..%#x at offset %#x), the canaries written, the processing contexts' base set\n",
	    size, ipa_mem_offset);
}


/*
 * What Android's IPA driver programs into the IPA after its firmware starts and before the modem
 * boots (techpack/dataipa, ipa3_post_init(): ipa3_init_hw(), ipa3_set_resorce_groups_min_max_limits(),
 * ipa3_cfg_route()), as read from its source for IPA 4.11 and from the live registers of the phone's
 * Android (debugfs gen_reg): the QSB masters' outstanding reads and writes, the Qtime timers, the
 * GSI's in-order bits of COMP_CFG, the idle indication for clock division, the resource groups'
 * limits (without them nothing can be processed: the modem's own commands to the IPA would never
 * complete, and its answer to INIT_DRIVER never come), and the default route. Nothing of the
 * application processor's own pipes: there is no data path on this side yet.
 */
#define IPA_COMP_CFG            0x3c
#define IPA_ROUTE               0x48
#define IPA_QSB_MAX_WRITES      0x74
#define IPA_QSB_MAX_READS       0x78
#define IPA_IDLE_INDICATION_CFG 0x240
#define IPA_QTIME_TIMESTAMP_CFG 0x24c
#define IPA_TIMERS_XO_CLK_DIV_CFG 0x250
#define IPA_TIMERS_PULSE_GRAN_CFG 0x254
#define IPA_SRC_RSRC_GRP_01(n)  (0x400 + 0x20 * (n))    /* groups 0 and 1: x_min [5:0] x_max [13:8] y_min [21:16] y_max [29:24] */
#define IPA_SRC_RSRC_GRP_23(n)  (0x404 + 0x20 * (n))
#define IPA_DST_RSRC_GRP_01(n)  (0x500 + 0x20 * (n))
#define IPA_DST_RSRC_GRP_23(n)  (0x504 + 0x20 * (n))
#define RSRC(xmin, xmax, ymin, ymax) ((uint32_t)(xmin) | (uint32_t)(xmax) << 8 | (uint32_t)(ymin) << 16 | (uint32_t)(ymax) << 24)

static void
ipa_hardware_init(void)
{
	static const uint8_t source[5] = { 6, 8, 18, 2, 15 };  /* packet contexts, descriptor lists, descriptor buffers, HPS DMARs, ACK entries: group 0 (UL/DL) */
	const bool v5 = ipa_version >= 50;
	const uint32_t reg_comp_cfg = v5 ? 0x2cu : IPA_COMP_CFG;
	const uint32_t reg_route = v5 ? 0x38u : IPA_ROUTE;
	const uint32_t reg_qsb_wr = v5 ? 0x54u : IPA_QSB_MAX_WRITES;
	const uint32_t reg_qsb_rd = v5 ? 0x58u : IPA_QSB_MAX_READS;
	const uint32_t reg_idle = v5 ? 0x4a8u : IPA_IDLE_INDICATION_CFG;
	const uint32_t reg_qtime = v5 ? 0x4acu : IPA_QTIME_TIMESTAMP_CFG;
	const uint32_t reg_xo_div = v5 ? 0x4b0u : IPA_TIMERS_XO_CLK_DIV_CFG;
	const uint32_t reg_pulse = v5 ? 0x4b4u : IPA_TIMERS_PULSE_GRAN_CFG;
	const uint32_t reg_src01 = v5 ? 0x500u : 0x400u;
	const uint32_t reg_src23 = v5 ? 0x504u : 0x404u;
	const uint32_t reg_dst01 = v5 ? 0x600u : 0x500u;
	const uint32_t reg_dst23 = v5 ? 0x604u : 0x504u;
	const uint32_t reg_rsrc_cfg = 0x6a0u;
	const uint32_t reg_rsrc_cfg_ext = 0x6a4u;
	uint32_t value;

	need(&ipa_regs);
	if (v5) {
		/* Exact Garnet ipam.ko (IPA_HW_v5_2, hw_type=23) ipa3_init_hw() hooked MMIO writes */
		wr(ipa_regs.base + reg_qsb_wr, 0x0000000du);
		value = rd(ipa_regs.base + reg_qsb_rd);
		wr(ipa_regs.base + reg_qsb_rd, (value & 0xff000000u) | 0x0000000du);
	} else {
		/* QSB: 12 outstanding writes, 13 reads of 120 beats on the DDR master */
		value = rd(ipa_regs.base + reg_qsb_wr);
		wr(ipa_regs.base + reg_qsb_wr, (value & ~0xfu) | 12);
		value = rd(ipa_regs.base + reg_qsb_rd);
		wr(ipa_regs.base + reg_qsb_rd, (value & ~0x00ff000fu) | 13 | 120u << 16);
	}
	/* Qtime: the divider off, the timestamps and pulse generators as Android leaves them, the divider 192 on */
	wr(ipa_regs.base + reg_xo_div, 0);
	wr(ipa_regs.base + reg_qtime, 0x180e8e);
	wr(ipa_regs.base + reg_pulse, v5 ? 0xb63u : 0x123u);
	wr(ipa_regs.base + reg_xo_div, 0xbf);
	wr(ipa_regs.base + reg_xo_div, 0x800000bf);
	/* COMP_CFG: GSI_MULTI_INORDER_RD_DIS and _WR_DIS (v5.2 clears 0x3f840010 per ipam.ko ipa3_init_hw) */
	value = rd(ipa_regs.base + reg_comp_cfg);
	wr(ipa_regs.base + reg_comp_cfg, v5 ? ((value & 0xc07bffefu) | 1u << 7 | 1u << 8) : (value | 1u << 7 | 1u << 8));
	/* dynamic clock division: enter idle after 256, no constant non-idle */
	wr(ipa_regs.base + reg_idle, 256);
	if (v5) {
		/* Exact Garnet ipam.ko (IPA_HW_v5_2, hw_type=23) ipa3_set_resorce_groups_config/min_max_limits */
		static const uint32_t src01[5] = {
			RSRC(1, 7, 1, 7), RSRC(8, 8, 8, 8), RSRC(10, 10, 12, 12), RSRC(0, 63, 0, 63), RSRC(15, 15, 15, 15),
		};
		static const uint32_t src23[5] = {
			RSRC(0, 5, 0, 0), RSRC(8, 8, 0, 0), RSRC(12, 12, 0, 0), RSRC(0, 63, 0, 0), RSRC(12, 12, 0, 0),
		};

		wr(ipa_regs.base + reg_rsrc_cfg, 0x00000021u);
		wr(ipa_regs.base + reg_rsrc_cfg_ext, 0x00000000u);
		for (unsigned n = 0; n < 5; n++) {
			wr(ipa_regs.base + reg_src01 + 0x20 * n, src01[n]);
			wr(ipa_regs.base + reg_src23 + 0x20 * n, src23[n]);
		}
		wr(ipa_regs.base + reg_dst01, RSRC(3, 3, 3, 3));
		wr(ipa_regs.base + reg_dst23, RSRC(0, 0, 23, 23));
		wr(ipa_regs.base + reg_dst01 + 0x20, RSRC(1, 2, 1, 2));
		wr(ipa_regs.base + reg_dst23 + 0x20, 0);
		wr(ipa_regs.base + reg_dst01 + 0x40, RSRC(1, 63, 1, 63));
		wr(ipa_regs.base + reg_dst23 + 0x40, 0);
		/* Live Garnet gen_reg: IPA_ROUTE=0x08000b0b (def_pipe=11, frag_def_pipe=11, retain_hdr=1, hdr_table=0) */
		wr(ipa_regs.base + reg_route, 0x08000b0bu);
	} else {
		for (unsigned n = 0; n < 5; n++) {
			wr(ipa_regs.base + reg_src01 + 0x20 * n, RSRC(source[n], source[n], 0, 0));
		}
		wr(ipa_regs.base + reg_dst01, RSRC(3, 3, 0, 0));
		wr(ipa_regs.base + reg_dst23, RSRC(25, 25, 0, 0));
		wr(ipa_regs.base + reg_dst01 + 0x20, RSRC(2, 2, 0, 0));
		wr(ipa_regs.base + reg_dst23 + 0x20, 0);
		wr(ipa_regs.base + reg_route, 0x1120052);
	}
	settle();
	printf("mpss: ipa: the hardware set up as Android's driver does before the modem: QSB %#x %#x, COMP_CFG %#x, idle %#x, route %#x, "
	    "source group 0 %u/%u/%u/%u/%u, destination sectors %#x %#x%s", rd(ipa_regs.base + reg_qsb_wr),
	    rd(ipa_regs.base + reg_qsb_rd), rd(ipa_regs.base + reg_comp_cfg), rd(ipa_regs.base + reg_idle),
	    rd(ipa_regs.base + reg_route), rd(ipa_regs.base + reg_src01) & 0x3f, rd(ipa_regs.base + reg_src01 + 0x20) & 0x3f,
	    rd(ipa_regs.base + reg_src01 + 0x40) & 0x3f, rd(ipa_regs.base + reg_src01 + 0x60) & 0x3f,
	    rd(ipa_regs.base + reg_src01 + 0x80) & 0x3f, rd(ipa_regs.base + reg_dst01), rd(ipa_regs.base + reg_dst23),
	    v5 ? "" : "\n");
	if (v5) {
		printf(", rsrc_cfg %#x %#x\n", rd(ipa_regs.base + reg_rsrc_cfg), rd(ipa_regs.base + reg_rsrc_cfg_ext));
	}
}


/*
 * The IPA reaches memory through the application processors' SMMU (dt of Linux: iommus 0x480 and
 * 0x482 of apps_smmu), where a stream nobody matches faults, and the hypervisor grants no bypass
 * (tried on 24 October: the S2CR stayed "fault"). So, as the Wi-Fi's radio has (board/wifi.c,
 * radio_space_on(), where the formats and the order of programming are explained): a translation
 * context of our own, with the first free match register and the lowest free context, and page
 * tables of ours. The IPA, though, is shown memory as it is: one table of 2 MB blocks maps the
 * gigabyte of DDR from 0x80000000 (the shared memory, the modem's memory, our buffers) onto
 * itself, uncached, and one block the SoC's internal memory at 0x146a8000 (Linux's ipa_mem_data:
 * imem), as a device. Put back when the IPA is stopped (modem_ipa_smmu_off=1: not done at all).
 *
 * The hypervisor checks what is written to a match register against the masters it knows (the
 * device tree's "iommus" entries, stream and mask): on 24 October one register with stream 0x480
 * and the mask 0x2 (both streams at once) was refused -- the S2CR took, the SMR read back 0 --
 * while the Wi-Fi's register, whose mask 1 is the device tree's, was granted. The device tree
 * gives the IPA's streams the mask 0, so each takes a match register of its own, with the mask 0,
 * both sending to the one context.
 */
#define IPA_STREAM_DEFAULT      0x480u
#define IPA_STREAM_UC_DEFAULT   0x482u          /* the IPA's microcontroller: its own match register */
static uint32_t ipa_stream = IPA_STREAM_DEFAULT, ipa_stream_uc = IPA_STREAM_UC_DEFAULT;  /* dt: iommus of ipa_smmu_ap and ipa_smmu_uc */
static uint64_t ipa_space_ddr = 0x80000000ull;  /* where DDR starts in the SoC's map (dt: memory): a gigabyte from here, as it is */
#define IPA_IMEM_DEFAULT        0x14600000u   /* the 2 MB block that holds the SoC internal memory (dt: qcom,msm-imem) */
static uint32_t ipa_imem = IPA_IMEM_DEFAULT;
static struct block apps_smmu = { "apps smmu", 0x15000000, 0x2000 };
static struct block apps_smmu_second = { "apps smmu", 0, 0x1000 };
static struct block apps_smmu_context = { "apps smmu, the IPA's context", 0, 0x1000 };
#define SMMU_SCR0               0x000
#define SMMU_IDR0               0x020
#define SMMU_IDR1               0x024
#define SMMU_SMR(n)             (0x800 + 4 * (n))
#define SMMU_S2CR(n)            (0xc00 + 4 * (n))
#define SMMU_SGFSR              0x048
#define SMMU_SGFSYNR0           0x050
#define SMMU_SGFSYNR1           0x054
#define SMMU_CBAR(n)            (4 * (n))
#define SMMU_CBAR_STAGE_1       (1u << 16 | 3u << 8 | 0xfu << 12)
#define SMMU_CBA2R(n)           (0x800 + 4 * (n))
#define SMMU_CBA2R_64_BIT       1
#define SMMU_CB_SCTLR           0x00
#define SMMU_CB_TCR2            0x10
#define SMMU_CB_TTBR0           0x20
#define SMMU_CB_TTBR1           0x28
#define SMMU_CB_TCR             0x30
#define SMMU_CB_MAIR0           0x38
#define SMMU_CB_MAIR1           0x3c
#define SMMU_CB_FSR             0x58
#define SMMU_CB_FAR             0x60
#define SMMU_CB_FSYNR0          0x68
#define SMMU_CB_TLBIASID        0x610
#define SMMU_CB_TLBSYNC         0x7f0
#define SMMU_CB_TLBSTATUS       0x7f4
#define SMMU_SCTLR_ON           (1u << 0 | 1u << 1 | 1u << 2 | 1u << 5 | 1u << 8 | 1u << 12)
#define SMMU_TCR_39_BITS        (25u | 1u << 8 | 1u << 10 | 3u << 12 | 1u << 23)
#define SMMU_TCR2               (1u | 1u << 4 | 7u << 15)
#define SMMU_MAIR0              0xf404ff44      /* 0 uncached, 1 cached, 2 device */
#define SMMU_FSR_ALL            0xc00001fe
#define IPA_BLOCK               (1ull | 0ull << 2 | 1ull << 6 | 2ull << 8 | 1ull << 10 | 1ull << 11)  /* a 2 MB block, uncached, RW, shared */
#define IPA_BLOCK_DEVICE        (1ull | 2ull << 2 | 1ull << 6 | 2ull << 8 | 1ull << 10 | 1ull << 11)
#define IPA_TABLE               3ull            /* a table entry of the root */
extern lck_mtx_t hakios_smmu_lock;
static struct {
	bool on;
	uint32_t page, pages, match, match_uc, context, old_smr, old_s2cr, old_smr_uc, old_s2cr_uc, old_sctlr;
	vm_offset_t tables;                     /* three pages: the root, the DDR gigabyte's blocks, the SoC's */
} ipa_space;

static void
ipa_space_faults(const char *when)
{
	uint32_t status, global;

	if (!ipa_space.on) {
		return;
	}
	status = rd(apps_smmu_context.base + SMMU_CB_FSR);
	global = rd(apps_smmu.base + SMMU_SGFSR);
	if ((status & SMMU_FSR_ALL) == 0 && global == 0) {
		printf("mpss: ipa: %s: the SMMU has refused the IPA nothing (context %u)\n", when, ipa_space.context);
		return;
	}
	tell("mpss: ipa: %s: THE SMMU HAS REFUSED A REQUEST OF THE IPA'S: context %u: status %#x, address %#llx, syndrome %#x; the SMMU "
	    "as a whole: status %#x, syndromes %#x %#x\n", when, ipa_space.context, status,
	    (uint64_t)rd(apps_smmu_context.base + SMMU_CB_FAR + 4) << 32 | rd(apps_smmu_context.base + SMMU_CB_FAR),
	    rd(apps_smmu_context.base + SMMU_CB_FSYNR0), global, rd(apps_smmu.base + SMMU_SGFSYNR0), rd(apps_smmu.base + SMMU_SGFSYNR1));
	wr(apps_smmu_context.base + SMMU_CB_FSR, SMMU_FSR_ALL);
}

static bool
ipa_space_on(void)
{
	bool used[256] = { false };
	uint32_t scr0, idr0, idr1, matches, contexts, sees = 1u << 31 | ipa_stream, sees_uc = 1u << 31 | ipa_stream_uc;
	uint64_t *root, *ddr, *soc, ttbr;

	if (ipa_space.on) {
		return true;
	}
	lck_mtx_lock(&hakios_smmu_lock);
	need(&apps_smmu);
	scr0 = rd(apps_smmu.base + SMMU_SCR0);
	idr0 = rd(apps_smmu.base + SMMU_IDR0);
	idr1 = rd(apps_smmu.base + SMMU_IDR1);
	matches = idr0 & 0xff;
	contexts = idr1 & 0xff;
	ipa_space.page = idr1 >> 31 ? 0x10000 : 0x1000;
	ipa_space.pages = 2u << (idr1 >> 28 & 7);
	if ((scr0 & 1u << 3) || 2 * ipa_space.pages * ipa_space.page != 0x100000) {
		lck_mtx_unlock(&hakios_smmu_lock);
		printf("mpss: ipa: the SMMU is not of the shape this knows (scr0 %#x, idr1 %#x)\n", scr0, idr1);
		return false;
	}
	ipa_space.match = ipa_space.match_uc = ~0u;
	for (uint32_t n = 0; n < matches && SMMU_SMR(n) < 0xc00; n++) {
		uint32_t smr = rd(apps_smmu.base + SMMU_SMR(n)), s2cr = rd(apps_smmu.base + SMMU_S2CR(n));

		if (smr >> 31) {
			used[s2cr & 0xff] = true;
		} else if (ipa_space.match == ~0u) {
			ipa_space.match = n;
			ipa_space.old_smr = smr;
			ipa_space.old_s2cr = s2cr;
		} else if (ipa_space.match_uc == ~0u) {
			ipa_space.match_uc = n;
			ipa_space.old_smr_uc = smr;
			ipa_space.old_s2cr_uc = s2cr;
		}
	}
	for (ipa_space.context = 0; ipa_space.context < contexts && used[ipa_space.context]; ipa_space.context++) {
	}
	if (ipa_space.match == ~0u || ipa_space.match_uc == ~0u || ipa_space.context >= contexts) {
		lck_mtx_unlock(&hakios_smmu_lock);
		printf("mpss: ipa: the SMMU has not two match registers or no context left\n");
		return false;
	}
	apps_smmu_second.phys = apps_smmu.phys + ipa_space.page;
	apps_smmu_context.phys = apps_smmu.phys + (ipa_space.pages + ipa_space.context) * ipa_space.page;
	need(&apps_smmu_second);
	need(&apps_smmu_context);
	ipa_space.old_sctlr = rd(apps_smmu_context.base + SMMU_CB_SCTLR);
	if (ipa_space.old_sctlr & 1) {
		lck_mtx_unlock(&hakios_smmu_lock);
		printf("mpss: ipa: context %u of the SMMU is switched on although no stream goes through it: left alone\n", ipa_space.context);
		return false;
	}
	if (ipa_space.tables == 0 &&
	    kmem_alloc(kernel_map, &ipa_space.tables, 3 * 4096, KMA_KOBJECT | KMA_ZERO | KMA_DATA, VM_KERN_MEMORY_IOKIT) != KERN_SUCCESS) {
		lck_mtx_unlock(&hakios_smmu_lock);
		return false;
	}
	root = (uint64_t *)ipa_space.tables;
	ddr = (uint64_t *)(ipa_space.tables + 4096);
	soc = (uint64_t *)(ipa_space.tables + 8192);
	bzero(root, 3 * 4096);
	for (unsigned i = 0; i < 512; i++) {
		ddr[i] = (ipa_space_ddr + (uint64_t)i * 0x200000) | IPA_BLOCK;
	}
	soc[(ipa_imem >> 21) & 0x1ff] = ipa_imem | IPA_BLOCK_DEVICE;
	root[ipa_space_ddr >> 30] = kvtophys((vm_offset_t)ddr) | IPA_TABLE;
	/* the rest of DDR (the phone has 6 or 8 GB from 0x80000000, or high RAM at 0x880000000..0xbffffffff),
	 * as 1 GB blocks of the root: the data path's rings and buffers (board/ipa.c) are wherever the kernel's memory is */
	for (unsigned g = (ipa_space_ddr >> 30) + 1; g < (ipa_space_ddr >> 30) + 8; g++) {
		root[g] = ((uint64_t)g << 30) | IPA_BLOCK;
	}
	for (unsigned g = 32; g < 48; g++) {
		root[g] = ((uint64_t)g << 30) | IPA_BLOCK;
	}
	root[ipa_imem >> 30] = kvtophys((vm_offset_t)soc) | IPA_TABLE;
	FlushPoC_DcacheRegion(ipa_space.tables, 3 * 4096);
	settle();
	ttbr = kvtophys(ipa_space.tables) | (uint64_t)ipa_space.context << 48;
	printf("mpss: ipa: THE SMMU IS ABOUT TO BE WRITTEN: context %u gets our tables (root %#llx: DDR from %#llx +8 GB and "
	    "0x800000000..0xbffffffff, and the SoC's memory at %#llx) and match registers %u and %u send streams %#x and %#x through it "
	    "(before: smr %#x s2cr %#x, smr %#x s2cr %#x, sctlr %#x)\n", ipa_space.context, ttbr & 0x0000fffffffff000ull, ipa_space_ddr,
	    (uint64_t)ipa_imem, ipa_space.match, ipa_space.match_uc, ipa_stream, ipa_stream_uc, ipa_space.old_smr, ipa_space.old_s2cr,
	    ipa_space.old_smr_uc, ipa_space.old_s2cr_uc, ipa_space.old_sctlr);
	wr(apps_smmu_context.base + SMMU_CB_SCTLR, 0);
	wr(apps_smmu_second.base + SMMU_CBA2R(ipa_space.context), SMMU_CBA2R_64_BIT);
	wr(apps_smmu_second.base + SMMU_CBAR(ipa_space.context), SMMU_CBAR_STAGE_1);
	wr(apps_smmu_context.base + SMMU_CB_TCR2, SMMU_TCR2);
	wr(apps_smmu_context.base + SMMU_CB_TCR, SMMU_TCR_39_BITS);
	wr(apps_smmu_context.base + SMMU_CB_TTBR0, (uint32_t)ttbr);
	wr(apps_smmu_context.base + SMMU_CB_TTBR0 + 4, (uint32_t)(ttbr >> 32));
	wr(apps_smmu_context.base + SMMU_CB_TTBR1, 0);
	wr(apps_smmu_context.base + SMMU_CB_TTBR1 + 4, 0);
	wr(apps_smmu_context.base + SMMU_CB_MAIR0, SMMU_MAIR0);
	wr(apps_smmu_context.base + SMMU_CB_MAIR1, 0);
	wr(apps_smmu_context.base + SMMU_CB_FSR, SMMU_FSR_ALL);
	wr(apps_smmu_context.base + SMMU_CB_TLBIASID, ipa_space.context);
	wr(apps_smmu_context.base + SMMU_CB_TLBSYNC, 1);
	for (unsigned ms = 0; rd(apps_smmu_context.base + SMMU_CB_TLBSTATUS) & 1; ms++) {
		if (ms == 100) {
			lck_mtx_unlock(&hakios_smmu_lock);
			printf("mpss: ipa: the SMMU does not finish forgetting old translations\n");
			return false;
		}
		sleep_ms(1);
	}
	wr(apps_smmu_context.base + SMMU_CB_SCTLR, SMMU_SCTLR_ON);
	ipa_space.on = true;
	wr(apps_smmu.base + SMMU_S2CR(ipa_space.match), ipa_space.context);
	wr(apps_smmu.base + SMMU_SMR(ipa_space.match), sees);
	wr(apps_smmu.base + SMMU_S2CR(ipa_space.match_uc), ipa_space.context);
	wr(apps_smmu.base + SMMU_SMR(ipa_space.match_uc), sees_uc);
	if (rd(apps_smmu.base + SMMU_SMR(ipa_space.match)) != sees ||
	    (rd(apps_smmu.base + SMMU_S2CR(ipa_space.match)) & 0x300ff) != ipa_space.context ||
	    rd(apps_smmu.base + SMMU_SMR(ipa_space.match_uc)) != sees_uc ||
	    (rd(apps_smmu.base + SMMU_S2CR(ipa_space.match_uc)) & 0x300ff) != ipa_space.context ||
	    !(rd(apps_smmu_context.base + SMMU_CB_SCTLR) & 1) || rd(apps_smmu_context.base + SMMU_CB_TTBR0) != (uint32_t)ttbr) {
		lck_mtx_unlock(&hakios_smmu_lock);
		printf("mpss: ipa: THE SMMU DID NOT TAKE WHAT WAS WRITTEN: streams %#x and %#x are not both going through context %u (smr %#x "
		    "s2cr %#x, smr %#x s2cr %#x, sctlr %#x)\n", ipa_stream, ipa_stream_uc, ipa_space.context,
		    rd(apps_smmu.base + SMMU_SMR(ipa_space.match)), rd(apps_smmu.base + SMMU_S2CR(ipa_space.match)),
		    rd(apps_smmu.base + SMMU_SMR(ipa_space.match_uc)), rd(apps_smmu.base + SMMU_S2CR(ipa_space.match_uc)),
		    rd(apps_smmu_context.base + SMMU_CB_SCTLR));
		return false;
	}
	lck_mtx_unlock(&hakios_smmu_lock);
	tell("mpss: ipa: THE IPA'S STREAMS GO THROUGH CONTEXT %u OF THE SMMU, with our tables (match registers %u and %u)\n", ipa_space.context,
	    ipa_space.match, ipa_space.match_uc);
	return true;
}

static void
ipa_space_off(void)
{
	if (!ipa_space.on) {
		return;
	}
	ipa_space_faults("at the end");
	lck_mtx_lock(&hakios_smmu_lock);
	wr(apps_smmu.base + SMMU_SMR(ipa_space.match), ipa_space.old_smr);
	wr(apps_smmu.base + SMMU_S2CR(ipa_space.match), ipa_space.old_s2cr);
	wr(apps_smmu.base + SMMU_SMR(ipa_space.match_uc), ipa_space.old_smr_uc);
	wr(apps_smmu.base + SMMU_S2CR(ipa_space.match_uc), ipa_space.old_s2cr_uc);
	wr(apps_smmu_context.base + SMMU_CB_SCTLR, ipa_space.old_sctlr);
	lck_mtx_unlock(&hakios_smmu_lock);
	ipa_space.on = false;
	printf("mpss: ipa: the IPA's streams and context %u of the SMMU are put back as they were found\n", ipa_space.context);
}

static bool
ipa_firmware_load(void)
{
	const uint8_t *header = NULL, *segment_file[8] = { NULL };
	uint64_t header_size = 0, segment_size[8] = { 0 }, answer = ~0ull;
	struct elf_segment segments[8];
	volatile uint8_t *memory;
	vm_offset_t page = 0;
	uint32_t count, loaded = 0, highest = 0, size;
	int32_t result;
	bool ok = false, taken = false;         /* taken: TrustZone has taken the header, and is to be told to forget the image */

	char fw[80], path[96];

	PE_parse_boot_argn("modem_ipa_fw_at", &ipa_fw_memory, sizeof(ipa_fw_memory));
	ipa_fw_size = ipa_fw_memory == 0x8b700000u ? 0x1a000u : 0xa000u;
	announce("turn the IPA's clock on (RPMh), load the IPA's firmware (image 15) into its memory and have TrustZone start it, as "
	    "Android does before the modem");
	printf("mpss: %u: the IPA's image goes at %#x (%#x bytes allowed)\n", step, ipa_fw_memory, ipa_fw_size);
	if (!ipa_clock(true)) {
		printf("mpss: %u: the IPA's clock is not on: its firmware is not loaded (a start without the clock ends the kernel)\n", step);
		return false;
	}
	if (!option("modem_ipa_smmu_off") && !ipa_space_on()) {
		goto out;
	}
	{
		strlcpy(fw, ipa_fw_name, sizeof(fw));
		PE_parse_boot_argn("soc_ipa_fw", fw, sizeof(fw));
		snprintf(path, sizeof(path), "image/%s.mdt", fw);
		header = root_file(path, &header_size);
		if (header == NULL) {
			printf("mpss: %u: no fw/%s: the IPA's firmware is not loaded\n", step, path);
			goto out;
		}
	}
	count = header_size >= 52 ? header[44] | header[45] << 8 : 0;
	if (count == 0 || memcmp(header, "\177ELF\1", 5) != 0 || count > 8 || 52 + 32 * count > header_size) {
		printf("mpss: %u: yupik_ipa_fws.mdt is not such a header (%u segments)\n", step, count);
		goto out;
	}
	/* (the image is relocatable, bit 27 of the flags: its addresses count from the lowest, which goes at the region's start) */
	for (uint32_t i = 0; i < count; i++) {
		memcpy(&segments[i], header + 52 + 32 * i, sizeof(segments[i]));
	}
	{
		uint32_t lowest = ~0u;
		bool relocatable = false;

		for (uint32_t i = 0; i < count; i++) {
			if (segments[i].type == 1 && !MDT_HASH(segments[i].flags) && segments[i].memory_size != 0) {
				relocatable |= (segments[i].flags & (1u << 27)) != 0;
				lowest = segments[i].paddr < lowest ? segments[i].paddr : lowest;
			}
		}
		if (relocatable && lowest != ~0u) {
			for (uint32_t i = 0; i < count; i++) {
				segments[i].paddr = segments[i].paddr - lowest + ipa_fw_memory;
			}
		}
	}
	for (uint32_t i = 0; i < count; i++) {
		char name[48];

		if (segments[i].type != 1 || MDT_HASH(segments[i].flags) || segments[i].memory_size == 0) {
			continue;
		}
		if (segments[i].paddr < ipa_fw_memory || (uint64_t)segments[i].paddr + segments[i].memory_size > ipa_fw_memory + ipa_fw_size) {
			printf("mpss: %u: the IPA's segment %u (%#x, %#x bytes) is not within its memory\n", step, i, segments[i].paddr,
			    segments[i].memory_size);
			goto out;
		}
		if (segments[i].file_size != 0) {
			snprintf(name, sizeof(name), "image/%s.b%02u", fw, i);
			segment_file[i] = root_file(name, &segment_size[i]);
			if (segment_file[i] == NULL || segment_size[i] != segments[i].file_size) {
				printf("mpss: %u: fw/%s: %s\n", step, name, segment_file[i] == NULL ? "not there" : "not the size the header says");
				goto out;
			}
		}
		if (segments[i].paddr + segments[i].memory_size > highest) {
			highest = segments[i].paddr + segments[i].memory_size;
		}
		loaded++;
	}
	size = ((highest + 0xfff) & ~0xfffu) - ipa_fw_memory;
	printf("mpss: %u: the IPA's image: %u segments to load, %#x bytes from %#x\n", step, loaded, size, ipa_fw_memory);
	if (!alloc_tz_page(&page)) {
		goto out;
	}
	memcpy((void *)page, header, header_size < PAGE_SIZE ? header_size : PAGE_SIZE);
	hakios_cache_flush(page, page + PAGE_SIZE);
	settle();
	result = scm("to take the IPA's header", SCM_PAS_INIT_IMAGE, SCM_VALUE_AND_BUFFER, pas_ipa, kvtophys(page), 0, 0, &answer);
	if (result != 0 || answer != 0) {
		printf("mpss: %u: TRUSTZONE DOES NOT TAKE THE IPA'S HEADER (%d, %#llx)\n", step, result, answer);
		goto out;
	}
	taken = true;
	result = scm("where the IPA's image will be", SCM_PAS_MEM_SETUP, SCM_THREE_VALUES, pas_ipa, ipa_fw_memory, size, 0, &answer);
	if (result != 0 || answer != 0) {
		printf("mpss: %u: TRUSTZONE DOES NOT TAKE THE IPA'S PLACE (%d, %#llx)\n", step, result, answer);
		goto out;
	}
	memory = (volatile uint8_t *)ml_io_map_unmappable(ipa_fw_memory, size, VM_WIMG_WCOMB);
	if (memory == NULL) {
		goto out;
	}
	for (uint32_t i = 0; i < count; i++) {
		uint32_t at = segments[i].paddr - ipa_fw_memory;

		if (segments[i].type != 1 || MDT_HASH(segments[i].flags) || segments[i].memory_size == 0) {
			continue;
		}
		for (uint32_t b = 0; b < segments[i].memory_size; b++) {
			memory[at + b] = b < segments[i].file_size ? segment_file[i][b] : 0;
		}
	}
	settle();
	ml_io_unmap((vm_offset_t)memory, size);
	result = scm("to authenticate the IPA's image and start it", SCM_PAS_AUTH_AND_RESET, SCM_ONE_VALUE, pas_ipa, 0, 0, 0, &answer);
	if (result != 0 || answer != 0) {
		printf("mpss: %u: TRUSTZONE DOES NOT START THE IPA'S FIRMWARE (%d, %#llx)\n", step, result, answer);
		goto out;
	}
	tell("mpss: %u: THE IPA'S FIRMWARE IS LOADED AND STARTED (image 15, %u segments)\n", step, loaded);
	/*
	 * Whether TrustZone has copied the segments where the image says they run (their virtual addresses:
	 * GSI's instruction memory at 0x1e1f000 and the microcontroller's at 0x1e81000, both in the IPA's
	 * register space) is checked by reading them back: the GSI's status bit alone does not prove its
	 * firmware runs (24 October: the modem's IPA_CTL task never answers, as if GSI answered nothing).
	 */
	/*
	 * On IPA < v5, read back GSI and uC IRAM segments in the IPA's register space to verify TrustZone
	 * placed them there. On IPA v5+, TrustZone XPU-protects GSI/uC IRAM after PAS_AUTH_AND_RESET, so an
	 * AP CPU read causes an immediate fatal SError/crashdump (ipam.ko never touches IRAM after PAS).
	 */
	if (ipa_version < 50) {
		uint32_t ipa_window = ipa_regs.phys & ~0x1fffffu;
		for (uint32_t i = 0; i < count; i++) {
			if (segments[i].type == 1 && !MDT_HASH(segments[i].flags) && segment_file[i] != NULL && segments[i].file_size >= 16 &&
			    segments[i].vaddr >= ipa_window && segments[i].vaddr < ipa_window + 0x200000u) {
				struct block iram = { "ipa iram", segments[i].vaddr & ~0xfffu, 0x8000 };
				uint32_t n = segments[i].file_size < 256 ? segments[i].file_size : 256, same = 0, first[4];

				need_for_now(&iram);
				for (uint32_t at = 0; at < n; at += 4) {
					uint32_t ours = rd(iram.base + (segments[i].vaddr & 0xfff) + at), file;

					memcpy(&file, segment_file[i] + at, 4);
					same += ours == file ? 4 : 0;
					if (at < 16) {
						first[at / 4] = ours;
					}
				}
				tell("mpss: %u: the IPA's segment %u at %#x: %u of the first %u bytes read back as the file has them (%s); it begins %#x %#x %#x %#x\n",
				    step, i, segments[i].vaddr, same, n, same == n ? "TRUSTZONE HAS PUT IT THERE" : "NOT WHAT TRUSTZONE WAS GIVEN",
				    first[0], first[1], first[2], first[3]);
				give_back(&iram);
			}
		}
	}
	if (ipa_version < 50) {
		uint32_t gsi_base = (hakios_board() != NULL && hakios_board()->ipa.gsi_base != 0) ?
		    hakios_board()->ipa.gsi_base : 0x01e04000u;
		struct block gsi = { "gsi", gsi_base, 0xc000 };       /* GSI_CFG at 0, MCS_CFG at 0xb000 (the panic of cycle 26: 0x1000 mapped) */

		need_for_now(&gsi);
		tell("mpss: %u: GSI_CFG %#x (bit 0 GSI enable, 1 MCS enable, 2 double MCS clock, 3 uC is MCS, 4 power collapse, 5 bypass matrix off, "
		    "[11:8] sleep clock divider), MCS_CFG %#x (bit 0: the sequencer runs)\n", step, rd(gsi.base + 0), rd(gsi.base + 0xb000));
		if (option("modem_ipa_gsi_enable")) {
			/*
			 * What Android's gsi_enable_fw() writes when the firmware was put into the instruction memory by hand
			 * rather than by TrustZone (GSI 2.5 and later): the sequencer on, then GSI on with the doubled
			 * sequencer clock and the sleep clock divided by 2. TrustZone's start is supposed to do the same.
			 */
			wr(gsi.base + 0xb000, 1);
			wr(gsi.base + 0, 1u | 1u << 2 | 2u << 8);
			settle();
			need(&gsi_ee0);
			tell("mpss: %u: GSI enabled by hand: GSI_CFG %#x, MCS_CFG %#x, status %#x\n", step, rd(gsi.base + 0), rd(gsi.base + 0xb000),
			    rd(gsi_ee0.base + 0));
		}
		give_back(&gsi);
	}
	{
		bool uc_ready = false;

		need(&ipa_sram);
		for (unsigned waited = 0; waited < 200; waited += 10) {
			if ((rd(ipa_sram.base + 0x0c) & 0xff) == 1) {
				uc_ready = true;
				break;
			}
			sleep_ms(10);
		}
		if (!uc_ready) {
			tell("mpss: %u: ipa uC response not 1 after 200 ms (on cold boot MPSS starts uC during INIT_DRIVER)\n", step);
		}
	}
	if (!option("modem_ipa_quiet")) {
		ipa_status("after its firmware's start");
	}
	if (!option("modem_ipa_raw")) {
		ipa_memory_init();
		ipa_hardware_init();
		/* this processor's own channels and endpoints, and the IPA's tables, before the modem (board/ipa.c); then en1 on them */
		if (hakios_ipa_data_setup()) {
			hakios_cell_attach();
		}
	}
	ok = true;
out:
	if (!ok) {
		/*
		 * Nothing of a load that failed is left on: TrustZone told to forget an image it has taken, the IPA's
		 * streams and our context of the SMMU put back, the clock's vote taken back (as ipa_firmware_stop() does
		 * for one that runs: ipa_loaded stays false, and nobody else would)
		 */
		if (taken) {
			(void)scm("to forget the IPA's image", SCM_PAS_SHUTDOWN, SCM_ONE_VALUE, pas_ipa, 0, 0, 0, &answer);
		}
		ipa_space_off();
		ipa_clock(false);
	}
	if (page != 0) {
		free_tz_page(page);
	}
	if (header != NULL) {
		uint8_t *gone = __DECONST(uint8_t *, header);

		kfree_data(gone, header_size);
	}
	for (uint32_t i = 0; i < 8; i++) {
		if (segment_file[i] != NULL) {
			uint8_t *gone = __DECONST(uint8_t *, segment_file[i]);

			kfree_data(gone, segment_size[i]);
		}
	}
	return ok;
}

static void
ipa_firmware_stop(void)
{
	uint64_t answer = ~0ull;

	/* (this processor's data path first: en1's poll is not to read the GSI once its clock is off) */
	hakios_ipa_data_stop(leaving);
	(void)scm("to shut the IPA's firmware down", SCM_PAS_SHUTDOWN, SCM_ONE_VALUE, pas_ipa, 0, 0, 0, &answer);
	if (!leaving) {
		ipa_space_off();
		ipa_clock(false);
	} else if (ipa_space.on) {
		/*
		 * (on the way back to the loader no lock is taken and nothing is said on the console: the streams and the context
		 * put back all the same, as the camera's are -- else the IPA's streams go on through tables in memory that the
		 * loader or the next kernel reuses)
		 */
		wr(apps_smmu.base + SMMU_SMR(ipa_space.match), ipa_space.old_smr);
		wr(apps_smmu.base + SMMU_S2CR(ipa_space.match), ipa_space.old_s2cr);
		wr(apps_smmu.base + SMMU_SMR(ipa_space.match_uc), ipa_space.old_smr_uc);
		wr(apps_smmu.base + SMMU_S2CR(ipa_space.match_uc), ipa_space.old_s2cr_uc);
		wr(apps_smmu_context.base + SMMU_CB_SCTLR, ipa_space.old_sctlr);
		ipa_space.on = false;
	}
}

/* ---- step 7: the DSP, started ---------------------------------------------------------------------- */

/*
 * Android's kernel (this phone, dmesg): the IPA's firmware first, then modem.mdt and its segments
 * into 0x8b800000..0x9ae00000, "Power/Clock ready", and QRTR's "ready" after that. Here the modem
 * is watched for as the audio DSP is (board/adsp.c, step 7): its SMP2P item, its doorbells, its
 * "slave-kernel" word, and its last words in item 421 if it gives up.
 */
static bool
step_start(void)
{
	struct smp2p words, last;
	uint64_t answer = ~0ull, started, now, ready_at = 0, handover_at = 0, limit;
	uint32_t state = 0, rang, changes = 0, wait_seconds = 10;
	int32_t result;
	bool have, spoke = false, handed_over = false, early_glink = false;

	if (!image_written) {
		printf("mpss: %u: the image is not in place\n", step);
		return false;
	}
	PE_parse_boot_argn("modem_wait", &wait_seconds, sizeof(wait_seconds));
	bzero(&last, sizeof(last));
	have = dsp_words(&last);
	announce("listen for the modem's doorbells, ask RPMh for its rails, tell the always-on processor that its image is "
	    "loaded, and ask TrustZone to authenticate the image and let the DSP out of reset");
	need(&ipcc);
	for (unsigned i = 0; i < 8 && (rang = rd(ipcc.base + IPCC_RECEIVED)) != IPCC_NOBODY &&
	    (rang >> 16 == IPCC_MPSS || rang == (IPCC_AOP << 16 | 0)); i++) {
		put(&ipcc, "heard", IPCC_CLEAR, rang);
	}
	put(&ipcc, "listened for", IPCC_ENABLE, IPCC_MPSS << 16 | IPCC_SMP2P);
	put(&ipcc, "listened for", IPCC_ENABLE, IPCC_MPSS << 16 | IPCC_GLINK);
	bzero(&doorbell, sizeof(doorbell));
	lck_mtx_lock(&dsp_lock);
	{
		ipa_loaded = ipa_fw_enabled() != 0 && ipa_firmware_load();
	}
	if (option("modem_share_off")) {
		printf("mpss: %u: the buffer is not shared with the modem (modem_share_off)\n", step);
	} else if (!rmtfs_buffer_make() || !rmtfs_share(true)) {
		printf("mpss: %u: THE MODEM GETS NO BUFFER FOR ITS FILES: it is started all the same, and will offer little\n", step);
	}
	/* Live Garnet adsp_start() order: QMP load_state=on -> rails -> crypto/rproc BW -> PAS_AUTH_AND_RESET -> unvote CE0. */
	if (!mailbox_send("{class: image, res: load_state, name: modem, val: on}")) {
		lck_mtx_unlock(&dsp_lock);
		return false;
	}
	if (!rails(384)) {
		mailbox_send("{class: image, res: load_state, name: modem, val: off}");
		lck_mtx_unlock(&dsp_lock);
		return false;
	}
	rails_asked = true;
	if (option("modem_xo") && xo_vote(true)) {
		xo_asked = true;
	}
	if (option("modem_rproc_bw") && !ipa_loaded && rproc_bw_vote(true)) {
		rproc_bw_asked = true;
	}
	if (!ce0_asked) {
		uint32_t ce0_at = 0;

		if (rail_position("CE0", 0, &ce0_at) >= 0 && ce0_at != 0 && rpmh_command("CE0", BCM_VOTE(true, 0x3fffu))) {
			ce0_asked = true;
		}
	}
	wdog_attach();
	result = scm("to authenticate the modem's image and start it", SCM_PAS_AUTH_AND_RESET, SCM_ONE_VALUE, pas_mpss, 0, 0, 0,
	    &answer);
	doorbell.since = started = now_us();
	image_written = false;
	/* Match live trace: drop qxm_crypto-ebi (CE0) immediately once PAS_AUTH_AND_RESET returns. */
	if (ce0_asked) {
		uint32_t ce0_at = 0;

		if (rail_position("CE0", 0, &ce0_at) >= 0 && ce0_at != 0) {
			rpmh_command("CE0", BCM_VOTE(false, 0));
		}
		ce0_asked = false;
	}
	if (result != 0 || answer != 0) {
		printf("mpss: %u: TRUSTZONE DOES NOT START THE MODEM: the call returns %d, its answer is %#llx\n", step, result,
		    answer);
		wdog_detach();
		if (rproc_bw_asked) {
			rproc_bw_vote(false);
			rproc_bw_asked = false;
		}
		if (xo_asked) {
			xo_vote(false);
			xo_asked = false;
		}
		mailbox_send("{class: image, res: load_state, name: modem, val: off}");
		rails(0);
		rails_asked = false;
		lck_mtx_unlock(&dsp_lock);
		return false;
	}
	dsp_started = true;
	lck_mtx_unlock(&dsp_lock);
	printf("mpss: %u: TRUSTZONE HAS AUTHENTICATED THE IMAGE AND LET THE MODEM OUT OF RESET; watching for %u s\n", step,
	    wait_seconds);
	limit = started + wait_seconds * 1000000ull;
	for (;;) {
		now = now_us();
		if (now >= limit || !dsp_started) {
			break;
		}
		doorbells();
		if (wdog_barks != wdog_seen_step7) {
			wdog_seen_step7 = wdog_barks;
			printf("mpss: %u: +%llu.%03llu ms: MODEM WATCHDOG BARKED (%u)\n", step,
			    (now - started) / 1000, (now - started) % 1000, wdog_seen_step7);
		}
		spoke = spoke || doorbell.glink + doorbell.smp2p != 0;
		if (dsp_words(&words) && (!have || memcmp(&words, &last, sizeof(words)) != 0)) {
			char when[64];

			snprintf(when, sizeof(when), "+%llu.%03llu ms: the DSP's item %s", (now - started) / 1000, (now - started) % 1000,
			    have ? "changes" : "APPEARS");
			if (changes++ < 40) {
				show_words(when, &words);
			}
			last = words;
			have = spoke = true;
			dsp_listen(&words);
			state = dsp_state(&words);
			if ((state & DSP_READY) && ready_at == 0) {
				ready_at = now;
				limit = now + 3000000ull;
				printf("mpss: %u: THE MODEM SAYS IT IS UP: \"slave-kernel\" says %#x, %llu.%03llu ms after TrustZone started "
				    "it\n", step, state, (now - started) / 1000, (now - started) % 1000);
			}
			if ((state & DSP_HANDOVER) && !handed_over) {
				uint32_t keep_rails = 0;

				handed_over = true;
				handover_at = now;
				PE_parse_boot_argn("modem_keep_rails", &keep_rails, sizeof(keep_rails));
				last_keep_rails = keep_rails;
				if (keep_rails != 0) {
					printf("mpss: %u: the DSP says it has asked for its own power (bit 2), %llu.%03llu ms after the start: keeping rails (modem_keep_rails=1)\n",
					    step, (now - started) / 1000, (now - started) % 1000);
				} else {
					printf("mpss: %u: the DSP says it has asked for its own power (bit 2), %llu.%03llu ms after the start: ours is "
					    "given back\n", step, (now - started) / 1000, (now - started) % 1000);
					lck_mtx_lock(&dsp_lock);
					if (rails_asked) {
						rails(0);
						rails_asked = false;
					}
					if (xo_asked) {
						xo_vote(false);
						xo_asked = false;
					}
					if (rproc_bw_asked) {
						rproc_bw_vote(false);
						rproc_bw_asked = false;
					}
					if (ce0_asked) {
						uint32_t ce0_at = 0;

						if (rail_position("CE0", 0, &ce0_at) >= 0 && ce0_at != 0) {
							rpmh_command("CE0", BCM_VOTE(false, 0));
						}
						ce0_asked = false;
					}
					lck_mtx_unlock(&dsp_lock);
				}
			}
			if (state & DSP_FATAL) {
				printf("mpss: %u: THE MODEM SAYS IT HAS GIVEN UP\n", step);
				show_crash_reason();
				modem_mark_dead();
				hakios_ipa_modem_crashed();
				break;
			}
		}
		if (ready_at == 0 && handed_over && !(state & DSP_FATAL) && handover_at != 0 &&
		    now - handover_at >= 50000ull && !option("modem_strict_ready")) {
			uint32_t dsz = 0, dat = smem_item(478, &dsz);
			uint32_t qsz = 0, qat = smem_item(480, &qsz);
			uint32_t dw[4] = { 0, 0, 0, 0 };

			if (dat != 0 && dsz >= 16 && qat != 0 && qsz >= 1024 && smem_peek(dat, dw, 16) && dw[3] > dw[2] &&
			    dw[3] - dw[2] >= 8) {
				early_glink = true;
				printf("mpss: %u: modem handed over (slave-kernel=%#x) and sent GLINK (their_tail=%u their_head=%u) "
				    "without bit 1 after %llu ms; continuing to GLINK/RMTFS\n", step, state, dw[2], dw[3],
				    (now - started) / 1000);
				break;
			}
		}
		sleep_us(200);
	}
	printf("mpss: %u: the watch is over after %llu ms; its doorbells heard: GLINK %u, SMP2P %u (ipcc raw=%#x, aop_db=%u, other_db=%u/%#x)\n", step,
	    (now_us() - started) / 1000, doorbell.glink, doorbell.smp2p, rd(ipcc.base + IPCC_RECEIVED),
	    doorbell.aop, doorbell.other, doorbell.first_other);
	{
		uint32_t dsz = 0, dat = smem_item(478, &dsz);
		uint32_t qsz = 0, qat = smem_item(480, &qsz);
		uint32_t isz = 0, iat = smem_item(605, &isz);
		uint32_t fsz = 0, fat = smem_item(497, &fsz);
		uint32_t ssz = 0, sat = smem_item(ITEM_SMP2P_THEIRS, &ssz);
		uint32_t w[16];

		if (dat != 0 && dsz >= 16) {
			bzero(w, sizeof(w));
			if (smem_peek(dat, w, dsz > 32 ? 32 : dsz)) {
				printf("mpss: %u: diag478 (glink desc %u B): our_tail=%u our_head=%u their_tail=%u their_head=%u w4=%#x w5=%#x w6=%#x w7=%#x\n",
				    step, dsz, w[0], w[1], w[2], w[3], w[4], w[5], w[6], w[7]);
			}
		}
		if (qat != 0 && qsz >= 32) {
			bzero(w, sizeof(w));
			if (smem_peek(qat, w, 64)) {
				printf("mpss: %u: diag480 (glink rx %u B): %08x %08x %08x %08x %08x %08x %08x %08x\n",
				    step, qsz, w[0], w[1], w[2], w[3], w[4], w[5], w[6], w[7]);
			}
		}
		if (iat != 0 && isz >= 16) {
			bzero(w, sizeof(w));
			if (smem_peek(iat, w, isz > 32 ? 32 : isz)) {
				printf("mpss: %u: diag605 (%u B): %08x %08x %08x %08x %08x %08x %08x %08x\n",
				    step, isz, w[0], w[1], w[2], w[3], w[4], w[5], w[6], w[7]);
			}
		}
		if (fat != 0 && fsz >= 32) {
			bzero(w, sizeof(w));
			if (smem_peek(fat, w, 32)) {
				printf("mpss: %u: diag497 (%u B): %08x %08x %08x %08x %08x %08x %08x %08x\n",
				    step, fsz, w[0], w[1], w[2], w[3], w[4], w[5], w[6], w[7]);
			}
		}
		if (sat != 0 && ssz >= 48) {
			bzero(w, sizeof(w));
			if (smem_peek(sat, w, 64)) {
				printf("mpss: %u: diag435 (raw %u B): magic=%#x ver=%#x procs=%#x cnt=%#x flags=%#x w5=%#x w6=%#x w7=%#x w8=%#x w9=%#x\n",
				    step, ssz, w[0], w[1], w[2], w[3], w[4], w[5], w[6], w[7], w[8], w[9]);
			}
		}
		if (ipa_loaded) {
			ipa_status("step7-end");
		}
		printf("mpss: %u: diag-ipcc: rx=%#x\n", step, rd(ipcc.base + IPCC_RECEIVED));
	}
	show_partition();
	if (our_item != 0 && smem_peek(our_item, &words, sizeof(words))) {
		show_words("our item (428) now", &words);
	}
	if (dsp_words(&words)) {
		show_words("the DSP's item (435) now", &words);
	}
	{
		/* (what is at the bottom of our partition, entry by entry, as it is now) */
		uint32_t cacheline = 0, size = 0, partition = smem_partition(SMEM_US, SMEM_MPSS, &cacheline, &size);
		struct smem_partition header;
		struct smem_entry entry;

		if (partition != 0 && smem_peek(partition, &header, sizeof(header))) {
			printf("mpss: %u: the partition's header: hosts %u and %u, size %#x, free from the bottom at +%#x, from the top at "
			    "+%#x; the table's line size %u\n", step, header.host0, header.host1, header.size, header.free_uncached,
			    header.free_cached, cacheline);
			for (uint32_t at = sizeof(header), n = 0; at + sizeof(entry) <= header.size && n < 8; n++) {
				smem_peek(partition + at, &entry, sizeof(entry));
				printf("mpss: %u:   +%#x: canary %#x item %u size %u padding %u/%u\n", step, at, entry.canary, entry.item,
				    entry.size, entry.padding_data, entry.padding_header);
				if (entry.canary != SMEM_CANARY) {
					break;
				}
				at += sizeof(entry) + entry.padding_header + entry.size;
			}
		}
	}
	if (state & DSP_FATAL) {
		return false;
	}
	if (ready_at == 0 && !early_glink) {
		printf("mpss: %u: %s\n", step, spoke ? "THE MODEM RUNS BUT HAS NOT SAID \"UP\"" : "NOT A WORD FROM THE MODEM");
		show_crash_reason();
	}
	return ready_at != 0 || early_glink;
}

/* ---- GLINK (board/wifi.c; items 478 to 480 of our partition with the modem) ------------------- */

#define ITEM_GLINK_DESCRIPTOR   478
#define ITEM_GLINK_OUR_QUEUE    479
#define ITEM_GLINK_THEIR_QUEUE  480
#define GLINK_OUR_TAIL          0
#define GLINK_OUR_HEAD          4
#define GLINK_THEIR_TAIL        8
#define GLINK_THEIR_HEAD        12
#define GLINK_RESERVE           16

enum {
	GLINK_VERSION = 0, GLINK_VERSION_ACK = 1, GLINK_OPEN = 2, GLINK_CLOSE = 3, GLINK_OPEN_ACK = 4, GLINK_INTENT = 5,
	GLINK_DONE = 6, GLINK_INTENT_REQUEST = 7, GLINK_INTENT_REQUEST_ACK = 8, GLINK_DATA = 9, GLINK_CLOSE_ACK = 11,
	GLINK_DATA_MORE = 12, GLINK_READ_NOTIFY = 13, GLINK_DONE_REUSE = 14, GLINK_SIGNALS = 15,
};
#define GLINK_VERSION_1         1
#define GLINK_INTENT_REUSE      1u

struct glink_message {
	uint16_t command, param1;
	uint32_t param2;
};
struct glink_packet {
	struct glink_packet *next;
	uint32_t length;
	uint8_t data[];
};

/* The one channel we answer when the modem opens it: IPCRTR, which carries QRTR (dt: qcom,intents of qcom,modem_qrtr). */
enum { CHANNEL_QRTR, CHANNELS };

struct glink_channel {
	const char *name;
	uint32_t ours;                          /* our number for it */
	struct {
		uint32_t size, count;
	} intents[3];
	uint32_t theirs;                        /* the DSP's number for it; 0: it has not opened it */
	bool asked, acknowledged, open;         /* our open sent; acknowledged; both ways done and our intents told */
	bool request_answered, request_granted; /* our last request for an intent */
	struct {
		uint32_t id, size;
		bool there, in_use;
	} their_intents[64];                    /* what we may send into */
	struct {
		uint32_t size, fill;
		uint8_t *data;
		bool dropping;                  /* a packet too long for it is being let go of, to its last piece */
	} our_intents[24];                      /* what the DSP may send into; an intent's number is its place here + 1 */
	uint32_t our_intent_count;
	uint32_t openings;                      /* how many times it has been open both ways since step 9 took up the link */
	struct glink_packet *first, *last;      /* received, in order */
};

static LCK_MTX_DECLARE(glink_lock, &mpss_lock_group);
static struct {
	uint32_t descriptor, ours, ours_size, theirs, theirs_size;
	bool up, broken;
	bool stopping;                          /* the run ends (hakios_mpss_stop()): nothing more is sent, nor waited for */
	uint32_t features;
	bool agreed;
	struct glink_channel channel[CHANNELS];
	uint32_t said, heard, trace;
	char others[4][33];                     /* the channels the DSP opens that nobody here speaks (for the log) */
	/*
	 * Our control messages that found no room in our queue (an answer to the DSP's: done-reuse, open-ack, ...), sent
	 * in order before anything else once there is room, as Linux's qcom_glink_tx() waits for room for them: one
	 * dropped would leave the DSP waiting for an intent back, or an acknowledgement, for good
	 */
	struct {
		struct glink_message message;
		uint32_t more_length;
		uint8_t more[48];
	} pending[32];
	uint32_t pending_first, pending_count, pending_lost;
} glink = {
	.channel = {
		[CHANNEL_QRTR] = { .name = "IPCRTR", .ours = 1, .intents = { { 0x800, 5 }, { 0x2000, 3 }, { 0x4400, 2 } } },
	},
};

static struct glink_channel *
glink_theirs(uint32_t theirs)
{
	for (unsigned c = 0; c < CHANNELS; c++) {
		if (glink.channel[c].theirs != 0 && glink.channel[c].theirs == theirs) {
			return &glink.channel[c];
		}
	}
	return NULL;
}

static bool
glink_find(void)
{
	uint32_t size = 0;

	glink.descriptor = smem_item(ITEM_GLINK_DESCRIPTOR, &size);
	if (glink.descriptor == 0 || size != 32) {
		return false;
	}
	glink.ours = smem_item(ITEM_GLINK_OUR_QUEUE, &glink.ours_size);
	glink.theirs = smem_item(ITEM_GLINK_THEIR_QUEUE, &glink.theirs_size);
	return glink.ours != 0 && glink.theirs != 0 && glink.ours_size >= 1024 && glink.theirs_size >= 1024 &&
	       !(glink.ours_size & 7) && !(glink.theirs_size & 7);
}

static void
glink_reset(void)
{
	uint32_t size = 0, descriptor = smem_item(ITEM_GLINK_DESCRIPTOR, &size);

	if (descriptor == 0 || size != 32) {
		printf("mpss: %u: GLINK's descriptor (item %u) is not there: nothing to reset\n", step, ITEM_GLINK_DESCRIPTOR);
		return;
	}
	printf("mpss: %u: GLINK's descriptor at %#x: our queue read to %#x and written to %#x, the DSP's read to %#x and written "
	    "to %#x\n", step, smem_phys + descriptor, smem_word(descriptor + GLINK_OUR_TAIL), smem_word(descriptor + GLINK_OUR_HEAD),
	    smem_word(descriptor + GLINK_THEIR_TAIL), smem_word(descriptor + GLINK_THEIR_HEAD));
	if (smem_word(descriptor + GLINK_OUR_HEAD) != 0 || smem_word(descriptor + GLINK_THEIR_TAIL) != 0) {
		printf("mpss: %u: about to write our two marks there (+4, +8): 0\n", step);
		smem_poke(descriptor + GLINK_OUR_HEAD, 0);
		smem_poke(descriptor + GLINK_THEIR_TAIL, 0);
		settle();
	}
}

static uint32_t
glink_waiting(void)
{
	uint32_t head = smem_word(glink.descriptor + GLINK_THEIR_HEAD), tail = smem_word(glink.descriptor + GLINK_THEIR_TAIL);

	if (head >= glink.theirs_size || tail >= glink.theirs_size) {
		return 0;
	}
	/* Read head before peeking the queue bytes the modem wrote (matches adsp.c). */
	settle();
	return head >= tail ? head - tail : glink.theirs_size - tail + head;
}

static void
glink_peek(void *to, uint32_t offset, uint32_t count)
{
	uint32_t at = (smem_word(glink.descriptor + GLINK_THEIR_TAIL) + offset) % glink.theirs_size;

	for (uint32_t i = 0; i < count; i++) {
		((uint8_t *)to)[i] = smem[glink.theirs + (at + i) % glink.theirs_size];
	}
}

static void
glink_advance(uint32_t count)
{
	/* Complete queue reads before returning room via tail (matches adsp.c). */
	settle();
	smem_poke(glink.descriptor + GLINK_THEIR_TAIL, (smem_word(glink.descriptor + GLINK_THEIR_TAIL) + count) % glink.theirs_size);
}

static uint32_t
glink_room(void)
{
	uint32_t head = smem_word(glink.descriptor + GLINK_OUR_HEAD), tail = smem_word(glink.descriptor + GLINK_OUR_TAIL), room;

	if (head >= glink.ours_size || tail >= glink.ours_size) {
		return 0;
	}
	room = tail <= head ? glink.ours_size - head + tail : tail - head;
	return room < GLINK_RESERVE ? 0 : room - GLINK_RESERVE;
}

static bool
glink_put(const void *first, uint32_t first_length, const void *second, uint32_t second_length)
{
	volatile uint8_t *queue = (volatile uint8_t *)(uintptr_t)smem + glink.ours;
	uint32_t head = smem_word(glink.descriptor + GLINK_OUR_HEAD), length = first_length + second_length;
	uint32_t padded = (length + 7) & ~7u;

	if (!glink.up || glink_room() < padded) {
		return false;
	}
	for (uint32_t i = 0; i < padded; i++) {
		queue[(head + i) % glink.ours_size] = i < first_length ? ((const uint8_t *)first)[i] :
		    i < length ? ((const uint8_t *)second)[i - first_length] : 0;
	}
	settle();
	smem_poke(glink.descriptor + GLINK_OUR_HEAD, (head + padded) % glink.ours_size);
	settle();
	wr(ipcc.base + IPCC_SEND, IPCC_MPSS << 16 | IPCC_GLINK);
	glink.said++;
	return true;
}

static const char *
glink_name(unsigned command)
{
	static const char *const names[] = {
		"version", "version-ack", "open", "close", "open-ack", "intent", "done", "intent-request", "intent-request-ack",
		"data", "10", "close-ack", "data-more", "read-notify", "done-reuse", "signals"
	};

	return command < sizeof(names) / sizeof(names[0]) ? names[command] : "?";
}

/* The control messages that waited for room, sent in order while there is room for them. With glink_lock held. */
static void
glink_say_pending(void)
{
	while (glink.pending_count != 0) {
		uint32_t at = glink.pending_first % (sizeof(glink.pending) / sizeof(glink.pending[0]));

		if (!glink_put(&glink.pending[at].message, sizeof(glink.pending[at].message), glink.pending[at].more,
		    glink.pending[at].more_length)) {
			return;
		}
		glink.pending_first++;
		glink.pending_count--;
	}
}

static void
glink_say(unsigned command, uint32_t param1, uint32_t param2, const void *more, uint32_t more_length)
{
	struct glink_message message = { .command = (uint16_t)command, .param1 = (uint16_t)param1, .param2 = param2 };
	const uint32_t most = sizeof(glink.pending) / sizeof(glink.pending[0]);
	bool sent;

	glink_say_pending();
	sent = glink.pending_count == 0 && glink_put(&message, sizeof(message), more, more_length);
	if (!sent && glink.up && glink.pending_count < most && more_length <= sizeof(glink.pending[0].more)) {
		uint32_t at = (glink.pending_first + glink.pending_count) % most;

		glink.pending[at].message = message;
		glink.pending[at].more_length = more_length;
		if (more_length != 0) {
			memcpy(glink.pending[at].more, more, more_length);
		}
		glink.pending_count++;
		if (glink.trace > 0) {
			glink.trace--;
			printf("mpss: glink: > %s %u %#x: no room in our queue yet, sent once there is\n", glink_name(command), param1, param2);
		}
		return;
	}
	if (glink.trace > 0 || !sent) {
		glink.trace -= glink.trace > 0;
		glink.pending_lost += !sent;
		printf("mpss: glink: > %s %u %#x%s\n", glink_name(command), param1, param2, sent ? "" : ": NO ROOM IN OUR QUEUE, not sent");
	}
}

static bool
glink_offer(struct glink_channel *channel, uint32_t size)
{
	uint32_t words[2] = { size, channel->our_intent_count + 1 }, i = channel->our_intent_count;

	if (i >= sizeof(channel->our_intents) / sizeof(channel->our_intents[0]) || size == 0 || size > 0x10000) {
		return false;
	}
	if (channel->our_intents[i].data != NULL && channel->our_intents[i].size != size) {
		kfree_data(channel->our_intents[i].data, channel->our_intents[i].size);    /* (another size: not leaked) */
		channel->our_intents[i].data = NULL;
	}
	if (channel->our_intents[i].data == NULL) {
		channel->our_intents[i].data = kalloc_data(size, Z_WAITOK | Z_ZERO);
	}
	if (channel->our_intents[i].data == NULL) {
		return false;
	}
	channel->our_intents[i].size = size;
	channel->our_intents[i].fill = 0;
	channel->our_intents[i].dropping = false;
	channel->our_intent_count++;
	glink_say(GLINK_INTENT, channel->ours, 1, words, sizeof(words));
	return true;
}

/* Everything the DSP has put into its queue, taken out and acted on (Linux's qcom_glink_native_rx()). With glink_lock held. */
static void
glink_pump(void)
{
	struct glink_message message;
	struct glink_channel *channel;
	uint32_t words[4];
	char name[33];

	glink_say_pending();
	while (glink.up && !glink.broken) {
		uint32_t waiting = glink_waiting(), length, piece = 0;
		uint64_t whole;

		if (waiting < sizeof(message)) {
			return;
		}
		glink_peek(&message, 0, sizeof(message));
		if (message.command == GLINK_DATA || message.command == GLINK_DATA_MORE) {
			if (waiting < 16) {
				return;
			}
			glink_peek(words, 8, 8);
			piece = words[0];
		}
		/*
		 * (64 bits, as board/glink_queue.h counts for the audio DSP: the counts are the modem's, and in 32 an OPEN of 0xfffffff8 bytes was 0 -- handled
		 * for ever, glink_lock held, the run's end waiting behind it -- and 2^29 intents a message of eight)
		 */
		whole = sizeof(message);
		if (message.command == GLINK_OPEN) {
			whole += message.param2;
		} else if (message.command == GLINK_INTENT) {
			whole += 8ull * message.param2;
		} else if (message.command == GLINK_DATA || message.command == GLINK_DATA_MORE) {
			whole = 16ull + piece;
		}
		whole = (whole + 7) & ~7ull;
		length = whole > UINT32_MAX ? UINT32_MAX : (uint32_t)whole;
		if (whole > glink.theirs_size - 8) {
			printf("mpss: glink: A MESSAGE OF %u BYTES (%s %u %#x): not believed, and nothing more is read\n", length,
			    glink_name(message.command), message.param1, message.param2);
			glink.broken = true;
			return;
		}
		if (waiting < length) {
			return;
		}
		glink.heard++;
		if (glink.trace > 0 && message.command != GLINK_DATA && message.command != GLINK_DATA_MORE &&
		    message.command != GLINK_INTENT && message.command != GLINK_DONE_REUSE) {
			glink.trace--;
			printf("mpss: glink: < %s %u %#x\n", glink_name(message.command), message.param1, message.param2);
		}
		switch (message.command) {
		case GLINK_VERSION:
			if (message.param1 == GLINK_VERSION_1) {
				glink.features &= message.param2;
			}
			glink_advance(length);
			glink_say(GLINK_VERSION_ACK, GLINK_VERSION_1, glink.features, NULL, 0);
			break;
		case GLINK_VERSION_ACK:
			glink_advance(length);
			if (message.param1 == GLINK_VERSION_1 && message.param2 == glink.features) {
				glink.agreed = true;
			} else if (message.param1 != 0) {
				glink.features &= message.param2;
				glink_say(GLINK_VERSION, GLINK_VERSION_1, glink.features, NULL, 0);
			}
			break;
		case GLINK_OPEN:
			bzero(name, sizeof(name));
			glink_peek(name, sizeof(message), message.param2 < sizeof(name) - 1 ? message.param2 : sizeof(name) - 1);
			glink_advance(length);
			channel = NULL;
			for (unsigned c = 0; c < CHANNELS; c++) {
				if (strcmp(name, glink.channel[c].name) == 0) {
					channel = &glink.channel[c];
				}
			}
			printable(name, sizeof(name), name, sizeof(name));     /* (as it is said, and kept for the log) */
			if (channel == NULL) {
				printf("mpss: glink: the DSP opens \"%s\" as its channel %u: left unanswered, nobody here speaks it\n", name,
				    message.param1);
				for (unsigned i = 0; i < 4; i++) {
					if (glink.others[i][0] == 0) {
						strlcpy(glink.others[i], name, sizeof(glink.others[i]));
						break;
					}
				}
				break;
			}
			printf("mpss: glink: the DSP opens \"%s\" as its channel %u: acknowledged, and opened from our side as channel %u\n",
			    name, message.param1, channel->ours);
			channel->theirs = message.param1;
			glink_say(GLINK_OPEN_ACK, channel->theirs, 0, NULL, 0);
			if (!channel->asked) {
				uint32_t size = (uint32_t)strlen(channel->name) + 1;

				bzero(name, sizeof(name));
				strlcpy(name, channel->name, sizeof(name));
				glink_say(GLINK_OPEN, channel->ours, size, name, (size + 7) & ~7u);
				channel->asked = true;
			}
			break;
		case GLINK_OPEN_ACK:
			glink_advance(length);
			for (unsigned c = 0; c < CHANNELS; c++) {
				if (message.param1 == glink.channel[c].ours) {
					glink.channel[c].acknowledged = true;
				}
			}
			break;
		case GLINK_INTENT:
			channel = glink_theirs(message.param1);
			for (uint32_t i = 0; channel != NULL && i < message.param2; i++) {
				int place = -1;

				glink_peek(words, 8 + 8 * i, 8);
				/*
				 * (an intent we know of, told again, in its place -- looked for among all of them before a free one is
				 * taken: a free place before it, of an intent taken back, would have it twice, the old size kept beside
				 * the new, and a message sent into it at the old)
				 */
				for (unsigned n = 0; n < sizeof(channel->their_intents) / sizeof(channel->their_intents[0]); n++) {
					if (channel->their_intents[n].there && channel->their_intents[n].id == words[1]) {
						place = (int)n;
						break;
					}
					if (!channel->their_intents[n].there && place < 0) {
						place = (int)n;
					}
				}
				if (place >= 0) {
					channel->their_intents[place].there = true;
					channel->their_intents[place].in_use = false;
					channel->their_intents[place].size = words[0];
					channel->their_intents[place].id = words[1];
				}
			}
			glink_advance(length);
			break;
		case GLINK_DONE:
		case GLINK_DONE_REUSE:
			channel = glink_theirs(message.param1);
			for (unsigned n = 0; channel != NULL && n < sizeof(channel->their_intents) / sizeof(channel->their_intents[0]); n++) {
				if (channel->their_intents[n].there && channel->their_intents[n].id == message.param2) {
					channel->their_intents[n].in_use = false;
					channel->their_intents[n].there = message.command == GLINK_DONE_REUSE;
				}
			}
			glink_advance(length);
			break;
		case GLINK_INTENT_REQUEST:
			glink_advance(length);
			if ((channel = glink_theirs(message.param1)) != NULL) {
				bool granted = glink_offer(channel, message.param2);

				glink_say(GLINK_INTENT_REQUEST_ACK, channel->ours, granted, NULL, 0);
			}
			break;
		case GLINK_INTENT_REQUEST_ACK:
			glink_advance(length);
			for (unsigned c = 0; c < CHANNELS; c++) {
				if (message.param1 == glink.channel[c].theirs || message.param1 == glink.channel[c].ours) {
					glink.channel[c].request_answered = true;
					glink.channel[c].request_granted = message.param2 != 0;
				}
			}
			break;
		case GLINK_DATA:
		case GLINK_DATA_MORE: {
			uint32_t intent = message.param2 - 1;

			channel = glink_theirs(message.param1);
			if (channel == NULL || intent >= channel->our_intent_count) {
				printf("mpss: glink: < data of %u bytes on channel %u for intent %u: NOT OURS, dropped\n", words[0],
				    message.param1, message.param2);
				glink_advance(length);
				break;
			}
			if (channel->our_intents[intent].dropping ||
			    words[0] > channel->our_intents[intent].size - channel->our_intents[intent].fill) {
				/*
				 * Too much for the intent: the whole packet is let go of, the pieces still to come with it, and the
				 * intent given back at its end (as board/adsp.c does) -- not kept by the modem as used for good, nor
				 * half filled for the next, nor the last piece, which fits, handed on as a datagram of its own.
				 */
				if (!channel->our_intents[intent].dropping) {
					printf("mpss: glink: < data of %u bytes on channel %u for intent %u: TOO MUCH, the packet dropped\n",
					    words[0], message.param1, message.param2);
				}
				channel->our_intents[intent].dropping = words[1] != 0;
				channel->our_intents[intent].fill = 0;
				glink_advance(length);
				if (words[1] == 0) {
					glink_say(GLINK_DONE_REUSE, channel->ours, message.param2, NULL, 0);
				}
				break;
			}
			glink_peek(channel->our_intents[intent].data + channel->our_intents[intent].fill, 16, words[0]);
			channel->our_intents[intent].fill += words[0];
			glink_advance(length);
			if (words[1] == 0) {
				struct glink_packet *packet = kalloc_data(sizeof(*packet) + channel->our_intents[intent].fill, Z_WAITOK);

				if (packet != NULL) {
					packet->next = NULL;
					packet->length = channel->our_intents[intent].fill;
					memcpy(packet->data, channel->our_intents[intent].data, packet->length);
					if (channel->last != NULL) {
						channel->last->next = packet;
					} else {
						channel->first = packet;
					}
					channel->last = packet;
				}
				channel->our_intents[intent].fill = 0;
				glink_say(GLINK_DONE_REUSE, channel->ours, message.param2, NULL, 0);
			}
			break;
		}
		case GLINK_READ_NOTIFY:
			glink_advance(length);
			wr(ipcc.base + IPCC_SEND, IPCC_MPSS << 16 | IPCC_GLINK);
			break;
		case GLINK_CLOSE:
			glink_advance(length);
			glink_say(GLINK_CLOSE_ACK, message.param1, 0, NULL, 0);
			if ((channel = glink_theirs(message.param1)) != NULL) {
				printf("mpss: glink: THE DSP CLOSES \"%s\": closed from our side too, to be opened afresh\n", channel->name);
				/*
				 * (as Linux's qcom_glink_rx_close(): our side closed as well, and nothing of the session kept -- its
				 * intents are not the next one's, and an open that is not sent again is never acknowledged again)
				 */
				if (channel->asked) {
					glink_say(GLINK_CLOSE, channel->ours, 0, NULL, 0);
				}
				channel->open = false;
				channel->theirs = 0;
				channel->asked = false;
				channel->acknowledged = false;
				channel->request_answered = channel->request_granted = false;
				bzero(channel->their_intents, sizeof(channel->their_intents));
				channel->our_intent_count = 0;  /* (their buffers kept: offered again, as they are, once it is open) */
				for (unsigned n = 0; n < sizeof(channel->our_intents) / sizeof(channel->our_intents[0]); n++) {
					channel->our_intents[n].fill = 0;
					channel->our_intents[n].dropping = false;
				}
			}
			break;
		case GLINK_CLOSE_ACK:
		case GLINK_SIGNALS:
			glink_advance(length);
			break;
		default:
			printf("mpss: glink: A MESSAGE THIS DOES NOT KNOW (%u, %u, %#x): nothing more is read\n", message.command,
			    message.param1, message.param2);
			glink.broken = true;
			return;
		}
		for (unsigned c = 0; c < CHANNELS; c++) {
			channel = &glink.channel[c];
			if (channel->theirs != 0 && channel->acknowledged && !channel->open) {
				channel->open = true;
				channel->openings++;
				printf("mpss: glink: THE CHANNEL \"%s\" IS OPEN both ways (ours %u, the DSP's %u); telling the DSP our intents\n",
				    channel->name, channel->ours, channel->theirs);
				for (unsigned i = 0; i < 3; i++) {
					for (unsigned n = 0; n < channel->intents[i].count; n++) {
						glink_offer(channel, channel->intents[i].size);
					}
				}
			}
		}
	}
}

/*
 * One whole message to the DSP on a channel; waits up to five seconds for an intent of the DSP's that it fits,
 * and not at all once the run ends: a modem that has died gives no intent back, and the ports closed then
 * (each tells the modem with a message of its own) would wait five seconds apiece.
 */
static int
glink_send(struct glink_channel *channel, const void *data, uint32_t length)
{
	struct {
		struct glink_message message;
		uint32_t size, left;
	} header = { { GLINK_DATA, (uint16_t)channel->ours, 0 }, length, 0 };
	bool asked = false, fits;
	int found = -1;

	lck_mtx_lock(&glink_lock);
	if (glink.up && length + sizeof(header) + 8 > glink.ours_size - GLINK_RESERVE) {
		lck_mtx_unlock(&glink_lock);
		return EMSGSIZE;
	}
	for (unsigned waited = 0;; waited++) {
		glink_pump();
		if (!glink.up || !channel->open || glink.broken || glink.stopping) {
			lck_mtx_unlock(&glink_lock);
			return ENOTCONN;
		}
		found = -1;
		fits = false;
		for (unsigned n = 0; n < sizeof(channel->their_intents) / sizeof(channel->their_intents[0]); n++) {
			if (!channel->their_intents[n].there || channel->their_intents[n].size < length) {
				continue;
			}
			fits = true;
			if (!channel->their_intents[n].in_use &&
			    (found < 0 || channel->their_intents[n].size < channel->their_intents[found].size)) {
				found = (int)n;
			}
		}
		if (found >= 0 && glink.pending_count == 0 && glink_room() >= ((length + sizeof(header) + 7) & ~7u)) {
			break;                  /* (after the control messages that wait: they go first) */
		}
		if (!fits && !asked) {
			channel->request_answered = false;
			glink_say(GLINK_INTENT_REQUEST, channel->ours, length, NULL, 0);
			asked = true;
		}
		if (waited >= 5000 || (!fits && asked && channel->request_answered && !channel->request_granted)) {
			lck_mtx_unlock(&glink_lock);
			return found < 0 ? ENOBUFS : EAGAIN;
		}
		lck_mtx_unlock(&glink_lock);
		sleep_ms(1);
		lck_mtx_lock(&glink_lock);
	}
	channel->their_intents[found].in_use = true;
	header.message.param2 = channel->their_intents[found].id;
	glink_put(&header, sizeof(header), data, length);
	lck_mtx_unlock(&glink_lock);
	return 0;
}

/* ---- QRTR: the router's datagrams, and ports of ours (board/wifi.c) ------------------------------ */

/*
 * What goes over the channel: datagrams of Qualcomm's IPC router, each with a header that says
 * who sends it (a node, a port) and to whom, and of which kind. The control port hears of the
 * services the modem offers ("new server": a service, an instance, a node, a port), and later
 * their going. We are node 1 (Linux's default, and what this phone's Android is); the modem says
 * who it is in what it sends. The interface for the rest of the kernel is sys/board/qrtr.h:
 * the four calls at the end of this section, which the NAS client (board/nas.c) and the QMI
 * helpers (board/qmi.c) take.
 */
#define HAKIOS_QRTR_MAX        8192            /* the most a datagram holds, either way */
#define QRTR_US                 1u
#define QRTR_CONTROL            0xfffffffeu     /* the control port */
#define QRTR_FIRST_PORT         0x4000u         /* where Linux begins numbering ports that ask for no number */
enum { QRTR_DATA = 1, QRTR_HELLO = 2, QRTR_BYE = 3, QRTR_NEW_SERVER = 4, QRTR_DEL_SERVER = 5, QRTR_DEL_CLIENT = 6, QRTR_RESUME_TX = 7,
       QRTR_NEW_LOOKUP = 10, QRTR_DEL_LOOKUP = 11 };

struct qrtr_header {                            /* version 1, which Linux sends; version 2 is read as well */
	uint32_t version, type, from_node, from_port, confirm, size, to_node, to_port;
};
struct qrtr_control {
	uint32_t command;
	uint32_t words[4];                      /* a server: service, instance, node, port; a client: node, port */
};

struct hakios_qrtr_port {
	uint32_t number;                        /* 0: free */
	hakios_qrtr_receive_t receive;
	hakios_qrtr_server_t server;
	void *context;
	struct {
		uint32_t service, instance;     /* the instance as on the wire: version | instance << 8; 0: any */
		bool asked;
		bool fresh;                     /* not yet told of the services that were there before it */
	} lookups[4];
};

static LCK_MTX_DECLARE(qrtr_lock, &mpss_lock_group);    /* the tables below */
static LCK_MTX_DECLARE(qrtr_calling, &mpss_lock_group); /* held by the link's thread around a callback */
static struct hakios_qrtr_port qrtr_ports[64];
static struct {
	uint32_t service, instance, node, port;
	bool there;
} qrtr_servers[128];
static uint32_t qrtr_peer;                      /* the modem's node; 0: it has not said */
static uint32_t qrtr_next_port = QRTR_FIRST_PORT, qrtr_in, qrtr_out, qrtr_hellos, qrtr_lookups;
static uint32_t qrtr_hello_answered;    /* the opening of "IPCRTR" (its count) whose hello has been answered; 0: none */
static thread_t link_thread_is;

/* The name service's side: our servers, told of on hello and on lookup (rmtfs, tftp, servreg, IPA, IMS DCM/RTP). */
static struct {
	uint32_t service, instance, port;
} our_servers[6];
static volatile bool modem_dead;
static void ims_servers_start(void);
static void ims_servers_stop(void);
static void call_probe_again(void);
static uint32_t rmtfs_requests, rmtfs_reads, rmtfs_writes, rmtfs_sectors_read, rmtfs_sectors_written, rmtfs_refused;
static uint32_t tftp_requests, tftp_served, tftp_refused, servreg_requests;

/* Cross-DSP QRTR bridge queue (ADSP node 5 -> MPSS node 0), drained non-blockingly by link_thread. */
#define QRTR_BRIDGE_MAX_QUEUED  128u
struct qrtr_bridge_item {
	struct qrtr_bridge_item *next;
	struct hakios_qrtr_bridge_pkt hdr;
	uint8_t data[];
};
static LCK_MTX_DECLARE(qrtr_bridge_lock, &mpss_lock_group);
static struct qrtr_bridge_item *qrtr_bridge_head, *qrtr_bridge_tail;
static uint32_t qrtr_bridge_queued, qrtr_bridge_enq, qrtr_bridge_sent, qrtr_bridge_rx_fwd;
static uint32_t qrtr_bridge_drop_down, qrtr_bridge_drop_full, qrtr_bridge_ctrl_fwd, qrtr_bridge_data_log;

/* One datagram out, of any type, with explicit source node and confirm flag. */
static int
qrtr_out_packet_raw(uint32_t type, uint32_t from_node, uint32_t from_port, uint32_t confirm,
    uint32_t to_node, uint32_t to_port, const void *data, uint32_t length)
{
	uint32_t padded = (length + 3) & ~3u;
	struct qrtr_header *packet;
	int error;

	if (length == 0 || length > HAKIOS_QRTR_MAX) {
		return EMSGSIZE;
	}
	packet = kalloc_data(sizeof(*packet) + padded, Z_WAITOK | Z_ZERO);
	if (packet == NULL) {
		return ENOMEM;
	}
	packet->version = 1;
	packet->type = type;
	packet->from_node = from_node;
	packet->from_port = from_port;
	packet->confirm = confirm;
	packet->size = length;
	packet->to_node = to_node;
	packet->to_port = to_port;
	memcpy(packet + 1, data, length);
	error = glink_send(&glink.channel[CHANNEL_QRTR], packet, (uint32_t)sizeof(*packet) + padded);
	kfree_data(packet, sizeof(*packet) + padded);
	qrtr_out += error == 0;
	return error;
}

/* One datagram out, of any type. */
static int
qrtr_out_packet(uint32_t type, uint32_t from_port, uint32_t to_node, uint32_t to_port, const void *data, uint32_t length)
{
	return qrtr_out_packet_raw(type, QRTR_US, from_port, 0, to_node, to_port, data, length);
}

static bool
qrtr_glink_intent_ready(uint32_t packet_len)
{
	struct glink_channel *channel = &glink.channel[CHANNEL_QRTR];
	bool ready = false;

	lck_mtx_lock(&glink_lock);
	if (glink.up && !modem_dead && channel->open && glink_room() >= 16u + ((packet_len + 7u) & ~7u)) {
		for (unsigned i = 0; i < sizeof(channel->their_intents) / sizeof(channel->their_intents[0]); i++) {
			if (channel->their_intents[i].there && !channel->their_intents[i].in_use &&
			    channel->their_intents[i].size >= packet_len) {
				ready = true;
				break;
			}
		}
		if (!ready && channel->request_answered) {
			channel->request_answered = false;
			channel->request_granted = false;
			glink_say(GLINK_INTENT_REQUEST, channel->ours, packet_len, NULL, 0);
		}
	}
	lck_mtx_unlock(&glink_lock);
	return ready;
}

int
hakios_mpss_qrtr_forward(const struct hakios_qrtr_bridge_pkt *hdr, const void *data)
{
	struct qrtr_bridge_item *item;

	if (hdr == NULL || data == NULL || hdr->size == 0 || hdr->size > HAKIOS_QRTR_MAX) {
		return EINVAL;
	}
	if (!glink.channel[CHANNEL_QRTR].open || qrtr_hello_answered == 0 || modem_dead) {
		qrtr_bridge_drop_down++;
		return ENOTCONN;
	}
	lck_mtx_lock(&qrtr_bridge_lock);
	if (qrtr_bridge_queued >= QRTR_BRIDGE_MAX_QUEUED) {
		qrtr_bridge_drop_full++;
		lck_mtx_unlock(&qrtr_bridge_lock);
		return ENOBUFS;
	}
	lck_mtx_unlock(&qrtr_bridge_lock);
	item = kalloc_data(sizeof(*item) + hdr->size, Z_WAITOK);
	if (item == NULL) {
		return ENOMEM;
	}
	item->next = NULL;
	item->hdr = *hdr;
	memcpy(item->data, data, hdr->size);
	lck_mtx_lock(&qrtr_bridge_lock);
	if (qrtr_bridge_tail != NULL) {
		qrtr_bridge_tail->next = item;
	} else {
		qrtr_bridge_head = item;
	}
	qrtr_bridge_tail = item;
	qrtr_bridge_queued++;
	qrtr_bridge_enq++;
	lck_mtx_unlock(&qrtr_bridge_lock);
	return 0;
}

static void
qrtr_bridge_drain(void)
{
	for (unsigned n = 0; n < 16u; n++) {
		struct qrtr_bridge_item *item;
		uint32_t wire_len;

		lck_mtx_lock(&qrtr_bridge_lock);
		item = qrtr_bridge_head;
		lck_mtx_unlock(&qrtr_bridge_lock);
		if (item == NULL) {
			break;
		}
		wire_len = (uint32_t)sizeof(struct qrtr_header) + ((item->hdr.size + 3u) & ~3u);
		if (!qrtr_glink_intent_ready(wire_len)) {
			break;
		}
		lck_mtx_lock(&qrtr_bridge_lock);
		item = qrtr_bridge_head;
		if (item != NULL) {
			qrtr_bridge_head = item->next;
			if (qrtr_bridge_head == NULL) {
				qrtr_bridge_tail = NULL;
			}
			if (qrtr_bridge_queued > 0) {
				qrtr_bridge_queued--;
			}
		}
		lck_mtx_unlock(&qrtr_bridge_lock);
		if (item == NULL) {
			break;
		}
		if (qrtr_out_packet_raw(item->hdr.type, item->hdr.from_node, item->hdr.from_port,
		    item->hdr.confirm, item->hdr.to_node, item->hdr.to_port, item->data, item->hdr.size) == 0) {
			qrtr_bridge_sent++;
		}
		kfree_data(item, sizeof(*item) + item->hdr.size);
	}
}

static void
qrtr_bridge_flush(void)
{
	struct qrtr_bridge_item *item;

	lck_mtx_lock(&qrtr_bridge_lock);
	while ((item = qrtr_bridge_head) != NULL) {
		qrtr_bridge_head = item->next;
		kfree_data(item, sizeof(*item) + item->hdr.size);
	}
	qrtr_bridge_tail = NULL;
	qrtr_bridge_queued = 0;
	lck_mtx_unlock(&qrtr_bridge_lock);
}

unsigned
hakios_mpss_qrtr_replay_servers(uint32_t to_node)
{
	struct {
		uint32_t service, instance, node, port;
	} snap[128];
	unsigned count = 0, sent = 0;

	lck_mtx_lock(&qrtr_lock);
	for (unsigned i = 0; i < sizeof(qrtr_servers) / sizeof(qrtr_servers[0]) && count < 128u; i++) {
		if (qrtr_servers[i].there && qrtr_servers[i].node != to_node && qrtr_servers[i].node != QRTR_US) {
			snap[count].service = qrtr_servers[i].service;
			snap[count].instance = qrtr_servers[i].instance;
			snap[count].node = qrtr_servers[i].node;
			snap[count].port = qrtr_servers[i].port;
			count++;
		}
	}
	lck_mtx_unlock(&qrtr_lock);
	for (unsigned i = 0; i < count; i++) {
		struct qrtr_control ctrl = {
			.command = QRTR_NEW_SERVER,
			.words = { snap[i].service, snap[i].instance, snap[i].node, snap[i].port },
		};
		struct hakios_qrtr_bridge_pkt bpkt = {
			.type = QRTR_NEW_SERVER,
			.from_node = QRTR_US,
			.from_port = QRTR_CONTROL,
			.confirm = 0,
			.to_node = to_node,
			.to_port = QRTR_CONTROL,
			.size = sizeof(ctrl),
		};
		if (hakios_adsp_qrtr_forward(&bpkt, &ctrl) == 0) {
			sent++;
		}
	}
	return sent;
}

unsigned
hakios_mpss_qrtr_lookup_servers(uint32_t to_node, uint32_t service, uint32_t instance)
{
	struct {
		uint32_t service, instance, node, port;
	} snap[128];
	unsigned count = 0, sent = 0;

	lck_mtx_lock(&qrtr_lock);
	for (unsigned i = 0; i < sizeof(qrtr_servers) / sizeof(qrtr_servers[0]) && count < 128u; i++) {
		if (qrtr_servers[i].there && qrtr_servers[i].node != to_node &&
		    (service == 0 || qrtr_servers[i].service == service) &&
		    (instance == 0 || qrtr_servers[i].instance == instance)) {
			snap[count].service = qrtr_servers[i].service;
			snap[count].instance = qrtr_servers[i].instance;
			snap[count].node = qrtr_servers[i].node;
			snap[count].port = qrtr_servers[i].port;
			count++;
		}
	}
	lck_mtx_unlock(&qrtr_lock);
	for (unsigned i = 0; i < count; i++) {
		struct qrtr_control ctrl = {
			.command = QRTR_NEW_SERVER,
			.words = { snap[i].service, snap[i].instance, snap[i].node, snap[i].port },
		};
		struct hakios_qrtr_bridge_pkt bpkt = {
			.type = QRTR_NEW_SERVER,
			.from_node = QRTR_US,
			.from_port = QRTR_CONTROL,
			.confirm = 0,
			.to_node = to_node,
			.to_port = QRTR_CONTROL,
			.size = sizeof(ctrl),
		};
		if (hakios_adsp_qrtr_forward(&bpkt, &ctrl) == 0) {
			sent++;
		}
	}
	return sent;
}

void
hakios_mpss_qrtr_bridge_stats(const char *tag)
{
	unsigned n_svcs = 0;
	lck_mtx_lock(&qrtr_lock);
	for (unsigned i = 0; i < sizeof(qrtr_servers) / sizeof(qrtr_servers[0]); i++) {
		if (qrtr_servers[i].there) {
			n_svcs++;
		}
	}
	lck_mtx_unlock(&qrtr_lock);
	tell("mpss: qrtr-bridge[%s]: svcs=%u enq=%u sent=%u queued=%u rx_fwd=%u ctrl_fwd=%u drop_down=%u drop_full=%u\n",
	    tag ? tag : "?", n_svcs, qrtr_bridge_enq, qrtr_bridge_sent, qrtr_bridge_queued,
	    qrtr_bridge_rx_fwd, qrtr_bridge_ctrl_fwd, qrtr_bridge_drop_down, qrtr_bridge_drop_full);
}

static bool
qrtr_matches(uint32_t service, uint32_t instance, unsigned server)
{
	return qrtr_servers[server].there && qrtr_servers[server].service == service &&
	       (instance == 0 || qrtr_servers[server].instance == instance);
}

/* Everybody who looked a service up is told that it has come, or gone. From the link's thread. */
static void
qrtr_tell(uint32_t service, uint32_t instance, uint32_t node, uint32_t port, bool arrived)
{
	for (unsigned p = 0; p < sizeof(qrtr_ports) / sizeof(qrtr_ports[0]); p++) {
		for (unsigned l = 0; l < 4; l++) {
			hakios_qrtr_server_t server = NULL;
			void *context;

			lck_mtx_lock(&qrtr_lock);
			if (qrtr_ports[p].number != 0 && qrtr_ports[p].lookups[l].asked && !qrtr_ports[p].lookups[l].fresh &&
			    qrtr_ports[p].lookups[l].service == service &&
			    (qrtr_ports[p].lookups[l].instance == 0 || qrtr_ports[p].lookups[l].instance == instance)) {
				server = qrtr_ports[p].server;
			}
			context = qrtr_ports[p].context;
			lck_mtx_unlock(&qrtr_lock);
			if (server != NULL) {
				server(context, arrived, service, instance & 0xff, instance >> 8, node, port);
			}
		}
	}
}

static void qrtr_announce(uint32_t node, unsigned server, bool end);
static void qrtr_announce_all(uint32_t node);

/* The control port's part: Linux's name service, with our one service to tell of. */
static void
qrtr_control(const struct qrtr_header *header, const struct qrtr_control *control)
{
	struct qrtr_control hello = { .command = QRTR_HELLO };
	int found = -1, error;
	uint32_t opening;

	switch (control->command) {
	case QRTR_HELLO:
		/*
		 * (answered once each time the channel is opened: two that answer every hello never end. A modem that closes
		 * "IPCRTR" and opens it again starts its router afresh on it and says hello again; until ours comes back it
		 * takes us for a node that is not there -- tells of no service, looks for ours in vain (our services are told
		 * of with the answer) -- as on the first opening. As board/adsp.c answers it.)
		 */
		qrtr_hellos++;
		lck_mtx_lock(&glink_lock);
		opening = glink.channel[CHANNEL_QRTR].openings;
		lck_mtx_unlock(&glink_lock);
		if (opening == qrtr_hello_answered) {
			break;
		}
		qrtr_hello_answered = opening;
		error = qrtr_out_packet(QRTR_HELLO, QRTR_CONTROL, header->from_node, QRTR_CONTROL, &hello, sizeof(hello));
		qrtr_announce_all(header->from_node);    /* (the name service's part: what we offer) */
		{
			unsigned replayed = hakios_adsp_qrtr_replay_servers(header->from_node);
			tell("mpss: qrtr: HELLO FROM NODE %u; ours to it: %s (bridged %u ADSP servers)\n",
			    header->from_node, error == 0 ? "SENT" : "NOT SENT", replayed);
		}
		break;
	case QRTR_NEW_SERVER:
		if (control->words[0] == 0 && control->words[2] == 0 && control->words[3] == 0) {
			break;
		}
		lck_mtx_lock(&qrtr_lock);
		for (unsigned i = 0; i < sizeof(qrtr_servers) / sizeof(qrtr_servers[0]); i++) {
			if (qrtr_servers[i].there && qrtr_servers[i].node == control->words[2] && qrtr_servers[i].port == control->words[3]) {
				found = (int)i;
				break;
			}
			if (!qrtr_servers[i].there && found < 0) {
				found = (int)i;
			}
		}
		if (found >= 0) {
			qrtr_servers[found].there = true;
			qrtr_servers[found].service = control->words[0];
			qrtr_servers[found].instance = control->words[1];
			qrtr_servers[found].node = control->words[2];
			qrtr_servers[found].port = control->words[3];
		} else {
			printf("mpss: qrtr: WARNING: server table full (%u): dropped service %u (%#x) node %u port %u\n",
			    (unsigned)(sizeof(qrtr_servers) / sizeof(qrtr_servers[0])), control->words[0], control->words[0],
			    control->words[2], control->words[3]);
		}
		lck_mtx_unlock(&qrtr_lock);
		printf("mpss: qrtr: a service: %u (%#x), version %u, instance %u, at node %u port %u\n", control->words[0],
		    control->words[0], control->words[1] & 0xff, control->words[1] >> 8, control->words[2], control->words[3]);
		qrtr_tell(control->words[0], control->words[1], control->words[2], control->words[3], true);
		if (control->words[2] == header->from_node) {
			struct hakios_qrtr_bridge_pkt bpkt = {
				.type = QRTR_NEW_SERVER,
				.from_node = QRTR_US,
				.from_port = QRTR_CONTROL,
				.confirm = 0,
				.to_node = HAKIOS_QRTR_NODE_ADSP,
				.to_port = QRTR_CONTROL,
				.size = sizeof(*control),
			};
			if (hakios_adsp_qrtr_forward(&bpkt, control) == 0) {
				qrtr_bridge_ctrl_fwd++;
			}
		}
		break;
	case QRTR_DEL_SERVER:
	case QRTR_BYE:
		for (unsigned i = 0; i < sizeof(qrtr_servers) / sizeof(qrtr_servers[0]); i++) {
			bool gone;
			uint32_t svc = 0, inst = 0, nd = 0, pt = 0;

			lck_mtx_lock(&qrtr_lock);
			gone = qrtr_servers[i].there && (control->command == QRTR_BYE ? qrtr_servers[i].node == header->from_node :
			    qrtr_servers[i].node == control->words[2] && qrtr_servers[i].port == control->words[3]);
			if (gone) {
				svc = qrtr_servers[i].service;
				inst = qrtr_servers[i].instance;
				nd = qrtr_servers[i].node;
				pt = qrtr_servers[i].port;
				qrtr_servers[i].there = false;
			}
			lck_mtx_unlock(&qrtr_lock);
			if (gone) {
				printf("mpss: qrtr: service %u at node %u port %u has gone\n", svc, nd, pt);
				qrtr_tell(svc, inst, nd, pt, false);
				if (nd == header->from_node) {
					struct qrtr_control del = { .command = QRTR_DEL_SERVER, .words = { svc, inst, nd, pt } };
					struct hakios_qrtr_bridge_pkt bpkt = {
						.type = QRTR_DEL_SERVER,
						.from_node = QRTR_US,
						.from_port = QRTR_CONTROL,
						.confirm = 0,
						.to_node = HAKIOS_QRTR_NODE_ADSP,
						.to_port = QRTR_CONTROL,
						.size = sizeof(del),
					};
					(void)hakios_adsp_qrtr_forward(&bpkt, &del);
				}
			}
		}
		break;
	case QRTR_DEL_CLIENT:
		if (control->words[0] == header->from_node) {
			struct hakios_qrtr_bridge_pkt bpkt = {
				.type = QRTR_DEL_CLIENT,
				.from_node = QRTR_US,
				.from_port = QRTR_CONTROL,
				.confirm = 0,
				.to_node = HAKIOS_QRTR_NODE_ADSP,
				.to_port = QRTR_CONTROL,
				.size = sizeof(*control),
			};
			(void)hakios_adsp_qrtr_forward(&bpkt, control);
		}
		break;
	case QRTR_NEW_LOOKUP: {
		/* the modem looks for a service: ours + bridged ADSP servers that match, then the empty terminator */
		unsigned matches = 0, bridged = 0;

		for (unsigned i = 0; i < sizeof(our_servers) / sizeof(our_servers[0]); i++) {
			if (our_servers[i].port != 0 && (control->words[0] == 0 || our_servers[i].service == control->words[0]) &&
			    (control->words[1] == 0 || our_servers[i].instance == control->words[1])) {
				qrtr_announce(header->from_node, i, false);
				matches++;
			}
		}
		bridged = hakios_adsp_qrtr_lookup_servers(header->from_node, control->words[0], control->words[1]);
		if (bridged > 0) {
			struct qrtr_control end = { .command = QRTR_NEW_SERVER };
			struct hakios_qrtr_bridge_pkt epkt = {
				.type = QRTR_NEW_SERVER,
				.from_node = QRTR_US,
				.from_port = QRTR_CONTROL,
				.confirm = 0,
				.to_node = header->from_node,
				.to_port = QRTR_CONTROL,
				.size = sizeof(end),
			};
			if (hakios_mpss_qrtr_forward(&epkt, &end) != 0) {
				qrtr_announce(header->from_node, 0, true);
			}
		} else {
			qrtr_announce(header->from_node, 0, true);
		}
		if (qrtr_lookups++ < 32) {
			tell("mpss: qrtr: the modem looks for service %u (%#x), instance %u: %u of ours + %u bridged\n", control->words[0],
			    control->words[0], control->words[1], matches, bridged);
		}
		break;
	}
	default:
		break;                                  /* (a client's going, and what else there is: nothing here wants it) */
	}
}

/* A message from the channel: one datagram. From the link's thread. */
static void
qrtr_input(const uint8_t *data, uint32_t length)
{
	struct qrtr_header header;
	hakios_qrtr_receive_t receive = NULL;
	void *context = NULL;
	uint32_t at;

	if (length >= sizeof(header) && data[0] == 1) {
		memcpy(&header, data, sizeof(header));
		at = sizeof(header);
	} else if (length >= 16 && data[0] == 3) {
		/* version 2: version, type, flags, a length of options; the size; then four numbers of 16 bits */
		bzero(&header, sizeof(header));
		header.type = data[1];
		header.confirm = data[2] & 1;
		memcpy(&header.size, data + 4, 4);
		header.from_node = (uint32_t)(data[8] | data[9] << 8);
		header.from_port = (uint32_t)(data[10] | data[11] << 8);
		header.to_node = (uint32_t)(data[12] | data[13] << 8);
		header.to_port = (uint32_t)(data[14] | data[15] << 8);
		header.from_port = header.from_port == 0xfffe ? QRTR_CONTROL : header.from_port;
		header.to_port = header.to_port == 0xfffe ? QRTR_CONTROL : header.to_port;
		at = 16 + data[3];
	} else {
		printf("mpss: qrtr: %u bytes that are no datagram (they begin %#x)\n", length, length ? data[0] : 0);
		return;
	}
	/* (in 64 bits: a size of the modem's that wraps a 32-bit sum is not a datagram inside the message) */
	if (header.size == 0 || (uint64_t)at + header.size > length) {
		printf("mpss: qrtr: a datagram of %u bytes in a message of %u: dropped\n", header.size, length);
		return;
	}
	qrtr_in++;
	if (qrtr_peer == 0) {
		qrtr_peer = header.from_node;
	}
	/* Cross-DSP forwarding (MPSS node 0 -> ADSP node 5): preserve from_node and confirm flag end-to-end! */
	if ((header.type == QRTR_DATA || header.type == QRTR_RESUME_TX) && header.to_node != QRTR_US) {
		if (header.to_node == HAKIOS_QRTR_NODE_ADSP) {
			struct hakios_qrtr_bridge_pkt bpkt = {
				.type = header.type,
				.from_node = header.from_node,
				.from_port = header.from_port,
				.confirm = header.confirm,
				.to_node = header.to_node,
				.to_port = header.to_port,
				.size = header.size,
			};
			int ferr = hakios_adsp_qrtr_forward(&bpkt, data + at);
			if (ferr == 0) {
				qrtr_bridge_rx_fwd++;
			}
			if (qrtr_bridge_data_log++ < 32u) {
				const uint8_t *p = data + at;
				tell("mpss: qrtr-bridge: %s %u:%u -> %u:%u len=%u cf=%u err=%d [%02x %02x %02x %02x %02x %02x %02x %02x]\n",
				    header.type == QRTR_DATA ? "DATA" : "RESUME_TX",
				    header.from_node, header.from_port, header.to_node, header.to_port,
				    header.size, header.confirm, ferr,
				    header.size > 0 ? p[0] : 0, header.size > 1 ? p[1] : 0,
				    header.size > 2 ? p[2] : 0, header.size > 3 ? p[3] : 0,
				    header.size > 4 ? p[4] : 0, header.size > 5 ? p[5] : 0,
				    header.size > 6 ? p[6] : 0, header.size > 7 ? p[7] : 0);
			}
		}
		return;
	}
	if (header.type == QRTR_RESUME_TX) {
		return;                                 /* (we never ask for one: GLINK's intents hold us back already) */
	}
	if (header.confirm) {
		/* the sender counts what it has sent to this port, and waits for this before it sends many more */
		struct qrtr_control resume = { .command = QRTR_RESUME_TX, .words = { header.to_node, header.to_port } };

		qrtr_out_packet(QRTR_RESUME_TX, header.to_port, header.from_node, header.from_port, &resume, sizeof(resume));
	}
	if (header.to_port == QRTR_CONTROL || header.type == QRTR_HELLO || header.type == QRTR_BYE ||
	    header.type == QRTR_NEW_SERVER || header.type == QRTR_DEL_SERVER || header.type == QRTR_DEL_CLIENT ||
	    header.type == QRTR_NEW_LOOKUP) {
		struct qrtr_control control = { 0 };

		memcpy(&control, data + at, header.size < sizeof(control) ? header.size : sizeof(control));
		qrtr_control(&header, &control);
		return;
	}
	lck_mtx_lock(&qrtr_lock);
	for (unsigned p = 0; p < sizeof(qrtr_ports) / sizeof(qrtr_ports[0]); p++) {
		if (qrtr_ports[p].number == header.to_port && header.type == QRTR_DATA) {
			receive = qrtr_ports[p].receive;
			context = qrtr_ports[p].context;
		}
	}
	lck_mtx_unlock(&qrtr_lock);
	if (receive != NULL) {
		receive(context, header.from_node, header.from_port, data + at, header.size);
	} else if (qrtr_in <= 64) {
		printf("mpss: qrtr: a datagram of %u bytes from node %u port %u to our port %u: nobody here listens there\n", header.size,
		    header.from_node, header.from_port, header.to_port);
	}
}

/* Lookups made since the last look are told of the services that were there before them. From the link's thread. */
static void
qrtr_fresh(void)
{
	for (unsigned p = 0; p < sizeof(qrtr_ports) / sizeof(qrtr_ports[0]); p++) {
		for (unsigned l = 0; l < 4; l++) {
			hakios_qrtr_server_t server;
			uint32_t service, instance;
			void *context;

			lck_mtx_lock(&qrtr_lock);
			if (qrtr_ports[p].number == 0 || !qrtr_ports[p].lookups[l].fresh) {
				lck_mtx_unlock(&qrtr_lock);
				continue;
			}
			qrtr_ports[p].lookups[l].fresh = false;
			server = qrtr_ports[p].server;
			service = qrtr_ports[p].lookups[l].service;
			instance = qrtr_ports[p].lookups[l].instance;
			context = qrtr_ports[p].context;
			lck_mtx_unlock(&qrtr_lock);
			for (unsigned i = 0; i < sizeof(qrtr_servers) / sizeof(qrtr_servers[0]) && server != NULL; i++) {
				if (qrtr_matches(service, instance, i)) {
					server(context, true, qrtr_servers[i].service, qrtr_servers[i].instance & 0xff,
					    qrtr_servers[i].instance >> 8, qrtr_servers[i].node, qrtr_servers[i].port);
				}
			}
		}
	}
}

static struct hakios_qrtr_port *
qrtr_open(hakios_qrtr_receive_t receive, hakios_qrtr_server_t server, void *context)
{
	struct hakios_qrtr_port *port = NULL;

	lck_mtx_lock(&qrtr_lock);
	for (unsigned p = 0; p < sizeof(qrtr_ports) / sizeof(qrtr_ports[0]) && port == NULL; p++) {
		if (qrtr_ports[p].number == 0) {
			port = &qrtr_ports[p];
			bzero(port, sizeof(*port));
			port->number = qrtr_next_port++;
			port->receive = receive;
			port->server = server;
			port->context = context;
		}
	}
	lck_mtx_unlock(&qrtr_lock);
	if (port == NULL) {
		tell("mpss: qrtr: ERROR: all %u QRTR ports are in use (cannot open new client/server port)\n",
		    (unsigned)(sizeof(qrtr_ports) / sizeof(qrtr_ports[0])));
	}
	return port;
}

static int
qrtr_send(struct hakios_qrtr_port *port, uint32_t node, uint32_t to, const void *data, size_t length)
{
	if (port == NULL || port->number == 0 || length > HAKIOS_QRTR_MAX) {
		return EINVAL;
	}
	return qrtr_out_packet(QRTR_DATA, port->number, node, to, data, (uint32_t)length);
}

static int
qrtr_lookup(struct hakios_qrtr_port *port, uint32_t service, uint32_t version, uint32_t instance)
{
	int error = ENOSPC;

	lck_mtx_lock(&qrtr_lock);
	for (unsigned l = 0; l < 4 && error != 0 && port != NULL && port->number != 0; l++) {
		if (!port->lookups[l].asked) {
			port->lookups[l].service = service;
			port->lookups[l].instance = instance != 0 ? (version & 0xff) | instance << 8 : 0;
			port->lookups[l].asked = true;
			port->lookups[l].fresh = true;
			error = 0;
		}
	}
	lck_mtx_unlock(&qrtr_lock);
	return error;
}

static void
qrtr_close(struct hakios_qrtr_port *port)
{
	struct qrtr_control gone = { .command = QRTR_DEL_CLIENT, .words = { QRTR_US, port ? port->number : 0 } };
	bool outside = current_thread() != link_thread_is;

	if (port == NULL || port->number == 0) {
		return;
	}
	if (outside) {
		lck_mtx_lock(&qrtr_calling);            /* (a callback of the port's that is running ends first) */
	}
	lck_mtx_lock(&qrtr_lock);
	port->number = 0;
	lck_mtx_unlock(&qrtr_lock);
	if (outside) {
		lck_mtx_unlock(&qrtr_calling);
	}
	if (qrtr_peer != 0 && glink.channel[CHANNEL_QRTR].open) {
		qrtr_out_packet(QRTR_DEL_CLIENT, gone.words[1], qrtr_peer, QRTR_CONTROL, &gone, sizeof(gone));
	}
}

static const struct hakios_qrtr_ops qrtr_ops = { .open = qrtr_open, .send = qrtr_send, .lookup = qrtr_lookup, .close = qrtr_close };

/* The modem's QRTR for the rest of the kernel: NULL until the link is up (sys/board/qrtr.h). */
const struct hakios_qrtr_ops *
hakios_mpss_qrtr(void)
{
	return glink.channel[CHANNEL_QRTR].open ? &qrtr_ops : NULL;
}

/* ---- the link's thread ----------------------------------------------------------------------------- */

static volatile bool link_wanted, link_runs;

/* Everything the modem says once it runs: its SMP2P item, its queue, and from that the datagrams, handed on from here. */
static void
link_thread(__unused void *parameter, __unused wait_result_t result)
{
	struct smp2p words, last;
	struct glink_packet *packet;
	bool gave_up = false;
	uint32_t quiet = 0;

	bzero(&last, sizeof(last));
	dsp_words(&last);
	while (link_wanted) {
		bool active = false;

		sleep_us(quiet < 20 ? 1000 : quiet < 40 ? 2000 : quiet < 80 ? 4000 : 8000);
		doorbells();
		if (wdog_barks != wdog_seen_link) {
			wdog_seen_link = wdog_barks;
			printf("mpss: link: MODEM WATCHDOG BARKED (%u)\n", wdog_seen_link);
			if (wdog_seen_link == 1) {
				show_crash_reason();
			}
		}
		if (dsp_words(&words) && memcmp(&words, &last, sizeof(words)) != 0) {
			uint32_t old_state = dsp_state(&last), new_state = dsp_state(&words);
			active = true;

			last = words;
			dsp_listen(&words);
			if (new_state != old_state) {
				printf("mpss: link: slave-kernel %#x -> %#x\n", old_state, new_state);
			}
			if ((new_state & DSP_FATAL) && !gave_up) {
				gave_up = true;
				printf("mpss: link: THE MODEM SAYS IT HAS GIVEN UP (\"slave-kernel\" = %#x)\n", new_state);
				show_crash_reason();
				modem_mark_dead();
				hakios_ipa_modem_crashed();
			}
		}
		for (;;) {
			struct glink_channel *channel = &glink.channel[CHANNEL_QRTR];

			lck_mtx_lock(&glink_lock);
			glink_pump();
			packet = channel->first;
			if (packet != NULL) {
				channel->first = packet->next;
				channel->last = channel->first == NULL ? NULL : channel->last;
			}
			lck_mtx_unlock(&glink_lock);
			if (packet == NULL) {
				break;
			}
			active = true;
			lck_mtx_lock(&qrtr_calling);
			qrtr_input(packet->data, packet->length);
			lck_mtx_unlock(&qrtr_calling);
			kfree_data(packet, sizeof(*packet) + packet->length);
		}
		lck_mtx_lock(&qrtr_calling);
		qrtr_fresh();
		lck_mtx_unlock(&qrtr_calling);
		qrtr_bridge_drain();
		quiet = active ? 0 : (quiet < 80 ? quiet + 1 : 80);
	}
	link_runs = false;
	thread_terminate(current_thread());
}

/* The link given up, before the modem is stopped: Linux too takes GLINK down first and tells the modem nothing of it. */
static void
link_stop(void)
{
	struct glink_packet *packet;

	if (link_runs) {
		link_wanted = false;
		/*
		 * (longer than glink_send() waits for an intent: a callback that is sending when the link is taken down
		 * returns before the link's memory and the modem's buffer go. At the run's end nothing waits for an
		 * intent, and the thread ends within a few milliseconds)
		 */
		for (unsigned ms = 0; ms < 6000 && link_runs; ms++) {
			sleep_ms(1);
		}
		printf("mpss: link: %s; GLINK said %u and heard %u messages, QRTR sent %u and received %u datagrams; its doorbells heard: "
		    "GLINK %u, SMP2P %u; rmtfs: %u requests, %u reads (%u sectors), %u writes (%u sectors), %u refused\n", link_runs ?
		    "THE THREAD DOES NOT END" : "down", glink.said, glink.heard, qrtr_out, qrtr_in, doorbell.glink, doorbell.smp2p,
		    rmtfs_requests, rmtfs_reads, rmtfs_sectors_read, rmtfs_writes, rmtfs_sectors_written, rmtfs_refused);
		printf("mpss: link: tftp: %u requests, %u served whole, %u refused; the registry: %u questions\n", tftp_requests, tftp_served,
		    tftp_refused, servreg_requests);
	}
	qrtr_bridge_flush();
	lck_mtx_lock(&glink_lock);
	glink.up = false;
	for (unsigned c = 0; c < CHANNELS; c++) {
		struct glink_channel *channel = &glink.channel[c];

		channel->open = false;
		while ((packet = channel->first) != NULL) {
			channel->first = packet->next;
			kfree_data(packet, sizeof(*packet) + packet->length);
		}
		channel->last = NULL;
	}
	lck_mtx_unlock(&glink_lock);
	lck_mtx_lock(&qrtr_lock);
	bzero(qrtr_servers, sizeof(qrtr_servers));
	qrtr_peer = 0;
	lck_mtx_unlock(&qrtr_lock);
}

/* ---- the modem's file systems: RMTFS, a service of ours on QRTR ----------------------------------- */

/*
 * The modem keeps its own files -- its settings, its calibration, what it has learnt of the
 * networks -- on four partitions of the phone's storage, which it cannot reach itself: the
 * application processor reads and writes them for it, through QMI service 14, "RMTFS" (Linux:
 * github.com/linux-msm/rmtfs, which this follows). Until that service is there the modem offers
 * nothing beyond SSCTL and its service registry (service 43 and 66: what the first run saw), and
 * waits. The modem opens a file by path (/boot/modem_fs1 and so on), asks for a buffer (2.5 MB
 * of memory both can reach: dt qcom,rmtfs_sharedmem@0; TrustZone is asked to let the modem into
 * it, as Linux's rmtfs_mem and Android's sharedmem do, and out again when it is shut down), and
 * then reads and writes sectors of 512 bytes through that buffer.
 *
 * Here the four partitions are read whole into memory of ours when the steps begin (the phone's
 * storage through the loader, board/ufs.c: ufs=2, which the ordinary run has), the modem is
 * served out of that, and what it writes goes into that memory and no further: the storage is
 * not written. The modem is content with that for a run; what it would have saved is lost when
 * the run ends, as the next run reads the partitions afresh.
 *
 * QRTR's name service is the application processor's job as well (Linux: net/qrtr/ns.c): the
 * modem is told of our service when it says hello and when it looks for one, with an empty
 * "new server" to end an answer to a lookup, as Linux ends it.
 */
#define RMTFS_SERVICE           14
#define RMTFS_VERSION           1
#define RMTFS_INSTANCE          0
#define RMTFS_SECTOR            512
#define RMTFS_BUFFER_SIZE       0x280000u       /* dt: reg of qcom,rmtfs_sharedmem@0 */
#define RMTFS_OPEN              1
#define RMTFS_CLOSE             2
#define RMTFS_RW_IOVEC          3
#define RMTFS_ALLOC_BUFF        4
#define RMTFS_GET_DEV_ERROR     5
#define QMI_REQUEST             0
#define QMI_RESPONSE            2
#define QMI_RESULT_FAILURE      1
#define QMI_ERR_INTERNAL        1
#define QMI_ERR_MALFORMED       2
#define SCM_MP_ASSIGN           SCM_CALL(0xc, 0x16)
#define SCM_ASSIGN_ARGUMENTS    0x1117          /* seven: a buffer, a value, a buffer, a value, a buffer, two values */
#define VMID_HLOS               3
#define VMID_MSS_MSA            15
#define VMID_NAV                0x2b            /* the modem's navigation side; dt: qcom,vm-nav-path of qcom,rmtfs_sharedmem@0 */
#define VM_PERM_RW              6

static struct {
	const char *path, *partition;
	uint8_t *data;
	uint64_t size;
	bool open;
} rmtfs_files[4] = {
	{ "/boot/modem_fs1", "modemst1" }, { "/boot/modem_fs2", "modemst2" }, { "/boot/modem_fsc", "fsc" },
	{ "/boot/modem_fsg", "fsg" },
};
static struct hakios_qrtr_port *rmtfs_port;
static vm_offset_t rmtfs_buffer;                /* the buffer, as this kernel sees it; 0: none yet */
static volatile uint8_t *rmtfs_window;          /* ... and the uncached one it is used through */
static uint64_t rmtfs_buffer_pa;
static bool rmtfs_shared;                       /* the modem has been let into it */

static unsigned
rmtfs_load(void)
{
	unsigned loaded = 0;

	for (unsigned f = 0; f < 4; f++) {
		uint64_t size = 0;
		int error = hakios_ufs_read_partition(rmtfs_files[f].partition, 0, NULL, 0, &size);

		if (error != 0 || size == 0 || size > (64u << 20)) {
			printf("mpss: %u: the partition %s: %s (%d)\n", step, rmtfs_files[f].partition, error == ENXIO ?
			    "no storage to read it from (the loader was not asked for ufs=2)" : "not read", error);
			continue;
		}
		if (rmtfs_files[f].data == NULL || rmtfs_files[f].size != size) {
			if (rmtfs_files[f].data != NULL) {
				kfree_data(rmtfs_files[f].data, rmtfs_files[f].size);
			}
			rmtfs_files[f].data = kalloc_data(size, Z_WAITOK | Z_ZERO);
			rmtfs_files[f].size = rmtfs_files[f].data == NULL ? 0 : size;
		}
		if (rmtfs_files[f].data == NULL) {
			printf("mpss: %u: no memory for %s (%llu bytes)\n", step, rmtfs_files[f].partition, size);
			continue;
		}
		error = hakios_ufs_read_partition(rmtfs_files[f].partition, 0, rmtfs_files[f].data, size, NULL);
		if (error != 0) {
			printf("mpss: %u: the partition %s: read error %d\n", step, rmtfs_files[f].partition, error);
			continue;
		}
		printf("mpss: %u: the partition %s (%s): %llu bytes read into memory of ours\n", step, rmtfs_files[f].partition,
		    rmtfs_files[f].path, size);
		loaded++;
	}
	return loaded;
}

/*
 * The buffer, once. The modem's requests carry addresses of 32 bits, so it has to be below 4 GB,
 * and the kernel's free memory there is not to be had in one piece of 2.5 MB; so it is the first
 * 2.5 MB of the memory reserved for the compute DSP (dt: reserved-memory cdsp@9c700000, 30 MB,
 * no-map: nothing of ours uses it, and the CDSP is never started here), through an uncached
 * window, as the modem reads it.
 */
#define RMTFS_BUFFER_PA_DEFAULT 0x9c700000ull   /* dt: a window into reserved-memory cdsp@... (the CDSP is not started here) */

static bool
rmtfs_buffer_make(void)
{
	if (rmtfs_window != NULL) {
		return true;
	}
	/*
	 * On SM7435 0x9c700000 is plain System RAM (/proc/iomem 9a200000-9f4fffff, which Android's own RMTFS buffer lives in, a
	 * CMA allocation below 4 GB), and what the UEFI's map calls "PIL Reserved" so that the UEFI does not use it either. The
	 * unused CDSP region (cdsp_region@89400000, no-map, the buffer's place before r62) is what the iOS 16.5 port's notes found
	 * TrustZone refusing to start the modem with after the hand-over (-3145799): modem_buffer=0x89400000 puts it back.
	 */
	rmtfs_buffer_pa = RMTFS_BUFFER_PA_DEFAULT;
	PE_parse_boot_argn("modem_buffer", &rmtfs_buffer_pa, sizeof(rmtfs_buffer_pa));      /* (another region, to try) */
	rmtfs_window = (volatile uint8_t *)ml_io_map_unmappable((vm_offset_t)rmtfs_buffer_pa, RMTFS_BUFFER_SIZE, VM_WIMG_WCOMB);
	if (rmtfs_window == NULL) {
		printf("mpss: %u: the modem's buffer at %#llx cannot be mapped\n", step, rmtfs_buffer_pa);
		return false;
	}
	rmtfs_buffer = (vm_offset_t)rmtfs_window;
	for (uint32_t i = 0; i < RMTFS_BUFFER_SIZE; i += 8) {
		*(volatile uint64_t *)(rmtfs_window + i) = 0;
	}
	settle();
	printf("mpss: %u: the modem's buffer: %u bytes at %#llx (plain memory, nobody else's here)\n", step, RMTFS_BUFFER_SIZE,
	    rmtfs_buffer_pa);
	return true;
}

/*
 * TrustZone asked to let the modem into the buffer (Linux's qcom_scm_assign_mem(): the memory, who
 * has it now, who is to have it and how), or, with `in` false, out of it again.
 */
static bool
rmtfs_share(bool in)
{
	struct {
		uint64_t address, size;                 /* +0: the memory */
		uint64_t pad0[6];
		uint32_t sources[3];                    /* +64: who has it */
		uint32_t pad1[13];
		struct {                                /* +128: who is to have it */
			uint32_t vmid, permission;
			uint64_t context;
			uint32_t context_size, unused;
		} destinations[3];
		uint8_t pad2[40];
		uint64_t more[7];                       /* +240: the arguments beyond the registers */
	} *page;
	vm_offset_t memory = 0;
	uint64_t answer = ~0ull, pa;
	unsigned sources, destinations;
	int32_t result;

	static bool rmtfs_shared_nav;

	if (rmtfs_buffer == 0 || rmtfs_shared == in) {
		return rmtfs_buffer != 0;
	}
	if (kmem_alloc(kernel_map, &memory, PAGE_SIZE, KMA_KOBJECT | KMA_ZERO | KMA_DATA, VM_KERN_MEMORY_IOKIT) != KERN_SUCCESS) {
		return false;
	}
	page = (void *)memory;
	page->address = rmtfs_buffer_pa;
	page->size = RMTFS_BUFFER_SIZE;
	if (in) {
		page->sources[0] = VMID_HLOS;
		sources = 1;
		page->destinations[0].vmid = VMID_HLOS;
		page->destinations[0].permission = VM_PERM_RW;
		page->destinations[1].vmid = VMID_MSS_MSA;
		page->destinations[1].permission = VM_PERM_RW;
		page->destinations[2].vmid = VMID_NAV;
		page->destinations[2].permission = VM_PERM_RW;
		destinations = rmtfs_dest_count();
	} else {
		page->sources[0] = VMID_HLOS;
		page->sources[1] = VMID_MSS_MSA;
		page->sources[2] = VMID_NAV;
		sources = rmtfs_shared_nav ? 3 : 2;
		page->destinations[0].vmid = VMID_HLOS;
		page->destinations[0].permission = VM_PERM_RW;
		destinations = 1;
	}
	pa = kvtophys(memory);
	page->more[0] = sources * 4;                                    /* argument 3: the size of the sources */
	page->more[1] = pa + 128;                                       /* 4: the destinations */
	page->more[2] = destinations * sizeof(page->destinations[0]);   /* 5: their size */
	page->more[3] = 0;                                              /* 6: spare */
	hakios_cache_flush(memory, memory + PAGE_SIZE);
	settle();
	announce(in ? "ask TrustZone to let the modem into our buffer for its files (the memory assigned to HLOS and MSS, both "
	    "read and write)" : "ask TrustZone to take the buffer back from the modem (assigned to HLOS alone)");
	result = scm(in ? "to share the buffer with the modem" : "to take the buffer back", SCM_MP_ASSIGN, SCM_ASSIGN_ARGUMENTS, pa, 16,
	    pa + 64, pa + 240, &answer);
	if (in && (result != 0 || answer != 0) && destinations == 3) {
		printf("mpss: %u: sharing buffer with NAV VMID failed (%d, %#llx), retrying with HLOS + MSS_MSA only\n",
		    step, result, answer);
		destinations = 2;
		page->more[2] = destinations * sizeof(page->destinations[0]);
		hakios_cache_flush(memory, memory + PAGE_SIZE);
		settle();
		answer = ~0ull;
		result = scm("to share the buffer with the modem (without NAV)", SCM_MP_ASSIGN, SCM_ASSIGN_ARGUMENTS, pa, 16,
		    pa + 64, pa + 240, &answer);
	}
	kmem_free(kernel_map, memory, PAGE_SIZE);
	if (result != 0 || answer != 0) {
		printf("mpss: %u: TRUSTZONE DOES NOT %s: the call returns %d, its answer is %#llx\n", step, in ? "SHARE THE BUFFER" :
		    "TAKE THE BUFFER BACK", result, answer);
		return false;
	}
	if (in) {
		rmtfs_shared_nav = (destinations == 3);
		last_rmtfs_dests = destinations;
	} else {
		rmtfs_shared_nav = false;
		last_rmtfs_dests = 0;
	}
	rmtfs_shared = in;
	printf("mpss: %u: %s\n", step, in ? "THE MODEM MAY USE THE BUFFER" : "the buffer is ours alone again");
	if (in && option("modem_share_test")) {
		/* (an experiment: is the buffer still ours to write, now that it is shared? said aloud before and after) */
		tell("mpss: %u: about to write a word into the shared buffer at %#llx, and read it back\n", step, rmtfs_buffer_pa + 0x200);
		*(volatile uint32_t *)(rmtfs_window + 0x200) = 0x52545346;
		settle();
		tell("mpss: %u: the shared buffer takes our write: it reads %#x\n", step, *(volatile uint32_t *)(rmtfs_window + 0x200));
	}
	return true;
}

/* A TLV of a QMI message: its value and length, or NULL. */
static const uint8_t *
qmi_tlv(const uint8_t *m, size_t length, uint8_t type, uint16_t *size)
{
	for (size_t at = 7; at + 3 <= length;) {
		uint16_t n = (uint16_t)(m[at + 1] | m[at + 2] << 8);

		if (at + 3 + n > length) {
			return NULL;
		}
		if (m[at] == type) {
			*size = n;
			return m + at + 3;
		}
		at += 3 + n;
	}
	return NULL;
}

static uint32_t
le32(const uint8_t *p)
{
	return (uint32_t)(p[0] | p[1] << 8 | p[2] << 16 | p[3] << 24);
}

/* The modem's request for its files: answered, the one TLV the answer carries besides the result made here. From the link's thread. */
static void
rmtfs_receive(__unused void *context, uint32_t node, uint32_t port, const void *data, size_t length)
{
	const uint8_t *m = data, *value;
	uint8_t answer[64], *tlv;
	uint16_t message, size = 0, result = 0, error = 0, extra = 0;
	unsigned file = 4;

	if (length < 7 || m[0] != QMI_REQUEST) {
		return;
	}
	message = (uint16_t)(m[3] | m[4] << 8);
	rmtfs_requests++;
	bzero(answer, sizeof(answer));
	answer[0] = QMI_RESPONSE;
	answer[1] = m[1];
	answer[2] = m[2];
	answer[3] = m[3];
	answer[4] = m[4];
	tlv = answer + 7 + 7;                   /* (the result TLV, 7 bytes, comes first) */
	switch (message) {
	case RMTFS_OPEN:
		/* (the path: the TLV's value is the string itself, with no length in front -- the modem sends it so) */
		value = qmi_tlv(m, length, 1, &size);
		for (unsigned f = 0; value != NULL && f < 4; f++) {
			if (size == strlen(rmtfs_files[f].path) && memcmp(value, rmtfs_files[f].path, size) == 0) {
				file = f;
			}
		}
		if (file == 4 || rmtfs_files[file].data == NULL) {
			char path[65];

			printf("mpss: rmtfs: the modem opens \"%s\": NOT HERE\n", printable(path, sizeof(path), value != NULL ? (const void *)value : "",
			    value != NULL ? size : 0));
			result = QMI_RESULT_FAILURE;
			error = QMI_ERR_INTERNAL;
			rmtfs_refused++;
			break;
		}
		rmtfs_files[file].open = true;
		printf("mpss: rmtfs: the modem opens %s (%s, %llu bytes): caller %u\n", rmtfs_files[file].path, rmtfs_files[file].partition,
		    rmtfs_files[file].size, file + 1);
		tlv[0] = 0x10;                  /* the caller's id: the file's number plus one */
		tlv[1] = 4;
		tlv[2] = 0;
		tlv[3] = (uint8_t)(file + 1);
		extra = 7;
		break;
	case RMTFS_CLOSE:
		value = qmi_tlv(m, length, 1, &size);
		file = value != NULL && size == 4 && le32(value) >= 1 && le32(value) <= 4 ? le32(value) - 1 : 4;
		if (file < 4) {
			rmtfs_files[file].open = false;
			printf("mpss: rmtfs: the modem closes %s\n", rmtfs_files[file].path);
		}
		break;
	case RMTFS_ALLOC_BUFF:
		value = qmi_tlv(m, length, 2, &size);
		if (value == NULL || size != 4 || le32(value) > RMTFS_BUFFER_SIZE || rmtfs_buffer == 0 || !rmtfs_shared) {
			printf("mpss: rmtfs: the modem asks for a buffer of %u bytes: NOT GIVEN (ours is %u, %s)\n", value != NULL && size == 4 ?
			    le32(value) : 0, RMTFS_BUFFER_SIZE, rmtfs_shared ? "shared" : "NOT SHARED");
			result = QMI_RESULT_FAILURE;
			error = QMI_ERR_INTERNAL;
			rmtfs_refused++;
			break;
		}
		tell("mpss: rmtfs: the modem asks for a buffer of %u bytes: given ours at %#llx\n", le32(value), rmtfs_buffer_pa);
		tlv[0] = 0x10;
		tlv[1] = 8;
		tlv[2] = 0;
		for (unsigned b = 0; b < 8; b++) {
			tlv[3 + b] = (uint8_t)(rmtfs_buffer_pa >> (8 * b));
		}
		extra = 11;
		break;
	case RMTFS_RW_IOVEC: {
		const uint8_t *direction = qmi_tlv(m, length, 2, &size), *entries;
		uint16_t direction_size = size, entries_size = 0;
		bool write;
		unsigned count;

		value = qmi_tlv(m, length, 1, &size);
		entries = qmi_tlv(m, length, 3, &entries_size);
		file = value != NULL && size == 4 && le32(value) >= 1 && le32(value) <= 4 ? le32(value) - 1 : 4;
		if (file == 4 || !rmtfs_files[file].open || direction == NULL || direction_size != 1 || entries == NULL || entries_size < 1 ||
		    entries_size != 1 + 12 * entries[0] || rmtfs_window == NULL) {
			result = QMI_RESULT_FAILURE;
			error = QMI_ERR_MALFORMED;
			rmtfs_refused++;
			break;
		}
		write = direction[0] != 0;
		count = entries[0];
		{
			/* (an experiment: the first request waited on, said aloud before and after, for the log to catch what follows) */
			static bool first = true;
			uint32_t delay = 0;

			/* (what is said of it is its first piece's: a request of no pieces has none, and its bytes are past the TLV) */
			if (first && count != 0 && PE_parse_boot_argn("modem_rmtfs_delay", &delay, sizeof(delay)) && delay != 0) {
				tell("mpss: rmtfs: the modem's first request (%s %u pieces of %s, from sector %u, %u sectors, to %#x): waiting %u s "
				    "before it is served\n", write ? "write" : "read", count, rmtfs_files[file].partition, le32(entries + 1),
				    le32(entries + 9), le32(entries + 5), delay);
				for (uint32_t ms = 0; ms < delay * 1000; ms++) {
					sleep_ms(1);
				}
				tell("mpss: rmtfs: serving it now\n");
			}
			first = false;
		}
		if (option("modem_rmtfs_rw_off")) {
			/* (an experiment: the modem is told no, and the buffer is not touched from here) */
			printf("mpss: rmtfs: the modem %s %u pieces of %s: REFUSED (modem_rmtfs_rw_off)\n", write ? "writes" : "reads", count,
			    rmtfs_files[file].partition);
			result = QMI_RESULT_FAILURE;
			error = QMI_ERR_INTERNAL;
			rmtfs_refused++;
			break;
		}
		for (unsigned e = 0; e < count && result == 0; e++) {
			uint64_t sector = le32(entries + 1 + 12 * e), physical = le32(entries + 5 + 12 * e), sectors = le32(entries + 9 + 12 * e);
			uint64_t bytes = sectors * RMTFS_SECTOR;

			if (physical < rmtfs_buffer_pa || physical - rmtfs_buffer_pa + bytes > RMTFS_BUFFER_SIZE ||
			    sector * RMTFS_SECTOR + bytes > rmtfs_files[file].size) {
				printf("mpss: rmtfs: %s %llu sectors from %llu of %s at %#llx: OUTSIDE THE FILE OR THE BUFFER\n", write ? "write" :
				    "read", sectors, sector, rmtfs_files[file].partition, physical);
				result = QMI_RESULT_FAILURE;
				error = QMI_ERR_MALFORMED;
				rmtfs_refused++;
				break;
			}
			if (write) {
				for (uint64_t i = 0; i < bytes; i++) {
					rmtfs_files[file].data[sector * RMTFS_SECTOR + i] = rmtfs_window[physical - rmtfs_buffer_pa + i];
				}
				rmtfs_sectors_written += sectors;
			} else {
				for (uint64_t i = 0; i < bytes; i++) {
					rmtfs_window[physical - rmtfs_buffer_pa + i] = rmtfs_files[file].data[sector * RMTFS_SECTOR + i];
				}
				rmtfs_sectors_read += sectors;
			}
		}
		settle();
		if (option("modem_rmtfs_rw_fake")) {
			/* (an experiment: the buffer is filled as asked, but the modem is told no: does the filling alone end the run?) */
			tell("mpss: rmtfs: the buffer is filled for the modem's %s of %s, and it is told NO (modem_rmtfs_rw_fake)\n",
			    write ? "write" : "read", rmtfs_files[file].partition);
			result = QMI_RESULT_FAILURE;
			error = QMI_ERR_INTERNAL;
			break;
		}
		rmtfs_reads += !write;
		rmtfs_writes += write;
		if (rmtfs_reads + rmtfs_writes <= 12) {
			tell("mpss: rmtfs: the modem %s %u pieces of %s%s: served\n", write ? "writes" : "reads", count, rmtfs_files[file].partition,
			    write ? " (kept in memory, not on the storage)" : "");
		}
		break;
	}
	case RMTFS_GET_DEV_ERROR:
		tlv[0] = 0x10;                  /* the device's error status: none */
		tlv[1] = 1;
		tlv[2] = 0;
		tlv[3] = 0;
		extra = 4;
		break;
	default:
		printf("mpss: rmtfs: a request this does not know (%#x, %zu bytes)\n", message, length);
		result = QMI_RESULT_FAILURE;
		error = QMI_ERR_MALFORMED;
		break;
	}
	answer[5] = (uint8_t)(7 + extra);
	answer[6] = (uint8_t)((7 + extra) >> 8);
	answer[7] = 2;                          /* the result TLV */
	answer[8] = 4;
	answer[9] = 0;
	answer[10] = (uint8_t)result;
	answer[11] = (uint8_t)(result >> 8);
	answer[12] = (uint8_t)error;
	answer[13] = (uint8_t)(error >> 8);
	if (rmtfs_port != NULL) {
		int sent = qrtr_send(rmtfs_port, node, port, answer, 7 + 7 + extra);

		if (sent != 0) {
			printf("mpss: rmtfs: the answer to %#x is NOT SENT (%d)\n", message, sent);
		}
	}
}

/* Our service announced to a node (its control port): a "new server", or the empty one that ends an answer to a lookup. */
static void
qrtr_announce(uint32_t node, unsigned server, bool end)
{
	struct qrtr_control packet = { .command = QRTR_NEW_SERVER };

	if (!end) {
		packet.words[0] = our_servers[server].service;
		packet.words[1] = our_servers[server].instance;
		packet.words[2] = QRTR_US;
		packet.words[3] = our_servers[server].port;
	}
	qrtr_out_packet(QRTR_NEW_SERVER, QRTR_CONTROL, node, QRTR_CONTROL, &packet, sizeof(packet));
}

static void
qrtr_announce_all(uint32_t node)
{
	for (unsigned i = 0; i < sizeof(our_servers) / sizeof(our_servers[0]); i++) {
		if (our_servers[i].port != 0) {
			qrtr_announce(node, i, false);
		}
	}
}

static void tftp_receive(void *context, uint32_t node, uint32_t port, const void *data, size_t length);
static void servreg_receive(void *context, uint32_t node, uint32_t port, const void *data, size_t length);
static struct hakios_qrtr_port *tftp_port, *servreg_port;
static bool ipa_qmi_start(void);
static void ipa_qmi_stop(void);
static struct hakios_qrtr_port *ipa_host_port;

/* The port, and the service on it; the partitions are read in step 2, the buffer shared in step 7. */
static bool
rmtfs_start(void)
{
	if (rmtfs_port == NULL) {
		rmtfs_port = qrtr_open(rmtfs_receive, NULL, NULL);
	}
	if (rmtfs_port == NULL) {
		return false;
	}
	our_servers[0].service = RMTFS_SERVICE;
	our_servers[0].instance = RMTFS_VERSION | RMTFS_INSTANCE << 8;
	our_servers[0].port = rmtfs_port->number;
	if (!option("modem_no_tftp")) {
		if (tftp_port == NULL) {
			tftp_port = qrtr_open(tftp_receive, NULL, NULL);
		}
		if (tftp_port != NULL) {
			our_servers[1].service = 4096;          /* TQFTP (below) */
			our_servers[1].instance = 1;
			our_servers[1].port = tftp_port->number;
		}
		if (servreg_port == NULL) {
			servreg_port = qrtr_open(servreg_receive, NULL, NULL);
		}
		if (servreg_port != NULL) {
			our_servers[2].service = 64;            /* the service registry's locator (below) */
			our_servers[2].instance = 257;
			our_servers[2].port = servreg_port->number;
		}
		if (ipa_qmi_start()) {
			our_servers[3].service = 0x31;          /* the IPA's host service (below) */
			our_servers[3].instance = 0x101;
			our_servers[3].port = ipa_host_port->number;
		}
		ims_servers_start();
	}
	return true;
}

static void tftp_stop_all(void);

static void
rmtfs_stop(void)
{
	ims_servers_stop();
	for (unsigned i = 0; i < sizeof(our_servers) / sizeof(our_servers[0]); i++) {
		our_servers[i].port = 0;
	}
	if (rmtfs_port != NULL) {
		qrtr_close(rmtfs_port);
		rmtfs_port = NULL;
	}
	if (tftp_port != NULL) {
		qrtr_close(tftp_port);
		tftp_port = NULL;
	}
	if (servreg_port != NULL) {
		qrtr_close(servreg_port);
		servreg_port = NULL;
	}
	ipa_qmi_stop();
	tftp_stop_all();
	for (unsigned f = 0; f < 4; f++) {
		rmtfs_files[f].open = false;
	}
}

/* ---- TFTP over QRTR: the modem's files of configuration (tqftpserv) --------------------------------- */

/*
 * Besides its file systems, the modem reads files of its firmware partition -- the carrier
 * configurations (mcfg), shared objects -- through TFTP carried in QRTR datagrams, from a
 * service numbered 4096 that Linux's tqftpserv and Android's provide; until it has them it
 * stays offline ("device not ready" to every request to go online). Here the partition's
 * directory image/ is in the system image under /fw/image (userland/build.sh: fw-modem/image,
 * pulled from the phone's /vendor/firmware_mnt/image), and served read-only: a read request
 * names a file as /readonly/firmware/image/..., its options (RFC 2347: blksize, tsize, timeoutms;
 * Qualcomm's wsize, a window of blocks sent without waiting, rsize, how much of the file, and
 * seek, from where) are answered in an OACK, and the blocks go from a port of ours opened for the
 * transfer, as TFTP wants. Writes (/readwrite/...) are refused: nothing of the modem's is kept
 * here between runs.
 */
#define TQFTP_SERVICE           4096
#define TQFTP_INSTANCE          1               /* version 1, instance 0 */
#define TFTP_RRQ                1
#define TFTP_WRQ                2
#define TFTP_DATA               3
#define TFTP_ACK                4
#define TFTP_ERROR              5
#define TFTP_OACK               6
#define TFTP_ENOENT             1
#define TFTP_EACCESS            2
#define TFTP_EBADOP             4
#define TFTP_END_OF_TRANSFER    9
#define TFTP_MAX_BLOCK          8000            /* a datagram of ours holds 8192; the modem's intents 0x4400 */
#define TFTP_MAX_WINDOW         4

struct tftp_transfer {
	struct hakios_qrtr_port *port;
	uint32_t node, peer;
	const uint8_t *data;                    /* a read: the file, whole, in memory of ours (root_file(), or tftp_files) */
	uint64_t size;
	uint32_t blksize, wsize, rsize, seek;
	uint32_t sent;                          /* blocks sent so far */
	uint32_t last;                          /* the block shorter than the others (perhaps empty) that ends a read; 0: not sent */
	uint64_t active_us;                     /* when the modem was last heard on it (a transfer it gave up on is taken back) */
	bool done, writing, borrowed;           /* borrowed: data is a tftp_files entry's, not to be freed */
	uint8_t *written;                       /* a write: what has come, up to TFTP_WRITE_MAX */
	uint32_t written_size, expected;
	char name[192];
};
static struct tftp_transfer tftp_transfers[4];
#define TFTP_IDLE_US            (10ull * 1000000)      /* a transfer the modem has said nothing on for this long is over */

/* What the modem writes, kept for the run (it reads some of it back); not on the storage. */
#define TFTP_WRITE_MAX          (1u << 20)
static struct {
	char name[192];
	uint8_t *data;
	uint32_t size;
} tftp_files[8];

/*
 * Read-only FAT16 reader for the modem firmware partition ("modem" -> modem_a / modem_b).
 * Serves modem_pr/mcfg/configs/... and modem_pr/so/NNN.mbn directly from the phone's own UFS
 * partition when not staged under /fw/image/, with zero writes and zero firmware blobs in git.
 * Garnet's modem_a is FAT16 with 4096 B sectors, 4 sectors/cluster (16 KiB), 512 root entries,
 * 12 FAT sectors (49 KiB). Opt-out: modem_no_fat16=1.
 */
#define MPSS_FAT16_MAX_DIR_CLUSTERS     128u
#define MPSS_FAT16_MAX_DIR_BYTES        (4u << 20)
#define MPSS_FAT16_MAX_FILE_BYTES       (64u << 20)       /* the modem image's largest segment is 41 MB */
#define MPSS_FAT16_MAX_DEPTH            16u
#define MPSS_FAT16_RUN_BYTES            (256u << 10)

struct mpss_fat16 {
	bool            ready;
	bool            init_tried;
	uint32_t        bps, spc, csz;
	uint32_t        fat_bytes, fat_entries;
	uint32_t        root_bytes;
	uint64_t        data_off;
	uint64_t        part_bytes;
	uint8_t        *fat_raw;
	uint8_t        *root_dir;
};

static struct mpss_fat16 mpss_fat;

static inline uint16_t
mf16_le16(const uint8_t *p)
{
	return (uint16_t)((uint16_t)p[0] | ((uint16_t)p[1] << 8));
}

static inline uint32_t
mf16_le32(const uint8_t *p)
{
	return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static inline char
mf16_lower(char c)
{
	return (c >= 'A' && c <= 'Z') ? (char)(c + ('a' - 'A')) : c;
}

static bool
mf16_eq_ci(const char *a, const char *b)
{
	while (*a != 0 && *b != 0) {
		if (mf16_lower(*a) != mf16_lower(*b)) {
			return false;
		}
		a++;
		b++;
	}
	return *a == 0 && *b == 0;
}

static uint8_t
mf16_sfn_sum(const uint8_t sfn[11])
{
	uint8_t sum = 0;

	for (unsigned i = 0; i < 11; i++) {
		sum = (uint8_t)(((sum & 1u) ? 0x80u : 0u) + (sum >> 1) + sfn[i]);
	}
	return sum;
}

static uint16_t
mf16_next(const struct mpss_fat16 *v, uint16_t clus)
{
	return mf16_le16(v->fat_raw + (size_t)clus * 2u);
}

static void
mpss_fat16_fini(void)
{
	if (mpss_fat.fat_raw != NULL && mpss_fat.fat_bytes != 0) {
		kfree_data(mpss_fat.fat_raw, mpss_fat.fat_bytes);
	}
	if (mpss_fat.root_dir != NULL && mpss_fat.root_bytes != 0) {
		kfree_data(mpss_fat.root_dir, mpss_fat.root_bytes);
	}
	bzero(&mpss_fat, sizeof(mpss_fat));
}

static bool
mpss_fat16_init(void)
{
	uint8_t bpb[512];
	uint64_t part_bytes = 0, fat_off, root_off;
	uint32_t bps, spc, res, nfats, rde, spf, fat_bytes, root_bytes, root_secs;
	uint32_t tot, data_secs, clusters;
	int error;

	if (mpss_fat.ready) {
		return true;
	}
	if (mpss_fat.init_tried || option("modem_no_fat16")) {
		return false;
	}
	mpss_fat.init_tried = true;
	error = hakios_ufs_read_partition("modem", 0, NULL, 0, &part_bytes);
	if (error != 0 || part_bytes < 4096) {
		printf("mpss: tftp: modem FAT16 unavailable (err %d, size %llu)\n", error, part_bytes);
		return false;
	}
	error = hakios_ufs_read_partition("modem", 0, bpb, sizeof(bpb), NULL);
	if (error != 0) {
		printf("mpss: tftp: modem FAT16 BPB read failed (%d)\n", error);
		return false;
	}
	bps = mf16_le16(bpb + 11);
	spc = bpb[13];
	res = mf16_le16(bpb + 14);
	nfats = bpb[16];
	rde = mf16_le16(bpb + 17);
	spf = mf16_le16(bpb + 22);
	tot = mf16_le16(bpb + 19);
	if (tot == 0) {
		tot = mf16_le32(bpb + 32);
	}
	if (bpb[510] != 0x55 || bpb[511] != 0xaa ||
	    bps < 512 || bps > 16384 || (bps & (bps - 1u)) != 0 ||
	    spc == 0 || spc > 128 || (spc & (spc - 1u)) != 0 ||
	    res == 0 || nfats == 0 || rde == 0 || spf == 0 ||
	    (uint64_t)spf * bps > (2ull << 20)) {
		printf("mpss: tftp: modem partition is not valid FAT16 (bps=%u spc=%u rde=%u spf=%u)\n", bps, spc, rde, spf);
		return false;
	}
	fat_bytes = spf * bps;
	root_bytes = rde * 32u;
	if (root_bytes < 32u || root_bytes > (2u << 20)) {
		return false;
	}
	root_secs = (root_bytes + bps - 1u) / bps;
	fat_off = (uint64_t)res * bps;
	root_off = fat_off + (uint64_t)nfats * fat_bytes;
	if (root_off + (uint64_t)root_secs * bps > part_bytes) {
		return false;
	}
	if (tot <= res + nfats * spf + root_secs) {
		return false;
	}
	data_secs = tot - (res + nfats * spf + root_secs);
	clusters = data_secs / spc;
	if (clusters < 4085 || clusters >= 65525) {
		printf("mpss: tftp: modem partition cluster count %u is not FAT16\n", clusters);
		return false;
	}
	mpss_fat.fat_raw = kalloc_data(fat_bytes, Z_WAITOK);
	mpss_fat.root_dir = kalloc_data(root_bytes, Z_WAITOK);
	if (mpss_fat.fat_raw == NULL || mpss_fat.root_dir == NULL) {
		mpss_fat16_fini();
		mpss_fat.init_tried = true;
		return false;
	}
	error = hakios_ufs_read_partition("modem", fat_off, mpss_fat.fat_raw, fat_bytes, NULL);
	if (error == 0) {
		error = hakios_ufs_read_partition("modem", root_off, mpss_fat.root_dir, root_bytes, NULL);
	}
	if (error != 0) {
		printf("mpss: tftp: modem FAT16 table/root read failed (%d)\n", error);
		mpss_fat16_fini();
		mpss_fat.init_tried = true;
		return false;
	}
	mpss_fat.bps = bps;
	mpss_fat.spc = spc;
	mpss_fat.csz = bps * spc;
	mpss_fat.fat_bytes = fat_bytes;
	mpss_fat.fat_entries = fat_bytes / 2u;
	mpss_fat.root_bytes = root_bytes;
	mpss_fat.data_off = root_off + (uint64_t)root_secs * bps;
	mpss_fat.part_bytes = part_bytes;
	mpss_fat.ready = true;
	tell("mpss: tftp: modem FAT16 ready (read-only, %llu MiB, bps=%u spc=%u root=%u fat_entries=%u)\n",
	    part_bytes >> 20, bps, spc, rde, mpss_fat.fat_entries);
	return true;
}

static bool
mf16_dir_lookup(const uint8_t *dir, size_t dir_len, const char *target, bool want_dir, uint16_t *clus_out, uint32_t *size_out)
{
	static const uint8_t lfn_offs[13] = { 1, 3, 5, 7, 9, 14, 16, 18, 20, 22, 24, 28, 30 };
	char lfn[261];
	bool lfn_active = false;
	uint8_t lfn_expect = 0, lfn_sum = 0;

	if (dir == NULL || dir_len < 32 || target == NULL || target[0] == 0) {
		return false;
	}
	bzero(lfn, sizeof(lfn));
	for (size_t off = 0; off + 32 <= dir_len; off += 32) {
		const uint8_t *e = dir + off;
		uint8_t attr = e[11];

		if (e[0] == 0x00) {
			break;
		}
		if (e[0] == 0xe5) {
			lfn_active = false;
			continue;
		}
		if (attr == 0x0f) {
			uint8_t ord = e[0] & 0x1fu;

			if (ord < 1 || ord > 20) {
				lfn_active = false;
				continue;
			}
			if ((e[0] & 0x40u) != 0) {
				bzero(lfn, sizeof(lfn));
				lfn_active = true;
				lfn_sum = e[13];
				lfn_expect = ord;
			} else if (!lfn_active || ord != lfn_expect || e[13] != lfn_sum) {
				lfn_active = false;
				continue;
			}
			uint32_t base = (uint32_t)(ord - 1u) * 13u;
			for (uint32_t k = 0; k < 13u && base + k < sizeof(lfn) - 1u; k++) {
				uint16_t ch = mf16_le16(e + lfn_offs[k]);

				if (ch == 0x0000 || ch == 0xffff) {
					lfn[base + k] = 0;
					break;
				}
				lfn[base + k] = (ch < 0x80u) ? (char)ch : '?';
			}
			lfn_expect = (uint8_t)(ord - 1u);
			continue;
		}
		if ((attr & 0x08u) != 0) {
			lfn_active = false;
			continue;
		}
		bool lfn_ok = lfn_active && lfn_expect == 0 && mf16_sfn_sum(e) == lfn_sum && lfn[0] != 0;
		lfn_active = false;
		char sfn[16];
		unsigned p = 0, name_end = 8, ext_end = 11;

		while (name_end > 0 && e[name_end - 1] == ' ') {
			name_end--;
		}
		for (unsigned k = 0; k < name_end; k++) {
			sfn[p++] = mf16_lower((char)e[k]);
		}
		while (ext_end > 8 && e[ext_end - 1] == ' ') {
			ext_end--;
		}
		if (ext_end > 8) {
			sfn[p++] = '.';
			for (unsigned k = 8; k < ext_end; k++) {
				sfn[p++] = mf16_lower((char)e[k]);
			}
		}
		sfn[p] = 0;
		if (((attr & 0x10u) != 0) != want_dir) {
			continue;
		}
		if ((lfn_ok && mf16_eq_ci(lfn, target)) || mf16_eq_ci(sfn, target)) {
			*clus_out = mf16_le16(e + 26);
			*size_out = mf16_le32(e + 28);
			return true;
		}
	}
	return false;
}

static int
mf16_read_chain(const struct mpss_fat16 *v, uint16_t first_clus, uint32_t want_bytes, bool is_dir, uint8_t **out_buf, uint32_t *out_len)
{
	uint32_t clusters = 0, cap, max_clus, guard = 0, max_run;
	uint16_t cur = first_clus, slow = first_clus, fast = first_clus;
	uint8_t *buf;
	size_t pos = 0;

	if (!v->ready || v->csz == 0 || first_clus < 2 || first_clus >= v->fat_entries) {
		return EIO;
	}
	if (is_dir) {
		while (fast >= 2 && fast < 0xfff8u && fast < v->fat_entries) {
			if (clusters >= MPSS_FAT16_MAX_DIR_CLUSTERS) {
				return EIO;
			}
			clusters++;
			fast = mf16_next(v, fast);
			if (fast >= 2 && fast < 0xfff8u && fast < v->fat_entries) {
				if (fast == slow || clusters >= MPSS_FAT16_MAX_DIR_CLUSTERS) {
					return EIO;
				}
				clusters++;
				fast = mf16_next(v, fast);
				slow = mf16_next(v, slow);
				if (fast >= 2 && fast < 0xfff8u && fast == slow) {
					return EIO;
				}
			}
		}
		if (clusters == 0 || fast < 0xfff8u || (uint64_t)clusters * v->csz > MPSS_FAT16_MAX_DIR_BYTES) {
			return EIO;
		}
		cap = clusters * v->csz;
		max_clus = clusters;
	} else {
		uint32_t steps = 0, walk_cap;

		if (want_bytes == 0 || want_bytes > MPSS_FAT16_MAX_FILE_BYTES) {
			return want_bytes == 0 ? ENOENT : EFBIG;
		}
		cap = want_bytes;
		max_clus = (uint32_t)(((uint64_t)want_bytes + v->csz - 1ull) / v->csz);
		if (max_clus == 0 || max_clus > v->fat_entries) {
			return EIO;
		}
		walk_cap = (max_clus <= v->fat_entries / 2u) ? (max_clus * 2u + 2u) : v->fat_entries;
		while (fast >= 2 && fast < 0xfff8u && fast < v->fat_entries && steps < walk_cap) {
			steps++;
			fast = mf16_next(v, fast);
			if (fast >= 2 && fast < 0xfff8u && fast < v->fat_entries) {
				if (fast == slow) {
					return EIO;
				}
				steps++;
				fast = mf16_next(v, fast);
				slow = mf16_next(v, slow);
				if (fast >= 2 && fast < 0xfff8u && fast == slow) {
					return EIO;
				}
			}
		}
		if (steps < max_clus) {
			return EIO;
		}
	}
	buf = kalloc_data(cap, Z_WAITOK);
	if (buf == NULL) {
		return ENOMEM;
	}
	max_run = MPSS_FAT16_RUN_BYTES / v->csz;
	if (max_run == 0) {
		max_run = 1;
	}
	while (pos < cap && guard < max_clus) {
		uint16_t run_start = cur;
		uint32_t run_clus = 1;
		uint64_t byte_off;
		size_t take;
		int err;

		if (cur < 2 || cur >= 0xfff8u || cur >= v->fat_entries) {
			kfree_data(buf, cap);
			return EIO;
		}
		cur = mf16_next(v, cur);
		while (run_clus < max_run && guard + run_clus < max_clus &&
		    pos + (size_t)run_clus * v->csz < cap &&
		    (uint32_t)cur == (uint32_t)run_start + run_clus &&
		    cur < 0xfff8u && cur < v->fat_entries) {
			run_clus++;
			cur = mf16_next(v, cur);
		}
		byte_off = v->data_off + (uint64_t)(run_start - 2u) * v->csz;
		take = (size_t)run_clus * v->csz;
		if (take > cap - pos) {
			take = cap - pos;
		}
		if (byte_off > v->part_bytes || take > v->part_bytes - byte_off) {
			kfree_data(buf, cap);
			return EIO;
		}
		err = hakios_ufs_read_partition("modem", byte_off, buf + pos, take, NULL);
		if (err != 0) {
			kfree_data(buf, cap);
			return err;
		}
		pos += take;
		guard += run_clus;
	}
	if (pos < cap) {
		kfree_data(buf, cap);
		return EIO;
	}
	*out_buf = buf;
	*out_len = cap;
	return 0;
}

static const uint8_t *
mpss_fat16_read_file(const char *rel_path, uint64_t *size_out)
{
	const uint8_t *cur_dir;
	size_t cur_dir_len;
	uint8_t *owned_dir = NULL, *file_buf = NULL;
	uint32_t owned_dir_len = 0, file_len = 0;
	const char *p = rel_path;
	unsigned depth = 0;

	if (size_out == NULL || rel_path == NULL || !mpss_fat16_init()) {
		return NULL;
	}
	cur_dir = mpss_fat.root_dir;
	cur_dir_len = mpss_fat.root_bytes;
	while (*p == '/') {
		p++;
	}
	if (*p == 0) {
		return NULL;
	}
	for (;;) {
		char comp[256];
		size_t clen = 0;
		bool is_last;
		uint16_t clus = 0;
		uint32_t fsize = 0;
		int err;

		while (p[clen] != 0 && p[clen] != '/') {
			if (clen >= sizeof(comp) - 1) {
				goto out_fail;
			}
			comp[clen] = p[clen];
			clen++;
		}
		comp[clen] = 0;
		p += clen;
		while (*p == '/') {
			p++;
		}
		if (clen == 0 || strcmp(comp, ".") == 0) {
			if (*p == 0) {
				goto out_fail;
			}
			continue;
		}
		if (strcmp(comp, "..") == 0 || ++depth > MPSS_FAT16_MAX_DEPTH) {
			goto out_fail;
		}
		is_last = (*p == 0);
		if (!mf16_dir_lookup(cur_dir, cur_dir_len, comp, !is_last, &clus, &fsize)) {
			goto out_fail;
		}
		if (!is_last) {
			uint8_t *next_dir = NULL;
			uint32_t next_dir_len = 0;

			err = mf16_read_chain(&mpss_fat, clus, 0, true, &next_dir, &next_dir_len);
			if (owned_dir != NULL) {
				kfree_data(owned_dir, owned_dir_len);
				owned_dir = NULL;
				owned_dir_len = 0;
			}
			if (err != 0) {
				return NULL;
			}
			owned_dir = next_dir;
			owned_dir_len = next_dir_len;
			cur_dir = next_dir;
			cur_dir_len = next_dir_len;
			continue;
		}
		if (owned_dir != NULL) {
			kfree_data(owned_dir, owned_dir_len);
			owned_dir = NULL;
			owned_dir_len = 0;
		}
		if (mf16_read_chain(&mpss_fat, clus, fsize, false, &file_buf, &file_len) != 0) {
			return NULL;
		}
		*size_out = file_len;
		return file_buf;
	}
out_fail:
	if (owned_dir != NULL) {
		kfree_data(owned_dir, owned_dir_len);
	}
	return NULL;
}

static void
tftp_error(struct hakios_qrtr_port *from, uint32_t node, uint32_t port, uint16_t code, const char *text)
{
	uint8_t packet[64];
	size_t n = strlen(text) + 1;

	if (n > sizeof(packet) - 4) {
		n = sizeof(packet) - 4;
	}
	packet[0] = 0;
	packet[1] = TFTP_ERROR;
	packet[2] = (uint8_t)(code >> 8);
	packet[3] = (uint8_t)code;
	memcpy(packet + 4, text, n);
	packet[4 + n - 1] = 0;
	qrtr_send(from, node, port, packet, 4 + n);
}

/*
 * A transfer ended, by the link's thread (its last block, an error, a slot taken back) or by the run's end
 * (tftp_stop_all()), once: whichever marks it done first ends it, under tftp_lock. Its port is closed before
 * its memory goes: from outside the link's thread qrtr_close() waits for a callback that is running, and that
 * callback may still be sending from the file or taking a block into what has been written.
 */
static LCK_MTX_DECLARE(tftp_lock, &mpss_lock_group);

static void
tftp_transfer_end(struct tftp_transfer *t)
{
	lck_mtx_lock(&tftp_lock);
	if (t->done) {
		lck_mtx_unlock(&tftp_lock);
		return;
	}
	t->done = true;
	lck_mtx_unlock(&tftp_lock);
	if (t->port != NULL) {
		qrtr_close(t->port);
	}
	if (t->data != NULL && !t->borrowed) {
		uint8_t *data = __DECONST(uint8_t *, t->data);

		kfree_data(data, t->size);
	}
	t->data = NULL;
	if (t->written != NULL) {
		kfree_data(t->written, TFTP_WRITE_MAX);
		t->written = NULL;
	}
	t->port = NULL;
}

/* Every transfer still open ended: the link is going (rmtfs_stop()), and nothing of theirs is left for the next */
static void
tftp_stop_all(void)
{
	for (unsigned i = 0; i < sizeof(tftp_transfers) / sizeof(tftp_transfers[0]); i++) {
		if (tftp_transfers[i].port != NULL || tftp_transfers[i].data != NULL || tftp_transfers[i].written != NULL) {
			tftp_transfer_end(&tftp_transfers[i]);
		}
	}
	mpss_fat16_fini();
}

/* Blocks `from` + 1 onward, a window of them: TFTP's blocks are numbered from 1. */
static void
tftp_send_window(struct tftp_transfer *t, uint32_t from)
{
	uint8_t *packet = kalloc_data(t->blksize + 4, Z_WAITOK);

	if (packet == NULL) {
		return;
	}
	for (uint32_t w = 0; w < t->wsize; w++) {
		uint32_t block = from + 1 + w;
		uint64_t offset = (uint64_t)t->seek + (uint64_t)(block - 1) * t->blksize;
		uint32_t n = offset >= t->size ? 0 : (uint32_t)(t->size - offset < t->blksize ? t->size - offset : t->blksize);

		if (t->rsize != 0 && (uint64_t)(block - 1) * t->blksize >= t->rsize) {
			break;                          /* (as much as was asked for has gone) */
		}
		if (t->rsize != 0 && (uint64_t)block * t->blksize > t->rsize) {
			uint32_t left = (uint32_t)(t->rsize - (uint64_t)(block - 1) * t->blksize);

			n = left < n ? left : n;        /* (as much as was asked for, and no more than the file has) */
		}
		packet[0] = 0;
		packet[1] = TFTP_DATA;
		packet[2] = (uint8_t)(block >> 8);
		packet[3] = (uint8_t)block;
		if (n != 0) {
			memcpy(packet + 4, t->data + offset, n);
		}
		if (qrtr_send(t->port, t->node, t->peer, packet, 4 + n) != 0) {
			break;
		}
		t->sent = block;
		if (n < t->blksize) {
			t->last = block;                /* the last block: shorter, or empty after a file of whole blocks */
			break;
		}
	}
	kfree_data(packet, t->blksize + 4);
}

/* What the modem says to a transfer's port: acknowledgements, or an error that ends it. From the link's thread. */
static void
tftp_transfer_receive(void *context, uint32_t node, uint32_t port, const void *data, size_t length)
{
	struct tftp_transfer *t = context;
	const uint8_t *m = data;
	uint16_t opcode, block;
	char shown[sizeof(t->name)];

	if (t->done || node != t->node || port != t->peer || length < 4) {
		return;
	}
	opcode = (uint16_t)(m[0] << 8 | m[1]);
	block = (uint16_t)(m[2] << 8 | m[3]);
	if (t->writing && opcode == TFTP_DATA) {
		uint32_t n = (uint32_t)(length - 4);
		uint8_t ack[4] = { 0, TFTP_ACK, (uint8_t)(block >> 8), (uint8_t)block };

		if (block != t->expected) {
			tftp_error(t->port, node, port, TFTP_EBADOP, "block out of sequence");
			tftp_transfer_end(t);
			return;
		}
		if (t->written_size + n > TFTP_WRITE_MAX) {
			tftp_error(t->port, node, port, 3, "too much");
			tftp_transfer_end(t);
			return;
		}
		memcpy(t->written + t->written_size, m + 4, n);
		t->written_size += n;
		t->active_us = now_us();
		t->expected++;
		if (block % t->wsize == 0 || n < t->blksize) {
			qrtr_send(t->port, node, port, ack, sizeof(ack));
		}
		if (n < t->blksize) {
			/* the last block: the file is kept, under its name, for the run */
			unsigned f, free_slot = 8;

			for (f = 0; f < 8; f++) {
				if (tftp_files[f].data != NULL && strcmp(tftp_files[f].name, t->name) == 0) {
					break;
				}
				if (tftp_files[f].data == NULL && free_slot == 8) {
					free_slot = f;
				}
			}
			if (f == 8) {
				f = free_slot;
			}
			if (f < 8) {
				if (tftp_files[f].data != NULL) {
					/* (with the size it was taken with: an empty file is kept in a byte) */
					kfree_data(tftp_files[f].data, tftp_files[f].size ? tftp_files[f].size : 1);
				}
				tftp_files[f].data = kalloc_data(t->written_size ? t->written_size : 1, Z_WAITOK);
				if (tftp_files[f].data != NULL) {
					memcpy(tftp_files[f].data, t->written, t->written_size);
					tftp_files[f].size = t->written_size;
					strlcpy(tftp_files[f].name, t->name, sizeof(tftp_files[f].name));
				}
			}
			printf("mpss: tftp: the modem has written \"%s\": %u bytes, kept%s\n", printable(shown, sizeof(shown), t->name,
			    sizeof(t->name)), t->written_size, f < 8 ? "" : " NOWHERE (no room)");
			tftp_served++;
			tftp_transfer_end(t);
		}
		return;
	}
	if (opcode == TFTP_ERROR) {
		if (block != TFTP_END_OF_TRANSFER) {
			char text[64];

			printf("mpss: tftp: %s: the modem ends the transfer with error %u \"%s\"\n", printable(shown, sizeof(shown), t->name,
			    sizeof(t->name)), block, printable(text, sizeof(text), m + 4, length - 4));
		}
		tftp_transfer_end(t);
		return;
	}
	if (opcode != TFTP_ACK) {
		tftp_error(t->port, node, port, TFTP_EBADOP, "expected ACK");
		tftp_transfer_end(t);
		return;
	}
	t->active_us = now_us();
	/*
	 * Over when the block acknowledged was the short one that ends a read (TFTP: a file of whole blocks ends with an empty
	 * one, so the modem does not wait for more), or as much as it asked for has gone
	 */
	if ((t->last != 0 && block >= t->last) || (t->rsize != 0 && (uint64_t)block * t->blksize >= t->rsize)) {
		tftp_served++;
		tftp_transfer_end(t);
		return;
	}
	tftp_send_window(t, block);
}

static const char *
tftp_file_of(const char *path)
{
	static const char *const prefixes[] = { "/readonly/firmware/image/", "/readonly/vendor/firmware_mnt/image/",
		"/readonly/vendor/firmware/", "/readonly/firmware/" };

	for (unsigned i = 0; i < sizeof(prefixes) / sizeof(prefixes[0]); i++) {
		size_t n = strlen(prefixes[i]);

		if (strncmp(path, prefixes[i], n) == 0 && strnstr(path + n, "..", strlen(path + n)) == NULL) {
			return path + n;
		}
	}
	return NULL;
}

/* A request to our TFTP port: a read starts a transfer on a port of its own; anything else is refused. From the link's thread. */
static void
tftp_receive(__unused void *context, uint32_t node, uint32_t port, const void *data, size_t length)
{
	const uint8_t *m = data, *end = m + length;
	const char *name, *mode, *p;
	struct tftp_transfer *t = NULL;
	uint32_t blksize = 512, wsize = 1, rsize = 0, seek = 0;
	bool tsize = false, options = false;
	char fwname[224], shown[sizeof(tftp_transfers[0].name)], given_up[sizeof(tftp_transfers[0].name)];
	uint64_t size = 0;
	const uint8_t *file;
	uint8_t oack[160];
	unsigned at;

	bool writing, read_write;

	if (length < 4) {
		return;
	}
	tftp_requests++;
	writing = (m[0] << 8 | m[1]) == TFTP_WRQ;
	if ((m[0] << 8 | m[1]) != TFTP_RRQ && !writing) {
		printf("mpss: tftp: the modem's request %u: not a read nor a write, refused\n", m[0] << 8 | m[1]);
		tftp_error(tftp_port, node, port, TFTP_EBADOP, "not a read nor a write");
		tftp_refused++;
		return;
	}
	name = (const char *)m + 2;
	p = name;
	while (p < (const char *)end && *p != 0) {
		p++;
	}
	if (p >= (const char *)end) {
		return;
	}
	mode = p + 1;
	p = mode;
	while (p < (const char *)end && *p != 0) {
		p++;
	}
	if (p >= (const char *)end) {
		return;
	}
	p++;
	/* the options: name, value, name, value..., each ended by a zero */
	while (p < (const char *)end) {
		const char *option = p, *value;

		while (p < (const char *)end && *p != 0) {
			p++;
		}
		if (p >= (const char *)end) {
			break;
		}
		value = ++p;
		while (p < (const char *)end && *p != 0) {
			p++;
		}
		if (p >= (const char *)end) {
			break;
		}
		p++;
		options = true;
		if (strcmp(option, "blksize") == 0) {
			blksize = (uint32_t)strtoul(value, NULL, 10);
		} else if (strcmp(option, "wsize") == 0) {
			wsize = (uint32_t)strtoul(value, NULL, 10);
		} else if (strcmp(option, "rsize") == 0) {
			rsize = (uint32_t)strtoul(value, NULL, 10);
		} else if (strcmp(option, "seek") == 0) {
			seek = (uint32_t)strtoul(value, NULL, 10);
		} else if (strcmp(option, "tsize") == 0) {
			tsize = true;
		}
	}
	if (blksize < 8) {
		blksize = 8;
	}
	if (blksize > TFTP_MAX_BLOCK) {
		blksize = TFTP_MAX_BLOCK;
	}
	if (wsize < 1) {
		wsize = 1;
	}
	if (wsize > TFTP_MAX_WINDOW) {
		wsize = TFTP_MAX_WINDOW;
	}
	if (strlen(name) >= sizeof(tftp_transfers[0].name)) {
		/* (kept cut, it would be another name's: a shorter one that is its beginning) */
		printf("mpss: tftp: the modem asks for a name of %zu characters: longer than is kept\n", strlen(name));
		tftp_error(tftp_port, node, port, TFTP_ENOENT, "name too long");
		tftp_refused++;
		return;
	}
	printable(shown, sizeof(shown), name, strlen(name));   /* (the name as it is said; looked for as it is) */
	read_write = strncmp(name, "/readwrite/", 11) == 0;
	if (writing && !read_write) {
		/* (a write anywhere else would stand, for the rest of the run, in front of the firmware of that name) */
		printf("mpss: tftp: the modem writes \"%s\": not under /readwrite/: refused\n", shown);
		tftp_error(tftp_port, node, port, TFTP_EACCESS, "read-only");
		tftp_refused++;
		return;
	}
	for (unsigned i = 0; i < sizeof(tftp_transfers) / sizeof(tftp_transfers[0]) && t == NULL; i++) {
		if (tftp_transfers[i].port == NULL) {
			t = &tftp_transfers[i];
		}
	}
	for (unsigned i = 0; i < sizeof(tftp_transfers) / sizeof(tftp_transfers[0]) && t == NULL; i++) {
		if (now_us() - tftp_transfers[i].active_us > TFTP_IDLE_US) {
			/* (a transfer the modem has not spoken on for that long it gave up on: its slot, file and port taken back) */
			printf("mpss: tftp: \"%s\" given up after %u s without a word from the modem\n", printable(given_up, sizeof(given_up),
			    tftp_transfers[i].name, sizeof(tftp_transfers[i].name)), (unsigned)(TFTP_IDLE_US / 1000000));
			tftp_transfer_end(&tftp_transfers[i]);
			t = &tftp_transfers[i];
		}
	}
	if (t == NULL) {
		printf("mpss: tftp: the modem %s \"%s\": NO FREE TRANSFER\n", writing ? "writes" : "reads", shown);
		tftp_error(tftp_port, node, port, TFTP_ENOENT, "busy");
		tftp_refused++;
		return;
	}
	if (writing) {
		bzero(t, sizeof(*t));
		t->written = kalloc_data(TFTP_WRITE_MAX, Z_WAITOK);
		t->port = t->written == NULL ? NULL : qrtr_open(tftp_transfer_receive, NULL, t);
		if (t->port == NULL) {
			tftp_transfer_end(t);
			tftp_error(tftp_port, node, port, TFTP_ENOENT, "no port");
			return;
		}
		t->node = node;
		t->peer = port;
		t->active_us = now_us();
		t->writing = true;
		t->expected = 1;
		t->blksize = blksize;
		t->wsize = wsize;
		strlcpy(t->name, name, sizeof(t->name));
		printf("mpss: tftp: the modem writes \"%s\": blocks of %u, window %u; taken into memory\n", shown, blksize, wsize);
		if (!options) {
			uint8_t ack[4] = { 0, TFTP_ACK, 0, 0 };

			qrtr_send(t->port, node, port, ack, sizeof(ack));
			return;
		}
		size = 0;
		goto oack;
	}
	/*
	 * a read: what the modem wrote earlier under that name, else the firmware partition's file. What it wrote is read from
	 * a copy of the transfer's own: a write of the same name finishing meanwhile frees the kept one (and a slot used again
	 * is not to carry `borrowed' over from its last transfer).
	 */
	file = NULL;
	t->borrowed = false;
	for (unsigned f = 0; f < 8 && file == NULL && read_write; f++) {
		if (tftp_files[f].data != NULL && strcmp(tftp_files[f].name, name) == 0) {
			static const uint8_t nothing[1];

			size = tftp_files[f].size;
			if (size == 0) {
				file = nothing;
				t->borrowed = true;     /* (static: nothing to give back) */
			} else if ((file = kalloc_data(size, Z_WAITOK)) != NULL) {
				memcpy(__DECONST(uint8_t *, file), tftp_files[f].data, size);
			} else {
				printf("mpss: tftp: the modem reads \"%s\": no memory for a copy\n", shown);
				tftp_error(tftp_port, node, port, TFTP_ENOENT, "no memory");
				tftp_refused++;
				return;
			}
		}
	}
	if (file == NULL && tftp_file_of(name) == NULL) {
		printf("mpss: tftp: the modem reads \"%s\": NOT A PATH SERVED HERE\n", shown);
		tftp_error(tftp_port, node, port, TFTP_ENOENT, "file not found");
		tftp_refused++;
		return;
	}
	bool from_fat = false;
	if (file == NULL) {
		snprintf(fwname, sizeof(fwname), "image/%s", tftp_file_of(name));
		file = root_file(fwname, &size);
		if (file == NULL) {
			file = mpss_fat16_read_file(fwname, &size);
			from_fat = file != NULL;
		}
	} else {
		strlcpy(fwname, "(written by the modem)", sizeof(fwname));
	}
	if (file == NULL) {
		printf("mpss: tftp: the modem reads \"%s\" (fw/%s): NOT HERE\n", shown, printable(fwname, sizeof(fwname), fwname, sizeof(fwname)));
		tftp_error(tftp_port, node, port, TFTP_ENOENT, "file not found");
		tftp_refused++;
		return;
	}
	{
		bool borrowed = t->borrowed;

		bzero(t, sizeof(*t));
		t->borrowed = borrowed;
	}
	t->port = qrtr_open(tftp_transfer_receive, NULL, t);
	if (t->port == NULL) {
		if (!t->borrowed) {
			uint8_t *gone = __DECONST(uint8_t *, file);

			kfree_data(gone, size);
		}
		tftp_error(tftp_port, node, port, TFTP_ENOENT, "no port");
		return;
	}
	t->node = node;
	t->peer = port;
	t->active_us = now_us();
	t->data = file;
	t->size = size;
	t->blksize = blksize;
	t->wsize = wsize;
	t->rsize = rsize;
	t->seek = seek;
	strlcpy(t->name, name, sizeof(t->name));
	if (tftp_requests <= 80) {
		printf("mpss: tftp: the modem reads \"%s\": %llu bytes%s; blocks of %u, window %u, %u asked for, from %u%s\n", shown, size,
		    from_fat ? " (from modem FAT16)" : "", blksize, wsize, rsize, seek, options ? "" : " (no options)");
	}
	if (!options) {
		tftp_send_window(t, 0);
		return;
	}
oack:
	/* OACK: the options as taken, as tqftpserv answers them */
	oack[0] = 0;
	oack[1] = TFTP_OACK;
	at = 2;
	at += (unsigned)snprintf((char *)oack + at, sizeof(oack) - at, "blksize") + 1;
	at += (unsigned)snprintf((char *)oack + at, sizeof(oack) - at, "%u", blksize) + 1;
	at += (unsigned)snprintf((char *)oack + at, sizeof(oack) - at, "timeoutms") + 1;
	at += (unsigned)snprintf((char *)oack + at, sizeof(oack) - at, "1000") + 1;
	if (tsize && !t->writing) {
		at += (unsigned)snprintf((char *)oack + at, sizeof(oack) - at, "tsize") + 1;
		at += (unsigned)snprintf((char *)oack + at, sizeof(oack) - at, "%llu", size) + 1;
	}
	at += (unsigned)snprintf((char *)oack + at, sizeof(oack) - at, "wsize") + 1;
	at += (unsigned)snprintf((char *)oack + at, sizeof(oack) - at, "%u", wsize) + 1;
	if (rsize != 0) {
		at += (unsigned)snprintf((char *)oack + at, sizeof(oack) - at, "rsize") + 1;
		at += (unsigned)snprintf((char *)oack + at, sizeof(oack) - at, "%u", rsize) + 1;
	}
	if (seek != 0) {
		at += (unsigned)snprintf((char *)oack + at, sizeof(oack) - at, "seek") + 1;
		at += (unsigned)snprintf((char *)oack + at, sizeof(oack) - at, "%u", seek) + 1;
	}
	qrtr_send(t->port, node, port, oack, at);
}

/* ---- the service registry's locator (pd-mapper) ---------------------------------------------------- */

/*
 * The modem's protection domains register their services with a registry whose locator (QMI
 * service 64) is the application processor's: asked for a service by name ("tms/servreg",
 * "gps/gps_service"), it answers with the domains that provide it ("msm/modem/root_pd") and their
 * QMI instance. Linux's pd-mapper reads the table from the *.jsn files beside the firmware; here
 * they are read from /fw/image (the phone's own), each one domain with its services.
 */
#define SERVREG_SERVICE         64
#define SERVREG_INSTANCE        257             /* what pd-mapper publishes: version 257 */
#define SERVREG_GET_DOMAIN_LIST 0x21
#define SERVREG_PFR             0x24

static struct {
	char service[48];                       /* provider/service */
	char domain[48];                        /* soc/domain/subdomain */
	uint32_t instance;
} servreg_map[32];
static unsigned servreg_maps;

/* The text between the quotes after "key": in a JSON file of the registry's simple shape; NULL if there is none. */
static const char *
jsn_string(const char *from, const char *end, const char *key, char *out, size_t out_size)
{
	char quoted[48];
	const char *at;

	snprintf(quoted, sizeof(quoted), "\"%s\"", key);
	at = strnstr(from, quoted, (size_t)(end - from));
	if (at == NULL) {
		return NULL;
	}
	at += strlen(quoted);
	while (at < end && (*at == ':' || *at == ' ' || *at == '\t' || *at == '\n' || *at == '\r')) {
		at++;
	}
	if (at >= end) {
		return NULL;
	}
	if (*at == '"') {
		const char *close = at + 1;

		while (close < end && *close != '"') {
			close++;
		}
		if (close >= end) {
			return NULL;
		}
		snprintf(out, out_size, "%.*s", (int)(close - at - 1), at + 1);
		return close + 1;
	}
	/* a number */
	{
		const char *close = at;

		while (close < end && ((*close >= '0' && *close <= '9') || *close == '-')) {
			close++;
		}
		snprintf(out, out_size, "%.*s", (int)(close - at), at);
		return close;
	}
}

static void
servreg_load(void)
{
	static const char *const files[] = { "modemr.jsn", "adspr.jsn", "adsps.jsn", "adspua.jsn", "battmgr.jsn", "cdspr.jsn", "wpssr.jsn" };

	servreg_maps = 0;
	for (unsigned f = 0; f < sizeof(files) / sizeof(files[0]); f++) {
		char name[64], soc[24], domain[24], subdomain[24], instance[16], provider[24], service[24], full[48];
		uint64_t size = 0;
		const uint8_t *data;
		const char *text, *end, *at;

		snprintf(name, sizeof(name), "image/%s", files[f]);
		data = root_file(name, &size);
		if (data == NULL) {
			continue;
		}
		text = (const char *)data;
		end = text + size;
		if (jsn_string(text, end, "soc", soc, sizeof(soc)) == NULL || jsn_string(text, end, "domain", domain, sizeof(domain)) == NULL ||
		    jsn_string(text, end, "subdomain", subdomain, sizeof(subdomain)) == NULL ||
		    jsn_string(text, end, "qmi_instance_id", instance, sizeof(instance)) == NULL) {
			uint8_t *gone = __DECONST(uint8_t *, data);

			printf("mpss: servreg: fw/%s: not of the shape this reads\n", name);
			kfree_data(gone, size);
			continue;
		}
		snprintf(full, sizeof(full), "%s/%s/%s", soc, domain, subdomain);
		at = text;
		while (servreg_maps < sizeof(servreg_map) / sizeof(servreg_map[0]) &&
		    (at = jsn_string(at, end, "provider", provider, sizeof(provider))) != NULL &&
		    jsn_string(at, end, "service", service, sizeof(service)) != NULL) {
			snprintf(servreg_map[servreg_maps].service, sizeof(servreg_map[0].service), "%s/%s", provider, service);
			strlcpy(servreg_map[servreg_maps].domain, full, sizeof(servreg_map[0].domain));
			servreg_map[servreg_maps].instance = (uint32_t)strtoul(instance, NULL, 10);
			servreg_maps++;
		}
		{
			uint8_t *gone = __DECONST(uint8_t *, data);

			kfree_data(gone, size);
		}
	}
	if (hakios_board_has(HAKIOS_HAS_ADSP) && hakios_board()->speaker.sound_lpaif != 0) {
		/*
		 * Garnet firmware_mnt/image/adspua.jsn + adspr.jsn register both avs/audio and
		 * tms/servreg on instance 74 (msm/adsp/audio_pd and msm/adsp/root_pd). MPSS
		 * queries "avs/audio" then "tms/servreg" during boot to locate ADSP's PDR
		 * notifier domains; synthesize any missing entries when those .jsn files are absent.
		 */
		static const struct {
			const char *service;
			const char *domain;
			uint32_t instance;
		} adsp_fallbacks[] = {
			{ "avs/audio", "msm/adsp/audio_pd", 74u },
			{ "tms/servreg", "msm/adsp/audio_pd", 74u },
			{ "tms/servreg", "msm/adsp/root_pd", 74u },
			{ "tms/servreg", "msm/adsp/sensor_pd", 74u },
		};
		for (unsigned f = 0; f < sizeof(adsp_fallbacks) / sizeof(adsp_fallbacks[0]); f++) {
			bool present = false;
			for (unsigned i = 0; i < servreg_maps; i++) {
				if (strcmp(servreg_map[i].service, adsp_fallbacks[f].service) == 0 &&
				    strcmp(servreg_map[i].domain, adsp_fallbacks[f].domain) == 0) {
					present = true;
					break;
				}
			}
			if (!present && servreg_maps < sizeof(servreg_map) / sizeof(servreg_map[0])) {
				strlcpy(servreg_map[servreg_maps].service, adsp_fallbacks[f].service, sizeof(servreg_map[0].service));
				strlcpy(servreg_map[servreg_maps].domain, adsp_fallbacks[f].domain, sizeof(servreg_map[0].domain));
				servreg_map[servreg_maps].instance = adsp_fallbacks[f].instance;
				servreg_maps++;
			}
		}
	}
	printf("mpss: %u: the service registry: %u services of %u files\n", step, servreg_maps, (unsigned)(sizeof(files) / sizeof(files[0])));
	for (unsigned i = 0; i < servreg_maps; i++) {
		printf("mpss: %u:   %s at %s, instance %u\n", step, servreg_map[i].service, servreg_map[i].domain, servreg_map[i].instance);
	}
}

/* A question to the locator, answered. From the link's thread. */
static void
servreg_receive(__unused void *context, uint32_t node, uint32_t port, const void *data, size_t length)
{
	const uint8_t *m = data, *value;
	uint8_t answer[512];
	uint16_t message, size = 0;
	unsigned at = 7 + 7, found = 0;
	char wanted[64] = "";

	if (length < 7 || m[0] != QMI_REQUEST) {
		return;
	}
	message = (uint16_t)(m[3] | m[4] << 8);
	servreg_requests++;
	bzero(answer, sizeof(answer));
	answer[0] = QMI_RESPONSE;
	answer[1] = m[1];
	answer[2] = m[2];
	answer[3] = m[3];
	answer[4] = m[4];
	answer[7] = 2;                          /* result: success */
	answer[8] = 4;
	if (message == SERVREG_GET_DOMAIN_LIST) {
		value = qmi_tlv(m, length, 1, &size);
		if (value != NULL) {
			snprintf(wanted, sizeof(wanted), "%.*s", (int)(size < 63 ? size : 63), (const char *)value);
		}
		for (unsigned i = 0; i < servreg_maps; i++) {
			found += strcmp(servreg_map[i].service, wanted) == 0;
		}
		/* TLV 0x10: how many domains in all; 0x11: the table's revision; 0x12: the list, each a string with a
		 * byte of length, the instance (4 bytes), and the service data (a byte of validity, 4 bytes) */
		answer[at++] = 0x10;
		answer[at++] = 2;
		answer[at++] = 0;
		answer[at++] = (uint8_t)found;
		answer[at++] = (uint8_t)(found >> 8);
		answer[at++] = 0x11;
		answer[at++] = 2;
		answer[at++] = 0;
		answer[at++] = 1;
		answer[at++] = 0;
		if (found != 0) {
			unsigned list = at;

			answer[at++] = 0x12;
			at += 2;                        /* the length, filled in below */
			answer[at++] = (uint8_t)found;
			for (unsigned i = 0; i < servreg_maps && at + 64 < sizeof(answer); i++) {
				if (strcmp(servreg_map[i].service, wanted) != 0) {
					continue;
				}
				answer[at++] = (uint8_t)strlen(servreg_map[i].domain);
				memcpy(answer + at, servreg_map[i].domain, strlen(servreg_map[i].domain));
				at += (unsigned)strlen(servreg_map[i].domain);
				for (unsigned b = 0; b < 4; b++) {
					answer[at++] = (uint8_t)(servreg_map[i].instance >> (8 * b));
				}
				answer[at++] = 0;       /* no service data */
				at += 4;
			}
			answer[list + 1] = (uint8_t)(at - list - 3);
			answer[list + 2] = (uint8_t)((at - list - 3) >> 8);
		}
		printf("mpss: servreg: the modem asks where \"%s\" is: %u domain%s\n", printable(wanted, sizeof(wanted), wanted, sizeof(wanted)),
		    found, found == 1 ? "" : "s");
	} else if (message == SERVREG_PFR) {
		value = qmi_tlv(m, length, 1, &size);
		printf("mpss: servreg: the modem reports a failure of \"%s\"\n", printable(wanted, sizeof(wanted), value ? (const void *)value : "",
		    value ? size : 0));
	} else {
		printf("mpss: servreg: a request this does not know (%#x)\n", message);
		answer[10] = QMI_RESULT_FAILURE;
		answer[12] = QMI_ERR_MALFORMED;
	}
	answer[5] = (uint8_t)(at - 7);
	answer[6] = (uint8_t)((at - 7) >> 8);
	qrtr_send(servreg_port, node, port, answer, at);
}

/* ---- the IPA's QMI handshake with the modem (Linux's ipa_qmi.c) ------------------------------------- */

/*
 * The modem's IPA driver and the application processor's agree on the IPA's shared memory over
 * QMI before the modem uses the IPA: the application processor hosts service 0x31 instance 1 (the
 * modem registers for an indication there, 0x20, and says when its driver is up, 0x35), and asks
 * the modem's service 0x31 instance 2 to initialize its driver (0x21) with where the tables are in
 * the IPA's local memory -- the layout of IPA v4.11 (Linux: ipa_data-v4.11.c) --, then tells it
 * that all is complete (indication 0x22). Without this the modem's LTE downlink task dies on a
 * null pointer the moment the modem goes online (23 October: enl2_dl, three of three).
 */
#define IPA_QMI_SERVICE         0x31
#define IPA_HOST_INSTANCE       0x101           /* version 1, instance 1: ours */
#define IPA_MODEM_INSTANCE      0x201           /* version 1, instance 2: the modem's */
#define IPA_QMI_INDICATION_REGISTER 0x20
#define IPA_QMI_INIT_DRIVER     0x21
#define IPA_QMI_INIT_COMPLETE   0x22
#define IPA_QMI_INSTALL_FILTER_RULE 0x23
#define IPA_QMI_FILTER_INSTALLED_NOTIF 0x24
#define IPA_QMI_CONFIG          0x27
#define IPA_QMI_DRIVER_INIT_COMPLETE 0x35
#define QMI_INDICATION          4

static struct hakios_qrtr_port *ipa_client_port;
static uint32_t ipa_modem_node, ipa_modem_port;         /* the modem's IPA service; 0: not seen */
static uint32_t ipa_register_node, ipa_register_port;   /* who asked for the indication */
static bool ipa_indication_wanted, ipa_indication_sent, ipa_driver_ready, ipa_uc_ready, ipa_filters_answered, ipa_endp_desc_sent, ipa_filters_ex_sent;
static uint16_t ipa_transaction;

/*
 * Extra QMI IPA requests HyperOS/Android sends alongside INIT_DRIVER (from melvincarroz/ios-hyper 4dbb3f7):
 *  - 0x4e {01:1, 02:u32 6, 03:u32 0x1c, 04:u32 0x11} right after INIT_DRIVER succeeds
 *  - 0x37 (INSTALL_FILTER_RULE_EX): IPv4 multicast + IPv6 link-local/site-local/multicast rules for IMS PDN
 * Opt-out: modem_ipa_filters_off=1.
 */
#include "ipa_filter_android.h"

static void
ipa_send_request(uint16_t message, const uint8_t *tlvs, size_t length, const char *what)
{
	static uint8_t packet[7 + sizeof(ipa_filter_ex_android)];

	if (option("modem_ipa_filters_off") || ipa_client_port == NULL || ipa_modem_port == 0 || length > sizeof(packet) - 7) {
		return;
	}
	ipa_transaction = (uint16_t)(ipa_transaction + 1 == 0 ? 1 : ipa_transaction + 1);
	packet[0] = 0;
	packet[1] = (uint8_t)ipa_transaction;
	packet[2] = (uint8_t)(ipa_transaction >> 8);
	packet[3] = (uint8_t)message;
	packet[4] = (uint8_t)(message >> 8);
	packet[5] = (uint8_t)length;
	packet[6] = (uint8_t)(length >> 8);
	memcpy(packet + 7, tlvs, length);
	tell("mpss: ipa: %s (message %#x, %u bytes): %s\n", what, message, (unsigned)length,
	    qrtr_send(ipa_client_port, ipa_modem_node, ipa_modem_port, packet, 7 + length) == 0 ? "sent" : "NOT SENT");
}

static void
ipa_send_filters_ex(void)
{
	if (ipa_filters_ex_sent) {
		return;
	}
	ipa_filters_ex_sent = true;
	ipa_send_request(0x37, ipa_filter_ex_android, sizeof(ipa_filter_ex_android),
	    "Android filter rules (IPv6 link-local, multicast)");
}

static unsigned
qmi_put_u32(uint8_t *at, uint8_t type, uint32_t value)
{
	at[0] = type;
	at[1] = 4;
	at[2] = 0;
	for (unsigned b = 0; b < 4; b++) {
		at[3 + b] = (uint8_t)(value >> (8 * b));
	}
	return 7;
}

static unsigned
qmi_put_pair(uint8_t *at, uint8_t type, uint32_t first, uint32_t second)
{
	at[0] = type;
	at[1] = 8;
	at[2] = 0;
	for (unsigned b = 0; b < 4; b++) {
		at[3 + b] = (uint8_t)(first >> (8 * b));
		at[7 + b] = (uint8_t)(second >> (8 * b));
	}
	return 11;
}

/* A QMI message with only the result TLV: an answer (flags 2, the transaction echoed) or an indication (flags 4). */
static void
ipa_qmi_result(struct hakios_qrtr_port *from, uint32_t node, uint32_t port, uint8_t flags, uint16_t transaction, uint16_t message)
{
	uint8_t packet[14] = { flags, (uint8_t)transaction, (uint8_t)(transaction >> 8), (uint8_t)message, (uint8_t)(message >> 8), 7, 0,
			       2, 4, 0, 0, 0, 0, 0 };

	qrtr_send(from, node, port, packet, sizeof(packet));
}

static void
ipa_send_endp_desc(void)
{
	/*
	 * Live Garnet (SM7435, IPA v5.2) sends QMI_IPA ENDP_DESC_IND (0x003f, mlen=59) right after
	 * INSTALL_FILTER_RULE (0x23) and INIT_COMPLETE (0x22) to tell the modem about the AP's endpoints
	 * (ep_type=4, client types 0x03/0x0b/0x0a). Opt-out: modem_ipa_no_3f=1.
	 */
	static const uint8_t endp_desc_v5[] = {
		QMI_INDICATION, 0x01, 0x00, 0x3f, 0x00, 0x3b, 0x00,
		0x10, 0x31, 0x00, 0x03,
		0x04, 0x00, 0x00, 0x00, 0x03, 0x00, 0x00, 0x00, 0x11, 0x00, 0x00, 0x00, 0x02, 0x00, 0x00, 0x00,
		0x04, 0x00, 0x00, 0x00, 0x0b, 0x00, 0x00, 0x00, 0x18, 0x00, 0x00, 0x00, 0x02, 0x00, 0x00, 0x00,
		0x04, 0x00, 0x00, 0x00, 0x0a, 0x00, 0x00, 0x00, 0x03, 0x00, 0x00, 0x00, 0x02, 0x00, 0x00, 0x00,
		0x11, 0x04, 0x00, 0x03, 0x00, 0x00, 0x00
	};

	if (ipa_version < 50 || ipa_endp_desc_sent || !ipa_indication_sent || !ipa_uc_ready || !ipa_filters_answered ||
	    option("modem_ipa_no_3f") || ipa_host_port == NULL || ipa_register_port == 0) {
		return;
	}
	if (qrtr_send(ipa_host_port, ipa_register_node, ipa_register_port, endp_desc_v5, sizeof(endp_desc_v5)) == 0) {
		ipa_endp_desc_sent = true;
		tell("mpss: ipa: sent ENDP_DESC_IND (0x003f, 66 B) to modem node %u port %u\n", ipa_register_node, ipa_register_port);
	}
}

static void
ipa_init_complete(void)
{
	if (ipa_indication_wanted && !ipa_indication_sent && ipa_driver_ready) {
		ipa_qmi_result(ipa_host_port, ipa_register_node, ipa_register_port, QMI_INDICATION, 0, IPA_QMI_INIT_COMPLETE);
		ipa_indication_sent = true;
		tell("mpss: ipa: the modem is told that the IPA is all set up (indication %#x)\n", IPA_QMI_INIT_COMPLETE);
	}
	ipa_send_endp_desc();
	if (ipa_version >= 50 && ipa_indication_sent && ipa_uc_ready && ipa_filters_answered && ipa_endp_desc_sent) {
		/* Live Garnet Android ipacm sends QMI_IPA 0x37 unconditionally before jionet WDS START (not only IMS). */
		ipa_send_filters_ex();
	}
}

/* The modem's requests to our IPA service. From the link's thread. */
static void
ipa_host_receive(__unused void *context, uint32_t node, uint32_t port, const void *data, size_t length)
{
	const uint8_t *m = data;
	uint16_t message, transaction;

	if (length < 7 || m[0] != QMI_REQUEST) {
		return;
	}
	transaction = (uint16_t)(m[1] | m[2] << 8);
	message = (uint16_t)(m[3] | m[4] << 8);
	switch (message) {
	case IPA_QMI_INDICATION_REGISTER:
		ipa_qmi_result(ipa_host_port, node, port, QMI_RESPONSE, transaction, message);
		ipa_register_node = node;
		ipa_register_port = port;
		ipa_indication_wanted = true;
		printf("mpss: ipa: the modem registers for the IPA's indication (node %u port %u)\n", node, port);
		ipa_init_complete();
		break;
	case IPA_QMI_DRIVER_INIT_COMPLETE:
		ipa_qmi_result(ipa_host_port, node, port, QMI_RESPONSE, transaction, message);
		ipa_uc_ready = true;
		printf("mpss: ipa: the modem says its IPA driver is up\n");
		ipa_init_complete();
		break;
	case IPA_QMI_INSTALL_FILTER_RULE: {
		/*
		 * The modem's uplink filter rules, to be installed in the IPA by the application processor. Android
		 * answers with the rules' ids echoed (TLV 0x11: a count and the ids), which is what is done here; the
		 * rules themselves go nowhere yet. The rules come in TLV 0x15 as a count and that many structures of
		 * 173 bytes each on the wire (ipa_filter_spec_ex_type_v01 as ipa_qmi_service_v01.c encodes it: the
		 * arrays inside are of fixed length), the id at byte 168 of each (byte 163 in cycle 28 made the modem assert on the ids).
		 */
		uint16_t size = 0;
		const uint8_t *list = qmi_tlv(m, length, 0x15, &size);
		uint8_t answer[7 + 7 + 3 + 1 + 4 * 64];
		unsigned at = 7, count = list != NULL && size >= 1 ? list[0] : 0;

		if (list == NULL || size != 1 + count * 173 || count > 64) {
			ipa_qmi_result(ipa_host_port, node, port, QMI_RESPONSE, transaction, message);
			printf("mpss: ipa: the modem's filter rules (%u, %u bytes) are not of the shape this knows: answered with success alone\n",
			    count, size);
			break;
		}
		answer[0] = QMI_RESPONSE;
		answer[1] = (uint8_t)transaction;
		answer[2] = (uint8_t)(transaction >> 8);
		answer[3] = (uint8_t)message;
		answer[4] = (uint8_t)(message >> 8);
		answer[at++] = 2;                       /* the result: success */
		answer[at++] = 4;
		answer[at++] = 0;
		answer[at++] = 0;
		answer[at++] = 0;
		answer[at++] = 0;
		answer[at++] = 0;
		answer[at++] = 0x11;                    /* the ids */
		answer[at++] = (uint8_t)(1 + 4 * count);
		answer[at++] = (uint8_t)((1 + 4 * count) >> 8);
		answer[at++] = (uint8_t)count;
		for (unsigned r = 0; r < count; r++) {
			const uint8_t *rp = list + 1 + r * 173;
			uint32_t ip_t, act, rt_i, mux_i, rid;

			memcpy(&ip_t, rp + 0, 4);
			memcpy(&act, rp + 154, 4);
			memcpy(&rt_i, rp + 159, 4);
			memcpy(&mux_i, rp + 164, 4);
			memcpy(&rid, rp + 168, 4);
			printf("mpss: ipa:   0x23 rule[%u]: ip=%u act=%u rt=%u(%u) mux=%u(%u) id=%#x\n",
			    r, ip_t, act, rt_i, rp[158], mux_i, rp[163], rid);
			memcpy(answer + at, rp + 168, 4);   /* ip_type 4, filter_rule 150, action 4, valid 1, route index 4, valid 1, mux id 4 */
			at += 4;
		}
		answer[5] = (uint8_t)(at - 7);
		answer[6] = (uint8_t)((at - 7) >> 8);
		qrtr_send(ipa_host_port, node, port, answer, at);
		printf("mpss: ipa: the modem's %u filter rules taken (not installed), their ids answered\n", count);
		ipa_filters_answered = true;
		ipa_init_complete();
		break;
	}
	case IPA_QMI_FILTER_INSTALLED_NOTIF: {
		char hex[3 * 32 + 1];
		unsigned hn = 0;

		ipa_qmi_result(ipa_host_port, node, port, QMI_RESPONSE, transaction, message);
		for (size_t i = 0; i < length && i < 32 && hn + 4 < sizeof(hex); i++) {
			hn += (unsigned)snprintf(hex + hn, sizeof(hex) - hn, "%s%02x", i ? " " : "", m[i]);
		}
		tell("mpss: ipa: filters installed (0x24, %u B): %s%s\n", (unsigned)length, hex, length > 32 ? " ..." : "");
		break;
	}
	case IPA_QMI_CONFIG:
	default:
		/*
		 * After the handshake the modem asks for the IPA's configuration (0x27), has its uplink filter rules
		 * installed (0x23) and tells that they are (0x24) -- Android's driver answers each with success and
		 * little else. Everything it asks is answered so here (the filter rules are not programmed: there is
		 * no data path yet).
		 */
		ipa_qmi_result(ipa_host_port, node, port, QMI_RESPONSE, transaction, message);
		printf("mpss: ipa: the modem's request %#x (%s) answered with success\n", message,
		    message == IPA_QMI_CONFIG ? "configuration" : message == IPA_QMI_INSTALL_FILTER_RULE ? "install filter rules" :
		    "not known here");
		break;
	}
}

/* The modem's answer to our INIT_DRIVER. From the link's thread. */
static void
ipa_client_receive(__unused void *context, uint32_t node, uint32_t port, const void *data, size_t length)
{
	const uint8_t *m = data;
	uint16_t size = 0;
	const uint8_t *value;

	/* every datagram on this port is shown: on 24 October the modem's answer was waited for in vain, if it came at all */
	printf("mpss: ipa: from node %u port %u, %u bytes:", node, port, (unsigned)length);
	for (size_t i = 0; i < length && i < 24; i++) {
		printf(" %02x", m[i]);
	}
	printf("%s\n", length > 24 ? " ..." : "");
	if (length < 7 || m[0] != QMI_RESPONSE || node != ipa_modem_node || port != ipa_modem_port) {
		return;
	}
	/*
	 * (the answer to the INIT_DRIVER sent last, by its transaction -- as dms_receive() counts its own: a late answer to
	 * one sent before, to a service of the modem's that has gone and come back since, is not this one's)
	 */
	value = qmi_tlv(m, length, 2, &size);
	if (((m[3] | m[4] << 8) == 0x37 || (m[3] | m[4] << 8) == 0x4e) && value != NULL && size == 4) {
		tell("mpss: ipa: the modem answers %#x: result %u, error %u\n", m[3] | m[4] << 8, value[0] | value[1] << 8,
		    value[2] | value[3] << 8);
		if ((m[3] | m[4] << 8) == 0x37) {
			ipa_status("post-0x37");
		}
		return;
	}
	if ((m[3] | m[4] << 8) == IPA_QMI_INIT_DRIVER && (uint16_t)(m[1] | m[2] << 8) == ipa_transaction && value != NULL && size == 4) {
		uint16_t result = (uint16_t)(value[0] | value[1] << 8), error = (uint16_t)(value[2] | value[3] << 8);

		tell("mpss: ipa: the modem %s our INIT_DRIVER (result %u, error %u)\n", result == 0 ? "ACCEPTS" : "REFUSES", result, error);
		ipa_status("post-init");
		ipa_driver_ready = result == 0;
		ipa_init_complete();
		if (result == 0 && option("modem_ipa_4e")) {
			static const uint8_t android_4e[] = { 0x01, 1, 0, 1, 0x02, 4, 0, 6, 0, 0, 0, 0x03, 4, 0, 0x1c, 0, 0, 0,
				0x04, 4, 0, 0x11, 0, 0, 0 };

			ipa_send_request(0x4e, android_4e, sizeof(android_4e), "Android 0x4e after INIT_DRIVER");
		}
	}
}

/* The IPA's local memory as IPA v4.11 or v5.2 lays it out (Linux: ipa_data-v4.11.c / ipa_data-v5.2.c), told to the modem. */
static void
ipa_init_driver(void)
{
	const bool v5 = ipa_version >= 50;
	uint8_t packet[240];
	unsigned at = 7;
	uint32_t routes = v5 ? 11u : 8u;        /* the route tables' entries the modem may use: indices 0..7 (v4.11) or 0..10 (v5.2); modem_ipa_routes=N */
	const uint32_t o = ipa_mem_offset;

	PE_parse_boot_argn("modem_ipa_routes", &routes, sizeof(routes));

	ipa_transaction = (uint16_t)(ipa_transaction + 1 == 0 ? 1 : ipa_transaction + 1);
	packet[0] = QMI_REQUEST;
	packet[1] = (uint8_t)ipa_transaction;
	packet[2] = (uint8_t)(ipa_transaction >> 8);
	packet[3] = IPA_QMI_INIT_DRIVER;
	packet[4] = 0;
	at += qmi_put_u32(packet + at, 0x10, 3);                                /* platform: 3 = MSM Android (Android's log: "platform_type 3"; 1 is a data card) */
	at += qmi_put_pair(packet + at, 0x11, o + (v5 ? 0x0708u : 0x0688u), o + (v5 ? 0x0708u : 0x0688u) + 0x0240u - 1); /* the modem's headers */
	at += qmi_put_pair(packet + at, 0x12, o + (v5 ? 0x0528u : 0x0508u), routes - 1); /* IPv4 routes */
	at += qmi_put_pair(packet + at, 0x13, o + (v5 ? 0x0668u : 0x0608u), routes - 1); /* IPv6 routes */
	at += qmi_put_u32(packet + at, 0x14, o + 0x0308u);                      /* IPv4 filters */
	at += qmi_put_u32(packet + at, 0x15, o + 0x0408u);                      /* IPv6 filters */
	at += qmi_put_pair(packet + at, 0x16, o + (v5 ? 0x2898u : 0x27d8u), v5 ? 0x0d48u : 0x0800u); /* the modem's own region */
	at += qmi_put_u32(packet + at, 0x17, v5 ? 18u : 16u);                   /* our endpoint for its control messages (AP_MODEM_RX) */
	{
		/*
		 * TLV 0x18 is "is_ssr_bootup" to Android's driver (skip_uc_load to Linux's): whether the modem is
		 * being restarted with the IPA's microcontroller already loaded. Android leaves it out on the first
		 * boot (its log: "is_ssr_bootup 0", not sent), and the modem then loads the microcontroller itself
		 * (its "booted" events follow the answer). Sent as 1 with modem_ipa_skip_uc=1 only.
		 */
		uint32_t skip = 0;

		PE_parse_boot_argn("modem_ipa_skip_uc", &skip, sizeof(skip));
		if (skip != 0) {
			packet[at++] = 0x18;
			packet[at++] = 1;
			packet[at++] = 0;
			packet[at++] = 1;
		}
	}
	at += qmi_put_pair(packet + at, 0x19, o + (v5 ? 0x0b40u : 0x0ad0u), o + (v5 ? 0x0b40u : 0x0ad0u) + (v5 ? 0x0b20u : 0x0ac0u) - 1); /* the modem's processing contexts */
	at += qmi_put_pair(packet + at, 0x1b, o + 0x0488u, routes - 1);         /* hashed IPv4 routes */
	at += qmi_put_pair(packet + at, 0x1c, o + (v5 ? 0x05c8u : 0x0588u), routes - 1); /* hashed IPv6 routes */
	at += qmi_put_u32(packet + at, 0x1d, o + 0x0288u);                      /* hashed IPv4 filters */
	at += qmi_put_u32(packet + at, 0x1e, o + 0x0388u);                      /* hashed IPv6 filters */
	at += qmi_put_u32(packet + at, 0x1f, o + (v5 ? 0x1868u : 0x1d00u));     /* the modem's quota statistics */
	at += qmi_put_u32(packet + at, 0x20, v5 ? 0x60u : 0x30u);
	/* Live Garnet ipam.ko (hak22:10.067) sends 0x21=0, 0x22=0 on IPA v5.2; opt-in modem_ipa_drop_stats=1 restores old offset. */
	if (v5 && !option("modem_ipa_drop_stats")) {
		at += qmi_put_u32(packet + at, 0x21, 0u);
		at += qmi_put_u32(packet + at, 0x22, 0u);
	} else {
		at += qmi_put_u32(packet + at, 0x21, o + (v5 ? 0x2870u : 0x27b0u));     /* drop statistics */
		at += qmi_put_u32(packet + at, 0x22, 0x20u);
	}
	if (v5 && !option("modem_ipa_no_ext_tlv")) {
		/*
		 * Verified against live Garnet Android ipc_ipa.log:1127.208263-208267:
		 * hw_filter_start_address=7376 (0x1cd0), hw_filter_stats_size=832 (0x0340 = 52 * 16 B),
		 * hw_filter_stats_start_index=128 (range 128..179).
		 */
		const uint32_t fnr_off = o + 0x1cd0u, fnr_sz = 0x0340u;
		const uint8_t fnr_first = 128u, fnr_last = (uint8_t)(128u + (fnr_sz / 16u) - 1u);

		packet[at++] = 0x23;
		packet[at++] = 10;
		packet[at++] = 0;
		for (unsigned b = 0; b < 4; b++) {
			packet[at++] = (uint8_t)(fnr_off >> (8 * b));
		}
		for (unsigned b = 0; b < 4; b++) {
			packet[at++] = (uint8_t)(fnr_sz >> (8 * b));
		}
		packet[at++] = fnr_first;
		packet[at++] = fnr_last;
		at += qmi_put_pair(packet + at, 0x24, 0, ipa_smem_size);
		/*
		 * Verified from live Garnet untruncated QRTR wire trace (617.9846, 2026-12-28):
		 * Android sends TLV 0x25 = { 0x80a351d8, 0x800 }, where 0x80a351d8 is the exact
		 * physical address of SMEM item 497 (pre-25 log: 0x80a31000 + 0x41c8 + 0x10).
		 * Opt-out: modem_ipa_tlv25_zero=1 sends { 0, 0 }.
		 */
		{
			uint32_t ipa497_sz = 0, ipa497_off = smem_item(497, &ipa497_sz);
			uint32_t t25_addr = 0u, t25_sz = 0u;

			if (!option("modem_ipa_tlv25_zero") && ipa497_off != 0 && ipa497_sz >= 0x800u) {
				t25_addr = smem_phys + ipa497_off;
				t25_sz = 0x800u;
			}
			tell("mpss: ipa: INIT_DRIVER TLV 0x25: addr=%#x size=%#x (item497 off=%#x sz=%#x)\n",
			    t25_addr, t25_sz, ipa497_off, ipa497_sz);
			at += qmi_put_pair(packet + at, 0x25, t25_addr, t25_sz);
		}
	}
	packet[5] = (uint8_t)(at - 7);
	packet[6] = (uint8_t)((at - 7) >> 8);
	printf("mpss: ipa: about to ask the modem's IPA driver (node %u port %u) to initialize with the IPA's memory layout (%u bytes, "
	    "offset %#x)\n", ipa_modem_node, ipa_modem_port, at, o);
	if (qrtr_send(ipa_client_port, ipa_modem_node, ipa_modem_port, packet, at) != 0) {
		printf("mpss: ipa: INIT_DRIVER not sent\n");
	}
	if (!option("modem_ipa_no_probe")) {
		/*
		 * A probe: a request of a message the service has no handler for. A QMI service answers it with an
		 * error (invalid message id) at once -- or, if the modem's IPA driver is stuck before its service's
		 * loop, not at all. Whether anything comes back tells which (24 October: INIT_DRIVER got no answer).
		 */
		uint8_t probe[7] = { QMI_REQUEST, 0x7e, 0x00, 0xff, 0x7f, 0, 0 };

		if (qrtr_send(ipa_client_port, ipa_modem_node, ipa_modem_port, probe, sizeof(probe)) == 0) {
			printf("mpss: ipa: a probe sent to the modem's IPA service too (message 0x7fff, transaction 0x7e): an error back means it listens\n");
		}
	}
}

static void
ipa_client_server(__unused void *context, bool arrived, uint32_t service, __unused uint32_t version, uint32_t instance, uint32_t node,
    uint32_t port)
{
	if (service != IPA_QMI_SERVICE || instance != 2) {
		return;
	}
	if (arrived) {
		ipa_modem_node = node;
		ipa_modem_port = port;
		/* (a new INIT_DRIVER, and its answer and the indication after it, this service's: none of the last one's kept) */
		ipa_driver_ready = ipa_indication_sent = ipa_filters_answered = ipa_endp_desc_sent = ipa_filters_ex_sent = false;
		ipa_init_driver();
	} else {
		ipa_modem_node = ipa_modem_port = 0;
		ipa_driver_ready = ipa_indication_sent = ipa_indication_wanted = ipa_filters_answered = ipa_endp_desc_sent = ipa_filters_ex_sent = false;
	}
}

static bool
ipa_qmi_start(void)
{
	if (option("modem_no_ipa_qmi")) {
		return false;
	}
	if (ipa_host_port == NULL) {
		ipa_host_port = qrtr_open(ipa_host_receive, NULL, NULL);
	}
	if (ipa_client_port == NULL) {
		ipa_client_port = qrtr_open(ipa_client_receive, ipa_client_server, NULL);
		if (ipa_client_port != NULL) {
			qrtr_lookup(ipa_client_port, IPA_QMI_SERVICE, 1, 2);
		}
	}
	ipa_driver_ready = ipa_indication_sent = ipa_indication_wanted = ipa_uc_ready = ipa_endp_desc_sent = false;
	return ipa_host_port != NULL && ipa_client_port != NULL;
}

static void
ipa_qmi_stop(void)
{
	if (ipa_host_port != NULL) {
		qrtr_close(ipa_host_port);
		ipa_host_port = NULL;
	}
	if (ipa_client_port != NULL) {
		qrtr_close(ipa_client_port);
		ipa_client_port = NULL;
	}
	ipa_modem_node = ipa_modem_port = 0;
}

/* ---- step 8: GLINK's queues, looked at -------------------------------------------------------------- */

static bool
step_queues(void)
{
	struct glink_message message;
	uint32_t head, tail;

	announce("find GLINK's descriptor and the two queues, and read what the modem has put into its own");
	if (!glink_find()) {
		printf("mpss: %u: GLINK's items are not all there, or not of a shape this knows (descriptor %#x, ours %#x of %u bytes, "
		    "the DSP's %#x of %u)\n", step, glink.descriptor, glink.ours, glink.ours_size, glink.theirs, glink.theirs_size);
		return false;
	}
	head = smem_word(glink.descriptor + GLINK_THEIR_HEAD);
	tail = smem_word(glink.descriptor + GLINK_THEIR_TAIL);
	printf("mpss: %u: our queue: %u bytes at %#x, written to %#x, read by the DSP to %#x; the DSP's: %u bytes at %#x, written "
	    "to %#x, read by us to %#x\n", step, glink.ours_size, smem_phys + glink.ours, smem_word(glink.descriptor + GLINK_OUR_HEAD),
	    smem_word(glink.descriptor + GLINK_OUR_TAIL), glink.theirs_size, smem_phys + glink.theirs, head, tail);
	for (uint32_t at = 0, shown = 0; at + sizeof(message) <= head && head < glink.theirs_size && tail == 0 && shown < 8; shown++) {
		char name[33] = "";
		uint32_t length = sizeof(message);

		glink_peek(&message, at, sizeof(message));
		if (message.command == GLINK_OPEN) {
			glink_peek(name, at + 8, message.param2 < 32 ? message.param2 : 32);
			length += message.param2;
		}
		printf("mpss: %u:   in the DSP's queue at %#x: %s %u %#x %s\n", step, at, glink_name(message.command), message.param1,
		    message.param2, name);
		if (message.command != GLINK_VERSION && message.command != GLINK_OPEN) {
			break;
		}
		at += (length + 7) & ~7u;
	}
	return true;
}

/* ---- step 9: GLINK, spoken -------------------------------------------------------------------------- */

static void
diag9_poll_line(unsigned ms, uint32_t part, uint32_t cacheline)
{
	struct smem_partition header;
	struct smem_item found[64];
	uint32_t lock_val = 0xffffffffu, free_bytes = 0, items = 0;
	uint32_t their_head = smem_word(glink.descriptor + GLINK_THEIR_HEAD);
	uint32_t our_tail = smem_word(glink.descriptor + GLINK_OUR_TAIL);
	uint32_t sz421 = 0, at421 = smem_item(ITEM_CRASH_REASON, &sz421);
	char text421[96];

	need(&smem_lock);
	lock_val = rd(smem_lock.base + LOCK_OWNER);
	if (part != 0 && smem_peek(part, &header, sizeof(header))) {
		if (header.free_cached >= header.free_uncached) {
			free_bytes = header.free_cached - header.free_uncached;
		}
		items = smem_items(part, cacheline, found, 64);
	}
	if (at421 != 0 && sz421 != 0) {
		bzero(text421, sizeof(text421));
		smem_peek(at421, text421, sz421 < sizeof(text421) - 1 ? sz421 : sizeof(text421) - 1);
		printable(text421, sizeof(text421), text421, sizeof(text421));
		printf("mpss: %u: poll +%ums: lock=%#x items=%u free=%#x their_head=%u our_tail=%u item421=present(%uB:\"%s\")\n",
		    step, ms, lock_val, items, free_bytes, their_head, our_tail, sz421, text421);
	} else {
		printf("mpss: %u: poll +%ums: lock=%#x items=%u free=%#x their_head=%u our_tail=%u item421=absent\n",
		    step, ms, lock_val, items, free_bytes, their_head, our_tail);
	}
}

static bool
step_link(void)
{
	thread_t thread;
	uint64_t began;
	uint32_t wait_seconds = 5, features = GLINK_INTENT_REUSE;
	uint32_t next_ring_ms = 500;
	uint32_t poll_cl = 0, poll_sz = 0, poll_part = smem_partition(SMEM_US, SMEM_MPSS, &poll_cl, &poll_sz);
	unsigned rings = 0;

	if (!dsp_started || glink.descriptor == 0) {
		return false;
	}
	if (PE_parse_boot_argn("modem_glink_wait", &wait_seconds, sizeof(wait_seconds))) {
		if (wait_seconds < 1 || wait_seconds > 60) {
			wait_seconds = 5;
		}
	}
	if (PE_parse_boot_argn("modem_glink_features", &features, sizeof(features))) {
		printf("mpss: %u: using boot-arg modem_glink_features=%#x\n", step, features);
	}
	announce("take up GLINK with the modem: our version, then whatever its messages call for; a thread of ours listens "
	    "from here on, every millisecond");
	snprintf(last_write, sizeof(last_write), "step %u took up GLINK", step);
	if (!rmtfs_start()) {
		printf("mpss: %u: no port for the modem's file systems\n", step);
	}
	lck_mtx_lock(&glink_lock);
	glink.features = features;
	last_glink_features = features;
	glink.agreed = glink.broken = false;
	glink.said = glink.heard = 0;
	for (unsigned c = 0; c < CHANNELS; c++) {
		struct glink_channel *channel = &glink.channel[c];

		channel->asked = channel->acknowledged = channel->open = false;
		channel->theirs = channel->our_intent_count = channel->openings = 0;
		bzero(channel->their_intents, sizeof(channel->their_intents));
	}
	bzero(glink.others, sizeof(glink.others));
	glink.pending_first = glink.pending_count = 0;  /* (nothing of the last link's said on this one) */
	glink.trace = 60;
	glink.up = true;
	qrtr_hellos = qrtr_in = qrtr_out = qrtr_lookups = qrtr_hello_answered = 0;
	doorbell.since = began = now_us();
	glink_say(GLINK_VERSION, GLINK_VERSION_1, glink.features, NULL, 0);
	lck_mtx_unlock(&glink_lock);
	link_wanted = link_runs = true;
	if (kernel_thread_start(link_thread, NULL, &thread) != KERN_SUCCESS) {
		link_wanted = link_runs = false;
		printf("mpss: %u: no thread\n", step);
		return false;
	}
	link_thread_is = thread;
	thread_deallocate(thread);
	for (unsigned ms = 0; ms < wait_seconds * 1000 && !glink.channel[CHANNEL_QRTR].open && !glink.broken; ms++) {
		if (!glink.agreed && ms == next_ring_ms && rings < 3) {
			uint32_t our_tail = smem_word(glink.descriptor + GLINK_OUR_TAIL);
			uint32_t our_head = smem_word(glink.descriptor + GLINK_OUR_HEAD);

			if (our_tail != our_head) {
				settle();
				wr(ipcc.base + IPCC_SEND, IPCC_MPSS << 16 | IPCC_GLINK);
				if (rings == 1) {
					wr(ipcc.base + IPCC_SEND, IPCC_MPSS << 16 | IPCC_SMP2P);
				}
				printf("mpss: %u: +%u ms: modem has not drained TX (our_tail=%u our_head=%u), re-ringing IPCC GLINK%s\n",
				    step, ms, our_tail, our_head, rings == 1 ? "+SMP2P" : "");
			}
			rings++;
			next_ring_ms = rings == 1 ? 1500 : 3000;
		}
		if (ms > 0 && (ms % 1000) == 0) {
			diag9_poll_line(ms, poll_part, poll_cl);
		}
		sleep_ms(1);
	}
	sleep_ms(50);
	diag9_poll_line((unsigned)((now_us() - began) / 1000), poll_part, poll_cl);
	printf("mpss: %u: %llu ms after our version: versions %s (features %#x); the channel \"IPCRTR\" is %s; the modem also "
	    "opened \"%s\" \"%s\" \"%s\" \"%s\"\n", step, (now_us() - began) / 1000, glink.agreed ? "agreed" : "NOT AGREED", glink.features,
	    glink.channel[CHANNEL_QRTR].open ? "OPEN" : "NOT OPEN", glink.others[0], glink.others[1], glink.others[2], glink.others[3]);
	if (!glink.channel[CHANNEL_QRTR].open) {
		struct smp2p words, ours;
		uint32_t state = dsp_words(&words) ? dsp_state(&words) : 0xffffffffu;
		uint32_t txw[16] = { 0 }, rxw[16] = { 0 }, dw[8] = { 0 }, fw[4] = { 0 };
		uint32_t fsz = 0, fat = smem_item(497, &fsz);
		uint32_t ssz = 0, sat = smem_item(ITEM_SMP2P_THEIRS, &ssz);
		uint32_t sw[8] = { 0 }, lock_val = 0xffffffffu;

		(void)smem_peek(glink.descriptor, dw, sizeof(dw));
		(void)smem_peek(glink.ours, txw, sizeof(txw));
		(void)smem_peek(glink.theirs, rxw, sizeof(rxw));
		if (fat != 0 && fsz >= 16) {
			(void)smem_peek(fat, fw, sizeof(fw));
		}
		if (sat != 0 && ssz >= 32) {
			(void)smem_peek(sat, sw, sizeof(sw));
		}
		need(&smem_lock);
		if (smem_lock.base != 0) {
			lock_val = rd(smem_lock.base + LOCK_OWNER);
		}
		printf("mpss: %u: diag9: our_tail=%u our_head=%u their_tail=%u their_head=%u w4..7=%#x/%#x/%#x/%#x said=%u heard=%u rings=%u "
		    "slave-kernel=%#x lock=%#x ipcc_rx=%#x ipcc_hdr=%#x/%#x/%#x glink_db=%u smp2p_db=%u aop_db=%u other_db=%u/%#x wdog=%u\n", step,
		    dw[0], dw[1], dw[2], dw[3], dw[4], dw[5], dw[6], dw[7],
		    glink.said, glink.heard, rings, state, lock_val, rd(ipcc.base + IPCC_RECEIVED),
		    rd(ipcc.base + 0x00), rd(ipcc.base + 0x04), rd(ipcc.base + 0x08),
		    doorbell.glink, doorbell.smp2p, doorbell.aop, doorbell.other, doorbell.first_other, wdog_barks);
		printf("mpss: %u: diag9-addrs: smem=%#x(va=%#llx) desc=%#x ours479=%#x(%u) theirs480=%#x(%u) mpss=%#x rmtfs=%#llx ipa_fw=%#x pend=%u/%u ch=%u/%u/%u/i%u:%u kr=%u xo=%u bw=%u ce0=%u i497=%u nav=%u prev=%u ab=%u gf=%#x\n",
		    step, smem_phys, (unsigned long long)(uintptr_t)smem, smem_phys + glink.descriptor,
		    smem_phys + glink.ours, glink.ours_size, smem_phys + glink.theirs, glink.theirs_size,
		    mpss_memory, (unsigned long long)rmtfs_buffer_pa, ipa_loaded ? ipa_fw_memory : 0u,
		    glink.pending_count, glink.pending_lost,
		    glink.channel[CHANNEL_QRTR].asked, glink.channel[CHANNEL_QRTR].acknowledged,
		    glink.channel[CHANNEL_QRTR].open, glink.channel[CHANNEL_QRTR].our_intent_count,
		    glink.channel[CHANNEL_QRTR].theirs,
		    last_keep_rails, xo_asked ? 1u : 0u, rproc_bw_asked ? 1u : 0u, ce0_asked ? 1u : 0u,
		    last_ipa_item_state, last_rmtfs_dests, last_prevote_used ? 1u : 0u, last_ab_used ? 1u : 0u,
		    last_glink_features);
		printf("mpss: %u: diag9-tx479: %08x %08x %08x %08x %08x %08x %08x %08x | %08x %08x %08x %08x %08x %08x %08x %08x\n", step,
		    txw[0], txw[1], txw[2], txw[3], txw[4], txw[5], txw[6], txw[7],
		    txw[8], txw[9], txw[10], txw[11], txw[12], txw[13], txw[14], txw[15]);
		printf("mpss: %u: diag9-rx480: %08x %08x %08x %08x %08x %08x %08x %08x | %08x %08x %08x %08x %08x %08x %08x %08x\n", step,
		    rxw[0], rxw[1], rxw[2], rxw[3], rxw[4], rxw[5], rxw[6], rxw[7],
		    rxw[8], rxw[9], rxw[10], rxw[11], rxw[12], rxw[13], rxw[14], rxw[15]);
		if (our_item != 0 && smem_peek(our_item, &ours, sizeof(ours))) {
			show_words("diag9-428", &ours);
		}
		if (dsp_words(&words)) {
			show_words("diag9-435", &words);
		}
		diag_smp2p_nonzero("9", ITEM_SMP2P_OURS);
		diag_smp2p_nonzero("9", ITEM_SMP2P_THEIRS);
		printf("mpss: %u: diag9-435/497: cnt=%#x flags=%#x ft=%08x/%08x/%08x/%08x\n", step,
		    sw[3], sw[4], fw[0], fw[1], fw[2], fw[3]);
		if (fat != 0 && fsz >= 4) {
			uint32_t nz_count = 0;
			char nz_list[240];
			int npos = 0;

			nz_list[0] = 0;
			for (uint32_t off = 0; off + 4 <= fsz; off += 4) {
				uint32_t w = smem_word(fat + off);

				if (w != 0) {
					if (nz_count < 16 && npos < (int)sizeof(nz_list) - 24) {
						npos += snprintf(nz_list + npos, sizeof(nz_list) - (size_t)npos, " +%#x:%#x", off, w);
					}
					nz_count++;
				}
			}
			printf("mpss: %u: diag9-497-nz: count=%u (size=%u)%s\n", step, nz_count, fsz, nz_list);
		}
		if (ipa_loaded) {
			uint32_t sr[16];
			const bool v5 = ipa_version >= 50;

			ipa_space_faults("step9");
			ipa_status("step9");
			need(&ipa_regs);
			need(&ipa_sram);
			printf("mpss: 9: diag9-ipa-regs: 00=%#x cfg=%#x rt=%#x sh=%#x qsb=%#x/%#x ctx=%#x idle=%#x qt=%#x xo=%#x pul=%#x\n",
			    rd(ipa_regs.base + 0x00),
			    rd(ipa_regs.base + (v5 ? 0x2cu : IPA_COMP_CFG)),
			    rd(ipa_regs.base + (v5 ? 0x38u : IPA_ROUTE)),
			    rd(ipa_regs.base + (v5 ? 0x40u : 0x54u)),
			    rd(ipa_regs.base + (v5 ? 0x54u : IPA_QSB_MAX_WRITES)),
			    rd(ipa_regs.base + (v5 ? 0x58u : IPA_QSB_MAX_READS)),
			    rd(ipa_regs.base + (v5 ? 0x478u : 0x1e8u)),
			    rd(ipa_regs.base + (v5 ? 0x4a8u : IPA_IDLE_INDICATION_CFG)),
			    rd(ipa_regs.base + (v5 ? 0x4acu : IPA_QTIME_TIMESTAMP_CFG)),
			    rd(ipa_regs.base + (v5 ? 0x4b0u : IPA_TIMERS_XO_CLK_DIV_CFG)),
			    rd(ipa_regs.base + (v5 ? 0x4b4u : IPA_TIMERS_PULSE_GRAN_CFG)));
			for (unsigned i = 0; i < 16; i++) {
				sr[i] = rd(ipa_sram.base + i * 4);
			}
			printf("mpss: 9: diag9-ipa-sram: %08x %08x %08x %08x %08x %08x %08x %08x | %08x %08x %08x %08x %08x %08x %08x %08x\n",
			    sr[0], sr[1], sr[2], sr[3], sr[4], sr[5], sr[6], sr[7],
			    sr[8], sr[9], sr[10], sr[11], sr[12], sr[13], sr[14], sr[15]);
		}
		diag_smem_toc_and_items("9");
		diag_cmd_db_levels();
		diag_step_timings("9");
		diag_mmio_opt_in("9");
		show_crash_reason();
	}
	return glink.channel[CHANNEL_QRTR].open;
}

/* ---- step 10: QRTR ---------------------------------------------------------------------------------- */

static bool
step_qrtr(void)
{
	unsigned services = 0;

	if (!glink.channel[CHANNEL_QRTR].open) {
		return false;
	}
	PE_parse_boot_argn("modem_listen", &listen_seconds, sizeof(listen_seconds));
	announce("listen to QRTR on the channel: the DSP's hello (answered from the link's thread), and the services it tells of");
	for (unsigned ms = 0; ms < listen_seconds * 1000; ms++) {
		sleep_ms(1);
	}
	for (unsigned i = 0; i < sizeof(qrtr_servers) / sizeof(qrtr_servers[0]); i++) {
		services += qrtr_servers[i].there;
	}
	printf("mpss: %u: after %u s: %s; the DSP is node %u and has told of %u services; it looked for %u of ours; QRTR received %u "
	    "and sent %u datagrams\n", step, listen_seconds, qrtr_hellos ? "HELLO BOTH WAYS" : "NO HELLO FROM THE DSP", qrtr_peer,
	    services, qrtr_lookups, qrtr_in, qrtr_out);
	return qrtr_hellos != 0;
}

/* ---- step 11: the modem's services: online, and what the network says ------------------------------ */

/*
 * QMI, by hand: a message is a byte of flags (0 a request, 2 an answer, 4 a notice), a transaction
 * of two bytes, the message's number and the length of what follows, then TLVs (a type, a length
 * of two bytes, the value). The device management service (DMS, 2) is asked to put the modem
 * online -- message 0x2e, TLV 1 = 0 --: it starts in low power and stays there until somebody
 * does, which on Android is the RIL's first act. The network access service (NAS, 3) is then
 * asked, by board/nas.c, for the serving system (0x24: registered or not) and the signal (0x4f:
 * dBm, per radio); both are answers to questions, asked every second here and every two seconds
 * afterwards (modem=1), since no indication is asked for. What comes back is the kernel's to show:
 * sysctl kern.hakios.cellular_up, _registered, _bars, _dbm, _radio.
 */
#define QMI_DMS                 2
#define QMI_NAS                 3
#define DMS_SET_OPERATING_MODE  0x002e
#define DMS_GET_OPERATING_MODE  0x002d
#define DMS_ONLINE              0
#define DMS_LOW_POWER           1
#define MODE_DATA_OFF           1
#define MODE_AIRPLANE           2

static struct hakios_nas_client nas;
static bool nas_opened;
static struct hakios_loc_client loc;      /* the modem's GNSS (QMI LOC), opened beside NAS; see gnss_advance() */
static bool loc_opened;
static void loc_changed(void *context, const struct hakios_loc_state *state);
static struct hakios_qrtr_port *dms_port;
static uint32_t dms_node, dms_port_number;      /* where DMS is; 0: not seen */
static volatile uint32_t dms_answers;
static volatile uint32_t dms_result, dms_error;
static uint16_t dms_transaction;
static uint32_t dms_waited_message;      /* the message whose answer dms_set_mode() waits for */
static int cellular_up, cellular_registered, cellular_bars, cellular_dbm, cellular_radio;
static int cellular_mcc, cellular_mnc, cellular_no_service = 1, cellular_voice_sim = 1, cellular_5g_mode;
static int fallback_mcc, fallback_mnc;          /* parsed from NAS 0x4d TLV 0x4b when NAS 0x24 omits TLV 0x10 */
static volatile int cellular_mode, cellular_mode_applied, voice_dials;
static char cellular_operator[40];               /* "MCC MNC name" of the serving network; "" when none */
static char cellular_ip[20], cellular_gateway[20], cellular_dns[44];  /* the data session's addresses; "" until it is up */
static char cellular_ip6[48], cellular_dns6[98];                       /* the IPv6 data session's address and DNS servers */
static char cellular_iccid[32], cellular_imei[24], cellular_fw[48];
static int cellular_data, cellular_mtu;         /* 1 once the data session is up */
static uint32_t nas_polls, nas_changes;

SYSCTL_DECL(_kern_hakios);
SYSCTL_INT(_kern_hakios, OID_AUTO, cellular_up, CTLFLAG_RD | CTLFLAG_LOCKED, &cellular_up, 0,
    "the modem runs and its network access service answers");
SYSCTL_INT(_kern_hakios, OID_AUTO, cellular_registered, CTLFLAG_RD | CTLFLAG_LOCKED, &cellular_registered, 0,
    "registered with a network");
SYSCTL_INT(_kern_hakios, OID_AUTO, cellular_bars, CTLFLAG_RD | CTLFLAG_LOCKED, &cellular_bars, 0, "signal, 0 to 4 bars");
SYSCTL_STRING(_kern_hakios, OID_AUTO, cellular_operator, CTLFLAG_RD | CTLFLAG_LOCKED, cellular_operator, 0,
    "the serving network: its name as the modem gives it; empty when none");
SYSCTL_INT(_kern_hakios, OID_AUTO, cellular_data, CTLFLAG_RD | CTLFLAG_LOCKED, &cellular_data, 0, "1: the data session is up");
SYSCTL_INT(_kern_hakios, OID_AUTO, cellular_mtu, CTLFLAG_RD | CTLFLAG_LOCKED, &cellular_mtu, 0, "the data session's MTU");
SYSCTL_STRING(_kern_hakios, OID_AUTO, cellular_ip, CTLFLAG_RD | CTLFLAG_LOCKED, cellular_ip, 0, "the data session's IPv4 address");
SYSCTL_STRING(_kern_hakios, OID_AUTO, cellular_ip6, CTLFLAG_RD | CTLFLAG_LOCKED, cellular_ip6, 0, "the data session's IPv6 address");
SYSCTL_STRING(_kern_hakios, OID_AUTO, cellular_gateway, CTLFLAG_RD | CTLFLAG_LOCKED, cellular_gateway, 0, "its gateway");
SYSCTL_STRING(_kern_hakios, OID_AUTO, cellular_dns, CTLFLAG_RD | CTLFLAG_LOCKED, cellular_dns, 0, "its DNS servers, space-separated");
SYSCTL_STRING(_kern_hakios, OID_AUTO, cellular_dns6, CTLFLAG_RD | CTLFLAG_LOCKED, cellular_dns6, 0, "its IPv6 DNS servers, space-separated");
SYSCTL_INT(_kern_hakios, OID_AUTO, cellular_dbm, CTLFLAG_RD | CTLFLAG_LOCKED, &cellular_dbm, 0, "signal, dBm; 0: none read");
SYSCTL_INT(_kern_hakios, OID_AUTO, cellular_radio, CTLFLAG_RD | CTLFLAG_LOCKED, &cellular_radio, 0,
    "the radio (QMI NAS): 4 GSM, 5 UMTS, 8 LTE, 12 NR");
SYSCTL_INT(_kern_hakios, OID_AUTO, cellular_mcc, CTLFLAG_RD | CTLFLAG_LOCKED, &cellular_mcc, 0, "serving network MCC");
SYSCTL_INT(_kern_hakios, OID_AUTO, cellular_mnc, CTLFLAG_RD | CTLFLAG_LOCKED, &cellular_mnc, 0, "serving network MNC");
SYSCTL_INT(_kern_hakios, OID_AUTO, cellular_no_service, CTLFLAG_RD | CTLFLAG_LOCKED, &cellular_no_service, 0, "1: no service");
SYSCTL_INT(_kern_hakios, OID_AUTO, cellular_voice_sim, CTLFLAG_RD | CTLFLAG_LOCKED, &cellular_voice_sim, 0, "voice SIM slot (1)");
SYSCTL_INT(_kern_hakios, OID_AUTO, cellular_5g_mode, CTLFLAG_RD | CTLFLAG_LOCKED, &cellular_5g_mode, 0, "5G mode");
SYSCTL_INT(_kern_hakios, OID_AUTO, cellular_mode, CTLFLAG_RW | CTLFLAG_ANYBODY | CTLFLAG_LOCKED, (int *)&cellular_mode, 0,
    "bit 0 mobile data off, bit 1 airplane mode");
SYSCTL_INT(_kern_hakios, OID_AUTO, cellular_mode_applied, CTLFLAG_RD | CTLFLAG_LOCKED, (int *)&cellular_mode_applied, 0,
    "applied cellular_mode");
SYSCTL_INT(_kern_hakios, OID_AUTO, voice_dials, CTLFLAG_RD | CTLFLAG_LOCKED, (int *)&voice_dials, 0, "outgoing call requests");
SYSCTL_STRING(_kern_hakios, OID_AUTO, cellular_iccid, CTLFLAG_RD | CTLFLAG_LOCKED, cellular_iccid, 0, "SIM ICCID");
SYSCTL_STRING(_kern_hakios, OID_AUTO, cellular_imei, CTLFLAG_RD | CTLFLAG_LOCKED, cellular_imei, 0, "IMEI");
SYSCTL_STRING(_kern_hakios, OID_AUTO, cellular_fw, CTLFLAG_RD | CTLFLAG_LOCKED, cellular_fw, 0, "modem firmware version");

static const char *
radio_name(uint8_t radio)
{
	return radio == 4 ? "GSM" : radio == 5 ? "UMTS" : radio == 8 ? "LTE" : radio == 12 ? "NR" : "?";
}

static void wds_advance(void);
static void wds6_advance(void);
static void ims_ipv6_text(char *out, size_t n, const uint8_t *a);
static volatile bool wds_registered;      /* NAS says the modem is registered (set by nas_changed) */
static void probe_dump(const char *who, const uint8_t *m, size_t length);

/* From the link's thread, when what NAS says has changed. */
static void
nas_changed(__unused void *context, const struct hakios_nas_state *state)
{
	if (modem_dead) {
		return;
	}
	nas_changes++;
	cellular_registered = state->registered;
	cellular_no_service = state->registered ? 0 : 1;
	if (state->registered && state->mcc != 0) {
		cellular_mcc = (int)state->mcc;
		cellular_mnc = (int)state->mnc;
	} else if (state->registered && fallback_mcc != 0) {
		cellular_mcc = fallback_mcc;
		cellular_mnc = fallback_mnc;
	} else {
		if (!state->registered) {
			fallback_mcc = fallback_mnc = 0;
		}
		cellular_mcc = 0;
		cellular_mnc = 0;
	}
	snprintf(cellular_operator, sizeof(cellular_operator), "%s", state->registered ? state->operator_name : "");
	cellular_bars = state->bars;
	cellular_dbm = state->has_signal ? state->dbm : 0;
	cellular_radio = state->has_signal ? state->radio_interface : 0;
	wds_registered = state->registered;
	wds_advance();          /* bind once, start the session once registered, retry if refused */
	wds6_advance();
	tell("mpss: nas: %s%s%s (%u-%u); signal %s%d dBm (%s): %u bars\n", state->registered ? "REGISTERED WITH A NETWORK" : "not registered",
	    state->operator_name[0] ? ", network " : "", state->operator_name,
	    cellular_mcc ? (unsigned)cellular_mcc : state->mcc,
	    cellular_mcc ? (unsigned)cellular_mnc : state->mnc,
	    state->has_signal ? "" : "none read, ", state->has_signal ? state->dbm : 0, radio_name(state->radio_interface), state->bars);
}

/* A datagram for our DMS port: the answer to our one question. From the link's thread. */
static void
dms_receive(__unused void *context, __unused uint32_t node, __unused uint32_t port, const void *data, size_t length)
{
	const uint8_t *m = data;
	uint32_t result = ~0u, error = ~0u;

	if (length < 7 || m[0] != 2) {
		return;
	}
	for (size_t at = 7; at + 3 <= length;) {
		uint16_t size = (uint16_t)(m[at + 1] | m[at + 2] << 8);

		if (m[at] == 2 && size == 4 && at + 7 <= length) {
			result = (uint32_t)(m[at + 3] | m[at + 4] << 8);
			error = (uint32_t)(m[at + 5] | m[at + 6] << 8);
		}
		at += 3 + size;
	}
	printf("mpss: dms: < message %#x, transaction %u: result %u, error %u\n", m[3] | m[4] << 8, m[1] | m[2] << 8, result, error);
	if ((m[3] | m[4] << 8) == DMS_GET_OPERATING_MODE) {
		/* the mode (TLV 1: 0 online, 1 low power, 3 offline, 6 persistent low power, 7 mode-only low power), why offline (TLV 0x10,
		 * bits: host image, PRI image, PRI version, memory full), and whether the hardware restricts it (TLV 0x11) */
		static const char *const modes[] = { "ONLINE", "LOW POWER", "factory test", "OFFLINE", "resetting", "shutting down",
			"PERSISTENT LOW POWER", "mode-only low power", "network test" };
		uint32_t mode = ~0u, reason = ~0u, restricted = ~0u;

		for (size_t at = 7; at + 3 <= length;) {
			uint16_t size = (uint16_t)(m[at + 1] | m[at + 2] << 8);

			if (at + 3 + size > length) {
				break;
			}
			if (m[at] == 1 && size >= 1) {
				mode = m[at + 3];
			} else if (m[at] == 0x10 && size >= 2) {
				reason = (uint32_t)(m[at + 3] | m[at + 4] << 8);
			} else if (m[at] == 0x11 && size >= 1) {
				restricted = m[at + 3];
			}
			at += 3 + size;
		}
		tell("mpss: dms: THE MODEM'S OPERATING MODE IS %u (%s); offline reason %#x%s; hardware restricted %u\n", mode,
		    mode < sizeof(modes) / sizeof(modes[0]) ? modes[mode] : "?", reason, reason == ~0u ? " (not told)" : "", restricted);
	}
	/*
	 * Counted as the answer waited for only when it is that one -- its transaction and its message: a late answer to the
	 * question of the mode (or to a request that timed out) is not to be taken for the answer to the request to go online.
	 */
	if ((uint16_t)(m[1] | m[2] << 8) != dms_transaction || (m[3] | m[4] << 8) != dms_waited_message) {
		return;
	}
	dms_result = result;
	dms_error = error;
	dms_answers++;
}

static void
dms_server(__unused void *context, bool arrived, uint32_t service, __unused uint32_t version, __unused uint32_t instance,
    uint32_t node, uint32_t port)
{
	if (service != QMI_DMS) {
		return;
	}
	if (arrived) {
		dms_node = node;
		dms_port_number = port;
	} else if (node == dms_node && port == dms_port_number) {
		dms_node = dms_port_number = 0;
	}
}

/* DMS, once it is there, asked to put the modem online, and its answer waited for. */
static bool
dms_set_mode(uint32_t mode)
{
	uint8_t request[11] = { 0, 0, 0, DMS_SET_OPERATING_MODE & 0xff, DMS_SET_OPERATING_MODE >> 8, 4, 0, 1, 1, 0, (uint8_t)mode };
	uint32_t before;
	int error;

	if (dms_port == NULL || dms_port_number == 0) {
		return false;
	}
	{
		/* first, what mode the modem is in and why (the answer is said by dms_receive()) */
		uint8_t question[7] = { 0, 0, 0, DMS_GET_OPERATING_MODE & 0xff, DMS_GET_OPERATING_MODE >> 8, 0, 0 };

		dms_transaction = (uint16_t)(dms_transaction + 1 == 0 ? 1 : dms_transaction + 1);
		question[1] = (uint8_t)dms_transaction;
		question[2] = (uint8_t)(dms_transaction >> 8);
		dms_waited_message = DMS_GET_OPERATING_MODE;
		before = dms_answers;
		if (qrtr_send(dms_port, dms_node, dms_port_number, question, sizeof(question)) == 0) {
			for (unsigned ms = 0; ms < 3000 && dms_answers == before; ms++) {
				sleep_ms(1);
			}
		}
	}
	dms_transaction = (uint16_t)(dms_transaction + 1 == 0 ? 1 : dms_transaction + 1);
	request[1] = (uint8_t)dms_transaction;
	request[2] = (uint8_t)(dms_transaction >> 8);
	dms_waited_message = DMS_SET_OPERATING_MODE;
	before = dms_answers;
	printf("mpss: %u: about to ask DMS (node %u port %u) for operating mode %u (0 online, 1 low power): message %#x\n", step, dms_node,
	    dms_port_number, mode, DMS_SET_OPERATING_MODE);
	snprintf(last_write, sizeof(last_write), "step %u asked the modem to go online", step);
	hold();
	error = qrtr_send(dms_port, dms_node, dms_port_number, request, sizeof(request));
	if (error != 0) {
		printf("mpss: %u: NOT SENT (%d)\n", step, error);
		return false;
	}
	for (unsigned ms = 0; ms < 5000 && dms_answers == before; ms++) {
		sleep_ms(1);
	}
	if (dms_answers == before) {
		printf("mpss: %u: DMS DOES NOT ANSWER within 5 s\n", step);
		return false;
	}
	tell("mpss: %u: mode %u: %s (result %u, error %u)\n", step, mode, dms_result == 0 ? "THE MODEM AGREES" : "THE MODEM REFUSES",
	    dms_result, dms_error);
	return dms_result == 0;
}

static const char *
dms_error_name(uint32_t err)
{
	switch (err) {
	case 0: return "None";
	case 1: return "MalformedMsg";
	case 2: return "NoMemory";
	case 3: return "Internal";
	case 19: return "NoEffect";
	case 26: return "NoEffect";
	case 37: return "UimUninitialized";
	case 52: return "DeviceNotReady";
	case 57: return "InvalidOperation";
	case 60: return "InvalidTransition";
	default: return "?";
	}
}

static inline bool
dms_should_try_lpm(uint32_t err)
{
	return err == 52 || err == 60;
}

/*
 * Online. A modem that boots offline (as this one does) does not go straight online: Qualcomm's
 * allow offline -> low power -> online (ModemManager and qmicli users meet error 52 DeviceNotReady
 * or error 60 InvalidTransition and go through low power mode 1 first).
 */
static bool
dms_online(void)
{
	if (dms_set_mode(DMS_ONLINE)) {
		return true;
	}
	if (dms_should_try_lpm(dms_error)) {
		tell("mpss: %u: DMS refused direct ONLINE with error %u (%s); trying LOW POWER (1) -> ONLINE (0)\n",
		    step, dms_error, dms_error_name(dms_error));
		if (dms_set_mode(1)) {
			sleep_ms(2000);
			return dms_set_mode(DMS_ONLINE);
		}
	}
	return false;
}

/*
 * ---- the data session (QMI WDS, service 1) ----
 *
 * Once NAS says the modem is registered, a packet data session is started (Start Network
 * Interface 0x20: IPv4, the SIM's default profile -- what Android does for the default APN) and
 * its settings asked for (Get Current Settings 0x2d: the address, gateway, netmask, DNS, MTU),
 * which go to the log and to sysctl kern.hakios.cellular_ip, _gateway, _dns, _mtu, _data. The
 * packets themselves need the IPA's endpoints for the application processor, which is the next
 * step (the modem's side of the session is independent of them). modem_data=0: not started;
 * modem_apn=NAME: a session to that APN instead of the default profile.
 */
static bool keep;                       /* (defined below: the DSP and the link stay up with modem=1) */
#define QMI_WDS                 0x01
#define WDS_SET_EVENT_REPORT    0x0001          /* TLV 0x1e=1: report packet service status changes */
#define WDS_ABORT               0x0002          /* TLV 0x01: u16 txn_id (was wrongly 0x0001 in pre-17!) */
#define WDS_START_NETWORK_INTERFACE 0x0020
#define WDS_STOP_NETWORK_INTERFACE 0x0021
#define WDS_PACKET_SERVICE_STATUS 0x0022        /* indication: TLV 0x01, 1 = disconnected, 2 = connected */
#define WDS_GET_PROFILE_LIST    0x002a
#define WDS_PROFILE_SETTINGS    0x002b
#define WDS_GET_CURRENT_SETTINGS 0x002d
#define WDS_BIND_MUX_DATA_PORT  0x00a2
#define WDS_SET_IP_FAMILY       0x004d
#define WDS_BIND_SUBSCRIPTION   0x00af
#define WDS_GET_DEFAULT_PROFILE_NUM 0x00b0      /* empty 7-byte req; live Garnet hak22 sends before 2nd 0x00af */
#define QMI_WDA                 0x1a
#define WDA_SET_DATA_FORMAT     0x0020
#define QMI_DPM                 0x2f            /* Data Port Mapper */
#define DPM_OPEN_PORT           0x0020
#define DPM_GET_SUPPORTED_MSGS  0x0022
#define DATA_ENDPOINT_EMBEDDED  4               /* the IPA, "interface" 1: where the packets of this session go (as ModemManager binds it) */
#define DATA_ENDPOINT_INTERFACE 1
#define DATA_MUX                1               /* default QMAP mux id (override with modem_data_mux=N, synced with cell.c) */
uint8_t hakios_cell_mux(void);

uint8_t
hakios_cell_mux(void)
{
	/* Live Garnet IPA v5.2 Android binds default data ("jionet") to mux 3 (linkloca=1, ims=2). */
	uint32_t def_mux = ipa_version >= 50 ? 3u : DATA_MUX;
	uint32_t mux = def_mux;

	if (PE_parse_boot_argn("modem_data_mux", &mux, sizeof(mux)) && mux >= 1 && mux <= 15) {
		return (uint8_t)mux;
	}
	return (uint8_t)def_mux;
}
static struct hakios_qrtr_port *wds_port, *wda_port, *dpm_port;
static uint32_t wds_node, wds_port_number, wda_node, wda_port_number, dpm_node, dpm_port_number;
static volatile bool wds_started, wds_up, wds_bound, wda_set;
static volatile bool dpm_done, dpm_open, wda_sent, wda_done;  /* the port mapped, the data format asked and answered */
static uint64_t data_setup_began;       /* when WDS was first seen: the mapping and the format get 20 s before the bind goes ahead */
static volatile bool wds_bind_sent, wds_bind_sub_done, wds_ip_family_done, wds_start_pending;
static uint8_t wds_bind_sub_phase;      /* 0: before 0x004d, 1: after 0x00b0 (live Garnet hak22 sequence) */
static bool wds_b0_done;
static uint64_t wds_last_try;           /* when the bind or the session was last sent, for the retry */
static uint64_t wds_start_sent_at;      /* when START_NETWORK_INTERFACE was sent (timeout unblocks stuck pending) */
static uint32_t wds_handle;
static uint16_t wds_txn = 0x40;
static uint16_t wds_start_txn;          /* transaction id of the in-flight START_NETWORK_INTERFACE (for WDS_ABORT) */
static uint8_t wds_ip_family_override;  /* 0: boot-arg/default; 4: fallback after IPv46 (8) was rejected */
static uint8_t wds_last_packet_status;  /* last WDS_PACKET_SERVICE_STATUS (1 disconnected, 2 connected) */
static bool wds_named_bare;             /* omit Android 0x35/0x39/0x3c TLVs on next named-APN START attempt */
static uint8_t wds_start_variant;       /* 0: named+Android TLVs, 1: bare named, 2: profile-id (0x31/0x32/0x35) */
static bool wds_forced_skip_profile;    /* true after profile-id match for forced modem_apn failed */
static bool wds_event_report_sent;
static uint64_t wds_registered_at;      /* timestamp when NAS first reported registered (for IMS DCM 0x20 hint) */
static bool ims_missing_dcm_logged;
static volatile bool ims_dcm_wanted;    /* set when modem sends IMS DCM 0x20, cleared on 0x21 */
static unsigned wds_no_effect_count, wds_timeout_count, wds_fail_count, wds_forced_apn_failed;
static unsigned wds_reopen_count;
static bool wds_profiles_queried;
static struct apn_list apn_list;
static unsigned apn_turn;               /* 0: the default profile; n: choice n - 1 */
static unsigned apn_read;               /* profiles of the list whose APN has been answered */
static uint64_t apn_asked_at;           /* when the profile list was asked for (0: done or not asked) */
static void wds_send_start(void);
static void apn_ask_list(void);
static void apn_ask_next(void);
static void apn_next(void);

/*
 * Before the session, the modem is told where its data goes and how it is framed, in the order
 * ModemManager follows for a modem behind the IPA (its port for the "ipa" network driver):
 *
 *   1. DPM Open Port (Data Port Mapper, service 0x2f, 0x20): the hardware data port -- the embedded
 *      endpoint, interface 1, and the IPA endpoints it runs on. The modem's receiving end is our
 *      transmit endpoint (2) and its transmitting end our receive endpoint (16), which is how Linux
 *      exports them (ipa_sysfs.c: modem/tx_endpoint_id, rx_endpoint_id) and MM hands them over.
 *      Without this the modem knows no embedded port: WDA answers InvalidOperation, the mux bind
 *      Internal, the session InvalidOperation -- what cycles 38 to 41 got.
 *   2. WDA Set Data Format (0x1a, 0x20) on that port: raw IP in QMAP (v1: no checksum headers, as
 *      board/ipa.c programs the endpoints), at most 16 packets or 14 KB per downlink aggregate.
 *   3. WDS Bind Mux Data Port, Set IP Family, Start Network Interface: wds_advance() below.
 *
 * Each step goes on when the one before has been answered, or after 20 s without an answer.
 * modem_dpm_off=1 / modem_wda_off=1: those steps left out.
 */
static unsigned
wda_encode_format(uint8_t *request, uint32_t qmap_ver)
{
	unsigned at = 7;

	if (qmap_ver != 9) {
		qmap_ver = 5;
	}
	request[0] = 0; request[1] = 0x43; request[2] = 0;
	request[3] = WDA_SET_DATA_FORMAT & 0xff; request[4] = WDA_SET_DATA_FORMAT >> 8;
	at += qmi_put_u32(request + at, 0x11, 2);                       /* link layer: raw IP */
	at += qmi_put_u32(request + at, 0x12, qmap_ver);                /* UL aggregation */
	at += qmi_put_u32(request + at, 0x13, qmap_ver);                /* DL aggregation */
	/*
	 * Live Garnet untruncated QRTR wire trace (618.7550, 2026-12-28) proves healthy Android sends:
	 *   0x11=2, 0x12=9, 0x13=9, 0x15=0x3f (63), 0x16=0xfd4c (64844), 0x17=(4,1),
	 *   0x19=0, 0x1a=1, 0x1b=0x20 (32), 0x1c=0x4000 (16384), 0x1d=0x0101.
	 * pre-25 clamped these to 32/0x4000/1/0x800 and immediately hit lte_rrc_llc.c:7550 DS assert.
	 */
	at += qmi_put_u32(request + at, 0x15, qmap_ver == 9 ? 0x3fu : 16u);
	at += qmi_put_u32(request + at, 0x16, qmap_ver == 9 ? 0xfd4cu : 0x3800u);
	at += qmi_put_pair(request + at, 0x17, DATA_ENDPOINT_EMBEDDED, DATA_ENDPOINT_INTERFACE);
	if (qmap_ver == 9) {
		at += qmi_put_u32(request + at, 0x19, 0);               /* DL min padding / flow control */
		request[at++] = 0x1a; request[at++] = 1; request[at++] = 0; request[at++] = 1;
		at += qmi_put_u32(request + at, 0x1b, 0x20u);           /* UL max datagrams (matches Android) */
		at += qmi_put_u32(request + at, 0x1c, 0x4000u);         /* UL max size (matches Android) */
		request[at++] = 0x1d; request[at++] = 2; request[at++] = 0; request[at++] = 1; request[at++] = 1;
	}
	request[5] = (uint8_t)(at - 7); request[6] = (uint8_t)((at - 7) >> 8);
	return at;
}

static void
wda_send_format(void)
{
	/*
	 * Raw IP in QMAP on the embedded port. On IPA v5.2 (Garnet SM7435), QMAPv1 (5) tripped
	 * nr5g_rrc_misc.c:1037 DS wait timer expired in 4/5 boots whereas QMAPv5 (9) stayed alive 3/3
	 * boots (0 crashes, 0 barks, matches Android's live QMAPv5 framing). Override with
	 * modem_wda_qmap=5 or modem_wda_qmap=9 (kept in lockstep with board/ipa.c).
	 */
	uint32_t qmap_ver = ipa_version >= 50 ? 9u : 5u;
	uint8_t request[7 + 7 + 7 + 7 + 7 + 7 + 11 + 7 + 4 + 7 + 7 + 5];
	unsigned at;

	if (wda_sent || wda_port == NULL || wda_port_number == 0) {
		return;
	}
	/* (the link's thread and the steps' both come here: whichever takes the flag first sends, the other does not) */
	if (__atomic_exchange_n(&wda_sent, true, __ATOMIC_SEQ_CST)) {
		return;
	}
	PE_parse_boot_argn("modem_wda_qmap", &qmap_ver, sizeof(qmap_ver));
	if (qmap_ver != 9) {
		qmap_ver = 5;
	}
	at = wda_encode_format(request, qmap_ver);
	tell("mpss: wda: about to set the data format of the embedded port: raw IP in QMAPv%u, no checksum offload (dl_max=%#x)\n",
	    qmap_ver == 9 ? 5u : 1u, qmap_ver == 9 ? 0xfd4cu : 0x3800u);
	qrtr_send(wda_port, wda_node, wda_port_number, request, at);
}

static void
wda_receive(__unused void *context, __unused uint32_t node, __unused uint32_t port, const void *data, size_t length)
{
	const uint8_t *m = data;
	uint16_t size = 0;
	const uint8_t *v;
	uint32_t result = ~0u, error = ~0u, link = 0, ul = 0, dl = 0, ul_dg = 0, ul_sz = 0, dl_dg = 0, dl_sz = 0;

	if (length < 7 || m[0] != 2 || (uint16_t)(m[3] | m[4] << 8) != WDA_SET_DATA_FORMAT) {
		return;
	}
	probe_dump("wda", m, length);
	{
		char tbuf[200];
		size_t pos = 0, off = 7;

		tbuf[0] = 0;
		while (off + 3 <= length && pos + 20 < sizeof(tbuf)) {
			uint8_t t = m[off];
			uint16_t l = (uint16_t)(m[off + 1] | (m[off + 2] << 8));
			uint32_t val = 0;
			int n;

			if (off + 3 + l > length) {
				break;
			}
			if (l == 1) {
				val = m[off + 3];
			} else if (l == 2) {
				val = (uint32_t)(m[off + 3] | (m[off + 4] << 8));
			} else if (l >= 4) {
				val = (uint32_t)(m[off + 3] | (m[off + 4] << 8) | (m[off + 5] << 16) | (m[off + 6] << 24));
			}
			n = snprintf(tbuf + pos, sizeof(tbuf) - pos, "%s%02x:%u=%#x", pos ? " " : "", t, l, val);
			if (n <= 0 || (size_t)n >= sizeof(tbuf) - pos) {
				break;
			}
			pos += (size_t)n;
			off += 3 + l;
		}
		tell("mpss: wda: rsp tlvs (%u B): %s\n", (unsigned)length, tbuf);
	}
	if ((v = qmi_tlv(m, length, 2, &size)) != NULL && size >= 4) {
		result = (uint32_t)(v[0] | v[1] << 8);
		error = (uint32_t)(v[2] | v[3] << 8);
	}
	if ((v = qmi_tlv(m, length, 0x11, &size)) != NULL && size >= 4) { link = (uint32_t)(v[0] | v[1] << 8 | v[2] << 16 | v[3] << 24); }
	if ((v = qmi_tlv(m, length, 0x12, &size)) != NULL && size >= 4) { ul = (uint32_t)(v[0] | v[1] << 8 | v[2] << 16 | v[3] << 24); }
	if ((v = qmi_tlv(m, length, 0x13, &size)) != NULL && size >= 4) { dl = (uint32_t)(v[0] | v[1] << 8 | v[2] << 16 | v[3] << 24); }
	if ((v = qmi_tlv(m, length, 0x15, &size)) != NULL && size >= 4) { dl_dg = (uint32_t)(v[0] | v[1] << 8 | v[2] << 16 | v[3] << 24); }
	if ((v = qmi_tlv(m, length, 0x16, &size)) != NULL && size >= 4) { dl_sz = (uint32_t)(v[0] | v[1] << 8 | v[2] << 16 | v[3] << 24); }
	if ((v = qmi_tlv(m, length, 0x17, &size)) != NULL && size >= 4) { ul_dg = (uint32_t)(v[0] | v[1] << 8 | v[2] << 16 | v[3] << 24); }
	if ((v = qmi_tlv(m, length, 0x18, &size)) != NULL && size >= 4) { ul_sz = (uint32_t)(v[0] | v[1] << 8 | v[2] << 16 | v[3] << 24); }
	wda_set = result == 0;
	wda_done = true;
	tell("mpss: wda: THE DATA FORMAT %s: result %u error %u; link layer %u (2: raw IP), aggr up %u down %u (5: QMAPv1, 9: QMAPv5), "
	    "ul %u/%#x dl %u/%#x\n",
	    result == 0 ? "IS SET" : "IS REFUSED", result, error, link, ul, dl, ul_dg, ul_sz, dl_dg, dl_sz);
	wds_advance();
	wds6_advance();
}

static void
wda_server(__unused void *context, bool arrived, uint32_t service, __unused uint32_t version, __unused uint32_t instance, uint32_t node,
    uint32_t port)
{
	if (service != QMI_WDA) {
		return;
	}
	if (arrived) {
		wda_node = node;
		wda_port_number = port;
		if (dpm_done || option("modem_dpm_off")) {
			wda_send_format();
		}
	} else if (node == wda_node && port == wda_port_number) {
		wda_node = wda_port_number = 0;
	}
}

static void
dpm_receive(__unused void *context, __unused uint32_t node, __unused uint32_t port, const void *data, size_t length)
{
	const uint8_t *m = data;
	uint16_t size = 0;
	const uint8_t *v;
	uint32_t result = ~0u, error = ~0u;

	if (length < 7 || m[0] != 2 || (uint16_t)(m[3] | m[4] << 8) != DPM_OPEN_PORT) {
		return;
	}
	probe_dump("dpm", m, length);
	if ((v = qmi_tlv(m, length, 2, &size)) != NULL && size >= 4) {
		result = (uint32_t)(v[0] | v[1] << 8);
		error = (uint32_t)(v[2] | v[3] << 8);
	}
	dpm_open = result == 0;
	dpm_done = true;
	tell("mpss: dpm: THE EMBEDDED DATA PORT %s: result %u error %u\n", dpm_open ? "IS OPEN" : "IS NOT OPENED", result, error);
	wda_send_format();
}

static void
dpm_server(__unused void *context, bool arrived, uint32_t service, __unused uint32_t version, __unused uint32_t instance, uint32_t node,
    uint32_t port)
{
	if (service != QMI_DPM) {
		return;
	}
	if (arrived) {
		uint32_t to_modem = 2, from_modem = 16;
		/* TLV 0x11, the hardware data ports: a one-byte count, then per port the endpoint type, the interface
		 * number, the modem's receiving endpoint (ours that sends) and its transmitting one (ours that receives) */
		uint8_t request[7 + 3 + 1 + 16] = { 0, 0x45, 0, DPM_OPEN_PORT & 0xff, DPM_OPEN_PORT >> 8, 20, 0, 0x11, 17, 0, 1 };
		unsigned at = 11;

		hakios_ipa_modem_endpoints(&to_modem, &from_modem);
		dpm_node = node;
		dpm_port_number = port;
		{
			/* Live Garnet (hak22:10.685) sends DPM_GET_SUPPORTED_MSGS (0x0022) right before DPM_OPEN_PORT (0x0020). */
			uint8_t sup[7] = { 0, 0x44, 0, DPM_GET_SUPPORTED_MSGS & 0xff, DPM_GET_SUPPORTED_MSGS >> 8, 0, 0 };

			(void)qrtr_send(dpm_port, node, port, sup, sizeof(sup));
		}
#define PUT32(x) do { request[at++] = (uint8_t)(x); request[at++] = (uint8_t)((x) >> 8); request[at++] = (uint8_t)((x) >> 16); request[at++] = (uint8_t)((x) >> 24); } while (0)
		PUT32(DATA_ENDPOINT_EMBEDDED);
		PUT32(DATA_ENDPOINT_INTERFACE);
		PUT32(to_modem);
		PUT32(from_modem);
#undef PUT32
		tell("mpss: dpm: about to open the embedded data port (interface %u, the modem receives on IPA endpoint %u and sends on %u)\n",
		    DATA_ENDPOINT_INTERFACE, to_modem, from_modem);
		qrtr_send(dpm_port, node, port, request, sizeof(request));
	} else if (node == dpm_node && port == dpm_port_number) {
		dpm_node = dpm_port_number = 0;
	}
}

static void
ip4_string(char *to, size_t size, uint32_t address)
{
	snprintf(to, size, "%u.%u.%u.%u", address >> 24, (address >> 16) & 0xff, (address >> 8) & 0xff, address & 0xff);
}

static uint16_t
wds_next_txn(void)
{
	wds_txn = (uint16_t)(wds_txn + 1 == 0 ? 1 : wds_txn + 1);
	return wds_txn;
}

static bool
wds_want_v4(void)
{
	uint32_t fam = 0;

	if (PE_parse_boot_argn("modem_ip_family", &fam, sizeof(fam)) && fam == 6) {
		return false;
	}
	return true;
}

static bool
wds_want_v6(void)
{
	uint32_t fam = 0;

	if (option("modem_ipv6_off")) {
		return false;
	}
	if (PE_parse_boot_argn("modem_ip_family", &fam, sizeof(fam))) {
		return fam == 6 || fam == 8;
	}
	return ipa_version >= 50;
}

static uint8_t
wds_ip_family_pref(void)
{
	uint32_t fam = 4;

	if (wds_ip_family_override == 4 || wds_ip_family_override == 6) {
		return wds_ip_family_override;
	}
	if (PE_parse_boot_argn("modem_ip_family", &fam, sizeof(fam)) && (fam == 4 || fam == 6)) {
		return (uint8_t)fam;
	}
	return 4;
}

/* Secondary IPv6 WDS client (concurrent dual-stack on mux 3, matching live Garnet Android 1:22133). */
static struct hakios_qrtr_port *wds6_port;
static uint32_t wds6_node, wds6_port_number;
static volatile bool wds6_up, wds6_bound, wds6_bind_sent, wds6_bind_sub_done, wds6_b0_done, wds6_ip_family_done;
static volatile bool wds6_start_pending;
static uint8_t wds6_bind_sub_phase;
static uint64_t wds6_last_try, wds6_start_sent_at;
static uint32_t wds6_handle;
static uint16_t wds6_start_txn;
static unsigned wds6_fail_count, wds6_no_effect_count, wds6_timeout_count, wds6_reopen_count;
static uint8_t wds6_start_variant, wds6_last_packet_status;
static bool wds6_named_bare, wds6_forced_skip_profile;
static unsigned wds6_forced_apn_failed;
static void wds6_receive(void *context, uint32_t node, uint32_t port, const void *data, size_t length);
static void wds6_server(void *context, bool arrived, uint32_t service, uint32_t version, uint32_t instance, uint32_t node, uint32_t port);
static void wds6_send_start(void);

static void wds_receive(void *context, uint32_t node, uint32_t port, const void *data, size_t length);
static void wds_server(void *context, bool arrived, uint32_t service, uint32_t version, uint32_t instance, uint32_t node, uint32_t port);
static void wds_reopen_client(const char *why);

static void
wds_abort_pending(const char *why)
{
	if (wds_port == NULL || wds_port_number == 0 || modem_dead) {
		return;
	}
	if (wds_start_txn != 0) {
		uint16_t ta = wds_next_txn(), ts = wds_start_txn;
		uint8_t abort_req[12] = { 0, (uint8_t)ta, (uint8_t)(ta >> 8), WDS_ABORT & 0xff, WDS_ABORT >> 8, 5, 0,
			0x01, 2, 0, (uint8_t)ts, (uint8_t)(ts >> 8) };

		tell("mpss: wds: aborting stale START txn %u (%s)\n", ts, why);
		(void)qrtr_send(wds_port, wds_node, wds_port_number, abort_req, sizeof(abort_req));
		wds_start_txn = 0;
	}
	{
		uint16_t t = wds_next_txn();
		uint8_t stop_req[14] = { 0, (uint8_t)t, (uint8_t)(t >> 8), WDS_STOP_NETWORK_INTERFACE & 0xff,
			WDS_STOP_NETWORK_INTERFACE >> 8, 7, 0, 0x01, 4, 0, 0xff, 0xff, 0xff, 0xff };

		(void)qrtr_send(wds_port, wds_node, wds_port_number, stop_req, sizeof(stop_req));
	}
}

static void
wds_reopen_client(const char *why)
{
	if (modem_dead || wds_reopen_count >= 4) {
		return;
	}
	wds_reopen_count++;
	tell("mpss: wds: reopening fresh WDS client #%u (%s)\n", wds_reopen_count, why);
	if (wds_port != NULL) {
		qrtr_close(wds_port);
		wds_port = NULL;
	}
	wds_node = wds_port_number = 0;
	wds_bind_sent = wds_bind_sub_done = wds_ip_family_done = wds_event_report_sent = wds_b0_done = false;
	wds_bind_sub_phase = 0;
	wds_bound = wds_start_pending = false;
	wds_start_sent_at = 0;
	wds_start_txn = 0;
	wds_no_effect_count = 0;
	/* Keep fresh client on primary APN choice/variant instead of skipping to uppercase fallback (194421:7466). */
	if (apn_turn > 1) {
		apn_turn = 1;
	}
	wds_start_variant = 0;
	wds_last_try = now_us();
	wds_port = qrtr_open(wds_receive, wds_server, NULL);
	if (wds_port != NULL) {
		qrtr_lookup(wds_port, QMI_WDS, 0, 0);
	}
}

static const char *
wds_error_name(uint32_t error)
{
	switch (error) {
	case 0: return "";
	case 1: return " (MALFORMED_MSG)";
	case 9: return " (INVALID_HANDLE)";
	case 14: return " (CALL_FAILED)";
	case 15: return " (OUT_OF_CALL)";
	case 22: return " (INVALID_TX_ID)";
	case 26: return " (NO_EFFECT: call already active or pending)";
	case 48: return " (INVALID_ARG)";
	case 70: return " (invalid operation: the packet domain is not attached yet)";
	case 78: return " (INCOMPATIBLE_STATE)";
	case 79: return " (POLICY_MISMATCH)";
	default: return "";
	}
}

static void
wds_send_set_ip_family(void)
{
	/* WDS_SET_IP_FAMILY (0x4d) only accepts 4 (IPv4) or 6 (IPv6); 8 (UNSPECIFIED) yields error 48 (INVALID_ARG). */
	uint8_t ip_fam = wds_ip_family_pref() == 6 ? 6 : 4;
	uint16_t t = wds_next_txn();
	uint8_t family[11] = { 0, (uint8_t)t, (uint8_t)(t >> 8), WDS_SET_IP_FAMILY & 0xff, WDS_SET_IP_FAMILY >> 8, 4, 0,
		0x01, 1, 0, ip_fam };
	int rc;

	if (wds_port == NULL || wds_port_number == 0 || modem_dead) {
		return;
	}
	rc = qrtr_send(wds_port, wds_node, wds_port_number, family, sizeof(family));
	if (rc != 0) {
		tell("mpss: wds: set IP family send failed (%d)\n", rc);
		wds_ip_family_done = true;
	}
}

static void
wds_send_bind_sub(uint8_t phase)
{
	uint16_t ts = wds_next_txn();
	uint8_t af[14] = { 0, (uint8_t)ts, (uint8_t)(ts >> 8), WDS_BIND_SUBSCRIPTION & 0xff, WDS_BIND_SUBSCRIPTION >> 8, 7, 0,
		0x01, 4, 0, 1, 0, 0, 0 };
	int rc;

	if (wds_port == NULL || wds_port_number == 0 || modem_dead) {
		return;
	}
	wds_bind_sub_phase = phase;
	tell("mpss: wds: binding WDS client to subscription 1 (0x00af #%u, txn %u)\n", (unsigned)phase + 1u, ts);
	rc = qrtr_send(wds_port, wds_node, wds_port_number, af, sizeof(af));
	if (rc != 0) {
		tell("mpss: wds: bind subscription send failed (%d)\n", rc);
		wds_bind_sub_done = true;
		if (phase == 0) {
			wds_send_set_ip_family();
		} else {
			wds_ip_family_done = true;
		}
	}
}

static void
wds_send_b0(void)
{
	/* Live Garnet hak22 sends empty 7-byte WDS 0x00b0 after 0x004d and before the 2nd 0x00af on every data client. */
	uint16_t tb = wds_next_txn();
	uint8_t b0[7] = { 0, (uint8_t)tb, (uint8_t)(tb >> 8), WDS_GET_DEFAULT_PROFILE_NUM & 0xff, WDS_GET_DEFAULT_PROFILE_NUM >> 8, 0, 0 };

	if (wds_port == NULL || wds_port_number == 0 || modem_dead) {
		wds_b0_done = true;
		wds_ip_family_done = true;
		return;
	}
	tell("mpss: wds: sending WDS 0x00b0 (txn %u)\n", tb);
	if (qrtr_send(wds_port, wds_node, wds_port_number, b0, sizeof(b0)) != 0) {
		wds_b0_done = true;
		wds_ip_family_done = true;
	}
}

static void
wds_send_event_report(void)
{
	/* Optional: live Garnet hak22 omits 0x0001 on data clients; enable only with modem_wds_ev=1. */
	uint16_t te = wds_next_txn();
	uint8_t ev[11] = { 0, (uint8_t)te, (uint8_t)(te >> 8), WDS_SET_EVENT_REPORT & 0xff, WDS_SET_EVENT_REPORT >> 8, 4, 0,
		0x1e, 1, 0, 1 };

	if (!option("modem_wds_ev") || wds_event_report_sent || wds_port == NULL || wds_port_number == 0 || modem_dead) {
		return;
	}
	if (qrtr_send(wds_port, wds_node, wds_port_number, ev, sizeof(ev)) == 0) {
		wds_event_report_sent = true;
	}
}

static void
wds_ask_status_and_settings(void)
{
	uint16_t t1 = wds_next_txn(), t2 = wds_next_txn();
	uint8_t status[7] = { 0, (uint8_t)t1, (uint8_t)(t1 >> 8), WDS_PACKET_SERVICE_STATUS & 0xff, WDS_PACKET_SERVICE_STATUS >> 8, 0, 0 };
	uint8_t ask[14] = { 0, (uint8_t)t2, (uint8_t)(t2 >> 8), WDS_GET_CURRENT_SETTINGS & 0xff, WDS_GET_CURRENT_SETTINGS >> 8, 7, 0,
		0x10, 4, 0, 0x10, 0xa3, 0x40, 0x02 };

	if (wds_port == NULL || wds_port_number == 0 || modem_dead) {
		return;
	}
	(void)qrtr_send(wds_port, wds_node, wds_port_number, status, sizeof(status));
	(void)qrtr_send(wds_port, wds_node, wds_port_number, ask, sizeof(ask));
}

static void
wds_receive(__unused void *context, __unused uint32_t node, __unused uint32_t port, const void *data, size_t length)
{
	const uint8_t *m = data;
	uint16_t size = 0, message;
	const uint8_t *v;

	if (length < 7) {
		return;
	}
	probe_dump("wds", m, length);
	message = (uint16_t)(m[3] | m[4] << 8);
	if (m[0] == 4 && message == WDS_PACKET_SERVICE_STATUS && (v = qmi_tlv(m, length, 0x01, &size)) != NULL && size >= 1) {
		tell("mpss: wds: packet service status indication: %u (1 disconnected, 2 connected)\n", v[0]);
		if (v[0] == 2 && !wds_up) {
			wds_start_pending = false;
			wds_start_sent_at = 0;
			wds_ask_status_and_settings();
		} else if (v[0] == 1 && (wds_up || cellular_data)) {
			wds_handle = 0;
			wds_up = false;
			wds_start_pending = false;
			wds_start_sent_at = 0;
			if (!wds6_up) {
				cellular_data = 0;
			}
			cellular_ip[0] = cellular_gateway[0] = cellular_dns[0] = 0;
			hakios_cell_session(false, 0, 0, 0, 0, 0, 0);
			wds_last_try = now_us();
		}
	} else if (m[0] == 2 && message == WDS_PACKET_SERVICE_STATUS && (v = qmi_tlv(m, length, 0x01, &size)) != NULL && size >= 1) {
		wds_last_packet_status = v[0];
		tell("mpss: wds: packet service status answer: %u (1 disconnected, 2 connected)\n", v[0]);
		if (v[0] == 2 && !wds_up) {
			uint16_t t = wds_next_txn();
			uint8_t ask[14] = { 0, (uint8_t)t, (uint8_t)(t >> 8), WDS_GET_CURRENT_SETTINGS & 0xff, WDS_GET_CURRENT_SETTINGS >> 8, 7, 0,
				0x10, 4, 0, 0x10, 0xa3, 0x40, 0x02 };

			(void)qrtr_send(wds_port, wds_node, wds_port_number, ask, sizeof(ask));
		} else if (v[0] == 1 && wds_no_effect_count >= 1) {
			if (wds_no_effect_count >= 2) {
				wds_reopen_client("persistent NO_EFFECT while disconnected");
			} else {
				wds_abort_pending("NO_EFFECT while disconnected");
			}
		}
	} else if (m[0] == 2 && message == WDS_ABORT) {
		uint32_t result = ~0u, error = ~0u;

		if ((v = qmi_tlv(m, length, 2, &size)) != NULL && size >= 4) {
			result = (uint32_t)(v[0] | v[1] << 8);
			error = (uint32_t)(v[2] | v[3] << 8);
		}
		tell("mpss: wds: abort answer: result %u, error %u%s\n", result, error, wds_error_name(error));
		/* Proven on SM7435 (182446.txt:3724..4971): error 22 after START timeout leaves this client wedged with NO_EFFECT. */
		if (result != 0 && error == 22 && !wds_up && wds_timeout_count >= 1 && wds_last_packet_status == 1) {
			wds_reopen_client("ABORT returned INVALID_TX_ID after START timeout");
		}
	} else if (m[0] == 2 && message == WDS_START_NETWORK_INTERFACE) {
		uint32_t result = ~0u, error = ~0u, reason = ~0u, verbose_type = 0, verbose = 0;

		wds_start_sent_at = 0;
		wds_start_txn = 0;
		if ((v = qmi_tlv(m, length, 2, &size)) != NULL && size >= 4) {
			result = (uint32_t)(v[0] | v[1] << 8);
			error = (uint32_t)(v[2] | v[3] << 8);
		}
		if ((v = qmi_tlv(m, length, 0x10, &size)) != NULL && size >= 2) {
			reason = (uint32_t)(v[0] | v[1] << 8);
		}
		if ((v = qmi_tlv(m, length, 0x11, &size)) != NULL && size >= 4) {
			verbose_type = (uint32_t)(v[0] | v[1] << 8);
			verbose = (uint32_t)(v[2] | v[3] << 8);
		}
		if (result == 0 && (v = qmi_tlv(m, length, 0x01, &size)) != NULL && size >= 4) {
			uint16_t t = wds_next_txn();
			uint8_t ask[14] = { 0, (uint8_t)t, (uint8_t)(t >> 8), WDS_GET_CURRENT_SETTINGS & 0xff, WDS_GET_CURRENT_SETTINGS >> 8, 7, 0,
				0x10, 4, 0, 0x10, 0xa3, 0x40, 0x02 };      /* DNS, address, gateway, MTU, IPv4+IPv6 settings */

			wds_handle = (uint32_t)(v[0] | v[1] << 8 | v[2] << 16 | v[3] << 24);
			wds_no_effect_count = 0;
			wds_timeout_count = 0;
			wds_fail_count = 0;
			wds_forced_apn_failed = 0;
			wds_reopen_count = 0;
			wds_start_variant = 0;
			wds_named_bare = false;
			tell("mpss: wds: THE DATA SESSION IS STARTED (handle %#x); its settings asked for\n", wds_handle);
			(void)qrtr_send(wds_port, wds_node, wds_port_number, ask, sizeof(ask));
		} else {
			char forced_apn[64] = "";
			bool forced = PE_parse_boot_argn("modem_apn", forced_apn, sizeof(forced_apn)) && forced_apn[0] != 0;
			bool invalid_apn = (verbose_type == 2 && verbose == 263);

			wds_fail_count++;
			tell("mpss: wds: the data session is refused for now: result %u, error %u%s, call end reason %u (type %u, %u%s) (will retry)\n",
			    result, error, wds_error_name(error),
			    reason, verbose_type, verbose,
			    invalid_apn ? " INTERNAL_INVALID_APN" : "");
			if (error == 26) {
				wds_no_effect_count++;
				/* Check whether the earlier START actually brought the session up before retrying. */
				wds_ask_status_and_settings();
				if (wds_no_effect_count >= 2) {
					wds_abort_pending("repeated NO_EFFECT");
					if (!wds_profiles_queried) {
						wds_profiles_queried = true;
						apn_ask_list();
					}
					if (!forced || wds_forced_apn_failed >= 2) {
						apn_next();
					}
					if (wds_no_effect_count >= 3 && wds_last_packet_status == 1) {
						wds_reopen_client("NO_EFFECT persists after WDS_ABORT");
						return;
					}
				}
			} else if (invalid_apn || error == 48) {
				/* If IPv46 (8) was rejected, step down to IPv4 (4) first. */
				if (wds_ip_family_pref() == 8) {
					tell("mpss: wds: IPv46 (8) refused: falling back to IPv4 (4)\n");
					wds_ip_family_override = 4;
				} else if (forced && !wds_forced_skip_profile) {
					/* Next try named APN without profile id, then bare named APN without 0x35/0x39/0x3c. */
					wds_forced_skip_profile = true;
				} else if (!wds_named_bare) {
					wds_named_bare = true;
				} else {
					wds_named_bare = false;
					if (forced) {
						wds_forced_apn_failed++;
					}
					if (!wds_profiles_queried) {
						wds_profiles_queried = true;
						apn_ask_list();
					}
					apn_next();
				}
			} else if (apn_refused(verbose_type, verbose)) {
				if (forced) {
					wds_forced_apn_failed++;
				}
				if (!wds_profiles_queried) {
					wds_profiles_queried = true;
					apn_ask_list();
				}
				if (!forced || wds_forced_apn_failed >= 2) {
					apn_next();
				}
			}
			wds_start_pending = false;      /* retried by wds_advance() after backoff */
			wds_last_try = now_us();
		}
	} else if (m[0] == 2 && message == WDS_GET_PROFILE_LIST) {
		bzero(&apn_list, sizeof(apn_list));
		apn_read = 0;
		if ((v = qmi_tlv(m, length, 0x01, &size)) != NULL && size >= 1) {
			unsigned at = 1;

			for (unsigned i = 0; i < v[0] && at + 3 <= size && apn_list.count < APN_PROFILES; i++) {
				if (v[at] == 0) {       /* 3GPP */
					apn_list.profile[apn_list.count++].number = v[at + 1];
				}
				at += 3u + v[at + 2];
			}
		}
		tell("mpss: wds: the modem has %u data profiles\n", apn_list.count);
		apn_ask_next();
	} else if (m[0] == 2 && message == WDS_PROFILE_SETTINGS) {
		if (apn_read < apn_list.count) {
			char *apn = apn_list.profile[apn_read].apn;

			if ((v = qmi_tlv(m, length, 0x14, &size)) != NULL && size < sizeof(apn_list.profile[0].apn)) {
				memcpy(apn, v, size);
				apn[size] = 0;
			}
			tell("mpss: wds: profile %u: APN \"%s\"\n", apn_list.profile[apn_read].number, apn);
			apn_read++;
		}
		apn_ask_next();
	} else if (m[0] == 2 && message == WDS_BIND_MUX_DATA_PORT) {
		uint32_t result = ~0u, error = ~0u;

		if ((v = qmi_tlv(m, length, 2, &size)) != NULL && size >= 4) {
			result = (uint32_t)(v[0] | v[1] << 8);
			error = (uint32_t)(v[2] | v[3] << 8);
		}
		wds_bound = result == 0;
		tell("mpss: wds: the client %s to mux %u of the embedded port (result %u, error %u%s); the session waits for registration%s\n",
		    wds_bound ? "is bound" : "IS NOT BOUND", hakios_cell_mux(), result, error, wds_error_name(error),
		    wds_bound ? "" : " (started all the same)");
		/* Strictly serialize like live Garnet (hak22): 0x00a2 -> 0x00af -> 0x004d -> 0x00b0 -> 0x00af -> 0x0020. */
		wds_send_bind_sub(0);
		wds_last_try = now_us();        /* give the session a moment after the bind */
		wds_advance();
	} else if (m[0] == 2 && message == WDS_BIND_SUBSCRIPTION) {
		uint32_t result = ~0u, error = ~0u;

		if ((v = qmi_tlv(m, length, 2, &size)) != NULL && size >= 4) {
			result = (uint32_t)(v[0] | v[1] << 8);
			error = (uint32_t)(v[2] | v[3] << 8);
		}
		tell("mpss: wds: bind subscription (0x00af #%u) answer: result %u, error %u%s\n",
		    (unsigned)wds_bind_sub_phase + 1u, result, error, wds_error_name(error));
		if (wds_bind_sub_phase == 0) {
			wds_bind_sub_done = true;
			wds_send_set_ip_family();
		} else {
			wds_ip_family_done = true;
			wds_send_event_report();
		}
		wds_advance();
	} else if (m[0] == 2 && message == WDS_SET_IP_FAMILY) {
		uint32_t result = ~0u, error = ~0u;

		if ((v = qmi_tlv(m, length, 2, &size)) != NULL && size >= 4) {
			result = (uint32_t)(v[0] | v[1] << 8);
			error = (uint32_t)(v[2] | v[3] << 8);
		}
		tell("mpss: wds: the IP family %s (result %u, error %u%s)\n", result == 0 ? "is set" : "is not set", result, error,
		    wds_error_name(error));
		if (ipa_version >= 50 && !option("modem_wds_no_b0")) {
			wds_send_b0();
		} else {
			wds_b0_done = true;
			wds_ip_family_done = true;
			wds_send_event_report();
		}
		wds_advance();
	} else if (m[0] == 2 && message == WDS_GET_DEFAULT_PROFILE_NUM) {
		uint32_t result = ~0u, error = ~0u, val = ~0u;

		if ((v = qmi_tlv(m, length, 2, &size)) != NULL && size >= 4) {
			result = (uint32_t)(v[0] | v[1] << 8);
			error = (uint32_t)(v[2] | v[3] << 8);
		}
		if ((v = qmi_tlv(m, length, 0x10, &size)) != NULL && size >= 1) {
			val = v[0];
		}
		wds_b0_done = true;
		tell("mpss: wds: 0x00b0 answer: result %u, error %u%s, val %#x\n", result, error, wds_error_name(error), val);
		wds_send_bind_sub(1);
		wds_advance();
	} else if (m[0] == 2 && message == WDS_STOP_NETWORK_INTERFACE) {
		uint32_t result = ~0u, error = ~0u;

		if ((v = qmi_tlv(m, length, 2, &size)) != NULL && size >= 4) {
			result = (uint32_t)(v[0] | v[1] << 8);
			error = (uint32_t)(v[2] | v[3] << 8);
		}
		tell("mpss: wds: stop session answer: result %u, error %u%s\n", result, error, wds_error_name(error));
	} else if (m[0] == 2 && message == WDS_GET_CURRENT_SETTINGS) {
		uint32_t ip = 0, gw = 0, mask = 0, dns1 = 0, dns2 = 0, mtu = 0;
		char a[20], g[20], d1[20], d2[20], mk[20];

		if ((v = qmi_tlv(m, length, 0x1e, &size)) != NULL && size >= 4) { ip = (uint32_t)(v[0] | v[1] << 8 | v[2] << 16 | v[3] << 24); }
		if ((v = qmi_tlv(m, length, 0x20, &size)) != NULL && size >= 4) { gw = (uint32_t)(v[0] | v[1] << 8 | v[2] << 16 | v[3] << 24); }
		if ((v = qmi_tlv(m, length, 0x21, &size)) != NULL && size >= 4) { mask = (uint32_t)(v[0] | v[1] << 8 | v[2] << 16 | v[3] << 24); }
		if ((v = qmi_tlv(m, length, 0x15, &size)) != NULL && size >= 4) { dns1 = (uint32_t)(v[0] | v[1] << 8 | v[2] << 16 | v[3] << 24); }
		if ((v = qmi_tlv(m, length, 0x16, &size)) != NULL && size >= 4) { dns2 = (uint32_t)(v[0] | v[1] << 8 | v[2] << 16 | v[3] << 24); }
		if ((v = qmi_tlv(m, length, 0x29, &size)) != NULL && size >= 4) { mtu = (uint32_t)(v[0] | v[1] << 8 | v[2] << 16 | v[3] << 24); }
		ip4_string(a, sizeof(a), ip);
		ip4_string(g, sizeof(g), gw);
		ip4_string(mk, sizeof(mk), mask);
		ip4_string(d1, sizeof(d1), dns1);
		ip4_string(d2, sizeof(d2), dns2);
		if (ip != 0) {
			snprintf(cellular_ip, sizeof(cellular_ip), "%s", a);
			snprintf(cellular_gateway, sizeof(cellular_gateway), "%s", g);
			snprintf(cellular_dns, sizeof(cellular_dns), "%s%s%s", dns1 ? d1 : "", dns1 && dns2 ? " " : "", dns2 ? d2 : "");
			cellular_mtu = (int)mtu;
			cellular_data = 1;
			wds_up = true;
		}
		tell("mpss: wds: THE DATA SESSION'S SETTINGS: address %s, gateway %s, netmask %s, DNS %s %s, MTU %u\n", a, g, mk, d1, d2, mtu);
		if (ip != 0) {
			hakios_cell_session(true, ip, mask, gw, dns1, dns2, mtu);   /* en1 (board/cell.c) */
		}
	}
}

static void
wds_server(__unused void *context, bool arrived, uint32_t service, __unused uint32_t version, __unused uint32_t instance, uint32_t node,
    uint32_t port)
{
	if (service != QMI_WDS) {
		return;
	}
	if (arrived) {
		wds_node = node;
		wds_port_number = port;
	} else if (node == wds_node && port == wds_port_number) {
		wds_node = wds_port_number = 0;
	}
}

/*
 * Minimal QMI_DSD (0x2a) client matching live Garnet untruncated QRTR wire trace (2026-12-28):
 *   618.6653 TX 0x0027 (bind_subscription): TLV 0x01(u32)=1
 *   618.8817 TX 0x0034 (notify_data_setting): TLV 0x12(u32)=4
 *   663.4556 TX 0x0034 (notify_data_setting): TLV 0x10(u8)=1 (mobile data ON; 0 on disable)
 * Opt-out: modem_dsd_off=1.
 */
#define QMI_DSD                 0x2a
#define DSD_BIND_SUBSCRIPTION   0x0027
#define DSD_NOTIFY_DATA_SETTING 0x0034
static struct hakios_qrtr_port *dsd_port;
static uint32_t dsd_node, dsd_port_number;
static volatile bool dsd_sent, dsd_done;
static uint8_t dsd_step;
static unsigned dsd_ind_logged;

static void
dsd_send_next(void)
{
	uint16_t t;

	if (dsd_port == NULL || dsd_port_number == 0 || modem_dead) {
		return;
	}
	t = wds_next_txn();
	if (dsd_step == 0) {
		uint8_t bind[14] = { 0, (uint8_t)t, (uint8_t)(t >> 8), DSD_BIND_SUBSCRIPTION & 0xff, DSD_BIND_SUBSCRIPTION >> 8, 7, 0,
			0x01, 4, 0, 1, 0, 0, 0 };

		dsd_step = 1;
		tell("mpss: dsd: sending BIND_SUB(1) to node %u port %u\n", dsd_node, dsd_port_number);
		if (qrtr_send(dsd_port, dsd_node, dsd_port_number, bind, sizeof(bind)) != 0) {
			dsd_done = true;
		}
	} else if (dsd_step == 1) {
		uint8_t sub[14] = { 0, (uint8_t)t, (uint8_t)(t >> 8), DSD_NOTIFY_DATA_SETTING & 0xff, DSD_NOTIFY_DATA_SETTING >> 8, 7, 0,
			0x12, 4, 0, 4, 0, 0, 0 };

		dsd_step = 2;
		tell("mpss: dsd: sending DATA_SETTING(12=4)\n");
		if (qrtr_send(dsd_port, dsd_node, dsd_port_number, sub, sizeof(sub)) != 0) {
			dsd_done = true;
		}
	} else if (dsd_step == 2) {
		uint8_t mob[11] = { 0, (uint8_t)t, (uint8_t)(t >> 8), DSD_NOTIFY_DATA_SETTING & 0xff, DSD_NOTIFY_DATA_SETTING >> 8, 4, 0,
			0x10, 1, 0, 1 };

		dsd_step = 3;
		tell("mpss: dsd: sending DATA_SETTING(10=1)\n");
		if (qrtr_send(dsd_port, dsd_node, dsd_port_number, mob, sizeof(mob)) != 0) {
			dsd_done = true;
		}
	}
}

static void
dsd_send_init(void)
{
	if (dsd_sent || dsd_port == NULL || dsd_port_number == 0 || modem_dead) {
		return;
	}
	if (__atomic_exchange_n(&dsd_sent, true, __ATOMIC_SEQ_CST)) {
		return;
	}
	dsd_step = 0;
	dsd_done = false;
	dsd_send_next();
}

static void
dsd_receive(__unused void *context, __unused uint32_t node, __unused uint32_t port, const void *data, size_t length)
{
	const uint8_t *m = data;
	uint16_t msg, sz = 0;
	const uint8_t *v;
	uint32_t result = ~0u, error = ~0u;

	if (length < 7) {
		return;
	}
	msg = (uint16_t)(m[3] | m[4] << 8);
	if (m[0] == 2) {
		if ((v = qmi_tlv(m, length, 2, &sz)) != NULL && sz >= 4) {
			result = (uint32_t)(v[0] | v[1] << 8);
			error = (uint32_t)(v[2] | v[3] << 8);
		}
		tell("mpss: dsd: < answer %#x: result %u, error %u%s\n", msg, result, error, wds_error_name(error));
		if (msg == DSD_BIND_SUBSCRIPTION && dsd_step == 1) {
			dsd_send_next();
		} else if (msg == DSD_NOTIFY_DATA_SETTING && dsd_step == 2) {
			dsd_send_next();
		} else if (msg == DSD_NOTIFY_DATA_SETTING && dsd_step == 3) {
			dsd_done = true;
			wds_advance();
			wds6_advance();
		}
	} else if (m[0] == 4 && dsd_ind_logged < 8) {
		dsd_ind_logged++;
		tell("mpss: dsd: < indication %#x (%u B)\n", msg, (unsigned)length);
	}
}

static void
dsd_server(__unused void *context, bool arrived, uint32_t service, __unused uint32_t version, __unused uint32_t instance, uint32_t node,
    uint32_t port)
{
	if (service != QMI_DSD) {
		return;
	}
	if (arrived) {
		dsd_node = node;
		dsd_port_number = port;
		dsd_send_init();
	} else if (node == dsd_node && port == dsd_port_number) {
		dsd_node = dsd_port_number = 0;
	}
}

static void
wds_open(void)
{
	if (wds_port == NULL && wds_want_v4() && !option("modem_data_off")) {
		wds_port = qrtr_open(wds_receive, wds_server, NULL);
		if (wds_port != NULL) {
			qrtr_lookup(wds_port, QMI_WDS, 0, 0);
		}
	}
	if (wds6_port == NULL && wds_want_v6() && !option("modem_data_off")) {
		wds6_port = qrtr_open(wds6_receive, wds6_server, NULL);
		if (wds6_port != NULL) {
			qrtr_lookup(wds6_port, QMI_WDS, 0, 0);
		}
	}
	if (dpm_port == NULL && !option("modem_dpm_off") && !option("modem_data_off")) {
		dpm_port = qrtr_open(dpm_receive, dpm_server, NULL);
		if (dpm_port != NULL) {
			qrtr_lookup(dpm_port, QMI_DPM, 0, 0);
		}
	}
	if (wda_port == NULL && !option("modem_wda_off") && !option("modem_data_off")) {
		wda_port = qrtr_open(wda_receive, wda_server, NULL);
		if (wda_port != NULL) {
			qrtr_lookup(wda_port, QMI_WDA, 0, 0);
		}
	}
	if (dsd_port == NULL && ipa_version >= 50 && !option("modem_dsd_off") && !option("modem_data_off")) {
		dsd_port = qrtr_open(dsd_receive, dsd_server, NULL);
		if (dsd_port != NULL) {
			qrtr_lookup(dsd_port, QMI_DSD, 0, 0);
		}
	}
}

/*
 * The data session, step by step, idempotent and retry-aware: bind the client to the mux once,
 * then -- only once NAS is registered, and the packet domain has had a moment to attach -- start
 * the session, retrying every few seconds while it is refused (error 70 right after registration
 * means the packet domain is not attached yet). Called from nas_changed(), from the bind reply,
 * and every second from step_nas's loop. From the link's thread.
 */
#define WDS_RETRY_US          6000000ull
#define WDS_RETRY_SLOW_US     30000000ull
#define WDS_START_TIMEOUT_US  15000000ull
static void
wds_advance(void)
{
	uint8_t mux = hakios_cell_mux();
	uint8_t bind[7 + 11 + 4] = { 0, 0x44, 0, WDS_BIND_MUX_DATA_PORT & 0xff, WDS_BIND_MUX_DATA_PORT >> 8, 15, 0,
		0x10, 8, 0, DATA_ENDPOINT_EMBEDDED, 0, 0, 0, DATA_ENDPOINT_INTERFACE, 0, 0, 0,
		0x11, 1, 0, mux };
	uint64_t retry_us = wds_fail_count >= 6 ? WDS_RETRY_SLOW_US : WDS_RETRY_US;

	if (modem_dead || !wds_want_v4() || wds_port == NULL || wds_port_number == 0 || wds_up ||
	    cellular_mode_applied != 0 || (cellular_mode & (MODE_DATA_OFF | MODE_AIRPLANE)) != 0) {
		return;
	}
	if (data_setup_began == 0) {
		data_setup_began = now_us();
	}
	/* the port mapping and the data format first (or 20 s for them); a WDA that never came is not waited for */
	if (!wds_bind_sent && now_us() - data_setup_began < 20000000ull) {
		if (!option("modem_dpm_off") && !dpm_done) {
			return;
		}
		if (!option("modem_wda_off") && wda_port_number != 0 && !wda_done) {
			wda_send_format();      /* (if DPM answered before WDA was there) */
			return;
		}
		if (ipa_version >= 50 && !option("modem_dsd_off") && dsd_port_number != 0 && !dsd_done) {
			return;
		}
	}
	/* bind once (unless modem_data_nobind), before or after registration */
	if (!wds_bind_sent && !option("modem_data_nobind")) {
		uint16_t tb = wds_next_txn();
		int rc;
		/* (the link's thread and the steps' both come here: one bind, sent by whichever takes the flag first) */
		if (__atomic_exchange_n(&wds_bind_sent, true, __ATOMIC_SEQ_CST)) {
			return;
		}
		bind[1] = (uint8_t)tb;
		bind[2] = (uint8_t)(tb >> 8);
		wds_last_try = now_us();
		tell("mpss: wds: about to bind the client to mux %u of the embedded port (the IPA, txn %u)\n", mux, tb);
		rc = qrtr_send(wds_port, wds_node, wds_port_number, bind, sizeof(bind));
		if (rc != 0) {
			tell("mpss: wds: bind mux send failed (%d)\n", rc);
			wds_bind_sent = false;
		}
		return;
	}
	/* Wait for WDS_BIND_SUBSCRIPTION + WDS_SET_IP_FAMILY answers (or 3 s) before starting. */
	if (!option("modem_data_nobind") && (!wds_bind_sub_done || !wds_ip_family_done) &&
	    now_us() - wds_last_try < 3000000ull) {
		return;
	}
	/* Proactively fetch the modem's 3GPP profile list once bound so any carrier's profile index is known before START. */
	if (!wds_profiles_queried && wds_registered) {
		wds_profiles_queried = true;
		apn_ask_list();
		return;
	}
	if (apn_asked_at != 0 && now_us() - apn_asked_at < 10000000ull) {
		return;
	}
	/* Skip empty default-profile START when the modem's 3GPP profile list already gives a data APN (e.g. profile 1 "jionet"). */
	if (wds_profiles_queried && apn_asked_at == 0 && apn_turn == 0 && apn_list.count > 0) {
		char forced_apn[64] = "";
		struct apn_choice probe = { 0 };

		if (!(PE_parse_boot_argn("modem_apn", forced_apn, sizeof(forced_apn)) && forced_apn[0] != 0) &&
		    apn_choose(&apn_list, cellular_iccid, cellular_mcc, cellular_mnc, 0, &probe)) {
			apn_turn = 1;
		}
	}
	/* Hint once if registered with ims=1 for 15 s and the modem never opened IMS DCM (0x20). */
	if (wds_registered && option("ims") && !ims_missing_dcm_logged) {
		if (wds_registered_at == 0) {
			wds_registered_at = now_us();
		} else if (!ims_dcm_wanted && now_us() - wds_registered_at >= 15000000ull) {
			ims_missing_dcm_logged = true;
			tell("mpss: ims: note: registered for 15 s with ims=1, yet modem has not sent DCM 0x20 (\"ims\")\n");
		}
	}
	/* Unwedge wds_start_pending if the modem never answered START_NETWORK_INTERFACE (e.g., 143456.txt:5311). */
	if (wds_start_pending && wds_start_sent_at != 0 && now_us() - wds_start_sent_at >= WDS_START_TIMEOUT_US) {
		char rings[220];

		rings[0] = 0;
		hakios_ipa_rings(rings, sizeof(rings));
		tell("mpss: wds: no answer to START_NETWORK_INTERFACE after %llu ms (variant %u; aborting stale txn & cycling)\n",
		    (unsigned long long)((now_us() - wds_start_sent_at) / 1000), wds_start_variant);
		if (rings[0] != 0) {
			tell("mpss: wds: timeout GSI: %s\n", rings);
		}
		wds_timeout_count++;
		wds_fail_count++;
		wds_abort_pending("START timeout");
		wds_start_pending = false;
		wds_start_sent_at = 0;
		wds_ask_status_and_settings();
		if (!wds_profiles_queried) {
			wds_profiles_queried = true;
			apn_ask_list();
		}
		if (wds_start_variant < 2) {
			wds_start_variant++;
		} else {
			wds_start_variant = 0;
			apn_next();
		}
		wds_last_try = now_us();
		return;
	}
	/* start the session only once registered, and retry with backoff while it is refused */
	if (wds_registered && !wds_start_pending && now_us() - wds_last_try >= retry_us) {
		if (__atomic_exchange_n(&wds_start_pending, true, __ATOMIC_SEQ_CST)) {
			return;                 /* (the other thread is starting it) */
		}
		wds_last_try = now_us();
		wds_start_sent_at = wds_last_try;
		wds_send_start();
	}
}

static uint8_t
wds_find_profile(const char *apn)
{
	if (apn == NULL || apn[0] == 0) {
		return 0;
	}
	for (unsigned i = 0; i < apn_list.count && i < APN_PROFILES; i++) {
		if (apn_same(apn_list.profile[i].apn, apn)) {
			return apn_list.profile[i].number;
		}
	}
	return 0;
}

static unsigned
wds_put_named_apn_tlvs(uint8_t *request, unsigned at)
{
	request[at++] = 0x16; request[at++] = 1; request[at++] = 0; request[at++] = 0;      /* authentication: none */
	if (!wds_named_bare) {
		request[at++] = 0x35; request[at++] = 1; request[at++] = 0; request[at++] = 1;  /* call type: embedded */
		request[at++] = 0x39; request[at++] = 1; request[at++] = 0; request[at++] = 1;
		request[at++] = 0x3c; request[at++] = 1; request[at++] = 0; request[at++] = 1;
	}
	return at;
}

static unsigned
wds_encode_start(uint8_t *request, uint16_t txn, uint8_t ip_fam, uint8_t variant, bool named_bare, bool skip_profile,
    unsigned forced_failed, uint8_t *out_matched_prof, char out_apn[64], bool *out_forced, struct apn_choice *out_choice)
{
	unsigned at = 7;
	uint8_t matched_prof = 0;
	bool forced = PE_parse_boot_argn("modem_apn", out_apn, 64) && out_apn[0] != 0;

	bzero(out_choice, sizeof(*out_choice));
	request[0] = 0; request[1] = (uint8_t)txn; request[2] = (uint8_t)(txn >> 8);
	request[3] = WDS_START_NETWORK_INTERFACE & 0xff; request[4] = WDS_START_NETWORK_INTERFACE >> 8;
	if (forced && forced_failed < 2) {
		request[at++] = 0x19; request[at++] = 1; request[at++] = 0; request[at++] = ip_fam;
		matched_prof = skip_profile ? 0 : wds_find_profile(out_apn);
		if (matched_prof != 0) {
			request[at++] = 0x31; request[at++] = 1; request[at++] = 0; request[at++] = matched_prof;
			request[at++] = 0x32; request[at++] = 1; request[at++] = 0; request[at++] = 0xff;
			request[at++] = 0x35; request[at++] = 1; request[at++] = 0; request[at++] = 1;
		} else {
			size_t n = strlen(out_apn);

			request[at++] = 0x14; request[at++] = (uint8_t)n; request[at++] = 0;
			memcpy(request + at, out_apn, n);
			at += (unsigned)n;
			request[at++] = 0x16; request[at++] = 1; request[at++] = 0; request[at++] = 0;
			if (!named_bare) {
				request[at++] = 0x35; request[at++] = 1; request[at++] = 0; request[at++] = 1;
				request[at++] = 0x39; request[at++] = 1; request[at++] = 0; request[at++] = 1;
				request[at++] = 0x3c; request[at++] = 1; request[at++] = 0; request[at++] = 1;
			}
		}
	} else if (apn_turn != 0) {
		if (!apn_choose(&apn_list, cellular_iccid, cellular_mcc, cellular_mnc, apn_turn - 1, out_choice)) {
			apn_turn = 0;
			request[at++] = 0x19; request[at++] = 1; request[at++] = 0; request[at++] = ip_fam;
		} else if (out_choice->apn[0] != 0 && (variant == 0 || (variant == 2 && out_choice->profile == 0))) {
			size_t n = strlen(out_choice->apn);

			request[at++] = 0x14; request[at++] = (uint8_t)n; request[at++] = 0;
			memcpy(request + at, out_choice->apn, n);
			at += (unsigned)n;
			request[at++] = 0x16; request[at++] = 1; request[at++] = 0; request[at++] = 0;
			request[at++] = 0x19; request[at++] = 1; request[at++] = 0; request[at++] = ip_fam;
			request[at++] = 0x35; request[at++] = 1; request[at++] = 0; request[at++] = 1;
			request[at++] = 0x39; request[at++] = 1; request[at++] = 0; request[at++] = 1;
			request[at++] = 0x3c; request[at++] = 1; request[at++] = 0; request[at++] = 1;
		} else if (out_choice->apn[0] != 0 && variant == 1) {
			size_t n = strlen(out_choice->apn);

			request[at++] = 0x14; request[at++] = (uint8_t)n; request[at++] = 0;
			memcpy(request + at, out_choice->apn, n);
			at += (unsigned)n;
			request[at++] = 0x16; request[at++] = 1; request[at++] = 0; request[at++] = 0;
			request[at++] = 0x19; request[at++] = 1; request[at++] = 0; request[at++] = ip_fam;
		} else if (out_choice->profile != 0) {
			request[at++] = 0x19; request[at++] = 1; request[at++] = 0; request[at++] = ip_fam;
			request[at++] = 0x31; request[at++] = 1; request[at++] = 0; request[at++] = out_choice->profile;
			request[at++] = 0x32; request[at++] = 1; request[at++] = 0; request[at++] = 0xff;
			request[at++] = 0x35; request[at++] = 1; request[at++] = 0; request[at++] = 1;
		} else {
			request[at++] = 0x19; request[at++] = 1; request[at++] = 0; request[at++] = ip_fam;
		}
	} else {
		request[at++] = 0x19; request[at++] = 1; request[at++] = 0; request[at++] = ip_fam;
	}
	request[5] = (uint8_t)(at - 7); request[6] = (uint8_t)((at - 7) >> 8);
	*out_matched_prof = matched_prof;
	*out_forced = forced;
	return at;
}

static void
wds_send_start(void)
{
	uint8_t request[7 + 4 + 3 + 120];
	unsigned at;
	uint16_t txn = wds_next_txn();
	uint8_t ip_fam = wds_ip_family_pref();
	uint8_t matched_prof = 0;
	uint32_t forced_var = 0;
	uint8_t variant = PE_parse_boot_argn("modem_wds_variant", &forced_var, sizeof(forced_var)) && forced_var <= 2 ?
	    (uint8_t)forced_var : wds_start_variant;
	char apn[64] = "";
	struct apn_choice choice;
	bool forced = false;
	int rc;

	if (modem_dead || wds_port == NULL || wds_port_number == 0) {
		wds_start_pending = false;
		wds_start_sent_at = 0;
		return;
	}
	at = wds_encode_start(request, txn, ip_fam, variant, wds_named_bare, wds_forced_skip_profile,
	    wds_forced_apn_failed, &matched_prof, apn, &forced, &choice);
	wds_start_txn = txn;
	if (matched_prof != 0) {
		tell("mpss: wds: about to start the data session (IPv%u, txn %u, profile %u for APN \"%s\")\n",
		    (unsigned)ip_fam, txn, matched_prof, apn);
	} else if (apn_turn != 0 && !(forced && wds_forced_apn_failed < 2)) {
		tell("mpss: wds: about to start the data session (IPv%u, txn %u, choice %u v%u: profile %u, APN \"%s\")\n",
		    (unsigned)ip_fam, txn, apn_turn, variant, choice.profile, choice.apn);
	} else {
		tell("mpss: wds: about to start the data session (IPv%u, txn %u, %s%s%s)\n",
		    (unsigned)ip_fam, txn, (forced && wds_forced_apn_failed < 2) ? "APN " : "the default profile",
		    (forced && wds_forced_apn_failed < 2) ? apn : "",
		    (forced && wds_forced_apn_failed < 2 && wds_named_bare) ? " (bare)" : "");
	}
	{
		char hex[3 * 64 + 1];
		unsigned hn = 0;

		for (unsigned i = 0; i < at && i < 64 && hn + 4 < sizeof(hex); i++) {
			hn += (unsigned)snprintf(hex + hn, sizeof(hex) - hn, "%s%02x", i ? " " : "", request[i]);
		}
		tell("mpss: wds: > START %u B: %s%s\n", at, hex, at > 64 ? " ..." : "");
	}
	rc = qrtr_send(wds_port, wds_node, wds_port_number, request, at);
	if (rc != 0) {
		tell("mpss: wds: START_NETWORK_INTERFACE send failed (%d); will retry\n", rc);
		wds_start_pending = false;
		wds_start_sent_at = 0;
		wds_start_txn = 0;
	}
}

/* ---- secondary IPv6 WDS client (dual-stack on the same mux as wds) ---- */

static void
wds6_send_bind_sub(uint8_t phase)
{
	uint16_t ts = wds_next_txn();
	uint8_t af[14] = { 0, (uint8_t)ts, (uint8_t)(ts >> 8), WDS_BIND_SUBSCRIPTION & 0xff, WDS_BIND_SUBSCRIPTION >> 8, 7, 0,
		0x01, 4, 0, 1, 0, 0, 0 };

	if (wds6_port == NULL || wds6_port_number == 0 || modem_dead) {
		return;
	}
	wds6_bind_sub_phase = phase;
	tell("mpss: wds6: binding IPv6 client to subscription 1 (0x00af #%u, txn %u)\n", (unsigned)phase + 1u, ts);
	if (qrtr_send(wds6_port, wds6_node, wds6_port_number, af, sizeof(af)) != 0) {
		wds6_bind_sub_done = true;
		wds6_ip_family_done = (phase != 0);
	}
}

static void
wds6_send_start(void)
{
	uint8_t request[7 + 4 + 3 + 120];
	unsigned at;
	uint16_t txn = wds_next_txn();
	uint8_t matched_prof = 0;
	uint32_t forced_var = 0;
	uint8_t variant = PE_parse_boot_argn("modem_wds_variant", &forced_var, sizeof(forced_var)) && forced_var <= 2 ?
	    (uint8_t)forced_var : wds6_start_variant;
	char apn[64] = "";
	struct apn_choice choice;
	bool forced = false;
	char hex[3 * 64 + 1];
	unsigned hn = 0;

	if (modem_dead || wds6_port == NULL || wds6_port_number == 0) {
		wds6_start_pending = false;
		wds6_start_sent_at = 0;
		return;
	}
	at = wds_encode_start(request, txn, 6, variant, wds6_named_bare, wds6_forced_skip_profile,
	    wds6_forced_apn_failed, &matched_prof, apn, &forced, &choice);
	wds6_start_txn = txn;
	for (unsigned i = 0; i < at && i < 64 && hn + 4 < sizeof(hex); i++) {
		hn += (unsigned)snprintf(hex + hn, sizeof(hex) - hn, "%s%02x", i ? " " : "", request[i]);
	}
	tell("mpss: wds6: about to start IPv6 session (txn %u, mux %u, v%u): %u B: %s%s\n",
	    txn, hakios_cell_mux(), variant, at, hex, at > 64 ? " ..." : "");
	if (qrtr_send(wds6_port, wds6_node, wds6_port_number, request, at) != 0) {
		wds6_start_pending = false;
		wds6_start_sent_at = 0;
		wds6_start_txn = 0;
	}
}

static void
wds6_ask_settings(void)
{
	uint16_t t = wds_next_txn();
	uint8_t ask[14] = { 0, (uint8_t)t, (uint8_t)(t >> 8), WDS_GET_CURRENT_SETTINGS & 0xff, WDS_GET_CURRENT_SETTINGS >> 8, 7, 0,
		0x10, 4, 0, 0x10, 0xa3, 0x40, 0x02 };

	if (wds6_port != NULL && wds6_port_number != 0 && !modem_dead) {
		(void)qrtr_send(wds6_port, wds6_node, wds6_port_number, ask, sizeof(ask));
	}
}

static void wds6_receive(void *context, uint32_t node, uint32_t port, const void *data, size_t length);
static void wds6_server(void *context, bool arrived, uint32_t service, uint32_t version, uint32_t instance, uint32_t node,
    uint32_t port);

static void
wds6_reopen_client(const char *why)
{
	if (modem_dead || wds6_reopen_count >= 4) {
		return;
	}
	wds6_reopen_count++;
	tell("mpss: wds6: reopening fresh IPv6 WDS client #%u (%s)\n", wds6_reopen_count, why);
	if (wds6_port != NULL) {
		qrtr_close(wds6_port);
		wds6_port = NULL;
	}
	wds6_node = wds6_port_number = 0;
	wds6_bind_sent = wds6_bind_sub_done = wds6_b0_done = wds6_ip_family_done = false;
	wds6_bind_sub_phase = 0;
	wds6_bound = wds6_start_pending = false;
	wds6_start_sent_at = 0;
	wds6_start_txn = 0;
	wds6_no_effect_count = 0;
	wds6_start_variant = 0;
	wds6_last_try = now_us();
	wds6_port = qrtr_open(wds6_receive, wds6_server, NULL);
	if (wds6_port != NULL) {
		qrtr_lookup(wds6_port, QMI_WDS, 0, 0);
	}
}

static void
wds6_abort_pending(const char *why)
{
	if (wds6_port == NULL || wds6_port_number == 0 || modem_dead) {
		return;
	}
	if (wds6_start_txn != 0) {
		uint16_t ta = wds_next_txn(), ts = wds6_start_txn;
		uint8_t ab[12] = { 0, (uint8_t)ta, (uint8_t)(ta >> 8), WDS_ABORT & 0xff, WDS_ABORT >> 8, 5, 0,
			0x01, 2, 0, (uint8_t)ts, (uint8_t)(ts >> 8) };

		tell("mpss: wds6: aborting stale START txn %u (%s)\n", ts, why);
		(void)qrtr_send(wds6_port, wds6_node, wds6_port_number, ab, sizeof(ab));
		wds6_start_txn = 0;
	}
}

static void
wds6_advance(void)
{
	uint8_t mux = hakios_cell_mux();
	uint64_t retry_us = wds6_fail_count >= 6 ? WDS_RETRY_SLOW_US : WDS_RETRY_US;

	if (modem_dead || !wds_want_v6() || wds6_port == NULL || wds6_port_number == 0 || wds6_up ||
	    cellular_mode_applied != 0 || (cellular_mode & (MODE_DATA_OFF | MODE_AIRPLANE)) != 0) {
		return;
	}
	if (data_setup_began == 0) {
		data_setup_began = now_us();
	}
	if (!wds6_bind_sent && now_us() - data_setup_began < 20000000ull) {
		if (!option("modem_dpm_off") && !dpm_done) {
			return;
		}
		if (!option("modem_wda_off") && wda_port_number != 0 && !wda_done) {
			return;
		}
		if (ipa_version >= 50 && !option("modem_dsd_off") && dsd_port_number != 0 && !dsd_done) {
			return;
		}
	}
	if (!wds6_bind_sent && !option("modem_data_nobind")) {
		uint16_t tb = wds_next_txn();
		uint8_t bind[7 + 11 + 4] = { 0, (uint8_t)tb, (uint8_t)(tb >> 8), WDS_BIND_MUX_DATA_PORT & 0xff,
			WDS_BIND_MUX_DATA_PORT >> 8, 15, 0,
			0x10, 8, 0, DATA_ENDPOINT_EMBEDDED, 0, 0, 0, DATA_ENDPOINT_INTERFACE, 0, 0, 0,
			0x11, 1, 0, mux };

		if (__atomic_exchange_n(&wds6_bind_sent, true, __ATOMIC_SEQ_CST)) {
			return;
		}
		wds6_last_try = now_us();
		tell("mpss: wds6: about to bind IPv6 client to mux %u of the embedded port (the IPA)\n", mux);
		if (qrtr_send(wds6_port, wds6_node, wds6_port_number, bind, sizeof(bind)) != 0) {
			wds6_bind_sent = false;
		}
		return;
	}
	if (!option("modem_data_nobind") && (!wds6_bind_sub_done || !wds6_ip_family_done) &&
	    now_us() - wds6_last_try < 3000000ull) {
		return;
	}
	/* Share the modem's 3GPP profile query with wds4 when dual-stack; query ourselves in IPv6-only mode. */
	if (wds_want_v4() && wds_port_number != 0 && !wds_profiles_queried) {
		return;
	}
	if (!wds_profiles_queried && wds_registered) {
		wds_profiles_queried = true;
		apn_ask_list();
		return;
	}
	if (apn_asked_at != 0 && now_us() - apn_asked_at < 10000000ull) {
		return;
	}
	if (wds_profiles_queried && apn_asked_at == 0 && apn_turn == 0 && apn_list.count > 0) {
		char forced_apn[64] = "";
		struct apn_choice probe = { 0 };

		if (!(PE_parse_boot_argn("modem_apn", forced_apn, sizeof(forced_apn)) && forced_apn[0] != 0) &&
		    apn_choose(&apn_list, cellular_iccid, cellular_mcc, cellular_mnc, 0, &probe)) {
			apn_turn = 1;
		}
	}
	if (wds6_start_pending && wds6_start_sent_at != 0 && now_us() - wds6_start_sent_at >= WDS_START_TIMEOUT_US) {
		tell("mpss: wds6: no answer to IPv6 START after %llu ms (variant %u; aborting)\n",
		    (unsigned long long)((now_us() - wds6_start_sent_at) / 1000), wds6_start_variant);
		wds6_timeout_count++;
		wds6_fail_count++;
		wds6_abort_pending("START timeout");
		wds6_start_pending = false;
		wds6_start_sent_at = 0;
		if (wds6_start_variant < 2) {
			wds6_start_variant++;
		} else {
			wds6_start_variant = 0;
		}
		wds6_last_try = now_us();
		return;
	}
	if (wds_registered && !wds6_start_pending && now_us() - wds6_last_try >= retry_us) {
		if (__atomic_exchange_n(&wds6_start_pending, true, __ATOMIC_SEQ_CST)) {
			return;
		}
		wds6_last_try = now_us();
		wds6_start_sent_at = wds6_last_try;
		wds6_send_start();
	}
}

static void
wds6_receive(__unused void *context, __unused uint32_t node, __unused uint32_t port, const void *data, size_t length)
{
	const uint8_t *m = data;
	uint16_t size = 0, message;
	const uint8_t *v;

	if (length < 7) {
		return;
	}
	probe_dump("wds6", m, length);
	message = (uint16_t)(m[3] | m[4] << 8);
	if (m[0] == 4 && message == WDS_PACKET_SERVICE_STATUS && (v = qmi_tlv(m, length, 0x01, &size)) != NULL && size >= 1) {
		wds6_last_packet_status = v[0];
		tell("mpss: wds6: packet service status ind: %u\n", v[0]);
		if (v[0] == 2 && !wds6_up) {
			wds6_start_pending = false;
			wds6_start_sent_at = 0;
			wds6_ask_settings();
		} else if (v[0] == 1 && wds6_up) {
			uint8_t z[16] = { 0 };

			wds6_handle = 0;
			wds6_up = false;
			wds6_start_pending = false;
			wds6_start_sent_at = 0;
			if (!wds_up) {
				cellular_data = 0;
			}
			cellular_ip6[0] = cellular_dns6[0] = 0;
			hakios_cell_session_v6(false, z, 0, z, z, z, 0);
			wds6_last_try = now_us();
		}
	} else if (m[0] == 2 && message == WDS_BIND_MUX_DATA_PORT) {
		uint32_t result = ~0u, error = ~0u;

		if ((v = qmi_tlv(m, length, 2, &size)) != NULL && size >= 4) {
			result = (uint32_t)(v[0] | v[1] << 8);
			error = (uint32_t)(v[2] | v[3] << 8);
		}
		wds6_bound = result == 0;
		tell("mpss: wds6: IPv6 client %s to mux %u (result %u, error %u%s)\n",
		    wds6_bound ? "bound" : "NOT BOUND", hakios_cell_mux(), result, error, wds_error_name(error));
		wds6_send_bind_sub(0);
		wds6_last_try = now_us();
		wds6_advance();
	} else if (m[0] == 2 && message == WDS_BIND_SUBSCRIPTION) {
		uint32_t result = ~0u, error = ~0u;

		if ((v = qmi_tlv(m, length, 2, &size)) != NULL && size >= 4) {
			result = (uint32_t)(v[0] | v[1] << 8);
			error = (uint32_t)(v[2] | v[3] << 8);
		}
		tell("mpss: wds6: bind subscription (0x00af #%u): result %u, error %u%s\n",
		    (unsigned)wds6_bind_sub_phase + 1u, result, error, wds_error_name(error));
		if (wds6_bind_sub_phase == 0) {
			uint16_t t = wds_next_txn();
			uint8_t fam[11] = { 0, (uint8_t)t, (uint8_t)(t >> 8), WDS_SET_IP_FAMILY & 0xff, WDS_SET_IP_FAMILY >> 8, 4, 0,
				0x01, 1, 0, 6 };

			wds6_bind_sub_done = true;
			if (qrtr_send(wds6_port, wds6_node, wds6_port_number, fam, sizeof(fam)) != 0) {
				wds6_ip_family_done = true;
			}
		} else {
			wds6_ip_family_done = true;
		}
		wds6_advance();
	} else if (m[0] == 2 && message == WDS_SET_IP_FAMILY) {
		uint32_t result = ~0u, error = ~0u;

		if ((v = qmi_tlv(m, length, 2, &size)) != NULL && size >= 4) {
			result = (uint32_t)(v[0] | v[1] << 8);
			error = (uint32_t)(v[2] | v[3] << 8);
		}
		tell("mpss: wds6: IPv6 family %s (result %u, error %u%s)\n",
		    result == 0 ? "set" : "not set", result, error, wds_error_name(error));
		if (ipa_version >= 50 && !option("modem_wds_no_b0")) {
			uint16_t tb = wds_next_txn();
			uint8_t b0[7] = { 0, (uint8_t)tb, (uint8_t)(tb >> 8), WDS_GET_DEFAULT_PROFILE_NUM & 0xff,
				WDS_GET_DEFAULT_PROFILE_NUM >> 8, 0, 0 };

			if (qrtr_send(wds6_port, wds6_node, wds6_port_number, b0, sizeof(b0)) != 0) {
				wds6_b0_done = true;
				wds6_ip_family_done = true;
			}
		} else {
			wds6_b0_done = true;
			wds6_ip_family_done = true;
		}
		wds6_advance();
	} else if (m[0] == 2 && message == WDS_GET_DEFAULT_PROFILE_NUM) {
		wds6_b0_done = true;
		wds6_send_bind_sub(1);
		wds6_advance();
	} else if (m[0] == 2 && message == WDS_GET_PROFILE_LIST) {
		bzero(&apn_list, sizeof(apn_list));
		apn_read = 0;
		if ((v = qmi_tlv(m, length, 0x01, &size)) != NULL && size >= 1) {
			unsigned pos = 1;

			for (unsigned i = 0; i < v[0] && pos + 3 <= size && apn_list.count < APN_PROFILES; i++) {
				if (v[pos] == 0) {
					apn_list.profile[apn_list.count++].number = v[pos + 1];
				}
				pos += 3u + v[pos + 2];
			}
		}
		apn_ask_next();
	} else if (m[0] == 2 && message == WDS_PROFILE_SETTINGS) {
		if (apn_read < apn_list.count) {
			char *apn = apn_list.profile[apn_read].apn;

			if ((v = qmi_tlv(m, length, 0x14, &size)) != NULL && size < sizeof(apn_list.profile[0].apn)) {
				memcpy(apn, v, size);
				apn[size] = 0;
			}
			apn_read++;
		}
		apn_ask_next();
	} else if (m[0] == 2 && message == WDS_START_NETWORK_INTERFACE) {
		uint32_t result = ~0u, error = ~0u, reason = ~0u, verbose_type = 0, verbose = 0;

		wds6_start_sent_at = 0;
		wds6_start_txn = 0;
		if ((v = qmi_tlv(m, length, 2, &size)) != NULL && size >= 4) {
			result = (uint32_t)(v[0] | v[1] << 8);
			error = (uint32_t)(v[2] | v[3] << 8);
		}
		if ((v = qmi_tlv(m, length, 0x10, &size)) != NULL && size >= 2) {
			reason = (uint32_t)(v[0] | v[1] << 8);
		}
		if ((v = qmi_tlv(m, length, 0x11, &size)) != NULL && size >= 4) {
			verbose_type = (uint32_t)(v[0] | v[1] << 8);
			verbose = (uint32_t)(v[2] | v[3] << 8);
		}
		if (result == 0 && (v = qmi_tlv(m, length, 0x01, &size)) != NULL && size >= 4) {
			wds6_handle = (uint32_t)(v[0] | v[1] << 8 | v[2] << 16 | v[3] << 24);
			wds6_no_effect_count = wds6_timeout_count = wds6_fail_count = wds6_forced_apn_failed = 0;
			wds6_start_variant = 0;
			wds6_named_bare = false;
			tell("mpss: wds6: THE IPv6 DATA SESSION IS STARTED (handle %#x); asking settings\n", wds6_handle);
			wds6_ask_settings();
		} else {
			wds6_fail_count++;
			tell("mpss: wds6: IPv6 session refused: result %u, error %u%s, reason %u (type %u, %u)\n",
			    result, error, wds_error_name(error), reason, verbose_type, verbose);
			if (error == 26) {
				wds6_no_effect_count++;
				wds6_ask_settings();
				if (wds6_no_effect_count >= 2 && !wds6_up) {
					wds6_start_pending = false;
					wds6_reopen_client("persistent NO_EFFECT");
					return;
				}
			} else if (verbose_type == 2 && verbose == 263) {
				if (!wds6_forced_skip_profile) {
					wds6_forced_skip_profile = true;
				} else if (!wds6_named_bare) {
					wds6_named_bare = true;
				} else {
					wds6_named_bare = false;
					wds6_forced_apn_failed++;
				}
			}
			wds6_start_pending = false;
			wds6_last_try = now_us();
		}
	} else if (m[0] == 2 && message == WDS_ABORT) {
		uint32_t result = ~0u, error = ~0u;

		if ((v = qmi_tlv(m, length, 2, &size)) != NULL && size >= 4) {
			result = (uint32_t)(v[0] | v[1] << 8);
			error = (uint32_t)(v[2] | v[3] << 8);
		}
		tell("mpss: wds6: ABORT answer: result %u, error %u%s\n", result, error, wds_error_name(error));
		if (error == 22 && wds6_timeout_count > 0 && !wds6_up) {
			wds6_reopen_client("ABORT returned INVALID_TX_ID after START timeout");
		}
	} else if (m[0] == 2 && message == WDS_GET_CURRENT_SETTINGS) {
		uint8_t addr[16] = { 0 }, gw[16] = { 0 }, dns1[16] = { 0 }, dns2[16] = { 0 };
		uint8_t plen = 0, gw_plen = 0;
		uint32_t mtu = 0;
		bool has_addr = false, has_d1 = false, has_d2 = false;
		char at[48] = "NONE", gt[48] = "NONE", d1t[48] = "", d2t[48] = "";

		if ((v = qmi_tlv(m, length, 0x25, &size)) != NULL && size >= 17) {
			/* QMI WDS Get Current Settings: TLV 0x25 is IPv6 address + prefix length (verified in op8pro & libqmi). */
			memcpy(addr, v, 16);
			plen = v[16];
			has_addr = true;
			ims_ipv6_text(at, sizeof(at), addr);
		}
		if ((v = qmi_tlv(m, length, 0x26, &size)) != NULL && size >= 17) {
			/* QMI WDS Get Current Settings: TLV 0x26 is IPv6 gateway address + prefix length. */
			memcpy(gw, v, 16);
			gw_plen = v[16];
			ims_ipv6_text(gt, sizeof(gt), gw);
		}
		if ((v = qmi_tlv(m, length, 0x27, &size)) != NULL && size >= 16) {
			memcpy(dns1, v, 16);
			has_d1 = true;
			ims_ipv6_text(d1t, sizeof(d1t), dns1);
		}
		if ((v = qmi_tlv(m, length, 0x28, &size)) != NULL && size >= 16) {
			memcpy(dns2, v, 16);
			has_d2 = true;
			ims_ipv6_text(d2t, sizeof(d2t), dns2);
		}
		if ((v = qmi_tlv(m, length, 0x29, &size)) != NULL && size >= 4) {
			mtu = (uint32_t)(v[0] | v[1] << 8 | v[2] << 16 | v[3] << 24);
		}
		if (has_addr) {
			snprintf(cellular_ip6, sizeof(cellular_ip6), "%s", at);
			snprintf(cellular_dns6, sizeof(cellular_dns6), "%s%s%s", has_d1 ? d1t : "", (has_d1 && has_d2) ? " " : "", has_d2 ? d2t : "");
			if (mtu != 0 && (cellular_mtu == 0 || (int)mtu < cellular_mtu)) {
				cellular_mtu = (int)mtu;
			}
			cellular_data = 1;
			wds6_up = true;
		}
		tell("mpss: wds6: THE IPv6 DATA SESSION'S SETTINGS: %s/%u, gw %s/%u, DNS %s %s, MTU %u\n",
		    at, plen, gt, gw_plen, d1t, d2t, mtu);
		if (has_addr) {
			hakios_cell_session_v6(true, addr, plen, gw, dns1, dns2, mtu);
		}
	}
}

static void
wds6_server(__unused void *context, bool arrived, uint32_t service, __unused uint32_t version, __unused uint32_t instance,
    uint32_t node, uint32_t port)
{
	if (service != QMI_WDS) {
		return;
	}
	if (arrived) {
		wds6_node = node;
		wds6_port_number = port;
	} else if (node == wds6_node && port == wds6_port_number) {
		wds6_node = wds6_port_number = 0;
	}
}

static void
wds6_close(void)
{
	uint8_t z[16] = { 0 };

	if (wds6_port != NULL) {
		qrtr_close(wds6_port);
		wds6_port = NULL;
	}
	wds6_node = wds6_port_number = 0;
	wds6_up = wds6_bound = wds6_bind_sent = wds6_bind_sub_done = wds6_b0_done = wds6_ip_family_done = false;
	wds6_start_pending = false;
	wds6_bind_sub_phase = 0;
	wds6_last_try = wds6_start_sent_at = 0;
	wds6_handle = 0;
	wds6_start_txn = 0;
	wds6_fail_count = wds6_no_effect_count = wds6_timeout_count = wds6_forced_apn_failed = wds6_reopen_count = 0;
	wds6_start_variant = wds6_last_packet_status = 0;
	wds6_named_bare = wds6_forced_skip_profile = false;
	if (cellular_ip6[0] != 0) {
		hakios_cell_session_v6(false, z, 0, z, z, z, 0);
	}
	cellular_ip6[0] = cellular_dns6[0] = 0;
}

static void
apn_ask_list(void)
{
	uint8_t ask[11] = { 0, 0x48, 0, WDS_GET_PROFILE_LIST & 0xff, WDS_GET_PROFILE_LIST >> 8, 4, 0, 0x10, 1, 0, 0 };
	struct hakios_qrtr_port *p = wds_port != NULL && wds_port_number != 0 ? wds_port : wds6_port;
	uint32_t node = wds_port != NULL && wds_port_number != 0 ? wds_node : wds6_node;
	uint32_t pnum = wds_port != NULL && wds_port_number != 0 ? wds_port_number : wds6_port_number;

	bzero(&apn_list, sizeof(apn_list));
	apn_read = 0;
	apn_asked_at = now_us();
	if (p == NULL || pnum == 0 || qrtr_send(p, node, pnum, ask, sizeof(ask)) != 0) {
		apn_asked_at = 0;
	}
}

static void
apn_ask_next(void)
{
	uint8_t ask[12] = { 0, 0x49, 0, WDS_PROFILE_SETTINGS & 0xff, WDS_PROFILE_SETTINGS >> 8, 5, 0, 0x01, 2, 0, 0, 0 };
	struct hakios_qrtr_port *p = wds_port != NULL && wds_port_number != 0 ? wds_port : wds6_port;
	uint32_t node = wds_port != NULL && wds_port_number != 0 ? wds_node : wds6_node;
	uint32_t pnum = wds_port != NULL && wds_port_number != 0 ? wds_port_number : wds6_port_number;

	if (apn_read >= apn_list.count) {
		apn_asked_at = 0;
		return;
	}
	ask[11] = apn_list.profile[apn_read].number;
	if (p == NULL || pnum == 0 || qrtr_send(p, node, pnum, ask, sizeof(ask)) != 0) {
		apn_asked_at = 0;
	}
}

static void
apn_next(void)
{
	apn_turn++;
}

static void
wds_close(void)
{
	if (wds_port != NULL) {
		qrtr_close(wds_port);
		wds_port = NULL;
	}
	if (wda_port != NULL) {
		qrtr_close(wda_port);
		wda_port = NULL;
	}
	if (dpm_port != NULL) {
		qrtr_close(dpm_port);
		dpm_port = NULL;
	}
	if (dsd_port != NULL) {
		qrtr_close(dsd_port);
		dsd_port = NULL;
	}
	wds_node = wds_port_number = wda_node = wda_port_number = dpm_node = dpm_port_number = dsd_node = dsd_port_number = 0;
	dsd_sent = dsd_done = false;
	dsd_step = 0;
	dsd_ind_logged = 0;
	dpm_done = dpm_open = wda_sent = wda_done = false;
	data_setup_began = 0;
	wds_started = wds_up = wds_bound = wda_set = false;
	wds_bind_sent = wds_bind_sub_done = wds_ip_family_done = wds_event_report_sent = wds_start_pending = wds_registered = false;
	wds_last_try = 0;
	wds_start_sent_at = 0;
	wds_start_txn = 0;
	wds_ip_family_override = 0;
	wds_last_packet_status = 0;
	wds_named_bare = false;
	wds_start_variant = 0;
	wds_registered_at = 0;
	ims_missing_dcm_logged = false;
	wds_forced_skip_profile = false;
	wds_no_effect_count = wds_timeout_count = wds_fail_count = wds_forced_apn_failed = wds_reopen_count = 0;
	wds_profiles_queried = false;
	apn_asked_at = 0;
	if (cellular_data) {
		hakios_cell_session(false, 0, 0, 0, 0, 0, 0);
	}
	wds6_close();
	cellular_data = 0;
	cellular_ip[0] = cellular_gateway[0] = cellular_dns[0] = 0;
}

/*
 * ---- the SIM and the network selection, looked at once the modem is online ----
 *
 * Online (cycle 29, 24 October) the modem reported no registration and no search: "registration 0,
 * CS 2, PS 2", no signal. What the modem thinks of the SIM (UIM, service 0xb: Get Card Status 0x2f:
 * the card's state and its applications' states) and of the network selection (NAS Get System
 * Selection Preference 0x34: mode preference, automatic or manual) is asked here, and the modem is
 * told to register automatically (NAS Initiate Network Register 0x22, action 1). Every answer is
 * shown as it comes (modem_sim_probe=0: not).
 */
#define QMI_UIM                 0x0b
#define UIM_GET_CARD_STATUS     0x002f
#define UIM_SWITCH_SLOT         0x0046
#define UIM_CHANGE_PROVISIONING_SESSION 0x0038
static volatile uint32_t sim_slot_ready;        /* the physical slot whose card is READY, found by uim_receive(); 0: none yet */
static volatile bool sim_slot_switched, sim_provisioned, sim_register_again;
#define NAS_INITIATE_NETWORK_REGISTER 0x0022
#define NAS_GET_SYSTEM_SELECTION_PREFERENCE 0x0034
#define NAS_GET_SYSTEM_INFO     0x004d
static struct hakios_qrtr_port *uim_port, *nas2_port;
static uint32_t uim_node, uim_port_number, nas2_node, nas2_port_number;

static void
probe_dump(const char *who, const uint8_t *m, size_t length)
{
	uint32_t result = ~0u, error = ~0u;

	for (size_t at = 7; at + 3 <= length;) {
		uint16_t size = (uint16_t)(m[at + 1] | m[at + 2] << 8);

		if (m[at] == 2 && size == 4 && at + 7 <= length) {
			result = (uint32_t)(m[at + 3] | m[at + 4] << 8);
			error = (uint32_t)(m[at + 5] | m[at + 6] << 8);
		}
		at += 3 + size;
	}
	printf("mpss: %s: < %s %#x, transaction %u, %u bytes: result %u, error %u;", who, m[0] == 2 ? "answer" : m[0] == 4 ? "indication" : "?",
	    m[3] | m[4] << 8, m[1] | m[2] << 8, (unsigned)length, result, error);
	for (size_t i = 0; i < length && i < 64; i++) {
		printf(" %02x", m[i]);
	}
	printf("%s\n", length > 64 ? " ..." : "");
}

static void
uim_receive(__unused void *context, __unused uint32_t node, __unused uint32_t port, const void *data, size_t length)
{
	const uint8_t *m = data;
	uint16_t size = 0;
	const uint8_t *v;

	if (length < 7) {
		return;
	}
	probe_dump("uim", m, length);
	if ((m[3] | m[4] << 8) == UIM_SWITCH_SLOT) {
		tell("mpss: uim: the modem answers the slot switch\n");
		return;
	}
	if ((m[3] | m[4] << 8) == UIM_CHANGE_PROVISIONING_SESSION) {
		tell("mpss: uim: the modem answers the provisioning change: registration will be asked for again\n");
		sim_register_again = true;
		return;
	}
	if ((m[3] | m[4] << 8) != UIM_GET_CARD_STATUS || (v = qmi_tlv(m, length, 0x10, &size)) == NULL || size < 9) {
		return;
	}
	{
		/* card status: four indices of 16 bits, the number of slots, then per slot: the card's state (0 absent, 1 present, 2 error),
		 * UPIN state and retries, PUK retries, error code, the applications' count, and per application: type (1 SIM, 2 USIM, 3 RUIM,
		 * 4 CSIM, 5 ISIM), state (0 unknown, 1 detected, 2 PIN1 wanted, 3 PUK1 wanted, 4 personalization, 5 PIN1 blocked, 6 illegal,
		 * 7 READY), then 11 bytes of personalization and PIN states, and the AID */
		static const char *const card_states[] = { "ABSENT", "PRESENT", "ERROR" };
		static const char *const app_states[] = { "unknown", "detected", "PIN1 WANTED", "PUK1 wanted", "personalization", "PIN1 blocked",
			"illegal", "READY" };
		unsigned at = 8, slots = v[8], first_card = ~0u, primary_gw = (unsigned)(v[0] | v[1] << 8);
		uint8_t ready_aid[1 + 32] = { 0 };     /* the AID (a length, then the bytes) of a READY USIM in logical slot 1 */

		static bool uim_tlv10_dumped, uim_pin_noted;
		if (!uim_tlv10_dumped) {
			char hex[160];
			unsigned n = 0, lim = size < 48 ? size : 48;

			uim_tlv10_dumped = true;
			for (unsigned i = 0; i < lim && n + 4 < sizeof(hex); i++) {
				n += (unsigned)snprintf(hex + n, sizeof(hex) - n, "%s%02x", i ? " " : "", v[i]);
			}
			tell("mpss: uim: TLV 0x10 (%u B, first %u): %s\n", size, lim, hex);
		}
		tell("mpss: uim: the primary GW application is slot %u application %u (0xff: none)\n", v[1], v[0]);
		at = 9;
		for (unsigned slot = 0; slot < slots && at + 6 <= size; slot++) {
			unsigned card = v[at], apps = v[at + 5];

			tell("mpss: uim: SLOT %u: THE CARD IS %s (%u), UPIN state %u, error %u, %u applications\n", slot + 1,
			    card < 3 ? card_states[card] : "?", card, v[at + 1], v[at + 4], apps);
			if (slot == 0) {
				first_card = card;
			}
			at += 6;
			for (unsigned a = 0; a < apps && at + 7 <= size; a++) {
				/* libqmi's "UIM Card Status": type, state, personalization state, feature, retries, unblock retries, the AID
				 * (a length and the bytes), UPIN replaces PIN1, PIN1 state, PIN1 retries, PUK1 retries, PIN2 state, retries, PUK2 */
				unsigned type = v[at], state = v[at + 1], aid = v[at + 6], pin = at + 7 + aid;

				tell("mpss: uim:   application %u: type %u, state %u (%s), PIN1 state %u (0 unknown, 1 enabled not verified, 2 enabled verified, "
				    "3 disabled, 4 blocked, 5 permanently blocked), retries %u\n", a, type, state, state < 8 ? app_states[state] : "?",
				    pin + 1 < size ? v[pin + 1] : 0, pin + 2 < size ? v[pin + 2] : 0);
				if (state == 2 && !uim_pin_noted) {
					uim_pin_noted = true;
					tell("mpss: uim: SIM PIN1 is enabled on the card (disable/unlock in Android Settings; never stored in kernel)\n");
				}
				if (card == 1 && state == 7 && sim_slot_ready == 0) {
					sim_slot_ready = slot + 1;
				}
				/* a USIM (or SIM) in logical slot 1 that is READY, or only "detected" (cycle 37: the card sits in slot 1 with its
				 * application detected and never initialized, as no provisioning session names it): either is provisioned below */
				if (slot == 0 && card == 1 && (state == 7 || state == 1) && (type == 2 || type == 1) && aid <= 32 && at + 7 + aid <= size) {
					ready_aid[0] = (uint8_t)aid;
					memcpy(ready_aid + 1, v + at + 7, aid);
				}
				at += 7 + aid + 7;
			}
		}
		/*
		 * The first (logical) slot is the primary subscription's, the one NAS registers with. On this phone
		 * (cycle 30) the card there is "ERROR" while the SIM sits READY in slot 2: logical slot 1 is pointed at
		 * physical slot 2 (UIM Switch Slot: TLV 1 the logical slot, TLV 2 the physical one, both from 1), as
		 * Android's telephony does with its dual-SIM mapping (modem_sim_switch=0: not).
		 */
		/*
		 * The primary GW provisioning session: which application the subscription NAS registers with uses.
		 * After the slots are switched it is "none" (0xffff: cycle 32), and the modem sits in power save
		 * with no service: the READY USIM of logical slot 1 is made the primary GW application (UIM
		 * Change Provisioning Session: session type 0, activate 1, the slot and the AID).
		 */
		if (primary_gw == 0xffff && ready_aid[0] != 0 && !sim_provisioned && uim_port != NULL) {
			uint8_t pr[7 + 5 + 3 + 2 + 32];
			unsigned n = 0;

			pr[n++] = 0; pr[n++] = 0x37; pr[n++] = 0;
			pr[n++] = UIM_CHANGE_PROVISIONING_SESSION & 0xff; pr[n++] = UIM_CHANGE_PROVISIONING_SESSION >> 8;
			pr[n++] = 0; pr[n++] = 0;       /* the length, below */
			pr[n++] = 0x01; pr[n++] = 2; pr[n++] = 0; pr[n++] = 0; pr[n++] = 1;   /* primary GW, activate */
			pr[n++] = 0x10; pr[n++] = (uint8_t)(2 + ready_aid[0]); pr[n++] = 0;
			pr[n++] = 1;                    /* logical slot 1 */
			pr[n++] = ready_aid[0];
			memcpy(pr + n, ready_aid + 1, ready_aid[0]);
			n += ready_aid[0];
			pr[5] = (uint8_t)(n - 7); pr[6] = (uint8_t)((n - 7) >> 8);
			sim_provisioned = true;
			tell("mpss: uim: THE USIM OF SLOT 1 IS MADE THE PRIMARY GW APPLICATION (AID of %u bytes; its state is looked at again)\n",
			    ready_aid[0]);
			qrtr_send(uim_port, uim_node, uim_port_number, pr, n);
		}
		if (first_card != 1 && sim_slot_ready > 1 && !sim_slot_switched && !option("modem_sim_switch_off") && uim_port != NULL) {
			uint8_t sw[7 + 4 + 7] = { 0, 0x34, 0, UIM_SWITCH_SLOT & 0xff, UIM_SWITCH_SLOT >> 8, 11, 0,
						  1, 1, 0, 1, 2, 4, 0, (uint8_t)sim_slot_ready, 0, 0, 0 };

			sim_slot_switched = true;
			tell("mpss: uim: LOGICAL SLOT 1 IS POINTED AT PHYSICAL SLOT %u, where the card is ready\n", sim_slot_ready);
			qrtr_send(uim_port, uim_node, uim_port_number, sw, sizeof(sw));
		}
	}
}

static void
nas2_receive(__unused void *context, __unused uint32_t node, __unused uint32_t port, const void *data, size_t length)
{
	const uint8_t *m = data;
	uint16_t size = 0;
	const uint8_t *v;

	if (length < 7) {
		return;
	}
	probe_dump("nas", m, length);
	if ((m[3] | m[4] << 8) == NAS_GET_SYSTEM_SELECTION_PREFERENCE) {
		uint32_t mode = ~0u, selection = ~0u, emergency = ~0u, roaming = ~0u, domain = ~0u;

		if ((v = qmi_tlv(m, length, 0x11, &size)) != NULL && size >= 2) {
			mode = (uint32_t)(v[0] | v[1] << 8);
		}
		if ((v = qmi_tlv(m, length, 0x16, &size)) != NULL && size >= 1) {
			selection = v[0];
		}
		if ((v = qmi_tlv(m, length, 0x10, &size)) != NULL && size >= 1) {
			emergency = v[0];
		}
		if ((v = qmi_tlv(m, length, 0x14, &size)) != NULL && size >= 1) {
			roaming = v[0];
		}
		if ((v = qmi_tlv(m, length, 0x1c, &size)) != NULL && size >= 4) {
			domain = (uint32_t)(v[0] | v[1] << 8 | v[2] << 16 | v[3] << 24);
		}
		tell("mpss: nas: SYSTEM SELECTION: mode preference %#x (bits: 1 CDMA, 2 EVDO, 4 GSM, 8 UMTS, 0x10 LTE, 0x40 TD-SCDMA), network "
		    "selection %u (0 automatic, 1 manual), emergency mode %u, roaming %u, service domain %#x (0 CS, 1 PS, 2 both)\n", mode, selection,
		    emergency, roaming, domain);
	} else if ((m[3] | m[4] << 8) == NAS_INITIATE_NETWORK_REGISTER) {
		tell("mpss: nas: the modem answers INITIATE NETWORK REGISTER (automatic)\n");
	} else if ((m[3] | m[4] << 8) == NAS_GET_SYSTEM_INFO) {
		/* per radio: service status (0 none, 1 limited, 2 available, 3 limited regional, 4 power save), true status, data path;
		 * and the SIM reject reason (0x27: 0 available, 1 not available, 2 CS invalid, 3 CS+PS invalid, 4 PS invalid) */
		static const char *const radios[] = { "GSM", "WCDMA", "LTE" };
		static const uint8_t types[] = { 0x12, 0x13, 0x14 };
		uint32_t reject = ~0u;
		char line[160] = "";
		size_t at = 0;

		for (unsigned r = 0; r < 3; r++) {
			if ((v = qmi_tlv(m, length, types[r], &size)) != NULL && size >= 3) {
				at += (size_t)snprintf(line + at, sizeof(line) - at, "%s service %u (true %u, data path %u); ", radios[r], v[0], v[1], v[2]);
			}
		}
		if ((v = qmi_tlv(m, length, 0x4a, &size)) != NULL && size >= 3) {
			at += (size_t)snprintf(line + at, sizeof(line) - at, "NR5G service %u (true %u, data path %u); ", v[0], v[1], v[2]);
		}
		if ((v = qmi_tlv(m, length, 0x27, &size)) != NULL && size >= 4) {
			reject = (uint32_t)(v[0] | v[1] << 8 | v[2] << 16 | v[3] << 24);
		}
		tell("mpss: nas: SYSTEM INFO: %sSIM reject %u (0 available, 1 not available, 2 CS invalid, 3 CS and PS invalid, 4 PS invalid)\n",
		    line, reject);
		if ((v = qmi_tlv(m, length, 0x4b, &size)) != NULL && size >= 1) {
			static uint8_t last_nr_4b[29];
			static uint16_t last_nr_4b_len;
			uint16_t lim = size < sizeof(last_nr_4b) ? size : (uint16_t)sizeof(last_nr_4b);

			if (lim != last_nr_4b_len || memcmp(v, last_nr_4b, lim) != 0) {
				char hex[3 * 29 + 1];
				unsigned hn = 0;

				last_nr_4b_len = lim;
				memcpy(last_nr_4b, v, lim);
				for (unsigned i = 0; i < lim && hn + 4 < sizeof(hex); i++) {
					hn += (unsigned)snprintf(hex + hn, sizeof(hex) - hn, "%s%02x", i ? " " : "", v[i]);
				}
				tell("mpss: nas: NR5G sysinfo TLV 0x4b (%u B): %s\n", size, hex);
			}
			/* Extract ASCII PLMN (e.g. "405869") when NAS 0x24 omitted TLV 0x10 so apn_of_sim() matches. */
			if (cellular_mcc == 0 && size >= 25 && v[19] == 1) {
				bool ok = true;

				for (unsigned i = 20; i < 25; i++) {
					if (v[i] < '0' || v[i] > '9') {
						ok = false;
						break;
					}
				}
				if (ok) {
					int mcc = (v[20] - '0') * 100 + (v[21] - '0') * 10 + (v[22] - '0');
					int mnc = (v[23] - '0') * 10 + (v[24] - '0');

					if (size >= 26 && v[25] >= '0' && v[25] <= '9') {
						mnc = mnc * 10 + (v[25] - '0');
					}
					fallback_mcc = mcc;
					fallback_mnc = mnc;
					cellular_mcc = mcc;
					cellular_mnc = mnc;
					tell("mpss: nas: NR5G PLMN %03d-%d (from sysinfo 0x4b)\n", mcc, mnc);
				}
			}
		}
	}
}

static void
uim_server(__unused void *context, bool arrived, uint32_t service, __unused uint32_t version, __unused uint32_t instance, uint32_t node,
    uint32_t port)
{
	if (service != QMI_UIM) {
		return;
	}
	if (arrived) {
		uim_node = node;
		uim_port_number = port;
	} else if (node == uim_node && port == uim_port_number) {
		uim_node = uim_port_number = 0;
	}
}

static void
nas2_server(__unused void *context, bool arrived, uint32_t service, __unused uint32_t version, __unused uint32_t instance, uint32_t node,
    uint32_t port)
{
	if (service != QMI_NAS) {
		return;
	}
	if (arrived) {
		nas2_node = node;
		nas2_port_number = port;
	} else if (node == nas2_node && port == nas2_port_number) {
		nas2_node = nas2_port_number = 0;
	}
}

static void
sim_probe_open(void)
{
	if (uim_port == NULL) {
		uim_port = qrtr_open(uim_receive, uim_server, NULL);
		if (uim_port != NULL) {
			qrtr_lookup(uim_port, QMI_UIM, 0, 0);
		}
	}
	if (nas2_port == NULL) {
		nas2_port = qrtr_open(nas2_receive, nas2_server, NULL);
		if (nas2_port != NULL) {
			qrtr_lookup(nas2_port, QMI_NAS, 0, 0);
		}
	}
}

/* The three questions, sent; the answers come to uim_receive() and nas2_receive(). */
static void
sim_probe(void)
{
	uint8_t card[7] = { 0, 0x31, 0, UIM_GET_CARD_STATUS & 0xff, UIM_GET_CARD_STATUS >> 8, 0, 0 };
	uint8_t selection[7] = { 0, 0x32, 0, NAS_GET_SYSTEM_SELECTION_PREFERENCE & 0xff, NAS_GET_SYSTEM_SELECTION_PREFERENCE >> 8, 0, 0 };
	uint8_t reg[11] = { 0, 0x33, 0, NAS_INITIATE_NETWORK_REGISTER & 0xff, NAS_INITIATE_NETWORK_REGISTER >> 8, 4, 0, 1, 1, 0, 1 };

	if (uim_port != NULL && uim_port_number != 0) {
		printf("mpss: uim: about to ask for the card's status (node %u port %u)\n", uim_node, uim_port_number);
		qrtr_send(uim_port, uim_node, uim_port_number, card, sizeof(card));
	} else {
		printf("mpss: uim: NOT THERE: the card's status is not asked\n");
	}
	if (nas2_port != NULL && nas2_port_number != 0) {
		printf("mpss: nas: about to ask for the system selection preference, and for automatic registration (node %u port %u)\n",
		    nas2_node, nas2_port_number);
		qrtr_send(nas2_port, nas2_node, nas2_port_number, selection, sizeof(selection));
		qrtr_send(nas2_port, nas2_node, nas2_port_number, reg, sizeof(reg));
	}
}

static void
sim_probe_close(void)
{
	if (uim_port != NULL) {
		qrtr_close(uim_port);
		uim_port = NULL;
	}
	if (nas2_port != NULL) {
		qrtr_close(nas2_port);
		nas2_port = NULL;
	}
	uim_node = uim_port_number = nas2_node = nas2_port_number = 0;
	sim_slot_ready = 0;
	sim_slot_switched = sim_provisioned = sim_register_again = false;
}

/*
 * ---- single-SIM QMI VOICE / IMSA / IMSS & /dev/hakios-voice (ported from ios-hyper 4dbb3f7) ----
 * Enables CallKit incoming/outgoing call signaling via components/calls/inject_calls.m (no SMS yet).
 * AudioReach voice DSP audio graphs (earpiece/mic CVSD/AMR/EVS) are NOT yet wired on Garnet SM7435.
 */
#define QMI_VOICE               0x09
#define QMI_IMSS                0x12
#define QMI_IMSA                0x21

struct call_client {
	const char *name;
	uint32_t service;
	struct hakios_qrtr_port *port;
	uint32_t node, number;
	uint16_t transaction;
};
static struct call_client imsa_client = { "imsa", QMI_IMSA, NULL, 0, 0, 0x300 };
static struct call_client voice_client = { "voice", QMI_VOICE, NULL, 0, 0, 0x400 };
static struct call_client imss_client = { "imss", QMI_IMSS, NULL, 0, 0, 0x500 };
static volatile bool voice_ims_registered, imss_settings_sent;

__attribute__((weak)) void
hakios_adsp_voice_slot(bool on, int slot)
{
	tell("mpss: voice: audio %s (slot %d; AudioReach voice graph not yet wired on Garnet)\n", on ? "ON" : "OFF", slot);
}

__attribute__((weak)) void
hakios_adsp_voice_speaker(bool on)
{
	tell("mpss: voice: speaker %s (AudioReach voice graph not yet wired on Garnet)\n", on ? "ON" : "OFF");
}

static void
call_request(struct call_client *c, uint16_t message, const uint8_t *tlvs, size_t length)
{
	uint8_t q[7 + 96];

	if (c == NULL || c->port == NULL || c->number == 0 || length > sizeof(q) - 7) {
		return;
	}
	c->transaction++;
	q[0] = 0;
	q[1] = (uint8_t)c->transaction; q[2] = (uint8_t)(c->transaction >> 8);
	q[3] = (uint8_t)message; q[4] = (uint8_t)(message >> 8);
	q[5] = (uint8_t)length; q[6] = (uint8_t)(length >> 8);
	if (length != 0) {
		memcpy(q + 7, tlvs, length);
	}
	(void)qrtr_send(c->port, c->node, c->number, q, 7 + length);
}

#define VOICE_LINES             32
#define VOICE_LINE              112
static LCK_MTX_DECLARE(voice_lock, &mpss_lock_group);
static char voice_lines[VOICE_LINES][VOICE_LINE];
static unsigned voice_head, voice_tail;
static int voice_major = -1;
static bool voice_audio_active;
static bool voice_ringing_active;

static void
voice_put(const char *line)
{
	lck_mtx_lock(&voice_lock);
	if ((voice_head + 1) % VOICE_LINES == voice_tail) {
		voice_tail = (voice_tail + 1) % VOICE_LINES;
	}
	strlcpy(voice_lines[voice_head], line, VOICE_LINE);
	voice_head = (voice_head + 1) % VOICE_LINES;
	lck_mtx_unlock(&voice_lock);
}

/* Clear stale cellular/data/voice state immediately when the modem crashes (DSP_FATAL / watchdog). */
static void
modem_mark_dead(void)
{
	if (modem_dead) {
		return;
	}
	modem_dead = true;
	cellular_up = 0;
	cellular_registered = 0;
	cellular_no_service = 1;
	cellular_bars = 0;
	cellular_dbm = 0;
	cellular_radio = 0;
	cellular_mcc = cellular_mnc = fallback_mcc = fallback_mnc = 0;
	cellular_operator[0] = 0;
	cellular_data = 0;
	cellular_ip[0] = cellular_gateway[0] = cellular_dns[0] = cellular_ip6[0] = cellular_dns6[0] = 0;
	wds_registered = false;
	wds_up = false;
	wds_handle = 0;
	wds_start_pending = false;
	wds_start_sent_at = 0;
	wds6_up = false;
	wds6_handle = 0;
	wds6_start_pending = false;
	wds6_start_sent_at = 0;
	voice_ims_registered = false;
	ims_dcm_wanted = false;
	{
		uint8_t z[16] = { 0 };

		hakios_cell_session(false, 0, 0, 0, 0, 0, 0);
		hakios_cell_session_v6(false, z, 0, z, z, z, 0);
	}
	tell("mpss: modem marked dead: cellular status bar/data session cleared\n");
}

static void
voice_events(const uint8_t *m, size_t length)
{
	uint16_t message = (uint16_t)(m[3] | m[4] << 8), size = 0;
	const uint8_t *v;
	char line[VOICE_LINE];

	if (m[0] == 2 && (message == 0x20 || message == 0x21 || message == 0x22 || message == 0x29 || message == 0x2a)) {
		uint32_t result = ~0u, error = ~0u;
		int id = -1;

		if ((v = qmi_tlv(m, length, 0x02, &size)) != NULL && size >= 4) {
			result = (uint32_t)(v[0] | v[1] << 8);
			error = (uint32_t)(v[2] | v[3] << 8);
		}
		if ((v = qmi_tlv(m, length, 0x10, &size)) != NULL && size >= 1) {
			id = v[0];
		}
		if (id >= 0) {
			snprintf(line, sizeof(line), "R %#x %u %u %d\n", message, result, error, id);
		} else {
			snprintf(line, sizeof(line), "R %#x %u %u -\n", message, result, error);
		}
		voice_put(line);
		tell("mpss: voice: answer %#x: result %u, error %u\n", message, result, error);
		return;
	}
	if (!((m[0] == 4 && message == 0x2e) || (m[0] == 2 && message == 0x2f))) {
		return;
	}
	{
		char numbers[8][44];
		const uint8_t *calls = qmi_tlv(m, length, message == 0x2e ? 0x01 : 0x10, &size);
		uint16_t calls_size = size;
		bool audio = false, ringing = false;

		memset(numbers, 0, sizeof(numbers));
		if ((v = qmi_tlv(m, length, message == 0x2e ? 0x10 : 0x11, &size)) != NULL && size >= 1) {
			for (unsigned i = 0, at = 1; i < v[0] && at + 3 <= size; i++) {
				unsigned id = v[at], n = v[at + 2];

				if (at + 3 + n > size) {
					break;
				}
				if (id < 8) {
					memcpy(numbers[id], v + at + 3, n < sizeof(numbers[id]) - 1 ? n : sizeof(numbers[id]) - 1);
				}
				at += 3 + n;
			}
		}
		if (calls == NULL || calls_size < 1) {
			return;
		}
		for (unsigned i = 0, at = 1; i < calls[0] && at + 7 <= calls_size; i++, at += 7) {
			unsigned id = calls[at], state = calls[at + 1];
			const char *number = id < 8 && numbers[id][0] ? numbers[id] : "-";

			snprintf(line, sizeof(line), "C %u %u %u %u %u %s\n", id, state, calls[at + 3], calls[at + 2], calls[at + 4], number);
			for (char *c = line + 2; *c && *c != '\n'; c++) {
				if ((unsigned char)*c < 0x20) {
					*c = '?';
				}
			}
			voice_put(line);
			audio = audio || state == 1 || state == 3 || state == 4 || state == 5 || state == 6;
			ringing = ringing || state == 2 || state == 7;
		}
		if (ringing != voice_ringing_active) {
			voice_ringing_active = ringing;
			hakios_haptic_set_ringing(ringing);
		}
		if (audio != voice_audio_active) {
			voice_audio_active = audio;
			hakios_adsp_voice_slot(audio, 1);
		}
	}
}

static int
voice_open(__unused dev_t dev, __unused int flags, __unused int type, __unused struct proc *p)
{
	return 0;
}

static int
voice_read(__unused dev_t dev, struct uio *uio, __unused int ioflag)
{
	char line[VOICE_LINE];
	int error = 0;

	for (;;) {
		size_t n;

		lck_mtx_lock(&voice_lock);
		if (voice_tail == voice_head) {
			lck_mtx_unlock(&voice_lock);
			break;
		}
		strlcpy(line, voice_lines[voice_tail], sizeof(line));
		n = strlen(line);
		if (uio_resid(uio) < (user_ssize_t)n) {
			lck_mtx_unlock(&voice_lock);
			break;
		}
		voice_tail = (voice_tail + 1) % VOICE_LINES;
		lck_mtx_unlock(&voice_lock);
		if ((error = uiomove(line, (int)n, uio)) != 0) {
			break;
		}
	}
	return error;
}

static int
voice_write(__unused dev_t dev, struct uio *uio, __unused int ioflag)
{
	char text[64];
	user_ssize_t want = uio_resid(uio);
	unsigned id = 0, digit = 0;
	int error;

	if (want <= 0 || want >= (user_ssize_t)sizeof(text)) {
		return EINVAL;
	}
	if ((error = uiomove(text, (int)want, uio)) != 0) {
		return error;
	}
	text[want] = 0;
	for (char *c = text; *c; c++) {
		if (*c == '\n' || *c == '\r') {
			*c = 0;
			break;
		}
	}
	if (text[0] == 'D' && (text[1] == ' ' || ((text[1] == '1' || text[1] == '2') && text[2] == ' '))) {
		uint8_t t[3 + 48];
		const char *num = (text[1] == ' ') ? (text + 2) : (text + 3);
		size_t n = strlen(num);

		if (n == 0 || n > 48) {
			return EINVAL;
		}
		for (size_t i = 0; i < n; i++) {
			char c = num[i];

			if (!((c >= '0' && c <= '9') || c == '+' || c == '*' || c == '#')) {
				return EINVAL;
			}
		}
		t[0] = 0x01; t[1] = (uint8_t)n; t[2] = 0;
		memcpy(t + 3, num, n);
		voice_dials++;
		if (modem_dead) {
			tell("mpss: voice: DIAL refused (%zu digits): modem is dead\n", n);
			voice_put("R 0x20 1 25 -\n");
			return 0;
		}
		tell("mpss: voice: DIAL asked by iOS (%zu digits)\n", n);
		call_request(&voice_client, 0x20, t, 3 + n);
		return 0;
	}
	if ((text[0] == 'A' || text[0] == 'E' || text[0] == 'U') && text[1] == ' ') {
		uint8_t t[4] = { 0x01, 1, 0, 0 };

		for (const char *c = text + 2; *c >= '0' && *c <= '9'; c++) {
			id = id * 10 + (unsigned)(*c - '0');
		}
		if (id == 0 || id > 255) {
			return EINVAL;
		}
		t[3] = (uint8_t)id;
		tell("mpss: voice: %s call %u asked by iOS\n", text[0] == 'A' ? "ANSWER" : text[0] == 'E' ? "END" : "tone off", id);
		call_request(&voice_client, text[0] == 'A' ? 0x22 : text[0] == 'E' ? 0x21 : 0x2a, t, sizeof(t));
		return 0;
	}
	if (text[0] == 'S' && text[1] == ' ' && (text[2] == '0' || text[2] == '1')) {
		hakios_adsp_voice_speaker(text[2] == '1');
		return 0;
	}
	if (text[0] == 'T' && text[1] == ' ') {
		uint8_t t[5] = { 0x01, 2, 0, 0, 0 };
		const char *c = text + 2;

		for (; *c >= '0' && *c <= '9'; c++) {
			id = id * 10 + (unsigned)(*c - '0');
		}
		if (*c == ' ') {
			digit = (unsigned char)c[1];
		}
		if (id == 0 || id > 255 || !((digit >= '0' && digit <= '9') || digit == '*' || digit == '#')) {
			return EINVAL;
		}
		t[3] = (uint8_t)id;
		t[4] = (uint8_t)digit;
		call_request(&voice_client, 0x29, t, sizeof(t));
		return 0;
	}
	if (text[0] == 'Q') {
		call_request(&voice_client, 0x2f, NULL, 0);
		return 0;
	}
	return EINVAL;
}

static const struct cdevsw voice_cdevsw = {
	.d_open = voice_open, .d_close = voice_open, .d_read = voice_read, .d_write = voice_write,
	.d_ioctl = eno_ioctl, .d_stop = eno_stop, .d_reset = eno_reset, .d_select = eno_select,
	.d_mmap = eno_mmap, .d_strategy = eno_strat, .d_type = 0
};

static void
voice_device(void)
{
	if (voice_major >= 0) {
		return;
	}
	voice_major = cdevsw_add(-1, &voice_cdevsw);
	if (voice_major < 0 || devfs_make_node(makedev(voice_major, 0), DEVFS_CHAR, UID_ROOT, GID_WHEEL, 0666, "hakios-voice") == NULL) {
		tell("mpss: voice: /dev/hakios-voice cannot be made\n");
		voice_major = -1;
		return;
	}
	tell("mpss: voice: /dev/hakios-voice ready\n");
}

static void
imsa_receive(__unused void *context, __unused uint32_t node, __unused uint32_t port, const void *data, size_t length)
{
	static const char *const reg_names[] = { "NOT REGISTERED", "registering", "REGISTERED", "limited" };
	const uint8_t *m = data;
	uint16_t size = 0, message;
	const uint8_t *v;

	if (length < 7) {
		return;
	}
	message = (uint16_t)(m[3] | m[4] << 8);
	probe_dump("imsa", m, length);
	if (m[0] == 4 && message == 0x23) {
		v = qmi_tlv(m, length, 0x01, &size);
		voice_ims_registered = (v != NULL && size >= 1 && v[0] != 0);
		tell("mpss: imsa: IMS REGISTRATION: %s\n", voice_ims_registered ? "REGISTERED" : "not registered");
	} else if (m[0] == 4 && message == 0x30) {
		/* Match live Android (twoway_trace.txt:1230.480..1230.500): echo TLV 0x10/0x11 (8 B each) into REQ 0x2f TLV 0x15/0x16. */
		const uint8_t *t10 = qmi_tlv(m, length, 0x10, &size);
		uint16_t s10 = size, s11 = 0;
		const uint8_t *t11 = qmi_tlv(m, length, 0x11, &s11);

		if (t10 != NULL && s10 == 8 && t11 != NULL && s11 == 8) {
			uint8_t rsp[22];

			rsp[0] = 0x15; rsp[1] = 8; rsp[2] = 0; memcpy(rsp + 3, t10, 8);
			rsp[11] = 0x16; rsp[12] = 8; rsp[13] = 0; memcpy(rsp + 14, t11, 8);
			call_request(&imsa_client, 0x2f, rsp, sizeof(rsp));
			tell("mpss: imsa: answered IND 0x30 with REQ 0x2f\n");
		}
	} else if (message == 0x20 || message == 0x24) {
		if ((v = qmi_tlv(m, length, 0x10, &size)) != NULL && size >= 1) {
			uint32_t r = size >= 4 ? (uint32_t)(v[0] | v[1] << 8 | v[2] << 16 | v[3] << 24) : v[0];

			voice_ims_registered = (r == 2);
			tell("mpss: imsa: IMS IS %s (%u)\n", r < 4 ? reg_names[r] : "?", r);
		}
	}
}

static void
imss_receive(__unused void *context, __unused uint32_t node, __unused uint32_t port, const void *data, size_t length)
{
	const uint8_t *m = data;
	uint16_t size = 0;
	const uint8_t *v;

	if (length < 7) {
		return;
	}
	probe_dump("imss", m, length);
	if (m[0] == 2 && (v = qmi_tlv(m, length, 0x02, &size)) != NULL && size >= 4) {
		tell("mpss: imss: answer %#x: result %u, error %u\n", m[3] | m[4] << 8, v[0] | v[1] << 8, v[2] | v[3] << 8);
	}
}

static void
voice_receive(__unused void *context, __unused uint32_t node, __unused uint32_t port, const void *data, size_t length)
{
	const uint8_t *m = data;
	uint16_t message, size = 0;
	const uint8_t *v;

	if (length < 7) {
		return;
	}
	message = (uint16_t)(m[3] | m[4] << 8);
	probe_dump("voice", m, length);
	voice_events(m, length);
	if ((message == 0x2e || message == 0x2f) && (v = qmi_tlv(m, length, message == 0x2e ? 0x01 : 0x10, &size)) != NULL && size >= 1) {
		uint16_t end_size = 0;
		const uint8_t *end_tlv = message == 0x2e ? qmi_tlv(m, length, 0x14, &end_size) : NULL;

		for (unsigned i = 0, at = 1; i < v[0] && at + 7 <= size; i++, at += 7) {
			unsigned cid = v[at], st = v[at + 1];

			tell("mpss: voice: CALL %u: state %u, type %u, dir %u, mode %u\n",
			    cid, st, v[at + 2], v[at + 3], v[at + 4]);
			if ((st == 8 || st == 9) && end_tlv != NULL && end_tlv[0] >= 1) {
				for (unsigned j = 0, eat = 1; j < end_tlv[0] && eat + 3 <= end_size; j++, eat += 3) {
					if (end_tlv[eat] == cid) {
						unsigned reason = (unsigned)(end_tlv[eat + 1] | end_tlv[eat + 2] << 8);

						tell("mpss: voice: CALL %u end reason %u (%#x)%s\n", cid, reason, reason,
						    reason == 604 ? " (IMS/VoNR not registered)" : "");
					}
				}
			}
		}
	}
}

static void
imss_settings_send(bool force)
{
	/* Exact TLVs captured from live Android (twoway_trace.txt:1229.038..1233.108): no 0x13(8) prefix, 0x26/0x27 = 2. */
	static const uint8_t s26[] = { 0x26, 4, 0, 2, 0, 0, 0 };
	static const uint8_t s27[] = { 0x27, 4, 0, 2, 0, 0, 0 };
	static const uint8_t s23[] = { 0x23, 1, 0, 0 };
	uint8_t svc[] = { 0x10, 1, 0, 1, 0x11, 1, 0, 0, 0x14, 1, 0, 1 };

	if (modem_dead || (!force && imss_settings_sent) || !option("ims") || option("ims_settings_off")) {
		return;
	}
	if (option("ims_video")) {
		svc[7] = 1;
	}
	if (imss_client.port != NULL && imss_client.number != 0) {
		imss_settings_sent = true;
		call_request(&imss_client, 0x8f, s26, sizeof(s26));
		call_request(&imss_client, 0x8f, s27, sizeof(s27));
		call_request(&imss_client, 0x8f, s23, sizeof(s23));
		call_request(&imss_client, 0x8f, svc, sizeof(svc));
		call_request(&imss_client, 0xad, NULL, 0);
		tell("mpss: imss: IMS settings sent (ims=1: VoLTE 1, video %u, VoWiFi 1, 0x26/0x27=2)\n", svc[7]);
	}
}

static void
call_probe_again(void)
{
	if (modem_dead) {
		return;
	}
	imss_settings_send(true);
	if (!option("ims_nas2e_off") && nas2_port != NULL && nas2_port_number != 0) {
		static const uint8_t n2e[] = { 0x2e, 4, 0, 0, 0, 0, 0 };
		uint8_t req[7 + sizeof(n2e)] = { 0, 0x39, 0, 0x33, 0, sizeof(n2e), 0 };

		memcpy(req + 7, n2e, sizeof(n2e));
		(void)qrtr_send(nas2_port, nas2_node, nas2_port_number, req, sizeof(req));
		tell("mpss: nas2: system selection {2e: 0} sent (5G SA+NSA enabled)\n");
	}
	call_request(&imsa_client, 0x20, NULL, 0);
	call_request(&imsa_client, 0x21, NULL, 0);
}

/*
 * ---- single-SIM IMS DCM (0x302) / RTP (0x28) / IPv6 PDN (mux 2) / ND (ported from ios-hyper 4dbb3f7) ----
 * On Snapdragon X62 (SM7435), the modem runs SIP/VoNR/VoLTE internally and asks the AP (QMI 0x302) to open
 * the "ims" IPv6 WDS PDN on mux 2, claim the address via ICMPv6 DAD/RS/NA so the modem marks it EXTERNAL,
 * install IPA 0x37 IPv6 link-local/multicast filter rules, and send IND 0x20 with the IPv6 address.
 * Gated by ims=1 (already set in Garnet cmdline.conf). Opt-outs: modem_ims_no_claim=1, modem_ims_runtime_addr=1.
 */
#define IMS_DCM_SERVICE         0x302
#define IMS_RTP_SERVICE         0x28
#define IMS_HANDLE              0x15
#define IMS_MUX                 2
#define IMS_WDS_SUB             1

struct ims_pdn {
	struct hakios_qrtr_port *wds_port;
	uint32_t wds_node, wds_number, wds_handle;
	uint16_t wds_txn;
	uint8_t profile_id, profile_scan;
	char apn[64];
	uint32_t client_node, client_port, sequence, dcm_sub, ind_txn;
	uint8_t sub_phase;
	volatile bool wanted, up, starting;
	bool nd_want;
	uint8_t nd_pending[16], nd_global[16], nd_local[16];
	volatile bool nd_valid;
	uint8_t nd_job_address[16];
	char nd_job_text[48];
	uint8_t na_src[16], na_dst[16], na[24];
	volatile bool na_pending;
	uint32_t na_sent;
};

static struct ims_pdn ims_pdn = { .wds_txn = 0x500, .dcm_sub = 1 };
static struct hakios_qrtr_port *imsdcm_port, *imsrtp_port;

static void
ims_ipv6_text(char *out, size_t n, const uint8_t *a)
{
	size_t at = 0;

	for (unsigned g = 0; g < 8 && at < n; g++) {
		at += (size_t)snprintf(out + at, n - at, g ? ":%x" : "%x", a[2 * g] << 8 | a[2 * g + 1]);
	}
}

static void
ims_qmi_send(struct hakios_qrtr_port *from, uint32_t node, uint32_t port, uint8_t type, uint16_t txn, uint16_t message,
    const uint8_t *tlvs, size_t length)
{
	uint8_t q[7 + 128];

	if (from == NULL || port == 0 || length > sizeof(q) - 7) {
		return;
	}
	q[0] = type;
	q[1] = (uint8_t)txn; q[2] = (uint8_t)(txn >> 8);
	q[3] = (uint8_t)message; q[4] = (uint8_t)(message >> 8);
	q[5] = (uint8_t)length; q[6] = (uint8_t)(length >> 8);
	if (length != 0) {
		memcpy(q + 7, tlvs, length);
	}
	(void)qrtr_send(from, node, port, q, 7 + length);
}

static void
imswds_request(uint16_t message, const uint8_t *tlvs, size_t length)
{
	if (modem_dead || ims_pdn.wds_port == NULL || ims_pdn.wds_number == 0) {
		return;
	}
	ims_qmi_send(ims_pdn.wds_port, ims_pdn.wds_node, ims_pdn.wds_number, 0, ++ims_pdn.wds_txn, message, tlvs, length);
}

static void
ims_pdn_start(void)
{
	uint8_t bind[] = { 0x10, 8, 0, DATA_ENDPOINT_EMBEDDED, 0, 0, 0, DATA_ENDPOINT_INTERFACE, 0, 0, 0, 0x11, 1, 0, IMS_MUX };

	if (modem_dead) {
		return;
	}
	if (ims_pdn.wds_number == 0) {
		tell("mpss: ims: PDN wanted; WDS not arrived yet\n");
		return;
	}
	ims_pdn.starting = true;
	tell("mpss: ims: opening IMS IPv6 PDN (mux %u, sub %u, APN \"%s\")\n", IMS_MUX, IMS_WDS_SUB, ims_pdn.apn);
	imswds_request(WDS_BIND_MUX_DATA_PORT, bind, sizeof(bind));
}

static void
ims_pdn_stop(void)
{
	if (ims_pdn.wds_handle != 0 && !modem_dead) {
		uint8_t stop[] = { 0x01, 4, 0, (uint8_t)ims_pdn.wds_handle, (uint8_t)(ims_pdn.wds_handle >> 8),
				   (uint8_t)(ims_pdn.wds_handle >> 16), (uint8_t)(ims_pdn.wds_handle >> 24) };

		imswds_request(WDS_STOP_NETWORK_INTERFACE, stop, sizeof(stop));
		tell("mpss: ims: IMS PDN stopped (handle %#x)\n", ims_pdn.wds_handle);
	}
	ims_pdn.wds_handle = 0;
	ims_pdn.up = ims_pdn.starting = false;
	ims_pdn.nd_valid = false;
}

static void
ims_indicate(const char *address)
{
	uint8_t t[64 + 24];
	size_t n = 0, a = address ? strlen(address) : 0;

	if (modem_dead || imsdcm_port == NULL || ims_pdn.client_port == 0 || a > 60) {
		return;
	}
	t[n++] = 0x02; t[n++] = 4; t[n++] = 0;
	t[n++] = 0; t[n++] = 0; t[n++] = address ? 0 : 0x0d; t[n++] = 0;
	t[n++] = 0x01; t[n++] = 1; t[n++] = 0; t[n++] = IMS_HANDLE;
	t[n++] = 0x10; t[n++] = 4; t[n++] = 0;
	t[n++] = (uint8_t)ims_pdn.sequence; t[n++] = (uint8_t)(ims_pdn.sequence >> 8);
	t[n++] = (uint8_t)(ims_pdn.sequence >> 16); t[n++] = (uint8_t)(ims_pdn.sequence >> 24);
	if (address) {
		t[n++] = 0x11; t[n++] = (uint8_t)(5 + a); t[n++] = 0;
		t[n++] = 1; t[n++] = 0; t[n++] = 0; t[n++] = 0;
		t[n++] = (uint8_t)a;
		memcpy(t + n, address, a);
		n += a;
	}
	t[n++] = 0x12; t[n++] = 4; t[n++] = 0;
	t[n++] = (uint8_t)ims_pdn.dcm_sub; t[n++] = (uint8_t)(ims_pdn.dcm_sub >> 8);
	t[n++] = (uint8_t)(ims_pdn.dcm_sub >> 16); t[n++] = (uint8_t)(ims_pdn.dcm_sub >> 24);
	ims_qmi_send(imsdcm_port, ims_pdn.client_node, ims_pdn.client_port, 4, (uint16_t)++ims_pdn.ind_txn, 0x20, t, n);
	tell("mpss: ims: modem told (handle %#x): %s%s\n", IMS_HANDLE,
	    address ? "IMS PDN UP, address " : "IMS PDN down", address ? address : "");
	if (address) {
		call_probe_again();
	}
}

static uint16_t
ims_nd_checksum(const uint8_t *src, const uint8_t *dst, const uint8_t *icmp, size_t n)
{
	uint32_t sum = 0;

	for (size_t i = 0; i < 16; i += 2) {
		sum += (uint32_t)(src[i] << 8 | src[i + 1]) + (uint32_t)(dst[i] << 8 | dst[i + 1]);
	}
	sum += (uint32_t)n + 58;
	for (size_t i = 0; i + 1 < n; i += 2) {
		sum += (uint32_t)(icmp[i] << 8 | icmp[i + 1]);
	}
	if (n & 1) {
		sum += (uint32_t)icmp[n - 1] << 8;
	}
	while (sum >> 16) {
		sum = (sum & 0xffff) + (sum >> 16);
	}
	return (uint16_t)~sum;
}

static bool
ims_nd_send(uint8_t mux, const uint8_t *src, const uint8_t *dst, uint8_t *icmp, size_t n)
{
	uint8_t p[40 + 32];
	uint16_t c;

	if (n > 32) {
		return false;
	}
	icmp[2] = icmp[3] = 0;
	c = ims_nd_checksum(src, dst, icmp, n);
	icmp[2] = (uint8_t)(c >> 8);
	icmp[3] = (uint8_t)c;
	memset(p, 0, 40);
	p[0] = 0x60;
	p[4] = (uint8_t)(n >> 8);
	p[5] = (uint8_t)n;
	p[6] = 58;
	p[7] = 255;
	memcpy(p + 8, src, 16);
	memcpy(p + 24, dst, 16);
	memcpy(p + 40, icmp, n);
	return hakios_ipa_transmit(mux, p, 40 + n);
}

static bool
ims_nd_dad(uint8_t mux, const uint8_t *target)
{
	static const uint8_t none[16];
	uint8_t group[16] = { 0xff, 0x02, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0x01, 0xff, 0, 0, 0 };
	uint8_t icmp[24] = { 135, 0 };

	group[13] = target[13];
	group[14] = target[14];
	group[15] = target[15];
	memcpy(icmp + 8, target, 16);
	return ims_nd_send(mux, none, group, icmp, sizeof(icmp));
}

static void
ims_nd_claim(const uint8_t *address)
{
	static const uint8_t routers[16] = { 0xff, 0x02, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0x02 };
	uint8_t rs[8] = { 133, 0 };
	bool a, b, c;

	memcpy(ims_pdn.nd_global, address, 16);
	memset(ims_pdn.nd_local, 0, 8);
	ims_pdn.nd_local[0] = 0xfe;
	ims_pdn.nd_local[1] = 0x80;
	memcpy(ims_pdn.nd_local + 8, address + 8, 8);
	ims_pdn.nd_valid = true;
	if (!hakios_ipa_data_ready()) {
		tell("mpss: ims: nd: IPA data path not ready: nothing sent\n");
		return;
	}
	a = ims_nd_dad(IMS_MUX, ims_pdn.nd_local);
	b = ims_nd_send(IMS_MUX, ims_pdn.nd_local, routers, rs, sizeof(rs));
	c = ims_nd_dad(IMS_MUX, ims_pdn.nd_global);
	tell("mpss: ims: nd: claimed mux %u: DAD fe80 %s, RS %s, DAD global %s\n",
	    IMS_MUX, a ? "sent" : "FAILED", b ? "sent" : "FAILED", c ? "sent" : "FAILED");
}

static void
ims_nd_thread(__unused void *parameter, __unused wait_result_t result)
{
	ims_nd_claim(ims_pdn.nd_job_address);
	sleep_ms(300);
	if (ims_pdn.up && !modem_dead) {
		ipa_send_filters_ex();
		ims_indicate(ims_pdn.nd_job_text);
	}
	thread_terminate(current_thread());
}

static void
ims_nd_start(const uint8_t *address, const char *text)
{
	thread_t thread;

	memcpy(ims_pdn.nd_job_address, address, 16);
	strlcpy(ims_pdn.nd_job_text, text, sizeof(ims_pdn.nd_job_text));
	if (kernel_thread_start(ims_nd_thread, NULL, &thread) == KERN_SUCCESS) {
		thread_deallocate(thread);
	} else {
		ipa_send_filters_ex();
		ims_indicate(ims_pdn.nd_job_text);
	}
}

void hakios_mpss_ims_after_poll(void);
void
hakios_mpss_ims_after_poll(void)
{
	bool ok;

	if (!ims_pdn.na_pending) {
		return;
	}
	ok = ims_nd_send(IMS_MUX, ims_pdn.na_src, ims_pdn.na_dst, ims_pdn.na, sizeof(ims_pdn.na));
	ims_pdn.na_pending = false;
	if (ims_pdn.na_sent++ < 20) {
		tell("mpss: ims: nd: NS answered on mux %u (NA %s)\n", IMS_MUX, ok ? "sent" : "FAILED");
	}
}

void hakios_mpss_ims_packet(uint8_t mux, const uint8_t *p, size_t length);
void
hakios_mpss_ims_packet(uint8_t mux, const uint8_t *p, size_t length)
{
	static uint32_t seen;

	if (mux != IMS_MUX || length < 40 || (p[0] >> 4) != 6) {
		return;
	}
	if (seen++ < 40) {
		tell("mpss: ims: nd: mux %u pkt %u: nh=%u %zu B\n", mux, seen, p[6], length);
	}
	if (ims_pdn.nd_valid && p[6] == 58 && length >= 64 && p[40] == 135 &&
	    (!memcmp(p + 48, ims_pdn.nd_global, 16) || !memcmp(p + 48, ims_pdn.nd_local, 16))) {
		static const uint8_t none[16];
		static const uint8_t all[16] = { 0xff, 0x02, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0x01 };
		bool dad = !memcmp(p + 8, none, 16);

		if (!ims_pdn.na_pending) {
			memset(ims_pdn.na, 0, sizeof(ims_pdn.na));
			ims_pdn.na[0] = 136;
			ims_pdn.na[4] = dad ? 0x20 : 0x60;
			memcpy(ims_pdn.na + 8, p + 48, 16);
			memcpy(ims_pdn.na_src, p + 48, 16);
			memcpy(ims_pdn.na_dst, dad ? all : p + 8, 16);
			ims_pdn.na_pending = true;
		}
	}
}

static void
ims_wds_start(uint8_t profile_id)
{
	uint8_t start[4 + 3 + 64 + 24];
	unsigned at = 0;

	start[at++] = 0x19; start[at++] = 1; start[at++] = 0; start[at++] = 6;      /* IPv6 */
	if (profile_id != 0) {
		start[at++] = 0x31; start[at++] = 1; start[at++] = 0; start[at++] = profile_id;
		start[at++] = 0x32; start[at++] = 1; start[at++] = 0; start[at++] = 0xff;
		start[at++] = 0x35; start[at++] = 1; start[at++] = 0; start[at++] = 1;
		tell("mpss: ims: START (profile %u)\n", profile_id);
	} else {
		size_t n = strlen(ims_pdn.apn);

		if (n > 60) {
			n = 60;
		}
		start[at++] = 0x14; start[at++] = (uint8_t)n; start[at++] = 0;
		memcpy(start + at, ims_pdn.apn, n);
		at += n;
		start[at++] = 0x32; start[at++] = 1; start[at++] = 0; start[at++] = 0xff;
		at = wds_put_named_apn_tlvs(start, at);
		tell("mpss: ims: START to APN \"%s\" (named fallback)\n", ims_pdn.apn);
	}
	imswds_request(WDS_START_NETWORK_INTERFACE, start, at);
}

static void
ims_wds_query_profile(uint8_t idx)
{
	uint8_t which[] = { 0x01, 2, 0, 0, idx };

	ims_pdn.profile_scan = idx;
	imswds_request(WDS_PROFILE_SETTINGS, which, sizeof(which));
}

static void
imswds_receive(__unused void *context, __unused uint32_t node, __unused uint32_t port, const void *data, size_t length)
{
	const uint8_t *m = data;
	uint16_t size = 0, message;
	const uint8_t *v;
	uint32_t result = ~0u, error = ~0u;

	if (length < 7 || m[0] != 2) {
		return;
	}
	message = (uint16_t)(m[3] | m[4] << 8);
	probe_dump("ims-wds", m, length);
	if ((v = qmi_tlv(m, length, 2, &size)) != NULL && size >= 4) {
		result = (uint32_t)(v[0] | v[1] << 8);
		error = (uint32_t)(v[2] | v[3] << 8);
	}
	if (message == WDS_BIND_MUX_DATA_PORT) {
		uint8_t sub[] = { 0x01, 4, 0, IMS_WDS_SUB, 0, 0, 0 };

		tell("mpss: ims: WDS bound to mux %u (result %u, error %u)\n", IMS_MUX, result, error);
		ims_pdn.sub_phase = 0;
		imswds_request(WDS_BIND_SUBSCRIPTION, sub, sizeof(sub));
	} else if (message == WDS_BIND_SUBSCRIPTION) {
		tell("mpss: ims: WDS bound to sub %u (#%u, result %u, error %u)\n", IMS_WDS_SUB, (unsigned)ims_pdn.sub_phase + 1u, result, error);
		if (ims_pdn.sub_phase == 0) {
			static const uint8_t family[] = { 0x01, 1, 0, 6 };

			imswds_request(WDS_SET_IP_FAMILY, family, sizeof(family));
		} else if (ims_pdn.apn[0] != 0) {
			ims_pdn.profile_id = 0;
			ims_wds_query_profile(1);
		} else {
			ims_pdn.profile_id = 3;
			ims_wds_start(3);
		}
	} else if (message == WDS_SET_IP_FAMILY) {
		tell("mpss: ims: IPv6 set (result %u, error %u)\n", result, error);
		if (ipa_version >= 50 && !option("modem_wds_no_b0")) {
			imswds_request(WDS_GET_DEFAULT_PROFILE_NUM, NULL, 0);
		} else if (ims_pdn.apn[0] != 0) {
			ims_pdn.profile_id = 0;
			ims_wds_query_profile(1);
		} else {
			ims_pdn.profile_id = 3;
			ims_wds_start(3);
		}
	} else if (message == WDS_GET_DEFAULT_PROFILE_NUM) {
		uint8_t sub[] = { 0x01, 4, 0, IMS_WDS_SUB, 0, 0, 0 };

		tell("mpss: ims: 0x00b0 answer (result %u, error %u)\n", result, error);
		ims_pdn.sub_phase = 1;
		imswds_request(WDS_BIND_SUBSCRIPTION, sub, sizeof(sub));
	} else if (message == WDS_PROFILE_SETTINGS) {
		char apn[64] = "";
		bool matched = false;

		if (result == 0 && (v = qmi_tlv(m, length, 0x14, &size)) != NULL && size < sizeof(apn)) {
			memcpy(apn, v, size);
			apn[size] = 0;
			matched = apn[0] != 0 && apn_same(apn, ims_pdn.apn);
		}
		if (matched) {
			ims_pdn.profile_id = ims_pdn.profile_scan;
			tell("mpss: ims: profile %u matches \"%s\"\n", ims_pdn.profile_id, apn);
			ims_wds_start(ims_pdn.profile_id);
		} else if (ims_pdn.profile_scan < 16) {
			ims_wds_query_profile((uint8_t)(ims_pdn.profile_scan + 1));
		} else {
			ims_wds_start(0);
		}
	} else if (message == WDS_START_NETWORK_INTERFACE) {
		if (result == 0 && (v = qmi_tlv(m, length, 0x01, &size)) != NULL && size >= 4) {
			static const uint8_t ask[] = { 0x10, 4, 0, 0x18, 0xa2, 0x40, 0x01 };

			ims_pdn.wds_handle = (uint32_t)(v[0] | v[1] << 8 | v[2] << 16 | v[3] << 24);
			tell("mpss: ims: IMS PDN STARTED (handle %#x)\n", ims_pdn.wds_handle);
			imswds_request(WDS_GET_CURRENT_SETTINGS, ask, sizeof(ask));
		} else {
			uint32_t reason = ~0u, verbose = ~0u;

			if ((v = qmi_tlv(m, length, 0x10, &size)) != NULL && size >= 2) {
				reason = (uint32_t)(v[0] | v[1] << 8);
			}
			if ((v = qmi_tlv(m, length, 0x11, &size)) != NULL && size >= 4) {
				verbose = (uint32_t)(v[0] | v[1] << 8) << 16 | (uint32_t)(v[2] | v[3] << 8);
			}
			tell("mpss: ims: IMS PDN REFUSED: result %u, error %u, reason %d, verbose %#x\n",
			    result, error, (int)reason, verbose);
			ims_pdn.starting = false;
		}
	} else if (message == WDS_GET_CURRENT_SETTINGS) {
		char apn[40] = "", address[48] = "";
		uint32_t mtu = 0;

		if ((v = qmi_tlv(m, length, 0x14, &size)) != NULL && size < sizeof(apn)) {
			memcpy(apn, v, size);
			apn[size] = 0;
		}
		if ((v = qmi_tlv(m, length, 0x26, &size)) != NULL && size >= 16) {
			uint8_t a[16];

			memcpy(a, v, 16);
			if (!option("modem_ims_runtime_addr")) {
				a[8] ^= 0x02;
				a[11] = 0xff;
				a[12] = 0xfe;
			}
			ims_ipv6_text(address, sizeof(address), a);
			ims_pdn.nd_want = !option("modem_ims_no_claim");
			if (ims_pdn.nd_want) {
				memcpy(ims_pdn.nd_pending, a, 16);
			}
		}
		if ((v = qmi_tlv(m, length, 0x29, &size)) != NULL && size >= 4) {
			mtu = (uint32_t)(v[0] | v[1] << 8 | v[2] << 16 | v[3] << 24);
		}
		tell("mpss: ims: PDN settings: APN \"%s\", IPv6 %s, MTU %u\n", apn, address[0] ? address : "NONE", mtu);
		ims_pdn.starting = false;
		if (address[0]) {
			ims_pdn.up = true;
			if (ims_pdn.nd_want) {
				ims_nd_start(ims_pdn.nd_pending, address);
			} else {
				ipa_send_filters_ex();
				ims_indicate(address);
			}
		}
	}
}

static void
imsdcm_receive(__unused void *context, uint32_t node, uint32_t port, const void *data, size_t length)
{
	const uint8_t *m = data;
	uint16_t size = 0, message, txn;
	const uint8_t *v;
	static const uint8_t ok[] = { 0x02, 4, 0, 0, 0, 0, 0 };

	if (length < 7) {
		return;
	}
	message = (uint16_t)(m[3] | m[4] << 8);
	txn = (uint16_t)(m[1] | m[2] << 8);
	probe_dump("ims-dcm", m, length);
	if (m[0] != 0) {
		return;
	}
	if (message == 0x20) {
		char apn[40] = "ims";
		uint32_t seq = 0, dcm_sub = 1;
		uint8_t r[] = { 0x02, 4, 0, 0, 0, 0, 0, 0x10, 1, 0, IMS_HANDLE, 0x11, 4, 0, 0, 0, 0, 0, 0x12, 4, 0, 0, 0, 0, 0 };

		if ((v = qmi_tlv(m, length, 0x01, &size)) != NULL && size >= 1 && v[0] < sizeof(apn) && 1u + v[0] <= size) {
			memcpy(apn, v + 1, v[0]);
			apn[v[0]] = 0;
		}
		if ((v = qmi_tlv(m, length, 0x10, &size)) != NULL && size >= 4) {
			seq = (uint32_t)(v[0] | v[1] << 8 | v[2] << 16 | v[3] << 24);
		}
		if ((v = qmi_tlv(m, length, 0x12, &size)) != NULL && size >= 4) {
			dcm_sub = (uint32_t)(v[0] | v[1] << 8 | v[2] << 16 | v[3] << 24);
		}
		strlcpy(ims_pdn.apn, apn, sizeof(ims_pdn.apn));
		ims_pdn.sequence = seq;
		ims_pdn.dcm_sub = dcm_sub ? dcm_sub : 1;
		ims_pdn.client_node = node;
		ims_pdn.client_port = port;
		memcpy(r + 14, &ims_pdn.sequence, 4);
		memcpy(r + 21, &ims_pdn.dcm_sub, 4);
		ims_qmi_send(imsdcm_port, node, port, 2, txn, message, r, sizeof(r));
		tell("mpss: ims: modem requests PDN \"%s\" (seq %#x, sub %u)\n", apn, seq, ims_pdn.dcm_sub);
		ims_pdn.wanted = true;
		ims_dcm_wanted = true;
		if (!ims_pdn.up && !ims_pdn.starting) {
			ims_pdn_start();
		}
	} else if (message == 0x21) {
		uint32_t rsub = ims_pdn.dcm_sub ? ims_pdn.dcm_sub : 1;
		uint8_t r[] = { 0x02, 4, 0, 0, 0, 0, 0, 0x10, 1, 0, 0xfa, 0x11, 4, 0, 0, 0, 0, 0 };

		memcpy(r + 14, &rsub, 4);
		ims_qmi_send(imsdcm_port, node, port, 2, txn, message, r, sizeof(r));
		tell("mpss: ims: modem releases PDN\n");
		ims_pdn.wanted = false;
		ims_dcm_wanted = false;
		ims_pdn_stop();
		ims_indicate(NULL);
	} else {
		ims_qmi_send(imsdcm_port, node, port, 2, txn, message, ok, sizeof(ok));
	}
}

static void
imsrtp_receive(__unused void *context, uint32_t node, uint32_t port, const void *data, size_t length)
{
	const uint8_t *m = data;
	uint16_t size = 0, message, txn;
	const uint8_t *v;
	static const uint8_t ok[] = { 0x02, 4, 0, 0, 0, 0, 0 };

	if (length < 7 || m[0] != 0) {
		return;
	}
	message = (uint16_t)(m[3] | m[4] << 8);
	txn = (uint16_t)(m[1] | m[2] << 8);
	probe_dump("ims-rtp", m, length);
	ims_qmi_send(imsrtp_port, node, port, 2, txn, message, ok, sizeof(ok));
	if (message == 0x20 && (v = qmi_tlv(m, length, 0x01, &size)) != NULL && size == 4) {
		/* Match live Android (twoway_trace.txt:1229.266..1229.280): TLV 0x10 echoes v[1] (stream/app id), not 0! */
		static uint16_t rtp_ind_txn;
		uint8_t i[] = { 0x01, 4, 0, 0, 0, 0, 0, 0x10, 1, 0, v[1], 0x11, 4, 0, v[0], v[1], v[2], v[3] };

		ims_qmi_send(imsrtp_port, node, port, 4, (uint16_t)++rtp_ind_txn, 0x20, i, sizeof(i));
	}
}

static void
imswds_server(__unused void *context, bool arrived, uint32_t service, __unused uint32_t version, __unused uint32_t instance,
    uint32_t node, uint32_t port)
{
	if (service != QMI_WDS) {
		return;
	}
	if (!arrived) {
		if (node == ims_pdn.wds_node && port == ims_pdn.wds_number) {
			ims_pdn.wds_node = ims_pdn.wds_number = 0;
		}
		return;
	}
	ims_pdn.wds_node = node;
	ims_pdn.wds_number = port;
	if (ims_pdn.wanted && !ims_pdn.up && !ims_pdn.starting) {
		ims_pdn_start();
	}
}

static void
ims_servers_start(void)
{
	if (!option("ims")) {
		return;
	}
	if (imsdcm_port == NULL) {
		imsdcm_port = qrtr_open(imsdcm_receive, NULL, NULL);
	}
	if (imsrtp_port == NULL) {
		imsrtp_port = qrtr_open(imsrtp_receive, NULL, NULL);
	}
	if (ims_pdn.wds_port == NULL) {
		ims_pdn.wds_port = qrtr_open(imswds_receive, imswds_server, NULL);
		if (ims_pdn.wds_port != NULL) {
			qrtr_lookup(ims_pdn.wds_port, QMI_WDS, 0, 0);
		}
	}
	if (imsdcm_port != NULL) {
		our_servers[4].service = IMS_DCM_SERVICE;
		our_servers[4].instance = 1;
		our_servers[4].port = imsdcm_port->number;
	}
	if (imsrtp_port != NULL) {
		our_servers[5].service = IMS_RTP_SERVICE;
		our_servers[5].instance = 1;
		our_servers[5].port = imsrtp_port->number;
	}
	tell("mpss: ims: services 0x302 (IMS DCM) and 0x28 (IMS RTP) offered to the modem\n");
}

static void
ims_servers_stop(void)
{
	if (imsdcm_port != NULL) {
		qrtr_close(imsdcm_port);
		imsdcm_port = NULL;
	}
	if (imsrtp_port != NULL) {
		qrtr_close(imsrtp_port);
		imsrtp_port = NULL;
	}
	if (ims_pdn.wds_port != NULL) {
		qrtr_close(ims_pdn.wds_port);
		ims_pdn.wds_port = NULL;
	}
	ims_pdn.wds_node = ims_pdn.wds_number = 0;
}

static void
call_probe_server(void *context, bool arrived, uint32_t service, __unused uint32_t version, __unused uint32_t instance, uint32_t node,
    uint32_t port)
{
	struct call_client *c = context;

	if (service != c->service) {
		return;
	}
	if (!arrived) {
		if (node == c->node && port == c->number) {
			c->node = c->number = 0;
		}
		return;
	}
	c->node = node;
	c->number = port;
	tell("mpss: %s: service arrived (node %u port %u)\n", c->name, node, port);
	if (c == &imsa_client) {
		static const uint8_t bind[] = { 0x10, 4, 0, 0, 0, 0, 0 };
		static const uint8_t ind[] = { 0x10, 1, 0, 1, 0x11, 1, 0, 1, 0x12, 1, 0, 1, 0x13, 1, 0, 1, 0x19, 1, 0, 1,
			0x1b, 1, 0, 1, 0x1e, 1, 0, 1, 0x1f, 1, 0, 1, 0x23, 1, 0, 1, 0x25, 1, 0, 1 };

		call_request(c, 0x33, bind, sizeof(bind));
		call_request(c, 0x22, ind, sizeof(ind));
		call_request(c, 0x21, NULL, 0);
		call_request(c, 0x20, NULL, 0);
	} else if (c == &imss_client) {
		static const uint8_t bind[] = { 0x01, 4, 0, 0, 0, 0, 0 };
		static const uint8_t cfg[] = { 0x01, 2, 0, 0x8f, 0 };
		static const uint8_t ind[] = { 0x11, 1, 0, 1, 0x1f, 1, 0, 1, 0x2d, 1, 0, 1, 0x31, 1, 0, 1 };

		call_request(c, 0x98, bind, sizeof(bind));
		call_request(c, 0x1e, NULL, 0);
		call_request(c, 0x1f, cfg, sizeof(cfg));
		call_request(c, 0x2a, ind, sizeof(ind));
		call_request(c, 0x90, NULL, 0);
		imss_settings_send(false);
	} else {
		static const uint8_t bind[] = { 0x01, 1, 0, 0 };
		static const uint8_t ind[] = { 0x13, 1, 0, 1 };

		call_request(c, 0x44, bind, sizeof(bind));
		call_request(c, 0x03, ind, sizeof(ind));
		call_request(c, 0x2f, NULL, 0);
		voice_device();
	}
}

static void
call_probe_open(void)
{
	struct call_client *clients[] = { &imsa_client, &voice_client, &imss_client };

	if (option("modem_call_probe_off")) {
		return;
	}
	for (unsigned i = 0; i < 3; i++) {
		struct call_client *c = clients[i];

		if (c->port == NULL) {
			c->port = qrtr_open(c == &imsa_client ? imsa_receive : c == &imss_client ? imss_receive : voice_receive,
			    call_probe_server, c);
			if (c->port != NULL) {
				qrtr_lookup(c->port, c->service, 0, 0);
			}
		}
	}
}


/*
 * ---- single-SIM QMI WMS (0x05) & /dev/hakios-sms (ported from melvincarroz/ios-hyper, IMS-aware for Garnet) ----
 * When QMI WMS arrives: Set Event Report (0x01, TLV 0x10=1), Set Routes (0x32, transfer-and-ack + status reports),
 * Indication Register (0x47, transport layer/NW/service-ready), List Messages (0x31) on SIM (0) and modem (1), and
 * initial IMS transport queries (0x40, 0x48, 0x4a, 0x5c). Incoming MT messages (0x01 IND TLV 0x10 stored or 0x11
 * transfer-route) are queued to /dev/hakios-sms as "R <unix_time> <TPDU_hex>\n" and acknowledged via Send Ack (0x37,
 * TLV 0x12=1 when IND carried TLV 0x1a=1 SMS-over-IMS). Outgoing writes "S <TPDU_hex>\n" go via Raw Send (0x20),
 * setting TLV 0x13=1 (SMS on IMS) whenever WMS IMS transport is full service (4) or IMSA voice IMS is registered.
 * Opt-out: modem_sms_off=1.
 */
#define QMI_WMS                 0x05
#define WMS_SET_EVENT_REPORT    0x0001
#define WMS_RAW_SEND            0x0020
#define WMS_RAW_READ            0x0022
#define WMS_LIST_MESSAGES       0x0031
#define WMS_SET_ROUTES          0x0032
#define WMS_SEND_ACK            0x0037
#define WMS_INDICATION_REGISTER 0x0047
#define WMS_TRANSPORT_LAYER     0x0048
#define WMS_TRANSPORT_LAYER_IND 0x0049
#define WMS_TRANSPORT_NW        0x004a
#define WMS_TRANSPORT_NW_IND    0x004b
#define WMS_BIND_SUBSCRIPTION   0x004c
#define WMS_SERVICE_READY       0x005c
#define WMS_SERVICE_READY_IND   0x005d
#define WMS_ERROR_DELIVERY      56      /* "message delivery failure" */

static struct hakios_qrtr_port *wms_port;
static uint32_t wms_node, wms_port_number;
static uint16_t wms_transaction = 0x200;
static uint32_t wms_pdus;

#define SMS_QUEUE               32
#define SMS_PDU_MAX             184
#define SMS_PENDING             8
static LCK_MTX_DECLARE(sms_lock, &mpss_lock_group);
static struct sms_entry {
	uint32_t time;
	uint16_t size;
	uint8_t pdu[SMS_PDU_MAX];
} sms_queue[SMS_QUEUE];
static unsigned sms_head, sms_tail;
static uint32_t sms_received, sms_sent, sms_send_failed, sms_reference;
static int sms_major = -1;

SYSCTL_UINT(_kern_hakios, OID_AUTO, sms_received, CTLFLAG_RD | CTLFLAG_LOCKED, &sms_received, 0, "text messages received");
SYSCTL_UINT(_kern_hakios, OID_AUTO, sms_sent, CTLFLAG_RD | CTLFLAG_LOCKED, &sms_sent, 0, "text messages the network took");
SYSCTL_UINT(_kern_hakios, OID_AUTO, sms_reference, CTLFLAG_RD | CTLFLAG_LOCKED, &sms_reference, 0,
    "the reference (TP-MR) of the last text the network took: its delivery report names it");
SYSCTL_UINT(_kern_hakios, OID_AUTO, sms_send_failed, CTLFLAG_RD | CTLFLAG_LOCKED, &sms_send_failed, 0,
    "text messages the modem or the network refused");

static struct sms_out {
	bool used, again;
	int route;
	uint16_t transaction;
	uint8_t size;
	uint64_t sent;
	uint8_t tpdu[SMS_PDU_MAX];
} sms_out[SMS_PENDING];
static uint8_t wms_ims_layer = 0xff;    /* 0 none, 1 present, 0xff unknown */
static uint8_t wms_ims_state = 0xff;    /* 0 no service, 1 in process, 2 failed, 3 limited, 4 full service */

static void wms_request(uint16_t message, const uint8_t *tlvs, size_t length);

static void
sms_keep(const uint8_t *tpdu, unsigned size)
{
	clock_sec_t s;
	clock_usec_t us;

	if (size == 0 || size > SMS_PDU_MAX) {
		return;
	}
	clock_get_calendar_microtime(&s, &us);
	lck_mtx_lock(&sms_lock);
	sms_queue[sms_head].time = (uint32_t)s;
	sms_queue[sms_head].size = (uint16_t)size;
	memcpy(sms_queue[sms_head].pdu, tpdu, size);
	sms_head = (sms_head + 1) % SMS_QUEUE;
	if (sms_head == sms_tail) {
		sms_tail = (sms_tail + 1) % SMS_QUEUE;
	}
	sms_received++;
	lck_mtx_unlock(&sms_lock);
}

static void
wms_ack(uint32_t transaction, bool on_ims)
{
	uint8_t t[3 + 6 + 4] = { 0x01, 6, 0, (uint8_t)transaction, (uint8_t)(transaction >> 8), (uint8_t)(transaction >> 16),
				 (uint8_t)(transaction >> 24), 1 /* GSM/WCDMA */, 1 /* success */, 0x12, 1, 0, 1 };

	wms_request(WMS_SEND_ACK, t, on_ims ? sizeof(t) : sizeof(t) - 4);
}

static void
wms_request(uint16_t message, const uint8_t *tlvs, size_t length)
{
	uint8_t q[7 + 40];

	if (wms_port == NULL || wms_port_number == 0 || length > sizeof(q) - 7) {
		return;
	}
	wms_transaction++;
	q[0] = 0;
	q[1] = (uint8_t)wms_transaction; q[2] = (uint8_t)(wms_transaction >> 8);
	q[3] = (uint8_t)message; q[4] = (uint8_t)(message >> 8);
	q[5] = (uint8_t)length; q[6] = (uint8_t)(length >> 8);
	if (length != 0) {
		memcpy(q + 7, tlvs, length);
	}
	qrtr_send(wms_port, wms_node, wms_port_number, q, 7 + length);
}

static void
wms_read(uint8_t storage, uint32_t index)
{
	uint8_t t[3 + 5 + 3 + 1] = { 0x01, 5, 0, storage, (uint8_t)index, (uint8_t)(index >> 8), (uint8_t)(index >> 16),
				     (uint8_t)(index >> 24), 0x10, 1, 0, 1 };

	wms_request(WMS_RAW_READ, t, sizeof(t));
}

static void
wms_log_pdu(const char *where, unsigned format, unsigned tag, const uint8_t *pdu, unsigned size)
{
	unsigned parts = (size + 99) / 100;

	wms_pdus++;
	tell("mpss: wms: MESSAGE %u (%s): format %u (6: GSM/WCDMA point-to-point), tag %u (0 read, 1 not read, 2 sent, 3 to send), "
	    "%u bytes\n", wms_pdus, where, format, tag, size);
	for (unsigned p = 0; p < parts; p++) {
		static const char digits[] = "0123456789abcdef";
		char hex[201];
		unsigned n = size - p * 100 < 100 ? size - p * 100 : 100;

		for (unsigned i = 0; i < n; i++) {
			hex[2 * i] = digits[pdu[p * 100 + i] >> 4];
			hex[2 * i + 1] = digits[pdu[p * 100 + i] & 15];
		}
		hex[2 * n] = 0;
		tell("mpss: wms: PDU %u %u/%u: %s\n", wms_pdus, p + 1, parts, hex);
	}
}

/*
 * One SMS-SUBMIT to the modem (Raw Send 0x20), kept until answered.
 * route: -1 modem choice (no TLV 0x13), 0 non-IMS (TLV 0x13=0), 1 over IMS (TLV 0x13=1).
 */
static int
sms_transmit(const uint8_t *tpdu, unsigned size, int route, bool again)
{
	uint8_t q[7 + 3 + 3 + 1 + SMS_PDU_MAX + 4];
	struct sms_out *o = NULL;
	unsigned n = 7;
	uint16_t transaction;

	if (wms_port == NULL || wms_port_number == 0) {
		return ENXIO;
	}
	if (size == 0 || size > SMS_PDU_MAX) {
		return EINVAL;
	}
	lck_mtx_lock(&sms_lock);
	transaction = ++wms_transaction;
	for (unsigned i = 0; i < SMS_PENDING; i++) {
		if (!sms_out[i].used) {
			o = &sms_out[i];
			break;
		}
		if (o == NULL || sms_out[i].sent < o->sent) {
			o = &sms_out[i];
		}
	}
	o->used = true;
	o->again = again;
	o->route = route;
	o->transaction = transaction;
	o->size = (uint8_t)size;
	o->sent = now_us();
	memcpy(o->tpdu, tpdu, size);
	lck_mtx_unlock(&sms_lock);

	q[0] = 0;
	q[1] = (uint8_t)transaction; q[2] = (uint8_t)(transaction >> 8);
	q[3] = WMS_RAW_SEND & 0xff; q[4] = WMS_RAW_SEND >> 8;
	q[n++] = 0x01; q[n++] = (uint8_t)(3 + 1 + size); q[n++] = (uint8_t)((3 + 1 + size) >> 8);
	q[n++] = 6;                             /* GSM/WCDMA point-to-point */
	q[n++] = (uint8_t)(1 + size); q[n++] = (uint8_t)((1 + size) >> 8);
	q[n++] = 0;                             /* no SMSC address given: SIM's SMSC is used */
	memcpy(q + n, tpdu, size);
	n += size;
	if (route >= 0) {
		q[n++] = 0x13; q[n++] = 1; q[n++] = 0; q[n++] = (uint8_t)route;
	}
	q[5] = (uint8_t)(n - 7); q[6] = (uint8_t)((n - 7) >> 8);
	tell("mpss: wms: SENDING a message of %u bytes (TPDU %u)%s, transaction %u, way: %s; IMS reg %s, WMS IMS layer %d, "
	    "state %d; %s, %s, %d dBm\n", size + 1, size, again ? " AGAIN" : "", transaction,
	    route < 0 ? "the modem's choice" : route ? "IMS" : "not IMS", voice_ims_registered ? "yes" : "no",
	    wms_ims_layer == 0xff ? -1 : wms_ims_layer, wms_ims_state == 0xff ? -1 : wms_ims_state,
	    nas.state.registered ? "registered" : "NOT REGISTERED", radio_name(nas.state.radio_interface),
	    nas.state.has_signal ? nas.state.dbm : 0);
	return qrtr_send(wms_port, wms_node, wms_port_number, q, n);
}

static void
sms_answer(const uint8_t *m, size_t length)
{
	uint16_t size = 0, transaction = (uint16_t)(m[1] | m[2] << 8);
	uint32_t result = ~0u, error = ~0u, id = ~0u, rp = ~0u, tp = ~0u, type = ~0u, waited = 0;
	const uint8_t *v;
	struct sms_out o = { 0 };

	if ((v = qmi_tlv(m, length, 0x02, &size)) != NULL && size >= 4) {
		result = (uint32_t)(v[0] | v[1] << 8);
		error = (uint32_t)(v[2] | v[3] << 8);
	}
	if ((v = qmi_tlv(m, length, 0x01, &size)) != NULL && size >= 2) {
		id = (uint32_t)(v[0] | v[1] << 8);
	}
	if ((v = qmi_tlv(m, length, 0x12, &size)) != NULL && size >= 3) {
		rp = (uint32_t)(v[0] | v[1] << 8);
		tp = v[2];
	}
	if ((v = qmi_tlv(m, length, 0x13, &size)) != NULL && size >= 1) {
		type = v[0];
	}
	lck_mtx_lock(&sms_lock);
	for (unsigned i = 0; i < SMS_PENDING; i++) {
		if (sms_out[i].used && sms_out[i].transaction == transaction) {
			o = sms_out[i];
			sms_out[i].used = false;
			break;
		}
	}
	lck_mtx_unlock(&sms_lock);
	if (o.used) {
		waited = (uint32_t)((now_us() - o.sent) / 1000);
	}
	if (result != 0 && o.again && tp == 0xc5) {
		result = 0;                             /* duplicate rejected: first try arrived */
	}
	tell("mpss: wms: SENT: %s (result %u, error %u, RP cause %d, TP cause %d, failure type %d (0 temporary, 1 permanent), "
	    "message id %d, after %u ms%s)\n", result == 0 ? "THE NETWORK TOOK IT" : rp != ~0u ? "REFUSED" : "NO WORD FROM THE NETWORK",
	    result, error, (int)rp, (int)tp, (int)type, (int)id, waited, o.again ? ", the second try" : "");
	if (result == 0) {
		sms_reference = id & 0xff;
		sms_sent++;
		return;
	}
	if (o.used && !o.again && rp != ~0u && (o.tpdu[0] & 0x20) != 0) {
		o.tpdu[0] &= (uint8_t)~0x20;
		if (sms_transmit(o.tpdu, o.size, o.route, true) == 0) {
			return;
		}
	}
	if (o.used && !o.again && error == WMS_ERROR_DELIVERY && rp == ~0u && type != 1 && o.size >= 2) {
		static const uint8_t bind[] = { 0x01, 1, 0, 0 };
		int alt = o.route == 1 ? -1 : ((wms_ims_state == 4 || voice_ims_registered) ? 1 : 0);

		o.tpdu[0] |= 0x04;                      /* TP-RD */
		if (id != ~0u) {
			o.tpdu[1] = (uint8_t)id;
		}
		wms_request(WMS_BIND_SUBSCRIPTION, bind, sizeof(bind));
		if (sms_transmit(o.tpdu, o.size, alt, true) == 0) {
			return;
		}
	}
	sms_send_failed++;
}

static void
wms_receive(__unused void *context, __unused uint32_t node, __unused uint32_t port, const void *data, size_t length)
{
	const uint8_t *m = data;
	uint16_t size = 0, message;
	const uint8_t *v;

	if (length < 7) {
		return;
	}
	message = (uint16_t)(m[3] | m[4] << 8);
	probe_dump("wms", m, length);
	if (message == WMS_SET_EVENT_REPORT && m[0] == 4) {
		if ((v = qmi_tlv(m, length, 0x10, &size)) != NULL && size >= 5) {
			uint32_t index = (uint32_t)(v[1] | v[2] << 8 | v[3] << 16 | v[4] << 24);

			tell("mpss: wms: A NEW MESSAGE, stored in %s at %u: read\n", v[0] == 0 ? "the SIM" : "the modem", index);
			wms_read(v[0], index);
		}
		if ((v = qmi_tlv(m, length, 0x11, &size)) != NULL && size >= 8) {
			unsigned n = (unsigned)(v[6] | v[7] << 8);
			uint32_t transaction = (uint32_t)(v[1] | v[2] << 8 | v[3] << 16 | v[4] << 24);
			uint16_t ims_size = 0;
			const uint8_t *ims = qmi_tlv(m, length, 0x1a, &ims_size);

			if (8 + n <= size) {
				wms_log_pdu("passed on, not stored", v[5], 1, v + 8, n);
				if (n >= 19 && (v[8] & 3) == 2 && 8u + 4 + (v[10] + 1u) / 2 + 14 < 8 + n) {
					unsigned status = v[8 + 4 + (v[10] + 1) / 2 + 14];

					tell("mpss: wms: DELIVERY REPORT for reference %u: status %#x: %s\n", v[9], status, status < 0x20 ?
					    "DELIVERED" : status < 0x40 ? "not yet, the message centre keeps trying" : "NOT DELIVERED, given up");
				}
				sms_keep(v + 8, n);
			}
			if (v[0] == 0) {
				tell("mpss: wms: acknowledged (transaction %u%s)\n", transaction,
				    ims != NULL && ims_size >= 1 && ims[0] ? ", on IMS" : "");
				wms_ack(transaction, ims != NULL && ims_size >= 1 && ims[0] != 0);
			}
		}
	} else if (message == WMS_SET_EVENT_REPORT) {
		tell("mpss: wms: the modem answers the event report setting (new messages will be announced)\n");
	} else if (message == WMS_LIST_MESSAGES && (v = qmi_tlv(m, length, 0x01, &size)) != NULL && size >= 4) {
		uint32_t count = (uint32_t)(v[0] | v[1] << 8 | v[2] << 16 | v[3] << 24);
		uint8_t storage = (uint8_t)(((m[1] | m[2] << 8) & 0xff) == 0x11);

		tell("mpss: wms: %u stored message(s) in %s\n", count, storage == 0 ? "the SIM" : "the modem");
		for (uint32_t i = 0; i < count && 4 + 5 * i + 5 <= size && i < 64; i++) {
			const uint8_t *e = v + 4 + 5 * i;

			wms_read(storage, (uint32_t)(e[0] | e[1] << 8 | e[2] << 16 | e[3] << 24));
		}
	} else if (message == WMS_RAW_READ && (v = qmi_tlv(m, length, 0x01, &size)) != NULL && size >= 4) {
		unsigned n = (unsigned)(v[2] | v[3] << 8);

		if (4 + n <= size) {
			wms_log_pdu("stored", v[1], v[0], v + 4, n);
			if (v[0] <= 1 && n > 0 && 1u + v[4] < n) {
				sms_keep(v + 4 + 1 + v[4], n - 1 - v[4]);
			}
		}
	} else if (message == WMS_RAW_SEND && m[0] == 2) {
		sms_answer(m, length);
	} else if (message == WMS_TRANSPORT_LAYER || message == WMS_TRANSPORT_LAYER_IND) {
		if ((v = qmi_tlv(m, length, message == WMS_TRANSPORT_LAYER ? 0x10 : 0x01, &size)) != NULL && size >= 1) {
			wms_ims_layer = v[0];
			tell("mpss: wms: the IMS way for texts: %s\n", v[0] ? "THERE" : "not there (3GPP signalling is used)");
		}
	} else if (message == WMS_TRANSPORT_NW || message == WMS_TRANSPORT_NW_IND) {
		if ((v = qmi_tlv(m, length, message == WMS_TRANSPORT_NW ? 0x10 : 0x01, &size)) != NULL && size >= 1) {
			wms_ims_state = v[0];
			tell("mpss: wms: the IMS way's registration: %u (0 no service, 1 in process, 2 failed, 3 limited, 4 full service)\n",
			    v[0]);
		}
	} else if (message == WMS_SERVICE_READY || message == WMS_SERVICE_READY_IND) {
		if ((v = qmi_tlv(m, length, message == WMS_SERVICE_READY ? 0x11 : 0x01, &size)) != NULL && size >= 4) {
			tell("mpss: wms: text service ready: %u (0 none, 1 GSM/LTE/NR)\n",
			    (unsigned)(v[0] | v[1] << 8 | v[2] << 16 | v[3] << 24));
		}
	} else if (message == WMS_SEND_ACK) {
		tell("mpss: wms: the modem answers the acknowledgement\n");
	}
}

static int
sms_read(__unused dev_t dev, struct uio *uio, __unused int ioflag)
{
	static const char digits[] = "0123456789abcdef";
	char line[2 + 11 + 1 + 2 * SMS_PDU_MAX + 2];
	int error = 0;

	for (;;) {
		unsigned n;

		lck_mtx_lock(&sms_lock);
		if (sms_tail == sms_head) {
			lck_mtx_unlock(&sms_lock);
			break;
		}
		n = (unsigned)snprintf(line, sizeof(line), "R %u ", sms_queue[sms_tail].time);
		for (unsigned i = 0; i < sms_queue[sms_tail].size; i++) {
			line[n++] = digits[sms_queue[sms_tail].pdu[i] >> 4];
			line[n++] = digits[sms_queue[sms_tail].pdu[i] & 15];
		}
		line[n++] = '\n';
		if (uio_resid(uio) < (user_ssize_t)n) {
			lck_mtx_unlock(&sms_lock);
			break;
		}
		sms_tail = (sms_tail + 1) % SMS_QUEUE;
		lck_mtx_unlock(&sms_lock);
		if ((error = uiomove(line, (int)n, uio)) != 0) {
			break;
		}
	}
	return error;
}

static int
sms_hex(char c)
{
	return c >= '0' && c <= '9' ? c - '0' : c >= 'a' && c <= 'f' ? c - 'a' + 10 : c >= 'A' && c <= 'F' ? c - 'A' + 10 : -1;
}

static int
sms_write(__unused dev_t dev, struct uio *uio, __unused int ioflag)
{
	char text[4 + 2 * SMS_PDU_MAX + 4];
	uint8_t tpdu[SMS_PDU_MAX];
	user_ssize_t want = uio_resid(uio);
	unsigned size = 0;
	int error;

	if (want <= 0 || want >= (user_ssize_t)sizeof(text)) {
		return EINVAL;
	}
	if ((error = uiomove(text, (int)want, uio)) != 0) {
		return error;
	}
	text[want] = 0;
	if (text[0] != 'S' || text[1] != ' ') {
		return EINVAL;
	}
	for (const char *c = text + 2; sms_hex(c[0]) >= 0 && sms_hex(c[1]) >= 0 && size < SMS_PDU_MAX - 1; c += 2) {
		tpdu[size++] = (uint8_t)(sms_hex(c[0]) << 4 | sms_hex(c[1]));
	}
	if (size < 7) {
		return EINVAL;
	}
	return sms_transmit(tpdu, size, (wms_ims_state == 4 || voice_ims_registered) ? 1 : -1, false);
}

static int
sms_open(__unused dev_t dev, __unused int flags, __unused int type, __unused struct proc *p)
{
	return 0;
}

static const struct cdevsw sms_cdevsw = {
	.d_open = sms_open, .d_close = sms_open, .d_read = sms_read, .d_write = sms_write,
	.d_ioctl = eno_ioctl, .d_stop = eno_stop, .d_reset = eno_reset, .d_select = eno_select,
	.d_mmap = eno_mmap, .d_strategy = eno_strat, .d_type = 0
};

static void
sms_device(void)
{
	if (sms_major >= 0) {
		return;
	}
	sms_major = cdevsw_add(-1, &sms_cdevsw);
	if (sms_major < 0 || devfs_make_node(makedev(sms_major, 0), DEVFS_CHAR, UID_ROOT, GID_WHEEL, 0666, "hakios-sms") == NULL) {
		tell("mpss: wms: /dev/hakios-sms cannot be made\n");
		sms_major = -1;
		return;
	}
	tell("mpss: wms: /dev/hakios-sms ready\n");
}

static void
wms_server(__unused void *context, bool arrived, uint32_t service, __unused uint32_t version, __unused uint32_t instance, uint32_t node,
    uint32_t port)
{
	static const uint8_t report[] = { 0x10, 1, 0, 1 };
	static const uint8_t routes[] = { 0x01, 26, 0, 6, 0, 0, 0, 0xff, 2, 0, 1, 0xff, 2, 0, 2, 0, 1, 0, 3, 0xff, 2, 0, 4, 0xff, 2,
		0, 5, 0xff, 2, 0x10, 1, 0, 1 };
	static const uint8_t changes[] = { 0x10, 1, 0, 1, 0x11, 1, 0, 1, 0x13, 1, 0, 1, 0x15, 1, 0, 1 };
	static const uint8_t none[1] = { 0 };

	if (service != QMI_WMS) {
		return;
	}
	if (!arrived) {
		if (node == wms_node && port == wms_port_number) {
			wms_node = wms_port_number = 0;
		}
		return;
	}
	wms_node = node;
	wms_port_number = port;
	tell("mpss: wms: the text message service is there (node %u port %u): new messages announced, stored ones listed\n", node, port);
	wms_request(WMS_SET_EVENT_REPORT, report, sizeof(report));
	wms_request(WMS_SET_ROUTES, routes, sizeof(routes));
	for (uint8_t storage = 0; storage < 2; storage++) {
		uint8_t list[] = { 0x01, 1, 0, storage, 0x12, 1, 0, 1 };

		wms_transaction = (uint16_t)((wms_transaction & 0xff00) + 0x100 + 0x0f + storage);
		wms_request(WMS_LIST_MESSAGES, list, sizeof(list));
	}
	wms_ims_layer = wms_ims_state = 0xff;
	wms_request(WMS_INDICATION_REGISTER, changes, sizeof(changes));
	wms_request(0x0040, none, 0);
	wms_request(WMS_TRANSPORT_LAYER, none, 0);
	wms_request(WMS_TRANSPORT_NW, none, 0);
	wms_request(WMS_SERVICE_READY, none, 0);
}

static void
wms_open(void)
{
	if (wms_port == NULL && !option("modem_sms_off")) {
		wms_port = qrtr_open(wms_receive, wms_server, NULL);
		if (wms_port != NULL) {
			qrtr_lookup(wms_port, QMI_WMS, 0, 0);
		}
		sms_device();
	}
}

static void
wms_close(void)
{
	if (wms_port != NULL) {
		qrtr_close(wms_port);
		wms_port = NULL;
	}
	wms_node = wms_port_number = 0;
}

static bool
step_nas(void)
{
	uint32_t wait_seconds = 90, online = 1;
	uint64_t began, asked_online = 0;
	bool registered = false, is_online = false, probed = option("modem_sim_probe_off"), probed_again = false;
	uint64_t probed_at = 0, watched_at = 0, data_deadline = 0;
	uint32_t data_wait = 40;        /* seconds to keep trying the data session after registration */

	if (!glink.channel[CHANNEL_QRTR].open) {
		return false;
	}
	PE_parse_boot_argn("modem_nas_wait", &wait_seconds, sizeof(wait_seconds));
	PE_parse_boot_argn("modem_online", &online, sizeof(online));
	PE_parse_boot_argn("modem_data_wait", &data_wait, sizeof(data_wait));
	announce("look the modem's services up as they come (they take some 30 s): DMS asked to put the modem online as soon as it is "
	    "there (modem_online=0: not), NAS asked for the serving system and the signal every second, until the modem is registered "
	    "with a signal read or modem_nas_wait seconds (default 90) are over");
	dms_port = qrtr_open(dms_receive, dms_server, NULL);
	if (dms_port == NULL || qrtr_lookup(dms_port, QMI_DMS, 0, 0) != 0) {
		printf("mpss: %u: no port for DMS\n", step);
		return false;
	}
	if (hakios_nas_client_open(&nas, &qrtr_ops, nas_changed, NULL) != 0) {
		printf("mpss: %u: no port for NAS\n", step);
		return false;
	}
	nas_opened = true;
	if (hakios_loc_client_open(&loc, &qrtr_ops, loc_changed, NULL) == 0) {
		loc_opened = true;
	} else {
		printf("mpss: %u: no port for LOC (GNSS)\n", step);
	}
	if (!probed) {
		sim_probe_open();
	}
	wds_open();
	call_probe_open();
	wms_open();
	began = now_us();
	while (!modem_dead && now_us() - began < wait_seconds * 1000000ull) {
		if (online && !is_online && dms_port_number != 0 && now_us() - asked_online > 5000000ull) {
			asked_online = now_us();
			is_online = dms_online();       /* (asked again every five seconds until the modem agrees) */
		}
		if (!probed && (is_online || now_us() - began > 40000000ull) && uim_port_number != 0 && nas2_port_number != 0) {
			sleep_ms(2000);                 /* (the modem, just online, is given a moment) */
			sim_probe();
			probed = true;
			probed_at = now_us();
		}
		if (probed && sim_slot_switched && !probed_again && now_us() - probed_at > 6000000ull) {
			/* the slots switched: the card's status, the selection and the registration asked once more */
			probed_again = true;
			sim_probe();
		}
		if (sim_register_again && nas2_port_number != 0) {
			uint8_t reg[11] = { 0, 0x38, 0, NAS_INITIATE_NETWORK_REGISTER & 0xff, NAS_INITIATE_NETWORK_REGISTER >> 8, 4, 0, 1, 1, 0, 1 };

			sim_register_again = false;
			sleep_ms(3000);
			qrtr_send(nas2_port, nas2_node, nas2_port_number, reg, sizeof(reg));
			printf("mpss: nas: automatic registration asked for again after the provisioning\n");
		}
		if (probed && now_us() - watched_at > 10000000ull && uim_port_number != 0 && nas2_port_number != 0) {
			/* every ten seconds: the card's state as it initializes, and the system's service status */
			uint8_t card[7] = { 0, 0x35, 0, UIM_GET_CARD_STATUS & 0xff, UIM_GET_CARD_STATUS >> 8, 0, 0 };
			uint8_t info[7] = { 0, 0x36, 0, NAS_GET_SYSTEM_INFO & 0xff, NAS_GET_SYSTEM_INFO >> 8, 0, 0 };

			watched_at = now_us();
			qrtr_send(uim_port, uim_node, uim_port_number, card, sizeof(card));
			qrtr_send(nas2_port, nas2_node, nas2_port_number, info, sizeof(info));
		}
		if (nas.connected) {
			nas_polls += hakios_nas_client_poll(&nas) == 0;
		}
		wds_advance();          /* bind / start / retry the data session on its own clock */
		wds6_advance();
		sleep_ms(1000);
		if (nas.state.registered && nas.state.has_signal) {
			if (!registered) {
				registered = true;
				data_deadline = now_us() + (uint64_t)data_wait * 1000000ull;
				tell("mpss: nas: registered; the data session is given up to %u s to come up\n", data_wait);
				if (option("ims")) {
					call_probe_again();
				}
			}
			/* stay in the loop until the wanted data families are up or the data deadline passes */
			if (((!wds_want_v4() || wds_up) && (!wds_want_v6() || wds6_up)) ||
			    option("modem_data_off") || now_us() > data_deadline) {
				break;
			}
		}
	}
	cellular_up = nas.connected;
	sim_probe_close();
	if (!keep) {
		wds_close();
		wms_close();
	}
	if (ipa_loaded && !option("modem_ipa_quiet")) {
		ipa_status("at the end of step 11");
		ipa_space_faults("at the end of step 11");
	}
	{
		struct smp2p words;

		if (dsp_words(&words)) {
			show_words("the modem's item now", &words);
		}
	}
	tell("mpss: %u: after %llu ms: DMS %s, the modem %s; NAS %s (node %u port %u), asked %u times, answered %u, %u changes; %s; "
	    "signal %s%d dBm (%s), %u bars\n", step, (now_us() - began) / 1000, dms_port_number ? "there" : "NOT THERE", is_online ?
	    "online" : "NOT PUT ONLINE", nas.connected ? "there" : "NOT THERE", nas.peer_node, nas.peer_port, nas_polls, nas.answers,
	    nas_changes, registered ? "REGISTERED WITH A NETWORK" : nas.state.registered ? "registered" : "not registered",
	    nas.state.has_signal ? "" : "none read, ", nas.state.has_signal ? nas.state.dbm : 0, radio_name(nas.state.radio_interface),
	    nas.state.bars);
	return nas.connected;
}

/*
 * The modem's GNSS receiver (QMI LOC, board/loc.c) for the GPS daemon: darwin/userland/gnss_device.cpp
 * writes kern.hakios.gnss_run 1 when gpsd starts a session and 0 when it stops it, and reads
 * kern.hakios.gnss once a second while it runs. The session itself is started and stopped from the NAS
 * thread (the link's sends are made there), at once (gnss_poke), and kept on a minute past gpsd's stop. kern.hakios.gnss answers
 * ENODEV while the modem's location service is not there, so that gpsd's device knows there is no
 * receiver rather than no fix.
 */
static volatile int gnss_wanted;
/*
 * The receiver goes on for a while after gpsd's session ends. locationd tries GNSS in short sessions -- three
 * seconds, again a few seconds later, while the phone lies still --, and the modem's receiver needs from
 * twenty seconds to a minute and a half after it starts to have the satellites (a fix of 8 satellites after
 * 90 s, the first 3 after 20, on a test here). Stopped and started again at every short session it never got
 * there; kept on between them it does, and the next session has a fix at once.
 */
#define GNSS_LINGER_US          (60ull * 1000 * 1000)
static volatile uint64_t gnss_linger_until;     /* now_us(): the receiver is kept on until then */
static volatile bool gnss_poke;                 /* gnss_advance() is wanted now, not at the NAS thread's next round */
static struct hakios_gnss_fix gnss_fix;          /* the last report, as kern.hakios.gnss gives it */
static struct hakios_loc_state gnss_seen;        /* for kern.hakios.gnss_state */
/* help for the receiver from kern.hakios.gnss_inject, sent from the NAS thread: the latest of each kind */
static struct hakios_gnss_hint gnss_hint_position, gnss_hint_time;
static bool gnss_hint_position_pending, gnss_hint_time_pending;
/*
 * XTRA, the predicted orbits (board/loc.h): darwin/userland/xtra_fetch.m writes the file into kern.hakios.gnss_xtra, and the
 * NAS thread gives it to the receiver a part at a time, each after the receiver has said it took the one before. Once the
 * location service is there the receiver is asked what it has and where more is (kern.hakios.gnss_xtra_info).
 */
#define GNSS_XTRA_MAX           (256 * 1024)
#define GNSS_XTRA_WAIT_US       (5ull * 1000 * 1000)    /* for the receiver's word on a part */
static uint8_t *gnss_xtra;                       /* the file being given, or NULL */
static uint32_t gnss_xtra_size, gnss_xtra_part_size, gnss_xtra_parts;
static uint32_t gnss_xtra_next;                  /* the part to send next, 1 to parts */
static uint32_t gnss_xtra_taken_before;          /* the receiver's count of parts taken when the last one went */
static uint32_t gnss_xtra_refused_before;        /* and of requests refused */
static uint64_t gnss_xtra_sent_us;               /* when it went */
static bool gnss_xtra_asked;                     /* the receiver was asked what it has, since its service came */
static LCK_GRP_DECLARE(gnss_lck_grp, "hakios-gnss");
static LCK_MTX_DECLARE(gnss_lock, &gnss_lck_grp);

/* The whole part of a non-negative float given as its bits (the kernel uses no floating point). */
static uint32_t
float_bits_whole(uint32_t bits)
{
	int exponent = (int)((bits >> 23) & 0xff) - 127;
	uint32_t mantissa = (bits & 0x7fffff) | 0x800000;

	if ((bits & 0x80000000u) || exponent < 0) return 0;
	if (exponent > 30) return UINT32_MAX;
	return exponent >= 23 ? mantissa << (exponent - 23) : mantissa >> (23 - exponent);
}

/* From the link's thread, when what LOC says has changed. */
static void
loc_changed(__unused void *context, const struct hakios_loc_state *state)
{
	static uint32_t told_reports;
	static int32_t told_engine = -1, told_error;

	lck_mtx_lock(&gnss_lock);
	gnss_fix = state->fix;
	gnss_seen = *state;
	lck_mtx_unlock(&gnss_lock);
	if (state->engine != told_engine) {
		told_engine = state->engine;
		printf("loc: the GNSS engine is %s\n", state->engine == 1 ? "ON" : state->engine == 2 ? "off" : "?");
	}
	if (state->last_error != told_error) {
		told_error = state->last_error;
		printf("loc: a request was refused: QMI error %d\n", state->last_error);
	}
	{
		static int32_t told_mode = -1, told_position = -1, told_time = -1;
		static uint32_t told_sky, told_tracked;

		if (state->mode_status != told_mode) {
			told_mode = state->mode_status;
			printf("loc: standalone operation: %s (status %d)\n", told_mode == 0 ? "set" : "REFUSED", told_mode);
		}
		if (state->position_status != told_position) {
			told_position = state->position_status;
			printf("loc: the rough position: %s (status %d)\n", told_position == 0 ? "taken" : "REFUSED", told_position);
		}
		if (state->time_status != told_time) {
			told_time = state->time_status;
			printf("loc: the time: %s (status %d)\n", told_time == 0 ? "taken" : "REFUSED", told_time);
		}
		if (state->sky_reports != told_sky && (state->sky_reports <= 3 || state->sky_reports % 30 == 0 ||
		    (state->sky.tracked != 0) != (told_tracked != 0))) {
			const struct hakios_loc_sky *k = &state->sky;
			told_sky = state->sky_reports;
			told_tracked = k->tracked;
			printf("loc: satellites %u: %u listed, %u heard, %u tracked, the strongest %u dB-Hz; heard by system: GPS %u, "
			    "Galileo %u, GLONASS %u, BeiDou %u, QZSS %u, SBAS %u (list of %u bytes)\n", state->sky_reports, k->listed,
			    k->heard, k->tracked, float_bits_whole(k->best_snr), k->by_system[1], k->by_system[2], k->by_system[5],
			    k->by_system[6] + k->by_system[4], k->by_system[7], k->by_system[3], state->sky_tlv_size);
		}
	}
	{
		static uint32_t told_taken, told_part, told_servers, told_requests, told_hours;
		static int32_t told_part_status = -1, told_validity = -1;
		static uint64_t told_from;
		const struct hakios_loc_xtra *x = &state->xtra;

		if (x->parts_taken != told_taken || x->part_number != told_part || x->part_status != told_part_status) {
			told_taken = x->parts_taken;
			told_part = x->part_number;
			told_part_status = x->part_status;
			gnss_poke = true;       /* the next part, now */
		}
		if (x->validity_status != told_validity || x->valid_from != told_from || x->valid_hours != told_hours) {
			told_validity = x->validity_status;
			told_from = x->valid_from;
			told_hours = x->valid_hours;
			printf("loc: XTRA the receiver has: from %llu (s since 1970) for %u hours (status %d)\n",
			    (unsigned long long)x->valid_from, x->valid_hours, x->validity_status);
		}
		if (x->servers != told_servers || x->requests != told_requests) {
			told_servers = x->servers;
			told_requests = x->requests;
			printf("loc: XTRA: %u server%s named, the first %s; files of %u bytes at most, parts of %u; asked for %u time%s\n",
			    x->servers, x->servers == 1 ? "" : "s", x->servers != 0 ? x->server[0] : "-", x->max_file, x->max_part,
			    x->requests, x->requests == 1 ? "" : "s");
		}
	}
	if (state->reports != told_reports && (state->reports <= 5 || state->reports % 60 == 0 ||
	    (state->fixes == 1 && state->fix.valid))) {
		told_reports = state->reports;
		printf("loc: position report %u: session status %u, %s, %u satellites, technology %#x (%u with a position)\n",
		    state->reports, state->fix.session_status, state->fix.valid ? "A POSITION" : "no position", state->fix.satellites,
		    state->technology, state->fixes);
	}
}

/* XTRA's part of gnss_advance(): the question once the service is there, and the next part of a file being given. */
static void
gnss_xtra_advance(void)
{
	struct hakios_loc_xtra x;
	const char *end = NULL;
	bool have;

	/* (the file, its size and the first part number are set together, under the lock, by sysctl_gnss_xtra) */
	lck_mtx_lock(&gnss_lock);
	x = gnss_seen.xtra;
	have = gnss_xtra != NULL;
	lck_mtx_unlock(&gnss_lock);
	if (!gnss_xtra_asked) {
		gnss_xtra_asked = true;
		(void)hakios_loc_client_xtra_query(&loc);
	}
	if (!have) {
		return;
	}
	if (gnss_xtra_next > 1) {
		/* the part sent last: taken, refused, or not answered yet */
		if (x.parts_taken > gnss_xtra_taken_before && x.part_number == gnss_xtra_next - 1) {
			if (gnss_xtra_next > gnss_xtra_parts) {
				end = "the receiver took every part";
			}
		} else if (x.part_status > 0 && x.part_number == gnss_xtra_next - 1) {
			end = "the receiver REFUSED a part";
		} else if (x.refused > gnss_xtra_refused_before) {
			end = "the receiver REFUSED the request";
		} else if (now_us() - gnss_xtra_sent_us > GNSS_XTRA_WAIT_US) {
			end = "the receiver said NOTHING of a part";
		} else {
			return;
		}
	} else {
		gnss_xtra_part_size = x.max_part != 0 && x.max_part < 1024 ? x.max_part : 1024;
		gnss_xtra_parts = (gnss_xtra_size + gnss_xtra_part_size - 1) / gnss_xtra_part_size;
		if (gnss_xtra_parts > 0xffff) {
			end = "too many parts";
		}
	}
	if (end == NULL) {
		uint32_t at = (gnss_xtra_next - 1) * gnss_xtra_part_size;
		uint32_t size = gnss_xtra_size - at < gnss_xtra_part_size ? gnss_xtra_size - at : gnss_xtra_part_size;

		gnss_xtra_taken_before = x.parts_taken;
		gnss_xtra_refused_before = x.refused;
		gnss_xtra_sent_us = now_us();
		if (hakios_loc_client_xtra_part(&loc, gnss_xtra_size, (uint16_t)gnss_xtra_parts, (uint16_t)gnss_xtra_next,
		    gnss_xtra + at, (uint16_t)size) != 0) {
			end = "a part could not be sent";
		} else {
			gnss_xtra_next++;
			return;
		}
	}
	printf("loc: XTRA of %u bytes in %u parts of %u: %s (part %u, status %d; QMI error %d)\n", gnss_xtra_size,
	    gnss_xtra_parts, gnss_xtra_part_size, end, x.part_number, x.part_status, x.refused_error);
	lck_mtx_lock(&gnss_lock);
	kfree_data(gnss_xtra, gnss_xtra_size);
	gnss_xtra = NULL;
	gnss_xtra_size = gnss_xtra_next = 0;
	lck_mtx_unlock(&gnss_lock);
	(void)hakios_loc_client_xtra_query(&loc);       /* what the receiver has now */
}

static void
gnss_advance(void)
{
	if (!loc_opened || !loc.connected) {
		gnss_xtra_asked = false;
		return;
	}
	gnss_xtra_advance();
	{
		struct hakios_gnss_hint position, time;
		bool give_position, give_time;

		lck_mtx_lock(&gnss_lock);
		position = gnss_hint_position;
		time = gnss_hint_time;
		give_position = gnss_hint_position_pending;
		give_time = gnss_hint_time_pending;
		gnss_hint_position_pending = gnss_hint_time_pending = false;
		lck_mtx_unlock(&gnss_lock);
		/* (no coordinates in the log) */
		if (give_time) {
			int error = hakios_loc_client_hint(&loc, &time);
			printf("loc: the time is given to the receiver (to %u ms): %s\n", time.unc_ms, error == 0 ? "sent" : "NOT SENT");
		}
		if (give_position) {
			int error = hakios_loc_client_hint(&loc, &position);
			printf("loc: a rough position is given to the receiver (from %s, to %u m): %s\n",
			    position.source == HAKIOS_GNSS_HINT_FROM_WIFI ? "Wi-Fi" : "elsewhere", float_bits_whole(position.hacc),
			    error == 0 ? "sent" : "NOT SENT");
		}
	}
	bool wanted = gnss_wanted || now_us() < gnss_linger_until;
	if (wanted && !loc.running) {
		int error = hakios_loc_client_start(&loc);
		printf("loc: a session is asked for: %s\n", error == 0 ? "started" : "the request could not be sent");
	} else if (!wanted && loc.running) {
		(void)hakios_loc_client_stop(&loc);
		printf("loc: the session is stopped\n");
	}
}

static int
sysctl_gnss SYSCTL_HANDLER_ARGS
{
	struct hakios_gnss_fix fix;

#pragma unused(oidp, arg1, arg2)
	if (!loc_opened || !loc.connected) {
		return ENODEV;
	}
	lck_mtx_lock(&gnss_lock);
	fix = gnss_fix;
	lck_mtx_unlock(&gnss_lock);
	fix.version = 2;
	return SYSCTL_OUT(req, &fix, sizeof(fix));
}

static int
sysctl_gnss_run SYSCTL_HANDLER_ARGS
{
	int value = gnss_wanted, error;

#pragma unused(oidp, arg1, arg2)
	error = sysctl_handle_int(oidp, &value, 0, req);
	if (error != 0 || req->newptr == USER_ADDR_NULL) {
		return error;
	}
	if (gnss_wanted && value == 0) {
		gnss_linger_until = now_us() + GNSS_LINGER_US;
	}
	gnss_wanted = value != 0;
	gnss_poke = true;
	return 0;
}

/* gpsd's device gives the receiver help: struct hakios_gnss_hint, version 1 */
static int
sysctl_gnss_inject SYSCTL_HANDLER_ARGS
{
	struct hakios_gnss_hint hint;
	int error;

#pragma unused(oidp, arg1, arg2)
	if (req->newptr == USER_ADDR_NULL) {
		return EINVAL;
	}
	if (req->newlen != sizeof(hint)) {
		return EINVAL;
	}
	error = SYSCTL_IN(req, &hint, sizeof(hint));
	if (error != 0) {
		return error;
	}
	if (hint.version != 1) {
		return EINVAL;
	}
	lck_mtx_lock(&gnss_lock);
	if (hint.kind == HAKIOS_GNSS_HINT_POSITION) {
		gnss_hint_position = hint;
		gnss_hint_position_pending = true;
	} else if (hint.kind == HAKIOS_GNSS_HINT_TIME) {
		gnss_hint_time = hint;
		gnss_hint_time_pending = true;
	} else {
		error = EINVAL;
	}
	lck_mtx_unlock(&gnss_lock);
	gnss_poke = error == 0;
	return error;
}

static int
sysctl_gnss_state SYSCTL_HANDLER_ARGS
{
	char line[480];
	struct hakios_loc_state s;
	int n;

#pragma unused(oidp, arg1, arg2)
	lck_mtx_lock(&gnss_lock);
	s = gnss_seen;
	lck_mtx_unlock(&gnss_lock);
	n = snprintf(line, sizeof(line), "service %s, session %s (wanted %d), engine %d, reports %u, with a position %u, "
	    "last: status %u, %u satellites, technology %#x, valid %u; last error %d; sky %u: %u listed, %u heard, %u tracked, "
	    "best %u dB-Hz; mode %d, position given %u (status %d), time given %u (status %d)",
	    loc_opened && loc.connected ? "there" : "not there", loc.running ? "running" : "stopped", gnss_wanted, s.engine, s.reports,
	    s.fixes, s.fix.session_status, s.fix.satellites, s.technology, s.fix.valid, s.last_error, s.sky_reports, s.sky.listed,
	    s.sky.heard, s.sky.tracked, float_bits_whole(s.sky.best_snr), s.mode_status, s.positions_given, s.position_status,
	    s.times_given, s.time_status);
	return SYSCTL_OUT(req, line, (size_t)n + 1);
}

/* xtra_fetch gives the file: the receiver gets it a part at a time from the NAS thread */
static int
sysctl_gnss_xtra SYSCTL_HANDLER_ARGS
{
	uint8_t *data;
	size_t size = req->newlen;
	int error;

#pragma unused(oidp, arg1, arg2)
	if (req->newptr == USER_ADDR_NULL) {
		return EINVAL;
	}
	if (!loc_opened || !loc.connected) {
		return ENODEV;
	}
	if (size == 0 || size > GNSS_XTRA_MAX) {
		return EINVAL;
	}
	data = kalloc_data(size, Z_WAITOK);
	if (data == NULL) {
		return ENOMEM;
	}
	error = SYSCTL_IN(req, data, size);
	if (error != 0) {
		kfree_data(data, size);
		return error;
	}
	lck_mtx_lock(&gnss_lock);
	if (gnss_xtra != NULL) {
		error = EBUSY;
	} else {
		gnss_xtra = data;
		gnss_xtra_size = (uint32_t)size;
		gnss_xtra_next = 1;
		data = NULL;
	}
	lck_mtx_unlock(&gnss_lock);
	if (data != NULL) {
		kfree_data(data, size);
	}
	gnss_poke = error == 0;
	return error;
}

/* what the receiver says of XTRA: struct hakios_loc_xtra, version 1 */
static int
sysctl_gnss_xtra_info SYSCTL_HANDLER_ARGS
{
	struct hakios_loc_xtra x;

#pragma unused(oidp, arg1, arg2)
	if (!loc_opened || !loc.connected) {
		return ENODEV;
	}
	lck_mtx_lock(&gnss_lock);
	x = gnss_seen.xtra;
	lck_mtx_unlock(&gnss_lock);
	return SYSCTL_OUT(req, &x, sizeof(x));
}

SYSCTL_PROC(_kern_hakios, OID_AUTO, gnss_xtra, CTLTYPE_OPAQUE | CTLFLAG_WR | CTLFLAG_LOCKED, NULL, 0,
    sysctl_gnss_xtra, "S", "an XTRA file (Qualcomm's predicted orbits) for the receiver");
SYSCTL_PROC(_kern_hakios, OID_AUTO, gnss_xtra_info, CTLTYPE_OPAQUE | CTLFLAG_RD | CTLFLAG_LOCKED | CTLFLAG_ANYBODY, NULL, 0,
    sysctl_gnss_xtra_info, "S,hakios_loc_xtra", "what the receiver says of XTRA (struct hakios_loc_xtra, version 1)");
SYSCTL_PROC(_kern_hakios, OID_AUTO, gnss, CTLTYPE_OPAQUE | CTLFLAG_RD | CTLFLAG_LOCKED | CTLFLAG_ANYBODY, NULL, 0,
    sysctl_gnss, "S,hakios_gnss_fix", "the modem's last GNSS position report (struct hakios_gnss_fix, version 2)");
SYSCTL_PROC(_kern_hakios, OID_AUTO, gnss_run, CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_LOCKED | CTLFLAG_ANYBODY, NULL, 0,
    sysctl_gnss_run, "I", "1: a GNSS session is wanted (gpsd's device writes it)");
SYSCTL_PROC(_kern_hakios, OID_AUTO, gnss_state, CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_LOCKED, NULL, 0,
    sysctl_gnss_state, "A", "the modem's location service, its session and its reports");
SYSCTL_PROC(_kern_hakios, OID_AUTO, gnss_inject, CTLTYPE_OPAQUE | CTLFLAG_WR | CTLFLAG_LOCKED | CTLFLAG_ANYBODY, NULL, 0,
    sysctl_gnss_inject, "S,hakios_gnss_hint", "help for the receiver: a rough position or the time (struct hakios_gnss_hint, version 1)");

void hakios_cell_counters(char *to, size_t size);

__attribute__((weak)) void
hakios_cell_counters(char *to, size_t size)
{
	if (to != NULL && size != 0) {
		snprintf(to, size, "no-en1");
	}
}

/* With modem=1: NAS asked every two seconds while the modem runs, on a thread of its own. */
static volatile bool nas_wanted, nas_runs;

static void
wds_stop_all(const char *why)
{
	uint8_t z[16] = { 0 };

	if (wds_handle != 0 && wds_port != NULL && wds_port_number != 0 && !modem_dead) {
		uint16_t t = wds_next_txn();
		uint8_t stop_req[14] = { 0, (uint8_t)t, (uint8_t)(t >> 8),
			WDS_STOP_NETWORK_INTERFACE & 0xff, WDS_STOP_NETWORK_INTERFACE >> 8, 7, 0,
			0x01, 4, 0, (uint8_t)wds_handle, (uint8_t)(wds_handle >> 8),
			(uint8_t)(wds_handle >> 16), (uint8_t)(wds_handle >> 24) };

		(void)qrtr_send(wds_port, wds_node, wds_port_number, stop_req, sizeof(stop_req));
		tell("mpss: wds: stopped IPv4 handle %#x (%s)\n", wds_handle, why);
	}
	wds_handle = 0;
	wds_up = false;
	wds_start_pending = false;
	wds_start_sent_at = 0;
	cellular_data = 0;
	cellular_ip[0] = cellular_gateway[0] = cellular_dns[0] = 0;
	hakios_cell_session(false, 0, 0, 0, 0, 0, 0);

	if (wds6_handle != 0 && wds6_port != NULL && wds6_port_number != 0 && !modem_dead) {
		uint16_t t = wds_next_txn();
		uint8_t stop_req[14] = { 0, (uint8_t)t, (uint8_t)(t >> 8),
			WDS_STOP_NETWORK_INTERFACE & 0xff, WDS_STOP_NETWORK_INTERFACE >> 8, 7, 0,
			0x01, 4, 0, (uint8_t)wds6_handle, (uint8_t)(wds6_handle >> 8),
			(uint8_t)(wds6_handle >> 16), (uint8_t)(wds6_handle >> 24) };

		(void)qrtr_send(wds6_port, wds6_node, wds6_port_number, stop_req, sizeof(stop_req));
		tell("mpss: wds6: stopped IPv6 handle %#x (%s)\n", wds6_handle, why);
	}
	wds6_handle = 0;
	wds6_up = false;
	wds6_start_pending = false;
	wds6_start_sent_at = 0;
	cellular_ip6[0] = cellular_dns6[0] = 0;
	hakios_cell_session_v6(false, z, 0, z, z, z, 0);
}

static void
cellular_mode_step(void)
{
	int bits = cellular_mode;
	int want = (bits & MODE_AIRPLANE) ? MODE_AIRPLANE : (bits & MODE_DATA_OFF) ? MODE_DATA_OFF : 0;
	int was = cellular_mode_applied;

	if (modem_dead || want == was) {
		return;
	}
	if (want == MODE_AIRPLANE) {
		tell("mpss: mode: AIRPLANE ON (stopping WDS/IMS, DMS low power)\n");
		wds_stop_all("airplane mode on");
		ims_pdn_stop();
		(void)dms_set_mode(DMS_LOW_POWER);
		cellular_mode_applied = MODE_AIRPLANE;
	} else if (want == MODE_DATA_OFF) {
		tell("mpss: mode: mobile data OFF (stopping WDS)\n");
		if (was == MODE_AIRPLANE) {
			(void)dms_set_mode(DMS_ONLINE);
		}
		wds_stop_all("mobile data off");
		cellular_mode_applied = MODE_DATA_OFF;
	} else {
		tell("mpss: mode: NORMAL (was %d; restoring online/data)\n", was);
		if (was == MODE_AIRPLANE) {
			(void)dms_set_mode(DMS_ONLINE);
		}
		wds_last_try = 0;
		wds6_last_try = 0;
		wds_fail_count = 0;
		wds6_fail_count = 0;
		cellular_mode_applied = 0;
		if (wds_registered && !option("modem_data_off")) {
			wds_advance();
			wds6_advance();
		}
	}
}

static void
nas_thread(__unused void *parameter, __unused wait_result_t result)
{
	uint64_t telemetry_at = 0;

	while (nas_wanted && !modem_dead) {
		cellular_mode_step();
		if (nas_opened && nas.connected) {
			nas_polls += hakios_nas_client_poll(&nas) == 0;
		}
		if (wds_registered && !option("modem_data_off") && cellular_mode_applied == 0) {
			if (wds_want_v4() && !wds_up) {
				wds_advance();
			}
			if (wds_want_v6() && !wds6_up) {
				wds6_advance();
			}
		}
		if (now_us() - telemetry_at >= 10000000ull) {
			char ipa_line[220], cell_line[160];

			telemetry_at = now_us();
			hakios_ipa_status(ipa_line, sizeof(ipa_line));
			hakios_cell_counters(cell_line, sizeof(cell_line));
			tell("mpss: cell_stat: v4=%s dns=%s v6=%s dns6=%s | ipa: %s | en1: %s\n",
			    cellular_ip[0] ? cellular_ip : "-", cellular_dns[0] ? cellular_dns : "-",
			    cellular_ip6[0] ? cellular_ip6 : "-", cellular_dns6[0] ? cellular_dns6 : "-",
			    ipa_line, cell_line);
		}
		gnss_advance();
		for (unsigned ms = 0; ms < 2000 && nas_wanted && !modem_dead; ms += 250) {
			sleep_ms(250);
			cellular_mode_step();
			/* gpsd asked for a session or gave help: at once, its sessions are short */
			if (gnss_poke) {
				gnss_poke = false;
				gnss_advance();
			}
		}
	}
	nas_runs = false;
	thread_terminate(current_thread());
}

static void
nas_start(void)
{
	thread_t thread;

	nas_wanted = nas_runs = true;
	if (kernel_thread_start(nas_thread, NULL, &thread) != KERN_SUCCESS) {
		nas_wanted = nas_runs = false;
		return;
	}
	thread_deallocate(thread);
}

/* The questions end before the link does. */
static void
nas_stop(void)
{
	if (nas_runs) {
		nas_wanted = false;
		for (unsigned ms = 0; ms < 3000 && nas_runs; ms++) {
			sleep_ms(1);
		}
	}
	if (nas_opened) {
		hakios_nas_client_close(&nas);
		nas_opened = false;
	}
	if (loc_opened) {
		if (loc.running) {
			(void)hakios_loc_client_stop(&loc);
		}
		hakios_loc_client_close(&loc);
		loc_opened = false;
	}
	if (dms_port != NULL) {
		qrtr_close(dms_port);
		dms_port = NULL;
	}
	rmtfs_stop();
	cellular_up = cellular_registered = cellular_bars = cellular_dbm = cellular_radio = 0;
}

/* ---- the steps, and their end ----------------------------------------------------------------------- */

static bool (*const steps[STEPS])(void) = {
	step_survey, step_firmware, step_mailbox, step_header, step_image, step_our_item, step_start, step_queues, step_link,
	step_qrtr, step_nas,
};

static bool keep;                       /* the DSP and the link stay up while the system runs (modem_keep, modem=1) */

static void
steps_over(uint32_t done)
{
	lck_mtx_lock(&dsp_lock);
	if (dsp_started && done == last_step && keep) {
		printf("mpss: THE MODEM STAYS ON while the system runs%s\n", link_runs ? ", and the link with it" : "");
	} else if (dsp_started) {
		dsp_shutdown("the steps are over");
	}
	lck_mtx_unlock(&dsp_lock);
}

/* When the run ends in order: a DSP that runs is shut down, for the next kernel to start again. */
void
hakios_mpss_stop(void)
{
	/* (nothing sent from here on waits for the modem, which may have died: the run's end is not held up by it) */
	lck_mtx_lock(&glink_lock);
	glink.stopping = true;
	lck_mtx_unlock(&glink_lock);
	nas_stop();                             /* the questions first, then the ports (the modem is told nothing of them) */
	lck_mtx_lock(&dsp_lock);
	if (dsp_started) {
		unsigned services = 0;
		uint32_t node = qrtr_peer;
		bool down;

		for (unsigned i = 0; i < sizeof(qrtr_servers) / sizeof(qrtr_servers[0]); i++) {
			services += qrtr_servers[i].there;
		}
		down = dsp_shutdown("the run is about to end");
		/* (said again at the end: a long run's log keeps its beginning and its end, and the middle may be gone) */
		tell("mpss: the modem is off: it had been up%s (node %u, %u services; NAS %s, %s, %u bars), it %s, and TrustZone %s\n",
		    node ? " and linked" : ", NOT LINKED", node, services, nas.connected ? "there" : "NOT THERE", nas.state.registered ?
		    "registered" : "not registered", nas.state.bars, stopped_by_its_word ? "stopped when asked" :
		    "DID NOT SAY IT HAD STOPPED", down ? "has shut it down" : "DID NOT SHUT IT DOWN");
	}
	lck_mtx_unlock(&dsp_lock);
}

/* The same on a panic's way back to the loader: one processor, interrupts off, no lock, no sleep. */
void
hakios_mpss_quiesce(void)
{
	if (!dsp_started) {
		return;
	}
	leaving = true;
	new_from = ~0u;
	dsp_shutdown("the kernel is on its way back to the loader");
}

static void
run_steps(void)
{
	uint32_t done = 0;

	bzero(step_us, sizeof(step_us));
	for (step = 1; step <= last_step; step++) {
		uint64_t t0 = now_us();
		bool ok = steps[step - 1]();

		step_us[step - 1] = now_us() - t0;
		if (!ok) {
			printf("mpss: step %u: FAILED (%llu.%llu ms); the steps after it are not attempted\n",
			    step, step_us[step - 1] / 1000, (step_us[step - 1] % 1000) / 100);
			diag_step_timings("fail");
			break;
		}
		printf("mpss: step %u: done (%llu.%llu ms)\n",
		    step, step_us[step - 1] / 1000, (step_us[step - 1] % 1000) / 100);
		done = step;
	}
	step = done;
	new_from = STEPS + 1;
	steps_over(done);
	printf("mpss: over after step %u; %s\n", done, last_write);
}

/*
 * Until the modem's image can be found: in the small image, or on the root. With the iOS volume on the flash as
 * the root (root_apfs=) there is a root before that one, the loader's resident image, from the kernel's start
 * until init has moved to the flash: a look then found no /fw/modem.mdt and step 2 failed, or not, by how the boot
 * went (logs/025909-run.log in hakios-sm7325 against 012423). Two minutes at most.
 */
static void
wait_for_image(void)
{
	vfs_context_t context = vfs_context_kernel();
	uint64_t size;

	for (unsigned waited = 0; waited < 600; waited++) {
		vnode_t vnode = NULLVP;

		if (hakios_image_file("fw", "modem.mdt", &size, NULL) != NULL) {
			return;
		}
		if (rootvnode != NULLVP && vnode_lookup("/fw/modem.mdt", 0, &vnode, context) == 0) {
			vnode_put(vnode);
			return;
		}
		sleep_ms(200);
	}
}

/* modem_step=N: the steps once the root is there, then back to the loader if modem_return=1 says so. */
static void
steps_thread(__unused void *parameter, __unused wait_result_t result)
{
	for (unsigned waited = 0; waited < 300 && rootvnode == NULLVP; waited++) {
		sleep_ms(200);
	}
	wait_for_image();
	if (rootvnode == NULLVP) {
		printf("mpss: no root file system within a minute: the steps are not performed\n");
	} else {
		run_steps();
	}
	if (option("modem_return")) {
		printf("mpss: back to the loader (modem_return)\n");
		loader_return();
	}
	thread_terminate(current_thread());
}

static void
whole_thread(__unused void *parameter, __unused wait_result_t result)
{
	uint64_t began = now_us();
	unsigned services = 0;

	/*
	 * Nothing of the modem is touched for modem_delay seconds (0 by default): the first boots with modem=1 on Garnet
	 * ended in Qualcomm's crash dump within two seconds of the kernel's start, and the log of such a boot was empty, so it
	 * could not be said whether the system's own start with this boot-arg or the modem's steps were to blame. With the wait
	 * a boot that still ends that early is not the steps' doing (the log, read ten times a second now, says how far the
	 * kernel got), and one that ends later has the steps' own lines before it.
	 */
	{
		uint32_t delay = 0;

		PE_parse_boot_argn("modem_delay", &delay, sizeof(delay));
		tell("mpss: thread: begun (modem=1); the bring-up waits %u s (modem_delay), then for the root file system\n", delay);
		for (uint32_t waited_ms = 0; waited_ms < delay * 1000u; waited_ms += 200) {
			sleep_ms(200);
		}
	}
	/* (the firmware may be on the root file system, which is not mounted yet when this begins: a minute at most) */
	for (unsigned waited = 0; waited < 300 && rootvnode == NULLVP; waited++) {
		sleep_ms(200);
	}
	tell("mpss: thread: a root file system is %s after %llu ms; waiting for fw/modem.mdt\n", rootvnode != NULLVP ? "there" : "NOT there",
	    (now_us() - began) / 1000);
	wait_for_image();
	tell("mpss: thread: the wait for the image is over after %llu ms: the steps begin\n", (now_us() - began) / 1000);
	run_steps();
	early_pending = false;
	for (unsigned i = 0; i < sizeof(qrtr_servers) / sizeof(qrtr_servers[0]); i++) {
		services += qrtr_servers[i].there;
	}
	if (step == STEPS && dsp_started) {
		tell("mpss: THE MODEM IS UP AND LINKED, %llu ms after the kernel began on it (the root's waited for included): node %u, %u "
		    "services; NAS %s, %s, %u bars (%d dBm, %s); it stays on, asked every two seconds\n", (now_us() - began) / 1000, qrtr_peer,
		    services, nas.connected ? "there" : "NOT THERE", nas.state.registered ? "REGISTERED" : "not registered", nas.state.bars,
		    nas.state.has_signal ? nas.state.dbm : 0, radio_name(nas.state.radio_interface));
		nas_start();
	} else {
		tell("mpss: THE MODEM DID NOT COME UP: step %u failed (%s); see the kernel's own log for the steps\n", step + 1,
		    last_write);
	}
	thread_terminate(current_thread());
}

/*
 * The SoC addresses of another Qualcomm phone, from boot-args, over the first phone's built-in
 * values. Everything the modem and the IPA touch is here: the register blocks mapped at run time
 * (the AOSS and IPCC mailboxes, the RPMh controller, the shared-memory hardware lock, the IPA and
 * GSI registers and the IPA's local memory, the application processors' SMMU) and the few
 * addresses kept as values (shared memory, the command DB, the modem's memory, the SoC's internal
 * memory). A port passes soc_<name>=0x... for each that differs; tools/soc-args.py reads them off
 * the phone's own device tree. Anything not given keeps the built-in value, so the first phone
 * needs no arguments. (The RMTFS buffer has its own argument, modem_buffer.)
 */
/*
 * The modem's numbers are the board's when its modem { } names them (the reserved memory the
 * image goes into, how much of it is the modem's, and the number TrustZone knows it by), and the
 * first phone's otherwise. Boot-arg modem_pas=N overrides the number alone: TrustZone's image ids
 * are not in the device tree, and a wrong one ends the phone at the request to authenticate
 * (board/wifi.c says the same of the DSP's), so it must be tried by hand on a phone first.
 */
static void
modem_numbers(void)
{
	const struct hakios_board *board = hakios_board();
	uint32_t pas = 0;

	if (board != NULL) {
		if (board->modem.memory != 0 && board->modem.memory_size != 0) {
			mpss_memory = board->modem.memory;
			mpss_memory_size = board->modem.memory_size;
			if (board->modem.pas_id != 0) {
				pas_mpss = board->modem.pas_id;
			}
		}
		if (board->ipc.aoss != 0) aoss.phys = board->ipc.aoss;
		if (board->ipc.ipcc != 0) ipcc.phys = board->ipc.ipcc;
		if (board->ipc.smem != 0) smem_phys = board->ipc.smem;
		if (board->ipc.smem_lock != 0) smem_lock.phys = board->ipc.smem_lock;
		if (board->rpmh.cmd_db != 0) cmd_db_phys = board->rpmh.cmd_db;
		if (board->rpmh.rsc != 0) rsc.phys = board->rpmh.rsc;
		if (board->smmu.apps != 0) apps_smmu.phys = board->smmu.apps;
		if (board->ipa.version != 0) {
			ipa_version = board->ipa.version;
			if (board->ipa.regs != 0) ipa_regs.phys = board->ipa.regs;
			if (board->ipa.sram != 0) {
				ipa_sram.phys = board->ipa.sram;
				if (ipa_version >= 50) ipa_sram.size = 0x8000;
			}
			if (board->ipa.gsi_base != 0) {
				gsi_ee0.phys = board->ipa.gsi_base + (ipa_version >= 50 ? 0x25000u : 0x12000u);
			}
			if (board->ipa.fw_memory != 0) ipa_fw_memory = board->ipa.fw_memory;
			if (board->ipa.fw_name != NULL && board->ipa.fw_name[0] != 0) {
				strlcpy(ipa_fw_name, board->ipa.fw_name, sizeof(ipa_fw_name));
			}
			if (board->ipa.streams[0] != 0) ipa_stream = board->ipa.streams[0];
			if (board->ipa.streams[1] != 0) ipa_stream_uc = board->ipa.streams[1];
			if (board->ipa.smem_size != 0) ipa_smem_size = board->ipa.smem_size;
		}
	}
	if (PE_parse_boot_argn("modem_pas", &pas, sizeof(pas)) && pas != 0) {
		pas_mpss = pas;
	}
}

static void
soc_override(void)
{
	static const struct { const char *arg; struct block *block; } blocks[] = {
		{ "soc_aoss", &aoss }, { "soc_ipcc", &ipcc }, { "soc_rsc", &rsc }, { "soc_smem_lock", &smem_lock },
		{ "soc_ipa_regs", &ipa_regs }, { "soc_ipa_sram", &ipa_sram }, { "soc_gsi_ee0", &gsi_ee0 }, { "soc_apps_smmu", &apps_smmu },
	};
	unsigned said = 0;

	for (unsigned i = 0; i < sizeof(blocks) / sizeof(blocks[0]); i++) {
		uint32_t phys = 0;

		if (PE_parse_boot_argn(blocks[i].arg, &phys, sizeof(phys)) && phys != 0 && blocks[i].block->base == 0) {
			blocks[i].block->phys = phys;
			said++;
		}
	}
	PE_parse_boot_argn("soc_smem", &smem_phys, sizeof(smem_phys));
	PE_parse_boot_argn("soc_cmd_db", &cmd_db_phys, sizeof(cmd_db_phys));
	PE_parse_boot_argn("soc_mpss_mem", &mpss_memory, sizeof(mpss_memory));
	PE_parse_boot_argn("soc_imem", &ipa_imem, sizeof(ipa_imem));
	PE_parse_boot_argn("soc_ipa_stream", &ipa_stream, sizeof(ipa_stream));
	PE_parse_boot_argn("soc_ipa_stream_uc", &ipa_stream_uc, sizeof(ipa_stream_uc));
	PE_parse_boot_argn("soc_pas_mpss", &pas_mpss, sizeof(pas_mpss));
	PE_parse_boot_argn("soc_pas_ipa", &pas_ipa, sizeof(pas_ipa));
	if (said != 0 || smem_phys != SMEM_PHYS_DEFAULT || mpss_memory != MPSS_MEMORY_DEFAULT) {
		printf("mpss: SoC addresses from boot-args: %u register blocks; shared memory %#x, command DB %#x, the modem's "
		    "memory %#x, the SoC's internal memory %#x\n", said, smem_phys, cmd_db_phys, mpss_memory, ipa_imem);
	}
}

/* Called while the system starts (bsd/dev/board/input.c), after the Wi-Fi's start has been set going. */
void
hakios_mpss_init(void)
{
	uint32_t on = 0;
	thread_t thread;

	PE_parse_boot_argn("modem_step", &last_step, sizeof(last_step));
	if (last_step == 0 && (!PE_parse_boot_argn("modem", &on, sizeof(on)) || on != 1)) {
		return;
	}
	if (!hakios_board_has(HAKIOS_HAS_MODEM_SM7325)) {
		printf("mpss: modem=1 and modem_step=N are for a phone whose board.dts lists \"modem-sm7325\", and this is not one\n");
		return;
	}
	printf("mpss: init: boot-arg %s seen on a board with the modem (step %u): numbers, then a thread\n",
	    last_step == 0 ? "modem=1" : "modem_step=N", last_step);
	modem_numbers();
	soc_override();
	make_tz_early_pages();
	{
		uint32_t first = 1;

		PE_parse_boot_argn("modem_first", &first, sizeof(first));
		early_pending = first != 0 && last_step == 0;
	}
	barrier_ms = last_step == 0 ? 250 : 0;          /* (a modem_step=N run waits modem_pause after the new steps' announcements instead) */
	PE_parse_boot_argn("modem_barrier", &barrier_ms, sizeof(barrier_ms));
	if (last_step == 0) {
		/* all of it, on a thread of its own, and left up */
		last_step = STEPS;
		keep = true;
		/* every line to the loader's log (the first runs on Garnet said "step 4 failed" and nothing of why): modem_quiet=1 keeps the old quiet */
		quiet = option("modem_quiet");
		pause_ms = 0;
		listen_seconds = 1;
		new_from = STEPS + 1;
		if (kernel_thread_start(whole_thread, NULL, &thread) != KERN_SUCCESS) {
			printf("mpss: no thread: the modem is not brought up\n");
			return;
		}
		thread_deallocate(thread);
		tell("mpss: the modem is being brought up beside the system's start (modem=1)\n");
		return;
	}
	if (last_step > STEPS) {
		last_step = STEPS;
	}
	keep = option("modem_keep");
	new_from = last_step;
	PE_parse_boot_argn("modem_new", &new_from, sizeof(new_from));
	PE_parse_boot_argn("modem_pause", &pause_ms, sizeof(pause_ms));
	printf("mpss: steps up to %u; those from %u on are new and wait %u ms after each announcement\n", last_step, new_from,
	    pause_ms);
	/*
	 * The image is on the root (85 MB: too much for the small image), which is not mounted yet: the
	 * steps wait for it on a thread of their own, while the system goes on starting (sb_delay=N
	 * keeps SpringBoard out of the way meanwhile).
	 */
	if (kernel_thread_start(steps_thread, NULL, &thread) != KERN_SUCCESS) {
		printf("mpss: no thread: the steps are not performed\n");
		return;
	}
	thread_deallocate(thread);
	printf("mpss: the steps wait for the root file system, and the system goes on starting\n");
}
